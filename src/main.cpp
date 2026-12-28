// Entry point: single-instance handoff, remote control CLI, startup and the message loop.
#include <objbase.h>
#include <dbghelp.h>

#include <cstdio>

#include "base.h"
#include "cli.h"
#include "gfx.h"
#include "jumplist.h"
#include "settings.h"
#include "textio.h"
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

// Unhandled exceptions: write a symbolized stack to crash.log next to the settings file, then let Windows report it.
LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
  static std::atomic<bool> once{false};
  if (once.exchange(true)) return EXCEPTION_CONTINUE_SEARCH;
  wstring path = PathJoin(PathParent(settings::Path()), L"crash.log");
  string log = FormatA("Glance crash: code=0x%08lx address=%p thread=%lu\r\n", ep->ExceptionRecord->ExceptionCode,
                      ep->ExceptionRecord->ExceptionAddress, GetCurrentThreadId());
  HANDLE proc = GetCurrentProcess();
  SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
  SymInitialize(proc, nullptr, TRUE);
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
  WriteAtomic(path, log);
  return EXCEPTION_CONTINUE_SEARCH;
}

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
  gfx::Init();
  Scintilla_RegisterClasses(hInst);

  auto* wb = new Workbench();
  if (!wb->Create(nCmdShow)) {
    MessageBoxW(nullptr, L"无法创建主窗口。", L"Glance", MB_ICONERROR);
    return 1;
  }
  wb->Restore(args);
  jumplist::Update();

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0)) {
    if (wb->HandleKey(msg)) continue;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  // Process teardown frees everything; skip destructors so exit is instant even with huge files open.
  ExitProcess((UINT)msg.wParam);
}
