// Find in the terminal: the scrollback and the screen, as the text the program printed (a line the terminal wrapped is
// one line). The rows are copied on the UI thread (5000 of them take a few milliseconds) and searched on a worker.
// While output keeps coming only what can still change is searched again: rows in the scrollback do not.
#include <regex>

#include "findbar.h"
#include "terminal_impl.h"
#include "workbench.h"

TermFind::~TermFind() { *latest = ~0ull; }  // (a search still running stops)

namespace {
constexpr size_t kMaxHits = 20000;
constexpr size_t kRegexLine = 100000;  // a pattern looks at that much of a line at a time

struct Row {
  wstring text;
  std::vector<uint16_t> cols;  // the cell of each character and the end; empty: one cell each
  bool wraps = false;          // goes on in the next row
  bool gap = false;            // its last cell is empty (a wide character did not fit)
  bool wide = false;           // begins with a wide character
};

// Kinds of characters for whole words, as the editor's find: space, word, punctuation
int Cls(wchar_t c) {
  if (c == L' ' || c == L'\t') return 0;
  if (c == L'_' || (c < 128 && iswalnum(c)) || (c >= 128 && IsCharAlphaNumericW(c))) return 1;
  return c >= 0x2E80 ? 1 : 2;
}

Row ReadRow(const TermSession* s, int64_t a) {
  Row r;
  const std::vector<TCell>* line = a < (int64_t)s->sb.size() ? &s->sb[(size_t)a] : nullptr;
  const int n = line ? (int)line->size() : s->cols;
  r.wraps = s->Wraps(a);
  r.text.reserve(n);
  auto simple = [&](int c) {  // (the first cell that is not one character wide: from here the cells are noted)
    if (!r.cols.empty()) return;
    r.cols.reserve(n + 1);
    for (int i = 0; i < c; i++) r.cols.push_back((uint16_t)i);
  };
  int c = 0;
  for (; c < n; c++) {
    const TCell t = line ? (*line)[c] : s->CellAbs(a, c);
    uint32_t ch = t.ch && t.ch != 0xFFFFFFFFu ? t.ch : ' ';
    if (c == 0) r.wide = t.width > 1;
    if (t.width > 1 || ch > 0xFFFF) simple(c);
    if (ch > 0xFFFF) {
      r.text += (wchar_t)(0xD800 + ((ch - 0x10000) >> 10));
      r.text += (wchar_t)(0xDC00 + ((ch - 0x10000) & 0x3FF));
      r.cols.push_back((uint16_t)c);
      r.cols.push_back((uint16_t)c);
    } else {
      r.text += (wchar_t)ch;
      if (!r.cols.empty() || t.width > 1) r.cols.push_back((uint16_t)c);
    }
    r.gap = t.ch == 0;
    if (t.width > 1) c += t.width - 1;
  }
  if (!r.cols.empty()) r.cols.push_back((uint16_t)c);
  while (!r.wraps && !r.text.empty() && r.text.back() == L' ') {
    r.text.pop_back();
    if (!r.cols.empty()) r.cols.pop_back();
  }
  return r;
}

// std::regex counts its steps anew for each search, and never asks whether the result is still wanted: in a long line
// ".*z|y" looks through the rest of it for each y, which took half a minute. So the text is read through an iterator
// that looks.
struct Watch {
  const std::atomic<uint64_t>* latest;
  uint64_t seq, until;
  uint32_t n = 0;
  void Look() const {
    if (latest->load(std::memory_order_relaxed) != seq || NowMs() > until) throw std::regex_error(std::regex_constants::error_complexity);
  }
};
struct Reader {
  using iterator_category = std::bidirectional_iterator_tag;
  using value_type = wchar_t;
  using difference_type = ptrdiff_t;
  using pointer = const wchar_t*;
  using reference = const wchar_t&;
  const wchar_t* p = nullptr;
  Watch* w = nullptr;
  reference operator*() const {
    if (!(++w->n & 0x3FFF)) w->Look();
    return *p;
  }
  pointer operator->() const { return p; }
  Reader& operator++() { return ++p, *this; }
  Reader& operator--() { return --p, *this; }
  Reader operator++(int) { return {p++, w}; }
  Reader operator--(int) { return {p--, w}; }
  bool operator==(const Reader& o) const { return p == o.p; }
};
}  // namespace

struct TermFindJob {
  FindOpts o;
  std::optional<std::wregex> re;
  wstring needle;
  std::shared_ptr<std::atomic<uint64_t>> latest;
  uint64_t seq = 0;
  int64_t first = 0;     // the first row
  std::vector<Row> rows;
  std::vector<TermFind::Hit> hits;
  bool capped = false;

  bool Stopped() const { return latest->load(std::memory_order_relaxed) != seq; }

  // One line of output: the rows [a, b)
  void Line(size_t a, size_t b, double& lost) {
    wstring s;
    std::vector<size_t> begin;  // where each row begins in it
    for (size_t r = a; r < b; r++) {
      begin.push_back(s.size());
      const Row& row = rows[r];
      s += row.text;
      if (r + 1 < b && row.gap && rows[r + 1].wide && !s.empty()) s.pop_back();
    }
    auto add = [&](size_t x, size_t z) {
      auto at = [&](size_t p) { return (size_t)(std::upper_bound(begin.begin(), begin.end(), p) - begin.begin()) - 1; };
      const size_t r0 = at(x), r1 = at(z - 1);
      const Row &f = rows[a + r0], &l = rows[a + r1];
      const size_t i0 = x - begin[r0], i1 = z - begin[r1];
      hits.push_back({first + (int64_t)(a + r0), f.cols.empty() ? (int)i0 : f.cols[i0],
                      first + (int64_t)(a + r1), l.cols.empty() ? (int)i1 : l.cols[i1]});
      return hits.size() < kMaxHits;
    };
    auto word = [&](size_t x, size_t z) {
      return Cls(s[x]) && Cls(s[z - 1]) && (x == 0 || Cls(s[x - 1]) != Cls(s[x])) && (z == s.size() || Cls(s[z]) != Cls(s[z - 1]));
    };
    if (re) {
      for (size_t from = 0; from < s.size(); from += kRegexLine) {
        const uint64_t t0 = NowMs();
        Watch w{latest.get(), seq, t0 + 300};
        try {
          const wchar_t *p = s.c_str() + from, *q = p, *e = p + std::min(kRegexLine, s.size() - from);
          std::match_results<Reader> m;
          while (q < e && std::regex_search(Reader{q, &w}, Reader{e, &w}, m, *re, q > s.c_str() ? std::regex_constants::match_prev_avail : std::regex_constants::match_default)) {
            const size_t x = (size_t)(q - s.c_str()) + m.position(0), z = x + m.length(0);
            if (z > x && (!o.word || word(x, z)) && !add(x, z)) return;
            q = s.c_str() + (z > x ? z : x + 1);
          }
        } catch (const std::regex_error&) {  // (too complex for this line)
          lost += (double)(NowMs() - t0);
          if (Stopped()) return;
          capped = true;  // (there can be more in it)
        }
      }
      return;
    }
    if (!o.matchCase) CharLowerBuffW(s.data(), (DWORD)s.size());
    for (size_t x = 0; (x = s.find(needle, x)) != wstring::npos;) {
      const size_t z = x + needle.size();
      const bool ok = !o.word || word(x, z);
      if (ok && !add(x, z)) return;
      x = ok ? z : x + 1;
    }
  }

  // From the end: when there are too many, the newest are the ones that count.
  void Run() {
    double lost = 0;
    const uint64_t t0 = NowMs();
    for (size_t b = rows.size(); b > 0;) {
      size_t a = b - 1;
      while (a > 0 && rows[a - 1].wraps) a--;
      const size_t had = hits.size();
      Line(a, b, lost);
      std::reverse(hits.begin() + had, hits.end());
      b = a;
      if (hits.size() >= kMaxHits || lost > 1000 || NowMs() - t0 > 10000) {
        capped |= b > 0 || hits.size() >= kMaxHits;
        break;
      }
      if (Stopped()) return;
    }
    std::reverse(hits.begin(), hits.end());
  }
};

// ---------------------------------------------------------------- the bar
bool TerminalPanel::FindOpen() const { return find_ && find_->bar->IsOpen(); }
bool TerminalPanel::FindHasFocus() const { return find_ && find_->bar->HasFocusWithin(); }

void TerminalPanel::OpenFind() {
  TermSession* s = Active();
  if (!s) return;
  if (!find_) {  // (made when it is first asked for)
    auto f = std::make_unique<TermFind>();
    f->bar = std::make_unique<FindBar>();
    if (!f->bar->CreateBar(hwnd)) return;
    f->bar->SetCanReplace(false);
    f->bar->onFind = [this](int dir) { OnFind(dir); };
    f->bar->onLayout = [this] { LayoutFind(); };
    f->bar->onClose = [this] {
      *find_->latest = ++find_->seq;
      find_->hits = {};
      find_->cur = -1;
      find_->valid = find_->busy = find_->again = find_->jump = false;
      find_->step = 0;
      if (Visible()) Focus();
      Invalidate();
    };
    find_ = std::move(f);
  }
  wstring seed = SelectionText(s);
  if (seed.find(L'\n') != wstring::npos || seed.size() > 200) seed.clear();
  if (!find_->bar->IsOpen()) find_->low = false, FindFrom();
  LayoutFind();
  find_->bar->Open(false, seed);
  LayoutFind();
}

void TerminalPanel::LayoutFind() {
  if (!find_) return;
  FindBar* b = find_->bar.get();
  const float w = std::min(b->Width(), std::max(90.f, W() - 24));  // (the bar drops parts of itself when narrow)
  const float y = find_->low ? std::max(HeaderH(), H() - b->Height()) : HeaderH();
  SetWindowPos(b->hwnd, HWND_TOP, Px(std::max(0.f, W() - w - 14)), Px(y), Px(w), Px(b->Height()), SWP_NOACTIVATE);
}

// The choice begins at the end of what is seen and goes up: the last output is what is looked for most.
void TerminalPanel::FindFrom() {
  TermSession* s = Active();
  if (!s || !find_) return;
  find_->fromRow = s->dropped + (int64_t)s->sb.size() - s->scrollOff + s->rows - 1;
  find_->fromCol = s->cols;
}

void TerminalPanel::OnFind(int dir) {
  TermSession* s = Active();
  if (!s || !find_) return;
  TermFind& f = *find_;
  if (dir == 0) {
    if (f.fromRow < s->dropped) FindFrom();  // (that place is gone)
    f.valid = false;
    f.jump = true;
    f.step = 0;
    return FindRun();
  }
  if (!f.valid || f.uid != s->uid || f.epoch != s->epoch) {  // (the rows are other ones by now; taken when the search is done)
    if (f.bad || f.bar->Opts().text.empty()) return;
    f.step += dir;
    if (!f.busy) FindRun();
    return;
  }
  const int n = (int)f.hits.size();
  if (n) FindGo(((f.cur < 0 ? (dir > 0 ? 0 : n - 1) : f.cur + dir) % n + n) % n);
}

// Something in the rows changed: searched again soon, not for each piece of output.
void TerminalPanel::FindChanged() {
  if (!FindOpen() || find_->bar->Opts().text.empty()) return;
  if (find_->busy) find_->again = true;
  else if (!find_->timer) {
    find_->timer = true;
    SetTimer(hwnd, kFindTimer, 120, nullptr);
  }
}

void TerminalPanel::FindTimer() {
  KillTimer(hwnd, kFindTimer);
  if (!find_) return;
  find_->timer = false;
  if (FindOpen() && !find_->busy) FindRun();
}

void TerminalPanel::FindRun() {
  TermSession* s = Active();
  TermFind& f = *find_;
  *f.latest = ++f.seq;  // (what still runs is not wanted any more)
  f.busy = f.again = f.bad = false;
  const FindOpts o = f.bar->Opts();
  if (!s || o.text.empty()) {
    f.hits.clear();
    f.cur = -1;
    f.valid = f.capped = false;
    f.step = 0;
    f.bar->SetCount(0, 0);
    return Invalidate();
  }
  const bool on = f.valid && f.uid == s->uid && f.epoch == s->epoch;
  auto j = std::make_shared<TermFindJob>();
  j->o = o, j->latest = f.latest, j->seq = f.seq;
  if (o.regex) {
    try {
      auto fl = std::regex_constants::ECMAScript;
      if (!o.matchCase) fl |= std::regex_constants::icase;
      j->re.emplace(o.text, fl);
    } catch (const std::regex_error&) {
      f.hits.clear();
      f.cur = -1;
      f.bad = true, f.valid = false;
      f.step = 0;
      f.bar->SetCount(0, 0);
      return Invalidate();
    }
  } else {
    j->needle = o.text;
    if (!o.matchCase) CharLowerBuffW(j->needle.data(), (DWORD)j->needle.size());
  }
  const int64_t begin = on ? std::max(f.settled, s->dropped) : s->dropped;
  j->first = begin;
  j->rows.reserve((size_t)(s->AbsRows() + s->dropped - begin));
  for (int64_t a = begin - s->dropped; a < s->AbsRows(); a++) j->rows.push_back(ReadRow(s, a));
  // the line that reaches the screen can still change, with all of its rows
  int64_t settled = (int64_t)s->sb.size();
  while (settled > begin - s->dropped && s->Wraps(settled - 1)) settled--;
  settled += s->dropped;
  f.busy = true;
  f.runs++;
  if (!on) {
    f.valid = false;
    f.bar->SetCount(0, -1);
  }
  std::weak_ptr<int> alive = alive_;
  StartJob([j] { j->Run(); },
           [this, alive, j, uid = s->uid, epoch = s->epoch, settled] {
             if (alive.expired() || j->Stopped()) return;
             FindGot(j.get(), uid, epoch, settled);
           },
           [this, alive, seq = f.seq] {
             if (alive.expired() || seq != find_->seq) return;
             find_->busy = false;
             find_->valid = false;
             find_->hits.clear();
             find_->cur = -1;
             find_->bar->SetCount(0, 0);
             TellNoMemory(L"查找没有完成");
           });
}

void TerminalPanel::FindGot(TermFindJob* j, uint64_t uid, uint32_t epoch, int64_t settled) {
  TermFind& f = *find_;
  TermSession* s = Active();
  f.busy = false;
  if (!s || s->uid != uid || s->epoch != epoch) {  // (resized or cleared meanwhile: the rows are other ones)
    f.valid = false;
    if (s) FindRun();
    return;
  }
  const bool on = f.valid && f.uid == uid && f.epoch == epoch;
  std::optional<TermFind::Hit> was;
  if (on && f.cur >= 0 && f.cur < (int)f.hits.size()) was = f.hits[f.cur];
  if (!on) f.hits.clear(), f.capped = false;
  auto before = [](const TermFind::Hit& h, int64_t row) { return h.r0 < row; };
  f.hits.erase(std::lower_bound(f.hits.begin(), f.hits.end(), j->first, before), f.hits.end());
  f.hits.insert(f.hits.end(), j->hits.begin(), j->hits.end());
  f.hits.erase(f.hits.begin(), std::lower_bound(f.hits.begin(), f.hits.end(), s->dropped, before));  // (rows gone meanwhile too)
  f.capped |= j->capped;
  if (f.hits.size() > kMaxHits) {
    f.hits.erase(f.hits.begin(), f.hits.end() - kMaxHits);
    f.capped = true;
  }
  f.uid = uid, f.epoch = epoch, f.settled = settled, f.valid = true;
  const int n = (int)f.hits.size();
  // the last one at or above that place, else the first below it
  auto upTo = [&](int64_t row, int col) {
    auto it = std::upper_bound(f.hits.begin(), f.hits.end(), std::pair(row, col),
                               [](const std::pair<int64_t, int>& p, const TermFind::Hit& h) { return p < std::pair(h.r0, h.c0); });
    return std::max(0, (int)(it - f.hits.begin()) - 1);
  };
  f.cur = n ? was ? upTo(was->r0, was->c0) : upTo(f.fromRow, f.fromCol) : -1;
  const int step = std::exchange(f.step, 0);
  if (n && step) FindGo(((f.cur + step) % n + n) % n);
  else if (n && f.jump) FindGo(f.cur, false);
  f.jump = false;
  f.bar->SetCount(f.cur + 1, n, f.capped);
  Invalidate();
  if (std::exchange(f.again, false)) FindChanged();
}

void TerminalPanel::FindGo(int i, bool keep) {
  TermFind& f = *find_;
  TermSession* s = Active();
  if (!s || i < 0 || i >= (int)f.hits.size()) return;
  f.cur = i;
  const TermFind::Hit& h = f.hits[i];
  if (keep) f.fromRow = h.r0, f.fromCol = h.c0;  // (typing on starts from what was chosen, not from where it began)
  // in sight, and not under the bar
  const int64_t row = h.r0 - s->dropped, top = (int64_t)s->sb.size() - s->scrollOff;
  const int covered = std::min(s->rows / 3, (int)std::ceil(f.bar->Height() / cellH_));
  if (row < top + covered || h.r1 - s->dropped >= top + s->rows)
    s->scrollOff = std::clamp<int64_t>((int64_t)s->sb.size() - (row - s->rows / 2), 0, (int64_t)s->sb.size());
  // (the first rows of all there is cannot be moved from under it: then the bar goes)
  const bool low = row - ((int64_t)s->sb.size() - s->scrollOff) < covered;
  if (low != f.low) f.low = low, LayoutFind();
  f.bar->SetCount(i + 1, (int)f.hits.size(), f.capped);
  Invalidate();
}

// The highlights of one row (its cells), under the text
void TerminalPanel::PaintHits(Canvas& c, TermSession* s, int64_t a, float y) {
  if (!FindOpen() || !find_->valid || find_->uid != s->uid || find_->epoch != s->epoch) return;
  const auto& hits = find_->hits;
  const int64_t row = s->dropped + a;
  auto it = std::lower_bound(hits.begin(), hits.end(), row, [](const TermFind::Hit& h, int64_t r) { return h.r1 < r; });
  for (; it != hits.end() && it->r0 <= row; ++it) {
    const int c0 = it->r0 == row ? it->c0 : 0, c1 = std::min(it->r1 == row ? it->c1 : s->cols, s->cols);
    if (c1 <= c0) continue;
    const bool cur = it - hits.begin() == find_->cur;
    const float x = PadX() + c0 * cellW_, w = (c1 - c0) * cellW_;
    c.Fill(x, y, w, cellH_, Hex(g_theme.edFindMatch, cur ? 1.f : g_theme.dark ? 0.55f : 0.6f));
    // (some terminal colours leave little between the two shades)
    if (cur) c.Stroke(x + 0.5f, y + 0.5f, w - 1, cellH_ - 1, g_theme.focusBorder);
  }
}

wstring TerminalPanel::FindState() const {
  if (!find_) return L"open=0";
  const TermFind& f = *find_;
  FindOpts o = f.bar->Opts();
  wstring at = L"-", text;
  if (TermSession* s = Active(); s && f.valid && f.uid == s->uid && f.epoch == s->epoch && f.cur >= 0 && f.cur < (int)f.hits.size()) {
    const auto& h = f.hits[f.cur];
    const int64_t a = h.r0 - s->dropped, top = (int64_t)s->sb.size() - s->scrollOff;
    at = Format(L"rows=%d col=%d shown=%d", (int)(h.r1 - h.r0 + 1), h.c0, a >= top && a < top + s->rows);
    wstring row;
    for (int c = 0; c < s->cols; c++) {
      TCell t = s->CellAbs(a, c);
      if (t.ch && t.ch <= 0xFFFF) row += (wchar_t)t.ch;
      else if (!t.ch) row += L' ';
    }
    text = L" row=[" + Trim(row).substr(0, 60) + L"]";
  }
  return Format(L"open=%d query=[%s] bad=%d busy=%d total=%d cur=%d capped=%d %s", f.bar->IsOpen(), o.text.c_str(), f.bad,
                f.busy || f.timer || f.again, (int)f.hits.size(), f.cur + 1, f.capped, at.c_str()) + text;
}
