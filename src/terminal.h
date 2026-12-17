// Integrated terminal: ConPTY child process + libvterm emulation, rendered with Direct2D.
#pragma once
#include "pane.h"

struct TermSession;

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

  float HeaderH() const { return 35; }
  float PadX() const { return 12; }
  TermSession* Active() const { return active_ >= 0 && active_ < (int)sessions_.size() ? sessions_[active_].get() : nullptr; }
  int IndexOf(int id) const;
  wstring TabText(int i) const;
  void Metrics();
  void ResizeSessions();
  void CellAt(float x, float y, int64_t& row, int& col) const;
  void Activate(int i);
  void CloseSession(int i);
  void ShellMenu();
  int HitTab(float x, float y, bool* close) const;
  int HitButton(float x, float y) const;
  wstring SelectionText(TermSession* s) const;
  // Ctrl+click links: file paths (with optional :line:col) and URLs in the output
  struct Link {
    int64_t row = -1;
    int c0 = 0, c1 = 0;  // cells [c0, c1)
    wstring target;
    int line = -1, col = -1;
    bool url = false;
  };
  Link hoverLink_;
  bool LinkAt(float x, float y, Link& out) const;
  void OpenLink(const Link& l);
};
