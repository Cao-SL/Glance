#include "foldercmp.h"
#include "diffseq.h"

#include <shlwapi.h>
#include <shobjidl.h>

#include "chrome.h"
#include "commands.h"
#include "files.h"
#include "fswatch.h"
#include "imagecmp.h"
#include "imageview.h"
#include "localhistory.h"
#include "netio.h"
#include "settings.h"
#include "textio.h"
#include "workbench.h"

using namespace foldercmp;

struct FolderCompareView::Prog {
  std::atomic<bool> cancel{false};
  std::atomic<int> phase{0};  // 0 listing the folders, 1 comparing contents
  std::atomic<int64_t> files{0}, toCompare{0}, compared{0};
  std::atomic<uint64_t> bytes{0};
};

struct FolderCompareView::Row {
  int entry = -1;  // a file (index into the entries), else a folder
  wstring label;   // file: its name; folder: its name, or a chain of single folders ("a\b")
  wstring key;     // lower-case path, '/' separated
  wstring dir;     // list mode: the folder the file is in
  int depth = 0;
  int count = 0;         // folder: the files shown below it
  int kinds[4] = {};     // folder: of those, per kind
};

namespace {
constexpr size_t kChunk = 256u << 10;
constexpr uint64_t kMaxText = 64ull << 20;  // larger files are not opened as text (diff)
constexpr UINT_PTR kTimerProgress = 1;
constexpr UINT_PTR kTimerAuto = 2;  // auto refresh: the folders changed (debounced)
constexpr UINT_PTR kTimerRewatch = 3;  // a compared folder is missing: looked for again (Watch)
constexpr wchar_t kArrowLeft = 0xEA9B, kArrowSwap = 0xEBCB, kListTree = 0xEB86, kStop = 0xEAD7;
constexpr int kHeadActs = 5;  // swap, refresh / stop, tree / list, more, close
constexpr float kPathY = 35, kFilterY = 79, kChipY = 111, kStatusY = 137, kListTop = 162;

const wchar_t* const kKindName[4] = {L"仅在左侧", L"仅在右侧", L"不同", L"相同"};
const wchar_t* const kKindShort[4] = {L"仅左", L"仅右", L"不同", L"相同"};
const wchar_t* const kKindLetter[4] = {L"L", L"R", L"M", L"="};

D2D1_COLOR_F KindColor(int k) {
  switch (k) {
    case kOnlyLeft: return g_theme.gitDeleted;
    case kOnlyRight: return g_theme.gitAdded;
    case kDiff: return g_theme.gitModified;
  }
  return g_theme.fgMuted;
}

// paths: a long one gets the \\?\ prefix (the trees being compared can be deep)
wstring Ext(const wstring& p) {
  if (p.size() < 248 || p.compare(0, 4, L"\\\\?\\") == 0) return p;
  if (p.compare(0, 2, L"\\\\") == 0) return L"\\\\?\\UNC\\" + p.substr(2);
  return L"\\\\?\\" + p;
}
wstring Join(const wstring& a, const wstring& b) {
  if (b.empty()) return a;
  if (a.empty()) return b;
  return a.back() == L'\\' ? a + b : a + L"\\" + b;
}
uint64_t Ft(const FILETIME& f) { return ((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime; }

wstring TimeText(uint64_t ft) {
  if (!ft) return L"";
  FILETIME f{(DWORD)ft, (DWORD)(ft >> 32)}, l;
  SYSTEMTIME s;
  if (!FileTimeToLocalFileTime(&f, &l) || !FileTimeToSystemTime(&l, &s)) return L"";
  return Format(L"%04d-%02d-%02d %02d:%02d:%02d", s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute, s.wSecond);
}

// ---------------------------------------------------------------- listing
struct Item {
  wstring name, key;
  bool dir = false, link = false;
  uint64_t size = 0, time = 0;
};

// The entries of a folder by lower-case name. False: it could not be listed.
bool ListDir(const wstring& dir, std::vector<Item>& out) {
  out.clear();
  WIN32_FIND_DATAW fd;
  wstring pat = Ext((!dir.empty() && dir.back() == L'\\' ? dir : dir + L"\\") + L"*");
  HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
  if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
  do {
    const wchar_t* n = fd.cFileName;
    if (n[0] == L'.' && (n[1] == 0 || (n[1] == L'.' && n[2] == 0))) continue;
    Item it;
    it.name = n;
    it.key = Lower(it.name);
    it.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    it.link = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    it.size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    it.time = Ft(fd.ftLastWriteTime);
    out.push_back(std::move(it));
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  std::sort(out.begin(), out.end(), [](const Item& a, const Item& b) { return a.key != b.key ? a.key < b.key : a.name < b.name; });
  return true;
}

// ---------------------------------------------------------------- content
bool HeadBinary(const char* p, size_t n) {
  if (n >= 2 && (((unsigned char)p[0] == 0xFF && (unsigned char)p[1] == 0xFE) ||
                 ((unsigned char)p[0] == 0xFE && (unsigned char)p[1] == 0xFF)))
    return true;  // UTF-16: compared byte for byte (line ends are two bytes there)
  return memchr(p, 0, std::min<size_t>(n, 8000)) != nullptr;
}

// A file read in chunks, optionally normalized: mode 1 CRLF -> LF, mode 2 whitespace at the start and end of lines
// dropped (and CR with it). `out[pos..]` is what has not been compared yet.
struct Reader {
  HANDLE h = INVALID_HANDLE_VALUE;
  int mode = 0;
  std::vector<char> raw;
  size_t rawN = 0, cap = kChunk;  // cap: the buffer (a small file needs no 256 KB one)
  bool primed = false, eof = false, cr = false, lineStart = true;
  string out, pend;
  size_t pos = 0;
  uint64_t hash = 1469598103934665603ull, total = 0;  // of the raw bytes (normalized modes: were they identical?)
  ~Reader() {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  }
  bool Open(const wstring& p) {
    h = CreateFileW(Ext(p).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    return h != INVALID_HANDLE_VALUE;
  }
  bool ReadRaw() {
    if (raw.size() < cap) raw.resize(cap);
    DWORD got = 0;
    if (!ReadFile(h, raw.data(), (DWORD)raw.size(), &got, nullptr)) return false;
    rawN = got;
    return true;
  }
  bool Prime() {  // the first chunk, before the mode is known
    primed = true;
    return ReadRaw();
  }
  static bool Ws(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f'; }
  void Put(const char* p, size_t n) {
    total += n;
    if (mode == 0) {
      out.append(p, n);
      return;
    }
    for (size_t i = 0; i < n; i++) hash = (hash ^ (unsigned char)p[i]) * 1099511628211ull;
    if (mode == 1) {
      for (size_t i = 0; i < n; i++) {
        char c = p[i];
        if (cr) {
          cr = false;
          if (c != '\n') out += '\r';
        }
        if (c == '\r') cr = true;
        else out += c;
      }
      return;
    }
    for (size_t i = 0; i < n; i++) {
      char c = p[i];
      if (c == '\n') {
        pend.clear();
        out += '\n';
        lineStart = true;
      } else if (Ws(c)) {
        if (!lineStart) pend += c;
      } else {
        if (!pend.empty()) {
          out += pend;
          pend.clear();
        }
        lineStart = false;
        out += c;
      }
    }
  }
  void Flush() {
    if (cr) out += '\r';
    cr = false;
    pend.clear();
  }
  // something to compare in out[pos..], unless at the end; false on a read error
  bool Fill(std::atomic<uint64_t>& bytes) {
    while (pos >= out.size() && !eof) {
      out.clear();
      pos = 0;
      if (primed) {
        primed = false;
      } else {
        if (!ReadRaw()) return false;
        bytes += rawN;
      }
      if (!rawN) {
        eof = true;
        Flush();
      } else Put(raw.data(), rawN);
    }
    return true;
  }
};

enum class Cmp { Same, Loose, Diff, Error, Cancelled };

Cmp CompareContent(const wstring& a, const wstring& b, const Options& o, const std::atomic<bool>& cancel,
                   std::atomic<uint64_t>& bytes, bool& binary) {
  binary = false;
  Reader ra, rb;
  if (!ra.Open(a) || !rb.Open(b)) return Cmp::Error;
  LARGE_INTEGER sa{}, sb{};
  if (!GetFileSizeEx(ra.h, &sa) || !GetFileSizeEx(rb.h, &sb)) return Cmp::Error;
  ra.cap = (size_t)std::min<uint64_t>(kChunk, (uint64_t)sa.QuadPart + 1);
  rb.cap = (size_t)std::min<uint64_t>(kChunk, (uint64_t)sb.QuadPart + 1);
  if (!ra.Prime() || !rb.Prime()) return Cmp::Error;
  bytes += ra.rawN + rb.rawN;
  int mode = o.ws ? 2 : o.eol ? 1 : 0;
  binary = HeadBinary(ra.raw.data(), ra.rawN) || HeadBinary(rb.raw.data(), rb.rawN);
  if (binary) mode = 0;
  if (mode == 0 && sa.QuadPart != sb.QuadPart) return Cmp::Diff;
  ra.mode = rb.mode = mode;
  for (;;) {
    if (cancel) return Cmp::Cancelled;
    if (!ra.Fill(bytes) || !rb.Fill(bytes)) return Cmp::Error;
    size_t na = ra.out.size() - ra.pos, nb = rb.out.size() - rb.pos;
    if (!na || !nb) {
      if (na != nb) return Cmp::Diff;
      if (mode == 0) return Cmp::Same;
      return ra.total == rb.total && ra.hash == rb.hash ? Cmp::Same : Cmp::Loose;
    }
    size_t n = std::min(na, nb);
    if (memcmp(ra.out.data() + ra.pos, rb.out.data() + rb.pos, n)) return Cmp::Diff;
    ra.pos += n;
    rb.pos += n;
  }
}

void ApplyCmp(Entry& e, Cmp c) {
  e.loose = e.error = false;
  switch (c) {
    case Cmp::Same: e.kind = kSame; break;
    case Cmp::Loose: e.kind = kSame, e.loose = true; break;
    case Cmp::Diff: e.kind = kDiff; break;
    case Cmp::Error: e.kind = kDiff, e.error = true; break;
    case Cmp::Cancelled: break;
  }
}

// Quick decision from the listing: 1 same, 2 different, 0 the content has to be compared.
int Quick(const Entry& e, const Options& o, bool link) {
  if (link) return 0;  // (a symbolic link's size is the link's)
  if (!o.content && e.lsize == e.rsize && e.ltime == e.rtime) return 1;
  if (!o.eol && !o.ws && e.lsize != e.rsize) return 2;
  return 0;
}

wstring LowerKey(const wstring& rel) {
  wstring k = Lower(rel);
  std::replace(k.begin(), k.end(), L'\\', L'/');
  return k;
}

// Path order, name by name as the file tree sorts them ("f2" before "f10"). Tree order: a folder's subfolders before
// its files; else a folder's files come where its name sorts.
bool PathLess(const wstring& a, const wstring& b, bool tree) {
  size_t i = 0, k = 0;
  wstring ca, cb;
  for (;;) {
    size_t ea = a.find(L'/', i), eb = b.find(L'/', k);
    bool da = ea != wstring::npos, db = eb != wstring::npos;
    if (tree && da != db) return da;
    ca.assign(a, i, (da ? ea : a.size()) - i);
    cb.assign(b, k, (db ? eb : b.size()) - k);
    if (ca != cb) {
      int c = StrCmpLogicalW(ca.c_str(), cb.c_str());
      return c ? c < 0 : ca < cb;
    }
    if (!da || !db) return !da && db;
    i = ea + 1, k = eb + 1;
  }
}

void Count(Result& r) {
  for (int& c : r.count) c = 0;
  for (auto& e : r.entries)
    if (!e.rel.empty()) r.count[e.kind]++;
}

// ---------------------------------------------------------------- the scan (worker thread)
std::shared_ptr<Result> Scan(const wstring& left, const wstring& right, const Options& o, FolderCompareView::Prog& p) {
  auto r = std::make_shared<Result>();
  r->left = left, r->right = right, r->opt = o;
  ULONGLONG t0 = GetTickCount64();
  for (auto* root : {&left, &right})
    if (!IsDir(*root)) {
      r->error = L"文件夹不存在或无法访问: " + *root;
      return r;
    }
  struct Job {
    wstring rel;
    int sides;  // 1 left, 2 right, 3 both
  };
  std::vector<Job> stack{{L"", 3}};
  std::vector<Item> L, R;
  std::vector<int> pairs;
  std::vector<char> pairLink;
  while (!stack.empty()) {
    if (p.cancel) {
      r->cancelled = true;
      return r;
    }
    Job j = std::move(stack.back());
    stack.pop_back();
    L.clear(), R.clear();
    if ((j.sides & 1) && !ListDir(Join(left, j.rel), L)) r->unreadable++;
    if ((j.sides & 2) && !ListDir(Join(right, j.rel), R)) r->unreadable++;
    size_t i = 0, k = 0;
    std::vector<Job> sub;
    while (i < L.size() || k < R.size()) {
      const Item* a = nullptr;
      const Item* b = nullptr;
      if (k >= R.size() || (i < L.size() && L[i].key < R[k].key)) a = &L[i++];
      else if (i >= L.size() || R[k].key < L[i].key) b = &R[k++];
      else a = &L[i++], b = &R[k++];
      const wstring& name = a ? a->name : b->name;
      wstring rel = Join(j.rel, name);
      bool ad = a && a->dir, bd = b && b->dir;
      if (ad || bd) {
        bool skip = !o.all && fileindex::IsSkippedDir(name);
        bool la = ad && a->link, lb = bd && b->link;
        if (skip) r->excluded++;
        else if (la || lb) r->links++;  // not followed: a junction or a directory symlink can loop
        int sides = (ad && !la && !skip ? 1 : 0) | (bd && !lb && !skip ? 2 : 0);
        if (sides) sub.push_back({rel, sides});
      }
      const Item* fa = a && !a->dir ? a : nullptr;
      const Item* fb = b && !b->dir ? b : nullptr;
      if (!fa && !fb) continue;
      Entry e;
      e.rel = rel;
      e.lower = LowerKey(rel);
      if (fa) e.lsize = fa->size, e.ltime = fa->time;
      if (fb) e.rsize = fb->size, e.rtime = fb->time;
      e.kind = fa && fb ? kSame : fa ? kOnlyLeft : kOnlyRight;
      if (fa && fb) {
        pairs.push_back((int)r->entries.size());
        pairLink.push_back(fa->link || fb->link);
      }
      r->entries.push_back(std::move(e));
      p.files++;
    }
    for (auto it = sub.rbegin(); it != sub.rend(); ++it) stack.push_back(std::move(*it));  // (in name order)
  }
  // the files on both sides
  std::vector<int> todo;
  for (size_t i = 0; i < pairs.size(); i++) {
    Entry& e = r->entries[pairs[i]];
    int q = Quick(e, o, pairLink[i]);
    if (q == 1) e.kind = kSame;
    else if (q == 2) e.kind = kDiff;
    else todo.push_back(pairs[i]);
  }
  p.toCompare = (int64_t)todo.size();
  p.phase = 1;
  std::atomic<size_t> next{0};
  std::atomic<bool> noMemory{false};
  auto work = [&] {
    try {
      for (;;) {
        size_t t = next++;
        if (t >= todo.size() || p.cancel) return;
        Entry& e = r->entries[todo[t]];
        bool bin = false;
        Cmp c = CompareContent(Join(left, e.rel), Join(right, e.rel), o, p.cancel, p.bytes, bin);
        e.binary = bin;
        ApplyCmp(e, c);
        p.compared++;
      }
    } catch (...) {
      noMemory = p.cancel = true;
    }
  };
  unsigned hw = std::thread::hardware_concurrency();
  size_t threads = std::min<size_t>(todo.size(), std::clamp(hw, 4u, 8u));
  job::Crew pool;
  for (size_t t = 1; t < threads; t++) pool.Add(work);
  work();
  pool.Join();
  if (noMemory) throw std::bad_alloc();
  if (p.cancel) {
    r->cancelled = true;
    return r;
  }
  std::sort(r->entries.begin(), r->entries.end(),
            [](const Entry& a, const Entry& b) { return PathLess(a.lower, b.lower, false); });
  r->tree.resize(r->entries.size());
  for (size_t i = 0; i < r->tree.size(); i++) r->tree[i] = (int)i;
  std::sort(r->tree.begin(), r->tree.end(),
            [&](int a, int b) { return PathLess(r->entries[a].lower, r->entries[b].lower, true); });
  Count(*r);
  r->ms = (int)(GetTickCount64() - t0);
  return r;
}

// One entry again (after a copy): from what is on disk now. rel empty: gone on both sides.
Entry Reclassify(const wstring& left, const wstring& right, Entry e, const Options& o) {
  WIN32_FILE_ATTRIBUTE_DATA la{}, ra{};
  bool lf = GetFileAttributesExW(Ext(Join(left, e.rel)).c_str(), GetFileExInfoStandard, &la) &&
            !(la.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
  bool rf = GetFileAttributesExW(Ext(Join(right, e.rel)).c_str(), GetFileExInfoStandard, &ra) &&
            !(ra.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
  e.binary = e.loose = e.error = false;
  e.lsize = lf ? ((uint64_t)la.nFileSizeHigh << 32) | la.nFileSizeLow : 0;
  e.rsize = rf ? ((uint64_t)ra.nFileSizeHigh << 32) | ra.nFileSizeLow : 0;
  e.ltime = lf ? Ft(la.ftLastWriteTime) : 0;
  e.rtime = rf ? Ft(ra.ftLastWriteTime) : 0;
  if (!lf && !rf) {
    e.rel.clear();
    return e;
  }
  if (!lf || !rf) {
    e.kind = lf ? kOnlyLeft : kOnlyRight;
    return e;
  }
  bool link = ((la.dwFileAttributes | ra.dwFileAttributes) & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
  int q = Quick(e, o, link);
  if (q) {
    e.kind = q == 1 ? kSame : kDiff;
    return e;
  }
  std::atomic<bool> never{false};
  std::atomic<uint64_t> bytes{0};
  bool bin = false;
  ApplyCmp(e, CompareContent(Join(left, e.rel), Join(right, e.rel), o, never, bytes, bin));
  e.binary = bin;
  return e;
}

// Copies src over dst (a new file: its folders are created). What dst held is kept first: in local history, or in
// the Recycle Bin when local history cannot keep it. "" on success.
wstring CopyOne(const wstring& src, const wstring& dst, bool& kept, bool& recycled) {
  kept = recycled = false;
  DWORD sa = GetFileAttributesW(Ext(src).c_str());
  if (sa == INVALID_FILE_ATTRIBUTES || (sa & FILE_ATTRIBUTE_DIRECTORY)) return L"源文件已不存在";
  DWORD a = GetFileAttributesW(Ext(dst).c_str());
  if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return L"目标位置是一个文件夹";
  bool exists = a != INVALID_FILE_ATTRIBUTES;
  if (exists && (a & FILE_ATTRIBUTE_READONLY)) return L"目标文件是只读的";
  if (exists) {
    if (lhist::Keep(dst, "precopy")) kept = true;
    else if (MoveToRecycleBin(dst)) recycled = true, exists = false;  // (strict: never deleted for good)
    else return L"无法把原文件移到回收站 (该位置可能不支持回收站)，未覆盖";
  } else {
    wstring parent = PathParent(dst);
    int rc = SHCreateDirectoryExW(nullptr, parent.c_str(), nullptr);
    if (rc != ERROR_SUCCESS && rc != ERROR_ALREADY_EXISTS && rc != ERROR_FILE_EXISTS) return L"无法创建文件夹: " + parent;
  }
  // through a temporary file next to the target: a failed copy never leaves a half-written file
  wstring tmp = dst + Format(L".%u.glance-tmp", GetCurrentProcessId());
  if (!CopyFileExW(Ext(src).c_str(), Ext(tmp).c_str(), nullptr, nullptr, nullptr, 0)) {
    wstring err = Trim(LastErrorText());
    DeleteFileW(Ext(tmp).c_str());
    return L"复制失败: " + err;
  }
  ScopeExit drop([&] {  // (and not one that is left over)
    if (tmp.size()) job::Critical(), DeleteFileW(Ext(tmp).c_str());
  });
  SetFileAttributesW(Ext(tmp).c_str(), GetFileAttributesW(Ext(tmp).c_str()) & ~FILE_ATTRIBUTE_READONLY);
  bool ok = exists ? ReplaceFileW(Ext(dst).c_str(), Ext(tmp).c_str(), nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr) != 0
                   : false;
  if (!ok) ok = MoveFileExW(Ext(tmp).c_str(), Ext(dst).c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
  if (!ok) {
    wstring err = Trim(LastErrorText());
    DeleteFileW(Ext(tmp).c_str());
    return L"写入失败: " + err;
  }
  tmp.clear();
  job::Try([&] {  // (it is written: nothing makes it a failure any more)
    if (sa & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(Ext(dst).c_str(), GetFileAttributesW(Ext(dst).c_str()) | FILE_ATTRIBUTE_READONLY);
  });
  return L"";
}

// A whole text file as UTF-8 (false: binary, too large or unreadable).
bool ReadText(const wstring& path, string& out) {
  out.clear();
  string raw;
  if (FileSize(Ext(path)) > kMaxText) return false;
  return ReadAll(Ext(path), raw, kMaxText) && DecodeText(raw, out);
}

// The dialog opens inside `initial`: confirming it right away picks that folder.
bool PickFolder(const wstring& title, const wstring& initial, wstring& out) {
  ComPtr<IFileOpenDialog> dlg;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return false;
  DWORD opts = 0;
  dlg->GetOptions(&opts);
  dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
  dlg->SetTitle(title.c_str());
  if (!initial.empty() && IsDirWithin(initial).value_or(false)) {  // (a share that does not answer: not waited for)
    ComPtr<IShellItem> folder;
    if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr, IID_PPV_ARGS(&folder)))) dlg->SetFolder(folder.Get());
  }
  if (FAILED(dlg->Show(g_wb->hwnd))) return false;
  ComPtr<IShellItem> item;
  if (FAILED(dlg->GetResult(&item))) return false;
  PWSTR p = nullptr;
  if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) return false;
  out = p;
  CoTaskMemFree(p);
  return true;
}

wstring Norm(const wstring& p) { return NormPath(FullPath(Trim(p))); }
}  // namespace

// ---------------------------------------------------------------- entry points
namespace foldercmp {
void Compare(const wstring& leftIn, const wstring& rightIn) {
  FolderCompareView* v = g_wb ? g_wb->folderCmp : nullptr;
  if (!v) return;
  wstring left = Norm(leftIn), right = Norm(rightIn);
  if (IEq(left, right)) return g_wb->Notify(L"请选择两个不同的文件夹进行比较。", 1);
  if (v->Copying()) return g_wb->Notify(L"正在复制文件，请稍候再开始新的比较。", 1);
  // Both looked for in the background: a share that is slow or offline must not hold up the window (正在连接… in
  // the status bar, a click cancels). Only the newest request goes on.
  static uint64_t gen = 0, wait = 0;
  uint64_t my = ++gen;
  g_wb->EndWait(std::exchange(wait, 0));
  auto there = std::make_shared<std::atomic<bool>[]>(2);
  bool pending = RunSoon([left, right, there] {
    there[0] = IsDir(left);
    there[1] = IsDir(right);
  }, [left, right, there, my] {
    if (my != gen) return;  // replaced or cancelled
    g_wb->EndWait(std::exchange(wait, 0));
    FolderCompareView* v = g_wb->folderCmp;
    for (int i = 0; i < 2; i++)
      if (!there[i]) {
        const wstring& p = i ? right : left;
        return g_wb->Notify((IsNetworkPath(p) ? L"无法访问文件夹: " : L"文件夹不存在: ") + p, 2);
      }
    if (v->Copying()) return g_wb->Notify(L"正在复制文件，请稍候再开始新的比较。", 1);
    settings::Set(L"folderCompare", L"lastLeft", left);
    settings::Set(L"folderCompare", L"lastRight", right);
    g_wb->ShowSideView(SideView::FolderCompare, false, true);
    v->Start(left, right);
  }, [my] {
    if (my != gen) return;
    g_wb->EndWait(std::exchange(wait, 0));
    TellNoMemory(L"无法比较文件夹");
  });
  if (!pending) return;
  wstring slow = IsNetworkPath(right) && !IsNetworkPath(left) ? right : left;
  wait = g_wb->BeginWait(L"正在连接 " + (slow.size() <= 40 || PathName(slow).empty() ? slow : PathName(slow)) + L"…",
                         L"文件夹比较: 正在连接\n" + left + L"\n" + right + L"\n点击取消", [] {
                           gen++;  // (its answer is dropped)
                           wait = 0;
                         });
}

void PickAndCompare(const wstring& leftIn) {
  wstring left = leftIn;
  if (left.empty()) {
    wstring init = !g_wb->root.empty() ? g_wb->root : settings::Get(L"folderCompare", L"lastLeft");
    if (!PickFolder(L"比较文件夹 (1/2): 选择左侧文件夹", init, left)) return;
  }
  left = Norm(left);
  wstring last = settings::Get(L"folderCompare", L"lastRight");
  bool pre = !last.empty() && !IEq(last, left) && IsDirWithin(last).value_or(false);
  wstring right;
  if (!PickFolder(L"比较文件夹 (2/2): 选择要与“" + (PathName(left).empty() ? left : PathName(left)) + L"”比较的文件夹 (右侧)",
                  pre ? last : PathParent(left), right))
    return;
  Compare(left, right);
}

void Install() {
  cmds::Add(L"compare.folders", L"比较文件夹...", L"", [] { PickAndCompare(); });
  cmds::Add(L"view.folderCompare", L"显示文件夹比较", L"", [] { g_wb->ShowSideView(SideView::FolderCompare); });
  cmds::Add(L"compare.foldersRefresh", L"文件夹比较: 刷新", L"", [] { g_wb->folderCmp->Refresh(); },
            [] { return g_wb->folderCmp && g_wb->folderCmp->Active(); });
}

wstring Remote(const wstring& arg) {
  FolderCompareView* v = g_wb ? g_wb->folderCmp : nullptr;
  if (!v) return L"error: no view";
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  if (op == L"start") {  // start <left>|<right>[|opts: eol ws all content]: the options given are on, the others off
    auto p = Split(rest, L'|');
    if (p.size() < 2) return L"error: start <left>|<right>[|opts]";
    if (p.size() > 2) {
      wstring o = L" " + p[2] + L" ";
      const wchar_t* names[4] = {L"eol", L"ws", L"all", L"content"};
      for (int i = 0; i < 4; i++) v->Remote(L"opt", wstring(names[i]) + (o.find(L" " + wstring(names[i]) + L" ") != wstring::npos ? L" 1" : L" 0") + L" norescan");
    }
    Compare(Trim(p[0]), Trim(p[1]));
    return L"ok";
  }
  return v->Remote(op, rest);
}
}  // namespace foldercmp

// ---------------------------------------------------------------- view
FolderCompareView::FolderCompareView() = default;
FolderCompareView::~FolderCompareView() {
  *alive_ = false;
  if (prog_) prog_->cancel = true;
  for (auto& w : watch_) w.reset();
}

bool FolderCompareView::CreateView(HWND parent) {
  if (!Create(parent)) return false;
  opt_.eol = settings::GetBool(L"folderCompare", L"ignoreEol", false);
  opt_.ws = settings::GetBool(L"folderCompare", L"ignoreWhitespace", false);
  opt_.all = settings::GetBool(L"folderCompare", L"includeExcluded", false);
  opt_.content = settings::GetBool(L"folderCompare", L"alwaysContent", false);
  show_[kSame] = settings::GetBool(L"folderCompare", L"showSame", false);
  tree_ = settings::GetBool(L"folderCompare", L"tree", true);
  filter_ = std::make_unique<TextInput>();
  filter_->Create(hwnd, false, L"筛选 (路径中包含的文字)");
  filter_->Show(false);
  filter_->onChange = [this] {
    wstring t = Trim(filter_->Text());
    if (t == filterText_) return;
    bool relayout = t.empty() != filterText_.empty();
    filterText_ = t;
    if (relayout) Resized();
    wstring key = RowKey(sel_);
    BuildRows();
    sel_ = FindRowKey(key);
    if (sel_ < 0 && !rows_.empty() && !filterText_.empty()) sel_ = 0;
    scroll_ = 0;
    if (sel_ >= 0) EnsureVisible(sel_);
    Invalidate();
  };
  filter_->onKey = [this](UINT vk, unsigned mods) -> bool {
    if (mods & (MOD_CTRL_ | MOD_ALT_)) return false;
    switch (vk) {
      case VK_DOWN:
      case VK_TAB:
        if (!rows_.empty()) {
          if (sel_ < 0) sel_ = 0;
          EnsureVisible(sel_);
          Focus();
          Invalidate();
        }
        return true;
      case VK_RETURN:
        if (sel_ >= 0) Open(sel_, false);
        return true;
      case VK_ESCAPE:
        if (!filter_->Text().empty()) filter_->SetText(L"");
        else g_wb->FocusActiveEditor();
        return true;
    }
    return false;
  };
  filter_->onFocus = [this](bool) { Invalidate(); };
  return true;
}

void FolderCompareView::SaveOptions() {
  settings::SetBool(L"folderCompare", L"ignoreEol", opt_.eol);
  settings::SetBool(L"folderCompare", L"ignoreWhitespace", opt_.ws);
  settings::SetBool(L"folderCompare", L"includeExcluded", opt_.all);
  settings::SetBool(L"folderCompare", L"alwaysContent", opt_.content);
  settings::SetBool(L"folderCompare", L"showSame", show_[kSame]);
  settings::SetBool(L"folderCompare", L"tree", tree_);
}

float FolderCompareView::ListTop() const { return Active() ? kListTop : 35.f; }

void FolderCompareView::Resized() {
  if (!filter_) return;
  filter_->ApplyFont(dpi);
  filter_->Show(Active());
  float right = filterText_.empty() ? 12.f : 32.f;
  filter_->Move(Px(18), Px(kFilterY + 3), std::max(0, Px(W() - 18 - right - 4)), Px(22));
  ClampScroll();
}

void FolderCompareView::FocusList() {
  if (sel_ < 0 && !rows_.empty()) sel_ = 0;
  Focus();
  Invalidate();
}

LRESULT FolderCompareView::Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) {
  handled = false;
  if (msg == WM_CONTEXTMENU) {
    handled = true;
    ContextMenu(sel_);
  }
  return 0;
}

// ---------------------------------------------------------------- scanning
void FolderCompareView::Start(const wstring& left, const wstring& right) {
  if (copying_) return g_wb->Notify(L"正在复制文件，请稍候。", 1);
  bool same = IEq(left, left_) && IEq(right, right_);
  if (!same) {
    left_ = left, right_ = right;
    res_.reset();
    rows_.clear();
    collapsed_.clear();
    sel_ = -1, scroll_ = 0;
    filterText_.clear();
    if (filter_) filter_->SetText(L"");
  }
  Resized();
  quiet_ = false;
  autoDue_ = false;
  Watch();
  SyncActivity();
  Launch();
}

void FolderCompareView::Refresh() {
  if (!Active()) return;
  if (copying_) return g_wb->Notify(L"正在复制文件，请稍候。", 1);
  quiet_ = false;
  autoDue_ = false;
  Launch();
}

void FolderCompareView::Launch() {
  if (prog_) prog_->cancel = true;
  auto p = std::make_shared<Prog>();
  prog_ = p;
  uint64_t gen = ++gen_;
  scanning_ = true;
  scanStart_ = NowMs();
  dueSince_ = 0;  // (changes from now on are seen by this comparison, or come again)
  autoDue_ = false;
  if (!quiet_) note_.clear();  // (an automatic one keeps the last message, e.g. what was copied)
  SetTimer(hwnd, kTimerProgress, 120, nullptr);
  wstring l = left_, r = right_;
  Options o = opt_;
  auto alive = alive_;
  StartJob([this, p, gen, l, r, o, alive] {
    std::shared_ptr<Result> res;
    try {
      res = Scan(l, r, o, *p);
    } catch (...) {
      res = std::make_shared<Result>();
      res->left = l, res->right = r, res->opt = o;
      res->error = L"比较时出错 (内存不足?)";
    }
    RunOnUI([this, gen, res, alive] {
      if (*alive) Apply(gen, res);
    });
  }, [this, gen, alive, l, r, o] {
    auto res = std::make_shared<Result>();
    res->left = l, res->right = r, res->opt = o;
    res->error = L"无法比较: 内存不足";
    if (*alive) Apply(gen, res);
  });
  Invalidate();
}

void FolderCompareView::Apply(uint64_t gen, std::shared_ptr<Result> r) {
  if (gen != gen_) return;  // an older scan, or cancelled
  scanning_ = false;
  bool quiet = quiet_;
  quiet_ = false;
  prog_.reset();
  if (!copying_) KillTimer(hwnd, kTimerProgress);
  if (autoDue_) SetTimer(hwnd, kTimerAuto, 500, nullptr);  // (changes that came while it ran)
  if (r->cancelled) {
    if (!quiet) note_ = res_ ? L"已取消，显示的是上一次的结果。" : L"比较已取消。";
    Invalidate();
    return;
  }
  int old = sel_;
  wstring key = RowKey(sel_);
  bool first = !res_;
  // an automatic comparison keeps the message shown (what was copied...), unless it was the last one's error
  bool keepNote = quiet && r->error.empty() && !(res_ && !res_->error.empty() && note_ == res_->error);
  if (!keepNote) note_ = r->error;
  res_ = r;
  BuildRows();
  sel_ = FindRowKey(key);
  if (sel_ < 0 && old >= 0 && !first && !rows_.empty()) sel_ = std::min(old, (int)rows_.size() - 1);
  if (first) scroll_ = 0;
  ClampScroll();
  Invalidate();
}

void FolderCompareView::Cancel() {
  if (!scanning_) return;
  if (prog_) prog_->cancel = true;
  prog_.reset();
  gen_++;  // whatever it still delivers is dropped
  scanning_ = false;
  quiet_ = false;
  if (!copying_) KillTimer(hwnd, kTimerProgress);
  note_ = res_ ? L"已取消，显示的是上一次的结果。" : L"比较已取消。";
  Invalidate();
}

// ---------------------------------------------------------------- auto refresh
// (true: a side that was not watched, its folder missing or gone, is watched again: it is back)
bool FolderCompareView::Watch() {
  bool back = false, lost = false;
  for (int s = 0; s < 2; s++) {
    wstring want = Active() ? SideRoot(s == 1) : L"";
    bool dead = watch_[s] && !watch_[s]->Alive();  // (its folder went, or could not be opened)
    if (IEq(want, watched_[s]) && (want.empty() == !watch_[s]) && !dead) continue;
    bool again = dead && IEq(want, watched_[s]);
    watch_[s].reset();
    watched_[s] = want;
    if (want.empty()) continue;
    auto alive = alive_;
    watch_[s] = std::make_unique<FsWatcher>(want, [this, alive](std::vector<wstring> paths) {
      if (*alive) FsChanged(paths);
    });
    if (watch_[s]->Alive()) back = back || again;
    else lost = true;
  }
  // a folder that is missing (or was deleted while compared) is looked for again every few seconds: a build that
  // deletes and recreates its output folder is followed (not on network paths: opening one that is offline can block)
  bool poll = false;
  for (int s = 0; s < 2 && lost; s++) {
    const wstring& w = watched_[s];
    if (w.empty() || (watch_[s] && watch_[s]->Alive()) || w.rfind(L"\\\\", 0) == 0) continue;
    wchar_t drive[4] = {w[0], L':', L'\\', 0};
    if (w.size() >= 2 && w[1] == L':' && GetDriveTypeW(drive) != DRIVE_REMOTE) poll = true;
  }
  if (poll) SetTimer(hwnd, kTimerRewatch, 2000, nullptr);
  else KillTimer(hwnd, kTimerRewatch);
  if (!Active()) {
    autoDue_ = false;
    dueSince_ = 0;
    KillTimer(hwnd, kTimerAuto);
  }
  return back;
}

void FolderCompareView::FsChanged(const std::vector<wstring>& paths) {
  if (!Active()) return;
  bool relevant = false;
  for (const wstring& p : paths) {
    for (int s = 0; s < 2 && !relevant; s++) {
      const wstring& root = SideRoot(s == 1);
      if (!PathUnder(p, root)) continue;
      if (opt_.all || p.size() <= root.size() + 1) {
        relevant = true;  // (the root itself: the watcher lost track, or the folder went)
        break;
      }
      // a change inside a directory the comparison leaves out (.git, node_modules...) changes nothing shown
      bool skipped = false;
      size_t a = root.size() + 1;
      while (!skipped) {
        size_t b = p.find(L'\\', a);
        if (b == wstring::npos) break;  // (the last part is the changed item: a skipped directory itself counts)
        skipped = fileindex::IsSkippedDir(p.substr(a, b - a));
        a = b + 1;
      }
      relevant = !skipped;
    }
    if (relevant) break;
  }
  if (!relevant) return;
  autoDue_ = true;
  uint64_t now = NowMs();
  if (!dueSince_) dueSince_ = now;
  // debounced: the timer starts again with every change, but changes that keep coming refresh every ~2 s
  if (now - dueSince_ < 1500) SetTimer(hwnd, kTimerAuto, 500, nullptr);
}

void FolderCompareView::AutoRefresh() {
  KillTimer(hwnd, kTimerAuto);
  if (!autoDue_ || !Active()) return;
  if (copying_ || scanning_ || modal_ > 0) {  // later: when it is done (Apply, the copy's end, EndModal re-arm it)
    SetTimer(hwnd, kTimerAuto, 500, nullptr);
    return;
  }
  autoDue_ = false;
  quiet_ = true;
  autoRuns_++;
  Watch();  // (a folder that went is watched again if it is back, else looked for)
  Launch();
}

bool FolderCompareView::ScanShown() const { return scanning_ && (!quiet_ || NowMs() - scanStart_ >= 700); }

void FolderCompareView::CancelQuiet() {
  if (!scanning_ || !quiet_) return;
  if (prog_) prog_->cancel = true;
  prog_.reset();
  gen_++;
  scanning_ = false;
  quiet_ = false;
  autoDue_ = true;  // (compared again afterwards)
  SetTimer(hwnd, kTimerAuto, 500, nullptr);
  if (!copying_) KillTimer(hwnd, kTimerProgress);
}

// A menu or a dialog about the rows: an automatic comparison must not replace them under it.
void FolderCompareView::BeginModal() {
  modal_++;
  CancelQuiet();
}

void FolderCompareView::EndModal() {
  if (modal_ > 0) modal_--;
  if (!modal_ && autoDue_) SetTimer(hwnd, kTimerAuto, 500, nullptr);
}

void FolderCompareView::SyncActivity() {
  if (!g_wb || !g_wb->activity || g_wb->activity->folderCompare == Active()) return;
  g_wb->activity->folderCompare = Active();
  g_wb->activity->Invalidate();
}

void FolderCompareView::CloseCompare() {
  if (copying_) return g_wb->Notify(L"正在复制文件，请稍候。", 1);
  if (prog_) prog_->cancel = true;
  prog_.reset();
  gen_++;
  scanning_ = false;
  KillTimer(hwnd, kTimerProgress);
  left_.clear(), right_.clear();
  res_.reset();
  rows_.clear();
  collapsed_.clear();
  note_.clear();
  filterText_.clear();
  if (filter_) filter_->SetText(L"");
  sel_ = hover_ = -1, scroll_ = 0;
  Resized();
  Invalidate();
  quiet_ = false;
  Watch();
  SyncActivity();
  g_wb->ShowSideView(SideView::Explorer, false, false);
}

void FolderCompareView::Timer(UINT_PTR id) {
  if (id == kTimerAuto) return AutoRefresh();
  if (id == kTimerRewatch) {
    if (Watch()) {  // (the folder is there again: compared again)
      autoDue_ = true;
      SetTimer(hwnd, kTimerAuto, 300, nullptr);
    }
    return;
  }
  if (id != kTimerProgress) return;
  if (!scanning_ && !copying_) KillTimer(hwnd, id);
  Invalidate();
}

// ---------------------------------------------------------------- rows
void FolderCompareView::BuildRows() {
  rows_.clear();
  if (!res_) return;
  auto& E = res_->entries;
  wstring f = LowerKey(filterText_);
  auto visible = [&](const Entry& e) { return !e.rel.empty() && show_[e.kind] && (f.empty() || e.lower.find(f) != wstring::npos); };
  if (!tree_) {
    for (int i = 0; i < (int)E.size(); i++) {
      if (!visible(E[i])) continue;
      Row r;
      r.entry = i;
      r.label = PathName(E[i].rel);
      r.dir = E[i].rel.size() > r.label.size() ? E[i].rel.substr(0, E[i].rel.size() - r.label.size() - 1) : L"";
      r.key = E[i].lower;
      rows_.push_back(std::move(r));
    }
    return;
  }
  // a light tree in tree order: the folders along the current path on a stack
  struct TN {
    wstring name, key;
    std::vector<int> kids, files;
    int count = 0, kinds[4] = {};
  };
  std::vector<TN> nodes(1);
  std::vector<int> stack{0};
  std::vector<wstring> comps;  // lower-case names along the stack
  for (int idx : res_->tree) {
    const Entry& e = E[idx];
    if (!visible(e)) continue;
    auto lc = Split(e.lower, L'/');
    auto rc = Split(e.rel, L'\\');
    size_t nd = lc.size() - 1, common = 0;
    while (common < nd && common < comps.size() && comps[common] == lc[common]) common++;
    stack.resize(common + 1);
    comps.resize(common);
    size_t off = 0;
    for (size_t d = 0; d < common; d++) off += lc[d].size() + 1;
    for (size_t d = common; d < nd; d++) {
      off += lc[d].size();
      TN t;
      t.name = d < rc.size() ? rc[d] : lc[d];
      t.key = e.lower.substr(0, off);
      off++;
      nodes.push_back(std::move(t));
      int ni = (int)nodes.size() - 1;
      nodes[stack.back()].kids.push_back(ni);
      stack.push_back(ni);
      comps.push_back(lc[d]);
    }
    nodes[stack.back()].files.push_back(idx);
    for (int s : stack) nodes[s].count++, nodes[s].kinds[e.kind]++;
  }
  // flattened depth first (iteratively: trees can be deep); a chain of single folders is one row
  struct Frame {
    int node, depth;
    size_t kid = 0;
  };
  bool all = !filterText_.empty();  // filtering: everything open
  std::vector<Frame> st{{0, 0}};
  while (!st.empty()) {
    Frame& fr = st.back();
    TN& n = nodes[fr.node];
    if (fr.kid < n.kids.size()) {
      int cur = n.kids[fr.kid++];
      int depth = fr.depth;
      wstring label = nodes[cur].name;
      while (nodes[cur].kids.size() == 1 && nodes[cur].files.empty()) {
        cur = nodes[cur].kids[0];
        label += L"\\" + nodes[cur].name;
      }
      Row r;
      r.label = label;
      r.key = nodes[cur].key;
      r.depth = depth;
      r.count = nodes[cur].count;
      for (int k = 0; k < 4; k++) r.kinds[k] = nodes[cur].kinds[k];
      bool open = all || !collapsed_.count(r.key);
      rows_.push_back(std::move(r));
      if (open) st.push_back({cur, depth + 1});
      continue;
    }
    int depth = fr.depth;
    std::vector<int> files = n.files;
    st.pop_back();
    for (int fi : files) {
      Row r;
      r.entry = fi;
      r.label = PathName(E[fi].rel);
      r.key = E[fi].lower;
      r.depth = depth;
      rows_.push_back(std::move(r));
    }
  }
}

wstring FolderCompareView::RowKey(int row) const {
  if (row < 0 || row >= (int)rows_.size()) return L"";
  return (rows_[row].entry >= 0 ? L"f|" : L"d|") + rows_[row].key;
}

int FolderCompareView::FindRowKey(const wstring& key) const {
  if (key.empty()) return -1;
  for (int i = 0; i < (int)rows_.size(); i++)
    if (RowKey(i) == key) return i;
  return -1;
}

std::vector<int> FolderCompareView::EntriesOf(int row) const {
  std::vector<int> v;
  if (row < 0 || row >= (int)rows_.size() || !res_) return v;
  const Row& r = rows_[row];
  if (r.entry >= 0) return {r.entry};
  // a folder: the files shown below it (also those of collapsed folders)
  wstring prefix = r.key + L"/", f = LowerKey(filterText_);
  for (int i = 0; i < (int)res_->entries.size(); i++) {
    const Entry& e = res_->entries[i];
    if (e.rel.empty() || !show_[e.kind] || (!f.empty() && e.lower.find(f) == wstring::npos)) continue;
    if (e.lower.compare(0, prefix.size(), prefix) == 0) v.push_back(i);
  }
  return v;
}

void FolderCompareView::ClampScroll() {
  float maxS = std::max(0.f, rows_.size() * RowH() - (H() - ListTop()));
  scroll_ = std::clamp(scroll_, 0.f, maxS);
}

void FolderCompareView::EnsureVisible(int row) {
  if (row < 0) return;
  float y = row * RowH(), page = H() - ListTop();
  if (page <= 0) return;
  if (y < scroll_) scroll_ = y;
  else if (y + RowH() > scroll_ + page) scroll_ = y + RowH() - page;
  ClampScroll();
}

void FolderCompareView::Toggle(int row) {
  if (row < 0 || row >= (int)rows_.size() || rows_[row].entry >= 0 || !filterText_.empty()) return;
  wstring key = rows_[row].key;
  if (!collapsed_.erase(key)) collapsed_.insert(key);
  wstring sel = RowKey(sel_);
  BuildRows();
  sel_ = FindRowKey(sel);
  if (sel_ < 0) sel_ = std::min(row, (int)rows_.size() - 1);
  ClampScroll();
  Invalidate();
}

void FolderCompareView::RowActions(int row, std::vector<int>& acts) const {
  acts.clear();
  if (row < 0 || row >= (int)rows_.size() || !res_) return;
  const Row& r = rows_[row];
  int toRight = 0, toLeft = 0;
  if (r.entry >= 0) {
    Kind k = res_->entries[r.entry].kind;
    toRight = k == kOnlyLeft || k == kDiff, toLeft = k == kOnlyRight || k == kDiff;
  } else {
    toRight = r.kinds[kOnlyLeft] + r.kinds[kDiff], toLeft = r.kinds[kOnlyRight] + r.kinds[kDiff];
  }
  if (toRight) acts.push_back(0);
  if (toLeft) acts.push_back(1);
  if (r.entry >= 0) acts.push_back(2);
}

// ---------------------------------------------------------------- opening
void FolderCompareView::Open(int row, bool pin) {
  if (row < 0 || row >= (int)rows_.size() || !res_) return;
  const Row& r = rows_[row];
  if (r.entry < 0) return Toggle(row);
  const Entry& e = res_->entries[r.entry];
  if (e.kind == kOnlyLeft || e.kind == kOnlyRight) return OpenSide(r.entry, e.kind == kOnlyRight);
  wstring lp = Join(left_, e.rel), rp = Join(right_, e.rel);
  // why the two cannot be compared line by line (when the reading fails; looked at where it was read)
  auto failed = [rel = e.rel, kind = e.kind, lsize = e.lsize, rsize = e.rsize](bool gone) {
    if (gone) return g_wb->Notify(L"文件已不存在，请刷新比较: " + rel, 1);
    if (kind == kSame)
      return g_wb->Notify(Format(L"%s 两侧内容相同 (%s)。它不是文本文件或大于 64 MB，不打开差异视图。", rel.c_str(),
                                 FormatSize(lsize).c_str()));
    g_wb->Notify(Format(L"%s 不是文本文件 (或大于 64 MB)，无法逐行比较。左侧 %s，右侧 %s。", rel.c_str(),
                        FormatSize(lsize).c_str(), FormatSize(rsize).c_str()),
                 1);
  };
  // labels: each folder's name and the relative path (full paths when the two folders have the same name)
  wstring ln = PathName(left_), rn = PathName(right_);
  bool full = ln.empty() || rn.empty() || IEq(ln, rn);
  wstring ll = full ? lp : Join(ln, e.rel), rl = full ? rp : Join(rn, e.rel);
  wstring title = PathName(e.rel) + L" (左 ↔ 右)", key = L"foldercmp:" + Lower(lp) + L"|" + Lower(rp);
  if (IsImagePath(e.rel)) {
    imgcmp::Spec s;
    s.title = title, s.leftLabel = ll, s.rightLabel = rl, s.key = L"img:" + key;
    s.watch = {lp, rp};
    s.left = imgcmp::FileReader(lp), s.right = imgcmp::FileReader(rp);
    s.focus = pin, s.preview = !pin;
    return void(imgcmp::Open(std::move(s)));
  }
  auto reload = [lp, rp](string& a, string& b) {
    netio::TestDelay(IsNetworkPath(lp) ? lp : rp);
    return ReadText(lp, a) && ReadText(rp, b);
  };
  auto setUp = [lp, rp, reload](const DocPtr& d) {
    d->diffLeftPath = lp;
    d->tip = lp + L" ↔ " + rp;
    d->diffReload = reload;
    if (IsNetworkPath(lp) || IsNetworkPath(rp)) d->diffReloadOff = [reload]() -> Workbench::DiffRead { return reload; };
  };
  if (IsNetworkPath(lp) || IsNetworkPath(rp)) {  // read on a worker (a share may be slow): 正在读取… meanwhile
    auto gone = std::make_shared<std::atomic<bool>>(false);
    auto read = [lp, rp, gone](string& a, string& b) {
      netio::TestDelay(IsNetworkPath(lp) ? lp : rp);
      if (ReadText(lp, a) && ReadText(rp, b)) return true;
      *gone = !IsFile(lp) || !IsFile(rp);
      return false;
    };
    g_wb->OpenCompareSoon(title, ll, rl, key, rp, pin, !pin, read, setUp, [failed, gone] { failed(*gone); });
    return;
  }
  string l, rt;
  if (!ReadText(lp, l) || !ReadText(rp, rt)) return failed(!IsFile(lp) || !IsFile(rp));
  setUp(g_wb->OpenCompare(title, l, rt, ll, rl, key, rp, pin, !pin));
}

// (the files that differ, as the list shows them: of the binary ones only images can be compared)
bool FolderCompareView::NearDiff(const wstring& key, int dir, diffseq::Step& out) {
  if (!res_) return false;
  auto keyOf = [&](const Entry& e) { return L"foldercmp:" + Lower(Join(left_, e.rel)) + L"|" + Lower(Join(right_, e.rel)); };
  std::vector<int> items;
  int at = -1;
  for (auto& r : rows_) {
    if (r.entry < 0 || r.entry >= (int)res_->entries.size()) continue;
    const Entry& e = res_->entries[r.entry];
    if (e.kind != kDiff || (e.binary && !imgcmp::Comparable(e.rel)) || e.error) continue;
    if (keyOf(e) == key) at = (int)items.size();
    items.push_back(r.entry);
  }
  if (at < 0 || at + dir < 0 || at + dir >= (int)items.size()) return false;
  const Entry& e = res_->entries[items[at + dir]];
  out.name = PathName(e.rel), out.path = Join(right_, e.rel), out.key = keyOf(e);
  out.index = at + dir + 1, out.total = (int)items.size();
  out.open = [this, key = out.key] {  // (the list may have been made again meanwhile)
    for (int i = 0; i < (int)rows_.size(); i++)
      if (int k = rows_[i].entry; k >= 0 && res_ && L"foldercmp:" + Lower(Join(left_, res_->entries[k].rel)) + L"|" + Lower(Join(right_, res_->entries[k].rel)) == key)
        return Open(i, false);
  };
  return true;
}

void FolderCompareView::OpenSide(int entry, bool right) {
  if (!res_ || entry < 0 || entry >= (int)res_->entries.size()) return;
  wstring p = Join(right ? right_ : left_, res_->entries[entry].rel);
  // (a network path: looked at by OpenFile, on a worker)
  if (!IsNetworkPath(p) && !IsFile(p)) return g_wb->Notify(L"文件已不存在，请刷新比较: " + p, 1);
  g_wb->OpenFile(p);
}

// ---------------------------------------------------------------- copying
void FolderCompareView::CopyEntries(std::vector<int> entries, bool toRight, bool ask) {
  if (!res_ || !Active()) return;
  if (copying_) return g_wb->Notify(L"正在复制文件，请稍候。", 1);
  CancelQuiet();  // (an automatic comparison: again after the copy)
  if (scanning_) return g_wb->Notify(L"正在比较，请等比较完成后再复制。", 1);
  auto res = res_;
  struct Item {
    int idx;
    wstring rel, src, dst;
    bool over;
  };
  std::vector<Item> items;
  std::vector<wstring> dirty;
  wstring from = toRight ? left_ : right_, to = toRight ? right_ : left_;
  for (int i : entries) {
    if (i < 0 || i >= (int)res->entries.size()) continue;
    const Entry& e = res->entries[i];
    bool ok = !e.rel.empty() && (toRight ? (e.kind == kOnlyLeft || e.kind == kDiff) : (e.kind == kOnlyRight || e.kind == kDiff));
    if (!ok) continue;
    wstring dst = Join(to, e.rel);
    if (DocPtr d = g_wb->FindDoc(dst); d && d->dirty) {  // never written underneath unsaved changes
      dirty.push_back(e.rel);
      continue;
    }
    items.push_back({i, e.rel, Join(from, e.rel), dst, e.kind == kDiff});
  }
  const wchar_t* side = toRight ? L"右侧" : L"左侧";
  const wchar_t* other = toRight ? L"左侧" : L"右侧";
  if (items.empty()) {
    if (!dirty.empty())
      return g_wb->Notify(Format(L"%s 在编辑器中有未保存的更改，未复制。请先保存或放弃更改。", dirty[0].c_str()), 1);
    return g_wb->Notify(Format(L"没有需要复制到%s的文件。", side));
  }
  int over = 0;
  for (auto& it : items) over += it.over;
  if (ask) {
    wstring q;
    if (items.size() == 1)
      q = Format(L"把%s的 %s 复制到%s？\n\n", other, items[0].rel.c_str(), side) +
          (over ? Format(L"%s的这个文件会被覆盖。", side) : Format(L"会在%s新建这个文件。", side));
    else {
      q = Format(L"把%s的 %d 个文件复制到%s？\n", other, (int)items.size(), side);
      if ((int)items.size() > over) q += Format(L"\n新建 %d 个文件", (int)items.size() - over);
      if (over) q += Format(L"\n覆盖%s的 %d 个文件", side, over);
      q += L"\n";
      for (size_t i = 0; i < items.size() && i < 8; i++) q += L"\n" + items[i].rel;
      if (items.size() > 8) q += Format(L"\n... 以及另外 %d 个", (int)items.size() - 8);
    }
    if (over)  // (CopyOne: lhist::Keep, which needs local history on and a folder open, else the Recycle Bin)
      q += lhist::Enabled() && !g_wb->root.empty()
               ? L"\n\n被覆盖的内容会先保存到本地历史 (二进制或过大的文件移到回收站)，可以找回。"
               : L"\n\n被覆盖的文件会先移到回收站，可以找回。";
    if (!dirty.empty()) q += Format(L"\n\n%d 个文件在编辑器中有未保存的更改，将跳过。", (int)dirty.size());
    q += Format(L"\n\n%s文件夹: %s", side, to.c_str());
    BeginModal();
    int answer = g_wb->Ask(q, MB_OKCANCEL | (over ? MB_ICONWARNING : MB_ICONQUESTION));
    EndModal();
    if (answer != IDOK) return;
    // (the dialog ran a message loop: the comparison may have been refreshed or closed meanwhile)
    if (res_ != res || copying_ || scanning_ || !IEq(to, toRight ? right_ : left_))
      return g_wb->Notify(L"比较结果已更新，未复制。请重试。", 1);
  }
  copying_ = true;
  copyDone_ = 0;
  copyTotal_ = (int)items.size();
  copyProg_ = std::make_shared<std::atomic<int>>(0);
  SetTimer(hwnd, kTimerProgress, 120, nullptr);
  Invalidate();
  struct Out {
    int idx;
    Entry e;
    wstring rel, dst, err;
    bool kept = false, recycled = false;
  };
  auto alive = alive_;
  auto prog = copyProg_;
  wstring l = left_, r = right_;
  Options o = res->opt;
  std::vector<Entry> before;
  for (auto& it : items) before.push_back(res->entries[it.idx]);
  int skipped = (int)dirty.size();
  // every file's outcome has its place before anything is written: one not reached says so
  auto outs = std::make_shared<std::vector<Out>>();
  for (size_t i = 0; i < items.size(); i++) outs->push_back({items[i].idx, before[i], items[i].rel, items[i].dst, L"未复制 (内存不足)"});
  StartJob([items, outs, prog, l, r, o] {
    for (size_t i = 0; i < items.size(); i++) {
      Out& out = (*outs)[i];
      if (!job::Try([&] { out.err = CopyOne(items[i].src, items[i].dst, out.kept, out.recycled); }) && out.recycled)
        job::Try([&] { out.err += L"，原文件在回收站"; });
      job::Try([&] { out.e = Reclassify(l, r, out.e, o); });
      ++*prog;
    }
  }, [this, outsp = outs, alive, res, toRight, skipped] {
      auto& outs = *outsp;
      if (!*alive) return;
      copying_ = false;
      if (!scanning_) KillTimer(hwnd, kTimerProgress);
      int ok = 0, kept = 0, recycled = 0;
      std::vector<wstring> failed;
      for (auto& out : outs) {
        if (out.idx < (int)res->entries.size()) res->entries[out.idx] = out.e;
        if (!out.err.empty()) {
          failed.push_back(out.rel + L": " + out.err);
          continue;
        }
        ok++;
        kept += out.kept, recycled += out.recycled;
        if (DocPtr d = g_wb->FindDoc(out.dst); d && !d->dirty) g_wb->ReloadIfChanged(d.get());
        g_wb->RefreshCompares(&out.dst);  // an open diff of the file shows its new content
      }
      Count(*res);
      if (res == res_) {
        int old = sel_;
        wstring key = RowKey(sel_);
        BuildRows();
        sel_ = FindRowKey(key);
        if (sel_ < 0 && old >= 0 && !rows_.empty()) sel_ = std::min(old, (int)rows_.size() - 1);  // (gone: the next one)
        ClampScroll();
      }
      Invalidate();
      wstring msg = Format(L"已把 %d 个文件复制到%s。", ok, toRight ? L"右侧" : L"左侧");
      if (kept) msg += Format(L" 被覆盖的 %d 个文件已保存到本地历史。", kept);
      if (recycled) msg += Format(L" 被覆盖的 %d 个文件已移到回收站。", recycled);
      if (skipped) msg += Format(L" %d 个有未保存更改的文件已跳过。", skipped);
      if (!failed.empty()) {
        msg += Format(L"\n%d 个文件复制失败:", (int)failed.size());
        for (size_t i = 0; i < failed.size() && i < 8; i++) msg += L"\n" + failed[i];
        if (failed.size() > 8) msg += Format(L"\n... 以及另外 %d 个", (int)failed.size() - 8);
      }
      note_ = msg.substr(0, msg.find(L'\n'));
      g_wb->Notify(msg, failed.empty() ? 0 : 2);
  }, kNoMemDone);
}

// ---------------------------------------------------------------- options
void FolderCompareView::SetOption(int which, bool on) {
  bool* p = which == 0 ? &opt_.eol : which == 1 ? &opt_.ws : which == 2 ? &opt_.all : &opt_.content;
  if (*p == on) return;
  *p = on;
  SaveOptions();
  if (Active()) Refresh();
}

void FolderCompareView::SetKindShown(int k, bool on) {
  if (k < 0 || k > 3 || show_[k] == on) return;
  show_[k] = on;
  SaveOptions();
  wstring key = RowKey(sel_);
  BuildRows();
  sel_ = FindRowKey(key);
  ClampScroll();
  Invalidate();
}

void FolderCompareView::SetTree(bool on) {
  if (tree_ == on) return;
  tree_ = on;
  SaveOptions();
  wstring key = RowKey(sel_);
  BuildRows();
  sel_ = FindRowKey(key);
  if (sel_ >= 0) EnsureVisible(sel_);
  ClampScroll();
  Invalidate();
}

void FolderCompareView::Swap() {
  if (!Active()) return;
  if (copying_) return g_wb->Notify(L"正在复制文件，请稍候。", 1);
  CancelQuiet();
  std::swap(left_, right_);
  settings::Set(L"folderCompare", L"lastLeft", left_);
  settings::Set(L"folderCompare", L"lastRight", right_);
  std::swap(watch_[0], watch_[1]);
  std::swap(watched_[0], watched_[1]);
  Watch();  // (the same two folders: nothing changes)
  if (scanning_ || !res_) return quiet_ = false, Launch();
  // the result mirrored: no need to compare again
  auto r = std::make_shared<Result>(*res_);
  std::swap(r->left, r->right);
  for (auto& e : r->entries) {
    if (e.kind == kOnlyLeft) e.kind = kOnlyRight;
    else if (e.kind == kOnlyRight) e.kind = kOnlyLeft;
    std::swap(e.lsize, e.rsize);
    std::swap(e.ltime, e.rtime);
  }
  Count(*r);
  wstring key = RowKey(sel_);
  res_ = r;
  BuildRows();
  sel_ = FindRowKey(key);
  Invalidate();
}

// ---------------------------------------------------------------- painting
namespace {
struct Chip {
  float x, w;
  wstring text;
};
// the four kind toggles: as wide as the labels allow (letter + name, short name, letter)
void ChipLayout(const Result* r, float width, Chip out[4]) {
  auto* fs = gfx::Fmt(gfx::Role::UISmall);
  for (int variant = 0; variant < 3; variant++) {
    float x = 12, total = 0;
    for (int k = 0; k < 4; k++) {
      wstring n = FormatCount(r ? r->count[k] : 0);
      out[k].text = variant == 0 ? wstring(kKindName[k]) + L" " + n : variant == 1 ? wstring(kKindShort[k]) + L" " + n : n;
      out[k].w = gfx::TextWidth(out[k].text, fs) + 14 + 12;  // the letter, padding
      out[k].x = x;
      x += out[k].w + 6;
      total += out[k].w + 6;
    }
    if (total - 6 <= width - 24 || variant == 2) return;
  }
}
}  // namespace

void FolderCompareView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.sideBg);
  auto* fs = gfx::Fmt(gfx::Role::UISmall);
  auto* f = gfx::Fmt(gfx::Role::UI);
  bool focusIn = HasFocus() || (filter_ && GetFocus() == filter_->hwnd);
  // header: title and actions
  float actsX = Active() ? W() - 10 - kHeadActs * 24 : W() - 12;
  c.Text(L"文件夹比较", 20, 0, std::max(0.f, actsX - 24), 35, t.fgMuted, fs);
  if (Active()) {
    wchar_t icons[kHeadActs] = {kArrowSwap, ScanShown() ? kStop : ic::Refresh, tree_ ? ic::ListFlat : kListTree,
                                ic::Ellipsis, ic::Close};
    for (int i = 0; i < kHeadActs; i++) {
      float x = actsX + i * 24;
      bool en = !(copying_ && i != 2 && i != 3);
      if (hoverHead_ == i && en) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
      c.Icon(icons[i], x + 10, 17, en ? t.fg : t.fgDisabled);
    }
  }
  if (!wrap_) wrap_ = gfx::MakeFormat(gfx::UiFont(), 13, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
  if (!Active()) {
    float y = 44;
    const wchar_t* intro =
        L"比较两个文件夹中的文件：只在一侧有的、内容不同的，逐个查看差异，或复制到另一侧。\n\n"
        L"例如助手在项目副本或另一个 Git 工作树中做的修改、发布目录与构建输出、同一项目的两份检出。";
    float th = 120;
    ComPtr<IDWriteTextLayout> l;
    DWRITE_TEXT_METRICS tm{};
    if (SUCCEEDED(gfx::DW()->CreateTextLayout(intro, (UINT32)wcslen(intro), wrap_.Get(), std::max(1.f, W() - 40), 1000, &l)) &&
        SUCCEEDED(l->GetMetrics(&tm)))
      th = tm.height;
    c.Text(intro, 20, y, W() - 40, th + 4, t.fgMuted, wrap_.Get());
    float bw = std::min(220.f, W() - 40), by = pickY_ = y + th + 16;
    if (bw > 40) {
      c.FillRound(20, by, bw, 28, 3, hoverPick_ ? t.buttonHover : t.buttonBg);
      c.Text(L"选择要比较的文件夹...", 20, by, bw, 28, t.buttonFg, f, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    return;
  }
  // the two folders
  for (int s = 0; s < 2; s++) {
    float y = kPathY + s * 22;
    const wstring& p = s ? right_ : left_;
    if (hoverPath_ == s) c.Fill(0, y, W(), 22, t.hover);
    c.FillRound(18, y + 3, 18, 16, 3, Alpha(t.fgMuted, 0.22f));
    c.Text(s ? L"右" : L"左", 18, y + 3, 18, 16, t.fg, fs, DWRITE_TEXT_ALIGNMENT_CENTER);
    wstring name = PathName(p), parent = PathParent(p);
    if (name.empty()) name = p, parent.clear();
    float nx = 42, avail = W() - nx - 12;
    if (avail <= 0) continue;
    float nw = std::min(avail, gfx::TextWidth(name, f) + 1);
    c.Text(name, nx, y, nw, 22, t.fg, f);
    if (!parent.empty() && avail - nw > 24) c.Text(parent, nx + nw + 8, y, avail - nw - 8, 22, t.fgMuted, fs);
  }
  // filter box
  {
    float bx = 12, by = kFilterY, bw = W() - 24, bh = 28;
    c.Fill(bx, by, bw, bh, t.inputBg);
    c.Stroke(bx + 0.5f, by + 0.5f, bw - 1, bh - 1, filter_ && GetFocus() == filter_->hwnd ? t.focusBorder : t.inputBorder);
    if (!filterText_.empty()) {
      if (hoverClear_) c.FillRound(bx + bw - 24, by + 4, 20, 20, 3, t.hover);
      c.Icon(ic::Close, bx + bw - 14, by + bh / 2, t.fg, gfx::Role::IconSmall);
    }
  }
  // kind toggles
  Chip chips[4];
  ChipLayout(res_.get(), W(), chips);
  for (int k = 0; k < 4; k++) {
    float x = chips[k].x, w = chips[k].w, y = kChipY;
    if (x + w > W() - 4) break;
    D2D1_COLOR_F kc = KindColor(k);
    if (show_[k]) {
      c.FillRound(x, y, w, 22, 4, Alpha(k == kSame ? t.fgMuted : kc, hoverChip_ == k ? 0.28f : 0.16f));
      c.StrokeRound(x + 0.5f, y + 0.5f, w - 1, 21, 4, Alpha(k == kSame ? t.fgMuted : kc, 0.6f));
    } else {
      if (hoverChip_ == k) c.FillRound(x, y, w, 22, 4, t.hover);
      c.StrokeRound(x + 0.5f, y + 0.5f, w - 1, 21, 4, t.inputBorder);
    }
    c.Text(kKindLetter[k], x + 7, y, 10, 22, show_[k] ? kc : t.fgMuted, gfx::Fmt(gfx::Role::UIBold), DWRITE_TEXT_ALIGNMENT_CENTER);
    c.Text(chips[k].text, x + 19, y, w - 19 - 5, 22, show_[k] ? t.fg : t.fgMuted, fs);
  }
  // status line: progress, or a summary
  {
    float y = kStatusY;
    wstring s;
    D2D1_COLOR_F col = t.fgMuted;
    float frac = -1;
    bool cancel = false;
    if (copying_) {
      int done = copyProg_ ? copyProg_->load() : 0;
      s = Format(L"正在复制... %d / %d", done, copyTotal_);
      frac = copyTotal_ ? (float)done / copyTotal_ : 0;
    } else if (ScanShown() && prog_) {
      cancel = true;
      if (prog_->phase == 0) s = L"正在扫描... 已找到 " + FormatCount(prog_->files) + L" 个文件";
      else {
        int64_t n = prog_->toCompare, d = prog_->compared;
        s = L"正在比较... " + FormatCount(d) + L" / " + FormatCount(n);
        frac = n ? (float)d / n : 0;
      }
    } else if (!note_.empty()) {
      s = note_;
      if (res_ && !res_->error.empty() && note_ == res_->error) col = t.gitDeleted;
    } else if (res_) {
      int total = 0;
      for (int k = 0; k < 4; k++) total += res_->count[k];
      s = L"共 " + FormatCount(total) + L" 个文件";
      if (res_->opt.ws) s += L" · 忽略首尾空白";
      else if (res_->opt.eol) s += L" · 忽略行尾";
      if (res_->excluded) s += Format(L" · 已排除 %d 个目录", res_->excluded);
      if (res_->links) s += Format(L" · 未跟随 %d 个链接", res_->links);
      int errors = res_->unreadable;
      for (auto& e : res_->entries) errors += e.error;
      if (errors) s += Format(L" · %d 项无法读取", errors);
      if (res_->ms >= 500) s += Format(L" · 用时 %.1f 秒", res_->ms / 1000.0);
    }
    float cw = cancel ? gfx::TextWidth(L"取消", fs) + 8 : 0;
    status_ = s;
    statusCut_ = gfx::TextWidth(s, fs) > W() - 32 - cw;
    c.Text(s, 20, y, W() - 32 - cw, 20, col, fs);
    if (cancel) {
      c.Text(L"取消", W() - 12 - cw, y, cw, 20, hoverCancel_ ? t.fg : t.link, fs, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    if (ScanShown() || copying_) {
      c.Fill(0, kListTop - 3, W(), 2, Alpha(t.accent, 0.15f));
      if (frac >= 0) c.Fill(0, kListTop - 3, W() * std::clamp(frac, 0.f, 1.f), 2, t.accent);
      else {
        float span = W() * 0.3f, x = (float)fmod(NowMs() * 0.25, (double)W() + span) - span;
        c.Fill(std::max(0.f, x), kListTop - 3, std::min(x + span, W()) - std::max(0.f, x), 2, t.accent);
      }
    } else c.Fill(0, kListTop - 3, W(), 1, t.border);
  }
  float top = ListTop(), rh = RowH();
  if (rows_.empty()) {
    wstring msg;
    if (!res_) msg = ScanShown() ? L"" : note_.empty() ? L"" : L"点击右上角的刷新按钮重新比较。";
    else if (!res_->error.empty()) msg = L"";
    else if (res_->count[0] + res_->count[1] + res_->count[2] == 0)
      msg = Format(L"两侧的 %s 个文件内容相同%s。", FormatCount(res_->count[kSame]).c_str(),
                   res_->opt.ws ? L" (忽略行首和行尾的空白)" : res_->opt.eol ? L" (忽略行尾差异)" : L"");
    else if (!filterText_.empty()) msg = L"没有与筛选条件匹配的文件。";
    else msg = L"没有要显示的文件：点击上面的类别显示被隐藏的文件。";
    c.Text(msg, 20, top + 6, W() - 40, std::max(0.f, H() - top - 6), t.fgMuted, wrap_.Get());
    return;
  }
  ClampScroll();
  c.PushClip(0, top, W(), H() - top);
  int first = std::max(0, (int)(scroll_ / rh));
  std::vector<int> acts;
  for (int i = first; i < (int)rows_.size(); i++) {
    float y = top + i * rh - scroll_;
    if (y > H()) break;
    const Row& r = rows_[i];
    bool sel = i == sel_;
    if (sel) c.Fill(0, y, W(), rh, HasFocus() ? t.selected : t.selectedInactive);
    else if (i == hover_) c.Fill(0, y, W(), rh, t.hover);
    if (sel && HasFocus()) c.Stroke(0.5f, y + 0.5f, W() - 1, rh - 1, t.focusBorder);
    float x = 8 + r.depth * 12.f;
    if (tree_)
      for (int d = 0; d < r.depth; d++) c.Fill(8 + d * 12.f + 7, y, 1, rh, Alpha(t.fgMuted, hot_ ? 0.35f : 0.15f));
    // right side: the row's actions while hovered, else the letter (files) or the count (folders)
    float right = W() - 12;
    if (i == hover_ && !copying_) {
      RowActions(i, acts);
      float ax = W() - 12 - acts.size() * 24.f;
      for (size_t a = 0; a < acts.size(); a++) {
        float bx = ax + a * 24;
        if (hoverAct_ == (int)a) c.FillRound(bx, y, 22, rh, 4, t.hover);
        wchar_t g = acts[a] == 0 ? ic::ArrowRight : acts[a] == 1 ? kArrowLeft : ic::GoToFile;
        c.Icon(g, bx + 11, y + rh / 2, t.fg);
      }
      right = ax - 4;
    } else if (r.entry >= 0) {
      const Entry& e = res_->entries[r.entry];
      const wchar_t* letter = e.error ? L"!" : e.loose ? L"≈" : kKindLetter[e.kind];
      D2D1_COLOR_F lc = e.error ? t.gitConflict : KindColor(e.kind);
      c.Text(letter, W() - 26, y, 14, rh, lc, gfx::Fmt(gfx::Role::UIBold), DWRITE_TEXT_ALIGNMENT_CENTER);
      right = W() - 30;
    } else {
      wstring n = FormatCount(r.count);
      float w = gfx::TextWidth(n, fs);
      c.FillRound(W() - 14 - w - 10, y + 4, w + 10, rh - 8, (rh - 8) / 2, Alpha(t.fgMuted, 0.18f));
      c.Text(n, W() - 14 - w - 10, y, w + 10, rh, t.fgMuted, fs, DWRITE_TEXT_ALIGNMENT_CENTER);
      right = W() - 14 - w - 16;
    }
    float nx;
    D2D1_COLOR_F col = t.fg;
    if (r.entry < 0) {
      bool open = !filterText_.empty() || !collapsed_.count(r.key);
      c.Icon(open ? ic::ChevronDown : ic::ChevronRight, x + 7, y + rh / 2, t.fg, gfx::Role::IconSmall);
      nx = x + 18;
    } else {
      const Entry& e = res_->entries[r.entry];
      col = e.kind == kSame ? t.fg : KindColor(e.kind);
      nx = tree_ ? x + 18 : 20;
    }
    float avail = right - nx;
    if (avail <= 4) continue;
    float nw = std::min(avail, gfx::TextWidth(r.label, f) + 1);
    c.Text(r.label, nx, y, nw, rh, col, f);
    if (!tree_ && !r.dir.empty() && avail - nw > 24) c.Text(r.dir, nx + nw + 8, y, avail - nw - 8, rh, t.fgMuted, fs);
  }
  c.PopClip();
  vbar_.total = rows_.size() * rh;
  vbar_.page = H() - top;
  vbar_.pos = scroll_;
  vbar_.SetTrack(W() - 10, top, H() - top);
  vbar_.Paint(c);
  (void)focusIn;
}

// ---------------------------------------------------------------- mouse / keyboard
int FolderCompareView::HitRow(float y) const {
  if (!Active() || y < ListTop()) return -1;
  int i = (int)((y - ListTop() + scroll_) / RowH());
  return i >= 0 && i < (int)rows_.size() ? i : -1;
}

int FolderCompareView::HitHead(float x, float y) const {
  if (!Active() || y < 4 || y > 30) return -1;
  float x0 = W() - 10 - kHeadActs * 24;
  for (int i = 0; i < kHeadActs; i++)
    if (x >= x0 + i * 24 - 1 && x < x0 + i * 24 + 21) return i;
  return -1;
}

int FolderCompareView::HitChip(float x, float y) const {
  if (!Active() || y < kChipY || y >= kChipY + 22) return -1;
  Chip chips[4];
  ChipLayout(res_.get(), W(), chips);
  for (int k = 0; k < 4; k++)
    if (x >= chips[k].x && x < chips[k].x + chips[k].w && chips[k].x + chips[k].w <= W() - 4) return k;
  return -1;
}

int FolderCompareView::HitAction(int row, float x) const {
  if (row < 0 || copying_) return -1;
  std::vector<int> acts;
  RowActions(row, acts);
  float ax = W() - 12 - acts.size() * 24.f;
  if (x < ax || x >= W() - 12) return -1;
  int a = (int)((x - ax) / 24);
  return a >= 0 && a < (int)acts.size() ? a : -1;
}

void FolderCompareView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = (float)vbar_.pos;
      Invalidate();
    }
    return;
  }
  bool overBar = vbar_.Hit(x, y);
  if (overBar != vbar_.hot) {
    vbar_.hot = overBar;
    Invalidate();
  }
  int h = overBar ? -1 : HitRow(y), a = h >= 0 ? HitAction(h, x) : -1, hd = HitHead(x, y), ch = HitChip(x, y);
  int hp = Active() && y >= kPathY && y < kPathY + 44 ? (int)((y - kPathY) / 22) : -1;
  bool cancel = ScanShown() && y >= kStatusY && y < kStatusY + 20 && x >= W() - 60;
  bool clr = Active() && !filterText_.empty() && y >= kFilterY && y < kFilterY + 28 && x >= W() - 36 && x < W() - 12;
  bool pick = !Active() && y >= pickY_ && y < pickY_ + 28 && x >= 20 && x < 20 + std::min(220.f, W() - 40);
  bool st = Active() && !cancel && statusCut_ && y >= kStatusY && y < kStatusY + 20;
  if (h == hover_ && a == hoverAct_ && hd == hoverHead_ && ch == hoverChip_ && hp == hoverPath_ && cancel == hoverCancel_ &&
      clr == hoverClear_ && pick == hoverPick_ && st == hoverStatus_)
    return;
  hover_ = h, hoverAct_ = a, hoverHead_ = hd, hoverChip_ = ch, hoverPath_ = hp, hoverCancel_ = cancel, hoverClear_ = clr,
  hoverPick_ = pick, hoverStatus_ = st;
  Invalidate();
  if (hd >= 0) {
    const wchar_t* tips[kHeadActs] = {L"交换左右", ScanShown() ? L"停止比较" : L"刷新 (F5)",
                                      tree_ ? L"以列表形式查看" : L"以树形式查看", L"更多操作和选项...", L"关闭比较"};
    ShowTip(hwnd, tips[hd]);
  } else if (ch >= 0) {
    ShowTip(hwnd, Format(L"%s的文件: %s 个 — 点击%s", kKindName[ch], FormatCount(res_ ? res_->count[ch] : 0).c_str(),
                         show_[ch] ? L"隐藏" : L"显示"));
  } else if (hp >= 0) {
    ShowTip(hwnd, (hp ? L"右侧: " : L"左侧: ") + SideRoot(hp == 1) + L"\n右键: 在文件资源管理器中显示、复制路径");
  } else if (st) {
    ShowTip(hwnd, status_);
  } else if (clr) {
    ShowTip(hwnd, L"清除筛选");
  } else if (a >= 0) {
    std::vector<int> acts;
    RowActions(h, acts);
    bool folder = rows_[h].entry < 0;
    int act = acts[a];
    ShowTip(hwnd, act == 2 ? wstring(L"打开文件")
                  : act == 0 ? (folder ? L"把这个文件夹中仅在左侧和不同的文件复制到右侧..." : L"复制到右侧...")
                             : (folder ? L"把这个文件夹中仅在右侧和不同的文件复制到左侧..." : L"复制到左侧..."));
  } else if (h >= 0 && res_) {
    const Row& r = rows_[h];
    wstring tip;
    if (r.entry < 0) {
      tip = r.label + Format(L"\n%d 个文件", r.count);
      for (int k = 0; k < 4; k++)
        if (r.kinds[k]) tip += Format(L" · %s %d", kKindName[k], r.kinds[k]);
    } else {
      const Entry& e = res_->entries[r.entry];
      tip = e.rel + L"\n" + kKindName[e.kind];
      if (e.kind == kOnlyLeft) tip += L" · " + FormatSize(e.lsize) + L" · " + TimeText(e.ltime);
      else if (e.kind == kOnlyRight) tip += L" · " + FormatSize(e.rsize) + L" · " + TimeText(e.rtime);
      else {
        tip += L"\n左: " + FormatSize(e.lsize) + L" · " + TimeText(e.ltime);
        tip += L"\n右: " + FormatSize(e.rsize) + L" · " + TimeText(e.rtime);
      }
      if (e.error) tip += L"\n无法读取 (被占用或没有权限)，按不同处理";
      else if (e.loose) tip += res_->opt.ws ? L"\n只有行首、行尾的空白或换行符不同" : L"\n只有换行符 (CRLF / LF) 不同";
      else if (e.binary && e.kind == kDiff) tip += L"\n二进制文件";
    }
    ShowTip(hwnd, tip);
  } else HideTip();
}

void FolderCompareView::MouseLeave() {
  hover_ = hoverAct_ = hoverHead_ = hoverChip_ = hoverPath_ = -1;
  hoverCancel_ = hoverClear_ = hoverPick_ = hoverStatus_ = false;
  vbar_.hot = false;
  HideTip();
  Invalidate();
}

void FolderCompareView::Wheel(float n, bool, unsigned) {
  scroll_ -= n * RowH() * 3;
  ClampScroll();
  hover_ = -1;
  Invalidate();
}

void FolderCompareView::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  HideTip();
  if (vbar_.Down(x, y)) {
    scroll_ = (float)vbar_.pos;
    Capture(true);
    Invalidate();
    return;
  }
  if (!Active()) {
    Focus();
    if (b == 0 && y >= pickY_ && y < pickY_ + 28 && x >= 20 && x < 20 + std::min(220.f, W() - 40)) foldercmp::PickAndCompare();
    return;
  }
  int hd = HitHead(x, y);
  if (hd >= 0 && b == 0) {
    switch (hd) {
      case 0: return Swap();
      case 1: return ScanShown() ? Cancel() : Refresh();
      case 2: return SetTree(!tree_);
      case 3: return MoreMenu();
      case 4: return CloseCompare();
    }
  }
  if (y >= kPathY && y < kPathY + 44) {
    bool right = y >= kPathY + 22;
    if (b != 1) return;
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, L"在文件资源管理器中打开");
    AppendMenuW(m, MF_STRING, 2, L"复制路径");
    POINT p;
    GetCursorPos(&p);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
    DestroyMenu(m);
    wstring path = SideRoot(right);
    if (cmd == 1) ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    else if (cmd == 2) SetClipboardText(hwnd, path);
    return;
  }
  if (y >= kFilterY && y < kFilterY + 28) {
    if (!filterText_.empty() && x >= W() - 36 && x < W() - 12) filter_->SetText(L"");
    filter_->Focus();
    return;
  }
  if (int ch = HitChip(x, y); ch >= 0 && b == 0) return SetKindShown(ch, !show_[ch]);
  if (ScanShown() && b == 0 && y >= kStatusY && y < kStatusY + 20 && x >= W() - 60) return Cancel();
  Focus();
  int r = HitRow(y);
  if (r < 0) {
    if (b == 1) ContextMenu(-1);
    return;
  }
  sel_ = r;
  Invalidate();
  if (b == 1) return ContextMenu(r);
  if (b != 0) return;
  if (int a = HitAction(r, x); a >= 0) {
    std::vector<int> acts;
    RowActions(r, acts);
    if (acts[a] == 2) {
      const Entry& e = res_->entries[rows_[r].entry];
      return OpenSide(rows_[r].entry, e.kind == kOnlyRight);
    }
    return CopyEntries(EntriesOf(r), acts[a] == 0);
  }
  if (rows_[r].entry < 0) return Toggle(r);
  Open(r, dbl);
}

void FolderCompareView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  Capture(false);
}

bool FolderCompareView::KeyDown(UINT vk, unsigned mods) {
  if (!Active()) return false;
  int n = (int)rows_.size();
  auto go = [&](int to) {
    if (!n) return;
    sel_ = std::clamp(to, 0, n - 1);
    EnsureVisible(sel_);
    Invalidate();
  };
  int page = std::max(1, (int)((H() - ListTop()) / RowH()) - 1);
  switch (vk) {
    case VK_UP: go(sel_ < 0 ? 0 : sel_ - 1); return true;
    case VK_DOWN: go(sel_ + 1); return true;
    case VK_PRIOR: go(sel_ - page); return true;
    case VK_NEXT: go(sel_ + page); return true;
    case VK_HOME: go(0); return true;
    case VK_END: go(n - 1); return true;
    case VK_LEFT:
      if (sel_ >= 0 && sel_ < n) {
        const Row& r = rows_[sel_];
        if (r.entry < 0 && filterText_.empty() && !collapsed_.count(r.key)) Toggle(sel_);
        else
          for (int i = sel_ - 1; i >= 0; i--)
            if (rows_[i].depth < r.depth) {
              go(i);
              break;
            }
      }
      return true;
    case VK_RIGHT:
      if (sel_ >= 0 && sel_ < n && rows_[sel_].entry < 0 && collapsed_.count(rows_[sel_].key)) Toggle(sel_);
      return true;
    case VK_RETURN: if (sel_ >= 0) Open(sel_, true); return true;
    case VK_SPACE: if (sel_ >= 0) Open(sel_, false); return true;
    case VK_F5: Refresh(); return true;
    case VK_APPS: ContextMenu(sel_); return true;
    case VK_F10:
      if (mods & MOD_SHIFT_) {
        ContextMenu(sel_);
        return true;
      }
      return false;
    case VK_ESCAPE:
      if (ScanShown()) Cancel();
      else if (!filterText_.empty()) filter_->SetText(L"");
      else g_wb->FocusActiveEditor();
      return true;
  }
  if (vk == 'F' && (mods & MOD_CTRL_) && !(mods & MOD_ALT_)) {
    filter_->Focus();
    filter_->SelectAll();
    return true;
  }
  return false;
}

// ---------------------------------------------------------------- menus
namespace {
enum { kmOpen = 1, kmOpenLeft, kmOpenRight, kmToRight = 10, kmToLeft, kmRevealLeft = 20, kmRevealRight, kmCopyLeft,
       kmCopyRight, kmToggle = 30, kmRefresh = 40, kmAllToRight, kmAllToLeft };

// dirs: a folder row's folder exists on the left (1) / the right (2)
HMENU BuildMenu(const FolderCompareView::Row* r, const Entry* e, int toRight, int toLeft, bool collapsed, bool busy,
                int dirs) {
  HMENU m = CreatePopupMenu();
  UINT bf = busy ? MF_GRAYED : 0;
  if (e) {
    bool both = e->kind == kDiff || e->kind == kSame;
    AppendMenuW(m, MF_STRING, kmOpen, both ? L"查看差异" : L"打开文件");
    if (both) {
      AppendMenuW(m, MF_STRING, kmOpenLeft, L"打开左侧文件");
      AppendMenuW(m, MF_STRING, kmOpenRight, L"打开右侧文件");
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (toRight ? bf : MF_GRAYED), kmToRight, L"复制到右侧...");
    AppendMenuW(m, MF_STRING | (toLeft ? bf : MF_GRAYED), kmToLeft, L"复制到左侧...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (e->kind != kOnlyRight ? 0 : MF_GRAYED), kmRevealLeft, L"在文件资源管理器中显示左侧文件");
    AppendMenuW(m, MF_STRING | (e->kind != kOnlyLeft ? 0 : MF_GRAYED), kmRevealRight, L"在文件资源管理器中显示右侧文件");
    AppendMenuW(m, MF_STRING | (e->kind != kOnlyRight ? 0 : MF_GRAYED), kmCopyLeft, L"复制左侧路径");
    AppendMenuW(m, MF_STRING | (e->kind != kOnlyLeft ? 0 : MF_GRAYED), kmCopyRight, L"复制右侧路径");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  } else if (r) {
    AppendMenuW(m, MF_STRING, kmToggle, collapsed ? L"展开" : L"折叠");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (toRight ? bf : MF_GRAYED), kmToRight,
                toRight ? Format(L"把 %d 个文件复制到右侧...", toRight).c_str() : L"复制到右侧...");
    AppendMenuW(m, MF_STRING | (toLeft ? bf : MF_GRAYED), kmToLeft,
                toLeft ? Format(L"把 %d 个文件复制到左侧...", toLeft).c_str() : L"复制到左侧...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    UINT lf = dirs & 1 ? 0 : MF_GRAYED, rf = dirs & 2 ? 0 : MF_GRAYED;
    AppendMenuW(m, MF_STRING | lf, kmRevealLeft, L"在文件资源管理器中显示左侧文件夹");
    AppendMenuW(m, MF_STRING | rf, kmRevealRight, L"在文件资源管理器中显示右侧文件夹");
    AppendMenuW(m, MF_STRING | lf, kmCopyLeft, L"复制左侧路径");
    AppendMenuW(m, MF_STRING | rf, kmCopyRight, L"复制右侧路径");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  } else {
    AppendMenuW(m, MF_STRING | (toRight ? bf : MF_GRAYED), kmAllToRight,
                Format(L"把显示的 %d 个文件复制到右侧...", toRight).c_str());
    AppendMenuW(m, MF_STRING | (toLeft ? bf : MF_GRAYED), kmAllToLeft,
                Format(L"把显示的 %d 个文件复制到左侧...", toLeft).c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(m, MF_STRING | bf, kmRefresh, L"刷新\tF5");
  return m;
}

wstring MenuDump(HMENU m) {
  wstring s;
  int n = GetMenuItemCount(m);
  for (int i = 0; i < n; i++) {
    MENUITEMINFOW mi{sizeof mi};
    wchar_t buf[256] = {};
    mi.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_STRING;
    mi.dwTypeData = buf;
    mi.cch = 255;
    if (!GetMenuItemInfoW(m, i, TRUE, &mi)) continue;
    if (mi.fType & MFT_SEPARATOR) s += L"--\n";
    else s += Format(L"%u %s%s\n", mi.wID, buf, (mi.fState & MFS_GRAYED) ? L" [grayed]" : L"");
  }
  return s;
}
}  // namespace

void FolderCompareView::ContextMenu(int row) {
  if (!Active() || !res_) return;
  BeginModal();  // (the rows stay as they are while the menu is open)
  struct Done {
    FolderCompareView* v;
    ~Done() { v->EndModal(); }
  } done{this};
  bool hasRow = row >= 0 && row < (int)rows_.size();
  const Row* r = hasRow ? &rows_[row] : nullptr;
  const Entry* e = r && r->entry >= 0 ? &res_->entries[r->entry] : nullptr;
  std::vector<int> ents = hasRow ? EntriesOf(row) : std::vector<int>{};
  if (!hasRow) {  // the empty area: everything shown
    wstring f = LowerKey(filterText_);
    for (int i = 0; i < (int)res_->entries.size(); i++) {
      const Entry& x = res_->entries[i];
      if (!x.rel.empty() && show_[x.kind] && (f.empty() || x.lower.find(f) != wstring::npos)) ents.push_back(i);
    }
  }
  int toRight = 0, toLeft = 0;
  for (int i : ents) {
    Kind k = res_->entries[i].kind;
    toRight += k == kOnlyLeft || k == kDiff;
    toLeft += k == kOnlyRight || k == kDiff;
  }
  wstring key = RowKey(row);
  wstring rel = e ? e->rel : r ? r->key : L"";
  if (r && !e) {  // a folder's path with its own case: from a file below it
    if (!ents.empty()) rel = res_->entries[ents[0]].rel.substr(0, r->key.size());
    else std::replace(rel.begin(), rel.end(), L'/', L'\\');
  }
  bool collapsed = r && collapsed_.count(r->key);
  int dirs = r && !e ? (IsDir(Ext(Join(left_, rel))) ? 1 : 0) | (IsDir(Ext(Join(right_, rel))) ? 2 : 0) : 3;
  HMENU m = BuildMenu(r, e, toRight, toLeft, collapsed, copying_ || scanning_, dirs);
  POINT p;
  if (hasRow && GetFocus() == hwnd && !(GetKeyState(VK_RBUTTON) & 0x8000) && CurrentMods() == 0 && !Captured()) {
    p = {Px(24), Px(ListTop() + (row + 1) * RowH() - scroll_)};
    ClientToScreen(hwnd, &p);
  } else GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (!cmd) return;
  // the rows may have been rebuilt while the menu was open: act on the same item
  if (hasRow) {
    row = FindRowKey(key);
    if (row < 0 && cmd != kmCopyLeft && cmd != kmCopyRight && cmd != kmRevealLeft && cmd != kmRevealRight) return;
  }
  wstring lp = Join(left_, rel), rp = Join(right_, rel);
  switch (cmd) {
    case kmOpen: Open(row, true); break;
    case kmOpenLeft: OpenSide(rows_[row].entry, false); break;
    case kmOpenRight: OpenSide(rows_[row].entry, true); break;
    case kmToRight: CopyEntries(EntriesOf(row), true); break;
    case kmToLeft: CopyEntries(EntriesOf(row), false); break;
    case kmAllToRight: CopyEntries(ents, true); break;
    case kmAllToLeft: CopyEntries(ents, false); break;
    case kmRevealLeft:
    case kmRevealRight: {
      wstring p2 = cmd == kmRevealLeft ? lp : rp;
      if (GetFileAttributesW(Ext(p2).c_str()) == INVALID_FILE_ATTRIBUTES) g_wb->Notify(L"已不存在: " + p2, 1);
      else RevealInExplorer(p2);
      break;
    }
    case kmCopyLeft: SetClipboardText(hwnd, lp); break;
    case kmCopyRight: SetClipboardText(hwnd, rp); break;
    case kmToggle: Toggle(row); break;
    case kmRefresh: Refresh(); break;
  }
}

void FolderCompareView::MoreMenu() {
  HMENU m = CreatePopupMenu();
  auto check = [](bool on) { return on ? MF_CHECKED : 0u; };
  UINT bf = copying_ ? MF_GRAYED : 0;
  AppendMenuW(m, MF_STRING | bf, 1, L"比较其他文件夹...");
  AppendMenuW(m, MF_STRING | bf, 2, L"交换左右");
  AppendMenuW(m, MF_STRING | bf, 3, L"刷新\tF5");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  for (int k = 0; k < 4; k++)
    AppendMenuW(m, MF_STRING | check(show_[k]), 10 + k, Format(L"显示%s的文件", kKindName[k]).c_str());
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | bf | check(opt_.eol), 20, L"忽略行尾差异 (CRLF / LF)");
  AppendMenuW(m, MF_STRING | bf | check(opt_.ws), 21, L"忽略行首和行尾的空白");
  AppendMenuW(m, MF_STRING | bf | check(opt_.content), 23, L"始终比较内容 (不依据大小和修改时间)");
  AppendMenuW(m, MF_STRING | bf | check(opt_.all), 22, L"包含 .git、node_modules 等目录");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | check(!tree_), 30, L"以列表形式查看");
  AppendMenuW(m, MF_STRING | check(tree_), 31, L"以树形式查看");
  if (tree_) {
    AppendMenuW(m, MF_STRING, 32, L"全部折叠");
    AppendMenuW(m, MF_STRING, 33, L"全部展开");
  }
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | bf, 40, L"关闭比较");
  POINT p{Px(W() - 10), Px(30)};
  ClientToScreen(hwnd, &p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTALIGN, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  switch (cmd) {
    case 1: foldercmp::PickAndCompare(); break;
    case 2: Swap(); break;
    case 3: Refresh(); break;
    case 10: case 11: case 12: case 13: SetKindShown(cmd - 10, !show_[cmd - 10]); break;
    case 20: SetOption(0, !opt_.eol); break;
    case 21: SetOption(1, !opt_.ws); break;
    case 22: SetOption(2, !opt_.all); break;
    case 23: SetOption(3, !opt_.content); break;
    case 30: SetTree(false); break;
    case 31: SetTree(true); break;
    case 32:
    case 33: {
      if (cmd == 33) collapsed_.clear();
      else
        for (auto& r : rows_)
          if (r.entry < 0) collapsed_.insert(r.key);
      if (cmd == 32) {  // also the folders not shown now (inside collapsed ones)
        std::vector<int> all = EntriesOf(-1);
        if (res_)
          for (auto& e : res_->entries) {
            for (size_t s = e.lower.find(L'/'); s != wstring::npos; s = e.lower.find(L'/', s + 1)) collapsed_.insert(e.lower.substr(0, s));
          }
      }
      BuildRows();
      sel_ = std::min(sel_, (int)rows_.size() - 1);
      scroll_ = 0;
      Invalidate();
      break;
    }
    case 40: CloseCompare(); break;
  }
}

// ---------------------------------------------------------------- test hook
wstring FolderCompareView::StateText() {
  wstring s = Format(L"active=%d scanning=%d copying=%d", (int)Active(), (int)scanning_, (int)copying_);
  if (scanning_ && prog_)
    s += Format(L" phase=%d found=%lld compared=%lld/%lld", prog_->phase.load(), (long long)prog_->files.load(),
                (long long)prog_->compared.load(), (long long)prog_->toCompare.load());
  s += L"\nleft=" + left_ + L"\nright=" + right_;
  if (res_)
    s += Format(L"\nonlyLeft=%d onlyRight=%d different=%d same=%d links=%d excluded=%d unreadable=%d ms=%d error=%s",
                res_->count[0], res_->count[1], res_->count[2], res_->count[3], res_->links, res_->excluded,
                res_->unreadable, res_->ms, res_->error.c_str());
  s += Format(L"\nrows=%d sel=%d tree=%d show=%d%d%d%d opt=eol:%d,ws:%d,all:%d,content:%d filter=%s", (int)rows_.size(), sel_,
              (int)tree_, show_[0], show_[1], show_[2], show_[3], opt_.eol, opt_.ws, opt_.all, opt_.content, filterText_.c_str());
  s += Format(L"\nwatch=%d%d autoRuns=%d autoDue=%d quiet=%d modal=%d", (int)!!watch_[0], (int)!!watch_[1], autoRuns_,
              (int)autoDue_, (int)quiet_, modal_);
  s += L"\nnote=" + note_;
  return s;
}

wstring FolderCompareView::ListText() {
  wstring s;
  for (int i = 0; i < (int)rows_.size(); i++) {
    const Row& r = rows_[i];
    if (r.entry >= 0) {
      const Entry& e = res_->entries[r.entry];
      s += Format(L"%d\t%s%s%s\t%d\t%s\t%s\n", i, kKindLetter[e.kind], e.loose ? L"~" : L"", e.error ? L"!" : L"",
                  r.depth, r.label.c_str(), e.rel.c_str());
    } else s += Format(L"%d\tD\t%d\t%s\t%d\n", i, r.depth, r.label.c_str(), r.count);
  }
  return s.empty() ? L"(none)" : s;
}

wstring FolderCompareView::MenuText(int row) {
  if (!res_) return L"error: no result";
  bool hasRow = row >= 0 && row < (int)rows_.size();
  const Row* r = hasRow ? &rows_[row] : nullptr;
  const Entry* e = r && r->entry >= 0 ? &res_->entries[r->entry] : nullptr;
  std::vector<int> ents = EntriesOf(row);
  int toRight = 0, toLeft = 0;
  for (int i : ents) {
    Kind k = res_->entries[i].kind;
    toRight += k == kOnlyLeft || k == kDiff;
    toLeft += k == kOnlyRight || k == kDiff;
  }
  int dirs = 3;
  if (r && !e && !ents.empty()) {
    wstring rel = res_->entries[ents[0]].rel.substr(0, r->key.size());
    dirs = (IsDir(Ext(Join(left_, rel))) ? 1 : 0) | (IsDir(Ext(Join(right_, rel))) ? 2 : 0);
  }
  HMENU m = BuildMenu(r, e, toRight, toLeft, r && collapsed_.count(r->key), copying_ || ScanShown(), dirs);
  wstring s = MenuDump(m);
  DestroyMenu(m);
  return s;
}

wstring FolderCompareView::Remote(const wstring& op, const wstring& arg) {
  int n = _wtoi(arg.c_str());
  if (op == L"state") return StateText();
  if (op == L"list") return ListText();
  if (op == L"cancel") return Cancel(), L"ok";
  if (op == L"refresh") return Refresh(), L"ok";
  if (op == L"close") return CloseCompare(), L"ok";
  if (op == L"watch")
    return Format(L"left=%d %s\nright=%d %s\nautoRuns=%d autoDue=%d quiet=%d scanning=%d", (int)(watch_[0] && watch_[0]->Alive()), watched_[0].c_str(),
                  (int)(watch_[1] && watch_[1]->Alive()), watched_[1].c_str(), autoRuns_, (int)autoDue_, (int)quiet_, (int)scanning_);
  if (op == L"swap") return Swap(), L"ok";
  if (op == L"filter") {
    filter_->SetText(arg == L"-" ? L"" : arg);
    return L"ok";
  }
  if (op == L"tree") return SetTree(arg == L"1"), L"ok";
  if (op == L"kind") return SetKindShown(n, arg.size() > 2 && arg.back() == L'1'), L"ok";
  if (op == L"opt") {  // opt eol|ws|all|content 0|1 [norescan]
    auto p = Split(arg, L' ');
    if (p.size() < 2) return L"error: opt <name> 0|1";
    int which = p[0] == L"eol" ? 0 : p[0] == L"ws" ? 1 : p[0] == L"all" ? 2 : p[0] == L"content" ? 3 : -1;
    if (which < 0) return L"error: unknown option";
    bool on = p[1] == L"1";
    if (p.size() > 2) {  // set without comparing again (start sets the options first)
      bool* o = which == 0 ? &opt_.eol : which == 1 ? &opt_.ws : which == 2 ? &opt_.all : &opt_.content;
      *o = on;
      SaveOptions();
    } else SetOption(which, on);
    return L"ok";
  }
  if (op == L"select") {
    sel_ = n < (int)rows_.size() ? n : -1;
    EnsureVisible(sel_);
    Invalidate();
    return L"ok";
  }
  if (n < 0 || n >= (int)rows_.size()) return L"error: no row " + arg;
  if (op == L"open") return sel_ = n, Open(n, arg.find(L"pin") != wstring::npos), L"ok";
  if (op == L"toggle") return Toggle(n), L"ok";
  if (op == L"menu") return MenuText(n);
  if (op == L"copy") {  // copy <n> left|right [yes]: to that side; yes skips the confirmation
    bool toRight = arg.find(L"right") != wstring::npos;
    if (!toRight && arg.find(L"left") == wstring::npos) return L"error: copy <n> left|right";
    sel_ = n;
    CopyEntries(EntriesOf(n), toRight, arg.find(L"yes") == wstring::npos);
    return L"ok";
  }
  return L"error: foldercmp start|state|list|open|copy|refresh|cancel|filter|opt|kind|tree|swap|toggle|menu|select|close|watch";
}
