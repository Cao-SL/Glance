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
// What a file held, as a string. Content is named by a hash of it and its size; the letter before the hash says what it
// is, and is not part of the comparison (Same). Text ids have none: index.tsv is shared with older versions.
//   <hash><size>        text up to the size limit; always kept as a blob of that name
//   x<hash><size>       binary             } kept as a blob while there is room, or found in git (Core::gitRefs),
//   l<hash><size>       text above the limit } or not at all: then only known to be different
//   s<size>.<mtime>     a large file that was not read (yet)
const char* const kAbsent = "-";   // the file did not exist
const char* const kUnknown = "?";  // content not known
constexpr size_t kMaxMore = 20000;               // unlisted files counted
constexpr uint64_t kMaxCopy = 32 << 20;          // a binary or large file above it is never copied
constexpr uint64_t kMaxHash = 2ull << 30;        // nor hashed above this: size and time stamp only
constexpr uint64_t kMaxGitBlob = 512ull << 20;   // git unpacks a blob in memory before it writes it out
constexpr uint64_t kSeedCopies = 64 << 20;       // copies / reading for files that may never change (Seed)
constexpr uint64_t kSeedHash = 512ull << 20;
const std::atomic<bool> kNever{false};

enum JobKind { kSeed, kChanged, kRecheck, kAccept, kCheckpoint, kAdd, kDrop, kView };
struct Job {
  JobKind kind;
  wstring path, top;  // path (kAdd): the checkpoint's name
  bool own = false;
  uint64_t limit = 0;  // kSeed: files larger than this are only hashed (0 = the general limit)
  int tries = 0;       // (without memory: tried again a few times)
  uint64_t id = 0;     // kCheckpoint, kAdd, kDrop, kView
  uint64_t due = 0;    // in Core::slow: not before (NowMs)
};
struct Tracked {
  wstring path;  // original case
  string id;     // see above
  bool head = false;  // id is what was committed when the change was first seen
};
using Bases = std::unordered_map<wstring, Tracked>;  // lower-case path -> content at the baseline / checkpoint
struct Layer {  // a checkpoint: the files that changed between it and the next one
  uint64_t id = 0, time = 0;
  wstring name;
  bool accepted = false;
  Bases base;
  std::unordered_set<uint64_t> more;  // changed too, but over the limit (hashes of the paths)
};
struct Known {
  string id;
  wstring name;               // the path as written
  uint64_t size = 0, mtime = 0;  // when it is no text: unchanged stamps save reading it
  uint64_t time = 0;          // wall clock of the change that brought it
  uint64_t next = 0;          // a large file is not read again before (NowMs)
};
struct GitRef {  // where git has a content that is not kept here
  string oid;
  wstring top, rel;  // rel: the path whose filters (LFS, line ends) make the content of the blob; "": the blob itself
  wstring Cmd() const {
    return GitCmd(rel.empty() ? L"cat-file blob " + Widen(oid) : L"cat-file --filters " + QuoteArg(L"--path=" + rel) + L" " + Widen(oid));
  }
};

struct DirLock {
  HANDLE file;
  std::mutex run;  // held by the worker: the folder was closed and opened again, and the one before is still at it
  explicit DirLock(HANDLE h) : file(h) {}
  ~DirLock() { CloseHandle(file); }
};

struct Core {
  wstring root, dir;  // workspace, blob directory
  // Held while this tracker lives. Only one window owns a workspace's history folder; a second window on
  // the same folder gets a private one (primary == false) that is not kept across restarts.
  std::shared_ptr<DirLock> lock;
  bool primary = true;
  uint64_t openedAt = 0;
  uint64_t maxBytes = 2 << 20;
  size_t maxFiles = 5000;
  uint64_t maxCopies = 256ull << 20, maxLayerBytes = 512ull << 20;
  std::mutex qmu;
  std::condition_variable cv;
  std::deque<Job> q;
  bool quit = false;
  std::atomic<bool> stop{false};  // the same, for what runs long
  bool working = true;            // (qmu) jobs taken from q are not through
  std::atomic<int> slowJobs{0}, publishing{0}, seedsLeft{0};
  bool seeded = false;  // UI thread
  // state shared with the UI thread (Revert, DiffText)
  std::mutex smu;
  std::unordered_map<wstring, Known> known;  // lower-case path -> last content seen
  Bases base;                                // the baseline
  std::unordered_set<uint64_t> more;         // changed too, but over the limit
  std::vector<Layer> layers;                 // the checkpoints, oldest first
  std::unordered_map<wstring, Entry> entries, view;  // against the baseline / against layer `sel`
  std::unordered_map<string, GitRef> gitRefs;
  uint64_t checkpoint = 0, sel = 0;
  bool dirty = false;  // worker only, as what follows
  wstring notice;
  std::unordered_set<string> stored;  // the blobs there are
  uint64_t copyBytes = 0;             // those that are copies of binary and large files
  uint64_t written = 0;               // since the last Gc
  bool freed = false;                 // blobs may have become garbage
  bool unsaved = false;               // the index could not be written (and the user was told)
  uint64_t seedCopies = kSeedCopies, seedHash = kSeedHash;
  std::vector<Job> slow, seeds;  // large files to read: one at a time, between the others; seeds when idle
  // worker only: committed (HEAD) versions fetched in one go for a burst of changes, see PrefetchHead
  enum class Head { NoAnswer, Blob, Missing, Tree, Skip };  // NoAnswer: git failed; Skip: binary or large
  struct HeadEntry {
    Head state = Head::NoAnswer;
    string bytes, oid;
    uint64_t size = 0;
    bool checked = false, same = false;  // the file on disk is what is committed (as git sees it)
    bool checkedOut = false;             // (Skip) bytes has it after all, as a checkout writes it
  };
  std::unordered_map<wstring, HeadEntry> head;
};
std::shared_ptr<Core> g;  // UI thread, as what follows
std::vector<Entry> uiEntries, uiView;
std::vector<Checkpoint> uiCheckpoints;
uint64_t uiBaseline = 0, uiSel = 0;
int uiMore = 0, uiViewMore = 0;
bool uiLoading = false;
wstring uiNotice;

uint64_t WallMs() {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  return (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000;
}

// ---------------------------------------------------------------- content ids
struct Hasher {
  uint64_t h = 1469598103934665603ull, n = 0;
  void Add(const char* p, size_t len) {
    uint64_t x = h;
    for (size_t i = 0; i < len; i++) x = (x ^ (unsigned char)p[i]) * 1099511628211ull;
    h = x, n += len;
  }
  string Id() const {
    char buf[40];
    sprintf_s(buf, "%016llx%08llx", (unsigned long long)h, (unsigned long long)n);
    return buf;
  }
};
string BlobId(const string& bytes) {
  Hasher h;
  h.Add(bytes.data(), bytes.size());
  return h.Id();
}
uint64_t KeyHash(const wstring& key) {
  Hasher h;
  h.Add((const char*)key.data(), key.size() * sizeof(wchar_t));
  return h.h;
}
string StampId(uint64_t size, uint64_t mtime) {
  char buf[48];
  sprintf_s(buf, "s%llx.%llx", (unsigned long long)size, (unsigned long long)mtime);
  return buf;
}
bool IsBlob(const string& id) { return id.size() > 1; }
bool IsStamp(const string& id) { return id.size() > 1 && id[0] == 's'; }
bool IsBinary(const string& id) { return id.size() > 1 && id[0] == 'x'; }
bool IsCopy(const string& id) { return id.size() > 1 && (id[0] == 'x' || id[0] == 'l'); }
bool NoText(const string& id) { return IsCopy(id) || IsStamp(id); }
string Plain(const string& id) { return IsCopy(id) ? id.substr(1) : id; }
// The same content. (The letter may differ: [review] maxFileKB was changed between two sessions.)
bool Same(const string& a, const string& b) {
  size_t x = IsCopy(a), y = IsCopy(b);
  return std::string_view(a).substr(x) == std::string_view(b).substr(y);
}
int64_t SizeOf(const string& id) {  // -1 unknown
  if (id == kAbsent) return 0;
  if (!IsBlob(id)) return -1;
  if (IsStamp(id)) return (int64_t)strtoull(id.c_str() + 1, nullptr, 16);
  string p = Plain(id);
  return p.size() > 16 ? (int64_t)strtoull(p.c_str() + 16, nullptr, 16) : -1;
}

// ---------------------------------------------------------------- blobs
wstring BlobPath(const Core& c, const string& id) { return PathJoin(c.dir, Widen(id)); }
// The file that has this content ("" none): its letter may be another one than now.
wstring BlobFile(const Core& c, const string& id) {
  if (!IsBlob(id) || IsStamp(id)) return {};
  string p = Plain(id);
  for (const string& name : {id, p, "x" + p, "l" + p})
    if (wstring f = BlobPath(c, name); IsFile(f)) return f;
  return {};
}
bool Stored(const Core& c, const string& id) {  // worker
  string p = Plain(id);
  return c.stored.count(p) || c.stored.count("x" + p) || c.stored.count("l" + p);
}

string StoreBlob(Core& c, const string& bytes) {
  string id = BlobId(bytes);
  if (!Stored(c, id) && WriteAtomic(BlobPath(c, id), bytes)) c.stored.insert(id), c.written += bytes.size();
  return id;
}
bool LoadBlob(const Core& c, const string& id, string& out) {
  out.clear();
  if (id == kAbsent) return true;
  wstring f = BlobFile(c, id);
  return !f.empty() && ReadAll(f, out);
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

// Worker: deletes the blobs nothing refers to, and counts those that stay.
void Gc(Core& c) {
  std::unordered_set<string> used;
  {
    std::lock_guard lk(c.smu);
    auto add = [&](const string& id) {
      if (IsBlob(id) && !IsStamp(id)) used.insert(Plain(id));
    };
    for (auto& [k, t] : c.base) add(t.id);
    for (auto& l : c.layers)
      for (auto& [k, t] : l.base) add(t.id);
    std::erase_if(c.gitRefs, [&](auto& r) { return !used.count(Plain(r.first)); });
    for (auto& [k, v] : c.known) add(v.id);
  }
  std::unordered_set<string> stored;
  uint64_t copies = 0;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(PathJoin(c.dir, L"*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    wstring name = fd.cFileName;
    if (name == L"index.tsv" || name == L"lock") continue;
    string id = Narrow(name);
    if (used.count(Plain(id))) {
      if (IsCopy(id)) copies += ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
      stored.insert(std::move(id));
    } else {
      DeleteFileW(PathJoin(c.dir, name).c_str());
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  c.stored = std::move(stored);
  c.copyBytes = copies;
  c.written = 0;
  c.freed = false;
}

// Room for a copy of a binary or large file? (What is kept is not thrown away for a new one: an entry that could be
// reverted stays so.)
bool RoomFor(Core& c, uint64_t size) {
  if (size > kMaxCopy || size > c.maxCopies) return false;
  if (c.copyBytes + size > c.maxCopies) Gc(c);
  return c.copyBytes + size <= c.maxCopies;
}
void StoreCopy(Core& c, const string& id, const string& bytes) {
  if (Stored(c, id) || !RoomFor(c, bytes.size()) || !WriteAtomic(BlobPath(c, id), bytes)) return;
  c.stored.insert(id);
  c.copyBytes += bytes.size(), c.written += bytes.size();
}

// ---------------------------------------------------------------- reading files
struct Stat {
  uint64_t size = 0, mtime = 0;
};
enum class Cur { Text, Binary, Large, Absent, Folder, Skip };
// Reads a file to track. Large: `limit` or more, only looked at.
Cur ReadCurrent(const Core& c, const wstring& path, string& bytes, Stat& st, uint64_t limit = 0) {
  if (!limit) limit = c.maxBytes;
  bytes.clear();
  WIN32_FILE_ATTRIBUTE_DATA fa;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) {
    DWORD e = GetLastError();
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? Cur::Absent : Cur::Skip;
  }
  if (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return Cur::Folder;
  st.size = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
  st.mtime = ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
  if (st.size > limit) return Cur::Large;
  if (!ReadAll(path, bytes, limit)) return Cur::Skip;
  return LooksBinary(bytes.data(), std::min<size_t>(bytes.size(), 8000)) ? Cur::Binary : Cur::Text;
}

enum class Got { Ok, Moving, Failed };  // Moving: written to meanwhile (the hash is of no state it had)
// Hashes a file of any size a piece at a time, and copies it to `copy` ("" not) on the way.
Got HashFile(Core& c, const wstring& path, string& id, Stat& st, const wstring& copy) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (h == INVALID_HANDLE_VALUE) return Got::Failed;
  HANDLE out = INVALID_HANDLE_VALUE;
  ScopeExit close{[&] {
    CloseHandle(h);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
  }};
  auto look = [&](Stat& s) {
    BY_HANDLE_FILE_INFORMATION bi;
    if (!GetFileInformationByHandle(h, &bi)) return false;
    s.size = ((uint64_t)bi.nFileSizeHigh << 32) | bi.nFileSizeLow;
    s.mtime = ((uint64_t)bi.ftLastWriteTime.dwHighDateTime << 32) | bi.ftLastWriteTime.dwLowDateTime;
    return true;
  };
  if (!look(st)) return Got::Failed;
  std::vector<char> buf(1 << 20);
  if (!copy.empty()) {
    out = CreateFileW(copy.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return Got::Failed;
  }
  Hasher hash;
  bool binary = false;
  for (;;) {
    if (c.stop) return Got::Failed;
    DWORD n = 0, w = 0;
    if (!ReadFile(h, buf.data(), (DWORD)buf.size(), &n, nullptr)) return Got::Failed;
    if (!n) break;
    if (!hash.n) binary = LooksBinary(buf.data(), std::min<size_t>(n, 8000));
    hash.Add(buf.data(), n);
    if (hash.n > st.size + (64 << 20)) break;  // (growing as fast as it is read)
    if (out != INVALID_HANDLE_VALUE && (!WriteFile(out, buf.data(), n, &w, nullptr) || w != n)) return Got::Failed;
  }
  Stat now;
  if (!look(now)) return Got::Failed;
  bool still = now.size == st.size && now.mtime == st.mtime && hash.n == st.size;
  st = now;
  id = (binary ? "x" : "l") + hash.Id();
  return still ? Got::Ok : Got::Moving;
}

// The same, the copy going to the store when there is room for it.
Got HashAndKeep(Core& c, const wstring& path, string& id, Stat& st, bool keep) {
  wstring tmp = keep ? PathJoin(c.dir, L"copy.tmp") : wstring();
  ScopeExit drop{[&] {
    if (!tmp.empty()) DeleteFileW(tmp.c_str());
  }};
  Got r = HashFile(c, path, id, st, tmp);
  if (r == Got::Failed && keep && !c.stop) r = HashFile(c, path, id, st, L"");  // (the disk is full: only known then)
  else if (r == Got::Ok && keep && !Stored(c, id) &&
           MoveFileExW(tmp.c_str(), BlobPath(c, id).c_str(), MOVEFILE_REPLACE_EXISTING)) {
    c.stored.insert(id);
    c.copyBytes += st.size, c.written += st.size;
  }
  return r;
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

// ---------------------------------------------------------------- entries
int LayerAt(const Core& c, uint64_t id) {  // (smu)
  for (size_t i = 0; i < c.layers.size(); i++)
    if (c.layers[i].id == id) return (int)i;
  return -1;
}
// What a file was at the baseline (0) or a checkpoint; null: not changed since, as far as is known. (smu)
const Tracked* BaseAt(const Core& c, uint64_t id, const wstring& key) {
  if (!id) {
    auto b = c.base.find(key);
    return b == c.base.end() ? nullptr : &b->second;
  }
  int at = LayerAt(c, id);
  for (size_t i = at; at >= 0 && i < c.layers.size(); i++) {
    if (auto b = c.layers[i].base.find(key); b != c.layers[i].base.end()) return &b->second;
    if (!c.layers[i].more.empty() && c.layers[i].more.count(KeyHash(key))) return nullptr;  // (it is one of the unlisted)
  }
  return nullptr;
}
bool Tracks(const Core& c, const wstring& key) {  // the file is in the baseline or a checkpoint (smu)
  if (c.base.count(key)) return true;
  for (auto& l : c.layers)
    if (l.base.count(key)) return true;
  return false;
}

// The list entry for a file that was `t` and is `cur`; false: nothing to list.
bool MakeEntry(Core& c, const Tracked& t, const string& cur, uint64_t time, Entry& e) {
  if (Same(t.id, cur)) return false;
  bool git;
  {
    std::lock_guard lk(c.smu);
    git = c.gitRefs.count(t.id) > 0;
  }
  e.path = t.path;
  e.time = time;
  e.hasBase = t.id == kAbsent || (IsBlob(t.id) && !IsStamp(t.id) && (git || Stored(c, t.id)));
  e.committed = t.head;
  e.letter = t.id == kAbsent ? L'A' : cur == kAbsent ? L'D' : L'M';
  auto none = [&](const string& id) { return IsCopy(id) || (IsStamp(id) && SizeOf(id) > (int64_t)c.maxBytes); };
  if (none(t.id) || none(cur)) {
    e.noText = true;
    e.binary = IsBinary(t.id) || IsBinary(cur);
    e.oldSize = SizeOf(t.id), e.newSize = SizeOf(cur);
    e.unsure = (IsStamp(t.id) || IsStamp(cur)) && e.oldSize == e.newSize;
    return true;
  }
  if (!e.hasBase) return true;
  string a, b;
  LoadBlob(c, t.id, a);
  LoadBlob(c, cur, b);
  string ta = Decode(a), tb = Decode(b);
  auto la = Lines(ta), lb = Lines(tb);
  for (auto& h : linediff::Hunks(la, lb)) e.removed += h.a1 - h.a0, e.added += h.b1 - h.b0;
  // only line endings or the encoding differ (git checks files out with CRLF): not a change to review
  return e.letter != L'M' || e.added || e.removed;
}

// Recomputes the entries of one file: against the baseline, and against the checkpoint that is looked at.
void Recompute(Core& c, const wstring& key) {
  std::optional<Tracked> base, view;
  string cur;
  uint64_t time;
  {
    std::lock_guard lk(c.smu);
    auto k = c.known.find(key);
    if (k == c.known.end()) return;  // (a large file that is still to be read)
    cur = k->second.id, time = k->second.time;
    if (!Tracks(c, key)) return;
    c.dirty = true;
    // back to what it was: forgotten (a checkpoint before the last one needs it: the content between them differed)
    if (!c.layers.empty())
      if (auto b = c.layers.back().base.find(key); b != c.layers.back().base.end() && Same(b->second.id, cur))
        c.layers.back().base.erase(b);
    if (auto b = c.base.find(key); b != c.base.end()) {
      if (Same(b->second.id, cur)) c.base.erase(b), c.entries.erase(key);
      else base = b->second;
    }
    if (c.sel)
      if (auto* t = BaseAt(c, c.sel, key)) view = *t;
  }
  Entry e, v;
  bool listed = base && MakeEntry(c, *base, cur, time, e);
  bool seen = view && (base && base->id == view->id ? (v = e, listed) : MakeEntry(c, *view, cur, time, v));
  std::lock_guard lk(c.smu);
  if (listed) c.entries[key] = std::move(e);
  else if (base) c.base.erase(key), c.entries.erase(key);
  if (seen) c.view[key] = std::move(v);
  else c.view.erase(key);
}

// ---------------------------------------------------------------- git
void HandleFile(Core& c, const Job& j, const string& id, const string* bytes, const Stat& st);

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

wstring GitRel(const wstring& path, const wstring& top) {
  wstring rel = PathRel(path, top);
  std::replace(rel.begin(), rel.end(), L'\\', L'/');
  return rel;
}
// What Git LFS commits in place of a file: the file itself is what its filter makes of it.
bool IsLfsPointer(const string& s) { return s.compare(0, 40, "version https://git-lfs.github.com/spec/") == 0; }

// The committed versions of files (jobs[i]) of one repository: what they are, and the content of texts up to the
// limit (`budget` bytes in all; what does not fit is left out). Sizes are asked first: none is read that is too large.
void FetchHead(Core& c, const wstring& top, const std::vector<Job>& jobs, const std::vector<size_t>& idx, uint64_t budget) {
  string names;
  for (size_t i : idx) names += "HEAD:" + Narrow(GitRel(jobs[i].path, top)) + "\n";
  // 1) which exist, what they are and how large
  ProcResult chk = Git(top, L"cat-file --batch-check", &names);
  if (!chk.ok()) return;
  std::vector<std::pair<size_t, string>> want;  // job, object id
  string ids;
  size_t pos = 0, n = 0;
  for (; n < idx.size() && pos < chk.out.size(); n++) {
    size_t e = chk.out.find('\n', pos);
    if (e == string::npos) e = chk.out.size();
    string line = chk.out.substr(pos, e - pos);
    pos = e + 1;
    wstring key = Lower(jobs[idx[n]].path);
    size_t s1 = line.find(' '), s2 = line.rfind(' ');
    if (line.size() > 8 && line.compare(line.size() - 8, 8, " missing") == 0) {
      c.head[key].state = Core::Head::Missing;
    } else if (s1 == string::npos || s2 <= s1) {
      break;  // not the format we know: the rest falls back to one at a time
    } else {
      string type = line.substr(s1 + 1, s2 - s1 - 1);
      Core::HeadEntry h;
      h.oid = line.substr(0, s1);
      h.size = strtoull(line.c_str() + s2 + 1, nullptr, 10);
      if (type == "tree") h.state = Core::Head::Tree;
      else if (type != "blob") h.state = Core::Head::Missing;  // (a submodule: no file)
      else if (h.size > c.maxBytes) h.state = Core::Head::Skip;
      else if (h.size <= budget) {
        budget -= h.size;
        want.push_back({idx[n], h.oid});
        ids += h.oid + "\n";
        continue;
      } else {
        continue;
      }
      c.head[key] = std::move(h);
    }
  }
  if (want.empty()) return;
  // 2) the contents: "<id> blob <size>\n<bytes>\n" each
  ProcResult got = Git(top, L"cat-file --batch", &ids);
  if (!got.ok()) return;
  pos = 0;
  for (auto& [job, id] : want) {
    size_t e = got.out.find('\n', pos);
    if (e == string::npos) break;
    string line = got.out.substr(pos, e - pos);
    size_t s2 = line.rfind(' ');
    if (line.compare(0, id.size(), id) != 0 || s2 == string::npos) break;
    uint64_t size = strtoull(line.c_str() + s2 + 1, nullptr, 10);
    if (e + 1 + size > got.out.size()) break;
    Core::HeadEntry h;
    h.oid = id, h.size = size;
    h.bytes = got.out.substr(e + 1, (size_t)size);
    pos = e + 1 + (size_t)size + 1;
    h.state = Core::Head::Blob;
    if (LooksBinary(h.bytes.data(), std::min<size_t>(h.bytes.size(), 8000))) h.state = Core::Head::Skip, h.bytes = string();
    c.head[Lower(jobs[job].path)] = std::move(h);
  }
}

// The committed version of a file not seen before. A git operation (checkout, pull, stash) changes
// thousands of files at once: their HEAD versions are fetched together, one chunk of files at a time (PrefetchHead).
Core::HeadEntry& HeadOf(Core& c, const Job& j) {
  wstring key = Lower(j.path);
  if (!c.head.count(key)) FetchHead(c, j.top, {j}, {0}, UINT64_MAX);
  return c.head[key];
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
      if (!c.known.count(key) && !Tracks(c, key)) byTop[j.top].push_back(i);
    }
  }
  for (auto& [top, idx] : byTop) {
    if (idx.size() < 2) continue;
    FetchHead(c, top, jobs, idx, 24 << 20);
    // binary and large files: which of them are just what is committed (a checkout wrote them)
    string names;
    std::vector<wstring> keys;
    for (size_t i : idx) {
      auto h = c.head.find(Lower(jobs[i].path));
      if (h == c.head.end() || (h->second.state != Core::Head::Skip && h->second.state != Core::Head::Blob)) continue;
      if (!IsFile(jobs[i].path)) continue;
      if (h->second.state == Core::Head::Blob && !IsLfsPointer(h->second.bytes) && FileSize(jobs[i].path) <= c.maxBytes) continue;
      names += Narrow(GitRel(jobs[i].path, top)) + "\n";
      keys.push_back(h->first);
    }
    if (keys.size() > 1)
      if (ProcResult r = Git(top, L"hash-object --stdin-paths", &names); r.ok()) {  // (else one is gone meanwhile: each on its own)
        auto lines = Lines(r.out);
        for (size_t i = 0; lines.size() == keys.size() && i < keys.size(); i++) {
          auto& h = c.head[keys[i]];
          h.checked = true;
          h.same = lines[i].substr(0, lines[i].find('\r')) == h.oid;
        }
      }
    // the small ones that did change, as a checkout writes them. "<id> blob <size>\n<bytes>\n": the size is the blob's,
    // so one that a filter makes longer or shorter ends the reading (those are asked for one at a time)
    string want;
    std::vector<wstring> of;
    uint64_t budget = 24 << 20;
    for (size_t i : idx) {
      auto it = c.head.find(Lower(jobs[i].path));
      if (it == c.head.end() || it->second.state != Core::Head::Skip || it->second.same || it->second.size > c.maxBytes) continue;
      if (it->second.size > budget) break;
      budget -= it->second.size;
      want += it->second.oid + " " + Narrow(GitRel(jobs[i].path, top)) + "\n";
      of.push_back(it->first);
    }
    if (of.size() < 2) continue;
    ProcResult r = Git(top, L"cat-file --batch --filters", &want);
    size_t pos = 0;
    for (size_t i = 0; r.ok() && i < of.size(); i++) {
      auto& h = c.head[of[i]];
      string start = h.oid + " blob " + std::to_string(h.size) + "\n";
      if (r.out.compare(pos, start.size(), start) != 0) break;
      size_t at = pos + start.size(), end = at + (size_t)h.size;
      if (end >= r.out.size() || r.out[end] != '\n') break;
      string next = i + 1 < of.size() ? c.head[of[i + 1]].oid : string();
      if (next.empty() ? end + 1 != r.out.size() : r.out.compare(end + 1, next.size(), next) != 0) break;
      h.bytes = r.out.substr(at, (size_t)h.size);
      h.checkedOut = true;
      pos = end + 1;
    }
  }
}

// Is the file on disk what is committed? Asked of git, which reads it a piece at a time and knows the filters (LFS, line
// ends): the bytes on disk may differ from those in the repository without a change.
bool CommittedSame(Core& c, const Job& j, Core::HeadEntry& h) {
  if (!h.checked) {
    ProcResult r = RunCancellable(GitCmd(L"hash-object -- " + QuoteArg(GitRel(j.path, j.top))), j.top, c.stop, nullptr, 600000);
    h.checked = true;
    h.same = r.ok() && !h.oid.empty() && r.out.compare(0, h.oid.size(), h.oid) == 0;
  }
  return h.same;
}

// Text whose lines end with \n alone, by its beginning.
bool LfOnDisk(const wstring& path) {
  string s;
  return ReadAll(path, s, 1 << 16) && !LooksBinary(s.data(), std::min<size_t>(s.size(), 8000)) && s.find('\n') != string::npos &&
         s.find("\r\n") == string::npos;
}

// How large the file was when git last found it unchanged (0: not known). Tells which line ends it had.
uint64_t IndexSize(const Job& j) {
  ProcResult r = Git(j.top, L"--literal-pathspecs ls-files --debug -- " + QuoteArg(GitRel(j.path, j.top)));
  size_t at = r.ok() ? r.out.find("\n  size: ") : string::npos;
  return at == string::npos ? 0 : strtoull(r.out.c_str() + at + 9, nullptr, 10);
}

// What a file had that is committed and binary or large: its id, and where git has it. Read through once, not kept.
// That is what a checkout writes; but a file can have LF where a checkout would write CRLF. Git's index tells by the
// size; without it a file that has LF now is taken to have had LF before (as CheckedOutForm does).
string CommittedContent(Core& c, const Job& j, const Core::HeadEntry& h, bool exists) {
  if (h.size > kMaxGitBlob) return kUnknown;
  GitRef ref{h.oid, j.top, GitRel(j.path, j.top)};
  bool text = true;  // (by its first piece: nothing to strip in others)
  Hasher hash, stripped;  // (stripped: with LF for each CRLF)
  bool cr = false;
  string start;  // all of it while it may turn out to be text
  auto take = [&](const char* p, size_t n) {
    if (!hash.n) text = !LooksBinary(p, std::min<size_t>(n, 8000));
    hash.Add(p, n);
    if (hash.n <= c.maxBytes || start.size() < 8000) start.append(p, n);
    for (size_t i = 0; text && i < n; i++) {
      if (cr && p[i] != '\n') stripped.Add("\r", 1);
      if (!(cr = p[i] == '\r')) stripped.Add(p + i, 1);
    }
  };
  if (h.checkedOut) take(h.bytes.data(), h.bytes.size());
  else if (!RunCancellable(ref.Cmd(), j.top, c.stop, [&](const char* p, size_t n, bool err) {
              if (!err) take(p, n);
            }, 600000, false).ok())
    return kUnknown;
  if (cr) stripped.Add("\r", 1);
  bool binary = LooksBinary(start.data(), std::min<size_t>(start.size(), 8000));
  bool fits = hash.n <= c.maxBytes;
  bool lf = false;
  if (text && !binary && hash.n != h.size && stripped.n == h.size) {  // the checkout only changes the line ends
    uint64_t was = IndexSize(j);
    lf = was == h.size || (was != hash.n && exists && LfOnDisk(j.path));
  }
  if (lf) {
    hash = stripped;
    ref.rel.clear();
    if (fits) {
      size_t n = 0;
      for (size_t i = 0; i < start.size(); i++)
        if (start[i] != '\r' || i + 1 == start.size() || start[i + 1] != '\n') start[n++] = start[i];
      start.resize(n);
    }
  }
  if (fits && !binary) return StoreBlob(c, start);
  string id = (binary ? "x" : "l") + hash.Id();
  std::lock_guard lk(c.smu);
  c.gitRefs[id] = std::move(ref);
  return id;
}

bool Full(Core& c) {  // neither the baseline nor the last checkpoint lists another file
  std::lock_guard lk(c.smu);
  return c.base.size() >= c.maxFiles && (c.layers.empty() || c.layers.back().base.size() >= c.maxFiles);
}

// `j.path` is a committed directory that is gone: its files were deleted.
void HandleRemovedDir(Core& c, const Job& j, const string& id) {
  if (id != kAbsent) return;
  ProcResult r = Git(j.top, L"ls-tree -r -z --name-only HEAD -- " + QuoteArg(GitRel(j.path, j.top)));
  std::vector<Job> subs;
  for (size_t s = 0; r.ok() && s < r.out.size();) {
    size_t e = r.out.find('\0', s);
    if (e == string::npos) e = r.out.size();
    wstring file = Widen(std::string_view(r.out).substr(s, e - s));
    std::replace(file.begin(), file.end(), L'/', L'\\');
    s = e + 1;
    Job sub = j;
    sub.path = PathJoin(j.top, file);
    if (!IsFile(sub.path)) subs.push_back(std::move(sub));
  }
  for (size_t i = 0; i < subs.size() && !c.stop; i++) {
    if (Full(c)) {  // (only counted: not worth reading them)
      std::lock_guard lk(c.smu);
      wstring key = Lower(subs[i].path);
      if (c.known.count(key) || Tracks(c, key)) continue;
      if (c.more.size() < kMaxMore) c.more.insert(KeyHash(key));
      if (!c.layers.empty() && c.layers.back().more.size() < kMaxMore) c.layers.back().more.insert(KeyHash(key));
      c.dirty = true;
      continue;
    }
    if (i % 64 == 0) PrefetchHead(c, subs, i, std::min(subs.size(), i + 64));
    HandleFile(c, subs[i], kAbsent, nullptr, {});
  }
}

// ---------------------------------------------------------------- changes
// One observed state of a file: `id` names its content (`bytes`, stored as a blob only once the file has to
// be remembered) or is kAbsent.
void HandleFile(Core& c, const Job& j, const string& id, const string* bytes, const Stat& st) {
  wstring key = Lower(j.path);
  auto know = [&](bool changed) {
    std::lock_guard lk(c.smu);
    Known& k = c.known[key];
    k.id = id;
    if (k.name.empty()) k.name = j.path;
    k.size = st.size, k.mtime = st.mtime;
    if (changed) k.time = WallMs();
  };
  auto keep = [&] {
    if (!bytes) return;
    if (NoText(id)) StoreCopy(c, id, *bytes);
    else StoreBlob(c, *bytes);
  };
  string before;
  bool seen, tracked, fromHead = false;
  {
    std::lock_guard lk(c.smu);
    auto k = c.known.find(key);
    seen = k != c.known.end();
    if (seen) before = k->second.id;
    tracked = Tracks(c, key);
  }
  if (j.own) {  // saved from our own editor: the new content is what later changes are measured against
    keep();
    know(true);
    if (tracked) Recompute(c, key);
    return;
  }
  if (seen && Same(before, id)) return know(false);  // nothing new
  if (!seen && tracked) {
    before = kUnknown;  // (changed again before it was read at the start)
  } else if (!seen) {
    // first time this file is seen: what was it before?
    auto uncommitted = [&] { return id == kAbsent || CreatedSince(c, j.path) ? string(kAbsent) : string(kUnknown); };
    auto unchanged = [&] {
      std::lock_guard lk(c.smu);
      uint64_t h = KeyHash(key);
      if (c.more.erase(h)) c.dirty = true;
      if (!c.layers.empty() && c.layers.back().more.erase(h)) c.dirty = true;
    };
    before = kUnknown;
    if (!j.top.empty()) {
      Core::HeadEntry h = std::move(HeadOf(c, j));
      c.head.erase(key);
      bool blob = h.state == Core::Head::Blob;
      switch (h.state) {
        case Core::Head::Tree: return HandleRemovedDir(c, j, id);
        case Core::Head::Missing: before = uncommitted(); break;
        // (not "created": reverting that would take a file away that may well be committed)
        case Core::Head::NoAnswer: break;
        case Core::Head::Skip:
        case Core::Head::Blob:
          fromHead = true;
          if (blob && !NoText(id) && !IsLfsPointer(h.bytes)) {
            // identical to the committed version (the usual case after a checkout or pull): nothing to remember
            if (bytes && SameText(h.bytes, *bytes)) return unchanged();
            CheckedOutForm(j, GitRel(j.path, j.top), h.bytes, bytes);
            before = StoreBlob(c, h.bytes);
          } else {
            if (id != kAbsent && CommittedSame(c, j, h)) return unchanged();
            before = CommittedContent(c, j, h, id != kAbsent);
            if (c.stop) return;
          }
          break;
      }
    } else {
      before = uncommitted();
    }
    if (Same(before, id)) {
      if (id != kAbsent) keep(), know(false);
      return;
    }
  }
  // local history: the content before this change, when it never recorded it
  if (IsBlob(before) && !IsBinary(before) && !IsStamp(before) && SizeOf(before) <= (4 << 20)) {
    string prior;
    if (LoadBlob(c, before, prior)) lhist::Before(j.path, prior);
  }
  bool listed = false;
  {
    std::lock_guard lk(c.smu);
    auto add = [&](Bases& base, std::unordered_set<uint64_t>& more) {
      if (base.count(key)) return (void)(listed = true);
      uint64_t h = KeyHash(key);
      if (more.count(h)) return;  // (what it was is not known any more: it stays one of the unlisted)
      if (base.size() >= c.maxFiles) {
        if (more.size() < kMaxMore) more.insert(h);
        c.dirty = true;
        return;
      }
      base[key] = {j.path, before, fromHead};
      listed = true;
    };
    add(c.base, c.more);
    if (!c.layers.empty()) add(c.layers.back().base, c.layers.back().more);
  }
  if (!listed) return;
  keep();
  know(true);
  Recompute(c, key);
}

// A file too large to be read at once waits its turn: hashing it takes a while, and a program that writes such a file
// reports it many times.
void QueueLarge(Core& c, Job j) {
  uint64_t now = NowMs();
  wstring key = Lower(j.path);
  {
    std::lock_guard lk(c.smu);
    auto k = c.known.find(key);
    j.due = std::max(j.due, now + 300);
    if (k != c.known.end()) j.due = std::max(j.due, k->second.next);
  }
  for (auto& s : c.slow)
    if (IEq(s.path, j.path)) {
      s.due = std::max(s.due, now + 300);
      if (s.kind != kRecheck) s.own = j.own, s.top = j.top;
      return;
    }
  c.slow.push_back(std::move(j));
  c.slowJobs = (int)c.slow.size();
}

void HandleChanged(Core& c, const Job& j) {
  string bytes;
  Stat st;
  Cur cur = ReadCurrent(c, j.path, bytes, st);
  if (cur == Cur::Skip) return;
  if (cur == Cur::Folder) {  // in place of a file we know: that one is gone
    wstring key = Lower(j.path);
    std::unique_lock lk(c.smu);
    if (!c.known.count(key) && !Tracks(c, key)) return;
    lk.unlock();
    return HandleFile(c, j, kAbsent, nullptr, {});
  }
  if (cur == Cur::Large) return QueueLarge(c, j);
  std::erase_if(c.slow, [&](const Job& s) { return IEq(s.path, j.path); });
  if (cur == Cur::Text) return HandleFile(c, j, BlobId(bytes), &bytes, {});
  if (cur == Cur::Binary) return HandleFile(c, j, "x" + BlobId(bytes), &bytes, st);
  // gone: the file itself, or a whole directory of files we know
  std::vector<wstring> under;
  bool self;
  {
    std::lock_guard lk(c.smu);
    wstring key = Lower(j.path), prefix = key + L"\\";
    self = c.known.count(key) || c.base.count(key);
    for (auto& [k, v] : c.known)  // (under the path as written: a revert recreates the file under this name)
      if (k.compare(0, prefix.size(), prefix) == 0) under.push_back(v.name);
    for (auto& [k, v] : c.base)
      if (k.compare(0, prefix.size(), prefix) == 0 && !c.known.count(k)) under.push_back(v.path);
  }
  for (auto& p : under) {
    Job sub = j;
    sub.path = p;
    HandleFile(c, sub, kAbsent, nullptr, {});
  }
  // (a directory of which only some files are known: git has the others)
  if (self || (!j.top.empty() && !j.own)) HandleFile(c, j, kAbsent, nullptr, {});
}

// The content of a tracked file when the folder is opened again.
void Rechecked(Core& c, const Job& j, const string& id, const Stat& st) {
  wstring key = Lower(j.path);
  {
    std::lock_guard lk(c.smu);
    Known& k = c.known[key];
    k.id = id, k.name = j.path;
    if (NoText(id)) k.size = st.size, k.mtime = st.mtime;
    k.time = st.mtime ? std::min<uint64_t>(st.mtime / 10000, WallMs()) : WallMs();
  }
  Recompute(c, key);
}
void Recheck(Core& c, const Job& j) {
  string bytes;
  Stat st;
  switch (ReadCurrent(c, j.path, bytes, st)) {
    case Cur::Skip: return;
    case Cur::Large: return QueueLarge(c, j);
    case Cur::Absent:
    case Cur::Folder: return Rechecked(c, j, kAbsent, {});
    case Cur::Text: return Rechecked(c, j, StoreBlob(c, bytes), st);
    case Cur::Binary: {
      string id = "x" + BlobId(bytes);
      StoreCopy(c, id, bytes);
      return Rechecked(c, j, id, st);
    }
  }
}

// A file above the size limit, when its turn has come.
void DoLarge(Core& c, Job j) {
  wstring key = Lower(j.path);
  string bytes, id;
  Stat st;
  Cur cur = ReadCurrent(c, j.path, bytes, st, 1);  // (only looked at)
  if (cur == Cur::Skip) return;
  if (cur != Cur::Large || st.size <= c.maxBytes) return j.kind == kRecheck ? Recheck(c, j) : HandleChanged(c, j);
  bool seen;
  {
    std::lock_guard lk(c.smu);
    auto k = c.known.find(key);
    seen = k != c.known.end();
    if (seen && j.kind != kRecheck && k->second.size == st.size && k->second.mtime == st.mtime) return;  // not written since
    seen |= Tracks(c, key);
  }
  if (!seen && !j.top.empty() && !j.own) {  // committed, and just touched or checked out: git knows without us reading it
    auto& h = HeadOf(c, j);
    if ((h.state == Core::Head::Skip || h.state == Core::Head::Blob) && CommittedSame(c, j, h)) return;
  }
  uint64_t t = NowMs();
  Got got = Got::Ok;
  if (st.size > kMaxHash) id = StampId(st.size, st.mtime);
  else got = HashAndKeep(c, j.path, id, st, RoomFor(c, st.size));
  uint64_t took = NowMs() - t;
  if (c.stop) return;
  if (got == Got::Failed) {  // (locked by the program that writes it)
    if (++j.tries < 5) j.due = NowMs() + 1000, QueueLarge(c, std::move(j));
    return;
  }
  if (got == Got::Moving) id = StampId(st.size, st.mtime);
  if (j.kind == kRecheck) Rechecked(c, j, id, st);
  else HandleFile(c, j, id, nullptr, st);
  // a file that keeps changing is read a twentieth of the time at most
  uint64_t next = NowMs() + std::min<uint64_t>(took * 20, 300000);
  {
    std::lock_guard lk(c.smu);
    if (auto k = c.known.find(key); k != c.known.end()) {
      k->second.next = next;
      if (got == Got::Moving) k->second.mtime = 0;  // (looked at again)
    }
  }
  if (got == Got::Moving) {
    j.kind = kChanged;
    j.due = next + 1000;
    QueueLarge(c, std::move(j));
  }
}

void Seed(Core& c, const Job& j) {
  wstring key = Lower(j.path);
  {
    std::lock_guard lk(c.smu);
    if (c.known.count(key) || Tracks(c, key)) return;
  }
  auto know = [&](const string& id, const Stat& st) {
    std::lock_guard lk(c.smu);
    auto [k, isNew] = c.known.try_emplace(key);
    if (!isNew && k->second.id != StampId(st.size, st.mtime)) return;  // (changed meanwhile)
    k->second.id = id, k->second.name = j.path;
    if (NoText(id)) k->second.size = st.size, k->second.mtime = st.mtime;
  };
  auto copy = [&](uint64_t size) {
    if (size > c.seedCopies || !RoomFor(c, size)) return false;
    c.seedCopies -= size;
    return true;
  };
  string bytes;
  Stat st;
  switch (ReadCurrent(c, j.path, bytes, st, j.limit)) {
    case Cur::Text: return know(StoreBlob(c, bytes), {});
    case Cur::Binary: {
      string id = "x" + BlobId(bytes);
      if (copy(bytes.size())) StoreCopy(c, id, bytes);
      return know(id, st);
    }
    case Cur::Large:  // its size and time now, what is in it when there is nothing else to do (not over a network)
      know(StampId(st.size, st.mtime), st);
      if (IsNetworkPath(j.path) || st.size > c.seedHash || st.size > kMaxHash) return;
      c.seedHash -= st.size;
      c.seeds.push_back(j);
      return;
    default: return;
  }
}
void SeedLarge(Core& c, const Job& j) {
  wstring key = Lower(j.path);
  string bytes, id;
  Stat st, was;
  if (ReadCurrent(c, j.path, bytes, st, 1) != Cur::Large) return;
  {
    std::lock_guard lk(c.smu);
    auto k = c.known.find(key);
    if (k == c.known.end() || k->second.id != StampId(st.size, st.mtime)) return;
  }
  was = st;
  bool keep = st.size <= c.seedCopies && RoomFor(c, st.size);
  if (keep) c.seedCopies -= st.size;
  if (HashAndKeep(c, j.path, id, st, keep) != Got::Ok || st.size != was.size || st.mtime != was.mtime) return;
  if (st.size <= c.maxBytes && id[0] == 'l') {  // text above the limit for seeds only: as any other text
    if (Stored(c, id) && MoveFileExW(BlobPath(c, id).c_str(), BlobPath(c, Plain(id)).c_str(), MOVEFILE_REPLACE_EXISTING))
      c.stored.erase(id), c.stored.insert(Plain(id)), c.copyBytes -= std::min(c.copyBytes, st.size);
    id = Plain(id);
  }
  std::lock_guard lk(c.smu);
  if (auto k = c.known.find(key); k != c.known.end() && k->second.id == StampId(st.size, st.mtime)) k->second.id = id;
}

// ---------------------------------------------------------------- checkpoints
void AddLayer(Core& c, uint64_t id, const wstring& name, bool accepted) {
  std::lock_guard lk(c.smu);
  while (!c.layers.empty() && c.layers.size() >= (size_t)kMaxCheckpoints) {
    if (c.sel == c.layers.front().id) c.sel = 0, c.view.clear();
    c.layers.erase(c.layers.begin());
    c.freed = true;
  }
  Layer l;
  l.id = l.time = id;
  l.name = name;
  l.accepted = accepted;
  c.layers.push_back(std::move(l));
  c.dirty = true;
}

void DropLayer(Core& c, uint64_t id) {
  std::lock_guard lk(c.smu);
  int at = LayerAt(c, id);
  if (at < 0) return;
  if (at > 0) {  // the one before it now reaches as far as this one did
    Layer &from = c.layers[at], &to = c.layers[at - 1];
    for (auto& [k, t] : from.base)
      if (to.more.empty() || !to.more.count(KeyHash(k))) to.base.try_emplace(k, t);
    for (uint64_t h : from.more)
      if (to.more.size() < kMaxMore) to.more.insert(h);
    if (!to.more.empty())  // (a file it has itself is listed)
      for (auto& [k, t] : to.base) to.more.erase(KeyHash(k));
  }
  c.layers.erase(c.layers.begin() + at);
  if (c.sel == id) c.sel = 0, c.view.clear();
  c.freed = c.dirty = true;
}

// Checkpoints take disk space for contents nothing else needs; above the budget the oldest goes.
void KeepBudget(Core& c) {
  for (;;) {
    uint64_t cost = 0;
    {
      std::lock_guard lk(c.smu);
      if (c.layers.empty()) return;
      std::unordered_set<string> seen;
      for (auto& [k, t] : c.base) seen.insert(Plain(t.id));
      for (auto& l : c.layers)
        for (auto& [k, t] : l.base) {
          if (!IsBlob(t.id) || IsStamp(t.id)) continue;
          auto known = c.known.find(k);
          if (known != c.known.end() && Same(known->second.id, t.id)) continue;
          if (seen.insert(Plain(t.id)).second && Stored(c, t.id)) cost += (uint64_t)SizeOf(t.id);
        }
      if (cost <= c.maxLayerBytes) return;
      auto& l = c.layers.front();
      c.notice = L"检查点占用的磁盘空间超过上限，已删除最旧的一个（" + (l.name.empty() ? L"" : l.name + L"，") + TimeText(l.time) + L"）。";
      if (c.sel == l.id) c.sel = 0, c.view.clear();
      c.layers.erase(c.layers.begin());
      c.freed = c.dirty = true;
    }
  }
}

// Makes the list against a checkpoint.
void BuildView(Core& c, uint64_t id) {
  std::vector<wstring> keys;
  {
    std::lock_guard lk(c.smu);
    c.view.clear();
    int at = LayerAt(c, id);
    c.sel = at < 0 ? 0 : id;
    c.dirty = true;
    std::unordered_set<wstring> all;
    for (size_t i = at; at >= 0 && i < c.layers.size(); i++)
      for (auto& [k, t] : c.layers[i].base) all.insert(k);
    keys.assign(all.begin(), all.end());
  }
  for (auto& k : keys) {
    if (c.stop) return;
    Recompute(c, k);
  }
}

// ---------------------------------------------------------------- index.tsv
// checkpoint <time>                 the baseline
// b <path> <id> [h]                 its files (h: Tracked::head)
// m <hashes>                        its unlisted files (16 digits each)
// cp <id> <time> <accepted> <name>  a checkpoint, oldest first; its files (f, like b) and unlisted ones (m) follow
// g <id> <oid> <top> <rel>          a content git has
// Older versions read the first two and pass over the rest.
bool SaveIndex(Core& c) {
  string out;
  {
    std::lock_guard lk(c.smu);
    auto files = [&](const char* tag, const Bases& base, const std::unordered_set<uint64_t>& more) {
      for (auto& [k, t] : base) out += tag + ("\t" + Narrow(t.path)) + "\t" + t.id + (t.head ? "\th" : "") + "\n";
      if (more.empty()) return;
      out += "m\t";
      for (uint64_t h : more) {
        char buf[20];
        sprintf_s(buf, "%016llx", (unsigned long long)h);
        out += buf;
      }
      out += "\n";
    };
    out = "checkpoint\t" + std::to_string(c.checkpoint) + "\n";
    files("b", c.base, c.more);
    for (auto& l : c.layers) {
      out += "cp\t" + std::to_string(l.id) + "\t" + std::to_string(l.time) + "\t" + (l.accepted ? "1" : "0") + "\t" + Narrow(l.name) + "\n";
      files("f", l.base, l.more);
    }
    for (auto& [id, r] : c.gitRefs) out += "g\t" + id + "\t" + r.oid + "\t" + Narrow(r.top) + "\t" + Narrow(r.rel) + "\n";
  }
  return WriteAtomic(PathJoin(c.dir, L"index.tsv"), out);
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

// Worker thread, before any job runs (so no blob written by a job can be mistaken for a stale one). False: it is there but
// cannot be read now (another program has it open). Without it every blob would look like garbage.
bool LoadIndex(Core& c) {
  if (c.primary) RemoveStalePrivateDirs(c);
  string in;
  std::unordered_map<wstring, wstring> files;  // all that are tracked: read again
  Bases base;
  std::unordered_set<uint64_t> more;
  std::vector<Layer> layers;
  std::unordered_map<string, GitRef> refs;
  uint64_t checkpoint = 0;
  const wstring file = PathJoin(c.dir, L"index.tsv");
  if (!ReadAll(file, in)) {
    if (GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
  } else {
    for (auto line : linediff::SplitLines(in)) {
      string s(line);
      size_t t1 = s.find('\t');
      if (t1 == string::npos) continue;
      string tag = s.substr(0, t1), rest = s.substr(t1 + 1);
      if (tag == "checkpoint") checkpoint = strtoull(rest.c_str(), nullptr, 10);
      else if (tag == "b" || (tag == "f" && !layers.empty())) {
        bool head = rest.size() > 2 && rest.compare(rest.size() - 2, 2, "\th") == 0;
        if (head) rest.resize(rest.size() - 2);
        size_t t2 = rest.rfind('\t');
        if (t2 == string::npos) continue;
        wstring path = Widen(rest.substr(0, t2)), key = Lower(path);
        (tag == "b" ? base : layers.back().base)[key] = {path, rest.substr(t2 + 1), head};
        files.try_emplace(key, path);
      } else if (tag == "m") {
        auto& to = layers.empty() ? more : layers.back().more;
        for (size_t i = 0; i + 16 <= rest.size(); i += 16) to.insert(strtoull(rest.substr(i, 16).c_str(), nullptr, 16));
      } else if (tag == "cp" || tag == "g") {
        std::vector<string> p;
        for (size_t a = 0; p.size() < 4;) {
          size_t e = p.size() == 3 ? string::npos : rest.find('\t', a);
          p.push_back(rest.substr(std::min(a, rest.size()), e == string::npos ? e : e - a));
          if (e == string::npos) break;
          a = e + 1;
        }
        if (p.size() < 4) continue;
        if (tag == "g") {
          refs[p[0]] = {p[1], Widen(p[2]), Widen(p[3])};
          continue;
        }
        Layer l;
        l.id = strtoull(p[0].c_str(), nullptr, 10), l.time = strtoull(p[1].c_str(), nullptr, 10);
        l.accepted = p[2] == "1", l.name = Widen(p[3]);
        layers.push_back(std::move(l));
      }
    }
  }
  std::vector<Job> recheck;
  for (auto& [k, path] : files) recheck.push_back({kRecheck, path});
  {
    std::lock_guard lk(c.smu);
    c.base = std::move(base);
    c.more = std::move(more);
    c.layers = std::move(layers);
    c.gitRefs = std::move(refs);
    c.checkpoint = checkpoint ? checkpoint : WallMs();
  }
  {
    std::lock_guard lk(c.qmu);
    c.q.insert(c.q.begin(), recheck.begin(), recheck.end());
  }
  Gc(c);  // blobs of earlier sessions that no tracked file refers to anymore
  return true;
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
      if (c.known.count(key) || Tracks(c, key)) continue;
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
      input += Narrow(GitRel(jobs[i].path, top));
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
  struct Snap {
    std::vector<Entry> base, view;
    std::vector<Checkpoint> cps;
    uint64_t time = 0, sel = 0;
    int more = 0, viewMore = 0;
    wstring notice;
  } s;
  {
    std::lock_guard lk(c->smu);
    for (auto& [k, e] : c->entries) s.base.push_back(e);
    for (auto& [k, e] : c->view) {
      s.view.push_back(e);
      s.view.back().beyond = !c->more.empty() && c->more.count(KeyHash(k));
    }
    s.time = c->checkpoint, s.sel = c->sel, s.more = (int)c->more.size();
    s.notice = std::exchange(c->notice, {});
    // how many files differ from each checkpoint now: from the newest back, the file's content at each one is what it
    // has itself, else what the next one has
    std::unordered_map<std::wstring_view, bool> differs;
    int changed = 0;
    for (size_t i = c->layers.size(); i--;) {
      auto& l = c->layers[i];
      for (auto& [k, t] : l.base) {
        auto now = c->known.find(k);
        bool d = now == c->known.end() || !Same(now->second.id, t.id);
        bool& was = differs[k];
        changed += (int)d - (int)was;
        was = d;
      }
      s.cps.push_back({l.id, l.time, l.name, l.accepted, l.id == s.sel ? (int)s.view.size() : changed});
    }
    std::unordered_set<uint64_t> more;
    for (int i = s.sel ? LayerAt(*c, s.sel) : -1; i >= 0 && i < (int)c->layers.size(); i++)
      more.insert(c->layers[i].more.begin(), c->layers[i].more.end());
    s.viewMore = (int)more.size();
  }
  for (auto* list : {&s.base, &s.view})
    std::sort(list->begin(), list->end(), [](const Entry& a, const Entry& b) { return Lower(a.path) < Lower(b.path); });
  c->publishing++;
  job::OnThrow undo([&] { c->publishing--; });
  RunOnUI([c, s = std::move(s)]() mutable {
    c->publishing--;
    if (g != c) return;
    uiEntries = std::move(s.base);
    uiCheckpoints = std::move(s.cps);
    uiBaseline = s.time;
    uiMore = s.more;
    if (!s.notice.empty()) uiNotice = std::move(s.notice);
    if (uiSel && std::none_of(uiCheckpoints.begin(), uiCheckpoints.end(), [](auto& p) { return p.id == uiSel; })) uiSel = 0;
    if (!uiSel || uiSel == s.sel) {  // (else another one has been chosen since: its list is on the way)
      uiView = uiSel ? std::move(s.view) : std::vector<Entry>();
      uiViewMore = s.viewMore;
      uiLoading = false;
    }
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
  // (two at a time would delete each other's blobs, and the later one would load what the other has not saved yet)
  std::unique_lock<std::mutex> only;
  if (c->lock) only = std::unique_lock(c->lock->run);
  // (nothing is recorded, and above all nothing saved, before the index is known: it would be overwritten)
  for (bool loaded = false; !job::Try([&] { loaded = LoadIndex(*c); }) || !loaded;)
    if (!Rest(*c)) return;
  c->dirty |= !job::Try([&] { Publish(c); });
  for (bool again = true; again;)
    if (!job::Try([&] { RunJobs(c, again); }) && !Rest(*c)) break;
  // (closed in the middle of many changes: those already seen are kept)
  if (c->dirty) job::Try([&] { SaveIndex(*c); });
}

void Do(Core& c, const Job& j);

// The large files whose turn has come, one a call; all that wait with `now`.
void RunLarge(Core& c, bool now) {
  for (size_t n = c.slow.size(); n && !c.stop; n--) {  // (what is put back meanwhile waits)
    uint64_t t = NowMs();
    auto next = std::min_element(c.slow.begin(), c.slow.end(), [](auto& a, auto& b) { return a.due < b.due; });
    if (next == c.slow.end() || (!now && next->due > t)) return;
    Job j = *next;
    c.slow.erase(next);
    if (!job::Try([&] { DoLarge(c, j); }) && ++j.tries < 5) {
      j.due = t + 1000;
      c.slow.push_back(std::move(j));
    }
    c.head.clear();
    c.slowJobs = (int)c.slow.size();
    if (!now) return;
  }
}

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
      c->working = false;
      auto ready = [&] { return c->quit || !c->q.empty() || c->dirty; };
      uint64_t due = UINT64_MAX, now = NowMs();
      for (auto& s : c->slow) due = std::min(due, s.due);
      if (!c->seeds.empty()) due = std::min(due, now);
      if (due == UINT64_MAX) c->cv.wait(lk, ready);
      else if (due > now) c->cv.wait_for(lk, std::chrono::milliseconds(due - now), ready);
      if (c->quit) return (void)(again = false);
      jobs.assign(c->q.begin(), c->q.end());
      c->q.clear();
      c->working = true;
    }
    FilterIgnored(*c, jobs);
    for (; n < jobs.size(); n++) {
      {
        std::lock_guard lk(c->qmu);
        if (c->quit) return (void)(again = false);
      }
      if (n % 64 == 0) PrefetchHead(*c, jobs, n, std::min(jobs.size(), n + 64));
      Do(*c, jobs[n]);
    }
    c->slowJobs = (int)c->slow.size();
    c->head.clear();
    RunLarge(*c, false);
    if (jobs.empty() && c->slow.empty() && !c->seeds.empty()) {
      Job j = std::move(c->seeds.front());
      c->seeds.erase(c->seeds.begin());
      SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);  // (the disk is somebody else's first)
      ScopeExit normal{[] { SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END); }};
      SeedLarge(*c, j);
    }
    c->seedsLeft = (int)c->seeds.size();
    if (c->dirty) {
      KeepBudget(*c);
      // (saved first: the index on disk never counts on a blob that is gone; again when that made room on a full disk)
      bool saved = SaveIndex(*c);
      if (c->freed || c->written > (64 << 20)) {
        Gc(*c);
        if (!saved) saved = SaveIndex(*c);
      }
      if (!saved && !c->unsaved) c->notice = L"无法保存变更审阅的记录（磁盘可能已满）：关闭窗口后，新的更改和检查点不会保留。";
      c->unsaved = !saved;
      Publish(c);
      c->dirty = false;
    }
  }
}

void Do(Core& c, const Job& j) {
  wstring key = Lower(j.path);
  switch (j.kind) {
    case kSeed: Seed(c, j); break;
    case kChanged: HandleChanged(c, j); break;
    case kRecheck: Recheck(c, j); break;
    case kAccept: {
      std::lock_guard lk(c.smu);
      c.base.erase(key);
      c.entries.erase(key);
      c.more.erase(KeyHash(key));
      if (c.base.empty()) c.more.clear();  // (what was listed is settled: so is the rest of that operation)
      c.dirty = true;
      break;
    }
    case kCheckpoint:
    case kAdd: {
      RunLarge(c, true);  // (changes from before the checkpoint)
      if (j.kind == kCheckpoint) {
        std::lock_guard lk(c.smu);
        c.base.clear();
        c.more.clear();
        c.entries.clear();
        c.checkpoint = j.id;
        c.sel = 0;
        c.view.clear();
        c.dirty = true;
      }
      AddLayer(c, j.id, j.path, j.kind == kCheckpoint);
      break;
    }
    case kDrop: DropLayer(c, j.id); break;
    case kView: BuildView(c, j.id); break;
  }
}

void PushTo(const std::shared_ptr<Core>& c, Job j, bool first = false) {
  if (!c) return;
  {
    std::lock_guard lk(c->qmu);
    if (first) c->q.push_front(std::move(j));
    else c->q.push_back(std::move(j));
  }
  c->cv.notify_one();
}
void Push(Job j) { PushTo(g, std::move(j)); }

uint64_t NewId() {  // unique, and the time
  static uint64_t last;
  return last = std::max(last + 1, WallMs());
}
}  // namespace

bool Enabled() { return g != nullptr; }

void Close() {
  if (!g) return;
  {
    std::lock_guard lk(g->qmu);
    g->quit = true;
  }
  g->stop = true;
  g->cv.notify_one();
  g.reset();  // the worker keeps its own reference until it returns
  uiEntries.clear(), uiView.clear(), uiCheckpoints.clear();
  uiBaseline = uiSel = 0;
  uiMore = uiViewMore = 0;
  uiLoading = false;
  uiNotice.clear();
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
  static std::unordered_map<wstring, std::weak_ptr<DirLock>> locks;  // UI thread
  auto take = [](const wstring& dir) -> std::shared_ptr<DirLock> {
    auto& held = locks[Lower(dir)];
    if (auto l = held.lock()) return l;
    HANDLE lf = CreateFileW(PathJoin(dir, L"lock").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lf == INVALID_HANDLE_VALUE) return nullptr;
    auto l = std::make_shared<DirLock>(lf);
    held = l;
    return l;
  };
  c->lock = take(c->dir);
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
  c->maxFiles = (size_t)std::clamp(settings::GetInt(L"review", L"maxFiles", 5000), 10, 50000);
  c->maxCopies = (uint64_t)std::clamp(settings::GetInt(L"review", L"maxCopyMB", 256), 0, 1 << 20) << 20;
  c->maxLayerBytes = (uint64_t)std::clamp(settings::GetInt(L"review", L"maxCheckpointMB", 512), 1, 1 << 20) << 20;
  g = c;
  StartJob([c] { Run(c); }, [c] {  // (no thread for it: changes are not recorded while this folder is open)
    if (g == c) Close();
  });
}

void Seed(const std::vector<wstring>& paths, uint64_t maxBytes) {
  if (!g) return;
  g->seeded = true;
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
  const std::wstring_view tmp = L".glance-tmp";  // (being written by us: it takes the place of its file in a moment)
  if (path.size() > tmp.size() && IEq(std::wstring_view(path).substr(path.size() - tmp.size()), tmp)) return;
  Push({kChanged, path, top, own});
}

const std::vector<Entry>& Entries() { return uiSel ? uiView : uiEntries; }
const std::vector<Entry>& Pending() { return uiEntries; }
const Entry* Find(const wstring& path) {
  for (auto& e : Entries())
    if (IEq(e.path, path)) return &e;
  return nullptr;
}
int Unlisted() { return uiSel ? uiViewMore : uiMore; }
bool Loading() { return uiLoading; }
bool Busy() {
  if (!g) return false;
  std::lock_guard lk(g->qmu);
  return !g->q.empty() || g->working || g->slowJobs > 0 || g->publishing > 0;
}
bool Seeded() { return g && g->seeded && !Busy() && !g->seedsLeft; }
bool Temporary() { return g && !g->primary; }
uint64_t BaselineTime() { return uiBaseline; }
const std::vector<Checkpoint>& Checkpoints() { return uiCheckpoints; }
uint64_t Compared() { return uiSel; }
wstring TakeNotice() { return std::exchange(uiNotice, {}); }

wstring Label(uint64_t id) {
  if (id == kCompared) id = uiSel;
  if (!id) return L"基线 " + TimeText(uiBaseline);
  for (auto& p : uiCheckpoints)
    if (p.id == id) return L"检查点 " + (p.name.empty() ? TimeText(p.time) : L"“" + p.name + L"”");
  return L"检查点";
}

void NewCheckpoint() {
  if (!g) return;
  uiEntries.clear(), uiView.clear();
  uint64_t id = NewId();
  uiBaseline = id;
  uiMore = 0, uiSel = 0, uiLoading = false;
  Push({kCheckpoint, L"", L"", false, 0, 0, id});
  if (onChanged) onChanged();
}

void AddCheckpoint(const wstring& name) {
  if (!g) return;
  wstring n = Trim(name).substr(0, 60);
  for (auto& ch : n)
    if (ch < 32) ch = L' ';
  Push({kAdd, n, L"", false, 0, 0, NewId()});
}

void DeleteCheckpoint(uint64_t id) {
  if (!g) return;
  std::erase_if(uiCheckpoints, [&](auto& p) { return p.id == id; });
  if (uiSel == id) uiSel = 0, uiView.clear(), uiLoading = false;
  Push({kDrop, L"", L"", false, 0, 0, id});
  if (onChanged) onChanged();
}

void Compare(uint64_t id) {
  if (!g || id == uiSel) return;
  if (id && std::none_of(uiCheckpoints.begin(), uiCheckpoints.end(), [&](auto& p) { return p.id == id; })) return;
  uiSel = id;
  uiView.clear();
  uiViewMore = 0;
  uiLoading = id != 0;
  PushTo(g, {kView, L"", L"", false, 0, 0, id}, true);  // (before a long list of changes that waits)
  if (onChanged) onChanged();
}

void Accept(const wstring& path) {
  if (!g) return;
  std::erase_if(uiEntries, [&](const Entry& e) { return IEq(e.path, path); });
  for (auto& e : uiView)
    if (IEq(e.path, path)) e.beyond = false;
  Push({kAccept, path, L"", false});
  if (onChanged) onChanged();
}

// ---------------------------------------------------------------- the content before (any thread: c, not the global)
namespace {
bool BaseId(Core& c, uint64_t against, const wstring& path, string& id, GitRef& ref) {
  std::lock_guard lk(c.smu);
  auto* t = BaseAt(c, against, Lower(path));
  if (!t) return false;
  id = t->id;
  if (auto r = c.gitRefs.find(id); r != c.gitRefs.end()) ref = r->second;
  return true;
}

// Passes the content on a piece at a time: from the store, or from git. False: not to be had, or `take` had enough. What
// came is what was asked for only when `id` names it (checked here).
bool ReadContent(Core& c, const string& id, const GitRef& ref, const std::function<bool(const char*, size_t)>& take) {
  Hasher hash;
  bool ok = true;
  auto pass = [&](const char* p, size_t n) {
    hash.Add(p, n);
    ok = ok && take(p, n);
  };
  if (wstring f = BlobFile(c, id); !f.empty()) {
    HANDLE h = CreateFileW(f.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      ScopeExit close{[&] { CloseHandle(h); }};
      std::vector<char> buf(1 << 18);
      DWORD n = 0;
      while (ok && ReadFile(h, buf.data(), (DWORD)buf.size(), &n, nullptr) && n) pass(buf.data(), n);
      return ok && hash.Id() == Plain(id);
    }
  }
  if (ref.oid.empty()) return false;
  ProcResult r = RunCancellable(ref.Cmd(), ref.top, kNever, [&](const char* p, size_t n, bool err) {
    if (!err) pass(p, n);
  }, 600000, false);
  return r.ok() && ok && hash.Id() == Plain(id);
}

// What is at a path: to tell whether another program wrote there meanwhile.
struct Found {
  bool there = false;
  uint64_t size = 0, mtime = 0;
  bool operator==(const Found&) const = default;
};
Found Look(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA fa;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return {};
  return {true, ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow,
          ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime};
}
bool IsSymlink(const wstring& path) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(path.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return false;
  FindClose(h);
  return (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK;
}

// `tmp` takes the place of `path`, which keeps its attributes and permissions when it is there.
bool PutInPlace(const wstring& tmp, const wstring& path, wstring* err) {
  if (IsFile(path) && ReplaceFileW(path.c_str(), tmp.c_str(), nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr)) return true;
  if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
  if (err) *err = LastErrorText();
  // (ReplaceFileW can fail with the old file gone already: then this is the only copy)
  if (IsFile(path)) DeleteFileW(tmp.c_str());
  else if (err) *err += L"（内容保留在 " + tmp + L"）";
  return false;
}

bool RevertIn(const std::shared_ptr<Core>& c, uint64_t against, const wstring& path, wstring* err) {
  string id;
  GitRef ref;
  auto fail = [&](const wstring& why) {
    if (err) *err = why;
    return false;
  };
  if (!BaseId(*c, against, path, id, ref)) {
    std::lock_guard lk(c->smu);
    return !against || LayerAt(*c, against) >= 0 || fail(L"这个检查点已被删除，文件未改动。");
  }
  if (id == kUnknown || IsStamp(id)) return fail(L"不知道这个文件更改前的内容，无法还原。");
  const wstring noBin = L"移到回收站 (该位置可能不支持回收站)";
  if (id == kAbsent) {
    // a file created since the checkpoint: to the Recycle Bin (never deleted for good: where the volume has none,
    // network shares, subst drives, it stays); local history keeps it too
    if (IsFile(path)) {
      lhist::Keep(path, "prerevert");
      if (!MoveToRecycleBin(path)) return fail(L"无法把 " + path + L" " + noBin + L"，文件已保留。");
    }
  } else {
    // (the new content would take the place of the link, not of the file it leads to)
    if (IsSymlink(path)) return fail(L"这是一个符号链接，无法还原，文件未改动。");
    // the content is complete beside the file, and checked, before anything happens to the file
    wstring tmp = path + L".glance-tmp";
    SHCreateDirectoryExW(nullptr, PathParent(path).c_str(), nullptr);
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail(LastErrorText());
    DWORD e = 0;
    bool got = false;
    {
      job::OnThrow drop([&] { CloseHandle(h), DeleteFileW(tmp.c_str()); });
      got = ReadContent(*c, id, ref, [&](const char* p, size_t n) {
        DWORD w = 0;
        if (WriteFile(h, p, (DWORD)n, &w, nullptr) && w == n) return true;
        e = GetLastError();
        return false;
      });
      if (got) FlushFileBuffers(h);
    }
    CloseHandle(h);
    if (!got) {
      DeleteFileW(tmp.c_str());
      return fail(e ? LastErrorText(e) : L"更改前的内容没有保存，或者已经读不到了，文件未改动。");
    }
    // a folder is there now: an empty one gives way, any other stays (a linked one too)
    if (const DWORD a = GetFileAttributesW(path.c_str()); a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) &&
                                                          ((a & FILE_ATTRIBUTE_REPARSE_POINT) || !RemoveDirectoryW(path.c_str()))) {
      DeleteFileW(tmp.c_str());
      return fail(L"现在有一个同名的文件夹，文件夹未改动。");
    }
    Found was = Look(path);
    if (was.there) {
      // local history keeps what is overwritten now (Keep returns once it is written); what it could not keep
      // (binary, too large, history off) goes to the Recycle Bin first; where it cannot (network shares, subst
      // drives) the file is left as it is: the confirmation said the current content can be found again
      bool kept = false;
      job::OnThrow drop([&] { DeleteFileW(tmp.c_str()); });
      kept = lhist::Keep(path, "prerevert");
      if (!kept && MoveToRecycleBin(path)) kept = true, was = {};
      if (!kept) {
        DeleteFileW(tmp.c_str());
        return fail(L"本地历史无法保存 " + path + L" 的当前内容，也无法把它" + noBin + L"，文件未改动。");
      }
    }
    if (Look(path) != was) {  // (written while its content was being kept: that is not what was kept)
      DeleteFileW(tmp.c_str());
      return fail(L"文件刚刚又被其他程序改过，未还原。请查看新的更改后再试。");
    }
    job::Critical may;  // (the file may be in the Recycle Bin now: it is to come back)
    if (!PutInPlace(tmp, path, err)) return false;
  }
  // the watcher reports it too; this keeps the list snappy
  job::Try([&] { PushTo(c, {kChanged, path, L"", false}); });
  return true;
}

// Both sides as text; false when one is none (binary, too large), or is not known.
bool SidesIn(Core& c, uint64_t against, const wstring& path, string& id, string& base, string& cur, bool& exists) {
  GitRef ref;
  if (!BaseId(c, against, path, id, ref) || id == kUnknown || NoText(id)) return false;
  string a, b;
  if (!LoadBlob(c, id, a)) return false;
  exists = IsFile(path);
  if (exists && (FileSize(path) > c.maxBytes || !ReadAll(path, b, c.maxBytes) ||
                 LooksBinary(b.data(), std::min<size_t>(b.size(), 8000))))
    return false;
  base = Decode(a);
  cur = Decode(b);
  return true;
}

bool DiffTextIn(Core& c, uint64_t against, const wstring& label, const wstring& path, string& out) {
  string id, ta, tb;
  bool curExists = false;
  if (!SidesIn(c, against, path, id, ta, tb, curExists)) return false;
  auto A = Lines(ta), B = Lines(tb);
  string rel = Narrow(GitRel(path, c.root));
  out = "--- " + (id == kAbsent ? string("/dev/null") : "a/" + rel) + "\t" + Narrow(label) + "\n";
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

bool Revert(const wstring& path, wstring* err) { return g && RevertIn(g, uiSel, path, err); }

bool RevertSoon(const std::vector<wstring>& paths, std::function<void(const std::vector<wstring>& errors)> done, uint64_t against) {
  struct R {
    std::vector<wstring> errors;
  };
  auto r = std::make_shared<R>();
  std::shared_ptr<Core> c = g;  // (the folder's tracker as it is now: closed meanwhile, its revert still ends)
  // (what each says until it is through: a file without memory for it is left as it is)
  for (auto& p : paths) r->errors.push_back(PathName(p) + L": 内存不足，未还原。");
  return RunSoon([r, c, against = against == kCompared ? uiSel : against, paths] {
    // created files go first: one may be where the folder of a deleted file was, or in a folder where a file was
    std::vector<size_t> order, rest;
    for (size_t i = 0; i < paths.size(); i++) {
      string id;
      GitRef ref;
      (c && BaseId(*c, against, paths[i], id, ref) && id == kAbsent ? order : rest).push_back(i);
    }
    order.insert(order.end(), rest.begin(), rest.end());
    for (size_t i : order)
      job::Try([&] {
        wstring err;
        if (!c || RevertIn(c, against, paths[i], &err)) r->errors[i].clear();
        else r->errors[i] = PathName(paths[i]) + L": " + err;
      });
  }, [r, done = std::move(done)] {
    std::erase_if(r->errors, [](const wstring& e) { return e.empty(); });
    done(r->errors);
  }, kNoMemDone);
}

std::function<bool(string& base, string& cur)> SidesReader(const wstring& path, uint64_t against) {
  if (!g) return nullptr;
  return [c = g, path, against = against == kCompared ? uiSel : against](string& base, string& cur) {
    base.clear();
    cur.clear();
    string id;
    bool exists;
    return SidesIn(*c, against, path, id, base, cur, exists);
  };
}

bool Sides(const wstring& path, string& base, string& cur, uint64_t against) {
  auto read = SidesReader(path, against);
  return read && read(base, cur);
}

std::function<bool(string& out)> DiffTextReader(const wstring& path) {
  if (!g) return nullptr;
  return [c = g, path, against = uiSel, label = Label()](string& out) {
    out.clear();
    return DiffTextIn(*c, against, label, path, out);
  };
}

bool DiffText(const wstring& path, string& out) {
  auto read = DiffTextReader(path);
  return read && read(out);
}

std::function<bool(string& bytes)> BaseBytesReader(const wstring& path, uint64_t maxBytes, uint64_t against) {
  if (!g) return nullptr;
  return [c = g, path, maxBytes, against = against == kCompared ? uiSel : against](string& bytes) {
    bytes.clear();
    string id;
    GitRef ref;
    if (!BaseId(*c, against, path, id, ref) || !IsBlob(id) || IsStamp(id) || (uint64_t)SizeOf(id) > maxBytes) return false;
    string got;
    if (!ReadContent(*c, id, ref, [&](const char* p, size_t n) {
          if (got.size() + n > maxBytes) return false;
          got.append(p, n);
          return true;
        }))
      return false;
    bytes = std::move(got);
    return true;
  };
}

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
