#include "mermaid.h"

#include <cmath>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <unordered_map>

#include "mermaid_impl.h"
#include "textio.h"

namespace mermaid {

// ================================================================ text helpers
[[noreturn]] void Throw(int line, const wstring& m) {
  throw Fail{line > 0 ? Format(L"Mermaid 语法错误: 行 %d: ", line) + m : m};
}

bool Sp(wchar_t c) { return c == ' ' || c == '\t' || c == '\r' || c == 0xA0 || c == 0x3000 || c == 0xFEFF; }
wstring TrimW(std::wstring_view s) {
  size_t a = 0, b = s.size();
  while (a < b && Sp(s[a])) a++;
  while (b > a && Sp(s[b - 1])) b--;
  return wstring(s.substr(a, b - a));
}
wstring LowerW(wstring s) {
  for (auto& c : s)
    if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
  return s;
}
bool AsciiAlnum(wchar_t c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
// s starts with keyword w, then the end or a space (or one of the extra characters)
bool Kw(std::wstring_view s, std::wstring_view w, const wchar_t* also) {
  if (s.size() < w.size() || s.substr(0, w.size()) != w) return false;
  return s.size() == w.size() || Sp(s[w.size()]) || wcschr(also, s[w.size()]) && s[w.size()];
}
bool KwI(std::wstring_view s, std::wstring_view w) {
  if (s.size() < w.size()) return false;
  for (size_t i = 0; i < w.size(); i++)
    if (towlower(s[i]) != w[i]) return false;
  return s.size() == w.size() || Sp(s[w.size()]);
}

wstring DecodeEntity(std::wstring_view name) {  // name without & / # and ;
  static const struct {
    const wchar_t* n;
    wchar_t c;
  } named[] = {{L"amp", L'&'},  {L"lt", L'<'},     {L"gt", L'>'},       {L"quot", L'"'},    {L"apos", L'\''},
               {L"nbsp", 0xA0}, {L"copy", 0xA9},   {L"hellip", 0x2026}, {L"mdash", 0x2014}, {L"ndash", 0x2013},
               {L"rarr", 0x2192}, {L"larr", 0x2190}, {L"times", 0xD7}, {L"middot", 0xB7}, {L"semi", L';'},
               {L"colon", L':'}, {L"num", L'#'},    {L"lpar", L'('},     {L"rpar", L')'},    {L"vert", L'|'}};
  for (auto& n : named)
    if (name == n.n) return wstring(1, n.c);
  if (name.size() >= 2 && name[0] == '#') name.remove_prefix(1);
  if (name.empty()) return {};
  uint32_t cp = 0;
  bool hex = name[0] == 'x' || name[0] == 'X';
  size_t i = hex ? 1 : 0;
  if (i >= name.size()) return {};
  for (; i < name.size(); i++) {
    wchar_t c = name[i];
    int d = c >= '0' && c <= '9' ? c - '0' : hex && c >= 'a' && c <= 'f' ? c - 'a' + 10 : hex && c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    if (d < 0) return {};
    cp = cp * (hex ? 16 : 10) + d;
    if (cp > 0x10FFFF) return {};
  }
  if (cp == 0) return {};
  if (cp > 0xFFFF) {
    wstring s;
    s += (wchar_t)(0xD800 + ((cp - 0x10000) >> 10));
    s += (wchar_t)(0xDC00 + ((cp - 0x10000) & 0x3FF));
    return s;
  }
  return wstring(1, (wchar_t)cp);
}

// Label text as shown: quotes and markdown-string backticks dropped, <br> / \n as line breaks, other tags removed,
// entities (&amp; and Mermaid's #quot; / #35;) decoded, Font Awesome icons dropped, lines trimmed.
wstring CleanLabel(wstring s) {
  s = TrimW(s);
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);
  if (s.size() >= 2 && s.front() == '`' && s.back() == '`') s = s.substr(1, s.size() - 2);
  if (s.size() > kMaxLabel) s = s.substr(0, kMaxLabel) + L"…";
  wstring out;
  for (size_t i = 0; i < s.size(); i++) {
    wchar_t c = s[i];
    if (c == '<') {
      size_t j = s.find('>', i);
      if (j != wstring::npos && j - i < 80) {
        wstring tag = LowerW(TrimW(std::wstring_view(s).substr(i + 1, j - i - 1)));
        if (tag.rfind(L"br", 0) == 0 && (tag.size() == 2 || tag[2] == '/' || Sp(tag[2]))) {
          out += '\n';
          i = j;
          continue;
        }
        if (!tag.empty() && ((tag[0] >= 'a' && tag[0] <= 'z') || tag[0] == '/')) {
          i = j;
          continue;
        }
      }
    } else if (c == '\\' && i + 1 < s.size() && s[i + 1] == 'n') {
      out += '\n';
      i++;
      continue;
    } else if (c == '&' || c == '#') {
      size_t j = s.find(';', i);
      if (j != wstring::npos && j - i > 1 && j - i < 12) {
        wstring e = DecodeEntity(std::wstring_view(s).substr(i + 1, j - i - 1));
        if (!e.empty()) {
          out += e;
          i = j;
          continue;
        }
      }
    } else if ((c == 'f' && s.compare(i, 6, L"fa:fa-") == 0) || (c == 'f' && s.compare(i, 6, L"fab:fa") == 0)) {
      while (i < s.size() && !Sp(s[i])) i++;
      continue;
    } else if (c == '*' && i + 1 < s.size() && s[i + 1] == '*') {
      i++;
      continue;
    }
    out += c;
  }
  // trim each line
  wstring r;
  size_t a = 0;
  while (true) {
    size_t b = out.find('\n', a);
    wstring line = TrimW(std::wstring_view(out).substr(a, b == wstring::npos ? wstring::npos : b - a));
    if (!r.empty() || a) r += '\n';
    r += line;
    if (b == wstring::npos) break;
    a = b + 1;
  }
  while (!r.empty() && r.back() == '\n') r.pop_back();
  while (!r.empty() && r.front() == '\n') r.erase(0, 1);
  return r;
}

// ================================================================ colours and styles
bool ParseColor(wstring v, uint32_t& argb) {
  v = LowerW(TrimW(v));
  if (v.empty()) return false;
  auto hexv = [](wchar_t c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
  if (v[0] == '#') {
    std::vector<int> h;
    for (size_t i = 1; i < v.size(); i++) {
      int d = hexv(v[i]);
      if (d < 0) return false;
      h.push_back(d);
    }
    if (h.size() == 3 || h.size() == 4) {
      uint32_t r = h[0] * 17, g = h[1] * 17, b = h[2] * 17, a = h.size() == 4 ? h[3] * 17 : 255;
      argb = (a << 24) | (r << 16) | (g << 8) | b;
      return a > 0;
    }
    if (h.size() == 6 || h.size() == 8) {
      uint32_t r = h[0] * 16 + h[1], g = h[2] * 16 + h[3], b = h[4] * 16 + h[5], a = h.size() == 8 ? h[6] * 16 + h[7] : 255;
      argb = (a << 24) | (r << 16) | (g << 8) | b;
      return a > 0;
    }
    return false;
  }
  if (v.rfind(L"rgb", 0) == 0) {
    size_t a = v.find('('), b = v.find(')');
    if (a == wstring::npos || b == wstring::npos || b < a) return false;
    float c[4] = {0, 0, 0, 1};
    int n = 0;
    for (auto& part : Split(v.substr(a + 1, b - a - 1), L',')) {
      if (n >= 4) break;
      wstring t = TrimW(part);
      if (t.empty()) return false;
      float f = (float)_wtof(t.c_str());
      if (t.back() == '%') f = f * (n < 3 ? 2.55f : 0.01f);
      c[n++] = f;
    }
    if (n < 3) return false;
    auto cl = [](float f) { return (uint32_t)std::clamp(f, 0.f, 255.f); };
    uint32_t al = (uint32_t)std::clamp(c[3] * 255.f, 0.f, 255.f);
    if (!al) return false;
    argb = (al << 24) | (cl(c[0]) << 16) | (cl(c[1]) << 8) | cl(c[2]);
    return true;
  }
  static const struct {
    const wchar_t* n;
    uint32_t c;
  } named[] = {{L"white", 0xFFFFFF},     {L"black", 0x000000},      {L"red", 0xFF0000},       {L"green", 0x008000},
               {L"blue", 0x0000FF},      {L"yellow", 0xFFFF00},     {L"orange", 0xFFA500},    {L"purple", 0x800080},
               {L"gray", 0x808080},      {L"grey", 0x808080},       {L"pink", 0xFFC0CB},      {L"brown", 0xA52A2A},
               {L"cyan", 0x00FFFF},      {L"aqua", 0x00FFFF},       {L"magenta", 0xFF00FF},   {L"fuchsia", 0xFF00FF},
               {L"lime", 0x00FF00},      {L"navy", 0x000080},       {L"teal", 0x008080},      {L"olive", 0x808000},
               {L"maroon", 0x800000},    {L"silver", 0xC0C0C0},     {L"gold", 0xFFD700},      {L"lightblue", 0xADD8E6},
               {L"lightgreen", 0x90EE90}, {L"lightgray", 0xD3D3D3}, {L"lightgrey", 0xD3D3D3}, {L"lightyellow", 0xFFFFE0},
               {L"lightpink", 0xFFB6C1}, {L"darkblue", 0x00008B},  {L"darkgreen", 0x006400}, {L"darkred", 0x8B0000},
               {L"darkgray", 0xA9A9A9},  {L"darkgrey", 0xA9A9A9},  {L"darkorange", 0xFF8C00}, {L"skyblue", 0x87CEEB},
               {L"steelblue", 0x4682B4}, {L"salmon", 0xFA8072},    {L"coral", 0xFF7F50},     {L"tomato", 0xFF6347},
               {L"violet", 0xEE82EE},    {L"indigo", 0x4B0082},    {L"beige", 0xF5F5DC},     {L"ivory", 0xFFFFF0},
               {L"lavender", 0xE6E6FA},  {L"khaki", 0xF0E68C},     {L"crimson", 0xDC143C},   {L"turquoise", 0x40E0D0},
               {L"aliceblue", 0xF0F8FF}, {L"honeydew", 0xF0FFF0},  {L"mintcream", 0xF5FFFA}, {L"whitesmoke", 0xF5F5F5},
               {L"lightcyan", 0xE0FFFF}, {L"wheat", 0xF5DEB3},     {L"tan", 0xD2B48C},       {L"chocolate", 0xD2691E}};
  for (auto& n : named)
    if (v == n.n) return argb = 0xFF000000 | n.c, true;
  return false;
}


// "fill:#f9f,stroke:#333,stroke-width:4px,color:#fff,stroke-dasharray: 5 5" (unknown keys ignored)
StyleSpec ParseStyle(const wstring& s) {
  StyleSpec st;
  std::vector<wstring> parts;
  int depth = 0;
  wstring cur;
  for (wchar_t c : s) {
    if (c == '(') depth++;
    if (c == ')') depth = std::max(0, depth - 1);
    if ((c == ',' || c == ';') && !depth) {
      parts.push_back(cur);
      cur.clear();
    } else cur += c;
  }
  parts.push_back(cur);
  for (auto& p : parts) {
    size_t c = p.find(':');
    if (c == wstring::npos) continue;
    wstring k = LowerW(TrimW(p.substr(0, c))), v = TrimW(p.substr(c + 1));
    if (!v.empty() && v.back() == '!') v.pop_back();  // "!important"
    if (v.size() > 10 && LowerW(v).find(L"!important") != wstring::npos) v = TrimW(v.substr(0, LowerW(v).find(L"!important")));
    uint32_t col;
    if (k == L"fill" || k == L"background" || k == L"background-color") {
      if (ParseColor(v, col)) st.fill = col;
    } else if (k == L"stroke" || k == L"border-color") {
      if (ParseColor(v, col)) st.stroke = col;
    } else if (k == L"color") {
      if (ParseColor(v, col)) st.color = col;
    } else if (k == L"stroke-width") {
      float f = (float)_wtof(v.c_str());
      if (f >= 0) st.strokeW = std::min(f, 8.f);
    } else if (k == L"stroke-dasharray") {
      st.dash = TrimW(v).empty() || v == L"0" || v == L"none" ? 0 : 1;
    }
  }
  return st;
}

float Luma(uint32_t argb) {
  return (0.299f * ((argb >> 16) & 255) + 0.587f * ((argb >> 8) & 255) + 0.114f * (argb & 255)) / 255.f;
}

// ================================================================ text measuring

// Items
void AddText(Diagram& d, int label, float cx, float cy) {
  if (label < 0) return;
  const Label& l = d.labels[label];
  Item it;
  it.kind = Item::Text;
  it.fillRole = NodeText;
  it.label = label;
  it.r = {cx - l.lw / 2, cy - l.h / 2, cx + l.lw / 2, cy + l.h / 2};
  d.items.push_back(std::move(it));
  d.texts.push_back({cx - l.w / 2, cy - l.h / 2, cx + l.w / 2, cy + l.h / 2});
}
void AddTextLeft(Diagram& d, int label, float x, float cy) {
  if (label < 0) return;
  const Label& l = d.labels[label];
  Item it;
  it.kind = Item::Text;
  it.fillRole = NodeText;
  it.label = label;
  it.leftAlign = true;
  it.r = {x, cy - l.h / 2, x + l.lw, cy + l.h / 2};
  d.items.push_back(std::move(it));
  d.texts.push_back({x, cy - l.h / 2, x + l.w, cy + l.h / 2});
}
Item& AddShape(Diagram& d, uint8_t shape, D2D1_RECT_F r, uint8_t fillRole, uint8_t strokeRole, float sw) {
  Item it;
  it.kind = Item::Shape;
  it.shape = shape;
  it.r = r;
  it.fillRole = fillRole;
  it.strokeRole = strokeRole;
  it.sw = sw;
  d.items.push_back(std::move(it));
  return d.items.back();
}
Item& AddLine(Diagram& d, std::vector<D2D1_POINT_2F> pts, uint8_t role, float sw, uint8_t dash) {
  Item it;
  it.kind = Item::Line;
  it.pts = std::move(pts);
  it.strokeRole = role;
  it.sw = sw;
  it.dash = dash;
  d.items.push_back(std::move(it));
  return d.items.back();
}

// Arrow heads at the end of a polyline (which is shortened so its stroke stays behind the head).
float Dist(D2D1_POINT_2F a, D2D1_POINT_2F b) { return std::hypot(b.x - a.x, b.y - a.y); }
void Shorten(std::vector<D2D1_POINT_2F>& p, float len, bool atStart) {
  if (p.size() < 2 || len <= 0) return;
  if (atStart) std::reverse(p.begin(), p.end());
  float left = len;
  while (p.size() >= 2) {
    float d = Dist(p[p.size() - 2], p.back());
    if (d > left + 0.01f) {
      float t = (d - left) / d;
      D2D1_POINT_2F a = p[p.size() - 2];
      p.back() = {a.x + (p.back().x - a.x) * t, a.y + (p.back().y - a.y) * t};
      break;
    }
    left -= d;
    if (p.size() == 2) {  // (shorter than the head: keep a stub)
      break;
    }
    p.pop_back();
  }
  if (atStart) std::reverse(p.begin(), p.end());
}
// Head at tip, pointing along dir (unit), size k.
void AddHead(Diagram& d, uint8_t head, D2D1_POINT_2F tip, D2D1_POINT_2F dir, float k, uint8_t role, uint32_t custom,
             float sw) {
  D2D1_POINT_2F n{-dir.y, dir.x};
  if (head == H_Arrow) {
    float L = 9 * k, W = 4.2f * k;
    Item it;
    it.kind = Item::Polygon;
    it.strokeRole = role;
    it.stroke = custom;
    it.pts = {tip, {tip.x - dir.x * L + n.x * W, tip.y - dir.y * L + n.y * W}, {tip.x - dir.x * L - n.x * W, tip.y - dir.y * L - n.y * W}};
    d.items.push_back(std::move(it));
  } else if (head == H_Open) {
    float L = 9 * k, W = 4.5f * k;
    AddLine(d, {{tip.x - dir.x * L + n.x * W, tip.y - dir.y * L + n.y * W}, tip, {tip.x - dir.x * L - n.x * W, tip.y - dir.y * L - n.y * W}}, role, sw)
        .stroke = custom;
  } else if (head == H_Cross) {
    float c = 4.5f * k;
    D2D1_POINT_2F m{tip.x - dir.x * c, tip.y - dir.y * c};
    float a = c * 0.9f;
    AddLine(d, {{m.x - dir.x * a - n.x * a, m.y - dir.y * a - n.y * a}, {m.x + dir.x * a + n.x * a, m.y + dir.y * a + n.y * a}}, role, sw * 1.2f)
        .stroke = custom;
    AddLine(d, {{m.x - dir.x * a + n.x * a, m.y - dir.y * a + n.y * a}, {m.x + dir.x * a - n.x * a, m.y + dir.y * a - n.y * a}}, role, sw * 1.2f)
        .stroke = custom;
  } else if (head == H_Circle) {
    float r = 4 * k;
    D2D1_POINT_2F c{tip.x - dir.x * r, tip.y - dir.y * r};
    Item& it = AddShape(d, S_Ellipse, {c.x - r, c.y - r, c.x + r, c.y + r}, EdgeLine, EdgeLine, sw);
    it.fill = custom;
    it.stroke = custom;
  } else if (head >= H_Triangle) {
    // UML and crow's foot ends; P(a, b): a back along the line, b across it
    auto P = [&](float a, float b) { return D2D1_POINT_2F{tip.x - dir.x * a + n.x * b, tip.y - dir.y * a + n.y * b}; };
    auto line = [&](std::vector<D2D1_POINT_2F> pts) { AddLine(d, std::move(pts), role, sw).stroke = custom; };
    auto ring = [&](float at, float r) {
      D2D1_POINT_2F c = P(at, 0);
      Item& it = AddShape(d, S_Ellipse, {c.x - r, c.y - r, c.x + r, c.y + r}, role, role, sw);
      it.noFill = true;
      it.stroke = custom;
    };
    const float W = 7 * k;
    switch (head) {
      case H_Triangle: line({tip, P(13 * k, W), P(13 * k, -W), tip}); break;
      case H_Diamond: {
        Item it;
        it.kind = Item::Polygon;
        it.strokeRole = role;
        it.stroke = custom;
        it.pts = {tip, P(8 * k, 5.5f * k), P(16 * k, 0), P(8 * k, -5.5f * k)};
        d.items.push_back(std::move(it));
        break;
      }
      case H_DiamondO: line({tip, P(8 * k, 5.5f * k), P(16 * k, 0), P(8 * k, -5.5f * k), tip}); break;
      case H_Lollipop: ring(5 * k, 5 * k); break;
      case H_One:
        line({P(7 * k, -W), P(7 * k, W)});
        line({P(12 * k, -W), P(12 * k, W)});
        break;
      case H_ZeroOne:
        line({P(7 * k, -W), P(7 * k, W)});
        line({tip, P(12.5f * k, 0)});
        ring(17 * k, 4.5f * k);
        break;
      case H_OneMany:
        line({P(0, -W), P(12 * k, 0), P(0, W)});
        line({P(16 * k, -W), P(16 * k, W)});
        break;
      case H_ZeroMany:
        line({P(0, -W), P(12 * k, 0), P(0, W)});
        line({tip, P(15.5f * k, 0)});
        ring(20 * k, 4.5f * k);
        break;
      default: break;
    }
  }
}
float HeadLen(uint8_t head, float k) {
  switch (head) {
    case H_Arrow: return 8 * k;
    case H_Circle: return 7.5f * k;
    case H_Cross: return 4 * k;
    case H_Open: return 0.5f * k;
    case H_Triangle: return 13 * k;
    case H_Diamond:
    case H_DiamondO: return 16 * k;
    case H_Lollipop: return 10 * k;
    case H_ZeroOne: return 21.5f * k;
    case H_ZeroMany: return 24.5f * k;
    default: return 0;
  }
}
D2D1_POINT_2F Dir(D2D1_POINT_2F a, D2D1_POINT_2F b) {
  float L = Dist(a, b);
  if (L < 1e-4f) return {0, 1};
  return {(b.x - a.x) / L, (b.y - a.y) / L};
}
// A polyline with heads: the stroke is cut back under them.
void AddEdgeLine(Diagram& d, std::vector<D2D1_POINT_2F> p, uint8_t headEnd, uint8_t headStart, float k, float sw,
                 uint8_t dash, uint8_t role, uint32_t custom) {
  if (p.size() < 2) return;
  // the heads' directions, from a point a little way back along the line (the last segment may be tiny)
  auto dirAt = [&](bool end) {
    D2D1_POINT_2F tip = end ? p.back() : p.front();
    float need = 6 * k;
    for (size_t i = 1; i < p.size(); i++) {
      D2D1_POINT_2F q = end ? p[p.size() - 1 - i] : p[i];
      if (Dist(q, tip) >= need || i == p.size() - 1) return Dir(q, tip);
    }
    return D2D1_POINT_2F{0, 1};
  };
  D2D1_POINT_2F de = dirAt(true), ds = dirAt(false), tipE = p.back(), tipS = p.front();
  Shorten(p, HeadLen(headEnd, k), false);
  Shorten(p, HeadLen(headStart, k), true);
  AddLine(d, std::move(p), role, sw, dash).stroke = custom;
  if (headEnd) AddHead(d, headEnd, tipE, de, k, role, custom, sw);
  if (headStart) AddHead(d, headStart, tipS, ds, k, role, custom, sw);
}

// ================================================================ network simplex
// Ranks x for a DAG with constraints x[w] - x[v] >= minlen per edge, minimising sum weight * (x[w] - x[v])
// (Gansner et al.; as in dagre). Each connected part is ranked separately, from 0. Bounded by maxIter exchanges
// and a deadline: the result is feasible whenever it stops. False: the graph has a cycle.
struct NsEdge {
  int v, w, minlen, weight;
};

bool NetworkSimplex(int n, std::vector<NsEdge> in, std::vector<int>& rank, int maxIter, uint64_t deadline,
                    int* iterations = nullptr) {
  rank.assign(n, 0);
  if (iterations) *iterations = 0;
  // merge parallel edges, drop loops
  std::unordered_map<int64_t, int> pair;
  std::vector<NsEdge> E;
  for (auto& e : in) {
    if (e.v == e.w || e.v < 0 || e.w < 0 || e.v >= n || e.w >= n) continue;
    int64_t key = (int64_t)e.v * n + e.w;
    auto it = pair.find(key);
    if (it == pair.end()) {
      pair[key] = (int)E.size();
      E.push_back(e);
    } else {
      E[it->second].weight += e.weight;
      E[it->second].minlen = std::max(E[it->second].minlen, e.minlen);
    }
  }
  in.clear();
  int m = (int)E.size();
  std::vector<std::vector<int>> inc(n), outs(n);
  std::vector<int> indeg(n, 0);
  for (int i = 0; i < m; i++) {
    inc[E[i].v].push_back(i);
    inc[E[i].w].push_back(i);
    outs[E[i].v].push_back(i);
    indeg[E[i].w]++;
  }
  // topological order (Kahn); longest-path initial ranks (sinks at 0)
  std::vector<int> topo;
  topo.reserve(n);
  for (int v = 0; v < n; v++)
    if (!indeg[v]) topo.push_back(v);
  for (size_t i = 0; i < topo.size(); i++)
    for (int e : outs[topo[i]])
      if (--indeg[E[e].w] == 0) topo.push_back(E[e].w);
  if ((int)topo.size() != n) return false;
  for (int i = n - 1; i >= 0; i--) {
    int v = topo[i];
    bool any = false;
    int r = 0;
    for (int e : outs[v]) {
      int c = rank[E[e].w] - E[e].minlen;
      r = any ? std::min(r, c) : c;
      any = true;
    }
    rank[v] = any ? r : 0;
  }
  // connected parts
  std::vector<int> comp(n, -1);
  int ncomp = 0;
  {
    std::vector<int> st;
    for (int s = 0; s < n; s++) {
      if (comp[s] >= 0) continue;
      comp[s] = ncomp;
      st.push_back(s);
      while (!st.empty()) {
        int v = st.back();
        st.pop_back();
        for (int e : inc[v]) {
          int o = E[e].v == v ? E[e].w : E[e].v;
          if (comp[o] < 0) comp[o] = ncomp, st.push_back(o);
        }
      }
      ncomp++;
    }
  }
  auto slack = [&](int e) { return rank[E[e].w] - rank[E[e].v] - E[e].minlen; };
  std::vector<char> inTree(n, 0), treeEdge(m, 0);
  std::vector<int> parent(n, -1), pedge(n, -1), low(n, 0), lim(n, 0), cut(n, 0);
  std::vector<std::vector<int>> members(ncomp);
  for (int v = 0; v < n; v++) members[comp[v]].push_back(v);
  int iter = 0;
  for (int c = 0; c < ncomp; c++) {
    auto& vs = members[c];
    if (vs.size() < 2) continue;
    // feasible tight tree
    int root = vs[0];
    inTree[root] = 1;
    size_t cnt = 1;
    std::vector<int> tree{root};
    auto tighten = [&] {
      std::vector<int> st(tree.begin(), tree.end());
      while (!st.empty()) {
        int v = st.back();
        st.pop_back();
        for (int e : inc[v]) {
          int o = E[e].v == v ? E[e].w : E[e].v;
          if (!inTree[o] && slack(e) == 0) {
            inTree[o] = 1;
            treeEdge[e] = 1;
            tree.push_back(o);
            st.push_back(o);
            cnt++;
          }
        }
      }
    };
    tighten();
    while (cnt < vs.size()) {
      int best = -1, bs = 0;
      for (int v : tree)
        for (int e : inc[v]) {
          if (inTree[E[e].v] == inTree[E[e].w]) continue;
          int s = slack(e);
          if (best < 0 || s < bs) best = e, bs = s;
        }
      if (best < 0) break;
      int delta = inTree[E[best].v] ? bs : -bs;
      for (int v : tree) rank[v] += delta;
      tighten();
      if (NowMs() > deadline + 400) break;  // (pathological: give up improving; ranks stay feasible)
    }
    if (cnt < vs.size()) continue;
    // low / lim / parent, cut values; then exchange edges with negative cut values
    std::vector<int> post, pre;
    auto lowLim = [&] {
      post.clear();
      pre.clear();
      int next = 1;
      std::vector<std::pair<int, size_t>> st;
      parent[root] = -1;
      pedge[root] = -1;
      st.push_back({root, 0});
      low[root] = next;
      pre.push_back(root);
      while (!st.empty()) {
        auto& [v, i] = st.back();
        if (i < inc[v].size()) {
          int e = inc[v][i++];
          if (!treeEdge[e] || e == pedge[v]) continue;
          int o = E[e].v == v ? E[e].w : E[e].v;
          parent[o] = v;
          pedge[o] = e;
          low[o] = next;
          pre.push_back(o);
          st.push_back({o, 0});
        } else {
          lim[v] = next++;
          post.push_back(v);
          st.pop_back();
        }
      }
    };
    auto cutValues = [&] {
      for (int ch : post) {
        if (ch == root) continue;
        int e0 = pedge[ch];
        bool childIsTail = E[e0].v == ch;
        int cv = E[e0].weight;
        for (int e : inc[ch]) {
          if (e == e0) continue;
          bool isOut = E[e].v == ch;
          int other = isOut ? E[e].w : E[e].v;
          bool toHead = isOut == childIsTail;
          cv += toHead ? E[e].weight : -E[e].weight;
          if (treeEdge[e]) cv += toHead ? -cut[other] : cut[other];
        }
        cut[ch] = cv;
      }
    };
    auto updateRanks = [&] {
      for (int v : pre) {
        if (v == root) continue;
        int e = pedge[v];
        rank[v] = E[e].v == v ? rank[parent[v]] - E[e].minlen : rank[parent[v]] + E[e].minlen;
      }
    };
    lowLim();
    cutValues();
    std::vector<int> compEdges;
    for (int v : vs)
      for (int e : outs[v]) compEdges.push_back(e);
    size_t scan = 0;
    while (iter < maxIter) {
      int leave = -1;
      for (size_t k = 0; k < vs.size(); k++) {
        int v = vs[(scan + k) % vs.size()];
        if (v != root && cut[v] < 0) {
          leave = v;
          scan = (scan + k + 1) % vs.size();
          break;
        }
      }
      if (leave < 0) break;
      if ((iter & 15) == 15 && NowMs() > deadline) break;
      int e0 = pedge[leave];
      int V = E[e0].v, W = E[e0].w;
      int tail = V;
      bool flip = false;
      if (lim[V] > lim[W]) tail = W, flip = true;
      auto desc = [&](int x) { return low[tail] <= lim[x] && lim[x] <= lim[tail]; };
      int enter = -1, es = 0;
      for (int e : compEdges) {
        if (flip == desc(E[e].v) && flip != desc(E[e].w)) {
          int s = slack(e);
          if (enter < 0 || s < es) enter = e, es = s;
        }
      }
      if (enter < 0) break;
      treeEdge[e0] = 0;
      treeEdge[enter] = 1;
      lowLim();
      cutValues();
      updateRanks();
      iter++;
    }
  }
  if (iterations) *iterations = iter;
  // normalise each part to start at 0
  std::vector<int> mn(ncomp, INT_MAX);
  for (int v = 0; v < n; v++) mn[comp[v]] = std::min(mn[comp[v]], rank[v]);
  for (int v = 0; v < n; v++) rank[v] -= mn[comp[v]];
  return true;
}

// ================================================================ flowchart: parsing
namespace {

int ParseDir(const wstring& d) {
  wstring u = d;
  for (auto& c : u) c = towupper(c);
  if (u == L"BT") return 1;
  if (u == L"LR" || u == L">") return 2;
  if (u == L"RL" || u == L"<") return 3;
  return 0;  // TB / TD / v / ^
}

bool IdChar(wchar_t c) { return AsciiAlnum(c) || c == '_' || (c >= 0x80 && !Sp(c) && c != 0x3000); }

struct FlowParser {
  Flow& f;
  std::vector<int> stack;  // open subgraphs
  int line = 0;
  const wstring* s = nullptr;
  size_t p = 0;
  int autoId = 0;

  explicit FlowParser(Flow& fl) : f(fl) {}
  [[noreturn]] void Err(const wstring& m) { Throw(line, m); }
  void Ws() {
    while (p < s->size() && Sp((*s)[p])) p++;
  }
  bool At(const wchar_t* t) const { return s->compare(p, wcslen(t), t) == 0; }
  wchar_t C(size_t o = 0) const { return p + o < s->size() ? (*s)[p + o] : 0; }

  int Node(const wstring& id) {
    auto it = f.byId.find(id);
    if (it != f.byId.end()) return it->second;
    if ((int)f.nodes.size() >= kMaxNodes) throw Fail{Format(L"图太大: 节点超过 %d 个", kMaxNodes)};
    FNode n;
    n.id = id;
    f.nodes.push_back(std::move(n));
    f.byId[id] = (int)f.nodes.size() - 1;
    return (int)f.nodes.size() - 1;
  }
  bool IsAncestor(int anc, int c) const {
    for (int x = c; x >= 0; x = f.clusters[x].parent)
      if (x == anc) return true;
    return false;
  }
  void Mention(int n) {
    if (stack.empty()) return;
    int c = stack.back();
    FNode& nd = f.nodes[n];
    if (nd.cluster < 0 || (nd.cluster != c && IsAncestor(nd.cluster, c))) nd.cluster = c;
  }

  wstring ReadId() {
    size_t a = p;
    while (p < s->size()) {
      wchar_t c = (*s)[p];
      if (IdChar(c)) p++;
      else if ((c == '-' || c == '.') && p > a && p + 1 < s->size() && IdChar((*s)[p + 1]) &&
               !(c == '-' && ((*s)[p + 1] == 'x' || (*s)[p + 1] == 'o') && (p + 2 >= s->size() || !IdChar((*s)[p + 2]))))
        p++;
      else break;
    }
    return s->substr(a, p - a);
  }

  // Label text up to the closing delimiter (quoted, or nesting-aware for a one-character closer).
  wstring ReadLabel(const wchar_t* close, const wchar_t* close2 = nullptr, bool* second = nullptr) {
    Ws();
    if (C() == '"') {
      size_t q = s->find('"', p + 1);
      if (q == wstring::npos) Err(L"引号未闭合");
      wstring t = s->substr(p + 1, q - p - 1);
      p = q + 1;
      Ws();
      if (At(close)) {
        p += wcslen(close);
        if (second) *second = false;
        return L"\"" + t + L"\"";
      }
      if (close2 && At(close2)) {
        p += wcslen(close2);
        if (second) *second = true;
        return L"\"" + t + L"\"";
      }
      Err(Format(L"节点文字后缺少 \"%s\"", close));
    }
    size_t L1 = wcslen(close);
    wchar_t open = L1 == 1 ? (close[0] == ']' ? '[' : close[0] == ')' ? '(' : close[0] == '}' ? '{' : 0) : 0;
    int depth = 0;
    for (size_t q = p; q < s->size(); q++) {
      wchar_t c = (*s)[q];
      if (open && c == open) {
        depth++;
        continue;
      }
      if (s->compare(q, L1, close) == 0) {
        if (depth > 0 && open) {
          depth--;
          continue;
        }
        wstring t = s->substr(p, q - p);
        p = q + L1;
        if (second) *second = false;
        return t;
      }
      if (close2 && s->compare(q, wcslen(close2), close2) == 0) {
        wstring t = s->substr(p, q - p);
        p = q + wcslen(close2);
        if (second) *second = true;
        return t;
      }
    }
    Err(Format(L"缺少 \"%s\"", close));
  }

  void ApplyShapeAttrs(FNode& n, const wstring& body) {  // A@{ shape: diam, label: "text" }
    for (auto& kv : Split(body, L',')) {
      size_t c = kv.find(':');
      if (c == wstring::npos) continue;
      wstring k = LowerW(TrimW(kv.substr(0, c))), v = TrimW(kv.substr(c + 1));
      if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) v = v.substr(1, v.size() - 2);
      if (k == L"label") n.text = v, n.labeled = true;
      else if (k == L"shape") {
        v = LowerW(v);
        static const struct {
          const wchar_t* n;
          uint8_t s;
        } shapes[] = {{L"rect", S_Rect}, {L"rounded", S_Round}, {L"stadium", S_Stadium}, {L"pill", S_Stadium},
                      {L"subproc", S_Sub}, {L"fr-rect", S_Sub}, {L"subprocess", S_Sub}, {L"cyl", S_Cyl},
                      {L"db", S_Cyl}, {L"database", S_Cyl}, {L"cylinder", S_Cyl}, {L"circle", S_Circle},
                      {L"circ", S_Circle}, {L"dbl-circ", S_DCircle}, {L"double-circle", S_DCircle},
                      {L"diam", S_Diamond}, {L"diamond", S_Diamond}, {L"decision", S_Diamond}, {L"question", S_Diamond},
                      {L"hex", S_Hex}, {L"hexagon", S_Hex}, {L"prepare", S_Hex}, {L"lean-r", S_LeanR},
                      {L"lean-l", S_LeanL}, {L"trap-b", S_Trap}, {L"trap-t", S_TrapAlt}, {L"flag", S_Flag},
                      {L"odd", S_Flag}, {L"event", S_Round}, {L"terminal", S_Stadium}, {L"start", S_Circle},
                      {L"stop", S_DCircle}, {L"process", S_Rect}, {L"proc", S_Rect}, {L"doc", S_Rect}};
        for (auto& sh : shapes)
          if (v == sh.n) n.shape = sh.s;
      }
    }
  }

  // id [shape label] [:::class]
  int ParseNode() {
    Ws();
    wstring id = ReadId();
    if (id.empty()) return -1;
    int n = Node(id);
    Mention(n);
    size_t save = p;
    Ws();
    struct Op {
      const wchar_t *open, *close, *close2;
      uint8_t shape, shape2;
    };
    static const Op ops[] = {{L"(((", L")))", nullptr, S_DCircle, 0}, {L"((", L"))", nullptr, S_Circle, 0},
                             {L"([", L"])", nullptr, S_Stadium, 0},   {L"[[", L"]]", nullptr, S_Sub, 0},
                             {L"[(", L")]", nullptr, S_Cyl, 0},       {L"[/", L"/]", L"\\]", S_LeanR, S_Trap},
                             {L"[\\", L"\\]", L"/]", S_LeanL, S_TrapAlt}, {L"{{", L"}}", nullptr, S_Hex, 0},
                             {L"(", L")", nullptr, S_Round, 0},       {L"[", L"]", nullptr, S_Rect, 0},
                             {L"{", L"}", nullptr, S_Diamond, 0},     {L">", L"]", nullptr, S_Flag, 0}};
    bool shaped = false;
    if (At(L"@{")) {
      size_t q = s->find('}', p);
      if (q == wstring::npos) Err(L"\"@{\" 未闭合");
      ApplyShapeAttrs(f.nodes[n], s->substr(p + 2, q - p - 2));
      p = q + 1;
      shaped = true;
    } else {
      for (auto& op : ops) {
        if (!At(op.open)) continue;
        // ">" right after an id that is followed by a link is not a flag shape (A-->B has no space; "A >x]" is rare)
        p += wcslen(op.open);
        bool second = false;
        wstring t = ReadLabel(op.close, op.close2, &second);
        FNode& nd = f.nodes[n];
        nd.text = t;
        nd.labeled = true;
        nd.shape = second ? op.shape2 : op.shape;
        shaped = true;
        break;
      }
    }
    if (!shaped) p = save;
    if (At(L":::")) {
      p += 3;
      wstring c = ReadId();
      if (c.empty()) Err(L"\":::\" 后缺少样式类名");
      f.nodes[n].classes.push_back(c);
    }
    if (!shaped) f.nodes[n].viaCluster = !f.nodes[n].labeled;
    return n;
  }

  std::vector<int> ParseGroup() {
    std::vector<int> g;
    while (true) {
      int n = ParseNode();
      if (n < 0) return g.empty() ? g : (Err(L"\"&\" 后缺少节点"), g);
      g.push_back(n);
      size_t save = p;
      Ws();
      if (C() == '&') {
        p++;
        continue;
      }
      p = save;
      return g;
    }
  }

  struct Link {
    uint8_t line = 0, head = H_None, tail = H_None;
    int len = 1;
    wstring text;
  };
  static uint8_t HeadOf(wchar_t c) { return c == '>' ? H_Arrow : c == 'x' ? H_Cross : c == 'o' ? H_Circle : H_None; }

  bool ParseLink(Link& L) {
    Ws();
    size_t q = p;
    const wstring& S = *s;
    size_t n = S.size();
    auto ch = [&](size_t i) -> wchar_t { return i < n ? S[i] : 0; };
    auto lc = [&](wchar_t c) { return c == '-' || c == '=' || c == '.'; };
    if (ch(q) == '<' && lc(ch(q + 1))) L.tail = H_Arrow, q++;
    else if ((ch(q) == 'x' || ch(q) == 'o') && (ch(q + 1) == '-' || ch(q + 1) == '=') && lc(ch(q + 2)))
      L.tail = HeadOf(ch(q)), q++;
    wchar_t c = ch(q);
    if (c == '~') {
      size_t k = 0;
      while (ch(q + k) == '~') k++;
      if (k < 3) return false;
      L.line = 3;
      L.len = (int)k - 2;
      p = q + k;
    } else if (c == '=' || c == '-') {
      size_t k = 0;
      while (ch(q + k) == c) k++;
      size_t r = q + k;
      L.line = c == '=' ? 2 : 0;
      if (c == '-' && ch(r) == '.') {  // dotted: -.->, -..-, -. text .->
        L.line = 1;
        size_t dots = 0;
        while (ch(r + dots) == '.') dots++;
        if (ch(r + dots) == '-') {
          r += dots + 1;
          while (ch(r) == '-') r++;
          L.len = (int)dots;
          L.head = HeadOf(ch(r));
          if (L.head) r++;
          p = r;
        } else {
          size_t j = S.find(L".-", r + 1);
          if (j == wstring::npos) return false;
          L.text = S.substr(r + 1, j - r - 1);
          r = j + 1;
          while (ch(r) == '.') r++;  // (".-" may come after more dots)
          size_t m = 0;
          while (ch(r + m) == '-') m++;
          r += m;
          L.head = HeadOf(ch(r));
          if (L.head) r++;
          p = r;
        }
      } else if (k >= 2 && HeadOf(ch(r))) {
        L.head = HeadOf(ch(r));
        L.len = (int)k - 1;
        p = r + 1;
      } else if (k >= 3) {
        L.len = (int)k - 2;
        p = r;
      } else if (k == 2) {  // text form: -- text --> / == text ==>
        wstring close(2, c);
        size_t j = r;
        while (true) {
          j = S.find(close, j);
          if (j == wstring::npos) return false;
          size_t m = 0;
          while (ch(j + m) == c) m++;
          if (HeadOf(ch(j + m)) || m >= 3) break;
          j += m;
        }
        L.text = S.substr(r, j - r);
        size_t m = 0;
        while (ch(j + m) == c) m++;
        r = j + m;
        L.head = HeadOf(ch(r));
        L.len = std::max(1, (int)m - (L.head ? 1 : 2));
        if (L.head) r++;
        p = r;
      } else return false;
    } else return false;
    // a head letter (x / o) glued to a following id is the id's first letter: A--xray means A --- xray? (mermaid: --x)
    size_t save = p;
    Ws();
    if (C() == '|') {
      size_t j = s->find('|', p + 1);
      if (j == wstring::npos) Err(L"连线文字缺少结尾的 \"|\"");
      L.text = s->substr(p + 1, j - p - 1);
      p = j + 1;
    } else p = save;
    L.text = TrimW(L.text);
    return true;
  }

  void ParseChain() {
    std::vector<int> cur = ParseGroup();
    if (cur.empty()) Err(L"无法识别的语句");
    while (true) {
      Ws();
      if (p >= s->size()) break;
      Link L;
      size_t at = p;
      if (!ParseLink(L)) {
        p = at;
        Err(Format(L"无法识别的内容 \"%s\"", s->substr(p, 24).c_str()));
      }
      std::vector<int> next = ParseGroup();
      if (next.empty()) Err(L"连线后缺少节点");
      for (int a : cur)
        for (int b : next) {
          if ((int)f.edges.size() >= kMaxEdges) throw Fail{Format(L"图太大: 连线超过 %d 条", kMaxEdges)};
          FEdge e;
          e.a = a;
          e.b = b;
          e.line = L.line;
          e.head = L.head;
          e.tail = L.tail;
          e.len = std::clamp(L.len, 1, 8);
          e.text = L.text;
          f.edges.push_back(std::move(e));
        }
      cur = std::move(next);
    }
  }

  void Statement(const wstring& st) {
    s = &st;
    p = 0;
    Ws();
    if (p >= st.size()) return;
    std::wstring_view v = std::wstring_view(st).substr(p);
    if (Kw(v, L"subgraph")) {
      if (stack.size() >= (size_t)kMaxDepth) Err(L"子图嵌套过深");
      if ((int)f.clusters.size() >= kMaxClusters) throw Fail{L"图太大: 子图过多"};
      wstring rest = TrimW(v.substr(8));
      FCluster c;
      if (rest.empty()) c.id = Format(L"subGraph%d", autoId++);
      else if (rest[0] == '"') {
        size_t q = rest.find('"', 1);
        c.title = rest.substr(1, q == wstring::npos ? wstring::npos : q - 1);
        c.id = Format(L"subGraph%d", autoId++);
      } else {
        size_t q = 0;
        while (q < rest.size() && !Sp(rest[q]) && rest[q] != '[') q++;
        wstring id = rest.substr(0, q), after = TrimW(rest.substr(q));
        if (!after.empty() && after[0] == '[') {
          size_t e = after.rfind(']');
          c.id = id;
          c.title = after.substr(1, e == wstring::npos || e < 1 ? wstring::npos : e - 1);
        } else if (after.empty()) c.id = c.title = id;
        else c.id = c.title = rest;
      }
      c.parent = stack.empty() ? -1 : stack.back();
      c.depth = (int)stack.size();
      f.clusters.push_back(std::move(c));
      stack.push_back((int)f.clusters.size() - 1);
      return;
    }
    if (v == L"end" || Kw(v, L"end")) {
      if (TrimW(v.substr(3)).size()) Err(L"\"end\" 后有多余内容");
      if (stack.empty()) Err(L"多余的 \"end\"");
      stack.pop_back();
      return;
    }
    if (Kw(v, L"direction")) return;  // (a subgraph's own direction: not supported, laid out with the graph's)
    if (Kw(v, L"classDef")) {
      wstring rest = TrimW(v.substr(8));
      size_t q = 0;
      while (q < rest.size() && !Sp(rest[q])) q++;
      StyleSpec stl = ParseStyle(rest.substr(q));
      for (auto& name : Split(rest.substr(0, q), L',')) f.classDefs[TrimW(name)].Merge(stl);
      return;
    }
    if (Kw(v, L"class")) {
      wstring rest = TrimW(v.substr(5));
      size_t q = rest.find_last_of(L" \t");
      if (q == wstring::npos) Err(L"class 语句缺少类名");
      wstring cls = TrimW(rest.substr(q + 1));
      for (auto& id : Split(rest.substr(0, q), L',')) f.classAssign[TrimW(id)].push_back(cls);
      return;
    }
    if (Kw(v, L"style")) {
      wstring rest = TrimW(v.substr(5));
      size_t q = 0;
      while (q < rest.size() && !Sp(rest[q])) q++;
      f.styles[rest.substr(0, q)].Merge(ParseStyle(rest.substr(q)));
      return;
    }
    if (Kw(v, L"linkStyle")) {
      wstring rest = TrimW(v.substr(9));
      size_t q = 0;
      while (q < rest.size() && !Sp(rest[q])) q++;
      std::vector<int> idx;
      wstring which = rest.substr(0, q);
      if (which != L"default")
        for (auto& i : Split(which, L',')) idx.push_back(_wtoi(i.c_str()));
      f.linkStyles.push_back({idx, ParseStyle(rest.substr(q))});
      return;
    }
    if (Kw(v, L"click") || Kw(v, L"callback") || Kw(v, L"accTitle", L":") || Kw(v, L"accDescr", L":{") ||
        Kw(v, L"title"))
      return;
    ParseChain();
  }
};

// Splits a line into statements at ';' outside quotes and brackets.
std::vector<wstring> SplitStatements(const wstring& l) {
  std::vector<wstring> out;
  wstring cur;
  int depth = 0;
  bool q = false;
  for (size_t i = 0; i < l.size(); i++) {
    wchar_t c = l[i];
    if (c == '"') q = !q;
    if (!q) {
      if (c == '[' || c == '(' || c == '{') depth++;
      if ((c == ']' || c == ')' || c == '}') && depth > 0) depth--;
      if (c == ';' && !depth) {
        // an entity's ';' (#59; &amp;) is text
        size_t h = cur.find_last_of(L"#&");
        bool entity = h != wstring::npos && cur.size() - h < 10 && cur.find_first_of(L" \t", h) == wstring::npos;
        if (!entity) {
          out.push_back(cur);
          cur.clear();
          continue;
        }
      }
    }
    cur += c;
  }
  out.push_back(cur);
  return out;
}


void ParseFlow(Flow& f, const std::vector<SrcLine>& lines, const wstring& header, int headerLine) {
  FlowParser P(f);
  // header: graph TD; A-->B
  auto hs = SplitStatements(header);
  {
    wstring h = TrimW(hs[0]);
    size_t q = 0;
    while (q < h.size() && !Sp(h[q])) q++;
    f.dir = ParseDir(TrimW(h.substr(q)));
  }
  for (size_t i = 1; i < hs.size(); i++) {
    P.line = headerLine;
    P.Statement(hs[i]);
  }
  for (auto& l : lines) {
    P.line = l.no;
    for (auto& st : SplitStatements(l.text)) P.Statement(st);
  }
  if (!P.stack.empty()) Throw(0, L"Mermaid 语法错误: 子图缺少 \"end\"");
  // ids naming a subgraph (not otherwise defined as nodes) are links to the subgraph
  std::unordered_map<wstring, int> clusterById;
  for (int c = 0; c < (int)f.clusters.size(); c++) clusterById[f.clusters[c].id] = c;
  std::vector<int> drop(f.nodes.size(), -1);  // node -> the cluster it stands for
  for (int n = 0; n < (int)f.nodes.size(); n++) {
    auto it = clusterById.find(f.nodes[n].id);
    if (it != clusterById.end() && !f.nodes[n].labeled) drop[n] = it->second;
  }
  for (auto& e : f.edges) {
    if (drop[e.a] >= 0) e.ca = drop[e.a];
    if (drop[e.b] >= 0) e.cb = drop[e.b];
  }
  // remove those nodes (renumber)
  std::vector<int> remap(f.nodes.size(), -1);
  std::vector<FNode> kept;
  for (int n = 0; n < (int)f.nodes.size(); n++)
    if (drop[n] < 0) remap[n] = (int)kept.size(), kept.push_back(std::move(f.nodes[n]));
  f.nodes = std::move(kept);
  for (auto& e : f.edges) {
    e.a = e.ca >= 0 ? -1 : remap[e.a];
    e.b = e.cb >= 0 ? -1 : remap[e.b];
  }
  f.byId.clear();
  for (int n = 0; n < (int)f.nodes.size(); n++) f.byId[f.nodes[n].id] = n;
  // styles
  for (auto& [id, cls] : f.classAssign) {
    if (auto it = f.byId.find(id); it != f.byId.end())
      for (auto& c : cls) f.nodes[it->second].classes.push_back(c);
    else if (auto ic = clusterById.find(id); ic != clusterById.end())
      for (auto& c : cls) f.clusters[ic->second].classes.push_back(c);
  }
  auto resolve = [&](const std::vector<wstring>& classes, const wstring& id, bool node) {
    StyleSpec st;
    if (node)
      if (auto it = f.classDefs.find(L"default"); it != f.classDefs.end()) st.Merge(it->second);
    for (auto& c : classes)
      if (auto it = f.classDefs.find(c); it != f.classDefs.end()) st.Merge(it->second);
    if (auto it = f.styles.find(id); it != f.styles.end()) st.Merge(it->second);
    return st;
  };
  for (auto& n : f.nodes) n.style = resolve(n.classes, n.id, true);
  for (auto& c : f.clusters) c.style = resolve(c.classes, c.id, false);
  for (auto& [idx, st] : f.linkStyles) {
    if (idx.empty())
      for (auto& e : f.edges) e.style.Merge(st);
    for (int i : idx)
      if (i >= 0 && i < (int)f.edges.size()) f.edges[i].style.Merge(st);
  }
}
}  // namespace

// ================================================================ flowchart: layout
struct LNode {
  int real = -1;  // FNode index; -1: a dummy (a long edge passes this layer)
  int edge = -1;  // dummies: the edge
  bool label = false;
  int layer = 0, cluster = -1;
  float hl = 0, hr = 0, ht = 0, hb = 0;  // half extents (TB space): cross axis left / right, rank axis top / bottom
  float rk = 0;  // > 0: the half room it needs along the rank axis when more than ht / hb (a state with notes beside it)
  float x = 0, y = 0;
  std::vector<int> up, down;
};

struct NodeGeom {
  uint8_t shape = S_Rect;
  float w = 0, h = 0;  // final orientation
  int label = -1;
};

// Distance from a shape's centre to its outline along one axis (alongX: the x axis), at offset off on the other.
float Reach(const NodeGeom& g, bool alongX, float off) {
  float hw = g.w / 2, hh = g.h / 2;
  float a = alongX ? hw : hh, b = alongX ? hh : hw;  // a: along, b: across
  off = std::min(std::abs(off), b * 0.98f);
  switch (g.shape) {
    case S_Circle:
    case S_DCircle:
    case S_Ellipse: return a * std::sqrt(std::max(0.f, 1 - (off / b) * (off / b)));
    case S_Diamond: return std::max(0.f, a * (1 - off / b));
    case S_Stadium: {
      if (alongX) return (hw - hh) + std::sqrt(std::max(0.f, hh * hh - off * off));
      float flat = hw - hh;
      if (off <= flat) return hh;
      float o = off - flat;
      return std::sqrt(std::max(0.f, hh * hh - o * o));
    }
    case S_Hex: {
      float ind = std::min(g.h / 4, g.w / 4);
      if (alongX) return hw - ind * (off / hh);
      return off <= hw - ind ? hh : hh * std::max(0.f, (hw - off) / ind);
    }
    case S_Cyl: {
      if (alongX) return hw;
      float ry = std::clamp(hw * 0.15f, 3.f, 10.f);
      return hh - ry + ry * std::sqrt(std::max(0.f, 1 - (off / hw) * (off / hw)));
    }
    default: return a;
  }
}

std::vector<D2D1_POINT_2F> Cubic(D2D1_POINT_2F p0, D2D1_POINT_2F c1, D2D1_POINT_2F c2, D2D1_POINT_2F p1, int steps) {
  std::vector<D2D1_POINT_2F> r;
  for (int i = 0; i <= steps; i++) {
    float t = (float)i / steps, u = 1 - t;
    float a = u * u * u, b = 3 * u * u * t, c = 3 * u * t * t, d = t * t * t;
    r.push_back({a * p0.x + b * c1.x + c * c2.x + d * p1.x, a * p0.y + b * c1.y + c * c2.y + d * p1.y});
  }
  return r;
}

bool Inside(const D2D1_RECT_F& r, D2D1_POINT_2F p) { return p.x > r.left && p.x < r.right && p.y > r.top && p.y < r.bottom; }
// Where segment a-b (a outside r, b inside) crosses r's outline.
D2D1_POINT_2F CrossRect(const D2D1_RECT_F& r, D2D1_POINT_2F a, D2D1_POINT_2F b) {
  float lo = 0, hi = 1;
  for (int i = 0; i < 30; i++) {
    float m = (lo + hi) / 2;
    D2D1_POINT_2F p{a.x + (b.x - a.x) * m, a.y + (b.y - a.y) * m};
    (Inside(r, p) ? hi : lo) = m;
  }
  return {a.x + (b.x - a.x) * hi, a.y + (b.y - a.y) * hi};
}

uint32_t TextOn(uint32_t fill) { return Luma(fill) > 0.55f ? 0xFF1F2328 : 0xFFF2F2F2; }

// a polyline passes through r (Liang-Barsky per segment)
static bool SegmentsHit(const std::vector<D2D1_POINT_2F>& P, const D2D1_RECT_F& r) {
  for (size_t i = 1; i < P.size(); i++) {
    float x0 = P[i - 1].x, y0 = P[i - 1].y, dx = P[i].x - x0, dy = P[i].y - y0;
    float t0 = 0, t1 = 1;
    bool hit = true;
    const float p[4] = {-dx, dx, -dy, dy}, q[4] = {x0 - r.left, r.right - x0, y0 - r.top, r.bottom - y0};
    for (int j = 0; j < 4 && hit; j++) {
      if (p[j] == 0) {
        if (q[j] < 0) hit = false;
      } else {
        float t = q[j] / p[j];
        if (p[j] < 0) t0 = std::max(t0, t);
        else t1 = std::min(t1, t);
        if (t0 > t1) hit = false;
      }
    }
    if (hit) return true;
  }
  return false;
}

void LayoutFlow(Flow& f, Measurer& M, Diagram& d) {
  uint64_t t0 = NowMs();
  const float k = M.fs / 14.f;
  const bool lr = f.dir >= 2;
  d.dir = f.dir == 0 ? L"TB" : f.dir == 1 ? L"BT" : f.dir == 2 ? L"LR" : L"RL";

  // ---- empty subgraphs become plain boxes (innermost first: a parent may then have a member)
  const int NC = (int)f.clusters.size();
  {
    std::vector<int> direct(NC, 0);
    for (auto& n : f.nodes)
      if (n.cluster >= 0) direct[n.cluster]++;
    std::vector<char> alive(NC, 0);
    for (int c = NC - 1; c >= 0; c--) {
      alive[c] = alive[c] || direct[c] > 0;
      if (!alive[c]) {
        FCluster& cl = f.clusters[c];
        cl.dead = true;
        if (cl.dropEmpty) continue;
        if ((int)f.nodes.size() >= kMaxNodes) throw Fail{Format(L"图太大: 节点超过 %d 个", kMaxNodes)};
        FNode n;
        n.id = cl.id;
        n.text = cl.title;
        n.labeled = true;
        n.shape = cl.emptyShape;
        n.cluster = cl.parent;
        n.style = cl.style;
        f.nodes.push_back(n);
        int idx = (int)f.nodes.size() - 1;
        for (auto& e : f.edges) {
          if (e.ca == c) e.ca = -1, e.a = idx;
          if (e.cb == c) e.cb = -1, e.b = idx;
        }
        if (cl.parent >= 0) direct[cl.parent]++;
      }
      if (alive[c] && f.clusters[c].parent >= 0) alive[f.clusters[c].parent] = 1;
    }
  }
  const int NN = (int)f.nodes.size();
  // members (nested included), first / last in declaration order: subgraph edge ends attach to them
  std::vector<std::vector<int>> members(NC);
  for (int n = 0; n < NN; n++)
    for (int c = f.nodes[n].cluster; c >= 0; c = f.clusters[c].parent) members[c].push_back(n);
  std::vector<char> skip(f.edges.size(), 0);
  for (size_t i = 0; i < f.edges.size(); i++) {
    FEdge& e = f.edges[i];
    if (e.ca >= 0) e.a = members[e.ca].empty() ? -1 : members[e.ca].back();
    if (e.cb >= 0) e.b = members[e.cb].empty() ? -1 : members[e.cb].front();
    if (e.a < 0 || e.b < 0 || ((e.ca >= 0 || e.cb >= 0) && e.a == e.b)) skip[i] = 1;
  }
  auto live = [&](int c) { return !f.clusters[c].dead && !members[c].empty(); };

  // ---- node sizes
  std::vector<NodeGeom> geom(NN);
  for (int n = 0; n < NN; n++) {
    FNode& fn = f.nodes[n];
    NodeGeom& g = geom[n];
    g.shape = fn.shape;
    if (fn.fw > 0 && fn.fh > 0) {  // drawn by f.drawNode
      g.w = fn.fw;
      g.h = fn.fh;
      continue;
    }
    Label l;
    g.label = M.Make(fn.labeled ? CleanLabel(fn.text) : fn.id, 200 * k, 1, false, &l);
    float tw = l.w, th = std::max(l.h, M.fs * 1.2f);
    float px = 15 * k, py = 9 * k;
    float w = tw + 2 * px, h = th + 2 * py;
    switch (g.shape) {
      case S_Sub: w += 16 * k; break;
      case S_LeanR:
      case S_LeanL:
      case S_Trap:
      case S_TrapAlt: w += h * 0.6f; break;
      case S_Flag: w += h * 0.35f; break;
      case S_Hex: w += h * 0.5f; break;
      case S_Stadium: w = tw + h + px * 0.4f; break;
      case S_Cyl: h += 2 * std::clamp((tw + 2 * px) / 2 * 0.15f, 3.f, 10.f); break;
      case S_Circle:
      case S_DCircle: {
        float dd = std::max(std::sqrt(tw * tw + th * th) + 12 * k, 34 * k);
        if (g.shape == S_DCircle) dd += 10 * k;
        w = h = dd;
        break;
      }
      case S_Diamond: {
        float hh = th + 8 * k;
        float hw = tw / 2 / (1 - th / (2 * hh)) + 10 * k;
        hw = std::max(hw, hh);
        w = 2 * hw, h = 2 * hh;
        break;
      }
      default: break;
    }
    g.w = std::max(w, 30 * k);
    g.h = h;
  }

  // ---- self loops, cycle removal (DFS back edges reversed), layering (network simplex, ranks doubled so edge
  // labels get a layer of their own)
  std::vector<std::vector<int>> selfLoops(NN), outE(NN);
  for (size_t i = 0; i < f.edges.size(); i++) {
    if (skip[i]) continue;
    FEdge& e = f.edges[i];
    if (e.a == e.b) selfLoops[e.a].push_back((int)i);
    else outE[e.a].push_back((int)i);
  }
  std::vector<char> rev(f.edges.size(), 0);
  {
    std::vector<uint8_t> state(NN, 0);
    std::vector<std::pair<int, size_t>> st;
    for (int s0 = 0; s0 < NN; s0++) {
      if (state[s0]) continue;
      st.push_back({s0, 0});
      state[s0] = 1;
      while (!st.empty()) {
        int v = st.back().first;
        size_t& i = st.back().second;
        if (i < outE[v].size()) {
          int e = outE[v][i++];
          int w = f.edges[e].b;
          if (state[w] == 1) rev[e] = 1;
          else if (!state[w]) {
            state[w] = 1;
            st.push_back({w, 0});
          }
        } else {
          state[v] = 2;
          st.pop_back();
        }
      }
    }
  }
  std::vector<int> rank;
  int nsIter = 0;
  {
    std::vector<NsEdge> ne;
    for (size_t i = 0; i < f.edges.size(); i++) {
      FEdge& e = f.edges[i];
      if (skip[i] || e.a == e.b) continue;
      int u = rev[i] ? e.b : e.a, v = rev[i] ? e.a : e.b;
      ne.push_back({u, v, 2 * e.len, 1});
    }
    // state diagrams: a transition into a composite state ranks its source above all the state's members (and one
    // out of it, its target below them), so it meets the box from outside; dropped if that makes a cycle
    std::vector<NsEdge> extra;
    if (f.type == 3)
      for (size_t i = 0; i < f.edges.size() && extra.size() < 20000; i++) {
        FEdge& e = f.edges[i];
        if (skip[i] || e.a == e.b) continue;
        int u = rev[i] ? e.b : e.a, v = rev[i] ? e.a : e.b;
        int cu = rev[i] ? e.cb : e.ca, cv = rev[i] ? e.ca : e.cb;
        auto in = [&](int c, int n) { return std::find(members[c].begin(), members[c].end(), n) != members[c].end(); };
        if (cv >= 0 && !in(cv, u))
          for (int m : members[cv]) extra.push_back({u, m, 2 * e.len, 0});
        if (cu >= 0 && !in(cu, v))
          for (int m : members[cu]) extra.push_back({m, v, 2 * e.len, 0});
      }
    bool ranked = false;
    if (!extra.empty()) {
      std::vector<NsEdge> all = ne;
      all.insert(all.end(), extra.begin(), extra.end());
      ranked = NetworkSimplex(NN, all, rank, 3000, NowMs() + 300, &nsIter);
    }
    if (!ranked && !NetworkSimplex(NN, ne, rank, 3000, NowMs() + 300, &nsIter)) throw Fail{L"Mermaid: 布局失败（分层）"};
  }

  // ---- layout nodes: real ones, then a dummy per layer an edge passes (the label's one in the middle)
  std::vector<LNode> L(NN);
  for (int n = 0; n < NN; n++) {
    LNode& ln = L[n];
    ln.real = n;
    ln.layer = rank[n];
    ln.cluster = f.nodes[n].cluster;
    float cross = (lr ? geom[n].h : geom[n].w) / 2, rk = (lr ? geom[n].w : geom[n].h) / 2;
    ln.hl = ln.hr = cross;
    ln.ht = ln.hb = rk;
  }
  std::vector<int> minL(NC, INT_MAX), maxL(NC, INT_MIN);
  for (int n = 0; n < NN; n++)
    for (int c = f.nodes[n].cluster; c >= 0; c = f.clusters[c].parent)
      minL[c] = std::min(minL[c], rank[n]), maxL[c] = std::max(maxL[c], rank[n]);
  auto clusterPath = [&](int cu, int cv) {  // cu .. lca .. cv (-1: the top level)
    std::vector<int> au, av;
    for (int c = cu; c >= 0; c = f.clusters[c].parent) au.push_back(c);
    au.push_back(-1);
    for (int c = cv; c >= 0; c = f.clusters[c].parent) av.push_back(c);
    av.push_back(-1);
    int lca = -1;
    for (int c : au)
      if (std::find(av.begin(), av.end(), c) != av.end()) {
        lca = c;
        break;
      }
    std::vector<int> path;
    for (int c : au) {
      path.push_back(c);
      if (c == lca) break;
    }
    size_t li = std::find(av.begin(), av.end(), lca) - av.begin();
    for (size_t i = li; i-- > 0;) path.push_back(av[i]);
    return std::make_pair(path, lca);
  };
  struct Chain {
    int edge;
    std::vector<int> nodes;
    int label = -1;  // layout node of the label
  };
  std::vector<Chain> chains;
  std::vector<Label> edgeLabels(f.edges.size());
  std::vector<int> edgeLabelIdx(f.edges.size(), -1);
  for (size_t i = 0; i < f.edges.size(); i++) {
    FEdge& e = f.edges[i];
    if (skip[i]) continue;
    if (!e.text.empty() && e.line != 3) {
      wstring t = CleanLabel(e.text);
      if (!t.empty()) edgeLabelIdx[i] = M.Make(t, 180 * k, 1, false, &edgeLabels[i]);
    }
    if (e.a == e.b) continue;
    int u = rev[i] ? e.b : e.a, v = rev[i] ? e.a : e.b;
    Chain ch;
    ch.edge = (int)i;
    ch.nodes.push_back(u);
    int lu = rank[u], lv = rank[v];
    int mid = lu + (lv - lu) / 2;
    auto [path, lca] = clusterPath(f.nodes[u].cluster, f.nodes[v].cluster);
    size_t pi = 0;
    bool asc = true;
    for (int l = lu + 1; l < lv; l++) {
      if ((int)L.size() >= NN + kMaxDummies) throw Fail{L"图太大: 连线跨越的层太多"};
      if (asc) {
        while (path[pi] != lca && maxL[path[pi]] < l) pi++;
        if (path[pi] == lca) asc = false;
      }
      if (!asc)
        while (pi + 1 < path.size() && minL[path[pi + 1]] <= l) pi++;
      LNode dn;
      dn.edge = (int)i;
      dn.layer = l;
      dn.cluster = path[pi];
      if (l == mid && edgeLabelIdx[i] >= 0) {
        const Label& lb = edgeLabels[i];
        dn.label = true;
        dn.hl = dn.hr = (lr ? lb.h : lb.w) / 2 + 4 * k;
        dn.ht = dn.hb = (lr ? lb.w : lb.h) / 2 + 2 * k;
        ch.label = (int)L.size();
      }
      L.push_back(dn);
      ch.nodes.push_back((int)L.size() - 1);
    }
    ch.nodes.push_back(v);
    for (size_t j = 0; j + 1 < ch.nodes.size(); j++) {
      L[ch.nodes[j]].down.push_back(ch.nodes[j + 1]);
      L[ch.nodes[j + 1]].up.push_back(ch.nodes[j]);
    }
    chains.push_back(std::move(ch));
  }
  const int N = (int)L.size();
  // self loops widen their node on the right (TB space)
  std::vector<float> loopBase(NN, 0);
  f.loopExt.assign(NN, 0);
  for (int n = 0; n < NN; n++) {
    loopBase[n] = L[n].hr;
    if (selfLoops[n].empty()) continue;
    float ext = 0;
    for (size_t j = 0; j < selfLoops[n].size(); j++) {
      int e = selfLoops[n][j];
      float x = 26 * k + 14 * k * j;
      if (edgeLabelIdx[e] >= 0) x += (lr ? edgeLabels[e].h : edgeLabels[e].w) + 8 * k;
      ext = std::max(ext, x);
    }
    L[n].hr += ext;
    f.loopExt[n] = ext;
  }
  // room for notes beside a node (after the self loops: they go beyond them)
  for (int n = 0; n < NN; n++) {
    const FNode& fn = f.nodes[n];
    L[n].hl += fn.crossBefore;
    L[n].hr += fn.crossAfter;
    L[n].rk = fn.rankHalf;
  }

  // ---- compress empty layers
  int nLayers = 0;
  {
    int maxLayer = 0;
    for (auto& ln : L) maxLayer = std::max(maxLayer, ln.layer);
    std::vector<int> cnt(maxLayer + 1, 0), map(maxLayer + 1, 0);
    for (auto& ln : L) cnt[ln.layer]++;
    for (int l = 0; l <= maxLayer; l++) map[l] = cnt[l] ? nLayers++ : nLayers;
    for (auto& ln : L) ln.layer = map[ln.layer];
    std::fill(minL.begin(), minL.end(), INT_MAX);
    std::fill(maxL.begin(), maxL.end(), INT_MIN);
    for (int n = 0; n < NN; n++)
      for (int c = f.nodes[n].cluster; c >= 0; c = f.clusters[c].parent)
        minL[c] = std::min(minL[c], L[n].layer), maxL[c] = std::max(maxL[c], L[n].layer);
  }
  d.layers = nLayers;

  // ---- ordering: barycenter sweeps; subgraphs kept contiguous, and in one order on every layer
  std::vector<std::vector<int>> order(nLayers), tokens(nLayers);
  std::vector<int> pos(N, 0);
  std::vector<float> frac(N, 0), key(N, 0), ckey(NC, 0);
  std::vector<std::vector<int>> kids(NC + 1);  // kids[c + 1]: subgraphs directly inside c (-1: top level)
  for (int c = 0; c < NC; c++)
    if (live(c)) kids[f.clusters[c].parent + 1].push_back(c);
  {
    std::vector<char> seen(N, 0);
    std::vector<int> idx(NN);
    for (int i = 0; i < NN; i++) idx[i] = i;
    std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) { return L[a].layer < L[b].layer; });
    std::vector<int> st;
    for (int s0 : idx) {
      if (seen[s0]) continue;
      st.push_back(s0);
      seen[s0] = 1;
      while (!st.empty()) {
        int v = st.back();
        st.pop_back();
        order[L[v].layer].push_back(v);
        for (size_t j = L[v].down.size(); j-- > 0;) {
          int w = L[v].down[j];
          if (!seen[w]) seen[w] = 1, st.push_back(w);
        }
      }
    }
    for (int v = 0; v < N; v++)
      if (!seen[v]) order[L[v].layer].push_back(v);
  }
  auto setPos = [&](int l) {
    float sz = (float)order[l].size();
    for (size_t i = 0; i < order[l].size(); i++) pos[order[l][i]] = (int)i, frac[order[l][i]] = (i + 0.5f) / sz;
  };
  for (int l = 0; l < nLayers; l++) setPos(l);
  auto childOf = [&](int P, int c) {  // the subgraph directly inside P on the way to c (-1: c is P)
    if (c == P) return -1;
    int x = c;
    while (x >= 0 && f.clusters[x].parent != P) x = f.clusters[x].parent;
    return x;
  };
  auto clusterKeys = [&] {
    std::vector<float> sum(NC, 0);
    std::vector<int> cnt(NC, 0);
    for (int v = 0; v < N; v++)
      for (int c = L[v].cluster; c >= 0; c = f.clusters[c].parent) sum[c] += frac[v], cnt[c]++;
    for (int c = 0; c < NC; c++) ckey[c] = cnt[c] ? sum[c] / cnt[c] : 0.5f;
  };
  // sorts layer l by key[] hierarchically; tokens: node >= 0, -(2c + 2) subgraph c begins, -(2c + 3) it ends
  std::function<void(int, int, std::vector<int>&, std::vector<int>&)> emit = [&](int l, int P, std::vector<int>& nodes,
                                                                                std::vector<int>& out) {
    struct It {
      float key;
      int node, cl;
    };
    std::vector<It> items;
    std::map<int, std::vector<int>> bucket;
    for (int n : nodes) {
      int c = childOf(P, L[n].cluster);
      if (c < 0) items.push_back({key[n], n, -1});
      else bucket[c].push_back(n);
    }
    for (int c : kids[P + 1])
      if (minL[c] <= l && l <= maxL[c]) items.push_back({ckey[c], -1, c});
      else if (bucket.count(c)) items.push_back({ckey[c], -1, c});
    std::stable_sort(items.begin(), items.end(), [](const It& a, const It& b) { return a.key < b.key; });
    for (auto& it : items) {
      if (it.node >= 0) out.push_back(it.node);
      else {
        out.push_back(-(2 * it.cl + 2));
        emit(l, it.cl, bucket[it.cl], out);
        out.push_back(-(2 * it.cl + 3));
      }
    }
  };
  auto sortLayer = [&](int l) {
    std::vector<int> nodes = order[l], out;
    emit(l, -1, nodes, out);
    tokens[l] = out;
    order[l].clear();
    for (int t : out)
      if (t >= 0) order[l].push_back(t);
    setPos(l);
  };
  auto crossings = [&] {
    long long total = 0;
    std::vector<std::pair<int, int>> es;
    std::vector<int> bit;
    for (int l = 0; l + 1 < nLayers; l++) {
      es.clear();
      for (int u : order[l])
        for (int w : L[u].down) es.push_back({pos[u], pos[w]});
      std::sort(es.begin(), es.end());
      int m = (int)order[l + 1].size();
      bit.assign(m + 1, 0);
      for (size_t i = 0; i < es.size(); i++) {
        int pv = es[i].second;
        int le = 0;  // already inserted with position <= pv
        for (int x = pv + 1; x > 0; x -= x & -x) le += bit[x];
        total += (long long)i - le;
        for (int x = pv + 1; x <= m; x += x & -x) bit[x]++;
      }
    }
    return total;
  };
  for (int v = 0; v < N; v++) key[v] = frac[v];
  clusterKeys();
  for (int l = 0; l < nLayers; l++) sortLayer(l);
  long long best = crossings();
  auto bestOrder = order;
  auto bestTokens = tokens;
  int maxIt = (int)std::clamp<long long>(6000000LL / std::max(1, N + (int)chains.size() * 4), 2, 28);
  int noGain = 0, it = 0;
  for (; it < maxIt && best > 0 && noGain < 6; it++) {
    bool downSweep = it % 2 == 0;
    clusterKeys();
    for (int s = 1; s < nLayers; s++) {
      int l = downSweep ? s : nLayers - 1 - s;
      for (int v : order[l]) {
        auto& nb = downSweep ? L[v].up : L[v].down;
        if (nb.empty()) {
          key[v] = frac[v];
          continue;
        }
        float sum = 0;
        for (int w : nb) sum += frac[w];
        key[v] = sum / nb.size();
      }
      sortLayer(l);
    }
    long long c = crossings();
    if (c < best) best = c, bestOrder = order, bestTokens = tokens, noGain = 0;
    else noGain++;
    if (NowMs() - t0 > 700) break;
  }
  order = bestOrder;
  tokens = bestTokens;
  for (int l = 0; l < nLayers; l++) setPos(l);

  // ---- cross-axis coordinates: network simplex on the constraint graph (Gansner's auxiliary graph)
  std::vector<Label> ctitle(NC);
  std::vector<int> ctitleIdx(NC, -1);
  for (int c = 0; c < NC; c++)
    if (live(c)) {
      wstring t = CleanLabel(f.clusters[c].title);
      if (!t.empty()) ctitleIdx[c] = M.Make(t, 400 * k, 1, false, &ctitle[c]);
    }
  const float pad = 12 * k, csep = 16 * k;
  auto titleCross = [&](int c) { return lr && ctitleIdx[c] >= 0 ? ctitle[c].h + 6 * k : 0.f; };
  auto gap = [&](int a, int b) {
    bool ra = L[a].real >= 0 || L[a].label, rb = L[b].real >= 0 || L[b].label;
    if (L[a].real >= 0 && L[b].real >= 0) return (f.nodeSep > 0 ? f.nodeSep : lr ? 28 : 36) * k;
    if (ra && rb) return 18 * k;
    if (ra || rb) return 14 * k;
    return 9 * k;
  };
  const int V = N + 2 * NC;  // subgraph box sides: N + 2c (left), N + 2c + 1 (right)
  std::map<std::pair<int, int>, float> cons;
  auto con = [&](int a, int b, float dd) {
    auto& x = cons[{a, b}];
    x = std::max(x, dd);
  };
  for (int l = 0; l < nLayers; l++) {
    int pk = 0, pi = -1;  // previous token: 1 node, 2 begin, 3 end
    for (int t : tokens[l]) {
      if (t >= 0) {
        if (pk == 1) con(pi, t, L[pi].hr + L[t].hl + gap(pi, t));
        else if (pk == 2) con(N + 2 * pi, t, L[t].hl + pad + titleCross(pi));
        else if (pk == 3) con(N + 2 * pi + 1, t, L[t].hl + csep);
        pk = 1, pi = t;
      } else {
        int x = -t - 2, c = x / 2;
        bool end = x % 2;
        if (!end) {
          if (pk == 1) con(pi, N + 2 * c, L[pi].hr + csep);
          else if (pk == 2) con(N + 2 * pi, N + 2 * c, pad + titleCross(pi));
          else if (pk == 3) con(N + 2 * pi + 1, N + 2 * c, csep);
          pk = 2, pi = c;
        } else {
          if (pk == 1) con(pi, N + 2 * c + 1, L[pi].hr + pad);
          else if (pk == 3) con(N + 2 * pi + 1, N + 2 * c + 1, pad);
          else if (pk == 2) con(N + 2 * c, N + 2 * c + 1, 2 * pad + titleCross(c));
          pk = 3, pi = c;
        }
      }
    }
  }
  for (int c = 0; c < NC; c++)
    if (live(c)) con(N + 2 * c, N + 2 * c + 1, lr ? 2 * pad + titleCross(c) : ctitle[c].w + 2 * pad);
  std::vector<float> X(V, 0);
  std::vector<std::vector<std::pair<int, float>>> cin(V), cout(V);
  for (auto& [ab, dd] : cons) cin[ab.second].push_back({ab.first, dd}), cout[ab.first].push_back({ab.second, dd});
  auto omega = [&](int a, int b) {
    bool da = L[a].real < 0 && !L[a].label, db = L[b].real < 0 && !L[b].label;
    return da && db ? 16 : da || db ? 4 : 2;
  };
  bool solved = false;
  int xIter = 0;
  size_t adjEdges = 0;
  for (auto& ln : L) adjEdges += ln.down.size();
  if (V + adjEdges < 14000) {
    std::vector<NsEdge> ne;
    for (auto& [ab, dd] : cons) ne.push_back({ab.first, ab.second, (int)std::ceil(dd * 2), 0});
    int aux = V;
    for (int v = 0; v < N; v++)
      for (int w : L[v].down) {
        int wt = omega(v, w);
        ne.push_back({aux, v, 0, wt});
        ne.push_back({aux, w, 0, wt});
        aux++;
      }
    for (int c = 0; c < NC; c++)
      if (live(c)) ne.push_back({N + 2 * c, N + 2 * c + 1, 0, 1});
    std::vector<int> xr;
    if (NetworkSimplex(aux, ne, xr, 6000, NowMs() + 500, &xIter)) {
      for (int v = 0; v < V; v++) X[v] = xr[v] / 2.f;
      solved = true;
    }
  }
  if (!solved) {  // big (or inconsistent) graphs: pack left to right in topological order
    std::vector<int> indeg(V, 0), topo;
    for (int v = 0; v < V; v++) indeg[v] = (int)cin[v].size();
    for (int v = 0; v < V; v++)
      if (!indeg[v]) topo.push_back(v);
    for (size_t i = 0; i < topo.size(); i++)
      for (auto& [w, dd] : cout[topo[i]])
        if (--indeg[w] == 0) topo.push_back(w);
    if ((int)topo.size() == V) {
      for (int v : topo)
        for (auto& [u, dd] : cin[v]) X[v] = std::max(X[v], X[u] + dd);
    } else {  // (cannot happen with consistent subgraph orders; plain packing then)
      for (int l = 0; l < nLayers; l++) {
        float x = 0;
        for (size_t i = 0; i < order[l].size(); i++) {
          int v = order[l][i];
          if (i) x += L[order[l][i - 1]].hr + L[v].hl + gap(order[l][i - 1], v);
          X[v] = x;
        }
      }
      for (int v = 0; v < V; v++) cin[v].clear(), cout[v].clear();
    }
  }
  // balance: each node to the middle of its neighbours' weighted median interval, within its slack
  for (int sweep = 0; sweep < 6; sweep++) {
    for (int v = 0; v < N; v++) {
      std::vector<std::pair<float, int>> nb;
      for (int w : L[v].up) nb.push_back({X[w], omega(v, w)});
      for (int w : L[v].down) nb.push_back({X[w], omega(v, w)});
      if (nb.empty()) continue;
      std::sort(nb.begin(), nb.end());
      int W = 0;
      for (auto& q : nb) W += q.second;
      float a = nb.front().first, b = nb.back().first;
      int cum = 0;
      for (size_t i = 0; i < nb.size(); i++) {
        cum += nb[i].second;
        if (2 * cum >= W) {
          a = nb[i].first;
          b = 2 * cum == W && i + 1 < nb.size() ? nb[i + 1].first : a;
          break;
        }
      }
      float lo = -1e9f, hi = 1e9f;
      for (auto& [u, dd] : cin[v]) lo = std::max(lo, X[u] + dd);
      for (auto& [w, dd] : cout[v]) hi = std::min(hi, X[w] - dd);
      if (lo > hi + 0.01f) continue;
      float A = std::max(a, lo), B = std::min(b, hi);
      float nx = A <= B ? std::clamp((a + b) / 2, A, B) : (b < lo ? lo : hi);
      X[v] = std::clamp(nx, lo, hi);
    }
  }
  std::vector<int> csDeep;  // live subgraphs, innermost first
  for (int c = 0; c < NC; c++)
    if (live(c)) csDeep.push_back(c);
  std::stable_sort(csDeep.begin(), csDeep.end(), [&](int a, int b) { return f.clusters[a].depth > f.clusters[b].depth; });
  for (int c : csDeep) {  // box sides back onto their contents
    int lv = N + 2 * c;
    float hi = 1e9f;
    for (auto& [w, dd] : cout[lv]) hi = std::min(hi, X[w] - dd);
    if (hi < 1e8f && hi > X[lv]) X[lv] = hi;
  }
  for (int c : csDeep) {
    int rv = N + 2 * c + 1;
    float lo = -1e9f;
    for (auto& [u, dd] : cin[rv]) lo = std::max(lo, X[u] + dd);
    if (lo > -1e8f && lo < X[rv]) X[rv] = lo;
  }
  for (int v = 0; v < N; v++) L[v].x = X[v];

  // ---- rank-axis coordinates (room for subgraph paddings and titles between layers)
  std::vector<float> T(nLayers, 0), cy(nLayers, 0);
  for (auto& ln : L) T[ln.layer] = std::max({T[ln.layer], ln.ht + ln.hb, 2 * ln.rk});
  std::vector<float> tH(NC, 0);
  for (int c = 0; c < NC; c++) tH[c] = ctitleIdx[c] >= 0 ? ctitle[c].h + 6 * k : 0;
  std::vector<float> topPad(NC, 0), botPad(NC, 0);
  for (int c : csDeep) {
    topPad[c] += pad + (f.dir == 0 ? tH[c] : 0);
    botPad[c] += pad + (f.dir == 1 ? tH[c] : 0);
    int P = f.clusters[c].parent;
    if (P >= 0) {
      if (minL[P] == minL[c]) topPad[P] = std::max(topPad[P], topPad[c]);
      if (maxL[P] == maxL[c]) botPad[P] = std::max(botPad[P], botPad[c]);
    }
  }
  std::vector<float> exTop(nLayers, 0), exBot(nLayers, 0);
  for (int c : csDeep) exTop[minL[c]] = std::max(exTop[minL[c]], topPad[c]), exBot[maxL[c]] = std::max(exBot[maxL[c]], botPad[c]);
  const float halfGap = (f.halfGap > 0 ? f.halfGap : 22) * k;
  {
    // edges that move far across between two layers get more room there (gentler curves)
    std::vector<float> maxDx(nLayers, 0);
    for (int v = 0; v < N; v++)
      for (int w : L[v].down) maxDx[L[v].layer] = std::max(maxDx[L[v].layer], std::abs(L[v].x - L[w].x));
    float top = nLayers ? exTop[0] : 0;
    for (int l = 0; l < nLayers; l++) {
      cy[l] = top + T[l] / 2;
      if (l + 1 < nLayers)
        top += T[l] + std::max(halfGap + std::min(maxDx[l] * 0.12f, 26 * k), exBot[l] + exTop[l + 1] + 8 * k);
    }
  }
  for (auto& ln : L) ln.y = cy[ln.layer];
  float rankExtent = nLayers ? cy[nLayers - 1] + T[nLayers - 1] / 2 + exBot[nLayers - 1] : 0;

  // ---- subgraph boxes (TB space)
  std::vector<D2D1_RECT_F> cbox(NC, D2D1_RECT_F{0, 0, 0, 0});
  {
    std::vector<float> top(NC, 1e9f), bot(NC, -1e9f);
    for (int n = 0; n < NN; n++)
      if (int c = f.nodes[n].cluster; c >= 0)
        top[c] = std::min(top[c], L[n].y - std::max(L[n].ht, L[n].rk)), bot[c] = std::max(bot[c], L[n].y + std::max(L[n].hb, L[n].rk));
    for (int c : csDeep) {
      float t = top[c] - pad - (f.dir == 0 ? tH[c] : 0), b = bot[c] + pad + (f.dir == 1 ? tH[c] : 0);
      if (lr && b - t < ctitle[c].w + 2 * pad) {
        float m = (t + b) / 2, hw = ctitle[c].w / 2 + pad;
        t = m - hw, b = m + hw;
      }
      cbox[c] = {X[N + 2 * c], t, X[N + 2 * c + 1], b};
      int P = f.clusters[c].parent;
      if (P >= 0) top[P] = std::min(top[P], t), bot[P] = std::max(bot[P], b);
    }
  }

  // ---- to final coordinates
  float rMax = rankExtent;
  for (int c : csDeep) rMax = std::max(rMax, cbox[c].bottom);
  auto tf = [&](D2D1_POINT_2F p) -> D2D1_POINT_2F {
    switch (f.dir) {
      case 1: return {p.x, rMax - p.y};
      case 2: return {p.y, p.x};
      case 3: return {rMax - p.y, p.x};
      default: return p;
    }
  };
  auto tfRect = [&](D2D1_RECT_F r) {
    D2D1_POINT_2F a = tf({r.left, r.top}), b = tf({r.right, r.bottom});
    return D2D1_RECT_F{std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y)};
  };
  std::vector<D2D1_RECT_F> nrect(NN);
  for (int n = 0; n < NN; n++) {
    D2D1_POINT_2F c = tf({L[n].x, L[n].y});
    nrect[n] = {c.x - geom[n].w / 2, c.y - geom[n].h / 2, c.x + geom[n].w / 2, c.y + geom[n].h / 2};
  }
  std::vector<D2D1_RECT_F> crect(NC);
  for (int c = 0; c < NC; c++) crect[c] = tfRect(cbox[c]);

  // ---- edges: ports spread along the node sides, then smooth curves through the dummies
  struct EdgeOut {
    std::vector<D2D1_POINT_2F> pts;
    D2D1_POINT_2F labelC{};
    bool hasLabel = false;
    bool labelMoved = false;  // its label's own layer was inside a subgraph it leaves or enters (see below)
    D2D1_POINT_2F labelLayer{};  // (then: where the layout put it)
  };
  std::vector<EdgeOut> eout(f.edges.size());
  std::vector<float> outPort(chains.size(), 0), inPort(chains.size(), 0);
  {
    std::vector<std::vector<std::pair<float, int>>> outs(NN), ins(NN);
    for (size_t ci = 0; ci < chains.size(); ci++) {
      auto& ch = chains[ci].nodes;
      int u = ch.front(), v = ch.back();
      int nu = ch[1], nv = ch[ch.size() - 2];
      float du = (L[nu].x - L[u].x) * L[u].hb / std::max(1.f, L[nu].y - L[u].y);
      float dv = (L[nv].x - L[v].x) * L[v].ht / std::max(1.f, L[v].y - L[nv].y);
      outs[u].push_back({du, (int)ci});
      ins[v].push_back({dv, (int)ci});
    }
    auto spread = [&](int n, std::vector<std::pair<float, int>>& ps, std::vector<float>& res) {
      if (ps.empty()) return;
      uint8_t sh = geom[n].shape;
      float half = loopBase[n];
      float lim = half * (sh == S_Diamond || sh == S_Circle || sh == S_DCircle ? 0.3f : sh == S_Hex || sh == S_Stadium ? 0.55f : 0.72f);
      std::sort(ps.begin(), ps.end());
      size_t m = ps.size();
      float s = m > 1 ? std::min(10 * k, 2 * lim / (m - 1)) : 0;
      std::vector<float> x(m);
      float want = 0;
      for (size_t i = 0; i < m; i++) {
        x[i] = std::clamp(ps[i].first, -lim, lim);
        if (i && x[i] < x[i - 1] + s) x[i] = x[i - 1] + s;
        want += std::clamp(ps[i].first, -lim, lim);
      }
      want /= m;
      float have = 0;
      for (float v : x) have += v;
      have /= m;
      float lo = -lim - x.front(), hi = lim - x.back();
      float shift = lo <= hi ? std::clamp(want - have, lo, hi) : -(x.front() + x.back()) / 2;
      for (size_t i = 0; i < m; i++) res[ps[i].second] = x[i] + shift;
    };
    for (int n = 0; n < NN; n++) {
      spread(n, outs[n], outPort);
      spread(n, ins[n], inPort);
    }
  }
  for (size_t ci = 0; ci < chains.size(); ci++) {
    auto& ch = chains[ci];
    FEdge& e = f.edges[ch.edge];
    int u = ch.nodes.front(), v = ch.nodes.back();
    std::vector<D2D1_POINT_2F> P;
    float ou = outPort[ci], iv = inPort[ci];
    P.push_back({L[u].x + ou, L[u].y + Reach(geom[u], lr, ou)});
    // (a node with notes beside it: straight out of the room they take along the rank axis, then curve)
    if (L[u].rk > P.back().y - L[u].y + 1) P.push_back({L[u].x + ou, L[u].y + L[u].rk});
    for (size_t j = 1; j + 1 < ch.nodes.size(); j++) {
      LNode& dn = L[ch.nodes[j]];
      float t = T[dn.layer] / 2;
      if (t > 0.5f) {
        P.push_back({dn.x, dn.y - t});
        P.push_back({dn.x, dn.y + t});
      } else P.push_back({dn.x, dn.y});
    }
    if (float rv = Reach(geom[v], lr, iv); L[v].rk > rv + 1) P.push_back({L[v].x + iv, L[v].y - L[v].rk});
    P.push_back({L[v].x + iv, L[v].y - Reach(geom[v], lr, iv)});
    std::vector<D2D1_POINT_2F> out;
    for (size_t j = 0; j + 1 < P.size(); j++) {
      D2D1_POINT_2F a = P[j], b = P[j + 1];
      std::vector<D2D1_POINT_2F> seg;
      if (std::abs(a.x - b.x) < 0.5f || b.y - a.y < 1) seg = {a, b};
      else {
        float dy = (b.y - a.y) * 0.5f;
        seg = Cubic(a, {a.x, a.y + dy}, {b.x, b.y - dy}, b, 16);
      }
      for (size_t q = out.empty() ? 0 : 1; q < seg.size(); q++) out.push_back(seg[q]);
    }
    for (auto& p : out) p = tf(p);
    if (rev[ch.edge]) std::reverse(out.begin(), out.end());
    // a subgraph end: stop at its box
    std::vector<D2D1_RECT_F> cut;  // (the boxes it was cut at)
    if (e.cb >= 0 && live(e.cb)) {
      const D2D1_RECT_F& r = crect[e.cb];
      for (size_t j = 1; j < out.size(); j++)
        if (Inside(r, out[j]) && !Inside(r, out[j - 1])) {
          out[j] = CrossRect(r, out[j - 1], out[j]);
          out.resize(j + 1);
          cut.push_back(r);
          break;
        }
    }
    if (e.ca >= 0 && live(e.ca)) {
      const D2D1_RECT_F& r = crect[e.ca];
      for (size_t j = out.size() - 1; j > 0; j--)
        if (Inside(r, out[j - 1]) && !Inside(r, out[j])) {
          out[j - 1] = CrossRect(r, out[j], out[j - 1]);
          out.erase(out.begin(), out.begin() + (j - 1));
          cut.push_back(r);
          break;
        }
    }
    if (ch.label >= 0) {
      eout[ch.edge].hasLabel = true;
      D2D1_POINT_2F c = tf({L[ch.label].x, L[ch.label].y});
      // its layer was inside the subgraph, on the part cut away (a line leaving a composite state back up to the
      // state above it): the label goes on the middle of the line that is drawn instead of floating in the box
      bool lost = false;
      for (auto& r : cut) lost = lost || Inside(r, c);
      if (lost && out.size() >= 2) {
        eout[ch.edge].labelMoved = true;
        eout[ch.edge].labelLayer = c;
        float len = 0;
        for (size_t j = 1; j < out.size(); j++) len += std::hypot(out[j].x - out[j - 1].x, out[j].y - out[j - 1].y);
        float at = len / 2;
        c = out.front();
        for (size_t j = 1; j < out.size(); j++) {
          float sl = std::hypot(out[j].x - out[j - 1].x, out[j].y - out[j - 1].y);
          if (sl >= at && sl > 0) {
            c = {out[j - 1].x + (out[j].x - out[j - 1].x) * at / sl, out[j - 1].y + (out[j].y - out[j - 1].y) * at / sl};
            break;
          }
          at -= sl;
          c = out[j];
        }
      }
      eout[ch.edge].labelC = c;
    }
    eout[ch.edge].pts = std::move(out);
  }
  for (int n = 0; n < NN; n++) {
    for (size_t j = 0; j < selfLoops[n].size(); j++) {
      int ei = selfLoops[n][j];
      float rh = L[n].ht, ext = 26 * k + 14 * k * j;
      float o = rh * 0.6f;
      float rx = L[n].x + Reach(geom[n], !lr, o);
      D2D1_POINT_2F p0{rx, L[n].y - o}, p3{rx, L[n].y + o};
      auto pts = Cubic(p0, {p0.x + ext * 1.33f, p0.y - rh * 0.35f}, {p3.x + ext * 1.33f, p3.y + rh * 0.35f}, p3, 20);
      for (auto& p : pts) p = tf(p);
      eout[ei].pts = std::move(pts);
      if (edgeLabelIdx[ei] >= 0) {
        float lw = lr ? edgeLabels[ei].h : edgeLabels[ei].w;
        eout[ei].hasLabel = true;
        eout[ei].labelC = tf({L[n].x + loopBase[n] + ext + 4 * k + lw / 2, L[n].y});
      }
    }
  }

  // ---- labels moved onto the short line between a subgraph and a node (above): another label there (the line the
  // other way, mostly) or a node is not covered; beside the line then, on the side that is free
  for (size_t i = 0; i < eout.size(); i++) {
    if (!eout[i].labelMoved || edgeLabelIdx[i] < 0 || eout[i].pts.size() < 2) continue;
    const Label& lb = edgeLabels[i];
    D2D1_POINT_2F c0 = eout[i].labelC, a = eout[i].pts.front(), b = eout[i].pts.back();
    bool vert = std::abs(b.y - a.y) >= std::abs(b.x - a.x);
    auto rectAt = [&](D2D1_POINT_2F c) {
      return D2D1_RECT_F{c.x - lb.w / 2 - 3 * k, c.y - lb.h / 2 - 1 * k, c.x + lb.w / 2 + 3 * k, c.y + lb.h / 2 + 1 * k};
    };
    auto isFree = [&](D2D1_POINT_2F c) {
      D2D1_RECT_F r = rectAt(c);
      auto ov = [&](const D2D1_RECT_F& q) { return r.left < q.right && q.left < r.right && r.top < q.bottom && q.top < r.bottom; };
      for (size_t j = 0; j < eout.size(); j++) {
        if (j == i || !eout[j].hasLabel || edgeLabelIdx[j] < 0) continue;
        const Label& o = edgeLabels[j];
        D2D1_POINT_2F p = eout[j].labelC;
        if (ov({p.x - o.w / 2 - 3 * k, p.y - o.h / 2 - 1 * k, p.x + o.w / 2 + 3 * k, p.y + o.h / 2 + 1 * k})) return false;
      }
      for (int n = 0; n < NN; n++)
        if (ov(nrect[n])) return false;
      return true;
    };
    if (isFree(c0)) continue;
    float sx = vert ? lb.w / 2 + 6 * k : 0, sy = vert ? 0 : lb.h / 2 + 6 * k;
    bool done = false;
    for (float side : {1.f, -1.f})
      if (D2D1_POINT_2F c{c0.x + side * sx, c0.y + side * sy}; !done && isFree(c)) {
        eout[i].labelC = c;
        done = true;
      }
    if (!done) eout[i].labelC = eout[i].labelLayer;  // (no room by the line: where the layout made room for it)
  }

  // ---- end labels (class diagram multiplicities): beside the line near each end, on the side with fewer overlaps
  struct EndLabel {
    int label;
    D2D1_POINT_2F c;
    float w, h;
  };
  std::vector<EndLabel> endLabels;
  {
    auto ov = [](const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
      return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
    };
    std::vector<D2D1_RECT_F> placed;
    for (size_t i = 0; i < eout.size(); i++)
      if (eout[i].hasLabel) {
        const Label& lb = edgeLabels[i];
        D2D1_POINT_2F c = eout[i].labelC;
        placed.push_back({c.x - lb.w / 2, c.y - lb.h / 2, c.x + lb.w / 2, c.y + lb.h / 2});
      }
    for (size_t i = 0; i < f.edges.size(); i++) {
      FEdge& e = f.edges[i];
      auto& P = eout[i].pts;
      if (skip[i] || P.size() < 2 || (e.startText.empty() && e.endText.empty())) continue;
      for (int end = 0; end < 2; end++) {
        wstring t = CleanLabel(end ? e.endText : e.startText);
        if (t.empty()) continue;
        Label lb;
        int li = M.Make(t, 120 * k, 0.86f, false, &lb);
        D2D1_POINT_2F tip = end ? P.back() : P.front(), q = tip;
        for (size_t j = 1; j < P.size(); j++) {  // the line's direction a little way in
          q = end ? P[P.size() - 1 - j] : P[j];
          if (Dist(q, tip) >= 14 * k) break;
        }
        D2D1_POINT_2F u = Dir(tip, q), nn{-u.y, u.x};
        float along = std::abs(u.x) * lb.w / 2 + std::abs(u.y) * lb.h / 2;
        float across = std::abs(nn.x) * lb.w / 2 + std::abs(nn.y) * lb.h / 2;
        D2D1_POINT_2F best{};
        int bestScore = INT_MAX;
        for (float s : {1.f, -1.f}) {
          D2D1_POINT_2F c{tip.x + u.x * (5 * k + along) + nn.x * s * (8 * k + across),
                          tip.y + u.y * (5 * k + along) + nn.y * s * (8 * k + across)};
          D2D1_RECT_F r{c.x - lb.w / 2, c.y - lb.h / 2, c.x + lb.w / 2, c.y + lb.h / 2};
          int score = 0;
          for (auto& nr : nrect) score += ov(nr, r) ? 4 : 0;
          for (auto& pr : placed) score += ov(pr, r) ? 3 : 0;
          D2D1_RECT_F rr{r.left - 3 * k, r.top - 3 * k, r.right + 3 * k, r.bottom + 3 * k};
          for (size_t j = 0; j < eout.size(); j++)  // other lines through it (or close by)
            if (j != i && !skip[j] && SegmentsHit(eout[j].pts, rr)) score += 2;
          if (score < bestScore) bestScore = score, best = c;
        }
        placed.push_back({best.x - lb.w / 2, best.y - lb.h / 2, best.x + lb.w / 2, best.y + lb.h / 2});
        endLabels.push_back({li, best, lb.w, lb.h});
      }
    }
  }

  // ---- bounds, title, offset
  float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
  auto grow = [&](D2D1_RECT_F r) {
    bx0 = std::min(bx0, r.left), by0 = std::min(by0, r.top), bx1 = std::max(bx1, r.right), by1 = std::max(by1, r.bottom);
  };
  for (auto& r : nrect) grow(r);
  for (int n = 0; n < NN; n++)  // (notes beside a node)
    if (f.nodes[n].crossBefore > 0 || f.nodes[n].crossAfter > 0) {
      float rk = std::max({L[n].ht, L[n].hb, L[n].rk});
      grow(tfRect({L[n].x - L[n].hl, L[n].y - rk, L[n].x + L[n].hr, L[n].y + rk}));
    }
  for (int c : csDeep) grow(crect[c]);
  for (size_t i = 0; i < eout.size(); i++) {
    for (auto& p : eout[i].pts) grow({p.x, p.y, p.x, p.y});
    if (eout[i].hasLabel) {
      const Label& lb = edgeLabels[i];
      D2D1_POINT_2F c = eout[i].labelC;
      grow({c.x - lb.w / 2 - 3 * k, c.y - lb.h / 2 - 2 * k, c.x + lb.w / 2 + 3 * k, c.y + lb.h / 2 + 2 * k});
    }
  }
  for (auto& el : endLabels) grow({el.c.x - el.w / 2, el.c.y - el.h / 2, el.c.x + el.w / 2, el.c.y + el.h / 2});
  if (bx0 > bx1) bx0 = by0 = bx1 = by1 = 0;
  Label tl;
  wstring title = CleanLabel(f.title);
  int titleIdx = title.empty() ? -1 : M.Make(title, 1e4f, 1.15f, true, &tl);
  float margin = 8 * k, titleH = titleIdx >= 0 ? tl.h + 12 * k : 0;
  float W = std::max(bx1 - bx0, tl.w) + 2 * margin, Hh = by1 - by0 + 2 * margin + titleH;
  float ox = margin - bx0 + (W - 2 * margin - (bx1 - bx0)) / 2, oy = margin + titleH - by0;
  if (W > kMaxW || Hh > kMaxH) throw Fail{L"图太大: 无法在合理的尺寸内绘制"};
  auto mv = [&](D2D1_RECT_F r) { return D2D1_RECT_F{r.left + ox, r.top + oy, r.right + ox, r.bottom + oy}; };
  auto mvp = [&](D2D1_POINT_2F p) { return D2D1_POINT_2F{p.x + ox, p.y + oy}; };
  d.w = W;
  d.h = Hh;
  if (titleIdx >= 0) AddText(d, titleIdx, W / 2, margin + tl.h / 2);

  // ---- items: subgraphs, edges, nodes, edge labels
  std::vector<int> csOuter(csDeep.rbegin(), csDeep.rend());
  std::stable_sort(csOuter.begin(), csOuter.end(), [&](int a, int b) { return f.clusters[a].depth < f.clusters[b].depth; });
  for (int c : csOuter) {
    FCluster& cl = f.clusters[c];
    D2D1_RECT_F r = mv(crect[c]);
    Item& itm = AddShape(d, S_Round, r, ClusterFill, ClusterStroke, cl.style.strokeW >= 0 ? cl.style.strokeW * 0.75f : 1.f * k);
    itm.radius = 5 * k;
    itm.fill = cl.style.fill;
    itm.stroke = cl.style.stroke;
    itm.dash = cl.style.dash > 0 || cl.dashed ? 1 : 0;
    GCluster gc;
    gc.id = cl.id;
    gc.r = r;
    gc.members = members[c];
    d.clusters.push_back(std::move(gc));
  }
  for (size_t i = 0; i < f.edges.size(); i++) {
    FEdge& e = f.edges[i];
    if (skip[i] || eout[i].pts.size() < 2) continue;
    std::vector<D2D1_POINT_2F> pts;
    for (auto& p : eout[i].pts) pts.push_back(mvp(p));
    GEdge ge;
    ge.a = e.ca >= 0 ? -1 : e.a;
    ge.b = e.cb >= 0 ? -1 : e.b;
    ge.from = e.ca >= 0 ? f.clusters[e.ca].id : f.nodes[e.a].id;
    ge.to = e.cb >= 0 ? f.clusters[e.cb].id : f.nodes[e.b].id;
    ge.pts = pts;
    ge.reversed = rev[i];
    if (e.line != 3) {
      float sw = e.style.strokeW >= 0 ? std::max(0.5f, e.style.strokeW * 0.75f)
                                      : (e.line == 2 ? 2.8f : f.edgeWidth > 0 ? f.edgeWidth : 1.3f) * k;
      uint8_t dash = e.line == 1 || e.style.dash > 0 ? 1 : 0;
      AddEdgeLine(d, pts, e.head, e.tail, k * (e.line == 2 ? 1.15f : 1.f), sw, dash, EdgeLine, e.style.stroke);
    }
    if (eout[i].hasLabel && edgeLabelIdx[i] >= 0) {
      const Label& lb = edgeLabels[i];
      D2D1_POINT_2F c = mvp(eout[i].labelC);
      ge.hasLabel = true;
      ge.label = {c.x - lb.w / 2, c.y - lb.h / 2, c.x + lb.w / 2, c.y + lb.h / 2};
    }
    d.edges.push_back(std::move(ge));
  }
  // subgraph titles over the edges (on the box's colour: an edge entering the box passes under its title)
  for (int c : csOuter) {
    if (ctitleIdx[c] < 0) continue;
    FCluster& cl = f.clusters[c];
    D2D1_RECT_F r = mv(crect[c]);
    float cxt = r.left + 8 * k + ctitle[c].w / 2, cyt = r.top + 5 * k + ctitle[c].h / 2;  // (top left: edges mostly enter mid-box)
    const Label& lb = ctitle[c];
    Item& bg = AddShape(d, S_Round, {cxt - lb.w / 2 - 4 * k, cyt - lb.h / 2, cxt + lb.w / 2 + 4 * k, cyt + lb.h / 2}, ClusterFill,
                        ClusterFill, 0);
    bg.radius = 3 * k;
    bg.noStroke = true;
    bg.fill = cl.style.fill;
    AddText(d, ctitleIdx[c], cxt, cyt);
    Item& t = d.items.back();
    t.fillRole = ClusterText;
    t.fill = cl.style.color ? cl.style.color : cl.style.fill ? TextOn(cl.style.fill) : 0;
  }
  for (int n = 0; n < NN; n++) {
    FNode& fn = f.nodes[n];
    D2D1_RECT_F r = mv(nrect[n]);
    if (fn.fw > 0 && fn.fh > 0 && f.drawNode) f.drawNode(n, r);
    else {
      Item& itm = AddShape(d, geom[n].shape, r, NodeFill, NodeStroke, fn.style.strokeW >= 0 ? std::max(0.5f, fn.style.strokeW * 0.75f) : 1.2f * k);
      itm.radius = 5 * k;
      itm.fill = fn.style.fill;
      itm.stroke = fn.style.stroke;
      itm.dash = fn.style.dash > 0 ? 1 : 0;
    }
    if (geom[n].label >= 0) {
      float cxn = (r.left + r.right) / 2, cyn = (r.top + r.bottom) / 2;
      if (geom[n].shape == S_Cyl) cyn += std::clamp(geom[n].w / 2 * 0.15f, 3.f, 10.f) / 2;
      AddText(d, geom[n].label, cxn, cyn);
      Item& t = d.items.back();
      t.fillRole = NodeText;
      t.fill = fn.style.color ? fn.style.color : fn.style.fill ? TextOn(fn.style.fill) : 0;
    }
    GNode gn;
    gn.id = fn.id;
    gn.r = r;
    gn.layer = L[n].layer;
    gn.order = pos[n];
    gn.shape = geom[n].shape;
    d.nodes.push_back(std::move(gn));
  }
  for (size_t i = 0; i < f.edges.size(); i++) {
    if (skip[i] || !eout[i].hasLabel || edgeLabelIdx[i] < 0) continue;
    const Label& lb = edgeLabels[i];
    D2D1_POINT_2F c = mvp(eout[i].labelC);
    Item& bg = AddShape(d, S_Round, {c.x - lb.w / 2 - 3 * k, c.y - lb.h / 2 - 1 * k, c.x + lb.w / 2 + 3 * k, c.y + lb.h / 2 + 1 * k},
                        LabelBg, LabelBg, 0);
    bg.radius = 3 * k;
    bg.noStroke = true;
    AddText(d, edgeLabelIdx[i], c.x, c.y);
    d.items.back().fillRole = EdgeText;
  }
  for (auto& el : endLabels) {
    D2D1_POINT_2F c = mvp(el.c);
    AddText(d, el.label, c.x, c.y);
    d.items.back().fillRole = EdgeText;
  }
  d.type = f.type;
  d.stats = Format(L"layers %d, crossings %lld, sweeps %d, rank iters %d, x iters %d%s, %llu ms", nLayers, best, it,
                   nsIter, xIter, solved ? L"" : L" (packed)", NowMs() - t0);
}

// ================================================================ sequence diagrams
namespace {
struct SActor {
  wstring id, text;
  bool stick = false;
  int box = -1;
};
struct SEv {
  enum K : uint8_t { Msg, Note, Open, Else, End, Act, Deact, Num, Rect, BoxEnd } k = Msg;
  int a = -1, b = -1;
  wstring text, kind;
  uint8_t head = H_Arrow;
  bool dashed = false, both = false, plus = false, minus = false;
  int side = 0;  // notes: 0 left of, 1 right of, 2 over
  uint32_t color = 0;
  int num = 1, step = 1;
  bool numOn = true;
  int line = 0;
};
struct SBox {
  wstring title;
  uint32_t color = 0;
};
struct Seq {
  std::vector<SActor> actors;
  std::unordered_map<wstring, int> byId;
  std::vector<SEv> evs;
  std::vector<SBox> boxes;
  wstring title;
};

void ParseSeq(Seq& q, const std::vector<SrcLine>& lines) {
  std::vector<int> stack;  // 0 frame, 1 rect, 2 box
  int curBox = -1;
  auto actor = [&](std::wstring_view id0, int line) {
    wstring id = TrimW(id0);
    if (id.empty()) Throw(line, L"缺少参与者");
    auto it = q.byId.find(id);
    if (it != q.byId.end()) return it->second;
    if ((int)q.actors.size() >= kMaxActors) throw Fail{Format(L"图太大: 参与者超过 %d 个", kMaxActors)};
    SActor a;
    a.id = id;
    a.text = id;
    a.box = curBox;
    q.actors.push_back(a);
    q.byId[id] = (int)q.actors.size() - 1;
    return (int)q.actors.size() - 1;
  };
  auto push = [&](SEv e) {
    if ((int)q.evs.size() >= kMaxEvents) throw Fail{L"图太大: 消息过多"};
    q.evs.push_back(std::move(e));
  };
  for (auto& L : lines) {
    wstring s = TrimW(L.text);
    if (s.empty()) continue;
    if (!s.empty() && s.back() == ';') s = TrimW(s.substr(0, s.size() - 1));
    if (s.empty()) continue;
    std::wstring_view v(s);
    wstring lower = LowerW(s);
    SEv e;
    e.line = L.no;
    if (Kw(v, L"create")) {
      v.remove_prefix(6);
      s = TrimW(v);
      v = s;
    }
    if (Kw(v, L"participant") || Kw(v, L"actor")) {
      bool stick = v[0] == 'a';
      wstring rest = TrimW(v.substr(stick ? 5 : 11));
      size_t at = rest.find(L"@{");
      if (at != wstring::npos) {
        size_t close = rest.find('}', at);
        wstring meta = LowerW(rest.substr(at, close == wstring::npos ? wstring::npos : close - at));
        if (meta.find(L"actor") != wstring::npos) stick = true;
        rest = TrimW(rest.substr(0, at) + (close == wstring::npos ? L"" : rest.substr(close + 1)));
      }
      size_t as = wstring::npos;
      for (size_t i = 0; i + 3 < rest.size() + 1; i++)
        if (i > 0 && Sp(rest[i - 1]) && rest.compare(i, 2, L"as") == 0 && (i + 2 == rest.size() || Sp(rest[i + 2]))) {
          as = i;
          break;
        }
      wstring id = TrimW(as == wstring::npos ? rest : rest.substr(0, as));
      int a = actor(id, L.no);
      q.actors[a].stick = stick;
      if (as != wstring::npos) q.actors[a].text = TrimW(rest.substr(as + 2));
      if (curBox >= 0) q.actors[a].box = curBox;
      continue;
    }
    if (Kw(v, L"destroy") || Kw(v, L"links") || Kw(v, L"link") || Kw(v, L"properties") || Kw(v, L"details") ||
        Kw(v, L"accTitle", L":") || Kw(v, L"accDescr", L":{"))
      continue;
    if (Kw(v, L"title", L":")) {
      wstring t = TrimW(v.substr(5));
      if (!t.empty() && t[0] == ':') t = TrimW(t.substr(1));
      q.title = t;
      continue;
    }
    if (Kw(v, L"autonumber")) {
      e.k = SEv::Num;
      auto parts = Split(TrimW(v.substr(10)), L' ');
      std::vector<wstring> ps;
      for (auto& p : parts)
        if (!TrimW(p).empty()) ps.push_back(TrimW(p));
      if (!ps.empty() && LowerW(ps[0]) == L"off") e.numOn = false;
      else {
        if (ps.size() >= 1) e.num = std::clamp(_wtoi(ps[0].c_str()), 0, 1000000);
        if (ps.size() >= 2) e.step = std::clamp(_wtoi(ps[1].c_str()), 1, 1000);
      }
      push(e);
      continue;
    }
    if (Kw(v, L"activate") || Kw(v, L"deactivate")) {
      bool act = v[0] == 'a';
      e.k = act ? SEv::Act : SEv::Deact;
      e.a = actor(v.substr(act ? 8 : 10), L.no);
      push(e);
      continue;
    }
    if (KwI(v, L"note")) {
      wstring rest = TrimW(v.substr(4));
      wstring lr = LowerW(rest);
      if (lr.rfind(L"left of", 0) == 0) e.side = 0, rest = rest.substr(7);
      else if (lr.rfind(L"right of", 0) == 0) e.side = 1, rest = rest.substr(8);
      else if (lr.rfind(L"over", 0) == 0) e.side = 2, rest = rest.substr(4);
      else Throw(L.no, L"Note 需要 left of / right of / over");
      size_t colon = rest.find(':');
      wstring who = rest.substr(0, colon);
      e.text = colon == wstring::npos ? L"" : rest.substr(colon + 1);
      auto ids = Split(who, L',');
      e.a = actor(ids[0], L.no);
      e.b = ids.size() > 1 ? actor(ids[1], L.no) : e.a;
      e.k = SEv::Note;
      push(e);
      continue;
    }
    static const wchar_t* opens[] = {L"loop", L"alt", L"opt", L"par", L"critical", L"break"};
    bool opened = false;
    for (auto* o : opens)
      if (Kw(v, o)) {
        e.k = SEv::Open;
        e.kind = o;
        e.text = TrimW(v.substr(wcslen(o)));
        if (stack.size() >= (size_t)kMaxDepth) Throw(L.no, L"嵌套过深");
        stack.push_back(0);
        push(e);
        opened = true;
        break;
      }
    if (opened) continue;
    if (Kw(v, L"else") || Kw(v, L"and") || Kw(v, L"option")) {
      if (stack.empty() || stack.back() != 0) Throw(L.no, Format(L"\"%s\" 不在 alt / par / critical 块中", wstring(v.substr(0, v.find(' '))).c_str()));
      e.k = SEv::Else;
      e.text = TrimW(v.substr(v[0] == 'o' ? 6 : v[0] == 'e' ? 4 : 3));
      push(e);
      continue;
    }
    if (Kw(v, L"rect")) {
      e.k = SEv::Rect;
      uint32_t c = 0;
      if (ParseColor(TrimW(v.substr(4)), c)) e.color = c;
      if (stack.size() >= (size_t)kMaxDepth) Throw(L.no, L"嵌套过深");
      stack.push_back(1);
      push(e);
      continue;
    }
    if (Kw(v, L"box")) {
      if (curBox >= 0) Throw(L.no, L"box 不能嵌套");
      SBox b;
      wstring rest = TrimW(v.substr(3));
      // an optional colour first: a word, rgb(...) or #hex
      size_t endc = rest.rfind(L"rgb", 0) == 0 ? rest.find(')') : rest.find_first_of(L" \t");
      if (endc != wstring::npos && rest.rfind(L"rgb", 0) == 0) endc++;
      wstring first = rest.substr(0, endc);
      uint32_t c = 0;
      if (LowerW(first) == L"transparent") rest = TrimW(endc == wstring::npos ? L"" : rest.substr(endc));
      else if (ParseColor(first, c)) b.color = c, rest = TrimW(endc == wstring::npos ? L"" : rest.substr(endc));
      b.title = rest;
      q.boxes.push_back(b);
      curBox = (int)q.boxes.size() - 1;
      stack.push_back(2);
      continue;
    }
    if (s == L"end") {
      if (stack.empty()) Throw(L.no, L"多余的 \"end\"");
      int t = stack.back();
      stack.pop_back();
      if (t == 2) curBox = -1;
      else {
        e.k = SEv::End;
        push(e);
      }
      continue;
    }
    // message: A->>B: text
    size_t i = 0;
    for (; i < s.size(); i++)
      if (s[i] == '-' || (s[i] == '<' && s.compare(i, 3, L"<<-") == 0)) break;
    static const struct {
      const wchar_t* t;
      bool dashed, both;
      uint8_t head;
    } arrows[] = {{L"<<-->>", true, true, H_Arrow}, {L"<<->>", false, true, H_Arrow}, {L"-->>", true, false, H_Arrow},
                  {L"->>", false, false, H_Arrow},  {L"-->", true, false, H_None},   {L"->", false, false, H_None},
                  {L"--x", true, false, H_Cross},   {L"-x", false, false, H_Cross},  {L"--)", true, false, H_Open},
                  {L"-)", false, false, H_Open}};
    size_t alen = 0;
    if (i < s.size())
      for (auto& ar : arrows)
        if (s.compare(i, wcslen(ar.t), ar.t) == 0) {
          alen = wcslen(ar.t);
          e.dashed = ar.dashed;
          e.both = ar.both;
          e.head = ar.head;
          break;
        }
    if (!alen) Throw(L.no, Format(L"无法识别的语句 \"%s\"", s.substr(0, 30).c_str()));
    wstring left = TrimW(s.substr(0, i)), rest = TrimW(s.substr(i + alen));
    if (!rest.empty() && (rest[0] == '+' || rest[0] == '-')) {
      (rest[0] == '+' ? e.plus : e.minus) = true;
      rest = TrimW(rest.substr(1));
    }
    size_t colon = rest.find(':');
    wstring right = TrimW(rest.substr(0, colon));
    e.text = colon == wstring::npos ? L"" : rest.substr(colon + 1);
    if (left.empty() || right.empty()) Throw(L.no, L"消息缺少发送方或接收方");
    e.a = actor(left, L.no);
    e.b = actor(right, L.no);
    e.k = SEv::Msg;
    push(e);
  }
  if (!stack.empty()) Throw(0, L"Mermaid 语法错误: 块缺少 \"end\"");
}

void LayoutSeq(Seq& q, Measurer& M, Diagram& d) {
  const float k = M.fs / 14.f;
  d.type = 1;
  const int A = (int)q.actors.size();
  if (!A) throw Fail{L"Mermaid 语法错误: 时序图没有参与者"};
  std::vector<int> zs;
  size_t zmark = 0;
  auto Z = [&](int z) {
    while (zs.size() < d.items.size()) zs.push_back(z);
    zmark = d.items.size();
  };
  enum { Z_BG, Z_LIFE, Z_FRAME, Z_ACT, Z_MSG, Z_NOTE, Z_ACTOR };

  // ---- participants
  std::vector<Label> al(A);
  std::vector<int> ali(A);
  std::vector<float> aw(A), ah(A);
  float boxH = 0, stickH = 0;
  for (int a = 0; a < A; a++) {
    ali[a] = M.Make(CleanLabel(q.actors[a].text), 160 * k, 1, false, &al[a]);
    if (q.actors[a].stick) {
      aw[a] = std::max(al[a].w + 8 * k, 44 * k);
      ah[a] = 38 * k + al[a].h;
      stickH = std::max(stickH, ah[a]);
    } else {
      aw[a] = std::max(al[a].w + 28 * k, 96 * k);
      ah[a] = std::max(al[a].h, M.fs * 1.2f) + 20 * k;
      boxH = std::max(boxH, ah[a]);
    }
  }
  for (int a = 0; a < A; a++)
    if (!q.actors[a].stick) ah[a] = boxH;
  float rowH = std::max(boxH, stickH);

  // ---- labels of the events
  std::vector<int> evLabel(q.evs.size(), -1);
  std::vector<Label> evL(q.evs.size());
  for (size_t i = 0; i < q.evs.size(); i++) {
    SEv& e = q.evs[i];
    wstring t = CleanLabel(e.text);
    if (e.k == SEv::Msg) evLabel[i] = M.Make(t, 260 * k, 1, false, &evL[i]);
    else if (e.k == SEv::Note) evLabel[i] = M.Make(t, 200 * k, 1, false, &evL[i]);
    else if ((e.k == SEv::Open || e.k == SEv::Else) && !t.empty()) evLabel[i] = M.Make(L"[" + t + L"]", 300 * k, 0.93f, false, &evL[i]);
  }

  // ---- horizontal: room for the labels between lifelines
  bool numbered = false;
  for (auto& e : q.evs)
    if (e.k == SEv::Num && e.numOn) numbered = true;
  struct Need {
    int i, j;
    float d;
  };
  std::vector<Need> needs;
  float leftNeed = 0;
  for (size_t i = 0; i < q.evs.size(); i++) {
    SEv& e = q.evs[i];
    float lw = evL[i].w;
    if (e.k == SEv::Msg) {
      if (e.a == e.b) {
        float need = lw + 26 * k + (numbered ? 18 * k : 0);
        if (e.a + 1 < A) needs.push_back({e.a, e.a + 1, need + 14 * k});
      } else needs.push_back({std::min(e.a, e.b), std::max(e.a, e.b), lw + 30 * k + (numbered ? 18 * k : 0)});
    } else if (e.k == SEv::Note) {
      float nw = lw + 20 * k;
      if (e.side == 0) {
        if (e.a > 0) needs.push_back({e.a - 1, e.a, nw + 24 * k});
        else leftNeed = std::max(leftNeed, nw + 16 * k);
      } else if (e.side == 1) {
        if (e.a + 1 < A) needs.push_back({e.a, e.a + 1, nw + 24 * k});
      } else {
        int a = std::min(e.a, e.b), b = std::max(e.a, e.b);
        if (a == b) {
          if (a > 0) needs.push_back({a - 1, a, nw / 2 + 16 * k});
          if (a + 1 < A) needs.push_back({a, a + 1, nw / 2 + 16 * k});
          leftNeed = a == 0 ? std::max(leftNeed, nw / 2) : leftNeed;
        } else needs.push_back({a, b, nw - 50 * k});
      }
    }
  }
  std::vector<float> cx(A, 0);
  {
    std::vector<float> g(std::max(0, A - 1));
    for (int i = 0; i + 1 < A; i++) g[i] = (aw[i] + aw[i + 1]) / 2 + 28 * k;
    std::stable_sort(needs.begin(), needs.end(), [](const Need& a, const Need& b) { return a.j - a.i < b.j - b.i; });
    for (auto& n : needs) {
      float cur = 0;
      for (int i = n.i; i < n.j; i++) cur += g[i];
      if (cur < n.d) {
        float add = (n.d - cur) / (n.j - n.i);
        for (int i = n.i; i < n.j; i++) g[i] += add;
      }
    }
    cx[0] = std::max(aw[0] / 2, leftNeed);
    for (int i = 1; i < A; i++) cx[i] = cx[i - 1] + g[i - 1];
  }

  // ---- vertical pass
  bool anyBoxTitle = false;
  for (auto& b : q.boxes)
    if (!b.title.empty()) anyBoxTitle = true;
  Label tl;
  wstring title = CleanLabel(q.title);
  int titleIdx = title.empty() ? -1 : M.Make(title, 1e4f, 1.15f, true, &tl);
  float top = (titleIdx >= 0 ? tl.h + 14 * k : 0) + (q.boxes.empty() ? 0 : anyBoxTitle ? M.fs * 1.4f + 10 * k : 8 * k);
  float y = top + rowH + 18 * k;
  float lastLine = -1;
  struct Bar {
    int a;
    float y0, y1;
    int level;
  };
  std::vector<Bar> bars;
  std::vector<std::vector<float>> act(A);
  auto barEdge = [&](int a, bool right) {  // the outer edge of a's top activation bar (or its lifeline)
    size_t s = act[a].size();
    if (!s) return cx[a];
    float c = cx[a] + (s - 1) * 5 * k;
    return right ? c + 5 * k : c - 5 * k;
  };
  struct Frame {
    int ev;
    bool rect;
    uint32_t color;
    float top, bottom = 0;
    std::vector<std::pair<float, int>> sections;  // (y, label event)
    float minX = 1e9f, maxX = -1e9f, cminX = 1e9f, cmaxX = -1e9f;
    int inner = 0;
  };
  std::vector<Frame> open, done;
  auto touch = [&](float x0, float x1) {
    for (auto& f : open) f.minX = std::min(f.minX, x0), f.maxX = std::max(f.maxX, x1);
  };
  int num = 1, step = 1;
  bool numOn = false;
  struct MsgOut {
    int ev;
    std::vector<D2D1_POINT_2F> pts;
    float textY;
    float x1, x2;
    int number;
  };
  std::vector<MsgOut> msgs;
  struct NoteOut {
    int ev;
    D2D1_RECT_F r;
  };
  std::vector<NoteOut> notes;
  for (size_t i = 0; i < q.evs.size(); i++) {
    SEv& e = q.evs[i];
    const Label& lb = evL[i];
    switch (e.k) {
      case SEv::Num:
        numOn = e.numOn;
        num = e.num;
        step = e.step;
        break;
      case SEv::Msg: {
        MsgOut m;
        m.ev = (int)i;
        m.number = numOn ? num : -1;
        if (numOn) num += step;
        if (e.a == e.b) {
          float x0 = barEdge(e.a, true);
          if (e.plus) act[e.a].push_back(0);  // (start set below)
          m.textY = y + 4 * k + lb.h / 2;
          float ly = y + lb.h + 8 * k;
          if (e.plus) act[e.a].back() = ly + 20 * k;
          float x3 = barEdge(e.a, true);
          m.pts = Cubic({x0, ly}, {x0 + 58 * k, ly - 2 * k}, {x0 + 58 * k, ly + 22 * k}, {x3, ly + 20 * k}, 20);
          m.x1 = x0, m.x2 = x0;
          touch(x0, x0 + std::max(40 * k, lb.w + 14 * k + (numOn ? 18 * k : 0)));
          lastLine = ly + 20 * k;
          y = lastLine + 12 * k;
        } else {
          bool right = cx[e.b] > cx[e.a];
          float x1 = barEdge(e.a, right);
          m.textY = y + 4 * k + lb.h / 2;
          float ly = y + (lb.h > 0 ? lb.h + 9 * k : 6 * k);
          if (e.plus) act[e.b].push_back(ly);
          float x2 = barEdge(e.b, !right);
          m.pts = {{x1, ly}, {x2, ly}};
          m.x1 = x1, m.x2 = x2;
          touch(std::min(x1, x2), std::max(x1, x2));
          lastLine = ly;
          y = ly + 14 * k;
        }
        if (e.minus && !act[e.a].empty()) {
          bars.push_back({e.a, act[e.a].back(), lastLine, (int)act[e.a].size() - 1});
          act[e.a].pop_back();
        }
        msgs.push_back(std::move(m));
        break;
      }
      case SEv::Note: {
        y += 4 * k;
        float w = lb.w + 20 * k, h = std::max(lb.h, M.fs * 1.2f) + 14 * k;
        D2D1_RECT_F r;
        if (e.side == 0) {
          float rx = barEdge(e.a, false) - 8 * k;
          r = {rx - w, y, rx, y + h};
        } else if (e.side == 1) {
          float lx = barEdge(e.a, true) + 8 * k;
          r = {lx, y, lx + w, y + h};
        } else {
          float a = std::min(cx[e.a], cx[e.b]), b = std::max(cx[e.a], cx[e.b]);
          float l = a - (a == b ? 0 : 28 * k), rr = b + (a == b ? 0 : 28 * k);
          if (rr - l < w) {
            float m = (l + rr) / 2;
            l = m - w / 2, rr = m + w / 2;
          }
          r = {l, y, rr, y + h};
        }
        notes.push_back({(int)i, r});
        touch(r.left, r.right);
        y += h + 10 * k;
        break;
      }
      case SEv::Open:
      case SEv::Rect: {
        Frame f;
        f.ev = (int)i;
        f.rect = e.k == SEv::Rect;
        f.color = e.color;
        y += f.rect ? 4 * k : 8 * k;
        f.top = y;
        if (!f.rect) {
          Label kl;
          M.Make(e.kind, 1000, 0.86f, true, &kl);
          y += std::max(kl.h + 8 * k, evL[i].h + 4 * k) + 8 * k;
        } else y += 8 * k;
        open.push_back(std::move(f));
        break;
      }
      case SEv::Else: {
        if (open.empty()) break;
        y += 6 * k;
        open.back().sections.push_back({y, (int)i});
        y += (evL[i].h > 0 ? evL[i].h + 8 * k : 4 * k) + 6 * k;
        break;
      }
      case SEv::End: {
        if (open.empty()) break;
        Frame f = std::move(open.back());
        open.pop_back();
        y += f.rect ? 6 * k : 8 * k;
        f.bottom = y;
        y += f.rect ? 4 * k : 8 * k;
        if (!open.empty()) {
          open.back().inner = std::max(open.back().inner, f.inner + 1);
          open.back().cminX = std::min({open.back().cminX, f.cminX, f.minX});
          open.back().cmaxX = std::max({open.back().cmaxX, f.cmaxX, f.maxX});
        }
        done.push_back(std::move(f));
        break;
      }
      case SEv::Act:
        act[e.a].push_back(lastLine >= 0 ? lastLine : y);
        break;
      case SEv::Deact:
        if (!act[e.a].empty()) {
          float y1 = lastLine >= 0 ? lastLine : y;
          bars.push_back({e.a, act[e.a].back(), std::max(y1, act[e.a].back() + 8 * k), (int)act[e.a].size() - 1});
          act[e.a].pop_back();
        }
        break;
      default: break;
    }
  }
  float yEnd = y + 6 * k;
  for (int a = 0; a < A; a++)
    while (!act[a].empty()) {
      bars.push_back({a, act[a].back(), yEnd, (int)act[a].size() - 1});
      act[a].pop_back();
    }
  float bottomTop = yEnd + 10 * k;

  // ---- items
  // participant boxes (groups)
  for (int b = 0; b < (int)q.boxes.size(); b++) {
    float x0 = 1e9f, x1 = -1e9f;
    for (int a = 0; a < A; a++)
      if (q.actors[a].box == b) x0 = std::min(x0, cx[a] - aw[a] / 2), x1 = std::max(x1, cx[a] + aw[a] / 2);
    if (x0 > x1) continue;
    float ty = top - (anyBoxTitle ? M.fs * 1.4f + 6 * k : 6 * k);
    Item& it = AddShape(d, S_Rect, {x0 - 8 * k, ty, x1 + 8 * k, bottomTop + rowH + 6 * k}, ClusterFill, ClusterStroke, 1 * k);
    it.fill = q.boxes[b].color;
    it.noStroke = q.boxes[b].color != 0;
    if (!q.boxes[b].title.empty()) {
      int li = M.Make(CleanLabel(q.boxes[b].title), x1 - x0 + 16 * k, 0.93f, true);
      if (li >= 0) AddText(d, li, (x0 + x1) / 2, ty + 4 * k + d.labels[li].h / 2), d.items.back().fillRole = ClusterText,
                   d.items.back().fill = q.boxes[b].color ? TextOn(q.boxes[b].color) : 0;
    }
  }
  // rect backgrounds
  for (auto& f : done)
    if (f.rect) {
      float x0 = std::min(f.minX, f.cminX), x1 = std::max(f.maxX, f.cmaxX);
      if (x0 > x1) x0 = cx[0] - aw[0] / 2, x1 = cx[A - 1] + aw[A - 1] / 2;
      float m = 14 * k + f.inner * 8 * k;
      Item& it = AddShape(d, S_Rect, {x0 - m, f.top, x1 + m, f.bottom}, ClusterFill, ClusterStroke, 0);
      it.noStroke = true;
      if (f.color) it.fill = f.color;
    }
  Z(Z_BG);
  // lifelines
  for (int a = 0; a < A; a++) AddLine(d, {{cx[a], top + rowH}, {cx[a], bottomTop}}, Lifeline, 1 * k, 1);
  Z(Z_LIFE);
  // activation bars
  for (auto& b : bars) {
    float c = cx[b.a] + b.level * 5 * k;
    AddShape(d, S_Rect, {c - 5 * k, b.y0, c + 5 * k, std::max(b.y1, b.y0 + 6 * k)}, ActFill, ActStroke, 1 * k);
  }
  Z(Z_ACT);
  // frames
  for (auto& f : done) {
    if (f.rect) continue;
    SEv& e = q.evs[f.ev];
    float x0 = std::min(f.minX - 22 * k - f.inner * 10 * k, f.cminX - 10 * k);
    float x1 = std::max(f.maxX + 22 * k + f.inner * 10 * k, f.cmaxX + 10 * k);
    if (f.minX > f.maxX && f.cminX > f.cmaxX) x0 = cx[0] - aw[0] / 2, x1 = cx[A - 1] + aw[A - 1] / 2;
    Label kl;
    int kli = M.Make(e.kind, 1000, 0.86f, true, &kl);
    float tabW = kl.w + 16 * k, tabH = kl.h + 8 * k;
    float condW = evL[f.ev].w;
    if (x1 - x0 < tabW + condW + 24 * k) x1 = x0 + tabW + condW + 24 * k;
    Item& fr = AddShape(d, S_Rect, {x0, f.top, x1, f.bottom}, FrameTabFill, FrameStroke, 1 * k);
    fr.noFill = true;
    AddShape(d, S_Tab, {x0, f.top, x0 + tabW, f.top + tabH}, FrameTabFill, FrameStroke, 1 * k);
    AddText(d, kli, x0 + tabW / 2, f.top + tabH / 2);
    d.items.back().fillRole = FrameText;
    if (evLabel[f.ev] >= 0) {
      AddTextLeft(d, evLabel[f.ev], x0 + tabW + 8 * k, f.top + tabH / 2);
      d.items.back().fillRole = FrameText;
    }
    for (auto& [sy, li] : f.sections) {
      AddLine(d, {{x0, sy}, {x1, sy}}, FrameStroke, 1 * k, 1);
      if (evLabel[li] >= 0) {
        AddText(d, evLabel[li], (x0 + x1) / 2, sy + 4 * k + evL[li].h / 2);
        d.items.back().fillRole = FrameText;
      }
    }
    GCluster gc;
    gc.id = e.kind;
    gc.r = {x0, f.top, x1, f.bottom};
    d.clusters.push_back(std::move(gc));
  }
  Z(Z_FRAME);
  // messages
  for (auto& m : msgs) {
    SEv& e = q.evs[m.ev];
    auto pts = m.pts;
    AddEdgeLine(d, pts, e.head, e.both ? e.head : H_None, k, 1.3f * k, e.dashed ? 1 : 0, EdgeLine, 0);
    if (evLabel[m.ev] >= 0) {
      if (e.a == e.b) AddTextLeft(d, evLabel[m.ev], m.x1 + 8 * k + (m.number >= 0 ? 16 * k : 0), m.textY);
      else AddText(d, evLabel[m.ev], (m.x1 + m.x2) / 2, m.textY);
      d.items.back().fillRole = EdgeText;
    }
    if (m.number >= 0) {
      float r = 8 * k;
      D2D1_POINT_2F c = m.pts.front();
      AddShape(d, S_Ellipse, {c.x - r, c.y - r, c.x + r, c.y + r}, NumFill, NumFill, 0).noStroke = true;
      Label nl;
      int ni = M.Make(std::to_wstring(m.number), 100 * k, m.number >= 100 ? 0.6f : 0.72f, true, &nl);
      AddText(d, ni, c.x, c.y);
      d.items.back().fillRole = NumText;
    }
    GEdge ge;
    ge.from = q.actors[e.a].id;
    ge.to = q.actors[e.b].id;
    ge.pts = m.pts;
    if (evLabel[m.ev] >= 0) {
      const Label& lb = evL[m.ev];
      ge.hasLabel = true;
      float lx = e.a == e.b ? m.x1 + 8 * k + (m.number >= 0 ? 16 * k : 0) : (m.x1 + m.x2) / 2 - lb.w / 2;
      ge.label = {lx, m.textY - lb.h / 2, lx + lb.w, m.textY + lb.h / 2};
    }
    d.edges.push_back(std::move(ge));
  }
  Z(Z_MSG);
  for (auto& n : notes) {
    Item& it = AddShape(d, S_Rect, n.r, NoteFill, NoteStroke, 1 * k);
    (void)it;
    AddText(d, evLabel[n.ev], (n.r.left + n.r.right) / 2, (n.r.top + n.r.bottom) / 2);
    if (evLabel[n.ev] >= 0) d.items.back().fillRole = NoteText;
    GNode gn;
    gn.id = L"note";
    gn.r = n.r;
    d.nodes.push_back(std::move(gn));
  }
  Z(Z_NOTE);
  // participants, top and bottom
  for (int row = 0; row < 2; row++) {
    float ty = row == 0 ? top : bottomTop;
    for (int a = 0; a < A; a++) {
      if (q.actors[a].stick) {
        float c = cx[a], t0 = ty + (row == 0 ? rowH - ah[a] : 0);
        float hr = 7 * k;
        AddShape(d, S_Ellipse, {c - hr, t0 + 1 * k, c + hr, t0 + 1 * k + 2 * hr}, ActorFill, ActorStroke, 1.3f * k);
        AddLine(d, {{c, t0 + 1 * k + 2 * hr}, {c, t0 + 27 * k}}, ActorStroke, 1.3f * k);
        AddLine(d, {{c - 11 * k, t0 + 20 * k}, {c + 11 * k, t0 + 20 * k}}, ActorStroke, 1.3f * k);
        AddLine(d, {{c - 10 * k, t0 + 36 * k}, {c, t0 + 27 * k}, {c + 10 * k, t0 + 36 * k}}, ActorStroke, 1.3f * k);
        AddText(d, ali[a], c, t0 + 38 * k + al[a].h / 2);
        d.items.back().fillRole = ActorText;
        if (row == 0) {
          GNode gn;
          gn.id = q.actors[a].id;
          gn.r = {c - aw[a] / 2, t0, c + aw[a] / 2, t0 + ah[a]};
          d.nodes.push_back(std::move(gn));
        }
      } else {
        D2D1_RECT_F r{cx[a] - aw[a] / 2, ty + (rowH - ah[a]) * (row == 0 ? 1 : 0), cx[a] + aw[a] / 2, 0};
        r.bottom = r.top + ah[a];
        Item& it = AddShape(d, S_Round, r, ActorFill, ActorStroke, 1.2f * k);
        it.radius = 3 * k;
        AddText(d, ali[a], cx[a], (r.top + r.bottom) / 2);
        d.items.back().fillRole = ActorText;
        if (row == 0) {
          GNode gn;
          gn.id = q.actors[a].id;
          gn.r = r;
          d.nodes.push_back(std::move(gn));
        }
      }
    }
  }
  Z(Z_ACTOR);
  // draw order
  {
    std::vector<int> idx(d.items.size());
    for (size_t i = 0; i < idx.size(); i++) idx[i] = (int)i;
    std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) { return zs[a] < zs[b]; });
    std::vector<Item> sorted;
    sorted.reserve(idx.size());
    for (int i : idx) sorted.push_back(std::move(d.items[i]));
    d.items = std::move(sorted);
  }
  // bounds: shift to the margin
  float x0 = 1e9f, x1 = -1e9f, y1 = bottomTop + rowH;
  for (auto& it : d.items) {
    if (it.kind == Item::Line || it.kind == Item::Polygon)
      for (auto& p : it.pts) x0 = std::min(x0, p.x), x1 = std::max(x1, p.x);
    else x0 = std::min(x0, it.r.left), x1 = std::max(x1, it.r.right), y1 = std::max(y1, it.r.bottom);
  }
  float margin = 8 * k;
  if (titleIdx >= 0) {
    float cxm = (x0 + x1) / 2;
    if (tl.w > x1 - x0) x0 = cxm - tl.w / 2, x1 = cxm + tl.w / 2;
    AddText(d, titleIdx, cxm, tl.h / 2);
  }
  float ox = margin - x0, oy = margin;
  for (auto& it : d.items) {
    it.r = {it.r.left + ox, it.r.top + oy, it.r.right + ox, it.r.bottom + oy};
    for (auto& p : it.pts) p = {p.x + ox, p.y + oy};
  }
  auto mvr = [&](D2D1_RECT_F& r) { r = {r.left + ox, r.top + oy, r.right + ox, r.bottom + oy}; };
  for (auto& r : d.texts) mvr(r);
  for (auto& n : d.nodes) mvr(n.r);
  for (auto& c : d.clusters) mvr(c.r);
  for (auto& e : d.edges) {
    mvr(e.label);
    for (auto& p : e.pts) p = {p.x + ox, p.y + oy};
  }
  d.w = x1 - x0 + 2 * margin;
  d.h = y1 + 2 * margin;
  if (d.w > kMaxW || d.h > kMaxH) throw Fail{L"图太大: 无法在合理的尺寸内绘制"};
  d.stats = Format(L"participants %d, events %d", A, (int)q.evs.size());
}
}  // namespace

// ================================================================ build
std::shared_ptr<Diagram> Build(const std::string& utf8, float fontSize, IDWriteFactory* dw, std::wstring* error) {
  auto setErr = [&](const wstring& m) {
    if (error) *error = m;
  };
  if (!dw) return setErr(L"Mermaid: DirectWrite 不可用"), nullptr;
  if (utf8.size() > kMaxText) return setErr(Format(L"图太大: 源文本超过 %d KB", (int)(kMaxText / 1024))), nullptr;
  try {
    wstring text = Widen(utf8);
    if (!text.empty() && text[0] == 0xFEFF) text.erase(0, 1);
    std::vector<SrcLine> lines;
    {
      size_t a = 0;
      int no = 1;
      while (a <= text.size()) {
        size_t b = text.find('\n', a);
        wstring l = text.substr(a, b == wstring::npos ? wstring::npos : b - a);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        for (auto& c : l)
          if (c == 0) c = ' ';
        lines.push_back({l, no++});
        if (b == wstring::npos) break;
        a = b + 1;
      }
    }
    // front matter (--- title: x ---), directives and comments
    wstring fmTitle;
    size_t i = 0;
    while (i < lines.size() && TrimW(lines[i].text).empty()) i++;
    if (i < lines.size() && TrimW(lines[i].text) == L"---") {
      size_t j = i + 1;
      while (j < lines.size() && TrimW(lines[j].text) != L"---") j++;
      if (j < lines.size()) {
        for (size_t q = i + 1; q < j; q++) {
          wstring t = TrimW(lines[q].text);
          if (t.rfind(L"title:", 0) == 0) fmTitle = TrimW(t.substr(6));
        }
        if (fmTitle.size() >= 2 && (fmTitle[0] == '"' || fmTitle[0] == '\'') && fmTitle.back() == fmTitle[0])
          fmTitle = fmTitle.substr(1, fmTitle.size() - 2);
        i = j + 1;
      }
    }
    std::vector<SrcLine> body;
    for (; i < lines.size(); i++) {
      wstring t = TrimW(lines[i].text);
      if (t.empty() || t.rfind(L"%%", 0) == 0) continue;
      body.push_back({lines[i].text, lines[i].no});
    }
    if (body.empty()) return setErr(L"Mermaid 语法错误: 图表是空的"), nullptr;
    wstring header = TrimW(body[0].text);
    size_t e = 0;
    while (e < header.size() && !Sp(header[e]) && header[e] != ';') e++;
    wstring type = header.substr(0, e), lt = LowerW(type);
    auto d = std::make_shared<Diagram>();
    Measurer M;
    M.dw = dw;
    M.fs = std::clamp(fontSize, 4.f, 200.f);
    M.family = gfx::UiFont();
    M.d = d.get();
    d->k = M.fs / 14.f;
    std::vector<SrcLine> rest(body.begin() + 1, body.end());
    if (lt == L"graph" || lt == L"flowchart" || lt == L"flowchart-elk") {
      Flow f;
      ParseFlow(f, rest, header, body[0].no);
      if (f.title.empty()) f.title = fmTitle;
      if ((int)f.nodes.size() > kMaxNodes) throw Fail{Format(L"图太大: 节点超过 %d 个", kMaxNodes)};
      if ((int)f.edges.size() > kMaxEdges) throw Fail{Format(L"图太大: 连线超过 %d 条", kMaxEdges)};
      if (f.nodes.empty() && f.clusters.empty()) throw Fail{L"Mermaid 语法错误: 图表是空的"};
      LayoutFlow(f, M, *d);
    } else if (lt == L"sequencediagram") {
      Seq q;
      if (TrimW(header.substr(e)).size() > 0 && header[e] != ';') Throw(body[0].no, L"sequenceDiagram 后不能有内容");
      ParseSeq(q, rest);
      if (q.title.empty()) q.title = fmTitle;
      LayoutSeq(q, M, *d);
    } else if (lt == L"classdiagram" || lt == L"classdiagram-v2" || lt == L"statediagram" || lt == L"statediagram-v2" ||
               lt == L"erdiagram" || lt == L"pie" || lt == L"gantt") {
      Source src;
      src.header = header;
      src.headerLine = body[0].no;
      src.lines = StripAcc(rest);
      src.title = fmTitle;
      if (lt[0] == 'c') BuildClass(src, M, *d);
      else if (lt[0] == 's') BuildState(src, M, *d);
      else if (lt[0] == 'e') BuildEr(src, M, *d);
      else if (lt[0] == 'p') BuildPie(src, M, *d);
      else BuildGantt(src, M, *d);
    } else if (lt == L"mindmap" || lt == L"timeline" || lt == L"journey" || lt == L"gitgraph" || lt == L"gitgraph:") {
      Source src;
      src.header = header;
      src.headerLine = body[0].no;
      src.lines = StripAcc(rest);
      src.title = fmTitle;
      if (lt[0] == 'm') BuildMindmap(src, M, *d);
      else if (lt[0] == 't') BuildTimeline(src, M, *d);
      else if (lt[0] == 'j') BuildJourney(src, M, *d);
      else BuildGit(src, M, *d);
    } else {
      wstring shown = type.size() > 40 ? type.substr(0, 40) + L"…" : type;
      return setErr(L"不支持的 Mermaid 图类型: " + shown), nullptr;
    }
    for (auto& it : d->items) {
      if (it.kind == Item::Line || it.kind == Item::Polygon) {
        it.bb = {1e9f, 1e9f, -1e9f, -1e9f};
        for (auto& p : it.pts)
          it.bb = {std::min(it.bb.left, p.x), std::min(it.bb.top, p.y), std::max(it.bb.right, p.x), std::max(it.bb.bottom, p.y)};
      } else it.bb = it.r;
      float m = it.sw + 2;
      it.bb = {it.bb.left - m, it.bb.top - m, it.bb.right + m, it.bb.bottom + m};
    }
    return d;
  } catch (const Fail& f) {
    setErr(f.msg);
  } catch (const std::bad_alloc&) {
    setErr(L"图太大: 内存不足");
  } catch (const std::exception&) {
    setErr(L"Mermaid: 内部错误");
  }
  return nullptr;
}

D2D1_SIZE_F Size(const Diagram& d) { return {d.w, d.h}; }

// ================================================================ colours
namespace {
D2D1_COLOR_F Mix(uint32_t a, uint32_t b, float t) {
  D2D1_COLOR_F x = Hex(a), y = Hex(b);
  return {x.r + (y.r - x.r) * t, x.g + (y.g - x.g) * t, x.b + (y.b - x.b) * t, 1};
}
D2D1_COLOR_F Argb(uint32_t c) { return Hex(c & 0xFFFFFF, ((c >> 24) & 255) / 255.f); }
}  // namespace

Palette ThemePalette(const Theme& t) {
  Palette p;
  uint32_t bg = t.edBg, fg = t.edFg;
  auto& c = p.c;
  bool dk = t.dark;
  c[NodeFill] = Hex(dk ? 0x22324A : 0xECF2FD);
  c[NodeStroke] = Hex(dk ? 0x5B84C4 : 0x7FA0D8);
  c[NodeText] = Hex(fg);
  c[EdgeLine] = Mix(bg, fg, dk ? 0.62f : 0.68f);
  c[EdgeText] = Mix(bg, fg, 0.9f);
  c[LabelBg] = Mix(bg, fg, dk ? 0.07f : 0.045f);
  c[ClusterFill] = Mix(bg, fg, dk ? 0.045f : 0.03f);
  c[ClusterStroke] = Mix(bg, fg, dk ? 0.3f : 0.25f);
  c[ClusterText] = Mix(bg, fg, 0.78f);
  c[NoteFill] = Hex(dk ? 0x3A3624 : 0xFFF6CF);
  c[NoteStroke] = Hex(dk ? 0x857845 : 0xD8C27A);
  c[NoteText] = Hex(fg);
  c[ActorFill] = c[NodeFill];
  c[ActorStroke] = c[NodeStroke];
  c[ActorText] = Hex(fg);
  c[Lifeline] = Mix(bg, fg, dk ? 0.35f : 0.33f);
  c[FrameStroke] = Mix(bg, fg, dk ? 0.45f : 0.42f);
  c[FrameTabFill] = Mix(bg, fg, dk ? 0.1f : 0.07f);
  c[FrameText] = Mix(bg, fg, 0.85f);
  c[ActFill] = Mix(bg, fg, dk ? 0.12f : 0.06f);
  c[ActStroke] = Mix(bg, fg, 0.5f);
  c[NumFill] = Hex(dk ? 0x5E86CC : 0x4A6FB5);
  c[NumText] = Hex(0xFFFFFF);
  c[Bg] = Hex(bg);
  c[Grid] = Mix(bg, fg, dk ? 0.16f : 0.13f);
  // categorical slots (validated order for adjacent pairs; the dark steps are the same hues for a dark surface)
  static const uint32_t seriesL[12] = {0x257DE0, 0xF47230, 0x00B894, 0xF2A600, 0xEE7FAC, 0x008A17,
                                       0x6A4CE2, 0xEC4647, 0xA0662C, 0x5FB0E8, 0x8A8A8A, 0x9A9A1E};
  static const uint32_t seriesD[12] = {0x338CED, 0xE76624, 0x00A888, 0xD28E05, 0xE24D8B, 0x0AAC23,
                                       0x9887EF, 0xEB6263, 0xC0844A, 0x4AA3DF, 0x9A9A9A, 0xB5B52A};
  for (int i = 0; i < 12; i++) c[Series0 + i] = Hex(dk ? seriesD[i] : seriesL[i]);
  for (int i = 0; i < 12; i++) c[Tint0 + i] = Mix(bg, dk ? seriesD[i] : seriesL[i], dk ? 0.36f : 0.2f);
  c[SeriesText] = Hex(fg);
  c[TaskFill] = Hex(dk ? 0x1F5FB0 : 0x9DC8F7);
  c[TaskStroke] = Hex(dk ? 0x519CED : 0x2370CD);
  c[TaskText] = Hex(dk ? 0xF2F2F2 : 0x10253F);
  c[DoneFill] = Hex(dk ? 0x464B52 : 0xDADDE1);
  c[DoneStroke] = Hex(dk ? 0x7D848C : 0x9AA1A9);
  c[ActiveFill] = Hex(dk ? 0x193A63 : 0xDCEBFD);
  c[ActiveStroke] = Hex(dk ? 0x519CED : 0x2370CD);
  c[CritFill] = Hex(dk ? 0x7A2A2D : 0xF8B4B4);
  c[CritStroke] = Hex(dk ? 0xEB6263 : 0xD33A3A);
  c[SectionFill0] = Mix(bg, fg, dk ? 0.05f : 0.035f);
  c[SectionFill1] = Hex(bg);
  c[Today] = Hex(dk ? 0xF06A6A : 0xE5484D);
  return p;
}

// ================================================================ drawing
namespace {
struct Strokes {
  ID2D1Factory* f = nullptr;
  ComPtr<ID2D1StrokeStyle> solid, dash, dot;
};
Strokes& StrokesFor(ID2D1Factory* f) {
  static Strokes s;
  if (s.f != f) {
    s = Strokes{};
    s.f = f;
    D2D1_STROKE_STYLE_PROPERTIES p = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                                 D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    f->CreateStrokeStyle(p, nullptr, 0, &s.solid);
    float dashes[] = {4.f, 3.f};
    D2D1_STROKE_STYLE_PROPERTIES pd = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                                                  D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_ROUND, 10.f,
                                                                  D2D1_DASH_STYLE_CUSTOM);
    f->CreateStrokeStyle(pd, dashes, 2, &s.dash);
    float dots[] = {1.f, 2.f};
    f->CreateStrokeStyle(pd, dots, 2, &s.dot);
  }
  return s;
}

ComPtr<ID2D1Geometry> PathOf(ID2D1Factory* f, const std::vector<D2D1_POINT_2F>& pts, bool closed) {
  ComPtr<ID2D1PathGeometry> g;
  if (pts.size() < 2 || FAILED(f->CreatePathGeometry(&g))) return nullptr;
  ComPtr<ID2D1GeometrySink> s;
  if (FAILED(g->Open(&s))) return nullptr;
  s->BeginFigure(pts[0], closed ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
  for (size_t i = 1; i < pts.size(); i++) s->AddLine(pts[i]);
  s->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
  s->Close();
  return g;
}

}  // namespace

std::vector<D2D1_POINT_2F> ShapeOutline(const Item& it, float k) {
  const D2D1_RECT_F& r = it.r;
  float l = r.left, t = r.top, rr = r.right, b = r.bottom, w = rr - l, h = b - t, cx = (l + rr) / 2, cy = (t + b) / 2;
  float sk = std::min(h * 0.3f, w * 0.25f);
  switch (it.shape) {
    case S_Diamond: return {{cx, t}, {rr, cy}, {cx, b}, {l, cy}};
    case S_Hex: {
      float ind = std::min(h / 4, w / 4);
      return {{l + ind, t}, {rr - ind, t}, {rr, cy}, {rr - ind, b}, {l + ind, b}, {l, cy}};
    }
    case S_LeanR: return {{l + sk, t}, {rr, t}, {rr - sk, b}, {l, b}};
    case S_LeanL: return {{l, t}, {rr - sk, t}, {rr, b}, {l + sk, b}};
    case S_Trap: return {{l + sk, t}, {rr - sk, t}, {rr, b}, {l, b}};
    case S_TrapAlt: return {{l, t}, {rr, t}, {rr - sk, b}, {l + sk, b}};
    case S_Flag: return {{l, t}, {rr, t}, {rr, b}, {l, b}, {l + std::min(h * 0.3f, w * 0.2f), cy}};
    case S_Tab: {
      float c = std::min(h * 0.35f, 7 * k);
      return {{l, t}, {rr, t}, {rr, b - c}, {rr - c, b}, {l, b}};
    }
    case S_Bang:    // an explosion: spikes around an ellipse
    case S_Cloud: {  // round bumps around an ellipse
      std::vector<D2D1_POINT_2F> p;
      float rx = w / 2, ry = h / 2;
      if (it.shape == S_Bang) {
        int n = std::clamp((int)std::lround((w + h) / (16 * k)), 10, 28);
        for (int i = 0; i < 2 * n; i++) {
          double a = 3.14159265358979 * i / n;
          float m = i % 2 ? 0.78f : 1.f;
          p.push_back({cx + rx * m * (float)std::cos(a), cy + ry * m * (float)std::sin(a)});
        }
      } else {
        int n = std::clamp((int)std::lround((w + h) / (22 * k)), 7, 24), steps = 10;
        for (int i = 0; i < n; i++)
          for (int s = 0; s < steps; s++) {
            double u = (double)s / steps, a = 2 * 3.14159265358979 * (i + u) / n;
            float m = 0.86f + 0.14f * (float)std::sin(3.14159265358979 * u);
            p.push_back({cx + rx * m * (float)std::cos(a), cy + ry * m * (float)std::sin(a)});
          }
      }
      return p;
    }
    default: return {};
  }
}

namespace {
ComPtr<ID2D1Geometry> ShapeGeometry(ID2D1Factory* f, const Item& it, float k) {
  const D2D1_RECT_F& r = it.r;
  float l = r.left, t = r.top, rr = r.right, b = r.bottom, w = rr - l, h = b - t;
  switch (it.shape) {
    case S_Cyl: {
      float ry = std::clamp(w / 2 * 0.15f, 3.f, 10.f), rx = w / 2;
      ComPtr<ID2D1PathGeometry> g;
      if (FAILED(f->CreatePathGeometry(&g))) return nullptr;
      ComPtr<ID2D1GeometrySink> s;
      if (FAILED(g->Open(&s))) return nullptr;
      s->BeginFigure({l, t + ry}, D2D1_FIGURE_BEGIN_FILLED);
      s->AddLine({l, b - ry});
      s->AddArc(D2D1::ArcSegment({rr, b - ry}, {rx, ry}, 0, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
      s->AddLine({rr, t + ry});
      s->AddArc(D2D1::ArcSegment({l, t + ry}, {rx, ry}, 0, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
      s->EndFigure(D2D1_FIGURE_END_CLOSED);
      // the near rim of the top
      s->BeginFigure({l, t + ry}, D2D1_FIGURE_BEGIN_HOLLOW);
      s->AddArc(D2D1::ArcSegment({rr, t + ry}, {rx, ry}, 0, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
      s->EndFigure(D2D1_FIGURE_END_OPEN);
      s->Close();
      return g;
    }
    default: {
      std::vector<D2D1_POINT_2F> p = ShapeOutline(it, k);
      return p.size() >= 3 ? PathOf(f, p, true) : nullptr;
    }
  }
}
}  // namespace

void Draw(const Diagram& d, ID2D1RenderTarget* rt, D2D1_POINT_2F origin, float scale, const Palette& pal) {
  if (!rt || scale <= 0) return;
  ComPtr<ID2D1Factory> fac;
  rt->GetFactory(&fac);
  if (!fac) return;
  if (d.geoFactory != fac.Get() || d.geo.size() != d.items.size()) {
    d.geo.assign(d.items.size(), nullptr);
    d.geoFactory = fac.Get();
  }
  Strokes& st = StrokesFor(fac.Get());
  ComPtr<ID2D1SolidColorBrush> br;
  if (FAILED(rt->CreateSolidColorBrush(pal.c[NodeFill], &br))) return;
  D2D1_MATRIX_3X2_F old;
  rt->GetTransform(&old);
  D2D1::Matrix3x2F m = D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(origin.x, origin.y) *
                       *D2D1::Matrix3x2F::ReinterpretBaseType(&old);
  rt->SetTransform(m);
  // the part of the diagram in view (items outside it are skipped: long diagrams stay cheap to repaint)
  D2D1_RECT_F view{-1e9f, -1e9f, 1e9f, 1e9f};
  if (D2D1::Matrix3x2F inv = m; inv.Invert()) {
    D2D1_SIZE_F sz = rt->GetSize();
    D2D1_POINT_2F c[4] = {inv.TransformPoint({0, 0}), inv.TransformPoint({sz.width, 0}), inv.TransformPoint({0, sz.height}),
                          inv.TransformPoint({sz.width, sz.height})};
    view = {c[0].x, c[0].y, c[0].x, c[0].y};
    for (auto& p : c)
      view = {std::min(view.left, p.x), std::min(view.top, p.y), std::max(view.right, p.x), std::max(view.bottom, p.y)};
  }
  const float k = d.k;
  auto col = [&](uint8_t role, uint32_t custom) { return custom ? Argb(custom) : pal.c[role]; };
  auto style = [&](uint8_t dash) { return dash == 1 ? st.dash.Get() : dash == 2 ? st.dot.Get() : st.solid.Get(); };
  for (size_t i = 0; i < d.items.size(); i++) {
    const Item& it = d.items[i];
    if (it.bb.right < view.left || it.bb.left > view.right || it.bb.bottom < view.top || it.bb.top > view.bottom) continue;
    switch (it.kind) {
      case Item::Shape: {
        const D2D1_RECT_F& r = it.r;
        bool fill = !it.noFill, stroke = !it.noStroke && it.sw > 0;
        D2D1_COLOR_F fc = col(it.fillRole, it.fill), sc = col(it.strokeRole, it.stroke);
        ID2D1StrokeStyle* ss = style(it.dash);
        float w = r.right - r.left, h = r.bottom - r.top;
        switch (it.shape) {
          case S_Rect:
          case S_Sub:
            if (fill) br->SetColor(fc), rt->FillRectangle(r, br.Get());
            if (stroke) {
              br->SetColor(sc);
              rt->DrawRectangle(r, br.Get(), it.sw, ss);
              if (it.shape == S_Sub) {
                float in = std::min(8 * k, w * 0.12f);
                rt->DrawLine({r.left + in, r.top}, {r.left + in, r.bottom}, br.Get(), it.sw, ss);
                rt->DrawLine({r.right - in, r.top}, {r.right - in, r.bottom}, br.Get(), it.sw, ss);
              }
            }
            break;
          case S_Round:
          case S_Stadium: {
            float rad = it.shape == S_Stadium ? std::min(w, h) / 2 : std::min(it.radius, std::min(w, h) / 2);
            D2D1_ROUNDED_RECT rr{r, rad, rad};
            if (fill) br->SetColor(fc), rt->FillRoundedRectangle(rr, br.Get());
            if (stroke) br->SetColor(sc), rt->DrawRoundedRectangle(rr, br.Get(), it.sw, ss);
            break;
          }
          case S_Circle:
          case S_DCircle:
          case S_Ellipse: {
            D2D1_ELLIPSE e{{(r.left + r.right) / 2, (r.top + r.bottom) / 2}, w / 2, h / 2};
            if (fill) br->SetColor(fc), rt->FillEllipse(e, br.Get());
            if (stroke) {
              br->SetColor(sc);
              rt->DrawEllipse(e, br.Get(), it.sw, ss);
              if (it.shape == S_DCircle) {
                float in = 4 * k;
                D2D1_ELLIPSE e2{e.point, std::max(1.f, e.radiusX - in), std::max(1.f, e.radiusY - in)};
                rt->DrawEllipse(e2, br.Get(), it.sw, ss);
              }
            }
            break;
          }
          default: {
            if (!d.geo[i]) d.geo[i] = ShapeGeometry(fac.Get(), it, k);
            if (!d.geo[i]) break;
            if (fill) br->SetColor(fc), rt->FillGeometry(d.geo[i].Get(), br.Get());
            if (stroke) br->SetColor(sc), rt->DrawGeometry(d.geo[i].Get(), br.Get(), it.sw, ss);
          }
        }
        break;
      }
      case Item::Line: {
        if (it.pts.size() < 2) break;
        br->SetColor(col(it.strokeRole, it.stroke));
        if (it.pts.size() == 2) {
          rt->DrawLine(it.pts[0], it.pts[1], br.Get(), it.sw, style(it.dash));
          break;
        }
        if (!d.geo[i]) d.geo[i] = PathOf(fac.Get(), it.pts, false);
        if (d.geo[i]) rt->DrawGeometry(d.geo[i].Get(), br.Get(), it.sw, style(it.dash));
        break;
      }
      case Item::Polygon: {
        if (it.pts.size() < 3) break;
        if (!d.geo[i]) d.geo[i] = PathOf(fac.Get(), it.pts, true);
        if (!d.geo[i]) break;
        br->SetColor(col(it.strokeRole, it.stroke));
        rt->FillGeometry(d.geo[i].Get(), br.Get());
        rt->DrawGeometry(d.geo[i].Get(), br.Get(), 0.6f * k, st.solid.Get());
        break;
      }
      case Item::Text: {
        if (it.label < 0 || it.label >= (int)d.labels.size() || !d.labels[it.label].lay) break;
        br->SetColor(col(it.fillRole, it.fill));
        rt->DrawTextLayout({it.r.left, it.r.top}, d.labels[it.label].lay.Get(), br.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        break;
      }
    }
  }
  rt->SetTransform(old);
}

// ================================================================ test helpers
namespace {
wstring R1(float v) { return Format(L"%.1f", v); }
wstring RectStr(const D2D1_RECT_F& r) {
  return R1(r.left) + L" " + R1(r.top) + L" " + R1(r.right - r.left) + L" " + R1(r.bottom - r.top);
}
bool Overlap(const D2D1_RECT_F& a, const D2D1_RECT_F& b, float tol) {
  return a.left + tol < b.right && b.left + tol < a.right && a.top + tol < b.bottom && b.top + tol < a.bottom;
}
D2D1_RECT_F Shrink(D2D1_RECT_F r, float m) { return {r.left + m, r.top + m, r.right - m, r.bottom - m}; }
const wchar_t* TypeName(int t) {
  static const wchar_t* names[] = {L"flowchart", L"sequence", L"class", L"state", L"er", L"pie", L"gantt", L"mindmap", L"timeline", L"journey", L"gitgraph"};
  return t >= 0 && t < 11 ? names[t] : L"?";
}
}  // namespace

std::wstring Dump(const Diagram& d) {
  wstring o = Format(L"%s %s size %.1f %.1f layers %d nodes %d edges %d clusters %d\nstats %s\n",
                     TypeName(d.type), d.dir.empty() ? L"-" : d.dir.c_str(), d.w, d.h, d.layers,
                     (int)d.nodes.size(), (int)d.edges.size(), (int)d.clusters.size(), d.stats.c_str());
  for (auto& n : d.nodes) o += Format(L"node %s %s layer %d order %d\n", n.id.c_str(), RectStr(n.r).c_str(), n.layer, n.order);
  for (auto& c : d.clusters) o += Format(L"cluster %s %s members %d\n", c.id.c_str(), RectStr(c.r).c_str(), (int)c.members.size());
  for (auto& e : d.edges) {
    o += Format(L"edge %s -> %s%s pts %d:", e.from.c_str(), e.to.c_str(), e.reversed ? L" (reversed)" : L"", (int)e.pts.size());
    size_t step = e.pts.size() > 12 ? e.pts.size() / 8 : 1;
    for (size_t i = 0; i < e.pts.size(); i += step) o += L" " + R1(e.pts[i].x) + L"," + R1(e.pts[i].y);
    if (!e.pts.empty() && (e.pts.size() - 1) % step) o += L" " + R1(e.pts.back().x) + L"," + R1(e.pts.back().y);
    if (e.hasLabel) o += L" label " + RectStr(e.label);
    o += L"\n";
  }
  return o;
}

std::wstring Check(const Diagram& d) {
  std::vector<wstring> pr;
  auto add = [&](const wstring& s) {
    if (pr.size() < 60) pr.push_back(s);
  };
  const size_t N = d.nodes.size();
  for (size_t a = 0; a < N; a++)
    for (size_t b = a + 1; b < N; b++)
      if (Overlap(d.nodes[a].r, d.nodes[b].r, 0.5f)) add(L"nodes overlap: " + d.nodes[a].id + L" / " + d.nodes[b].id);
  for (size_t a = 0; a < d.texts.size(); a++)
    for (size_t b = a + 1; b < d.texts.size(); b++)
      if (Overlap(d.texts[a], d.texts[b], 1.f)) add(Format(L"texts overlap: #%d / #%d at %s", (int)a, (int)b, RectStr(d.texts[a]).c_str()));
  if (d.type == 0 || d.type == 2 || d.type == 3 || d.type == 4) {  // (the layered layout)
    for (auto& e : d.edges) {
      for (size_t n = 0; n < N; n++) {
        if ((int)n == e.a || (int)n == e.b) continue;
        D2D1_RECT_F r = Shrink(d.nodes[n].r, 2);
        bool hit = false;
        for (size_t i = 0; i + 1 < e.pts.size() && !hit; i++)
          for (int s = 0; s <= 4 && !hit; s++) {
            float t = s / 4.f;
            D2D1_POINT_2F p{e.pts[i].x + (e.pts[i + 1].x - e.pts[i].x) * t, e.pts[i].y + (e.pts[i + 1].y - e.pts[i].y) * t};
            hit = Inside(r, p);
          }
        if (hit) add(L"edge through node: " + e.from + L"->" + e.to + L" crosses " + d.nodes[n].id);
        if (e.hasLabel && Overlap(e.label, d.nodes[n].r, 1)) add(L"edge label on node: " + e.from + L"->" + e.to + L" / " + d.nodes[n].id);
      }
    }
    for (auto& c : d.clusters)
      for (int m : c.members)
        if (m >= 0 && m < (int)N) {
          const D2D1_RECT_F& r = d.nodes[m].r;
          if (r.left < c.r.left - 0.5f || r.right > c.r.right + 0.5f || r.top < c.r.top - 0.5f || r.bottom > c.r.bottom + 0.5f)
            add(L"node outside subgraph: " + d.nodes[m].id + L" / " + c.id);
        }
    // sibling subgraphs must not overlap (nested ones are inside each other)
    for (size_t a = 0; a < d.clusters.size(); a++)
      for (size_t b = a + 1; b < d.clusters.size(); b++) {
        const D2D1_RECT_F &x = d.clusters[a].r, &y = d.clusters[b].r;
        auto in = [](const D2D1_RECT_F& p, const D2D1_RECT_F& q) {
          return p.left >= q.left - 0.5f && p.right <= q.right + 0.5f && p.top >= q.top - 0.5f && p.bottom <= q.bottom + 0.5f;
        };
        if (Overlap(x, y, 0.5f) && !in(x, y) && !in(y, x)) add(L"subgraphs overlap: " + d.clusters[a].id + L" / " + d.clusters[b].id);
      }
    for (auto& c : d.clusters)
      for (size_t n = 0; n < N; n++)
        if (std::find(c.members.begin(), c.members.end(), (int)n) == c.members.end() && Overlap(c.r, d.nodes[n].r, 0.5f))
          add(L"non-member inside subgraph: " + d.nodes[n].id + L" / " + c.id);
  }
  for (auto& t : d.texts)
    if (t.left < -0.5f || t.top < -0.5f || t.right > d.w + 0.5f || t.bottom > d.h + 0.5f) add(L"text outside the drawing at " + RectStr(t));
  if (pr.empty()) return L"ok";
  wstring o = Format(L"%d problem(s)", (int)pr.size());
  for (auto& p : pr) o += L"\n" + p;
  return o;
}

bool IsMermaidInfo(std::string_view info) {
  size_t a = 0;
  while (a < info.size() && (info[a] == ' ' || info[a] == '\t')) a++;
  size_t b = a;
  while (b < info.size() && info[b] != ' ' && info[b] != '\t' && info[b] != '{') b++;
  std::string_view w = info.substr(a, b - a);
  if (w.size() != 7) return false;
  for (size_t i = 0; i < 7; i++)
    if (tolower((unsigned char)w[i]) != "mermaid"[i]) return false;
  return true;
}

bool IsMermaidPath(const std::wstring& path) {
  wstring e = PathExt(path);
  return e == L"mmd" || e == L"mermaid";
}

std::string AsMarkdown(const std::string& text) {
  size_t run = 0, best = 0;
  for (char ch : text) {
    run = ch == '~' ? run + 1 : 0;
    best = std::max(best, run);
  }
  std::string fence(std::max<size_t>(3, best + 1), '~');
  std::string body = text;
  if (body.size() >= 3 && (unsigned char)body[0] == 0xEF && (unsigned char)body[1] == 0xBB && (unsigned char)body[2] == 0xBF) body.erase(0, 3);
  return fence + "mermaid\n" + body + (body.empty() || body.back() == '\n' ? "" : "\n") + fence + "\n";
}

// ================================================================ the Markdown block
struct Block::Entry {
  wstring text;
  int fsKey = 0;
  std::shared_ptr<Diagram> d;
  wstring err;
  bool done = false;
  uint64_t used = 0;
  uint64_t lost = 0;  // when there was no memory to build it (err says so)
  std::vector<HWND> waiters;
};

namespace {
std::map<std::pair<wstring, int>, std::shared_ptr<Block::Entry>>& Cache() {
  static std::map<std::pair<wstring, int>, std::shared_ptr<Block::Entry>> c;
  return c;
}
std::set<const Block*>& LiveBlocks() {
  static std::set<const Block*> s;
  return s;
}
uint64_t g_use = 0;

ComPtr<IDWriteTextLayout> PlainLayout(const wstring& s, const wstring& family, float size, float w, bool wrapAnywhere) {
  auto f = gfx::MakeFormat(family, size, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
  if (!f) return nullptr;
  f->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  ComPtr<IDWriteTextLayout> l;
  gfx::DW()->CreateTextLayout(s.c_str(), (UINT32)s.size(), f.Get(), std::max(10.f, w), 1e6f, &l);
  if (l && wrapAnywhere) l->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
  return l;
}
float LayoutH(IDWriteTextLayout* l) {
  if (!l) return 0;
  DWRITE_TEXT_METRICS m{};
  l->GetMetrics(&m);
  return m.height;
}
}  // namespace

Block::Block() { LiveBlocks().insert(this); }
Block::~Block() { LiveBlocks().erase(this); }

float Block::Layout(const std::wstring& code, float w, float bodyFs, float codeFs, float s, HWND host) {
  s_ = s;
  pad_ = 6 * s;
  int fsKey = (int)std::lround(bodyFs * 100);
  auto& cache = Cache();
  auto key = std::make_pair(code, fsKey);
  auto it = cache.find(key);
  if (it != cache.end() && it->second->lost && NowMs() - it->second->lost > 3000) {  // (no memory then: tried again)
    if (e_ == it->second) e_.reset();
    cache.erase(it);
    it = cache.end();
  }
  // this block's own build stays usable when the cache dropped it (a document with more diagrams than the cache
  // holds would otherwise build them again on every layout)
  bool own = it == cache.end() && e_ && e_->fsKey == fsKey && e_->text == code;
  if (it == cache.end() && !own) {
    // keep the cache small: drop the least recently used finished builds
    while (cache.size() >= 48) {
      auto old = cache.end();
      for (auto c = cache.begin(); c != cache.end(); ++c)
        if (c->second->done && (old == cache.end() || c->second->used < old->second->used)) old = c;
      if (old == cache.end()) break;
      cache.erase(old);
    }
    auto e = std::make_shared<Entry>();
    e->text = code;
    e->fsKey = fsKey;
    cache[key] = e;
    struct Result {
      std::shared_ptr<Diagram> d;
      wstring err;
    };
    auto res = std::make_shared<Result>();
    std::string utf8 = Narrow(code);
    float fs = bodyFs;
    IDWriteFactory* dw = gfx::DW();
    gfx::UiFont();  // (initialised on the UI thread before the worker reads it)
    e_ = e;
    RunSoon([res, utf8, fs, dw] { res->d = Build(utf8, fs, dw, &res->err); },
            [e, res] {
              e->d = res->d;
              e->err = res->d ? L"" : (res->err.empty() ? L"Mermaid: 无法绘制" : res->err);
              e->done = true;
              for (HWND h : e->waiters)
                if (IsWindow(h)) InvalidateRect(h, nullptr, FALSE);
              e->waiters.clear();
            }, NoMemResult([e, res] {
              res->d = nullptr, res->err = L"Mermaid: 内存不足";
              e->lost = NowMs();
            }),
            40);
    it = cache.find(key);
    if (it == cache.end()) {  // (evicted meanwhile: cannot happen, the entry is not done)
      h_ = 0;
      return 0;
    }
  }
  if (!own) e_ = it->second;
  e_->used = ++g_use;
  code_.Reset();
  note_.Reset();
  wait_.Reset();
  if (!e_->done) {
    pendingAtLayout_ = true;
    if (host && std::find(e_->waiters.begin(), e_->waiters.end(), host) == e_->waiters.end()) e_->waiters.push_back(host);
    wait_ = PlainLayout(L"正在绘制图表…", gfx::UiFont(), bodyFs * 0.92f, w - 32 * s, false);
    h_ = 52 * s;
    return h_;
  }
  pendingAtLayout_ = false;
  if (e_->d) {
    D2D1_SIZE_F sz = Size(*e_->d);
    scale_ = sz.width > 0 ? std::min(1.f, w / sz.width) : 1.f;
    h_ = sz.height * scale_ + 2 * pad_;
    return h_;
  }
  code_ = PlainLayout(code, gfx::MonoFont(), codeFs, w - 32 * s, true);
  note_ = PlainLayout(e_->err, gfx::UiFont(), bodyFs * 0.88f, w, false);
  h_ = LayoutH(code_.Get()) + 32 * s + 6 * s + LayoutH(note_.Get());
  return h_;
}

void Block::Paint(Canvas& c, float x, float y, float w) const {
  if (!e_) return;
  const Theme& t = g_theme;
  D2D1_COLOR_F fg = Hex(t.edFg), muted = Alpha(fg, 0.6f);
  if (pendingAtLayout_ || !e_->done) {
    c.FillRound(x, y, w, h_, 4 * s_, t.codeBg);
    if (wait_) {
      float th = LayoutH(wait_.Get());
      c.rt->DrawTextLayout({x + 16 * s_, y + (h_ - th) / 2}, wait_.Get(), c.B(muted));
    }
    return;
  }
  if (e_->d) {
    D2D1_SIZE_F sz = Size(*e_->d);
    float dw = sz.width * scale_;
    Draw(*e_->d, c.rt, {std::floor(x + std::max(0.f, (w - dw) / 2)), std::floor(y + pad_)}, scale_, ThemePalette(t));
    return;
  }
  float ch = LayoutH(code_.Get());
  c.FillRound(x, y, w, ch + 32 * s_, 4 * s_, t.codeBg);
  if (code_) {
    c.PushClip(x, y, w, ch + 32 * s_);
    c.rt->DrawTextLayout({x + 16 * s_, y + 16 * s_}, code_.Get(), c.B(fg));
    c.PopClip();
  }
  if (note_) c.rt->DrawTextLayout({x, y + ch + 32 * s_ + 6 * s_}, note_.Get(), c.B(muted));
}

bool Block::Stale() const { return e_ && e_->done && pendingAtLayout_; }
bool Block::Drawn() const { return e_ && e_->done && e_->d && !pendingAtLayout_; }
bool Block::Pending() const { return e_ && (!e_->done || pendingAtLayout_); }
std::shared_ptr<Diagram> Block::Shown() const { return Drawn() ? e_->d : nullptr; }
std::wstring Block::Error() const { return e_ && e_->done && !pendingAtLayout_ && !e_->d ? e_->err : L""; }

std::wstring Block::Describe() const {
  if (!e_) return L"none";
  if (!e_->done) return L"pending";
  if (!e_->d) return L"error " + e_->err;
  D2D1_SIZE_F sz = Size(*e_->d);
  return Format(L"ok %.0fx%.0f scale %.3f height %.0f", sz.width, sz.height, scale_, h_);
}

// ================================================================ remote op (tests)
bool SourceText(const wstring& path, std::string& out, wstring& err) {
  std::string all;
  if (!ReadAll(path, all, 8 * 1024 * 1024)) return err = L"error: cannot read " + path, false;
  wstring ext = PathExt(path);
  if (ext != L"md" && ext != L"markdown") return out = all, true;
  size_t pos = 0;
  while (pos < all.size()) {
    size_t eol = all.find('\n', pos);
    std::string line = all.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t a = line.find_first_not_of(' ');
    if (a != std::string::npos && a < 4 && (line.compare(a, 3, "```") == 0 || line.compare(a, 3, "~~~") == 0)) {
      char fc = line[a];
      size_t n = a;
      while (n < line.size() && line[n] == fc) n++;
      std::string fence = line.substr(a, n - a);
      if (IsMermaidInfo(std::string_view(line).substr(n))) {
        std::string body;
        size_t p = eol == std::string::npos ? all.size() : eol + 1;
        while (p < all.size()) {
          size_t e2 = all.find('\n', p);
          std::string l2 = all.substr(p, e2 == std::string::npos ? std::string::npos : e2 - p);
          if (!l2.empty() && l2.back() == '\r') l2.pop_back();
          size_t b = l2.find_first_not_of(' ');
          if (b != std::string::npos && b < 4 && l2.compare(b, fence.size(), fence) == 0 &&
              l2.find_first_not_of(std::string(1, fc) + " \t", b) == std::string::npos)
            break;
          body += l2 + "\n";
          p = e2 == std::string::npos ? all.size() : e2 + 1;
        }
        return out = body, true;
      }
    }
    if (eol == std::string::npos) break;
    pos = eol + 1;
  }
  return err = L"error: no mermaid fence in " + path, false;
}

namespace {

std::string Mutate(const std::string& s0, std::mt19937& rng) {
  static const char* pieces[] = {"-->", "---", "-.->", "==>", "--", "|", "[", "]", "(", ")", "{", "}", "((", "))", "[[",
                                 "]]", "[(", ")]", ">", "<", "\"", "'", ";", ":", "&", "\n", " ", "\n  ", "subgraph ",
                                 "end", "\nend\n", "classDef ", "class ", "style ", "%%", "x", "o", "A", "B", "->>",
                                 "-->>", "-x", "-)", "+", "-", "Note over ", "loop ", "alt ", "else ", "opt ", "par ",
                                 "and ", "activate ", "deactivate ", "participant ", "actor ", " as ", "autonumber",
                                 "<br>", "#quot;", "&amp;", "&#", "\xE4\xB8\xAD\xE6\x96\x87", "\t", "@{", "}", "~~~",
                                 "\xF0\x9F\x98\x80", "rect rgb(1,2,3)", "box ", "direction LR", "graph BT\n", "\r",
                                 // class / state / ER / pie / gantt
                                 "<|--", "*--", "o--", "..>", "..|>", "--()", "<<interface>>", "~T~", "\"1\"",
                                 "\"0..*\"", "$", "()", "namespace ", "note for ", "[*]", "state ", "<<choice>>",
                                 "<<fork>>", "\nend note\n", "note right of ", "||--o{", "}|..|{", "|o--o|", " PK",
                                 " FK", "showData", "title ", ": 42", ": 1e300", ": -5", "dateFormat YYYY-MM-DD\n",
                                 "section ", "after ", "crit, ", "done, ", "milestone, ", "2024-01-01", "3d", "100000d",
                                 "excludes weekends\n", "until ", "axisFormat %H:%M\n",
                                 // mindmap / timeline / journey / gitGraph
                                 "\n    ", "\n        ", "))", "((", "{{", "}}", ")(", "::icon(fa fa-x)", ":::urgent", "\n: ",
                                 " : ", "section ", "title ", ": 5: ", ": 0", ": 9", ": Me, You", "commit", "commit id: \"a\"",
                                 " tag: \"v1\"", " type: HIGHLIGHT", " type: REVERSE", "branch ", "checkout ", "switch ",
                                 "merge ", "cherry-pick id: \"a\"", " order: 3", "gitGraph TB:\n", "gitGraph BT:\n",
                                 "main", "develop", "timeline\n", "journey\n", "mindmap\n"};
  std::string s = s0;
  int ops = 1 + (int)(rng() % 6);
  for (int o = 0; o < ops; o++) {
    size_t n = s.size();
    size_t p = n ? rng() % (n + 1) : 0;
    switch (rng() % 7) {
      case 0: s.insert(p, pieces[rng() % (sizeof(pieces) / sizeof(*pieces))]); break;
      case 1:
        if (n) s.erase(p, std::min<size_t>(1 + rng() % 12, n - std::min(p, n)));
        break;
      case 2: {  // duplicate a range
        if (!n) break;
        size_t a = rng() % n, len = std::min<size_t>(1 + rng() % 200, n - a);
        s.insert(p, s.substr(a, len));
        break;
      }
      case 3:
        if (p < n) s[p] = (char)(rng() % 256);
        break;
      case 4: s.resize(p); break;
      case 5: {  // swap two lines
        std::vector<std::string> ls;
        size_t a = 0;
        while (a <= s.size()) {
          size_t b = s.find('\n', a);
          ls.push_back(s.substr(a, b == std::string::npos ? std::string::npos : b - a));
          if (b == std::string::npos) break;
          a = b + 1;
        }
        if (ls.size() > 2) std::swap(ls[1 + rng() % (ls.size() - 1)], ls[1 + rng() % (ls.size() - 1)]);
        s.clear();
        for (size_t i = 0; i < ls.size(); i++) s += (i ? "\n" : "") + ls[i];
        break;
      }
      default: s.insert(p, std::string(1 + rng() % 3, pieces[rng() % 30][0])); break;
    }
    if (s.size() > 200000) s.resize(200000);
  }
  return s;
}
}  // namespace

std::wstring Remote(const std::wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring cmd = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : TrimW(arg.substr(sp + 1));
  if (cmd == L"blocks" || cmd == L"state") {
    wstring o = Format(L"%d block(s), %d cached", (int)LiveBlocks().size(), (int)Cache().size());
    for (const Block* b : LiveBlocks()) o += L"\n" + b->Describe();
    return o;
  }
  if (cmd == L"dump" || cmd == L"check" || cmd == L"fuzz" || cmd == L"time") {
    int iters = 300;
    unsigned seed = 1;
    if (cmd == L"fuzz") {  // fuzz <file> [iterations] [seed]
      std::vector<wstring> nums;
      for (int q = 0; q < 2; q++) {
        size_t s2 = rest.find_last_of(L' ');
        if (s2 == wstring::npos) break;
        wstring last = rest.substr(s2 + 1);
        if (last.empty() || last.find_first_not_of(L"0123456789") != wstring::npos) break;
        nums.insert(nums.begin(), last);
        rest = TrimW(rest.substr(0, s2));
      }
      if (nums.size() >= 1) iters = std::clamp(_wtoi(nums[0].c_str()), 1, 100000);
      if (nums.size() >= 2) seed = (unsigned)_wtoi(nums[1].c_str());
    }
    std::string src;
    wstring err;
    if (!SourceText(rest, src, err)) return err;
    const float fs = 14.5f;
    if (cmd == L"dump" || cmd == L"check" || cmd == L"time") {
      uint64_t t0 = NowMs();
      auto d = Build(src, fs, gfx::DW(), &err);
      uint64_t ms = NowMs() - t0;
      if (!d) return L"error " + err;
      if (cmd == L"time") return Format(L"%llu ms; %s", ms, d->stats.c_str());
      return cmd == L"dump" ? Dump(*d) : Check(*d);
    }
    std::mt19937 rng(seed);
    int ok = 0, bad = 0;
    uint64_t worst = 0, start = NowMs();
    wstring worstErr, sample;
    std::map<wstring, int> kinds;
    std::set<wstring> samples;
    int checkFail = 0;
    wstring checkSample;
    int done = 0;
    for (; done < iters && NowMs() - start < 100000; done++) {
      std::string m = Mutate(src, rng);
      uint64_t t0 = NowMs();
      wstring e;
      auto d = Build(m, fs, gfx::DW(), &e);
      uint64_t ms = NowMs() - t0;
      if (ms > worst) worst = ms, worstErr = d ? L"(ok)" : e;
      if (d) {
        ok++;
        if (Check(*d) != L"ok") {
          checkFail++;
          if (checkSample.empty()) checkSample = Check(*d).substr(0, 160);
        }
        if (d->w <= 0 || d->h <= 0 || !std::isfinite(d->w) || !std::isfinite(d->h)) bad++;
        for (auto& it : d->items) {
          bool fin = std::isfinite(it.r.left) && std::isfinite(it.r.top) && std::isfinite(it.r.right) && std::isfinite(it.r.bottom);
          for (auto& p : it.pts) fin = fin && std::isfinite(p.x) && std::isfinite(p.y);
          if (!fin) {
            bad++;
            break;
          }
        }
      } else {
        wstring kind = e.substr(0, std::min<size_t>(e.find(L':') == wstring::npos ? 20 : e.find(L':'), 24));
        kinds[kind]++;
        if (samples.size() < 12) samples.insert(e.substr(0, 90));
      }
    }
    wstring o = Format(L"fuzz %d run(s): %d drawn, %d errors, %d non-finite, slowest %llu ms (%s), total %llu ms", done, ok,
                       done - ok, bad, worst, worstErr.substr(0, 60).c_str(), NowMs() - start);
    for (auto& [k2, n] : kinds) o += Format(L"\n  %s: %d", k2.c_str(), n);
    for (auto& s2 : samples) o += L"\n  e.g. " + s2;
    o += Format(L"\n  layout check problems in %d drawn", checkFail);
    if (!checkSample.empty()) o += L"; first: " + checkSample;
    return o;
  }
  if (cmd == L"export" || cmd == L"copyimage" || cmd == L"testclip" || cmd == L"clip") return ExportRemote(cmd, rest);
  return L"error: mermaid dump|check|time <file> | fuzz <file> [iterations] [seed] | blocks | export <file> <out.png|.svg> [scale] [dark] | copyimage <file> [scale] [dark] | testclip 1|0 | clip";
}
}  // namespace mermaid
