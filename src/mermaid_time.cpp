// Mermaid timelines and user journeys: sections of columns (periods with their events; tasks with their scores).
#include <cmath>

#include "mermaid_impl.h"

namespace mermaid {
namespace {
constexpr int kMaxColumns = 600, kMaxTimeEvents = 3000;

float LW(Measurer& M, int i) { return i >= 0 ? M.d->labels[i].w : 0; }
float LH(Measurer& M, int i) { return i >= 0 ? M.d->labels[i].h : 0; }
int MakeLeft(Measurer& M, const wstring& t, float maxW, float scale = 1, bool bold = false) {
  int i = M.Make(t, maxW, scale, bold);
  if (i >= 0) M.d->labels[i].lay->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  return i;
}
D2D1_RECT_F Box(float l, float t, float w, float h) { return {l, t, l + w, t + h}; }
void Node(Diagram& d, const wstring& id, const D2D1_RECT_F& r, int layer, int order) {
  GNode g;
  g.id = id;
  g.r = r;
  g.layer = layer;
  g.order = order;
  d.nodes.push_back(std::move(g));
}
// "title ..." (a quoted title: its quotes dropped)
bool TitleLine(const wstring& t, wstring& title) {
  if (!Kw(t, L"title")) return false;
  title = TrimW(t.substr(5));
  if (title.size() >= 2 && (title[0] == '"' || title[0] == '\'') && title.back() == title[0]) title = title.substr(1, title.size() - 2);
  return true;
}
// "a : b : c" split at the colons (none inside the parts)
std::vector<wstring> Colons(const wstring& t) {
  std::vector<wstring> out;
  size_t a = 0;
  for (;;) {
    size_t c = t.find(L':', a);
    out.push_back(TrimW(t.substr(a, c == wstring::npos ? wstring::npos : c - a)));
    if (c == wstring::npos) break;
    a = c + 1;
  }
  return out;
}
}  // namespace

// ================================================================ timeline
void BuildTimeline(const Source& src, Measurer& M, Diagram& d) {
  d.type = 8;
  {
    wstring h = TrimW(src.header.substr(8));
    if (!h.empty() && h != L"LR" && h != L"TD" && h != L"TB")
      Throw(src.headerLine, Format(L"无法识别的内容 \"%s\"", h.substr(0, 24).c_str()));
  }
  struct Period {
    wstring text;
    std::vector<wstring> events;
    int section = -1;
  };
  std::vector<wstring> sections;
  std::vector<Period> ps;
  wstring title = src.title;
  int events = 0;
  for (auto& l : src.lines) {
    wstring t = TrimW(l.text);
    if (TitleLine(t, title)) continue;
    if (Kw(t, L"section")) {
      wstring s = TrimW(t.substr(7));
      if (s.empty()) Throw(l.no, L"section 后缺少名称");
      if ((int)sections.size() >= kMaxColumns) throw Fail{Format(L"图太大: 分组超过 %d 个", kMaxColumns)};
      sections.push_back(CleanLabel(s));
      continue;
    }
    std::vector<wstring> parts = Colons(t);
    if (t[0] == ':') {  // ": event": more events of the period above
      if (ps.empty()) Throw(l.no, L"事件前缺少时间段");
    } else {
      if (parts[0].empty()) Throw(l.no, L"缺少时间段");
      if ((int)ps.size() >= kMaxColumns) throw Fail{Format(L"图太大: 时间段超过 %d 个", kMaxColumns)};
      ps.push_back({CleanLabel(parts[0]), {}, (int)sections.size() - 1});
    }
    for (size_t i = 1; i < parts.size(); i++) {
      if (parts[i].empty()) continue;
      if (++events > kMaxTimeEvents) throw Fail{Format(L"图太大: 事件超过 %d 个", kMaxTimeEvents)};
      ps.back().events.push_back(CleanLabel(parts[i]));
    }
  }
  if (ps.empty() && sections.empty()) throw Fail{L"Mermaid 语法错误: 时间线是空的"};

  const float k = M.fs / 14.f, wrap = 160 * k, padX = 12 * k, padY = 8 * k, colGap = 18 * k, evGap = 10 * k;
  // the columns: the periods, and an empty one for a section without any
  struct Col {
    int period = -1, section = -1;
    int label = -1;
    std::vector<int> ev;
  };
  std::vector<Col> cols;
  {
    size_t p = 0;
    for (int s = -1; s < (int)sections.size(); s++) {
      size_t before = cols.size();
      for (; p < ps.size() && ps[p].section == s; p++) cols.push_back({(int)p, s});
      if (s >= 0 && cols.size() == before) cols.push_back({-1, s});
    }
  }
  float colW = 100 * k, periodH = 0;
  for (auto& c : cols) {
    if (c.period < 0) continue;
    c.label = M.Make(ps[c.period].text, wrap, 1.f, true);
    colW = std::max(colW, LW(M, c.label) + 2 * padX);
    periodH = std::max(periodH, LH(M, c.label) + 2 * padY);
    for (auto& e : ps[c.period].events) {
      int li = M.Make(e.empty() ? L" " : e, wrap);
      c.ev.push_back(li);
      colW = std::max(colW, LW(M, li) + 2 * padX);
    }
  }
  if (periodH == 0) periodH = M.fs + 2 * padY;
  std::vector<int> secLabel(sections.size(), -1);
  float secH = 0;
  for (size_t s = 0; s < sections.size(); s++) {
    secLabel[s] = M.Make(sections[s], 1e4f, 1.f, true);
    secH = std::max(secH, LH(M, secLabel[s]) + 2 * padY);
  }
  // a section wider than its columns widens them all (the columns stay even)
  for (size_t s = 0; s < sections.size(); s++) {
    int n = 0;
    for (auto& c : cols) n += c.section == (int)s;
    float need = LW(M, secLabel[s]) + 2 * padX;
    if (n > 0 && need > n * colW + (n - 1) * colGap) colW = std::max(colW, (need - (n - 1) * colGap) / n);
  }
  Label tl;
  int ti = title.empty() ? -1 : M.Make(CleanLabel(title), 1e4f, 1.15f, true, &tl);
  const float margin = 12 * k;
  float y = margin;
  float titleH = ti >= 0 ? tl.h + 16 * k : 0;
  float secTop = y + titleH, perTop = secTop + (sections.empty() ? 0 : secH + 12 * k);
  float axisY = perTop + periodH + 22 * k, evTop = axisY + 22 * k;
  float bottom = evTop;
  for (auto& c : cols) {
    float h = 0;
    for (size_t i = 0; i < c.ev.size(); i++) h += LH(M, c.ev[i]) + 2 * padY + (i ? evGap : 0);
    bottom = std::max(bottom, evTop + h);
  }
  float colsW = cols.size() * colW + (cols.size() - 1) * colGap;
  float W = std::max(colsW + 2 * margin + 16 * k, tl.w + 2 * margin), H = bottom + margin + 4 * k;
  if (W > kMaxW || H > kMaxH) throw Fail{L"图太大: 无法在合理的尺寸内绘制"};
  d.w = W;
  d.h = H;
  float x0 = (W - colsW - 16 * k) / 2;
  if (ti >= 0) AddText(d, ti, W / 2, margin + tl.h / 2);
  auto colX = [&](size_t i) { return x0 + i * (colW + colGap); };
  // the axis: across every column, an arrow at its end
  AddEdgeLine(d, {{x0 - 6 * k, axisY}, {x0 + colsW + 16 * k, axisY}}, H_Arrow, H_None, k, 2 * k, 0, EdgeLine, 0);
  // sections
  for (size_t s = 0; s < sections.size(); s++) {
    size_t a = cols.size(), b = 0;
    for (size_t i = 0; i < cols.size(); i++)
      if (cols[i].section == (int)s) a = std::min(a, i), b = i;
    if (a == cols.size()) continue;
    uint8_t ser = (uint8_t)(Series0 + s % 12), tint = (uint8_t)(Tint0 + s % 12);
    D2D1_RECT_F r = Box(colX(a), secTop, colX(b) + colW - colX(a), secH);
    Item& it = AddShape(d, S_Round, r, tint, ser, 1.6f * k);
    it.radius = 6 * k;
    AddText(d, secLabel[s], (r.left + r.right) / 2, (r.top + r.bottom) / 2);
    GCluster g;
    g.id = sections[s];
    g.r = {r.left, r.top, r.right, bottom};
    d.clusters.push_back(std::move(g));
  }
  // periods and their events
  for (size_t i = 0; i < cols.size(); i++) {
    const Col& c = cols[i];
    if (c.period < 0) continue;
    int ci = c.section >= 0 ? c.section : (int)i;  // (no sections: a colour per period)
    uint8_t ser = (uint8_t)(Series0 + ci % 12), tint = (uint8_t)(Tint0 + ci % 12);
    float x = colX(i), cx = x + colW / 2;
    float lastY = axisY;
    float ey = evTop;
    std::vector<D2D1_RECT_F> evR;
    for (int li : c.ev) {
      float h = LH(M, li) + 2 * padY;
      evR.push_back(Box(x, ey, colW, h));
      lastY = ey;
      ey += h + evGap;
    }
    AddLine(d, {{cx, perTop + periodH}, {cx, lastY}}, ser, 1.4f * k, 1);  // (under the boxes)
    Item& dot = AddShape(d, S_Circle, Box(cx - 5 * k, axisY - 5 * k, 10 * k, 10 * k), ser, Bg, 2 * k);
    (void)dot;
    D2D1_RECT_F pr = Box(x, perTop, colW, periodH);
    Item& it = AddShape(d, S_Round, pr, tint, ser, 1.6f * k);
    it.radius = 6 * k;
    AddText(d, c.label, cx, perTop + periodH / 2);
    int me = (int)d.nodes.size();
    Node(d, ps[c.period].text, pr, 0, (int)i);
    if (c.section >= 0) d.clusters[c.section].members.push_back(me);
    for (size_t e = 0; e < c.ev.size(); e++) {
      Item& ev = AddShape(d, S_Round, evR[e], Bg, ser, 1.2f * k);
      ev.radius = 5 * k;
      AddText(d, c.ev[e], cx, (evR[e].top + evR[e].bottom) / 2);
      if (c.section >= 0) d.clusters[c.section].members.push_back((int)d.nodes.size());
      Node(d, ps[c.period].text + L": " + ps[c.period].events[e], evR[e], 1, (int)i);
    }
  }
  // (sections stored as clusters: a section with only an empty column has no members)
  d.layers = 2;
  d.stats = Format(L"periods %d, events %d, sections %d", (int)ps.size(), events, (int)sections.size());
}

// ================================================================ journey
void BuildJourney(const Source& src, Measurer& M, Diagram& d) {
  d.type = 9;
  if (!TrimW(src.header.substr(7)).empty()) Throw(src.headerLine, L"journey 后不能有内容");
  struct Task {
    wstring name;
    double score = 0;
    std::vector<int> actors;
    int section = -1;
  };
  std::vector<wstring> sections, actors;
  std::vector<Task> ts;
  wstring title = src.title;
  for (auto& l : src.lines) {
    wstring t = TrimW(l.text);
    if (TitleLine(t, title)) continue;
    if (Kw(t, L"section")) {
      wstring s = TrimW(t.substr(7));
      if (s.empty()) Throw(l.no, L"section 后缺少名称");
      if ((int)sections.size() >= kMaxColumns) throw Fail{Format(L"图太大: 分组超过 %d 个", kMaxColumns)};
      sections.push_back(CleanLabel(s));
      continue;
    }
    std::vector<wstring> parts = Colons(t);
    if (parts.size() < 2) Throw(l.no, L"应为 任务: 评分: 参与者");
    if (parts.size() > 3) Throw(l.no, L"任务中有多余的 \":\"");
    if (parts[0].empty()) Throw(l.no, L"缺少任务名称");
    Task k;
    k.name = CleanLabel(parts[0]);
    wchar_t* end = nullptr;
    k.score = wcstod(parts[1].c_str(), &end);
    if (parts[1].empty() || !end || *end || !std::isfinite(k.score))
      Throw(l.no, Format(L"评分应为 1 到 5 的数字，而不是 \"%s\"", parts[1].substr(0, 16).c_str()));
    if (parts.size() == 3)
      for (auto& a0 : Split(parts[2], L',')) {
        wstring a = CleanLabel(TrimW(a0));
        if (a.empty()) continue;
        auto it = std::find(actors.begin(), actors.end(), a);
        if (it == actors.end()) {
          if (actors.size() >= 60) throw Fail{L"图太大: 参与者超过 60 个"};
          actors.push_back(a);
          it = actors.end() - 1;
        }
        int ai = (int)(it - actors.begin());
        if (std::find(k.actors.begin(), k.actors.end(), ai) == k.actors.end()) k.actors.push_back(ai);
      }
    k.section = (int)sections.size() - 1;
    if ((int)ts.size() >= kMaxColumns) throw Fail{Format(L"图太大: 任务超过 %d 个", kMaxColumns)};
    ts.push_back(std::move(k));
  }
  if (ts.empty()) throw Fail{L"Mermaid 语法错误: 旅程图没有任务"};

  const float k = M.fs / 14.f, wrap = 150 * k, padX = 10 * k, padY = 8 * k, colGap = 14 * k;
  struct Col {
    int task = -1, section = -1, label = -1;
  };
  std::vector<Col> cols;
  {
    size_t p = 0;
    for (int s = -1; s < (int)sections.size(); s++) {
      size_t before = cols.size();
      for (; p < ts.size() && ts[p].section == s; p++) cols.push_back({(int)p, s});
      if (s >= 0 && cols.size() == before) cols.push_back({-1, s});
    }
  }
  float colW = 96 * k, taskH = 0;
  for (auto& c : cols) {
    if (c.task < 0) continue;
    c.label = M.Make(ts[c.task].name, wrap);
    colW = std::max(colW, LW(M, c.label) + 2 * padX);
    taskH = std::max(taskH, LH(M, c.label) + 2 * padY);
  }
  std::vector<int> secLabel(sections.size(), -1);
  float secH = 0;
  for (size_t s = 0; s < sections.size(); s++) {
    secLabel[s] = M.Make(sections[s], 1e4f, 1.f, true);
    secH = std::max(secH, LH(M, secLabel[s]) + 2 * padY);
  }
  for (size_t s = 0; s < sections.size(); s++) {
    int n = 0;
    for (auto& c : cols) n += c.section == (int)s;
    float need = LW(M, secLabel[s]) + 2 * padX;
    if (n > 0 && need > n * colW + (n - 1) * colGap) colW = std::max(colW, (need - (n - 1) * colGap) / n);
  }
  // the actors' legend (left), the title
  std::vector<int> actLabel;
  float legW = 0, legRowH = 0;
  const float dotR = 6 * k;
  for (auto& a : actors) {
    actLabel.push_back(MakeLeft(M, a, 160 * k));
    legW = std::max(legW, 2 * dotR + 8 * k + LW(M, actLabel.back()));
    legRowH = std::max(legRowH, std::max(LH(M, actLabel.back()), 2 * dotR));
  }
  Label tl;
  int ti = title.empty() ? -1 : M.Make(CleanLabel(title), 1e4f, 1.15f, true, &tl);
  const float margin = 12 * k, faceR = 14 * k, step = 30 * k;
  float titleH = ti >= 0 ? tl.h + 16 * k : 0;
  float secTop = margin + titleH, taskTop = secTop + (sections.empty() ? 0 : secH + 10 * k);
  float dotsY = taskTop + taskH + 10 * k;
  float zoneTop = dotsY + 10 * k + faceR, zoneBottom = zoneTop + 4 * step;  // score 5 .. score 1
  float axisY = zoneBottom + faceR + 14 * k;
  float legGap = actors.empty() ? 0 : 28 * k;
  float x0 = margin + legW + legGap;
  float colsW = cols.size() * colW + (cols.size() - 1) * colGap;
  float legH = actors.size() * (legRowH + 8 * k);
  float W = std::max(x0 + colsW + 16 * k + margin, tl.w + 2 * margin);
  float H = std::max(axisY, taskTop + legH) + margin + 4 * k;
  if (W > kMaxW || H > kMaxH) throw Fail{L"图太大: 无法在合理的尺寸内绘制"};
  d.w = W;
  d.h = H;
  if (ti >= 0) AddText(d, ti, W / 2, margin + tl.h / 2);
  auto colX = [&](size_t i) { return x0 + i * (colW + colGap); };
  for (size_t a = 0; a < actors.size(); a++) {
    float cy = taskTop + a * (legRowH + 8 * k) + legRowH / 2;
    D2D1_RECT_F r = Box(margin, cy - dotR, 2 * dotR, 2 * dotR);
    AddShape(d, S_Circle, r, (uint8_t)(Series0 + a % 12), Bg, 1.2f * k);
    AddTextLeft(d, actLabel[a], margin + 2 * dotR + 8 * k, cy);
    Node(d, L"actor " + actors[a], r, 2, (int)a);
  }
  AddEdgeLine(d, {{x0 - 6 * k, axisY}, {x0 + colsW + 16 * k, axisY}}, H_Arrow, H_None, k, 2 * k, 0, EdgeLine, 0);
  for (size_t s = 0; s < sections.size(); s++) {
    size_t a = cols.size(), b = 0;
    for (size_t i = 0; i < cols.size(); i++)
      if (cols[i].section == (int)s) a = std::min(a, i), b = i;
    if (a == cols.size()) continue;
    D2D1_RECT_F r = Box(colX(a), secTop, colX(b) + colW - colX(a), secH);
    Item& it = AddShape(d, S_Round, r, (uint8_t)(Tint0 + s % 12), (uint8_t)(Series0 + s % 12), 1.6f * k);
    it.radius = 6 * k;
    AddText(d, secLabel[s], (r.left + r.right) / 2, (r.top + r.bottom) / 2);
    GCluster g;
    g.id = sections[s];
    g.r = {r.left, r.top, r.right, axisY};
    d.clusters.push_back(std::move(g));
  }
  // a face per score: 5 delighted .. 1 unhappy; colours from green to red
  static const uint8_t scoreRole[5] = {Series7, Series1, Series3, Series2, Series5};
  for (size_t i = 0; i < cols.size(); i++) {
    const Col& c = cols[i];
    if (c.task < 0) continue;
    const Task& t = ts[c.task];
    int ci = c.section >= 0 ? c.section : 0;
    float x = colX(i), cx = x + colW / 2;
    double sc = std::clamp(t.score, 1.0, 5.0);
    float fy = zoneTop + (float)(5 - sc) * step;
    AddLine(d, {{cx, dotsY}, {cx, zoneBottom + faceR}}, Grid, 1.2f * k, 1);
    D2D1_RECT_F tr = Box(x, taskTop, colW, taskH);
    Item& it = AddShape(d, S_Round, tr, (uint8_t)(Tint0 + ci % 12), (uint8_t)(Series0 + ci % 12), 1.2f * k);
    it.radius = 5 * k;
    AddText(d, c.label, cx, taskTop + taskH / 2);
    int me = (int)d.nodes.size();
    Node(d, t.name, tr, 0, (int)i);
    if (c.section >= 0) d.clusters[c.section].members.push_back(me);
    // the actors as dots under the task
    float dx = 2 * dotR - 2 * k, ax = cx - (t.actors.size() - 1) * dx / 2;
    for (size_t a = 0; a < t.actors.size(); a++) {
      AddShape(d, S_Circle, Box(ax + a * dx - dotR * 0.75f, dotsY - dotR * 0.75f, 1.5f * dotR, 1.5f * dotR),
               (uint8_t)(Series0 + t.actors[a] % 12), Bg, 1.2f * k);
    }
    // the face
    int cat = t.score > 4.5 ? 4 : t.score > 3.5 ? 3 : t.score > 2.5 ? 2 : t.score > 1.5 ? 1 : 0;
    uint8_t role = scoreRole[cat];
    D2D1_RECT_F fr = Box(cx - faceR, fy - faceR, 2 * faceR, 2 * faceR);
    AddShape(d, S_Circle, fr, (uint8_t)(Tint0 + (role - Series0)), role, 1.6f * k);
    float ex = 5 * k, eyY = fy - 4 * k, er = 1.9f * k;
    AddShape(d, S_Circle, Box(cx - ex - er, eyY - er, 2 * er, 2 * er), role, role, 0).noStroke = true;
    AddShape(d, S_Circle, Box(cx + ex - er, eyY - er, 2 * er, 2 * er), role, role, 0).noStroke = true;
    float my = fy + 5 * k, mw = 6.5f * k, curve = (float)(cat - 2) * 2.2f * k;  // smile up, frown down
    if (cat == 2) AddLine(d, {{cx - mw, my}, {cx + mw, my}}, role, 1.6f * k);
    else AddLine(d, Cubic({cx - mw, my - curve * 0.5f}, {cx - mw / 2, my + curve}, {cx + mw / 2, my + curve}, {cx + mw, my - curve * 0.5f}, 10), role, 1.6f * k);
    Node(d, Format(L"score %.10g: ", t.score) + t.name, fr, 1, (int)i);
  }
  d.layers = 2;
  d.stats = Format(L"tasks %d, sections %d, actors %d", (int)ts.size(), (int)sections.size(), (int)actors.size());
}
}  // namespace mermaid
