// Git worktrees: the pick list ("Git: 工作树..."), creating ("Git: 新建工作树..."), removing, locking and
// pruning them. Every git call runs on a worker thread; results come back with RunOnUI. Lists are dropped
// when the window shows another folder by the time they are ready; finished operations are always reported.
#include "worktree.h"
#include <condition_variable>
#include "gfx.h"
#include "proc.h"
#include "quickpick.h"
#include "scm.h"
#include "workbench.h"

namespace worktree {
namespace {

// git's messages in English, whatever the user's locale: the failures are recognized by their text.
const std::vector<wstring> kEnvC = {L"LC_ALL=C", L"LANG=C", L"LANGUAGE=C"};
ProcResult GitC(const wstring& cwd, const wstring& args) { return Git(cwd, args, nullptr, kEnvC); }

struct Entry {
  wstring path;    // absolute, backslash separated
  wstring head;    // commit hash ("" for an unborn branch)
  wstring branch;  // short name; "" when detached or bare
  bool bare = false, detached = false, locked = false, prunable = false, main = false;
  wstring lockReason;
  int changes = -1;  // uncommitted changes (status entries, untracked included); -1 unknown / not applicable
};

struct List {
  bool ok = false;
  wstring error;  // plain-language reason when !ok
  wstring top;    // the repository (worktree) the list was read from
  std::vector<Entry> items;  // items[0] is the main worktree
};
using ListPtr = std::shared_ptr<const List>;

constexpr int kRecordGone = 0x7ffe;  // `worktree remove` failed, but the record is gone (files left behind)

bool s_busy = false;  // a worktree operation is running (UI thread only)
wstring s_last;       // last status / result text (test hook; UI thread only)

std::mutex s_cacheMu;
std::unordered_map<wstring, int> s_countCache;  // lower-case path -> last known change count

std::unordered_map<wstring, Linked> s_linked;  // lower-case top -> LinkedOf result (UI thread only)

wstring Short(const wstring& hash) { return hash.substr(0, 7); }

wstring GitPath(const string& s) {
  wstring p = Widen(s);
  std::replace(p.begin(), p.end(), L'/', L'\\');
  return NormPath(p);
}

wstring Unquote(wstring s) {
  if (s.size() < 2 || s.front() != L'"' || s.back() != L'"') return s;
  wstring r;
  for (size_t i = 1; i + 1 < s.size(); i++) {
    if (s[i] == L'\\' && i + 2 < s.size()) {
      wchar_t c = s[++i];
      r += c == L'n' ? L'\n' : c == L't' ? L'\t' : c;
    } else r += s[i];
  }
  return r;
}

// git's own words for a failure, without its advice lines; a long output is cut.
wstring GitOut(const ProcResult& r) {
  std::vector<wstring> keep;
  for (auto& line : Split(Widen(r.err + (r.err.empty() || r.out.empty() ? "" : "\n") + r.out), L'\n')) {
    wstring l = line;
    while (!l.empty() && (l.back() == L'\r' || l.back() == L' ')) l.pop_back();
    if (Trim(l).empty() || IStarts(Trim(l), L"hint:")) continue;
    keep.push_back(std::move(l));
  }
  if (keep.size() > 20) {
    keep.resize(19);
    keep.push_back(L"...");
  }
  wstring s;
  for (auto& l : keep) s += (s.empty() ? L"" : L"\n") + l;
  return s;
}

bool Has(const string& s, const char* what) { return s.find(what) != string::npos; }

bool DirEmpty(const wstring& p) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((p + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return true;
  bool empty = true;
  do {
    if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) {
      empty = false;
      break;
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return empty;
}

wstring BranchText(const Entry& e) {
  if (e.bare) return L"裸仓库";
  if (!e.branch.empty()) return e.branch;
  return e.head.empty() ? L"分离 HEAD" : L"分离 HEAD @" + Short(e.head);
}

void Report(const wstring& text, int level = 0) {
  s_last = text;
  g_wb->Notify(text, level);
}

// A refusal or failure: a short status message and a dialog with the reason and git's output underneath.
void Fail(const wstring& what, const wstring& why, const ProcResult* r) {
  wstring out = r ? GitOut(*r) : L"";
  if (r && out.empty()) out = Format(L"git 退出码 %d", r->code);
  wstring text = what + L"。" + (why.empty() ? L"" : L"\n\n" + why) + (out.empty() ? L"" : L"\n\ngit 的输出：\n" + out);
  s_last = text;
  for (auto& c : s_last)
    if (c == L'\n') c = L' ';
  g_wb->Notify(what, 2);
  g_wb->Ask(text, MB_OK | MB_ICONWARNING);
}

bool Busy() {
  if (!s_busy) return false;
  g_wb->Notify(L"另一个工作树操作正在进行，请稍候。", 1);
  return true;
}

void ParseRecords(const string& out, char sep, List& l) {
  Entry cur;
  bool have = false;
  auto flush = [&] {
    if (have) l.items.push_back(cur);
    cur = Entry();
    have = false;
  };
  size_t i = 0;
  while (i < out.size()) {
    size_t j = out.find(sep, i);
    if (j == string::npos) j = out.size();
    string line = out.substr(i, j - i);
    i = j + 1;
    if (sep == '\n' && !line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) {
      flush();
      continue;
    }
    size_t sp = line.find(' ');
    string key = line.substr(0, sp), val = sp == string::npos ? "" : line.substr(sp + 1);
    if (key == "worktree") {
      flush();
      cur.path = GitPath(sep == '\n' ? Narrow(Unquote(Widen(val))) : val);
      have = true;
    } else if (key == "HEAD") cur.head = Widen(val);
    else if (key == "branch") {
      wstring b = Widen(val);
      cur.branch = IStarts(b, L"refs/heads/") ? b.substr(11) : b;
    } else if (key == "detached") cur.detached = true;
    else if (key == "bare") cur.bare = true;
    else if (key == "locked") {
      cur.locked = true;
      cur.lockReason = Trim(sep == '\n' ? Unquote(Widen(val)) : Widen(val));
    } else if (key == "prunable") cur.prunable = true;
  }
  flush();
}

// Worker thread: the worktrees of the repository at `top` (without change counts).
List Load(const wstring& top) {
  List l;
  l.top = top;
  if (GitExe().empty()) {
    l.error = L"找不到 git。请安装 Git for Windows，或者把 git 加入 PATH。";
    return l;
  }
  ProcResult r = GitC(top, L"worktree list --porcelain -z");
  char sep = '\0';
  if (!r.ok()) {  // -z is new in git 2.36
    r = GitC(top, L"worktree list --porcelain");
    sep = '\n';
  }
  if (!r.ok()) {
    string e = r.err + r.out;
    if (Has(e, "is not a git command") || Has(e, "usage: git worktree") || Has(e, "unknown subcommand"))
      l.error = L"此 Git 版本过旧，不支持工作树。列出工作树需要 Git 2.7 或更高版本 (删除工作树需要 2.17)。\n\n" + GitOut(r);
    else if (Has(e, "not a git repository"))
      l.error = L"这里不是 Git 仓库。";
    else
      l.error = L"无法读取工作树列表。\n\n" + GitOut(r);
    return l;
  }
  ParseRecords(r.out, sep, l);
  if (l.items.empty()) {
    l.error = L"git 没有列出任何工作树。";
    return l;
  }
  l.items[0].main = true;
  for (auto& e : l.items)  // older git does not report prunable worktrees
    if (!e.bare && !e.prunable && !IsDir(e.path)) e.prunable = true;
  l.ok = true;
  return l;
}

struct Counts {
  bool ok = false;
  int tracked = 0, untracked = 0;
};

// Worker thread: uncommitted changes of a worktree. `allUntracked`: count each untracked file (not folders).
Counts CountChanges(const wstring& path, bool allUntracked) {
  Counts c;
  ProcResult r = Git(path, allUntracked ? L"status --porcelain=v1 -z -uall" : L"status --porcelain=v1 -z");
  if (!r.ok()) return c;
  c.ok = true;
  auto tok = Split(Widen(r.out), L'\0');
  for (size_t i = 0; i < tok.size(); i++) {
    const wstring& t = tok[i];
    if (t.size() < 3) continue;
    if (t[0] == L'?') c.untracked++;
    else if (t[0] != L'!') c.tracked++;
    if (t[0] == L'R' || t[0] == L'C') i++;  // followed by the source path
  }
  return c;
}

// Worker thread: change counts of the listed worktrees, a few git processes at a time. Waits at most
// `budgetMs`; counts not ready by then are taken from the last time (they still finish and refresh the cache).
void FillCounts(List& l, DWORD budgetMs) {
  struct Shared {
    std::mutex m;
    std::condition_variable cv;
    std::vector<wstring> paths;
    std::vector<int> res;
    int left = 0;
    std::atomic<size_t> next{0};
  };
  auto sh = std::make_shared<Shared>();
  std::vector<size_t> idx;
  for (size_t i = 0; i < l.items.size(); i++)
    if (!l.items[i].bare && !l.items[i].prunable) {
      sh->paths.push_back(l.items[i].path);
      idx.push_back(i);
    }
  if (idx.empty()) return;
  sh->res.assign(idx.size(), INT_MIN);
  sh->left = (int)idx.size();
  int workers = std::min<int>((int)idx.size(), 6);
  for (int w = 0; w < workers; w++)
    StartJob([sh] {
      for (;;) {
        size_t k = sh->next++;
        if (k >= sh->paths.size()) return;
        int v = -1;  // (also without memory: not known)
        job::Try([&] {
          Counts c = CountChanges(sh->paths[k], false);
          if (!c.ok) return;
          v = c.tracked + c.untracked;
          std::lock_guard<std::mutex> g(s_cacheMu);
          s_countCache[Lower(sh->paths[k])] = v;
        });
        {
          std::lock_guard<std::mutex> g(sh->m);
          sh->res[k] = v;
          sh->left--;
        }
        sh->cv.notify_all();
      }
    }, kNoMemQuiet);
  std::vector<int> res;
  {
    std::unique_lock<std::mutex> lk(sh->m);
    sh->cv.wait_for(lk, std::chrono::milliseconds(budgetMs), [&] { return sh->left == 0; });
    res = sh->res;
  }
  std::lock_guard<std::mutex> g(s_cacheMu);
  for (size_t k = 0; k < idx.size(); k++) {
    int v = res[k];
    if (v == INT_MIN) {
      auto it = s_countCache.find(Lower(l.items[idx[k]].path));
      v = it != s_countCache.end() ? it->second : -1;
    }
    l.items[idx[k]].changes = v;
  }
}

// The worktree this window shows: the innermost one containing the root folder; -1 when none.
int CurrentIndex(const List& l, const wstring& root) {
  int best = -1;
  if (root.empty()) return best;
  for (int i = 0; i < (int)l.items.size(); i++)
    if (!l.items[i].bare && PathUnder(root, l.items[i].path) &&
        (best < 0 || l.items[i].path.size() > l.items[best].path.size()))
      best = i;
  return best;
}

// Where to run the worktree commands that change records: the main worktree (never inside a linked one).
wstring AdminCwd(const List& l) {
  if (!l.items.empty() && IsDir(l.items[0].path)) return l.items[0].path;
  return l.top;
}

void InvalidateLinked() { s_linked.clear(); }

void RefreshAfter() {
  InvalidateLinked();
  g_wb->RefreshGit();
}

wstring RepoName(const wstring& mainPath, bool bare) {
  wstring n = PathName(mainPath);
  if (bare && IEq(n, L".git")) n = PathName(PathParent(mainPath));
  if (bare && n.size() > 4 && IEq(n.substr(n.size() - 4), L".git")) n.resize(n.size() - 4);
  return n.empty() ? L"worktree" : n;
}

void NotRepo(const wstring& root) {
  if (root.empty()) return Report(L"请先打开一个文件夹。", 1);
  StartJob([root] {
    ProcResult r = Git(root, L"rev-parse --is-bare-repository");
    bool bare = r.ok() && Trim(Widen(r.out)) == L"true";
    RunOnUI([bare] {
      Report(bare ? L"此文件夹是一个裸仓库 (没有工作区)。请打开它的某个工作树来使用工作树命令。" : L"当前文件夹不是 Git 仓库。", 1);
    });
  }, kNoMemQuiet);
}

// ---------------------------------------------------------------- actions on one worktree
void OpenHere(const Entry& e) {
  if (e.bare || !IsDir(e.path)) return Report(L"文件夹不存在: " + e.path, 2);
  g_wb->OpenFolder(e.path);
  if (IEq(g_wb->root, e.path)) Report(L"已在此窗口打开工作树 " + PathName(e.path) + L" (" + BranchText(e) + L")");
}

void OpenNew(const Entry& e) {
  if (e.bare || !IsDir(e.path)) return Report(L"文件夹不存在: " + e.path, 2);
  g_wb->NewWindow(e.path);
  Report(L"已在新窗口中打开工作树 " + PathName(e.path));
}

// Runs `work` (git only) on a worker thread, then `done` on the UI thread.
void Background(const wstring& progress, std::function<ProcResult()> work, std::function<void(const ProcResult&)> done) {
  s_busy = true;
  Report(progress);
  auto r = std::make_shared<ProcResult>();
  StartJob([work, r] { *r = work(); }, [r, done] {
    s_busy = false;
    done(*r);
  }, NoMemResult([r] { *r = NoMemoryResult(); }));
}

void Lock(ListPtr l, size_t i, wstring reason, bool prompt) {
  if (Busy()) return;
  const Entry e = l->items[i];
  if (e.main) return Report(L"主工作树不能锁定。", 1);
  if (prompt && !g_wb->Prompt(L"锁定工作树", L"锁定原因 (可留空)，锁定后不会被删除或清理:", reason)) return;
  reason = Trim(reason);
  wstring cwd = AdminCwd(*l), name = PathName(e.path);
  Background(L"正在锁定工作树 " + name + L"...", [cwd, e, reason] {
    return GitC(cwd, L"worktree lock " + (reason.empty() ? L"" : L"--reason " + QuoteArg(reason) + L" ") + QuoteArg(e.path));
  }, [name](const ProcResult& r) {
    if (r.ok()) return Report(L"已锁定工作树 " + name + L"。锁定期间它不会被删除或清理。");
    Fail(L"无法锁定工作树 " + name, Has(r.err, "already locked") ? L"它已经是锁定状态。" : L"", &r);
  });
}

void Unlock(ListPtr l, size_t i) {
  if (Busy()) return;
  const Entry e = l->items[i];
  wstring cwd = AdminCwd(*l), name = PathName(e.path);
  Background(L"正在解锁工作树 " + name + L"...", [cwd, e] { return GitC(cwd, L"worktree unlock " + QuoteArg(e.path)); },
             [name](const ProcResult& r) {
               if (r.ok()) return Report(L"已解锁工作树 " + name + L"。");
               Fail(L"无法解锁工作树 " + name, Has(r.err, "not locked") ? L"它没有被锁定。" : L"", &r);
             });
}

wstring LostText(const Counts& c) {
  wstring s;
  if (c.tracked) s += Format(L"%d 个有未提交更改的文件", c.tracked);
  if (c.untracked) s += (s.empty() ? L"" : L"和 ") + Format(L"%d 个未跟踪的文件", c.untracked);
  return s;
}

struct RemoveCheck {
  bool exists = false;
  Counts c;
  bool unique = false;  // detached HEAD: its commit is on no branch, tag or remote branch
};

void ConfirmRemove(ListPtr l, Entry e, bool unlock, const RemoveCheck& ck) {
  wstring name = PathName(e.path);
  wstring t = L"删除工作树“" + name + L"”？\n\n" + e.path + L"\n\n";
  t += ck.exists ? L"将删除这个文件夹及其中的所有文件。" : L"这个文件夹已不存在，只会删除 Git 中这个工作树的记录。";
  if (!e.branch.empty()) t += L"\n分支“" + e.branch + L"”会保留在仓库中，不会被删除。";
  else if (e.detached)
    t += L"\n此工作树处于分离 HEAD (" + Short(e.head) + L")" +
         (ck.unique ? L"，它的提交不在任何分支或标签上，删除后将很难找回。如需保留，请先为它创建分支。" : L"，没有分支需要保留。");
  bool dirty = ck.exists && (!ck.c.ok || ck.c.tracked + ck.c.untracked > 0);
  if (ck.exists) {
    if (!ck.c.ok) t += L"\n\n无法读取它的状态 (git status 失败)，其中可能有未提交的更改。";
    else if (dirty) t += L"\n\n其中有 " + LostText(ck.c) + L"，删除后将丢失。";
    else t += L"\n\n没有未提交的更改。被 .gitignore 忽略的文件 (例如构建输出) 也会一并删除。";
  }
  if (unlock) t += L"\n\n删除前会先解除它的锁定。";
  if (g_wb->Ask(t, MB_OKCANCEL | (dirty ? MB_ICONWARNING : MB_ICONQUESTION)) != IDOK) return Report(L"已取消删除工作树。");
  if (dirty) {
    wstring w = L"确定要丢弃这些更改吗？\n\n" + (ck.c.ok ? LostText(ck.c) : wstring(L"工作树中可能存在的更改")) +
                L"将被永久删除：不会进入回收站，也无法用 Git 找回。\n\n" + e.path + L"\n\n选择“否”保留工作树。";
    if (g_wb->Ask(w, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
      return Report(L"已取消删除工作树，没有做任何更改。");
  }
  wstring cwd = AdminCwd(*l);
  Background(L"正在删除工作树 " + name + L"...", [cwd, e, unlock, dirty] {
    if (unlock) {
      ProcResult u = GitC(cwd, L"worktree unlock " + QuoteArg(e.path));
      if (!u.ok()) return u;
    }
    ProcResult r = GitC(cwd, wstring(L"worktree remove ") + (dirty ? L"--force " : L"") + QuoteArg(e.path));
    if (!r.ok()) {  // git drops the record even when some files could not be deleted: say which case it is
      List after = Load(cwd);
      bool listed = !after.ok;
      for (auto& x : after.items) listed = listed || IEq(x.path, e.path);
      if (!listed) r.code = kRecordGone;
    }
    return r;
  }, [e, name](const ProcResult& r) {
    RefreshAfter();
    if (r.ok())
      return Report(L"已删除工作树“" + name + L"”" + (e.branch.empty() ? L"。" : L"，分支“" + e.branch + L"”已保留。"));
    string s = r.err + r.out;
    if (r.code == kRecordGone) {
      bool empty = !IsDir(e.path) || DirEmpty(e.path);
      return Fail(L"工作树“" + name + L"”已删除，但文件夹没能完全删除",
                  wstring(L"Git 中的工作树记录已经删除") + (e.branch.empty() ? L"" : L"，分支“" + e.branch + L"”已保留") +
                      L"。\n\n" + (empty ? L"剩下一个空文件夹" : L"有些文件或文件夹") +
                      L"正被其他程序使用 (例如打开了这个文件夹的另一个 Glance 窗口、终端或编辑器)，没能删除。"
                      L"关闭这些程序后，可以手动删除：\n" + e.path,
                  &r);
    }
    wstring why;
    if (Has(s, "is locked")) why = L"工作树已锁定。请先解锁。";
    else if (Has(s, "contains modified or untracked files"))
      why = L"检查之后工作树里出现了新的更改，为安全起见没有删除。请重新操作。";
    else if (Has(s, "submodule")) why = L"此工作树包含子模块，Git 不会删除它。可以在终端中用 git worktree remove --force 删除。";
    else if (Has(s, "Permission denied") || Has(s, "Directory not empty") || Has(s, "resource busy") ||
             Has(s, "Invalid argument") || Has(s, "failed to delete") || Has(s, "unable to") || Has(s, "Unlink"))
      why = L"文件夹中的某些文件或文件夹正被其他程序使用 (例如打开了这个文件夹的另一个 Glance 窗口、终端或编辑器)，"
            L"Git 没能删除它。请关闭这些程序后重试。";
    if (IsDir(e.path)) why += (why.empty() ? L"" : L"\n\n") + wstring(L"文件夹仍在: ") + e.path;
    Fail(L"删除工作树“" + name + L"”失败", why, &r);
  });
}

void Remove(ListPtr l, size_t i) {
  if (Busy()) return;
  const Entry e = l->items[i];
  const Entry mainE = l->items[0];
  wstring name = PathName(e.path);
  if (e.main || e.bare) {
    s_last = L"refused: main worktree";
    g_wb->Ask(e.bare ? L"不能删除裸仓库本身。\n\n" + e.path + L"\n\n其他工作树都依赖它保存的仓库数据。"
                     : L"不能删除主工作树。\n\n" + e.path + L"\n\n主工作树保存着仓库本身 (.git 文件夹)，其他工作树都依赖它。",
              MB_OK | MB_ICONINFORMATION);
    return;
  }
  wstring root = g_wb->root;
  if (!root.empty() && PathUnder(root, e.path)) {
    s_last = L"refused: shown in this window";
    if (mainE.bare || !IsDir(mainE.path)) {
      g_wb->Ask(L"此窗口正在显示工作树“" + name + L"”，不能删除它。\n\n请先在此窗口中打开其他文件夹，然后再删除。",
                MB_OK | MB_ICONINFORMATION);
      return;
    }
    wstring q = L"此窗口正在显示工作树“" + name + L"”，不能删除它。\n\n" + e.path +
                L"\n\n要先在此窗口中打开主工作树，然后继续删除吗？\n" + mainE.path;
    if (g_wb->Ask(q, MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    g_wb->OpenFolder(mainE.path);
    if (PathUnder(g_wb->root, e.path)) return;  // the switch was cancelled (unsaved files)
  }
  bool unlock = false;
  if (e.locked) {
    wstring q = L"工作树“" + name + L"”已锁定" + (e.lockReason.empty() ? L"" : L" (原因: " + e.lockReason + L")") +
                L"。\n\n锁定的工作树不能删除，Git 也不会自动清理它。要解除锁定并继续删除吗？";
    if (g_wb->Ask(q, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
      s_last = L"cancelled: locked";
      return;
    }
    unlock = true;
  }
  s_busy = true;
  Report(L"正在检查工作树 " + name + L"...");
  wstring cwd = AdminCwd(*l);
  StartJob([l, e, unlock, cwd] {
    RemoveCheck ck;
    ck.exists = IsDir(e.path);
    if (ck.exists) ck.c = CountChanges(e.path, true);
    if (e.detached && !e.head.empty()) {
      ProcResult r = Git(cwd, L"rev-list -n 1 " + e.head + L" --not --branches --tags --remotes");
      ck.unique = r.ok() && !Trim(Widen(r.out)).empty();
    }
    RunOnUI([l, e, unlock, ck] {
      s_busy = false;
      ConfirmRemove(l, e, unlock, ck);
    });
  }, [] {
    s_busy = false;
    TellNoMemory(L"没有删除工作树");
  });
}

void Prune(ListPtr l) {
  if (Busy()) return;
  std::vector<const Entry*> gone;
  int lockedGone = 0;
  for (auto& e : l->items)
    if (e.prunable && !e.main) {
      if (e.locked) lockedGone++;
      else gone.push_back(&e);
    }
  if (gone.empty())
    return Report(lockedGone ? L"没有可清理的工作树记录 (失效的记录已锁定)。" : L"没有需要清理的工作树记录。");
  wstring t = Format(L"清理 %d 条失效的工作树记录？\n\n下面这些工作树的文件夹已不存在。只会删除 Git 中对应的记录 "
                     L"(.git\\worktrees 下的管理文件)，不会删除任何分支或提交：\n",
                     (int)gone.size());
  for (auto* e : gone) t += L"\n    " + e->path + L"  (" + BranchText(*e) + L")";
  if (lockedGone) t += Format(L"\n\n另有 %d 条已锁定的记录会保留。", lockedGone);
  if (g_wb->Ask(t, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return Report(L"已取消清理。");
  wstring cwd = AdminCwd(*l);
  Background(L"正在清理失效的工作树记录...", [cwd] { return GitC(cwd, L"worktree prune -v"); }, [](const ProcResult& r) {
    RefreshAfter();
    if (!r.ok()) return Fail(L"清理工作树记录失败", L"", &r);
    int n = 0;
    for (auto& line : Split(Widen(r.err + "\n" + r.out), L'\n'))
      if (IStarts(Trim(line), L"Removing ")) n++;
    Report(n ? Format(L"已清理 %d 条失效的工作树记录。", n) : L"没有需要清理的工作树记录。");
  });
}

// ---------------------------------------------------------------- the pick lists
void ShowActions(ListPtr l, size_t i) {
  const Entry& e = l->items[i];
  bool cur = CurrentIndex(*l, g_wb->root) == (int)i;
  std::vector<PickItem> items;
  auto add = [&](const wstring& label, wchar_t icon, std::function<void()> fn, const wstring& desc = L"") {
    PickItem it;
    it.label = label;
    it.icon = icon;
    it.desc = desc;
    it.accept = std::move(fn);
    items.push_back(std::move(it));
  };
  if (!cur && !e.prunable && !e.bare) {
    add(L"在此窗口打开", ic::FolderOpen, [e] { OpenHere(e); });
    add(L"在新窗口打开", ic::LinkExternal, [e] { OpenNew(e); });
  }
  if (!e.prunable) {
    add(L"在文件资源管理器中显示", ic::Folder, [e] { RevealInExplorer(e.path); });
    if (!e.bare) add(L"在新终端中打开", ic::Terminal, [e] { g_wb->NewTerminal(e.path); }, L"终端的工作目录为此工作树");
    add(L"复制路径", ic::Copy, [e] {
      SetClipboardText(g_wb->hwnd, e.path);
      Report(L"已复制路径: " + e.path);
    });
  }
  if (!e.main) {
    if (e.locked) add(L"解锁", ic::Key, [l, i] { Unlock(l, i); }, e.lockReason.empty() ? L"" : L"锁定原因: " + e.lockReason);
    else add(L"锁定...", ic::Key, [l, i] { Lock(l, i, L"", true); }, L"锁定后不会被删除或清理");
    add(e.prunable ? L"删除此工作树记录..." : L"删除此工作树...", ic::Trash, [l, i] { Remove(l, i); },
        e.prunable ? L"文件夹已不存在" : L"分支会保留");
    items.back().separatorAbove = true;
  }
  wstring ph = PathName(e.path) + L"  " + BranchText(e) + (cur ? L"  (此窗口)" : L"") + L" — 选择操作";
  g_wb->quick->OpenList(ph, std::move(items), 0);
}

void ShowItems(ListPtr l) {
  wstring root = g_wb->root;
  int cur = CurrentIndex(*l, root);
  std::vector<PickItem> items;
  PickItem nw;
  nw.label = L"新建工作树...";
  nw.icon = ic::Add;
  nw.desc = L"把一个分支签出到单独的文件夹，用于并行的任务";
  nw.accept = [] { AddInteractive(); };
  items.push_back(std::move(nw));
  int sel = -1;
  for (size_t i = 0; i < l->items.size(); i++) {
    const Entry& e = l->items[i];
    PickItem it;
    it.label = PathName(e.path) + L"  " + BranchText(e);
    it.desc = e.path;
    std::vector<wstring> m;
    if ((int)i == cur) m.push_back(L"当前窗口");
    if (e.main) m.push_back(e.bare ? L"主仓库" : L"主工作树");
    if (e.locked) m.push_back(e.lockReason.empty() ? L"已锁定" : L"已锁定: " + e.lockReason);
    if (e.prunable) m.push_back(L"可清理 (文件夹已不存在)");
    if (e.changes > 0) m.push_back(Format(L"%d 项更改", e.changes));
    for (auto& s : m) it.detail += (it.detail.empty() ? L"" : L" · ") + s;
    it.icon = e.prunable ? ic::Warning : e.main ? ic::Repo : (int)i == cur ? ic::FolderOpen : ic::Folder;
    it.separatorAbove = i == 0;
    it.accept = [l, i] { ShowActions(l, i); };
    if (sel < 0 && (int)i != cur && !e.prunable && !e.bare) sel = (int)items.size();
    items.push_back(std::move(it));
  }
  int stale = 0;
  for (auto& e : l->items) stale += e.prunable && !e.locked && !e.main;
  if (stale) {
    PickItem pr;
    pr.label = L"清理失效的工作树记录 (prune)...";
    pr.icon = ic::ClearAll;
    pr.desc = Format(L"%d 个工作树的文件夹已不存在", stale);
    pr.separatorAbove = true;
    pr.accept = [l] { Prune(l); };
    items.push_back(std::move(pr));
  }
  wstring ph = Format(L"工作树 (%d 个) — 选择一个工作树", (int)l->items.size());
  if (cur > 0) ph += L"；此窗口是链接工作树 " + PathName(l->items[cur].path);
  g_wb->quick->OpenList(ph, std::move(items), sel < 0 ? 1 : sel);
}

// ---------------------------------------------------------------- creating
struct AddCtx {
  wstring top, root, mainPath, repoName, headDesc;
  bool mainBare = false;
  std::vector<Entry> wts;
  struct Ref {
    wstring name, date;
    bool remote = false;
  };
  std::vector<Ref> refs;
  std::vector<wstring> remotes;
  std::unordered_set<wstring> locals;
};
using CtxPtr = std::shared_ptr<const AddCtx>;

struct AddReq {
  CtxPtr ctx;
  int kind = -1;   // -1: find out (test hook), 0: new branch from HEAD, 1: local branch, 2: remote branch
  wstring branch;  // the new / local branch; for kind 2 the remote branch ("origin/x")
  wstring local;   // kind 2: the local tracking branch to create
  wstring path;
  bool interactive = false;
};

// Worker thread: what the creation steps need. Empty error = fine.
std::shared_ptr<AddCtx> LoadCtx(const wstring& top, const wstring& root, wstring& error) {
  auto c = std::make_shared<AddCtx>();
  c->top = top;
  c->root = root;
  List l = Load(top);
  if (!l.ok) {
    error = l.error;
    return c;
  }
  c->wts = l.items;
  c->mainPath = l.items[0].path;
  c->mainBare = l.items[0].bare;
  c->repoName = RepoName(c->mainPath, c->mainBare);
  ProcResult h = Git(top, L"rev-parse --abbrev-ref HEAD"), s = Git(top, L"rev-parse --short HEAD");
  wstring hn = Trim(Widen(h.out)), hs = Trim(Widen(s.out));
  if (!s.ok()) c->headDesc = L"还没有提交";
  else if (hn == L"HEAD" || !h.ok()) c->headDesc = L"分离 HEAD @" + hs;
  else c->headDesc = hn + L" @" + hs;
  ProcResult refs = Git(top, L"for-each-ref --sort=-committerdate --format=%(refname)%09%(committerdate:relative) refs/heads refs/remotes");
  for (auto& line : Split(Widen(refs.out), L'\n')) {
    auto f = Split(line, L'\t');
    if (f.empty() || f[0].empty()) continue;
    bool remote = IStarts(f[0], L"refs/remotes/");
    if (!remote && !IStarts(f[0], L"refs/heads/")) continue;
    wstring name = f[0].substr(remote ? 13 : 11);
    if (remote && name.size() > 5 && name.substr(name.size() - 5) == L"/HEAD") continue;
    if (remote && name.find(L'/') == wstring::npos) continue;  // refs/remotes/<remote> itself (a symref)
    c->refs.push_back({name, f.size() > 1 ? Trim(f[1]) : L"", remote});
    if (!remote) c->locals.insert(name);
  }
  for (auto& r : Split(Widen(Git(top, L"remote").out), L'\n'))
    if (!Trim(r).empty()) c->remotes.push_back(Trim(r));
  return c;
}

// "origin/feat/x" -> "feat/x", using the configured remote names (which may hold '/').
wstring LocalNameFor(const AddCtx& c, const wstring& remoteRef) {
  wstring best;
  for (auto& r : c.remotes)
    if (remoteRef.size() > r.size() + 1 && remoteRef.compare(0, r.size(), r) == 0 && remoteRef[r.size()] == L'/' &&
        r.size() > best.size())
      best = r;
  if (!best.empty()) return remoteRef.substr(best.size() + 1);
  size_t sl = remoteRef.find(L'/');
  return sl == wstring::npos ? remoteRef : remoteRef.substr(sl + 1);
}

// The worktree that has `branch` checked out ("" when none).
wstring CheckedOutIn(const AddCtx& c, const wstring& branch) {
  for (auto& e : c.wts)
    if (!e.branch.empty() && e.branch == branch) return e.path;
  return L"";
}

bool Usable(const wstring& p) { return !IsFile(p) && (!IsDir(p) || DirEmpty(p)); }

// Next to the main worktree: "<repo>-<branch>" ('/' and other characters Windows refuses become '-').
wstring DefaultPath(const AddCtx& c, const wstring& branch) {
  wstring base = PathParent(c.mainPath);
  if (base.empty()) base = c.mainPath;
  wstring san = branch;
  for (auto& ch : san)
    if (wcschr(L"/\\:*?\"<>|", ch)) ch = L'-';
  wstring stem = PathJoin(base, c.repoName + L"-" + san), p = stem;
  for (int k = 2; k < 100 && !Usable(p); k++) p = stem + Format(L"-%d", k);
  return p;
}

struct AddOutcome {
  int code = 0;  // 0 created, 1 invalid branch name, 2 branch exists, 3 unusable folder, 4 no such branch, 5 git failed
  wstring problem;
  ProcResult r;
  AddReq req;
};

// Worker thread: checks what was asked for, then `git worktree add`.
AddOutcome RunAdd(AddReq q) {
  AddOutcome o;
  const AddCtx& c = *q.ctx;
  const wstring& top = c.top;
  auto refExists = [&](const wstring& ref) { return Git(top, L"rev-parse --verify --quiet " + QuoteArg(ref)).ok(); };
  auto done = [&](int code, const wstring& problem) {
    o.code = code;
    o.problem = problem;
    o.req = q;
    return o;
  };
  if (q.kind == -1) {
    if (!q.branch.empty() && q.branch[0] != L'-' && refExists(L"refs/heads/" + q.branch)) q.kind = 1;
    else if (!q.branch.empty() && q.branch[0] != L'-' && refExists(L"refs/remotes/" + q.branch)) q.kind = 2;
    else return done(4, L"没有名为“" + q.branch + L"”的本地或远程分支。");
  }
  if (q.kind == 2) {
    if (q.local.empty()) q.local = LocalNameFor(c, q.branch);
    if (refExists(L"refs/heads/" + q.local)) {  // there is a local branch of that name already: that one is used
      q.kind = 1;
      q.branch = q.local;
      q.local.clear();
    }
  }
  if (q.kind == 0) {
    if (q.branch.empty() || q.branch[0] == L'-' || !Git(top, L"check-ref-format --branch " + QuoteArg(q.branch)).ok())
      return done(1, L"“" + q.branch + L"”不是有效的分支名称。");
    if (refExists(L"refs/heads/" + q.branch)) return done(2, L"分支“" + q.branch + L"”已存在。");
  }
  wstring p = Trim(q.path);
  if (p.size() >= 2 && p.front() == L'"' && p.back() == L'"') p = Trim(p.substr(1, p.size() - 2));
  if (p.empty()) return done(3, L"请输入文件夹。");
  std::replace(p.begin(), p.end(), L'/', L'\\');
  bool absolute = (p.size() > 2 && p[1] == L':' && p[2] == L'\\') || IStarts(p, L"\\\\");
  if (!absolute) {
    wstring base = PathParent(c.mainPath);
    p = PathJoin(base.empty() ? c.mainPath : base, p);
  }
  p = FullPath(p);
  if (p.find_first_of(L"<>\"|?*", 2) != wstring::npos || p.find(L':', 2) != wstring::npos)
    return done(3, L"路径中有 Windows 不允许的字符。");
  q.path = p;
  if (IsFile(p)) return done(3, L"已有同名的文件。");
  if (IsDir(p) && !DirEmpty(p)) return done(3, L"文件夹已存在且不为空。");
  for (auto& e : c.wts)
    if (IEq(e.path, p)) return done(3, L"这个文件夹已登记为工作树。");
  wstring args = q.kind == 0   ? L"worktree add -b " + QuoteArg(q.branch) + L" " + QuoteArg(p)
                 : q.kind == 1 ? L"worktree add " + QuoteArg(p) + L" " + QuoteArg(q.branch)
                               : L"worktree add --track -b " + QuoteArg(q.local) + L" " + QuoteArg(p) + L" " + QuoteArg(q.branch);
  o.r = GitC(top, args);
  return done(o.r.ok() ? 0 : 5, L"");
}

void PromptNewBranch(AddReq q, const wstring& problem);
void PromptFolder(AddReq q, const wstring& problem);

void DoneAdd(const AddOutcome& o) {
  const AddReq& q = o.req;
  if (o.code == 1 || o.code == 2) {
    if (q.interactive) return PromptNewBranch(q, o.problem);
    return Fail(L"无法创建工作树", o.problem, nullptr);
  }
  if (o.code == 3) {
    if (q.interactive) return PromptFolder(q, o.problem);
    return Fail(L"无法创建工作树", o.problem + L"\n\n目标文件夹: " + q.path, nullptr);
  }
  if (o.code == 4) return Fail(L"无法创建工作树", o.problem, nullptr);
  wstring br = q.kind == 2 ? q.local : q.branch;
  if (o.code == 5) {
    string s = o.r.err + o.r.out;
    wstring why;
    if (Has(s, "already checked out") || Has(s, "already used by worktree")) {
      wstring where = CheckedOutIn(*q.ctx, br);
      why = L"分支“" + br + L"”已在另一个工作树中签出" + (where.empty() ? L"" : L": " + where) +
            L"。\n同一个分支同一时间只能在一个工作树中签出。可以为这个任务新建一个分支，或者直接打开那个工作树。";
    } else if (Has(s, "a branch named") && Has(s, "already exists")) why = L"分支“" + br + L"”已存在。";
    else if (Has(s, "already exists")) why = L"目标文件夹已存在且不为空。";
    else if (q.kind == 0 && (Has(s, "invalid reference: HEAD") || Has(s, "not a valid object name") || Has(s, "invalid reference")))
      why = L"当前仓库还没有任何提交，无法基于 HEAD 新建分支。";
    else if (Has(s, "invalid reference")) why = L"找不到分支“" + q.branch + L"”。";
    else if (Has(s, "not a valid branch name")) why = L"“" + br + L"”不是有效的分支名称。";
    else if (Has(s, "Filename too long")) why = L"路径太长。请选择一个更短的文件夹路径，或者开启 git 的 core.longpaths。";
    return Fail(L"创建工作树失败", why + (why.empty() ? L"" : L"\n\n") + L"目标文件夹: " + q.path, &o.r);
  }
  RefreshAfter();
  wstring how = q.kind == 0 ? L" (新分支，基于 " + q.ctx->headDesc + L")" : q.kind == 2 ? L" (新建，跟踪 " + q.branch + L")" : L"";
  Report(L"已创建工作树 " + q.path + L"，分支“" + br + L"”。");
  wstring text = L"已创建工作树：\n\n" + q.path + L"\n分支：" + br + how + L"\n\n要在新窗口中打开它吗？";
  if (g_wb->Ask(text, MB_YESNO | MB_ICONQUESTION) == IDYES) {
    g_wb->NewWindow(q.path);
    s_last += L" (已在新窗口中打开)";
  }
}

void AddLost() {
  s_busy = false;
  RefreshAfter();
  Fail(L"无法创建工作树", L"内存不足。git 可能已经执行，请查看工作树列表。", nullptr);
}

void StartAdd(AddReq q) {
  if (Busy()) return;
  s_busy = true;
  Report(L"正在创建工作树...");
  StartJob([q] {
    AddOutcome o = RunAdd(q);
    RunOnUI([o] {
      s_busy = false;
      DoneAdd(o);
    });
  }, AddLost);
}

void PromptFolder(AddReq q, const wstring& problem) {
  wstring br = q.kind == 2 ? q.local : q.branch;
  wstring path = q.path.empty() ? DefaultPath(*q.ctx, br) : q.path;
  wstring label = problem.empty() ? L"工作树文件夹 (签出分支 " + br + L"):" : problem + L"请换一个文件夹:";
  if (!g_wb->Prompt(L"新建工作树", label, path)) return;
  q.path = path;
  StartAdd(q);
}

void PromptNewBranch(AddReq q, const wstring& problem) {
  wstring name = q.branch;
  wstring label = problem.empty() ? L"新分支名称 (基于当前 HEAD: " + q.ctx->headDesc + L"):" : problem + L"请换一个名称:";
  if (!g_wb->Prompt(L"新建工作树", label, name)) return;
  name = Trim(name);
  if (name.empty()) return;
  if (Busy()) return;
  q.kind = 0;
  q.branch = name;
  s_busy = true;
  StartJob([q] {
    wstring bad;
    const wstring& top = q.ctx->top;
    if (q.branch[0] == L'-' || !Git(top, L"check-ref-format --branch " + QuoteArg(q.branch)).ok())
      bad = L"“" + q.branch + L"”不是有效的分支名称。";
    else if (Git(top, L"rev-parse --verify --quiet " + QuoteArg(L"refs/heads/" + q.branch)).ok())
      bad = L"分支“" + q.branch + L"”已存在。";
    RunOnUI([q, bad] {
      s_busy = false;
      if (!bad.empty()) return PromptNewBranch(q, bad);
      PromptFolder(q, L"");
    });
  }, [] {
    s_busy = false;
    TellNoMemory(L"没有创建工作树");
  });
}

void ShowAddPick(CtxPtr c, int sel) {
  std::vector<PickItem> items;
  PickItem nb;
  nb.label = L"新建分支...";
  nb.icon = ic::Add;
  nb.desc = L"基于当前 HEAD: " + c->headDesc;
  nb.accept = [c] {
    AddReq q;
    q.ctx = c;
    q.kind = 0;
    q.interactive = true;
    PromptNewBranch(q, L"");
  };
  items.push_back(std::move(nb));
  // local branches, then remote ones; those checked out in a worktree already (they cannot be picked) last
  struct Row {
    const AddCtx::Ref* ref;
    wstring local, where;
    bool hasLocal;
    int bucket;
  };
  std::vector<Row> rows;
  for (auto& r : c->refs) {
    wstring local = r.remote ? LocalNameFor(*c, r.name) : r.name;
    bool hasLocal = c->locals.count(local) > 0;
    wstring where = (!r.remote || hasLocal) ? CheckedOutIn(*c, local) : L"";
    rows.push_back({&r, local, where, hasLocal, (where.empty() ? 0 : 2) + (r.remote ? 1 : 0)});
  }
  std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.bucket < b.bucket; });
  for (size_t k = 0; k < rows.size(); k++) {
    const AddCtx::Ref& r = *rows[k].ref;
    const wstring local = rows[k].local, where = rows[k].where;
    bool hasLocal = rows[k].hasLocal;
    PickItem it;
    it.label = r.name;
    it.icon = r.remote ? ic::CloudDown : ic::Branch;
    it.separatorAbove = k == 0 || rows[k - 1].bucket != rows[k].bucket;
    int index = (int)items.size();
    if (!where.empty()) {
      bool stale = false;
      for (auto& e : c->wts) stale = stale || (IEq(e.path, where) && e.prunable);
      it.desc = stale ? L"签出在已失效的工作树 " + PathName(where) + L" (文件夹已不存在，请先清理) — 不可选"
                      : L"已在 " + PathName(where) + L" 签出 — 不可选";
      it.accept = [c, local, where, index, stale] {
        Report(stale ? L"分支“" + local + L"”仍登记在已失效的工作树 " + PathName(where) + L" 中。请先清理失效的工作树记录。"
                     : L"分支“" + local + L"”已在工作树 " + PathName(where) + L" 中签出，不能再签出到另一个工作树。",
               1);
        ShowAddPick(c, index);
      };
    } else {
      it.desc = r.remote ? (hasLocal ? L"使用已有的本地分支 " + local : L"新建跟踪分支 " + local) : L"";
      it.detail = r.date;
      bool remote = r.remote && !hasLocal;
      wstring name = r.name;
      it.accept = [c, remote, name, local] {
        AddReq q;
        q.ctx = c;
        q.kind = remote ? 2 : 1;
        q.branch = remote ? name : local;
        q.local = remote ? local : L"";
        q.interactive = true;
        PromptFolder(q, L"");
      };
    }
    items.push_back(std::move(it));
  }
  g_wb->quick->OpenList(L"新建工作树: 选择要签出的分支，或新建一个分支", std::move(items), sel);
}

// Loads the list on a worker thread and runs `fn` on the UI thread when the window still shows the same
// folder and repository. Errors are reported.
void WithList(bool counts, std::function<void(ListPtr)> fn) {
  auto st = git::Current();
  wstring root = g_wb->root;
  if (!st->repo) return NotRepo(root);
  wstring top = st->top;
  StartJob([top, root, counts, fn] {
    auto l = std::make_shared<List>(Load(top));
    if (l->ok && counts) FillCounts(*l, 2500);
    RunOnUI([l, root, fn] {
      if (!IEq(g_wb->root, root) || !IEq(git::Current()->top, l->top)) return;
      if (!l->ok) return Fail(L"无法读取工作树", l->error, nullptr);
      fn(l);
    });
  }, [] { TellNoMemory(L"无法读取工作树"); });
}

}  // namespace

void ShowList() {
  if (git::Current()->repo) Report(L"正在读取工作树...");
  WithList(true, [](ListPtr l) {
    if (s_last == L"正在读取工作树...") Report(L"");
    ShowItems(l);
  });
}

void AddInteractive() {
  auto st = git::Current();
  wstring root = g_wb->root;
  if (!st->repo) return NotRepo(root);
  wstring top = st->top;
  StartJob([top, root] {
    wstring err;
    CtxPtr c = LoadCtx(top, root, err);
    RunOnUI([c, err] {
      if (!IEq(g_wb->root, c->root) || !IEq(git::Current()->top, c->top)) return;
      if (!err.empty()) return Fail(L"无法读取工作树", err, nullptr);
      ShowAddPick(c, 0);
    });
  }, [] { TellNoMemory(L"无法读取工作树"); });
}

Linked LinkedOf(const wstring& top) {
  if (top.empty()) return {};
  wstring key = Lower(top);
  if (auto it = s_linked.find(key); it != s_linked.end()) return it->second;
  Linked k;
  wstring dotgit = PathJoin(top, L".git");
  HANDLE h = CreateFileW(dotgit.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h != INVALID_HANDLE_VALUE) {  // a file (not the .git folder of a main worktree): "gitdir: <path>"
    char buf[2048];
    DWORD n = 0;
    ReadFile(h, buf, sizeof buf - 1, &n, nullptr);
    CloseHandle(h);
    wstring s = Trim(Widen(string(buf, n)));
    if (IStarts(s, L"gitdir:")) {
      wstring gd = Trim(s.substr(7));
      std::replace(gd.begin(), gd.end(), L'/', L'\\');
      if (!(gd.size() > 1 && gd[1] == L':') && !IStarts(gd, L"\\\\")) gd = PathJoin(top, gd);
      gd = FullPath(gd);
      if (IEq(PathName(PathParent(gd)), L"worktrees")) {  // submodules live under .git\modules instead
        k.linked = true;
        k.name = PathName(gd);
        wstring common = PathParent(PathParent(gd));
        if (IEq(PathName(common), L".git")) k.mainPath = PathParent(common);
      }
    }
  }
  s_linked[key] = k;
  return k;
}

wstring Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  if (op == L"status") return s_busy ? L"busy" : s_last;
  auto st = git::Current();
  if (!st->repo) {
    NotRepo(g_wb->root);
    return L"error: not a repository";
  }
  auto split = [&](wstring& a, wstring& b) {
    size_t bar = rest.find(L'|');
    if (bar == wstring::npos) return false;
    a = Trim(rest.substr(0, bar));
    b = Trim(rest.substr(bar + 1));
    return !a.empty() && !b.empty();
  };
  if (op == L"list") {  // synchronous (test hook only)
    List l = Load(st->top);
    if (!l.ok) return L"error: " + l.error;
    FillCounts(l, 10000);
    int cur = CurrentIndex(l, g_wb->root);
    wstring out;
    for (int i = 0; i < (int)l.items.size(); i++) {
      auto& e = l.items[i];
      wstring flags;
      auto f = [&](const wchar_t* s) { flags += (flags.empty() ? L"" : L",") + wstring(s); };
      if (e.main) f(L"main");
      if (i == cur) f(L"current");
      if (e.bare) f(L"bare");
      if (e.detached) f(L"detached");
      if (e.locked) f((L"locked(" + e.lockReason + L")").c_str());
      if (e.prunable) f(L"prunable");
      out += e.path + L" | " + (e.bare ? L"(bare)" : e.branch.empty() ? L"(detached " + Short(e.head) + L")" : e.branch) +
             L" | " + flags + L" | " + (e.changes < 0 ? L"-" : std::to_wstring(e.changes)) + L"\n";
    }
    return out;
  }
  if (s_busy) return L"busy";
  if (op == L"add" || op == L"addnew") {
    AddReq q;
    if (!split(q.branch, q.path)) return L"error: worktree " + op + L" <branch>|<path>";
    q.kind = op == L"addnew" ? 0 : -1;
    wstring top = st->top, root = g_wb->root;
    s_busy = true;
    s_last = L"busy";
    StartJob([q, top, root]() mutable {
      wstring err;
      q.ctx = LoadCtx(top, root, err);
      AddOutcome o;
      if (err.empty()) o = RunAdd(q);
      RunOnUI([o, err] {
        s_busy = false;
        if (!err.empty()) return Fail(L"无法读取工作树", err, nullptr);
        DoneAdd(o);
      });
    }, AddLost);
    return L"started";
  }
  if (op == L"prune") {
    WithList(false, [](ListPtr l) { Prune(l); });
    return L"started";
  }
  if (op == L"open" || op == L"opennew" || op == L"remove" || op == L"lock" || op == L"unlock") {
    wstring path = rest, reason;
    if (op == L"lock") {
      size_t bar = rest.find(L'|');
      if (bar != wstring::npos) {
        path = Trim(rest.substr(0, bar));
        reason = Trim(rest.substr(bar + 1));
      }
    }
    if (path.empty()) return L"error: worktree " + op + L" <path>";
    path = FullPath(path);
    WithList(false, [op, path, reason](ListPtr l) {
      for (size_t i = 0; i < l->items.size(); i++) {
        if (!IEq(l->items[i].path, path)) continue;
        if (op == L"open") OpenHere(l->items[i]);
        else if (op == L"opennew") OpenNew(l->items[i]);
        else if (op == L"remove") Remove(l, i);
        else if (op == L"lock") Lock(l, i, reason, false);
        else Unlock(l, i);
        return;
      }
      Report(L"没有找到工作树: " + path, 2);
    });
    return L"started";
  }
  return L"error: worktree list|add|addnew|remove|prune|open|opennew|lock|unlock|status";
}

}  // namespace worktree
