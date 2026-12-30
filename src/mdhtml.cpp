// Markdown -> HTML for the clipboard (复制为富文本) and for files (导出为 HTML), see mdhtml.h.
#include "mdhtml.h"

#include <md4c.h>
#include <wincodec.h>

#include <cmath>

#include "gfx.h"
#include "htmlmd.h"
#include "mermaid.h"
#include "texmath.h"
#include "textio.h"
#include "workbench.h"

namespace mdhtml {
namespace {
// ---------------------------------------------------------------- limits
constexpr uint64_t kImageCapClip = 8ull << 20;     // a local image larger than this is linked, not embedded
constexpr uint64_t kImageCapPage = 16ull << 20;
constexpr uint64_t kEmbedTotal = 48ull << 20;      // all embedded images of one copy / page
constexpr float kMathScale = 2;                    // pixels per CSS px of formula images (sharp on high-DPI, print)

// ---------------------------------------------------------------- styles
// Inline styles for the clipboard: Word, Outlook and web editors drop classes and <style>, and Word falls back to
// Times New Roman where no font is given, so every block names its font.
#define FONT "font-family:'Segoe UI','Microsoft YaHei','PingFang SC',Arial,sans-serif;"
#define MONO "font-family:Consolas,'Cascadia Mono','Courier New',monospace;"
const char* const kWrap = FONT "font-size:14px;line-height:1.6;color:#1f2328;";
const char* const kP = FONT "margin:0 0 10px;font-size:14px;line-height:1.6;color:#1f2328;";
const char* const kH[7] = {
    "",
    FONT "margin:20px 0 10px;font-size:24px;font-weight:600;line-height:1.3;color:#1f2328;padding-bottom:4px;border-bottom:1px solid #d1d9e0;",
    FONT "margin:18px 0 10px;font-size:20px;font-weight:600;line-height:1.3;color:#1f2328;padding-bottom:3px;border-bottom:1px solid #d1d9e0;",
    FONT "margin:16px 0 8px;font-size:17px;font-weight:600;line-height:1.3;color:#1f2328;",
    FONT "margin:14px 0 8px;font-size:15px;font-weight:600;line-height:1.3;color:#1f2328;",
    FONT "margin:12px 0 6px;font-size:14px;font-weight:600;line-height:1.3;color:#1f2328;",
    FONT "margin:12px 0 6px;font-size:13px;font-weight:600;line-height:1.3;color:#59636e;"};
const char* const kList = FONT "margin:0 0 10px;padding-left:28px;font-size:14px;line-height:1.6;color:#1f2328;";
const char* const kLi = FONT "margin:2px 0;font-size:14px;line-height:1.6;";
const char* const kQuote = FONT "margin:0 0 10px;padding:0 12px;border-left:4px solid #d1d9e0;color:#59636e;";
const char* const kPre = MONO "margin:0 0 10px;padding:10px 12px;background:#f6f8fa;border:1px solid #e1e4e8;border-radius:6px;"
                              "font-size:13px;line-height:1.45;color:#1f2328;white-space:pre-wrap;word-wrap:break-word;";
const char* const kCodeIn = MONO "font-size:90%;background:#eff1f3;padding:1px 4px;border-radius:4px;";
const char* const kTable = FONT "border-collapse:collapse;margin:0 0 10px;font-size:14px;color:#1f2328;";
const char* const kTh = "border:1px solid #d1d9e0;padding:6px 12px;background:#f6f8fa;font-weight:600;";
const char* const kTd = "border:1px solid #d1d9e0;padding:6px 12px;";
const char* const kHr = "border:none;border-top:1px solid #d1d9e0;margin:16px 0;";
const char* const kA = "color:#0969da;text-decoration:underline;";
const char* const kMathBlock = "text-align:center;margin:0 0 10px;";

// The exported page's style sheet (GitHub-like, light; print rules)
const char* const kCss = R"CSS(
*{box-sizing:border-box}
html{-webkit-text-size-adjust:100%}
body{margin:0;background:#fff;color:#1f2328;font:16px/1.6 -apple-system,BlinkMacSystemFont,"Segoe UI","Microsoft YaHei","PingFang SC","Noto Sans CJK SC",Arial,sans-serif;word-wrap:break-word}
.markdown-body{max-width:900px;margin:0 auto;padding:32px 28px 64px}
h1,h2,h3,h4,h5,h6{margin:24px 0 12px;font-weight:600;line-height:1.25}
h1{font-size:2em;padding-bottom:.3em;border-bottom:1px solid #d1d9e0}
h2{font-size:1.5em;padding-bottom:.3em;border-bottom:1px solid #d1d9e0}
h3{font-size:1.25em}h4{font-size:1em}h5{font-size:.875em}h6{font-size:.85em;color:#59636e}
.markdown-body>:first-child{margin-top:0}
p,ul,ol,blockquote,pre,table,hr,.math-display,.mermaid{margin:0 0 16px}
ul,ol{padding-left:2em}li+li{margin-top:.25em}li>p{margin:0 0 8px}ul ul,ul ol,ol ol,ol ul{margin:4px 0 0}
li.task{list-style:none}li.task>input{margin:0 .4em .2em -1.5em;vertical-align:middle}
a{color:#0969da;text-decoration:none}a:hover{text-decoration:underline}
code{font-family:ui-monospace,Consolas,"Cascadia Mono","Courier New",monospace;font-size:85%;background:#eff1f3;padding:.2em .4em;border-radius:6px}
pre{background:#f6f8fa;padding:14px 16px;border-radius:6px;overflow:auto;line-height:1.45;font-size:85%}
pre code{background:none;padding:0;font-size:100%;border-radius:0}
blockquote{padding:0 1em;color:#59636e;border-left:.25em solid #d1d9e0}
blockquote>:last-child{margin-bottom:0}
table{border-collapse:collapse;display:block;width:max-content;max-width:100%;overflow:auto}
th,td{border:1px solid #d1d9e0;padding:6px 13px}th{background:#f6f8fa;font-weight:600}tr:nth-child(2n) td{background:#f6f8fa}
hr{height:.25em;padding:0;border:0;background:#d1d9e0;margin:24px 0}
img{max-width:100%}
.math-display{text-align:center;overflow-x:auto}
.mermaid{text-align:center;overflow-x:auto}.mermaid svg{max-width:100%;height:auto}
@media print{body{font-size:11pt}.markdown-body{max-width:none;padding:0}pre{white-space:pre-wrap;word-wrap:break-word;overflow:visible}
table{display:table;width:auto}a{color:inherit;text-decoration:underline}
pre,table,img,svg,blockquote,.math-display,.mermaid{page-break-inside:avoid}h1,h2,h3,h4,h5,h6{page-break-after:avoid}}
)CSS";

// ---------------------------------------------------------------- helpers
void Esc(string& o, std::string_view s, bool attr = false) {
  for (char c : s) {
    switch (c) {
      case '&': o += "&amp;"; break;
      case '<': o += "&lt;"; break;
      case '>': o += "&gt;"; break;
      case '"':
        if (attr) {
          o += "&quot;";
          break;
        }
        [[fallthrough]];
      default: o += c;
    }
  }
}
string Esc(std::string_view s, bool attr = false) {
  string o;
  Esc(o, s, attr);
  return o;
}

string Base64(std::string_view s) {
  static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  string o;
  o.reserve((s.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < s.size(); i += 3) {
    uint32_t v = (uint8_t)s[i] << 16 | (uint8_t)s[i + 1] << 8 | (uint8_t)s[i + 2];
    o += t[v >> 18], o += t[(v >> 12) & 63], o += t[(v >> 6) & 63], o += t[v & 63];
  }
  if (i + 1 == s.size()) {
    uint32_t v = (uint8_t)s[i] << 16;
    o += t[v >> 18], o += t[(v >> 12) & 63], o += "==";
  } else if (i + 2 == s.size()) {
    uint32_t v = (uint8_t)s[i] << 16 | (uint8_t)s[i + 1] << 8;
    o += t[v >> 18], o += t[(v >> 12) & 63], o += t[(v >> 6) & 63], o += '=';
  }
  return o;
}

// file:///C:/a%20b/c.png (UTF-8 percent-encoded where a URL needs it)
string FileUrl(const wstring& path) {
  string u = Narrow(path), o = "file:///";
  if (u.rfind("\\\\", 0) == 0) o = "file:", u = "//" + u.substr(2);  // \\server\share -> file://server/share
  static const char* hex = "0123456789ABCDEF";
  for (unsigned char c : u) {
    if (c == '\\') o += '/';
    else if (c <= 0x20 || c >= 0x7F || c == '%' || c == '#' || c == '?' || c == '&' || c == '"' || c == '<' || c == '>')
      o += '%', o += hex[c >> 4], o += hex[c & 15];
    else o += (char)c;
  }
  return o;
}

const char* Mime(const wstring& path, const string& b) {
  auto sig = [&](const char* s, size_t n, size_t at = 0) { return b.size() >= at + n && memcmp(b.data() + at, s, n) == 0; };
  if (sig("\x89PNG", 4)) return "image/png";
  if (sig("\xFF\xD8\xFF", 3)) return "image/jpeg";
  if (sig("GIF8", 4)) return "image/gif";
  if (sig("BM", 2)) return "image/bmp";
  if (sig("RIFF", 4) && sig("WEBP", 4, 8)) return "image/webp";
  if (sig("\0\0\1\0", 4)) return "image/x-icon";
  wstring e = PathExt(path);
  if (e == L"svg") return "image/svg+xml";
  return nullptr;
}

// A link that runs script when followed (javascript:, vbscript:, data:text/html…): left without its target
bool ScriptUrl(std::string_view s) {
  string k;  // the scheme as a browser reads it: leading spaces / control characters and tabs / line breaks ignored
  bool colon = false;
  for (char c : s) {
    if ((unsigned char)c <= 0x20 && k.empty()) continue;
    if (c == '\t' || c == '\n' || c == '\r') continue;
    if (c == ':') {
      colon = true;
      break;
    }
    k += (char)tolower((unsigned char)c);
    if (k.size() > 16) return false;
  }
  if (!colon) return false;
  return k == "javascript" || k == "vbscript" || (k == "data" && s.find("image/") == string::npos);
}

bool IsRemote(std::string_view s) {
  auto starts = [&](const char* p) { return s.size() >= strlen(p) && _strnicmp(s.data(), p, strlen(p)) == 0; };
  return starts("http://") || starts("https://") || starts("//") || starts("data:") || starts("mailto:") || starts("ftp://");
}

// The text of an md4c attribute: entities kept as written (they are HTML already), the rest escaped for an attribute
string AttrHtml(const MD_ATTRIBUTE& a) {
  string o;
  if (!a.text) return o;
  for (int i = 0; a.substr_offsets[i] < a.size; i++) {
    std::string_view part(a.text + a.substr_offsets[i], a.substr_offsets[i + 1] - a.substr_offsets[i]);
    if (a.substr_types[i] == MD_TEXT_ENTITY) o += part;
    else if (a.substr_types[i] == MD_TEXT_NULLCHAR) o += "\xEF\xBF\xBD";
    else Esc(o, part, true);
  }
  return o;
}
// ... and as plain text (entities decoded)
string AttrText(const MD_ATTRIBUTE& a) {
  string o;
  if (!a.text) return o;
  for (int i = 0; a.substr_offsets[i] < a.size; i++) {
    std::string_view part(a.text + a.substr_offsets[i], a.substr_offsets[i + 1] - a.substr_offsets[i]);
    if (a.substr_types[i] == MD_TEXT_ENTITY) o += htmlmd::DecodeEntities(part);
    else if (a.substr_types[i] == MD_TEXT_NULLCHAR) o += "\xEF\xBF\xBD";
    else o += part;
  }
  return o;
}

// <script> elements (and, for the clipboard, <style>) out of raw HTML
string StripScripts(const string& h, bool styles) {
  string o;
  string low = h;
  for (char& c : low) c = (char)tolower((unsigned char)c);
  size_t i = 0;
  while (i < h.size()) {
    size_t a = low.find("<script", i), b = styles ? low.find("<style", i) : string::npos;
    size_t s = std::min(a, b);
    if (s == string::npos) break;
    const char* close = s == a ? "</script" : "</style";
    o.append(h, i, s - i);
    size_t e = low.find(close, s);
    if (e == string::npos) return o;
    e = low.find('>', e);
    i = e == string::npos ? h.size() : e + 1;
  }
  o.append(h, i, string::npos);
  return o;
}
// The text of raw HTML (tags dropped, entities decoded), for the plain text
string HtmlText(const string& h) {
  string o;
  bool tag = false;
  for (char c : h) {
    if (c == '<') tag = true;
    else if (c == '>') tag = false;
    else if (!tag) o += c;
  }
  return htmlmd::DecodeEntities(o);
}

// ---------------------------------------------------------------- images
ComPtr<IWICImagingFactory> Wic() {
  ComPtr<IWICImagingFactory> w;
  CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&w));
  return w;
}

// PNG of a bitmap: opaque (24-bit) or with alpha; dpi says how large it is meant to be
bool EncodePng(IWICImagingFactory* wic, IWICBitmap* bmp, bool opaque, double dpi, string& png) {
  ComPtr<IStream> stm;
  ComPtr<IWICBitmapEncoder> enc;
  ComPtr<IWICBitmapFrameEncode> frame;
  ComPtr<IWICFormatConverter> conv;
  HRESULT hr = CreateStreamOnHGlobal(nullptr, TRUE, &stm);
  if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
  if (SUCCEEDED(hr)) hr = enc->Initialize(stm.Get(), WICBitmapEncoderNoCache);
  if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, nullptr);
  if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
  UINT w = 0, h = 0;
  if (SUCCEEDED(hr)) hr = bmp->GetSize(&w, &h);
  if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
  if (SUCCEEDED(hr)) hr = frame->SetResolution(dpi, dpi);
  WICPixelFormatGUID fmt = opaque ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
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
  if (FAILED(hr)) return false;
  const char* p = (const char*)GlobalLock(g);
  if (!p) return false;
  png.assign(p, (size_t)st.cbSize.QuadPart);
  GlobalUnlock(g);
  return true;
}

// ---------------------------------------------------------------- pieces put in after the md4c pass
// Formulas, diagrams and embedded images are not made while md4c reads the document: the pass leaves a slot for each
// (Work), the UI thread then draws the formulas and diagrams a few at a time (DirectWrite / Direct2D / texmath), and the
// PNG encoding, the base64 and the image files are done off it (Finish), so a long document does not stop the window.
struct MathItem {
  wstring tex;
  bool display = false;
  std::vector<uint8_t> px;  // drawn: premultiplied BGRA, pw x ph (freed once encoded)
  UINT pw = 0, ph = 0;
  float w = 0, h = 0, depth = 0;  // CSS px; depth: below the baseline
  bool drawn = false;
  string b64;  // the PNG ("" when it could not be drawn: the TeX goes in as code)
};
struct DiagramItem {
  string code, info;
  string html;  // the finished piece (the image, or the source as code)
  bool ok = false;
};
struct ImageItem {
  wstring path;
  string fallback;  // the src when it is not embedded
  uint64_t size = 0;
};
struct Slot {
  size_t pos;    // in the HTML
  uint8_t kind;  // 0 a formula, 1 a diagram, 2 an image's src
  int index;
  bool display = false, block = false;  // formulas
  size_t textPos = 0, textLen = 0;      // diagrams: their stand-in in the plain text (replaced by the source if not drawn)
};
struct Work {
  Options o;
  Output r;
  std::vector<Slot> slots;  // in HTML order
  std::vector<MathItem> maths;  // each distinct formula once
  std::unordered_map<wstring, int> mathIndex;
  std::vector<DiagramItem> diagrams;
  std::vector<ImageItem> images;
  size_t mathsDrawn = 0, diagramsDrawn = 0;
};

// Draws formulas offscreen as the preview draws them (texmath), dark text on white (opaque) or on nothing. One
// target is kept for all that fit it (making a render target per formula cost most of the time). UI thread.
class MathPainter {
 public:
  bool Draw(MathItem& m, float fontPx, bool opaque) {
    std::shared_ptr<const texmath::Formula> f = texmath::Get(m.tex, texmath::MathSize(fontPx, 0.5f), m.display);
    texmath::Metrics mt = texmath::Measure(*f);
    const float pad = 1.5f, tagGap = mt.tagW > 0 ? 24.f : 0.f;
    float W = mt.w + mt.tagW + tagGap + 2 * pad, H = mt.ascent + mt.descent + 2 * pad;
    if (!(W > 2 * pad && H > 2 * pad) || !std::isfinite(W) || !std::isfinite(H) || W > 6000 || H > 4000) return false;
    UINT pw = (UINT)std::ceil(W * kMathScale), ph = (UINT)std::ceil(H * kMathScale);
    bool shared = pw <= kW && ph <= kH;
    ComPtr<IWICBitmap> own;
    ComPtr<ID2D1RenderTarget> ownRt;
    if (shared && !rt_ && !Make(kW, kH, bmp_, rt_)) return false;
    if (!shared && !Make(pw, ph, own, ownRt)) return false;
    IWICBitmap* bmp = shared ? bmp_.Get() : own.Get();
    ID2D1RenderTarget* rt = shared ? rt_.Get() : ownRt.Get();
    rt->BeginDraw();
    rt->PushAxisAlignedClip(D2D1::RectF(0, 0, pw / kMathScale, ph / kMathScale), D2D1_ANTIALIAS_MODE_ALIASED);
    rt->Clear(opaque ? D2D1::ColorF(1, 1, 1, 1) : D2D1::ColorF(0, 0, 0, 0));
    {
      Canvas c(rt);
      texmath::Draw(*f, c, pad, pad + mt.ascent, 1, Hex(0x1F2328), Hex(0xCF222E), mt.tagW > 0 ? W - pad : 0);
    }
    rt->PopAxisAlignedClip();
    if (FAILED(rt->EndDraw())) {
      if (shared) rt_.Reset(), bmp_.Reset();  // (made again for the next)
      return false;
    }
    WICRect rc{0, 0, (INT)pw, (INT)ph};
    ComPtr<IWICBitmapLock> lock;
    UINT stride = 0, size = 0;
    BYTE* data = nullptr;
    if (FAILED(bmp->Lock(&rc, WICBitmapLockRead, &lock)) || FAILED(lock->GetStride(&stride)) ||
        FAILED(lock->GetDataPointer(&size, &data)) || !data || stride < pw * 4 || size < (size_t)stride * (ph - 1) + pw * 4)
      return false;
    m.px.resize((size_t)pw * ph * 4);
    for (UINT y = 0; y < ph; y++) memcpy(m.px.data() + (size_t)y * pw * 4, data + (size_t)y * stride, (size_t)pw * 4);
    m.pw = pw, m.ph = ph, m.w = W, m.h = H, m.depth = mt.descent + pad;
    m.drawn = true;
    return true;
  }

 private:
  static constexpr UINT kW = 2048, kH = 1024;  // pixels (1024 x 512 CSS px)
  ComPtr<IWICImagingFactory> wic_;
  ComPtr<IWICBitmap> bmp_;
  ComPtr<ID2D1RenderTarget> rt_;
  bool Make(UINT pw, UINT ph, ComPtr<IWICBitmap>& bmp, ComPtr<ID2D1RenderTarget>& rt) {
    if (!wic_) wic_ = Wic();
    if (!wic_ || FAILED(wic_->CreateBitmap(pw, ph, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return false;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                              96.f * kMathScale, 96.f * kMathScale);
    if (FAILED(gfx::D2D()->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return false;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return true;
  }
};

string Int(float v) { return std::to_string((long)std::lround(std::max(1.f, v))); }
string Num(float v) {
  char b[32];
  snprintf(b, sizeof b, "%.1f", v);
  string s = b;
  if (s.size() > 2 && s.substr(s.size() - 2) == ".0") s.resize(s.size() - 2);
  return s;
}

// a start tag (with its inline style on the clipboard)
void Tag(string& out, bool clipboard, const char* name, const char* style, const string& attrs = "") {
  out += '<';
  out += name;
  out += attrs;
  if (clipboard && style && *style) out += " style=\"" + string(style) + "\"";
  out += '>';
}

// A fenced block's code, in the editor's colours (UI thread: CodeColors)
void CodeHtml(string& out, bool clipboard, const string& code, const string& info) {
  std::string_view lang(info);
  lang = lang.substr(0, lang.find_first_of(" \t{"));
  string cls = lang.empty() ? "" : " class=\"language-" + Esc(string(lang), true) + "\"";
  Tag(out, clipboard, "pre", kPre);
  out += "<code" + cls + ">";
  wstring w = Widen(code);
  std::vector<SynSpan> spans = lang.empty() ? std::vector<SynSpan>{} : CodeColors(Widen(info), w);
  uint32_t at = 0;
  auto plain = [&](uint32_t a, uint32_t b) {
    if (b > a) Esc(out, Narrow(std::wstring_view(w).substr(a, b - a)));
  };
  for (auto& s : spans) {
    if (s.a < at || s.b > w.size()) continue;
    plain(at, s.a);
    char st[96];
    snprintf(st, sizeof st, "color:#%06X;%s%s", s.rgb, s.bold ? "font-weight:bold;" : "", s.italic ? "font-style:italic;" : "");
    out += "<span style=\"" + string(st) + "\">";
    plain(s.a, s.b);
    out += "</span>";
    at = s.b;
  }
  plain(at, (uint32_t)w.size());
  out += "</code></pre>\n";
}

// A diagram as an image (the clipboard: PNG; a page: inline SVG), else its source as code. UI thread.
void DrawDiagram(Work& w, DiagramItem& d) {
  wstring err;
  float dw = 0, dh = 0;
  string data = " data-mermaid=\"" + Esc(d.code, true) + "\"";
  if (w.o.clipboard) {
    string png;
    if (mermaid::ImagePng(d.code, mermaid::kExportScale, png, dw, dh, &err)) {
      d.html = "<div style=\"margin:0 0 10px\"" + data + "><img src=\"data:image/png;base64," + Base64(png) + "\" width=\"" +
               Int(dw) + "\" height=\"" + Int(dh) + "\" alt=\"Mermaid 图\" style=\"width:" + Num(dw) +
               "px;max-width:100%;height:auto;border:0\"></div>\n";
      d.ok = true;
      return;
    }
  } else {
    string svg;
    if (mermaid::ImageSvg(d.code, svg, dw, dh, &err)) {
      if (svg.rfind("<?xml", 0) == 0) svg.erase(0, svg.find('\n') + 1);
      d.html = "<div class=\"mermaid\"" + data + ">" + svg + "</div>\n";
      d.ok = true;
      return;
    }
  }
  w.r.diagramErrors++;  // (cannot be drawn: its source as code)
  d.html.clear();
  CodeHtml(d.html, w.o.clipboard, d.code, d.info);
}

// ---------------------------------------------------------------- the md4c renderer
struct ListState {
  bool tight = false, ordered = false;
  unsigned next = 1;
};

struct Renderer {
  Work& w;
  const Options& o;
  Output& r;
  string& out;
  wstring root;
  std::vector<ListState> lists;
  std::vector<int> containers;  // open blocks (MD_BLOCKTYPE): what a paragraph is directly in
  // table
  std::vector<int> align;
  int cell = 0;
  bool head = false;
  // code block
  bool inCode = false;
  string code, info;
  // HTML block
  bool inHtml = false;
  string html;
  // image (its alt text being read)
  int imgDepth = 0;
  string imgSrc, imgTitle, imgAlt;
  // formula span
  int mathSpan = 0;
  string mathSrc;
  // heading: its start tag is put in when its text (the anchor) is known
  size_t headAt = 0;
  int headLevel = 0;
  wstring headText, headTitle;  // the heading's text (its anchor: formulas and images left out, as the preview) / title
  bool inHead = false;
  std::map<wstring, int> slugs;

  explicit Renderer(Work& work) : w(work), o(work.o), r(work.r), out(work.r.html) { root = o.root; }

  void Tag(const char* name, const char* style, const string& attrs = "") { mdhtml::Tag(out, o.clipboard, name, style, attrs); }
  // plain text: ends with n line breaks (none at the start)
  void Nl(int n) {
    if (r.text.empty()) return;
    int have = 0;
    for (size_t i = r.text.size(); i > 0 && r.text[i - 1] == L'\n' && have < n; i--) have++;
    for (; have < n; have++) r.text += L'\n';
  }
  bool InTightItem() const {
    return containers.size() >= 2 && containers.back() == MD_BLOCK_LI && !lists.empty() && lists.back().tight;
  }
  void Text(std::string_view s) {
    wstring w = Widen(s);
    if (inHead) headText += w, headTitle += w;
    r.text += w;
  }

  // ---- images
  // The src of an image; a local file small enough to embed: "" and *item (its data URI is made by Finish)
  string ImageSrc(const string& src, string& extra, int& item) {
    item = -1;
    if (src.empty() || IsRemote(src)) return Esc(src, true);
    wstring path = LocalTarget(Widen(htmlmd::DecodeEntities(src)), o.dir, root);
    if (path.empty() || !IsFile(path)) return Esc(src, true);
    extra += " data-md-src=\"" + Esc(src, true) + "\"";  // (what the Markdown said: 粘贴为 Markdown restores it)
    // not embedded (too large, or not an image): the clipboard links the file (Word and Outlook load it; a browser
    // does not), a page keeps the link as written when it is saved next to the document, else the file's URL
    string fallback = o.clipboard || o.dir.empty() || o.absoluteLinks ? FileUrl(path) : Esc(src, true);
    uint64_t size = FileSize(path);
    if (size > (o.clipboard ? kImageCapClip : kImageCapPage)) {
      r.linked++;
      return fallback;
    }
    item = (int)w.images.size();
    w.images.push_back({path, fallback, size});
    return "";
  }

  // ---- formulas: drawn later (DrawSome), each distinct one once
  void Math(const wstring& tex, bool display, bool block) {
    r.maths++;
    if (Trim(tex).empty()) return;
    auto [it, fresh] = w.mathIndex.try_emplace((display ? L"D" : L"I") + tex, (int)w.maths.size());
    if (fresh) {
      w.maths.emplace_back();
      w.maths.back().tex = tex;
      w.maths.back().display = display;
    }
    Slot s{out.size(), 0, it->second};
    s.display = display, s.block = block;
    w.slots.push_back(s);
    wstring t = display ? L"$$" + tex + L"$$" : L"$" + tex + L"$";
    if (inHead) headTitle += t;
    r.text += t;
  }

  // ---- code blocks
  void CodeBlock() {
    while (!code.empty() && code.back() == '\n') code.pop_back();
    std::string_view lang(info);
    lang = lang.substr(0, lang.find_first_of(" \t{"));
    if (lang == "glance-math") {  // the math pre-pass's display block (the TeX on the delimiters' lines hex-coded)
      std::vector<std::string_view> parts;
      std::string_view in(info);
      for (size_t a = 0; a < in.size();) {
        size_t e = in.find(' ', a);
        if (e == string::npos) e = in.size();
        if (e > a) parts.push_back(in.substr(a, e - a));
        a = e + 1;
      }
      auto unhex = [](std::string_view h) {
        string s;
        if (h == "-") return s;
        auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0; };
        for (size_t i = 0; i + 1 < h.size(); i += 2) s += (char)(v(h[i]) * 16 + v(h[i + 1]));
        return s;
      };
      string head = parts.size() > 1 ? unhex(parts[1]) : "", tail = parts.size() > 2 ? unhex(parts[2]) : "", src = code;
      if (!head.empty()) src = head + (src.empty() ? "" : "\n" + src);
      if (!tail.empty()) src = (src.empty() ? "" : src + "\n") + tail;
      Math(Widen(src), true, true);
      Nl(2);
      return;
    }
    if (lang == "math") {
      Math(Widen(code), true, true);
      Nl(2);
      return;
    }
    if (mermaid::IsMermaidInfo(info)) {  // (drawn later: DrawDiagram)
      r.diagrams++;
      Slot s{out.size(), 1, (int)w.diagrams.size()};
      s.textPos = r.text.size();
      r.text += L"[Mermaid 图]";
      s.textLen = r.text.size() - s.textPos;
      w.slots.push_back(s);
      w.diagrams.push_back({code, info});
      Nl(2);
      return;
    }
    CodeHtml(out, o.clipboard, code, info);
    r.text += Widen(code);
    Nl(2);
  }
};

int EnterBlock(MD_BLOCKTYPE t, void* detail, void* u) {
  auto* R = (Renderer*)u;
  string& out = R->out;
  switch (t) {
    case MD_BLOCK_DOC: break;
    case MD_BLOCK_QUOTE: R->Tag("blockquote", kQuote); out += '\n'; break;
    case MD_BLOCK_UL: {
      auto* d = (MD_BLOCK_UL_DETAIL*)detail;
      R->lists.push_back({d->is_tight != 0, false, 1});
      R->Tag("ul", kList);
      out += '\n';
      R->Nl(R->lists.size() > 1 ? 1 : 2);
      break;
    }
    case MD_BLOCK_OL: {
      auto* d = (MD_BLOCK_OL_DETAIL*)detail;
      R->lists.push_back({d->is_tight != 0, true, d->start});
      R->Tag("ol", kList, d->start != 1 ? " start=\"" + std::to_string(d->start) + "\"" : "");
      out += '\n';
      R->Nl(R->lists.size() > 1 ? 1 : 2);
      break;
    }
    case MD_BLOCK_LI: {
      auto* d = (MD_BLOCK_LI_DETAIL*)detail;
      R->Nl(1);
      ListState* l = R->lists.empty() ? nullptr : &R->lists.back();
      R->r.text += wstring((R->lists.size() > 1 ? R->lists.size() - 1 : 0) * 4, L' ');
      if (d->is_task) {
        bool on = d->task_mark == 'x' || d->task_mark == 'X';
        if (R->o.clipboard) {
          R->Tag("li", (string(kLi) + "list-style-type:none;").c_str());
          out += on ? "\xE2\x98\x91 " : "\xE2\x98\x90 ";  // ☑ / ☐
        } else out += string("<li class=\"task\"><input type=\"checkbox\" disabled") + (on ? " checked" : "") + "> ";
        R->r.text += on ? L"\x2611 " : L"\x2610 ";
        if (l && l->ordered) l->next++;
      } else {
        R->Tag("li", kLi);
        R->r.text += l && l->ordered ? std::to_wstring(l->next++) + L". " : L"\x2022 ";
      }
      break;
    }
    case MD_BLOCK_HR:
      R->Tag("hr", kHr);
      out += '\n';
      R->Nl(1);
      R->r.text += L"────────";
      R->Nl(2);
      break;
    case MD_BLOCK_H: {
      R->headLevel = std::clamp((int)((MD_BLOCK_H_DETAIL*)detail)->level, 1, 6);
      R->headAt = out.size();
      R->headText.clear();
      R->headTitle.clear();
      R->inHead = true;
      R->Nl(2);
      break;
    }
    case MD_BLOCK_CODE: {
      auto* d = (MD_BLOCK_CODE_DETAIL*)detail;
      R->inCode = true;
      R->code.clear();
      R->info = d && d->fence_char && d->info.text ? AttrText(d->info) : "";
      R->Nl(2);
      break;
    }
    case MD_BLOCK_HTML:
      R->inHtml = true;
      R->html.clear();
      break;
    case MD_BLOCK_P:
      if (!R->InTightItem()) {
        R->Tag("p", kP);
        R->Nl(2);
      }
      break;
    case MD_BLOCK_TABLE:
      R->align.assign(((MD_BLOCK_TABLE_DETAIL*)detail)->col_count, 0);
      R->Tag("table", kTable);
      out += '\n';
      R->Nl(2);
      break;
    case MD_BLOCK_THEAD: out += "<thead>\n"; R->head = true; break;
    case MD_BLOCK_TBODY: out += "<tbody>\n"; R->head = false; break;
    case MD_BLOCK_TR: out += "<tr>"; R->cell = 0; break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD: {
      auto* d = (MD_BLOCK_TD_DETAIL*)detail;
      const char* al = d->align == MD_ALIGN_CENTER ? "center" : d->align == MD_ALIGN_RIGHT ? "right" : d->align == MD_ALIGN_LEFT ? "left" : nullptr;
      string style = string(t == MD_BLOCK_TH ? kTh : kTd) + (al ? "text-align:" + string(al) + ";" : "");
      if (R->o.clipboard) out += string(t == MD_BLOCK_TH ? "<th" : "<td") + " style=\"" + style + "\">";
      else out += string(t == MD_BLOCK_TH ? "<th" : "<td") + (al ? " style=\"text-align:" + string(al) + "\"" : "") + ">";
      if (R->cell++) R->r.text += L'\t';
      break;
    }
    default: break;
  }
  R->containers.push_back(t);
  return 0;
}

int LeaveBlock(MD_BLOCKTYPE t, void*, void* u) {
  auto* R = (Renderer*)u;
  string& out = R->out;
  if (!R->containers.empty()) R->containers.pop_back();
  switch (t) {
    case MD_BLOCK_QUOTE: out += "</blockquote>\n"; R->Nl(2); break;
    case MD_BLOCK_UL:
    case MD_BLOCK_OL:
      out += t == MD_BLOCK_UL ? "</ul>\n" : "</ol>\n";
      if (!R->lists.empty()) R->lists.pop_back();
      R->Nl(R->lists.empty() ? 2 : 1);
      break;
    case MD_BLOCK_LI: out += "</li>\n"; R->Nl(1); break;
    case MD_BLOCK_H: {
      R->inHead = false;
      wstring s = Slug(R->headText);
      int n = R->slugs[s]++;
      if (n) s += L"-" + std::to_wstring(n);
      if (R->r.title.empty()) R->r.title = Trim(R->headTitle);
      string tag = "<h" + std::to_string(R->headLevel);
      if (!s.empty() && !R->o.clipboard) tag += " id=\"" + Esc(Narrow(s), true) + "\"";
      if (R->o.clipboard) tag += " style=\"" + string(kH[R->headLevel]) + "\"";
      tag += ">";
      out.insert(R->headAt, tag);
      for (auto it = R->w.slots.rbegin(); it != R->w.slots.rend() && it->pos >= R->headAt; ++it) it->pos += tag.size();
      out += "</h" + std::to_string(R->headLevel) + ">\n";
      R->Nl(2);
      break;
    }
    case MD_BLOCK_CODE:
      R->inCode = false;
      R->CodeBlock();
      break;
    case MD_BLOCK_HTML: {
      R->inHtml = false;
      string h = StripScripts(R->html, R->o.clipboard);
      out += h;
      if (!h.empty() && h.back() != '\n') out += '\n';
      R->r.text += Widen(HtmlText(h));
      R->Nl(2);
      break;
    }
    case MD_BLOCK_P:
      if (!R->InTightItem()) {
        out += "</p>\n";
        R->Nl(2);
      }
      break;
    case MD_BLOCK_TABLE: out += "</table>\n"; R->Nl(2); break;
    case MD_BLOCK_THEAD: out += "</thead>\n"; break;
    case MD_BLOCK_TBODY: out += "</tbody>\n"; break;
    case MD_BLOCK_TR: out += "</tr>\n"; R->r.text += L'\n'; break;
    case MD_BLOCK_TH: out += "</th>"; break;
    case MD_BLOCK_TD: out += "</td>"; break;
    default: break;
  }
  return 0;
}

int EnterSpan(MD_SPANTYPE t, void* detail, void* u) {
  auto* R = (Renderer*)u;
  if (R->imgDepth) {  // (inside an image's alt text: only text counts)
    if (t == MD_SPAN_IMG) R->imgDepth++;
    return 0;
  }
  string& out = R->out;
  switch (t) {
    case MD_SPAN_EM: out += "<em>"; break;
    case MD_SPAN_STRONG: out += "<strong>"; break;
    case MD_SPAN_U: out += "<u>"; break;
    case MD_SPAN_DEL: out += "<s>"; break;
    case MD_SPAN_CODE: R->Tag("code", kCodeIn); break;
    case MD_SPAN_A: {
      auto* d = (MD_SPAN_A_DETAIL*)detail;
      string a = ScriptUrl(AttrText(d->href)) ? "" : " href=\"" + AttrHtml(d->href) + "\"";  // (as GitHub: no script links)
      if (d->title.text && d->title.size) a += " title=\"" + AttrHtml(d->title) + "\"";
      R->Tag("a", kA, a);
      break;
    }
    case MD_SPAN_WIKILINK: {
      const MD_ATTRIBUTE& target = ((MD_SPAN_WIKILINK_DETAIL*)detail)->target;
      R->Tag("a", kA, ScriptUrl(AttrText(target)) ? "" : " href=\"" + AttrHtml(target) + "\"");
      break;
    }
    case MD_SPAN_IMG: {
      auto* d = (MD_SPAN_IMG_DETAIL*)detail;
      R->imgDepth = 1;
      R->imgSrc = AttrText(d->src);
      R->imgTitle = d->title.text ? AttrText(d->title) : "";
      R->imgAlt.clear();
      break;
    }
    case MD_SPAN_LATEXMATH:
    case MD_SPAN_LATEXMATH_DISPLAY:
      R->mathSpan++;
      R->mathSrc.clear();
      break;
    default: break;
  }
  return 0;
}

int LeaveSpan(MD_SPANTYPE t, void*, void* u) {
  auto* R = (Renderer*)u;
  if (R->imgDepth) {
    if (t != MD_SPAN_IMG || --R->imgDepth > 0) return 0;
    R->r.images++;
    string extra;
    int item = -1;
    if (size_t at = R->imgSrc.rfind("#glance-size="); at != string::npos) {  // (MathPrepass)
      int w = 0, h = 0;
      sscanf_s(R->imgSrc.c_str() + at, "#glance-size=%dx%d", &w, &h);
      if (w > 0) extra += " width=\"" + Int(w) + "\"";
      if (h > 0) extra += " height=\"" + Int(h) + "\"";
      R->imgSrc.resize(at);
    }
    string src = R->ImageSrc(R->imgSrc, extra, item);
    string& out = R->out;
    out += "<img src=\"";
    if (item >= 0) R->w.slots.push_back({out.size(), 2, item});
    else out += src;
    out += "\" alt=\"" + Esc(R->imgAlt, true) + "\"";
    if (!R->imgTitle.empty()) out += " title=\"" + Esc(R->imgTitle, true) + "\"";
    out += extra;
    if (R->o.clipboard) out += " style=\"max-width:100%;border:0\"";
    out += ">";
    R->r.text += Widen(R->imgAlt);
    return 0;
  }
  string& out = R->out;
  switch (t) {
    case MD_SPAN_EM: out += "</em>"; break;
    case MD_SPAN_STRONG: out += "</strong>"; break;
    case MD_SPAN_U: out += "</u>"; break;
    case MD_SPAN_DEL: out += "</s>"; break;
    case MD_SPAN_CODE: out += "</code>"; break;
    case MD_SPAN_A:
    case MD_SPAN_WIKILINK: out += "</a>"; break;
    case MD_SPAN_LATEXMATH:
    case MD_SPAN_LATEXMATH_DISPLAY:
      if (R->mathSpan > 0) R->mathSpan--;
      R->Math(Widen(R->mathSrc), t == MD_SPAN_LATEXMATH_DISPLAY, false);
      R->mathSrc.clear();
      break;
    default: break;
  }
  return 0;
}

int Text(MD_TEXTTYPE t, const MD_CHAR* text, MD_SIZE size, void* u) {
  auto* R = (Renderer*)u;
  std::string_view s(text, size);
  if (R->imgDepth) {
    R->imgAlt += t == MD_TEXT_ENTITY ? htmlmd::DecodeEntities(s) : t == MD_TEXT_BR || t == MD_TEXT_SOFTBR ? string(" ") : string(s);
    return 0;
  }
  if (R->mathSpan) {
    if (R->mathSrc.size() < 64 * 1024) R->mathSrc.append(s);
    return 0;
  }
  if (R->inCode) {
    if (R->code.size() < (16u << 20)) R->code.append(t == MD_TEXT_NULLCHAR ? std::string_view("\xEF\xBF\xBD") : s);
    return 0;
  }
  if (R->inHtml) {
    R->html.append(s);
    return 0;
  }
  string& out = R->out;
  switch (t) {
    case MD_TEXT_NULLCHAR: out += "\xEF\xBF\xBD"; R->Text("\xEF\xBF\xBD"); break;
    case MD_TEXT_BR: out += "<br>\n"; R->r.text += L'\n'; break;
    case MD_TEXT_SOFTBR: out += '\n'; R->Text(" "); break;
    case MD_TEXT_ENTITY: out += s; R->Text(htmlmd::DecodeEntities(s)); break;
    case MD_TEXT_HTML: out += StripScripts(string(s), R->o.clipboard); break;
    default:
      Esc(out, s);
      R->Text(s);
      break;
  }
  return 0;
}

// ---------------------------------------------------------------- tests
struct TestClip {
  bool on = false;
  string html;
  wstring text;
};
TestClip& Tc() {
  static TestClip t;
  return t;
}

bool PutClipboard(HWND owner, const string& cf, const wstring& text) {
  bool open = false;
  for (int i = 0; i < 8 && !(open = OpenClipboard(owner)); i++) Sleep(15);  // (another program may hold it briefly)
  if (!open) return false;
  EmptyClipboard();
  bool ok = true;
  auto put = [&](UINT fmt, const void* p, size_t n) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, n);
    if (!h) return ok = false, void();
    memcpy(GlobalLock(h), p, n);
    GlobalUnlock(h);
    if (!SetClipboardData(fmt, h)) GlobalFree(h), ok = false;
  };
  static UINT cfHtml = RegisterClipboardFormatW(L"HTML Format");
  put(cfHtml, cf.c_str(), cf.size() + 1);
  put(CF_UNICODETEXT, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
  CloseClipboard();
  return ok;
}

// ---------------------------------------------------------------- the passes
double Ms() {
  static LARGE_INTEGER f = [] {
    LARGE_INTEGER x;
    QueryPerformanceFrequency(&x);
    return x;
  }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return c.QuadPart * 1000.0 / f.QuadPart;
}

// 1. md4c: the HTML and the plain text, with slots for the formulas, diagrams and embedded images (UI thread: code
// colours)
void Prepare(Work& w, const string& markdown) {
  string pre;
  const string& text = MathPrepass(markdown, pre) ? pre : markdown;
  Renderer R(w);
  MD_PARSER p{};
  p.abi_version = 0;
  p.flags = MD_DIALECT_GITHUB | MD_FLAG_LATEXMATHSPANS;  // (as the preview)
  p.enter_block = EnterBlock;
  p.leave_block = LeaveBlock;
  p.enter_span = EnterSpan;
  p.leave_span = LeaveSpan;
  p.text = Text;
  md_parse(text.data(), (MD_SIZE)text.size(), &p, &R);
}

// 2. Draws the formulas and diagrams (UI thread) until all are (true) or past `until` (Ms(); 0: no limit).
bool DrawSome(Work& w, MathPainter& p, double until) {
  float fontPx = w.o.clipboard ? 14.f : 16.f;
  while (w.mathsDrawn < w.maths.size()) {
    p.Draw(w.maths[w.mathsDrawn++], fontPx, w.o.clipboard);
    if (until && Ms() > until && w.mathsDrawn < w.maths.size()) return false;
  }
  while (w.diagramsDrawn < w.diagrams.size()) {
    DrawDiagram(w, w.diagrams[w.diagramsDrawn++]);
    if (until && Ms() > until && w.diagramsDrawn < w.diagrams.size()) return false;
  }
  return true;
}

uint64_t ImageBytes(const Work& w) {
  uint64_t n = 0;
  for (auto& im : w.images) n += im.size;
  return n;
}

// a formula's piece: its image, or (not drawn) its TeX as code
void MathHtml(string& out, bool clipboard, const MathItem& m, const Slot& s) {
  if (m.b64.empty()) {
    string t = (s.display ? "$$" : "$") + Narrow(m.tex) + (s.display ? "$$" : "$");
    if (s.block) Tag(out, clipboard, "p", kP);
    Tag(out, clipboard, "code", kCodeIn);
    Esc(out, t);
    out += "</code>";
    if (s.block) out += "</p>\n";
    return;
  }
  string alt = Esc(Narrow(m.tex), true);
  string img = "<img src=\"data:image/png;base64," + m.b64 + "\" width=\"" + Int(m.w) + "\" height=\"" + Int(m.h) + "\" alt=\"" +
               alt + "\" data-tex=\"" + alt + "\"" + (s.display ? " data-display=\"1\"" : "") + " style=\"width:" + Num(m.w) +
               "px;height:" + Num(m.h) + "px;vertical-align:-" + Num(m.depth) + "px;border:0\">";
  if (s.block) {
    out += clipboard ? "<div style=\"" + string(kMathBlock) + "\">" : string("<div class=\"math-display\">");
    out += img + "</div>\n";
  } else if (s.display) {
    out += "<span style=\"display:block;text-align:center;margin:6px 0\">" + img + "</span>";
  } else out += img;
}

// 3. Encodes the drawn formulas (PNG + base64, on up to 4 threads), embeds the images and puts every piece in its
// slot: w.r is then complete. Any thread. False: cancelled.
bool Finish(Work& w, const std::atomic<bool>* cancel) {
  auto stop = [&] { return cancel && cancel->load(); };
  std::atomic<size_t> next{0};
  auto encode = [&] {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // (the UI thread has COM already: fails, harmless)
    ScopeExit end([co] {
      if (SUCCEEDED(co)) CoUninitialize();
    });
    {
      ComPtr<IWICImagingFactory> wic = Wic();
      for (size_t i; wic && (i = next++) < w.maths.size() && !stop();) {
        MathItem& m = w.maths[i];
        if (!m.drawn) continue;
        ComPtr<IWICBitmap> bmp;
        string png;
        if (SUCCEEDED(wic->CreateBitmapFromMemory(m.pw, m.ph, GUID_WICPixelFormat32bppPBGRA, m.pw * 4, (UINT)m.px.size(),
                                                  m.px.data(), &bmp)) &&
            EncodePng(wic.Get(), bmp.Get(), w.o.clipboard, 96.0 * kMathScale, png))
          m.b64 = Base64(png);
        std::vector<uint8_t>().swap(m.px);
      }
    }
  };
  unsigned threads = w.maths.size() < 64 ? 1 : std::clamp(std::thread::hardware_concurrency(), 1u, 4u);
  job::Crew pool;
  for (unsigned t = 1; t < threads; t++) pool.Add(encode);
  encode();
  pool.Join();
  if (stop()) return false;
  // local images, in document order, as long as the total allows
  std::vector<string> imgSrc(w.images.size());
  uint64_t embedded = 0, cap = w.o.clipboard ? kImageCapClip : kImageCapPage;
  for (size_t i = 0; i < w.images.size(); i++) {
    if (stop()) return false;
    const ImageItem& im = w.images[i];
    string bytes;
    const char* mime = nullptr;
    if (embedded + im.size <= kEmbedTotal && ReadAll(im.path, bytes) && bytes.size() <= cap &&
        embedded + bytes.size() <= kEmbedTotal && (mime = Mime(im.path, bytes)) != nullptr) {
      embedded += bytes.size();
      w.r.embedded++;
      imgSrc[i] = "data:" + string(mime) + ";base64," + Base64(bytes);
    } else {
      w.r.linked++;
      imgSrc[i] = im.fallback;
    }
  }
  // the pieces in their slots
  const string& in = w.r.html;
  size_t need = in.size();
  for (const Slot& s : w.slots)
    need += s.kind == 0 ? w.maths[s.index].b64.size() + 400 : s.kind == 1 ? w.diagrams[s.index].html.size() : imgSrc[s.index].size();
  string html;
  html.reserve(need);
  size_t at = 0;
  for (const Slot& s : w.slots) {
    html.append(in, at, s.pos - at);
    at = s.pos;
    if (s.kind == 0) {
      MathHtml(html, w.o.clipboard, w.maths[s.index], s);
      if (!w.maths[s.index].b64.empty()) w.r.mathImages++;
    } else if (s.kind == 1) html += w.diagrams[s.index].html;
    else html += imgSrc[s.index];
  }
  html.append(in, at, string::npos);
  w.r.html.swap(html);
  // the plain text: a diagram that could not be drawn is its source
  for (auto it = w.slots.rbegin(); it != w.slots.rend(); ++it)
    if (it->kind == 1 && !w.diagrams[it->index].ok) w.r.text.replace(it->textPos, it->textLen, Widen(w.diagrams[it->index].code));
  while (!w.r.text.empty() && (w.r.text.back() == L'\n' || w.r.text.back() == L' ')) w.r.text.pop_back();
  return true;
}

// ---------------------------------------------------------------- copies and exports
// A small document is done at once. When drawing takes longer than kSyncMs, the rest is drawn in slices on a UI
// timer (the window stays responsive; the status bar shows the progress, a click there cancels) and encoded on a
// worker. One at a time: a newer copy or export cancels the one running.
constexpr double kSyncMs = 150, kSliceMs = 30;
constexpr size_t kSyncMaths = 400;              // more drawn formulas than this are encoded on a worker
constexpr uint64_t kSyncImageBytes = 8ull << 20;  // ... and more image bytes than this

struct Job {
  Work w;
  bool page = false;      // 导出为 HTML (else 复制为富文本)
  wstring path, stem;     // a page: its file, and the title when the document has no heading
  wstring selectionText;  // a copy: the plain text to put instead of the converted one
  HWND owner = nullptr;
  DWORD clipSeq = 0;  // a copy in the background: the clipboard when it started (copied to since: this one is dropped)
  std::atomic<bool> cancel{false};
  std::unique_ptr<MathPainter> painter = std::make_unique<MathPainter>();
  UINT_PTR timer = 0;
  uint64_t wait = 0;
  int shownPct = -1;
  string data;  // the CF_HTML payload / the page
  bool ok = false;
  wstring msg;
};
std::shared_ptr<Job>& Running() {
  static auto* j = new std::shared_ptr<Job>();  // (never destroyed: no COM release after shutdown)
  return *j;
}
wstring& LastMessage() {
  static wstring m;
  return m;
}

void CancelRunning() {
  std::shared_ptr<Job> j = std::exchange(Running(), nullptr);
  if (!j) return;
  j->cancel = true;
  if (j->timer) KillTimer(nullptr, std::exchange(j->timer, 0));
  j->painter.reset();
  if (g_wb && j->wait) g_wb->EndWait(j->wait);
}

// After Finish: the payload, the message; a page is written (any thread)
void Produce(Job& j) {
  const Output& r = j.w.r;
  if (!j.page) {
    j.data = CfHtml("<div style=\"" + string(kWrap) + "\">\n" + r.html + "</div>");
    j.ok = true;
    j.msg = L"已复制为富文本，可粘贴到 Word、邮件或聊天中";
    std::vector<wstring> parts;
    if (r.images) parts.push_back(Format(L"%d 张图片", r.images));
    if (r.diagrams - r.diagramErrors > 0) parts.push_back(Format(L"%d 个图表", r.diagrams - r.diagramErrors));
    if (r.mathImages) parts.push_back(Format(L"%d 个公式", r.mathImages));
    if (!parts.empty()) {
      j.msg += L"（含 ";
      for (size_t i = 0; i < parts.size(); i++) j.msg += (i ? L"、" : L"") + parts[i];
      j.msg += L"）";
    }
    if (r.linked) j.msg += Format(L"；%d 张图片较大，以本地文件链接", r.linked);
    if (r.diagramErrors) j.msg += Format(L"；%d 个图表无法绘制，按代码复制", r.diagramErrors);
    return;
  }
  wstring title = !r.title.empty() ? r.title : !j.stem.empty() ? j.stem : L"文档";
  j.data = Page(r, title);
  if (j.cancel) return;
  wstring err;
  if (!WriteAtomic(j.path, j.data, &err)) {
    j.msg = L"无法保存 " + PathName(j.path) + (err.empty() ? L"" : L": " + err);
    return;
  }
  j.ok = true;
  j.msg = L"已导出 HTML: " + j.path + L"（" + FormatSize(j.data.size()) + L"）";
  if (r.linked) j.msg += Format(L"；%d 张图片较大，未嵌入（保留链接）", r.linked);
  if (r.diagramErrors) j.msg += Format(L"；%d 个图表无法绘制，按代码导出", r.diagramErrors);
}

// UI thread: a copy goes on the clipboard. Returns the message.
wstring Deliver(Job& j) {
  if (!j.page && j.ok) {
    wstring text = j.selectionText.empty() ? j.w.r.text : j.selectionText;
    if (Tc().on) {
      Tc().html = j.data;
      Tc().text = text;
    } else if (j.clipSeq && GetClipboardSequenceNumber() != j.clipSeq) {
      j.ok = false;
      j.msg = L"未复制为富文本：其间剪贴板已有新的内容";
    } else if (!PutClipboard(j.owner, j.data, text)) {
      j.ok = false;
      j.msg = L"无法打开剪贴板（可能被其他程序占用）";
    }
  }
  j.data.clear();
  LastMessage() = j.msg;
  return j.msg;
}

void Progress(Job& j) {
  size_t total = j.w.maths.size() + j.w.diagrams.size() * 8, done = j.w.mathsDrawn + j.w.diagramsDrawn * 8;
  int pct = j.timer && total ? (int)(done * 90 / total) : 90;  // (the last tenth: encoding)
  if (pct == j.shownPct || !g_wb) return;
  j.shownPct = pct;
  wstring what = j.page ? L"正在导出 HTML" : L"正在复制为富文本";
  std::weak_ptr<Job> wj = Running();
  j.wait = g_wb->BeginWait(Format(L"%s… %d%%", what.c_str(), pct), what + L"…\n点击取消", [wj] {
    std::shared_ptr<Job> p = wj.lock();
    if (!p || Running() != p) return;
    p->wait = 0;  // (the status bar let go of it)
    CancelRunning();
    LastMessage() = p->page ? L"已取消导出 HTML" : L"已取消复制为富文本";
    if (g_wb) g_wb->Notify(LastMessage(), 0);
  });
}

void StartFinish(const std::shared_ptr<Job>& j) {
  j->painter.reset();  // (Direct2D objects are let go of on the UI thread)
  Progress(*j);
  StartJob([j] {
    bool done = Finish(j->w, &j->cancel);
    if (done && !j->cancel) Produce(*j);
    RunOnUI([j, done] {
      if (!done || j->cancel || Running() != j) return;
      Running().reset();
      if (g_wb && j->wait) g_wb->EndWait(std::exchange(j->wait, 0));
      wstring msg = Deliver(*j);
      if (g_wb) g_wb->Notify(msg, j->ok ? 0 : 2);
    });
  }, [j] {
    if (j->cancel || Running() != j) return;
    Running().reset();
    if (g_wb && j->wait) g_wb->EndWait(std::exchange(j->wait, 0));
    if (!j->ok) return TellNoMemory((LastMessage() = j->page ? L"无法导出 HTML" : L"无法复制为富文本").c_str());
    if (!j->page) Deliver(*j);  // (all there, but for its message)
    if (g_wb) g_wb->Notify(LastMessage() = j->page ? L"已导出 HTML: " + j->path : j->msg);
  });
}

void CALLBACK Tick(HWND, UINT, UINT_PTR id, DWORD) {
  std::shared_ptr<Job> j = Running();
  if (!j || j->timer != id) {
    KillTimer(nullptr, id);
    return;
  }
  bool drawn = DrawSome(j->w, *j->painter, Ms() + kSliceMs);
  if (!drawn) return Progress(*j);
  KillTimer(nullptr, id);
  j->timer = 0;
  StartFinish(j);
}

// Runs a job: at once when it is quick (returns the message, *pending false), else in the background (returns "",
// *pending true: the status bar shows the progress and then the message).
wstring Run(const std::shared_ptr<Job>& j, const string& markdown, bool* ok, bool* pending) {
  CancelRunning();
  HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
  double t0 = Ms();
  Prepare(j->w, markdown);
  bool drawn = DrawSome(j->w, *j->painter, t0 + kSyncMs);
  size_t drawnMaths = 0;
  for (auto& m : j->w.maths) drawnMaths += m.drawn;
  if (drawn && drawnMaths <= kSyncMaths && ImageBytes(j->w) <= kSyncImageBytes) {
    j->painter.reset();
    Finish(j->w, nullptr);
    Produce(*j);
    SetCursor(old);
    wstring msg = Deliver(*j);
    if (ok) *ok = j->ok;
    return msg;
  }
  SetCursor(old);
  j->owner = g_mainHwnd;  // (the window that asked may be gone when it is done)
  j->clipSeq = j->page || Tc().on ? 0 : GetClipboardSequenceNumber();
  Running() = j;
  if (pending) *pending = true;
  if (ok) *ok = true;
  if (drawn) {
    StartFinish(j);
    return L"";
  }
  j->timer = SetTimer(nullptr, 0, USER_TIMER_MINIMUM, job::UiTimer<Tick>);
  if (!j->timer) {  // (no timer: drawn here and now)
    DrawSome(j->w, *j->painter, 0);
    StartFinish(j);
    return L"";
  }
  Progress(*j);
  return L"";
}
}  // namespace

// ================================================================ API
Output Convert(const string& markdown, const Options& o) {
  Work w;
  w.o = o;
  Prepare(w, markdown);
  {
    MathPainter p;
    DrawSome(w, p, 0);
  }
  Finish(w, nullptr);
  return std::move(w.r);
}

string Page(const Output& body, const wstring& title) {
  string t = Esc(Narrow(title));
  return "<!DOCTYPE html>\n<html lang=\"zh-CN\">\n<head>\n<meta charset=\"utf-8\">\n"
         "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n<meta name=\"generator\" content=\"Glance\">\n"
         "<title>" + t + "</title>\n<style>" + kCss + "</style>\n</head>\n<body>\n<article class=\"markdown-body\">\n" + body.html +
         "</article>\n</body>\n</html>\n";
}

string CfHtml(const string& fragment, const string& sourceUrl) {
  const string pre = "<html>\r\n<head>\r\n<meta http-equiv=\"Content-Type\" content=\"text/html; charset=utf-8\">\r\n</head>\r\n<body>\r\n<!--StartFragment-->";
  const string post = "<!--EndFragment-->\r\n</body>\r\n</html>";
  auto header = [&](size_t sh, size_t eh, size_t sf, size_t ef) {
    char b[200];
    snprintf(b, sizeof b, "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n", sh, eh,
             sf, ef);
    string h = b;
    if (!sourceUrl.empty()) h += "SourceURL:" + sourceUrl + "\r\n";
    return h;
  };
  size_t hl = header(0, 0, 0, 0).size();  // (fixed width: the same length with the real numbers)
  size_t sh = hl, sf = hl + pre.size(), ef = sf + fragment.size(), eh = ef + post.size();
  return header(sh, eh, sf, ef) + pre + fragment + post;
}

string SourceSlice(const string& doc, int firstLine, int endLine) {
  std::vector<std::string_view> lines;
  for (size_t a = 0;;) {
    size_t e = doc.find('\n', a);
    lines.push_back(std::string_view(doc).substr(a, e == string::npos ? string::npos : e - a));
    if (e == string::npos) break;
    a = e + 1;
  }
  int n = (int)lines.size();
  firstLine = std::clamp(firstLine, 0, n), endLine = std::clamp(endLine, firstLine, n);
  // the least indentation of the non-blank lines (columns)
  auto indent = [](std::string_view l) {
    int c = 0;
    for (char ch : l) {
      if (ch == ' ') c++;
      else if (ch == '\t') c = (c / 4 + 1) * 4;
      else return c;
    }
    return -1;  // blank
  };
  int least = INT_MAX;
  for (int i = firstLine; i < endLine; i++)
    if (int c = indent(lines[i]); c >= 0) least = std::min(least, c);
  if (least == INT_MAX) least = 0;
  string o;
  for (int i = firstLine; i < endLine; i++) {
    std::string_view l = lines[i];
    int c = 0;
    size_t k = 0;
    while (k < l.size() && c < least && (l[k] == ' ' || l[k] == '\t')) c = l[k] == ' ' ? c + 1 : (c / 4 + 1) * 4, k++;
    o.append(l.substr(k));
    o += '\n';
  }
  // link reference definitions elsewhere in the document ([text][ref] in the slice still resolves)
  string defs;
  bool fence = false;
  for (int i = 0; i < n; i++) {
    std::string_view l = lines[i];
    size_t sp = l.find_first_not_of(' ');
    if (sp == string::npos || sp > 3) continue;
    std::string_view r = l.substr(sp);
    if (r.substr(0, 3) == "```" || r.substr(0, 3) == "~~~") fence = !fence;
    if (fence || i >= firstLine && i < endLine || r.empty() || r[0] != '[') continue;
    size_t close = r.find("]:");
    if (close == string::npos || close < 2 || r.substr(0, close).find('[', 1) != string::npos) continue;
    defs += string(r);
    if (!defs.empty() && defs.back() == '\r') defs.pop_back();
    defs += '\n';
  }
  if (!defs.empty()) o += "\n" + defs;
  return o;
}

wstring CopyRich(const string& markdown, const wstring& dir, HWND owner, const wstring& selectionText, bool* ok, bool* pending) {
  if (ok) *ok = false;
  if (pending) *pending = false;
  bool blank = markdown.find_first_not_of(" \t\r\n") == string::npos;
  if (blank) return L"没有可复制的内容";
  auto j = std::make_shared<Job>();
  j->w.o.clipboard = true;
  j->w.o.dir = dir;
  j->w.o.root = g_wb ? g_wb->root : L"";
  j->selectionText = selectionText;
  j->owner = owner;
  return Run(j, markdown, ok, pending);
}

wstring ExportHtml(const string& markdown, const wstring& docPath, HWND owner, const wstring& path0, bool* ok, bool* pending) {
  if (ok) *ok = false;
  if (pending) *pending = false;
  wstring dir = docPath.empty() ? L"" : PathParent(docPath), path = path0;
  wstring stem = docPath.empty() ? L"" : PathName(docPath);
  if (size_t dot = stem.rfind(L'.'); dot != wstring::npos && dot > 0) stem.resize(dot);
  if (path.empty()) {
    wstring name = stem.empty() ? L"文档" : stem;
    for (wchar_t& c : name)
      if (wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    wchar_t buf[MAX_PATH * 2] = {};
    wcsncpy(buf, (name + L".html").c_str(), MAX_PATH * 2 - 1);
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = owner;
    of.lpstrFilter = L"HTML 文件 (*.html)\0*.html;*.htm\0所有文件 (*.*)\0*.*\0";
    of.lpstrFile = buf;
    of.nMaxFile = MAX_PATH * 2;
    of.lpstrInitialDir = dir.empty() ? nullptr : dir.c_str();
    of.lpstrDefExt = L"html";
    of.lpstrTitle = L"导出为 HTML";
    of.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (!GetSaveFileNameW(&of)) return L"";
    path = buf;
  }
  auto j = std::make_shared<Job>();
  j->page = true;
  j->path = path;
  j->stem = stem;
  j->owner = owner;
  j->w.o.clipboard = false;
  j->w.o.dir = dir;
  j->w.o.root = g_wb ? g_wb->root : L"";
  // a page saved elsewhere than the document: its large images by their file URLs (relative links would break)
  j->w.o.absoluteLinks = !dir.empty() && !IEq(PathParent(FullPath(path)), dir);
  return Run(j, markdown, ok, pending);
}

void SetTestClipboard(bool on) {
  Tc().on = on;
  Tc().html.clear();
  Tc().text.clear();
}
bool TestClipboard() { return Tc().on; }
const string& TestHtml() { return Tc().html; }
const wstring& TestText() { return Tc().text; }

wstring Remote(const wstring& arg) {
  if (Trim(arg) == L"state") {  // state: a copy / export in the background, else the last one's message
    std::shared_ptr<Job> j = Running();
    if (j) return Format(L"busy %s drawn %u/%u maths %u/%u diagrams", j->page ? L"export" : L"copy", (unsigned)j->w.mathsDrawn,
                         (unsigned)j->w.maths.size(), (unsigned)j->w.diagramsDrawn, (unsigned)j->w.diagrams.size());
    return L"idle " + LastMessage();
  }
  if (Trim(arg) == L"cancel") {  // cancel: as a click on the progress in the status bar
    bool was = Running() != nullptr;
    CancelRunning();
    return was ? L"ok cancelled" : L"ok none";
  }
  std::vector<wstring> a;
  for (auto& p : Split(arg, L'|'))
    if (!Trim(p).empty()) a.push_back(Trim(p));
  if (a.size() == 1) {
    a.clear();
    for (auto& p : Split(arg, L' '))
      if (!Trim(p).empty()) a.push_back(Trim(p));
  }
  bool clip = a.size() == 3 && a[2] == L"clip";
  if (a.size() == 3 && (a[2] == L"clip" || a[2] == L"export")) a.pop_back();
  if (a.size() != 2) return L"error: mdhtml <in.md> | <out.html> [| clip|export] | state | cancel";
  string md;
  if (!ReadAll(a[0], md)) return L"error: cannot read " + a[0];
  if (md.size() >= 3 && md.compare(0, 3, "\xEF\xBB\xBF") == 0) md.erase(0, 3);
  Options o;
  o.clipboard = clip;
  o.dir = PathParent(FullPath(a[0]));
  o.root = g_wb ? g_wb->root : L"";
  uint64_t t0 = NowMs();
  Output r = Convert(md, o);
  uint64_t ms = NowMs() - t0;
  string data = clip ? CfHtml("<div style=\"" + string(kWrap) + "\">\n" + r.html + "</div>") : Page(r, r.title.empty() ? L"文档" : r.title);
  if (!WriteAtomic(a[1], data)) return L"error: cannot write " + a[1];
  return Format(L"ok %u bytes in %llu ms; images=%d embedded=%d linked=%d diagrams=%d diagramErrors=%d maths=%d mathImages=%d title=%s\n",
                (unsigned)data.size(), (unsigned long long)ms, r.images, r.embedded, r.linked, r.diagrams, r.diagramErrors, r.maths,
                r.mathImages, r.title.c_str()) +
         r.text;
}
}  // namespace mdhtml
