// Entry point: single-instance handoff, remote control CLI, startup and the message loop.
#include <objbase.h>
#include <dbghelp.h>
#include <psapi.h>

#include <csignal>
#include <cstdio>

#include "base.h"
#include "cli.h"
#include "gfx.h"
#include "jumplist.h"
#include "settings.h"
#include "textio.h"
#include "update.h"
#include "workbench.h"

extern "C" int Scintilla_RegisterClasses(void* hInstance);
extern "C" int Scintilla_ReleaseResources();

namespace {
string FormatA(const char* fmt, ...) {
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  return buf;
}

wchar_t g_crashLog[1024];  // crash.log next to the settings file

// The bare addresses, with nothing but the stack: the log below needs memory, and that may be what there was none of.
void CrashBare(const EXCEPTION_POINTERS* ep) {
  HANDLE h = CreateFileW(g_crashLog, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  char buf[160];
  DWORD w;
  auto put = [&](int n) { WriteFile(h, buf, (DWORD)std::max(n, 0), &w, nullptr); };
  put(snprintf(buf, sizeof buf, "Glance crash: code=0x%08lx address=%p thread=%lu\r\n", ep->ExceptionRecord->ExceptionCode,
               ep->ExceptionRecord->ExceptionAddress, GetCurrentThreadId()));
  CONTEXT c = *ep->ContextRecord;
  const DWORD64 self = (DWORD64)GetModuleHandleW(nullptr);
  for (int i = 0; i < 64 && c.Rip; i++) {
    DWORD64 base = 0, frame = 0;
    auto* f = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
    put(snprintf(buf, sizeof buf, "  #%02d %s+0x%llx\r\n", i, base == self ? "glance" : "ext", c.Rip - base));
    if (!f) break;
    void* data = nullptr;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &data, &frame, nullptr);
  }
  CloseHandle(h);
}

void CrashLog(EXCEPTION_POINTERS* ep);

// Unhandled exceptions: write a symbolized stack to crash.log next to the settings file, then let Windows report it.
LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
  static std::atomic<bool> once{false};
  if (once.exchange(true) || !*g_crashLog) return EXCEPTION_CONTINUE_SEARCH;
  job::Critical reserve;
  CrashBare(ep);
  job::Try([&] { CrashLog(ep); });
  return EXCEPTION_CONTINUE_SEARCH;
}

void CrashLog(EXCEPTION_POINTERS* ep) {
  string log = FormatA("Glance crash: code=0x%08lx address=%p thread=%lu\r\n", ep->ExceptionRecord->ExceptionCode,
                      ep->ExceptionRecord->ExceptionAddress, GetCurrentThreadId());
  // a stack that ran out (0xC00000FD): used up, or it could not grow for want of memory?
  ULONG_PTR lo = 0, hi = 0;
  GetCurrentThreadStackLimits(&lo, &hi);
  PROCESS_MEMORY_COUNTERS_EX mc{sizeof mc};
  GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&mc, sizeof mc);
  log += FormatA("  stack: %llu of %llu KB used; private memory: %llu MB\r\n", (hi - ep->ContextRecord->Rsp) >> 10, (hi - lo) >> 10,
                 (uint64_t)mc.PrivateUsage >> 20);
  HANDLE proc = GetCurrentProcess();
  SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
  // glance.pdb is looked for beside the exe: the exe names it without a folder (/PDBALTPATH), and by default only the
  // current folder is searched.
  wchar_t dir[1024]{};
  GetModuleFileNameW(nullptr, dir, 1023);
  if (wchar_t* slash = wcsrchr(dir, L'\\')) *slash = 0;
  SymInitializeW(proc, dir, TRUE);
  CONTEXT ctx = *ep->ContextRecord;
  STACKFRAME64 f{};
  f.AddrPC.Offset = ctx.Rip;
  f.AddrFrame.Offset = ctx.Rbp;
  f.AddrStack.Offset = ctx.Rsp;
  f.AddrPC.Mode = f.AddrFrame.Mode = f.AddrStack.Mode = AddrModeFlat;
  HMODULE self = GetModuleHandleW(nullptr);
  for (int i = 0; i < 48; i++) {
    if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, GetCurrentThread(), &f, &ctx, nullptr, SymFunctionTableAccess64,
                     SymGetModuleBase64, nullptr) ||
        !f.AddrPC.Offset)
      break;
    DWORD64 addr = f.AddrPC.Offset;
    char buf[sizeof(SYMBOL_INFO) + 512] = {};
    auto* sym = (SYMBOL_INFO*)buf;
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 500;
    DWORD64 disp = 0;
    string name = SymFromAddr(proc, addr, &disp, sym) ? string(sym->Name) + FormatA("+0x%llx", disp) : "?";
    IMAGEHLP_LINE64 line{sizeof line};
    DWORD ldisp = 0;
    string where = SymGetLineFromAddr64(proc, addr, &ldisp, &line) ? FormatA(" (%s:%lu)", line.FileName, line.LineNumber) : "";
    HMODULE mod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)addr, &mod);
    log += FormatA("  #%02d %s+0x%llx %s%s\r\n", i, mod == self ? "glance" : "ext", addr - (DWORD64)mod, name.c_str(), where.c_str());
  }
  WriteAtomic(g_crashLog, log);
}

// abort(), and with it std::terminate (an exception out of a destructor or a noexcept function): the same log, which
// abort() alone would not write.
void OnAbort(int) {
  CONTEXT ctx{};
  RtlCaptureContext(&ctx);
  EXCEPTION_RECORD er{};
  er.ExceptionCode = 0xC0000409;
  er.ExceptionAddress = (void*)ctx.Rip;
  EXCEPTION_POINTERS ep{&er, &ctx};
  CrashFilter(&ep);
}  // (abort goes on)

std::vector<wstring> CommandLineArgs() {
  int n = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &n);
  std::vector<wstring> v;
  for (int i = 1; i < n; i++) v.push_back(argv[i]);
  LocalFree(argv);
  return v;
}

void WriteStdout(const string& s) {
  // attach to the parent console (if launched from one) so `glance --remote state` prints
  if (AttachConsole(ATTACH_PARENT_PROCESS)) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD w;
    if (h && h != INVALID_HANDLE_VALUE) WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr);
    FreeConsole();
  } else {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);  // redirected pipe/file
    DWORD w;
    if (h && h != INVALID_HANDLE_VALUE) WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr);
  }
}

// --remote "<command>" [--remote-out file] : send a command to the running instance, print its reply.
int RunRemote(const std::vector<wstring>& args) {
  wstring command, outFile;
  for (size_t i = 0; i < args.size(); i++) {
    if (args[i] == L"--remote" && i + 1 < args.size()) command = args[++i];
    else if (args[i] == L"--remote-out" && i + 1 < args.size()) outFile = args[++i];
  }
  auto wins = cli::Windows();  // (an instance of this same exe, never another copy of Glance)
  HWND w = wins.empty() ? nullptr : wins[0];
  if (!w) {
    WriteStdout("error: Glance is not running\n");
    return 2;
  }
  wchar_t tmp[MAX_PATH];
  GetTempPathW(MAX_PATH, tmp);
  wstring reply = Format(L"%sglance-remote-%lu.txt", tmp, GetCurrentProcessId());
  DeleteFileW(reply.c_str());
  wstring payload = reply + L"\n" + command;
  COPYDATASTRUCT cd{2, (DWORD)(payload.size() * sizeof(wchar_t)), (void*)payload.data()};
  DWORD_PTR res = 0;
  if (!SendMessageTimeoutW(w, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 60000, &res)) {
    WriteStdout("error: no response\n");
    return 3;
  }
  string out;
  ReadAll(reply, out);
  DeleteFileW(reply.c_str());
  out += "\n";
  if (!outFile.empty()) WriteAtomic(outFile, out);
  WriteStdout(out);
  return out.rfind("error", 0) == 0 ? 1 : 0;
}

// Hands the command line to a window that is already open, when one is the right place for it:
//  * a folder goes to the window that has that folder (or to one with nothing open); otherwise it gets a window
//    of its own - it never replaces the folder somebody is working in;
//  * files go to the window whose folder contains them, else to the window used last;
//  * no path at all just brings the window used last to the front.
// Only windows of this same glance.exe are considered (cli::Windows); cli::PickWindow applies the rules above.
bool ForwardToRunningInstance(const std::vector<wstring>& args) {
  std::vector<HWND> wins = cli::Windows();
  if (wins.empty()) return false;
  wchar_t cwd[MAX_PATH * 2];
  GetCurrentDirectoryW((DWORD)std::size(cwd), cwd);
  wstring folder, file;
  for (auto& a : args) {
    wstring p;
    int line;
    if (!Workbench::ParsePathArg(a, cwd, p, line)) continue;
    if (IsDir(p)) folder = p;
    else if (file.empty()) file = p;
  }
  HWND w = cli::PickWindow(wins, folder, file);
  if (!w) return false;
  wstring payload = cwd;
  for (auto& a : args) payload += L"\n" + a;
  COPYDATASTRUCT cd{1, (DWORD)(payload.size() * sizeof(wchar_t)), (void*)payload.data()};
  DWORD pid = 0;
  GetWindowThreadProcessId(w, &pid);
  AllowSetForegroundWindow(pid);
  DWORD_PTR res = 0;
  return SendMessageTimeoutW(w, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 5000, &res) && res;
}
}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int nCmdShow) {
  g_hInst = hInst;
  SetUnhandledExceptionFilter(CrashFilter);
  signal(SIGABRT, OnAbort);
  job::InitUiThread();
  auto args = CommandLineArgs();
  bool newWindow = false;
  for (auto& a : args) {
    if (a == L"--remote") return RunRemote(args);
    if (a == L"--new-window" || a == L"-n") newWindow = true;
    if (a.rfind(L"--test-dpi=", 0) == 0) g_testDpi = (float)std::clamp(_wtoi(a.c_str() + 11), 96, 480);
  }
  // --help, --wait, --diff, --merge, "-" (stdin), unknown options: this process is the launcher (cli.h)
  if (int code = 0; cli::Launch(args, code)) return code;
  if (!newWindow && ForwardToRunningInstance(args)) return 0;

  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES};
  InitCommonControlsEx(&icc);
  settings::Load();
  wcsncpy_s(g_crashLog, PathJoin(PathParent(settings::Path()), L"crash.log").c_str(), _TRUNCATE);
  gfx::Init();
  Scintilla_RegisterClasses(hInst);

  auto* wb = new Workbench();
  if (!wb->Create(nCmdShow)) {
    MessageBoxW(nullptr, L"无法创建主窗口。", L"Glance", MB_ICONERROR);
    return 1;
  }
  wb->Restore(args);
  update::Start();
  jumplist::Update();

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0)) {
    if (job::Ui([&] { return wb->HandleKey(msg); }, true)) continue;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  // Process teardown frees everything; skip destructors so exit is instant even with huge files open.
  ExitProcess((UINT)msg.wParam);
}
