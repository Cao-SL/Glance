// New versions of Glance: looks at the latest release on GitHub, downloads its installer, checks it, and hands over.
//
// Nothing is installed without the user saying so. An installed copy looks by itself, once a day at most ([update]
// check, on by default there; a portable copy only when asked or when the setting is turned on), and only puts an entry
// into the status bar. The request carries nothing but the address: no version, no identifier, no cookie.
//
// The installer comes from the release's own address over HTTPS, and must have the size and the SHA-256 that GitHub's
// API gives for it. It is not signed: who can publish a release of the repository can publish an update.
//
// Replacing glance.exe needs every window of it closed. So the windows are closed the ordinary way, each asking about
// its unsaved files; one that stays open ends the update and the ones closed before come back. The installer then
// waits for the exe, replaces it and opens the windows again (/UPDATE in installer/setup.cpp).
#pragma once
#include "base.h"

struct StatusItem;

namespace update {
void Start();             // the window is up: what was found earlier is shown, the daily look is scheduled
bool AutoDefault();       // [update] check when it is not set: on for an installed copy
void RegisterCommands();  // 检查更新...
void AddStatusItems(std::vector<StatusItem>& items);
// WM_COPYDATA 5: another window of this exe installs an update and asks this one to close. `reply`: the file that gets
// what opens this window again, or "refused". 1: it will (WM_CLOSE is on its way).
LRESULT CloseRequested(const wstring& reply);
void CloseRefused();  // WM_CLOSE did not close the window
void Closed();        // the window is being destroyed: the installer is started when an update waits for that
// Test hooks: state | click | tick | source http://127.0.0.1:<port>/<path>
wstring Remote(const wstring& arg);
}  // namespace update
