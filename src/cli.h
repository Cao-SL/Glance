// Command-line integration: Glance as the editor, diff tool and merge tool of git and of terminal tools.
//
//   glance -w, --wait <file>...            opens the files, returns once every one of their tabs is closed
//   glance -d, --diff <a> <b> [--label L]  side by side comparison (two folders: a folder comparison)
//   glance -m, --merge <remote> <local> <base> <merged>   the conflict editor on <merged> (git mergetool)
//   <cmd> | glance -                       the piped text in a new tab
//   glance -h, --help                      usage, printed to the console the command came from
//
// How waiting works (single exe, GUI subsystem): the process started by git / the terminal tool is the "launcher".
// It creates three named events Local\Glance-wait-<pid>-<tick>-0|1|2 (done / merge unresolved / nothing could be
// opened), hands the request to a running window of the SAME glance.exe (WM_COPYDATA 4; windows of other copies of
// Glance are never used) or starts a new instance with it (--cli-request ...), and then waits on the events and on
// the instance's process handle. The instance remembers which documents the request opened and sets an event when
// the last of their tabs closes (Workbench::ForgetDoc), when the window closes, or at once when nothing opened.
// A killed or crashed instance ends the wait through its process handle (exit code 3). Programs that start an
// editor (git, Claude Code, Codex CLI, ...) wait for that process whatever its subsystem; an interactive cmd /
// PowerShell prompt does not wait for GUI programs (`glance -w f | Out-Null`, `start /wait glance -w f`).
//
// Exit codes: 0 done; 1 --merge: the result still has conflict markers; 2 bad arguments or nothing could be opened;
// 3 Glance ended before the files were closed.
#pragma once
#include "doc.h"

struct StatusItem;

namespace cli {
// ---- the launcher (main.cpp, before any window exists)
// Handles --help, the CLI options and unknown options. False: a plain start (paths / --new-window), not handled
// here. True: `exitCode` is the process exit code.
bool Launch(const std::vector<wstring>& args, int& exitCode);
// The main windows of running instances of this same glance.exe, the one used last first.
std::vector<HWND> Windows();
// The window that should take a folder and/or a file (main.cpp's forwarding rules); nullptr: none fits (a folder
// nobody has open gets a window of its own).
HWND PickWindow(const std::vector<HWND>& wins, const wstring& folder, const wstring& file);
// Writes to the console the command came from (or to the redirected stdout / stderr). False: there is none.
bool Print(const wstring& text, bool err = false);

// ---- the instance (UI thread)
bool IsRequest(const std::vector<wstring>& args);  // the arguments are a request from a launcher
// Carries out a request now (startup) or, queued = true, once the current message is done (WM_COPYDATA: the
// launcher must not be kept waiting by a question the request may ask). False: not a request this build knows.
bool HandleRequest(const std::vector<wstring>& args, bool queued);
void DocClosed(Doc* d);  // no tab shows d anymore (Workbench::ForgetDoc)
void Shutdown();         // the window is closing: every waiting launcher is released
void AddStatusItems(std::vector<StatusItem>& items, Doc* active);
void RegisterCommands();  // 设置 Glance 为 Git 的编辑器和比较工具...
// Test hook: "state" | "help" | "setup values" | "setup read"
wstring Remote(const wstring& arg);
}  // namespace cli
