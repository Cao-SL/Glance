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

#include "job.h"

using Microsoft::WRL::ComPtr;
using std::string;
using std::wstring;

extern HINSTANCE g_hInst;
extern HWND g_mainHwnd;

constexpr UINT WM_APP_RUN = WM_APP + 1;  // RunOnUI queue drain

// ---- threading ---- (job.h: RunOnUI, StartJob, RunSoon)
uint64_t NowMs();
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
  ~ScopeExit() {
    job::Critical c;  // (nothing may leave a destructor)
    f();
  }
};
template <class F>
ScopeExit(F) -> ScopeExit<F>;
