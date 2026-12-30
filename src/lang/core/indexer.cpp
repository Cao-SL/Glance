// The indexer: keeps the Store of the open folder up to date with the file list.
//
// Per folder one worker at a time. It opens what is stored (at once, at normal priority: a few file headers), then
// waits until the window is up and the user pauses, and from then on runs at the lowest CPU and a low memory priority. Its
// disk requests are ordinary ones (one or two at a time) for the first files of a run (kSoon), as somebody may be waiting for
// those: nearly every folder has fewer, and so has every change. The rest of a large folder is done in background mode,
// where the disk serves everything else first too. A run
//   1. takes the lock (while another window has it: waits, showing what that one writes),
//   2. compares the list with the store. The first run of a session looks at the size and time of every file, a folder at a
//      time; later ones only at files that are new or were reported (Changed),
//   3. parses what is new, writing a segment whenever enough has gathered, and shows it,
//   4. merges segments when there are many, and gives the lock back.
// A file's size and time are those from before it was read: one written meanwhile differs from what is stored and is
// parsed again.
#include "index.h"

#include "../../files.h"
#include "../../languages.h"
#include "../../symbols.h"
#include "../../textio.h"
#include "../frontend.h"
#include "snapshot.h"

#include <map>

namespace lang::index {
using namespace core;
std::function<void()> onReady;

namespace {
constexpr DWORD kStartMs = 1500, kIdleMs = 500, kMaxWaitMs = 6000;  // before the first run
constexpr size_t kMaxNoted = 5000;                                  // changed paths; more: every file is looked at
constexpr size_t kSoon = 2000;  // files of a run that are parsed without waiting for the disk to be free

double Ms() {
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  return t.QuadPart * 1000.0 / f.QuadPart;
}

// Files parsed by an older build of this program are parsed again (what is stored of them serves until then), as the
// parsers may have changed. Newer builds' are kept, so that two builds never take turns.
uint32_t Producer() {
  static const uint32_t stamp = [] {
    auto* dos = (const IMAGE_DOS_HEADER*)GetModuleHandleW(nullptr);
    return (uint32_t)((const IMAGE_NT_HEADERS*)((const char*)dos + dos->e_lfanew))->FileHeader.TimeDateStamp;
  }();
  return stamp;
}

struct Stats {
  int runs = 0, parsed = 0, removed = 0, looked = 0;  // of the last run
  double openMs = 0, waitMs = 0, compareMs = 0, parseMs = 0, mergeMs = 0;
  double readMs = 0, unitMs = 0, storeMs = 0;  // of parseMs, summed over the threads
  std::map<wstring, double> langMs;
  uint64_t bytes = 0;
  int total = 0, done = 0;  // files to parse in this run
  wstring doing = L"idle";
  std::vector<wstring> unread;
  bool capped = false;
};

struct Session {
  wstring root;
  uint64_t openedAt = 0;
  std::atomic<bool> cancel{false};
  std::unique_ptr<Store> store;  // the worker's
  bool cleaned = false;          // the worker's
};

std::mutex g_mu;  // guards these
std::shared_ptr<Session> g_se;
std::shared_ptr<const fileindex::List> g_list;
bool g_dirty = false;    // a list was handed over
bool g_full = true;      // look at every file
bool g_first = false;    // no run of this session has finished yet
bool g_worker = false;
std::unordered_set<wstring> g_noted;  // lower case, relative
std::atomic<bool> g_building{false};    // g_worker or g_first (read without the lock)
std::mutex g_statMu;  // guards g_stats: apart, as threads in background mode take it for every file
Stats g_stats;
std::atomic<bool> g_noWait{false};  // test: do not wait for the user to pause
bool g_compactAll = false;          // test
int g_threads = 0;                  // test: 0 = as chosen

std::atomic<bool> g_background{true};  // test: false = always Normal
enum class Pace { Normal, Low, Background };
thread_local Pace t_pace = Pace::Normal;

// Low: the CPU goes to everything else first and what is read is the first to leave memory. Background: disk requests
// wait for everybody else's too, which can take for ever while something else (a build) keeps the disk busy.
Pace SetPace(Pace p) {
  const Pace old = t_pace;
  if (!g_background) p = Pace::Normal;
  if (p == old) return old;
  HANDLE t = GetCurrentThread();
  if (old == Pace::Background) SetThreadPriority(t, THREAD_MODE_BACKGROUND_END);
  SetThreadPriority(t, p == Pace::Normal ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_LOWEST);
  MEMORY_PRIORITY_INFORMATION m{(ULONG)(p == Pace::Normal ? MEMORY_PRIORITY_NORMAL : MEMORY_PRIORITY_LOW)};
  SetThreadInformation(t, ThreadMemoryPriority, &m, sizeof m);
  if (p == Pace::Background) SetThreadPriority(t, THREAD_MODE_BACKGROUND_BEGIN);
  t_pace = p;
  return old;
}

void Doing(const wchar_t* what) {
  std::lock_guard l(g_statMu);
  g_stats.doing = what;
}

// The snapshot is made at normal priority: the UI thread may be about to wait for it (SetOverlay).
void Show(Session& se) {
  if (se.cancel) return;
  const Pace pace = SetPace(Pace::Normal);
  {
    std::lock_guard l(g_mu);  // (another folder's session publishes under the same lock: never after it)
    if (!se.cancel) Publish(se.root, se.store->Get());
  }
  SetPace(pace);
}

void Fire(const std::shared_ptr<Session>& se) {
  RunOnUI([se] {
    if (!se->cancel && onReady) onReady();
  });
}

// Until the window has been up for a moment, its message queue is worked off and the user does not type or click;
// not longer than kMaxWaitMs.
void WaitForPause(Session& se) {
  auto answered = std::make_shared<std::atomic<bool>>(false);
  RunOnUI([answered] { *answered = true; });
  while (!se.cancel && !g_noWait) {
    const uint64_t now = NowMs();
    if (now - se.openedAt >= kMaxWaitMs) break;
    LASTINPUTINFO in{sizeof in};
    GetLastInputInfo(&in);
    if (*answered && now - se.openedAt >= kStartMs && GetTickCount() - in.dwTime >= kIdleMs) break;
    Sleep(50);
  }
}

// LangForPath without going through the whole table for every file.
class LangCache {
 public:
  LangCache() {
    for (auto& l : Langs())
      if (l.files)
        for (auto& n : Split(l.files, L' ')) named_.insert(Lower(n));
  }
  const ::Lang* Of(const wstring& rel) {
    size_t slash = rel.rfind(L'\\');
    wstring name = Lower(rel.substr(slash == wstring::npos ? 0 : slash + 1));
    size_t dot = name.rfind(L'.');
    if (dot == wstring::npos || dot == 0 || named_.count(name)) return LangForPath(rel);
    auto [it, fresh] = byExt_.try_emplace(name.substr(dot));
    if (fresh) it->second = LangForPath(rel);
    return it->second;
  }

 private:
  std::unordered_set<wstring> named_;
  std::unordered_map<wstring, const ::Lang*> byExt_;
};

struct Stamp {
  uint64_t size = 0, mtime = 0;
};
uint64_t U64(DWORD hi, DWORD lo) { return (uint64_t)hi << 32 | lo; }

bool StampOf(const wstring& path, Stamp& s) {
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d) || (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
  s = {U64(d.nFileSizeHigh, d.nFileSizeLow), U64(d.ftLastWriteTime.dwHighDateTime, d.ftLastWriteTime.dwLowDateTime)};
  return true;
}

// The stamps of a list's files, reading a folder's entries at once instead of asking for every file (several
// times faster). The list is in tree order: only the folders above the present file are kept.
class Stamps {
 public:
  explicit Stamps(const wstring& root) : root_(root) {}
  bool Of(const wstring& rel, Stamp& s) {
    size_t slash = rel.rfind(L'\\');
    const wstring dir = slash == wstring::npos ? L"" : rel.substr(0, slash);
    while (!open_.empty() && !(open_.back().dir.empty() || dir == open_.back().dir ||
                               (dir.size() > open_.back().dir.size() && dir[open_.back().dir.size()] == L'\\' &&
                                dir.compare(0, open_.back().dir.size(), open_.back().dir) == 0)))
      open_.pop_back();
    if (open_.empty() || open_.back().dir != dir) Read(dir);
    auto& files = open_.back().files;
    auto it = files.find(Lower(rel.substr(slash == wstring::npos ? 0 : slash + 1)));
    if (it == files.end()) return StampOf(PathJoin(root_, rel), s);  // (a link, or it could not be read)
    s = it->second;
    return true;
  }

 private:
  struct Dir {
    wstring dir;
    std::unordered_map<wstring, Stamp> files;
  };
  void Read(const wstring& dir) {
    Dir d{dir};
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((PathJoin(root_, dir) + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        d.files[Lower(fd.cFileName)] = {U64(fd.nFileSizeHigh, fd.nFileSizeLow),
                                        U64(fd.ftLastWriteTime.dwHighDateTime, fd.ftLastWriteTime.dwLowDateTime)};
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
    open_.push_back(std::move(d));
  }
  wstring root_;
  std::vector<Dir> open_;
};

struct Todo {
  wstring rel;
  const ::Lang* lang;
  Stamp stamp;
  bool known;  // something is stored of it
};

// One run (see the top of the file).
class Run {
 public:
  Run(const std::shared_ptr<Session>& se) : se_(se), store_(*se->store) {}
  bool changed = false;

  void Go(std::shared_ptr<const fileindex::List> list, const std::unordered_set<wstring>& noted, bool full) {
    if (!Lock()) return;
    DropDamaged();
    if (!se_->cleaned) store_.RemoveGarbage();
    double t = Ms();
    Doing(L"comparing");
    std::vector<Todo> todo = Compare(*list, noted, full);
    fileindex::Release(std::move(list));
    if (store_.Bytes() > g_limits.workspace) {  // (no room for more, but what is there is kept up to date)
      std::erase_if(todo, [](const Todo& t) { return !t.known; });
      Stat([](Stats& s) { s.capped = true; });
    }
    Stat([&](Stats& s) { s.compareMs = Ms() - t; s.total = (int)todo.size(); });
    t = Ms();
    Doing(L"parsing");
    for (int tries = 0; !todo.empty() && !se_->cancel; tries++) {
      again_.clear();
      Parse(todo);
      todo = std::move(again_);
      if (todo.empty() || tries == 3) break;
      for (int i = 0; i < 20 && !se_->cancel; i++) Sleep(100);  // (held open by another program)
    }
    Stat([&](Stats& s) {
      s.parseMs = Ms() - t;
      s.unread.clear();
      for (auto& x : todo) s.unread.push_back(x.rel);
    });
    t = Ms();
    Doing(L"merging");
    Compact();
    Stat([&](Stats& s) { s.mergeMs = Ms() - t; });
    store_.Unlock();
    if (!se_->cleaned && !se_->cancel) {
      se_->cleaned = true;
      store_.PruneOthers();
    }
  }

 private:
  template <class F>
  void Stat(F fn) {
    std::lock_guard l(g_statMu);
    if (!se_->cancel) fn(g_stats);
  }

  bool Lock() {
    for (int i = 0; !se_->cancel; i++) {
      const bool held = store_.TryLock() == Store::Lock::Held;
      if (store_.Load()) changed = true, Show(*se_);
      if (held && store_.MayWrite()) return true;
      if (!held) Doing(L"another window is indexing this folder");
      for (int k = 0; k < 6 && !held && !se_->cancel; k++) Sleep(50);
    }
    return false;
  }

  // Segments a query found damaged: their files are parsed again.
  void DropDamaged() {
    g_damageSeen = false;
    Entries e = store_.Get();
    size_t n = std::erase_if(e, [](const Entry& x) { return x.seg->damaged.load(); });
    if (!n) return;
    store_.lost += (int)n;
    store_.Commit(std::move(e));
    changed = true;
    Show(*se_);
  }

  // Whether the path or a folder it is in was reported.
  static bool Noted(const std::unordered_set<wstring>& noted, const wstring& rel) {
    if (noted.empty()) return false;
    wstring p = Lower(rel);
    for (;;) {
      if (noted.count(p)) return true;
      size_t slash = p.rfind(L'\\');
      if (slash == wstring::npos) return false;
      p.resize(slash);
    }
  }

  std::vector<Todo> Compare(const fileindex::List& list, const std::unordered_set<wstring>& noted, bool full) {
    std::vector<Todo> todo;
    if (list.empty() && !IsDir(se_->root)) return todo;  // (the folder is gone, or its share: what is stored stays)
    for (int tries = 0; tries < 8; tries++) try {
        todo.clear();
        CompareNow(list, noted, full, todo);
        return todo;
      } catch (const Damaged&) {  // (thrown by one of the entries, which CompareNow marked)
        DropDamaged();
      }
    return todo;
  }

  void CompareNow(const fileindex::List& list, const std::unordered_set<wstring>& noted, bool full, std::vector<Todo>& todo) {
    const Entries& e = store_.Get();
    std::vector<std::vector<bool>> seen;
    for (auto& x : e) seen.emplace_back(x.seg->Files());
    LangCache langs;
    Stamps stamps(se_->root);
    int looked = 0;
    for (auto& rel : list) {
      if (se_->cancel) return;
      const ::Lang* lang = langs.Of(rel);
      if (!sym::Supported(lang)) continue;
      const uint64_t hash = PathHash(rel);
      const FileRec* rec = nullptr;
      std::vector<bool>* mark = nullptr;
      uint32_t file = 0;
      for (size_t i = 0; i < e.size() && !rec; i++)
        On(e[i], [&] {
          e[i].seg->FindPath(hash, [&](uint32_t f) {
            if (!e[i].Dead(f) && Widen(e[i].seg->Path(f)) == rel) rec = &e[i].seg->File(f), mark = &seen[i], file = f;
          });
        });
      if (rec && !full && !Noted(noted, rel)) {
        (*mark)[file] = true;
        continue;
      }
      Stamp s;
      looked++;
      if (!(full ? stamps.Of(rel, s) : StampOf(PathJoin(se_->root, rel), s))) continue;  // (gone: the list will follow)
      if (rec) (*mark)[file] = true;  // (what is stored serves until the new one is there)
      if (rec && rec->size == s.size && rec->mtime == s.mtime && rec->producer >= Producer() &&
          (rec->status == FileStatus::TooLarge) == (s.size > g_limits.fileBytes))
        continue;
      todo.push_back({rel, lang, s, rec != nullptr});
    }
    Entries next = e;
    int removed = 0;
    for (size_t i = 0; i < next.size(); i++) {
      std::vector<uint32_t> gone;
      for (uint32_t f = 0; f < seen[i].size(); f++)
        if (!seen[i][f] && !e[i].Dead(f)) gone.push_back(f);
      Kill(next[i], gone);
      removed += (int)gone.size();
    }
    if (removed) {
      std::erase_if(next, [](const Entry& x) { return x.deadCount == x.seg->Files(); });
      store_.Commit(std::move(next));
      changed = true;
      Show(*se_);
    }
    Stat([&](Stats& s) { s.looked = looked, s.removed = removed; });
  }

  // Reads from an entry; a damaged one is marked.
  template <class F>
  static void On(const Entry& e, F fn) {
    try {
      fn();
    } catch (const Damaged&) {
      e.seg->damaged = true;
      throw;
    }
  }

  void Parse(const std::vector<Todo>& todo) {
    std::atomic<size_t> next{0};
    auto work = [&] {
      job::OnThrow stop([&] { next = todo.size(); });  // (no memory: the others stop too)
      string raw, text;
      Unit u;
      for (size_t i; !se_->cancel && !capped_ && (i = next++) < todo.size();) {
        SetPace(i < kSoon ? Pace::Low : Pace::Background);
        One(todo[i], raw, text, u);
      }
    };
    // Mostly waiting for the disk (and the virus scanner): a second thread nearly halves the time. More would be the user's.
    unsigned n = g_threads ? g_threads : std::clamp(std::thread::hardware_concurrency() / 3, 1u, 3u);
    n = (unsigned)std::min<size_t>(n, todo.size() / 16 + 1);
    job::Crew more;
    for (unsigned k = 1; k < n; k++)
      more.Add([&] {
        work();
      });
    work();
    more.Join();
    if (!se_->cancel) Flush();
  }

  void One(const Todo& t, string& raw, string& text, Unit& u) {
    const wstring path = PathJoin(se_->root, t.rel);
    FileRec rec;
    rec.group = (uint8_t)sym::Group(t.lang);
    rec.producer = Producer();
    rec.size = t.stamp.size;
    rec.mtime = t.stamp.mtime;
    std::vector<LineCol> at;
    const double t0 = Ms();
    double t1 = t0;
    if (t.stamp.size > g_limits.fileBytes) rec.status = FileStatus::TooLarge;
    else {
      Stamp before, after;
      for (int tries = 0;; tries++) {
        if (!StampOf(path, before)) return;  // (gone: the list will follow)
        if (!ReadAll(path, raw, g_limits.fileBytes + 1)) {
          DWORD e = GetLastError();
          if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return;
          std::lock_guard l(mu_);
          again_.push_back(t);
          return;
        }
        // written while it was read: read again; if it goes on, the next report of the change brings it back
        if (!StampOf(path, after) || tries == 2 || (before.size == after.size && before.mtime == after.mtime)) break;
      }
      t1 = Ms();
      rec.size = before.size;
      rec.mtime = before.mtime;
      if (raw.size() > g_limits.fileBytes) rec.status = FileStatus::TooLarge;
      else if (!DecodeText(raw, text)) rec.status = FileStatus::Binary;
      else {
        LoneCrToLf(text);  // (lines as the editor counts them)
        if (!ParseStub(t.lang, path, text, u, &se_->cancel)) return;
        at = Places(u, text);
      }
    }
    const double t2 = Ms();
    std::lock_guard l(mu_);
    const double t3 = Ms();
    batch_->Add(Narrow(t.rel), rec, rec.status == FileStatus::Ok ? &u : nullptr, &at);
    paths_.push_back(t.rel);
    Stat([&](Stats& s) { s.done++, s.parsed++, s.bytes += rec.status == FileStatus::Ok ? raw.size() : 0, s.readMs += t1 - t0, s.unitMs += t2 - t1, s.storeMs += Ms() - t3, s.langMs[t.lang->id] += t2 - t1; });
    if (batch_->Memory() > g_limits.batch) Flush();
    // a file at the limit leaves large buffers behind
    if (raw.capacity() > (1u << 20)) string().swap(raw), string().swap(text), u = Unit();
  }

  // Writes what was parsed and puts it in the place of what was there. (With mu_ held, or no other thread.)
  void Flush() {
    if (!batch_->Files()) return;
    auto seg = store_.Write(*batch_);
    batch_ = std::make_unique<Batch>();
    std::vector<wstring> paths = std::move(paths_);
    paths_.clear();
    if (!seg) {  // (not even memory for it)
      capped_ = true;
      return;
    }
    Entries next = store_.Get();
    std::vector<std::vector<uint32_t>> old(next.size());
    for (auto& rel : paths) {
      const uint64_t hash = PathHash(rel);
      for (size_t i = 0; i < next.size(); i++) try {
          On(next[i], [&] {
            next[i].seg->FindPath(hash, [&](uint32_t f) {
              if (!next[i].Dead(f) && IEq(Widen(next[i].seg->Path(f)), rel)) old[i].push_back(f);
            });
          });
        } catch (const Damaged&) {  // (dropped by the next run)
        }
    }
    for (size_t i = 0; i < next.size(); i++) Kill(next[i], old[i]);
    std::erase_if(next, [](const Entry& x) { return x.deadCount == x.seg->Files(); });
    next.push_back(MakeEntry(std::move(seg)));
    store_.Commit(std::move(next));
    changed = true;
    if (store_.Bytes() > g_limits.workspace) {
      capped_ = true;
      Stat([](Stats& s) { s.capped = true; });
    }
    Compact();
    Show(*se_);
  }

  void Compact() {
    bool all;
    {
      std::lock_guard l(g_mu);
      all = std::exchange(g_compactAll, false);
    }
    bool any = false;
    try {
      while (!se_->cancel && store_.Compact(se_->cancel, all)) any = true, all = false;
    } catch (const Damaged&) {
      ReportDamage();
    }
    if (any) changed = true, Show(*se_);
  }

  std::shared_ptr<Session> se_;
  Store& store_;
  std::mutex mu_;  // guards the rest while several threads parse
  std::unique_ptr<Batch> batch_ = std::make_unique<Batch>();
  std::vector<wstring> paths_;
  std::vector<Todo> again_;
  std::atomic<bool> capped_{false};
};

void OnDamage();
constexpr int kTries = 3;  // a run that got no memory

void Worker(std::shared_ptr<Session> se) {
  g_onDamage = OnDamage;
  if (!se->store) {
    double t = Ms();
    se->store = std::make_unique<Store>(se->root);
    if (se->store->Load()) {
      Show(*se);
      for (auto& e : se->store->Get()) try {
          e.seg->WarmHash();  // (the UI thread looks up names of the open file next)
        } catch (const Damaged&) {
          e.seg->damaged = true;
        }
      Fire(se);
    }
    std::lock_guard l(g_statMu);
    if (!se->cancel) g_stats.openMs = Ms() - t;
  }
  for (int failed = 0;;) {
    std::shared_ptr<const fileindex::List> list;
    std::unordered_set<wstring> noted;
    bool full, first;
    {
      std::lock_guard l(g_mu);
      if (se->cancel) return;
      if (!g_dirty) {
        g_worker = false;
        g_building = g_first;
        Doing(L"idle");
        return;
      }
      first = g_first;
      if (first) Doing(L"waiting for a pause");
    }
    const double t = Ms();
    if (first) WaitForPause(*se);
    {
      std::lock_guard l(g_mu);
      if (se->cancel) return;
      list.swap(g_list);
      noted.swap(g_noted);
      full = std::exchange(g_full, false);
      g_dirty = false;
      std::lock_guard k(g_statMu);
      const double open = g_stats.openMs;
      const int runs = g_stats.runs;
      g_stats = {};
      g_stats.openMs = open;
      g_stats.runs = runs + 1;
      g_stats.waitMs = Ms() - t;
    }
    SetPace(Pace::Low);
    bool changed = false, again = false;
    try {
      Run run(se);
      run.Go(std::move(list), noted, full);
      changed = run.changed;
      failed = 0;
    } catch (const std::bad_alloc&) {  // (what was committed stays)
      se->store->Unlock();
      changed = true;
      again = ++failed <= kTries;
    } catch (const std::exception&) {
      se->store->Unlock();
    }
    SetPace(Pace::Normal);
    TrimNow();
    _heapmin();
    if (again) {  // a part of the files: still being made until it was tried again (kTries times)
      Doing(L"no memory: again soon");
      for (int i = 0; i < failed * 30 && !se->cancel; i++) Sleep(100);
      auto files = fileindex::Get();
      std::lock_guard l(g_mu);
      if (se->cancel) return;
      if (!g_dirty) g_list = std::move(files);
      g_dirty = g_full = true;
      continue;
    }
    {
      std::lock_guard l(g_mu);
      if (se->cancel) return;
      g_first = false;
    }
    if (changed || first) Fire(se);
  }
}

// A query or a run met a damaged segment (UI thread): it is dropped and its files are parsed again.
void OnDamage() {
  wstring root;
  {
    std::lock_guard l(g_mu);
    if (!g_se || fileindex::Building()) return;  // (the list that is being made starts a run)
    root = g_se->root;
    g_full = true;
  }
  Rebuild(root);
}

void Start(const std::shared_ptr<Session>& se) {
  StartJob([se] { Worker(se); }, [se] {  // (not even a run could be made: the next change of a file starts one)
    {
      std::lock_guard l(g_mu);
      if (se->cancel) return;
      g_worker = g_building = g_first = g_dirty = false;
      g_full = true;
    }
    if (onReady) onReady();
  });
}
}  // namespace

void Open(const wstring& root) {
  std::shared_ptr<Session> se;
  std::shared_ptr<const fileindex::List> list;
  {
    std::lock_guard l(g_mu);
    if (g_se ? IEq(g_se->root, root) : root.empty()) return;
    if (g_se) g_se->cancel = true;
    g_se.reset();
    list.swap(g_list);
    g_noted.clear();
    g_dirty = false;
    g_full = true;
    {
      std::lock_guard k(g_statMu);
      g_stats = {};
    }
    g_building = g_first = g_worker = !root.empty();
    Publish(root, {});
    if (!root.empty()) {
      se = g_se = std::make_shared<Session>();
      se->root = root;
      se->openedAt = NowMs();
    }
  }
  fileindex::Release(std::move(list));
  if (se) Start(se);
}

void Changed(const std::vector<wstring>& paths) {
  std::lock_guard l(g_mu);
  if (!g_se || g_full) return;
  for (auto& p : paths) {
    if (!PathUnder(p, g_se->root)) continue;
    wstring rel = Lower(PathRel(p, g_se->root));
    if (rel.empty() || g_noted.size() >= kMaxNoted) {
      g_full = true;
      g_noted.clear();
      return;
    }
    if (rel.compare(0, 5, L".git\\") != 0) g_noted.insert(std::move(rel));
  }
}

void Rebuild(const wstring& root) {
  Open(root);
  if (root.empty()) return;
  auto list = fileindex::Get();
  std::shared_ptr<Session> start;
  {
    std::lock_guard l(g_mu);
    g_list.swap(list);
    g_dirty = true;
    if (!g_worker) {
      g_building = g_worker = true;
      start = g_se;
    }
  }
  fileindex::Release(std::move(list));
  if (start) Start(start);
}

bool Building() { return g_building; }

// ---------------------------------------------------------------- test hooks
namespace {
bool Same(Span a, Span b) { return a.pos == b.pos && a.len == b.len; }
bool Same(List a, List b) { return a.first == b.first && a.count == b.count; }

// "" or what differs in the declaration parts.
string Differs(const Unit& a, const Unit& b) {
  if (a.atoms != b.atoms) return "atoms";
  if (a.lists != b.lists) return "lists";
  if (a.idents != b.idents) return "idents";
  if (a.errors != b.errors) return "errors";
  if (a.decls.size() != b.decls.size()) return "number of decls";
  if (a.types.size() != b.types.size()) return "number of types";
  if (a.imports.size() != b.imports.size()) return "number of imports";
  for (size_t i = 0; i < a.decls.size(); i++) {
    const Decl &x = a.decls[i], &y = b.decls[i];
    if (x.kind != y.kind || x.flags != y.flags || x.name != y.name || x.parent != y.parent || !Same(x.nameSpan, y.nameSpan) ||
        !Same(x.span, y.span) || !Same(x.body, y.body) || !Same(x.doc, y.doc) || !Same(x.visible, y.visible) || x.type != y.type ||
        !Same(x.bases, y.bases) || x.init != y.init || !Same(x.returns, y.returns) || x.lambda != y.lambda || x.paramIndex != y.paramIndex)
      return "decl " + std::to_string(i);
  }
  for (size_t i = 0; i < a.types.size(); i++) {
    const Type &x = a.types[i], &y = b.types[i];
    if (x.kind != y.kind || x.name != y.name || x.a != y.a || x.b != y.b || !Same(x.args, y.args) || x.decl != y.decl ||
        !Same(x.span, y.span) || !Same(x.nameSpan, y.nameSpan))
      return "type " + std::to_string(i);
  }
  for (size_t i = 0; i < a.imports.size(); i++) {
    const Import &x = a.imports[i], &y = b.imports[i];
    if (x.kind != y.kind || x.flags != y.flags || x.module != y.module || x.name != y.name || x.alias != y.alias || x.scope != y.scope ||
        x.type != y.type || !Same(x.span, y.span) || !Same(x.moduleSpan, y.moduleSpan) || !Same(x.nameSpan, y.nameSpan) || !Same(x.aliasSpan, y.aliasSpan))
      return "import " + std::to_string(i);
  }
  return "";
}

// A Unit with every field in use, among them values no parser makes: what is written must come back.
Unit RandomUnit(uint32_t& seed) {
  auto r = [&](uint32_t n) {
    seed = seed * 1664525 + 1013904223;
    return n ? (seed >> 8) % n : 0;
  };
  auto big = [&] { return r(4) ? r(200) : r(4) ? r(1 << 20) : (r(1 << 16) << 16 | r(1 << 16)); };
  auto span = [&] { return r(3) ? Span{big(), big()} : Span{}; };
  Unit u;
  Builder b(u);
  for (uint32_t i = 0, n = r(60); i < n; i++) {
    string s;
    for (uint32_t k = 0, len = 1 + (r(20) ? r(12) : r(3000)); k < len; k++) s += r(10) ? (char)('A' + r(58)) : (char)r(256);
    b.Intern(s);
  }
  const uint32_t na = (uint32_t)u.atoms.size();
  for (uint32_t i = 0, n = r(80); i < n; i++) u.lists.push_back(big());
  for (uint32_t i = 0, n = r(60); i < n; i++) {
    Decl d;
    d.kind = (DeclKind)r(23);
    d.flags = r(3) ? 1u << r(26) : big();
    d.name = r(na);
    d.parent = i && r(2) ? r(i) : kNone;
    d.nameSpan = span(), d.span = span(), d.body = span(), d.doc = span(), d.visible = span();
    d.type = r(2) ? big() : 0;
    d.bases = {r(2) ? big() : 0, r(3)};
    if (!r(4)) d.init = big(), d.returns = {big(), big()}, d.lambda = big();
    d.paramIndex = (uint16_t)(r(2) ? r(65536) : 0);
    u.decls.push_back(d);
  }
  for (uint32_t i = 0, n = r(60); i < n; i++) {
    Type t;
    t.kind = (TypeKind)(1 + r(16));
    t.name = r(na), t.a = r(2) ? big() : 0, t.b = r(2) ? big() : 0;
    t.args = {r(2) ? big() : 0, r(3)};
    t.decl = r(2) ? r(100) : kNone;
    t.span = span(), t.nameSpan = span();
    u.types.push_back(t);
  }
  for (uint32_t i = 0, n = r(10); i < n; i++) {
    Import m;
    m.kind = (ImportKind)r(10);
    m.flags = r(16), m.module = r(na), m.name = r(na), m.alias = r(na), m.scope = r(2) ? r(100) : kNone, m.type = big();
    m.span = span(), m.moduleSpan = span(), m.nameSpan = span(), m.aliasSpan = span();
    u.imports.push_back(m);
  }
  for (Atom a = 1; a < na; a++)
    if (r(3)) u.idents.push_back(a);
  u.errors = r(3) ? 0 : big();
  return u;
}

// Batches of random units written to memory, some of their files superseded, merged, and read back.
wstring RoundTrip(int rounds) {
  uint32_t seed = 12345;
  int units = 0;
  std::atomic<bool> no{false};
  for (int round = 0; round < rounds; round++) {
    std::vector<MergeInput> in;
    std::vector<Unit> live;
    std::vector<std::vector<LineCol>> places;
    DWORD err;
    const int segs = 1 + round % 5;
    for (int s = 0; s < segs; s++) {
      Batch b;
      std::vector<Unit> all;
      std::vector<std::vector<LineCol>> at;
      std::vector<uint8_t> dead(8);
      for (int f = 0; f < 1 + round % 17; f++) {
        all.push_back(RandomUnit(seed));
        at.emplace_back(all.back().decls.size());
        for (size_t d = 0; d < at.back().size(); d++)
          if (all.back().decls[d].nameSpan.len) at.back()[d] = {(seed >> 5) % 5000, (seed >> 9) % 300}, seed = seed * 69069 + 1;
        b.Add("f" + std::to_string(s) + "_" + std::to_string(f), {}, &all.back(), &at.back());
        if (seed >> 20 & 1) dead[f / 8] |= 1 << (f % 8);
      }
      auto seg = b.Write({}, err);
      if (!seg) return L"error: not written";
      for (uint32_t f = 0; f < all.size(); f++) {
        Unit u;
        std::vector<LineCol> p;
        seg->Decode(f, u, p);
        string d = Differs(all[f], u);
        if (d.empty() && p != at[f]) d = "places";
        if (!d.empty()) return Format(L"DIFFERENT round %d segment %d file %d: ", round, s, f) + Widen(d);
        units++;
        if (!(dead[f / 8] >> (f % 8) & 1)) live.push_back(all[f]), places.push_back(at[f]);
      }
      in.push_back({seg, dead});
    }
    auto m = Merge(in, {}, no, err);
    if (!m || m->Files() != live.size()) return Format(L"DIFFERENT round %d: merged files", round);
    for (uint32_t f = 0; f < live.size(); f++) {
      Unit u;
      std::vector<LineCol> p;
      m->Decode(f, u, p);
      string d = Differs(live[f], u);
      if (d.empty() && p != places[f]) d = "places";
      if (!d.empty()) return Format(L"DIFFERENT round %d merged file %d: ", round, f) + Widen(d);
    }
  }
  return Format(L"same: %d units, stored and merged", units);
}

std::mutex g_testMu;
wstring g_verify = L"not run";

// Every stored unit against a fresh parse, the tables against the units, and the files against the list.
void Verify(std::shared_ptr<const fileindex::List> list, wstring root) {
  auto snap = Current();
  int files = 0, stale = 0, bad = 0, invalid = 0;
  wstring first;
  auto say = [&](const wstring& s) {
    if (first.size() < 1500) first += L"\n  " + s;
  };
  std::unordered_set<wstring> have;
  string raw, text;
  snap->EachFile([&](FileRef r) {
    auto f = snap->UnitAt(r);
    if (!f) return bad++, true;
    have.insert(Lower(f->path));
    files++;
    if (f->overlay) return true;
    Stamp s;
    if (!StampOf(f->path, s) || s.size != f->size || s.mtime != f->mtime) return stale++, say(L"stale: " + f->path), true;
    Unit u;
    if (!ReadAll(f->path, raw) || !DecodeText(raw, text) || !ParseStub(LangForPath(f->path), f->path, text, u)) return bad++, say(L"unreadable: " + f->path), true;
    string d = Differs(u, *f->unit);
    if (d.empty() && Places(u, text) != f->at) d = "places";
    if (!d.empty()) bad++, say(f->path + L": " + Widen(d));
    if (string v = Validate(u, text); !v.empty()) invalid++, say(L"not well formed: " + f->path + L": " + Widen(v.substr(0, v.find('\n'))));
    return true;
  });
  int missing = 0, listed = 0;
  for (auto& rel : *list) {
    if (!sym::Supported(LangForPath(rel))) continue;
    listed++;
    if (!have.count(Lower(PathJoin(root, rel)))) missing++;
  }
  int skipped = 0;  // (too large or binary: known, without a Unit)
  {
    std::lock_guard l(g_mu);
    if (g_se && g_se->store && !g_worker)
      for (auto& e : g_se->store->Get())
        for (uint32_t f = 0; f < e.seg->Files(); f++) skipped += !e.Dead(f) && e.seg->File(f).status != FileStatus::Ok;
  }
  string tables = CheckTables();
  std::lock_guard l(g_testMu);
  g_verify = Format(L"%s files=%d listed=%d notStored=%d stale=%d different=%d malformed=%d tables=%s", bad || stale || missing != skipped || !tables.empty() ? L"DIFFERENT" : L"same",
                    files, listed, missing, stale, bad, invalid, tables.empty() ? L"ok" : Widen(tables).c_str()) + first;
}

wstring HitLine(const Snapshot& s, const DeclHit& h) {
  wstring chain;
  for (auto& c : s.Chain(h)) chain += Widen(c.name) + L"::";
  return Format(L"%s:%u:%u pos=%u kind=%d flags=%x score=%d ", PathRel(s.PathOf(h.file), s.Root()).c_str(), h.at.line + 1, h.at.col16 + 1, h.pos,
                (int)h.kind, h.flags, h.score) + chain + Widen(h.name);
}

// How long the queries take, with names taken evenly from the index.
wstring Bench() {
  auto s = Current();
  std::vector<string> names;
  std::vector<wstring> paths;
  size_t k = 0, step = std::max<size_t>(1, s->FileCount() / 1000);
  s->EachFile([&](FileRef f) {
    if (k++ % step) return true;
    auto d = s->Declarations(f);
    if (!d.empty()) names.push_back(d[d.size() / 2].name);
    paths.push_back(s->PathOf(f));
    return true;
  });
  if (names.empty()) return L"error: empty";
  wstring out = Format(L"names=%d", (int)names.size());
  auto time = [&](const wchar_t* what, size_t n, auto fn) {
    double sum = 0, worst = 0;
    size_t results = 0;
    for (size_t i = 0; i < n; i++) {
      double t = Ms();
      results += fn(i);
      t = Ms() - t;
      sum += t, worst = std::max(worst, t);
    }
    out += Format(L"\n%s: n=%d avg=%.4f ms max=%.3f ms results=%.1f", what, (int)n, sum / n, worst, (double)results / n);
  };
  time(L"exact", names.size(), [&](size_t i) { return s->Exact(names[i]).size(); });
  time(L"exact absent", names.size(), [&](size_t i) { return s->Exact(names[i] + "_q7").size(); });
  time(L"knownkind", names.size(), [&](size_t i) { return (size_t)s->KnownKind(names[i]).has_value(); });
  time(L"fileswith", names.size(), [&](size_t i) { return s->FilesWith(names[i]).size(); });
  time(L"unitof", paths.size(), [&](size_t i) {
    auto f = s->UnitOf(paths[i]);  // (null: damaged)
    return f ? f->unit->decls.size() : 0;
  });
  for (int len : {1, 2, 3, 5})
    time(Format(L"prefix %d", len).c_str(), std::min<size_t>(names.size(), 200), [&](size_t i) { return s->Prefix(names[i].substr(0, len), 400).size(); });
  for (int len : {1, 2, 3, 4, 6, 9})
    time(Format(L"fuzzy %d", len).c_str(), std::min<size_t>(names.size(), 20), [&](size_t i) {
      wstring w = Widen(names[i * names.size() / 20]), p;
      for (int c = 0; c < len && c * (int)w.size() / len < (int)w.size(); c++) p += w[c * w.size() / len];
      return s->Fuzzy(p, 300, p.size() >= 3).size();
    });
  return out;
}
}  // namespace

// lang index
//   state                          files, declarations, segments, bytes, what is going on, skipped files and why
//   wait [ms]                      until there is nothing left to do (does not wait for the user to pause); holds up the window
//   verify | verifyresult          compares everything with a fresh parse (on a thread) | the outcome
//   exact|files <name>, prefix|fuzzy [n] <text>, unit <path>, members <path>|<decl or -1>
//   dump <file>                    every declaration found by name: path, line, column, kind, flags, container, name
//   bench                          how long the queries take
//   roundtrip [n]                  random units through segments and merging
//   compact                        merges everything into one segment with the next run (starts one)
//   recheck                        looks at every file again
//   overlay <path> > <file>        the text of <file> as the unsaved content of <path>;  overlay <path>: removed
//   set threads|background|nowait|segment|workspace|total|filebytes|age|batch|write <n>     (write: bytes until the disk is full)
//   crash <point> [skip]           ends the process at a point of writing (segment.h)
wstring Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  const wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  auto snap = Current();
  auto number = [&](wstring& text, int def) {  // a leading count
    size_t e = text.find(L' ');
    if (e == wstring::npos || text.find_first_not_of(L"0123456789") < e) return def;
    int n = _wtoi(text.c_str());
    text = Trim(text.substr(e + 1));
    return n;
  };
  if (op == L"state") {
    Entries entries;
    Stats st;
    wstring dir, problem;
    int lost = 0, merges = 0;
    bool building = Building(), idle;
    {
      std::lock_guard l(g_mu);
      std::lock_guard k(g_statMu);
      st = g_stats;
      idle = !g_worker;
      if (g_se && g_se->store && idle) {  // (the worker's otherwise)
        entries = g_se->store->Get();
        dir = g_se->store->Dir();
        problem = g_se->store->Problem();
        lost = g_se->store->lost;
        merges = g_se->store->merges;
      }
    }
    uint64_t bytes = 0, dead = 0, memory = 0;
    int large = 0, binary = 0;
    wstring skipped;
    for (auto& e : entries) try {
        (e.seg->InMemory() ? memory : bytes) += e.seg->Bytes();
        dead += e.deadCount;
        for (uint32_t f = 0; f < e.seg->Files(); f++) {
          const FileRec& r = e.seg->File(f);
          if (e.Dead(f) || r.status == FileStatus::Ok) continue;
          (r.status == FileStatus::TooLarge ? large : binary)++;
          if (large + binary <= 20)
            skipped += Format(L"\n  %s (%s): ", r.status == FileStatus::TooLarge ? L"too large" : L"binary", FormatSize(r.size).c_str()) + Widen(e.seg->Path(f));
        }
      } catch (const Damaged&) {
        skipped += L"\n  (a damaged segment)";
      }
    for (auto& u : st.unread) skipped += L"\n  could not be read: " + u;
    wstring s = Format(L"building=%d idle=%d doing=%s files=%d decls=%llu segments=%d bytes=%llu memory=%llu superseded=%llu persistent=%d lost=%d merges=%d",
                       (int)building, (int)idle, st.doing.c_str(), (int)snap->FileCount(), snap->DeclCount(), (int)entries.size(), bytes, memory, dead,
                       (int)problem.empty(), lost, merges);
    s += Format(L"\nrun=%d looked=%d toparse=%d parsed=%d removed=%d read=%llu open=%.1fms waited=%.0fms compare=%.1fms parse=%.0fms merge=%.0fms", st.runs, st.looked,
                st.total, st.parsed, st.removed, st.bytes, st.openMs, st.waitMs, st.compareMs, st.parseMs, st.mergeMs);
    s += Format(L"\nstages: read=%.0fms unit=%.0fms store=%.0fms", st.readMs, st.unitMs, st.storeMs);
    for (auto& [id, ms] : st.langMs) s += Format(L" %s=%.0f", id.c_str(), ms);
    s += Format(L"\nskipped: large=%d binary=%d unread=%d sizecap=%s full=%d", large, binary, (int)st.unread.size(), FormatSize(g_limits.fileBytes).c_str(), (int)st.capped) + skipped;
    if (!dir.empty()) s += L"\ndir=" + dir;
    if (!problem.empty()) s += L"\nproblem=" + problem;
    return s;
  }
  if (op == L"wait") {
    const uint64_t end = NowMs() + (rest.empty() ? 50000 : _wtoi(rest.c_str()));
    const bool was = g_noWait.exchange(true);
    while (Building() && NowMs() < end) Sleep(10);
    g_noWait = was;
    return Building() ? L"busy" : L"idle";
  }
  if (op == L"verify") {
    wstring root;
    {
      std::lock_guard l(g_mu);
      if (!g_se) return L"error: no folder";
      root = g_se->root;
    }
    {
      std::lock_guard l(g_testMu);
      g_verify = L"running";
    }
    StartJob([list = fileindex::Get(), root] { Verify(list, root); }, [] {
      std::lock_guard l(g_testMu);
      g_verify = L"no memory";
    });
    return L"started";
  }
  if (op == L"verifyresult") {
    std::lock_guard l(g_testMu);
    return g_verify;
  }
  if (op == L"exact" || op == L"fuzzy") {
    wstring text = rest;
    const int n = number(text, op == L"exact" ? 200 : 20);
    double t = Ms();
    auto hits = op == L"exact" ? snap->Exact(Narrow(text)) : snap->Fuzzy(text, n, text.size() >= 3);
    t = Ms() - t;
    wstring s = Format(L"%d in %.3f ms", (int)hits.size(), t);
    for (size_t i = 0; i < hits.size() && (int)i < n; i++) s += L"\n" + HitLine(*snap, hits[i]);
    return s;
  }
  if (op == L"prefix") {
    wstring text = rest;
    const int n = number(text, 20);
    double t = Ms();
    auto hits = snap->Prefix(Narrow(text), n);
    t = Ms() - t;
    wstring s = Format(L"%d in %.3f ms", (int)hits.size(), t);
    for (auto& h : hits) s += Format(L"\n%d ", h.kinds) + Widen(h.name);
    return s;
  }
  if (op == L"files") {
    double t = Ms();
    auto files = snap->FilesWith(Narrow(rest));
    t = Ms() - t;
    wstring s = Format(L"%d in %.3f ms", (int)files.size(), t);
    for (size_t i = 0; i < files.size() && i < 200; i++) s += L"\n" + PathRel(files[i], snap->Root());
    return s;
  }
  if (op == L"unit") {
    double t = Ms();
    auto f = snap->UnitOf(rest);
    t = Ms() - t;
    if (!f) return L"error: not indexed";
    return Format(L"decls=%d types=%d imports=%d atoms=%d idents=%d group=%d size=%llu overlay=%d bodies=%d in %.3f ms", (int)f->unit->decls.size(), (int)f->unit->types.size() - 1,
                  (int)f->unit->imports.size(), (int)f->unit->atoms.size() - 1, (int)f->unit->idents.size(), f->group, f->size, (int)f->overlay, (int)f->unit->bodies, t);
  }
  if (op == L"members") {
    size_t bar = rest.rfind(L'|');
    FileRef f = snap->Find(rest.substr(0, bar));
    if (!f.ok()) return L"error: not indexed";
    int d = bar == wstring::npos ? -1 : _wtoi(rest.c_str() + bar + 1);
    wstring s;
    for (auto& h : snap->Members(f, d < 0 ? kNone : (DeclId)d)) s += Format(L"#%u ", h.decl) + HitLine(*snap, h) + L"\n";
    return s.empty() ? L"none" : s;
  }
  if (op == L"dump") {
    std::vector<string> lines;
    sym::ForEach([&](const wstring& path, const sym::Symbol& s) {
      lines.push_back(Narrow(PathRel(path, snap->Root())) + "\t" + std::to_string(s.pos) + "\t" + std::to_string(s.line) + "\t" + std::to_string(s.col16) + "\t" +
                      std::to_string((int)s.kind) + "\t" + (s.decl ? "1" : "0") + "\t" + s.container + "\t" + s.name + "\n");
      return true;
    });
    std::sort(lines.begin(), lines.end());
    string all;
    for (auto& x : lines) all += x;
    return WriteAtomic(rest, all) ? Format(L"ok %d", (int)lines.size()) : L"error: cannot write";
  }
  if (op == L"bench") return Bench();
  if (op == L"roundtrip") return RoundTrip(rest.empty() ? 200 : _wtoi(rest.c_str()));
  if (op == L"compact" || op == L"recheck") {
    wstring root;
    {
      std::lock_guard l(g_mu);
      if (!g_se) return L"error: no folder";
      root = g_se->root;
      if (op == L"compact") g_compactAll = true;
      else g_full = true;
    }
    Rebuild(root);
    return L"ok";
  }
  if (op == L"overlay") {
    size_t gt = rest.find(L" > ");
    const wstring path = Trim(rest.substr(0, gt));
    if (gt == wstring::npos) return RemoveOverlay(path), L"ok";
    string raw, text;
    if (!ReadAll(Trim(rest.substr(gt + 3)), raw) || !DecodeText(raw, text)) return L"error: cannot read";
    auto u = std::make_shared<Unit>();
    ParseStub(LangForPath(path), path, text, *u);
    double t = Ms();
    SetOverlay(path, u, text);
    return Format(L"ok decls=%d in %.3f ms", (int)u->decls.size(), Ms() - t);
  }
  if (op == L"set") {
    wchar_t what[32] = {};
    unsigned long long n = 0;
    if (swscanf_s(rest.c_str(), L"%31s %llu", what, 32u, &n) != 2) return L"error: set <what> <n>";
    const wstring w = what;
    if (w == L"threads") g_threads = (int)n;
    else if (w == L"background") g_background = n != 0;
    else if (w == L"nowait") g_noWait = n != 0;
    else if (w == L"segment") g_limits.segment = n;
    else if (w == L"workspace") g_limits.workspace = n;
    else if (w == L"total") g_limits.total = n;
    else if (w == L"filebytes") g_limits.fileBytes = n;
    else if (w == L"age") g_limits.maxAgeDays = n;
    else if (w == L"batch") g_limits.batch = (size_t)n;
    else if (w == L"write") g_writeLimit = n;
    else return L"error: set what?";
    return L"ok";
  }
  if (op == L"crash") {
    int at = 0, skip = 0;
    swscanf_s(rest.c_str(), L"%d %d", &at, &skip);
    g_crashSkip = skip;
    g_crashAt = at;
    return L"ok";
  }
  return L"error: lang index state|wait|verify|verifyresult|exact|files|prefix|fuzzy|unit|members|dump|bench|roundtrip|compact|recheck|overlay|set|crash";
}
}  // namespace lang::index
