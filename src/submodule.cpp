// Git submodules in the Source Control view: the entry of a submodule in its parent's changes (what it moved by,
// staging / discarding the pointer), uninitialized submodules, the submodule commands and the long-running job
// behind them (status bar progress, cancel).
#include "submodule.h"

#include "scm.h"
#include "proc.h"
#include "chrome.h"
#include "workbench.h"
#include "textio.h"

#include <filesystem>

// ================================================================ the running command
namespace submodule {
namespace {
struct Job {
  wstring top, args, label;
  std::atomic<bool> cancel{false};
  std::mutex mu;
  wstring line;     // last line of git's output (progress)
  string partial;   // output after the last line end
  uint64_t started = 0;
};
std::shared_ptr<Job> g_job;  // UI thread
wstring g_last = L"none";    // outcome of the last run (test hook)
int g_shownSecond = -1;
wstring g_shownLine;
constexpr UINT_PTR kTickTimer = 0x5B17;

wstring LineOf(Job& j) {
  std::lock_guard lk(j.mu);
  return j.line;
}

// git's output as it comes: the last complete line (progress lines end with \r)
void Feed(Job& j, const char* d, size_t n) {
  std::lock_guard lk(j.mu);
  j.partial.append(d, n);
  size_t cut = j.partial.find_last_of("\r\n");
  if (cut == string::npos) {
    if (j.partial.size() > 8192) j.partial.erase(0, j.partial.size() - 1024);
    return;
  }
  string done = j.partial.substr(0, cut);
  j.partial.erase(0, cut + 1);
  size_t e = done.size();
  while (e > 0) {
    size_t b = done.find_last_of("\r\n", e - 1);
    size_t s = b == string::npos ? 0 : b + 1;
    wstring l = Trim(Widen(done.substr(s, e - s)));
    if (!l.empty()) {
      if (l.size() > 200) l = l.substr(0, 200) + L"…";
      j.line = l;
      return;
    }
    if (b == string::npos) break;
    e = b;
  }
}


// A clone the user cancelled (or that failed) leaves the submodule half made: its .git file points to a git
// directory without any commit, which git then takes for an initialized submodule (and a second "init" would
// not clone it again). Those, made by this run, are taken away again: the submodule is uninitialized as before.
// (worker thread; only git directories inside a .git\modules folder, with no HEAD commit, whose .git file was not
// there before the run: a submodule the user had already, on a branch without commits yet (`checkout --orphan`)
// or one git cannot read, keeps its repository)
std::vector<wstring> DeclaredDirs(const wstring& top) {
  std::vector<wstring> dirs;
  if (!IsFile(top + L"\\.gitmodules")) return dirs;
  ProcResult cfg = Git(top, L"config -z --file .gitmodules --get-regexp \\.path$");
  for (size_t p = 0; p < cfg.out.size();) {
    size_t e = cfg.out.find('\0', p);
    if (e == string::npos) e = cfg.out.size();
    string rec = cfg.out.substr(p, e - p);
    p = e + 1;
    size_t nl = rec.find('\n');
    if (nl == string::npos) continue;
    wstring rel = Widen(rec.substr(nl + 1));
    std::replace(rel.begin(), rel.end(), L'/', L'\\');
    if (!rel.empty()) dirs.push_back(NormPath(PathJoin(top, rel)));
  }
  return dirs;
}

// The submodule .git entries (lower-case paths) that exist before a run, at any depth.
void ExistingClones(const wstring& top, std::unordered_set<wstring>& had, int depth = 0) {
  if (depth > 8) return;
  for (auto& dir : DeclaredDirs(top)) {
    wstring dotgit = dir + L"\\.git";
    if (GetFileAttributesW(dotgit.c_str()) == INVALID_FILE_ATTRIBUTES || !had.insert(Lower(dotgit)).second) continue;
    ExistingClones(dir, had, depth + 1);
  }
}

void CleanPartialClones(const wstring& top, const std::unordered_set<wstring>& had, int depth = 0) {
  if (depth > 8) return;
  for (auto& dir : DeclaredDirs(top)) {
    wstring dotgit = dir + L"\\.git";
    DWORD a = GetFileAttributesW(dotgit.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) continue;
    if (Git(dir, L"rev-parse -q --verify HEAD^{commit}").ok()) {
      CleanPartialClones(dir, had, depth + 1);
      continue;
    }
    if (had.count(Lower(dotgit))) continue;  // the user's own: not made by this run
    if (a & FILE_ATTRIBUTE_DIRECTORY) continue;  // not one git made for a submodule
    string link;
    if (!ReadAll(dotgit, link, 4096) || link.compare(0, 8, "gitdir: ") != 0) continue;
    wstring gd = Trim(Widen(link.substr(8)));
    std::replace(gd.begin(), gd.end(), L'/', L'\\');
    if (!(gd.size() > 1 && gd[1] == L':')) gd = PathJoin(dir, gd);
    gd = NormPath(gd);
    if (Lower(gd).find(L"\\.git\\modules\\") == wstring::npos) continue;
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(gd), ec);
    DeleteFileW(dotgit.c_str());
  }
}
void CALLBACK Tick(HWND, UINT, UINT_PTR, DWORD) {
  if (!g_job) {
    KillTimer(g_mainHwnd, kTickTimer);
    return;
  }
  int sec = (int)((NowMs() - g_job->started) / 1000);
  wstring line = LineOf(*g_job);
  if (sec != g_shownSecond || line != g_shownLine) {
    g_shownSecond = sec;
    g_shownLine = line;
    g_wb->UpdateStatus();
  }
}
}  // namespace

bool Busy() { return g_job != nullptr; }

bool Start(const wstring& top, const wstring& args, const wstring& label, std::function<void(const ProcResult&)> done) {
  if (g_job) return false;
  auto j = std::make_shared<Job>();
  j->top = top, j->args = args, j->label = label;
  j->started = NowMs();
  g_job = j;
  g_shownSecond = -1;
  SetTimer(g_mainHwnd, kTickTimer, 250, job::UiTimer<Tick>);
  g_wb->UpdateStatus();
  auto r = std::make_shared<ProcResult>();
  StartJob([j, r] {
    std::unordered_set<wstring> had;
    ExistingClones(j->top, had);
    // (a half made clone goes also when there is no memory for what git printed)
    job::OnThrow clean([&] {
      job::Critical may;
      job::Try([&] { CleanPartialClones(j->top, had); });
    });
    *r = RunCancellable(GitCmd(j->args), j->top, j->cancel,
                                  [j](const char* d, size_t n, bool) { Feed(*j, d, n); }, 60 * 60 * 1000);
    if (!r->ok()) CleanPartialClones(j->top, had);
  }, [j, r, done] {
    if (g_job == j) g_job.reset();
    KillTimer(g_mainHwnd, kTickTimer);
    g_last = r->code == kProcCancelled ? wstring(L"cancelled") : r->ok() ? wstring(L"ok") : Format(L"failed %d", r->code);
    g_wb->UpdateStatus();
    if (done) done(*r);
  }, NoMemResult([r] { *r = NoMemoryResult(); }));
  return true;
}

void Cancel() {
  if (!g_job || g_job->cancel) return;
  g_job->cancel = true;
  g_wb->Notify(L"正在取消子模块操作...");
}

void AddStatusItems(std::vector<StatusItem>& items) {
  if (!g_job) return;
  StatusItem it;
  it.icon = ic::Sync;
  int sec = (int)((NowMs() - g_job->started) / 1000);
  wstring line = LineOf(*g_job);
  it.text = g_job->label;
  // the percentage of a clone / checkout in progress ("Receiving objects:  45% (450/1000)")
  if (size_t pc = line.find(L'%'); pc != wstring::npos) {
    size_t b = pc;
    while (b > 0 && iswdigit(line[b - 1])) b--;
    if (b < pc) it.text += L" " + line.substr(b, pc - b + 1);
  }
  if (sec >= 1) it.text += Format(L" %d 秒", sec);
  it.tip = g_job->label + (line.empty() ? L"" : L"\n" + line) + (g_job->cancel ? L"\n正在取消..." : L"\n点击取消");
  it.onClick = [] { Cancel(); };
  items.push_back(std::move(it));
}

wstring Status() {
  if (g_job) return L"busy " + g_job->label + L" | " + LineOf(*g_job);
  return L"idle " + g_last;
}
}  // namespace submodule

// ================================================================ Source Control
namespace {
bool HasGit(const wstring& dir) { return GetFileAttributesW((dir + L"\\.git").c_str()) != INVALID_FILE_ATTRIBUTES; }

wstring Slash(wstring p) {
  std::replace(p.begin(), p.end(), L'\\', L'/');
  return p;
}

wstring Short(const wstring& h) { return h.size() > 7 ? h.substr(0, 7) : h.empty() ? wstring(L"(无)") : h; }

// Uncommitted edits to the submodule's own files (what checking out another commit could lose or conflict with):
// not untracked files, not its own submodules having moved. Unknown (not loaded): what the parent's status said.
bool HasEdits(const git::Change& c) {
  git::StatePtr k = git::RepoAt(c.path);
  if (!k->repo) return c.subModified;
  for (auto& e : k->changes)
    if (!e.sub && e.x != L'?' && e.x != L'!') return true;
  return false;
}

wstring List(const std::vector<wstring>& v) {
  wstring s;
  for (size_t i = 0; i < v.size() && i < 10; i++) s += L"\n    " + v[i];
  if (v.size() > 10) s += Format(L"\n    … 共 %d 个", (int)v.size());
  return s;
}

std::vector<wstring> Lines(const string& out) {
  std::vector<wstring> v;
  for (auto& l : Split(Widen(out), L'\n')) {
    wstring t = l;
    while (!t.empty() && (t.back() == L'\r' || t.back() == L' ')) t.pop_back();
    if (!t.empty()) v.push_back(t);
  }
  return v;
}

// The report of a submodule's move from `from` to `to` (worker thread): git's two "Subproject commit" lines, the
// two commits, the commits between them, and (`content`) the changes inside the submodule.
struct Report {
  wstring subTop, label, state, from, to, fromName, toName;
  bool content = false;
};

string BuildReport(const Report& q) {
  bool repo = HasGit(q.subTop);
  wstring t = L"子模块 " + q.label + L"\n";
  if (!q.state.empty()) t += L"状态: " + q.state + L"\n";
  t += L"位置: " + q.subTop + L"\n";
  if (!repo) t += L"\n此子模块尚未初始化 (没有克隆到本地)，无法列出提交。可以用“初始化”按钮或命令“Git: 初始化并更新子模块”克隆它。\n";
  if (!q.from.empty() || !q.to.empty()) {
    t += L"\n-Subproject commit " + (q.from.empty() ? wstring(L"(无)") : q.from) + L"\n";
    t += L"+Subproject commit " + (q.to.empty() ? wstring(L"(无)") : q.to) + L"\n";
  }
  auto describe = [&](const wstring& h) -> wstring {
    if (h.empty()) return L"(无)";
    if (!repo) return Short(h);
    ProcResult r = Git(q.subTop, L"log -1 --format=%h%x09%s%x09%an%x09%ad --date=format:\"%Y-%m-%d %H:%M\" " + h);
    auto f = Split(Trim(Widen(r.out)), L'\t');
    if (!r.ok() || f.size() < 4) return Short(h) + L"  (这个提交不在子模块的本地仓库中：可能需要先在子模块中抓取)";
    return f[0] + L"  " + f[1] + L"  (" + f[2] + L", " + f[3] + L")";
  };
  size_t w = std::max(q.fromName.size(), q.toName.size());
  auto pad = [&](const wstring& s) { return s + wstring(w - s.size() + 2, L' '); };
  if (!q.from.empty() || !q.to.empty()) {
    t += L"\n" + pad(q.fromName + L":") + describe(q.from) + L"\n";
    t += pad(q.toName + L":") + describe(q.to) + L"\n";
  }
  if (repo && !q.from.empty() && !q.to.empty() && q.from != q.to) {
    const int kMax = 500;
    auto range = [&](const wstring& a, const wstring& b, const wchar_t* title, const wchar_t* mark) {
      ProcResult r = Git(q.subTop, Format(L"log --format=%%h%%x09%%s%%x09%%an%%x09%%ad --date=format:\"%%Y-%%m-%%d %%H:%%M\" --max-count=%d ", kMax + 1) + a + L".." + b);
      if (!r.ok()) return false;
      auto v = Lines(r.out);
      if (v.empty()) return true;
      bool more = (int)v.size() > kMax;
      if (more) v.resize(kMax);
      t += Format(L"\n%s (%s%d):\n", title, more ? L"至少 " : L"", (int)v.size());
      for (auto& l : v) {
        auto f = Split(l, L'\t');
        if (f.size() < 4) continue;
        t += wstring(mark) + L" " + f[0] + L"  " + f[1] + L"  (" + f[2] + L", " + f[3] + L")\n";
      }
      return true;
    };
    bool ok = range(q.from, q.to, L"新增的提交", L"+") && range(q.to, q.from, L"退回的提交 (不再包含)", L"-");
    if (!ok) t += L"\n无法列出两个提交之间的提交：至少一个提交不在子模块的本地仓库中 (可能需要先在子模块中抓取)。\n";
  }
  if (q.content && repo) {
    ProcResult st = Git(q.subTop, L"status --porcelain=v1 -uall");
    auto v = Lines(st.out);
    if (!v.empty()) {
      bool more = v.size() > 300;
      if (more) v.resize(300);
      t += Format(L"\n子模块中未提交的更改 (%s%d 个文件):\n", more ? L"至少 " : L"", (int)v.size());
      for (auto& l : v) t += L"  " + l + L"\n";
    }
  }
  if (repo) t += L"\n要查看或提交子模块内部的更改：在源代码管理视图中点击该子模块所在行的“仓库”按钮，或右键选择“打开子模块仓库”。\n";
  return Narrow(t);
}
}  // namespace

git::StatePtr ScmView::OwnerOf(const git::Change* c) const {
  auto holds = [c](const git::StatePtr& s) {
    return s && !s->changes.empty() && c >= s->changes.data() && c < s->changes.data() + s->changes.size();
  };
  for (auto& s : repos_)
    if (holds(s)) return s;
  for (auto& s : git::Repos())
    if (holds(s)) return s;
  return nullptr;
}

void ScmView::ShowSubmoduleRange(const wstring& subTop, const wstring& label, const wstring& title, const wstring& from,
                                 const wstring& to, const wstring& fromName, const wstring& toName) {
  Report q;
  q.subTop = subTop, q.label = label, q.from = from, q.to = to, q.fromName = fromName, q.toName = toName;
  StartJob([q, title] {
    string text = BuildReport(q);
    RunOnUI([text, title, q] { g_wb->OpenVirtual(title, text, L"diff", L"子模块 " + q.label + L" — " + q.fromName + L" → " + q.toName); });
  }, [] { TellNoMemory(L"无法比较子模块"); });
}

void ScmView::OpenSubmoduleChange(const Row& row) {
  const git::State& s = RS(row);
  const git::Change& c = s.changes[row.change];
  bool staged = row.group == 1;
  Report q;
  q.subTop = c.path;
  q.label = Slash(PathRel(c.path, s.top));
  q.state = git::SubmoduleText(c, staged);
  if (row.group == 0) {  // a conflict: no single pair of commits to compare
    q.state = L"合并冲突 (两边记录了不同的提交)。在子模块中签出要使用的提交，然后暂存此行。";
    q.content = true;
  } else if (staged) {
    q.from = c.subHead, q.to = c.subIndex;
    q.fromName = L"HEAD 中记录的提交", q.toName = L"暂存区记录的提交";
  } else {
    q.from = c.subIndex, q.to = c.SubPointer() ? c.subWork : c.subIndex;
    q.fromName = L"暂存区记录的提交", q.toName = L"子模块签出的提交";
    q.content = c.subModified || c.subUntracked;
    if (!c.SubPointer()) q.from.clear(), q.to.clear();  // only changes inside it
  }
  wstring title = PathName(c.path) + (staged ? L" (子模块 · 已暂存)" : L" (子模块 · 工作区)");
  wstring tip = L"子模块 " + q.label + L" — " + (staged ? L"暂存区与 HEAD 比较" : L"签出的提交与暂存区比较");
  StartJob([q, title, tip] {
    string text = BuildReport(q);
    RunOnUI([text, title, tip] { g_wb->OpenVirtual(title, text, L"diff", tip); });
  }, [] { TellNoMemory(L"无法比较子模块"); });
}

void ScmView::OpenSubmoduleRepo(const wstring& path) {
  git::StatePtr s = git::RepoAt(path);
  if (!s->repo) {
    g_wb->Notify(L"子模块“" + PathName(path) + L"”尚未初始化：先初始化它 (该行的“初始化”按钮，或命令“Git: 初始化并更新子模块”)。", 1);
    return;
  }
  // expanded, with the repositories it sits in
  for (git::StatePtr p = s; p->repo; p = p->superTop.empty() ? git::RepoAt(L"") : git::RepoAt(p->superTop))
    collapsed_.erase(L"r|" + Lower(p->top));
  g_wb->ShowSideView(SideView::Scm, false, false);
  if (!git::Select(s->top) || !git::onChanged) BuildRows();
  else git::onChanged();  // -> Update()
  for (int i = 0; i < (int)rows_.size(); i++)
    if (rows_[i].kind == kRepo && IEq(RS(rows_[i]).top, s->top)) {
      sel_ = i;
      // the repository row at the top of the changes pane, its changes below it
      scroll_ = i * RowH();
      ClampScroll();
      break;
    }
  Invalidate();
}

bool ScmView::DiscardSubmodules(const std::vector<git::Change>& subs, const wstring& top) {
  if (subs.empty()) return false;
  std::vector<wstring> run, lines, dirty, inside;
  bool lose = false;
  for (auto& c : subs) {
    wstring rel = Slash(PathRel(c.path, top));
    if (!c.SubPointer()) {
      inside.push_back(rel);
      continue;
    }
    if (HasEdits(c)) {
      dirty.push_back(rel);
      continue;
    }
    run.push_back(rel);
    lines.push_back(rel + L":  签出的 " + Short(c.subWork) + L" → 记录的 " + Short(c.subIndex));
    git::StatePtr child = git::RepoAt(c.path);
    if (child->repo && child->detached && c.subAhead > 0) lose = true;  // commits that may be on no branch
  }
  if (run.empty()) {
    wstring msg;
    if (!dirty.empty())
      msg += L"子模块中有未提交的更改：" + List(dirty) +
             L"\n\n为了不丢失这些更改，这里不会签出记录的提交。请先在子模块的仓库中提交、储藏或放弃这些更改。";
    if (!inside.empty())
      msg += wstring(msg.empty() ? L"" : L"\n\n") + L"以下子模块指向的提交没有变化，只是其中有更改：" + List(inside) +
             L"\n\n这些更改属于子模块自己的仓库：点击该行的“仓库”按钮，在子模块中查看并处理它们。";
    g_wb->Ask(msg, MB_OK | MB_ICONINFORMATION);
    return true;
  }
  wstring q = run.size() == 1 ? L"确定要放弃子模块“" + run[0] + L"”指向的提交的更改，让它回到记录的提交吗？"
                              : Format(L"确定要放弃 %d 个子模块指向的提交的更改，让它们回到记录的提交吗？", (int)run.size());
  q += L"\n\n将在子模块中签出暂存区记录的提交 (git submodule update --checkout)：" + List(lines);
  q += L"\n\n子模块的 HEAD 会变为分离状态。子模块中的提交和分支不会被删除";
  q += lose ? L"；但子模块现在处于分离的 HEAD，它签出的提交如果不在任何分支上，之后只能通过 reflog 找回。" : L"。";
  if (!dirty.empty()) q += L"\n\n以下子模块有未提交的更改，不会被处理：" + List(dirty);
  if (!inside.empty()) q += L"\n\n以下子模块只有其内部的更改，不会被处理：" + List(inside);
  if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return true;
  wstring args = L"submodule update --checkout --init --";
  for (auto& r : run) args += L" " + QuoteArg(r);
  g_wb->Notify(L"正在签出子模块记录的提交...");
  Background([top, args] { return RunCapture(GitCmd(args), top, nullptr, true, 10 * 60 * 1000); },
             [this, n = run.size()](const ProcResult& r) {
               if (!r.ok()) return ReportRemoteFailure(L"签出子模块记录的提交失败", L"", r);
               g_wb->Notify(n == 1 ? wstring(L"子模块已签出记录的提交") : Format(L"%d 个子模块已签出记录的提交", (int)n));
             });
  return true;
}

void ScmView::SubmoduleUpdate(bool init, const wstring& path) {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  if (submodule::Busy()) return g_wb->Notify(L"另一个子模块操作正在进行，请等它完成 (或在状态栏中点击取消)。", 1);
  // the repository: the selected one, or the one declaring `path`
  wstring top = state_->top;
  if (!path.empty())
    for (auto& s : git::Repos())
      for (auto& m : s->submodules)
        if (IEq(m.path, path)) top = s->top;
  git::StatePtr owner = git::RepoAt(top);
  if (!owner->repo) return;
  if (owner->submodules.empty()) return g_wb->Notify(L"仓库“" + git::RepoName(*owner) + L"”没有声明子模块 (.gitmodules)。", 1);
  // Submodules that have another commit checked out than the recorded one would be moved (their own submodules
  // too: --recursive): say which, and ask.
  std::vector<wstring> moved, dirty;
  std::function<void(const git::State&)> collect = [&](const git::State& s) {
    for (auto& c : s.changes) {
      if (!c.sub || !c.SubPointer() || c.Conflict()) continue;
      if (!path.empty() && !PathUnder(c.path, path)) continue;
      wstring rel = Slash(PathRel(c.path, top));
      moved.push_back(rel + L":  签出的 " + Short(c.subWork) + L" → 记录的 " + Short(c.subIndex));
      if (HasEdits(c)) dirty.push_back(rel);
    }
    for (auto& m : s.submodules)
      if (git::StatePtr k = git::RepoAt(m.path); k->repo && (path.empty() || PathUnder(m.path, path) || PathUnder(path, m.path)))
        collect(*k);
  };
  collect(*owner);
  int uninit = 0;
  for (auto& m : owner->submodules) uninit += !m.initialized && (path.empty() || IEq(m.path, path));
  if (!moved.empty()) {
    wstring q = (init ? L"初始化并更新子模块" : L"更新子模块") + wstring(L"会在以下子模块中签出记录的提交 (它们现在签出的是别的提交)：") +
                List(moved) + L"\n\n子模块的 HEAD 会变为分离状态；子模块中的提交和分支不会被删除。";
    if (!dirty.empty())
      q += L"\n\n以下子模块有未提交的更改：git 会尽量保留它们，若与要签出的提交冲突，这个子模块的更新会失败：" + List(dirty);
    q += L"\n\n继续吗？";
    if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
  } else if (!init && uninit == (int)owner->submodules.size() && path.empty()) {
    return g_wb->Notify(L"子模块都还没有初始化：请使用“Git: 初始化并更新子模块”。", 1);
  }
  wstring args = L"submodule update" + wstring(init ? L" --init" : L"") + L" --recursive --progress";
  if (!path.empty()) args += L" -- " + QuoteArg(Slash(PathRel(path, top)));
  wstring what = path.empty() ? wstring(L"子模块") : L"子模块“" + Slash(PathRel(path, top)) + L"”";
  RunSubmoduleJob(top, args, (init ? L"正在初始化并更新" : L"正在更新") + what + L"…",
                  init ? what + L"已初始化并更新" : what + L"已更新到记录的提交");
}

void ScmView::RunSubmoduleJob(const wstring& top, const wstring& args, const wstring& label, const wstring& doneText) {
  if (!submodule::Start(top, args, label, [this, label, doneText](const ProcResult& r) {
        std::vector<DocPtr> docs = g_wb->Docs();
        for (auto& d : docs) g_wb->ReloadIfChanged(d.get());
        git::Rescan();
        git::Refresh(g_wb->root);
        if (r.code == kProcCancelled)
          return g_wb->Notify(L"子模块操作已取消。已经完成的子模块保持更新后的状态，再次运行可以继续。", 1);
        wstring what = label;
        while (!what.empty() && (what.back() == L'…' || what.back() == L'.')) what.pop_back();
        if (IStarts(what, L"正在")) what = what.substr(2);
        if (!r.ok()) return ReportRemoteFailure(what + L"失败", L"", r);
        int n = 0;
        for (auto& l : Lines(r.out + "\n" + r.err)) n += l.find(L"checked out '") != wstring::npos;
        g_wb->Notify(n ? doneText + Format(L" (%d 个子模块签出了提交)", n) : doneText);
      }))
    g_wb->Notify(L"另一个子模块操作正在进行，请等它完成 (或在状态栏中点击取消)。", 1);
  // (its progress: the status bar item)
}

void ScmView::SubmoduleSync() {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  if (state_->submodules.empty()) return g_wb->Notify(L"仓库“" + git::RepoName(*state_) + L"”没有声明子模块 (.gitmodules)。", 1);
  wstring top = state_->top;
  g_wb->Notify(L"正在同步子模块 URL...");
  Background([top] { return Git(top, L"submodule sync --recursive"); }, [this](const ProcResult& r) {
    if (!r.ok()) return ReportFailure(L"同步子模块 URL 失败", r);
    int n = 0;
    for (auto& l : Lines(r.out + "\n" + r.err)) n += IStarts(l, L"Synchronizing submodule url for");
    g_wb->Notify(n ? Format(L"已按 .gitmodules 同步 %d 个子模块的 URL", n) : wstring(L"没有已初始化的子模块需要同步 URL"));
  });
}

void ScmView::PullWithSubmodules() {
  wstring top = state_->top;
  std::unordered_map<wstring, wstring> before;  // lower-case path -> recorded commit
  for (auto& m : state_->submodules) before[Lower(m.path)] = m.recorded;
  RunGit(L"pull", L"正在拉取...", [this, top, before](bool ok) {
    if (!ok) return;
    StartJob([this, top, before] {
      // what the index records now, for every submodule .gitmodules declares after the pull
      struct Moved {
        wstring path, from, to;
        bool initialized = false;
      };
      std::vector<Moved> moved;
      ProcResult cfg = Git(top, L"config -z --file .gitmodules --get-regexp \\.path$");
      wstring args = L"ls-files -s -z --";
      int n = 0;
      for (size_t p = 0; p < cfg.out.size();) {
        size_t e = cfg.out.find('\0', p);
        if (e == string::npos) e = cfg.out.size();
        string rec = cfg.out.substr(p, e - p);
        p = e + 1;
        size_t nl = rec.find('\n');
        if (nl == string::npos) continue;
        args += L" " + QuoteArg(Widen(rec.substr(nl + 1)));
        n++;
      }
      if (n) {
        ProcResult ls = Git(top, args);
        for (size_t p = 0; p < ls.out.size();) {
          size_t e = ls.out.find('\0', p);
          if (e == string::npos) e = ls.out.size();
          string ent = ls.out.substr(p, e - p);  // "160000 <hash> 0\t<path>"
          p = e + 1;
          size_t tab = ent.find('\t'), sp = ent.find(' ', 7);
          if (tab == string::npos || sp == string::npos || ent.compare(0, 7, "160000 ") != 0) continue;
          wstring rel = Widen(ent.substr(tab + 1)), hash = Widen(ent.substr(7, sp - 7));
          std::replace(rel.begin(), rel.end(), L'/', L'\\');
          wstring abs = PathJoin(top, rel);
          auto it = before.find(Lower(abs));
          wstring was = it == before.end() ? wstring() : it->second;
          if (was == hash) continue;
          Moved m{abs, was, hash, HasGit(abs)};
          if (m.initialized) {  // (`submodule.recurse` makes the pull update them itself)
            ProcResult h = Git(abs, L"rev-parse -q --verify HEAD");
            if (Trim(Widen(h.out)) == hash) continue;
          }
          moved.push_back(std::move(m));
        }
      }
      if (moved.empty()) return;
      RunOnUI([this, top, moved] {
        std::vector<wstring> lines, dirty;
        for (auto& m : moved) {
          wstring rel = Slash(PathRel(m.path, top));
          lines.push_back(m.initialized ? rel + L":  " + Short(m.from) + L" → " + Short(m.to) : rel + L":  新的子模块，尚未初始化");
          git::StatePtr k = git::RepoAt(m.path);
          bool d = false;
          for (auto& c : k->changes) d = d || (!c.sub && c.x != L'?' && c.x != L'!');
          if (k->repo && d) dirty.push_back(rel);
        }
        wstring q = L"子模块指向了新的提交，要更新子模块吗？" + List(lines) +
                    L"\n\n将运行 git submodule update --init --recursive，在这些子模块中签出拉取后记录的提交。";
        if (!dirty.empty()) q += L"\n\n以下子模块有未提交的更改，若与要签出的提交冲突，它的更新会失败：" + List(dirty);
        q += L"\n\n选择“否”时，它们在“更改”中显示为指向了其他提交 (不要暂存这些行：那会把旧的提交重新记录回去)。";
        if (g_wb->Ask(q, MB_YESNO | MB_ICONQUESTION) != IDYES) return;
        if (submodule::Busy()) return g_wb->Notify(L"另一个子模块操作正在进行，请等它完成后再更新子模块。", 1);
        RunSubmoduleJob(top, L"submodule update --init --recursive --progress", L"正在更新子模块…", L"子模块已更新到拉取后记录的提交");
      });
    }, [] { TellNoMemory(L"没有检查子模块是否需要更新"); });
  }, top);
}

void ScmView::SubmoduleRowMenu(int r) {
  const Row row = rows_[r];
  const git::State& s = RS(row);
  HMENU m = CreatePopupMenu();
  wstring path;
  bool pointer = false;
  if (row.kind == kChange) {
    const git::Change& c = s.changes[row.change];
    path = c.path;
    pointer = c.SubPointer();
    AppendMenuW(m, MF_STRING, 1, L"打开更改 (提交列表)");
    AppendMenuW(m, MF_STRING | (HasGit(path) ? 0 : MF_GRAYED), 2, L"打开子模块仓库");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (row.group == 1) AppendMenuW(m, MF_STRING, 3, L"取消暂存");
    else if (row.group == 0 || pointer) AppendMenuW(m, MF_STRING, 4, L"暂存 (记录签出的提交)");
    if (row.group == 2 && pointer) AppendMenuW(m, MF_STRING, 5, L"放弃更改 (签出记录的提交)...");
  } else if (row.kind == kSubInit) {
    path = s.submodules[row.change].path;
    AppendMenuW(m, MF_STRING, 10, L"初始化并更新此子模块");
  } else {
    AppendMenuW(m, MF_STRING, 10, L"初始化并更新全部子模块");
  }
  if (!path.empty()) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 6, L"复制路径");
    AppendMenuW(m, MF_STRING, 7, L"在文件资源管理器中显示");
  }
  const wstring id = RowId(row);
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd <= 0) return;
  // (a refresh while the menu was open rebuilds the rows: the action goes to the row showing the same entry)
  if (cmd == 1 || cmd == 3 || cmd == 4 || cmd == 5 || cmd == 10) {
    r = FindRow(id);
    if (r < 0) return g_wb->Notify(L"更改列表在此期间已刷新，该项已不在原处，没有执行任何操作。", 1);
  }
  std::vector<wchar_t> icons;
  if (r >= 0 && r < (int)rows_.size()) RowActions(rows_[r], icons);
  auto act = [&](wchar_t g) {
    for (int i = 0; i < (int)icons.size(); i++)
      if (icons[i] == g) return DoAction(r, i);
  };
  switch (cmd) {
    case 1: OpenRow(r, true); break;
    case 2: OpenSubmoduleRepo(path); break;
    case 3: act(ic::Remove); break;
    case 4: act(ic::Add); break;
    case 5: act(ic::Discard); break;
    case 6: SetClipboardText(hwnd, path); break;
    case 7: RevealInExplorer(path); break;
    case 10: act(ic::CloudDown); break;
  }
}

wstring ScmView::SubmoduleRemote(const wstring& op, const wstring& arg) {
  if (op == L"submodules") {
    // repository | submodule path | initialized | recorded | checked out | branch | state
    wstring s;
    for (auto& r : git::Repos()) {
      if (!r->superTop.empty())
        s += L"repo " + git::RepoName(*r) + L" submodule-of " + git::RepoName(*git::RepoAt(r->superTop)) + L" (" + git::BranchLabel(*r) + L")\n";
      for (auto& m : r->submodules) {
        wstring state = m.initialized ? L"clean" : L"not initialized";
        for (auto& c : r->changes)
          if (c.sub && IEq(c.path, m.path)) state = (c.Staged() ? L"staged: " + git::SubmoduleText(c, true) + L"; " : L"") +
                                                     (c.y != L' ' ? git::SubmoduleText(c, false) : L"");
        git::StatePtr k = git::RepoAt(m.path);
        s += git::RepoName(*r) + L" | " + Slash(PathRel(m.path, r->top)) + Format(L" | init=%d", (int)m.initialized) +
             L" | recorded=" + Short(m.recorded) + L" | head=" + Short(m.head) +
             L" | " + (k->repo ? git::BranchLabel(*k) : wstring(L"-")) + L" | " + state + L"\n";
      }
    }
    return s.empty() ? L"(no submodules)" : s;
  }
  // submodule init|update|sync|status|cancel|open [path]
  size_t sp = arg.find(L' ');
  wstring sub = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  wstring path;
  if (!rest.empty()) {
    path = rest;
    std::replace(path.begin(), path.end(), L'/', L'\\');
    if (!(path.size() > 1 && path[1] == L':') && state_) path = PathJoin(state_->top, path);
    path = NormPath(path);
  }
  if (sub == L"init" || sub == L"update") return SubmoduleUpdate(sub == L"init", path), submodule::Status();
  if (sub == L"sync") return SubmoduleSync(), L"ok";
  if (sub == L"status") return submodule::Status() + Format(L" busy=%d refreshMs=%d", (int)busy_, git::LastRefreshMs());
  if (sub == L"cancel") return submodule::Cancel(), submodule::Status();
  if (sub == L"open") return OpenSubmoduleRepo(path), L"ok";
  return L"error: submodule init|update|sync|status|cancel|open [path]";
}
