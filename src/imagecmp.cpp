#include "imagecmp.h"

#include <d2d1_3.h>
#include <shlwapi.h>
#include <wincodec.h>

#include "chrome.h"
#include "commands.h"
#include "editor.h"
#include "imageview.h"
#include "languages.h"
#include "netio.h"
#include "proc.h"
#include "scm.h"
#include "svgtext.h"
#include "workbench.h"

static wstring SlashPath(wstring p) {
  std::replace(p.begin(), p.end(), L'\\', L'/');
  return p;
}

namespace imgcmp {
namespace {
constexpr uint64_t kMaxBytes = 256ull << 20;  // of one version's file
constexpr double kMaxPixels = 16e6;           // decoded, of one version (64 MB): larger ones are scaled down
constexpr int kMaxTiles = 64;                 // the grid differing pixels are gathered into regions with, longer side

enum Mode { kSide, kSlide, kDiff, kModes };

struct SideInfo {
  Side::State state = Side::Absent;
  wstring note;
  int w = 0, h = 0, frames = 1;  // natural size (pixels; CSS px for SVG)
  wstring format;
  uint64_t size = 0, hash = 0;
  bool Shown() const { return state == Side::Data && w > 0; }
};

// What one reading gave. The pixels are only there while a view holds on to it.
struct Meta {
  SideInfo side[2];
  bool svg = false;   // sizes in CSS px
  double scale = 1;   // bitmap pixels per unit of the natural size, the same for both sides
  int64_t differ = 0, total = 0;  // pixels (of the bitmaps)
  bool equal = false;  // the same bytes (compared, not by their hashes: a file can be made to have another one's)
  bool Both() const { return side[0].Shown() && side[1].Shown(); }
  bool SameFile() const { return Both() && equal; }
  int CanvasW() const { return std::max(side[0].Shown() ? side[0].w : 0, side[1].Shown() ? side[1].w : 0); }
  int CanvasH() const { return std::max(side[0].Shown() ? side[0].h : 0, side[1].Shown() ? side[1].h : 0); }
};
struct Region {
  float x, y, w, h;  // in natural units
};
struct Shot {
  Meta meta;
  std::shared_ptr<ImageView::Pixels> px[2];
  int maskW = 0, maskH = 0;
  std::vector<uint8_t> mask;  // 8 bit opacity per pixel of the common canvas: how much it differs
  std::vector<Region> regions;
};
}  // namespace

struct State {
  Spec spec;
  Meta meta;             // of the last reading (kept when the pixels are not)
  bool read = false;     // meta says something
  std::weak_ptr<Shot> shot;
  bool reading = false, again = false;
  uint64_t since = 0;    // the reading started (NowMs)
  wstring error;         // the reading itself failed (no memory)
  // the view, kept over refreshes and tab switches
  int mode = kSide;
  bool fit = true;
  float zoom = 1, panX = 0, panY = 0;
  float split = 0.5f;    // the divider, as a part of the view's width
};

namespace {
// ---------------------------------------------------------------- reading (workers)
uint64_t Hash(const string& s) {
  uint64_t h = 0x9E3779B97F4A7C15ull ^ s.size();
  size_t i = 0;
  for (; i + 8 <= s.size(); i += 8) {
    uint64_t v;
    memcpy(&v, s.data() + i, 8);
    h = (h ^ v) * 0xff51afd7ed558ccdull;
    h ^= h >> 32;
  }
  for (; i < s.size(); i++) h = (h ^ (uint8_t)s[i]) * 0x100000001b3ull;
  return h ^ (h >> 29);
}

Side Fail(const wstring& why) {
  Side s;
  s.state = Side::Failed;
  s.note = why;
  return s;
}
wstring TooLarge(uint64_t n) { return L"文件过大，无法比较 (" + FormatSize(n) + L")"; }

bool ReadFileBytes(const wstring& path, Side& s) {
  // a program may be writing it at this moment: a few more tries before it is called unreadable
  for (int i = 0;; i++) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) {
      DWORD e = GetLastError();
      if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return s.state = Side::Absent, true;
      return s = Fail(L"无法读取文件: " + PathName(path)), false;
    }
    uint64_t n = ((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    if (n > kMaxBytes) return s = Fail(TooLarge(n)), false;
    if (!(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && ReadAll(path, s.bytes, kMaxBytes)) return s.state = Side::Data, true;
    if (i == 4) return s = Fail(L"无法读取文件: " + PathName(path)), false;
    Sleep(200);
  }
}

// `dir`: a folder of the repository the bytes come from
void ResolveLfs(Side& s, const wstring& dir) {
  if (s.state != Side::Data || s.bytes.size() > 1024 || s.bytes.rfind("version https://git-lfs.github.com/spec/", 0) != 0) return;
  size_t p = s.bytes.find("oid sha256:");
  string oid;
  if (p != string::npos)
    for (p += 11; p < s.bytes.size() && isxdigit((uint8_t)s.bytes[p]); p++) oid += s.bytes[p];
  uint64_t size = 0;
  if (size_t q = s.bytes.find("\nsize "); q != string::npos) size = _strtoui64(s.bytes.c_str() + q + 6, nullptr, 10);
  if (oid.size() == 64) {
    ProcResult r = Git(dir, L"rev-parse --git-common-dir");
    wstring g = NormPath(Trim(Widen(r.out)));
    if (r.ok() && !g.empty()) {
      if (g.size() < 2 || (g[1] != L':' && g[0] != L'\\')) g = PathJoin(dir, g);  // (relative to the folder asked in)
      wstring id = Widen(oid), file = PathJoin(g, L"lfs\\objects\\" + id.substr(0, 2) + L"\\" + id.substr(2, 2) + L"\\" + id);
      Side o;
      if (IsFile(file) && ReadFileBytes(file, o) && o.state == Side::Data) return void(s = std::move(o));
    }
  }
  s = Fail(L"此版本是 Git LFS 指针" + (size ? L"，图片本身 (" + FormatSize(size) + L") 不在本地" : wstring(L"，图片本身不在本地")) +
           L"。可以在终端运行 git lfs fetch --all 取得。");
}

// ---------------------------------------------------------------- decoding (workers)
bool LooksSvg(const string& b) {
  size_t i = b.rfind("\xEF\xBB\xBF", 0) == 0 ? 3 : 0;
  while (i < b.size() && isspace((uint8_t)b[i])) i++;
  if (i < b.size() && b[i] == '<') return b.find("<svg") != string::npos;
  return b.size() > 4 && (uint8_t)b[0] >= 0xFE && (uint8_t)b[1] >= 0xFE;  // UTF-16: no raster format starts like that
}

// Drawn with a Direct2D of its own: a factory made for one thread must not be used by another (gfx's is the UI's).
std::shared_ptr<ImageView::Pixels> DrawSvg(const string& text, float w, float h, double scale, wstring& err) {
  struct Co {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Co() {
      if (SUCCEEDED(hr)) CoUninitialize();
    }
  } co;
  const UINT pw = std::max(1u, (UINT)std::lround(w * scale)), ph = std::max(1u, (UINT)std::lround(h * scale));
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICBitmap> bmp;
  ComPtr<ID2D1Factory1> d2d;
  ComPtr<ID2D1RenderTarget> rt;
  ComPtr<ID2D1DeviceContext5> dc;
  HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
  if (SUCCEEDED(hr)) hr = wic->CreateBitmap(pw, ph, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
  if (SUCCEEDED(hr)) hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(d2d.GetAddressOf()));
  auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
  if (SUCCEEDED(hr))
    hr = d2d->CreateWicBitmapRenderTarget(bmp.Get(), D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, pf, 96, 96), &rt);
  if (SUCCEEDED(hr)) hr = rt.As(&dc);
  if (hr == E_OUTOFMEMORY) return err = kNoMemText, nullptr;
  if (FAILED(hr)) return err = L"此系统不支持 SVG 渲染 (需要 Windows 10 1703 或更高版本)", nullptr;
  ComPtr<IStream> stream;
  stream.Attach(SHCreateMemStream((const BYTE*)text.data(), (UINT)text.size()));
  ComPtr<ID2D1SvgDocument> doc;
  if (!stream || FAILED(dc->CreateSvgDocument(stream.Get(), D2D1::SizeF(w, h), &doc)))
    return err = L"无法渲染此 SVG (语法错误或使用了不受支持的特性)", nullptr;
  SvgFitRoot(doc.Get(), w, h);
  dc->BeginDraw();
  dc->Clear(D2D1::ColorF(0, 0, 0, 0));
  dc->SetTransform(D2D1::Matrix3x2F::Scale(pw / w, ph / h));
  dc->DrawSvgDocument(doc.Get());
  if (FAILED(dc->EndDraw())) return err = L"无法渲染此 SVG (语法错误或使用了不受支持的特性)", nullptr;
  auto px = std::make_shared<ImageView::Pixels>();
  px->w = (int)pw, px->h = (int)ph, px->scale = scale, px->format = L"SVG";
  px->data.resize((size_t)pw * ph * 4);
  if (FAILED(bmp->CopyPixels(nullptr, pw * 4, (UINT)px->data.size(), px->data.data()))) return err = L"无法渲染此 SVG", nullptr;
  return px;
}

// How much the two pictures differ, pixel by pixel on a canvas that holds both (they share the top left corner), and
// where: neighbouring tiles with a difference are taken together, so that one changed dot in a large screenshot shows.
void Compare(Shot& s) {
  const auto &a = *s.px[0], &b = *s.px[1];
  const int W = std::max(a.w, b.w), H = std::max(a.h, b.h);
  s.maskW = W, s.maskH = H;
  s.meta.total = (int64_t)W * H;
  if (s.meta.SameFile()) return;  // (no mask)
  s.mask.assign((size_t)W * H, 0);
  const int tile = std::max(8, (std::max(W, H) + kMaxTiles - 1) / kMaxTiles), tw = (W + tile - 1) / tile, th = (H + tile - 1) / tile;
  struct Box {
    int x0 = INT_MAX, y0 = INT_MAX, x1 = -1, y1 = -1;
    void Add(const Box& o) {
      x0 = std::min(x0, o.x0), y0 = std::min(y0, o.y0), x1 = std::max(x1, o.x1), y1 = std::max(y1, o.y1);
    }
  };
  std::vector<Box> tiles((size_t)tw * th);
  int64_t differ = 0;
  for (int y = 0; y < H; y++) {
    const uint8_t* pa = y < a.h ? a.data.data() + (size_t)y * a.w * 4 : nullptr;
    const uint8_t* pb = y < b.h ? b.data.data() + (size_t)y * b.w * 4 : nullptr;
    uint8_t* m = s.mask.data() + (size_t)y * W;
    for (int x = 0; x < W; x++) {
      const bool ina = pa && x < a.w, inb = pb && x < b.w;
      int d = 0;
      if (ina && inb) {
        const uint8_t *u = pa + x * 4, *v = pb + x * 4;
        if (*(const uint32_t*)u == *(const uint32_t*)v) continue;
        for (int k = 0; k < 4; k++) d = std::max(d, std::abs(u[k] - v[k]));
      } else if (ina || inb) d = 255;  // only one of them reaches here
      else continue;
      differ++;
      m[x] = (uint8_t)(80 + std::min(175, d * 3));  // (a difference of 1 can be seen too)
      Box& t = tiles[(size_t)(y / tile) * tw + x / tile];
      t.Add({x, y, x, y});
    }
  }
  s.meta.differ = differ;
  if (!differ) return s.mask.clear(), s.mask.shrink_to_fit();
  std::vector<int> stack;
  for (int i = 0; i < tw * th; i++) {
    if (tiles[i].x1 < 0) continue;
    Box box;
    stack.assign(1, i);
    while (!stack.empty()) {
      int k = stack.back();
      stack.pop_back();
      if (tiles[k].x1 < 0) continue;
      box.Add(std::exchange(tiles[k], Box{}));
      for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++) {
          int nx = k % tw + dx, ny = k / tw + dy;
          if (nx >= 0 && ny >= 0 && nx < tw && ny < th && tiles[(size_t)ny * tw + nx].x1 >= 0) stack.push_back(ny * tw + nx);
        }
    }
    const float k = (float)(1 / s.meta.scale);
    s.regions.push_back({box.x0 * k, box.y0 * k, (box.x1 + 1 - box.x0) * k, (box.y1 + 1 - box.y0) * k});
  }
}

// `had`: the last reading's pixels are still shown: null when both files are the same as then.
std::shared_ptr<Shot> Read(const Spec& spec, const Meta* had) {
  auto s = std::make_shared<Shot>();
  Meta& m = s->meta;
  Side in[2];
  string svg[2];
  wstring err;
  bool same = had != nullptr;
  for (int i = 0; i < 2; i++) {
    auto& r = i ? spec.right : spec.left;
    if (r) in[i] = r();
    SideInfo& si = m.side[i];
    si.state = in[i].state, si.note = in[i].note;
    if (in[i].state == Side::Data) si.size = in[i].bytes.size(), si.hash = Hash(in[i].bytes);
    if (had) {
      const SideInfo& o = had->side[i];
      // (a side that could not be decoded has its bytes' hash all the same)
      same = same && o.size == si.size && o.hash == si.hash && (si.size || (o.state == si.state && o.note == si.note));
    }
  }
  if (same) return nullptr;
  m.equal = in[0].state == Side::Data && in[1].state == Side::Data && in[0].bytes == in[1].bytes;
  int rasters = 0, svgs = 0;
  float sw[2] = {}, sh[2] = {};
  for (int i = 0; i < 2; i++) {
    SideInfo& si = m.side[i];
    if (in[i].state != Side::Data) continue;
    auto fail = [&](const wstring& why) {
      si.state = Side::Failed, si.note = why, si.w = si.h = 0;
      in[i].bytes = string();
    };
    if (in[i].bytes.empty()) {
      fail(L"文件是空的");
    } else if (LooksSvg(in[i].bytes)) {
      string text;
      if (!DecodeText(in[i].bytes, text) || !SvgNaturalSize(text, sw[i], sh[i])) {
        fail(L"不是有效的 SVG 文档");
        continue;
      }
      if (SvgTooComplex(text)) {
        fail(kSvgTooComplex);
        continue;
      }
      svg[i] = SvgPrepare(text);
      si.w = std::max(1, (int)std::lround(sw[i])), si.h = std::max(1, (int)std::lround(sh[i])), si.format = L"SVG";
      svgs++;
    } else {
      auto px = ImageView::DecodeBytes(in[i].bytes, err, {.maxPixels = kMaxPixels, .sizeOnly = true});
      if (!px) {
        // (HEIC and AVIF, boxes with "ftyp" first, may only lack their decoder; the rest is not a picture at all)
        fail(in[i].bytes.size() < 8 || in[i].bytes.compare(4, 4, "ftyp") ? wstring(L"无法解码: 内容不是图片，或者文件已损坏") : err);
        continue;
      }
      si.w = px->srcW, si.h = px->srcH, si.format = px->format, si.frames = px->frames;
      rasters++;
    }
  }
  m.svg = svgs && !rasters;
  // One scale for both, so that a pixel of the one lies on the same pixel of the other. A drawing gets more pixels than
  // its size says: zoomed in it stays sharp.
  int cw = m.CanvasW(), ch = m.CanvasH();
  if (cw) {
    double k = m.svg ? std::clamp(2048.0 / std::max(cw, ch), 1.0, 4.0) : 1.0;
    m.scale = std::min({k, 16384.0 / std::max(cw, ch), std::sqrt(kMaxPixels / ((double)cw * ch))});
  }
  for (int i = 0; i < 2; i++) {
    SideInfo& si = m.side[i];
    if (!si.Shown()) continue;
    s->px[i] = !svg[i].empty() ? DrawSvg(svg[i], sw[i], sh[i], m.scale, err)
                               : ImageView::DecodeBytes(in[i].bytes, err, {.maxPixels = kMaxPixels, .scale = m.scale});
    if (!s->px[i]) si.state = Side::Failed, si.note = err, si.w = si.h = 0;
    in[i].bytes = string();  // (not both files and both pictures at once)
  }
  if (m.Both()) Compare(*s);
  return s;
}

State* Of(const Doc* d) { return d && d->kind == DocKind::ImageCmp ? d->imgCmp.get() : nullptr; }

template <class F>
void EachView(const Doc* d, F f) {
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (auto& v = g_wb->Group(i)->imgCmp; v && v->Current() == d) f(v.get());
}
}  // namespace

// ---------------------------------------------------------------- the view
namespace {
class CmpView final : public View {
 public:
  explicit CmpView(EditorGroup* g) : group_(g) {}
  void SetDoc(DocPtr d) override;
  Doc* Current() const override { return doc_.get(); }
  void StatusItems(std::vector<StatusItem>& R) override;
  wstring Remote(const wstring& op, const wstring& arg) override;
  void Got(std::shared_ptr<Shot> s);  // a reading ended (null: with nothing new)
  void Key(int how);                  // 1 in, -1 out, 0 fit, 2 actual size
  void SetMode(int m);
  void Menu();

 protected:
  void Paint(Canvas& c) override;
  void TargetGone(ID2D1RenderTarget* rt) override {
    if (rt == rtKey_) DropBitmaps();
  }
  void Resized() override {
    ClampPan();
    Changed();
  }
  void Wheel(float n, bool horizontal, unsigned mods) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  bool KeyDown(UINT vk, unsigned mods) override;
  HCURSOR CursorAt(float x, float y) override;
  void FocusChanged(bool f) override {
    if (f) g_wb->SetActiveGroup(group_);
  }
  void Timer(UINT_PTR id) override {
    KillTimer(hwnd, id);
    Invalidate();  // (正在读取… once it takes that long)
  }

 private:
  static constexpr float kBarH = 34, kLabelH = 40;
  EditorGroup* group_;
  DocPtr doc_;
  std::shared_ptr<Shot> shot_;
  ID2D1RenderTarget* rtKey_ = nullptr;
  ComPtr<ID2D1RenderTarget> rtRef_;
  ComPtr<ID2D1Bitmap> bmp_[2], mask_;
  ComPtr<ID2D1BitmapBrush> checker_;
  bool checkerDark_ = false;
  ComPtr<IDWriteTextFormat> wrap_;
  struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool In(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
  };
  Rect btn_[kModes];
  int hoverBtn_ = -1;
  bool hoverLine_ = false;
  enum { kNone, kPan, kLine } drag_ = kNone;
  float dragX_ = 0, dragY_ = 0, dragPanX_ = 0, dragPanY_ = 0;

  State* S() const { return Of(doc_.get()); }
  const Meta& M() const { return S()->meta; }
  int ModeNow() const { return M().Both() ? S()->mode : kSide; }  // (one picture only: nothing to lay over it)
  Rect Body() const { return {0, kBarH + kLabelH, W(), std::max(0.f, H() - kBarH - kLabelH)}; }
  Rect Frame(int i) const {  // where side i is drawn (one frame for both unless side by side)
    Rect b = Body();
    if (ModeNow() != kSide) return b;
    float half = std::floor(b.w / 2);
    return i ? Rect{half + 1, b.y, b.w - half - 1, b.h} : Rect{0, b.y, half, b.h};
  }
  float Unit() const { return M().svg ? 1.f : 96.f / dpi; }  // DIPs per natural unit at 100% (one pixel is one screen pixel)
  float Scale() const;
  Rect ImageRect(int i, const Rect& f) const;
  bool Overflows() const;
  void ClampPan();
  void SetZoom(float z, float cx, float cy);
  void ZoomAt(float factor, float x, float y) { SetZoom(Scale() * factor, x, y); }
  float LineX() const { return std::round(Body().w * S()->split); }
  void SetLine(float x);
  int HitBtn(float x, float y) const;
  bool OnLine(float x, float y) const {
    return ModeNow() == kSlide && Body().In(x, y) && std::abs(x - LineX()) <= 6;
  }
  void Changed() {
    EachView(doc_.get(), [](View* v) { v->Invalidate(); });
    if (g_wb->ActiveGroup() == group_) g_wb->UpdateStatus();
  }
  void DropBitmaps() {
    bmp_[0].Reset(), bmp_[1].Reset(), mask_.Reset(), checker_.Reset();
    rtRef_.Reset();
    rtKey_ = nullptr;
  }
  ID2D1Bitmap* Bitmap(int i);
  void PaintHeader(Canvas& c);
  void PaintSide(Canvas& c, int i, const Rect& f, float opacity = 1);
  void PaintNote(Canvas& c, int i, const Rect& f);
  void Checker(Canvas& c, const Rect& r);
  wstring Summary(bool brief) const;
  static wstring Facts(const Meta& m, int i);
};

// Reads the two versions of a tab that is shown, unless that is under way (then once more after it).
void Load(const DocPtr& d) {
  State* s = Of(d.get());
  if (!s) return;
  if (s->reading) return void(s->again = true);
  if (s->read && s->spec.renew) {
    Spec n = s->spec;
    if (s->spec.renew(n)) {
      bool named = n.title != d->title;
      s->spec = std::move(n);
      d->title = s->spec.title;
      d->tip = s->spec.leftLabel + L" ↔ " + s->spec.rightLabel;
      if (named) g_wb->UpdateTitle();
      for (int i = 0; i < g_wb->GroupCount(); i++) g_wb->Group(i)->Invalidate();
      EachView(d.get(), [](View* v) { v->Invalidate(); });
    }
  }
  s->reading = true;
  s->since = NowMs();
  struct R {
    std::shared_ptr<Shot> shot;
    bool failed = false;
  };
  auto r = std::make_shared<R>();
  std::shared_ptr<Meta> had = s->read && s->shot.lock() ? std::make_shared<Meta>(s->meta) : nullptr;
  std::weak_ptr<Doc> weak = d;
  StartJob([r, had, spec = s->spec] { r->shot = Read(spec, had.get()); }, [r, had, weak] {
    DocPtr d = weak.lock();
    State* s = Of(d.get());
    if (!s) return;
    s->reading = false;
    s->error = r->failed ? wstring(L"无法读取图片: ") + kNoMemText : L"";
    if (r->shot) {
      s->meta = r->shot->meta;
      s->read = true;
      s->shot = r->shot;
    }
    bool shown = false, bare = !r->failed && !r->shot && !s->shot.lock();
    EachView(d.get(), [&](View* v) {
      shown = true;
      ((CmpView*)v)->Got(r->shot);
    });
    if (r->failed && shown && s->shot.lock()) TellNoMemory(L"无法重新读取图片");  // (the view goes on showing the last ones)
    // asked for meanwhile, or shown again after its pixels had been let go
    if (std::exchange(s->again, false) || (bare && shown))
      if (shown) Load(d);
  }, NoMemResult([r] { r->failed = true; }));
}

void CmpView::SetDoc(DocPtr d) {
  if (d == doc_) return;
  if (drag_ != kNone) drag_ = kNone, Capture(false);
  DropBitmaps();
  shot_.reset();
  doc_ = std::move(d);
  hoverBtn_ = -1, hoverLine_ = false;
  if (!doc_) {
    DropTarget();
    return;
  }
  shot_ = S()->shot.lock();  // (the other group shows it)
  if (!shot_) {
    Load(doc_);  // read each time it comes into view: the files may have changed since
    SetTimer(hwnd, 1, 250, nullptr);
  }
  ClampPan();
  Invalidate();
}

void CmpView::Got(std::shared_ptr<Shot> s) {
  if (s) {
    DropBitmaps();
    shot_ = std::move(s);
    ClampPan();
  } else if (!shot_) shot_ = S()->shot.lock();
  Changed();
}

// ---- geometry
float CmpView::Scale() const {
  const State& s = *S();
  if (!s.fit) return s.zoom;
  Rect f = Frame(0);
  float cw = M().CanvasW() * Unit(), ch = M().CanvasH() * Unit();
  if (cw <= 0 || ch <= 0) return 1;
  float k = std::min((f.w - 24) / cw, (f.h - 24) / ch);
  if (!M().svg) k = std::min(k, 1.f);  // (as in the image view: a small picture is not blown up)
  return std::max(k, 0.001f);
}

// Both pictures start at the same corner of a canvas that holds either, so what did not move is at the same place
CmpView::Rect CmpView::ImageRect(int i, const Rect& f) const {
  const State& s = *S();
  float k = Scale() * Unit(), cw = M().CanvasW() * k, ch = M().CanvasH() * k;
  float x = f.x + (f.w - cw) / 2 + (s.fit ? 0 : s.panX), y = f.y + (f.h - ch) / 2 + (s.fit ? 0 : s.panY);
  if (i < 0) return {x, y, cw, ch};  // the canvas
  return {x, y, M().side[i].w * k, M().side[i].h * k};
}

bool CmpView::Overflows() const {
  Rect f = Frame(0), r = ImageRect(-1, f);
  return !S()->fit && (r.w > f.w || r.h > f.h);
}

void CmpView::ClampPan() {
  State* s = S();
  if (!s || !s->read || W() <= 0) return;
  Rect f = Frame(0);
  float w = M().CanvasW() * s->zoom * Unit(), h = M().CanvasH() * s->zoom * Unit();
  float mx = w <= f.w ? 0 : (w - f.w) / 2 + 16, my = h <= f.h ? 0 : (h - f.h) / 2 + 16;
  s->panX = std::clamp(s->panX, -mx, mx);
  s->panY = std::clamp(s->panY, -my, my);
}

void CmpView::SetZoom(float z, float cx, float cy) {
  State& s = *S();
  if (!s.read || !M().CanvasW()) return;
  Rect f = Frame(ModeNow() == kSide && cx >= Frame(1).x ? 1 : 0), r = ImageRect(-1, f);
  float old = Scale();
  z = std::clamp(z, 0.02f, 64.f);
  float ix = (cx - r.x) / old, iy = (cy - r.y) / old;  // the point under the cursor stays there
  s.fit = false;
  s.zoom = z;
  s.panX = cx - ix * z - (f.x + (f.w - M().CanvasW() * Unit() * z) / 2);
  s.panY = cy - iy * z - (f.y + (f.h - M().CanvasH() * Unit() * z) / 2);
  ClampPan();
  Changed();
}

void CmpView::Key(int how) {
  Rect f = Frame(0);
  float cx = f.x + f.w / 2, cy = f.y + f.h / 2;
  if (how == 1) ZoomAt(1.25f, cx, cy);
  else if (how == -1) ZoomAt(0.8f, cx, cy);
  else if (how == 2) SetZoom(1, cx, cy);
  else {
    State& s = *S();
    s.fit = true;
    s.panX = s.panY = 0;
    Changed();
  }
}

void CmpView::SetMode(int m) {
  if (!M().Both()) return;
  S()->mode = (m + kModes) % kModes;
  ClampPan();
  Changed();
}

void CmpView::SetLine(float x) {
  if (W() <= 0) return;
  S()->split = std::clamp(x / W(), 0.f, 1.f);
  Invalidate();
}

// ---- painting
wstring CmpView::Facts(const Meta& m, int i) {
  const SideInfo& s = m.side[i];
  if (s.state == Side::Absent) return L"无此文件";
  wstring t;
  if (s.Shown()) t = Format(L"%d × %d · ", s.w, s.h) + (s.format.empty() ? L"" : s.format + L" · ");
  if (s.size || s.Shown()) t += FormatSize(s.size);
  if (s.Shown() && s.frames > 1) t += Format(L" · %d 帧，仅比较第一帧", s.frames);
  if (s.Shown() && m.scale < 1) t += L" · 缩小后比较";
  return t;
}

wstring CmpView::Summary(bool brief) const {
  const Meta& m = M();
  if (!S()->read) return L"";
  if (m.side[0].state == Side::Absent && m.side[1].state == Side::Absent) return L"";
  if (m.side[0].state == Side::Absent) return L"新增";
  if (m.side[1].state == Side::Absent) return L"已删除";
  if (!m.Both()) return L"";
  if (m.SameFile()) return brief ? L"相同" : L"两个版本内容相同";
  if (!m.differ) return brief ? L"像素相同" : m.scale < 1 ? L"缩小后像素相同，文件内容不同" : L"像素相同，文件内容不同";
  double p = 100.0 * m.differ / std::max<int64_t>(1, m.total);
  wstring pct = p < 0.01 ? L"不到 0.01%" : p < 10 ? Format(L"%.2f%%", p) : Format(L"%.1f%%", p);
  if (brief) return pct + L" 不同";
  // (a drawing, or pictures scaled down to be compared: the bitmaps' pixels are not the file's)
  if (m.scale != 1) return pct + L" 的画面不同";
  return FormatCount(m.differ) + L" 个像素不同 (" + pct + L")";
}

void CmpView::PaintHeader(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), kBarH + kLabelH, t.tabActiveBg);
  c.Line(0, kBarH + kLabelH - 0.5f, W(), kBarH + kLabelH - 0.5f, t.border);
  auto* f = gfx::Fmt(gfx::Role::UI);
  auto* sub = gfx::Fmt(gfx::Role::UISmall);
  static const wchar_t* names[kModes] = {L"并排", L"滑块", L"差异"};
  float x = 8;
  const bool both = M().Both();
  for (int i = 0; i < kModes; i++) {
    float w = gfx::TextWidth(names[i], f) + 18;
    btn_[i] = {x, 5, w, 24};
    bool on = ModeNow() == i, dis = i != kSide && !both;
    if (on) c.FillRound(x, 5, w, 24, 4, t.dark ? Alpha(t.accent, 0.35f) : Alpha(t.accent, 0.18f));
    else if (hoverBtn_ == i && !dis) c.FillRound(x, 5, w, 24, 4, t.hover);
    c.Text(names[i], x, 5, w, 24, dis ? t.fgDisabled : t.fg, f, DWRITE_TEXT_ALIGNMENT_CENTER);
    x += w + 2;
  }
  // the outcome, in as many words as there is room for
  wstring sum = Summary(false);
  if (gfx::TextWidth(sum, f) + 12 > W() - x - 10) sum = Summary(true);
  if (float w = gfx::TextWidth(sum, f); w + 12 <= W() - x - 6) c.Text(sum, W() - w - 12, 0, w + 4, kBarH, t.fgMuted, f);
  // the two versions
  float half = std::floor(W() / 2);
  for (int i = 0; i < 2; i++) {
    float x0 = i ? half + 1 : 0, w = (i ? W() - half - 1 : half) - 18;
    if (w < 16) continue;
    c.FillRound(x0 + 8, kBarH + 5, 3, 28, 1.5f, i ? t.gitAdded : t.gitDeleted);
    c.Text(i ? S()->spec.rightLabel : S()->spec.leftLabel, x0 + 17, kBarH + 1, w, 19, t.fg, f);
    if (S()->read) c.Text(Facts(M(), i), x0 + 17, kBarH + 19, w, 17, t.fgMuted, sub);
  }
}

void CmpView::Checker(Canvas& c, const Rect& r) {
  if (!checker_) {
    uint32_t a = g_theme.dark ? 0xFF2B2B2B : 0xFFFFFFFF, b = g_theme.dark ? 0xFF3A3A3A : 0xFFE6E6E6, pix[4] = {a, b, b, a};
    ComPtr<ID2D1Bitmap> cb;
    auto bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(c.rt->CreateBitmap(D2D1::SizeU(2, 2), pix, 8, bp, &cb))) return;
    c.rt->CreateBitmapBrush(cb.Get(), D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP,
                                                                  D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR), &checker_);
    if (!checker_) return;
  }
  checker_->SetTransform(D2D1::Matrix3x2F::Scale(8, 8) * D2D1::Matrix3x2F::Translation(r.x, r.y));
  c.rt->FillRectangle(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), checker_.Get());
}

ID2D1Bitmap* CmpView::Bitmap(int i) {
  if (!bmp_[i] && shot_ && shot_->px[i]) {
    auto& p = *shot_->px[i];
    auto bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
    rtKey_->CreateBitmap(D2D1::SizeU(p.w, p.h), p.data.data(), p.w * 4, bp, &bmp_[i]);
  }
  return bmp_[i].Get();
}

void CmpView::PaintNote(Canvas& c, int i, const Rect& f) {
  const SideInfo& s = M().side[i];
  if (f.w < 30 || f.h < 30) return;
  if (!wrap_) {
    wrap_ = gfx::MakeFormat(gfx::UiFont(), 13, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
    if (wrap_) wrap_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  }
  float my = f.y + f.h / 2;
  bool absent = s.state == Side::Absent;
  c.Icon(absent ? ic::FileMedia : ic::Warning, f.x + f.w / 2, my - 24, Alpha(g_theme.fgMuted, 0.6f), gfx::Role::IconLarge);
  c.Text(absent ? L"此版本中没有这个文件" : s.note, f.x + 12, my + 8, f.w - 24, std::max(0.f, f.h / 2 - 12), g_theme.fgMuted,
         wrap_.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
}

void CmpView::PaintSide(Canvas& c, int i, const Rect& f, float opacity) {
  if (!M().side[i].Shown()) return PaintNote(c, i, f);
  if (Canvas::rec) return;  // (asked for its texts only)
  Rect r = ImageRect(i, f);
  Checker(c, r);
  ID2D1Bitmap* b = Bitmap(i);
  if (!b) {
    c.Text(shot_ ? L"图片过大，无法显示" : L"", f.x, f.y, f.w, f.h, g_theme.fgMuted, gfx::Fmt(gfx::Role::UI), DWRITE_TEXT_ALIGNMENT_CENTER);
    return;
  }
  D2D1_RECT_F dst = D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h);
  float ratio = r.w * dpi / 96.f / std::max(1u, b->GetPixelSize().width);  // screen pixels per pixel of the bitmap
  ComPtr<ID2D1DeviceContext> dc;
  c.rt->QueryInterface(IID_PPV_ARGS(&dc));
  if (dc)
    dc->DrawBitmap(b, &dst, opacity,
                   ratio >= 3 && !M().svg ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR
                   : ratio < 1            ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC
                                          : D2D1_INTERPOLATION_MODE_LINEAR,
                   nullptr, nullptr);
  else c.rt->DrawBitmap(b, dst, opacity, ratio >= 3 ? D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

void CmpView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.editorBg);
  State* s = S();
  if (!s) return;
  if (checkerDark_ != t.dark) checker_.Reset(), checkerDark_ = t.dark;
  // (not for a screen reader's question, which is painted elsewhere: the pictures would be handed to Direct2D for it,
  // and for the window again)
  if (c.rt != rtKey_ && !Canvas::rec) {
    DropBitmaps();
    rtKey_ = c.rt, rtRef_ = c.rt;
  }
  PaintHeader(c);
  Rect body = Body();
  auto say = [&](const wstring& m) {
    c.Text(m, body.x + 12, body.y, body.w - 24, body.h, t.fgMuted, gfx::Fmt(gfx::Role::UI), DWRITE_TEXT_ALIGNMENT_CENTER);
  };
  if (!shot_) {
    if (!s->reading && !s->error.empty()) say(s->error);
    else if (NowMs() - s->since >= 200) say(L"正在加载图片...");  // (sooner it would only flicker)
    return;
  }
  const int mode = ModeNow();
  c.PushClip(body.x, body.y, body.w, body.h);
  if (mode == kSide) {
    for (int i = 0; i < 2; i++) {
      Rect f = Frame(i);
      c.PushClip(f.x, f.y, f.w, f.h);
      PaintSide(c, i, f);
      c.PopClip();
    }
    float mid = Frame(1).x - 0.5f;
    c.Line(mid, body.y, mid, body.y + body.h, t.border);
  } else if (mode == kSlide) {
    float lx = LineX();
    c.PushClip(0, body.y, lx, body.h);
    PaintSide(c, 0, body);
    c.PopClip();
    c.PushClip(lx, body.y, body.w - lx, body.h);
    PaintSide(c, 1, body);
    c.PopClip();
    float cx = std::clamp(lx, 1.f, std::max(1.f, body.w - 1)), cy = body.y + body.h / 2;
    bool hot = hoverLine_ || drag_ == kLine;
    c.Fill(cx - 1, body.y, 2, body.h, t.accent);
    c.FillRound(cx - 11, cy - 11, 22, 22, 11, hot ? t.buttonHover : t.accent);
    c.Icon(ic::ChevronRight, cx + 5, cy, t.buttonFg, gfx::Role::IconSmall);
    c.Line(cx - 3, cy - 4, cx - 7, cy, t.buttonFg, 1.2f);  // (the font has no chevron to the left among ours)
    c.Line(cx - 7, cy, cx - 3, cy + 4, t.buttonFg, 1.2f);
  } else {
    // the new version pale, what differs in it in colour
    PaintSide(c, 1, body, 0.3f);
    Rect r = ImageRect(-1, body);
    D2D1_COLOR_F mark = t.dark ? Hex(0xFF5C8A) : Hex(0xE0115F);
    if (!shot_->mask.empty() && !Canvas::rec) {
      if (!mask_) {
        auto bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
        c.rt->CreateBitmap(D2D1::SizeU(shot_->maskW, shot_->maskH), shot_->mask.data(), shot_->maskW, bp, &mask_);
      }
      if (mask_) {
        D2D1_ANTIALIAS_MODE aa = c.rt->GetAntialiasMode();
        c.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);  // (FillOpacityMask draws in no other)
        D2D1_RECT_F dst = D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h);
        c.rt->FillOpacityMask(mask_.Get(), c.B(mark), D2D1_OPACITY_MASK_CONTENT_GRAPHICS, &dst, nullptr);
        c.rt->SetAntialiasMode(aa);
      }
      // a few changed dots in a large picture are lost at a small scale: framed
      float k = Scale() * Unit();
      if (shot_->regions.size() <= 200)
        for (auto& g : shot_->regions) c.StrokeRound(r.x + g.x * k - 4, r.y + g.y * k - 4, g.w * k + 8, g.h * k + 8, 3, Alpha(mark, 0.9f), 1.5f);
    }
    c.Stroke(r.x, r.y, r.w, r.h, Alpha(t.fgMuted, 0.4f));
  }
  c.PopClip();
}

// ---- input
int CmpView::HitBtn(float x, float y) const {
  for (int i = 0; i < kModes; i++)
    if (btn_[i].In(x, y)) return i;
  return -1;
}

void CmpView::Wheel(float n, bool horizontal, unsigned) {
  if (!S() || !shot_) return;
  if (horizontal) {
    S()->panX -= n * 60;
    ClampPan();
    return Changed();
  }
  POINT p;
  GetCursorPos(&p);
  ScreenToClient(hwnd, &p);
  ZoomAt(std::pow(1.25f, n), Dip(p.x), Dip(p.y));
}

void CmpView::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  HideTip();
  Focus();
  if (!S()) return;
  if (int i = HitBtn(x, y); i >= 0) {
    if (b == 0) SetMode(i);
    return;
  }
  if (!shot_ || !Body().In(x, y)) return;
  if (b == 1) return Menu();
  if (b != 0) return;
  if (OnLine(x, y)) drag_ = kLine;
  else if (dbl) {
    if (S()->fit && Scale() < 0.999f) SetZoom(1, x, y);
    else Key(0);
    return;
  } else if (Overflows()) drag_ = kPan;
  else if (ModeNow() == kSlide) drag_ = kLine, SetLine(x);  // nothing to move: the divider comes to the mouse
  else return;
  dragX_ = x, dragY_ = y;
  dragPanX_ = S()->panX, dragPanY_ = S()->panY;
  Capture(true);
}

void CmpView::MouseMove(float x, float y, unsigned) {
  if (!S()) return;
  if (drag_ == kLine) return SetLine(x);
  if (drag_ == kPan) {
    S()->panX = dragPanX_ + (x - dragX_);
    S()->panY = dragPanY_ + (y - dragY_);
    ClampPan();
    EachView(doc_.get(), [](View* v) { v->Invalidate(); });
    return;
  }
  int b = HitBtn(x, y);
  bool line = OnLine(x, y);
  if (b != hoverBtn_ || line != hoverLine_) {
    hoverBtn_ = b, hoverLine_ = line;
    Invalidate();
  }
  static const wchar_t* tips[kModes] = {L"两个版本并排，一起缩放和移动 (M 切换)", L"两个版本叠在一起，拖动分隔线对照：左边旧，右边新 (M 切换)",
                                        L"淡显新版本，标出不同的像素 (M 切换)"};
  if (b >= 0) ShowTip(hwnd, b != kSide && !M().Both() ? L"只有一个版本可以显示" : tips[b]);
  else if (line) ShowTip(hwnd, L"拖动对照两个版本 (Shift+←/→)");
  else if (y >= kBarH && y < kBarH + kLabelH) {
    int i = x > W() / 2;
    wstring facts = S()->read ? Facts(M(), i) : L"";
    ShowTip(hwnd, (i ? S()->spec.rightLabel : S()->spec.leftLabel) + (facts.empty() ? L"" : L"\n" + facts));
  } else if (y < kBarH && x > btn_[kModes - 1].x + btn_[kModes - 1].w && !Summary(false).empty()) ShowTip(hwnd, Summary(false));
  else HideTip();
}

void CmpView::MouseUp(float, float, int, unsigned) {
  if (drag_ == kNone) return;
  drag_ = kNone;
  Capture(false);
  Invalidate();
}

void CmpView::MouseLeave() {
  hoverBtn_ = -1, hoverLine_ = false;
  HideTip();
  Invalidate();
}

HCURSOR CmpView::CursorAt(float x, float y) {
  if (S() && shot_) {
    if (drag_ == kLine || (drag_ == kNone && OnLine(x, y))) return LoadCursor(nullptr, IDC_SIZEWE);
    if (Body().In(x, y) && Overflows()) return LoadCursor(nullptr, IDC_SIZEALL);
  }
  return LoadCursor(nullptr, IDC_ARROW);
}

bool CmpView::KeyDown(UINT vk, unsigned mods) {
  if (!S() || !shot_ || (mods & (MOD_CTRL_ | MOD_ALT_))) return false;
  switch (vk) {
    case VK_OEM_PLUS: case VK_ADD: Key(1); return true;
    case VK_OEM_MINUS: case VK_SUBTRACT: Key(-1); return true;
    case '0': case VK_NUMPAD0: Key(0); return true;
    case '1': case VK_NUMPAD1: Key(2); return true;
    case 'M': SetMode(ModeNow() + (mods & MOD_SHIFT_ ? -1 : 1)); return true;
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
      if (ModeNow() == kSlide && (vk == VK_LEFT || vk == VK_RIGHT) && ((mods & MOD_SHIFT_) || !Overflows())) {
        SetLine(LineX() + (vk == VK_LEFT ? -W() : W()) / 40);
        return true;
      }
      if (S()->fit) return false;
      S()->panX += vk == VK_LEFT ? 60 : vk == VK_RIGHT ? -60 : 0;
      S()->panY += vk == VK_UP ? 60 : vk == VK_DOWN ? -60 : 0;
      ClampPan();
      Changed();
      return true;
  }
  return false;
}

void CmpView::Menu() {
  const State& s = *S();
  HMENU m = CreatePopupMenu();
  static const wchar_t* names[kModes] = {L"并排\tM", L"滑块\tM", L"差异\tM"};
  for (int i = 0; i < kModes; i++)
    AppendMenuW(m, MF_STRING | (ModeNow() == i ? MF_CHECKED : 0) | (i != kSide && !M().Both() ? MF_GRAYED : 0), 30 + i, names[i]);
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (s.fit ? MF_CHECKED : 0), 1, L"适应窗口\t0");
  static const int levels[] = {25, 50, 100, 200, 400, 800};
  for (int k = 0; k < (int)std::size(levels); k++)
    AppendMenuW(m, MF_STRING | (!s.fit && std::abs(s.zoom * 100 - levels[k]) < 0.5f ? MF_CHECKED : 0), 10 + k,
                Format(L"%d%%%s", levels[k], levels[k] == 100 ? L"\t1" : L"").c_str());
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 2, L"放大\t+");
  AppendMenuW(m, MF_STRING, 3, L"缩小\t-");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (!S() || !cmd) return;
  Rect f = Frame(0);
  if (cmd == 1) Key(0);
  else if (cmd == 2) Key(1);
  else if (cmd == 3) Key(-1);
  else if (cmd >= 30) SetMode(cmd - 30);
  else SetZoom(levels[cmd - 10] / 100.f, f.x + f.w / 2, f.y + f.h / 2);
}

void CmpView::StatusItems(std::vector<StatusItem>& R) {
  if (!S() || !shot_) return;
  if (wstring sum = Summary(false); !sum.empty()) {
    StatusItem d;
    d.icon = ic::Diff;
    d.text = sum;
    d.tip = L"两个版本的图片比较";
    R.push_back(d);
  }
  if (!M().CanvasW()) return;
  StatusItem zm;
  zm.text = Format(L"%d%%", (int)std::lround(Scale() * 100)) + (S()->fit ? L" (适应)" : L"");
  zm.tip = L"缩放 (滚轮缩放，拖动平移，双击切换适应/100%)";
  zm.onClick = [this] {
    if (S()) Menu();
  };
  R.push_back(zm);
}

// info | mode side|slide|diff | zoom in|out|fit|actual|<percent> | pan <dx> <dy> | line <percent> | key m|left|right
wstring CmpView::Remote(const wstring& op, const wstring& arg) {
  State* s = S();
  if (!s) return L"error: no image comparison shown";
  static const wchar_t* modes[kModes] = {L"side", L"slide", L"diff"};
  if (op == L"mode") {
    for (int i = 0; i < kModes; i++)
      if (arg == modes[i]) SetMode(i);
  } else if (op == L"zoom") {
    Rect f = Frame(0);
    if (arg == L"in" || arg == L"out") Key(arg == L"in" ? 1 : -1);
    else if (arg == L"fit" || arg == L"actual") Key(arg == L"fit" ? 0 : 2);
    else SetZoom((float)_wtof(arg.c_str()) / 100, f.x + f.w / 2, f.y + f.h / 2);
  } else if (op == L"pan") {
    float dx = 0, dy = 0;
    swscanf_s(arg.c_str(), L"%f %f", &dx, &dy);
    s->panX += dx, s->panY += dy;
    ClampPan();
    Changed();
  } else if (op == L"line") SetLine(W() * (float)_wtof(arg.c_str()) / 100);
  else if (op == L"key") KeyDown(arg == L"left" ? VK_LEFT : arg == L"right" ? VK_RIGHT : 'M', 0);
  else if (op != L"info") return L"error: imgcmp.info|mode|zoom|pan|line|key";
  if (!shot_ || (s->reading && op == L"info")) return L"loading" + (s->error.empty() ? L"" : L" " + s->error);
  wstring out = Format(L"mode=%s", modes[ModeNow()]) + (s->fit ? L" fit" : Format(L" zoom=%d%%", (int)std::lround(s->zoom * 100)));
  if (ModeNow() == kSlide) out += Format(L" line=%d%%", (int)std::lround(s->split * 100));
  for (int i = 0; i < 2; i++) {
    auto& d = M().side[i];
    out += Format(L"\n%s: %s | ", i ? L"right" : L"left", (i ? s->spec.rightLabel : s->spec.leftLabel).c_str());
    out += d.state == Side::Absent ? L"absent" : d.state == Side::Failed ? L"failed: " + d.note
         : Format(L"%d x %d %s %llu bytes", d.w, d.h, d.format.c_str(), (unsigned long long)d.size);
  }
  out += L"\n" + Summary(false) + Format(L" [regions %d]", (int)shot_->regions.size());
  return out;
}

CmpView* Active() {
  EditorGroup* g = g_wb->ActiveGroup();
  return g && g->imgCmp && g->imgCmp->Current() && g->imgCmp->Current() == g->Current() ? (CmpView*)g->imgCmp.get() : nullptr;
}
}  // namespace

View* Create(EditorGroup* g) {
  auto* v = new CmpView(g);
  v->Pane::Create(g->hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  return v;
}

// ---------------------------------------------------------------- opening
bool Comparable(const wstring& path) { return IsImagePath(path) || PathExt(path) == L"svg"; }

Reader FileReader(const wstring& path) {
  return [path] {
    netio::TestDelay(path);
    Side s;
    ReadFileBytes(path, s);
    ResolveLfs(s, PathParent(path));
    return s;
  };
}

Reader GitReader(const wstring& top, const wstring& object) {
  return [top, object]() -> Side {
    netio::TestDelay(top);
    if (object.find(L'\n') != wstring::npos) return Fail(L"路径中有换行，无法读取");  // (a name from a commit: its first line is another's)
    // its name on stdin (no quoting, never an option); then the blob by its id: the bytes as stored, whatever
    // textconv or line ending conversion the repository sets up for `git show`
    string in = Narrow(object) + "\n";
    ProcResult r = Git(top, L"cat-file --batch-check", &in);
    if (r.code == kProcNoMemory) return Fail(kNoMemText);
    if (!r.ok()) return Fail(L"git 执行失败: " + Trim(Widen(r.err)));
    string line = r.out.substr(0, r.out.find('\n'));
    if (line.size() > 8 && line.compare(line.size() - 8, 8, " missing") == 0) {
      // not in this version, or there without its content (a partial clone, a damaged repository): not the same thing
      if (Git(top, L"rev-parse --verify --quiet " + QuoteArg(object)).ok()) return Fail(L"此版本的内容不在本地仓库中");
      return {};
    }
    size_t a = line.find(' '), b = a == string::npos ? a : line.find(' ', a + 1);
    if (b == string::npos || line.compare(a, b - a, " blob") != 0) return Fail(L"此版本中的这个路径不是文件");
    uint64_t size = _strtoui64(line.c_str() + b + 1, nullptr, 10);
    if (size > kMaxBytes) return Fail(TooLarge(size));
    Side s;
    ProcResult blob = Git(top, L"cat-file blob " + QuoteArg(Widen(line.substr(0, a))));
    if (blob.code == kProcNoMemory) return Fail(kNoMemText);
    if (!blob.ok()) return Fail(L"git 执行失败: " + Trim(Widen(blob.err)));
    s.state = Side::Data;
    s.bytes = std::move(blob.out);
    ResolveLfs(s, top);
    return s;
  };
}

Reader BytesReader(string bytes) {
  return [b = std::make_shared<string>(std::move(bytes))] {
    Side s;
    s.state = Side::Data;
    s.bytes = *b;
    return s;
  };
}

Reader NoReader() {
  return [] { return Side{}; };
}

DocPtr Open(Spec s) {
  EditorGroup* g = g_wb->ActiveGroup();
  if (!g) return nullptr;
  DocPtr d;
  for (auto& x : g_wb->Docs())
    if (State* st = Of(x.get()); st && st->spec.key == s.key) d = x;
  const bool focus = s.focus, preview = s.preview, open = d != nullptr;
  if (!d) {
    d = std::make_shared<Doc>();
    d->kind = DocKind::ImageCmp;
    d->readOnly = true;
    d->lang = PlainLang();
    d->imgCmp = std::make_shared<State>();
    g_wb->Docs().push_back(d);
  }
  d->title = s.title;
  d->tip = s.leftLabel + L" ↔ " + s.rightLabel;
  State& st = *d->imgCmp;
  st.spec = std::move(s);
  bool shown = false;
  EachView(d.get(), [&](View*) { shown = true; });
  g->ShowDoc(d, focus, preview);
  if (open && shown) Load(d);
  return d;
}

wstring Key(const Doc* d) { return d && d->imgCmp ? d->imgCmp->spec.key : wstring(); }

void Refresh(const wstring* path) {
  std::vector<DocPtr> docs = g_wb->Docs();
  for (auto& d : docs) {
    State* s = Of(d.get());
    if (!s) continue;
    if (path ? std::none_of(s->spec.watch.begin(), s->spec.watch.end(), [&](auto& w) { return IEq(w, *path); }) : !s->spec.git) continue;
    bool shown = false;
    EachView(d.get(), [&](View*) { shown = true; });
    if (shown) Load(d);  // (else: when it is shown again)
  }
}

static bool GitChangeSpec(const wstring& path, bool staged, Spec& s) {
  auto st = git::RepoFor(path);
  if (!st->repo) return false;
  bool untracked = false, conflict = false;
  for (auto& c : st->changes)
    if (IEq(c.path, path)) untracked |= c.x == L'?', conflict |= c.Conflict();
  wstring top = st->top, name = SlashPath(PathRel(path, top)), from = git::RenamedFrom(*st, path, staged);
  wstring old = from.empty() ? name : SlashPath(PathRel(from, top));
  if (!Comparable(path) && !Comparable(old)) return false;
  s.key = (staged ? L"img:git:s:" : L"img:git:w:") + Lower(path);
  s.git = true;
  s.watch.assign(1, path);
  if (conflict) {
    s.title = PathName(path) + L" (冲突)";
    s.leftLabel = name + L" (当前更改)", s.rightLabel = name + L" (传入更改)";
    s.left = GitReader(top, L":2:" + name), s.right = GitReader(top, L":3:" + name);
    return true;
  }
  s.title = git::RenameTitle(from, path) + (staged ? L" (已暂存)" : L" (工作区)");
  s.leftLabel = old + (staged ? L" (HEAD)" : L" (暂存区)"), s.rightLabel = name + (staged ? L" (暂存区)" : L" (工作区)");
  s.left = untracked ? NoReader() : GitReader(top, (staged ? L"HEAD:" : L":") + old);
  s.right = staged ? GitReader(top, L":" + name) : FileReader(path);
  return true;
}

bool OpenGitChange(const wstring& path, bool staged) {
  Spec s;
  if (!GitChangeSpec(path, staged, s)) return false;
  s.renew = [path, staged](Spec& n) { return GitChangeSpec(path, staged, n); };
  Open(std::move(s));
  return true;
}

bool OpenCommitFile(const wstring& top, const wstring& hash, const wstring& abbrev, const wstring& name, const wstring& orig, bool focus) {
  wstring before = orig.empty() ? name : orig;
  if (!IsImagePath(name) && !IsImagePath(before)) return false;  // (an SVG is text here)
  Spec s;
  s.title = git::RenameTitle(orig, name) + L" @ " + abbrev;
  s.leftLabel = before + L" (" + abbrev + L" 之前)", s.rightLabel = name + L" (" + abbrev + L")";
  s.key = L"img:commit:" + hash + L":" + name;
  s.left = GitReader(top, hash + L"^:" + before), s.right = GitReader(top, hash + L":" + name);
  s.focus = focus;
  Open(std::move(s));
  return true;
}

DocPtr OpenFiles(const wstring& left, const wstring& right, const wstring& leftLabel, const wstring& rightLabel, const wstring& title) {
  Spec s;
  s.title = title, s.leftLabel = leftLabel, s.rightLabel = rightLabel;
  s.key = L"img:files:" + Lower(left) + L"|" + Lower(right);
  for (auto* p : {&left, &right})
    if (!p->empty()) s.watch.push_back(*p);
  s.left = left.empty() ? NoReader() : FileReader(left), s.right = right.empty() ? NoReader() : FileReader(right);
  s.focus = true, s.preview = false;
  return Open(std::move(s));
}

// The comparison of an SVG's text shown now, as pictures: from the same sources where they are known (so it is kept up
// to date without the other tab), else from the texts it shows.
static bool SvgDiff(const Doc* d) {
  return d && d->kind == DocKind::Diff && d->sideBySide && !d->diffLoading &&
         (PathExt(d->diffPath) == L"svg" || PathExt(d->diffLeftPath) == L"svg");
}
static void SvgDiffAsImage() {
  DocPtr d = g_wb->Share(g_wb->ActiveDoc());
  if (!SvgDiff(d.get())) return;
  if (d->diffGit && OpenGitChange(d->diffPath, d->diffStaged)) return;
  if (!d->diffLeftPath.empty() && d->diffKey.rfind(L"files:", 0) == 0) {
    OpenFiles(d->diffLeftPath, d->diffPath, d->diffLeftLabel, d->diffRightLabel, d->title);
    return;
  }
  auto fill = [w = std::weak_ptr<Doc>(d)](Spec& s) {
    DocPtr d = w.lock();
    if (!d) return false;
    s.leftLabel = d->diffLeftLabel, s.rightLabel = d->diffRightLabel;
    auto side = [](const string& t) { return t.empty() ? NoReader() : BytesReader(t); };
    s.left = side(d->diffLeft), s.right = side(d->diffRight);
    return true;
  };
  Spec s;
  fill(s);
  s.title = d->title;
  s.key = L"img:svg:" + d->diffKey;
  s.focus = true, s.preview = false;
  if (!d->diffPath.empty()) s.watch.push_back(d->diffPath);
  s.renew = fill;
  Open(std::move(s));
}

void AddStatusItems(std::vector<StatusItem>& R, EditorGroup* g, Doc* d) {
  if (g->imgCmp && g->imgCmp->Visible() && g->imgCmp->Current() == d) g->imgCmp->StatusItems(R);
  if (!SvgDiff(d)) return;
  StatusItem it;
  it.icon = ic::FileMedia;
  it.text = L"以图片比较";
  it.tip = L"把此 SVG 的两个版本画出来比较";
  it.onClick = [] { cmds::Run(L"imageCompare.svg"); };
  R.push_back(it);
}

void AddCommands() {
  auto shown = [] { return Active() != nullptr; };
  cmds::Add(L"imageCompare.nextMode", L"图片比较: 切换并排 / 滑块 / 差异", L"", [] { Active()->Remote(L"key", L"m"); }, shown);
  cmds::Add(L"imageCompare.zoomIn", L"图片比较: 放大", L"", [] { Active()->Key(1); }, shown);
  cmds::Add(L"imageCompare.zoomOut", L"图片比较: 缩小", L"", [] { Active()->Key(-1); }, shown);
  cmds::Add(L"imageCompare.zoomFit", L"图片比较: 适应窗口", L"", [] { Active()->Key(0); }, shown);
  cmds::Add(L"imageCompare.zoomActual", L"图片比较: 实际大小 (100%)", L"", [] { Active()->Key(2); }, shown);
  cmds::Add(L"imageCompare.svg", L"图片比较: 以图片比较此 SVG 的两个版本", L"", SvgDiffAsImage,
            [] { return SvgDiff(g_wb->ActiveDoc()); });
}
}  // namespace imgcmp
