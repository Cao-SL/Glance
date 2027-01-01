#include "chrome.h"
#include "uia.h"

// ---------------------------------------------------------------- Sash
void Sash::Paint(Canvas& c) {
  // No hover/drag highlight: the sash looks like the seam between its neighbours; only the cursor changes.
  if (vertical) {
    float m = std::floor(W() / 2);
    c.Fill(0, 0, m, H(), *bgA);
    c.Fill(m, 0, W() - m, H(), *bgB);
    if (drawLine) c.Fill(m, 0, 1, H(), g_theme.border);
  } else {
    float m = std::floor(H() / 2);
    c.Fill(0, 0, W(), m, *bgA);
    c.Fill(0, m, W(), H() - m, *bgB);
    if (drawLine) c.Fill(0, m, W(), 1, g_theme.border);
  }
}

void Sash::MouseDown(float, float, int b, unsigned, bool dbl) {
  if (b != 0) return;
  if (dbl) {
    if (onDoubleClick) onDoubleClick();
    return;
  }
  drag_ = true;
  GetCursorPos(&start_);
  Capture(true);
  if (onStart) onStart();
  Invalidate();
}

void Sash::MouseMove(float, float, unsigned) {
  if (!drag_) {
    Invalidate();
    return;
  }
  POINT p;
  GetCursorPos(&p);
  float d = vertical ? Dip(p.x - start_.x) : Dip(p.y - start_.y);
  if (onDrag) onDrag(d);
}

void Sash::MouseUp(float, float, int, unsigned) {
  if (!drag_) return;
  drag_ = false;
  Capture(false);
  if (onEnd) onEnd();
  Invalidate();
}

// ---------------------------------------------------------------- ActivityBar
static const struct {
  wchar_t icon;
  const wchar_t* tip;
} kActItems[] = {{ic::Files, L"资源管理器 (Ctrl+Shift+E)"},
                 {ic::Search, L"搜索 (Ctrl+Shift+F)"},
                 {ic::Scm, L"源代码管理 (Ctrl+Shift+G)"},
                 {ic::Checklist, L"变更审阅 (Ctrl+Shift+R)"},
                 {(wchar_t)0xEB86 /* list-tree */, L"大纲 (Shift+Alt+O)"},
                 {ic::Diff, L"比较文件夹"},  // (only while a folder comparison exists)
                 {(wchar_t)0xEB36 /* references */, L"引用与层次 (Shift+F12)"}};  // (only once something was looked up)

std::vector<int> ActivityBar::Items() const {
  std::vector<int> v;
  for (int i = 0; i < (int)std::size(kActItems); i++)
    if ((i != 5 || folderCompare) && (i != 6 || references)) v.push_back(i);
  return v;
}

int ActivityBar::HitItem(float x, float y) {
  if (x < 0 || x >= W()) return -1;
  const auto items = Items();
  int i = (int)(y / 48);
  if (i >= 0 && i < (int)items.size()) return items[i];
  if (y >= H() - 48) return 100;  // settings/menu
  return -1;
}

void ActivityBar::Paint(Canvas& c) {
  c.Fill(0, 0, W(), H(), g_theme.actBg);
  c.Fill(W() - 1, 0, 1, H(), g_theme.border);
  float y = -48;
  for (int i : Items()) {
    bool sel = sidebarVisible && i == selected;
    y += 48;
    if (sel) c.Fill(0, y, 2, 48, g_theme.accent);
    D2D1_COLOR_F col = (sel || hover_ == i) ? g_theme.fg : g_theme.fgMuted;
    c.Icon(kActItems[i].icon, W() / 2, y + 24, col, gfx::Role::IconLarge);
    int badge = i == 2 ? scmBadge : i == 3 ? reviewBadge : 0;
    if (badge > 0) {
      wstring t = badge > 999 ? L"1k+" : std::to_wstring(badge);
      float bw = std::max(16.f, gfx::TextWidth(t, gfx::Fmt(gfx::Role::UISmall)) + 8);
      float bx = std::min(W() / 2 + 2, W() - bw - 3), by = y + 26;
      c.FillRound(bx, by, bw, 16, 8, g_theme.badgeBg);
      c.Text(t, bx, by, bw, 16, g_theme.badgeFg, gfx::Fmt(gfx::Role::UISmall), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
  }
  c.Icon(ic::Gear, W() / 2, H() - 24, hover_ == 100 ? g_theme.fg : g_theme.fgMuted, gfx::Role::IconLarge);
}

void ActivityBar::MouseMove(float x, float y, unsigned) {
  int h = HitItem(x, y);
  if (h != hover_) {
    hover_ = h;
    Invalidate();
    if (h >= 0 && h < 100) ShowTip(hwnd, kActItems[h].tip);
    else if (h == 100) ShowTip(hwnd, L"管理");
    else HideTip();
  }
}

void ActivityBar::MouseDown(float x, float y, int b, unsigned, bool) {
  HideTip();
  int h = HitItem(x, y);
  if (h == 100) {
    if (onMenu) onMenu(W(), H() - 48);
    return;
  }
  if (h >= 0 && b == 0 && onSelect) onSelect(h);
}

// ---------------------------------------------------------------- StatusBar
void StatusBar::SetMessage(const wstring& m, int level, int ms) {
  message = m;
  messageLevel = level;
  messageUntil = NowMs() + ms;
  uia::Say(hwnd, m);
  SetTimer(hwnd, 1, ms + 50, nullptr);
  Invalidate();
}

void StatusBar::Timer(UINT_PTR id) {
  if (id == 1 && NowMs() >= messageUntil) {
    KillTimer(hwnd, 1);
    message.clear();
    Invalidate();
  }
}

void StatusBar::Paint(Canvas& c) {
  D2D1_COLOR_F bg = noFolder ? Hex(0x68217A) : g_theme.statusBg;
  D2D1_COLOR_F fg = noFolder ? Hex(0xFFFFFF) : g_theme.statusFg;
  c.Fill(0, 0, W(), H(), bg);
  if (!noFolder) c.Fill(0, 0, W(), 1, g_theme.border);
  auto* f = gfx::Fmt(gfx::Role::UISmall);
  auto measure = [&](StatusItem& it) {
    float w = 10;
    if (it.icon) w += 16;
    if (!it.text.empty()) w += gfx::TextWidth(it.text, f) + (it.icon ? 3 : 0);
    it.w = w;
  };
  float x = 4;
  for (auto& it : left) {
    measure(it);
    it.x = x;
    x += it.w;
  }
  float rx = W() - 8;
  for (auto& it : right) {
    measure(it);
    rx -= it.w;
    it.x = rx;
  }
  auto draw = [&](StatusItem& it) {
    if (&it == hover_ && it.onClick) c.Fill(it.x, 0, it.w, H(), noFolder ? Hex(0xFFFFFF, 0.12f) : g_theme.statusItemHover);
    float tx = it.x + 5;
    D2D1_COLOR_F col = it.color ? *it.color : fg;
    if (it.icon) {
      c.Icon(it.icon, tx + 7, H() / 2, col, gfx::Role::IconSmall);
      tx += 16 + 3;
    }
    if (!it.text.empty()) c.Text(it.text, tx, 0, it.x + it.w - tx, H(), col, f);  // (not into the next item: uia.h)
    else c.Said(it.tip, it.x, 0, it.w, H());
  };
  for (auto& it : left) draw(it);
  for (auto& it : right) draw(it);
  if (!message.empty()) {
    float mx = x + 12, mw = rx - mx - 12;
    if (mw > 40) {
      D2D1_COLOR_F mc = messageLevel == 2 ? Hex(0xF48771) : messageLevel == 1 ? Hex(0xCCA700) : fg;
      if (!g_theme.dark && !noFolder) mc = messageLevel == 2 ? Hex(0xC72E0F) : messageLevel == 1 ? Hex(0x8A6D00) : fg;
      c.Text(message, mx, 0, mw, H(), mc, f);
    }
  }
}

StatusItem* StatusBar::Hit(float x) {
  for (auto* v : {&left, &right})
    for (auto& it : *v)
      if (x >= it.x && x < it.x + it.w) return &it;
  return nullptr;
}

void StatusBar::MouseMove(float x, float, unsigned) {
  StatusItem* h = Hit(x);
  if (h != hover_) {
    hover_ = h;
    Invalidate();
    if (h && !h->tip.empty()) ShowTip(hwnd, h->tip);
    else HideTip();
  }
}

void StatusBar::MouseDown(float x, float, int b, unsigned, bool) {
  HideTip();
  if (b != 0) return;
  if (StatusItem* h = Hit(x); h && h->onClick) {
    auto fn = h->onClick;  // items may be rebuilt during the call
    fn();
  }
}

// ---------------------------------------------------------------- Tooltip
static HWND s_tip;
static TOOLINFOW s_ti;

static wstring s_tipText;  // what the tooltip says while it is up (also read by tests)
static bool s_tipOn;

wstring CurrentTip() { return s_tipOn ? s_tipText : wstring(); }

void ShowTip(HWND owner, const wstring& text) {
  s_tipText = text, s_tipOn = !text.empty();
  if (g_testHover) return;
  if (!s_tip) {
    s_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0,
                            g_mainHwnd, nullptr, g_hInst, nullptr);
    s_ti = {sizeof(s_ti)};
    s_ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
    s_ti.hwnd = g_mainHwnd;
    s_ti.lpszText = (LPWSTR)L"";
    SendMessageW(s_tip, TTM_ADDTOOLW, 0, (LPARAM)&s_ti);
  }
  // (pixels: the wrap width and the offset below the cursor follow the scale of the monitor the window is on)
  UINT dpi = GetDpiForWindow(owner && IsWindow(owner) ? owner : g_mainHwnd);
  if (!dpi) dpi = 96;
  static UINT s_tipDpi;
  if (dpi != s_tipDpi) {  // (the system's tooltip font is sized for the primary monitor only)
    s_tipDpi = dpi;
    SendMessageW(s_tip, WM_SETFONT, (WPARAM)UiHFont((float)dpi, 12), FALSE);
    SendMessageW(s_tip, TTM_SETMAXTIPWIDTH, 0, MulDiv(600, dpi, 96));
  }
  s_ti.lpszText = s_tipText.data();
  SendMessageW(s_tip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&s_ti);
  POINT p;
  GetCursorPos(&p);
  SendMessageW(s_tip, TTM_TRACKPOSITION, 0, MAKELPARAM(p.x + MulDiv(12, dpi, 96), p.y + MulDiv(20, dpi, 96)));
  SendMessageW(s_tip, TTM_TRACKACTIVATE, TRUE, (LPARAM)&s_ti);
}

void HideTip() {
  s_tipOn = false;
  if (s_tip) SendMessageW(s_tip, TTM_TRACKACTIVATE, FALSE, (LPARAM)&s_ti);
}
