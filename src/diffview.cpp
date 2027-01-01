#include "diffview.h"
#include "diffseq.h"

#include <ILexer.h>

#include <bit>
#include <regex>

#include "chrome.h"
#include "commands.h"
#include "files.h"
#include "hunk.h"
#include "lang/service.h"
#include "languages.h"
#include "lexstyle.h"
#include "localhistory.h"
#include "scm.h"
#include "settings.h"
#include "workbench.h"

enum { TIMER_AUTOSCROLL = 1, TIMER_HOVER = 2 };  // (2: diffnav.cpp)

// Longer lines are laid out only up to this many UTF-16 units (copying still uses the whole line).
constexpr size_t kMaxLayoutChars = 10000;
// Below this width (DIPs) two columns are too cramped: the view switches to inline automatically.
constexpr float kNarrowW = 600;
constexpr float kSpaceBtnW = 380;  // narrower than this, the header has no button for ignoring white space
constexpr wchar_t kSpaceIcon = 0xEB7D;  // codicon "whitespace"
// Pairing the lines of replaced blocks by likeness: at most this many pairs of lines are compared for one comparison.
constexpr int64_t kMaxPairs = 1000000;
// Syntax colouring: a side larger than this stays plain (the editor's kLexLimit); up to kSynSyncBytes of text to
// lex is done right away (no flash of plain text while typing in a "compare with saved"), more in the background.
constexpr size_t kSynMaxBytes = 8u << 20;
constexpr size_t kSynSyncBytes = 384u << 10;
// Find: at most this many matches per search, and about this much time (like the editor's count).
constexpr int kMaxMatches = 20000;
constexpr uint64_t kFindBudgetMs = 250;

std::function<std::vector<DiffExtraAction>(const Doc*)> g_diffExtraActions;

DiffView::DiffView() {
  inlinePref_ = settings::GetBool(L"diff", L"inline", false);
  ignoreSpace_ = settings::GetBool(L"diff", L"ignoreWhitespace", false);
  wrap_ = settings::GetBool(L"diff", L"wordWrap", false);
}

// (posted: an action may replace or close the comparison this view shows)
void DiffView::RunExtra(int i) {
  if (!doc_ || !g_diffExtraActions) return;
  auto acts = g_diffExtraActions(doc_.get());
  if (i < 0 || i >= (int)acts.size() || !acts[i].run) return;
  RunOnUI([fn = acts[i].run] { fn(); });
}
DiffView::~DiffView() {
  *alive_ = false;
  if (synCancel_) *synCancel_ = true;
  if (palSci_.hwnd && IsWindow(palSci_.hwnd)) DestroyWindow(palSci_.hwnd);
}

// ---------------------------------------------------------------- text helpers
static bool IsWideCp(uint32_t cp) {
  return (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
         (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
         (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1FAFF) || (cp >= 0x20000 && cp <= 0x3FFFD);
}

// Display columns of a UTF-8 line (tabs to the next stop, East Asian wide characters and emoji count two).
// Only an estimate for the horizontal scroll extent; visible lines refine it with their real layout width.
static int DisplayCols(std::string_view s, int tab) {
  int cols = 0;
  for (size_t i = 0; i < s.size();) {
    unsigned char c = (unsigned char)s[i];
    uint32_t cp = c;
    int n = 1;
    if (c >= 0xF0 && i + 3 < s.size()) n = 4, cp = ((c & 7u) << 18) | ((s[i + 1] & 63u) << 12) | ((s[i + 2] & 63u) << 6) | (s[i + 3] & 63u);
    else if (c >= 0xE0 && i + 2 < s.size()) n = 3, cp = ((c & 15u) << 12) | ((s[i + 1] & 63u) << 6) | (s[i + 2] & 63u);
    else if (c >= 0xC0 && i + 1 < s.size()) n = 2, cp = ((c & 31u) << 6) | (s[i + 1] & 63u);
    i += n;
    if (cp == '\t') cols += tab - cols % tab;
    else cols += IsWideCp(cp) ? 2 : 1;
  }
  return cols;
}

// Token classes for the intra-line diff: words, whitespace runs, and single other characters (CJK characters
// are single tokens because those languages do not separate words with spaces).
static int TokClass(wchar_t ch) {
  if (ch == L' ' || ch == L'\t') return 1;
  if (ch == L'_' || (ch < 128 && iswalnum(ch)) || (ch >= 0xC0 && ch < 0x2E80 && iswalpha(ch))) return 2;
  return 0;
}

static void Tokenize(const wstring& s, std::vector<int>& starts) {
  starts.clear();
  for (size_t i = 0; i < s.size();) {
    starts.push_back((int)i);
    int k = TokClass(s[i]);
    size_t j = i + 1;
    if (IS_HIGH_SURROGATE(s[i]) && j < s.size()) j++;
    else if (k)
      while (j < s.size() && TokClass(s[j]) == k) j++;
    i = j;
  }
  starts.push_back((int)s.size());
}

static void AddRange(std::vector<std::pair<int, int>>& out, int a, int b) {
  if (b <= a) return;
  if (!out.empty() && out.back().second >= a) out.back().second = std::max(out.back().second, b);
  else out.push_back({a, b});
}

// Changed character ranges of two paired lines: token LCS (common token prefix/suffix trimmed first). Returns
// nothing when the lines have too little in common for highlighting to help (the line tint says enough).
// ignoreSpace: only as much white space instead of other is no difference, nor is any at the ends of the lines.
static void IntraDiff(const wstring& a, const wstring& b, bool ignoreSpace, std::vector<std::pair<int, int>>& ra,
                      std::vector<std::pair<int, int>>& rb) {
  ra.clear(), rb.clear();
  if (a == b) return;
  std::vector<int> ta, tb;
  Tokenize(a, ta);
  Tokenize(b, tb);
  int na = (int)ta.size() - 1, nb = (int)tb.size() - 1;
  auto tokA = [&](int i) { return std::wstring_view(a).substr(ta[i], ta[i + 1] - ta[i]); };
  auto tokB = [&](int i) { return std::wstring_view(b).substr(tb[i], tb[i + 1] - tb[i]); };
  auto same = [&](int i, int j) {
    return tokA(i) == tokB(j) || (ignoreSpace && TokClass(a[ta[i]]) == 1 && TokClass(b[tb[j]]) == 1);
  };
  int pre = 0;
  while (pre < na && pre < nb && same(pre, pre)) pre++;
  int suf = 0;
  while (suf < na - pre && suf < nb - pre && same(na - 1 - suf, nb - 1 - suf)) suf++;
  int ma = na - pre - suf, mb = nb - pre - suf;
  std::vector<char> keepA(na, 1), keepB(nb, 1);  // 1: token is common to both lines
  for (int i = pre; i < pre + ma; i++) keepA[i] = 0;
  for (int i = pre; i < pre + mb; i++) keepB[i] = 0;
  auto ends = [&] {
    if (!ignoreSpace) return;
    if (na && TokClass(a[ta[0]]) == 1) keepA[0] = 1;
    if (na && TokClass(a[ta[na - 1]]) == 1) keepA[na - 1] = 1;
    if (nb && TokClass(b[tb[0]]) == 1) keepB[0] = 1;
    if (nb && TokClass(b[tb[nb - 1]]) == 1) keepB[nb - 1] = 1;
  };
  if (ma > 0 && mb > 0 && (int64_t)ma * mb <= 250000) {
    // LCS over the middle tokens; lengths fit in 16 bits because min(ma, mb) <= 500
    std::vector<uint16_t> dp((size_t)(ma + 1) * (mb + 1), 0);
    auto D = [&](int i, int j) -> uint16_t& { return dp[(size_t)i * (mb + 1) + j]; };
    for (int i = ma - 1; i >= 0; i--)
      for (int j = mb - 1; j >= 0; j--)
        D(i, j) = same(pre + i, pre + j) ? D(i + 1, j + 1) + 1 : std::max(D(i + 1, j), D(i, j + 1));
    for (int i = 0, j = 0; i < ma && j < mb;) {
      if (same(pre + i, pre + j)) keepA[pre + i] = keepB[pre + j] = 1, i++, j++;
      else if (D(i + 1, j) >= D(i, j + 1)) i++;
      else j++;
    }
  }
  ends();
  // too little in common (ignoring whitespace): no intra-line highlight
  auto common = [](const wstring& s, const std::vector<int>& t, const std::vector<char>& keep, int& total) {
    int c = 0;
    total = 0;
    for (int i = 0; i + 1 < (int)t.size(); i++) {
      if (TokClass(s[t[i]]) == 1) continue;
      total += t[i + 1] - t[i];
      if (keep[i]) c += t[i + 1] - t[i];
    }
    return c;
  };
  int totA, totB;
  int ca = common(a, ta, keepA, totA), cb = common(b, tb, keepB, totB);
  if (totA && totB && (ca * 4 < totA && cb * 4 < totB)) return;
  // changed runs; a lone common whitespace token between two changed runs joins them (less choppy)
  auto ranges = [](const wstring& s, const std::vector<int>& t, const std::vector<char>& keep,
                   std::vector<std::pair<int, int>>& out) {
    int n = (int)t.size() - 1;
    for (int i = 0; i < n; i++) {
      bool changed = !keep[i];
      if (!changed && i > 0 && i + 1 < n && !keep[i - 1] && !keep[i + 1] && TokClass(s[t[i]]) == 1) changed = true;
      if (changed) AddRange(out, t[i], t[i + 1]);
    }
  };
  ranges(a, ta, keepA, ra);
  ranges(b, tb, keepB, rb);
}

// "D:\a\very\long\path\file.cpp" -> "D:\a\ve…\path\file.cpp": keeps the file name and as much of the head as fits;
// when even the name does not fit, its start is elided.
static wstring Elide(const wstring& s, float w, IDWriteTextFormat* f) {
  if (w <= 8 || s.empty()) return w <= 8 ? L"" : s;
  if (gfx::TextWidth(s, f) <= w) return s;
  size_t slash = s.find_last_of(L"\\/");
  size_t name = slash == wstring::npos ? 0 : slash;  // keep the separator before the name
  auto fits = [&](const wstring& t) { return gfx::TextWidth(t, f) <= w; };
  if (name > 0 && fits(L"…" + s.substr(name))) {
    size_t lo = 0, hi = name;  // largest head length that fits
    while (lo < hi) {
      size_t mid = (lo + hi + 1) / 2;
      if (fits(s.substr(0, mid) + L"…" + s.substr(name))) lo = mid;
      else hi = mid - 1;
    }
    return s.substr(0, lo) + L"…" + s.substr(name);
  }
  size_t lo = 0, hi = s.size();  // longest tail that fits
  while (lo < hi) {
    size_t mid = (lo + hi + 1) / 2;
    if (fits(L"…" + s.substr(s.size() - mid))) lo = mid;
    else hi = mid - 1;
  }
  return L"…" + s.substr(s.size() - lo);
}

int DiffView::MapSpaceCol(const wstring& a, const wstring& b, int col) {
  auto space = [](wchar_t c) { return c == L' ' || (c >= L'\t' && c <= L'\r'); };
  col = std::clamp(col, 0, (int)a.size());
  int n = 0;
  for (int i = 0; i < col; i++) n += !space(a[i]);
  size_t j = 0;
  for (; j < b.size() && n > 0; j++) n -= !space(b[j]);
  if (col < (int)a.size() && !space(a[col]))
    while (j < b.size() && space(b[j])) j++;
  return (int)j;
}

static std::vector<std::pair<int, int>> AlignHunk(const std::vector<std::string_view>& L, const std::vector<std::string_view>& R,
                                                  const linediff::Hunk& h, int64_t& pairs);

// ---------------------------------------------------------------- model
void DiffView::SetDoc(DocPtr d) {
  if (d.get() == doc_.get()) {
    if (doc_ && doc_->diffVersion != version_) Refresh();
    return;
  }
  if (doc_) saved_[doc_.get()] = {TopRow(), scrollY_ - RowY(TopRow()), scrollX_, curHunk_, selSide_, anchor_.row, anchor_.col, caret_.row, caret_.col};
  doc_ = std::move(d);
  anchor_ = caret_ = {};
  selSide_ = 1;
  selecting_ = false;
  pendingFirst_ = false;
  if (!doc_) {
    leftText_.clear(), rightText_.clear();
    L_.clear(), R_.clear(), hunks_.clear(), align_.clear(), rows_.clear(), hunkRows_.clear();
    if (synCancel_) *synCancel_ = true;
    synGen_++;
    synPending_ = false;
    synLang_ = nullptr;
    for (auto& s : syn_) s = {};
    for (int s = 0; s < 2; s++) fm_[s].clear(), fmIdx_[s].clear();
    matches_.clear();
    curMatch_ = -1;
    spaceRows_ = 0;
    SizeRows();
    ClearCaches();
    ClearHover();
    syms_[0].reset(), syms_[1].reset();
    Invalidate();
    return;
  }
  if (!fmt_) ApplyZoom(g_wb->editorZoom);
  inline_ = inlinePref_ || (W() > 1 && W() < kNarrowW);
  Rebuild();
  scrollY_ = scrollX_ = 0;
  curHunk_ = -1;
  auto it = saved_.find(doc_.get());
  if (it != saved_.end()) {
    curHunk_ = std::min(it->second.hunk, (int)hunks_.size() - 1);
    if (curHunk_ < 0 && !hunks_.empty()) curHunk_ = 0;
    Keep({it->second.topRow, it->second.topOff});
    ScrollToX(it->second.scrollX);
    int last = std::max(0, (int)rows_.size() - 1);  // the texts may have changed meanwhile
    selSide_ = it->second.side;
    anchor_ = {std::min(it->second.anchorRow, last), it->second.anchorCol};
    caret_ = {std::min(it->second.caretRow, last), it->second.caretCol};
  } else if (!hunks_.empty()) {
    // a newly opened comparison starts at its first change (once the pane has a size)
    curHunk_ = 0;
    anchor_ = caret_ = {hunkRows_[0].first, 0};
    if (BodyH() >= lineH_) Reveal(hunkRows_[0].first, hunkRows_[0].second);
    else pendingFirst_ = true;
  }
  Land();
  if (findOn_) {
    SyncCurMatch();
    ReportFind();
  }
  Invalidate();
  Changed();
}

// Opened by going on from another file: at the end that was come from, also when it was seen before
void DiffView::Land() {
  int at = diffseq::Landing(doc_.get());
  if (!at || hunks_.empty()) return;
  curHunk_ = at > 0 ? 0 : (int)hunks_.size() - 1;
  anchor_ = caret_ = {hunkRows_[curHunk_].first, 0};
  if (BodyH() >= lineH_) Reveal(hunkRows_[curHunk_].first, hunkRows_[curHunk_].second);
  else pendingFirst_ = at > 0;
}

void DiffView::Forget(Doc* d) {
  if (doc_.get() == d) SetDoc(nullptr);  // first: SetDoc saves the state of the doc it leaves
  saved_.erase(d);
}

void DiffView::Refresh() {
  if (!doc_) return;
  const Top top = TopNow();
  double sx = scrollX_;
  // the current change follows its position in the new version (changes may have appeared above it)
  int oldB0 = curHunk_ >= 0 && curHunk_ < (int)hunks_.size() ? hunks_[curHunk_].b0 : -1;
  Pos a = anchor_, c = caret_;
  Rebuild();
  curHunk_ = -1;
  for (int k = 0; oldB0 >= 0 && k < (int)hunks_.size(); k++)
    if (curHunk_ < 0 || std::abs(hunks_[k].b0 - oldB0) < std::abs(hunks_[curHunk_].b0 - oldB0)) curHunk_ = k;
  if (curHunk_ < 0 && !hunks_.empty()) curHunk_ = 0;  // changes (re)appeared in an identical comparison
  int last = std::max(0, (int)rows_.size() - 1);
  a.row = std::min(a.row, last), c.row = std::min(c.row, last);
  // keep the selection only when it still fits the rows (columns are clamped when used)
  anchor_ = a, caret_ = c;
  Keep(top);
  ScrollToX(sx);
  if (pendingDoc_ == doc_.get() && pendingB0_ >= 0) {
    // after a hunk action: the change that followed the one acted on becomes current (the last one at the end)
    curHunk_ = -1;
    for (int k = 0; k < (int)hunks_.size() && curHunk_ < 0; k++)
      if (hunks_[k].b0 >= pendingB0_) curHunk_ = k;
    if (curHunk_ < 0) curHunk_ = (int)hunks_.size() - 1;
    if (curHunk_ >= 0) {
      auto [r0, r1] = hunkRows_[curHunk_];
      anchor_ = caret_ = {r0, 0};
      if (r0 < TopRow() || r0 >= EndRow() - 1) Reveal(r0, r1);
    }
    pendingDoc_ = nullptr;
  }
  Land();  // (the same tab taken for another file)
  hoverHunk_ = hoverAct_ = -1;
  if (findOn_) {
    SyncCurMatch();
    ReportFind();
  }
  Invalidate();
  Changed();
}

void DiffView::Rebuild() {
  auto t0 = NowMs();
  // the previous texts: unchanged sides keep their styles, a changed one keeps them up to the first difference
  // while it is lexed again
  string oldL = std::move(leftText_), oldR = std::move(rightText_);
  leftText_ = doc_->diffLeft;
  rightText_ = doc_->diffRight;
  version_ = doc_->diffVersion;
  static uint64_t s_texts;
  if (!sideVer_[0] || leftText_ != oldL) sideVer_[0] = ++s_texts, syms_[0].reset();
  if (!sideVer_[1] || rightText_ != oldR) sideVer_[1] = ++s_texts, syms_[1].reset();
  ClassifyDoc();
  // A final line break ends the last line rather than starting an empty one, and an empty text has no lines: a
  // 2-line file reads "+2", not "+3". (A missing final newline alone then counts as an end-of-line difference.)
  auto split = [](const string& s) {
    if (s.empty()) return std::vector<std::string_view>{};
    auto v = linediff::SplitLines(s);
    if (s.back() == '\n' && v.size() > 1) v.pop_back();
    return v;
  };
  L_ = split(leftText_);
  R_ = split(rightText_);
  crlfL_ = leftText_.find("\r\n") != string::npos;
  crlfR_ = rightText_.find("\r\n") != string::npos;
  tabWidth_ = std::clamp(doc_->tabWidth, 1, 16);
  if (fmt_) fmt_->SetIncrementalTabStop(charW_ * tabWidth_);
  maxCols_ = 0;
  for (auto& l : L_) maxCols_ = std::max(maxCols_, DisplayCols(l, tabWidth_));
  for (auto& l : R_) maxCols_ = std::max(maxCols_, DisplayCols(l, tabWidth_));
  cols_[0].clear(), cols_[1].clear();
  Compare();
  diffMs_ = (int)(NowMs() - t0);
  StartSyntax(&oldL, &oldR);
  if (findOn_) SearchTexts();
  BuildRows();
}

void DiffView::Compare() {
  if (ignoreSpace_) {
    string storeL, storeR;
    hunks_ = linediff::Hunks(linediff::SqueezeSpace(L_, storeL), linediff::SqueezeSpace(R_, storeR));
  } else {
    hunks_ = linediff::Hunks(L_, R_);
  }
  align_.clear();
  int64_t pairs = kMaxPairs;
  for (auto& h : hunks_) align_.push_back(AlignHunk(L_, R_, h, pairs));
  added_ = removed_ = 0;
  for (auto& h : hunks_) added_ += h.b1 - h.b0, removed_ += h.a1 - h.a0;
  identical_ = hunks_.empty();
  spaceRows_ = 0;
  if (ignoreSpace_) {
    int i = 0, j = 0;
    auto same = [&](int a1) {
      for (; i < a1; i++, j++) spaceRows_ += L_[i] != R_[j];
    };
    for (auto& h : hunks_) same(h.a0), i = h.a1, j = h.b1;
    same((int)L_.size());
  }
  eolOnly_ = identical_ && !spaceRows_ && leftText_ != rightText_;
  ClearCaches();
}

void DiffView::ClearCaches() {
  layouts_.clear();
  intra_.clear();
  maxLineW_ = std::min<float>(maxCols_, (float)kMaxLayoutChars) * charW_;
}

// Similarity of two lines in [0, 1]: Dice coefficient of their byte bigrams (surrounding whitespace ignored).
static std::vector<uint16_t> Bigrams(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  std::vector<uint16_t> v;
  if (s.size() > 400) s = s.substr(0, 400);  // enough to tell lines apart
  for (size_t i = 0; i + 1 < s.size(); i++) v.push_back((uint16_t)((unsigned char)s[i] << 8 | (unsigned char)s[i + 1]));
  std::sort(v.begin(), v.end());
  return v;
}

static float Similarity(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b) {
  if (a.empty() || b.empty()) return 0;
  size_t i = 0, j = 0, common = 0;
  while (i < a.size() && j < b.size()) {
    if (a[i] == b[j]) common++, i++, j++;
    else if (a[i] < b[j]) i++;
    else j++;
  }
  return 2.f * common / (float)(a.size() + b.size());
}

// Pairs the lines of a replaced block for display: similar lines (e.g. an edited line after some removed ones) end
// up on the same row; the rest of each stretch between such pairs is paired in order, extra lines stand alone.
// Returns (old, new) line pairs in display order, -1 for "no line". `pairs`: how many more lines may be compared with
// each other (a rewritten file has thousands of blocks); once they are used up, blocks are paired in order.
static std::vector<std::pair<int, int>> AlignHunk(const std::vector<std::string_view>& L, const std::vector<std::string_view>& R,
                                                  const linediff::Hunk& h, int64_t& pairs) {
  int n = h.a1 - h.a0, m = h.b1 - h.b0;
  std::vector<std::pair<int, int>> anchors;  // matched (old, new) pairs, increasing
  if (n > 0 && m > 0 && n != m && (int64_t)n * m <= std::min<int64_t>(40000, pairs)) {
    pairs -= (int64_t)n * m;
    std::vector<std::vector<uint16_t>> ba(n), bb(m);
    for (int i = 0; i < n; i++) ba[i] = Bigrams(L[h.a0 + i]);
    for (int j = 0; j < m; j++) bb[j] = Bigrams(R[h.b0 + j]);
    std::vector<float> S((size_t)(n + 1) * (m + 1), 0.f);
    auto at = [&](int i, int j) -> float& { return S[(size_t)i * (m + 1) + j]; };
    std::vector<float> sim((size_t)n * m);
    for (int i = 0; i < n; i++)
      for (int j = 0; j < m; j++) sim[(size_t)i * m + j] = Similarity(ba[i], bb[j]);
    for (int i = 1; i <= n; i++)
      for (int j = 1; j <= m; j++) {
        float best = std::max(at(i - 1, j), at(i, j - 1));
        float s = sim[(size_t)(i - 1) * m + (j - 1)];
        if (s >= 0.5f) best = std::max(best, at(i - 1, j - 1) + s);
        at(i, j) = best;
      }
    for (int i = n, j = m; i > 0 && j > 0;) {
      float s = sim[(size_t)(i - 1) * m + (j - 1)];
      if (s >= 0.5f && at(i, j) == at(i - 1, j - 1) + s) anchors.push_back({i - 1, j - 1}), i--, j--;
      else if (at(i, j) == at(i - 1, j)) i--;
      else j--;
    }
    std::reverse(anchors.begin(), anchors.end());
  }
  std::vector<std::pair<int, int>> out;
  int i = 0, j = 0;
  auto gap = [&](int i1, int j1) {
    while (i < i1 && j < j1) out.push_back({h.a0 + i++, h.b0 + j++});
    while (i < i1) out.push_back({h.a0 + i++, -1});
    while (j < j1) out.push_back({-1, h.b0 + j++});
  };
  for (auto& a : anchors) {
    gap(a.first, a.second);
    out.push_back({h.a0 + i++, h.b0 + j++});
  }
  gap(n, m);
  return out;
}

void DiffView::BuildRows() {
  ClearHover();
  rows_.clear();
  hunkRows_.clear();
  int li = 0, ri = 0;
  auto same = [&](int l1) {
    while (li < l1) rows_.push_back({li++, ri++, -1, -1, Same});
  };
  for (int k = 0; k < (int)hunks_.size(); k++) {
    auto& h = hunks_[k];
    same(h.a0);
    int first = (int)rows_.size();
    const auto& al = align_[k];
    if (inline_) {
      // removed lines above added ones; each remembers its partner for the intra-line highlight
      for (auto& p : al)
        if (p.first >= 0) rows_.push_back({p.first, -1, p.second, k, Del});
      for (auto& p : al)
        if (p.second >= 0) rows_.push_back({-1, p.second, p.first, k, Add});
    } else {
      for (auto& p : al) rows_.push_back({p.first, p.second, -1, k, p.first < 0 ? Add : p.second < 0 ? Del : Mod});
    }
    hunkRows_.push_back({first, (int)rows_.size()});
    li = h.a1, ri = h.b1;
  }
  same((int)L_.size());
  SizeRows();
  if (findOn_) BuildMatchRows();
}

bool DiffView::UpdateMode() {
  bool want = inlinePref_ || (W() > 1 && W() < kNarrowW);
  if (want == inline_) return false;
  ChangeMode(want);
  return true;
}

void DiffView::ChangeMode(bool inl) {
  Relayout([&] {
    inline_ = inl;
    BuildRows();
  });
}

void DiffView::Relayout(const std::function<void()>& change) {
  // keep the line at the top of the view in place
  int side = 1, line = -1;
  double within = 0;
  if (!rows_.empty()) {
    int top = std::clamp(TopRow(), 0, (int)rows_.size() - 1);
    const Row& r = rows_[top];
    if (r.r >= 0) line = r.r;
    else side = 0, line = r.l;
    within = scrollY_ - RowY(top);
  }
  // the current find match stays current (and selected) in the other layout
  int mSide = -1, mLine = -1, mA = 0, mB = 0;
  if (curMatch_ >= 0 && curMatch_ < (int)matches_.size()) {
    const RMatch& m = matches_[curMatch_];
    if (LineOf(rows_[m.row], m.col, &mLine, &mSide)) mA = m.a, mB = m.b;
  }
  change();
  anchor_ = caret_ = {};
  selSide_ = 1;
  if (line >= 0) Keep({RowForLine(side, line), within});
  else ScrollToY(scrollY_);
  curMatch_ = -1;
  if (findOn_ && mSide >= 0) {
    // the row showing that line: side-by-side it is in its own column; inline, an unchanged old line is shown
    // as its new line (the same but for white space, when that is ignored)
    const int ri = RowForLine(mSide, mLine);
    if (ri < (int)rows_.size() && (mSide == 0 ? rows_[ri].l : rows_[ri].r) == mLine) {
      int col = inline_ ? 0 : mSide, i = -1, s = mSide;
      LineOf(rows_[ri], col, &i, &s);
      if (s != mSide && L_[mLine] != R_[i]) {
        const wstring from = Widen(L_[mLine]), to = Widen(R_[i]);
        mA = MapSpaceCol(from, to, mA), mB = MapSpaceCol(from, to, mB);
      }
      for (int j = MatchAt(ri, col); j < (int)matches_.size() && matches_[j].row == ri && matches_[j].col == col; j++)
        if (matches_[j].a == mA && matches_[j].b == mB) {
          selSide_ = col;
          anchor_ = {ri, mA};
          caret_ = {ri, mB};
          curMatch_ = j;
        }
    }
  }
  if (findOn_) ReportFind();
  Invalidate();
  Changed();
}

void DiffView::SetIgnoreSpace(bool on) {
  if (ignoreSpace_ == on) return;
  settings::SetBool(L"diff", L"ignoreWhitespace", on);
  if (!doc_) {
    ignoreSpace_ = on;
    return;
  }
  // the change that is current afterwards is the one nearest to the one before, and the caret stays in its line
  const int oldB0 = curHunk_ >= 0 && curHunk_ < (int)hunks_.size() ? hunks_[curHunk_].b0 : 0;
  int side = -1, line = 0, col = 0;
  CaretPlace(side, line, col);
  hoverHunk_ = hoverAct_ = -1;
  Relayout([&] {
    ignoreSpace_ = on;
    curHunk_ = -1;
    Compare();
    BuildRows();
  });
  for (int k = 0; k < (int)hunks_.size(); k++)
    if (curHunk_ < 0 || std::abs(hunks_[k].b0 - oldB0) < std::abs(hunks_[curHunk_].b0 - oldB0)) curHunk_ = k;
  if (side >= 0 && curMatch_ < 0) {
    selSide_ = inline_ ? 0 : side;
    anchor_ = caret_ = {RowForLine(side, line - 1), 0};
  }
  if (g_wb)
    g_wb->Notify(!on          ? wstring(L"已显示空白差异")
                 : spaceRows_ ? Format(L"已忽略空白差异：%d 行仅空白不同，按未更改显示", spaceRows_)
                              : wstring(L"已忽略空白差异：没有仅空白不同的行"));
  Changed();
}

void DiffView::SetWrap(bool on) {
  if (wrap_ == on) return;
  settings::SetBool(L"diff", L"wordWrap", on);
  const Top top = TopNow();
  wrap_ = on;
  if (!doc_) return;
  ClearCaches();
  ClearHover();
  SizeRows();
  Keep(top);
  ScrollToX(0);
  Invalidate();
}

void DiffView::SetInline(bool on) {
  if (inlinePref_ != on) {
    inlinePref_ = on;
    settings::SetBool(L"diff", L"inline", on);
  }
  UpdateMode();
  Invalidate();
}

void DiffView::ApplyZoom(int zoom) {
  float oldH = lineH_;
  const Top top = TopNow();
  fontSize_ = 14.f * std::clamp(10.5f + zoom, 6.f, 40.f) / 10.5f;
  auto make = [&] {
    auto f = gfx::MakeFormat(gfx::MonoFont(), fontSize_, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    return f;
  };
  fmt_ = make();
  numFmt_ = make();
  lineH_ = std::round(fontSize_ * 1.36f);
  fmt_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineH_, lineH_ * 0.8f);
  numFmt_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineH_, lineH_ * 0.8f);
  numFmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
  iconFmt_ = gfx::MakeFormat(L"codicon", std::clamp(std::round(lineH_ * 0.74f), 10.f, 20.f), DWRITE_FONT_WEIGHT_NORMAL,
                             DWRITE_FONT_STYLE_NORMAL, false, gfx::IconCollection());
  iconFmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
  ComPtr<IDWriteTextLayout> l;
  gfx::DW()->CreateTextLayout(L"0000000000", 10, fmt_.Get(), 1000, 100, &l);
  DWRITE_TEXT_METRICS m{};
  if (l) l->GetMetrics(&m);
  charW_ = m.widthIncludingTrailingWhitespace / 10;
  if (charW_ <= 0) charW_ = fontSize_ * 0.6f;
  fmt_->SetIncrementalTabStop(charW_ * tabWidth_);
  ClearCaches();
  ClearHover();
  SizeRows();
  Keep({top.row, oldH > 0 ? top.off / oldH * lineH_ : 0});
  ScrollToX(scrollX_);
  Invalidate();
}

// ---------------------------------------------------------------- geometry & scrolling
float DiffView::NumGutterW() const {
  size_t n = std::max<size_t>(std::max(L_.size(), R_.size()), 1);
  int digits = std::max(3, (int)std::to_string(n).size());
  float num = digits * charW_ + 20;
  return (inline_ ? 2 * num : num) + charW_ * 2 + 4;
}

float DiffView::ActW() const {
  HunkAct acts[2];
  if (!gitKind_ || hunks_.empty()) return 0;
  int n = HunkSlots(acts);
  return n ? std::round(6 + n * BtnW() + (n - 1) * 2 + 4) : 0.f;
}

double DiffView::RowY(int row) const {
  if (rowLines_.empty()) return row * (double)lineH_;
  int64_t n = 0;
  for (int i = std::clamp(row, 0, (int)rowLines_.size()); i > 0; i -= i & -i) n += rowSums_[i];
  return n * (double)lineH_;
}

float DiffView::RowH(int row) const {
  return row >= 0 && row < (int)rowLines_.size() ? rowLines_[row] * lineH_ : lineH_;
}

int DiffView::RowAtY(double y) const {
  const int n = (int)rows_.size();
  if (y < 0) return -1;
  int64_t line = (int64_t)std::floor(y / lineH_);
  if (rowLines_.empty()) return (int)std::min<int64_t>(line, n);
  int row = 0;  // the most rows that take up no more than `line` lines
  for (int step = (int)std::bit_floor((unsigned)n); step; step >>= 1)
    if (row + step <= n && rowSums_[row + step] <= line) row += step, line -= rowSums_[row];
  return row;
}

int DiffView::TopRow() const { return rowLines_.empty() ? (int)(scrollY_ / lineH_) : std::clamp(RowAtY(scrollY_), 0, (int)rows_.size() - 1); }

int DiffView::EndRow() const {
  if (rowLines_.empty()) return TopRow() + VisibleRows();
  return std::max(TopRow() + 1, std::min(RowAtY(scrollY_ + BodyH() - lineH_) + 1, (int)rows_.size()));
}

float DiffView::WrapW() const { return std::max(charW_ * 10, std::floor(TextW() - charW_)); }

void DiffView::SizeRows() {
  if (!wrap_ || rows_.empty()) {
    rowLines_ = {}, rowSums_ = {}, cols_[0] = {}, cols_[1] = {};
    wrapW_ = 0;
    return;
  }
  if (const float w = WrapW(); w != wrapW_) layouts_.clear(), wrapW_ = w;
  for (int s = 0; s < 2; s++) {
    auto& lines = s ? R_ : L_;
    if (cols_[s].size() == lines.size()) continue;
    cols_[s].resize(lines.size());
    for (size_t i = 0; i < lines.size(); i++) cols_[s][i] = std::min(DisplayCols(lines[i], tabWidth_), (int)kMaxLayoutChars * 2);
  }
  // lines break between words: a few columns stay empty at the end of each
  const int per = (int)(wrapW_ / charW_ + 0.01f), full = std::max(1, per - 3);
  auto need = [&](int s, int line) {
    const int c = line < 0 ? 0 : cols_[s][line];
    return c <= per ? 1 : (c + full - 1) / full;
  };
  const int n = (int)rows_.size();
  rowLines_.resize(n), rowSums_.assign(n + 1, 0);
  for (int i = 0; i < n; i++) {
    const Row& r = rows_[i];
    rowLines_[i] = !inline_ ? std::max(need(0, r.l), need(1, r.r)) : r.kind == Del ? need(0, r.l) : need(1, r.r);
    rowSums_[i + 1] = rowLines_[i];
  }
  for (int i = 1; i <= n; i++)
    if (const int up = i + (i & -i); up <= n) rowSums_[up] += rowSums_[i];
}

bool DiffView::MeasureRow(int row) {
  int lines = 1;
  for (int side = 0; side < (inline_ ? 1 : 2); side++) {
    int line, s;
    if (!LineOf(rows_[row], side, &line, &s)) continue;
    LineLayout* ll = Layout(s, line);
    if (ll->synStamp != synStamp_ && !synBrush_.empty()) StyleLayout(ll, s, line);  // (bold may be wider)
    lines = std::max(lines, ll->lines);
  }
  const int more = lines - rowLines_[row];
  if (!more) return false;
  rowLines_[row] = lines;
  for (int i = row + 1; i < (int)rowSums_.size(); i += i & -i) rowSums_[i] += more;
  return true;
}

// Wrapping: the rows that come into view are measured, and when some are not as tall as thought, the view is placed
// again: the row stays where it was asked for, what is above and below it gives way.
void DiffView::Place(int row, double pos, bool end) {
  if (rows_.empty()) return SetScrollY(0);
  double y = 0;
  for (int i = 0; i < 100; i++) {
    y = std::clamp(end ? MaxScrollY() : RowY(row) - pos, 0.0, MaxScrollY());
    if (rowLines_.empty()) break;
    bool changed = false;
    const int last = std::min(RowAtY(y + BodyH()), (int)rows_.size() - 1);
    for (int r = std::max(0, RowAtY(y)); r <= last; r++) changed |= MeasureRow(r);
    if (!changed) break;
  }
  SetScrollY(y);
}

void DiffView::Keep(const Top& t) {
  const double h = RowH(t.row);
  Place(t.row, t.off < h ? -t.off : 1 - h);  // (a row that is lower now: its last line)
}

void DiffView::ScrollToY(double y) {
  // a step from here is measured from the row at the top, a jump from the row it leads to: rows above that turn out
  // taller or lower than thought do not move the text on screen
  int row = rows_.empty() ? 0 : std::abs(y - scrollY_) <= 2 * BodyH() ? TopRow() : std::clamp(RowAtY(y), 0, (int)rows_.size() - 1);
  Place(row, RowY(row) - y);
}

void DiffView::SetScrollY(double y) {
  // whole device pixels: text drawn at fractional offsets looks blurry while scrolling
  double px = dpi / 96.0;
  y = std::round(y * px) / px;
  if (y != scrollY_) {
    scrollY_ = y;
    ClearHover();
    Invalidate();
  }
}

void DiffView::ScrollToX(double x) {
  x = std::clamp(x, 0.0, MaxScrollX());
  double px = dpi / 96.0;
  x = std::round(x * px) / px;
  if (x != scrollX_) {
    scrollX_ = x;
    ClearHover();
    Invalidate();
  }
}

void DiffView::Reveal(int row0, int row1) {
  int vis = VisibleRows();
  int h = std::max(1, (int)std::lround((RowY(row1) - RowY(row0)) / lineH_));  // in lines
  int context = h + 6 <= vis ? std::max(3, (vis - h) / 3) : 3;
  Place(row0, context * (double)lineH_);
}

void DiffView::Resized() {
  UpdateMode();
  if (wrap_ && WrapW() != wrapW_) {
    const Top top = TopNow();
    SizeRows();
    Keep(top);
  }
  if (pendingFirst_ && BodyH() >= lineH_ && !hunkRows_.empty()) {
    pendingFirst_ = false;
    int h = std::max(0, curHunk_);
    Reveal(hunkRows_[h].first, hunkRows_[h].second);
  }
  ScrollToY(scrollY_);
  ScrollToX(scrollX_);
}

// ---------------------------------------------------------------- lines, layouts
// The text shown for a row in a column: side-by-side side 0 is the old version, side 1 the new one; inline rows show
// whichever line they have. `whichSide` receives the version the line belongs to (0 old, 1 new).
const std::string_view* DiffView::LineOf(const Row& r, int side, int* lineIdx, int* whichSide) const {
  int s, i;
  if (inline_) s = r.kind == Del ? 0 : 1, i = s == 0 ? r.l : r.r;
  else s = side, i = side == 0 ? r.l : r.r;
  if (i < 0) return nullptr;
  if (lineIdx) *lineIdx = i;
  if (whichSide) *whichSide = s;
  return s == 0 ? &L_[i] : &R_[i];
}

DiffView::LineLayout* DiffView::Layout(int side, int line) {
  uint64_t key = (uint64_t)side << 32 | (uint32_t)line;
  auto it = layouts_.find(key);
  if (it != layouts_.end()) {
    it->second.used = frame_;
    return &it->second;
  }
  LineLayout ll;
  ll.used = frame_;
  ll.text = Widen(side == 0 ? L_[line] : R_[line]);
  if (ll.text.size() > kMaxLayoutChars) {
    size_t n = kMaxLayoutChars;
    if (IS_HIGH_SURROGATE(ll.text[n - 1])) n--;
    ll.text.resize(n);
    ll.truncated = true;
  }
  if (wrap_) {
    int skip = 0, cols = 0;
    for (; skip < (int)ll.text.size() && (ll.text[skip] == L' ' || ll.text[skip] == L'\t'); skip++)
      cols += ll.text[skip] == L'\t' ? tabWidth_ - cols % tabWidth_ : 1;
    // (deep indentation in a narrow column would leave no room; white space alone does not wrap)
    // Tabs further on stand where they do in the whole line, so the indentation must end at a tab stop then.
    const bool stops = cols % tabWidth_ == 0 || ll.text.find(L'\t', skip) == wstring::npos;
    if (stops && cols * charW_ <= wrapW_ * 0.6f && skip < (int)ll.text.size()) ll.skip = skip, ll.indent = cols * charW_;
  }
  gfx::DW()->CreateTextLayout(ll.text.c_str() + ll.skip, (UINT32)ll.text.size() - ll.skip, fmt_.Get(),
                              wrap_ ? wrapW_ - ll.indent : 1e6f, lineH_, &ll.layout);
  if (wrap_ && ll.layout) ll.layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  LineLayout* p = &layouts_.emplace(key, std::move(ll)).first->second;
  // colours need brushes of the render target: before the first paint the layout is styled when drawn
  if (!synBrush_.empty()) StyleLayout(p, side, line);
  if (p->layout && !p->styled) {
    DWRITE_TEXT_METRICS m{};
    p->layout->GetMetrics(&m);
    p->width = m.widthIncludingTrailingWhitespace;
    p->lines = wrap_ ? std::max(1, (int)m.lineCount) : 1;
    maxLineW_ = std::max(maxLineW_, p->width);
  }
  return p;
}

// ---------------------------------------------------------------- syntax colouring
// Lexes the sides whose text changed (or all of them when the language changed). Small inputs are lexed right
// here; larger ones on a worker thread that owns copies of the texts and its lexers, its result is applied only if
// no newer request came meanwhile and the view still exists. Until then a changed side keeps its styles up to the
// line of its first difference (the rest is drawn plain).
void DiffView::StartSyntax(const string* oldL, const string* oldR) {
  const Lang* lang = doc_ ? doc_->lang : nullptr;
  if (lang && !lang->lexer) lang = nullptr;
  bool langChanged = lang != synLang_;
  if (synCancel_) *synCancel_ = true;  // a running lex is for older texts
  synCancel_.reset();
  uint64_t gen = ++synGen_;
  synPending_ = false;
  synLang_ = lang;
  const string* olds[2] = {oldL, oldR};
  size_t need = 0;
  bool lexSide[2] = {false, false};
  for (int s = 0; s < 2; s++) {
    const string& text = s ? rightText_ : leftText_;
    SynSide& sy = syn_[s];
    bool changed = !olds[s] || *olds[s] != text;
    if (!langChanged && !changed && sy.done) continue;  // still current
    if (!lang || text.empty() || text.size() > kSynMaxBytes) {
      sy = {};
      continue;
    }
    // what stays valid: the bytes before the line of the first difference (styles depend only on what precedes)
    size_t keep = 0;
    if (!langChanged && olds[s] && sy.valid > 0) {
      const string& o = *olds[s];
      size_t n = std::min({o.size(), text.size(), sy.valid});
      while (keep < n && o[keep] == text[keep]) keep++;
      while (keep > 0 && text[keep - 1] != '\n') keep--;
    }
    sy.st.resize(text.size());
    sy.valid = keep;
    sy.done = false;
    lexSide[s] = true;
    need += text.size();
  }
  synStamp_++;
  if (!need) return;
  if (need <= kSynSyncBytes) {
    auto t0 = NowMs();
    for (int s = 0; s < 2; s++) {
      if (!lexSide[s]) continue;
      SynSide& sy = syn_[s];
      if (lexstyle::Run(lexstyle::MakeLexer(lang), s ? rightText_ : leftText_, sy.st)) sy.valid = sy.st.size();
      sy.done = true;
    }
    synMs_ = (int)(NowMs() - t0);
    return;
  }
  struct Job {
    int side;
    string text;
    Scintilla::ILexer5* lex;
  };
  auto jobs = std::make_shared<std::vector<Job>>();
  for (int s = 0; s < 2; s++)
    if (lexSide[s]) jobs->push_back({s, s ? rightText_ : leftText_, lexstyle::MakeLexer(lang)});
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  synCancel_ = cancel;
  synPending_ = true;
  auto alive = alive_;
  StartJob([jobs, cancel, alive, this, gen] {
    auto t0 = NowMs();
    auto res = std::make_shared<std::vector<std::pair<int, std::vector<uint8_t>>>>();
    bool ok = true;
    for (auto& j : *jobs) {
      std::vector<uint8_t> st;
      if (ok && lexstyle::Run(std::exchange(j.lex, nullptr), j.text, st, cancel.get())) res->push_back({j.side, std::move(st)});
      else if (ok) ok = false;  // (Run released the lexer)
      else if (j.lex) j.lex->Release();
    }
    if (!ok) return;
    int ms = (int)(NowMs() - t0);
    // only the view's own thread touches it, and only while it exists
    RunOnUI([res, alive, this, gen, ms] {
      if (*alive) SynFinished(gen, *res, ms);
    });
  }, [jobs, alive, this, gen] {  // (without colours)
    for (auto& j : *jobs)
      if (j.lex) j.lex->Release();
    if (!*alive || gen != synGen_) return;
    synPending_ = false;
    synCancel_.reset();
  });
}

void DiffView::SynFinished(uint64_t gen, std::vector<std::pair<int, std::vector<uint8_t>>>& res, int ms) {
  if (gen != synGen_) return;  // the texts or the language changed meanwhile
  for (auto& [s, st] : res) {
    const string& text = s ? rightText_ : leftText_;
    if (st.size() != text.size()) continue;
    syn_[s].st = std::move(st);
    syn_[s].valid = text.size();
    syn_[s].done = true;
  }
  synPending_ = false;
  synCancel_.reset();
  synMs_ = ms;
  synStamp_++;
  Invalidate();
}

// The editor's colours for the language's styles: ApplyLang (the same lexer, classification and theme as an
// editor view) on a hidden Scintilla, then read back per style. Redone when the theme or the language changes.
void DiffView::EnsurePalette() {
  const Theme& t = g_theme;
  uint64_t key = (uint64_t)(uintptr_t)synLang_ * 1000003ull;
  for (uint32_t v : {t.edFg, t.synComment, t.synKeyword, t.synControl, t.synType, t.synString, t.synNumber,
                     t.synPreproc, t.synOperator, t.synFunction, t.synEscape, t.synTag, t.synAttr, t.synRegex})
    key = (key ^ v) * 1099511628211ull;
  key = key * 31 + (t.dark ? 1 : 2);
  if (key == palKey_) return;
  palKey_ = key;
  for (auto& p : pal_) p = {};
  synBrush_.clear();
  synStamp_++;
  std::fill(ident_, ident_ + 256, true);
  if (!synLang_ || !hwnd) return;
  if (!palSci_.hwnd && !palSci_.Create(hwnd, WS_CHILD)) return;  // never shown: no WS_VISIBLE
  ApplyLang(palSci_, synLang_, false, 0, ident_);
  auto rgb = [](sptr_t cr) { return D2D1::ColorF(GetRValue(cr) / 255.f, GetGValue(cr) / 255.f, GetBValue(cr) / 255.f); };
  sptr_t baseFore = palSci_(SCI_STYLEGETFORE, STYLE_DEFAULT);
  for (int s = 0; s < 256; s++) {
    if (s >= STYLE_DEFAULT && s <= STYLE_LASTPREDEFINED) continue;  // margins, braces, ...: not lexer styles
    sptr_t fore = palSci_(SCI_STYLEGETFORE, s);
    bool bold = palSci_(SCI_STYLEGETBOLD, s) != 0, italic = palSci_(SCI_STYLEGETITALIC, s) != 0;
    if (fore == baseFore && !bold && !italic) continue;
    pal_[s] = {rgb(fore), true, bold, italic};
  }
}

void DiffView::EnsureBrushes(Canvas& c) {
  if (!synBrush_.empty() && brushRT_.Get() == c.rt) return;
  synBrush_.assign(256, nullptr);
  brushRT_ = c.rt;
  std::vector<std::pair<uint32_t, ComPtr<ID2D1SolidColorBrush>>> made;  // one brush per colour
  D2D1_COLOR_F base = Hex(g_theme.edFg);
  for (int s = 0; s < 256; s++) {
    const SynColor& p = pal_[s];
    if (!p.on || (p.c.r == base.r && p.c.g == base.g && p.c.b == base.b)) continue;
    uint32_t k = (uint32_t)(p.c.r * 255 + 0.5f) << 16 | (uint32_t)(p.c.g * 255 + 0.5f) << 8 | (uint32_t)(p.c.b * 255 + 0.5f);
    auto it = std::find_if(made.begin(), made.end(), [&](auto& m) { return m.first == k; });
    if (it == made.end()) {
      ComPtr<ID2D1SolidColorBrush> b;
      c.rt->CreateSolidColorBrush(p.c, &b);
      made.push_back({k, b});
      synBrush_[s] = b;
    } else {
      synBrush_[s] = it->second;
    }
  }
  synStamp_++;
}

// Style runs of a line in UTF-16 offsets of its (layout) text. False when the line has no current styles, or its
// UTF-8 does not convert unit for unit the way the layout text was made (then it is left plain).
bool DiffView::SynRuns(int side, int line, size_t units, bool truncated, std::vector<SynRun>& out) const {
  out.clear();
  const SynSide& sy = syn_[side];
  const auto& lines = side ? R_ : L_;
  if (!sy.valid || line < 0 || line >= (int)lines.size()) return false;
  std::string_view l = lines[line];
  size_t off = (size_t)(l.data() - (side ? rightText_ : leftText_).data());
  if (off >= sy.valid) return false;
  size_t end = std::min(l.size(), sy.valid - off);
  uint32_t u = 0, runA = 0;
  int cur = -1;
  auto cont = [&](size_t i) { return i < l.size() && ((unsigned char)l[i] & 0xC0) == 0x80; };
  for (size_t i = 0; i < l.size();) {
    unsigned char c = (unsigned char)l[i];
    int nb = 1, nu = 1;
    if (c >= 0xC2 && c < 0xE0 && cont(i + 1)) nb = 2;
    else if (c >= 0xE0 && c < 0xF0 && cont(i + 1) && cont(i + 2)) nb = 3;
    else if (c >= 0xF0 && c < 0xF5 && cont(i + 1) && cont(i + 2) && cont(i + 3)) nb = 4, nu = 2;
    int st = i < end ? sy.st[off + i] : -1;
    if (st != cur) {
      if (cur >= 0 && u > runA) out.push_back({runA, u, cur});
      cur = st, runA = u;
    }
    i += nb, u += nu;
  }
  if (cur >= 0 && u > runA) out.push_back({runA, u, cur});
  if (!truncated && u != units) {  // not the conversion the layout text came from (invalid UTF-8)
    out.clear();
    return false;
  }
  for (auto& r : out) r.a = std::min<uint32_t>(r.a, (uint32_t)units), r.b = std::min<uint32_t>(r.b, (uint32_t)units);
  return true;
}

void DiffView::StyleLayout(LineLayout* ll, int side, int line) {
  ll->synStamp = synStamp_;
  if (!ll->layout) return;
  UINT32 n = (UINT32)ll->text.size(), skip = (UINT32)ll->skip;
  bool was = ll->styled;
  if (was) {
    ll->layout->SetDrawingEffect(nullptr, {0, n});
    ll->layout->SetFontWeight(DWRITE_FONT_WEIGHT_NORMAL, {0, n});
    ll->layout->SetFontStyle(DWRITE_FONT_STYLE_NORMAL, {0, n});
    ll->styled = false;
  }
  std::vector<SynRun> runs;
  if (!synBrush_.empty() && SynRuns(side, line, n, ll->truncated, runs)) {
    for (auto& r : runs) {
      const SynColor& p = pal_[r.style];
      if (!p.on || r.b <= std::max(r.a, skip)) continue;
      const uint32_t from = std::max(r.a, skip);
      DWRITE_TEXT_RANGE tr{from - skip, r.b - from};
      if (synBrush_[r.style]) ll->layout->SetDrawingEffect(synBrush_[r.style].Get(), tr);
      if (p.bold) ll->layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, tr);
      if (p.italic) ll->layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, tr);
      ll->styled = true;
    }
  }
  if (was || ll->styled) {  // bold / italic runs change the width
    DWRITE_TEXT_METRICS m{};
    ll->layout->GetMetrics(&m);
    ll->width = m.widthIncludingTrailingWhitespace;
    ll->lines = wrap_ ? std::max(1, (int)m.lineCount) : 1;
    maxLineW_ = std::max(maxLineW_, ll->width);
  }
}

const DiffView::Intra& DiffView::IntraFor(int l, int r) {
  uint64_t key = (uint64_t)(uint32_t)l << 32 | (uint32_t)r;
  auto it = intra_.find(key);
  if (it != intra_.end()) return it->second;
  if (intra_.size() > 4000) intra_.clear();
  Intra in;
  std::vector<std::pair<int, int>> ra, rb;
  wstring a = Widen(L_[l]), b = Widen(R_[r]);
  if (a.size() <= 20000 && b.size() <= 20000) IntraDiff(a, b, ignoreSpace_, ra, rb);
  for (auto& p : ra) in.left.push_back({p.first, p.second});
  for (auto& p : rb) in.right.push_back({p.first, p.second});
  return intra_.emplace(key, std::move(in)).first->second;
}

void DiffView::PointOfCol(LineLayout* ll, int col, float& x, float& y) const {
  x = y = 0;
  if (!ll || !ll->layout || col <= 0) return;
  const int n = (int)ll->text.size();
  if (col < ll->skip) {  // in the indentation, which only spaces and tabs are
    int cols = 0;
    for (int i = 0; i < col; i++) cols += ll->text[i] == L'\t' ? tabWidth_ - cols % tabWidth_ : 1;
    x = cols * charW_;
    return;
  }
  if (!wrap_ && col >= n) return void(x = ll->width);
  FLOAT fx = 0, fy = 0;
  DWRITE_HIT_TEST_METRICS m{};
  if (col >= n) ll->layout->HitTestTextPosition((UINT32)(n - ll->skip - 1), TRUE, &fx, &fy, &m);
  else ll->layout->HitTestTextPosition((UINT32)(col - ll->skip), FALSE, &fx, &fy, &m);
  x = ll->indent + fx;
  if (wrap_) y = std::round(fy / lineH_) * lineH_;
}

int DiffView::ColOfPoint(LineLayout* ll, float x, float y, bool* inside, bool* trailing) const {
  if (inside) *inside = false;
  if (trailing) *trailing = false;
  if (!ll || !ll->layout) return 0;
  y = std::clamp(y, 0.f, ll->lines * lineH_ - 1);
  if (x < ll->indent && y < lineH_) {  // the indentation (below it: the start of the line there)
    int cols = 0;
    for (int i = 0; i < ll->skip; i++) {
      const int w = ll->text[i] == L'\t' ? tabWidth_ - cols % tabWidth_ : 1;
      if (x < (cols + w) * charW_) {
        const bool t = x >= (cols + w * 0.5f) * charW_;
        if (inside) *inside = x >= 0;
        if (trailing) return *trailing = t, i;
        return i + t;
      }
      cols += w;
    }
  }
  BOOL tr = FALSE, in = FALSE;
  DWRITE_HIT_TEST_METRICS m{};
  ll->layout->HitTestPoint(x - ll->indent, (std::floor(y / lineH_) + 0.5f) * lineH_, &tr, &in, &m);
  if (inside) *inside = in;
  const int col = ll->skip + (int)m.textPosition;
  if (trailing) return *trailing = tr, std::min(col, (int)ll->text.size());
  return std::clamp(col + (tr ? (int)m.length : 0), 0, (int)ll->text.size());
}

void DiffView::Rects(LineLayout* ll, int a, int b, const std::function<void(float, float, float)>& f) const {
  float xa, ya, xb, yb;
  PointOfCol(ll, a, xa, ya), PointOfCol(ll, b, xb, yb);
  if (!wrap_ || ll->lines == 1 || b <= a) return f(xa, xb, ya);
  a = std::max(a, ll->skip);
  b = std::min(b, (int)ll->text.size());
  if (b <= a) return f(xa, xb, ya);  // (within the indentation, or beyond the text)
  std::vector<DWRITE_HIT_TEST_METRICS> m(ll->lines + 4);
  UINT32 n = 0;
  HRESULT hr = ll->layout->HitTestTextRange(a - ll->skip, b - a, 0, 0, m.data(), (UINT32)m.size(), &n);
  if (hr == E_NOT_SUFFICIENT_BUFFER) {
    m.resize(n);
    hr = ll->layout->HitTestTextRange(a - ll->skip, b - a, 0, 0, m.data(), n, &n);
  }
  if (FAILED(hr)) return;
  // one per line (runs of other fonts and directions come apart)
  for (UINT32 i = 0; i < n;) {
    const float y = std::round(m[i].top / lineH_) * lineH_;
    float x0 = m[i].left, x1 = m[i].left + m[i].width;
    for (i++; i < n && std::round(m[i].top / lineH_) * lineH_ == y; i++)
      x0 = std::min(x0, m[i].left), x1 = std::max(x1, m[i].left + m[i].width);
    f(y == ya ? std::min(xa, ll->indent + x0) : ll->indent + x0, ll->indent + x1, y);
  }
}

int DiffView::RowLen(int row, int side) const {
  if (row < 0 || row >= (int)rows_.size()) return 0;
  int line, s;
  const std::string_view* t = LineOf(rows_[row], side, &line, &s);
  if (!t) return 0;
  auto* self = const_cast<DiffView*>(this);
  return (int)self->Layout(s, line)->text.size();
}

int DiffView::ColAt(int row, int side, float x, float y) {
  int line, s;
  if (row < 0 || row >= (int)rows_.size() || !LineOf(rows_[row], side, &line, &s)) return 0;
  return ColOfPoint(Layout(s, line), x - TextX(side) + (float)scrollX_, y);
}

bool DiffView::HitTest(float x, float y, int& side, Pos& p, bool keepSide) {
  if (rows_.empty()) return false;
  double ay = y - BodyTop() + scrollY_;
  p.row = std::clamp(RowAtY(ay), 0, (int)rows_.size() - 1);
  side = inline_ ? 0 : keepSide ? selSide_ : (x >= ColW() ? 1 : 0);
  if (!inline_ && keepSide) x = std::clamp(x, side * ColW() + GutterW(side), side * ColW() + ColW());
  p.col = ColAt(p.row, side, x, (float)(ay - RowY(p.row)));
  return true;
}

void DiffView::SelRange(Pos& a, Pos& b) const {
  a = anchor_, b = caret_;
  if (a.row > b.row || (a.row == b.row && a.col > b.col)) std::swap(a, b);
}

int DiffView::RowForLine(int side, int line) const {
  int best = (int)rows_.size() - 1;
  for (int i = 0; i < (int)rows_.size(); i++) {
    int v = side == 0 ? rows_[i].l : rows_[i].r;
    if (v >= line) return i;
  }
  return std::max(0, best);
}

int DiffView::RightLineForRow(int row) const {
  if (R_.empty() || row < 0 || row >= (int)rows_.size()) return -1;
  const Row& r = rows_[row];
  if (r.r >= 0) return r.r;
  // a removed line: the new version continues at the line after the removal
  if (r.hunk >= 0) return std::min(hunks_[r.hunk].b0, (int)R_.size() - 1);
  return -1;
}

void DiffView::SetCurHunkFromRow(int row) {
  if (row >= 0 && row < (int)rows_.size() && rows_[row].hunk >= 0 && rows_[row].hunk != curHunk_) {
    curHunk_ = rows_[row].hunk;
    Invalidate();
  }
}

void DiffView::Changed() {
  if (onState) onState();
}

// ---------------------------------------------------------------- navigation & commands
void DiffView::NextChange(int dir) {
  int n = (int)hunks_.size();
  if (!n) return void(diffseq::AtEnd(doc_.get(), version_, dir, true));
  int top = TopRow(), bottom = EndRow();
  bool curVisible = curHunk_ >= 0 && curHunk_ < n && hunkRows_[curHunk_].first < bottom && hunkRows_[curHunk_].second > top;
  int h;
  if (curVisible) {
    h = curHunk_ + dir;
  } else if (dir > 0) {
    h = n;
    for (int k = 0; k < n; k++)
      if (hunkRows_[k].first >= top) {
        h = k;
        break;
      }
  } else {
    h = -1;
    for (int k = n - 1; k >= 0; k--)
      if (hunkRows_[k].first < top) {
        h = k;
        break;
      }
  }
  if ((h < 0 || h >= n) && diffseq::AtEnd(doc_.get(), version_, dir, false)) return;  // on to the next file
  h = ((h % n) + n) % n;  // wraps around at either end, like VS Code
  curHunk_ = h;
  anchor_ = caret_ = {hunkRows_[h].first, 0};
  Reveal(hunkRows_[h].first, hunkRows_[h].second);
  ScrollToX(0);
  Invalidate();
  Changed();
}

wstring DiffView::SelectedText() const {
  Pos a, b;
  SelRange(a, b);
  if (rows_.empty() || (a.row == b.row && a.col == b.col)) return {};
  bool crlf = inline_ ? crlfR_ : (selSide_ == 0 ? crlfL_ : crlfR_);
  const wchar_t* eol = crlf ? L"\r\n" : L"\n";
  wstring out;
  bool first = true;
  for (int row = a.row; row <= b.row && row < (int)rows_.size(); row++) {
    const std::string_view* t = LineOf(rows_[row], selSide_);
    if (!t) continue;  // filler rows have no text on this side
    wstring w = Widen(*t);
    int rl = RowLen(row, selSide_);
    int from = row == a.row ? std::min(a.col, (int)w.size()) : 0;
    int to = row == b.row ? b.col : (int)w.size();
    if (to >= rl) to = (int)w.size();  // through the end of a line longer than its layout
    if (!first) out += eol;
    first = false;
    if (to > from) out.append(w, from, to - from);
  }
  return out;
}

void DiffView::Copy() {
  wstring text = SelectedText();
  if (text.empty() && !rows_.empty()) {
    // like the editor: without a selection, copy the caret's line
    int row = std::clamp(caret_.row, 0, (int)rows_.size() - 1);
    const std::string_view* t = LineOf(rows_[row], selSide_);
    if (!t) return;
    bool crlf = inline_ ? crlfR_ : (selSide_ == 0 ? crlfL_ : crlfR_);
    text = Widen(*t) + (crlf ? L"\r\n" : L"\n");
  }
  if (!text.empty()) SetClipboardText(hwnd, text);
}

void DiffView::SelectAll() {
  if (rows_.empty()) return;
  int last = (int)rows_.size() - 1;
  anchor_ = {0, 0};
  caret_ = {last, RowLen(last, selSide_)};
  Invalidate();
  Changed();
}

bool DiffView::OpenAtCaret() {
  if (!doc_ || doc_->diffPath.empty() || !IsFile(doc_->diffPath)) return false;
  int line = RightLineForRow(std::clamp(caret_.row, 0, std::max(0, (int)rows_.size() - 1)));
  if (line > 0)  // (the editor also ends a line at a \r of its own, git and this view do not)
    for (size_t p = 0, e = R_[line].data() - rightText_.data(); (p = FindLoneCr(rightText_, p)) < e; p++) line++;
  wstring path = doc_->diffPath;  // OpenFile may switch tabs; do not touch members afterwards
  g_wb->OpenFile(path, std::max(0, line) + 1);
  return true;
}

void DiffView::GotoLine(int line) {
  if (rows_.empty()) return;
  int row = RowForLine(1, std::max(0, line - 1));
  selSide_ = inline_ ? 0 : 1;
  anchor_ = caret_ = {row, 0};
  SetCurHunkFromRow(row);
  Place(row, VisibleRows() / 2 * (double)lineH_);
  ScrollToX(0);
  Invalidate();
  Changed();
}

bool DiffView::CaretInfo(int64_t& line, int64_t& col, int64_t& selChars, int64_t& selLines) const {
  if (rows_.empty()) return false;
  int row = std::clamp(caret_.row, 0, (int)rows_.size() - 1);
  int idx = -1;
  // a filler row: report the nearest line above on that side
  for (int r = row; r >= 0 && idx < 0; r--)
    if (LineOf(rows_[r], selSide_, &idx)) break;
  line = idx + 1;
  col = (row == caret_.row && LineOf(rows_[row], selSide_) ? caret_.col : 0) + 1;
  wstring sel = SelectedText();
  selChars = (int64_t)sel.size();
  selLines = 0;
  if (!sel.empty()) {
    Pos a, b;
    SelRange(a, b);
    selLines = b.row - a.row + 1;
  }
  return line > 0;
}

void DiffView::SelectWord(int row, int side, int col) {
  int line, s;
  const std::string_view* t = LineOf(rows_[row], side, &line, &s);
  if (!t) return;
  const wstring& w = Layout(s, line)->text;
  auto isW = [](wchar_t ch) { return iswalnum(ch) || ch == L'_' || ch > 0x2E80; };
  int a = std::min(col, (int)w.size()), e = a;
  while (a > 0 && isW(w[a - 1])) a--;
  while (e < (int)w.size() && isW(w[e])) e++;
  selSide_ = side;
  anchor_ = {row, a};
  caret_ = {row, e};
  Invalidate();
  Changed();
}

void DiffView::ShowMenu(int hunk, const At& at) {
  bool canOpen = doc_ && !doc_->diffPath.empty() && IsFile(doc_->diffPath);
  HMENU m = CreatePopupMenu();
  if (const Lang* lang = SideLang(1); sym::Supported(lang)) {  // of the name that was clicked
    const UINT on = MF_STRING | (at.b > at.a ? 0 : MF_GRAYED);
    AppendMenuW(m, on, 30, L"转到定义\tF12");
    if (lang::service::Handles(lang, SidePath(at.ver))) {
      AppendMenuW(m, on, 31, L"转到类型定义");
      AppendMenuW(m, on, 32, L"转到实现\tCtrl+F12");
    }
    AppendMenuW(m, on, 33, L"查找所有引用\tShift+F12");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(m, MF_STRING | (rows_.empty() ? MF_GRAYED : 0), 1, L"复制\tCtrl+C");
  AppendMenuW(m, MF_STRING | (rows_.empty() ? MF_GRAYED : 0), 2, L"全选\tCtrl+A");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (hunks_.empty() ? MF_GRAYED : 0), 3, L"下一处更改\tF7");
  AppendMenuW(m, MF_STRING | (hunks_.empty() ? MF_GRAYED : 0), 4, L"上一处更改\tShift+F7");
  AppendMenuW(m, MF_STRING | (inline_ ? MF_CHECKED : 0) | (W() < kNarrowW ? MF_GRAYED : 0), 5, L"内联视图");
  AppendMenuW(m, MF_STRING | (wrap_ ? MF_CHECKED : 0), 7, L"自动换行\tAlt+Z");
  AppendMenuW(m, MF_STRING | (ignoreSpace_ ? MF_CHECKED : 0), 8,
              (L"忽略空白差异" + (spaceRows_ ? Format(L"（%d 行仅空白不同）", spaceRows_) : wstring())).c_str());
  // actions on the change under the mouse (greyed when the click was not on one)
  HunkAct acts[2];
  int n = HunkSlots(acts);
  if (n) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    for (int i = 0; i < n; i++) {
      bool ok = hunk >= 0 && CanHunk(acts[i]);
      wstring label = HunkLabel(acts[i]) + (acts[i] == kDiscard ? L"..." : L"");
      AppendMenuW(m, MF_STRING | (ok ? 0 : MF_GRAYED), 10 + i, label.c_str());
    }
    // and on the changed lines of the selection (shown while there is one)
    if (HasSelection()) {
      bool any = !PickedLines(false).empty();
      for (int i = 0; i < n; i++) {
        bool ok = any && CanLines(acts[i]);
        wstring label = HunkLabel(acts[i], false, true) + (acts[i] == kDiscard ? L"..." : L"");
        AppendMenuW(m, MF_STRING | (ok ? 0 : MF_GRAYED), 12 + i, label.c_str());
      }
    }
  }
  if (canOpen) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 6, L"在此行打开文件\tEnter");
  }
  if (doc_ && !doc_->diffPath.empty() && !rows_.empty()) AppendMenuW(m, MF_STRING, 9, L"添加审阅批注...\tCtrl+Alt+N");
  std::vector<DiffExtraAction> extra = g_diffExtraActions && doc_ ? g_diffExtraActions(doc_.get()) : std::vector<DiffExtraAction>{};
  if (!extra.empty()) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    for (int i = 0; i < (int)extra.size() && i < 10; i++) AppendMenuW(m, MF_STRING, 20 + i, extra[i].label.c_str());
  }
  POINT p;
  GetCursorPos(&p);
  Doc* doc = doc_.get();
  uint64_t ver = version_;
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  switch (cmd) {
    case 1: Copy(); break;
    case 2: SelectAll(); break;
    case 3: NextChange(1); break;
    case 4: NextChange(-1); break;
    case 5: SetInline(!inline_); break;
    case 6: OpenAtCaret(); break;
    case 9: cmds::Run(L"notes.add"); break;
    case 7: SetWrap(!wrap_); break;
    case 8: SetIgnoreSpace(!ignoreSpace_); break;
    case 10: case 11:
      // the menu loop may have let the comparison refresh: act only on the change that was clicked
      if (doc_.get() == doc && version_ == ver) RunHunk(acts[cmd - 10], hunk);
      else if (g_wb) g_wb->Notify(L"差异已刷新，未执行任何操作。请重新选择更改块。", 1);
      break;
    case 12: case 13:
      if (doc_.get() == doc && version_ == ver) RunLines(acts[cmd - 12]);
      else if (g_wb) g_wb->Notify(L"差异已刷新，未执行任何操作。请重新选择要操作的行。", 1);
      break;
    case 30: case 31: case 32: case 33:
      if (doc_.get() != doc || version_ != ver) g_wb->Notify(L"差异已刷新，未执行任何操作。请重新选择要查找的名称。", 1);
      else if (cmd == 33) ReferencesFrom(at);
      else JumpFrom(at, cmd - 30);
      break;
    default:
      if (cmd >= 20 && cmd < 20 + (int)extra.size() && extra[cmd - 20].run) RunOnUI([fn = extra[cmd - 20].run] { fn(); });
      break;
  }
}

// ---------------------------------------------------------------- painting
void DiffView::PaintHatch(Canvas& c, float x, float y, float w, float h, double absY) {
  // 45° lines anchored to content coordinates (x + absY = k * step) so the pattern scrolls with the rows
  const float step = 7;
  D2D1_COLOR_F col = Alpha(g_theme.fgMuted, g_theme.dark ? 0.16f : 0.20f);
  c.PushClip(x, y, w, h);
  double base = std::fmod(absY, (double)step);
  for (float k = -h - step; k < w + h + step; k += step) {
    float xb = x + k - (float)base;  // at the row's top edge
    c.Line(xb, y, xb - h, y + h, col, 1.f);
  }
  c.PopClip();
}

void DiffView::PaintHeader(Canvas& c) {
  const Theme& t = g_theme;
  float hh = HeaderH();
  c.Fill(0, 0, W(), hh, t.tabActiveBg);
  c.Line(0, hh - 0.5f, W(), hh - 0.5f, t.border);
  auto* f = gfx::Fmt(gfx::Role::UI);
  // buttons (right): previous, next, ignore white space, inline toggle
  float bw = 24, by = (hh - bw) / 2;
  float x = W() - 8 - bw;
  btn_[2] = {x, by, bw, bw};
  btn_[3] = {};
  if (W() >= kSpaceBtnW) btn_[3] = {x -= bw + 2, by, bw, bw};
  btn_[1] = {x - bw - 2, by, bw, bw};
  btn_[0] = {x - 2 * bw - 4, by, bw, bw};
  bool narrow = W() < kNarrowW;
  const wchar_t glyph[4] = {ic::ArrowUp, ic::ArrowDown, inline_ ? ic::Split : ic::ListFlat, kSpaceIcon};
  for (int i = 0; i < 4; i++) {
    if (btn_[i].w <= 0) continue;
    bool disabled = (i < 2 && hunks_.empty()) || (i == 2 && narrow);
    if (i == 3 && ignoreSpace_) c.FillRound(btn_[i].x, btn_[i].y, bw, bw, 4, Alpha(t.accent, 0.35f));  // (as the find bar's)
    else if (hoverBtn_ == i && !disabled) c.FillRound(btn_[i].x, btn_[i].y, bw, bw, 4, t.hover);
    c.Icon(glyph[i], btn_[i].x + bw / 2, btn_[i].y + bw / 2, disabled ? t.fgDisabled : t.fg);
  }
  // counts: "+N −M  ·  2 / 5"
  float rx = btn_[0].x - 10;
  wstring nav = doc_->diffLoading ? L"正在读取…"
                : identical_ ? (spaceRows_ ? L"仅空白不同" : L"无更改")
                : curHunk_ >= 0 ? Format(L"%d / %d", curHunk_ + 1, (int)hunks_.size())
                                : Format(L"%d 处更改", (int)hunks_.size());
  float nw = gfx::TextWidth(nav, f);
  c.Text(nav, rx - nw, 0, nw + 2, hh, t.fgMuted, f);
  rx -= nw + 12;
  if (!identical_) {
    wstring del = Format(L"−%d", removed_), add = Format(L"+%d", added_);
    float dw = gfx::TextWidth(del, f), aw = gfx::TextWidth(add, f);
    c.Text(del, rx - dw, 0, dw + 2, hh, t.gitDeleted, f);
    rx -= dw + 8;
    c.Text(add, rx - aw, 0, aw + 2, hh, t.gitAdded, f);
    rx -= aw + 14;
    // what is not shown as changed, where the labels leave room (the button's tip and the menu say it as well)
    if (spaceRows_) {
      wstring more = Format(L"另有 %d 行仅空白不同", spaceRows_);
      float mw = gfx::TextWidth(more, f), lw = gfx::TextWidth(doc_->diffRightLabel, f) + 24;
      if (inline_) lw = 2 * std::max(lw, gfx::TextWidth(doc_->diffLeftLabel, f) + 24) + 14;  // (each has half of the room)
      if (rx - mw - 14 > (inline_ ? 0 : ColW()) + lw) {
        c.Text(more, rx - mw, 0, mw + 2, hh, t.fgMuted, f);
        rx -= mw + 14;
      }
    }
  }
  // labels: old over the left column, new over the right one (inline: both halves of the free space)
  float mid = inline_ ? std::floor((8 + rx) / 2) : ColW();
  auto label = [&](const wstring& s, float x0, float x1, D2D1_COLOR_F mark) {
    if (x1 - x0 < 30) return;
    c.FillRound(x0, hh / 2 - 7, 3, 14, 1.5f, mark);
    wstring e = Elide(s, x1 - x0 - 10, f);
    c.Text(e, x0 + 9, 0, x1 - x0 - 9, hh, t.fg, f);
  };
  const wstring& left = doc_->diffLeftLabel.empty() ? wstring(L"原始版本") : doc_->diffLeftLabel;
  label(left, 10, mid - 10, t.gitDeleted);
  // the first extra action (local history: "还原此版本") right after the old side's label, when it fits there whole
  // (else it is in the context menu only)
  xbtn_ = {};
  if (g_diffExtraActions) {
    auto extra = g_diffExtraActions(doc_.get());
    if (!extra.empty()) {
      float tw = gfx::TextWidth(extra[0].label, f), w = tw + 18, x = 10 + 9 + gfx::TextWidth(left, f) + 12;
      if (x + w <= mid - 10) {
        xbtn_ = {x, by, w, bw};
        c.FillRound(xbtn_.x, xbtn_.y, w, bw, 4, xhot_ ? t.buttonHover : t.buttonBg);
        c.Text(extra[0].label, xbtn_.x + 9, xbtn_.y, tw + 2, bw, t.buttonFg, f);
      }
    }
  }
  float rx0 = mid + 10;
  if (inline_) {
    c.Icon(ic::ArrowRight, mid, hh / 2, t.fgMuted, gfx::Role::IconSmall);
    rx0 = mid + 14;
  }
  label(doc_->diffRightLabel.empty() ? L"修改后版本" : doc_->diffRightLabel, rx0, std::min(rx, inline_ ? rx : W()), t.gitAdded);
}

void DiffView::PaintOverview(Canvas& c) {
  const Theme& t = g_theme;
  float tx = W() - 14, ty = BodyTop(), th = BodyH();
  vbar_.w = 14;
  vbar_.SetTrack(tx, ty, th);
  vbar_.total = ContentH();
  vbar_.page = th;
  vbar_.pos = scrollY_;
  c.Line(tx + 0.5f, ty, tx + 0.5f, ty + th + HBarH(), Alpha(t.border, 0.6f));
  if (!rows_.empty() && th > 0) {
    double scale = th / ContentH();
    float drawn = ty;  // (a rewritten file has more changes than the bar has pixels)
    for (int k = 0; k < (int)hunks_.size(); k++) {
      auto& h = hunks_[k];
      D2D1_COLOR_F col = h.a0 == h.a1 ? t.gitAdded : h.b0 == h.b1 ? t.gitDeleted : t.gitModified;
      float y0 = ty + (float)(RowY(hunkRows_[k].first) * scale), y1 = ty + (float)(RowY(hunkRows_[k].second) * scale);
      if (y1 - y0 < 2) y1 = y0 + 2;
      if (k != curHunk_ && y1 < drawn + 0.5f) continue;
      drawn = std::max(drawn, y1);
      c.Fill(tx + 3, y0, 8, y1 - y0, Alpha(col, k == curHunk_ ? 1.f : 0.75f));
    }
  }
  vbar_.Paint(c);
}

void DiffView::HBarThumb(float& x, float& w) const {
  float cw = ContentW();
  double view = TextW(), max = MaxScrollX();
  w = std::max(30.f, (float)(cw * view / (view + max)));
  x = max > 0 ? (float)((cw - w) * scrollX_ / max) : 0;
}

void DiffView::PaintHBar(Canvas& c) {
  if (HBarH() <= 0) return;
  float y = BodyTop() + BodyH();
  float x, w;
  HBarThumb(x, w);
  c.Fill(0, y, ContentW(), HBarH(), g_theme.dark ? Alpha(Hex(0x000000), 0.12f) : Alpha(Hex(0x000000), 0.04f));
  c.Fill(x, y + 2, w, HBarH() - 4, (hhot_ || hdrag_) ? g_theme.scrollThumbHover : g_theme.scrollThumb);
}

void DiffView::Paint(Canvas& c) {
  auto t0 = NowMs();
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), Hex(t.edBg));
  if (!doc_ || !fmt_) return;
  frame_++;
  // the language can be set after the texts (compare with clipboard), the theme can change any time
  if ((doc_->lang && doc_->lang->lexer ? doc_->lang : nullptr) != synLang_) StartSyntax(&leftText_, &rightText_);
  EnsurePalette();
  EnsureBrushes(c);
  if (wrap_) {  // the rows in view as they are now (colours came in, the gutter grew)
    const Top at = TopNow();
    if (WrapW() != wrapW_) SizeRows();
    Keep(at);
  }
  PlaceNotes();
  PaintHeader(c);
  if (identical_) {
    float y = HeaderH();
    c.Fill(0, y, W(), BannerH(), Alpha(t.accent, 0.12f));
    c.Line(0, y + BannerH() - 0.5f, W(), y + BannerH() - 0.5f, Alpha(t.border, 0.6f));
    bool loading = doc_->diffLoading;  // (OpenCompareSoon: the texts are being read from a network path)
    c.Icon(loading ? ic::Sync : ic::Info, 20, y + BannerH() / 2, t.accent, gfx::Role::IconSmall);
    wstring msg = loading ? L"正在读取…（网络位置）"
                  : rows_.empty() ? L"两个版本都是空的"
                  : spaceRows_    ? Format(L"两个版本只有空白不同（%d 行），已忽略。点击此处显示差异", spaceRows_)
                  : eolOnly_ ? L"两个版本内容相同（仅行尾序列不同）" : L"两个版本内容相同";
    c.Text(msg, 34, y, W() - 40, BannerH(), t.fg);
  }
  float top = BodyTop(), bh = BodyH(), colW = ColW();
  D2D1_COLOR_F delBg = Hex(t.edDeletedBg), addBg = Hex(t.edAddedBg);
  D2D1_COLOR_F delStrong = Alpha(t.gitDeleted, t.dark ? 0.42f : 0.28f);
  D2D1_COLOR_F addStrong = Alpha(t.gitAdded, t.dark ? 0.40f : 0.32f);
  D2D1_COLOR_F selCol = Hex(HasFocus() ? t.edSelection : t.edSelectionInactive);
  // like the editor's find indicator; the current match opaque with an outline so it stands out without focus
  D2D1_COLOR_F findCol = Hex(t.edFindMatch, t.dark ? 0.55f : 0.6f), curFindCol = Hex(t.edFindMatch);
  D2D1_COLOR_F curFindLine = t.dark ? Hex(0xF5B041) : Hex(0xC2621B);
  float numW = (NumGutterW() - charW_ * 2 - 4) / (inline_ ? 2 : 1);
  ComPtr<ID2D1SolidColorBrush> fg;
  c.rt->CreateSolidColorBrush(Hex(t.edFg), &fg);
  Pos sa, sb;
  SelRange(sa, sb);
  bool hasSel = HasSelection();
  c.PushClip(0, top, ContentW(), bh);
  if (!rows_.empty()) {
    int first = std::max(0, RowAtY(scrollY_));
    int last = std::min((int)rows_.size() - 1, RowAtY(scrollY_ + bh));
    for (int ri = first; ri <= last; ri++) {
      const Row& row = rows_[ri];
      float y = top + (float)(RowY(ri) - scrollY_), rowH = RowH(ri);
      int cols = inline_ ? 1 : 2;
      for (int side = 0; side < cols; side++) {
        float x0 = side * colW, gw = GutterW(side), strip = StripW(side);
        int line = -1, s = 0;
        const std::string_view* text = LineOf(row, side, &line, &s);
        if (!text) {
          PaintHatch(c, x0, y, colW, rowH, RowY(ri));
          continue;
        }
        bool removed = row.kind != Same && s == 0, addedL = row.kind != Same && s == 1;
        if (removed) c.Fill(x0, y, colW, rowH, delBg);
        else if (addedL) c.Fill(x0, y, colW, rowH, addBg);
        if (row.hunk >= 0 && row.hunk == curHunk_) c.Fill(x0, y, 3, rowH, t.accent);
        // line numbers (inline: old and new) and the +/- sign
        auto num = [&](int n, float nx, bool active) {
          if (n < 0) return;
          c.rt->DrawText(std::to_wstring(n + 1).c_str(), (UINT32)std::to_wstring(n + 1).size(), numFmt_.Get(),
                         D2D1::RectF(nx + 4, y, nx + numW - 8, y + lineH_), c.B(Hex(active ? t.edLineNoActive : t.edLineNo)));
        };
        bool caretRow = ri == caret_.row && (inline_ || side == selSide_) && HasFocus();
        if (inline_) {
          if (!PaintNote(c, 0, row.l, x0 + strip, y, numW, rowH)) num(row.l, x0 + strip, caretRow);
          if (!PaintNote(c, 1, row.r, x0 + strip + numW, y, numW, rowH)) num(row.r, x0 + strip + numW, caretRow);
        } else if (!PaintNote(c, side, line, x0 + strip, y, numW, rowH)) {
          num(line, x0 + strip, caretRow);
        }
        if (removed || addedL) {
          const wchar_t* sign = removed ? L"−" : L"+";
          c.rt->DrawText(sign, 1, fmt_.Get(), D2D1::RectF(x0 + gw - charW_ * 2 - 2, y, x0 + gw, y + lineH_),
                         c.B(removed ? t.gitDeleted : t.gitAdded));
        }
        // text area
        float tx = x0 + gw;
        c.PushClip(tx, y, colW - gw, rowH);
        LineLayout* ll = Layout(s, line);
        if (c.rec) c.Said((removed ? L"删除: " : addedL ? L"添加: " : L"") + ll->text, tx, y, colW - gw, rowH);
        if (ll->synStamp != synStamp_) StyleLayout(ll, s, line);
        float ox = tx - (float)scrollX_;
        int pl = -1, pr = -1;  // intra-line pair
        if (!inline_ && row.kind == Mod) pl = row.l, pr = row.r;
        else if (inline_ && row.pair >= 0) pl = s == 0 ? row.l : row.pair, pr = s == 0 ? row.pair : row.r;
        if (pl >= 0 && pr >= 0) {
          const Intra& in = IntraFor(pl, pr);
          for (auto& r : s == 0 ? in.left : in.right) {
            Rects(ll, r.a, r.b, [&](float xa, float xb, float ly) {
              c.Fill(ox + xa, y + ly, std::max(1.f, xb - xa), lineH_, s == 0 ? delStrong : addStrong);
            });
          }
        }
        // find matches (the current one is drawn over the selection, which it normally is)
        int m0 = matches_.empty() ? 0 : MatchAt(ri, side), m1 = m0;
        while (m1 < (int)matches_.size() && matches_[m1].row == ri && matches_[m1].col == side) m1++;
        for (int j = m0; j < m1; j++) {
          const RMatch& m = matches_[j];
          if (j == curMatch_ || m.a >= (int)ll->text.size()) continue;
          Rects(ll, m.a, m.b, [&](float xa, float xb, float ly) { c.Fill(ox + xa, y + ly, std::max(2.f, xb - xa), lineH_, findCol); });
        }
        if (hasSel && (inline_ || side == selSide_) && ri >= sa.row && ri <= sb.row) {
          int ca = ri == sa.row ? sa.col : 0;
          int cb = ri == sb.row ? sb.col : (int)ll->text.size();
          float ex = 0, ey = 0;
          PointOfCol(ll, cb, ex, ey);
          Rects(ll, ca, cb, [&](float xa, float xb, float ly) {
            if (ri != sb.row && ly == ey) xb = std::max(xb, ex) + charW_ * 0.6f;  // the line end is selected too
            if (xb > xa) c.Fill(ox + xa, y + ly, xb - xa, lineH_, selCol);
          });
        }
        if (curMatch_ >= m0 && curMatch_ < m1 && matches_[curMatch_].a < (int)ll->text.size()) {
          const RMatch& m = matches_[curMatch_];
          Rects(ll, m.a, m.b, [&](float xa, float xb, float ly) {
            const float w = std::max(2.f, xb - xa);
            c.Fill(ox + xa, y + ly, w, lineH_, curFindCol);
            c.Stroke(ox + xa + 0.5f, y + ly + 0.5f, w - 1, lineH_ - 1, curFindLine);
          });
        }
        if (link_.row == ri && link_.side == side) {  // (as the editor's: a line just below the baseline)
          Rects(ll, link_.a, link_.b, [&](float xa, float xb, float ly) {
            c.Fill(ox + xa, y + ly + std::round(lineH_ * 0.8f) + 2, xb - xa, 1, Hex(t.synLink));
          });
        }
        if (ll->layout) c.rt->DrawTextLayout({ox + ll->indent, y}, ll->layout.Get(), fg.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        c.PopClip();
      }
    }
    // empty space below the last row: filler-free background
  }
  if (!inline_) c.Line(colW + 0.5f, top, colW + 0.5f, top + bh, t.border);
  // hunk action buttons: on the current change and on the one under the mouse
  if (ActW() > 0) {
    if (curHunk_ >= 0) PaintHunkButtons(c, curHunk_);
    if (hoverHunk_ >= 0 && hoverHunk_ != curHunk_) PaintHunkButtons(c, hoverHunk_);
  }
  c.PopClip();
  PaintHBar(c);
  PaintOverview(c);
  // keep the layout cache to roughly what is on screen
  if (layouts_.size() > 400) {
    for (auto it = layouts_.begin(); it != layouts_.end();) {
      if (it->second.used != frame_) it = layouts_.erase(it);
      else ++it;
    }
  }
  paintMs_ = (int)(NowMs() - t0);
}

// ---------------------------------------------------------------- input
HCURSOR DiffView::CursorAt(float x, float y) {
  if (spaceRows_ && identical_ && y >= HeaderH() && y < BodyTop()) return LoadCursor(nullptr, IDC_HAND);
  if (vbar_.Hit(x, y) || y < BodyTop() || y >= BodyTop() + BodyH()) return LoadCursor(nullptr, IDC_ARROW);
  int k, slot;
  if (HitHunkBtn(x, y, k, slot) || link_.row >= 0) return LoadCursor(nullptr, IDC_HAND);
  int side = inline_ || x < ColW() ? 0 : 1;
  float colX = inline_ ? x : x - side * ColW();
  return LoadCursor(nullptr, colX >= GutterW(side) && x < ContentW() ? IDC_IBEAM : IDC_ARROW);
}

void DiffView::MouseDown(float x, float y, int b, unsigned mods, bool dbl) {
  Focus();
  HideTip();
  HideHover();
  if (!doc_) return;
  if (b == 0 && mods == MOD_CTRL_) {
    if (dbl) return;  // (the first click went somewhere)
    ProbeLink(x, y);
    if (At at = link_; at.row >= 0) {
      ClearHover();
      selSide_ = at.side;
      anchor_ = caret_ = {at.row, at.a};
      SetCurHunkFromRow(at.row);
      Changed();
      JumpFrom(at, 0);
      return;
    }
  }
  if (b == 1) {
    ClearHover();
    At at;
    // the caret goes to the click, unless something is selected (the menu has actions on that)
    if (AtPoint(x, y, at) && !HasSelection()) {
      selSide_ = at.side;
      anchor_ = caret_ = {at.row, at.col16};
      Invalidate();
      Changed();
    }
    // the menu's hunk actions apply to the change under the mouse: make it the current one first
    int k = y >= BodyTop() && x < ContentW() ? HunkAtY(y) : -1;
    if (k >= 0 && k != curHunk_) {
      curHunk_ = k;
      Invalidate();
      Changed();
    }
    ShowMenu(k, at);
    return;
  }
  if (b != 0) return;
  if (int k, slot; HitHunkBtn(x, y, k, slot)) {
    HunkAct acts[2];
    HunkSlots(acts);
    curHunk_ = k;
    Invalidate();
    Changed();
    if (SelectionPicks(k)) RunLines(acts[slot]);  // the selected lines (the buttons say so)
    else RunHunk(acts[slot], k);
    return;
  }
  if (y < HeaderH()) {
    if (xbtn_.w > 0 && x >= xbtn_.x && x < xbtn_.x + xbtn_.w && y >= xbtn_.y && y < xbtn_.y + xbtn_.h) {
      xhot_ = false;
      Invalidate();
      return RunExtra(0);
    }
    for (int i = 0; i < 4; i++) {
      auto& r = btn_[i];
      if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) {
        if (i == 0) NextChange(-1);
        else if (i == 1) NextChange(1);
        else if (i == 3) return SetIgnoreSpace(!ignoreSpace_);
        else if (W() >= kNarrowW) SetInline(!inline_);
      }
    }
    return;
  }
  if (y < BodyTop() && identical_ && spaceRows_) return SetIgnoreSpace(false);  // (the banner says so)
  if (NoteClick(x, y)) return;
  if (vbar_.Down(x, y)) {
    ScrollToY(vbar_.pos);
    Capture(true);
    Invalidate();
    return;
  }
  float hy = BodyTop() + BodyH();
  if (HBarH() > 0 && y >= hy && y < hy + HBarH() && x < ContentW()) {
    float tx, tw;
    HBarThumb(tx, tw);
    if (x >= tx && x < tx + tw) {
      hdrag_ = true;
      hdragX_ = x;
      hdragPos_ = scrollX_;
      Capture(true);
    } else {
      ScrollToX(scrollX_ + (x < tx ? -1 : 1) * TextW() * 0.8);
    }
    Invalidate();
    return;
  }
  if (y < BodyTop() || x >= ContentW()) return;
  int side;
  Pos p;
  if (!HitTest(x, y, side, p)) return;
  float colX = inline_ ? x : x - side * ColW();
  SetCurHunkFromRow(p.row);
  if (dbl) {
    // double-click on the new version opens the file at that line; elsewhere it selects a word
    if ((side == 1 || inline_) && doc_->diffPath.size() && IsFile(doc_->diffPath)) {
      caret_ = anchor_ = p;
      selSide_ = side;
      OpenAtCaret();
      return;
    }
    SelectWord(p.row, side, p.col);
    return;
  }
  if (colX < GutterW(side)) {  // line number: select the whole line
    selSide_ = side;
    anchor_ = {p.row, 0};
    caret_ = {p.row, RowLen(p.row, side)};
  } else if ((mods & MOD_SHIFT_) && side == selSide_) {
    caret_ = p;
  } else {
    selSide_ = side;
    anchor_ = caret_ = p;
  }
  selecting_ = true;
  lastX_ = x, lastY_ = y;
  Capture(true);
  Invalidate();
  Changed();
}

void DiffView::MouseMove(float x, float y, unsigned mods) {
  lastX_ = x, lastY_ = y;
  HoverMove(x, y, mods);
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      if (vbar_.pos >= vbar_.Max() - 0.5) Place(0, 0, true);  // (the end, however tall the rows there turn out)
      else ScrollToY(vbar_.pos);
    }
    return;
  }
  if (hdrag_) {
    float tx, tw;
    HBarThumb(tx, tw);
    double range = ContentW() - tw;
    if (range > 0) ScrollToX(hdragPos_ + (x - hdragX_) * MaxScrollX() / range);
    return;
  }
  bool h = vbar_.Hit(x, y);
  if (h != vbar_.hot) {
    vbar_.hot = h;
    Invalidate();
  }
  float hy = BodyTop() + BodyH();
  bool hh = HBarH() > 0 && y >= hy && y < hy + HBarH() && x < ContentW();
  if (hh != hhot_) {
    hhot_ = hh;
    Invalidate();
  }
  int hb = -1;
  if (y < HeaderH())
    for (int i = 0; i < 4; i++)
      if (x >= btn_[i].x && x < btn_[i].x + btn_[i].w && y >= btn_[i].y && y < btn_[i].y + btn_[i].h) hb = i;
  bool xh = xbtn_.w > 0 && y < HeaderH() && x >= xbtn_.x && x < xbtn_.x + xbtn_.w && y >= xbtn_.y && y < xbtn_.y + xbtn_.h;
  if (xh != xhot_) {
    xhot_ = xh;
    Invalidate();
    auto extra = xh && g_diffExtraActions && doc_ ? g_diffExtraActions(doc_.get()) : std::vector<DiffExtraAction>{};
    if (!extra.empty() && !extra[0].tip.empty()) ShowTip(hwnd, extra[0].tip);
    else if (hb < 0) HideTip();
  }
  if (hb != hoverBtn_) {
    hoverBtn_ = hb;
    Invalidate();
    static const wchar_t* tips[] = {L"上一处更改 (Shift+F7)", L"下一处更改 (F7)", nullptr};
    if (hb == 3) {
      ShowTip(hwnd, !ignoreSpace_ ? wstring(L"忽略空白差异") : spaceRows_ ? Format(L"显示空白差异（已忽略：%d 行仅空白不同）", spaceRows_) : wstring(L"显示空白差异（没有仅空白不同的行）"));
    } else if (hb == 2) {
      ShowTip(hwnd, W() < kNarrowW ? L"窗口较窄，已自动使用内联视图" : inline_ ? L"并排显示" : L"内联显示");
    } else if (hb >= 0) {
      ShowTip(hwnd, tips[hb]);
    } else {
      HideTip();
    }
  }
  NoteHover(x, y);
  // hunk under the mouse (shows its action buttons) and the action button under it
  if (!selecting_ && !vbar_.dragging) {
    int hk = y >= BodyTop() && y < BodyTop() + BodyH() && x < ContentW() ? HunkAtY(y) : -1;
    int bk = -1, slot = -1;
    if (!HitHunkBtn(x, y, bk, slot)) slot = -1;
    else hk = bk;  // a button can stick out of its row slightly
    if (hk != hoverHunk_ || slot != hoverAct_) {
      bool tip = slot != hoverAct_ || (slot >= 0 && hk != hoverHunk_);
      hoverHunk_ = hk;
      hoverAct_ = slot;
      Invalidate();
      if (tip) {
        HunkAct acts[2];
        HunkSlots(acts);
        if (slot >= 0)
          ShowTip(hwnd, HunkLabel(acts[slot], true, SelectionPicks(hk)) + (hunkBusy_ ? L"（正在处理上一个操作）" : L""));
        else if (hb < 0) HideTip();
      }
    }
  }
  if (selecting_ && Captured()) {
    bool outside = y < BodyTop() || y >= BodyTop() + BodyH();
    if (outside) SetTimer(hwnd, TIMER_AUTOSCROLL, 30, nullptr);
    else KillTimer(hwnd, TIMER_AUTOSCROLL);
    int side;
    Pos p;
    if (HitTest(x, std::clamp(y, BodyTop(), BodyTop() + BodyH() - 1), side, p, true)) {
      if (p.row != caret_.row || p.col != caret_.col) {
        caret_ = p;
        Invalidate();
        Changed();
      }
    }
  }
}

void DiffView::Timer(UINT_PTR id) {
  if (id == TIMER_HOVER) {
    KillTimer(hwnd, id);
    if (At at; HoverStill() && AtPoint(hoverX_, hoverY_, at)) AskTip(at);
    return;
  }
  if (id != TIMER_AUTOSCROLL) return;
  if (!selecting_ || !Captured()) {
    KillTimer(hwnd, TIMER_AUTOSCROLL);
    return;
  }
  float top = BodyTop(), bottom = top + BodyH();
  float d = lastY_ < top ? lastY_ - top : lastY_ > bottom ? lastY_ - bottom : 0;
  if (d == 0) return;
  ScrollToY(scrollY_ + std::clamp(d, -lineH_ * 4, lineH_ * 4));
  MouseMove(lastX_, lastY_, 0);
}

void DiffView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  hdrag_ = false;
  selecting_ = false;
  KillTimer(hwnd, TIMER_AUTOSCROLL);
  Capture(false);
  Invalidate();
}

void DiffView::MouseLeave() {
  ClearHover();
  NoteHover(-1, -1);
  hoverX_ = hoverY_ = -1;
  if (hoverBtn_ >= 0 || vbar_.hot || hhot_ || hoverHunk_ >= 0 || hoverAct_ >= 0 || xhot_) {
    hoverBtn_ = hoverHunk_ = hoverAct_ = -1;
    vbar_.hot = hhot_ = xhot_ = false;
    HideTip();
    Invalidate();
  }
}

void DiffView::Wheel(float n, bool horizontal, unsigned mods) {
  if (!doc_) return;
  if (mods & MOD_CTRL_) {
    g_wb->ApplyZoom(n > 0 ? 1 : -1);
    return;
  }
  if (horizontal) ScrollToX(scrollX_ - n * charW_ * 8);
  else ScrollToY(scrollY_ - n * 3 * lineH_);
  if (hoverHunk_ >= 0) MouseMove(lastX_, lastY_, 0);  // the rows moved under the mouse
}

bool DiffView::KeyDown(UINT vk, unsigned mods) {
  bool ctrl = mods & MOD_CTRL_, shift = mods & MOD_SHIFT_, alt = mods & MOD_ALT_;
  if (vk == VK_CONTROL && mods == MOD_CTRL_ && hot_ && !selecting_) ProbeLink(lastX_, lastY_);
  else if (vk != VK_CONTROL) ClearHover();
  double page = std::max(1, VisibleRows() - 1) * (double)lineH_;
  switch (vk) {
    case VK_UP: ScrollToY(scrollY_ - lineH_); return true;
    case VK_DOWN: ScrollToY(scrollY_ + lineH_); return true;
    case VK_PRIOR: ScrollToY(scrollY_ - page); return true;
    case VK_NEXT: ScrollToY(scrollY_ + page); return true;
    case VK_LEFT: ScrollToX(scrollX_ - charW_ * 4); return true;
    case VK_RIGHT: ScrollToX(scrollX_ + charW_ * 4); return true;
    case VK_HOME:
      if (ctrl) ScrollToY(0);
      ScrollToX(0);
      return true;
    case VK_END:
      if (ctrl) Place(0, 0, true);
      else ScrollToX(MaxScrollX());
      return true;
    case VK_F7: NextChange(shift ? -1 : 1); return true;
    case VK_F5:
      if (alt) {
        NextChange(shift ? -1 : 1);
        return true;
      }
      return false;
    case VK_RETURN: return OpenAtCaret();
    case VK_ESCAPE:
      if (HasSelection()) {
        anchor_ = caret_;
        Invalidate();
        Changed();
        return true;
      }
      return false;
    case 'C': case VK_INSERT:
      if (ctrl && !alt) {
        Copy();
        return true;
      }
      return false;
    case 'A':
      if (ctrl && !alt) {
        SelectAll();
        return true;
      }
      return false;
  }
  return false;
}

void DiffView::FocusChanged(bool f) {
  if (f && onFocus) onFocus();
  if (!f) ClearHover();
  Invalidate();
}

// ---------------------------------------------------------------- hunk actions
void DiffView::ClassifyDoc() {
  gitKind_ = 0;
  untracked_ = false;
  // by key: OpenDiff sets diffGit only after the comparison is first shown
  if (!doc_ || !doc_->sideBySide || doc_->diffPath.empty()) return;
  if (doc_->diffKey.rfind(L"git:w:", 0) == 0) gitKind_ = 1;
  else if (doc_->diffKey.rfind(L"git:s:", 0) == 0) gitKind_ = 2;
  if (gitKind_ == 1) {
    auto st = git::RepoFor(doc_->diffPath);
    for (auto& c : st->changes)
      if (c.x == L'?' && IEq(c.path, doc_->diffPath)) untracked_ = true;
  }
}

int DiffView::HunkSlots(HunkAct* out) const {
  if (gitKind_ == 1) {
    out[0] = kStage;
    if (untracked_) return 1;  // nothing in the index to go back to
    out[1] = kDiscard;
    return 2;
  }
  if (gitKind_ == 2) {
    out[0] = kUnstage;
    return 1;
  }
  return 0;
}

bool DiffView::CanHunk(HunkAct a) const {
  if (!doc_ || hunkBusy_ || doc_->diffVersion != version_ || curHunk_ < 0 || curHunk_ >= (int)hunks_.size()) return false;
  HunkAct acts[2];
  int n = HunkSlots(acts);
  return std::find(acts, acts + n, a) != acts + n;
}

bool DiffView::CanStageHunk() const { return CanHunk(kStage); }
bool DiffView::CanUnstageHunk() const { return CanHunk(kUnstage); }
bool DiffView::CanDiscardHunk() const { return CanHunk(kDiscard); }
void DiffView::StageHunk() {
  if (CanHunk(kStage)) RunHunk(kStage, curHunk_);
}
void DiffView::UnstageHunk() {
  if (CanHunk(kUnstage)) RunHunk(kUnstage, curHunk_);
}
void DiffView::DiscardHunk() {
  if (CanHunk(kDiscard)) RunHunk(kDiscard, curHunk_);
}

wstring DiffView::HunkLabel(HunkAct a, bool tip, bool lines) const {
  if (lines) switch (a) {
      case kStage: return L"暂存选中的行";
      case kUnstage: return L"取消暂存选中的行";
      case kDiscard: return tip ? L"丢弃选中的行（还原为暂存区中的版本）" : L"丢弃选中的行";
    }
  switch (a) {
    case kStage: return tip && untracked_ ? L"暂存此更改块（未跟踪的文件：暂存整个文件）" : L"暂存此更改块";
    case kUnstage: return L"取消暂存此更改块";
    case kDiscard: return tip ? L"丢弃此更改块（还原为暂存区中的版本）" : L"丢弃此更改块";
  }
  return {};
}

bool DiffView::RowUnder(float y, int& row) const {
  if (y < BodyTop() || y >= BodyTop() + BodyH()) return false;
  row = RowAtY(y - BodyTop() + scrollY_);
  return row >= 0 && row < (int)rows_.size();
}

int DiffView::HunkAtY(float y) const {
  if (rows_.empty()) return -1;
  int row = RowAtY(y - BodyTop() + scrollY_);
  return row >= 0 && row < (int)rows_.size() ? rows_[row].hunk : -1;
}

bool DiffView::HunkBtnRect(int k, int slot, float& x, float& y, float& w, float& h) const {
  if (k < 0 || k >= (int)hunkRows_.size() || ActW() <= 0) return false;
  w = BtnW(), h = BtnH();
  float rowY = BodyTop() + (float)(RowY(hunkRows_[k].first) - scrollY_);
  x = (inline_ ? 0 : ColW()) + 6 + slot * (w + 2);
  y = rowY + std::floor((lineH_ - h) / 2);
  return true;
}

bool DiffView::HitHunkBtn(float x, float y, int& k, int& slot) const {
  if (y < BodyTop() || y >= BodyTop() + BodyH() || x >= ContentW() || ActW() <= 0) return false;
  HunkAct acts[2];
  int n = HunkSlots(acts);
  for (int cand : {HunkAtY(y), hoverHunk_, curHunk_}) {
    for (int i = 0; i < n; i++) {
      float bx, by, bw, bh;
      if (HunkBtnRect(cand, i, bx, by, bw, bh) && x >= bx && x < bx + bw && y >= by && y < by + bh) {
        k = cand, slot = i;
        return true;
      }
    }
  }
  return false;
}

void DiffView::PaintHunkButtons(Canvas& c, int k) {
  const Theme& t = g_theme;
  HunkAct acts[2];
  int n = HunkSlots(acts);
  float x, y, w, h;
  if (!n || !iconFmt_ || !HunkBtnRect(k, 0, x, y, w, h)) return;
  if (y + h < BodyTop() || y > BodyTop() + BodyH()) return;
  float tw = n * w + (n - 1) * 2;
  // a small toolbar, opaque so it reads the same over tinted, hatched and plain rows
  c.FillRound(x - 2, y - 1, tw + 4, h + 2, 4, Hex(t.edBg));
  // acting on the selected lines: outlined and tinted in the accent colour (the tooltip says so)
  bool lines = SelectionPicks(k);
  c.StrokeRound(x - 1.5f, y - 0.5f, tw + 3, h + 1, 4, lines ? t.accent : Alpha(t.border, k == curHunk_ ? 1.f : 0.75f));
  for (int i = 0; i < n; i++) {
    float bx = x + i * (w + 2);
    bool hot = k == hoverHunk_ && i == hoverAct_ && !hunkBusy_;
    if (hot) c.FillRound(bx, y, w, h, 3, t.hover);
    D2D1_COLOR_F col = hunkBusy_ ? t.fgDisabled
                       : hot     ? (acts[i] == kDiscard ? t.gitDeleted : t.fg)
                       : lines   ? t.accent
                                 : t.fgMuted;
    wchar_t g = acts[i] == kStage ? ic::Add : acts[i] == kUnstage ? ic::Remove : ic::Discard;
    c.rt->DrawText(&g, 1, iconFmt_.Get(), D2D1::RectF(bx, y, bx + w, y + h), c.B(col));
  }
}

// The confirmation's last line: whether what the file holds now can be brought back (the writer keeps it in local
// history first, lhist::Snapshot "prediscard": text files up to [history] maxFileKB, while a folder is open, and only
// files in that folder outside the directories it leaves out (.git, node_modules...): a repository's file outside the
// open folder (a subfolder of the repository is open) is not kept).
static wstring DiscardRecovery(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA fa;
  uint64_t limit = (uint64_t)std::clamp(settings::GetInt(L"history", L"maxFileKB", 4096), 1, 65536) * 1024;
  const wstring& root = g_wb->root;
  bool kept = lhist::Enabled() && !root.empty() && PathUnder(path, root) && !IEq(path, root) &&
              GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) &&
              ((uint64_t)fa.nFileSizeHigh << 32 | fa.nFileSizeLow) <= limit;
  if (kept)
    for (auto& part : Split(PathRel(path, root), L'\\'))
      if (fileindex::IsSkippedDir(part)) kept = false;
  if (kept) return L"丢弃前的文件内容会先保存到本地历史，可以找回：在资源管理器中右键该文件 → 查看本地历史。";
  return L"此操作无法撤销。";
}

void DiffView::RunHunk(HunkAct a, int k) {
  if (!doc_ || !g_wb) return;
  if (hunkBusy_) return g_wb->Notify(L"上一个更改块操作仍在进行，请稍候。");
  HunkAct acts[2];
  int n = HunkSlots(acts);
  if (std::find(acts, acts + n, a) == acts + n) return;
  if (doc_->diffVersion != version_) {
    Refresh();
    return g_wb->Notify(L"差异已刷新，未执行任何操作。请重新选择更改块。", 1);
  }
  if (k < 0 || k >= (int)hunks_.size()) return;
  hunk::Request q;
  q.op = a == kStage ? hunk::Op::Stage : a == kUnstage ? hunk::Op::Unstage : hunk::Op::Discard;
  q.path = doc_->diffPath;
  q.from = doc_->diffFrom;
  auto st = git::RepoFor(q.path);
  if (!st->repo) return g_wb->Notify(L"找不到此文件所在的 Git 仓库。", 2);
  q.top = st->top;
  q.left = leftText_;
  q.right = rightText_;
  const linediff::Hunk h = hunks_[k];
  q.a0 = h.a0, q.a1 = h.a1, q.b0 = h.b0, q.b1 = h.b1;
  Doc* doc = doc_.get();
  uint64_t ver = version_;
  wstring path = q.path;
  auto alive = alive_;
  if (a == kDiscard) {
    // never write under unsaved edits: the comparison shows the file on disk, not the buffer
    auto dirty = [path] {
      DocPtr d = g_wb->FindDoc(path);
      if (!d || !d->dirty) return false;
      g_wb->Notify(L"\"" + d->title + L"\" 在编辑器中有未保存的更改。请先保存或撤销这些更改，再丢弃更改块。", 1);
      return true;
    };
    if (dirty()) return;
    auto lines = [](int a0, int a1) { return a1 - a0 == 1 ? Format(L"第 %d 行", a0 + 1) : Format(L"第 %d-%d 行", a0 + 1, a1); };
    wstring desc = h.a0 == h.a1   ? L"新增的" + lines(h.b0, h.b1) + L"将被删除。"
                   : h.b0 == h.b1 ? Format(L"被删除的 %d 行将被恢复。", h.a1 - h.a0)
                                  : lines(h.b0, h.b1) + L"将还原为暂存区中的版本。";
    int r = g_wb->Ask(L"确定要丢弃此更改块吗？\n\n" + PathName(path) + L"：" + desc + L"\n\n" + DiscardRecovery(path),
                      MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2);
    if (!*alive || r != IDOK) return;
    // the dialog ran a message loop: the comparison may have been refreshed or closed meanwhile
    if (doc_.get() != doc || version_ != ver || !doc_ || doc_->diffVersion != version_ || hunkBusy_)
      return g_wb->Notify(L"差异在确认期间已更改，未执行任何操作。请重新选择更改块。", 1);
    if (dirty()) return;
  }
  StartHunkOp(a, std::move(q), h.b0);
}

void DiffView::StartHunkOp(HunkAct a, hunk::Request q, int oldB0) {
  hunkBusy_ = true;
  Invalidate();
  Doc* doc = doc_.get();
  wstring path = q.path;
  auto alive = alive_;
  StartJob([q = std::move(q), alive, this, a, path, doc, oldB0] {
    auto res = std::make_shared<hunk::Result>(hunk::Apply(q));
    RunOnUI([res, alive, this, a, path, doc, oldB0] {
      if (*alive) return HunkFinished(a, path, doc, oldB0, *res);
      // the view is gone: nothing is written (a discard needs it to re-check), but the index may have changed
      if (res->status == hunk::Result::Ok && !res->writeFile && g_wb) {
        g_wb->RefreshCompares(nullptr);
        git::Refresh(g_wb->root);
      }
    });
  }, [alive, this, a, path, doc, oldB0] {
    hunk::Result res;
    res.status = hunk::Result::Failed, res.message = L"操作失败: 内存不足";
    if (*alive) HunkFinished(a, path, doc, oldB0, res);
  });
}

// ---------------------------------------------------------------- selected lines
std::vector<hunk::Block> DiffView::PickedLines(bool caret) const {
  std::vector<hunk::Block> out;
  if (rows_.empty() || hunks_.empty()) return out;
  int last = (int)rows_.size() - 1, r0, r1;
  if (HasSelection()) {
    Pos a, b;
    SelRange(a, b);
    r0 = a.row, r1 = b.row;
    if (r1 > r0 && b.col == 0) r1--;  // ends at the start of a row: that row is not selected
  } else if (caret) {
    r0 = r1 = caret_.row;
  } else {
    return out;
  }
  r0 = std::clamp(r0, 0, last), r1 = std::clamp(r1, 0, last);
  // the lines of the selected rows, per change block (a side-by-side row holds a line of each side)
  std::map<int, std::pair<std::unordered_set<int>, std::unordered_set<int>>> picked;
  for (int i = r0; i <= r1; i++) {
    const Row& row = rows_[i];
    if (row.hunk < 0 || row.hunk >= (int)hunks_.size()) continue;
    auto& p = picked[row.hunk];
    if (row.l >= 0) p.first.insert(row.l);
    if (row.r >= 0) p.second.insert(row.r);
  }
  for (auto& [k, p] : picked) {
    const linediff::Hunk& h = hunks_[k];
    hunk::Block b;
    b.a0 = h.a0, b.a1 = h.a1, b.b0 = h.b0, b.b1 = h.b1;
    for (auto& [l, r] : align_[k]) b.rows.push_back({l, r, l >= 0 && p.first.count(l) > 0, r >= 0 && p.second.count(r) > 0});
    out.push_back(std::move(b));
  }
  return out;
}

bool DiffView::SelectionPicks(int k) const {
  if (!HasSelection() || k < 0 || k >= (int)hunkRows_.size()) return false;
  Pos a, b;
  SelRange(a, b);
  int r1 = b.row > a.row && b.col == 0 ? b.row - 1 : b.row;
  return a.row < hunkRows_[k].second && r1 >= hunkRows_[k].first;
}

bool DiffView::CanLines(HunkAct a) const {
  if (!doc_ || hunkBusy_ || doc_->diffVersion != version_ || hunks_.empty()) return false;
  HunkAct acts[2];
  int n = HunkSlots(acts);
  return std::find(acts, acts + n, a) != acts + n;
}

void DiffView::RunLines(HunkAct a) {
  if (!doc_ || !g_wb) return;
  if (hunkBusy_) return g_wb->Notify(L"上一个更改块操作仍在进行，请稍候。");
  HunkAct acts[2];
  int n = HunkSlots(acts);
  if (std::find(acts, acts + n, a) == acts + n) return;
  if (doc_->diffVersion != version_) {
    Refresh();
    return g_wb->Notify(L"差异已刷新，未执行任何操作。请重新选择要操作的行。", 1);
  }
  std::vector<hunk::Block> picked = PickedLines(true);
  if (picked.empty()) return g_wb->Notify(HasSelection() ? L"选中的内容里没有更改。" : L"光标所在行没有更改。");
  // a whole change block: exactly the block action
  if (picked.size() == 1 && hunk::AllPicked(picked))
    for (int k = 0; k < (int)hunks_.size(); k++)
      if (hunks_[k].a0 == picked[0].a0 && hunks_[k].b0 == picked[0].b0) return RunHunk(a, k);
  hunk::Request q;
  q.op = a == kStage ? hunk::Op::Stage : a == kUnstage ? hunk::Op::Unstage : hunk::Op::Discard;
  q.path = doc_->diffPath;
  q.from = doc_->diffFrom;
  auto st = git::RepoFor(q.path);
  if (!st->repo) return g_wb->Notify(L"找不到此文件所在的 Git 仓库。", 2);
  q.top = st->top;
  q.left = leftText_;
  q.right = rightText_;
  int oldB0 = picked[0].b0;
  q.lines = std::move(picked);
  if (a == kDiscard) {
    Doc* doc = doc_.get();
    uint64_t ver = version_;
    wstring path = q.path;
    auto alive = alive_;
    auto dirty = [path] {
      DocPtr d = g_wb->FindDoc(path);
      if (!d || !d->dirty) return false;
      g_wb->Notify(L"\"" + d->title + L"\" 在编辑器中有未保存的更改。请先保存或撤销这些更改，再丢弃选中的行。", 1);
      return true;
    };
    if (dirty()) return;
    int del = 0, put = 0;  // added lines removed, removed lines put back
    for (auto& b : q.lines)
      for (auto& r : b.rows) del += r.r >= 0 && r.selR, put += r.l >= 0 && r.selL;
    wstring desc = del && put ? Format(L"将删除 %d 行新增的内容，并恢复 %d 行被删除的内容。", del, put)
                   : del      ? Format(L"将删除 %d 行新增的内容。", del)
                              : Format(L"将恢复 %d 行被删除的内容。", put);
    int r = g_wb->Ask(L"确定要丢弃选中的行吗？\n\n" + PathName(path) + L"：" + desc + L"\n\n" + DiscardRecovery(path),
                      MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2);
    if (!*alive || r != IDOK) return;
    // the dialog ran a message loop: the comparison may have been refreshed or closed meanwhile
    if (doc_.get() != doc || version_ != ver || !doc_ || doc_->diffVersion != version_ || hunkBusy_)
      return g_wb->Notify(L"差异在确认期间已更改，未执行任何操作。请重新选择要操作的行。", 1);
    if (dirty()) return;
  }
  StartHunkOp(a, std::move(q), oldB0);
}

void DiffView::HunkFinished(HunkAct a, const wstring& path, Doc* doc, int oldB0, hunk::Result& res) {
  hunkBusy_ = false;
  if (res.status == hunk::Result::Ok && res.writeFile) {
    // re-checked here, on the UI thread, right before writing
    DocPtr d = g_wb->FindDoc(path);
    string now;
    if (d && d->dirty) {
      res.status = hunk::Result::Failed;
      res.message = L"\"" + d->title + L"\" 在编辑器中有未保存的更改，未丢弃更改块。";
    } else if (!ReadAll(path, now, (64ull << 20) + 1) || now != res.expect) {
      res.status = hunk::Result::Stale;
      res.message = L"文件在显示差异之后已被更改，未执行任何操作。差异已刷新，请重新检查后再试。";
    } else {
      wstring err;
      lhist::Snapshot(path, now, "prediscard");  // (local history: what the file held before)
      if (!WriteAtomic(path, res.bytes, &err)) {
        res.status = hunk::Result::Failed;
        res.message = L"无法写入 " + path + L": " + err;
      } else if (d) {
        g_wb->ReloadIfChanged(d.get());
      }
    }
  }
  if (res.status == hunk::Result::Ok) pendingDoc_ = doc, pendingB0_ = oldB0;
  g_wb->RefreshCompares(nullptr);
  if (a == kDiscard) g_wb->RefreshCompares(&path);
  pendingDoc_ = nullptr;
  git::Refresh(g_wb->root);
  if (res.status != hunk::Result::Ok) g_wb->Notify(res.message, res.status == hunk::Result::Stale ? 1 : 2);
  Invalidate();
  Changed();
}

// ---------------------------------------------------------------- find
// Character classes for whole-word matching, as Scintilla decides word starts / ends: space, word, punctuation.
static int FindCls(wchar_t c) {
  if (c == L' ' || c == L'\t') return 0;
  if (c == L'_' || (c < 128 && iswalnum(c)) || (c >= 128 && IsCharAlphaNumericW(c))) return 1;
  if (c >= 0x2E80) return 1;  // CJK and beyond: word characters (Unicode categories in the editor)
  return 2;
}

void DiffView::SearchTexts() {
  auto t0 = NowMs();
  for (int s = 0; s < 2; s++) fm_[s].clear(), fmIdx_[s].clear();
  findCapped_ = findBad_ = false;
  const FindOpts& o = findOpts_;
  if (o.text.empty()) return;
  // like the editor (Scintilla's C++11 regex): ECMAScript, line by line; whole word applies to plain text only
  std::optional<std::wregex> re;
  if (o.regex) {
    try {
      auto f = std::regex_constants::ECMAScript;
      if (!o.matchCase) f |= std::regex_constants::icase;
      re.emplace(o.text, f);
    } catch (const std::exception&) {
      findBad_ = true;
      return;
    }
  }
  wstring needle = o.matchCase || o.regex ? o.text : Lower(o.text);
  string needle8 = o.matchCase && !o.regex ? Narrow(o.text) : string();
  int total = 0;
  wstring w;
  for (int s = 0; s < 2 && !findCapped_; s++) {
    const auto& lines = s ? R_ : L_;
    auto& out = fm_[s];
    for (int li = 0; li < (int)lines.size(); li++) {
      if ((li & 63) == 0 && NowMs() - t0 > kFindBudgetMs) {
        findCapped_ = true;
        break;
      }
      std::string_view l = lines[li];
      if (!needle8.empty() && l.find(needle8) == std::string_view::npos) continue;  // cheap rejection
      w = Widen(l);
      if (re) {
        if (w.size() > 200000) continue;  // (std::regex recursion on huge lines)
        try {
          size_t pos = 0;
          std::wsmatch m;
          while (pos <= w.size()) {
            auto flags = pos > 0 ? std::regex_constants::match_prev_avail : std::regex_constants::match_default;
            if (!std::regex_search(w.cbegin() + pos, w.cend(), m, *re, flags)) break;
            int a = (int)(pos + m.position(0)), b = a + (int)m.length(0);
            if (b > a) {
              out.push_back({li, a, b});
              total++;
              pos = b;
            } else {
              pos = a + 1;  // empty matches are not shown
            }
            if (total >= kMaxMatches) break;
          }
        } catch (const std::exception&) {  // too complex for this line
        }
      } else {
        if (!o.matchCase) CharLowerBuffW(w.data(), (DWORD)w.size());
        size_t pos = 0;
        while ((pos = w.find(needle, pos)) != wstring::npos) {
          size_t e = pos + needle.size();
          if (o.word) {
            bool startOk = FindCls(w[pos]) != 0 && (pos == 0 || FindCls(w[pos - 1]) != FindCls(w[pos]));
            bool endOk = FindCls(w[e - 1]) != 0 && (e == w.size() || FindCls(w[e]) != FindCls(w[e - 1]));
            if (!startOk || !endOk) {
              pos++;
              continue;
            }
          }
          out.push_back({li, (int)pos, (int)e});
          total++;
          pos = e;
          if (total >= kMaxMatches) break;
        }
      }
      if (total >= kMaxMatches) {
        findCapped_ = true;
        break;
      }
    }
  }
  for (int s = 0; s < 2; s++) {
    int n = (int)(s ? R_ : L_).size();
    auto& idx = fmIdx_[s];
    idx.assign(n + 1, 0);
    size_t k = 0;
    for (int li = 0; li <= n; li++) {
      while (k < fm_[s].size() && fm_[s][k].line < li) k++;
      idx[li] = (int)k;
    }
  }
  findMs_ = (int)(NowMs() - t0);
}

void DiffView::BuildMatchRows() {
  matches_.clear();
  curMatch_ = -1;
  if (fm_[0].empty() && fm_[1].empty()) return;
  int cols = inline_ ? 1 : 2;
  for (int ri = 0; ri < (int)rows_.size(); ri++) {
    for (int col = 0; col < cols; col++) {
      int line, s;
      if (!LineOf(rows_[ri], col, &line, &s) || line + 1 >= (int)fmIdx_[s].size()) continue;
      for (int k = fmIdx_[s][line]; k < fmIdx_[s][line + 1]; k++) matches_.push_back({ri, col, fm_[s][k].a, fm_[s][k].b});
    }
  }
}

int DiffView::MatchAt(int row, int col) const {
  int64_t key = MatchKey(row, col, 0);
  auto it = std::lower_bound(matches_.begin(), matches_.end(), key,
                             [this](const RMatch& m, int64_t k) { return MatchKey(m.row, m.col, m.a) < k; });
  return (int)(it - matches_.begin());
}

void DiffView::SyncCurMatch() {
  curMatch_ = -1;
  Pos a, b;
  SelRange(a, b);
  if (a.row != b.row || matches_.empty()) return;
  int col = inline_ ? 0 : selSide_;
  for (int j = MatchAt(a.row, col); j < (int)matches_.size() && matches_[j].row == a.row && matches_[j].col == col; j++)
    if (matches_[j].a == a.col && matches_[j].b == b.col) curMatch_ = j;
}

void DiffView::ReportFind() {
  if (!onFindCount) return;
  int total = (int)matches_.size(), cur = 0;
  if (curMatch_ >= 0) cur = curMatch_ + 1;
  else if (total) {
    // like the editor: the number of matches up to the caret
    Pos a, b;
    SelRange(a, b);
    int64_t k = MatchKey(a.row, inline_ ? 0 : selSide_, a.col);
    for (auto& m : matches_)
      if (MatchKey(m.row, m.col, m.a) <= k) cur++;
    cur = std::max(cur, 1);
  }
  onFindCount(cur, total, findCapped_);
}

void DiffView::GoToMatch(int i) {
  if (i < 0 || i >= (int)matches_.size()) return;
  const RMatch& m = matches_[i];
  curMatch_ = i;
  selSide_ = m.col;
  anchor_ = {m.row, m.a};
  caret_ = {m.row, m.b};
  SetCurHunkFromRow(m.row);
  int line, s;
  float xa = 0, xb = 0, ya = 0, yb = 0;
  const bool shown = LineOf(rows_[m.row], m.col, &line, &s);
  if (shown) {
    LineLayout* ll = Layout(s, line);
    PointOfCol(ll, m.a, xa, ya), PointOfCol(ll, m.b, xb, yb);
  }
  double rowY = RowY(m.row) + ya;
  if (rowY < scrollY_ || rowY + lineH_ > scrollY_ + BodyH()) Place(m.row, VisibleRows() / 2 * (double)lineH_ - ya);
  if (shown) {
    float tw = std::max(1.f, ColW() - GutterW(m.col) - 4);
    if (xa < scrollX_ || xb > scrollX_ + tw) ScrollToX(xb - xa < tw * 0.6f ? xa - tw / 3 : xa - charW_ * 2);
  }
  Invalidate();
  Changed();
}

void DiffView::Find(const FindOpts& o, int dir) {
  bool same = findOn_ && o.text == findOpts_.text && o.matchCase == findOpts_.matchCase && o.word == findOpts_.word &&
              o.regex == findOpts_.regex;
  findOpts_ = o;
  findOn_ = !o.text.empty();
  if (!same) {
    SearchTexts();
    BuildMatchRows();
  }
  if (!findOn_ || matches_.empty()) {
    if (!findOn_) {
      for (int s = 0; s < 2; s++) fm_[s].clear(), fmIdx_[s].clear();
      matches_.clear();
      findBad_ = findCapped_ = false;
    }
    curMatch_ = -1;
    if (onFindCount) onFindCount(0, 0, false);
    Invalidate();
    return;
  }
  SyncCurMatch();
  int n = (int)matches_.size(), idx;
  Pos a, b;
  SelRange(a, b);
  int col = inline_ ? 0 : selSide_;
  auto firstFrom = [&](int64_t k) {  // first match starting at or after k (wraps to the first)
    for (int j = 0; j < n; j++)
      if (MatchKey(matches_[j].row, matches_[j].col, matches_[j].a) >= k) return j;
    return 0;
  };
  if (dir == 0) idx = curMatch_ >= 0 ? curMatch_ : firstFrom(MatchKey(a.row, col, a.col));
  else if (curMatch_ >= 0) idx = ((curMatch_ + dir) % n + n) % n;
  else if (dir > 0) idx = firstFrom(MatchKey(b.row, col, b.col));
  else {
    int64_t k = MatchKey(a.row, col, a.col);
    idx = n - 1;  // the last match before the selection (wraps to the last)
    for (int j = n - 1; j >= 0; j--)
      if (MatchKey(matches_[j].row, matches_[j].col, matches_[j].a) < k) {
        idx = j;
        break;
      }
  }
  GoToMatch(idx);
  ReportFind();
}

void DiffView::FindClose() {
  findOn_ = false;
  findOpts_ = {};
  for (int s = 0; s < 2; s++) fm_[s].clear(), fmIdx_[s].clear();
  matches_.clear();
  curMatch_ = -1;
  findBad_ = findCapped_ = false;
  Invalidate();
}

// ---------------------------------------------------------------- test hooks
wstring DiffView::Remote(const wstring& op, const wstring& arg) {
  auto info = [&] {
    int64_t line = 0, col = 0, sc = 0, sl = 0;
    CaretInfo(line, col, sc, sl);
    return Format(L"rows=%d hunks=%d cur=%d added=%d removed=%d identical=%d eolOnly=%d inline=%d pref=%d top=%d "
                  L"scrollY=%.0f scrollX=%.0f maxX=%.0f lineH=%.0f side=%d caret=%d:%d anchor=%d:%d line=%lld sel=%lld "
                  L"layouts=%d diffMs=%d paintMs=%d w=%.0f loading=%d wrap=%d space=%d spaceRows=%d maxY=%.0f",
                  (int)rows_.size(), (int)hunks_.size(), curHunk_, added_, removed_, identical_, eolOnly_, inline_,
                  inlinePref_, TopRow(), scrollY_, scrollX_, MaxScrollX(), lineH_, selSide_, caret_.row, caret_.col,
                  anchor_.row, anchor_.col, (long long)line, (long long)sc, (int)layouts_.size(), diffMs_, paintMs_, W(),
                  (int)(doc_ && doc_->diffLoading), wrap_, ignoreSpace_, spaceRows_, MaxScrollY());
  };
  auto nums = [&] {
    std::vector<float> v;
    for (auto& s : Split(arg, L' '))
      if (!s.empty() && (iswdigit(s[0]) || s[0] == L'-' || s[0] == L'.')) v.push_back((float)_wtof(s.c_str()));
    return v;
  };
  auto has = [&](const wchar_t* w) { return arg.find(w) != wstring::npos; };
  auto findInfo = [&] {
    wstring s = Format(L"open=%d on=%d query=[%s] case=%d word=%d regex=%d bad=%d total=%d cur=%d capped=%d old=%d new=%d "
                       L"ms=%d inline=%d",
                       findBar && findBar->IsOpen(), findOn_, findOpts_.text.c_str(), findOpts_.matchCase, findOpts_.word,
                       findOpts_.regex, findBad_, (int)matches_.size(), curMatch_ + 1, findCapped_, (int)fm_[0].size(),
                       (int)fm_[1].size(), findMs_, inline_);
    if (curMatch_ >= 0 && curMatch_ < (int)matches_.size()) {
      const RMatch& m = matches_[curMatch_];
      int line = -1, sd = -1;
      LineOf(rows_[m.row], m.col, &line, &sd);
      wstring w = sd < 0 ? L"" : Widen(sd ? R_[line] : L_[line]);
      wstring t = m.b <= (int)w.size() ? w.substr(m.a, m.b - m.a) : L"";
      s += Format(L" row=%d colside=%d side=%d line=%d col=%d len=%d text=[%s] sel=%d:%d-%d:%d top=%d visible=%d", m.row,
                  m.col, sd, line + 1, m.a + 1, m.b - m.a, t.c_str(), anchor_.row, anchor_.col, caret_.row, caret_.col,
                  TopRow(), m.row >= TopRow() && m.row < EndRow());
    }
    return s;
  };
  if (op == L"diff.notes") return NotesText();
  if (op == L"diff.find") {  // diff.find <text>: opens the find bar with that query (find only)
    if (!findBar) return L"error: no find bar";
    findBar->SetCanReplace(false);
    findBar->Open(false, arg);
    return findInfo();
  }
  if (op == L"diff.findinfo") return findInfo();
  if (op == L"diff.findnext" || op == L"diff.findprev") {  // as Enter / Shift+Enter in the bar
    int dir = op == L"diff.findnext" ? 1 : -1;
    if (findBar && findBar->IsOpen() && findBar->onFind) findBar->onFind(dir);
    else Find(findOpts_, dir);
    return findInfo();
  }
  if (op == L"diff.findclose") {
    if (findBar) findBar->Close();
    return findInfo() + Format(L" focus=%d", HasFocus());
  }
  if (op == L"diff.findopts") {  // diff.findopts [case] [word] [regex]: sets the bar's toggles (absent = off)
    if (!findBar) return L"error: no find bar";
    findBar->SetOptions(has(L"case"), has(L"word"), has(L"regex"));
    return findInfo();
  }
  if (op == L"diff.findmatches") {  // diff.findmatches [from] [count]: the shown matches, row:col:a-b each
    auto v = nums();
    int from = v.size() > 0 ? (int)v[0] : 0, cnt = v.size() > 1 ? (int)v[1] : 50;
    wstring s = Format(L"total=%d", (int)matches_.size());
    for (int j = std::max(0, from); j < (int)matches_.size() && j < from + cnt; j++)
      s += Format(L" %d:%d:%d-%d", matches_[j].row, matches_[j].col, matches_[j].a, matches_[j].b);
    return s;
  }
  if (op == L"diff.syntax") {  // diff.syntax [row]: colouring state and the coloured runs of a row (default: caret's)
    auto v = nums();
    int row = v.empty() ? caret_.row : (int)v[0];
    const Lang* lang = doc_ ? doc_->lang : nullptr;
    int nPal = 0;
    for (auto& p : pal_) nPal += p.on;
    wstring s = Format(L"lang=%s lexer=%S synLang=%s ready=%d pending=%d valid=%d/%d,%d/%d palette=%d brushes=%d ms=%d",
                       lang ? lang->id : L"-", lang && lang->lexer ? lang->lexer : "-", synLang_ ? synLang_->id : L"-",
                       (int)(syn_[0].done && syn_[1].done && !synPending_), synPending_, (int)syn_[0].valid,
                       (int)leftText_.size(), (int)syn_[1].valid, (int)rightText_.size(), nPal, (int)!synBrush_.empty(),
                       synMs_);
    if (row < 0 || row >= (int)rows_.size()) return s;
    s += Format(L" row=%d", row);
    for (int col = 0; col < (inline_ ? 1 : 2); col++) {
      int line, sd;
      if (!LineOf(rows_[row], col, &line, &sd)) {
        s += Format(L" | col%d: -", col);
        continue;
      }
      wstring w = Widen(sd ? R_[line] : L_[line]);
      s += Format(L" | col%d side%d line%d:", col, sd, line + 1);
      std::vector<SynRun> runs;
      if (!SynRuns(sd, line, w.size(), false, runs)) {
        s += L" plain";
        continue;
      }
      for (auto& r : runs) {
        const SynColor& p = pal_[r.style];
        if (!p.on && !has(L"all")) continue;  // default colour (unless "all")
        wstring t = w.substr(r.a, std::min<size_t>(r.b - r.a, 24));
        for (auto& ch : t)
          if (ch == L'\t') ch = L'→';
        s += Format(L" [%d-%d s%d #%02X%02X%02X%s%s \"%s\"]", r.a, r.b, r.style, (int)(p.c.r * 255 + 0.5f),
                    (int)(p.c.g * 255 + 0.5f), (int)(p.c.b * 255 + 0.5f), p.bold ? L" b" : L"", p.italic ? L" i" : L"",
                    t.c_str());
      }
    }
    return s;
  }
  if (op == L"diff.info") return info();
  if (op == L"diff.labels") return doc_->diffLeftLabel + L" | " + doc_->diffRightLabel;  // what stands above the sides
  if (op == L"diff.next" || op == L"diff.prev") {
    NextChange(op == L"diff.next" ? 1 : -1);
    return info();
  }
  if (op == L"diff.mode") {
    if (arg == L"inline") SetInline(true);
    else if (arg == L"side") SetInline(false);
    else SetInline(!inline_);
    return info();
  }
  if (op == L"diff.wrap" || op == L"diff.space") {  // diff.wrap on|off: word wrap; diff.space on|off: ignore white space
    if (op == L"diff.wrap") SetWrap(arg == L"on");
    else SetIgnoreSpace(arg == L"on");
    return info();
  }
  if (op == L"diff.selftest") return linediff::SelfTest();
  if (op == L"diff.rows") {  // diff.rows <row0> <row1>: kind, lines of each side, how many lines tall (measured) and top
    auto v = nums();
    const Top at = TopNow();
    wstring out;
    for (int i = v.size() < 2 ? 0 : (int)v[0]; v.size() > 1 && i <= (int)v[1] && i < (int)rows_.size(); i++) {
      if (!rowLines_.empty()) MeasureRow(i);
      const Row& r = rows_[i];
      out += Format(L"%d %s %d/%d lines=%.0f y=%.0f%s\n", i, r.kind == Same ? L"=" : r.kind == Del ? L"-" : r.kind == Add ? L"+" : L"~",
                    r.l + 1, r.r + 1, RowH(i) / lineH_, RowY(i) / lineH_,
                    r.kind == Same && L_[r.l] != R_[r.r] ? L" space" : L"");
    }
    Keep(at);
    return out;
  }
  if (op == L"diff.click") {  // diff.click x y [dbl] [shift] [ctrl] [right] (DIPs, relative to the view)
    auto v = nums();
    if (v.size() < 2) return L"error: diff.click x y [dbl] [shift] [ctrl] [right]";
    unsigned mods = (has(L"shift") ? MOD_SHIFT_ : 0) | (has(L"ctrl") ? MOD_CTRL_ : 0);
    MouseDown(v[0], v[1], has(L"right") ? 1 : 0, mods, has(L"dbl"));
    MouseUp(v[0], v[1], 0, mods);
    return info();
  }
  if (op == L"diff.drag") {  // diff.drag x1 y1 x2 y2
    auto v = nums();
    if (v.size() < 4) return L"error: diff.drag x1 y1 x2 y2";
    MouseDown(v[0], v[1], 0, 0, false);
    MouseMove((v[0] + v[2]) / 2, (v[1] + v[3]) / 2, 0);
    MouseMove(v[2], v[3], 0);
    MouseUp(v[2], v[3], 0, 0);
    return info();
  }
  if (op == L"diff.text") {  // selected text with escaped newlines
    wstring s = SelectedText(), out;
    for (wchar_t ch : s) out += ch == L'\n' ? L"\\n" : ch == L'\r' ? L"\\r" : ch == L'\t' ? L"\\t" : wstring(1, ch);
    return out;
  }
  if (op == L"diff.copy") {
    Copy();
    return L"ok";
  }
  if (op == L"diff.selectall") {
    SelectAll();
    return info();
  }
  if (op == L"diff.key") {  // diff.key <vk> [shift] [ctrl] [alt]
    auto v = nums();
    if (v.empty()) return L"error: diff.key <vk>";
    unsigned mods = (has(L"shift") ? MOD_SHIFT_ : 0) | (has(L"ctrl") ? MOD_CTRL_ : 0) | (has(L"alt") ? MOD_ALT_ : 0);
    bool r = KeyDown((UINT)v[0], mods);
    return (r ? L"handled " : L"unhandled ") + info();
  }
  if (op == L"diff.scroll") {  // diff.scroll <y> [x]
    auto v = nums();
    if (!v.empty()) ScrollToY(v[0]);
    if (v.size() > 1) ScrollToX(v[1]);
    return info();
  }
  if (op == L"diff.wheel") {  // diff.wheel <notches> [h]
    auto v = nums();
    if (v.empty()) return L"error: diff.wheel <notches> [h]";
    Wheel(v[0], has(L" h"), has(L"ctrl") ? MOD_CTRL_ : 0);
    return info();
  }
  if (op == L"diff.goto") {
    GotoLine(_wtoi(arg.c_str()));
    return info();
  }
  if (op == L"diff.open") return OpenAtCaret() ? L"ok" : L"no file";
  if (op == L"diff.paint") {  // force a synchronous repaint (timings in diff.info)
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    return info();
  }
  auto parseAct = [](const wstring& s, HunkAct& a) {
    if (s == L"stage") a = kStage;
    else if (s == L"unstage") a = kUnstage;
    else if (s == L"discard") a = kDiscard;
    else return false;
    return true;
  };
  if (op == L"diff.hunkinfo") {  // available actions, the hunks' line ranges and the current hunk's buttons
    HunkAct acts[2];
    int n = HunkSlots(acts);
    wstring s = Format(L"kind=%s untracked=%d busy=%d cur=%d hunks=%d hover=%d/%d strip=%.0f gutter0=%.0f gutter1=%.0f "
                       L"inline=%d can=%s%s%s",
                       gitKind_ == 1 ? L"worktree" : gitKind_ == 2 ? L"staged" : L"none", untracked_, hunkBusy_, curHunk_,
                       (int)hunks_.size(), hoverHunk_, hoverAct_, ActW(), GutterW(0), GutterW(1), inline_,
                       CanStageHunk() ? L"stage," : L"", CanUnstageHunk() ? L"unstage," : L"",
                       CanDiscardHunk() ? L"discard," : L"");
    for (int i = 0; i < n; i++) {
      float x, y, w, h;
      if (HunkBtnRect(curHunk_, i, x, y, w, h)) s += Format(L" btn%d=%.1f,%.1f,%.1f,%.1f", i, x, y, w, h);
    }
    for (int k = 0; k < (int)hunks_.size() && k < 60; k++)
      s += Format(L" [%d a=%d-%d b=%d-%d rows=%d-%d]", k, hunks_[k].a0, hunks_[k].a1, hunks_[k].b0, hunks_[k].b1,
                  hunkRows_[k].first, hunkRows_[k].second);
    return s;
  }
  if (op == L"diff.hunk") {  // diff.hunk stage|unstage|discard [index]: the public action on a change
    auto p = Split(arg, L' ');
    HunkAct a;
    if (p.empty() || !parseAct(p[0], a)) return L"error: diff.hunk stage|unstage|discard [index]";
    if (p.size() > 1) {
      int k = _wtoi(p[1].c_str());
      if (k < 0 || k >= (int)hunks_.size()) return L"error: no hunk " + p[1];
      curHunk_ = k;
      Invalidate();
    }
    if (!CanHunk(a)) return L"error: not available";
    if (a == kStage) StageHunk();
    else if (a == kUnstage) UnstageHunk();
    else DiscardHunk();
    return Format(L"ok busy=%d", hunkBusy_);
  }
  if (op == L"diff.hunkclick") {  // diff.hunkclick <index> <action>: hover and click the change's action button
    auto p = Split(arg, L' ');
    HunkAct a, acts[2];
    if (p.size() < 2 || !parseAct(p[1], a)) return L"error: diff.hunkclick <index> stage|unstage|discard";
    int k = _wtoi(p[0].c_str()), n = HunkSlots(acts);
    if (k < 0 || k >= (int)hunks_.size()) return L"error: no hunk " + p[0];
    int slot = (int)(std::find(acts, acts + n, a) - acts);
    if (slot >= n) return L"error: no such button";
    if (hunkRows_[k].first < TopRow() || hunkRows_[k].first >= EndRow() - 1) Reveal(hunkRows_[k].first, hunkRows_[k].second);
    float x, y, w, h;
    if (!HunkBtnRect(k, slot, x, y, w, h)) return L"error: no buttons";
    float cx = x + w / 2, cy = y + h / 2;
    MouseMove(cx, cy, 0);
    wstring s = Format(L"at=%.1f,%.1f hover=%d/%d cursorHand=%d ", cx, cy, hoverHunk_, hoverAct_,
                       CursorAt(cx, cy) == LoadCursor(nullptr, IDC_HAND));
    MouseDown(cx, cy, 0, 0, false);
    MouseUp(cx, cy, 0, 0);
    return s + Format(L"busy=%d", hunkBusy_);
  }
  if (op == L"diff.select") {  // diff.select L|R <line0> <line1>: whole lines (1-based) of one side; line1 0: caret only
    auto p = Split(arg, L' ');
    if (p.size() < 3 || (p[0] != L"L" && p[0] != L"R") || rows_.empty()) return L"error: diff.select L|R <line0> <line1>";
    int side = p[0] == L"L" ? 0 : 1, l0 = _wtoi(p[1].c_str()) - 1, l1 = _wtoi(p[2].c_str()) - 1;
    auto rowOf = [&](int line) {
      for (int i = 0; i < (int)rows_.size(); i++)
        if ((side == 0 ? rows_[i].l : rows_[i].r) == line) return i;
      return -1;
    };
    int r0 = rowOf(l0), r1 = l1 >= 0 ? rowOf(l1) : r0;
    if (r0 < 0 || r1 < 0) return L"error: no such line";
    selSide_ = inline_ ? 0 : side;
    anchor_ = {r0, 0};
    caret_ = l1 >= 0 ? Pos{r1, RowLen(r1, selSide_)} : anchor_;
    SetCurHunkFromRow(r0);
    Invalidate();
    Changed();
    return Format(L"rows=%d-%d side=%d", r0, r1, selSide_);
  }
  if (op == L"diff.selrows") {  // diff.selrows <row0> <row1>: from the start of one row to the end of another
    auto v = nums();
    if (v.size() < 2 || rows_.empty()) return L"error: diff.selrows <row0> <row1>";
    int last = (int)rows_.size() - 1, r0 = std::clamp((int)v[0], 0, last), r1 = std::clamp((int)v[1], 0, last);
    if (inline_) selSide_ = 0;
    anchor_ = {r0, 0};
    caret_ = {r1, RowLen(r1, selSide_)};
    Invalidate();
    Changed();
    return Format(L"rows=%d-%d side=%d", r0, r1, selSide_);
  }
  if (op == L"diff.picked") {  // the changed lines the line actions would take (selection, else the caret's row)
    wstring s = Format(L"sel=%d can=%s%s%s blocks=%d", HasSelection(), CanStageLines() ? L"stage," : L"",
                       CanUnstageLines() ? L"unstage," : L"", CanDiscardLines() ? L"discard," : L"",
                       (int)PickedLines(true).size());
    for (auto& b : PickedLines(true)) {
      s += Format(L" [a=%d-%d b=%d-%d", b.a0, b.a1, b.b0, b.b1);
      for (auto& r : b.rows) s += Format(L" %d%s/%d%s", r.l, r.selL ? L"*" : L"", r.r, r.selR ? L"*" : L"");
      s += L"]";
    }
    for (int k = 0; k < (int)hunks_.size(); k++)
      if (SelectionPicks(k)) s += Format(L" btnLines=%d", k);
    return s;
  }
  if (op == L"diff.stagelines" || op == L"diff.unstagelines" || op == L"diff.discardlines") {
    HunkAct a = op == L"diff.stagelines" ? kStage : op == L"diff.unstagelines" ? kUnstage : kDiscard;
    if (!CanLines(a)) return L"error: not available";
    RunLines(a);
    return Format(L"ok busy=%d", hunkBusy_);
  }
  if (op == L"diff.move") {  // diff.move x y [ctrl]: the mouse over a point (hover state)
    auto v = nums();
    if (v.size() < 2) return L"error: diff.move x y [ctrl]";
    MouseMove(v[0], v[1], has(L"ctrl") ? MOD_CTRL_ : 0);
    return Format(L"hover=%d/%d", hoverHunk_, hoverAct_);
  }
  return NavRemote(op, arg);
}
