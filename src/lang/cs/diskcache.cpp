// See diskcache.h.
#include "diskcache.h"

#include "../cache.h"

namespace lang::cs {
namespace {
uint64_t Number(FILETIME t) { return (uint64_t)t.dwHighDateTime << 32 | t.dwLowDateTime; }
uint64_t Now() {
  FILETIME t;
  GetSystemTimeAsFileTime(&t);
  return Number(t);
}
constexpr uint64_t kDay = 24ull * 3600 * 10000000;

struct Kept {
  wstring path;
  uint64_t size, used;
  bool readOnly;
};
void Walk(const wstring& dir, int depth, std::vector<Kept>& out, std::vector<wstring>& dirs) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    const wstring name = fd.cFileName;
    if (name == L"." || name == L".." || fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
    const wstring path = dir + L"\\" + name;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (depth < 4) Walk(path, depth + 1, out, dirs), dirs.push_back(path);
      continue;
    }
    out.push_back({path, (uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow, std::max(Number(fd.ftLastAccessTime), Number(fd.ftLastWriteTime)),
                   (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0});
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}
}  // namespace

wstring CachePath(const wstring& relative) {
  const wstring root = CacheFolder(L"metadata");
  if (root.empty()) return {};
  const wstring path = root + L"\\" + relative;
  for (size_t i = root.size() + 1; (i = path.find(L'\\', i)) != wstring::npos; i++) CreateDirectoryW(path.substr(0, i).c_str(), nullptr);
  return path;
}

bool StoreFile(const wstring& path, std::string_view data, bool readOnly) {
  static std::once_flag clean;
  std::call_once(clean, [] { CleanCache(); });
  static std::atomic<uint32_t> number{0};
  const wstring temp = path + Format(L".%u-%u.tmp", GetCurrentProcessId(), ++number);
  HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, readOnly ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  DWORD n = 0;
  const bool ok = WriteFile(f, data.data(), (DWORD)data.size(), &n, nullptr) && n == data.size();
  CloseHandle(f);
  if (ok && MoveFileExW(temp.c_str(), path.c_str(), 0)) return true;
  SetFileAttributesW(temp.c_str(), FILE_ATTRIBUTE_NORMAL);
  DeleteFileW(temp.c_str());
  return ok && IsFile(path);
}

void TouchFile(const wstring& path) {
  HANDLE f = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  FILETIME used, now;
  GetSystemTimeAsFileTime(&now);
  // (the time of access: that of writing tells others whether what they read from it is still right)
  if (GetFileTime(f, nullptr, &used, nullptr) && Number(used) + kDay < Number(now)) SetFileTime(f, nullptr, &now, nullptr);
  CloseHandle(f);
}

uint64_t CleanCache(uint64_t maxBytes, int maxDays) {
  const wstring root = CacheFolder(L"metadata");
  if (root.empty()) return 0;
  std::vector<Kept> files;
  std::vector<wstring> dirs;
  Walk(root, 0, files, dirs);
  std::sort(files.begin(), files.end(), [](auto& a, auto& b) { return a.used < b.used; });
  uint64_t total = 0;
  for (auto& f : files) total += f.size;
  const uint64_t now = Now();
  bool any = false;
  for (auto& f : files) {
    const bool temp = PathExt(f.path) == L"tmp";
    if (total <= maxBytes && f.used + (temp ? 1 : maxDays) * kDay > now) continue;
    if (f.readOnly) SetFileAttributesW(f.path.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (DeleteFileW(f.path.c_str())) total -= f.size, any = true;
    else if (f.readOnly) SetFileAttributesW(f.path.c_str(), FILE_ATTRIBUTE_READONLY);  // in use
  }
  if (any)
    for (auto& d : dirs) RemoveDirectoryW(d.c_str());  // (only the empty ones)
  return total;
}

}  // namespace lang::cs
