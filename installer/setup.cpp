// Glance 安装程序: one small native exe, no third-party packager.
//
//  Glance-Setup.exe                 the dialog: the folder and what to add, then 安装
//  Glance-Setup.exe /S [/D=<folder>] [/MENU=0|1] [/STARTMENU=0|1] [/DESKTOP=0|1] [/PATH=0|1]
//                                   without a window (exit code 0 done, 1 failed, 2 Glance is running)
//  Glance-Setup.exe /S /UPDATE /D=<folder> /REOPEN=<file>
//                                   started by Glance itself (src/update.cpp) as it closes: waits for glance.exe to be
//                                   free, replaces it and opens the windows again, a line of arguments each
//  uninstall.exe /uninstall [/S] [/PURGE]     (in the folder; also from 设置 > 应用)
//
// Installs for the current user only (HKCU and, by default, %LOCALAPPDATA%\Programs\Glance): no administrator
// rights, nothing outside the user's own profile. What it adds:
//  * glance.exe and uninstall.exe (this program without its payload) in the folder;
//  * the Explorer context menu "用 Glance 打开" for files, folders and a folder's background (classic verbs under
//    HKCU\Software\Classes; on Windows 11 they are under "显示更多选项": the first-level menu takes a signed package);
//  * Glance in the "打开方式" list (Applications\glance.exe);
//  * shortcuts in the Start menu and, when asked, on the desktop; the folder in the user's PATH when asked;
//  * the entry in 设置 > 应用 (HKCU ...\Uninstall\Glance), which also remembers the choices for an upgrade.
// Glance keeps its settings next to the exe (glance.ini, history, bookmarks, backups): an upgrade leaves them, and
// so does uninstalling unless asked. Only files this program knows are ever deleted, never the folder as a whole.
//
// The payload (glance.exe, LZMS-compressed with the system's Compression API) follows the exe's own image:
// [stub][packed][Footer]. The build makes it with:  glance-setup-stub.exe --pack <glance.exe> <Glance-Setup.exe>
#include <windows.h>
#include <commctrl.h>
#include <compressapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "../res/version.h"

#define WIDE2(s) L##s
#define WIDE(s) WIDE2(s)
#define VER_W WIDE(GLANCE_VER_STR)

using std::wstring;

namespace {
// ---------------------------------------------------------------- small helpers
const wchar_t* const kUninstKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Glance";
const wchar_t* const kClasses = L"Software\\Classes\\";
const wchar_t* const kVerbKeys[] = {L"*\\shell\\Glance", L"Directory\\shell\\Glance", L"Directory\\Background\\shell\\Glance"};
const wchar_t* const kAppKey = L"Applications\\glance.exe";
// what Glance writes next to its exe (settings.cpp, localhistory.cpp, bookmarks.cpp, macro.cpp, main.cpp)
const wchar_t* const kDataFiles[] = {L"glance.ini", L"glance-macros.txt", L"crash.log"};
const wchar_t* const kDataDirs[] = {L"history", L"bookmarks", L"backups"};

wstring ExePath() {
  std::vector<wchar_t> b(1024);
  for (;;) {
    DWORD n = GetModuleFileNameW(nullptr, b.data(), (DWORD)b.size());
    if (n < b.size()) return wstring(b.data(), n);
    b.resize(b.size() * 2);
  }
}
wstring Parent(const wstring& p) {
  size_t i = p.find_last_of(L"\\/");
  return i == wstring::npos ? L"" : p.substr(0, i);
}
wstring Leaf(const wstring& p) {
  size_t i = p.find_last_of(L"\\/");
  return i == wstring::npos ? p : p.substr(i + 1);
}
wstring Join(const wstring& a, const wstring& b) {
  if (a.empty()) return b;
  return a.back() == L'\\' || a.back() == L'/' ? a + b : a + L"\\" + b;
}
bool IEq(const wstring& a, const wstring& b) {
  return CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(), (int)b.size(), TRUE) == CSTR_EQUAL;
}
bool IsFile(const wstring& p) {
  DWORD a = GetFileAttributesW(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool IsDir(const wstring& p) {
  DWORD a = GetFileAttributesW(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
wstring ErrText(DWORD e) {
  wchar_t* m = nullptr;
  DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e,
                           0, (wchar_t*)&m, 0, nullptr);
  wstring s = n ? wstring(m, n) : L"错误 " + std::to_wstring(e);
  if (m) LocalFree(m);
  while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ')) s.pop_back();
  return s;
}
wstring Known(REFKNOWNFOLDERID id) {
  wchar_t* p = nullptr;
  wstring s;
  if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) s = p;
  if (p) CoTaskMemFree(p);
  return s;
}
// The folder as written by the user: absolute, no trailing separator; empty when it is not a usable path.
wstring CleanDir(wstring d) {
  while (!d.empty() && (d.front() == L' ' || d.front() == L'"')) d.erase(d.begin());
  while (!d.empty() && (d.back() == L' ' || d.back() == L'"')) d.pop_back();
  if (d.size() < 3) return L"";
  bool drive = iswalpha(d[0]) && d[1] == L':' && (d[2] == L'\\' || d[2] == L'/');
  bool unc = d[0] == L'\\' && d[1] == L'\\';
  if (!drive && !unc) return L"";
  if (d.find_first_of(L"<>|?*\"", 2) != wstring::npos || d.find(L':', 2) != wstring::npos) return L"";
  wchar_t full[1024];
  DWORD n = GetFullPathNameW(d.c_str(), (DWORD)std::size(full), full, nullptr);
  if (!n || n >= std::size(full)) return L"";
  d.assign(full, n);
  while (d.size() > 3 && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
  return d;
}

// ---------------------------------------------------------------- registry (HKCU)
bool RegSetStr(const wstring& key, const wchar_t* name, const wstring& v, DWORD type = REG_SZ) {
  HKEY h;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h, nullptr) != ERROR_SUCCESS) return false;
  LONG r = RegSetValueExW(h, name, 0, type, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
  RegCloseKey(h);
  return r == ERROR_SUCCESS;
}
bool RegSetNum(const wstring& key, const wchar_t* name, DWORD v) {
  HKEY h;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h, nullptr) != ERROR_SUCCESS) return false;
  LONG r = RegSetValueExW(h, name, 0, REG_DWORD, (const BYTE*)&v, sizeof v);
  RegCloseKey(h);
  return r == ERROR_SUCCESS;
}
// (type: REG_SZ / REG_EXPAND_SZ as stored, never expanded) false when the value is missing or not a string.
bool RegGetStr(const wstring& key, const wchar_t* name, wstring& out, DWORD* type = nullptr, LONG* err = nullptr) {
  DWORD t = 0, cb = 0;
  LONG r = RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, &t, nullptr, &cb);
  if (err) *err = r;
  if (r != ERROR_SUCCESS) return false;
  std::vector<wchar_t> b(cb / sizeof(wchar_t) + 2);
  cb = (DWORD)(b.size() * sizeof(wchar_t));
  r = RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, &t, b.data(), &cb);
  if (err) *err = r;
  if (r != ERROR_SUCCESS) return false;
  out = b.data();
  if (type) *type = t;
  return true;
}
DWORD RegGetNum(const wstring& key, const wchar_t* name, DWORD def) {
  DWORD v = 0, cb = sizeof v;
  return RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_DWORD, nullptr, &v, &cb) == ERROR_SUCCESS ? v : def;
}
void RegDrop(const wstring& key) { RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str()); }

// ---------------------------------------------------------------- the user's PATH
wstring Unslash(wstring s) {
  while (!s.empty() && s.front() == L' ') s.erase(s.begin());
  while (!s.empty() && s.back() == L' ') s.pop_back();
  if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') s = s.substr(1, s.size() - 2);
  while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
  return s;
}
// `cur` with `dir` added at the end (when it is not in it) or with every entry that is `dir` taken out; the other
// entries exactly as they were.
wstring PathEdit(const wstring& cur, const wstring& dir, bool add) {
  std::vector<wstring> parts;
  size_t i = 0;
  for (;;) {
    size_t e = cur.find(L';', i);
    parts.push_back(cur.substr(i, e == wstring::npos ? wstring::npos : e - i));
    if (e == wstring::npos) break;
    i = e + 1;
  }
  wstring want = Unslash(dir);
  bool has = false;
  std::vector<wstring> keep;
  for (auto& p : parts) {
    bool same = IEq(Unslash(p), want);
    has |= same;
    if (add || !same) keep.push_back(p);
  }
  if (add) {
    if (has) return cur;
    wstring r = cur;
    while (!r.empty() && (r.back() == L';' || r.back() == L' ')) r.pop_back();
    return r.empty() ? dir : r + L";" + dir;
  }
  if (!has) return cur;
  wstring r;
  for (size_t k = 0; k < keep.size(); k++) r += (k ? L";" : L"") + keep[k];
  return r;
}
void PathApply(const wstring& dir, bool add) {
  const wstring key = L"Environment";
  wstring cur;
  DWORD type = REG_EXPAND_SZ;
  LONG err = 0;
  if (!RegGetStr(key, L"Path", cur, &type, &err)) {
    if (err != ERROR_FILE_NOT_FOUND || !add) return;  // (unreadable or of another type: left alone)
    cur.clear();
  }
  wstring next = PathEdit(cur, dir, add);
  if (next == cur) return;
  if (!RegSetStr(key, L"Path", next, type)) return;
  DWORD_PTR res = 0;
  SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"Environment", SMTO_ABORTIFHUNG, 2000, &res);
}

// ---------------------------------------------------------------- shortcuts
bool LinkWrite(const wstring& lnk, const wstring& target) {
  IShellLinkW* sl = nullptr;
  if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) return false;
  sl->SetPath(target.c_str());
  sl->SetWorkingDirectory(Parent(target).c_str());
  sl->SetDescription(L"Glance - 轻量级代码阅读器 / 编辑器");
  sl->SetIconLocation(target.c_str(), 0);
  IPersistFile* pf = nullptr;
  bool ok = false;
  if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf)))) {
    ok = SUCCEEDED(pf->Save(lnk.c_str(), TRUE));
    pf->Release();
  }
  sl->Release();
  return ok;
}
wstring LinkTarget(const wstring& lnk) {
  wstring out;
  IShellLinkW* sl = nullptr;
  if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) return out;
  IPersistFile* pf = nullptr;
  if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf)))) {
    wchar_t b[1024] = L"";
    if (SUCCEEDED(pf->Load(lnk.c_str(), STGM_READ)) && SUCCEEDED(sl->GetPath(b, (int)std::size(b), nullptr, SLGP_RAWPATH))) out = b;
    pf->Release();
  }
  sl->Release();
  return out;
}
wstring StartLink() {
  wstring d = Known(FOLDERID_Programs);
  return d.empty() ? L"" : Join(d, L"Glance.lnk");
}
wstring DeskLink() {
  wstring d = Known(FOLDERID_Desktop);
  return d.empty() ? L"" : Join(d, L"Glance.lnk");
}
// (only a shortcut that is ours: one of the same name to something else is the user's)
void LinkDropIfOurs(const wstring& lnk, const wstring& exe) {
  if (lnk.empty() || !IsFile(lnk)) return;
  if (IEq(LinkTarget(lnk), exe)) DeleteFileW(lnk.c_str());
}

// ---------------------------------------------------------------- the payload
#pragma pack(push, 1)
struct Footer {
  char magic[8];  // "GLSETUP1"
  uint64_t raw, packed;
  uint32_t crc;  // of the raw bytes
};
#pragma pack(pop)
const char kMagic[8] = {'G', 'L', 'S', 'E', 'T', 'U', 'P', '1'};

uint32_t Crc32(const uint8_t* p, size_t n) {
  static uint32_t t[256];
  if (!t[1])
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; i++) c = t[(c ^ p[i]) & 0xFF] ^ (c >> 8);
  return c ^ 0xFFFFFFFFu;
}
bool ReadAll(const wstring& path, std::vector<uint8_t>& out, DWORD* err = nullptr) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    if (err) *err = GetLastError();
    return false;
  }
  LARGE_INTEGER sz{};
  bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart < (1ll << 30);
  if (ok) {
    out.resize((size_t)sz.QuadPart);
    size_t done = 0;
    while (ok && done < out.size()) {
      DWORD n = 0;
      ok = ReadFile(h, out.data() + done, (DWORD)std::min<size_t>(out.size() - done, 1u << 24), &n, nullptr) && n;
      done += n;
    }
  }
  if (!ok && err) *err = GetLastError();
  CloseHandle(h);
  return ok;
}
bool WriteAll(const wstring& path, const uint8_t* p, size_t n, DWORD* err = nullptr) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    if (err) *err = GetLastError();
    return false;
  }
  bool ok = true;
  size_t done = 0;
  while (ok && done < n) {
    DWORD w = 0;
    ok = WriteFile(h, p + done, (DWORD)std::min<size_t>(n - done, 1u << 24), &w, nullptr) && w;
    done += w;
  }
  if (ok) ok = FlushFileBuffers(h) != 0;
  if (!ok && err) *err = GetLastError();
  CloseHandle(h);
  if (!ok) DeleteFileW(path.c_str());
  return ok;
}
// This exe: its own image (`stub` bytes from the start) and, when it carries one, the payload.
struct Self {
  std::vector<uint8_t> bytes;
  size_t stub = 0;
  bool payload = false;
  Footer f{};
};
bool LoadSelf(Self& s) {
  if (!ReadAll(ExePath(), s.bytes)) return false;
  s.stub = s.bytes.size();
  if (s.bytes.size() > sizeof(Footer)) {
    memcpy(&s.f, s.bytes.data() + s.bytes.size() - sizeof(Footer), sizeof(Footer));
    if (!memcmp(s.f.magic, kMagic, 8) && s.f.packed < s.bytes.size() - sizeof(Footer) && s.f.raw < (1ull << 30)) {
      s.payload = true;
      s.stub = s.bytes.size() - sizeof(Footer) - (size_t)s.f.packed;
    }
  }
  return true;
}
bool Unpack(const Self& s, std::vector<uint8_t>& raw) {
  if (!s.payload) return false;
  DECOMPRESSOR_HANDLE d = nullptr;
  if (!CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &d)) return false;
  raw.resize((size_t)s.f.raw);
  SIZE_T got = 0;
  bool ok = Decompress(d, s.bytes.data() + s.stub, (SIZE_T)s.f.packed, raw.data(), raw.size(), &got) && got == raw.size();
  CloseDecompressor(d);
  return ok && Crc32(raw.data(), raw.size()) == s.f.crc;
}
void Say(const wstring& w) {  // (the build's log)
  HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
  if (!h || h == INVALID_HANDLE_VALUE) return;
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string u(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), u.data(), n, nullptr, nullptr);
  u += "\n";
  DWORD wr;
  WriteFile(h, u.data(), (DWORD)u.size(), &wr, nullptr);
}
int Pack(const wstring& in, const wstring& out) {
  Self s;
  std::vector<uint8_t> raw;
  DWORD e = 0;
  if (!LoadSelf(s)) return Say(L"setup: cannot read the stub"), 1;
  if (!ReadAll(in, raw, &e) || raw.empty()) return Say(L"setup: cannot read " + in + L": " + ErrText(e)), 1;
  COMPRESSOR_HANDLE c = nullptr;
  if (!CreateCompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &c)) return Say(L"setup: no compressor"), 1;
  std::vector<uint8_t> packed(raw.size() + raw.size() / 8 + 65536);
  SIZE_T got = 0;
  bool ok = Compress(c, raw.data(), raw.size(), packed.data(), packed.size(), &got) != 0;
  CloseCompressor(c);
  if (!ok) return Say(L"setup: compression failed: " + ErrText(GetLastError())), 1;
  Footer f{};
  memcpy(f.magic, kMagic, 8);
  f.raw = raw.size();
  f.packed = got;
  f.crc = Crc32(raw.data(), raw.size());
  std::vector<uint8_t> all(s.bytes.begin(), s.bytes.begin() + s.stub);
  all.insert(all.end(), packed.begin(), packed.begin() + got);
  all.insert(all.end(), (uint8_t*)&f, (uint8_t*)&f + sizeof f);
  if (!WriteAll(out, all.data(), all.size(), &e)) return Say(L"setup: cannot write " + out + L": " + ErrText(e)), 1;
  return 0;
}

// ---------------------------------------------------------------- install
struct Opts {
  wstring dir;
  bool menu = true, startMenu = true, desktop = false, path = false;
  bool silent = false, purge = false, update = false;
  wstring reopen;  // (update) the file that lists the windows
};
wstring DefaultDir() {
  wstring l = Known(FOLDERID_LocalAppData);
  return l.empty() ? L"" : Join(l, L"Programs\\Glance");
}
// The last install's choices (an upgrade starts from them).
bool Previous(Opts& o) {
  wstring d;
  if (!RegGetStr(kUninstKey, L"InstallLocation", d) || CleanDir(d).empty()) return false;
  o.dir = CleanDir(d);
  o.menu = RegGetNum(kUninstKey, L"GlanceMenu", 1) != 0;
  o.startMenu = RegGetNum(kUninstKey, L"GlanceStartMenu", 1) != 0;
  o.desktop = RegGetNum(kUninstKey, L"GlanceDesktop", 0) != 0;
  o.path = RegGetNum(kUninstKey, L"GlancePath", 0) != 0;
  return true;
}
void MenuWrite(const wstring& exe, bool on) {
  for (auto* k : kVerbKeys) RegDrop(wstring(kClasses) + k);
  if (!on) return;
  wstring q = L"\"" + exe + L"\"";
  for (auto* k : kVerbKeys) {
    wstring key = wstring(kClasses) + k;
    RegSetStr(key, nullptr, L"用 Glance 打开");
    RegSetStr(key, L"Icon", q + L",0");
    // (%V: the folder whose background was clicked; a file or folder itself is %1)
    RegSetStr(key + L"\\command", nullptr, q + (wcsstr(k, L"Background") ? L" \"%V\"" : L" \"%1\""));
  }
}
void AppWrite(const wstring& exe, bool on) {
  wstring key = wstring(kClasses) + kAppKey;
  RegDrop(key);
  if (!on) return;
  RegSetStr(key, L"FriendlyAppName", L"Glance");
  RegSetStr(key + L"\\shell\\open\\command", nullptr, L"\"" + exe + L"\" \"%1\"");
}
// 0 done, 1 failed (why), 2 glance.exe is in use (running).
int Install(const Opts& o, const Self& s, wstring& why) {
  std::vector<uint8_t> raw;
  if (!Unpack(s, raw)) return why = L"安装包已损坏或不完整，请重新下载。", 1;
  int r = SHCreateDirectoryExW(nullptr, o.dir.c_str(), nullptr);
  if (r != ERROR_SUCCESS && r != ERROR_ALREADY_EXISTS && r != ERROR_FILE_EXISTS)
    return why = L"无法创建文件夹 " + o.dir + L"\n" + ErrText((DWORD)r), 1;
  if (!IsDir(o.dir)) return why = o.dir + L" 不是文件夹。", 1;
  wstring exe = Join(o.dir, L"glance.exe"), tmp = exe + L".new", un = Join(o.dir, L"uninstall.exe");
  DWORD e = 0;
  if (!WriteAll(tmp, raw.data(), raw.size(), &e)) return why = L"无法写入 " + o.dir + L"\n" + ErrText(e), 1;
  if (!MoveFileExW(tmp.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    e = GetLastError();
    DeleteFileW(tmp.c_str());
    if (e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_USER_MAPPED_FILE) return 2;
    return why = L"无法写入 " + exe + L"\n" + ErrText(e), 1;
  }
  if (!WriteAll(un, s.bytes.data(), s.stub, &e)) return why = L"无法写入 " + un + L"\n" + ErrText(e), 1;

  // a previous install somewhere else: its program files go (its settings stay where they are)
  Opts was;
  if (Previous(was) && !IEq(was.dir, o.dir)) {
    wstring oldExe = Join(was.dir, L"glance.exe");
    LinkDropIfOurs(StartLink(), oldExe);
    LinkDropIfOurs(DeskLink(), oldExe);
    PathApply(was.dir, false);
    DeleteFileW(oldExe.c_str());
    DeleteFileW(Join(was.dir, L"uninstall.exe").c_str());
    RemoveDirectoryW(was.dir.c_str());  // (only when nothing is left in it)
  }

  MenuWrite(exe, o.menu);
  AppWrite(exe, true);
  if (o.startMenu) {
    if (!StartLink().empty()) LinkWrite(StartLink(), exe);
  } else {
    LinkDropIfOurs(StartLink(), exe);
  }
  if (o.desktop) {
    if (!DeskLink().empty()) LinkWrite(DeskLink(), exe);
  } else {
    LinkDropIfOurs(DeskLink(), exe);
  }
  PathApply(o.dir, o.path);

  RegSetStr(kUninstKey, L"DisplayName", L"Glance");
  RegSetStr(kUninstKey, L"DisplayVersion", VER_W);
  RegSetStr(kUninstKey, L"Publisher", L"Glance");
  RegSetStr(kUninstKey, L"DisplayIcon", exe + L",0");
  RegSetStr(kUninstKey, L"InstallLocation", o.dir);
  RegSetStr(kUninstKey, L"UninstallString", L"\"" + un + L"\" /uninstall");
  RegSetStr(kUninstKey, L"QuietUninstallString", L"\"" + un + L"\" /uninstall /S");
  RegSetNum(kUninstKey, L"NoModify", 1);
  RegSetNum(kUninstKey, L"NoRepair", 1);
  RegSetNum(kUninstKey, L"EstimatedSize", (DWORD)((raw.size() + s.stub) / 1024));
  RegSetNum(kUninstKey, L"GlanceMenu", o.menu);
  RegSetNum(kUninstKey, L"GlanceStartMenu", o.startMenu);
  RegSetNum(kUninstKey, L"GlanceDesktop", o.desktop);
  RegSetNum(kUninstKey, L"GlancePath", o.path);
  SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
  return 0;
}

// ---------------------------------------------------------------- an update, started by Glance
// Until nobody runs the exe (or a virus scanner has let go of it); false: still in use after a minute.
bool WaitFree(const wstring& exe) {
  for (ULONGLONG end = GetTickCount64() + 60000;; Sleep(100)) {
    HANDLE h = CreateFileW(exe.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) return CloseHandle(h), true;
    DWORD e = GetLastError();
    if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED && e != ERROR_USER_MAPPED_FILE) return true;  // (Install says what is wrong)
    if (GetTickCount64() >= end) return false;
  }
}
// Whatever happens, the windows come back: in the new version, or in the one that is still there.
int Update(const Opts& o, const Self& s) {
  wstring exe = Join(o.dir, L"glance.exe"), why;
  int r = 2;
  for (int i = 0; i < 5 && r == 2 && WaitFree(exe); i++) r = Install(o, s, why);
  if (r != 0)
    MessageBoxW(nullptr, (L"Glance 没有更新，原来的版本仍可使用。\n\n" + (r == 2 ? L"glance.exe 一直被占用，无法替换。" : why)).c_str(), L"Glance 更新",
                MB_ICONWARNING | MB_SETFOREGROUND);
  std::vector<uint8_t> raw;
  std::vector<wstring> windows;
  if (!o.reopen.empty() && ReadAll(o.reopen, raw) && !raw.empty()) {
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char*)raw.data(), (int)raw.size(), nullptr, 0);
    wstring t(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, (const char*)raw.data(), (int)raw.size(), t.data(), n);
    for (size_t i = 0; i < t.size();) {
      size_t e = std::min(t.find(L"\r\n", i), t.size());
      if (e > i) windows.push_back(t.substr(i, e - i));
      i = e + 2;
    }
    DeleteFileW(o.reopen.c_str());
  }
  if (windows.empty()) windows.push_back(L"--empty");
  for (size_t i = windows.size(); i-- > 0;) {  // (the one the update was started from comes last, in front)
    wstring cmd = L"\"" + exe + L"\" --new-window " + windows[i];
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, o.dir.c_str(), &si, &pi)) continue;
    AllowSetForegroundWindow(pi.dwProcessId);
    if (i) WaitForInputIdle(pi.hProcess, 3000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
  return r;
}

// ---------------------------------------------------------------- uninstall
void DropTree(const wstring& dir) {  // a data folder of Glance's and everything in it
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
      wstring p = Join(dir, fd.cFileName);
      if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        DropTree(p);
      } else {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p.c_str(), fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(p.c_str());  // (a link: the link only)
        else DeleteFileW(p.c_str());
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(dir.c_str());
}
// 0 done, 2 glance.exe is in use. `dir`: where this uninstall.exe is.
int Uninstall(const wstring& dir, bool purge) {
  wstring exe = Join(dir, L"glance.exe");
  if (IsFile(exe) && !DeleteFileW(exe.c_str())) {
    DWORD e = GetLastError();
    if (e != ERROR_FILE_NOT_FOUND) return 2;
  }
  DeleteFileW((exe + L".new").c_str());
  DeleteFileW(Join(dir, L"glance.pdb").c_str());
  // (the registry and the shortcuts only when they are this copy's: a second copy elsewhere keeps its own)
  wstring reg;
  bool ours = !RegGetStr(kUninstKey, L"InstallLocation", reg) || IEq(CleanDir(reg), dir);
  if (ours) {
    MenuWrite(exe, false);
    AppWrite(exe, false);
    RegDrop(kUninstKey);
  }
  LinkDropIfOurs(StartLink(), exe);
  LinkDropIfOurs(DeskLink(), exe);
  PathApply(dir, false);
  if (purge) {
    for (auto* f : kDataFiles) DeleteFileW(Join(dir, f).c_str());
    for (auto* d : kDataDirs) DropTree(Join(dir, d));
  }
  SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
  // this exe cannot delete itself: a hidden cmd does it a moment later, then the folder when nothing is left in it
  // (a path with % would be expanded by cmd: then uninstall.exe is left behind instead)
  wstring self = ExePath();
  if (self.find(L'%') == wstring::npos && IEq(Parent(self), dir)) {
    wstring cmd = L"cmd.exe /d /s /c \"ping -n 3 127.0.0.1 >nul & del /f /q \"" + self + L"\" & rmdir \"" + dir + L"\"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (CreateProcessW(Join(sys, L"cmd.exe").c_str(), buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                       sys, &si, &pi)) {
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
    }
  }
  return 0;
}

// ---------------------------------------------------------------- the dialog
enum { kIdDir = 100, kIdBrowse, kIdMenu, kIdStart, kIdDesk, kIdPath, kIdRun };
struct Ui {
  HWND wnd = nullptr, title = nullptr, sub = nullptr, dirLabel = nullptr, dir = nullptr, browse = nullptr;
  HWND menu = nullptr, start = nullptr, desk = nullptr, path = nullptr, note = nullptr, ok = nullptr, cancel = nullptr;
  HFONT font = nullptr, big = nullptr;
  HICON icon = nullptr;
  int dpi = 96;
  bool done = false, upgrade = false;
  Self* self = nullptr;
  wstring installed;  // glance.exe, once installed
} ui;
int S(int v) { return MulDiv(v, ui.dpi, 96); }

void Layout() {
  if (ui.font) DeleteObject(ui.font);
  if (ui.big) DeleteObject(ui.big);
  NONCLIENTMETRICSW m{sizeof m};
  SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0, ui.dpi);
  ui.font = CreateFontIndirectW(&m.lfMessageFont);
  LOGFONTW b = m.lfMessageFont;
  b.lfHeight = MulDiv(b.lfHeight, 7, 4);
  ui.big = CreateFontIndirectW(&b);
  if (ui.icon) DestroyIcon(ui.icon);
  ui.icon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, S(48), S(48), 0);
  auto put = [](HWND h, int x, int y, int w, int hh, HFONT f) {
    if (!h) return;
    SendMessageW(h, WM_SETFONT, (WPARAM)f, FALSE);
    MoveWindow(h, S(x), S(y), S(w), S(hh), FALSE);
  };
  put(ui.title, 84, 20, 400, 34, ui.big);
  put(ui.sub, 84, 54, 400, 20, ui.font);
  put(ui.dirLabel, 24, 96, 472, 20, ui.font);
  put(ui.dir, 24, 118, 380, 24, ui.font);
  put(ui.browse, 412, 117, 84, 26, ui.font);
  put(ui.menu, 24, 160, 472, 22, ui.font);
  put(ui.start, 24, 186, 472, 22, ui.font);
  put(ui.desk, 24, 212, 472, 22, ui.font);
  put(ui.path, 24, 238, 472, 22, ui.font);
  put(ui.note, 24, 274, 472, 40, ui.font);
  put(ui.ok, 300, 322, 96, 28, ui.font);
  put(ui.cancel, 404, 322, 92, 28, ui.font);
  InvalidateRect(ui.wnd, nullptr, TRUE);
}
bool Checked(HWND h) { return SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED; }
wstring Text(HWND h) {
  int n = GetWindowTextLengthW(h);
  wstring s(n + 1, 0);
  s.resize(GetWindowTextW(h, s.data(), n + 1));
  return s;
}
void Browse() {
  IFileOpenDialog* d = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return;
  DWORD f = 0;
  d->GetOptions(&f);
  d->SetOptions(f | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
  d->SetTitle(L"选择安装位置");
  if (SUCCEEDED(d->Show(ui.wnd))) {
    IShellItem* it = nullptr;
    if (SUCCEEDED(d->GetResult(&it))) {
      wchar_t* p = nullptr;
      if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
        wstring dir = p;
        CoTaskMemFree(p);
        // (into a folder of its own: never loose among the files of the folder picked)
        if (!IEq(Leaf(dir), L"Glance")) dir = Join(dir, L"Glance");
        SetWindowTextW(ui.dir, dir.c_str());
      }
      it->Release();
    }
  }
  d->Release();
}
void DoInstall() {
  Opts o;
  o.dir = CleanDir(Text(ui.dir));
  if (o.dir.empty()) {
    MessageBoxW(ui.wnd, L"请输入完整的安装位置，例如 D:\\Tools\\Glance。", L"Glance 安装", MB_ICONWARNING);
    SetFocus(ui.dir);
    return;
  }
  if (IsFile(o.dir)) {
    MessageBoxW(ui.wnd, (o.dir + L" 是一个文件，请另选安装位置。").c_str(), L"Glance 安装", MB_ICONWARNING);
    return;
  }
  o.menu = Checked(ui.menu);
  o.startMenu = Checked(ui.start);
  o.desktop = Checked(ui.desk);
  o.path = Checked(ui.path);
  for (HWND h : {ui.dir, ui.browse, ui.menu, ui.start, ui.desk, ui.path, ui.ok, ui.cancel}) EnableWindow(h, FALSE);
  SetWindowTextW(ui.note, L"正在安装…");
  UpdateWindow(ui.wnd);
  HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
  wstring why;
  int r;
  for (;;) {
    r = Install(o, *ui.self, why);
    if (r != 2) break;
    if (MessageBoxW(ui.wnd, L"Glance 正在运行，无法替换。\n请先关闭 Glance 的所有窗口，然后点“重试”。", L"Glance 安装",
                    MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY)
      break;
  }
  SetCursor(old);
  if (r != 0) {
    if (r == 1) MessageBoxW(ui.wnd, why.c_str(), L"Glance 安装", MB_ICONERROR);
    for (HWND h : {ui.dir, ui.browse, ui.menu, ui.start, ui.desk, ui.path, ui.ok, ui.cancel}) EnableWindow(h, TRUE);
    SetWindowTextW(ui.note, L"没有安装。");
    return;
  }
  ui.done = true;
  ui.installed = Join(o.dir, L"glance.exe");
  SetWindowTextW(ui.dir, o.dir.c_str());
  SetWindowTextW(ui.title, L"Glance " VER_W L" 已安装");
  SetWindowTextW(ui.note, o.menu ? L"安装完成。在资源管理器里右键文件或文件夹，选“用 Glance 打开”（Windows 11 在“显示更多选项”里）。"
                                 : L"安装完成。");
  SetWindowTextW(ui.ok, L"运行 Glance");
  SetWindowTextW(ui.cancel, L"关闭");
  EnableWindow(ui.ok, TRUE);
  EnableWindow(ui.cancel, TRUE);
  SetFocus(ui.ok);
}
LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_COMMAND:
      switch (LOWORD(wp)) {
        case IDOK:
          if (!IsWindowEnabled(ui.ok)) return 0;
          if (!ui.done) return DoInstall(), 0;
          ShellExecuteW(nullptr, L"open", ui.installed.c_str(), nullptr, Parent(ui.installed).c_str(), SW_SHOWNORMAL);
          DestroyWindow(h);
          return 0;
        case IDCANCEL:
          if (IsWindowEnabled(ui.cancel)) DestroyWindow(h);
          return 0;
        case kIdBrowse:
          Browse();
          return 0;
      }
      break;
    case WM_CLOSE:
      if (IsWindowEnabled(ui.cancel)) DestroyWindow(h);
      return 0;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
      SetBkMode((HDC)wp, TRANSPARENT);
      SetTextColor((HDC)wp, GetSysColor(COLOR_WINDOWTEXT));
      return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      if (ui.icon) DrawIconEx(dc, S(24), S(22), ui.icon, S(48), S(48), 0, nullptr, DI_NORMAL);
      RECT rc;
      GetClientRect(h, &rc);
      RECT line{0, S(84), rc.right, S(84) + 1};
      FillRect(dc, &line, GetSysColorBrush(COLOR_3DLIGHT));
      EndPaint(h, &ps);
      return 0;
    }
    case WM_DPICHANGED: {
      ui.dpi = HIWORD(wp);
      RECT* r = (RECT*)lp;
      SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
      Layout();
      return 0;
    }
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}
int RunDialog(Self& self, Opts o) {
  ui.self = &self;
  WNDCLASSEXW wc{sizeof wc};
  wc.lpfnWndProc = Proc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
  wc.lpszClassName = L"GlanceSetup";
  wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
  RegisterClassExW(&wc);
  POINT pt{};
  GetCursorPos(&pt);
  HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
  UINT dx = 96, dy = 96;
  if (HMODULE sh = LoadLibraryW(L"shcore.dll")) {
    typedef HRESULT(WINAPI * Fn)(HMONITOR, int, UINT*, UINT*);
    if (Fn fn = (Fn)GetProcAddress(sh, "GetDpiForMonitor")) fn(mon, 0, &dx, &dy);
  }
  ui.dpi = (int)dx;
  DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, ex = WS_EX_CONTROLPARENT;
  RECT rc{0, 0, S(520), S(366)};
  AdjustWindowRectExForDpi(&rc, style, FALSE, ex, ui.dpi);
  MONITORINFO mi{sizeof mi};
  GetMonitorInfoW(mon, &mi);
  int w = rc.right - rc.left, hh = rc.bottom - rc.top;
  int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - w) / 2, y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - hh) / 2;
  ui.wnd = CreateWindowExW(ex, wc.lpszClassName, L"Glance 安装", style, x, y, w, hh, nullptr, nullptr, wc.hInstance, nullptr);
  if (!ui.wnd) return 1;
  auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD st, int id, DWORD exs = 0) {
    return CreateWindowExW(exs, cls, text, WS_CHILD | WS_VISIBLE | st, 0, 0, 10, 10, ui.wnd, (HMENU)(INT_PTR)id, wc.hInstance, nullptr);
  };
  ui.title = mk(L"STATIC", ui.upgrade ? L"升级到 Glance " VER_W : L"安装 Glance " VER_W, SS_NOPREFIX, -1);
  ui.sub = mk(L"STATIC", L"轻量级代码阅读器 / 编辑器，只为当前用户安装，不需要管理员权限。", SS_NOPREFIX, -1);
  ui.dirLabel = mk(L"STATIC", L"安装位置(&L):", 0, -1);
  ui.dir = mk(L"EDIT", o.dir.c_str(), WS_TABSTOP | ES_AUTOHSCROLL, kIdDir, WS_EX_CLIENTEDGE);
  ui.browse = mk(L"BUTTON", L"浏览(&B)...", WS_TABSTOP, kIdBrowse);
  ui.menu = mk(L"BUTTON", L"添加到资源管理器右键菜单：“用 Glance 打开”（文件、文件夹、文件夹空白处）(&M)", WS_TABSTOP | BS_AUTOCHECKBOX, kIdMenu);
  ui.start = mk(L"BUTTON", L"创建开始菜单快捷方式(&S)", WS_TABSTOP | BS_AUTOCHECKBOX, kIdStart);
  ui.desk = mk(L"BUTTON", L"创建桌面快捷方式(&D)", WS_TABSTOP | BS_AUTOCHECKBOX, kIdDesk);
  ui.path = mk(L"BUTTON", L"添加到 PATH：在命令行里直接运行 glance(&P)", WS_TABSTOP | BS_AUTOCHECKBOX, kIdPath);
  ui.note = mk(L"STATIC", ui.upgrade ? L"已安装的 Glance 会被替换，设置和历史记录保留。" : L"", SS_NOPREFIX, -1);
  ui.ok = mk(L"BUTTON", ui.upgrade ? L"升级(&I)" : L"安装(&I)", WS_TABSTOP | BS_DEFPUSHBUTTON, IDOK);
  ui.cancel = mk(L"BUTTON", L"取消", WS_TABSTOP, IDCANCEL);
  SendMessageW(ui.menu, BM_SETCHECK, o.menu, 0);
  SendMessageW(ui.start, BM_SETCHECK, o.startMenu, 0);
  SendMessageW(ui.desk, BM_SETCHECK, o.desktop, 0);
  SendMessageW(ui.path, BM_SETCHECK, o.path, 0);
  Layout();
  ShowWindow(ui.wnd, SW_SHOWNORMAL);
  SetFocus(ui.ok);
  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    if (IsDialogMessageW(ui.wnd, &m)) continue;
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  return ui.done ? 0 : 3;
}

int RunUninstall(const Opts& o) {
  wstring dir = Parent(ExePath());
  bool purge = o.purge;
  if (!o.silent) {
    TASKDIALOGCONFIG c{sizeof c};
    c.dwFlags = TDF_POSITION_RELATIVE_TO_WINDOW | TDF_ALLOW_DIALOG_CANCELLATION;
    c.pszWindowTitle = L"卸载 Glance";
    c.pszMainIcon = TD_WARNING_ICON;
    c.pszMainInstruction = L"卸载 Glance？";
    wstring body = L"将从 " + dir + L" 删除 Glance，并移除右键菜单和快捷方式。";
    c.pszContent = body.c_str();
    c.pszVerificationText = L"同时删除设置和数据（glance.ini、历史、书签、备份）";
    TASKDIALOG_BUTTON b[] = {{IDOK, L"卸载"}, {IDCANCEL, L"取消"}};
    c.pButtons = b;
    c.cButtons = 2;
    c.nDefaultButton = IDCANCEL;
    int btn = 0;
    BOOL chk = FALSE;
    if (FAILED(TaskDialogIndirect(&c, &btn, nullptr, &chk)) || btn != IDOK) return 3;
    purge = chk != FALSE;
  }
  for (;;) {
    int r = Uninstall(dir, purge);
    if (r == 0) break;
    if (o.silent) return 2;
    if (MessageBoxW(nullptr, L"Glance 正在运行，无法卸载。\n请先关闭 Glance 的所有窗口，然后点“重试”。", L"卸载 Glance",
                    MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY)
      return 2;
  }
  if (!o.silent) MessageBoxW(nullptr, purge ? L"Glance 已卸载，设置和数据已删除。" : L"Glance 已卸载。设置文件保留在原文件夹里。", L"卸载 Glance", MB_ICONINFORMATION);
  return 0;
}

// (tests) PathEdit on a few cases, written to a file.
int PathTest(const wstring& out) {
  struct C {
    const wchar_t *cur, *dir;
    bool add;
  } cases[] = {
      {L"", L"C:\\G", true},
      {L"C:\\a;C:\\b", L"C:\\G", true},
      {L"C:\\a;C:\\b;", L"C:\\G", true},
      {L"C:\\a;c:\\g\\;C:\\b", L"C:\\G", true},
      {L"C:\\a;\"C:\\G\";C:\\b", L"C:\\G", true},
      {L"%USERPROFILE%\\bin;C:\\G;C:\\b", L"C:\\G", false},
      {L"C:\\G", L"C:\\G", false},
      {L"C:\\a;C:\\G\\;C:\\b;c:\\g", L"C:\\G", false},
      {L"C:\\a;C:\\Gx;C:\\b", L"C:\\G", false},
      {L"C:\\a;;C:\\b", L"C:\\G", false},
  };
  wstring t;
  for (auto& c : cases) t += wstring(c.add ? L"add" : L"del") + L" [" + c.cur + L"] -> [" + PathEdit(c.cur, c.dir, c.add) + L"]\r\n";
  int n = WideCharToMultiByte(CP_UTF8, 0, t.c_str(), (int)t.size(), nullptr, 0, nullptr, nullptr);
  std::string u(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, t.c_str(), (int)t.size(), u.data(), n, nullptr, nullptr);
  return WriteAll(out, (const uint8_t*)u.data(), u.size()) ? 0 : 1;
}
}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
  // (the checks: a key that stands for HKEY_CURRENT_USER, so that the user's own entries are left alone)
  wchar_t test[200];
  DWORD tn = GetEnvironmentVariableW(L"GLANCE_TEST_HKCU", test, 200);
  if (tn) {
    HKEY k;
    if (tn >= 200 || RegCreateKeyExW(HKEY_CURRENT_USER, test, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &k, nullptr) != ERROR_SUCCESS ||
        RegOverridePredefKey(HKEY_CURRENT_USER, k) != ERROR_SUCCESS)
      return 1;
    RegCloseKey(k);
  }
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  std::vector<wstring> a;
  for (int i = 1; argv && i < argc; i++) a.push_back(argv[i]);
  if (argv) LocalFree(argv);
  if (a.size() == 3 && a[0] == L"--pack") return Pack(a[1], a[2]);
  if (a.size() == 2 && a[0] == L"--pathtest") return PathTest(a[1]);

  Opts o;
  bool upgrade = Previous(o);
  if (o.dir.empty()) o.dir = DefaultDir();
  bool uninstall = false;
  for (auto& s : a) {
    auto is = [&](const wchar_t* k) { return IEq(s, k); };
    auto val = [&](const wchar_t* k, wstring& v) {
      size_t n = wcslen(k);
      if (s.size() < n || !IEq(s.substr(0, n), k)) return false;
      v = s.substr(n);
      return true;
    };
    wstring v;
    if (is(L"/S")) o.silent = true;
    else if (is(L"/UPDATE")) o.update = o.silent = true;
    else if (val(L"/REOPEN=", v)) o.reopen = v;
    else if (is(L"/uninstall")) uninstall = true;
    else if (is(L"/PURGE")) o.purge = true;
    else if (val(L"/D=", v)) o.dir = CleanDir(v);
    else if (val(L"/MENU=", v)) o.menu = v != L"0";
    else if (val(L"/STARTMENU=", v)) o.startMenu = v != L"0";
    else if (val(L"/DESKTOP=", v)) o.desktop = v != L"0";
    else if (val(L"/PATH=", v)) o.path = v != L"0";
    else {
      if (!o.silent) MessageBoxW(nullptr, (L"未知选项: " + s + L"\n\n可用: /S  /D=<文件夹>  /MENU=0|1  /STARTMENU=0|1  /DESKTOP=0|1  /PATH=0|1").c_str(), L"Glance 安装", MB_ICONWARNING);
      return 1;
    }
  }
  INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES};
  InitCommonControlsEx(&icc);
  HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  int rc = 1;
  if (uninstall) {
    rc = RunUninstall(o);
  } else {
    Self self;
    if (!LoadSelf(self) || !self.payload) {
      if (!o.silent) MessageBoxW(nullptr, L"安装包不完整（没有程序文件），请重新下载。", L"Glance 安装", MB_ICONERROR);
    } else if (o.update) {
      rc = o.dir.empty() ? 1 : Update(o, self);
    } else if (o.silent) {
      wstring why;
      rc = o.dir.empty() ? 1 : Install(o, self, why);
    } else {
      ui.upgrade = upgrade;
      rc = RunDialog(self, o);
    }
  }
  if (SUCCEEDED(co)) CoUninitialize();
  return rc;
}
