#include "scm.h"

#include "proc.h"
#include "quickpick.h"
#include "chrome.h"
#include "commitsearch.h"
#include "conflict.h"
#include "workbench.h"
#include "files.h"
#include "imagecmp.h"
#include "imageview.h"
#include "localhistory.h"
#include "netio.h"
#include "settings.h"
#include "worktree.h"
#include <uxtheme.h>
#include <dwmapi.h>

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

wstring RenamedFrom(const State& s, const wstring& path, bool staged) {
  for (auto& c : s.changes)
    if (wchar_t l = staged ? c.x : c.y; (l == L'R' || l == L'C') && !c.orig.empty() && IEq(c.path, path)) return c.orig;
  return {};
}

wstring RenameTitle(const wstring& from, const wstring& path) {
  wstring a = PathName(from), b = PathName(path);
  if (from.empty() || IEq(from, path)) return b;
  if (a == b) {  // moved: from the first folder that differs
    size_t n = 0;
    for (size_t i = 0; i < std::min(from.size(), path.size()) && towlower(from[i]) == towlower(path[i]); i++)
      if (from[i] == L'\\' || from[i] == L'/') n = i + 1;
    a = from.substr(n), b = path.substr(n);
    for (auto* s : {&a, &b}) std::replace(s->begin(), s->end(), L'\\', L'/');
  }
  return a + L" → " + b;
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

// A header line of `status --porcelain=v2 --branch`: "# branch.oid <hash>|(initial)", "# branch.head <name>|(detached)",
// "# branch.upstream <name>", "# branch.ab +<ahead> -<behind>" (absent when the upstream is gone).
static void ParseHeader(const string& line, State& s) {
  auto value = [&](const char* key) -> const char* {
    size_t n = strlen(key);
    return line.compare(0, n, key) == 0 ? line.c_str() + n : nullptr;
  };
  if (const char* v = value("# branch.oid ")) {
    if (strcmp(v, "(initial)") == 0) s.unborn = true;
    else s.headOid = Widen(v);
  } else if (const char* v = value("# branch.head ")) {
    if (strcmp(v, "(detached)") == 0) s.detached = true, s.branch = L"HEAD";
    else s.branch = Widen(v);
  } else if (const char* v = value("# branch.upstream ")) {
    s.upstream = Widen(v);
  } else if (const char* v = value("# branch.ab ")) {
    int a = 0, b = 0;
    if (sscanf_s(v, "+%d -%d", &a, &b) == 2) s.ahead = a, s.behind = b;
  }
}

static bool NullOid(const wstring& h) { return h.empty() || h.find_first_not_of(L'0') == wstring::npos; }

wstring BranchLabel(const State& s) {
  if (s.detached) return s.headOid.size() >= 7 ? L"分离的 HEAD (" + s.headOid.substr(0, 7) + L")" : wstring(L"分离的 HEAD");
  return s.branch;
}

StatePtr RepoAt(const wstring& top) {
  for (auto& r : s_repos)
    if (IEq(r->top, top)) return r;
  return s_none;
}

wstring SubmoduleText(const Change& c, bool staged) {
  std::vector<wstring> parts;
  auto pointer = [&](int ahead, int behind) {
    if (ahead > 0 && behind == 0) parts.push_back(Format(L"%d 个新提交", ahead));
    else if (behind > 0 && ahead == 0) parts.push_back(Format(L"指向了较旧的提交 (退回 %d 个)", behind));
    else if (ahead > 0 && behind > 0) parts.push_back(Format(L"指向了另一分支上的提交 (+%d −%d)", ahead, behind));
    else parts.push_back(L"指向了另一个提交");
  };
  if (staged) {
    if (c.x == L'A') parts.push_back(L"新增的子模块");
    else if (c.x == L'D') parts.push_back(L"删除的子模块");
    else if (c.subHead != c.subIndex) pointer(c.subStAhead, c.subStBehind);
    else parts.push_back(L"已暂存");
  } else {
    if (c.y == L'D') parts.push_back(L"子模块文件夹已删除");
    else if (c.SubPointer()) pointer(c.subAhead, c.subBehind);
    if (c.subModified) parts.push_back(L"含有未提交的更改");
    if (c.subUntracked) parts.push_back(L"含有未跟踪的文件");
    if (parts.empty()) parts.push_back(L"已更改");
  }
  wstring s;
  for (auto& p : parts) s += (s.empty() ? L"" : L" · ") + p;
  return s;
}

const wchar_t* OpName(Op op) {
  switch (op) {
    case Op::Merge: return L"合并";
    case Op::CherryPick: return L"拣选";
    case Op::Revert: return L"还原";
    case Op::Rebase: return L"变基";
    default: return L"";
  }
}

const wchar_t* OpId(Op op) {
  switch (op) {
    case Op::Merge: return L"merge";
    case Op::CherryPick: return L"cherry-pick";
    case Op::Revert: return L"revert";
    case Op::Rebase: return L"rebase";
    default: return L"none";
  }
}

// The repository's git directory: `.git` itself, or where a `.git` file ("gitdir: ...", worktrees and
// submodules) points. Read from disk rather than asking git: this runs on every refresh of every repository.
static wstring GitDirOf(const wstring& top) {
  wstring g = top + L"\\.git";
  DWORD a = GetFileAttributesW(g.c_str());
  if (a == INVALID_FILE_ATTRIBUTES) return L"";
  if (a & FILE_ATTRIBUTE_DIRECTORY) return g;
  string raw;
  if (!ReadAll(g, raw, 4096)) return L"";
  wstring s = Trim(Widen(raw));
  if (!IStarts(s, L"gitdir:")) return L"";
  wstring d = Trim(s.substr(7));
  std::replace(d.begin(), d.end(), L'/', L'\\');
  if (d.size() < 2 || (d[1] != L':' && !(d[0] == L'\\' && d[1] == L'\\'))) d = PathJoin(top, d);  // relative
  return NormPath(d);
}

static bool Exists(const wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

// What git stopped in the middle of, from the marker files it leaves in the git directory.
static void ReadOp(State& s) {
  wstring gd = GitDirOf(s.top);
  if (gd.empty()) return;
  auto head = [&](const wchar_t* name) {
    string raw;
    return ReadAll(gd + L"\\" + name, raw, 4096) ? Trim(Widen(raw)) : wstring();
  };
  if (IsDir(gd + L"\\rebase-merge") || (IsDir(gd + L"\\rebase-apply") && !Exists(gd + L"\\rebase-apply\\applying"))) {
    s.op = Op::Rebase;  // (rebase-apply with "applying" is `git am`, not handled here)
    s.opHead = head(L"REBASE_HEAD");
    // A split (ScmView, "拆分此提交") leaves "<commit>\n<size of done>\n<message>" next to git's files; it
    // holds while the rebase is still at that stop (`done` grows as soon as it moves on; the directory and
    // the marker go away when it ends).
    string mk;
    if (ReadAll(gd + L"\\rebase-merge\\glance-split", mk, 1 << 20)) {
      size_t a = mk.find('\n'), b = a == string::npos ? string::npos : mk.find('\n', a + 1);
      if (b != string::npos && (a == 40 || a == 64)) {  // a SHA-1 or SHA-256 commit name
        if (FileSize(gd + L"\\rebase-merge\\done") == _strtoui64(mk.c_str() + a + 1, nullptr, 10)) {
          s.opSplit = s.opHead = Widen(mk.substr(0, a));
          wstring m;
          for (auto& line : Split(Widen(mk.substr(b + 1)), L'\n')) {
            wstring l = line;
            if (!l.empty() && l.back() == L'\r') l.pop_back();
            m += l + L"\r\n";
          }
          s.opMsg = Trim(m);
        }
      }
    }
    return;
  }
  if (Exists(gd + L"\\MERGE_HEAD")) s.op = Op::Merge, s.opHead = head(L"MERGE_HEAD");
  else if (Exists(gd + L"\\CHERRY_PICK_HEAD")) s.op = Op::CherryPick, s.opHead = head(L"CHERRY_PICK_HEAD");
  else if (Exists(gd + L"\\REVERT_HEAD")) s.op = Op::Revert, s.opHead = head(L"REVERT_HEAD");
  else return;
  s.opHead = s.opHead.substr(0, s.opHead.find(L'\n'));
  string msg;
  if (ReadAll(gd + L"\\MERGE_MSG", msg, 256 * 1024)) {
    wstring m;
    for (auto& line : Split(Widen(msg), L'\n')) {
      wstring l = line;
      if (!l.empty() && l.back() == L'\r') l.pop_back();
      if (!l.empty() && l[0] == L'#') continue;  // git's comments (the conflict list): stripped on commit too
      m += l + L"\r\n";
    }
    s.opMsg = Trim(m);
  }
}

// Runs fn(0..n-1) on a few threads (git processes of independent repositories run side by side).
static void ParallelFor(size_t n, const std::function<void(size_t)>& fn) {
  if (n == 0) return;
  std::atomic<size_t> next{0};
  auto work = [&] {
    for (size_t k; (k = next++) < n;) fn(k);
  };
  size_t workers = std::min<size_t>(n, std::clamp<size_t>(std::thread::hardware_concurrency(), 2, 8));
  job::Crew crew;
  job::OnThrow stop([&] { next = n; });
  for (size_t i = 1; i < workers; i++) crew.Add(work);
  work();
  crew.Join();
}

// Next NUL-terminated field of `o` from `p`.
static string NextField(const string& o, size_t& p) {
  size_t e = o.find('\0', p);
  if (e == string::npos) e = o.size();
  string r = o.substr(p, e - p);
  p = e + 1;
  return r;
}

// The submodules declared in `top`'s .gitmodules (sorted by path).
static void ReadSubmodules(State& s) {
  ProcResult cfg = Git(s.top, L"config -z --file .gitmodules --get-regexp ^submodule\\.");
  if (!cfg.ok()) return;
  std::map<wstring, Submodule> byName;
  size_t p = 0;
  while (p < cfg.out.size()) {
    string rec = NextField(cfg.out, p);  // "submodule.<name>.<key>\n<value>"
    size_t nl = rec.find('\n');
    string key = rec.substr(0, nl), val = nl == string::npos ? string() : rec.substr(nl + 1);
    size_t dot = key.rfind('.');
    if (dot == string::npos || dot <= 10) continue;
    wstring name = Widen(key.substr(10, dot - 10)), var = Lower(Widen(key.substr(dot + 1)));
    Submodule& m = byName[name];
    m.name = name;
    if (var == L"path") {
      wstring rel = Widen(val);
      std::replace(rel.begin(), rel.end(), L'/', L'\\');
      while (!rel.empty() && rel.back() == L'\\') rel.pop_back();
      if (!rel.empty()) m.path = NormPath(PathJoin(s.top, rel));
    } else if (var == L"url") m.url = Widen(val);
    else if (var == L"ignore") m.ignore = Lower(Trim(Widen(val)));
  }
  bool uninit = false;
  for (auto& [name, m] : byName) {
    if (m.path.empty() || !PathUnder(m.path, s.top) || IEq(m.path, s.top)) continue;
    m.initialized = HasDotGit(m.path);
    uninit = uninit || !m.initialized;
    s.submodules.push_back(std::move(m));
  }
  std::sort(s.submodules.begin(), s.submodules.end(),
            [](const Submodule& a, const Submodule& b) { return Lower(a.path) < Lower(b.path); });
  if (!uninit) return;
  // what the index records for the submodules that are not checked out (the others: from their own HEAD); an
  // entry of .gitmodules without a gitlink in the index (a stale declaration) is no submodule
  wstring args = L"ls-files -s -z --";
  for (auto& m : s.submodules)
    if (!m.initialized) {
      wstring rel = PathRel(m.path, s.top);
      std::replace(rel.begin(), rel.end(), L'\\', L'/');
      args += L" " + QuoteArg(rel);
    }
  ProcResult ls = Git(s.top, args);
  std::unordered_map<wstring, wstring> rec;  // lower-case absolute path -> hash
  for (size_t q = 0; q < ls.out.size();) {
    string e = NextField(ls.out, q);  // "160000 <hash> 0\t<path>"
    size_t tab = e.find('\t');
    if (tab == string::npos || e.compare(0, 7, "160000 ") != 0) continue;
    wstring rel = Widen(e.substr(tab + 1));
    std::replace(rel.begin(), rel.end(), L'/', L'\\');
    size_t sp = e.find(' ', 7);
    rec[Lower(PathJoin(s.top, rel))] = Widen(e.substr(7, sp == string::npos ? string::npos : sp - 7));
  }
  std::erase_if(s.submodules, [&](Submodule& m) {
    if (m.initialized) return false;
    auto it = rec.find(Lower(m.path));
    if (it == rec.end()) return ls.ok();
    m.recorded = it->second;
    return false;
  });
}

// Status of one repository. `tops` lists every known repository so that nested ones (which the outer
// repository reports as a single untracked directory) are left to their own entry.
static std::shared_ptr<State> ComputeRepo(const wstring& top, const std::vector<wstring>& tops) {
  auto s = std::make_shared<State>();
  s->top = top;
  // Porcelain v2 says what changed about a submodule entry. With a .gitmodules, git is told not to look into
  // the submodules' working trees: each of them is a repository of the list with a status of its own (computed
  // side by side with this one), and Compute marks this entry from it, instead of git running one status after
  // the other in every submodule.
  bool modules = IsFile(top + L"\\.gitmodules");
  ProcResult st = Git(s->top, wstring(L"status --porcelain=v2 -z --branch -uall") + (modules ? L" --ignore-submodules=dirty" : L""));
  if (!st.ok()) return s;
  s->repo = true;
  ReadOp(*s);
  if (modules) ReadSubmodules(*s);
  auto nested = [&](const wstring& p) {
    for (auto& t : tops)
      if (t.size() > top.size() && PathUnder(t, top) && PathUnder(p, t)) return true;
    return false;
  };
  auto ignoredAll = [&](const wstring& p) {
    for (auto& m : s->submodules)
      if (IEq(m.path, p)) return m.ignore == L"all";
    return false;
  };
  const string& o = st.out;
  size_t p = 0;
  while (p < o.size()) {
    string entry = NextField(o, p);
    if (entry.empty()) continue;
    if (entry[0] == '#') {
      ParseHeader(entry, *s);
      continue;
    }
    Change c;
    string path;
    char kind = entry[0];
    if ((kind == '?' || kind == '!') && entry.size() > 2) {
      c.x = c.y = (wchar_t)kind;
      path = entry.substr(2);
    } else if (kind == '1' || kind == '2' || kind == 'u') {
      // 1 XY sub mH mI mW hH hI path | 2 XY sub mH mI mW hH hI Xscore path\0orig | u XY sub m1 m2 m3 mW h1 h2 h3 path
      size_t nf = kind == '1' ? 8 : kind == '2' ? 9 : 10;
      std::vector<string> f;
      size_t q = 0;
      while (f.size() < nf) {
        size_t sp = entry.find(' ', q);
        if (sp == string::npos) break;
        f.push_back(entry.substr(q, sp - q));
        q = sp + 1;
      }
      if (f.size() < nf || f[1].size() < 2 || f[2].size() < 4) continue;
      path = entry.substr(q);
      c.x = f[1][0] == '.' ? L' ' : (wchar_t)f[1][0];
      c.y = f[1][1] == '.' ? L' ' : (wchar_t)f[1][1];
      if (f[2][0] == 'S') {
        c.sub = true;
        c.subCommit = f[2][1] == 'C', c.subModified = f[2][2] == 'M', c.subUntracked = f[2][3] == 'U';
        if (kind != 'u') {
          c.subHead = Widen(f[6]), c.subIndex = Widen(f[7]);
          if (NullOid(c.subHead)) c.subHead.clear();
          if (NullOid(c.subIndex)) c.subIndex.clear();
        }
      }
      if (kind == '2') {
        wstring orig = Widen(NextField(o, p));
        std::replace(orig.begin(), orig.end(), L'/', L'\\');
        c.orig = PathJoin(s->top, orig);
      }
    } else continue;
    wstring rel = Widen(path);
    std::replace(rel.begin(), rel.end(), L'/', L'\\');
    if (!rel.empty() && rel.back() == L'\\') rel.pop_back();
    c.path = PathJoin(s->top, rel);
    if (!c.sub && nested(c.path)) continue;
    if (c.sub && ignoredAll(c.path)) continue;  // submodule.<name>.ignore = all (the command line overrode it)
    s->changes.push_back(std::move(c));
  }
  return s;
}

// Decorations: files plus every ancestor directory up to the repository root.
static void BuildDeco(State& s) {
  std::sort(s.changes.begin(), s.changes.end(), [](const Change& a, const Change& b) { return Lower(a.path) < Lower(b.path); });
  s.deco.clear();
  wstring topL = Lower(s.top);
  for (auto& c : s.changes) {
    wchar_t l = LetterOf(c);
    if (l == L'I') continue;
    wstring k = Lower(c.path);
    s.deco[k] = l;
    wchar_t dl = l == L'D' ? L'M' : l;
    for (wstring d = PathParent(k); d.size() > topL.size() && PathUnder(d, topL); d = PathParent(d)) {
      auto it = s.deco.find(d);
      if (it == s.deco.end()) s.deco[d] = dl;
      else if (Priority(dl) > Priority(it->second)) it->second = dl;
      else if (it->second == dl) break;
    }
  }
}

// Ties the submodules to their own entries of the list: marks them (superTop), records which commit each has
// checked out, marks the parent's entry of a submodule with changes inside it (git was told not to look), and
// counts the commits between the recorded and the checked-out commit.
static void LinkSubmodules(std::vector<std::shared_ptr<State>>& all) {
  std::unordered_map<wstring, State*> at;
  for (auto& s : all) at[Lower(s->top)] = s.get();
  auto child = [&](const wstring& path) -> State* {
    auto it = at.find(Lower(path));
    return it == at.end() ? nullptr : it->second;
  };
  // the deepest first: a submodule's own submodules count as changes inside it
  std::vector<State*> order;
  for (auto& s : all) order.push_back(s.get());
  std::sort(order.begin(), order.end(), [](State* a, State* b) { return a->top.size() > b->top.size(); });
  for (State* s : order) {
    for (auto& m : s->submodules) {
      State* c = m.initialized ? child(m.path) : nullptr;
      if (!c) continue;
      c->superTop = s->top;
      m.head = c->headOid;
      if (m.ignore == L"all" || m.ignore == L"dirty") continue;
      bool mod = false, untracked = false;
      for (auto& ch : c->changes) {
        if (ch.x == L'!') continue;
        if (ch.x == L'?') untracked = true;
        else mod = true;
      }
      if (m.ignore == L"untracked") untracked = false;
      if (!mod && !untracked) continue;
      Change* e = nullptr;
      for (auto& ch : s->changes)
        if (ch.sub && IEq(ch.path, m.path)) e = &ch;
      if (!e) {
        Change n;
        n.path = m.path;
        n.sub = true;
        n.subHead = n.subIndex = c->headOid;  // (unchanged pointer: git did not list it)
        s->changes.push_back(std::move(n));
        e = &s->changes.back();
      }
      e->subModified = e->subModified || mod;
      e->subUntracked = e->subUntracked || untracked;
      if (e->y == L' ') e->y = L'M';
    }
  }
  struct Count {
    State* repo;  // the submodule
    Change* change;
    bool staged;
  };
  std::vector<Count> counts;
  for (State* s : order) {
    for (auto& ch : s->changes) {
      if (!ch.sub) continue;
      State* c = child(ch.path);
      if (!c) continue;
      ch.subWork = c->headOid;
      if (ch.SubPointer() && !ch.subIndex.empty() && !ch.subWork.empty() && ch.subIndex != ch.subWork) counts.push_back({c, &ch, false});
      if (!ch.subHead.empty() && !ch.subIndex.empty() && ch.subHead != ch.subIndex) counts.push_back({c, &ch, true});
    }
    for (auto& m : s->submodules) {
      if (!m.recorded.empty()) continue;
      m.recorded = m.head;  // unchanged unless an entry says otherwise
      for (auto& ch : s->changes)
        if (ch.sub && IEq(ch.path, m.path)) m.recorded = ch.subIndex;
    }
  }
  ParallelFor(counts.size(), [&](size_t i) {
    Count& k = counts[i];
    const wstring& from = k.staged ? k.change->subHead : k.change->subIndex;
    const wstring& to = k.staged ? k.change->subIndex : k.change->subWork;
    ProcResult r = Git(k.repo->top, L"rev-list --left-right --count " + from + L"..." + to);
    int behind = -1, ahead = -1;
    if (!r.ok() || sscanf_s(r.out.c_str(), "%d %d", &behind, &ahead) != 2) return;  // a commit that is not here
    (k.staged ? k.change->subStAhead : k.change->subAhead) = ahead;
    (k.staged ? k.change->subStBehind : k.change->subBehind) = behind;
  });
}

// Order of the list: by path, a repository's submodules (and nested repositories) right after it.
static bool TopLess(const wstring& a, const wstring& b) {
  wstring x = Lower(a), y = Lower(b);
  std::replace(x.begin(), x.end(), L'\\', L'\x01');
  std::replace(y.begin(), y.end(), L'\\', L'\x01');
  return x < y;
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
  std::sort(tops.begin(), tops.end(), TopLess);
  // every repository side by side; then the submodules they declare that the scan did not find (deeper ones,
  // or in skipped folders), level by level
  std::vector<std::shared_ptr<State>> all;
  std::vector<wstring> pending = tops;
  for (int level = 0; !pending.empty() && level < 8 && all.size() < 256; level++) {
    std::vector<std::shared_ptr<State>> got(pending.size());
    ParallelFor(pending.size(), [&](size_t i) { got[i] = ComputeRepo(pending[i], tops); });
    pending.clear();
    for (auto& s : got) {
      if (!s->repo) continue;
      for (auto& m : s->submodules) {
        if (!m.initialized) continue;
        bool known = false;
        for (auto& k : tops) known = known || IEq(k, m.path);
        if (!known) tops.push_back(m.path), pending.push_back(m.path);
      }
      all.push_back(std::move(s));
    }
  }
  LinkSubmodules(all);
  // in path order, each repository followed by its submodules (and theirs)
  std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return TopLess(a->top, b->top); });
  std::unordered_map<wstring, std::vector<std::shared_ptr<State>>> kids;
  std::vector<std::shared_ptr<State>> roots;
  for (auto& s : all) {
    BuildDeco(*s);
    if (s->superTop.empty()) roots.push_back(s);
    else kids[Lower(s->superTop)].push_back(s);
  }
  std::function<void(const std::shared_ptr<State>&)> emit = [&](const std::shared_ptr<State>& s) {
    out.push_back(s);
    for (auto& k : kids[Lower(s->top)]) emit(k);
  };
  for (auto& s : roots) emit(s);
  return out;
}

bool s_lost = false;  // (UI thread) the last one got no memory: asked again every few seconds, without a word
void RefreshLost() {
  if (!s_lost) return;
  std::unique_lock lk(s_mu);
  const wstring r = s_pendingRoot;
  lk.unlock();
  Refresh(r);
}

std::atomic<int> s_lastMs{0};
int LastRefreshMs() { return s_lastMs; }

void Refresh(const wstring& root) {
  {
    std::lock_guard lk(s_mu);
    s_pendingRoot = root;
  }
  if (s_running.exchange(true)) {
    s_again = true;
    return;
  }
  StartJob([] {
    for (;;) {
      s_again = false;
      wstring r;
      {
        std::lock_guard lk(s_mu);
        r = s_pendingRoot;
      }
      uint64_t t0 = NowMs();
      auto st = Compute(r);
      s_lastMs = (int)(NowMs() - t0);
      RunOnUI([st, r] {
        s_lost = false;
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
  }, [] {  // what is shown stays as it was; asked again meanwhile: once more
    s_running = false;
    if (s_again.exchange(false)) {
      wstring r;
      {
        std::lock_guard lk(s_mu);
        r = s_pendingRoot;
      }
      Refresh(r);
    } else if (!std::exchange(s_lost, true) && s_current->repo && g_wb->status->message.find(kNoMemText) == wstring::npos) {
      TellNoMemory(L"没有刷新 Git 状态");  // (what it was asked for after has said so itself already)
    }
  });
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
static const wchar_t* kGroupNames[6] = {L"合并冲突", L"暂存的更改", L"更改", L"提交历史", L"", L"未初始化的子模块"};
// submodules: the row icon, the actions "open its repository" and "initialize"
constexpr wchar_t kIconSubmodule = 0xEAEC, kIconSubRepo = ic::Repo, kIconInit = ic::CloudDown;

// Decoration letter of a file changed by a commit (T, a type change, is shown as modified).
static wchar_t FileLetter(wchar_t l) { return l == L'T' ? L'M' : l; }

// Decoration letter of a change as shown in `group`.
static wchar_t ChangeLetter(int group, const git::Change& ch) {
  wchar_t l = group == 0 ? L'C' : group == 1 ? ch.x : (ch.x == L'?' ? L'U' : ch.y);
  return l == L'T' ? L'M' : l;
}

// Directory tree of one group's changes, or of a commit's files (tree view mode).
struct ScmView::TreeNode {
  wstring name;
  std::map<wstring, std::unique_ptr<TreeNode>> dirs;  // key: lower-case name (sorted)
  std::vector<std::pair<wstring, int>> files;         // (lower-case name, index of the change / the commit's file)
  wchar_t best = 0;                                   // highest-priority decoration below
  int count = 0;

  // `rel`: path relative to the repository root, backslash separated
  void Add(const wstring& rel, wchar_t letter, int idx) {
    wchar_t dl = letter == L'D' ? L'M' : letter;
    auto parts = Split(rel, L'\\');
    if (parts.empty()) return;
    TreeNode* n = this;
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
};

ScmView::ScmView() = default;
ScmView::~ScmView() = default;

bool ScmView::CreateView(HWND parent) {
  if (!Create(parent)) return false;
  tree_ = settings::GetBool(L"scm", L"tree", true);
  topH_ = (float)settings::GetInt(L"scm", L"changesHeight", -1);
  allBranches_ = settings::GetBool(L"scm", L"graphAllBranches", false);
  msg_ = std::make_unique<TextInput>();
  msg_->Create(hwnd, true, L"消息 (Ctrl+Enter 提交)");
  msg_->onKey = [this](UINT vk, unsigned mods) {
    if (vk == VK_RETURN && (mods & MOD_CTRL_)) {
      if (mods & MOD_SHIFT_) OpenCommitMenu(true);  // the commit button's drop-down
      else Commit();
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
    case kGroup: return r.group <= 2 ? GroupChanges(s, r.group) : std::vector<const git::Change*>();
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
    case kCompare: return L"c|" + top;
    case kCompareFolder: return L"cf|" + top + L"|" + Lower(r.folder);
    case kCommitFolder: return L"hf|" + log_[r.change].hash + L"|" + Lower(r.folder);  // each commit has its own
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

void ScmView::EmitTree(int repo, int group, const TreeNode& n, const wstring& prefix, int depth, int commit) {
  const bool hist = commit >= 0;
  for (auto& [k, d0] : n.dirs) {
    const TreeNode* d = d0.get();
    Row r;
    r.kind = hist ? kCommitFolder : kFolder, r.repo = repo, r.group = group, r.depth = depth, r.change = commit;
    r.label = d->name;
    r.folder = prefix + d->name;
    while (d->files.empty() && d->dirs.size() == 1) {  // compact single-child chains, as VS Code does
      d = d->dirs.begin()->second.get();
      r.label += L"/" + d->name;
      r.folder += L"\\" + d->name;
    }
    r.letter = d->best, r.count = d->count;
    rows_.push_back(r);
    if (!IsCollapsed(r)) EmitTree(repo, group, *d, r.folder + L"\\", depth + 1, commit);
  }
  auto files = n.files;
  std::sort(files.begin(), files.end());
  const git::State& s = *repos_[repo];
  for (auto& [name, idx] : files) {
    Row r;
    r.repo = repo, r.group = group, r.depth = depth;
    if (hist) r.kind = kCommitFile, r.change = commit, r.file = idx, r.letter = FileLetter(log_[commit].files[idx].letter);
    else r.kind = kChange, r.change = idx, r.letter = ChangeLetter(group, s.changes[idx]);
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
    float minTop = rh * 2, minHist = rh * 4 + SearchH();  // history: header + 3 commits
    float want = topH_ > 0 ? topH_ : std::round(avail * 0.4f);
    float maxTop = std::max(minTop, avail - kSashGap - minHist);
    p.topH = std::clamp(want, std::min(minTop, maxTop), maxTop);
  }
  p.sashY = p.listTop + p.topH;
  p.headY = p.sashY + kSashGap;
  p.histTop = p.headY + rh + SearchH();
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
  PlaceSearch();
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
  // a selected row of the branch comparison stays selected (its index moves with the rows above it)
  Kind selKind = kGroup;
  wstring selKey;
  if (sel_ >= 0 && sel_ < (int)rows_.size() && rows_[sel_].kind >= kCompare) {
    const Row& sr = rows_[sel_];
    selKind = sr.kind;
    selKey = sr.kind == kCompareFile && sr.change < (int)cmp_.files.size() ? cmp_.files[sr.change].path : sr.folder;
  }
  struct Restore {
    ScmView* v;
    Kind kind;
    const wstring& key;
    ~Restore() {
      if (key.empty() && kind == kGroup) return;
      job::Critical c;
      for (int i = 0; i < (int)v->rows_.size(); i++) {
        const Row& r = v->rows_[i];
        if (r.kind != kind) continue;
        wstring k = r.kind == kCompareFile && r.change < (int)v->cmp_.files.size() ? v->cmp_.files[r.change].path : r.folder;
        if (IEq(k, key)) {
          v->sel_ = i;
          return;
        }
      }
    }
  } restore{this, selKind, selKey};
  rows_.clear();
  repos_.clear();
  histStart_ = 0;
  if (!state_ || !state_->repo) return;
  bool multi = Multi();
  if (multi) repos_ = git::Repos();
  else repos_.push_back(state_);
  // submodules sit below their repository (git::Repos() lists a repository's submodules right after it),
  // indented one level per parent; collapsing a repository hides its submodules too
  std::unordered_map<wstring, std::pair<int, bool>> shown;  // lower-case top -> (depth, collapsed or hidden)
  for (int ri = 0; ri < (int)repos_.size(); ri++) {
    const git::State& s = *repos_[ri];
    int base = 0;
    if (multi) {
      Row h;
      h.kind = kRepo, h.repo = ri;
      bool hidden = false;
      if (auto it = s.superTop.empty() ? shown.end() : shown.find(Lower(s.superTop)); it != shown.end())
        h.depth = it->second.first + 1, hidden = it->second.second;
      for (auto& c : s.changes) h.count += c.x != L'!';
      shown[Lower(s.top)] = {h.depth, hidden || IsCollapsed(h)};
      if (hidden) continue;
      rows_.push_back(h);
      if (IsCollapsed(h)) continue;
      base = h.depth + 1;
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
      for (auto* c : ch) root.Add(PathRel(c->path, s.top), ChangeLetter(g, *c), (int)(c - s.changes.data()));
      EmitTree(ri, g, root, L"", base + 1);
    }
    // submodules that are not checked out: each with its "初始化" action
    int uninit = 0;
    for (auto& m : s.submodules) uninit += !m.initialized;
    if (uninit) {
      Row h;
      h.kind = kGroup, h.repo = ri, h.group = 5, h.depth = base, h.count = uninit;
      rows_.push_back(h);
      if (IsCollapsed(h)) continue;
      for (int i = 0; i < (int)s.submodules.size(); i++) {
        if (s.submodules[i].initialized) continue;
        Row r;
        r.kind = kSubInit, r.repo = ri, r.group = 5, r.depth = base + 1, r.change = i;
        rows_.push_back(r);
      }
    }
  }
  int cur = 0;
  for (int ri = 0; ri < (int)repos_.size(); ri++)
    if (IEq(repos_[ri]->top, state_->top)) cur = ri;
  // the branch comparison of the selected repository, last in the changes pane
  EmitCompareRows(cur);
  // history of the selected repository: commits, each expandable to the files it changed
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
    if (tree_) {
      TreeNode root;
      for (int f = 0; f < (int)log_[i].files.size(); f++) root.Add(log_[i].files[f].path, FileLetter(log_[i].files[f].letter), f);
      EmitTree(cur, 3, root, L"", 2, i);
      continue;
    }
    for (int f = 0; f < (int)log_[i].files.size(); f++) {
      Row fr;
      fr.kind = kCommitFile, fr.repo = cur, fr.group = 3, fr.depth = 2, fr.change = i, fr.file = f;
      fr.letter = FileLetter(log_[i].files[f].letter);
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
namespace {
// Lane colours of the history graph: distinct hues that read on the light and on the dark side bar.
constexpr int kLaneColors = 8;
const uint32_t kLaneDark[kLaneColors] = {0x4AA3F0, 0xE8A33D, 0x3FB97A, 0xC586F0, 0xF07272, 0x2EC4C4, 0xD7BA4C, 0xF07EB8};
const uint32_t kLaneLight[kLaneColors] = {0x1F6FD0, 0xB8650A, 0x1A8048, 0x8B45C8, 0xC8323A, 0x10808A, 0x8A6D00, 0xB8327A};
D2D1_COLOR_F LaneColor(int i) { return Hex((g_theme.dark ? kLaneDark : kLaneLight)[i % kLaneColors]); }
constexpr float kLaneW = 11;   // width of one graph column (DIPs)
constexpr float kGraphX = 25;  // left edge of the graph in history rows (right of the chevron)
constexpr UINT_PTR kTipTimer = 0x5C31;

D2D1_COLOR_F Over(D2D1_COLOR_F a, D2D1_COLOR_F b) {
  return {a.r + (b.r - a.r) * b.a, a.g + (b.g - a.g) * b.a, a.b + (b.b - a.b) * b.a, 1.f};
}

// An open path stroked once (graph connectors).
struct PathPen {
  ComPtr<ID2D1PathGeometry> geo;
  ComPtr<ID2D1GeometrySink> sink;
  explicit PathPen(D2D1_POINT_2F start) {
    if (FAILED(static_cast<ID2D1Factory*>(gfx::D2D())->CreatePathGeometry(geo.GetAddressOf())) ||
        FAILED(geo->Open(sink.GetAddressOf())))
      return;
    sink->BeginFigure(start, D2D1_FIGURE_BEGIN_HOLLOW);
  }
  void Line(float x, float y) {
    if (sink) sink->AddLine({x, y});
  }
  void Bezier(float x1, float y1, float x2, float y2, float x3, float y3) {
    if (sink) sink->AddBezier(D2D1::BezierSegment({x1, y1}, {x2, y2}, {x3, y3}));
  }
  void Stroke(Canvas& c, D2D1_COLOR_F col, float w) {
    if (!sink) return;
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    if (SUCCEEDED(sink->Close())) c.rt->DrawGeometry(geo.Get(), c.B(col), w);
    sink.Reset();
  }
};

// Decorations from `%D` with --decorate=full: "HEAD -> refs/heads/main, refs/remotes/origin/main, tag: refs/tags/v1".
template <class Ref>
void ParseRefs(const wstring& d, std::vector<Ref>& out, bool& head) {
  for (auto& part : Split(d, L',')) {
    wstring s = Trim(part);
    if (s.empty()) continue;
    Ref r;
    if (s == L"HEAD") {
      head = true;
      r.kind = decltype(r.kind)(0), r.name = L"HEAD";
    } else if (IStarts(s, L"HEAD -> ")) {
      head = true;
      r.kind = decltype(r.kind)(1), r.name = s.substr(8);
      if (IStarts(r.name, L"refs/heads/")) r.name = r.name.substr(11);
    } else if (IStarts(s, L"tag: ")) {
      r.kind = decltype(r.kind)(4), r.name = s.substr(5);
      if (IStarts(r.name, L"refs/tags/")) r.name = r.name.substr(10);
    } else if (IStarts(s, L"refs/heads/")) {
      r.kind = decltype(r.kind)(2), r.name = s.substr(11);
    } else if (IStarts(s, L"refs/remotes/")) {
      r.name = s.substr(13);
      if (r.name.size() > 5 && r.name.compare(r.name.size() - 5, 5, L"/HEAD") == 0) continue;  // origin/HEAD: noise
      r.kind = decltype(r.kind)(3);
    } else if (IStarts(s, L"refs/stash") || s == L"grafted" || s == L"replaced") {
      continue;  // the stash, the boundary of a shallow clone, replace refs: not badges
    } else {
      r.kind = decltype(r.kind)(2), r.name = IStarts(s, L"refs/") ? s.substr(5) : s;
    }
    out.push_back(std::move(r));
  }
  std::stable_sort(out.begin(), out.end(), [](const Ref& a, const Ref& b) { return a.kind < b.kind; });
}
}  // namespace

void ScmView::LoadLog() {
  if (!state_ || !state_->repo || HistoryCollapsed()) return;
  if (logBusy_) {
    logAgain_ = true;
    return;
  }
  logBusy_ = true;
  // local branch names, for the commit menu (whether a remote branch can be checked out as a new local one),
  // and what the remote items need: the remotes, each branch's upstream, the remotes' default branches
  wstring top = state_->top;
  GitAsync(top, L"for-each-ref --format=%(refname)%09%(upstream)%09%(upstream:remotename)%09%(symref) refs/heads refs/remotes",
           [this, top](ProcResult r) {
    if (!r.ok() || !state_ || !IEq(state_->top, top)) return;
    auto info = std::make_shared<RemoteInfo>();
    info->top = top;
    std::unordered_set<wstring> locals;
    for (auto& line : Split(Widen(r.out), L'\n')) {
      auto f = Split(line, L'\t');
      if (f.empty() || Trim(f[0]).empty()) continue;
      while (f.size() < 4) f.push_back(L"");
      if (IStarts(f[0], L"refs/heads/")) {
        wstring name = f[0].substr(11);
        locals.insert(name);
        // an upstream on a remote (not a local branch: remotename ".")
        if (IStarts(f[1], L"refs/remotes/") && !f[2].empty() && f[2] != L".") {
          info->upstream[name] = f[1].substr(13);
          info->upRemote[name] = f[2];
        }
      } else if (IStarts(f[0], L"refs/remotes/")) {
        wstring name = f[0].substr(13);
        if (!f[3].empty()) {  // refs/remotes/origin/HEAD -> refs/remotes/origin/main
          if (IStarts(f[3], L"refs/remotes/")) info->defaults.insert(f[3].substr(13));
        } else info->tracking.insert(name);
      }
    }
    localBranches_ = std::move(locals);
    GitAsync(top, L"remote", [this, info](ProcResult rr) {
      if (!rr.ok() || !state_ || !IEq(state_->top, info->top)) return;
      for (auto& l : Split(Widen(rr.out), L'\n'))
        if (!Trim(l).empty()) info->remotes.push_back(Trim(l));
      rinfo_ = std::move(*info);
      Invalidate();
    });
  });
  // the commits of HEAD that no remote-tracking branch contains (the tidy items of the commit menu)
  int cap = logLimit_ + 100;
  GitAsync(top, L"rev-list -n " + std::to_wstring(cap + 1) + L" HEAD --not --remotes", [this, top, cap](ProcResult r) {
    if (!state_ || !IEq(state_->top, top)) return;
    Unpushed u;
    u.top = top;
    if (r.ok()) {
      for (auto& l : Split(Widen(r.out), L'\n'))
        if (wstring h = Trim(l); !h.empty()) u.set.insert(h);
      u.valid = true;
      u.capped = (int)u.set.size() > cap;
    }
    unpushed_ = std::move(u);
    Invalidate();
  });
  if (srch_) return void(logBusy_ = false);  // (its place is taken by the commits found; read again when that is closed)
  auto q = std::make_shared<LogReq>();
  q->top = state_->top;
  q->limit = logLimit_;
  q->gen = logGen_;
  bool up = !state_->upstream.empty();
  // what to show, preferred first: a gone upstream or a branch without commits makes git refuse a revision
  if (allBranches_) q->revs = {L"--branches --remotes --tags HEAD", L"--branches --remotes --tags"};
  else if (up) q->revs = {L"HEAD @{upstream}", L"HEAD"};
  else q->revs = {L"HEAD"};
  // commits only on the local branch (outgoing) or only on the upstream (incoming)
  if (up && (state_->ahead || state_->behind) && state_->ahead + state_->behind <= 20000) {
    GitAsync(q->top, L"rev-list --left-right HEAD...@{upstream}", [this, q](ProcResult r) {
      if (r.ok()) q->flow = std::move(r.out);
      RunLog(q);
    });
  } else RunLog(q);
}

void ScmView::RunLog(std::shared_ptr<LogReq> q) {
  // one more than shown, to know whether "load more" is needed; --topo-order keeps each line of history
  // together, which is what makes the graph readable
  wstring args = L"log -n " + std::to_wstring(q->limit + 1) +
                 L" --topo-order --decorate=full --date=format:\"%Y-%m-%d %H:%M\""
                 L" --pretty=format:%H%x09%P%x09%h%x09%ad%x09%an%x09%D%x09%s " +
                 q->revs[q->at];
  GitAsync(q->top, args, [this, q](ProcResult r) {
    bool current = q->gen == logGen_ && state_ && IEq(state_->top, q->top);
    if (current && !r.ok() && q->at + 1 < q->revs.size()) {
      q->at++;
      return RunLog(q);
    }
    logBusy_ = false;
    if (current) ApplyLog(*q, r);
    if (logAgain_) {
      logAgain_ = false;
      LoadLog();
    }
  });
}

bool ScmView::ParseLogLine(const wstring& line, LogCommit& c) {
  auto f = Split(line, L'\t');
  if (f.size() < 7 || f[0].empty()) return false;
  c.hash = f[0], c.abbrev = f[2], c.date = f[3], c.author = f[4], c.subject = f[6];
  for (auto& p : Split(Trim(f[1]), L' '))
    if (!p.empty()) c.parents.push_back(p);
  for (size_t i = 7; i < f.size(); i++) c.subject += L" " + f[i];  // tabs inside the subject
  ParseRefs(f[5], c.refList, c.head);
  for (auto& rf : c.refList) c.refs += (c.refs.empty() ? L"" : L", ") + (rf.kind == kRefCurrent ? L"HEAD -> " + rf.name : rf.kind == kRefTag ? L"tag: " + rf.name : rf.name);
  return true;
}

void ScmView::ApplyLog(const LogReq& q, const ProcResult& r) {
  ULONGLONG t0 = GetTickCount64();
  bool wasLoaded = logLoaded_;
  logLoaded_ = true;
  string raw = r.ok() ? q.flow + "\x01" + std::to_string(q.limit) + "\x01" + r.out : string("\x02");
  if (raw == logRaw_ && (!log_.empty() || !r.ok())) {
    if (!wasLoaded) Invalidate();
    return;  // nothing moved
  }
  logRaw_ = std::move(raw);
  std::unordered_set<wstring> outgoing, incoming;
  for (auto& line : Split(Widen(q.flow), L'\n')) {
    wstring h = Trim(line);
    if (h.size() > 1 && h[0] == L'<') outgoing.insert(h.substr(1));
    else if (h.size() > 1 && h[0] == L'>') incoming.insert(h.substr(1));
  }
  std::unordered_map<wstring, LogCommit*> old;
  std::vector<LogCommit> prev = std::move(log_);
  for (auto& o : prev) old[o.hash] = &o;
  log_.clear();
  if (r.ok()) {
    for (auto& line : Split(Widen(r.out), L'\n')) {
      LogCommit c;
      if (!ParseLogLine(line, c)) continue;
      c.flow = outgoing.count(c.hash) ? 1 : incoming.count(c.hash) ? -1 : 0;
      if (auto it = old.find(c.hash); it != old.end()) {  // keep what was expanded across refreshes
        LogCommit& o = *it->second;
        c.expanded = o.expanded, c.loaded = o.loaded, c.loading = o.loading;
        c.files = std::move(o.files);
      }
      log_.push_back(std::move(c));
    }
  }
  logMore_ = (int)log_.size() > q.limit;
  if (logMore_) log_.resize(q.limit);
  ComputeGraph();
  BuildRows();
  if (sel_ >= (int)rows_.size()) sel_ = (int)rows_.size() - 1;
  logApplyMs_ = (int)(GetTickCount64() - t0);
  Invalidate();
}

// Lanes of the history graph, in the manner of VS Code's source control graph: walking the commits newest
// first, every lane waits for one commit (the parent of the commit above it). A commit takes the first lane
// waiting for it (or a new one at the right: a branch tip); other lanes waiting for it end in its dot. Its
// first parent continues in its lane; further parents (merges) join a lane already waiting for them or open
// new ones at the right. Lanes that end let the ones right of them move left, so the graph is as wide as the
// number of lines of history running in parallel. O(commits x lanes).
void ScmView::ComputeGraph() {
  struct Lane {
    int id;
    uint8_t color;
  };
  std::unordered_map<wstring, int> ids;
  ids.reserve(log_.size() * 2);
  auto idOf = [&](const wstring& h) { return ids.try_emplace(h, (int)ids.size()).first->second; };
  std::vector<Lane> in, out;
  int nextColor = 0;
  auto seg = [](LogCommit& c, size_t from, size_t to, uint8_t color, bool bottom) {
    GraphSeg s;
    s.from = (uint16_t)std::min<size_t>(from, 0xFFFF), s.to = (uint16_t)std::min<size_t>(to, 0xFFFF);
    s.color = color, s.bottom = bottom;
    c.segs.push_back(s);
  };
  for (auto& c : log_) {
    c.segs.clear();
    int me = idOf(c.hash);
    int dot = -1;
    for (int k = 0; k < (int)in.size() && dot < 0; k++)
      if (in[k].id == me) dot = k;
    uint8_t col = dot >= 0 ? in[dot].color : (uint8_t)(nextColor++ % kLaneColors);
    if (dot < 0) dot = (int)in.size();
    c.lane = dot, c.color = col;
    out.clear();
    for (int k = 0; k < (int)in.size(); k++) {
      if (in[k].id == me) {
        seg(c, k, dot, in[k].color, false);  // the commit's own lane, or another one ending in its dot
        if (k == dot && !c.parents.empty()) {
          seg(c, dot, out.size(), col, true);
          out.push_back({idOf(c.parents[0]), col});
        }
        continue;
      }
      seg(c, k, k, in[k].color, false);  // passing by
      seg(c, k, out.size(), in[k].color, true);
      out.push_back(in[k]);
    }
    if (dot == (int)in.size() && !c.parents.empty()) {  // a branch tip
      seg(c, dot, out.size(), col, true);
      out.push_back({idOf(c.parents[0]), col});
    }
    for (size_t p = 1; p < c.parents.size(); p++) {
      int pid = idOf(c.parents[p]);
      int j = -1;
      for (int k = 0; k < (int)out.size() && j < 0; k++)
        if (out[k].id == pid) j = k;
      if (j < 0) {
        j = (int)out.size();
        out.push_back({pid, (uint8_t)(nextColor++ % kLaneColors)});
      }
      seg(c, dot, j, out[j].color, true);
    }
    c.width = std::max({(int)in.size(), (int)out.size(), dot + 1});
    c.outLanes = (int)out.size();
    std::swap(in, out);
  }
}

void ScmView::SetAllBranches(bool all) {
  if (all == allBranches_) return;
  allBranches_ = all;
  settings::SetBool(L"scm", L"graphAllBranches", all);
  logGen_++;  // a load in flight shows the other selection
  logRaw_.clear();
  histScroll_ = 0;
  if (srch_ && srch_->status != Search::Idle && srch_->code.empty()) RunSearch();
  LoadLog();
  Invalidate();
}

int ScmView::GraphCap() const {
  // the subject keeps most of the pane: past this many columns the outer lanes share the last one
  return std::clamp((int)((W() - 120) * 0.45f / kLaneW), 3, 24);
}

float ScmView::GraphX(int lane, float gx, int cap) const { return gx + (std::min(lane, cap - 1) + 0.5f) * kLaneW; }

void ScmView::PaintGraph(Canvas& c, const Row& r, float y, float gx, int cap, D2D1_COLOR_F rowBg) {
  if (log_.empty()) return;
  const float rh = RowH(), ym = y + rh / 2, yb = y + rh, ry = rh / 2;
  const float K = 0.5523f, lw = 1.5f;
  const LogCommit& lc = r.kind == kMore ? log_.back() : log_[r.change];
  if (r.kind != kCommit) {  // file and folder rows of an expanded commit, "load more": the lanes running below the commit
    std::vector<bool> done(std::min(lc.outLanes, cap), false);
    for (auto& s : lc.segs) {
      if (!s.bottom || std::min<int>(s.to, cap - 1) >= (int)done.size() || done[std::min<int>(s.to, cap - 1)]) continue;
      done[std::min<int>(s.to, cap - 1)] = true;
      float x = GraphX(s.to, gx, cap);
      D2D1_COLOR_F col = LaneColor(s.color);
      if (lc.outLanes > cap && s.to >= cap - 1) col = Alpha(col, 0.35f);  // lanes sharing the last column
      if (r.kind == kMore) c.Line(x, y, x, ym, Alpha(col, 0.5f), lw);  // fading out: history continues below
      else c.Line(x, y, x, yb, col, lw);
    }
    return;
  }
  for (auto& s : lc.segs) {
    float x1 = GraphX(s.from, gx, cap), x2 = GraphX(s.to, gx, cap);
    D2D1_COLOR_F col = LaneColor(s.color);
    // past the cap, lanes share the last column: those not touching the dot are drawn faintly
    bool dotSeg = s.bottom ? s.from == lc.lane : s.to == lc.lane;
    if (lc.width > cap && !dotSeg && std::min(s.from, s.to) >= cap - 1) col = Alpha(col, 0.35f);
    float dx = x2 - x1, sg = dx > 0 ? 1.f : -1.f, rx = std::min(std::fabs(dx), kLaneW);
    if (!s.bottom) {
      if (std::fabs(dx) < 0.5f) {
        c.Line(x1, y, x1, ym, col, lw);
        continue;
      }
      // a lane ending in the dot: down, then a quarter turn into the row's middle
      PathPen p({x1, y});
      p.Bezier(x1, y + ry * K, x1 + sg * rx * (1 - K), ym, x1 + sg * rx, ym);
      if (std::fabs(dx) > rx) p.Line(x2, ym);
      p.Stroke(c, col, lw);
    } else {
      if (std::fabs(dx) < 0.5f) {
        c.Line(x1, ym, x1, yb, col, lw);
        continue;
      }
      PathPen p({x1, ym});
      if (s.from == lc.lane) {  // from the dot to another parent's lane: across, then a quarter turn down
        if (std::fabs(dx) > rx) p.Line(x2 - sg * rx, ym);
        p.Bezier(x2 - sg * rx * (1 - K), ym, x2, yb - ry * K, x2, yb);
      } else {  // a lane moving over to fill a gap
        p.Bezier(x1, ym + ry * 0.6f, x2, yb - ry * 0.6f, x2, yb);
      }
      p.Stroke(c, col, lw);
    }
  }
  // the dot: filled; a ring for merges; hollow for incoming commits; an outer ring marks HEAD
  float x = GraphX(lc.lane, gx, cap);
  D2D1_COLOR_F col = LaneColor(lc.color);
  auto ell = [&](float rad) { return D2D1::Ellipse({x, ym}, rad, rad); };
  if (lc.head) {
    c.rt->FillEllipse(ell(6.5f), c.B(rowBg));
    c.rt->DrawEllipse(ell(5.75f), c.B(col), 1.5f);
  }
  if (lc.parents.size() > 1 || lc.flow < 0) {
    c.rt->FillEllipse(ell(4.25f), c.B(rowBg));
    c.rt->DrawEllipse(ell(3.5f), c.B(col), 1.5f);
    if (lc.flow >= 0) c.rt->FillEllipse(ell(1.6f), c.B(col));
  } else {
    c.rt->FillEllipse(ell(lc.head ? 3.25f : 3.75f), c.B(col));
  }
}

// Ref badges of a commit, right-aligned in [left, right] and using at most half of it (the subject keeps the
// rest); those that do not fit collapse into "+N". Draws when `c` is set. Returns where the badges start.
float ScmView::RefBadges(Canvas* c, const LogCommit& lc, float left, float right, float y, float h) {
  if (lc.refList.empty() || right <= left) return right;
  static ComPtr<IDWriteTextFormat> iconFmt;
  if (!iconFmt) {
    iconFmt = gfx::MakeFormat(L"codicon", 11.f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, false, gfx::IconCollection());
    if (iconFmt) iconFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
  }
  auto* f = gfx::Fmt(gfx::Role::UISmall);
  const float pad = 5, gap = 4, iconW = 12, maxW = 140;
  const int n = (int)lc.refList.size();
  auto glyph = [](RefKind k) -> wchar_t {
    switch (k) {
      case kRefCurrent:
      case kRefBranch: return ic::Branch;
      case kRefRemote: return ic::CloudDown;
      case kRefTag: return 0xEA66;  // codicon "tag"
      default: return 0;
    }
  };
  std::vector<float> w(n);
  for (int i = 0; i < n; i++)
    w[i] = std::min(maxW, pad * 2 + (glyph(lc.refList[i].kind) ? iconW : 0) + gfx::TextWidth(lc.refList[i].name, f));
  float budget = std::max(0.f, (right - left) * 0.5f);
  auto plusW = [&](int rest) { return rest ? pad * 2 + gfx::TextWidth(L"+" + std::to_wstring(rest), f) : 0.f; };
  int k = 0;
  float used = 0;
  while (k < n && used + w[k] + (k ? gap : 0) + (k + 1 < n ? gap + plusW(n - k - 1) : 0) <= budget) used += w[k] + (k ? gap : 0), k++;
  if (k == 0) {  // not even one: the first one shortened, if that still says something
    float room = budget - (n > 1 ? gap + plusW(n - 1) : 0);
    if (room >= 44) {
      w[0] = std::min(w[0], room);
      used = w[0];
      k = 1;
    }
  }
  float total = used + (k < n ? (k ? gap : 0) + plusW(n - k) : 0);
  if (total <= 0 || total > budget + 0.5f) return right;
  float x = right - total;
  if (!c) return x;
  const Theme& t = g_theme;
  float by = y + (22 - h) / 2, bx = x;
  for (int i = 0; i < k; i++) {
    const LogRef& rf = lc.refList[i];
    D2D1_COLOR_F hue = rf.kind == kRefRemote ? LaneColor(3) : rf.kind == kRefTag ? LaneColor(1) : LaneColor(0);
    D2D1_COLOR_F fg = t.fg, icol = hue;
    if (rf.kind == kRefCurrent) {
      c->FillRound(bx, by, w[i], h, h / 2, t.accent);
      fg = icol = t.buttonFg;
    } else if (rf.kind == kRefHead) {
      c->StrokeRound(bx, by, w[i], h, h / 2, t.accent, 1.f);
    } else {
      c->FillRound(bx, by, w[i], h, h / 2, Alpha(hue, t.dark ? 0.24f : 0.15f));
    }
    float tx = bx + pad;
    if (wchar_t g = glyph(rf.kind)) {
      c->Text(wstring(1, g), tx - 1, by, iconW, h, icol, iconFmt.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
      tx += iconW;
    }
    c->Text(rf.name, tx, by, std::max(0.f, bx + w[i] - pad - tx + 2), h, fg, f);
    bx += w[i] + gap;
  }
  if (k < n) {
    wstring s = L"+" + std::to_wstring(n - k);
    c->FillRound(bx, by, plusW(n - k), h, h / 2, Alpha(t.fgMuted, t.dark ? 0.28f : 0.18f));
    c->Text(s, bx, by, plusW(n - k), h, t.fg, f, DWRITE_TEXT_ALIGNMENT_CENTER);
  }
  return x;
}

wstring ScmView::CommitTip(const LogCommit& lc) const {
  wstring s = lc.abbrev + L"  " + lc.author + L" · " + lc.date + L"\n" + lc.subject;
  if (!lc.refs.empty()) s += L"\n\n" + lc.refs;
  if (lc.parents.size() > 1) s += Format(L"\n合并提交 (%d 个父提交)", (int)lc.parents.size());
  if (lc.flow > 0) s += L"\n传出：尚未推送到上游";
  if (lc.flow < 0) s += L"\n传入：仅在上游，尚未拉取";
  return s;
}

void ScmView::Timer(UINT_PTR id) {
  if (id == kSearchTimer) return SearchTick();
  if (id != kTipTimer) return;
  KillTimer(hwnd, kTipTimer);
  int r = hover_;
  if (tipRow_ != (UINT_PTR)(r + 1) || r < 0 || r >= (int)rows_.size() || rows_[r].kind != kCommit || hoverAction_ >= 0) return;
  ShowTip(hwnd, CommitTip(log_[rows_[r].change]));
}

void ScmView::HistoryHeaderMenu() {
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | (allBranches_ ? 0 : MF_CHECKED), 1, L"当前分支 (及其上游)");
  AppendMenuW(m, MF_STRING | (allBranches_ ? MF_CHECKED : 0), 2, L"所有分支");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  // the files of the commits; the same setting as the header's button (the changes above follow too)
  AppendMenuW(m, MF_STRING | (tree_ ? 0 : MF_CHECKED), 4, L"以列表形式查看");
  AppendMenuW(m, MF_STRING | (tree_ ? MF_CHECKED : 0), 5, L"以树形式查看");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 6, srch_ ? L"关闭搜索" : L"搜索提交...");
  AppendMenuW(m, MF_STRING, 3, L"刷新");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd == 1 || cmd == 2) SetAllBranches(cmd == 2);
  if (cmd == 3) git::Refresh(g_wb->root);
  if (cmd == 6) srch_ ? CloseSearch(true) : OpenSearch();
  if (cmd == 4 || cmd == 5) SetTreeMode(cmd == 5);
}

// An expanded commit without file rows would look like nothing happened: say why.
static void NoteEmptyCommit(bool merge) {
  g_wb->Notify(merge ? L"这个合并提交相对第一个父提交没有文件更改。" : L"这个提交没有文件更改。");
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
        if (TellNoMemory(r, L"无法读取提交的文件")) {
          lc.expanded = false;  // (read again when it is opened again)
          continue;
        }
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
        if (lc.expanded && lc.files.empty() && r.code == 0) NoteEmptyCommit(lc.parents.size() > 1);
      }
      BuildRows();
      Invalidate();
    });
  } else if (c.expanded && c.loaded && c.files.empty()) {
    NoteEmptyCommit(c.parents.size() > 1);
  }
  BuildRows();
  Invalidate();
}

void ScmView::OpenCommit(const LogCommit& c) {
  wstring abbrev = c.abbrev;
  GitAsync(state_->top, L"show --stat --patch --format=fuller " + c.hash, [abbrev](ProcResult s) {
    if (TellNoMemory(s, L"无法读取提交")) return;
    g_wb->OpenVirtual(L"提交 " + abbrev, s.out, L"diff", L"git show " + abbrev);
  });
}

void ScmView::OpenCommitFile(const LogCommit& c, const LogFile& f) {
  auto slash = [](wstring p) {
    std::replace(p.begin(), p.end(), L'\\', L'/');
    return p;
  };
  if (imgcmp::OpenCommitFile(state_->top, c.hash, c.abbrev, slash(f.path), slash(f.orig), false)) return;
  wstring args = L"show --diff-merges=first-parent --format= -M " + c.hash + L" -- " + QuoteArg(slash(f.path));
  if (!f.orig.empty()) args += L" " + QuoteArg(slash(f.orig));
  wstring title = git::RenameTitle(f.orig, f.path) + L" @ " + c.abbrev;
  wstring tip = f.path + L" — " + c.abbrev + L" " + c.subject;
  wstring top = state_->top;
  auto unified = [top, args, title, tip, path = f.path, abbrev = c.abbrev] {
    GitAsync(top, args, [title, tip, top, path, abbrev](ProcResult s) {
      if (TellNoMemory(s, L"无法读取差异")) return;
      if (s.out.empty()) return g_wb->Notify(L"此文件在该提交中没有可显示的差异。", 1);
      // a submodule: the commits between the two it pointed to, rather than git's two "Subproject commit" lines
      wstring from, to;
      bool sub = false, link = s.out.find(" 160000") != string::npos;  // a gitlink mode in the header
      for (auto& l : Split(Widen(s.out), L'\n')) {
        bool minus = IStarts(l, L"-Subproject commit "), plus = IStarts(l, L"+Subproject commit ");
        if (!link || (!minus && !plus)) continue;
        sub = true;
        (minus ? from : to) = l.substr(19, 40);
      }
      if (sub) {
        wstring label = path;
        std::replace(label.begin(), label.end(), L'\\', L'/');
        return ShowSubmoduleRange(PathJoin(top, path), label, title, from, to, abbrev + L" 之前记录的提交", abbrev + L" 记录的提交");
      }
      g_wb->OpenVirtual(title, s.out, L"diff", tip);
    });
  };
  if (!settings::GetBool(L"diff", L"sideBySide", true)) return unified();
  // side by side: the file before the commit (first parent; the old name for a rename) and after it
  wstring before = slash(f.orig.empty() ? f.path : f.orig), after = slash(f.path), hash = c.hash, abbrev = c.abbrev;
  wstring file = top + L"\\" + f.path;
  GitAsync(top, L"show " + QuoteArg(hash + L"^:" + before), [=](ProcResult a) {
    GitAsync(top, L"show " + QuoteArg(hash + L":" + after), [=](ProcResult b) {
      if (TellNoMemory(a, L"无法读取差异") || TellNoMemory(b, L"无法读取差异")) return;
      // a side that does not exist (added / deleted file, root commit) reads as empty
      string l, r;
      if ((!a.ok() && !b.ok()) || (a.ok() && !DecodeText(a.out, l)) || (b.ok() && !DecodeText(b.out, r))) return unified();
      g_wb->OpenCompare(title, l, r, before + L" (" + abbrev + L" 之前)", after + L" (" + abbrev + L")",
                        L"commit:" + hash + L":" + after, file, false, true);
    });
  });
}

// ---------------------------------------------------------------- actions on a commit
namespace {
enum : UINT {
  kCmdDetach = 20, kCmdBranch, kCmdTag, kCmdPick, kCmdRevert, kCmdResetSoft, kCmdResetMixed, kCmdResetHard,
  kCmdContinue = 30, kCmdAbort,
  kCmdReword = 40, kCmdSquash, kCmdDrop, kCmdMoveUp, kCmdMoveDown, kCmdSplit,
  // one per branch / tag of the commit: base + index
  kCmdCheckout = 100, kCmdTrack = 150, kCmdMerge = 200, kCmdDelBranch = 300, kCmdDelTag = 400,
  kCmdPushBranch = 500, kCmdForcePush = 550, kCmdDelRemoteBranch = 600, kCmdPushTag = 700, kCmdDelRemoteTag = 750,
  kCmdCompare = 800,  // compare the current branch with a branch / tag of the commit
};
constexpr size_t kRefSlots = 50;
}  // namespace

ScmView::CommitRefs ScmView::RefsOf(const LogCommit& c) const {
  CommitRefs r;
  bool anyLocal = false;
  for (auto& rf : c.refList) anyLocal = anyLocal || rf.kind == kRefBranch || rf.kind == kRefCurrent;
  for (auto& rf : c.refList) {
    if (rf.kind == kRefBranch) r.locals.push_back(rf.name);
    else if (rf.kind == kRefRemote && !anyLocal) r.merges.push_back(rf.name);  // with a local branch here: the same commit
    else if (rf.kind == kRefTag) r.tags.push_back(rf.name);
    if (rf.kind == kRefRemote) r.remoteAll.push_back(rf.name);
  }
  // a local branch of the same name elsewhere would make "track" fail: not offered then
  for (auto& n : r.merges)
    if (!localBranches_.count(n.substr(n.find(L'/') + 1))) r.remotes.push_back(n);
  r.merges.insert(r.merges.begin(), r.locals.begin(), r.locals.end());
  for (auto* v : {&r.locals, &r.remotes, &r.merges, &r.tags, &r.remoteAll})
    if (v->size() > kRefSlots) v->resize(kRefSlots);
  return r;
}

// Whether a loaded commit is already part of HEAD. With --topo-order no commit is listed before its
// descendants, so every commit between HEAD and a loaded commit is loaded too: the walk below is exact.
int ScmView::InHead(int ci) const {
  if (srch_) return -1;  // (commits found by a search: not the whole line of history)
  int h = -1;
  for (int i = 0; i < (int)log_.size() && h < 0; i++)
    if (log_[i].head) h = i;
  if (h < 0 || ci < 0 || ci >= (int)log_.size()) return -1;
  if (ci < h) return 0;
  std::unordered_map<wstring, int> at;
  for (int i = h; i < (int)log_.size(); i++) at[log_[i].hash] = i;
  std::vector<char> seen(log_.size());
  std::vector<int> todo{h};
  seen[h] = 1;
  while (!todo.empty()) {
    int i = todo.back();
    todo.pop_back();
    if (i == ci) return 1;
    for (auto& p : log_[i].parents)
      if (auto it = at.find(p); it != at.end() && !seen[it->second]) {
        seen[it->second] = 1;
        todo.push_back(it->second);
      }
  }
  return 0;
}

wstring ScmView::CurrentName() const {
  if (!state_) return L"HEAD (分离)";
  if (state_->detached) return git::BranchLabel(*state_);
  return L"“" + state_->branch + L"”";
}

bool ScmView::HasRemote(const wstring& name) const {
  return std::find(rinfo_.remotes.begin(), rinfo_.remotes.end(), name) != rinfo_.remotes.end();
}

wstring ScmView::RemoteFor(const wstring& branch) const {
  if (!state_ || !IEq(rinfo_.top, state_->top)) return L"";  // not read yet: decided when the action runs
  if (auto it = rinfo_.upRemote.find(branch); !branch.empty() && it != rinfo_.upRemote.end() && HasRemote(it->second))
    return it->second;
  if (HasRemote(L"origin")) return L"origin";
  return rinfo_.remotes.size() == 1 ? rinfo_.remotes[0] : L"";
}

std::pair<wstring, wstring> ScmView::SplitRemoteRef(const wstring& name) const {
  size_t best = 0;
  for (auto& r : rinfo_.remotes)
    if (r.size() > best && name.size() > r.size() + 1 && name.compare(0, r.size(), r) == 0 && name[r.size()] == L'/')
      best = r.size();
  if (!best) best = std::min(name.find(L'/'), name.size());
  return {name.substr(0, best), best < name.size() ? name.substr(best + 1) : wstring()};
}

bool ScmView::OnCommit(const LogCommit& c, const wstring& remoteRef) {
  for (auto& rf : c.refList)
    if (rf.kind == kRefRemote && rf.name == remoteRef) return true;
  return false;
}

std::vector<wstring> ScmView::ForcibleOf(const LogCommit& c, const std::vector<wstring>& locals) const {
  std::vector<wstring> v;
  if (!state_ || !IEq(rinfo_.top, state_->top)) return v;
  for (auto& n : locals) {
    auto u = rinfo_.upstream.find(n);
    if (u == rinfo_.upstream.end() || !rinfo_.tracking.count(u->second) || OnCommit(c, u->second)) continue;
    // the upstream behind the branch (an ancestor of it, as far as the loaded history shows): a normal push
    // does it, a force push is not offered
    if (Behind(c, u->second)) continue;
    v.push_back(n);
  }
  return v;
}

bool ScmView::Behind(const LogCommit& c, const wstring& remoteRef) const {
  std::unordered_map<wstring, int> at;
  int target = -1;
  for (int i = 0; i < (int)log_.size(); i++) {
    at[log_[i].hash] = i;
    if (target < 0 && OnCommit(log_[i], remoteRef)) target = i;
  }
  auto start = at.find(c.hash);
  if (target < 0 || start == at.end()) return false;  // not loaded: unknown
  std::vector<char> seen(log_.size());
  std::vector<int> todo{start->second};
  seen[start->second] = 1;
  while (!todo.empty()) {
    int i = todo.back();
    todo.pop_back();
    if (i == target) return true;
    for (auto& p : log_[i].parents)
      if (auto it = at.find(p); it != at.end() && !seen[it->second]) {
        seen[it->second] = 1;
        todo.push_back(it->second);
      }
  }
  return false;
}

std::vector<ScmView::MenuItem> ScmView::CommitMenu(int r) const {
  std::vector<MenuItem> m;
  const Row& row = rows_[r];
  const LogCommit& c = log_[row.change];
  auto add = [](std::vector<MenuItem>& v, UINT id, const wstring& text, const wstring& key, bool en = true) {
    MenuItem it;
    it.id = id, it.text = text, it.key = key, it.enabled = en;
    v.push_back(std::move(it));
  };
  auto sep = [&] {
    if (!m.empty() && !m.back().text.empty()) m.push_back({});
  };
  // a few branches inline, more in a submenu
  auto group = [&](UINT base, const std::vector<wstring>& names, std::function<wstring(const wstring&)> one, const wstring& title,
                   const wstring& key, bool en, const wstring& dots) {
    if (names.size() <= 2) {
      for (size_t i = 0; i < names.size(); i++) add(m, base + (UINT)i, one(names[i]), key + L" " + names[i], en);
      return;
    }
    MenuItem s;
    s.text = title, s.enabled = en;
    for (size_t i = 0; i < names.size(); i++) add(s.sub, base + (UINT)i, names[i] + dots, key + L" " + names[i], en);
    m.push_back(std::move(s));
  };
  if (row.kind == kCommitFile) {
    add(m, 1, L"打开此提交中的更改", L"open-file-changes");
    add(m, 2, L"打开文件", L"open-file");
    sep();
    add(m, 3, L"复制路径", L"copy-path");
    sep();
  }
  if (row.kind == kCommitFolder) {
    add(m, 3, L"复制路径", L"copy-path");
    add(m, 8, L"在文件资源管理器中显示", L"reveal", state_ && IsDir(PathJoin(state_->top, row.folder)));
    sep();
  }
  if (row.kind == kCommit && state_ && state_->repo) {
    git::Op op = state_->op;
    wstring opn = git::OpName(op);
    bool idle = !busy_ && op == git::Op::None;  // nothing running, nothing stopped half way
    int in = InHead(row.change);
    CommitRefs refs = RefsOf(c);
    if (op != git::Op::None) {  // the stopped operation comes first: nothing else that moves HEAD works until it ends
      add(m, kCmdContinue, L"继续" + opn, L"continue", !busy_);
      add(m, kCmdAbort, L"中止" + opn + L"...", L"abort", !busy_);
      sep();
    }
    group(kCmdCheckout, refs.locals, [](const wstring& n) { return L"签出分支 " + n; }, L"签出分支", L"checkout-branch", idle, L"");
    for (size_t i = 0; i < refs.remotes.size() && i < 2; i++) {
      const wstring& rn = refs.remotes[i];
      add(m, kCmdTrack + (UINT)i, L"签出 " + rn + L" 为本地分支 " + rn.substr(rn.find(L'/') + 1), L"track " + rn, idle);
    }
    add(m, kCmdDetach, L"签出此提交 (分离 HEAD)...", L"checkout", idle && !(c.head && state_->detached));
    sep();
    add(m, kCmdBranch, L"从此提交新建分支...", L"branch", !busy_);
    add(m, kCmdTag, L"新建标签...", L"tag", !busy_);
    sep();
    add(m, kCmdPick, in == 1 ? L"拣选到当前分支 (Cherry-pick) - 已包含在当前分支中" : L"拣选到当前分支 (Cherry-pick)...", L"cherry-pick",
        idle && in != 1);
    add(m, kCmdRevert, in == 0 ? L"还原此提交 (Revert) - 不在当前分支上" : L"还原此提交 (Revert)...", L"revert", idle && in != 0);
    MenuItem reset;
    reset.text = state_->detached ? L"将 HEAD 重置到此提交" : L"将当前分支重置到此提交";
    if (c.head) reset.text += L" - 已在此提交";
    reset.enabled = idle && !c.head;
    add(reset.sub, kCmdResetSoft, L"软重置 (--soft)：保留更改并暂存...", L"reset soft", reset.enabled);
    add(reset.sub, kCmdResetMixed, L"混合重置 (--mixed)：保留更改，不暂存...", L"reset mixed", reset.enabled);
    add(reset.sub, kCmdResetHard, L"硬重置 (--hard)：丢弃所有本地更改...", L"reset hard", reset.enabled);
    m.push_back(std::move(reset));
    // Tidying the commits of the current branch that are not on a remote yet. Not offered at all where it
    // cannot apply (detached HEAD, an operation stopped half way, a commit outside the current branch: any
    // ancestor of HEAD counts, also one reached through a merge); grayed with the reason otherwise. The
    // action checks everything again with git before it changes anything.
    if (!state_->detached && op == git::Op::None && in == 1) {
      MenuItem tidy;
      tidy.text = L"整理提交";
      int pushed = PushedState(c.hash);
      const wstring onRemote = L" - 已推送到远程，改写它需要强制推送";
      bool base = !busy_ && pushed != 1;
      bool root = c.parents.empty(), merge = c.parents.size() > 1;
      wstring why = pushed == 1 ? onRemote : L"";
      add(tidy.sub, kCmdReword, L"修改提交消息..." + why, L"reword", base);
      wstring sq = why;
      if (why.empty() && root) sq = L" - 这是第一个提交";
      else if (why.empty() && merge) sq = L" - 合并提交不能合并到上一个提交";
      else if (why.empty() && PushedState(c.parents[0]) == 1) sq = L" - 上一个提交已推送到远程";
      add(tidy.sub, kCmdSquash, L"合并到上一个提交..." + sq, L"squash", base && sq.empty());
      // the neighbours as the history shows them (unknown when not loaded: the action finds out)
      auto loaded = [&](const wstring& h) -> const LogCommit* {
        for (auto& x : log_)
          if (x.hash == h) return &x;
        return nullptr;
      };
      wstring up = why;
      if (why.empty() && root) up = L" - 这是第一个提交";
      else if (why.empty() && merge) up = L" - 不能移动合并提交";
      else if (why.empty() && PushedState(c.parents[0]) == 1) up = L" - 上一个提交已推送到远程";
      else if (why.empty()) {
        const LogCommit* pc = loaded(c.parents[0]);
        if (pc && pc->parents.empty()) up = L" - 上一个提交是仓库的第一个提交";
        else if (pc && pc->parents.size() > 1) up = L" - 上一个提交是合并提交";
      }
      add(tidy.sub, kCmdMoveUp, L"上移 (与上一个提交交换)..." + up, L"moveup", base && up.empty());
      wstring dn = why;
      if (why.empty() && c.head) dn = L" - 已是分支上最新的提交";
      else if (why.empty() && root) dn = L" - 这是第一个提交";
      else if (why.empty() && merge) dn = L" - 不能移动合并提交";
      else if (why.empty())
        for (int j = 0; j < row.change && dn.empty(); j++)  // the child on the current branch
          if (log_[j].parents.size() > 1 && std::find(log_[j].parents.begin(), log_[j].parents.end(), c.hash) != log_[j].parents.end() &&
              InHead(j) == 1)
            dn = L" - 下一个提交是合并提交";
      add(tidy.sub, kCmdMoveDown, L"下移 (与下一个提交交换)..." + dn, L"movedown", base && dn.empty());
      wstring sp = why;
      if (why.empty() && root) sp = L" - 这是第一个提交";
      else if (why.empty() && merge) sp = L" - 不能拆分合并提交";
      add(tidy.sub, kCmdSplit, L"拆分此提交..." + sp, L"split", base && sp.empty());
      tidy.sub.emplace_back().enabled = false;  // a separator (not what makes the submenu available)
      wstring dr = why;
      if (why.empty() && root) dr = L" - 这是第一个提交";
      else if (why.empty() && merge) dr = L" - 不能丢弃合并提交";
      add(tidy.sub, kCmdDrop, L"丢弃此提交..." + dr, L"drop", base && dr.empty());
      tidy.enabled = false;
      for (auto& it : tidy.sub) tidy.enabled = tidy.enabled || it.enabled;
      if (pushed == 1) tidy.text += onRemote;
      m.push_back(std::move(tidy));
    }
    sep();
    group(kCmdMerge, in == 1 ? std::vector<wstring>() : refs.merges,  // already merged: nothing to offer
          [](const wstring& n) { return L"合并 " + n + L" 到当前分支..."; }, L"合并到当前分支", L"merge",
          idle && in != 1, L"...");
    group(kCmdDelBranch, refs.locals, [](const wstring& n) { return L"删除分支 " + n + L"..."; }, L"删除分支", L"delete-branch",
          !busy_, L"...");
    group(kCmdDelTag, refs.tags, [](const wstring& n) { return L"删除标签 " + n + L"..."; }, L"删除标签", L"delete-tag", !busy_,
          L"...");
    sep();
    // On the remote: each item names the remote and asks again before anything changes there.
    bool known = IEq(rinfo_.top, state_->top);
    bool none = known && rinfo_.remotes.empty();
    const wstring noRemote = L" - 此仓库没有配置远程";
    auto rgroup = [&](UINT base, const std::vector<wstring>& names, const std::function<MenuItem(const wstring&)>& one,
                      const wstring& title) {
      std::vector<MenuItem> v;
      for (size_t i = 0; i < names.size(); i++) {
        MenuItem it = one(names[i]);
        it.id = base + (UINT)i;
        v.push_back(std::move(it));
      }
      if (v.size() <= 2) {
        for (auto& it : v) m.push_back(std::move(it));
        return;
      }
      MenuItem s;
      s.text = title, s.enabled = false;
      for (auto& it : v) s.enabled = s.enabled || it.enabled;
      s.sub = std::move(v);
      m.push_back(std::move(s));
    };
    auto onCommit = [&](const wstring& remoteRef) { return OnCommit(c, remoteRef); };
    rgroup(kCmdPushBranch, refs.locals, [&](const wstring& n) {
      MenuItem it;
      it.key = L"push-branch " + n;
      wstring remote = RemoteFor(n), up;
      if (auto u = rinfo_.upstream.find(n); u != rinfo_.upstream.end() && known && rinfo_.upRemote.at(n) == remote) up = u->second;
      it.enabled = !busy_ && !none;
      if (none) it.text = L"推送分支 " + n + L" 到远程" + noRemote;
      else if (!up.empty() && onCommit(up)) {
        it.text = L"推送分支 " + n + L" 到 " + up + L" - 已是最新";
        it.enabled = false;
      } else if (!up.empty()) it.text = L"推送分支 " + n + L" 到 " + up + L"...";
      else if (!remote.empty()) it.text = L"发布分支 " + n + L" 到 " + remote + L"...";
      else it.text = L"推送分支 " + n + L" 到远程...";
      return it;
    }, L"推送分支到远程");
    rgroup(kCmdForcePush, ForcibleOf(c, refs.locals),[&](const wstring& n) {
      MenuItem it;
      it.key = L"force-push-branch " + n;
      it.text = L"强制推送分支 " + n + L" 到 " + rinfo_.upstream.at(n) + L" (--force-with-lease)...";
      it.enabled = !busy_;
      return it;
    }, L"强制推送分支 (--force-with-lease)");
    rgroup(kCmdDelRemoteBranch, refs.remoteAll, [&](const wstring& n) {
      MenuItem it;
      it.key = L"delete-remote-branch " + n;
      auto [remote, branch] = SplitRemoteRef(n);
      it.text = L"删除远程分支 " + n;
      it.enabled = false;
      if (known && !HasRemote(remote)) it.text += L" - 远程 " + remote + L" 已不存在";
      else if (rinfo_.defaults.count(n)) it.text += L" - 这是 " + remote + L" 的默认分支";
      else if (!state_->detached && state_->upstream == n) it.text += L" - 这是当前分支的上游";
      else {
        it.text += L"...";
        it.enabled = !busy_;
      }
      return it;
    }, L"删除远程分支");
    wstring tagRemote = RemoteFor(L"");
    rgroup(kCmdPushTag, refs.tags, [&](const wstring& n) {
      MenuItem it;
      it.key = L"push-tag " + n;
      it.enabled = !busy_ && !none;
      if (none) it.text = L"推送标签 " + n + L" 到远程" + noRemote;
      else it.text = L"推送标签 " + n + (tagRemote.empty() ? wstring(L" 到远程") : L" 到 " + tagRemote) + L"...";
      return it;
    }, L"推送标签到远程");
    rgroup(kCmdDelRemoteTag, refs.tags, [&](const wstring& n) {
      MenuItem it;
      it.key = L"delete-remote-tag " + n;
      it.enabled = !busy_ && !none;
      if (none) it.text = L"从远程删除标签 " + n + noRemote;
      else it.text = (tagRemote.empty() ? wstring(L"从远程") : L"从 " + tagRemote + L" ") + L"删除标签 " + n + L"...";
      return it;
    }, L"从远程删除标签");
    sep();
    // everything the current branch changes compared with a branch / tag of this commit (read-only)
    group(kCmdCompare, CompareRefsOf(c), [](const wstring& n) { return L"与 " + n + L" 比较当前分支"; },
          L"与此处的分支或标签比较当前分支", L"compare", true, L"");
    sep();
  }
  add(m, 4, L"查看提交的全部更改", L"show");
  add(m, 5, L"复制提交哈希", L"copy-hash");
  add(m, 6, L"复制提交消息", L"copy-message");
  sep();
  add(m, 7, L"显示所有分支", L"allbranches");
  m.back().checked = allBranches_;
  return m;
}

void ScmView::HistoryMenu(int r) {
  const Row row = rows_[r];
  if (row.kind != kCommit && row.kind != kCommitFile && row.kind != kCommitFolder) return;
  const LogCommit c = log_[row.change];
  std::function<HMENU(const std::vector<MenuItem>&)> build = [&](const std::vector<MenuItem>& v) {
    HMENU m = CreatePopupMenu();
    for (auto& it : v) {
      wstring text = it.text;  // branch names may hold '&' (a mnemonic prefix in menus)
      for (size_t p = text.find(L'&'); p != wstring::npos; p = text.find(L'&', p + 2)) text.insert(p, 1, L'&');
      UINT gray = it.enabled ? 0 : MF_GRAYED;
      if (!it.sub.empty()) AppendMenuW(m, MF_POPUP | gray, (UINT_PTR)build(it.sub), text.c_str());
      else if (text.empty()) AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
      else AppendMenuW(m, MF_STRING | gray | (it.checked ? MF_CHECKED : 0), it.id, text.c_str());
    }
    return m;
  };
  // what the menu lists is taken as it is now: a refresh while it is open may reload the refs or switch repositories
  const wstring top = state_ && state_->repo ? state_->top : wstring();
  MenuRefs menu;
  menu.refs = RefsOf(c);
  menu.compare = CompareRefsOf(c);
  menu.forcible = ForcibleOf(c, menu.refs.locals);
  HMENU m = build(CommitMenu(r));
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);  // and its submenus
  if (cmd <= 0) return;
  if (!state_ || !state_->repo || !IEq(state_->top, top))
    return g_wb->Notify(L"菜单打开期间已切换到另一个仓库，没有执行任何操作。", 1);
  wstring abs = row.kind == kCommitFile ? PathJoin(state_->top, c.files[row.file].path)
                : row.kind == kCommitFolder ? PathJoin(state_->top, row.folder) : wstring();
  switch (cmd) {
    case 1: OpenCommitFile(c, c.files[row.file]); break;
    case 2:
      if (IsFile(abs)) g_wb->OpenFile(abs);
      else g_wb->Notify(L"该文件在工作区中已不存在。", 1);
      break;
    case 3: SetClipboardText(hwnd, abs); break;
    case 5: SetClipboardText(hwnd, c.hash); break;
    case 6: SetClipboardText(hwnd, c.subject); break;
    case 8: RevealInExplorer(abs); break;
    default: RunCommitCommand(c, (UINT)cmd, L"", &menu); break;
  }
}

void ScmView::RunCommitCommand(const LogCommit& c, UINT id, const wstring& text, const MenuRefs* menu) {
  const CommitRefs refs = menu ? menu->refs : RefsOf(c);
  auto at = [id](UINT base, const std::vector<wstring>& v) {
    return id >= base && id < base + v.size() ? v[id - base] : wstring();
  };
  switch (id) {
    case 4: return OpenCommit(c);
    case 7: return SetAllBranches(!allBranches_);
    case kCmdDetach: return CheckoutDetached(c);
    case kCmdBranch: return CreateBranchAt(c.hash, L"提交 " + c.abbrev, text);
    case kCmdTag: return CreateTagAt(c.hash, L"提交 " + c.abbrev, text);
    case kCmdPick: return CherryPickOrRevert(c, false);
    case kCmdRevert: return CherryPickOrRevert(c, true);
    case kCmdResetSoft:
    case kCmdResetMixed:
    case kCmdResetHard: return ResetTo(c, (int)(id - kCmdResetSoft));
    case kCmdContinue: return ContinueOperation();
    case kCmdAbort: return AbortOperation();
    case kCmdReword: return TidyCommit(c, 0, text);
    case kCmdSquash: return TidyCommit(c, 1, text);
    case kCmdDrop: return TidyCommit(c, 2, L"");
    case kCmdMoveUp: return TidyCommit(c, 3, text);
    case kCmdMoveDown: return TidyCommit(c, 4, text);
    case kCmdSplit: return TidyCommit(c, 5, L"");
  }
  if (wstring n = at(kCmdCheckout, refs.locals); !n.empty()) return CheckoutBranch(n);
  if (wstring n = at(kCmdTrack, refs.remotes); !n.empty()) return TrackRemote(n);
  if (wstring n = at(kCmdMerge, refs.merges); !n.empty()) return MergeRef(n, true);
  if (wstring n = at(kCmdDelBranch, refs.locals); !n.empty()) return DeleteLocalBranch(n);
  if (wstring n = at(kCmdDelTag, refs.tags); !n.empty()) return DeleteTag(n);
  if (wstring n = at(kCmdPushBranch, refs.locals); !n.empty()) return PushBranch(n, RemoteFor(n));
  if (wstring n = at(kCmdForcePush, menu ? menu->forcible : ForcibleOf(c, refs.locals)); !n.empty()) return ForcePushBranch(n);
  if (wstring n = at(kCmdDelRemoteBranch, refs.remoteAll); !n.empty()) return DeleteRemoteBranch(n);
  if (wstring n = at(kCmdPushTag, refs.tags); !n.empty()) return PushTag(n, RemoteFor(L""), c.abbrev);
  if (wstring n = at(kCmdDelRemoteTag, refs.tags); !n.empty()) return DeleteRemoteTag(n, RemoteFor(L""));
  if (wstring n = at(kCmdCompare, menu ? menu->compare : CompareRefsOf(c)); !n.empty()) return StartCompare(n);
}

void ScmView::SelectRepo(int repo) {
  if (repo < 0 || repo >= (int)repos_.size()) return;
  if (git::Select(repos_[repo]->top) && git::onChanged) git::onChanged();  // -> Update()
}

void ScmView::SetTreeMode(bool tree) {
  if (tree == tree_) return;
  // the commit at the top of the history pane stays there: the rows of the expanded commits above it change
  const float rh = RowH();
  int top = histStart_ + 1 + (int)(histScroll_ / rh), commit = -1;
  float into = 0;  // how far the pane is scrolled past that commit's row
  if (top < (int)rows_.size() && rows_[top].kind != kMore) {
    while (top > histStart_ && rows_[top].kind != kCommit) top--;
    if (top > histStart_) commit = rows_[top].change, into = histScroll_ - (top - histStart_ - 1) * rh;
  }
  tree_ = tree;
  settings::SetBool(L"scm", L"tree", tree);
  BuildRows();
  for (int i = histStart_ + 1; commit >= 0 && i < (int)rows_.size(); i++) {
    if (rows_[i].kind != kCommit || rows_[i].change != commit) continue;
    int last = i;  // the commit's last row
    while (last + 1 < (int)rows_.size() && rows_[last + 1].change == commit) last++;
    histScroll_ = (i - histStart_ - 1) * rh + std::min(into, (last - i) * rh);
    break;
  }
  sel_ = -1;
  scroll_ = 0;
  ClampScroll();
  Invalidate();
}

void ScmView::Update() {
  auto prev = state_;
  state_ = git::Current();
  if (srch_ && prev && !IEq(prev->top, state_->top)) CloseSearch(false);  // (its commits are the other repository's)
  if (msg_ && prev && !IEq(prev->top, state_->top)) {  // switched repository: keep a draft message per repo
    if (prev->repo) drafts_[Lower(prev->top)] = msg_->Text();
    msg_->SetText(drafts_[Lower(state_->top)]);
    log_.clear();  // the history belongs to the selected repository
    logRaw_.clear();
    logLimit_ = 200;
    logMore_ = false;
    logLoaded_ = false;
    logGen_++;
    histScroll_ = 0;
  }
  // A stopped merge / cherry-pick / revert: the box gets the message git prepared (as VS Code does), so that
  // committing the resolution keeps it. Taken away again when the operation ends, unless it was edited.
  if (msg_ && state_->repo) {
    // (a split stopped in a rebase: the message of the commit being split, for the first of its pieces)
    bool wants = state_->op != git::Op::None && (state_->op != git::Op::Rebase || !state_->opSplit.empty()) &&
                 !state_->opMsg.empty();
    wstring key = Lower(state_->top) + L"|" + state_->opHead;
    if (wants && prefillKey_ != key && Trim(msg_->Text()).empty()) {
      msg_->SetText(state_->opMsg);
      prefill_ = msg_->Text();
      prefillKey_ = key;
    } else if (!wants && !prefill_.empty() && IStarts(prefillKey_, Lower(state_->top) + L"|")) {
      if (msg_->Text() == prefill_) msg_->SetText(L"");
      prefill_.clear();
      prefillKey_.clear();
    }
  }
  // the branch comparison belongs to its repository: another one shows its own (remembered) comparison, if any
  if (!IEq(cmp_.top, state_->top) || (!cmp_.ref.empty() && !state_->repo)) {
    cmp_ = Cmp();
    cmpGen_++;
    cmpCap_ = 0;
    if (auto it = cmpSpecs_.find(Lower(state_->top)); state_->repo && it != cmpSpecs_.end()) {
      cmp_.top = state_->top;
      cmp_.ref = it->second.first;
      cmp_.committed = it->second.second;
    }
  }
  UpdateCue();
  LoadCompare();  // files or HEAD may have changed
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
  if (r.kind >= kCompare) {  // a comparison, not the index: no stage / discard here
    if (r.kind == kCompare) icons = {ic::Filter, ic::Close};
    if (r.kind == kCompareFile) icons = {ic::GoToFile, ic::Check};
    return;
  }
  if (r.kind == kHistory && srch_) icons = {ic::Close};
  else if (r.kind == kHistory) icons = {ic::Search, ic::Filter, ic::Refresh};
  if (r.kind == kCommit) icons = {ic::Diff};
  if (r.kind == kCommitFile) icons = {ic::GoToFile};
  if (r.kind == kHistory || r.kind == kCommit || r.kind == kCommitFile || r.kind == kCommitFolder || r.kind == kMore) return;
  if (r.group == 5) {  // uninitialized submodules: initialize (all / this one)
    icons = {kIconInit};
    return;
  }
  if (r.kind == kChange && RS(r).changes[r.change].sub) {
    // a submodule: its repository instead of a file; staging records the checked-out commit, discarding checks
    // out the recorded one (only when the pointer moved: changes inside it are the submodule's own business)
    const git::Change& ch = RS(r).changes[r.change];
    if (r.group == 1) icons = {kIconSubRepo, ic::Remove};
    else if (r.group == 2 && ch.SubPointer()) icons = {kIconSubRepo, ic::Discard, ic::Add};
    else if (r.group == 0) icons = {kIconSubRepo, ic::Add};
    else icons = {kIconSubRepo};
    return;
  }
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
  // (split: the main part commits, the arrow part on the right opens the commit options)
  float ax = W() - 8 - kSplitW;  // left edge of the arrow part
  c.FillRound(8, by, W() - 16, 28, 2, t.buttonBg);
  if (hover_ == -101) {
    c.FillRound(8, by, ax - 8, 28, 2, t.buttonHover);
    c.Fill(ax - 2, by, 2, 28, t.buttonHover);  // square inner corners
  } else if (hover_ == -105 || commitMenuOpen_) {
    c.FillRound(ax, by, kSplitW, 28, 2, t.buttonHover);
    c.Fill(ax, by, 2, 28, t.buttonHover);
  }
  c.Fill(ax, by + 6, 1, 16, Alpha(t.buttonFg, 0.4f));
  c.Icon(ic::ChevronDown, ax + kSplitW / 2 + 0.5f, by + 14, t.buttonFg, gfx::Role::IconSmall);
  wstring label = busy_ ? L"正在执行..." : (anyStaged ? L"提交" : L"提交 (全部)");
  float tw = gfx::TextWidth(label, gfx::Fmt(gfx::Role::UI)), mid = (8 + ax) / 2;
  c.Icon(ic::Check, mid - tw / 2 - 10, by + 14, t.buttonFg, gfx::Role::IconSmall);
  c.Text(label, mid - tw / 2 + 2, by, tw + 4, 28, t.buttonFg, gfx::Fmt(gfx::Role::UI));
  // banner of an operation git stopped in the middle of: what it is, and its two ways out
  if (float bh = BannerH(); bh > 0) {
    float y0 = BannerY(), h0 = bh - 8;
    const float lh = 26;  // the line with the buttons (the whole banner but for a split)
    bool split = !state_->opSplit.empty();
    // a split is no conflict: the accent color, and a second line saying what to do
    D2D1_COLOR_F tone = split ? t.accent : t.gitConflict;
    c.FillRound(8, y0, W() - 16, h0, 3, Over(t.sideBg, Alpha(tone, t.dark ? 0.16f : 0.12f)));
    c.Stroke(8.5f, y0 + 0.5f, W() - 17, h0 - 1, Alpha(tone, 0.55f));
    c.Icon(split ? ic::Info : ic::Warning, 20, y0 + lh / 2, tone, gfx::Role::IconSmall);
    int conflicts = (int)GroupChanges(0).size();
    auto* f = gfx::Fmt(gfx::Role::UISmall);
    float bw = 44, ax = W() - 14 - bw, cx = ax - 4 - bw;  // abort (right), continue (left of it)
    wstring state = conflicts ? Format(L" · %d 个冲突", conflicts) : wstring(L" · 冲突已解决");
    wstring text = wstring(L"正在") + git::OpName(state_->op);
    if (split) {  // (the side bar is narrow: short words, the tooltip says it all)
      wstring a = state_->opSplit.substr(0, 7);
      text = gfx::TextWidth(L"正在拆分提交 " + a, f) < cx - 34 ? L"正在拆分提交 " + a : L"拆分 " + a;
      c.Text(L"分次暂存并提交这些更改，再点“继续”", 30, y0 + lh - 5, std::max(0.f, W() - 14 - 30), h0 - lh + 5, t.fgMuted, f);
    } else {
      // the commit is the first thing to go when the side bar is narrow (the tooltip names the operation too)
      if (state_->opHead.size() >= 7 && gfx::TextWidth(text + L" 0000000" + state, f) < cx - 34) text += L" " + state_->opHead.substr(0, 7);
      text += state;
    }
    c.Text(text, 30, y0, std::max(0.f, cx - 34), lh, t.fg, f);
    c.FillRound(cx, y0 + 3, bw, lh - 6, 2, hover_ == -102 ? t.buttonHover : t.buttonBg);
    c.Text(L"继续", cx, y0 + 3, bw, lh - 6, t.buttonFg, f, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (hover_ == -103) c.FillRound(ax, y0 + 3, bw, lh - 6, 2, t.hover);
    c.Stroke(ax + 0.5f, y0 + 3.5f, bw - 1, lh - 7, t.inputBorder);
    c.Text(L"中止", ax, y0 + 3, bw, lh - 6, t.fg, f, DWRITE_TEXT_ALIGNMENT_CENTER);
  }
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
    D2D1_COLOR_F rowBg = sel ? Over(t.sideBg, HasFocus() ? t.selected : t.selectedInactive) : hov ? Over(t.sideBg, t.hover) : t.sideBg;
    float x0 = 8 + r.depth * 12.f;
    float right = W() - 14 - (showActions ? 0 : 0);  // text limit; actions/badges sit right of it
    if (Collapsible(r) && r.kind != kCommitFolder)  // (that one sits right of the graph)
      c.Icon(IsCollapsed(r) ? ic::ChevronRight : ic::ChevronDown, x0 + 6, y + rh / 2, t.fg, gfx::Role::IconSmall);
    if (r.kind == kRepo) {
      bool cur = IEq(s.top, state_->top);
      bool sub = !s.superTop.empty();
      c.Icon(sub ? kIconSubmodule : ic::Repo, x0 + 22, y + rh / 2, cur ? t.accent : t.fgMuted, gfx::Role::IconSmall);
      // a submodule: its path in its parent (the row is indented below it), then what it is
      wstring name = sub ? PathRel(s.top, s.superTop) : git::RepoName(s);
      auto* f = gfx::Fmt(cur ? gfx::Role::UIBold : gfx::Role::UI);
      float nx = x0 + 32, limit = W() - 50;
      float nw = std::min(gfx::TextWidth(name, f) + 2, std::max(0.f, limit - nx));
      c.Text(name, nx, y, nw, rh, t.fg, f);
      wstring br = git::BranchLabel(s);
      if (sub) br = L"子模块 · " + br;
      if (s.ahead) br += L" ↑" + std::to_wstring(s.ahead);
      if (s.behind) br += L" ↓" + std::to_wstring(s.behind);
      if (nx + nw + 8 < limit) c.Text(br, nx + nw + 6, y, limit - (nx + nw + 6), rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    } else if (r.kind == kSubInit) {
      const git::Submodule& m = s.submodules[r.change];
      c.Icon(kIconSubmodule, x0 + 16, y + rh / 2, t.fgMuted, gfx::Role::IconSmall);
      wstring name = PathRel(m.path, s.top);
      float nx = x0 + 28, lim = W() - 30;
      float nw = std::min(gfx::TextWidth(name, gfx::Fmt(gfx::Role::UI)) + 2, std::max(0.f, lim - nx));
      c.Text(name, nx, y, nw, rh, t.fgMuted, gfx::Fmt(gfx::Role::UI));
      wstring note = m.recorded.size() >= 7 ? L"未初始化 · " + m.recorded.substr(0, 7) : wstring(L"未初始化");
      if (nx + nw + 8 < lim) c.Text(note, nx + nw + 6, y, lim - (nx + nw + 6), rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    } else if (r.kind == kGroup || r.kind == kFolder || r.kind == kHistory) {
      wstring text = r.kind == kFolder ? r.label : wstring(kGroupNames[r.group]);
      if (r.kind == kHistory && srch_) text = L"搜索提交";
      if (r.kind == kHistory && Multi()) text += L" · " + git::RepoName(s);
      if (r.kind == kHistory && allBranches_ && !srch_) text += L" · 所有分支";
      c.Text(text, x0 + 16, y, std::max(0.f, W() - x0 - 16 - (r.kind == kHistory && showActions && !srch_ ? 82 : 60)), rh, t.fg,
             gfx::Fmt(r.kind == kFolder ? gfx::Role::UI : gfx::Role::UIBold));
    } else if (r.kind == kCommit) {
      const LogCommit& lc = log_[r.change];
      c.Icon(lc.expanded ? ic::ChevronDown : ic::ChevronRight, 16, y + rh / 2, t.fg, gfx::Role::IconSmall);
      int cap = GraphCap();
      PaintGraph(c, r, y, kGraphX, cap, rowBg);
      float nx = kGraphX + std::min(lc.width, cap) * kLaneW + 5;
      float lim = W() - 14 - (showActions ? 26 : 0);
      if (lc.flow) {  // outgoing (not pushed yet) / incoming (only on the upstream)
        c.Icon(lc.flow > 0 ? ic::ArrowUp : ic::ArrowDown, nx + 6, y + rh / 2, lc.flow > 0 ? t.fgMuted : t.accent,
               gfx::Role::IconSmall);
        nx += 15;
      }
      float bx = RefBadges(&c, lc, nx, lim, y, 16);
      float sw = std::max(0.f, (bx < lim ? bx - 6 : lim) - nx);
      float nw = gfx::TextWidth(lc.subject, gfx::Fmt(gfx::Role::UI));
      c.Text(lc.subject, nx, y, sw, rh, lc.flow < 0 ? t.fgMuted : t.fg, gfx::Fmt(gfx::Role::UI));
      wstring meta = lc.author + L" · " + lc.date;
      if (nx + nw + 8 + 30 < nx + sw) c.Text(meta, nx + nw + 8, y, nx + sw - (nx + nw + 8), rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    } else if (r.kind == kCommitFile || r.kind == kCommitFolder) {
      const LogCommit& lc = log_[r.change];
      int cap = GraphCap();
      PaintGraph(c, r, y, kGraphX, cap, rowBg);
      float fx = kGraphX + std::max(1, std::min(lc.outLanes, cap)) * kLaneW + 8 + (r.depth - 2) * 12.f;
      if (r.kind == kCommitFolder) {
        c.Icon(IsCollapsed(r) ? ic::ChevronRight : ic::ChevronDown, fx + 6, y + rh / 2, t.fg, gfx::Role::IconSmall);
        c.Text(r.label, fx + 16, y, std::max(0.f, W() - 30 - fx - 16), rh, t.fg, gfx::Fmt(gfx::Role::UI));
        if (r.letter) c.FillRound(W() - 21, y + rh / 2 - 3, 6, 6, 3, git::DecoColor(r.letter));
        return;  // (it has no actions)
      }
      if (tree_) fx += 10;  // icon below the folders' names, as in the changes
      const LogFile& lf = lc.files[r.file];
      D2D1_COLOR_F col = git::DecoColor(r.letter);
      wstring name = PathName(lf.path);
      wstring dir = tree_ ? wstring() : PathParent(lf.path);
      c.Icon(ic::File, fx + 6, y + rh / 2, t.fgMuted, gfx::Role::IconSmall);
      float nx = fx + 18, lim = W() - 30;
      float nw = gfx::TextWidth(name, gfx::Fmt(gfx::Role::UI));
      c.Text(name, nx, y, std::max(0.f, lim - nx), rh, col, gfx::Fmt(gfx::Role::UI));
      if (r.letter == L'D') c.Line(nx, y + rh / 2, nx + std::max(0.f, std::min(nw, lim - nx)), y + rh / 2, t.gitDeleted);
      if (!dir.empty() && nx + nw + 8 < lim)
        c.Text(dir, nx + nw + 6, y, lim - (nx + nw + 6), rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    } else if (r.kind == kMore) {
      int cap = GraphCap();
      PaintGraph(c, r, y, kGraphX, cap, rowBg);
      float mx = kGraphX + (log_.empty() ? 0 : std::min(log_.back().outLanes, cap)) * kLaneW + 6;
      c.Text(L"加载更多...", mx, y, std::max(0.f, W() - mx - 30), rh, t.fgMuted, gfx::Fmt(gfx::Role::UI));
    } else if (r.kind >= kCompare) {
      PaintCompareRow(c, r, y, x0, showActions);
    } else {
      const git::Change& ch = s.changes[r.change];
      D2D1_COLOR_F col = git::DecoColor(r.letter);
      wstring name = PathName(ch.path);
      c.Icon(ch.sub ? kIconSubmodule : ic::File, x0 + 16, y + rh / 2, t.fgMuted, gfx::Role::IconSmall);
      float nx = x0 + 28;
      float nw = gfx::TextWidth(name, gfx::Fmt(gfx::Role::UI));
      bool del = r.letter == L'D';
      c.Text(name, nx, y, std::max(0.f, right - nx - 16), rh, del ? t.gitDeleted : col, gfx::Fmt(gfx::Role::UI));
      if (del) c.Line(nx, y + rh / 2, nx + std::min(nw, right - nx - 16), y + rh / 2, t.gitDeleted);
      wstring dir = tree_ ? wstring() : PathRel(PathParent(ch.path), s.top);
      // a submodule: what changed about it ("3 个新提交"), before its folder
      if (ch.sub) dir = git::SubmoduleText(ch, r.group == 1) + (dir.empty() ? L"" : L" · " + dir);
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
  if (srch_) PaintSearch(c, lp.headY + rh);
  float histH = std::max(0.f, H() - lp.histTop);
  c.PushClip(0, lp.histTop, W(), histH);
  for (int i = histStart_ + 1; i < n; i++) {
    float y = RowY(i);
    if (y + rh >= lp.histTop && y <= H()) paintRow(i);
  }
  if (n == histStart_ + 1 && logLoaded_ && !logBusy_ && log_.empty() && !srch_)
    c.Text(L"还没有提交。", 25, lp.histTop + 2, std::max(0.f, W() - 40), rh, t.fgMuted, gfx::Fmt(gfx::Role::UI));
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
  if (int sr = sh ? -1 : HitSearch(x, y); srch_ && (sr != srch_->hover || sr >= 0)) {
    if (sr != srch_->hover) Invalidate();
    srch_->hover = sr;
    if (sr >= 0) {
      hover_ = hoverAction_ = hoverHeader_ = -1;
      tipRow_ = 0;
      return ShowTip(hwnd, SearchTip(sr));
    }
    HideTip();
  }
  if (state_ && state_->repo) {
    float by = InputTop() + inputH_ + 8;
    if (y >= by && y < by + 28 && x >= 8 && x < W() - 8) h = x >= W() - 8 - kSplitW ? -105 : -101;
    if (int bh = HitBanner(x, y); bh != -1) h = bh;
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
      if (rows_[h].kind == kCompare)
        ShowTip(hwnd, g == ic::Close ? L"关闭比较"
                      : cmp_.committed ? L"包含未提交的更改 (与工作区比较)"
                                       : L"仅比较已提交的更改 (合并基础..HEAD)");
      else if (rows_[h].kind == kCompareFile && g == ic::Check)
        ShowTip(hwnd, cmp_.files[rows_[h].change].viewed == 1 ? L"取消已看过 (空格)" : L"标记为已看过 (空格)");
      else if (g == kIconSubRepo)
        ShowTip(hwnd, L"在源代码管理中打开子模块的仓库");
      else if (g == kIconInit)
        ShowTip(hwnd, rows_[h].kind == kSubInit ? L"初始化并更新此子模块 (克隆并签出记录的提交)"
                                                : L"初始化并更新全部子模块 (git submodule update --init --recursive)");
      else if (g == ic::Discard && rows_[h].kind == kChange && RS(rows_[h]).changes[rows_[h].change].sub)
        ShowTip(hwnd, L"放弃更改：在子模块中签出记录的提交");
      else
      ShowTip(hwnd, g == ic::GoToFile ? L"打开文件"
                    : g == ic::Discard ? L"放弃更改"
                    : g == ic::Add     ? L"暂存更改"
                    : g == ic::Ellipsis ? L"更多操作..."
                    : g == ic::Diff    ? L"查看提交的全部更改"
                    : g == ic::Filter  ? (allBranches_ ? L"仅显示当前分支及其上游" : L"显示所有分支")
                    : g == ic::Refresh ? L"刷新"
                    : g == ic::Search  ? L"搜索提交..."
                    : g == ic::Close   ? L"关闭搜索 (Esc)"
                                       : L"取消暂存");
    } else if ((h == -102 || h == -103 || h == -104) && !state_->opSplit.empty()) {
      wstring a = state_->opSplit.substr(0, 7);
      ShowTip(hwnd, h == -102   ? L"拆分出的更改都提交后，继续变基：重新应用之后的提交"
                    : h == -103 ? L"放弃拆分 (包括这期间做的提交)，恢复到拆分 " + a + L" 之前的状态"
                                : L"拆分提交 " + a + L"：它的更改已变为未暂存的更改，原提交消息在提交框中。\n分几次暂存并提交这些更改，"
                                  L"然后点击“继续”；或点击“中止”恢复原状。");
    } else if (h == -102 || h == -103 || h == -104) {
      wstring op = git::OpName(state_->op);
      ShowTip(hwnd, h == -102   ? (state_->op == git::Op::Rebase ? L"暂存已解决的冲突文件，然后继续变基"
                                                                 : L"暂存已解决的冲突文件，然后提交以完成" + op)
                    : h == -103 ? L"放弃" + op + L"，恢复到开始" + op + L"之前的状态"
                                : op + L"因冲突暂停：在“合并冲突”中解决各个文件，然后点击“继续”；或点击“中止”放弃" + op + L"。");
    } else if (h >= 0 && h < (int)rows_.size() && (rows_[h].kind == kCompare || rows_[h].kind == kCompareInfo)) {
      ShowTip(hwnd, CompareTip());
    } else if (h == -101 || h == -105) {
      ShowTip(hwnd, h == -105 ? L"更多提交操作：提交并推送、修改上次提交 (Amend)... (Ctrl+Shift+Enter)" : CommitButtonTip());
    } else if (h >= 0 && h < (int)rows_.size() && rows_[h].kind == kChange && RS(rows_[h]).changes[rows_[h].change].sub) {
      const git::State& s = RS(rows_[h]);
      const git::Change& ch = s.changes[rows_[h].change];
      bool staged = rows_[h].group == 1;
      wstring from = staged ? ch.subHead : ch.subIndex, to = staged ? ch.subIndex : ch.subWork;
      wstring tip = L"子模块 " + PathRel(ch.path, s.top) + L"：" + git::SubmoduleText(ch, staged);
      if (from.size() >= 7 && to.size() >= 7 && from != to)
        tip += L"\n" + wstring(staged ? L"HEAD 记录 " : L"暂存区记录 ") + from.substr(0, 7) + L" → " +
               (staged ? L"暂存区 " : L"签出 ") + to.substr(0, 7);
      ShowTip(hwnd, tip + L"\n点击查看提交列表");
    } else if (h >= 0 && h < (int)rows_.size() && rows_[h].kind == kSubInit) {
      const git::Submodule& m = RS(rows_[h]).submodules[rows_[h].change];
      ShowTip(hwnd, L"子模块 " + PathRel(m.path, RS(rows_[h]).top) + L" 尚未初始化 (没有克隆)" +
                        (m.url.empty() ? L"" : L"\nURL: " + m.url) +
                        (m.recorded.size() >= 7 ? L"\n记录的提交: " + m.recorded.substr(0, 7) : L"") +
                        L"\n点击右侧按钮初始化");
    } else HideTip();
    // commit rows: details after a short rest on the row
    KillTimer(hwnd, kTipTimer);
    tipRow_ = 0;
    if (h >= 0 && a < 0 && hh < 0 && h < (int)rows_.size() && rows_[h].kind == kCommit) {
      tipRow_ = h + 1;
      SetTimer(hwnd, kTipTimer, 700, nullptr);
    }
  }
}

void ScmView::MouseLeave() {
  hover_ = hoverAction_ = hoverHeader_ = -1;
  if (srch_) srch_->hover = -1;
  tipRow_ = 0;
  KillTimer(hwnd, kTipTimer);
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
  if (int sr = HitSearch(x, y); sr >= 0) return b == 0 ? SearchClick(sr) : void();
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
  if (hover_ == -105 || (hover_ == -101 && b == 1)) return OpenCommitMenu(false);  // (right-click: the options too)
  if (hover_ == -101) return Commit();
  if (hover_ == -102) return ContinueOperation();
  if (hover_ == -103) return AbortOperation();
  if (hover_ == -104) return;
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
    if (k == kHistory) return HistoryHeaderMenu();
    if (k == kMore) return;
    if (k >= kCompare) return CompareRowMenu(r);
    return k == kCommit || k == kCommitFile || k == kCommitFolder ? HistoryMenu(r) : RowMenu(r);
  }
  int a = HitAction(r, x);
  if (a >= 0) return DoAction(r, a);
  if (Collapsible(rows_[r])) return Toggle(r);
  OpenRow(r, dbl);
}

wstring ScmView::Remote(const wstring& op, const wstring& arg) {
  if (op == L"state") {
    static const wchar_t* kinds[] = {L"group",   L"change",      L"folder",      L"repo",          L"history",
                                     L"commit",  L"commitFile",  L"more",        L"subinit",       L"commitFolder",
                                     L"compare", L"compareInfo", L"compareFile", L"compareFolder", L"compareMore"};
    wstring s;
    for (int i = 0; i < (int)rows_.size(); i++) {
      const Row& r = rows_[i];
      s += std::to_wstring(i) + L" " + kinds[r.kind] + L" g" + std::to_wstring(r.group);
      if (r.kind == kChange) {
        const git::Change& ch = RS(r).changes[r.change];
        s += L" " + ch.path;
        if (ch.sub) s += wstring(L" [submodule ") + r.letter + L": " + git::SubmoduleText(ch, r.group == 1) + L"]";
      } else if (r.kind == kSubInit) s += L" " + RS(r).submodules[r.change].path + L" [not initialized]";
      else if (r.kind == kRepo) {
        const git::State& rs = RS(r);
        s += L" " + git::RepoName(rs) + L" (" + git::BranchLabel(rs) + L")" + Format(L" depth=%d", r.depth);
        if (!rs.superTop.empty()) s += L" [submodule of " + git::RepoName(*git::RepoAt(rs.superTop)) + L"]";
      }
      else if (r.kind == kCompare) s += L" " + cmp_.ref;
      else if (r.kind == kCompareFile) s += wstring(L" ") + r.letter + L" " + cmp_.files[r.change].path;
      else if (r.kind == kCompareFolder) s += L" " + r.folder;
      else if (r.kind == kCompareMore) s += L" " + std::to_wstring(r.count);
      else if (r.kind == kCommit) s += L" " + log_[r.change].abbrev + L" " + log_[r.change].subject;
      else if (r.kind == kCommitFile) s += wstring(L" ") + r.letter + L" " + log_[r.change].files[r.file].path;
      else if (r.kind == kFolder) s += L" " + r.folder;
      else if (r.kind == kCommitFolder)
        s += Format(L" %c %s depth=%d%s", r.letter ? r.letter : L'-', r.folder.c_str(), r.depth, IsCollapsed(r) ? L" collapsed" : L"");
      s += L"\n";
    }
    return s.empty() ? L"(no rows)" : s;
  }
  if (op.rfind(L"search", 0) == 0) return SearchRemote(op, arg);
  if (op == L"open") {
    int r = _wtoi(arg.c_str());
    if (r < 0 || r >= (int)rows_.size()) return L"error: no such row";
    if (Collapsible(rows_[r])) Toggle(r);
    else OpenRow(r, true);
    return L"ok";
  }
  if (op == L"stage" || op == L"unstage") {  // stage <row> / unstage <row>: the row's + / - button
    int r = _wtoi(arg.c_str());
    if (r < 0 || r >= (int)rows_.size()) return L"error: no such row";
    std::vector<wchar_t> icons;
    RowActions(rows_[r], icons);
    for (int i = 0; i < (int)icons.size(); i++)
      if (icons[i] == (op == L"stage" ? ic::Add : ic::Remove)) return DoAction(r, i), L"ok";
    return L"error: the row has no such action";
  }
  if (op == L"graph") {
    // history rows with their graph: lane of the dot, lanes in use, parents, refs and the drawn segments
    static const wchar_t kRefCodes[] = L"HCBRT";
    wstring s = Format(L"mode=%s loaded=%d busy=%d applyMs=%d commits=%d more=%d cap=%d\n", allBranches_ ? L"all" : L"current",
                       (int)logLoaded_, (int)logBusy_, logApplyMs_, (int)log_.size(), (int)logMore_, GraphCap());
    for (int i = histStart_ + 1; i < (int)rows_.size(); i++) {
      const Row& r = rows_[i];
      if (r.kind == kCommitFolder) {
        s += Format(L"%d folder lanes=%d\n", i, log_[r.change].outLanes);
        continue;
      }
      if (r.kind == kCommitFile) {
        s += Format(L"%d file lanes=%d\n", i, log_[r.change].outLanes);
        continue;
      }
      if (r.kind == kMore) {
        s += Format(L"%d more lanes=%d\n", i, log_.empty() ? 0 : log_.back().outLanes);
        continue;
      }
      if (r.kind != kCommit) continue;
      const LogCommit& lc = log_[r.change];
      s += Format(L"%d commit %s lane=%d lanes=%d parents=%d", i, lc.hash.c_str(), lc.lane, lc.width, (int)lc.parents.size());
      s += lc.flow > 0 ? L" out" : lc.flow < 0 ? L" in" : L"";
      if (lc.head) s += L" head";
      s += L" p=";
      for (size_t k = 0; k < lc.parents.size(); k++) s += (k ? L"," : L"") + lc.parents[k];
      s += L" refs=";
      for (size_t k = 0; k < lc.refList.size(); k++)
        s += (k ? L";" : L"") + wstring(1, kRefCodes[lc.refList[k].kind]) + L":" + lc.refList[k].name;
      s += L" segs=";
      for (size_t k = 0; k < lc.segs.size(); k++)
        s += Format(L"%s%c%d>%d", k ? L"," : L"", lc.segs[k].bottom ? L'b' : L't', lc.segs[k].from, lc.segs[k].to);
      s += L" | " + lc.subject + L"\n";
    }
    return s;
  }
  if (op == L"reveal") {  // reveal <row>: selects a row and scrolls it into view
    int r = _wtoi(arg.c_str());
    if (r < 0 || r >= (int)rows_.size()) return L"error: no such row";
    sel_ = r;
    EnsureRowVisible(r);
    Invalidate();
    return L"ok";
  }
  if (op == L"action") {  // action <row> <n>: the row's n-th hover button
    auto a = Split(arg, L' ');
    int r = _wtoi(a[0].c_str()), n = a.size() > 1 ? _wtoi(a[1].c_str()) : 0;
    if (r < 0 || r >= (int)rows_.size()) return L"error: no such row";
    std::vector<wchar_t> icons;
    RowActions(rows_[r], icons);
    if (n < 0 || n >= (int)icons.size()) return L"error: the row has no such action";
    DoAction(r, n);
    return L"ok";
  }
  if (op == L"key") {  // key up|down|left|right|enter|space: keyboard navigation of the list
    UINT vk = arg == L"up" ? VK_UP : arg == L"down" ? VK_DOWN : arg == L"left" ? VK_LEFT : arg == L"right" ? VK_RIGHT
            : arg == L"enter" ? VK_RETURN : VK_SPACE;
    KeyDown(vk, 0);
    return Format(L"sel=%d", sel_);
  }
  if (op == L"compare") return CompareRemote(arg);
  if (op == L"submodules" || op == L"submodule") return SubmoduleRemote(op, arg);
  if (op == L"fetchprune") return FetchPrune(), L"ok";
  if (op == L"remotes") {  // what the remote items of the commit menu are built from
    if (!state_ || !IEq(rinfo_.top, state_->top)) return L"unknown";
    wstring s = L"remotes=";
    for (auto& r : rinfo_.remotes) s += r + L" ";
    std::vector<wstring> v;
    for (auto& [b, u] : rinfo_.upstream) v.push_back(b + L"->" + u);
    std::sort(v.begin(), v.end());
    s += L"\nupstreams=";
    for (auto& x : v) s += x + L" ";
    v.assign(rinfo_.defaults.begin(), rinfo_.defaults.end());
    std::sort(v.begin(), v.end());
    s += L"\ndefaults=";
    for (auto& x : v) s += x + L" ";
    v.assign(rinfo_.tracking.begin(), rinfo_.tracking.end());
    std::sort(v.begin(), v.end());
    s += L"\ntracking=";
    for (auto& x : v) s += x + L" ";
    return s + Format(L"\nbusy=%d", (int)busy_);
  }
  if (op == L"allbranches") {
    if (!arg.empty()) SetAllBranches(_wtoi(arg.c_str()) != 0);
    return allBranches_ ? L"all" : L"current";
  }
  if (op == L"limit") {  // limit <n>: how many commits the history loads (as "load more" does)
    logLimit_ = std::max(1, _wtoi(arg.c_str()));
    LoadLog();
    return L"ok";
  }
  if (op == L"op") {  // the operation git stopped in the middle of: none | merge | cherry-pick | revert | rebase
    if (!state_ || !state_->repo) return L"none";
    wstring s = git::OpId(state_->op);
    if (state_->op != git::Op::None) s += L" " + state_->opHead + Format(L" banner=%d", (int)BannerH());
    if (!state_->opSplit.empty()) s += L" split=" + state_->opSplit.substr(0, 7);
    return s;
  }
  if (op == L"message") {  // message [text]: the commit message box (\n for a line break)
    if (!msg_) return L"error: no message box";
    if (!arg.empty()) {
      wstring v;
      for (size_t i = 0; i < arg.size(); i++)
        if (arg[i] == L'\\' && i + 1 < arg.size() && arg[i + 1] == L'n') v += L"\r\n", i++;
        else v += arg[i];
      msg_->SetText(v);
    }
    return msg_->Text();
  }
  if (op == L"commitbox") return Commit(), L"ok";
  if (op == L"commitmenu") {  // the commit button's drop-down, as OpenCommitMenu shows it
    wstring s = Format(L"busy=%d pending=%d\n", (int)busy_, (int)amendPending_);
    for (auto& it : CommitOptions()) {
      if (it.text.empty()) s += L"--------\n";
      else s += Format(L"%u %s | %s%s%s\n", it.id, it.key.c_str(), it.text.c_str(), it.enabled ? L"" : L" [grayed]", it.checked ? L" [checked]" : L"");
    }
    for (auto& ch : s)
      if (ch == L'\t') ch = L' ';
    return s;
  }
  if (op == L"commitwith" || op == L"commitopt") {
    // commitwith <key>: a commit item of the drop-down; commitopt <key> [on|off]: a toggle (no argument: its state)
    auto a = Split(Trim(arg), L' ');
    wstring key = a.empty() ? L"" : a[0];
    for (auto& it : CommitOptions()) {
      if (it.text.empty() || it.key != key) continue;
      bool toggle = key == L"signoff" || key == L"noverify";
      if (toggle != (op == L"commitopt")) return L"error: use " + wstring(toggle ? L"commitopt" : L"commitwith") + L" for " + key;
      if (toggle) {
        if (a.size() > 1 && (a[1] == L"on") != it.checked) RunCommitOption(it.id);
        bool on = false;
        for (auto& now : CommitOptions())
          if (now.key == key) on = now.checked;
        return key + (on ? L" on" : L" off");
      }
      if (!it.enabled) return L"error: disabled: " + it.text;
      RunCommitOption(it.id);
      return L"ok";
    }
    return L"error: commitwith commit|commitpush|amend|amendnoedit | commitopt signoff|noverify [on|off]";
  }
  if (op == L"continue") return ContinueOperation(), L"ok";
  if (op == L"abort") return AbortOperation(), L"ok";
  if (op == L"menu" || op == L"commit") {
    // menu <row>: the commit row's context menu ("id key | text [grayed]"); commit <row> <action> [text]: runs a
    // menu item by key ("checkout-branch main", "reset hard"; "branch"/"tag" take the name instead of asking)
    size_t sp = arg.find(L' ');
    int r = _wtoi(arg.substr(0, sp).c_str());
    wstring rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
    if (r < 0 || r >= (int)rows_.size() || (rows_[r].kind != kCommit && rows_[r].kind != kCommitFile && rows_[r].kind != kCommitFolder))
      return L"error: not a commit row";
    auto items = CommitMenu(r);
    if (op == L"menu") {
      wstring s;
      std::function<void(const std::vector<MenuItem>&, int)> dump = [&](const std::vector<MenuItem>& v, int depth) {
        for (auto& it : v) {
          s += wstring(depth * 2, L' ');
          if (it.text.empty()) s += L"--------\n";
          else s += Format(L"%u %s | %s%s%s%s\n", it.id, it.key.c_str(), it.text.c_str(), it.enabled ? L"" : L" [grayed]",
                           it.checked ? L" [checked]" : L"", it.sub.empty() ? L"" : L" [>]");
          dump(it.sub, depth + 1);
        }
      };
      dump(items, 0);
      return s;
    }
    const MenuItem* found = nullptr;
    wstring text;
    std::function<void(const std::vector<MenuItem>&)> find = [&](const std::vector<MenuItem>& v) {
      for (auto& it : v) {
        if (found) return;
        if (it.sub.empty() && !it.key.empty() && it.key == rest) found = &it;
        else if (it.sub.empty() &&
                 (it.key == L"branch" || it.key == L"tag" || it.key == L"reword" || it.key == L"squash" || it.key == L"moveup" ||
                  it.key == L"movedown") &&
                 IStarts(rest, it.key + L" ")) {
          found = &it;
          text = Trim(rest.substr(it.key.size()));
          // reword: "\n" for a line break, "\uXXXX" for any character, "\\" for a backslash
          if (it.key == L"reword") {
            wstring u;
            for (size_t i = 0; i < text.size(); i++) {
              if (text[i] != L'\\' || i + 1 >= text.size()) {
                u += text[i];
                continue;
              }
              wchar_t e = text[++i];
              if (e == L'n') u += L'\n';
              else if (e == L't') u += L'\t';
              else if (e == L'u' && i + 4 < text.size()) {
                u += (wchar_t)wcstoul(text.substr(i + 1, 4).c_str(), nullptr, 16);
                i += 4;
              } else u += e;
            }
            text = u;
          }
        }
        find(it.sub);
      }
    };
    find(items);
    if (!found) return L"error: the menu has no item \"" + rest + L"\"";
    if (!found->enabled) return L"error: disabled: " + found->text;
    if (IStarts(found->key, L"copy")) return L"error: clipboard items are not run by the test hook";
    UINT id = found->id;
    const Row row = rows_[r];
    const LogCommit c = log_[row.change];  // a copy: the action may reload the history
    if (id == 1) OpenCommitFile(c, c.files[row.file]);
    else if (id == 2) g_wb->OpenFile(PathJoin(state_->top, c.files[row.file].path));
    else if (id == 8) RevealInExplorer(PathJoin(state_->top, row.folder));
    else RunCommitCommand(c, id, text);
    return L"ok";
  }
  return L"error: view scm state | graph | allbranches [0|1] | limit <n> | open <row> | stage <row> | unstage <row> | op | continue | abort | remotes | fetchprune"
         L" | search <text>|searchstate|searchopt case|regex on|off|searchstop|searchdelay <ms>|searchclose|searchkey enter|esc"
         L" | submodules | submodule init|update|sync|status|cancel|open [path]"
         L" | message [text] | commitbox | commitmenu | commitwith <key> | commitopt <key> [on|off]"
         L" | menu <row> | commit <row> <action> [text] | compare <ref>|ref <ref>|off|state|mode worktree|committed|open <row>|menu <row>|do <row> <key>|pick|more";
}

void ScmView::OpenRow(int r, bool pin) {
  const Row row = rows_[r];  // copy: toggling a commit rebuilds rows_
  if (row.kind == kCommit) return ToggleCommit(row.change);
  if (row.kind == kCommitFile) return OpenCommitFile(log_[row.change], log_[row.change].files[row.file]);
  if (row.kind == kMore) {
    logLimit_ += 200;
    return LoadLog();
  }
  if (row.kind == kCompareFile) return OpenCompareFile(cmp_.files[row.change], pin);
  if (row.kind == kCompareMore) {
    cmpCap_ += 2000;
    BuildRows();
    return Invalidate();
  }
  if (row.kind != kChange) return;
  const git::Change& ch = RS(row).changes[row.change];
  if (ch.sub) return OpenSubmoduleChange(row);  // (a folder: the commits it moved by, not a file diff)
  if (row.group == 0 || (row.group == 2 && ch.x == L'?') || ch.y == L'D' && row.group == 2) {
    if (ch.y == L'D' || ch.x == L'D' || (row.group == 0 && IsImagePath(ch.path)))  // (no markers in a picture: ours and theirs)
      g_wb->OpenDiff(ch.path, row.group == 1);
    else g_wb->OpenFile(ch.path, -1, -1, -1, pin);
    return;
  }
  g_wb->OpenDiff(ch.path, row.group == 1);
}

// Conflicted files that still hold conflict markers on disk (what git would take), and those with edits in the
// editor that were not saved to disk (file names).
static void ConflictProblems(const std::vector<wstring>& paths, std::vector<wstring>& marked, std::vector<wstring>& unsaved) {
  for (auto& p : paths) {
    if (DocPtr d = g_wb->FindDoc(p); d && d->dirty) {
      unsaved.push_back(PathName(p));
      continue;
    }
    string raw;
    if (ReadAll(p, raw, 16u << 20) && conflict::MayContain(raw) && !conflict::Scan(raw, 1).empty()) marked.push_back(PathName(p));
  }
}

// Staging a file that is in a merge conflict tells git the conflict is resolved. When the file on disk (what
// git takes) still holds conflict markers, or the editor has changes that were not saved to it, that is almost
// always a slip: ask first. `paths`: the conflicted files about to be staged. Runs a dialog (a message loop).
static bool ConfirmStageConflicts(const std::vector<wstring>& paths) {
  std::vector<wstring> marked, unsaved;
  ConflictProblems(paths, marked, unsaved);
  if (marked.empty() && unsaved.empty()) return true;
  auto list = [](const std::vector<wstring>& v) {
    wstring s;
    for (size_t i = 0; i < v.size() && i < 8; i++) s += L"\n    " + v[i];
    if (v.size() > 8) s += Format(L"\n    … 共 %d 个", (int)v.size());
    return s;
  };
  wstring q;
  if (!marked.empty()) q += L"以下文件仍包含合并冲突标记 (<<<<<<<)：" + list(marked);
  if (!unsaved.empty()) q += wstring(q.empty() ? L"" : L"\n\n") + L"以下文件在编辑器中有未保存的更改，暂存的是磁盘上的版本：" + list(unsaved);
  q += L"\n\n仍要把它们标记为已解决并暂存吗？";
  return g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) == IDOK;
}

void ScmView::DoAction(int r, int a) {
  const Row row = rows_[r];  // copy: the action may rebuild rows_
  std::vector<wchar_t> icons;
  RowActions(row, icons);
  if (a < 0 || a >= (int)icons.size()) return;
  if (row.kind == kHistory) {
    if (icons[a] == ic::Filter) SetAllBranches(!allBranches_);
    else if (icons[a] == ic::Search) OpenSearch();
    else if (icons[a] == ic::Close) CloseSearch(true);
    else git::Refresh(g_wb->root);
    return;
  }
  if (row.kind == kCommit) return OpenCommit(log_[row.change]);
  if (row.kind == kCompare) return icons[a] == ic::Close ? CloseCompare() : SetCompareMode(!cmp_.committed);
  if (row.kind == kCompareFile) return RunCompareItem(r, icons[a] == ic::Check ? 5 : 2);  // viewed / open the file
  if (row.kind >= kCompare) return;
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
  if (g == kIconInit) {  // uninitialized submodules: this one (kSubInit) or all of the repository (the group)
    wstring path = row.kind == kSubInit ? RS(row).submodules[row.change].path : wstring();
    if (Multi() && !IEq(RS(row).top, state_->top)) SelectRepo(row.repo);  // (the group: all of that repository)
    return SubmoduleUpdate(true, path);
  }
  auto items = ItemsOf(row);
  if (items.empty()) return;
  if (g == kIconSubRepo) return OpenSubmoduleRepo(items[0]->path);
  if (g == ic::GoToFile) {
    g_wb->OpenFile(items[0]->path);
    return;
  }
  if (g == ic::Discard) return Discard(items);
  const wstring top = RS(row).top;
  wstring paths;
  std::vector<wstring> conflicted;
  for (auto* c : items) {
    paths += L" " + QuoteArg(PathRel(c->path, top));
    if (!c->orig.empty() && g == ic::Remove) paths += L" " + QuoteArg(PathRel(c->orig, top));
    if (c->Conflict()) conflicted.push_back(c->path);
  }
  // `items` point into the repository state, which a refresh may replace while the question is open: only the
  // strings collected above are used from here on
  if (g == ic::Add && !ConfirmStageConflicts(conflicted)) return;
  if (g == ic::Add) RunGit(L"add -A --" + paths, L"", nullptr, top);
  else if (g == ic::Remove) RunGit(L"reset -q --" + paths, L"", nullptr, top);
}

// What a discard overwrites: the tracked files that are there, how many are larger than local history keeps, how many
// of the first 200 are binary (any thread)
struct ScmView::DiscardLook {
  std::vector<wstring> paths;  // the tracked files (an untracked one goes to the Recycle Bin whole)
  int histKB = 0, overwritten = 0, big = 0, binary = 0, sniffed = 0;
  void Run() {
    for (auto& p : paths) {
      WIN32_FILE_ATTRIBUTE_DATA fa;
      if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa) || (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        continue;  // (a deleted file is only brought back)
      overwritten++;
      if (((uint64_t)fa.nFileSizeHigh << 32 | fa.nFileSizeLow) > (uint64_t)histKB * 1024) {
        big++;
        continue;
      }
      if (sniffed >= 200) continue;
      sniffed++;
      string head;
      if (ReadAll(p, head, 8000) && LooksBinary(head.data(), head.size())) binary++;
    }
  }
};

void ScmView::Discard(const std::vector<const git::Change*>& all) {
  if (all.empty()) return;
  git::StatePtr owner = OwnerOf(all[0]);
  const wstring top = owner ? owner->top : state_->top;
  // submodules: their recorded commit checked out, asked separately (copies: the state may be replaced meanwhile)
  std::vector<const git::Change*> items;
  std::vector<git::Change> subs;
  for (auto* c : all)
    if (c->sub) subs.push_back(*c);
    else items.push_back(c);
  if (items.empty()) return (void)DiscardSubmodules(subs, top);
  std::vector<wstring> untracked, tracked;
  for (auto* c : items) {
    if (c->x == L'?') untracked.push_back(c->path);
    else tracked.push_back(PathRel(c->path, top));
  }
  wstring q = items.size() == 1 ? L"确定要放弃对 \"" + PathName(items[0]->path) + L"\" 的更改吗？"
                                : Format(L"确定要放弃 %d 个文件中的更改吗？", (int)items.size());
  // what is lost: local history keeps the content of text files up to [history] maxFileKB before they are overwritten
  // (lhist::Keep below; any file, also outside the open folder, but only while a folder is open and history is on)
  // binary: the same test as local history's (the first 8000 bytes), for the first 200 files (not known beyond)
  auto look = std::make_shared<DiscardLook>();
  look->histKB = std::clamp(settings::GetInt(L"history", L"maxFileKB", 4096), 1, 65536);
  for (auto* c : items)
    if (c->x != L'?') look->paths.push_back(c->path);
  std::vector<wstring> files;  // (the state may be replaced while the question is open: strings from here on)
  for (auto* c : items) files.push_back(c->path);
  // a repository on a network path: the files are looked at on a worker (the share may be slow), and the question
  // comes when that is done (正在检查… meanwhile; a newer discard drops this one)
  if (IsNetworkPath(top)) {
    uint64_t gen = ++discardGen_;
    wstring root = g_wb->root;
    auto late = std::make_shared<bool>(false);
    *late = RunSoon([look, top] {
      netio::TestDelay(top);
      look->Run();
    }, [look, gen, root, late, q, files, untracked, tracked, top, subs] {
      ScmView* v = g_wb ? g_wb->scm : nullptr;
      if (!v || v->discardGen_ != gen || !IEq(g_wb->root, root)) return;  // (a newer one, or another folder now)
      v->DiscardAsk(q, *look, files, untracked, tracked, top, subs);
    }, [] { TellNoMemory(L"没有放弃更改"); }, 150);
    if (*late) g_wb->Notify(L"正在检查要放弃的文件（网络位置）…");
    return;
  }
  look->Run();
  DiscardAsk(q, *look, files, untracked, tracked, top, subs);
}

// The question (what local history keeps: `look`, what the files were found to be), then the discard itself
void ScmView::DiscardAsk(wstring q, const DiscardLook& look, std::vector<wstring> files, std::vector<wstring> untracked,
                         std::vector<wstring> tracked, const wstring& top, std::vector<git::Change> subs) {
  int histKB = look.histKB, overwritten = look.overwritten, big = look.big, binary = look.binary;
  bool unsniffed = overwritten - big > look.sniffed;
  if (overwritten) {
    if (lhist::Enabled() && !g_wb->root.empty()) {
      wstring limit = histKB % 1024 == 0 ? Format(L"%d MB", histKB / 1024) : Format(L"%d KB", histKB);
      if (big + binary == overwritten) {  // nothing will be kept
        q += overwritten == 1 ? (big ? Format(L"\n\n该文件大于 %s，不会保存到本地历史。", limit.c_str())
                                     : wstring(L"\n\n二进制文件不会保存到本地历史。"))
                              : wstring(L"\n\n这些文件是二进制文件或大于 ") + limit + L"，不会保存到本地历史。";
        q += L"此操作不可撤销。";
      } else {
        q += L"\n\n放弃前的内容会先保存到本地历史，可以找回：在资源管理器中右键文件 → 查看本地历史。";
        if (big || binary)
          q += Format(L"\n其中 %d 个文件%s，不会保存到本地历史，对它们的更改无法找回。", big + binary,
                      big && binary ? (L"是二进制文件或大于 " + limit).c_str()
                      : big         ? (L"大于 " + limit).c_str()
                                    : L"是二进制文件");
        else if (unsniffed) q += L"\n(二进制文件和大于 " + limit + L" 的文件除外。)";
      }
    } else q += L"\n\n此操作不可撤销。(本地历史已关闭，放弃前的内容不会保存。)";
  }
  if (!untracked.empty()) q += Format(L"\n\n%d 个未跟踪的文件将被移到回收站。", (int)untracked.size());
  if (!subs.empty()) q += Format(L"\n\n另有 %d 个子模块，随后单独确认。", (int)subs.size());
  if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;
  // Off the UI thread (many files, each read whole): local history keeps what is discarded, written to its store before
  // anything is overwritten or removed; untracked files go to the Recycle Bin, and stay where it cannot take them.
  busy_ = true;
  Invalidate();
  // (no memory to keep one of them: std::bad_alloc from Keep ends it here, with nothing overwritten)
  auto stayed = std::make_shared<std::vector<wstring>>();
  StartJob([files = std::move(files), untracked = std::move(untracked), stayed] {
    bool slow = false;  // the store is held up (another window, a prune): the rest is only queued, not waited for
    for (auto& f : files) {
      if (slow) {
        lhist::SnapshotDisk(f, "prediscard");
        continue;
      }
      uint64_t t = GetTickCount64();
      lhist::Keep(f, "prediscard");
      slow = GetTickCount64() - t > 3000;
    }
    for (auto& p : untracked)
      if (!MoveToRecycleBin(p) && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) stayed->push_back(p);
  }, [stayed, tracked = std::move(tracked), top, subs = std::move(subs)] {
    ScmView* v = g_wb ? g_wb->scm : nullptr;
    if (!v) return;
    v->busy_ = false;
    v->Invalidate();
    if (!stayed->empty())
      g_wb->Notify((stayed->size() == 1 ? L"\"" + PathName((*stayed)[0]) + L"\" 无法移到回收站"
                                        : Format(L"%d 个未跟踪的文件无法移到回收站", (int)stayed->size())) +
                       L" (该位置可能不支持回收站)，已保留，未删除。",
                   2);
    if (!tracked.empty()) {
      wstring args = L"checkout --";
      for (auto& p : tracked) args += L" " + QuoteArg(p);
      v->RunGit(args, L"", [](bool) {
        for (auto& d : g_wb->Docs()) g_wb->ReloadIfChanged(d.get());
      }, top);
    } else git::Refresh(g_wb->root);
    if (!subs.empty()) v->DiscardSubmodules(subs, top);
  }, [untracked = !untracked.empty()] {
    if (ScmView* v = g_wb ? g_wb->scm : nullptr) v->busy_ = false, v->Invalidate();
    TellNoMemory(untracked ? L"没有放弃对已跟踪文件的更改，未跟踪的文件可能已有一部分移到回收站" : L"没有放弃更改");
    git::Refresh(g_wb->root);
  });
}

void ScmView::StageAll(bool stage) {
  if (!state_ || !state_->repo) return;
  const wstring top = state_->top;
  if (stage) {
    std::vector<wstring> conflicted;
    for (auto& c : state_->changes)
      if (c.Conflict()) conflicted.push_back(c.path);
    if (!ConfirmStageConflicts(conflicted)) return;
  }
  RunGit(stage ? L"add -A" : L"reset -q", L"", nullptr, top);
}

namespace {
// Why a network operation (push, fetch, ls-remote) failed, in plain words; "" when git's own message has to do.
wstring RemoteReason(const wstring& out, const wstring& remote) {
  wstring l = Lower(out), rn = remote.empty() ? wstring(L"远程") : L"远程 " + remote;  // "远程 origin"
  wstring rs = rn + (remote.empty() ? L"" : L" ");  // before a Chinese word
  auto has = [&](const wchar_t* t) { return l.find(t) != wstring::npos; };
  if (has(L"host key verification failed"))
    return L"SSH 主机密钥尚未确认：后台运行的 git 无法询问是否信任" + rs + L"的主机。\n请在终端中对它推送或抓取一次并确认主机密钥，然后再试。";
  if (has(L"authentication failed") || has(L"could not read username") || has(L"could not read password") ||
      has(L"terminal prompts disabled") || has(L"permission denied (publickey") || has(L"invalid username or password") ||
      has(L"returned error: 401") || has(L"returned error: 403") || has(L"access denied") || has(L"bad credentials"))
    return L"认证失败：Glance 在后台运行 git，无法弹出输入用户名或密码的提示。\n请先在终端中手动推送或抓取一次，让 Git (凭据管理器 / SSH 密钥) 保存" + rs +
           L"的凭据，然后再试。远程上没有任何更改。";
  if (has(L"transport 'file' not allowed"))
    return L"子模块的 URL 是本地路径，而 Git 默认不允许为子模块从本地路径 (file 协议) 克隆或抓取。\n如果信任这个本地仓库，可在终端中运行 "
           L"git config --global protocol.file.allow always (或只对本仓库设置)，然后再试。";
  if (has(L"stale info"))
    return L"远程分支在你上次抓取之后又有了新的提交。为了不覆盖你没有看到的提交，强制推送已被取消，远程上没有任何更改。\n请先抓取并查看这些提交，再决定如何处理。";
  if (has(L"[rejected]") && (has(L"non-fast-forward") || has(L"fetch first")))
    return L"远程分支上有本地分支没有的提交 (可能是其他人推送的)，git 拒绝了推送，远程上没有任何更改。\n请先拉取并合并 (或变基) 这些提交，然后再推送。";
  if (has(L"[rejected]") && has(L"already exists"))
    return rn + L" 上已有同名标签，而且指向不同的提交。推送被拒绝，远程上的标签没有被覆盖。";
  if (has(L"remote ref does not exist"))
    return rn + L" 上已经没有它了 (可能已被其他人删除)。\n可以使用“抓取并清理已删除的远程分支”更新本地的远程分支列表。";
  if (has(L"[remote rejected]") || has(L"pre-receive hook declined") || has(L"protected branch"))
    return L"远程服务器拒绝了此操作 (可能是受保护的分支或服务器端的规则)，远程上没有任何更改。";
  if (has(L"could not resolve host") || has(L"does not appear to be a git repository") ||
      has(L"could not read from remote repository") || has(L"unable to access") || has(L"connection refused") ||
      has(L"timed out") || has(L"failed to connect") || has(L"no such remote"))
    return L"无法连接到" + rn + L"：地址不存在、网络不通，或没有访问权限。远程上没有任何更改。";
  return L"";
}

// Network git calls may take a while (large pushes): a longer limit than local ones.
ProcResult GitNet(const wstring& top, const wstring& args) { return RunCapture(GitCmd(args), top, nullptr, true, 10 * 60 * 1000); }

// a deletion the remote accepted although there was nothing to delete (local and some servers just warn)
bool NoSuchRef(const ProcResult& r) { return r.err.find("non-existent ref") != string::npos; }

bool UpToDate(const ProcResult& r) {
  return r.err.find("Everything up-to-date") != string::npos || r.err.find("[up to date]") != string::npos ||
         r.out.find("Everything up-to-date") != string::npos;
}
}  // namespace

void ScmView::RunGit(const wstring& args, const wstring& progress, std::function<void(bool)> then, const wstring& in) {
  wstring cwd = !in.empty() ? in : state_ && state_->repo ? state_->top : g_wb->root;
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
      wstring verb = Split(args, L' ')[0];
      // credentials / an unreachable remote: in plain words (hidden git cannot ask for a password)
      if (verb == L"push" || verb == L"pull" || verb == L"fetch")
        if (wstring why = RemoteReason(err, L""); !why.empty()) {
          for (auto& ch : why)
            if (ch == L'\n') ch = L' ';
          err = why;
        }
      g_wb->Notify(L"git " + verb + L" 失败: " + err, 2);
    }
    if (then) then(r.ok());
    git::Refresh(g_wb->root);
  });
}

void ScmView::Commit() { CommitWith(kCommitPlain); }  // (commit options: at the end of the file)

void ScmView::Pull() {
  // with submodules: afterwards, offer to check out the commits the pull made them point to
  if (state_ && state_->repo && !state_->submodules.empty()) return PullWithSubmodules();
  RunGit(L"pull", L"正在拉取...");
}
void ScmView::Fetch() { RunGit(L"fetch --prune", L"正在抓取..."); }

void ScmView::Push() {
  if (!state_ || !state_->repo) return;
  if (state_->upstream.empty() && !state_->detached) {
    // no upstream yet: published to origin (or the only remote, or the one picked) and tracked from then on
    wstring branch = state_->branch, top = state_->top;
    WithRemote(L"", L"选择要发布分支 " + branch + L" 的远程", [this, branch, top](const wstring& remote) {
      RunGit(L"push -u " + QuoteArg(remote) + L" " + QuoteArg(branch), L"正在推送...", [](bool ok) {
        if (ok) g_wb->Notify(L"已推送并设置上游分支");
      }, top);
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
             if (TellNoMemory(r, L"无法读取分支")) return;
             std::vector<PickItem> items;
             PickItem nb;
             nb.label = L"创建新分支...";
             nb.icon = ic::Add;
             nb.accept = [this] { CreateBranchAt(L"", L""); };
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

namespace {
// Files the operation rewrote are reloaded right away rather than when the watcher gets to them.
void ReloadOpenDocs() {
  std::vector<DocPtr> docs = g_wb->Docs();  // a copy: ReloadIfChanged can ask, and documents open meanwhile
  for (auto& d : docs) g_wb->ReloadIfChanged(d.get());
}
}  // namespace

// Local branches other than the current one, most recently committed first.
void ScmView::PickLocalBranch(const wstring& placeholder, std::function<void(const wstring&)> pick) {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  wstring current = state_->detached ? L"" : state_->branch;
  GitAsync(state_->top, L"for-each-ref --sort=-committerdate --format=%(refname:short)%09%(committerdate:relative)%09%(subject) refs/heads",
           [placeholder, pick, current](ProcResult r) {
             if (TellNoMemory(r, L"无法读取分支")) return;
             std::vector<PickItem> items;
             for (auto& line : Split(Widen(r.out), L'\n')) {
               auto f = Split(line, L'\t');
               if (f.empty() || f[0].empty() || f[0] == current) continue;
               PickItem it;
               it.icon = ic::Branch;
               it.label = f[0];
               it.desc = f.size() > 1 ? f[1] : L"";
               it.detail = f.size() > 2 ? f[2] : L"";
               wstring name = f[0];
               it.accept = [pick, name] { pick(name); };
               items.push_back(std::move(it));
             }
             if (items.empty()) return g_wb->Notify(L"没有其他本地分支。", 1);
             g_wb->quick->OpenList(placeholder, std::move(items));
           });
}

void ScmView::DeleteBranch() {
  PickLocalBranch(L"选择要删除的本地分支", [this](const wstring& name) { DeleteLocalBranch(name); });
}

void ScmView::DeleteLocalBranch(const wstring& name) {
  if (g_wb->Ask(L"删除本地分支 \"" + name + L"\"？", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
  wstring cwd = state_ && state_->repo ? state_->top : g_wb->root;
  GitAsync(cwd, L"branch -d " + QuoteArg(name), [this, name, cwd](ProcResult r) {
    if (r.ok()) {
      g_wb->Notify(L"已删除分支 " + name);
    } else if (Widen(r.err).find(L"not fully merged") != wstring::npos) {
      // git refuses when commits would be lost: say so and let the user insist
      if (g_wb->Ask(L"分支 \"" + name + L"\" 上有尚未合并的提交，删除后这些提交将难以找回。\n\n仍要强制删除吗？",
                    MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK)
        return;
      GitAsync(cwd, L"branch -D " + QuoteArg(name), [name](ProcResult f) {
        if (f.ok()) g_wb->Notify(L"已强制删除分支 " + name);
        else g_wb->Notify(L"删除分支失败: " + Trim(Widen(f.err)).substr(0, 600), 2);
        git::Refresh(g_wb->root);
      });
    } else {
      g_wb->Notify(L"删除分支失败: " + Trim(Widen(r.err)).substr(0, 600), 2);
    }
    git::Refresh(g_wb->root);
  });
}

void ScmView::MergeBranch() {
  PickLocalBranch(L"选择要合并到当前分支的分支", [this](const wstring& name) { MergeRef(name, false); });
}

void ScmView::MergeRef(const wstring& name, bool confirm) {
  if (!state_ || !state_->repo) return;
  if (confirm && g_wb->Ask(L"将“" + name + L"”合并到当前分支 " + CurrentName() + L"？", MB_OKCANCEL | MB_ICONQUESTION) != IDOK)
    return;
  g_wb->Notify(L"正在合并 " + name + L"...");
  wstring top = state_->top;
  Background([top, name] { return Git(top, L"merge --no-edit " + QuoteArg(name)); }, [this, name](const ProcResult& r) {
    wstring out = Widen(r.out + r.err);
    if (r.ok()) g_wb->Notify(out.find(L"Already up to date") != wstring::npos ? L"已是最新，无需合并。" : L"已合并 " + name);
    else if (out.find(L"CONFLICT") != wstring::npos)
      g_wb->Notify(L"合并出现冲突：在“合并冲突”中解决各个文件后点击“继续”，或点击“中止”放弃合并。", 1);
    else ReportFailure(L"合并 " + name + L" 失败", r);
  });
}

void ScmView::Stash() {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  bool any = false;
  for (auto& c : state_->changes)
    if (c.x != L'!') any = true;
  if (!any) return g_wb->Notify(L"没有可储藏的更改。", 1);
  wstring msg;
  if (!g_wb->Prompt(L"储藏更改", L"说明 (可留空)，未跟踪的文件也会一并储藏:", msg)) return;
  msg = Trim(msg);
  RunGit(L"stash push --include-untracked" + (msg.empty() ? wstring() : L" -m " + QuoteArg(msg)), L"", [](bool ok) {
    if (ok) g_wb->Notify(L"已储藏更改，工作区恢复到上次提交的状态。");
    ReloadOpenDocs();
  });
}

void ScmView::PickStash(int mode) {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  wstring top = state_->top;
  GitAsync(top, L"stash list --format=%gd%x09%cr%x09%gs%x09%H", [this, top, mode](ProcResult r) {
    if (TellNoMemory(r, L"无法读取储藏列表")) return;
    std::vector<PickItem> items;
    for (auto& line : Split(Widen(r.out), L'\n')) {
      auto f = Split(line, L'\t');
      if (f.size() < 3 || f[0].empty()) continue;
      PickItem it;
      it.icon = ic::GitCommit;
      it.label = f[2];
      it.desc = f[0];
      it.detail = f[1];
      wstring ref = f[0], what = f[2], hash = f.size() > 3 ? Trim(f[3]) : L"";
      it.accept = [this, top, ref, what, mode, hash] {
        if (mode == 2 && g_wb->Ask(L"删除储藏 \"" + what + L"\"？此操作无法撤销。", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK)
          return;
        const wchar_t* verb = mode == 0 ? L"pop" : mode == 1 ? L"apply" : L"drop";
        busy_ = true;
        Invalidate();
        auto done = [this, mode](ProcResult s) {
          busy_ = false;
          Invalidate();
          wstring out = Widen(s.out + s.err);
          if (s.ok()) g_wb->Notify(mode == 0 ? L"已恢复储藏的更改并删除该储藏。" : mode == 1 ? L"已应用储藏的更改 (储藏仍保留)。" : L"已删除储藏。");
          else if (out.find(L"CONFLICT") != wstring::npos)
            g_wb->Notify(L"恢复储藏时出现冲突：储藏仍保留，请在\"合并冲突\"中解决冲突。", 1);
          else if (s.code == kProcNoMemory) ReportFailure(L"储藏操作没有完成", s);
          else g_wb->Notify(L"储藏操作失败: " + Trim(out).substr(0, 600), 2);
          ReloadOpenDocs();
          git::Refresh(g_wb->root);
        };
        wstring cmd = wstring(L"stash ") + verb + L" ";
        // stash@{n} is a position: a stash made or dropped since the list was shown shifts it
        GitAsync(top, L"rev-parse --verify --quiet " + QuoteArg(ref), [this, top, cmd, ref, hash, mode, done](ProcResult v) {
          if (!hash.empty() && Trim(Widen(v.out)) != hash) {
            busy_ = false;
            Invalidate();
            if (TellNoMemory(v, L"储藏操作没有完成")) return;
            return g_wb->Notify(L"储藏列表已经变化，请重新选择。", 1);
          }
          if (mode == 2) return GitAsync(top, cmd + QuoteArg(ref), done);
          // --index also restores what was staged. It refuses (changing nothing) when the index cannot be
          // restored as it was; then the changes come back unstaged, like plain "git stash pop".
          GitAsync(top, cmd + L"--index " + QuoteArg(ref), [top, cmd, ref, done](ProcResult s) {
            // (without memory: it may have been done all the same, and a second one would take the next stash)
            if (s.ok() || s.code == kProcNoMemory || (s.out + s.err).find("CONFLICT") != string::npos) return done(std::move(s));
            GitAsync(top, cmd + QuoteArg(ref), done);
          });
        });
      };
      items.push_back(std::move(it));
    }
    if (items.empty()) return g_wb->Notify(L"没有储藏。", 1);

    g_wb->quick->OpenList(mode == 0 ? L"选择要恢复 (弹出) 的储藏" : mode == 1 ? L"选择要应用的储藏" : L"选择要删除的储藏", std::move(items));
  });
}

void ScmView::UndoLastCommit() {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  wstring top = state_->top;
  // subject, number of parents, and whether the commit is already on the upstream branch
  GitAsync(top, L"log -1 --format=%s%x09%p%x09%H", [this, top](ProcResult r) {
    if (TellNoMemory(r, L"无法读取上次提交")) return;
    auto f = Split(Trim(Widen(r.out)), L'\t');
    if (!r.ok() || f.empty()) return g_wb->Notify(L"还没有任何提交。", 1);
    if (f.size() < 2 || Trim(f[1]).empty()) return g_wb->Notify(L"这是仓库的第一个提交，无法撤销。", 1);
    if (Trim(f[1]).find(L' ') != wstring::npos) return g_wb->Notify(L"上次提交是合并提交，请在终端中处理。", 1);
    if (f.size() < 3 || Trim(f[2]).empty()) return g_wb->Notify(L"无法读取上次提交。", 2);
    wstring subject = f[0], hash = Trim(f[2]);
    GitAsync(top, L"branch -r --contains " + hash, [this, top, subject, hash](ProcResult c) {
      if (TellNoMemory(c, L"无法确认上次提交是否已推送")) return;
      bool pushed = c.ok() && !Trim(Widen(c.out)).empty();
      wstring q = L"撤销上次提交 \"" + subject + L"\"？\n\n提交中的更改会保留在暂存区，不会丢失。";
      if (pushed) q += L"\n\n注意：该提交已推送到远程，撤销后本地分支将落后于远程。";
      if (g_wb->Ask(q, MB_OKCANCEL | (pushed ? MB_ICONWARNING | MB_DEFBUTTON2 : MB_ICONQUESTION)) != IDOK) return;
      // moves the branch back only if it still points at the commit that was confirmed (the index and the
      // files stay as they are, like reset --soft): a commit made meanwhile is never undone by mistake
      GitAsync(top, L"update-ref -m \"reset: undo last commit\" HEAD " + hash + L"^ " + hash, [this, top, subject](ProcResult s) {
        if (!s.ok()) g_wb->Notify(L"撤销提交失败（分支在此期间可能有了新的提交）: " + Trim(Widen(s.err)).substr(0, 600), 2);
        else {
          // hand the message back for the next attempt, unless one is being written already
          if (state_ && IEq(state_->top, top) && Trim(msg_->Text()).empty()) msg_->SetText(subject);
          g_wb->Notify(L"已撤销上次提交，更改保留在暂存区。");
        }
        git::Refresh(g_wb->root);
      });
    });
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
                   if (TellNoMemory(s, L"无法读取提交")) return;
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
  if (row.group == 5 || (row.kind == kChange && RS(row).changes[row.change].sub)) return SubmoduleRowMenu(r);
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
  wstring path = file ? RS(row).changes[row.change].path : row.kind == kFolder ? PathJoin(RS(row).top, row.folder) : L"";
  const wstring id = RowId(row);
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd <= 0) return;
  // (a refresh while the menu was open rebuilds the rows: the action goes to the row showing the same item)
  if (cmd != 6 && cmd != 7) {
    r = FindRow(id);
    if (r < 0) return g_wb->Notify(L"更改列表在此期间已刷新，该项已不在原处，没有执行任何操作。", 1);
  }
  std::vector<wchar_t> icons;
  if (cmd != 6 && cmd != 7) RowActions(rows_[r], icons);
  auto act = [&](wchar_t g) {
    for (int i = 0; i < (int)icons.size(); i++)
      if (icons[i] == g) return DoAction(r, i);
  };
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

wstring ScmView::RowId(const Row& r) const {
  if (r.kind >= kCompare) {  // the branch comparison: one per view, its files by path
    wstring id = Format(L"c%d|", (int)r.kind) + Lower(cmp_.top) + L"|" + cmp_.ref + L"|";
    if (r.kind == kCompareFile) {
      if (r.change < 0 || r.change >= (int)cmp_.files.size()) return L"";
      id += Lower(cmp_.files[r.change].path);
    } else if (r.kind == kCompareFolder) {
      id += Lower(r.folder);
    }
    return id;
  }
  if (r.repo < 0 || r.repo >= (int)repos_.size() || (r.kind > kRepo && r.kind != kSubInit)) return L"";
  const git::State& s = RS(r);
  wstring id = Format(L"%d|%d|", (int)r.kind, r.group) + Lower(s.top) + L"|";
  if (r.kind == kChange) {
    if (r.change < 0 || r.change >= (int)s.changes.size()) return L"";
    id += Lower(s.changes[r.change].path);
  } else if (r.kind == kSubInit) {
    if (r.change < 0 || r.change >= (int)s.submodules.size()) return L"";
    id += Lower(s.submodules[r.change].path);
  } else if (r.kind == kFolder) {
    id += Lower(r.folder);
  }
  return id;
}

int ScmView::FindRow(const wstring& id) const {
  if (id.empty()) return -1;
  for (int i = 0; i < (int)rows_.size(); i++)
    if (RowId(rows_[i]) == id) return i;
  return -1;
}

void ScmView::MoreMenu(POINT at, bool fromHeader) {
  HMENU m = CreatePopupMenu();
  bool repo = state_ && state_->repo;
  UINT f = repo ? 0 : MF_GRAYED;
  if (repo && state_->op != git::Op::None) {  // the way out of a stopped operation, where it is looked for
    wstring op = git::OpName(state_->op);
    AppendMenuW(m, MF_STRING, 18, (L"继续" + op).c_str());
    AppendMenuW(m, MF_STRING, 19, (L"中止" + op + L"...").c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(m, MF_STRING | f, 1, L"拉取 (Pull)");
  AppendMenuW(m, MF_STRING | f, 2, L"推送 (Push)");
  AppendMenuW(m, MF_STRING | f, 3, L"抓取 (Fetch)");
  AppendMenuW(m, MF_STRING | f, 20, L"抓取并清理已删除的远程分支 (fetch --prune)");
  AppendMenuW(m, MF_STRING | f, 21, L"推送所有标签...");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | f, 4, L"签出分支...");
  AppendMenuW(m, MF_STRING | f, 11, L"合并分支...");
  AppendMenuW(m, MF_STRING | f, 12, L"删除分支...");
  AppendMenuW(m, MF_STRING | f, 5, L"提交历史...");
  AppendMenuW(m, MF_STRING | f, 28, L"搜索提交...");
  AppendMenuW(m, MF_STRING | f, 22, L"比较当前分支与...");
  if (CompareActive()) AppendMenuW(m, MF_STRING, 23, (L"关闭与 " + cmp_.ref + L" 的比较").c_str());
  AppendMenuW(m, MF_STRING | f, 24, L"工作树...");
  AppendMenuW(m, MF_STRING | f, 13, L"撤销上次提交");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  HMENU stash = CreatePopupMenu();
  AppendMenuW(stash, MF_STRING, 14, L"储藏更改...");
  AppendMenuW(stash, MF_STRING, 15, L"恢复储藏 (弹出)...");
  AppendMenuW(stash, MF_STRING, 16, L"应用储藏...");
  AppendMenuW(stash, MF_STRING, 17, L"删除储藏...");
  AppendMenuW(m, MF_POPUP | f, (UINT_PTR)stash, L"储藏");
  HMENU subm = CreatePopupMenu();  // (grayed when the repository declares no submodule)
  UINT sf = repo && !state_->submodules.empty() ? 0 : MF_GRAYED;
  AppendMenuW(subm, MF_STRING | sf, 25, L"初始化并更新子模块");
  AppendMenuW(subm, MF_STRING | sf, 26, L"更新子模块 (签出记录的提交)...");
  AppendMenuW(subm, MF_STRING | sf, 27, L"同步子模块 URL");
  AppendMenuW(m, MF_POPUP | f, (UINT_PTR)subm, L"子模块");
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
    case 11: MergeBranch(); break;
    case 12: DeleteBranch(); break;
    case 13: UndoLastCommit(); break;
    case 14: Stash(); break;
    case 15: PickStash(0); break;
    case 16: PickStash(1); break;
    case 17: PickStash(2); break;
    case 18: ContinueOperation(); break;
    case 19: AbortOperation(); break;
    case 20: FetchPrune(); break;
    case 21: PushAllTags(); break;
    case 22: PickCompare(); break;
    case 23: CloseCompare(); break;
    case 24: worktree::ShowList(); break;
    case 25: SubmoduleUpdate(true); break;
    case 26: SubmoduleUpdate(false); break;
    case 27: SubmoduleSync(); break;
    case 28: OpenSearch(); break;
  }
}

bool ScmView::KeyDown(UINT vk, unsigned mods) {
  if (vk == VK_ESCAPE && srch_) return SearchEscape(), true;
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
        else if (vk == VK_SPACE && rows_[sel_].kind == kCompareFile) RunCompareItem(sel_, 5);  // viewed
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

// ---------------------------------------------------------------- commit actions, in-progress operations
namespace {
// Outcomes the background work reports besides git's own exit codes.
constexpr int kBadName = -1001, kExists = -1002, kMoved = -1003, kEmpty = -1004;

ProcResult Outcome(int code) {
  ProcResult r;
  r.code = code;
  return r;
}

// git's own words for a failure, without its advice ("hint:") lines; a long output is cut.
wstring GitMessage(const ProcResult& r) {
  std::vector<wstring> keep;
  for (auto& line : Split(Widen(r.err.empty() ? r.out : r.err), L'\n')) {
    wstring l = line;
    while (!l.empty() && (l.back() == L'\r' || l.back() == L' ')) l.pop_back();
    if (Trim(l).empty() || IStarts(Trim(l), L"hint:")) continue;
    for (size_t p = l.find(L'\t'); p != wstring::npos; p = l.find(L'\t', p)) l.replace(p, 1, L"    ");
    keep.push_back(std::move(l));
  }
  if (keep.size() > 25) {
    keep.resize(24);
    keep.push_back(L"...");
  }
  wstring s;
  for (auto& l : keep) s += (s.empty() ? L"" : L"\n") + l;
  return s;
}

wstring NameList(const std::vector<wstring>& v) {
  wstring s;
  for (size_t i = 0; i < v.size() && i < 8; i++) s += L"\n    " + v[i];
  if (v.size() > 8) s += Format(L"\n    … 共 %d 个", (int)v.size());
  return s;
}
}  // namespace

void ScmView::ReportFailure(const wstring& what, const ProcResult& r) {
  wstring msg = GitMessage(r);
  if (msg.empty()) msg = Format(L"git 退出码 %d", r.code);
  if (r.code == kProcNoMemory)  // (what git printed was lost, or a later step was not begun)
    return g_wb->Notify(what + L": 内存不足。git 可能已经执行，请以刷新后的状态为准。", 2);
  // the most common refusal, in plain words: nothing happened, the listed files are in the way
  wstring lead;
  if (msg.find(L"would be overwritten") != wstring::npos)
    lead = L"本地的更改会被覆盖，git 已取消操作，没有做任何更改。请先提交或储藏这些更改。\n\n";
  if (lead.empty() && msg.find(L'\n') == wstring::npos) return g_wb->Notify(what + L": " + msg, 2);
  g_wb->Notify(what, 2);  // replaces the progress message
  g_wb->Ask(what + L"。\n\n" + lead + msg, MB_OK | MB_ICONWARNING);
}

void ScmView::ReportRemoteFailure(const wstring& what, const wstring& remote, const ProcResult& r) {
  wstring why = RemoteReason(Widen(r.err + "\n" + r.out), remote);
  if (why.empty()) return ReportFailure(what, r);
  if (what.find(L"子模块") != wstring::npos)  // nothing is sent anywhere by submodule commands: the push wording goes
    for (size_t p; (p = why.find(L"远程上没有任何更改。")) != wstring::npos;) why.erase(p, 10);
  wstring msg = GitMessage(r);
  g_wb->Notify(what, 2);  // replaces the progress message
  g_wb->Ask(what + L"。\n\n" + why + (msg.empty() ? L"" : L"\n\ngit 的输出：\n" + msg), MB_OK | MB_ICONWARNING);
}

void ScmView::Background(std::function<ProcResult()> work, std::function<void(const ProcResult&)> done) {
  busy_ = true;
  Invalidate();
  auto r = std::make_shared<ProcResult>();
  StartJob([work, r] { *r = work(); }, [this, r, done] {
    busy_ = false;
    Invalidate();
    if (done) done(*r);
    ReloadOpenDocs();
    git::Refresh(g_wb->root);
  }, NoMemResult([r] { *r = NoMemoryResult(); }));
}

float ScmView::BannerH() const {
  if (!state_ || !state_->repo || state_->op == git::Op::None) return 0.f;
  return state_->opSplit.empty() ? 34.f : 52.f;  // a split: a second line with what to do
}

int ScmView::HitBanner(float x, float y) const {
  float bh = BannerH();
  if (bh <= 0) return -1;
  float y0 = BannerY(), h0 = bh - 8;
  if (y < y0 || y >= y0 + h0 || x < 8 || x >= W() - 8) return -1;
  if (y >= y0 + 26) return -104;  // the buttons sit on the first line
  float bw = 44, ax = W() - 14 - bw, cx = ax - 4 - bw;
  if (x >= ax && x < ax + bw) return -103;
  if (x >= cx && x < cx + bw) return -102;
  return -104;
}

void ScmView::CheckoutBranch(const wstring& name) {
  if (!state_ || !state_->repo) return;
  wstring top = state_->top;
  g_wb->Notify(L"正在切换到 " + name + L"...");
  Background([top, name] { return Git(top, L"switch " + QuoteArg(name)); }, [this, name](const ProcResult& r) {
    if (r.ok()) g_wb->Notify(L"已切换到分支 " + name);
    else ReportFailure(L"签出分支 " + name + L" 失败", r);
  });
}

void ScmView::TrackRemote(const wstring& remote) {
  if (!state_ || !state_->repo) return;
  wstring top = state_->top, local = remote.substr(remote.find(L'/') + 1);
  g_wb->Notify(L"正在签出 " + remote + L"...");
  Background([top, remote, local] {
    if (Git(top, L"rev-parse --verify --quiet " + QuoteArg(L"refs/heads/" + local)).ok()) return Outcome(kExists);
    return Git(top, L"switch -c " + QuoteArg(local) + L" --track " + QuoteArg(remote));
  }, [this, local, remote](const ProcResult& r) {
    if (r.code == kExists)
      g_wb->Notify(L"本地已有分支 " + local + L" (指向其他提交)，没有做任何更改。可用“签出分支...”切换到它。", 2);
    else if (r.ok()) g_wb->Notify(L"已创建跟踪 " + remote + L" 的本地分支 " + local + L" 并切换到它");
    else ReportFailure(L"签出 " + remote + L" 失败", r);
  });
}

void ScmView::CheckoutDetached(const LogCommit& c) {
  if (!state_ || !state_->repo) return;
  wstring q = L"签出提交 " + c.abbrev + L" “" + c.subject + L"”？\n\n这会进入“分离 HEAD”状态：可以查看和试验，但此时的新提交不属于任何分支，"
              L"切换走之前需要从它新建分支才能保留。";
  if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONINFORMATION) != IDOK) return;
  wstring top = state_->top, hash = c.hash, abbrev = c.abbrev;
  Background([top, hash] { return Git(top, L"switch --detach " + hash); }, [this, abbrev](const ProcResult& r) {
    if (r.ok()) g_wb->Notify(L"已签出提交 " + abbrev + L" (分离 HEAD)");
    else ReportFailure(L"签出提交 " + abbrev + L" 失败", r);
  });
}

void ScmView::CreateBranchAt(const wstring& rev, const wstring& what, wstring name) {
  CreateRefAt(false, rev, what, name, name.empty(), L"");
}

void ScmView::CreateTagAt(const wstring& rev, const wstring& what, wstring name) {
  CreateRefAt(true, rev, what, name, name.empty(), L"");
}

void ScmView::CreateRefAt(bool tag, const wstring& rev, const wstring& what, wstring name, bool prompt, const wstring& problem) {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  const wchar_t* kind = tag ? L"标签" : L"分支";
  if (prompt) {
    wstring label = !problem.empty() ? problem + L"请换一个名称:"
                    : tag            ? L"标签名称 (" + (what.empty() ? wstring(L"当前提交") : what) + L"):"
                    : what.empty()   ? wstring(L"新分支名称:")
                                     : L"新分支名称 (从" + what + L" 开始):";
    if (!g_wb->Prompt(tag ? L"新建标签" : rev.empty() ? L"创建分支" : L"从此提交新建分支", label, name)) return;
  }
  name = Trim(name);
  if (name.empty()) return;
  wstring top = state_->top;
  Background([top, name, rev, tag] {
    // validated first: git would take a name starting with '-' as an option
    ProcResult v = Git(top, tag ? L"check-ref-format " + QuoteArg(L"refs/tags/" + name) : L"check-ref-format --branch " + QuoteArg(name));
    if (!v.ok() || name[0] == L'-') return Outcome(kBadName);
    if (Git(top, L"rev-parse --verify --quiet " + QuoteArg((tag ? L"refs/tags/" : L"refs/heads/") + name)).ok()) return Outcome(kExists);
    if (tag) return Git(top, L"tag " + QuoteArg(name) + L" " + (rev.empty() ? wstring(L"HEAD") : rev));
    return Git(top, L"switch -c " + QuoteArg(name) + (rev.empty() ? L"" : L" " + rev));
  }, [this, tag, rev, what, name, prompt, kind](const ProcResult& r) {
    wstring bad = r.code == kBadName ? L"“" + name + L"”不是有效的" + kind + L"名称。"
                  : r.code == kExists ? wstring(kind) + L"“" + name + L"”已存在。"
                                      : wstring();
    if (!bad.empty()) {
      // asked for: ask again with the name kept for editing; given (test hook, command): say so
      if (prompt) RunOnUI([this, tag, rev, what, name, bad] { CreateRefAt(tag, rev, what, name, true, bad); });
      else g_wb->Notify(bad, 2);
      return;
    }
    if (!r.ok()) return ReportFailure(L"创建" + wstring(kind) + L" " + name + L" 失败", r);
    if (tag) g_wb->Notify(L"已创建标签 " + name + (what.empty() ? L"" : L" (" + what + L")"));
    else g_wb->Notify(L"已创建并切换到分支 " + name);
  });
}

void ScmView::CherryPickOrRevert(const LogCommit& c, bool revert) {
  if (!state_ || !state_->repo) return;
  if (state_->op != git::Op::None) return g_wb->Notify(wstring(L"请先继续或中止进行中的") + git::OpName(state_->op) + L"。", 1);
  bool merge = c.parents.size() > 1;
  wstring verb = revert ? L"还原" : L"拣选";
  wstring q = revert ? L"还原提交 " + c.abbrev + L" “" + c.subject + L"”？\n\n将在当前分支 " + CurrentName() +
                           L" 上新建一个提交，撤销该提交引入的更改。"
                     : L"将提交 " + c.abbrev + L" “" + c.subject + L"” 拣选到当前分支 " + CurrentName() +
                           L"？\n\n该提交的更改会作为一个新提交应用到当前分支。";
  // a merge has no single diff: git needs to be told which parent is the mainline; the first parent is the
  // branch that was merged into, so the diff against it is what the merge brought in
  if (merge)
    q += revert ? L"\n\n这是合并提交：将以它的第一个父提交为主线 (-m 1)，撤销这次合并带入的全部更改。"
                : L"\n\n这是合并提交：将以它的第一个父提交为主线 (-m 1)，把这次合并带入的全部更改作为一个提交应用。";
  q += L"\n\n如果出现冲突，可以解决后点击“继续”，或点击“中止”恢复原状。";
  if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
  wstring cmd = revert ? L"revert" : L"cherry-pick";
  wstring args = cmd + (revert ? L" --no-edit" : L"") + (merge ? L" -m 1 " : L" ") + c.hash;
  wstring top = state_->top, abbrev = c.abbrev;
  g_wb->Notify(L"正在" + verb + L" " + abbrev + L"...");
  Background([top, args, cmd] {
    ProcResult r = Git(top, args);
    string out = r.out + r.err;
    // the changes are there already: git stops with nothing to commit; skipping ends it
    if (!r.ok() && out.find("CONFLICT") == string::npos &&
        (out.find("is now empty") != string::npos || out.find("nothing to commit") != string::npos)) {
      Git(top, cmd + L" --skip");
      return Outcome(kEmpty);
    }
    return r;
  }, [this, verb, abbrev](const ProcResult& r) {
    wstring out = Widen(r.out + r.err);
    if (r.ok()) g_wb->Notify(L"已" + verb + L"提交 " + abbrev);
    else if (r.code == kEmpty) g_wb->Notify(L"提交 " + abbrev + L" 的更改已存在于当前分支，没有需要" + verb + L"的内容。", 1);
    else if (out.find(L"CONFLICT") != wstring::npos)
      g_wb->Notify(verb + L"时出现冲突：在“合并冲突”中解决各个文件后点击“继续”，或点击“中止”恢复原状。", 1);
    else ReportFailure(verb + L"提交 " + abbrev + L" 失败", r);
  });
}

void ScmView::ResetTo(const LogCommit& c, int mode) {
  if (!state_ || !state_->repo || mode < 0 || mode > 2) return;
  if (state_->op != git::Op::None) return g_wb->Notify(wstring(L"请先继续或中止进行中的") + git::OpName(state_->op) + L"。", 1);
  wstring top = state_->top, hash = c.hash, abbrev = c.abbrev, subject = c.subject, who = CurrentName();
  bool detached = state_->detached;
  // what the reset affects, read fresh: commits leaving the branch (and those of them on no remote), changed files
  StartJob([this, top, hash, abbrev, subject, who, detached, mode] {
    wstring head = Trim(Widen(Git(top, L"rev-parse --verify HEAD").out));
    int leaving = _wtoi(Trim(Widen(Git(top, L"rev-list --count " + hash + L"..HEAD").out)).c_str());
    int unpushed = _wtoi(Trim(Widen(Git(top, L"rev-list --count " + hash + L"..HEAD --not --remotes").out)).c_str());
    int modified = 0, untracked = 0;
    for (auto& line : Split(Widen(Git(top, L"status --porcelain").out), L'\n')) {
      if (line.size() < 3) continue;
      if (line[0] == L'?') untracked++;
      else if (line[0] != L'!') modified++;
    }
    RunOnUI([=] {
      static const wchar_t* kModes[3] = {L"软重置 (--soft)", L"混合重置 (--mixed)", L"硬重置 (--hard)"};
      wstring q = (detached ? wstring(L"将 HEAD") : L"将当前分支 " + who) + L" 重置到提交 " + abbrev + L" “" + subject + L"”？\n\n";
      q += kModes[mode];
      q += mode == 0   ? L"：之后各提交中的更改和当前的更改都保留，并处于暂存状态。"
           : mode == 1 ? L"：之后各提交中的更改和当前的更改都保留在工作区，不暂存。"
                       : L"：工作区和暂存区都恢复成该提交的内容。";
      if (leaving > 0) {
        q += Format(L"\n\n%d 个提交将离开%s", leaving, detached ? L" HEAD" : L"该分支");
        q += unpushed > 0 ? Format(L"，其中 %d 个没有推送到任何远程，之后只能通过 reflog 找回。", unpushed) : wstring(L" (它们在远程上仍然存在)。");
      }
      if (mode == 2) {
        if (modified > 0)
          q += Format(L"\n\n⚠ 将丢弃所有本地更改：当前有 %d 个文件已修改 (包括已暂存的)，这些更改会永久丢失，无法撤销。", modified);
        else q += L"\n\n当前没有已修改的文件。";
        if (untracked > 0) q += Format(L"\n未跟踪的文件 (%d 个) 不受影响。", untracked);
        q += L"\n\n确定要硬重置吗？";
      }
      bool risky = mode == 2 ? modified > 0 || unpushed > 0 : unpushed > 0;
      UINT flags = mode == 2 ? MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 : MB_OKCANCEL | (risky ? MB_ICONWARNING | MB_DEFBUTTON2 : MB_ICONQUESTION);
      int a = g_wb->Ask(q, flags);
      if (a != (mode == 2 ? IDYES : IDOK)) return;
      static const wchar_t* kFlags[3] = {L"--soft", L"--mixed", L"--hard"};
      Background([top, hash, head, mode] {
        // the numbers above were confirmed for this HEAD: a commit made meanwhile is never reset away unseen
        if (Trim(Widen(Git(top, L"rev-parse --verify HEAD").out)) != head) return Outcome(kMoved);
        return Git(top, L"reset -q " + wstring(kFlags[mode]) + L" " + hash);
      }, [this, abbrev, mode, who, detached](const ProcResult& r) {
        static const wchar_t* kShort[3] = {L"软重置", L"混合重置", L"硬重置"};
        if (r.code == kMoved) g_wb->Notify(L"分支在此期间有了新的变化，已取消重置，请重新操作。", 2);
        else if (r.ok()) g_wb->Notify((detached ? wstring(L"已将 HEAD") : L"已将 " + who) + L" " + kShort[mode] + L"到 " + abbrev);
        else ReportFailure(L"重置失败", r);
      });
    });
  }, [] { TellNoMemory(L"没有重置"); });
}

void ScmView::DeleteTag(const wstring& name) {
  if (!state_ || !state_->repo) return;
  wstring note = L"只删除本地的标签；如果它已推送到远程，远程上的标签不受影响。";
  if (IEq(rinfo_.top, state_->top) && !rinfo_.remotes.empty())
    note += L"\n要删除远程上的标签，请先使用提交菜单中的“从远程删除标签”。";
  if (g_wb->Ask(L"删除标签“" + name + L"”？\n\n" + note, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
  wstring top = state_->top;
  Background([top, name] { return Git(top, L"tag -d " + QuoteArg(name)); }, [this, name](const ProcResult& r) {
    if (r.ok()) g_wb->Notify(L"已删除标签 " + name);
    else ReportFailure(L"删除标签 " + name + L" 失败", r);
  });
}

// ---------------------------------------------------------------- remote branches and tags
namespace {
constexpr int kIsDefault = -1101;  // the remote branch to delete is the remote's default (HEAD)

const wchar_t* kWait = L"请等待当前的 Git 操作完成。";

bool IsMainName(const wstring& n) { return IEq(n, L"main") || IEq(n, L"master"); }
}  // namespace

void ScmView::WithRemote(const wstring& preferred, const wstring& placeholder, std::function<void(const wstring&)> then) {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  wstring top = state_->top;
  GitAsync(top, L"remote -v", [this, top, preferred, placeholder, then](ProcResult r) {
    if (!state_ || !IEq(state_->top, top)) return;  // another repository was selected meanwhile
    if (!r.ok()) return ReportFailure(L"无法读取远程列表", r);
    std::vector<std::pair<wstring, wstring>> remotes;  // name, url
    for (auto& line : Split(Widen(r.out), L'\n')) {
      size_t tab = line.find(L'\t');
      if (tab == wstring::npos) continue;
      wstring name = line.substr(0, tab), url = Trim(line.substr(tab + 1));
      if (size_t p = url.rfind(L" ("); p != wstring::npos) url = url.substr(0, p);
      bool dup = false;
      for (auto& x : remotes) dup = dup || x.first == name;
      if (!dup) remotes.push_back({name, url});
    }
    if (remotes.empty()) return g_wb->Notify(L"此仓库没有配置远程。", 1);
    auto has = [&](const wstring& n) {
      for (auto& x : remotes)
        if (x.first == n) return true;
      return false;
    };
    if (!preferred.empty() && has(preferred)) return then(preferred);
    if (has(L"origin")) return then(L"origin");
    if (remotes.size() == 1) return then(remotes[0].first);
    std::vector<PickItem> items;
    for (auto& [name, url] : remotes) {
      PickItem it;
      it.icon = ic::CloudDown;
      it.label = name;
      it.desc = url;
      wstring n = name;
      it.accept = [then, n] { then(n); };
      items.push_back(std::move(it));
    }
    g_wb->quick->OpenList(placeholder, std::move(items));
  });
}

void ScmView::PushTag(const wstring& name, const wstring& preferred, const wstring& abbrev) {
  if (!state_ || !state_->repo) return;
  if (busy_) return g_wb->Notify(kWait, 1);
  wstring top = state_->top;
  WithRemote(preferred, L"选择要推送标签 " + name + L" 的远程", [this, top, name, abbrev](const wstring& remote) {
    wstring q = L"将标签“" + name + L"”推送到远程 " + remote + L"？\n\n" + remote + L" 上会新建标签 " + name +
                (abbrev.empty() ? L"" : L" (指向提交 " + abbrev + L")") +
                L"，其他人抓取后都会看到它。\n如果远程上已有同名但指向其他提交的标签，推送会被拒绝，不会覆盖它。";
    if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
    if (busy_) return g_wb->Notify(kWait, 1);
    g_wb->Notify(L"正在推送标签 " + name + L" 到 " + remote + L"...");
    wstring ref = L"refs/tags/" + name;
    Background([top, remote, ref] { return GitNet(top, L"push " + QuoteArg(remote) + L" " + QuoteArg(ref + L":" + ref)); },
               [this, name, remote](const ProcResult& r) {
                 if (!r.ok()) return ReportRemoteFailure(L"推送标签 " + name + L" 到 " + remote + L" 失败", remote, r);
                 if (UpToDate(r)) g_wb->Notify(remote + L" 上已有标签 " + name + L"，无需推送");
                 else g_wb->Notify(L"已推送标签 " + name + L" 到 " + remote);
               });
  });
}

void ScmView::DeleteRemoteTag(const wstring& name, const wstring& preferred) {
  if (!state_ || !state_->repo) return;
  if (busy_) return g_wb->Notify(kWait, 1);
  wstring top = state_->top;
  WithRemote(preferred, L"选择要从中删除标签 " + name + L" 的远程", [this, top, name](const wstring& remote) {
    wstring q = L"从远程 " + remote + L" 删除标签“" + name + L"”？\n\n远程上的标签 " + name +
                L" 会被删除，所有使用该远程的人都会受影响 (已经抓取过它的人，本地的副本不会自动删除)。\n本地的标签 " + name +
                L" 不受影响。";
    if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
    if (busy_) return g_wb->Notify(kWait, 1);
    g_wb->Notify(L"正在从 " + remote + L" 删除标签 " + name + L"...");
    Background([top, remote, name] { return GitNet(top, L"push " + QuoteArg(remote) + L" --delete " + QuoteArg(L"refs/tags/" + name)); },
               [this, name, remote](const ProcResult& r) {
                 if (r.ok() && NoSuchRef(r)) g_wb->Notify(remote + L" 上没有标签 " + name + L"，无需删除", 1);
                 else if (r.ok()) g_wb->Notify(L"已从 " + remote + L" 删除标签 " + name);
                 else ReportRemoteFailure(L"从 " + remote + L" 删除标签 " + name + L" 失败", remote, r);
               });
  });
}

void ScmView::PushBranch(const wstring& name, const wstring& preferred) {
  if (!state_ || !state_->repo) return;
  if (busy_) return g_wb->Notify(kWait, 1);
  wstring top = state_->top;
  WithRemote(preferred, L"选择要推送分支 " + name + L" 的远程", [this, top, name](const wstring& remote) {
    // read afresh: the branch's upstream (where it goes, how far apart) and whether the remote has the name already
    wstring args = L"for-each-ref --format=%(refname)%09%(upstream)%09%(upstream:remotename)%09%(upstream:remoteref)%09%(upstream:track) " +
                   QuoteArg(L"refs/heads/" + name) + L" " + QuoteArg(L"refs/remotes/" + remote + L"/" + name);
    GitAsync(top, args, [this, top, name, remote](ProcResult r) {
      if (!state_ || !IEq(state_->top, top)) return;
      if (!r.ok()) return ReportFailure(L"无法读取分支 " + name, r);
      bool found = false, remoteHas = false;
      wstring up, upRef, track;
      for (auto& line : Split(Widen(r.out), L'\n')) {
        auto f = Split(line, L'\t');
        while (f.size() < 5) f.push_back(L"");
        if (f[0] == L"refs/heads/" + name) {
          found = true;
          if (f[2] == remote && IStarts(f[1], L"refs/remotes/") && IStarts(f[3], L"refs/heads/")) {
            up = f[1].substr(13), upRef = f[3], track = f[4];
          }
        } else if (f[0] == L"refs/remotes/" + remote + L"/" + name) remoteHas = true;
      }
      if (!found) return g_wb->Notify(L"本地分支 " + name + L" 已不存在。", 1);
      bool gone = track.find(L"gone") != wstring::npos;
      int ahead = 0, behind = 0;
      if (size_t p = track.find(L"ahead "); p != wstring::npos) ahead = _wtoi(track.c_str() + p + 6);
      if (size_t p = track.find(L"behind "); p != wstring::npos) behind = _wtoi(track.c_str() + p + 7);
      bool setUpstream = up.empty() || gone;
      wstring dst = up.empty() ? L"refs/heads/" + name : upRef, q;
      if (!up.empty() && !gone) {
        if (!ahead && !behind) return g_wb->Notify(L"分支 " + name + L" 与 " + up + L" 一致，无需推送。", 1);
        q = L"将本地分支“" + name + L"”推送到 " + up + L"？\n\n" + up + L" 会更新到 " + name + L" 的最新提交" +
            (ahead ? Format(L" (增加 %d 个提交)", ahead) : wstring()) +
            L"。推送只会添加提交：如果远程上有本地没有的提交，推送会被拒绝，不会覆盖它们。";
        if (behind)
          q += Format(L"\n\n注意：%s 上有 %d 个提交不在 %s 中，这次推送很可能会被拒绝。请先签出 %s 并拉取合并。", up.c_str(), behind,
                      name.c_str(), name.c_str());
      } else if (gone) {
        q = L"推送本地分支“" + name + L"”？\n\n它的上游 " + up + L" 已从远程删除。推送会在 " + remote + L" 上重新创建分支 " +
            dst.substr(11) + L"，并继续作为 " + name + L" 的上游。";
      } else {
        q = L"发布本地分支“" + name + L"”到远程 " + remote + L"？\n\n";
        q += remoteHas ? remote + L" 上已有分支 " + name + L"：推送会更新它 (只添加提交，不会覆盖远程上已有的提交)，并把它设为 " + name + L" 的上游。"
                       : L"会在 " + remote + L" 上新建分支 " + name + L"，并把它设为 " + name + L" 的上游分支。";
      }
      if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
      if (busy_) return g_wb->Notify(kWait, 1);
      wstring target = remote + L"/" + dst.substr(11);
      g_wb->Notify(L"正在推送分支 " + name + L" 到 " + target + L"...");
      wstring cmd = L"push " + wstring(setUpstream ? L"-u " : L"") + QuoteArg(remote) + L" " + QuoteArg(L"refs/heads/" + name + L":" + dst);
      Background([top, cmd] { return GitNet(top, cmd); }, [this, name, remote, target, setUpstream](const ProcResult& r) {
        if (!r.ok()) return ReportRemoteFailure(L"推送分支 " + name + L" 到 " + target + L" 失败", remote, r);
        if (UpToDate(r)) g_wb->Notify(target + L" 已是最新，无需推送");
        else g_wb->Notify(L"已推送分支 " + name + L" 到 " + target + (setUpstream ? L"，并设为上游分支" : L""));
      });
    });
  });
}

void ScmView::ForcePushBranch(const wstring& name) {
  if (!state_ || !state_->repo) return;
  if (busy_) return g_wb->Notify(kWait, 1);
  wstring top = state_->top;
  struct Info {
    wstring up, remote, upRef, lease;  // lease: the commit the remote branch must still be at
    int ahead = 0, lost = 0;
    ProcResult fail;
    bool ok = false;
  };
  auto info = std::make_shared<Info>();
  std::unordered_set<wstring> defaults = IEq(rinfo_.top, top) ? rinfo_.defaults : std::unordered_set<wstring>();
  // local reads only (no network): what the remote branch looked like at the last fetch
  StartJob([this, top, name, info, defaults] {
    ProcResult r = Git(top, L"for-each-ref --format=%(upstream)%09%(upstream:remotename)%09%(upstream:remoteref) " + QuoteArg(L"refs/heads/" + name));
    auto f = Split(Trim(Widen(r.out)), L'\t');
    while (f.size() < 3) f.push_back(L"");
    if (r.ok() && IStarts(f[0], L"refs/remotes/") && !f[1].empty() && f[1] != L"." && IStarts(f[2], L"refs/heads/")) {
      info->up = f[0].substr(13), info->remote = f[1], info->upRef = f[2];
      ProcResult h = Git(top, L"rev-parse --verify --quiet " + QuoteArg(f[0]));
      ProcResult n = Git(top, L"rev-list --left-right --count " + QuoteArg(L"refs/heads/" + name + L"..." + f[0]));
      info->lease = Trim(Widen(h.out));
      swscanf_s(Widen(n.out).c_str(), L"%d %d", &info->ahead, &info->lost);
      info->ok = h.ok() && n.ok() && !info->lease.empty();
      if (!info->ok) info->fail = h.ok() ? n : h;
    }
    RunOnUI([this, top, name, info, defaults] {
      if (!state_ || !IEq(state_->top, top)) return;
      if (info->up.empty()) return g_wb->Notify(L"分支 " + name + L" 没有远程上游分支，无法强制推送。", 1);
      if (!info->ok) return g_wb->Notify(L"远程分支 " + info->up + L" 在本地已不存在 (可能已被删除)，无法强制推送。", 1);
      if (info->lost == 0)
        return g_wb->Notify(L"根据上次抓取的信息，" + info->up + L" 上没有 " + name + L" 缺少的提交，无需强制推送：请使用普通推送；如果它被拒绝，请先抓取并查看远程上的新提交。", 1);
      wstring dst = info->upRef.substr(11);
      wstring q = L"强制推送本地分支“" + name + L"”到 " + info->up + L"？\n\n警告：这会改写远程分支。" + info->up +
                  Format(L" 上有 %d 个提交不在 %s 中，强制推送后它们会从远程分支上消失；已经基于这些提交工作的其他人会受到影响。",
                         info->lost, name.c_str());
      if (IsMainName(name) || IsMainName(dst))
        q += L"\n\n特别注意：这是 main/master 分支，通常是所有人共享的主分支，几乎不应该强制推送它！";
      else if (defaults.count(info->up))
        q += L"\n\n特别注意：" + info->up + L" 是远程的默认分支，通常是所有人共享的主分支。";
      q += L"\n\n使用 --force-with-lease：只有当远程分支仍是你上次抓取时的状态 (提交 " + info->lease.substr(0, 7) +
           L") 才会覆盖；如果之后有人推送了新的提交，推送会被拒绝。\n\n确定要强制推送吗？";
      if (g_wb->Ask(q, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
      if (busy_) return g_wb->Notify(kWait, 1);
      g_wb->Notify(L"正在强制推送分支 " + name + L" 到 " + info->up + L"...");
      wstring cmd = L"push " + QuoteArg(L"--force-with-lease=" + info->upRef + L":" + info->lease) + L" " + QuoteArg(info->remote) +
                    L" " + QuoteArg(L"refs/heads/" + name + L":" + info->upRef);
      Background([top, cmd] { return GitNet(top, cmd); }, [this, name, info](const ProcResult& r) {
        if (r.ok()) g_wb->Notify(L"已强制推送分支 " + name + L" 到 " + info->up);
        else ReportRemoteFailure(L"强制推送分支 " + name + L" 到 " + info->up + L" 失败", info->remote, r);
      });
    });
  }, [] { TellNoMemory(L"没有推送"); });
}

void ScmView::DeleteRemoteBranch(const wstring& full) {
  if (!state_ || !state_->repo) return;
  if (busy_) return g_wb->Notify(kWait, 1);
  auto [remote, branch] = SplitRemoteRef(full);
  if (remote.empty() || branch.empty()) return;
  bool known = IEq(rinfo_.top, state_->top);
  if (known && !HasRemote(remote)) return g_wb->Notify(L"远程 " + remote + L" 已不存在。", 1);
  if (known && rinfo_.defaults.count(full))
    return g_wb->Notify(full + L" 是远程 " + remote + L" 的默认分支，不能删除。", 1);
  if (!state_->detached && state_->upstream == full)
    return g_wb->Notify(full + L" 是当前分支的上游，不能删除。", 1);
  std::vector<wstring> tracking;  // local branches that have it as their upstream
  if (known)
    for (auto& [local, up] : rinfo_.upstream)
      if (up == full) tracking.push_back(local);
  std::sort(tracking.begin(), tracking.end());
  wstring q = L"删除远程分支 " + full + L"？\n\n这会从远程 " + remote + L" 上删除分支 " + branch +
              L"，所有使用该远程的人都会失去这个分支 (只能从仍保留它的副本中恢复)。\n本地分支不受影响。";
  if (!tracking.empty()) q += L"\n\n以它为上游的本地分支在删除后将没有上游：" + NameList(tracking);
  if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
  if (busy_) return g_wb->Notify(kWait, 1);
  wstring top = state_->top;
  g_wb->Notify(L"正在从 " + remote + L" 删除分支 " + branch + L"...");
  Background([top, remote, branch] {
    // the remote's default branch, as the remote itself says (a clone may not know it): never deleted
    ProcResult h = GitNet(top, L"ls-remote --symref " + QuoteArg(remote) + L" HEAD");
    if (!h.ok()) return h;
    for (auto& line : Split(Widen(h.out), L'\n')) {
      wstring l = Trim(line);
      if (IStarts(l, L"ref: ")) {
        wstring target = Trim(l.substr(5, l.find(L'\t') == wstring::npos ? wstring::npos : l.find(L'\t') - 5));
        if (target == L"refs/heads/" + branch) return Outcome(kIsDefault);
      }
    }
    return GitNet(top, L"push " + QuoteArg(remote) + L" --delete " + QuoteArg(L"refs/heads/" + branch));
  }, [this, remote, branch, full](const ProcResult& r) {
    if (r.ok() && NoSuchRef(r)) return g_wb->Notify(remote + L" 上已经没有分支 " + branch + L"，无需删除", 1);
    if (r.ok()) return g_wb->Notify(L"已从 " + remote + L" 删除分支 " + branch);
    if (r.code == kIsDefault) {
      g_wb->Notify(L"没有删除 " + full, 1);
      g_wb->Ask(branch + L" 是远程 " + remote + L" 的默认分支 (HEAD)，Glance 不会删除它。\n如确需删除，请先在服务器上更改默认分支。",
                MB_OK | MB_ICONINFORMATION);
      return;
    }
    ReportRemoteFailure(L"删除远程分支 " + full + L" 失败", remote, r);
  });
}

void ScmView::FetchPrune() {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  if (busy_) return g_wb->Notify(kWait, 1);
  wstring top = state_->top;
  GitAsync(top, L"remote", [this, top](ProcResult r) {
    if (!state_ || !IEq(state_->top, top)) return;
    if (r.ok() && Trim(Widen(r.out)).empty()) return g_wb->Notify(L"此仓库没有配置远程。", 1);
    if (busy_) return g_wb->Notify(kWait, 1);
    g_wb->Notify(L"正在抓取并清理已删除的远程分支...");
    Background([top] { return GitNet(top, L"fetch --all --prune"); }, [this](const ProcResult& r) {
      // " - [deleted]         (none)     -> origin/feature"
      std::vector<wstring> pruned;
      for (auto& line : Split(Widen(r.err + "\n" + r.out), L'\n'))
        if (line.find(L"[deleted]") != wstring::npos)
          if (size_t p = line.find(L"-> "); p != wstring::npos) pruned.push_back(Trim(line.substr(p + 3)));
      if (!r.ok()) {
        ReportRemoteFailure(L"抓取失败", L"", r);
        if (!pruned.empty()) g_wb->Notify(Format(L"抓取失败；已清理 %d 个已删除的远程分支", (int)pruned.size()), 2);
        return;
      }
      if (pruned.empty()) return g_wb->Notify(L"已抓取；没有需要清理的远程分支");
      wstring names;
      for (size_t i = 0; i < pruned.size() && i < 5; i++) names += (i ? L", " : L"") + pruned[i];
      if (pruned.size() > 5) names += L" ...";
      g_wb->Notify(Format(L"已抓取；清理了 %d 个已删除的远程分支: ", (int)pruned.size()) + names);
    });
  });
}

void ScmView::PushAllTags() {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  if (busy_) return g_wb->Notify(kWait, 1);
  wstring top = state_->top;
  WithRemote(L"", L"选择要推送标签的远程", [this, top](const wstring& remote) {
    if (busy_) return g_wb->Notify(kWait, 1);
    struct Tags {
      std::vector<wstring> missing, differ;
    };
    auto t = std::make_shared<Tags>();
    g_wb->Notify(L"正在读取 " + remote + L" 上的标签...");
    Background([top, remote, t] {
      ProcResult l = Git(top, L"for-each-ref --format=%(refname)%09%(objectname) refs/tags");
      if (!l.ok()) return l;
      ProcResult rr = GitNet(top, L"ls-remote --tags " + QuoteArg(remote));
      if (!rr.ok()) return rr;
      std::unordered_map<wstring, wstring> there;  // refs/tags/x -> object
      for (auto& line : Split(Widen(rr.out), L'\n')) {
        auto f = Split(Trim(line), L'\t');
        if (f.size() >= 2 && !(f[1].size() > 3 && f[1].compare(f[1].size() - 3, 3, L"^{}") == 0)) there[f[1]] = f[0];
      }
      for (auto& line : Split(Widen(l.out), L'\n')) {
        auto f = Split(Trim(line), L'\t');
        if (f.size() < 2 || !IStarts(f[0], L"refs/tags/")) continue;
        auto it = there.find(f[0]);
        if (it == there.end()) t->missing.push_back(f[0].substr(10));
        else if (it->second != f[1]) t->differ.push_back(f[0].substr(10));
      }
      return rr;
    }, [this, top, remote, t](const ProcResult& r) {
      if (!r.ok()) return ReportRemoteFailure(L"无法读取 " + remote + L" 上的标签", remote, r);
      wstring differ = t->differ.empty() ? L""
                                         : Format(L"\n\n另有 %d 个标签在 %s 上指向不同的提交，不会推送，也不会覆盖：", (int)t->differ.size(),
                                                  remote.c_str()) + NameList(t->differ);
      if (t->missing.empty()) {
        if (t->differ.empty()) return g_wb->Notify(L"所有本地标签都已在 " + remote + L" 上");
        g_wb->Notify(L"没有需要推送的标签");
        g_wb->Ask(L"没有需要推送到 " + remote + L" 的新标签。" + differ, MB_OK | MB_ICONINFORMATION);
        return;
      }
      wstring q = Format(L"将 %d 个本地标签推送到远程 %s？\n\n这些标签在 %s 上还不存在，推送后其他人抓取时都会看到它们：", (int)t->missing.size(),
                         remote.c_str(), remote.c_str()) + NameList(t->missing) + differ;
      if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
      if (busy_) return g_wb->Notify(kWait, 1);
      if (!state_ || !IEq(state_->top, top)) return;
      g_wb->Notify(Format(L"正在推送 %d 个标签到 ", (int)t->missing.size()) + remote + L"...");
      std::vector<wstring> names = t->missing;
      Background([top, remote, names] {
        ProcResult r;
        r.code = 0;
        for (size_t i = 0; i < names.size() && r.ok(); i += 100) {  // a bounded command line per call
          wstring cmd = L"push " + QuoteArg(remote);
          for (size_t k = i; k < names.size() && k < i + 100; k++) cmd += L" " + QuoteArg(L"refs/tags/" + names[k] + L":refs/tags/" + names[k]);
          r = GitNet(top, cmd);
        }
        return r;
      }, [this, remote, names](const ProcResult& r) {
        if (r.ok()) g_wb->Notify(Format(L"已推送 %d 个标签到 ", (int)names.size()) + remote);
        else ReportRemoteFailure(L"推送标签到 " + remote + L" 失败", remote, r);
      });
    });
  });
}

void ScmView::ContinueOperation() {
  if (!state_ || !state_->repo) return;
  git::Op op = state_->op;
  if (op == git::Op::None) return g_wb->Notify(L"当前没有进行中的合并、拣选、还原或变基。", 1);
  if (busy_) return g_wb->Notify(L"请等待当前的 Git 操作完成。", 1);
  wstring name = git::OpName(op), top = state_->top, id = git::OpId(op);
  wstring split = state_->opSplit.empty() ? L"" : state_->opSplit.substr(0, 7);
  if (!split.empty()) {
    // git would refuse anyway; said plainly (files the split commit added are intent-to-add entries: they count)
    int left = 0;
    for (auto& c : state_->changes) left += c.x != L'?' && !c.Conflict();
    if (left)
      return g_wb->Notify(Format(L"拆分提交 %s：还有 %d 个文件的更改尚未提交。请先把它们提交 (或储藏)，再点击“继续”。", split.c_str(), left), 1);
  }
  std::vector<wstring> conflicted;
  for (auto& c : state_->changes)
    if (c.Conflict()) conflicted.push_back(c.path);
  if (!conflicted.empty()) {
    // "continue" means the user is done resolving: stage what is left, after one look at it
    std::vector<wstring> names, marked, unsaved;
    for (auto& p : conflicted) names.push_back(PathRel(p, top));
    ConflictProblems(conflicted, marked, unsaved);
    wstring q = Format(L"还有 %d 个冲突文件尚未标记为已解决：", (int)conflicted.size()) + NameList(names) +
                L"\n\n继续会暂存它们 (标记为已解决)，然后完成" + name + L"。";
    if (!marked.empty()) q += L"\n\n⚠ 以下文件仍包含冲突标记 (<<<<<<<)：" + NameList(marked);
    if (!unsaved.empty()) q += L"\n\n⚠ 以下文件在编辑器中有未保存的更改，暂存的是磁盘上的版本：" + NameList(unsaved);
    bool risky = !marked.empty() || !unsaved.empty();
    if (g_wb->Ask(q, MB_OKCANCEL | (risky ? MB_ICONWARNING | MB_DEFBUTTON2 : MB_ICONQUESTION)) != IDOK) return;
  }
  wstring paths;
  for (auto& p : conflicted) paths += L" " + QuoteArg(PathRel(p, top));
  // merge / cherry-pick / revert end with a commit: the message in the box (git's prepared one by default)
  wstring msg = op == git::Op::Rebase || !msg_ ? L"" : Trim(msg_->Text());
  g_wb->Notify(L"正在继续" + name + L"...");
  Background([top, paths, op, msg] {
    if (!paths.empty())
      if (ProcResult a = Git(top, L"add -A --" + paths); !a.ok()) return a;
    // (no editor may open: git runs hidden)
    if (op == git::Op::Rebase) return Git(top, L"-c core.editor=true rebase --continue");
    if (msg.empty()) return Git(top, L"commit --no-edit");
    string in = Narrow(msg);
    return Git(top, L"commit -F -", &in);
  }, [this, op, name, top, id, split](const ProcResult& r) {
    wstring out = Widen(r.out + r.err);
    if (r.ok()) {
      if (msg_ && state_ && IEq(state_->top, top) && op != git::Op::Rebase) msg_->SetText(L"");
      // the split commit's message, left unused
      if (msg_ && state_ && IEq(state_->top, top) && !split.empty() && !prefill_.empty() && msg_->Text() == prefill_) msg_->SetText(L"");
      prefill_.clear();
      if (!split.empty()) return g_wb->Notify(L"已完成拆分提交 " + split + L"，之后的提交已重新应用");
      return g_wb->Notify(L"已完成" + name);
    }
    if (op == git::Op::Rebase && out.find(L"CONFLICT") != wstring::npos)
      return g_wb->Notify(L"变基的下一个提交出现冲突：解决后再次点击“继续”。", 1);
    // git refuses to go on with changes that are not committed (they are left as they are)
    if (op == git::Op::Rebase && (out.find(L"unstaged changes") != wstring::npos || out.find(L"uncommitted changes") != wstring::npos ||
                                  out.find(L"staged changes") != wstring::npos ||
                                  // (also what git says for intent-to-add files left over from a split)
                                  out.find(L"mark them as resolved") != wstring::npos))
      return g_wb->Notify(L"还有尚未提交的更改，git 没有继续变基 (没有丢失任何内容)：请先提交或储藏这些更改，再点击“继续”。", 1);
    if (op != git::Op::Merge && op != git::Op::Rebase && out.find(L"nothing to commit") != wstring::npos) {
      // the resolution undid every change: there is nothing left to commit
      if (g_wb->Ask(L"解决冲突后没有剩余的更改，这次" + name + L"不会产生新提交。\n\n要跳过它并结束" + name + L"吗？",
                    MB_OKCANCEL | MB_ICONQUESTION) != IDOK)
        return;
      return Background([top, id] { return Git(top, id + L" --skip"); }, [this, name](const ProcResult& s) {
        if (s.ok()) g_wb->Notify(L"已跳过，" + name + L"已结束。");
        else ReportFailure(L"跳过失败", s);
      });
    }
    ReportFailure(L"继续" + name + L"失败", r);
  });
}

void ScmView::AbortOperation() {
  if (!state_ || !state_->repo) return;
  git::Op op = state_->op;
  if (op == git::Op::None) return g_wb->Notify(L"当前没有进行中的合并、拣选、还原或变基。", 1);
  if (busy_) return g_wb->Notify(L"请等待当前的 Git 操作完成。", 1);
  wstring name = git::OpName(op), top = state_->top, id = git::OpId(op);
  wstring q = L"中止" + name + L"？\n\n将放弃" + name + L"带来的更改 (包括已解决的冲突)，仓库恢复到开始" + name + L"之前的状态。";
  wstring split = state_->opSplit.empty() ? L"" : state_->opSplit.substr(0, 7);
  if (!split.empty())
    q = L"中止拆分提交 " + split + L"？\n\n这期间做的提交和尚未提交的更改都会被放弃，分支、暂存区和已跟踪的文件恢复到拆分之前的状态 "
        L"(提交 " + split + L" 原样保留)。";
  if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
  Background([top, id] { return Git(top, id + L" --abort"); }, [this, name, split, top](const ProcResult& r) {
    // the split commit's message, left unused
    if (r.ok() && !split.empty() && msg_ && state_ && IEq(state_->top, top) && !prefill_.empty() && msg_->Text() == prefill_) {
      msg_->SetText(L"");
      prefill_.clear();
    }
    if (r.ok() && !split.empty()) g_wb->Notify(L"已中止拆分，提交 " + split + L" 和之后的提交已恢复原状");
    else if (r.ok()) g_wb->Notify(L"已中止" + name);
    else ReportFailure(L"中止" + name + L"失败", r);
  });
}

// ---------------------------------------------------------------- tidying commits that are on no remote yet
// dark title bar for the prompt (the workbench keeps its dark-mode helper to itself)
static void DarkTitle(HWND h, bool dark) {
  BOOL v = dark;
  DwmSetWindowAttribute(h, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &v, sizeof(v));
}

namespace {
constexpr int kPushed = -1010, kDirty = -1011, kTreeDiffers = -1012, kNoTip = -1013;

// A commit object as git stores it: everything `commit-tree` needs to make it again.
struct RawCommit {
  string hash, tree;
  std::vector<string> parents;
  string author, committer;  // "Name <email> 1700000000 +0800"
  string encoding;           // the "encoding" header ("": UTF-8)
  bool sig = false;          // a gpgsig / gpgsig-sha256 header: rewriting drops it
  string message;            // the exact bytes after the header
};

bool ParseCommit(const string& hash, std::string_view raw, RawCommit& c) {
  c = RawCommit();
  c.hash = hash;
  size_t end = raw.find("\n\n");
  std::string_view head = raw.substr(0, end);
  if (end != std::string_view::npos) c.message = string(raw.substr(end + 2));
  size_t pos = 0;
  while (pos < head.size()) {
    size_t nl = head.find('\n', pos);
    if (nl == std::string_view::npos) nl = head.size();
    std::string_view line = head.substr(pos, nl - pos);
    pos = nl + 1;
    if (line.empty() || line[0] == ' ') continue;  // continuation of a multi-line header (a signature)
    size_t sp = line.find(' ');
    std::string_view key = line.substr(0, sp), val = sp == std::string_view::npos ? std::string_view() : line.substr(sp + 1);
    if (key == "tree") c.tree = val;
    else if (key == "parent") c.parents.emplace_back(val);
    else if (key == "author") c.author = val;
    else if (key == "committer") c.committer = val;
    else if (key == "encoding") c.encoding = val;
    else if (key == "gpgsig" || key == "gpgsig-sha256") c.sig = true;
  }
  return !c.tree.empty();
}

// Reads commits with one `cat-file --batch`, in the order given.
bool ReadCommits(const wstring& top, const std::vector<string>& hashes, std::vector<RawCommit>& out) {
  out.clear();
  string in;
  for (auto& h : hashes) in += h + "\n";
  ProcResult r = Git(top, L"cat-file --batch", &in);
  if (!r.ok()) return false;
  size_t pos = 0;
  for (size_t i = 0; i < hashes.size(); i++) {
    size_t nl = r.out.find('\n', pos);
    if (nl == string::npos) return false;
    string hdr = r.out.substr(pos, nl - pos);  // "<oid> commit <size>"
    size_t sp1 = hdr.find(' '), sp2 = hdr.rfind(' ');
    if (sp1 == string::npos || sp2 <= sp1 || hdr.compare(sp1 + 1, sp2 - sp1 - 1, "commit") != 0) return false;
    size_t size = (size_t)_strtoui64(hdr.c_str() + sp2 + 1, nullptr, 10);
    if (nl + 1 + size > r.out.size()) return false;
    RawCommit c;
    if (!ParseCommit(hdr.substr(0, sp1), std::string_view(r.out).substr(nl + 1, size), c)) return false;
    out.push_back(std::move(c));
    pos = nl + 1 + size + 1;
  }
  return true;
}

// GIT_<who>_NAME / _EMAIL / _DATE from an ident line, so commit-tree writes it unchanged.
bool AddIdent(std::vector<wstring>& env, const string& ident, const wchar_t* who) {
  size_t lt = ident.find('<');
  size_t gt = lt == string::npos ? string::npos : ident.find('>', lt);
  if (gt == string::npos) return false;
  string name = ident.substr(0, lt);
  while (!name.empty() && name.back() == ' ') name.pop_back();
  string date = gt + 2 <= ident.size() ? ident.substr(gt + 2) : string();
  wstring w = who;
  env.push_back(L"GIT_" + w + L"_NAME=" + Widen(name));
  env.push_back(L"GIT_" + w + L"_EMAIL=" + Widen(ident.substr(lt + 1, gt - lt - 1)));
  if (date.empty()) return false;
  env.push_back(L"GIT_" + w + L"_DATE=@" + Widen(date));  // "@<seconds> <zone>": git's own format
  return true;
}

string Hash(const ProcResult& r) {
  string s = r.ok() ? r.out : string();
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
  return s;
}

// A message typed by the user, cleaned up the way `git commit` does it (whitespace mode): trailing spaces and
// leading / trailing blank lines removed, runs of blank lines collapsed, one final newline. "" when empty.
string CleanMessage(const wstring& text) {
  wstring out, line;
  int blank = 0;
  auto flush = [&] {
    while (!line.empty() && iswspace(line.back())) line.pop_back();
    if (line.empty()) blank++;
    else {
      if (!out.empty() && blank) out += L"\n";
      blank = 0;
      out += line + L"\n";
    }
    line.clear();
  };
  for (wchar_t ch : text) {
    if (ch == L'\r') continue;
    if (ch == L'\n') flush();
    else line += ch;
  }
  flush();
  return Narrow(out);
}

wstring StripCR(const wstring& s) {
  wstring r;
  for (wchar_t ch : s)
    if (ch != L'\r') r += ch;
  return r;
}

// A raw message for an edit control: CRLF line ends, no final newline.
wstring ForEdit(const string& msg) {
  wstring s = StripCR(Widen(msg)), r;
  while (!s.empty() && (s.back() == L'\n' || s.back() == L' ')) s.pop_back();
  for (wchar_t ch : s) {
    if (ch == L'\n') r += L'\r';
    r += ch;
  }
  return r;
}

// Both messages, the parent's first, separated by a blank line.
string JoinMessages(const string& first, const string& second) {
  string a = first, b = second;
  while (!a.empty() && (a.back() == '\n' || a.back() == '\r' || a.back() == ' ')) a.pop_back();
  while (!b.empty() && (b.back() == '\n' || b.back() == '\r' || b.back() == ' ')) b.pop_back();
  if (a.empty()) return b + "\n";
  if (b.empty()) return a + "\n";
  return a + "\n\n" + b + "\n";
}

// The first lines of a message, indented, for a confirmation.
wstring QuoteMessage(const string& msg) {
  auto lines = Split(StripCR(Widen(msg)), L'\n');
  while (!lines.empty() && Trim(lines.back()).empty()) lines.pop_back();
  wstring s;
  for (size_t i = 0; i < lines.size() && i < 6; i++) {
    wstring l = lines[i];
    if (l.size() > 90) l = l.substr(0, 88) + L"…";
    s += L"\n    " + l;
  }
  if (lines.size() > 6) s += Format(L"\n    … (共 %d 行)", (int)lines.size());
  return s;
}

wstring SubjectOf(const string& msg) {
  wstring s = StripCR(Widen(msg));
  return Trim(s.substr(0, s.find(L'\n')));
}

// Multi-line text prompt (the workbench's Prompt is single-line): Enter makes a new line, Ctrl+Enter accepts.
// `presets` adds a row of buttons, each replacing the text with its own.
struct MsgPrompt {
  bool done = false, ok = false;
  HWND edit = nullptr;
  wstring value;
  const std::vector<std::pair<wstring, wstring>>* presets = nullptr;
  DlgScale scale;
};
constexpr int kPresetId = 300;

LRESULT CALLBACK MsgPromptProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  auto* st = (MsgPrompt*)GetWindowLongPtrW(h, GWLP_USERDATA);
  if (m == WM_CTLCOLORSTATIC && st && (HWND)l == st->edit) {  // a read-only edit (ShowTextDialog): as an input
    SetTextColor((HDC)w, CR(g_theme.fg));
    SetBkColor((HDC)w, CR(g_theme.inputBg));
    return (LRESULT)InputBrush();
  }
  switch (m) {
    case WM_DPICHANGED:
      if (st) st->scale.OnDpiChanged(h, w, l);
      return 0;
    case WM_COMMAND: {
      int id = LOWORD(w);
      if (st && (id == IDOK || id == IDCANCEL)) {
        st->ok = id == IDOK;
        int n = GetWindowTextLengthW(st->edit);
        st->value.assign(n, 0);
        GetWindowTextW(st->edit, st->value.data(), n + 1);
        st->done = true;
        return 0;
      }
      if (st && st->presets && id >= kPresetId && id < kPresetId + (int)st->presets->size()) {
        SetWindowTextW(st->edit, (*st->presets)[id - kPresetId].second.c_str());
        SetFocus(st->edit);
        int n = GetWindowTextLengthW(st->edit);
        SendMessageW(st->edit, EM_SETSEL, n, n);
        return 0;
      }
      break;
    }
    case WM_CLOSE:
      if (st) st->done = true;
      return 0;
    case WM_CTLCOLOREDIT:
      SetTextColor((HDC)w, CR(g_theme.fg));
      SetBkColor((HDC)w, CR(g_theme.inputBg));
      return (LRESULT)InputBrush();
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORDLG: {
      static HBRUSH br;
      static COLORREF brc;
      COLORREF c = CR(g_theme.sideBg);
      if (!br || brc != c) {
        if (br) DeleteObject(br);
        br = CreateSolidBrush(c);
        brc = c;
      }
      SetTextColor((HDC)w, CR(g_theme.fg));
      SetBkColor((HDC)w, c);
      return (LRESULT)br;
    }
    case WM_ERASEBKGND: {
      RECT rc;
      GetClientRect(h, &rc);
      HBRUSH b = CreateSolidBrush(CR(g_theme.sideBg));
      FillRect((HDC)w, &rc, b);
      DeleteObject(b);
      return 1;
    }
  }
  return DefWindowProcW(h, m, w, l);
}

bool PromptMessage(const wstring& title, const wstring& label, wstring& value,
                   const std::vector<std::pair<wstring, wstring>>& presets = {}) {
  static bool reg = false;
  if (!reg) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = job::UiProc<MsgPromptProc>;
    wc.hInstance = g_hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"GlancePromptMsg";
    RegisterClassW(&wc);
    reg = true;
  }
  HWND owner = g_wb->hwnd;
  MsgPrompt st;
  st.presets = &presets;
  st.scale.dpi = g_wb->dpi;
  auto P = [&](int v) { return st.scale.P(v); };
  int editY = presets.empty() ? 40 : 74, editH = 200, btnY = editY + editH + 14, total = btnY + 28 + 14;
  RECT wr;
  GetWindowRect(owner, &wr);
  RECT rc{0, 0, P(560), P(total)};
  // (the frame is the monitor's: with --test-dpi only the contents follow the test scale)
  AdjustWindowRectExForDpi(&rc, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME, GetDpiForWindow(owner));
  int w = rc.right - rc.left, h = rc.bottom - rc.top;
  int x = wr.left + (wr.right - wr.left - w) / 2, y = wr.top + P(100);
  HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"GlancePromptMsg", title.c_str(), WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, w, h,
                             owner, nullptr, g_hInst, nullptr);
  if (!dlg) return false;
  SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)&st);
  DarkTitle(dlg, g_theme.dark);
  auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id) {
    return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, dlg, (HMENU)(INT_PTR)id, g_hInst, nullptr);
  };
  st.scale.Add(make(L"STATIC", label.c_str(), SS_ENDELLIPSIS, 0), 16, 12, 528, 20);
  // (each as wide as its label needs)
  int px = 16;
  HDC mdc = GetDC(dlg);
  HGDIOBJ mold = SelectObject(mdc, UiHFont(96));
  for (size_t i = 0; i < presets.size(); i++) {
    SIZE sz{};
    GetTextExtentPoint32W(mdc, presets[i].first.c_str(), (int)presets[i].first.size(), &sz);
    int bw = sz.cx + 24;
    st.scale.Add(make(L"BUTTON", presets[i].first.c_str(), WS_TABSTOP, kPresetId + (int)i), px, 38, bw, 26);
    px += bw + 8;
  }
  SelectObject(mdc, mold);
  ReleaseDC(dlg, mdc);
  st.edit = make(L"EDIT", value.c_str(), WS_TABSTOP | WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN, 100);
  SendMessageW(st.edit, EM_SETLIMITTEXT, 1 << 20, 0);
  st.scale.Add(st.edit, 16, editY, 528, editH);
  st.scale.Add(make(L"STATIC", L"Enter 换行，Ctrl+Enter 确定", 0, 0), 16, btnY + 6, 300, 20);
  st.scale.Add(make(L"BUTTON", L"确定", WS_TABSTOP | BS_DEFPUSHBUTTON, IDOK), 364, btnY, 86, 28);
  st.scale.Add(make(L"BUTTON", L"取消", WS_TABSTOP, IDCANCEL), 458, btnY, 86, 28);
  for (auto& it : st.scale.items)
    if (g_theme.dark) SetWindowTheme(it.h, L"DarkMode_Explorer", nullptr);
  // the subject selected: what is most often rewritten
  size_t eol = value.find(L'\r');
  SendMessageW(st.edit, EM_SETSEL, 0, eol == wstring::npos ? (LPARAM)-1 : (LPARAM)eol);
  EnableWindow(owner, FALSE);
  ShowWindow(dlg, SW_SHOW);
  SetFocus(st.edit);
  MSG msg{};
  while (!st.done && GetMessageW(&msg, nullptr, 0, 0)) {
    if (msg.message == WM_KEYDOWN) {
      bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (msg.wParam == VK_ESCAPE) {
        SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
        continue;
      }
      if (msg.wParam == VK_RETURN && ctrl) {
        SendMessageW(dlg, WM_COMMAND, IDOK, 0);
        continue;
      }
      if (msg.wParam == 'A' && ctrl && msg.hwnd == st.edit) {
        SendMessageW(st.edit, EM_SETSEL, 0, -1);
        continue;
      }
    }
    if (!IsDialogMessageW(dlg, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  EnableWindow(owner, TRUE);
  DestroyWindow(dlg);
  SetActiveWindow(owner);
  if (msg.message == WM_QUIT) PostQuitMessage((int)msg.wParam);
  if (st.ok) value = st.value;
  return st.ok;
}

constexpr int kNoStop = -1014;  // a split's rebase did not stop where it should have

// Tracked files with changes, staged or not (untracked files do not count).
bool Dirty(const wstring& top) { return !Trim(Widen(Git(top, L"status --porcelain --untracked-files=no").out)).empty(); }

// A path inside the git directory (`rev-parse --git-path`), absolute, backslash separated; "" when git fails.
wstring GitPathOf(const wstring& top, const wchar_t* name) {
  ProcResult r = Git(top, wstring(L"rev-parse --git-path ") + name);
  wstring t = r.ok() ? Trim(Widen(r.out)) : wstring();
  if (t.empty()) return t;
  std::replace(t.begin(), t.end(), L'/', L'\\');
  return t.size() > 1 && (t[1] == L':' || t[0] == L'\\') ? t : PathJoin(top, t);
}

// An interactive rebase onto `onto` that runs the given todo list ("pick <hash>" / "edit <hash>" lines). git
// asks its sequence editor to edit the list it made: that "editor" is git itself, printing the prepared list
// (stored as a blob) over git's. No editor is configured or opened (GIT_EDITOR ":" is git's no-op); nothing
// is stashed, no other branch moves along (rebase.updateRefs adds nothing: the list is replaced).
ProcResult RebaseTodo(const wstring& top, const string& onto, const string& todo) {
  ProcResult b = Git(top, L"hash-object -w --stdin", &todo);
  string blob = Hash(b);
  if (blob.empty()) {
    if (b.ok()) b.code = 1, b.err = "cannot store the rebase todo list";
    return b;
  }
  // run by git's sh as `<editor> "$@"`: single quotes keep spaces in the path; a quote inside is closed,
  // escaped and reopened
  wstring exe;
  for (wchar_t ch : GitExe()) exe += ch == L'\\' ? wstring(L"/") : ch == L'\'' ? wstring(L"'\\''") : wstring(1, ch);
  std::vector<wstring> env{L"GIT_SEQUENCE_EDITOR='" + exe + L"' cat-file blob " + Widen(blob) + L" >", L"GIT_EDITOR=:"};
  return Git(top, L"-c rebase.updateRefs=false -c rebase.autoSquash=false rebase -i --no-autostash " + Widen(onto), nullptr, env);
}

// The "diff-tree -r -z" records of two tree-ishes: (":<modes> <oids> <status>", path) pairs, renames not detected.
bool TreeChanges(const wstring& top, const string& a, const string& b, string& raw, std::vector<std::pair<string, string>>& out) {
  ProcResult r = Git(top, L"diff-tree -r --no-renames -z " + Widen(a) + L" " + Widen(b));
  if (!r.ok()) return false;
  raw = r.out;
  out.clear();
  size_t pos = 0;
  while (pos < raw.size()) {
    size_t e1 = raw.find('\0', pos);
    if (e1 == string::npos) return false;
    size_t e2 = raw.find('\0', e1 + 1);
    if (e2 == string::npos) return false;
    out.emplace_back(raw.substr(pos, e1 - pos), raw.substr(e1 + 1, e2 - e1 - 1));
    pos = e2 + 1;
  }
  return true;
}

// Swapping `lower` and its child `upper` without the working tree: the tree `upper` gets when its changes are
// applied to lower's parent first. Returns 0 and the tree when that works and putting lower's changes back on
// top gives exactly upper's tree (so every later commit keeps its tree), else 1 (the changes conflict) or 2
// (they cannot be exchanged this way: a rebase decides). `force`: "index" skips merge-tree, "rebase" gives 2.
int SwapTree(const wstring& top, const RawCommit& lower, const RawCommit& upper, const wstring& force, string& tree) {
  if (force == L"rebase") return 2;
  const string& base = lower.parents[0];
  if (force != L"index") {
    // git >= 2.40: the same three-way merges cherry-pick (and so the rebase) would do, written as trees only
    auto merge = [&](const string& mb, const string& one, const string& two, string& t) {
      ProcResult m = Git(top, L"merge-tree --write-tree --merge-base=" + Widen(mb) + L" " + Widen(one) + L" " + Widen(two));
      t = m.out.substr(0, m.out.find('\n'));
      return m.code;
    };
    string t1, t2;
    int c1 = merge(lower.hash, base, upper.hash, t1);
    if (c1 == 1) return 1;
    if (c1 == 0 && !t1.empty()) {
      // lower's changes on top of that (a scratch commit: merge-tree takes commits; it stays unreferenced)
      std::vector<wstring> env;
      for (const wchar_t* who : {L"AUTHOR", L"COMMITTER"}) {
        env.push_back(L"GIT_" + wstring(who) + L"_NAME=Glance");
        env.push_back(L"GIT_" + wstring(who) + L"_EMAIL=glance@localhost");
        env.push_back(L"GIT_" + wstring(who) + L"_DATE=@0 +0000");
      }
      string msg = "swap check\n";
      string scratch = Hash(Git(top, L"commit-tree " + Widen(t1) + L" -p " + Widen(base), &msg, env));
      if (scratch.empty()) return 2;
      int c2 = merge(base, scratch, lower.hash, t2);
      if (c2 == 1) return 1;
      if (c2 != 0 || t2 != upper.tree) return 2;
      tree = t1;
      return 0;
    }
    // (older git: no merge-tree --write-tree --merge-base; below)
  }
  // Changes to different files only: upper's file entries put onto the parent's tree in a temporary index.
  string rawLower, rawUpper;
  std::vector<std::pair<string, string>> cl, cu;
  if (!TreeChanges(top, base, lower.hash, rawLower, cl) || !TreeChanges(top, lower.hash, upper.hash, rawUpper, cu)) return 2;
  std::unordered_set<string> paths, dirs;  // lower's paths, and the directories above them
  for (auto& [meta, path] : cl) {
    paths.insert(path);
    for (size_t s = path.find('/'); s != string::npos; s = path.find('/', s + 1)) dirs.insert(path.substr(0, s));
  }
  for (auto& [meta, path] : cu) {
    if (paths.count(path) || dirs.count(path)) return 2;
    for (size_t s = path.find('/'); s != string::npos; s = path.find('/', s + 1))
      if (paths.count(path.substr(0, s))) return 2;
  }
  wchar_t tmp[MAX_PATH + 1] = {};
  GetTempPathW(MAX_PATH, tmp);
  wstring index = wstring(tmp) + Format(L"glance-swap-%lu-%llu.index", GetCurrentProcessId(), (unsigned long long)GetTickCount64());
  std::vector<wstring> env{L"GIT_INDEX_FILE=" + index};
  string info;
  for (auto& [meta, path] : cu) {
    // ":<old mode> <new mode> <old oid> <new oid> <status>"
    auto f = Split(Widen(meta.substr(1)), L' ');
    if (f.size() < 4) return 2;
    if (f[1] == L"000000") info += "0 " + string(f[3].size(), '0') + "\t" + path + '\0';  // deleted
    else info += Narrow(f[1]) + " " + Narrow(f[3]) + "\t" + path + '\0';
  }
  bool ok = Git(top, L"read-tree " + Widen(base), nullptr, env).ok() && Git(top, L"update-index -z --index-info", &info, env).ok();
  string t1 = ok ? Hash(Git(top, L"write-tree", nullptr, env)) : string();
  DeleteFileW(index.c_str());
  DeleteFileW((index + L".lock").c_str());
  if (t1.empty()) return 2;
  // the swapped pair must carry exactly the same changes, the other way round
  string r1, r2;
  std::vector<std::pair<string, string>> v;
  if (!TreeChanges(top, base, t1, r1, v) || r1 != rawUpper || !TreeChanges(top, t1, upper.tree, r2, v) || r2 != rawLower) return 2;
  tree = t1;
  return 0;
}
}  // namespace

// The same dialog for others (the review notes)
bool PromptText(const wstring& title, const wstring& label, wstring& value) { return PromptMessage(title, label, value); }

struct ScmView::TidyPlan {
  int kind = 0;                  // 0 reword, 1 squash into the parent, 2 drop, 3 move up, 4 move down, 5 split
  wstring top, branch;           // repository, current branch (read from git)
  wstring abbrev, subject;       // the commit, as the history shows it
  string head, headTree;         // the tip the confirmation describes
  RawCommit target, parent;      // parent: squash only
  std::vector<RawCommit> range;  // the base (the target; its parent for a squash) and its descendants up to the tip,
                                 // parents before children
  int later = 0;                 // commits after the target that get new hashes
  int signedCount = 0;           // signed commits among those rewritten
  std::vector<wstring> refs;     // other branches / tags containing the rewritten commits
  wstring error;                 // why it cannot be done (the rest is incomplete then)
  // move: the pair (range[0] and range[1]; the parent is the lower one) and how they are swapped
  RawCommit lower, upper;
  wstring force;                 // move: "index" / "rebase" (test hook), else ""
  int route = 0;                 // move: 0 commit-tree (swapTree), 1 rebase; split: 0 the tip (reset only), 1 rebase
  int routeWhy = 0;              // move by rebase: 1 the changes conflict, 2 they cannot be exchanged without one
  string swapTree;               // move, route 0: upper's tree on lower's parent
};

int ScmView::PushedState(const wstring& hash) const {
  if (!state_ || !unpushed_.valid || !IEq(unpushed_.top, state_->top)) return -1;
  if (unpushed_.set.count(hash)) return 0;
  return unpushed_.capped ? -1 : 1;  // an ancestor of HEAD missing from the complete list: on a remote
}

void ScmView::TidyCommit(const LogCommit& c, int kind, const wstring& arg) {
  if (!state_ || !state_->repo || kind < 0 || kind > 5) return;
  if (busy_) return g_wb->Notify(L"请等待当前的 Git 操作完成。", 1);
  if (state_->op != git::Op::None) return g_wb->Notify(wstring(L"请先继续或中止进行中的") + git::OpName(state_->op) + L"。", 1);
  if (state_->detached) return g_wb->Notify(L"HEAD 处于分离状态：只能整理分支上的提交。", 1);
  // (the checks run on a worker thread and the dialogs pump messages: a second request in between would describe
  // a history the first is about to change)
  if (tidying_) return g_wb->Notify(L"请先完成正在进行的整理操作。", 1);
  if ((kind == 3 || kind == 4) && !arg.empty() && arg != L"index" && arg != L"rebase")
    return g_wb->Notify(L"moveup / movedown 的参数应为 index 或 rebase。", 2);
  tidying_ = true;
  auto p = std::make_shared<TidyPlan>();
  p->kind = kind, p->top = state_->top, p->abbrev = c.abbrev, p->subject = c.subject;
  if (kind == 3 || kind == 4) p->force = arg;
  wstring hash = c.hash;
  StartJob([this, p, hash, arg] {
    PrepareTidy(*p, hash);
    RunOnUI([this, p, arg] {
      // (another repository may have been selected meanwhile)
      if (state_ && IEq(state_->top, p->top)) ConfirmTidy(p, arg);
      tidying_ = false;  // from here on the busy state of the running operation guards
    });
  }, [this] {
    tidying_ = false;
    TellNoMemory(L"没有整理提交");
  });
}

void ScmView::PrepareTidy(TidyPlan& p, const wstring& hash) {
  const wstring& top = p.top;
  auto fail = [&p](const wstring& why) { p.error = why; };
  wstring sym = Trim(Widen(Git(top, L"symbolic-ref -q HEAD").out));
  if (!IStarts(sym, L"refs/heads/")) return fail(L"HEAD 处于分离状态：只能整理分支上的提交。");
  p.branch = sym.substr(11);
  // an operation stopped half way (the view's state may be a moment old)
  ProcResult gp = Git(top, L"rev-parse --git-path rebase-merge --git-path rebase-apply --git-path MERGE_HEAD --git-path CHERRY_PICK_HEAD"
                           L" --git-path REVERT_HEAD");
  for (auto& l : Split(Widen(gp.out), L'\n')) {
    wstring t = Trim(l);
    if (t.empty()) continue;
    wstring abs = t.size() > 1 && (t[1] == L':' || t[0] == L'/' || t[0] == L'\\') ? t : PathJoin(top, t);
    if (IsDir(abs) || IsFile(abs)) return fail(L"有进行中的合并、拣选、还原或变基：请先继续或中止它。");
  }
  p.head = Hash(Git(top, L"rev-parse --verify -q HEAD"));
  p.headTree = Hash(Git(top, L"rev-parse --verify -q HEAD^{tree}"));
  if (p.head.empty() || p.headTree.empty()) return fail(L"无法读取当前分支。");
  if (!Git(top, L"merge-base --is-ancestor " + hash + L" HEAD").ok())
    return fail(L"提交 " + p.abbrev + L" 不在当前分支 “" + p.branch + L"” 上。");
  std::vector<RawCommit> one;
  if (!ReadCommits(top, {Narrow(hash)}, one)) return fail(L"无法读取提交 " + p.abbrev + L"。");
  p.target = std::move(one[0]);
  static const wchar_t* kRoot[6] = {L"", L"这是仓库的第一个提交，没有可以合并进去的上一个提交。", L"不能丢弃仓库的第一个提交。",
                                    L"这是仓库的第一个提交，不能上移。", L"这是仓库的第一个提交，不能下移。", L"不能拆分仓库的第一个提交。"};
  static const wchar_t* kMerge[6] = {L"", L"合并提交有多个父提交，不能合并到上一个提交。", L"不能丢弃合并提交。", L"不能移动合并提交。",
                                     L"不能移动合并提交。", L"不能拆分合并提交。"};
  if (p.kind != 0 && p.target.parents.empty()) return fail(kRoot[p.kind]);
  if (p.kind != 0 && p.target.parents.size() > 1) return fail(kMerge[p.kind]);
  if (p.kind == 4 && p.target.hash == p.head) return fail(L"提交 " + p.abbrev + L" 已是分支上最新的提交，不能再下移。");
  // on a remote: whatever contains a commit contains its ancestors, so the base decides for the whole range
  auto onRemote = [&](const string& h) {
    return Trim(Widen(Git(top, L"for-each-ref --count=1 --contains " + Widen(h) + L" --format=%(refname:short) refs/remotes").out));
  };
  if (wstring r = onRemote(p.target.hash); !r.empty())
    return fail(L"提交 " + p.abbrev + L" 已推送到远程 (" + r + L")，改写它需要强制推送。\nGlance 只整理还没有推送的提交。");
  if (p.kind == 1) {
    if (!ReadCommits(top, {p.target.parents[0]}, one)) return fail(L"无法读取上一个提交。");
    p.parent = std::move(one[0]);
    if (wstring r = onRemote(p.parent.hash); !r.empty())
      return fail(L"上一个提交 " + Widen(p.parent.hash.substr(0, 7)) + L" 已推送到远程 (" + r +
                  L")，合并进去需要强制推送。\nGlance 只整理还没有推送的提交。");
  }
  if (p.kind == 3) {  // move up: swapped with the parent, which needs a parent of its own
    if (!ReadCommits(top, {p.target.parents[0]}, one)) return fail(L"无法读取上一个提交。");
    p.parent = std::move(one[0]);
    wstring pa = Widen(p.parent.hash.substr(0, 7));
    if (p.parent.parents.empty()) return fail(L"上一个提交 " + pa + L" 是仓库的第一个提交，不能与它交换顺序。");
    if (p.parent.parents.size() > 1) return fail(L"上一个提交 " + pa + L" 是合并提交，不能与它交换顺序。");
    if (wstring r = onRemote(p.parent.hash); !r.empty())
      return fail(L"上一个提交 " + pa + L" 已推送到远程 (" + r + L")，与它交换顺序需要强制推送。\nGlance 只整理还没有推送的提交。");
  }
  const string& base = p.kind == 1 || p.kind == 3 ? p.parent.hash : p.target.hash;
  // the commits to recreate: the base and every commit between it and the tip that descends from it
  ProcResult rl = Git(top, L"rev-list --topo-order --reverse --ancestry-path " + Widen(base) + L"..HEAD");
  if (!rl.ok()) return fail(L"无法读取提交历史。");
  std::vector<string> hashes{base};
  for (auto& l : Split(Widen(rl.out), L'\n'))
    if (wstring h = Trim(l); !h.empty()) hashes.push_back(Narrow(h));
  if (hashes.size() > 5000) return fail(Format(L"之后有 %d 个提交，太多了：请在终端中用 git rebase 处理。", (int)hashes.size() - 1));
  if (!ReadCommits(top, hashes, p.range)) return fail(L"无法读取提交。");
  bool merges = false;
  for (auto& c : p.range) merges = merges || c.parents.size() > 1;
  // drop replays the later commits with `rebase`, which would flatten merges
  if (p.kind == 2 && merges)
    return fail(L"从此提交到分支末端之间有合并提交：丢弃它需要重放这些合并，Glance 不做这种变基。\n可以在终端中使用 git rebase --rebase-merges。");
  // (moving and splitting may replay the later commits the same way)
  if ((p.kind == 3 || p.kind == 4) && merges)
    return fail(L"从这两个提交到分支末端之间有合并提交：交换顺序可能需要重放这些合并，Glance 不做这种变基。\n"
                L"可以在终端中使用 git rebase -i --rebase-merges。");
  if (p.kind == 5 && merges)
    return fail(L"从此提交到分支末端之间有合并提交：拆分它需要重放这些合并，Glance 不做这种变基。\n可以在终端中使用 git rebase -i --rebase-merges。");
  if (p.kind == 3 || p.kind == 4) {
    // the pair, parent first; with no merges the range is a straight line
    if (p.range.size() < 2 || p.range[1].parents.size() != 1 || p.range[1].parents[0] != p.range[0].hash ||
        (p.kind == 3 && p.range[1].hash != p.target.hash))
      return fail(L"无法确定要交换的两个提交。");
    p.lower = p.range[0], p.upper = p.range[1];
  }
  if (p.kind == 1)
    for (size_t i = 1; i < p.range.size(); i++)
      if (p.range[i].hash != p.target.hash &&
          std::find(p.range[i].parents.begin(), p.range[i].parents.end(), p.parent.hash) != p.range[i].parents.end())
        return fail(L"上一个提交还被其他提交 (通过合并) 引用，不能安全地把此提交合并进去。");
  p.later = (int)p.range.size() - (p.kind == 1 || p.kind == 3 || p.kind == 4 ? 2 : 1);
  for (size_t i = p.kind == 2 ? 1 : 0; i < p.range.size(); i++) p.signedCount += p.range[i].sig;
  // other branches and tags that contain rewritten commits: they keep pointing at the old ones
  for (auto& l : Split(Widen(Git(top, L"for-each-ref --contains " + Widen(base) + L" --format=%(refname) refs/heads refs/tags").out), L'\n')) {
    wstring r = Trim(l);
    if (r.empty() || r == sym) continue;
    if (IStarts(r, L"refs/heads/")) p.refs.push_back(L"分支 " + r.substr(11));
    else if (IStarts(r, L"refs/tags/")) p.refs.push_back(L"标签 " + r.substr(10));
  }
  if (p.kind == 2 && !Trim(Widen(Git(top, L"status --porcelain --untracked-files=no").out)).empty())
    return fail(L"有尚未提交的更改 (已修改或已暂存的文件)。丢弃提交要通过变基重放之后的提交，需要干净的工作区：\n请先提交或储藏这些更改。");
  if (p.kind == 3 || p.kind == 4) {
    p.routeWhy = SwapTree(top, p.lower, p.upper, p.force, p.swapTree);
    p.route = p.routeWhy == 0 ? 0 : 1;
    if (p.route == 1 && Dirty(top))
      return fail(wstring(p.routeWhy == 1 ? L"这两个提交修改了相同的位置，交换后会出现冲突" : L"这两个提交修改了相同的文件") +
                  L"：交换顺序要通过变基重新应用它们，需要干净的工作区。\n有尚未提交的更改 (已修改或已暂存的文件)：请先提交或储藏这些更改。");
  }
  if (p.kind == 5) {
    p.route = p.target.hash == p.head ? 0 : 1;
    if (Dirty(top))
      return fail(L"有尚未提交的更改 (已修改或已暂存的文件)。拆分提交会把它的更改放回工作区，需要干净的工作区 (未跟踪的文件不影响)：\n"
                  L"请先提交或储藏这些更改。");
  }
}

void ScmView::ConfirmTidy(std::shared_ptr<TidyPlan> pp, const wstring& arg) {
  TidyPlan& p = *pp;
  if (!p.error.empty()) {
    if (p.error.find(L'\n') == wstring::npos) return g_wb->Notify(p.error, 1);
    g_wb->Notify(SubjectOf(Narrow(p.error)), 1);
    g_wb->Ask(p.error, MB_OK | MB_ICONINFORMATION);
    return;
  }
  if (busy_) return g_wb->Notify(L"请等待当前的 Git 操作完成。", 1);
  auto stillHere = [this, &p] { return state_ && state_->repo && IEq(state_->top, p.top); };
  const RawCommit& t = p.target;
  wstring what = p.abbrev + L" “" + p.subject + L"”";
  string msg;
  if (p.kind == 0) {
    wstring v = arg;
    if (v.empty()) {
      v = ForEdit(t.message);
      if (!PromptMessage(L"修改提交消息", L"提交 " + p.abbrev + L" 的新消息 (第一行是标题):", v) || !stillHere()) return;
    }
    msg = CleanMessage(v);
    if (msg.empty()) return g_wb->Notify(L"提交消息不能为空，没有做任何更改。", 1);
    if (msg == t.message || msg == CleanMessage(Widen(t.message))) return g_wb->Notify(L"提交消息没有变化，没有做任何更改。");
  } else if (p.kind == 1) {
    string both = JoinMessages(p.parent.message, t.message);
    if (arg == L"parent") msg = p.parent.message;
    else if (arg == L"this") msg = t.message;
    else if (arg == L"both") msg = both;
    else if (!arg.empty()) return g_wb->Notify(L"squash 的参数应为 parent、this 或 both。", 2);
    else {
      std::vector<std::pair<wstring, wstring>> presets = {
          {L"上一个提交的消息", ForEdit(p.parent.message)}, {L"此提交的消息", ForEdit(t.message)}, {L"两者合并", ForEdit(both)}};
      wstring v = presets[2].second;
      if (!PromptMessage(L"合并到上一个提交", L"合并后的提交消息 (可用上面的按钮选择):", v, presets) || !stillHere()) return;
      // a preset left as it is: its exact bytes
      wstring n = StripCR(v);
      if (n == StripCR(presets[0].second)) msg = p.parent.message;
      else if (n == StripCR(presets[1].second)) msg = t.message;
      else if (n == StripCR(presets[2].second)) msg = both;
      else msg = CleanMessage(v);
    }
    if (Trim(Widen(msg)).empty()) return g_wb->Notify(L"提交消息不能为空，没有做任何更改。", 1);
  }
  // what happens, plainly
  wstring q;
  wstring branch = L"“" + p.branch + L"”";
  if (p.kind == 0) {
    q = L"修改提交 " + what + L" 的消息？\n\n新消息：" + QuoteMessage(msg) + L"\n\n";
    q += p.later > 0 ? Format(L"之后的 %d 个提交将获得新的哈希 (内容、作者和时间不变)。", p.later) : wstring(L"这是分支上最新的提交。");
    q += L"\n文件内容不变，工作区和暂存区不受影响。";
  } else if (p.kind == 1) {
    wstring ps = SubjectOf(p.parent.message);
    q = L"将提交 " + what + L" 合并到上一个提交 " + Widen(p.parent.hash.substr(0, 7)) + L" “" + ps + L"”？\n\n" +
        L"两个提交合为一个，包含两者的更改；作者和作者日期沿用上一个提交的。提交消息：" + QuoteMessage(msg) + L"\n\n";
    if (p.later > 0) q += Format(L"之后的 %d 个提交将获得新的哈希 (内容、作者和时间不变)。\n", p.later);
    q += L"文件内容不变，工作区和暂存区不受影响。";
  } else if (p.kind == 2) {
    q = L"丢弃提交 " + what + L"？\n\n它带来的更改将从分支 " + branch + L" 上移除 (通过变基实现)。";
    q += p.later > 0 ? Format(L"\n之后的 %d 个提交会重新应用并获得新的哈希；如果它们依赖被丢弃的更改，会出现冲突：解决后点击“继续”，或点击“中止”恢复原状。",
                              p.later)
                     : wstring(L"\n这是分支上最新的提交，工作区中的文件会恢复到它之前的状态。");
  } else if (p.kind == 3 || p.kind == 4) {
    const RawCommit& o = p.kind == 3 ? p.lower : p.upper;
    wstring other = Widen(o.hash.substr(0, 7)) + L" “" + SubjectOf(o.message) + L"”";
    q = L"将提交 " + what + (p.kind == 3 ? L" 上移，与上一个提交 " : L" 下移，与下一个提交 ") + other + L" 交换顺序？\n\n" +
        L"两个提交各自的更改、作者、作者日期和消息不变，只是先后顺序互换。";
    if (p.route == 0) {
      q += L"\n两者的更改可以直接互换：只重建提交对象，不会改动工作区和暂存区 (有尚未提交的更改也没关系)。";
      if (p.later > 0) q += Format(L"\n之后的 %d 个提交将获得新的哈希 (内容、作者和时间不变)。", p.later);
      q += L"\n分支末端的文件内容不变。";
    } else {
      q += p.routeWhy == 1 ? L"\n\n⚠ 两个提交修改了相同的位置，交换后会出现冲突。将通过变基进行 (需要干净的工作区)：变基会在冲突处暂停，"
                             L"解决后点击“继续”，或点击“中止”恢复原状。"
                           : L"\n\n两个提交修改了相同的文件，将通过变基重新应用它们：需要干净的工作区，可能出现冲突：解决后点击“继续”，"
                             L"或点击“中止”恢复原状。";
      if (p.later > 0) q += Format(L"\n之后的 %d 个提交也会重新应用并获得新的哈希。", p.later);
    }
  } else if (p.kind == 5 && p.route == 0) {
    q = L"拆分提交 " + what + L"？\n\n这是分支上最新的提交：将撤销它 (git reset)，它的更改变为未暂存的更改 (文件内容不变)，"
        L"原提交消息放入提交框。\n然后分几次暂存并提交这些更改即可。";
  } else if (p.kind == 5) {
    q = L"拆分提交 " + what + L"？\n\n将通过变基回到这个提交并撤销它 (git reset)：它的更改变为未暂存的更改，原提交消息放入提交框。\n" +
        Format(L"然后分几次暂存并提交这些更改，最后点击变基横幅中的“继续”：之后的 %d 个提交会重新应用并获得新的哈希。", p.later) +
        L"\n在此之前随时可以点击“中止”，恢复到拆分之前的状态。";
  }
  if (!p.refs.empty()) q += L"\n\n⚠ 以下分支或标签包含被改写的提交，之后仍指向旧的提交：" + NameList(p.refs);
  if (p.signedCount > 0) q += Format(L"\n\n⚠ 其中 %d 个提交带有 GPG 签名，改写后的提交没有签名。", p.signedCount);
  q += L"\n\n旧的提交不会立即删除，仍可通过 reflog (git reflog) 找回。";
  UINT flags = p.kind == 2 ? MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2
               : (p.kind == 3 || p.kind == 4) && p.routeWhy == 1 ? MB_OKCANCEL | MB_ICONWARNING
                                                                  : MB_OKCANCEL | MB_ICONQUESTION;
  if (g_wb->Ask(q, flags) != IDOK || !stillHere()) return;
  if (busy_) return g_wb->Notify(L"请等待当前的 Git 操作完成。", 1);
  static const wchar_t* kVerb[6] = {L"修改提交消息", L"合并提交", L"丢弃提交", L"上移提交", L"下移提交", L"拆分提交"};
  g_wb->Notify(L"正在" + wstring(kVerb[p.kind]) + L" " + p.abbrev + L"...");
  int kind = p.kind, later = p.later, route = p.route;
  wstring abbrev = p.abbrev, top = p.top, message = ForEdit(p.target.message);
  Background([pp, msg] { return ApplyTidy(*pp, msg); }, [this, kind, later, abbrev, route, top, message](const ProcResult& r) {
    wstring rest = later > 0 ? Format(L"，%d 个后续提交已重写", later) : wstring();
    // how it was done, for the status text (and tests)
    wstring how = kind == 3 || kind == 4 ? (route == 0 ? L" (未改动工作区)" : L" (通过变基)") : L"";
    if (r.code == kMoved) return g_wb->Notify(L"分支在此期间有了新的变化，已取消，没有做任何更改。请重新操作。", 2);
    if (r.code == kPushed) return g_wb->Notify(L"提交在此期间已推送到远程，已取消，没有做任何更改。", 2);
    if (r.code == kDirty) return g_wb->Notify(L"有尚未提交的更改，已取消：请先提交或储藏这些更改。", 2);
    if (r.code == kTreeDiffers || r.code == kNoTip) return g_wb->Notify(L"改写后的结果与原来的不一致，已取消，分支没有移动。", 2);
    if (r.code == kNoStop)
      return g_wb->Notify(L"拆分 " + abbrev + L" 时，变基没有按预期停在这个提交上：请检查仓库的状态，或点击“中止”恢复原状。", 2);
    if (r.ok()) {
      if (kind == 0) return g_wb->Notify(L"已修改提交消息" + rest);
      if (kind == 1) return g_wb->Notify(L"已将 " + abbrev + L" 合并到上一个提交" + rest);
      if (kind == 3 || kind == 4) return g_wb->Notify(L"已将 " + abbrev + (kind == 3 ? L" 上移" : L" 下移") + how + rest);
      if (kind == 5 && route == 0) {
        // the message back in the box, for the first piece (unless one is being written already)
        if (msg_ && state_ && IEq(state_->top, top) && Trim(msg_->Text()).empty()) msg_->SetText(message);
        return g_wb->Notify(L"已拆开提交 " + abbrev + L" (分支最新的提交，未使用变基)：它的更改已变为未暂存的更改，原提交消息在提交框中。分几次暂存并提交即可。");
      }
      if (kind == 5)
        return g_wb->Notify(L"正在拆分提交 " + abbrev + L" (通过变基)：分几次暂存并提交这些更改，然后点击“继续”；或点击“中止”恢复原状。");
      return g_wb->Notify(L"已丢弃提交 " + abbrev + rest);
    }
    if ((kind == 2 || kind == 3 || kind == 4) && Widen(r.out + r.err).find(L"CONFLICT") != wstring::npos) {
      if (kind == 2)
        return g_wb->Notify(L"丢弃 " + abbrev + L" 后，重新应用之后的提交时出现冲突，变基已暂停：解决冲突后点击“继续”，或点击“中止”恢复原状。", 1);
      return g_wb->Notify(wstring(kind == 3 ? L"上移 " : L"下移 ") + abbrev + L" (通过变基) 时出现冲突，变基已暂停：解决冲突后点击“继续”，或点击“中止”恢复原状。", 1);
    }
    ReportFailure(wstring(kVerb[kind]) + L" " + abbrev + L" 失败", r);
  });
}

ProcResult ScmView::ApplyTidy(const TidyPlan& p, const string& message) {
  const wstring& top = p.top;
  const string& base = p.range[0].hash;
  // the tip and branch the confirmation described; still on no remote
  if (Trim(Widen(Git(top, L"symbolic-ref -q HEAD").out)) != L"refs/heads/" + p.branch || Hash(Git(top, L"rev-parse --verify -q HEAD")) != p.head)
    return Outcome(kMoved);
  if (!Trim(Widen(Git(top, L"for-each-ref --count=1 --contains " + Widen(base) + L" refs/remotes").out)).empty()) return Outcome(kPushed);
  if (p.kind == 2) {
    if (!Trim(Widen(Git(top, L"status --porcelain --untracked-files=no").out)).empty()) return Outcome(kDirty);
    // no autostash (the tree is clean anyway), no other branch moved along (rebase.updateRefs)
    wstring t = Widen(p.target.hash);
    ProcResult r = Git(top, L"rebase --no-autostash --no-update-refs --onto " + t + L"^ " + t);
    if (!r.ok() && r.err.find("no-update-refs") != string::npos)  // git before 2.38
      r = Git(top, L"rebase --no-autostash --onto " + t + L"^ " + t);
    return r;
  }
  if (p.kind == 5) return ApplySplit(p);
  if ((p.kind == 3 || p.kind == 4) && p.route == 1) {
    if (Dirty(top)) return Outcome(kDirty);
    string todo = "pick " + p.upper.hash + "\npick " + p.lower.hash + "\n";
    for (size_t i = 2; i < p.range.size(); i++) todo += "pick " + p.range[i].hash + "\n";
    return RebaseTodo(top, p.lower.parents[0], todo);
  }
  if (p.kind == 3 || p.kind == 4) {
    // The pair made again in the other order: upper's changes first (the tree worked out beforehand), then
    // lower's, which gives upper's old tree back; every later commit keeps its tree, message and identities.
    // Authors and author dates stay; the two swapped commits get the user as committer, now (as a rebase
    // would). Nothing in the index or the working tree is touched.
    std::unordered_map<string, string> now;  // old hash -> new hash (upper -> the new lower: the pair's new top)
    auto make = [&](const RawCommit& x, const string& tree, const std::vector<string>& parents, bool fresh, string& out) {
      std::vector<wstring> env;
      if (!AddIdent(env, x.author, L"AUTHOR") || (!fresh && !AddIdent(env, x.committer, L"COMMITTER"))) {
        ProcResult bad;
        bad.code = 1;
        bad.err = "cannot read the author or committer of commit " + x.hash.substr(0, 7);
        return bad;
      }
      wstring enc = x.encoding.empty() ? wstring(L"UTF-8") : Widen(x.encoding);
      wstring args = L"-c i18n.commitEncoding=" + QuoteArg(enc) + L" commit-tree " + Widen(tree);
      for (auto& par : parents) {
        auto it = now.find(par);
        args += L" -p " + Widen(it == now.end() ? par : it->second);
      }
      ProcResult r = Git(top, args, &x.message, env);
      out = Hash(r);
      if (out.empty() && r.ok()) r = Outcome(kNoTip);
      return r;
    };
    string a, b;
    if (ProcResult r = make(p.upper, p.swapTree, p.lower.parents, true, b); b.empty()) return r;
    if (ProcResult r = make(p.lower, p.upper.tree, {b}, true, a); a.empty()) return r;
    now[p.upper.hash] = a;
    for (size_t i = 2; i < p.range.size(); i++) {
      string h;
      if (ProcResult r = make(p.range[i], p.range[i].tree, p.range[i].parents, false, h); h.empty()) return r;
      now[p.range[i].hash] = h;
    }
    auto it = now.find(p.head);
    if (it == now.end()) return Outcome(kNoTip);
    string tip = it->second;
    if (Hash(Git(top, L"rev-parse --verify -q " + Widen(tip) + L"^{tree}")) != p.headTree) return Outcome(kTreeDiffers);
    job::Critical may;  // (the step that counts, and what it is reported from)
    wstring why = (p.kind == 3 ? L"glance: move up " : L"glance: move down ") + p.abbrev;
    ProcResult u = Git(top, L"update-ref -m " + QuoteArg(why) + L" " + QuoteArg(L"refs/heads/" + p.branch) + L" " + Widen(tip) + L" " +
                                Widen(p.head));
    if (!u.ok() && Hash(Git(top, L"rev-parse --verify -q " + QuoteArg(L"refs/heads/" + p.branch))) != p.head) return Outcome(kMoved);
    if (u.ok()) u.out = tip;
    return u;
  }
  // Reword / squash: the commit objects are made again with commit-tree, every later one on the new parent,
  // with its own tree, message bytes and identities; nothing in the index or the working tree is touched.
  std::unordered_map<string, string> now;  // old hash -> new hash
  for (auto& x : p.range) {
    if (p.kind == 1 && x.hash == p.parent.hash) continue;  // folded into the new commit
    bool edited = x.hash == p.target.hash;
    bool squash = edited && p.kind == 1;
    std::vector<wstring> env;
    // the squashed pair keeps the parent's author; the edited commit gets the user as committer, now
    // (an identity that cannot be read back must not silently become the user's own)
    if (!AddIdent(env, squash ? p.parent.author : x.author, L"AUTHOR") || (!edited && !AddIdent(env, x.committer, L"COMMITTER"))) {
      ProcResult bad;
      bad.code = 1;
      bad.err = "cannot read the author or committer of commit " + x.hash.substr(0, 7);
      return bad;
    }
    wstring enc = edited || x.encoding.empty() ? wstring(L"UTF-8") : Widen(x.encoding);
    wstring args = L"-c i18n.commitEncoding=" + QuoteArg(enc) + L" commit-tree " + Widen(x.tree);
    for (auto& par : squash ? p.parent.parents : x.parents) {
      auto it = now.find(par);
      args += L" -p " + Widen(it == now.end() ? par : it->second);
    }
    ProcResult r = Git(top, args, edited ? &message : &x.message, env);
    string h = Hash(r);
    if (h.empty()) return r.ok() ? Outcome(kNoTip) : r;
    now[x.hash] = h;
  }
  auto it = now.find(p.head);
  if (it == now.end()) return Outcome(kNoTip);
  string tip = it->second;
  if (Hash(Git(top, L"rev-parse --verify -q " + Widen(tip) + L"^{tree}")) != p.headTree) return Outcome(kTreeDiffers);
  // compare-and-swap: refused when the branch moved since it was read
  job::Critical may;  // (the step that counts, and what it is reported from)
  wstring why = (p.kind == 0 ? L"glance: reword " : L"glance: squash ") + p.abbrev;
  ProcResult u = Git(top, L"update-ref -m " + QuoteArg(why) + L" " + QuoteArg(L"refs/heads/" + p.branch) + L" " + Widen(tip) + L" " +
                              Widen(p.head));
  if (!u.ok() && Hash(Git(top, L"rev-parse --verify -q " + QuoteArg(L"refs/heads/" + p.branch))) != p.head) return Outcome(kMoved);
  if (u.ok()) u.out = tip;
  return u;
}

// Splitting a commit: its changes become changes in the working tree on top of its parent (files it added are
// intent-to-add entries, so none of them is left behind unnoticed), for the user to commit in pieces. At the
// tip that is all (the branch moves with a compare-and-swap first); deeper, an interactive rebase stops at the
// commit with `edit` first, and a marker next to git's files tells the view what the stop is for.
ProcResult ScmView::ApplySplit(const TidyPlan& p) {
  const wstring& top = p.top;
  if (Dirty(top)) return Outcome(kDirty);
  const string& parent = p.target.parents[0];
  job::Critical may;  // (steps that belong together)
  if (p.route == 0) {
    wstring why = L"glance: split " + p.abbrev;
    ProcResult u = Git(top, L"update-ref -m " + QuoteArg(why) + L" " + QuoteArg(L"refs/heads/" + p.branch) + L" " + Widen(parent) + L" " +
                                Widen(p.head));
    if (!u.ok()) return Hash(Git(top, L"rev-parse --verify -q " + QuoteArg(L"refs/heads/" + p.branch))) != p.head ? Outcome(kMoved) : u;
    return Git(top, L"reset -q -N HEAD");  // the index to the parent's tree, the files as they are
  }
  string todo = "edit " + p.target.hash + "\n";
  for (size_t i = 1; i < p.range.size(); i++) todo += "pick " + p.range[i].hash + "\n";
  ProcResult r = RebaseTodo(top, parent, todo);
  if (!r.ok()) return r;
  // stopped at the commit (git names the commit it would amend)
  wstring rm = GitPathOf(top, L"rebase-merge");
  string amend;
  if (!rm.empty()) ReadAll(rm + L"\\amend", amend, 4096);
  while (!amend.empty() && (amend.back() == '\n' || amend.back() == '\r' || amend.back() == ' ')) amend.pop_back();
  string head = Hash(Git(top, L"rev-parse --verify -q HEAD"));
  if (rm.empty() || !IsDir(rm) || head.empty() || amend != head || Hash(Git(top, L"rev-parse --verify -q HEAD^{tree}")) != p.target.tree)
    return Outcome(kNoStop);
  // "<commit>\n<size of done>\n<message>" (git::State::opSplit); without it the banner is a plain rebase one
  string mk = p.target.hash + "\n" + std::to_string(FileSize(rm + L"\\done")) + "\n" + p.target.message;
  WriteAtomic(rm + L"\\glance-split", mk);
  return Git(top, L"reset -q -N HEAD^");
}

// ---------------------------------------------------------------- commit options (the commit button's drop-down)
namespace {
constexpr UINT kOptCommit = 1, kOptCommitPush = 2, kOptAmend = 3, kOptAmendNoEdit = 4, kOptSignoff = 5, kOptNoVerify = 6;
constexpr int kHeadMoved = -1030, kNothingStaged = -1031;  // outcomes of the commit work besides git's exit codes

bool OptSignoff() { return settings::GetBool(L"scm", L"commitSignoff", false); }
bool OptNoVerify() { return settings::GetBool(L"scm", L"commitNoVerify", false); }

wstring ToCRLF(const wstring& s) {
  wstring r;
  for (wchar_t ch : StripCR(s)) {
    if (ch == L'\n') r += L'\r';
    r += ch;
  }
  return r;
}

// A commit message as --cleanup=whitespace leaves it, for comparing two of them.
wstring NormMessage(const wstring& m) {
  wstring r;
  for (auto& line : Split(StripCR(m), L'\n')) {
    wstring l = line;
    while (!l.empty() && iswspace(l.back())) l.pop_back();
    r += l + L"\n";
  }
  return Trim(r);
}

// Terminal escape sequences (colors, cursor movement: linters print them) taken out of a hook's output.
wstring StripAnsi(const wstring& s) {
  wstring r;
  r.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] != 0x1b) {
      r += s[i];
      continue;
    }
    if (i + 1 < s.size() && s[i + 1] == L'[') {  // CSI: parameters up to a final byte
      i += 2;
      while (i < s.size() && !(s[i] >= 0x40 && s[i] <= 0x7e)) i++;
    } else if (i + 1 < s.size() && s[i + 1] == L']') {  // OSC: up to BEL or ESC backslash
      i += 2;
      while (i < s.size() && s[i] != 7 && s[i] != 0x1b) i++;
      if (i < s.size() && s[i] == 0x1b) i++;
    } else i++;  // a two-character sequence
  }
  return r;
}

// A hook's output for the dialog: plain text, CRLF, the last lines of a very long one.
wstring HookOutput(const ProcResult& r) {
  wstring all = StripAnsi(StripCR(Widen(r.err)));
  if (wstring o = Trim(StripAnsi(StripCR(Widen(r.out)))); !o.empty()) all += L"\n" + o;
  auto lines = Split(all, L'\n');
  while (!lines.empty() && Trim(lines.back()).empty()) lines.pop_back();
  size_t first = 0;
  while (first < lines.size() && Trim(lines[first]).empty()) first++;
  constexpr size_t kMax = 400;
  wstring s;
  if (lines.size() - first > kMax) {
    s = Format(L"… (省略了前面 %d 行)\r\n", (int)(lines.size() - first - kMax));
    first = lines.size() - kMax;
  }
  for (size_t i = first; i < lines.size(); i++) s += lines[i] + L"\r\n";
  if (s.size() > 60000) s = L"…" + s.substr(s.size() - 60000);
  return Trim(s).empty() ? wstring(L"(钩子没有输出)") : s;
}

// The commit hook a failed `git commit` stopped in, from its GIT_TRACE output: the last one git started
// ("trace: run_command: GIT_INDEX_FILE=.git/index .git/hooks/pre-commit").
wstring HookFromTrace(const string& trace) {
  static const char* kHooks[] = {"pre-commit", "prepare-commit-msg", "commit-msg"};
  wstring hook;
  size_t pos = 0;
  while (pos < trace.size()) {
    size_t eol = trace.find('\n', pos);
    if (eol == string::npos) eol = trace.size();
    std::string_view line(trace.data() + pos, eol - pos);
    pos = eol + 1;
    size_t at = line.find("trace: run_command: ");
    if (at == string::npos) continue;
    line.remove_prefix(at + 20);
    // the hook's path is the first word naming one (environment assignments come before it, arguments after)
    size_t i = 0;
    while (i < line.size()) {
      while (i < line.size() && line[i] == ' ') i++;
      size_t j = i;
      while (j < line.size() && line[j] != ' ') j++;
      string w(line.substr(i, j - i));
      std::erase_if(w, [](char ch) { return ch == '\'' || ch == '"' || ch == '\r'; });
      size_t sl = w.find_last_of("/\\");
      string base = sl == string::npos ? w : w.substr(sl + 1);
      bool found = false;
      for (auto* h : kHooks)
        if (base == h) hook = Widen(base), found = true;
      if (found) break;
      i = j;
    }
  }
  return hook;
}

// A failure git reports itself (not a hook's refusal): git's own errors exit with 128, a failed hook makes it exit
// with 1; with 1, the few things git says itself.
bool GitOwnFailure(const ProcResult& r) {
  if (r.code != 1) return true;
  string all = r.out + "\n" + r.err;
  for (const char* m : {"nothing to commit", "no changes added to commit", "nothing added to commit",
                        "Aborting commit due to empty commit message"})
    if (all.find(m) != string::npos) return true;
  return false;
}

wstring TracePath() {
  static std::atomic<int> n{0};
  wchar_t dir[MAX_PATH + 1] = {};
  GetTempPathW(MAX_PATH, dir);
  return Format(L"%sglance-commit-%lu-%d.trace", dir, GetCurrentProcessId(), ++n);
}

// Read-only, scrollable text (a hook's output) under a line of explanation, with a note below it.
void ShowTextDialog(const wstring& title, const wstring& label, const wstring& text, const wstring& note) {
  static bool reg = false;
  if (!reg) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = job::UiProc<MsgPromptProc>;
    wc.hInstance = g_hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"GlancePromptText";
    RegisterClassW(&wc);
    reg = true;
  }
  HWND owner = g_wb->hwnd;
  MsgPrompt st;
  st.scale.dpi = g_wb->dpi;
  auto P = [&](int v) { return st.scale.P(v); };
  const int cw = 640, editY = 38, editH = 280, noteY = editY + editH + 10, noteH = 58, btnY = noteY + noteH + 8,
            total = btnY + 28 + 14;
  RECT wr;
  GetWindowRect(owner, &wr);
  RECT rc{0, 0, P(cw), P(total)};
  // (the frame is the monitor's: with --test-dpi only the contents follow the test scale)
  AdjustWindowRectExForDpi(&rc, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME, GetDpiForWindow(owner));
  int w = rc.right - rc.left, h = rc.bottom - rc.top;
  int x = wr.left + (wr.right - wr.left - w) / 2, y = wr.top + P(80);
  HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"GlancePromptText", title.c_str(), WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, w, h,
                             owner, nullptr, g_hInst, nullptr);
  if (!dlg) return;
  SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)&st);
  DarkTitle(dlg, g_theme.dark);
  auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id) {
    return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, dlg, (HMENU)(INT_PTR)id, g_hInst, nullptr);
  };
  st.scale.Add(make(L"STATIC", label.c_str(), SS_ENDELLIPSIS, 0), 16, 12, cw - 32, 20);
  st.edit = make(L"EDIT", L"", WS_TABSTOP | WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 100);
  SendMessageW(st.edit, EM_SETLIMITTEXT, 1 << 20, 0);
  SetWindowTextW(st.edit, text.c_str());
  st.scale.Add(st.edit, 16, editY, cw - 32, editH, true, 6);
  st.scale.Add(make(L"STATIC", note.c_str(), 0, 0), 16, noteY, cw - 32, noteH);
  HWND close = st.scale.Add(make(L"BUTTON", L"关闭", WS_TABSTOP | BS_DEFPUSHBUTTON, IDOK), cw - 16 - 86, btnY, 86, 28);
  for (auto& it : st.scale.items)
    if (g_theme.dark) SetWindowTheme(it.h, L"DarkMode_Explorer", nullptr);
  EnableWindow(owner, FALSE);
  ShowWindow(dlg, SW_SHOW);
  SetFocus(close);
  MSG msg{};
  while (!st.done && GetMessageW(&msg, nullptr, 0, 0)) {
    if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
      SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
      continue;
    }
    if (msg.message == WM_KEYDOWN && msg.wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000) && msg.hwnd == st.edit) {
      SendMessageW(st.edit, EM_SETSEL, 0, -1);
      continue;
    }
    if (!IsDialogMessageW(dlg, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  EnableWindow(owner, TRUE);
  DestroyWindow(dlg);
  SetActiveWindow(owner);
  if (msg.message == WM_QUIT) PostQuitMessage((int)msg.wParam);
}
}  // namespace

struct ScmView::CommitReq {
  wstring top;
  int mode = kCommitPlain;
  string message;            // UTF-8, LF line ends ("" with --no-edit)
  wstring typed;             // the box's (trimmed) text the message came from; "" when it was not the box
  bool fromDialog = false;   // amend: the message was written in the dialog (the box was empty)
  bool stageAll = false;     // `add -A` first (the answer to "stage all and commit?")
  bool signoff = false, noVerify = false;
  bool messageOnly = false;  // amend with nothing staged
  wstring expectHead;        // amend: HEAD must still be this commit (full hash)
  wstring abbrev;            // amend: that commit, abbreviated
  // results, set on the worker thread
  wstring hook;       // the commit hook that refused the commit, "" when it was not a hook
  wstring newAbbrev;  // the commit made
  bool Amend() const { return mode == kCommitAmend || mode == kCommitAmendNoEdit; }
};

wstring ScmView::CommitButtonTip() const {
  wstring s = L"提交 (Ctrl+Enter)", opts;
  if (OptSignoff()) opts = L"添加 Signed-off-by";
  if (OptNoVerify()) opts += (opts.empty() ? L"" : L"、") + wstring(L"跳过提交钩子 (--no-verify)");
  return opts.empty() ? s : s + L"\n已启用：" + opts;
}

std::vector<ScmView::MenuItem> ScmView::CommitOptions() const {
  std::vector<MenuItem> v;
  auto add = [&](UINT id, const wchar_t* key, const wstring& text, const wstring& why, bool checked = false) {
    MenuItem it;
    it.id = id, it.key = key, it.text = why.empty() ? text : text + L" - " + why;
    it.enabled = why.empty(), it.checked = checked;
    v.push_back(std::move(it));
  };
  bool repo = state_ && state_->repo;
  wstring why = !repo ? L"当前文件夹不是 Git 仓库" : busy_ || amendPending_ ? L"请等待当前的 Git 操作完成" : L"";
  bool conflicts = repo && !GroupChanges(0).empty(), staged = repo && !GroupChanges(1).empty();
  wstring commitWhy = why;
  if (commitWhy.empty() && conflicts) commitWhy = L"有未解决的冲突";
  else if (commitWhy.empty() && state_->op == git::Op::Rebase && state_->opSplit.empty()) commitWhy = L"变基进行中";
  add(kOptCommit, L"commit", L"提交\tCtrl+Enter", commitWhy);
  wstring pushWhy = commitWhy;
  if (pushWhy.empty() && state_->detached) pushWhy = L"HEAD 处于分离状态";
  else if (pushWhy.empty() && state_->op == git::Op::Rebase) pushWhy = L"正在拆分提交";
  else if (pushWhy.empty() && IEq(rinfo_.top, state_->top) && rinfo_.remotes.empty()) pushWhy = L"没有配置远程";
  add(kOptCommitPush, L"commitpush", L"提交并推送", pushWhy);
  v.push_back(MenuItem{});
  wstring amendWhy = why;
  if (amendWhy.empty() && state_->unborn) amendWhy = L"还没有任何提交";
  else if (amendWhy.empty() && state_->op != git::Op::None)
    amendWhy = !state_->opSplit.empty() ? wstring(L"正在拆分提交") : wstring(L"正在") + git::OpName(state_->op);
  else if (amendWhy.empty() && conflicts) amendWhy = L"有未解决的冲突";
  // (nothing staged: amending changes only the message, and the item says so)
  add(kOptAmend, L"amend", staged || !amendWhy.empty() ? L"修改上次提交 (Amend)" : L"修改上次提交的消息 (Amend，没有暂存的更改)", amendWhy);
  wstring noEditWhy = amendWhy;
  if (noEditWhy.empty() && !staged) noEditWhy = L"没有暂存的更改";
  add(kOptAmendNoEdit, L"amendnoedit", L"修改上次提交，不改消息 (并入暂存的更改)", noEditWhy);
  v.push_back(MenuItem{});
  add(kOptSignoff, L"signoff", L"添加 Signed-off-by", L"", OptSignoff());
  add(kOptNoVerify, L"noverify", L"跳过提交钩子 (--no-verify)", L"", OptNoVerify());
  return v;
}

void ScmView::OpenCommitMenu(bool keyboard) {
  if (!state_ || !state_->repo || commitMenuOpen_) return;
  auto items = CommitOptions();
  HMENU m = CreatePopupMenu();
  for (auto& it : items) {
    if (it.text.empty()) AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    else AppendMenuW(m, MF_STRING | (it.enabled ? 0 : MF_GRAYED) | (it.checked ? MF_CHECKED : 0), it.id, it.text.c_str());
  }
  // below the button, right-aligned with it (above it when there is no room: the button stays visible)
  float by = InputTop() + inputH_ + 8;
  RECT ex{(LONG)Px(8), (LONG)Px(by), (LONG)Px(W() - 8), (LONG)Px(by + 28)};
  MapWindowPoints(hwnd, nullptr, (POINT*)&ex, 2);
  TPMPARAMS tp{sizeof(tp), ex};
  commitMenuOpen_ = true;
  HideTip();
  Invalidate();
  if (keyboard) PostMessageW(hwnd, WM_KEYDOWN, VK_DOWN, 0);  // the first item selected, as in menus opened by keyboard
  UINT cmd = (UINT)TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTALIGN | TPM_TOPALIGN | TPM_VERTICAL, ex.right, ex.bottom,
                                    hwnd, &tp);
  DestroyMenu(m);
  commitMenuOpen_ = false;
  Invalidate();
  if (cmd) RunCommitOption(cmd);
}

void ScmView::RunCommitOption(UINT id) {
  switch (id) {
    case kOptCommit: return CommitWith(kCommitPlain);
    case kOptCommitPush: return CommitWith(kCommitPush);
    case kOptAmend: return CommitWith(kCommitAmend);
    case kOptAmendNoEdit: return CommitWith(kCommitAmendNoEdit);
    case kOptSignoff: {
      bool on = !OptSignoff();
      settings::SetBool(L"scm", L"commitSignoff", on);
      g_wb->Notify(on ? L"之后的提交将添加 Signed-off-by 行。" : L"之后的提交不再添加 Signed-off-by 行。");
      break;
    }
    case kOptNoVerify: {
      bool on = !OptNoVerify();
      settings::SetBool(L"scm", L"commitNoVerify", on);
      g_wb->Notify(on ? L"之后的提交将跳过 pre-commit 和 commit-msg 钩子 (--no-verify)。" : L"之后的提交将照常运行提交钩子。", on ? 1 : 0);
      break;
    }
  }
  Invalidate();
}

void ScmView::CommitWith(int mode) {
  if (!state_ || !state_->repo) return;
  if (busy_ || amendPending_) return g_wb->Notify(kWait, 1);
  if (mode == kCommitAmend || mode == kCommitAmendNoEdit) return AmendCommit(mode == kCommitAmendNoEdit);
  bool push = mode == kCommitPush;
  wstring msg = Trim(msg_->Text());
  if (msg.empty()) {
    g_wb->Notify(L"请输入提交消息。", 1);
    msg_->Focus();
    return;
  }
  if (!GroupChanges(0).empty()) return g_wb->Notify(L"请先解决合并冲突。", 1);
  // git makes the commits of a rebase itself; a split stop is where the user makes the pieces
  if (state_->op == git::Op::Rebase && state_->opSplit.empty())
    return g_wb->Notify(L"变基进行中：解决冲突并暂存后，请点击“继续”。", 1);
  if (push && state_->detached) return g_wb->Notify(L"HEAD 处于分离状态，提交后没有可推送的分支。请先签出分支，或只提交。", 1);
  if (push && state_->op == git::Op::Rebase)
    return g_wb->Notify(L"正在拆分提交：变基完成之前不能推送。请先只提交，完成拆分后再推送。", 1);
  if (push && IEq(rinfo_.top, state_->top) && rinfo_.remotes.empty())
    return g_wb->Notify(L"此仓库没有配置远程，无法推送。请只提交，或先添加远程。", 1);
  bool anyStaged = !GroupChanges(1).empty();
  // finishing a merge needs a commit even when the resolution changed nothing (git decides for the others)
  bool finishing = state_->op == git::Op::Merge || state_->op == git::Op::CherryPick || state_->op == git::Op::Revert;
  wstring top = state_->top;
  if (!anyStaged && !(finishing && GroupChanges(2).empty())) {
    if (GroupChanges(2).empty()) return g_wb->Notify(L"没有可提交的更改。", 1);
    if (g_wb->Ask(L"没有暂存的更改。要暂存所有更改并直接提交吗？", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    // (the question pumps messages)
    if (!state_ || !IEq(state_->top, top)) return;
    if (busy_ || amendPending_) return g_wb->Notify(kWait, 1);
  }
  if (!anyStaged && finishing && GroupChanges(2).empty()) anyStaged = true;  // nothing to add: commit as is
  auto q = std::make_shared<CommitReq>();
  q->top = top;
  q->mode = mode;
  q->typed = msg;
  q->message = Narrow(StripCR(msg));
  q->stageAll = !anyStaged;
  q->signoff = OptSignoff();
  q->noVerify = OptNoVerify();
  RunCommit(q);
}

void ScmView::AmendCommit(bool noEdit) {
  const git::State& s = *state_;
  if (s.unborn) return g_wb->Notify(L"还没有任何提交，没有可以修改的上次提交。", 1);
  if (s.op != git::Op::None)
    return g_wb->Notify((!s.opSplit.empty() ? wstring(L"正在拆分提交") : wstring(L"正在") + git::OpName(s.op)) +
                            L"：请先完成或中止它，再修改上次提交。", 1);
  if (!GroupChanges(0).empty()) return g_wb->Notify(L"请先解决合并冲突。", 1);
  if (noEdit && GroupChanges(1).empty())
    return g_wb->Notify(L"没有暂存的更改。“修改上次提交，不改消息”把暂存的更改并入上次提交：请先暂存要并入的更改。", 1);
  wstring top = s.top;
  amendPending_ = true;
  Invalidate();
  struct Head {
    bool ok = false;
    wstring hash, abbrev, subject;
    string message;
    std::vector<wstring> remotes;  // remote-tracking branches that have the commit already
  };
  auto h = std::make_shared<Head>();
  StartJob([this, top, noEdit, h] {
    ProcResult r = Git(top, L"log -1 --format=%H%x00%h%x00%B HEAD");
    size_t a = r.out.find('\0'), b = a == string::npos ? a : r.out.find('\0', a + 1);
    if (r.ok() && b != string::npos) {
      h->ok = true;
      h->hash = Trim(Widen(r.out.substr(0, a)));
      h->abbrev = Trim(Widen(r.out.substr(a + 1, b - a - 1)));
      h->message = r.out.substr(b + 1);
      h->subject = SubjectOf(h->message);
      ProcResult c = Git(top, L"for-each-ref --count=6 --format=%(refname:short) --contains " + h->hash + L" refs/remotes");
      for (auto& l : Split(Widen(c.out), L'\n')) {
        wstring n = Trim(l);
        if (n.empty() || n.find(L'/') == wstring::npos || (n.size() > 5 && n.compare(n.size() - 5, 5, L"/HEAD") == 0)) continue;
        h->remotes.push_back(n);
      }
    }
    RunOnUI([this, top, noEdit, h] {
      amendPending_ = false;
      Invalidate();
      if (!state_ || !IEq(state_->top, top)) return;  // another repository was selected meanwhile
      if (!h->ok) return g_wb->Notify(L"还没有任何提交，没有可以修改的上次提交。", 1);
      if (busy_) return g_wb->Notify(kWait, 1);
      // the questions pump messages: a second request in between would amend twice
      amendPending_ = true;
      struct Pending {
        ScmView* v;
        ~Pending() { v->amendPending_ = false, v->Invalidate(); }
      } pending{this};
      if (!h->remotes.empty()) {
        wstring where;
        for (size_t i = 0; i < h->remotes.size() && i < 3; i++) where += (i ? L"、" : L"") + h->remotes[i];
        wstring q = L"上次提交 " + h->abbrev + L" “" + h->subject + L"” 已经推送到远程 (" + where + L")。\n\n" +
                    L"修改它会用一个新的提交替换它，本地分支将与远程分叉：之后只有强制推送才能更新远程，"
                    L"这会改写远程上的历史，可能影响基于它工作的其他人。\n\n仍要修改上次提交吗？";
        if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
        if (!state_ || !IEq(state_->top, top)) return;
      }
      bool staged = !GroupChanges(1).empty();
      wstring msg;
      bool fromDialog = false;
      if (!noEdit) {
        msg = Trim(msg_->Text());
        if (msg.empty()) {  // the box is empty: HEAD's message to confirm or edit
          wstring v = ToCRLF(Trim(Widen(h->message)));
          wstring label = staged ? L"提交 " + h->abbrev + L" 的消息 (可以修改)。确定后，暂存的更改将并入该提交:"
                                 : L"没有暂存的更改：只修改提交 " + h->abbrev + L" 的消息:";
          if (!PromptMessage(L"修改上次提交 (Amend)", label, v)) return;
          msg = Trim(v);
          fromDialog = true;
          if (msg.empty()) return g_wb->Notify(L"提交消息不能为空，没有做任何更改。", 1);
        }
      }
      // what the questions left: the same repository, nothing started in between
      if (!state_ || !IEq(state_->top, top) || !state_->repo) return;
      if (busy_) return g_wb->Notify(kWait, 1);
      if (state_->op != git::Op::None) return g_wb->Notify(L"仓库状态已经变化 (有进行中的操作)，修改上次提交已取消。", 1);
      staged = !GroupChanges(1).empty();
      if (noEdit && !staged) return g_wb->Notify(L"没有暂存的更改，没有做任何更改。", 1);
      if (!noEdit && !staged && !OptSignoff() && NormMessage(msg) == NormMessage(Widen(h->message)))
        return g_wb->Notify(L"没有暂存的更改，提交消息也没有变化：没有做任何更改。", 1);
      auto q = std::make_shared<CommitReq>();
      q->top = top;
      q->mode = noEdit ? kCommitAmendNoEdit : kCommitAmend;
      q->message = noEdit ? "" : Narrow(StripCR(msg));
      q->typed = fromDialog || noEdit ? L"" : msg;
      q->fromDialog = fromDialog;
      q->messageOnly = !staged;
      q->expectHead = h->hash;
      q->abbrev = h->abbrev;
      q->signoff = OptSignoff();
      q->noVerify = OptNoVerify();
      RunCommit(q);
    });
  }, [this] {
    amendPending_ = false;
    Invalidate();
    TellNoMemory(L"没有修改上次提交");
  });
}

void ScmView::RunCommit(std::shared_ptr<CommitReq> q) {
  amendPending_ = false;
  Background([q] {
    bool noEdit = q->mode == kCommitAmendNoEdit;
    if (q->Amend()) {
      // the commit the user confirmed: not another one that took its place meanwhile
      if (Trim(Widen(Git(q->top, L"rev-parse --verify -q HEAD").out)) != q->expectHead) return Outcome(kHeadMoved);
      if (noEdit && Git(q->top, L"diff --cached --quiet").code == 0) return Outcome(kNothingStaged);
    }
    if (q->stageAll) {
      ProcResult a = Git(q->top, L"add -A");
      if (!a.ok()) return a;
    }
    // whitespace: the message as typed (lines starting with '#' kept), trailing blanks and blank lines trimmed
    wstring args = L"commit --cleanup=whitespace";
    if (q->Amend()) args += L" --amend";  // (keeps the author; the committer is the current user)
    args += noEdit ? L" --no-edit" : L" -F -";
    if (q->signoff) args += L" --signoff";
    if (q->noVerify) args += L" --no-verify";
    // GIT_TRACE names the hooks git starts: when the commit fails, the last commit hook started refused it.
    // Hooks may take long (tests, formatters): a generous limit.
    wstring trace = TracePath();
    std::vector<wstring> env{L"GIT_TRACE=" + trace};
    ProcResult r = RunCapture(GitCmd(args), q->top, noEdit ? nullptr : &q->message, true, 10 * 60 * 1000, &env);
    // (what it is reported with: without memory for that the commit is still the one it is)
    job::Try([&] {
      string t;
      ReadAll(trace, t, 8 << 20);
      if (!r.ok() && !GitOwnFailure(r)) q->hook = HookFromTrace(t);
      if (r.ok()) q->newAbbrev = Trim(Widen(Git(q->top, L"rev-parse --short HEAD").out));
    });
    DeleteFileW(trace.c_str());
    return r;
  }, [this, q](const ProcResult& r) { FinishCommit(*q, r); });
}

void ScmView::FinishCommit(const CommitReq& q, const ProcResult& r) {
  bool here = state_ && IEq(state_->top, q.top);
  if (r.ok()) {
    // the box is emptied, unless something else was typed into it meanwhile
    if (!q.typed.empty()) {
      if (here) {
        if (Trim(msg_->Text()) == q.typed) msg_->SetText(L"");
      } else if (auto it = drafts_.find(Lower(q.top)); it != drafts_.end() && Trim(it->second) == q.typed) drafts_.erase(it);
    }
    wstring note = q.noVerify ? L" (已跳过提交钩子)" : L"";
    wstring now = q.newAbbrev.empty() ? L"" : L" " + q.newAbbrev;
    if (!q.Amend()) g_wb->Notify(L"已提交" + now + note);
    else if (q.messageOnly) g_wb->Notify(L"已修改上次提交的消息 (" + q.abbrev + L" →" + now + L")" + note);
    else g_wb->Notify(L"已将暂存的更改并入上次提交 (" + q.abbrev + L" →" + now + L")" + note);
    if (q.mode == kCommitPush) {
      if (here) Push();
      else g_wb->Notify(L"已提交" + now + L"。已切换到其他仓库，没有推送。", 1);
    }
    return;
  }
  // a message written in the amend dialog is not lost: it goes to the (still empty) box
  if (q.fromDialog && here && Trim(msg_->Text()).empty()) msg_->SetText(ToCRLF(Widen(q.message)));
  if (r.code == kHeadMoved) return g_wb->Notify(L"上次提交在此期间已经变化 (有了新的提交或其他操作)，修改已取消，没有做任何更改。", 2);
  if (r.code == kNothingStaged) return g_wb->Notify(L"没有暂存的更改，没有做任何更改。", 1);
  wstring what = q.Amend() ? L"修改上次提交失败" : L"提交失败";
  if (q.hook.empty()) return ReportFailure(what, r);
  wstring title = L"提交被 Git 钩子 (" + q.hook + L") 拒绝";
  g_wb->Notify(title, 2);
  wstring label = title + (q.Amend() ? L"，上次提交没有被修改。钩子的输出:" : L"，没有创建提交。钩子的输出:");
  wstring note = q.mode == kCommitAmendNoEdit ? L"按输出修正问题后再试，暂存的更改保持不变。" : L"按输出修正问题后再试，提交消息保留在提交框中。";
  if (q.hook == L"prepare-commit-msg") note += L"\n这个钩子在跳过提交钩子 (--no-verify) 时也会运行。";
  else note += L"\n如确需跳过 pre-commit 和 commit-msg 钩子：在提交按钮的下拉菜单中勾选“跳过提交钩子 (--no-verify)”。";
  ShowTextDialog(title, label, HookOutput(r), note);
}
