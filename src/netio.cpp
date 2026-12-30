#include "netio.h"

#include "chrome.h"
#include "editor.h"
#include "gfx.h"
#include "hugedoc.h"
#include "localhistory.h"
#include "workbench.h"

namespace netio {
namespace {
struct Write {
  uint64_t token = 0;
  std::weak_ptr<Doc> doc;
  const Doc* raw = nullptr;  // (compared only while `doc` lives)
  wstring target;
  uint64_t show = 0;  // shown in the status bar from then (a save that ends sooner never flashes there)
  int again = -1;
  bool recheck = false, history = false;
};
std::vector<Write> g_writes;
uint64_t g_seq = 0;

struct Read {
  std::weak_ptr<Doc> doc;
  const Doc* raw = nullptr;
  wstring path;
};
std::vector<Read> g_reads;

std::atomic<int> g_testDelay{0};

Write* Find(const Doc* d) {
  for (auto& w : g_writes)
    if (w.raw == d && !w.doc.expired()) return &w;
  return nullptr;
}

// the wait dialog (WaitSaves)
constexpr UINT_PTR kWaitTimer = 0x4E57;
constexpr UINT_PTR kShowTimer = 0x4E58;
HWND g_waitDlg = nullptr;
HHOOK g_waitHook = nullptr;
bool g_waitDone = false;
std::function<bool()> g_waitPending;
bool g_inWait = false;  // inside WaitSaves

LRESULT CALLBACK WaitHook(int code, WPARAM wp, LPARAM lp) {
  if (code == HCBT_ACTIVATE) {
    wchar_t cls[16] = {};
    GetClassNameW((HWND)wp, cls, 16);
    if (!wcscmp(cls, L"#32770")) {
      g_waitDlg = (HWND)wp;
      SetDlgItemTextW(g_waitDlg, IDOK, L"停止等待");  // (the only button of an MB_OK box has the id IDCANCEL)
      SetDlgItemTextW(g_waitDlg, IDCANCEL, L"停止等待");
      UnhookWindowsHookEx(g_waitHook);
      g_waitHook = nullptr;
    }
  }
  return CallNextHookEx(nullptr, code, wp, lp);
}

void CALLBACK WaitTick(HWND, UINT, UINT_PTR, DWORD) {
  if (!g_waitPending || g_waitPending()) return;
  g_waitDone = true;
  if (g_waitDlg) EndDialog(g_waitDlg, IDOK);  // (at the next tick again if it is not up yet)
}
}  // namespace

static void CALLBACK ShowTick(HWND h, UINT, UINT_PTR id, DWORD) {
  KillTimer(h, id);
  if (g_wb) g_wb->UpdateStatus();
}

uint64_t SaveBegin(const DocPtr& d, const wstring& target, DWORD waited) {
  Write w;
  w.token = ++g_seq;
  w.doc = d;
  w.raw = d.get();
  w.target = target;
  w.show = NowMs() + (waited < 150 ? 150 - waited : 0);
  if (waited < 150) SetTimer(g_mainHwnd, kShowTimer, 160 - waited, job::UiTimer<ShowTick>);
  g_writes.push_back(std::move(w));
  if (g_wb) g_wb->UpdateStatus();
  return g_seq;
}

SaveEnded SaveEnd(uint64_t token) {
  SaveEnded r;
  for (auto it = g_writes.begin(); it != g_writes.end(); ++it)
    if (it->token == token) {
      r.again = it->again;
      r.recheck = it->recheck;
      r.history = it->history;
      g_writes.erase(it);
      break;
    }
  if (g_wb) g_wb->UpdateStatus();
  return r;
}

bool Saving(const Doc* d) { return d && Find(d); }

void SaveAgain(const Doc* d, int autoSave) {
  if (Write* w = Find(d))
    if (w->again != 0) w->again = autoSave;  // (a save by hand stays one)
}

void Recheck(const Doc* d) {
  if (Write* w = Find(d)) w->recheck = true;
}

void RecordHistory(const Doc* d) {
  if (Write* w = Find(d)) w->history = true;
}

int Saves() { return (int)g_writes.size(); }

bool Waiting() { return g_inWait; }

std::vector<std::pair<wstring, uint64_t>> g_wrote;  // (path, when): our own writes just ended

void Wrote(const wstring& path) {
  uint64_t now = NowMs();
  std::erase_if(g_wrote, [&](auto& w) { return now - w.second > 5000 || IEq(w.first, path); });
  g_wrote.push_back({path, now});
}

bool WroteRecently(const wstring& path) {
  uint64_t now = NowMs();
  for (auto& w : g_wrote)
    if (now - w.second <= 5000 && IEq(w.first, path)) return true;
  return false;
}

namespace {
std::vector<wstring> g_renames;  // the paths being renamed (moved from)
struct Held {
  uint64_t token = 0;  // its entry in g_writes (Saving is true meanwhile)
  std::weak_ptr<Doc> doc;
  int autoSave = 0;
  wstring from;  // the rename it waits for
};
std::vector<Held> g_held;
}  // namespace

void RenameBegin(const wstring& from) { g_renames.push_back(from); }

bool HoldSave(const DocPtr& d, int autoSave) {
  if (!d || d->path.empty() || Saving(d.get())) return false;
  for (auto& r : g_renames) {
    if (!PathUnder(d->path, r)) continue;
    g_held.push_back({SaveBegin(d, d->path, 0), d, autoSave, r});
    return true;
  }
  return false;
}

void RenameEnd(const wstring& from) {
  if (auto it = std::find_if(g_renames.begin(), g_renames.end(), [&](const wstring& r) { return IEq(r, from); });
      it != g_renames.end())
    g_renames.erase(it);
  std::vector<Held> go;
  for (auto it = g_held.begin(); it != g_held.end();) {
    if (IEq(it->from, from)) {
      go.push_back(std::move(*it));
      it = g_held.erase(it);
    } else ++it;
  }
  for (auto& h : go) {
    SaveEnded e = SaveEnd(h.token);
    DocPtr d = h.doc.lock();
    if (!d || !g_wb) continue;
    auto& docs = g_wb->Docs();
    if (std::find(docs.begin(), docs.end(), d) == docs.end()) continue;  // (closed: it waited for this, so not dirty)
    int level = h.autoSave;  // (asked again meanwhile: by hand wins)
    if (e.again >= 0 && (e.again == 0 || level == 0)) level = 0;
    if (d->dirty || (d->huge && d->huge->Edited()))
      if (EditorGroup* g = g_wb->ActiveGroup()) g->Save(d.get(), false, level);
    if (e.history) {  // (a save before closing: kept in local history once written)
      if (Saving(d.get())) RecordHistory(d.get());
      else if (!d->dirty) lhist::Saved(d->path);
    }
    if (e.recheck && !Saving(d.get())) g_wb->ReloadIfChanged(d.get());
  }
}

bool WaitSaves(const std::vector<Doc*>* docs) {
  auto pending = [docs] {
    for (auto& w : g_writes) {
      if (!docs) return true;
      if (!w.doc.expired() && std::find(docs->begin(), docs->end(), w.raw) != docs->end()) return true;
    }
    return false;
  };
  if (!pending()) return true;
  if (g_waitPending || g_inWait) return false;  // (a wait is on already: this is a close asked for from inside it)
  struct In {
    In() { g_inWait = true; }
    ~In() { g_inWait = false; }
  } in;
  // a moment first, without a dialog: most writes end well within it (their ends arrive through RunOnUI)
  for (uint64_t until = NowMs() + 400; pending() && NowMs() < until;) {
    MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_POSTMESSAGE);
    MSG m;
    while (PeekMessageW(&m, nullptr, WM_APP_RUN, WM_APP_RUN, PM_REMOVE)) DispatchMessageW(&m);
  }
  if (!pending()) return true;
  wstring names;
  int n = 0;
  bool net = false;  // (else only large local files, saved on a worker)
  for (auto& w : g_writes) {
    if (docs && (w.doc.expired() || std::find(docs->begin(), docs->end(), w.raw) == docs->end())) continue;
    if (++n <= 6) names += L"\n" + w.target;
    net = net || IsNetworkPath(w.target);
  }
  if (n > 6) names += Format(L"\n…（共 %d 个文件）", n);
  g_waitDone = false;
  g_waitDlg = nullptr;
  g_waitPending = pending;
  SetTimer(g_mainHwnd, kWaitTimer, 100, job::UiTimer<WaitTick>);
  g_waitHook = SetWindowsHookExW(WH_CBT, job::UiHook<WaitHook>, nullptr, GetCurrentThreadId());
  g_wb->Ask((net ? L"正在保存到网络位置:" : L"正在保存:") + names +
                (net ? L"\n\n保存完成后会自动继续。网络很慢或已断开时可能要等几十秒。\n" : L"\n\n保存完成后会自动继续。\n") +
                L"“停止等待”: 先回到编辑器，保存仍在后台进行，完成或失败时会在状态栏提示。",
            MB_OK | MB_ICONINFORMATION);
  KillTimer(g_mainHwnd, kWaitTimer);
  if (g_waitHook) UnhookWindowsHookEx(g_waitHook), g_waitHook = nullptr;
  g_waitDlg = nullptr;
  g_waitPending = nullptr;
  return g_waitDone || !pending();
}

void OpenBegin(const DocPtr& d) {
  g_reads.push_back({d, d.get(), d->path});
  if (g_wb) g_wb->UpdateStatus();
}

void OpenEnd(const Doc* d) {
  g_reads.erase(std::remove_if(g_reads.begin(), g_reads.end(), [d](const Read& r) { return r.raw == d || r.doc.expired(); }),
                g_reads.end());
  if (g_wb) g_wb->UpdateStatus();
}

bool Opening(const Doc* d) {
  for (auto& r : g_reads)
    if (r.raw == d && !r.doc.expired()) return true;
  return false;
}

int Opens() {
  int n = 0;
  for (auto& r : g_reads) n += !r.doc.expired();
  return n;
}

DWORD WaitMs(bool save) { return (save ? Saves() : Opens()) > 0 ? 0 : 150; }

void AddStatusItems(std::vector<StatusItem>& items) {
  uint64_t now = NowMs();
  std::vector<const Write*> shown;
  for (auto& w : g_writes)
    if (now >= w.show) shown.push_back(&w);
  if (!shown.empty()) {
    StatusItem it;
    it.icon = ic::Sync;
    it.text = shown.size() == 1 ? L"正在保存 " + PathName(shown[0]->target) + L"…"
                                : Format(L"正在保存 %d 个文件…", (int)shown.size());
    bool net = false;
    for (auto* w : shown) it.tip += L"\n" + w->target, net = net || IsNetworkPath(w->target);
    it.tip = (net ? L"正在保存到网络位置:" : L"正在保存:") + it.tip;
    it.tip += L"\n完成之前标签上的圆点不会消失；失败时会提示，更改仍保留在编辑器中。";
    items.push_back(std::move(it));
  }
  int opens = Opens();
  if (opens) {
    StatusItem it;
    it.icon = ic::Sync;
    wstring first;
    for (auto& r : g_reads)
      if (!r.doc.expired()) {
        if (first.empty()) first = r.path;
        it.tip += L"\n" + r.path;
      }
    it.text = opens == 1 ? L"正在打开 " + PathName(first) + L"…" : Format(L"正在打开 %d 个文件…", opens);
    it.tip = L"正在从网络位置读取:" + it.tip + L"\n关闭标签即可取消。";
    items.push_back(std::move(it));
  }
}

void TestDelay(const wstring& path) {
  if (int ms = g_testDelay.load(); ms > 0 && IsNetworkPath(path)) Sleep((DWORD)ms);
}

wstring Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  if (op == L"delay") {
    g_testDelay = std::max(0, _wtoi(rest.c_str()));
    return Format(L"ok delay=%d", g_testDelay.load());
  }
  if (op == L"state" || op.empty()) {
    wstring s = Format(L"delay=%d saves=%d opens=%d waiting=%d", g_testDelay.load(), (int)g_writes.size(), Opens(), (int)g_inWait);
    for (auto& w : g_writes)
      s += Format(L"\nsave %s again=%d recheck=%d history=%d open=%d", w.target.c_str(), w.again, (int)w.recheck,
                  (int)w.history, (int)!w.doc.expired());
    for (auto& r : g_reads)
      if (!r.doc.expired()) s += L"\nopen " + r.path;
    return s;
  }
  return L"error: net delay <ms>|state";
}
}  // namespace netio
