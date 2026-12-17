#include "search.h"

#include <map>
#include <optional>
#include <shlwapi.h>

#include "editor.h"
#include "files.h"
#include "localhistory.h"
#include "settings.h"
#include "textio.h"
#include "chrome.h"
#include "workbench.h"

enum { TIMER_DEBOUNCE = 1, TIMER_ANIM = 99 };
constexpr int kMaxMatches = 20000;
constexpr uint64_t kMaxFileSize = 16ull << 20;

SearchView::SearchView() = default;
SearchView::~SearchView() {
  if (cancel_) *cancel_ = true;
  if (replaceCancel_) *replaceCancel_ = true;
}

bool SearchView::CreateView(HWND parent) {
  if (!Create(parent)) return false;
  query_ = std::make_unique<TextInput>();
  query_->Create(hwnd, false, L"搜索");
  replace_ = std::make_unique<TextInput>();
  replace_->Create(hwnd, false, L"替换");
  include_ = std::make_unique<TextInput>();
  include_->Create(hwnd, false, L"要包含的文件 (例如 *.cpp, src)");
  exclude_ = std::make_unique<TextInput>();
  exclude_->Create(hwnd, false, L"要排除的文件 (例如 *.min.js)");
  auto keys = [this](TextInput* in, UINT vk, unsigned mods) {
    if (vk == VK_RETURN && (mods & MOD_CTRL_) && (mods & MOD_ALT_)) {
      if (showReplace_) ReplaceAllInteractive();
      return true;
    }
    if (vk == VK_RETURN) {
      KillTimer(hwnd, TIMER_DEBOUNCE);
      Start();
      return true;
    }
    if (vk == VK_TAB && !(mods & (MOD_CTRL_ | MOD_ALT_))) {
      TabFrom(in, (mods & MOD_SHIFT_) != 0);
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
    if (mods == MOD_ALT_) {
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
  for (TextInput* in : {query_.get(), replace_.get(), include_.get(), exclude_.get()}) {
    in->onKey = [keys, in](UINT vk, unsigned mods) { return keys(in, vk, mods); };
    in->onFocus = [this](bool) { Invalidate(); };
  }
  query_->onChange = [this] { Schedule(); };
  include_->onChange = [this] { Schedule(); };
  exclude_->onChange = [this] { Schedule(); };
  replace_->onChange = [this] { Invalidate(); };  // only the preview changes
  opts_.matchCase = settings::GetBool(L"search", L"matchCase", false);
  opts_.word = settings::GetBool(L"search", L"wholeWord", false);
  opts_.regex = settings::GetBool(L"search", L"regex", false);
  include_->SetText(settings::Get(L"search", L"include"));
  exclude_->SetText(settings::Get(L"search", L"exclude"));
  showFilters_ = !include_->Text().empty() || !exclude_->Text().empty();
  showReplace_ = settings::GetBool(L"search", L"showReplace", false);
  return true;
}

// Vertical layout (DIPs): header 0-35, query box 35-65, replace box 69-99 (when shown), filters toggle, include and
// exclude boxes, the summary line, an optional replace status line, then the results list.
static constexpr float kBoxX = 22;  // inputs leave a column on the left for the replace chevron

float SearchView::ListTop() const {
  float top = (showFilters_ ? 178.f : 118.f) + Off();
  if (!status_.empty() && !results_.empty()) top += 18;  // the status gets its own line under the counts
  return top;
}

void SearchView::Layout() {
  if (!query_) return;
  for (auto* t : {query_.get(), replace_.get(), include_.get(), exclude_.get()}) t->ApplyFont(dpi);
  float off = Off();
  query_->Move(Px(kBoxX + 6), Px(39), Px(W() - kBoxX - 6 - 92), Px(22));
  replace_->Show(showReplace_);
  replace_->Move(Px(kBoxX + 6), Px(73), Px(W() - kBoxX - 6 - 50), Px(22));
  include_->Show(showFilters_);
  exclude_->Show(showFilters_);
  include_->Move(Px(kBoxX + 6), Px(99 + off), Px(W() - kBoxX - 6 - 16), Px(22));
  exclude_->Move(Px(kBoxX + 6), Px(129 + off), Px(W() - kBoxX - 6 - 16), Px(22));
}

void SearchView::Resized() { Layout(); }

void SearchView::FocusInput(const wstring& seed) {
  if (!seed.empty() && seed.find(L'\n') == wstring::npos) query_->SetText(seed);
  query_->Focus();
  query_->SelectAll();
}

void SearchView::ShowReplace(bool on, bool focus) {
  if (on != showReplace_) {
    showReplace_ = on;
    settings::SetBool(L"search", L"showReplace", on);
    if (!on && GetFocus() == replace_->hwnd) query_->Focus();
    Layout();
    Invalidate();
  }
  if (on && focus) {
    replace_->Focus();
    replace_->SelectAll();
  }
}

// Tab order: query -> replace -> include -> exclude (hidden inputs are skipped).
void SearchView::TabFrom(TextInput* in, bool back) {
  std::vector<TextInput*> order{query_.get()};
  if (showReplace_) order.push_back(replace_.get());
  if (showFilters_) order.push_back(include_.get()), order.push_back(exclude_.get());
  int i = (int)(std::find(order.begin(), order.end(), in) - order.begin());
  int n = i + (back ? -1 : 1);
  if (n >= 0 && n < (int)order.size()) {
    order[n]->Focus();
    order[n]->SelectAll();
  } else if (!back && !rows_.empty()) {
    Focus();
    sel_ = std::max(0, sel_);
    EnsureVisible(sel_);
  }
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
  // another folder (or a new search): a running replace stops after its current file and must not report into this
  // list; it still resets replacing_ when it reports back
  CancelReplace();
  searchGen_++;
  results_.clear();
  rows_.clear();
  totalMatches_ = filesSearched_ = 0;
  searching_ = capped_ = false;
  error_.clear();
  status_.clear();
  statusBad_ = false;
  sel_ = hover_ = hoverRowAct_ = -1;
  scroll_ = 0;
  Invalidate();
}

void SearchView::Schedule() { SetTimer(hwnd, TIMER_DEBOUNCE, 350, nullptr); }

void SearchView::Timer(UINT_PTR id) {
  if (id == TIMER_ANIM) {
    if (!searching_ && !replacing_) KillTimer(hwnd, TIMER_ANIM);  // Paint kills it too, but not while hidden
    return Invalidate();
  }
  if (id == TIMER_DEBOUNCE) {
    KillTimer(hwnd, TIMER_DEBOUNCE);
    Start();
  }
}

// ---------------------------------------------------------------- matching (shared by search and replace)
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

// Decodes file bytes exactly the way the search reads them; replace must target the same text.
static wstring DecodeText(const string& raw, const TextFormat& f) {
  return f.enc == Enc::UTF8 ? Widen(raw) : Widen(ToUtf8(raw.data(), raw.size(), f));
}

// Finds the matches in one line (without its EOL). `hay` is the line lowered for a case-insensitive plain search
// (else the line itself); `needle` is lowered likewise. Calls add(col, len, regexMatchOrNull) per match.
template <class F>
static void MatchLine(std::wstring_view line, std::wstring_view hay, const std::wregex* re, const wstring& needle,
                      bool word, int& budget, F&& add) {
  if (re) {
    if (line.size() > 100000) return;
    std::wcmatch mr;
    const wchar_t* b = line.data();
    const wchar_t* end = line.data() + line.size();
    const wchar_t* cur = b;
    while (cur <= end && budget > 0 &&
           std::regex_search(cur, end, mr, *re,
                             cur == b ? std::regex_constants::match_default : std::regex_constants::match_prev_avail)) {
      size_t col = (mr[0].first - b), len = mr[0].length();
      add(col, len, &mr);
      cur = mr[0].second + (len == 0 ? 1 : 0);
      if (len == 0 && cur > end) break;
    }
    return;
  }
  for (size_t i = hay.find(needle); i != std::wstring_view::npos && budget > 0; i = hay.find(needle, i + 1)) {
    if (word) {
      bool bw = i == 0 || !IsWordChar(hay[i - 1]);
      bool aw = i + needle.size() >= hay.size() || !IsWordChar(hay[i + needle.size()]);
      if (!bw || !aw) continue;
    }
    add(i, needle.size(), (const std::wcmatch*)nullptr);
    i += needle.size() - 1;
  }
}

static std::vector<wstring> Groups(const std::wcmatch* mr) {
  std::vector<wstring> g;
  if (mr)
    for (size_t i = 1; i < mr->size(); i++) g.push_back((*mr)[i].matched ? (*mr)[i].str() : wstring());
  return g;
}

// Fills the display fields of a match (preview window around the match).
static void SetPreview(SearchView::Match& m, std::wstring_view line, size_t col) {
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
}

// Builds the replacement for one match. Plain mode inserts the text literally (like the editor's replace). Regex
// mode understands the editor's syntax (\0-\9, \n \r \t \a \b \f \v \\) and VS Code's ($1-$99, $&, $0, $$).
static wstring ExpandReplacement(const wstring& repl, bool regex, const wstring& whole,
                                 const std::vector<wstring>& groups) {
  if (!regex) return repl;
  auto group = [&](size_t n) -> wstring { return n == 0 ? whole : n <= groups.size() ? groups[n - 1] : L""; };
  wstring out;
  for (size_t j = 0; j < repl.size(); j++) {
    wchar_t ch = repl[j];
    if (ch == L'\\' && j + 1 < repl.size()) {
      wchar_t nx = repl[j + 1];
      const wchar_t* esc = L"a\ab\bf\fn\nr\rt\tv\v\\\\";
      if (nx >= L'0' && nx <= L'9') {
        out += group(nx - L'0');
        j++;
        continue;
      }
      if (const wchar_t* p = nx ? wcschr(esc, nx) : nullptr; p && ((p - esc) % 2) == 0) {
        out += p[1];
        j++;
        continue;
      }
      out += ch;  // unknown escape: keep the backslash, the next char is processed normally
      continue;
    }
    if (ch == L'$' && j + 1 < repl.size()) {
      wchar_t nx = repl[j + 1];
      if (nx == L'$') {
        out += L'$';
        j++;
        continue;
      }
      if (nx == L'&') {
        out += whole;
        j++;
        continue;
      }
      if (nx >= L'0' && nx <= L'9') {
        // ECMAScript rule: two digits when that group exists, else one
        size_t n = nx - L'0', used = 1;
        if (j + 2 < repl.size() && repl[j + 2] >= L'0' && repl[j + 2] <= L'9') {
          size_t n2 = n * 10 + (repl[j + 2] - L'0');
          if (n2 >= 1 && n2 <= groups.size()) n = n2, used = 2;
        }
        if (n <= groups.size()) {
          out += group(n);
          j += used;
          continue;
        }
      }
    }
    out += ch;
  }
  return out;
}

wstring SearchView::Expanded(const Match& m) const {
  return ExpandReplacement(replace_->Text(), searchedOpts_.regex, m.text, m.groups);
}

// ---------------------------------------------------------------- search worker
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
  wstring text = DecodeText(raw, f);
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
    std::wstring_view line(text.data() + pos, le - pos), h(hay->data() + pos, le - pos);
    MatchLine(line, h, re, needle, job.opts.word, budget, [&](size_t col, size_t len, const std::wcmatch* mr) {
      SearchView::Match m;
      m.line = lineNo;
      m.col = (int)col;
      m.len = (int)len;
      m.text = wstring(line.substr(col, len));
      m.groups = Groups(mr);
      SetPreview(m, line, col);
      fr.matches.push_back(std::move(m));
      budget--;
    });
    pos = e + 1;
  }
}

void SearchView::Start() {
  if (replacing_) {
    // the results are being rewritten; search again once the replace has finished
    pendingSearch_ = true;
    return;
  }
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
  searchedText_ = text;
  searchedOpts_ = opts_;
  searchedRe_ = re;
  searchedInclude_ = job.include;
  searchedExclude_ = job.exclude;
  searchedRoot_ = job.root;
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
        for (auto& f : c) {
          totalMatches_ += (int)f.matches.size();
          results_.push_back(std::move(f));
        }
        filesSearched_ = s;
        capped_ = capped;
        if (done) searching_ = false;
        Flatten();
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

// ---------------------------------------------------------------- replace worker
namespace {
struct ReplTarget {
  wstring path;
  std::vector<SearchView::Match> matches;  // all matches of the file (positions of the kept ones are updated)
  std::vector<char> pick;                  // 1 = replace this one
  wstring skip;                            // set on the UI thread: not touched, with this reason
};
struct ReplaceJob {
  FindOpts opts;
  wstring needle;  // plain search: lowered unless case sensitive (as in the search)
  std::shared_ptr<std::wregex> re;
  wstring repl;
  std::vector<ReplTarget> files;
};
struct ReplaceOut {
  wstring path, error;  // error: nothing was written, the file's rows stay as they were
  int replaced = 0, stale = 0;
  bool wrote = false;
  std::vector<SearchView::Match> remaining;
};

// Lines of a text: start offsets; a line ends before '\n' (and before a '\r' preceding it), as in the search.
std::vector<size_t> LineStarts(const wstring& t) {
  std::vector<size_t> s{0};
  for (size_t i = 0; i < t.size(); i++)
    if (t[i] == L'\n') s.push_back(i + 1);
  return s;
}
std::wstring_view LineAt(const wstring& t, const std::vector<size_t>& starts, size_t idx) {
  size_t b = starts[idx], e = idx + 1 < starts.size() ? starts[idx + 1] - 1 : t.size();
  if (e > b && t[e - 1] == L'\r') e--;
  return std::wstring_view(t.data() + b, e - b);
}

ReplaceOut ReplaceInFile(const ReplaceJob& job, const ReplTarget& rf) {
  ReplaceOut out;
  out.path = rf.path;
  if (!rf.skip.empty()) {
    out.error = rf.skip;
    return out;
  }
  DWORD attr = GetFileAttributesW(rf.path.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES) {
    out.error = L"文件不存在或无法访问";
    return out;
  }
  if (attr & FILE_ATTRIBUTE_READONLY) {
    out.error = L"文件是只读的";
    return out;
  }
  uint64_t mtime = FileTime(rf.path);
  string raw;
  if (!ReadAll(rf.path, raw, kMaxFileSize + 1)) {
    out.error = L"无法读取文件";
    return out;
  }
  if (raw.size() > kMaxFileSize || LooksBinary(raw.data(), std::min<size_t>(raw.size(), 8000))) {
    out.error = L"文件已变为二进制文件或过大";
    return out;
  }
  TextFormat f = DetectFormat(raw.data(), raw.size(), false);
  wstring text = DecodeText(raw, f);
  // Never rewrite a file whose bytes would not survive decoding + encoding unchanged (invalid sequences etc.).
  if (FromUtf8(Narrow(text), f) != raw) {
    out.error = L"文件编码 (" + EncName(f) + L") 无法无损转换，未修改";
    return out;
  }
  // (raw is kept: local history records it right before the file is rewritten)
  std::vector<size_t> starts = LineStarts(text);
  // The file's line ending, for line breaks inside the replacement text.
  size_t firstNl = text.find(L'\n');
  bool crlf = firstNl != wstring::npos && firstNl > 0 && text[firstNl - 1] == L'\r';

  struct Hit {
    size_t col, len;
    std::vector<wstring> groups;
  };
  std::map<int, std::vector<Hit>> lineHits;  // matches of a line now, found exactly as the search does
  auto hitsOf = [&](int line) -> const std::vector<Hit>& {
    auto it = lineHits.find(line);
    if (it != lineHits.end()) return it->second;
    std::vector<Hit>& v = lineHits[line];
    std::wstring_view l = LineAt(text, starts, line - 1);
    wstring lowered;
    std::wstring_view hay = l;
    if (!job.re && !job.opts.matchCase) {
      lowered.assign(l);
      if (!lowered.empty()) CharLowerBuffW(lowered.data(), (DWORD)lowered.size());
      hay = lowered;
    }
    int budget = INT_MAX;
    MatchLine(l, hay, job.re.get(), job.needle, job.opts.word, budget,
              [&](size_t col, size_t len, const std::wcmatch* mr) { v.push_back({col, len, Groups(mr)}); });
    return v;
  };
  // A recorded match still applies when the same text is there and the search would still match it there.
  auto verify = [&](const SearchView::Match& m) -> const Hit* {
    if (m.line < 1 || m.line > (int)starts.size()) return nullptr;
    std::wstring_view l = LineAt(text, starts, m.line - 1);
    if ((size_t)m.col + m.len > l.size() || l.substr(m.col, m.len) != m.text) return nullptr;
    for (const Hit& h : hitsOf(m.line))
      if (h.col == (size_t)m.col && h.len == (size_t)m.len) return &h;
    return nullptr;
  };

  struct Edit {
    size_t at, len;
    wstring with;
  };
  std::vector<Edit> edits;
  std::vector<std::pair<size_t, SearchView::Match>> kept;  // absolute offset in the old text
  for (size_t i = 0; i < rf.matches.size(); i++) {
    const SearchView::Match& m = rf.matches[i];
    const Hit* h = verify(m);
    size_t at = h ? starts[m.line - 1] + m.col : 0;
    if (!rf.pick[i]) {
      if (h) kept.push_back({at, m});  // stale unpicked rows are dropped silently
      continue;
    }
    if (!h) {
      out.stale++;
      continue;
    }
    wstring with = ExpandReplacement(job.repl, job.opts.regex, m.text, h->groups);
    if (crlf && with.find(L'\n') != wstring::npos) {
      wstring w;
      for (size_t k = 0; k < with.size(); k++) {
        if (with[k] == L'\n' && (k == 0 || with[k - 1] != L'\r')) w += L'\r';
        w += with[k];
      }
      with.swap(w);
    }
    edits.push_back({at, (size_t)m.len, std::move(with)});
  }
  std::sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.at < b.at; });
  for (size_t i = 1; i < edits.size(); i++)
    if (edits[i].at < edits[i - 1].at + edits[i - 1].len) {  // cannot happen with search results; be safe
      out.error = L"匹配项重叠，未修改";
      return out;
    }

  wstring result = text;
  if (!edits.empty()) {
    result.clear();
    result.reserve(text.size() + 64);
    size_t pos = 0;
    for (auto& e : edits) {
      result.append(text, pos, e.at - pos);
      result += e.with;
      pos = e.at + e.len;
    }
    result.append(text, pos, wstring::npos);
    string bytes = FromUtf8(Narrow(result), f);
    if (DecodeText(bytes, f) != result) {
      out.error = L"替换文本中有无法用 " + EncName(f) + L" 表示的字符，未修改";
      return out;
    }
    if (FileTime(rf.path) != mtime) {
      out.error = L"文件在替换期间被修改，未修改";
      return out;
    }
    lhist::Snapshot(rf.path, raw, "prereplace");  // local history keeps what is replaced (queued, written later)
    wstring err;
    if (!WriteAtomic(rf.path, bytes, &err)) {
      out.error = L"写入失败: " + err;
      return out;
    }
    out.wrote = true;
    out.replaced = (int)edits.size();
  }
  // Move the kept matches to where they are in the new text.
  std::vector<size_t> nstarts = edits.empty() ? std::move(starts) : LineStarts(result);
  size_t ei = 0;
  ptrdiff_t shift = 0;
  for (auto& [at, m] : kept) {  // kept is in file order
    while (ei < edits.size() && edits[ei].at < at) {
      shift += (ptrdiff_t)edits[ei].with.size() - (ptrdiff_t)edits[ei].len;
      ei++;
    }
    size_t na = (size_t)((ptrdiff_t)at + shift);
    size_t li = std::upper_bound(nstarts.begin(), nstarts.end(), na) - nstarts.begin() - 1;
    SearchView::Match nm = m;
    nm.line = (int)li + 1;
    nm.col = (int)(na - nstarts[li]);
    SetPreview(nm, LineAt(result, nstarts, li), nm.col);
    out.remaining.push_back(std::move(nm));
  }
  return out;
}
}  // namespace

wstring SearchView::Replace(int file, int match, DirtyMode dirtyMode, bool confirm) {
  if (replacing_) return L"正在替换";
  if (!showReplace_) return L"替换未打开";
  if (results_.empty()) return L"没有结果";
  // a search scheduled by typing must not start underneath (or after) the replace
  KillTimer(hwnd, TIMER_DEBOUNCE);
  if (InputsChanged()) {
    // the list shows the results of an earlier query: never replace those; search again and let the user look first
    Start();
    wstring msg = L"搜索条件已更改，已重新搜索。请先检查新的结果，再进行替换。";
    g_wb->Notify(msg, 1);
    return msg;
  }
  if (file >= (int)results_.size() || (file >= 0 && match >= (int)results_[file].matches.size()))
    return L"没有该结果";
  if (file < 0 && searching_) return L"搜索尚未完成";
  const int gen = searchGen_;
  ReplaceJob job;
  job.opts = searchedOpts_;
  job.re = searchedRe_;
  job.needle = searchedOpts_.matchCase ? searchedText_ : Lower(searchedText_);
  job.repl = replace_->Text();
  int count = 0;
  for (int fi = 0; fi < (int)results_.size(); fi++) {
    if (file >= 0 && fi != file) continue;
    const FileResult& fr = results_[fi];
    ReplTarget rf;
    rf.path = fr.path;
    rf.matches = fr.matches;
    rf.pick.assign(fr.matches.size(), match < 0 ? 1 : 0);
    if (match >= 0) rf.pick[match] = 1;
    count += match < 0 ? (int)fr.matches.size() : 1;
    job.files.push_back(std::move(rf));
  }
  if (confirm) {
    wstring repl = job.repl.size() > 60 ? job.repl.substr(0, 60) + L"…" : job.repl;
    wstring q = job.repl.empty()
                    ? Format(L"将删除 %s 个文件中的 %s 处匹配项。", FormatCount(job.files.size()).c_str(),
                             FormatCount(count).c_str())
                    : Format(L"将把 %s 个文件中的 %s 处匹配项替换为 \"%s\"。", FormatCount(job.files.size()).c_str(),
                             FormatCount(count).c_str(), repl.c_str());
    if (capped_) q += L"\n\n结果过多已截断：只替换列出的匹配项。";
    // (ApplyReplace keeps each file's content in local history first, lhist::Snapshot "prereplace": text files up to
    // [history] maxFileKB, while history is on)
    if (lhist::Enabled() && !g_wb->root.empty()) {
      int kb = std::clamp(settings::GetInt(L"history", L"maxFileKB", 4096), 1, 65536);
      wstring limit = kb % 1024 == 0 ? Format(L"%d MB", kb / 1024) : Format(L"%d KB", kb);
      q += L"\n\n更改会直接写入磁盘 (不在编辑器的撤销记录中)。替换前的内容会先保存到本地历史，可以找回：在资源管理器中右键文件 → "
           L"查看本地历史。(大于 " + limit + L" 的文件除外。)\n\n是否继续？";
    } else q += L"\n\n更改会直接写入磁盘，无法撤销。(本地历史已关闭，替换前的内容不会保存。)\n\n是否继续？";
    if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING) != IDOK) return L"已取消";
  }
  // Open documents with unsaved changes: never write underneath them.
  auto dirtyDocs = [&] {
    std::vector<ReplTarget*> v;
    for (auto& rf : job.files)
      if (DocPtr d = g_wb->FindDoc(rf.path); d && d->dirty) v.push_back(&rf);
    return v;
  };
  auto dirty = dirtyDocs();
  if (!dirty.empty() && dirtyMode == DirtyMode::Ask) {
    wstring q = Format(L"%d 个文件有未保存的更改:\n", (int)dirty.size());
    for (size_t i = 0; i < dirty.size() && i < 10; i++) q += L"\n" + PathRel(dirty[i]->path, g_wb->root);
    if (dirty.size() > 10) q += L"\n...";
    q += L"\n\n是否先保存所有文件再替换？\n\n是: 保存后替换\n否: 跳过这些文件\n取消: 不替换";
    int r = g_wb->Ask(q, MB_YESNOCANCEL | MB_ICONWARNING);
    if (r == IDCANCEL) return L"已取消";
    dirtyMode = r == IDYES ? DirtyMode::Save : DirtyMode::Skip;
  }
  if (!dirty.empty() && dirtyMode == DirtyMode::Save) {
    g_wb->SaveAll();
    dirty = dirtyDocs();  // whatever could not be saved is skipped
  }
  for (ReplTarget* rf : dirty) rf->skip = L"有未保存的更改，已跳过";
  // the dialogs above run message loops: if the results were cleared / searched again meanwhile, the job is stale
  KillTimer(hwnd, TIMER_DEBOUNCE);
  if (replacing_) return L"正在替换";
  if (gen != searchGen_ || InputsChanged()) {
    wstring msg = L"搜索结果已更改，未替换。请检查新的结果后重试。";
    g_wb->Notify(msg, 1);
    return msg;
  }

  replacing_ = true;
  pendingSearch_ = false;
  replaceTotal_ = (int)job.files.size();
  replaceDone_ = std::make_shared<std::atomic<int>>(0);
  auto token = std::make_shared<std::atomic<bool>>(false);
  replaceCancel_ = token;
  hoverRowAct_ = -1;
  // cancelled: stopped early (CancelReplace / Clear); the files not reached keep their rows as they were
  auto finish = [this, gen](std::vector<ReplaceOut> outs, bool cancelled) {
    replacing_ = false;
    bool same = gen == searchGen_;  // false: the list was cleared meanwhile (another folder): leave it alone
    std::map<wstring, int> index;
    if (same)
      for (int i = 0; i < (int)results_.size(); i++) index[results_[i].path] = i;
    int replaced = 0, filesChanged = 0, stale = 0;
    std::vector<wstring> failed;
    for (auto& o : outs) {
      if (!o.error.empty()) {
        failed.push_back(PathRel(o.path, g_wb->root) + L": " + o.error);
        continue;
      }
      replaced += o.replaced;
      stale += o.stale;
      if (o.wrote) {
        filesChanged++;
        // reload a clean open document now instead of waiting for the file watcher
        if (DocPtr d = g_wb->FindDoc(o.path); d && !d->dirty) g_wb->ReloadIfChanged(d.get());
      }
      auto it = index.find(o.path);
      if (it != index.end()) results_[it->second].matches = std::move(o.remaining);
    }
    wstring st = replaced ? Format(L"已在 %d 个文件中替换 %d 处。", filesChanged, replaced) : wstring(L"未替换任何内容。");
    if (cancelled) st = L"替换已停止。" + st;
    if (stale) st += Format(L" %d 处因文件已更改而跳过。", stale);
    if (!failed.empty()) st += Format(L" %d 个文件未修改。", (int)failed.size());
    if (same) {
      std::erase_if(results_, [](const FileResult& f) { return f.matches.empty(); });
      totalMatches_ = 0;
      for (auto& f : results_) totalMatches_ += (int)f.matches.size();
      hover_ = hoverRowAct_ = -1;
      Flatten();
      float maxS = std::max(0.f, rows_.size() * RowH() - (H() - ListTop()));
      scroll_ = std::clamp(scroll_, 0.f, maxS);
      status_ = st;
      statusBad_ = cancelled || stale || !failed.empty();
    }
    if (!failed.empty()) {
      wstring msg = Format(L"替换时有 %d 个文件未修改:", (int)failed.size());
      for (size_t i = 0; i < failed.size() && i < 8; i++) msg += L"\n" + failed[i];
      if (failed.size() > 8) msg += Format(L"\n... 以及另外 %d 个", (int)(failed.size() - 8));
      g_wb->Notify(msg, 2);
    } else if (stale) {
      g_wb->Notify(Format(L"%d 处匹配项在搜索后已在磁盘上更改，已跳过。请重新搜索。", stale), 1);
    } else if (cancelled) {
      g_wb->Notify(st, 1);
    }
    Invalidate();
    if (pendingSearch_) {  // a search was requested meanwhile; keep showing what the replace did
      pendingSearch_ = false;
      wstring keep = status_;
      bool bad = statusBad_;
      Start();
      if (same) status_ = keep, statusBad_ = bad;
    }
  };
  if (job.files.size() <= 1) {
    // one file: quick, and done before any document can change underneath
    std::vector<ReplaceOut> outs;
    for (auto& rf : job.files) outs.push_back(ReplaceInFile(job, rf));
    finish(std::move(outs), false);
    return L"";
  }
  Invalidate();
  auto done = replaceDone_;
  std::weak_ptr<int> life = life_;
  std::thread([job = std::move(job), token, done, finish, life]() mutable {
    // a cancel takes effect between files only: a file is either written completely (atomically) or not touched
    std::vector<ReplaceOut> outs;
    bool stopped = false;
    for (auto& rf : job.files) {
      if (*token) {
        stopped = true;
        break;
      }
      outs.push_back(ReplaceInFile(job, rf));
      ++*done;
    }
    // always report back (replacing_ must be reset), unless the view itself is gone
    RunOnUI([life, finish, stopped, outs = std::move(outs)]() mutable {
      if (life.expired()) return;
      finish(std::move(outs), stopped);
    });
  }).detach();
  return L"";
}

void SearchView::CancelReplace() {
  if (!replacing_ || !replaceCancel_ || *replaceCancel_) return;
  *replaceCancel_ = true;
  Invalidate();
}

bool SearchView::InputsChanged() const {
  return query_->Text() != searchedText_ || opts_.matchCase != searchedOpts_.matchCase ||
         opts_.word != searchedOpts_.word || opts_.regex != searchedOpts_.regex ||
         include_->Text() != searchedInclude_ || exclude_->Text() != searchedExclude_ || !IEq(g_wb->root, searchedRoot_);
}

int SearchView::FindRow(const wstring& path, const Match* m) const {
  for (int i = 0; i < (int)rows_.size(); i++) {
    const Row& r = rows_[i];
    if (results_[r.file].path != path || (r.match < 0) != !m) continue;
    if (!m) return i;
    const Match& x = results_[r.file].matches[r.match];
    if (x.line == m->line && x.col == m->col && x.len == m->len && x.text == m->text) return i;
  }
  return -1;
}

void SearchView::ReplaceAllInteractive() {
  if (!CanReplace() || searching_) return;
  Replace(-1, -1, DirtyMode::Ask, true);
}

void SearchView::Dismiss(int row) {
  if (row < 0 || row >= (int)rows_.size() || replacing_) return;
  Row r = rows_[row];
  FileResult& f = results_[r.file];
  if (r.match < 0) {
    totalMatches_ -= (int)f.matches.size();
    results_.erase(results_.begin() + r.file);
  } else {
    f.matches.erase(f.matches.begin() + r.match);
    totalMatches_--;
    if (f.matches.empty()) results_.erase(results_.begin() + r.file);
  }
  hover_ = hoverRowAct_ = -1;
  Flatten();
  Invalidate();
}

// ---------------------------------------------------------------- test hook
wstring SearchView::Remote(const wstring& op, const wstring& arg) {
  auto findFile = [&](const wstring& rel) {
    wstring r = rel;
    std::replace(r.begin(), r.end(), L'/', L'\\');
    for (int i = 0; i < (int)results_.size(); i++)
      if (IEq(PathRel(results_[i].path, g_wb->root), r)) return i;
    return -1;
  };
  if (op == L"query") {
    query_->SetText(arg);
    KillTimer(hwnd, TIMER_DEBOUNCE);
    return L"ok";
  }
  if (op == L"replace") {
    replace_->SetText(arg);
    Invalidate();
    return L"ok";
  }
  if (op == L"include" || op == L"exclude") {
    (op == L"include" ? include_ : exclude_)->SetText(arg);
    KillTimer(hwnd, TIMER_DEBOUNCE);
    if (!arg.empty() && !showFilters_) showFilters_ = true, Layout();
    return L"ok";
  }
  if (op == L"filters") {
    showFilters_ = arg == L"1";
    Layout();
    Invalidate();
    return L"ok";
  }
  if (op == L"opts") {  // any of c w r, e.g. "cr"; "-" for none
    opts_.matchCase = arg.find(L'c') != wstring::npos;
    opts_.word = arg.find(L'w') != wstring::npos;
    opts_.regex = arg.find(L'r') != wstring::npos;
    Invalidate();
    return L"ok";
  }
  if (op == L"showReplace") {
    ShowReplace(arg == L"1", false);
    return L"ok";
  }
  if (op == L"focus") {  // query|replace|include|exclude|list
    if (arg == L"replace") replace_->Focus();
    else if (arg == L"include") include_->Focus();
    else if (arg == L"exclude") exclude_->Focus();
    else if (arg == L"list") Focus();
    else query_->Focus();
    return L"ok";
  }
  if (op == L"focused") {
    HWND f = GetFocus();
    return f == query_->hwnd ? L"query" : f == replace_->hwnd ? L"replace" : f == include_->hwnd ? L"include"
           : f == exclude_->hwnd ? L"exclude" : f == hwnd ? L"list" : L"other";
  }
  if (op == L"tab") {  // Tab / Shift+Tab ("back") from the focused input
    HWND f = GetFocus();
    for (TextInput* in : {query_.get(), replace_.get(), include_.get(), exclude_.get()})
      if (in->hwnd == f) TabFrom(in, arg == L"back");
    return L"ok";
  }
  if (op == L"run") {
    KillTimer(hwnd, TIMER_DEBOUNCE);
    Start();
    return error_.empty() ? L"ok" : L"error: " + error_;
  }
  if (op == L"hover") {  // hover <row>: shows the row's hover actions (for screenshots)
    hover_ = arg.empty() ? -1 : _wtoi(arg.c_str());
    Invalidate();
    return L"ok";
  }
  if (op == L"state") {
    wstring s = Format(L"searching=%d replacing=%d files=%d matches=%d showReplace=%d replaceAllEnabled=%d status=%s",
                       (int)searching_, (int)replacing_, (int)results_.size(), totalMatches_, (int)showReplace_,
                       (int)(CanReplace() && !searching_), status_.c_str());
    int lines = 0;
    for (auto& f : results_) {
      if (lines++ > 120) break;
      s += L"\n" + PathRel(f.path, g_wb->root) + Format(L" (%d)", (int)f.matches.size());
      for (auto& m : f.matches) {
        if (lines++ > 120) break;
        s += Format(L"\n  %d:%d [%s]", m.line, m.col + 1, m.text.c_str());
        if (showReplace_) {
          wstring e;
          for (wchar_t ch : Expanded(m))
            e += ch == L'\n' ? L"\\n" : ch == L'\r' ? L"\\r" : ch == L'\t' ? L"\\t" : wstring(1, ch);
          s += L" -> [" + e + L"]";
        }
      }
    }
    return s;
  }
  if (op == L"cancelReplace") return CancelReplace(), L"ok";
  if (op == L"clear") return Clear(), L"ok";  // as on a folder switch
  if (op == L"replaceAllAsk") {  // the real command path, with its dialogs
    ReplaceAllInteractive();
    return L"ok";
  }
  // replaceAll [save|skip]: no confirmation; open documents with unsaved changes are skipped unless "save"
  DirtyMode dm = arg == L"save" || arg.ends_with(L" save") ? DirtyMode::Save : DirtyMode::Skip;
  wstring err;
  if (op == L"replaceAll") err = Replace(-1, -1, dm, false);
  else if (op == L"replaceFile" || op == L"replaceMatch" || op == L"dismiss") {
    // <relpath> [index]: the index (0-based within the file) is the last word for replaceMatch / dismiss
    wstring rel = arg;
    int idx = -1;
    if (op != L"replaceFile") {
      size_t sp = arg.find_last_of(L' ');
      if (sp != wstring::npos && iswdigit(arg[sp + 1])) idx = _wtoi(arg.c_str() + sp + 1), rel = arg.substr(0, sp);
    }
    if (op == L"replaceFile" && rel.ends_with(L" save")) rel = rel.substr(0, rel.size() - 5);
    int fi = findFile(rel);
    if (fi < 0) return L"error: no results for " + rel;
    if (op == L"replaceMatch" && idx < 0) return L"error: replaceMatch <relpath> <index>";
    if (op == L"dismiss") {
      for (int r = 0; r < (int)rows_.size(); r++)
        if (rows_[r].file == fi && rows_[r].match == idx) {
          Dismiss(r);
          return L"ok";
        }
      return L"error: row not visible";
    }
    err = Replace(fi, idx, dm, false);
  } else return L"error: unknown search op " + op;
  return err.empty() ? L"ok" : L"error: " + err;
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
  if (hover_ >= (int)rows_.size()) hover_ = -1;
}

// Shown in a preview: line breaks and tabs of a replacement as visible single characters.
static wstring OneLine(const wstring& s) {
  wstring o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == L'\r' && i + 1 < s.size() && s[i + 1] == L'\n') continue;
    o += s[i] == L'\n' || s[i] == L'\r' ? L'↵' : s[i] == L'\t' ? L' ' : s[i];
  }
  return o;
}

std::vector<int> SearchView::RowActs(int row) const {
  std::vector<int> v;
  if (row < 0 || row >= (int)rows_.size() || replacing_) return v;
  if (row != hover_ && !(row == sel_ && HasFocus())) return v;
  if (showReplace_) v.push_back(ACT_REPLACE);
  v.push_back(ACT_DISMISS);
  return v;
}

// Row action buttons sit at the right end of the row: 20x20, 2 apart.
static float ActX(float w, int i, int n) { return w - 14 - (n - i) * 22; }

int SearchView::HitRowAct(float x, float y) const {
  int r = HitRow(y);
  auto acts = RowActs(r);
  for (int i = 0; i < (int)acts.size(); i++) {
    float ax = ActX(W(), i, (int)acts.size());
    if (x >= ax && x < ax + 20) return acts[i];
  }
  return -1;
}

void SearchView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  float off = Off();
  c.Fill(0, 0, W(), H(), t.sideBg);
  c.Text(L"搜索", 20, 0, W() - 120, 35, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
  const wchar_t acts[3] = {ic::Refresh, ic::ClearAll, ic::CollapseAll};
  for (int i = 0; i < 3; i++) {
    float x = W() - 80 + i * 24;
    bool disabled = i == 1 && replacing_;
    if (hoverAction_ == i && !disabled) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
    c.Icon(acts[i], x + 10, 17, disabled ? t.fgDisabled : t.fg);
  }
  auto box = [&](float x, float y, TextInput* in, float w) {
    c.Fill(x, y, w, 30, t.inputBg);
    c.Stroke(x + 0.5f, y + 0.5f, w - 1, 29, GetFocus() == in->hwnd ? t.focusBorder : t.inputBorder);
  };
  // replace toggle: a chevron spanning the query (and replace) rows
  if (hoverToggle_ == 4) c.FillRound(3, 35, 16, 30 + off, 3, t.hover);
  c.Icon(showReplace_ ? ic::ChevronDown : ic::ChevronRight, 11, 50 + off / 2, t.fg, gfx::Role::IconSmall);
  // query box with toggles
  box(kBoxX, 35, query_.get(), W() - kBoxX - 10);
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
  // replace box with the replace-all button beside it
  if (showReplace_) {
    box(kBoxX, 69, replace_.get(), W() - kBoxX - 38);
    bool en = CanReplace() && !searching_;
    if (en && hoverToggle_ == 5) c.FillRound(W() - 34, 72, 24, 24, 4, t.hover);
    c.Icon(ic::ReplaceAll, W() - 22, 84, en ? t.fg : t.fgDisabled);
  }
  // filters toggle
  c.Icon(showFilters_ ? ic::ChevronDown : ic::ChevronRight, 30, 80 + off, t.fgMuted, gfx::Role::IconSmall);
  c.Text(L"包含/排除的文件", 40, 70 + off, W() - 50, 20, hoverToggle_ == 3 ? t.fg : t.fgMuted,
         gfx::Fmt(gfx::Role::UISmall));
  if (showFilters_) {
    box(kBoxX, 95 + off, include_.get(), W() - kBoxX - 10);
    box(kBoxX, 125 + off, exclude_.get(), W() - kBoxX - 10);
  }
  // summary (and the outcome of the last replace)
  float sy = (showFilters_ ? 154.f : 94.f) + off;
  wstring sum, line2;
  bool sumBad = !error_.empty();
  if (!error_.empty()) sum = error_;
  else if (replacing_) {
    int done = replaceDone_ ? replaceDone_->load() : 0;
    bool stopping = replaceCancel_ && *replaceCancel_;
    sum = Format(stopping ? L"正在停止替换... %d / %d 个文件" : L"正在替换... %d / %d 个文件", done, replaceTotal_);
  } else if (searching_) sum = Format(L"正在搜索... 已检查 %s 个文件", FormatCount(filesSearched_).c_str());
  else if (results_.empty() && !status_.empty()) sum = status_, sumBad = statusBad_;
  else if (!query_->Text().empty() && results_.empty() && filesSearched_ > 0) sum = L"未找到结果。";
  else if (!results_.empty())
    sum = Format(L"%s 个文件中有 %s 个结果%s", FormatCount(results_.size()).c_str(), FormatCount(totalMatches_).c_str(),
                 capped_ ? L" (结果过多，已截断)" : L"");
  if (!sum.empty()) c.Text(sum, 20, sy, W() - 30, 20, sumBad ? t.gitDeleted : t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
  if (!status_.empty() && !results_.empty())
    c.Text(status_, 20, sy + 18, W() - 30, 20, statusBad_ ? t.gitModified : t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
  float top = ListTop(), rh = RowH();
  if (searching_ || replacing_) {
    float p = (float)((NowMs() / 8) % 200) / 200.f;
    if (replacing_ && replaceTotal_ > 0)  // determinate: share of files done
      c.Fill(0, top - 2, W() * std::min(1.f, (replaceDone_ ? replaceDone_->load() : 0) / (float)replaceTotal_), 2,
             t.accent);
    else c.Fill(W() * p * 0.8f, top - 2, W() * 0.2f, 2, t.accent);
    SetTimer(hwnd, TIMER_ANIM, 50, nullptr);
  } else KillTimer(hwnd, TIMER_ANIM);
  // rows
  c.PushClip(0, top, W(), H() - top);
  int first = std::max(0, (int)(scroll_ / rh));
  auto* fmt = gfx::Fmt(gfx::Role::UI);
  for (int i = first; i < (int)rows_.size(); i++) {
    float y = top + i * rh - scroll_;
    if (y > H()) break;
    const Row& r = rows_[i];
    const FileResult& f = results_[r.file];
    if (i == sel_) c.Fill(0, y, W(), rh, HasFocus() ? t.selected : t.selectedInactive);
    else if (i == hover_) c.Fill(0, y, W(), rh, t.hover);
    auto ra = RowActs(i);
    float right = ra.empty() ? W() - 8 : ActX(W(), 0, (int)ra.size()) - 4;  // text stops before the actions
    if (r.match < 0) {
      c.Icon(f.collapsed ? ic::ChevronRight : ic::ChevronDown, 12, y + rh / 2, t.fg, gfx::Role::IconSmall);
      wstring name = PathName(f.path);
      float nw = gfx::TextWidth(name, fmt);
      float nameEnd = ra.empty() ? W() - 70 : right - 24;
      c.Text(name, 24, y, nameEnd - 24, rh, t.fg, fmt);
      wstring dir = PathRel(PathParent(f.path), g_wb->root);
      float dx = 24 + nw + 6;
      if (!dir.empty() && dx + 10 < nameEnd)
        c.Text(dir, dx, y, nameEnd - dx, rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
      if (ra.empty()) {
        wstring n = std::to_wstring(f.matches.size());
        float bw = std::max(18.f, gfx::TextWidth(n, gfx::Fmt(gfx::Role::UISmall)) + 10);
        c.FillRound(W() - 14 - bw, y + 3, bw, rh - 6, (rh - 6) / 2, t.badgeBg);
        c.Text(n, W() - 14 - bw, y + 3, bw, rh - 6, t.badgeFg, gfx::Fmt(gfx::Role::UISmall),
               DWRITE_TEXT_ALIGNMENT_CENTER);
      }
    } else {
      const Match& m = f.matches[r.match];
      // preview: text before, the match (struck through when replacing), the replacement, text after
      size_t ps = std::min<size_t>(m.pvStart, m.preview.size());
      wstring before = m.preview.substr(0, ps);
      wstring hit = m.preview.substr(ps, m.len);
      wstring after = ps + m.len < m.preview.size() ? m.preview.substr(ps + m.len) : L"";
      float x = 36;
      auto seg = [&](const wstring& s, D2D1_COLOR_F bg, bool hasBg, bool strike) {
        if (s.empty() || x >= right) return;
        float w = gfx::TextWidth(s, fmt), vis = std::min(w, right - x);
        if (hasBg) c.Fill(x, y + 3, vis, rh - 6, bg);
        c.Text(s, x, y, right - x, rh, t.fg, fmt);
        if (strike) c.Line(x, y + rh / 2 + 0.5f, x + vis, y + rh / 2 + 0.5f, t.fg);
        x += w;
      };
      seg(before, {}, false, false);
      if (showReplace_) {
        seg(hit, Alpha(t.gitDeleted, t.dark ? 0.35f : 0.25f), true, true);
        seg(OneLine(Expanded(m)), Alpha(t.gitAdded, t.dark ? 0.35f : 0.25f), true, false);
      } else seg(hit, Alpha(Hex(g_theme.edFindMatch), 0.55f), true, false);
      seg(after, {}, false, false);
    }
    // hover actions
    for (int k = 0; k < (int)ra.size(); k++) {
      float ax = ActX(W(), k, (int)ra.size());
      if (i == hover_ && hoverRowAct_ == ra[k]) c.FillRound(ax, y + 1, 20, 20, 3, t.hover);
      wchar_t g = ra[k] == ACT_DISMISS ? ic::Close : r.match < 0 ? ic::ReplaceAll : ic::Replace;
      c.Icon(g, ax + 10, y + rh / 2, t.fg, gfx::Role::IconSmall);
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

// 0-2 option toggles, 3 filters toggle, 4 replace toggle, 5 replace-all button
int SearchView::HitToggle(float x, float y) const {
  float off = Off();
  if (y >= 39 && y < 61) {
    for (int i = 0; i < 3; i++) {
      float tx = W() - 12 - 72 + i * 24;
      if (x >= tx && x < tx + 22) return i;
    }
  }
  if (x >= 2 && x < 20 && y >= 35 && y < 65 + off) return 4;
  if (showReplace_ && x >= W() - 34 && x < W() - 10 && y >= 72 && y < 96) return 5;
  if (y >= 70 + off && y < 90 + off && x >= 20 && x < 172) return 3;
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
  int old = hover_;
  hover_ = h;  // the row actions shown depend on the hovered row
  int ra = h >= 0 ? HitRowAct(x, y) : -1;
  hover_ = old;
  if (h != hover_ || tg != hoverToggle_ || a != hoverAction_ || ra != hoverRowAct_) {
    hover_ = h, hoverToggle_ = tg, hoverAction_ = a, hoverRowAct_ = ra;
    Invalidate();
    static const wchar_t* tt[6] = {L"区分大小写 (Alt+C)", L"全字匹配 (Alt+W)", L"使用正则表达式 (Alt+R)",
                                   L"切换包含/排除的文件", L"切换替换", L"全部替换 (Ctrl+Alt+Enter)"};
    static const wchar_t* at[3] = {L"刷新", L"清除搜索结果", L"全部折叠"};
    if (tg >= 0 && tg != 3) ShowTip(hwnd, tt[tg]);
    else if (a >= 0) ShowTip(hwnd, at[a]);
    else if (ra == ACT_REPLACE) ShowTip(hwnd, rows_[h].match < 0 ? L"全部替换 (此文件)" : L"替换");
    else if (ra == ACT_DISMISS) ShowTip(hwnd, L"移除 (Delete)");
    else if (h >= 0 && rows_[h].match < 0) ShowTip(hwnd, results_[rows_[h].file].path);
    else HideTip();
  }
}

void SearchView::MouseLeave() {
  hover_ = hoverToggle_ = hoverAction_ = hoverRowAct_ = -1;
  HideTip();
  Invalidate();
}

void SearchView::Wheel(float n, bool, unsigned) {
  float maxS = std::max(0.f, rows_.size() * RowH() - (H() - ListTop()));
  scroll_ = std::clamp(scroll_ - n * RowH() * 3, 0.f, maxS);
  hover_ = hoverRowAct_ = -1;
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
  if (tg >= 0 && b == 0) {
    if (tg == 0) opts_.matchCase = !opts_.matchCase;
    else if (tg == 1) opts_.word = !opts_.word;
    else if (tg == 2) opts_.regex = !opts_.regex;
    else if (tg == 3) {
      showFilters_ = !showFilters_;
      Layout();
      if (showFilters_) include_->Focus();
    } else if (tg == 4) ShowReplace(!showReplace_);
    else if (tg == 5) ReplaceAllInteractive();
    Invalidate();
    if (tg < 3) Start();
    return;
  }
  int a = HitAction(x, y);
  if (a == 0) return Start();
  if (a == 1) {
    if (replacing_) return;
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
  if (b == 0) {
    int ra = HitRowAct(x, y);
    if (ra == ACT_DISMISS) return Dismiss(r);
    if (ra == ACT_REPLACE) {
      Replace(rows_[r].file, rows_[r].match, DirtyMode::Ask, false);
      return;
    }
  }
  Focus();
  sel_ = r;
  if (b == 1) {
    bool canRepl = showReplace_ && !replacing_;
    bool isFile = rows_[r].match < 0;
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, L"打开");
    AppendMenuW(m, MF_STRING, 2, L"复制路径");
    AppendMenuW(m, MF_STRING, 3, L"在文件资源管理器中显示");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (canRepl) AppendMenuW(m, MF_STRING, 4, isFile ? L"全部替换 (此文件)" : L"替换");
    AppendMenuW(m, MF_STRING | (replacing_ ? MF_GRAYED : 0), 5, L"移除\tDelete");
    POINT p;
    GetCursorPos(&p);
    // the menu runs a message loop: a search may restart (debounce timer) and rebuild the rows meanwhile, so remember
    // what was clicked and look it up again afterwards
    const wstring path = results_[rows_[r].file].path;
    std::optional<Match> key;
    if (!isFile) key = results_[rows_[r].file].matches[rows_[r].match];
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
    DestroyMenu(m);
    if (cmd == 2) SetClipboardText(hwnd, path);
    else if (cmd == 3) RevealInExplorer(path);
    else if (cmd) {
      r = FindRow(path, key ? &*key : nullptr);
      if (r < 0) return;  // gone from the results
      sel_ = r;
      if (cmd == 1) Open(r, true);
      else if (cmd == 4) Replace(rows_[r].file, rows_[r].match, DirtyMode::Ask, false);
      else if (cmd == 5) Dismiss(r);
    }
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
  const Match m = f.matches[r.match];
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

bool SearchView::KeyDown(UINT vk, unsigned mods) {
  if (vk == VK_RETURN && (mods & MOD_CTRL_) && (mods & MOD_ALT_)) {
    if (showReplace_) ReplaceAllInteractive();
    return true;
  }
  if (vk == VK_TAB && (mods & MOD_SHIFT_)) {  // back to the last visible input
    TextInput* last = showFilters_ ? exclude_.get() : showReplace_ ? replace_.get() : query_.get();
    last->Focus();
    last->SelectAll();
    return true;
  }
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
    case VK_DELETE:
      if (sel_ >= 0) Dismiss(sel_);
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
  if (rows_.empty()) return true;
  EnsureVisible(sel_);
  return true;
}
