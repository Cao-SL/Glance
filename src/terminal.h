// Integrated terminal: ConPTY child process + libvterm emulation, rendered with Direct2D.
#pragma once
#include "pane.h"

struct TermSession;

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
  void Clear();
  std::function<void()> onClosePanel, onToggleMaximize;
  bool maximized = false;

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
  void Metrics();
  void ResizeSessions();
  void CellAt(float x, float y, int64_t& row, int& col) const;
  void Activate(int i);
  void CloseSession(int i);
  void ShellMenu();
  int HitTab(float x, float y, bool* close) const;
  int HitButton(float x, float y) const;
  wstring SelectionText(TermSession* s) const;
};
