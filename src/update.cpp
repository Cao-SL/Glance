#include "update.h"

#include <bcrypt.h>
#include <winhttp.h>

#include <ctime>

#include "chrome.h"
#include "cli.h"
#include "commands.h"
#include "editor.h"
#include "lang/ts/modules.h"
#include "languages.h"
#include "proc.h"
#include "quickpick.h"
#include "settings.h"
#include "textio.h"
#include "version.h"
#include "workbench.h"

namespace update {
namespace {
constexpr const wchar_t* kLatest = L"https://api.github.com/repos/Cao-SL/Glance/releases/latest";
constexpr const wchar_t* kFiles = L"https://github.com/Cao-SL/Glance/releases/download/";
constexpr const wchar_t* kPage = L"https://github.com/Cao-SL/Glance/releases/tag/v";
constexpr const char* kAsset = "Glance-Setup.exe";
constexpr uint64_t kMaxAnswer = 4u << 20, kMaxSetup = 200u << 20;
constexpr int64_t kDay = 24 * 3600, kHour = 3600;
constexpr UINT_PTR kTimer = 0x5B31;

struct Release {
  wstring version;      // "0.11.0"; empty: none known that is newer
  bool details = false;  // what follows is known (else only the version, from an earlier look)
  string notes;
  wstring url;  // the installer; empty: the release has none that could be checked
  uint64_t size = 0;
  string sha;
};
enum class Phase { Idle, Downloading, Ready, Closing };
struct Job {  // a download, or the closing of the other windows
  std::atomic<bool> cancel{false};
  std::atomic<int> percent{0};
};

// UI thread
Release g_rel;
Phase g_phase = Phase::Idle;
std::shared_ptr<Job> g_job;
bool g_checking = false, g_told = false;  // g_told: the look under way was asked for by the user, who hears how it ends
bool g_asking = false;
wstring g_setup;                // the downloaded installer
HANDLE g_hold = nullptr;        // keeps it from being changed between the check and its start
std::vector<wstring> g_reopen;  // the other windows, closed already: what opens them again
bool g_armed = false;           // this window closes for the update
wstring g_reply;                // this window closes for another one's update
wstring g_source = kLatest, g_files = kFiles;

// ---------------------------------------------------------------- versions
// "v0.11.0" or "0.11.0"; false for anything else
bool ParseVersion(std::string_view s, int (&v)[3]) {
  if (!s.empty() && s[0] == 'v') s.remove_prefix(1);
  for (int i = 0; i < 3; i++) {
    size_t n = 0;
    for (v[i] = 0; n < s.size() && s[n] >= '0' && s[n] <= '9' && n < 6; n++) v[i] = v[i] * 10 + (s[n] - '0');
    if (!n || (i < 2 ? n >= s.size() || s[n] != '.' : n != s.size())) return false;
    s.remove_prefix(i < 2 ? n + 1 : n);
  }
  return true;
}
bool Newer(const wstring& version, const char* than = GLANCE_VER_STR) {
  int a[3], b[3];
  if (!ParseVersion(Narrow(version), a) || !ParseVersion(than, b)) return false;
  return std::lexicographical_compare(b, b + 3, a, a + 3);
}

// ---------------------------------------------------------------- this copy
// The folder the installer registered is this exe's own. (GLANCE_TEST_HKCU: the checks keep their registry entries
// under a key of their own, here and in the installer.)
bool Installed() {
  static const bool is = [] {
    wchar_t test[200];
    DWORD t = GetEnvironmentVariableW(L"GLANCE_TEST_HKCU", test, 200);
    wstring key = (t && t < 200 ? wstring(test) + L"\\" : wstring()) + L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Glance";
    wchar_t dir[1024];
    DWORD n = sizeof dir;
    if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"InstallLocation", RRF_RT_REG_SZ, nullptr, dir, &n) != ERROR_SUCCESS) return false;
    return IEq(NormPath(dir), NormPath(ExeDir()));
  }();
  return is;
}
bool Auto() { return settings::GetBool(L"update", L"check", AutoDefault()); }
int64_t Now() { return (int64_t)time(nullptr); }

const wstring& Dir() {
  static const wstring dir = [] {
    wchar_t tmp[MAX_PATH + 1] = L"";
    GetTempPathW(MAX_PATH, tmp);
    return wstring(tmp) + L"glance-update";
  }();
  return dir;
}

// Installers of versions that are not newer than this one, and whatever is old. (Worker)
void CleanUp() {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((Dir() + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  auto ticks = [](const FILETIME& f) { return (uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime; };
  constexpr const wchar_t* kName = L"Glance-Setup-";
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    wstring name = fd.cFileName;
    bool old = ticks(ft) > ticks(fd.ftLastWriteTime) + 7ull * kDay * 10000000;
    if (IStarts(name, kName) && PathExt(name) == L"exe") {
      wstring v = name.substr(wcslen(kName), name.size() - wcslen(kName) - 4);
      old |= !Newer(v);
    }
    if (old) DeleteFileW(PathJoin(Dir(), name).c_str());  // (one that is running stays: next time)
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}

// ---------------------------------------------------------------- SHA-256
class Sha256 {
 public:
  Sha256() {
    if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) alg_ = nullptr;
    ok_ = alg_ && BCryptCreateHash(alg_, &h_, nullptr, 0, nullptr, 0, 0) >= 0;
  }
  ~Sha256() {
    if (h_) BCryptDestroyHash(h_);
    if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
  }
  Sha256(const Sha256&) = delete;
  Sha256& operator=(const Sha256&) = delete;
  void Add(const char* p, size_t n) { ok_ = ok_ && BCryptHashData(h_, (PUCHAR)p, (ULONG)n, 0) >= 0; }
  string Hex() {  // (once) empty: it could not be computed
    unsigned char d[32];
    if (!ok_ || BCryptFinishHash(h_, d, 32, 0) < 0) return {};
    string s;
    for (unsigned char c : d) s += "0123456789abcdef"[c >> 4], s += "0123456789abcdef"[c & 15];
    return s;
  }

 private:
  BCRYPT_ALG_HANDLE alg_ = nullptr;
  BCRYPT_HASH_HANDLE h_ = nullptr;
  bool ok_ = false;
};

// Opens the file so that nobody can change or replace it, and checks it. Null when it is not the one. (Worker)
HANDLE OpenChecked(const wstring& path, uint64_t size, const string& sha) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (h == INVALID_HANDLE_VALUE) return nullptr;
  Sha256 hash;
  std::vector<char> buf(1 << 18);
  uint64_t total = 0;
  DWORD n = 0;
  bool ok;
  while ((ok = ReadFile(h, buf.data(), (DWORD)buf.size(), &n, nullptr) != 0) && n && total <= size) hash.Add(buf.data(), n), total += n;
  if (ok && total == size && !sha.empty() && hash.Hex() == sha) return h;
  CloseHandle(h);
  return nullptr;
}

// ---------------------------------------------------------------- HTTP (worker)
struct Http {
  HINTERNET h = nullptr;
  explicit Http(HINTERNET x = nullptr) : h(x) {}
  ~Http() {
    if (h) WinHttpCloseHandle(h);
  }
  Http(const Http&) = delete;
  Http& operator=(const Http&) = delete;
};

// GETs `url`; `take` gets the bytes as they come, false ends it. `status` stays 0 when no server answered. Redirects
// are followed, never from HTTPS to HTTP (what WinHTTP does by itself).
bool Get(const wstring& url, const std::function<bool(const char*, size_t)>& take, DWORD& status, wstring& err) {
  status = 0;
  URL_COMPONENTS uc{sizeof(uc)};
  uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = (DWORD)-1;
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || !uc.dwHostNameLength) return err = L"网址无效", false;
  const wstring host(uc.lpszHostName, uc.dwHostNameLength);
  const wstring path = wstring(uc.lpszUrlPath, uc.dwUrlPathLength) + wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);
  auto fail = [&] {
    const DWORD e = GetLastError();
    err = e == ERROR_WINHTTP_NAME_NOT_RESOLVED ? L"找不到服务器 " + host
          : e == ERROR_WINHTTP_TIMEOUT         ? L"连接超时"
          : e == ERROR_WINHTTP_SECURE_FAILURE  ? L"服务器证书无效"
                                               : L"无法连接 " + host;
    return false;
  };
  Http ses(WinHttpOpen(L"Glance", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
  if (!ses.h) return fail();
  WinHttpSetTimeouts(ses.h, 10000, 10000, 15000, 20000);
  Http con(WinHttpConnect(ses.h, host.c_str(), uc.nPort, 0));
  if (!con.h) return fail();
  Http req(WinHttpOpenRequest(con.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                              uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0));
  if (!req.h) return fail();
  DWORD off = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
  WinHttpSetOption(req.h, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof(off));
  if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) || !WinHttpReceiveResponse(req.h, nullptr))
    return fail();
  DWORD n = sizeof(status);
  WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &n, nullptr);
  if (status != 200) {
    err = status == 403 || status == 429 ? wstring(L"GitHub 暂时限制了查询次数，请稍后再试")
          : status == 404                ? wstring(L"没有找到发布的版本")
                                         : Format(L"服务器返回 HTTP %lu", status);
    return false;
  }
  std::vector<char> buf(1 << 16);
  for (;;) {
    DWORD got = 0;
    if (!WinHttpReadData(req.h, buf.data(), (DWORD)buf.size(), &got)) return fail();
    if (!got) return true;
    if (!take(buf.data(), got)) return false;
  }
}

// What GitHub says about the latest release. False: it is none of ours.
bool ParseRelease(const string& text, const wstring& files, Release& r) {
  using lang::ts::Json;
  const Json j = Json::Parse(text);
  const Json *tag = j.Get("tag_name"), *body = j.Get("body"), *assets = j.Get("assets");
  int v[3];
  if (!tag || tag->kind != Json::String || !ParseVersion(tag->s, v)) return false;
  r.version = Format(L"%d.%d.%d", v[0], v[1], v[2]);
  r.details = true;
  if (body && body->kind == Json::String) r.notes = body->s;
  if (!assets || assets->kind != Json::Array) return true;
  for (auto& [unused, a] : assets->v) {
    const Json *name = a.Get("name"), *url = a.Get("browser_download_url"), *size = a.Get("size"), *digest = a.Get("digest");
    if (!name || name->s != kAsset || !url || !size || !digest) continue;
    const wstring u = Widen(url->s);
    const string& d = digest->s;
    const uint64_t n = _strtoui64(size->s.c_str(), nullptr, 10);
    // (only a file of this repository's releases, and only with a hash to hold it against)
    if (u.rfind(files, 0) != 0 || d.size() != 7 + 64 || d.rfind("sha256:", 0) != 0 || !n || n > kMaxSetup) continue;
    r.url = u, r.size = n, r.sha = d.substr(7);
    for (auto& c : r.sha) c = (char)tolower((unsigned char)c);
  }
  return true;
}

// ---------------------------------------------------------------- starting programs
// Out of the job this process is in, if that is allowed: whoever ends the job must not end the update with it.
bool Launch(const wstring& exe, const wstring& args) {
  wstring cmd = QuoteArg(exe) + L" " + args;
  STARTUPINFOW si{sizeof si};
  PROCESS_INFORMATION pi{};
  const wstring dir = PathParent(exe);
  if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_BREAKAWAY_FROM_JOB, nullptr, dir.c_str(), &si, &pi) &&
      !CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi))
    return false;
  AllowSetForegroundWindow(pi.dwProcessId);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}
wstring ThisExe() {
  wchar_t buf[MAX_PATH * 4];
  return wstring(buf, GetModuleFileNameW(nullptr, buf, (DWORD)std::size(buf)));
}
void OpenAgain(const std::vector<wstring>& windows) {
  for (auto& w : windows) Launch(ThisExe(), L"--new-window " + w);
}
// The arguments that open this window again: its folder (the session brings the tabs back), or the files of a window
// without one.
wstring ThisWindow() {
  if (!g_wb->root.empty()) return QuoteArg(g_wb->root);
  wstring s;
  for (auto& d : g_wb->Docs())
    if (!d->path.empty() && IsNetworkPath(d->path) == false && s.size() < 8000) s += (s.empty() ? L"" : L" ") + QuoteArg(d->path);
  return s.empty() ? L"--empty" : s;
}

// ---------------------------------------------------------------- looking
void ShowRelease();

void Found(const Release& r) {
  const bool newer = Newer(r.version);
  if (g_phase == Phase::Idle || r.version != g_rel.version) {
    if (g_phase == Phase::Downloading || g_phase == Phase::Closing) return;  // (that one is finished first)
    g_rel = newer ? r : Release{};
    g_phase = Phase::Idle;
  }
  settings::Set(L"update", L"latest", newer ? r.version : L"");
  g_wb->UpdateStatus();
}

void Check(bool told) {
  g_told |= told;
  if (told) g_wb->Notify(L"正在检查更新…");
  if (g_checking) return;
  g_checking = true;
  struct Answer {
    bool ok = false;
    DWORD status = 0;
    wstring err;
    Release rel;
  };
  auto a = std::make_shared<Answer>();
  settings::Set(L"update", L"last", std::to_wstring(Now()));
  StartJob([a, source = g_source, files = g_files] {
    string text;
    a->ok = Get(source, [&](const char* p, size_t n) {
      if (text.size() + n > kMaxAnswer) return a->err = L"服务器的回答过长", false;
      return text.append(p, n), true;
    }, a->status, a->err);
    if (a->ok && !ParseRelease(text, files, a->rel)) a->ok = false, a->err = L"无法识别服务器的回答";
  }, [a] {
    g_checking = false;
    const bool told = std::exchange(g_told, false);
    // (nobody answered, no network perhaps: tried again in an hour, not tomorrow)
    if (!a->status) settings::Set(L"update", L"last", std::to_wstring(Now() - kDay + kHour));
    if (!a->ok) {
      if (told) g_wb->Notify(L"无法检查更新: " + a->err, 1);
      return;
    }
    Found(a->rel);
    if (!told) return;
    if (Newer(a->rel.version)) {
      g_wb->Notify(L"");
      ShowRelease();
    } else {
      g_wb->Notify(wstring(L"已是最新版本 (") + Widen(GLANCE_VER_STR) + L")。");
    }
  }, [] {
    g_checking = false;
    if (std::exchange(g_told, false)) TellNoMemory(L"无法检查更新");
  });
}

void Tick() {
  if (!Auto() || g_checking || g_phase != Phase::Idle) return;
  const int64_t last = _wtoi64(settings::Get(L"update", L"last").c_str()), now = Now();
  if (last <= now && now - last < kDay) return;  // (a clock that was set back does not stop it)
  Check(false);
}
void CALLBACK OnTimer(HWND h, UINT, UINT_PTR id, DWORD) {
  static bool first = true;
  if (std::exchange(first, false)) {
    SetTimer(h, id, 3600 * 1000, job::UiTimer<OnTimer>);
    StartJob([] { CleanUp(); }, kNoMemQuiet);
  }
  Tick();
}

// ---------------------------------------------------------------- downloading
void Install(bool askedFor);

void Download() {
  if (g_phase != Phase::Idle || g_rel.url.empty()) return;
  auto job = g_job = std::make_shared<Job>();
  g_phase = Phase::Downloading;
  g_wb->UpdateStatus();
  struct Result {
    wstring path, err;
  };
  auto r = std::make_shared<Result>();
  StartJob([job, r, rel = g_rel] {
    const wstring path = PathJoin(Dir(), L"Glance-Setup-" + rel.version + L".exe");
    if (HANDLE h = OpenChecked(path, rel.size, rel.sha)) {  // downloaded earlier
      CloseHandle(h);
      r->path = path;
      return;
    }
    CreateDirectoryW(Dir().c_str(), nullptr);
    const wstring part = path + Format(L".%lu.part", GetCurrentProcessId());
    HANDLE f = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return r->err = L"无法写入 " + Dir(), void();
    bool done = false;
    ScopeExit close{[&] {
      if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
      if (!done) DeleteFileW(part.c_str());
    }};
    Sha256 hash;
    uint64_t total = 0;
    DWORD status = 0;
    const bool got = Get(rel.url, [&](const char* p, size_t n) {
      if (job->cancel) return false;
      total += n;
      if (total > rel.size) return r->err = L"文件大小不对，已放弃", false;
      DWORD w = 0;
      if (!WriteFile(f, p, (DWORD)n, &w, nullptr) || w != n) return r->err = L"磁盘写入失败", false;
      hash.Add(p, n);
      const int pc = (int)(total * 100 / rel.size);
      if (job->percent.exchange(pc) != pc) RunOnUI([] { g_wb->UpdateStatus(); });
      return true;
    }, status, r->err);
    if (!got) return;
    if (total != rel.size || hash.Hex() != rel.sha) return r->err = L"下载的文件没有通过校验，已删除", void();
    if (!FlushFileBuffers(f)) return r->err = L"磁盘写入失败", void();
    CloseHandle(std::exchange(f, INVALID_HANDLE_VALUE));
    if (!MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return r->err = L"无法写入 " + path, void();
    done = true;
    r->path = path;
  }, [job, r] {
    if (job != g_job) return;  // (cancelled)
    g_job = nullptr;
    g_phase = r->path.empty() ? Phase::Idle : Phase::Ready;
    g_setup = r->path;
    g_wb->UpdateStatus();
    if (r->path.empty()) return g_wb->Notify(L"无法下载更新: " + r->err, 2);
    Install(false);
  }, [job] {
    if (job != g_job) return;
    g_job = nullptr;
    g_phase = Phase::Idle;
    g_wb->UpdateStatus();
    TellNoMemory(L"无法下载更新");
  });
}

// ---------------------------------------------------------------- installing
void LetGo() {
  if (g_hold) CloseHandle(std::exchange(g_hold, nullptr));
}
// The update does not take place: the windows closed for it come back.
void GiveUp(const wstring& why, Phase phase = Phase::Ready) {
  g_armed = false;
  g_job = nullptr;
  g_phase = phase;
  LetGo();
  OpenAgain(std::exchange(g_reopen, {}));
  g_wb->UpdateStatus();
  if (!why.empty()) g_wb->Notify(why, 1);
}

struct Closing {
  HANDLE hold = nullptr;
  std::vector<wstring> closed;
  bool refused = false;
};
// Asks one window to close and waits until its process has ended. (Worker) Nobody is hurried: the window may be asking
// about unsaved files.
bool CloseWindow_(HWND w, Job& job, Closing& c) {
  DWORD pid = 0;
  GetWindowThreadProcessId(w, &pid);
  HANDLE p = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;
  if (!p) return !IsWindow(w);
  ScopeExit close{[&] { CloseHandle(p); }};
  const wstring file = PathJoin(Dir(), Format(L"window-%lu-%lu.txt", GetCurrentProcessId(), pid));
  DeleteFileW(file.c_str());
  COPYDATASTRUCT cd{5, (DWORD)(file.size() * sizeof(wchar_t)), (void*)file.data()};
  DWORD_PTR res = 0;
  AllowSetForegroundWindow(pid);
  if (!SendMessageTimeoutW(w, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 20000, &res) || res != 1)
    return WaitForSingleObject(p, 3000) == WAIT_OBJECT_0;  // (closing by itself just now, or it will not)
  for (;;) {
    const bool ended = WaitForSingleObject(p, 100) == WAIT_OBJECT_0;
    string said;
    ReadAll(file, said);
    if (ended) {
      DeleteFileW(file.c_str());
      if (!said.empty() && said != "refused") c.closed.push_back(Widen(said));
      return true;
    }
    if (said == "refused" || job.cancel) return DeleteFileW(file.c_str()), false;
  }
}

// askedFor: the user clicked just now. Else the question comes up by itself after the download, perhaps while typing:
// Enter says no then, and the status bar keeps offering it.
void Install(bool askedFor) {
  if (g_phase != Phase::Ready || g_asking) return;
  std::vector<HWND> others = cli::Windows();
  std::erase(others, g_wb->hwnd);
  wstring q = L"安装 Glance " + g_rel.version + L"？\n\nGlance 会关闭，装好后自动重新打开，恢复现在的文件夹和标签页。";
  if (!others.empty()) q += Format(L"另外 %d 个窗口也会一起关闭并重新打开。", (int)others.size());
  q += L"\n\n有未保存的文件时会先询问是否保存；终端里正在运行的程序会结束。";
  g_asking = true;
  const int answer = g_wb->Ask(q, MB_OKCANCEL | MB_ICONQUESTION | (askedFor ? 0 : MB_DEFBUTTON2));
  g_asking = false;
  if (answer != IDOK || g_phase != Phase::Ready) return;
  others = cli::Windows();  // (as they are now)
  std::erase(others, g_wb->hwnd);
  auto job = g_job = std::make_shared<Job>();
  auto c = std::make_shared<Closing>();
  g_phase = Phase::Closing;
  g_reopen.clear();
  g_wb->UpdateStatus();
  StartJob([job, c, others, path = g_setup, size = g_rel.size, sha = g_rel.sha] {
    c->hold = OpenChecked(path, size, sha);
    if (!c->hold) return;
    for (HWND w : others)
      if (!CloseWindow_(w, *job, *c)) return c->refused = true, void();
  }, [job, c] {
    g_hold = c->hold;
    g_reopen = std::move(c->closed);
    if (!g_hold) return GiveUp(L"下载的安装文件已被改动或删除，请重新下载。", Phase::Idle);
    if (job->cancel) return GiveUp(L"已取消更新。");
    if (c->refused) return GiveUp(L"有 Glance 窗口没有关闭，更新已取消。");
    g_armed = true;
    PostMessageW(g_wb->hwnd, WM_CLOSE, 0, 0);
  }, [c] {
    g_hold = c->hold;
    g_reopen = std::move(c->closed);
    GiveUp(L"");
    TellNoMemory(L"无法安装更新");
  });
}

// ---------------------------------------------------------------- what the user sees
void ShowNotes() {
  DocPtr d = MakeTextDoc(L"更新内容 " + g_rel.version, "# Glance " + Narrow(g_rel.version) + "\n\n" + g_rel.notes, LangById(L"markdown"), true);
  g_wb->Docs().push_back(d);
  g_wb->OpenPreview(d, false);
}

void ShowRelease() {
  if (g_rel.version.empty()) return;
  std::vector<PickItem> items;
  auto add = [&](wchar_t icon, const wchar_t* label, const wstring& desc, std::function<void()> f) {
    PickItem it;
    it.icon = icon, it.label = label, it.desc = desc, it.accept = std::move(f);
    items.push_back(std::move(it));
  };
  const wstring version = g_rel.version;
  if (g_phase == Phase::Ready) add(ic::CloudDown, L"安装并重新打开", L"已下载并通过校验", [] { Install(true); });
  else if (Installed() && !g_rel.url.empty()) add(ic::CloudDown, L"下载并安装", FormatSize(g_rel.size) + L"，安装前会再确认", [] { Download(); });
  if (!Trim(Widen(g_rel.notes)).empty()) add(ic::Book, L"查看更新内容", L"", [] { ShowNotes(); });
  add(ic::LinkExternal, L"在浏览器中打开下载页", Installed() ? L"" : L"便携版不能直接更新，请下载安装包", [version] { OpenUrl(kPage + version); });
  add(ic::Close, L"跳过此版本", L"不再提示 " + version + L"，有更新的版本时再提示", [version] {
    settings::Set(L"update", L"skip", version);
    g_wb->UpdateStatus();
  });
  g_wb->quick->OpenList(L"有新版本 " + version + L"（当前 " + Widen(GLANCE_VER_STR) + L"）", std::move(items));
}

void Cancel() {
  if (!g_job) return;
  g_job->cancel = true;
  if (g_phase != Phase::Downloading) return;  // (the windows being closed: the worker says how far it got)
  g_job = nullptr;
  g_phase = Phase::Idle;
  g_wb->UpdateStatus();
  g_wb->Notify(L"已取消下载更新。");
}
}  // namespace

bool AutoDefault() { return Installed(); }

void Start() {
  const wstring latest = settings::Get(L"update", L"latest");
  if (Newer(latest)) {
    g_rel.version = latest;
    g_wb->UpdateStatus();
  }
  SetTimer(g_wb->hwnd, kTimer, 20 * 1000, job::UiTimer<OnTimer>);  // (never in the way of the start)
}

void RegisterCommands() {
  cmds::Add(L"help.checkUpdate", L"检查更新...", L"", [] {
    if (g_phase == Phase::Ready) return ShowRelease();
    if (g_phase != Phase::Idle) return g_wb->Notify(L"更新正在进行。");
    Check(true);
  });
}

void AddStatusItems(std::vector<StatusItem>& items) {
  if (g_rel.version.empty()) return;
  StatusItem it;
  it.icon = ic::CloudDown;
  if (g_phase == Phase::Downloading) {
    it.text = Format(L"正在下载更新 %d%%", g_job ? g_job->percent.load() : 0);
    it.tip = L"Glance " + g_rel.version + L"\n点击取消";
    it.onClick = [] { Cancel(); };
  } else if (g_phase == Phase::Closing) {
    it.text = L"正在关闭窗口以安装更新";
    it.tip = L"等待其他 Glance 窗口关闭\n点击取消";
    it.onClick = [] { Cancel(); };
  } else if (g_phase == Phase::Ready) {
    it.text = L"安装更新 " + g_rel.version;
    it.tip = L"已下载并通过校验，点击安装";
    it.onClick = [] { Install(true); };
  } else {
    if (g_rel.version == settings::Get(L"update", L"skip")) return;
    it.text = L"新版本 " + g_rel.version;
    it.tip = L"点击查看更新内容或安装";
    it.onClick = [] { g_rel.details ? ShowRelease() : Check(true); };
  }
  items.push_back(std::move(it));
}

LRESULT CloseRequested(const wstring& reply) {
  if (g_phase == Phase::Closing) return 0;  // (two windows at it at once)
  g_reply = reply;
  CreateDirectoryW(PathParent(reply).c_str(), nullptr);
  if (!WriteAtomic(reply, Narrow(ThisWindow()))) return g_reply.clear(), 0;
  PostMessageW(g_wb->hwnd, WM_CLOSE, 0, 0);
  return 1;
}

void CloseRefused() {
  if (!g_reply.empty()) WriteAtomic(std::exchange(g_reply, {}), "refused");
  if (g_armed) GiveUp(L"窗口没有关闭，更新已取消。");
}

void Closed() {
  if (!std::exchange(g_armed, false)) return;
  g_reopen.insert(g_reopen.begin(), ThisWindow());
  string list;
  for (auto& w : g_reopen) list += Narrow(w) + "\r\n";
  const wstring file = PathJoin(Dir(), Format(L"reopen-%lu.txt", GetCurrentProcessId()));
  WriteAtomic(file, list);
  // (g_hold stays open until this process ends: what was checked is what runs)
  if (Launch(g_setup, L"/S /UPDATE /D=" + QuoteArg(ExeDir()) + L" /REOPEN=" + QuoteArg(file))) return;
  MessageBoxW(nullptr, (L"无法启动安装程序，Glance 没有更新。\n\n" + g_setup).c_str(), L"Glance", MB_ICONERROR);
  OpenAgain(g_reopen);
}

wstring Remote(const wstring& arg) {
  if (arg == L"state") {
    static const wchar_t* const kPhase[] = {L"idle", L"downloading", L"ready", L"closing"};
    std::vector<StatusItem> items;
    AddStatusItems(items);
    return Format(L"phase=%s checking=%d version=%s details=%d installer=%d installed=%d auto=%d status=", kPhase[(int)g_phase], (int)g_checking,
                  g_rel.version.c_str(), (int)g_rel.details, (int)!g_rel.url.empty(), (int)Installed(), (int)Auto()) +
           (items.empty() ? L"" : items[0].text);
  }
  if (arg == L"click") {
    std::vector<StatusItem> items;
    AddStatusItems(items);
    if (items.empty()) return L"error: nothing in the status bar";
    return items[0].onClick(), L"";
  }
  if (arg == L"tick") return Tick(), L"";
  if (arg.rfind(L"source http://127.0.0.1:", 0) == 0) {  // (this machine only)
    g_source = arg.substr(7);
    g_files = g_source.substr(0, g_source.find(L'/', 8) + 1);
    return L"";
  }
  return L"error: update state|click|tick|source http://127.0.0.1:<port>/<path>";
}
}  // namespace update
