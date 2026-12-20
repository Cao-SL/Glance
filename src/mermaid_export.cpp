// Mermaid diagrams as images, for documents, slides and chats: offscreen rendering (a WIC bitmap render target at
// 2x, independent of the screen's scaling), PNG files and the clipboard (CF_DIB + "PNG"), standalone SVG, and the
// export actions the Markdown preview's menu and the command palette run.
#include <cmath>

#include "mermaid_impl.h"

#include <commdlg.h>
#include "textio.h"

namespace mermaid {
namespace {
constexpr float kPad = 8;                // DIPs of background around the diagram
constexpr int kMaxSide = 16384;          // pixels
constexpr double kMaxPixels = 48e6;      // (about 190 MB of 32-bit pixels)
constexpr float kExportFontSize = 16;    // DIPs (Mermaid's own default): images are the same whatever the zoom

// the colours an image uses: GitHub-like text on white (what documents, slides and chats are), or the dark theme
Palette ExportPalette(bool dark) {
  Theme t{};
  t.dark = dark;
  t.edBg = dark ? 0x1F1F1F : 0xFFFFFF;
  t.edFg = dark ? 0xCCCCCC : 0x24292F;
  return ThemePalette(t);
}

struct TestClip {
  bool on = false;
  wstring desc;  // what the last copy put on the clipboard
};
TestClip& Tc() {
  static TestClip t;
  return t;
}
bool TestMode() { return Tc().on; }

ComPtr<IWICImagingFactory> Wic() {
  ComPtr<IWICImagingFactory> w;
  CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&w));
  return w;
}

wstring Hr(HRESULT hr) { return Format(L"0x%08X", (unsigned)hr); }

// the scale that fits the limits (at most the one asked for); 0 when even half size does not
float FitScale(const Diagram& d, float want) {
  double w = d.w + 2 * kPad, h = d.h + 2 * kPad;
  double s = want;
  s = std::min(s, (kMaxSide - 1) / w);
  s = std::min(s, (kMaxSide - 1) / h);
  s = std::min(s, std::sqrt(kMaxPixels / (w * h)));
  if (s < want) s = std::floor(s * 100) / 100;
  return s >= 0.5 ? (float)s : 0.f;
}
}  // namespace

// ================================================================ rendering
bool Render(const Diagram& d, float scale, bool dark, ComPtr<IWICBitmap>& out, float& used, std::wstring* err) {
  auto fail = [&](const wstring& m) {
    if (err) *err = m;
    return false;
  };
  if (!(d.w > 0 && d.h > 0) || !std::isfinite(d.w) || !std::isfinite(d.h)) return fail(L"导出失败: 图的尺寸无效");
  used = FitScale(d, std::clamp(scale, 0.5f, 4.f));
  if (used <= 0)
    return fail(Format(L"图太大: 无法导出为图片（%.0f×%.0f，即使按一半尺寸也超过 %d 像素或 %.0f 万像素）", d.w, d.h, kMaxSide,
                       kMaxPixels / 1e4));
  UINT W = (UINT)std::ceil((d.w + 2 * kPad) * used), H = (UINT)std::ceil((d.h + 2 * kPad) * used);
  ComPtr<IWICImagingFactory> wic = Wic();
  if (!wic) return fail(L"导出失败: WIC 不可用");
  ComPtr<IWICBitmap> bmp;
  HRESULT hr = wic->CreateBitmap(W, H, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
  if (FAILED(hr)) return fail(L"导出失败: 内存不足（" + Hr(hr) + L"）");
  auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
  auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, pf, 96.f, 96.f);
  ComPtr<ID2D1RenderTarget> rt;
  hr = gfx::D2D()->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt);
  if (FAILED(hr)) return fail(L"导出失败: 无法创建绘图目标（" + Hr(hr) + L"）");
  Palette pal = ExportPalette(dark);
  rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);  // (ClearType fringes look wrong once scaled)
  rt->BeginDraw();
  rt->Clear(pal.c[Bg]);
  Draw(d, rt.Get(), {kPad * used, kPad * used}, used, pal);
  hr = rt->EndDraw();
  if (FAILED(hr)) return fail(L"导出失败: 绘制出错（" + Hr(hr) + L"）");
  out = bmp;
  return true;
}

namespace {
bool EncodePng(IWICBitmap* bmp, float scale, std::string& png, wstring& err) {
  ComPtr<IWICImagingFactory> wic = Wic();
  ComPtr<IStream> stm;
  ComPtr<IWICBitmapEncoder> enc;
  ComPtr<IWICBitmapFrameEncode> frame;
  ComPtr<IWICFormatConverter> conv;
  HRESULT hr = wic ? S_OK : E_FAIL;
  if (SUCCEEDED(hr)) hr = CreateStreamOnHGlobal(nullptr, TRUE, &stm);
  if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
  if (SUCCEEDED(hr)) hr = enc->Initialize(stm.Get(), WICBitmapEncoderNoCache);
  if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, nullptr);
  if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
  UINT w = 0, h = 0;
  if (SUCCEEDED(hr)) hr = bmp->GetSize(&w, &h);
  if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
  // the resolution says how large it is meant to be: Word and PowerPoint insert it at the diagram's size, sharp
  if (SUCCEEDED(hr)) hr = frame->SetResolution(96.0 * scale, 96.0 * scale);
  WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;  // (opaque: no alpha channel, a smaller file)
  if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
  if (SUCCEEDED(hr)) hr = wic->CreateFormatConverter(&conv);
  if (SUCCEEDED(hr)) hr = conv->Initialize(bmp, fmt, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
  if (SUCCEEDED(hr)) hr = frame->WriteSource(conv.Get(), nullptr);
  if (SUCCEEDED(hr)) hr = frame->Commit();
  if (SUCCEEDED(hr)) hr = enc->Commit();
  HGLOBAL g = nullptr;
  if (SUCCEEDED(hr)) hr = GetHGlobalFromStream(stm.Get(), &g);
  STATSTG st{};
  if (SUCCEEDED(hr)) hr = stm->Stat(&st, STATFLAG_NONAME);
  if (FAILED(hr)) return err = L"导出失败: PNG 编码出错（" + Hr(hr) + L"）", false;
  const char* p = (const char*)GlobalLock(g);
  if (!p) return err = L"导出失败: 内存不足", false;
  png.assign(p, (size_t)st.cbSize.QuadPart);
  GlobalUnlock(g);
  return true;
}

// a bottom-up 24-bit DIB (CF_DIB: what every program that takes pictures reads)
bool MakeDib(IWICBitmap* bmp, std::string& dib, wstring& err) {
  UINT w = 0, h = 0;
  bmp->GetSize(&w, &h);
  WICRect r{0, 0, (INT)w, (INT)h};
  ComPtr<IWICBitmapLock> lock;
  UINT stride = 0, size = 0;
  BYTE* data = nullptr;
  if (FAILED(bmp->Lock(&r, WICBitmapLockRead, &lock)) || FAILED(lock->GetStride(&stride)) ||
      FAILED(lock->GetDataPointer(&size, &data)) || !data)
    return err = L"导出失败: 无法读取像素", false;
  size_t row = ((size_t)w * 3 + 3) & ~(size_t)3;
  BITMAPINFOHEADER bi{};
  bi.biSize = sizeof(bi);
  bi.biWidth = (LONG)w;
  bi.biHeight = (LONG)h;
  bi.biPlanes = 1;
  bi.biBitCount = 24;
  bi.biCompression = BI_RGB;
  bi.biSizeImage = (DWORD)(row * h);
  bi.biXPelsPerMeter = bi.biYPelsPerMeter = 3780;
  try {
    dib.assign(sizeof(bi) + row * h, '\0');
  } catch (const std::bad_alloc&) {
    return err = L"导出失败: 内存不足", false;
  }
  memcpy(dib.data(), &bi, sizeof(bi));
  for (UINT y = 0; y < h; y++) {
    const BYTE* s = data + (size_t)y * stride;
    BYTE* o = (BYTE*)dib.data() + sizeof(bi) + (size_t)(h - 1 - y) * row;
    for (UINT x = 0; x < w; x++) o[x * 3] = s[x * 4], o[x * 3 + 1] = s[x * 4 + 1], o[x * 3 + 2] = s[x * 4 + 2];
  }
  return true;
}

bool PutClipboard(HWND owner, const std::string& dib, const std::string& png, wstring& err) {
  if (!OpenClipboard(owner)) return err = L"无法打开剪贴板（可能被其他程序占用）", false;
  EmptyClipboard();
  auto put = [&](UINT fmt, const std::string& bytes) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    if (!h) return false;
    void* p = GlobalLock(h);
    if (!p) return GlobalFree(h), false;
    memcpy(p, bytes.data(), bytes.size());
    GlobalUnlock(h);
    if (!SetClipboardData(fmt, h)) return GlobalFree(h), false;
    return true;
  };
  bool ok = put(CF_DIB, dib);
  ok = put(RegisterClipboardFormatW(L"PNG"), png) && ok;
  CloseClipboard();
  if (!ok) err = L"复制图片失败: 内存不足";
  return ok;
}
}  // namespace

// ================================================================ SVG
namespace {
std::string Num(float v) {
  char b[32];
  snprintf(b, sizeof b, "%.2f", std::isfinite(v) ? v : 0.f);
  std::string s = b;
  while (s.size() > 1 && s.back() == '0') s.pop_back();
  if (s.back() == '.') s.pop_back();
  if (s == "-0") s = "0";
  return s;
}
std::string Pt(D2D1_POINT_2F p) { return Num(p.x) + "," + Num(p.y); }
std::string Esc(const wstring& w) {
  std::string s = Narrow(w), o;
  for (char c : s) {
    switch (c) {
      case '&': o += "&amp;"; break;
      case '<': o += "&lt;"; break;
      case '>': o += "&gt;"; break;
      case '"': o += "&quot;"; break;
      default:
        if ((unsigned char)c >= 0x20 || c == '\t') o += c;
    }
  }
  return o;
}
std::string Color(D2D1_COLOR_F c, const char* attr) {
  char b[64];
  snprintf(b, sizeof b, " %s=\"#%02X%02X%02X\"", attr, (int)std::lround(std::clamp(c.r, 0.f, 1.f) * 255),
           (int)std::lround(std::clamp(c.g, 0.f, 1.f) * 255), (int)std::lround(std::clamp(c.b, 0.f, 1.f) * 255));
  std::string s = b;
  if (c.a < 0.999f) s += std::string(" ") + attr + "-opacity=\"" + Num(c.a) + "\"";
  return s;
}
}  // namespace

std::string Svg(const Diagram& d, bool dark) {
  Palette pal = ExportPalette(dark);
  const float k = d.k;
  auto col = [&](uint8_t role, uint32_t custom) {
    return custom ? Hex(custom & 0xFFFFFF, ((custom >> 24) & 255) / 255.f) : pal.c[role < RoleCount ? role : NodeText];
  };
  float W = d.w + 2 * kPad, H = d.h + 2 * kPad;
  std::string font = Esc(gfx::UiFont());
  std::string o = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" + Num(W) +
                  "\" height=\"" + Num(H) + "\" viewBox=\"0 0 " + Num(W) + " " + Num(H) + "\" font-family=\"" + font +
                  ", 'Segoe UI', 'Microsoft YaHei', 'PingFang SC', sans-serif\">\n";
  o += "<rect width=\"100%\" height=\"100%\"" + Color(pal.c[Bg], "fill") + "/>\n";
  o += "<g transform=\"translate(" + Num(kPad) + "," + Num(kPad) + ")\">\n";
  auto strokeAttrs = [&](const Item& it, D2D1_COLOR_F c) {
    std::string s = Color(c, "stroke") + " stroke-width=\"" + Num(it.sw) + "\"";
    if (it.dash == 1) s += " stroke-dasharray=\"" + Num(4 * it.sw) + " " + Num(3 * it.sw) + "\"";
    else if (it.dash == 2) s += " stroke-dasharray=\"" + Num(1 * it.sw) + " " + Num(2 * it.sw) + "\"";
    else s += " stroke-linecap=\"round\" stroke-linejoin=\"round\"";
    return s;
  };
  for (const Item& it : d.items) {
    switch (it.kind) {
      case Item::Shape: {
        const D2D1_RECT_F& r = it.r;
        float w = r.right - r.left, h = r.bottom - r.top;
        std::string paint = it.noFill ? std::string(" fill=\"none\"") : Color(col(it.fillRole, it.fill), "fill");
        paint += !it.noStroke && it.sw > 0 ? strokeAttrs(it, col(it.strokeRole, it.stroke)) : std::string(" stroke=\"none\"");
        switch (it.shape) {
          case S_Rect:
          case S_Sub:
            o += "<rect x=\"" + Num(r.left) + "\" y=\"" + Num(r.top) + "\" width=\"" + Num(w) + "\" height=\"" + Num(h) + "\"" + paint + "/>\n";
            if (it.shape == S_Sub && !it.noStroke) {
              float in = std::min(8 * k, w * 0.12f);
              o += "<path d=\"M" + Num(r.left + in) + "," + Num(r.top) + "V" + Num(r.bottom) + "M" + Num(r.right - in) + "," +
                   Num(r.top) + "V" + Num(r.bottom) + "\" fill=\"none\"" + strokeAttrs(it, col(it.strokeRole, it.stroke)) + "/>\n";
            }
            break;
          case S_Round:
          case S_Stadium: {
            float rad = it.shape == S_Stadium ? std::min(w, h) / 2 : std::min(it.radius, std::min(w, h) / 2);
            o += "<rect x=\"" + Num(r.left) + "\" y=\"" + Num(r.top) + "\" width=\"" + Num(w) + "\" height=\"" + Num(h) + "\" rx=\"" +
                 Num(rad) + "\"" + paint + "/>\n";
            break;
          }
          case S_Circle:
          case S_DCircle:
          case S_Ellipse: {
            float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
            o += "<ellipse cx=\"" + Num(cx) + "\" cy=\"" + Num(cy) + "\" rx=\"" + Num(w / 2) + "\" ry=\"" + Num(h / 2) + "\"" + paint + "/>\n";
            if (it.shape == S_DCircle && !it.noStroke) {
              float in = 4 * k;
              o += "<ellipse cx=\"" + Num(cx) + "\" cy=\"" + Num(cy) + "\" rx=\"" + Num(std::max(1.f, w / 2 - in)) + "\" ry=\"" +
                   Num(std::max(1.f, h / 2 - in)) + "\" fill=\"none\"" + strokeAttrs(it, col(it.strokeRole, it.stroke)) + "/>\n";
            }
            break;
          }
          case S_Cyl: {
            float l = r.left, t = r.top, rr = r.right, b = r.bottom;
            float ry = std::clamp(w / 2 * 0.15f, 3.f, 10.f), rx = w / 2;
            std::string a = "A" + Num(rx) + "," + Num(ry) + " 0 0 0 ";
            o += "<path d=\"M" + Num(l) + "," + Num(t + ry) + "L" + Num(l) + "," + Num(b - ry) + a + Num(rr) + "," + Num(b - ry) + "L" +
                 Num(rr) + "," + Num(t + ry) + a + Num(l) + "," + Num(t + ry) + "Z\"" + paint + "/>\n";
            o += "<path d=\"M" + Num(l) + "," + Num(t + ry) + a + Num(rr) + "," + Num(t + ry) + "\" fill=\"none\"" +
                 (it.noStroke ? std::string(" stroke=\"none\"") : strokeAttrs(it, col(it.strokeRole, it.stroke))) + "/>\n";
            break;
          }
          default: {
            std::vector<D2D1_POINT_2F> pts = ShapeOutline(it, k);
            if (pts.size() < 3) break;
            std::string p;
            for (auto& q : pts) p += (p.empty() ? "" : " ") + Pt(q);
            o += "<polygon points=\"" + p + "\"" + paint + "/>\n";
          }
        }
        break;
      }
      case Item::Line: {
        if (it.pts.size() < 2) break;
        std::string p;
        for (auto& q : it.pts) p += (p.empty() ? "" : " ") + Pt(q);
        o += "<polyline points=\"" + p + "\" fill=\"none\"" + strokeAttrs(it, col(it.strokeRole, it.stroke)) + "/>\n";
        break;
      }
      case Item::Polygon: {
        if (it.pts.size() < 3) break;
        std::string p;
        for (auto& q : it.pts) p += (p.empty() ? "" : " ") + Pt(q);
        D2D1_COLOR_F c = col(it.strokeRole, it.stroke);
        o += "<polygon points=\"" + p + "\"" + Color(c, "fill") + Color(c, "stroke") + " stroke-width=\"" + Num(0.6f * k) +
             "\" stroke-linejoin=\"round\"/>\n";
        break;
      }
      case Item::Text: {
        if (it.label < 0 || it.label >= (int)d.labels.size() || !d.labels[it.label].lay) break;
        IDWriteTextLayout* lay = d.labels[it.label].lay.Get();
        UINT32 n = 0;
        lay->GetLineMetrics(nullptr, 0, &n);
        std::vector<DWRITE_LINE_METRICS> lm(n);
        if (!n || FAILED(lay->GetLineMetrics(lm.data(), n, &n))) break;
        // the text, from the layout's own runs: get it back through the layout's text length and hit tests
        UINT32 len = 0;
        for (auto& m : lm) len += m.length;
        DWRITE_TEXT_ALIGNMENT al = lay->GetTextAlignment();
        float fs = 0;
        DWRITE_FONT_WEIGHT wg = DWRITE_FONT_WEIGHT_NORMAL;
        DWRITE_FONT_STYLE fsty = DWRITE_FONT_STYLE_NORMAL;
        lay->GetFontSize(0, &fs);
        lay->GetFontWeight(0, &wg);
        lay->GetFontStyle(0, &fsty);
        BOOL under = FALSE;
        lay->GetUnderline(0, &under);
        float lw = lay->GetMaxWidth();
        std::string anchor = al == DWRITE_TEXT_ALIGNMENT_CENTER ? "middle" : al == DWRITE_TEXT_ALIGNMENT_TRAILING ? "end" : "start";
        float x = al == DWRITE_TEXT_ALIGNMENT_CENTER ? it.r.left + lw / 2 : al == DWRITE_TEXT_ALIGNMENT_TRAILING ? it.r.left + lw : it.r.left;
        std::string attrs = " font-size=\"" + Num(fs) + "\"" + Color(col(it.fillRole, it.fill), "fill") + " text-anchor=\"" + anchor + "\"";
        if (wg >= DWRITE_FONT_WEIGHT_SEMI_BOLD) attrs += " font-weight=\"600\"";
        if (fsty != DWRITE_FONT_STYLE_NORMAL) attrs += " font-style=\"italic\"";
        if (under) attrs += " text-decoration=\"underline\"";
        const wstring& text = d.labels[it.label].text;
        float top = it.r.top;
        UINT32 pos = 0;
        for (auto& m : lm) {
          wstring line = pos < text.size() ? text.substr(pos, m.length - m.newlineLength) : L"";
          pos += m.length;
          while (!line.empty() && (line.back() == ' ' || line.back() == '\r' || line.back() == '\n')) line.pop_back();
          if (!line.empty())
            o += "<text x=\"" + Num(x) + "\" y=\"" + Num(top + m.baseline) + "\"" + attrs + " xml:space=\"preserve\">" + Esc(line) + "</text>\n";
          top += m.height;
        }
        break;
      }
    }
  }
  o += "</g>\n</svg>\n";
  return o;
}

// ================================================================ export actions
namespace {
// a file name from the diagram's title (front matter, a "title" line, "pie title ..."), else the hint
wstring FileStem(const wstring& code, const wstring& hint) {
  wstring title;
  std::vector<wstring> lines = Split(code, L'\n');
  size_t i = 0;
  while (i < lines.size() && TrimW(lines[i]).empty()) i++;
  if (i < lines.size() && TrimW(lines[i]) == L"---") {
    for (size_t j = i + 1; j < lines.size() && TrimW(lines[j]) != L"---"; j++)
      if (wstring t = TrimW(lines[j]); t.rfind(L"title:", 0) == 0) title = TrimW(t.substr(6));
  }
  for (size_t j = 0; j < lines.size() && title.empty() && j < 400; j++) {
    wstring t = TrimW(lines[j]);
    if (Kw(t, L"title")) title = TrimW(t.substr(5));
    else if (KwI(t, L"pie")) {
      size_t p = LowerW(t).find(L"title ");
      if (p != wstring::npos) title = TrimW(t.substr(p + 6));
    }
  }
  if (title.size() >= 2 && (title[0] == '"' || title[0] == '\'') && title.back() == title[0]) title = title.substr(1, title.size() - 2);
  wstring o;
  for (wchar_t c : CleanLabel(title)) {
    if (c < 32 || wcschr(L"\\/:*?\"<>|", c)) c = c == '\n' ? ' ' : '_';
    o += c;
  }
  o = TrimW(o);
  while (!o.empty() && (o.back() == '.' || o.back() == ' ')) o.pop_back();
  if (o.size() > 60) o = TrimW(o.substr(0, 60));
  return o.empty() ? hint : o;
}

bool AskPath(HWND owner, const wstring& dir, const wstring& stem, bool svg, wstring& path) {
  wchar_t buf[MAX_PATH * 2] = {};
  wcsncpy_s(buf, (stem + (svg ? L".svg" : L".png")).c_str(), _TRUNCATE);
  OPENFILENAMEW ofn{sizeof(ofn)};
  ofn.hwndOwner = owner ? GetAncestor(owner, GA_ROOT) : g_mainHwnd;
  ofn.lpstrFile = buf;
  ofn.nMaxFile = (DWORD)std::size(buf);
  ofn.lpstrFilter = svg ? L"SVG 图像 (*.svg)\0*.svg\0所有文件 (*.*)\0*.*\0" : L"PNG 图片 (*.png)\0*.png\0所有文件 (*.*)\0*.*\0";
  ofn.lpstrDefExt = svg ? L"svg" : L"png";
  ofn.lpstrTitle = svg ? L"另存为 SVG" : L"另存为 PNG";
  ofn.lpstrInitialDir = dir.empty() ? nullptr : dir.c_str();
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
  if (!GetSaveFileNameW(&ofn)) return false;
  path = buf;
  return true;
}

wstring SizeText(IWICBitmap* bmp) {
  UINT w = 0, h = 0;
  bmp->GetSize(&w, &h);
  return Format(L"%u×%u 像素", w, h);
}
}  // namespace

void AppendExportItems(HMENU m, UINT firstId) {
  AppendMenuW(m, MF_STRING, firstId + ExCopyImage - 1, L"复制图片");
  AppendMenuW(m, MF_STRING, firstId + ExSavePng - 1, L"另存为 PNG…");
  AppendMenuW(m, MF_STRING, firstId + ExSaveSvg - 1, L"另存为 SVG…");
  AppendMenuW(m, MF_STRING, firstId + ExCopySource - 1, L"复制 Mermaid 源码");
}

std::wstring Export(int action, const std::wstring& code, const std::wstring& nameHint, const std::wstring& dir, HWND owner,
                    const std::wstring& path0, float scale, bool* okOut, bool dark) {
  bool ok = false;
  auto done = [&](const wstring& m, bool good) {
    ok = good;
    if (okOut) *okOut = ok;
    return m;
  };
  if (okOut) *okOut = false;
  if (action == ExCopySource) {
    if (TestMode()) {
      Tc().desc = L"text " + code;
    } else if (!SetClipboardText(owner, code))
      return done(L"无法打开剪贴板（可能被其他程序占用）", false);
    return done(L"已复制 Mermaid 源码", true);
  }
  if (action < ExCopyImage || action > ExCopySource) return done(L"error: unknown action", false);
  wstring err;
  auto d = Build(Narrow(code), kExportFontSize, gfx::DW(), &err);
  if (!d) return done(err.empty() ? L"Mermaid: 无法绘制" : err, false);
  wstring path = path0;
  if (action == ExSavePng || action == ExSaveSvg) {
    if (path.empty() && !AskPath(owner, dir, FileStem(code, nameHint.empty() ? L"diagram" : nameHint), action == ExSaveSvg, path))
      return done(L"", false);  // (cancelled)
  }
  if (action == ExSaveSvg) {
    std::string svg = Svg(*d, dark);
    if (!WriteAtomic(path, svg, &err)) return done(L"无法保存 " + PathName(path) + (err.empty() ? L"" : L": " + err), false);
    return done(Format(L"已保存 SVG: %s（%.0f×%.0f）", path.c_str(), d->w + 2 * kPad, d->h + 2 * kPad), true);
  }
  ComPtr<IWICBitmap> bmp;
  float used = 0;
  if (!Render(*d, scale, dark, bmp, used, &err)) return done(err, false);
  wstring note = used + 0.001f < scale ? Format(L"；图较大，已按 %.2g 倍导出", used) : L"";
  std::string png;
  if (!EncodePng(bmp.Get(), used, png, err)) return done(err, false);
  if (action == ExSavePng) {
    if (!WriteAtomic(path, png, &err)) return done(L"无法保存 " + PathName(path) + (err.empty() ? L"" : L": " + err), false);
    return done(L"已保存图片: " + path + L"（" + SizeText(bmp.Get()) + note + L"）", true);
  }
  std::string dib;
  if (!MakeDib(bmp.Get(), dib, err)) return done(err, false);
  if (TestMode()) {
    const BITMAPINFOHEADER* bi = (const BITMAPINFOHEADER*)dib.data();
    auto be32 = [&](size_t at) {
      return png.size() >= at + 4 ? ((uint32_t)(uint8_t)png[at] << 24 | (uint32_t)(uint8_t)png[at + 1] << 16 |
                                     (uint32_t)(uint8_t)png[at + 2] << 8 | (uint8_t)png[at + 3])
                                  : 0u;
    };
    bool sig = png.size() > 8 && memcmp(png.data(), "\x89PNG\r\n\x1a\n", 8) == 0;
    // the pixel at the centre of the DIB (B G R): shows the colours are there
    size_t row = ((size_t)bi->biWidth * 3 + 3) & ~(size_t)3;
    const uint8_t* px = (const uint8_t*)dib.data() + sizeof(BITMAPINFOHEADER);
    size_t cy = bi->biHeight / 2, cx = bi->biWidth / 2;
    int nonBg = 0;
    for (LONG y = 0; y < bi->biHeight; y += 3)
      for (LONG x = 0; x < bi->biWidth; x += 3) {
        const uint8_t* q = px + y * row + x * 3;
        nonBg += !(q[0] == px[0] && q[1] == px[1] && q[2] == px[2]);
      }
    (void)cy, (void)cx;
    Tc().desc = Format(L"CF_DIB %ldx%ld %dbpp %llu bytes; PNG %ux%u %llu bytes signature %s; scale %.2f; corner #%02X%02X%02X; non-background samples %d",
                       bi->biWidth, bi->biHeight, (int)bi->biBitCount, (unsigned long long)dib.size(), be32(16), be32(20),
                       (unsigned long long)png.size(), sig ? L"ok" : L"BAD", used, px[2], px[1], px[0], nonBg);
  } else if (!PutClipboard(owner, dib, png, err))
    return done(err, false);
  return done(L"已复制图片（" + SizeText(bmp.Get()) + note + L"），可粘贴到文档、幻灯片或聊天中", true);
}

bool ImagePng(const std::string& utf8, float scale, std::string& png, float& w, float& h, std::wstring* err) {
  wstring e;
  auto d = Build(utf8, kExportFontSize, gfx::DW(), &e);
  ComPtr<IWICBitmap> bmp;
  float used = 0;
  if (!d || !Render(*d, scale, false, bmp, used, &e) || !EncodePng(bmp.Get(), used, png, e)) {
    if (err) *err = e.empty() ? L"Mermaid: 无法绘制" : e;
    return false;
  }
  w = d->w + 2 * kPad, h = d->h + 2 * kPad;
  return true;
}

bool ImageSvg(const std::string& utf8, std::string& svg, float& w, float& h, std::wstring* err) {
  wstring e;
  auto d = Build(utf8, kExportFontSize, gfx::DW(), &e);
  if (!d) {
    if (err) *err = e.empty() ? L"Mermaid: 无法绘制" : e;
    return false;
  }
  svg = Svg(*d, false);
  w = d->w + 2 * kPad, h = d->h + 2 * kPad;
  return true;
}

// ================================================================ remote ops (tests)
void SetTestClipboard(bool on) {
  Tc().on = on;
  Tc().desc.clear();
}
std::wstring TestClipboard() { return Tc().desc; }

std::wstring ExportRemote(const std::wstring& cmd, const std::wstring& rest) {
  if (cmd == L"testclip") {  // testclip 1|0: image / source copies go to a test record (read with `clip`)
    Tc().on = rest != L"0";
    Tc().desc.clear();
    return L"ok";
  }
  if (cmd == L"clip") return Tc().desc.empty() ? L"(empty)" : Tc().desc;
  // export <source .mmd|.md> <out.png|.svg> [scale] [dark] | copyimage <source> [scale] [dark]
  std::vector<wstring> a;
  for (auto& p : Split(rest, L'|')) a.push_back(TrimW(p));  // (paths may hold spaces: "src | out | 2 | dark")
  if (a.size() == 1) {
    a.clear();
    for (auto& p : Split(rest, L' '))
      if (!TrimW(p).empty()) a.push_back(TrimW(p));
  }
  bool dark = false;
  if (!a.empty() && a.back() == L"dark") dark = true, a.pop_back();
  float scale = kExportScale;
  size_t need = cmd == L"export" ? 2 : 1;
  if (a.size() > need) scale = (float)_wtof(a.back().c_str()), a.pop_back();
  if (a.size() != need) return L"error: mermaid export <src> <out.png|.svg> [scale] [dark] | copyimage <src> [scale] [dark]";
  std::string src;
  wstring err;
  if (!SourceText(a[0], src, err)) return err;
  bool ok = false;
  wstring msg;
  if (cmd == L"copyimage") {
    if (!TestMode()) return L"error: mermaid testclip 1 first";
    msg = Export(ExCopyImage, Widen(src), L"", L"", g_mainHwnd, L"", scale, &ok, dark);
  } else {
    int act = PathExt(a[1]) == L"svg" ? ExSaveSvg : ExSavePng;
    msg = Export(act, Widen(src), L"", L"", g_mainHwnd, a[1], scale, &ok, dark);
  }
  return (ok ? L"ok " : L"error ") + msg;
}
}  // namespace mermaid
