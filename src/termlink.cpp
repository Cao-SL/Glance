// OSC 8 links of terminal output: what an address points to, how it is shown before it is opened, and opening it. The
// address comes from any program (or from a file that was printed), and the text it is under can say something else:
// only web and mail addresses go to the browser and only files of this computer are opened, in Glance. Nothing is run.
#include "terminal_impl.h"

#include "workbench.h"

static bool Digit(wchar_t c) { return c >= L'0' && c <= L'9'; }

// "12", "L12", "12:5", "12,5", "L12C5", "L12-L20" (the first line of a range)
static bool LineOf(const wstring& s, int& line, int& col) {
  size_t i = 0;
  auto num = [&](int& out) {
    size_t b = i;
    while (i < s.size() && Digit(s[i])) i++;
    if (i == b || i - b > 9) return false;
    out = _wtoi(s.substr(b, i - b).c_str());
    return true;
  };
  int l = -1, c = -1, end;
  if (i < s.size() && (s[i] == L'L' || s[i] == L'l')) i++;
  if (!num(l)) return false;
  if (i < s.size() && wcschr(L":,Cc", s[i])) {
    i++;
    if (!num(c)) return false;
  }
  if (i < s.size() && s[i] == L'-') {
    i++;
    if (i < s.size() && (s[i] == L'L' || s[i] == L'l')) i++;
    if (!num(end)) return false;
    if (i < s.size() && wcschr(L":,Cc", s[i])) {
      i++;
      if (!num(end)) return false;
    }
  }
  if (i != s.size()) return false;
  line = l, col = c;
  return true;
}

static bool OwnHost(const wstring& host) {
  if (host.empty() || IEq(host, L"localhost")) return true;
  for (auto kind : {ComputerNameNetBIOS, ComputerNameDnsHostname, ComputerNameDnsFullyQualified}) {
    wchar_t name[256];
    DWORD n = 256;
    if (GetComputerNameExW(kind, name, &n) && IEq(host, name)) return true;
  }
  return false;
}

UriTarget ParseUri(std::string_view uri) {
  UriTarget t;
  size_t colon = uri.find(':');
  if (colon == uri.npos) return t;
  const wstring scheme = Lower(Widen(uri.substr(0, colon)));
  std::string_view rest = uri.substr(colon + 1);
  if (scheme == L"mailto" || ((scheme == L"http" || scheme == L"https") && rest.starts_with("//") && rest.size() > 2)) {
    t.kind = UriTarget::Web;
    t.text = scheme + L":";
    // (characters no address may hold: a quote would end the argument of the browser's command line)
    for (wchar_t c : Widen(rest)) {
      if (c <= 0x20 || c == 0x7F || wcschr(L"\"<>\\^`{|}", c)) t.text += Format(L"%%%02X", c);
      else t.text += c;
    }
    return t;
  }
  if (scheme != L"file" || !rest.starts_with('/')) return t;
  // file://<host>/<path>, file:///<path>, file:/<path>
  std::string_view host;
  if (rest.starts_with("//")) {
    rest.remove_prefix(2);
    size_t slash = rest.find('/');
    if (slash == rest.npos) return t;
    host = rest.substr(0, slash);
    rest = rest.substr(slash);
  }
  if (size_t hash = rest.rfind('#'); hash != rest.npos) {
    // (a tool that does not encode its paths: C:/src/C#/a.cs has no fragment)
    if (LineOf(Widen(rest.substr(hash + 1)), t.line, t.col) || rest.find('/', hash) == rest.npos) rest = rest.substr(0, hash);
  }
  rest = rest.substr(0, rest.find('?'));
  string raw;
  auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; };
  for (size_t i = 0; i < rest.size(); i++) {
    if (rest[i] == '%' && i + 2 < rest.size() && hex(rest[i + 1]) >= 0 && hex(rest[i + 2]) >= 0) {
      raw += (char)(hex(rest[i + 1]) * 16 + hex(rest[i + 2]));
      i += 2;
    } else raw += rest[i];
  }
  wstring p = Widen(raw);
  for (wchar_t c : p)
    if (c < 0x20 || wcschr(L"*?\"<>", c)) return t;
  std::replace(p.begin(), p.end(), L'/', L'\\');
  const wstring server = Widen(host);
  if (!OwnHost(server) || p.starts_with(L"\\\\")) {
    if (server.find_first_of(L".?") == 0) return t;  // (\\.\ and \\?\ name devices)
    t.kind = UriTarget::Remote;
    t.text = p.starts_with(L"\\\\") ? p : L"\\\\" + server + p;
    if (t.text.starts_with(L"\\\\.") || t.text.starts_with(L"\\\\?")) t.kind = UriTarget::Other;
    return t;
  }
  if (p.size() >= 3 && iswalpha(p[1]) && (p[2] == L':' || p[2] == L'|')) {
    p.erase(0, 1);
    p[1] = L':';
  } else if (p.size() >= 3 && iswalpha(p[1]) && p[2] == L'\\') {  // Git Bash: /c/dir
    p = wstring(1, p[1]) + L":" + p.substr(2);
  } else return t;
  // file.c:12:5 (as many tools print it)
  if (t.line < 0) {
    int nums[2], cnt = 0;
    while (cnt < 2) {
      size_t c = p.rfind(L':');
      if (c < 2 || c == wstring::npos || c + 1 == p.size() || p.size() - c > 10 || !std::all_of(p.begin() + c + 1, p.end(), Digit)) break;
      nums[cnt++] = _wtoi(p.c_str() + c + 1);
      p.resize(c);
    }
    if (cnt == 1) t.line = nums[0];
    else if (cnt == 2) t.line = nums[1], t.col = nums[0];
  }
  if (p.find(L':', 2) != wstring::npos) return t;  // (another stream of the file)
  t.kind = UriTarget::File;
  t.text = p;
  return t;
}

wstring UriTip(std::string_view uri) {
  UriTarget t = ParseUri(uri);
  wstring s = t.kind == UriTarget::File ? CleanText(Narrow(t.text), 1000) : CleanText(uri, 1000);
  if (s.size() > 300) s = s.substr(0, 220) + L" … " + s.substr(s.size() - 60);  // (the host is at the start)
  if (t.kind == UriTarget::File && t.line > 0) s += t.col > 0 ? Format(L":%d:%d", t.line, t.col) : Format(L":%d", t.line);
  if (t.kind == UriTarget::Other) return s + L"\n不支持打开这种链接";
  return s + L"\nCtrl+单击打开";
}

void OpenUri(const string& uri) {
  UriTarget t = ParseUri(uri);
  if (t.kind == UriTarget::Web) return OpenUrl(t.text);
  // Asking another computer for a file also tells it who is logged on here: only where the user works on it anyway.
  if (t.kind == UriTarget::Remote && !(g_wb->root.starts_with(L"\\\\") && PathUnder(NormPath(t.text), g_wb->root)))
    return g_wb->Notify(L"没有打开其他计算机上的文件: " + CleanText(Narrow(t.text), 200), 1);
  if (t.kind == UriTarget::Other) return g_wb->Notify(L"不支持打开这种链接: " + CleanText(uri, 200), 1);
  auto attr = std::make_shared<DWORD>(INVALID_FILE_ATTRIBUTES);
  RunSoon([attr, p = t.text] { *attr = GetFileAttributesW(p.c_str()); },
          [attr, t] {
            if (*attr == INVALID_FILE_ATTRIBUTES) g_wb->Notify(L"文件不存在: " + t.text, 2);
            else if (*attr & FILE_ATTRIBUTE_DIRECTORY) g_wb->Notify(L"链接指向文件夹，没有打开: " + t.text, 1);  // (a folder would replace the open one)
            else g_wb->OpenFile(t.text, t.line > 0 ? t.line : -1, t.col > 0 ? t.col : -1);
          },
          [] { TellNoMemory(L"无法打开链接"); });
}
