// Integrated terminal: ConPTY child process + libvterm emulation, rendered with Direct2D.
#pragma once
#include "pane.h"

struct TermSession;
struct TermFind;     // (terminal_impl.h, termfind.cpp)
struct TermFindJob;
struct StatusItem;

// Resolves a path printed by a program: absolute, relative to one of `bases` (also with git's a/ b/ prefixes), or
// else the single file of `index` (paths relative to `root`) ending with it. Any thread.
bool ResolveOutputPath(wstring p, const std::vector<wstring>& bases, const std::vector<wstring>* index,
                       const wstring& root, wstring& out);
// The bases for a program running in `cwd`: cwd, the workspace folder, the repositories. UI thread.
std::vector<wstring> OutputPathBases(const wstring& cwd);

class TerminalPanel : public Pane {
 public:
  TerminalPanel();
  ~TerminalPanel();
  bool CreatePanel(HWND parent);
  void NewSession(const wstring& shell = L"", const wstring& cwd = L"");
  void KillActive();
  void Send(const wstring& text);  // typed into the active session (creates one if needed)
  bool HasSessions() const { return !sessions_.empty(); }
  int Count() const { return (int)sessions_.size(); }
  void FocusTerminal();
  void ApplyTheme();
  void ApplyZoom(int zoom);
  void Copy();
  void Paste();
  bool OpenLinkAt(float x, float y);  // the file path or URL printed at this point (DIPs); false if none
  bool Running() const;     // the active terminal has a program that has not ended
  bool TakesPaste() const;  // the active program asked for bracketed paste: several lines reach it as one text
  void PasteText(const wstring& text);  // as a (bracketed) paste: multi-line text is not run line by line
  void Clear();
  std::function<void()> onClosePanel, onToggleMaximize;
  bool maximized = false;

  // Task sessions: `cmdline` runs through cmd.exe in `cwd`, in a tab with a fixed title. Its process tree lives in a
  // job object, so killing the task or closing the tab (or the window) ends every process it started. `header` is
  // printed first. `onExit` gets the exit code once the output is drained; the tab stays until a key is pressed.
  // `replaceId`: an existing session whose tab the new one takes (that session is closed). Returns the session id
  // (0 on failure, already reported).
  int RunTask(const wstring& cmdline, const wstring& cwd, const wstring& title, const string& header,
              std::function<void(DWORD code)> onExit, int replaceId = 0);
  bool HasSession(int id) const { return IndexOf(id) >= 0; }
  int ActiveId() const;                      // the session of the active tab (0: none, or not a task session)
  void ShowSession(int id);                  // makes it the active tab
  bool KillTask(int id);                     // ends the process tree; the tab keeps its output
  void PrintTo(int id, const string& utf8);  // into the session's screen (not sent to the program)
  void SetTaskState(int id, int state);      // tab icon: 1 running, 2 succeeded, 3 failed
  DWORD SessionPid(int id) const;
  wstring SessionText(int id, int maxLines = 3000) const;  // scrollback + screen, trailing blanks trimmed
  // Everything a task session's program writes, as received (VT sequences included), on the UI thread.
  void SetOutputTap(int id, std::function<void(std::string_view)> fn);
  // Where `needle` is shown in the visible rows of a session (DIPs, its first character), for tests.
  bool FindVisible(int id, const wstring& needle, float& x, float& y);
  std::function<void(int id)> onSessionClosed;

  // Find in the active terminal: scrollback and screen (termfind.cpp)
  void OpenFind();
  bool FindHasFocus() const;

  // What asks for the user (attention.h): a bell, a notification, a task that ended. The tab is marked until it is
  // looked at; with the window behind others the taskbar button flashes.
  void TaskEnded(int id, const wstring& text, int level);
  void WindowActivated();
  void AddStatusItems(std::vector<StatusItem>& items);  // marked terminals while the panel is hidden

  wstring Remote(const wstring& op, const wstring& arg);  // test hook: view terminal <op> [arg]

  void OnSessionOutput(TermSession* s);  // internal
  void OnSessionExit(TermSession* s);    // internal

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void Char(wchar_t ch) override;
  void FocusChanged(bool f) override;
  HCURSOR CursorAt(float x, float y) override;
  void Timer(UINT_PTR id) override;
  LRESULT Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) override;

 private:
  std::vector<std::unique_ptr<TermSession>> sessions_;
  int active_ = -1;
  ComPtr<IDWriteTextFormat> fmt_[4];  // regular, bold, italic, bold italic
  float fontSize_ = 13, cellW_ = 8, cellH_ = 17;
  int zoom_ = 0;
  int hoverTab_ = -1, hoverBtn_ = -1;
  bool hoverTabClose_ = false;
  bool selecting_ = false;
  wchar_t highSurrogate_ = 0;
  ScrollBar vbar_;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);

  static constexpr int kButtons = 6;
  float HeaderH() const { return 35; }
  float PadX() const { return 12; }
  float TabsLeft() const { return W() < 360 ? 10.f : 70.f; }
  float TabsRight() const { return W() - 8 - kButtons * 26 - 6; }
  TermSession* Active() const { return active_ >= 0 && active_ < (int)sessions_.size() ? sessions_[active_].get() : nullptr; }
  int IndexOf(int id) const;
  wstring TabText(int i) const;
  wstring TabTip(int i) const;  // why it is marked
  std::vector<std::pair<float, float>> TabRects() const;
  void Metrics();
  void ResizeSessions();
  void CellAt(float x, float y, int64_t& row, int& col) const;
  void Activate(int i);
  void ActiveChanged();
  void CloseSession(int i);
  void ShellMenu();
  int HitTab(float x, float y, bool* close) const;
  int HitButton(float x, float y) const;
  wstring SelectionText(TermSession* s) const;
  // Links: the ones a program marked (OSC 8; underlined under the mouse, opened with Ctrl+click), else file paths
  // (with optional :line:col) and URLs found in the text (with Ctrl held)
  struct Link {
    int64_t row = -1, row1 = -1;  // TermSession::dropped + index
    int c0 = 0, c1 = 0;           // cells [c0, c1) of the row
    wstring target;
    int line = -1, col = -1;
    bool url = false;
    uint16_t osc = 0;  // the marked link's slot ...
    string uri;        // ... and address
    wstring shown;     // the text of the cells (the link is gone when it changes)
    bool Has(int64_t r, int col) const;
  };
  Link hoverLink_;
  bool LinkAt(float x, float y, Link& out, bool markedOnly = false) const;
  void OpenLink(const Link& l);
  void CheckHover();  // after output: is the text still there?
  // The mouse, for programs that ask for it (Shift keeps it here)
  float mouseX_ = -1, mouseY_ = -1;
  int mouseBtns_ = 0;       // pressed buttons the program was told about
  uint64_t mouseUid_ = 0;   // that program's session
  float wheel_ = 0;         // parts of a notch
  bool wheelSide_ = false;  // of a horizontal wheel
  bool MouseGoes(const TermSession* s, float x, float y, unsigned mods) const;
  void TellMouse(TermSession* s, float x, float y, unsigned mods);
  void ReleaseMouse(int buttons, unsigned mods = 0);
  void Output(TermSession* s, std::string_view data);  // to the session's screen, and what follows from it
  // Attention
  std::optional<std::pair<wstring, int>> missed_;  // the last message shown while the window was behind others
  bool Seen(const TermSession* s) const;
  void Attention(TermSession* s, bool bell, const std::optional<wstring>& note);
  void Mark(TermSession* s, const wstring& why);
  void Looked();
  // Find
  static constexpr UINT_PTR kFindTimer = 7;
  std::unique_ptr<TermFind> find_;
  bool FindOpen() const;
  void LayoutFind();
  void FindFrom();
  void OnFind(int dir);
  void FindChanged();
  void FindTimer();
  void FindRun();
  void FindGot(TermFindJob* j, uint64_t uid, uint32_t epoch, int64_t settled);
  void FindGo(int i, bool keep = true);
  void PaintHits(Canvas& c, TermSession* s, int64_t a, float y);
  wstring FindState() const;
};
