#include "review.h"

#include <condition_variable>

#include "files.h"
#include "linediff.h"
#include "localhistory.h"
#include "proc.h"
#include "settings.h"
#include "textio.h"

namespace review {
std::function<void()> onChanged;

namespace {
const char* const kAbsent = "-";   // the file did not exist
const char* const kUnknown = "?";  // content not known
constexpr size_t kMaxTracked = 5000;

enum JobKind { kSeed, kChanged, kRecheck, kAccept, kCheckpoint };
struct Job {
  JobKind kind;
  wstring path, top;
  bool own = false;
  uint64_t limit = 0;  // kSeed: skip files larger than this (0 = the general limit)
  int tries = 0;       // (without memory: tried again a few times)
};
struct Tracked {
  wstring path;  // original case
  string id;     // blob id, kAbsent or kUnknown
  bool head = false;  // id is what was committed when the change was first seen
};

struct Core {
  wstring root, dir;  // workspace, blob directory
  // Held while this tracker lives. Only one window owns a workspace's history folder; a second window on
  // the same folder gets a private one (primary == false) that is not kept across restarts.
  std::shared_ptr<void> lock;
  bool primary = true;
  uint64_t openedAt = 0;
  uint64_t maxBytes = 2 << 20;
  std::mutex qmu;
  std::condition_variable cv;
  std::deque<Job> q;
  bool quit = false;
  // state shared with the UI thread (Revert, DiffText)
  std::mutex smu;
  std::unordered_map<wstring, string> known;  // lower-case path -> last content seen
  std::unordered_map<wstring, wstring> names;  // lower-case path -> the path as written (for every key of known)
  std::unordered_map<wstring, Tracked> base;  // lower-case path -> content at the checkpoint
  std::unordered_map<wstring, Entry> entries;
  uint64_t checkpoint = 0;
  bool dirty = false;  // worker only
  // worker only: committed (HEAD) versions fetched in one go for a burst of changes, see PrefetchHead
  enum class Head { Blob, Missing, Tree, Skip };
  struct HeadEntry {
    Head state;
    string bytes;
  };
  std::unordered_map<wstring, HeadEntry> head;
};
std::shared_ptr<Core> g;  // UI thread
std::vector<Entry> uiEntries;
uint64_t uiCheckpoint = 0;

uint64_t WallMs() {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  return (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000;
}

string BlobId(const string& bytes) {
  uint64_t h = 1469598103934665603ull;
  for (unsigned char c : bytes) h = (h ^ c) * 1099511628211ull;
  char buf[40];
  sprintf_s(buf, "%016llx%08x", (unsigned long long)h, (unsigned)bytes.size());
  return buf;
}
bool IsBlob(const string& id) { return id.size() > 1; }
wstring BlobPath(const Core& c, const string& id) { return PathJoin(c.dir, Widen(id)); }

string StoreBlob(const Core& c, const string& bytes) {
  string id = BlobId(bytes);
  wstring p = BlobPath(c, id);
  if (!IsFile(p)) WriteAtomic(p, bytes);
  return id;
}
bool LoadBlob(const Core& c, const string& id, string& out) {
  out.clear();
  if (id == kAbsent) return true;
  if (!IsBlob(id)) return false;
  return ReadAll(BlobPath(c, id), out);
}

enum class Cur { Text, Absent, Skip };
// Reads a file to track: text files up to the size limit only.
Cur ReadCurrent(const Core& c, const wstring& path, string& bytes, uint64_t limit = 0) {
  if (!limit) limit = c.maxBytes;
  bytes.clear();
  WIN32_FILE_ATTRIBUTE_DATA fa;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) {
    DWORD e = GetLastError();
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? Cur::Absent : Cur::Skip;
  }
  if (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return Cur::Skip;
  uint64_t size = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
  if (size > limit) return Cur::Skip;
  if (!ReadAll(path, bytes, limit)) return Cur::Skip;
  if (LooksBinary(bytes.data(), std::min<size_t>(bytes.size(), 8000))) return Cur::Skip;
  return Cur::Text;
}

bool CreatedSince(const Core& c, const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA fa;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return false;
  uint64_t ms = (((uint64_t)fa.ftCreationTime.dwHighDateTime << 32) | fa.ftCreationTime.dwLowDateTime) / 10000;
  return ms + 2000 >= c.openedAt;
}

string Decode(const string& bytes) {
  TextFormat f = DetectFormat(bytes.data(), bytes.size(), false);
  return ToUtf8(bytes.data(), bytes.size(), f);
}

// Lines without the artificial empty one after a final newline.
std::vector<std::string_view> Lines(const string& text) {
  auto v = linediff::SplitLines(text);
  if (!v.empty() && v.back().empty()) v.pop_back();
  return v;
}

// Recomputes the list entry of one tracked file.
void Recompute(Core& c, const wstring& key) {
  Tracked t;
  string cur;
  {
    std::lock_guard lk(c.smu);
    auto b = c.base.find(key);
    if (b == c.base.end()) return;
    t = b->second;
    auto k = c.known.find(key);
    cur = k == c.known.end() ? string(kAbsent) : k->second;
    if (t.id == cur) {  // back to the checkpoint content
      c.base.erase(b);
      c.entries.erase(key);
      c.dirty = true;
      return;
    }
  }
  Entry e;
  e.path = t.path;
  e.time = WallMs();
  e.hasBase = t.id != kUnknown;
  e.committed = t.head;
  e.letter = t.id == kAbsent ? L'A' : cur == kAbsent ? L'D' : L'M';
  if (e.hasBase) {
    string a, b;
    LoadBlob(c, t.id, a);
    LoadBlob(c, cur, b);
    string ta = Decode(a), tb = Decode(b);
    auto la = Lines(ta), lb = Lines(tb);
    for (auto& h : linediff::Hunks(la, lb)) e.removed += h.a1 - h.a0, e.added += h.b1 - h.b0;
    if (e.letter == L'M' && !e.added && !e.removed) {
      // only line endings or the encoding differ (git checks files out with CRLF): not a change to review
      std::lock_guard lk(c.smu);
      c.base.erase(key);
      c.entries.erase(key);
      c.dirty = true;
      return;
    }
  }
  std::lock_guard lk(c.smu);
  c.entries[key] = std::move(e);
  c.dirty = true;
}

void HandleFile(Core& c, const Job& j, const string& id, const string* bytes);

// Same text apart from CRLF / LF line endings (git checks files out with CRLF on Windows).
bool SameText(const string& a, const string& b) {
  if (a == b) return true;
  size_t i = 0, k = 0;
  for (;;) {
    if (i < a.size() && a[i] == '\r' && i + 1 < a.size() && a[i + 1] == '\n') i++;
    if (k < b.size() && b[k] == '\r' && k + 1 < b.size() && b[k + 1] == '\n') k++;
    if (i >= a.size() || k >= b.size()) return i >= a.size() && k >= b.size();
    if (a[i++] != b[k++]) return false;
  }
}

// `head` is the blob as stored in the repository. A checkout may write it differently (core.autocrlf, eol
// attributes), and a revert has to restore the checked-out form, not the stored one. Only asked when it can
// matter: the stored text is pure LF and the working file is gone or uses CRLF.
void CheckedOutForm(const Job& j, const wstring& rel, string& head, const string* current) {
  if (head.find('\n') == string::npos || head.find('\r') != string::npos) return;
  if (current && current->find("\r\n") == string::npos) return;
  ProcResult r = Git(j.top, L"cat-file --filters " + QuoteArg(L"HEAD:" + rel));
  if (r.ok() && SameText(r.out, head)) head = std::move(r.out);
}

// The committed version of a file not seen before. A git operation (checkout, pull, stash) changes
// thousands of files at once: their HEAD versions are fetched with one `git cat-file --batch` per
// chunk (PrefetchHead) instead of one process per file.
Core::Head HeadContent(Core& c, const Job& j, const wstring& rel, string& bytes) {
  bytes.clear();
  auto it = c.head.find(Lower(j.path));
  if (it != c.head.end()) {
    bytes = std::move(it->second.bytes);
    Core::Head st = it->second.state;
    c.head.erase(it);
    return st;
  }
  ProcResult r = Git(j.top, L"show " + QuoteArg(L"HEAD:" + rel));
  if (!r.ok()) return Core::Head::Missing;
  if (r.out.rfind("tree HEAD:", 0) == 0) return Core::Head::Tree;
  if (r.out.size() > c.maxBytes || LooksBinary(r.out.data(), std::min<size_t>(r.out.size(), 8000))) return Core::Head::Skip;
  bytes = std::move(r.out);
  return Core::Head::Blob;
}

void PrefetchHead(Core& c, const std::vector<Job>& jobs, size_t from, size_t to) {
  c.head.clear();
  std::unordered_map<wstring, std::vector<size_t>> byTop;
  {
    std::lock_guard lk(c.smu);
    for (size_t i = from; i < to; i++) {
      const Job& j = jobs[i];
      if (j.kind != kChanged || j.own || j.top.empty() || j.path.find(L'\n') != wstring::npos) continue;
      wstring key = Lower(j.path);
      if (!c.known.count(key) && !c.base.count(key)) byTop[j.top].push_back(i);
    }
  }
  for (auto& [top, idx] : byTop) {
    if (idx.size() < 4) continue;  // a handful: not worth two extra processes
    string names;
    for (size_t i : idx) {
      wstring rel = PathRel(jobs[i].path, top);
      std::replace(rel.begin(), rel.end(), L'\\', L'/');
      names += "HEAD:" + Narrow(rel) + "\n";
    }
    // 1) which exist, what they are and how large
    ProcResult chk = Git(top, L"cat-file --batch-check", &names);
    if (!chk.ok()) continue;
    std::vector<std::pair<size_t, string>> want;  // job, object id
    string ids;
    uint64_t budget = 24 << 20;
    size_t pos = 0, n = 0;
    for (; n < idx.size() && pos < chk.out.size(); n++) {
      size_t e = chk.out.find('\n', pos);
      if (e == string::npos) e = chk.out.size();
      string line = chk.out.substr(pos, e - pos);
      pos = e + 1;
      wstring key = Lower(jobs[idx[n]].path);
      size_t s1 = line.find(' '), s2 = line.rfind(' ');
      if (line.size() > 8 && line.compare(line.size() - 8, 8, " missing") == 0) {
        c.head[key] = {Core::Head::Missing, {}};
      } else if (s1 == string::npos || s2 <= s1) {
        break;  // not the format we know: the rest falls back to one process per file
      } else {
        string type = line.substr(s1 + 1, s2 - s1 - 1);
        uint64_t size = strtoull(line.c_str() + s2 + 1, nullptr, 10);
        if (type == "tree") c.head[key] = {Core::Head::Tree, {}};
        else if (type != "blob" || size > c.maxBytes) c.head[key] = {Core::Head::Skip, {}};
        else if (size <= budget) {
          budget -= size;
          want.push_back({idx[n], line.substr(0, s1)});
          ids += line.substr(0, s1) + "\n";
        }
      }
    }
    if (want.empty()) continue;
    // 2) the contents: "<id> blob <size>\n<bytes>\n" each
    ProcResult got = Git(top, L"cat-file --batch", &ids);
    if (!got.ok()) continue;
    pos = 0;
    for (auto& [job, id] : want) {
      size_t e = got.out.find('\n', pos);
      if (e == string::npos) break;
      string line = got.out.substr(pos, e - pos);
      size_t s2 = line.rfind(' ');
      if (line.compare(0, id.size(), id) != 0 || s2 == string::npos) break;
      uint64_t size = strtoull(line.c_str() + s2 + 1, nullptr, 10);
      if (e + 1 + size > got.out.size()) break;
      string bytes = got.out.substr(e + 1, (size_t)size);
      pos = e + 1 + (size_t)size + 1;
      bool binary = LooksBinary(bytes.data(), std::min<size_t>(bytes.size(), 8000));
      c.head[Lower(jobs[job].path)] = {binary ? Core::Head::Skip : Core::Head::Blob, binary ? string() : std::move(bytes)};
    }
  }
}

// `j.path` is a committed directory that is gone: its files were deleted.
void HandleRemovedDir(Core& c, const Job& j, const wstring& rel, const string& id) {
  if (id != kAbsent) return;
  ProcResult r = Git(j.top, L"ls-tree -r -z --name-only HEAD -- " + QuoteArg(rel));
  int n = 0;
  for (size_t s = 0; r.ok() && s < r.out.size() && n < 300; n++) {
    size_t e = r.out.find('\0', s);
    if (e == string::npos) e = r.out.size();
    wstring file = Widen(std::string_view(r.out).substr(s, e - s));
    std::replace(file.begin(), file.end(), L'/', L'\\');
    Job sub = j;
    sub.path = PathJoin(j.top, file);
    if (!IsFile(sub.path)) HandleFile(c, sub, kAbsent, nullptr);
    s = e + 1;
  }
}

// One observed state of a file: `id` names its content (`bytes`, stored as a blob only once the file has to
// be remembered) or is kAbsent.
void HandleFile(Core& c, const Job& j, const string& id, const string* bytes) {
  wstring key = Lower(j.path);
  auto keep = [&] {
    if (bytes) StoreBlob(c, *bytes);
  };
  string before;
  bool inBase, fromHead = false;
  {
    std::lock_guard lk(c.smu);
    auto k = c.known.find(key);
    if (k != c.known.end()) before = k->second;
    inBase = c.base.count(key) > 0;
  }
  if (j.own) {  // saved from our own editor: the new content is what later changes are measured against
    keep();
    {
      std::lock_guard lk(c.smu);
      c.known[key] = id;
      c.names.try_emplace(key, j.path);
    }
    if (inBase) Recompute(c, key);
    return;
  }
  if (before == id) return;  // nothing new
  if (before.empty() && !inBase) {
    // first time this file is seen: what was it before?
    auto uncommitted = [&] { return id == kAbsent || CreatedSince(c, j.path) ? string(kAbsent) : string(kUnknown); };
    if (!j.top.empty()) {
      wstring rel = PathRel(j.path, j.top);
      std::replace(rel.begin(), rel.end(), L'\\', L'/');
      string head;
      switch (HeadContent(c, j, rel, head)) {
        case Core::Head::Tree: return HandleRemovedDir(c, j, rel, id);
        case Core::Head::Skip: return;
        case Core::Head::Blob:
          // identical to the committed version (the usual case after a checkout or pull): nothing to remember
          if (bytes && SameText(head, *bytes)) return;
          CheckedOutForm(j, rel, head, bytes);
          before = StoreBlob(c, head);
          fromHead = true;
          break;
        case Core::Head::Missing: before = uncommitted(); break;
      }
    } else {
      before = uncommitted();
    }
    if (before == id) {
      if (id != kAbsent) {
        keep();
        std::lock_guard lk(c.smu);
        c.known[key] = id;
        c.names.try_emplace(key, j.path);
      }
      return;
    }
  }
  if (IsBlob(before)) {  // local history: the content before this change, when it never recorded it
    string prior;
    if (LoadBlob(c, before, prior)) lhist::Before(j.path, prior);
  }
  keep();
  {
    std::lock_guard lk(c.smu);
    if (!inBase) {
      if (c.base.size() >= kMaxTracked) return;
      c.base[key] = {j.path, before, fromHead};
    }
    c.known[key] = id;
    c.names.try_emplace(key, j.path);
  }
  Recompute(c, key);
}

void HandleChanged(Core& c, const Job& j) {
  string bytes;
  Cur st = ReadCurrent(c, j.path, bytes);
  if (st == Cur::Skip) return;
  if (st == Cur::Text) return HandleFile(c, j, BlobId(bytes), &bytes);
  // gone: the file itself, or a whole directory of files we know
  std::vector<wstring> under;
  bool self;
  {
    std::lock_guard lk(c.smu);
    wstring key = Lower(j.path), prefix = key + L"\\";
    self = c.known.count(key) || c.base.count(key);
    for (auto& [k, v] : c.known) {
      if (k.compare(0, prefix.size(), prefix) != 0) continue;
      auto name = c.names.find(k);  // the path as written: a revert recreates the file under this name
      under.push_back(name != c.names.end() ? name->second : k);
    }
    for (auto& [k, v] : c.base)
      if (k.compare(0, prefix.size(), prefix) == 0 && !c.known.count(k)) under.push_back(v.path);
  }
  for (auto& p : under) {
    Job sub = j;
    sub.path = p;
    HandleFile(c, sub, kAbsent, nullptr);
  }
  if (self || (under.empty() && !j.top.empty() && !j.own)) HandleFile(c, j, kAbsent, nullptr);
}

void SaveIndex(Core& c) {
  string out;
  {
    std::lock_guard lk(c.smu);
    out = "checkpoint\t" + std::to_string(c.checkpoint) + "\n";
    for (auto& [k, t] : c.base) out += "b\t" + Narrow(t.path) + "\t" + t.id + (t.head ? "\th" : "") + "\n";
  }
  WriteAtomic(PathJoin(c.dir, L"index.tsv"), out);
}

void RemoveDirFiles(const wstring& dir) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(PathJoin(dir, L"*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(PathJoin(dir, fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(dir.c_str());
}

// Private folders ("<hash>.<pid>") of second windows that are gone: their lock can be opened.
void RemoveStalePrivateDirs(const Core& c) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((c.dir + L".*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  std::vector<wstring> dirs;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) dirs.push_back(PathJoin(PathParent(c.dir), fd.cFileName));
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  for (auto& d : dirs) {
    HANDLE lock = CreateFileW(PathJoin(d, L"lock").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock == INVALID_HANDLE_VALUE) continue;  // its window is still running
    CloseHandle(lock);
    RemoveDirFiles(d);
  }
}

// Worker thread, before any job runs (so no blob written by a job can be mistaken for a stale one).
void LoadIndex(Core& c) {
  if (c.primary) RemoveStalePrivateDirs(c);
  string in;
  std::unordered_set<string> used;
  std::vector<Job> recheck;
  std::unordered_map<wstring, Tracked> base;
  uint64_t checkpoint = 0;
  if (ReadAll(PathJoin(c.dir, L"index.tsv"), in, 16 << 20)) {
    for (auto line : linediff::SplitLines(in)) {
      string s(line);
      size_t t1 = s.find('\t');
      if (t1 == string::npos) continue;
      string tag = s.substr(0, t1), rest = s.substr(t1 + 1);
      if (tag == "checkpoint") checkpoint = strtoull(rest.c_str(), nullptr, 10);
      else if (tag == "b") {
        bool head = rest.size() > 2 && rest.compare(rest.size() - 2, 2, "\th") == 0;
        if (head) rest.resize(rest.size() - 2);
        size_t t2 = rest.rfind('\t');
        if (t2 == string::npos) continue;
        wstring path = Widen(rest.substr(0, t2));
        string id = rest.substr(t2 + 1);
        if (IsBlob(id) && !IsFile(BlobPath(c, id))) continue;
        base[Lower(path)] = {path, id, head};
        used.insert(id);
        recheck.push_back({kRecheck, path, L"", false});
      }
    }
  }
  {
    std::lock_guard lk(c.smu);
    c.base = std::move(base);
    c.checkpoint = checkpoint ? checkpoint : WallMs();
  }
  {
    std::lock_guard lk(c.qmu);
    c.q.insert(c.q.begin(), recheck.begin(), recheck.end());
  }
  // blobs of earlier sessions that no tracked file refers to anymore
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(PathJoin(c.dir, L"*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    wstring name = fd.cFileName;
    if (name == L"index.tsv" || name == L"lock" || used.count(Narrow(name))) continue;
    DeleteFileW(PathJoin(c.dir, name).c_str());
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}

// Drops changes to files git ignores (build output, dependencies) and, outside repositories, well-known
// generated directories. Only files not seen before need the check.
void FilterIgnored(Core& c, std::vector<Job>& jobs) {
  std::unordered_map<wstring, std::vector<size_t>> byTop;
  std::vector<bool> drop(jobs.size(), false);
  for (size_t i = 0; i < jobs.size(); i++) {
    Job& j = jobs[i];
    if (j.kind != kChanged && j.kind != kSeed) continue;
    wstring key = Lower(j.path);
    {
      std::lock_guard lk(c.smu);
      if (c.known.count(key) || c.base.count(key)) continue;
    }
    if (j.top.empty()) {
      for (auto& part : Split(PathRel(j.path, c.root), L'\\'))
        if (fileindex::IsSkippedDir(part)) drop[i] = true;
    } else if (j.kind == kChanged && !j.own) {
      byTop[j.top].push_back(i);
    }
  }
  for (auto& [top, idx] : byTop) {
    string input;
    for (size_t i : idx) {
      wstring rel = PathRel(jobs[i].path, top);
      std::replace(rel.begin(), rel.end(), L'\\', L'/');
      input += Narrow(rel);
      input.push_back('\0');
    }
    ProcResult r = Git(top, L"check-ignore -z --stdin", &input);
    if (r.out.empty()) continue;
    std::unordered_set<wstring> ignored;
    for (size_t s = 0; s < r.out.size();) {
      size_t e = r.out.find('\0', s);
      if (e == string::npos) e = r.out.size();
      wstring rel = Widen(std::string_view(r.out).substr(s, e - s));
      std::replace(rel.begin(), rel.end(), L'/', L'\\');
      ignored.insert(Lower(PathJoin(top, rel)));
      s = e + 1;
    }
    for (size_t i : idx)
      if (ignored.count(Lower(jobs[i].path))) drop[i] = true;
  }
  std::vector<Job> kept;
  kept.reserve(jobs.size());  // (from here on it cannot fail half way)
  for (size_t i = 0; i < jobs.size(); i++)
    if (!drop[i]) kept.push_back(std::move(jobs[i]));
  jobs = std::move(kept);
}

void Publish(const std::shared_ptr<Core>& c) {
  std::vector<Entry> snap;
  uint64_t cp;
  {
    std::lock_guard lk(c->smu);
    for (auto& [k, e] : c->entries) snap.push_back(e);
    cp = c->checkpoint;
  }
  std::sort(snap.begin(), snap.end(), [](const Entry& a, const Entry& b) { return Lower(a.path) < Lower(b.path); });
  RunOnUI([c, snap = std::move(snap), cp]() mutable {
    if (g != c) return;
    uiEntries = std::move(snap);
    uiCheckpoint = cp;
    if (onChanged) onChanged();
  });
}

// Waits a moment (no memory just now); false when the folder is closed.
bool Rest(Core& c) {
  std::unique_lock lk(c.qmu);
  return !c.cv.wait_for(lk, std::chrono::milliseconds(500), [&] { return c.quit; });
}

void RunJobs(const std::shared_ptr<Core>& c, bool& again);
void Run(std::shared_ptr<Core> c) {
  // (nothing is recorded, and above all nothing saved, before the index is known: it would be overwritten)
  while (!job::Try([&] { LoadIndex(*c); }))
    if (!Rest(*c)) return;
  c->dirty |= !job::Try([&] { Publish(c); });
  for (bool again = true; again;)
    if (!job::Try([&] { RunJobs(c, again); }) && !Rest(*c)) return;
}

void Do(const std::shared_ptr<Core>& c, const Job& j);
void RunJobs(const std::shared_ptr<Core>& c, bool& again) {
  for (;;) {
    std::vector<Job> jobs;
    size_t n = 0;
    // no memory: what is left goes back into the queue (reserved in there: moving it takes none)
    job::OnThrow back([&] {
      std::lock_guard lk(c->qmu);
      if (n < jobs.size() && ++jobs[n].tries >= 5) n++;
      job::Critical may;
      job::Try([&] { c->q.insert(c->q.begin(), jobs.begin() + std::min(n, jobs.size()), jobs.end()); });
    });
    {
      std::unique_lock lk(c->qmu);
      c->cv.wait(lk, [&] { return c->quit || !c->q.empty() || c->dirty; });
      if (c->quit) return (void)(again = false);
      jobs.assign(c->q.begin(), c->q.end());
      c->q.clear();
    }
    FilterIgnored(*c, jobs);
    for (; n < jobs.size(); n++) {
      {
        std::lock_guard lk(c->qmu);
        if (c->quit) return (void)(again = false);
      }
      if (n % 64 == 0) PrefetchHead(*c, jobs, n, std::min(jobs.size(), n + 64));
      Do(c, jobs[n]);
    }
    c->head.clear();
    if (c->dirty) {
      SaveIndex(*c);
      Publish(c);
      c->dirty = false;
    }
  }
}

void Do(const std::shared_ptr<Core>& c, const Job& j) {
      wstring key = Lower(j.path);
      switch (j.kind) {
        case kSeed: {
          {
            std::lock_guard lk(c->smu);
            if (c->known.count(key)) break;
          }
          string bytes;
          if (ReadCurrent(*c, j.path, bytes, j.limit) == Cur::Text) {
            string id = StoreBlob(*c, bytes);
            std::lock_guard lk(c->smu);
            c->known.emplace(key, id);
            c->names.try_emplace(key, j.path);
          }
          break;
        }
        case kChanged: HandleChanged(*c, j); break;
        case kRecheck: {
          string bytes;
          Cur st = ReadCurrent(*c, j.path, bytes);
          if (st == Cur::Skip) break;
          string id = st == Cur::Text ? StoreBlob(*c, bytes) : string(kAbsent);
          {
            std::lock_guard lk(c->smu);
            c->known[key] = id;
            c->names.try_emplace(key, j.path);
          }
          Recompute(*c, key);
          break;
        }
        case kAccept: {
          std::lock_guard lk(c->smu);
          c->base.erase(key);
          c->entries.erase(key);
          c->dirty = true;
          break;
        }
        case kCheckpoint: {
          std::lock_guard lk(c->smu);
          c->base.clear();
          c->entries.clear();
          c->checkpoint = WallMs();
          c->dirty = true;
          break;
        }
      }
}

void PushTo(const std::shared_ptr<Core>& c, Job j) {
  if (!c) return;
  {
    std::lock_guard lk(c->qmu);
    c->q.push_back(std::move(j));
  }
  c->cv.notify_one();
}
void Push(Job j) { PushTo(g, std::move(j)); }
}  // namespace

bool Enabled() { return g != nullptr; }

void Close() {
  if (!g) return;
  {
    std::lock_guard lk(g->qmu);
    g->quit = true;
  }
  g->cv.notify_one();
  g.reset();  // the worker keeps its own reference until it returns
  uiEntries.clear();
  uiCheckpoint = 0;
}

void Open(const wstring& root) {
  Close();
  if (root.empty() || !settings::GetBool(L"review", L"enabled", true)) return;
  auto c = std::make_shared<Core>();
  c->root = root;
  uint32_t h = 2166136261u;
  for (wchar_t ch : Lower(root)) h = (h ^ ch) * 16777619u;
  c->dir = PathJoin(PathParent(settings::Path()), Format(L"history\\%08x", h));
  SHCreateDirectoryExW(nullptr, c->dir.c_str(), nullptr);
  // One tracker per history folder: its start-up removes blobs the index does not list, which would destroy
  // those of another window working on the same folder. The lock is shared with a previous tracker of this
  // process that is still winding down (the folder was closed and reopened).
  static std::unordered_map<wstring, std::weak_ptr<void>> locks;  // UI thread
  auto take = [](const wstring& dir) -> std::shared_ptr<void> {
    HANDLE lf = CreateFileW(PathJoin(dir, L"lock").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lf == INVALID_HANDLE_VALUE) return nullptr;
    return std::shared_ptr<void>(lf, [](void* p) { CloseHandle((HANDLE)p); });
  };
  wstring lockKey = Lower(c->dir);
  c->lock = locks[lockKey].lock();
  if (!c->lock && (c->lock = take(c->dir))) locks[lockKey] = c->lock;
  if (!c->lock) {  // another window owns it
    c->primary = false;
    c->dir += Format(L".%u", GetCurrentProcessId());
    SHCreateDirectoryExW(nullptr, c->dir.c_str(), nullptr);
    RemoveDirFiles(c->dir);  // left by an earlier process with the same id
    SHCreateDirectoryExW(nullptr, c->dir.c_str(), nullptr);
    c->lock = take(c->dir);
  }
  c->openedAt = WallMs();
  c->maxBytes = (uint64_t)std::clamp(settings::GetInt(L"review", L"maxFileKB", 2048), 16, 65536) * 1024;
  g = c;
  StartJob([c] { Run(c); }, [c] {  // (no thread for it: changes are not recorded while this folder is open)
    if (g == c) Close();
  });
}

void Seed(const std::vector<wstring>& paths, uint64_t maxBytes) {
  if (!g) return;
  {
    std::lock_guard lk(g->qmu);
    for (auto& p : paths) g->q.push_back({kSeed, p, L"", false, maxBytes});
  }
  g->cv.notify_one();
}

void FileChanged(const wstring& path, const wstring& top, bool own) {
  if (!g || !PathUnder(path, g->root)) return;
  if (PathUnder(path, g->dir) || IEq(path, settings::Path())) return;
  if (PathUnder(path, PathJoin(PathParent(settings::Path()), L"index"))) return;  // (the symbol index)
  Push({kChanged, path, top, own});
}

const std::vector<Entry>& Entries() { return uiEntries; }
uint64_t CheckpointTime() { return uiCheckpoint; }

void NewCheckpoint() {
  if (!g) return;
  uiEntries.clear();
  uiCheckpoint = WallMs();
  Push({kCheckpoint, L"", L"", false});
  if (onChanged) onChanged();
}

void Accept(const wstring& path) {
  if (!g) return;
  std::erase_if(uiEntries, [&](const Entry& e) { return IEq(e.path, path); });
  Push({kAccept, path, L"", false});
  if (onChanged) onChanged();
}

namespace {
bool RevertIn(const std::shared_ptr<Core>& g, const wstring& path, wstring* err);  // (any thread: c, not the global)
}  // namespace

bool Revert(const wstring& path, wstring* err) { return g && RevertIn(g, path, err); }

bool RevertSoon(const std::vector<wstring>& paths, std::function<void(const std::vector<wstring>& errors)> done) {
  struct R {
    std::vector<wstring> errors;
  };
  auto r = std::make_shared<R>();
  std::shared_ptr<Core> c = g;  // (the folder's tracker as it is now: closed meanwhile, its revert still ends)
  // (what each says until it is through: a file without memory for it is left as it is)
  for (auto& p : paths) r->errors.push_back(PathName(p) + L": 内存不足，未还原。");
  return RunSoon([r, c, paths] {
    for (size_t i = 0; i < paths.size(); i++)
      job::Try([&] {
        wstring err;
        if (!c || RevertIn(c, paths[i], &err)) r->errors[i].clear();
        else r->errors[i] = PathName(paths[i]) + L": " + err;
      });
  }, [r, done = std::move(done)] {
    std::erase_if(r->errors, [](const wstring& e) { return e.empty(); });
    done(r->errors);
  }, kNoMemDone);
}

namespace {
bool RevertIn(const std::shared_ptr<Core>& g, const wstring& path, wstring* err) {
  string id;
  {
    std::lock_guard lk(g->smu);
    auto b = g->base.find(Lower(path));
    if (b == g->base.end()) return true;
    id = b->second.id;
  }
  if (id == kUnknown) {
    if (err) *err = L"不知道这个文件更改前的内容，无法还原。";
    return false;
  }
  // local history keeps what is overwritten (or deleted) now; Keep returns once it is written
  bool kept = IsFile(path) && lhist::Keep(path, "prerevert");
  if (id == kAbsent) {
    // a file created since the checkpoint: to the Recycle Bin (never deleted for good: where the volume has none,
    // network shares, subst drives, it stays)
    if (IsFile(path) && !MoveToRecycleBin(path)) {
      if (err) *err = L"无法把 " + path + L" 移到回收站 (该位置可能不支持回收站)，文件已保留。";
      return false;
    }
  } else {
    string bytes;
    if (!LoadBlob(*g, id, bytes)) {
      if (err) *err = L"找不到更改前的内容。";
      return false;
    }
    // what is overwritten and local history could not keep (binary, too large, history off) goes to the Recycle
    // Bin first; where it cannot (network shares, subst drives) the file is left as it is: the confirmation said
    // the current content can be found again
    if (!kept && IsFile(path) && !MoveToRecycleBin(path)) {
      if (err) *err = L"本地历史无法保存 " + path + L" 的当前内容，也无法把它移到回收站 (该位置可能不支持回收站)，文件未改动。";
      return false;
    }
    job::Critical may;  // (the file may be in the Recycle Bin now: it is to come back)
    SHCreateDirectoryExW(nullptr, PathParent(path).c_str(), nullptr);
    if (!WriteAtomic(path, bytes, err)) return false;
  }
  // the watcher reports it too; this keeps the list snappy
  job::Try([&] { PushTo(g, {kChanged, path, L"", false}); });
  return true;
}
}  // namespace

namespace {
bool SidesIn(const std::shared_ptr<Core>& g, const wstring& path, string& base, string& cur);  // (any thread)
bool DiffTextIn(const std::shared_ptr<Core>& g, const wstring& path, string& out);
}  // namespace

bool Sides(const wstring& path, string& base, string& cur) {
  base.clear();
  cur.clear();
  return g && SidesIn(g, path, base, cur);
}

bool DiffText(const wstring& path, string& out) {
  out.clear();
  return g && DiffTextIn(g, path, out);
}

std::function<bool(string& base, string& cur)> SidesReader(const wstring& path) {
  if (!g) return nullptr;
  return [c = g, path](string& base, string& cur) {
    base.clear();
    cur.clear();
    return SidesIn(c, path, base, cur);
  };
}

std::function<bool(string& out)> DiffTextReader(const wstring& path) {
  if (!g) return nullptr;
  return [c = g, path](string& out) {
    out.clear();
    return DiffTextIn(c, path, out);
  };
}

namespace {
bool SidesIn(const std::shared_ptr<Core>& g, const wstring& path, string& base, string& cur) {
  string id;
  {
    std::lock_guard lk(g->smu);
    auto b = g->base.find(Lower(path));
    if (b == g->base.end()) return false;
    id = b->second.id;
  }
  string a, b;
  if (id == kUnknown || !LoadBlob(*g, id, a)) return false;
  if (IsFile(path) && !ReadAll(path, b, 64 << 20)) return false;
  base = Decode(a);
  cur = Decode(b);
  return true;
}

bool DiffTextIn(const std::shared_ptr<Core>& g, const wstring& path, string& out) {
  string id;
  uint64_t cp;
  {
    std::lock_guard lk(g->smu);
    auto b = g->base.find(Lower(path));
    if (b == g->base.end()) return false;
    id = b->second.id;
    cp = g->checkpoint;
  }
  string a, b;
  if (id == kUnknown || !LoadBlob(*g, id, a)) return false;
  bool curExists = IsFile(path);
  if (curExists && !ReadAll(path, b, 64 << 20)) return false;
  string ta = Decode(a), tb = Decode(b);
  auto A = Lines(ta), B = Lines(tb);
  wstring relw = PathRel(path, g->root);
  std::replace(relw.begin(), relw.end(), L'\\', L'/');
  string rel = Narrow(relw);
  out = "--- " + (id == kAbsent ? string("/dev/null") : "a/" + rel) + "\t检查点 " + Narrow(TimeText(cp)) + "\n";
  out += "+++ " + (curExists ? "b/" + rel : string("/dev/null")) + "\t当前\n";
  auto hunks = linediff::Hunks(A, B, 20000);
  const int ctx = 3;
  int nA = (int)A.size();
  for (size_t i = 0; i < hunks.size();) {
    size_t j = i;
    while (j + 1 < hunks.size() && hunks[j + 1].a0 - hunks[j].a1 <= 2 * ctx) j++;
    int a0 = std::max(0, hunks[i].a0 - ctx), a1 = std::min(nA, hunks[j].a1 + ctx);
    int b0 = hunks[i].b0 - (hunks[i].a0 - a0), b1 = hunks[j].b1 + (a1 - hunks[j].a1);
    char head[96];
    sprintf_s(head, "@@ -%d,%d +%d,%d @@\n", a1 > a0 ? a0 + 1 : a0, a1 - a0, b1 > b0 ? b0 + 1 : b0, b1 - b0);
    out += head;
    int a = a0;
    for (size_t k = i; k <= j; k++) {
      auto& h = hunks[k];
      for (; a < h.a0; a++) out.append(" ").append(A[a]).append("\n");
      for (int x = h.a0; x < h.a1; x++) out.append("-").append(A[x]).append("\n");
      for (int x = h.b0; x < h.b1; x++) out.append("+").append(B[x]).append("\n");
      a = h.a1;
    }
    for (; a < a1; a++) out.append(" ").append(A[a]).append("\n");
    i = j + 1;
  }
  return true;
}
}  // namespace

wstring TimeText(uint64_t ms) {
  if (!ms) return L"";
  uint64_t t = ms * 10000;
  FILETIME ft{(DWORD)t, (DWORD)(t >> 32)}, lft;
  SYSTEMTIME st, now;
  FileTimeToLocalFileTime(&ft, &lft);
  FileTimeToSystemTime(&lft, &st);
  GetLocalTime(&now);
  if (st.wYear == now.wYear && st.wMonth == now.wMonth && st.wDay == now.wDay)
    return Format(L"%02d:%02d", st.wHour, st.wMinute);
  return Format(L"%02d-%02d %02d:%02d", st.wMonth, st.wDay, st.wHour, st.wMinute);
}
}  // namespace review
