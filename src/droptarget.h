// Files dragged from Windows Explorer onto the editor area.
#pragma once
#include "base.h"

// Scintilla registers an OLE drop target that only takes text, and Windows asks nobody else once a window has
// one: without this, the editor area (most of the window) refuses dropped files. This wraps Scintilla's target:
// files and folders go to the workbench (opened like a drop on the window), anything else still goes to Scintilla
// (dragging text within or between editors).
void InstallFileDrop(HWND sciHwnd);

// Test hook (remote op `drop`): runs a data object through the drop target registered on `target`, the way a
// drag from Explorer would. `what` is a path, or "text:<string>" for a text drag. Returns the effects reported.
wstring TestFileDrop(HWND target, const wstring& what);
