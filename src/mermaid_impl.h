// Internal to the Mermaid renderer (mermaid*.cpp): the laid-out diagram, text / colour helpers, drawing primitives
// and the layered (flowchart) layout that the flowchart, class, state and ER diagrams share.
#pragma once
#include <functional>
#include <map>
#include <unordered_map>

#include <wincodec.h>

#include "mermaid.h"

namespace mermaid {
// ================================================================ the laid-out diagram
constexpr int kMaxNodes = 2000, kMaxEdges = 5000, kMaxDummies = 60000, kMaxClusters = 500, kMaxDepth = 48;
constexpr int kMaxActors = 300, kMaxEvents = 6000;
constexpr float kMaxW = 60000, kMaxH = 250000;  // DIPs
constexpr size_t kMaxText = 512 * 1024, kMaxLabel = 2000;

enum Shape : uint8_t {
  S_Rect, S_Round, S_Stadium, S_Sub, S_Cyl, S_Circle, S_DCircle, S_Diamond, S_Hex, S_LeanR, S_LeanL, S_Trap,
  S_TrapAlt, S_Flag, S_Tab, S_Ellipse,
  S_Bang, S_Cloud  // (mindmap)
};

struct Label {
  ComPtr<IDWriteTextLayout> lay;
  float w = 0, h = 0;  // the text's size
  float lw = 0;        // the layout's width (the text is centred in it)
  wstring text;        // (SVG export)
};

// One thing to draw. Colours: a palette role, or a custom 0xAARRGGBB (alpha != 0).
struct Item {
  enum Kind : uint8_t { Shape, Line, Polygon, Text } kind = Shape;
  uint8_t shape = S_Rect;
  uint8_t dash = 0;  // 0 solid, 1 dashed, 2 dotted
  uint8_t fillRole = NodeFill, strokeRole = NodeStroke;
  bool noFill = false, noStroke = false;
  uint32_t fill = 0, stroke = 0;
  float sw = 1;      // stroke width
  float radius = 0;  // S_Round
  D2D1_RECT_F r{};
  std::vector<D2D1_POINT_2F> pts;  // Line: a polyline; Polygon: filled with the stroke colour
  int label = -1;                  // Text: index into Diagram::labels, centred in r (left-aligned when leftAlign)
  bool leftAlign = false;
  D2D1_RECT_F bb{};  // bounds (set when the diagram is complete: Draw skips what is out of view)
};

struct GNode {
  wstring id;
  D2D1_RECT_F r{};
  int layer = -1, order = -1;
  uint8_t shape = S_Rect;
};
struct GEdge {
  wstring from, to;
  std::vector<D2D1_POINT_2F> pts;
  D2D1_RECT_F label{};
  bool hasLabel = false, reversed = false;
  int a = -1, b = -1;  // GNode indices (-1: a subgraph / none)
};
struct GCluster {
  wstring id;
  D2D1_RECT_F r{};
  std::vector<int> members;  // GNode indices, nested ones included
};

struct Diagram {
  int type = 0;  // 0 flowchart, 1 sequence, 2 class, 3 state, 4 ER, 5 pie, 6 gantt, 7 mindmap, 8 timeline, 9 journey,
                 // 10 gitGraph
  wstring dir;
  float w = 0, h = 0;
  std::vector<Label> labels;
  std::vector<Item> items;
  std::vector<GNode> nodes;     // flowchart nodes; sequence: participants (top row) and notes
  std::vector<GEdge> edges;     // flowchart edges; sequence: messages
  std::vector<GCluster> clusters;  // flowchart subgraphs; sequence: frames
  std::vector<D2D1_RECT_F> texts;  // every text's box (layout checks)
  int layers = 0;
  float k = 1;  // font size / 14: the drawing's unit
  wstring stats;
  mutable std::vector<ComPtr<ID2D1Geometry>> geo;  // per item, made on first Draw
  mutable ID2D1Factory* geoFactory = nullptr;
};

// ================================================================ text helpers
struct Fail {
  wstring msg;
};
[[noreturn]] void Throw(int line, const wstring& m);  // "Mermaid 语法错误: 行 N: m" (line 0: m as is)
bool Sp(wchar_t c);
wstring TrimW(std::wstring_view s);
wstring LowerW(wstring s);
bool AsciiAlnum(wchar_t c);
// s starts with keyword w, then the end or a space (or one of the extra characters)
bool Kw(std::wstring_view s, std::wstring_view w, const wchar_t* also = L"");
bool KwI(std::wstring_view s, std::wstring_view w);
// Label text as shown: quotes and markdown-string backticks dropped, <br> / \n as line breaks, other tags removed,
// entities decoded, lines trimmed.
wstring CleanLabel(wstring s);

// ================================================================ colours and styles
bool ParseColor(wstring v, uint32_t& argb);
struct StyleSpec {
  uint32_t fill = 0, stroke = 0, color = 0;
  float strokeW = -1;
  int dash = -1;
  void Merge(const StyleSpec& o) {
    if (o.fill) fill = o.fill;
    if (o.stroke) stroke = o.stroke;
    if (o.color) color = o.color;
    if (o.strokeW >= 0) strokeW = o.strokeW;
    if (o.dash >= 0) dash = o.dash;
  }
};
StyleSpec ParseStyle(const wstring& s);
float Luma(uint32_t argb);
uint32_t TextOn(uint32_t fill);  // dark or light text for a custom fill

// ================================================================ text measuring
struct Measurer {
  IDWriteFactory* dw = nullptr;
  float fs = 14;
  wstring family;
  std::map<std::pair<int, int>, ComPtr<IDWriteTextFormat>> fmts;  // (size * 100, weight)
  Diagram* d = nullptr;
  IDWriteTextFormat* Fmt(float size, DWRITE_FONT_WEIGHT wgt) {
    auto key = std::make_pair((int)std::lround(size * 100), (int)wgt);
    auto it = fmts.find(key);
    if (it != fmts.end()) return it->second.Get();
    ComPtr<IDWriteTextFormat> f;
    if (FAILED(dw->CreateTextFormat(family.c_str(), nullptr, wgt, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                    size, L"", &f)))
      throw Fail{L"Mermaid: 无法创建字体"};
    f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    fmts[key] = f;
    return f.Get();
  }
  // a label (wrapped at maxW DIPs); returns its index in the diagram, -1 for an empty text
  int Make(const wstring& text, float maxW, float scale = 1, bool bold = false, Label* out = nullptr) {
    Label l;
    if (!text.empty()) {
      IDWriteTextFormat* f = Fmt(fs * scale, bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
      if (FAILED(dw->CreateTextLayout(text.c_str(), (UINT32)text.size(), f, std::max(10.f, maxW), 100000.f, &l.lay)) || !l.lay)
        throw Fail{L"Mermaid: 无法排版文字"};
      DWRITE_TEXT_METRICS m{};
      l.lay->GetMetrics(&m);
      l.w = std::ceil(m.width);
      l.h = std::ceil(m.height);
      l.lw = l.w + 2;
      l.text = text;
      l.lay->SetMaxWidth(l.lw);
      if (l.lw < m.layoutWidth) {  // (re-measure: the narrower box must not wrap differently)
        DWRITE_TEXT_METRICS m2{};
        l.lay->GetMetrics(&m2);
        l.h = std::ceil(m2.height);
      }
    }
    if (out) *out = l;
    if (text.empty()) return -1;
    d->labels.push_back(std::move(l));
    return (int)d->labels.size() - 1;
  }
  const Label& Get(int i) const {
    static Label none;
    return i >= 0 ? d->labels[i] : none;
  }
};

// ================================================================ items
void AddText(Diagram& d, int label, float cx, float cy);
void AddTextLeft(Diagram& d, int label, float x, float cy);
Item& AddShape(Diagram& d, uint8_t shape, D2D1_RECT_F r, uint8_t fillRole, uint8_t strokeRole, float sw);
Item& AddLine(Diagram& d, std::vector<D2D1_POINT_2F> pts, uint8_t role, float sw, uint8_t dash = 0);
// Line ends. UML: hollow triangle, filled / hollow diamond, lollipop; ER (crow's foot): exactly one, zero or one,
// one or more, zero or more.
enum Head : uint8_t {
  H_None, H_Arrow, H_Cross, H_Circle, H_Open, H_Triangle, H_Diamond, H_DiamondO, H_Lollipop, H_One, H_ZeroOne,
  H_OneMany, H_ZeroMany
};
float Dist(D2D1_POINT_2F a, D2D1_POINT_2F b);
D2D1_POINT_2F Dir(D2D1_POINT_2F a, D2D1_POINT_2F b);
// A polyline with heads: the stroke is cut back under them.
void AddEdgeLine(Diagram& d, std::vector<D2D1_POINT_2F> p, uint8_t headEnd, uint8_t headStart, float k, float sw,
                 uint8_t dash, uint8_t role, uint32_t custom);
std::vector<D2D1_POINT_2F> Cubic(D2D1_POINT_2F p0, D2D1_POINT_2F c1, D2D1_POINT_2F c2, D2D1_POINT_2F p1, int steps);
bool Inside(const D2D1_RECT_F& r, D2D1_POINT_2F p);
// The outline of a polygonal shape (diamond, hexagon, lean, trapezoid, flag, tab, bang, cloud) in it.r; empty for
// the others (rectangles, rounded, ellipses, cylinders: drawn directly).
std::vector<D2D1_POINT_2F> ShapeOutline(const Item& it, float k);

// ================================================================ the layered layout (flowchart, class, state, ER)
struct SrcLine {
  wstring text;
  int no;
};
struct FNode {
  wstring id, text;
  bool labeled = false;
  uint8_t shape = S_Rect;
  int cluster = -1;
  std::vector<wstring> classes;
  StyleSpec style;
  bool viaCluster = false;  // only referenced as an edge end: may name a subgraph
  float fw = 0, fh = 0;     // > 0: a fixed size (no label is made; Flow::drawNode draws it)
  // extra room the layout keeps beside the node (state notes): on the cross axis before / after it (TB / BT: left /
  // right; LR / RL: above / below), and at least this half extent along the rank axis
  float crossBefore = 0, crossAfter = 0, rankHalf = 0;
};
struct FEdge {
  int a = -1, b = -1;
  int ca = -1, cb = -1;  // ends that are subgraphs
  wstring text;
  wstring startText, endText;  // small labels at the ends (class diagram multiplicities)
  uint8_t line = 0;  // 0 solid, 1 dotted, 2 thick, 3 invisible
  uint8_t head = H_Arrow, tail = H_None;
  int len = 1;
  StyleSpec style;
};
struct FCluster {
  wstring id, title;
  int parent = -1;
  int depth = 0;
  bool dead = false;
  bool dashed = false;  // drawn with a dashed outline (concurrent regions)
  bool dropEmpty = false;      // without members: not drawn (otherwise an empty subgraph becomes a plain box)
  uint8_t emptyShape = S_Rect;  // that box's shape
  std::vector<wstring> classes;
  StyleSpec style;
};
struct Flow {
  int dir = 0;  // 0 TB, 1 BT, 2 LR, 3 RL
  wstring title;
  std::vector<FNode> nodes;
  std::unordered_map<wstring, int> byId;
  std::vector<FEdge> edges;
  std::vector<FCluster> clusters;
  std::map<wstring, StyleSpec> classDefs;
  std::map<wstring, StyleSpec> styles;                  // style <id> ...
  std::map<wstring, std::vector<wstring>> classAssign;  // class <ids> <name>
  std::vector<std::pair<std::vector<int>, StyleSpec>> linkStyles;  // (indices; empty = default)
  // other diagram types on the same layout
  int type = 0;               // Diagram::type
  float halfGap = 0;          // half the gap between layers / k (0: 22)
  float nodeSep = 0;          // the gap between neighbouring nodes / k (0: 36 TB, 28 LR)
  float edgeWidth = 0;        // the edges' stroke / k (0: 1.3)
  // draws node n (its fixed-size box at r) instead of the flowchart shape and label
  std::function<void(int n, const D2D1_RECT_F& r)> drawNode;
  // out: per node, how far its self loops reach beyond it on the cross axis's far side (LayoutFlow fills it)
  std::vector<float> loopExt;
};
// Lays out and draws f into d (flowchart drawing unless f's hooks say otherwise).
void LayoutFlow(Flow& f, Measurer& M, Diagram& d);

// ================================================================ other diagram types (mermaid_uml.cpp, mermaid_chart.cpp)
// The text after the header line (blank and %% lines dropped), the header line itself, and a front-matter title.
struct Source {
  wstring header;
  int headerLine = 0;
  std::vector<SrcLine> lines;
  wstring title;
};
// accTitle / accDescr lines and accDescr { ... } blocks removed
std::vector<SrcLine> StripAcc(const std::vector<SrcLine>& lines);
void BuildClass(const Source& s, Measurer& M, Diagram& d);
void BuildState(const Source& s, Measurer& M, Diagram& d);
void BuildEr(const Source& s, Measurer& M, Diagram& d);
void BuildPie(const Source& s, Measurer& M, Diagram& d);
void BuildGantt(const Source& s, Measurer& M, Diagram& d);
void BuildMindmap(const Source& s, Measurer& M, Diagram& d);   // mermaid_tree.cpp
void BuildTimeline(const Source& s, Measurer& M, Diagram& d);  // mermaid_time.cpp
void BuildJourney(const Source& s, Measurer& M, Diagram& d);
void BuildGit(const Source& s, Measurer& M, Diagram& d);       // mermaid_git.cpp

// ================================================================ export (mermaid_export.cpp)
// Draws d into a new WIC bitmap at scale (lowered to fit the limits: used), on the export palette's background.
bool Render(const Diagram& d, float scale, bool dark, ComPtr<IWICBitmap>& out, float& used, std::wstring* err);
std::wstring ExportRemote(const std::wstring& cmd, const std::wstring& rest);
// A test file's diagram source: a Markdown file's first mermaid fence, or the whole file.
bool SourceText(const wstring& path, std::string& out, wstring& err);
}  // namespace mermaid
