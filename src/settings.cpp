#include "settings.h"

namespace settings {
static wstring s_path;

static bool CanWrite(const wstring& dir) {
  wstring probe = PathJoin(dir, L".glance_probe");
  HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  CloseHandle(h);
  return true;
}

void Load() {
  wstring dir = ExeDir();
  s_path = PathJoin(dir, L"glance.ini");
  if (!IsFile(s_path) && !CanWrite(dir)) {
    wchar_t buf[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, buf))) {
      wstring d = PathJoin(buf, L"Glance");
      CreateDirectoryW(d.c_str(), nullptr);
      s_path = PathJoin(d, L"glance.ini");
    }
  }
  if (!IsFile(s_path)) {
    // UTF-16 LE BOM so the profile APIs store Unicode.
    HANDLE h = CreateFileW(s_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      const char* init = "\xFF\xFE";
      DWORD w;
      WriteFile(h, init, 2, &w, nullptr);
      CloseHandle(h);
    }
  }
}

const wstring& Path() { return s_path; }

wstring Get(const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
  std::vector<wchar_t> buf(4096);
  for (;;) {
    DWORD n = GetPrivateProfileStringW(sec, key, def, buf.data(), (DWORD)buf.size(), s_path.c_str());
    if (n < buf.size() - 2) return wstring(buf.data(), n);
    buf.resize(buf.size() * 4);
  }
}

int GetInt(const wchar_t* sec, const wchar_t* key, int def) {
  wstring v = Get(sec, key, L"");
  if (v.empty()) return def;
  return _wtoi(v.c_str());
}

bool GetBool(const wchar_t* sec, const wchar_t* key, bool def) {
  wstring v = Lower(Get(sec, key, L""));
  if (v.empty()) return def;
  return v == L"1" || v == L"true" || v == L"yes" || v == L"on";
}

void Set(const wchar_t* sec, const wchar_t* key, const wstring& value) {
  WritePrivateProfileStringW(sec, key, value.c_str(), s_path.c_str());
}
void SetInt(const wchar_t* sec, const wchar_t* key, int v) { Set(sec, key, std::to_wstring(v)); }
void SetBool(const wchar_t* sec, const wchar_t* key, bool v) { Set(sec, key, v ? L"true" : L"false"); }

std::vector<wstring> GetList(const wchar_t* sec, const wchar_t* prefix) {
  std::vector<wstring> r;
  for (int i = 0; i < 1000; i++) {
    wstring v = Get(sec, (prefix + std::to_wstring(i)).c_str(), L"\x1");
    if (v == L"\x1") break;
    r.push_back(v);
  }
  return r;
}

void SetList(const wchar_t* sec, const wchar_t* prefix, const std::vector<wstring>& items) {
  // Remove old entries first.
  for (int i = 0; i < 1000; i++) {
    wstring k = prefix + std::to_wstring(i);
    if (Get(sec, k.c_str(), L"\x1") == L"\x1") break;
    WritePrivateProfileStringW(sec, k.c_str(), nullptr, s_path.c_str());
  }
  for (size_t i = 0; i < items.size(); i++) Set(sec, (prefix + std::to_wstring(i)).c_str(), items[i]);
}

void ClearSection(const wchar_t* sec) { WritePrivateProfileStringW(sec, nullptr, nullptr, s_path.c_str()); }
}  // namespace settings
