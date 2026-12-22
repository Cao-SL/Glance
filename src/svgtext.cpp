#include "svgtext.h"

#include <d2d1.h>
#include <dwrite_3.h>

#include "gfx.h"
#include "textio.h"

namespace {

using Attrs = std::vector<std::pair<string, string>>;  // (values as written: still escaped)

struct Tok {
  enum Kind : uint8_t { Open, Close, Self, Text, CData, Other } kind = Other;
  std::string_view raw, name;
  Attrs attrs;
};

bool Space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

std::string_view Strip(std::string_view s) {
  while (!s.empty() && Space(s.front())) s.remove_prefix(1);
  while (!s.empty() && Space(s.back())) s.remove_suffix(1);
  return s;
}

const string* Find(const Attrs& a, std::string_view name) {
  for (auto& [k, v] : a)
    if (k == name) return &v;
  return nullptr;
}

std::vector<Tok> Tokenize(std::string_view s) {
  std::vector<Tok> v;
  size_t i = 0;
  while (i < s.size()) {
    Tok t;
    size_t end;
    if (s[i] != '<') {
      end = std::min(s.find('<', i), s.size());
      t.kind = Tok::Text;
    } else if (s.compare(i, 4, "<!--") == 0) {
      end = s.find("-->", i + 4);
      end = end == string::npos ? s.size() : end + 3;
    } else if (s.compare(i, 9, "<![CDATA[") == 0) {
      end = s.find("]]>", i + 9);
      end = end == string::npos ? s.size() : end + 3;
      t.kind = Tok::CData;
    } else if (i + 1 < s.size() && (s[i + 1] == '!' || s[i + 1] == '?')) {  // (a doctype may have an [internal subset])
      size_t gt = s.find('>', i), br = s.find('[', i);
      if (s[i + 1] == '!' && br != string::npos && br < gt) gt = s.find('>', std::min(s.find(']', br), s.size()));
      end = gt == string::npos ? s.size() : gt + 1;
    } else {
      size_t p = i + 1;
      bool close = p < s.size() && s[p] == '/';
      if (close) p++;
      size_t n = p;
      while (p < s.size() && !Space(s[p]) && s[p] != '>' && s[p] != '/') p++;
      t.name = s.substr(n, p - n);
      bool self = false;
      while (p < s.size() && s[p] != '>') {
        if (Space(s[p]) || s[p] == '/') {
          self = s[p] == '/' || (self && Space(s[p]));
          p++;
          continue;
        }
        self = false;
        size_t k = p;
        while (p < s.size() && s[p] != '=' && !Space(s[p]) && s[p] != '>' && s[p] != '/') p++;
        std::string_view key = s.substr(k, p - k);
        while (p < s.size() && Space(s[p])) p++;
        if (p >= s.size() || s[p] != '=') continue;
        p++;
        while (p < s.size() && Space(s[p])) p++;
        if (p >= s.size() || (s[p] != '"' && s[p] != '\'')) continue;
        char q = s[p++];
        size_t e = s.find(q, p);
        if (e == string::npos) e = s.size();
        string val(s.substr(p, e - p));
        if (q == '\'')  // (written back in double quotes)
          for (size_t x = 0; (x = val.find('"', x)) != string::npos; x += 6) val.replace(x, 1, "&quot;");
        t.attrs.push_back({string(key), std::move(val)});
        p = std::min(e + 1, s.size());
      }
      end = std::min(p + 1, s.size());
      t.kind = close ? Tok::Close : self ? Tok::Self : Tok::Open;
    }
    t.raw = s.substr(i, end - i);
    v.push_back(std::move(t));
    i = end;
  }
  return v;
}

string Entities(std::string_view s) {
  string o;
  for (size_t i = 0; i < s.size(); i++) {
    size_t e;
    if (s[i] != '&' || (e = s.find(';', i)) == string::npos || e - i > 10) {
      o += s[i];
      continue;
    }
    std::string_view n = s.substr(i + 1, e - i - 1);
    if (n == "lt") o += '<';
    else if (n == "gt") o += '>';
    else if (n == "amp") o += '&';
    else if (n == "quot") o += '"';
    else if (n == "apos") o += '\'';
    else if (n == "nbsp") o += "\xC2\xA0";
    else if (n.size() > 1 && n[0] == '#') {
      bool hex = n[1] == 'x' || n[1] == 'X';
      unsigned long c = strtoul(string(n.substr(hex ? 2 : 1)).c_str(), nullptr, hex ? 16 : 10);
      if (c < 0x20 && c != 9 && c != 10 && c != 13) c = ' ';
      wstring w;
      if (c >= 0x10000 && c <= 0x10FFFF) w += (wchar_t)(0xD7C0 + (c >> 10)), w += (wchar_t)(0xDC00 | (c & 0x3FF));
      else if (c < 0x10000 && (c < 0xD800 || c > 0xDFFF)) w += (wchar_t)c;
      o += Narrow(w);
    } else {
      o += s[i];
      continue;
    }
    i = e;
  }
  return o;
}

// ---- style sheets
using Decls = Attrs;

Decls ParseDecls(std::string_view s) {
  Decls d;
  size_t i = 0;
  while (i < s.size()) {
    size_t e = i;
    char q = 0;
    int par = 0;
    for (; e < s.size(); e++) {
      char c = s[e];
      if (q) q = c == q ? 0 : q;
      else if (c == '"' || c == '\'') q = c;
      else if (c == '(') par++;
      else if (c == ')') par--;
      else if (c == ';' && par <= 0) break;
    }
    std::string_view one = s.substr(i, e - i);
    size_t colon = one.find(':');
    if (colon != string::npos) {
      string k(Strip(one.substr(0, colon)));
      std::string_view val = Strip(one.substr(colon + 1));
      if (size_t imp = val.find("!important"); imp != string::npos) val = Strip(val.substr(0, imp));
      for (auto& c : k) c = (char)tolower((unsigned char)c);
      if (!k.empty() && !val.empty() && val.find("var(") == string::npos) d.push_back({k, string(val)});
    }
    i = e + 1;
  }
  return d;
}

struct Rule {
  string tag, id;
  std::vector<string> cls;
  int spec = 0;
  Decls decls;
};

void ParseCss(string css, std::vector<Rule>& rules) {
  for (size_t a; (a = css.find("/*")) != string::npos;) {
    size_t e = css.find("*/", a + 2);
    css.erase(a, e == string::npos ? string::npos : e + 2 - a);
  }
  size_t i = 0;
  while (i < css.size() && rules.size() < 5000) {
    size_t b = css.find('{', i);
    if (b == string::npos) break;
    std::string_view sel = Strip(std::string_view(css).substr(i, b - i));
    if (size_t semi = sel.rfind(';'); semi != string::npos) sel = Strip(sel.substr(semi + 1));  // (@import …;)
    int depth = 1;
    size_t e = b + 1;
    for (; e < css.size() && depth; e++) depth += css[e] == '{' ? 1 : css[e] == '}' ? -1 : 0;
    std::string_view body = std::string_view(css).substr(b + 1, depth ? e - b - 1 : e - b - 2);
    i = e;
    if (sel.empty() || sel[0] == '@') continue;  // (@media, @keyframes, @font-face)
    Decls d = ParseDecls(body);
    if (d.empty()) continue;
    for (size_t p = 0; p <= sel.size();) {
      size_t c = std::min(sel.find(',', p), sel.size());
      std::string_view one = Strip(sel.substr(p, c - p));
      p = c + 1;
      if (one.empty() || one.find_first_of(" \t\r\n>+~:[") != string::npos) continue;  // (only simple selectors)
      Rule r;
      size_t k = 0;
      while (k < one.size()) {
        char t = one[k] == '.' || one[k] == '#' ? one[k++] : 0;
        size_t n = std::min(one.find_first_of(".#", k), one.size());
        string part(one.substr(k, n - k));
        if (t == '.') r.cls.push_back(part), r.spec += 10;
        else if (t == '#') r.id = part, r.spec += 100;
        else if (part != "*") r.tag = part, r.spec += 1;
        k = n;
      }
      r.decls = d;
      rules.push_back(std::move(r));
    }
  }
}

bool HasClass(std::string_view list, std::string_view c) {
  for (size_t i = 0; i < list.size();) {
    while (i < list.size() && Space(list[i])) i++;
    size_t e = i;
    while (e < list.size() && !Space(list[e])) e++;
    if (e > i && list.substr(i, e - i) == c) return true;
    i = e;
  }
  return false;
}

// the properties of a sheet that Direct2D knows as attributes
bool Presentation(std::string_view k) {
  static const char* names[] = {"fill", "fill-opacity", "fill-rule", "stroke", "stroke-width", "stroke-opacity", "stroke-linecap",
                                "stroke-linejoin", "stroke-miterlimit", "stroke-dasharray", "stroke-dashoffset", "opacity",
                                "stop-color", "stop-opacity", "display", "visibility", "clip-path", "clip-rule", "color"};
  for (auto n : names)
    if (k == n) return true;
  return false;
}

// ---- text
struct Style {
  float size = 16;
  string family;
  int weight = 400;
  bool italic = false, preserve = false;
  int anchor = 0;  // 0 start, 1 middle, 2 end
  float shift = 0;  // dominant-baseline: down by this many em
  float spacing = 0;
};

// a length in user units; em: the font size
float Len(std::string_view s, float em, float dflt = 0) {
  string t(Strip(s));
  char* end = nullptr;
  double v = strtod(t.c_str(), &end);
  if (end == t.c_str() || !std::isfinite(v)) return dflt;
  std::string_view u = Strip(std::string_view(end));
  if (u == "em") v *= em;
  else if (u == "rem") v *= 16;
  else if (u == "ex") v *= em * 0.5;
  else if (u == "%") v *= em / 100;
  else if (u == "pt") v *= 96 / 72.0;
  else if (u == "pc") v *= 16;
  else if (u == "mm") v *= 96 / 25.4;
  else if (u == "cm") v *= 96 / 2.54;
  else if (u == "in") v *= 96;
  return (float)std::clamp(v, -1e7, 1e7);
}

void SetFamily(Style& s, std::string_view v) { s.family = Entities(v); }

void Apply(Style& s, std::string_view k, std::string_view v) {
  v = Strip(v);
  if (v.empty() || v == "inherit") return;
  if (k == "font-size") {
    if (isdigit((unsigned char)v[0]) || v[0] == '.') s.size = std::max(0.f, Len(v, s.size, s.size));
  } else if (k == "font-family") SetFamily(s, v);
  else if (k == "font-weight")
    s.weight = v == "bold" ? 700 : v == "normal" ? 400 : v == "bolder" ? 700 : v == "lighter" ? 300
               : std::clamp(atoi(string(v).c_str()), 1, 999);
  else if (k == "font-style") s.italic = v == "italic" || v.substr(0, 7) == "oblique";
  else if (k == "text-anchor") s.anchor = v == "middle" ? 1 : v == "end" ? 2 : 0;
  else if (k == "dominant-baseline" || k == "alignment-baseline")
    s.shift = v == "middle" ? 0.27f : v == "central" ? 0.35f : v == "hanging" ? 0.74f
              : v == "text-before-edge" || v == "before-edge" || v == "text-top" ? 0.9f
              : v == "text-after-edge" || v == "after-edge" || v == "ideographic" ? -0.2f : 0.f;
  else if (k == "letter-spacing") s.spacing = v == "normal" ? 0 : Len(v, s.size);
  else if (k == "xml:space") s.preserve = v == "preserve";
  else if (k == "font") {  // [style weight …] size[/line-height] family
    size_t i = 0;
    while (i < v.size()) {
      size_t e = std::min(v.find(' ', i), v.size());
      std::string_view w = v.substr(i, e - i);
      bool num = !w.empty() && (isdigit((unsigned char)w[0]) || w[0] == '.');
      bool unit = num && w.find_first_not_of("0123456789.") != string::npos;
      if (unit) {
        Apply(s, "font-size", w.substr(0, w.find('/')));
        if (e < v.size()) SetFamily(s, Strip(v.substr(e + 1)));
        return;
      }
      if (num || w == "bold") Apply(s, "font-weight", w);
      else if (w == "italic" || w == "oblique") s.italic = true;
      i = e + 1;
    }
  }
}

// Glyph outlines as SVG path data, moved to (x, y) and scaled along x
class PathSink : public ID2D1SimplifiedGeometrySink {
 public:
  string d;
  float x = 0, y = 0, kx = 1;
  void P(char c, D2D1_POINT_2F p) {
    char b[64];
    int n = snprintf(b, sizeof(b), "%c%.6g %.6g", c, x + p.x * kx, y + p.y);
    d.append(b, (size_t)std::max(0, n));
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** o) override {
    *o = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  void STDMETHODCALLTYPE SetFillMode(D2D1_FILL_MODE) override {}
  void STDMETHODCALLTYPE SetSegmentFlags(D2D1_PATH_SEGMENT) override {}
  void STDMETHODCALLTYPE BeginFigure(D2D1_POINT_2F p, D2D1_FIGURE_BEGIN) override { P('M', p); }
  void STDMETHODCALLTYPE AddLines(const D2D1_POINT_2F* p, UINT32 n) override {
    for (UINT32 i = 0; i < n; i++) P('L', p[i]);
  }
  void STDMETHODCALLTYPE AddBeziers(const D2D1_BEZIER_SEGMENT* b, UINT32 n) override {
    for (UINT32 i = 0; i < n; i++) P('C', b[i].point1), P(' ', b[i].point2), P(' ', b[i].point3);
  }
  void STDMETHODCALLTYPE EndFigure(D2D1_FIGURE_END) override { d += 'Z'; }
  HRESULT STDMETHODCALLTYPE Close() override { return S_OK; }
};

class OutlineRenderer : public IDWriteTextRenderer {
 public:
  PathSink sink;
  float x = 0, y = 0;  // the text's origin on its baseline
  float kx = 1;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** o) override {
    *o = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* b) override { return *b = TRUE, S_OK; }
  HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) override { return *m = {1, 0, 0, 1, 0, 0}, S_OK; }
  HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* p) override { return *p = 1, S_OK; }
  HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT bx, FLOAT, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* r,
                                         const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override {
    sink.x = x + bx * kx, sink.y = y, sink.kx = kx;
    r->fontFace->GetGlyphRunOutline(r->fontEmSize, r->glyphIndices, r->glyphAdvances, r->glyphOffsets, r->glyphCount, r->isSideways,
                                    r->bidiLevel & 1, &sink);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }
};

struct Run {
  wstring text;
  Style st;
  std::vector<string> wraps;  // the <g …> of the tspans around it
  bool absX = false, absY = false;
  float x = 0, y = 0, dx = 0, dy = 0;
  ComPtr<IDWriteTextLayout> layout;
  float w = 0;
};

class Rewriter {
 public:
  explicit Rewriter(const string& s) : toks_(Tokenize(s)) { out_.reserve(s.size() + s.size() / 2); }

  string Go() {
    for (size_t i = 0; i < toks_.size(); i++) {  // the sheets first: they apply to the whole document
      if (toks_[i].kind != Tok::Open || toks_[i].name != "style") continue;
      string css;
      for (i++; i < toks_.size() && !(toks_[i].kind == Tok::Close && toks_[i].name == "style"); i++) {
        std::string_view r = toks_[i].raw;
        if (toks_[i].kind == Tok::CData) css += r.substr(9, r.size() >= 12 ? r.size() - 12 : 0);
        else if (toks_[i].kind == Tok::Text) css += Entities(r);
      }
      ParseCss(css, rules_);
    }
    std::stable_sort(rules_.begin(), rules_.end(), [](const Rule& a, const Rule& b) { return a.spec < b.spec; });
    std::vector<Style> st(1);
    for (size_t i = 0; i < toks_.size(); i++) {
      Tok& t = toks_[i];
      if (t.kind == Tok::Close) {
        if (st.size() > 1) st.pop_back();
        out_ += t.name == "switch" ? "</g>" : t.raw;
        continue;
      }
      if (t.kind != Tok::Open && t.kind != Tok::Self) {
        out_ += t.raw;
        continue;
      }
      if (t.kind == Tok::Open && (t.name == "style" || t.name == "foreignObject")) {
        i = SkipTo(i);
        continue;
      }
      Style s = st.back();
      Resolve(t, s);
      if (t.name == "text") {
        if (t.kind == Tok::Open) i = Text(i, s);
        continue;
      }
      if (t.kind == Tok::Open) st.push_back(s);
      Emit(t, t.name == "switch" ? "g" : t.name, false);
    }
    return std::move(out_);
  }

 private:
  std::vector<Tok> toks_;
  std::vector<Rule> rules_;
  string out_;
  size_t chars_ = 0;
  std::map<string, wstring> families_;

  // the index of the token closing the element opened at i
  size_t SkipTo(size_t i) const {
    int depth = 0;
    for (size_t k = i; k < toks_.size(); k++) {
      if (toks_[k].kind == Tok::Open) depth++;
      else if (toks_[k].kind == Tok::Close && --depth <= 0) return k;
    }
    return toks_.size() - 1;
  }

  // the sheets' rules for an element become attributes; the font properties of attributes and style go to s
  void Resolve(Tok& t, Style& s) {
    Decls css;
    if (!rules_.empty()) {
      const string *cls = Find(t.attrs, "class"), *id = Find(t.attrs, "id");
      for (auto& r : rules_) {
        if (!r.tag.empty() && r.tag != t.name) continue;
        if (!r.id.empty() && (!id || *id != r.id)) continue;
        bool ok = true;
        for (auto& c : r.cls) ok = ok && cls && HasClass(*cls, c);
        if (ok) css.insert(css.end(), r.decls.begin(), r.decls.end());
      }
    }
    for (auto& [k, v] : t.attrs) Apply(s, k, v);
    bool animated = false;
    for (auto& [k, v] : css) animated = animated || k == "animation" || k == "animation-name";
    for (auto& [k, v] : css) {
      Apply(s, k, v);
      if (!Presentation(k)) continue;
      if (animated && (k == "opacity" || k == "stroke-dashoffset" || k == "visibility")) continue;  // (where an entrance animation starts)
      string val = v;
      for (size_t x = 0; (x = val.find('"', x)) != string::npos; x += 6) val.replace(x, 1, "&quot;");
      bool set = false;
      for (auto& a : t.attrs)
        if (a.first == k) a.second = val, set = true;
      if (!set) t.attrs.push_back({k, val});
    }
    if (auto* style = Find(t.attrs, "style"))
      for (auto& [k, v] : ParseDecls(Entities(*style))) Apply(s, k, v);
  }

  static string OpenTag(const Tok& t, std::string_view name, bool text, bool self) {
    string o = "<" + string(name);
    for (auto& [k, v] : t.attrs) {
      if (text && (k == "x" || k == "y" || k == "dx" || k == "dy" || k == "rotate" || k == "textLength" || k == "lengthAdjust" ||
                   k == "xml:space" || k.compare(0, 4, "font") == 0 || k.compare(0, 5, "text-") == 0))
        continue;
      o += " " + k + "=\"" + v + "\"";
    }
    return o + (self ? "/>" : ">");
  }

  void Emit(const Tok& t, std::string_view name, bool text) { out_ += OpenTag(t, name, text, t.kind == Tok::Self); }

  const wstring& Family(const string& list) {
    auto [it, fresh] = families_.try_emplace(list);
    if (!fresh) return it->second;
    ComPtr<IDWriteFontCollection> col;
    gfx::DW()->GetSystemFontCollection(&col, FALSE);
    for (size_t i = 0; i <= list.size() && it->second.empty();) {
      size_t e = std::min(list.find(',', i), list.size());
      std::string_view n = Strip(std::string_view(list).substr(i, e - i));
      i = e + 1;
      if (n.size() >= 2 && (n[0] == '"' || n[0] == '\'')) n = n.substr(1, n.size() - 2);
      if (n.empty()) continue;
      wstring w = Widen(n);
      if (IEq(w, L"sans-serif") || IEq(w, L"Helvetica")) w = L"Arial";
      else if (IEq(w, L"serif")) w = L"Times New Roman";
      else if (IEq(w, L"monospace") || IEq(w, L"ui-monospace")) w = L"Consolas";
      else if (IEq(w, L"system-ui") || IEq(w, L"-apple-system") || IEq(w, L"ui-sans-serif")) w = L"Segoe UI";
      UINT32 idx;
      BOOL found = FALSE;
      if (col && SUCCEEDED(col->FindFamilyName(w.c_str(), &idx, &found)) && found) it->second = w;
    }
    if (it->second.empty()) it->second = L"Arial";
    return it->second;
  }

  // The <text> element opened at token i (its style s): its outlines are written; returns the closing token's index.
  size_t Text(size_t i, const Style& s0) {
    size_t end = SkipTo(i);
    struct Level {
      Style st;
      bool wrap;
    };
    std::vector<Level> lv{{s0, false}};
    std::vector<string> wraps;
    std::vector<Run> runs;
    std::deque<float> xs, ys, dxs, dys;  // positions waiting for the next characters
    auto positions = [&](const Tok& t, const Style& s) {
      auto list = [&](const char* name, std::deque<float>& q) {
        const string* v = Find(t.attrs, name);
        if (!v) return;
        q.clear();
        string one;
        for (char c : *v + " ") {
          if (Space(c) || c == ',') {
            if (!one.empty() && q.size() < 4096) q.push_back(Len(one, s.size));
            one.clear();
          } else one += c;
        }
      };
      list("x", xs), list("y", ys), list("dx", dxs), list("dy", dys);
    };
    positions(toks_[i], s0);
    bool space = true;  // (leading white space goes)
    auto add = [&](const wstring& text, const Style& s) {
      Run r;
      r.text = text, r.st = s, r.wraps = wraps;
      auto take = [](std::deque<float>& q, float& v) {
        if (q.empty()) return false;
        v = q.front();
        q.pop_front();
        return true;
      };
      r.absX = take(xs, r.x), r.absY = take(ys, r.y);
      take(dxs, r.dx), take(dys, r.dy);
      runs.push_back(std::move(r));
    };
    for (size_t k = i + 1; k < end; k++) {
      Tok& t = toks_[k];
      if (t.kind == Tok::Open || t.kind == Tok::Self) {
        if (t.name == "title" || t.name == "desc" || t.name == "animate") {
          if (t.kind == Tok::Open) k = SkipTo(k);
          continue;
        }
        if (t.kind == Tok::Self) continue;
        Style s = lv.back().st;
        Resolve(t, s);
        positions(t, s);
        wraps.push_back(OpenTag(t, "g", true, false));
        lv.push_back({s, true});
      } else if (t.kind == Tok::Close) {
        if (lv.size() > 1) lv.pop_back(), wraps.pop_back();
      } else if (t.kind == Tok::Text || t.kind == Tok::CData) {
        string raw = t.kind == Tok::Text ? Entities(t.raw) : string(t.raw.substr(9, t.raw.size() >= 12 ? t.raw.size() - 12 : 0));
        const Style& s = lv.back().st;
        wstring w;
        for (wchar_t c : Widen(raw)) {
          if (c == L'\n' || c == L'\r' || c == L'\t') c = L' ';
          if (c == L' ' && space && !s.preserve) continue;
          space = c == L' ';
          w += c;
        }
        size_t p = 0;
        while (p < w.size() && std::max({xs.size(), ys.size(), dxs.size(), dys.size()}) > 1) {  // placed one by one
          size_t n = IS_HIGH_SURROGATE(w[p]) && p + 1 < w.size() ? 2 : 1;
          add(w.substr(p, n), s);
          p += n;
        }
        if (p < w.size()) add(w.substr(p), s);
      }
    }
    if (!runs.empty() && !runs.back().st.preserve && !runs.back().text.empty() && runs.back().text.back() == L' ')
      runs.back().text.pop_back();
    Emit(toks_[i], "g", true);
    float total = 0;
    for (auto& r : runs) {
      chars_ += r.text.size();
      if (r.text.empty() || r.st.size <= 0 || chars_ > 200000) continue;
      ComPtr<IDWriteTextFormat> f;
      if (FAILED(gfx::DW()->CreateTextFormat(Family(r.st.family).c_str(), nullptr, (DWRITE_FONT_WEIGHT)r.st.weight,
                                             r.st.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                             r.st.size, L"", &f)))
        continue;
      f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
      if (FAILED(gfx::DW()->CreateTextLayout(r.text.c_str(), (UINT32)r.text.size(), f.Get(), 1e6f, 1e6f, &r.layout))) continue;
      if (r.st.spacing) {
        ComPtr<IDWriteTextLayout1> l1;
        if (SUCCEEDED(r.layout.As(&l1))) l1->SetCharacterSpacing(0, r.st.spacing, 0, {0, (UINT32)r.text.size()});
      }
      DWRITE_TEXT_METRICS m{};
      r.layout->GetMetrics(&m);
      r.w = m.widthIncludingTrailingWhitespace;
      total += r.w;
    }
    float kx = 1;  // textLength of the whole
    if (const string* tl = Find(toks_[i].attrs, "textLength"); tl && total > 0)
      if (float want = Len(*tl, s0.size); want > 0) kx = std::clamp(want / total, 0.2f, 5.f);
    float x = 0, y = 0;
    for (size_t a = 0; a < runs.size();) {
      size_t b = a + 1;
      while (b < runs.size() && !runs[b].absX && !runs[b].absY) b++;
      float w = 0;  // the chunk's: anchored as a whole
      for (size_t k = a; k < b; k++) w += runs[k].w * kx + (k > a ? runs[k].dx : 0);
      if (runs[a].absX) x = runs[a].x;
      if (runs[a].absY) y = runs[a].y;
      x -= runs[a].st.anchor * w / 2;
      for (size_t k = a; k < b; k++) {
        Run& r = runs[k];
        x += r.dx, y += r.dy;
        if (r.layout) {
          OutlineRenderer o;
          o.x = x, o.y = y + r.st.shift * r.st.size, o.kx = kx;
          r.layout->Draw(nullptr, &o, 0, 0);
          if (!o.sink.d.empty()) {
            for (auto& g : r.wraps) out_ += g;
            out_ += "<path d=\"" + o.sink.d + "\"/>";
            for (size_t g = 0; g < r.wraps.size(); g++) out_ += "</g>";
          }
        }
        x += r.w * kx;
      }
      a = b;
    }
    out_ += "</g>";
    return end;
  }
};

}  // namespace

string SvgPrepare(const string& svg) {
  if (svg.find("<text") == string::npos && svg.find("<style") == string::npos && svg.find("<switch") == string::npos) return svg;
  return Rewriter(svg).Go();
}
