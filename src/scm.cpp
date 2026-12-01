#include "scm.h"

#include "proc.h"
#include "quickpick.h"
#include "chrome.h"
#include "workbench.h"
#include "files.h"
#include "settings.h"

// ================================================================ git state
namespace git {
std::function<void()> onChanged;
static const StatePtr s_none = std::make_shared<State>();
static std::vector<StatePtr> s_repos;  // UI thread
static StatePtr s_current = s_none;    // UI thread; one of s_repos or s_none
static std::atomic<bool> s_running{false}, s_again{false}, s_rescan{false};
static wstring s_pendingRoot;
static std::mutex s_mu;
// worker-only cache of the repositories found below the root
static wstring s_scanRoot;
static std::vector<wstring> s_subTops;

const std::vector<StatePtr>& Repos() { return s_repos; }
StatePtr Current() { return s_current; }

StatePtr RepoFor(const wstring& path) {
  StatePtr best = s_none;
  for (auto& r : s_repos)
    if (PathUnder(path, r->top) && r->top.size() >= best->top.size()) best = r;
  return best;
}

bool Select(const wstring& top) {
  if (IEq(top, s_current->top)) return false;
  for (auto& r : s_repos)
    if (IEq(r->top, top)) {
      s_current = r;
      return true;
    }
  return false;
}

bool SelectFor(const wstring& path) {
  StatePtr r = RepoFor(path);
  return r->repo && Select(r->top);
}

wstring RepoName(const State& s) {
  const wstring root = g_wb ? g_wb->root : wstring();
  if (!root.empty() && PathUnder(s.top, root) && !IEq(s.top, root)) return PathRel(s.top, root);
  return PathName(s.top);
}

bool IsInternalPath(const wstring& path) {
  wstring l = Lower(path);
  if (l.find(L"\\.git\\") != wstring::npos) return true;
  return l.size() >= 5 && l.compare(l.size() - 5, 5, L"\\.git") == 0;
}

void Rescan() { s_rescan = true; }

static bool HasDotGit(const wstring& dir) {
  return GetFileAttributesW((dir + L"\\.git").c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Repositories in subdirectories of `root` (like VS Code's git.repositoryScanMaxDepth, a few levels deep).
static std::vector<wstring> ScanSubRepos(const wstring& root) {
  const int kMaxDepth = 3;
  std::vector<wstring> found;
  std::vector<std::pair<wstring, int>> stack{{root, 0}};
  int scanned = 0;
  while (!stack.empty() && scanned < 20000 && found.size() < 64) {
    auto [dir, depth] = std::move(stack.back());
    stack.pop_back();
    scanned++;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) continue;
    do {
      const wchar_t* n = fd.cFileName;
      if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
      if (n[0] == L'.' && (n[1] == 0 || (n[1] == L'.' && n[2] == 0))) continue;
      if (fileindex::IsSkippedDir(n)) continue;
      wstring sub = PathJoin(dir, n);
      if (HasDotGit(sub)) found.push_back(NormPath(sub));
      if (depth + 1 < kMaxDepth) stack.push_back({sub, depth + 1});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  return found;
}

static wchar_t LetterOf(const Change& c) {
  if (c.Conflict()) return L'C';
  if (c.x == L'?') return L'U';
  if (c.x == L'!') return L'I';
  wchar_t l = c.y != L' ' ? c.y : c.x;
  if (l == L'T') l = L'M';
  return l;
}

static int Priority(wchar_t l) {
  switch (l) {
    case L'C': return 5;
    case L'M': return 4;
    case L'R': return 3;
    case L'A': return 3;
    case L'U': return 2;
    case L'D': return 1;
  }
  return 0;
}

static void ParseBranch(const string& line, State& s) {
  // "## main...origin/main [ahead 1, behind 2]" | "## HEAD (no branch)" | "## No commits yet on main"
  wstring l = Widen(line.substr(3));
  if (IStarts(l, L"No commits yet on ")) {
    s.branch = l.substr(18);
    return;
  }
  if (IStarts(l, L"Initial commit on ")) {
    s.branch = l.substr(18);
    return;
  }
  if (IStarts(l, L"HEAD (no branch)")) {
    s.detached = true;
    s.branch = L"HEAD";
    return;
  }
  size_t br = l.find(L" [");
  wstring info = br != wstring::npos ? l.substr(br + 2) : L"";
  if (br != wstring::npos) l = l.substr(0, br);
  size_t dots = l.find(L"...");
  if (dots != wstring::npos) {
    s.upstream = l.substr(dots + 3);
    s.branch = l.substr(0, dots);
  } else s.branch = l;
  size_t a = info.find(L"ahead "), b = info.find(L"behind ");
  if (a != wstring::npos) s.ahead = _wtoi(info.c_str() + a + 6);
  if (b != wstring::npos) s.behind = _wtoi(info.c_str() + b + 7);
}

// Status of one repository. `tops` lists every known repository so that nested ones (which the outer
// repository reports as a single untracked directory) are left to their own entry.
static std::shared_ptr<State> ComputeRepo(const wstring& top, const std::vector<wstring>& tops) {
  auto s = std::make_shared<State>();
  s->top = top;
  ProcResult st = Git(s->top, L"status --porcelain=v1 -z -b -uall");
  if (!st.ok()) return s;
  s->repo = true;
  auto nested = [&](const wstring& p) {
    for (auto& t : tops)
      if (t.size() > top.size() && PathUnder(t, top) && PathUnder(p, t)) return true;
    return false;
  };
  const string& o = st.out;
  size_t p = 0;
  while (p < o.size()) {
    size_t e = o.find('\0', p);
    if (e == string::npos) e = o.size();
    string entry = o.substr(p, e - p);
    p = e + 1;
    if (entry.size() >= 2 && entry[0] == '#' && entry[1] == '#') {
      ParseBranch(entry, *s);
      continue;
    }
    if (entry.size() < 4) continue;
    Change c;
    c.x = (wchar_t)entry[0];
    c.y = (wchar_t)entry[1];
    wstring rel = Widen(entry.substr(3));
    std::replace(rel.begin(), rel.end(), L'/', L'\\');
    if (!rel.empty() && rel.back() == L'\\') rel.pop_back();
    c.path = PathJoin(s->top, rel);
    if (c.x == L'R' || c.x == L'C') {
      size_t e2 = o.find('\0', p);
      if (e2 == string::npos) e2 = o.size();
      wstring orig = Widen(o.substr(p, e2 - p));
      std::replace(orig.begin(), orig.end(), L'/', L'\\');
      c.orig = PathJoin(s->top, orig);
      p = e2 + 1;
    }
    if (nested(c.path)) continue;
    s->changes.push_back(std::move(c));
  }
  std::sort(s->changes.begin(), s->changes.end(),
            [](const Change& a, const Change& b) { return Lower(a.path) < Lower(b.path); });
  // decorations: files plus every ancestor directory up to the repo root
  wstring topL = Lower(s->top);
  for (auto& c : s->changes) {
    wchar_t l = LetterOf(c);
    if (l == L'I') continue;
    wstring k = Lower(c.path);
    s->deco[k] = l;
    wchar_t dl = l == L'D' ? L'M' : l;
    for (wstring d = PathParent(k); d.size() > topL.size() && PathUnder(d, topL); d = PathParent(d)) {
      auto it = s->deco.find(d);
      if (it == s->deco.end()) s->deco[d] = dl;
      else if (Priority(dl) > Priority(it->second)) it->second = dl;
      else if (it->second == dl) break;
    }
  }
  return s;
}

static std::vector<StatePtr> Compute(const wstring& root) {
  std::vector<StatePtr> out;
  if (root.empty() || GitExe().empty()) return out;
  std::vector<wstring> tops;
  ProcResult top = Git(root, L"rev-parse --show-toplevel");
  if (top.ok()) {
    wstring t = Trim(Widen(top.out));
    std::replace(t.begin(), t.end(), L'/', L'\\');
    tops.push_back(NormPath(t));
  }
  if (s_rescan.exchange(false) || !IEq(s_scanRoot, root)) {
    s_subTops = ScanSubRepos(root);
    s_scanRoot = root;
  }
  for (auto& t : s_subTops) {
    if (!HasDotGit(t)) continue;  // removed since the scan
    bool dup = false;
    for (auto& k : tops) dup = dup || IEq(k, t);
    if (!dup) tops.push_back(t);
  }
  std::sort(tops.begin(), tops.end(), [](const wstring& a, const wstring& b) { return Lower(a) < Lower(b); });
  for (auto& t : tops) {
    auto s = ComputeRepo(t, tops);
    if (s->repo) out.push_back(std::move(s));
  }
  return out;
}

void Refresh(const wstring& root) {
  {
    std::lock_guard lk(s_mu);
    s_pendingRoot = root;
  }
  if (s_running.exchange(true)) {
    s_again = true;
    return;
  }
  std::thread([] {
    for (;;) {
      s_again = false;
      wstring r;
      {
        std::lock_guard lk(s_mu);
        r = s_pendingRoot;
      }
      auto st = Compute(r);
      RunOnUI([st, r] {
        if (g_wb && g_wb->root != r) return;  // folder changed meanwhile
        wstring sel = s_current->top;
        s_repos = st;
        s_current = s_none;
        for (auto& x : s_repos)
          if (IEq(x->top, sel)) s_current = x;
        if (!s_current->repo) s_current = RepoFor(r);  // default: the repository holding the root
        if (!s_current->repo && !s_repos.empty()) s_current = s_repos[0];
        if (onChanged) onChanged();
      });
      if (!s_again) break;
    }
    s_running = false;
    if (s_again.exchange(false)) {
      wstring r;
      {
        std::lock_guard lk(s_mu);
        r = s_pendingRoot;
      }
      RunOnUI([r] { Refresh(r); });
    }
  }).detach();
}

wchar_t DecoFor(const wstring& path) {
  wchar_t best = 0;
  wstring k;
  for (auto& r : s_repos) {
    if (r->deco.empty() || !PathUnder(path, r->top)) continue;
    if (k.empty()) k = Lower(path);
    auto it = r->deco.find(k);
    if (it != r->deco.end() && Priority(it->second) >= Priority(best)) best = it->second;
  }
  return best;
}

D2D1_COLOR_F DecoColor(wchar_t l) {
  const Theme& t = g_theme;
  switch (l) {
    case L'M': return t.gitModified;
    case L'A': return t.gitAdded;
    case L'U': return t.gitUntracked;
    case L'D': return t.gitDeleted;
    case L'R': return t.gitRenamed;
    case L'C': return t.gitConflict;
    case L'I': return t.gitIgnored;
  }
  return t.fg;
}
}  // namespace git

// ================================================================ ScmView
static const wchar_t* kGroupNames[4] = {L"合并冲突", L"暂存的更改", L"更改", L"提交历史"};

// Decoration letter of a change as shown in `group`.
static wchar_t ChangeLetter(int group, const git::Change& ch) {
  wchar_t l = group == 0 ? L'C' : group == 1 ? ch.x : (ch.x == L'?' ? L'U' : ch.y);
  return l == L'T' ? L'M' : l;
}

// Directory tree of one group's changes (tree view mode).
struct ScmView::TreeNode {
  wstring name;
  std::map<wstring, std::unique_ptr<TreeNode>> dirs;  // key: lower-case name (sorted)
  std::vector<std::pair<wstring, int>> files;         // (lower-case name, change index)
  wchar_t best = 0;                                   // highest-priority decoration below
  int count = 0;
};

ScmView::ScmView() = default;
ScmView::~ScmView() = default;

bool ScmView::CreateView(HWND parent) {
  if (!Create(parent)) return false;
  tree_ = settings::GetBool(L"scm", L"tree", true);
  topH_ = (float)settings::GetInt(L"scm", L"changesHeight", -1);
  msg_ = std::make_unique<TextInput>();
  msg_->Create(hwnd, true, L"消息 (Ctrl+Enter 提交)");
  msg_->onKey = [this](UINT vk, unsigned mods) {
    if (vk == VK_RETURN && (mods & MOD_CTRL_)) {
      Commit();
      return true;
    }
    if (vk == VK_ESCAPE) {
      g_wb->FocusActiveEditor();
      return true;
    }
    return false;
  };
  state_ = git::Current();
  return true;
}

void ScmView::FocusInput() {
  if (msg_) msg_->Focus();
}

void ScmView::Resized() {
  ClampScroll();
  if (!msg_) return;
  bool show = state_ && state_->repo;
  msg_->Show(show);
  msg_->ApplyFont(dpi);
  msg_->Move(Px(12), Px(InputTop() + 4), Px(W() - 24), Px(inputH_ - 8));
}

void ScmView::UpdateCue() {
  if (!msg_) return;
  msg_->SetCue(Multi() && state_->repo ? L"消息 (Ctrl+Enter 在“" + git::RepoName(*state_) + L"”提交)"
                                       : wstring(L"消息 (Ctrl+Enter 提交)"));
}

std::vector<const git::Change*> ScmView::GroupChanges(const git::State& s, int group) {
  std::vector<const git::Change*> v;
  for (auto& c : s.changes) {
    if (c.x == L'!') continue;
    bool in = group == 0 ? c.Conflict() : group == 1 ? (!c.Conflict() && c.Staged()) : (!c.Conflict() && c.Unstaged());
    if (in) v.push_back(&c);
  }
  return v;
}

std::vector<const git::Change*> ScmView::GroupChanges(int group) const {
  if (!state_) return {};
  return GroupChanges(*state_, group);
}

std::vector<const git::Change*> ScmView::ItemsOf(const Row& r) const {
  const git::State& s = RS(r);
  switch (r.kind) {
    case kChange: return {&s.changes[r.change]};
    case kGroup: return GroupChanges(s, r.group);
    case kFolder: {
      wstring dir = PathJoin(s.top, r.folder);
      std::vector<const git::Change*> v;
      for (auto* c : GroupChanges(s, r.group))
        if (PathUnder(c->path, dir)) v.push_back(c);
      return v;
    }
    default: return {};
  }
}

wstring ScmView::Key(const Row& r) const {
  wstring top = Lower(RS(r).top);
  switch (r.kind) {
    case kRepo: return L"r|" + top;
    case kGroup: return L"g" + std::to_wstring(r.group) + L"|" + top;
    case kFolder: return L"f" + std::to_wstring(r.group) + L"|" + top + L"|" + Lower(r.folder);
    case kHistory: return L"h";  // see HistoryCollapsed()
    default: return L"";
  }
}

void ScmView::Toggle(int row) {
  if (row < 0 || row >= (int)rows_.size() || !Collapsible(rows_[row])) return;
  wstring k = Key(rows_[row]);
  bool history = rows_[row].kind == kHistory;
  if (!collapsed_.erase(k)) collapsed_.insert(k);
  if (history) LoadLog();  // not kept up to date while collapsed
  BuildRows();
  ClampScroll();
  if (sel_ >= (int)rows_.size()) sel_ = (int)rows_.size() - 1;
  Invalidate();
}

void ScmView::EmitTree(int repo, int group, const TreeNode& n, const wstring& prefix, int depth) {
  for (auto& [k, d0] : n.dirs) {
    const TreeNode* d = d0.get();
    Row r;
    r.kind = kFolder, r.repo = repo, r.group = group, r.depth = depth;
    r.label = d->name;
    r.folder = prefix + d->name;
    while (d->files.empty() && d->dirs.size() == 1) {  // compact single-child chains, as VS Code does
      d = d->dirs.begin()->second.get();
      r.label += L"/" + d->name;
      r.folder += L"\\" + d->name;
    }
    r.letter = d->best, r.count = d->count;
    rows_.push_back(r);
    if (!IsCollapsed(r)) EmitTree(repo, group, *d, r.folder + L"\\", depth + 1);
  }
  auto files = n.files;
  std::sort(files.begin(), files.end());
  const git::State& s = *repos_[repo];
  for (auto& [name, idx] : files) {
    Row r;
    r.kind = kChange, r.repo = repo, r.group = group, r.depth = depth, r.change = idx;
    r.letter = ChangeLetter(group, s.changes[idx]);
    rows_.push_back(r);
  }
}

// ---------------------------------------------------------------- two-pane layout
static constexpr float kSashGap = 8;  // space between the changes pane and the history header

ScmView::Panes ScmView::Layout() const {
  Panes p{};
  float rh = RowH();
  p.listTop = ListTop();
  p.histOpen = !HistoryCollapsed();
  float avail = std::max(0.f, H() - p.listTop);
  if (!p.histOpen) {  // history collapsed: only its header, docked at the bottom
    p.topH = std::max(0.f, avail - kSashGap - rh);
  } else {
    float minTop = rh * 2, minHist = rh * 4;  // history: header + 3 commits
    float want = topH_ > 0 ? topH_ : std::round(avail * 0.4f);
    float maxTop = std::max(minTop, avail - kSashGap - minHist);
    p.topH = std::clamp(want, std::min(minTop, maxTop), maxTop);
  }
  p.sashY = p.listTop + p.topH;
  p.headY = p.sashY + kSashGap;
  p.histTop = p.headY + rh;
  return p;
}

float ScmView::RowY(int i) const {
  Panes p = Layout();
  float rh = RowH();
  if (i < histStart_) return p.listTop + i * rh - scroll_;
  if (i == histStart_) return p.headY;
  return p.histTop + (i - histStart_ - 1) * rh - histScroll_;
}

void ScmView::ClampScroll() {
  Panes p = Layout();
  float rh = RowH();
  float topRows = (float)std::min<int>(histStart_, (int)rows_.size());
  scroll_ = std::clamp(scroll_, 0.f, std::max(0.f, topRows * rh - p.topH));
  float histRows = (float)std::max(0, (int)rows_.size() - histStart_ - 1);
  histScroll_ = std::clamp(histScroll_, 0.f, std::max(0.f, histRows * rh - (H() - p.histTop)));
}

void ScmView::EnsureRowVisible(int i) {
  if (i < 0 || i >= (int)rows_.size() || i == histStart_) return;
  Panes p = Layout();
  float rh = RowH();
  if (i < histStart_) {
    float y = i * rh;
    if (y < scroll_) scroll_ = y;
    if (y + rh > scroll_ + p.topH) scroll_ = y + rh - p.topH;
  } else {
    float y = (i - histStart_ - 1) * rh, page = H() - p.histTop;
    if (y < histScroll_) histScroll_ = y;
    if (y + rh > histScroll_ + page) histScroll_ = y + rh - page;
  }
  ClampScroll();
}

bool ScmView::OnSash(float y) const {
  if (!state_ || !state_->repo || rows_.empty()) return false;
  Panes p = Layout();
  return p.histOpen && y >= p.sashY - 2 && y < p.headY + 1;
}

HCURSOR ScmView::CursorAt(float x, float y) {
  return LoadCursor(nullptr, sashDrag_ || OnSash(y) ? IDC_SIZENS : IDC_ARROW);
}

void ScmView::BuildRows() {
  rows_.clear();
  repos_.clear();
  histStart_ = 0;
  if (!state_ || !state_->repo) return;
  bool multi = Multi();
  if (multi) repos_ = git::Repos();
  else repos_.push_back(state_);
  for (int ri = 0; ri < (int)repos_.size(); ri++) {
    const git::State& s = *repos_[ri];
    int base = 0;
    if (multi) {
      Row h;
      h.kind = kRepo, h.repo = ri;
      for (auto& c : s.changes) h.count += c.x != L'!';
      rows_.push_back(h);
      if (IsCollapsed(h)) continue;
      base = 1;
    }
    bool any = false;
    for (int g = 0; g < 3; g++) {
      auto ch = GroupChanges(s, g);
      // single repository: always show the "changes" group (with "no changes"); several: only non-empty groups
      if (ch.empty() && (multi || g != 2 || any)) continue;
      any = true;
      Row h;
      h.kind = kGroup, h.repo = ri, h.group = g, h.depth = base, h.count = (int)ch.size();
      rows_.push_back(h);
      if (IsCollapsed(h)) continue;
      if (!tree_) {
        for (auto* c : ch) {
          Row r;
          r.kind = kChange, r.repo = ri, r.group = g, r.depth = base + 1;
          r.change = (int)(c - s.changes.data());
          r.letter = ChangeLetter(g, *c);
          rows_.push_back(r);
        }
        continue;
      }
      TreeNode root;
      for (auto* c : ch) {
        int idx = (int)(c - s.changes.data());
        wchar_t l = ChangeLetter(g, *c);
        wchar_t dl = l == L'D' ? L'M' : l;
        auto parts = Split(PathRel(c->path, s.top), L'\\');
        if (parts.empty()) continue;
        TreeNode* n = &root;
        for (size_t i = 0; i + 1 < parts.size(); i++) {
          auto& d = n->dirs[Lower(parts[i])];
          if (!d) {
            d = std::make_unique<TreeNode>();
            d->name = parts[i];
          }
          n = d.get();
          n->count++;
          if (git::Priority(dl) > git::Priority(n->best)) n->best = dl;
        }
        n->files.push_back({Lower(parts.back()), idx});
      }
      EmitTree(ri, g, root, L"", base + 1);
    }
  }
  // history of the selected repository: commits, each expandable to the files it changed
  int cur = 0;
  for (int ri = 0; ri < (int)repos_.size(); ri++)
    if (IEq(repos_[ri]->top, state_->top)) cur = ri;
  Row h;
  h.kind = kHistory, h.repo = cur, h.group = 3;
  histStart_ = (int)rows_.size();
  rows_.push_back(h);
  if (HistoryCollapsed()) return;
  for (int i = 0; i < (int)log_.size(); i++) {
    Row r;
    r.kind = kCommit, r.repo = cur, r.group = 3, r.depth = 1, r.change = i;
    rows_.push_back(r);
    if (!log_[i].expanded) continue;
    for (int f = 0; f < (int)log_[i].files.size(); f++) {
      Row fr;
      fr.kind = kCommitFile, fr.repo = cur, fr.group = 3, fr.depth = 2, fr.change = i, fr.file = f;
      wchar_t l = log_[i].files[f].letter;
      fr.letter = l == L'T' ? L'M' : l;
      rows_.push_back(fr);
    }
  }
  if (logMore_) {
    Row m;
    m.kind = kMore, m.repo = cur, m.group = 3, m.depth = 1;
    rows_.push_back(m);
  }
}

// ---------------------------------------------------------------- history
void ScmView::LoadLog() {
  if (!state_ || !state_->repo || HistoryCollapsed()) return;
  if (logBusy_) {
    logAgain_ = true;
    return;
  }
  logBusy_ = true;
  wstring top = state_->top;
  int limit = logLimit_;
  // one more than shown, to know whether "load more" is needed
  wstring args = L"log -n " + std::to_wstring(limit + 1) +
                 L" --date=format:\"%Y-%m-%d %H:%M\" --pretty=format:%H%x09%h%x09%ad%x09%an%x09%D%x09%s";
  GitAsync(top, args, [this, top, limit](ProcResult r) {
    logBusy_ = false;
    if (state_ && IEq(state_->top, top) && (r.out != logRaw_ || log_.empty())) {
      logRaw_ = r.out;
      std::vector<LogCommit> old = std::move(log_);
      log_.clear();
      for (auto& line : Split(Widen(r.out), L'\n')) {
        auto f = Split(line, L'\t');
        if (f.size() < 6 || f[0].empty()) continue;
        LogCommit c;
        c.hash = f[0], c.abbrev = f[1], c.date = f[2], c.author = f[3], c.refs = f[4], c.subject = f[5];
        for (size_t i = 6; i < f.size(); i++) c.subject += L" " + f[i];  // tabs inside the subject
        for (auto& o : old)
          if (o.hash == c.hash) {  // keep what was expanded across refreshes
            c.expanded = o.expanded, c.loaded = o.loaded, c.loading = o.loading;
            c.files = std::move(o.files);
            break;
          }
        log_.push_back(std::move(c));
      }
      logMore_ = (int)log_.size() > limit;
      if (logMore_) log_.resize(limit);
      BuildRows();
      if (sel_ >= (int)rows_.size()) sel_ = (int)rows_.size() - 1;
      Invalidate();
    }
    if (logAgain_) {
      logAgain_ = false;
      LoadLog();
    }
  });
}

void ScmView::ToggleCommit(int ci) {
  if (ci < 0 || ci >= (int)log_.size()) return;
  LogCommit& c = log_[ci];
  c.expanded = !c.expanded;
  if (c.expanded && !c.loaded && !c.loading) {
    c.loading = true;
    wstring hash = c.hash;
    // merges are compared with their first parent, so they list what the merge brought in
    GitAsync(state_->top, L"show --diff-merges=first-parent --name-status -z --format= -M " + hash, [this, hash](ProcResult r) {
      for (auto& lc : log_) {
        if (lc.hash != hash) continue;
        lc.loading = false;
        lc.loaded = true;
        lc.files.clear();
        // "M\0path\0" or "R100\0old\0new\0"
        std::vector<wstring> tok;
        const string& o = r.out;
        for (size_t p = 0; p < o.size();) {
          size_t e = o.find('\0', p);
          if (e == string::npos) e = o.size();
          wstring t = Widen(o.substr(p, e - p));
          while (!t.empty() && (t[0] == L'\n' || t[0] == L'\r')) t.erase(0, 1);
          tok.push_back(std::move(t));
          p = e + 1;
        }
        for (size_t i = 0; i + 1 < tok.size();) {
          if (tok[i].empty()) {
            i++;
            continue;
          }
          LogFile f;
          f.letter = tok[i][0];
          bool two = (f.letter == L'R' || f.letter == L'C') && i + 2 < tok.size();
          if (two) f.orig = tok[i + 1];
          f.path = tok[i + (two ? 2 : 1)];
          std::replace(f.path.begin(), f.path.end(), L'/', L'\\');
          std::replace(f.orig.begin(), f.orig.end(), L'/', L'\\');
          lc.files.push_back(std::move(f));
          i += two ? 3 : 2;
        }
      }
      BuildRows();
      Invalidate();
    });
  }
  BuildRows();
  Invalidate();
}

void ScmView::OpenCommit(const LogCommit& c) {
  wstring abbrev = c.abbrev;
  GitAsync(state_->top, L"show --stat --patch --format=fuller " + c.hash, [abbrev](ProcResult s) {
    g_wb->OpenVirtual(L"提交 " + abbrev, s.out, L"diff", L"git show " + abbrev);
  });
}

void ScmView::OpenCommitFile(const LogCommit& c, const LogFile& f) {
  auto slash = [](wstring p) {
    std::replace(p.begin(), p.end(), L'\\', L'/');
    return p;
  };
  wstring args = L"show --diff-merges=first-parent --format= -M " + c.hash + L" -- " + QuoteArg(slash(f.path));
  if (!f.orig.empty()) args += L" " + QuoteArg(slash(f.orig));
  wstring title = PathName(f.path) + L" @ " + c.abbrev;
  wstring tip = f.path + L" — " + c.abbrev + L" " + c.subject;
  GitAsync(state_->top, args, [title, tip](ProcResult s) {
    if (s.out.empty()) g_wb->Notify(L"此文件在该提交中没有可显示的差异。", 1);
    else g_wb->OpenVirtual(title, s.out, L"diff", tip);
  });
}

void ScmView::HistoryMenu(int r) {
  const Row row = rows_[r];
  if (row.kind != kCommit && row.kind != kCommitFile) return;
  const LogCommit c = log_[row.change];
  HMENU m = CreatePopupMenu();
  if (row.kind == kCommitFile) {
    AppendMenuW(m, MF_STRING, 1, L"打开此提交中的更改");
    AppendMenuW(m, MF_STRING, 2, L"打开文件");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 3, L"复制路径");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(m, MF_STRING, 4, L"查看提交的全部更改");
  AppendMenuW(m, MF_STRING, 5, L"复制提交哈希");
  AppendMenuW(m, MF_STRING, 6, L"复制提交消息");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (!state_ || !state_->repo) return;
  wstring abs = row.kind == kCommitFile ? PathJoin(state_->top, c.files[row.file].path) : wstring();
  switch (cmd) {
    case 1: OpenCommitFile(c, c.files[row.file]); break;
    case 2:
      if (IsFile(abs)) g_wb->OpenFile(abs);
      else g_wb->Notify(L"该文件在工作区中已不存在。", 1);
      break;
    case 3: SetClipboardText(hwnd, abs); break;
    case 4: OpenCommit(c); break;
    case 5: SetClipboardText(hwnd, c.hash); break;
    case 6: SetClipboardText(hwnd, c.subject); break;
  }
}

void ScmView::SelectRepo(int repo) {
  if (repo < 0 || repo >= (int)repos_.size()) return;
  if (git::Select(repos_[repo]->top) && git::onChanged) git::onChanged();  // -> Update()
}

void ScmView::SetTreeMode(bool tree) {
  tree_ = tree;
  settings::SetBool(L"scm", L"tree", tree);
  BuildRows();
  sel_ = -1;
  scroll_ = 0;
  ClampScroll();
  Invalidate();
}

void ScmView::Update() {
  auto prev = state_;
  state_ = git::Current();
  if (msg_ && prev && !IEq(prev->top, state_->top)) {  // switched repository: keep a draft message per repo
    if (prev->repo) drafts_[Lower(prev->top)] = msg_->Text();
    msg_->SetText(drafts_[Lower(state_->top)]);
    log_.clear();  // the history belongs to the selected repository
    logRaw_.clear();
    logLimit_ = 200;
    logMore_ = false;
  }
  UpdateCue();
  LoadLog();  // HEAD may have moved
  BuildRows();
  if (sel_ >= (int)rows_.size()) sel_ = (int)rows_.size() - 1;
  ClampScroll();
  Resized();
  Invalidate();
}

void ScmView::RowActions(const Row& r, std::vector<wchar_t>& icons) const {
  icons.clear();
  if (r.kind == kRepo) {
    icons = {ic::Ellipsis};
    return;
  }
  if (r.kind == kCommit) icons = {ic::Diff};
  if (r.kind == kCommitFile) icons = {ic::GoToFile};
  if (r.kind == kHistory || r.kind == kCommit || r.kind == kCommitFile || r.kind == kMore) return;
  if (r.kind == kGroup || r.kind == kFolder) {
    if (r.group == 1) icons = {ic::Remove};
    else if (r.group == 2 && r.count) icons = {ic::Discard, ic::Add};
    else if (r.group == 0 && r.count) icons = {ic::Add};
    return;
  }
  if (r.group == 1) icons = {ic::GoToFile, ic::Remove};
  else if (r.group == 2) icons = {ic::GoToFile, ic::Discard, ic::Add};
  else icons = {ic::GoToFile, ic::Add};
}

static const wchar_t kHeaderIcons[4] = {0, ic::Check, ic::Refresh, ic::Ellipsis};  // [0]: tree/list toggle
constexpr wchar_t kListTree = 0xEB86;

void ScmView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.sideBg);
  c.Text(L"源代码管理", 20, 0, W() - 120, 35, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
  if (g_wb->root.empty()) {
    c.Text(L"打开文件夹以使用 Git 功能。", 20, 44, W() - 40, 40, t.fg, gfx::Fmt(gfx::Role::UI));
    return;
  }
  // header actions: view as tree/list, commit, refresh, more
  for (int i = 0; i < 4; i++) {
    float x = W() - 28 - (3 - i) * 24;
    if (hoverHeader_ == i) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
    wchar_t g = i == 0 ? (tree_ ? ic::ListFlat : kListTree) : kHeaderIcons[i];
    c.Icon(g, x + 10, 17, t.fg);
  }
  if (!state_ || !state_->repo) {
    c.Text(L"当前文件夹不是 Git 仓库。", 20, 44, W() - 40, 24, t.fg, gfx::Fmt(gfx::Role::UI));
    float by = 76;
    c.FillRound(20, by, W() - 40, 28, 2, hover_ == -100 ? t.buttonHover : t.buttonBg);
    c.Text(L"初始化仓库", 20, by, W() - 40, 28, t.buttonFg, gfx::Fmt(gfx::Role::UI), DWRITE_TEXT_ALIGNMENT_CENTER);
    return;
  }
  // input frame
  float iy = InputTop();
  c.Fill(8, iy, W() - 16, inputH_, t.inputBg);
  c.Stroke(8.5f, iy + 0.5f, W() - 17, inputH_ - 1, GetFocus() == msg_->hwnd ? t.focusBorder : t.inputBorder);
  // commit button
  float by = iy + inputH_ + 8;
  bool anyStaged = !GroupChanges(1).empty();
  c.FillRound(8, by, W() - 16, 28, 2, hover_ == -101 ? t.buttonHover : t.buttonBg);
  wstring label = busy_ ? L"正在执行..." : (anyStaged ? L"提交" : L"提交 (全部)");
  float tw = gfx::TextWidth(label, gfx::Fmt(gfx::Role::UI));
  c.Icon(ic::Check, W() / 2 - tw / 2 - 10, by + 14, t.buttonFg, gfx::Role::IconSmall);
  c.Text(label, W() / 2 - tw / 2 + 2, by, tw + 4, 28, t.buttonFg, gfx::Fmt(gfx::Role::UI));
  // list
  ClampScroll();  // rows may have changed (commit expanded/collapsed, history reloaded)
  Panes lp = Layout();
  std::vector<wchar_t> icons;
  float rh = RowH();
  auto paintRow = [&](int i) {
    float y = RowY(i);
    const Row& r = rows_[i];
    const git::State& s = RS(r);
    bool hov = i == hover_, sel = i == sel_;
    bool showActions = hov || (sel && HasFocus());
    if (sel) c.Fill(0, y, W(), rh, HasFocus() ? t.selected : t.selectedInactive);
    else if (hov) c.Fill(0, y, W(), rh, t.hover);
    float x0 = 8 + r.depth * 12.f;
    float right = W() - 14 - (showActions ? 0 : 0);  // text limit; actions/badges sit right of it
    if (Collapsible(r))
      c.Icon(IsCollapsed(r) ? ic::ChevronRight : ic::ChevronDown, x0 + 6, y + rh / 2, t.fg, gfx::Role::IconSmall);
    if (r.kind == kRepo) {
      bool cur = IEq(s.top, state_->top);
      c.Icon(ic::Repo, x0 + 22, y + rh / 2, cur ? t.accent : t.fgMuted, gfx::Role::IconSmall);
      wstring name = git::RepoName(s);
      auto* f = gfx::Fmt(cur ? gfx::Role::UIBold : gfx::Role::UI);
      float nx = x0 + 32, limit = W() - 50;
      float nw = std::min(gfx::TextWidth(name, f) + 2, std::max(0.f, limit - nx));
      c.Text(name, nx, y, nw, rh, t.fg, f);
      wstring br = s.branch;
      if (s.ahead) br += L" ↑" + std::to_wstring(s.ahead);
      if (s.behind) br += L" ↓" + std::to_wstring(s.behind);
      if (nx + nw + 8 < limit) c.Text(br, nx + nw + 6, y, limit - (nx + nw + 6), rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    } else if (r.kind == kGroup || r.kind == kFolder || r.kind == kHistory) {
      wstring text = r.kind == kFolder ? r.label : wstring(kGroupNames[r.group]);
      if (r.kind == kHistory && Multi()) text += L" · " + git::RepoName(s);
      c.Text(text, x0 + 16, y, std::max(0.f, W() - x0 - 16 - 60), rh, t.fg,
             gfx::Fmt(r.kind == kFolder ? gfx::Role::UI : gfx::Role::UIBold));
    } else if (r.kind == kCommit) {
      const LogCommit& lc = log_[r.change];
      c.Icon(lc.expanded ? ic::ChevronDown : ic::ChevronRight, x0 + 6, y + rh / 2, t.fg, gfx::Role::IconSmall);
      c.Icon(ic::GitCommit, x0 + 22, y + rh / 2, t.fgMuted, gfx::Role::IconSmall);
      float nx = x0 + 32, lim = W() - 30;
      float nw = gfx::TextWidth(lc.subject, gfx::Fmt(gfx::Role::UI));
      c.Text(lc.subject, nx, y, std::max(0.f, lim - nx), rh, t.fg, gfx::Fmt(gfx::Role::UI));
      wstring meta = (lc.refs.empty() ? L"" : L"(" + lc.refs + L") ") + lc.author + L" · " + lc.date;
      if (nx + nw + 8 < lim) c.Text(meta, nx + nw + 8, y, lim - (nx + nw + 8), rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    } else if (r.kind == kCommitFile) {
      const LogFile& lf = log_[r.change].files[r.file];
      D2D1_COLOR_F col = git::DecoColor(r.letter);
      wstring name = PathName(lf.path);
      wstring dir = PathParent(lf.path);
      c.Icon(ic::File, x0 + 16, y + rh / 2, t.fgMuted, gfx::Role::IconSmall);
      float nx = x0 + 28, lim = W() - 30;
      float nw = gfx::TextWidth(name, gfx::Fmt(gfx::Role::UI));
      c.Text(name, nx, y, std::max(0.f, lim - nx), rh, col, gfx::Fmt(gfx::Role::UI));
      if (r.letter == L'D') c.Line(nx, y + rh / 2, nx + std::min(nw, lim - nx), y + rh / 2, t.gitDeleted);
      if (!dir.empty() && nx + nw + 8 < lim)
        c.Text(dir, nx + nw + 6, y, lim - (nx + nw + 6), rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    } else if (r.kind == kMore) {
      c.Text(L"加载更多...", x0 + 16, y, std::max(0.f, W() - x0 - 46), rh, t.fgMuted, gfx::Fmt(gfx::Role::UI));
    } else {
      const git::Change& ch = s.changes[r.change];
      D2D1_COLOR_F col = git::DecoColor(r.letter);
      wstring name = PathName(ch.path);
      c.Icon(ic::File, x0 + 16, y + rh / 2, t.fgMuted, gfx::Role::IconSmall);
      float nx = x0 + 28;
      float nw = gfx::TextWidth(name, gfx::Fmt(gfx::Role::UI));
      bool del = r.letter == L'D';
      c.Text(name, nx, y, std::max(0.f, right - nx - 16), rh, del ? t.gitDeleted : col, gfx::Fmt(gfx::Role::UI));
      if (del) c.Line(nx, y + rh / 2, nx + std::min(nw, right - nx - 16), y + rh / 2, t.gitDeleted);
      wstring dir = tree_ ? wstring() : PathRel(PathParent(ch.path), s.top);
      if (!dir.empty() && nx + nw + 8 < W() - 30)
        c.Text(dir, nx + nw + 6, y, W() - (nx + nw + 6) - 30, rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    }
    // right side: badge / decoration, replaced by the actions on hover
    if (!showActions) {
      if ((r.kind == kGroup || r.kind == kRepo) && (r.count || r.kind == kGroup)) {
        wstring n = std::to_wstring(r.count);
        float bw = std::max(18.f, gfx::TextWidth(n, gfx::Fmt(gfx::Role::UISmall)) + 10);
        c.FillRound(W() - 16 - bw, y + 3, bw, rh - 6, (rh - 6) / 2, t.badgeBg);
        c.Text(n, W() - 16 - bw, y + 3, bw, rh - 6, t.badgeFg, gfx::Fmt(gfx::Role::UISmall), DWRITE_TEXT_ALIGNMENT_CENTER);
      } else if (r.kind == kFolder && r.letter) {
        c.FillRound(W() - 21, y + rh / 2 - 3, 6, 6, 3, git::DecoColor(r.letter));
      } else if (r.kind == kChange || r.kind == kCommitFile) {
        c.Text(wstring(1, r.letter), W() - 26, y, 16, rh, git::DecoColor(r.letter), gfx::Fmt(gfx::Role::UI),
               DWRITE_TEXT_ALIGNMENT_CENTER);
      }
    } else {
      RowActions(r, icons);
      for (int a = 0; a < (int)icons.size(); a++) {
        float ax = W() - 14 - (icons.size() - a) * 22;
        if (hov && hoverAction_ == a) c.FillRound(ax, y + 1, 20, rh - 2, 3, t.hover);
        c.Icon(icons[a], ax + 10, y + rh / 2, t.fg, gfx::Role::IconSmall);
      }
    }
  };
  int n = (int)rows_.size();
  // changes pane
  c.PushClip(0, lp.listTop, W(), lp.topH);
  for (int i = 0; i < std::min(histStart_, n); i++) {
    float y = RowY(i);
    if (y + rh >= lp.listTop && y <= lp.listTop + lp.topH) paintRow(i);
  }
  c.PopClip();
  vbar_.total = std::min(histStart_, n) * rh;
  vbar_.page = lp.topH;
  vbar_.pos = scroll_;
  vbar_.SetTrack(W() - 10, lp.listTop, lp.topH);
  vbar_.Paint(c);
  if (histStart_ >= n) return;
  // sash: a separator line, highlighted while hovered or dragged
  float sy = lp.sashY + kSashGap / 2;
  if (lp.histOpen && (sashHot_ || sashDrag_)) c.Fill(0, sy - 1.5f, W(), 3, t.accent);
  else c.Fill(0, sy - 0.5f, W(), 1, t.border);
  // history header (fixed) and its scrolling commits
  c.PushClip(0, lp.headY, W(), rh);
  paintRow(histStart_);
  c.PopClip();
  if (!lp.histOpen) return;
  float histH = std::max(0.f, H() - lp.histTop);
  c.PushClip(0, lp.histTop, W(), histH);
  for (int i = histStart_ + 1; i < n; i++) {
    float y = RowY(i);
    if (y + rh >= lp.histTop && y <= H()) paintRow(i);
  }
  c.PopClip();
  histBar_.total = (n - histStart_ - 1) * rh;
  histBar_.page = histH;
  histBar_.pos = histScroll_;
  histBar_.SetTrack(W() - 10, lp.histTop, histH);
  histBar_.Paint(c);
}

int ScmView::HitRow(float y) const {
  if (rows_.empty()) return -1;
  Panes p = Layout();
  float rh = RowH();
  int n = (int)rows_.size();
  if (y >= p.listTop && y < p.listTop + p.topH) {
    int i = (int)std::floor((y - p.listTop + scroll_) / rh);
    return i >= 0 && i < std::min(histStart_, n) ? i : -1;
  }
  if (histStart_ < n && y >= p.headY && y < p.headY + rh) return histStart_;
  if (p.histOpen && y >= p.histTop) {
    int i = histStart_ + 1 + (int)std::floor((y - p.histTop + histScroll_) / rh);
    return i > histStart_ && i < n ? i : -1;
  }
  return -1;
}

int ScmView::HitAction(int row, float x) const {
  if (row < 0) return -1;
  std::vector<wchar_t> icons;
  RowActions(rows_[row], icons);
  for (int a = 0; a < (int)icons.size(); a++) {
    float ax = W() - 14 - (icons.size() - a) * 22;
    if (x >= ax && x < ax + 20) return a;
  }
  return -1;
}

int ScmView::HitHeaderAction(float x, float y) const {
  if (y < 4 || y > 30 || g_wb->root.empty()) return -1;
  for (int i = 0; i < 4; i++) {
    float ax = W() - 28 - (3 - i) * 24;
    if (x >= ax - 1 && x < ax + 21) return i;
  }
  return -1;
}

void ScmView::MouseMove(float x, float y, unsigned) {
  mouseY_ = y;
  if (sashDrag_) {
    Panes p = Layout();
    topH_ = std::max(1.f, y - p.listTop - kSashGap / 2);
    topH_ = Layout().topH;  // keep the clamped value
    ClampScroll();
    Invalidate();
    return;
  }
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = (float)vbar_.pos;
      Invalidate();
    }
    return;
  }
  if (histBar_.dragging) {
    if (histBar_.Move(x, y)) {
      histScroll_ = (float)histBar_.pos;
      Invalidate();
    }
    return;
  }
  bool sh = OnSash(y);
  if (sh != sashHot_) {
    sashHot_ = sh;
    Invalidate();
  }
  int h = sh ? -1 : HitRow(y), a = HitAction(h, x), hh = HitHeaderAction(x, y);
  if (state_ && state_->repo) {
    float by = InputTop() + inputH_ + 8;
    if (y >= by && y < by + 28 && x >= 8 && x < W() - 8) h = -101;
  } else if (!g_wb->root.empty() && y >= 76 && y < 104 && x >= 20 && x < W() - 20) h = -100;
  if (h != hover_ || a != hoverAction_ || hh != hoverHeader_) {
    hover_ = h, hoverAction_ = a, hoverHeader_ = hh;
    Invalidate();
    if (hh >= 0) {
      const wchar_t* tips[4] = {tree_ ? L"以列表形式查看" : L"以树形式查看", L"提交 (Ctrl+Enter)", L"刷新", L"更多操作..."};
      ShowTip(hwnd, tips[hh]);
    } else if (a >= 0 && h >= 0) {
      std::vector<wchar_t> icons;
      RowActions(rows_[h], icons);
      wchar_t g = icons[a];
      ShowTip(hwnd, g == ic::GoToFile ? L"打开文件"
                    : g == ic::Discard ? L"放弃更改"
                    : g == ic::Add     ? L"暂存更改"
                    : g == ic::Ellipsis ? L"更多操作..."
                    : g == ic::Diff    ? L"查看提交的全部更改"
                                       : L"取消暂存");
    } else HideTip();
  }
}

void ScmView::MouseLeave() {
  hover_ = hoverAction_ = hoverHeader_ = -1;
  if (!sashDrag_) sashHot_ = false;
  HideTip();
  Invalidate();
}

void ScmView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  histBar_.Up();
  if (sashDrag_) {
    sashDrag_ = false;
    settings::SetInt(L"scm", L"changesHeight", (int)std::lround(topH_));
    Invalidate();
  }
  Capture(false);
}

void ScmView::Wheel(float n, bool, unsigned) {
  // scroll the pane under the mouse
  POINT pt;
  GetCursorPos(&pt);
  ScreenToClient(hwnd, &pt);
  float y = pt.y * 96.f / dpi;
  float d = n * RowH() * 3;
  if (y >= Layout().headY) histScroll_ -= d;
  else scroll_ -= d;
  ClampScroll();
  Invalidate();
}

void ScmView::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  HideTip();
  if (b == 0 && OnSash(y)) {
    sashDrag_ = true;
    Capture(true);
    Invalidate();
    return;
  }
  if (vbar_.Down(x, y)) {
    scroll_ = (float)vbar_.pos;
    Capture(true);
    return;
  }
  if (histBar_.Down(x, y)) {
    histScroll_ = (float)histBar_.pos;
    Capture(true);
    return;
  }
  Focus();
  int hh = HitHeaderAction(x, y);
  if (hh == 0) return SetTreeMode(!tree_);
  if (hh == 1) return Commit();
  if (hh == 2) {
    git::Rescan();
    return git::Refresh(g_wb->root);
  }
  if (hh == 3) {
    POINT p{(LONG)Px(W() - 20), (LONG)Px(30)};
    ClientToScreen(hwnd, &p);
    return MoreMenu(p, true);
  }
  if (hover_ == -100) {
    git::Rescan();
    RunGit(L"init", L"正在初始化仓库...");
    return;
  }
  if (hover_ == -101) return Commit();
  int r = HitRow(y);
  if (r < 0) return;
  // acting on a row of another repository selects that repository first (input box, menus follow it)
  if (Multi() && !IEq(RS(rows_[r]).top, state_->top)) {
    SelectRepo(rows_[r].repo);
    if (r >= (int)rows_.size()) return;
  }
  sel_ = r;
  Invalidate();
  if (b == 1) {
    Kind k = rows_[r].kind;
    if (k == kHistory || k == kMore) return;
    return k == kCommit || k == kCommitFile ? HistoryMenu(r) : RowMenu(r);
  }
  int a = HitAction(r, x);
  if (a >= 0) return DoAction(r, a);
  if (Collapsible(rows_[r])) return Toggle(r);
  OpenRow(r, dbl);
}

void ScmView::OpenRow(int r, bool pin) {
  const Row row = rows_[r];  // copy: toggling a commit rebuilds rows_
  if (row.kind == kCommit) return ToggleCommit(row.change);
  if (row.kind == kCommitFile) return OpenCommitFile(log_[row.change], log_[row.change].files[row.file]);
  if (row.kind == kMore) {
    logLimit_ += 200;
    return LoadLog();
  }
  if (row.kind != kChange) return;
  const git::Change& ch = RS(row).changes[row.change];
  if (row.group == 0 || (row.group == 2 && ch.x == L'?') || ch.y == L'D' && row.group == 2) {
    if (ch.y == L'D' || ch.x == L'D') g_wb->OpenDiff(ch.path, row.group == 1);
    else g_wb->OpenFile(ch.path, -1, -1, -1, pin);
    return;
  }
  g_wb->OpenDiff(ch.path, row.group == 1);
}

void ScmView::DoAction(int r, int a) {
  const Row row = rows_[r];  // copy: the action may rebuild rows_
  std::vector<wchar_t> icons;
  RowActions(row, icons);
  if (a < 0 || a >= (int)icons.size()) return;
  if (row.kind == kCommit) return OpenCommit(log_[row.change]);
  if (row.kind == kCommitFile) {
    wstring abs = PathJoin(state_->top, log_[row.change].files[row.file].path);
    if (IsFile(abs)) g_wb->OpenFile(abs);
    else g_wb->Notify(L"该文件在工作区中已不存在。", 1);
    return;
  }
  wchar_t g = icons[a];
  if (g == ic::Ellipsis) {
    POINT p;
    GetCursorPos(&p);
    return MoreMenu(p, false);
  }
  auto items = ItemsOf(row);
  if (items.empty()) return;
  if (g == ic::GoToFile) {
    g_wb->OpenFile(items[0]->path);
    return;
  }
  if (g == ic::Discard) return Discard(items);
  const wstring& top = RS(row).top;
  wstring paths;
  for (auto* c : items) {
    paths += L" " + QuoteArg(PathRel(c->path, top));
    if (!c->orig.empty() && g == ic::Remove) paths += L" " + QuoteArg(PathRel(c->orig, top));
  }
  if (g == ic::Add) RunGit(L"add -A --" + paths, L"");
  else if (g == ic::Remove) RunGit(L"reset -q --" + paths, L"");
}

void ScmView::Discard(const std::vector<const git::Change*>& items) {
  if (items.empty()) return;
  std::vector<wstring> untracked, tracked;
  for (auto* c : items) {
    if (c->x == L'?') untracked.push_back(c->path);
    else tracked.push_back(PathRel(c->path, state_->top));
  }
  wstring q = items.size() == 1 ? L"确定要放弃对 \"" + PathName(items[0]->path) + L"\" 的更改吗？"
                                : Format(L"确定要放弃 %d 个文件中的更改吗？", (int)items.size());
  if (!untracked.empty()) q += Format(L"\n\n%d 个未跟踪的文件将被移到回收站。", (int)untracked.size());
  else q += L"\n\n此操作不可撤销。";
  if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;
  for (auto& p : untracked) MoveToRecycleBin(p);
  if (!tracked.empty()) {
    wstring args = L"checkout --";
    for (auto& p : tracked) args += L" " + QuoteArg(p);
    RunGit(args, L"", [](bool) {
      for (auto& d : g_wb->Docs()) g_wb->ReloadIfChanged(d.get());
    });
  } else git::Refresh(g_wb->root);
}

void ScmView::StageAll(bool stage) {
  if (!state_ || !state_->repo) return;
  RunGit(stage ? L"add -A" : L"reset -q", L"");
}

void ScmView::RunGit(const wstring& args, const wstring& progress, std::function<void(bool)> then) {
  wstring cwd = state_ && state_->repo ? state_->top : g_wb->root;
  if (cwd.empty()) return;
  busy_ = true;
  Invalidate();
  if (!progress.empty()) g_wb->Notify(progress);
  GitAsync(cwd, args, [this, then, args](ProcResult r) {
    busy_ = false;
    Invalidate();
    if (!r.ok()) {
      wstring err = Trim(Widen(r.err.empty() ? r.out : r.err));
      if (err.size() > 600) err = err.substr(0, 600) + L"...";
      g_wb->Notify(L"git " + Split(args, L' ')[0] + L" 失败: " + err, 2);
    }
    if (then) then(r.ok());
    git::Refresh(g_wb->root);
  });
}

void ScmView::Commit() {
  if (!state_ || !state_->repo || busy_) return;
  wstring msg = Trim(msg_->Text());
  if (msg.empty()) {
    g_wb->Notify(L"请输入提交消息。", 1);
    msg_->Focus();
    return;
  }
  bool anyStaged = !GroupChanges(1).empty();
  if (!GroupChanges(0).empty()) {
    g_wb->Notify(L"请先解决合并冲突。", 1);
    return;
  }
  if (!anyStaged) {
    if (GroupChanges(2).empty()) {
      g_wb->Notify(L"没有可提交的更改。", 1);
      return;
    }
    if (g_wb->Ask(L"没有暂存的更改。要暂存所有更改并直接提交吗？", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
  }
  busy_ = true;
  Invalidate();
  wstring top = state_->top;
  string input = Narrow(msg);
  std::thread([this, top, input, anyStaged] {
    ProcResult r;
    if (!anyStaged) r = Git(top, L"add -A");
    if (anyStaged || r.ok()) r = Git(top, L"commit -F -", &input);
    RunOnUI([this, r, top] {
      busy_ = false;
      if (r.ok()) {
        if (state_ && IEq(state_->top, top)) msg_->SetText(L"");
        else drafts_.erase(Lower(top));
        g_wb->Notify(L"已提交");
      } else {
        wstring err = Trim(Widen(r.err.empty() ? r.out : r.err));
        g_wb->Notify(L"提交失败: " + err.substr(0, 600), 2);
      }
      Invalidate();
      git::Refresh(g_wb->root);
    });
  }).detach();
}

void ScmView::Pull() { RunGit(L"pull", L"正在拉取..."); }
void ScmView::Fetch() { RunGit(L"fetch --prune", L"正在抓取..."); }

void ScmView::Push() {
  if (!state_ || !state_->repo) return;
  if (state_->upstream.empty() && !state_->detached) {
    RunGit(L"push -u origin " + QuoteArg(state_->branch), L"正在推送...", [](bool ok) {
      if (ok) g_wb->Notify(L"已推送并设置上游分支");
    });
  } else RunGit(L"push", L"正在推送...", [](bool ok) {
    if (ok) g_wb->Notify(L"已推送");
  });
}

void ScmView::PickBranch() {
  if (!state_ || !state_->repo) {
    g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
    return;
  }
  wstring top = state_->top;
  GitAsync(top, L"for-each-ref --sort=-committerdate --format=%(refname)%09%(committerdate:relative) refs/heads refs/remotes",
           [this, top](ProcResult r) {
             std::vector<PickItem> items;
             PickItem nb;
             nb.label = L"创建新分支...";
             nb.icon = ic::Add;
             nb.accept = [this] {
               wstring name;
               if (!g_wb->Prompt(L"创建分支", L"新分支名称:", name) || Trim(name).empty()) return;
               RunGit(L"switch -c " + QuoteArg(Trim(name)), L"");
             };
             items.push_back(nb);
             std::vector<wstring> locals;
             for (auto& line : Split(Widen(r.out), L'\n')) {
               auto f = Split(line, L'\t');
               if (f.empty() || f[0].empty()) continue;
               bool remote = IStarts(f[0], L"refs/remotes/");
               wstring name = f[0].substr(remote ? 13 : 11);
               if (remote && name.size() > 5 && name.substr(name.size() - 5) == L"/HEAD") continue;
               if (!remote) locals.push_back(name);
               PickItem it;
               it.label = name;
               it.icon = remote ? ic::CloudDown : ic::Branch;
               it.desc = f.size() > 1 ? f[1] : L"";
               if (!remote && name == state_->branch) it.desc = L"当前 · " + it.desc;
               it.separatorAbove = items.size() == 1 || (remote && items.back().icon != ic::CloudDown);
               it.accept = [this, name, remote, locals] {
                 if (remote) {
                   size_t sl = name.find(L'/');
                   wstring local = sl == wstring::npos ? name : name.substr(sl + 1);
                   bool exists = std::find(locals.begin(), locals.end(), local) != locals.end();
                   RunGit(exists ? L"switch " + QuoteArg(local) : L"switch -c " + QuoteArg(local) + L" --track " + QuoteArg(name),
                          L"正在切换到 " + local + L"...", [](bool) { for (auto& d : g_wb->Docs()) g_wb->ReloadIfChanged(d.get()); });
                 } else {
                   RunGit(L"switch " + QuoteArg(name), L"正在切换到 " + name + L"...",
                          [](bool) { for (auto& d : g_wb->Docs()) g_wb->ReloadIfChanged(d.get()); });
                 }
               };
               items.push_back(std::move(it));
             }
             g_wb->quick->OpenList(L"选择要签出的分支", std::move(items), 1);
           });
}

void ScmView::ShowLog() {
  if (!state_ || !state_->repo) {
    g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
    return;
  }
  wstring top = state_->top;
  GitAsync(top, L"log -n 1000 --date=format:\"%Y-%m-%d %H:%M\" --pretty=format:%h%x09%ad%x09%an%x09%D%x09%s",
           [top](ProcResult r) {
             if (!r.ok()) {
               g_wb->Notify(L"无法读取提交历史: " + Trim(Widen(r.err)), 2);
               return;
             }
             std::vector<PickItem> items;
             for (auto& line : Split(Widen(r.out), L'\n')) {
               auto f = Split(line, L'\t');
               if (f.size() < 5) continue;
               PickItem it;
               it.icon = ic::GitCommit;
               it.label = f[4];
               it.desc = f[0] + (f[3].empty() ? L"" : L"  (" + f[3] + L")");
               it.detail = f[2] + L" · " + f[1];
               wstring hash = f[0];
               it.accept = [top, hash] {
                 GitAsync(top, L"show --stat --patch --format=fuller " + hash, [hash](ProcResult s) {
                   g_wb->OpenVirtual(L"提交 " + hash, s.out, L"diff", L"git show " + hash);
                 });
               };
               items.push_back(std::move(it));
             }
             g_wb->quick->OpenList(L"提交历史 (选择以查看)", std::move(items));
           });
}

void ScmView::RowMenu(int r) {
  const Row row = rows_[r];
  if (row.kind == kRepo) {
    POINT p;
    GetCursorPos(&p);
    return MoreMenu(p, false);
  }
  bool file = row.kind == kChange;
  HMENU m = CreatePopupMenu();
  if (file) {
    AppendMenuW(m, MF_STRING, 1, L"打开更改");
    AppendMenuW(m, MF_STRING, 2, L"打开文件");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  if (row.group == 1) AppendMenuW(m, MF_STRING, 3, file ? L"取消暂存" : L"全部取消暂存");
  else AppendMenuW(m, MF_STRING, 4, file ? L"暂存更改" : L"全部暂存");
  if (row.group == 2) AppendMenuW(m, MF_STRING, 5, file ? L"放弃更改" : L"全部放弃");
  if (file || row.kind == kFolder) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 6, L"复制路径");
    AppendMenuW(m, MF_STRING, 7, L"在文件资源管理器中显示");
  }
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  std::vector<wchar_t> icons;
  RowActions(row, icons);
  auto act = [&](wchar_t g) {
    for (int i = 0; i < (int)icons.size(); i++)
      if (icons[i] == g) DoAction(r, i);
  };
  wstring path = file ? RS(row).changes[row.change].path : row.kind == kFolder ? PathJoin(RS(row).top, row.folder) : L"";
  switch (cmd) {
    case 1: OpenRow(r, true); break;
    case 2: g_wb->OpenFile(path); break;
    case 3: act(ic::Remove); break;
    case 4: act(ic::Add); break;
    case 5: act(ic::Discard); break;
    case 6: SetClipboardText(hwnd, path); break;
    case 7: RevealInExplorer(path); break;
  }
}

void ScmView::MoreMenu(POINT at, bool fromHeader) {
  HMENU m = CreatePopupMenu();
  bool repo = state_ && state_->repo;
  UINT f = repo ? 0 : MF_GRAYED;
  AppendMenuW(m, MF_STRING | f, 1, L"拉取 (Pull)");
  AppendMenuW(m, MF_STRING | f, 2, L"推送 (Push)");
  AppendMenuW(m, MF_STRING | f, 3, L"抓取 (Fetch)");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | f, 4, L"签出分支...");
  AppendMenuW(m, MF_STRING | f, 5, L"提交历史...");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | f, 6, L"暂存所有更改");
  AppendMenuW(m, MF_STRING | f, 7, L"取消暂存所有更改");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | f, 8, L"在终端中打开仓库");
  if (fromHeader) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (tree_ ? 0 : MF_CHECKED), 9, L"以列表形式查看");
    AppendMenuW(m, MF_STRING | (tree_ ? MF_CHECKED : 0), 10, L"以树形式查看");
  }
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | (fromHeader ? TPM_RIGHTALIGN : 0), at.x, at.y, 0, hwnd,
                           nullptr);
  DestroyMenu(m);
  switch (cmd) {
    case 1: Pull(); break;
    case 2: Push(); break;
    case 3: Fetch(); break;
    case 4: PickBranch(); break;
    case 5: ShowLog(); break;
    case 6: StageAll(true); break;
    case 7: StageAll(false); break;
    case 8: g_wb->RunInTerminal(repo ? L"git -C " + QuoteArg(state_->top) + L" status" : wstring(L"git status")); break;
    case 9: SetTreeMode(false); break;
    case 10: SetTreeMode(true); break;
  }
}

bool ScmView::KeyDown(UINT vk, unsigned mods) {
  if (rows_.empty()) return false;
  switch (vk) {
    case VK_UP: sel_ = std::max(0, sel_ - 1); break;
    case VK_DOWN: sel_ = std::min((int)rows_.size() - 1, sel_ + 1); break;
    case VK_LEFT:
    case VK_RIGHT:
      if (sel_ >= 0 && Collapsible(rows_[sel_]) && IsCollapsed(rows_[sel_]) == (vk == VK_RIGHT)) Toggle(sel_);
      break;
    case VK_RETURN:
    case VK_SPACE:
      if (sel_ >= 0) {
        if (Collapsible(rows_[sel_])) Toggle(sel_);
        else OpenRow(sel_, vk == VK_RETURN);
      }
      break;
    default: return false;
  }
  if (sel_ >= 0 && sel_ < (int)rows_.size() && Multi() && !IEq(RS(rows_[sel_]).top, state_->top)) {
    int keep = sel_;
    SelectRepo(rows_[sel_].repo);
    sel_ = std::min(keep, (int)rows_.size() - 1);
  }
  EnsureRowVisible(sel_);
  Invalidate();
  return true;
}
