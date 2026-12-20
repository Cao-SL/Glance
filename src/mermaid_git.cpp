// Mermaid git graphs: commits, branches, checkouts, merges and cherry-picks, one coloured lane per branch.
#include <cmath>

#include "mermaid_impl.h"

namespace mermaid {
namespace {
constexpr int kMaxBranches = 120;

struct GitCommit {
  wstring id;  // explicit (shown) or generated (not shown)
  bool explicitId = false;
  int branch = 0;
  std::vector<int> parents;
  int type = 0;  // 0 normal, 1 reverse, 2 highlight
  bool merge = false, cherry = false;
  std::vector<wstring> tags;
  int line = 0;
};
struct GitBranch {
  wstring name;
  int head = -1, from = -1;  // its latest commit; the commit it was created at
  int order = -1, created = 0;
  int lane = 0;
};

// key: value attributes ("id: \"x\" tag: \"v1\" type: HIGHLIGHT")
std::vector<std::pair<wstring, wstring>> Attrs(const wstring& s, int line) {
  std::vector<std::pair<wstring, wstring>> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && Sp(s[i])) i++;
    if (i >= s.size()) break;
    size_t c = s.find(L':', i);
    if (c == wstring::npos) Throw(line, Format(L"无法识别的内容 \"%s\"", s.substr(i, 24).c_str()));
    wstring key = LowerW(TrimW(s.substr(i, c - i)));
    i = c + 1;
    while (i < s.size() && Sp(s[i])) i++;
    wstring v;
    if (i < s.size() && (s[i] == '"' || s[i] == '\'')) {
      wchar_t q = s[i];
      size_t e = s.find(q, i + 1);
      if (e == wstring::npos) Throw(line, L"引号没有闭合");
      v = s.substr(i + 1, e - i - 1);
      i = e + 1;
    } else {
      size_t e = i;
      while (e < s.size() && !Sp(s[e])) e++;
      v = s.substr(i, e - i);
      i = e;
    }
    if (key != L"id" && key != L"tag" && key != L"type" && key != L"order" && key != L"parent" && key != L"msg")
      Throw(line, Format(L"无法识别的属性 \"%s\"", key.substr(0, 24).c_str()));
    out.push_back({key, v});
  }
  return out;
}
}  // namespace

void BuildGit(const Source& src, Measurer& M, Diagram& d) {
  d.type = 10;
  int dir = 0;  // 0 LR, 1 TB, 2 BT
  {
    wstring h = TrimW(src.header.substr(8));
    if (!h.empty() && h.back() == ':') h = TrimW(h.substr(0, h.size() - 1));
    if (!h.empty() && h[0] == ':') h = TrimW(h.substr(1));
    if (h == L"TB" || h == L"TD") dir = 1;
    else if (h == L"BT") dir = 2;
    else if (!h.empty() && h != L"LR") Throw(src.headerLine, Format(L"无法识别的方向 \"%s\"（应为 LR、TB 或 BT）", h.substr(0, 16).c_str()));
  }
  d.dir = dir == 0 ? L"LR" : dir == 1 ? L"TB" : L"BT";
  std::vector<GitBranch> bs{{L"main", -1, -1, -1, 0, 0}};
  std::vector<GitCommit> cs;
  std::map<wstring, int> byId;
  int cur = 0;
  auto branchOf = [&](const wstring& n) {
    for (size_t i = 0; i < bs.size(); i++)
      if (bs[i].name == n) return (int)i;
    return -1;
  };
  auto addCommit = [&](GitCommit c, const std::vector<std::pair<wstring, wstring>>& at, int line) {
    for (auto& [kk, v] : at) {
      if (kk == L"id") {
        if (v.empty()) Throw(line, L"提交 ID 不能为空");
        c.id = v, c.explicitId = true;
      } else if (kk == L"tag") {
        if (!v.empty()) c.tags.push_back(v);
      } else if (kk == L"type") {
        if (v == L"NORMAL") c.type = 0;
        else if (v == L"REVERSE") c.type = 1;
        else if (v == L"HIGHLIGHT") c.type = 2;
        else Throw(line, Format(L"无法识别的提交类型 \"%s\"（应为 NORMAL、REVERSE 或 HIGHLIGHT）", v.substr(0, 16).c_str()));
      } else if (kk == L"order")
        Throw(line, L"order 只能用于 branch");
    }
    if ((int)cs.size() >= kMaxNodes) throw Fail{Format(L"图太大: 提交超过 %d 个", kMaxNodes)};
    if (!c.explicitId) c.id = Format(L"%d-commit", (int)cs.size());
    if (byId.count(c.id)) Throw(line, Format(L"提交 ID \"%s\" 重复", c.id.substr(0, 40).c_str()));
    c.branch = cur;
    c.line = line;
    byId[c.id] = (int)cs.size();
    cs.push_back(std::move(c));
    bs[cur].head = (int)cs.size() - 1;
  };
  for (auto& l : src.lines) {
    wstring t = TrimW(l.text);
    size_t e = 0;
    while (e < t.size() && !Sp(t[e])) e++;
    wstring kw = t.substr(0, e), rest = TrimW(t.substr(e));
    if (kw == L"commit") {
      GitCommit c;
      if (bs[cur].head >= 0) c.parents.push_back(bs[cur].head);
      addCommit(std::move(c), Attrs(rest, l.no), l.no);
    } else if (kw == L"branch") {
      size_t ne = 0;
      while (ne < rest.size() && !Sp(rest[ne])) ne++;
      wstring name = rest.substr(0, ne);
      if (name.size() >= 2 && name[0] == '"' && name.back() == '"') name = name.substr(1, name.size() - 2);
      if (name.empty()) Throw(l.no, L"branch 后缺少分支名");
      if (branchOf(name) >= 0) Throw(l.no, Format(L"分支 \"%s\" 已存在", name.substr(0, 40).c_str()));
      if ((int)bs.size() >= kMaxBranches) throw Fail{Format(L"图太大: 分支超过 %d 个", kMaxBranches)};
      GitBranch b{name, bs[cur].head, bs[cur].head, -1, (int)bs.size(), 0};
      for (auto& [kk, v] : Attrs(rest.substr(ne), l.no)) {
        if (kk != L"order") Throw(l.no, Format(L"branch 不支持属性 \"%s\"", kk.c_str()));
        double o;
        wchar_t* end = nullptr;
        o = wcstod(v.c_str(), &end);
        if (v.empty() || !end || *end || !std::isfinite(o) || o < 0 || o > 1e6)
          Throw(l.no, Format(L"order 应为非负整数，而不是 \"%s\"", v.substr(0, 16).c_str()));
        b.order = (int)o;
      }
      bs.push_back(std::move(b));
      cur = (int)bs.size() - 1;
    } else if (kw == L"checkout" || kw == L"switch") {
      wstring name = rest;
      if (name.size() >= 2 && name[0] == '"' && name.back() == '"') name = name.substr(1, name.size() - 2);
      if (name.empty()) Throw(l.no, kw + L" 后缺少分支名");
      int b = branchOf(name);
      if (b < 0) Throw(l.no, Format(L"分支 \"%s\" 不存在（先用 branch 创建）", name.substr(0, 40).c_str()));
      cur = b;
    } else if (kw == L"merge") {
      size_t ne = 0;
      while (ne < rest.size() && !Sp(rest[ne])) ne++;
      wstring name = rest.substr(0, ne);
      if (name.size() >= 2 && name[0] == '"' && name.back() == '"') name = name.substr(1, name.size() - 2);
      if (name.empty()) Throw(l.no, L"merge 后缺少分支名");
      int b = branchOf(name);
      if (b < 0) Throw(l.no, Format(L"分支 \"%s\" 不存在", name.substr(0, 40).c_str()));
      if (b == cur) Throw(l.no, L"不能把分支合并到它自己");
      if (bs[b].head < 0) Throw(l.no, Format(L"分支 \"%s\" 还没有提交，无法合并", name.substr(0, 40).c_str()));
      if (bs[cur].head < 0) Throw(l.no, Format(L"当前分支 \"%s\" 还没有提交，无法合并", bs[cur].name.substr(0, 40).c_str()));
      if (bs[cur].head == bs[b].head) Throw(l.no, Format(L"分支 \"%s\" 与当前分支的最新提交相同，无需合并", name.substr(0, 40).c_str()));
      GitCommit c;
      c.merge = true;
      c.parents = {bs[cur].head, bs[b].head};
      addCommit(std::move(c), Attrs(rest.substr(ne), l.no), l.no);
    } else if (kw == L"cherry-pick") {
      auto at = Attrs(rest, l.no);
      wstring from;
      std::vector<std::pair<wstring, wstring>> keep;
      for (auto& a : at)
        if (a.first == L"id") from = a.second;
        else if (a.first != L"parent") keep.push_back(a);
      if (from.empty()) Throw(l.no, L"cherry-pick 需要 id: \"提交 ID\"");
      auto it = byId.find(from);
      if (it == byId.end()) Throw(l.no, Format(L"提交 \"%s\" 不存在", from.substr(0, 40).c_str()));
      if (cs[it->second].branch == cur) Throw(l.no, L"不能拣选当前分支上的提交");
      if (bs[cur].head < 0) Throw(l.no, L"当前分支还没有提交，无法拣选");
      GitCommit c;
      c.cherry = true;
      c.parents = {bs[cur].head};
      bool tagged = false;
      for (auto& a : keep) tagged = tagged || a.first == L"tag";
      if (!tagged) c.tags.push_back(L"cherry-pick: " + from);
      addCommit(std::move(c), keep, l.no);
    } else
      Throw(l.no, Format(L"无法识别的命令 \"%s\"（应为 commit、branch、checkout、merge 或 cherry-pick）", kw.substr(0, 24).c_str()));
  }
  if (cs.empty()) throw Fail{L"Mermaid 语法错误: 没有任何提交"};

  // lanes: by order (as given, else creation)
  {
    std::vector<int> idx(bs.size());
    for (size_t i = 0; i < idx.size(); i++) idx[i] = (int)i;
    std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) {
      double ka = bs[a].order >= 0 ? bs[a].order : bs[a].created, kb = bs[b].order >= 0 ? bs[b].order : bs[b].created;
      return ka < kb;
    });
    for (size_t i = 0; i < idx.size(); i++) bs[idx[i]].lane = (int)i;
  }
  const float k = M.fs / 14.f, R = 9 * k, pad = 8 * k;
  const bool lr = dir == 0;
  // labels: branch names, commit ids, tags
  std::vector<int> bl(bs.size());
  float branchW = 0, branchH = 0;
  for (size_t i = 0; i < bs.size(); i++) {
    bl[i] = M.Make(bs[i].name, 200 * k, 0.95f, true);
    branchW = std::max(branchW, M.Get(bl[i]).w + 2 * pad);
    branchH = std::max(branchH, M.Get(bl[i]).h + 8 * k);
  }
  struct CL {
    int id = -1, tag = -1;
    float idW = 0, idH = 0, tagW = 0, tagH = 0;
  };
  std::vector<CL> cl(cs.size());
  for (size_t i = 0; i < cs.size(); i++) {
    if (cs[i].explicitId) {
      cl[i].id = M.Make(CleanLabel(cs[i].id), 160 * k, 0.85f);
      cl[i].idW = M.Get(cl[i].id).w + 8 * k, cl[i].idH = M.Get(cl[i].id).h + 4 * k;
    }
    if (!cs[i].tags.empty()) {
      wstring t;
      for (auto& g : cs[i].tags) t += (t.empty() ? L"" : L", ") + CleanLabel(g);
      cl[i].tag = M.Make(t, 200 * k, 0.85f);
      cl[i].tagW = M.Get(cl[i].tag).w + 16 * k, cl[i].tagH = M.Get(cl[i].tag).h + 6 * k;
    }
  }
  // positions: u along the commits, v across the lanes (LR: x, y; TB: y, x). Lines between lanes always reach a
  // commit from the +v side or along its lane, so its labels go on the -v side (LR: above it; TB / BT: left of it),
  // where nothing crosses them.
  std::vector<float> u(cs.size()), laneV(bs.size());
  std::vector<float> side(cs.size(), 0);  // per commit: the room its labels take on the -v side, beyond R
  for (size_t i = 0; i < cs.size(); i++) {
    if (lr) side[i] = (cl[i].id >= 0 ? cl[i].idH + 4 * k : 0) + (cl[i].tag >= 0 ? cl[i].tagH + 6 * k : 0);
    else side[i] = (cl[i].id >= 0 ? cl[i].idW + 8 * k : 0) + (cl[i].tag >= 0 ? cl[i].tagW + 8 * k : 0);
  }
  std::vector<float> laneSide(bs.size(), 0);  // per lane (index): the most of it
  for (size_t i = 0; i < cs.size(); i++) laneSide[bs[cs[i].branch].lane] = std::max(laneSide[bs[cs[i].branch].lane], side[i]);
  std::vector<float> nameExt(bs.size(), 0);  // per lane: half the branch name's extent across the lanes
  for (size_t i = 0; i < bs.size(); i++) nameExt[bs[i].lane] = lr ? branchH / 2 : M.Get(bl[i]).w / 2 + pad;
  std::vector<float> laneAt(bs.size(), 0);
  for (size_t L = 0; L < bs.size(); L++) {
    float need = R + (laneSide[L] > 0 ? 6 * k + laneSide[L] : 0);  // (-v of lane L)
    if (L == 0) laneAt[L] = std::max(need, nameExt[L]);
    else
      laneAt[L] = laneAt[L - 1] + std::max({lr ? 46 * k : 56 * k, R + 10 * k + need, nameExt[L - 1] + nameExt[L] + 12 * k});
  }
  for (size_t i = 0; i < bs.size(); i++) laneV[i] = laneAt[bs[i].lane];
  float uStart, uEnd;
  if (lr) {
    uStart = branchW + 24 * k;
    float prevHalf = 0, x = uStart;
    for (size_t i = 0; i < cs.size(); i++) {
      float half = std::max({R, cl[i].idW / 2, cl[i].tagW / 2});
      x += i == 0 ? half + 6 * k : std::max(40 * k, prevHalf + half + 12 * k);
      u[i] = x;
      prevHalf = half;
    }
    uEnd = x + prevHalf + 18 * k;
  } else {
    uStart = branchH + 22 * k;
    float y = uStart;
    for (size_t i = 0; i < cs.size(); i++) {
      float half = std::max({R, cl[i].idH / 2, cl[i].tagH / 2});
      y += i == 0 ? half + 8 * k : std::max(36 * k, 2 * half + 12 * k);
      u[i] = y;
    }
    uEnd = y + R + 18 * k;
  }
  // the drawing's extent
  Label tl;
  int ti = src.title.empty() ? -1 : M.Make(CleanLabel(src.title), 1e4f, 1.15f, true, &tl);
  const float margin = 12 * k;
  float titleH = ti >= 0 ? tl.h + 16 * k : 0;
  float vLo = 0, vHi = laneAt.back() + std::max(R, nameExt.back());
  for (size_t L = 0; L < bs.size(); L++) vHi = std::max(vHi, laneAt[L] + std::max(R, nameExt[L]));
  float bodyW = lr ? uEnd : vHi - vLo, bodyH = lr ? vHi - vLo : uEnd;
  float W = std::max(bodyW, tl.w) + 2 * margin, H = bodyH + titleH + 2 * margin;
  if (W > kMaxW || H > kMaxH) throw Fail{L"图太大: 无法在合理的尺寸内绘制"};
  d.w = W;
  d.h = H;
  if (ti >= 0) AddText(d, ti, W / 2, margin + tl.h / 2);
  float ox = margin + (W - 2 * margin - bodyW) / 2, oy = margin + titleH;
  // (u, v) to the drawing
  auto P = [&](float uu, float vv) -> D2D1_POINT_2F {
    if (lr) return {ox + uu, oy + vv - vLo};
    if (dir == 2) uu = uEnd - uu;  // BT: the commits go up
    return {ox + vv - vLo, oy + uu};
  };
  auto laneRole = [&](int b) { return (uint8_t)(Series0 + bs[b].lane % 12); };
  auto laneTint = [&](int b) { return (uint8_t)(Tint0 + bs[b].lane % 12); };
  // lane lines: from where the branch starts to the end
  for (size_t b = 0; b < bs.size(); b++) {
    int first = -1;
    for (size_t i = 0; i < cs.size() && first < 0; i++)
      if (cs[i].branch == (int)b) first = (int)i;
    // (a branch with commits: from its first one, where the curve from its parent arrives; one without: dashed,
    // from the commit it was made at)
    int f = bs[b].from;
    float u0 = first >= 0 ? u[first] : f >= 0 ? u[f] : uStart;
    if (first < 0 && f >= 0 && laneV[cs[f].branch] != laneV[b])
      AddLine(d, {P(u0, laneV[cs[f].branch]), P(u0, laneV[b])}, laneRole((int)b), 1.5f * k, 1);
    AddLine(d, {P(u0, laneV[b]), P(uEnd - 6 * k, laneV[b])}, laneRole((int)b), first < 0 ? 1.5f * k : 2.f * k, first < 0 ? 1 : 0);
  }
  // parent links between lanes: a rounded corner (down from the parent, or into the child)
  auto link = [&](int from, int to, uint8_t role, uint8_t dash) {
    float u1 = u[from], v1 = laneV[cs[from].branch], u2 = u[to], v2 = laneV[cs[to].branch];
    std::vector<D2D1_POINT_2F> pts;
    if (v1 == v2) pts = {P(u1, v1), P(u2, v2)};
    else {
      float rr = std::min({14 * k, std::abs(v2 - v1) / 2, std::abs(u2 - u1) / 2});
      float sv = v2 > v1 ? 1.f : -1.f;
      bool turnAtParent = bs[cs[to].branch].lane > bs[cs[from].branch].lane;  // branching out: down at the parent
      if (turnAtParent) {
        pts.push_back(P(u1, v1));
        auto c = Cubic(P(u1, v2 - sv * rr), P(u1, v2 - sv * rr * 0.45f), P(u1 + rr * 0.45f, v2), P(u1 + rr, v2), 6);
        pts.insert(pts.end(), c.begin(), c.end());
        pts.push_back(P(u2, v2));
      } else {
        pts.push_back(P(u1, v1));
        auto c = Cubic(P(u2 - rr, v1), P(u2 - rr * 0.45f, v1), P(u2, v1 + sv * rr * 0.45f), P(u2, v1 + sv * rr), 6);
        pts.insert(pts.end(), c.begin(), c.end());
        pts.push_back(P(u2, v2));
      }
    }
    AddLine(d, pts, role, 2.f * k, dash);
    GEdge e;
    e.from = cs[from].id;
    e.to = cs[to].id;
    e.a = from;
    e.b = to;
    e.pts = pts;
    d.edges.push_back(std::move(e));
  };
  for (size_t i = 0; i < cs.size(); i++)
    for (int p : cs[i].parents) {
      if (p >= 0 && cs[p].branch != cs[i].branch) {
        int hi = bs[cs[p].branch].lane > bs[cs[i].branch].lane ? cs[p].branch : cs[i].branch;
        link(p, (int)i, laneRole(hi), 0);
      } else if (p >= 0) {  // (on the lane line; kept for the dump)
        GEdge e;
        e.from = cs[p].id;
        e.to = cs[i].id;
        e.a = p;
        e.b = (int)i;
        e.pts = {P(u[p], laneV[cs[p].branch]), P(u[i], laneV[cs[i].branch])};
        d.edges.push_back(std::move(e));
      }
    }
  // branch names
  for (size_t b = 0; b < bs.size(); b++) {
    const Label& lb = M.Get(bl[b]);
    float w = lb.w + 2 * pad, h = branchH;
    D2D1_POINT_2F c = lr ? D2D1_POINT_2F{ox + branchW / 2, oy + laneV[b] - vLo} : P(uStart - branchH / 2 - 14 * k, laneV[b]);
    D2D1_RECT_F r{c.x - w / 2, c.y - h / 2, c.x + w / 2, c.y + h / 2};
    Item& it = AddShape(d, S_Round, r, laneTint((int)b), laneRole((int)b), 1.4f * k);
    it.radius = h / 2;
    AddText(d, bl[b], c.x, c.y);
    GNode g;
    g.id = L"branch " + bs[b].name;
    g.r = r;
    g.layer = bs[b].lane;
    d.nodes.push_back(std::move(g));
  }
  // commits, their ids and tags
  for (size_t i = 0; i < cs.size(); i++) {
    const GitCommit& c = cs[i];
    D2D1_POINT_2F p = P(u[i], laneV[c.branch]);
    uint8_t role = laneRole(c.branch);
    D2D1_RECT_F r{p.x - R, p.y - R, p.x + R, p.y + R};
    if (c.type == 2) {  // highlight: a square
      D2D1_RECT_F q{p.x - R * 0.9f, p.y - R * 0.9f, p.x + R * 0.9f, p.y + R * 0.9f};
      AddShape(d, S_Rect, q, role, Bg, 0).noStroke = true;
      AddShape(d, S_Rect, {q.left + 3 * k, q.top + 3 * k, q.right - 3 * k, q.bottom - 3 * k}, Bg, role, 0).noStroke = true;
      AddShape(d, S_Rect, {q.left + 5 * k, q.top + 5 * k, q.right - 5 * k, q.bottom - 5 * k}, role, role, 0).noStroke = true;
    } else {
      AddShape(d, S_Circle, r, role, Bg, 2.f * k);
      if (c.merge) AddShape(d, S_Circle, {p.x - R * 0.45f, p.y - R * 0.45f, p.x + R * 0.45f, p.y + R * 0.45f}, Bg, Bg, 0).noStroke = true;
      if (c.type == 1) {  // reverse: a cross
        float q = R * 0.45f;
        AddLine(d, {{p.x - q, p.y - q}, {p.x + q, p.y + q}}, Bg, 2.f * k);
        AddLine(d, {{p.x - q, p.y + q}, {p.x + q, p.y - q}}, Bg, 2.f * k);
      }
      if (c.cherry) {  // cherry-pick: two small cherries
        float q = R * 0.32f;
        AddShape(d, S_Circle, {p.x - 2 * q, p.y, p.x, p.y + 2 * q}, Bg, Bg, 0).noStroke = true;
        AddShape(d, S_Circle, {p.x, p.y, p.x + 2 * q, p.y + 2 * q}, Bg, Bg, 0).noStroke = true;
        AddLine(d, {{p.x - q, p.y + q * 0.6f}, {p.x, p.y - q * 1.6f}, {p.x + q, p.y + q * 0.6f}}, Bg, 1.2f * k);
      }
    }
    GNode g;
    g.id = c.id;
    g.r = r;
    g.layer = bs[c.branch].lane;
    g.order = (int)i;
    g.shape = c.type == 2 ? (uint8_t)S_Rect : (uint8_t)S_Circle;
    d.nodes.push_back(std::move(g));
    // the labels on the -v side: LR above (the id, then the tag over it); TB / BT to the left (the id, then the tag)
    float cur = lr ? p.y - R - 4 * k : p.x - R - 8 * k;
    if (cl[i].id >= 0) {
      if (lr) {
        AddText(d, cl[i].id, p.x, cur - cl[i].idH / 2);
        cur -= cl[i].idH + 6 * k;
      } else {
        float w = cl[i].idW - 8 * k;
        AddTextLeft(d, cl[i].id, cur - w, p.y);
        cur -= w + 10 * k;
      }
      d.items.back().fillRole = EdgeText;
    }
    if (cl[i].tag >= 0) {
      float w = cl[i].tagW, h = cl[i].tagH;
      D2D1_RECT_F tr = lr ? D2D1_RECT_F{p.x - w / 2, cur - h, p.x + w / 2, cur} : D2D1_RECT_F{cur - w, p.y - h / 2, cur, p.y + h / 2};
      Item& it = AddShape(d, S_Round, tr, LabelBg, Grid, 1.2f * k);
      it.radius = 4 * k;
      // a tag's hole
      float hr = 2 * k, hx = tr.left + 6 * k, hy = (tr.top + tr.bottom) / 2;
      AddShape(d, S_Circle, {hx - hr, hy - hr, hx + hr, hy + hr}, Bg, Grid, 1.f * k);
      AddText(d, cl[i].tag, (tr.left + 10 * k + tr.right) / 2, hy);
      GNode tg;
      tg.id = L"tag " + c.id;
      tg.r = tr;
      tg.layer = bs[c.branch].lane;
      tg.order = (int)i;
      d.nodes.push_back(std::move(tg));
    }
  }
  d.layers = (int)bs.size();
  int merges = 0, picks = 0;
  for (auto& c : cs) merges += c.merge, picks += c.cherry;
  d.stats = Format(L"commits %d, branches %d, merges %d, cherry-picks %d", (int)cs.size(), (int)bs.size(), merges, picks);
}
}  // namespace mermaid
