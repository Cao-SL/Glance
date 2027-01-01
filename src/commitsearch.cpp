#include "commitsearch.h"
#include <atomic>

#include "chrome.h"
#include "editor.h"
#include "netio.h"
#include "proc.h"
#include "settings.h"
#include "workbench.h"

namespace commitsearch {
namespace {
constexpr DWORD kTimeoutMs = 10 * 60 * 1000;  // -S over a long history takes minutes

enum Key { kMessage, kAuthor, kPath, kCode, kHash, kSince, kUntil };
const struct {
  const wchar_t* name;
  Key key;
} kKeys[] = {{L"消息", kMessage}, {L"message", kMessage}, {L"作者", kAuthor}, {L"author", kAuthor}, {L"文件", kPath},
             {L"file", kPath},    {L"path", kPath},       {L"代码", kCode},   {L"code", kCode},     {L"哈希", kHash},
             {L"hash", kHash},    {L"从", kSince},        {L"since", kSince}, {L"到", kUntil},      {L"until", kUntil}};

bool IsHex(const wstring& s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](wchar_t c) { return c < 128 && isxdigit(c); });
}

// "2026-1-5" / "2026/01/05" as git reads it without guessing; false: no such day
bool Date(const wstring& s, bool end, wstring& out) {
  int y = 0, m = 0, d = 0;
  wchar_t a = 0, b = 0, rest = 0;
  if (swscanf_s(s.c_str(), L"%4d%c%2d%c%2d%c", &y, &a, 1, &m, &b, 1, &d, &rest, 1) != 5 || a != b || (a != L'-' && a != L'/')) return false;
  SYSTEMTIME st{};
  st.wYear = (WORD)y, st.wMonth = (WORD)m, st.wDay = (WORD)d;
  FILETIME ft;
  if (y < 1970 || m < 1 || d < 1 || !SystemTimeToFileTime(&st, &ft)) return false;
  if (y > 2099) y = 2099, m = 12, d = 31;  // (git takes a later one for a time near now, without a word)
  out = Format(L"%04d-%02d-%02d %s", y, m, d, end ? L"23:59:59" : L"00:00:00");
  return true;
}
}  // namespace

bool Parse(const wstring& text, bool regex, Query& q, wstring& error) {
  // a value runs up to the next prefix, so it may hold spaces; what comes first without one is the message
  std::vector<std::pair<Key, wstring>> parts{{kMessage, L""}};
  for (size_t i = 0; i < text.size();) {
    bool word = i == 0 || iswspace(text[i - 1]), hit = false;
    for (auto& k : kKeys) {
      size_t n = wcslen(k.name);
      if (!word || i + n >= text.size() || (text[i + n] != L':' && text[i + n] != L'：') || _wcsnicmp(text.c_str() + i, k.name, n)) continue;
      parts.push_back({k.key, L""});
      i += n + 1;
      hit = true;
      break;
    }
    if (!hit) parts.back().second += text[i++];
  }
  wstring message;
  auto set = [&](wstring& to, const wstring& v, const wchar_t* name) {
    if (!to.empty()) return error = wstring(L"“") + name + L":”只能写一次", false;
    to = v;
    return true;
  };
  for (auto& [key, v0] : parts) {
    wstring v = Trim(v0);
    if (v.empty()) continue;
    switch (key) {
      case kMessage: message += (message.empty() ? L"" : L" ") + v; break;
      case kAuthor: if (!set(q.author, v, L"作者")) return false; break;
      case kPath: if (!set(q.path, v, L"文件")) return false; break;
      case kCode: if (!set(q.code, v, L"代码")) return false; break;
      case kHash: if (!set(q.hash, v, L"哈希")) return false; break;
      case kSince:
      case kUntil:
        if (!Date(v, key == kUntil, key == kSince ? q.since : q.until)) return error = L"日期要写成 2026-01-31 的样子: " + v, false;
        break;
    }
  }
  if (regex) {
    if (!message.empty()) q.words.push_back(message);
  } else {  // words; "several words" in quotes are one
    wstring w;
    bool quoted = false;
    for (wchar_t c : message + L" ") {
      if (c == L'"') quoted = !quoted;
      else if (iswspace(c) && !quoted) {
        if (!w.empty()) q.words.push_back(std::exchange(w, L""));
      } else w += c;
    }
    if (!Trim(w).empty()) q.words.push_back(Trim(w));  // (a quote left open)
  }
  if (!q.hash.empty()) {
    if (!IsHex(q.hash) || q.hash.size() < 4 || q.hash.size() > 64) return error = L"哈希要有 4 位以上的十六进制数字", false;
    if (q.words.size() || q.author.size() || q.path.size() || q.code.size() || q.since.size() || q.until.size())
      return error = L"“哈希:”要单独使用", false;
  }
  if (q.words.empty() && q.author.empty() && q.path.empty() && q.code.empty() && q.hash.empty() && q.since.empty() && q.until.empty())
    return error = L"请输入要搜索的内容", false;
  return true;
}

namespace {
// Always in quotes, unlike QuoteArg (a value can hold a line break or a wildcard)
wstring Arg(const wstring& a) {
  wstring r = L"\"";
  size_t bs = 0;  // backslashes count only before a quote
  for (wchar_t c : a) {
    if (c == L'"') r.append(bs + 1, L'\\');
    bs = c == L'\\' ? bs + 1 : 0;
    r += c;
  }
  r.append(bs, L'\\');
  return r + L'"';
}

const wchar_t* kFormat =
    L" --decorate=full --no-show-signature --no-ext-diff --no-textconv --date=format:\"%Y-%m-%d %H:%M\""
    L" --pretty=format:%H%x09%P%x09%h%x09%ad%x09%an%x09%D%x09%s";

// Everything the user wrote is part of an argument that starts with an option's name, or comes after "--" as a
// pathspec with its magic spelled out: none of it can be taken for an option or a revision.
wstring LogArgs(const Query& q, bool matchCase, bool regex, bool all, bool unborn) {
  wstring a = L"log -n " + std::to_wstring(kMaxHits + 1) + kFormat;
  if (!matchCase) a += L" -i";
  if (!q.words.empty() || !q.author.empty()) a += regex ? L" -E" : L" -F";
  if (q.words.size() > 1) a += L" --all-match";
  for (auto& w : q.words) a += L" " + Arg(L"--grep=" + w);
  if (!q.author.empty()) a += L" " + Arg(L"--author=" + q.author);
  if (!q.code.empty()) a += L" " + Arg((regex ? L"-G" : L"-S") + q.code);
  if (!q.since.empty()) a += L" " + Arg(L"--since=" + q.since);
  if (!q.until.empty()) a += L" " + Arg(L"--until=" + q.until);
  a += !all ? L" HEAD --" : unborn ? L" --branches --remotes --tags --" : L" --branches --remotes --tags HEAD --";
  if (!q.path.empty()) {
    wstring p;
    for (wchar_t c : q.path) {
      if (c == L'\\') c = L'/';
      if (c == L'[') p += L'\\';  // (a folder may be called [id]; * and ? are what they are elsewhere)
      p += c;
    }
    a += L" " + Arg(L":(top,icase)*" + p + L"*");
  }
  return a;
}

struct Job {
  wstring top, hash;  // hash: commits whose id starts with it, before the others
  wstring args;       // of git log; "": only the hash is looked for
};

// `-S` for a text of several lines: git compares bytes, and a repository may hold files with CRLF as well as with LF
wstring LinesArg(const wstring& text) {
  wstring re;
  for (wchar_t c : text) {
    if (c == L'\n') re += L"\r?";
    else if (wcschr(L"\\^$.[|()*+?{", c)) re += L'\\';
    re += c;
  }
  return L"--pickaxe-regex " + Arg(L"-S" + re);
}

std::atomic<int> g_testWait{0};  // remote command `view scm searchdelay <ms>`: a search that lasts

void Work(const Job& j, Run& r) {
  const uint64_t start = NowMs();
  netio::TestDelay(j.top);
  for (int ms = g_testWait; ms > 0 && !r.cancel; ms -= 20) Sleep(20);
  string rest;
  auto take = [&](const char* data, size_t n, bool err) {
    if (err) return;
    std::vector<string> got;
    for (size_t i = 0; i < n; i++) {
      if (data[i] != '\n') rest += data[i];
      else got.push_back(std::exchange(rest, string()));
    }
    if (got.empty()) return;
    std::lock_guard lk(r.mu);
    for (auto& l : got) r.lines.push_back(std::move(l));
  };
  auto run = [&](const wstring& args) {
    rest.clear();
    ProcResult p = RunCancellable(GitCmd(args), j.top, r.cancel, take, kTimeoutMs);
    if (!rest.empty() && p.ok()) take("\n", 1, false);  // (else the line may be cut off)
    return p;
  };
  if (!j.hash.empty()) {
    ProcResult p = Git(j.top, L"rev-parse --disambiguate=" + j.hash);
    ProcResult t = p.ok() && !p.out.empty() ? Git(j.top, L"cat-file --batch-check", &p.out) : ProcResult{};
    wstring ids;
    int n = 0;
    for (size_t a = 0; a < t.out.size() && n < 100;) {
      size_t e = std::min(t.out.find('\n', a), t.out.size());
      string l = t.out.substr(a, e - a);
      if (size_t s = l.find(" commit "); s != string::npos) ids += L" " + Widen(l.substr(0, s)), n++;
      a = e + 1;
    }
    if (n && !r.cancel) run(wstring(L"log --no-walk=unsorted") + kFormat + ids + L" --");
  }
  if (j.args.empty() || r.cancel) return;
  ProcResult p = run(j.args);
  r.code = p.code, r.err = std::move(p.err);
  r.timedOut = !p.ok() && !r.cancel && NowMs() - start >= kTimeoutMs;
}

// git's refusal in a few words
wstring Why(const Run& r) {
  if (r.timedOut) return L"搜索超过 10 分钟，已停止";
  wstring e = Trim(Widen(r.err));
  if (size_t p = e.find(L"fatal: "); p != wstring::npos) e = e.substr(p + 7);
  e = e.substr(0, e.find(L'\n'));
  if (r.err.find("invalid regex") != string::npos || r.err.find("command line, '") != string::npos) {
    size_t p = e.rfind(L": ");
    return L"正则表达式无效: " + (p == wstring::npos ? e : e.substr(p + 2));
  }
  return L"搜索失败: " + (e.empty() ? Format(L"git 退出码 %d", r.code) : e);
}

constexpr float kBoxTop = 3, kBoxH = 28, kLineTop = 34, kLineH = 22;  // from the header's bottom
const struct {
  const wchar_t *text, *tip;
} kChips[] = {
    {L"作者:", L"作者的名字或邮箱里有这段文字"},
    {L"文件:", L"改动过的文件，路径里有这段文字 (可用 * 和 ?)，例如 文件:src/*.cpp"},
    {L"代码:", L"增加或删除了这段代码的提交 (git log -S)；打开“使用正则表达式”时按改动的行匹配 (git log -G)"},
    {L"哈希:", L"提交哈希的开头几位"},
    {L"从:", L"这一天以后的提交，例如 从:2026-01-31"},
    {L"到:", L"这一天以前的提交，例如 到:2026-01-31"},
};
enum { kHitCase, kHitRegex, kHitScope, kHitStop, kHitText, kHitChip = 10 };
}  // namespace
}  // namespace commitsearch

using namespace commitsearch;

float ScmView::SearchH() const { return srch_ && !HistoryCollapsed() ? 58.f : 0.f; }

void ScmView::OpenSearch(bool focus) {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  collapsed_.erase(L"h");
  if (!srch_) {
    auto s = std::make_unique<Search>();
    s->box.Create(hwnd, false, L"搜索提交，按 Enter");
    s->matchCase = settings::GetBool(L"scm", L"searchMatchCase", false);
    s->regex = settings::GetBool(L"scm", L"searchRegex", false);
    s->box.Show(false);
    s->box.onFocus = [this](bool) { Invalidate(); };
    s->box.onChange = [this] {
      if (srch_ && !srch_->setting) srch_->code.clear();  // (the box counts again)
    };
    s->box.onKey = [this](UINT vk, unsigned mods) {
      if (vk == VK_RETURN) return RunSearch(), true;
      if (vk == VK_ESCAPE) return SearchEscape(), true;
      if (vk == VK_TAB || vk == VK_DOWN) {
        if (histStart_ + 1 < (int)rows_.size() && vk == VK_DOWN) sel_ = histStart_ + 1, EnsureRowVisible(sel_);
        Focus();
        return true;
      }
      if (mods == MOD_ALT_ && (vk == 'C' || vk == 'R')) return SearchClick(vk == 'C' ? kHitCase : kHitRegex), true;
      return false;
    };
    s->log = std::move(log_);
    for (auto& c : s->log)
      if (c.loading) c.loading = c.expanded = false;  // (its files arrive while the list is another one)
    s->more = std::exchange(logMore_, false);
    s->loaded = logLoaded_;
    s->scroll = std::exchange(histScroll_, 0.f);
    log_.clear();
    logGen_++;  // a history still being read is not for this list
    srch_ = std::move(s);
    if (sel_ > histStart_) sel_ = -1;
    LoadLog();  // (what the commits' menus need: branches, remotes)
  }
  BuildRows();
  ClampScroll();
  Invalidate();
  if (focus) {
    UpdateWindow(hwnd);  // (the box has its place)
    srch_->box.Focus();
    srch_->box.SelectAll();
  }
}

// Ends the search view. reload: back to the history it replaced (else the repository is another one).
void ScmView::CloseSearch(bool reload) {
  if (!srch_) return;
  KillTimer(hwnd, kSearchTimer);
  bool focus = GetFocus() == srch_->box.hwnd;
  auto s = std::move(srch_);  // (cancels what runs)
  if (sel_ > histStart_) sel_ = -1;
  if (reload) {
    log_ = std::move(s->log);
    logMore_ = s->more, logLoaded_ = s->loaded;
    histScroll_ = s->scroll;
    logRaw_.clear();  // it may have moved on meanwhile
    logGen_++;
  } else log_.clear();
  s.reset();
  if (focus) Focus();
  BuildRows();
  if (reload) LoadLog();
  ClampScroll();
  Invalidate();
}

void ScmView::SearchEscape() {
  if (!srch_) return;
  if (srch_->run) return StopSearch();
  // (not from inside the box's own message: it goes too)
  RunOnUI([this] { CloseSearch(true); });
}

void ScmView::StopSearch() {
  if (!srch_ || !srch_->run) return;
  SearchTake();
  srch_->run->cancel = true;
  srch_->run.reset();
  srch_->status = Search::Stopped;
  KillTimer(hwnd, kSearchTimer);
  Invalidate();
}

// The commits that changed how often `text` (of the file `path`) occurs: the oldest is the one that brought it in
void ScmView::SearchCode(const wstring& path, string text) {
  OpenSearch(false);
  if (!srch_) return;
  wstring rel = PathRel(path, state_->top);
  std::replace(rel.begin(), rel.end(), L'\\', L'/');
  string one = text.substr(0, 200);
  for (auto& c : one)
    if (c == '\n' || c == '\t') c = ' ';
  srch_->setting = true;
  wstring shown = Trim(Widen(one));
  srch_->box.SetText(L"代码:" + shown + L" 文件:" + rel);
  srch_->setting = false;
  srch_->code = std::move(text);
  srch_->codePath = rel;
  RunSearch();
}

void ScmView::RunSearch() {
  if (!srch_ || !state_ || !state_->repo) return;
  Search& s = *srch_;
  if (s.run) s.run->cancel = true, s.run.reset();
  KillTimer(hwnd, kSearchTimer);
  log_.clear();
  s.seen.clear();
  s.truncated = false;
  s.error.clear();
  histScroll_ = 0;
  if (sel_ > histStart_) sel_ = -1;
  Job j;
  j.top = state_->top;
  if (!s.code.empty()) {
    // --literal-pathspecs: the file's name is a name (--follow takes one file and no pattern)
    j.args = L"--literal-pathspecs log --follow -n " + std::to_wstring(kMaxHits + 1) + kFormat + L" " +
             (s.code.find('\n') == string::npos ? Arg(L"-S" + Widen(s.code)) : LinesArg(Widen(s.code))) + L" HEAD -- " + Arg(s.codePath);
  } else {
    Query q;
    if (!Parse(s.box.Text(), s.regex, q, s.error)) {
      s.status = Search::Failed;
      BuildRows();
      return Invalidate();
    }
    j.hash = q.hash;
    // a pasted hash is meant as one, but it may be in a message too
    if (q.words.size() == 1 && q.words[0].size() >= 7 && q.words[0].size() <= 64 && IsHex(q.words[0]) && q.author.empty() &&
        q.path.empty() && q.code.empty() && q.since.empty() && q.until.empty())
      j.hash = q.words[0];
    if (q.hash.empty()) j.args = LogArgs(q, s.matchCase, s.regex, allBranches_, state_->unborn);
  }
  s.status = Search::Running;
  s.started = NowMs();
  auto run = s.run = std::make_shared<Run>();
  // `run` is kept only by its worker once another search took its place: the view is asked again when it ends
  StartJob([j, run] { Work(j, *run); }, [this, run] { SearchEnded(run); },
           NoMemResult([run] { run->code = kProcNoMemory; }));
  SetTimer(hwnd, kSearchTimer, 100, nullptr);
  BuildRows();
  Invalidate();
}

// What was found since the last call, into the list
void ScmView::SearchTake() {
  Search& s = *srch_;
  std::vector<string> lines;
  {
    std::lock_guard lk(s.run->mu);
    lines.swap(s.run->lines);
  }
  bool added = false;
  for (auto& l : lines) {
    LogCommit c;
    if (!ParseLogLine(Widen(l), c) || !s.seen.insert(c.hash).second) continue;
    if ((int)log_.size() >= kMaxHits) {
      s.truncated = true;
      break;
    }
    log_.push_back(std::move(c));
    added = true;
  }
  if (added) BuildRows();
}

void ScmView::SearchTick() {
  if (!srch_ || !srch_->run) return void(KillTimer(hwnd, kSearchTimer));
  SearchTake();
  Invalidate();
}

void ScmView::SearchEnded(const std::shared_ptr<Run>& run) {
  if (!srch_ || srch_->run != run) return;  // (stopped, or another one took its place)
  SearchTake();
  Search& s = *srch_;
  s.run.reset();
  KillTimer(hwnd, kSearchTimer);
  if (run->code == kProcNoMemory) s.status = Search::Failed, s.error = kNoMemText;
  else if (run->code == 0) s.status = Search::Done;
  else if (state_ && state_->unborn && !allBranches_) s.status = Search::Done;  // (no HEAD to look from)
  else s.status = Search::Failed, s.error = Why(*run);
  Invalidate();
}

wstring ScmView::SearchStatus() const {
  const Search& s = *srch_;
  int n = (int)log_.size();
  switch (s.status) {
    case Search::Idle: return L"";
    case Search::Running: {
      int sec = (int)((NowMs() - s.started) / 1000);
      wstring t = n ? Format(L"正在搜索… %d 个", n) : wstring(L"正在搜索…");
      return sec >= 2 ? t + Format(L" · %d 秒", sec) : t;
    }
    case Search::Failed: return s.error;
    case Search::Stopped: return Format(L"已停止，找到 %d 个", n);
    case Search::Done: break;
  }
  if (s.truncated) return Format(L"前 %d 个，还有更多", n);
  if (n) return Format(L"%d 个提交", n);
  if (state_ && state_->unborn && !allBranches_) return L"还没有提交";
  return s.code.empty() ? L"没有匹配的提交" : L"没有找到，可能还未提交";
}

void ScmView::PlaceSearch() {
  if (!srch_) return;
  Search& s = *srch_;
  bool show = !HistoryCollapsed() && state_ && state_->repo && histStart_ < (int)rows_.size() && W() > 80;
  if (show) {
    float y = Layout().headY + RowH() + kBoxTop + 3;
    RECT r{Px(12), Px(y), Px(12) + Px(std::max(10.f, W() - 24 - 50)), Px(y) + Px(kBoxH - 6)};
    if (!EqualRect(&r, &s.at)) {
      s.at = r;
      s.box.Move(r.left, r.top, r.right - r.left, r.bottom - r.top);
    }
  }
  if (show != s.shown) s.shown = show, s.box.Show(show);
}

int ScmView::HitSearch(float x, float y) const {
  if (!srch_ || SearchH() <= 0) return -1;
  y -= Layout().headY + RowH();
  if (y < 0 || y >= SearchH()) return -1;
  if (y >= kBoxTop && y < kBoxTop + kBoxH) return x >= W() - 58 && x < W() - 34 ? kHitCase : x >= W() - 34 && x < W() - 10 ? kHitRegex : -1;
  if (y < kLineTop || y >= kLineTop + kLineH) return -1;
  auto* f = gfx::Fmt(gfx::Role::UISmall);
  float right = W() - 10 - gfx::TextWidth(allBranches_ ? L"所有分支" : L"当前分支", f);
  if (x >= right - 6) return kHitScope;
  if (srch_->run && x >= right - 14 - gfx::TextWidth(L"停止", f) && x < right - 8) return kHitStop;
  if (srch_->status != Search::Idle) return x < right - 10 ? kHitText : -1;
  float cx = 8;
  for (int i = 0; i < (int)std::size(kChips); i++) {
    float w = gfx::TextWidth(kChips[i].text, f) + 10;
    if (cx + w > right - 10) break;
    if (x >= cx && x < cx + w) return kHitChip + i;
    cx += w + 3;
  }
  return -1;
}

wstring ScmView::SearchTip(int hit) const {
  switch (hit) {
    case kHitCase: return L"区分大小写 (Alt+C)";
    case kHitRegex: return L"使用正则表达式 (Alt+R)";
    case kHitScope: return allBranches_ ? L"在所有分支中搜索。点击改为当前分支" : L"在当前分支中搜索。点击改为所有分支";
    case kHitStop: return L"停止搜索 (Esc)";
    case kHitText: return SearchStatus();
  }
  return hit >= kHitChip ? kChips[hit - kHitChip].tip : L"";
}

void ScmView::SearchClick(int hit) {
  Search& s = *srch_;
  if (hit == kHitCase || hit == kHitRegex) {
    bool& on = hit == kHitCase ? s.matchCase : s.regex;
    on = !on;
    settings::SetBool(L"scm", hit == kHitCase ? L"searchMatchCase" : L"searchRegex", on);
    if (s.status != Search::Idle && s.code.empty()) RunSearch();
  } else if (hit == kHitScope) SetAllBranches(!allBranches_);
  else if (hit == kHitStop) StopSearch();
  else if (hit >= kHitChip) {
    wstring t = s.box.Text();
    s.box.SetText(t + (t.empty() || t.back() == L' ' ? L"" : L" ") + kChips[hit - kHitChip].text);
    s.box.Focus();
  }
  Invalidate();
}

void ScmView::PaintSearch(Canvas& c, float top) {
  const Theme& t = g_theme;
  const Search& s = *srch_;
  auto* f = gfx::Fmt(gfx::Role::UISmall);
  float y = top + kBoxTop;
  c.Fill(8, y, W() - 16, kBoxH, t.inputBg);
  c.Stroke(8.5f, y + 0.5f, W() - 17, kBoxH - 1, GetFocus() == s.box.hwnd ? t.focusBorder : t.inputBorder);
  for (int i = 0; i < 2; i++) {
    float x = W() - 58 + i * 24;
    if (i ? s.regex : s.matchCase) {
      c.FillRound(x, y + 3, 22, 22, 3, Alpha(t.accent, 0.3f));
      c.StrokeRound(x + 0.5f, y + 3.5f, 21, 21, 3, t.accent);
    } else if (s.hover == i) c.FillRound(x, y + 3, 22, 22, 3, t.hover);
    c.Icon(i ? ic::Regex : ic::CaseSensitive, x + 11, y + 14, t.fg, gfx::Role::IconSmall);
  }
  y = top + kLineTop;
  const wchar_t* scope = allBranches_ ? L"所有分支" : L"当前分支";
  float sw = gfx::TextWidth(scope, f), right = W() - 10 - sw;
  c.Text(scope, right, y, sw + 4, kLineH, s.hover == kHitScope ? t.fg : t.link, f);
  if (s.run) {
    float w = gfx::TextWidth(L"停止", f);
    c.Text(L"停止", right - 12 - w, y, w + 4, kLineH, s.hover == kHitStop ? t.fg : t.link, f);
    right -= w + 12;
  }
  if (s.status != Search::Idle) {
    c.Text(SearchStatus(), 12, y, std::max(0.f, right - 20), kLineH, s.status == Search::Failed ? t.gitDeleted : t.fgMuted, f);
  } else {
    float x = 8;
    for (int i = 0; i < (int)std::size(kChips); i++) {
      float w = gfx::TextWidth(kChips[i].text, f) + 10;
      if (x + w > right - 10) break;
      c.FillRound(x, y + 2, w, kLineH - 4, 3, s.hover == kHitChip + i ? t.hover : t.inputBg);
      c.Text(kChips[i].text, x + 5, y, w, kLineH, t.fgMuted, f);
      x += w + 3;
    }
  }
  if (s.run) {
    float p = (float)((NowMs() / 8) % 200) / 200.f;
    c.Fill(W() * p * 0.8f, top + SearchH() - 2, W() * 0.2f, 2, t.accent);
  }
}

// search <text> | searchstate | searchopt case|regex on|off | searchstop | searchclose | searchkey enter|esc
wstring ScmView::SearchRemote(const wstring& op, const wstring& arg) {
  if (op == L"searchdelay") return g_testWait = _wtoi(arg.c_str()), L"ok";
  if (op == L"search") {
    OpenSearch(false);
    if (!srch_) return L"error: no repository";
    if (!arg.empty()) {
      srch_->box.SetText(arg);
      RunSearch();
    }
  } else if (!srch_) return L"no search";
  else if (op == L"searchopt") {
    bool rx = arg.rfind(L"regex", 0) == 0, on = arg.size() > 3 && arg.compare(arg.size() - 3, 3, L" on") == 0;
    if ((rx ? srch_->regex : srch_->matchCase) != on) SearchClick(rx ? kHitRegex : kHitCase);
  } else if (op == L"searchstop") StopSearch();
  else if (op == L"searchclose") return CloseSearch(true), L"ok";
  else if (op == L"searchkey") {
    srch_->box.onKey(arg == L"esc" ? VK_ESCAPE : VK_RETURN, 0);
    if (!srch_) return L"no search";
  }
  static const wchar_t* names[] = {L"idle", L"running", L"done", L"stopped", L"failed"};
  wstring out = wstring(names[srch_->status]) + L" | " + (srch_->status == Search::Running ? L"" : SearchStatus()) + L" | " +
                srch_->box.Text();
  for (auto& c : log_) out += L"\n" + c.abbrev + L" " + c.author + L" " + c.subject;
  return out;
}

// "Git: 查找引入此代码的提交": the selection of the active file
void ScmView::SearchSelection() {
  EditorGroup* g = g_wb->ActiveGroup();
  Doc* d = g ? g->Current() : nullptr;
  if (!d || d->kind != DocKind::Text || d->path.empty()) return g_wb->Notify(L"请先打开仓库中的一个文件。", 1);
  auto st = git::RepoFor(d->path);
  if (!st->repo) return g_wb->Notify(L"此文件不在 Git 仓库中。", 1);
  wstring sel = g->SelectedText();
  sel.erase(std::remove(sel.begin(), sel.end(), L'\r'), sel.end());  // (as git keeps text files)
  while (!sel.empty() && iswspace(sel.back())) sel.pop_back();
  if (Trim(sel).empty()) return g_wb->Notify(L"请先选中一段代码。", 1);
  if (sel.size() > 8000) return g_wb->Notify(L"选中的代码过长 (超过 8000 个字符)，请选短一些、有特点的一段。", 1);
  wstring path = d->path;
  g_wb->ShowSideView(SideView::Scm);
  if (!state_ || !IEq(state_->top, st->top)) {
    for (int i = 0; i < (int)repos_.size(); i++)
      if (IEq(repos_[i]->top, st->top)) {
        SelectRepo(i);
        break;
      }
    if (!state_ || !IEq(state_->top, st->top)) return g_wb->Notify(L"此文件所在的仓库不在源代码管理中。", 1);
  }
  SearchCode(path, Narrow(sel));
}
