// Getting the user back to a window that is behind others: the taskbar button flashes. No toasts, no sounds of its own.
// UI thread only.
#pragma once
#include "base.h"

namespace attention {
bool Enabled();        // [terminal] attention
bool InFront();        // the window (or a dialog of it) is the one the user works in
void Flash();          // until the window comes to the front; does nothing when it is there, or flashes already
void Beep();           // the system's beep, at most once a second however often it is asked for
void Activated();      // WM_ACTIVATE: the flashing is over
// Test hooks: `front` in place of the real foreground window (nullopt: the real one again)
void TestFront(std::optional<bool> front);
wstring State();       // "front=1 flashing=0 flashes=0 beeps=0"
}  // namespace attention
