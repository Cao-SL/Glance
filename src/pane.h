// Pane: a custom-drawn child window rendered with Direct2D in DIPs.
#pragma once
#include "gfx.h"

enum Mod : unsigned { MOD_CTRL_ = 1, MOD_SHIFT_ = 2, MOD_ALT_ = 4 };
unsigned CurrentMods();

class Pane {
 public:
  HWND hwnd = nullptr;
  float dpi = 96.f;
  const wchar_t* uiaName = nullptr;  // what a screen reader calls the view (uia.h)
  // A line of text is one element (a list); false: each text on it is (tabs, the status bar)
  virtual bool UiaByLine() const { return true; }
  virtual const wchar_t* UiaIcon(wchar_t) const { return nullptr; }  // what it means here, if not what it does elsewhere; "": it is not a button

  virtual ~Pane();
  bool Create(HWND parent, DWORD style = WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, DWORD exStyle = 0);
  void Invalidate() {
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
  }
  void Move(int x, int y, int w, int h);  // pixels, in parent coordinates
  void Show(bool on);
  bool Visible() const { return hwnd && IsWindowVisible(hwnd); }
  void Focus() { SetFocus(hwnd); }
  bool HasFocus() const { return GetFocus() == hwnd; }
  float W() const { return wpx_ * 96.f / dpi; }
  float H() const { return hpx_ * 96.f / dpi; }
  int Px(float dip) const { return (int)(dip * dpi / 96.f + 0.5f); }
  float Dip(int px) const { return px * 96.f / dpi; }
  void Capture(bool on);
  bool Captured() const { return GetCapture() == hwnd; }

 protected:
  int wpx_ = 0, hpx_ = 0;
  bool hot_ = false;  // mouse inside

  virtual void Paint(Canvas& c) {}
  // A render target this pane drew with is let go (device lost, DPI change, the offscreen one of WM_PRINTCLIENT):
  // what is kept for it elsewhere (brushes, bitmaps) should be let go too. (Not called when the pane is destroyed:
  // a derived pane does that itself, with Target().)
  virtual void TargetGone(ID2D1RenderTarget* rt) {}
  ID2D1RenderTarget* Target() const { return rt_.Get(); }
  // For a view with large bitmaps that gets hidden: Direct2D frees a bitmap with the target's next drawing, and there is
  // none to come. Made again when the window is painted.
  void DropTarget() {
    if (rt_) TargetGone(rt_.Get());
    rt_.Reset();
  }
  virtual void Resized() {}
  virtual void MouseMove(float x, float y, unsigned mods) {}
  virtual void MouseDown(float x, float y, int button, unsigned mods, bool dbl) {}  // button: 0 L, 1 R, 2 M
  virtual void MouseUp(float x, float y, int button, unsigned mods) {}
  virtual void MouseLeave() {}
  virtual void Wheel(float notches, bool horizontal, unsigned mods) {}
  virtual bool KeyDown(UINT vk, unsigned mods) { return false; }
  virtual void Char(wchar_t ch) {}
  virtual void FocusChanged(bool focused) {}
  virtual HCURSOR CursorAt(float x, float y) { return LoadCursor(nullptr, IDC_ARROW); }
  virtual LRESULT Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) {
    handled = false;
    return 0;
  }
  virtual void Timer(UINT_PTR id) {}

 private:
  ComPtr<ID2D1HwndRenderTarget> rt_;
  bool skipChar_ = false;
  void Render();
  LRESULT Handle(UINT msg, WPARAM wp, LPARAM lp);
  static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l);
};

// Overlay-style vertical scrollbar drawn inside a pane (positions in DIPs).
struct ScrollBar {
  double pos = 0, page = 0, total = 0;
  float x = 0, y = 0, h = 0, w = 10;  // track geometry, set during layout/paint
  bool dragging = false, hot = false;
  float dragY = 0;
  double dragPos = 0;

  double Max() const { return std::max(0.0, total - page); }
  bool Visible() const { return total > page + 0.5; }
  void Clamp() { pos = std::clamp(pos, 0.0, Max()); }
  void SetTrack(float tx, float ty, float th) { x = tx, y = ty, h = th; }
  void Thumb(float& ty, float& th) const;
  void Paint(Canvas& c) const;
  bool Hit(float px, float py) const { return Visible() && px >= x && px < x + w && py >= y && py < y + h; }
  // Returns true if the scrollbar consumed the event.
  bool Down(float px, float py);
  bool Move(float px, float py);  // while dragging; true if pos changed
  void Up() { dragging = false; }
};

// Native EDIT control themed by its parent Pane.
class TextInput {
 public:
  HWND hwnd = nullptr;
  std::function<void()> onChange;
  std::function<bool(UINT vk, unsigned mods)> onKey;  // return true to swallow
  std::function<void(bool)> onFocus;

  ~TextInput();
  void Create(HWND parent, bool multiline = false, const wchar_t* cue = nullptr);
  void SetCue(const wstring& cue);  // placeholder shown while empty
  wstring Text() const;
  void SetText(const wstring& s);
  void SelectAll();
  void Focus();
  void Move(int x, int y, int w, int h);
  void Show(bool on);
  void ApplyFont(float dpi);
  static TextInput* From(HWND h);

 private:
  bool multiline_ = false;
  float fontDpi_ = 0;  // the DPI the font was set for
  wstring cue_;
  void PaintCue(HDC dc);
  static LRESULT CALLBACK SubProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref);
};

// A native single-line EDIT draws its line at the top of its client area, so in a box taller than the font's line
// the text sits high. This gives the box a top non-client strip (from the font's metrics and the box's height, kept
// up to date on resizes and font changes) that moves the line down until its visual centre is the box's centre.
// border: a 1 px frame in the theme's input border colour (instead of WS_BORDER, which an EDIT draws inside its
// client area, over the strip's line).
void CentreEditLine(HWND edit, bool border = false);

// The controls of a self-made modal dialog (the prompts), placed in DIPs: placed again, with fonts for the new
// scale, when the dialog moves to a monitor with another DPI (call OnDpiChanged from its WM_DPICHANGED).
struct DlgScale {
  struct Item {
    HWND h;
    int x, y, w, hgt;  // DIPs
    bool mono;         // 13 DIP Consolas (else the UI font)
    int margin;        // an EDIT's left/right margins, DIPs (0: the control's default)
  };
  float dpi = 96;
  std::vector<Item> items;
  ~DlgScale();
  int P(int v) const { return (int)(v * dpi / 96.f); }
  HFONT Mono();
  HWND Add(HWND h, int x, int y, int w, int hgt, bool mono = false, int margin = 0);  // places h now
  void Place();                                                                       // all controls, for dpi
  void OnDpiChanged(HWND dlg, WPARAM wp, LPARAM lp);

 private:
  HFONT mono_ = nullptr;
  float monoDpi_ = 0;
  void PlaceOne(const Item& it);
};

HFONT UiHFont(float dpi, int sizeDip = 13);
// The DPI a window lays out for: its monitor's, or the value of --test-dpi=N (to check scaled layouts on a 96 DPI
// screen; Scintilla keeps using the real DPI, so only the app's own drawing and metrics follow it).
extern float g_testDpi;
// Test hook (remote op `hover`): mouse moves are posted by a test, so panes do not ask Windows for leave
// notifications and tooltips are recorded (see CurrentTip) instead of shown at the user's real cursor.
extern bool g_testHover;
float WindowDpi(HWND hwnd);
HBRUSH InputBrush();
void ResetThemeBrushes();
void ApplyDarkScrollbars(HWND h);
