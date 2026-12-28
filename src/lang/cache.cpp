// See cache.h.
#include "cache.h"

#include "../settings.h"

#include <shlobj.h>

namespace lang {
namespace {

bool Writable(const wstring& dir) {
  const wstring probe = PathJoin(dir, Format(L".probe%u", GetCurrentProcessId()));
  HANDLE f = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  CloseHandle(f);
  return true;
}

wstring Find(const wstring& name) {
  std::vector<wstring> parents{PathParent(settings::Path())};
  wchar_t local[MAX_PATH];
  if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local))) {
    const wstring own = PathJoin(local, L"Glance");
    if (IsNetworkPath(parents[0])) parents[0] = own;  // (slow, and gone when the share drops)
    else if (!IEq(parents[0], own)) parents.push_back(own);
  }
  for (const wstring& parent : parents) {
    const wstring dir = PathJoin(parent, name);
    CreateDirectoryW(parent.c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    if (IsDir(dir) && Writable(dir)) return dir;
  }
  return {};
}

}  // namespace

wstring CacheFolder(const wstring& name) {
  static std::mutex mu;
  static std::unordered_map<wstring, wstring> found;
  std::lock_guard l(mu);
  auto it = found.find(name);
  if (it == found.end()) it = found.emplace(name, Find(name)).first;
  return it->second;
}

}  // namespace lang
