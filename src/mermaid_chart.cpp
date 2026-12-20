// Mermaid pie charts and gantt charts: parsers and their (non-graph) layouts.
#include <cmath>
#include <set>

#include "mermaid_impl.h"

namespace mermaid {
namespace {
constexpr int kMaxSlices = 300, kMaxTasks = 2000;
constexpr double kPi = 3.14159265358979323846;

int MakeLeft(Measurer& M, const wstring& t, float maxW, float scale = 1, bool bold = false) {
  int i = M.Make(t, maxW, scale, bold);
  if (i >= 0) M.d->labels[i].lay->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  return i;
}
float LW(Measurer& M, int i) { return i >= 0 ? M.d->labels[i].w : 0; }
float LH(Measurer& M, int i) { return i >= 0 ? M.d->labels[i].h : 0; }
wstring Unquote(wstring s) {
  s = TrimW(s);
  if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front()) s = s.substr(1, s.size() - 2);
  return s;
}
// A number ("12", "-3.5", "1e3"); false when s is not one
bool Number(const wstring& s0, double& v) {
  wstring s = TrimW(s0);
  if (s.empty() || s.size() > 40) return false;
  wchar_t* end = nullptr;
  v = wcstod(s.c_str(), &end);
  return end && *end == 0 && std::isfinite(v);
}
void Grow(D2D1_RECT_F& b, const D2D1_RECT_F& r) {
  b = {std::min(b.left, r.left), std::min(b.top, r.top), std::max(b.right, r.right), std::max(b.bottom, r.bottom)};
}
D2D1_RECT_F Around(float cx, float cy, float w, float h) { return {cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2}; }
}  // namespace

// ================================================================ pie
void BuildPie(const Source& src, Measurer& M, Diagram& d) {
  d.type = 5;
  wstring title = src.title;
  bool showData = false;
  {  // pie [showData] [title ...]
    wstring h = TrimW(src.header.substr(3));
    if (Kw(h, L"showData")) showData = true, h = TrimW(h.substr(8));
    if (Kw(h, L"title")) title = TrimW(h.substr(5));
    else if (!h.empty()) Throw(src.headerLine, Format(L"无法识别的内容 \"%s\"", h.substr(0, 24).c_str()));
  }
  struct Slice {
    wstring label;
    double v;
  };
  std::vector<Slice> sl;
  for (auto& l : src.lines) {
    wstring t = TrimW(l.text);
    if (Kw(t, L"title")) {
      title = TrimW(t.substr(5));
      continue;
    }
    if (t == L"showData") {
      showData = true;
      continue;
    }
    size_t c = t.rfind(':');
    if (c == wstring::npos) Throw(l.no, L"应为 \"名称\" : 数值");
    double v;
    if (!Number(t.substr(c + 1), v)) Throw(l.no, Format(L"无法识别的数值 \"%s\"", TrimW(t.substr(c + 1)).substr(0, 24).c_str()));
    if (v < 0) Throw(l.no, L"饼图的数值不能为负");
    if ((int)sl.size() >= kMaxSlices) throw Fail{Format(L"图太大: 扇区超过 %d 个", kMaxSlices)};
    sl.push_back({CleanLabel(Unquote(t.substr(0, c))), v});
  }
  if (sl.empty()) throw Fail{L"Mermaid 语法错误: 饼图没有数据"};
  double sum = 0;
  for (auto& s : sl) sum += s.v;
  if (!(sum > 0) || !std::isfinite(sum)) throw Fail{L"Mermaid 语法错误: 饼图的数值之和为 0"};
  if (sl.size() > 12) {  // twelve colours: the 11 largest keep theirs, the rest become one "other" slice
    std::vector<size_t> idx(sl.size());
    for (size_t i = 0; i < idx.size(); i++) idx[i] = i;
    std::stable_sort(idx.begin(), idx.end(), [&](size_t a, size_t b) { return sl[a].v > sl[b].v; });
    std::vector<char> keep(sl.size(), 0);
    for (size_t i = 0; i < 11; i++) keep[idx[i]] = 1;
    std::vector<Slice> kept;
    double rest = 0;
    for (size_t i = 0; i < sl.size(); i++)
      if (keep[i]) kept.push_back(sl[i]);
      else rest += sl[i].v;
    kept.push_back({Format(L"其他（%d 项）", (int)(sl.size() - 11)), rest});
    sl = std::move(kept);
  }

  const float k = M.fs / 14.f, R = 115 * k;
  // percentages outside the pie, at each slice's middle (skipped where they would collide)
  struct Placed {
    int label;
    D2D1_POINT_2F c;
  };
  std::vector<Placed> pct;
  std::vector<D2D1_RECT_F> taken;
  D2D1_RECT_F pieB{-R, -R, R, R};
  double acc = 0;
  for (auto& s : sl) {
    double frac = s.v / sum;
    double mid = (acc + frac / 2) * 2 * kPi - kPi / 2;
    acc += frac;
    if (frac < 0.005) continue;
    double p = frac * 100;
    wstring txt = p >= 9.95 ? Format(L"%.0f%%", p) : Format(L"%.1f%%", p);
    Label lb;
    int li = M.Make(txt, 200 * k, 0.92f, false, &lb);
    float dx = (float)std::cos(mid), dy = (float)std::sin(mid);
    float cx = dx * (R + 8 * k) + dx * lb.w / 2, cy = dy * (R + 8 * k) + dy * lb.h / 2;
    D2D1_RECT_F r = Around(cx, cy, lb.w, lb.h);
    bool clash = false;
    for (auto& o : taken) clash = clash || (r.left < o.right + 2 * k && o.left < r.right + 2 * k && r.top < o.bottom && o.top < r.bottom);
    if (clash) continue;
    taken.push_back(r);
    pct.push_back({li, {cx, cy}});
    Grow(pieB, r);
  }
  // legend: swatch, name (and the value with showData)
  struct Row {
    int label;
    float h;
  };
  std::vector<Row> rows;
  float legW = 0, legH = 0;
  const float sq = 12 * k, rowGap = 7 * k;
  for (auto& s : sl) {
    wstring t = s.label.empty() ? L" " : s.label;
    if (showData) t += Format(L"  [%s]", Format(L"%.10g", s.v).c_str());
    int li = MakeLeft(M, t, 320 * k);
    float h = std::max(LH(M, li), sq);
    rows.push_back({li, h});
    legW = std::max(legW, sq + 8 * k + LW(M, li));
    legH += h + (rows.size() > 1 ? rowGap : 0);
  }
  Label tl;
  int ti = title.empty() ? -1 : M.Make(CleanLabel(title), 1e4f, 1.15f, true, &tl);
  const float margin = 10 * k, gap = 32 * k;
  float titleH = ti >= 0 ? tl.h + 14 * k : 0;
  float bodyH = std::max(pieB.bottom - pieB.top, legH);
  float bodyW = (pieB.right - pieB.left) + gap + legW;
  float W = std::max(bodyW, tl.w) + 2 * margin, H = titleH + bodyH + 2 * margin;
  if (W > kMaxW || H > kMaxH) throw Fail{L"图太大: 无法在合理的尺寸内绘制"};
  d.w = W;
  d.h = H;
  float ox = margin + (W - 2 * margin - bodyW) / 2 - pieB.left;
  float oy = margin + titleH + (bodyH - (pieB.bottom - pieB.top)) / 2 - pieB.top;
  if (ti >= 0) AddText(d, ti, W / 2, margin + tl.h / 2);
  // slices (one colour per slice in order; past the palette the colours repeat, separated by the gaps)
  acc = 0;
  int nonzero = 0;
  for (auto& s : sl) nonzero += s.v > 0;
  for (size_t i = 0; i < sl.size(); i++) {
    double frac = sl[i].v / sum;
    double a0 = acc * 2 * kPi - kPi / 2, a1 = (acc + frac) * 2 * kPi - kPi / 2;
    acc += frac;
    if (frac <= 0) continue;
    uint8_t role = (uint8_t)(Series0 + i % 12);
    GNode gn;
    gn.id = sl[i].label;
    gn.r = {ox - R, oy - R, ox + R, oy + R};
    gn.order = (int)i;
    if (nonzero == 1) {
      Item& it = AddShape(d, S_Ellipse, gn.r, role, role, 0);
      it.noStroke = true;
      continue;
    }
    Item it;
    it.kind = Item::Polygon;
    it.strokeRole = role;
    it.pts.push_back({ox, oy});
    int steps = std::max(2, (int)std::ceil((a1 - a0) / (kPi / 90)));
    for (int j = 0; j <= steps; j++) {
      double a = a0 + (a1 - a0) * j / steps;
      it.pts.push_back({ox + R * (float)std::cos(a), oy + R * (float)std::sin(a)});
    }
    d.items.push_back(std::move(it));
  }
  if (nonzero > 1) {  // gaps between the slices, in the background colour
    acc = 0;
    for (auto& s : sl) {
      double a = acc * 2 * kPi - kPi / 2;
      acc += s.v / sum;
      if (s.v <= 0) continue;
      AddLine(d, {{ox, oy}, {ox + (R + 1) * (float)std::cos(a), oy + (R + 1) * (float)std::sin(a)}}, Bg, 2 * k);
    }
  }
  for (auto& p : pct) {
    AddText(d, p.label, ox + p.c.x, oy + p.c.y);
    d.items.back().fillRole = EdgeText;
  }
  float lx = ox + pieB.right + gap, ly = margin + titleH + (bodyH - legH) / 2;
  for (size_t i = 0; i < rows.size(); i++) {
    float cy = ly + rows[i].h / 2;
    D2D1_RECT_F sw{lx, cy - sq / 2, lx + sq, cy + sq / 2};
    Item& it = AddShape(d, S_Round, sw, (uint8_t)(Series0 + i % 12), Bg, 0);
    it.radius = 2.5f * k;
    it.noStroke = true;
    AddTextLeft(d, rows[i].label, lx + sq + 8 * k, cy);
    GNode gn;
    gn.id = sl[i].label;
    gn.r = sw;
    gn.order = (int)i;
    d.nodes.push_back(std::move(gn));
    ly += rows[i].h + rowGap;
  }
  d.stats = Format(L"slices %d, sum %.6g", (int)sl.size(), sum);
}

// ================================================================ gantt
namespace {
// days since 1970-01-01 (proleptic Gregorian; H. Hinnant's algorithms)
int64_t DaysFromCivil(int64_t y, int m, int dd) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const int64_t yoe = y - era * 400;
  const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + dd - 1;
  const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}
void CivilFromDays(int64_t z, int64_t& y, int& m, int& dd) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const int64_t doe = z - era * 146097;
  const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  y = yoe + era * 400;
  const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const int64_t mp = (5 * doy + 2) / 153;
  dd = (int)(doy - (153 * mp + 2) / 5 + 1);
  m = (int)(mp < 10 ? mp + 3 : mp - 9);
  y += m <= 2;
}
int Weekday(int64_t z) { return (int)(z >= -4 ? (z + 4) % 7 : (z + 5) % 7 + 6); }  // 0 Sunday
int DaysInMonth(int64_t y, int m) {
  static const int dm[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
  return m == 2 && leap ? 29 : dm[(m - 1) % 12];
}
const wchar_t* kMonths[] = {L"jan", L"feb", L"mar", L"apr", L"may", L"jun", L"jul", L"aug", L"sep", L"oct", L"nov", L"dec"};
const wchar_t* kMonthNames[] = {L"January", L"February", L"March", L"April", L"May", L"June", L"July",
                                L"August", L"September", L"October", L"November", L"December"};
const wchar_t* kDayNames[] = {L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday", L"Saturday"};

// s in a moment.js-style format (YYYY YY MM M MMM DD D HH H hh h mm m ss s SSS A a X x; other characters literal):
// days since 1970 (fractional: the time of day)
bool ParseDate(const wstring& s0, const wstring& fmt, double& out) {
  wstring s = TrimW(s0);
  if (s.empty() || s.size() > 64) return false;
  if (fmt == L"X" || fmt == L"x") {
    double v;
    if (!Number(s, v) || std::abs(v) > 1e15) return false;
    out = v / (fmt == L"X" ? 86400.0 : 86400000.0);
    return true;
  }
  int64_t Y = 1970;
  int Mo = 1, D = 1, h = 0, mi = 0, sec = 0;
  int pm = -1;
  size_t i = 0, j = 0;
  auto num = [&](int maxDigits, int& v) {
    int n = 0;
    v = 0;
    while (i < s.size() && n < maxDigits && s[i] >= '0' && s[i] <= '9') v = v * 10 + (s[i++] - '0'), n++;
    return n > 0;
  };
  auto tok = [&](const wchar_t* t) { return fmt.compare(j, wcslen(t), t) == 0 ? (j += wcslen(t), true) : false; };
  while (j < fmt.size()) {
    int v;
    if (tok(L"YYYY")) {
      if (!num(4, v)) return false;
      Y = v;
    } else if (tok(L"YY")) {
      if (!num(2, v)) return false;
      Y = v + (v > 68 ? 1900 : 2000);
    } else if (tok(L"MMMM") || tok(L"MMM")) {
      int found = -1;
      for (int q = 0; q < 12 && found < 0; q++)
        if (i + 3 <= s.size() && LowerW(s.substr(i, 3)) == kMonths[q]) found = q;
      if (found < 0) return false;
      i += 3;
      while (i < s.size() && ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z'))) i++;
      Mo = found + 1;
    } else if (tok(L"MM") || tok(L"M")) {
      if (!num(2, Mo)) return false;
    } else if (tok(L"DD") || tok(L"Do") || tok(L"D")) {
      if (!num(2, D)) return false;
      while (i < s.size() && ((s[i] >= 'a' && s[i] <= 'z'))) i++;  // 1st, 2nd
    } else if (tok(L"HH") || tok(L"H") || tok(L"hh") || tok(L"h")) {
      if (!num(2, h)) return false;
    } else if (tok(L"mm") || tok(L"m")) {
      if (!num(2, mi)) return false;
    } else if (tok(L"ss") || tok(L"s")) {
      if (!num(2, sec)) return false;
    } else if (tok(L"SSS") || tok(L"SS") || tok(L"S")) {
      int ms;
      if (!num(3, ms)) return false;
    } else if (tok(L"A") || tok(L"a")) {
      if (i + 2 > s.size()) return false;
      wstring ap = LowerW(s.substr(i, 2));
      if (ap != L"am" && ap != L"pm") return false;
      pm = ap == L"pm";
      i += 2;
    } else {
      wchar_t c = fmt[j++];
      if (i < s.size() && (s[i] == c || (!AsciiAlnum(c) && !AsciiAlnum(s[i])))) i++;
      else if (!Sp(c)) return false;
    }
  }
  if (i != s.size()) return false;
  if (pm >= 0) h = h % 12 + (pm ? 12 : 0);
  if (Mo < 1 || Mo > 12 || D < 1 || D > DaysInMonth(Y, Mo) || h > 24 || mi > 59 || sec > 60) return false;
  out = (double)DaysFromCivil(Y, Mo, D) + (h * 3600 + mi * 60 + sec) / 86400.0;
  return true;
}
// strftime-style axis labels (%Y %y %m %d %e %b %B %a %A %H %I %M %S %p %j %%)
wstring FormatDate(double t, const wstring& fmt) {
  int64_t z = (int64_t)std::floor(t), y;
  int m, dd;
  CivilFromDays(z, y, m, dd);
  int secs = (int)std::lround((t - z) * 86400);
  int h = secs / 3600 % 24, mi = secs / 60 % 60, s = secs % 60;
  wstring o;
  for (size_t i = 0; i < fmt.size(); i++) {
    if (fmt[i] != '%' || i + 1 >= fmt.size()) {
      o += fmt[i];
      continue;
    }
    wchar_t c = fmt[++i];
    switch (c) {
      case 'Y': o += Format(L"%lld", (long long)y); break;
      case 'y': o += Format(L"%02d", (int)(((y % 100) + 100) % 100)); break;
      case 'm': o += Format(L"%02d", m); break;
      case 'd': o += Format(L"%02d", dd); break;
      case 'e': o += Format(L"%d", dd); break;
      case 'b': o += wstring(kMonthNames[m - 1]).substr(0, 3); break;
      case 'B': o += kMonthNames[m - 1]; break;
      case 'a': o += wstring(kDayNames[Weekday(z)]).substr(0, 3); break;
      case 'A': o += kDayNames[Weekday(z)]; break;
      case 'H': o += Format(L"%02d", h); break;
      case 'I': o += Format(L"%02d", h % 12 ? h % 12 : 12); break;
      case 'M': o += Format(L"%02d", mi); break;
      case 'S': o += Format(L"%02d", s); break;
      case 'p': o += h < 12 ? L"AM" : L"PM"; break;
      case 'j': o += Format(L"%03d", (int)(z - DaysFromCivil(y, 1, 1) + 1)); break;
      case '%': o += L'%'; break;
      default: o += L'%', o += c;
    }
  }
  return o;
}
double TodayDays() {
  SYSTEMTIME st;
  GetLocalTime(&st);
  return (double)DaysFromCivil(st.wYear, st.wMonth, st.wDay);
}

struct GTask {
  wstring name, id;
  int section = -1, line = 0;
  bool done = false, active = false, crit = false, milestone = false;
  wstring startSpec, endSpec;
  double start = NAN, end = NAN;
};

struct Gantt {
  wstring title, dateFormat = L"YYYY-MM-DD", axisFormat;
  std::vector<wstring> sections;
  std::vector<GTask> tasks;
  bool weekends = false, inclusive = false, todayMarker = true;
  std::set<int64_t> excluded;
  std::vector<wstring> excludeSpecs;
  int excludeLine = 0;
  double today = 0;

  bool Excluded(int64_t z) const { return (weekends && (Weekday(z) == 0 || Weekday(z) == 6)) || excluded.count(z); }
  bool Date(const wstring& s, double& v) const {
    if (ParseDate(s, dateFormat, v)) return true;
    for (const wchar_t* f : {L"YYYY-MM-DD HH:mm:ss", L"YYYY-MM-DD HH:mm", L"YYYY-MM-DD"})
      if (ParseDate(s, f, v)) return true;
    return false;
  }
  // "3d", "1.5h", "2w", "1M", "1y", "30m", "45s", "200ms": the end, from start
  bool Duration(const wstring& s0, double start, double& end) const {
    wstring s = TrimW(s0);
    size_t u = 0;
    while (u < s.size() && ((s[u] >= '0' && s[u] <= '9') || s[u] == '.')) u++;
    double n;
    if (!u || !Number(s.substr(0, u), n)) return false;
    wstring unit = TrimW(s.substr(u));
    if (n > 1e5) return false;
    if (unit == L"ms") end = start + n / 86400000.0;
    else if (unit == L"s") end = start + n / 86400.0;
    else if (unit == L"m") end = start + n / 1440.0;
    else if (unit == L"h") end = start + n / 24.0;
    else if (unit == L"d" || unit == L"w") {
      double days = unit == L"w" ? n * 7 : n;
      if ((weekends || !excluded.empty()) && days <= 20000) {  // excluded days do not count
        double t = start;
        double left = days;
        int guard = 0;
        while (left > 1e-9 && guard++ < 60000) {
          int64_t z = (int64_t)std::floor(t + 1e-9);
          double stepEnd = (double)(z + 1);
          if (Excluded(z)) {
            t = stepEnd;
            continue;
          }
          double take = std::min(left, stepEnd - t);
          t += take;
          left -= take;
        }
        end = t;
      } else end = start + days;
    } else if (unit == L"M" || unit == L"y") {
      int64_t z = (int64_t)std::floor(start), y;
      int m, dd;
      CivilFromDays(z, y, m, dd);
      int64_t months = (int64_t)std::llround(n * (unit == L"y" ? 12 : 1));
      int64_t mm = (y * 12 + (m - 1)) + months;
      y = mm / 12;
      m = (int)(mm % 12) + 1;
      dd = std::min(dd, DaysInMonth(y, m));
      end = (double)DaysFromCivil(y, m, dd) + (start - z);
    } else return false;
    return true;
  }
};

bool IsTag(const wstring& t) { return t == L"done" || t == L"active" || t == L"crit" || t == L"milestone"; }
std::vector<wstring> Words(const wstring& s) {
  std::vector<wstring> w;
  size_t p = 0;
  while (p < s.size()) {
    while (p < s.size() && Sp(s[p])) p++;
    size_t a = p;
    while (p < s.size() && !Sp(s[p])) p++;
    if (p > a) w.push_back(s.substr(a, p - a));
  }
  return w;
}

void ParseGantt(Gantt& g, const std::vector<SrcLine>& lines) {
  for (auto& l : lines) {
    wstring t = TrimW(l.text);
    if (Kw(t, L"title")) g.title = TrimW(t.substr(5));
    else if (Kw(t, L"dateFormat")) g.dateFormat = TrimW(t.substr(10));
    else if (Kw(t, L"axisFormat")) g.axisFormat = TrimW(t.substr(10));
    else if (Kw(t, L"excludes")) {
      for (auto& part : Split(t.substr(8), L',')) {
        wstring p = LowerW(TrimW(part));
        if (p.empty()) continue;
        if (p == L"weekends") g.weekends = true;
        else g.excludeSpecs.push_back(TrimW(part));
      }
      g.excludeLine = l.no;
    } else if (Kw(t, L"inclusiveEndDates")) g.inclusive = true;
    else if (Kw(t, L"todayMarker")) g.todayMarker = LowerW(TrimW(t.substr(11))) != L"off";
    else if (Kw(t, L"includes") || Kw(t, L"tickInterval") || Kw(t, L"weekday") || Kw(t, L"weekend") ||
             Kw(t, L"topAxis") || Kw(t, L"displayMode", L":") || Kw(t, L"click") || Kw(t, L"axisformat"))
      continue;
    else if (Kw(t, L"section")) {
      if (g.sections.size() >= 500) throw Fail{L"图太大: 分组过多"};
      g.sections.push_back(TrimW(t.substr(7)));
    } else {
      size_t c = t.find(':');
      if (c == wstring::npos) Throw(l.no, Format(L"无法识别的语句 \"%s\"", t.substr(0, 24).c_str()));
      if ((int)g.tasks.size() >= kMaxTasks) throw Fail{Format(L"图太大: 任务超过 %d 个", kMaxTasks)};
      GTask k;
      k.line = l.no;
      k.name = TrimW(t.substr(0, c));
      k.section = (int)g.sections.size() - 1;
      std::vector<wstring> items;
      for (auto& it : Split(t.substr(c + 1), L',')) {
        wstring x = TrimW(it);
        if (!x.empty()) items.push_back(x);
      }
      size_t i = 0;
      for (; i < items.size() && IsTag(items[i]); i++) {
        if (items[i] == L"done") k.done = true;
        else if (items[i] == L"active") k.active = true;
        else if (items[i] == L"crit") k.crit = true;
        else k.milestone = true;
      }
      items.erase(items.begin(), items.begin() + i);
      double tmp;
      switch (items.size()) {
        case 0: Throw(l.no, L"任务缺少时间（如 2024-01-01, 3d）");
        case 1: k.endSpec = items[0]; break;
        case 2:
          if (g.Date(items[0], tmp) || Kw(items[0], L"after")) k.startSpec = items[0];
          else k.id = items[0];
          k.endSpec = items[1];
          break;
        case 3:
          k.id = items[0];
          k.startSpec = items[1];
          k.endSpec = items[2];
          break;
        default: Throw(l.no, L"任务的参数过多");
      }
      g.tasks.push_back(std::move(k));
    }
  }
  if (g.tasks.empty()) throw Fail{L"Mermaid 语法错误: 甘特图没有任务"};
  for (auto& s : g.excludeSpecs) {
    wstring low = LowerW(s);
    bool day = false;
    for (int w = 0; w < 7; w++)
      if (low == LowerW(kDayNames[w])) day = true;
    if (day) continue;  // ("excludes sunday": the weekday names are not supported; ignored)
    double v;
    if (!g.Date(s, v)) Throw(g.excludeLine, Format(L"无法识别的日期 \"%s\"", s.substr(0, 24).c_str()));
    g.excluded.insert((int64_t)std::floor(v));
  }
  // resolve start / end (tasks may refer to later ones: repeat until nothing changes)
  std::unordered_map<wstring, int> byId;
  for (int i = 0; i < (int)g.tasks.size(); i++)
    if (!g.tasks[i].id.empty()) byId[g.tasks[i].id] = i;
  auto refs = [&](const wstring& list, bool ends, double& v, int line) {  // "after a b" / "until a"
    bool any = false;
    for (auto& id : Words(list)) {
      auto it = byId.find(id);
      if (it == byId.end()) Throw(line, Format(L"找不到任务 \"%s\"", id.substr(0, 40).c_str()));
      const GTask& o = g.tasks[it->second];
      double x = ends ? o.end : o.start;
      if (std::isnan(x)) return false;
      v = any ? (ends ? std::max(v, x) : std::min(v, x)) : x;
      any = true;
    }
    if (!any) Throw(line, L"after / until 后缺少任务 id");
    return true;
  };
  for (int pass = 0, left = (int)g.tasks.size(); left > 0; pass++) {
    int before = left;
    left = 0;
    for (size_t i = 0; i < g.tasks.size(); i++) {
      GTask& k = g.tasks[i];
      if (!std::isnan(k.end)) continue;
      if (std::isnan(k.start)) {
        if (k.startSpec.empty()) {
          if (i == 0) k.start = g.today;
          else k.start = g.tasks[i - 1].end;
        } else if (Kw(k.startSpec, L"after")) {
          double v;
          if (refs(k.startSpec.substr(5), true, v, k.line)) k.start = v;
        } else if (!g.Date(k.startSpec, k.start)) Throw(k.line, Format(L"无法识别的开始时间 \"%s\"", k.startSpec.substr(0, 30).c_str()));
      }
      if (std::isnan(k.start)) {
        left++;
        continue;
      }
      double e;
      if (Kw(k.endSpec, L"until")) {
        if (refs(k.endSpec.substr(5), false, e, k.line)) k.end = std::max(e, k.start);
      } else if (g.Date(k.endSpec, e)) k.end = std::max(k.start, e + (g.inclusive ? 1 : 0));
      else if (g.Duration(k.endSpec, k.start, e)) k.end = e;
      else Throw(k.line, Format(L"无法识别的时间 \"%s\"", k.endSpec.substr(0, 30).c_str()));
      if (std::isnan(k.end)) left++;
    }
    if (left == before) {
      for (auto& k : g.tasks)
        if (std::isnan(k.end)) Throw(k.line, L"任务之间的 after / until 引用成环");
    }
  }
  for (auto& k : g.tasks)
    if (!std::isfinite(k.start) || !std::isfinite(k.end) || std::abs(k.start) > 3e6 || std::abs(k.end) > 3e6)
      Throw(k.line, L"任务的日期超出范围");
}
}  // namespace

void BuildGantt(const Source& src, Measurer& M, Diagram& d) {
  d.type = 6;
  Gantt g;
  g.today = TodayDays();
  g.title = src.title;
  {
    wstring h = TrimW(src.header.substr(5));
    if (!h.empty()) Throw(src.headerLine, L"gantt 后不能有内容");
  }
  ParseGantt(g, src.lines);
  double t0 = 1e300, t1 = -1e300;
  for (auto& k : g.tasks) t0 = std::min(t0, k.start), t1 = std::max(t1, k.end);
  if (t1 - t0 < 1.0 / 24) t0 -= 0.5, t1 += 0.5;  // (only milestones / zero-length tasks)
  const double span = t1 - t0;
  if (span > 365.0 * 200) throw Fail{L"图太大: 时间跨度超过 200 年"};

  const float k = M.fs / 14.f, margin = 10 * k;
  const float barH = std::ceil(M.fs * 1.2f + 8 * k), rowH = barH + 9 * k;
  // the time axis: about 26 DIPs a day, within 480 .. 760 (a preview column's width with the section names)
  const float Wt = (float)std::clamp(span * 26.0 * k, 480.0 * k, 760.0 * k);
  // left column: section names
  std::vector<int> secL;
  float colW = 0;
  for (auto& s : g.sections) {
    int l = M.Make(CleanLabel(s), 180 * k, 1, true);
    secL.push_back(l);
    colW = std::max(colW, LW(M, l));
  }
  colW = colW > 0 ? colW + 2 * 12 * k : 0;
  Label tl;
  int ti = g.title.empty() ? -1 : M.Make(CleanLabel(g.title), 1e4f, 1.15f, true, &tl);
  const float top = margin + (ti >= 0 ? tl.h + 14 * k : 0);
  const float x0 = margin + colW + 10 * k;
  auto X = [&](double t) { return x0 + (float)((t - t0) / span) * Wt; };

  // ---- ticks: the finest interval whose labels fit
  wstring fmt = g.axisFormat;
  struct Iv {
    double days;
    int months;
    const wchar_t* fmt;
  };
  static const Iv ivs[] = {{1.0 / 96, 0, L"%H:%M"}, {1.0 / 48, 0, L"%H:%M"}, {1.0 / 24, 0, L"%H:%M"},
                           {3.0 / 24, 0, L"%H:%M"}, {6.0 / 24, 0, L"%m-%d %H:%M"}, {0.5, 0, L"%m-%d %H:%M"},
                           {1, 0, L"%m-%d"},         {2, 0, L"%m-%d"},           {7, 0, L"%m-%d"},
                           {14, 0, L"%m-%d"},        {0, 1, L"%Y-%m"},           {0, 3, L"%Y-%m"},
                           {0, 6, L"%Y-%m"},         {0, 12, L"%Y"},             {0, 60, L"%Y"},
                           {0, 120, L"%Y"},          {0, 600, L"%Y"}};
  std::vector<double> ticks;
  std::vector<int> tickL;
  float tickH = 0;
  for (const Iv& iv : ivs) {
    double approx = iv.days > 0 ? iv.days : iv.months * 30.44;
    if (span / approx > 60) continue;  // (too many: try a coarser one)
    ticks.clear();
    if (iv.days > 0) {
      double step = iv.days;
      double first = std::ceil(t0 / step - 1e-9) * step;
      if (iv.days == 7 || iv.days == 14) {  // weeks start on Monday
        first = std::floor(t0);
        while (Weekday((int64_t)first) != 1) first++;
      }
      for (double t = first; t <= t1 + 1e-9 && ticks.size() < 200; t += step) ticks.push_back(t);
    } else {
      int64_t y;
      int m, dd;
      CivilFromDays((int64_t)std::floor(t0), y, m, dd);
      int64_t mm = y * 12 + (m - 1);
      if (dd > 1 || t0 > std::floor(t0)) mm++;
      mm = (mm + iv.months - 1) / iv.months * iv.months;
      for (int guard = 0; guard < 200; guard++, mm += iv.months) {
        double t = (double)DaysFromCivil(mm / 12, (int)(mm % 12) + 1, 1);
        if (t > t1 + 1e-9) break;
        ticks.push_back(t);
      }
    }
    if (ticks.empty() && iv.months < 600) continue;
    tickL.clear();
    float widest = 0;
    const wstring& f = fmt.empty() ? wstring(iv.fmt) : fmt;
    for (double t : ticks) {
      int l = M.Make(FormatDate(t, f), 300 * k, 0.86f);
      tickL.push_back(l);
      widest = std::max(widest, LW(M, l));
      tickH = std::max(tickH, LH(M, l));
    }
    float spacing = (float)(approx / span) * Wt;
    if (spacing >= widest + 14 * k || &iv == &ivs[std::size(ivs) - 1]) break;
  }
  // (labels made for the rejected intervals stay unused in d.labels: harmless)

  // ---- rows
  struct RowOut {
    D2D1_RECT_F bar;
    int label;
    int where;  // 0 inside, 1 right, 2 left
  };
  std::vector<RowOut> rows(g.tasks.size());
  float right = x0 + Wt;
  float y = top;
  std::vector<std::pair<float, float>> secSpan(g.sections.size(), {0.f, 0.f});
  std::vector<char> secSeen(g.sections.size(), 0);
  for (size_t i = 0; i < g.tasks.size(); i++) {
    GTask& t = g.tasks[i];
    float xa = X(t.start), xb = X(t.end);
    float cy = y + rowH / 2;
    RowOut& r = rows[i];
    if (t.milestone) {
      float m = (xa + xb) / 2, hs = barH / 2;
      r.bar = {m - hs, cy - hs, m + hs, cy + hs};
    } else r.bar = {xa, cy - barH / 2, std::max(xb, xa + 2 * k), cy + barH / 2};
    r.label = M.Make(CleanLabel(t.name), 1e4f);
    float tw = LW(M, r.label);
    if (!t.milestone && tw + 12 * k <= r.bar.right - r.bar.left) r.where = 0;
    else if (r.bar.right + 6 * k + tw <= x0 + Wt || r.bar.left - 6 * k - tw < x0) r.where = 1;
    else r.where = 2;
    if (r.where == 1) right = std::max(right, r.bar.right + 6 * k + tw);
    if (t.section >= 0) {
      if (!secSeen[t.section]) secSpan[t.section].first = y, secSeen[t.section] = 1;
      secSpan[t.section].second = y + rowH;
    }
    y += rowH;
    bool last = i + 1 == g.tasks.size() || g.tasks[i + 1].section != t.section;
    if (last && t.section >= 0) {  // (a section's name, wrapped, may need more room than its rows)
      float need = LH(M, secL[t.section]) + 8 * k;
      auto& sp = secSpan[t.section];
      if (sp.second - sp.first < need) y += need - (sp.second - sp.first), sp.second = sp.first + need;
    }
  }
  const float chartBottom = y;
  const float W = right + margin;
  const float H = chartBottom + 6 * k + tickH + margin;
  if (W > kMaxW || H > kMaxH) throw Fail{L"图太大: 无法在合理的尺寸内绘制"};
  d.w = std::max(W, (ti >= 0 ? tl.w : 0) + 2 * margin);
  d.h = H;
  if (ti >= 0) AddText(d, ti, d.w / 2, margin + tl.h / 2);
  // section bands (alternating), weekend shading, grid, today
  for (size_t s = 0; s < g.sections.size(); s++) {
    if (!secSeen[s]) continue;
    if (s % 2 == 0) {
      Item& b = AddShape(d, S_Rect, {margin, secSpan[s].first, right, secSpan[s].second}, SectionFill0, SectionFill0, 0);
      b.noStroke = true;
    }
  }
  if (g.weekends && span <= 180)
    for (int64_t z = (int64_t)std::floor(t0); z < t1; z++)
      if (Weekday(z) == 0 || Weekday(z) == 6) {
        float a = std::max(X((double)z), x0), b = std::min(X((double)z + 1), x0 + Wt);
        if (b > a) {
          Item& w = AddShape(d, S_Rect, {a, top, b, chartBottom}, Grid, Grid, 0);
          w.noStroke = true;
          w.fill = 0x1C808080;  // (a light grey veil, on either theme)
        }
      }
  float lastRight = -1e30f;
  for (size_t i = 0; i < ticks.size(); i++) {
    float x = X(ticks[i]);
    AddLine(d, {{x, top}, {x, chartBottom + 3 * k}}, Grid, 1 * k);
    float lw = LW(M, tickL[i]);
    float cx = std::clamp(x, x0 + lw / 2 - 6 * k, std::max(x0 + lw / 2, d.w - margin - lw / 2));
    if (tickL[i] < 0 || cx - lw / 2 < lastRight + 4 * k) continue;  // (a label that would touch the previous one)
    lastRight = cx + lw / 2;
    AddText(d, tickL[i], cx, chartBottom + 6 * k + LH(M, tickL[i]) / 2);
    d.items.back().fillRole = EdgeText;
  }
  AddLine(d, {{x0, chartBottom}, {x0 + Wt, chartBottom}}, Lifeline, 1 * k);
  // bars
  for (size_t i = 0; i < g.tasks.size(); i++) {
    GTask& t = g.tasks[i];
    RowOut& r = rows[i];
    uint8_t fill = t.done ? DoneFill : t.active ? ActiveFill : t.crit ? CritFill : TaskFill;
    uint8_t stroke = t.crit ? CritStroke : t.done ? DoneStroke : t.active ? ActiveStroke : TaskStroke;
    Item& b = AddShape(d, t.milestone ? S_Diamond : S_Round, r.bar, fill, stroke, (t.crit ? 1.6f : 1.f) * k);
    b.radius = 3 * k;
    float cy = (r.bar.top + r.bar.bottom) / 2, tw = LW(M, r.label);
    if (r.where == 0) {
      AddText(d, r.label, (r.bar.left + r.bar.right) / 2, cy);
      d.items.back().fillRole = TaskText;
    } else if (r.where == 1) AddTextLeft(d, r.label, r.bar.right + 6 * k, cy);
    else AddTextLeft(d, r.label, r.bar.left - 6 * k - tw, cy);
    GNode gn;
    gn.id = t.id.empty() ? t.name : t.id;
    gn.r = r.bar;
    gn.order = (int)i;
    gn.layer = t.section;
    gn.shape = t.milestone ? S_Diamond : S_Round;
    d.nodes.push_back(std::move(gn));
  }
  if (g.todayMarker && g.today >= t0 && g.today <= t1) {
    float x = X(g.today);
    AddLine(d, {{x, top - 2 * k}, {x, chartBottom}}, Today, 1.6f * k);
  }
  for (size_t s = 0; s < g.sections.size(); s++)
    if (secSeen[s] && secL[s] >= 0) {
      AddTextLeft(d, secL[s], margin + 12 * k, (secSpan[s].first + secSpan[s].second) / 2);
      d.items.back().fillRole = ClusterText;
      GCluster gc;
      gc.id = g.sections[s];
      gc.r = {margin, secSpan[s].first, right, secSpan[s].second};
      d.clusters.push_back(std::move(gc));
    }
  d.stats = Format(L"tasks %d, sections %d, days %.2f, ticks %d", (int)g.tasks.size(), (int)g.sections.size(), span,
                   (int)ticks.size());
}
}  // namespace mermaid
