#include "localhistory.h"

#include <bcrypt.h>

#include <condition_variable>

#include "diffview.h"
#include "doc.h"
#include "editor.h"
#include "files.h"
#include "linediff.h"
#include "netio.h"
#include "popuplist.h"
#include "proc.h"
#include "settings.h"
#include "textio.h"
#include "workbench.h"

#pragma comment(lib, "bcrypt")

namespace lhist {
namespace {
constexpr uint64_t kSettleMs = 400;                    // another program's change waits this long (see the header)
constexpr uint64_t kBlobGraceMs = 24ull * 3600 * 1000;  // unreferenced blobs this young stay (open-time baselines)
constexpr uint64_t kBeforeJoinMs = 30000;  // a "before" content this close to a recorded change goes right before it
constexpr int kPruneAfter = 200;                       // new versions between prunes
constexpr uint64_t kDayMs = 24ull * 3600 * 1000;

uint64_t WallMs() {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  return (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000;
}

uint64_t FileTimeMs(const FILETIME& ft) { return (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000; }

// ---------------------------------------------------------------- store files
const wstring& StoreDir() {
  static const wstring dir = PathJoin(PathParent(settings::Path()), L"history\\local");
  return dir;
}
wstring BlobDir() { return PathJoin(StoreDir(), L"blobs"); }
wstring IndexDir() { return PathJoin(StoreDir(), L"index"); }

string Hex(const unsigned char* p, size_t n) {
  static const char* d = "0123456789abcdef";
  string s;
  for (size_t i = 0; i < n; i++) s += d[p[i] >> 4], s += d[p[i] & 15];
  return s;
}

// SHA-256 of the content, first 128 bits as hex.
string ContentId(std::string_view b) {
  static BCRYPT_ALG_HANDLE alg = [] {
    BCRYPT_ALG_HANDLE h = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) h = nullptr;
    return h;
  }();
  unsigned char d[32] = {};
  BCRYPT_HASH_HANDLE hh = nullptr;
  bool ok = alg && BCRYPT_SUCCESS(BCryptCreateHash(alg, &hh, nullptr, 0, nullptr, 0, 0));
  if (ok) {
    size_t off = 0;
    do {
      ULONG n = (ULONG)std::min<size_t>(b.size() - off, 1u << 30);
      ok = BCRYPT_SUCCESS(BCryptHashData(hh, (PUCHAR)b.data() + off, n, 0));
      off += n;
    } while (ok && off < b.size());
    ok = ok && BCRYPT_SUCCESS(BCryptFinishHash(hh, d, 32, 0));
    BCryptDestroyHash(hh);
  }
  if (!ok) {  // (no CNG: two FNV-1a variants, still with the size)
    uint64_t h1 = 1469598103934665603ull, h2 = 0x84222325cbf29ce4ull;
    for (unsigned char ch : b) h1 = (h1 ^ ch) * 1099511628211ull, h2 = (h2 ^ ch) * 0x100000001b3ull + 7;
    memcpy(d, &h1, 8);
    memcpy(d + 8, &h2, 8);
    d[15] ^= (unsigned char)b.size();
  }
  return Hex(d, 16);
}

bool ValidId(const string& id) {
  if (id.size() != 32) return false;
  for (char ch : id)
    if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
  return true;
}

wstring BlobPath(const string& id) { return PathJoin(PathJoin(BlobDir(), Widen(id.substr(0, 2))), Widen(id)); }

wstring IndexPath(const wstring& path) {
  uint64_t h = 1469598103934665603ull;
  for (wchar_t ch : Lower(path)) h = (h ^ ch) * 1099511628211ull;
  return PathJoin(IndexDir(), Format(L"%016llx.tsv", (unsigned long long)h));
}

wstring UniqueTemp(const wstring& path) {
  static std::atomic<uint32_t> seq{0};
  return path + Format(L".%u-%u.tmp", GetCurrentProcessId(), ++seq);
}

bool WriteTemp(const wstring& tmp, std::string_view data, bool flush) {
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  bool ok = true;
  for (size_t done = 0; ok && done < data.size();) {
    DWORD w = 0;
    ok = WriteFile(h, data.data() + done, (DWORD)std::min<size_t>(data.size() - done, 1u << 30), &w, nullptr) && w;
    done += w;
  }
  if (ok && flush) FlushFileBuffers(h);
  CloseHandle(h);
  if (!ok) DeleteFileW(tmp.c_str());
  return ok;
}

// The whole file replaced at once (readers see the old or the new content). A reader holding the file open makes
// the rename fail for a moment: retried.
bool ReplaceWhole(const wstring& path, std::string_view data) {
  wstring tmp = UniqueTemp(path);
  if (!WriteTemp(tmp, data, true)) return false;
  for (int i = 0; i < 60; i++) {
    if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    DWORD e = GetLastError();
    if (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION) break;
    Sleep(15);
  }
  DeleteFileW(tmp.c_str());
  return false;
}

// Reads a store file; retried while it is being replaced. `missing` (optional): false when it exists but could not be
// read (held open by another program, larger than max): what it holds is not known then.
bool ReadStoreFile(const wstring& path, string& out, uint64_t max = 64ull << 20, bool* missing = nullptr) {
  if (missing) *missing = false;
  for (int i = 0; i < 8; i++) {
    if (ReadAll(path, out, max + 1)) {
      if (out.size() <= max) return true;
      out.clear();
      return false;
    }
    DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
      if (missing) *missing = true;
      return false;
    }
    Sleep(10);
  }
  return false;
}

void Touch(const wstring& path) {
  HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  SetFileTime(h, nullptr, nullptr, &ft);
  CloseHandle(h);
}

bool BlobExists(const string& id) { return ValidId(id) && IsFile(BlobPath(id)); }

// Stores the content under its id (once). An existing blob is touched: the pruning of unreferenced blobs keeps it.
bool EnsureBlob(const string& id, std::string_view bytes) {
  if (!ValidId(id)) return false;
  wstring p = BlobPath(id);
  if (IsFile(p)) {
    Touch(p);
    return true;
  }
  SHCreateDirectoryExW(nullptr, PathParent(p).c_str(), nullptr);
  wstring tmp = UniqueTemp(p);
  if (!WriteTemp(tmp, bytes, false)) return false;
  if (MoveFileExW(tmp.c_str(), p.c_str(), 0)) return true;
  DeleteFileW(tmp.c_str());  // another window wrote it meanwhile (same content)
  return IsFile(p);
}

// Exclusive lock on the store's indexes, shared by every window (process); freed by the system if one dies.
class StoreLock {
 public:
  StoreLock() {
    SHCreateDirectoryExW(nullptr, StoreDir().c_str(), nullptr);
    wstring p = PathJoin(StoreDir(), L"lock");
    for (int i = 0; i < 400; i++) {  // up to ~6 s (a prune of a large store)
      h_ = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h_ != INVALID_HANDLE_VALUE) return;
      DWORD e = GetLastError();
      if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED && e != ERROR_LOCK_VIOLATION) return;
      Sleep(15);
    }
  }
  ~StoreLock() {
    if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
  }
  bool ok() const { return h_ != INVALID_HANDLE_VALUE; }

 private:
  HANDLE h_ = INVALID_HANDLE_VALUE;
};

// ---------------------------------------------------------------- index files
const char* const kHeader = "#glance-local-history 1\t";

bool ParseIndex(const string& in, wstring* path, std::vector<Version>& out) {
  out.clear();
  auto lines = linediff::SplitLines(in);
  if (lines.empty() || lines[0].substr(0, strlen(kHeader)) != kHeader) return false;
  if (path) *path = Widen(lines[0].substr(strlen(kHeader)));
  for (size_t i = 1; i < lines.size(); i++) {
    string s(lines[i]);
    if (!s.empty() && s.back() == '\r') s.pop_back();
    auto f = Split(Widen(s), L'\t');
    if (f.size() < 6) continue;  // (a damaged or unknown line)
    Version v;
    v.time = _wcstoui64(f[0].c_str(), nullptr, 10);
    v.src = Narrow(f[1]);
    v.blob = Narrow(f[2]);
    v.added = _wtoi(f[3].c_str());
    v.removed = _wtoi(f[4].c_str());
    v.size = _wcstoui64(f[5].c_str(), nullptr, 10);
    if (!v.time || v.src.empty() || !ValidId(v.blob)) continue;
    out.push_back(std::move(v));
  }
  std::stable_sort(out.begin(), out.end(), [](const Version& a, const Version& b) { return a.time < b.time; });
  return true;
}

string FormatIndex(const wstring& path, const std::vector<Version>& vs) {
  string s = kHeader + Narrow(path) + "\n";
  char buf[200];
  for (auto& v : vs) {
    sprintf_s(buf, "%llu\t%s\t%s\t%d\t%d\t%llu\n", (unsigned long long)v.time, v.src.c_str(), v.blob.c_str(), v.added,
              v.removed, (unsigned long long)v.size);
    s += buf;
  }
  return s;
}

// The versions of `path`. None: no history (no index, or a damaged one). Bad: the index could not be read (held open
// by another program for a moment), or it is the one of another path (a hash collision): nothing may be written
// over it then — that would replace the file's whole history with the new version.
enum class Idx { None, Ok, Bad };
Idx ReadIndex(const wstring& path, std::vector<Version>& out) {
  out.clear();
  string in;
  wstring p;
  bool missing = false;
  if (!ReadStoreFile(IndexPath(path), in, 4 << 20, &missing)) return missing ? Idx::None : Idx::Bad;
  if (!ParseIndex(in, &p, out)) {
    out.clear();
    return Idx::None;
  }
  if (!IEq(p, path)) {
    out.clear();
    return Idx::Bad;
  }
  return Idx::Ok;
}

bool WriteIndex(const wstring& path, const std::vector<Version>& vs) {
  SHCreateDirectoryExW(nullptr, IndexDir().c_str(), nullptr);
  wstring f = IndexPath(path);
  if (vs.empty()) return DeleteFileW(f.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
  return ReplaceWhole(f, FormatIndex(path, vs));
}

template <class F>
void ForEachFile(const wstring& dir, F fn) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(PathJoin(dir, L"*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) fn(fd);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}

// ---------------------------------------------------------------- text
string Decode(const string& bytes) {
  TextFormat f = DetectFormat(bytes.data(), bytes.size(), false);
  return ToUtf8(bytes.data(), bytes.size(), f);
}

std::vector<std::string_view> Lines(const string& text) {
  auto v = linediff::SplitLines(text);
  if (!v.empty() && v.back().empty()) v.pop_back();
  return v;
}

void Delta(const string& before, const string& after, int& added, int& removed) {
  string ta = Decode(before), tb = Decode(after);
  auto la = Lines(ta), lb = Lines(tb);
  added = removed = 0;
  for (auto& h : linediff::Hunks(la, lb, 4000)) removed += h.a1 - h.a0, added += h.b1 - h.b0;
}

int LineCount(const string& bytes) { return (int)Lines(Decode(bytes)).size(); }

bool IsTextBytes(const string& b) { return !LooksBinary(b.data(), std::min<size_t>(b.size(), 8000)); }

string ToEol(const string& s, int eol) {
  const char* nl = eol == SC_EOL_CRLF ? "\r\n" : eol == SC_EOL_CR ? "\r" : "\n";
  string out;
  out.reserve(s.size() + s.size() / 32);
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\r') {
      if (i + 1 < s.size() && s[i + 1] == '\n') i++;
      out += nl;
    } else if (s[i] == '\n') {
      out += nl;
    } else {
      out += s[i];
    }
  }
  return out;
}

// ---------------------------------------------------------------- recorder
enum Kind { kChanged, kOpened, kSnapshot, kBefore, kPrune };
// The outcome of a snapshot someone waits for (Keep): set once, by the worker.
struct Done {
  std::mutex m;
  std::condition_variable cv;
  int state = 0;  // 1 kept, -1 not, -2 no memory for it
  void Set(bool ok) { Put(ok ? 1 : -1); }
  void Put(int s) {
    {
      std::lock_guard lk(m);
      if (!state) state = s;
    }
    cv.notify_all();
  }
};

struct Job {
  Kind kind;
  wstring path, top;
  bool own = false;
  string bytes;  // kSnapshot / kBefore
  string src;    // kSnapshot
  bool anyPath = false;  // kSnapshot from Keep: also outside the workspace
  uint64_t time = 0;
  int postponed = 0;  // (a change of another program: times it waited for the file to stay unchanged)
  int retries = 0;    // times it was tried again because the file's index could not be read
  std::shared_ptr<Done> done;  // kSnapshot from Keep: told whether the version is in the store
};

struct Core {
  wstring root;
  uint64_t maxFile = 4 << 20;
  int maxVersions = 50;
  uint64_t maxAge = 30 * kDayMs, maxTotal = 256ull << 20;
  std::mutex qmu;
  std::condition_variable cv;
  std::deque<Job> q;
  bool quit = false;     // stop now
  bool closing = false;  // stop once the queue is empty
  std::atomic<bool> hurry{false};  // no settling waits (draining before the process exits)
  std::atomic<int> outstanding{0};
  uint64_t pruneAt = 0;  // 0: none due
  wstring lastPrune;     // (qmu) summary of the last prune, for the test hook
  // worker only
  struct Seen {
    wstring path;
    string id;
    uint64_t time = 0;
    string src;
  };
  std::unordered_map<wstring, Seen> seen;        // lower-case path -> the content last seen on disk
  std::unordered_map<wstring, wstring> tracked;  // lower-case path -> path: files of the folder that have a history
  int recorded = 0;           // versions added since the last prune
  uint64_t recordedBytes = 0;  // and their size
  std::vector<std::pair<uint64_t, Job>> retry;  // jobs to try again at that time (the index was held open)
};

// The file's index could not be read (another program holds it open for a moment): the job runs again a little later.
void Retry(Core& c, const Job& j) {
  if (j.retries >= 10) {
    if (j.done) j.done->Set(false);
    return;
  }
  Job r = j;
  r.retries++;
  c.retry.push_back({WallMs() + 500, std::move(r)});
  c.outstanding++;
}

std::mutex gmu;  // guards g (pushed to from other threads: the review's worker)
std::shared_ptr<Core> g;

std::shared_ptr<Core> Current() {
  std::lock_guard lk(gmu);
  return g;
}

// anyPath (Keep): a file anywhere, only this program's own files left out
bool Excluded(const Core& c, const wstring& path, bool anyPath = false) {
  if (!anyPath && (!PathUnder(path, c.root) || IEq(path, c.root))) return true;
  wstring sdir = PathParent(settings::Path());
  for (const wchar_t* sub : {L"history", L"backups", L"bookmarks", L"index"})
    if (PathUnder(path, PathJoin(sdir, sub))) return true;
  if (IEq(path, settings::Path())) return true;
  if (!anyPath)
    for (auto& part : Split(PathRel(path, c.root), L'\\'))
      if (fileindex::IsSkippedDir(part)) return true;
  wstring name = PathName(path);  // (the editor's own temp file while saving)
  return name.size() > 11 && IEq(name.substr(name.size() - 11), L".glance-tmp");
}

enum class Cur { Text, Absent, Skip };
Cur ReadCurrent(const Core& c, const wstring& path, string& bytes) {
  bytes.clear();
  WIN32_FILE_ATTRIBUTE_DATA fa;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) {
    DWORD e = GetLastError();
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? Cur::Absent : Cur::Skip;
  }
  if (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return Cur::Skip;
  uint64_t size = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
  if (size > c.maxFile) return Cur::Skip;
  if (!ReadAll(path, bytes, c.maxFile + 1) || bytes.size() > c.maxFile) return Cur::Skip;
  if (!IsTextBytes(bytes)) return Cur::Skip;
  return Cur::Text;
}

uint64_t LastWriteMs(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA fa;
  return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) ? FileTimeMs(fa.ftLastWriteTime) : 0;
}

bool CreatedRecently(const wstring& path, uint64_t at) {
  WIN32_FILE_ATTRIBUTE_DATA fa;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return false;
  return FileTimeMs(fa.ftCreationTime) + 5000 >= at;
}

// Puts v (content `bytes`, or its blob when null) into the versions in time order, with its line counts against
// the version before it; the version after it is counted again against v.
bool Insert(Core& c, std::vector<Version>& vs, Version v, const string* bytes) {
  string own;
  if (bytes) {
    if (!EnsureBlob(v.blob, *bytes)) return false;
  } else {
    if (!LoadBlob(v.blob, own)) return false;
    bytes = &own;
  }
  size_t pos = std::upper_bound(vs.begin(), vs.end(), v.time, [](uint64_t t, const Version& x) { return t < x.time; }) -
               vs.begin();
  string prev;
  if (pos > 0 && vs[pos - 1].src != "delete") LoadBlob(vs[pos - 1].blob, prev);
  v.size = bytes->size();
  if (v.src == "delete") v.added = 0, v.removed = LineCount(*bytes);
  else Delta(prev, *bytes, v.added, v.removed);
  bool isDelete = v.src == "delete";
  vs.insert(vs.begin() + pos, std::move(v));
  if (pos + 1 < vs.size() && vs[pos + 1].src != "delete") {
    string next;
    if (LoadBlob(vs[pos + 1].blob, next)) Delta(isDelete ? string() : *bytes, next, vs[pos + 1].added, vs[pos + 1].removed);
  }
  c.recorded++;
  c.recordedBytes += vs[pos].size;
  return true;
}

// "dropped": ids of blobs whose versions were dropped since the last prune, which then deletes them unless something
// still refers to them (the others it keeps a day: an open file's baseline is referred to by no index yet).
// Written under the store lock.
wstring DroppedPath() { return PathJoin(StoreDir(), L"dropped"); }

bool Commit(Core& c, const wstring& path, std::vector<Version>& vs) {
  if ((int)vs.size() > c.maxVersions) {
    string ids;
    for (auto it = vs.begin(); it != vs.end() - c.maxVersions; ++it) ids += it->blob + "\n";
    HANDLE h = CreateFileW(DroppedPath().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      DWORD w;
      WriteFile(h, ids.data(), (DWORD)ids.size(), &w, nullptr);
      CloseHandle(h);
    }
    vs.erase(vs.begin(), vs.end() - c.maxVersions);
  }
  if (!WriteIndex(path, vs)) return false;
  if (PathUnder(path, c.root)) c.tracked[Lower(path)] = path;
  return true;
}

const Version* Last(const std::vector<Version>& vs) { return vs.empty() ? nullptr : &vs.back(); }
bool LastIs(const std::vector<Version>& vs, const string& id) {
  return !vs.empty() && vs.back().src != "delete" && vs.back().blob == id;
}

// false: not now (the store or the index is held), to be tried again
bool RecordGone(Core& c, const wstring& path, uint64_t now) {
  StoreLock lock;
  if (!lock.ok()) return false;
  std::vector<Version> vs;
  if (ReadIndex(path, vs) == Idx::Bad) return false;
  const Version* last = Last(vs);
  if (last && last->src == "delete") return true;
  wstring key = Lower(path);
  auto s = c.seen.find(key);
  string id = s != c.seen.end() && BlobExists(s->second.id) ? s->second.id : last ? last->blob : string();
  c.seen.erase(key);
  if (id.empty()) return true;
  Version v;
  v.time = now;
  v.src = "delete";
  v.blob = id;
  if (Insert(c, vs, v, nullptr)) Commit(c, path, vs);
  return true;
}

// gone: the file itself, or a directory with files of which content is known
void HandleGone(Core& c, const Job& j) {
  wstring key = Lower(j.path), prefix = key + L"\\";
  std::vector<wstring> paths;
  std::unordered_set<wstring> have;
  auto add = [&](const wstring& p) {
    if (have.insert(Lower(p)).second) paths.push_back(p);
  };
  if (c.seen.count(key) || c.tracked.count(key)) add(j.path);
  for (auto& [k, s] : c.seen)
    if (k.compare(0, prefix.size(), prefix) == 0) add(s.path);
  for (auto& [k, p] : c.tracked)
    if (k.compare(0, prefix.size(), prefix) == 0) add(p);
  if (paths.empty() && IsFile(IndexPath(j.path))) add(j.path);
  uint64_t now = WallMs();
  bool again = false;
  for (auto& p : paths) {
    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
    if (!RecordGone(c, p, now)) again = true;
  }
  if (again) Retry(c, j);
}

void HandleChanged(Core& c, const Job& j) {
  string bytes;
  Cur st = ReadCurrent(c, j.path, bytes);
  if (st == Cur::Skip) return;
  if (st == Cur::Absent) return HandleGone(c, j);
  string id = ContentId(bytes);
  wstring key = Lower(j.path);
  uint64_t now = WallMs();
  StoreLock lock;
  std::vector<Version> vs;
  if (!lock.ok() || ReadIndex(j.path, vs) == Idx::Bad) return Retry(c, j);
  auto s = c.seen.find(key);
  bool knew = !vs.empty() || s != c.seen.end();
  bool afterDelete = !vs.empty() && vs.back().src == "delete";
  bool recorded = LastIs(vs, id);  // already (by another window, or the same content again)
  bool dirty = false;
  // the content before this change, when it was seen here but never recorded (not as the version of that time,
  // nor later by another window)
  auto known = [&](const string& sid, uint64_t at) {
    const Version* then = nullptr;
    for (auto& v : vs) {
      if (v.time <= at) then = &v;
      else if (v.blob == sid && v.src != "delete") return true;
    }
    return then && then->blob == sid && then->src != "delete";
  };
  if (s != c.seen.end() && s->second.id != id && !known(s->second.id, s->second.time)) {
    Version b;
    b.time = std::min(s->second.time, now - 1);
    if (recorded) b.time = std::min(b.time, vs.back().time - 1);  // (before the change another window recorded)
    b.src = s->second.src;
    b.blob = s->second.id;
    dirty = Insert(c, vs, b, nullptr);  // (fails when its blob was pruned meanwhile: nothing to keep then)
  }
  if (recorded) {
    Version& l = vs.back();
    if (j.own && (l.src == "external" || l.src == "create") && l.time + 5000 >= now) {
      l.src = "save";  // another window was first to see this window's save
      dirty = true;
    }
    if (dirty) Commit(c, j.path, vs);
    c.seen[key] = {j.path, id, now, "opened"};
    return;
  }
  Version v;
  v.time = now;
  v.blob = id;
  v.src = j.own ? "save" : afterDelete || (!knew && CreatedRecently(j.path, j.time)) ? "create" : "external";
  if (Insert(c, vs, v, &bytes)) Commit(c, j.path, vs);
  c.seen[key] = {j.path, id, now, "opened"};
}

void HandleOpened(Core& c, const Job& j) {
  string bytes;
  if (ReadCurrent(c, j.path, bytes) != Cur::Text) return;
  string id = ContentId(bytes);
  wstring key = Lower(j.path);
  auto s = c.seen.find(key);
  if (s != c.seen.end() && s->second.id == id) return;
  std::vector<Version> vs;
  ReadIndex(j.path, vs);
  if (!LastIs(vs, id) && !EnsureBlob(id, bytes)) return;
  c.seen[key] = {j.path, id, WallMs(), "opened"};
}

void HandleSnapshot(Core& c, const Job& j) {
  bool ok = false;
  ScopeExit tell{[&] {
    if (j.done && ok) j.done->Set(true);
  }};
  if (j.bytes.size() > c.maxFile || !IsTextBytes(j.bytes)) {
    if (j.done) j.done->Set(false);
    return;
  }
  string id = ContentId(j.bytes);
  StoreLock lock;
  std::vector<Version> vs;
  if (!lock.ok() || ReadIndex(j.path, vs) == Idx::Bad) return Retry(c, j);  // (tells a failure once it gives up)
  ok = BlobExists(id) && LastIs(vs, id);  // already kept
  bool onDisk = j.src != "prerestore";  // (the editor's text before a restore is not what the file holds)
  // a version before a replace in files or a copy over the file is shown as such, also when its content is already the
  // latest version (as "创建" or "外部修改"): the point to go back to is the operation
  bool marks = j.src == "prereplace" || j.src == "precopy";
  if (!LastIs(vs, id) || (marks && vs.back().src != j.src)) {
    Version v;
    v.time = j.time;
    v.src = j.src;
    v.blob = id;
    ok = Insert(c, vs, v, &j.bytes) && Commit(c, j.path, vs);
  }
  if (j.done && !ok) j.done->Set(false);
  if (onDisk) c.seen[Lower(j.path)] = {j.path, id, j.time, "opened"};
}

void HandleBefore(Core& c, const Job& j) {
  if (j.bytes.size() > c.maxFile || !IsTextBytes(j.bytes)) return;
  string id = ContentId(j.bytes);
  uint64_t now = WallMs();
  StoreLock lock;
  std::vector<Version> vs;
  if (!lock.ok() || ReadIndex(j.path, vs) == Idx::Bad) return Retry(c, j);
  for (auto& v : vs)
    if (v.src != "delete" && v.blob == id) return;  // known
  Version v;
  v.blob = id;
  v.time = now;
  if (GetFileAttributesW(j.path.c_str()) == INVALID_FILE_ATTRIBUTES) {  // deleted: this is what it held
    if (!vs.empty() && vs.back().src == "delete") return;
    v.src = "delete";
  } else {
    // Kept only where its place in time is certain: the file has no history yet; or it goes right before a change
    // just recorded after a quiet time; or before a change not recorded yet of a file quiet for a while. (In a
    // series of quick changes it is some intermediate content this history missed: where it went is unknown.)
    v.src = "before";
    if (!vs.empty()) {
      Version& last = vs.back();
      size_t n = vs.size();
      bool quietBefore = n == 1 || vs[n - 2].time + kBeforeJoinMs < last.time;
      if (last.time + kBeforeJoinMs >= now) {
        if (!(last.src == "external" || last.src == "create") || !quietBefore) return;
        v.time = last.time - 1;  // the change was recorded first: this goes right before it
        if (last.src == "create") last.src = "external";
      } else {
        string cur;
        if (last.src != "delete" && ReadCurrent(c, j.path, cur) == Cur::Text && ContentId(cur) == last.blob) return;
      }
    }
  }
  if (Insert(c, vs, v, &j.bytes)) Commit(c, j.path, vs);
}

// Removes old versions (age, count per file, total size: oldest first) and the blobs nothing refers to.
wstring Prune(Core& c) {
  StoreLock lock;
  if (!lock.ok()) return L"error: store locked";
  uint64_t now = WallMs(), minTime = now > c.maxAge ? now - c.maxAge : 0;
  struct File {
    wstring path, index;
    std::vector<Version> vs;
    bool changed = false;
  };
  std::vector<File> files;
  std::unordered_set<string> was;  // blobs referred to before this prune: freed right away once nothing does
  int removed = 0, damaged = 0;
  bool unsure = false;  // an index could not be read: which blobs it refers to is not known, none is deleted
  ForEachFile(IndexDir(), [&](const WIN32_FIND_DATAW& fd) {
    wstring name = fd.cFileName;
    wstring full = PathJoin(IndexDir(), name);
    if (name.size() < 4 || !IEq(name.substr(name.size() - 4), L".tsv")) {
      if (now - FileTimeMs(fd.ftLastWriteTime) > 3600000) DeleteFileW(full.c_str());  // a temp file left by a crash
      return;
    }
    File f;
    f.index = full;
    string in;
    bool missing = false;
    if (!ReadStoreFile(full, in, 4 << 20, &missing)) {
      if (!missing) unsure = true, damaged++;
      return;
    }
    if (!ParseIndex(in, &f.path, f.vs)) {
      damaged++;
      return;
    }
    size_t n = f.vs.size();
    for (auto& v : f.vs) was.insert(v.blob);
    std::erase_if(f.vs, [&](const Version& v) { return v.time < minTime; });
    if ((int)f.vs.size() > c.maxVersions) f.vs.erase(f.vs.begin(), f.vs.end() - c.maxVersions);
    f.changed = f.vs.size() != n;
    removed += (int)(n - f.vs.size());
    files.push_back(std::move(f));
  });
  if (!unsure) {  // (else kept for the next prune)
    string dropped;
    if (ReadStoreFile(DroppedPath(), dropped, 16 << 20))
      for (auto line : linediff::SplitLines(dropped))
        if (ValidId(string(line))) was.insert(string(line));
    DeleteFileW(DroppedPath().c_str());
  }
  // sizes of the blobs still referred to
  std::unordered_map<string, std::pair<uint64_t, int>> blobs;  // id -> size, references
  for (auto& f : files)
    for (auto& v : f.vs) {
      auto& b = blobs[v.blob];
      if (!b.second++) b.first = FileSize(BlobPath(v.blob));
    }
  uint64_t total = 0;
  for (auto& [id, b] : blobs) total += b.first;
  if (total > c.maxTotal) {  // the oldest versions go first, down to 90% of the limit
    struct Ref {
      uint64_t time;
      size_t file;
    };
    std::vector<Ref> all;
    for (size_t i = 0; i < files.size(); i++)
      for (auto& v : files[i].vs) all.push_back({v.time, i});
    std::sort(all.begin(), all.end(), [](const Ref& a, const Ref& b) { return a.time < b.time; });
    uint64_t target = c.maxTotal / 10 * 9;
    for (auto& r : all) {
      if (total <= target) break;
      File& f = files[r.file];
      auto it = std::find_if(f.vs.begin(), f.vs.end(), [&](const Version& v) { return v.time == r.time; });
      if (it == f.vs.end()) continue;
      auto& b = blobs[it->blob];
      if (--b.second == 0) total -= b.first;
      f.vs.erase(it);
      f.changed = true;
      removed++;
    }
  }
  int filesLeft = 0, versions = 0;
  for (auto& f : files) {
    if (f.changed) {
      if (f.vs.empty()) DeleteFileW(f.index.c_str());
      else ReplaceWhole(f.index, FormatIndex(f.path, f.vs));
      if (f.vs.empty()) c.tracked.erase(Lower(f.path));
    }
    if (!f.vs.empty()) filesLeft++, versions += (int)f.vs.size();
  }
  // blobs nothing refers to (open-time baselines of this or another window stay for a day)
  std::unordered_set<string> live;
  for (auto& f : files)
    for (auto& v : f.vs) live.insert(v.blob);
  for (auto& [k, s] : c.seen) live.insert(s.id);
  int blobCount = 0, freed = 0;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(PathJoin(BlobDir(), L"*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      wstring sub = fd.cFileName;
      if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || sub == L"." || sub == L"..") continue;
      wstring dir = PathJoin(BlobDir(), sub);
      bool any = false;
      ForEachFile(dir, [&](const WIN32_FIND_DATAW& b) {
        string id = Narrow(b.cFileName);
        uint64_t age = now - std::min(now, FileTimeMs(b.ftLastWriteTime));
        bool tmp = id.size() > 4 && id.compare(id.size() - 4, 4, ".tmp") == 0;
        bool dropped = !tmp && !unsure && was.count(id) && !live.count(id);
        if ((tmp && age > 3600000) || dropped || (!tmp && !unsure && !live.count(id) && age > kBlobGraceMs)) {
          if (DeleteFileW(PathJoin(dir, b.cFileName).c_str())) {
            freed++;
            return;
          }
        }
        any = true;
        if (!tmp) blobCount++;
      });
      if (!any) RemoveDirectoryW(dir.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  return Format(L"files=%d versions=%d removedVersions=%d blobs=%d removedBlobs=%d bytes=%llu damaged=%d", filesLeft,
                versions, removed, blobCount, freed, (unsigned long long)total, damaged);
}

// the files of the folder that have a history (a deleted directory's files are found through it)
void LoadTracked(Core& c) {
  wstring prefix = Lower(c.root) + L"\\";
  ForEachFile(IndexDir(), [&](const WIN32_FIND_DATAW& fd) {
    string in;
    wstring path;
    std::vector<Version> vs;
    if (ReadStoreFile(PathJoin(IndexDir(), fd.cFileName), in, 4 << 20) && ParseIndex(in, &path, vs) &&
        Lower(path).compare(0, prefix.size(), prefix) == 0)
      c.tracked[Lower(path)] = path;
  });
}

// Changes of other programs to files git ignores (build output) are not kept; only files without a history need
// the check.
void FilterIgnored(Core& c, std::vector<Job>& jobs) {
  std::unordered_map<wstring, std::vector<size_t>> byTop;
  for (size_t i = 0; i < jobs.size(); i++) {
    Job& j = jobs[i];
    if (j.kind != kChanged || j.own || j.top.empty()) continue;
    wstring key = Lower(j.path);
    if (c.seen.count(key) || c.tracked.count(key) || j.path.find(L'\n') != wstring::npos) continue;
    byTop[j.top].push_back(i);
  }
  std::vector<bool> drop(jobs.size(), false);
  for (auto& [top, idx] : byTop) {
    string input;
    for (size_t i : idx) {
      wstring rel = PathRel(jobs[i].path, top);
      std::replace(rel.begin(), rel.end(), L'\\', L'/');
      input += Narrow(rel);
      input.push_back('\0');
    }
    ProcResult r = Git(top, L"check-ignore -z --stdin", &input);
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
  int dropped = 0;
  for (size_t i = 0; i < jobs.size(); i++)
    if (!drop[i]) kept.push_back(std::move(jobs[i]));
    else dropped++;
  jobs = std::move(kept);
  c.outstanding -= dropped;
}

void Process(Core& c, const Job& j) {
  try {
    switch (j.kind) {
      case kChanged: HandleChanged(c, j); break;
      case kOpened: HandleOpened(c, j); break;
      case kSnapshot: HandleSnapshot(c, j); break;
      case kBefore: HandleBefore(c, j); break;
      case kPrune: {
        wstring s = Prune(c);
        std::lock_guard lk(c.qmu);
        c.lastPrune = s;
        break;
      }
    }
  } catch (const std::bad_alloc&) {
    if (j.done) j.done->Put(-2);
    else if (j.kind != kPrune) job::Try([&] { Retry(c, j); });
  } catch (...) {
    if (j.done) j.done->Set(false);
  }
}

// Jobs that are dropped: whoever waits for one is told that nothing was kept.
void Dropped(std::vector<Job>& jobs) {
  for (auto& j : jobs)
    if (j.done) j.done->Put(-2);  // (no more than once: a job that was done has said so)
}

// (UI thread) No memory for the worker: nothing is kept, and nobody waits for it.
void Lost(const std::shared_ptr<Core>& c) {
  std::lock_guard lk(c->qmu);
  c->quit = true;
  for (auto& j : c->q)
    if (j.done) j.done->Put(-2);
  c->q.clear();
  c->outstanding = 0;
}

void Run(std::shared_ptr<Core> c) {
  job::Try([&] { LoadTracked(*c); });
  // Changes by other programs wait kSettleMs (the window that saved a file records it first, as "保存"); everything
  // else (own saves, snapshots) is done as it comes, also while those wait.
  std::vector<Job> settling;  // (one per file: the change is read from disk when it is recorded)
  auto round = [&] {  // false: over
    std::vector<Job> jobs;
    job::OnThrow lost([&] { Dropped(jobs); });
    bool prune = false, done = false;
    {
      std::unique_lock lk(c->qmu);
      auto ready = [&] { return c->quit || c->closing || !c->q.empty() || (c->hurry && !settling.empty()); };
      uint64_t now = WallMs(), wake = UINT64_MAX;
      for (auto& j : settling) wake = std::min(wake, j.time + kSettleMs);
      for (auto& r : c->retry) wake = std::min(wake, r.first);
      bool idle = settling.empty() && c->retry.empty();
      if (c->pruneAt && idle) wake = std::min(wake, c->pruneAt);  // (it waits for them: no busy loop)
      if (wake == UINT64_MAX) c->cv.wait(lk, ready);
      else if (now < wake) c->cv.wait_for(lk, std::chrono::milliseconds(wake - now), ready);
      if (c->quit) return false;
      jobs.assign(std::make_move_iterator(c->q.begin()), std::make_move_iterator(c->q.end()));
      c->q.clear();
      done = c->closing && jobs.empty() && idle;
      if (jobs.empty() && idle && c->pruneAt && WallMs() >= c->pruneAt) prune = true, c->pruneAt = 0;
    }
    if (done) return false;
    if (prune) {
      Process(*c, {kPrune});
      return true;
    }
    FilterIgnored(*c, jobs);
    for (auto& j : jobs) {
      if (j.kind == kChanged && !j.own) {
        auto same = std::find_if(settling.begin(), settling.end(), [&](const Job& s) { return IEq(s.path, j.path); });
        if (same == settling.end()) settling.push_back(std::move(j));
        else c->outstanding--;  // (the first one's time stays: "created a moment ago" is judged by it)
        continue;
      }
      Process(*c, j);
      c->outstanding--;
    }
    uint64_t now = WallMs();
    bool all = c->hurry || c->closing;
    for (size_t i = 0; i < settling.size();) {
      Job& s = settling[i];
      if (!all && now >= s.time + kSettleMs && s.postponed < 10 && LastWriteMs(s.path) + 300 > now) {
        s.time = now;  // still being written (e.g. emptied, then filled): wait again, not to keep a half-written state
        s.postponed++;
      }
      if (!all && now < s.time + kSettleMs) {
        i++;
        continue;
      }
      Job j = std::move(settling[i]);
      settling.erase(settling.begin() + i);
      Process(*c, j);
      c->outstanding--;
    }
    if (!c->retry.empty()) {
      std::vector<Job> due;
      for (size_t i = 0; i < c->retry.size();) {
        if (!all && now < c->retry[i].first) {
          i++;
          continue;
        }
        due.push_back(std::move(c->retry[i].second));
        c->retry.erase(c->retry.begin() + i);
      }
      for (auto& j : due) {
        Process(*c, j);  // (may be queued again)
        c->outstanding--;
      }
    }
    if (c->recorded >= kPruneAfter || c->recordedBytes >= c->maxTotal / 8) {  // (count, or size: a few large files)
      c->recorded = 0;
      c->recordedBytes = 0;
      Process(*c, {kPrune});
    }
    return true;
  };
  for (;;) {
    bool on = true;
    if (!job::Try([&] { on = round(); })) {  // (what it had taken is dropped)
      std::lock_guard lk(c->qmu);
      c->outstanding = (int)(c->q.size() + settling.size() + c->retry.size());
      if (c->quit) return;
      if (c->closing) Sleep(50);
    }
    if (!on) return;
  }
}

bool Push(Job j) {
  auto c = Current();
  if (!c || (j.kind != kPrune && Excluded(*c, j.path, j.anyPath))) return false;
  if (!j.time) j.time = WallMs();
  {
    std::lock_guard lk(c->qmu);
    if (c->quit || c->closing) return false;
    c->q.push_back(std::move(j));
    c->outstanding++;
  }
  c->cv.notify_all();
  return true;
}

bool WaitIdle(const std::shared_ptr<Core>& c, int timeoutMs) {
  if (!c) return true;
  uint64_t end = GetTickCount64() + timeoutMs;
  while (c->outstanding > 0 && GetTickCount64() < end) Sleep(10);
  return c->outstanding <= 0;
}
}  // namespace

const wchar_t* SourceLabel(const string& s) {
  if (s == "save") return L"保存";
  if (s == "opened") return L"打开时";
  if (s == "before") return L"修改前";
  if (s == "external") return L"外部修改";
  if (s == "create") return L"创建";
  if (s == "delete") return L"删除";
  if (s == "restore") return L"恢复";
  if (s == "prerestore") return L"还原前";
  if (s == "prediscard") return L"放弃更改前";
  if (s == "prerevert") return L"撤销审阅前";
  if (s == "prereplace") return L"替换前";
  if (s == "precopy") return L"覆盖前";
  return L"版本";
}

bool Enabled() { return settings::GetBool(L"history", L"enabled", true); }

void Close() {
  std::shared_ptr<Core> c;
  {
    std::lock_guard lk(gmu);
    c.swap(g);
  }
  if (!c) return;
  {
    std::lock_guard lk(c->qmu);
    c->closing = true;
    c->hurry = true;
  }
  c->cv.notify_all();  // the worker writes what is queued, then ends (it holds its own reference)
}

void Open(const wstring& root) {
  Close();
  if (root.empty() || !Enabled()) return;
  auto c = std::make_shared<Core>();
  c->root = root;
  c->maxFile = (uint64_t)std::clamp(settings::GetInt(L"history", L"maxFileKB", 4096), 1, 65536) * 1024;
  c->maxVersions = std::clamp(settings::GetInt(L"history", L"maxVersions", 50), 1, 10000);
  c->maxAge = (uint64_t)std::clamp(settings::GetInt(L"history", L"maxDays", 30), 1, 36500) * kDayMs;
  c->maxTotal = (uint64_t)std::clamp(settings::GetInt(L"history", L"maxMB", 256), 1, 1 << 20) << 20;
  c->pruneAt = WallMs() + 8000;
  SHCreateDirectoryExW(nullptr, IndexDir().c_str(), nullptr);
  SHCreateDirectoryExW(nullptr, BlobDir().c_str(), nullptr);
  {
    std::lock_guard lk(gmu);
    g = c;
  }
  StartJob([c] { Run(c); }, [c] { Lost(c); });
}

void SetEnabled(bool on) {
  settings::SetBool(L"history", L"enabled", on);
  if (!on) Close();
  else if (g_wb && !g_wb->root.empty()) Open(g_wb->root);
}

void Drain(int timeoutMs) {
  auto c = Current();
  if (!c) return;
  c->hurry = true;
  c->cv.notify_all();
  WaitIdle(c, timeoutMs);
}

void FileChanged(const wstring& path, const wstring& top, bool own) {
  Job j{kChanged, path, top, own};
  Push(std::move(j));
}

void FileOpened(const wstring& path) { Push({kOpened, path}); }

void Saved(const wstring& path) { Push({kChanged, path, L"", true}); }

void Snapshot(const wstring& path, const string& bytes, const char* src) {
  Job j{kSnapshot, path};
  j.bytes = bytes;
  j.src = src;
  Push(std::move(j));
}

void SnapshotDisk(const wstring& path, const char* src) {
  auto c = Current();
  if (!c || Excluded(*c, path)) return;
  string bytes;
  if (ReadCurrent(*c, path, bytes) == Cur::Text) Snapshot(path, bytes, src);
}

bool Keep(const wstring& path, const char* src) {
  auto c = Current();
  if (!c || Excluded(*c, path, true)) return false;
  Job j{kSnapshot, path};
  if (ReadCurrent(*c, path, j.bytes) != Cur::Text) return false;
  j.src = src;
  j.anyPath = true;
  auto done = std::make_shared<Done>();
  j.done = done;
  if (!Push(std::move(j))) {
    std::lock_guard lk(c->qmu);
    if (c->quit) throw std::bad_alloc();  // (its worker never got to run: Lost)
    return false;
  }
  // until it is written (a moment; the store may be held by another window for a few seconds): only then can what
  // the file holds be overwritten
  std::unique_lock lk(done->m);
  const bool over = done->cv.wait_for(lk, std::chrono::seconds(10), [&] { return done->state != 0; });
  if (over && done->state == -2) throw std::bad_alloc();
  return over && done->state > 0;
}

void Before(const wstring& path, const string& bytes) {
  Job j{kBefore, path};
  j.bytes = bytes;
  Push(std::move(j));
}

std::vector<Version> Versions(const wstring& path) {
  std::vector<Version> vs;
  ReadIndex(path, vs);
  return vs;
}

bool LoadBlob(const string& id, string& bytes) {
  bytes.clear();
  if (!ValidId(id) || !ReadStoreFile(BlobPath(id), bytes)) return false;
  if (ContentId(bytes) != id) {  // damaged (a crash while it was written): as good as missing
    bytes.clear();
    return false;
  }
  return true;
}

std::vector<Deleted> DeletedUnder(const wstring& dir) {
  std::vector<Deleted> out;
  wstring prefix = Lower(dir) + L"\\";
  ForEachFile(IndexDir(), [&](const WIN32_FIND_DATAW& fd) {
    string in;
    wstring path;
    std::vector<Version> vs;
    if (!ReadStoreFile(PathJoin(IndexDir(), fd.cFileName), in, 4 << 20) || !ParseIndex(in, &path, vs) || vs.empty())
      return;
    // (its last event a deletion, or gone while no window watched it: its last recorded content)
    if (Lower(path).compare(0, prefix.size(), prefix) != 0) return;
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    out.push_back({path, vs.back()});
  });
  std::sort(out.begin(), out.end(), [](const Deleted& a, const Deleted& b) { return a.last.time > b.last.time; });
  return out;
}

// ================================================================ UI
namespace {
const int kOwnerTag = 0;
const void* const kTimelineOwner = &kOwnerTag;
const void* const kDeletedOwner = &kTimelineOwner;
struct Shown {
  wstring path;
  std::vector<Version> vs;  // newest first, as listed
} shown;

wstring ShownPath(const wstring& p) {
  wstring r = g_wb && !g_wb->root.empty() && PathUnder(p, g_wb->root) ? PathRel(p, g_wb->root) : p;
  std::replace(r.begin(), r.end(), L'\\', L'/');
  return r;
}

SYSTEMTIME Local(uint64_t ms) {
  uint64_t t = ms * 10000;
  FILETIME ft{(DWORD)t, (DWORD)(t >> 32)}, lft;
  SYSTEMTIME st;
  FileTimeToLocalFileTime(&ft, &lft);
  FileTimeToSystemTime(&lft, &st);
  return st;
}

// "今天" / "昨天" / "12-03" / "2025-12-03"
wstring DayText(uint64_t ms) {
  SYSTEMTIME st = Local(ms), now;
  GetLocalTime(&now);
  auto day = [](const SYSTEMTIME& s) {
    FILETIME f;
    SYSTEMTIME d = s;
    d.wHour = d.wMinute = d.wSecond = d.wMilliseconds = 0;
    SystemTimeToFileTime(&d, &f);
    return (((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime) / (10000ull * kDayMs);
  };
  int64_t ago = (int64_t)day(now) - (int64_t)day(st);
  if (ago == 0) return L"今天";
  if (ago == 1) return L"昨天";
  if (st.wYear == now.wYear) return Format(L"%02d-%02d", st.wMonth, st.wDay);
  return Format(L"%d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
}

wstring ClockText(uint64_t ms, bool seconds) {
  SYSTEMTIME st = Local(ms);
  return seconds ? Format(L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond) : Format(L"%02d:%02d", st.wHour, st.wMinute);
}

// "14:32" today, else "12-03 14:32" (compare titles)
wstring ShortTime(uint64_t ms, bool seconds = false) {
  wstring d = DayText(ms);
  return d == L"今天" ? ClockText(ms, seconds) : d + L" " + ClockText(ms, seconds);
}

wstring WhenText(uint64_t ms, bool seconds = false) { return DayText(ms) + L" " + ClockText(ms, seconds); }

// Another version of the file is from the same minute: times are shown with seconds.
bool SharesMinute(const wstring& path, uint64_t t) {
  int n = 0;
  for (auto& v : Versions(path)) n += v.time / 60000 == t / 60000;
  return n > 1;
}

wstring DeltaText(const Version& v) {
  if (v.src == "delete") return Format(L"−%d", v.removed);
  return Format(L"+%d −%d", v.added, v.removed);
}

bool VersionText(const Version& v, string& utf8) {
  string raw;
  if (!LoadBlob(v.blob, raw)) {
    if (g_wb) g_wb->Notify(L"找不到这个版本的内容（可能已被清理）。", 2);
    return false;
  }
  if (!DecodeText(raw, utf8)) {
    if (g_wb) g_wb->Notify(L"这个版本不是文本内容，无法显示。", 1);
    return false;
  }
  return true;
}

// The file's text now: the editor's (with unsaved edits) when it is open, else the disk's ("" when gone).
bool CurrentText(const std::weak_ptr<Doc>& weak, const wstring& path, string& out) {
  out.clear();
  DocPtr d = weak.lock();
  if (d && d->kind == DocKind::Text && d->sdoc) return out = DocText(d.get()), true;
  if (!IsFile(path)) return true;
  string raw;
  return ReadAll(path, raw, 64 << 20) && DecodeText(raw, out);
}

bool FindVersion(const wstring& path, uint64_t time, Version& v, Version* prev = nullptr, bool* hasPrev = nullptr) {
  auto vs = Versions(path);
  for (size_t i = 0; i < vs.size(); i++) {
    if (vs[i].time != time) continue;
    v = vs[i];
    if (hasPrev) *hasPrev = i > 0;
    if (prev && i > 0) *prev = vs[i - 1];
    return true;
  }
  if (g_wb) g_wb->Notify(L"这个版本已不在本地历史中。", 1);
  return false;
}

// The file's disk work for a command run on the UI thread: on a network path on a worker (done comes when it is
// done; true: not within 150 ms, said in the status bar), else right here.
bool OffUI(const wstring& path, std::function<void()> work, std::function<void()> done, NoMem failed) {
  if (!IsNetworkPath(path)) {
    work();
    done();
    return false;
  }
  bool late = RunSoon([path, work = std::move(work)] {
    netio::TestDelay(path);
    work();
  }, std::move(done), std::move(failed), 150);
  if (late && g_wb) g_wb->Notify(L"正在读取网络位置上的 " + PathName(path) + L"…");
  return late;
}

void CompareCurrentWith(const wstring& path, const Version& v, const string& left, const string& right, bool gone);

void CompareCurrent(const wstring path, const Version v) {  // (copies: a modal dialog may run remote calls that change `shown`)
  string left;
  if (!VersionText(v, left)) return;
  DocPtr d = g_wb->FindDoc(path);
  if (d && d->kind == DocKind::Text && d->sdoc) return CompareCurrentWith(path, v, left, DocText(d.get()), false);
  // the disk's: read off the UI thread for a file on a network path
  struct R {
    string text;
    bool ok = false, gone = false;
  };
  auto r = std::make_shared<R>();
  OffUI(path, [r, path] {
    r->ok = CurrentText({}, path, r->text);
    r->gone = r->ok && !IsFile(path);
  }, [r, path, v, left] {
    if (!r->ok) return g_wb->Notify(L"无法读取文件: " + path, 2);
    CompareCurrentWith(path, v, left, r->text, r->gone);
  }, NoMemResult([r] { r->ok = false; }));
}

void CompareCurrentWith(const wstring& path, const Version& v, const string& left, const string& right, bool gone) {
  DocPtr d = g_wb->FindDoc(path);
  std::weak_ptr<Doc> weak = d;
  auto load = [weak, path, left](string& l, string& r) {
    l = left;
    return CurrentText(weak, path, r);
  };
  string l = left, r = right;
  gone = gone && !d;
  bool sec = SharesMinute(path, v.time);
  wstring when = WhenText(v.time, sec) + L" · " + (v.src == "delete" ? L"删除前的内容" : SourceLabel(v.src));
  DocPtr c = g_wb->OpenCompare(PathName(path) + L" (" + ShortTime(v.time, sec) + L" ↔ 当前)", l, r, when,
                               d && d->dirty ? L"当前 (编辑器中未保存的内容)" : gone ? L"当前 (已删除)" : L"当前",
                               Format(L"lh:cur:%llu:", (unsigned long long)v.time) + Lower(path), path);
  c->diffReload = load;
  if (IsNetworkPath(path))  // the file on disk (not open in the editor) is read again on a worker
    c->diffReloadOff = [weak, path, left]() -> Workbench::DiffRead {
      DocPtr d = weak.lock();
      if (d && d->kind == DocKind::Text && d->sdoc) return nullptr;  // (the buffer: right here)
      return [path, left](string& l, string& r) {
        l = left;
        netio::TestDelay(path);
        return CurrentText({}, path, r);
      };
    };
  if (d) {
    c->diffSource = d;
    c->diffSourceStamp = d->version * 2 + (d->dirty ? 1 : 0);
    g_wb->WatchBufferCompares();
  }
}

void ComparePrevious(const wstring path, const Version v) {
  Version prev;
  bool hasPrev = false;
  Version cur;
  if (!FindVersion(path, v.time, cur, &prev, &hasPrev)) return;
  // a deletion: what the file held against nothing
  string l, r;
  wstring ll, rl, title;
  bool sec = SharesMinute(path, v.time) || (hasPrev && SharesMinute(path, prev.time));
  if (v.src == "delete") {
    if (!VersionText(v, l)) return;
    ll = WhenText(v.time, sec) + L" · 删除前的内容";
    rl = WhenText(v.time, sec) + L" · 删除";
    title = PathName(path) + L" (" + ShortTime(v.time) + L" 删除)";
  } else {
    if (!VersionText(v, r)) return;
    if (hasPrev && prev.src != "delete" && !VersionText(prev, l)) return;
    ll = !hasPrev ? wstring(L"之前没有记录")
                  : WhenText(prev.time, sec) + L" · " + SourceLabel(prev.src);
    rl = WhenText(v.time, sec) + L" · " + SourceLabel(v.src);
    title = PathName(path) + L" (" + (hasPrev ? ShortTime(prev.time, sec) : wstring(L"无")) + L" ↔ " + ShortTime(v.time, sec) + L")";
  }
  g_wb->OpenCompare(title, l, r, ll, rl, Format(L"lh:prev:%llu:", (unsigned long long)v.time) + Lower(path), path);
}

// Writes a deleted file back (after asking; never over a file that exists).
void RestoreDeletedFile(const wstring path, const Version v) {
  auto raw = std::make_shared<string>();
  if (!LoadBlob(v.blob, *raw)) return g_wb->Notify(L"找不到这个版本的内容（可能已被清理）。", 2);
  auto exists = std::make_shared<bool>(false);
  OffUI(path, [path, exists] { *exists = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }, [path, v, raw, exists] {
    if (*exists) {
      g_wb->Notify(L"\"" + PathName(path) + L"\" 已存在，没有覆盖它。下面是该版本与当前文件的比较。", 1);
      return CompareCurrent(path, v);
    }
    wstring q = L"恢复已删除的文件？\n\n" + path + L"\n\n将按 " + WhenText(v.time) + L" 记录的内容（" +
                FormatSize(raw->size()) + L"）重新创建这个文件。";
    if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
    struct W {
      bool ok = false;
      DWORD e = 0;
    };
    auto w = std::make_shared<W>();
    OffUI(path, [path, raw, w] {
      SHCreateDirectoryExW(nullptr, PathParent(path).c_str(), nullptr);
      wstring tmp = UniqueTemp(path);
      w->ok = WriteTemp(tmp, *raw, true);
      if (w->ok && !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) {  // (no replacing: never overwrites)
        w->e = GetLastError();
        DeleteFileW(tmp.c_str());
      }
    }, [path, v, raw, w] {
      if (w->e)
        return g_wb->Notify(w->e == ERROR_ALREADY_EXISTS || w->e == ERROR_FILE_EXISTS
                                ? L"\"" + PathName(path) + L"\" 刚刚被创建，没有覆盖它。"
                                : L"无法创建 " + path + L": " + LastErrorText(w->e),
                            2);
      if (!w->ok) return g_wb->Notify(L"无法写入 " + path, 2);
      Snapshot(path, *raw, "restore");
      g_wb->OpenFile(path);
      g_wb->Notify(L"已恢复 " + ShownPath(path) + L"（" + WhenText(v.time) + L" 的内容）。");
    }, kNoMemDone);
  }, [] { TellNoMemory(L"没有恢复文件"); });
}

// The version's text into the open editor as one undoable edit (the tab becomes modified; its encoding and line
// endings stay).
void ApplyToEditor(const DocPtr& d, const string& text, const Version& v, int tries = 0) {
  if (!d || !g_wb) return;
  if ((d->loading || !d->sdoc) && d->kind == DocKind::Text) {
    // (a file on a network path being opened: waited for as long as that takes; closed meanwhile: not restored)
    if (tries > 200 && !netio::Opening(d.get())) return g_wb->Notify(L"文件仍在加载，未还原。", 1);
    std::weak_ptr<Doc> weak = d;
    StartJob([weak, text, v, tries] {
      Sleep(50);
      RunOnUI([weak, text, v, tries] { ApplyToEditor(weak.lock(), text, v, tries + 1); });
    }, [] { TellNoMemory(L"没有还原"); });
    return;
  }
  if (d->kind != DocKind::Text || d->binary || !d->sdoc)
    return g_wb->Notify(L"\"" + d->title + L"\" 没有以文本方式打开，无法还原到编辑器。", 1);
  EditorGroup* g = nullptr;
  for (int i = 0; i < g_wb->GroupCount() && !g; i++)
    if (g_wb->Group(i)->Current() == d.get()) g = g_wb->Group(i);
  if (!g) {
    g_wb->OpenFile(d->path);
    g = g_wb->ActiveGroup();
  }
  if (!g || g->Attached() != d.get()) return g_wb->Notify(L"无法在编辑器中显示 \"" + d->title + L"\"。", 2);
  Sci& s = g->sci;
  if (s(SCI_GETREADONLY) || d->readOnly) return g_wb->Notify(L"\"" + d->title + L"\" 是只读的，无法还原。", 1);
  string target = ToEol(text, d->fmt.eol);
  string cur = DocText(d.get());
  if (cur == target) return g_wb->Notify(L"编辑器中的内容已与这个版本相同。");
  if (d->dirty) Snapshot(d->path, FromUtf8(cur, d->fmt), "prerestore");  // the unsaved text is kept too
  // only the part that differs is replaced (the caret, folds and markers elsewhere stay)
  size_t pre = 0, n = std::min(cur.size(), target.size());
  while (pre < n && cur[pre] == target[pre]) pre++;
  while (pre > 0 && ((unsigned char)cur[pre] & 0xC0) == 0x80) pre--;  // (not inside a character)
  if (pre > 0 && pre < cur.size() && cur[pre - 1] == '\r' && cur[pre] == '\n') pre--;
  size_t suf = 0, m = n - pre;
  while (suf < m && cur[cur.size() - 1 - suf] == target[target.size() - 1 - suf]) suf++;
  while (suf > 0 && ((unsigned char)cur[cur.size() - suf] & 0xC0) == 0x80) suf--;
  if (suf > 0 && cur.size() - suf > 0 && cur[cur.size() - suf] == '\n' && cur[cur.size() - suf - 1] == '\r') suf--;
  s(SCI_BEGINUNDOACTION);
  s(SCI_SETTARGETRANGE, (uptr_t)pre, (sptr_t)(cur.size() - suf));
  s(SCI_REPLACETARGET, (uptr_t)(target.size() - suf - pre), (sptr_t)(target.data() + pre));
  s(SCI_ENDUNDOACTION);
  int line = (int)s(SCI_LINEFROMPOSITION, (uptr_t)pre);
  g->GotoLine(line + 1, -1, 0, true);
  g_wb->Notify(L"已把 \"" + d->title + L"\" 还原为 " + WhenText(v.time, SharesMinute(d->path, v.time)) + L" 的版本（尚未保存，Ctrl+Z 可撤销）。");
}

void RestoreVersion(const wstring path, const Version v) {
  string text;
  if (!VersionText(v, text)) return;
  DocPtr d = g_wb->FindDoc(path);
  if (d) return ApplyToEditor(d, text, v);
  auto exists = std::make_shared<bool>(false);
  OffUI(path, [path, exists] { *exists = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }, [path, v, text, exists] {
    if (!*exists) return RestoreDeletedFile(path, v);
    if (!g_wb->OpenFile(path)) return;
    ApplyToEditor(g_wb->FindDoc(path), text, v);
  }, [] { TellNoMemory(L"没有还原"); });
}

// key "lh:<cur|prev>:<time>:<lower-case path>"
bool ParseKey(const wstring& key, wstring& mode, uint64_t& time, wstring& path) {
  if (key.rfind(L"lh:", 0) != 0) return false;
  size_t a = key.find(L':', 3), b = a == wstring::npos ? a : key.find(L':', a + 1);
  if (b == wstring::npos) return false;
  mode = key.substr(3, a - 3);
  time = _wcstoui64(key.substr(a + 1, b - a - 1).c_str(), nullptr, 10);
  path = key.substr(b + 1);
  return time && !path.empty();
}

void OpenPopup(std::vector<PopupItem> items, const wstring& placeholder, const void* owner) {
  RECT rc;
  GetClientRect(g_mainHwnd, &rc);
  auto& p = PopupList::Get();
  float w = std::min(600.f, rc.right * 96.f / p.dpi - 40);
  int x = (int)((rc.right - w * p.dpi / 96.f) / 2);
  p.Open(std::move(items), 0, placeholder, x, (int)(6 * p.dpi / 96.f), w, owner, 1);
}

std::vector<PopupItem> DeletedItems(const std::vector<Deleted>& list) {
  std::vector<PopupItem> items;
  for (auto& e : list) {
    PopupItem it;
    it.label = PathName(e.path);
    wstring dir = ShownPath(PathParent(e.path));
    it.desc = g_wb && IEq(PathParent(e.path), g_wb->root) ? L"" : dir;
    it.detail = (e.last.src == "delete" ? L"删除于 " : L"最后记录于 ") + WhenText(e.last.time);
    it.icon = ic::Trash;
    it.iconColor = g_theme.gitDeleted;
    it.colored = true;
    wstring path = e.path;
    Version v = e.last;
    it.accept = [path, v] { RestoreDeletedFile(path, v); };
    items.push_back(std::move(it));
  }
  return items;
}

void ShowDeletedList(const wstring& dir, const std::vector<Deleted>& list) {
  if (!g_wb) return;
  if (list.empty()) {
    g_wb->Notify(IEq(dir, g_wb->root) ? L"本地历史中没有这个文件夹里已删除的文件。"
                                      : L"本地历史中没有 \"" + ShownPath(dir) + L"\" 里已删除的文件。");
    return;
  }
  OpenPopup(DeletedItems(list), Format(L"已删除的文件 (%d) — 输入以筛选，Enter 恢复", (int)list.size()), kDeletedOwner);
}
}  // namespace

wstring ActivePath() {
  if (!g_wb) return L"";
  Doc* d = g_wb->ActiveDoc();
  if (!d) return L"";
  if (d->kind == DocKind::Diff) return d->diffPath;
  if (d->kind == DocKind::Preview) {
    DocPtr s = d->source.lock();
    return s ? s->path : L"";
  }
  return d->path;
}

static void ShowTimelineWith(const wstring& path, const std::vector<Version>& vs, bool exists, const string& curId);

void ShowTimeline(const wstring& path) {
  if (!g_wb) return;
  if (path.empty()) return g_wb->Notify(L"请先打开一个文件。");
  if (!Enabled()) return g_wb->Notify(L"本地历史已关闭。可在设置中打开“本地历史”。", 1);
  auto vs = Versions(path);
  if (vs.empty()) {
    bool inside = !g_wb->root.empty() && PathUnder(path, g_wb->root);
    return g_wb->Notify(inside ? L"\"" + PathName(path) + L"\" 还没有本地历史：在这里保存它、或其他程序修改它之后，会记下各个版本。"
                               : L"\"" + PathName(path) + L"\" 没有本地历史：只记录已打开的文件夹中的文件。");
  }
  std::reverse(vs.begin(), vs.end());
  // which version the file holds now (read off the UI thread for a file on a network path)
  struct Now {
    bool exists = false;
    string id;
  };
  auto now = std::make_shared<Now>();
  OffUI(path, [path, now] {
    string cur;
    now->exists = IsFile(path);
    if (now->exists && FileSize(path) <= (64u << 20) && ReadAll(path, cur, 64 << 20)) now->id = ContentId(cur);
  }, [path, vs, now] { ShowTimelineWith(path, vs, now->exists, now->id); }, [] { TellNoMemory(L"无法显示本地历史"); });
}

static void ShowTimelineWith(const wstring& path, const std::vector<Version>& vs, bool exists, const string& curId) {
  shown = {path, vs};
  DocPtr d = g_wb->FindDoc(path);
  std::vector<PopupItem> items;
  for (size_t i = 0; i < vs.size(); i++) {
    const Version& v = vs[i];
    uint64_t minute = v.time / 60000;
    bool seconds = (i > 0 && vs[i - 1].time / 60000 == minute) || (i + 1 < vs.size() && vs[i + 1].time / 60000 == minute);
    PopupItem it;
    it.label = WhenText(v.time, seconds) + L" · " + SourceLabel(v.src);
    it.detail = DeltaText(v);
    bool same = v.src != "delete" && v.blob == curId;
    if (same && (i == 0 || vs[i - 1].blob != curId || vs[i - 1].src == "delete")) {
      it.current = true;
      it.desc = d && d->dirty ? L"磁盘上的内容" : L"当前内容";
    }
    it.icon = v.src == "save" ? ic::Save : v.src == "delete" ? ic::Trash : v.src == "create" ? ic::NewFile
            : v.src == "external" ? ic::Edit : v.src == "restore" ? ic::History : ic::File;
    it.colored = v.src == "delete" || v.src == "create" || v.src == "external";
    it.iconColor = v.src == "delete" ? g_theme.gitDeleted : v.src == "create" ? g_theme.gitAdded : g_theme.gitModified;
    it.accept = [path, v] {
      if (GetKeyState(VK_SHIFT) < 0) ComparePrevious(path, v);
      else CompareCurrent(path, v);
    };
    items.push_back(std::move(it));
  }
  wstring ph = Format(L"%s 的本地历史 (%d) — Enter 与当前比较，Shift+Enter 与上一版本比较", PathName(path).c_str(),
                      (int)vs.size());
  if (!exists && !d) ph = Format(L"%s (已删除) 的本地历史 (%d) — Enter 比较，打开比较后可恢复", PathName(path).c_str(), (int)vs.size());
  OpenPopup(std::move(items), ph, kTimelineOwner);
}

void ShowDeleted(const wstring& dir) {
  if (!g_wb) return;
  if (dir.empty()) return g_wb->Notify(L"请先打开一个文件夹。");
  if (!Enabled()) return g_wb->Notify(L"本地历史已关闭。可在设置中打开“本地历史”。", 1);
  StartJob([dir] {
    auto list = std::make_shared<std::vector<Deleted>>(DeletedUnder(dir));
    RunOnUI([dir, list] { ShowDeletedList(dir, *list); });
  }, [] { TellNoMemory(L"无法列出已删除的文件"); });
}

void Install() {
  g_diffExtraActions = [](const Doc* d) {
    std::vector<DiffExtraAction> out;
    wstring mode, lpath;
    uint64_t time = 0;
    if (!d || !ParseKey(d->diffKey, mode, time, lpath) || d->diffPath.empty()) return out;
    wstring path = d->diffPath;
    out.push_back({L"还原此版本", L"把这个版本的内容放回编辑器（一次可撤销的编辑，保存后生效）", [path, time] {
                     Version v;
                     if (FindVersion(path, time, v)) RestoreVersion(path, v);
                   }});
    if (mode == L"cur")
      out.push_back({L"与上一版本比较", L"这个版本相对上一个记录的版本改了什么", [path, time] {
                       Version v;
                       if (FindVersion(path, time, v)) ComparePrevious(path, v);
                     }});
    else
      out.push_back({L"与当前比较", L"这个版本与文件现在的内容比较", [path, time] {
                       Version v;
                       if (FindVersion(path, time, v)) CompareCurrent(path, v);
                     }});
    out.push_back({L"本地历史...", L"这个文件的所有版本", [path] { ShowTimeline(path); }});
    return out;
  };
}

wstring Remote(const wstring& op, const wstring& arg) {
  if (!g_wb) return L"error: no workbench";
  auto abs = [](const wstring& a) {
    if (a.empty()) return ActivePath();
    if (a.size() > 1 && (a[1] == L':' || a[0] == L'\\')) return NormPath(FullPath(a));
    return NormPath(PathJoin(g_wb->root, a));
  };
  auto& p = PopupList::Get();
  auto version = [&](Version& v) {
    int n = _wtoi(arg.c_str());
    if (shown.path.empty()) {
      shown.path = ActivePath();
      shown.vs = Versions(shown.path);
      std::reverse(shown.vs.begin(), shown.vs.end());
    }
    if (n < 0 || n >= (int)shown.vs.size()) return false;
    v = shown.vs[n];
    return true;
  };
  auto describe = [] {
    Doc* d = g_wb->ActiveDoc();
    if (!d) return wstring(L"active=-");
    if (d->kind == DocKind::Diff && d->sideBySide)
      return Format(L"active=%s\nkey=%s\nleft=%s\nright=%s\nleftBytes=%d rightBytes=%d", d->title.c_str(), d->diffKey.c_str(),
                    d->diffLeftLabel.c_str(), d->diffRightLabel.c_str(), (int)d->diffLeft.size(), (int)d->diffRight.size());
    string t = d->sdoc ? DocText(d) : string();
    return Format(L"active=%s dirty=%d enc=%s eol=%s bytes=%d\ntext=%s", d->title.c_str(), d->dirty ? 1 : 0,
                  EncName(d->fmt).c_str(), EolName(d->fmt.eol), (int)t.size(), Widen(t.substr(0, 400)).c_str());
  };
  if (op == L"wait" || op == L"state") {
    auto c = Current();
    bool idle = WaitIdle(c, 8000);
    if (op == L"wait") return idle ? L"idle" : L"busy";
    int files = 0, versions = 0, blobs = 0;
    uint64_t bytes = 0;
    ForEachFile(IndexDir(), [&](const WIN32_FIND_DATAW& fd) {
      string in;
      std::vector<Version> vs;
      if (ReadStoreFile(PathJoin(IndexDir(), fd.cFileName), in) && ParseIndex(in, nullptr, vs)) files++, versions += (int)vs.size();
    });
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(PathJoin(BlobDir(), L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        ForEachFile(PathJoin(BlobDir(), fd.cFileName), [&](const WIN32_FIND_DATAW& b) {
          blobs++;
          bytes += ((uint64_t)b.nFileSizeHigh << 32) | b.nFileSizeLow;
        });
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
    return Format(L"enabled=%d recording=%d idle=%d store=%s files=%d versions=%d blobs=%d bytes=%llu", Enabled() ? 1 : 0,
                  c ? 1 : 0, idle ? 1 : 0, StoreDir().c_str(), files, versions, blobs, (unsigned long long)bytes);
  }
  if (op == L"list") {
    wstring path = abs(arg);
    auto vs = Versions(path);
    std::reverse(vs.begin(), vs.end());
    shown = {path, vs};
    wstring s = Format(L"path=%s count=%d\n", path.c_str(), (int)vs.size());
    for (size_t i = 0; i < vs.size(); i++)
      s += Format(L"%d\t%s · %s\t%s\t%S\t%S\t%llu\n", (int)i, WhenText(vs[i].time, true).c_str(), SourceLabel(vs[i].src),
                  DeltaText(vs[i]).c_str(), vs[i].src.c_str(), vs[i].blob.c_str(), (unsigned long long)vs[i].size);
    return s;
  }
  if (op == L"show") {
    ShowTimeline(abs(arg));
    return p.State();
  }
  if (op == L"popup") return p.State();
  if (op == L"pick") {
    if (!(p.OpenedBy(kTimelineOwner) || p.OpenedBy(kDeletedOwner)) || !p.AcceptRow(_wtoi(arg.c_str())))
      return L"error: no such row";
    return describe();
  }
  if (op == L"filter") {
    p.SetFilter(arg);
    return p.State();
  }
  if (op == L"compare" || op == L"comparePrev" || op == L"restore") {
    Version v;
    if (!version(v)) return L"error: no such version";
    if (op == L"compare") CompareCurrent(shown.path, v);
    else if (op == L"comparePrev") ComparePrevious(shown.path, v);
    else RestoreVersion(shown.path, v);
    return describe();
  }
  if (op == L"actions") {  // the diff view's extra actions on the active comparison
    Doc* d = g_wb->ActiveDoc();
    if (!d || !g_diffExtraActions) return L"none";
    wstring s;
    for (auto& a : g_diffExtraActions(d)) s += a.label + L"\n";
    return s.empty() ? L"none" : s;
  }
  if (op == L"action") {  // action <n>: runs one of them
    Doc* d = g_wb->ActiveDoc();
    if (!d || !g_diffExtraActions) return L"error: none";
    auto acts = g_diffExtraActions(d);
    int n = _wtoi(arg.c_str());
    if (n < 0 || n >= (int)acts.size()) return L"error: no such action";
    acts[n].run();
    return describe();
  }
  if (op == L"deleted") {
    wstring dir = arg.empty() ? g_wb->root : abs(arg);
    ShowDeletedList(dir, DeletedUnder(dir));
    return p.State();
  }
  if (op == L"restoreDeleted") {
    wstring path = abs(arg);
    auto vs = Versions(path);
    if (vs.empty() || GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return L"error: not a deleted file with a history";
    RestoreDeletedFile(path, vs.back());
    return describe();
  }
  if (op == L"prune") {
    auto c = Current();
    if (!c) return L"error: not recording";
    WaitIdle(c, 8000);
    Push({kPrune, L""});
    WaitIdle(c, 30000);
    std::lock_guard lk(c->qmu);
    return c->lastPrune;
  }
  if (op == L"snapshotdisk") {  // snapshotdisk <path>: as before an overwrite by this program
    SnapshotDisk(abs(arg), "prediscard");
    return L"ok";
  }
  return L"error: history state|wait|list <path>|show <path>|popup|pick <n>|filter <text>|compare <n>|comparePrev <n>|"
         L"restore <n>|actions|action <n>|deleted [dir]|restoreDeleted <path>|prune|snapshotdisk <path>";
}
}  // namespace lhist
