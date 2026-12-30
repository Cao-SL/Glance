#include "terminal.h"
#include <winioctl.h>

#undef small  // rpcndr.h macro clashes with a libvterm field name
#include <vterm.h>

#include "files.h"
#include "proc.h"
#include "scm.h"
#include "settings.h"
#include "chrome.h"
#include "workbench.h"

constexpr size_t kScrollback = 5000;

// Compact cell for scrollback (trailing blanks trimmed).
struct TCell {
  uint32_t ch = 0;
  uint32_t fg = 0, bg = 0;
  uint8_t attr = 0;  // ATTR_*
  uint8_t width = 1;
};
enum : uint8_t { A_BOLD = 1, A_ITALIC = 2, A_UNDER = 4, A_REVERSE = 8, A_STRIKE = 16, A_DEFFG = 32, A_DEFBG = 64 };

struct TermShared {
  std::mutex mu;
  string pending;
  bool posted = false;
  bool lost = false;  // no memory for some of the output
};

struct TermSession {
  TerminalPanel* panel = nullptr;
  wstring shell, name, title, cwd;
  HPCON pc = nullptr;
  HANDLE inW = nullptr, outR = nullptr;
  PROCESS_INFORMATION pi{};
  job::Thread reader, waiter;
  std::shared_ptr<TermShared> shared = std::make_shared<TermShared>();
  VTerm* vt = nullptr;
  VTermScreen* screen = nullptr;
  int rows = 24, cols = 80;
  std::deque<std::vector<TCell>> sb;
  VTermPos cursor{};
  bool cursorVisible = true, altscreen = false;
  int cursorShape = VTERM_PROP_CURSORSHAPE_BAR_LEFT;
  int64_t scrollOff = 0;
  // selection, absolute rows (0 = oldest scrollback line)
  bool hasSel = false;
  int64_t anchorRow = 0, caretRow = 0;
  int anchorCol = 0, caretCol = 0;
  bool exited = false;
  DWORD exitCode = 0;
  string titleBuf;
  // tasks (TerminalPanel::RunTask)
  int id = 0;
  bool task = false;
  int taskState = 0;      // 1 running, 2 succeeded, 3 failed
  HANDLE job = nullptr;   // the task's process tree (killed when closed)
  HANDLE quit = nullptr;  // set when the session is destroyed (cuts the waiter's grace period short)
  std::function<void(DWORD)> onExit;
  std::function<void(std::string_view)> tap;  // SetOutputTap

  ~TermSession();
  bool Start(int r, int c);
  void Resize(int r, int c);
  void Write(const char* p, size_t n) {
    if (exited || !inW) return;
    DWORD w;
    WriteFile(inW, p, (DWORD)n, &w, nullptr);
  }
  void Write(const string& s) { Write(s.data(), s.size()); }
  int64_t AbsRows() const { return (int64_t)sb.size() + rows; }
  TCell CellAbs(int64_t a, int col) const;
  wstring Title() const { return task || title.empty() ? name : title; }
};

static uint32_t Rgb(const VTermColor& c) { return (c.rgb.red << 16) | (c.rgb.green << 8) | c.rgb.blue; }

static TCell Convert(VTermScreen* screen, const VTermScreenCell& vc) {
  TCell t;
  t.ch = vc.chars[0];
  t.width = (uint8_t)std::max<int>(1, vc.width);
  if (vc.attrs.bold) t.attr |= A_BOLD;
  if (vc.attrs.italic) t.attr |= A_ITALIC;
  if (vc.attrs.underline) t.attr |= A_UNDER;
  if (vc.attrs.reverse) t.attr |= A_REVERSE;
  if (vc.attrs.strike) t.attr |= A_STRIKE;
  VTermColor fg = vc.fg, bg = vc.bg;
  if (VTERM_COLOR_IS_DEFAULT_FG(&fg)) t.attr |= A_DEFFG;
  if (VTERM_COLOR_IS_DEFAULT_BG(&bg)) t.attr |= A_DEFBG;
  vterm_screen_convert_color_to_rgb(screen, &fg);
  vterm_screen_convert_color_to_rgb(screen, &bg);
  t.fg = Rgb(fg);
  t.bg = Rgb(bg);
  return t;
}

TCell TermSession::CellAbs(int64_t a, int col) const {
  if (a < (int64_t)sb.size()) {
    auto& line = sb[(size_t)a];
    if (col < (int)line.size()) return line[col];
    TCell blank;
    blank.attr = A_DEFFG | A_DEFBG;
    return blank;
  }
  VTermScreenCell vc;
  VTermPos p{(int)(a - (int64_t)sb.size()), col};
  if (!vterm_screen_get_cell(screen, p, &vc)) {
    TCell blank;
    blank.attr = A_DEFFG | A_DEFBG;
    return blank;
  }
  return Convert(screen, vc);
}

// ---------------------------------------------------------------- libvterm callbacks
static int CbDamage(VTermRect, void*) { return 1; }
static int CbMoveCursor(VTermPos pos, VTermPos, int visible, void* u) {
  auto* s = (TermSession*)u;
  s->cursor = pos;
  s->cursorVisible = visible != 0;
  return 1;
}
static int CbSetProp(VTermProp prop, VTermValue* v, void* u) {
  auto* s = (TermSession*)u;
  switch (prop) {
    case VTERM_PROP_CURSORVISIBLE: s->cursorVisible = v->boolean != 0; break;
    case VTERM_PROP_CURSORSHAPE: s->cursorShape = v->number; break;
    case VTERM_PROP_ALTSCREEN: s->altscreen = v->boolean != 0; break;
    case VTERM_PROP_TITLE:
      if (v->string.initial) s->titleBuf.clear();
      s->titleBuf.append(v->string.str, v->string.len);
      if (v->string.final) {
        s->title = Widen(s->titleBuf);
        // shells often set the full exe path as title
        if (s->title.size() > 3 && s->title[1] == L':') s->title = PathName(s->title);
      }
      break;
    default: break;
  }
  return 1;
}
static int CbBell(void*) {
  MessageBeep(MB_OK);
  return 1;
}
static int CbPushLine(int cols, const VTermScreenCell* cells, void* u) {
  auto* s = (TermSession*)u;
  int n = cols;
  while (n > 0 && (cells[n - 1].chars[0] == 0 || cells[n - 1].chars[0] == ' ') && VTERM_COLOR_IS_DEFAULT_BG(&cells[n - 1].bg) &&
         !cells[n - 1].attrs.reverse)
    n--;
  std::vector<TCell> line(n);
  for (int i = 0; i < n; i++) line[i] = Convert(s->screen, cells[i]);
  s->sb.push_back(std::move(line));
  if (s->sb.size() > kScrollback) {
    s->sb.pop_front();
    s->anchorRow--, s->caretRow--;
    if (s->anchorRow < 0 || s->caretRow < 0) s->hasSel = false;
  }
  if (s->scrollOff > 0) s->scrollOff = std::min<int64_t>(s->scrollOff + 1, s->sb.size());
  return 1;
}
static int CbPopLine(int cols, VTermScreenCell* cells, void* u) {
  auto* s = (TermSession*)u;
  if (s->sb.empty()) return 0;
  auto line = std::move(s->sb.back());
  s->sb.pop_back();
  for (int i = 0; i < cols; i++) {
    VTermScreenCell& c = cells[i];
    memset(&c, 0, sizeof c);
    c.width = 1;
    if (i < (int)line.size()) {
      const TCell& t = line[i];
      c.chars[0] = t.ch;
      c.width = (char)t.width;
      c.attrs.bold = (t.attr & A_BOLD) != 0;
      c.attrs.italic = (t.attr & A_ITALIC) != 0;
      c.attrs.underline = (t.attr & A_UNDER) != 0;
      c.attrs.reverse = (t.attr & A_REVERSE) != 0;
      c.attrs.strike = (t.attr & A_STRIKE) != 0;
      vterm_color_rgb(&c.fg, (t.fg >> 16) & 255, (t.fg >> 8) & 255, t.fg & 255);
      vterm_color_rgb(&c.bg, (t.bg >> 16) & 255, (t.bg >> 8) & 255, t.bg & 255);
      if (t.attr & A_DEFFG) c.fg.type |= VTERM_COLOR_DEFAULT_FG;
      if (t.attr & A_DEFBG) c.bg.type |= VTERM_COLOR_DEFAULT_BG;
    } else {
      uint32_t f = g_theme.termFg, b = g_theme.termBg;
      vterm_color_rgb(&c.fg, (f >> 16) & 255, (f >> 8) & 255, f & 255);
      vterm_color_rgb(&c.bg, (b >> 16) & 255, (b >> 8) & 255, b & 255);
      c.fg.type |= VTERM_COLOR_DEFAULT_FG;
      c.bg.type |= VTERM_COLOR_DEFAULT_BG;
    }
  }
  s->scrollOff = std::min<int64_t>(s->scrollOff, s->sb.size());
  return 1;
}
static int CbSbClear(void* u) {
  auto* s = (TermSession*)u;
  s->sb.clear();
  s->scrollOff = 0;
  s->hasSel = false;
  return 1;
}
static const VTermScreenCallbacks kScreenCbs = {CbDamage, nullptr, CbMoveCursor, CbSetProp, CbBell,
                                                nullptr,  CbPushLine, CbPopLine, CbSbClear};

static void OutputCb(const char* s, size_t len, void* u) { ((TermSession*)u)->Write(s, len); }

static void ApplyPalette(TermSession* s) {
  VTermState* st = vterm_obtain_state(s->vt);
  for (int i = 0; i < 16; i++) {
    VTermColor c;
    uint32_t v = g_theme.ansi[i];
    vterm_color_rgb(&c, (v >> 16) & 255, (v >> 8) & 255, v & 255);
    vterm_state_set_palette_color(st, i, &c);
  }
  VTermColor fg, bg;
  vterm_color_rgb(&fg, (g_theme.termFg >> 16) & 255, (g_theme.termFg >> 8) & 255, g_theme.termFg & 255);
  vterm_color_rgb(&bg, (g_theme.termBg >> 16) & 255, (g_theme.termBg >> 8) & 255, g_theme.termBg & 255);
  vterm_screen_set_default_colors(s->screen, &fg, &bg);
}

// ---------------------------------------------------------------- process
bool TermSession::Start(int r, int c) {
  rows = std::max(2, r), cols = std::max(10, c);
  vt = vterm_new(rows, cols);
  vterm_set_utf8(vt, 1);
  screen = vterm_obtain_screen(vt);
  vterm_screen_set_callbacks(screen, &kScreenCbs, this);
  vterm_screen_set_damage_merge(screen, VTERM_DAMAGE_SCROLL);
  vterm_screen_enable_altscreen(screen, 1);
  vterm_screen_enable_reflow(screen, true);
  vterm_output_set_callback(vt, OutputCb, this);
  ApplyPalette(this);
  vterm_screen_reset(screen, 1);

  HANDLE inR = nullptr, outW = nullptr;
  if (!CreatePipe(&inR, &inW, nullptr, 0) || !CreatePipe(&outR, &outW, nullptr, 0)) return false;
  // A task's header is already on the screen: the pseudo console continues below it instead of painting from the top.
  HRESULT hr = CreatePseudoConsole({(SHORT)cols, (SHORT)rows}, inR, outW, task ? PSEUDOCONSOLE_INHERIT_CURSOR : 0, &pc);
  CloseHandle(inR);
  CloseHandle(outW);
  if (FAILED(hr)) return false;

  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof si;
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;  // don't leak our (absent) std handles
  SIZE_T attrSize = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
  std::vector<BYTE> attrBuf(attrSize);
  si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
  InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attrSize);
  UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, pc, sizeof(pc), nullptr, nullptr);
  wstring cmd = shell;
  wstring dir = IsDir(cwd) ? cwd : L"";
  BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                           EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | (task ? CREATE_SUSPENDED : 0), nullptr,
                           dir.empty() ? nullptr : dir.c_str(), &si.StartupInfo, &pi);
  DeleteProcThreadAttributeList(si.lpAttributeList);
  if (!ok) return false;
  if (task) {  // the whole process tree in a job that dies with its last handle (kill, tab closed, window closed)
    job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job && (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li) ||
                !AssignProcessToJobObject(job, pi.hProcess))) {
      CloseHandle(job);
      job = nullptr;
    }
    quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  }

  std::weak_ptr<TermShared> weak = shared;
  HANDLE out = outR;
  TermSession* self = this;
  // (it reads to the end whatever happens: the program would hang on a full pipe, and so would closing it)
  auto buf = std::make_shared<std::vector<char>>(64 * 1024);
  std::function<void()> tell = [weak, self] {
    if (auto sh = weak.lock()) self->panel->OnSessionOutput(self);
  };
  reader = job::Thread([weak, out, tell, buf] {
    for (;;) {
      DWORD n = 0;
      if (!ReadFile(out, buf->data(), (DWORD)buf->size(), &n, nullptr) || n == 0) break;
      auto sh = weak.lock();
      if (!sh) break;
      bool post = false;
      {
        std::lock_guard lk(sh->mu);
        if (!job::Try([&] { sh->pending.append(buf->data(), n); })) sh->lost = true;
        if (!sh->posted) sh->posted = post = true;
      }
      if (post && !job::Try([&] { RunOnUI(tell); })) {
        std::lock_guard lk(sh->mu);
        sh->posted = false;
      }
    }
  });
  HANDLE proc = pi.hProcess, quitEv = quit;
  std::function<void()> ended = [weak, self] {
    if (auto sh = weak.lock()) self->panel->OnSessionExit(self);
  };
  waiter = job::Thread([proc, quitEv, ended] {
    WaitForSingleObject(proc, INFINITE);
    // a task's last output may still be on its way through the pseudo console: give it a moment before the result
    if (quitEv) WaitForSingleObject(quitEv, 150);
    job::Critical may;
    RunOnUI(ended);
  });
  if (!reader.joinable() || !waiter.joinable()) return false;  // (what was started ends with the session)
  if (task) ResumeThread(pi.hThread);
  return true;
}

void TermSession::Resize(int r, int c) {
  r = std::max(2, r), c = std::max(10, c);
  if (r == rows && c == cols) return;
  rows = r, cols = c;
  vterm_set_size(vt, rows, cols);
  vterm_screen_flush_damage(screen);
  if (pc && !exited) ResizePseudoConsole(pc, {(SHORT)cols, (SHORT)rows});  // (after the exit it would repaint over the notice)
}

TermSession::~TermSession() {
  if (quit) SetEvent(quit);
  if (job) TerminateJobObject(job, 1);
  // The reader keeps draining output while the pseudo console closes (ClosePseudoConsole can block otherwise).
  if (pc) ClosePseudoConsole(pc);
  if (pi.hProcess && WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
  if (inW) CloseHandle(inW);
  if (reader.joinable()) {
    CancelSynchronousIo(reader.native_handle());
    reader.join();
  }
  if (waiter.joinable()) waiter.join();
  shared.reset();  // callbacks still queued on the UI thread become no-ops
  if (outR) CloseHandle(outR);
  if (pi.hProcess) CloseHandle(pi.hProcess);
  if (pi.hThread) CloseHandle(pi.hThread);
  if (job) CloseHandle(job);
  if (quit) CloseHandle(quit);
  if (vt) vterm_free(vt);
}

// ---------------------------------------------------------------- panel
TerminalPanel::TerminalPanel() = default;
TerminalPanel::~TerminalPanel() = default;

bool TerminalPanel::CreatePanel(HWND parent) {
  if (!Create(parent)) return false;
  Metrics();
  return true;
}

void TerminalPanel::Metrics() {
  fontSize_ = (float)settings::GetInt(L"terminal", L"fontSize", 13) + zoom_;
  fontSize_ = std::clamp(fontSize_, 7.f, 40.f);
  wstring family = settings::Get(L"terminal", L"fontFamily", gfx::MonoFont().c_str());
  for (int i = 0; i < 4; i++) {
    fmt_[i] = gfx::MakeFormat(family, fontSize_, (i & 1) ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                              (i & 2) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, true);
    fmt_[i]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt_[i]->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fmt_[i]->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  }
  ComPtr<IDWriteTextLayout> l;
  gfx::DW()->CreateTextLayout(L"MMMMMMMMMM", 10, fmt_[0].Get(), 1000, 100, &l);
  DWRITE_TEXT_METRICS m{};
  if (l) l->GetMetrics(&m);
  cellW_ = m.widthIncludingTrailingWhitespace > 0 ? m.widthIncludingTrailingWhitespace / 10 : fontSize_ * 0.6f;
  cellH_ = std::round(fontSize_ * 1.3f);
}

void TerminalPanel::ApplyZoom(int zoom) {
  zoom_ = zoom;
  Metrics();
  ResizeSessions();
  Invalidate();
}

void TerminalPanel::ApplyTheme() {
  for (auto& s : sessions_) {
    ApplyPalette(s.get());
  }
  Invalidate();
}

void TerminalPanel::ResizeSessions() {
  int cols = (int)((W() - PadX() * 2 - 10) / cellW_);
  int rows = (int)((H() - HeaderH() - 4) / cellH_);
  if (cols < 10 || rows < 2) return;
  for (auto& s : sessions_) s->Resize(rows, cols);
}

void TerminalPanel::Resized() {
  ResizeSessions();
  Invalidate();
}

// Candidate shells in preference order. App-execution aliases (WindowsApps) can't be spawned under a
// pseudo console, so the real install locations come first and every candidate is tried in turn.
// Store apps expose zero-byte "app execution alias" reparse points in WindowsApps. They can't be started with a
// pseudo-console attribute list, but the reparse data names the real executable, which can.
static wstring ResolveAppExecLink(const wstring& path) {
  if (path.empty() || !(GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)) return path;
  HANDLE h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) return path;
  std::vector<BYTE> buf(16 * 1024);
  DWORD got = 0;
  BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf.data(), (DWORD)buf.size(), &got, nullptr);
  CloseHandle(h);
  constexpr DWORD kAppExecLink = 0x8000001B;  // IO_REPARSE_TAG_APPEXECLINK
  if (!ok || got < 12 || *(DWORD*)buf.data() != kAppExecLink) return path;
  // header: tag(4) len(2) reserved(2) version(4), then NUL-separated: package id, app id, target exe, ...
  const wchar_t* p = (const wchar_t*)(buf.data() + 12);
  const wchar_t* end = (const wchar_t*)(buf.data() + got);
  for (int field = 0; p < end; field++) {
    size_t n = wcsnlen(p, end - p);
    if (field == 2) {
      wstring target(p, n);
      return IsFile(target) ? target : path;
    }
    p += n + 1;
  }
  return path;
}

static std::vector<wstring> DefaultShells() {
  std::vector<wstring> v;
  wstring s = settings::Get(L"terminal", L"shell");
  if (!s.empty()) v.push_back(s);
  wchar_t pf[MAX_PATH] = L"C:\\Program Files";
  GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
  wstring real = wstring(pf) + L"\\PowerShell\\7\\pwsh.exe";
  if (IsFile(real)) v.push_back(QuoteArg(real) + L" -NoLogo");
  wstring pwsh = ResolveAppExecLink(FindExe(L"pwsh.exe"));
  if (!pwsh.empty() && !IEq(pwsh, real)) v.push_back(QuoteArg(pwsh) + L" -NoLogo");
  wchar_t sys[MAX_PATH];
  GetSystemDirectoryW(sys, MAX_PATH);
  v.push_back(QuoteArg(wstring(sys) + L"\\WindowsPowerShell\\v1.0\\powershell.exe") + L" -NoLogo");
  v.push_back(QuoteArg(wstring(sys) + L"\\cmd.exe"));
  return v;
}

static wstring ShellName(const wstring& cmd) {
  wstring l = Lower(cmd);
  if (l.find(L"pwsh") != wstring::npos || l.find(L"powershell") != wstring::npos) return L"pwsh";
  if (l.find(L"bash") != wstring::npos) return L"bash";
  if (l.find(L"cmd") != wstring::npos) return L"cmd";
  return PathName(Split(cmd, L' ')[0]);
}

void TerminalPanel::NewSession(const wstring& shell, const wstring& cwd) {
  std::vector<wstring> candidates = shell.empty() ? DefaultShells() : std::vector<wstring>{shell};
  wstring dir = !cwd.empty() ? cwd : !g_wb->root.empty() ? g_wb->root : _wgetenv(L"USERPROFILE") ? _wgetenv(L"USERPROFILE") : L"";
  int cols = std::max(20, (int)((W() - PadX() * 2 - 10) / cellW_));
  int rows = std::max(5, (int)((H() - HeaderH() - 4) / cellH_));
  std::unique_ptr<TermSession> s;
  wstring err;
  for (auto& cand : candidates) {
    auto t = std::make_unique<TermSession>();
    t->panel = this;
    t->shell = cand;
    t->name = ShellName(cand);
    t->cwd = dir;
    if (t->Start(rows, cols)) {
      s = std::move(t);
      break;
    }
    err += L" | " + cand + L" (" + LastErrorText() + L")";
  }
  if (!s) {
    g_wb->Notify(L"无法启动终端: " + err, 2);
    return;
  }
  sessions_.push_back(std::move(s));
  Activate((int)sessions_.size() - 1);
}

void TerminalPanel::Activate(int i) {
  if (i < 0 || i >= (int)sessions_.size()) return;
  active_ = i;
  Invalidate();
}

void TerminalPanel::CloseSession(int i) {
  if (i < 0 || i >= (int)sessions_.size()) return;
  int id = sessions_[i]->id;
  sessions_.erase(sessions_.begin() + i);
  if (onSessionClosed) onSessionClosed(id);
  if (active_ >= (int)sessions_.size()) active_ = (int)sessions_.size() - 1;
  if (sessions_.empty()) {
    active_ = -1;
    if (onClosePanel) onClosePanel();
  }
  Invalidate();
}

void TerminalPanel::KillActive() { CloseSession(active_); }

// ---------------------------------------------------------------- tasks
int TerminalPanel::IndexOf(int id) const {
  for (int i = 0; i < (int)sessions_.size(); i++)
    if (id && sessions_[i]->id == id) return i;
  return -1;
}

int TerminalPanel::RunTask(const wstring& cmdline, const wstring& cwd, const wstring& title, const string& header,
                           std::function<void(DWORD)> onExit, int replaceId) {
  static int nextId = 1000;
  wchar_t sys[MAX_PATH];
  GetSystemDirectoryW(sys, MAX_PATH);
  // /s: everything after /c, minus the outer quotes, is the command line exactly as written
  wstring shell = QuoteArg(wstring(sys) + L"\\cmd.exe") + L" /d /s /c \"" + cmdline + L"\"";
  int cols = std::max(20, (int)((W() - PadX() * 2 - 10) / cellW_));
  int rows = std::max(5, (int)((H() - HeaderH() - 4) / cellH_));
  auto t = std::make_unique<TermSession>();
  t->panel = this;
  t->shell = shell;
  t->name = title;
  t->cwd = cwd;
  t->task = true;
  t->taskState = 1;
  t->id = ++nextId;
  t->onExit = std::move(onExit);
  bool ok = t->Start(rows, cols);
  // The header goes on the screen now: the pseudo console (inherit-cursor) first asks where the cursor is, and that
  // request is only answered on this thread, later, so the program's output starts below the header.
  if (ok && !header.empty()) {
    vterm_input_write(t->vt, header.data(), header.size());
    vterm_screen_flush_damage(t->screen);
  }
  if (!ok) {
    g_wb->Notify(L"无法启动任务“" + title + L"”: " + LastErrorText(), 2);
    return 0;
  }
  int id = t->id;
  int at = IndexOf(replaceId);
  if (at >= 0) {
    int oldId = sessions_[at]->id;
    sessions_[at] = std::move(t);  // the old session (and its process tree) goes away here
    if (onSessionClosed) onSessionClosed(oldId);
  } else {
    sessions_.push_back(std::move(t));
    at = (int)sessions_.size() - 1;
  }
  Activate(at);
  return id;
}

int TerminalPanel::ActiveId() const {
  TermSession* s = Active();
  return s ? s->id : 0;
}

void TerminalPanel::ShowSession(int id) {
  int i = IndexOf(id);
  if (i >= 0) Activate(i);
}

bool TerminalPanel::KillTask(int id) {
  int i = IndexOf(id);
  if (i < 0) return false;
  TermSession* s = sessions_[i].get();
  if (s->exited) return false;
  if (s->job) TerminateJobObject(s->job, 1);
  else TerminateProcess(s->pi.hProcess, 1);
  return true;
}

void TerminalPanel::PrintTo(int id, const string& utf8) {
  int i = IndexOf(id);
  if (i < 0) return;
  TermSession* s = sessions_[i].get();
  vterm_input_write(s->vt, utf8.data(), utf8.size());
  vterm_screen_flush_damage(s->screen);
  if (s == Active()) Invalidate();
}

void TerminalPanel::SetTaskState(int id, int state) {
  int i = IndexOf(id);
  if (i < 0) return;
  sessions_[i]->taskState = state;
  Invalidate();
}

DWORD TerminalPanel::SessionPid(int id) const {
  int i = IndexOf(id);
  return i >= 0 ? sessions_[i]->pi.dwProcessId : 0;
}

static wstring RowText(const TermSession* s, int64_t row) {
  wstring line;
  for (int c = 0; c < s->cols; c++) {
    TCell cell = s->CellAbs(row, c);
    uint32_t ch = cell.ch ? cell.ch : ' ';
    if (ch > 0xFFFF) {
      line += (wchar_t)(0xD800 + ((ch - 0x10000) >> 10));
      line += (wchar_t)(0xDC00 + ((ch - 0x10000) & 0x3FF));
    } else line += (wchar_t)ch;
    if (cell.width > 1) c += cell.width - 1;
  }
  while (!line.empty() && line.back() == L' ') line.pop_back();
  return line;
}

void TerminalPanel::SetOutputTap(int id, std::function<void(std::string_view)> fn) {
  int i = IndexOf(id);
  if (i >= 0) sessions_[i]->tap = std::move(fn);
}

wstring TerminalPanel::SessionText(int id, int maxLines) const {
  int i = IndexOf(id);
  if (i < 0) return {};
  const TermSession* s = sessions_[i].get();
  int64_t total = s->AbsRows();
  std::vector<wstring> lines;
  for (int64_t r = std::max<int64_t>(0, total - maxLines); r < total; r++) lines.push_back(RowText(s, r));
  while (!lines.empty() && lines.back().empty()) lines.pop_back();
  wstring out;
  for (auto& l : lines) out += l + L"\n";
  return out;
}

bool TerminalPanel::FindVisible(int id, const wstring& needle, float& x, float& y) {
  int i = IndexOf(id);
  if (i < 0 || needle.empty()) return false;
  TermSession* s = sessions_[i].get();
  int64_t first = (int64_t)s->sb.size() - s->scrollOff;
  for (int r = 0; r < s->rows; r++) {
    // column of each character (wide characters take two cells)
    wstring line;
    std::vector<int> colOf;
    for (int c = 0; c < s->cols; c++) {
      TCell cell = s->CellAbs(first + r, c);
      line += cell.ch && cell.ch <= 0xFFFF ? (wchar_t)cell.ch : L' ';
      colOf.push_back(c);
      if (cell.width > 1) c += cell.width - 1;
    }
    size_t at = line.find(needle);
    if (at == wstring::npos) continue;
    x = PadX() + (colOf[at] + 0.5f) * cellW_;
    y = HeaderH() + 2 + (r + 0.5f) * cellH_;
    return true;
  }
  return false;
}

void TerminalPanel::OnSessionOutput(TermSession* s) {
  string data;
  bool lost;
  {
    std::lock_guard lk(s->shared->mu);
    data.swap(s->shared->pending);
    lost = std::exchange(s->shared->lost, false);
    s->shared->posted = false;
  }
  if (lost) data += "\r\n\x1b[90m[内存不足，部分输出没有显示]\x1b[0m\r\n";
  if (data.empty()) return;
  if (s->tap) s->tap(data);
  vterm_input_write(s->vt, data.data(), data.size());
  vterm_screen_flush_damage(s->screen);
  if (s == Active()) Invalidate();
}

void TerminalPanel::OnSessionExit(TermSession* s) {
  OnSessionOutput(s);  // what the process printed comes before the notice
  s->exited = true;
  GetExitCodeProcess(s->pi.hProcess, &s->exitCode);
  if (s->onExit) {  // a task prints its own result
    auto fn = std::move(s->onExit);
    s->onExit = nullptr;
    fn(s->exitCode);  // (may close the session)
    return;
  }
  string msg = "\r\n\x1b[90m[进程已退出，代码 " + std::to_string((int)s->exitCode) + "。按任意键关闭]\x1b[0m";
  vterm_input_write(s->vt, msg.data(), msg.size());
  vterm_screen_flush_damage(s->screen);
  Invalidate();
}

void TerminalPanel::Send(const wstring& text) {
  if (!Active()) NewSession();
  TermSession* s = Active();
  if (!s) return;
  s->scrollOff = 0;
  s->Write(Narrow(text));
}

void TerminalPanel::FocusTerminal() {
  if (!Active()) NewSession();
  Focus();
}

void TerminalPanel::Clear() {
  TermSession* s = Active();
  if (!s) return;
  s->sb.clear();
  s->scrollOff = 0;
  s->hasSel = false;
  // ask the shell to redraw a clean prompt
  s->Write(s->name == L"cmd" ? "cls\r" : "\x0c");
  Invalidate();
}

// ---------------------------------------------------------------- painting
wstring TerminalPanel::TabText(int i) const {
  const TermSession* s = sessions_[i].get();
  return s->Title() + (s->exited && !s->task ? L" (已退出)" : L"");  // (a task's icon says how it ended)
}

int TerminalPanel::HitButton(float x, float y) const {
  if (y < 5 || y > 30) return -1;
  for (int i = 0; i < 5; i++) {
    float bx = W() - 8 - (5 - i) * 26;
    if (x >= bx && x < bx + 24) return i;
  }
  return -1;
}

int TerminalPanel::HitTab(float x, float y, bool* close) const {
  if (y >= HeaderH()) return -1;
  float tx = 70;
  for (int i = 0; i < (int)sessions_.size(); i++) {
    float tw = std::min(180.f, gfx::TextWidth(TabText(i), gfx::Fmt(gfx::Role::UISmall)) + 48);
    if (x >= tx && x < tx + tw) {
      if (close) *close = x >= tx + tw - 22;
      return i;
    }
    tx += tw + 2;
  }
  return -1;
}

void TerminalPanel::Paint(Canvas& c) {
  const Theme& t = g_theme;
  D2D1_COLOR_F bg = Hex(t.termBg);
  c.Fill(0, 0, W(), H(), bg);
  c.Fill(0, 0, W(), 1, t.border);
  // header
  c.Text(L"终端", 16, 0, 50, HeaderH(), t.fg, gfx::Fmt(gfx::Role::UISmall));
  c.Fill(16, HeaderH() - 8, gfx::TextWidth(L"终端", gfx::Fmt(gfx::Role::UISmall)), 1, t.accent);
  float tx = 70;
  for (int i = 0; i < (int)sessions_.size(); i++) {
    wstring title = TabText(i);
    float tw = std::min(180.f, gfx::TextWidth(title, gfx::Fmt(gfx::Role::UISmall)) + 48);
    bool act = i == active_;
    if (act) c.FillRound(tx, 6, tw, 23, 3, t.selectedInactive);
    else if (i == hoverTab_) c.FillRound(tx, 6, tw, 23, 3, t.hover);
    switch (sessions_[i]->taskState) {  // a task's tab shows how it is doing
      case 1: c.Icon(ic::Sync, tx + 12, 17.5f, act ? t.fg : t.fgMuted, gfx::Role::IconSmall); break;
      case 2: c.Icon(ic::Check, tx + 12, 17.5f, t.gitAdded, gfx::Role::IconSmall); break;
      case 3: c.Icon(ic::Error, tx + 12, 17.5f, t.gitDeleted, gfx::Role::IconSmall); break;
      default: c.Icon(ic::Terminal, tx + 12, 17.5f, act ? t.fg : t.fgMuted, gfx::Role::IconSmall);
    }
    c.Text(title, tx + 24, 6, tw - 46, 23, act ? t.fg : t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    if (act || i == hoverTab_) {
      if (i == hoverTab_ && hoverTabClose_) c.FillRound(tx + tw - 21, 9, 17, 17, 3, t.hover);
      c.Icon(ic::Close, tx + tw - 12.5f, 17.5f, t.fg, gfx::Role::IconSmall);
    }
    tx += tw + 2;
  }
  const wchar_t btns[5] = {ic::Add, ic::ChevronDown, ic::Trash, maximized ? ic::ChevronDown : ic::ChevronUp, ic::Close};
  for (int i = 0; i < 5; i++) {
    float bx = W() - 8 - (5 - i) * 26;
    if (hoverBtn_ == i) c.FillRound(bx, 6, 24, 23, 4, t.hover);
    c.Icon(btns[i], bx + 12, 17.5f, t.fg, i == 1 ? gfx::Role::IconSmall : gfx::Role::Icon);
  }
  TermSession* s = Active();
  if (!s) {
    c.Text(L"没有打开的终端。点击 + 新建终端 (Ctrl+Shift+`)", PadX(), HeaderH() + 8, W() - 24, 22, t.fgMuted,
           gfx::Fmt(gfx::Role::UI));
    return;
  }
  // cells
  float top = HeaderH();
  c.PushClip(0, top, W(), H() - top);
  int64_t firstAbs = (int64_t)s->sb.size() - s->scrollOff;
  int64_t sr1 = 0, sr2 = -1;
  int sc1 = 0, sc2 = 0;
  if (s->hasSel) {
    sr1 = s->anchorRow, sc1 = s->anchorCol, sr2 = s->caretRow, sc2 = s->caretCol;
    if (sr1 > sr2 || (sr1 == sr2 && sc1 > sc2)) std::swap(sr1, sr2), std::swap(sc1, sc2);
  }
  ComPtr<ID2D1SolidColorBrush> brush;
  c.rt->CreateSolidColorBrush(Hex(t.termFg), &brush);
  wstring run;
  for (int r = 0; r < s->rows; r++) {
    int64_t a = firstAbs + r;
    if (a < 0 || a >= s->AbsRows()) continue;
    float y = top + 2 + r * cellH_;
    // backgrounds and selection
    for (int col = 0; col < s->cols; col++) {
      TCell cell = s->CellAbs(a, col);
      bool rev = (cell.attr & A_REVERSE) != 0;
      bool hasBg = rev || !(cell.attr & A_DEFBG);
      if (hasBg) {
        uint32_t b = rev ? ((cell.attr & A_DEFFG) ? t.termFg : cell.fg) : cell.bg;
        c.Fill(PadX() + col * cellW_, y, cellW_ * cell.width + 0.5f, cellH_, Hex(b));
      }
      bool inSel = s->hasSel && a >= sr1 && a <= sr2 && (a != sr1 || col >= sc1) && (a != sr2 || col < sc2);
      if (inSel) c.Fill(PadX() + col * cellW_, y, cellW_ * cell.width, cellH_, Hex(t.edSelection, 0.85f));
      if (cell.width > 1) col += cell.width - 1;
    }
    // text runs: ASCII cells with identical attributes are drawn together, other characters one by one
    int col = 0;
    while (col < s->cols) {
      TCell cell = s->CellAbs(a, col);
      if (cell.ch == 0 || cell.ch == ' ') {
        col += std::max<int>(1, cell.width);
        continue;
      }
      int start = col;
      bool rev = (cell.attr & A_REVERSE) != 0;
      uint32_t fg = rev ? ((cell.attr & A_DEFBG) ? t.termBg : cell.bg) : ((cell.attr & A_DEFFG) ? t.termFg : cell.fg);
      uint8_t style = cell.attr & (A_BOLD | A_ITALIC);
      uint8_t deco = cell.attr & (A_UNDER | A_STRIKE);
      run.clear();
      if (cell.ch < 0x7F && cell.width == 1) {
        while (col < s->cols) {
          TCell n = s->CellAbs(a, col);
          if (n.width != 1 || n.ch >= 0x7F || (n.attr & ~(A_DEFBG)) != (cell.attr & ~(A_DEFBG)) || n.fg != cell.fg) break;
          if (!(n.attr & A_REVERSE) == !(cell.attr & A_REVERSE) && (n.attr & A_REVERSE) && n.bg != cell.bg) break;
          run += n.ch ? (wchar_t)n.ch : L' ';
          col++;
        }
      } else {
        if (cell.ch > 0xFFFF) {
          run += (wchar_t)(0xD800 + ((cell.ch - 0x10000) >> 10));
          run += (wchar_t)(0xDC00 + ((cell.ch - 0x10000) & 0x3FF));
        } else run += (wchar_t)cell.ch;
        col += std::max<int>(1, cell.width);
      }
      int fi = ((style & A_BOLD) ? 1 : 0) | ((style & A_ITALIC) ? 2 : 0);
      brush->SetColor(Hex(fg));
      float x = PadX() + start * cellW_;
      float w = (col - start) * cellW_;
      D2D1_RECT_F rc{x, y, x + std::max(w, cellW_ * 2) + 50, y + cellH_};
      c.rt->DrawText(run.c_str(), (UINT32)run.size(), fmt_[fi].Get(), rc, brush.Get(),
                     D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
      if (deco & A_UNDER) c.Fill(x, y + cellH_ - 2, w, 1, Hex(fg));
      if (deco & A_STRIKE) c.Fill(x, y + cellH_ / 2, w, 1, Hex(fg));
    }
  }
  // cursor
  if (s->scrollOff == 0 && s->cursorVisible && !s->exited) {
    float x = PadX() + s->cursor.col * cellW_, y = top + 2 + s->cursor.row * cellH_;
    D2D1_COLOR_F cc = Hex(t.termFg);
    if (!HasFocus()) c.Stroke(x + 0.5f, y + 0.5f, cellW_ - 1, cellH_ - 1, cc);
    else if (s->cursorShape == VTERM_PROP_CURSORSHAPE_BLOCK) {
      c.Fill(x, y, cellW_, cellH_, cc);
      TCell cell = s->CellAbs((int64_t)s->sb.size() + s->cursor.row, s->cursor.col);
      if (cell.ch && cell.ch != ' ' && cell.ch < 0xFFFF) {
        wchar_t ch = (wchar_t)cell.ch;
        brush->SetColor(Hex(t.termBg));
        D2D1_RECT_F rc{x, y, x + cellW_ * 2, y + cellH_};
        c.rt->DrawText(&ch, 1, fmt_[0].Get(), rc, brush.Get());
      }
    } else if (s->cursorShape == VTERM_PROP_CURSORSHAPE_UNDERLINE) c.Fill(x, y + cellH_ - 2, cellW_, 2, cc);
    else c.Fill(x, y, 2, cellH_, cc);
  }
  if (hoverLink_.row >= firstAbs && hoverLink_.row < firstAbs + s->rows) {
    float y = top + 2 + (float)(hoverLink_.row - firstAbs) * cellH_;
    c.Fill(PadX() + hoverLink_.c0 * cellW_, y + cellH_ - 2, (hoverLink_.c1 - hoverLink_.c0) * cellW_, 1, t.link);
  }
  c.PopClip();
  // scrollbar
  vbar_.total = (double)s->AbsRows();
  vbar_.page = s->rows;
  vbar_.pos = (double)firstAbs;
  vbar_.SetTrack(W() - 10, top, H() - top);
  vbar_.Paint(c);
}

// ---------------------------------------------------------------- input
void TerminalPanel::CellAt(float x, float y, int64_t& row, int& col) const {
  TermSession* s = Active();
  int r = (int)std::floor((y - HeaderH() - 2) / cellH_);
  r = std::clamp(r, 0, s->rows - 1);
  col = std::clamp((int)std::round((x - PadX()) / cellW_), 0, s->cols);
  row = (int64_t)s->sb.size() - s->scrollOff + r;
}

bool ResolveOutputPath(wstring p, const std::vector<wstring>& bases, const std::vector<wstring>* index,
                       const wstring& root, wstring& out) {
  std::replace(p.begin(), p.end(), L'/', L'\\');
  while (IStarts(p, L".\\")) p.erase(0, 2);
  if (p.empty()) return false;
  if ((p.size() > 2 && p[1] == L':') || IStarts(p, L"\\\\")) {
    out = p;
    return IsFile(p);
  }
  for (int pass = 0; pass < 2; pass++) {
    for (auto& b : bases) {
      out = PathJoin(b, p);
      if (IsFile(out)) return true;
    }
    if (!IStarts(p, L"a\\") && !IStarts(p, L"b\\")) break;
    p.erase(0, 2);
  }
  if (!index || root.empty()) return false;
  wstring lp = Lower(p), tail = L"\\" + lp;
  int found = 0;
  for (auto& rel : *index) {
    if (rel.size() < lp.size()) continue;
    wstring lr = Lower(rel);
    if (lr == lp || (lr.size() > tail.size() && lr.compare(lr.size() - tail.size(), tail.size(), tail) == 0)) {
      if (++found > 1) return false;
      out = PathJoin(root, rel);
    }
  }
  return found == 1;
}

std::vector<wstring> OutputPathBases(const wstring& cwd) {
  std::vector<wstring> bases;
  if (!cwd.empty()) bases.push_back(cwd);
  if (!g_wb->root.empty()) bases.push_back(g_wb->root);
  for (auto& st : git::Repos())
    if (st->repo) bases.push_back(st->top);
  return bases;
}

// Resolves a path printed by a program: absolute, relative to the session's directory, the workspace or a
// repository (also with git's a/ b/ prefixes), or the single workspace file ending with it.
static bool ResolveTermPath(const wstring& p, const wstring& cwd, wstring& out) {
  auto index = fileindex::Get();
  return ResolveOutputPath(p, OutputPathBases(cwd), index.get(), g_wb->root, out);
}

bool TerminalPanel::LinkAt(float x, float y, Link& out) const {
  TermSession* s = Active();
  if (!s || y < HeaderH() + 2) return false;
  int r = (int)std::floor((y - HeaderH() - 2) / cellH_), col = (int)std::floor((x - PadX()) / cellW_);
  if (r < 0 || r >= s->rows || col < 0 || col >= s->cols) return false;
  int64_t row = (int64_t)s->sb.size() - s->scrollOff + r;
  if (hoverLink_.row == row && col >= hoverLink_.c0 && col < hoverLink_.c1) {
    out = hoverLink_;
    return true;
  }
  // the row as text, with the cell of every character
  wstring text;
  std::vector<int> cells;
  for (int c = 0; c < s->cols; c++) {
    TCell cell = s->CellAbs(row, c);
    uint32_t ch = cell.ch ? cell.ch : ' ';
    if (ch > 0xFFFF) {
      text += (wchar_t)(0xD800 + ((ch - 0x10000) >> 10));
      text += (wchar_t)(0xDC00 + ((ch - 0x10000) & 0x3FF));
      cells.push_back(c);
    } else text += (wchar_t)ch;
    cells.push_back(c);
    if (cell.width > 1) c += cell.width - 1;
  }
  int n = (int)text.size(), i = -1;
  for (int k = 0; k < n && cells[k] <= col; k++) i = k;
  auto stop = [](wchar_t ch) { return ch <= 0x20 || wcschr(L"\"'<>|`*=", ch) || (ch >= 0x2500 && ch < 0x2600); };
  if (i < 0 || stop(text[i])) return false;
  int a = i, e = i + 1;
  while (a > 0 && !stop(text[a - 1])) a--;
  while (e < n && !stop(text[e])) e++;
  // surrounding punctuation: "(src/a.c:3)," -> "src/a.c:3"
  auto count = [&](wchar_t ch) { return std::count(text.begin() + a, text.begin() + e, ch); };
  for (bool again = true; again && e > a;) {
    again = false;
    wchar_t first = text[a], last = text[e - 1];
    if (wcschr(L".,;:!?", last)) e--, again = true;
    else if (wcschr(L"([{", first)) a++, again = true;
    else if ((last == L')' && count(L'(') < count(L')')) || (last == L']' && count(L'[') < count(L']')) || last == L'}')
      e--, again = true;
  }
  if (e - a < 3 || i < a || i >= e) return false;
  wstring tok = text.substr(a, e - a);
  Link l;
  l.row = row;
  l.c0 = cells[a];
  l.c1 = e < n ? cells[e] : s->cols;
  if (IStarts(tok, L"http://") || IStarts(tok, L"https://")) {
    l.url = true;
    l.target = tok;
    out = l;
    return true;
  }
  if (tok.find_first_of(L"./\\") == wstring::npos) return false;
  // position suffixes: file:12:5, file:12, file(12,5), file(12), file#L12
  wstring path = tok;
  auto digits = [](const wstring& v) { return !v.empty() && v.find_first_not_of(L"0123456789") == wstring::npos; };
  size_t hash = path.find(L"#L");
  if (hash != wstring::npos) {
    l.line = _wtoi(path.c_str() + hash + 2);
    path.resize(hash);
  } else if (path.back() == L')' && path.rfind(L'(') != wstring::npos) {
    size_t open = path.rfind(L'(');
    auto nums = Split(path.substr(open + 1, path.size() - open - 2), L',');
    if (!nums.empty() && nums.size() <= 2 && digits(nums[0]) && (nums.size() == 1 || digits(nums[1]))) {
      l.line = _wtoi(nums[0].c_str());
      if (nums.size() == 2) l.col = _wtoi(nums[1].c_str());
      path.resize(open);
    }
  } else {
    int nums[2], cnt = 0;
    while (cnt < 2) {
      size_t colon = path.rfind(L':');
      if (colon == wstring::npos || colon < 2 || !digits(path.substr(colon + 1))) break;
      nums[cnt++] = _wtoi(path.c_str() + colon + 1);
      path.resize(colon);
    }
    if (cnt == 1) l.line = nums[0];
    else if (cnt == 2) l.line = nums[1], l.col = nums[0];
  }
  if (!ResolveTermPath(path, s->cwd, l.target)) return false;
  out = l;
  return true;
}

bool TerminalPanel::OpenLinkAt(float x, float y) {
  Link l;
  if (!LinkAt(x, y, l)) return false;
  hoverLink_ = Link{};
  OpenLink(l);
  return true;
}

void TerminalPanel::OpenLink(const Link& l) {
  if (l.url) OpenUrl(l.target);
  else g_wb->OpenFile(l.target, l.line > 0 ? l.line : -1, l.col > 0 ? l.col : -1);
}

HCURSOR TerminalPanel::CursorAt(float x, float y) {
  if (hoverLink_.row >= 0 && (GetKeyState(VK_CONTROL) & 0x8000)) return LoadCursor(nullptr, IDC_HAND);
  return LoadCursor(nullptr, y > HeaderH() && Active() && !vbar_.Hit(x, y) ? IDC_IBEAM : IDC_ARROW);
}

void TerminalPanel::MouseMove(float x, float y, unsigned mods) {
  TermSession* s = Active();
  {
    Link l;
    bool on = (mods & MOD_CTRL_) && !selecting_ && !vbar_.dragging && LinkAt(x, y, l);
    if (!on) l = Link{};
    if (l.row != hoverLink_.row || l.c0 != hoverLink_.c0 || l.c1 != hoverLink_.c1) {
      hoverLink_ = l;
      Invalidate();
      if (on) ShowTip(hwnd, l.url ? l.target : l.target + (l.line > 0 ? Format(L":%d", l.line) : L""));
      else HideTip();
    }
  }
  if (vbar_.dragging && s) {
    if (vbar_.Move(x, y)) {
      s->scrollOff = std::clamp<int64_t>((int64_t)s->sb.size() - (int64_t)vbar_.pos, 0, s->sb.size());
      Invalidate();
    }
    return;
  }
  if (selecting_ && s) {
    if (y < HeaderH()) s->scrollOff = std::min<int64_t>(s->scrollOff + 1, s->sb.size());
    else if (y > H()) s->scrollOff = std::max<int64_t>(s->scrollOff - 1, 0);
    CellAt(x, y, s->caretRow, s->caretCol);
    s->hasSel = s->caretRow != s->anchorRow || s->caretCol != s->anchorCol;
    Invalidate();
    return;
  }
  bool close = false;
  int ht = HitTab(x, y, &close), hb = HitButton(x, y);
  if (ht != hoverTab_ || close != hoverTabClose_ || hb != hoverBtn_) {
    hoverTab_ = ht, hoverTabClose_ = close, hoverBtn_ = hb;
    Invalidate();
    static const wchar_t* tips[5] = {L"新建终端 (Ctrl+Shift+`)", L"选择 Shell", L"终止终端", L"最大化/还原面板",
                                     L"关闭面板"};
    if (hb >= 0) ShowTip(hwnd, tips[hb]);
    else HideTip();
  }
}

void TerminalPanel::MouseLeave() {
  hoverTab_ = hoverBtn_ = -1;
  hoverLink_ = Link{};
  HideTip();
  Invalidate();
}

void TerminalPanel::MouseDown(float x, float y, int b, unsigned mods, bool dbl) {
  HideTip();
  TermSession* s = Active();
  if (s && vbar_.Down(x, y)) {
    s->scrollOff = std::clamp<int64_t>((int64_t)s->sb.size() - (int64_t)vbar_.pos, 0, s->sb.size());
    Capture(true);
    Invalidate();
    return;
  }
  int hb = HitButton(x, y);
  if (hb >= 0) {
    switch (hb) {
      case 0: NewSession(); Focus(); break;
      case 1: ShellMenu(); break;
      case 2: KillActive(); break;
      case 3: if (onToggleMaximize) onToggleMaximize(); break;
      case 4: if (onClosePanel) onClosePanel(); break;
    }
    return;
  }
  bool close = false;
  int ht = HitTab(x, y, &close);
  if (ht >= 0) {
    if (close || b == 2) CloseSession(ht);
    else {
      Activate(ht);
      Focus();
    }
    return;
  }
  Focus();
  if (!s || y < HeaderH()) return;
  if (b == 1) {  // right click: copy selection, else paste
    if (s->hasSel) {
      Copy();
      s->hasSel = false;
    } else Paste();
    Invalidate();
    return;
  }
  if (b != 0) return;
  if ((mods & MOD_CTRL_) && OpenLinkAt(x, y)) return;
  int64_t row;
  int col;
  CellAt(x, y, row, col);
  if (dbl) {  // select word
    auto isW = [](uint32_t ch) { return ch > 0x20 && !wcschr(L" \t\"'()[]{}<>|,;", (wchar_t)ch); };
    int a = std::min(col, s->cols - 1), e = a;
    while (a > 0 && isW(s->CellAbs(row, a - 1).ch)) a--;
    while (e < s->cols && isW(s->CellAbs(row, e).ch)) e++;
    s->anchorRow = s->caretRow = row;
    s->anchorCol = a, s->caretCol = e;
    s->hasSel = e > a;
    Invalidate();
    return;
  }
  if ((mods & MOD_SHIFT_) && s->hasSel) {
    s->caretRow = row, s->caretCol = col;
  } else {
    s->anchorRow = s->caretRow = row;
    s->anchorCol = s->caretCol = col;
    s->hasSel = false;
  }
  selecting_ = true;
  Capture(true);
  Invalidate();
}

void TerminalPanel::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  selecting_ = false;
  Capture(false);
  if (TermSession* s = Active(); s && s->hasSel && settings::GetBool(L"terminal", L"copyOnSelect", false)) Copy();
}

void TerminalPanel::Wheel(float n, bool, unsigned mods) {
  TermSession* s = Active();
  if (!s) return;
  if (mods & MOD_CTRL_) {
    g_wb->ApplyZoom(n > 0 ? 1 : -1);
    return;
  }
  int lines = (int)std::round(n * 3);
  if (s->altscreen) {  // full-screen apps (less, vim): send arrow keys
    for (int i = 0; i < std::abs(lines); i++) vterm_keyboard_key(s->vt, lines > 0 ? VTERM_KEY_UP : VTERM_KEY_DOWN, VTERM_MOD_NONE);
    return;
  }
  s->scrollOff = std::clamp<int64_t>(s->scrollOff + lines, 0, s->sb.size());
  Invalidate();
}

wstring TerminalPanel::SelectionText(TermSession* s) const {
  if (!s->hasSel) return {};
  int64_t r1 = s->anchorRow, r2 = s->caretRow;
  int c1 = s->anchorCol, c2 = s->caretCol;
  if (r1 > r2 || (r1 == r2 && c1 > c2)) std::swap(r1, r2), std::swap(c1, c2);
  wstring out;
  for (int64_t r = r1; r <= r2; r++) {
    int a = r == r1 ? c1 : 0, b = r == r2 ? c2 : s->cols;
    wstring line;
    for (int col = a; col < b; col++) {
      TCell cell = s->CellAbs(r, col);
      uint32_t ch = cell.ch ? cell.ch : ' ';
      if (ch > 0xFFFF) {
        line += (wchar_t)(0xD800 + ((ch - 0x10000) >> 10));
        line += (wchar_t)(0xDC00 + ((ch - 0x10000) & 0x3FF));
      } else line += (wchar_t)ch;
      if (cell.width > 1) col += cell.width - 1;
    }
    while (!line.empty() && line.back() == L' ') line.pop_back();
    out += line;
    if (r != r2) out += L"\r\n";
  }
  return out;
}

void TerminalPanel::Copy() {
  TermSession* s = Active();
  if (s && s->hasSel) SetClipboardText(hwnd, SelectionText(s));
}

void TerminalPanel::Paste() {
  PasteText(GetClipboardText(hwnd));
}

void TerminalPanel::PasteText(const wstring& text) {
  if (text.empty()) return;
  if (!Active()) NewSession();
  TermSession* s = Active();
  if (!s) return;
  // normalize newlines to CR, as typed
  wstring norm;
  for (size_t i = 0; i < text.size(); i++) {
    if (text[i] == L'\r' && i + 1 < text.size() && text[i + 1] == L'\n') continue;
    norm += text[i] == L'\n' ? L'\r' : text[i];
  }
  s->scrollOff = 0;
  vterm_keyboard_start_paste(s->vt);
  s->Write(Narrow(norm));
  vterm_keyboard_end_paste(s->vt);
}

bool TerminalPanel::KeyDown(UINT vk, unsigned mods) {
  TermSession* s = Active();
  if (!s) return false;
  bool ctrl = mods & MOD_CTRL_, shift = mods & MOD_SHIFT_, alt = mods & MOD_ALT_;
  if (s->exited) {
    // any key closes the tab, except the ones that read what is left in it: modifiers, copying, scrolling
    if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN) return true;
    if ((ctrl && (vk == 'C' || vk == VK_INSERT)) || (ctrl && shift && vk == 'C')) {
      Copy();
      s->hasSel = false;
      Invalidate();
      return true;
    }
    if (shift && (vk == VK_PRIOR || vk == VK_NEXT)) {
      s->scrollOff = std::clamp<int64_t>(s->scrollOff + (vk == VK_PRIOR ? s->rows - 1 : -(s->rows - 1)), 0, s->sb.size());
      Invalidate();
      return true;
    }
    if (ctrl && shift && (vk == VK_HOME || vk == VK_END)) {
      s->scrollOff = vk == VK_HOME ? (int64_t)s->sb.size() : 0;
      Invalidate();
      return true;
    }
    CloseSession(active_);
    return true;
  }
  // clipboard
  if ((ctrl && shift && vk == 'C') || (ctrl && vk == VK_INSERT) || (ctrl && !shift && vk == 'C' && s->hasSel)) {
    Copy();
    s->hasSel = false;
    Invalidate();
    return true;
  }
  if ((ctrl && vk == 'V') || (shift && vk == VK_INSERT)) {
    Paste();
    return true;
  }
  if (shift && (vk == VK_PRIOR || vk == VK_NEXT)) {
    s->scrollOff = std::clamp<int64_t>(s->scrollOff + (vk == VK_PRIOR ? s->rows - 1 : -(s->rows - 1)), 0, s->sb.size());
    Invalidate();
    return true;
  }
  if (ctrl && shift && (vk == VK_HOME || vk == VK_END)) {
    s->scrollOff = vk == VK_HOME ? (int64_t)s->sb.size() : 0;
    Invalidate();
    return true;
  }
  int vmod = (shift ? VTERM_MOD_SHIFT : 0) | (alt ? VTERM_MOD_ALT : 0) | (ctrl ? VTERM_MOD_CTRL : 0);
  VTermKey key = VTERM_KEY_NONE;
  switch (vk) {
    case VK_RETURN: key = VTERM_KEY_ENTER; break;
    case VK_TAB: key = VTERM_KEY_TAB; break;
    case VK_BACK: key = VTERM_KEY_BACKSPACE; break;
    case VK_ESCAPE: key = VTERM_KEY_ESCAPE; break;
    case VK_UP: key = VTERM_KEY_UP; break;
    case VK_DOWN: key = VTERM_KEY_DOWN; break;
    case VK_LEFT: key = VTERM_KEY_LEFT; break;
    case VK_RIGHT: key = VTERM_KEY_RIGHT; break;
    case VK_INSERT: key = VTERM_KEY_INS; break;
    case VK_DELETE: key = VTERM_KEY_DEL; break;
    case VK_HOME: key = VTERM_KEY_HOME; break;
    case VK_END: key = VTERM_KEY_END; break;
    case VK_PRIOR: key = VTERM_KEY_PAGEUP; break;
    case VK_NEXT: key = VTERM_KEY_PAGEDOWN; break;
    default:
      if (vk >= VK_F1 && vk <= VK_F12) key = (VTermKey)VTERM_KEY_FUNCTION(vk - VK_F1 + 1);
  }
  s->scrollOff = 0;
  if (s->hasSel && vk != VK_SHIFT && vk != VK_CONTROL && vk != VK_MENU) {
    s->hasSel = false;
    Invalidate();
  }
  if (key != VTERM_KEY_NONE) {
    if (key == VTERM_KEY_BACKSPACE && ctrl) {
      s->Write("\x17", 1);  // ^W: delete word
      return true;
    }
    vterm_keyboard_key(s->vt, key, (VTermModifier)vmod);
    return true;
  }
  if (ctrl && !alt) {
    char code = 0;
    if (vk >= 'A' && vk <= 'Z') code = (char)(vk - 'A' + 1);
    else if (vk == VK_OEM_4) code = 0x1B;  // [
    else if (vk == VK_OEM_5) code = 0x1C;  // backslash
    else if (vk == VK_OEM_6) code = 0x1D;  // ]
    else if (vk == VK_SPACE || vk == '2') code = 0;
    else return false;
    s->Write(&code, 1);
    return true;
  }
  return false;
}

void TerminalPanel::Char(wchar_t ch) {
  TermSession* s = Active();
  if (!s || s->exited) return;
  if (ch < 0x20 && ch != 0x1B) return;  // handled in KeyDown
  if (IS_HIGH_SURROGATE(ch)) {
    highSurrogate_ = ch;
    return;
  }
  uint32_t cp = ch;
  if (IS_LOW_SURROGATE(ch) && highSurrogate_) cp = 0x10000 + ((highSurrogate_ - 0xD800) << 10) + (ch - 0xDC00);
  highSurrogate_ = 0;
  unsigned mods = CurrentMods();
  vterm_keyboard_unichar(s->vt, cp, (mods & MOD_ALT_) && !(mods & MOD_CTRL_) ? VTERM_MOD_ALT : VTERM_MOD_NONE);
}

LRESULT TerminalPanel::Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) {
  // Alt+key arrives as WM_SYSCHAR; forward as ESC-prefixed input (but leave Alt+F4 etc. alone).
  if (msg == WM_SYSCHAR && Active() && wp >= 0x20) {
    vterm_keyboard_unichar(Active()->vt, (uint32_t)wp, VTERM_MOD_ALT);
    handled = true;
    return 0;
  }
  handled = false;
  return 0;
}

void TerminalPanel::FocusChanged(bool) { Invalidate(); }

void TerminalPanel::Timer(UINT_PTR) {}

void TerminalPanel::ShellMenu() {
  struct Opt {
    wstring label, cmd;
  };
  std::vector<Opt> opts;
  wstring pwsh = FindExe(L"pwsh.exe"), ps = FindExe(L"powershell.exe"), bash = FindExe(L"bash.exe");
  if (!pwsh.empty()) opts.push_back({L"PowerShell 7", QuoteArg(pwsh) + L" -NoLogo"});
  if (!ps.empty()) opts.push_back({L"Windows PowerShell", QuoteArg(ps) + L" -NoLogo"});
  opts.push_back({L"命令提示符 (cmd)", L"cmd.exe"});
  // Git Bash lives next to git
  wstring git = GitExe();
  if (!git.empty()) {
    wstring gb = PathJoin(PathParent(PathParent(git)), L"bin\\bash.exe");
    if (IsFile(gb)) opts.push_back({L"Git Bash", QuoteArg(gb) + L" --login -i"});
  }
  if (!bash.empty() && bash.find(L"System32") != wstring::npos) opts.push_back({L"WSL Bash", QuoteArg(bash)});
  HMENU m = CreatePopupMenu();
  wstring def = settings::Get(L"terminal", L"shell");
  for (int i = 0; i < (int)opts.size(); i++) AppendMenuW(m, MF_STRING, 1 + i, opts[i].label.c_str());
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  HMENU defm = CreatePopupMenu();
  for (int i = 0; i < (int)opts.size(); i++)
    AppendMenuW(defm, MF_STRING | (opts[i].cmd == def ? MF_CHECKED : 0), 100 + i, opts[i].label.c_str());
  AppendMenuW(m, MF_POPUP, (UINT_PTR)defm, L"设置默认 Shell");
  AppendMenuW(m, MF_STRING | (Active() ? 0 : MF_GRAYED), 200, L"清除终端");
  POINT p{(LONG)Px(W() - 8 - 4 * 26), (LONG)Px(30)};
  ClientToScreen(hwnd, &p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd >= 1 && cmd <= (int)opts.size()) {
    NewSession(opts[cmd - 1].cmd);
    Focus();
  } else if (cmd >= 100 && cmd < 100 + (int)opts.size()) {
    settings::Set(L"terminal", L"shell", opts[cmd - 100].cmd);
  } else if (cmd == 200) Clear();
}
