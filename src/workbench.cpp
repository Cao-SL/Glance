#include "workbench.h"

#include <dwmapi.h>
#include <shlwapi.h>
#include <psapi.h>
#include <uxtheme.h>
#include <wincodec.h>

#include "autosave.h"
#include "blame.h"
#include "bookmarks.h"
#include "diffseq.h"
#include "uia.h"
#include "notes.h"
#include "breadcrumbs.h"
#include "stickyscroll.h"
#include "chrome.h"
#include "cli.h"
#include "commands.h"
#include "context.h"
#include "diffview.h"
#include "droptarget.h"
#include "patch.h"
#include "editor.h"
#include "explorer.h"
#include "files.h"
#include "findbar.h"
#include "foldercmp.h"
#include "format.h"
#include "fswatch.h"
#include "hexview.h"
#include "hovertip.h"
#include "csvview.h"
#include "hugedoc.h"
#include "hugeview.h"
#include "imagecmp.h"
#include "imageview.h"
#include "lang/core/index.h"
#include "lang/frontend.h"
#include "lang/service.h"
#include "languages.h"
#include "localhistory.h"
#include "logview.h"
#include "macro.h"
#include "markdown.h"
#include "mdedit.h"
#include "mdhtml.h"
#include "mdnet.h"
#include "previewfollow.h"
#include "print.h"
#include "htmlmd.h"
#include "mermaid.h"
#include "netio.h"
#include "proc.h"
#include "quickpick.h"
#include "review.h"
#include "reviewview.h"
#include "outline.h"
#include "pdfview.h"
#include "refsview.h"
#include "rename.h"
#include "scm.h"
#include "submodule.h"
#include "search.h"
#include "settings.h"
#include "tasks.h"
#include "terminal.h"
#include "texttools.h"
#include "worktree.h"
#include "update.h"
#include "version.h"

#define GLANCE_WIDE2(s) L##s
#define GLANCE_WIDE(s) GLANCE_WIDE2(s)
#define GLANCE_VER_W GLANCE_WIDE(GLANCE_VER_STR)

Workbench* g_wb = nullptr;
void DrainUIQueue();

enum { TIMER_GIT = 101, TIMER_AUTOSAVE = 103, TIMER_REVIEW = 104, TIMER_BACKUP = 105, TIMER_COMPARE = 106, TIMER_ROOT = 107 };
constexpr float kActW = 48, kStatusH = 22, kSashW = 4;

// ---------------------------------------------------------------- dark mode (undocumented uxtheme ordinals)
namespace {
using SetPreferredAppModeFn = int(WINAPI*)(int);
using AllowDarkModeForWindowFn = bool(WINAPI*)(HWND, bool);
using FlushMenuThemesFn = void(WINAPI*)();
SetPreferredAppModeFn pSetPreferredAppMode;
AllowDarkModeForWindowFn pAllowDarkModeForWindow;
FlushMenuThemesFn pFlushMenuThemes;

void LoadDarkApi() {
  static bool done = false;
  if (done) return;
  done = true;
  HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!ux) return;
  pSetPreferredAppMode = (SetPreferredAppModeFn)GetProcAddress(ux, MAKEINTRESOURCEA(135));
  pAllowDarkModeForWindow = (AllowDarkModeForWindowFn)GetProcAddress(ux, MAKEINTRESOURCEA(133));
  pFlushMenuThemes = (FlushMenuThemesFn)GetProcAddress(ux, MAKEINTRESOURCEA(136));
}

void ApplyWindowDark(HWND h, bool dark) {
  LoadDarkApi();
  if (pAllowDarkModeForWindow) pAllowDarkModeForWindow(h, dark);
  BOOL v = dark;
  DwmSetWindowAttribute(h, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &v, sizeof v);
}

bool SystemPrefersDark() {
  DWORD v = 1, sz = sizeof v;
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                   L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS)
    return v == 0;
  return true;
}

bool ThemeSettingDark() {
  wstring t = settings::Get(L"workbench", L"theme", L"auto");
  if (t == L"dark") return true;
  if (t == L"light") return false;
  return SystemPrefersDark();
}

wstring SessionSection(const wstring& root) {
  uint32_t h = 2166136261u;
  for (wchar_t ch : Lower(root)) h = (h ^ ch) * 16777619u;
  return root.empty() ? L"session.none" : Format(L"session.%08x", h);
}

void ReplaceDocText(Doc* d, const string& utf8, bool resetUndo) {
  diag::TextReplacing(d, utf8);  // (problems shown in it: placed again)
  bookmarks::TextReplacing(d, utf8);
  Sci& h = HelperSci();
  h(SCI_SETDOCPOINTER, 0, d->sdoc);
  bool ro = h(SCI_GETREADONLY) != 0;
  h(SCI_SETREADONLY, 0);
  h(SCI_SETTEXT, 0, (sptr_t)utf8.c_str());
  if (resetUndo) {
    h(SCI_EMPTYUNDOBUFFER);
    h(SCI_SETSAVEPOINT);
  }
  h(SCI_SETREADONLY, ro);
  h(SCI_SETDOCPOINTER, 0, 0);
  d->version++;  // (through the helper view: no editor saw the change; caches of the text are keyed by it)
  diag::TextReplaced(d);
  bookmarks::TextReplaced(d);
  notes::TextReplaced(d);
}
}  // namespace

// ---------------------------------------------------------------- creation
static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_NCCREATE) {
    g_wb->hwnd = h;
    g_mainHwnd = h;
  }
  if (g_wb && g_wb->hwnd == h) return g_wb->Proc(m, w, l);
  return DefWindowProcW(h, m, w, l);
}

bool Workbench::Create(int nCmdShow) {
  g_wb = this;
  LoadTheme(ThemeSettingDark());
  WNDCLASSEXW wc{sizeof wc};
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = job::UiProc<MainProc>;
  wc.hInstance = g_hInst;
  wc.hIcon = LoadIconW(g_hInst, MAKEINTRESOURCEW(1));
  wc.hIconSm = (HICON)LoadImageW(g_hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, 0);
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.lpszClassName = L"GlanceMain";
  RegisterClassExW(&wc);

  int x = settings::GetInt(L"window", L"x", CW_USEDEFAULT), y = settings::GetInt(L"window", L"y", CW_USEDEFAULT);
  int w = settings::GetInt(L"window", L"w", 1280), h = settings::GetInt(L"window", L"h", 820);
  bool max = settings::GetBool(L"window", L"max", false);
  // keep the window on a visible monitor
  RECT r{x, y, x + w, y + h};
  if (x == CW_USEDEFAULT || !MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) x = y = CW_USEDEFAULT;
  // a further window: a step down and right of the one in front, not exactly on top of it
  if (HWND other = FindWindowW(L"GlanceMain", nullptr); other && !IsIconic(other) && !IsZoomed(other)) {
    RECT o;
    GetWindowRect(other, &o);
    RECT n{o.left + 32, o.top + 32, o.left + 32 + w, o.top + 32 + h};
    HMONITOR mon = MonitorFromRect(&n, MONITOR_DEFAULTTONULL);
    MONITORINFO mi{sizeof mi};
    if (mon && GetMonitorInfoW(mon, &mi) && n.right <= mi.rcWork.right && n.bottom <= mi.rcWork.bottom) x = n.left, y = n.top;
    else if (mon && GetMonitorInfoW(mon, &mi)) x = mi.rcWork.left, y = mi.rcWork.top;
  }
  CreateWindowExW(WS_EX_ACCEPTFILES, L"GlanceMain", L"Glance", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, w, h, nullptr,
                  nullptr, g_hInst, nullptr);
  if (!hwnd) return false;
  dpi = WindowDpi(hwnd);
  InitRunOnUI(hwnd);
  job::OnUiNoMemory([] {
    if (g_wb && !g_wb->closing_ && settings::GetBool(L"files", L"backupUnsaved", true)) g_wb->BackupWrite();
  }, [] {
    if (!g_wb) return;
    bool unsaved = false, safe = true;
    for (auto& d : g_wb->docs_)
      if (d->dirty) {
        unsaved = true;
        auto it = g_wb->backups_.find(d.get());
        safe &= it != g_wb->backups_.end() && it->second.live;
      }
    g_wb->Notify(wstring(L"内存不足，操作没有完成。") + (!unsaved ? L"" : safe ? L"未保存的更改已备份。" : L"请尽快保存更改。"), 2);
  });
  ApplyWindowDark(hwnd, g_theme.dark);
  LoadDarkApi();
  if (pSetPreferredAppMode) pSetPreferredAppMode(g_theme.dark ? 2 : 3);
  if (pFlushMenuThemes) pFlushMenuThemes();

  editorZoom = settings::GetInt(L"editor", L"zoom", 0);
  sidebarW = (float)settings::GetInt(L"layout", L"sidebarW", 260);
  panelH = (float)settings::GetInt(L"layout", L"panelH", 260);
  sidebarOn_ = settings::GetBool(L"layout", L"sidebar", true);
  side_ = (SideView)std::clamp(settings::GetInt(L"layout", L"side", 0), 0, 4);  // (a folder comparison is not restored)
  CreateChildren();
  RegisterCommands();
  ShowWindow(hwnd, max ? SW_SHOWMAXIMIZED : nCmdShow);
  Layout();
  UpdateStatus();
  UpdateTitle();
  SetTimer(hwnd, TIMER_AUTOSAVE, 60000, nullptr);
  SetTimer(hwnd, TIMER_BACKUP, 3000, nullptr);
  return true;
}

void Workbench::CreateChildren() {
  activity = new ActivityBar();
  activity->Create(hwnd);
  activity->selected = (int)side_;
  activity->sidebarVisible = sidebarOn_;
  activity->onSelect = [this](int i) { ShowSideView((SideView)i, true); };
  activity->onMenu = [this](float x, float y) {
    POINT p{activity->Px(x), activity->Px(y)};
    ClientToScreen(activity->hwnd, &p);
    ShowMainMenu(p.x, p.y);
  };

  explorer = new ExplorerView();
  explorer->Create(hwnd);
  search = new SearchView();
  search->CreateView(hwnd);
  scm = new ScmView();
  scm->CreateView(hwnd);
  reviewView = new ReviewView();
  reviewView->Create(hwnd);
  outline = new OutlineView();
  outline->CreateView(hwnd);
  folderCmp = new FolderCompareView();
  folderCmp->CreateView(hwnd);
  refs = new RefsView();
  refs->CreateView(hwnd);
  explorer->uiaName = L"资源管理器", search->uiaName = L"搜索", scm->uiaName = L"源代码管理", reviewView->uiaName = L"变更审阅";
  outline->uiaName = L"大纲", folderCmp->uiaName = L"比较文件夹", refs->uiaName = L"引用", activity->uiaName = L"活动栏";
  review::onChanged = [this] { OnReviewChanged(); };

  sideSash_ = std::make_unique<Sash>();
  sideSash_->vertical = true;
  sideSash_->drawLine = false;
  sideSash_->bgA = &g_theme.sideBg;
  sideSash_->Create(hwnd);
  {
    float start = 0;
    sideSash_->onStart = [this, start]() mutable { start = sidebarW; };
    static float s_start = 0;
    sideSash_->onStart = [this] { s_start = sidebarW; };
    sideSash_->onDrag = [this](float d) {
      sidebarW = std::clamp(s_start + d, 170.f, std::max(200.f, Dip() * 0.6f));
      Layout();
    };
    sideSash_->onDoubleClick = [this] {
      sidebarW = 260;
      Layout();
    };
  }

  auto g = std::make_unique<EditorGroup>();
  g->CreateGroup(hwnd);
  groups_.push_back(std::move(g));

  groupSash_ = std::make_unique<Sash>();
  groupSash_->vertical = true;
  groupSash_->Create(hwnd);
  groupSash_->Show(false);
  {
    static float s_split = 0.5f;
    groupSash_->onStart = [this] { s_split = groupSplit_; };
    groupSash_->onDrag = [this](float d) {
      float total = EditorAreaW();
      if (total > 0) groupSplit_ = std::clamp(s_split + d / total, 0.15f, 0.85f);
      Layout();
    };
    groupSash_->onDoubleClick = [this] {
      groupSplit_ = 0.5f;
      Layout();
    };
  }

  panelSash_ = std::make_unique<Sash>();
  panelSash_->vertical = false;
  panelSash_->drawLine = false;
  panelSash_->bgB = &g_theme.panelBg;
  panelSash_->Create(hwnd);
  {
    static float s_h = 0;
    panelSash_->onStart = [this] { s_h = panelH; };
    panelSash_->onDrag = [this](float d) {
      panelH = s_h - d;
      panelMax_ = false;
      Layout();
    };
  }

  terminal = new TerminalPanel();
  terminal->CreatePanel(hwnd);
  terminal->uiaName = L"终端";
  terminal->ApplyZoom(0);
  terminal->onClosePanel = [this] { ShowPanel(false); };
  terminal->onToggleMaximize = [this] { ToggleMaximizePanel(); };
  tasks::Init();

  status = new StatusBar();
  status->Create(hwnd);

  quick = new QuickPick();
  quick->CreatePick(hwnd);
  status->uiaName = L"状态栏", quick->uiaName = L"快速打开";

  git::onChanged = [this] {
    scm->Update();
    int n = 0;
    for (auto& st : git::Repos())
      for (auto& c : st->changes)
        if (c.x != L'!') n++;
    activity->scmBadge = n;
    activity->Invalidate();
    explorer->Invalidate();
    UpdateStatus();
    // index may have changed (commit, stage, checkout): refresh editor change markers
    gitKnown_ = true;
    if (!groups_.empty())
      for (auto& d : docs_)
        if (d->kind == DocKind::Text && !d->path.empty()) groups_[0]->RefreshGitBase(d.get());
    blame::RepoChanged();  // a commit or checkout moves HEAD: blame margins are recomputed
    RefreshCompares(nullptr);
    SeedReview();
    SetTimer(hwnd, TIMER_REVIEW, 3500, nullptr);
  };
  fileindex::onReady = [this] {
    sym::Rebuild(root);
    SeedReview();
    quick->IndexChanged();
  };
  sym::onReady = [this] {
    for (auto& g : groups_) g->RefreshSemantic();
    quick->IndexChanged();
  };
}

float Workbench::Dip() const {
  RECT rc;
  GetClientRect(hwnd, &rc);
  return (rc.right - rc.left) * 96.f / dpi;
}

float Workbench::EditorAreaW() const {
  float w = Dip() - kActW - (sidebarOn_ ? sidebarW : 0);
  return std::max(0.f, w);
}

// ---------------------------------------------------------------- layout
void Workbench::Layout() {
  if (!hwnd || !status) return;
  RECT rc;
  GetClientRect(hwnd, &rc);
  float s = dpi / 96.f;
  auto P = [s](float v) { return (int)std::round(v * s); };
  float W = rc.right / s, H = rc.bottom / s;
  if (W < 10 || H < 10) return;
  float bodyH = H - kStatusH;
  status->Move(0, P(bodyH), rc.right, rc.bottom - P(bodyH));
  activity->Move(0, 0, P(kActW), P(bodyH));
  activity->sidebarVisible = sidebarOn_;
  activity->selected = (int)side_;
  activity->Invalidate();

  sidebarW = std::clamp(sidebarW, 170.f, std::max(200.f, W * 0.6f));
  float sx = kActW, sw = sidebarOn_ ? sidebarW : 0;
  Pane* views[7] = {explorer, search, scm, reviewView, outline, folderCmp, refs};
  for (int i = 0; i < 7; i++) {
    bool on = sidebarOn_ && (int)side_ == i;
    if (on) views[i]->Move(P(sx), 0, P(sx + sw) - P(sx), P(bodyH));
    views[i]->Show(on);
  }
  sideSash_->Show(sidebarOn_);
  if (sidebarOn_) sideSash_->Move(P(sx + sw - kSashW / 2), 0, P(kSashW), P(bodyH));

  float ex = sx + sw, ew = std::max(0.f, W - ex);
  float ph = 0;
  if (panelOn_) {
    panelH = std::clamp(panelH, 80.f, std::max(100.f, bodyH - 120));
    ph = panelMax_ ? bodyH : panelH;
  }
  float eh = bodyH - ph;
  terminal->Show(panelOn_);
  panelSash_->Show(panelOn_ && !panelMax_);
  terminal->maximized = panelMax_;
  if (panelOn_) {
    terminal->Move(P(ex), P(eh), rc.right - P(ex), P(bodyH) - P(eh));
    if (!panelMax_) panelSash_->Move(P(ex), P(eh - kSashW / 2), rc.right - P(ex), P(kSashW));
  }
  bool showEditors = eh > 1;
  if (groups_.size() == 1) {
    groups_[0]->Show(showEditors);
    if (showEditors) groups_[0]->Move(P(ex), 0, rc.right - P(ex), P(eh));
    groupSash_->Show(false);
  } else {
    float w1 = std::round(ew * groupSplit_);
    groups_[0]->Show(showEditors);
    groups_[1]->Show(showEditors);
    if (showEditors) {
      groups_[0]->Move(P(ex), 0, P(ex + w1) - P(ex), P(eh));
      groups_[1]->Move(P(ex + w1), 0, rc.right - P(ex + w1), P(eh));
      groupSash_->Move(P(ex + w1 - kSashW / 2), 0, P(kSashW), P(eh));
    }
    groupSash_->Show(showEditors);
  }
  // sashes above their neighbours
  SetWindowPos(sideSash_->hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  SetWindowPos(groupSash_->hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  SetWindowPos(panelSash_->hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  if (quick->IsOpen()) quick->Reposition();
}

// ---------------------------------------------------------------- side bar / panel
void Workbench::ShowSideView(SideView v, bool toggle, bool focus) {
  if (toggle && sidebarOn_ && side_ == v) {
    bool hadFocus = false;
    Pane* views[7] = {explorer, search, scm, reviewView, outline, folderCmp, refs};
    HWND f = GetFocus();
    hadFocus = f && (f == views[(int)v]->hwnd || IsChild(views[(int)v]->hwnd, f));
    if (!hadFocus && focus) {
      // first press focuses the visible view, second press hides it
    } else {
      sidebarOn_ = false;
      Layout();
      FocusActiveEditor();
      return;
    }
  }
  side_ = v;
  sidebarOn_ = true;
  if (v == SideView::References) activity->references = true;
  Layout();
  if (!focus) return;
  switch (v) {
    case SideView::Explorer: explorer->Focus(); break;
    case SideView::Search: {
      wstring seed;
      if (EditorGroup* g = ActiveGroup()) seed = g->WordOrSelection();
      search->FocusInput(seed);
      break;
    }
    case SideView::Scm: scm->FocusInput(); break;
    case SideView::Review: reviewView->Focus(); break;
    case SideView::Outline: outline->FocusTree(); break;
    case SideView::FolderCompare: folderCmp->FocusList(); break;
    case SideView::References: refs->FocusList(); break;
  }
}

void Workbench::ToggleSidebar() {
  sidebarOn_ = !sidebarOn_;
  Layout();
  if (!sidebarOn_) FocusActiveEditor();
}

void Workbench::ShowPanel(bool on, bool focus, bool newShell) {
  bool wasFocused = TerminalFocused();
  panelOn_ = on;
  if (!on) panelMax_ = false;
  Layout();
  // after the layout, so that the shell starts with the panel's width: the pseudo console of Windows 10 does not put
  // together again what it broke into short lines before
  if (on && newShell && !terminal->HasSessions()) terminal->NewSession();
  if (on && focus) terminal->FocusTerminal();
  if (!on && wasFocused) FocusActiveEditor();
}

void Workbench::TogglePanel() {
  if (panelOn_ && TerminalFocused()) ShowPanel(false);
  else ShowPanel(true, true);
}

void Workbench::ToggleMaximizePanel() {
  if (!panelOn_) {
    ShowPanel(true, true);
    panelMax_ = true;
  } else panelMax_ = !panelMax_;
  Layout();
}

bool Workbench::TerminalFocused() const { return terminal && (GetFocus() == terminal->hwnd || terminal->FindHasFocus()); }

void Workbench::RunInTerminal(const wstring& cmd) {
  ShowPanel(true, true);
  terminal->Send(cmd + L"\r");
}

void Workbench::SendToTerminal(const wstring& text) {
  ShowPanel(true, true);
  terminal->Send(text);
  terminal->FocusTerminal();
}

wstring Workbench::FileReference(const wstring& path, int firstLine, int lastLine) const {
  wstring rel = !root.empty() && PathUnder(path, root) ? PathRel(path, root) : path;
  std::replace(rel.begin(), rel.end(), L'\\', L'/');
  if (rel.empty()) rel = L".";
  if (IsDir(path) && rel.back() != L'/') rel += L'/';
  wstring ref = rel.find(L' ') == wstring::npos ? L"@" + rel : L"@\"" + rel + L"\"";
  if (firstLine > 0) ref += lastLine > firstLine ? Format(L"#L%d-%d", firstLine, lastLine) : Format(L"#L%d", firstLine);
  return ref;
}

wstring Workbench::FileReferenceForEditor() const {
  Doc* d = ActiveDoc();
  EditorGroup* g = ActiveGroup();
  if (!d || d->path.empty() || !g) return {};
  int a = 0, b = 0;
  return g->SelectionLines(a, b) ? FileReference(d->path, a, b) : FileReference(d->path);
}

void Workbench::NewTerminal(const wstring& cwd) {

  panelOn_ = true;
  Layout();  // (first: see ShowPanel)
  terminal->NewSession(L"", cwd);
  terminal->FocusTerminal();
}

// ---------------------------------------------------------------- groups
EditorGroup* Workbench::ActiveGroup() const {
  if (groups_.empty()) return nullptr;
  return groups_[std::clamp(activeGroup_, 0, (int)groups_.size() - 1)].get();
}

int Workbench::GroupIndex(EditorGroup* g) const {
  for (int i = 0; i < (int)groups_.size(); i++)
    if (groups_[i].get() == g) return i;
  return -1;
}

void Workbench::SetActiveGroup(EditorGroup* g) {
  int i = GroupIndex(g);
  if (i < 0 || i == activeGroup_) return;
  activeGroup_ = i;
  for (auto& gr : groups_) gr->Invalidate();
  UpdateStatus();
  UpdateTitle();
}

EditorGroup* Workbench::SplitEditor(bool focus) {
  if (groups_.size() >= 2) {
    EditorGroup* other = groups_[activeGroup_ == 0 ? 1 : 0].get();
    if (focus) {
      SetActiveGroup(other);
      other->FocusEditor();
    }
    return other;
  }
  EditorGroup* cur = ActiveGroup();
  auto g = std::make_unique<EditorGroup>();
  g->CreateGroup(hwnd);
  EditorGroup* ng = g.get();
  groups_.push_back(std::move(g));
  groupSplit_ = 0.5f;
  Layout();
  if (cur && cur->CurrentPtr()) ng->ShowDoc(cur->CurrentPtr(), focus);
  if (focus) SetActiveGroup(ng);
  return ng;
}

void Workbench::CloseGroup(EditorGroup* g) {
  int i = GroupIndex(g);
  if (i < 0 || groups_.size() <= 1) return;
  std::vector<Doc*> dirty;
  for (auto& d : g->tabs) {
    bool elsewhere = false;
    for (auto& other : groups_)
      if (other.get() != g && other->IndexOf(d.get()) >= 0) elsewhere = true;
    if (d->dirty && !elsewhere) dirty.push_back(d.get());
  }
  if (!dirty.empty() && !ConfirmClose(dirty)) return;
  std::vector<DocPtr> tabs = g->tabs;
  auto owned = std::move(groups_[i]);
  groups_.erase(groups_.begin() + i);
  activeGroup_ = 0;
  owned.reset();  // detaches its documents and destroys its windows
  for (auto& d : tabs)
    if (!AnyTabShows(d.get())) ForgetDoc(d.get());
  Layout();
  FocusActiveEditor();
  UpdateStatus();
  UpdateTitle();
}

Doc* Workbench::ActiveDoc() const {
  EditorGroup* g = ActiveGroup();
  return g ? g->Current() : nullptr;
}

void Workbench::FocusActiveEditor() {
  if (EditorGroup* g = ActiveGroup()) {
    if (g->Current()) g->FocusEditor();
    else SetFocus(g->hwnd);
  }
}

// ---------------------------------------------------------------- documents
DocPtr Workbench::FindDoc(const wstring& path) const {
  for (auto& d : docs_)
    if ((d->kind == DocKind::Text || d->kind == DocKind::Huge || d->kind == DocKind::Image || d->kind == DocKind::Pdf || (d->kind == DocKind::Hex && d->binary)) &&
        !d->path.empty() && IEq(d->path, path))
      return d;
  return nullptr;
}

DocPtr Workbench::Share(Doc* d) const {
  for (auto& p : docs_)
    if (p.get() == d) return p;
  return nullptr;
}

bool Workbench::AnyTabShows(Doc* d) const {
  for (auto& g : groups_)
    if (g->IndexOf(d) >= 0) return true;
  return false;
}

void Workbench::ForgetDoc(Doc* d) {
  auto it = std::find_if(docs_.begin(), docs_.end(), [d](const DocPtr& p) { return p.get() == d; });
  if (it == docs_.end()) return;
  DocPtr keep = *it;  // keep alive until released
  docs_.erase(it);
  if (!d->path.empty() && d->kind != DocKind::Diff && d->kind != DocKind::Preview) {
    closed_.erase(std::remove_if(closed_.begin(), closed_.end(), [d](const wstring& p) { return IEq(p, d->path); }),
                  closed_.end());
    closed_.push_back(d->path);
    if (closed_.size() > 30) closed_.erase(closed_.begin());
  }
  cli::DocClosed(d);  // (a launcher waiting for this file: --wait)
  lang::service::Sync(LangDocs());  // (the index drops the declarations of its unsaved text)
  ReleaseDoc(d);
  preview::Poke();  // (a preview of it says that it is closed)
}

Doc* Workbench::OpenFile(const wstring& rawPath, int line, int col, int group, bool focus) {
  wstring path = NormPath(FullPath(rawPath));
  // on a network path the file is looked at and read on a worker (OpenNetFile); open already: only shown
  bool net = IsNetworkPath(path);
  EditorGroup* g = group >= 0 && group < (int)groups_.size() ? groups_[group].get() : ActiveGroup();
  if (group < 0 && g && groups_.size() == 2 && preview::IsSide(g->Current()))  // (not over the preview beside the editor)
    g = groups_[g == groups_[0].get() ? 1 : 0].get();
  if (net && !FindDoc(path)) return OpenNetFile(path, line, col, g, focus);
  if (!net && IsDir(path)) {
    OpenFolder(path);
    return nullptr;
  }
  DocPtr d = FindDoc(path);
  if (!d) {
    if (!IsFile(path)) {
      Notify(L"文件不存在: " + path, 2);
      return nullptr;
    }
    d = std::make_shared<Doc>();
    d->path = path;
    d->title = PathName(path);
    d->tip = path;
    wstring err;
    if (IsImagePath(path)) {
      d->kind = DocKind::Image;
      d->readOnly = true;
      d->lang = PlainLang();
      d->size = FileSize(path);
      d->mtime = FileTime(path);
    } else if (pdf::IsPdfPath(path) && pdf::SniffPdf(path)) {
      d->kind = DocKind::Pdf;  // (read by its view)
      d->readOnly = true;
      d->lang = PlainLang();
      d->size = FileSize(path);
      d->mtime = FileTime(path);
    } else if (hexview::SniffBinary(path)) {
      hexview::InitDoc(d.get(), true);  // (not read: the hex view streams it)
    } else if (!LoadDoc(d, &err)) {
      Notify(L"无法打开 " + path + L": " + err, 2);
      return nullptr;
    } else if (d->binary && d->kind == DocKind::Text) {
      hexview::InitDoc(d.get(), true);  // (became binary since it was sniffed)
    }
    if (d->kind == DocKind::Text && lang::service::IsLibraryCopy(path)) d->readOnly = true;  // (a copy for viewing)
    docs_.push_back(d);
    if (d->kind == DocKind::Text) lhist::FileOpened(path);  // (local history: compared with at the next change)
    if (d->kind == DocKind::Huge) {
      Notify(L"以大文件模式打开 (" + FormatSize(d->size) + L")：后台建立行索引，可浏览、搜索和少量编辑。");
    } else if (d->plain) {
      Notify(L"文件较大 (" + FormatSize(d->size) + L")，已关闭语法高亮和折叠。");
    }
  }
  bool preview = !focus && settings::GetBool(L"workbench", L"previewTabs", true) && !restoring;
  g->ShowDoc(d, focus, preview);
  if (line > 0) g->GotoLine(line, col, 0, focus);
  quick->AddRecentFile(path);
  return d.get();
}

namespace {
// What a worker found out about a file on a network path before it is opened (OpenNetFile)
struct NetOpen {
  wstring path;
  DWORD attr = INVALID_FILE_ATTRIBUTES, error = 0;
  wstring err;
  uint64_t size = 0, mtime = 0;
  bool image = false, pdf = false, binary = false, huge = false, readOk = false;
  std::shared_ptr<string> data;
  std::shared_ptr<HugeDoc> hugeDoc;  // huge: opened here (its index is built in the background)

  ~NetOpen() { HugeDoc::Discard(std::move(hugeDoc)); }  // (not taken: the tab was closed meanwhile)
  void Run() {
    netio::TestDelay(path);
    attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
      error = GetLastError();
      err = LastErrorText();
      return;
    }
    if (attr & FILE_ATTRIBUTE_DIRECTORY) return;
    size = FileSize(path);
    mtime = FileTime(path);
    if ((image = IsImagePath(path))) return;
    if ((pdf = pdf::IsPdfPath(path) && pdf::SniffPdf(path))) return;
    if ((binary = hexview::SniffBinary(path))) return;
    if ((huge = size >= kHugeLimit)) {
      if (!(hugeDoc = HugeDoc::Open(path, &err))) readOk = false;
      return;
    }
    data = std::make_shared<string>();
    if (!(readOk = ReadAll(path, *data))) err = LastErrorText();
  }
  bool Missing() const { return attr == INVALID_FILE_ATTRIBUTES && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND); }
};

// d (path set) as what r found; false with *err when it cannot be opened
bool FillNetDoc(Doc* d, const DocPtr& keep, NetOpen& r, wstring* err) {
  d->size = r.size;
  d->mtime = r.mtime;
  d->loading = false;
  auto hex = [d] {  // (hexview::InitDoc without looking at the file again)
    d->kind = DocKind::Hex;
    d->binary = true;
    d->readOnly = true;
    d->lang = PlainLang();
    d->title = PathName(d->path);
    d->tip = d->path;
  };
  if (r.image || r.pdf) {
    d->kind = r.pdf ? DocKind::Pdf : DocKind::Image;
    d->readOnly = true;
    d->lang = PlainLang();
    return true;
  }
  if (r.binary) return hex(), true;
  if (r.huge) {  // (opened by the worker)
    if (!r.hugeDoc) return *err = r.err, false;
    d->kind = DocKind::Huge;
    d->huge = std::move(r.hugeDoc);
    d->fmt = d->huge->fmt;
    d->lang = LangForPath(d->path);
    return true;
  }
  if (!r.readOk) return *err = r.err, false;
  if (!LoadDocBytes(keep, std::move(r.data), err)) return false;
  if (d->binary && d->kind == DocKind::Text) hex();
  return true;
}
}  // namespace

// A file on a network path that is not open yet. Looked at and read on a worker: done within the wait, it opens
// like a local file; else its tab is shown at once (正在打开…) and filled when the read is done, or closed with
// the reason when it cannot be opened. Closing the tab meanwhile drops the result.
Doc* Workbench::OpenNetFile(const wstring& path, int line, int col, EditorGroup* g, bool focus) {
  auto r = std::make_shared<NetOpen>();
  r->path = path;
  auto tab = std::make_shared<std::weak_ptr<Doc>>();  // the placeholder, once late
  bool quiet = restoring;
  auto opened = [this, path](const DocPtr& d) {
    if (d->kind == DocKind::Text) lhist::FileOpened(path);
    if (d->kind == DocKind::Huge) Notify(L"以大文件模式打开 (" + FormatSize(d->size) + L")：后台建立行索引，可浏览、搜索和少量编辑。");
    else if (d->plain) Notify(L"文件较大 (" + FormatSize(d->size) + L")，已关闭语法高亮和折叠。");
    quick->AddRecentFile(path);
  };
  auto failed = [this, path, quiet](const NetOpen& r, const wstring& err) {
    if (r.Missing()) {
      if (!quiet) Notify(L"文件不存在: " + path, 2);
    } else Notify(L"无法打开 " + path + L": " + err, 2);
  };
  bool late = RunSoon([r] { r->Run(); }, [this, r, tab, opened, failed] {
    DocPtr d = tab->lock();
    if (!d) return;
    netio::OpenEnd(d.get());
    if (std::find(docs_.begin(), docs_.end(), d) == docs_.end()) return;  // the tab was closed meanwhile
    auto close = [&] {
      for (auto& g : groups_)
        if (int i = g->IndexOf(d.get()); i >= 0) g->CloseTab(i, false);
      // a restored unsaved text that was waiting for this file: comes back untitled instead
      for (auto& p : backupPending_)
        if (!p.applied && p.doc.lock() == d) p.doc = BackupUntitled(p.path, p.lang), p.mtime.clear();
      UpdateStatus();
    };
    bool dir = r->attr != INVALID_FILE_ATTRIBUTES && (r->attr & FILE_ATTRIBUTE_DIRECTORY);
    if (dir) {
      close();
      OpenFolder(r->path);
      return;
    }
    wstring err = r->err;
    if (r->attr == INVALID_FILE_ATTRIBUTES || !FillNetDoc(d.get(), d, *r, &err)) {
      close();
      failed(*r, err);
      return;
    }
    opened(d);
    for (auto& g : groups_) g->DocLoaded(d.get());  // (now its view: text, image, hex or huge)
    UpdateTitle();
    UpdateStatus();
  }, NoMemResult([r] {
    r->hugeDoc = nullptr;
    r->attr = INVALID_FILE_ATTRIBUTES, r->error = 0, r->err = kNoMemText;
  }), netio::WaitMs(false));
  if (!late) {  // answered at once: as a local file
    if (r->attr != INVALID_FILE_ATTRIBUTES && (r->attr & FILE_ATTRIBUTE_DIRECTORY)) {
      OpenFolder(path);
      return nullptr;
    }
    auto d = std::make_shared<Doc>();
    d->path = path;
    d->title = PathName(path);
    d->tip = path;
    wstring err = r->err;
    if (r->attr == INVALID_FILE_ATTRIBUTES || !FillNetDoc(d.get(), d, *r, &err)) {
      failed(*r, err);
      return nullptr;
    }
    docs_.push_back(d);
    opened(d);
    g->ShowDoc(d, focus, !focus && settings::GetBool(L"workbench", L"previewTabs", true) && !restoring);
    if (line > 0) g->GotoLine(line, col, 0, focus);
    return d.get();
  }
  auto d = std::make_shared<Doc>();  // 正在打开…: an empty tab that takes nothing (not saved, not edited)
  d->path = path;
  d->title = PathName(path);
  d->tip = path;
  d->lang = PlainLang();
  d->loading = true;
  docs_.push_back(d);
  *tab = d;
  netio::OpenBegin(d);
  g->ShowDoc(d, focus, !focus && settings::GetBool(L"workbench", L"previewTabs", true) && !restoring);
  if (line > 0) g->GotoLine(line, col, 0, focus);  // (kept for when it is loaded)
  return d.get();
}

void Workbench::NewFile(const string& utf8, const Lang* lang) {
  DocPtr d = MakeTextDoc(L"", utf8, lang ? lang : PlainLang(), false);
  d->untitled = ++untitledCounter_;
  d->title = Format(L"Untitled-%d", d->untitled);
  d->tip = d->title;
  docs_.push_back(d);
  ActiveGroup()->ShowDoc(d, true);
}

namespace {
// A whole text file as UTF-8. `missingOk`: a missing file reads as empty (a deleted or not yet created side).
bool ReadTextFile(const wstring& path, string& out, bool missingOk = false) {
  out.clear();
  if (!IsFile(path)) return missingOk;
  string raw;
  return ReadAll(path, raw, 64 << 20) && DecodeText(raw, out);
}

wstring SlashPath(wstring p) {
  std::replace(p.begin(), p.end(), L'\\', L'/');
  return p;
}

// "与已保存的版本比较" for a file on a network path: the disk side, read on a worker and kept (the comparison follows
// the edits from it); read again when the file changes on disk (RefreshCompares) or was saved (its time differs).
struct SavedSide {
  string text;
  uint64_t seen = 0;  // the file's time stamp (as the document knows it) when it was last read
  bool reading = false;
  std::weak_ptr<Doc> compare;  // the comparison it is the left side of
};
struct SavedRead {
  wstring path;
  string text;
  bool ok = false;
  void Run() {
    netio::TestDelay(path);
    ok = ReadTextFile(path, text, true);
  }
};
bool g_comparesFromDisk = false;  // RefreshCompares is running (a change on disk: the disk sides are read again)
}  // namespace

// Set again with every reading: staging, a commit or git itself can make a rename of a change, or end one.
void Workbench::NameGitDiff(Doc* d, const wstring& path, bool staged) {
  auto st = git::RepoFor(path);
  if (!st->repo) return;
  wstring from = git::RenamedFrom(*st, path, staged), name = SlashPath(PathRel(path, st->top));
  wstring old = from.empty() ? name : SlashPath(PathRel(from, st->top));
  wstring title = git::RenameTitle(from, path) + (staged ? L" (已暂存)" : L" (工作区)");
  d->diffFrom = from;
  if (!d->sideBySide) return void(d->title = title);
  wstring left = old + (staged ? L" (HEAD)" : L" (暂存区)"), right = name + (staged ? L" (暂存区)" : L" (工作区)");
  if (d->title == title && d->diffLeftLabel == left && d->diffRightLabel == right) return;
  d->title = title;
  d->diffLeftLabel = left;
  d->diffRightLabel = right;
  d->tip = left + L" ↔ " + right;
  for (auto& g : groups_) {
    g->DiffRefresh(d);
    g->Invalidate();
  }
  UpdateTitle();
}

void Workbench::OpenDiff(const wstring& path, bool staged) {
  auto st = git::RepoFor(path);
  if (!st->repo) return;
  wstring top = st->top, name = SlashPath(PathRel(path, top));
  // a repository on a network path: git and the working tree are read on a worker (the share may be slow)
  bool net = IsNetworkPath(path) || IsNetworkPath(top);
  bool sbs = settings::GetBool(L"diff", L"sideBySide", true);
  wstring from = git::RenamedFrom(*st, path, staged);
  if ((IsImagePath(path) || IsImagePath(from)) && imgcmp::OpenGitChange(path, staged)) return;
  wstring old = from.empty() ? name : SlashPath(PathRel(from, top));
  wstring title = git::RenameTitle(from, path) + (staged ? L" (已暂存)" : L" (工作区)");
  string left, right;
  // (again: the names first, they can change with the state)
  auto reload = [this, path, staged](const DocPtr& d) {
    return [this, path, staged, w = std::weak_ptr<Doc>(d)](string& l, string& r) {
      if (DocPtr d = w.lock()) NameGitDiff(d.get(), path, staged);
      return GitSides(path, staged, l, r);
    };
  };
  if (sbs && !net && GitSides(path, staged, left, right)) {
    DocPtr d = OpenCompare(title, left, right, old + (staged ? L" (HEAD)" : L" (暂存区)"), name + (staged ? L" (暂存区)" : L" (工作区)"),
                           (staged ? L"git:s:" : L"git:w:") + Lower(path), path, false, true);
    d->diffFrom = from;
    d->diffStaged = staged;
    d->diffGit = true;
    d->diffReload = reload(d);
    return;
  }
  bool untracked = false;
  for (auto& c : st->changes)
    if (IEq(c.path, path) && c.x == L'?') untracked = true;
  wstring args = untracked ? L"diff --no-index -- /dev/null " + QuoteArg(name)
                           : (staged ? L"diff --cached -M -- " : L"diff -M -- ") + QuoteArg(name);
  if (!from.empty()) args += L" " + QuoteArg(old);  // (without it git shows the new name as an added file)
  // git's own diff text (binary content, a merge conflict, side by side switched off)
  auto unified = [this, path, staged, title](const ProcResult& r) {
    if (TellNoMemory(r, L"无法读取差异")) return;
    if (r.out.empty()) {
      if (!r.ok() && !r.err.empty()) Notify(L"git diff 失败: " + Trim(Widen(r.err)), 2);
      else OpenFile(path, -1, -1, -1, false);
      return;
    }
    // reuse an existing diff document for the same file/state
    for (auto& d : docs_) {
      if (d->kind == DocKind::Diff && !d->sideBySide && IEq(d->diffPath, path) && d->diffStaged == staged) {
        ReplaceDocText(d.get(), r.out, true);
        d->title = title;
        ActiveGroup()->ShowDoc(d, false, true);
        return;
      }
    }
    DocPtr d = MakeTextDoc(title, r.out, LangById(L"diff"), true);
    d->kind = DocKind::Diff;
    d->diffPath = path;
    d->diffStaged = staged;
    d->tip = path + (staged ? L" — 暂存区与 HEAD 的差异" : L" — 工作区与暂存区的差异");
    docs_.push_back(d);
    ActiveGroup()->ShowDoc(d, false, true);
  };
  if (!net) return unified(Git(top, args));
  auto plain = [top, args, unified] { GitAsync(top, args, unified); };
  DiffRead read = sbs ? GitSidesReader(path, staged) : nullptr;
  if (!read) return plain();
  OpenCompareSoon(title, old + (staged ? L" (HEAD)" : L" (暂存区)"),
                  name + (staged ? L" (暂存区)" : L" (工作区)"), (staged ? L"git:s:" : L"git:w:") + Lower(path), path,
                  false, true, read, [this, path, staged, from, reload](const DocPtr& d) {
                    d->diffFrom = from;
                    d->diffStaged = staged;
                    d->diffGit = true;
                    d->diffReload = reload(d);
                    d->diffReloadOff = [this, path, staged, w = std::weak_ptr<Doc>(d)]() -> DiffRead {
                      if (DocPtr d = w.lock()) NameGitDiff(d.get(), path, staged);
                      DiffRead r = GitSidesReader(path, staged);  // (a conflict now: the texts are kept)
                      return r ? r : [](string&, string&) { return false; };
                    };
                  }, plain);  // (not readable side by side: binary content)
}

DocPtr Workbench::OpenCompare(const wstring& title, const string& left, const string& right, const wstring& leftLabel,
                              const wstring& rightLabel, const wstring& key, const wstring& path, bool focus,
                              bool preview) {
  DocPtr doc;
  for (auto& d : docs_)
    if (d->kind == DocKind::Diff && d->sideBySide && d->diffKey == key) doc = d;
  if (!doc) {
    doc = MakeTextDoc(title, "", path.empty() ? PlainLang() : LangForPath(path), true);
    if (!doc->lang) doc->lang = PlainLang();
    doc->kind = DocKind::Diff;
    doc->sideBySide = true;
    doc->diffKey = key;
    docs_.push_back(doc);
  }
  doc->title = title;
  doc->tip = leftLabel + L" ↔ " + rightLabel;
  doc->diffPath = path;
  doc->diffLeft = left;
  doc->diffRight = right;
  doc->diffLeftLabel = leftLabel;
  doc->diffRightLabel = rightLabel;
  doc->diffVersion++;
  doc->diffLoading = false;
  doc->diffShownSeq = ++doc->diffReadSeq;  // (newer than any reading still in flight)
  ActiveGroup()->ShowDoc(doc, focus, preview);
  for (auto& g : groups_) g->DiffRefresh(doc.get());
  return doc;
}

// The texts the reading numbered `seq` got for d: shown unless a newer reading (or a replacement right here) is shown
// already. The first texts of a tab that said 正在读取… are always shown (even when both are empty).
void Workbench::ShowCompareRead(const DocPtr& d, string l, string r, uint64_t seq) {
  if (seq <= d->diffShownSeq) return;
  d->diffShownSeq = seq;
  bool first = std::exchange(d->diffLoading, false);
  if (!first && l == d->diffLeft && r == d->diffRight) return;
  d->diffLeft = std::move(l);
  d->diffRight = std::move(r);
  d->diffVersion++;
  for (auto& g : groups_) g->DiffRefresh(d.get());
}

// A comparison's reading on a worker (diffReloadOff): applied when done, if the tab is still open and nothing newer was
// shown meanwhile; asked for again meanwhile, read once more after it (never two of one tab in flight from here).
void Workbench::ReloadCompare(const DocPtr& d) {
  if (!d || d->kind != DocKind::Diff || !d->sideBySide) return;
  if (d->diffLoading || d->diffReads > 0) {  // (the first reading, or a reload, is in flight: once more after it)
    d->diffReadAgain = true;
    return;
  }
  DiffRead read = d->diffReloadOff ? d->diffReloadOff() : nullptr;
  if (!read) {  // right here (local files, an open buffer): as it always was
    string l, r;
    if (!d->diffReload || !d->diffReload(l, r)) return;
    ShowCompareRead(d, std::move(l), std::move(r), ++d->diffReadSeq);  // (also when unchanged: the newest word)
    return;
  }
  struct R {
    string l, r;
    bool ok = false;
  };
  auto res = std::make_shared<R>();
  uint64_t seq = ++d->diffReadSeq;
  d->diffReads++;
  std::weak_ptr<Doc> weak = d;
  RunSoon([res, read] { res->ok = read(res->l, res->r); }, [this, res, weak, seq] {
    DocPtr d = weak.lock();
    if (!d) return;
    d->diffReads--;
    if (std::find(docs_.begin(), docs_.end(), d) == docs_.end()) return;  // the tab was closed meanwhile
    if (res->ok) ShowCompareRead(d, std::move(res->l), std::move(res->r), seq);  // (else: the texts are kept)
    if (!d->diffReads && std::exchange(d->diffReadAgain, false)) ReloadCompare(d);
  }, kNoMemDone, 0);
}

DocPtr Workbench::OpenCompareSoon(const wstring& title, const wstring& leftLabel, const wstring& rightLabel,
                                  const wstring& key, const wstring& path, bool focus, bool preview, DiffRead read,
                                  std::function<void(const DocPtr&)> opened, std::function<void()> failed) {
  struct R {
    string l, r;
    bool ok = false;
  };
  auto res = std::make_shared<R>();
  auto tab = std::make_shared<std::weak_ptr<Doc>>();  // once late: the tab that waits for it
  auto seq = std::make_shared<uint64_t>(0);
  bool late = RunSoon([res, read] { res->ok = read(res->l, res->r); }, [this, res, tab, seq, failed, title] {
    DocPtr d = tab->lock();
    if (!d) return;  // (answered at once: below; or the tab is gone)
    d->diffReads--;
    if (std::find(docs_.begin(), docs_.end(), d) == docs_.end()) return;  // the tab was closed meanwhile
    if (res->ok) {
      ShowCompareRead(d, std::move(res->l), std::move(res->r), *seq);
      if (d->diffShownSeq == *seq) Notify(L"已读取: " + title);  // (replaces 正在读取…)
    } else if (*seq > d->diffShownSeq) {  // (opened again meanwhile: that one has the say)
      bool fresh = std::exchange(d->diffLoading, false);
      if (fresh) {  // nothing to show: the tab goes again
        d->diffReadAgain = false;
        for (auto& g : groups_)
          if (int i = g->IndexOf(d.get()); i >= 0) g->CloseTab(i, false);
        UpdateStatus();
      }
      if (failed) failed();
      if (fresh) return;
    }
    if (!d->diffReads && std::exchange(d->diffReadAgain, false)) ReloadCompare(d);
  }, kNoMemDone, netio::WaitMs(false));
  if (!late) {  // answered at once: as OpenCompare
    if (!res->ok) {
      if (failed) failed();
      return nullptr;
    }
    DocPtr d = OpenCompare(title, res->l, res->r, leftLabel, rightLabel, key, path, focus, preview);
    if (opened) opened(d);
    return d;
  }
  DocPtr d;
  for (auto& x : docs_)
    if (x->kind == DocKind::Diff && x->sideBySide && x->diffKey == key) d = x;
  if (!d) {  // a new tab: 正在读取… until the texts are there
    d = OpenCompare(title, "", "", leftLabel, rightLabel, key, path, focus, preview);
    d->diffLoading = true;
  } else {  // open already: shown with its texts, replaced once read
    d->title = title;
    d->tip = leftLabel + L" ↔ " + rightLabel;
    d->diffPath = path;
    d->diffLeftLabel = leftLabel;
    d->diffRightLabel = rightLabel;
    ActiveGroup()->ShowDoc(d, focus, preview);
  }
  *seq = ++d->diffReadSeq;
  d->diffReads++;
  *tab = d;
  if (opened) opened(d);
  for (auto& g : groups_) g->DiffRefresh(d.get());
  Notify(L"正在读取 " + title + L"（网络位置）…");
  return d;
}

void Workbench::RefreshCompares(const wstring* path) {
  g_comparesFromDisk = true;
  ScopeExit fromDisk([] { g_comparesFromDisk = false; });
  for (size_t i = 0; i < docs_.size(); i++) {
    DocPtr d = docs_[i];  // (a copy: a reading done at once may close nothing, but stays safe if it did)
    if (d->kind != DocKind::Diff || !d->sideBySide || (!d->diffReload && !d->diffReloadOff)) continue;
    if (path ? !(IEq(d->diffPath, *path) || IEq(d->diffLeftPath, *path)) : !d->diffGit) continue;
    ReloadCompare(d);
  }
  imgcmp::Refresh(path);
}

// Both sides of a git change as text. False when it cannot be shown side by side (binary content, merge
// conflict): the caller falls back to git's own diff text.
bool Workbench::GitSides(const wstring& path, bool staged, string& left, string& right) {
  left.clear();
  right.clear();
  DiffRead read = GitSidesReader(path, staged);
  return read && read(left, right);
}

Workbench::DiffRead Workbench::GitSidesReader(const wstring& path, bool staged) {
  auto st = git::RepoFor(path);
  if (!st->repo) return nullptr;
  bool untracked = false;
  for (auto& c : st->changes) {
    if (!IEq(c.path, path)) continue;
    if (c.Conflict()) return nullptr;
    if (c.x == L'?') untracked = true;
  }
  wstring top = st->top, rel = SlashPath(PathRel(path, top)), from = git::RenamedFrom(*st, path, staged);
  wstring old = from.empty() ? rel : SlashPath(PathRel(from, top));
  return [top, rel, old, path, staged, untracked](string& left, string& right) {
    left.clear();
    right.clear();
    netio::TestDelay(IsNetworkPath(path) ? path : top);
    // a path that does not exist in that tree (added / deleted file) reads as empty
    auto blob = [&](const wchar_t* rev, const wstring& name, string& out) {
      ProcResult r = Git(top, L"show " + QuoteArg(rev + (L":" + name)));
      return !r.ok() || DecodeText(r.out, out);
    };
    if (staged) return blob(L"HEAD", old, left) && blob(L"", rel, right);
    if (!untracked && !blob(L"", old, left)) return false;
    return ReadTextFile(path, right, true);
  };
}

DocPtr Workbench::CompareFiles(const wstring& leftPath, const wstring& rightPath, const wstring& leftLabel,
                               const wstring& rightLabel, const wstring& title) {
  wstring ln = PathName(leftPath), rn = PathName(rightPath);
  auto shown = [this](const wstring& p) {  // labels: relative inside the folder
    return p.empty() ? wstring(L"(空)") : root.empty() ? p : SlashPath(PathRel(p, root));
  };
  wstring t = !title.empty()                ? title
              : ln.empty() || rn.empty() ? ln + rn + L" (比较)"
              : IEq(ln, rn)              ? ln + L" (比较)"
                                         : ln + L" ↔ " + rn;
  if ((IsImagePath(leftPath) || IsImagePath(rightPath)) && (leftPath.empty() || imgcmp::Comparable(leftPath)) &&
      (rightPath.empty() || imgcmp::Comparable(rightPath)))
    return imgcmp::OpenFiles(leftPath, rightPath, leftLabel.empty() ? shown(leftPath) : leftLabel,
                             rightLabel.empty() ? shown(rightPath) : rightLabel, t);
  // both files (on a worker when one is on a network path); why it failed is said on the UI thread
  struct Why {
    wstring text;
    int level = 0;
  };
  auto why = std::make_shared<Why>();
  DiffRead read = [leftPath, rightPath, why](string& l, string& r) {
    for (const wstring* p : {&leftPath, &rightPath}) {
      if (p->empty()) continue;  // an empty side
      netio::TestDelay(*p);
      if (!IsFile(*p)) return why->text = L"文件不存在: " + *p, why->level = 2, false;
      if (!ReadTextFile(*p, p == &leftPath ? l : r))
        return why->text = L"无法比较，不是文本文件或文件过大: " + PathName(*p), why->level = 1, false;
    }
    return true;
  };
  auto reload = [leftPath, rightPath](string& a, string& b) {
    netio::TestDelay(IsNetworkPath(leftPath) ? leftPath : rightPath);
    return ReadTextFile(leftPath, a, true) && ReadTextFile(rightPath, b, true);
  };
  auto setUp = [leftPath, reload](const DocPtr& d) {
    d->diffLeftPath = leftPath;
    d->diffReload = reload;
    if (IsNetworkPath(leftPath) || IsNetworkPath(d->diffPath))  // (reloaded on a worker: the share may be slow)
      d->diffReloadOff = [reload]() -> DiffRead { return reload; };
  };
  wstring ll = leftLabel.empty() ? shown(leftPath) : leftLabel, rl = rightLabel.empty() ? shown(rightPath) : rightLabel;
  wstring key = L"files:" + Lower(leftPath) + L"|" + Lower(rightPath);
  if (IsNetworkPath(leftPath) || IsNetworkPath(rightPath))
    return OpenCompareSoon(t, ll, rl, key, rightPath, true, false, read, setUp,
                           [this, why] { Notify(why->text, why->level); });
  string l, r;
  if (!read(l, r)) {
    Notify(why->text, why->level);
    return nullptr;
  }
  DocPtr d = OpenCompare(t, l, r, ll, rl, key, rightPath);
  setUp(d);
  return d;
}

void Workbench::CompareWithClipboard() {
  Doc* d = ActiveDoc();
  EditorGroup* g = ActiveGroup();
  if (!d || !g || d->kind != DocKind::Text || !d->sdoc || d->binary) return Notify(L"请先打开一个文本文件。");
  wstring clip = GetClipboardText(hwnd);
  if (clip.empty()) return Notify(L"剪贴板里没有文本。", 1);
  wstring sel = g->SelectedText(), label = d->path.empty() ? d->title : root.empty() ? d->path : SlashPath(PathRel(d->path, root));
  int a = 0, b = 0;
  string left;
  if (!sel.empty() && g->SelectionLines(a, b)) {
    left = Narrow(sel);
    label += a == b ? Format(L" (选中内容，第 %d 行)", a) : Format(L" (选中内容，第 %d-%d 行)", a, b);
  } else {
    left = DocText(d);
  }
  const Lang* lang = d->lang;
  // the clipboard is the "new" side: what pasting it over the file or the selection would change
  DocPtr c = OpenCompare(d->title + L" ↔ 剪贴板", left, Narrow(clip), label, L"剪贴板",
                         L"clip:" + (d->path.empty() ? d->title : Lower(d->path)));
  if (lang) c->lang = lang;
  c->diffLeftPath = sel.empty() ? d->path : wstring();  // (the whole file: names in it can be looked up)
}

void Workbench::CompareWithSaved(Doc* which, bool conflict) {
  Doc* cur = which ? which : ActiveDoc();
  if (!cur || cur->kind != DocKind::Text || !cur->sdoc || cur->path.empty()) return Notify(L"请先打开一个已保存过的文本文件。");
  if (!cur->dirty && !conflict) return Notify(L"\"" + cur->title + L"\" 没有未保存的更改。");
  DocPtr d = FindDoc(cur->path);
  if (!d) return;
  wstring path = d->path, name = root.empty() ? path : SlashPath(PathRel(path, root));
  std::weak_ptr<Doc> weak = d;
  auto open = [this, conflict, path, name](const DocPtr& d, const string& l, const string& r) {
    return conflict ? OpenCompare(d->title + L" (磁盘上的版本 ↔ 编辑器)", l, r, name + L" (磁盘上的版本，已被其他程序修改)",
                                  name + L" (编辑器中的内容)", L"saved:" + Lower(path), path)
                    : OpenCompare(d->title + L" (已保存 ↔ 未保存)", l, r, name + L" (磁盘上已保存的内容)",
                                  name + L" (未保存的更改)", L"saved:" + Lower(path), path);
  };
  if (IsNetworkPath(path)) {  // the disk side read on a worker (SavedSide); the tab opens when it is there
    auto side = std::make_shared<SavedSide>();
    auto first = std::make_shared<SavedRead>();
    first->path = path;
    auto late = std::make_shared<bool>(false);
    *late = RunSoon([first] { first->Run(); }, [this, first, side, weak, path, open, late] {
      DocPtr d = weak.lock();
      if (!d || !d->sdoc || std::find(docs_.begin(), docs_.end(), d) == docs_.end() || !IEq(d->path, path)) return;
      if (!first->ok) return Notify(L"无法读取磁盘上的文件: " + path, 2);
      side->text = std::move(first->text);
      side->seen = d->mtime;
      // edits follow from the kept disk side; a change on disk (or a save) reads it again, on a worker
      auto load = [this, weak, side, path](string& l, string& r) {
        DocPtr doc = weak.lock();
        if (!doc || !doc->sdoc) return false;
        if (!side->reading && (g_comparesFromDisk || doc->mtime != side->seen)) {
          side->seen = doc->mtime;
          side->reading = true;
          auto again = std::make_shared<SavedRead>();
          again->path = path;
          RunSoon([again] { again->Run(); }, [this, again, side, weak] {
            side->reading = false;
            DocPtr doc = weak.lock();
            DocPtr c = side->compare.lock();
            if (!again->ok || !doc || !doc->sdoc || !c || std::find(docs_.begin(), docs_.end(), c) == docs_.end()) return;
            if (again->text == side->text) return;
            side->text = std::move(again->text);
            c->diffLeft = side->text;
            c->diffRight = DocText(doc.get());
            c->diffVersion++;
            for (auto& g : groups_) g->DiffRefresh(c.get());
          }, [side] {
            side->reading = false;
            side->seen = 0;  // (read again at the next look)
          }, 0);
        }
        r = DocText(doc.get());
        l = side->text;
        return true;
      };
      DocPtr c = open(d, side->text, DocText(d.get()));
      side->compare = c;
      c->diffReload = load;
      c->diffSource = d;
      c->diffSourceStamp = d->version * 2 + (d->dirty ? 1 : 0);
      SetTimer(hwnd, TIMER_COMPARE, 500, nullptr);
      if (*late) Notify(L"已读取磁盘上的版本: " + PathName(path));
    }, [] { TellNoMemory(L"无法比较"); }, netio::WaitMs(false));
    if (*late) Notify(L"正在读取磁盘上的版本（网络位置）: " + PathName(path) + L" …");
    return;
  }
  auto load = [weak, path](string& l, string& r) {
    DocPtr doc = weak.lock();
    if (!doc || !doc->sdoc) return false;
    r = DocText(doc.get());
    return ReadTextFile(path, l, true);
  };
  string l, r;
  if (!load(l, r)) return Notify(L"无法读取磁盘上的文件: " + path, 2);
  DocPtr c = open(d, l, r);
  c->diffReload = load;
  c->diffSource = d;
  c->diffSourceStamp = d->version * 2 + (d->dirty ? 1 : 0);
  SetTimer(hwnd, TIMER_COMPARE, 500, nullptr);
}

void Workbench::WatchBufferCompares() { SetTimer(hwnd, TIMER_COMPARE, 500, nullptr); }

void Workbench::RefreshBufferCompares() {
  bool any = false;
  for (auto& d : docs_) {
    if (d->kind != DocKind::Diff || !d->sideBySide || !d->diffReload) continue;
    DocPtr src = d->diffSource.lock();
    if (!src) continue;
    any = true;
    uint64_t stamp = src->version * 2 + (src->dirty ? 1 : 0);
    if (stamp == d->diffSourceStamp) continue;
    d->diffSourceStamp = stamp;
    ReloadCompare(d);  // (the buffer's side: right here)
  }
  if (!any) KillTimer(hwnd, TIMER_COMPARE);
}

// ---------------------------------------------------------------- the active file in git history
namespace {
struct FileRev {
  wstring hash, abbrev, date, author, subject;
  wstring name, orig;  // the file's path in that commit (repo-relative, '/'); the old path when the commit renamed it
};

// `git log --follow --name-status` of one file, format "\x01%H\t%h\t%ad\t%an\t%s", into revisions (newest first).
std::vector<FileRev> ParseFileLog(const string& out) {
  std::vector<FileRev> revs;
  for (auto& chunk : Split(Widen(out), L'\x01')) {
    auto lines = Split(chunk, L'\n');
    if (lines.empty()) continue;
    auto f = Split(lines[0], L'\t');
    if (f.size() < 5 || f[0].empty()) continue;
    FileRev v;
    v.hash = f[0], v.abbrev = f[1], v.date = f[2], v.author = f[3], v.subject = f[4];
    for (size_t i = 5; i < f.size(); i++) v.subject += L" " + f[i];
    for (size_t i = 1; i < lines.size(); i++) {
      auto st = Split(Trim(lines[i]), L'\t');  // "M\tpath" or "R100\told\tnew"
      if (st.size() < 2 || st[0].empty()) continue;
      v.name = st.back();
      if ((st[0][0] == L'R' || st[0][0] == L'C') && st.size() >= 3) v.orig = st[1];
      break;
    }
    if (!v.name.empty()) revs.push_back(std::move(v));
  }
  return revs;
}

const wchar_t* kFileLogArgs =
    L"log -n 300 --follow --name-status --date=format:\"%Y-%m-%d %H:%M\" --pretty=format:%x01%H%x09%h%x09%ad%x09%an%x09%s -- ";
}  // namespace

// What one commit did to the file: the version before it (first parent; the old name for a rename) against
// the version in it, side by side — or git's unified diff when side-by-side comparison is switched off.
static void OpenFileCommitDiff(const wstring& top, const FileRev& v, const wstring& file) {
  wstring title = git::RenameTitle(v.orig, v.name) + L" @ " + v.abbrev;
  wstring tip = v.name + L" — " + v.abbrev + L" " + v.subject;
  wstring args = L"show --diff-merges=first-parent --format= -M " + v.hash + L" -- " + QuoteArg(v.name);
  if (!v.orig.empty()) args += L" " + QuoteArg(v.orig);
  auto unified = [top, args, title, tip] {
    GitAsync(top, args, [title, tip](ProcResult s) {
      if (TellNoMemory(s, L"无法读取差异")) return;
      if (s.out.empty()) g_wb->Notify(L"此文件在该提交中没有可显示的差异。", 1);
      else g_wb->OpenVirtual(title, s.out, L"diff", tip);
    });
  };
  if (imgcmp::OpenCommitFile(top, v.hash, v.abbrev, v.name, v.orig, true)) return;
  if (!settings::GetBool(L"diff", L"sideBySide", true)) return unified();
  wstring before = v.orig.empty() ? v.name : v.orig, after = v.name, hash = v.hash, abbrev = v.abbrev;
  GitAsync(top, L"show " + QuoteArg(hash + L"^:" + before), [=](ProcResult a) {
    GitAsync(top, L"show " + QuoteArg(hash + L":" + after), [=](ProcResult b) {
      if (TellNoMemory(a, L"无法读取差异") || TellNoMemory(b, L"无法读取差异")) return;
      // a side that does not exist (the commit added or deleted the file, or is the root commit) reads as empty
      string l, r;
      if ((!a.ok() && !b.ok()) || (a.ok() && !DecodeText(a.out, l)) || (b.ok() && !DecodeText(b.out, r))) return unified();
      g_wb->OpenCompare(title, l, r, before + L" (" + abbrev + L" 之前)", after + L" (" + abbrev + L")",
                        L"commit:" + hash + L":" + after, file, true, true);
    });
  });
}

void OpenFileCommitChanges(const wstring& top, const wstring& hash, const wstring& subject, const wstring& name,
                           const wstring& orig, const wstring& file) {
  FileRev v;
  v.hash = hash;
  v.abbrev = hash.substr(0, 7);
  v.subject = subject;
  v.name = name;
  if (orig != name) v.orig = orig;
  OpenFileCommitDiff(top, v, file);
}

// The active file as it was at `rev` (`name`: its path there) against what is in the editor now; the right side
// follows further edits like "compare with saved".
void Workbench::CompareWithRevisionOf(const wstring& path, const wstring& top, const wstring& rev,
                                      std::vector<wstring> names, const wstring& label) {
  if (names.empty()) return Notify(L"\"" + label + L"\" 中没有这个文件。", 1);
  wstring name = names[0];
  names.erase(names.begin());
  GitAsync(top, L"show " + QuoteArg(rev + L":" + name), [this, path, top, rev, name, names, label](ProcResult r) {
    if (TellNoMemory(r, L"无法读取该版本")) return;
    // not there under this name: the file may have been renamed since — try the names it had before
    if (!r.ok()) return CompareWithRevisionOf(path, top, rev, names, label);
    if (IsImagePath(path)) {
      imgcmp::Spec s;
      s.title = git::RenameTitle(PathJoin(top, name), path) + L" (" + label + L" ↔ 当前)";
      s.leftLabel = name + L" (" + label + L")", s.rightLabel = (root.empty() ? path : SlashPath(PathRel(path, root))) + L" (当前)";
      s.key = L"img:rev:" + rev + L":" + Lower(path);
      s.watch.assign(1, path);
      s.left = imgcmp::GitReader(top, rev + L":" + name), s.right = imgcmp::FileReader(path);
      s.focus = true, s.preview = false;
      return void(imgcmp::Open(std::move(s)));
    }
    string left;
    if (!DecodeText(r.out, left)) return Notify(L"该版本中的文件不是文本文件，无法比较。", 1);
    DocPtr d = FindDoc(path);
    std::weak_ptr<Doc> weak = d;
    // the open buffer when there is one (also its unsaved edits), else the file on disk
    auto load = [weak, path, left](string& l, string& rt) {
      l = left;
      DocPtr doc = weak.lock();
      if (doc && doc->sdoc) return rt = DocText(doc.get()), true;
      return ReadTextFile(path, rt, true);
    };
    // the file on disk (not open) on a network path: read on a worker
    std::function<DiffRead()> off;
    if (IsNetworkPath(path))
      off = [weak, path, left]() -> DiffRead {
        DocPtr doc = weak.lock();
        if (doc && doc->sdoc) return nullptr;  // (the buffer: right here)
        return [path, left](string& l, string& rt) {
          l = left;
          netio::TestDelay(path);
          return ReadTextFile(path, rt, true);
        };
      };
    wstring shown = root.empty() ? path : SlashPath(PathRel(path, root));
    wstring title = git::RenameTitle(PathJoin(top, name), path) + L" (" + label + L" ↔ 当前)", ll = name + L" (" + label + L")",
            rl = shown + (d && d->dirty ? L" (编辑器中的内容)" : L" (当前)"), key = L"rev:" + rev + L":" + Lower(path);
    auto setUp = [this, d, load, off](const DocPtr& c) {
      c->diffReload = load;
      c->diffReloadOff = off;
      if (d) {
        c->diffSource = d;
        c->diffSourceStamp = d->version * 2 + (d->dirty ? 1 : 0);
        SetTimer(hwnd, TIMER_COMPARE, 500, nullptr);
      }
    };
    if (DiffRead read = off ? off() : nullptr) {
      OpenCompareSoon(title, ll, rl, key, path, true, false, read, setUp, [this, path] { Notify(L"无法读取文件: " + path, 2); });
      return;
    }
    string l, rt;
    if (!load(l, rt)) return Notify(L"无法读取文件: " + path, 2);
    setUp(OpenCompare(title, l, rt, ll, rl, key, path));
  });
}

// compare = false: the commits that touched the active file; Enter shows what the commit changed in it.
// compare = true: branches, tags and those commits; Enter compares that version with the file as it is now.
void Workbench::FileHistory(bool compare) {
  Doc* d = ActiveDoc();
  if (!d || d->path.empty() || (IsNetworkPath(d->path) ? d->deleted : !IsFile(d->path))) return Notify(L"请先打开一个已保存的文件。", 1);
  auto st = git::RepoFor(d->path);
  if (!st->repo) return Notify(L"此文件不在 Git 仓库中。", 1);
  wstring top = st->top, path = d->path, rel = SlashPath(PathRel(path, top));
  GitAsync(top, kFileLogArgs + QuoteArg(rel), [this, top, path, rel, compare](ProcResult log) {
    if (TellNoMemory(log, L"无法读取文件历史")) return;
    std::vector<FileRev> revs = ParseFileLog(log.out);
    auto commits = [this, top, path, compare](const std::vector<FileRev>& revs, std::vector<PickItem>& items, bool sep) {
      for (auto& v : revs) {
        PickItem it;
        it.icon = ic::GitCommit;
        it.label = v.subject;
        it.desc = v.abbrev;
        it.detail = v.author + L" · " + v.date;
        it.separatorAbove = sep;
        sep = false;
        if (compare) it.accept = [this, top, path, v] { CompareWithRevisionOf(path, top, v.hash, {v.name}, v.abbrev); };
        else it.accept = [top, path, v] { OpenFileCommitDiff(top, v, path); };
        items.push_back(std::move(it));
      }
    };
    if (!compare) {
      std::vector<PickItem> items;
      commits(revs, items, false);
      if (items.empty()) return Notify(L"此文件没有提交历史。", 1);
      return quick->OpenList(L"文件历史: " + rel + L"（回车查看该提交对此文件的更改）", std::move(items));
    }
    const wchar_t* refs = L"for-each-ref --count=200 --sort=-committerdate "
                          L"--format=%(refname)%09%(committerdate:relative)%09%(subject) refs/heads refs/remotes refs/tags";
    GitAsync(top, refs, [this, top, path, rel, revs, commits](ProcResult r) {
      if (TellNoMemory(r, L"无法读取分支和标签")) return;
      std::vector<PickItem> items;
      // the file's path now, then every other path it had in its history (a branch or tag may predate a rename)
      std::vector<wstring> names{rel};
      for (auto& v : revs)
        for (auto* n : {&v.name, &v.orig})
          if (!n->empty() && std::find(names.begin(), names.end(), *n) == names.end()) names.push_back(*n);
      auto ref = [this, &top, &path, &names, &items](const wstring& rev, const wstring& label, const wstring& desc, const wstring& detail) {
        PickItem it;
        it.icon = ic::Branch;
        it.label = label;
        it.desc = desc;
        it.detail = detail;
        it.accept = [this, top, path, names, rev, label] { CompareWithRevisionOf(path, top, rev, names, label); };
        items.push_back(std::move(it));
      };
      if (!revs.empty()) ref(L"HEAD", L"HEAD", L"上次提交", L"");
      for (auto& line : Split(Widen(r.out), L'\n')) {
        auto f = Split(line, L'\t');
        if (f.size() < 2 || f[0].empty() || (f[0].size() > 5 && f[0].compare(f[0].size() - 5, 5, L"/HEAD") == 0)) continue;
        wstring name = f[0], kind = L"分支";
        if (IStarts(name, L"refs/heads/")) name = name.substr(11);
        else if (IStarts(name, L"refs/remotes/")) name = name.substr(13), kind = L"远程分支";
        else if (IStarts(name, L"refs/tags/")) name = name.substr(10), kind = L"标签";
        ref(f[0], name, kind + (f.size() > 2 && !f[2].empty() ? L" · " + f[2] : L""), f[1]);
      }
      commits(revs, items, !items.empty());
      if (items.empty()) return Notify(L"仓库里还没有可比较的版本。", 1);
      quick->OpenList(L"与哪个版本比较: " + rel, std::move(items));
    });
  });
}

void Workbench::CompareWithFile() {
  Doc* d = ActiveDoc();
  if (!d || d->path.empty() || (IsNetworkPath(d->path) ? d->deleted : !IsFile(d->path))) return Notify(L"请先打开一个文件。");
  wstring left = d->path;
  bool unsaved = d->dirty;
  auto index = fileindex::Get();
  if (root.empty() || !index || index->empty()) {
    wchar_t buf[MAX_PATH * 4] = L"";
    OPENFILENAMEW of{sizeof of};
    of.hwndOwner = hwnd;
    of.lpstrFile = buf;
    of.nMaxFile = (DWORD)std::size(buf);
    of.lpstrTitle = L"选择要与之比较的文件";
    of.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&of)) CompareFiles(left, buf);
    return;
  }
  std::vector<PickItem> items;
  items.reserve(index->size());
  for (auto& rel : *index) {
    wstring full = root + L"\\" + rel;
    if (IEq(full, left)) continue;
    PickItem it;
    it.label = PathName(rel);
    it.desc = PathParent(rel);
    it.accept = [this, left, full, unsaved] {
      CompareFiles(left, full);
      if (unsaved) Notify(L"比较的是磁盘上的内容，\"" + PathName(left) + L"\" 未保存的更改不包含在内。", 1);
    };
    items.push_back(std::move(it));
  }
  quick->OpenList(L"将 " + PathName(left) + L" 与...比较（输入文件名）", std::move(items));
}

void Workbench::CopyAsMarkdown() {
  Doc* d = ActiveDoc();
  EditorGroup* g = ActiveGroup();
  if (!d || !g || (d->kind != DocKind::Text && d->kind != DocKind::Diff) || !d->sdoc || d->binary || d->sideBySide)
    return Notify(L"请先打开一个文本文件。");
  wstring sel = g->SelectedText();
  int a = 0, b = 0;
  bool part = !sel.empty() && g->SelectionLines(a, b);
  string body = part ? Narrow(sel) : DocText(d);
  if (body.size() > (4u << 20)) return Notify(L"内容超过 4 MB，不适合粘贴到对话里。", 1);
  // one line ending throughout, no blank tail; the fence is longer than any backtick run inside (shared with the
  // file tree's "复制内容为 Markdown")
  string text = ctx::NormalizeText(body);
  if (text.empty()) return Notify(L"没有可复制的内容。");
  int lines = 1 + (int)std::count(text.begin(), text.end(), '\n');
  string header;
  if (!d->path.empty()) {
    header = Narrow(SlashPath(!root.empty() && PathUnder(d->path, root) ? PathRel(d->path, root) : d->path));
    if (part) header += a == b ? Narrow(Format(L":%d", a)) : Narrow(Format(L":%d-%d", a, b));
  }
  string lang = d->kind == DocKind::Diff ? "diff" : (d->lang && d->lang != PlainLang() ? Narrow(d->lang->id) : "");
  SetClipboardText(hwnd, ctx::ClipboardText(ctx::CodeBlock(header, lang, text)));
  Notify(Format(L"已复制 %d 行为 Markdown 代码块，可直接粘贴到对话中。", lines));
}

void Workbench::OpenReviewDiff(const wstring& path) {
  if (reviewView->OpenWithoutDiff(path)) return;  // (binary, too large)
  string base, cur;
  bool sbs = settings::GetBool(L"diff", L"sideBySide", true);
  wstring name = SlashPath(!root.empty() && PathUnder(path, root) ? PathRel(path, root) : path);
  const uint64_t cp = review::Compared();  // (the tab stays with the checkpoint it was opened for)
  wstring title = PathName(path) + L" (审阅)", ll = name + L" (" + review::Label() + L")", rl = name + L" (当前)",
          key = L"review:" + (cp ? std::to_wstring(cp) + L":" : L"") + Lower(path);
  if (IsNetworkPath(path)) {  // the current side read on a worker (the share may be slow)
    // git-like text when it cannot be shown side by side; the file itself when there is no base
    auto unified = [this, path] {
      struct R {
        string text;
        bool ok = false, exists = false;
      };
      auto r = std::make_shared<R>();
      auto diffText = review::DiffTextReader(path);
      auto late = std::make_shared<bool>(false);
      *late = RunSoon([r, path, diffText] {
        netio::TestDelay(path);
        r->ok = diffText && diffText(r->text);
        if (!r->ok) r->exists = IsFile(path);
      }, [this, r, path, late] {
        if (r->ok) return OpenReviewText(path, r->text);
        if (r->exists) OpenFile(path, -1, -1, -1, false);
        else Notify(L"没有可显示的差异: " + PathName(path), 1);
      }, [] { TellNoMemory(L"无法显示差异"); }, netio::WaitMs(false));
      if (*late) Notify(L"正在读取 " + PathName(path) + L"（网络位置）…");
    };
    auto sides = sbs ? review::SidesReader(path) : nullptr;
    if (!sides) return unified();
    auto read = [sides, path](string& l, string& r) {
      netio::TestDelay(path);
      return sides(l, r);
    };
    OpenCompareSoon(title, ll, rl, key, path, false, true, read, [path, cp](const DocPtr& d) {
      d->diffReview = true;
      d->diffReload = [path, cp](string& l, string& r) { return review::Sides(path, l, r, cp); };
      d->diffReloadOff = [path, cp]() -> DiffRead {
        auto s = review::SidesReader(path, cp);
        if (!s) return [](string&, string&) { return false; };
        return [s, path](string& l, string& r) {
          netio::TestDelay(path);
          return s(l, r);
        };
      };
    }, unified);
    return;
  }
  if (sbs && review::Sides(path, base, cur)) {
    DocPtr d = OpenCompare(title, base, cur, ll, rl, key, path, false, true);
    d->diffReview = true;
    d->diffReload = [path, cp](string& l, string& r) { return review::Sides(path, l, r, cp); };
    return;
  }
  string text;
  if (!review::DiffText(path, text)) {
    if (IsFile(path)) OpenFile(path, -1, -1, -1, false);
    else Notify(L"没有可显示的差异: " + PathName(path), 1);
    return;
  }
  OpenReviewText(path, text);
}

// The changes since the review checkpoint as unified diff text (side by side switched off, or binary content)
void Workbench::OpenReviewText(const wstring& path, const string& text) {
  for (auto& d : docs_) {
    if (d->kind == DocKind::Diff && !d->sideBySide && d->diffReview && IEq(d->diffPath, path)) {
      ReplaceDocText(d.get(), text, true);
      ActiveGroup()->ShowDoc(d, false, true);
      return;
    }
  }
  DocPtr d = MakeTextDoc(PathName(path) + L" (审阅)", text, LangById(L"diff"), true);
  d->kind = DocKind::Diff;
  d->diffPath = path;
  d->diffReview = true;
  d->tip = path + L" — 自检查点以来的更改";
  docs_.push_back(d);
  ActiveGroup()->ShowDoc(d, false, true);
}

void Workbench::OnReviewChanged() {
  reviewView->Update();
  activity->reviewBadge = (int)review::Pending().size();
  activity->Invalidate();
  // keep open review diffs current while the files keep changing
  for (auto& d : docs_) {
    if (d->kind != DocKind::Diff || !d->diffReview || d->sideBySide) continue;
    string text;
    if (review::DiffText(d->diffPath, text)) ReplaceDocText(d.get(), text, true);
  }
}

void Workbench::SeedReview() {
  if (reviewSeeded_ || !gitKnown_ || root.empty() || !review::Enabled()) return;
  auto index = fileindex::Get();
  if (!index || fileindex::Building()) return;
  reviewSeeded_ = true;
  // uncommitted files: a later change is compared with what is on disk now, not with the commit
  std::vector<wstring> dirty;
  for (auto& st : git::Repos())
    for (auto& c : st->changes)
      if (c.x != L'!' && dirty.size() < 2000) dirty.push_back(c.path);
  review::Seed(dirty);
  // files outside any repository have nothing else to be compared with: snapshot small folders entirely
  std::vector<wstring> loose;
  size_t limit = (size_t)std::clamp(settings::GetInt(L"review", L"snapshotFiles", 3000), 0, 50000);
  for (auto& rel : *index) {
    wstring p = PathJoin(root, rel);
    if (git::RepoFor(p)->repo) continue;
    if (loose.size() >= limit) {
      loose.clear();  // too large to snapshot: changes are still listed, without a diff
      break;
    }
    loose.push_back(std::move(p));
  }
  review::Seed(loose, 256 * 1024);
}

void Workbench::ReconcileReview() {
  uint64_t now;
  {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    now = (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000;
  }
  std::vector<wstring> clean;
  for (auto& e : review::Pending()) {
    if (e.time + 3000 > now) continue;  // the git state may be older than the change
    auto st = git::RepoFor(e.path);
    if (!st->repo) continue;
    bool changed = false, listed = false;  // listed: git names this very file (not just an untracked folder above it)
    for (auto& c : st->changes) {
      if (PathUnder(e.path, c.path) || (!c.orig.empty() && IEq(e.path, c.orig))) changed = true;
      if (IEq(e.path, c.path) && c.x != L'?') listed = true;
    }
    wstring key = Lower(e.path);
    if (listed) reviewSeenDirty_.insert(key);
    if (changed) continue;
    // Git has nothing to say about it any more: the change was committed or undone, so it is settled. Except a
    // file that is gone and was never part of the repository (an untracked file somebody deleted): git never
    // listed its deletion, and dropping it here would take away the only way to get it back.
    if (IsFile(e.path) || e.committed || reviewSeenDirty_.count(key)) clean.push_back(e.path);
  }
  if (review::Pending().empty()) reviewSeenDirty_.clear();
  for (auto& p : clean) {
    reviewSeenDirty_.erase(Lower(p));
    review::Accept(p);
  }
}

void Workbench::OpenPreview(DocPtr src, bool beside) {
  if (!src) return;
  if (beside) return preview::OpenBeside(src);
  DocPtr pv;
  for (auto& d : docs_)
    if (d->kind == DocKind::Preview && !d->csvTable && !preview::IsSide(d.get()) && d->source.lock() == src) pv = d;
  if (!pv) {
    pv = std::make_shared<Doc>();
    pv->kind = DocKind::Preview;
    pv->source = src;
    pv->svgPreview = IsSvgDoc(src.get());
    preview::SetNames(pv.get(), src.get());
    pv->readOnly = true;
    pv->lang = src->lang;
    docs_.push_back(pv);
  }
  EditorGroup* srcGroup = ActiveGroup();
  if (srcGroup) {
    if (auto c = srcGroup->GetCursor(); c.valid) pv->previewScrollLine = (int)c.line - 1;
  }
  if (srcGroup) srcGroup->ShowDoc(pv, false);
}

void Workbench::OpenVirtual(const wstring& title, const string& utf8, const wchar_t* langId, const wstring& tip) {
  DocPtr d = MakeTextDoc(title, utf8, langId ? LangById(langId) : PlainLang(), true);
  if (!d->lang) d->lang = PlainLang();
  d->tip = tip.empty() ? title : tip;
  docs_.push_back(d);
  ActiveGroup()->ShowDoc(d, true);
}

bool Workbench::SaveAll() {
  bool ok = true;
  std::vector<DocPtr> list = docs_;
  for (auto& d : list)
    if (d->dirty && (d->kind == DocKind::Text || d->kind == DocKind::Huge || d->kind == DocKind::Hex))
      ok &= ActiveGroup()->Save(d.get(), false);
  return ok;
}

// Closing the window or the folder while files are being copied, moved, deleted or rewritten would cut the
// operation off half-way (the worker threads die with the process), so it has to finish first.
bool Workbench::BackgroundWorkBlocks(const wchar_t* what) {
  const wchar_t* running = explorer->Busy() ? L"文件操作（复制 / 移动 / 删除）" : search->Replacing() ? search->RenamePreview(false) ? L"跨文件重命名" : L"跨文件替换"
                         : folderCmp->Copying() ? L"文件夹比较的复制" : reviewView->Reverting() ? L"变更审阅的还原" : nullptr;
  if (!running) return false;
  Ask(wstring(running) + L"仍在进行，请等它完成后再" + what + L"。", MB_OK | MB_ICONINFORMATION);
  return true;
}

bool Workbench::ConfirmClose(std::vector<Doc*> docs) {
  autosave::BeforeClose(docs);  // (auto-save on: what it may write is saved instead of asked about)
  // saves of these files to a network path still being written: how they end decides what is left to ask about
  if (!netio::WaitSaves(&docs)) return false;
  std::vector<Doc*> dirty;
  for (Doc* d : docs)
    if (d->dirty) dirty.push_back(d);
  if (dirty.empty()) return true;
  wstring q;
  if (dirty.size() == 1) q = L"是否要保存对 \"" + dirty[0]->title + L"\" 的更改？";
  else {
    q = Format(L"是否要保存对以下 %d 个文件的更改？\n", (int)dirty.size());
    for (size_t i = 0; i < dirty.size() && i < 10; i++) q += L"\n" + dirty[i]->title;
    if (dirty.size() > 10) q += L"\n...";
  }
  q += L"\n\n如果不保存，你的更改将丢失。";
  // (what auto-save held back: the file changed on disk, and saving now overwrites that version)
  int changed = 0;
  for (Doc* d : dirty) {
    if (d->diskConflict) changed++;  // (a file on a network path is not looked at here: the share may not answer)
    else if (uint64_t t = d->path.empty() || IsNetworkPath(d->path) ? 0 : FileTime(d->path); t && d->DiskDiffers(t)) changed++;
  }
  if (changed)
    q += dirty.size() == 1 ? wstring(L"\n\n注意: 此文件已被其他程序修改，保存会覆盖磁盘上的那个版本。")
                           : Format(L"\n\n注意: 其中 %d 个文件已被其他程序修改，保存会覆盖磁盘上的那些版本。", changed);
  int r = Ask(q, MB_YESNOCANCEL | MB_ICONWARNING);
  if (r == IDCANCEL) return false;
  if (r == IDYES) {
    std::vector<Doc*> net;  // being written to a network path: closed only once written
    for (Doc* d : dirty) {
      if (!ActiveGroup()->Save(d, false)) return false;
      if (netio::Saving(d)) net.push_back(d), netio::RecordHistory(d);  // (local history: once it is written)
      else if (!d->path.empty()) lhist::Saved(d->path);  // (the window may close before the watcher reports it)
    }
    if (!net.empty() && !netio::WaitSaves(&net)) return false;
    for (Doc* d : net)
      if (d->dirty) return false;  // not written (said in the status bar): the edits stay
  }
  return true;
}

void Workbench::DocChanged(Doc* d) {
  for (auto& g : groups_)
    if (g->IndexOf(d) >= 0) g->Invalidate();
  UpdateTitle();
  UpdateStatus();
}

void Workbench::ReloadIfChanged(Doc* d, bool force, const uint64_t* knownTime, const uint64_t* knownSize) {
  if (!d || d->path.empty() || d->loading) return;
  if (d->kind != DocKind::Text && d->kind != DocKind::Huge && d->kind != DocKind::Image && d->kind != DocKind::Hex && d->kind != DocKind::Pdf) return;
  if (netio::Saving(d)) {  // our own write of it is in flight: looked at once that has ended
    netio::Recheck(d);
    return;
  }
  if (!knownTime && IsNetworkPath(d->path)) {  // (a share can take long to answer: looked at on a worker)
    auto st = std::make_shared<std::pair<uint64_t, uint64_t>>();
    wstring path = d->path;
    std::weak_ptr<Doc> wd = Share(d);
    RunSoon([st, path] {
      netio::TestDelay(path);
      st->first = FileTime(path);
      st->second = st->first ? FileSize(path) : 0;
    }, [this, st, wd, path, force] {
      DocPtr p = wd.lock();
      if (p && std::find(docs_.begin(), docs_.end(), p) != docs_.end() && IEq(p->path, path))
        ReloadIfChanged(p.get(), force, &st->first, &st->second);
    }, kNoMemQuiet, 100);
    return;
  }
  auto diskSize = [&] { return knownSize ? *knownSize : FileSize(d->path); };
  uint64_t t = knownTime ? *knownTime : FileTime(d->path);
  if (t == 0) {
    if (!d->deleted) {
      d->deleted = true;
      DocChanged(d);
    }
    return;
  }
  if (d->deleted) {
    d->deleted = false;
    DocChanged(d);
  }
  if (!(knownSize ? d->DiskDiffers(t, *knownSize) : d->DiskDiffers(t)) && !force) return;
  if (!force && logview::DiskChanged(d)) return;  // a followed log: read in the background (appends only)
  if (d->diskAsking) {  // one question per document: this change is looked at once the open one is answered
    d->diskRecheck = true;
    return;
  }
  if (d->kind == DocKind::Image) {
    d->mtime = t;
    d->size = diskSize();
    for (auto& g : groups_)
      if (g->img->Current() == d) g->img->Reload();
    return;
  }
  if (d->kind == DocKind::Pdf) {  // read again where it is shown, once for all views (the place stays), else when it is next
    d->mtime = t;
    d->size = diskSize();
    for (auto& g : groups_)
      if (g->pdf->Current() == d) return g->pdf->Reload();
    d->pdf.reset();
    return;
  }
  if (d->kind == DocKind::Hex) {  // re-read where it is shown (the scroll position stays)
    if (d->dirty && !d->diskConflict) {  // bytes typed over stay; Ctrl+S asks before overwriting this version
      d->diskConflict = true;
      Notify(L"“" + d->title + L"” 已被其他程序修改。你修改的字节仍保留，保存时会先询问是否覆盖。", 1);
    }
    d->mtime = t;
    d->size = diskSize();
    for (auto& g : groups_)
      if (g->hex->Current() == d) g->hex->Reload();
    DocChanged(d);
    return;
  }
  if (d->kind == DocKind::Huge) {
    if (!d->huge->Saving()) {
      d->mtime = t;
      Notify(L"\"" + d->title + L"\" 已在磁盘上更改。大文件不会自动重新加载，请关闭后重新打开。", 1);
    }
    return;
  }
  if (d->dirty) {
    d->mtime = t;  // ask once per external change
    d->size = diskSize();
    d->diskConflict = true;  // auto-save never overwrites it (also while asking); cleared by a reload or Ctrl+S
    UpdateStatus();
    DocPtr keep = Share(d);  // (the dialog's message loop may close the tab)
    d->diskAsking = true;
    d->diskRecheck = false;
    bool reload = Ask(L"\"" + d->title + L"\" 已在磁盘上更改，但编辑器中有未保存的更改。\n\n是否重新加载并放弃你的更改？",
                      MB_YESNO | MB_ICONWARNING) == IDYES;
    d->diskAsking = false;
    if (!keep || std::find(docs_.begin(), docs_.end(), keep) == docs_.end()) return;
    if (!reload) {
      // changed again while asking: asked again about that version (the answer was about the earlier one)
      if (std::exchange(d->diskRecheck, false)) ReloadIfChanged(d);
      return;
    }
    d->diskRecheck = false;  // (the reload reads the latest version)
  }
  ActiveGroup()->Reload(d);
}

void Workbench::CheckFilesOnDisk() {
  std::vector<DocPtr> list = docs_;
  struct Item {
    std::weak_ptr<Doc> doc;
    wstring path;
    uint64_t time = 0, size = 0;
  };
  auto remote = std::make_shared<std::vector<Item>>();
  for (auto& d : list) {
    if (!d->path.empty() && IsNetworkPath(d->path)) {
      if (!diskCheckBusy_) remote->push_back({d, d->path});
      continue;
    }
    ReloadIfChanged(d.get());
  }
  if (diskCheckBusy_) {  // (a look at them still running: once more when it is done)
    diskCheckAgain_ = true;
    return;
  }
  if (remote->empty()) return;
  diskCheckBusy_ = true;
  RunSoon([remote] {
    for (auto& it : *remote) {
      netio::TestDelay(it.path);
      it.time = FileTime(it.path);
      it.size = it.time ? FileSize(it.path) : 0;
    }
  }, [this, remote] {
    diskCheckBusy_ = false;
    for (auto& it : *remote) {
      DocPtr d = it.doc.lock();
      if (d && std::find(docs_.begin(), docs_.end(), d) != docs_.end() && IEq(d->path, it.path)) ReloadIfChanged(d.get(), false, &it.time, &it.size);
    }
    if (std::exchange(diskCheckAgain_, false)) CheckFilesOnDisk();
  }, [this] { diskCheckBusy_ = diskCheckAgain_ = false; }, 100);
}

// ---------------------------------------------------------------- code navigation
bool Workbench::CurrentNav(NavPos& p) const {
  EditorGroup* g = ActiveGroup();
  Doc* d = g ? g->Current() : nullptr;
  if (d && g->DiffActive()) {
    p.doc = Share(d);
    return g->diff->CaretPlace(p.side, p.line, p.col);
  }
  if (d && g->PdfActive() && g->pdf->Ready()) {
    p.doc = Share(d);
    p.path = d->path;
    const auto at = g->pdf->GetSpot();
    p.line = at.page + 1;
    p.col = std::max(1, (int)at.y + 1);
    return true;
  }
  if (!d || (d->kind != DocKind::Text && d->kind != DocKind::Huge)) return false;
  auto c = g->GetCursor();
  if (!c.valid) return false;
  p.doc = Share(d);
  p.path = d->path;
  p.line = (int)c.line;
  p.col = (int)c.col;
  return true;
}

void Workbench::PushNav() {
  NavPos p;
  if (!CurrentNav(p)) return;
  if (!navBack_.empty()) {
    auto& b = navBack_.back();
    if (b.doc.lock() == p.doc.lock() && b.line == p.line && b.side == p.side) navBack_.pop_back();
  }
  navBack_.push_back(std::move(p));
  if (navBack_.size() > 100) navBack_.erase(navBack_.begin());
  navFwd_.clear();
}

void Workbench::OpenNav(const NavPos& p) {
  DocPtr d = p.doc.lock();
  if (d && std::find(docs_.begin(), docs_.end(), d) != docs_.end()) {
    EditorGroup* g = ActiveGroup();
    g->ShowDoc(d, true);
    if (p.side >= 0) return g->DiffActive() ? g->diff->GoToPlace(p.side, p.line, p.col, 0) : (void)0;
    if (d->kind == DocKind::Pdf && g->PdfActive()) {  // (as it was: page, points down it)
      pdf::Spot s = g->pdf->GetSpot();
      s.page = p.line - 1, s.y = (float)(p.col - 1);
      return g->pdf->SetSpot(s);
    }
    g->GotoLine(p.line, -1, 0, true);
    if (d->kind == DocKind::Text && g->GetCursor().valid) {
      sptr_t pos = g->sci(SCI_FINDCOLUMN, p.line - 1, p.col - 1);
      g->sci(SCI_SETSEL, pos, pos);
    }
  } else if (!p.path.empty()) {
    OpenFile(p.path, p.line, -1);
  }
}

void Workbench::NavGo(int dir) {
  auto& from = dir < 0 ? navBack_ : navFwd_;
  auto& to = dir < 0 ? navFwd_ : navBack_;
  while (!from.empty()) {
    NavPos p = std::move(from.back());
    from.pop_back();
    if (!p.doc.lock() && (p.path.empty() || !IsFile(p.path))) continue;
    NavPos cur;
    if (CurrentNav(cur)) to.push_back(std::move(cur));
    OpenNav(p);
    return;
  }
}

void Workbench::GoToLocation(const sym::Location& l, const DocPtr& cur) {
  PushNav();
  int len = (int)Widen(l.s.name).size();
  if (!l.s.name.empty() && l.s.name[0] == '~') len--;
  EditorGroup* g = ActiveGroup();
  if (cur && cur->kind == DocKind::Diff && cur->sideBySide) {  // asked in a comparison: a place in its own text?
    const wstring p = NormPath(l.path);
    if (p.empty() || IEq(p, NormPath(cur->diffPath)) || IEq(p, NormPath(cur->diffLeftPath))) {
      if (g->Current() != cur.get()) g->ShowDoc(cur, true);
      if (g->DiffActive() && g->diff->GoToLoc(l)) return g->FocusEditor();
    }
    if (l.path.empty()) return;
  }
  if (l.path.empty() || (cur && !cur->path.empty() && IEq(l.path, cur->path))) {
    if (cur && g->Current() != cur.get()) g->ShowDoc(cur, true);
    g->GotoLine(l.s.line + 1, l.s.col16 + 1, len, true);
    return;
  }
  if (!OpenFile(l.path, -1, -1, -1, true)) return;
  ActiveGroup()->GotoLine(l.s.line + 1, l.s.col16 + 1, len, true);
}

std::vector<lang::service::DocState> Workbench::LangDocs() {
  std::vector<lang::service::DocState> out;
  for (auto& d : docs_) {
    if (d->kind != DocKind::Text || !d->sdoc || d->loading || !lang::service::Handles(d->lang, d->path)) continue;
    std::weak_ptr<Doc> w = d;
    out.push_back({d->path, d->lang, d->version, d->dirty, [w] {
                     auto p = w.lock();
                     return p ? DocText(p.get()) : string();
                   }});
  }
  return out;
}

void Workbench::GoToLocs(const std::vector<lang::service::Loc>& locs, const wstring& word, const DocPtr& cur,
                         const wchar_t* what) {
  std::vector<sym::Location> out;
  for (auto& l : locs) {
    sym::Location o;
    o.path = l.path;
    o.s.name = l.name;
    o.s.kind = lang::index::SymKind(l.kind, l.flags);
    o.s.line = l.line, o.s.col16 = l.col16;
    o.label = Widen(l.label);
    out.push_back(std::move(o));
  }
  if (out.size() == 1) GoToLocation(out[0], cur);
  else if (!out.empty()) PickLocation(out, word, cur, what);
}

// Shift+F12: the places that refer to what is under the caret, from the language's resolver; where there is none, or
// it has no answer, every whole-word occurrence (the search view).
void Workbench::FindReferences() {
  EditorGroup* g = ActiveGroup();
  if (g && g->DiffActive()) return g->diff->FindReferences();
  Doc* d = g ? g->Current() : nullptr;
  wstring word = g ? g->WordAtCaret() : wstring();
  if (!d || word.empty()) return;
  auto byWord = [this, word] {
    ShowSideView(SideView::Search, false, false);
    search->SearchWord(word);
  };
  if (!lang::service::Handles(d->lang, d->path)) return byWord();
  std::weak_ptr<Doc> from = Share(d);
  auto shown = std::make_shared<bool>(false);  // the view says that it is looking
  const bool pending = lang::service::References(
      LangDocs(), d->path, (uint32_t)g->CaretPos(), 200, 5000,
      [this, word, from, byWord, shown](std::vector<lang::service::Loc> found, bool more) {
        if (found.empty()) {
          if (*shown) refs->Asking(L"");
          return byWord();
        }
        ShowReferences(word, std::move(found), more, from.lock());  // (edited meanwhile: the entries follow)
      });
  if (!pending) return;
  *shown = true;
  refs->Asking(word);
  ShowSideView(SideView::References, false, false);
}

void Workbench::ShowReferences(const wstring& word, std::vector<lang::service::Loc> found, bool more, const DocPtr& from) {
  if (found.empty()) {
    ShowSideView(SideView::Search, false, false);
    search->SearchWord(word);
    return;
  }
  refs->ShowRefs(word, std::move(found), more, from);
  ShowSideView(SideView::References, false, true);
}

// Another folder: what was looked up in the old one is gone, and its view with it.
void Workbench::ForgetReferences() {
  refs->Clear();
  activity->references = false;
  if (side_ == SideView::References) side_ = SideView::Explorer;
}

void Workbench::PickLocation(const std::vector<sym::Location>& locs, const wstring& word, const DocPtr& cur,
                             const wchar_t* what) {
  std::vector<PickItem> items;
  std::weak_ptr<Doc> wcur = cur;
  for (auto& l : locs) {
    PickItem it;
    wstring name = Widen(l.s.name);
    // "Outer::name" in the languages that write it so, "Outer.name" in the others
    const Lang* lg = l.path.empty() ? (cur ? cur->lang : nullptr) : LangForPath(l.path);
    const bool colons = lg && (!wcscmp(lg->id, L"cpp") || !wcscmp(lg->id, L"c") || !wcscmp(lg->id, L"rust") || !wcscmp(lg->id, L"php") ||
                               !wcscmp(lg->id, L"perl") || !wcscmp(lg->id, L"ruby"));
    it.label = !l.label.empty() ? l.label : l.s.container.empty() ? name : Widen(l.s.container) + (colons ? L"::" : L".") + name;
    wstring file = l.path.empty() ? (cur ? cur->DisplayPath() : L"") : l.path;
    if (!root.empty() && PathUnder(file, root)) file = PathRel(file, root);
    it.desc = Format(L"%s:%d", file.c_str(), l.s.line + 1);
    it.detail = wstring(sym::KindName(l.s.kind)) + (l.s.decl ? L" (声明)" : L"");
    it.icon = sym::KindIcon(l.s.kind);
    it.accept = [this, l, wcur] { GoToLocation(l, wcur.lock()); };
    items.push_back(std::move(it));
  }
  quick->OpenList(Format(L"\"%s\" %s (%d)", word.c_str(), what, (int)locs.size()), std::move(items));
}

void Workbench::OnFsChanged(const std::vector<wstring>& paths) {
  // the folder itself, from a watcher that went with it: the folder (or its share) may be gone. Looked at in the
  // background first: on a share that dropped, every look into it would hold up the window for its timeout
  if (!root.empty() && watcher_ && !watcher_->Alive())
    for (auto& p : paths)
      if (IEq(p, root)) return ProbeRoot(true);
  OnFsChangedNow(paths);
}

void Workbench::ProbeRoot(bool lost) {
  if (root.empty() || rootProbing_) return;
  rootProbing_ = true;
  wstring dir = root;
  auto there = std::make_shared<std::atomic<bool>>(false);
  auto late = std::make_shared<bool>(false);
  *late = RunSoon([dir, there] { *there = IsDir(dir); }, [this, dir, there, late, lost] {
    rootProbing_ = false;
    if (!IEq(dir, root)) return;  // (another folder since)
    if (*there) {
      bool was = rootLost_;
      rootLost_ = false;
      KillTimer(hwnd, TIMER_ROOT);
      watcher_ = std::make_unique<FsWatcher>(root, [this](std::vector<wstring> v) { OnFsChanged(v); });
      if (was) UpdateStatus();
      if (was) Notify(L"已重新连接到 " + root + L"。");
      OnFsChangedNow({root});  // (everything again: what changed meanwhile was not seen)
      CheckFilesOnDisk();
      return;
    }
    // not there: answered at once (deleted, or the share says so) — shown as it is; or no answer (the share is
    // offline) — nothing in it is touched. Looked for again every few seconds either way.
    if (!*late && lost) OnFsChangedNow({root});
    if (*late && !rootLost_) Notify(L"无法访问文件夹 " + root + L"（网络已断开？）。恢复访问后会自动重新连接。", 1);
    if (!rootLost_) {
      rootLost_ = true;
      UpdateStatus();
    }
    SetTimer(hwnd, TIMER_ROOT, 5000, nullptr);
  }, [this, dir] {  // (not looked at: asked again)
    rootProbing_ = false;
    if (IEq(dir, root)) SetTimer(hwnd, TIMER_ROOT, 5000, nullptr);
  });
}

void Workbench::OnFsChangedNow(const std::vector<wstring>& paths) {
  explorer->OnFsChanged(paths);
  refs->FilesChanged(paths);
  lang::index::Changed(paths);
  fileindex::Update(root, paths);
  for (auto& p : paths) {
    DocPtr d = FindDoc(p);
    if (!git::IsInternalPath(p)) {
      // a save of ours leaves the document's time stamp equal to the file's
      bool own = d && d->kind == DocKind::Text && d->mtime &&
                 (IsNetworkPath(p) ? netio::Saving(d.get()) || netio::WroteRecently(p)  // (not looked at: the share may not answer)
                                   : !d->DiskDiffers(FileTime(p)));
      auto st = git::RepoFor(p);
      review::FileChanged(p, st->repo ? st->top : L"", own);
      if (!own) autosave::BeforeExternal(p);  // (a held auto-save version is recorded before the other program's)
      if (!(own && autosave::HoldHistory(p))) lhist::FileChanged(p, st->repo ? st->top : L"", own);
    }
    if (d) ReloadIfChanged(d.get());
    for (size_t i = 0; i < docs_.size(); i++)  // text files opened with 以十六进制打开
      if (docs_[i]->kind == DocKind::Hex && !docs_[i]->binary && IEq(docs_[i]->path, p)) ReloadIfChanged(docs_[i].get());
    RefreshCompares(&p);
    // a repository appeared (git init / clone / folder moved in) or went away
    if (IEq(PathName(p), L".git") || (paths.size() <= 64 && IsDir(p + L"\\.git"))) git::Rescan();
  }
  RefreshGit();
}

void Workbench::RefreshGit() {
  if (!root.empty()) SetTimer(hwnd, TIMER_GIT, 300, nullptr);
}

// ---------------------------------------------------------------- folders
void Workbench::RecordRecentFolder(const wstring& dir) {
  auto list = settings::GetList(L"recent", L"folder");
  list.erase(std::remove_if(list.begin(), list.end(), [&](const wstring& p) { return IEq(p, dir); }), list.end());
  list.insert(list.begin(), dir);
  if (list.size() > 12) list.resize(12);
  settings::SetList(L"recent", L"folder", list);
}

void Workbench::OpenFolder(const wstring& dirIn, bool restoreSession, bool wait) {
  wstring dir = NormPath(FullPath(dirIn));
  if (!wait) return ConnectFolder(dir, restoreSession, nullptr);
  if (!IsDir(dir)) return Notify(L"文件夹不存在: " + dir, 2);
  OpenFolderNow(dir, restoreSession);
}

uint64_t Workbench::BeginWait(const wstring& text, const wstring& tip, std::function<void()> cancel) {
  wait_ = {++waitSeq_, text, tip, std::move(cancel)};
  UpdateStatus();
  return wait_.token;
}

void Workbench::EndWait(uint64_t token) {
  if (!token || wait_.token != token) return;
  wait_ = {};
  UpdateStatus();
}

std::function<void(bool)> Workbench::StopConnecting() {
  connectGen_++;  // (the answer of the one being looked for is dropped)
  if (!connecting_.empty()) {
    connecting_.clear();
    EndWait(std::exchange(connectWait_, 0));
    explorer->SetConnecting(L"");
  }
  return std::exchange(connectAfter_, nullptr);
}

void Workbench::ConnectFolder(const wstring& dir, bool restoreSession, std::function<void(bool)> after, bool loud) {
  bool quiet = after && !loud;  // (the last folder at startup: not there is no news)
  // a newer request replaces one still waiting; what was to follow that one (at startup) follows this one
  if (auto prev = StopConnecting()) {
    after = [after, prev](bool opened) {
      if (after) after(opened);
      prev(opened);
    };
  }
  if (IEq(dir, root)) {
    if (after) after(true);
    return;
  }
  uint64_t gen = connectGen_;
  auto attr = std::make_shared<std::atomic<DWORD>>(INVALID_FILE_ATTRIBUTES);
  auto late = std::make_shared<bool>(false);
  bool pending = RunSoon([dir, attr] { *attr = GetFileAttributesW(dir.c_str()); }, [this, gen, dir, attr, late, restoreSession, quiet, after] {
    if (gen != connectGen_) return;  // replaced or cancelled
    std::function<void(bool)> then = StopConnecting();
    if (!*late) then = after;  // (answered at once: connectAfter_ was not set)
    DWORD a = *attr;
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
      if (a != INVALID_FILE_ATTRIBUTES && !quiet) OpenFile(dir, -1, -1, -1, true);  // (a file, given on the command line)
      else if (!quiet) Notify((IsNetworkPath(dir) ? L"无法访问文件夹: " : L"文件夹不存在: ") + dir, 2);
      if (then) then(false);
      return;
    }
    // the last folder, reopened at startup, came late: the files the user opened meanwhile are not closed for it
    if (quiet && *late && !docs_.empty()) {
      Notify(L"上次的文件夹 " + dir + L" 现在可以访问了。已打开了其他文件，因此没有自动切换；可从“打开最近的文件夹”中打开。", 1);
      if (then) then(false);
      return;
    }
    OpenFolderNow(dir, restoreSession);
    if (then) then(IEq(root, dir));
  }, [this, gen, dir, late, after] {
    if (gen != connectGen_) return;
    std::function<void(bool)> then = StopConnecting();
    if (!*late) then = after;
    TellNoMemory((L"无法打开文件夹 " + dir).c_str());
    if (then) then(false);
  });
  *late = pending;
  if (!pending) return;
  connecting_ = dir;
  connectAfter_ = after;
  explorer->SetConnecting(dir);
  wstring name = dir.size() <= 40 || PathName(dir).empty() ? dir : PathName(dir);
  connectWait_ = BeginWait(L"正在连接 " + name + L"…", L"正在连接 " + dir + L"\n点击取消", [this] {
    connectWait_ = 0;  // (its status item is gone already)
    if (auto a = StopConnecting()) a(false);
  });
}

void Workbench::OpenFolderNow(const wstring& dir, bool restoreSession) {
  if (closing_ || IEq(dir, root)) return;
  // another folder still being looked for: this newer request replaces it (what was to follow it, follows this)
  std::function<void(bool)> then = connecting_.empty() ? nullptr : StopConnecting();
  ScopeExit followUp{[&] {
    if (then) then(IEq(root, dir));
  }};
  if (BackgroundWorkBlocks(L"切换文件夹")) return;
  // close current documents
  std::vector<Doc*> all;
  for (auto& d : docs_) all.push_back(d.get());
  if (!ConfirmClose(all)) return;
  SaveSession();
  while (groups_.size() > 1) {
    for (auto& d : groups_[1]->tabs) d->dirty = false;
    CloseGroup(groups_[1].get());
  }
  for (auto& d : docs_) d->dirty = false;
  groups_[0]->CloseAll(false);
  BackupClear();
  root = dir;
  untitledCounter_ = 0;
  rootLost_ = false;
  KillTimer(hwnd, TIMER_ROOT);
  watcher_.reset();
  watcher_ = std::make_unique<FsWatcher>(root, [this](std::vector<wstring> v) { OnFsChanged(v); });
  explorer->SetRoot(root);
  search->Clear();
  ForgetReferences();
  reviewSeeded_ = gitKnown_ = false;
  review::Open(root);
  autosave::FlushHistory();  // (held versions belong to the previous folder's history)
  lhist::Open(root);
  OnReviewChanged();
  sym::Open(root);
  fileindex::Rebuild(root);
  git::Refresh(root);
  RecordRecentFolder(root);
  settings::Set(L"app", L"lastFolder", root);
  status->noFolder = false;
  if (restoreSession) {
    restoring = true;
    wstring sec = SessionSection(root);
    auto files = settings::GetList(sec.c_str(), L"file");
    int split = settings::GetInt(sec.c_str(), L"groups", 1);
    if (split > 1) SplitEditor(false);
    // activeN counts the group's saved files: the active one is found by its entry, as files that are gone
    // since are left out of the tabs
    std::vector<int> entry(groups_.size(), 0);
    std::vector<Doc*> active(groups_.size(), nullptr);
    for (auto& f : files) {
      auto parts = Split(f, L'\t');  // group, path, line
      if (parts.size() < 3) continue;
      int gi = std::clamp(_wtoi(parts[0].c_str()), 0, (int)groups_.size() - 1);
      bool wanted = entry[gi]++ == settings::GetInt(sec.c_str(), Format(L"active%d", gi).c_str(), 0);
      if (!IsNetworkPath(parts[1]) && !IsFile(parts[1])) continue;  // (a network path: looked at by OpenFile, on a worker)
      Doc* d = OpenFile(parts[1], -1, -1, gi, false);
      int line = _wtoi(parts[2].c_str());
      if (d && line > 1) groups_[gi]->GotoLine(line, -1, 0, false);
      if (d && wanted) active[gi] = d;
    }
    for (int gi = (int)groups_.size() - 1; gi >= 0; gi--) {
      auto& tabs = groups_[gi]->tabs;
      auto it = std::find_if(tabs.begin(), tabs.end(), [&](const DocPtr& t) { return t.get() == active[gi]; });
      if (it != tabs.end()) groups_[gi]->ActivateTab((int)(it - tabs.begin()), false);
      else if (tabs.empty() && gi > 0) CloseGroup(groups_[gi].get());
    }
    restoring = false;
    activeGroup_ = 0;
  }
  BackupAdopt();
  Layout();
  UpdateTitle();
  UpdateStatus();
  FocusActiveEditor();
}

void Workbench::CloseFolder() {
  if (BackgroundWorkBlocks(L"关闭文件夹")) return;
  std::vector<Doc*> all;
  for (auto& d : docs_) all.push_back(d.get());
  if (!ConfirmClose(all)) return;
  SaveSession();
  while (groups_.size() > 1) CloseGroup(groups_[1].get());
  for (auto& d : docs_) d->dirty = false;
  groups_[0]->CloseAll(false);
  BackupClear();
  root.clear();
  rootLost_ = false;
  KillTimer(hwnd, TIMER_ROOT);
  watcher_.reset();
  explorer->SetRoot(L"");
  search->Clear();
  ForgetReferences();
  review::Close();
  autosave::FlushHistory();
  lhist::Close();
  OnReviewChanged();
  fileindex::Rebuild(L"");
  sym::Rebuild(L"");
  navBack_.clear();
  navFwd_.clear();
  git::Refresh(L"");
  settings::Set(L"app", L"lastFolder", L"");
  Layout();
  UpdateTitle();
  UpdateStatus();
}

// Each window is its own process, so one that crashes or is busy never takes the others with it; they share
// only the settings file (and take turns on backup and review history folders through their lock files).
void Workbench::NewWindow(const wstring& folder) {
  wchar_t exe[MAX_PATH * 2];
  if (!GetModuleFileNameW(nullptr, exe, (DWORD)std::size(exe))) return;
  wstring cmd = L"\"" + wstring(exe) + L"\" --new-window ";
  if (folder.empty()) cmd += L"--empty";
  else cmd += L"\"" + folder + (folder.back() == L'\\' ? L"\\\"" : L"\"");  // "C:\" would escape the quote
  STARTUPINFOW si{sizeof si};
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
    Notify(L"无法打开新窗口。", 2);
    return;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
}

void Workbench::OpenFolderDialog(bool newWindow) {
  ComPtr<IFileOpenDialog> dlg;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
  DWORD opts;
  dlg->GetOptions(&opts);
  dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
  dlg->SetTitle(newWindow ? L"在新窗口中打开文件夹" : L"打开文件夹");
  if (FAILED(dlg->Show(hwnd))) return;
  ComPtr<IShellItem> item;
  if (FAILED(dlg->GetResult(&item))) return;
  PWSTR p = nullptr;
  if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
    wstring dir = p;
    CoTaskMemFree(p);
    if (newWindow) NewWindow(dir);
    else OpenFolder(dir);
  }
}

void Workbench::OpenFileDialog() {
  ComPtr<IFileOpenDialog> dlg;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
  DWORD opts;
  dlg->GetOptions(&opts);
  dlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
  dlg->SetTitle(L"打开文件");
  wstring dir = ActiveDoc() && !ActiveDoc()->path.empty() ? PathParent(ActiveDoc()->path) : root;
  if (!dir.empty()) {
    ComPtr<IShellItem> folder;
    if (SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&folder)))) dlg->SetFolder(folder.Get());
  }
  if (FAILED(dlg->Show(hwnd))) return;
  ComPtr<IShellItemArray> items;
  if (FAILED(dlg->GetResults(&items))) return;
  DWORD n = 0;
  items->GetCount(&n);
  for (DWORD i = 0; i < n; i++) {
    ComPtr<IShellItem> it;
    PWSTR p = nullptr;
    if (SUCCEEDED(items->GetItemAt(i, &it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
      OpenFile(p, -1, -1, -1, i + 1 == n);
      CoTaskMemFree(p);
    }
  }
}

// ---------------------------------------------------------------- backup of unsaved changes
namespace {
constexpr size_t kBackupMax = 8u << 20;  // larger buffers are not backed up

wstring BackupRoot(const wstring& root) {
  return PathJoin(PathJoin(PathParent(settings::Path()), L"backups"), SessionSection(root).substr(8));
}

uint64_t TextHash(std::string_view s) {
  uint64_t h = 1469598103934665603ull;
  for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
  return h ^ s.size();
}

void RemoveBackupDir(const wstring& dir) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(PathJoin(dir, L"*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(PathJoin(dir, fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(dir.c_str());
  RemoveDirectoryW(PathParent(dir).c_str());  // the workspace's folder, once its last session is gone
}

bool BackupCandidate(const Doc* d) {
  return d->dirty && d->kind == DocKind::Text && d->sdoc && !d->loading && !d->readOnly && !d->binary && !d->partial;
}
}  // namespace

void Workbench::BackupUnsaved() {
  BackupApplyPending();
  if (!settings::GetBool(L"files", L"backupUnsaved", true)) {
    if (!backups_.empty()) BackupClear();
  } else {
    BackupWrite();
  }
  // A restored text's old file goes only when the text is safe again: backed up by this session, identical to
  // the file on disk, or its document was closed by the user. Anything else (not applied, backup write failed)
  // keeps its file, and the next start tries again.
  for (auto it = backupPending_.begin(); it != backupPending_.end();) {
    if (!it->applied) {
      ++it;
      continue;
    }
    DocPtr d = it->doc.lock();
    bool open = d && std::find(docs_.begin(), docs_.end(), d) != docs_.end();
    if (open && d->dirty && !backups_.count(d.get())) {
      ++it;
      continue;
    }
    DeleteFileW(it->file.c_str());
    it = backupPending_.erase(it);
  }
  if (backupPending_.empty()) {
    for (auto& [dir, lock] : backupAdopted_) {
      CloseHandle(lock);
      WIN32_FIND_DATAW fd;
      HANDLE h = FindFirstFileW(PathJoin(dir, L"*.txt").c_str(), &fd);
      if (h == INVALID_HANDLE_VALUE) RemoveBackupDir(dir);  // everything in it was restored
      else FindClose(h);
    }
    backupAdopted_.clear();
  }
}

// The text of a backup that cannot go back into its file (never saved, file gone or no longer editable).
DocPtr Workbench::BackupUntitled(const wstring& path, const wstring& langId) {
  NewFile();
  DocPtr doc = docs_.back();
  if (!path.empty()) doc->title = doc->tip = PathName(path) + L" (已恢复)";
  if (const Lang* lang = LangById(langId.c_str())) doc->lang = lang;
  return doc;
}

// (also when memory has run out, job::OnUiNoMemory: the texts are not copied, and one that cannot be written keeps
// the backup it has)
void Workbench::BackupWrite() {
  auto write = [&](Doc* d) {  // false: no backups at all
    auto it = backups_.find(d);
    if (it != backups_.end()) it->second.live = true;  // (first: whatever fails below, the backup it has stays)
    Sci& s = HelperSci();
    s(SCI_SETDOCPOINTER, 0, d->sdoc);
    ScopeExit off([&] { s(SCI_SETDOCPOINTER, 0, 0); });
    const size_t len = (size_t)s(SCI_GETLENGTH);
    if (len > kBackupMax) {
      if (it != backups_.end()) it->second.live = false;
      return true;
    }
    const char* p = (const char*)s(SCI_GETCHARACTERPOINTER);
    if (!p) return true;
    const std::string_view text(p, len);
    const uint64_t h = TextHash(text);
    if (it != backups_.end() && it->second.hash == h) return true;
    if (backupDir_.empty()) {
      wstring dir = PathJoin(BackupRoot(root), Format(L"%u-%llu", GetCurrentProcessId(), GetTickCount64()));
      SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
      // no sharing: while this handle is open nobody else can open the file, which is how another window
      // (or the next start) tells a live session from a dead one
      backupLock_ = CreateFileW(PathJoin(dir, L"lock").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (backupLock_ == INVALID_HANDLE_VALUE) return false;  // settings folder not writable: no backups
      backupDir_ = dir;
    }
    // (listed before its file is written: a file nobody knows of would come back as a text of its own. One that is not
    // written is taken off the list again below, unless there is an earlier one: that is kept)
    if (it == backups_.end()) it = backups_.emplace(d, BackupEntry{0, ++backupSeq_}).first;
    if (!WriteAtomic(PathJoin(backupDir_, Format(L"%d.txt", it->second.id)), text)) return true;
    it->second.hash = h;
    it->second.live = true;
    backupIndexDue_ = true;
    return true;
  };
  for (auto& [d, e] : backups_) e.live = false;
  for (auto& d : docs_) {
    bool on = true;
    if (BackupCandidate(d.get())) job::Try([&] { on = write(d.get()); });
    if (!on) return;
  }
  for (auto it = backups_.begin(); it != backups_.end();) {
    if (it->second.live) {
      ++it;
      continue;
    }
    // saved, closed, or its changes undone
    DeleteFileW(PathJoin(backupDir_, Format(L"%d.txt", it->second.id)).c_str());
    it = backups_.erase(it);
    backupIndexDue_ = true;
  }
  if (!backupIndexDue_) return;
  if (backups_.empty()) return BackupClear();
  string index;
  for (auto& d : docs_) {
    auto it = backups_.find(d.get());
    if (it == backups_.end()) continue;
    index += std::to_string(it->second.id) + "\t" + Narrow(d->path) + "\t" + Narrow(d->title) + "\t" + std::to_string(d->mtime) +
             "\t" + Narrow(d->lang ? d->lang->id : L"") + "\n";
  }
  WriteAtomic(PathJoin(backupDir_, L"index.tsv"), index);
  backupIndexDue_ = false;
}

void Workbench::BackupClear() {
  if (backupLock_ != INVALID_HANDLE_VALUE) CloseHandle(backupLock_);
  backupLock_ = INVALID_HANDLE_VALUE;
  if (!backupDir_.empty()) RemoveBackupDir(backupDir_);
  backupDir_.clear();
  backups_.clear();
  backupIndexDue_ = false;
}

void Workbench::BackupAdopt() {
  if (!settings::GetBool(L"files", L"backupUnsaved", true)) return;
  wstring base = BackupRoot(root);
  std::vector<wstring> dirs;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(PathJoin(base, L"*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.') dirs.push_back(PathJoin(base, fd.cFileName));
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  int restored = 0, moved = 0;
  bool was = restoring;
  restoring = true;
  for (auto& dir : dirs) {
    if (IEq(dir, backupDir_)) continue;
    // a session that is still running keeps its lock open: leave its folder alone
    HANDLE lock = CreateFileW(PathJoin(dir, L"lock").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock == INVALID_HANDLE_VALUE) continue;
    backupAdopted_.push_back({dir, lock});
    // id -> path, title, mtime, language. A text the index does not list (the session died between the two
    // writes) still comes back, as an untitled document.
    std::unordered_map<wstring, std::vector<wstring>> info;
    string index;
    if (ReadAll(PathJoin(dir, L"index.tsv"), index, 4 << 20)) {
      for (auto& line : Split(Widen(index), L'\n')) {
        auto f = Split(line, L'\t');
        if (f.size() >= 4) info[f[0]] = f;
      }
    }
    std::vector<wstring> names;
    WIN32_FIND_DATAW td;
    HANDLE th = FindFirstFileW(PathJoin(dir, L"*.txt").c_str(), &td);
    if (th == INVALID_HANDLE_VALUE) continue;
    do names.push_back(td.cFileName);
    while (FindNextFileW(th, &td));
    FindClose(th);
    for (auto& name : names) {
      wstring file = PathJoin(dir, name);
      string text;
      if (!ReadAll(file, text, kBackupMax + 1)) continue;  // stays where it is: the next start tries again
      auto fi = info.find(name.substr(0, name.size() - 4));
      wstring path = fi != info.end() ? fi->second[1] : L"", mtime = fi != info.end() ? fi->second[3] : L"";
      wstring lang = fi != info.end() && fi->second.size() > 4 ? fi->second[4] : L"";
      DocPtr doc;
      wstring deferred;
      if (!path.empty() && (IsNetworkPath(path) || IsFile(path))) {
        Doc* d = OpenFile(path, -1, -1, 0, true);
        if (d && d->kind == DocKind::Text && !d->binary && !d->readOnly) {
          // the file changed after the backup: auto-save must not write the older text over it (saved by hand
          // after comparing, or reverted; the status bar says auto-save is paused for it). A file on a network
          // path still being read: compared once it is (BackupApplyPending).
          if (d->loading && IsNetworkPath(path)) deferred = mtime;
          else if (std::to_wstring(d->mtime) != mtime) moved++, d->diskConflict = true;
          doc = FindDoc(path);
        }
      }
      // never saved, the file is gone, or it can no longer be edited in place: the text comes back untitled
      if (!doc) doc = BackupUntitled(path, lang);
      backupPending_.push_back({doc, std::move(text), file, path, lang, false, deferred});
      restored++;
    }
  }
  restoring = was;
  if (!restored) return BackupUnsaved();  // only empty or unreadable folders: drop them
  BackupUnsaved();
  wstring msg = Format(L"已恢复 %d 个文件上次未保存的更改（标签上带圆点），可用\"将未保存的更改与已保存的文件比较\"查看。", restored);
  if (moved) msg += Format(L"其中 %d 个文件在那之后被改动过，保存前请先比较。", moved);
  Notify(msg, 1);
  for (auto& g : groups_) g->Invalidate();
  UpdateStatus();
}

// Puts restored texts into their documents; true while some are still waiting for their file to load.
bool Workbench::BackupApplyPending() {
  std::vector<BackupRestore> keep;
  bool waiting = false;
  auto pending = std::move(backupPending_);  // NewFile() below must not see a list that is being walked
  backupPending_.clear();
  for (auto& p : pending) {
    if (p.applied) {
      keep.push_back(std::move(p));
      continue;
    }
    DocPtr d = p.doc.lock();
    // closed before its file had loaded: the backup file stays, the next start restores it
    if (!d || std::find(docs_.begin(), docs_.end(), d) == docs_.end()) continue;
    if (d->loading) {
      waiting = true;
      keep.push_back(std::move(p));
      continue;
    }
    // loaded as something that cannot take the text (binary, read-only, too large): untitled instead
    if (d->kind != DocKind::Text || !d->sdoc || d->binary || d->readOnly) d = BackupUntitled(p.path, p.lang);
    else if (!p.mtime.empty() && std::to_wstring(d->mtime) != p.mtime) {  // (BackupAdopt: read from a network path)
      d->diskConflict = true;
      Notify(L"“" + d->title + L"” 在上次未保存的更改之后被改动过，保存前请先比较。", 1);
    }
    p.mtime.clear();
    if (DocText(d.get()) != p.text) {
      // through the editor the document is shown in, so the change is undoable and marks the tab unsaved
      EditorGroup* g = nullptr;
      for (auto& grp : groups_)
        if (grp->IndexOf(d.get()) >= 0) g = grp.get();
      if (!g) continue;
      g->ActivateTab(g->IndexOf(d.get()), false);
      bookmarks::TextReplacing(d.get(), p.text);  // (stored against the file on disk: mapped onto the backup)
      g->sci(SCI_BEGINUNDOACTION);
      g->sci(SCI_SETTARGETRANGE, 0, g->sci(SCI_GETLENGTH));
      g->sci(SCI_REPLACETARGET, p.text.size(), (sptr_t)p.text.data());
      g->sci(SCI_ENDUNDOACTION);
      bookmarks::TextReplaced(d.get());
      notes::TextReplaced(d.get());
      g->sci(SCI_GOTOPOS, 0);
    }
    p.doc = d;
    p.applied = true;
    keep.push_back(std::move(p));
  }
  backupPending_ = std::move(keep);
  return waiting;
}

// ---------------------------------------------------------------- session
void Workbench::SaveSession() {

  if (!hwnd) return;
  bookmarks::Save();  // (where the edits moved them)
  WINDOWPLACEMENT wp{sizeof wp};
  GetWindowPlacement(hwnd, &wp);
  RECT r = wp.rcNormalPosition;
  settings::SetInt(L"window", L"x", r.left);
  settings::SetInt(L"window", L"y", r.top);
  settings::SetInt(L"window", L"w", r.right - r.left);
  settings::SetInt(L"window", L"h", r.bottom - r.top);
  settings::SetBool(L"window", L"max", wp.showCmd == SW_SHOWMAXIMIZED || IsZoomed(hwnd));
  settings::SetInt(L"layout", L"sidebarW", (int)sidebarW);
  settings::SetInt(L"layout", L"panelH", (int)panelH);
  settings::SetBool(L"layout", L"sidebar", sidebarOn_);
  settings::SetInt(L"layout", L"side", side_ == SideView::FolderCompare || side_ == SideView::References ? 0 : (int)side_);
  settings::SetInt(L"editor", L"zoom", editorZoom);
  if (root.empty()) return;
  wstring sec = SessionSection(root);
  settings::ClearSection(sec.c_str());
  settings::Set(sec.c_str(), L"root", root);
  std::vector<wstring> files;
  for (int gi = 0; gi < (int)groups_.size(); gi++) {
    auto* g = groups_[gi].get();
    int active = 0, idx = 0;
    for (int i = 0; i < (int)g->tabs.size(); i++) {
      Doc* d = g->tabs[i].get();
      if (d->path.empty() || (d->kind != DocKind::Text && d->kind != DocKind::Huge && d->kind != DocKind::Pdf && !(d->kind == DocKind::Hex && d->binary))) {
        if (i == g->active) active = std::max(0, idx - 1);  // (not restored: the file tab before it)
        continue;
      }
      int line = 1;
      if (i == g->active) {
        active = idx;
        line = g->CurrentLine();
      }
      files.push_back(Format(L"%d\t%s\t%d", gi, d->path.c_str(), std::max(1, line)));
      idx++;
    }
    settings::SetInt(sec.c_str(), Format(L"active%d", gi).c_str(), active);
  }
  settings::SetInt(sec.c_str(), L"groups", (int)groups_.size());
  settings::SetList(sec.c_str(), L"file", files);
}

void Workbench::Restore(const std::vector<wstring>& args) {
  if (cli::HandleRequest(args, false)) {  // started by a launcher (--wait, --diff, ...): just what it asked for
    if (root.empty()) BackupAdopt();
    return;
  }
  if (!args.empty()) {
    HandleArgs(args, L"");
    if (!connecting_.empty()) {  // (a share slow to answer: 正在连接…; what a start without a folder does, after)
      connectAfter_ = [this](bool) {
        status->noFolder = root.empty();
        UpdateStatus();
        if (root.empty()) BackupAdopt();
      };
      return;
    }
    if (!root.empty() || !docs_.empty()) {
      if (root.empty()) BackupAdopt();
      return;
    }
  }
  // "新建窗口" asks for a window with no folder, rather than a second one on the last folder
  bool empty = std::find(args.begin(), args.end(), L"--empty") != args.end();
  wstring last = empty ? L"" : settings::Get(L"app", L"lastFolder");
  // (looked for in the background: a share that is offline or slow must not hold up the window at startup; until
  // it answers, the window works without a folder and says 正在连接…)
  auto noFolder = [this] {
    status->noFolder = root.empty();
    UpdateStatus();
    if (root.empty()) BackupAdopt();  // OpenFolder did it for a workspace
  };
  if (last.empty()) return noFolder();
  ConnectFolder(NormPath(FullPath(last)), true, [noFolder](bool) { noFolder(); });
}

bool Workbench::ParsePathArg(const wstring& arg, const wstring& cwd, wstring& path, int& line) {
  line = -1;
  if (arg.empty() || arg[0] == L'-') return false;
  wstring p = arg;
  // "file:line" (but not "C:\...")
  size_t colon = p.rfind(L':');
  if (colon != wstring::npos && colon > 1 && colon + 1 < p.size() && iswdigit(p[colon + 1])) {
    line = _wtoi(p.c_str() + colon + 1);
    p = p.substr(0, colon);
  }
  if (!cwd.empty() && PathIsRelativeW(p.c_str())) p = PathJoin(cwd, p);
  path = NormPath(FullPath(p));
  return true;
}

void Workbench::HandleArgs(const std::vector<wstring>& args, const wstring& cwd) {
  std::vector<wstring> files;
  wstring folder, slow;
  int paths = 0;
  for (auto& a : args) {
    wstring p;
    int line = -1;
    if (!ParsePathArg(a, cwd, p, line)) continue;
    paths++;
    // a path on a share that does not answer at once, given alone: looked for in the background (正在连接…), and
    // opened as what it turns out to be (ConnectFolder opens a file as a file)
    if (paths == 1 && IsNetworkPath(p) && line <= 0) {
      std::optional<bool> dir = IsDirWithin(p);
      if (!dir) {
        slow = p;
        continue;
      }
      if (*dir) folder = p;
      else files.push_back(p);
      continue;
    }
    if (IsNetworkPath(p) && (line > 0 || paths > 1)) {  // (not looked at here: OpenFile does, on a worker; a folder
      files.push_back(line > 0 ? p + L"\t" + std::to_wstring(line) : p);  // then opens as the folder)
      continue;
    }
    if (IsDir(p)) folder = p;
    else files.push_back(line > 0 ? p + L"\t" + std::to_wstring(line) : p);
  }
  auto openFiles = [this](const std::vector<wstring>& files) {
    for (auto& f : files) {
      auto parts = Split(f, L'\t');
      int line = parts.size() > 1 ? _wtoi(parts[1].c_str()) : -1;
      if (!IsNetworkPath(parts[0]) && !IsFile(parts[0])) {  // (a network path: looked at by OpenFile, on a worker)
        // create on save: open an empty document bound to the path
        Notify(L"文件不存在: " + parts[0], 1);
        continue;
      }
      OpenFile(parts[0], line, -1, -1, true);
    }
  };
  if (!slow.empty()) {
    if (paths == 1) ConnectFolder(NormPath(FullPath(slow)), true, nullptr);
    else if (!folder.empty()) files.insert(files.begin(), slow);  // (as any other network path given with others)
    else {
      // with others: looked for in the background (正在连接…) while the others open; a folder becomes the window's
      // folder when it answers (the others then open again in it), a file opens as a file, else it is said
      auto done = std::make_shared<bool>(false);
      ConnectFolder(NormPath(FullPath(slow)), false, [openFiles, files, done](bool switched) {
        if (switched || !*done) openFiles(files);  // (answered at once: the others open after it, in it)
        *done = true;
      }, true);
      if (!*done) openFiles(files);
      *done = true;
      files.clear();
    }
  }
  if (!folder.empty()) OpenFolder(folder, files.empty(), true);  // (IsDir answered: the files opened next go in it)
  openFiles(files);
  if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
  SetForegroundWindow(hwnd);
}

// ---------------------------------------------------------------- status & title
void Workbench::UpdateTitle() {
  Doc* d = ActiveDoc();
  // The window is named after its folder only, so it keeps its name in the taskbar while tabs change.
  wstring name = PathName(root);
  if (name.empty()) name = root;  // (a drive: "D:\")
  SetWindowTextW(hwnd, name.empty() ? L"Glance" : (name + L" - Glance").c_str());
  if (explorer)
    explorer->SetActiveFile(d && (d->kind == DocKind::Text || d->kind == DocKind::Huge || d->kind == DocKind::Image || d->kind == DocKind::Pdf || d->kind == DocKind::Hex) ? d->path : L"");
}

void Workbench::UpdateStatus() {
  if (outline) outline->EditorChanged();  // caret / text / tab changes: the outline follows (debounced there)
  if (refs) refs->EditorChanged();        // and the entries of the references view move with the text
  if (!status) return;
  status->noFolder = root.empty();
  auto& L = status->left;
  auto& R = status->right;
  L.clear();
  R.clear();
  if (wait_.token) {  // a path slow to answer (正在连接…): click cancels
    StatusItem w;
    w.icon = ic::Sync;
    w.text = wait_.text;
    w.tip = wait_.tip;
    w.onClick = [this] {
      auto c = std::move(wait_.cancel);
      wait_ = {};
      UpdateStatus();
      if (c) c();
    };
    L.push_back(w);
  }
  if (rootLost_) {
    StatusItem w;
    w.icon = ic::Warning;
    w.text = L"无法访问文件夹";
    w.tip = L"无法访问 " + root + L"（网络已断开？）\n每隔几秒会重试，恢复后自动重新连接。点击立即重试";
    w.onClick = [this] { ProbeRoot(false); };
    L.push_back(w);
  }
  // the selected repository follows the active editor, as in VS Code
  Doc* ad = ActiveDoc();
  static wstring followed;
  if (ad && !ad->path.empty() && !IEq(ad->path, followed)) {
    followed = ad->path;
    if (git::SelectFor(ad->path)) scm->Update();
  }
  auto st = git::Current();
  if (st->repo) {
    StatusItem br;
    br.icon = ic::Branch;
    int dirty = 0;
    for (auto& c : st->changes)
      if (c.x != L'!') dirty++;
    br.text = (git::Repos().size() > 1 ? git::RepoName(*st) + L" · " : L"") + git::BranchLabel(*st) + (dirty ? L"*" : L"");
    br.tip = L"签出分支/标记... (" + st->branch + L") — " + st->top;
    br.onClick = [this] { scm->PickBranch(); };
    L.push_back(br);
    if (auto lw = worktree::LinkedOf(st->top); lw.linked) {  // the window shows a linked worktree
      StatusItem wt;
      wt.icon = ic::FolderOpen;
      wt.text = L"工作树";
      wt.tip = L"此窗口打开的是链接工作树 " + st->top + (lw.mainPath.empty() ? L"" : L"\n主工作树: " + lw.mainPath) +
               L"\n点击查看所有工作树";
      wt.onClick = [] { worktree::ShowList(); };
      L.push_back(wt);
    }
    StatusItem sync;
    sync.icon = ic::Sync;
    if (!st->upstream.empty()) sync.text = Format(L"%d↓ %d↑", st->behind, st->ahead);
    sync.tip = st->upstream.empty() ? L"发布分支" : L"同步更改 (拉取后推送)";
    sync.onClick = [this, st] {
      if (st->upstream.empty()) scm->Push();
      else {
        if (st->behind > 0) scm->Pull();
        else if (st->ahead > 0) scm->Push();
        else scm->Fetch();
      }
    };
    L.push_back(sync);
  }
  netio::AddStatusItems(L);  // files being opened from / saved to a network path
  tasks::AddStatusItems(L);  // running tasks
  terminal->AddStatusItems(L);  // a terminal asks to be looked at while the panel is hidden
  submodule::AddStatusItems(L);  // a submodule command running (cancellable)
  formatter::AddStatusItems(L);  // a format running, the last one failing
  texttools::AddStatusItems(L);  // a JSON format / minify running on a large text
  macro::AddStatusItems(L);      // "● 正在录制宏", a long play's progress
  cli::AddStatusItems(L, ActiveDoc());  // a launcher (git, a terminal) waits for this tab to close
  update::AddStatusItems(L);            // a newer version, its download
  Doc* d = ActiveDoc();
  EditorGroup* g = ActiveGroup();
  if (int n = notes::NewCount(); n > 0) {  // review notes waiting to be handed over
    StatusItem it;
    it.icon = 0xEA6B;  // codicon "comment"
    it.text = Format(L"%d 条批注", n);
    it.tip = Format(L"%d 条审阅批注还没有发送。点击查看、发送到终端或复制", n);
    it.onClick = [] { cmds::Run(L"notes.list"); };
    L.push_back(it);
  }
  if (int n = g ? g->ConflictCount() : 0; n > 0) {
    // unresolved merge conflicts in the file being edited: always in sight, one click to the next
    StatusItem cf;
    cf.icon = ic::Warning;
    int at = g->ConflictIndexAtCaret();
    cf.text = at >= 0 ? Format(L"冲突 %d/%d", at + 1, n) : Format(L"%d 处冲突", n);
    cf.tip = L"此文件有未解决的合并冲突。点击跳到下一处 (Alt+F7)";
    cf.onClick = [] { cmds::Run(L"merge.nextConflict"); };
    L.push_back(cf);
  }
  if (d && g) {
    auto c = g->GetCursor();
    if (c.valid && d->kind != DocKind::Preview) {
      StatusItem pos;
      pos.text = Format(L"行 %s，列 %lld", FormatCount(c.line).c_str(), (long long)c.col);
      if (c.sel > 0) pos.text += c.selLines > 1 ? Format(L" (已选择 %lld 行)", (long long)c.selLines)
                                                : Format(L" (已选择 %lld)", (long long)c.sel);
      if (c.carets > 1) pos.text = Format(L"%lld 个选区", (long long)c.carets);
      pos.tip = L"转到行/列";
      pos.onClick = [] { cmds::Run(L"workbench.gotoLine"); };
      R.push_back(pos);
    }
    mdedit::AddStatusItems(R, g, d);  // Markdown: word count
    if (g->hex->Visible() && g->hex->Current() == d) g->hex->StatusItems(R);  // offset, selection, byte, size
    imgcmp::AddStatusItems(R, g, d);
    if (g->PdfActive()) g->pdf->StatusItems(R);  // page, selection, size, zoom
    if (g->img->Visible() && g->img->Current() == d) {
      auto in = g->img->GetInfo();
      if (in.ok) {
        StatusItem dim;
        dim.icon = ic::FileMedia;
        dim.text = Format(L"%d × %d", in.w, in.h);
        if (in.frames > 1) dim.text += Format(L" · %d 帧", in.frames);
        dim.tip = in.format + (in.svg ? L" (CSS 像素)" : L"") + (in.frames > 1 ? L"，仅显示第一帧" : L"");
        R.push_back(dim);
      }
      if (d->kind == DocKind::Image && d->size) {
        StatusItem sz;
        sz.text = FormatSize(d->size);
        sz.tip = L"文件大小";
        R.push_back(sz);
      }
      if (in.ok) {
        StatusItem zm;
        zm.text = Format(L"%d%%", (int)std::lround(in.zoom * 100)) + (in.fit ? L" (适应)" : L"");
        zm.tip = L"缩放 (滚轮缩放，拖动平移，双击切换适应/100%)";
        zm.onClick = [g] { g->img->ZoomMenu(); };
        R.push_back(zm);
      }
    }
    if (d->kind == DocKind::Huge && d->huge) {
      StatusItem hm;
      hm.icon = ic::Database;
      if (d->huge->Indexed()) hm.text = L"大文件 · " + FormatCount(d->huge->LineCount()) + L" 行";
      else hm.text = Format(L"正在索引 %d%%", (int)(d->huge->Progress() * 100));
      hm.tip = L"大文件模式：" + FormatSize(d->size) + L"，按需读取和解码（不锁定文件）";
      R.push_back(hm);
    }
    if (d->kind == DocKind::Text && !d->binary) {
      StatusItem ind;
      ind.text = d->tabSpaces ? Format(L"空格: %d", d->tabWidth) : Format(L"制表符长度: %d", d->tabWidth);
      ind.tip = L"选择缩进";
      ind.onClick = [this] { IndentMenu(); };
      R.push_back(ind);
    }
    if ((d->kind == DocKind::Text || d->kind == DocKind::Huge) && !d->binary && !d->IsVirtual()) {
      StatusItem enc;
      enc.text = EncName(d->fmt);
      enc.tip = L"选择编码";
      enc.onClick = [this] { EncodingMenu(); };
      R.push_back(enc);
      StatusItem eol;
      eol.text = EolName(d->fmt.eol);
      eol.tip = L"选择行尾序列";
      eol.onClick = [this] { EolMenu(); };
      R.push_back(eol);
    }
    if (d->kind == DocKind::Text || d->kind == DocKind::Diff) {
      StatusItem lang;
      lang.text = d->kind == DocKind::Diff ? L"Diff" : (d->lang ? d->lang->name : L"纯文本");
      if (d->plain) lang.text += L" (无高亮)";
      lang.tip = L"选择语言模式";
      lang.onClick = [] { cmds::Run(L"workbench.changeLanguage"); };
      R.push_back(lang);
    }
  }
  autosave::AddStatusItems(R, d);  // (auto-save on: a quiet icon; paused or failing: a warning)
  logview::AddStatusItems(L, R, d);  // following the end of a log; a line filter running / shown
  csvview::AddStatusItems(L, R, d);  // CSV: the caret column, the delimiter; a table: row / column
  if (editorZoom != 0) {
    StatusItem z;
    z.icon = ic::TextSize;
    z.text = Format(L"%+d", editorZoom);
    z.tip = L"重置缩放 (Ctrl+0)";
    z.onClick = [this] { ApplyZoom(-editorZoom); };
    R.push_back(z);
  }
  StatusItem bell;
  bell.icon = ic::Gear;
  bell.tip = L"管理";
  bell.onClick = [this] {
    POINT p;
    GetCursorPos(&p);
    ShowMainMenu(p.x, p.y);
  };
  R.push_back(bell);
  for (auto& it : R) it.right = true;
  status->Invalidate();
}

void Workbench::IndentMenu() {
  EditorGroup* g = ActiveGroup();
  Doc* d = ActiveDoc();
  if (!g || !d) return;
  HMENU m = CreatePopupMenu();
  for (int w : {2, 4, 8}) {
    AppendMenuW(m, MF_STRING | (d->tabSpaces && d->tabWidth == w ? MF_CHECKED : 0), 10 + w, Format(L"空格缩进: %d", w).c_str());
  }
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  for (int w : {2, 4, 8}) {
    AppendMenuW(m, MF_STRING | (!d->tabSpaces && d->tabWidth == w ? MF_CHECKED : 0), 20 + w, Format(L"制表符缩进: %d", w).c_str());
  }
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_BOTTOMALIGN, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd > 10 && cmd < 20) g->SetIndent(true, cmd - 10);
  else if (cmd > 20) g->SetIndent(false, cmd - 20);
  UpdateStatus();
}

// The settings people actually change, as a list: Enter flips a switch (and the list stays open on the same
// row, so several can be changed in one go), or asks for a value. Everything applies at once. The rest lives
// in glance.ini, which the last row opens.
void Workbench::SettingsMenu(int selected) {
  std::vector<PickItem> items;
  auto row = [&](const wstring& label, const wstring& value, const wstring& detail, std::function<void()> act,
                 bool group = false) {
    PickItem it;
    it.label = label;
    it.desc = detail;  // muted, after the label
    it.detail = value;  // right-aligned
    it.separatorAbove = group;
    int index = (int)items.size();
    it.accept = [this, act = std::move(act), index] {
      act();
      SettingsMenu(index);
    };
    items.push_back(std::move(it));
  };
  // a switch stored as a bool; `apply` makes it take effect in what is already open
  auto toggle = [&](const wstring& label, const wchar_t* sec, const wchar_t* key, bool def, const wstring& detail,
                    std::function<void(bool)> apply = nullptr, bool group = false) {
    bool on = settings::GetBool(sec, key, def);
    row(label, on ? L"开" : L"关", detail,
        [sec, key, on, apply = std::move(apply)] {
          settings::SetBool(sec, key, !on);
          if (apply) apply(!on);
        },
        group);
  };
  wstring theme = settings::Get(L"workbench", L"theme", L"auto");
  row(L"颜色主题", theme == L"dark" ? L"深色" : theme == L"light" ? L"浅色" : L"跟随系统", L"在 跟随系统 / 浅色 / 深色 之间切换",
      [this, theme] {
        wstring next = theme == L"auto" ? L"light" : theme == L"light" ? L"dark" : L"auto";
        settings::Set(L"workbench", L"theme", next);
        SetTheme(next == L"auto" ? SystemPrefersDark() : next == L"dark");
      });
  toggle(L"自动换行", L"editor", L"wordWrap", false, L"过长的行折到下一行显示 (Alt+Z)", [this](bool on) {
    for (auto& g : groups_) g->SetWrap(on);
  }, true);
  toggle(L"显示空白字符", L"editor", L"renderWhitespace", false, L"用淡色的点和箭头标出缩进里的空格与制表符", [this](bool on) {
    for (auto& g : groups_) g->sci(SCI_SETVIEWWS, on ? SCWS_VISIBLEONLYININDENT : SCWS_INVISIBLE);
  });
  toggle(L"面包屑", L"editor", L"breadcrumbs", true, L"标签下方显示文件路径和光标所在的符号，点击可切换文件或跳转",
         [](bool on) { Breadcrumbs::SetEnabled(on); });
  toggle(L"粘性滚动", L"editor", L"stickyScroll", true, L"滚动时把所在的类、函数、代码块的首行固定在编辑器顶部，点击可跳转",
         [](bool on) { StickyScroll::SetEnabled(on); });
  toggle(L"自动补全括号和引号", L"editor", L"autoClosingBrackets", true, L"输入左括号或引号时补上右半边");
  toggle(L"输入时显示建议", L"editor", L"quickSuggestions", true, L"关闭后仍可用 Ctrl+Space 手动触发");
  toggle(L"参数提示", L"editor", L"parameterHints", true, L"输入函数调用的参数时显示它的签名；关闭后仍可用 Ctrl+Shift+Space 手动触发");
  toggle(L"按含义着色", L"editor", L"semanticHighlighting", true, L"按名字指向的声明区分函数、类型、变量、属性和常量；关闭后只按名字判断", [this](bool) {
    for (auto& g : groups_) g->RefreshSemantic();
  });
  toggle(L"单击以预览方式打开", L"workbench", L"previewTabs", true, L"单击文件复用同一个预览标签，双击或编辑后固定");
  toggle(L"在编辑器中显示问题", L"problems", L"showInEditor", true, L"任务输出里的错误和警告: 波浪线、行号旁的图标、悬停说明",
         [](bool on) { diag::SetEnabled(on); });
  row(L"自动保存", autosave::ModeLabel(autosave::GetMode()), L"在 关 / 延迟后 / 焦点改变时 / 窗口切换时 之间切换；自动保存不格式化", [] {
    autosave::Mode m = autosave::GetMode();
    autosave::SetMode(m == autosave::Mode::OnWindowChange ? autosave::Mode::Off : (autosave::Mode)((int)m + 1));
  }, true);
  toggle(L"保存时格式化", L"format", L"onSave", false, L"用项目配置的格式化工具 (prettier、clang-format、ruff…)；没有配置时照常保存");
  toggle(L"保存时删除行尾空白", L"files", L"trimTrailingWhitespace", false, L"");
  toggle(L"保存时在文件末尾补换行", L"files", L"insertFinalNewline", false, L"");
  toggle(L"保存时删除末尾多余空行", L"files", L"trimFinalNewlines", false, L"");
  toggle(L"备份未保存的修改", L"files", L"backupUnsaved", true, L"崩溃或断电后，下次打开同一文件夹时恢复", [this](bool on) {
    if (on) SetTimer(hwnd, TIMER_BACKUP, 3000, nullptr);
    else BackupUnsaved();  // with the setting off this removes what was kept so far
  });
  toggle(L"切换文件时在文件树中定位", L"explorer", L"autoReveal", true, L"", nullptr, true);
  toggle(L"拖放移动文件前确认", L"explorer", L"confirmDragAndDrop", true, L"");
  toggle(L"在编辑器边栏标出未提交的更改", L"scm", L"diffDecorations", true, L"", [this](bool) {
    if (groups_.empty()) return;
    for (auto& d : docs_)
      if (d->kind == DocKind::Text && !d->path.empty()) groups_[0]->RefreshGitBase(d.get());
  }, true);
  toggle(L"跟踪其他程序改动的文件（变更审阅）", L"review", L"enabled", true, L"终端里的工具或脚本改过的文件列在“变更审阅”视图",
         [this](bool on) {
           if (on) {
             reviewSeeded_ = false;
             review::Open(root);
           } else {
             review::Close();
           }
           reviewView->Invalidate();
         });
  toggle(L"本地历史", L"history", L"enabled", true, L"保存或其他程序改动文件时记下各个版本，可比较、还原，或恢复已删除的文件",
         [](bool on) { lhist::SetEnabled(on); });
  {  // Markdown: where pasted images are saved (mdedit.cpp)
    wstring f = Trim(settings::Get(L"markdown", L"pasteImageFolder", L"auto"));
    bool custom = !f.empty() && !IEq(f, L"auto") && !IEq(f, L"docname") && !IEq(f, L"same");
    wstring shown = custom ? f : IEq(f, L"docname") ? L"<文件名>.assets 文件夹" : IEq(f, L"same") ? L"文档所在文件夹" : L"assets 文件夹";
    row(L"Markdown: 粘贴图片保存到", shown,
        L"在 assets / <文件名>.assets / 文档所在文件夹 之间切换",
        [f, custom] {
          wstring next = custom || IEq(f, L"same") ? L"auto" : IEq(f, L"docname") ? L"same" : L"docname";
          settings::Set(L"markdown", L"pasteImageFolder", next);
        },
        true);
  }
  toggle(L"Markdown: 显示网络图片", L"markdown", L"remoteImages", true, L"预览时下载 http(s) 图片；关闭后只显示带链接的占位",
         [this](bool on) {
           mdnet::SetEnabled(on);
           for (auto& g : groups_)
             if (g->md) g->md->Reparse();
         }, true);
  toggle(L"终端: 选中即复制", L"terminal", L"copyOnSelect", false, L"", nullptr, true);
  toggle(L"终端: 响铃或任务结束时提醒", L"terminal", L"attention", true, L"窗口不在前台时闪烁任务栏按钮，并标记对应的终端标签", nullptr, true);
  {
    int size = settings::GetInt(L"terminal", L"fontSize", 13);
    PickItem it;
    it.label = L"终端: 字号";
    it.desc = L"7 – 40";
    it.detail = std::to_wstring(size);
    int index = (int)items.size();
    it.accept = [this, size, index] {
      quick->OpenInput(L"终端字号 (7 – 40)", std::to_wstring(size), [this, index](const wstring& text) {
        int v = _wtoi(Trim(text).c_str());
        if (v >= 7 && v <= 40) {
          settings::SetInt(L"terminal", L"fontSize", v);
          terminal->ApplyZoom(editorZoom / 2);
        } else {
          Notify(L"字号需要是 7 到 40 之间的整数。", 1);
        }
        SettingsMenu(index);
      });
    };
    items.push_back(std::move(it));
  }
  toggle(L"自动检查更新", L"update", L"check", update::AutoDefault(), L"每天最多向 GitHub 查询一次最新版本；只提示，不会自己安装", nullptr, true);
  {
    PickItem it;
    it.label = L"打开设置文件 (glance.ini)";
    it.desc = L"其余设置（终端 Shell、字体、审阅范围等）直接在文件里修改";
    it.separatorAbove = true;
    it.accept = [this] { OpenFile(settings::Path()); };
    items.push_back(std::move(it));
  }
  int start = std::clamp(selected, 0, (int)items.size() - 1);
  quick->OpenList(L"设置（回车切换或修改，Esc 关闭）", std::move(items), start);
}

void Workbench::EolMenu() {
  EditorGroup* g = ActiveGroup();
  Doc* d = ActiveDoc();
  if (!g || !d || d->kind != DocKind::Text) return;
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | (d->fmt.eol == SC_EOL_CRLF ? MF_CHECKED : 0), 1, L"CRLF (Windows)");
  AppendMenuW(m, MF_STRING | (d->fmt.eol == SC_EOL_LF ? MF_CHECKED : 0), 2, L"LF (Unix)");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_BOTTOMALIGN, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd == 1) g->SetEol(SC_EOL_CRLF);
  else if (cmd == 2) g->SetEol(SC_EOL_LF);
  UpdateStatus();
}

void Workbench::EncodingMenu() {
  Doc* d = ActiveDoc();
  EditorGroup* g = ActiveGroup();
  if (!d || !g || d->path.empty()) return;
  struct E {
    const wchar_t* name;
    Enc enc;
    UINT cp;
  };
  static const E encs[] = {{L"UTF-8", Enc::UTF8, CP_UTF8},
                           {L"UTF-8 with BOM", Enc::UTF8BOM, CP_UTF8},
                           {L"UTF-16 LE", Enc::UTF16LE, 1200},
                           {L"UTF-16 BE", Enc::UTF16BE, 1201},
                           {L"GBK (简体中文)", Enc::ANSI, 936},
                           {L"GB18030", Enc::ANSI, 54936},
                           {L"Big5 (繁体中文)", Enc::ANSI, 950},
                           {L"Shift-JIS (日文)", Enc::ANSI, 932},
                           {L"EUC-JP (日文)", Enc::ANSI, 20932},
                           {L"EUC-KR (韩文)", Enc::ANSI, 949},
                           {L"Windows-1252 (西欧)", Enc::ANSI, 1252}};
  HMENU m = CreatePopupMenu(), reopen = CreatePopupMenu(), save = CreatePopupMenu();
  for (int i = 0; i < (int)std::size(encs); i++) {
    bool cur = d->fmt.enc == encs[i].enc && (encs[i].enc != Enc::ANSI || d->fmt.cp == encs[i].cp);
    AppendMenuW(reopen, MF_STRING | (cur ? MF_CHECKED : 0), 100 + i, encs[i].name);
    AppendMenuW(save, MF_STRING | (cur ? MF_CHECKED : 0), 200 + i, encs[i].name);
  }
  bool huge = d->kind == DocKind::Huge;
  AppendMenuW(m, MF_POPUP | (huge ? MF_GRAYED : 0), (UINT_PTR)reopen, L"通过编码重新打开");
  AppendMenuW(m, MF_POPUP | (huge || d->readOnly ? MF_GRAYED : 0), (UINT_PTR)save, L"通过编码保存");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_BOTTOMALIGN, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd >= 100 && cmd < 200) {
    const E& e = encs[cmd - 100];
    if (d->dirty && Ask(L"重新打开将丢弃未保存的更改，是否继续？", MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;
    string raw;
    if (!ReadAll(d->path, raw)) {
      Notify(L"无法读取文件: " + LastErrorText(), 2);
      return;
    }
    TextFormat f = d->fmt;
    f.enc = e.enc;
    f.cp = e.cp;
    ReplaceDocText(d, ToUtf8(raw.data(), raw.size(), f), true);
    d->fmt = f;
    d->dirty = false;
    DocChanged(d);
    Notify(L"已使用 " + wstring(e.name) + L" 重新打开");
  } else if (cmd >= 200) {
    const E& e = encs[cmd - 200];
    d->fmt.enc = e.enc;
    d->fmt.cp = e.cp;
    g->Save(d, false);
    UpdateStatus();
  }
}

void TellNoMemory(const wchar_t* what) {
  if (g_wb) g_wb->Notify((what ? what : L"操作没有完成") + wstring(L": ") + kNoMemText, 2);
}

void Workbench::Notify(const wstring& msg, int level) {
  if (status) status->SetMessage(msg, level, level ? 9000 : 4500);
}

int Workbench::Ask(const wstring& text, UINT flags) { return MessageBoxW(hwnd, text.c_str(), L"Glance", flags); }

// ---------------------------------------------------------------- prompt dialog
namespace {
struct PromptState {
  bool done = false, ok = false;
  HWND edit = nullptr;
  wstring value;
  DlgScale scale;
};
LRESULT CALLBACK PromptProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  auto* st = (PromptState*)GetWindowLongPtrW(h, GWLP_USERDATA);
  switch (m) {
    case WM_DPICHANGED:
      if (st) st->scale.OnDpiChanged(h, w, l);
      return 0;
    case WM_COMMAND:
      if (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL) {
        if (st) {
          st->ok = LOWORD(w) == IDOK;
          int n = GetWindowTextLengthW(st->edit);
          st->value.assign(n, 0);
          GetWindowTextW(st->edit, st->value.data(), n + 1);
          st->done = true;
        }
        return 0;
      }
      break;
    case WM_CLOSE:
      if (st) st->done = true;
      return 0;
    case WM_CTLCOLOREDIT:
      SetTextColor((HDC)w, CR(g_theme.fg));
      SetBkColor((HDC)w, CR(g_theme.inputBg));
      return (LRESULT)InputBrush();
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORDLG: {
      static HBRUSH br;
      static COLORREF brc;
      COLORREF c = CR(g_theme.sideBg);
      if (!br || brc != c) {
        if (br) DeleteObject(br);
        br = CreateSolidBrush(c);
        brc = c;
      }
      SetTextColor((HDC)w, CR(g_theme.fg));
      SetBkColor((HDC)w, c);
      return (LRESULT)br;
    }
    case WM_ERASEBKGND: {
      RECT rc;
      GetClientRect(h, &rc);
      HBRUSH b = CreateSolidBrush(CR(g_theme.sideBg));
      FillRect((HDC)w, &rc, b);
      DeleteObject(b);
      return 1;
    }
  }
  return DefWindowProcW(h, m, w, l);
}
}  // namespace

bool Workbench::Prompt(const wstring& title, const wstring& label, wstring& value) {
  static bool reg = false;
  if (!reg) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = job::UiProc<PromptProc>;
    wc.hInstance = g_hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"GlancePrompt";
    RegisterClassW(&wc);
    reg = true;
  }
  PromptState st;
  st.value = value;
  st.scale.dpi = dpi;
  auto P = [&](int v) { return st.scale.P(v); };
  RECT wr;
  GetWindowRect(hwnd, &wr);
  RECT rc{0, 0, P(420), P(132)};
  // (the frame is the monitor's: with --test-dpi only the contents follow the test scale)
  AdjustWindowRectExForDpi(&rc, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME, GetDpiForWindow(hwnd));
  int w = rc.right - rc.left, h = rc.bottom - rc.top;
  int x = wr.left + (wr.right - wr.left - w) / 2, y = wr.top + P(120);
  HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"GlancePrompt", title.c_str(), WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, w,
                             h, hwnd, nullptr, g_hInst, nullptr);
  SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)&st);
  ApplyWindowDark(dlg, g_theme.dark);
  auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id) {
    return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, dlg, (HMENU)(INT_PTR)id, g_hInst, nullptr);
  };
  HWND lbl = st.scale.Add(make(L"STATIC", label.c_str(), 0, 0), 16, 14, 388, 20);
  st.edit = st.scale.Add(make(L"EDIT", value.c_str(), WS_TABSTOP | ES_AUTOHSCROLL, 100), 16, 40, 388, 26, false, 4);
  CentreEditLine(st.edit, true);
  HWND ok = st.scale.Add(make(L"BUTTON", L"确定", WS_TABSTOP | BS_DEFPUSHBUTTON, IDOK), 224, 86, 86, 28);
  HWND cancel = st.scale.Add(make(L"BUTTON", L"取消", WS_TABSTOP, IDCANCEL), 318, 86, 86, 28);
  for (HWND c : {lbl, st.edit, ok, cancel})
    if (g_theme.dark) SetWindowTheme(c, L"DarkMode_Explorer", nullptr);
  // select the name part (before the extension) like VSCode's rename
  size_t dot = value.rfind(L'.');
  SendMessageW(st.edit, EM_SETSEL, 0, dot != wstring::npos && dot > 0 ? (LPARAM)dot : -1);
  EnableWindow(hwnd, FALSE);
  ShowWindow(dlg, SW_SHOW);
  SetFocus(st.edit);
  MSG msg;
  while (!st.done && GetMessageW(&msg, nullptr, 0, 0)) {
    if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
      SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
      continue;
    }
    if (!IsDialogMessageW(dlg, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  EnableWindow(hwnd, TRUE);
  DestroyWindow(dlg);
  SetActiveWindow(hwnd);
  if (msg.message == WM_QUIT) PostQuitMessage((int)msg.wParam);
  if (st.ok) value = st.value;
  return st.ok;
}

// ---------------------------------------------------------------- theme / zoom / menu
void Workbench::SetTheme(bool dark) {
  LoadTheme(dark);
  LoadDarkApi();
  if (pSetPreferredAppMode) pSetPreferredAppMode(dark ? 2 : 3);
  if (pFlushMenuThemes) pFlushMenuThemes();
  ApplyWindowDark(hwnd, dark);
  ResetThemeBrushes();
  for (auto& g : groups_) g->ApplyTheme();
  terminal->ApplyTheme();
  RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
}

void Workbench::ApplyZoom(int delta) {
  int z = std::clamp(editorZoom + delta, -6, 24);
  if (z == editorZoom) return;
  editorZoom = z;
  for (auto& g : groups_) g->ApplyTheme();
  terminal->ApplyZoom(editorZoom / 2);
  settings::SetInt(L"editor", L"zoom", editorZoom);
  UpdateStatus();
}

void Workbench::ShowMainMenu(int x, int y) {
  struct Item {
    const wchar_t* id;
  };
  HMENU m = CreatePopupMenu();
  int idx = 1;
  std::vector<wstring> ids;
  auto add = [&](HMENU menu, const wchar_t* id) {
    Command* c = cmds::Find(id);
    if (!c) return;
    wstring label = c->title + (c->keys.empty() ? L"" : L"\t" + c->keys);
    bool enabled = !c->when || c->when();
    AppendMenuW(menu, MF_STRING | (enabled ? 0 : MF_GRAYED), idx++, label.c_str());
    ids.push_back(id);
  };
  auto sep = [&](HMENU menu) { AppendMenuW(menu, MF_SEPARATOR, 0, nullptr); };
  add(m, L"workbench.showCommands");
  add(m, L"workbench.quickOpen");
  sep(m);
  add(m, L"file.new");
  add(m, L"file.open");
  add(m, L"workbench.newWindow");
  add(m, L"file.openFolder");
  add(m, L"file.openFolderNewWindow");
  HMENU recent = CreatePopupMenu();
  auto folders = settings::GetList(L"recent", L"folder");
  std::vector<wstring> recentPaths;
  for (auto& f : folders) {
    AppendMenuW(recent, MF_STRING, 1000 + (int)recentPaths.size(), f.c_str());
    recentPaths.push_back(f);
  }
  if (folders.empty()) AppendMenuW(recent, MF_STRING | MF_GRAYED, 0, L"(无)");
  AppendMenuW(m, MF_POPUP, (UINT_PTR)recent, L"打开最近的文件夹");
  add(m, L"file.closeFolder");
  sep(m);
  add(m, L"file.save");
  add(m, L"file.saveAs");
  add(m, L"file.saveAll");
  add(m, L"file.print");
  sep(m);
  HMENU view = CreatePopupMenu();
  add(view, L"view.explorer");
  add(view, L"view.search");
  add(view, L"view.scm");
  add(view, L"view.outline");
  add(view, L"view.references");
  add(view, L"view.toggleSidebar");
  add(view, L"terminal.toggle");
  sep(view);
  add(view, L"editor.toggleWordWrap");
  add(view, L"view.zoomIn");
  add(view, L"view.zoomOut");
  add(view, L"view.zoomReset");
  add(view, L"view.fullScreen");
  AppendMenuW(m, MF_POPUP, (UINT_PTR)view, L"查看");
  HMENU gitm = CreatePopupMenu();
  add(gitm, L"git.commit");
  add(gitm, L"git.pull");
  add(gitm, L"git.push");
  add(gitm, L"git.fetch");
  add(gitm, L"git.checkout");
  add(gitm, L"git.log");
  AppendMenuW(m, MF_POPUP, (UINT_PTR)gitm, L"Git");
  HMENU taskm = CreatePopupMenu();
  add(taskm, L"tasks.run");
  add(taskm, L"tasks.rerun");
  add(taskm, L"tasks.build");
  add(taskm, L"tasks.test");
  add(taskm, L"tasks.kill");
  sep(taskm);
  add(taskm, L"problems.show");
  add(taskm, L"problems.next");
  add(taskm, L"problems.previous");
  add(taskm, L"problems.toggleInEditor");
  sep(taskm);
  add(taskm, L"tasks.configure");
  AppendMenuW(m, MF_POPUP, (UINT_PTR)taskm, L"任务");
  sep(m);
  add(m, L"view.toggleTheme");
  add(m, L"workbench.settings");
  add(m, L"help.keybindings");
  add(m, L"help.checkUpdate");
  add(m, L"help.about");
  sep(m);
  add(m, L"app.exit");
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_BOTTOMALIGN, x, y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd >= 1000 && cmd < 1000 + (int)recentPaths.size()) OpenFolder(recentPaths[cmd - 1000]);
  else if (cmd >= 1 && cmd <= (int)ids.size()) cmds::Run(ids[cmd - 1]);
}

// ---------------------------------------------------------------- commands
void Workbench::RegisterCommands() {
  auto G = [this] { return ActiveGroup(); };
  auto hasDoc = [this] { return ActiveDoc() != nullptr; };
  auto textDoc = [this] {
    Doc* d = ActiveDoc();
    return d && (d->kind == DocKind::Text || d->kind == DocKind::Diff) && d->sdoc && !d->binary;
  };
  auto editable = [this] {
    Doc* d = ActiveDoc();
    return d && d->kind == DocKind::Text && d->sdoc && !d->readOnly;
  };
  auto repo = [] { return git::Current()->repo; };

  cmds::Add(L"workbench.showCommands", L"显示所有命令", L"Ctrl+Shift+P", [this] { quick->Open(L">"); }, nullptr, true);
  cmds::Add(L"workbench.showCommandsF1", L"显示所有命令", L"F1", [this] { quick->Open(L">"); }, nullptr, true).palette = false;
  cmds::Add(L"workbench.quickOpen", L"转到文件...", L"Ctrl+P", [this] { quick->Open(L""); }, nullptr, true);
  cmds::Add(L"workbench.gotoLine", L"转到行/列...", L"Ctrl+G", [this] {
    Doc* d = ActiveDoc();
    if (d && d->kind == DocKind::Hex && ActiveGroup()->hex->Current() == d) return ActiveGroup()->hex->PromptGoto();  // 转到偏移量
    if (csvview::GotoPrompt(ActiveGroup())) return;  // 转到行 (a table)
    quick->Open(L":");
  }, hasDoc);
  cmds::Add(L"file.new", L"新建文本文件", L"Ctrl+N", [this] { NewFile(); });
  cmds::Add(L"file.open", L"打开文件...", L"Ctrl+O", [this] { OpenFileDialog(); });
  cmds::Add(L"file.openFolder", L"打开文件夹...", L"Ctrl+K Ctrl+O", [this] { OpenFolderDialog(); });
  cmds::Add(L"file.openFolderNewWindow", L"在新窗口中打开文件夹...", L"", [this] { OpenFolderDialog(true); });
  cmds::Add(L"workbench.newWindow", L"新建窗口", L"Ctrl+Shift+N", [this] { NewWindow(); });
  cmds::Add(L"file.closeFolder", L"关闭文件夹", L"Ctrl+K F", [this] { CloseFolder(); }, [this] { return !root.empty(); });
  cmds::Add(L"file.openRecent", L"打开最近的文件夹...", L"Ctrl+R", [this] {
    std::vector<PickItem> items;
    for (auto& f : settings::GetList(L"recent", L"folder")) {
      PickItem it;
      it.icon = ic::Folder;
      it.label = PathName(f);
      it.desc = f;
      it.accept = [this, f] { OpenFolder(f); };
      items.push_back(it);
    }
    quick->OpenList(L"选择要打开的最近文件夹", std::move(items));
  });
  // (format on save: the formatter runs first, then saves; false: nothing to format, save now)
  cmds::Add(L"file.save", L"保存", L"Ctrl+S", [this, G] {
    if (!formatter::SaveFormatted(Share(ActiveDoc()))) G()->Save(ActiveDoc(), false);
  }, hasDoc, true);
  cmds::Add(L"file.saveAs", L"另存为...", L"Ctrl+Shift+S", [this, G] { G()->Save(ActiveDoc(), true); }, hasDoc);
  cmds::Add(L"file.saveAll", L"全部保存", L"Ctrl+K S", [this] {
    if (formatter::OnSaveEnabled()) formatter::SaveAll();
    else SaveAll();
  });
  cmds::Add(L"file.print", L"文件: 打印...", L"", [] { print::PrintActive(); }, [] { return print::CanPrint(); });
  cmds::Add(L"file.revert", L"还原文件", L"", [this, G] {
    if (Doc* d = ActiveDoc()) G()->Reload(d);
  }, editable);
  cmds::Add(L"file.toggleAutoSave", L"文件: 切换自动保存", L"", [] { autosave::Toggle(); });
  cmds::Add(L"file.autoSaveMode", L"文件: 自动保存方式...", L"", [] { autosave::PickMode(); });
  cmds::Add(L"editor.openAsHex", L"以十六进制打开", L"", [this] { hexview::OpenAsHex(ActiveDoc()->path); }, [this] {
    Doc* d = ActiveDoc();
    return d && !d->path.empty() && (d->kind == DocKind::Text || d->kind == DocKind::Huge || d->kind == DocKind::Image || d->kind == DocKind::Pdf);
  });
  // While the file tree has the focus these act on its selection (the keys shown in its context menu).
  auto treeFocus = [this] { return explorer && explorer->HasFocus() && !root.empty(); };
  cmds::Add(L"file.revealInExplorer", L"在文件资源管理器中显示", L"Shift+Alt+R", [this, treeFocus] {
    if (treeFocus()) return explorer->RevealSelected();
    Doc* d = ActiveDoc();
    if (d && !d->path.empty()) RevealInExplorer(d->path);
    else if (!root.empty()) RevealInExplorer(root);
  });
  cmds::Add(L"file.copyPath", L"复制活动文件的路径", L"Shift+Alt+C", [this, treeFocus] {
    if (treeFocus()) return explorer->CopySelectedPaths(false);
    Doc* d = ActiveDoc();
    if (d && !d->path.empty()) SetClipboardText(hwnd, d->path);
  }, [hasDoc, treeFocus] { return treeFocus() || hasDoc(); });
  cmds::Add(L"file.copyRelativePath", L"复制活动文件的相对路径", L"Ctrl+K Ctrl+Shift+C", [this, treeFocus] {
    if (treeFocus()) return explorer->CopySelectedPaths(true);
    Doc* d = ActiveDoc();
    if (d && !d->path.empty()) SetClipboardText(hwnd, root.empty() ? d->path : PathRel(d->path, root));
  }, [hasDoc, treeFocus] { return treeFocus() || hasDoc(); });
  // context for an assistant: the tree selection (else the active file / the workspace root), see ExplorerView
  auto hasRoot = [this] { return explorer && !root.empty(); };
  cmds::Add(L"explorer.copyAsMarkdown", L"文件树: 复制所选内容为 Markdown (给助手)", L"", [this] { explorer->CopyContextMarkdown(); }, hasRoot);
  cmds::Add(L"explorer.copyTree", L"文件树: 复制目录结构 (树形文本)", L"", [this] { explorer->CopyContextTree(); }, hasRoot);
  cmds::Add(L"explorer.reveal", L"在资源管理器视图中显示活动文件", L"", [this] {
    Doc* d = ActiveDoc();
    if (d && !d->path.empty()) {
      ShowSideView(SideView::Explorer, false, false);
      explorer->Reveal(d->path);
    }
  }, hasDoc);
  cmds::Add(L"explorer.newFile", L"新建文件 (资源管理器)", L"", [this] {
    ShowSideView(SideView::Explorer, false, false);
    explorer->NewEntry(false);
  }, [this] { return !root.empty(); });
  cmds::Add(L"explorer.newFolder", L"新建文件夹 (资源管理器)", L"", [this] {
    ShowSideView(SideView::Explorer, false, false);
    explorer->NewEntry(true);
  }, [this] { return !root.empty(); });

  // editors
  cmds::Add(L"editor.close", L"关闭编辑器", L"Ctrl+W", [this, G] {
    EditorGroup* g = G();
    if (g->active >= 0) g->CloseTab(g->active);
    else if (groups_.size() > 1) CloseGroup(g);
  }, nullptr, true);
  cmds::Add(L"editor.closeF4", L"关闭编辑器", L"Ctrl+F4", [this, G] {
    EditorGroup* g = G();
    if (g->active >= 0) g->CloseTab(g->active);
  }).palette = false;
  cmds::Add(L"editor.closeAll", L"关闭所有编辑器", L"Ctrl+K Ctrl+W", [this] {
    for (int i = (int)groups_.size() - 1; i >= 0; i--)
      if (!groups_[i]->CloseAll(true)) return;
  });
  cmds::Add(L"editor.closeOthers", L"关闭其他编辑器", L"", [this, G] { G()->CloseOthers(G()->active); }, hasDoc);
  cmds::Add(L"editor.reopenClosed", L"重新打开已关闭的编辑器", L"Ctrl+Shift+T", [this] {
    while (!closed_.empty()) {
      wstring p = closed_.back();
      closed_.pop_back();
      if (IsFile(p) && !FindDoc(p)) {
        OpenFile(p);
        return;
      }
    }
  });
  cmds::Add(L"editor.nextTab", L"打开下一个编辑器", L"Ctrl+Tab", [G] { G()->NextTab(1); }, hasDoc).palette = false;
  cmds::Add(L"editor.prevTab", L"打开上一个编辑器", L"Ctrl+Shift+Tab", [G] { G()->NextTab(-1); }, hasDoc).palette = false;
  cmds::Add(L"editor.nextTab2", L"打开下一个编辑器", L"Ctrl+PageDown", [G] { G()->NextTab(1); }, hasDoc);
  cmds::Add(L"editor.prevTab2", L"打开上一个编辑器", L"Ctrl+PageUp", [G] { G()->NextTab(-1); }, hasDoc);
  cmds::Add(L"editor.keepOpen", L"保持编辑器打开 (固定预览)", L"Ctrl+K Enter", [G] { G()->PinPreview(); }, hasDoc);
  cmds::Add(L"editor.split", L"向右拆分编辑器", L"Ctrl+\\", [this] { SplitEditor(true); });
  cmds::Add(L"editor.focusGroup1", L"聚焦到第一编辑器组", L"Ctrl+1", [this] {
    SetActiveGroup(groups_[0].get());
    FocusActiveEditor();
  });
  cmds::Add(L"editor.focusGroup2", L"聚焦到第二编辑器组", L"Ctrl+2", [this] {
    if (groups_.size() < 2) SplitEditor(true);
    else {
      SetActiveGroup(groups_[1].get());
      FocusActiveEditor();
    }
  });
  cmds::Add(L"editor.closeGroup", L"关闭编辑器组", L"", [this] {
    if (groups_.size() > 1) CloseGroup(ActiveGroup());
  }, [this] { return groups_.size() > 1; });

  // find
  cmds::Add(L"editor.find", L"查找", L"Ctrl+F", [G] { G()->Find(false); }, hasDoc);
  cmds::Add(L"editor.replace", L"替换", L"Ctrl+H", [G] { G()->Find(true); }, hasDoc);
  cmds::Add(L"editor.findNext", L"查找下一个", L"F3", [G] { G()->FindNext(1); }, hasDoc);
  cmds::Add(L"editor.findPrev", L"查找上一个", L"Shift+F3", [G] { G()->FindNext(-1); }, hasDoc);
  cmds::Add(L"search.findInFiles", L"在文件中查找", L"Ctrl+Shift+F", [this] { ShowSideView(SideView::Search); }, nullptr, true);
  cmds::Add(L"search.replaceInFiles", L"在文件中替换", L"Ctrl+Shift+H", [this] {
    ShowSideView(SideView::Search);
    search->ShowReplace(true);
  }, nullptr, true);

  // code navigation
  auto codeDoc = [this] {
    Doc* d = ActiveDoc();
    return d && d->kind == DocKind::Text && d->sdoc && sym::Supported(d->lang);
  };
  cmds::Add(L"editor.goToDefinition", L"转到定义", L"F12", [G] { G()->GoToDefinition(); }, textDoc);
  cmds::Add(L"editor.findReferences", L"查找所有引用", L"Shift+F12", [this] { FindReferences(); }, textDoc);
  cmds::Add(L"editor.goToTypeDefinition", L"转到类型定义", L"", [G] { G()->GoToTypeDefinition(); }, textDoc);
  cmds::Add(L"editor.goToImplementation", L"转到实现", L"Ctrl+F12", [G] { G()->GoToImplementation(); }, textDoc);
  auto hierarchy = [this](RefsView::Mode mode, int dir) {
    if (refs->ShowHierarchy(mode, dir)) ShowSideView(SideView::References, false, true);
  };
  cmds::Add(L"editor.showCallHierarchy", L"显示调用层次结构", L"Shift+Alt+H", [hierarchy] { hierarchy(RefsView::Mode::Calls, -1); }, textDoc);
  cmds::Add(L"editor.showIncomingCalls", L"显示传入调用 (谁调用它)", L"", [hierarchy] { hierarchy(RefsView::Mode::Calls, 0); }, textDoc);
  cmds::Add(L"editor.showOutgoingCalls", L"显示传出调用 (它调用谁)", L"", [hierarchy] { hierarchy(RefsView::Mode::Calls, 1); }, textDoc);
  cmds::Add(L"editor.showTypeHierarchy", L"显示类型层次结构", L"", [hierarchy] { hierarchy(RefsView::Mode::Types, -1); }, textDoc);
  auto stepping = [this] { return refs && (refs->CanStep() || search->RenamePreview(false)); };
  cmds::Add(L"references.next", L"转到下一个引用", L"F4", [this] { if (!renaming::Step(1)) refs->Step(1); }, stepping);
  cmds::Add(L"references.previous", L"转到上一个引用", L"Shift+F4", [this] { if (!renaming::Step(-1)) refs->Step(-1); }, stepping);
  cmds::Add(L"references.history", L"最近查找过的引用...", L"", [this] { refs->ShowHistory(); }, [this] { return refs && refs->Any(); });
  cmds::Add(L"workbench.gotoSymbol", L"转到编辑器中的符号...", L"Ctrl+Shift+O", [this] { quick->Open(L"@"); }, codeDoc);
  cmds::Add(L"workbench.showAllSymbols", L"转到工作区中的符号...", L"Ctrl+T", [this] { quick->Open(L"#"); });
  cmds::Add(L"workbench.navigateBack", L"返回", L"Alt+Left", [this] { NavGo(-1); });
  cmds::Add(L"workbench.navigateForward", L"前进", L"Alt+Right", [this] { NavGo(1); });

  // editing
  cmds::Add(L"editor.toggleComment", L"切换行注释", L"Ctrl+/", [G] { G()->ToggleComment(); }, editable);
  cmds::Add(L"editor.copyLineDown", L"向下复制行", L"Shift+Alt+Down", [G] { G()->DuplicateLines(true); }, editable);
  cmds::Add(L"editor.copyLineUp", L"向上复制行", L"Shift+Alt+Up", [G] { G()->DuplicateLines(false); }, editable);
  cmds::Add(L"editor.moveLineUp", L"向上移动行", L"Alt+Up", [G] { G()->MoveLines(true); }, editable);
  cmds::Add(L"editor.moveLineDown", L"向下移动行", L"Alt+Down", [G] { G()->MoveLines(false); }, editable);
  cmds::Add(L"editor.deleteLines", L"删除行", L"Ctrl+Shift+K", [G] { G()->DeleteLines(); }, editable);
  cmds::Add(L"editor.selectNextOccurrence", L"将下一个查找匹配项添加到选择", L"Ctrl+D", [G] { G()->SelectNextOccurrence(); }, textDoc);
  cmds::Add(L"editor.selectAllOccurrences", L"选择所有匹配项", L"Ctrl+Shift+L", [G] { G()->SelectAllOccurrences(); }, textDoc);
  cmds::Add(L"editor.addCursorAbove", L"在上面添加光标", L"Ctrl+Alt+Up", [G] { G()->AddCaret(-1); }, textDoc);
  cmds::Add(L"editor.addCursorBelow", L"在下面添加光标", L"Ctrl+Alt+Down", [G] { G()->AddCaret(1); }, textDoc);
  cmds::Add(L"editor.expandLineSelection", L"展开行选择", L"Ctrl+L", [G] { G()->ExpandSelectionLine(); }, textDoc);
  cmds::Add(L"editor.fold", L"折叠", L"Ctrl+Shift+[", [G] { G()->Fold(true); }, textDoc);
  cmds::Add(L"editor.unfold", L"展开", L"Ctrl+Shift+]", [G] { G()->Fold(false); }, textDoc);
  cmds::Add(L"editor.foldAll", L"全部折叠", L"Ctrl+K Ctrl+0", [G] { G()->FoldAll(true); }, textDoc);
  cmds::Add(L"editor.unfoldAll", L"全部展开", L"Ctrl+K Ctrl+J", [G] { G()->FoldAll(false); }, textDoc);
  cmds::Add(L"editor.triggerSuggest", L"触发建议", L"Ctrl+Space", [G] { G()->TriggerSuggest(true); }, editable);
  cmds::Add(L"editor.triggerParameterHints", L"触发参数提示", L"Ctrl+Shift+Space", [G] { G()->SigTrigger(true); }, textDoc);
  cmds::Add(L"editor.rename", L"重命名符号", L"F2", [G] { G()->RenameSymbol(); },
            [editable, G] { return editable() && G()->EditorFocused(); });
  cmds::Add(L"editor.changeAll", L"更改所有匹配项", L"Ctrl+F2", [G] { G()->SelectAllOccurrences(); }, editable);
  cmds::Add(L"editor.blockComment", L"切换块注释", L"Shift+Alt+A", [G] { G()->ToggleBlockComment(); }, editable);
  cmds::Add(L"editor.insertLineAfter", L"在下面插入行", L"Ctrl+Enter", [G] { G()->InsertLine(false); }, editable);
  cmds::Add(L"editor.insertLineBefore", L"在上面插入行", L"Ctrl+Shift+Enter", [G] { G()->InsertLine(true); }, editable);
  cmds::Add(L"editor.jumpToBracket", L"转到括号", L"Ctrl+Shift+\\", [G] { G()->JumpToBracket(); }, textDoc);
  cmds::Add(L"editor.trimWhitespace", L"裁剪尾随空格", L"Ctrl+K Ctrl+X", [G] { G()->TrimTrailingWhitespace(); }, editable);
  cmds::Add(L"editor.joinLines", L"合并行", L"", [G] { G()->JoinLines(); }, editable);
  cmds::Add(L"editor.upperCase", L"转换为大写", L"", [G] { G()->TransformCase(0); }, editable);
  cmds::Add(L"editor.lowerCase", L"转换为小写", L"", [G] { G()->TransformCase(1); }, editable);
  cmds::Add(L"editor.titleCase", L"转换为词首字母大写", L"", [G] { G()->TransformCase(2); }, editable);
  cmds::Add(L"editor.sortAsc", L"按升序排列行", L"", [G] { G()->SortLines(false); }, editable);
  cmds::Add(L"editor.sortDesc", L"按降序排列行", L"", [G] { G()->SortLines(true); }, editable);
  cmds::Add(L"editor.indentLines", L"行缩进", L"Ctrl+]", [G] { G()->ShiftLines(false); }, editable);
  cmds::Add(L"editor.outdentLines", L"行减少缩进", L"Ctrl+[", [G] { G()->ShiftLines(true); }, editable);
  // formatting with the project's own formatter (format.h)
  cmds::Add(L"editor.formatDocument", L"格式化文档", L"Shift+Alt+F", [] { formatter::FormatDocument(); }, editable);
  cmds::Add(L"editor.formatSelection", L"格式化选定内容", L"Ctrl+K Ctrl+F", [] { formatter::FormatSelection(); }, editable);
  cmds::Add(L"editor.toggleFormatOnSave", L"切换保存时格式化", L"", [] { formatter::ToggleOnSave(); });
  texttools::RegisterCommands();  // 文本工具: JSON / lines / encode-decode / insert (texttools.h)
  macro::RegisterCommands();      // 宏: Ctrl+Alt+R record / stop, Ctrl+Alt+P play (macro.h)
  logview::RegisterCommands();    // 日志: 跟随文件末尾 / 筛选行 (logview.h)
  preview::RegisterCommands();   // 预览: 锁定 (previewfollow.h)
  csvview::RegisterCommands();   // CSV: 以表格查看 / 设置分隔符 / 按 CSV 查看 (csvview.h)
  cli::RegisterCommands();        // 设置 Glance 为 Git 的编辑器和比较工具 (cli.h)
  cmds::Add(L"editor.toggleWordWrap", L"切换自动换行", L"Alt+Z", [this] {
    if (auto* g = ActiveGroup(); g && g->DiffActive()) return g->diff->SetWrap(!g->diff->Wraps());  // (a setting of its own)
    bool on = !settings::GetBool(L"editor", L"wordWrap", false);
    settings::SetBool(L"editor", L"wordWrap", on);
    for (auto& g : groups_) g->SetWrap(on);
  });
  // breadcrumbs (breadcrumbs.h) and bookmarks (bookmarks.h)
  cmds::Add(L"editor.toggleBreadcrumbs", L"切换面包屑", L"", [] { Breadcrumbs::SetEnabled(!Breadcrumbs::Enabled()); });
  cmds::Add(L"editor.toggleStickyScroll", L"切换粘性滚动", L"", [] { StickyScroll::SetEnabled(!StickyScroll::Enabled()); });
  cmds::Add(L"bookmarks.toggle", L"书签: 切换书签", L"Ctrl+K Ctrl+K", [] { bookmarks::Toggle(); }, textDoc);
  cmds::Add(L"bookmarks.next", L"书签: 下一个书签", L"Ctrl+Alt+L", [] { bookmarks::Go(1); });
  cmds::Add(L"bookmarks.prev", L"书签: 上一个书签", L"Ctrl+Alt+J", [] { bookmarks::Go(-1); });
  cmds::Add(L"bookmarks.list", L"书签: 列出所有书签", L"", [] { bookmarks::ShowList(); });
  cmds::Add(L"bookmarks.clearFile", L"书签: 清除此文件的书签", L"", [] { bookmarks::ClearFile(); }, textDoc);
  cmds::Add(L"bookmarks.clearAll", L"书签: 清除所有书签", L"", [] { bookmarks::ClearAll(); });
  cmds::Add(L"notes.add", L"审阅批注: 在选中的行或光标处添加", L"Ctrl+Alt+N", [] { notes::Add(); });
  cmds::Add(L"notes.list", L"审阅批注: 列出全部批注", L"", [] { notes::ShowList(); });
  cmds::Add(L"notes.send", L"审阅批注: 把新批注发送到终端", L"", [] { notes::Send(); });
  cmds::Add(L"notes.copy", L"审阅批注: 复制为 Markdown", L"", [] { notes::Copy(); });
  cmds::Add(L"notes.clearSent", L"审阅批注: 清除已发送的批注", L"", [] { notes::ClearSent(); });
  cmds::Add(L"notes.clearAll", L"审阅批注: 清除所有批注", L"", [] { notes::ClearAll(); });
  cmds::Add(L"workbench.changeLanguage", L"更改语言模式", L"Ctrl+K M", [this, G] {
    std::vector<PickItem> items;
    Doc* d = ActiveDoc();
    int sel = 0;
    for (auto& l : Langs()) {
      PickItem it;
      it.label = l.name;
      it.desc = l.id;
      const Lang* lp = &l;
      if (d && d->lang == lp) sel = (int)items.size();
      it.accept = [G, lp] { G()->SetLanguage(lp); };
      items.push_back(std::move(it));
    }
    quick->OpenList(L"选择语言模式", std::move(items), sel);
  }, editable);
  cmds::Add(L"workbench.changeEncoding", L"更改文件编码", L"", [this] { EncodingMenu(); }, hasDoc);
  cmds::Add(L"workbench.changeEol", L"更改行尾序列", L"", [this] { EolMenu(); }, editable);
  cmds::Add(L"workbench.changeIndent", L"更改缩进", L"", [this] { IndentMenu(); }, editable);

  // markdown
  auto isMd = [this] { return Previewable(ActiveDoc()); };
  cmds::Add(L"markdown.preview", L"Markdown/SVG: 打开预览", L"Ctrl+Shift+V", [this] { OpenPreview(Share(ActiveDoc()), false); }, isMd);
  cmds::Add(L"markdown.previewSide", L"Markdown/SVG: 在侧边打开预览", L"Ctrl+K V", [this] { OpenPreview(Share(ActiveDoc()), true); }, isMd);
  // find in the preview (Ctrl+F there is editor.find, which acts on the preview shown)
  auto mdShown = [this] { return ActiveGroup() && ActiveGroup()->MdActive(); };
  cmds::Add(L"markdown.find", L"Markdown: 在预览中查找", L"", [this, mdShown] {
    if (mdShown()) ActiveGroup()->Find(false);
  }, mdShown);
  // Markdown -> rich text / an HTML page (mdhtml.h), from the preview or the Markdown editor; HTML -> Markdown (htmlmd.h)
  auto mdPreview = [this]() -> MarkdownView* {
    EditorGroup* g = ActiveGroup();
    Doc* d = g ? g->Current() : nullptr;
    return d && d->kind == DocKind::Preview && g->md->Current() == d ? g->md.get() : nullptr;
  };
  auto mdEditor = [this]() -> Doc* {
    Doc* d = ActiveDoc();
    return d && d->kind == DocKind::Text && !d->binary && d->lang && wcscmp(d->lang->id, L"markdown") == 0 ? d : nullptr;
  };
  auto richOk = [mdPreview, mdEditor] { return mdPreview() || mdEditor(); };
  cmds::Add(L"markdown.copyRich", L"Markdown: 复制为富文本 (Word、邮件、聊天)", L"", [this, mdPreview, mdEditor] {
    if (MarkdownView* v = mdPreview()) return void(v->CopyRich());
    Doc* d = mdEditor();
    if (!d) return;
    wstring sel = ActiveGroup()->SelectedText();
    bool ok = false;
    wstring msg = mdhtml::CopyRich(sel.empty() ? DocText(d) : Narrow(sel), d->path.empty() ? L"" : PathParent(d->path), hwnd, L"", &ok);
    if (!msg.empty()) Notify(msg, ok ? 0 : 2);
  }, richOk);
  cmds::Add(L"markdown.exportHtml", L"Markdown: 导出为 HTML…", L"", [this, mdPreview, mdEditor] {
    if (MarkdownView* v = mdPreview()) return void(v->ExportHtml());
    Doc* d = mdEditor();
    if (!d) return;
    bool ok = false;
    wstring msg = mdhtml::ExportHtml(DocText(d), d->path, hwnd, L"", &ok);
    if (!msg.empty()) Notify(msg, ok ? 0 : 2);
  }, richOk);
  cmds::Add(L"editor.pasteMarkdown", L"粘贴为 Markdown (网页、ChatGPT、Word 内容)", L"Ctrl+Alt+V", [this] {
    if (EditorGroup* g = ActiveGroup()) g->PasteMarkdown();
  }, [this, mdEditor] { return mdEditor() && ActiveGroup() && !ActiveGroup()->sci(SCI_GETREADONLY); });
  mdedit::RegisterCommands();  // bold / italic / … (before view.toggleSidebar: Ctrl+B in a Markdown editor), tables, image paste
  // a Mermaid file (or its preview) as an image: the clipboard, PNG, SVG; its source
  auto mmdDoc = [this]() -> DocPtr {
    Doc* d = ActiveDoc();
    if (!d) return nullptr;
    DocPtr s = d->kind == DocKind::Preview ? d->source.lock() : Share(d);
    return s && s->kind == DocKind::Text && s->sdoc && mermaid::IsMermaidPath(s->path) ? s : nullptr;
  };
  auto mmdRun = [this, mmdDoc](int action) {
    DocPtr s = mmdDoc();
    if (!s) return;
    wstring stem = PathName(s->path);
    if (size_t dot = stem.rfind(L'.'); dot != wstring::npos && dot > 0) stem.resize(dot);
    bool ok = false;
    wstring msg = mermaid::Export(action, Widen(DocText(s.get())), stem, PathParent(s->path), g_mainHwnd, L"",
                                  mermaid::kExportScale, &ok);
    if (!msg.empty()) Notify(msg, ok ? 0 : 2);
  };
  auto isMmd = [mmdDoc] { return mmdDoc() != nullptr; };
  cmds::Add(L"mermaid.copyImage", L"Mermaid: 复制图片", L"", [mmdRun] { mmdRun(mermaid::ExCopyImage); }, isMmd);
  cmds::Add(L"mermaid.savePng", L"Mermaid: 另存为 PNG…", L"", [mmdRun] { mmdRun(mermaid::ExSavePng); }, isMmd);
  cmds::Add(L"mermaid.saveSvg", L"Mermaid: 另存为 SVG…", L"", [mmdRun] { mmdRun(mermaid::ExSaveSvg); }, isMmd);
  cmds::Add(L"mermaid.copySource", L"Mermaid: 复制 Mermaid 源码", L"", [mmdRun] { mmdRun(mermaid::ExCopySource); }, isMmd);

  // image viewer
  auto imgShown = [this] {
    EditorGroup* g = ActiveGroup();
    return g && g->Current() && g->img->Visible() && g->img->Current() == g->Current();
  };
  cmds::Add(L"image.zoomIn", L"图片: 放大", L"", [this] { ActiveGroup()->img->ApplyZoomKey(1); }, imgShown);
  cmds::Add(L"image.zoomOut", L"图片: 缩小", L"", [this] { ActiveGroup()->img->ApplyZoomKey(-1); }, imgShown);
  cmds::Add(L"image.zoomFit", L"图片: 适应窗口", L"", [this] { ActiveGroup()->img->ApplyZoomKey(0); }, imgShown);
  cmds::Add(L"image.zoomActual", L"图片: 实际大小 (100%)", L"", [this] { ActiveGroup()->img->ApplyZoomKey(2); }, imgShown);

  imgcmp::AddCommands();

  // views
  cmds::Add(L"view.explorer", L"显示资源管理器", L"Ctrl+Shift+E", [this] { ShowSideView(SideView::Explorer); }, nullptr, true);
  cmds::Add(L"view.search", L"显示搜索", L"", [this] { ShowSideView(SideView::Search); }, nullptr, true);
  cmds::Add(L"view.scm", L"显示源代码管理", L"Ctrl+Shift+G", [this] { ShowSideView(SideView::Scm); }, nullptr, true);
  auto fileDoc = [this] {
    Doc* d = ActiveDoc();
    return d && !d->path.empty();
  };
  cmds::Add(L"editor.copyReference", L"复制文件引用 (@路径#行号)", L"Ctrl+Alt+C", [this] {
    if (explorer->HasFocus() && !root.empty()) return explorer->CopySelectedReferences();
    wstring ref = FileReferenceForEditor();
    if (ref.empty()) return;
    SetClipboardText(hwnd, ref);
    Notify(L"已复制 " + ref);
  }, [this, fileDoc] { return (explorer->HasFocus() && !root.empty()) || fileDoc(); });
  cmds::Add(L"terminal.sendReference", L"把文件引用发送到终端", L"Ctrl+Alt+K", [this] {
    wstring ref = FileReferenceForEditor();
    if (!ref.empty()) SendToTerminal(ref + L" ");
  }, fileDoc);
  cmds::Add(L"terminal.sendSelection", L"把选中内容发送到终端", L"", [this] {
    EditorGroup* g = ActiveGroup();
    wstring text = g ? g->SelectedText() : L"";
    if (text.empty()) return Notify(L"没有选中的内容。");
    ShowPanel(true, true);
    terminal->PasteText(text);
    terminal->FocusTerminal();
  }, fileDoc);
  cmds::Add(L"editor.copyAsMarkdown", L"复制为 Markdown 代码块 (带路径和行号)", L"Ctrl+Alt+M", [this] { CopyAsMarkdown(); });
  cmds::Add(L"compare.withClipboard", L"比较: 将活动文件或选中内容与剪贴板比较", L"Ctrl+K C", [this] { CompareWithClipboard(); });
  cmds::Add(L"compare.withSaved", L"比较: 将未保存的更改与已保存的文件比较", L"Ctrl+K D", [this] { CompareWithSaved(); }, fileDoc);
  cmds::Add(L"compare.withFile", L"比较: 将活动文件与另一个文件比较...", L"", [this] { CompareWithFile(); }, fileDoc);
  // Patches as text: what an assistant proposes comes as a diff in a chat, and what it should review goes back
  // as one.
  cmds::Add(L"patch.applyClipboard", L"补丁: 应用剪贴板中的补丁 (diff)...", L"", [] { patch::ApplyFromClipboard(); });
  cmds::Add(L"patch.copyChanges", L"补丁: 把更改复制为补丁 (diff)...", L"", [] { patch::CopyChanges(); });
  // In a side-by-side comparison the same keys walk its changes.
  auto inDiff = [this] { return ActiveGroup() && ActiveGroup()->DiffActive(); };
  auto changeNav = [this, inDiff](int dir) {
    if (inDiff()) ActiveGroup()->DiffNav(dir);
    else ActiveGroup()->GoToChange(dir);
  };
  auto fileOrDiff = [fileDoc, inDiff] { return inDiff() || fileDoc(); };
  cmds::Add(L"editor.nextChange", L"转到下一处更改", L"Alt+F3", [changeNav] { changeNav(1); }, fileOrDiff);
  cmds::Add(L"editor.previousChange", L"转到上一处更改", L"Shift+Alt+F3", [changeNav] { changeNav(-1); }, fileOrDiff);
  // (an image or a binary file between two comparisons: F7 goes on from there, diffseq.h)
  auto inDiffs = [this, inDiff] { return inDiff() || diffseq::Reached(ActiveDoc()); };
  auto diffNav = [this, inDiff](int dir) { inDiff() ? ActiveGroup()->DiffNav(dir) : diffseq::GoOn(ActiveDoc(), dir); };
  cmds::Add(L"diff.nextChange", L"差异: 下一处更改", L"F7", [diffNav] { diffNav(1); }, inDiffs);
  cmds::Add(L"diff.previousChange", L"差异: 上一处更改", L"Shift+F7", [diffNav] { diffNav(-1); }, inDiffs);
  cmds::Add(L"diff.toggleInline", L"差异: 切换内联/并排视图", L"", [this] { ActiveGroup()->DiffToggleInline(); }, inDiff);
  cmds::Add(L"diff.toggleIgnoreWhitespace", L"差异: 忽略空白差异", L"",
            [this] { ActiveGroup()->diff->SetIgnoreSpace(!ActiveGroup()->diff->IgnoresSpace()); }, inDiff);
  cmds::Add(L"diff.toggleWordWrap", L"差异: 自动换行", L"", [this] { ActiveGroup()->diff->SetWrap(!ActiveGroup()->diff->Wraps()); }, inDiff);
  // merge conflicts in the active editor (also the actions shown above each conflict and the context menu)
  auto conflicts = [this] { return ActiveGroup() && ActiveGroup()->ConflictCount() > 0; };
  cmds::Add(L"merge.nextConflict", L"合并冲突: 下一处冲突", L"Alt+F7", [this] { ActiveGroup()->ConflictNav(1); }, conflicts);
  cmds::Add(L"merge.previousConflict", L"合并冲突: 上一处冲突", L"Shift+Alt+F7", [this] { ActiveGroup()->ConflictNav(-1); }, conflicts);
  cmds::Add(L"merge.acceptCurrent", L"合并冲突: 采用当前更改", L"", [this] { ActiveGroup()->ConflictAccept(0, false); }, conflicts);
  cmds::Add(L"merge.acceptIncoming", L"合并冲突: 采用传入更改", L"", [this] { ActiveGroup()->ConflictAccept(1, false); }, conflicts);
  cmds::Add(L"merge.acceptBoth", L"合并冲突: 保留双方更改", L"", [this] { ActiveGroup()->ConflictAccept(2, false); }, conflicts);
  cmds::Add(L"merge.acceptAllCurrent", L"合并冲突: 全部采用当前更改", L"", [this] { ActiveGroup()->ConflictAccept(0, true); }, conflicts);
  cmds::Add(L"merge.acceptAllIncoming", L"合并冲突: 全部采用传入更改", L"", [this] { ActiveGroup()->ConflictAccept(1, true); }, conflicts);
  cmds::Add(L"merge.compare", L"合并冲突: 比较当前与传入的更改", L"", [this] { ActiveGroup()->ConflictCompare(); }, conflicts);
  // one change block of a git comparison on its own (also the buttons beside the block and its context menu)
  cmds::Add(L"diff.stageHunk", L"差异: 暂存此更改块", L"", [this] { ActiveGroup()->diff->StageHunk(); },
            [this, inDiff] { return inDiff() && ActiveGroup()->diff->CanStageHunk(); });
  cmds::Add(L"diff.unstageHunk", L"差异: 取消暂存此更改块", L"", [this] { ActiveGroup()->diff->UnstageHunk(); },
            [this, inDiff] { return inDiff() && ActiveGroup()->diff->CanUnstageHunk(); });
  cmds::Add(L"diff.discardHunk", L"差异: 丢弃此更改块...", L"", [this] { ActiveGroup()->diff->DiscardHunk(); },
            [this, inDiff] { return inDiff() && ActiveGroup()->diff->CanDiscardHunk(); });
  // only the changed lines of the selection (without one: the caret's line), across the blocks it touches
  cmds::Add(L"diff.stageSelectedLines", L"差异: 暂存选中的行", L"Ctrl+K Ctrl+Alt+S", [this] { ActiveGroup()->diff->StageLines(); },
            [this, inDiff] { return inDiff() && ActiveGroup()->diff->CanStageLines(); });
  cmds::Add(L"diff.unstageSelectedLines", L"差异: 取消暂存选中的行", L"Ctrl+K Ctrl+N", [this] { ActiveGroup()->diff->UnstageLines(); },
            [this, inDiff] { return inDiff() && ActiveGroup()->diff->CanUnstageLines(); });
  cmds::Add(L"diff.discardSelectedLines", L"差异: 丢弃选中的行...", L"", [this] { ActiveGroup()->diff->DiscardLines(); },
            [this, inDiff] { return inDiff() && ActiveGroup()->diff->CanDiscardLines(); });
  cmds::Add(L"editor.revertChange", L"还原光标处的更改", L"Ctrl+K Ctrl+R", [this] { ActiveGroup()->RevertChange(); }, fileDoc);
  // the editor's change markers (against the index): stage from the saved file, revert in the buffer
  auto tracked = [this] {
    Doc* d = ActiveDoc();
    return d && d->kind == DocKind::Text && !d->path.empty() && !d->binary && d->gitBaseState != 3;  // (being read: waited for)
  };
  cmds::Add(L"git.stageSelectedLines", L"Git: 暂存选中的行", L"Ctrl+K Ctrl+Alt+S", [this] { ActiveGroup()->StageChangeLines(false); }, tracked);
  cmds::Add(L"git.stageChange", L"Git: 暂存光标处的更改", L"", [this] { ActiveGroup()->StageChangeLines(true); }, tracked);
  cmds::Add(L"git.revertSelectedLines", L"Git: 还原选中的行", L"", [this] { ActiveGroup()->RevertChangeLines(); }, tracked);
  cmds::Add(L"view.review", L"显示变更审阅", L"Ctrl+Shift+R", [this] { ShowSideView(SideView::Review); }, nullptr, true);
  cmds::Add(L"view.outline", L"显示大纲", L"Shift+Alt+O", [this] { ShowSideView(SideView::Outline); }, nullptr, true);
  cmds::Add(L"view.references", L"显示引用与层次", L"", [this] { ShowSideView(SideView::References); }, nullptr, true);
  auto hasFolder = [this] { return !root.empty(); };
  cmds::Add(L"review.acceptAll", L"变更审阅: 全部接受（新建检查点）", L"", [this] { reviewView->AcceptAll(); }, hasFolder);
  cmds::Add(L"review.revertAll", L"变更审阅: 全部还原到检查点", L"", [this] { reviewView->RevertAll(); }, hasFolder);
  cmds::Add(L"review.newCheckpoint", L"变更审阅: 新建检查点...", L"", [this] { reviewView->NewCheckpoint(); }, hasFolder);
  cmds::Add(L"review.selectCheckpoint", L"变更审阅: 选择对比的检查点...", L"", [this] { reviewView->PickCheckpoint(); }, hasFolder);
  cmds::Add(L"review.deleteCheckpoint", L"变更审阅: 删除正在对比的检查点...", L"", [this] { reviewView->DeleteCheckpoint(); },
            [] { return review::Compared() != 0; });
  cmds::Add(L"review.openChanges", L"变更审阅: 查看当前文件自检查点以来的更改", L"", [this] {
    Doc* d = ActiveDoc();
    if (d && !d->path.empty()) OpenReviewDiff(d->path);
  }, hasFolder);
  cmds::Add(L"view.toggleSidebar", L"切换主侧栏可见性", L"Ctrl+B", [this] { ToggleSidebar(); }, nullptr, true);
  cmds::Add(L"terminal.toggle", L"切换终端", L"Ctrl+`", [this] { TogglePanel(); }, nullptr, true);
  cmds::Add(L"terminal.new", L"新建终端", L"Ctrl+Shift+`", [this] { NewTerminal(); }, nullptr, true);
  cmds::Add(L"panel.toggle", L"切换面板", L"Ctrl+J", [this] {
    if (panelOn_) ShowPanel(false);
    else ShowPanel(true, true);
  }, nullptr, true);
  cmds::Add(L"panel.maximize", L"最大化/还原面板", L"", [this] { ToggleMaximizePanel(); });
  cmds::Add(L"terminal.kill", L"终止活动终端", L"", [this] { terminal->KillActive(); }, [this] { return terminal->HasSessions(); });
  // (Ctrl+F, F3 and Ctrl+Shift+F mean something to the programs in it or to all of Glance; this one never reached them)
  cmds::Add(L"terminal.find", L"在终端中查找", L"Ctrl+Alt+F", [this] {
    ShowPanel(true, true);
    terminal->OpenFind();
  }, [this] { return terminal->HasSessions(); }, true);
  cmds::Add(L"terminal.clear", L"清除终端", L"", [this] { terminal->Clear(); }, [this] { return terminal->HasSessions(); });
  cmds::Add(L"tasks.run", L"任务: 运行任务...", L"", [] { tasks::PickAndRun(); }, nullptr, true);
  cmds::Add(L"tasks.rerun", L"任务: 重新运行上一个任务", L"Ctrl+Shift+B", [] { tasks::Rerun(); }, nullptr, true);
  cmds::Add(L"tasks.build", L"任务: 运行生成任务", L"", [] { tasks::RunGroup(L"build"); }, nullptr, true);
  cmds::Add(L"tasks.test", L"任务: 运行测试任务", L"", [] { tasks::RunGroup(L"test"); }, nullptr, true);
  cmds::Add(L"tasks.kill", L"任务: 终止任务...", L"", [] { tasks::PickAndKill(); }, [] { return tasks::AnyRunning(); }, true);
  cmds::Add(L"tasks.configure", L"任务: 配置任务...", L"", [] { tasks::Configure(); });
  // problems in the tasks' output; without any, F8 still reaches the terminal (cmd/PowerShell history)
  cmds::Add(L"problems.show", L"问题: 显示问题列表", L"Ctrl+Shift+M", [] { tasks::ShowProblems(); }, nullptr, true);
  cmds::Add(L"problems.next", L"问题: 转到下一个问题", L"F8", [] { tasks::GoToProblem(1); }, [] { return tasks::HasProblems(); }, true);
  cmds::Add(L"problems.previous", L"问题: 转到上一个问题", L"Shift+F8", [] { tasks::GoToProblem(-1); }, [] { return tasks::HasProblems(); }, true);
  cmds::Add(L"problems.toggleInEditor", L"问题: 在编辑器中显示问题", L"", [this] {
    diag::SetEnabled(!diag::Enabled());
    Notify(diag::Enabled() ? L"已在编辑器中显示任务的问题" : L"已隐藏编辑器中的问题标记", 0);
  }, nullptr, true);
  auto pdfZoom = [this](int how) {  // a PDF with the focus: its own size, not the text's
    EditorGroup* g = ActiveGroup();
    if (!g || !g->PdfActive() || !g->pdf->HasFocus()) return false;
    g->pdf->Zoom(how);
    return true;
  };
  cmds::Add(L"view.zoomIn", L"放大", L"Ctrl+=", [this, pdfZoom] { if (!pdfZoom(1)) ApplyZoom(1); }, nullptr, true);
  cmds::Add(L"view.zoomOut", L"缩小", L"Ctrl+-", [this, pdfZoom] { if (!pdfZoom(-1)) ApplyZoom(-1); }, nullptr, true);
  cmds::Add(L"view.zoomReset", L"重置缩放", L"Ctrl+0", [this, pdfZoom] { if (!pdfZoom(0)) ApplyZoom(-editorZoom); }, nullptr, true);
  cmds::Add(L"view.fullScreen", L"切换全屏", L"F11", [this] { ToggleFullScreen(); }, nullptr, true);
  cmds::Add(L"view.toggleTheme", L"切换浅色/深色主题", L"", [this] {
    bool dark = !g_theme.dark;
    settings::Set(L"workbench", L"theme", dark ? L"dark" : L"light");
    SetTheme(dark);
  });
  cmds::Add(L"view.themeAuto", L"主题跟随系统", L"", [this] {
    settings::Set(L"workbench", L"theme", L"auto");
    SetTheme(SystemPrefersDark());
  });

  // git
  cmds::Add(L"git.commit", L"Git: 提交", L"", [this] {
    ShowSideView(SideView::Scm, false, true);
    scm->Commit();
  }, repo);
  cmds::Add(L"git.commitPush", L"Git: 提交并推送", L"", [this] {
    ShowSideView(SideView::Scm, false, true);
    scm->CommitWith(ScmView::kCommitPush);
  }, repo);
  cmds::Add(L"git.commitAmend", L"Git: 修改上次提交 (Amend)", L"", [this] {
    ShowSideView(SideView::Scm, false, true);
    scm->CommitWith(ScmView::kCommitAmend);
  }, repo);
  cmds::Add(L"git.commitAmendNoEdit", L"Git: 修改上次提交，不改消息", L"", [this] {
    ShowSideView(SideView::Scm, false, true);
    scm->CommitWith(ScmView::kCommitAmendNoEdit);
  }, repo);
  cmds::Add(L"git.pull", L"Git: 拉取", L"", [this] { scm->Pull(); }, repo);
  cmds::Add(L"git.push", L"Git: 推送", L"", [this] { scm->Push(); }, repo);
  cmds::Add(L"git.fetch", L"Git: 抓取", L"", [this] { scm->Fetch(); }, repo);
  cmds::Add(L"git.fetchPrune", L"Git: 抓取并清理已删除的远程分支 (fetch --prune)", L"", [this] { scm->FetchPrune(); }, repo);
  cmds::Add(L"git.pushTags", L"Git: 推送所有标签...", L"", [this] { scm->PushAllTags(); }, repo);
  cmds::Add(L"git.checkout", L"Git: 签出到...", L"", [this] { scm->PickBranch(); }, repo);
  cmds::Add(L"git.log", L"Git: 查看提交历史", L"", [this] { scm->ShowLog(); }, repo);
  cmds::Add(L"git.compareBranch", L"Git: 比较当前分支与...", L"", [this] {
    ShowSideView(SideView::Scm, false, false);
    scm->PickCompare();
  }, repo);
  cmds::Add(L"git.merge", L"Git: 合并分支...", L"", [this] { scm->MergeBranch(); }, repo);
  cmds::Add(L"git.deleteBranch", L"Git: 删除分支...", L"", [this] { scm->DeleteBranch(); }, repo);
  cmds::Add(L"git.undoLastCommit", L"Git: 撤销上次提交 (保留更改)", L"", [this] { scm->UndoLastCommit(); }, repo);
  auto stopped = [] { return git::Current()->repo && git::Current()->op != git::Op::None; };
  cmds::Add(L"git.continueOperation", L"Git: 继续当前操作 (合并/拣选/还原/变基)", L"", [this] { scm->ContinueOperation(); }, stopped);
  cmds::Add(L"git.abortOperation", L"Git: 中止当前操作 (合并/拣选/还原/变基)...", L"", [this] { scm->AbortOperation(); }, stopped);
  cmds::Add(L"git.branch", L"Git: 创建分支...", L"", [this] { scm->CreateBranchAt(L"", L""); }, repo);
  cmds::Add(L"git.tag", L"Git: 新建标签...", L"", [this] { scm->CreateTagAt(L"", L""); }, repo);
  cmds::Add(L"git.stash", L"Git: 储藏更改...", L"", [this] { scm->Stash(); }, repo);
  cmds::Add(L"git.stashPop", L"Git: 恢复储藏 (弹出)...", L"", [this] { scm->PickStash(0); }, repo);
  cmds::Add(L"git.stashApply", L"Git: 应用储藏...", L"", [this] { scm->PickStash(1); }, repo);
  cmds::Add(L"git.stashDrop", L"Git: 删除储藏...", L"", [this] { scm->PickStash(2); }, repo);
  cmds::Add(L"git.stageAll", L"Git: 暂存所有更改", L"", [this] { scm->StageAll(true); }, repo);
  cmds::Add(L"git.unstageAll", L"Git: 取消暂存所有更改", L"", [this] { scm->StageAll(false); }, repo);
  cmds::Add(L"git.worktrees", L"Git: 工作树...", L"", [] { worktree::ShowList(); }, repo);
  cmds::Add(L"git.worktreeAdd", L"Git: 新建工作树...", L"", [] { worktree::AddInteractive(); }, repo);
  cmds::Add(L"git.submoduleInitUpdate", L"Git: 初始化并更新子模块", L"", [this] { scm->SubmoduleUpdate(true); }, repo);
  cmds::Add(L"git.submoduleUpdate", L"Git: 更新子模块 (签出记录的提交)", L"", [this] { scm->SubmoduleUpdate(false); }, repo);
  cmds::Add(L"git.submoduleSync", L"Git: 同步子模块 URL", L"", [this] { scm->SubmoduleSync(); }, repo);
  cmds::Add(L"scm.viewAsTree", L"源代码管理: 以树形式查看", L"", [this] { scm->SetTreeMode(true); });
  cmds::Add(L"scm.viewAsList", L"源代码管理: 以列表形式查看", L"", [this] { scm->SetTreeMode(false); });
  cmds::Add(L"git.refresh", L"Git: 刷新", L"", [this] {
    git::Rescan();
    git::Refresh(root);
  });
  cmds::Add(L"git.openChanges", L"Git: 打开更改", L"", [this] {
    Doc* d = ActiveDoc();
    if (d && !d->path.empty()) OpenDiff(d->path, false);
  }, repo);
  cmds::Add(L"git.searchCommits", L"Git: 搜索提交...", L"", [this] {
    ShowSideView(SideView::Scm, false, true);
    scm->OpenSearch();
  }, repo);
  cmds::Add(L"git.searchSelection", L"Git: 查找引入此代码的提交", L"", [this] { scm->SearchSelection(); }, repo);
  cmds::Add(L"git.fileHistory", L"Git: 查看当前文件历史", L"", [this] { FileHistory(false); }, repo);
  cmds::Add(L"compare.withRevision", L"比较: 将活动文件与某个分支、标签或提交中的版本比较...", L"", [this] { FileHistory(true); }, repo);
  // local history (localhistory.h): the versions of a file kept without git
  lhist::Install();
  diffseq::Install();
  foldercmp::Install();
  cmds::Add(L"localHistory.show", L"本地历史: 显示文件时间线", L"", [] { lhist::ShowTimeline(lhist::ActivePath()); },
            [] { return !lhist::ActivePath().empty(); });
  cmds::Add(L"localHistory.deleted", L"本地历史: 恢复已删除的文件", L"", [this] { lhist::ShowDeleted(root); },
            [this] { return !root.empty(); });
  cmds::Add(L"git.blame", L"Git: 查看当前行的作者 (Blame)", L"", [this] {
    Doc* d = ActiveDoc();
    EditorGroup* g = ActiveGroup();
    if (!d || d->path.empty() || !g) return;
    auto st = git::RepoFor(d->path);
    if (!st->repo) return;
    int line = g->CurrentLine();
    ProcResult r = Git(st->top, Format(L"blame -L %d,%d --porcelain -- ", line, line) + QuoteArg(PathRel(d->path, st->top)));
    if (!r.ok()) {
      Notify(L"无法获取 blame 信息: " + Trim(Widen(r.err)), 1);
      return;
    }
    wstring author, summary, hash, when;
    for (auto& l : Split(Widen(r.out), L'\n')) {
      if (hash.empty() && l.size() >= 40) hash = l.substr(0, 8);
      if (IStarts(l, L"author ")) author = l.substr(7);
      if (IStarts(l, L"summary ")) summary = l.substr(8);
      if (IStarts(l, L"author-time ")) {
        time_t t = (time_t)_wtoi64(l.c_str() + 12);
        tm lt;
        localtime_s(&lt, &t);
        wchar_t buf[32];
        wcsftime(buf, 32, L"%Y-%m-%d", &lt);
        when = buf;
      }
    }
    Notify(Format(L"第 %d 行: %s, %s · %s  (%s)", line, author.c_str(), when.c_str(), summary.c_str(), hash.c_str()));
  }, repo);
  cmds::Add(L"git.toggleBlame", L"Git: 显示/隐藏逐行作者 (Blame)", L"", [this] { blame::Toggle(ActiveDoc()); });

  // misc
  cmds::Add(L"workbench.settings", L"设置", L"Ctrl+,", [this] { SettingsMenu(); });
  cmds::Add(L"workbench.openSettings", L"打开设置文件 (glance.ini)", L"", [this] { OpenFile(settings::Path()); });
  cmds::Add(L"help.keybindings", L"键盘快捷方式", L"Ctrl+K Ctrl+S", [this] {
    string text = "# Glance 键盘快捷方式\n\n| 命令 | 快捷键 |\n|---|---|\n";
    for (auto& c : cmds::All())
      if (c->palette && !c->keys.empty()) text += "| " + Narrow(c->title) + " | `" + Narrow(c->keys) + "` |\n";
    text += "\n快捷键可在 glance.ini 的 [keys] 节中覆盖，例如 `editor.toggleComment=Ctrl+Shift+7`。\n";
    DocPtr d = MakeTextDoc(L"键盘快捷方式", text, LangById(L"markdown"), true);
    docs_.push_back(d);
    OpenPreview(d, false);
  });
  cmds::Add(L"help.about", L"关于 Glance", L"", [this] {
    PROCESS_MEMORY_COUNTERS_EX pm{sizeof pm};
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
    Ask(L"Glance " GLANCE_VER_W L"\n轻量级原生代码阅读器/编辑器\n\nWin32 + Direct2D + Scintilla/Lexilla + md4c + libvterm\n\n"
        L"当前内存 (私有): " + FormatSize(pm.PrivateUsage) + L"\n设置文件: " + settings::Path(),
        MB_OK | MB_ICONINFORMATION);
  });
  update::RegisterCommands();
  cmds::Add(L"app.exit", L"退出", L"", [this] { PostMessageW(hwnd, WM_CLOSE, 0, 0); });

  // user keybinding overrides: [keys] commandId=Ctrl+Shift+X
  for (auto& c : cmds::All()) {
    wstring k = settings::Get(L"keys", c->id.c_str());
    if (!k.empty()) cmds::Rebind(c->id, k == L"none" ? L"" : k);
  }
}

void Workbench::ToggleFullScreen() {
  static WINDOWPLACEMENT prev{sizeof prev};
  DWORD style = GetWindowLongW(hwnd, GWL_STYLE);
  if (style & WS_OVERLAPPEDWINDOW) {
    MONITORINFO mi{sizeof mi};
    if (GetWindowPlacement(hwnd, &prev) && GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
      SetWindowLongW(hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
      SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                   mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
  } else {
    SetWindowLongW(hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
    SetWindowPlacement(hwnd, &prev);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
  }
}

// ---------------------------------------------------------------- keys
bool Workbench::HandleKey(MSG& m) {
  if (m.message != WM_KEYDOWN && m.message != WM_SYSKEYDOWN) return false;
  UINT vk = (UINT)m.wParam;
  if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN) return false;
  // only for our main window tree (not message boxes / dialogs)
  HWND top = GetAncestor(m.hwnd, GA_ROOT);
  if (top != hwnd) return false;
  unsigned mods = CurrentMods();
  HWND focus = GetFocus();
  wchar_t cls[32] = {};
  if (focus) GetClassNameW(focus, cls, 32);
  bool inEdit = _wcsicmp(cls, L"Edit") == 0;
  if (inEdit && !cmds::ChordPending()) {
    // let native edit controls keep their editing keys
    bool ctrl = mods & MOD_CTRL_, alt = mods & MOD_ALT_, shift = mods & MOD_SHIFT_;
    bool fkey = vk >= VK_F1 && vk <= VK_F24;
    if (!ctrl && !alt && !fkey) return false;
    if (ctrl && !shift && !alt && wcschr(L"ACVXZYDLH", (wchar_t)vk)) return false;
    if (ctrl && !alt && (vk == VK_RETURN || vk == VK_SPACE)) return false;
    if (ctrl && (vk == VK_BACK || vk == VK_DELETE || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_HOME || vk == VK_END)) return false;
    if (alt && !ctrl && (vk == VK_UP || vk == VK_DOWN || vk == 'C' || vk == 'W' || vk == 'R' || vk == 'Z')) return false;
  }
  bool term = TerminalFocused();
  return cmds::HandleKey(vk, mods, term);
}

// ---------------------------------------------------------------- remote control (testing / CLI)
static bool SavePng(HBITMAP bmp, int w, int h, const wstring& file) {
  ComPtr<IWICImagingFactory> wic;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
  ComPtr<IWICBitmap> wb;
  if (FAILED(wic->CreateBitmapFromHBITMAP(bmp, nullptr, WICBitmapIgnoreAlpha, &wb))) return false;
  ComPtr<IWICStream> stream;
  wic->CreateStream(&stream);
  if (FAILED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE))) return false;
  ComPtr<IWICBitmapEncoder> enc;
  wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
  enc->Initialize(stream.Get(), WICBitmapEncoderNoCache);
  ComPtr<IWICBitmapFrameEncode> frame;
  enc->CreateNewFrame(&frame, nullptr);
  frame->Initialize(nullptr);
  frame->SetSize(w, h);
  WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
  frame->SetPixelFormat(&fmt);
  frame->WriteSource(wb.Get(), nullptr);
  frame->Commit();
  return SUCCEEDED(enc->Commit());
}

// Paints a window and its visible children (bottom of the z-order first) into dc, offset to the client origin of root.
static void PrintTree(HWND w, HWND root, HDC dc) {
  if (!IsWindowVisible(w)) return;
  POINT o{0, 0};
  MapWindowPoints(w, root, &o, 1);
  RECT rc;
  GetClientRect(w, &rc);
  int saved = SaveDC(dc);
  SetViewportOrgEx(dc, o.x, o.y, nullptr);
  IntersectClipRect(dc, 0, 0, rc.right, rc.bottom);
  if (w != root) {
    wchar_t cls[32] = {};
    GetClassNameW(w, cls, 32);
    if (wcscmp(cls, L"Scintilla") == 0) {
      // D2D Scintilla draws to its own HWND target; render through GDI for the capture.
      LRESULT tech = SendMessageW(w, SCI_GETTECHNOLOGY, 0, 0);
      SendMessageW(w, SCI_SETTECHNOLOGY, SC_TECHNOLOGY_DEFAULT, 0);
      SendMessageW(w, WM_PRINTCLIENT, (WPARAM)dc, PRF_CLIENT);
      SendMessageW(w, SCI_SETTECHNOLOGY, tech, 0);
    } else
      SendMessageW(w, WM_PRINTCLIENT, (WPARAM)dc, PRF_CLIENT | PRF_ERASEBKGND);
  }
  RestoreDC(dc, saved);
  for (HWND c = GetWindow(GetWindow(w, GW_CHILD), GW_HWNDLAST); c; c = GetWindow(c, GW_HWNDPREV)) PrintTree(c, root, dc);
}

bool Workbench::Screenshot(const wstring& file) {
  RECT rc;
  GetClientRect(hwnd, &rc);
  int w = rc.right, h = rc.bottom;
  if (w <= 0 || h <= 0) return false;
  HDC screen = GetDC(nullptr);
  HDC mem = CreateCompatibleDC(screen);
  HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
  HGDIOBJ old = SelectObject(mem, bmp);
  HBRUSH b = CreateSolidBrush(CR(g_theme.sideBg));
  FillRect(mem, &rc, b);
  DeleteObject(b);
  if (HWND c = GetWindow(hwnd, GW_CHILD))
    for (c = GetWindow(c, GW_HWNDLAST); c; c = GetWindow(c, GW_HWNDPREV)) PrintTree(c, hwnd, mem);
  if (HWND tip = HoverTip::Shown()) PrintTree(tip, hwnd, mem);
  SelectObject(mem, old);
  bool saved = SavePng(bmp, w, h, file);
  DeleteObject(bmp);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  return saved;
}

wstring Workbench::StateDump() {
  wstring s;
  auto kv = [&](const wchar_t* k, const wstring& v) { s += wstring(k) + L"=" + v + L"\n"; };
  kv(L"root", root);
  kv(L"groups", std::to_wstring(groups_.size()));
  kv(L"activeGroup", std::to_wstring(activeGroup_));
  for (int gi = 0; gi < (int)groups_.size(); gi++) {
    auto* g = groups_[gi].get();
    for (int i = 0; i < (int)g->tabs.size(); i++) {
      Doc* d = g->tabs[i].get();
      static const wchar_t* kinds[] = {L"text", L"huge", L"preview", L"diff", L"image", L"hex", L"pdf", L"imagecmp"};
      wstring info = Format(L"%d.%d %s%s%s kind=%s lang=%s enc=%s eol=%s", gi, i, i == g->active ? L"*" : L"",
                            i == g->previewTab ? L"(preview)" : L"", d->title.c_str(), kinds[(int)d->kind],
                            d->lang ? d->lang->id : L"-", EncName(d->fmt).c_str(), EolName(d->fmt.eol));
      if (preview::IsSide(d)) info += preview::Locked(d) ? L" side=locked" : L" side=follows";
      if (d->dirty) info += L" dirty";
      if (d->loading) info += L" loading";
      if (netio::Opening(d)) info += L" opening";
      if (netio::Saving(d)) info += L" saving";
      if (d->plain) info += L" plain";
      if (d->kind == DocKind::Huge && d->huge)
        info += Format(L" lines=%llu indexed=%d", (unsigned long long)d->huge->LineCount(), (int)d->huge->Indexed());
      kv(L"tab", info);
    }
    auto c = g->GetCursor();
    if (c.valid) kv(L"cursor", Format(L"%d: line=%lld col=%lld sel=%lld", gi, c.line, c.col, c.sel));
  }
  kv(L"docs", std::to_wstring(docs_.size()));
  kv(L"sidebar", sidebarOn_ ? std::to_wstring((int)side_) : L"hidden");
  kv(L"panel", panelOn_ ? Format(L"on terminals=%d", terminal->Count()) : L"off");
  auto st = git::Current();
  kv(L"git", st->repo ? Format(L"%s changes=%d ahead=%d behind=%d", st->branch.c_str(), (int)st->changes.size(), st->ahead,
                               st->behind)
                      : L"none");
  for (auto& e : review::Entries())
    kv(L"review", ReviewView::Line(e));
  auto idx = fileindex::Get();
  kv(L"indexedFiles", std::to_wstring(idx ? idx->size() : 0));
  kv(L"status", status->message);
  if (wait_.token) kv(L"waiting", wait_.text);  // (正在连接…)
  if (rootLost_) kv(L"rootLost", L"1");
  wchar_t title[256];
  GetWindowTextW(hwnd, title, 256);
  kv(L"title", title);
  HWND f = GetFocus();
  wchar_t cls[64] = {};
  if (f) GetClassNameW(f, cls, 64);
  kv(L"focus", cls);
  PROCESS_MEMORY_COUNTERS_EX pm{sizeof pm};
  GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
  kv(L"memPrivate", FormatSize(pm.PrivateUsage));
  kv(L"memWorkingSet", FormatSize(pm.WorkingSetSize));
  kv(L"theme", g_theme.dark ? L"dark" : L"light");
  kv(L"zoom", std::to_wstring(editorZoom));
  return s;
}

void Workbench::RemoteCommand(const wstring& line, string& reply) {
  size_t sp = line.find(L' ');
  wstring cmd = line.substr(0, sp), arg = sp == wstring::npos ? L"" : Trim(line.substr(sp + 1));
  wstring out = L"ok";
  if (cmd == L"open") {
    std::vector<wstring> a{arg};
    HandleArgs(a, L"");
  } else if (cmd == L"folder") OpenFolder(arg);
  else if (cmd == L"run") {
    if (!cmds::Run(arg)) out = L"error: unknown or disabled command " + arg;
  } else if (cmd == L"shot") {
    UpdateWindow(hwnd);
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    out = Screenshot(arg) ? L"ok" : L"error: screenshot failed";
  } else if (cmd == L"state") out = StateDump();
  else if (cmd == L"type") {
    EditorGroup* g = ActiveGroup();
    Doc* d = ActiveDoc();
    if (g && d && d->kind == DocKind::Text) {
      string u = Narrow(arg);
      for (size_t i; (i = u.find("\\n")) != string::npos;) u.replace(i, 2, "\n");
      g->sci(SCI_REPLACESEL, 0, (sptr_t)u.c_str());
    } else if (g && d && d->kind == DocKind::Huge && g->huge) g->huge->Type(arg);
    else out = L"error: no text editor";
  } else if (cmd == L"goto") {
    int line = 0, col = -1;
    swscanf_s(arg.c_str(), L"%d:%d", &line, &col);
    if (EditorGroup* g = ActiveGroup()) g->GotoLine(line, col);
  } else if (cmd == L"quick") {
    quick->Open(arg);
  } else if (cmd == L"pick") {  // pick state|rows [n]|enter <text>: the open picker (quickpick.cpp)
    out = quick->Remote(arg);
  } else if (cmd == L"index") {  // index state|verify|dump <file>|load <file>|rebuild: the file index (files.cpp)
    out = fileindex::Remote(arg);
  } else if (cmd == L"lang") {  // lang frontends|check <file>|dump <file> > <out> [bodies]|bench <dir> [bodies]|benchresult|index <op>
    out = arg.rfind(L"index", 0) == 0 ? lang::index::Remote(Trim(arg.substr(5))) : lang::Remote(arg);
  } else if (cmd == L"hover") {  // hover X Y | hover off: a mouse move at a client point of this window, kept until off
    static HWND last;
    if (last && IsWindow(last)) SendMessageW(last, WM_MOUSELEAVE, 0, 0);
    last = nullptr;
    int x = 0, y = 0;
    g_testHover = swscanf_s(arg.c_str(), L"%d %d", &x, &y) == 2;
    if (g_testHover) {
      POINT scr{x, y};
      ClientToScreen(hwnd, &scr);
      HWND cur = hwnd;
      for (int i = 0; i < 16; i++) {  // the deepest visible child under the point
        POINT c = scr;
        ScreenToClient(cur, &c);
        HWND next = ChildWindowFromPointEx(cur, c, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
        if (!next || next == cur) break;
        cur = next;
      }
      POINT c = scr;
      ScreenToClient(cur, &c);
      SendMessageW(cur, WM_MOUSEMOVE, 0, MAKELPARAM(c.x, c.y));
      last = cur;
    } else HideTip();
  } else if (cmd == L"dlgdpi") {  // dlgdpi <dpi>: the open prompt dialog is told it moved to a monitor with that DPI
    struct Find {
      HWND found = nullptr;
    } f;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND h, LPARAM p) -> BOOL {
      wchar_t cls[32] = {};
      GetClassNameW(h, cls, 32);
      if (IsWindowVisible(h) && wcsncmp(cls, L"GlancePrompt", 12) == 0) return ((Find*)p)->found = h, FALSE;
      return TRUE;
    }, (LPARAM)&f);
    UINT nd = (UINT)_wtoi(arg.c_str());
    if (!f.found || nd < 96) out = L"error: no prompt dialog, or a bad DPI";
    else {
      static HWND lastDlg;
      static UINT lastDpi;
      if (lastDlg != f.found) lastDlg = f.found, lastDpi = GetDpiForWindow(f.found);
      RECT r;
      GetWindowRect(f.found, &r);
      UINT od = lastDpi;
      lastDpi = nd;
      RECT s{r.left, r.top, r.left + MulDiv(r.right - r.left, nd, od), r.top + MulDiv(r.bottom - r.top, nd, od)};
      SendMessageW(f.found, WM_DPICHANGED, MAKEWPARAM(nd, nd), (LPARAM)&s);
    }
  } else if (cmd == L"dpi") {  // dpi <n>: as if the window was moved to a monitor with that DPI (own drawing, like --test-dpi=)
    const float was = dpi;
    const int nd = _wtoi(arg.c_str());
    if (nd < 96 || nd > 480) out = L"error: dpi 96..480";
    else {
      g_testDpi = (float)nd;
      RECT r;
      GetWindowRect(hwnd, &r);
      RECT s{r.left, r.top, r.left + (LONG)((r.right - r.left) * nd / was), r.top + (LONG)((r.bottom - r.top) * nd / was)};
      SendMessageW(hwnd, WM_DPICHANGED, MAKEWPARAM(nd, nd), (LPARAM)&s);
      EnumChildWindows(hwnd, [](HWND h, LPARAM) -> BOOL { return SendMessageW(h, WM_DPICHANGED_AFTERPARENT, 0, 0), TRUE; }, 0);
    }
  } else if (cmd == L"patch") {  // patch <file>: applies the patch text in a file, as if it were on the clipboard
    string raw;
    if (ReadAll(arg, raw, 64u << 20)) patch::Apply(Widen(raw));
    else out = L"error: cannot read the file";
  } else if (cmd == L"encof") {  // encof <acp> <file>: the code page a file is read with, on a system with that code page
    size_t sp = arg.find(L' ');
    string raw;
    if (sp == wstring::npos || !ReadAll(Trim(arg.substr(sp + 1)), raw, 64u << 20)) out = L"error: encof <acp> <file>";
    else if (IsValidUtf8(raw.data(), raw.size())) out = L"utf-8";
    else out = Format(L"%u", GuessCodePage(raw.data(), raw.size(), false, (UINT)_wtoi(arg.c_str())));
  } else if (cmd == L"task") {  // task <op> [arg]: see tasks::Remote
    out = tasks::Remote(arg);
  } else if (cmd == L"worktree") {  // worktree <op> [arg]: see worktree::Remote
    out = worktree::Remote(arg);
  } else if (cmd == L"format") {  // format <op> [arg]: see formatter::Remote
    out = formatter::Remote(arg);
  } else if (cmd == L"macro") {  // macro state | start | stop | play ...: see macro::Remote
    out = macro::Remote(arg);
  } else if (cmd == L"text") {  // text <name> | state | menu | select ...: see texttools::Remote
    out = texttools::Remote(arg);
  } else if (cmd == L"patchconv") {  // patchconv <in> <out>: writes the unified diff a patch text is read as
    size_t bar = arg.find(L'|');
    string raw;
    wstring err;
    if (bar == wstring::npos || !ReadAll(Trim(arg.substr(0, bar)), raw, 64u << 20)) out = L"error: patchconv <in>|<out>";
    else {
      string d = patch::Extract(raw, &err);
      WriteAtomic(Trim(arg.substr(bar + 1)), d);
      out = Format(L"%d bytes %s", (int)d.size(), err.c_str());
    }
  } else if (cmd == L"patchdiff") {  // patchdiff 0|1|2 <file>: writes what "copy changes as a patch" would copy
    wstring err;
    string d = patch::Diff(_wtoi(arg.c_str()), &err);
    size_t sp = arg.find(L' ');
    if (sp == wstring::npos) out = L"error: patchdiff 0|1|2 <file>";
    else if (!WriteAtomic(arg.substr(sp + 1), d)) out = L"error: cannot write";
    else out = Format(L"%d bytes %s", (int)d.size(), err.c_str());
  } else if (cmd == L"suggest") {  // the completion list: whether it is up and what was shown last (EditorGroup::TestSuggest)
    if (EditorGroup* g = ActiveGroup()) out = g->TestSuggest();
  } else if (cmd == L"deftip") {  // deftip at | deftip: the editor's hover tip at the caret (EditorGroup::TestTip)
    if (EditorGroup* g = ActiveGroup()) out = g->TestTip(arg);
  } else if (cmd == L"tip") {  // the tooltip that is up (empty if none)
    out = CurrentTip();
  } else if (cmd == L"drop") {  // drop <path> | text:<string>: as if dragged onto the active text editor
    EditorGroup* g = ActiveGroup();
    out = g && IsWindowVisible(g->sci.hwnd) ? TestFileDrop(g->sci.hwnd, arg) : L"error: no text editor";
  } else if (cmd == L"input") {  // input <text>: replaces the text of this window's focused edit box
    HWND f = GetFocus();
    wchar_t cls[32] = {};
    if (f && IsChild(hwnd, f) && GetClassNameW(f, cls, 32) && !_wcsicmp(cls, L"Edit")) {
      SetWindowTextW(f, arg.c_str());
      SendMessageW(f, EM_SETSEL, arg.size(), arg.size());
    } else out = L"error: no edit box focused";
  } else if (cmd == L"key") {  // key enter|esc|up|down|tab|delete|f2|home|end: to this window's focused control
    static const std::pair<const wchar_t*, UINT> keys[] = {
        {L"enter", VK_RETURN}, {L"esc", VK_ESCAPE}, {L"up", VK_UP},   {L"down", VK_DOWN}, {L"tab", VK_TAB},
        {L"delete", VK_DELETE}, {L"f2", VK_F2},     {L"home", VK_HOME}, {L"end", VK_END}};
    UINT vk = 0;
    for (auto& [name, code] : keys)
      if (arg == name) vk = code;
    HWND f = GetFocus();
    if (!vk || !f) out = L"error: key <name>";
    else {
      SendMessageW(f, WM_KEYDOWN, vk, 0);
      SendMessageW(f, WM_KEYUP, vk, 0xC0000001);
    }
  } else if (cmd == L"search") {
    ShowSideView(SideView::Search);
    search->FocusInput(arg);
    search->Start();
  } else if (cmd == L"find") {
    if (EditorGroup* g = ActiveGroup()) {
      g->Find(false);
      if (g->find->IsOpen()) {
        g->find->Open(false, arg);
        g->FindNext(1);
      }
    }
  } else if (cmd == L"term") RunInTerminal(arg);
  else if (cmd == L"size") {
    auto p = Split(arg, L' ');
    if (p.size() >= 2) SetWindowPos(hwnd, nullptr, 0, 0, _wtoi(p[0].c_str()), _wtoi(p[1].c_str()), SWP_NOMOVE | SWP_NOZORDER);
  } else if (cmd == L"theme") SetTheme(arg != L"light");
  else if (cmd == L"side") ShowSideView((SideView)std::clamp(_wtoi(arg.c_str()), 0, 6), false, true);
  else if (cmd == L"split") SplitEditor(true);
  else if (cmd == L"compare") {  // compare <fileA>|<fileB>
    auto p = Split(arg, L'|');
    string a, b;
    if (p.size() < 2 || !ReadAll(Trim(p[0]), a) || !ReadAll(Trim(p[1]), b)) out = L"error: compare <fileA>|<fileB>";
    else {
      wstring fa = Trim(p[0]), fb = Trim(p[1]);
      TextFormat ta = DetectFormat(a.data(), a.size(), false), tb = DetectFormat(b.data(), b.size(), false);
      OpenCompare(PathName(fa) + L" ↔ " + PathName(fb), ToUtf8(a.data(), a.size(), ta), ToUtf8(b.data(), b.size(), tb), fa, fb,
                  fa + L" ↔ " + fb, fb);
    }
  } else if (cmd == L"view") {  // view explorer|search|editor <op> [arg]: test hooks of the views
    size_t s1 = arg.find(L' ');
    wstring name = arg.substr(0, s1), rest = s1 == wstring::npos ? L"" : Trim(arg.substr(s1 + 1));
    size_t s2 = rest.find(L' ');
    wstring op = rest.substr(0, s2), oparg = s2 == wstring::npos ? L"" : Trim(rest.substr(s2 + 1));
    if (name == L"explorer") out = explorer->Remote(op, oparg);
    else if (name == L"search") out = search->Remote(op, oparg);
    else if (name == L"scm") out = scm->Remote(op, oparg);
    else if (name == L"outline") out = outline->Remote(op, oparg);
    else if (name == L"refs") out = refs->Remote(op, oparg);  // references and hierarchies (refsview.h)
    else if (name == L"editor" && ActiveGroup()) out = ActiveGroup()->Remote(op, oparg);
    else if (name == L"terminal") out = terminal->Remote(op, oparg);
    else if (name == L"csv") out = csvview::Remote(op, oparg);  // the CSV table (csvview.h)
    else if (name == L"markdown") {  // the Markdown preview (markdown.h): the active group's, else one shown beside it
      EditorGroup* mg = ActiveGroup();
      for (auto& g : groups_)
        if ((!mg || !mg->md->Current()) && g->md->Current()) mg = g.get();
      out = mg ? mg->md->Remote(op, oparg) : L"error: no group";
    }
    else out = L"error: view explorer|search|scm|outline|refs|editor|terminal|csv|markdown <op> [arg]";
  }
  else if (cmd == L"termlink") {  // termlink <x> <y>: Ctrl+click at a point of the terminal (DIPs)
    auto p = Split(arg, L' ');
    if (p.size() < 2 || !terminal->OpenLinkAt((float)_wtof(p[0].c_str()), (float)_wtof(p[1].c_str()))) out = L"error: no link";
  }
  else if (cmd == L"review") out = reviewView->Remote(arg);  // review diff|revert|accept <file> | checkpoint | ... (reviewview.cpp)
  else if (cmd == L"tree") {
    out.clear();
    EnumChildWindows(
        hwnd,
        [](HWND c, LPARAM p) -> BOOL {
          auto* o = (wstring*)p;
          wchar_t cls[64];
          GetClassNameW(c, cls, 64);
          RECT r;
          GetWindowRect(c, &r);
          MapWindowPoints(nullptr, GetAncestor(c, GA_ROOT), (POINT*)&r, 2);
          *o += Format(L"%s %s [%d,%d %dx%d] parent=%p\n", cls, IsWindowVisible(c) ? L"V" : L"-", r.left, r.top,
                       r.right - r.left, r.bottom - r.top, (void*)GetParent(c));
          return TRUE;
        },
        (LPARAM)&out);
  }
  else if (cmd == L"uia") {  // uia side|tabs|diff|status|activity|quick: what a screen reader is told a view shows (uia.h)
    Pane* sides[7] = {explorer, search, scm, reviewView, outline, folderCmp, refs};
    Pane* p = arg == L"side" ? sides[std::clamp((int)CurrentSideView(), 0, 6)] : arg == L"tabs" ? (Pane*)ActiveGroup() : arg == L"diff" ? ActiveGroup()->diff.get()
              : arg == L"status" ? (Pane*)status : arg == L"activity" ? (Pane*)activity : arg == L"quick" ? (Pane*)quick : nullptr;
    out = p ? uia::Dump(p) : L"error: uia side|tabs|diff|status|activity|quick";
  }
  else if (cmd == L"note") {  // the review notes (notes.h)
    size_t s1 = arg.find(L' ');
    out = notes::Remote(arg.substr(0, s1), s1 == wstring::npos ? L"" : Trim(arg.substr(s1 + 1)));
  }
  else if (cmd == L"bookmark") {  // bookmark toggle|next|prev|list|pick <row>|remove <row>|clear|clearall|state (bookmarks.h)
    size_t s1 = arg.find(L' ');
    out = bookmarks::Remote(arg.substr(0, s1), s1 == wstring::npos ? L"" : Trim(arg.substr(s1 + 1)));
  }
  else if (cmd == L"foldercmp") out = foldercmp::Remote(arg);  // foldercmp start <l>|<r>[|opts]|state|list|... (foldercmp.cpp)
  else if (cmd == L"history") {  // history state|list <path>|show <path>|pick <n>|compare <n>|restore <n>|... (localhistory.h)
    size_t s1 = arg.find(L' ');
    out = lhist::Remote(arg.substr(0, s1), s1 == wstring::npos ? L"" : Trim(arg.substr(s1 + 1)));
  }
  else if (cmd == L"autosave") out = autosave::Remote(arg);
  else if (cmd == L"mem") out = job::Remote(arg);  // mem state|fail|over|ui|off (job.cpp: memory that runs out, a test hook)
  else if (cmd == L"net") out = netio::Remote(arg);  // net state|delay <ms> (netio.h; the delay is a test hook)
  else if (cmd == L"log") out = logview::Remote(arg);  // log state|follow 1|0|filter ...|filterstate|jump n|... (logview.h)
  else if (cmd == L"update") out = update::Remote(arg);  // update state|click|tick|source <url> (update.h)
  else if (cmd == L"cli") out = cli::Remote(arg);  // cli state|help|setup values|setup read (cli.h)
  else if (cmd == L"mermaid") out = mermaid::Remote(arg);  // mermaid dump|check|time|fuzz <file>, blocks (mermaid.h)
  else if (cmd == L"mdhtml") out = mdhtml::Remote(arg);  // mdhtml <in.md> | <out.html> [| clip|export] (mdhtml.h)
  else if (cmd == L"print") out = print::Remote(arg);  // print to <file> [sel] [nolines] … | state | cancel (print.h)
  else if (cmd == L"htmlmd") out = htmlmd::Remote(arg);  // htmlmd <in.html> | <out.md> [| sourceURL], fuzz [n] [seed] (htmlmd.h)
  else if (cmd == L"quit") PostMessageW(hwnd, WM_CLOSE, 0, 0);
  else out = L"error: unknown remote command " + cmd;
  reply = Narrow(out);
}

// ---------------------------------------------------------------- window procedure
LRESULT Workbench::Proc(UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_SIZE:
      Layout();
      return 0;
    case WM_GETMINMAXINFO: {
      auto* mm = (MINMAXINFO*)lp;
      mm->ptMinTrackSize = {(LONG)(560 * dpi / 96), (LONG)(360 * dpi / 96)};
      return 0;
    }
    case WM_DPICHANGED: {
      dpi = g_testDpi > 0 ? g_testDpi : (float)HIWORD(wp);
      auto* r = (RECT*)lp;
      SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
      Layout();
      return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(hwnd, &ps);
      HBRUSH b = CreateSolidBrush(CR(g_theme.sideBg));
      FillRect(dc, &ps.rcPaint, b);
      DeleteObject(b);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_APP_RUN:
      DrainUIQueue();
      return 0;
    case WM_ACTIVATE:
      if (LOWORD(wp) == WA_INACTIVE) lastFocus_ = GetFocus();
      else if (terminal) RunOnUI([this] { terminal->WindowActivated(); });  // (it is in front only after this)
      return 0;
    case WM_SETFOCUS:
      if (lastFocus_ && IsWindow(lastFocus_) && IsChild(hwnd, lastFocus_)) SetFocus(lastFocus_);
      else FocusActiveEditor();
      return 0;
    case WM_ACTIVATEAPP:
      if (wp) RunOnUI([this] { CheckFilesOnDisk(); });
      else RunOnUI([] { autosave::WindowDeactivated(); });  // (onWindowChange / onFocusChange)
      return 0;
    case WM_TIMER:
      if (wp == TIMER_GIT) {
        KillTimer(hwnd, TIMER_GIT);
        git::Refresh(root);
      } else if (wp == TIMER_AUTOSAVE) {
        SaveSession();
        lang::service::Idle();
      } else if (wp == TIMER_COMPARE) {
        RefreshBufferCompares();
      } else if (wp == TIMER_BACKUP) {
        job::KeepReserve();
        if (job::PaintFailed()) RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
        if (job::UiMissed()) Notify(L"内存不足，操作没有完成。", 2);
        git::RefreshLost();
        BackupUnsaved();
      } else if (wp == TIMER_ROOT) {
        ProbeRoot(false);
      } else if (wp == TIMER_REVIEW) {
        KillTimer(hwnd, TIMER_REVIEW);
        ReconcileReview();
      }
      return 0;
    case WM_SETTINGCHANGE:
      if (lp && wcscmp((const wchar_t*)lp, L"ImmersiveColorScheme") == 0 &&
          settings::Get(L"workbench", L"theme", L"auto") == L"auto") {
        bool dark = SystemPrefersDark();
        if (dark != g_theme.dark) SetTheme(dark);
      }
      break;
    case WM_DROPFILES: {
      HDROP drop = (HDROP)wp;
      UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
      std::vector<wstring> files;
      for (UINT i = 0; i < n; i++) {
        wchar_t buf[MAX_PATH * 4];
        if (DragQueryFileW(drop, i, buf, (UINT)std::size(buf))) files.push_back(buf);
      }
      DragFinish(drop);
      HandleArgs(files, L"");
      return 0;
    }
    case WM_COPYDATA: {
      if (closing_) return 0;  // (sent while the windows are being destroyed: the helper editor may be gone)
      auto* cd = (COPYDATASTRUCT*)lp;
      std::optional<job::Critical> hook;  // (the test hook that refuses this thread's memory can be ended again)
      if (cd->dwData == 2 && std::wstring_view((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t)).find(L"\nmem ") != std::wstring_view::npos) hook.emplace();
      wstring data((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t));
      auto parts = Split(data, L'\n');
      if (cd->dwData == 1) {  // args: cwd \n arg \n arg...
        wstring cwd = parts.empty() ? L"" : parts[0];
        std::vector<wstring> args(parts.begin() + (parts.empty() ? 0 : 1), parts.end());
        HandleArgs(args, cwd);
        return 1;
      }
      if (cd->dwData == 4)  // a launcher's request (--wait / --diff / --merge / stdin): cwd \n token... (cli.h)
        return cli::HandleRequest(std::vector<wstring>(parts.begin() + (parts.empty() ? 0 : 1), parts.end()), true) ? 1 : 0;
      if (cd->dwData == 5) return update::CloseRequested(data);  // another window installs an update (update.h)
      if (cd->dwData == 3) {  // a new process asks which window should take a path: 10 + how well it fits here
        wstring p = NormPath(data);
        if (root.empty()) return 10 + (docs_.empty() ? 1 : 0);  // 1: nothing open, free to take a folder
        if (PathUnder(p, root)) return 10 + (PathUnder(root, p) ? 3 : 2);  // 3: this folder itself, 2: inside it
        return 10;
      }
      if (cd->dwData == 2 && parts.size() >= 2) {  // remote: replyFile \n command
        string reply;
        wstring cmdline = data.substr(parts[0].size() + 1);
        RemoteCommand(cmdline, reply);
        WriteAtomic(parts[0], reply);
        return 1;
      }
      return 0;
    }
    case WM_QUERYENDSESSION:
      // Windows is shutting down or restarting: nobody gets asked, so keep the unsaved changes for next time
      {
        job::Critical c;
        BackupUnsaved();
        SaveSession();
      }
      return TRUE;
    case WM_CLOSE: {
      ScopeExit stays{[this] {
        if (!closing_) update::CloseRefused();
      }};
      // Asked again (from the taskbar) while a question of ours is open: that one is answered first. Its caller is
      // still running and uses what closing would destroy.
      if (!IsWindowEnabled(hwnd)) {
        SetForegroundWindow(GetLastActivePopup(hwnd));
        return 0;
      }
      // sent while a keyboard macro plays (it lets sent messages through): the play stops first, then this again
      if (macro::Playing()) {
        macro::CancelPlay();
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return 0;
      }
      if (BackgroundWorkBlocks(L"关闭窗口")) return 0;
      std::vector<Doc*> all;
      for (auto& d : docs_) all.push_back(d.get());
      if (!ConfirmClose(all)) return 0;
      if (!netio::WaitSaves(nullptr)) return 0;  // (writes of tabs closed before: the process must not cut them off)
      SaveSession();
      for (auto& d : docs_) d->dirty = false;
      BackupClear();
      autosave::FlushHistory();
      lhist::Drain(1500);  // what local history has queued is written before the process ends
      closing_ = true;
      DestroyWindow(hwnd);
      return 0;
    }
    case WM_DESTROY:
      closing_ = true;
      logview::Shutdown();  // (its readers and filters stop and are joined)
      cli::Shutdown();      // (launchers waiting for files of this window are released)
      print::Shutdown();    // (a print still running is withdrawn, its half-written file deleted)
      update::Closed();     // (the installer of an update waits for this process to end)
      watcher_.reset();
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

Workbench::Workbench() = default;
Workbench::~Workbench() = default;
