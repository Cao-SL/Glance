// Build step: packs the files of a folder into one blob that glance.exe carries as a resource (src/lang/tslib.cpp
// unpacks it).
//   packlib <folder> <output>
// Blob: "GLPK", u32 size of the list, u32 FNV-1a of the list, then the list compressed (LZMS, the system's compression
// API). List: u32 count; per file u16 name length, the name (UTF-8), u32 size; then the files' bytes in that order.
// Folders are packed with what is below them, a name then being a path with '/' between its parts.
// Files are taken in name order, so the same folder always gives the same blob.
#include <windows.h>

#include <compressapi.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

static bool ReadAll(const std::wstring& path, std::vector<uint8_t>& out) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{};
  bool ok = GetFileSizeEx(f, &size) && size.QuadPart < (64ll << 20);
  if (ok) {
    out.resize((size_t)size.QuadPart);
    DWORD got = 0;
    ok = out.empty() || (ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size());
  }
  CloseHandle(f);
  return ok;
}

template <class T>
static void Put(std::vector<uint8_t>& v, T x) {
  v.insert(v.end(), (const uint8_t*)&x, (const uint8_t*)&x + sizeof x);
}

// The files below `dir`, as paths from it with '/' between the parts.
static bool List(const std::wstring& dir, const std::wstring& prefix, std::vector<std::wstring>& names) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return false;
  bool ok = true;
  do {
    const std::wstring n = fd.cFileName;
    if (n == L"." || n == L"..") continue;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ok = List(dir + L"\\" + n, prefix + n + L"/", names) && ok;
    else names.push_back(prefix + n);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return ok;
}

int wmain(int argc, wchar_t** argv) {
  if (argc != 3) return fwprintf(stderr, L"usage: packlib <folder> <output>\n"), 1;
  const std::wstring dir = argv[1];
  std::vector<std::wstring> names;
  if (!List(dir, L"", names)) return fwprintf(stderr, L"packlib: cannot list %ls\n", dir.c_str()), 1;
  std::sort(names.begin(), names.end());
  if (names.empty()) return fwprintf(stderr, L"packlib: no files in %ls\n", dir.c_str()), 1;

  std::vector<uint8_t> list, data, one;
  Put(list, (uint32_t)names.size());
  for (const std::wstring& n : names) {
    std::wstring rel = n;
    std::replace(rel.begin(), rel.end(), L'/', L'\\');
    if (!ReadAll(dir + L"\\" + rel, one)) return fwprintf(stderr, L"packlib: cannot read %ls\n", n.c_str()), 1;
    char name[512];
    int len = WideCharToMultiByte(CP_UTF8, 0, n.c_str(), (int)n.size(), name, sizeof name, nullptr, nullptr);
    if (len <= 0) return fwprintf(stderr, L"packlib: bad name %ls\n", n.c_str()), 1;
    Put(list, (uint16_t)len);
    list.insert(list.end(), name, name + len);
    Put(list, (uint32_t)one.size());
    data.insert(data.end(), one.begin(), one.end());
  }
  list.insert(list.end(), data.begin(), data.end());
  uint32_t hash = 2166136261u;
  for (uint8_t b : list) hash = (hash ^ b) * 16777619u;

  COMPRESSOR_HANDLE c = nullptr;
  if (!CreateCompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &c)) return fwprintf(stderr, L"packlib: no compressor\n"), 1;
  DWORD block = 64u << 20;  // one block for all of it: the files repeat each other a lot (the default is 1 MB)
  SetCompressorInformation(c, COMPRESS_INFORMATION_CLASS_BLOCK_SIZE, &block, sizeof block);
  std::vector<uint8_t> packed(list.size() + list.size() / 8 + 65536);
  SIZE_T got = 0;
  const bool ok = Compress(c, list.data(), list.size(), packed.data(), packed.size(), &got) != 0;
  CloseCompressor(c);
  if (!ok) return fwprintf(stderr, L"packlib: compression failed (%lu)\n", GetLastError()), 1;

  std::vector<uint8_t> out{'G', 'L', 'P', 'K'};
  Put(out, (uint32_t)list.size());
  Put(out, hash);
  out.insert(out.end(), packed.begin(), packed.begin() + got);
  HANDLE f = CreateFileW(argv[2], GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  DWORD wrote = 0;
  const bool written = f != INVALID_HANDLE_VALUE && WriteFile(f, out.data(), (DWORD)out.size(), &wrote, nullptr) && wrote == out.size();
  if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
  if (!written) return fwprintf(stderr, L"packlib: cannot write %ls\n", argv[2]), 1;
  wprintf(L"packlib: %zu files, %zu bytes -> %zu bytes\n", names.size(), list.size(), out.size());
  return 0;
}
