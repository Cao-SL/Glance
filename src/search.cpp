#include "search.h"

#include <regex>
#include <shlwapi.h>

#include "editor.h"
#include "files.h"
#include "settings.h"
#include "textio.h"
#include "chrome.h"
#include "workbench.h"

enum { TIMER_DEBOUNCE = 1 };
constexpr int kMaxMatches = 20000;
constexpr uint64_t kMaxFileSize = 16ull << 20;

SearchView::SearchView() = default;
SearchView::~SearchView() {
  if (cancel_) *cancel_ = true;
}

bool SearchView::CreateView(HWND parent) {
  if (!Create(parent)) return false;
  query_ = std::make_unique<TextInput>();
  query_->Create(hwnd, false, L"搜索");
  include_ = std::make_unique<TextInput>();
  include_->Create(hwnd, false, L"要包含的文件 (例如 *.cpp, src)");
  exclude_ = std::make_unique<TextInput>();
  exclude_->Create(hwnd, false, L"要排除的文件 (例如 *.min.js)");
  auto keys = [this](UINT vk, unsigned mods) {
    if (vk == VK_RETURN) {
      KillTimer(hwnd, TIMER_DEBOUNCE);
      Start();
      return true;
    }
    if (vk == VK_DOWN && !rows_.empty()) {
      Focus();
      sel_ = std::max(0, sel_);
      EnsureVisible(sel_);
      return true;
    }
    if (vk == VK_ESCAPE) {
      g_wb->FocusActiveEditor();
      return true;
    }
    if (mods & MOD_ALT_) {
      if (vk == 'C') opts_.matchCase = !opts_.matchCase;
      else if (vk == 'W') opts_.word = !opts_.word;
      else if (vk == 'R') opts_.regex = !opts_.regex;
      else return false;
      Invalidate();
      Schedule();
      return true;
    }
    return false;
  };
  query_->onKey = keys;
  include_->onKey = keys;
  exclude_->onKey = keys;
  query_->onChange = [this] { Schedule(); };
  include_->onChange = [this] { Schedule(); };
  exclude_->onChange = [this] { Schedule(); };
  opts_.matchCase = settings::GetBool(L"search", L"matchCase", false);
  opts_.word = settings::GetBool(L"search", L"wholeWord", false);
  opts_.regex = settings::GetBool(L"search", L"regex", false);
  include_->SetText(settings::Get(L"search", L"include"));
  exclude_->SetText(settings::Get(L"search", L"exclude"));
  showFilters_ = !include_->Text().empty() || !exclude_->Text().empty();
  return true;
}

float SearchView::ListTop() const { return showFilters_ ? 178.f : 118.f; }

void SearchView::Layout() {
  if (!query_) return;
  for (auto* t : {query_.get(), include_.get(), exclude_.get()}) t->ApplyFont(dpi);
  query_->Move(Px(16), Px(39), Px(W() - 32 - 76), Px(22));
  include_->Show(showFilters_);
  exclude_->Show(showFilters_);
  include_->Move(Px(16), Px(99), Px(W() - 32), Px(22));
  exclude_->Move(Px(16), Px(129), Px(W() - 32), Px(22));
}

void SearchView::Resized() { Layout(); }

void SearchView::FocusInput(const wstring& seed) {
  if (!seed.empty() && seed.find(L'\n') == wstring::npos) query_->SetText(seed);
  query_->Focus();
  query_->SelectAll();
}

void SearchView::SearchWord(const wstring& word) {
  if (word.empty()) return;
  query_->SetText(word);
  opts_.matchCase = true;
  opts_.word = true;
  opts_.regex = false;
  KillTimer(hwnd, TIMER_DEBOUNCE);
  Start();
  Invalidate();
}

void SearchView::Clear() {
  if (cancel_) *cancel_ = true;
  results_.clear();
  rows_.clear();
  totalMatches_ = filesSearched_ = 0;
  searching_ = capped_ = false;
  error_.clear();
  sel_ = hover_ = -1;
  scroll_ = 0;
  Invalidate();
}

void SearchView::Schedule() { SetTimer(hwnd, TIMER_DEBOUNCE, 350, nullptr); }

void SearchView::Timer(UINT_PTR id) {
  if (id == 99) return Invalidate();
  if (id == TIMER_DEBOUNCE) {
    KillTimer(hwnd, TIMER_DEBOUNCE);
    Start();
  }
}

// ---------------------------------------------------------------- worker
static std::vector<wstring> Patterns(const wstring& s) {
  std::vector<wstring> v;
  for (auto p : Split(s, L',')) {
    p = Trim(p);
    if (p.empty()) continue;
    std::replace(p.begin(), p.end(), L'/', L'\\');
    for (size_t i; (i = p.find(L"**")) != wstring::npos;) p.replace(i, 2, L"*");
    while (p.size() > 1 && p.back() == L'\\') p.pop_back();
    if (p.size() > 2 && p[0] == L'.' && p[1] == L'\\') p = p.substr(2);
    v.push_back(p);
  }
  return v;
}

static bool MatchAny(const wstring& rel, const std::vector<wstring>& pats) {
  wstring name = PathName(rel);
  for (auto& p : pats) {
    bool wild = p.find_first_of(L"*?") != wstring::npos;
    if (!wild) {
      // plain text: a folder or file name anywhere in the path
      wstring lr = L"\\" + Lower(rel) + L"\\", lp = L"\\" + Lower(p);
      if (lr.find(lp + L"\\") != wstring::npos) return true;
      if (IEq(name, p)) return true;
      continue;
    }
    if (PathMatchSpecW(name.c_str(), p.c_str())) return true;
    if (PathMatchSpecW(rel.c_str(), p.c_str())) return true;
    wstring any = L"*\\" + p;
    if (PathMatchSpecW(rel.c_str(), any.c_str())) return true;
    wstring under = p + L"\\*";
    if (PathMatchSpecW(rel.c_str(), under.c_str())) return true;
  }
  return false;
}

static bool IsWordChar(wchar_t c) { return iswalnum(c) || c == L'_'; }

struct SearchJob {
  wstring root, text, include, exclude;
  FindOpts opts;
};

static void SearchFile(const SearchJob& job, const wstring& path, const std::wregex* re, const wstring& needle,
                       SearchView::FileResult& fr, int& budget) {
  uint64_t size = FileSize(path);
  if (size == 0 || size > kMaxFileSize) return;
  string raw;
  if (!ReadAll(path, raw)) return;
  if (LooksBinary(raw.data(), std::min<size_t>(raw.size(), 8000))) return;
  TextFormat f = DetectFormat(raw.data(), raw.size(), false);
  wstring text = f.enc == Enc::UTF8 ? Widen(raw) : Widen(ToUtf8(raw.data(), raw.size(), f));
  raw.clear();
  wstring lowered;
  const wstring* hay = &text;
  if (!re && !job.opts.matchCase) {
    lowered = text;
    if (!lowered.empty()) CharLowerBuffW(lowered.data(), (DWORD)lowered.size());
    hay = &lowered;
  }
  // quick reject before splitting lines
  if (!re && hay->find(needle) == wstring::npos) return;
  size_t pos = 0;
  int lineNo = 0;
  while (pos <= text.size() && budget > 0) {
    size_t e = text.find(L'\n', pos);
    if (e == wstring::npos) e = text.size();
    lineNo++;
    size_t le = e > pos && text[e - 1] == L'\r' ? e - 1 : e;
    std::wstring_view line(text.data() + pos, le - pos);
    auto add = [&](size_t col, size_t len) {
      SearchView::Match m;
      m.line = lineNo;
      m.col = (int)col;
      m.len = (int)len;
      size_t lead = 0;
      while (lead < line.size() && (line[lead] == L' ' || line[lead] == L'\t')) lead++;
      size_t start = std::min(lead, col);
      bool ell = false;
      if (col - start > 50) start = col - 30, ell = true;
      size_t n = std::min<size_t>(line.size() - start, 250);
      m.preview = (ell ? L"…" : L"") + wstring(line.substr(start, n));
      for (auto& ch : m.preview)
        if (ch == L'\t') ch = L' ';
      m.pvStart = (int)(col - start) + (ell ? 1 : 0);
      fr.matches.push_back(std::move(m));
      budget--;
    };
    if (re) {
      if (line.size() <= 100000) {
        std::wcmatch mr;
        const wchar_t* b = line.data();
        const wchar_t* end = line.data() + line.size();
        const wchar_t* cur = b;
        while (cur <= end && budget > 0 && std::regex_search(cur, end, mr, *re,
                                                             cur == b ? std::regex_constants::match_default
                                                                      : std::regex_constants::match_prev_avail)) {
          size_t col = (mr[0].first - b), len = mr[0].length();
          add(col, len);
          cur = mr[0].second + (len == 0 ? 1 : 0);
          if (len == 0 && cur > end) break;
        }
      }
    } else {
      std::wstring_view h(hay->data() + pos, le - pos);
      for (size_t i = h.find(needle); i != std::wstring_view::npos && budget > 0; i = h.find(needle, i + 1)) {
        if (job.opts.word) {
          bool b = i == 0 || !IsWordChar(h[i - 1]);
          bool a = i + needle.size() >= h.size() || !IsWordChar(h[i + needle.size()]);
          if (!b || !a) continue;
        }
        add(i, needle.size());
        i += needle.size() - 1;
      }
    }
    pos = e + 1;
  }
}

void SearchView::Start() {
  wstring text = query_->Text();
  settings::SetBool(L"search", L"matchCase", opts_.matchCase);
  settings::SetBool(L"search", L"wholeWord", opts_.word);
  settings::SetBool(L"search", L"regex", opts_.regex);
  settings::Set(L"search", L"include", include_->Text());
  settings::Set(L"search", L"exclude", exclude_->Text());
  Clear();
  if (text.empty() || g_wb->root.empty()) {
    if (g_wb->root.empty() && !text.empty()) error_ = L"请先打开一个文件夹。";
    Invalidate();
    return;
  }
  SearchJob job;
  job.root = g_wb->root;
  job.text = text;
  job.opts = opts_;
  job.include = include_->Text();
  job.exclude = exclude_->Text();
  std::shared_ptr<std::wregex> re;
  if (opts_.regex) {
    try {
      auto flags = std::regex_constants::ECMAScript | std::regex_constants::optimize;
      if (!opts_.matchCase) flags |= std::regex_constants::icase;
      wstring pat = opts_.word ? L"\\b(?:" + text + L")\\b" : text;
      re = std::make_shared<std::wregex>(pat, flags);
    } catch (const std::regex_error&) {
      error_ = L"无效的正则表达式";
      Invalidate();
      return;
    }
  }
  auto token = std::make_shared<std::atomic<bool>>(false);
  cancel_ = token;
  searching_ = true;
  Invalidate();
  auto files = fileindex::Get();
  std::thread([this, job, re, token, files] {
    std::shared_ptr<const fileindex::List> list = files;
    if (!list || list->empty()) {
      auto walked = std::make_shared<fileindex::List>();
      fileindex::Walk(job.root, *walked, 300000, token.get());
      list = walked;
    }
    auto inc = Patterns(job.include), exc = Patterns(job.exclude);
    wstring needle = job.opts.matchCase ? job.text : Lower(job.text);
    int budget = kMaxMatches;
    std::vector<FileResult> chunk;
    int searched = 0, sinceLast = 0;
    uint64_t lastPost = NowMs();
    auto post = [&](bool done) {
      std::vector<FileResult> c;
      c.swap(chunk);
      int s = searched;
      bool capped = budget <= 0;
      RunOnUI([this, c = std::move(c), s, done, capped, token]() mutable {
        if (*token) return;
        bool wasEmpty = rows_.empty();
        for (auto& f : c) {
          totalMatches_ += (int)f.matches.size();
          results_.push_back(std::move(f));
        }
        filesSearched_ = s;
        capped_ = capped;
        if (done) searching_ = false;
        Flatten();
        if (wasEmpty && !rows_.empty() && sel_ < 0) sel_ = -1;
        Invalidate();
      });
      lastPost = NowMs();
      sinceLast = 0;
    };
    for (auto& rel : *list) {
      if (*token) return;
      if (budget <= 0) break;
      if (!inc.empty() && !MatchAny(rel, inc)) continue;
      if (!exc.empty() && MatchAny(rel, exc)) continue;
      FileResult fr;
      fr.path = PathJoin(job.root, rel);
      SearchFile(job, fr.path, re.get(), needle, fr, budget);
      searched++;
      if (!fr.matches.empty()) {
        chunk.push_back(std::move(fr));
        sinceLast++;
      }
      if (sinceLast >= 50 || (NowMs() - lastPost > 120 && (!chunk.empty() || searched % 500 == 0))) post(false);
    }
    if (*token) return;
    post(true);
  }).detach();
}

// ---------------------------------------------------------------- results view
void SearchView::Flatten() {
  rows_.clear();
  for (int f = 0; f < (int)results_.size(); f++) {
    rows_.push_back({f, -1});
    if (results_[f].collapsed) continue;
    for (int m = 0; m < (int)results_[f].matches.size(); m++) rows_.push_back({f, m});
  }
  if (sel_ >= (int)rows_.size()) sel_ = (int)rows_.size() - 1;
}

void SearchView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.sideBg);
  c.Text(L"搜索", 20, 0, W() - 120, 35, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
  const wchar_t acts[3] = {ic::Refresh, ic::ClearAll, ic::CollapseAll};
  for (int i = 0; i < 3; i++) {
    float x = W() - 80 + i * 24;
    if (hoverAction_ == i) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
    c.Icon(acts[i], x + 10, 17, t.fg);
  }
  // query box with toggles
  auto box = [&](float y, TextInput* in, float w) {
    c.Fill(10, y, w, 30, t.inputBg);
    c.Stroke(10.5f, y + 0.5f, w - 1, 29, GetFocus() == in->hwnd ? t.focusBorder : t.inputBorder);
  };
  box(35, query_.get(), W() - 20);
  const wchar_t tg[3] = {ic::CaseSensitive, ic::WholeWord, ic::Regex};
  bool on[3] = {opts_.matchCase, opts_.word, opts_.regex};
  for (int i = 0; i < 3; i++) {
    float x = W() - 12 - 72 + i * 24;
    if (on[i]) {
      c.FillRound(x, 39, 22, 22, 3, Alpha(t.accent, 0.3f));
      c.StrokeRound(x + 0.5f, 39.5f, 21, 21, 3, t.accent);
    } else if (hoverToggle_ == i) c.FillRound(x, 39, 22, 22, 3, t.hover);
    c.Icon(tg[i], x + 11, 50, t.fg, gfx::Role::IconSmall);
  }
  // filters toggle
  c.Icon(showFilters_ ? ic::ChevronDown : ic::ChevronRight, 18, 80, t.fgMuted, gfx::Role::IconSmall);
  c.Text(L"包含/排除的文件", 28, 70, W() - 40, 20, hoverToggle_ == 3 ? t.fg : t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
  if (showFilters_) {
    box(95, include_.get(), W() - 20);
    box(125, exclude_.get(), W() - 20);
  }
  // summary
  float sy = ListTop() - 24;
  wstring sum;
  if (!error_.empty()) sum = error_;
  else if (searching_) sum = Format(L"正在搜索... 已检查 %s 个文件", FormatCount(filesSearched_).c_str());
  else if (!query_->Text().empty() && results_.empty() && filesSearched_ > 0) sum = L"未找到结果。";
  else if (!results_.empty())
    sum = Format(L"%s 个文件中有 %s 个结果%s", FormatCount(results_.size()).c_str(), FormatCount(totalMatches_).c_str(),
                 capped_ ? L" (结果过多，已截断)" : L"");
  if (!sum.empty()) c.Text(sum, 20, sy, W() - 30, 20, error_.empty() ? t.fgMuted : t.gitDeleted, gfx::Fmt(gfx::Role::UISmall));
  if (searching_) {
    float p = (float)((NowMs() / 8) % 200) / 200.f;
    c.Fill(W() * p * 0.8f, ListTop() - 2, W() * 0.2f, 2, t.accent);
    SetTimer(hwnd, 99, 50, nullptr);
  } else KillTimer(hwnd, 99);
  // rows
  float top = ListTop(), rh = RowH();
  c.PushClip(0, top, W(), H() - top);
  int first = std::max(0, (int)(scroll_ / rh));
  for (int i = first; i < (int)rows_.size(); i++) {
    float y = top + i * rh - scroll_;
    if (y > H()) break;
    const Row& r = rows_[i];
    const FileResult& f = results_[r.file];
    if (i == sel_) c.Fill(0, y, W(), rh, HasFocus() ? t.selected : t.selectedInactive);
    else if (i == hover_) c.Fill(0, y, W(), rh, t.hover);
    if (r.match < 0) {
      c.Icon(f.collapsed ? ic::ChevronRight : ic::ChevronDown, 12, y + rh / 2, t.fg, gfx::Role::IconSmall);
      wstring name = PathName(f.path);
      float nw = gfx::TextWidth(name, gfx::Fmt(gfx::Role::UI));
      c.Text(name, 24, y, W() - 70, rh, t.fg, gfx::Fmt(gfx::Role::UI));
      wstring dir = PathRel(PathParent(f.path), g_wb->root);
      if (!dir.empty() && 24 + nw + 8 < W() - 60)
        c.Text(dir, 24 + nw + 6, y, W() - (24 + nw + 6) - 50, rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
      wstring n = std::to_wstring(f.matches.size());
      float bw = std::max(18.f, gfx::TextWidth(n, gfx::Fmt(gfx::Role::UISmall)) + 10);
      c.FillRound(W() - 14 - bw, y + 3, bw, rh - 6, (rh - 6) / 2, t.badgeBg);
      c.Text(n, W() - 14 - bw, y + 3, bw, rh - 6, t.badgeFg, gfx::Fmt(gfx::Role::UISmall), DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
      const Match& m = f.matches[r.match];
      // preview with the match highlighted
      float x = 36;
      auto* fmt = gfx::Fmt(gfx::Role::UI);
      wstring before = m.preview.substr(0, std::min<size_t>(m.pvStart, m.preview.size()));
      wstring hit = m.preview.substr(std::min<size_t>(m.pvStart, m.preview.size()), m.len);
      wstring after = m.pvStart + m.len < (int)m.preview.size() ? m.preview.substr(m.pvStart + m.len) : L"";
      float bw = gfx::TextWidth(before, fmt), hw = gfx::TextWidth(hit, fmt);
      c.Text(before, x, y, W() - x - 8, rh, t.fg, fmt);
      if (x + bw < W() - 8) {
        c.Fill(x + bw, y + 3, std::min(hw, W() - 8 - x - bw), rh - 6, Alpha(Hex(g_theme.edFindMatch), 0.55f));
        c.Text(hit, x + bw, y, W() - x - bw - 8, rh, t.fg, fmt);
        if (x + bw + hw < W() - 8) c.Text(after, x + bw + hw, y, W() - x - bw - hw - 8, rh, t.fg, fmt);
      }
    }
  }
  c.PopClip();
  vbar_.total = rows_.size() * rh;
  vbar_.page = H() - top;
  vbar_.pos = scroll_;
  vbar_.SetTrack(W() - 10, top, H() - top);
  vbar_.Paint(c);
}

int SearchView::HitRow(float y) const {
  if (y < ListTop()) return -1;
  int i = (int)((y - ListTop() + scroll_) / RowH());
  return i >= 0 && i < (int)rows_.size() ? i : -1;
}

int SearchView::HitToggle(float x, float y) const {
  if (y >= 39 && y < 61) {
    for (int i = 0; i < 3; i++) {
      float tx = W() - 12 - 72 + i * 24;
      if (x >= tx && x < tx + 22) return i;
    }
  }
  if (y >= 70 && y < 90 && x < 160) return 3;
  return -1;
}

int SearchView::HitAction(float x, float y) const {
  if (y < 4 || y > 30) return -1;
  for (int i = 0; i < 3; i++) {
    float ax = W() - 80 + i * 24;
    if (x >= ax - 1 && x < ax + 21) return i;
  }
  return -1;
}

void SearchView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = (float)vbar_.pos;
      Invalidate();
    }
    return;
  }
  int h = HitRow(y), tg = HitToggle(x, y), a = HitAction(x, y);
  if (h != hover_ || tg != hoverToggle_ || a != hoverAction_) {
    hover_ = h, hoverToggle_ = tg, hoverAction_ = a;
    Invalidate();
    static const wchar_t* tt[3] = {L"区分大小写 (Alt+C)", L"全字匹配 (Alt+W)", L"使用正则表达式 (Alt+R)"};
    static const wchar_t* at[3] = {L"刷新", L"清除搜索结果", L"全部折叠"};
    if (tg >= 0 && tg < 3) ShowTip(hwnd, tt[tg]);
    else if (a >= 0) ShowTip(hwnd, at[a]);
    else if (h >= 0 && rows_[h].match < 0) ShowTip(hwnd, results_[rows_[h].file].path);
    else HideTip();
  }
}

void SearchView::MouseLeave() {
  hover_ = hoverToggle_ = hoverAction_ = -1;
  HideTip();
  Invalidate();
}

void SearchView::Wheel(float n, bool, unsigned) {
  float maxS = std::max(0.f, rows_.size() * RowH() - (H() - ListTop()));
  scroll_ = std::clamp(scroll_ - n * RowH() * 3, 0.f, maxS);
  hover_ = -1;
  Invalidate();
}

void SearchView::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  HideTip();
  if (vbar_.Down(x, y)) {
    scroll_ = (float)vbar_.pos;
    Capture(true);
    return;
  }
  int tg = HitToggle(x, y);
  if (tg >= 0) {
    if (tg == 0) opts_.matchCase = !opts_.matchCase;
    else if (tg == 1) opts_.word = !opts_.word;
    else if (tg == 2) opts_.regex = !opts_.regex;
    else {
      showFilters_ = !showFilters_;
      Layout();
      if (showFilters_) include_->Focus();
    }
    Invalidate();
    if (tg < 3) Start();
    return;
  }
  int a = HitAction(x, y);
  if (a == 0) return Start();
  if (a == 1) {
    query_->SetText(L"");
    KillTimer(hwnd, TIMER_DEBOUNCE);
    Clear();
    query_->Focus();
    return;
  }
  if (a == 2) {
    for (auto& f : results_) f.collapsed = true;
    Flatten();
    scroll_ = 0;
    Invalidate();
    return;
  }
  int r = HitRow(y);
  if (r < 0) return;
  Focus();
  sel_ = r;
  if (b == 1) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, L"打开");
    AppendMenuW(m, MF_STRING, 2, L"复制路径");
    AppendMenuW(m, MF_STRING, 3, L"在文件资源管理器中显示");
    POINT p;
    GetCursorPos(&p);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
    DestroyMenu(m);
    const wstring& path = results_[rows_[r].file].path;
    if (cmd == 1) Open(r, true);
    else if (cmd == 2) SetClipboardText(hwnd, path);
    else if (cmd == 3) RevealInExplorer(path);
    Invalidate();
    return;
  }
  if (rows_[r].match < 0) {
    results_[rows_[r].file].collapsed = !results_[rows_[r].file].collapsed;
    Flatten();
  } else Open(r, dbl);
  Invalidate();
}

void SearchView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  Capture(false);
}

void SearchView::Open(int row, bool focus) {
  const Row& r = rows_[row];
  const FileResult& f = results_[r.file];
  if (r.match < 0) {
    g_wb->OpenFile(f.path, -1, -1, -1, focus);
    return;
  }
  const Match& m = f.matches[r.match];
  if (!g_wb->OpenFile(f.path, -1, -1, -1, focus)) return;
  if (EditorGroup* g = g_wb->ActiveGroup()) g->GotoLine(m.line, m.col + 1, m.len, focus);
  if (!focus) Focus();
}

void SearchView::EnsureVisible(int row) {
  if (row < 0) return;
  float page = H() - ListTop(), y = row * RowH();
  if (y < scroll_) scroll_ = y;
  else if (y + RowH() > scroll_ + page) scroll_ = y + RowH() - page;
  Invalidate();
}

bool SearchView::KeyDown(UINT vk, unsigned) {
  if (rows_.empty()) return false;
  switch (vk) {
    case VK_UP:
      if (sel_ <= 0) {
        query_->Focus();
        return true;
      }
      sel_--;
      break;
    case VK_DOWN: sel_ = std::min((int)rows_.size() - 1, sel_ + 1); break;
    case VK_HOME: sel_ = 0; break;
    case VK_END: sel_ = (int)rows_.size() - 1; break;
    case VK_LEFT:
      if (sel_ >= 0) {
        int f = rows_[sel_].file;
        results_[f].collapsed = true;
        Flatten();
        for (int i = 0; i < (int)rows_.size(); i++)
          if (rows_[i].file == f && rows_[i].match < 0) sel_ = i;
      }
      break;
    case VK_RIGHT:
      if (sel_ >= 0 && rows_[sel_].match < 0) {
        results_[rows_[sel_].file].collapsed = false;
        Flatten();
      }
      break;
    case VK_RETURN:
    case VK_SPACE:
      if (sel_ >= 0) {
        if (rows_[sel_].match < 0 && vk == VK_SPACE) {
          results_[rows_[sel_].file].collapsed = !results_[rows_[sel_].file].collapsed;
          Flatten();
        } else Open(sel_, vk == VK_RETURN);
      }
      break;
    default: return false;
  }
  EnsureVisible(sel_);
  return true;
}
