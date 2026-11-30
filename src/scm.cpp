#include "scm.h"

#include "proc.h"
#include "quickpick.h"
#include "chrome.h"
#include "workbench.h"
#include "files.h"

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
static const wchar_t* kGroupNames[3] = {L"合并冲突", L"暂存的更改", L"更改"};

ScmView::ScmView() = default;
ScmView::~ScmView() = default;

bool ScmView::CreateView(HWND parent) {
  if (!Create(parent)) return false;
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
  if (!msg_) return;
  bool show = state_ && state_->repo;
  msg_->Show(show);
  msg_->ApplyFont(dpi);
  msg_->Move(Px(12), Px(InputTop() + 4),Px(W() - 24), Px(inputH_ - 8));
}

std::vector<const git::Change*> ScmView::GroupChanges(int group) const {
  std::vector<const git::Change*> v;
  if (!state_) return v;
  for (auto& c : state_->changes) {
    if (c.x == L'!') continue;
    bool in = group == 0 ? c.Conflict() : group == 1 ? (!c.Conflict() && c.Staged()) : (!c.Conflict() && c.Unstaged());
    if (in) v.push_back(&c);
  }
  return v;
}

void ScmView::BuildRows() {
  rows_.clear();
  if (!state_ || !state_->repo) return;
  for (int g = 0; g < 3; g++) {
    auto ch = GroupChanges(g);
    if (ch.empty() && g != 2) continue;
    if (ch.empty() && g == 2 && !rows_.empty()) continue;
    Row h;
    h.kind = 0, h.group = g, h.count = (int)ch.size();
    rows_.push_back(h);
    if (collapsed_[g]) continue;
    for (auto* c : ch) {
      Row r;
      r.kind = 1, r.group = g;
      r.change = (int)(c - state_->changes.data());
      rows_.push_back(r);
    }
  }
}

void ScmView::Update() {
  auto prev = state_;
  state_ = git::Current();
  if (msg_ && prev && !IEq(prev->top, state_->top)) {  // switched repository: keep a draft message per repo
    if (prev->repo) drafts_[Lower(prev->top)] = msg_->Text();
    msg_->SetText(drafts_[Lower(state_->top)]);
    sel_ = -1;
    scroll_ = 0;
  }
  BuildRows();
  if (sel_ >= (int)rows_.size()) sel_ = (int)rows_.size() - 1;
  Resized();
  Invalidate();
}

void ScmView::RowActions(const Row& r, std::vector<wchar_t>& icons) const {
  icons.clear();
  if (r.kind == 0) {
    if (r.group == 1) icons = {ic::Remove};
    else if (r.group == 2 && r.count) icons = {ic::Discard, ic::Add};
    else if (r.group == 0 && r.count) icons = {ic::Add};
    return;
  }
  if (r.group == 1) icons = {ic::GoToFile, ic::Remove};
  else if (r.group == 2) icons = {ic::GoToFile, ic::Discard, ic::Add};
  else icons = {ic::GoToFile, ic::Add};
}

void ScmView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.sideBg);
  c.Text(L"源代码管理", 20, 0, W() - 100, 35, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
  if (g_wb->root.empty()) {
    c.Text(L"打开文件夹以使用 Git 功能。", 20, 44, W() - 40, 40, t.fg, gfx::Fmt(gfx::Role::UI));
    return;
  }
  // header actions: commit, refresh, more
  const wchar_t hdr[3] = {ic::Check, ic::Refresh, ic::Ellipsis};
  for (int i = 0; i < 3; i++) {
    float x = W() - 28 - (2 - i) * 24;
    if (hoverHeader_ == i) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
    c.Icon(hdr[i], x + 10, 17, t.fg);
  }
  if (!state_ || !state_->repo) {
    c.Text(L"当前文件夹不是 Git 仓库。", 20, 44, W() - 40, 24, t.fg, gfx::Fmt(gfx::Role::UI));
    float by = 76;
    c.FillRound(20, by, W() - 40, 28, 2, hover_ == -100 ? t.buttonHover : t.buttonBg);
    c.Text(L"初始化仓库", 20, by, W() - 40, 28, t.buttonFg, gfx::Fmt(gfx::Role::UI), DWRITE_TEXT_ALIGNMENT_CENTER);
    return;
  }
  // repository selector (only with several repositories)
  if (Multi()) {
    c.FillRound(8, 37, W() - 16, 24, 3, hover_ == -102 ? t.hover : t.inputBg);
    c.Icon(ic::Repo, 20, 49, t.fg, gfx::Role::IconSmall);
    wstring name = git::RepoName(*state_);
    float nw = std::min(gfx::TextWidth(name, gfx::Fmt(gfx::Role::UIBold)) + 2, W() - 32 - 30);
    c.Text(name, 32, 37, nw, 24, t.fg, gfx::Fmt(gfx::Role::UIBold));
    if (32 + nw + 8 < W() - 34)
      c.Text(state_->branch, 32 + nw + 6, 37, W() - 34 - (32 + nw + 6), 24, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    c.Icon(ic::ChevronDown, W() - 22, 49, t.fgMuted, gfx::Role::IconSmall);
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
  float top = ListTop();
  c.PushClip(0, top, W(), H() - top);
  std::vector<wchar_t> icons;
  float rh = RowH();
  for (int i = 0; i < (int)rows_.size(); i++) {
    float y = top + i * rh - scroll_;
    if (y + rh < top || y > H()) continue;
    const Row& r = rows_[i];
    bool hov = i == hover_, sel = i == sel_;
    if (sel) c.Fill(0, y, W(), rh, HasFocus() ? t.selected : t.selectedInactive);
    else if (hov) c.Fill(0, y, W(), rh, t.hover);
    if (r.kind == 0) {
      c.Icon(collapsed_[r.group] ? ic::ChevronRight : ic::ChevronDown, 14, y + rh / 2, t.fg, gfx::Role::IconSmall);
      c.Text(kGroupNames[r.group], 24, y, W() - 100, rh, t.fg, gfx::Fmt(gfx::Role::UIBold));
      wstring n = std::to_wstring(r.count);
      float bw = std::max(18.f, gfx::TextWidth(n, gfx::Fmt(gfx::Role::UISmall)) + 10);
      if (!hov) {
        c.FillRound(W() - 16 - bw, y + 3, bw, rh - 6, (rh - 6) / 2, t.badgeBg);
        c.Text(n, W() - 16 - bw, y + 3, bw, rh - 6, t.badgeFg, gfx::Fmt(gfx::Role::UISmall), DWRITE_TEXT_ALIGNMENT_CENTER);
      }
    } else {
      const git::Change& ch = state_->changes[r.change];
      wchar_t letter = r.group == 0 ? L'C' : r.group == 1 ? ch.x : (ch.x == L'?' ? L'U' : ch.y);
      if (letter == L'T') letter = L'M';
      D2D1_COLOR_F col = git::DecoColor(letter);
      wstring name = PathName(ch.path);
      wstring dir = PathRel(PathParent(ch.path), state_->top);
      c.Icon(ic::File, 36, y + rh / 2, t.fgMuted, gfx::Role::IconSmall);
      float nx = 48;
      float nw = gfx::TextWidth(name, gfx::Fmt(gfx::Role::UI));
      bool del = letter == L'D';
      c.Text(name, nx, y, W() - nx - 30, rh, del ? t.gitDeleted : col, gfx::Fmt(gfx::Role::UI));
      if (del) c.Line(nx, y + rh / 2, nx + std::min(nw, W() - nx - 30), y + rh / 2, t.gitDeleted);
      if (!dir.empty() && nx + nw + 8 < W() - 30)
        c.Text(dir, nx + nw + 6, y, W() - (nx + nw + 6) - 30, rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
      if (!hov) c.Text(wstring(1, letter), W() - 26, y, 16, rh, col, gfx::Fmt(gfx::Role::UI), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    if (hov || (sel && HasFocus())) {
      RowActions(r, icons);
      for (int a = 0; a < (int)icons.size(); a++) {
        float ax = W() - 14 - (icons.size() - a) * 22;
        if (hov && hoverAction_ == a) c.FillRound(ax, y + 1, 20, rh - 2, 3, t.hover);
        c.Icon(icons[a], ax + 10, y + rh / 2, t.fg, gfx::Role::IconSmall);
      }
    }
  }
  c.PopClip();
  if (rows_.size() == 1 && rows_[0].count == 0)
    c.Text(L"没有更改", 24, top + rh + 4, W() - 40, rh, t.fgMuted, gfx::Fmt(gfx::Role::UI));
  vbar_.total = rows_.size() * rh;
  vbar_.page = H() - top;
  vbar_.pos = scroll_;
  vbar_.SetTrack(W() - 10, top, H() - top);
  vbar_.Paint(c);
}

int ScmView::HitRow(float y) const {
  float top = ListTop();
  if (y < top) return -1;
  int i = (int)((y - top + scroll_) / RowH());
  return i >= 0 && i < (int)rows_.size() ? i : -1;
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
  for (int i = 0; i < 3; i++) {
    float ax = W() - 28 - (2 - i) * 24;
    if (x >= ax - 1 && x < ax + 21) return i;
  }
  return -1;
}

void ScmView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = (float)vbar_.pos;
      Invalidate();
    }
    return;
  }
  int h = HitRow(y), a = HitAction(h, x), hh = HitHeaderAction(x, y);
  if (state_ && state_->repo) {
    float by = InputTop() + inputH_ + 8;
    if (y >= by && y < by + 28 && x >= 8 && x < W() - 8) h = -101;
    if (Multi() && y >= 37 && y < 61 && x >= 8 && x < W() - 8) h = -102;
  } else if (!g_wb->root.empty() && y >= 76 && y < 104 && x >= 20 && x < W() - 20) h = -100;
  if (h != hover_ || a != hoverAction_ || hh != hoverHeader_) {
    hover_ = h, hoverAction_ = a, hoverHeader_ = hh;
    Invalidate();
    static const wchar_t* tips[3] = {L"提交 (Ctrl+Enter)", L"刷新", L"更多操作..."};
    if (hh >= 0) ShowTip(hwnd, tips[hh]);
    else if (h == -102) ShowTip(hwnd, L"切换仓库");
    else if (a >= 0 && h >= 0) {
      std::vector<wchar_t> icons;
      RowActions(rows_[h], icons);
      wchar_t g = icons[a];
      ShowTip(hwnd, g == ic::GoToFile ? L"打开文件" : g == ic::Discard ? L"放弃更改" : g == ic::Add ? L"暂存更改" : L"取消暂存");
    } else HideTip();
  }
}

void ScmView::MouseLeave() {
  hover_ = hoverAction_ = hoverHeader_ = -1;
  HideTip();
  Invalidate();
}

void ScmView::Wheel(float n, bool, unsigned) {
  float maxS = std::max(0.f, rows_.size() * RowH() - (H() - ListTop()));
  scroll_ = std::clamp(scroll_ - n * RowH() * 3, 0.f, maxS);
  Invalidate();
}

void ScmView::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  HideTip();
  if (vbar_.Down(x, y)) {
    scroll_ = (float)vbar_.pos;
    Capture(true);
    return;
  }
  Focus();
  int hh = HitHeaderAction(x, y);
  if (hh == 0) return Commit();
  if (hh == 1) {
    git::Rescan();
    return git::Refresh(g_wb->root);
  }
  if (hh == 2) return MoreMenu();
  if (hover_ == -100) {
    git::Rescan();
    RunGit(L"init", L"正在初始化仓库...");
    return;
  }
  if (hover_ == -102) return RepoMenu();
  if (hover_ == -101) return Commit();
  int r = HitRow(y);
  if (r < 0) return;
  sel_ = r;
  Invalidate();
  if (b == 1) return RowMenu(r);
  int a = HitAction(r, x);
  if (a >= 0) return DoAction(r, a);
  if (rows_[r].kind == 0) {
    collapsed_[rows_[r].group] = !collapsed_[rows_[r].group];
    BuildRows();
    Invalidate();
    return;
  }
  OpenRow(r, dbl);
}

void ScmView::OpenRow(int r, bool pin) {
  const Row& row = rows_[r];
  if (row.kind != 1) return;
  const git::Change& ch = state_->changes[row.change];
  if (row.group == 0 || (row.group == 2 && ch.x == L'?') || ch.y == L'D' && row.group == 2) {
    if (ch.y == L'D' || ch.x == L'D') g_wb->OpenDiff(ch.path, row.group == 1);
    else g_wb->OpenFile(ch.path, -1, -1, -1, pin);
    return;
  }
  g_wb->OpenDiff(ch.path, row.group == 1);
  if (!pin) return;
}

void ScmView::DoAction(int r, int a) {
  const Row& row = rows_[r];
  std::vector<wchar_t> icons;
  RowActions(row, icons);
  if (a < 0 || a >= (int)icons.size()) return;
  wchar_t g = icons[a];
  std::vector<const git::Change*> items;
  if (row.kind == 0) items = GroupChanges(row.group);
  else items.push_back(&state_->changes[row.change]);
  if (items.empty()) return;
  if (g == ic::GoToFile) {
    g_wb->OpenFile(items[0]->path);
    return;
  }
  if (g == ic::Discard) return Discard(items);
  wstring paths;
  for (auto* c : items) {
    paths += L" " + QuoteArg(PathRel(c->path, state_->top));
    if (!c->orig.empty() && g == ic::Remove) paths += L" " + QuoteArg(PathRel(c->orig, state_->top));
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
  const Row& row = rows_[r];
  HMENU m = CreatePopupMenu();
  if (row.kind == 1) {
    AppendMenuW(m, MF_STRING, 1, L"打开更改");
    AppendMenuW(m, MF_STRING, 2, L"打开文件");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  if (row.group == 1) AppendMenuW(m, MF_STRING, 3, row.kind ? L"取消暂存" : L"全部取消暂存");
  else AppendMenuW(m, MF_STRING, 4, row.kind ? L"暂存更改" : L"全部暂存");
  if (row.group == 2) AppendMenuW(m, MF_STRING, 5, row.kind ? L"放弃更改" : L"全部放弃");
  if (row.kind == 1) {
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
  const git::Change* ch = row.kind == 1 ? &state_->changes[row.change] : nullptr;
  switch (cmd) {
    case 1: OpenRow(r, true); break;
    case 2: if (ch) g_wb->OpenFile(ch->path); break;
    case 3: act(ic::Remove); break;
    case 4: act(ic::Add); break;
    case 5: act(ic::Discard); break;
    case 6: if (ch) SetClipboardText(hwnd, ch->path); break;
    case 7: if (ch) RevealInExplorer(ch->path); break;
  }
}

void ScmView::MoreMenu() {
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
  POINT p{(LONG)Px(W() - 20), (LONG)Px(30)};
  ClientToScreen(hwnd, &p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTALIGN, p.x, p.y, 0, hwnd, nullptr);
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
  }
}

void ScmView::RepoMenu() {
  auto repos = git::Repos();  // copy: a refresh may land while the menu is open
  HMENU m = CreatePopupMenu();
  for (int i = 0; i < (int)repos.size(); i++) {
    int n = 0;
    for (auto& c : repos[i]->changes)
      if (c.x != L'!') n++;
    wstring label = git::RepoName(*repos[i]) + L"  (" + repos[i]->branch + L")";
    if (n) label += L"\t" + std::to_wstring(n);
    AppendMenuW(m, MF_STRING | (IEq(repos[i]->top, state_->top) ? MF_CHECKED : 0), i + 1, label.c_str());
  }
  POINT p{(LONG)Px(8), (LONG)Px(62)};
  ClientToScreen(hwnd, &p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd < 1 || cmd > (int)repos.size()) return;
  if (git::Select(repos[cmd - 1]->top) && git::onChanged) git::onChanged();
}

bool ScmView::KeyDown(UINT vk, unsigned mods) {
  if (rows_.empty()) return false;
  switch (vk) {
    case VK_UP: sel_ = std::max(0, sel_ - 1); break;
    case VK_DOWN: sel_ = std::min((int)rows_.size() - 1, sel_ + 1); break;
    case VK_RETURN:
    case VK_SPACE:
      if (sel_ >= 0) {
        if (rows_[sel_].kind == 0) {
          collapsed_[rows_[sel_].group] = !collapsed_[rows_[sel_].group];
          BuildRows();
        } else OpenRow(sel_, vk == VK_RETURN);
      }
      break;
    default: return false;
  }
  float top = ListTop(), y = sel_ * RowH();
  if (y < scroll_) scroll_ = y;
  if (y + RowH() > scroll_ + (H() - top)) scroll_ = y + RowH() - (H() - top);
  Invalidate();
  return true;
}
