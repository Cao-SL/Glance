#include "attention.h"

#include "settings.h"

namespace attention {
namespace {
std::optional<bool> g_front;
bool g_flashing = false;
int g_flashes = 0, g_beeps = 0;
uint64_t g_beepAt = 0;
}  // namespace

bool Enabled() { return settings::GetBool(L"terminal", L"attention", true); }

bool InFront() {
  if (g_front) return *g_front;
  HWND f = GetForegroundWindow();
  DWORD pid = 0;
  if (f) GetWindowThreadProcessId(f, &pid);
  return pid == GetCurrentProcessId();
}

void Flash() {
  if (g_flashing || InFront()) return;
  // (Windows goes on by itself until the window is brought to the front: asked for once, not for every bell)
  g_flashing = true;
  g_flashes++;
  FLASHWINFO f{sizeof f, g_mainHwnd, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};
  FlashWindowEx(&f);
}

void Beep() {
  uint64_t now = NowMs();
  if (g_beepAt && now - g_beepAt < 1000) return;
  g_beepAt = now;
  g_beeps++;
  MessageBeep(MB_OK);
}

void Activated() { g_flashing = false; }

void TestFront(std::optional<bool> front) { g_front = front; }

wstring State() { return Format(L"front=%d flashing=%d flashes=%d beeps=%d", InFront(), g_flashing, g_flashes, g_beeps); }
}  // namespace attention
