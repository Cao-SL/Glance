#include "hexview.h"

#include "chrome.h"
#include "editor.h"
#include "languages.h"
#include "localhistory.h"
#include "netio.h"
#include "quickpick.h"
#include "textio.h"
#include "workbench.h"

namespace {
constexpr uint64_t kBlock = 64 * 1024;
constexpr size_t kMaxBlocks = 64;              // 4 MB of the file in memory at most
constexpr uint64_t kCopyLimit = 4ull << 20;    // bytes copied at most
const wchar_t kHexDigits[] = L"0123456789ABCDEF";

HANDLE OpenShared(const wstring& path) {
  // shared for writing and deleting: other programs keep working on the file while it is shown
  return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool ReadAt(HANDLE h, uint64_t off, void* buf, DWORD n, DWORD& got) {
  OVERLAPPED ov{};
  ov.Offset = (DWORD)off;
  ov.OffsetHigh = (DWORD)(off >> 32);
  got = 0;
  if (ReadFile(h, buf, n, &got, &ov)) return true;
  return GetLastError() == ERROR_HANDLE_EOF;
}

bool Printable(int v) { return v >= 0x20 && v < 0x7F; }

EditorGroup* GroupOf(const HexView* v) {
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (g_wb->Group(i)->hex.get() == v) return g_wb->Group(i);
  return nullptr;
}

// the views showing d (a document can be in several groups)
template <class F>
void ForViews(Doc* d, F f) {
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (g_wb->Group(i)->hex->Current() == d) f(g_wb->Group(i)->hex.get());
}

bool ReadOnlyFile(const wstring& path) {
  DWORD a = GetFileAttributesW(path.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY);
}
}  // namespace

// The bytes typed over and not saved: their file values and the new ones (a byte typed back to its file value is
// dropped, so the document is unchanged again), and undo steps as values (they stay valid across saves).
namespace hexview {
struct Edits {
  struct Byte {
    uint8_t file, now;
  };
  std::map<uint64_t, Byte> bytes;
  struct Step {
    uint64_t off;
    uint8_t before, after;
  };
  std::vector<Step> undo, redo;
  uint64_t openNibble = UINT64_MAX;  // the byte whose high digit was typed last: its low digit joins that step
};
}  // namespace hexview

namespace {
hexview::Edits& EditsOf(Doc* d) {
  if (!d->hexEdits) d->hexEdits = std::make_shared<hexview::Edits>();
  return *d->hexEdits;
}

// The document's changed flag follows its edits (shown in its tab, asked about on close).
void SyncDirty(Doc* d) {
  bool dirty = d->hexEdits && !d->hexEdits->bytes.empty();
  if (!dirty) d->diskConflict = false;  // (nothing of ours left to overwrite the disk's version with)
  if (dirty == d->dirty) return;
  d->dirty = dirty;
  g_wb->DocChanged(d);
}

// 覆盖 / 取消 (IDOK / IDCANCEL relabelled; 取消 is the default)
HHOOK g_askHook = nullptr;
LRESULT CALLBACK AskHook(int code, WPARAM wp, LPARAM lp) {
  if (code == HCBT_ACTIVATE) {
    wchar_t cls[16] = {};
    GetClassNameW((HWND)wp, cls, 16);
    if (!wcscmp(cls, L"#32770")) {
      SetDlgItemTextW((HWND)wp, IDOK, L"覆盖(&O)");
      SetDlgItemTextW((HWND)wp, IDCANCEL, L"取消");
      UnhookWindowsHookEx(g_askHook);
      g_askHook = nullptr;
    }
  }
  return CallNextHookEx(nullptr, code, wp, lp);
}

// 覆盖 / 取消 for d: the file changed on disk since it was read. True: overwrite.
bool AskOverwrite(Doc* d) {
  d->diskAsking = true;
  g_askHook = SetWindowsHookExW(WH_CBT, job::UiHook<AskHook>, nullptr, GetCurrentThreadId());
  int r = g_wb->Ask(L"“" + d->title + L"” 已被其他程序修改。\n\n覆盖: 把你修改的 " +
                        FormatCount(d->hexEdits ? d->hexEdits->bytes.size() : 0) + L" 个字节写入磁盘上的文件（其余字节保持磁盘上现在的内容）\n"
                        L"取消: 这次不保存，修改仍保留",
                    MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2);
  if (g_askHook) UnhookWindowsHookEx(g_askHook), g_askHook = nullptr;
  d->diskAsking = false;
  d->diskRecheck = false;
  return r == IDOK;
}

// The save of a Hex doc on a network path (hexview::Save): the file is looked at and the changed bytes are written on
// a worker. What was written is taken off the document's edits when it is done, as long as it was not typed over again.
struct NetHexSave {
  enum Outcome { Written, Failed, Ask, Missing, Truncated, ReadOnly };
  std::weak_ptr<Doc> doc;
  wstring path;
  std::map<uint64_t, uint8_t> bytes;  // offset -> the value written
  uint64_t mtime = 0, size = 0;       // the document's when the save started
  bool conflict = false;              // d->diskConflict then
  bool asked = false;                 // 覆盖 was answered about the file at okTime / okSize
  uint64_t okTime = 0, okSize = 0;
  bool late = false;
  uint64_t token = 0;
  DWORD waited = 0;
  // worker results
  Outcome outcome = Failed;
  uint64_t diskTime = 0, diskSize = 0, after = 0, afterSize = 0;
  wstring err;

  void Run() {
    netio::TestDelay(path);
    uint64_t t = FileTime(path);
    if (!t) return void(outcome = Missing);
    uint64_t sz = FileSize(path);
    if (asked ? t != okTime || sz != okSize : conflict || t != mtime || sz != size)
      return outcome = Ask, diskTime = t, diskSize = sz, void();
    if (bytes.rbegin()->first >= sz) return void(outcome = Truncated);
    if (ReadOnlyFile(path)) return void(outcome = ReadOnly);
    lhist::Keep(path, "precopy");  // (a text file within its size limit; any thread)
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return outcome = Failed, err = L"无法写入文件: " + LastErrorText(), void();
    ScopeExit close([h] { CloseHandle(h); });
    bool ok = true;
    string run;
    run.reserve(std::min<size_t>(bytes.size(), 1u << 20) + 1);  // (nothing may fail between two writes)
    uint64_t runAt = 0;
    auto flush = [&] {
      if (run.empty() || !ok) return;
      OVERLAPPED ov{};
      ov.Offset = (DWORD)runAt;
      ov.OffsetHigh = (DWORD)(runAt >> 32);
      DWORD put = 0;
      if (!WriteFile(h, run.data(), (DWORD)run.size(), &put, &ov) || put != run.size()) ok = false, err = L"保存失败: " + LastErrorText();
      run.clear();
    };
    for (auto& [off, v] : bytes) {
      if (!run.empty() && (off != runAt + run.size() || run.size() >= (1u << 20))) flush();
      if (run.empty()) runAt = off;
      run += (char)v;
    }
    flush();
    if (!ok) return void(outcome = Failed);
    after = FileTime(path);
    afterSize = FileSize(path);
    outcome = Written;
  }
};
// 覆盖 was answered for this document's save to a network path, about the file at that time stamp and size
struct {
  Doc* doc = nullptr;
  uint64_t time = 0, size = 0;
} g_hexOverwriteOk;

bool NetSave(Doc* d);

bool NetSaveDone(const std::shared_ptr<NetHexSave>& s) {
  netio::SaveEnded e;
  if (s->late) e = netio::SaveEnd(s->token);
  DocPtr d = s->doc.lock();
  auto& docs = g_wb->Docs();
  if (s->outcome == NetHexSave::Written) netio::Wrote(s->path);
  bool open = d && std::find(docs.begin(), docs.end(), d) != docs.end() && d->kind == DocKind::Hex && IEq(d->path, s->path);
  bool ok = false;
  switch (s->outcome) {
    case NetHexSave::Written: {
      ok = true;
      lhist::Saved(s->path);
      if (!open) break;
      // what was written is no longer an edit; a byte typed over again meanwhile stays one (against the new file value)
      if (d->hexEdits) {
        auto& b = d->hexEdits->bytes;
        for (auto& [off, v] : s->bytes)
          if (auto it = b.find(off); it != b.end()) {
            if (it->second.now == v) b.erase(it);
            else it->second.file = v;
          }
        if (b.empty()) d->hexEdits->openNibble = UINT64_MAX;
      }
      d->mtime = s->after;
      d->size = s->afterSize;
      d->diskConflict = false;
      SyncDirty(d.get());
      ForViews(d.get(), [](HexView* v) { v->Reload(); });  // (their cached blocks hold the old bytes)
      g_wb->Notify(L"已保存 " + FormatCount(s->bytes.size()) + L" 个字节的修改: " + s->path);
      break;
    }
    case NetHexSave::Ask:
      if (!open) break;
      if (d->diskAsking) {  // (a question about this file is open already)
        d->diskConflict = true;
        break;
      }
      if (AskOverwrite(d.get())) {
        if (std::find(docs.begin(), docs.end(), d) == docs.end()) break;  // closed meanwhile
        // the version asked about may be written over; changed once more meanwhile: the worker asks again
        g_hexOverwriteOk = {d.get(), s->diskTime, s->diskSize};
        ok = NetSave(d.get());
        g_hexOverwriteOk = {};
      } else if (std::find(docs.begin(), docs.end(), d) != docs.end()) {
        d->diskConflict = true;  // (the next Ctrl+S asks again)
      }
      break;
    case NetHexSave::Missing: g_wb->Notify(L"无法保存: 文件已不存在: " + s->path, 2); break;
    case NetHexSave::Truncated:
      g_wb->Notify(L"无法保存: 文件已被其他程序截短，有修改的字节已在文件末尾之后。", 2);
      break;
    case NetHexSave::ReadOnly: g_wb->Notify(L"无法保存: “" + PathName(s->path) + L"” 是只读文件。", 2); break;
    case NetHexSave::Failed: g_wb->Notify(s->err, 2); break;
  }
  if (open) {
    if (e.recheck && !netio::Saving(d.get())) g_wb->ReloadIfChanged(d.get());  // (seen on disk meanwhile)
    if (e.again >= 0 && d->dirty && !netio::Saving(d.get())) NetSave(d.get());
  }
  g_wb->UpdateStatus();
  return ok;
}

// hexview::Save for a file on a network path. Done within the wait: as a local save; else true (going on: 正在保存…
// in the status bar, the tab keeps its dot until it is written).
bool NetSave(Doc* d) {
  if (!d->hexEdits || d->hexEdits->bytes.empty()) return true;
  if (netio::Saving(d)) {  // one write of a file at a time: this one follows once the one in flight has ended
    netio::SaveAgain(d, 0);
    return true;
  }
  DocPtr keep = g_wb->Share(d);
  if (!keep) return false;
  auto s = std::make_shared<NetHexSave>();
  s->doc = keep;
  s->path = d->path;
  for (auto& [off, b] : d->hexEdits->bytes) s->bytes[off] = b.now;
  s->mtime = d->mtime;
  s->size = d->size;
  s->conflict = d->diskConflict;
  if (g_hexOverwriteOk.doc == d) s->asked = true, s->okTime = g_hexOverwriteOk.time, s->okSize = g_hexOverwriteOk.size;
  s->waited = netio::WaitMs(true);
  if (!RunSoon([s] { s->Run(); }, [s] {
        if (s->late) NetSaveDone(s);
      }, NoMemResult([s] { s->outcome = NetHexSave::Failed, s->err = L"保存失败: 内存不足"; }), s->waited))
    return NetSaveDone(s);
  s->late = true;
  s->token = netio::SaveBegin(keep, s->path, s->waited);
  return true;
}
}  // namespace

// ---------------------------------------------------------------- documents
namespace hexview {
bool SniffBinary(const wstring& path) {
  HANDLE h = OpenShared(path);
  if (h == INVALID_HANDLE_VALUE) return false;  // (the text loader reports the error)
  char buf[8192];
  DWORD got = 0;
  bool ok = ReadAt(h, 0, buf, sizeof buf, got);
  CloseHandle(h);
  return ok && got > 0 && LooksBinary(buf, got);
}

static void InitDocAs(Doc* d, bool binary, uint64_t size, uint64_t mtime) {
  d->kind = DocKind::Hex;
  d->binary = binary;
  d->readOnly = true;
  d->lang = PlainLang();
  d->size = size;
  d->mtime = mtime;
  d->title = binary ? PathName(d->path) : PathName(d->path) + L" (十六进制)";
  d->tip = d->path;
}

void InitDoc(Doc* d, bool binary) { InitDocAs(d, binary, FileSize(d->path), FileTime(d->path)); }

void OpenAsHex(const wstring& raw) {
  if (raw.empty()) return;
  wstring path = NormPath(FullPath(raw));
  EditorGroup* g = g_wb->ActiveGroup();
  if (!g) return;
  for (auto& d : g_wb->Docs())
    if (d->kind == DocKind::Hex && IEq(d->path, path)) return g->ShowDoc(d, true);
  if (IsNetworkPath(path)) {  // looked at on a worker (the share may not answer); the tab comes when it has
    struct R {
      DWORD attr = INVALID_FILE_ATTRIBUTES;
      uint64_t size = 0, mtime = 0;
      wstring err;
    };
    auto r = std::make_shared<R>();
    bool late = RunSoon([r, path] {
      netio::TestDelay(path);
      r->attr = GetFileAttributesW(path.c_str());
      if (r->attr == INVALID_FILE_ATTRIBUTES) return void(r->err = LastErrorText());
      r->size = FileSize(path);
      r->mtime = FileTime(path);
    }, [r, path] {
      if (!g_wb) return;
      EditorGroup* g = g_wb->ActiveGroup();
      if (!g) return;
      for (auto& d : g_wb->Docs())  // (asked twice meanwhile: one tab)
        if (d->kind == DocKind::Hex && IEq(d->path, path)) return g->ShowDoc(d, true);
      if (r->attr == INVALID_FILE_ATTRIBUTES) return g_wb->Notify(L"无法打开 " + path + L": " + r->err, 2);
      if (r->attr & FILE_ATTRIBUTE_DIRECTORY) return g_wb->Notify(L"文件不存在: " + path, 2);
      auto d = std::make_shared<Doc>();
      d->path = path;
      InitDocAs(d.get(), false, r->size, r->mtime);
      g_wb->Docs().push_back(d);
      g->ShowDoc(d, true);
    }, NoMemResult([r] { r->attr = INVALID_FILE_ATTRIBUTES, r->err = kNoMemText; }), netio::WaitMs(false));
    if (late) g_wb->Notify(L"正在打开 " + PathName(path) + L"（网络位置）…");
    return;
  }
  if (!IsFile(path)) return g_wb->Notify(L"文件不存在: " + path, 2);
  auto d = std::make_shared<Doc>();
  d->path = path;
  InitDoc(d.get(), false);
  g_wb->Docs().push_back(d);
  g->ShowDoc(d, true);
}

bool ParseOffset(const wstring& in, uint64_t& off) {
  wstring s;
  for (wchar_t c : Trim(in))
    if (c != L' ' && c != L'_' && c != L',') s += (wchar_t)towlower(c);
  bool hex = false;
  if (s.size() > 2 && s[0] == L'0' && s[1] == L'x') hex = true, s = s.substr(2);
  else if (s.size() > 1 && (s[0] == L'$' || s[0] == L'#')) hex = true, s = s.substr(1);
  else if (s.size() > 1 && s.back() == L'h') hex = true, s.pop_back();
  if (s.empty()) return false;
  for (wchar_t c : s) {
    if (c >= L'a' && c <= L'f') hex = true;  // "1f40": hex digits with a letter
    else if (c < L'0' || c > L'9') return false;
  }
  uint64_t v = 0, base = hex ? 16 : 10;
  for (wchar_t c : s) {
    uint64_t d = c <= L'9' ? c - L'0' : c - L'a' + 10;
    if (v > (UINT64_MAX - d) / base) return false;
    v = v * base + d;
  }
  off = v;
  return true;
}

bool Save(Doc* d) {
  if (!d || d->kind != DocKind::Hex || d->path.empty()) return false;
  if (!d->hexEdits || d->hexEdits->bytes.empty()) return true;
  if (IsNetworkPath(d->path)) {  // (the share may not answer: looked at and written on a worker)
    if (d->diskAsking) return false;  // (a question about this file is open already)
    return NetSave(d);
  }
  DocPtr keep = g_wb->Share(d);
  if (!keep) return false;
  wstring path = d->path;
  uint64_t t = FileTime(path);
  if (!t) return g_wb->Notify(L"无法保存: 文件已不存在: " + path, 2), false;
  // changed on disk since it was read (or since the watcher said so): the other version is overwritten only if asked
  if (d->diskConflict || d->DiskDiffers(t)) {
    if (d->diskAsking) return false;  // (a question about this file is open already)
    bool overwrite = AskOverwrite(d);
    auto& docs = g_wb->Docs();
    if (std::find(docs.begin(), docs.end(), keep) == docs.end()) return false;  // closed meanwhile
    if (!overwrite) {
      d->diskConflict = true;  // (the next Ctrl+S asks again)
      return false;
    }
    if (!d->hexEdits || d->hexEdits->bytes.empty()) return true;
  }
  Edits& e = *d->hexEdits;
  if (e.bytes.rbegin()->first >= FileSize(path))
    return g_wb->Notify(L"无法保存: 文件已被其他程序截短，有修改的字节已在文件末尾之后。", 2), false;
  if (ReadOnlyFile(path)) return g_wb->Notify(L"无法保存: “" + d->title + L"” 是只读文件。", 2), false;
  // what the file holds now, into local history (a text file within its size limit; nothing is read otherwise)
  lhist::Keep(path, "precopy");
  HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return g_wb->Notify(L"无法写入文件: " + LastErrorText(), 2), false;
  // in place, a write per run of adjacent changed bytes: the rest of the file is never read or copied
  ScopeExit close([h] { CloseHandle(h); });
  bool ok = true;
  wstring err;
  string run;
  run.reserve(std::min<size_t>(e.bytes.size(), 1u << 20) + 1);  // (nothing may fail between two writes)
  uint64_t runAt = 0;
  auto flush = [&] {
    if (run.empty() || !ok) return;
    OVERLAPPED ov{};
    ov.Offset = (DWORD)runAt;
    ov.OffsetHigh = (DWORD)(runAt >> 32);
    DWORD put = 0;
    if (!WriteFile(h, run.data(), (DWORD)run.size(), &put, &ov) || put != run.size()) ok = false, err = LastErrorText();
    run.clear();
  };
  for (auto& [off, b] : e.bytes) {
    if (!run.empty() && (off != runAt + run.size() || run.size() >= (1u << 20))) flush();
    if (run.empty()) runAt = off;
    run += (char)b.now;
  }
  flush();
  if (!ok) return g_wb->Notify(L"保存失败: " + err, 2), false;  // (the changes stay: writing them again is harmless)
  size_t n = e.bytes.size();
  e.bytes.clear();
  e.openNibble = UINT64_MAX;
  d->mtime = FileTime(path);
  d->size = FileSize(path);
  d->diskConflict = false;
  SyncDirty(d);
  ForViews(d, [](HexView* v) { v->Reload(); });  // (their cached blocks hold the old bytes)
  lhist::Saved(path);
  g_wb->Notify(L"已保存 " + FormatCount(n) + L" 个字节的修改: " + path);
  return true;
}
}  // namespace hexview

// ---------------------------------------------------------------- view
HexView::HexView() = default;
HexView::~HexView() = default;

void HexView::SetDoc(DocPtr d) {
  doc_ = std::move(d);
  cache_.clear();
  readError_.clear();
  gen_++;
  reading_ = readLate_ = false;
  retryAt_ = 0;
  readOnlyAttr_ = -1;
  net_ = doc_ && IsNetworkPath(doc_->path);
  // (on a network path the size the document was opened / last changed with: the share is not asked here)
  size_ = !doc_ ? 0 : net_ ? doc_->size : FileSize(doc_->path);
  top_ = caret_ = anchor_ = 0;
  selecting_ = false;
  nibble_ = 0;
  if (!fmt_) ApplyZoom(g_wb->editorZoom);
  Relayout();
  Changed();
}

void HexView::Reload() {
  if (!doc_) return;
  cache_.clear();
  readError_.clear();
  gen_++;
  reading_ = readLate_ = false;
  retryAt_ = 0;
  readOnlyAttr_ = -1;
  // (network path: the size the caller put in the document, looked at on a worker; ReloadIfChanged, a save)
  size_ = net_ ? doc_->size : FileSize(doc_->path);
  uint64_t last = size_ ? size_ - 1 : 0;
  caret_ = std::min(caret_, last);
  anchor_ = std::min(anchor_, last);
  ClampTop();
  Changed();
}

void HexView::ApplyZoom(int zoom) {
  fontSize_ = 14.f * std::clamp(10.5f + zoom, 6.f, 40.f) / 10.5f;
  fmt_ = gfx::MakeFormat(gfx::MonoFont(), fontSize_);
  DWRITE_TRIMMING none{DWRITE_TRIMMING_GRANULARITY_NONE, 0, 0};
  fmt_->SetTrimming(&none, nullptr);
  rowH_ = std::round(fontSize_ * 1.36f);
  ComPtr<IDWriteTextLayout> l;
  gfx::DW()->CreateTextLayout(L"0000000000", 10, fmt_.Get(), 1000, 100, &l);
  DWRITE_TEXT_METRICS m{};
  if (l) l->GetMetrics(&m);
  charW_ = m.widthIncludingTrailingWhitespace / 10;
  if (charW_ <= 0) charW_ = fontSize_ * 0.6f;
  Relayout();
  Invalidate();
}

int HexView::Digits() const {
  int n = 8;
  for (uint64_t v = size_ ? (size_ - 1) >> 32 : 0; v; v >>= 4) n++;
  return n;
}

float HexView::WidthFor(int bpr) const {
  float hexEnd = XHex() + (3 * (bpr - 1) + (bpr == 16 ? 1 : 0) + 2) * charW_;
  return hexEnd + 3 * charW_ + bpr * charW_ + 30;  // ASCII, then room for the scrollbar
}

int HexView::VisibleRows() const { return std::max(1, (int)((H() - HeaderH()) / rowH_)); }

void HexView::Relayout() {
  int want = W() <= 0 || W() >= WidthFor(16) ? 16 : 8;
  if (want != bpr_) {
    bpr_ = want;
    top_ -= top_ % bpr_;
    EnsureVisible(caret_);
  }
  ClampTop();
}

void HexView::Resized() {
  Relayout();
  Invalidate();
}

void HexView::ClampTop() {
  uint64_t rows = Rows(), vis = (uint64_t)VisibleRows();
  uint64_t maxTop = rows > vis ? (rows - vis) * bpr_ : 0;
  top_ = std::min(top_, maxTop);
  top_ -= top_ % bpr_;
}

void HexView::EnsureVisible(uint64_t off) {
  uint64_t row = off / bpr_, topRow = top_ / bpr_, vis = (uint64_t)VisibleRows();
  if (row < topRow) top_ = row * bpr_;
  else if (row >= topRow + vis) top_ = (row - vis + 1) * bpr_;
  ClampTop();
}

void HexView::Changed() {
  Invalidate();
  if (onState) onState();
}

void HexView::MoveCaret(uint64_t off, bool extend) {
  nibble_ = 0;
  off = size_ ? std::min(off, size_ - 1) : 0;
  caret_ = off;
  if (!extend) anchor_ = off;
  EnsureVisible(off);
  Changed();
}

void HexView::GotoOffset(uint64_t off) {
  if (!doc_ || !size_) return;
  off = std::min(off, size_ - 1);
  caret_ = anchor_ = off;
  nibble_ = 0;
  uint64_t row = off / bpr_, topRow = top_ / bpr_, vis = (uint64_t)VisibleRows();
  if (row < topRow || row >= topRow + vis) top_ = (row > vis / 2 ? row - vis / 2 : 0) * bpr_;  // centered
  ClampTop();
  Changed();
}

void HexView::SelectAll() {
  if (!size_) return;
  anchor_ = 0;
  caret_ = size_ - 1;
  Changed();
}

void HexView::SaveView(uint64_t& top, uint64_t& caret, uint64_t& anchor) const {
  top = top_, caret = caret_, anchor = anchor_;
}

void HexView::RestoreView(uint64_t top, uint64_t caret, uint64_t anchor) {
  uint64_t last = size_ ? size_ - 1 : 0;
  caret_ = std::min(caret, last);
  anchor_ = std::min(anchor, last);
  top_ = top - top % bpr_;
  ClampTop();
  Changed();
}

// ---------------------------------------------------------------- reading
void HexView::Load(uint64_t from, uint64_t to) {
  to = std::min(to, size_);
  if (!doc_ || from >= to) return;
  std::vector<uint64_t> missing;
  for (uint64_t b = from / kBlock; b <= (to - 1) / kBlock; b++) {
    auto it = std::find_if(cache_.begin(), cache_.end(), [b](const Block& k) { return k.index == b; });
    if (it != cache_.end()) it->used = ++clock_;
    else missing.push_back(b);
  }
  if (missing.empty()) return;
  if (net_) return LoadNet(missing);
  HANDLE h = OpenShared(doc_->path);
  if (h == INVALID_HANDLE_VALUE) {  // (not cached: tried again at the next paint)
    readError_ = LastErrorText();
    return;
  }
  readError_.clear();
  for (uint64_t b : missing) {
    Block blk;
    blk.index = b;
    blk.used = ++clock_;
    blk.data.resize((size_t)std::min<uint64_t>(kBlock, size_ - b * kBlock));
    DWORD got = 0;
    if (ReadAt(h, b * kBlock, blk.data.data(), (DWORD)blk.data.size(), got)) {
      blk.data.resize(got);  // (shorter: the file shrank; the watcher reloads it)
      blk.ok = true;
    } else {
      readError_ = LastErrorText();
      blk.data.clear();
    }
    if (cache_.size() >= kMaxBlocks) {
      auto lru = std::min_element(cache_.begin(), cache_.end(), [](const Block& a, const Block& c) { return a.used < c.used; });
      *lru = std::move(blk);
    } else {
      cache_.push_back(std::move(blk));
    }
  }
  CloseHandle(h);
}

// The blocks read on a worker, one read at a time for the view: what is still missing when it is done is asked for
// by the paint that follows. Waits up to 150 ms for it (a share that answers at once looks like a local disk), none
// once a read was late (a share that does not answer must not hold up every paint).
void HexView::LoadNet(const std::vector<uint64_t>& missing) {
  if (reading_ || NowMs() < retryAt_) return;
  struct R {
    wstring path;
    uint64_t size = 0;
    std::vector<Block> blocks;
    bool opened = false;
    DWORD attr = INVALID_FILE_ATTRIBUTES;
    wstring err;
    uint64_t ms = 0;  // how long the worker took
  };
  auto r = std::make_shared<R>();
  r->path = doc_->path;
  r->size = size_;
  for (uint64_t b : missing) {
    Block blk;
    blk.index = b;
    r->blocks.push_back(std::move(blk));
  }
  reading_ = true;
  auto late = std::make_shared<bool>(false);
  std::weak_ptr<char> alive = alive_;
  uint64_t gen = gen_;
  *late = RunSoon([r] {
    uint64_t t0 = NowMs();
    ScopeExit took{[&] { r->ms = NowMs() - t0; }};
    netio::TestDelay(r->path);
    HANDLE h = OpenShared(r->path);
    if (h == INVALID_HANDLE_VALUE) return void(r->err = LastErrorText());
    ScopeExit close([h] { CloseHandle(h); });
    r->opened = true;
    r->attr = GetFileAttributesW(r->path.c_str());
    for (auto& blk : r->blocks) {
      blk.data.resize((size_t)std::min<uint64_t>(kBlock, r->size - blk.index * kBlock));
      DWORD got = 0;
      if (ReadAt(h, blk.index * kBlock, blk.data.data(), (DWORD)blk.data.size(), got)) {
        blk.data.resize(got);  // (shorter: the file shrank; the watcher reloads it)
        blk.ok = true;
      } else {
        if (r->err.empty()) r->err = LastErrorText();
        blk.data.clear();
      }
    }
  }, [this, r, alive, gen, late] {
    if (!alive.lock() || gen != gen_) return;  // (the view went away, or shows another file / version now)
    reading_ = readLate_ = false;
    netSlow_ = r->ms > 150;  // (a share that answers at once again gets its wait again)
    readError_ = r->err;
    if (!r->opened) {
      retryAt_ = NowMs() + 3000;  // (not at every paint: a share that is gone answers each open after a long wait)
    } else {
      if (r->attr != INVALID_FILE_ATTRIBUTES) readOnlyAttr_ = (r->attr & FILE_ATTRIBUTE_READONLY) ? 1 : 0;
      for (auto& blk : r->blocks) {
        blk.used = ++clock_;
        auto it = std::find_if(cache_.begin(), cache_.end(), [&](const Block& k) { return k.index == blk.index; });
        if (it != cache_.end()) *it = std::move(blk);
        else if (cache_.size() >= kMaxBlocks) {
          auto lru = std::min_element(cache_.begin(), cache_.end(), [](const Block& a, const Block& c) { return a.used < c.used; });
          *lru = std::move(blk);
        } else {
          cache_.push_back(std::move(blk));
        }
      }
    }
    if (*late) Changed();  // (repaint: the rows, and the status bar's byte value; in time: the caller goes on with them)
  }, NoMemResult([r] { r->opened = false, r->err = kNoMemText; }), netSlow_ ? 0 : netio::WaitMs(false));
  if (*late) {
    readLate_ = true;
    netSlow_ = true;
    Invalidate();  // (正在读取…)
  }
}

int HexView::ByteAt(uint64_t off) {
  uint64_t b = off / kBlock;
  for (auto& k : cache_)
    if (k.index == b) {
      size_t i = (size_t)(off % kBlock);
      return k.ok && i < k.data.size() ? k.data[i] : -1;
    }
  return -1;
}

bool HexView::ReadRange(uint64_t off, size_t n, string& out, wstring* err) const {
  out.clear();
  if (!doc_) return false;
  HANDLE h = OpenShared(doc_->path);
  if (h == INVALID_HANDLE_VALUE) {
    if (err) *err = LastErrorText();
    return false;
  }
  out.resize(n);
  size_t done = 0;
  bool ok = true;
  while (done < n) {
    DWORD got = 0;
    if (!ReadAt(h, off + done, out.data() + done, (DWORD)std::min<size_t>(n - done, 1u << 20), got)) {
      if (err) *err = LastErrorText();
      ok = false;
      break;
    }
    if (!got) break;
    done += got;
  }
  CloseHandle(h);
  out.resize(done);
  if (doc_->hexEdits)  // the bytes as shown: typed over
    for (auto it = doc_->hexEdits->bytes.lower_bound(off); it != doc_->hexEdits->bytes.end() && it->first < off + done; ++it)
      out[(size_t)(it->first - off)] = (char)it->second.now;
  return ok;
}

// ---------------------------------------------------------------- editing
int HexView::Value(uint64_t off) {
  if (doc_ && doc_->hexEdits) {
    auto& b = doc_->hexEdits->bytes;
    if (auto it = b.find(off); it != b.end()) return it->second.now;
  }
  if (off >= size_) return -1;
  Load(off, off + 1);
  return ByteAt(off);
}

bool HexView::Edited(uint64_t off) const { return doc_ && doc_->hexEdits && doc_->hexEdits->bytes.count(off); }

bool HexView::CanEdit() {
  if (!doc_ || !size_) return false;
  if (net_) {  // (the share is not asked here: what the worker that read the bytes saw; a save checks again)
    if (doc_->deleted) return g_wb->Notify(L"文件已不存在，不能修改。", 1), false;
    if (readOnlyAttr_ == 1) return g_wb->Notify(L"“" + doc_->title + L"” 是只读文件，不能修改。", 1), false;
    if (Value(caret_) < 0)
      return g_wb->Notify(readError_.empty() ? L"正在读取光标处的字节（网络位置），请稍候再修改。" : L"无法读取光标处的字节，不能修改。", 1), false;
    return true;
  }
  if (doc_->deleted || !IsFile(doc_->path)) return g_wb->Notify(L"文件已不存在，不能修改。", 1), false;
  if (ReadOnlyFile(doc_->path)) return g_wb->Notify(L"“" + doc_->title + L"” 是只读文件，不能修改。", 1), false;
  if (!doc_->dirty) {  // (the first change: a read-only volume, e.g. a CD, refuses too)
    wchar_t vol[MAX_PATH] = {};
    DWORD flags = 0;
    if (GetVolumePathNameW(doc_->path.c_str(), vol, MAX_PATH) &&
        GetVolumeInformationW(vol, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0) && (flags & FILE_READ_ONLY_VOLUME))
      return g_wb->Notify(L"“" + doc_->title + L"” 在只读的磁盘上，不能修改。", 1), false;
  }
  if (Value(caret_) < 0) return g_wb->Notify(L"无法读取光标处的字节，不能修改。", 1), false;
  return true;
}

void HexView::Apply(uint64_t off, uint8_t v) {
  auto& e = EditsOf(doc_.get());
  if (auto it = e.bytes.find(off); it != e.bytes.end()) {
    if (v == it->second.file) e.bytes.erase(it);  // typed back to what the file has
    else it->second.now = v;
    return;
  }
  if (off >= size_) return;
  Load(off, off + 1);
  int f = ByteAt(off);
  if (f >= 0 && f != v) e.bytes[off] = {(uint8_t)f, v};
}

void HexView::Put(uint64_t off, uint8_t v, bool joinNibble) {
  int before = Value(off);
  if (before < 0) return;
  auto& e = EditsOf(doc_.get());
  if (joinNibble && e.openNibble == off && !e.undo.empty() && e.undo.back().off == off) e.undo.back().after = v;
  else e.undo.push_back({off, (uint8_t)before, v});
  e.redo.clear();
  Apply(off, v);
}

void HexView::Edit(uint64_t off) {
  Doc* d = doc_.get();
  SyncDirty(d);
  ForViews(d, [this](HexView* v) {
    if (v != this) v->Invalidate();
  });
  caret_ = anchor_ = std::min(off, size_ ? size_ - 1 : 0);
  EnsureVisible(caret_);
  Changed();
}

void HexView::Undo(bool redo) {
  if (!doc_ || !doc_->hexEdits) return;
  auto& e = *doc_->hexEdits;
  auto& from = redo ? e.redo : e.undo;
  auto& to = redo ? e.undo : e.redo;
  if (from.empty()) return;
  auto s = from.back();
  from.pop_back();
  to.push_back(s);
  e.openNibble = UINT64_MAX;
  nibble_ = 0;
  Apply(s.off, redo ? s.after : s.before);
  Edit(s.off);
}

void HexView::Char(wchar_t ch) {
  if (!doc_ || !size_ || ch < 0x20 || ch == 0x7F) return;
  int digit = ch >= L'0' && ch <= L'9' ? ch - L'0' : ch >= L'a' && ch <= L'f' ? ch - L'a' + 10
            : ch >= L'A' && ch <= L'F' ? ch - L'A' + 10 : -1;
  if (text_ && ch > 0x7E)
    return g_wb->Notify(L"文本列只能输入 ASCII 字符；其他字节请在十六进制列输入 (Tab 切换)。", 1);
  if (!text_ && digit < 0) {
    if (ch != L' ') g_wb->Notify(L"十六进制列只能输入 0–9、A–F；按 Tab 切换到文本列。", 1);
    return;
  }
  if (anchor_ != caret_) {  // typing over a selection starts at its first byte
    caret_ = anchor_ = std::min(anchor_, caret_);
    nibble_ = 0;
  }
  if (!CanEdit()) return;
  auto& e = EditsOf(doc_.get());
  uint64_t at = caret_, next = caret_ + 1 < size_ ? caret_ + 1 : caret_;
  if (text_) {
    Put(at, (uint8_t)ch, false);
    e.openNibble = UINT64_MAX;
    return Edit(next);
  }
  int v = Value(at);
  if (nibble_ == 0) {
    Put(at, (uint8_t)((digit << 4) | (v & 0x0F)), false);
    e.openNibble = at;
    Edit(at);
    nibble_ = 1;
    return Invalidate();
  }
  Put(at, (uint8_t)((v & 0xF0) | digit), true);
  e.openNibble = UINT64_MAX;
  nibble_ = 0;
  Edit(next);
}

wstring HexView::SelectionHex() {
  if (!size_) return L"";
  uint64_t lo = std::min(anchor_, caret_), hi = std::max(anchor_, caret_);
  uint64_t n = std::min<uint64_t>(hi - lo + 1, kCopyLimit);
  string bytes;
  if (!ReadRange(lo, (size_t)n, bytes, nullptr)) return L"";
  wstring s;
  s.reserve(bytes.size() * 3 + bytes.size() / 8);
  for (size_t i = 0; i < bytes.size(); i++) {
    if (i) s += i % 16 == 0 ? L"\r\n" : L" ";
    unsigned char v = (unsigned char)bytes[i];
    s += kHexDigits[v >> 4];
    s += kHexDigits[v & 15];
  }
  return s;
}

namespace {
wstring HexText(const string& bytes) {
  wstring s;
  s.reserve(bytes.size() * 3 + bytes.size() / 8);
  for (size_t i = 0; i < bytes.size(); i++) {
    if (i) s += i % 16 == 0 ? L"\r\n" : L" ";
    unsigned char v = (unsigned char)bytes[i];
    s += kHexDigits[v >> 4];
    s += kHexDigits[v & 15];
  }
  return s;
}
wstring AsciiText(const string& bytes) {
  wstring s;
  s.reserve(bytes.size());
  for (char ch : bytes) s += Printable((unsigned char)ch) ? (wchar_t)ch : L'.';
  return s;
}
}  // namespace

// Copy on a network path: the selection read on a worker (the bytes as shown when it was asked: typed over), put on
// the clipboard when they come, unless the view went away or shows another file meanwhile.
void HexView::CopyNet(uint64_t lo, uint64_t n, bool asText) {
  struct R {
    wstring path;
    uint64_t lo = 0;
    size_t n = 0;
    string bytes;
    bool ok = false;
    wstring err;
  };
  auto r = std::make_shared<R>();
  r->path = doc_->path;
  r->lo = lo;
  r->n = (size_t)n;
  std::map<uint64_t, uint8_t> typed;
  if (doc_->hexEdits)
    for (auto it = doc_->hexEdits->bytes.lower_bound(lo); it != doc_->hexEdits->bytes.end() && it->first < lo + n; ++it)
      typed[it->first] = it->second.now;
  std::weak_ptr<char> alive = alive_;
  std::weak_ptr<Doc> wd = doc_;
  bool more = n < (std::max(anchor_, caret_) - lo + 1);
  auto late = std::make_shared<bool>(false);
  *late = RunSoon([r] {
    netio::TestDelay(r->path);
    HANDLE h = OpenShared(r->path);
    if (h == INVALID_HANDLE_VALUE) return void(r->err = LastErrorText());
    ScopeExit close([h] { CloseHandle(h); });
    r->bytes.resize(r->n);
    size_t done = 0;
    r->ok = true;
    while (done < r->n) {
      DWORD got = 0;
      if (!ReadAt(h, r->lo + done, r->bytes.data() + done, (DWORD)std::min<size_t>(r->n - done, 1u << 20), got)) {
        r->err = LastErrorText();
        r->ok = false;
        break;
      }
      if (!got) break;
      done += got;
    }
    r->bytes.resize(done);
  }, [this, r, alive, wd, typed = std::move(typed), asText, more, late] {
    if (!alive.lock() || !wd.lock() || doc_ != wd.lock()) return;  // (the view went away or shows another file)
    if (!r->ok) return g_wb->Notify(L"无法读取文件: " + r->err, 2);
    for (auto& [off, v] : typed)
      if (off - r->lo < r->bytes.size()) r->bytes[(size_t)(off - r->lo)] = (char)v;
    SetClipboardText(hwnd, asText ? AsciiText(r->bytes) : HexText(r->bytes));
    if (more) g_wb->Notify(L"选区超过 4 MB，只复制了前 4 MB。", 1);
    else if (*late) g_wb->Notify(L"已复制 " + FormatCount(r->bytes.size()) + L" 个字节。");  // (replaces 正在读取…)
  }, NoMemResult([r] { r->ok = false, r->err = kNoMemText; }), netio::WaitMs(false));
  if (*late) g_wb->Notify(L"正在读取选定的字节（网络位置）…");
}

void HexView::Copy(bool asText) {
  if (!size_) return;
  uint64_t lo = std::min(anchor_, caret_), hi = std::max(anchor_, caret_);
  if (net_) return CopyNet(lo, std::min<uint64_t>(hi - lo + 1, kCopyLimit), asText);
  wstring s;
  if (asText) {
    string bytes;
    wstring err;
    if (!ReadRange(lo, (size_t)std::min<uint64_t>(hi - lo + 1, kCopyLimit), bytes, &err))
      return g_wb->Notify(L"无法读取文件: " + err, 2);
    s.reserve(bytes.size());
    for (char ch : bytes) s += Printable((unsigned char)ch) ? (wchar_t)ch : L'.';
  } else {
    s = SelectionHex();
    if (s.empty()) return g_wb->Notify(L"无法读取文件。", 2);
  }
  SetClipboardText(hwnd, s);
  if (hi - lo + 1 > kCopyLimit) g_wb->Notify(L"选区超过 4 MB，只复制了前 4 MB。", 1);
}

// ---------------------------------------------------------------- painting
void HexView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), Hex(t.edBg));
  if (!doc_ || !fmt_) return;
  Relayout();
  float cw = charW_, rh = rowH_, hh = HeaderH();
  D2D1_COLOR_F fg = Hex(t.edFg), muted = Hex(t.edLineNo), mutedActive = Hex(t.edLineNoActive);
  D2D1_COLOR_F zero = Alpha(fg, t.dark ? 0.38f : 0.42f);
  int digits = Digits();
  auto* ui = gfx::Fmt(gfx::Role::UI);
  // header: column numbers
  c.Text(L"偏移量", XOff(), 0, (digits + 2) * cw, hh, muted, ui);
  wstring cols;
  for (int i = 0; i < bpr_; i++) {
    cols += kHexDigits[(i >> 4) & 15];
    cols += kHexDigits[i & 15];
    cols += bpr_ == 16 && i == 7 ? L"  " : L" ";
  }
  c.Text(cols, XHex(), 0, (bpr_ * 3 + 2) * cw, hh, muted, fmt_.Get());
  c.Text(L"文本", XAsc(), 0, std::max(bpr_ * cw, 60.f), hh, muted, ui);
  c.Line(0, hh - 0.5f, W(), hh - 0.5f, t.border);
  c.PushClip(0, hh, W(), H() - hh);
  if (!size_) {
    c.Text(L"空文件 (0 字节)", XOff(), hh + 8, W() - 40, rh, muted, ui);
  }
  int vis = VisibleRows();
  Load(top_, top_ + (uint64_t)(vis + 1) * bpr_);
  uint64_t lo = std::min(anchor_, caret_), hi = std::max(anchor_, caret_);
  bool focus = HasFocus();
  const hexview::Edits* edits = doc_->hexEdits && !doc_->hexEdits->bytes.empty() ? doc_->hexEdits.get() : nullptr;
  D2D1_COLOR_F modCol = t.gitModified;
  bool unread = net_ && readError_.empty();  // (network path: a byte not in the cache is still being read)
  for (int r = 0; r <= vis; r++) {
    uint64_t off = top_ + (uint64_t)r * bpr_;
    if (off >= size_) break;
    float y = hh + r * rh;
    int n = (int)std::min<uint64_t>(bpr_, size_ - off);
    bool caretRow = caret_ >= off && caret_ < off + bpr_;
    if (caretRow) c.Fill(0, y, W(), rh, Hex(t.edCaretLine));
    if (hi > lo && hi >= off && lo < off + n) {  // selection (a single byte: just the caret box)
      int a = (int)(std::max(lo, off) - off), b = (int)(std::min(hi, off + n - 1) - off);
      D2D1_COLOR_F sc = Hex(focus ? t.edSelection : t.edSelectionInactive);
      float xa = HexX(a) - cw * 0.5f, xb = HexX(b) + cw * 2.5f;
      c.Fill(xa, y, xb - xa, rh, sc);
      c.Fill(XAsc() + a * cw, y, (b - a + 1) * cw, rh, sc);
    }
    // zero bytes and non-printable characters muted, bytes typed over (not saved) coloured: drawn as separate
    // strings (the font is monospaced)
    wstring hexMain(bpr_ * 3 + 1, L' '), hexZero(bpr_ * 3 + 1, L' '), ascMain(bpr_, L' '), ascDots(bpr_, L' ');
    wstring hexMod(bpr_ * 3 + 1, L' '), ascMod(bpr_, L' ');
    bool anyMain = false, anyZero = false, anyText = false, anyDots = false, anyMod = false;
    auto edit = edits ? edits->bytes.lower_bound(off) : std::map<uint64_t, hexview::Edits::Byte>::const_iterator{};
    for (int i = 0; i < n; i++) {
      int v = ByteAt(off + i);
      int p = 3 * i + (bpr_ == 16 && i >= 8 ? 1 : 0);
      if (edits && edit != edits->bytes.end() && edit->first == off + i) {
        v = (edit++)->second.now;
        hexMod[p] = kHexDigits[v >> 4];
        hexMod[p + 1] = kHexDigits[v & 15];
        ascMod[i] = Printable(v) ? (wchar_t)v : L'.';
        anyMod = true;
        c.Fill(HexX(i) - cw * 0.25f, y + 2, cw * 2.5f, rh - 4, Alpha(modCol, t.dark ? 0.2f : 0.13f));
        c.Fill(XAsc() + i * cw, y + 2, cw, rh - 4, Alpha(modCol, t.dark ? 0.2f : 0.13f));
      } else if (v < 0 && unread) {
        continue;  // (not read yet: blank until the worker brings it)
      } else if (v < 0) {
        hexZero[p] = hexZero[p + 1] = L'?';
        ascDots[i] = L'?';
        anyZero = anyDots = true;
      } else if (v == 0) {
        hexZero[p] = hexZero[p + 1] = L'0';
        ascDots[i] = L'.';
        anyZero = anyDots = true;
      } else {
        hexMain[p] = kHexDigits[v >> 4];
        hexMain[p + 1] = kHexDigits[v & 15];
        anyMain = true;
        if (Printable(v)) ascMain[i] = (wchar_t)v, anyText = true;
        else ascDots[i] = L'.', anyDots = true;
      }
    }
    float hexW = (bpr_ * 3 + 2) * cw, ascW = (bpr_ + 1) * cw;
    c.Text(Format(L"%0*llX", digits, (unsigned long long)off), XOff(), y, (digits + 1) * cw, rh,
           caretRow ? mutedActive : muted, fmt_.Get());
    if (anyMain) c.Text(hexMain, XHex(), y, hexW, rh, fg, fmt_.Get());
    if (anyZero) c.Text(hexZero, XHex(), y, hexW, rh, zero, fmt_.Get());
    if (anyText) c.Text(ascMain, XAsc(), y, ascW, rh, fg, fmt_.Get());
    if (anyDots) c.Text(ascDots, XAsc(), y, ascW, rh, muted, fmt_.Get());
    if (anyMod) {
      c.Text(hexMod, XHex(), y, hexW, rh, modCol, fmt_.Get());
      c.Text(ascMod, XAsc(), y, ascW, rh, modCol, fmt_.Get());
    }
    if (caretRow) {  // the caret: a box around the byte in both columns, the one typed into stronger
      int i = (int)(caret_ - off);
      D2D1_COLOR_F cc = focus ? Hex(t.edCaret) : Alpha(muted, 0.8f);
      c.Stroke(HexX(i) - cw * 0.35f, y + 1.5f, cw * 2.7f, rh - 3, text_ ? Alpha(cc, 0.55f) : cc, text_ ? 1.f : 1.2f);
      c.Stroke(XAsc() + i * cw - 0.5f, y + 1.5f, cw + 1, rh - 3, text_ ? cc : Alpha(cc, 0.55f), text_ ? 1.2f : 1.f);
      if (focus && !text_) c.Fill(HexX(i) + nibble_ * cw, y + rh - 4, cw, 1.5f, cc);  // the digit typed next
    }
  }
  if (!readError_.empty()) {
    c.Fill(0, hh, W(), rh + 8, Alpha(Hex(0xF14C4C), t.dark ? 0.25f : 0.15f));
    c.Text(L"无法读取文件: " + readError_, XOff(), hh + 4, W() - 40, rh, fg, ui);
  } else if (readLate_) {
    c.Fill(0, hh, W(), rh + 8, Alpha(Hex(t.edLineNo), t.dark ? 0.18f : 0.12f));
    c.Text(L"正在读取 " + PathName(doc_->path) + L"（网络位置）…", XOff(), hh + 4, W() - 40, rh, fg, ui);
  }
  c.PopClip();
  vbar_.total = (double)Rows();
  vbar_.page = vis;
  vbar_.pos = (double)(top_ / bpr_);
  vbar_.w = 14;
  vbar_.SetTrack(W() - 14, hh, H() - hh);
  vbar_.Paint(c);
}

wstring HexView::RowText(uint64_t row) {
  uint64_t off = row * bpr_;
  if (off >= size_) return L"";
  Load(off, off + bpr_);
  int n = (int)std::min<uint64_t>(bpr_, size_ - off);
  wstring hex(bpr_ * 3 + (bpr_ == 16 ? 1 : 0) - 1, L' '), asc;
  for (int i = 0; i < n; i++) {
    int v = Value(off + i);  // (as shown: typed over)
    int p = 3 * i + (bpr_ == 16 && i >= 8 ? 1 : 0);
    hex[p] = v < 0 ? L'?' : kHexDigits[v >> 4];
    hex[p + 1] = v < 0 ? L'?' : kHexDigits[v & 15];
    asc += v < 0 ? L'?' : Printable(v) ? (wchar_t)v : L'.';
  }
  return Format(L"%0*llX  ", Digits(), (unsigned long long)off) + hex + L"  |" + asc + L"|";
}

// ---------------------------------------------------------------- input
bool HexView::HitTest(float x, float y, uint64_t& off) const {
  if (!size_ || y < HeaderH()) return false;
  uint64_t row = top_ / bpr_ + (uint64_t)std::max(0.f, (y - HeaderH()) / rowH_);
  int i = 0;
  if (x >= XAsc() - 1.5f * charW_) {
    i = std::clamp((int)((x - XAsc()) / charW_), 0, bpr_ - 1);
  } else if (x >= XHex() - charW_) {  // nearest byte
    float best = 1e9f;
    for (int k = 0; k < bpr_; k++) {
      float d = std::abs(x - (HexX(k) + charW_));
      if (d < best) best = d, i = k;
    }
  }
  off = std::min(row * bpr_ + i, size_ - 1);
  return true;
}

HCURSOR HexView::CursorAt(float x, float y) {
  if (doc_ && size_ && y >= HeaderH() && x >= XHex() - charW_ && x < XAsc() + (bpr_ + 1) * charW_ && !vbar_.Hit(x, y))
    return LoadCursor(nullptr, IDC_IBEAM);
  return LoadCursor(nullptr, IDC_ARROW);
}

void HexView::MouseDown(float x, float y, int b, unsigned mods, bool) {
  Focus();
  if (!doc_) return;
  if (b == 0 && vbar_.Down(x, y)) {
    if (vbar_.dragging) Capture(true);
    else {
      top_ = (uint64_t)vbar_.pos * bpr_;
      ClampTop();
    }
    Invalidate();
    return;
  }
  uint64_t off = 0;
  if (b == 1) {
    uint64_t lo = std::min(anchor_, caret_), hi = std::max(anchor_, caret_);
    if (HitTest(x, y, off) && (off < lo || off > hi)) MoveCaret(off, false);
    ShowMenu();
    return;
  }
  if (b != 0 || !HitTest(x, y, off)) return;
  text_ = x >= XAsc() - 1.5f * charW_;  // (the column clicked in gets what is typed)
  MoveCaret(off, (mods & MOD_SHIFT_) != 0);
  selecting_ = true;
  Capture(true);
}

void HexView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      top_ = (uint64_t)vbar_.pos * bpr_;
      ClampTop();
      Invalidate();
    }
    return;
  }
  bool h = vbar_.Hit(x, y);
  if (h != vbar_.hot) {
    vbar_.hot = h;
    Invalidate();
  }
  if (selecting_ && Captured()) {
    if (y < HeaderH() && top_ >= (uint64_t)bpr_) top_ -= bpr_;  // drag past the edges: scroll a row
    else if (y > H()) {
      top_ += bpr_;
      ClampTop();
    }
    uint64_t off;
    if (HitTest(x, std::clamp(y, HeaderH(), H() - 1), off) && off != caret_) MoveCaret(off, true);
    else Invalidate();
  }
}

void HexView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  selecting_ = false;
  if (Captured()) Capture(false);
  Invalidate();
}

void HexView::Wheel(float n, bool horizontal, unsigned mods) {
  if (!doc_) return;
  if (mods & MOD_CTRL_) {
    g_wb->ApplyZoom(n > 0 ? 1 : -1);
    return;
  }
  if (horizontal) return;
  int64_t rows = (int64_t)std::round(-n * 3);
  int64_t topRow = (int64_t)(top_ / bpr_) + rows;
  top_ = (uint64_t)std::max<int64_t>(0, topRow) * bpr_;
  ClampTop();
  Invalidate();
}

bool HexView::KeyDown(UINT vk, unsigned mods) {
  if (!doc_) return false;
  bool ctrl = mods & MOD_CTRL_, shift = mods & MOD_SHIFT_;
  if (mods & MOD_ALT_) return false;
  if (ctrl && !shift && (vk == 'C' || vk == VK_INSERT)) return Copy(false), true;
  if (ctrl && !shift && vk == 'A') return SelectAll(), true;
  if (ctrl && !shift && vk == 'Z') return Undo(false), true;
  if (ctrl && (vk == 'Y' || (shift && vk == 'Z'))) return Undo(true), true;
  if (vk == VK_TAB && !ctrl) {  // typing goes to the other column
    text_ = !text_;
    nibble_ = 0;
    Changed();
    return true;
  }
  if (!size_) return false;
  uint64_t c = caret_, last = size_ - 1, bpr = (uint64_t)bpr_;
  uint64_t page = (uint64_t)std::max(1, VisibleRows() - 1) * bpr;
  switch (vk) {
    case VK_LEFT: c = c ? c - 1 : 0; break;
    case VK_RIGHT: c = std::min(c + 1, last); break;
    case VK_UP:
      if (ctrl) return Wheel(1.f / 3, false, 0), true;
      if (c >= bpr) c -= bpr;
      break;
    case VK_DOWN:
      if (ctrl) return Wheel(-1.f / 3, false, 0), true;
      if (c / bpr < last / bpr) c = std::min(c + bpr, last);  // (onto the last, shorter row: its last byte)
      break;
    case VK_PRIOR:
      c = c >= page ? c - page : c % bpr;
      top_ = top_ >= page ? top_ - page : 0;
      break;
    case VK_NEXT:
      if (c / bpr < last / bpr) c = std::min(c + page, last);
      top_ += page;
      ClampTop();
      break;
    case VK_HOME: c = ctrl ? 0 : c - c % bpr; break;
    case VK_END: c = ctrl ? last : std::min(c - c % bpr + bpr - 1, last); break;
    case VK_ESCAPE:
      if (anchor_ == caret_) return false;
      anchor_ = caret_;
      Changed();
      return true;
    default: return false;
  }
  MoveCaret(c, shift);
  return true;
}

void HexView::FocusChanged(bool f) {
  if (f && onFocus) onFocus();
}

void HexView::ShowMenu() {
  HMENU m = CreatePopupMenu();
  UINT any = size_ ? 0 : MF_GRAYED;
  AppendMenuW(m, MF_STRING | any, 1, L"复制 (十六进制)\tCtrl+C");
  AppendMenuW(m, MF_STRING | any, 2, L"复制为文本");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | any, 3, L"全选\tCtrl+A");
  AppendMenuW(m, MF_STRING | any, 4, L"转到偏移量...\tCtrl+G");
  auto* e = doc_ ? doc_->hexEdits.get() : nullptr;
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (e && !e->undo.empty() ? 0 : MF_GRAYED), 6, L"撤销修改\tCtrl+Z");
  AppendMenuW(m, MF_STRING | (e && !e->redo.empty() ? 0 : MF_GRAYED), 7, L"重做修改\tCtrl+Y");
  AppendMenuW(m, MF_STRING | (size_ ? 0 : MF_GRAYED), 8, text_ ? L"在十六进制列输入\tTab" : L"在文本列输入\tTab");
  if (doc_ && !doc_->binary) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 5, L"在文本编辑器中打开");
  }
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  switch (cmd) {
    case 1: Copy(false); break;
    case 2: Copy(true); break;
    case 3: SelectAll(); break;
    case 4: PromptGoto(); break;
    case 6: Undo(false); break;
    case 7: Undo(true); break;
    case 8:
      text_ = !text_;
      nibble_ = 0;
      Changed();
      break;
    case 5:
      if (doc_) g_wb->OpenFile(doc_->path);
      break;
  }
}

void HexView::PromptGoto() {
  if (!doc_) return;
  if (!size_) return g_wb->Notify(L"文件是空的。");
  std::weak_ptr<Doc> wd = doc_;
  HexView* self = this;
  wstring prompt = Format(L"转到偏移量 (0 – 0x%llX)：十六进制写作 0x1F40 或 1F40h，十进制写作 8000", (unsigned long long)(size_ - 1));
  g_wb->quick->OpenInput(prompt, Format(L"0x%llX", (unsigned long long)caret_), [self, wd](const wstring& text) {
    if (!GroupOf(self) || !wd.lock() || self->doc_ != wd.lock()) return;  // (the view or its document went away)
    uint64_t off = 0;
    if (!hexview::ParseOffset(text, off)) return g_wb->Notify(L"无效的偏移量: " + text, 1);
    if (off >= self->size_) {
      g_wb->Notify(Format(L"偏移量 0x%llX 超出文件末尾，已转到最后一个字节。", (unsigned long long)off), 1);
      off = self->size_ - 1;
    }
    self->GotoOffset(off);
    self->Focus();
  });
}

void HexView::StatusItems(std::vector<StatusItem>& out) {
  if (!doc_) return;
  StatusItem pos;
  if (!size_) pos.text = L"空文件";
  else pos.text = Format(L"偏移 0x%0*llX (%s)", Digits(), (unsigned long long)caret_, FormatCount(caret_).c_str());
  pos.tip = L"转到偏移量 (Ctrl+G)";
  pos.onClick = [this] { PromptGoto(); };
  out.push_back(pos);
  uint64_t lo = std::min(anchor_, caret_), hi = std::max(anchor_, caret_);
  if (size_ && hi > lo) {
    StatusItem sel;
    sel.text = L"已选择 " + FormatCount(hi - lo + 1) + L" 字节";
    sel.tip = Format(L"0x%llX – 0x%llX (0x%llX 字节)", (unsigned long long)lo, (unsigned long long)hi,
                     (unsigned long long)(hi - lo + 1));
    out.push_back(sel);
  }
  if (size_) {
    int v = Value(caret_);
    if (v >= 0) {
      StatusItem val;
      val.text = Format(L"0x%02X · %d", v, v) + (Printable(v) ? Format(L" · '%c'", (wchar_t)v) : L"");
      val.tip = Edited(caret_) ? L"光标处字节的值 (十六进制 · 十进制 · 字符) · 已修改，未保存"
                               : L"光标处字节的值 (十六进制 · 十进制 · 字符)";
      out.push_back(val);
    }
  }
  if (!size_) return;  // ("空文件" says it)
  if (doc_->hexEdits && !doc_->hexEdits->bytes.empty()) {
    StatusItem mod;
    mod.text = L"已修改 " + FormatCount(doc_->hexEdits->bytes.size()) + L" 字节";
    mod.tip = L"未保存 · Ctrl+S 保存 (只写入修改的字节) · Ctrl+Z 撤销";
    out.push_back(mod);
  }
  StatusItem col;
  col.text = text_ ? L"改写 · 文本列" : L"改写 · 十六进制列";
  col.tip = L"输入会改写光标处的字节 (不插入、不删除)。点击或按 Tab 切换到" + wstring(text_ ? L"十六进制列" : L"文本列");
  col.onClick = [this] {
    text_ = !text_;
    nibble_ = 0;
    Changed();
  };
  out.push_back(col);
  StatusItem sz;
  sz.text = FormatSize(size_);
  sz.tip = L"文件大小: " + FormatCount(size_) + L" 字节";
  out.push_back(sz);
}

// ---------------------------------------------------------------- test hook
wstring HexView::Remote(const wstring& op, const wstring& arg) {
  if (!doc_) return L"error: no hex document";
  if (op == L"state") {
    uint64_t lo = std::min(anchor_, caret_), hi = std::max(anchor_, caret_);
    return Format(L"size=%llu bpr=%d top=0x%llX caret=0x%llX anchor=0x%llX sel=%llu digits=%d rows=%llu vis=%d "
                  L"cached=%d charW=%.2f rowH=%.1f xHex=%.1f xAsc=%.1f width=%.0f focus=%d error=%s",
                  (unsigned long long)size_, bpr_, (unsigned long long)top_, (unsigned long long)caret_,
                  (unsigned long long)anchor_, (unsigned long long)(size_ ? hi - lo + 1 : 0), Digits(),
                  (unsigned long long)Rows(), VisibleRows(), (int)cache_.size(), charW_, rowH_, XHex(), XAsc(), W(),
                  (int)HasFocus(), readError_.c_str()) +
           Format(L" col=%s nibble=%d dirty=%d edits=%zu undo=%zu redo=%zu conflict=%d", text_ ? L"text" : L"hex", nibble_,
                  (int)doc_->dirty, doc_->hexEdits ? doc_->hexEdits->bytes.size() : 0,
                  doc_->hexEdits ? doc_->hexEdits->undo.size() : 0, doc_->hexEdits ? doc_->hexEdits->redo.size() : 0,
                  (int)doc_->diskConflict);
  }
  if (op == L"goto") {
    uint64_t off;
    if (!hexview::ParseOffset(arg, off)) return L"error: bad offset";
    GotoOffset(off);
    return L"ok";
  }
  if (op == L"select") {
    size_t sp = arg.find(L' ');
    uint64_t a, b;
    if (sp == wstring::npos || !hexview::ParseOffset(arg.substr(0, sp), a) || !hexview::ParseOffset(arg.substr(sp + 1), b))
      return L"error: select <a> <b>";
    MoveCaret(a, false);
    MoveCaret(b, true);
    return L"ok";
  }
  if (op == L"scroll") {
    Wheel(-(float)_wtoi(arg.c_str()) / 3, false, 0);
    return L"ok";
  }
  if (op == L"key") {
    unsigned mods = 0;
    wstring k = Lower(arg);
    for (;;) {
      if (k.rfind(L"shift+", 0) == 0) mods |= MOD_SHIFT_, k = k.substr(6);
      else if (k.rfind(L"ctrl+", 0) == 0) mods |= MOD_CTRL_, k = k.substr(5);
      else break;
    }
    static const struct {
      const wchar_t* name;
      UINT vk;
    } keys[] = {{L"left", VK_LEFT}, {L"right", VK_RIGHT}, {L"up", VK_UP},       {L"down", VK_DOWN},
                {L"pageup", VK_PRIOR}, {L"pagedown", VK_NEXT}, {L"home", VK_HOME}, {L"end", VK_END},
                {L"escape", VK_ESCAPE}, {L"a", 'A'}, {L"tab", VK_TAB}, {L"z", 'Z'}, {L"y", 'Y'}};
    for (auto& e : keys)
      if (k == e.name) return KeyDown(e.vk, mods) ? L"ok" : L"ok (not handled)";
    return L"error: unknown key";
  }
  if (op == L"row") return RowText((uint64_t)_wtoi64(arg.c_str()));
  if (op == L"copytext") return SelectionHex();  // (what Ctrl+C copies; the clipboard is left alone)
  if (op == L"click") {
    float x = 0, y = 0;
    swscanf_s(arg.c_str(), L"%f %f", &x, &y);
    unsigned mods = arg.find(L"shift") != wstring::npos ? MOD_SHIFT_ : 0;
    MouseDown(x, y, 0, mods, false);
    MouseUp(x, y, 0, mods);
    return L"ok";
  }
  if (op == L"status") {
    std::vector<StatusItem> items;
    StatusItems(items);
    wstring s;
    for (auto& i : items) s += (s.empty() ? L"" : L" | ") + i.text;
    return s;
  }
  if (op == L"reload") return Reload(), L"ok";
  if (op == L"col") {
    text_ = arg == L"text";
    nibble_ = 0;
    Changed();
    return L"ok";
  }
  if (op == L"type") {  // each character as typed (WM_CHAR)
    for (wchar_t ch : arg) Char(ch);
    return L"ok";
  }
  if (op == L"undo" || op == L"redo") return Undo(op == L"redo"), L"ok";
  if (op == L"value") {
    uint64_t off;
    if (!hexview::ParseOffset(arg, off)) return L"error: bad offset";
    int v = Value(off);
    return v < 0 ? L"-" : Format(L"%02X%s", v, Edited(off) ? L" edited" : L"");
  }
  if (op == L"prompt") {  // prompt [text]: opens 转到偏移量 and types text into it (then: key enter)
    PromptGoto();
    if (!arg.empty())
      if (HWND f = GetFocus()) SetWindowTextW(f, arg.c_str());
    return L"ok";
  }
  return L"error: unknown hex op " + op;
}
