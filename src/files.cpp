#include "files.h"

#include <set>

#include "languages.h"
#include "proc.h"
#include "symbols.h"
#include "textio.h"

// How the list is kept up to date (Update):
// One worker at a time owns the list. It collects the changed paths until they pause, then works out which of them can
// matter by looking at the disk and the list alone: a file that is there and listed changed its content only, which
// costs nothing here. What is left becomes a few "scopes" (files or whole subtrees), whose entries are taken out of
// the list and replaced by what one `git ls-files -co --exclude-standard -- <scopes>` prints, or a walk of them where
// there is no repository: the same question a rebuild asks, so ignore rules and tracked files need no logic of their
// own. A new path is widened to its topmost directory with nothing listed under it, so that a build filling an ignored
// directory is one scope however many files it writes. When git's index changed, `ls-files -c` tells which files
// became tracked or no longer are. A linked worktree of a repository inside that repository has the same files once more:
// it is known as a source but lists nothing, and what happens in it is ignored. Whatever is too large, or not covered, falls back to a rebuild on the same worker.
namespace fileindex {
std::function<void()> onReady;

namespace {
constexpr size_t kWalkLimit = 300000;   // files listed of a folder without a repository
constexpr size_t kMaxChanges = 5000;    // changed paths in one update; more: a rebuild
constexpr size_t kMaxScopes = 256;      // pathspecs given to one git (it matches each against every tracked file)
constexpr size_t kMaxArgs = 24000;      // their length (a command line ends at 32767)
constexpr size_t kMaxGone = 32;         // vanished tracked-or-not files asked by path; more: the whole tracked list is read
constexpr size_t kDeepLimit = 20000;    // a changed directory with up to this many files is compared with the disk entirely
constexpr DWORD kQuietMs = 1500, kMaxWaitMs = 10000;  // changes are applied after a pause, or after waiting this long

struct Stamp {
  wstring path;
  uint64_t time = 0, size = 0;
  bool operator==(const Stamp&) const = default;
};
// A repository (or, without one, a plain folder) whose files the list has: the root, and the repositories nested in it.
struct Source {
  wstring prefix;  // "" or "dir\"
  int depth = 0;
  bool git = false;
  bool capped = false;  // the walk stopped at its limit
  bool linked = false;     // .git is a file that leads to a linked worktree's directory (git worktree add)
  bool duplicate = false;  // linked, to a repository it lies in: contributes no files
  wstring common;          // the git directory the worktrees of the repository share
  Stamp index;                 // git's list of tracked files
  std::vector<Stamp> ignores;  // rule files the folder watcher does not report: info\exclude, .gitignore above the root
};
struct Session {  // one opened folder; a rebuild starts a new one
  wstring root;
  std::atomic<bool> cancel{false};
  std::vector<Source> sources;  // only its worker changes these, under s_mu
  // The directories with more than kDeepLimit listed files and which directory each was when it was last read (null:
  // not known). Only the worker touches it.
  std::map<wstring, FILE_ID_INFO> large;
};

std::mutex s_mu;  // guards all of these
std::shared_ptr<const List> s_list = std::make_shared<List>();
std::shared_ptr<Session> s_session;  // null without a folder
std::set<wstring> s_changes;         // relative to the root
bool s_all = false;                  // anything may have changed
bool s_worker = false;               // the session's worker runs
bool s_applying = false;             // ... and has taken the changes, or builds: what it reads now may miss later ones
uint64_t s_firstChange = 0, s_lastChange = 0;
std::atomic<bool> s_building{false};
struct {
  int rebuilds = 0, updates = 0, fired = 0, scopes = 0, gits = 0;
  double ms = 0, holdMs = 0;
  bool inPlace = false;
  wstring last;
} s_stat;  // for the test hooks

double Ms() {
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  return t.QuadPart * 1000.0 / f.QuadPart;
}

// ---------------------------------------------------------------- the canonical order
int Compare(std::wstring_view a, std::wstring_view b) {
  size_t n = std::min(a.size(), b.size()), i = 0;
  for (uint64_t x, y; i + 4 <= n; i += 4) {
    memcpy(&x, a.data() + i, 8);
    memcpy(&y, b.data() + i, 8);
    if (x != y) break;
  }
  for (; i < n; i++)
    if (a[i] != b[i]) {
      wchar_t x = a[i] == L'\\' ? L'/' : a[i], y = b[i] == L'\\' ? L'/' : b[i];
      return x < y ? -1 : 1;
    }
  return a.size() < b.size() ? -1 : a.size() > b.size();
}
struct Before {
  using is_transparent = void;
  bool operator()(std::wstring_view a, std::wstring_view b) const { return Compare(a, b) < 0; }
};
using PathSet = std::set<wstring, Before>;

// Sorts out[from..] and drops duplicates (git repeats files with merge conflicts). What git prints is one or two sorted
// runs, which only need merging.
void SortUnique(List& out, size_t from) {
  auto b = out.begin() + from;
  auto mid = std::is_sorted_until(b, out.end(), Before{});
  if (mid != out.end()) {
    if (std::is_sorted(mid, out.end(), Before{})) std::inplace_merge(b, mid, out.end(), Before{});
    else std::sort(b, out.end(), Before{});
  }
  out.erase(std::unique(out.begin() + from, out.end()), out.end());
}

bool Under(std::wstring_view p, std::wstring_view dir) {  // strictly
  return p.size() > dir.size() && p[dir.size()] == L'\\' && p.compare(0, dir.size(), dir) == 0;
}

// The entries under `dir`: [first, second)
std::pair<size_t, size_t> RangeUnder(const List& L, const wstring& dir) {
  if (dir.empty()) return {0, L.size()};
  auto a = std::lower_bound(L.begin(), L.end(), dir + L'\\', Before{});
  auto b = std::lower_bound(a, L.end(), dir + L'0', Before{});  // ('0' comes right after '/')
  return {a - L.begin(), b - L.begin()};
}

// Calls fn with every proper ancestor directory of `p` below the first `skip` characters, topmost first, until it
// returns true.
template <class F>
bool AnyAncestor(const wstring& p, size_t skip, F fn) {
  for (size_t i = p.find(L'\\', skip); i != wstring::npos; i = p.find(L'\\', i + 1))
    if (fn(p.substr(0, i))) return true;
  return false;
}

// ---------------------------------------------------------------- the disk
bool IsLinkDir(DWORD a) { return (a & FILE_ATTRIBUTE_DIRECTORY) && (a & FILE_ATTRIBUTE_REPARSE_POINT); }

// The files of root\rel, in canonical order; false when it stopped at `limit`.
bool WalkFrom(const wstring& root, const wstring& start, List& out, size_t limit, const std::atomic<bool>* cancel) {
  struct Item {
    wstring rel;
    bool dir;
  };
  std::vector<Item> stack, level;
  stack.push_back({start, true});
  while (!stack.empty()) {
    if (cancel && *cancel) return true;
    Item it = std::move(stack.back());
    stack.pop_back();
    if (!it.dir) {
      if (out.size() >= limit) return false;
      out.push_back(std::move(it.rel));
      continue;
    }
    wstring dir = it.rel.empty() ? root : PathJoin(root, it.rel);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) continue;
    level.clear();
    size_t base = it.rel.empty() ? 0 : it.rel.size() + 1;
    do {
      const wchar_t* n = fd.cFileName;
      if (n[0] == L'.' && (n[1] == 0 || (n[1] == L'.' && n[2] == 0))) continue;
      bool isDir = fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
      if (isDir && (IsLinkDir(fd.dwFileAttributes) || IsSkippedDir(n))) continue;
      size_t len = wcslen(n);
      wstring r;
      r.reserve(base + len + isDir);
      if (base) (r = it.rel) += L'\\';
      r.append(n, len);
      if (isDir) r += L'\\';  // (sorts like the paths under it)
      level.push_back({std::move(r), isDir});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    auto later = [base](const Item& a, const Item& b) {
      return Compare(std::wstring_view(a.rel).substr(base), std::wstring_view(b.rel).substr(base)) > 0;
    };
    if (!std::is_sorted(level.begin(), level.end(), later)) std::sort(level.begin(), level.end(), later);
    for (auto& i : level) {
      if (i.dir) i.rel.pop_back();
      stack.push_back(std::move(i));
    }
  }
  return true;
}

bool operator==(const FILE_ID_INFO& a, const FILE_ID_INFO& b) { return memcmp(&a, &b, sizeof a) == 0; }

struct DirInfo {
  FILE_ID_INFO id{};  // null: not to be had
  uint64_t changed = 0, written = 0;
};
DirInfo DirInfoOf(const wstring& path) {
  DirInfo r;
  HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) return r;
  FILE_BASIC_INFO bi;
  if (GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof bi)) r.changed = bi.ChangeTime.QuadPart, r.written = bi.LastWriteTime.QuadPart;
  if (!GetFileInformationByHandleEx(h, FileIdInfo, &r.id, sizeof r.id)) r.id = {};
  CloseHandle(h);
  return r;
}
bool SameDirectory(const wstring& a, const wstring& b) {  // (however the two are spelled: short names, links, subst)
  if (a.empty() || b.empty()) return false;
  if (IEq(a, b)) return true;
  FILE_ID_INFO x = DirInfoOf(a).id;
  return !(x == FILE_ID_INFO{}) && x == DirInfoOf(b).id;
}

Stamp StampOf(wstring path) {
  Stamp s;
  WIN32_FILE_ATTRIBUTE_DATA fa;
  if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) {
    s.time = (uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32 | fa.ftLastWriteTime.dwLowDateTime;
    s.size = (uint64_t)fa.nFileSizeHigh << 32 | fa.nFileSizeLow;
  }
  s.path = std::move(path);
  return s;
}

// The files that decide what git lists in `dir`, as they are now.
void ReadStamps(const wstring& dir, Source& s) {
  s.index = {};
  s.ignores.clear();
  s.common.clear();
  s.linked = false;
  auto resolve = [](const wstring& base, string text) {  // a path in one of git's one-line files
    while (!text.empty() && (unsigned char)text.back() <= ' ') text.pop_back();
    wstring p = NormPath(Widen(text));
    return p.size() > 1 && (p[1] == L':' || p[0] == L'\\') ? p : FullPath(PathJoin(base, p));
  };
  wstring top = dir;
  for (;;) {
    wstring dot = PathJoin(top, L".git");
    DWORD a = GetFileAttributesW(dot.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) {
      wstring gitDir = dot, common;
      string text;
      if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {  // a worktree or a submodule: "gitdir: <path>"
        if (!ReadAll(dot, text, 65536) || text.rfind("gitdir:", 0) != 0) return;
        size_t i = 7;
        while (i < text.size() && text[i] == ' ') i++;
        gitDir = resolve(top, text.substr(i));
      }
      common = gitDir;
      if (IsFile(PathJoin(gitDir, L"commondir")) && ReadAll(PathJoin(gitDir, L"commondir"), text, 65536))
        common = resolve(gitDir, text), s.linked = top == dir;
      s.common = common;
      s.index = StampOf(PathJoin(gitDir, L"index"));
      s.ignores.push_back(StampOf(PathJoin(common, L"info\\exclude")));
      return;
    }
    wstring up = PathParent(top);
    if (up.empty() || up.size() >= top.size()) {
      s.ignores.clear();  // (no repository after all)
      return;
    }
    s.ignores.push_back(StampOf(PathJoin(up, L".gitignore")));
    top = up;
  }
}

// Whether `s` is a linked worktree of a repository it lies in.
bool IsDuplicate(const Source& s, const std::vector<Source>& all) {
  return s.linked && std::any_of(all.begin(), all.end(), [&](const Source& o) {
    return o.git && o.prefix.size() < s.prefix.size() && s.prefix.compare(0, o.prefix.size(), o.prefix) == 0 &&
           SameDirectory(o.common, s.common);
  });
}
// Inside a worktree that is left out: not its directory itself, nor its .git (that make it one).
bool InDuplicate(const wstring& rel, const std::vector<Source>& all) {
  return std::any_of(all.begin(), all.end(), [&](const Source& s) {
    return s.duplicate && rel.size() > s.prefix.size() && rel.compare(0, s.prefix.size(), s.prefix) == 0 &&
           !IEq(std::wstring_view(rel).substr(s.prefix.size()), L".git");
  });
}

// ---------------------------------------------------------------- building
void Collect(const Session& se, const wstring& prefix, List& out, int depth, std::vector<Source>& sources);

wstring DirOf(const Session& se, const wstring& prefix) {
  return prefix.empty() ? se.root : PathJoin(se.root, prefix.substr(0, prefix.size() - 1));
}

// Appends what git ls-files -z printed for the repository at `prefix`. Nested repositories show up as a single "sub/"
// entry in the outer listing and are expanded recursively.
void AddListed(const Session& se, const string& o, const wstring& prefix, List& out, int depth, std::vector<Source>& sources) {
  size_t from = out.size();
  for (size_t s = 0; s < o.size() && !se.cancel;) {
    size_t e = o.find('\0', s);
    if (e == string::npos) e = o.size();
    if (e > s) {
      wstring p = Widen(std::string_view(o).substr(s, e - s));
      std::replace(p.begin(), p.end(), L'/', L'\\');
      if (!prefix.empty()) p.insert(0, prefix);
      if (p.back() == L'\\') {
        if (depth < 4) Collect(se, p, out, depth + 1, sources);
      } else out.push_back(std::move(p));
    }
    s = e + 1;
  }
  // ls-files lists deleted-but-tracked files too; cheap enough to keep, the opener checks existence.
  SortUnique(out, from);
}

// Files of root\prefix: git ls-files when it is a repository, a plain walk otherwise.
void Collect(const Session& se, const wstring& prefix, List& out, int depth, std::vector<Source>& sources) {
  if (se.cancel) return;
  wstring dir = DirOf(se, prefix);
  Source src;
  src.prefix = prefix;
  src.depth = depth;
  ReadStamps(dir, src);  // (before git reads them: a change in between is seen as one by the next update)
  src.duplicate = IsDuplicate(src, sources);
  size_t at = sources.size();
  sources.push_back(src);
  if (src.duplicate) return;
  ProcResult r = Git(dir, L"ls-files -co --exclude-standard -z");
  if (r.ok()) {
    sources[at].git = true;
    AddListed(se, r.out, prefix, out, depth, sources);
    return;
  }
  size_t from = out.size();
  sources[at].capped = !WalkFrom(se.root, prefix.empty() ? prefix : prefix.substr(0, prefix.size() - 1), out,
                                 from + kWalkLimit, &se.cancel);
}

// ---------------------------------------------------------------- applying changes
class Updater {
 public:
  enum Result { None, Edited, NeedRebuild };
  // `list` must stay as it is while this lives. After Edited: remove / insert say what to change in it.
  Updater(const Session& se, const List& list) : se_(se), L_(list), sources(se.sources) {}
  std::vector<size_t> remove;    // indices, ascending
  List insert;                   // sorted, none of them in the list
  bool contentChanged = false;   // a source file's content may have (what the symbol index wants to know)
  size_t scopeCount = 0;
  int gits = 0;
  wstring why;  // for a rebuild
  Result Run(const std::set<wstring>& changes);
  // Whether everything under `dir` was read from the disk.
  bool Examined(const wstring& dir) const {
    return InScope(dir) || deep_.count(dir) || AnyAncestor(dir, 0, [&](const wstring& a) { return deep_.count(a) != 0; });
  }

 private:
  const Session& se_;
  const List& L_;

 public:
  std::vector<Source> sources;  // as they are after the update

 private:
  PathSet scopes_;  // files and subtrees to be listed anew
  PathSet add_;     // newly tracked files
  std::vector<bool> drop_;
  PathSet deep_;               // directories compared with the disk entirely
  std::vector<wstring> vanished_;  // changed paths that are not there, listed or not
  std::vector<wstring> gone_;  // listed (or with something listed under it), not on disk
  struct Tracked {
    bool loaded = false;
    std::vector<bool> has;  // per list entry
  };
  std::vector<Tracked> tracked_;  // per source
  std::vector<Source> old_;

  bool Fail(const wchar_t* reason) {
    why = reason;
    return false;
  }
  bool Listed(const wstring& p) const { return std::binary_search(L_.begin(), L_.end(), p, Before{}) || add_.count(p); }
  bool AnyUnder(const wstring& d) const {
    auto [a, b] = RangeUnder(L_, d);
    if (a < b) return true;
    auto it = add_.lower_bound(d + L'\\');
    return it != add_.end() && Under(*it, d);
  }
  // The innermost source `p` lies in (a nested repository's own directory lies in the outer one).
  size_t SourceOf(const wstring& p) const {
    size_t best = 0;
    for (size_t i = 1; i < old_.size(); i++)
      if (old_[i].prefix.size() > old_[best].prefix.size() && p.size() > old_[i].prefix.size() &&
          p.compare(0, old_[i].prefix.size(), old_[i].prefix) == 0)
        best = i;
    return best;
  }
  bool InScope(const wstring& p) const {
    if (scopes_.empty()) return false;
    return scopes_.count(p) || AnyAncestor(p, 0, [&](const wstring& a) { return scopes_.count(a) != 0; });
  }
  // Something on disk the list does not have: looked at from the topmost directory nothing is listed under.
  void Found(const wstring& p) {
    const Source& s = old_[SourceOf(p)];
    wstring top = p;
    AnyAncestor(p, s.prefix.size(), [&](const wstring& a) {
      if (AnyUnder(a)) return false;
      top = a;
      return true;
    });
    // past the end of a walk that stopped at its limit: a rebuild would not get there either
    if (s.capped && s.prefix.empty() && !L_.empty() && Compare(top, L_.back()) > 0 && !Under(L_.back(), top)) return;
    scopes_.insert(std::move(top));
  }
  // The path as the disk spells it ("" = not there): the watcher may report short names, git compares case.
  wstring OnDisk(const wstring& rel) const {
    wstring out;
    for (size_t i = 0; i <= rel.size();) {
      size_t e = std::min(rel.find(L'\\', i), rel.size());
      wstring part = PathJoin(out.empty() ? se_.root : PathJoin(se_.root, out), rel.substr(i, e - i));
      WIN32_FIND_DATAW fd;
      HANDLE h = FindFirstFileExW(part.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
      if (h == INVALID_HANDLE_VALUE) return {};
      FindClose(h);
      if (!out.empty()) out += L'\\';
      out += fd.cFileName;
      i = e + 1;
    }
    return out;
  }
  // A listed path that is a directory: git lists a submodule as one entry, and nothing in it.
  bool IsSubmodule(const wstring& p) const {
    return GetFileAttributesW((PathJoin(se_.root, p) + L"\\.git").c_str()) != INVALID_FILE_ATTRIBUTES;
  }
  bool IsDuplicateDir(const wstring& p) const {
    return std::any_of(old_.begin(), old_.end(), [&](const Source& s) { return s.duplicate && s.prefix.size() == p.size() + 1 && Under(s.prefix, p); });
  }
  // Whether `dir` may be another directory than the one that was listed, moved into its place.
  bool Replaced(const wstring& dir) const {
    auto it = se_.large.find(dir);
    if (it == se_.large.end() || it->second == FILE_ID_INFO{} || !(it->second == DirInfoOf(PathJoin(se_.root, dir)).id)) return true;
    // the same one: it may have been elsewhere for a moment, and changed there
    return std::any_of(vanished_.begin(), vanished_.end(), [&](const wstring& p) { return !Under(p, dir); });
  }
  bool Repositories(std::set<wstring>& changes);
  bool ReadTracked(size_t si, bool changed);
  bool Stamps();
  void Look(const wstring& rel, bool respell, std::vector<std::pair<wstring, bool>>& dirs);
  void CompareDir(const wstring& dir, bool deep);
  bool ResolveGone();
  bool ListScopes(List& listed);
};

// .git itself: repositories that came or went.
bool Updater::Repositories(std::set<wstring>& changes) {
  for (auto it = changes.begin(); it != changes.end();) {
    size_t g = IStarts(*it, L".git") && (it->size() == 4 || (*it)[4] == L'\\') ? 0 : wstring::npos;
    if (g == wstring::npos) {
      wstring l = Lower(*it);
      size_t k = l.find(L"\\.git\\");
      if (k == wstring::npos && l.size() > 5 && l.compare(l.size() - 5, 5, L"\\.git") == 0) k = l.size() - 5;
      if (k == wstring::npos) {
        ++it;
        continue;
      }
      g = k + 1;
    }
    bool itself = it->size() == g + 4;
    wstring dir = g ? it->substr(0, g - 1) : L"";
    it = changes.erase(it);
    if (!itself) continue;  // (the index is looked at anyway, the rest does not matter)
    bool there = GetFileAttributesW(PathJoin(DirOf(se_, dir.empty() ? dir : dir + L'\\'), L".git").c_str()) !=
                 INVALID_FILE_ATTRIBUTES;
    if (dir.empty()) {
      const bool own = old_[0].git && old_[0].ignores.size() <= 1;  // the root is the top of its repository
      if (there != own) return Fail(L"the folder's .git came or went");
      continue;
    }
    bool known = std::any_of(old_.begin(), old_.end(), [&](auto& s) { return s.prefix == dir + L'\\'; });
    if (there != known && old_[SourceOf(dir)].git) {
      if (known || !there) scopes_.insert(dir);
      else if (wstring d = OnDisk(dir); !d.empty()) scopes_.insert(d);
    }
  }
  return true;
}

// Reads a repository's tracked files and marks them in the list. When its index changed, also applies what that means:
// tracked files the list lacks are added; listed ones that are not (or no longer) tracked leave it when git ignores them.
bool Updater::ReadTracked(size_t si, bool changed) {
  const Source& s = old_[si];
  ProcResult r = Git(DirOf(se_, s.prefix), L"ls-files -c -z");
  gits++;
  if (!r.ok()) return Fail(L"git failed");
  Tracked& t = tracked_[si];
  t.loaded = true;
  t.has.assign(L_.size(), false);
  auto [a, b] = s.prefix.empty() ? std::pair<size_t, size_t>{0, L_.size()} : RangeUnder(L_, s.prefix.substr(0, s.prefix.size() - 1));
  size_t cur = a;
  wstring p, prev;
  const string& o = r.out;
  for (size_t i = 0; i < o.size();) {
    size_t e = std::min(o.find('\0', i), o.size());
    int n = MultiByteToWideChar(CP_UTF8, 0, o.data() + i, (int)(e - i), nullptr, 0);
    p.resize(s.prefix.size() + n);
    memcpy(p.data(), s.prefix.data(), s.prefix.size() * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, o.data() + i, (int)(e - i), p.data() + s.prefix.size(), n);
    std::replace(p.begin() + s.prefix.size(), p.end(), L'/', L'\\');
    i = e + 1;
    int c = -1;
    if (prev.empty() || Compare(prev, p) <= 0) {
      while (cur < b && (c = Compare(L_[cur], p)) < 0) cur++;
      if (cur == b) c = 1;
    } else {  // (characters outside the BMP: git orders them by their UTF-8 bytes)
      cur = std::lower_bound(L_.begin() + a, L_.begin() + b, p, Before{}) - L_.begin();
      c = cur < b ? Compare(L_[cur], p) : 1;
    }
    if (c == 0) t.has[cur] = true;
    else if (changed) {
      if (AnyUnder(p)) scopes_.insert(p);  // (a nested repository that became a submodule)
      else add_.insert(p);
      if (add_.size() > 20000) return Fail(L"many newly tracked files");
    }
    prev.swap(p);
  }
  if (!changed) return true;
  // the listed files git does not track: gone ones leave the list, and those that turn out to be ignored
  std::unordered_set<wstring> respelled;  // (tracked now, under a name in another case)
  for (auto& n : add_) respelled.insert(Lower(n));
  std::vector<size_t> untracked;
  string ask;
  for (size_t i = a; i < b; i++) {
    if (t.has[i] || SourceOf(L_[i]) != si) continue;
    DWORD attr = GetFileAttributesW(PathJoin(se_.root, L_[i]).c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) && !IsLinkDir(attr)) {
      scopes_.insert(L_[i]);  // (a submodule that is one no more, or a directory where a file was)
      continue;
    }
    if (attr == INVALID_FILE_ATTRIBUTES ||
        (!respelled.empty() && respelled.count(Lower(L_[i])))) {
      drop_[i] = true;
      continue;
    }
    untracked.push_back(i);
    ask += Narrow(std::wstring_view(L_[i]).substr(s.prefix.size()));
    ask += '\0';
  }
  if (untracked.empty()) return true;
  std::replace(ask.begin(), ask.end(), '\\', '/');
  r = Git(DirOf(se_, s.prefix), L"check-ignore -z --stdin", &ask);
  gits++;
  if (r.code != 0 && (r.code != 1 || !r.err.empty())) return Fail(L"git failed");  // (1: none is ignored)
  std::unordered_set<std::string_view> ignored;
  for (size_t i = 0, e; i < r.out.size(); i = e + 1) {
    e = std::min(r.out.find('\0', i), r.out.size());
    ignored.insert(std::string_view(r.out).substr(i, e - i));
  }
  size_t at = 0;
  for (size_t i : untracked) {
    size_t e = ask.find('\0', at);
    if (ignored.count(std::string_view(ask).substr(at, e - at))) drop_[i] = true;
    at = e + 1;
  }
  return true;
}

// Rule files and indexes compared with how they were when the list was made.
bool Updater::Stamps() {
  for (size_t i = 0; i < old_.size(); i++) {
    if (!old_[i].git && !old_[i].duplicate) continue;
    Source& now = sources[i];
    const wstring dir = i ? now.prefix.substr(0, now.prefix.size() - 1) : L"";
    if (i && InScope(dir)) continue;
    ReadStamps(DirOf(se_, now.prefix), now);
    if (i && IsDuplicate(now, old_) != old_[i].duplicate) scopes_.insert(dir);
    else if (now.duplicate && now.index.path == old_[i].index.path) continue;
    else if (now.ignores != old_[i].ignores || (i && now.index.path != old_[i].index.path)) {
      if (i == 0) return Fail(L"ignore rules changed");
      scopes_.insert(dir);  // (or the nested repository is gone)
    } else if (now.index != old_[i].index && !ReadTracked(i, true)) return false;
  }
  return true;
}

// One changed path: what is there now against what is listed. Directories with listed files go to `dirs` (with whether
// they may have been moved here as a whole).
void Updater::Look(const wstring& rel, bool respell, std::vector<std::pair<wstring, bool>>& dirs) {
  if (rel.empty()) return;
  if (IsDuplicateDir(rel) && !InScope(rel)) return;  // (still the worktree it was: Stamps() looked)
  auto source = [&](const wstring& p) { return sym::Supported(LangForPath(p)); };
  if (InScope(rel)) {
    if (source(rel) && Listed(rel)) contentChanged = true;
    return;
  }
  const Source& src = old_[SourceOf(rel)];
  // (in a submodule, listed as one entry; or under what was a file, which is reported itself)
  if (AnyAncestor(rel, 0, [&](const wstring& a) { return Listed(a); })) return;
  if (!src.git && AnyAncestor(rel, src.prefix.size(), [&](const wstring& a) { return IsSkippedDir(PathName(a)); })) return;
  WIN32_FIND_DATAW fd;
  wstring full = PathJoin(se_.root, rel);
  HANDLE h = FindFirstFileExW(full.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
  bool there = h != INVALID_HANDLE_VALUE;
  if (there) FindClose(h);
  bool listed = Listed(rel), under = AnyUnder(rel);
  if (!there) vanished_.push_back(rel);
  if (!there || PathName(rel) != fd.cFileName) {
    if (listed || under) {
      gone_.push_back(rel);
      if (under || source(rel)) contentChanged = true;
    }
    if (there && !respell)
      if (wstring real = OnDisk(rel); !real.empty()) Look(real, true, dirs);
    return;
  }
  const DWORD a = fd.dwFileAttributes;
  const bool dir = a & FILE_ATTRIBUTE_DIRECTORY;
  if (!src.git && dir && (IsLinkDir(a) || IsSkippedDir(rel.substr(rel.rfind(L'\\') + 1)))) {
    if (listed || under) scopes_.insert(rel);
    return;
  }
  if (!dir || IsLinkDir(a)) {
    if (!listed || under) {
      if (listed || under) scopes_.insert(rel);
      else if (wstring real = respell ? rel : OnDisk(rel); !real.empty()) real == rel ? Found(rel) : Look(real, true, dirs);
    } else if (source(rel)) contentChanged = true;
    return;
  }
  if (listed) {
    if (!IsSubmodule(rel)) scopes_.insert(rel);
    return;
  }
  if (!under) {
    if (wstring real = respell ? rel : OnDisk(rel); !real.empty()) real == rel ? Found(rel) : Look(real, true, dirs);
    return;
  }
  // A listed directory: mostly reported because something in it was created or deleted, which is reported too. But one
  // moved here in the place of another looks the same, and nothing is said about its files. Creating or deleting an
  // entry sets both times of the directory, moving it only the change time.
  const DirInfo info = DirInfoOf(full);
  const bool moved = !info.changed || info.changed != info.written;
  if (moved) contentChanged = true;
  dirs.push_back({rel, moved});
}

// Compares a directory with what is listed under it; `deep`: with the directories below that have listed files.
void Updater::CompareDir(const wstring& top, bool deep) {
  std::vector<wstring> stack{top};
  while (!stack.empty() && !se_.cancel) {
    wstring dir = std::move(stack.back());
    stack.pop_back();
    if (InScope(dir)) continue;
    const bool git = old_[SourceOf(dir + L"\\x")].git;
    std::set<wstring, std::less<>> seen;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((PathJoin(se_.root, dir) + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) continue;
    do {
      wstring n = fd.cFileName;
      const DWORD a = fd.dwFileAttributes;
      if (n == L"." || n == L".." || (git && IEq(n, L".git"))) continue;
      const bool isDir = a & FILE_ATTRIBUTE_DIRECTORY;
      if (!git && isDir && (IsLinkDir(a) || IsSkippedDir(n))) continue;
      wstring c = dir + L'\\' + n;
      seen.insert(std::move(n));
      if (isDir && IsDuplicateDir(c)) continue;
      const bool listed = Listed(c), under = AnyUnder(c);
      if (!isDir || IsLinkDir(a)) {
        if (under) scopes_.insert(c);
        else if (!listed) Found(c);
      } else if (listed) {
        if (!IsSubmodule(c)) scopes_.insert(c);
      } else if (!under) Found(c);
      else if (deep) stack.push_back(c);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    auto [i, end] = RangeUnder(L_, dir);
    while (i < end) {  // the listed children, one after the other
      size_t from = dir.size() + 1, e = L_[i].find(L'\\', from);
      bool isDir = e != wstring::npos;
      wstring c = L_[i].substr(0, e);
      if (seen.find(std::wstring_view(c).substr(from)) == seen.end()) gone_.push_back(c);
      if (isDir) i = RangeUnder(L_, c).second;
      else i++;
    }
  }
}

// Files that vanished leave the list, unless git tracks them.
bool Updater::ResolveGone() {
  std::vector<std::vector<wstring>> per(old_.size());
  for (auto& p : gone_)
    if (!InScope(p)) per[SourceOf(p)].push_back(p);
  for (size_t si = 0; si < per.size(); si++) {
    if (per[si].empty()) continue;
    if (!old_[si].git) {  // (not asked about by path: the disk would answer for one spelled in another case)
      for (auto& p : per[si]) {
        size_t i = std::lower_bound(L_.begin(), L_.end(), p, Before{}) - L_.begin();
        if (i < L_.size() && L_[i] == p) drop_[i] = true;
        auto [a, b] = RangeUnder(L_, p);
        std::fill(drop_.begin() + a, drop_.begin() + b, true);
      }
      continue;
    }
    // (one that is there spelled in another case cannot be asked about by path: git may find it under the wrong name)
    auto respelled = [&](const wstring& p) { return GetFileAttributesW(PathJoin(se_.root, p).c_str()) != INVALID_FILE_ATTRIBUTES; };
    if (!tracked_[si].loaded && per[si].size() <= kMaxGone && std::none_of(per[si].begin(), per[si].end(), respelled)) {
      scopes_.insert(per[si].begin(), per[si].end());
      continue;
    }
    if (!tracked_[si].loaded && !ReadTracked(si, false)) return false;
    for (auto& p : per[si]) {
      auto drop = [&](size_t i) {
        size_t o = SourceOf(L_[i]);
        if (o == si) {
          if (!tracked_[si].has[i]) drop_[i] = true;
        } else scopes_.insert(p);  // (a directory with a nested repository in it)
      };
      size_t i = std::lower_bound(L_.begin(), L_.end(), p, Before{}) - L_.begin();
      if (i < L_.size() && L_[i] == p) drop(i);
      auto [a, b] = RangeUnder(L_, p);
      for (size_t k = a; k < b; k++) drop(k);
    }
  }
  return true;
}

// What a rebuild would list for the scopes.
bool Updater::ListScopes(List& listed) {
  for (auto it = scopes_.begin(); it != scopes_.end();)  // (those inside another one go)
    it = AnyAncestor(*it, 0, [&](const wstring& a) { return scopes_.count(a) != 0; }) ? scopes_.erase(it) : std::next(it);
  scopeCount = scopes_.size();
  std::vector<std::vector<const wstring*>> per(old_.size());
  for (auto& p : scopes_) per[SourceOf(p)].push_back(&p);
  // nested repositories in a scope are listed anew with it
  std::erase_if(sources, [&](const Source& s) { return !s.prefix.empty() && InScope(s.prefix.substr(0, s.prefix.size() - 1)); });
  for (size_t si = 0; si < per.size(); si++) {
    if (per[si].empty()) continue;
    const Source& s = old_[si];
    if (s.git) {
      // ("*", which no file is called, keeps the paths from having a directory in common: git would then load only that
      // part of its index, and take a tracked file spelled in another case for a new one)
      wstring args = L"--literal-pathspecs ls-files -co --exclude-standard -z -- *";
      for (auto* p : per[si]) {
        wstring q = p->substr(s.prefix.size());
        std::replace(q.begin(), q.end(), L'\\', L'/');
        args += L' ' + QuoteArg(q);
      }
      if (per[si].size() > kMaxScopes || args.size() > kMaxArgs) return Fail(L"many changes");
      ProcResult r = Git(DirOf(se_, s.prefix), args);
      gits++;
      if (!r.ok()) return Fail(L"git failed");
      AddListed(se_, r.out, s.prefix, listed, s.depth, sources);
      continue;
    }
    for (auto* p : per[si]) {
      DWORD a = GetFileAttributesW(PathJoin(se_.root, *p).c_str());
      if (a == INVALID_FILE_ATTRIBUTES) continue;
      if (!(a & FILE_ATTRIBUTE_DIRECTORY)) listed.push_back(*p);
      else if (!IsLinkDir(a) && !IsSkippedDir(PathName(*p)) &&
               !WalkFrom(se_.root, *p, listed, listed.size() + kWalkLimit, &se_.cancel))
        return Fail(L"a folder reached the limit");
    }
  }
  SortUnique(listed, 0);
  return true;
}

Updater::Result Updater::Run(const std::set<wstring>& reported) {
  if (sources.empty()) return why = L"no list yet", NeedRebuild;
  old_ = sources;
  tracked_.resize(old_.size());
  drop_.assign(L_.size(), false);
  std::set<wstring> changes = reported;
  std::erase_if(changes, [&](const wstring& p) { return InDuplicate(p, old_); });
  if (!Repositories(changes) || !Stamps()) return NeedRebuild;
  std::vector<std::pair<wstring, bool>> dirs;
  // ignore rules apply to the directory they are in and everything below
  for (auto& p : changes) {
    if (!IEq(p.substr(p.rfind(L'\\') + 1), L".gitignore") || !old_[SourceOf(p)].git) continue;
    wstring dir = p.size() > 10 ? p.substr(0, p.size() - 11) : L"";
    if (dir.empty()) return why = L".gitignore changed", NeedRebuild;
    if (AnyAncestor(p, 0, [&](const wstring& a) { return Listed(a); })) continue;  // (a submodule's)
    wstring d = OnDisk(dir);
    if (d.empty()) continue;  // (gone with its directory, which is reported)
    if (d != dir && AnyUnder(dir)) return why = L"a directory's name changed case", NeedRebuild;
    if (AnyUnder(d)) scopes_.insert(d);
    else Found(d);
  }
  for (auto& p : changes) {
    if (se_.cancel) return None;
    Look(p, false, dirs);
  }
  for (auto& [dir, moved] : dirs) {
    auto [a, b] = RangeUnder(L_, dir);
    bool deep = moved || b - a <= kDeepLimit;
    if (!deep && Replaced(dir)) deep = contentChanged = true;
    if (deep) deep_.insert(dir);
    else {  // very large, and the directory it was: its changed entries have been reported
      auto it = changes.lower_bound(dir + L'\\');
      if (it != changes.end() && Under(*it, dir)) continue;
    }
    CompareDir(dir, deep);
    if (scopes_.size() > 20 * kMaxScopes) return why = L"many changes", NeedRebuild;
  }
  List listed;
  if (!ResolveGone() || !ListScopes(listed)) return NeedRebuild;
  if (se_.cancel) return None;

  // the scopes' entries against what they have now
  for (auto& p : scopes_) {
    auto check = [&](size_t i) { drop_[i] = !std::binary_search(listed.begin(), listed.end(), L_[i], Before{}); };
    size_t i = std::lower_bound(L_.begin(), L_.end(), p, Before{}) - L_.begin();
    if (i < L_.size() && L_[i] == p) check(i);
    auto [a, b] = RangeUnder(L_, p);
    for (size_t k = a; k < b; k++) check(k);
  }
  for (size_t i = 0; i < drop_.size(); i++)
    if (drop_[i]) remove.push_back(i);
  for (auto& p : listed)
    if (!std::binary_search(L_.begin(), L_.end(), p, Before{})) insert.push_back(std::move(p));
  if (!add_.empty()) {
    size_t from = insert.size();
    for (auto& p : add_) insert.push_back(p);
    if (from) SortUnique(insert, 0);
  }
  if (remove.empty() && insert.empty()) return None;
  // walks that stop at their limit
  if (!old_[0].git) {
    if (old_[0].capped && !remove.empty()) return why = L"the limit leaves room for other files", NeedRebuild;
    size_t total = L_.size() - remove.size() + insert.size();
    if (total > kWalkLimit) {  // the last ones no longer fit
      sources[0].capped = true;
      size_t i = L_.size(), k = insert.size();
      std::vector<size_t> over;
      while (total > kWalkLimit) {
        if (i && drop_[i - 1]) i--;  // (gone already)
        else if (k && (!i || Compare(insert[k - 1], L_[i - 1]) > 0)) k--, total--;
        else over.push_back(--i), total--;
      }
      insert.resize(k);
      remove.insert(remove.end(), over.begin(), over.end());
      std::sort(remove.begin(), remove.end());
      if (remove.empty() && insert.empty()) return None;
    }
  } else {
    for (auto& s : sources)
      if (!s.git && !s.duplicate && (s.capped || RangeUnder(L_, s.prefix.substr(0, s.prefix.size() - 1)).second -
                                         RangeUnder(L_, s.prefix.substr(0, s.prefix.size() - 1)).first + insert.size() > kWalkLimit))
        return why = L"a nested folder reached the limit", NeedRebuild;
  }
  return Edited;
}

// Applies an Updater's result by moving the strings around, not copying them.
void Edit(List& v, const std::vector<size_t>& remove, List& insert) {
  if (!remove.empty()) {
    size_t w = remove[0], r = w, k = 0;
    for (; r < v.size(); r++) {
      if (k < remove.size() && remove[k] == r) k++;
      else v[w++] = std::move(v[r]);
    }
    v.resize(w);
  }
  if (insert.empty()) return;
  size_t i = v.size(), k = insert.size();
  if (v.capacity() < i + k) v.reserve(i + k + std::max<size_t>(64, i / 256));
  v.resize(i + k);
  for (size_t w = v.size(); k;) {
    w--;
    if (i && Compare(v[i - 1], insert[k - 1]) > 0) v[w] = std::move(v[--i]);
    else v[w] = std::move(insert[--k]);
  }
}

// ---------------------------------------------------------------- the worker
void Fire(const std::shared_ptr<Session>& se) {
  RunOnUI([se] {
    if (se->cancel) return;
    s_stat.fired++;
    if (onReady) onReady();
  });
}

// Remembers which directory each very large one is (see Updater::Replaced). `since`: the time before what is listed was
// read. One changed after that may no longer be what was read, and one `examined` says was not read keeps what is known.
void NoteLarge(Session& se, uint64_t since, const std::function<bool(const wstring&)>& examined) {
  auto list = Get();
  const List& L = *list;
  std::map<wstring, FILE_ID_INFO> now;
  std::vector<wstring> stack{L""};
  while (!stack.empty()) {
    wstring dir = std::move(stack.back());
    stack.pop_back();
    auto [i, end] = RangeUnder(L, dir);
    const size_t from = dir.empty() ? 0 : dir.size() + 1;
    while (end - i > kDeepLimit) {
      size_t e = L[i].find(L'\\', from);
      if (e == wstring::npos) {
        i++;
        continue;
      }
      // (only one that reaches this far can be large)
      if (L[i + kDeepLimit].compare(0, e + 1, L[i], 0, e + 1) == 0) stack.push_back(L[i].substr(0, e));
      i = RangeUnder(L, L[i].substr(0, e)).second;
    }
    if (dir.empty()) continue;
    FILE_ID_INFO id{};
    if (examined(dir)) {
      DirInfo d = DirInfoOf(PathJoin(se.root, dir));
      if (d.changed && d.changed < since && !IsNetworkPath(se.root)) id = d.id;  // (a server has its own clock)
    } else if (auto it = se.large.find(dir); it != se.large.end()) id = it->second;
    now.emplace(std::move(dir), id);
  }
  se.large = std::move(now);
}
uint64_t SystemTime() {
  FILETIME t;
  GetSystemTimePreciseAsFileTime(&t);
  return (uint64_t)t.dwHighDateTime << 32 | t.dwLowDateTime;
}

// The whole list anew. `first`: the folder's first one, which is always announced.
void Build(const std::shared_ptr<Session>& se, bool first, bool contentChanged) {
  const uint64_t since = SystemTime();
  auto list = std::make_shared<List>();
  std::vector<Source> sources;
  Collect(*se, L"", *list, 0, sources);
  list->shrink_to_fit();
  if (se->cancel) return;
  std::shared_ptr<const List> old, fresh = std::move(list);
  bool same = false;
  if (!first) {
    old = Get();
    same = *old == *fresh;
    old.reset();
  }
  {
    std::lock_guard l(s_mu);
    if (se->cancel) return;
    if (!same) s_list.swap(fresh);
    se->sources = std::move(sources);
    s_stat.rebuilds++;
    if (first) s_building = false;
  }
  fresh.reset();  // (the one that is not used any more)
  NoteLarge(*se, since, [](const wstring&) { return true; });
  if (first || !same || contentChanged) Fire(se);
}

void Apply(const std::shared_ptr<Session>& se, const std::set<wstring>& changes, bool all) {
  double t0 = Ms();
  auto done = [&](const wstring& what, size_t scopes = 0, int gits = 0) {
    std::lock_guard l(s_mu);
    s_stat.updates++;
    s_stat.ms = Ms() - t0;
    s_stat.last = what;
    s_stat.scopes = (int)scopes;
    s_stat.gits = gits;
  };
  if (all) {
    Build(se, false, true);
    return done(L"rebuild: anything may have changed");
  }
  const uint64_t since = SystemTime();
  auto list = Get();
  Updater u(*se, *list);
  Updater::Result r = u.Run(changes);
  if (se->cancel) return;
  if (r == Updater::NeedRebuild) {
    list.reset();
    Build(se, false, true);
    return done(L"rebuild: " + u.why, u.scopeCount, u.gits);
  }
  if (r == Updater::Edited) {
    // Nobody else holds the list: its strings move into the new one. Otherwise (a search running, the picker open) the
    // holders keep the old one, and there are two until they are done.
    list.reset();
    std::shared_ptr<const List> old;
    {
      std::lock_guard l(s_mu);
      if (se->cancel) return;
      if (s_list.use_count() == 1) {
        std::atomic_thread_fence(std::memory_order_acquire);
        double h = Ms();
        auto next = std::make_shared<List>(std::move(const_cast<List&>(*s_list)));  // (made as a non-const List)
        Edit(*next, u.remove, u.insert);
        s_list = std::move(next);
        s_stat.holdMs = Ms() - h;
        s_stat.inPlace = true;
      } else {
        old = s_list;
        s_stat.inPlace = false;
      }
    }
    if (old) {
      auto next = std::make_shared<List>();
      next->reserve(old->size() - u.remove.size() + u.insert.size());
      size_t k = 0, m = 0;
      for (size_t i = 0; i < old->size(); i++) {
        while (m < u.insert.size() && Compare(u.insert[m], (*old)[i]) < 0) next->push_back(std::move(u.insert[m++]));
        if (k < u.remove.size() && u.remove[k] == i) k++;
        else next->push_back((*old)[i]);
      }
      while (m < u.insert.size()) next->push_back(std::move(u.insert[m++]));
      std::lock_guard l(s_mu);
      if (se->cancel) return;
      s_list = std::move(next);
    }
  }
  list.reset();
  {
    std::lock_guard l(s_mu);
    se->sources = std::move(u.sources);
  }
  if (r == Updater::Edited || !se->large.empty()) NoteLarge(*se, since, [&](const wstring& d) { return u.Examined(d); });
  done(Format(L"%d removed, %d added", (int)u.remove.size(), (int)u.insert.size()), u.scopeCount, u.gits);
  if (r == Updater::Edited || u.contentChanged) Fire(se);
}

void WorkerNoMemory(const std::shared_ptr<Session>& se);

void Worker(std::shared_ptr<Session> se, bool build) {
  if (build) Build(se, true, false);
  for (;;) {
    {
      std::lock_guard l(s_mu);
      if (se->cancel) return;
      s_applying = false;
    }
    std::set<wstring> changes;
    bool all;
    DWORD wait = 0;
    {
      std::lock_guard l(s_mu);
      if (se->cancel) return;  // (s_worker is the next session's by now)
      if (s_changes.empty() && !s_all) {
        s_worker = false;
        return;
      }
      uint64_t now = NowMs(), due = std::min(s_lastChange + kQuietMs, s_firstChange + kMaxWaitMs);
      if (now < due) wait = (DWORD)std::min<uint64_t>(due - now, 250);
      else {
        changes.swap(s_changes);
        all = s_all;
        s_all = false;
        s_applying = true;
      }
    }
    if (wait) Sleep(wait);
    else Apply(se, changes, all);
  }
}

void Start(const std::shared_ptr<Session>& se, bool build) {
  StartJob([se, build] { Worker(se, build); }, [se] { WorkerNoMemory(se); });
}

// (UI thread) The list stays what it was, and is made anew with the next change: what was to be done is not known any
// more. The folder's first one is announced all the same (whoever waits for it looks at what there is).
void WorkerNoMemory(const std::shared_ptr<Session>& se) {
  {
    std::lock_guard l(s_mu);
    if (se->cancel) return;
    s_worker = s_applying = s_building = false;
    s_changes.clear();
    s_all = true;
    s_firstChange = s_lastChange = NowMs();
  }
  s_stat.fired++;
  if (onReady) onReady();
}
}  // namespace

bool IsSkippedDir(const wstring& n) {
  static const wchar_t* skip[] = {L".git", L"node_modules", L".svn", L".hg", L"__pycache__", L".vs", L".idea",
                                  L".cache", L".venv", L".mypy_cache", L".pytest_cache", L".gradle", L".next"};
  for (auto* s : skip)
    if (IEq(n, s)) return true;
  return false;
}

void Walk(const wstring& root, List& out, size_t limit, const std::atomic<bool>* cancel) {
  WalkFrom(root, L"", out, limit, cancel);
}

void Rebuild(const wstring& root) {
  std::shared_ptr<const List> old;
  std::shared_ptr<Session> se;
  {
    std::lock_guard l(s_mu);
    bool sameFolder = s_session && IEq(s_session->root, root);
    if (s_session) s_session->cancel = true;
    s_session.reset();
    s_changes.clear();
    s_all = false;
    s_worker = s_applying = s_building = !root.empty();
    if (!sameFolder) {  // another folder's paths are of no use to anyone
      old = std::make_shared<List>();
      s_list.swap(old);
    }
    if (!root.empty()) {
      se = s_session = std::make_shared<Session>();
      se->root = root;
    }
  }
  Release(std::move(old));
  if (se) Start(se, true);
}

void Update(const wstring& root, const std::vector<wstring>& paths) {
  std::shared_ptr<Session> start;
  {
    std::lock_guard l(s_mu);
    if (!s_session || !IEq(s_session->root, root)) return;
    bool any = false;
    const bool idle = !s_all && s_changes.empty();
    for (auto& p : paths) {
      if (!PathUnder(p, root)) continue;
      wstring rel = PathRel(p, root);
      if (rel.empty()) s_all = any = true;
      else {
        // of git's own files only the index matters (and .git as such: a repository made or removed)
        wstring l = L"\\" + Lower(rel);
        if (size_t g = l.find(L"\\.git\\"); g != wstring::npos && l.compare(g, wstring::npos, L"\\.git\\index") != 0) continue;
        // in a worktree that is left out: nothing. But while the worker looks at the disk it may find that this is
        // no longer one: then its directory is looked at again (which costs nothing when it still is).
        if (InDuplicate(rel, s_session->sources)) {
          if (!s_applying) continue;
          for (auto& s : s_session->sources)
            if (s.duplicate && rel.compare(0, s.prefix.size(), s.prefix) == 0) {
              rel = s.prefix.substr(0, s.prefix.size() - 1);
              break;
            }
        }
        any = true;
        if (!s_all) s_changes.insert(std::move(rel));
      }
    }
    if (!any) return;
    if (s_changes.size() > kMaxChanges) s_all = true;
    if (s_all) s_changes.clear();
    s_lastChange = NowMs();
    if (idle) s_firstChange = s_lastChange;
    if (!s_worker) {
      s_worker = true;
      start = s_session;
    }
  }
  if (start) Start(start, false);
}

bool Hurry() {
  std::lock_guard l(s_mu);
  if (s_worker) s_firstChange = 0;
  return s_worker;
}

std::shared_ptr<const List> Get() {
  std::lock_guard l(s_mu);
  return s_list;
}

void Release(std::shared_ptr<const List>&& list) {
  if (list && list.use_count() == 1 && list->size() > 20000)
    job::Try([&] { StartJob([list = std::move(list)]() mutable { list.reset(); }, kNoMemQuiet); });  // (called by destructors)
  list.reset();
}

bool Building() { return s_building; }

wstring Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : arg.substr(sp + 1);
  if (op == L"state") {
    std::lock_guard l(s_mu);
    int skipped = 0;
    if (s_session) skipped = (int)std::count_if(s_session->sources.begin(), s_session->sources.end(), [](auto& s) { return s.duplicate; });
    return Format(L"idle=%d building=%d files=%d holders=%d sources=%d skipped=%d large=%d rebuilds=%d updates=%d fired=%d ms=%.1f hold=%.2f inplace=%d scopes=%d "
                  L"gits=%d last=%s", (int)!s_worker, (int)s_building, (int)s_list->size(), (int)s_list.use_count(),
                  s_session && !s_worker ? (int)s_session->sources.size() : -1, skipped,
                  s_session && !s_worker ? (int)s_session->large.size() : -1, s_stat.rebuilds, s_stat.updates, s_stat.fired,
                  s_stat.ms, s_stat.holdMs, (int)s_stat.inPlace, s_stat.scopes, s_stat.gits, s_stat.last.c_str());
  }
  if (op == L"verify") {  // the list against one built from scratch now (blocks)
    auto list = Get();
    Session se;
    {
      std::lock_guard l(s_mu);
      if (!s_session) return L"error: no folder";
      se.root = s_session->root;
    }
    List fresh;
    std::vector<Source> sources;
    double t = Ms();
    Collect(se, L"", fresh, 0, sources);
    t = Ms() - t;
    if (!std::is_sorted(fresh.begin(), fresh.end(), Before{})) return L"error: not in order";
    if (*list == fresh) return Format(L"same files=%d built in %.0f ms", (int)fresh.size(), t);
    size_t i = 0;
    while (i < list->size() && i < fresh.size() && (*list)[i] == fresh[i]) i++;
    return Format(L"DIFFERENT kept=%d fresh=%d at %d: %s / %s", (int)list->size(), (int)fresh.size(), (int)i,
                  i < list->size() ? (*list)[i].c_str() : L"-", i < fresh.size() ? fresh[i].c_str() : L"-");
  }
  if (op == L"dump") {  // dump <file>: the list, one path a line
    string out;
    for (auto& p : *Get()) (out += Narrow(p)) += '\n';
    return WriteAtomic(rest, out) ? L"ok" : L"error: cannot write";
  }
  if (op == L"load") {  // load <file>: takes such a list for the folder's, which is no longer kept up to date
    string in;
    if (!ReadAll(rest, in)) return L"error: cannot read";
    auto list = std::make_shared<List>();
    for (size_t i = 0, e; i < in.size(); i = e + 1) {
      e = std::min(in.find('\n', i), in.size());
      list->push_back(Widen(std::string_view(in).substr(i, e - i)));
    }
    std::lock_guard l(s_mu);
    if (s_session) s_session->cancel = true;
    s_session.reset();
    s_worker = s_applying = s_building = false;
    s_list = std::move(list);
    return Format(L"ok %d", (int)s_list->size());
  }
  if (op == L"rebuild") {
    wstring root;
    {
      std::lock_guard l(s_mu);
      if (s_session) root = s_session->root;
    }
    Rebuild(root);
    return L"ok";
  }
  return L"error: index state|verify|dump <file>|load <file>|rebuild";
}
}  // namespace fileindex
