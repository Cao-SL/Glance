// index\<%08x hash of the root>\
//   manifest    which segments there are and which of their files no longer count; replaced as a whole (temp + rename)
//   <n>.seg     segments (segment.cpp); never changed once the manifest names them
//   lock        held open exclusively by the window that writes
//   open        held open by every window that has the folder open; its time is when the index was last used
//
// Order of writing: the segment is written and flushed, then the new manifest is written and flushed under another name,
// then renamed over the old one, then segments nobody needs any more are deleted. Whenever that stops, the manifest in
// place names complete segments; what is left over is deleted by the next one that takes the lock. Readers take no lock:
// they read the manifest and map the segments it names. A mapped segment cannot be deleted, so what they have stays valid;
// a segment that went between the two steps makes them read the manifest again.
#include "store.h"

#include "../../settings.h"
#include "../../textio.h"

namespace lang::core {
Limits g_limits;

struct Manifest {
  uint64_t generation = 0;
  uint32_t nextId = 1;
  struct Seg {
    uint32_t id, files, deadCount;
    uint64_t tag;
    std::vector<uint8_t> dead;
  };
  std::vector<Seg> segs;
};

namespace {
constexpr char kMagic[8] = {'G', 'L', 'M', 'A', 'N', 'I', 'F', '1'};

uint64_t Now() {
  FILETIME ft;
  GetSystemTimePreciseAsFileTime(&ft);
  return (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
}

wstring DirKey(const wstring& root) {
  uint32_t h = 2166136261u;
  for (wchar_t c : Lower(root)) h = (h ^ c) * 16777619u;
  return Format(L"%08x", h);
}

HANDLE HoldOpen(const wstring& dir) {
  HANDLE h = CreateFileW(PathJoin(dir, L"open").c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    SetFileTime(h, nullptr, nullptr, &ft);
  }
  return h;
}

template <class F>
void EachIn(const wstring& dir, F fn) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(PathJoin(dir, L"*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) fn(fd);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}

// Deletes an index folder (only the files an index has) unless a window has it open.
bool DeleteIndex(const wstring& dir) {
  HANDLE h = CreateFileW(PathJoin(dir, L"open").c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DeleteFileW(PathJoin(dir, L"manifest").c_str());
  std::vector<wstring> files;
  EachIn(dir, [&](const WIN32_FIND_DATAW& fd) {
    wstring n = fd.cFileName;
    if (n == L"lock" || PathExt(n) == L"seg" || PathExt(n) == L"tmp") files.push_back(n);
  });
  for (auto& f : files) DeleteFileW(PathJoin(dir, f).c_str());
  DeleteFileW(PathJoin(dir, L"open").c_str());
  CloseHandle(h);
  return RemoveDirectoryW(dir.c_str());
}

void DeleteTemps(const wstring& base) {
  std::vector<wstring> dirs;
  EachIn(base, [&](const WIN32_FIND_DATAW& fd) {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) dirs.push_back(PathJoin(base, fd.cFileName));
  });
  for (auto& d : dirs) DeleteIndex(d);
}

// (next to a portable exe the folder "index" may hold other things: only what is named like ours is looked at)
bool IsIndexName(const wstring& n) {
  size_t i = 0;
  while (i < n.size() && ((n[i] >= L'0' && n[i] <= L'9') || (n[i] >= L'a' && n[i] <= L'f'))) i++;
  if (i != 8) return false;
  if (i == n.size()) return true;
  return n[i] == L'-' && n.size() > 9 && n.find_first_not_of(L"0123456789", 9) == wstring::npos;
}

bool Transient(DWORD e) { return e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION; }
}  // namespace

wstring IndexRoot() {
  static const wstring dir = [] {
    wstring d = PathParent(settings::Path());
    // Mapped files on a share end the process when it drops, and are slow: there the index is kept on this machine
    wchar_t local[MAX_PATH];
    if (IsNetworkPath(d) && SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local))) d = PathJoin(local, L"Glance");
    return PathJoin(d, L"index");
  }();
  return dir;
}

Entry MakeEntry(std::shared_ptr<const Segment> seg) {
  Entry e;
  e.dead = std::make_shared<std::vector<uint8_t>>((seg->Files() + 7) / 8);
  e.seg = std::move(seg);
  return e;
}

void Kill(Entry& e, const std::vector<uint32_t>& files) {
  if (files.empty()) return;
  auto dead = std::make_shared<std::vector<uint8_t>>(*e.dead);
  for (uint32_t f : files) {
    uint8_t& b = (*dead)[f / 8];
    if (b >> (f % 8) & 1) continue;
    b |= 1 << (f % 8);
    e.deadCount++;
  }
  e.dead = std::move(dead);
}

Store::Store(const wstring& root) : root_(Lower(root)) {
  ChooseDir();
  open_ = HoldOpen(dir_);  // (not there yet: when the lock is taken)
}

Store::~Store() {
  Unlock();
  if (open_ != INVALID_HANDLE_VALUE) CloseHandle(open_);
  entries_.clear();
  if (tempOpen_ != INVALID_HANDLE_VALUE) {
    CloseHandle(tempOpen_);
    DeleteIndex(temp_);
  }
}

// The folder of this root. Two roots can have the same hash: the one that came second has a number behind it.
void Store::ChooseDir() {
  const wstring base = PathJoin(IndexRoot(), DirKey(root_));
  for (int i = 0; i < 16; i++) {
    dir_ = i ? base + Format(L"-%d", i) : base;
    Manifest m;
    if (ReadManifest(dir_, m) != Read::Other) return;
  }
}

wstring Store::SegPath(uint32_t id) const { return PathJoin(dir_, Format(L"%u.seg", id)); }

Store::Read Store::ReadManifest(const wstring& dir, Manifest& m) const {
  string s;
  const wstring path = PathJoin(dir, L"manifest");
  for (int i = 0;; i++) {
    if (ReadAll(path, s, 64ull << 20)) break;
    DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return Read::Missing;
    if (i == 20) return Read::Bad;
    Sleep(10);  // (being replaced)
  }
  if (s.size() < sizeof kMagic + 8 || memcmp(s.data(), kMagic, sizeof kMagic)) return Read::Bad;
  uint64_t sum;
  memcpy(&sum, s.data() + s.size() - 8, 8);
  if (sum != Hash64(s.data(), s.size() - 8)) return Read::Bad;
  size_t at = sizeof kMagic;
  bool ok = true;
  auto get = [&](void* p, size_t n) {
    if (!ok || n > s.size() - 8 - at) return void(ok = false);
    memcpy(p, s.data() + at, n);
    at += n;
  };
  uint32_t format = 0, len = 0, n = 0;
  get(&len, 4);
  if (!ok || len > s.size()) return Read::Bad;
  string root(len, 0);
  get(root.data(), len);
  if (!ok) return Read::Bad;
  if (root != Narrow(root_)) return Read::Other;
  get(&format, 4);
  if (format != kFormat) return Read::Bad;
  get(&m.generation, 8);
  get(&m.nextId, 4);
  get(&n, 4);
  for (uint32_t i = 0; ok && i < n; i++) {
    Manifest::Seg g{};
    get(&g.id, 4);
    get(&g.tag, 8);
    get(&g.files, 4);
    get(&g.deadCount, 4);
    if (!ok || g.files / 8 > s.size()) return Read::Bad;
    g.dead.resize((g.files + 7) / 8);
    get(g.dead.data(), g.dead.size());
    m.segs.push_back(std::move(g));
  }
  return ok && at == s.size() - 8 ? Read::Ok : Read::Bad;
}

bool Store::WriteManifest(const Entries& e) {
  string s(kMagic, sizeof kMagic);
  auto put = [&](auto v) { s.append((const char*)&v, sizeof v); };
  string root = Narrow(root_);
  put((uint32_t)root.size());
  s += root;
  put(kFormat);
  uint64_t gen = std::max(generation_ + 1, Now());
  put(gen);
  put(nextId_);
  put((uint32_t)e.size());
  for (auto& x : e) {
    put(x.seg->Id());
    put(x.seg->Tag());
    put(x.seg->Files());
    put(x.deadCount);
    s.append((const char*)x.dead->data(), x.dead->size());
  }
  put(Hash64(s.data(), s.size()));
  if (g_writeLimit != UINT64_MAX) {
    if (g_writeLimit < s.size()) return SetLastError(ERROR_DISK_FULL), false;
    g_writeLimit -= s.size();
  }
  const wstring path = PathJoin(dir_, L"manifest"), tmp = PathJoin(dir_, L"manifest.tmp");  // (only the holder of the lock writes)
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD w = 0;
  bool ok = WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr) && w == s.size() && FlushFileBuffers(h);
  DWORD err = GetLastError();
  CloseHandle(h);
  CrashPoint(3);
  for (int i = 0; ok; i++) {
    if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      generation_ = gen;
      return true;
    }
    err = GetLastError();
    if (i == 60 || (err != ERROR_ACCESS_DENIED && !Transient(err))) break;
    Sleep(15);  // (somebody reads it)
  }
  DeleteFileW(tmp.c_str());
  SetLastError(err);
  return false;
}

bool Store::Load() {
  if (!persistent_) return false;
  for (int tries = 0;; tries++) {
    Manifest m;
    Read r = ReadManifest(dir_, m);
    if (r == Read::Other) {  // (another root with the same hash was quicker)
      Unlock();
      if (open_ != INVALID_HANDLE_VALUE) CloseHandle(open_);
      ChooseDir();
      open_ = HoldOpen(dir_);
      if (tries < 16) continue;
    }
    if (r != Read::Ok) {
      if (r == Read::Bad) lost++;
      bool had = !entries_.empty();
      entries_.clear();
      generation_ = 0;
      return had;
    }
    if (m.generation == generation_) return false;
    Entries next;
    int missing = 0;
    for (auto& g : m.segs) {
      Entry e;
      for (auto& x : entries_)
        if (x.seg->Id() == g.id && x.seg->Tag() == g.tag) e.seg = x.seg;
      if (!e.seg) e.seg = Segment::Open(SegPath(g.id), g.id, g.tag, false);
      if (!e.seg || e.seg->Files() != g.files) {
        missing++;
        continue;
      }
      e.dead = std::make_shared<std::vector<uint8_t>>(std::move(g.dead));
      e.deadCount = g.deadCount;
      next.push_back(std::move(e));
    }
    if (missing && tries < 5) {  // the manifest may just have been replaced and they were deleted
      Sleep(20);
      continue;
    }
    lost += missing;
    entries_ = std::move(next);
    generation_ = m.generation;
    nextId_ = m.nextId;
    return true;
  }
}

void Store::GiveUp(const wstring& what, DWORD code) {
  if (!persistent_) return;
  persistent_ = false;
  problem_ = what + L": " + LastErrorText(code);
  Unlock();
}

Store::Lock Store::TryLock() {
  if (!persistent_ || lock_ != INVALID_HANDLE_VALUE) return Lock::Held;
  int made = SHCreateDirectoryExW(nullptr, dir_.c_str(), nullptr);
  lock_ = CreateFileW(PathJoin(dir_, L"lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (lock_ != INVALID_HANDLE_VALUE) {
    lockErrors_ = 0;
    if (open_ == INVALID_HANDLE_VALUE) open_ = HoldOpen(dir_);
    return Lock::Held;
  }
  DWORD e = GetLastError();
  if (Transient(e)) return Lock::Busy;
  if (e == ERROR_ACCESS_DENIED && ++lockErrors_ < 3) return Lock::Busy;  // (being deleted by a pruning window, perhaps)
  if (e == ERROR_PATH_NOT_FOUND && made != ERROR_SUCCESS) e = made;
  GiveUp(L"cannot write to " + dir_, e);
  return Lock::Held;
}

void Store::Unlock() {
  if (lock_ != INVALID_HANDLE_VALUE) CloseHandle(lock_);
  lock_ = INVALID_HANDLE_VALUE;
}

Target Store::NextTarget() {
  Target t;
  if (persistent_) {
    while (IsFile(SegPath(nextId_)) && !DeleteFileW(SegPath(nextId_).c_str())) nextId_++;
    t.id = nextId_++;
    t.path = SegPath(t.id);
    return t;
  }
  t.id = nextId_++;
  if (tempFailed_) return t;
  if (temp_.empty()) {
    static std::atomic<int> seq{0};
    wchar_t dir[MAX_PATH + 1] = {};
    GetTempPathW(MAX_PATH, dir);
    wstring base = PathJoin(NormPath(dir), L"glance-index");
    DeleteTemps(base);
    temp_ = PathJoin(base, Format(L"%lu-%d", GetCurrentProcessId(), ++seq));
    SHCreateDirectoryExW(nullptr, temp_.c_str(), nullptr);
    tempOpen_ = HoldOpen(temp_);
    if (tempOpen_ == INVALID_HANDLE_VALUE) {
      tempFailed_ = true;
      return t;
    }
  }
  t.path = PathJoin(temp_, Format(L"%u.seg", t.id));
  t.deleteOnClose = true;
  return t;
}

std::shared_ptr<const Segment> Store::Write(Batch& b) {
  for (int i = 0; i < 3; i++) {
    DWORD err = 0;
    const bool persistent = persistent_;
    Target t = NextTarget();
    if (auto s = b.Write(t, err)) {
      CrashPoint(2);
      return s;
    }
    if (persistent) GiveUp(L"cannot write the index", err);
    else if (!t.path.empty()) tempFailed_ = true;
    else break;
  }
  return nullptr;
}

void Store::Commit(Entries next) {
  if (persistent_ && !WriteManifest(next)) GiveUp(L"cannot write the index", GetLastError());
  CrashPoint(4);
  Entries old = std::move(entries_);
  entries_ = std::move(next);
  if (!persistent_) return;
  std::vector<uint32_t> gone;
  for (auto& o : old)
    if (std::none_of(entries_.begin(), entries_.end(), [&](auto& e) { return e.seg == o.seg; })) gone.push_back(o.seg->Id());
  old.clear();
  for (uint32_t id : gone) DeleteFileW(SegPath(id).c_str());  // (still mapped by somebody: RemoveGarbage, some day)
}

bool Store::Compact(const std::atomic<bool>& cancel, bool all) {
  if (noMerge_) return false;
  auto live = [](const Entry& e) {
    return e.seg->Files() ? e.seg->Bytes() * (e.seg->Files() - e.deadCount) / e.seg->Files() : 0;
  };
  auto tier = [&](const Entry& e) {  // up to 1, 4, 16 MB, more
    int t = 0;
    for (uint64_t b = 1 << 20; t < 3 && live(e) > b; b *= 4) t++;
    return t;
  };
  std::vector<size_t> pick;
  if (all) {
    for (size_t i = 0; i < entries_.size(); i++) pick.push_back(i);
    if (pick.size() == 1 && !entries_[0].deadCount) pick.clear();
  }
  for (int t = 0; t < 4 && pick.empty(); t++) {
    std::vector<size_t> same;
    for (size_t i = 0; i < entries_.size(); i++)
      if (tier(entries_[i]) == t) same.push_back(i);
    if (same.size() < 6) continue;
    std::stable_sort(same.begin(), same.end(), [&](size_t a, size_t b) { return live(entries_[a]) < live(entries_[b]); });
    uint64_t sum = 0;
    for (size_t i : same)
      if ((sum += live(entries_[i])) <= g_limits.segment) pick.push_back(i);
      else break;
    if (pick.size() < 2) pick.clear();
  }
  for (size_t i = 0; i < entries_.size() && pick.empty(); i++)  // one that is mostly superseded
    if (entries_[i].deadCount > 8 && entries_[i].deadCount * 2 > entries_[i].seg->Files()) pick.push_back(i);
  if (pick.empty()) return false;
  std::sort(pick.begin(), pick.end());
  std::vector<MergeInput> in;
  bool any = false;
  for (size_t i : pick) {
    in.push_back({entries_[i].seg, *entries_[i].dead});
    any = any || entries_[i].deadCount < entries_[i].seg->Files();
  }
  std::shared_ptr<const Segment> merged;
  if (any) {
    DWORD err = 0;
    merged = Merge(in, NextTarget(), cancel, err);
    if (!merged) {
      if (err) noMerge_ = true;  // (no room: it stays as it is)
      return false;
    }
  }
  Entries next;
  for (size_t i = 0; i < entries_.size(); i++) {
    if (merged && i == pick[0]) next.push_back(MakeEntry(merged));
    if (!std::binary_search(pick.begin(), pick.end(), i)) next.push_back(entries_[i]);
  }
  in.clear();
  merges++;
  Commit(std::move(next));
  return true;
}

void Store::RemoveGarbage() {
  if (!persistent_ || lock_ == INVALID_HANDLE_VALUE) return;
  std::vector<wstring> gone;
  EachIn(dir_, [&](const WIN32_FIND_DATAW& fd) {
    wstring n = fd.cFileName;
    if (n == L"manifest.tmp") gone.push_back(n);
    if (PathExt(n) != L"seg") return;
    if (std::none_of(entries_.begin(), entries_.end(), [&](auto& e) { return n == Format(L"%u.seg", e.seg->Id()); })) gone.push_back(n);
  });
  for (auto& n : gone) DeleteFileW(PathJoin(dir_, n).c_str());
}

void Store::PruneOthers() {
  if (!persistent_) return;
  struct Dir {
    wstring path;
    uint64_t used, bytes;
  };
  std::vector<Dir> dirs;
  EachIn(IndexRoot(), [&](const WIN32_FIND_DATAW& fd) {
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && IsIndexName(fd.cFileName)) dirs.push_back({PathJoin(IndexRoot(), fd.cFileName), 0, 0});
  });
  uint64_t total = 0;
  for (auto& d : dirs) {
    EachIn(d.path, [&](const WIN32_FIND_DATAW& fd) {
      d.bytes += (uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
      if (!wcscmp(fd.cFileName, L"open")) d.used = (uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime;
    });
    total += d.bytes;
  }
  std::sort(dirs.begin(), dirs.end(), [](auto& a, auto& b) { return a.used < b.used; });
  const uint64_t age = g_limits.maxAgeDays * 86400ull * 10000000, now = Now();
  for (auto& d : dirs) {
    if (IEq(d.path, dir_)) continue;
    if (d.used + age >= now && total <= g_limits.total) continue;
    if (DeleteIndex(d.path)) total -= d.bytes;
  }
}

uint64_t Store::Bytes() const {
  uint64_t n = 0;
  for (auto& e : entries_) n += e.seg->Bytes();
  return n;
}
}  // namespace lang::core
