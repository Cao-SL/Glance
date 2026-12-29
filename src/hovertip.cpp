#include "hovertip.h"

namespace {
constexpr float kPadX = 7, kPadY = 4, kMaxW = 760;
HWND g_shown;
}  // namespace

HWND HoverTip::Shown() { return g_shown && IsWindow(g_shown) ? g_shown : nullptr; }

void HoverTip::ShowAt(HWND owner, const wstring& text, int x, int y, int lineH, float font) {
  const float scale = WindowDpi(owner);
  if (hwnd && (dpi != scale || GetWindow(hwnd, GW_OWNER) != GetAncestor(owner, GA_ROOT))) {  // (its render target has the old scale)
    DestroyWindow(hwnd);
    hwnd = nullptr;
  }
  MONITORINFO mi{sizeof mi};
  GetMonitorInfoW(MonitorFromPoint({x, y}, MONITOR_DEFAULTTONEAREST), &mi);
  const RECT& work = mi.rcWork;
  auto fmt = gfx::MakeFormat(gfx::MonoFont(), font, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
  if (!fmt) return;
  fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  const float room = (work.right - work.left) * 96.f / scale - 2 * kPadX - 8;
  layout_.Reset();
  gfx::DW()->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt.Get(), std::max(80.f, std::min(kMaxW, room)), 4000, &layout_);
  if (!layout_) return;
  DWRITE_TEXT_METRICS m{};
  layout_->GetMetrics(&m);
  if (!hwnd) {
    if (!Create(GetAncestor(owner, GA_ROOT), WS_POPUP, WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) return;
    dpi = scale;
  }
  text_ = text;
  const int w = Px(std::ceil(m.width) + 2 * kPadX), h = Px(std::ceil(m.height) + 2 * kPadY), gap = Px(2);
  x = std::max<int>(work.left, std::min<int>(x - Px(kPadX), work.right - w));
  int top = y - gap - h;
  if (top < work.top) top = std::min<int>(y + lineH + gap, std::max<int>(work.top, work.bottom - h));
  SetWindowPos(hwnd, HWND_TOP, x, top, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
  g_shown = hwnd;
  Invalidate();
}

void HoverTip::Hide() {
  text_.clear();
  if (!hwnd) return;
  if (g_shown == hwnd) g_shown = nullptr;
  Show(false);
}

void HoverTip::Paint(Canvas& c) {
  c.Fill(0, 0, W(), H(), Hex(g_theme.dark ? 0x252526 : 0xF3F3F3));  // (STYLE_CALLTIP, languages.cpp)
  c.Stroke(0.5f, 0.5f, W() - 1, H() - 1, g_theme.border);
  if (layout_) c.rt->DrawTextLayout({kPadX, kPadY}, layout_.Get(), c.B(Hex(g_theme.edFg)), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

LRESULT HoverTip::Message(UINT msg, WPARAM, LPARAM, bool& handled) {
  handled = msg == WM_NCHITTEST || msg == WM_MOUSEACTIVATE;  // the mouse goes through it to the text below
  return msg == WM_NCHITTEST ? HTTRANSPARENT : msg == WM_MOUSEACTIVATE ? MA_NOACTIVATE : 0;
}
