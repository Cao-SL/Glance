// Command-line integration (cli.h): --wait, --diff, --merge, stdin, --help, and the git setup command.
#include "cli.h"

#include <shlwapi.h>
#include <tlhelp32.h>

#include <thread>

#include "chrome.h"
#include "commands.h"
#include "conflict.h"
#include "editor.h"
#include "foldercmp.h"
#include "languages.h"
#include "proc.h"
#include "settings.h"
#include "textio.h"
#include "workbench.h"

namespace cli {
namespace {
constexpr uint64_t kStdinMax = 64ull << 20;  // piped text above this is cut (at a line end) and said so
constexpr const wchar_t* kRequest = L"--cli-request";

wstring ExePath() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)std::size(buf));
  return wstring(buf, n);
}

wstring SlashPath(wstring p) {
  std::replace(p.begin(), p.end(), L'\\', L'/');
  return p;
}

// A POSIX shell word for `s` (git runs core.editor and the tool commands through sh): '...' with ' as '\''.
wstring ShQuote(const wstring& s) {
  wstring r = L"'";
  for (wchar_t c : s) r += c == L'\'' ? wstring(L"'\\''") : wstring(1, c);
  return r + L"'";
}

wstring TempDir() {
  wchar_t buf[MAX_PATH * 2], lng[MAX_PATH * 2];
  DWORD n = GetTempPathW((DWORD)std::size(buf), buf);
  if (!n) return {};
  DWORD m = GetLongPathNameW(buf, lng, (DWORD)std::size(lng));  // (TEMP may be given in 8.3 form)
  return NormPath(m && m < std::size(lng) ? wstring(lng, m) : wstring(buf, n));
}

// git hands "/dev/null" (msys turns it into "nul") for the side of an added or deleted file
bool IsNullDevice(const wstring& a) {
  wstring l = Lower(a);
  return l == L"nul" || l == L"/dev/null" || l == L"\\\\.\\nul" || l == L"nul:";
}

wstring Abs(const wstring& a, const wstring& cwd) {
  if (IsNullDevice(a)) return {};
  wstring p = a;
  if (!cwd.empty() && PathIsRelativeW(p.c_str())) p = PathJoin(cwd, p);
  return NormPath(FullPath(p));
}

// ---------------------------------------------------------------- console output
bool WriteTo(HANDLE h, const wstring& text) {
  if (!h || h == INVALID_HANDLE_VALUE) return false;
  DWORD type = GetFileType(h), w = 0, mode = 0;
  if (type == FILE_TYPE_CHAR && GetConsoleMode(h, &mode)) return WriteConsoleW(h, text.data(), (DWORD)text.size(), &w, nullptr);
  if (type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE) {  // redirected, or a pipe of mintty / git / a tool: UTF-8
    string s = Narrow(text);
    return WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr);
  }
  return false;
}
}  // namespace

bool Print(const wstring& text, bool err) {
  if (WriteTo(GetStdHandle(err ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE), text)) return true;
  // a GUI program gets no console of its own: write to the console of the shell that started it
  if (!AttachConsole(ATTACH_PARENT_PROCESS)) return false;
  HANDLE c = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  bool ok = false;
  if (c != INVALID_HANDLE_VALUE) {
    DWORD w = 0;
    wstring t = L"\r\n" + text;  // (the shell has already printed its prompt: start on a line of our own)
    ok = WriteConsoleW(c, t.data(), (DWORD)t.size(), &w, nullptr);
    CloseHandle(c);
  }
  FreeConsole();
  return ok;
}

namespace {
// ---------------------------------------------------------------- windows of this same glance.exe
struct FileId {
  DWORD vol = 0, hi = 0, lo = 0;
  bool ok = false;
  bool operator==(const FileId& o) const { return ok && o.ok && vol == o.vol && hi == o.hi && lo == o.lo; }
};

FileId IdOf(const wstring& path) {
  FileId id;
  HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return id;
  BY_HANDLE_FILE_INFORMATION fi{};
  if (GetFileInformationByHandle(h, &fi)) id = {fi.dwVolumeSerialNumber, fi.nFileIndexHigh, fi.nFileIndexLow, true};
  CloseHandle(h);
  return id;
}

bool SameExe(DWORD pid) {
  static const wstring self = ExePath();
  static const FileId selfId = IdOf(self);
  HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!p) return false;
  wchar_t buf[MAX_PATH * 2];
  DWORD n = (DWORD)std::size(buf);
  bool ok = QueryFullProcessImageNameW(p, 0, buf, &n);
  CloseHandle(p);
  if (!ok) return false;
  wstring other(buf, n);
  return IEq(other, self) || IdOf(other) == selfId;  // (the same file reached by another path: subst, a link)
}

// How well a window fits a path (WM_COPYDATA 3): 3 its folder is that path, 2 the path is inside its folder,
// 1 it has nothing open, 0 none of these; -1 no answer.
int WindowFit(HWND w, const wstring& path) {
  COPYDATASTRUCT cd{3, (DWORD)(path.size() * sizeof(wchar_t)), (void*)path.data()};
  DWORD_PTR res = 0;
  if (!SendMessageTimeoutW(w, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 2000, &res) || res < 10) return -1;
  return (int)res - 10;
}
}  // namespace

std::vector<HWND> Windows() {
  std::vector<HWND> wins;  // top-level windows come in Z order: the one used last is first
  EnumWindows(
      [](HWND h, LPARAM lp) -> BOOL {
        wchar_t cls[32] = {};
        GetClassNameW(h, cls, 32);
        if (!wcscmp(cls, L"GlanceMain")) ((std::vector<HWND>*)lp)->push_back(h);
        return TRUE;
      },
      (LPARAM)&wins);
  // only windows of this very glance.exe: another copy (an older build, a portable one) may not understand the
  // request, and a --wait from one copy must never end up in a window of another
  std::vector<HWND> mine;
  for (HWND h : wins) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid && SameExe(pid)) mine.push_back(h);
  }
  return mine;
}

HWND PickWindow(const std::vector<HWND>& wins, const wstring& folder, const wstring& file) {
  if (wins.empty()) return nullptr;
  if (!folder.empty()) {
    HWND free = nullptr;
    for (HWND h : wins) {
      int fit = WindowFit(h, folder);
      if (fit == 3) return h;
      if (fit == 1 && !free) free = h;
    }
    return free;
  }
  if (!file.empty())
    for (HWND h : wins)
      if (WindowFit(h, file) >= 2) return h;
  return wins[0];
}

namespace {
// ---------------------------------------------------------------- help
wstring HelpText() {
  wstring q = ShQuote(SlashPath(ExePath()));
  wstring t;
  t += L"Glance - 轻量代码查看与编辑器\n\n";
  t += L"用法:\n";
  t += L"  glance [文件夹] [文件[:行号]]...       打开文件夹或文件 (交给已打开的 Glance 窗口)\n";
  t += L"  glance -n, --new-window ...            在新窗口中打开\n";
  t += L"  glance -w, --wait <文件>...            打开文件，直到这些文件的标签都关闭后才返回\n";
  t += L"                                         (用作 git、Claude Code、Codex 等命令行工具的编辑器)\n";
  t += L"  glance -d, --diff <文件1> <文件2>      并排比较两个文件 (给两个文件夹时比较文件夹)\n";
  t += L"         [--label <名称>]...              比较时显示的名称: 一个用于两侧，两个分别用于左右两侧\n";
  t += L"  glance -m, --merge <远端> <本地> <基础> <结果>\n";
  t += L"                                         在冲突编辑器中打开 <结果> 解决合并冲突 (git mergetool)\n";
  t += L"  <命令> | glance -                      在新标签中打开管道输入的文本 (最多 64 MB)\n";
  t += L"  glance -h, --help                      显示此帮助\n\n";
  t += L"--wait 可与 --diff、--merge、- 一起使用。--merge 与 --wait 一起使用时，结果文件已保存且不再有冲突标记则\n";
  t += L"退出码为 0，否则为 1。退出码: 0 完成；1 冲突未解决；2 参数错误或无法打开文件；3 Glance 提前退出。\n\n";
  t += L"作为 git 的编辑器和比较/合并工具 (也可在 Glance 命令面板运行 \"设置 Glance 为 Git 的编辑器和比较工具...\"):\n";
  t += L"  git config --global core.editor \"" + q + L" --wait\"\n";
  t += L"  git config --global diff.tool glance\n";
  t += L"  git config --global difftool.glance.cmd \"" + q + L" --wait --diff \\\"\\$LOCAL\\\" \\\"\\$REMOTE\\\" --label \\\"\\$MERGED\\\"\"\n";
  t += L"  git config --global merge.tool glance\n";
  t += L"  git config --global mergetool.glance.cmd \"" + q +
       L" --wait --merge \\\"\\$REMOTE\\\" \\\"\\$LOCAL\\\" \\\"\\$BASE\\\" \\\"\\$MERGED\\\"\"\n";
  t += L"  git config --global mergetool.glance.trustExitCode true\n";
  t += L"  (以上为 Git Bash 写法)\n\n";
  t += L"作为 EDITOR (Claude Code 的 Ctrl+G、Codex 等):\n";
  t += L"  PowerShell:  $env:EDITOR = '\"" + ExePath() + L"\" --wait'\n";
  t += L"  cmd:         set EDITOR=\"" + ExePath() + L"\" --wait\n";
  t += L"  Git Bash:    export EDITOR=\"" + q + L" --wait\"\n\n";
  t += L"注意: 在 cmd / PowerShell 提示符下直接运行时，终端不会等待图形程序；要等待请用\n";
  t += L"  glance -w 文件 | Out-Null   (PowerShell)     start /wait glance -w 文件   (cmd)\n";
  return t;
}

void ShowMessage(const wstring& text, bool error) {
  if (!Print(text + L"\n", error))
    MessageBoxW(nullptr, text.c_str(), L"Glance", MB_OK | (error ? MB_ICONERROR : MB_ICONINFORMATION));
}

int UsageError(const wstring& msg) {
  ShowMessage(L"glance: " + msg + L"\n运行 glance --help 查看用法。", true);
  return 2;
}

// Who started the launcher (shown in the tab's status): "git" when git is among the nearest ancestors (git runs
// the editor through sh), else "" (a terminal or a terminal tool: Claude Code, Codex, ...).
wstring Caller() {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return {};
  std::unordered_map<DWORD, std::pair<DWORD, wstring>> procs;
  PROCESSENTRY32W pe{sizeof pe};
  for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
    procs[pe.th32ProcessID] = {pe.th32ParentProcessID, Lower(pe.szExeFile)};
  CloseHandle(snap);
  DWORD pid = GetCurrentProcessId();
  for (int i = 0; i < 6; i++) {
    auto it = procs.find(pid);
    if (it == procs.end()) break;
    pid = it->second.first;
    auto p = procs.find(pid);
    if (p == procs.end() || !pid) break;
    const wstring& n = p->second.second;
    if (n == L"git.exe") return L"git";
  }
  return {};
}

bool ReadStdin(string& data, bool& truncated, wstring& err) {
  HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
  DWORD type = in && in != INVALID_HANDLE_VALUE ? GetFileType(in) : FILE_TYPE_UNKNOWN;
  if (type != FILE_TYPE_PIPE && type != FILE_TYPE_DISK) {
    err = L"\"-\" 读取管道输入，例如: git diff | glance -";
    return false;
  }
  truncated = false;
  char buf[1 << 16];
  for (;;) {
    DWORD n = 0;
    if (!ReadFile(in, buf, sizeof buf, &n, nullptr) || !n) break;  // EOF, or the writer closed the pipe
    data.append(buf, n);
    if (data.size() > kStdinMax) {
      truncated = true;
      break;
    }
  }
  if (truncated) {  // cut at the last line end within the limit, so no character is split
    size_t keep = data.rfind('\n', kStdinMax - 1);
    data.resize(keep == string::npos ? kStdinMax : keep + 1);
    size_t bom = 0;
    Enc e = DetectBom(data.data(), data.size(), &bom);
    if ((e == Enc::UTF16LE || e == Enc::UTF16BE) && (data.size() & 1)) data.push_back('\0');  // ('\n' of "\n\0")
  }
  return true;
}

struct Cmd {
  bool wait = false, help = false, newWindow = false, pipe = false, cli = false;
  int op = 0;  // 0 open, 1 diff, 2 merge
  std::vector<wstring> pos, opArgs, labels, pass;
};
}  // namespace

bool Launch(const std::vector<wstring>& args, int& exitCode) {
  if (IsRequest(args)) return false;  // an instance started by a launcher
  Cmd c;
  bool endOpts = false;
  for (size_t i = 0; i < args.size(); i++) {
    const wstring& a = args[i];
    auto need = [&](size_t n) {  // the n arguments after the option
      if (i + n >= args.size()) return false;
      for (size_t k = 1; k <= n; k++) c.opArgs.push_back(args[i + k]);
      i += n;
      return true;
    };
    if (endOpts || a.empty() || (a[0] != L'-' && a != L"/?")) c.pos.push_back(a);
    else if (a == L"--") endOpts = true;
    else if (a == L"-") c.pipe = c.cli = true;
    else if (a == L"--wait" || a == L"-w") c.wait = c.cli = true;
    else if (a == L"--help" || a == L"-h" || a == L"-?" || a == L"/?") c.help = true;
    else if (a == L"--new-window" || a == L"-n") c.newWindow = true;
    else if (a == L"--diff" || a == L"-d") {
      if (c.op) return exitCode = UsageError(L"--diff 和 --merge 只能用一个。"), true;
      if (!need(2)) return exitCode = UsageError(L"--diff 需要两个文件: glance --diff <文件1> <文件2>"), true;
      c.op = 1, c.cli = true;
    } else if (a == L"--merge" || a == L"-m") {
      if (c.op) return exitCode = UsageError(L"--diff 和 --merge 只能用一个。"), true;
      if (!need(4)) return exitCode = UsageError(L"--merge 需要四个文件: glance --merge <远端> <本地> <基础> <结果>"), true;
      c.op = 2, c.cli = true;
    } else if (a == L"--label" || a == L"-l") {
      if (i + 1 >= args.size()) return exitCode = UsageError(L"--label 后面需要名称。"), true;
      c.labels.push_back(args[++i]);
    } else if (a == L"--empty" || a.rfind(L"--test-dpi=", 0) == 0) c.pass.push_back(a);  // (internal: NewWindow, tests)
    else return exitCode = UsageError(L"未知选项 \"" + a + L"\"。"), true;
  }
  if (c.help) {
    ShowMessage(HelpText(), false);
    exitCode = 0;
    return true;
  }
  if (!c.labels.empty() && c.op != 1) return exitCode = UsageError(L"--label 只能与 --diff 一起使用。"), true;
  if (c.labels.size() > 2) return exitCode = UsageError(L"--label 最多两个 (左侧、右侧)。"), true;
  if (c.op && (!c.pos.empty() || c.pipe))
    return exitCode = UsageError(L"多余的参数 \"" + (c.pipe ? wstring(L"-") : c.pos[0]) + L"\" (" +
                                 (c.op == 1 ? L"--diff 只比较两个文件)。" : L"--merge 只接受四个文件)。")),
           true;
  if (!c.cli) return false;  // plain paths: the usual start / handoff (main.cpp)

  wchar_t cwdBuf[MAX_PATH * 2];
  DWORD cn = GetCurrentDirectoryW((DWORD)std::size(cwdBuf), cwdBuf);
  wstring cwd(cwdBuf, cn);
  std::vector<wstring> tok{kRequest, L"pid=" + std::to_wstring(GetCurrentProcessId()), L"cwd=" + cwd};
  wstring folder, firstFile;
  for (auto& p : c.pos) {
    wstring path;
    int line = -1;
    if (!Workbench::ParsePathArg(p, cwd, path, line)) path = Abs(p, cwd);
    if (IsDir(path)) {
      folder = path;
      continue;
    }
    if (!IsFile(path)) return exitCode = UsageError(L"文件不存在: " + path), true;
    if (firstFile.empty()) firstFile = path;
    tok.push_back(L"file=" + path + L"|" + std::to_wstring(line));
  }
  if (!folder.empty()) tok.push_back(L"folder=" + folder);
  if (c.op == 1) {
    wstring l = Abs(c.opArgs[0], cwd), r = Abs(c.opArgs[1], cwd);
    bool dirs = IsDir(l) && IsDir(r);
    for (auto* p : {&l, &r})
      if (!p->empty() && !IsFile(*p) && !(dirs && IsDir(*p))) {
        if (IsDir(*p)) return exitCode = UsageError(L"不能比较文件和文件夹: " + l + L" ↔ " + r), true;
        return exitCode = UsageError(L"文件不存在: " + *p), true;
      }
    if (l.empty() && r.empty()) return exitCode = UsageError(L"--diff 的两侧不能都为空。"), true;
    tok.push_back(dirs ? L"op=dirdiff" : L"op=diff");
    tok.push_back(L"left=" + l);
    tok.push_back(L"right=" + r);
    for (auto& lb : c.labels) {
      wstring s = lb;
      std::replace(s.begin(), s.end(), L'\n', L' ');
      s.erase(std::remove(s.begin(), s.end(), L'\r'), s.end());
      tok.push_back(L"label=" + s);
    }
    firstFile = r.empty() ? l : r;
  } else if (c.op == 2) {
    wstring merged = Abs(c.opArgs[3], cwd);
    if (merged.empty() || !IsFile(merged)) return exitCode = UsageError(L"合并结果文件不存在: " + c.opArgs[3]), true;
    tok.push_back(L"op=merge");
    tok.push_back(L"merged=" + merged);
    firstFile = merged;
  } else {
    tok.push_back(L"op=open");
  }
  wstring stdinFile;
  if (c.pipe) {
    string data;
    bool truncated = false;
    wstring err;
    if (!ReadStdin(data, truncated, err)) return exitCode = UsageError(err), true;
    stdinFile = Format(L"%sglance-stdin-%lu-%llu.txt", (TempDir() + L"\\").c_str(), GetCurrentProcessId(),
                       (unsigned long long)GetTickCount64());
    wstring werr;
    if (!WriteAtomic(stdinFile, data, &werr)) {
      ShowMessage(L"glance: 无法写入临时文件: " + werr, true);
      return exitCode = 2, true;
    }
    tok.push_back(L"stdin=" + stdinFile);
    if (truncated) tok.push_back(L"trunc=1");
  }
  if (c.wait && c.op == 0 && firstFile.empty() && !c.pipe) {
    DeleteFileW(stdinFile.c_str());
    return exitCode = UsageError(L"--wait 需要至少一个文件。"), true;
  }

  // the events the instance sets when the files are closed: -0 done, -1 conflicts left, -2 nothing opened
  wstring id;
  HANDLE ev[3] = {};
  if (c.wait) {
    id = Format(L"Local\\Glance-wait-%lu-%llu", GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    for (int k = 0; k < 3; k++) ev[k] = CreateEventW(nullptr, TRUE, FALSE, (id + L"-" + std::to_wstring(k)).c_str());
    tok.push_back(L"id=" + id);
    tok.push_back(L"from=" + Caller());
  }
  HWND fg = GetForegroundWindow();  // (the terminal: it gets the focus back when the files are closed)
  HANDLE proc = nullptr;
  DWORD instPid = 0;
  if (!c.newWindow) {
    auto wins = Windows();
    if (HWND w = PickWindow(wins, folder, firstFile)) {
      GetWindowThreadProcessId(w, &instPid);
      proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, instPid);
      wstring payload = cwd;
      for (auto& t : tok) payload += L"\n" + t;
      COPYDATASTRUCT cd{4, (DWORD)(payload.size() * sizeof(wchar_t)), (void*)payload.data()};
      AllowSetForegroundWindow(instPid);
      DWORD_PTR res = 0;
      // (the window queues the request and answers at once; 0: a build that does not know it)
      if (!proc || !SendMessageTimeoutW(w, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 20000, &res) || res != 1) {
        if (proc) CloseHandle(proc);
        proc = nullptr, instPid = 0;
      }
    }
  }
  if (!proc) {  // no window of this exe to take it: a new instance carries the request out
    wstring exe = ExePath(), cmd = QuoteArg(exe) + L" --new-window";
    for (auto& p : c.pass) cmd += L" " + QuoteArg(p);
    for (auto& t : tok) cmd += L" " + QuoteArg(t);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    wstring dir = ExeDir();  // (not the caller's folder: a long-lived window would keep it from being deleted)
    // out of the caller's job if allowed: a tool that ends its job when done must not close the window with it
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_BREAKAWAY_FROM_JOB, nullptr,
                             dir.c_str(), &si, &pi);
    if (!ok) ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi);
    if (!ok) {
      DeleteFileW(stdinFile.c_str());
      ShowMessage(L"glance: 无法启动 Glance: " + LastErrorText(), true);
      return exitCode = 2, true;
    }
    CloseHandle(pi.hThread);
    proc = pi.hProcess;
    instPid = pi.dwProcessId;
  }
  if (!c.wait) {
    CloseHandle(proc);
    return exitCode = 0, true;
  }
  HANDLE hs[4] = {ev[0], ev[1], ev[2], proc};
  int code = -1;
  while (code < 0) {
    DWORD r = MsgWaitForMultipleObjects(4, hs, FALSE, INFINITE, QS_ALLINPUT);
    if (r < WAIT_OBJECT_0 + 3) code = (int)(r - WAIT_OBJECT_0);
    else if (r == WAIT_OBJECT_0 + 3) {  // the instance ended: did it say so first?
      for (int k = 0; k < 3 && code < 0; k++)
        if (WaitForSingleObject(ev[k], 0) == WAIT_OBJECT_0) code = k;
      if (code < 0) code = 3;
    } else if (r == WAIT_OBJECT_0 + 4) {
      MSG m;
      while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    } else code = 3;
  }
  if (code == 3) ShowMessage(L"glance: Glance 在文件关闭之前退出了。", true);
  else if (code == 2) ShowMessage(L"glance: Glance 未能打开要编辑的文件。", true);
  else if (code == 1) ShowMessage(L"glance: 合并结果中仍有冲突标记，合并未完成。", true);
  // the files were closed in Glance: back to the terminal that is waiting (the instance allowed it)
  if (code <= 1 && fg && IsWindow(fg)) {
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid != instPid && WaitForSingleObject(proc, 0) == WAIT_TIMEOUT) SetForegroundWindow(fg);
  }
  CloseHandle(proc);
  for (HANDLE e : ev)
    if (e) CloseHandle(e);
  exitCode = code;
  return true;
}

// ================================================================ instance side
namespace {
enum class Kind { Open, Diff, DirDiff, Merge };

struct Wait {
  wstring id, from, merged;
  DWORD pid = 0;
  Kind kind = Kind::Open;
  std::vector<Doc*> docs;  // still shown in a tab (removed in DocClosed, so never dangling)
};
std::vector<std::shared_ptr<Wait>> g_waits;
UINT_PTR g_folderPoll = 0;

wstring Who(const wstring& from) {
  if (from == L"git") return L"git";
  return L"终端";
}
// "git 正在等待" / "终端正在等待", "返回 git" / "返回终端" (a space only next to a Latin name)
wstring Head(const wstring& from) { return Who(from) + (Who(from) == L"终端" ? L"" : L" "); }
wstring Tail(const wstring& from) { return (Who(from) == L"终端" ? L"" : L" ") + Who(from); }

bool HasConflicts(const wstring& path) {
  string raw, text;
  if (!ReadAll(path, raw, 512ull << 20) || !DecodeText(raw, text)) return false;
  return conflict::MayContain(text) && !conflict::Scan(text, 1).empty();
}

// Releases the launcher. focusBack: it may bring its terminal to the front (the user just closed the tab here).
void Finish(const Wait& w, int code, bool focusBack) {
  if (focusBack && w.pid) AllowSetForegroundWindow(w.pid);
  if (HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, (w.id + L"-" + std::to_wstring(code)).c_str())) {
    SetEvent(e);
    CloseHandle(e);
  }
}

int Outcome(const Wait& w) {
  if (w.kind != Kind::Merge) return 0;
  return HasConflicts(w.merged) ? 1 : 0;
}

void CALLBACK PollFolderCompare(HWND, UINT, UINT_PTR, DWORD) {
  bool active = g_wb && g_wb->folderCmp && g_wb->folderCmp->Active();
  bool any = false;
  for (size_t i = 0; i < g_waits.size();) {
    auto w = g_waits[i];
    if (w->kind == Kind::DirDiff && !active) {
      g_waits.erase(g_waits.begin() + i);
      Finish(*w, 0, true);
      continue;
    }
    any = any || w->kind == Kind::DirDiff;
    i++;
  }
  if (!any && g_folderPoll) KillTimer(nullptr, g_folderPoll), g_folderPoll = 0;
}

// The language of piped text: a diff, JSON, XML / HTML, a script with #!, Markdown; else plain text.
const Lang* SniffLang(std::string_view t) {
  size_t i = 0;
  while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' || t[i] == '\n')) i++;
  std::string_view s = t.substr(i, 4096);
  size_t eol = s.find('\n');
  std::string_view first = s.substr(0, eol);
  auto starts = [&](const char* p) { return s.rfind(p, 0) == 0; };
  auto has = [&](const char* p) { return s.find(p) != std::string_view::npos; };
  const Lang* l = nullptr;
  if (starts("diff ") || starts("Index: ") || (starts("--- ") && has("\n+++ ")) || starts("@@ ") ||
      ((starts("commit ") || starts("From ")) && has("\ndiff --git ")))
    l = LangById(L"diff");
  else if (starts("{") || starts("[")) {
    size_t e = t.find_last_not_of(" \t\r\n");
    if (e != string::npos && (t[e] == '}' || t[e] == ']')) l = LangById(L"json");
  } else if (starts("<?xml")) l = LangById(L"xml");
  else if (starts("<!DOCTYPE html") || starts("<!doctype html") || starts("<html")) l = LangById(L"html");
  else if (starts("#!")) l = LangForPath(L"stdin", first);
  else if (starts("# ") || starts("## ") || starts("```") || has("\n```") || has("\n## ")) l = LangById(L"markdown");
  return l ? l : PlainLang();
}

Doc* OpenStdin(const wstring& file, bool truncated) {
  string raw, text;
  bool read = ReadAll(file, raw, kStdinMax + 16);
  DeleteFileW(file.c_str());
  if (!read) {
    g_wb->Notify(L"无法读取管道输入。", 2);
    return nullptr;
  }
  if (!DecodeText(raw, text)) {
    g_wb->Notify(L"管道输入看起来是二进制数据，无法以文本打开。", 2);
    return nullptr;
  }
  g_wb->NewFile(text, SniffLang(text));
  DocPtr d = g_wb->Docs().empty() ? nullptr : g_wb->Docs().back();
  if (!d) return nullptr;
  d->title = Format(L"stdin-%d", d->untitled);
  d->tip = L"管道输入 (" + FormatSize(raw.size()) + L")，未保存";
  g_wb->DocChanged(d.get());
  if (truncated) g_wb->Notify(L"管道输入超过 64 MB，只显示了前 64 MB。", 1);
  else if (text.empty()) g_wb->Notify(L"管道输入为空。");
  return d.get();
}

// Labels of a git difftool comparison given one name (the file's path in the repository): the sides are temporary
// copies (old / new), except a side that is the working tree file itself.
wstring SideLabel(const wstring& label, const wstring& path, const wstring& cwd, int side) {
  if (path.empty()) return label + L" (不存在)";
  if (IEq(Abs(label, cwd), path)) return label + L" (工作区)";  // (git gives the work tree file itself, else a copy)
  return label + (side == 0 ? L" (旧)" : L" (新)");
}

void Execute(const std::vector<wstring>& args) {
  auto at = std::find(args.begin(), args.end(), kRequest);
  std::unordered_map<wstring, wstring> one;
  std::vector<std::pair<wstring, int>> files;
  std::vector<wstring> labels;
  for (auto it = at == args.end() ? at : at + 1; it != args.end(); ++it) {
    size_t eq = it->find(L'=');
    if (eq == wstring::npos) continue;
    wstring k = it->substr(0, eq), v = it->substr(eq + 1);
    if (k == L"file") {
      size_t bar = v.rfind(L'|');
      files.push_back({v.substr(0, bar), bar == wstring::npos ? -1 : _wtoi(v.c_str() + bar + 1)});
    } else if (k == L"label") labels.push_back(v);
    else one[k] = v;
  }
  std::shared_ptr<Wait> w;
  if (!one[L"id"].empty()) {
    w = std::make_shared<Wait>();
    w->id = one[L"id"];
    w->from = one[L"from"];
    w->pid = (DWORD)_wtoi(one[L"pid"].c_str());
  }
  auto add = [&](Doc* d) {
    if (w && d && std::find(w->docs.begin(), w->docs.end(), d) == w->docs.end()) w->docs.push_back(d);
  };
  HWND hwnd = g_wb->hwnd;
  if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
  SetForegroundWindow(hwnd);
  const wstring& op = one[L"op"];
  const wstring& cwd = one[L"cwd"];
  if (!one[L"folder"].empty()) {
    // alone: looked for in the background when slow (正在连接…); with files to open in it: here and now
    bool alone = files.empty() && op == L"open" && one[L"stdin"].empty();
    g_wb->OpenFolder(one[L"folder"], alone, !alone);
  }
  wstring hint;
  if (op == L"diff") {
    if (w) w->kind = Kind::Diff;
    wstring l = one[L"left"], r = one[L"right"], ll, rl, title;
    if (labels.size() == 1) {
      ll = SideLabel(labels[0], l, cwd, 0);
      rl = SideLabel(labels[0], r, cwd, 1);
      title = PathName(labels[0]) + L" (比较)";
    } else if (labels.size() == 2) {
      ll = labels[0], rl = labels[1];
      wstring a = PathName(ll), b = PathName(rl);
      title = IEq(a, b) ? a + L" (比较)" : a + L" ↔ " + b;
    }
    add(g_wb->CompareFiles(l, r, ll, rl, title).get());
    hint = L"关闭此比较标签后返回";
  } else if (op == L"dirdiff") {
    if (w) w->kind = Kind::DirDiff;
    foldercmp::Compare(one[L"left"], one[L"right"]);
    if (w && g_wb->folderCmp && g_wb->folderCmp->Active()) {
      g_waits.push_back(w);
      if (!g_folderPoll) g_folderPoll = SetTimer(nullptr, 0, 500, job::UiTimer<PollFolderCompare>);
      g_wb->Notify(Head(w->from) + L"正在等待：关闭文件夹比较后返回" + Tail(w->from) + L"。");
      return;
    }
  } else if (op == L"merge") {
    if (w) w->kind = Kind::Merge, w->merged = one[L"merged"];
    if (DocPtr old = g_wb->FindDoc(one[L"merged"])) g_wb->ReloadIfChanged(old.get());  // (git rewrote it)
    add(g_wb->OpenFile(one[L"merged"], -1, -1, -1, true));
    if (g_wb->ActiveGroup() && g_wb->ActiveGroup()->ConflictCount() > 0) cmds::Run(L"merge.nextConflict");
    hint = L"解决冲突 (Alt+F7 下一处) 后保存并关闭此标签，返回";
  } else {
    for (auto& [path, line] : files) {
      if (DocPtr old = g_wb->FindDoc(path)) g_wb->ReloadIfChanged(old.get());  // (an open tab may hold an old text)
      add(g_wb->OpenFile(path, line, -1, -1, true));
    }
    if (!one[L"stdin"].empty()) add(OpenStdin(one[L"stdin"], one[L"trunc"] == L"1"));
    hint = L"编辑后保存 (Ctrl+S) 并关闭此标签 (Ctrl+W)，返回";
  }
  if (w) {
    if (w->docs.empty()) Finish(*w, 2, false);  // nothing opened (said in the status bar): no reason to wait
    else {
      g_waits.push_back(w);
      g_wb->Notify(Head(w->from) + L"正在等待：" + hint + Tail(w->from) + L"。");
    }
  }
  g_wb->UpdateStatus();
}
}  // namespace

bool IsRequest(const std::vector<wstring>& args) {
  return std::find(args.begin(), args.end(), kRequest) != args.end();
}

bool HandleRequest(const std::vector<wstring>& args, bool queued) {
  if (!IsRequest(args)) return false;
  if (queued) RunOnUI([args] { Execute(args); });
  else Execute(args);
  return true;
}

void DocClosed(Doc* d) {
  for (size_t i = 0; i < g_waits.size();) {
    auto w = g_waits[i];
    auto& v = w->docs;
    auto it = std::find(v.begin(), v.end(), d);
    if (it == v.end()) {
      i++;
      continue;
    }
    v.erase(it);
    if (!v.empty()) {
      i++;
      continue;
    }
    g_waits.erase(g_waits.begin() + i);
    int code = Outcome(*w);
    if (w->kind == Kind::Merge)
      g_wb->Notify(code ? L"\"" + PathName(w->merged) + L"\" 仍有冲突标记，" + Head(w->from) + L"会认为合并未完成。"
                        : L"冲突已解决，返回" + Tail(w->from) + L"。",
                   code ? 1 : 0);
    Finish(*w, code, true);
  }
}

void Shutdown() {
  auto waits = std::move(g_waits);
  g_waits.clear();
  for (auto& w : waits) Finish(*w, Outcome(*w), false);
  if (g_folderPoll) KillTimer(nullptr, g_folderPoll), g_folderPoll = 0;
}

void AddStatusItems(std::vector<StatusItem>& items, Doc* d) {
  if (!d) return;
  for (auto& w : g_waits) {
    if (std::find(w->docs.begin(), w->docs.end(), d) == w->docs.end()) continue;
    StatusItem it;
    it.icon = ic::Terminal;
    it.text = L"关闭此标签后返回" + Tail(w->from);
    it.tip = Head(w->from) + L"正在等待此" + (w->kind == Kind::Diff ? L"比较" : L"文件") + L"关闭" +
             (w->kind == Kind::Merge ? L" (保存时不应再有冲突标记)" : L"") + L"。点击关闭此标签 (Ctrl+W)";
    it.onClick = [] { cmds::Run(L"editor.close"); };
    items.push_back(it);
    return;
  }
}

// ================================================================ git setup
namespace {
struct GitKey {
  wstring key, want, cur;
  bool set = false;  // cur is a value (else: not set)
};

std::vector<GitKey> Desired() {
  wstring q = ShQuote(SlashPath(ExePath()));
  return {{L"core.editor", q + L" --wait"},
          {L"diff.tool", L"glance"},
          {L"difftool.glance.cmd", q + L" --wait --diff \"$LOCAL\" \"$REMOTE\" --label \"$MERGED\""},
          {L"merge.tool", L"glance"},
          {L"mergetool.glance.cmd", q + L" --wait --merge \"$REMOTE\" \"$LOCAL\" \"$BASE\" \"$MERGED\""},
          {L"mergetool.glance.trustExitCode", L"true"}};
}

wstring Home() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, (DWORD)std::size(buf));
  return n && n < std::size(buf) && IsDir(buf) ? wstring(buf, n) : TempDir();
}

// Reads the current global values (worker thread). False: git cannot be run / the global file cannot be read.
bool ReadKeys(std::vector<GitKey>& keys, wstring& err) {
  for (auto& k : keys) {
    ProcResult r = Git(Home(), L"config --global --get " + k.key);
    if (r.code == 0) {
      k.cur = Widen(r.out);
      while (!k.cur.empty() && (k.cur.back() == L'\n' || k.cur.back() == L'\r')) k.cur.pop_back();
      k.set = true;
    } else if (r.code == 1 && r.err.empty()) {
      k.set = false;
    } else {
      err = r.code < 0 ? L"无法运行 git (" + GitExe() + L")。" : Trim(Widen(r.err));
      if (err.empty()) err = Format(L"git config 失败 (退出码 %d)。", r.code);
      return false;
    }
  }
  return true;
}

wstring Show(bool set, const wstring& v) { return set ? v : L"(未设置)"; }

std::atomic<bool> g_setupBusy{false};

// Writes values: each item key, set?, value (worker thread); "" when all went well, else the first error.
wstring WriteKeys(const std::vector<std::tuple<wstring, bool, wstring>>& items) {
  for (auto& [key, set, value] : items) {
    ProcResult r = set ? Git(Home(), L"config --global " + key + L" " + QuoteArg(value))
                       : Git(Home(), L"config --global --unset-all " + key);
    if (!r.ok() && !(r.code == 5 && !set)) {  // (5: unsetting a key that is not set)
      wstring e = Trim(Widen(r.err));
      return key + L": " + (e.empty() ? Format(L"退出码 %d", r.code) : e);
    }
  }
  return {};
}

void RunWrite(std::vector<std::tuple<wstring, bool, wstring>> items, wstring done, std::function<void()> after) {
  g_setupBusy = true;
  StartJob([items = std::move(items), done = std::move(done), after = std::move(after)] {
    wstring err = WriteKeys(items);
    RunOnUI([err, done, after] {
      g_setupBusy = false;
      if (!err.empty()) return g_wb->Ask(L"设置 git 失败:\n\n" + err, MB_OK | MB_ICONERROR), void();
      if (after) after();
      g_wb->Notify(done);
    });
  }, [] {
    g_setupBusy = false;  // (some of them may be written: nothing of it is taken as done)
    g_wb->Ask(L"设置 git 失败:\n\n内存不足。可能只写入了其中一部分，请重新运行此命令。", MB_OK | MB_ICONERROR);
  });
}

wstring ConfigWhere() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetEnvironmentVariableW(L"GIT_CONFIG_GLOBAL", buf, (DWORD)std::size(buf));
  return n && n < std::size(buf) ? L"git config --global (GIT_CONFIG_GLOBAL: " + wstring(buf, n) + L")"
                                 : L"git config --global";
}

void SetupGitAsk(std::vector<GitKey> keys) {
  bool all = std::all_of(keys.begin(), keys.end(), [](const GitKey& k) { return k.set && k.cur == k.want; });
  auto saved = settings::GetList(L"gitSetup", L"prev");  // key \t 1|0 \t value: the values before the last setup
  std::unordered_map<wstring, std::pair<bool, wstring>> prev;
  for (auto& s : saved) {
    auto p = Split(s, L'\t');
    if (p.size() >= 2) prev[p[0]] = {p[1] == L"1", p.size() > 2 ? s.substr(p[0].size() + p[1].size() + 2) : L""};
  }
  if (all) {
    std::vector<std::tuple<wstring, bool, wstring>> items;
    wstring q;
    if (!prev.empty()) {
      q = L"Glance 已是 Git 的编辑器和比较/合并工具。\n\n是否恢复为设置之前的值？\n";
      for (auto& k : keys) {
        auto it = prev.find(k.key);
        bool set = it != prev.end() && it->second.first;
        wstring v = set ? it->second.second : L"";
        items.push_back({k.key, set, v});
        q += L"\n" + k.key + L"\n      " + (set ? L"恢复为: " + v : L"删除 (之前未设置)");
      }
    } else {
      q = L"Glance 已是 Git 的编辑器和比较/合并工具。\n\n是否移除这些设置？\n";
      for (auto& k : keys) {
        items.push_back({k.key, false, L""});
        q += L"\n" + k.key;
      }
    }
    q += L"\n\n(" + ConfigWhere() + L")";
    if (g_wb->Ask(q, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
    RunWrite(std::move(items), L"已恢复 git 原来的编辑器和比较/合并工具设置。", [] { settings::ClearSection(L"gitSetup"); });
    return;
  }
  wstring q = L"将修改以下 git 全局设置 (" + ConfigWhere() + L")，让 git 使用 Glance:\n";
  std::vector<std::tuple<wstring, bool, wstring>> items;
  std::vector<wstring> keep;
  for (auto& k : keys) {
    bool same = k.set && k.cur == k.want;
    q += L"\n" + k.key + (same ? L"  (已是此值)" : L"") + L"\n      当前: " + Show(k.set, k.cur);
    if (!same) q += L"\n      改为: " + k.want;
    if (!same) items.push_back({k.key, true, k.want});
    // what "恢复" goes back to: the value now, unless Glance's own value is there from an earlier setup
    auto it = prev.find(k.key);
    bool set = same && it != prev.end() ? it->second.first : k.set;
    wstring v = same && it != prev.end() ? it->second.second : k.cur;
    keep.push_back(k.key + L"\t" + (set ? L"1" : L"0") + L"\t" + v);
  }
  q += L"\n\n用途: git commit / rebase -i 在 Glance 中编辑说明，git difftool / mergetool 在 Glance 中比较和解决冲突。"
       L"\n之后再次运行此命令可恢复为原来的值。不会修改注册表、PATH 或其他系统设置。\n\n是否继续？";
  if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
  RunWrite(std::move(items), L"已设置: git 现在使用 Glance 作为编辑器和比较/合并工具。",
           [keep] { settings::SetList(L"gitSetup", L"prev", keep); });
}

void SetupGit() {
  if (g_setupBusy) return g_wb->Notify(L"正在设置 git，请稍候。");
  g_setupBusy = true;
  g_wb->Notify(L"正在读取 git 设置…");
  StartJob([] {
    auto keys = Desired();
    wstring err;
    bool ok = ReadKeys(keys, err);
    RunOnUI([keys, ok, err] {
      g_setupBusy = false;
      if (!ok) return g_wb->Ask(L"无法读取 git 设置:\n\n" + err, MB_OK | MB_ICONERROR), void();
      SetupGitAsk(keys);
    });
  }, [] {
    g_setupBusy = false;
    TellNoMemory(L"无法读取 git 设置");
  });
}
}  // namespace

void RegisterCommands() {
  cmds::Add(L"glance.setupGit", L"设置 Glance 为 Git 的编辑器和比较工具...", L"", [] { SetupGit(); });
}

wstring Remote(const wstring& arg) {
  if (arg == L"state") {
    wstring s = Format(L"waits=%d", (int)g_waits.size());
    for (auto& w : g_waits) {
      const wchar_t* k = w->kind == Kind::Diff ? L"diff" : w->kind == Kind::DirDiff ? L"dirdiff" : w->kind == Kind::Merge ? L"merge" : L"open";
      s += L"\n" + wstring(k) + L" from=" + (w->from.empty() ? L"-" : w->from) + L" docs=";
      for (Doc* d : w->docs) s += d->title + L";";
    }
    Doc* a = g_wb->ActiveDoc();
    if (a) {
      std::vector<StatusItem> items;
      AddStatusItems(items, a);
      s += L"\nactive=" + a->title + (a->lang ? wstring(L" lang=") + a->lang->id : L"") +
           (items.empty() ? L"" : L" status=" + items[0].text);
      if (a->kind == DocKind::Text && a->sdoc) {  // (what piped text was read as)
        string t = DocText(a);
        wstring head = Widen(t.substr(0, 60));
        std::replace(head.begin(), head.end(), L'\n', L'|');
        s += Format(L"\nlen=%zu eol=%d dirty=%d head=", t.size(), a->fmt.eol, (int)a->dirty) + head;
      }
    }
    return s;
  }
  if (arg == L"help") return HelpText();
  if (arg == L"setup values") {
    wstring s;
    for (auto& k : Desired()) s += k.key + L"=" + k.want + L"\n";
    return s;
  }
  if (arg == L"setup read") {
    auto keys = Desired();
    wstring err, s;
    if (!ReadKeys(keys, err)) return L"error: " + err;
    for (auto& k : keys) s += k.key + L"=" + Show(k.set, k.cur) + (k.set && k.cur == k.want ? L" [glance]" : L"") + L"\n";
    return s;
  }
  return L"error: cli state|help|setup values|setup read";
}
}  // namespace cli
