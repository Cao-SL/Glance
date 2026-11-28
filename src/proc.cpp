#include "proc.h"
#include "textio.h"

wstring QuoteArg(const wstring& a) {
  if (!a.empty() && a.find_first_of(L" \t\"&|<>^") == wstring::npos) return a;
  wstring r = L"\"";
  int bs = 0;
  for (wchar_t c : a) {
    if (c == L'\\') {
      bs++;
      continue;
    }
    if (c == L'"') r.append(bs * 2 + 1, L'\\');
    else r.append(bs, L'\\');
    bs = 0;
    r += c;
  }
  r.append(bs * 2, L'\\');
  r += L'"';
  return r;
}

static std::vector<wchar_t> GitEnvBlock() {
  std::vector<wchar_t> env;
  wchar_t* cur = GetEnvironmentStringsW();
  for (wchar_t* p = cur; *p; p += wcslen(p) + 1) {
    std::wstring_view kv(p);
    if (IStarts(kv, L"GIT_TERMINAL_PROMPT=") || IStarts(kv, L"GIT_OPTIONAL_LOCKS=")) continue;
    env.insert(env.end(), kv.begin(), kv.end());
    env.push_back(0);
  }
  FreeEnvironmentStringsW(cur);
  for (const wchar_t* add : {L"GIT_TERMINAL_PROMPT=0", L"GIT_OPTIONAL_LOCKS=0"}) {
    env.insert(env.end(), add, add + wcslen(add));
    env.push_back(0);
  }
  env.push_back(0);
  return env;
}

static void ReadPipe(HANDLE h, string* out) {
  char buf[65536];
  DWORD n;
  while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n) out->append(buf, n);
}

ProcResult RunCapture(const wstring& cmdline, const wstring& cwd, const string* input, bool gitEnv, DWORD timeoutMs) {
  ProcResult res;
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE outR, outW, errR, errW, inR = nullptr, inW = nullptr;
  if (!CreatePipe(&outR, &outW, &sa, 0)) return res;
  if (!CreatePipe(&errR, &errW, &sa, 0)) {
    CloseHandle(outR), CloseHandle(outW);
    return res;
  }
  SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);
  if (input) {
    CreatePipe(&inR, &inW, &sa, 0);
    SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
  } else {
    inR = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
  }
  STARTUPINFOW si{sizeof(si)};
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = outW;
  si.hStdError = errW;
  si.hStdInput = inR;
  PROCESS_INFORMATION pi{};
  wstring cmd = cmdline;
  std::vector<wchar_t> env;
  if (gitEnv) env = GitEnvBlock();
  BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                           gitEnv ? env.data() : nullptr, cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
  CloseHandle(outW);
  CloseHandle(errW);
  if (inR) CloseHandle(inR);
  if (!ok) {
    res.err = Narrow(LastErrorText(GetLastError()));
    CloseHandle(outR), CloseHandle(errR);
    if (inW) CloseHandle(inW);
    return res;
  }
  std::thread errThread(ReadPipe, errR, &res.err);
  std::thread inThread;
  if (input && inW) {
    inThread = std::thread([inW, input] {
      DWORD w;
      size_t done = 0;
      while (done < input->size() && WriteFile(inW, input->data() + done, (DWORD)std::min<size_t>(input->size() - done, 1 << 20), &w, nullptr))
        done += w;
      CloseHandle(inW);
    });
  }
  ReadPipe(outR, &res.out);
  if (WaitForSingleObject(pi.hProcess, timeoutMs) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
  errThread.join();
  if (inThread.joinable()) inThread.join();
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  res.code = (int)code;
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  CloseHandle(outR);
  CloseHandle(errR);
  return res;
}

void RunAsync(const wstring& cmdline, const wstring& cwd, std::function<void(ProcResult)> done, bool gitEnv) {
  std::thread([=] {
    ProcResult r = RunCapture(cmdline, cwd, nullptr, gitEnv);
    if (done) RunOnUI([done, r = std::move(r)]() mutable { done(std::move(r)); });
  }).detach();
}

wstring FindExe(const wstring& name) {
  wchar_t buf[MAX_PATH * 2];
  if (SearchPathW(nullptr, name.c_str(), L".exe", (DWORD)std::size(buf), buf, nullptr)) return buf;
  auto tryp = [](const wstring& p) { return IsFile(p) ? p : wstring(); };
  wchar_t pf[MAX_PATH] = L"C:\\Program Files";
  GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
  wstring r;
  if (IEq(name, L"git"))
    for (auto& base : {wstring(pf), wstring(L"E:\\DevTools"), wstring(L"D:\\Program Files")})
      if (!(r = tryp(base + L"\\Git\\cmd\\git.exe")).empty()) return r;
  if (IEq(name, L"bash"))
    for (auto& base : {wstring(pf), wstring(L"E:\\DevTools"), wstring(L"D:\\Program Files")})
      if (!(r = tryp(base + L"\\Git\\bin\\bash.exe")).empty()) return r;
  if (IEq(name, L"pwsh"))
    if (!(r = tryp(wstring(pf) + L"\\PowerShell\\7\\pwsh.exe")).empty()) return r;
  return {};
}

const wstring& GitExe() {
  static wstring git = [] {
    wstring g = FindExe(L"git");
    return g.empty() ? wstring(L"git.exe") : g;
  }();
  return git;
}

wstring GitCmd(const wstring& args) {
  return QuoteArg(GitExe()) + L" -c core.quotepath=false -c color.ui=false -c i18n.logOutputEncoding=utf-8 " + args;
}

ProcResult Git(const wstring& cwd, const wstring& args, const string* input) {
  return RunCapture(GitCmd(args), cwd, input, true);
}

void GitAsync(const wstring& cwd, const wstring& args, std::function<void(ProcResult)> done) {
  RunAsync(GitCmd(args), cwd, std::move(done), true);
}
