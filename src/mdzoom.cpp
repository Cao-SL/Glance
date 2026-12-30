// The zoom viewer of the Markdown preview (mdzoom.h): geometry, painting and input. Opening it on a diagram or an
// image and following the document's changes is in markdown.cpp.
#include "mdzoom.h"

#include "chrome.h"
#include "markdown.h"
#include "mdhtml.h"
#include "mdimage.h"
#include "workbench.h"

namespace {
constexpr float kTop = 52;  // the title / toolbar row (the view area is below it)
constexpr float kPad = 24;  // margin of the view area
constexpr float kMinZoom = 0.02f, kMaxZoom = 32.f;
enum Btn { BtnClose = 1, BtnMore, BtnCopy, BtnOpen, BtnActual, BtnFit, BtnIn, BtnPercent, BtnOut };
struct BtnInfo {
  int id;
  const wchar_t* name;  // (tests)
  const wchar_t* tip;
};
const BtnInfo kBtns[] = {
    {BtnClose, L"close", L"关闭 (Esc)"},         {BtnMore, L"more", L"导出…"},
    {BtnCopy, L"copy", L"复制图片 (Ctrl+C)"},    {BtnOpen, L"open", L"在标签页中打开图片"},
    {BtnActual, L"actual", L"实际大小 (1)"},     {BtnFit, L"fit", L"适应窗口 (0)"},
    {BtnIn, L"in", L"放大 (+)"},                 {BtnPercent, L"percent", L"缩放比例"},
    {BtnOut, L"out", L"缩小 (-)"},
};
const BtnInfo* Info(int id) {
  for (auto& b : kBtns)
    if (b.id == id) return &b;
  return nullptr;
}
const int kLevels[] = {25, 50, 100, 200, 400, 800};
uint64_t g_decodeSeq = 0;  // (UI thread) numbers the full-resolution decodes: only the latest one is taken

bool In(const D2D1_RECT_F& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

// The file's last write time and size, for telling whether it changed (any thread)
uint64_t FileStamp(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA a{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return 0;
  uint64_t t = ((uint64_t)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
  return t ^ (((uint64_t)a.nFileSizeHigh << 32 | a.nFileSizeLow) * 0x9E3779B97F4A7C15ull);
}
}  // namespace

// ---------------------------------------------------------------- state
void MarkdownView::ZoomClose() {
  if (!zv_) return;
  zv_.reset();
  HideTip();
  hoverCode_ = hoverImg_ = -1;
  outlineScroll_ = -1;
  if (Captured()) Capture(false);
  Invalidate();
}

// A diagram: the newest build of its source. Shown as soon as it is drawn; meanwhile, and when the source cannot be
// drawn, the last good build stays (with the reason in the title row).
void MarkdownView::ZoomUpdate() {
  if (!zv_ || zv_->kind != MdZoom::Diagram) return;
  MdZoom& z = *zv_;
  if (!z.laid || z.mb.Stale()) {
    z.mb.Layout(z.code, 4000, z.bodyFs, z.codeFs, z.s, hwnd);  // (the build is cached: the preview's own when it has one)
    z.laid = true;
  }
  if (auto d = z.mb.Shown()) {
    if (d != z.d) {
      z.d = std::move(d);
      if (!z.fit) ZoomClampPan();
    }
    z.note.clear();
  } else if (!z.mb.Pending()) {
    wstring e = z.mb.Error();
    z.note = e.empty() ? L"图表无法绘制" : e;
  }
}

// A raster image: its pixels at full resolution (the preview keeps a copy scaled down to 2560 pixels), decoded on a
// worker. ifChanged: only when the file changed since the last decode (the preview saw it change).
void MarkdownView::ZoomDecode() {
  if (!zv_ || zv_->kind != MdZoom::Image) return;
  MdZoom& z = *zv_;
  mdimg::Info info;
  if (mdimg::Peek(z.path, info) && info.svg) return;  // (SVG: drawn as vectors)
  uint64_t seq = ++g_decodeSeq;
  z.decodeSeq = seq;
  z.decoding = true;
  std::weak_ptr<int> alive = alive_;
  wstring path = z.path;
  uint64_t old = z.px ? z.stamp : 0;
  StartJob([this, alive, seq, path, old] {
    uint64_t stamp = FileStamp(path);
    std::shared_ptr<ImageView::Pixels> px;
    wstring err;
    bool same = old && stamp == old;
    if (!same) px = ImageView::DecodeFile(path, err, 0);
    RunOnUI([this, alive, seq, px, err, stamp, same] {
      if (alive.expired() || !zv_ || zv_->decodeSeq != seq) return;  // (closed, or another image / decode since)
      MdZoom& z = *zv_;
      z.decoding = false;
      if (same) return;
      z.decodeErr = err;
      if (px) {
        bool sized = z.px && (z.px->srcW != px->srcW || z.px->srcH != px->srcH);
        z.px = px;
        z.stamp = stamp;
        z.bmp.Reset();
        z.bmpRt = nullptr;
        if (sized && !z.fit) ZoomClampPan();
      }
      Invalidate();
    });
  }, [this, alive, seq] {
    if (alive.expired() || !zv_ || zv_->decodeSeq != seq) return;
    zv_->decoding = false;
    zv_->decodeErr = kNoMemText;
    Invalidate();
  });
}

void MarkdownView::ZoomImageChanged(const wstring& path) {
  if (!zv_ || zv_->kind != MdZoom::Image || !IEq(path, zv_->path)) return;
  mdimg::Info info;
  if (mdimg::Peek(path, info) && info.st == mdimg::St::Ready) ZoomDecode();  // (again when the file changed)
  Invalidate();
}

// ---------------------------------------------------------------- geometry
bool MarkdownView::ZoomNatural(float& w, float& h) const {
  if (!zv_) return false;
  const MdZoom& z = *zv_;
  if (z.kind == MdZoom::Diagram) {
    if (!z.d) return false;
    D2D1_SIZE_F sz = mermaid::Size(*z.d);
    w = sz.width, h = sz.height;
  } else if (z.px) {  // 100%: one image pixel per screen pixel
    w = z.px->srcW * 96.f / dpi, h = z.px->srcH * 96.f / dpi;
  } else {
    mdimg::Info info;
    if (!mdimg::Peek(z.path, info) || info.st != mdimg::St::Ready || info.w <= 0 || info.h <= 0) return false;
    if (info.svg) w = (float)info.w, h = (float)info.h;  // (CSS px)
    else w = info.w * 96.f / dpi, h = info.h * 96.f / dpi;
  }
  return w > 0 && h > 0;
}

float MarkdownView::ZoomScale() const {
  if (!zv_) return 1;
  if (!zv_->fit) return zv_->zoom;
  float w, h;
  if (!ZoomNatural(w, h)) return 1;
  float s = std::min((W() - 2 * kPad) / w, (H() - kTop - kPad) / h);
  mdimg::Info info;
  bool raster = zv_->kind == MdZoom::Image && !(mdimg::Peek(zv_->path, info) && info.svg);
  s = std::min(s, raster ? 1.f : 2.f);  // (never pixels blown up to fit; vectors up to twice their size)
  return std::clamp(s, kMinZoom, kMaxZoom);
}

void MarkdownView::ZoomRect(float& x, float& y, float& w, float& h) const {
  float nw = 0, nh = 0;
  ZoomNatural(nw, nh);
  float s = ZoomScale();
  w = nw * s, h = nh * s;
  bool fit = zv_ && zv_->fit;
  x = (W() - w) / 2 + (fit ? 0 : zv_->panX);
  y = kTop + (H() - kTop - kPad - h) / 2 + (fit ? 0 : zv_->panY);
}

// Panned no further than to bring an edge of the target to the view area's edge; centred along a side it fits in.
void MarkdownView::ZoomClampPan() {
  if (!zv_) return;
  MdZoom& z = *zv_;
  float nw, nh;
  if (!ZoomNatural(nw, nh)) return;
  float w = nw * z.zoom, h = nh * z.zoom;
  float mx = std::max(0.f, (w - (W() - 2 * kPad)) / 2), my = std::max(0.f, (h - (H() - kTop - kPad)) / 2);
  z.panX = std::clamp(z.panX, -mx, mx);
  z.panY = std::clamp(z.panY, -my, my);
}

void MarkdownView::ZoomSet(float zoom, float cx, float cy, bool step) {
  if (!zv_) return;
  MdZoom& z = *zv_;
  float nw, nh;
  if (!ZoomNatural(nw, nh)) return;
  float x, y, w, h;
  ZoomRect(x, y, w, h);
  float s = ZoomScale();
  zoom = std::clamp(zoom, kMinZoom, kMaxZoom);
  if (step) {  // stops on the way: at the fit (zooming out) and at 100%
    bool wasFit = z.fit;
    z.fit = true;
    float fs = ZoomScale();
    z.fit = wasFit;
    if (!wasFit && s > fs + 1e-4f && zoom < fs - 1e-4f) {
      z.fit = true;
      z.hint = false;
      Invalidate();
      return;
    }
    if ((s < 1 - 1e-4f && zoom > 1 + 1e-4f) || (s > 1 + 1e-4f && zoom < 1 - 1e-4f)) zoom = 1;
  }
  float ix = (cx - x) / s, iy = (cy - y) / s;  // the target's point under (cx, cy), at 100%
  z.fit = false;
  z.zoom = zoom;
  float nx = cx - ix * zoom, ny = cy - iy * zoom;
  z.panX = nx - (W() - nw * zoom) / 2;
  z.panY = ny - (kTop + (H() - kTop - kPad - nh * zoom) / 2);
  ZoomClampPan();
  z.hint = false;
  Invalidate();
}

void MarkdownView::ZoomFit() {
  if (!zv_) return;
  zv_->fit = true;
  zv_->panX = zv_->panY = 0;
  zv_->hint = false;
  Invalidate();
}

void MarkdownView::ZoomKey(int how) {
  float cx = W() / 2, cy = kTop + (H() - kTop - kPad) / 2;  // (the view area's centre)
  if (how == 1) ZoomSet(ZoomScale() * 1.25f, cx, cy, true);
  else if (how == -1) ZoomSet(ZoomScale() * 0.8f, cx, cy, true);
  else if (how == 2) {
    float x, y, w, h;
    ZoomRect(x, y, w, h);
    // the target's centre stays where it is (when it is in view; else the view's centre)
    float px = std::clamp(x + w / 2, 0.f, W()), py = std::clamp(y + h / 2, kTop, H());
    ZoomSet(1, px, py);
  } else ZoomFit();
}

// ---------------------------------------------------------------- toolbar
std::vector<MarkdownView::ZoomBtn> MarkdownView::ZoomButtons() {
  std::vector<ZoomBtn> v;
  if (!zv_) return v;
  const float y = 11, h = 30, ib = 30, gap = 9;
  auto* fui = gfx::Fmt(gfx::Role::UISmall);
  float wActual = gfx::TextWidth(L"1:1", fui) + 20, wFit = gfx::TextWidth(L"适应", fui) + 20;
  float wPercent = std::max(gfx::TextWidth(L"100%", fui), gfx::TextWidth(L"1000%", fui)) + 12;
  bool diagram = zv_->kind == MdZoom::Diagram;
  // in a narrow pane (a side preview) the less needed buttons go first (the menus have them all): 适应 / 1:1 (the
  // percent menu), then - / + (the wheel, the keys), then 复制图片 (the ⋯ menu)
  bool fitGroup = true, steps = true, copy = diagram, percent = true;
  auto total = [&] {
    return 12 + ib + gap + (diagram ? ib * (copy ? 2 : 1) : ib) + (fitGroup ? gap + wActual + wFit : 0) +
           (percent ? gap + wPercent : 0) + (steps ? 2 * ib : 0) + 8;
  };
  if (total() > W() - 150) fitGroup = false;  // (room for the title too)
  if (total() > W() - 24) steps = false;
  if (total() > W() - 8) copy = false;
  if (total() > W() - 8) percent = false;  // (a very narrow pane: not cut off at the left edge)
  float x = W() - 12;
  auto add = [&](int id, float w) {
    x -= w;
    v.push_back({id, {x, y, x + w, y + h}});
  };
  add(BtnClose, ib);
  x -= gap;
  if (diagram) {
    add(BtnMore, ib);
    if (copy) add(BtnCopy, ib);
  } else if (zv_->url != L"data:") add(BtnOpen, ib);
  if (fitGroup) {
    x -= gap;
    add(BtnActual, wActual);
    add(BtnFit, wFit);
  }
  if (steps || percent) x -= gap;
  if (steps) add(BtnIn, ib);
  if (percent) add(BtnPercent, wPercent);
  if (steps) add(BtnOut, ib);
  return v;
}

int MarkdownView::ZoomBtnAt(float x, float y) {
  for (auto& b : ZoomButtons())
    if (In(b.r, x, y)) return b.id;
  return -1;
}

void MarkdownView::ZoomPress(int id) {
  if (!zv_) return;
  MdZoom& z = *zv_;
  switch (id) {
    case BtnClose: ZoomClose(); break;
    case BtnMore:
    case BtnPercent: {
      D2D1_RECT_F r{W() - 160, 11, W() - 12, 41};  // (below its button; one left out in a narrow pane: at the right)
      for (auto& b : ZoomButtons())
        if (b.id == id) r = b.r;
      if (id == BtnMore) DiagramMenu(z.block, r.left, r.bottom + 2);
      else ZoomMenu(r.left, r.bottom + 2, true);
      break;
    }
    case BtnCopy:
      if (z.kind == MdZoom::Diagram) DiagramAction(z.block, mermaid::ExCopyImage);
      break;
    case BtnOpen: {
      wstring path = z.path, url = z.url;
      if (!url.empty()) {
        if (url != L"data:") OpenUrl(url);
        break;
      }
      ZoomClose();
      if (g_wb) g_wb->OpenFile(path);
      break;
    }
    case BtnActual: ZoomKey(2); break;
    case BtnFit: ZoomKey(0); break;
    case BtnIn: ZoomKey(1); break;
    case BtnOut: ZoomKey(-1); break;
  }
}

// The viewer's menu (ids 42-48 and the export items 10-13; the levels 60-65): from the percent button the scales,
// else (a right click) everything.
void MarkdownView::ZoomMenu(float x, float y, bool levels) {
  if (!zv_) return;
  MdZoom& z = *zv_;
  HMENU m = CreatePopupMenu();
  float s = ZoomScale();
  if (levels) {
    AppendMenuW(m, MF_STRING | (z.fit ? MF_CHECKED : 0), 46, L"适应窗口\t0");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    for (int k = 0; k < (int)std::size(kLevels); k++)
      AppendMenuW(m, MF_STRING | (!z.fit && std::abs(s * 100 - kLevels[k]) < 0.5f ? MF_CHECKED : 0), 60 + k,
                  Format(L"%d%%%s", kLevels[k], kLevels[k] == 100 ? L"\t1" : L"").c_str());
  } else {
    AppendMenuW(m, MF_STRING, 44, L"放大\t+");
    AppendMenuW(m, MF_STRING, 45, L"缩小\t-");
    AppendMenuW(m, MF_STRING | (z.fit ? MF_CHECKED : 0), 46, L"适应窗口\t0");
    AppendMenuW(m, MF_STRING | (!z.fit && std::abs(s - 1) < 0.005f ? MF_CHECKED : 0), 47, L"实际大小 (100%)\t1");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (z.kind == MdZoom::Diagram) mermaid::AppendExportItems(m, 10);
    else if (z.url != L"data:") {
      AppendMenuW(m, MF_STRING, 42, z.url.empty() ? L"在标签页中打开图片" : L"在浏览器中打开图片");
      AppendMenuW(m, MF_STRING, 43, z.url.empty() ? L"复制图片路径" : L"复制图片地址");
    }
    if (z.url != L"data:") AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 48, L"关闭\tEsc");
  }
  if (ProbeMenu(m)) return;
  POINT p{Px(x), Px(y)};
  ClientToScreen(hwnd, &p);
  HideTip();
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (!zv_) return;  // (closed meanwhile: the document changed)
  float cx = W() / 2, cy = kTop + (H() - kTop - kPad) / 2;
  if (cmd == 44) ZoomKey(1);
  else if (cmd == 45) ZoomKey(-1);
  else if (cmd == 46) ZoomKey(0);
  else if (cmd == 47) ZoomKey(2);
  else if (cmd == 48) ZoomClose();
  else if (cmd >= 60 && cmd < 60 + (int)std::size(kLevels)) ZoomSet(kLevels[cmd - 60] / 100.f, cx, cy);
  else if (cmd >= 10 && cmd <= 13 && zv_->kind == MdZoom::Diagram) DiagramAction(zv_->block, cmd - 9);
  else if (cmd == 42) ZoomPress(BtnOpen);
  else if (cmd == 43) {
    Copy(zv_->url.empty() ? zv_->path : zv_->url);
    if (g_wb) g_wb->Notify(zv_->url.empty() ? L"已复制图片路径" : L"已复制图片地址");
  }
}

// ---------------------------------------------------------------- painting
void MarkdownView::ZoomPaint(Canvas& c) {
  MdZoom& z = *zv_;
  const Theme& t = g_theme;
  D2D1_COLOR_F bg = Hex(t.edBg), fg = Hex(t.edFg), muted = Alpha(fg, 0.6f);
  c.Fill(0, 0, W(), H(), bg);
  ZoomUpdate();
  float nw = 0, nh = 0;
  bool have = ZoomNatural(nw, nh);
  float x = 0, y = 0, w = 0, h = 0;
  auto* fui = gfx::Fmt(gfx::Role::UI);
  auto* fsmall = gfx::Fmt(gfx::Role::UISmall);
  if (!have) {
    const wchar_t* msg = z.kind == MdZoom::Diagram ? (z.note.empty() ? L"正在绘制图表…" : z.note.c_str()) : L"正在加载图片…";
    c.Text(msg, 20, kTop, W() - 40, H() - kTop - kPad, muted, fui, DWRITE_TEXT_ALIGNMENT_CENTER);
  } else {
    ZoomRect(x, y, w, h);
    float s = ZoomScale();
    if (z.kind == MdZoom::Diagram) {
      mermaid::Draw(*z.d, c.rt, {std::floor(x), std::floor(y)}, s, mermaid::ThemePalette(t));
    } else {
      D2D1_RECT_F dst = D2D1::RectF(x, y, x + w, y + h);
      bool drawn = false;
      if (z.px) {
        if (!z.bmp || z.bmpRt != c.rt) {
          z.bmp.Reset();
          float dx, dy;
          c.rt->GetDpi(&dx, &dy);
          D2D1_BITMAP_PROPERTIES bp =
              D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dx, dy);
          if (SUCCEEDED(c.rt->CreateBitmap(D2D1::SizeU(z.px->w, z.px->h), z.px->data.data(), z.px->w * 4, bp, &z.bmp)))
            z.bmpRt = c.rt;
        }
        if (z.bmp) {
          // screen pixels per bitmap pixel: blown up 3x and more, the pixels stay sharp squares (as the image viewer)
          float ratio = w * dpi / 96.f / z.px->w;
          ComPtr<ID2D1DeviceContext> dc;
          c.rt->QueryInterface(IID_PPV_ARGS(&dc));
          if (dc)
            dc->DrawBitmap(z.bmp.Get(), &dst, 1.f,
                           ratio >= 3   ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR
                           : ratio < 1 ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC
                                       : D2D1_INTERPOLATION_MODE_LINEAR,
                           nullptr, nullptr);
          else
            c.rt->DrawBitmap(z.bmp.Get(), dst, 1.f,
                             ratio >= 3 ? D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
          drawn = true;
        }
      }
      if (!drawn) drawn = mdimg::Draw(c.rt, z.path, dst);  // (SVG; a raster image until its full pixels are in)
      if (!drawn) c.Fill(x, y, w, h, Alpha(fg, 0.05f));
    }
  }
  // the title row: over the target when it is panned up there
  c.Fill(0, 0, W(), kTop, Alpha(bg, 0.94f));
  if (have && y < kTop) c.Fill(0, kTop - 1, W(), 1, Alpha(fg, 0.1f));
  auto btns = ZoomButtons();
  float right = btns.empty() ? W() - 16 : btns.back().r.left - 16;
  float tx = 18;
  if (right - tx > 40) {
    float tw = std::min(gfx::TextWidth(z.title, fui) + 2, right - tx);
    c.Text(z.title, tx, 0, tw, kTop + 2, fg, fui);
    tx += tw + 12;
    wstring info;
    if (have) {
      if (z.kind == MdZoom::Image && z.px) info = Format(L"%d × %d 像素", z.px->srcW, z.px->srcH);
      else info = Format(L"%.0f × %.0f", nw, nh);
    }
    if (z.kind == MdZoom::Image && z.decoding && !z.px) info += info.empty() ? L"正在载入原图…" : L" · 正在载入原图…";
    if (!info.empty() && right - tx > 30) {
      float iw = std::min(gfx::TextWidth(info, fsmall) + 2, right - tx);
      c.Text(info, tx, 0, iw, kTop + 2, muted, fsmall);
      tx += iw + 12;
    }
  }
  if (!z.note.empty() && have) {  // the source changed and cannot be drawn: the last good drawing shows, and why
    D2D1_COLOR_F warn = t.dark ? Hex(0xCCA700) : Hex(0xBF8803);
    float bx = 12, by = kTop + 6, bw = W() - 24, bh = 28;
    c.FillRound(bx, by, bw, bh, 5, bg);
    c.FillRound(bx, by, bw, bh, 5, Alpha(warn, t.dark ? 0.16f : 0.12f));
    c.StrokeRound(bx + 0.5f, by + 0.5f, bw - 1, bh - 1, 5, Alpha(warn, 0.5f));
    c.Icon(ic::Warning, bx + 14, by + bh / 2, warn, gfx::Role::IconSmall);
    c.Text(z.note + L" (显示的是上次绘制的图)", bx + 28, by, bw - 34, bh, fg, fsmall);
  }
  // the toolbar: one rounded bar, groups apart
  if (!btns.empty()) {
    float l = btns.back().r.left - 4, r = btns.front().r.right + 4, top = btns.front().r.top - 4, bot = btns.front().r.bottom + 4;
    D2D1_COLOR_F barBg = t.dark ? Hex(0x2B2B2E) : Hex(0xF8F8F8);
    c.FillRound(l, top + 1, r - l, bot - top, 6, Alpha(Hex(0x000000), t.dark ? 0.35f : 0.08f));  // (a soft shadow)
    c.FillRound(l, top, r - l, bot - top, 6, barBg);
    c.StrokeRound(l + 0.5f, top + 0.5f, r - l - 1, bot - top - 1, 6, Alpha(fg, 0.14f));
    float s = ZoomScale();
    for (size_t i = 0; i < btns.size(); i++) {
      const ZoomBtn& b = btns[i];
      float bw = b.r.right - b.r.left, bh = b.r.bottom - b.r.top, cx = (b.r.left + b.r.right) / 2, cy = (b.r.top + b.r.bottom) / 2;
      bool on = (b.id == BtnFit && z.fit) || (b.id == BtnActual && !z.fit && std::abs(s - 1) < 0.005f);
      if (z.hoverBtn == b.id || on) c.FillRound(b.r.left, b.r.top, bw, bh, 4, on && z.hoverBtn != b.id ? Alpha(t.accent, 0.18f) : t.hover);
      D2D1_COLOR_F ic = Alpha(fg, 0.85f);
      bool copied = b.id == BtnCopy && copiedImage_ == z.block && copiedImage_ >= 0;
      switch (b.id) {
        case BtnClose: c.Icon(ic::Close, cx, cy, ic); break;
        case BtnMore: c.Icon(ic::Ellipsis, cx, cy, ic); break;
        case BtnCopy: c.Icon(copied ? ic::Check : ic::Copy, cx, cy, copied ? t.gitAdded : ic); break;
        case BtnOpen: c.Icon(ic::LinkExternal, cx, cy, ic); break;
        case BtnIn: c.Icon(kIconZoomIn, cx, cy, ic); break;
        case BtnOut: c.Icon(kIconZoomOut, cx, cy, ic); break;
        case BtnActual: c.Text(L"1:1", b.r.left, b.r.top, bw, bh, ic, fsmall, DWRITE_TEXT_ALIGNMENT_CENTER); break;
        case BtnFit: c.Text(L"适应", b.r.left, b.r.top, bw, bh, ic, fsmall, DWRITE_TEXT_ALIGNMENT_CENTER); break;
        case BtnPercent:
          c.Text(Format(L"%d%%", (int)std::lround(s * 100)), b.r.left, b.r.top, bw, bh, fg, fsmall, DWRITE_TEXT_ALIGNMENT_CENTER);
          break;
      }
      // a separator between the groups
      if (i + 1 < btns.size() && btns[i + 1].r.right < b.r.left - 4) {
        float sx = std::floor((btns[i + 1].r.right + b.r.left) / 2);
        c.Fill(sx, b.r.top + 6, 1, bh - 12, Alpha(fg, 0.16f));
      }
    }
  }
  // how to use it, until it is first zoomed or panned
  if (z.hint && have && H() > 160) {
    const wchar_t* hint = W() >= 440 ? L"滚轮缩放 · 拖动平移 · 双击切换适应窗口 / 100% · Esc 关闭" : L"滚轮缩放 · 拖动平移 · Esc 关闭";
    float hw = std::min(gfx::TextWidth(hint, fsmall) + 28, W() - 24), hh = 26;
    float hx = (W() - hw) / 2, hy = H() - hh - 10;
    c.FillRound(hx, hy, hw, hh, hh / 2, t.dark ? Hex(0x2B2B2E, 0.92f) : Hex(0xF3F3F3, 0.95f));
    c.Text(hint, hx, hy, hw, hh, muted, fsmall, DWRITE_TEXT_ALIGNMENT_CENTER);
  }
}

// ---------------------------------------------------------------- input
void MarkdownView::ZoomWheel(float n, bool horizontal, unsigned) {
  if (!zv_) return;
  if (horizontal) {
    if (!zv_->fit) {
      zv_->panX -= n * 60;
      ZoomClampPan();
      zv_->hint = false;
      Invalidate();
    }
    return;
  }
  POINT p;
  GetCursorPos(&p);
  ScreenToClient(hwnd, &p);
  ZoomSet(ZoomScale() * std::pow(1.25f, n), Dip(p.x), Dip(p.y), true);
}

void MarkdownView::ZoomMouseMove(float x, float y) {
  MdZoom& z = *zv_;
  if (z.dragging && !Captured()) z.dragging = false;  // (the capture was taken away)
  if (z.dragging && z.fit) {  // dragging from the fit: at its scale (when there is anything to pan)
    float nw, nh, s = ZoomScale();
    if (!ZoomNatural(nw, nh) || (nw * s <= W() - 2 * kPad + 0.5f && nh * s <= H() - kTop - kPad + 0.5f)) return;
    z.zoom = s;
    z.fit = false;
    z.panX = z.panY = z.dragPanX = z.dragPanY = 0;
  }
  if (z.dragging) {
    z.panX = z.dragPanX + (x - z.dragX);
    z.panY = z.dragPanY + (y - z.dragY);
    ZoomClampPan();
    if (std::abs(x - z.dragX) + std::abs(y - z.dragY) > 3) z.hint = false;
    Invalidate();
    return;
  }
  int hb = ZoomBtnAt(x, y);
  if (hb != z.hoverBtn) {
    z.hoverBtn = hb;
    const BtnInfo* bi = Info(hb);
    if (bi) ShowTip(hwnd, hb == BtnOpen && !z.url.empty() ? L"在浏览器中打开图片" : bi->tip);
    else HideTip();
    Invalidate();
  }
}

void MarkdownView::ZoomMouseDown(float x, float y, int b, bool dbl) {
  MdZoom& z = *zv_;
  if (b == 1) {
    ZoomMenu(x, y, false);
    return;
  }
  if (b != 0) return;
  if (int id = ZoomBtnAt(x, y); id >= 0) {
    if (!dbl || (id != BtnClose && id != BtnOpen)) ZoomPress(id);  // (a double click on a button: pressed twice)
    return;
  }
  if (y < kTop) return;
  if (dbl) {  // fit <-> 100% (from 100%: twice that) at the point
    float s = ZoomScale();
    if (z.fit) ZoomSet(std::abs(s - 1) < 0.005f ? 2.f : 1.f, x, y);
    else ZoomFit();
    return;
  }
  z.dragging = true;
  z.dragX = x, z.dragY = y;
  z.dragPanX = z.panX, z.dragPanY = z.panY;
  Capture(true);
}

void MarkdownView::ZoomMouseUp() {
  if (zv_ && zv_->dragging) zv_->dragging = false;
  if (Captured()) Capture(false);
}

bool MarkdownView::ZoomKeyDown(UINT vk, unsigned mods) {
  if (mods & MOD_ALT_) return false;
  bool ctrl = (mods & MOD_CTRL_) != 0;
  if (ctrl && (vk == 'C' || vk == VK_INSERT)) {
    if (zv_->kind == MdZoom::Diagram) ZoomPress(BtnCopy);
    return true;
  }
  switch (vk) {
    case VK_ESCAPE: ZoomClose(); return true;
    case VK_OEM_PLUS: case VK_ADD: ZoomKey(1); return true;
    case VK_OEM_MINUS: case VK_SUBTRACT: ZoomKey(-1); return true;
    case '0': case VK_NUMPAD0: ZoomKey(0); return true;
    case '1': case VK_NUMPAD1: if (!ctrl) ZoomKey(2); return true;
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
      if (!zv_->fit) {
        zv_->panX += vk == VK_LEFT ? 60 : vk == VK_RIGHT ? -60 : 0;
        zv_->panY += vk == VK_UP ? 60 : vk == VK_DOWN ? -60 : 0;
        ZoomClampPan();
        zv_->hint = false;
        Invalidate();
      }
      return true;
  }
  return !ctrl;  // (the document under the viewer does not scroll; Ctrl shortcuts go on)
}

HCURSOR MarkdownView::ZoomCursor(float x, float y) {
  MdZoom& z = *zv_;
  if (z.dragging) return LoadCursor(nullptr, IDC_SIZEALL);
  if (ZoomBtnAt(x, y) >= 0) return LoadCursor(nullptr, IDC_HAND);
  float nw, nh;
  if (y >= kTop && ZoomNatural(nw, nh)) {
    float s = ZoomScale();
    if (nw * s > W() - 2 * kPad + 0.5f || nh * s > H() - kTop - kPad + 0.5f) return LoadCursor(nullptr, IDC_SIZEALL);
  }
  return LoadCursor(nullptr, IDC_ARROW);
}

// ---------------------------------------------------------------- test hooks (`view markdown zoom…`)
wstring MarkdownView::ZoomRemote(const wstring& op, const wstring& arg) {
  auto p = Split(arg, L' ');
  auto num = [&](size_t i) { return i < p.size() ? (float)_wtof(p[i].c_str()) : 0.f; };
  auto state = [&]() -> wstring {
    if (!zv_) return L"open=0";
    MdZoom& z = *zv_;
    float x = 0, y = 0, w = 0, h = 0, nw = 0, nh = 0;
    bool have = ZoomNatural(nw, nh);
    if (have) ZoomRect(x, y, w, h);
    wstring s = Format(L"open=1 kind=%s block=%d scale=%.4f fit=%d offset=%.1f,%.1f rect=%.1f,%.1f,%.1f,%.1f nat=%.1fx%.1f "
                       L"view=%.0fx%.0f dpi=%.0f hint=%d",
                       z.kind == MdZoom::Diagram ? L"diagram" : L"image", z.block, ZoomScale(), (int)z.fit, z.fit ? 0.f : z.panX,
                       z.fit ? 0.f : z.panY, x, y, w, h, nw, nh, W(), H(), dpi, (int)z.hint);
    if (z.kind == MdZoom::Diagram)
      s += Format(L" diagram=%d/%d pending=%d code=%d", z.ordinal + 1, z.count, (int)z.mb.Pending(), (int)z.code.size()) +
           L" note=[" + z.note + L"]";
    else
      s += Format(L" hires=%s decoding=%d", z.px ? Format(L"%dx%d", z.px->w, z.px->h).c_str() : L"-", (int)z.decoding) +
           L" path=" + z.path;
    return s + L" title=[" + z.title + L"]";
  };
  if (op == L"zoom") {  // zoom img <i> (zoom <block>: markdown.cpp)
    bool ok = !p.empty() && p[0] == L"img" && ZoomImage(p.size() > 1 ? _wtoi(p[1].c_str()) : -1);
    return ok ? L"ok " + state() : L"error: not a loaded image";
  }
  if (op == L"zoomstate") return state();
  if (op == L"zoombtn") {  // zoombtn <block>: a hovered diagram's "放大" button (view DIPs)
    int i = _wtoi(arg.c_str());
    D2D1_RECT_F r;
    if (i < 0 || i >= (int)blocks_.size() || !ZoomButtonRect(*blocks_[i], r)) return L"error: no zoom button";
    return Format(L"%.0f %.0f %.0f %.0f", r.left, r.top, r.right - r.left, r.bottom - r.top);
  }
  if (op == L"zoomimgbtn") {  // zoomimgbtn <i>: image i's "放大" button (shown while the mouse is over the image)
    D2D1_RECT_F r;
    if (!ImageZoomButton(_wtoi(arg.c_str()), r)) return L"error: no zoom button";
    return Format(L"%.0f %.0f %.0f %.0f hover=%d", r.left, r.top, r.right - r.left, r.bottom - r.top, hoverImg_);
  }
  if (op == L"zoomimgat") {  // zoomimgat x y: the image at a view point
    D2D1_RECT_F r{};
    int i = ImageAt(num(0), num(1), &r);
    return i < 0 ? L"none" : Format(L"%d %.0f %.0f %.0f %.0f", i, r.left, r.top, r.right - r.left, r.bottom - r.top);
  }
  if (op == L"zoombuttons") {  // name x y w h per toolbar button
    wstring s;
    for (auto& b : ZoomButtons())
      s += Format(L"%s %.0f %.0f %.0f %.0f\n", Info(b.id)->name, b.r.left, b.r.top, b.r.right - b.r.left, b.r.bottom - b.r.top);
    return s;
  }
  if (op != L"zoomop") return L"error: zoom <block>|zoom img <i>|zoomstate|zoomop …|zoombtn <block>|zoomimgbtn <i>|zoomimgat x y|zoombuttons";
  if (!zv_) return L"error: the zoom viewer is not open";
  wstring what = p.empty() ? L"" : p[0];
  if (what == L"in") ZoomKey(1);
  else if (what == L"out") ZoomKey(-1);
  else if (what == L"fit") ZoomKey(0);
  else if (what == L"actual") ZoomKey(2);
  else if (what == L"set") ZoomSet(num(1), W() / 2, kTop + (H() - kTop - kPad) / 2);  // set <scale>
  else if (what == L"pan") {  // pan dx dy: as a drag by that much
    ZoomMouseDown(W() / 2, H() / 2, 0, false);
    ZoomMouseMove(W() / 2 + num(1), H() / 2 + num(2));
    ZoomMouseUp();
  } else if (what == L"wheel") {  // wheel n x y
    ZoomSet(ZoomScale() * std::pow(1.25f, num(1)), num(2), num(3), true);
  } else if (what == L"drag") {  // drag x1 y1 x2 y2
    ZoomMouseDown(num(1), num(2), 0, false);
    ZoomMouseMove((num(1) + num(3)) / 2, (num(2) + num(4)) / 2);
    ZoomMouseMove(num(3), num(4));
    ZoomMouseUp();
  } else if (what == L"dbl") {
    ZoomMouseDown(num(1), num(2), 0, true);
    ZoomMouseUp();
  } else if (what == L"key") {  // key esc|plus|minus|0|1|left|right|up|down|ctrl+c
    static const std::pair<const wchar_t*, UINT> keys[] = {{L"esc", VK_ESCAPE}, {L"plus", VK_OEM_PLUS}, {L"minus", VK_OEM_MINUS},
                                                           {L"0", '0'},          {L"1", '1'},          {L"left", VK_LEFT},
                                                           {L"right", VK_RIGHT}, {L"up", VK_UP},       {L"down", VK_DOWN}};
    wstring k = p.size() > 1 ? p[1] : L"";
    if (k == L"ctrl+c") {
      if (!mdhtml::TestClipboard()) return L"error: testclip 1 first";
      KeyDown('C', MOD_CTRL_);
    } else {
      UINT vk = 0;
      for (auto& [n, v] : keys)
        if (k == n) vk = v;
      if (!vk) return L"error: key esc|plus|minus|0|1|left|right|up|down|ctrl+c";
      KeyDown(vk, 0);
    }
  } else if (what == L"btn") {  // btn <name>: as clicked (the menus of "more" / "percent" listed, not opened)
    wstring n = p.size() > 1 ? p[1] : L"";
    int id = -1;
    for (auto& b : kBtns)
      if (n == b.name) id = b.id;
    if (id < 0) return L"error: btn close|more|copy|open|actual|fit|in|percent|out";
    if (id == BtnCopy && !mdhtml::TestClipboard()) return L"error: testclip 1 first";
    if (id == BtnOpen) return L"error: open opens a tab (not in tests)";
    if (id == BtnMore || id == BtnPercent) {
      wstring items;
      menuProbe_ = &items;
      ZoomPress(id);
      menuProbe_ = nullptr;
      return items;
    }
    ZoomPress(id);
    if (id == BtnCopy) return L"ok\n" + mermaid::TestClipboard();
  } else if (what == L"close") ZoomClose();
  else return L"error: zoomop in|out|fit|actual|set s|pan dx dy|wheel n x y|drag x1 y1 x2 y2|dbl x y|key k|btn name|close";
  return L"ok " + state();
}
