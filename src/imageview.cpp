#include "imageview.h"

#include <d2d1_3.h>
#include <shlwapi.h>
#include <wincodec.h>

#include "editor.h"
#include "languages.h"
#include "svgtext.h"

#include <string_view>
#include <unordered_map>

bool IsImagePath(const wstring& path) {
  static const wchar_t* exts[] = {L"png",  L"jpg", L"jpeg", L"jfif", L"jpe", L"gif",  L"bmp",  L"dib", L"ico", L"cur",
                                  L"tif",  L"tiff", L"webp", L"heic", L"heif", L"avif", L"jxr", L"wdp", L"dds"};
  wstring e = PathExt(path);
  for (auto x : exts)
    if (e == x) return true;
  return false;
}

bool IsSvgDoc(const Doc* d) {
  return d && d->kind == DocKind::Text && !d->binary && !d->path.empty() && PathExt(d->path) == L"svg";
}

ImageView::ImageView() = default;
ImageView::~ImageView() = default;

// ---------------------------------------------------------------- loading
namespace {
struct Co {
  bool ok;
  Co() : ok(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}
  ~Co() {
    if (ok) CoUninitialize();
  }
};
ComPtr<IWICImagingFactory> Wic(wstring& err) {
  ComPtr<IWICImagingFactory> wic;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) err = L"WIC 不可用";
  return wic;
}
wstring NoDecoder(HRESULT hr) {
  return hr == WINCODEC_ERR_COMPONENTNOTFOUND ? L"系统没有此图片格式的解码器 (HEIC/AVIF 等需要从 Microsoft Store 安装扩展)"
                                              : L"无法解码此图片";
}
}  // namespace

std::shared_ptr<ImageView::Pixels> ImageView::DecodeFile(const wstring& path, wstring& err, int maxDim) {
  Co co;
  ComPtr<IWICImagingFactory> wic = Wic(err);
  if (!wic) return nullptr;
  ComPtr<IWICBitmapDecoder> dec;
  HRESULT hr = wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
  if (FAILED(hr)) return err = NoDecoder(hr), nullptr;
  return Decode(wic.Get(), dec.Get(), err, {.maxDim = maxDim});
}

std::shared_ptr<ImageView::Pixels> ImageView::DecodeBytes(const string& bytes, wstring& err, const DecodeOpts& o) {
  Co co;
  ComPtr<IWICImagingFactory> wic = Wic(err);
  if (!wic) return nullptr;
  ComPtr<IWICStream> stm;
  ComPtr<IWICBitmapDecoder> dec;
  HRESULT hr = wic->CreateStream(&stm);
  if (SUCCEEDED(hr)) hr = stm->InitializeFromMemory((BYTE*)bytes.data(), (DWORD)bytes.size());  // (not copied, only read)
  if (SUCCEEDED(hr)) hr = wic->CreateDecoderFromStream(stm.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec);
  if (FAILED(hr)) return err = NoDecoder(hr), nullptr;
  return Decode(wic.Get(), dec.Get(), err, o);
}

std::shared_ptr<ImageView::Pixels> ImageView::Decode(IWICImagingFactory* wic, IWICBitmapDecoder* dec, wstring& err, const DecodeOpts& o) {
  auto px = std::make_shared<ImageView::Pixels>();
  UINT frames = 1;
  dec->GetFrameCount(&frames);
  px->frames = (int)frames;
  GUID cf{};
  if (SUCCEEDED(dec->GetContainerFormat(&cf))) {
    static const std::pair<const GUID*, const wchar_t*> names[] = {
        {&GUID_ContainerFormatPng, L"PNG"},   {&GUID_ContainerFormatJpeg, L"JPEG"}, {&GUID_ContainerFormatGif, L"GIF"},
        {&GUID_ContainerFormatBmp, L"BMP"},   {&GUID_ContainerFormatIco, L"ICO"},   {&GUID_ContainerFormatTiff, L"TIFF"},
        {&GUID_ContainerFormatWmp, L"JPEG XR"}, {&GUID_ContainerFormatDds, L"DDS"}, {&GUID_ContainerFormatHeif, L"HEIF"},
        {&GUID_ContainerFormatWebp, L"WebP"},
    };
    for (auto& [g, n] : names)
      if (IsEqualGUID(*g, cf)) px->format = n;
  }
  ComPtr<IWICBitmapFrameDecode> frame;
  if (FAILED(dec->GetFrame(0, &frame))) {
    err = L"无法读取图片帧";
    return nullptr;
  }
  ComPtr<IWICBitmapSource> src = frame;
  UINT w = 0, h = 0;
  frame->GetSize(&w, &h);
  if (!w || !h || w > INT_MAX || h > INT_MAX) {  // (a damaged TIFF can say 2^32 - 1)
    err = L"图片尺寸无效";
    return nullptr;
  }
  // EXIF orientation
  int orient = 1;
  ComPtr<IWICMetadataQueryReader> q;
  if (SUCCEEDED(frame->GetMetadataQueryReader(&q)) && q) {
    for (auto key : {L"/app1/ifd/{ushort=274}", L"/ifd/{ushort=274}"}) {
      PROPVARIANT v;
      PropVariantInit(&v);
      if (SUCCEEDED(q->GetMetadataByName(key, &v)) && v.vt == VT_UI2) orient = v.uiVal;
      PropVariantClear(&v);
      if (orient != 1) break;
    }
  }
  if (orient >= 2 && orient <= 8) {
    static const WICBitmapTransformOptions ops[] = {
        WICBitmapTransformRotate0,
        WICBitmapTransformRotate0,
        WICBitmapTransformFlipHorizontal,
        WICBitmapTransformRotate180,
        WICBitmapTransformFlipVertical,
        (WICBitmapTransformOptions)(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal),
        WICBitmapTransformRotate90,
        (WICBitmapTransformOptions)(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal),
        WICBitmapTransformRotate270,
    };
    ComPtr<IWICBitmapFlipRotator> rot;
    if (SUCCEEDED(wic->CreateBitmapFlipRotator(&rot)) && SUCCEEDED(rot->Initialize(src.Get(), ops[orient]))) {
      src = rot;
      src->GetSize(&w, &h);
    }
  }
  px->srcW = (int)w, px->srcH = (int)h;
  // keep the decoded bitmap within texture and memory limits
  double scale = std::min({o.scale, 16384.0 / std::max(w, h), std::sqrt(o.maxPixels / ((double)w * h))});
  if (o.maxDim > 0) scale = std::min(scale, (double)o.maxDim / std::max(w, h));
  px->scale = scale;
  if (o.sizeOnly) return px;
  if (scale < 1) {
    UINT nw = std::max(1u, (UINT)(w * scale)), nh = std::max(1u, (UINT)(h * scale));
    ComPtr<IWICBitmapScaler> sc;
    if (SUCCEEDED(wic->CreateBitmapScaler(&sc)) && SUCCEEDED(sc->Initialize(src.Get(), nw, nh, WICBitmapInterpolationModeFant))) {
      src = sc;
      w = nw, h = nh;
    }
  }
  ComPtr<IWICFormatConverter> conv;
  HRESULT hr = wic->CreateFormatConverter(&conv);
  if (SUCCEEDED(hr))
    hr = conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
  if (FAILED(hr)) {
    err = hr == E_OUTOFMEMORY ? kNoMemText : L"无法转换像素格式";
    return nullptr;
  }
  px->w = (int)w, px->h = (int)h;
  px->data.resize((size_t)w * h * 4);
  if (FAILED(hr = conv->CopyPixels(nullptr, w * 4, (UINT)px->data.size(), px->data.data()))) {
    err = hr == E_OUTOFMEMORY ? kNoMemText : L"解码失败 (文件可能已损坏)";
    return nullptr;
  }
  return px;
}

void ImageView::SetDoc(DocPtr d) {
  if (d == doc_) return;
  doc_ = std::move(d);
  svgGoodText_.clear();
  fit_ = true;
  zoom_ = 1;
  panX_ = panY_ = 0;
  Reload();
}

void ImageView::SetSpot(const Spot& p) {
  fit_ = p.fit;
  zoom_ = p.zoom;
  panX_ = p.panX, panY_ = p.panY;
  ClampPan();
  Changed();
}

void ImageView::Reload() {
  ResetResources();
  px_.reset();
  error_.clear();
  svg_ = doc_ && doc_->kind == DocKind::Preview && doc_->svgPreview;
  if (!doc_) return;
  if (svg_) LoadSvg();
  else Load();
  Changed();
}

void ImageView::Load() {
  alive_ = std::make_shared<bool>(true);
  std::weak_ptr<bool> alive = alive_;
  loading_ = true;
  wstring path = doc_->path;
  StartJob([this, alive, path] {
    wstring err;
    auto px = DecodeFile(path, err);
    RunOnUI([this, alive, px, err] {
      if (!alive.lock()) return;
      loading_ = false;
      px_ = px;
      error_ = px ? L"" : err;
      bmp_.Reset();
      Changed();
    });
  }, [this, alive] {
    if (!alive.lock()) return;
    loading_ = false;
    error_ = kNoMemText;
    Changed();
  });
}

static float SvgLength(const string& tag, const char* attr, bool& percent) {
  percent = false;
  string key = string(" ") + attr + "=";
  size_t p = tag.find(key);
  if (p == string::npos) {
    key = string("\n") + attr + "=";
    p = tag.find(key);
    if (p == string::npos) return 0;
  }
  p += key.size();
  if (p >= tag.size() || (tag[p] != '"' && tag[p] != '\'')) return 0;
  char q = tag[p++];
  size_t e = tag.find(q, p);
  if (e == string::npos) return 0;
  string v = tag.substr(p, e - p);
  char* end = nullptr;
  float f = strtof(v.c_str(), &end);
  string unit = end ? Trim(Widen(end)) == L"" ? "" : Narrow(Trim(Widen(end))) : "";
  if (unit == "%") percent = true;
  else if (unit == "pt") f *= 96.f / 72;
  else if (unit == "pc") f *= 16;
  else if (unit == "mm") f *= 96.f / 25.4f;
  else if (unit == "cm") f *= 96.f / 2.54f;
  else if (unit == "in") f *= 96;
  else if (unit == "em" || unit == "rem") f *= 16;  // (the default font size)
  else if (unit == "ex") f *= 8;
  return std::isfinite(f) && f < 1e6f ? f : 0;  // (1e40, inf, nan: no usable length)
}

void ImageView::LoadSvg() {
  DocPtr src = doc_->source.lock();
  svgText_ = src ? DocText(src.get()) : string();
  svgW_ = svgH_ = 0;
  if (!SvgNaturalSize(svgText_, svgW_, svgH_)) error_ = L"不是有效的 SVG 文档";
  else if (SvgTooComplex(svgText_)) error_ = kSvgTooComplex;
  else svgText_ = SvgPrepare(svgText_);
}

bool SvgTooComplex(const string& text) {
  constexpr double kMost = 1e5;  // elements drawn beyond those written (some seconds)
  if (text.find("use") == string::npos) return false;
  // Nodes: the elements with an id (0: all of it). Each counts the elements below it up to the next ones with an id,
  // and leads to those and to what it uses.
  struct Node {
    double n = 0;
    std::vector<int> to;
    std::vector<std::string_view> uses;
    int state = 0;  // 1: being counted, 2: counted
  };
  const std::string_view s = text;
  std::vector<Node> nodes(1);
  std::unordered_map<std::string_view, int> ids;
  std::vector<int> open;  // of each open element, the node it belongs to
  auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  for (size_t i = s.find('<'); i != string::npos; i = s.find('<', i)) {
    if (s.compare(i, 4, "<!--") == 0 || s.compare(i, 9, "<![CDATA[") == 0) {
      i = s.find(s[i + 2] == '-' ? "-->" : "]]>", i + 4);
      if (i == string::npos) break;
      continue;
    }
    if (++i >= s.size()) break;
    if (s[i] == '!' || s[i] == '?') continue;
    if (s[i] == '/') {
      if (!open.empty()) open.pop_back();
      continue;
    }
    size_t p = i;
    while (p < s.size() && !space(s[p]) && s[p] != '>' && s[p] != '/') p++;
    std::string_view name = s.substr(i, p - i), id, href;
    if (size_t c = name.find(':'); c != string::npos) name = name.substr(c + 1);
    bool self = false;
    while (p < s.size() && s[p] != '>') {
      if (space(s[p]) || s[p] == '/' || s[p] == '=') {
        self = s[p] == '/';
        p++;
        continue;
      }
      size_t k = p;
      while (p < s.size() && !space(s[p]) && s[p] != '=' && s[p] != '>' && s[p] != '/') p++;
      std::string_view key = s.substr(k, p - k);
      while (p < s.size() && space(s[p])) p++;
      if (p >= s.size() || s[p] != '=') continue;
      for (p++; p < s.size() && space(s[p]);) p++;
      if (p >= s.size() || (s[p] != '"' && s[p] != '\'')) continue;
      size_t e = std::min(s.find(s[p], p + 1), s.size());
      std::string_view v = s.substr(p + 1, e - p - 1);
      if (key == "id") id = v;
      else if (key == "href" || key == "xlink:href") href = v;
      p = std::min(e + 1, s.size());
      self = false;
    }
    // (escapes are not read here: nobody writes them in these names, but to get past this)
    if (id.find('&') != string::npos || (name == "use" && href.find('&') != string::npos)) return true;
    int at = open.empty() ? 0 : open.back();
    if (!id.empty() && ids.emplace(id, (int)nodes.size()).second) {
      nodes[at].to.push_back((int)nodes.size());
      at = (int)nodes.size();
      nodes.emplace_back();
    }
    nodes[at].n++;
    if (name == "use" && href.size() > 1 && href[0] == '#') nodes[at].uses.push_back(href.substr(1));
    if (!self) open.push_back(at);
    i = p;
  }
  double written = 0;  // (a large drawing that uses nothing is not refused)
  for (auto& n : nodes) written += n.n;
  for (auto& n : nodes)
    for (auto& u : n.uses)
      if (auto it = ids.find(u); it != ids.end()) n.to.push_back(it->second);
  // what each comes to, those below it first (a stack of its own: the nesting can be deep); a circle is not followed
  std::vector<std::pair<int, size_t>> todo{{0, 0}};
  nodes[0].state = 1;
  while (!todo.empty()) {
    auto& [k, next] = todo.back();
    Node& n = nodes[k];
    if (next < n.to.size()) {
      Node& c = nodes[n.to[next]];
      if (c.state == 0) {
        c.state = 1;
        todo.push_back({n.to[next], 0});  // (and its sum is taken when this one is looked at again)
        continue;
      }
      if (c.state == 2) n.n += c.n;
      if (n.n > kMost + 4 * written) return true;
      next++;
      continue;
    }
    n.state = 2;
    todo.pop_back();
  }
  return false;
}

bool SvgNaturalSize(const string& text, float& outW, float& outH, bool* ratioOnly) {
  outW = outH = 0;
  if (ratioOnly) *ratioOnly = false;
  size_t a = text.find("<svg");
  if (a == string::npos) return false;
  size_t b = text.find('>', a);
  string tag = text.substr(a, b == string::npos ? string::npos : b - a);
  for (auto& ch : tag)
    if (ch == '\t' || ch == '\r') ch = ' ';
  bool pw = false, ph = false;
  float w = SvgLength(tag, "width", pw), h = SvgLength(tag, "height", ph);
  float vw = 0, vh = 0;
  size_t vb = tag.find("viewBox=");
  if (vb != string::npos && vb + 9 < tag.size()) {
    float x0, y0;
    string v = tag.substr(vb + 9);
    for (auto& ch : v)
      if (ch == ',') ch = ' ';
    if (sscanf_s(v.c_str(), "%f %f %f %f", &x0, &y0, &vw, &vh) != 4 || !std::isfinite(vw) || !std::isfinite(vh) ||
        vw >= 1e30f || vh >= 1e30f)
      vw = vh = 0;
  }
  // (a percentage is of the box it is drawn in: as an image, that is no length of its own)
  bool hasW = w > 0 && !pw, hasH = h > 0 && !ph, ratio = vw > 0 && vh > 0;
  if (hasW && hasH) {
  } else if (hasW) h = ratio ? w * vh / vw : 150;
  else if (hasH) w = ratio ? h * vw / vh : 300;
  else if (ratio) {
    w = vw, h = vh;
    if (ratioOnly) *ratioOnly = true;
  } else w = 300, h = 150;
  // A viewBox can have any size and shape: kept to what fits an int and can be divided by, its aspect ratio as it is
  w = std::min(w, 1e30f), h = std::min(h, 1e30f);
  if (float m = std::max(w, h); m > 1e6f) w = w / m * 1e6f, h = h / m * 1e6f;
  outW = std::max(w, 1e-6f), outH = std::max(h, 1e-6f);
  return true;
}

void SvgFitRoot(ID2D1SvgDocument* doc, float natW, float natH) {
  ComPtr<ID2D1SvgElement> root;
  if (!doc || (doc->GetRoot(&root), !root)) return;
  D2D1_SVG_LENGTH full{100, D2D1_SVG_LENGTH_UNITS_PERCENTAGE};
  root->SetAttributeValue(L"width", D2D1_SVG_ATTRIBUTE_POD_TYPE_LENGTH, &full, sizeof(full));
  root->SetAttributeValue(L"height", D2D1_SVG_ATTRIBUTE_POD_TYPE_LENGTH, &full, sizeof(full));
  if (!root->IsAttributeSpecified(L"viewBox") && natW > 0 && natH > 0) {
    D2D1_SVG_VIEWBOX vb{0, 0, natW, natH};
    root->SetAttributeValue(L"viewBox", D2D1_SVG_ATTRIBUTE_POD_TYPE_VIEWBOX, &vb, sizeof(vb));
  }
}

void ImageView::ResetResources() {
  bmp_.Reset();
  svgDoc_.Reset();
  svgGoodDoc_.Reset();
  checker_.Reset();
  rtRef_.Reset();
  rtKey_ = nullptr;
  svgFailed_ = false;
}

void ImageView::Changed() {
  Invalidate();
  if (onState) onState();
}

// ---------------------------------------------------------------- geometry
bool ImageView::NaturalSize(float& w, float& h) const {
  if (svg_) {
    if (svgW_ <= 0) return false;
    w = svgW_, h = svgH_;  // CSS px == DIP
    return true;
  }
  if (!px_) return false;
  w = px_->srcW * 96.f / dpi;  // 100% = one image pixel per screen pixel
  h = px_->srcH * 96.f / dpi;
  return true;
}

float ImageView::Scale() const {
  if (!fit_) return zoom_;
  float w, h;
  if (!NaturalSize(w, h)) return 1;
  float pad = 16;
  float s = std::min((W() - pad * 2) / w, (H() - pad * 2) / h);
  if (!svg_) s = std::min(s, 1.f);  // never upscale raster images to fit
  return std::max(s, 0.001f);
}

void ImageView::ImageRect(float& x, float& y, float& w, float& h) const {
  float nw = 0, nh = 0;
  NaturalSize(nw, nh);
  float s = Scale();
  w = nw * s, h = nh * s;
  x = (W() - w) / 2 + (fit_ ? 0 : panX_);
  y = (H() - h) / 2 + (fit_ ? 0 : panY_);
}

void ImageView::ClampPan() {
  float nw, nh;
  if (!NaturalSize(nw, nh)) return;
  float w = nw * zoom_, h = nh * zoom_;
  float mx = std::max(0.f, (w - W()) / 2 + 16), my = std::max(0.f, (h - H()) / 2 + 16);
  if (w <= W()) mx = 0;
  if (h <= H()) my = 0;
  panX_ = std::clamp(panX_, -mx, mx);
  panY_ = std::clamp(panY_, -my, my);
}

void ImageView::SetZoom(float z, float cx, float cy) {
  float x, y, w, h;
  ImageRect(x, y, w, h);
  float s = Scale();
  z = std::clamp(z, 0.02f, 64.f);
  float ix = (cx - x) / s, iy = (cy - y) / s;  // image point under the cursor
  fit_ = false;
  zoom_ = z;
  float nw, nh;
  if (!NaturalSize(nw, nh)) return;
  float nx = cx - ix * z, ny = cy - iy * z;
  panX_ = nx - (W() - nw * z) / 2;
  panY_ = ny - (H() - nh * z) / 2;
  ClampPan();
  Changed();
}

void ImageView::ZoomAt(float factor, float cx, float cy) { SetZoom(Scale() * factor, cx, cy); }

void ImageView::ApplyZoomKey(int how) {
  float cx = W() / 2, cy = H() / 2;
  if (how == 1) ZoomAt(1.25f, cx, cy);
  else if (how == -1) ZoomAt(0.8f, cx, cy);
  else if (how == 2) SetZoom(1, cx, cy);
  else {
    fit_ = true;
    panX_ = panY_ = 0;
    Changed();
  }
}

ImageView::Info ImageView::GetInfo() const {
  Info i;
  i.loading = loading_;
  i.svg = svg_;
  i.error = error_;
  i.fit = fit_;
  i.zoom = Scale();
  if (svg_) {
    i.ok = error_.empty() && svgW_ > 0;
    i.w = (int)std::lround(svgW_), i.h = (int)std::lround(svgH_);
    i.format = L"SVG";
  } else if (px_) {
    i.ok = true;
    i.w = px_->srcW, i.h = px_->srcH;
    i.frames = px_->frames;
    i.format = px_->format;
  }
  return i;
}

void ImageView::ZoomMenu() {
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | (fit_ ? MF_CHECKED : 0), 1, L"适应窗口\t0");
  static const int levels[] = {25, 50, 100, 200, 400, 800};
  for (int k = 0; k < (int)std::size(levels); k++)
    AppendMenuW(m, MF_STRING | (!fit_ && std::abs(zoom_ * 100 - levels[k]) < 0.5f ? MF_CHECKED : 0), 10 + k,
                Format(L"%d%%%s", levels[k], levels[k] == 100 ? L"\t1" : L"").c_str());
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 2, L"放大\t+");
  AppendMenuW(m, MF_STRING, 3, L"缩小\t-");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd == 1) ApplyZoomKey(0);
  else if (cmd == 2) ApplyZoomKey(1);
  else if (cmd == 3) ApplyZoomKey(-1);
  else if (cmd >= 10) SetZoom(levels[cmd - 10] / 100.f, W() / 2, H() / 2);
}

// ---------------------------------------------------------------- painting
void ImageView::Paint(Canvas& c) {
  c.Fill(0, 0, W(), H(), g_theme.editorBg);
  auto* f = gfx::Fmt(gfx::Role::UI);
  if (!doc_) return;
  if (loading_) {
    c.Text(L"正在加载图片...", 0, 0, W(), H(), g_theme.fgMuted, f, DWRITE_TEXT_ALIGNMENT_CENTER);
    return;
  }
  if (!error_.empty()) {
    c.Text(error_, 20, 0, W() - 40, H(), g_theme.fgMuted, f, DWRITE_TEXT_ALIGNMENT_CENTER);
    return;
  }
  ID2D1RenderTarget* rt = c.rt;
  if (checker_ && checkerDark_ != g_theme.dark) checker_.Reset();
  checkerDark_ = g_theme.dark;
  if (rt != rtKey_) {
    ResetResources();
    rtKey_ = rt;
    rtRef_ = rt;
  }
  float x, y, w, h;
  ImageRect(x, y, w, h);
  if (w <= 0 || h <= 0) return;
  D2D1_RECT_F dst = D2D1::RectF(x, y, x + w, y + h);
  // checkerboard behind the image
  auto checker = [&] {
    if (!checker_) {
      uint32_t a = g_theme.dark ? 0xFF2B2B2B : 0xFFFFFFFF, b = g_theme.dark ? 0xFF3A3A3A : 0xFFE6E6E6;
      uint32_t pix[4] = {a, b, b, a};
      ComPtr<ID2D1Bitmap> cb;
      D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
      if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(2, 2), pix, 8, bp, &cb))) {
        D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP,
                                                                       D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        rt->CreateBitmapBrush(cb.Get(), bbp, &checker_);
      }
    }
    if (checker_) {
      // the 2x2 bitmap is 2 DIPs wide (96 dpi); scale so each square is 8 DIPs
      checker_->SetTransform(D2D1::Matrix3x2F::Scale(8, 8) * D2D1::Matrix3x2F::Translation(x, y));
      rt->FillRectangle(dst, checker_.Get());
    }
  };
  ComPtr<ID2D1DeviceContext> dc;
  rt->QueryInterface(IID_PPV_ARGS(&dc));
  if (svg_) {
    ComPtr<ID2D1DeviceContext5> dc5;
    if (dc) dc.As(&dc5);
    if (!dc5) {
      c.Text(L"此系统不支持 SVG 渲染 (需要 Windows 10 1703 或更高版本)", 20, 0, W() - 40, H(), g_theme.fgMuted, f,
             DWRITE_TEXT_ALIGNMENT_CENTER);
      return;
    }
    auto parse = [&](const string& text, float sw, float sh, ComPtr<IUnknown>& out) {
      ComPtr<IStream> stream;
      stream.Attach(SHCreateMemStream((const BYTE*)text.data(), (UINT)text.size()));
      ComPtr<ID2D1SvgDocument> sd;
      if (!stream || FAILED(dc5->CreateSvgDocument(stream.Get(), D2D1::SizeF(sw, sh), &sd))) return false;
      SvgFitRoot(sd.Get(), sw, sh);  // (drawn at sw x sh, scaled uniformly)
      out = sd;
      return true;
    };
    if (!svgDoc_ && !svgFailed_ && !parse(svgText_, svgW_, svgH_, svgDoc_)) svgFailed_ = true;
    if (svgDoc_ && svgGoodText_ != svgText_) {
      svgGoodText_ = svgText_;  // remember what rendered, for when the next edit breaks it
      svgGoodW_ = svgW_, svgGoodH_ = svgH_;
      svgGoodDoc_.Reset();
    }
    bool stale = false;
    if (svgFailed_ && !svgGoodText_.empty()) {
      if (!svgGoodDoc_) parse(svgGoodText_, svgGoodW_, svgGoodH_, svgGoodDoc_);
      stale = svgGoodDoc_ != nullptr;
    }
    if (svgFailed_ && !stale) {
      checker();
      c.Text(L"无法渲染此 SVG (语法错误或使用了不受支持的特性)", 20, 0, W() - 40, H(), g_theme.fgMuted, f, DWRITE_TEXT_ALIGNMENT_CENTER);
      return;
    }
    ComPtr<ID2D1SvgDocument> sd;
    (stale ? svgGoodDoc_ : svgDoc_).As(&sd);
    if (stale) {
      // draw the last good version at its own size, with a note
      float s0 = Scale();
      float gw = svgGoodW_ * s0, gh = svgGoodH_ * s0;
      x = (W() - gw) / 2 + (fit_ ? 0 : panX_), y = (H() - gh) / 2 + (fit_ ? 0 : panY_);
      dst = D2D1::RectF(x, y, x + gw, y + gh);
      c.Text(L"SVG 有错误，显示的是上一次可渲染的版本", 0, 4, W(), 22, g_theme.fgMuted, gfx::Fmt(gfx::Role::UISmall),
             DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    checker();
    D2D1_MATRIX_3X2_F old;
    rt->GetTransform(&old);
    float s = Scale();
    rt->PushAxisAlignedClip(dst, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(x, y) * old);
    dc5->DrawSvgDocument(sd.Get());
    rt->SetTransform(old);
    rt->PopAxisAlignedClip();
    return;
  }
  if (!px_) return;
  checker();
  if (!bmp_) {
    float dpiX, dpiY;
    rt->GetDpi(&dpiX, &dpiY);
    D2D1_BITMAP_PROPERTIES bp =
        D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpiX, dpiY);
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(px_->w, px_->h), px_->data.data(), px_->w * 4, bp, &bmp_))) {
      c.Text(L"图片过大，无法显示", 0, 0, W(), H(), g_theme.fgMuted, f, DWRITE_TEXT_ALIGNMENT_CENTER);
      return;
    }
  }
  float ratio = w * dpi / 96.f / px_->w;  // screen pixels per bitmap pixel
  if (dc) {
    D2D1_INTERPOLATION_MODE mode = ratio >= 3 ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR
                                   : ratio < 1 ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC
                                               : D2D1_INTERPOLATION_MODE_LINEAR;
    dc->DrawBitmap(bmp_.Get(), &dst, 1.f, mode, nullptr, nullptr);
  } else {
    rt->DrawBitmap(bmp_.Get(), dst, 1.f,
                   ratio >= 3 ? D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  }
}

void ImageView::Resized() {
  if (!fit_) ClampPan();
  Changed();
}

// ---------------------------------------------------------------- input
void ImageView::Wheel(float n, bool horizontal, unsigned mods) {
  if (horizontal) {
    panX_ -= n * 60;
    ClampPan();
    Invalidate();
    return;
  }
  POINT p;
  GetCursorPos(&p);
  ScreenToClient(hwnd, &p);
  ZoomAt(std::pow(1.25f, n), Dip(p.x), Dip(p.y));
}

void ImageView::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  Focus();
  if (onFocus) onFocus();
  if (b == 1) {
    ZoomMenu();
    return;
  }
  if (b != 0) return;
  if (dbl) {
    if (fit_ && Scale() < 0.999f) SetZoom(1, x, y);
    else ApplyZoomKey(0);
    return;
  }
  if (!fit_) {
    dragging_ = true;
    dragX_ = x, dragY_ = y;
    dragPanX_ = panX_, dragPanY_ = panY_;
    Capture(true);
  }
}

void ImageView::MouseMove(float x, float y, unsigned) {
  if (!dragging_) return;
  panX_ = dragPanX_ + (x - dragX_);
  panY_ = dragPanY_ + (y - dragY_);
  ClampPan();
  Invalidate();
}

void ImageView::MouseUp(float, float, int, unsigned) {
  if (dragging_) {
    dragging_ = false;
    Capture(false);
  }
}

HCURSOR ImageView::CursorAt(float, float) {
  float nw, nh;
  if (!fit_ && NaturalSize(nw, nh) && (nw * zoom_ > W() || nh * zoom_ > H())) return LoadCursor(nullptr, IDC_SIZEALL);
  return LoadCursor(nullptr, IDC_ARROW);
}

bool ImageView::KeyDown(UINT vk, unsigned mods) {
  if (mods & (MOD_CTRL_ | MOD_ALT_)) return false;
  switch (vk) {
    case VK_OEM_PLUS: case VK_ADD: ApplyZoomKey(1); return true;
    case VK_OEM_MINUS: case VK_SUBTRACT: ApplyZoomKey(-1); return true;
    case '0': case VK_NUMPAD0: ApplyZoomKey(0); return true;
    case '1': case VK_NUMPAD1: ApplyZoomKey(2); return true;
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
      if (fit_) return false;
      panX_ += vk == VK_LEFT ? 60 : vk == VK_RIGHT ? -60 : 0;
      panY_ += vk == VK_UP ? 60 : vk == VK_DOWN ? -60 : 0;
      ClampPan();
      Invalidate();
      return true;
  }
  return false;
}

void ImageView::FocusChanged(bool f) {
  if (f && onFocus) onFocus();
}
