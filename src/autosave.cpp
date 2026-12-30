#include "autosave.h"

#include "chrome.h"
#include "editor.h"
#include "format.h"
#include "localhistory.h"
#include "netio.h"
#include "quickpick.h"
#include "settings.h"
#include "textio.h"
#include "workbench.h"

namespace autosave {
namespace {
constexpr UINT_PTR kTimer = 0x4153;      // on the main window, with its own TIMERPROC: due delayed saves
constexpr UINT_PTR kHistTimer = 0x4148;  // held local history versions
constexpr uint64_t kHistoryWindowMs = 30000;
constexpr uint64_t kDelayedLimit = 32ull << 20;  // bigger documents: only focus / window changes save them
constexpr size_t kHistoryBytesLimit = 4u << 20;   // (local history keeps files up to 4 MB by default)

struct Due {
  std::weak_ptr<Doc> doc;
  uint64_t at = 0;
};
std::vector<Due> g_due;

// per file (lower-case path)
struct FileState {
  wstring path;            // as written
  double costMs = 0;       // how long its last save took
  bool failing = false;    // the last auto-save failed (said once)
  wstring error;           // why
  // local history
  bool lastAuto = false;   // the last save of ours was an auto-save
  bool held = false;       // a version not recorded yet (recorded at `recorded` + kHistoryWindowMs)
  uint64_t recorded = 0;   // when a version of ours was last recorded
  string bytes;            // the content of the last auto-save (for a held version another program overwrites)
};
std::unordered_map<wstring, FileState> g_files;
FileState& State(const wstring& path) {
  FileState& f = g_files[Lower(path)];
  f.path = path;
  return f;
}

enum class Reason { Delay, Focus, Window, Close };
bool SaveIfDue(Doc* d, Reason r);

Mode Parse(const wstring& s) {
  if (IEq(s, L"afterDelay")) return Mode::AfterDelay;
  if (IEq(s, L"onFocusChange")) return Mode::OnFocusChange;
  if (IEq(s, L"onWindowChange")) return Mode::OnWindowChange;
  return Mode::Off;
}
const wchar_t* Key(Mode m) {
  switch (m) {
    case Mode::AfterDelay: return L"afterDelay";
    case Mode::OnFocusChange: return L"onFocusChange";
    case Mode::OnWindowChange: return L"onWindowChange";
    default: return L"off";
  }
}

// a document auto-save may ever write: a real, writable text file
bool Savable(const Doc* d) {
  return d && d->kind == DocKind::Text && !d->binary && !d->path.empty() && !d->untitled && !d->loading && d->sdoc &&
         !d->readOnly;
}

// a dialog of ours is up (the main window is disabled): nothing is saved meanwhile
bool DialogOpen() { return g_mainHwnd && !IsWindowEnabled(g_mainHwnd); }

// an input method is composing in d (its uncommitted text is in the document, as a tentative undo step): the
// half-typed pinyin is not written to the file; the save waits until the composition ends
bool Composing(const Doc* d) {
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (EditorGroup* g = g_wb->Group(i); g->Attached() == d && g->sci(SCI_GETUNDOTENTATIVE) >= 0) return true;
  return false;
}

void Arm();
void CALLBACK Tick(HWND, UINT, UINT_PTR, DWORD) {
  KillTimer(g_mainHwnd, kTimer);
  uint64_t now = NowMs();
  std::vector<DocPtr> ready;
  for (auto it = g_due.begin(); it != g_due.end();) {
    DocPtr d = it->doc.lock();
    if (!d) {
      it = g_due.erase(it);
      continue;
    }
    if (it->at > now) {
      ++it;
      continue;
    }
    if (DialogOpen() || Composing(d.get())) {  // later
      it->at = now + 500;
      ++it;
      continue;
    }
    ready.push_back(d);
    it = g_due.erase(it);
  }
  for (auto& d : ready)
    if (GetMode() == Mode::AfterDelay) SaveIfDue(d.get(), Reason::Delay);
  Arm();
}

void Arm() {
  if (!g_mainHwnd) return;
  if (g_due.empty()) {
    KillTimer(g_mainHwnd, kTimer);
    return;
  }
  uint64_t first = UINT64_MAX, now = NowMs();
  for (auto& e : g_due) first = std::min(first, e.at);
  SetTimer(g_mainHwnd, kTimer, (UINT)std::clamp<uint64_t>(first > now ? first - now : 0, 10, 60000), job::UiTimer<Tick>);
}

void ArmHistory() {
  uint64_t first = UINT64_MAX, now = NowMs();
  for (auto& [k, f] : g_files)
    if (f.held) first = std::min(first, f.recorded + kHistoryWindowMs);
  if (first == UINT64_MAX) {
    KillTimer(g_mainHwnd, kHistTimer);
    return;
  }
  SetTimer(g_mainHwnd, kHistTimer, (UINT)std::clamp<uint64_t>(first > now ? first - now : 0, 50, 60000),
           job::UiTimer<[](HWND, UINT, UINT_PTR, DWORD) {
             KillTimer(g_mainHwnd, kHistTimer);
             uint64_t now = NowMs();
             for (auto& [k, f] : g_files)
               if (f.held && now >= f.recorded + kHistoryWindowMs) {
                 f.held = false;
                 f.recorded = now;
                 f.bytes.clear();
                 lhist::Saved(f.path);  // (the file's current content: the latest auto-save)
               }
             ArmHistory();
           }>);
}
// Saves d now if it may be (see the header); false when it was not written.
bool SaveIfDue(Doc* d, Reason r) {
  if (!Savable(d) || !d->dirty || d->diskConflict || d->version == d->autoSaveFailed) return false;
  if (formatter::Busy(d)) return false;  // a format on save is running: it saves when done
  if (r == Reason::Delay && d->size > kDelayedLimit) return false;
  if (r != Reason::Close && DialogOpen()) return false;
  // a file on a network path is looked at by the save itself, on its worker (EditorGroup::SaveNet): the same checks
  if (IsNetworkPath(d->path)) {
    EditorGroup* g = g_wb->ActiveGroup();
    return g && g->Save(d, false, r == Reason::Delay ? 1 : 2);
  }
  uint64_t t = FileTime(d->path);
  if (t == 0) return false;  // deleted on disk: not brought back behind the user's back (Ctrl+S does)
  if (d->DiskDiffers(t)) {
    // another program wrote the file and the watcher has not told yet (or does not watch it: outside the
    // folder): the usual question decides, never an overwrite
    if (r != Reason::Close) {
      std::weak_ptr<Doc> wd = g_wb->Share(d);
      RunOnUI([wd] {
        if (DocPtr p = wd.lock()) g_wb->ReloadIfChanged(p.get());
      });
    }
    return false;
  }
  EditorGroup* g = g_wb->ActiveGroup();
  if (!g) return false;
  return g->Save(d, false, r == Reason::Delay ? 1 : 2);
}
}  // namespace

// (asked at every keystroke: the setting is re-read from glance.ini at most every 2 s)
static Mode g_mode = Mode::Off;
static uint64_t g_modeRead = 0;
Mode GetMode() {
  uint64_t now = NowMs();
  if (!g_modeRead || now - g_modeRead > 2000) {
    g_mode = Parse(settings::Get(L"files", L"autoSave", L"off"));
    g_modeRead = now;
  }
  return g_mode;
}

void SetMode(Mode m) {
  settings::Set(L"files", L"autoSave", Key(m));
  g_mode = m;
  g_modeRead = NowMs();
  if (m != Mode::AfterDelay) {
    g_due.clear();
    Arm();
  } else {
    for (auto& d : g_wb->Docs())  // what is unsaved now starts its delay
      if (d->dirty) Edited(d.get());
  }
  g_wb->UpdateStatus();
}

const wchar_t* ModeLabel(Mode m) {
  switch (m) {
    case Mode::AfterDelay: return L"延迟后";
    case Mode::OnFocusChange: return L"焦点改变时";
    case Mode::OnWindowChange: return L"窗口切换时";
    default: return L"关";
  }
}

static int g_delay = 1000;
static uint64_t g_delayRead = 0;  // (like the mode: re-read at most every 2 s)
int DelayMs() {
  uint64_t now = NowMs();
  if (!g_delayRead || now - g_delayRead > 2000) {
    g_delay = std::clamp(settings::GetInt(L"files", L"autoSaveDelay", 1000), 100, 600000);
    g_delayRead = now;
  }
  return g_delay;
}

static wstring ModeDetail(Mode m) {
  switch (m) {
    case Mode::AfterDelay: return Format(L"停止输入 %d 毫秒后保存", DelayMs());
    case Mode::OnFocusChange: return L"编辑器失去焦点、切换标签或窗口时保存";
    case Mode::OnWindowChange: return L"切换到其他窗口时保存";
    default: return L"只在手动保存 (Ctrl+S) 或关闭时询问";
  }
}

void PickMode() {
  std::vector<PickItem> items;
  Mode cur = GetMode();
  int sel = 0;
  for (Mode m : {Mode::Off, Mode::AfterDelay, Mode::OnFocusChange, Mode::OnWindowChange}) {
    PickItem it;
    it.label = ModeLabel(m);
    it.desc = ModeDetail(m);
    if (m == cur) {
      it.detail = L"当前";
      sel = (int)items.size();
    }
    it.accept = [m] { SetMode(m); };
    items.push_back(std::move(it));
  }
  g_wb->quick->OpenList(L"自动保存 (延迟时长: glance.ini 的 [files] autoSaveDelay)", std::move(items), sel);
}

void Toggle() {
  Mode m = GetMode() == Mode::Off ? Mode::AfterDelay : Mode::Off;
  SetMode(m);
  g_wb->Notify(m == Mode::Off ? wstring(L"自动保存已关闭") : Format(L"自动保存已开启: 停止输入 %d 毫秒后保存", DelayMs()));
}

void Edited(Doc* d) {
  if (GetMode() != Mode::AfterDelay || !Savable(d) || d->size > kDelayedLimit) return;
  DocPtr p = g_wb->Share(d);
  if (!p) return;
  // a document whose saves are slow waits longer (typing never stalls on a save every second)
  uint64_t wait = std::max<uint64_t>(DelayMs(), (uint64_t)(State(d->path).costMs * 20));
  uint64_t at = NowMs() + wait;
  for (auto& e : g_due)
    if (e.doc.lock() == p) {
      e.at = at;
      return Arm();
    }
  g_due.push_back({p, at});
  Arm();
}

void FocusLost(Doc* d) {
  if (GetMode() != Mode::OnFocusChange || !Savable(d) || !d->dirty) return;
  std::weak_ptr<Doc> wd = g_wb->Share(d);
  RunOnUI([wd] {  // (not inside the focus change / tab switch itself)
    if (DocPtr p = wd.lock(); p && GetMode() == Mode::OnFocusChange) SaveIfDue(p.get(), Reason::Focus);
  });
}

void WindowDeactivated() {
  Mode m = GetMode();
  if (m != Mode::OnFocusChange && m != Mode::OnWindowChange) return;
  std::vector<DocPtr> list = g_wb->Docs();
  for (auto& d : list) SaveIfDue(d.get(), Reason::Window);
}

void BeforeClose(const std::vector<Doc*>& docs) {
  if (GetMode() == Mode::Off) return;
  for (Doc* d : docs)
    if (SaveIfDue(d, Reason::Close)) {  // (the watcher may not get to report it)
      if (netio::Saving(d)) netio::RecordHistory(d);  // (a write to a network path in flight: once written)
      else lhist::Saved(d->path);
    }
}

void Saved(Doc* d, const string& bytes, bool automatic, double ms) {
  FileState& f = State(d->path);
  f.costMs = ms;
  f.lastAuto = automatic;
  if (automatic && bytes.size() <= kHistoryBytesLimit) f.bytes = bytes;
  else f.bytes.clear();
  if (f.failing) {
    f.failing = false;
    f.error.clear();
  }
  d->autoSaveFailed = UINT64_MAX;
  if (!automatic) d->diskConflict = false;  // saved by hand: the user chose this content
}

void Failed(Doc* d, const wstring& why) {
  FileState& f = State(d->path);
  d->autoSaveFailed = d->version;  // retried after the next edit
  DWORD attr = IsNetworkPath(d->path) ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(d->path.c_str());  // (net: said by the worker)
  wstring reason = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY) ? wstring(L"文件是只读的") : why;
  if (!f.failing) g_wb->Notify(L"无法自动保存 \"" + PathName(d->path) + L"\": " + reason, 2);  // said once, not on every retry
  f.failing = true;
  f.error = reason;
  g_wb->UpdateStatus();
}

bool HoldHistory(const wstring& path) {
  auto it = g_files.find(Lower(path));
  if (it == g_files.end()) return false;
  FileState& f = it->second;
  uint64_t now = NowMs();
  if (!f.lastAuto || now >= f.recorded + kHistoryWindowMs) {
    f.recorded = now;
    f.held = false;
    f.bytes.clear();
    return false;
  }
  f.held = true;
  ArmHistory();
  return true;
}

void BeforeExternal(const wstring& path) {
  auto it = g_files.find(Lower(path));
  if (it == g_files.end() || !it->second.held) return;
  FileState& f = it->second;
  f.held = false;
  f.recorded = NowMs();
  if (!f.bytes.empty()) lhist::Snapshot(path, f.bytes, "save");
  f.bytes.clear();
  ArmHistory();
}

void FlushHistory() {
  for (auto& [k, f] : g_files)
    if (f.held) {
      f.held = false;
      f.recorded = NowMs();
      f.bytes.clear();
      lhist::Saved(f.path);
    }
  if (g_mainHwnd) KillTimer(g_mainHwnd, kHistTimer);
}

void AddStatusItems(std::vector<StatusItem>& items, Doc* d) {
  Mode m = GetMode();
  if (m == Mode::Off || !Savable(d)) return;
  StatusItem it;
  it.onClick = [] { PickMode(); };
  auto fi = g_files.find(Lower(d->path));
  if (d->diskConflict) {
    it.icon = ic::Warning;
    it.text = L"自动保存已暂停";
    it.tip = L"此文件在磁盘上被其他程序改过，你保留了编辑器中的更改，自动保存不会覆盖它。\n"
             L"按 Ctrl+S 用编辑器的内容覆盖磁盘文件，或用“还原文件”重新加载，之后自动保存恢复。";
  } else if (d->autoSaveFailed == d->version && fi != g_files.end() && fi->second.failing) {
    it.icon = ic::Warning;
    it.text = L"自动保存失败";
    it.tip = fi->second.error + L"\n再次编辑后会重试；也可以按 Ctrl+S 手动保存。";
  } else {
    it.icon = ic::Save;
    it.tip = wstring(L"自动保存: ") + ModeLabel(m) + L" — " + ModeDetail(m) + L"\n点击更改";
  }
  items.push_back(std::move(it));
}

wstring Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  if (op == L"mode") {
    Mode m = Parse(rest);
    if (m == Mode::Off && !IEq(rest, L"off")) return L"error: mode off|afterDelay|onFocusChange|onWindowChange";
    SetMode(m);
    return L"ok";
  }
  if (op == L"delay") {
    settings::SetInt(L"files", L"autoSaveDelay", _wtoi(rest.c_str()));
    g_delayRead = 0;
    return Format(L"ok %d", DelayMs());
  }
  if (op == L"window") return WindowDeactivated(), L"ok";
  if (op == L"focus") {
    if (Doc* d = g_wb->ActiveDoc()) FocusLost(d);
    return L"ok";
  }
  if (op == L"flush") return FlushHistory(), L"ok";
  if (op == L"compose") {  // compose 1|0: the active editor as during / after an input method composition
    EditorGroup* g = g_wb->ActiveGroup();
    if (!g || !g->Attached()) return L"error: no text editor";
    g->sci(SCI_SETUNDOTENTATIVE, rest == L"1" ? g->sci(SCI_GETUNDOCURRENT) : -1);
    return Format(L"ok tentative=%d", (int)g->sci(SCI_GETUNDOTENTATIVE));
  }
  if (op == L"state" || op.empty()) {
    wstring s = Format(L"mode=%s delay=%d", Key(GetMode()), DelayMs());
    uint64_t now = NowMs();
    for (auto& e : g_due)
      if (DocPtr d = e.doc.lock()) s += Format(L"\ndue %s in=%lld", d->title.c_str(), (long long)e.at - (long long)now);
    for (auto& [k, f] : g_files)
      s += Format(L"\nfile %s cost=%.1fms auto=%d held=%d failing=%d", k.c_str(), f.costMs, (int)f.lastAuto, (int)f.held,
                  (int)f.failing);
    if (Doc* d = g_wb->ActiveDoc())
      s += Format(L"\nactive %s dirty=%d conflict=%d failed=%d version=%llu", d->title.c_str(), (int)d->dirty,
                  (int)d->diskConflict, (int)(d->autoSaveFailed == d->version), (unsigned long long)d->version);
    return s;
  }
  return L"error: autosave state|mode <m>|delay <ms>|window|focus|flush";
}
}  // namespace autosave
