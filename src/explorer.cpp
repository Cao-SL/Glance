#include "explorer.h"

#include <shlwapi.h>
#include <shobjidl.h>

#include "editor.h"
#include "files.h"
#include "foldercmp.h"
#include "localhistory.h"
#include "netio.h"
#include "notes.h"
#include "scm.h"
#include "settings.h"
#include "chrome.h"
#include "context.h"
#include "textio.h"
#include "workbench.h"

ExplorerView::ExplorerView() = default;
ExplorerView::~ExplorerView() = default;

static void FileIcon(const wstring& name, wchar_t& icon, D2D1_COLOR_F& col) {
  wstring e = PathExt(name);
  struct M {
    const wchar_t* exts;
    wchar_t icon;
    uint32_t color;
  };
  static const M map[] = {
      {L"c h cc cpp cxx hpp hh hxx inl ipp", ic::FileCode, 0x519ABA},
      {L"cs", ic::FileCode, 0x68217A},
      {L"js mjs cjs jsx", ic::FileCode, 0xCBCB41},
      {L"ts tsx mts", ic::FileCode, 0x3178C6},
      {L"py pyw pyi", ic::FileCode, 0x3572A5},
      {L"rs", ic::FileCode, 0xDEA584},
      {L"go", ic::FileCode, 0x00ADD8},
      {L"java kt kts scala", ic::FileCode, 0xB07219},
      {L"rb php lua pl swift dart r", ic::FileCode, 0xA074C4},
      {L"html htm xml xaml svg vue", ic::Code, 0xE37933},
      {L"css scss less sass", ic::Color, 0x519ABA},
      {L"json jsonc json5", ic::Json, 0xCBCB41},
      {L"md markdown mdx rst", ic::Markdown, 0x519ABA},
      {L"txt log", ic::Text, 0x8B8B8B},
      {L"sh bash zsh ps1 psm1 bat cmd", ic::Terminal, 0x89E051},
      {L"yml yaml toml ini cfg conf properties env editorconfig", ic::Gear, 0x8B8B8B},
      {L"png jpg jpeg gif bmp ico webp tif tiff", ic::FileMedia, 0xA074C4},
      {L"zip 7z rar gz tgz xz bz2 tar", ic::FileZip, 0xAFB42B},
      {L"pdf", ic::FilePdf, 0xE34C26},
      {L"exe dll lib obj o so a pdb bin dat", ic::FileBinary, 0x8B8B8B},
      {L"sql db sqlite", ic::Database, 0xDAD8D8},
  };
  for (auto& m : map) {
    for (auto& x : Split(m.exts, L' ')) {
      if (x == e) {
        icon = m.icon;
        col = Hex(m.color);
        return;
      }
    }
  }
  wstring ln = Lower(name);
  if (ln == L"cmakelists.txt" || ln == L"makefile" || ln == L"dockerfile" || ln == L".gitignore" || ln == L".gitattributes") {
    icon = ic::Gear;
    col = Hex(0x8B8B8B);
    return;
  }
  icon = ic::File;
  col = g_theme.fgMuted;
}

// ---------------------------------------------------------------- helpers (file operations, clipboard)
namespace {
constexpr UINT_PTR kTimerExpand = 0x4E01, kTimerScroll = 0x4E02;
constexpr UINT kExpandDelayMs = 750, kScrollTickMs = 30;
// context menu commands
enum MenuCmd {
  kNewFile = 1, kNewFolder, kRevealOs, kTerminal, kCopyPath, kCopyRelPath, kRename, kDelete, kOpen = 10, kOpenRight,
  kCopyRef, kSendRef, kCut = 20, kCopy, kPaste, kDuplicate, kCompareSelect = 30, kCompareWith, kCompareTwo,
  kCompareDirs, kCompareDirWith, kCompareDirPick,
  kCopyMarkdown = 40, kCopyTree, kLocalHistory = 50, kDeletedHere
};

bool Exists(const wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool OpenClip(HWND owner) {
  // another process may hold the clipboard for a moment
  for (int i = 0; i < 10; i++) {
    if (OpenClipboard(owner)) return true;
    Sleep(15);
  }
  return false;
}

UINT DropEffectFormat() {
  static UINT f = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
  return f;
}

// The format Windows Explorer uses: a file list (CF_HDROP) plus "Preferred DropEffect" telling copy from cut.
bool SetFileClipboard(HWND owner, const std::vector<wstring>& paths, bool cut) {
  size_t chars = 1;
  for (auto& p : paths) chars += p.size() + 1;
  HGLOBAL drop = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + chars * sizeof(wchar_t));
  HGLOBAL eff = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
  if (!drop || !eff) {
    if (drop) GlobalFree(drop);
    if (eff) GlobalFree(eff);
    return false;
  }
  auto* df = (DROPFILES*)GlobalLock(drop);
  df->pFiles = sizeof(DROPFILES);
  df->fWide = TRUE;
  wchar_t* w = (wchar_t*)(df + 1);
  for (auto& p : paths) {
    memcpy(w, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
    w += p.size() + 1;
  }
  GlobalUnlock(drop);
  *(DWORD*)GlobalLock(eff) = cut ? DROPEFFECT_MOVE : (DROPEFFECT_COPY | DROPEFFECT_LINK);
  GlobalUnlock(eff);
  if (!OpenClip(owner)) {
    GlobalFree(drop);
    GlobalFree(eff);
    return false;
  }
  EmptyClipboard();
  bool ok = SetClipboardData(CF_HDROP, drop) != nullptr;
  if (!ok) GlobalFree(drop);
  if (!SetClipboardData(DropEffectFormat(), eff)) GlobalFree(eff);
  CloseClipboard();
  return ok;
}

std::vector<wstring> DropList(HDROP drop) {
  std::vector<wstring> files;
  UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
  for (UINT i = 0; i < n; i++) {
    UINT len = DragQueryFileW(drop, i, nullptr, 0);
    if (!len) continue;
    wstring s(len, L'\0');
    if (DragQueryFileW(drop, i, s.data(), len + 1)) files.push_back(s);
  }
  return files;
}

bool GetFileClipboard(HWND owner, std::vector<wstring>& paths, bool& cut) {
  paths.clear();
  cut = false;
  if (!IsClipboardFormatAvailable(CF_HDROP) || !OpenClip(owner)) return false;
  if (HANDLE h = GetClipboardData(CF_HDROP)) paths = DropList((HDROP)h);
  if (HANDLE h = GetClipboardData(DropEffectFormat())) {
    if (auto* e = (DWORD*)GlobalLock(h)) {
      cut = (*e & DROPEFFECT_MOVE) && !(*e & DROPEFFECT_COPY);
      GlobalUnlock(h);
    }
  }
  CloseClipboard();
  return !paths.empty();
}

// Empties the clipboard if nobody changed it since `seq` (after a cut was pasted or cancelled, like Explorer does).
void ClearClipboardIf(HWND owner, DWORD seq) {
  if (!seq || GetClipboardSequenceNumber() != seq || !OpenClip(owner)) return;
  EmptyClipboard();
  CloseClipboard();
}

// Drops duplicates and items inside another listed folder, so a folder and its child are processed once.
std::vector<wstring> TopLevel(const std::vector<wstring>& v) {
  std::unordered_set<wstring> all, seen;
  for (auto& p : v) all.insert(Lower(p));
  std::vector<wstring> out;
  for (auto& p : v) {
    if (!seen.insert(Lower(p)).second) continue;
    bool nested = false;
    for (wstring q = PathParent(p), prev = p; !q.empty() && q.size() < prev.size(); prev = q, q = PathParent(q))
      if (all.count(Lower(q))) {
        nested = true;
        break;
      }
    if (!nested) out.push_back(p);
  }
  return out;
}

// VS Code style name for a copy in the same folder: "a.txt" -> "a copy.txt" -> "a copy 2.txt" ...
wstring CopyName(const wstring& dir, const wstring& name, bool isDir, std::unordered_set<wstring>& reserved) {
  wstring base = name, ext;
  size_t dot = name.rfind(L'.');
  if (!isDir && dot != wstring::npos && dot > 0) base = name.substr(0, dot), ext = name.substr(dot);
  int n = 0;
  static const wstring kCopy = L" copy";
  if (base.size() > kCopy.size() && base.compare(base.size() - kCopy.size(), kCopy.size(), kCopy) == 0) {
    base.resize(base.size() - kCopy.size());
    n = 1;
  } else {
    size_t sp = base.rfind(L' ');
    if (sp != wstring::npos && sp > kCopy.size() && sp + 1 < base.size() &&
        base.compare(sp - kCopy.size(), kCopy.size(), kCopy) == 0 &&
        std::all_of(base.begin() + sp + 1, base.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; }) &&
        base.size() - sp - 1 < 9) {
      n = _wtoi(base.c_str() + sp + 1);
      base.resize(sp - kCopy.size());
    }
  }
  for (;;) {
    n++;
    wstring cand = base + kCopy + (n > 1 ? L" " + std::to_wstring(n) : L"") + ext;
    if (!Exists(PathJoin(dir, cand)) && reserved.insert(Lower(PathJoin(dir, cand))).second) return cand;
  }
}

wstring ItemPath(IShellItem* it) {
  wstring s;
  PWSTR p = nullptr;
  if (it && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
    s = p;
    CoTaskMemFree(p);
  }
  return s;
}

// Points open documents at the new location of a moved/renamed file or folder (unsaved changes stay in the buffer).
void RetargetDocs(const wstring& from, const wstring& to) {
  std::vector<DocPtr> docs = g_wb->Docs();
  for (auto& d : docs) {
    if (d->path.empty() || !PathUnder(d->path, from)) continue;
    d->path = to + d->path.substr(from.size());
    d->title = PathName(d->path);
    d->tip = d->path;
    g_wb->DocChanged(d.get());
    g_wb->ReloadIfChanged(d.get());  // clears a "deleted" mark the file watcher may have set meanwhile
  }
  notes::Moved(from, to);  // (after the documents: their markers are put for the new path)
}
}  // namespace

// ---------------------------------------------------------------- background shell operations
struct ExplorerView::FileOp {
  enum Kind { Copy, Move, Delete } kind = Copy;
  struct Item {
    wstring src, dstDir, newName;  // newName "" = keep the name
    bool copyName = false;         // a copy into its own folder: newName is a free "copy" name (PrepareOp)
  };
  std::vector<Item> items;
  bool recycle = true;  // Delete
  DWORD clipSeq = 0;    // paste of a cut: clipboard to empty afterwards
  int focusRow = -1;    // Delete: row to focus afterwards
  // what it may move, delete or write over (netio::RenameBegin): a save of an open file there waits until the
  // documents have followed it (StartOp .. OpDone), and is then written where the file is by then
  std::vector<wstring> holds;
  bool net = false;  // a path of it is on a network share: what is on disk afterwards is looked at on a worker
  // the checks before it (PrepareOp): on the worker first (prepare), what they found
  bool prepare = false;
  wstring checkDir;  // Copy / Move: the target folder, to be there
  bool noDir = false;
  std::vector<wstring> missing;  // items not there (left out)
  // results (written by the worker thread, read on the UI thread after it finished)
  std::mutex mu;
  std::unordered_map<wstring, wstring> created;  // lower-case top-level source -> resulting path
  HRESULT hr = S_OK;
  bool started = false;  // (false when it is over: no memory even to begin)
  bool aborted = false;
  int unrecyclable = 0;  // Delete to the Recycle Bin: items the shell would have deleted for good (refused)
};

namespace {
// Collects where the shell put each top-level item (it may rename on "keep both").
class OpSink : public IFileOperationProgressSink {
 public:
  explicit OpSink(ExplorerView::FileOp* op) : op_(op) {}
  IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (riid == IID_IUnknown || riid == __uuidof(IFileOperationProgressSink)) {
      *ppv = static_cast<IFileOperationProgressSink*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
  IFACEMETHODIMP_(ULONG) Release() override {
    LONG r = InterlockedDecrement(&ref_);
    if (!r) delete this;
    return r;
  }
  IFACEMETHODIMP StartOperations() override { return S_OK; }
  IFACEMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
  IFACEMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
  IFACEMETHODIMP PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
  IFACEMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
  IFACEMETHODIMP PostMoveItem(DWORD, IShellItem* item, IShellItem*, LPCWSTR, HRESULT hr, IShellItem* made) override {
    Record(item, made, hr);
    return S_OK;
  }
  IFACEMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
  IFACEMETHODIMP PostCopyItem(DWORD, IShellItem* item, IShellItem*, LPCWSTR, HRESULT hr, IShellItem* made) override {
    Record(item, made, hr);
    return S_OK;
  }
  // a deletion meant for the Recycle Bin that the shell would do for good instead (network shares, subst drives, too
  // large): refused (FOF_WANTNUKEWARNING does not warn with FOF_NOCONFIRMATION); asked about afterwards (OpDone)
  IFACEMETHODIMP PreDeleteItem(DWORD flags, IShellItem*) override {
    using K = ExplorerView::FileOp;
    if (op_->kind != K::Delete || !op_->recycle || (flags & TSF_DELETE_RECYCLE_IF_POSSIBLE)) return S_OK;
    std::lock_guard<std::mutex> lock(op_->mu);
    op_->unrecyclable++;
    return HRESULT_FROM_WIN32(ERROR_CANCELLED);
  }
  IFACEMETHODIMP PostDeleteItem(DWORD, IShellItem*, HRESULT, IShellItem*) override { return S_OK; }
  IFACEMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
  IFACEMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
  IFACEMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
  IFACEMETHODIMP ResetTimer() override { return S_OK; }
  IFACEMETHODIMP PauseTimer() override { return S_OK; }
  IFACEMETHODIMP ResumeTimer() override { return S_OK; }

 private:
  LONG ref_ = 1;
  ExplorerView::FileOp* op_;
  void Record(IShellItem* item, IShellItem* made, HRESULT hr) {
    if (FAILED(hr) || !item || !made) return;
    job::Critical c;  // (nothing may be thrown into the shell, and where an item went must not get lost)
    job::Try([&] {
      wstring src = Lower(ItemPath(item)), dst = ItemPath(made);
      if (src.empty() || dst.empty()) return;
      std::lock_guard<std::mutex> lock(op_->mu);
      for (auto& it : op_->items)
        if (Lower(it.src) == src) op_->created[src] = dst;  // nested items of a folder are not listed: ignored
    });
  }
};

// The operation is over and the documents followed it: the saves that waited for it are started now.
void ReleaseHolds(ExplorerView::FileOp& op) {
  for (auto& h : std::exchange(op.holds, {})) netio::RenameEnd(h);
}

bool OnNet(const ExplorerView::FileOp& op) {
  for (auto& it : op.items)
    if (IsNetworkPath(it.src) || (!it.dstDir.empty() && IsNetworkPath(it.dstDir))) return true;
  return false;
}

// The checks of a copy or move that look at the disk: the target folder is there (else nothing is done), items that
// are not there are left out, copies into their own folder get a free name.
void PrepareOp(ExplorerView::FileOp& op) {
  if (op.kind == ExplorerView::FileOp::Delete) return;
  if (!op.checkDir.empty() && !IsDir(op.checkDir)) {
    op.noDir = true;
    op.items.clear();
    return;
  }
  std::erase_if(op.items, [&](const ExplorerView::FileOp::Item& it) {
    if (Exists(it.src)) return false;
    op.missing.push_back(it.src);
    return true;
  });
  std::unordered_set<wstring> reserved;
  for (auto& it : op.items)
    if (it.copyName) it.newName = CopyName(it.dstDir, PathName(it.src), IsDir(it.src), reserved);
}

void RunFileOp(ExplorerView::FileOp& o) {
  auto* op = &o;
  if (op->prepare) {
    netio::TestDelay(op->items.empty() ? L"" : op->items[0].src);  // (test hook: a slow share)
    PrepareOp(*op);
    if (op->items.empty()) return void(op->started = true);  // (said in OpDone)
  }
  op->started = true;
  HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  bool coInit = SUCCEEDED(hr);
  ScopeExit co([&] {
    if (coInit) CoUninitialize();
  });
  {
    ComPtr<IFileOperation> fo;
    hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&fo));
    if (SUCCEEDED(hr)) {
      using K = ExplorerView::FileOp;
      DWORD flags = FOF_NOCONFIRMMKDIR | FOF_ALLOWUNDO | FOFX_ADDUNDORECORD;
      if (op->kind == K::Delete) {
        flags |= FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING;  // we asked already; warn if it cannot be recycled
        if (op->recycle) flags |= FOFX_RECYCLEONDELETE;
        else flags &= ~(FOF_ALLOWUNDO | FOFX_ADDUNDORECORD);
      }
      fo->SetOperationFlags(flags);
      fo->SetOwnerWindow(g_mainHwnd);  // progress / conflict dialogs; the UI thread keeps running meanwhile
      auto* sink = new OpSink(op);
      DWORD cookie = 0;
      bool advised = SUCCEEDED(fo->Advise(sink, &cookie));
      int queued = 0;
      if (op->net)  // (test hook: a share that is slow but works)
        for (auto& it : op->items)
          if (IsNetworkPath(it.src) || IsNetworkPath(it.dstDir)) {
            netio::TestDelay(IsNetworkPath(it.src) ? it.src : it.dstDir);
            break;
          }
      for (auto& it : op->items) {
        ComPtr<IShellItem> src, dst;
        if (FAILED(SHCreateItemFromParsingName(it.src.c_str(), nullptr, IID_PPV_ARGS(&src)))) continue;
        if (op->kind != K::Delete && FAILED(SHCreateItemFromParsingName(it.dstDir.c_str(), nullptr, IID_PPV_ARGS(&dst))))
          continue;
        const wchar_t* name = it.newName.empty() ? nullptr : it.newName.c_str();
        HRESULT q = op->kind == K::Copy   ? fo->CopyItem(src.Get(), dst.Get(), name, nullptr)
                    : op->kind == K::Move ? fo->MoveItem(src.Get(), dst.Get(), name, nullptr)
                                          : fo->DeleteItem(src.Get(), nullptr);
        if (SUCCEEDED(q)) queued++;
      }
      hr = queued ? fo->PerformOperations() : HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
      BOOL aborted = FALSE;
      if (queued) fo->GetAnyOperationsAborted(&aborted);
      op->aborted = aborted != FALSE;
      if (advised) fo->Unadvise(cookie);
      sink->Release();
    }
  }
  op->hr = hr;
}
}  // namespace

// What is on disk after a file operation, for the documents to follow it. Looked at on a worker when the operation
// involves a network path (a share may take long to answer), right away otherwise (OpDone).
struct ExplorerView::OpCheck {
  struct Item {
    wstring to;         // where it went (Copy / Move)
    bool use = false;   // it is there: selected afterwards (and, a Move, followed by its documents)
    bool left = false;  // Move: it is still where it was too (skipped or failed, maybe partly)
  };
  std::vector<Item> items;  // (one per op->items)
  std::vector<std::pair<wstring, wstring>> moved;  // folders moved partly: the documents whose file did move
  wstring active;                                  // ... and the active file, if it did
  std::unordered_set<wstring> gone;                // Delete: (lower-case) document paths no longer on disk
  std::vector<wstring> stay;                       // Delete: items still there
};

namespace {
// docs / active: the open documents' paths (under the items) and the tree's active file when the operation ended
ExplorerView::OpCheck CheckOp(const ExplorerView::FileOp& op, const std::vector<wstring>& docs, const wstring& active) {
  using K = ExplorerView::FileOp;
  ExplorerView::OpCheck c;
  for (auto& it : op.items) {
    ExplorerView::OpCheck::Item r;
    if (op.kind == K::Delete) {
      for (auto& p : docs)
        if (PathUnder(p, it.src) && !Exists(p)) c.gone.insert(Lower(p));
      if (op.unrecyclable && Exists(it.src)) c.stay.push_back(it.src);
      c.items.push_back(std::move(r));
      continue;
    }
    // where the shell reported the item went; without a report (cancelled, skipped) only a completed move counts
    auto f = op.created.find(Lower(it.src));
    bool reported = f != op.created.end();
    r.to = reported ? f->second : PathJoin(it.dstDir, it.newName.empty() ? PathName(it.src) : it.newName);
    r.use = (reported || op.kind != K::Copy) && Exists(r.to);
    if (r.use && op.kind == K::Move && (r.left = Exists(it.src)) && IsDir(it.src) && IsDir(r.to)) {
      for (auto& p : docs) {
        if (IEq(p, it.src) || !PathUnder(p, it.src)) continue;
        wstring dst = r.to + p.substr(it.src.size());
        if (!Exists(p) && Exists(dst)) c.moved.push_back({p, dst});
      }
      wstring m = PathUnder(active, it.src) ? r.to + active.substr(it.src.size()) : L"";
      if (!m.empty() && !Exists(active) && Exists(m)) c.active = m;
    }
    c.items.push_back(std::move(r));
  }
  return c;
}
}  // namespace

// ---------------------------------------------------------------- tree
void ExplorerView::SetConnecting(const wstring& dir) {
  if (connecting_ == dir) return;
  connecting_ = dir;
  Invalidate();
}

void ExplorerView::SetRoot(const wstring& root) {
  if (hwnd) DragAcceptFiles(hwnd, TRUE);  // files dropped from Windows Explorer are copied in (or opened, without a folder)
  if (drag_ != Drag::None) EndDrag();
  root_.reset();
  rows_.clear();
  dead_.clear();
  sel_ = hover_ = -1;
  selSet_.clear();
  anchor_.clear();
  cutSet_.clear();
  scroll_ = 0;
  gen_++;
  listings_ = 0;
  net_ = !root.empty() && IsNetworkPath(root);
  revealPath_.clear();
  if (!root.empty()) {
    root_ = std::make_unique<Node>();
    root_->path = root;
    root_->name = PathName(root);
    root_->dir = true;
    root_->expanded = true;
    Load(root_.get());
  }
  recent_ = settings::GetList(L"recent", L"folder");
  Flatten();
  Invalidate();
}

void ExplorerView::Load(Node* n) {
  if (Async()) return ListNet(n);
  n->kids.clear();
  n->loaded = true;
  job::OnThrow none([&] { n->kids.clear(), n->loaded = false; });
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW(PathJoin(n->path, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                              FIND_FIRST_EX_LARGE_FETCH);
  if (h == INVALID_HANDLE_VALUE) return;
  ScopeExit close([&] { FindClose(h); });
  do {
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
    if (!wcscmp(fd.cFileName, L".git")) continue;
    auto k = std::make_unique<Node>();
    k->name = fd.cFileName;
    k->path = PathJoin(n->path, fd.cFileName);
    k->dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    k->parent = n;
    n->kids.push_back(std::move(k));
  } while (FindNextFileW(h, &fd));
  std::sort(n->kids.begin(), n->kids.end(), [](const auto& a, const auto& b) {
    if (a->dir != b->dir) return a->dir;
    return StrCmpLogicalW(a->name.c_str(), b->name.c_str()) < 0;
  });
}

// Re-reads a directory, keeping the expansion state of children that still exist.
void ExplorerView::Reload(Node* n) {
  if (Async()) return ListNet(n);  // (the entries shown stay until the new listing is in)
  auto was = std::move(n->kids);
  job::OnThrow back([&] { n->kids = std::move(was), n->loaded = true; });  // (rows_ points at them)
  dead_.reserve(dead_.size() + was.size());
  std::unordered_map<std::wstring_view, size_t> old;
  for (size_t i = 0; i < was.size(); i++) old[was[i]->name] = i;
  Load(n);
  for (auto& k : n->kids) {
    auto it = old.find(k->name);
    if (it != old.end() && was[it->second] && was[it->second]->dir == k->dir) {
      k = std::move(was[it->second]);
      k->parent = n;
    }
  }
  for (auto& k : was)
    if (k) dead_.push_back(std::move(k));
}

// n's entries as listed (name, folder), keeping the nodes (expansion, loaded children) of those still there
void ExplorerView::Merge(Node* n, std::vector<std::pair<wstring, bool>>& entries) {
  std::unordered_map<std::wstring_view, size_t> old;
  for (size_t i = 0; i < n->kids.size(); i++) old[n->kids[i]->name] = i;
  std::vector<std::unique_ptr<Node>> now(entries.size());  // (null: one that was there)
  dead_.reserve(dead_.size() + n->kids.size());
  for (size_t i = 0; i < entries.size(); i++) {
    auto& [name, dir] = entries[i];
    auto it = old.find(name);
    if (it != old.end() && n->kids[it->second]->dir == dir) continue;
    auto k = std::make_unique<Node>();
    k->name = name;
    k->path = PathJoin(n->path, name);
    k->dir = dir;
    k->parent = n;
    now[i] = std::move(k);
  }
  // (nothing here can fail: rows_ points at the nodes)
  for (size_t i = 0; i < entries.size(); i++)
    if (!now[i]) now[i] = std::move(n->kids[old.find(entries[i].first)->second]);
  std::erase(now, nullptr);  // (a name listed twice)
  for (auto& k : n->kids)
    if (k) dead_.push_back(std::move(k));
  n->kids = std::move(now);
  std::sort(n->kids.begin(), n->kids.end(), [](const auto& a, const auto& b) {
    if (a->dir != b->dir) return a->dir;
    return StrCmpLogicalW(a->name.c_str(), b->name.c_str()) < 0;
  });
}

namespace {
struct ListSync {  // listings in this scope are done right here (ExplorerView::sync_)
  int& n;
  explicit ListSync(int& c) : n(c) { n++; }
  ~ListSync() { n--; }
};
}  // namespace

// Lists n (a folder on a network path) on a worker. The tree goes on showing what it showed; the folder's row says
// 正在加载… meanwhile. Done within 150 ms: filled in before this returns, as a local folder.
void ExplorerView::ListNet(Node* n) {
  if (n->listing) {  // (asked again while listing: once more when that is done, for what changed meanwhile)
    n->relist = n->loaded;
    return;
  }
  n->listing = true;
  n->failed = false;
  struct L {
    wstring path;
    std::vector<std::pair<wstring, bool>> entries;
    bool ok = false;
  };
  auto l = std::make_shared<L>();
  l->path = n->path;
  auto late = std::make_shared<bool>(false);
  listings_++;
  // `late` false: done within the wait, inside this call (the caller lays out the tree: nothing else is touched)
  auto apply = [this, l, late, gen = gen_] {
    if (gen != gen_ || !root_) return;  // (another folder opened meanwhile)
    listings_--;
    Node* m = IEq(l->path, root_->path) ? root_.get() : Find(l->path, false);
    if (!m || !m->listing) return;  // gone from the tree meanwhile (its parent re-listed without it, collapsed...)
    m->listing = false;
    if (l->ok) {
      Merge(m, l->entries);
      m->loaded = true;
    } else {
      m->failed = true;  // (what it showed stays; retried when expanded again or refreshed)
      m->relist = false;
    }
    if (std::exchange(m->relist, false)) ListNet(m);
    if (!*late) return;
    Flatten();
    if (drag_ == Drag::Active) UpdateDrag();
    Invalidate();
    if (!revealPath_.empty()) Reveal(std::exchange(revealPath_, L""), revealSelect_);
  };
  // 150 ms for a share that answers (as a local folder: no flicker); none while another listing is late already (a
  // share that does not answer must not cost 150 ms per folder: a refresh of a deep tree)
  *late = RunSoon([l] {
    netio::TestDelay(l->path);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(PathJoin(l->path, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return void(l->ok = GetLastError() == ERROR_FILE_NOT_FOUND);  // (nothing in it)
    do {
      if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") || !wcscmp(fd.cFileName, L".git")) continue;
      l->entries.push_back({fd.cFileName, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    l->ok = true;
  }, apply, kNoMemDone, listings_ > 1 ? 0 : 150);
  if (*late) Invalidate();  // (正在加载… on its row)
}

void ExplorerView::FlattenInto(Node* n, int depth) {
  for (auto& k : n->kids) {
    rows_.push_back(k.get());
    if (k->dir && k->expanded) {
      if (!k->loaded && !k->failed) Load(k.get());  // (a failed listing: tried again when asked)
      FlattenInto(k.get(), depth + 1);
    }
  }
}

void ExplorerView::Flatten() {
  wstring focus = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_]->path : L"";
  rows_.clear();
  sel_ = -1;
  if (root_) FlattenInto(root_.get(), 0);
  // keep the focus and the selection by path; hidden (collapsed) or vanished items leave the selection
  std::unordered_set<wstring> keep;
  for (int i = 0; i < (int)rows_.size(); i++) {
    if (sel_ < 0 && !focus.empty() && IEq(rows_[i]->path, focus)) sel_ = i;
    if (!selSet_.empty()) {
      wstring k = Lower(rows_[i]->path);
      if (selSet_.count(k)) keep.insert(std::move(k));
    }
  }
  selSet_.swap(keep);
  hover_ = -1;
  dead_.clear();
}

int ExplorerView::DepthOf(Node* n) const {
  int d = 0;
  for (Node* p = n->parent; p && p != root_.get(); p = p->parent) d++;
  return d;
}

int ExplorerView::RowOf(const wstring& path) const {
  if (path.empty()) return -1;
  for (int i = 0; i < (int)rows_.size(); i++)
    if (IEq(rows_[i]->path, path)) return i;
  return -1;
}

// ---------------------------------------------------------------- selection
bool ExplorerView::IsSelected(int row) const {
  return row >= 0 && row < (int)rows_.size() && !selSet_.empty() && selSet_.count(Lower(rows_[row]->path));
}

void ExplorerView::SelectOnly(int row) {
  selSet_.clear();
  sel_ = row >= 0 && row < (int)rows_.size() ? row : -1;
  anchor_.clear();
  if (sel_ >= 0) {
    selSet_.insert(Lower(rows_[sel_]->path));
    anchor_ = rows_[sel_]->path;
  }
  Invalidate();
}

void ExplorerView::SelectRange(int to, bool additive) {
  if (to < 0 || to >= (int)rows_.size()) return;
  int a = RowOf(anchor_);
  if (a < 0) {
    a = sel_ >= 0 ? sel_ : to;
    anchor_ = rows_[a]->path;
  }
  if (!additive) selSet_.clear();
  for (int i = std::min(a, to); i <= std::max(a, to); i++) selSet_.insert(Lower(rows_[i]->path));
  sel_ = to;
  Invalidate();
}

void ExplorerView::ToggleSelected(int row) {
  if (row < 0 || row >= (int)rows_.size()) return;
  wstring k = Lower(rows_[row]->path);
  if (!selSet_.erase(k)) selSet_.insert(k);
  sel_ = row;
  anchor_ = rows_[row]->path;
  Invalidate();
}

void ExplorerView::SelectPaths(const std::vector<wstring>& paths) {
  if (!root_) return;
  std::vector<wstring> found;
  for (auto& p : paths) {
    Node* n = Find(p, true);
    if (!n || n == root_.get()) continue;
    for (Node* q = n->parent; q && q != root_.get(); q = q->parent) {
      q->expanded = true;
      if (!q->loaded) Load(q);
    }
    found.push_back(n->path);
  }
  Flatten();
  selSet_.clear();
  sel_ = -1;
  for (auto& p : found) {
    int r = RowOf(p);
    if (r < 0) continue;
    selSet_.insert(Lower(p));
    if (sel_ < 0) sel_ = r, anchor_ = p;
  }
  EnsureVisible(sel_);
  Invalidate();
}

std::vector<wstring> ExplorerView::SelectedPaths() const {
  std::vector<wstring> out;
  for (int i = 0; i < (int)rows_.size(); i++)
    if (IsSelected(i)) out.push_back(rows_[i]->path);
  if (out.empty() && sel_ >= 0 && sel_ < (int)rows_.size()) out.push_back(rows_[sel_]->path);
  return out;
}

bool ExplorerView::CutActive() const { return !cutSet_.empty() && GetClipboardSequenceNumber() == cutSeq_; }

// ---------------------------------------------------------------- painting
void ExplorerView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.sideBg);
  if (!root_) {
    c.Text(L"资源管理器", 20, 0, W() - 40, 35, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    c.Text(connecting_.empty() ? L"尚未打开文件夹。" : L"正在连接 " + connecting_ + L"…", 20, 44, W() - 40, 22, t.fg,
           gfx::Fmt(gfx::Role::UI));
    float by = 76;
    c.FillRound(20, by, W() - 40, 28, 2, hover_ == -100 ? t.buttonHover : t.buttonBg);
    c.Text(L"打开文件夹", 20, by, W() - 40, 28, t.buttonFg, gfx::Fmt(gfx::Role::UI), DWRITE_TEXT_ALIGNMENT_CENTER);
    if (!recent_.empty()) {
      c.Text(L"最近", 20, 120, W() - 40, 22, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
      for (int i = 0; i < (int)recent_.size() && i < 10; i++) {
        float y = 144 + i * 40.f;
        if (hoverRecent_ == i) c.Fill(10, y, W() - 20, 38, t.hover);
        c.Text(PathName(recent_[i]), 20, y + 2, W() - 40, 18, t.link, gfx::Fmt(gfx::Role::UI));
        c.Text(recent_[i], 20, y + 19, W() - 40, 16, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
      }
    }
    return;
  }
  // header
  wstring title = root_->name;
  for (auto& ch : title) ch = towupper(ch);
  c.Icon(ic::ChevronDown, 10, 17, t.fg, gfx::Role::IconSmall);
  c.Text(title, 20, 0, W() - 130, 35, t.fg, gfx::Fmt(gfx::Role::UIBold));
  if (hot_ || HasFocus()) {
    const wchar_t acts[4] = {ic::NewFile, ic::NewFolder, ic::Refresh, ic::CollapseAll};
    for (int i = 0; i < 4; i++) {
      float x = W() - 104 + i * 24;
      if (hoverAction_ == i) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
      c.Icon(acts[i], x + 10, 17, t.fg);
    }
  }
  float top = ListTop(), rh = RowH();
  if (ensurePending_ >= 0 && H() - top >= rh) {
    int row = std::min(ensurePending_, (int)rows_.size() - 1);
    ensurePending_ = -1;
    float y = row * rh, page = H() - top;
    if (row >= 0 && y < scroll_) scroll_ = y;
    else if (row >= 0 && y + rh > scroll_ + page) scroll_ = y + rh - page;
  }
  // rows removed or the view grown: no blank space below the last row while the top is scrolled away
  scroll_ = std::clamp(scroll_, 0.f, std::max(0.f, rows_.size() * rh - (H() - top)));
  bool dragging = drag_ == Drag::Active;
  D2D1_COLOR_F dropCol = Alpha(t.accent, t.dark ? 0.22f : 0.16f);
  bool dropRoot = dragging && !dropDir_.empty() && IEq(dropDir_, root_->path);
  bool cutOn = CutActive();
  c.PushClip(0, top, W(), H() - top);
  if (dropRoot) c.Fill(0, top, W(), H() - top, dropCol);
  int first = std::max(0, (int)(scroll_ / rh));
  for (int i = first; i < (int)rows_.size(); i++) {
    float y = top + i * rh - scroll_;
    if (y > H()) break;
    Node* n = rows_[i];
    int depth = DepthOf(n);
    bool sel = IsSelected(i), focus = i == sel_, active = !n->dir && IEq(n->path, active_);
    if (sel) c.Fill(0, y, W(), rh, HasFocus() ? t.selected : t.selectedInactive);
    else if (i == hover_ && !dragging) c.Fill(0, y, W(), rh, t.hover);
    else if (active) c.Fill(0, y, W(), rh, t.selectedInactive);
    // drop target: the folder and everything shown inside it
    if (dragging && !dropRoot && !dropDir_.empty() && PathUnder(n->path, dropDir_)) c.Fill(0, y, W(), rh, dropCol);
    if (focus && HasFocus() && !dragging) c.Stroke(0.5f, y + 0.5f, W() - 1, rh - 1, t.focusBorder);
    float x = 8 + depth * 12.f;
    // indent guides
    for (int d = 0; d < depth; d++) c.Fill(8 + d * 12.f + 7, y, 1, rh, Alpha(t.fgMuted, hot_ ? 0.35f : 0.15f));
    wchar_t letter = git::DecoFor(n->path);
    D2D1_COLOR_F nameCol = letter ? git::DecoColor(letter) : t.fg;
    float dim = cutOn && cutSet_.count(Lower(n->path)) ? 0.45f : 1.f;  // cut, waiting for a paste
    if (n->dir) {
      c.Icon(n->expanded ? ic::ChevronDown : ic::ChevronRight, x + 7, y + rh / 2, Alpha(t.fg, dim), gfx::Role::IconSmall);
    } else {
      wchar_t icon;
      D2D1_COLOR_F col;
      FileIcon(n->name, icon, col);
      c.Icon(icon, x + 7, y + rh / 2, Alpha(col, dim), gfx::Role::IconSmall);
    }
    float nx = x + 18;
    c.Text(n->name, nx, y, W() - nx - 24, rh, Alpha(nameCol, dim), gfx::Fmt(gfx::Role::UI));
    if (n->dir && (n->listing || (n->failed && n->expanded))) {  // a folder on a network path (ListNet)
      float lx = nx + gfx::TextWidth(n->name, gfx::Fmt(gfx::Role::UI)) + 8;
      if (lx < W() - 40)
        c.Text(n->listing ? L"正在加载…" : L"无法读取", lx, y, W() - lx - 24, rh, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    }
    if (letter) {
      if (n->dir) c.FillRound(W() - 18, y + rh / 2 - 3, 6, 6, 3, Alpha(nameCol, 0.8f));
      else c.Text(wstring(1, letter), W() - 24, y, 16, rh, nameCol, gfx::Fmt(gfx::Role::UISmall), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
  }
  if (rows_.empty() && (root_->listing || root_->failed))  // the folder itself on a network path (ListNet)
    c.Text(root_->listing ? L"正在加载…" : L"无法读取此文件夹（网络位置没有响应）。可点击上方的刷新按钮重试。", 20, top + 6,
           W() - 40, 40, t.fgMuted, gfx::Fmt(gfx::Role::UI));
  // what is being dragged, next to the cursor
  if (dragging && dragX_ >= 0 && dragX_ < W() && dragY_ >= top && dragY_ < H()) {
    wstring label = dragItems_.size() == 1 ? PathName(dragItems_[0]) : std::to_wstring(dragItems_.size()) + L" 项";
    if (dragMods_ & MOD_CTRL_) label = L"+ " + label;
    auto* f = gfx::Fmt(gfx::Role::UISmall);
    float w = std::min(gfx::TextWidth(label, f) + 16, std::max(40.f, W() - 8));
    float bx = std::min(dragX_ + 14, W() - w - 4), by = dragY_ + 6;
    c.FillRound(bx, by, w, 20, 3, t.badgeBg);
    c.Text(label, bx + 8, by, w - 16, 20, t.badgeFg, f);
  }
  c.PopClip();
  vbar_.total = rows_.size() * rh;
  vbar_.page = H() - top;
  vbar_.pos = scroll_;
  vbar_.SetTrack(W() - 10, top, H() - top);
  vbar_.Paint(c);
}

int ExplorerView::HitRow(float y) const {
  if (y < ListTop()) return -1;
  int i = (int)((y - ListTop() + scroll_) / RowH());
  return i >= 0 && i < (int)rows_.size() ? i : -1;
}

int ExplorerView::HitAction(float x, float y) const {
  if (!root_ || y < 4 || y > 30) return -1;
  for (int i = 0; i < 4; i++) {
    float ax = W() - 104 + i * 24;
    if (x >= ax - 1 && x < ax + 21) return i;
  }
  return -1;
}

// ---------------------------------------------------------------- mouse
void ExplorerView::MouseMove(float x, float y, unsigned mods) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = (float)vbar_.pos;
      Invalidate();
    }
    return;
  }
  if (drag_ == Drag::Pending) {
    // a drag starts only past the system threshold, so plain clicks never move anything
    float th = std::max(3.f, Dip(GetSystemMetrics(SM_CXDRAG)));
    if (std::abs(x - downX_) <= th && std::abs(y - downY_) <= th) return;
    int r = RowOf(downPath_);
    if (r < 0) {
      EndDrag();
      return;
    }
    if (!IsSelected(r)) SelectOnly(r);
    dragItems_ = TopLevel(SelectedPaths());
    if (dragItems_.empty()) {
      EndDrag();
      return;
    }
    drag_ = Drag::Active;
    click_ = Click::None;
    HideTip();
    SetTimer(hwnd, kTimerScroll, kScrollTickMs, nullptr);
  }
  if (drag_ == Drag::Active) {
    dragX_ = x, dragY_ = y, dragMods_ = mods;
    UpdateDrag();
    return;
  }
  int h = HitRow(y), a = HitAction(x, y), hr = -1;
  if (!root_) {
    h = (y >= 76 && y < 104 && x >= 20 && x < W() - 20) ? -100 : -1;
    if (y >= 144) {
      int i = (int)((y - 144) / 40);
      if (i < (int)recent_.size() && i < 10) hr = i;
    }
  }
  if (h != hover_ || a != hoverAction_ || hr != hoverRecent_ || !hot_) {
    hover_ = h, hoverAction_ = a, hoverRecent_ = hr;
    Invalidate();
    static const wchar_t* tips[4] = {L"新建文件...", L"新建文件夹...", L"刷新资源管理器", L"折叠所有文件夹"};
    if (a >= 0) ShowTip(hwnd, tips[a]);
    else if (h >= 0 && h < (int)rows_.size()) {
      // tooltip only when the name is clipped
      Node* n = rows_[h];
      float nx = 8 + DepthOf(n) * 12.f + 18;
      if (gfx::TextWidth(n->name, gfx::Fmt(gfx::Role::UI)) > W() - nx - 24) ShowTip(hwnd, n->path);
      else HideTip();
    } else HideTip();
  }
}

void ExplorerView::MouseLeave() {
  hover_ = hoverAction_ = hoverRecent_ = -1;
  HideTip();
  Invalidate();
}

void ExplorerView::Wheel(float n, bool, unsigned) {
  float maxS = std::max(0.f, rows_.size() * RowH() - (H() - ListTop()));
  scroll_ = std::clamp(scroll_ - n * RowH() * 3, 0.f, maxS);
  hover_ = -1;
  if (drag_ == Drag::Active) UpdateDrag();
  Invalidate();
}

void ExplorerView::MouseDown(float x, float y, int b, unsigned mods, bool dbl) {
  HideTip();
  if (drag_ != Drag::None) {  // another button during a drag cancels it
    EndDrag();
    return;
  }
  if (vbar_.Down(x, y)) {
    scroll_ = (float)vbar_.pos;
    Capture(true);
    return;
  }
  Focus();
  if (!root_) {
    if (hover_ == -100) g_wb->OpenFolderDialog();
    else if (hoverRecent_ >= 0) {
      g_wb->OpenFolder(recent_[hoverRecent_]);  // (says when it is not there; a share slow to answer: 正在连接…)
    }
    return;
  }
  int a = HitAction(x, y);
  if (a == 0) return NewEntry(false);
  if (a == 1) return NewEntry(true);
  if (a == 2) return Refresh();
  if (a == 3) return CollapseAll();
  int r = HitRow(y);
  if (b == 1) {
    // right click keeps a selection it lands in (to act on all of it), otherwise selects just that row
    if (r < 0) SelectOnly(-1);
    else if (!IsSelected(r)) SelectOnly(r);
    else sel_ = r;
    Invalidate();
    ContextMenu(r);
    return;
  }
  if (b != 0) return;
  if (r < 0) {
    SelectOnly(-1);
    return;
  }
  bool ctrl = mods & MOD_CTRL_, shift = mods & MOD_SHIFT_;
  if (dbl && !ctrl && !shift) {
    // the first click already opened the preview / toggled the folder
    if (!rows_[r]->dir) Activate(r, true);
    return;
  }
  // selection changes that would break dragging a multi-selection wait for the release
  if (shift) SelectRange(r, ctrl), click_ = Click::None;
  else if (ctrl) click_ = Click::Toggle;
  else if (IsSelected(r) && SelCount() > 1) click_ = Click::SelectOpen;
  else SelectOnly(r), click_ = Click::Open;
  drag_ = Drag::Pending;
  downPath_ = rows_[r]->path;
  downX_ = x, downY_ = y;
  Capture(true);
  Invalidate();
}

void ExplorerView::MouseUp(float x, float y, int b, unsigned mods) {
  vbar_.Up();
  if (drag_ == Drag::Active) {
    dragX_ = x, dragY_ = y, dragMods_ = mods;
    UpdateDrag();
    std::vector<wstring> items = dragItems_;
    wstring dir = dropDir_;
    bool copy = mods & MOD_CTRL_;
    EndDrag();
    if (dir.empty() || !root_ || !CanDrop(items, dir, copy)) return;
    if (!copy && !autoConfirm_ && settings::GetBool(L"explorer", L"confirmDragAndDrop", true)) {
      wstring q;
      if (items.size() == 1) q = L"确定要将 \"" + PathName(items[0]) + L"\" 移动到 \"" + PathName(dir) + L"\" 中吗？";
      else {
        q = L"确定要将以下 " + std::to_wstring(items.size()) + L" 项移动到 \"" + PathName(dir) + L"\" 中吗？\n";
        for (size_t i = 0; i < items.size() && i < 10; i++) q += L"\n" + PathName(items[i]);
        if (items.size() > 10) q += L"\n...";
      }
      if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
      if (!root_ || !PathUnder(dir, root_->path)) return;  // the folder was closed or switched meanwhile
    }
    Transfer(items, dir, copy);
    return;
  }
  if (drag_ == Drag::Pending) {
    Click click = click_;
    int r = RowOf(downPath_);
    EndDrag();
    if (r < 0 || b != 0) return;
    if (click == Click::Toggle) ToggleSelected(r);
    else if (click == Click::SelectOpen) SelectOnly(r), Activate(r, false);
    else if (click == Click::Open) Activate(r, false);
    Invalidate();
    return;
  }
  if (Captured()) Capture(false);
}

LRESULT ExplorerView::Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) {
  handled = false;
  if (msg == WM_CAPTURECHANGED && drag_ != Drag::None && (HWND)lp != hwnd) {
    EndDrag();  // capture taken away (another window, Alt+Tab...): cancel
  } else if (msg == WM_DROPFILES) {
    handled = true;
    HDROP drop = (HDROP)wp;
    POINT pt{};
    DragQueryPoint(drop, &pt);
    std::vector<wstring> files = DropList(drop);
    DragFinish(drop);
    if (!root_) g_wb->HandleArgs(files, L"");  // no folder open: same as dropping on the window (open)
    else DropFiles(files, Dip(pt.x), Dip(pt.y));
  }
  return 0;
}

void ExplorerView::Timer(UINT_PTR id) {
  if (id == kTimerExpand) {
    KillTimer(hwnd, kTimerExpand);
    if (drag_ != Drag::Active || expandPath_.empty()) return;
    Node* n = Find(expandPath_, false);
    expandPath_.clear();
    if (n && n->dir && !n->expanded) {
      n->expanded = true;
      if (!n->loaded) Load(n);
      Flatten();
      UpdateDrag();
    }
  } else if (id == kTimerScroll) {
    if (drag_ != Drag::Active) {
      KillTimer(hwnd, kTimerScroll);
      return;
    }
    // auto-scroll while the cursor is near (or beyond) the top or bottom edge of the list
    float top = ListTop(), edge = RowH(), d = 0;
    if (dragY_ < top + edge) d = -std::clamp((top + edge - dragY_) / 3, 1.f, 12.f);
    else if (dragY_ > H() - edge) d = std::clamp((dragY_ - (H() - edge)) / 3, 1.f, 12.f);
    float maxS = std::max(0.f, rows_.size() * RowH() - (H() - top));
    float s = std::clamp(scroll_ + d, 0.f, maxS);
    if (s != scroll_) {
      scroll_ = s;
      UpdateDrag();
    }
  }
}

// ---------------------------------------------------------------- drag and drop
wstring ExplorerView::FolderAt(float x, float y) const {
  if (!root_ || x < 0 || x >= W() || y < ListTop() || y >= H()) return L"";
  int r = HitRow(y);
  if (r < 0) return root_->path;  // empty space below the rows
  Node* n = rows_[r];
  return n->dir ? n->path : n->parent->path;
}

bool ExplorerView::CanDrop(const std::vector<wstring>& items, const wstring& dir, bool copy) const {
  if (items.empty() || dir.empty()) return false;
  bool anyElsewhere = false;
  for (auto& p : items) {
    if (PathUnder(dir, p)) return false;  // into itself or one of its own subfolders
    if (!IEq(PathParent(p), dir)) anyElsewhere = true;
  }
  return copy || anyElsewhere;  // moving into the folder the items are already in does nothing
}

void ExplorerView::UpdateDrag() {
  if (drag_ != Drag::Active) return;
  wstring dir = FolderAt(dragX_, dragY_);
  if (!CanDrop(dragItems_, dir, dragMods_ & MOD_CTRL_)) dir.clear();
  dropDir_ = dir;
  // hovering a collapsed folder expands it after a moment
  int r = dir.empty() ? -1 : HitRow(dragY_);
  Node* on = r >= 0 ? rows_[r] : nullptr;
  wstring exp = on && on->dir && !on->expanded ? on->path : L"";
  if (!IEq(exp, expandPath_)) {
    expandPath_ = exp;
    if (exp.empty()) KillTimer(hwnd, kTimerExpand);
    else SetTimer(hwnd, kTimerExpand, kExpandDelayMs, nullptr);
  }
  SetCursor(LoadCursor(nullptr, dropDir_.empty() ? IDC_NO : IDC_ARROW));
  Invalidate();
}

void ExplorerView::EndDrag() {
  bool active = drag_ == Drag::Active;
  drag_ = Drag::None;  // first: releasing the capture below re-enters through WM_CAPTURECHANGED
  click_ = Click::None;
  dragItems_.clear();
  dropDir_.clear();
  expandPath_.clear();
  if (hwnd) {
    KillTimer(hwnd, kTimerExpand);
    KillTimer(hwnd, kTimerScroll);
  }
  if (Captured()) Capture(false);
  if (active) SetCursor(LoadCursor(nullptr, IDC_ARROW));
  Invalidate();
}

void ExplorerView::DropFiles(std::vector<wstring> files, float x, float y) {
  wstring dir = FolderAt(x, y);
  if (dir.empty()) dir = root_->path;
  // dropping items onto the folder they are already in does nothing; anything else is copied in (like VS Code)
  std::vector<wstring> items;
  for (auto& f : files)
    if (!IEq(PathParent(f), dir)) items.push_back(f);
  if (items.empty()) {
    SelectPaths(files);
    return;
  }
  Transfer(items, dir, true);
}

// ---------------------------------------------------------------- activation / keys
void ExplorerView::Toggle(Node* n) {
  if (!n->dir) return;
  n->expanded = !n->expanded;
  if (n->expanded && !n->loaded) Load(n);
  Flatten();
  Invalidate();
}

void ExplorerView::Activate(int row, bool pin) {
  if (row < 0 || row >= (int)rows_.size()) return;
  Node* n = rows_[row];
  if (n->dir) {
    Toggle(n);
    return;
  }
  // single click: preview tab, keeps focus here; double click / Enter: pinned tab with focus
  g_wb->OpenFile(n->path, -1, -1, -1, pin);
  if (!pin) Focus();
}

void ExplorerView::EnsureVisible(int row) {
  if (row < 0) return;
  float top = ListTop(), y = row * RowH(), page = H() - top;
  if (page < RowH()) {  // not laid out (another side view is showing): do it when this one is painted
    ensurePending_ = row;
    return;
  }
  ensurePending_ = -1;
  if (y < scroll_) scroll_ = y;
  else if (y + RowH() > scroll_ + page) scroll_ = y + RowH() - page;
  Invalidate();
}

bool ExplorerView::KeyDown(UINT vk, unsigned mods) {
  bool ctrl = mods & MOD_CTRL_, shift = mods & MOD_SHIFT_, alt = mods & MOD_ALT_;
  if (vk == VK_ESCAPE) {
    if (drag_ != Drag::None) EndDrag();
    else if (CutActive()) CancelCut();
    else if (SelCount() > 1) SelectOnly(sel_);
    else return false;
    return true;
  }
  if (drag_ != Drag::None) return true;  // no selection changes under a drag
  if (!root_) return false;
  if (ctrl && !alt && !shift) {
    switch (vk) {
      case 'C': CopySelection(false); return true;
      case 'X': CopySelection(true); return true;
      case 'V': Paste(); return true;
      case 'A':
        selSet_.clear();
        for (Node* n : rows_) selSet_.insert(Lower(n->path));
        Invalidate();
        return true;
    }
  }
  if (rows_.empty()) return false;
  Node* n = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_] : nullptr;
  int last = (int)rows_.size() - 1, page = std::max(1, (int)((H() - ListTop()) / RowH()) - 1);
  int to = -2;  // new focus row for the navigation keys (Shift extends the selection)
  switch (vk) {
    case VK_UP: to = sel_ < 0 ? 0 : std::max(0, sel_ - 1); break;
    case VK_DOWN: to = std::min(last, sel_ + 1); break;
    case VK_PRIOR: to = std::max(0, sel_ - page); break;
    case VK_NEXT: to = std::min(last, std::max(0, sel_) + page); break;
    case VK_HOME: to = 0; break;
    case VK_END: to = last; break;
    case VK_LEFT:
      if (n && n->dir && n->expanded) Toggle(n), SelectOnly(sel_);
      else if (n && n->parent && n->parent != root_.get()) SelectOnly(RowOf(n->parent->path));
      break;
    case VK_RIGHT:
      if (n && n->dir && !n->expanded) Toggle(n), SelectOnly(sel_);
      else if (n && n->dir && sel_ + 1 < (int)rows_.size()) SelectOnly(sel_ + 1);
      break;
    case VK_RETURN:
      if (!n || ctrl || alt) return false;
      Activate(sel_, true);
      break;
    case VK_SPACE:
      if (!n || ctrl || alt) return false;
      Activate(sel_, false);
      break;
    case VK_F2:
      if (!n || mods) return false;
      Rename(n);
      break;
    case VK_DELETE:
      if (ctrl || alt) return false;
      DeleteSelection(shift);
      break;
    case 'C':
      if (n && ctrl && alt && !shift) RunMenuCommand(kCopyRef, n);
      else return false;
      break;
    default: return false;
  }
  if (to != -2) {
    if (shift && !alt) SelectRange(to, ctrl);
    else SelectOnly(to);
  }
  EnsureVisible(sel_);
  Invalidate();
  return true;
}

// ---------------------------------------------------------------- tree queries / sync
ExplorerView::Node* ExplorerView::Find(const wstring& path, bool load) {
  if (!root_ || !PathUnder(path, root_->path)) return nullptr;
  if (IEq(path, root_->path)) return root_.get();
  wstring rel = PathRel(path, root_->path);
  Node* cur = root_.get();
  for (auto& part : Split(rel, L'\\')) {
    if (part.empty()) continue;
    if (!cur->loaded) {
      if (!load) return nullptr;
      Load(cur);
      if (!cur->loaded) return findWaiting_ = cur->listing, nullptr;  // (a network path: being listed)
    }
    Node* next = nullptr;
    for (auto& k : cur->kids)
      if (IEq(k->name, part)) next = k.get();
    if (!next) return findWaiting_ = load && cur->listing, nullptr;  // (maybe in the listing under way)
    cur = next;
  }
  return cur;
}

void ExplorerView::Reveal(const wstring& path, bool select) {
  findWaiting_ = false;
  Node* n = Find(path, true);
  if (!n) {  // folders on its way still being listed (a network path): revealed when they are
    if (findWaiting_) revealPath_ = path, revealSelect_ = select;
    return;
  }
  for (Node* p = n->parent; p && p != root_.get(); p = p->parent) {
    p->expanded = true;
    if (!p->loaded) Load(p);
  }
  Flatten();
  if (select) {
    SelectOnly(RowOf(n->path));
    EnsureVisible(sel_);
  }
  Invalidate();
}

void ExplorerView::SetActiveFile(const wstring& path) {
  active_ = path;
  if (!path.empty() && root_ && PathUnder(path, root_->path) && settings::GetBool(L"explorer", L"autoReveal", true) &&
      drag_ == Drag::None) {
    Node* n = Find(path, false);
    bool visible = false;
    if (n) {
      visible = true;
      for (Node* p = n->parent; p && p != root_.get(); p = p->parent) visible &= p->expanded;
    }
    if (!visible) Reveal(path, true);
    else if (int r = RowOf(n->path); r >= 0) {
      if (IsSelected(r)) sel_ = r;  // part of a multi-selection: keep it
      else SelectOnly(r);
      EnsureVisible(r);
    }
  }
  Invalidate();
}

void ExplorerView::OnFsChanged(const std::vector<wstring>& paths) {
  if (!root_) return;
  std::vector<Node*> dirs;
  for (auto& p : paths) {
    if (IEq(p, root_->path)) {  // overflow: reload everything loaded
      Refresh();
      return;
    }
    Node* d = Find(PathParent(p), false);
    if (d && d->loaded && std::find(dirs.begin(), dirs.end(), d) == dirs.end()) dirs.push_back(d);
  }
  if (dirs.empty()) return;
  for (Node* d : dirs) Reload(d);
  Flatten();
  if (drag_ == Drag::Active) UpdateDrag();
  Invalidate();
}

void ExplorerView::Refresh() {
  if (!root_) return;
  std::function<void(Node*)> rec = [&](Node* n) {
    if (!n->loaded && !n->failed) return;  // (a failed listing of a network path: tried again)
    Reload(n);
    for (auto& k : n->kids)
      if (k->dir && (k->loaded || k->failed)) rec(k.get());
  };
  rec(root_.get());
  Flatten();
  Invalidate();
}

void ExplorerView::CollapseAll() {
  if (!root_) return;
  std::function<void(Node*)> rec = [&](Node* n) {
    for (auto& k : n->kids) {
      k->expanded = false;
      rec(k.get());
    }
  };
  rec(root_.get());
  scroll_ = 0;
  Flatten();
  Invalidate();
}

ExplorerView::Node* ExplorerView::TargetDir() {
  if (!root_) return nullptr;
  Node* n = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_] : nullptr;
  if (!n) return root_.get();
  return n->dir ? n : n->parent;
}

// ---------------------------------------------------------------- file operations
void ExplorerView::NewEntry(bool folder) {
  Node* dir = TargetDir();
  if (!dir) return;
  wstring dirPath = dir->path, name;
  if (!g_wb->Prompt(folder ? L"新建文件夹" : L"新建文件", L"在 " + PathRel(dir->path, root_->path) + L" 中创建:", name)) return;
  // the prompt runs a message loop: the tree may have been reloaded (file watcher, a finished operation) meanwhile
  dir = Find(dirPath, false);
  if (!dir) return;
  name = Trim(name);
  if (name.empty()) return;
  std::replace(name.begin(), name.end(), L'/', L'\\');
  wstring path = PathJoin(dir->path, name);
  if (net_) {  // created on a worker (the share may not answer: 正在创建…); the tree shows it when it is listed
    struct R {
      bool exists = false, ok = false;
      wstring err;
    };
    auto r = std::make_shared<R>();
    auto late = std::make_shared<bool>(false);
    *late = RunSoon([r, path, folder] {
      netio::TestDelay(path);
      if ((r->exists = Exists(path))) return;
      wstring parent = folder ? path : PathParent(path);  // (intermediate folders: "a\b\c.txt")
      if (!IsDir(parent)) SHCreateDirectoryExW(nullptr, parent.c_str(), nullptr);
      if (folder) {
        if (!(r->ok = IsDir(path))) r->err = LastErrorText();
        return;
      }
      HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (!(r->ok = h != INVALID_HANDLE_VALUE)) r->err = LastErrorText();
      else CloseHandle(h);
    }, [this, r, late, dirPath, path, name, folder, gen = gen_] {
      if (r->exists) return g_wb->Notify(L"已存在: " + name, 1);
      if (!r->ok) return g_wb->Notify(L"无法创建 " + name + L": " + r->err, 2);
      if (gen == gen_ && root_) {  // (still the same folder in the tree)
        if (Node* d = Find(dirPath, false)) {
          d->expanded = true;
          Reload(d);
        }
        Reveal(path, true);  // (when the listing under way is in, if it is not yet)
        Flatten();
        Invalidate();
      }
      if (*late) g_wb->Notify(L"已创建 " + name);
      if (!folder) g_wb->OpenFile(path);
    }, NoMemResult([r] { r->ok = r->exists = false, r->err = kNoMemText; }));
    if (*late) g_wb->Notify(L"正在创建 " + name + L"（网络位置）…");
    return;
  }
  if (IsFile(path) || IsDir(path)) {
    g_wb->Notify(L"已存在: " + name, 1);
    return;
  }
  // create intermediate folders ("a\b\c.txt")
  wstring parent = folder ? path : PathParent(path);
  if (!IsDir(parent)) SHCreateDirectoryExW(nullptr, parent.c_str(), nullptr);
  bool ok = true;
  if (folder) ok = IsDir(path);
  else {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    ok = h != INVALID_HANDLE_VALUE;
    if (ok) CloseHandle(h);
  }
  if (!ok) {
    g_wb->Notify(L"无法创建 " + name + L": " + LastErrorText(), 2);
    return;
  }
  dir->expanded = true;
  {
    ListSync ls(sync_);  // (created on the share right here: listed the same way, as before)
    Reload(dir);
    Reveal(path, true);
  }
  Reload(dir);
  Reveal(path, true);
  if (!folder) g_wb->OpenFile(path);
}

void ExplorerView::Rename(Node* n) {
  if (!n || n == root_.get()) return;
  wstring path = n->path, name = n->name;
  if (!g_wb->Prompt(L"重命名", L"新名称:", name)) return;
  n = Find(path, false);  // a reload while the prompt was open may have freed the node
  if (!n || n == root_.get()) return;
  RenameTo(n, name);
}

bool ExplorerView::RenameFile(const wstring& path, const wstring& name) {
  if (Node* n = Find(path, false)) return RenameTo(n, name);
  // (its folder was never opened in the tree)
  const wstring target = PathJoin(PathParent(path), name);
  if (net_) return RenameNet(path, target, false);
  if (!MoveFileExW(path.c_str(), target.c_str(), 0)) {
    g_wb->Notify(L"重命名失败: " + LastErrorText(), 2);
    return false;
  }
  RetargetDocs(path, target);
  return true;
}

bool ExplorerView::RenameTo(Node* n, wstring name) {
  name = Trim(name);
  if (name.empty() || name == n->name) return false;
  if (name.find_first_of(L":*?\"<>|") != wstring::npos) {  // "sub/new.txt" (into an existing folder) stays allowed
    g_wb->Notify(L"名称不能包含以下字符: : * ? \" < > |", 1);
    return false;
  }
  wstring from = n->path, target = PathJoin(PathParent(n->path), name);
  bool wasExpanded = n->dir && n->expanded;
  if (net_) return RenameNet(from, target, wasExpanded);
  ListSync ls(sync_);
  if (!MoveFileExW(from.c_str(), target.c_str(), 0)) {
    g_wb->Notify(L"重命名失败: " + LastErrorText(), 2);
    return false;
  }
  RetargetDocs(from, target);
  if (PathUnder(active_, from)) active_ = target + active_.substr(from.size());
  Node* oldParent = n->parent;
  Reload(oldParent);
  if (Node* tp = Find(PathParent(target), false); tp && tp != oldParent && tp->loaded) Reload(tp);
  if (Node* m = wasExpanded ? Find(target, true) : nullptr) m->expanded = true;  // keep a renamed folder open
  Reveal(target, true);
  return true;
}

// A rename on a network path: moved on a worker (the share may not answer: 正在重命名…); the open documents follow
// once it is done. Refused while one of them is being saved there (that write would land at the old name).
bool ExplorerView::RenameNet(const wstring& from, const wstring& target, bool wasExpanded) {
  for (auto& d : g_wb->Docs())
    if (!d->path.empty() && PathUnder(d->path, from) && netio::Saving(d.get())) {
      g_wb->Notify(L"“" + d->title + L"” 正在保存，请保存完成后再重命名。", 1);
      return false;
    }
  struct R {
    bool ok = false;
    wstring err;
  };
  auto r = std::make_shared<R>();
  auto late = std::make_shared<bool>(false);
  // a save of a file under it asked for meanwhile waits, and is written once the documents follow (to the new name)
  netio::RenameBegin(from);
  *late = RunSoon([r, from, target] {
    netio::TestDelay(from);
    if (!(r->ok = MoveFileExW(from.c_str(), target.c_str(), 0) != FALSE)) r->err = LastErrorText();
  }, [this, r, late, from, target, wasExpanded, gen = gen_] {
    ScopeExit saves([from] { netio::RenameEnd(from); });  // (after the documents follow; also when it failed)
    if (!r->ok) return g_wb->Notify(L"重命名失败: " + r->err, 2);
    RetargetDocs(from, target);
    if (PathUnder(active_, from)) active_ = target + active_.substr(from.size());
    if (gen == gen_ && root_) {  // (still the same folder in the tree)
      Node* oldParent = Find(PathParent(from), false);
      if (oldParent) Reload(oldParent);
      if (Node* tp = Find(PathParent(target), false); tp && tp != oldParent && tp->loaded) Reload(tp);
      if (Node* m = wasExpanded ? Find(target, false) : nullptr) m->expanded = true;  // (listed already: kept open)
      Reveal(target, true);  // (when the listing under way is in, if it is not yet)
      Flatten();
      Invalidate();
    }
    if (*late) g_wb->Notify(L"已重命名为 " + PathName(target));
  }, NoMemResult([r] {
    if (!r->ok) r->err = kNoMemText;  // (moved: only its own error text was still to be made)
  }));
  if (*late) g_wb->Notify(L"正在重命名 " + PathName(from) + L"（网络位置）…");
  return true;
}

void ExplorerView::CopySelection(bool cut) {
  if (!root_) return;
  std::vector<wstring> paths = TopLevel(SelectedPaths());
  if (paths.empty()) return;
  if (!SetFileClipboard(hwnd, paths, cut)) {
    g_wb->Notify(L"无法访问剪贴板。", 2);
    return;
  }
  cutSet_.clear();
  cutSeq_ = 0;
  if (cut) {
    for (auto& p : paths) cutSet_.insert(Lower(p));
    cutSeq_ = GetClipboardSequenceNumber();
  }
  Invalidate();
}

void ExplorerView::CancelCut() {
  if (CutActive()) ClearClipboardIf(hwnd, cutSeq_);  // so a later paste elsewhere does not move them either
  cutSet_.clear();
  cutSeq_ = 0;
  Invalidate();
}

void ExplorerView::Paste() {
  if (!root_) return;
  std::vector<wstring> files;
  bool cut = false;
  if (!GetFileClipboard(hwnd, files, cut)) {
    g_wb->Notify(L"剪贴板中没有文件。", 1);
    return;
  }
  Node* t = TargetDir();
  wstring dir = t ? t->path : root_->path;
  // a copied folder pasted onto itself goes next to it (as a copy); pasting into its own subfolder is refused later
  if (!cut)
    for (auto& f : files)
      if (IEq(f, dir) && !IEq(dir, root_->path)) dir = PathParent(dir);
  Transfer(files, dir, !cut, cut ? GetClipboardSequenceNumber() : 0);
}

void ExplorerView::DuplicateSelection() {
  if (!root_) return;
  if (busy_) {
    g_wb->Notify(L"另一个文件操作正在进行中。", 1);
    return;
  }
  auto op = std::make_shared<FileOp>();
  op->kind = FileOp::Copy;
  for (auto& p : TopLevel(SelectedPaths())) {
    if (IEq(p, root_->path)) continue;
    FileOp::Item it{p, PathParent(p), L""};
    it.copyName = true;  // (PrepareOp)
    op->items.push_back(std::move(it));
  }
  if (!op->items.empty()) Prepare(op);
}

void ExplorerView::DeleteSelection(bool permanent) {
  if (!root_) return;
  if (busy_) {
    g_wb->Notify(L"另一个文件操作正在进行中。", 1);
    return;
  }
  std::vector<wstring> paths;
  for (auto& p : TopLevel(SelectedPaths()))
    if (!IEq(p, root_->path)) paths.push_back(p);
  if (paths.empty()) return;
  wstring q;
  if (paths.size() == 1) {
    Node* n = Find(paths[0], false);  // (the tree knows; a share is not asked on this thread)
    bool dir = n ? n->dir : !net_ && IsDir(paths[0]);
    q = (dir ? L"确定要删除文件夹 \"" : L"确定要删除 \"") + PathName(paths[0]) + L"\" 吗？";
  }
  else {
    q = L"确定要删除以下 " + std::to_wstring(paths.size()) + L" 项吗？\n";
    for (size_t i = 0; i < paths.size() && i < 10; i++) q += L"\n" + PathName(paths[i]);
    if (paths.size() > 10) q += L"\n...";
  }
  q += permanent ? L"\n\n此操作无法撤消！" : L"\n\n可以从回收站还原。";
  if (!autoConfirm_ && g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;
  // the question runs a message loop: the folder may have been closed or switched, or another operation started
  if (!root_ || busy_) return;
  std::erase_if(paths, [this](const wstring& p) { return !PathUnder(p, root_->path) || IEq(p, root_->path); });
  if (paths.empty()) return;
  auto op = std::make_shared<FileOp>();
  op->kind = FileOp::Delete;
  op->recycle = !permanent;
  op->focusRow = RowOf(paths[0]);
  // their editors are closed when the delete has finished (OpDone), for what is really gone
  for (auto& p : paths) op->items.push_back({p, L"", L""});
  StartOp(op);
}

// Copies or moves items into dstDir. Copies into the folder an item is already in get a "copy" name; other name
// collisions are left to the shell, which asks (replace / skip / keep both).
void ExplorerView::Transfer(std::vector<wstring> items, const wstring& dstDir, bool copy, DWORD clipSeq) {
  if (!root_ || dstDir.empty()) return;
  if (busy_) {
    g_wb->Notify(L"另一个文件操作正在进行中。", 1);
    return;
  }
  auto op = std::make_shared<FileOp>();
  op->kind = copy ? FileOp::Copy : FileOp::Move;
  op->clipSeq = clipSeq;
  op->checkDir = dstDir;
  for (auto& src : TopLevel(items)) {
    if (PathUnder(dstDir, src)) {
      g_wb->Notify(L"无法将 \"" + PathName(src) + L"\" " + (copy ? L"复制" : L"移动") + L"到它自己的子文件夹中。", 1);
      return;
    }
    FileOp::Item it{src, dstDir, L""};
    if (IEq(PathParent(src), dstDir)) {
      if (!copy) continue;  // already there
      it.copyName = true;
    }
    op->items.push_back(std::move(it));
  }
  if (op->items.empty()) {
    if (clipSeq) {  // a cut pasted into its own folder: nothing to do, the cut is over
      ClearClipboardIf(hwnd, clipSeq);
      cutSet_.clear();
      Invalidate();
    }
    return;
  }
  Prepare(op);
}

// The checks of a copy or move that look at the disk (PrepareOp: the target folder is there, the items are, the names
// of copies): right here for local paths; for a network path on the worker that then runs the operation (OpDone).
void ExplorerView::Prepare(std::shared_ptr<FileOp> op) {
  if (OnNet(*op)) {
    op->prepare = true;
    return StartOp(op);
  }
  PrepareOp(*op);
  if (Prepared(*op)) StartOp(op);
}

// Says what PrepareOp found missing. False: nothing is left to do.
bool ExplorerView::Prepared(FileOp& op) {
  if (op.noDir) {
    g_wb->Notify(L"目标文件夹不存在: " + op.checkDir, 2);
    return false;
  }
  for (auto& m : op.missing) g_wb->Notify(L"找不到: " + m, 1);
  if (!op.items.empty()) return true;
  if (op.clipSeq) {  // (a cut of what is not there any more: over)
    ClearClipboardIf(hwnd, op.clipSeq);
    cutSet_.clear();
    Invalidate();
  }
  return false;
}

void ExplorerView::StartOp(std::shared_ptr<FileOp> op) {
  // what it may move away, delete or write over: a save of an open file there waits for it (netio::HoldSave) and is
  // written where the file is by then (written meanwhile, it would land at the old place or under the shell's copy).
  // A write already in flight there refuses it, like a rename.
  op->holds.clear();
  op->net = OnNet(*op);
  for (auto& it : op->items) {
    if (op->kind != FileOp::Copy) op->holds.push_back(it.src);
    if (op->kind != FileOp::Delete && !it.copyName)  // (a copy under a new name writes over nothing)
      op->holds.push_back(PathJoin(it.dstDir, it.newName.empty() ? PathName(it.src) : it.newName));
  }
  for (auto& d : g_wb->Docs()) {
    if (d->path.empty() || !netio::Saving(d.get())) continue;
    for (auto& h : op->holds)
      if (PathUnder(d->path, h)) {
        g_wb->Notify(L"“" + d->title + L"” 正在保存，请保存完成后再" +
                         (op->kind == FileOp::Delete ? L"删除。" : op->kind == FileOp::Move ? L"移动。" : L"粘贴。"),
                     1);
        op->holds.clear();
        return;
      }
  }
  for (auto& h : op->holds) netio::RenameBegin(h);
  busy_ = true;
  job::OnThrow over([&] { busy_ = false, ReleaseHolds(*op); });
  // the shell works on its own thread: large trees show its progress dialog while the editor stays responsive
  StartJob([op] { RunFileOp(*op); },
           [op] {
             if (g_wb && g_wb->explorer) g_wb->explorer->OpDone(op);
             else ReleaseHolds(*op);
           },
           NoMemResult([op] { op->hr = E_OUTOFMEMORY; }));  // (OpDone looks at what is on disk, and says it failed)
}

void ExplorerView::OpDone(std::shared_ptr<FileOp> op) {
  job::OnThrow over([&] { busy_ = false, ReleaseHolds(*op); });
  if (!op->started) {  // (nothing was done)
    busy_ = false;
    ReleaseHolds(*op);
    return TellNoMemory(L"文件操作没有进行");
  }
  if (op->prepare && !Prepared(*op)) {  // (its checks on the worker found nothing to do)
    busy_ = false;
    ReleaseHolds(*op);
    return;
  }
  // what is on disk now decides what the documents do: looked at on a worker for a network path (busy_ until then)
  std::vector<wstring> docs;
  for (auto& d : g_wb->Docs())
    if (!d->path.empty())
      for (auto& it : op->items)
        if (PathUnder(d->path, it.src)) {
          docs.push_back(d->path);
          break;
        }
  auto c = std::make_shared<OpCheck>();
  auto work = [op, c, docs, active = active_] {
    if (op->net && !op->items.empty()) netio::TestDelay(op->items[0].src);  // (test hook: a slow share)
    *c = CheckOp(*op, docs, active);
  };
  auto done = [this, op, c] { OpApply(op, *c); };
  auto blind = [this, op] {  // (the open files it moved are not followed)
    OpApply(op, {});
    TellNoMemory(L"无法检查文件操作的结果");
  };
  if (!op->net) return job::Try(work) ? done() : blind();
  RunSoon(work, done, blind, 0);  // (not waited for at all: the shell took its time already, and the saves that waited
                           // for the move add their own wait once it is applied)
}

void ExplorerView::OpApply(std::shared_ptr<FileOp> op, const OpCheck& c) {
  busy_ = false;
  ScopeExit saves([&] { ReleaseHolds(*op); });  // (also when it returns early)
  std::vector<wstring> created;
  if (op->kind != FileOp::Delete) {
    for (size_t i = 0; i < op->items.size() && i < c.items.size(); i++) {
      auto& it = op->items[i];
      auto& r = c.items[i];
      if (!r.use) continue;
      if (op->kind == FileOp::Move) {
        if (r.left) continue;  // skipped or failed, maybe partly: documents of the files that did move follow them
        RetargetDocs(it.src, r.to);
        if (PathUnder(active_, it.src)) active_ = r.to + active_.substr(it.src.size());
      }
      created.push_back(r.to);
    }
    for (auto& [a, b] : c.moved) RetargetDocs(a, b);
    if (!c.active.empty()) active_ = c.active;
    if (op->clipSeq) {  // a cut was pasted: it is used up (Windows Explorer empties the clipboard too)
      ClearClipboardIf(hwnd, op->clipSeq);
      cutSet_.clear();
    }
  } else {
    // unmodified editors of deleted files go away with them; modified ones stay (marked deleted). Items the shell did
    // not delete (permanent delete declined, file in use) keep their editors.
    std::vector<DocPtr> victims;
    for (auto& d : g_wb->Docs())
      if (!d->path.empty() && !d->dirty && !netio::Saving(d.get()) && c.gone.count(Lower(d->path))) victims.push_back(d);
    for (auto& d : victims)
      for (int g = g_wb->GroupCount() - 1; g >= 0; g--)
        if (auto* grp = g_wb->Group(g)) grp->CloseDoc(d.get(), false);
  }
  ReleaseHolds(*op);  // (the documents are where their files are now: the saves that waited go there)
  Refresh();
  if (!created.empty()) SelectPaths(created);
  else if (op->kind == FileOp::Delete && !rows_.empty() && op->focusRow >= 0) {
    SelectOnly(std::min(op->focusRow, (int)rows_.size() - 1));
    EnsureVisible(sel_);
  }
  HRESULT hr = op->hr;
  bool cancelled = op->aborted || hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) || hr == E_ABORT ||
                   hr == (HRESULT)0x80270000L;  // COPYENGINE_E_USER_CANCELLED
  if (FAILED(hr) && !cancelled) g_wb->Notify(L"文件操作失败: " + Trim(LastErrorText((DWORD)hr)), 2);
  Invalidate();
  if (op->kind == FileOp::Delete && !c.stay.empty()) {
    // nothing was deleted for good behind the user's back: what is left is offered for a permanent delete
    const auto& left = c.stay;
    wstring q = (left.size() == 1 ? L"\"" + PathName(left[0]) + L"\" 无法移到回收站"
                                  : L"有 " + std::to_wstring(left.size()) + L" 项无法移到回收站") +
                L" (该位置不支持回收站，或文件太大)，未删除。\n\n要永久删除吗？此操作无法撤消！";
    if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
    if (!root_ || busy_) return;  // (the question runs a message loop)
    auto again = std::make_shared<FileOp>();
    again->kind = FileOp::Delete;
    again->recycle = false;
    again->focusRow = op->focusRow;
    for (auto& p : left)
      if (PathUnder(p, root_->path) && !IEq(p, root_->path)) again->items.push_back({p, L"", L""});
    if (!again->items.empty()) StartOp(again);
  }
}

// ---------------------------------------------------------------- context menu
HMENU ExplorerView::BuildMenu(Node* n) {
  int count = (int)SelectedPaths().size();
  bool multi = count > 1, any = n && count > 0;
  UINT anyFlag = any ? 0 : MF_GRAYED;
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING, kNewFile, L"新建文件...");
  AppendMenuW(m, MF_STRING, kNewFolder, L"新建文件夹...");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  if (n && !n->dir && !multi) {
    AppendMenuW(m, MF_STRING, kOpen, L"打开");
    AppendMenuW(m, MF_STRING, kOpenRight, L"在右侧打开");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(m, MF_STRING, kRevealOs, L"在文件资源管理器中显示\tShift+Alt+R");
  AppendMenuW(m, MF_STRING, kTerminal, L"在集成终端中打开");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | anyFlag, kCut, L"剪切\tCtrl+X");
  AppendMenuW(m, MF_STRING | anyFlag, kCopy, L"复制\tCtrl+C");
  AppendMenuW(m, MF_STRING | (IsClipboardFormatAvailable(CF_HDROP) ? 0 : MF_GRAYED), kPaste, L"粘贴\tCtrl+V");
  AppendMenuW(m, MF_STRING | anyFlag, kDuplicate, L"复制一份");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | anyFlag, kCopyPath, L"复制路径\tShift+Alt+C");
  AppendMenuW(m, MF_STRING | anyFlag, kCopyRelPath, L"复制相对路径");
  AppendMenuW(m, MF_STRING | anyFlag, kCopyRef, L"复制引用 (@路径)\tCtrl+Alt+C");
  AppendMenuW(m, MF_STRING | anyFlag, kSendRef, L"把引用发送到终端");
  AppendMenuW(m, MF_STRING | anyFlag, kCopyMarkdown, L"复制内容为 Markdown (给助手)");
  AppendMenuW(m, MF_STRING | (root_ ? 0 : MF_GRAYED), kCopyTree, L"复制目录结构 (树形文本)");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  {
    // comparing: two selected files directly, or one now and the other later
    std::vector<wstring> sel = n ? SelectedPaths() : std::vector<wstring>{};
    auto isFile = [](const wstring& p) {
      DWORD a = GetFileAttributesW(p.c_str());
      return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    };
    if (sel.size() == 2 && isFile(sel[0]) && isFile(sel[1])) {
      AppendMenuW(m, MF_STRING, kCompareTwo, L"比较所选的两个文件");
      AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    } else if (sel.size() == 2 && IsDir(sel[0]) && IsDir(sel[1])) {
      AppendMenuW(m, MF_STRING, kCompareDirs, L"比较所选的两个文件夹");
      AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    } else if (n && n->dir && !multi) {  // folders: compared in the folder comparison view (foldercmp.h)
      if (!compareLeft_.empty() && !IEq(compareLeft_, n->path) && IsDir(compareLeft_)) {
        wstring name = PathName(compareLeft_);
        for (size_t i = 0; i < name.size(); i++)
          if (name[i] == L'&') name.insert(i++, 1, L'&');
        AppendMenuW(m, MF_STRING, kCompareDirWith, (L"与已选文件夹 \"" + name + L"\" 比较").c_str());
      }
      AppendMenuW(m, MF_STRING, kCompareSelect, L"选择以进行比较");
      AppendMenuW(m, MF_STRING, kCompareDirPick, L"与其他文件夹比较...");
      AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    } else if (n && !n->dir && !multi) {
      if (!compareLeft_.empty() && !IEq(compareLeft_, n->path) && isFile(compareLeft_)) {
        wstring name = PathName(compareLeft_);
        for (size_t i = 0; i < name.size(); i++)  // a literal '&' in a menu label
          if (name[i] == L'&') name.insert(i++, 1, L'&');
        AppendMenuW(m, MF_STRING, kCompareWith, (L"与 \"" + name + L"\" 比较").c_str());
      }
      AppendMenuW(m, MF_STRING, kCompareSelect, L"选择以进行比较");
      AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }
  }
  if (lhist::Enabled() && !multi) {  // local history: a file's versions, the deleted files of a folder
    if (n && !n->dir) AppendMenuW(m, MF_STRING, kLocalHistory, L"查看本地历史");
    else AppendMenuW(m, MF_STRING | (root_ ? 0 : MF_GRAYED), kDeletedHere, L"恢复已删除的文件...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(m, MF_STRING | (any && !multi ? 0 : MF_GRAYED), kRename, L"重命名...\tF2");
  AppendMenuW(m, MF_STRING | anyFlag, kDelete, multi ? L"删除所选项\tDelete" : L"删除\tDelete");
  return m;
}

void ExplorerView::ContextMenu(int row) {
  Node* n = row >= 0 && row < (int)rows_.size() ? rows_[row] : nullptr;
  wstring path = n ? n->path : L"";
  HMENU m = BuildMenu(n);
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (!cmd || !root_) return;
  // the tree may have been reloaded while the menu was open (file watcher, a finished operation): `n` may be freed
  if (n && !(n = Find(path, false))) return;  // gone meanwhile
  RunMenuCommand(cmd, n);
}

void ExplorerView::RunMenuCommand(int cmd, Node* n) {
  if (!root_) return;
  wstring path = n ? n->path : root_->path;
  wstring dir = n ? (n->dir ? n->path : PathParent(n->path)) : root_->path;
  std::vector<wstring> sel = n ? SelectedPaths() : std::vector<wstring>{};
  auto join = [&](auto fn, const wchar_t* sep) {
    wstring s;
    for (auto& p : sel) s += (s.empty() ? L"" : sep) + fn(p);
    return s;
  };
  switch (cmd) {
    case kNewFile: NewEntry(false); break;
    case kNewFolder: NewEntry(true); break;
    case kRevealOs: RevealInExplorer(path); break;
    case kTerminal: g_wb->NewTerminal(dir); break;
    case kCopyPath: SetClipboardText(hwnd, join([](const wstring& p) { return p; }, L"\r\n")); break;
    case kCopyRelPath:
      SetClipboardText(hwnd, join([this](const wstring& p) { return PathRel(p, root_->path); }, L"\r\n"));
      break;
    case kCopyRef: SetClipboardText(hwnd, join([](const wstring& p) { return g_wb->FileReference(p); }, L" ")); break;
    case kSendRef: g_wb->SendToTerminal(join([](const wstring& p) { return g_wb->FileReference(p); }, L" ") + L" "); break;
    case kCopyMarkdown:
      if (!sel.empty()) StartContext(false, sel, L"", true);
      break;
    case kCopyTree: StartContext(true, {ContextTreeDir(sel)}, L"", true); break;
    case kRename: Rename(n); break;
    case kDelete: DeleteSelection(false); break;
    case kCut: CopySelection(true); break;
    case kCopy: CopySelection(false); break;
    case kPaste: Paste(); break;
    case kDuplicate: DuplicateSelection(); break;
    case kCompareSelect:
      compareLeft_ = path;
      g_wb->Notify(L"已选择 " + PathName(path) + (IsDir(path) ? L"，再右键另一个文件夹选择“与已选文件夹比较”" : L"，再右键另一个文件选择“与…比较”"));
      break;
    case kCompareWith:
      if (!compareLeft_.empty()) g_wb->CompareFiles(compareLeft_, path);
      break;
    case kCompareTwo:
      if (sel.size() == 2) g_wb->CompareFiles(sel[0], sel[1]);
      break;
    case kCompareDirs:
      if (sel.size() == 2) foldercmp::Compare(sel[0], sel[1]);
      break;
    case kCompareDirWith:
      if (!compareLeft_.empty()) foldercmp::Compare(compareLeft_, path);
      break;
    case kCompareDirPick: foldercmp::PickAndCompare(path); break;
    case kLocalHistory: lhist::ShowTimeline(path); break;
    case kDeletedHere: lhist::ShowDeleted(n ? path : root_->path); break;
    case kOpen: g_wb->OpenFile(path); break;
    case kOpenRight:
      g_wb->SplitEditor(false);
      g_wb->OpenFile(path, -1, -1, 1);
      break;
  }
}

void ExplorerView::CopySelectedPaths(bool relative) {
  if (sel_ >= 0 && sel_ < (int)rows_.size()) RunMenuCommand(relative ? kCopyRelPath : kCopyPath, rows_[sel_]);
}

void ExplorerView::CopySelectedReferences() {
  if (sel_ < 0 || sel_ >= (int)rows_.size()) return;
  RunMenuCommand(kCopyRef, rows_[sel_]);
  size_t n = SelectedPaths().size();
  g_wb->Notify(n > 1 ? L"已复制 " + std::to_wstring(n) + L" 个文件引用" : L"已复制 " + g_wb->FileReference(rows_[sel_]->path));
}

void ExplorerView::RevealSelected() {
  if (sel_ >= 0 && sel_ < (int)rows_.size()) RunMenuCommand(kRevealOs, rows_[sel_]);
  else if (root_) RunMenuCommand(kRevealOs, nullptr);
}

// ---------------------------------------------------------------- copy as context for an assistant
namespace {
constexpr size_t kCtxMaxFiles = 20000;     // files listed for a Markdown copy (the 1 MB cap stops long before)
constexpr size_t kCtxTreeEntries = 2000;   // lines of a tree
constexpr int kCtxAskFiles = 50;           // above this many files ...
constexpr size_t kCtxAskBytes = 300 << 10; // ... or this much text, confirm first
constexpr uint64_t kCtxProgressMs = 400;   // say "working" when a request takes longer than this
}  // namespace

struct ExplorerView::CtxResult {
  bool tree = false;
  string text;      // UTF-8, LF; "" = nothing to copy
  wstring status;   // the outcome (or why nothing was copied)
  wstring question; // non-empty: confirm before copying
  wstring outFile;  // test hook: write here instead of the clipboard
  bool ask = true;  // false: test hook, skip the confirmation
};

std::vector<wstring> ExplorerView::CommandSelection() const {
  if (SelCount() > 0 || (sel_ >= 0 && sel_ < (int)rows_.size())) return SelectedPaths();
  Doc* d = g_wb ? g_wb->ActiveDoc() : nullptr;
  if (d && !d->path.empty() && IsFile(d->path)) return {d->path};
  return {};
}

// The folder a tree is made of: the selected folder; for a file its folder; for several items the folder containing
// them all; the workspace root when nothing is selected.
wstring ExplorerView::ContextTreeDir(const std::vector<wstring>& sel) const {
  if (!root_) return L"";
  wstring dir;
  for (auto& p : sel) {
    wstring d = IsDir(p) ? p : PathParent(p);
    if (dir.empty()) dir = d;
    while (!dir.empty() && !PathUnder(d, dir)) {
      wstring up = PathParent(dir);
      if (up.empty() || IEq(up, dir)) {
        dir.clear();
        break;
      }
      dir = up;
    }
  }
  return dir.empty() ? root_->path : dir;
}

void ExplorerView::CopyContextMarkdown(const wstring& outFile, bool ask) {
  if (!root_) return;
  auto sel = CommandSelection();
  if (sel.empty()) return g_wb->Notify(L"请先在文件树中选择文件或文件夹。");
  StartContext(false, std::move(sel), outFile, ask);
}

void ExplorerView::CopyContextTree(const wstring& outFile) {
  if (!root_) return;
  StartContext(true, {ContextTreeDir(SelCount() > 0 || sel_ >= 0 ? SelectedPaths() : std::vector<wstring>{})}, outFile, true);
}

void ExplorerView::StartContext(bool tree, std::vector<wstring> targets, wstring outFile, bool ask) {
  if (!root_ || targets.empty()) return;
  uint64_t gen = ++*ctxGen_;  // any older request still running gives up and never delivers
  auto genp = ctxGen_;
  ctxBusy_ = true;
  ctxStatus_.clear();
  wstring root = root_->path;
  StartJob([this, tree, targets = std::move(targets), outFile = std::move(outFile), ask, gen, genp, root] {
    uint64_t t0 = NowMs();
    bool told = false;
    std::function<void()> tell = [genp, gen, tree] {
      if (genp->load() == gen && g_wb) g_wb->Notify(tree ? L"正在读取目录结构…" : L"正在收集文件内容…");
    };
    auto cancelled = [&] {
      if (genp->load() != gen) return true;
      if (!told && NowMs() - t0 > kCtxProgressMs) {
        told = true;
        RunOnUI(tell);
      }
      return false;
    };
    auto r = std::make_shared<CtxResult>();
    r->tree = tree;
    r->outFile = outFile;
    r->ask = ask;
    if (tree) {
      const wstring& dir = targets[0];
      ctx::TreeResult t = ctx::BuildTree(dir, kCtxTreeEntries, cancelled);
      wstring name = IEq(dir, root) ? PathName(dir) : PathRel(dir, root);
      std::replace(name.begin(), name.end(), L'\\', L'/');
      if (!t.shown) {
        r->status = L"\"" + name + L"\" 中没有文件 (或都被 .gitignore 忽略)，未复制。";
      } else {
        r->text = t.text + "\n";
        int all = t.shown + t.omitted;
        r->status = Format(L"已复制 \"%s/\" 的目录结构 (%d 项)", name.c_str(), all);
        if (t.omitted) r->status += Format(L" · 超过 %d 项，另有 %d 项未列出", (int)kCtxTreeEntries, t.omitted);
        if (t.listTruncated) r->status += L" · 文件过多，只列出了一部分";
      }
    } else {
      bool truncated = false;
      auto files = ctx::ExpandSelection(targets, kCtxMaxFiles, &truncated, cancelled);
      ctx::Limits lim;
      ctx::MdResult m = ctx::BuildMarkdown(files, root, lim, cancelled);
      m.listTruncated = truncated;
      r->status = ctx::MdSummary(m, lim);
      if (m.files) {
        r->text = std::move(m.text);
        if (m.files > kCtxAskFiles || r->text.size() > kCtxAskBytes)
          r->question = Format(L"将复制 %d 个文件，约 %s (%s)。\n\n内容较多，粘贴到对话里可能超出长度限制。仍要复制吗？",
                               m.files, ctx::SizeText(r->text.size()).c_str(), ctx::TokenText(m.tokens).c_str());
      }
    }
    if (genp->load() != gen) return;
    RunOnUI([this, gen, genp, r] {
      if (genp->load() == gen) DeliverContext(gen, r);
    });
  }, [this, gen, genp] {
    if (genp->load() != gen) return;
    ctxBusy_ = false;
    ctxStatus_ = L"内存不足，未复制";
    TellNoMemory(L"无法复制");
  });
}

void ExplorerView::DeliverContext(uint64_t gen, std::shared_ptr<CtxResult> r) {
  ctxBusy_ = false;
  if (r->text.empty()) {
    ctxStatus_ = r->status;
    return g_wb->Notify(r->status, 1);
  }
  if (!r->question.empty() && r->ask) {
    ctxStatus_ = L"asking";
    int a = g_wb->Ask(r->question, MB_OKCANCEL | MB_ICONQUESTION);
    if (ctxGen_->load() != gen) return;  // a newer request took over while the dialog was open
    if (a != IDOK) {
      ctxStatus_ = L"已取消，剪贴板未改变。";
      return g_wb->Notify(ctxStatus_);
    }
  }
  wstring clip = ctx::ClipboardText(r->text);
  bool ok = r->outFile.empty() ? SetClipboardText(hwnd, clip) : WriteAtomic(r->outFile, Narrow(clip));
  ctxStatus_ = ok ? r->status : wstring(r->outFile.empty() ? L"无法写入剪贴板。" : L"无法写入文件。");
  g_wb->Notify(ctxStatus_, ok ? 0 : 2);
}

// ---------------------------------------------------------------- test hook
wstring ExplorerView::StateText() {
  auto rel = [this](const wstring& p) { return p.empty() ? wstring(L"-") : IEq(p, root_->path) ? L"." : PathRel(p, root_->path); };
  static const wchar_t* drags[] = {L"none", L"pending", L"active"};
  wstring s = L"busy=" + std::to_wstring(busy_) + L" selected=" + std::to_wstring(SelCount()) +
              L" focus=" + rel(sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_]->path : L"") +
              L" cut=" + std::to_wstring(CutActive() ? cutSet_.size() : 0) + L" drag=" + drags[(int)drag_] +
              L" drop=" + rel(dropDir_) + L" scroll=" + std::to_wstring((int)scroll_) + L"\n";
  for (int i = 0; i < (int)rows_.size(); i++) {
    Node* n = rows_[i];
    s += i == sel_ ? L'>' : L' ';
    s += IsSelected(i) ? L'*' : L' ';
    s += CutActive() && cutSet_.count(Lower(n->path)) ? L'~' : L' ';
    s += L' ';
    s += wstring(DepthOf(n) * 2, L' ') + n->name;
    if (n->dir) s += n->expanded ? L"/ (open)" : L"/";
    s += L"\n";
  }
  return s;
}

wstring ExplorerView::Remote(const wstring& op, const wstring& arg) {
  if (!root_) return L"error: no folder open";
  auto abs = [this](wstring r) {
    r = Trim(r);
    std::replace(r.begin(), r.end(), L'/', L'\\');
    return r.empty() || r == L"." ? root_->path : PathJoin(root_->path, r);
  };
  auto parts = [&] {
    std::vector<wstring> v;
    for (auto& p : Split(arg, L'|'))
      if (!Trim(p).empty()) v.push_back(Trim(p));
    return v;
  };
  struct Confirm {  // remote ops never show confirmation dialogs (they would block the caller)
    bool& f;
    bool old;
    Confirm(bool& b) : f(b), old(b) { f = true; }
    ~Confirm() { f = old; }
  } confirm(autoConfirm_);
  if (op == L"state") return StateText();
  if (op == L"select") {  // select <rel>[|<rel>...]  ("" clears)
    std::vector<wstring> ps;
    for (auto& r : parts()) {
      ps.push_back(abs(r));
      if (!Find(ps.back(), true)) return L"error: not found " + r;
    }
    if (ps.empty()) SelectOnly(-1);
    else SelectPaths(ps);
    return L"ok";
  }
  if (op == L"copy") return CopySelection(false), L"ok";
  if (op == L"cut") return CopySelection(true), L"ok";
  if (op == L"paste") return Paste(), L"ok";
  if (op == L"duplicate") return DuplicateSelection(), L"ok";
  if (op == L"delete") return DeleteSelection(arg == L"permanent"), L"ok";
  if (op == L"esc") return KeyDown(VK_ESCAPE, 0) ? L"ok" : L"ok (nothing to cancel)";
  if (op == L"refresh") return Refresh(), L"ok";
  if (op == L"move" || op == L"copyto") {  // move <src>[|<src>...]|<dstDir>
    auto v = parts();
    if (v.size() < 2) return L"error: " + op + L" <src>[|<src>...]|<dstDir>";
    std::vector<wstring> items;
    for (size_t i = 0; i + 1 < v.size(); i++) items.push_back(abs(v[i]));
    Transfer(items, abs(v.back()), op == L"copyto");
    return L"ok";
  }
  if (op == L"rename") {  // rename <rel>|<new name>
    auto v = parts();
    Node* n = v.size() == 2 ? Find(abs(v[0]), true) : nullptr;
    if (!n || n == root_.get()) return L"error: rename <rel>|<new name>";
    return RenameTo(n, v[1]) ? L"ok" : L"error: rename failed";
  }
  if (op == L"key") {  // key <vk> [mods: 1 ctrl, 2 shift, 4 alt]
    auto v = Split(arg, L' ');
    UINT vk = v.empty() ? 0 : (UINT)_wtoi(v[0].c_str());
    unsigned mods = v.size() > 1 ? (unsigned)_wtoi(v[1].c_str()) : 0;
    return KeyDown(vk, mods) ? L"ok" : L"ok (not handled)";
  }
  if (op == L"rowy") {  // rowy <rel>: y (DIPs, pane coordinates) of the middle of that row
    int r = RowOf(abs(arg));
    if (r < 0) return L"error: row not visible";
    return std::to_wstring((int)(ListTop() + r * RowH() - scroll_ + RowH() / 2));
  }
  if (op == L"mouse") {  // mouse down|dbl|move|up <x> <y> [mods]  (left button, DIPs)
    auto v = Split(arg, L' ');
    if (v.size() < 3) return L"error: mouse down|dbl|move|up <x> <y> [mods]";
    float x = (float)_wtof(v[1].c_str()), y = (float)_wtof(v[2].c_str());
    unsigned mods = v.size() > 3 ? (unsigned)_wtoi(v[3].c_str()) : 0;
    if (v[0] == L"down" || v[0] == L"dbl") MouseDown(x, y, 0, mods, v[0] == L"dbl");
    else if (v[0] == L"move") MouseMove(x, y, mods);
    else if (v[0] == L"up") MouseUp(x, y, 0, mods);
    else return L"error: mouse down|dbl|move|up <x> <y> [mods]";
    return L"ok";
  }
  if (op == L"drop") {  // drop <x> <y>|<file>[|<file>...]: files dropped from outside at a point
    auto v = parts();
    auto xy = v.empty() ? std::vector<wstring>{} : Split(v[0], L' ');
    if (v.size() < 2 || xy.size() < 2) return L"error: drop <x> <y>|<file>[|<file>...]";
    DropFiles(std::vector<wstring>(v.begin() + 1, v.end()), (float)_wtof(xy[0].c_str()), (float)_wtof(xy[1].c_str()));
    return L"ok";
  }
  if (op == L"menu") {  // the context menu for the focused row: "id text [grayed]" per item
    Node* n = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_] : nullptr;
    HMENU m = BuildMenu(n);
    wstring s;
    for (int i = 0; i < GetMenuItemCount(m); i++) {
      wchar_t text[128] = {};
      UINT id = GetMenuItemID(m, i);
      UINT st = GetMenuState(m, i, MF_BYPOSITION);
      if (st & MF_SEPARATOR) {
        s += L"---\n";
        continue;
      }
      GetMenuStringW(m, i, text, 128, MF_BYPOSITION);
      s += std::to_wstring(id) + L" " + text + ((st & MF_GRAYED) ? L" [grayed]" : L"") + L"\n";
    }
    DestroyMenu(m);
    return s;
  }
  if (op == L"menucmd") {  // menucmd <id>: run a context menu command on the focused row
    Node* n = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_] : nullptr;
    RunMenuCommand(_wtoi(arg.c_str()), n);
    return L"ok";
  }
  if (op == L"clip") {  // the shell clipboard as seen by paste
    std::vector<wstring> files;
    bool cut = false;
    if (!GetFileClipboard(hwnd, files, cut)) return L"(no files)";
    wstring s = cut ? L"cut" : L"copy";
    for (auto& f : files) s += L"\n" + f;
    return s;
  }
  if (op == L"busy") return busy_ ? L"1" : L"0";
  // Copy as context, written to a file instead of the clipboard (same path otherwise). They return "started"; poll
  // "ctx.status" ("pending" while the worker runs, "asking" while the confirmation is open, then the status text).
  // ctx.md <outfile>: the selection (as the palette command sees it) without confirmation; ctx.mdask <outfile>: with
  // the confirmation dialog for large results; ctx.tree <outfile>: the tree of ContextTreeDir.
  if (op == L"ctx.md" || op == L"ctx.mdask") {
    auto sel = CommandSelection();
    if (arg.empty() || sel.empty()) return L"error: ctx.md <outfile> (with a selection)";
    CopyContextMarkdown(arg, op == L"ctx.mdask");
    return L"started";
  }
  if (op == L"ctx.tree") {
    if (arg.empty()) return L"error: ctx.tree <outfile>";
    CopyContextTree(arg);
    return L"started";
  }
  if (op == L"ctx.status") return ctxBusy_ ? L"pending" : ctxStatus_;
  return L"error: unknown explorer op " + op;
}
