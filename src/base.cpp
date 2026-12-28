#include "base.h"

#include <emmintrin.h>
#include <intrin.h>

#include <cstdarg>
#include <shlwapi.h>

HINSTANCE g_hInst;
HWND g_mainHwnd;

// ---------------------------------------------------------------- RunOnUI
static HWND s_uiTarget;
static std::mutex s_uiMutex;
static std::vector<std::function<void()>> s_uiQueue;
static bool s_uiPosted;

void InitRunOnUI(HWND target) { s_uiTarget = target; }

void RunOnUI(std::function<void()> fn) {
  bool post = false;
  {
    std::lock_guard lock(s_uiMutex);
    s_uiQueue.push_back(std::move(fn));
    if (!s_uiPosted) s_uiPosted = post = true;
  }
  if (post) PostMessageW(s_uiTarget, WM_APP_RUN, 0, 0);
}

// Called by the main window on WM_APP_RUN.
void DrainUIQueue() {
  std::vector<std::function<void()>> q;
  {
    std::lock_guard lock(s_uiMutex);
    q.swap(s_uiQueue);
    s_uiPosted = false;
  }
  for (auto& f : q) f();
}

uint64_t NowMs() { return GetTickCount64(); }

bool RunSoon(std::function<void()> work, std::function<void()> done, DWORD waitMs) {
  struct S {
    std::function<void()> work, done;
    HANDLE ev = nullptr;
    std::atomic<int> state{0};  // 0 running, 1 finished while the caller waits, 2 the caller gave up waiting
    ~S() {
      if (ev) CloseHandle(ev);
    }
  };
  auto s = std::make_shared<S>();
  s->work = std::move(work);
  s->done = std::move(done);
  s->ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!s->ev) {  // (out of handles: as it was, right here)
    s->work();
    s->done();
    return false;
  }
  std::thread([s] {
    s->work();
    int running = 0;
    if (s->state.compare_exchange_strong(running, 1)) SetEvent(s->ev);
    else RunOnUI([s] { s->done(); });
  }).detach();
  if (WaitForSingleObject(s->ev, waitMs) != WAIT_OBJECT_0) {
    int running = 0;
    if (s->state.compare_exchange_strong(running, 2)) return true;  // the worker posts `done` when it ends
    WaitForSingleObject(s->ev, INFINITE);  // (it finished this very moment)
  }
  s->done();
  return false;
}

std::optional<bool> IsDirWithin(const wstring& p, DWORD waitMs) {
  auto r = std::make_shared<std::atomic<int>>(-1);
  if (RunSoon([p, r] { *r = IsDir(p) ? 1 : 0; }, [] {}, waitMs)) return std::nullopt;
  return *r == 1;
}

// ---------------------------------------------------------------- strings
wstring Widen(std::string_view s, UINT cp) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), nullptr, 0);
  wstring w(n, 0);
  MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

string Narrow(std::wstring_view s, UINT cp) {
  if (s.empty()) return {};
  int n = WideCharToMultiByte(cp, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
  string r(n, 0);
  WideCharToMultiByte(cp, 0, s.data(), (int)s.size(), r.data(), n, nullptr, nullptr);
  return r;
}

wstring Lower(wstring s) {
  if (!s.empty()) CharLowerBuffW(s.data(), (DWORD)s.size());
  return s;
}

bool IEq(std::wstring_view a, std::wstring_view b) {
  return a.size() == b.size() &&
         CompareStringOrdinal(a.data(), (int)a.size(), b.data(), (int)b.size(), TRUE) == CSTR_EQUAL;
}

bool IStarts(std::wstring_view s, std::wstring_view p) { return s.size() >= p.size() && IEq(s.substr(0, p.size()), p); }

wstring Trim(const wstring& s) {
  size_t a = s.find_first_not_of(L" \t\r\n");
  if (a == wstring::npos) return {};
  size_t b = s.find_last_not_of(L" \t\r\n");
  return s.substr(a, b - a + 1);
}

std::vector<wstring> Split(const wstring& s, wchar_t sep) {
  std::vector<wstring> r;
  size_t start = 0;
  for (;;) {
    size_t p = s.find(sep, start);
    r.push_back(s.substr(start, p == wstring::npos ? wstring::npos : p - start));
    if (p == wstring::npos) break;
    start = p + 1;
  }
  return r;
}

wstring Format(const wchar_t* fmt, ...) {
  wchar_t buf[2048];
  va_list ap;
  va_start(ap, fmt);
  _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
  va_end(ap);
  return buf;
}

wstring FormatSize(uint64_t b) {
  if (b < 1024) return Format(L"%llu B", b);
  if (b < 1024 * 1024) return Format(L"%.1f KB", b / 1024.0);
  if (b < 1024ull * 1024 * 1024) return Format(L"%.1f MB", b / 1048576.0);
  return Format(L"%.2f GB", b / 1073741824.0);
}

wstring FormatCount(uint64_t n) {
  wstring s = std::to_wstring(n);
  for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert(i, 1, L',');
  return s;
}

// ---------------------------------------------------------------- paths
wstring NormPath(wstring p) {
  std::replace(p.begin(), p.end(), L'/', L'\\');
  while (p.size() > 3 && p.back() == L'\\') p.pop_back();
  if (p.size() == 2 && p[1] == L':') p += L'\\';
  return p;
}

wstring PathName(const wstring& p) {
  size_t i = p.find_last_of(L"\\/");
  return i == wstring::npos ? p : p.substr(i + 1);
}

wstring PathParent(const wstring& p) {
  size_t i = p.find_last_of(L"\\/");
  if (i == wstring::npos) return {};
  if (i == 2 && p[1] == L':') return p.substr(0, 3);
  return p.substr(0, i);
}

wstring PathExt(const wstring& p) {
  wstring n = PathName(p);
  size_t i = n.rfind(L'.');
  if (i == wstring::npos || i == 0) return {};
  return Lower(n.substr(i + 1));
}

wstring PathJoin(const wstring& a, const wstring& b) {
  if (a.empty()) return b;
  wstring r = a;
  if (r.back() != L'\\' && r.back() != L'/') r += L'\\';
  r += b;
  return NormPath(r);
}

bool PathUnder(const wstring& p, const wstring& root) {
  if (root.empty() || p.size() < root.size()) return false;
  if (!IEq(std::wstring_view(p).substr(0, root.size()), root)) return false;
  return p.size() == root.size() || p[root.size()] == L'\\' || root.back() == L'\\';
}

wstring PathRel(const wstring& p, const wstring& root) {
  if (!PathUnder(p, root)) return p;
  size_t n = root.size();
  if (p.size() > n && p[n] == L'\\') n++;
  return p.substr(std::min(n, p.size()));
}

bool IsDir(const wstring& p) {
  DWORD a = GetFileAttributesW(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool IsFile(const wstring& p) {
  DWORD a = GetFileAttributesW(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool IsNetworkPath(const wstring& p) {
  std::wstring_view v = p;
  if (v.size() >= 4 && v[0] == L'\\' && v[1] == L'\\' && (v[2] == L'?' || v[2] == L'.') && v[3] == L'\\') {
    v.remove_prefix(4);  // \\?\C:\..., \\?\UNC\server\share
    if (IStarts(v, L"UNC\\")) return true;
  } else if (v.size() >= 2 && v[0] == L'\\' && v[1] == L'\\') {
    return true;
  }
  if (v.size() < 2 || v[1] != L':') return false;
  wchar_t root[4] = {v[0], L':', L'\\', 0};
  return GetDriveTypeW(root) == DRIVE_REMOTE;  // (from the drive map: no I/O)
}

wstring FullPath(const wstring& p) {
  wchar_t buf[MAX_PATH * 4];
  DWORD n = GetFullPathNameW(p.c_str(), (DWORD)std::size(buf), buf, nullptr);
  return n ? NormPath(wstring(buf, n)) : NormPath(p);
}

wstring ExeDir() {
  wchar_t buf[MAX_PATH * 2];
  GetModuleFileNameW(nullptr, buf, (DWORD)std::size(buf));
  return PathParent(buf);
}

// ---------------------------------------------------------------- fuzzy
namespace {
// CharLowerW of single characters as a table: a page of 256 characters it leaves alone (most of them, CJK included)
// takes no memory.
struct LowerTable {
  std::unique_ptr<wchar_t[]> pages[256];
  LowerTable() {
    wchar_t buf[256];
    for (int hi = 0; hi < 256; hi++) {
      bool same = true;
      for (int lo = 0; lo < 256; lo++) {
        wchar_t c = (wchar_t)(hi << 8 | lo);
        buf[lo] = c ? (wchar_t)(uintptr_t)CharLowerW((LPWSTR)(uintptr_t)c) : 0;
        same = same && buf[lo] == c;
      }
      if (same) continue;
      pages[hi] = std::make_unique<wchar_t[]>(256);
      memcpy(pages[hi].get(), buf, sizeof buf);
    }
  }
  wchar_t operator()(wchar_t c) const {
    const wchar_t* p = pages[c >> 8].get();
    return p ? p[c & 255] : c;
  }
};
const LowerTable& Lowers() {
  static const LowerTable t;
  return t;
}

// The scoring shared by FuzzyScore and FuzzyPattern. next(i, ti): where the pattern's i-th character is first found
// in `text` at or after ti (-1 = nowhere, -2 = a space, which matches nothing and is skipped).
template <class Next>
int FuzzyRun(std::wstring_view pat, std::wstring_view text, std::vector<int>* pos, Next next) {
  if (pat.empty()) return 0;
  if (pos) pos->clear();
  int score = 0, ti = 0, prev = -2, streak = 0;
  for (size_t pi = 0; pi < pat.size(); pi++) {
    int at = next(pi, ti);
    if (at == -2) continue;
    if (at < 0) return -1;
    ti = at;
    wchar_t c = text[ti];
    int s = 1;
    if (ti == prev + 1) s += 4 + streak++;
    else streak = 0;
    wchar_t before = ti ? text[ti - 1] : L'\\';
    if (before == L'\\' || before == L'/' || before == L'_' || before == L'-' || before == L'.' || before == L' ') s += 6;
    else if (before < 128 && c < 128 ? before >= L'a' && before <= L'z' && c >= L'A' && c <= L'Z'
                                     : iswlower(before) && iswupper(c)) s += 5;
    if (c == pat[pi]) s += 1;  // exact case
    score += s;
    if (pos) pos->push_back(ti);
    prev = ti++;
  }
  // Prefer matches in the file name part and shorter strings.
  if (pos && !pos->empty()) {
    size_t slash = text.find_last_of(L"\\/");
    if ((size_t)pos->front() >= (slash == std::wstring_view::npos ? 0 : slash + 1)) score += 10;
  }
  score -= (int)text.size() / 8;
  return std::max(score, 1);
}

bool IsSlash(wchar_t c) { return c == L'/' || c == L'\\'; }
}  // namespace

int FuzzyScore(std::wstring_view pat, std::wstring_view text, std::vector<int>* pos) {
  const LowerTable& low = Lowers();
  return FuzzyRun(pat, text, pos, [&](size_t pi, int ti) {
    wchar_t pc = low(pat[pi]);
    if (pc == L' ') return -2;
    int n = (int)text.size();
    if (IsSlash(pc)) {
      for (; ti < n; ti++)
        if (IsSlash(text[ti])) return ti;
    } else {
      for (; ti < n; ti++)
        if (low(text[ti]) == pc) return ti;
    }
    return -1;
  });
}

FuzzyPattern::FuzzyPattern(std::wstring_view pattern) : pat_(pattern) {
  const LowerTable& low = Lowers();
  for (wchar_t raw : pat_) {
    wchar_t pc = low(raw);
    wstring m;
    if (IsSlash(pc)) m = L"/\\";
    else if (pc != L' ') {
      if (low(pc) == pc) m += pc;
      for (int hi = 0; hi < 256; hi++)
        if (const wchar_t* p = low.pages[hi].get())
          for (int lo = 0; lo < 256; lo++)
            if (wchar_t c = (wchar_t)(hi << 8 | lo); p[lo] == pc && c != pc) m += c;
    }
    match_.push_back(std::move(m));
  }
}

int FuzzyPattern::Score(std::wstring_view text, std::vector<int>* pos) const {
  const wchar_t* t = text.data();
  const int n = (int)text.size();
  return FuzzyRun(pat_, text, pos, [&](size_t pi, int ti) {
    const wstring& m = match_[pi];
    if (m.empty()) return -2;
    // eight characters at a time, compared with each of the (nearly always two) characters that match
    const __m128i a = _mm_set1_epi16((short)m[0]), b = _mm_set1_epi16((short)m[m.size() > 1 ? 1 : 0]);
    for (; ti + 8 <= n; ti += 8) {
      __m128i v = _mm_loadu_si128((const __m128i*)(t + ti));
      __m128i hit = _mm_or_si128(_mm_cmpeq_epi16(v, a), _mm_cmpeq_epi16(v, b));
      for (size_t k = 2; k < m.size(); k++) hit = _mm_or_si128(hit, _mm_cmpeq_epi16(v, _mm_set1_epi16((short)m[k])));
      unsigned long bit;
      if (_BitScanForward(&bit, (unsigned long)_mm_movemask_epi8(hit))) return ti + (int)(bit / 2);
    }
    for (; ti < n; ti++)
      if (m.find(t[ti]) != wstring::npos) return ti;
    return -1;
  });
}

// ---------------------------------------------------------------- shell helpers
bool SetClipboardText(HWND owner, const wstring& text) {
  if (!OpenClipboard(owner)) return false;
  EmptyClipboard();
  HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
  bool ok = false;
  if (h) {
    memcpy(GlobalLock(h), text.c_str(), (text.size() + 1) * sizeof(wchar_t));
    GlobalUnlock(h);
    ok = SetClipboardData(CF_UNICODETEXT, h) != nullptr;
    if (!ok) GlobalFree(h);
  }
  CloseClipboard();
  return ok;
}

wstring GetClipboardText(HWND owner) {
  wstring r;
  if (!OpenClipboard(owner)) return r;
  if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
    if (auto* p = (const wchar_t*)GlobalLock(h)) {
      r = p;
      GlobalUnlock(h);
    }
  }
  CloseClipboard();
  return r;
}

void OpenUrl(const wstring& url) {
  if (IStarts(url, L"http://") || IStarts(url, L"https://") || IStarts(url, L"mailto:"))
    ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void RevealInExplorer(const wstring& path) {
  if (PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str())) {
    SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
    ILFree(pidl);
  }
}

namespace {
// Lets a deletion through only when the shell is about to recycle it, and notes whether it ended up in the bin.
class RecycleOnlySink : public IFileOperationProgressSink {
 public:
  bool recycled = false;
  IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (riid == IID_IUnknown || riid == __uuidof(IFileOperationProgressSink)) {
      *ppv = static_cast<IFileOperationProgressSink*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  IFACEMETHODIMP_(ULONG) AddRef() override { return 2; }  // (on the stack)
  IFACEMETHODIMP_(ULONG) Release() override { return 1; }
  IFACEMETHODIMP StartOperations() override { return S_OK; }
  IFACEMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
  IFACEMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
  IFACEMETHODIMP PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
  IFACEMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
  IFACEMETHODIMP PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
  IFACEMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
  IFACEMETHODIMP PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
  IFACEMETHODIMP PreDeleteItem(DWORD flags, IShellItem*) override {
    return flags & TSF_DELETE_RECYCLE_IF_POSSIBLE ? S_OK : HRESULT_FROM_WIN32(ERROR_CANCELLED);
  }
  IFACEMETHODIMP PostDeleteItem(DWORD, IShellItem*, HRESULT hr, IShellItem* inBin) override {
    recycled = SUCCEEDED(hr) && inBin;
    return S_OK;
  }
  IFACEMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
  IFACEMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
  IFACEMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
  IFACEMETHODIMP ResetTimer() override { return S_OK; }
  IFACEMETHODIMP PauseTimer() override { return S_OK; }
  IFACEMETHODIMP ResumeTimer() override { return S_OK; }
};
}  // namespace

// Into the Recycle Bin, and only there. SHFileOperation (FOF_ALLOWUNDO) silently deletes for good where the volume
// has no Recycle Bin (network shares, subst drives) or the item is too large for it, and reports success: here the
// shell's own decision is checked before the deletion (and the deletion cancelled when it would not recycle).
bool MoveToRecycleBin(const wstring& path) {
  HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);  // (any thread)
  bool ok = false;
  {
    ComPtr<IFileOperation> fo;
    ComPtr<IShellItem> item;
    RecycleOnlySink sink;
    DWORD cookie = 0;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&fo))) &&
        SUCCEEDED(fo->SetOperationFlags(FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOF_NOCONFIRMATION | FOF_SILENT |
                                        FOF_NOERRORUI | FOF_NOCONFIRMMKDIR)) &&
        SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item))) &&
        SUCCEEDED(fo->Advise(&sink, &cookie))) {
      if (SUCCEEDED(fo->DeleteItem(item.Get(), nullptr))) fo->PerformOperations();
      fo->Unadvise(cookie);
      wstring p = path;  // (a long path: \\?\ for the check)
      if (p.size() >= 248 && p.compare(0, 4, L"\\\\?\\") != 0)
        p = p.compare(0, 2, L"\\\\") == 0 ? L"\\\\?\\UNC\\" + p.substr(2) : L"\\\\?\\" + p;
      ok = sink.recycled && GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES;
    }
  }
  if (SUCCEEDED(init)) CoUninitialize();
  return ok;
}
