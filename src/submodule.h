// Git submodules: the long-running submodule commands (clones, checkouts in many submodules). One runs at a
// time on a worker thread, its progress in the status bar, where a click cancels it (the whole git process tree
// is ended). The Source Control parts (rows, commands, dialogs) are ScmView methods in submodule.cpp.
#pragma once
#include "base.h"

struct ProcResult;
struct StatusItem;

namespace submodule {
// Runs `git <args>` in `top`; `label` ("正在初始化并更新子模块…") names it in the status bar. `done` runs on the
// UI thread (code kProcCancelled when the user stopped it). False when another one is running.
bool Start(const wstring& top, const wstring& args, const wstring& label, std::function<void(const ProcResult&)> done);
bool Busy();
void Cancel();
void AddStatusItems(std::vector<StatusItem>& items);
// Test hook: "busy <label> | <last output line>" or "idle <outcome of the last run>".
wstring Status();
}  // namespace submodule
