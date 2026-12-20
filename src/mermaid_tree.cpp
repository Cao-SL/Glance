// Mermaid mindmaps: an indented tree, drawn as a balanced map (the root in the middle, its branches to the right and
// the left, each branch in its own colour).
#include <cmath>

#include "mermaid_impl.h"

namespace mermaid {
namespace {
constexpr int kMaxMapDepth = 120;

struct MNode {
  wstring text;
  uint8_t shape = 0;  // 0 default (text over a line), else a Shape
  int parent = -1, depth = 0, branch = 0, line = 0;
  std::vector<int> kids;
  int label = -1;
  float w = 0, h = 0;   // the node's box
  float sub = 0;        // its subtree's height
  float x = 0, y = 0;   // the box's centre
  int side = 1;         // +1 right, -1 left
};

// "id[text]", "(text)", "id((text))", "id))text((", "id)text(", "id{{text}}", or plain text
void ParseNode(const wstring& t, int line, MNode& n) {
  size_t p = t.find_first_of(L"[({)");
  if (p == wstring::npos) {
    n.text = t;
    return;
  }
  struct Delim {
    const wchar_t *open, *close;
    uint8_t shape;
  };
  static const Delim ds[] = {{L"((", L"))", S_Circle}, {L"))", L"((", S_Bang}, {L"{{", L"}}", S_Hex},
                             {L"(", L")", S_Round},     {L")", L"(", S_Cloud},   {L"[", L"]", S_Rect}};
  std::wstring_view rest = std::wstring_view(t).substr(p);
  for (auto& dl : ds) {
    size_t ol = wcslen(dl.open), cl = wcslen(dl.close);
    if (rest.substr(0, ol) != dl.open) continue;
    if (rest.size() < ol + cl || rest.substr(rest.size() - cl) != dl.close)
      Throw(line, Format(L"节点缺少结尾的 \"%s\"", dl.close));
    n.text = TrimW(rest.substr(ol, rest.size() - ol - cl));
    if (n.text.empty()) n.text = TrimW(t.substr(0, p));  // ("id[]": the id)
    n.shape = dl.shape;
    return;
  }
  n.text = t;
}
}  // namespace

void BuildMindmap(const Source& src, Measurer& M, Diagram& d) {
  d.type = 7;
  if (!TrimW(src.header.substr(7)).empty()) Throw(src.headerLine, L"mindmap 后不能有内容");
  std::vector<MNode> ns;
  std::vector<std::pair<int, int>> stack;  // (indent, node)
  for (auto& l : src.lines) {
    int ind = 0;
    size_t i = 0;
    for (; i < l.text.size() && (l.text[i] == ' ' || l.text[i] == '\t'); i++) ind = l.text[i] == '\t' ? (ind / 4 + 1) * 4 : ind + 1;
    wstring t = TrimW(l.text);
    if (t.empty() || Kw(t, L"::icon", L"(") || t.rfind(L":::", 0) == 0) continue;  // (icons and classes: not drawn)
    MNode n;
    n.line = l.no;
    ParseNode(t, l.no, n);
    // (a node's class after it: "id[text] :::urgent")
    if (size_t c = n.text.find(L":::"); c != wstring::npos && n.shape == 0) n.text = TrimW(n.text.substr(0, c));
    n.text = CleanLabel(n.text);
    while (!stack.empty() && stack.back().first >= ind) stack.pop_back();
    if (stack.empty()) {
      if (!ns.empty()) Throw(l.no, L"思维导图只能有一个根节点（其余节点应比根节点缩进更深）");
    } else {
      n.parent = stack.back().second;
      n.depth = ns[n.parent].depth + 1;
      if (n.depth > kMaxMapDepth) throw Fail{Format(L"图太大: 层级超过 %d 层", kMaxMapDepth)};
    }
    if ((int)ns.size() >= kMaxNodes) throw Fail{Format(L"图太大: 节点超过 %d 个", kMaxNodes)};
    ns.push_back(std::move(n));
    int me = (int)ns.size() - 1;
    if (ns[me].parent >= 0) ns[ns[me].parent].kids.push_back(me);
    stack.push_back({ind, me});
  }
  if (ns.empty()) throw Fail{L"Mermaid 语法错误: 思维导图是空的"};

  const float k = M.fs / 14.f;
  // sizes (a node's subtree before its own: children come after their parent, so a reverse pass sees them first)
  for (size_t i = 0; i < ns.size(); i++) {
    MNode& n = ns[i];
    if (n.parent >= 0) n.branch = n.depth == 1 ? (int)(std::find(ns[n.parent].kids.begin(), ns[n.parent].kids.end(), (int)i) -
                                                       ns[n.parent].kids.begin())
                                               : ns[n.parent].branch;
    float scale = n.depth == 0 ? 1.15f : n.depth == 1 ? 1.05f : 1.f;
    Label lb;
    n.label = M.Make(n.text.empty() ? L" " : n.text, 220 * k, scale, n.depth <= 1, &lb);
    float tw = std::max(lb.w, 8 * k), th = lb.h;
    uint8_t shp = n.shape ? n.shape : n.depth <= 1 ? (uint8_t)S_Round : 0;
    n.shape = shp;
    switch (shp) {
      case S_Circle: {
        float dm = std::hypot(tw, th) + 12 * k;
        n.w = n.h = dm;
        break;
      }
      case S_Bang: n.w = tw * 1.5f + 28 * k, n.h = th * 1.6f + 28 * k; break;
      case S_Cloud: n.w = tw * 1.3f + 30 * k, n.h = th * 1.4f + 24 * k; break;
      case S_Hex: n.w = tw + th + 28 * k, n.h = th + 16 * k; break;
      case 0: n.w = tw + 8 * k, n.h = th + 10 * k; break;
      default: n.w = tw + (n.depth == 0 ? 36 : 24) * k, n.h = th + (n.depth == 0 ? 20 : 14) * k;
    }
  }
  auto vgap = [&](const MNode& n) { return n.depth <= 1 ? 16 * k : 6 * k; };  // between n's children
  auto hgap = [&](const MNode& n) { return n.depth == 0 ? 56 * k : 34 * k; };   // from n to its children
  for (size_t i = ns.size(); i-- > 0;) {
    MNode& n = ns[i];
    float sum = 0;
    for (size_t j = 0; j < n.kids.size(); j++) sum += ns[n.kids[j]].sub + (j ? vgap(n) : 0);
    n.sub = std::max(n.h, sum);
  }
  // the root's branches: the first ones to the right, the rest to the left, the two sides about as tall
  MNode& root = ns[0];
  std::vector<int> right, left;
  {
    float total = 0;
    for (int c : root.kids) total += ns[c].sub;
    float acc = 0;
    size_t cut = 0;
    float best = 1e30f;
    for (size_t j = 0; j <= root.kids.size(); j++) {
      float diff = std::abs(acc - (total - acc));
      if (j > 0 && diff < best) best = diff, cut = j;
      if (j < root.kids.size()) acc += ns[root.kids[j]].sub;
    }
    if (root.kids.size() == 1) cut = 1;
    right.assign(root.kids.begin(), root.kids.begin() + cut);
    left.assign(root.kids.begin() + cut, root.kids.end());
  }
  // places a list of siblings in a column [top, top + their height], recursively (an explicit stack: deep trees)
  auto place = [&](const std::vector<int>& col, float top, int side, float parentEdge, float gap, float vg) {
    struct Job {
      int n;
      float top, edge;
    };
    std::vector<Job> jobs;
    float y = top;
    for (int c : col) {
      jobs.push_back({c, y, parentEdge});
      y += ns[c].sub + vg;
    }
    (void)gap;
    while (!jobs.empty()) {
      Job j = jobs.back();
      jobs.pop_back();
      MNode& n = ns[j.n];
      n.side = side;
      n.y = j.top + n.sub / 2;
      float g = hgap(ns[n.parent]);
      n.x = j.edge + side * (g + n.w / 2);
      float sum = 0;
      for (size_t q = 0; q < n.kids.size(); q++) sum += ns[n.kids[q]].sub + (q ? vgap(n) : 0);
      float cy = j.top + (n.sub - sum) / 2;
      float edge = n.x + side * n.w / 2;
      for (int c : n.kids) {
        jobs.push_back({c, cy, edge});
        cy += ns[c].sub + vgap(n);
      }
    }
  };
  auto height = [&](const std::vector<int>& col) {
    float s = 0;
    for (size_t j = 0; j < col.size(); j++) s += ns[col[j]].sub + (j ? vgap(root) : 0);
    return s;
  };
  root.x = root.y = 0;
  place(right, -height(right) / 2, 1, root.w / 2, 0, vgap(root));
  place(left, -height(left) / 2, -1, -root.w / 2, 0, vgap(root));
  // a parent sits at the middle of its children (the column placement centred it on its subtree already)

  // bounds, title, translation
  D2D1_RECT_F bb{1e30f, 1e30f, -1e30f, -1e30f};
  for (auto& n : ns)
    bb = {std::min(bb.left, n.x - n.w / 2), std::min(bb.top, n.y - n.h / 2), std::max(bb.right, n.x + n.w / 2),
          std::max(bb.bottom, n.y + n.h / 2)};
  Label tl;
  int ti = src.title.empty() ? -1 : M.Make(CleanLabel(src.title), 1e4f, 1.15f, true, &tl);
  const float margin = 12 * k;
  float titleH = ti >= 0 ? tl.h + 14 * k : 0;
  float bw = bb.right - bb.left, bh = bb.bottom - bb.top;
  float W = std::max(bw, tl.w) + 2 * margin, H = bh + titleH + 2 * margin;
  if (W > kMaxW || H > kMaxH) throw Fail{L"图太大: 无法在合理的尺寸内绘制"};
  d.w = W;
  d.h = H;
  float ox = margin + (W - 2 * margin - bw) / 2 - bb.left, oy = margin + titleH - bb.top;
  if (ti >= 0) AddText(d, ti, W / 2, margin + tl.h / 2);
  for (auto& n : ns) n.x += ox, n.y += oy;

  // edges first (under the nodes): from the parent's side to the child's, a smooth S in the branch's colour
  auto rectOf = [](const MNode& n) { return D2D1_RECT_F{n.x - n.w / 2, n.y - n.h / 2, n.x + n.w / 2, n.y + n.h / 2}; };
  for (size_t i = 1; i < ns.size(); i++) {
    const MNode& n = ns[i];
    const MNode& p = ns[n.parent];
    uint8_t role = (uint8_t)(Series0 + n.branch % 12);
    D2D1_POINT_2F a{p.x + n.side * p.w / 2, p.shape == 0 ? p.y + p.h / 2 : p.y};
    if (p.depth == 0) a = {p.x + n.side * p.w / 2 * 0.9f, p.y};
    D2D1_POINT_2F b{n.x - n.side * n.w / 2, n.shape == 0 ? n.y + n.h / 2 : n.y};
    float dx = (b.x - a.x) / 2;
    float sw = n.depth == 1 ? 3.f * k : n.depth == 2 ? 2.f * k : 1.4f * k;
    auto pts = Cubic(a, {a.x + dx, a.y}, {b.x - dx, b.y}, b, 18);
    AddLine(d, pts, role, sw);
    GEdge e;
    e.from = p.text;
    e.to = n.text;
    e.a = n.parent;
    e.b = (int)i;
    e.pts = std::move(pts);
    d.edges.push_back(std::move(e));
  }
  for (size_t i = 0; i < ns.size(); i++) {
    const MNode& n = ns[i];
    D2D1_RECT_F r = rectOf(n);
    uint8_t ser = (uint8_t)(Series0 + n.branch % 12), tint = (uint8_t)(Tint0 + n.branch % 12);
    if (n.depth == 0) {  // the root: the accent colour, white text
      Item& it = AddShape(d, n.shape == 0 ? (uint8_t)S_Round : n.shape, r, NumFill, NumFill, 0);
      it.radius = std::min(r.bottom - r.top, 40 * k) / 2;
      it.noStroke = true;
      AddText(d, n.label, n.x, n.y);
      d.items.back().fillRole = NumText;
    } else if (n.shape == 0) {  // text over a line in the branch's colour
      AddText(d, n.label, n.x, n.y - 1 * k);
      float sw = n.depth == 2 ? 2.f * k : 1.4f * k;
      AddLine(d, {{r.left, r.bottom}, {r.right, r.bottom}}, ser, sw);
    } else {
      Item& it = AddShape(d, n.shape, r, tint, ser, (n.depth == 1 ? 1.6f : 1.2f) * k);
      it.radius = n.depth == 1 ? (r.bottom - r.top) / 2 : 6 * k;
      AddText(d, n.label, n.x, n.y);
    }
    GNode g;
    g.id = n.text;
    g.r = r;
    g.layer = n.depth;
    g.order = (int)i;
    g.shape = n.shape;
    d.nodes.push_back(std::move(g));
  }
  int maxDepth = 0;
  for (auto& n : ns) maxDepth = std::max(maxDepth, n.depth);
  d.layers = maxDepth + 1;
  d.stats = Format(L"nodes %d, branches %d (right %d, left %d), depth %d", (int)ns.size(), (int)root.kids.size(),
                   (int)right.size(), (int)left.size(), maxDepth);
}

// (the other types are in mermaid_time.cpp and mermaid_git.cpp)
}  // namespace mermaid
