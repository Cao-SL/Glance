// Common includes and small utilities shared by every module.
#pragma once
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commdlg.h>
#include <d2d1_1.h>
#include <dwrite_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <unordered_set>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;
using std::string;
using std::wstring;

extern HINSTANCE g_hInst;
extern HWND g_mainHwnd;

constexpr UINT WM_APP_RUN = WM_APP + 1;  // RunOnUI queue drain

// ---- threading ----
void InitRunOnUI(HWND target);
// Queue a callable to run on the UI thread (safe from any thread).
void RunOnUI(std::function<void()> fn);
uint64_t NowMs();
// For file system calls that can block for long on a path that is slow or offline (a network share: an SMB connect
// times out after 20 s and more). Runs `work` on a worker thread and waits up to `waitMs` for it (UI thread): done by
// then, `done` runs before this returns false; else true (pending: the caller shows that it waits) and `done` runs on
// the UI thread when the work ends, so it must check that what it serves is still there (and still wanted).
bool RunSoon(std::function<void()> work, std::function<void()> done, DWORD waitMs = 150);
// IsDir within `waitMs`: nullopt when it takes longer (the check is left to finish in the background, unheard).
std::optional<bool> IsDirWithin(const wstring& p, DWORD waitMs = 150);

// ---- strings ----
wstring Widen(std::string_view s, UINT cp = CP_UTF8);
string Narrow(std::wstring_view s, UINT cp = CP_UTF8);
wstring Lower(wstring s);
bool IEq(std::wstring_view a, std::wstring_view b);
bool IStarts(std::wstring_view s, std::wstring_view prefix);
wstring Trim(const wstring& s);
std::vector<wstring> Split(const wstring& s, wchar_t sep);
wstring Format(const wchar_t* fmt, ...);
wstring FormatSize(uint64_t bytes);
wstring FormatCount(uint64_t n);  // 1,234,567

// ---- paths (absolute, backslash separated, no trailing slash except drive root) ----
wstring NormPath(wstring p);
wstring PathName(const wstring& p);
wstring PathParent(const wstring& p);
wstring PathExt(const wstring& p);  // lower-case, without dot ("cpp")
wstring PathJoin(const wstring& a, const wstring& b);
bool PathUnder(const wstring& p, const wstring& root);  // p == root counts
wstring PathRel(const wstring& p, const wstring& root);
bool IsDir(const wstring& p);
bool IsFile(const wstring& p);
// On a network share (a UNC path or a mapped network drive): may take long to answer, or not at all. Never blocks.
bool IsNetworkPath(const wstring& p);
wstring FullPath(const wstring& p);
wstring ExeDir();

// Fuzzy subsequence match; returns score (<0 = no match) and matched positions.
int FuzzyScore(std::wstring_view pattern, std::wstring_view text, std::vector<int>* positions = nullptr);
// The same match prepared once for scoring many texts: Score() returns exactly what FuzzyScore(pattern, ...) does,
// several times faster.
class FuzzyPattern {
 public:
  explicit FuzzyPattern(std::wstring_view pattern);
  int Score(std::wstring_view text, std::vector<int>* positions = nullptr) const;

 private:
  wstring pat_;
  std::vector<wstring> match_;  // per pattern character: the characters it matches ("" = a space, skipped)
};

// Clipboard
bool SetClipboardText(HWND owner, const wstring& text);
wstring GetClipboardText(HWND owner);

void OpenUrl(const wstring& url);            // http/https/mailto only
void RevealInExplorer(const wstring& path);  // explorer /select
// Into the Recycle Bin, never deleted for good: false (and the item left in place) where the volume has none
// (network shares, subst drives) or the shell would not recycle it. Any thread; blocks while the shell works.
bool MoveToRecycleBin(const wstring& path);

template <class F>
struct ScopeExit {
  F f;
  ~ScopeExit() { f(); }
};
template <class F>
ScopeExit(F) -> ScopeExit<F>;
