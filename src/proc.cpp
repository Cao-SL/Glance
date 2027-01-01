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

static std::vector<wchar_t> GitEnvBlock(const std::vector<wstring>* extra) {
  std::vector<wchar_t> env;
  wchar_t* cur = GetEnvironmentStringsW();
  for (wchar_t* p = cur; *p; p += wcslen(p) + 1) {
    std::wstring_view kv(p);
    if (IStarts(kv, L"GIT_TERMINAL_PROMPT=") || IStarts(kv, L"GIT_OPTIONAL_LOCKS=") || IStarts(kv, L"GIT_EDITOR=") ||
        IStarts(kv, L"GIT_SEQUENCE_EDITOR="))
      continue;
    bool replaced = false;
    if (extra)
      for (auto& e : *extra)
        if (size_t eq = e.find(L'='); eq != wstring::npos && IStarts(kv, std::wstring_view(e).substr(0, eq + 1))) replaced = true;
    if (replaced) continue;
    env.insert(env.end(), kv.begin(), kv.end());
    env.push_back(0);
  }
  FreeEnvironmentStringsW(cur);
  // No hidden git may open an editor (it would wait, unseen, for a window nobody can find): where git wants one
  // (continuing a rebase, a merge message) it gets `true`, which accepts the prepared text.
  for (const wchar_t* add : {L"GIT_TERMINAL_PROMPT=0", L"GIT_OPTIONAL_LOCKS=0", L"GIT_EDITOR=true", L"GIT_SEQUENCE_EDITOR=true"}) {
    std::wstring_view a(add);
    bool given = false;  // (a variable `extra` sets replaces these too: a block with both would give the first)
    if (extra)
      for (auto& e : *extra) given = given || IStarts(e, a.substr(0, a.find(L'=') + 1));
    if (given) continue;
    env.insert(env.end(), add, add + wcslen(add));
    env.push_back(0);
  }
  if (extra)
    for (auto& e : *extra) {
      env.insert(env.end(), e.begin(), e.end());
      env.push_back(0);
    }
  env.push_back(0);
  return env;
}

// (without memory for it the rest is read and dropped: the process is not to hang on a full pipe)
static void ReadPipe(HANDLE h, string* out, std::atomic<bool>* lost) {
  char buf[65536];
  DWORD n;
  while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n)
    if (!*lost && !job::Try([&] { out->append(buf, n); })) *lost = true;
}

static bool NoMemoryError(DWORD e) {
  return e == ERROR_NOT_ENOUGH_MEMORY || e == ERROR_OUTOFMEMORY || e == ERROR_COMMITMENT_LIMIT || e == ERROR_NO_SYSTEM_RESOURCES;
}

namespace {
struct Handles {  // closed on every way out
  std::vector<HANDLE> h;
  Handles() { h.reserve(16); }
  ~Handles() {
    for (HANDLE x : h) CloseHandle(x);
  }
  void Add(HANDLE x) {
    if (x && x != INVALID_HANDLE_VALUE) h.push_back(x);
  }
  void Close(HANDLE x) {
    if (auto it = std::find(h.begin(), h.end(), x); it != h.end()) h.erase(it), CloseHandle(x);
  }
};
}  // namespace

// Starts a process that inherits exactly its own standard handles. Runs started at the same time on other threads
// (refreshes of several repositories, a commit during one) make inheritable pipe ends too: inheriting those would
// keep their pipes open, and their readers waiting, until this process ends.
static BOOL StartChild(wstring& cmd, DWORD flags, void* env, const wstring& cwd, HANDLE in, HANDLE out, HANDLE err,
                       PROCESS_INFORMATION* pi) {
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(si);
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = in;
  si.StartupInfo.hStdOutput = out;
  si.StartupInfo.hStdError = err;
  HANDLE list[3];
  DWORD n = 0;
  for (HANDLE h : {in, out, err})
    if (h && h != INVALID_HANDLE_VALUE && std::find(list, list + n, h) == list + n) list[n++] = h;
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::vector<BYTE> buf(size ? size : 1);
  auto attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)buf.data();
  bool inited = n && size && InitializeProcThreadAttributeList(attrs, 1, 0, &size);
  bool listed = inited && UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, n * sizeof(HANDLE),
                                                    nullptr, nullptr);
  // (without the list, as before: every inheritable handle)
  if (listed) si.lpAttributeList = attrs, flags |= EXTENDED_STARTUPINFO_PRESENT;
  BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags, env, cwd.empty() ? nullptr : cwd.c_str(),
                           &si.StartupInfo, pi);
  if (!ok && listed) {  // (a list the system refuses: started as before)
    si.lpAttributeList = nullptr;
    ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags & ~EXTENDED_STARTUPINFO_PRESENT, env,
                        cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, pi);
  }
  if (inited) DeleteProcThreadAttributeList(attrs);
  return ok;
}

namespace {
// A thread doing blocking I/O on one pipe. fin() is signalled once it has ended; Stop() ends the ReadFile /
// WriteFile it is blocked in (a process holding the other end may never close it).
class PipeWorker {
 public:
  template <class F>
  explicit PipeWorker(F f) : fin_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
    t_ = job::Thread([this, f]() mutable {
      f();
      if (fin_) SetEvent(fin_);
    });
    if (!t_.joinable() && fin_) SetEvent(fin_);
  }
  PipeWorker(const PipeWorker&) = delete;
  PipeWorker& operator=(const PipeWorker&) = delete;
  ~PipeWorker() {
    Stop();
    t_.join();
    if (fin_) CloseHandle(fin_);
  }
  bool Started() const { return t_.joinable(); }
  HANDLE fin() const { return fin_; }
  void Stop() {
    // (a cancel that comes before the thread is in its blocking call is lost: repeated until it has ended)
    while (fin_ && WaitForSingleObject(fin_, 0) == WAIT_TIMEOUT) {
      CancelSynchronousIo(t_.native_handle());
      WaitForSingleObject(fin_, 20);
    }
  }

 private:
  HANDLE fin_;
  job::Thread t_;
};
}  // namespace

// A local git run may take long (a big checkout, a slow hook): it is not cut short like a hung one.
constexpr DWORD kGitTimeoutMs = 10 * 60 * 1000;

ProcResult RunCapture(const wstring& cmdline, const wstring& cwd, const string* input, bool gitEnv, DWORD timeoutMs,
                      const std::vector<wstring>* extraEnv) {
  ProcResult res;
  Handles own;
  std::atomic<bool> lost{false};
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE outR, outW, errR, errW, inR = nullptr, inW = nullptr;
  if (!CreatePipe(&outR, &outW, nullptr, 0)) return res;
  own.Add(outR), own.Add(outW);
  if (!CreatePipe(&errR, &errW, nullptr, 0)) return res;
  own.Add(errR), own.Add(errW);
  SetHandleInformation(outW, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
  SetHandleInformation(errW, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
  if (input) {
    if (CreatePipe(&inR, &inW, nullptr, 0)) SetHandleInformation(inR, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    else inR = inW = nullptr;
  } else {
    inR = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
  }
  own.Add(inR), own.Add(inW);
  // The process and what it starts (hooks, credential helpers) run in a job, so a run that has to be ended is ended
  // as a whole (nothing may break away: MSYS shells running hooks would). Not killed on close: what a hook
  // deliberately left running in the background, without our pipes, keeps running.
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  own.Add(job);
  PROCESS_INFORMATION pi{};
  wstring cmd = cmdline;
  std::vector<wchar_t> env;
  if (gitEnv) env = GitEnvBlock(extraEnv);
  // suspended until it is in the job: nothing it starts can escape it
  BOOL ok = StartChild(cmd, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED, gitEnv ? env.data() : nullptr,
                       cwd, inR, outW, errW, &pi);
  const DWORD startError = ok ? 0 : GetLastError();
  own.Close(outW);
  own.Close(errW);
  own.Close(inR);
  if (!ok) {
    if (NoMemoryError(startError)) throw std::bad_alloc();
    res.err = Narrow(LastErrorText(startError));
    return res;
  }
  own.Add(pi.hProcess), own.Add(pi.hThread);
  if (job && !AssignProcessToJobObject(job, pi.hProcess)) own.Close(job), job = nullptr;
  bool timedOut = false;
  {
    PipeWorker outT([outR, &res, &lost] { ReadPipe(outR, &res.out, &lost); });
    PipeWorker errT([errR, &res, &lost] { ReadPipe(errR, &res.err, &lost); });
    std::optional<PipeWorker> inT;
    if (input && inW)
      inT.emplace([inW, input, &own] {
        DWORD w;
        size_t done = 0;
        while (done < input->size() &&
               WriteFile(inW, input->data() + done, (DWORD)std::min<size_t>(input->size() - done, 1 << 20), &w, nullptr))
          done += w;
        own.Close(inW);
      });
    // (it has not run a single instruction yet: ended before it could do anything)
    if (!outT.Started() || !errT.Started() || (inT && !inT->Started())) {
      TerminateProcess(pi.hProcess, 1);
      throw std::bad_alloc();
    }
    ResumeThread(pi.hThread);
    if (WaitForSingleObject(pi.hProcess, timeoutMs) == WAIT_TIMEOUT) {
      timedOut = true;
      if (job) TerminateJobObject(job, 1);
      else TerminateProcess(pi.hProcess, 1);
      WaitForSingleObject(pi.hProcess, 5000);
    }
    // What it wrote is in the pipes, which end when the last process holding them does. A process the run left
    // behind still holding them (a hook's background child) would make this wait forever: it belongs to the run
    // and is ended with what else of the run is left.
    HANDLE fins[2] = {outT.fin(), errT.fin()};
    if (WaitForMultipleObjects(2, fins, TRUE, 2000) == WAIT_TIMEOUT && job) {
      TerminateJobObject(job, 1);
      WaitForMultipleObjects(2, fins, TRUE, 2000);
    }
    // (leaving the block stops what still blocks: a pipe held outside the job, stdin nobody reads)
  }
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  res.code = timedOut || code == STILL_ACTIVE ? 1 : (int)code;
  if (timedOut)
    res.err += Narrow(Format(L"\n(运行超过 %u 秒没有结束，已被终止)\n", (unsigned)(timeoutMs / 1000)));
  if (lost) throw std::bad_alloc();
  return res;
}

bool TellNoMemory(const ProcResult& r, const wchar_t* what) {
  if (r.code != kProcNoMemory) return false;
  TellNoMemory(what);
  return true;
}
ProcResult NoMemoryResult() { return {kProcNoMemory, "", Narrow(kNoMemText)}; }

void RunAsync(const wstring& cmdline, const wstring& cwd, std::function<void(ProcResult)> done, bool gitEnv) {
  auto r = std::make_shared<ProcResult>();
  StartJob([=] { *r = RunCapture(cmdline, cwd, nullptr, gitEnv, kGitTimeoutMs); },
           [done, r] {
             if (done) done(std::move(*r));
           },
           [done] {
             if (done) done(NoMemoryResult());
           });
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
  return RunCapture(GitCmd(args), cwd, input, true, kGitTimeoutMs);
}

ProcResult Git(const wstring& cwd, const wstring& args, const string* input, const std::vector<wstring>& env) {
  return RunCapture(GitCmd(args), cwd, input, true, kGitTimeoutMs, &env);
}

void GitAsync(const wstring& cwd, const wstring& args, std::function<void(ProcResult)> done) {
  RunAsync(GitCmd(args), cwd, std::move(done), true);
}

ProcResult RunCancellable(const wstring& cmdline, const wstring& cwd, const std::atomic<bool>& cancel,
                          std::function<void(const char* data, size_t n, bool err)> onOutput, DWORD timeoutMs, bool keepOut) {
  ProcResult res;
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  Handles own;
  std::atomic<bool> lost{false};
  HANDLE outR, outW, errR, errW;
  if (!CreatePipe(&outR, &outW, nullptr, 0)) return res;
  own.Add(outR), own.Add(outW);
  if (!CreatePipe(&errR, &errW, nullptr, 0)) return res;
  own.Add(errR), own.Add(errW);
  SetHandleInformation(outW, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
  SetHandleInformation(errW, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
  HANDLE inR = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  own.Add(inR), own.Add(job);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
  }
  PROCESS_INFORMATION pi{};
  wstring cmd = cmdline;
  std::vector<wchar_t> env = GitEnvBlock(nullptr);
  // suspended until it is in the job: nothing it starts can escape the job
  BOOL ok = StartChild(cmd, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED, env.data(), cwd, inR, outW,
                       errW, &pi);
  const DWORD startError = ok ? 0 : GetLastError();
  own.Close(outW);
  own.Close(errW);
  own.Close(inR);
  if (!ok) {
    if (NoMemoryError(startError)) throw std::bad_alloc();
    res.err = Narrow(LastErrorText(startError));
    return res;
  }
  own.Add(pi.hProcess), own.Add(pi.hThread);
  if (job) AssignProcessToJobObject(job, pi.hProcess);
  std::mutex mu;
  auto pump = [&](HANDLE h, string* out, bool err) {
    char buf[16384];
    DWORD n;
    while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n) {
      std::lock_guard lk(mu);
      if (lost) continue;  // (read and dropped)
      if (!job::Try([&] {
            if (err || keepOut) out->append(buf, n);
            if (onOutput) onOutput(buf, n, err);
          }))
        lost = true;
    }
  };
  job::Thread errThread([&] { pump(errR, &res.err, true); });
  job::Thread outThread([&] { pump(outR, &res.out, false); });
  if (!errThread.joinable() || !outThread.joinable()) {  // (it has not run yet)
    TerminateProcess(pi.hProcess, 1);
    throw std::bad_alloc();
  }
  ResumeThread(pi.hThread);
  uint64_t start = NowMs();
  bool cancelled = false;
  while (WaitForSingleObject(pi.hProcess, 100) == WAIT_TIMEOUT) {
    if (cancel || NowMs() - start > timeoutMs) {
      cancelled = cancel;
      if (job) TerminateJobObject(job, 1);
      else TerminateProcess(pi.hProcess, 1);
      WaitForSingleObject(pi.hProcess, 5000);
      break;
    }
  }
  // what git started and left behind would hold the pipes open
  if (job) TerminateJobObject(job, 1);
  outThread.join();
  errThread.join();
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  res.code = cancelled ? kProcCancelled : (int)code;
  if (lost) throw std::bad_alloc();
  return res;
}
