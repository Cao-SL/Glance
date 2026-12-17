#include "pane.h"

#include <uxtheme.h>

unsigned CurrentMods() {
  unsigned m = 0;
  if (GetKeyState(VK_CONTROL) < 0) m |= MOD_CTRL_;
  if (GetKeyState(VK_SHIFT) < 0) m |= MOD_SHIFT_;
  if (GetKeyState(VK_MENU) < 0) m |= MOD_ALT_;
  return m;
}

static const wchar_t* kPaneClass = L"GlancePane";

static void RegisterPaneClass() {
  static bool done = false;
  if (done) return;
  done = true;
  WNDCLASSEXW wc{sizeof(wc)};
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT { return DefWindowProcW(h, m, w, l); };
  wc.hInstance = g_hInst;
  wc.lpszClassName = kPaneClass;
  RegisterClassExW(&wc);
}

Pane::~Pane() {
  if (hwnd) {
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    DestroyWindow(hwnd);
  }
}

float g_testDpi = 0;
bool g_testHover = false;
float WindowDpi(HWND hwnd) { return g_testDpi > 0 ? g_testDpi : (float)GetDpiForWindow(hwnd); }

bool Pane::Create(HWND parent, DWORD style, DWORD exStyle) {
  RegisterPaneClass();
  hwnd = CreateWindowExW(exStyle, kPaneClass, L"", style, 0, 0, 0, 0, parent, nullptr, g_hInst, nullptr);
  if (!hwnd) return false;
  SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)this);
  SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)&Pane::Proc);
  dpi = WindowDpi(hwnd);
  return true;
}

void Pane::Move(int x, int y, int w, int h) { MoveWindow(hwnd, x, y, std::max(0, w), std::max(0, h), TRUE); }

void Pane::Show(bool on) {
  if (hwnd && (IsWindowVisible(hwnd) != 0) != on) ShowWindow(hwnd, on ? SW_SHOWNA : SW_HIDE);
}

void Pane::Capture(bool on) {
  if (on) SetCapture(hwnd);
  else if (GetCapture() == hwnd) ReleaseCapture();
}

void Pane::Render() {
  if (!rt_) {
    D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(), dpi, dpi);
    D2D1_HWND_RENDER_TARGET_PROPERTIES hp =
        D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(std::max(1, wpx_), std::max(1, hpx_)), D2D1_PRESENT_OPTIONS_IMMEDIATELY);
    if (FAILED(gfx::D2D()->CreateHwndRenderTarget(rp, hp, &rt_))) return;
  }
  rt_->BeginDraw();
  rt_->SetTransform(D2D1::Matrix3x2F::Identity());
  {
    Canvas c(rt_.Get());
    Paint(c);
  }
  if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) rt_.Reset();
}

LRESULT CALLBACK Pane::Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  auto* self = (Pane*)GetWindowLongPtrW(h, GWLP_USERDATA);
  if (!self) return DefWindowProcW(h, m, w, l);
  return self->Handle(m, w, l);
}

LRESULT Pane::Handle(UINT msg, WPARAM wp, LPARAM lp) {
  bool handled = false;
  LRESULT r = Message(msg, wp, lp, handled);
  if (handled) return r;
  auto X = [&](LPARAM l) { return Dip(GET_X_LPARAM(l)); };
  auto Y = [&](LPARAM l) { return Dip(GET_Y_LPARAM(l)); };
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps;
      BeginPaint(hwnd, &ps);
      Render();
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_PRINTCLIENT: {  // offscreen rendering (screenshots): paint into the given HDC through a DC render target
      ComPtr<ID2D1DCRenderTarget> dc;
      D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties(
          D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), dpi, dpi);
      if (FAILED(gfx::D2D()->CreateDCRenderTarget(&rp, &dc))) return 0;
      RECT rc{0, 0, wpx_, hpx_};
      if (FAILED(dc->BindDC((HDC)wp, &rc))) return 0;
      dc->BeginDraw();
      dc->SetTransform(D2D1::Matrix3x2F::Identity());
      {
        Canvas c(dc.Get());
        Paint(c);
      }
      dc->EndDraw();
      return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
      wpx_ = LOWORD(lp), hpx_ = HIWORD(lp);
      if (rt_) rt_->Resize(D2D1::SizeU(std::max(1, wpx_), std::max(1, hpx_)));
      Resized();
      Invalidate();
      return 0;
    case WM_DPICHANGED_AFTERPARENT:
      dpi = WindowDpi(hwnd);
      rt_.Reset();
      Resized();
      Invalidate();
      return 0;
    case WM_MOUSEMOVE:
      if (!hot_) {
        hot_ = true;
        // (a test's posted mouse move has no real cursor behind it: Windows would report a leave at once)
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd, 0};
        if (!g_testHover) TrackMouseEvent(&t);
      }
      MouseMove(X(lp), Y(lp), CurrentMods());
      return 0;
    case WM_MOUSELEAVE:
      hot_ = false;
      MouseLeave();
      return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
      MouseDown(X(lp), Y(lp), 0, CurrentMods(), msg == WM_LBUTTONDBLCLK);
      return 0;
    case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK:
      MouseDown(X(lp), Y(lp), 1, CurrentMods(), false);
      return 0;
    case WM_MBUTTONDOWN:
      MouseDown(X(lp), Y(lp), 2, CurrentMods(), false);
      return 0;
    case WM_LBUTTONUP: MouseUp(X(lp), Y(lp), 0, CurrentMods()); return 0;
    case WM_RBUTTONUP: MouseUp(X(lp), Y(lp), 1, CurrentMods()); return 0;
    case WM_MBUTTONUP: MouseUp(X(lp), Y(lp), 2, CurrentMods()); return 0;
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
      float n = GET_WHEEL_DELTA_WPARAM(wp) / (float)WHEEL_DELTA;
      unsigned mods = CurrentMods();
      bool horiz = msg == WM_MOUSEHWHEEL || ((mods & MOD_SHIFT_) && !(mods & MOD_CTRL_));
      if (msg == WM_MOUSEHWHEEL) n = -n;
      Wheel(n, horiz, mods);
      return 0;
    }
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
      if (KeyDown((UINT)wp, CurrentMods())) {
        skipChar_ = true;
        return 0;
      }
      break;
    case WM_CHAR: case WM_SYSCHAR:
      if (skipChar_) {
        skipChar_ = false;
        return 0;
      }
      if (msg == WM_SYSCHAR) break;
      Char((wchar_t)wp);
      return 0;
    case WM_KEYUP: skipChar_ = false; break;
    case WM_SETFOCUS: FocusChanged(true); Invalidate(); return 0;
    case WM_KILLFOCUS: FocusChanged(false); Invalidate(); return 0;
    case WM_SETCURSOR:
      if (LOWORD(lp) == HTCLIENT && (HWND)wp == hwnd) {
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(hwnd, &p);
        SetCursor(CursorAt(Dip(p.x), Dip(p.y)));
        return TRUE;
      }
      break;
    case WM_GETDLGCODE: return DLGC_WANTALLKEYS | DLGC_WANTCHARS | DLGC_WANTARROWS;
    case WM_TIMER: Timer(wp); return 0;
    case WM_COMMAND:
      if (HIWORD(wp) == EN_CHANGE)
        if (auto* t = TextInput::From((HWND)lp); t && t->onChange) t->onChange();
      return 0;
    case WM_CTLCOLOREDIT: case WM_CTLCOLORSTATIC: {
      HDC dc = (HDC)wp;
      SetTextColor(dc, CR(g_theme.fg));
      SetBkColor(dc, CR(g_theme.inputBg));
      return (LRESULT)InputBrush();
    }
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------- ScrollBar
void ScrollBar::Thumb(float& ty, float& th) const {
  if (total <= 0 || page >= total) {
    ty = y, th = h;
    return;
  }
  th = std::max(24.f, (float)(h * page / total));
  double mx = Max();
  ty = y + (float)((h - th) * (mx > 0 ? pos / mx : 0));
}

void ScrollBar::Paint(Canvas& c) const {
  if (!Visible()) return;
  float ty, th;
  Thumb(ty, th);
  c.Fill(x + 1, ty, w - 2, th, (hot || dragging) ? g_theme.scrollThumbHover : g_theme.scrollThumb);
}

bool ScrollBar::Down(float px, float py) {
  if (!Hit(px, py)) return false;
  float ty, th;
  Thumb(ty, th);
  if (py >= ty && py < ty + th) {
    dragging = true;
    dragY = py;
    dragPos = pos;
  } else {
    pos += py < ty ? -page : page;
    Clamp();
  }
  return true;
}

bool ScrollBar::Move(float px, float py) {
  if (!dragging) return false;
  float ty, th;
  Thumb(ty, th);
  double range = h - th;
  if (range <= 0) return false;
  double old = pos;
  pos = dragPos + (py - dragY) * Max() / range;
  Clamp();
  return pos != old;
}

// ---------------------------------------------------------------- TextInput / GDI resources
static std::map<std::pair<int, int>, HFONT> s_fonts;
static HBRUSH s_inputBrush;

// Native edit boxes draw with GDI, whose font linking renders Chinese from Segoe UI noticeably larger than the
// DirectWrite text around them. Microsoft YaHei UI's Latin letters are Segoe UI's, so where it is installed it
// draws both scripts at the size the rest of the window uses.
static const wchar_t* UiGdiFace() {
  static const wchar_t* face = [] {
    LOGFONTW lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
    bool found = false;
    HDC dc = GetDC(nullptr);
    EnumFontFamiliesExW(dc, &lf, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) -> int { *(bool*)p = true; return 0; },
                        (LPARAM)&found, 0);
    ReleaseDC(nullptr, dc);
    return found ? L"Microsoft YaHei UI" : L"Segoe UI";
  }();
  return face;
}

HFONT UiHFont(float dpi, int size) {
  auto key = std::make_pair((int)dpi, size);
  auto it = s_fonts.find(key);
  if (it != s_fonts.end()) return it->second;
  HFONT f = CreateFontW(-MulDiv(size, (int)dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                        CLEARTYPE_QUALITY, 0, UiGdiFace());
  s_fonts[key] = f;
  return f;
}

HBRUSH InputBrush() {
  if (!s_inputBrush) s_inputBrush = CreateSolidBrush(CR(g_theme.inputBg));
  return s_inputBrush;
}

void ResetThemeBrushes() {
  if (s_inputBrush) DeleteObject(s_inputBrush);
  s_inputBrush = nullptr;
}

void ApplyDarkScrollbars(HWND h) { SetWindowTheme(h, g_theme.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr); }

TextInput::~TextInput() {
  if (hwnd && IsWindow(hwnd)) DestroyWindow(hwnd);
}

void TextInput::Create(HWND parent, bool multiline, const wchar_t* cue) {
  multiline_ = multiline;
  DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL;
  if (multiline) style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL;
  hwnd = CreateWindowExW(0, L"EDIT", L"", style, 0, 0, 10, 10, parent, nullptr, g_hInst, nullptr);
  SetWindowSubclass(hwnd, &TextInput::SubProc, 1, (DWORD_PTR)this);
  fontDpi_ = 0;  // (a new window: no font yet)
  ApplyFont(WindowDpi(hwnd));
  if (cue) SetCue(cue);
  if (multiline) ApplyDarkScrollbars(hwnd);
}

void TextInput::SetCue(const wstring& cue) {
  if (cue == cue_) return;
  cue_ = cue;
  // single-line EDIT controls draw cue banners natively; multiline ones don't, so SubProc paints it
  if (!multiline_) SendMessageW(hwnd, EM_SETCUEBANNER, TRUE, (LPARAM)cue_.c_str());
  InvalidateRect(hwnd, nullptr, TRUE);
}

void TextInput::PaintCue(HDC dc) {
  if (!multiline_ || cue_.empty() || GetWindowTextLengthW(hwnd) > 0) return;
  RECT rc{};
  SendMessageW(hwnd, EM_GETRECT, 0, (LPARAM)&rc);
  HGDIOBJ old = SelectObject(dc, (HFONT)SendMessageW(hwnd, WM_GETFONT, 0, 0));
  SetTextColor(dc, CR(g_theme.fgMuted));
  SetBkMode(dc, TRANSPARENT);
  DrawTextW(dc, cue_.c_str(), (int)cue_.size(), &rc, DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL);
  SelectObject(dc, old);
}

void TextInput::ApplyFont(float dpi) {
  if (dpi == fontDpi_) return;
  fontDpi_ = dpi;
  SendMessageW(hwnd, WM_SETFONT, (WPARAM)UiHFont(dpi), TRUE);
  int m = MulDiv(4, (int)dpi, 96);
  SendMessageW(hwnd, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(m, m));
}

wstring TextInput::Text() const {
  int n = GetWindowTextLengthW(hwnd);
  wstring s(n, 0);
  if (n) GetWindowTextW(hwnd, s.data(), n + 1);
  return s;
}

void TextInput::SetText(const wstring& s) {
  SetWindowTextW(hwnd, s.c_str());
  SendMessageW(hwnd, EM_SETSEL, s.size(), s.size());
}

void TextInput::SelectAll() { SendMessageW(hwnd, EM_SETSEL, 0, -1); }
void TextInput::Focus() { SetFocus(hwnd); }
void TextInput::Move(int x, int y, int w, int h) {
  ApplyFont(WindowDpi(hwnd));  // (after a move to a monitor with another scale: the font follows the box)
  MoveWindow(hwnd, x, y, std::max(0, w), std::max(0, h), TRUE);
}
void TextInput::Show(bool on) { ShowWindow(hwnd, on ? SW_SHOWNA : SW_HIDE); }

TextInput* TextInput::From(HWND h) {
  DWORD_PTR ref = 0;
  if (GetWindowSubclass(h, &TextInput::SubProc, 1, &ref)) return (TextInput*)ref;
  return nullptr;
}

LRESULT CALLBACK TextInput::SubProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR ref) {
  auto* self = (TextInput*)ref;
  switch (m) {
    case WM_KEYDOWN: {
      unsigned mods = CurrentMods();
      if (self->onKey && self->onKey((UINT)w, mods)) return 0;
      if ((mods & MOD_CTRL_) && w == 'A') {
        SendMessageW(h, EM_SETSEL, 0, -1);
        return 0;
      }
      if ((mods & MOD_CTRL_) && w == VK_BACK) {  // delete previous word
        DWORD s = 0, e = 0;
        SendMessageW(h, EM_GETSEL, (WPARAM)&s, (LPARAM)&e);
        if (s == e && s > 0) {
          wstring t = self->Text();
          DWORD p = s;
          while (p > 0 && iswspace(t[p - 1])) p--;
          while (p > 0 && !iswspace(t[p - 1])) p--;
          SendMessageW(h, EM_SETSEL, p, s);
          SendMessageW(h, EM_REPLACESEL, TRUE, (LPARAM)L"");
        }
        return 0;
      }
      break;
    }
    case WM_PAINT:
    case WM_PRINTCLIENT: {
      LRESULT r = DefSubclassProc(h, m, w, l);
      if (m == WM_PRINTCLIENT) self->PaintCue((HDC)w);
      else if (HDC dc = GetDC(h)) {
        self->PaintCue(dc);
        ReleaseDC(h, dc);
      }
      return r;
    }
    case WM_CHAR:
      if (w == 0x7F) return 0;  // Ctrl+Backspace box character
      if (!self->multiline_ && (w == '\r' || w == '\n' || w == 27 || w == '\t')) return 0;
      if (self->multiline_ && (w == 27 || w == '\t')) return 0;
      break;
    case WM_SETFOCUS: case WM_KILLFOCUS:
      if (self->onFocus) self->onFocus(m == WM_SETFOCUS);
      InvalidateRect(GetParent(h), nullptr, FALSE);
      break;
    case WM_GETDLGCODE: return DLGC_WANTALLKEYS | DLGC_WANTCHARS | DLGC_HASSETSEL;
    case WM_NCDESTROY:
      RemoveWindowSubclass(h, &TextInput::SubProc, 1);
      self->hwnd = nullptr;
      break;
  }
  return DefSubclassProc(h, m, w, l);
}
