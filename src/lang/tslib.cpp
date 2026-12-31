// See tslib.h. The blob's layout is described in tools/packlib.cpp.
#include "tslib.h"

#include "cache.h"

#include <compressapi.h>

namespace lang {
namespace {

constexpr int kTsLib = 201, kTypeshed = 202, kPdfium = 203;  // IDR_TSLIB, IDR_TYPESHED and IDR_PDFIUM in res/glance.rc
constexpr uint64_t kUnusedTicks = 30ull * 24 * 3600 * 10'000'000;  // an older version's folder goes after 30 days
constexpr uint64_t kStaleTicks = 3600ull * 10'000'000;            // a folder left half-written, after an hour

uint64_t Now() {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  return (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
}

// The files carry the read-only attribute (a save over one of them fails rather than changing what the resolver
// reads), so they need this before they can go.
void RemoveTree(const wstring& dir) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      const wstring p = PathJoin(dir, fd.cFileName);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..") && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) RemoveTree(p);
        continue;
      }
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
      DeleteFileW(p.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(dir.c_str());
}

// Marks the folder as used now: its time is what tells an unused older version from one another window still reads.
void Touch(const wstring& dir) {
  HANDLE h = CreateFileW(dir.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  SetFileTime(h, nullptr, nullptr, &ft);
  CloseHandle(h);
}

// Other versions' folders that were not used for a long time, and folders an unpacking left behind.
void Sweep(const wstring& base, const wstring& keep) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((base + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  const uint64_t now = Now();
  std::vector<wstring> old;
  do {
    const wstring name = fd.cFileName;
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || name == L"." || name == L".." || name == keep) continue;
    const uint64_t t = (uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime;
    const bool partial = name.ends_with(L".tmp");
    if (name.size() < 8 || name.find_first_not_of(L"0123456789abcdef", 0) < 8) continue;  // not one of ours
    if (now > t && now - t > (partial ? kStaleTicks : kUnusedTicks)) old.push_back(name);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  for (const wstring& name : old) RemoveTree(PathJoin(base, name));
}

struct Blob {
  const uint8_t* packed = nullptr;
  size_t packedSize = 0;
  uint32_t rawSize = 0, hash = 0;
};

bool Find(int resource, Blob& b) {
  HMODULE mod = GetModuleHandleW(nullptr);
  HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(resource), RT_RCDATA);
  if (!res) return false;
  const uint8_t* p = (const uint8_t*)LockResource(LoadResource(mod, res));
  const DWORD size = SizeofResource(mod, res);
  if (!p || size < 12 || memcmp(p, "GLPK", 4)) return false;
  memcpy(&b.rawSize, p + 4, 4);
  memcpy(&b.hash, p + 8, 4);
  b.packed = p + 12, b.packedSize = size - 12;
  return b.rawSize > 4 && b.rawSize < (256u << 20);
}

bool WriteFileAt(const wstring& path, const uint8_t* data, size_t size) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_READONLY, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  DWORD wrote = 0;
  const bool ok = WriteFile(f, data, (DWORD)size, &wrote, nullptr) && wrote == size;
  CloseHandle(f);
  return ok;
}

// A path from the folder: parts with '/' between them, none of which leads out of it.
bool SafeName(const string& name) {
  if (name.empty() || name.find_first_of("\\:") != string::npos) return false;
  for (size_t at = 0; at <= name.size();) {
    const size_t end = std::min(name.find('/', at), name.size());
    const std::string_view part(name.data() + at, end - at);
    if (part.empty() || part == "." || part == "..") return false;
    at = end + 1;
  }
  return true;
}

// Unpacks into `dir`, which does not exist: into a folder of this process beside it, renamed when it is complete, so
// that a folder with the final name always holds every file.
bool Unpack(const Blob& b, const wstring& dir) {
  std::vector<uint8_t> raw(b.rawSize);
  DECOMPRESSOR_HANDLE d = nullptr;
  if (!CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &d)) return false;
  SIZE_T got = 0;
  bool ok = Decompress(d, b.packed, b.packedSize, raw.data(), raw.size(), &got) && got == raw.size();
  CloseDecompressor(d);
  uint32_t hash = 2166136261u;
  for (uint8_t x : raw) hash = (hash ^ x) * 16777619u;
  if (!ok || hash != b.hash) return false;

  const wstring tmp = dir + Format(L".%u.tmp", GetCurrentProcessId());
  RemoveTree(tmp);
  if (!CreateDirectoryW(tmp.c_str(), nullptr)) return false;
  uint32_t count = 0;
  memcpy(&count, raw.data(), 4);
  size_t at = 4, data = 4;
  for (uint32_t i = 0; ok && i < count; i++) {  // where the list ends and the bytes begin
    uint16_t len = 0;
    if (ok = data + 2 <= raw.size(); ok) memcpy(&len, raw.data() + data, 2);
    data += 2 + (size_t)len + 4;
    ok = ok && data <= raw.size();
  }
  for (uint32_t i = 0; ok && i < count; i++) {
    uint16_t len = 0;
    uint32_t size = 0;
    memcpy(&len, raw.data() + at, 2);
    const string name((const char*)raw.data() + at + 2, len);
    memcpy(&size, raw.data() + at + 2 + len, 4);
    at += 2 + (size_t)len + 4;
    ok = SafeName(name) && size <= raw.size() - data;
    if (ok) {
      wstring rel = Widen(name);
      for (size_t i = 0; i < rel.size(); i++)
        if (rel[i] == L'/') rel[i] = L'\\', CreateDirectoryW(PathJoin(tmp, rel.substr(0, i)).c_str(), nullptr);
      ok = WriteFileAt(PathJoin(tmp, rel), raw.data() + data, size);
    }
    data += size;
  }
  if (ok && !MoveFileExW(tmp.c_str(), dir.c_str(), 0)) ok = IsDir(dir);  // (another window was first)
  if (IsDir(tmp)) RemoveTree(tmp);
  return ok;
}

wstring Prepare(int resource, const wchar_t* cache) {
  Blob b;
  if (!Find(resource, b)) return {};
  const wstring name = Format(L"%08x", b.hash);
  const wstring base = CacheFolder(cache);
  if (base.empty()) return {};
  const wstring dir = PathJoin(base, name);
  if (!IsDir(dir) && !Unpack(b, dir)) return {};
  Touch(dir);
  Sweep(base, name);
  return dir;
}

}  // namespace

wstring BuiltinTsLib() {
  static std::once_flag once;
  static wstring dir;
  std::call_once(once, [] { dir = Prepare(kTsLib, L"tslib"); });
  return dir;
}

wstring BuiltinTypeshed() {
  static std::once_flag once;
  static wstring dir;
  std::call_once(once, [] { dir = Prepare(kTypeshed, L"typeshed"); });
  return dir;
}

wstring BuiltinPdfium(bool again) {
  static std::mutex mu;
  std::lock_guard l(mu);
  static wstring dir;
  if (again && !dir.empty()) RemoveTree(std::exchange(dir, {}));
  if (dir.empty()) dir = Prepare(kPdfium, L"pdfium");
  return dir;
}

}  // namespace lang
