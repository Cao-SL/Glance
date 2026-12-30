#include "mdnet.h"

#include <winhttp.h>

#include <atomic>

#include "settings.h"
#include "textio.h"

namespace mdnet {
namespace {

constexpr size_t kMaxBytes = 32u << 20;
constexpr uint64_t kFreshMs = 10 * 60 * 1000;             // a downloaded image is asked for again after this
constexpr uint64_t kKeepMs = 7ull * 24 * 3600 * 1000;     // cache files older than this are deleted at start
constexpr DWORD kTotalMs = 60000;                         // a whole download, however slowly it trickles in

std::atomic<bool> g_on{true};
std::mutex g_mu;
std::unordered_map<wstring, std::shared_ptr<const wstring>> g_src;  // lower-case cache path -> its source

const wstring& Dir() {
  static const wstring dir = [] {
    wchar_t tmp[MAX_PATH + 1] = L"";
    GetTempPathW(MAX_PATH, tmp);
    return wstring(tmp) + L"glance-images";
  }();
  return dir;
}

bool IsData(const wstring& s) { return IStarts(s, L"data:"); }

// milliseconds since the file was written; false when there is none (or it is empty)
bool FileAge(const wstring& path, uint64_t& age) {
  WIN32_FILE_ATTRIBUTE_DATA fa{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) || (!fa.nFileSizeLow && !fa.nFileSizeHigh)) return false;
  FILETIME nowFt;
  GetSystemTimeAsFileTime(&nowFt);
  uint64_t now = (uint64_t)nowFt.dwHighDateTime << 32 | nowFt.dwLowDateTime;
  uint64_t t = (uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32 | fa.ftLastWriteTime.dwLowDateTime;
  age = now > t ? (now - t) / 10000 : 0;
  return true;
}

int Hex1(int c) {
  return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

string Unpercent(std::string_view s) {
  string o;
  o.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    int a, b;
    if (s[i] == '%' && i + 2 < s.size() && (a = Hex1(s[i + 1])) >= 0 && (b = Hex1(s[i + 2])) >= 0) o += (char)(a * 16 + b), i += 2;
    else o += s[i];
  }
  return o;
}

string Unbase64(std::string_view s) {
  string o;
  o.reserve(s.size() * 3 / 4);
  uint32_t acc = 0;
  int bits = 0;
  for (char c : s) {
    int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
            : c == '+' || c == '-' ? 62 : c == '/' || c == '_' ? 63 : -1;
    if (c == '=') break;
    if (v < 0) continue;  // (line breaks)
    acc = acc << 6 | (uint32_t)v;
    if ((bits += 6) >= 8) bits -= 8, o += (char)(acc >> bits & 0xFF);
  }
  return o;
}

bool DecodeData(const wstring& src, string& out) {
  size_t comma = src.find(L',');
  if (comma == wstring::npos) return false;
  bool b64 = Lower(src.substr(0, comma)).find(L";base64") != wstring::npos;
  string body = Unpercent(Narrow(src.substr(comma + 1)));
  out = b64 ? Unbase64(body) : body;
  return !out.empty();
}

// Spaces and characters outside ASCII percent-encoded as UTF-8 (what is encoded already stays as it is)
wstring EscapeUrl(const wstring& url) {
  size_t hash = url.find(L'#');
  string u = Narrow(url.substr(0, hash));
  wstring o;
  size_t scheme = u.find("://");
  size_t pathAt = u.find_first_of("/?", scheme == string::npos ? 0 : scheme + 3);
  if (pathAt == string::npos) pathAt = u.size();
  o = Widen(std::string_view(u).substr(0, pathAt));  // (an international host name is left to WinHTTP)
  for (size_t i = pathAt; i < u.size(); i++) {
    unsigned char c = (unsigned char)u[i];
    if (c <= 0x20 || c >= 0x7F || c == '"' || c == '<' || c == '>' || c == '\\') o += Format(L"%%%02X", c);
    else o += (wchar_t)c;
  }
  return o;
}

struct Http {
  HINTERNET h = nullptr;
  explicit Http(HINTERNET x = nullptr) : h(x) {}
  ~Http() {
    if (h) WinHttpCloseHandle(h);
  }
  Http(const Http&) = delete;
  Http& operator=(const Http&) = delete;
};

HINTERNET Session() {
  static HINTERNET s = [] {
    HINTERNET h = WinHttpOpen(L"Mozilla/5.0 (compatible; Glance)", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    if (h) {
      WinHttpSetTimeouts(h, 10000, 10000, 15000, 20000);
      DWORD gz = WINHTTP_DECOMPRESSION_FLAG_ALL;
      WinHttpSetOption(h, WINHTTP_OPTION_DECOMPRESSION, &gz, sizeof(gz));
    }
    return h;
  }();
  return s;
}

bool Download(const wstring& src, string& out, wstring& err, bool& retry) {
  retry = true;
  wstring url = EscapeUrl(IStarts(src, L"//") ? L"https:" + src : src);
  URL_COMPONENTS uc{sizeof(uc)};
  uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = (DWORD)-1;
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || !uc.dwHostNameLength) {
    err = L"网址无效";
    return retry = false;
  }
  wstring host(uc.lpszHostName, uc.dwHostNameLength);
  wstring path = wstring(uc.lpszUrlPath, uc.dwUrlPathLength) + wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);
  if (path.empty() || path[0] != L'/') path = L"/" + path;
  auto fail = [&] {
    DWORD e = GetLastError();
    err = e == ERROR_WINHTTP_NAME_NOT_RESOLVED ? L"找不到服务器 " + host
          : e == ERROR_WINHTTP_TIMEOUT         ? L"连接超时"
          : e == ERROR_WINHTTP_SECURE_FAILURE  ? L"服务器证书无效"
                                               : L"无法连接 " + host;
    return false;
  };
  if (!Session()) return fail();
  Http con(WinHttpConnect(Session(), host.c_str(), uc.nPort, 0));
  if (!con.h) return fail();
  const wchar_t* accept[] = {L"image/*", L"*/*", nullptr};
  Http req(WinHttpOpenRequest(con.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, accept,
                              uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0));
  if (!req.h) return fail();
  // no cookies, and never the Windows account's credentials to a server a document names
  DWORD off = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
  WinHttpSetOption(req.h, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof(off));
  if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) || !WinHttpReceiveResponse(req.h, nullptr))
    return fail();
  DWORD status = 0, n = sizeof(status);
  WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &n, nullptr);
  if (status != 200) {
    err = Format(L"HTTP %lu", status);
    retry = status == 429 || status >= 500;
    return false;
  }
  uint64_t start = GetTickCount64();
  out.clear();
  for (;;) {
    char buf[32768];
    DWORD got = 0;
    if (!WinHttpReadData(req.h, buf, sizeof(buf), &got)) return fail();
    if (!got) break;
    out.append(buf, got);
    if (out.size() > kMaxBytes) {
      err = L"图片超过 32 MB";
      return retry = false;
    }
    if (GetTickCount64() - start > kTotalMs) {
      err = L"下载超时";
      return false;
    }
  }
  if (out.empty()) {
    err = L"服务器没有返回内容";
    return false;
  }
  return true;
}

}  // namespace

void Init() {
  static bool done = false;
  if (done) return;
  done = true;
  g_on = settings::GetBool(L"markdown", L"remoteImages", true);
  StartJob([] {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((Dir() + L"\\*.img").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
      uint64_t age;
      wstring p = Dir() + L"\\" + fd.cFileName;
      if (!FileAge(p, age) || age > kKeepMs) DeleteFileW(p.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }, kNoMemQuiet);
}

bool Enabled() { return g_on; }

void SetEnabled(bool on) {
  g_on = on;
  settings::SetBool(L"markdown", L"remoteImages", on);
}

wstring PathFor(const wstring& src) {
  bool data = IsData(src);
  if (!data && !(g_on && (IStarts(src, L"http://") || IStarts(src, L"https://") || IStarts(src, L"//")))) return {};
  uint64_t a = 14695981039346656037ull, b = 0x9E3779B97F4A7C15ull;
  for (wchar_t c : src) a = (a ^ c) * 1099511628211ull, b = (b ^ c) * 0xC2B2AE3D27D4EB4Full, b ^= b >> 29;
  wstring path = Dir() + Format(L"\\%016llx%016llx.img", (unsigned long long)a, (unsigned long long)b);
  uint64_t age;
  if (data && FileAge(path, age) && age < kKeepMs / 2) return path;  // (written already: the text need not be kept)
  std::lock_guard<std::mutex> l(g_mu);
  auto& e = g_src[Lower(path)];
  if (!e) e = std::make_shared<const wstring>(src);
  return path;
}

bool IsCachePath(const wstring& path) {
  const wstring& d = Dir();
  return path.size() > d.size() && path[d.size()] == L'\\' && IStarts(path, d.c_str());
}

bool Fetch(const wstring& path, wstring& err, bool& retry) {
  retry = false;
  wstring key = Lower(path);
  std::shared_ptr<const wstring> src;
  {
    std::lock_guard<std::mutex> l(g_mu);
    if (auto it = g_src.find(key); it != g_src.end()) src = it->second;
  }
  uint64_t age = 0;
  bool have = FileAge(path, age);
  if (have && (!src || age < (IsData(*src) ? kKeepMs / 2 : kFreshMs))) return true;
  if (!src) {
    err = L"缓存已被清除，请重新打开预览";
    return false;
  }
  string bytes;
  bool data = IsData(*src);
  if (data) {
    if (!DecodeData(*src, bytes)) {
      err = L"data: 内容无效";
      return false;
    }
  } else if (!Download(*src, bytes, err, retry)) {
    return have;  // (offline: what was downloaded before)
  }
  CreateDirectoryW(Dir().c_str(), nullptr);
  if (!WriteAtomic(path, bytes)) {
    err = L"无法写入缓存 " + path;
    return have;
  }
  if (data) {
    std::lock_guard<std::mutex> l(g_mu);
    g_src.erase(key);
  }
  return true;
}

bool LooksLikeSvg(const wstring& path) {
  string head;
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  head.resize(4096);
  DWORD n = 0;
  ReadFile(h, head.data(), (DWORD)head.size(), &n, nullptr);
  CloseHandle(h);
  head.resize(n);
  if (head.compare(0, 3, "\xEF\xBB\xBF") == 0) head.erase(0, 3);
  size_t a = head.find_first_not_of(" \t\r\n");
  if (a == string::npos || head[a] != '<') return false;
  for (auto& c : head) c = (char)tolower((unsigned char)c);
  size_t svg = head.find("<svg"), html = std::min(head.find("<html"), head.find("<!doctype html"));
  return svg != string::npos && svg < html;
}

}  // namespace mdnet
