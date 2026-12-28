// The right-click menu of Glance's taskbar button (its jump list): "新建窗口" opens another window, also when
// Glance is pinned and not running.
#pragma once

namespace jumplist {
void Update();  // writes the list in the background; the shell keeps it, per glance.exe path, after Glance exits
}
