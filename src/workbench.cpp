#include "workbench.h"

#include <dwmapi.h>
#include <shlwapi.h>
#include <psapi.h>
#include <uxtheme.h>
#include <wincodec.h>

#include "chrome.h"
#include "commands.h"
#include "editor.h"
#include "explorer.h"
#include "files.h"
#include "findbar.h"
#include "fswatch.h"
#include "hugedoc.h"
#include "imageview.h"
#include "languages.h"
#include "proc.h"
#include "quickpick.h"
#include "scm.h"
#include "search.h"
#include "settings.h"
#include "terminal.h"

Workbench* g_wb = nullptr;
void DrainUIQueue();

enum { TIMER_GIT = 101, TIMER_INDEX = 102, TIMER_AUTOSAVE = 103 };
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
  wc.lpfnWndProc = MainProc;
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
  CreateWindowExW(WS_EX_ACCEPTFILES, L"GlanceMain", L"Glance", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, w, h, nullptr,
                  nullptr, g_hInst, nullptr);
  if (!hwnd) return false;
  dpi = (float)GetDpiForWindow(hwnd);
  InitRunOnUI(hwnd);
  ApplyWindowDark(hwnd, g_theme.dark);
  LoadDarkApi();
  if (pSetPreferredAppMode) pSetPreferredAppMode(g_theme.dark ? 2 : 3);
  if (pFlushMenuThemes) pFlushMenuThemes();

  editorZoom = settings::GetInt(L"editor", L"zoom", 0);
  sidebarW = (float)settings::GetInt(L"layout", L"sidebarW", 260);
  panelH = (float)settings::GetInt(L"layout", L"panelH", 260);
  sidebarOn_ = settings::GetBool(L"layout", L"sidebar", true);
  side_ = (SideView)std::clamp(settings::GetInt(L"layout", L"side", 0), 0, 2);
  CreateChildren();
  RegisterCommands();
  ShowWindow(hwnd, max ? SW_SHOWMAXIMIZED : nCmdShow);
  Layout();
  UpdateStatus();
  UpdateTitle();
  SetTimer(hwnd, TIMER_AUTOSAVE, 60000, nullptr);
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
  terminal->ApplyZoom(0);
  terminal->onClosePanel = [this] { ShowPanel(false); };
  terminal->onToggleMaximize = [this] { ToggleMaximizePanel(); };

  status = new StatusBar();
  status->Create(hwnd);

  quick = new QuickPick();
  quick->CreatePick(hwnd);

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
    if (!groups_.empty())
      for (auto& d : docs_)
        if (d->kind == DocKind::Text && !d->path.empty() && d->gitBaseState != 1) groups_[0]->RefreshGitBase(d.get());
  };
  fileindex::onReady = [this] { sym::Rebuild(root); };
  sym::onReady = [this] {
    for (auto& g : groups_) g->RefreshSemantic();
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
  Pane* views[3] = {explorer, search, scm};
  for (int i = 0; i < 3; i++) {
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
    Pane* views[3] = {explorer, search, scm};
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
  }
}

void Workbench::ToggleSidebar() {
  sidebarOn_ = !sidebarOn_;
  Layout();
  if (!sidebarOn_) FocusActiveEditor();
}

void Workbench::ShowPanel(bool on, bool focus) {
  if (on && !terminal->HasSessions()) terminal->NewSession();
  bool wasFocused = TerminalFocused();
  panelOn_ = on;
  if (!on) panelMax_ = false;
  Layout();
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

bool Workbench::TerminalFocused() const { return terminal && GetFocus() == terminal->hwnd; }

void Workbench::RunInTerminal(const wstring& cmd) {
  ShowPanel(true, true);
  terminal->Send(cmd + L"\r");
}

void Workbench::NewTerminal(const wstring& cwd) {
  panelOn_ = true;
  terminal->NewSession(L"", cwd);
  Layout();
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
    if ((d->kind == DocKind::Text || d->kind == DocKind::Huge || d->kind == DocKind::Image) && !d->path.empty() && IEq(d->path, path)) return d;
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
  ReleaseDoc(d);
}

Doc* Workbench::OpenFile(const wstring& rawPath, int line, int col, int group, bool focus) {
  wstring path = NormPath(FullPath(rawPath));
  if (IsDir(path)) {
    OpenFolder(path);
    return nullptr;
  }
  EditorGroup* g = group >= 0 && group < (int)groups_.size() ? groups_[group].get() : ActiveGroup();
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
    } else if (!LoadDoc(d, &err)) {
      Notify(L"无法打开 " + path + L": " + err, 2);
      return nullptr;
    }
    docs_.push_back(d);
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

void Workbench::NewFile() {
  DocPtr d = MakeTextDoc(L"", "", PlainLang(), false);
  d->untitled = ++untitledCounter_;
  d->title = Format(L"Untitled-%d", d->untitled);
  d->tip = d->title;
  docs_.push_back(d);
  ActiveGroup()->ShowDoc(d, true);
}

void Workbench::OpenDiff(const wstring& path, bool staged) {
  auto st = git::RepoFor(path);
  if (!st->repo) return;
  wstring rel = PathRel(path, st->top);
  std::replace(rel.begin(), rel.end(), L'\\', L'/');
  bool untracked = false;
  for (auto& c : st->changes)
    if (IEq(c.path, path) && c.x == L'?') untracked = true;
  wstring args = untracked ? L"diff --no-index -- /dev/null " + QuoteArg(rel)
                           : (staged ? L"diff --cached -- " : L"diff -- ") + QuoteArg(rel);
  ProcResult r = Git(st->top, args);
  if (r.out.empty()) {
    if (!r.ok() && !r.err.empty()) Notify(L"git diff 失败: " + Trim(Widen(r.err)), 2);
    else OpenFile(path, -1, -1, -1, false);
    return;
  }
  wstring title = PathName(path) + (staged ? L" (已暂存)" : L" (工作区)");
  // reuse an existing diff document for the same file/state
  for (auto& d : docs_) {
    if (d->kind == DocKind::Diff && IEq(d->diffPath, path) && d->diffStaged == staged) {
      ReplaceDocText(d.get(), r.out, true);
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
}

void Workbench::OpenPreview(DocPtr src, bool beside) {
  if (!src) return;
  DocPtr pv;
  for (auto& d : docs_)
    if (d->kind == DocKind::Preview && d->source.lock() == src) pv = d;
  if (!pv) {
    pv = std::make_shared<Doc>();
    pv->kind = DocKind::Preview;
    pv->source = src;
    pv->svgPreview = IsSvgDoc(src.get());
    pv->title = L"预览 " + src->title;
    pv->tip = (pv->svgPreview ? L"SVG 预览: " : L"Markdown 预览: ") + src->DisplayPath();
    pv->readOnly = true;
    pv->lang = src->lang;
    docs_.push_back(pv);
  }
  EditorGroup* srcGroup = ActiveGroup();
  if (srcGroup) {
    if (auto c = srcGroup->GetCursor(); c.valid) pv->previewScrollLine = (int)c.line - 1;
  }
  EditorGroup* target = beside ? SplitEditor(false) : ActiveGroup();
  // SplitEditor duplicates the current document; replace it with the preview
  target->ShowDoc(pv, false);
  if (beside && srcGroup && target != srcGroup) {
    int dup = target->IndexOf(src.get());
    if (dup >= 0 && target->tabs.size() > 1) target->CloseTab(dup, false);
    SetActiveGroup(srcGroup);
    srcGroup->FocusEditor();
  }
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
    if (d->dirty && (d->kind == DocKind::Text || d->kind == DocKind::Huge)) ok &= ActiveGroup()->Save(d.get(), false);
  return ok;
}

bool Workbench::ConfirmClose(std::vector<Doc*> docs) {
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
  int r = Ask(q, MB_YESNOCANCEL | MB_ICONWARNING);
  if (r == IDCANCEL) return false;
  if (r == IDYES) {
    for (Doc* d : dirty)
      if (!ActiveGroup()->Save(d, false)) return false;
  }
  return true;
}

void Workbench::DocChanged(Doc* d) {
  for (auto& g : groups_)
    if (g->IndexOf(d) >= 0) g->Invalidate();
  UpdateTitle();
  UpdateStatus();
}

void Workbench::ReloadIfChanged(Doc* d, bool force) {
  if (!d || d->path.empty() || d->loading) return;
  if (d->kind != DocKind::Text && d->kind != DocKind::Huge && d->kind != DocKind::Image) return;
  uint64_t t = FileTime(d->path);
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
  if (t == d->mtime && !force) return;
  if (d->kind == DocKind::Image) {
    d->mtime = t;
    d->size = FileSize(d->path);
    for (auto& g : groups_)
      if (g->img->Current() == d) g->img->Reload();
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
    if (Ask(L"\"" + d->title + L"\" 已在磁盘上更改，但编辑器中有未保存的更改。\n\n是否重新加载并放弃你的更改？",
            MB_YESNO | MB_ICONWARNING) != IDYES)
      return;
  }
  ActiveGroup()->Reload(d);
}

void Workbench::CheckFilesOnDisk() {
  std::vector<DocPtr> list = docs_;
  for (auto& d : list) ReloadIfChanged(d.get());
}

// ---------------------------------------------------------------- code navigation
bool Workbench::CurrentNav(NavPos& p) const {
  EditorGroup* g = ActiveGroup();
  Doc* d = g ? g->Current() : nullptr;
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
    if (b.doc.lock() == p.doc.lock() && b.line == p.line) navBack_.pop_back();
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
  if (l.path.empty() || (cur && !cur->path.empty() && IEq(l.path, cur->path))) {
    if (cur && g->Current() != cur.get()) g->ShowDoc(cur, true);
    g->GotoLine(l.s.line + 1, l.s.col16 + 1, len, true);
    return;
  }
  if (!OpenFile(l.path, -1, -1, -1, true)) return;
  ActiveGroup()->GotoLine(l.s.line + 1, l.s.col16 + 1, len, true);
}

void Workbench::PickLocation(const std::vector<sym::Location>& locs, const wstring& word, const DocPtr& cur) {
  std::vector<PickItem> items;
  std::weak_ptr<Doc> wcur = cur;
  for (auto& l : locs) {
    PickItem it;
    wstring name = Widen(l.s.name);
    it.label = l.s.container.empty() ? name : Widen(l.s.container) + L"::" + name;
    wstring file = l.path.empty() ? (cur ? cur->DisplayPath() : L"") : l.path;
    if (!root.empty() && PathUnder(file, root)) file = PathRel(file, root);
    it.desc = Format(L"%s:%d", file.c_str(), l.s.line + 1);
    it.detail = wstring(sym::KindName(l.s.kind)) + (l.s.decl ? L" (声明)" : L"");
    it.icon = sym::KindIcon(l.s.kind);
    it.accept = [this, l, wcur] { GoToLocation(l, wcur.lock()); };
    items.push_back(std::move(it));
  }
  quick->OpenList(Format(L"\"%s\" 的定义 (%d)", word.c_str(), (int)locs.size()), std::move(items));
}

void Workbench::OnFsChanged(const std::vector<wstring>& paths) {
  explorer->OnFsChanged(paths);
  bool work = false;
  for (auto& p : paths) {
    if (DocPtr d = FindDoc(p)) ReloadIfChanged(d.get());
    if (!git::IsInternalPath(p)) work = true;
    // a repository appeared (git init / clone / folder moved in) or went away
    if (IEq(PathName(p), L".git") || (paths.size() <= 64 && IsDir(p + L"\\.git"))) git::Rescan();
  }
  RefreshGit();
  if (work) SetTimer(hwnd, TIMER_INDEX, 1500, nullptr);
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

void Workbench::OpenFolder(const wstring& dirIn, bool restoreSession) {
  wstring dir = NormPath(FullPath(dirIn));
  if (!IsDir(dir)) {
    Notify(L"文件夹不存在: " + dir, 2);
    return;
  }
  if (IEq(dir, root)) return;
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
  root = dir;
  untitledCounter_ = 0;
  watcher_.reset();
  watcher_ = std::make_unique<FsWatcher>(root, [this](std::vector<wstring> v) { OnFsChanged(v); });
  explorer->SetRoot(root);
  search->Clear();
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
    for (auto& f : files) {
      auto parts = Split(f, L'\t');  // group, path, line
      if (parts.size() < 3) continue;
      int gi = std::clamp(_wtoi(parts[0].c_str()), 0, (int)groups_.size() - 1);
      if (!IsFile(parts[1])) continue;
      Doc* d = OpenFile(parts[1], -1, -1, gi, false);
      int line = _wtoi(parts[2].c_str());
      if (d && line > 1) groups_[gi]->GotoLine(line, -1, 0, false);
    }
    for (int gi = 0; gi < (int)groups_.size(); gi++) {
      int a = settings::GetInt(sec.c_str(), Format(L"active%d", gi).c_str(), 0);
      if (a >= 0 && a < (int)groups_[gi]->tabs.size()) groups_[gi]->ActivateTab(a, false);
      else if (groups_[gi]->tabs.empty() && gi > 0) CloseGroup(groups_[gi].get());
    }
    restoring = false;
    activeGroup_ = 0;
  }
  Layout();
  UpdateTitle();
  UpdateStatus();
  FocusActiveEditor();
}

void Workbench::CloseFolder() {
  std::vector<Doc*> all;
  for (auto& d : docs_) all.push_back(d.get());
  if (!ConfirmClose(all)) return;
  SaveSession();
  while (groups_.size() > 1) CloseGroup(groups_[1].get());
  for (auto& d : docs_) d->dirty = false;
  groups_[0]->CloseAll(false);
  root.clear();
  watcher_.reset();
  explorer->SetRoot(L"");
  search->Clear();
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

void Workbench::OpenFolderDialog() {
  ComPtr<IFileOpenDialog> dlg;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
  DWORD opts;
  dlg->GetOptions(&opts);
  dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
  dlg->SetTitle(L"打开文件夹");
  if (FAILED(dlg->Show(hwnd))) return;
  ComPtr<IShellItem> item;
  if (FAILED(dlg->GetResult(&item))) return;
  PWSTR p = nullptr;
  if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
    wstring dir = p;
    CoTaskMemFree(p);
    OpenFolder(dir);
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

// ---------------------------------------------------------------- session
void Workbench::SaveSession() {
  if (!hwnd) return;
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
  settings::SetInt(L"layout", L"side", (int)side_);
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
      if (d->path.empty() || (d->kind != DocKind::Text && d->kind != DocKind::Huge)) continue;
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
  if (!args.empty()) {
    HandleArgs(args, L"");
    if (!root.empty() || !docs_.empty()) return;
  }
  wstring last = settings::Get(L"app", L"lastFolder");
  if (!last.empty() && IsDir(last)) OpenFolder(last, true);
  else {
    status->noFolder = root.empty();
    UpdateStatus();
  }
}

void Workbench::HandleArgs(const std::vector<wstring>& args, const wstring& cwd) {
  std::vector<wstring> files;
  wstring folder;
  for (auto& a : args) {
    if (a.empty() || a[0] == L'-') continue;
    wstring p = a;
    int line = -1;
    // "file:line" (but not "C:\...")
    size_t colon = p.rfind(L':');
    if (colon != wstring::npos && colon > 1 && colon + 1 < p.size() && iswdigit(p[colon + 1])) {
      line = _wtoi(p.c_str() + colon + 1);
      p = p.substr(0, colon);
    }
    if (!cwd.empty() && PathIsRelativeW(p.c_str())) p = PathJoin(cwd, p);
    p = NormPath(FullPath(p));
    if (IsDir(p)) folder = p;
    else files.push_back(line > 0 ? p + L"\t" + std::to_wstring(line) : p);
  }
  if (!folder.empty()) OpenFolder(folder, files.empty());
  for (auto& f : files) {
    auto parts = Split(f, L'\t');
    int line = parts.size() > 1 ? _wtoi(parts[1].c_str()) : -1;
    if (!IsFile(parts[0])) {
      // create on save: open an empty document bound to the path
      Notify(L"文件不存在: " + parts[0], 1);
      continue;
    }
    OpenFile(parts[0], line, -1, -1, true);
  }
  if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
  SetForegroundWindow(hwnd);
}

// ---------------------------------------------------------------- status & title
void Workbench::UpdateTitle() {
  Doc* d = ActiveDoc();
  wstring t;
  if (d) t = (d->dirty ? L"● " : L"") + d->title + L" - ";
  if (!root.empty()) t += PathName(root) + L" - ";
  t += L"Glance";
  SetWindowTextW(hwnd, t.c_str());
  if (explorer)
    explorer->SetActiveFile(d && (d->kind == DocKind::Text || d->kind == DocKind::Huge || d->kind == DocKind::Image) ? d->path : L"");
}

void Workbench::UpdateStatus() {
  if (!status) return;
  status->noFolder = root.empty();
  auto& L = status->left;
  auto& R = status->right;
  L.clear();
  R.clear();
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
    br.text = (git::Repos().size() > 1 ? git::RepoName(*st) + L" · " : L"") + st->branch + (dirty ? L"*" : L"");
    br.tip = L"签出分支/标记... (" + st->branch + L") — " + st->top;
    br.onClick = [this] { scm->PickBranch(); };
    L.push_back(br);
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
  Doc* d = ActiveDoc();
  EditorGroup* g = ActiveGroup();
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
      hm.tip = L"大文件模式：" + FormatSize(d->size) + L"，内存映射，按需解码";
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
};
LRESULT CALLBACK PromptProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  auto* st = (PromptState*)GetWindowLongPtrW(h, GWLP_USERDATA);
  switch (m) {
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
    wc.lpfnWndProc = PromptProc;
    wc.hInstance = g_hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"GlancePrompt";
    RegisterClassW(&wc);
    reg = true;
  }
  float s = dpi / 96.f;
  auto P = [s](int v) { return (int)(v * s); };
  RECT wr;
  GetWindowRect(hwnd, &wr);
  RECT rc{0, 0, P(420), P(132)};
  AdjustWindowRectExForDpi(&rc, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME, (UINT)dpi);
  int w = rc.right - rc.left, h = rc.bottom - rc.top;
  int x = wr.left + (wr.right - wr.left - w) / 2, y = wr.top + P(120);
  PromptState st;
  st.value = value;
  HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"GlancePrompt", title.c_str(), WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, w,
                             h, hwnd, nullptr, g_hInst, nullptr);
  SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)&st);
  ApplyWindowDark(dlg, g_theme.dark);
  HFONT font = UiHFont(dpi);
  HWND lbl = CreateWindowExW(0, L"STATIC", label.c_str(), WS_CHILD | WS_VISIBLE, P(16), P(14), P(388), P(20), dlg, nullptr,
                             g_hInst, nullptr);
  st.edit = CreateWindowExW(0, L"EDIT", value.c_str(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL, P(16),
                            P(40), P(388), P(26), dlg, (HMENU)100, g_hInst, nullptr);
  HWND ok = CreateWindowExW(0, L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, P(224), P(86),
                            P(86), P(28), dlg, (HMENU)IDOK, g_hInst, nullptr);
  HWND cancel = CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP, P(318), P(86), P(86), P(28), dlg,
                                (HMENU)IDCANCEL, g_hInst, nullptr);
  for (HWND c : {lbl, st.edit, ok, cancel}) {
    SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
    if (g_theme.dark) SetWindowTheme(c, L"DarkMode_Explorer", nullptr);
  }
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
  add(m, L"file.openFolder");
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
  sep(m);
  HMENU view = CreatePopupMenu();
  add(view, L"view.explorer");
  add(view, L"view.search");
  add(view, L"view.scm");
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
  sep(m);
  add(m, L"view.toggleTheme");
  add(m, L"workbench.openSettings");
  add(m, L"help.keybindings");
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
  cmds::Add(L"workbench.gotoLine", L"转到行/列...", L"Ctrl+G", [this] { quick->Open(L":"); }, hasDoc);
  cmds::Add(L"file.new", L"新建文本文件", L"Ctrl+N", [this] { NewFile(); });
  cmds::Add(L"file.open", L"打开文件...", L"Ctrl+O", [this] { OpenFileDialog(); });
  cmds::Add(L"file.openFolder", L"打开文件夹...", L"Ctrl+K Ctrl+O", [this] { OpenFolderDialog(); });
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
  cmds::Add(L"file.save", L"保存", L"Ctrl+S", [this, G] { G()->Save(ActiveDoc(), false); }, hasDoc, true);
  cmds::Add(L"file.saveAs", L"另存为...", L"Ctrl+Shift+S", [this, G] { G()->Save(ActiveDoc(), true); }, hasDoc);
  cmds::Add(L"file.saveAll", L"全部保存", L"Ctrl+K S", [this] { SaveAll(); });
  cmds::Add(L"file.revert", L"还原文件", L"", [this, G] {
    if (Doc* d = ActiveDoc()) G()->Reload(d);
  }, editable);
  cmds::Add(L"file.revealInExplorer", L"在文件资源管理器中显示", L"Shift+Alt+R", [this] {
    Doc* d = ActiveDoc();
    if (d && !d->path.empty()) RevealInExplorer(d->path);
    else if (!root.empty()) RevealInExplorer(root);
  });
  cmds::Add(L"file.copyPath", L"复制活动文件的路径", L"Shift+Alt+C", [this] {
    Doc* d = ActiveDoc();
    if (d && !d->path.empty()) SetClipboardText(hwnd, d->path);
  }, hasDoc);
  cmds::Add(L"file.copyRelativePath", L"复制活动文件的相对路径", L"Ctrl+K Ctrl+Shift+C", [this] {
    Doc* d = ActiveDoc();
    if (d && !d->path.empty()) SetClipboardText(hwnd, root.empty() ? d->path : PathRel(d->path, root));
  }, hasDoc);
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

  // code navigation
  auto codeDoc = [this] {
    Doc* d = ActiveDoc();
    return d && d->kind == DocKind::Text && d->sdoc && sym::Supported(d->lang);
  };
  cmds::Add(L"editor.goToDefinition", L"转到定义", L"F12", [G] { G()->GoToDefinition(); }, textDoc);
  cmds::Add(L"editor.findReferences", L"查找所有引用", L"Shift+F12", [this, G] {
    wstring w = G()->WordAtCaret();
    if (w.empty()) return;
    ShowSideView(SideView::Search, false, false);
    search->SearchWord(w);
  }, textDoc);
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
  cmds::Add(L"editor.toggleWordWrap", L"切换自动换行", L"Alt+Z", [this] {
    bool on = !settings::GetBool(L"editor", L"wordWrap", false);
    for (auto& g : groups_) g->SetWrap(on);
  });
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

  // image viewer
  auto imgShown = [this] {
    EditorGroup* g = ActiveGroup();
    return g && g->Current() && g->img->Visible() && g->img->Current() == g->Current();
  };
  cmds::Add(L"image.zoomIn", L"图片: 放大", L"", [this] { ActiveGroup()->img->ApplyZoomKey(1); }, imgShown);
  cmds::Add(L"image.zoomOut", L"图片: 缩小", L"", [this] { ActiveGroup()->img->ApplyZoomKey(-1); }, imgShown);
  cmds::Add(L"image.zoomFit", L"图片: 适应窗口", L"", [this] { ActiveGroup()->img->ApplyZoomKey(0); }, imgShown);
  cmds::Add(L"image.zoomActual", L"图片: 实际大小 (100%)", L"", [this] { ActiveGroup()->img->ApplyZoomKey(2); }, imgShown);

  // views
  cmds::Add(L"view.explorer", L"显示资源管理器", L"Ctrl+Shift+E", [this] { ShowSideView(SideView::Explorer); }, nullptr, true);
  cmds::Add(L"view.search", L"显示搜索", L"Ctrl+Shift+H", [this] { ShowSideView(SideView::Search); }, nullptr, true);
  cmds::Add(L"view.scm", L"显示源代码管理", L"Ctrl+Shift+G", [this] { ShowSideView(SideView::Scm); }, nullptr, true);
  cmds::Add(L"view.toggleSidebar", L"切换主侧栏可见性", L"Ctrl+B", [this] { ToggleSidebar(); }, nullptr, true);
  cmds::Add(L"terminal.toggle", L"切换终端", L"Ctrl+`", [this] { TogglePanel(); }, nullptr, true);
  cmds::Add(L"terminal.new", L"新建终端", L"Ctrl+Shift+`", [this] { NewTerminal(); }, nullptr, true);
  cmds::Add(L"panel.toggle", L"切换面板", L"Ctrl+J", [this] {
    if (panelOn_) ShowPanel(false);
    else ShowPanel(true, true);
  }, nullptr, true);
  cmds::Add(L"panel.maximize", L"最大化/还原面板", L"", [this] { ToggleMaximizePanel(); });
  cmds::Add(L"terminal.kill", L"终止活动终端", L"", [this] { terminal->KillActive(); }, [this] { return terminal->HasSessions(); });
  cmds::Add(L"terminal.clear", L"清除终端", L"", [this] { terminal->Clear(); }, [this] { return terminal->HasSessions(); });
  cmds::Add(L"view.zoomIn", L"放大", L"Ctrl+=", [this] { ApplyZoom(1); }, nullptr, true);
  cmds::Add(L"view.zoomOut", L"缩小", L"Ctrl+-", [this] { ApplyZoom(-1); }, nullptr, true);
  cmds::Add(L"view.zoomReset", L"重置缩放", L"Ctrl+0", [this] { ApplyZoom(-editorZoom); }, nullptr, true);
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
  cmds::Add(L"git.pull", L"Git: 拉取", L"", [this] { scm->Pull(); }, repo);
  cmds::Add(L"git.push", L"Git: 推送", L"", [this] { scm->Push(); }, repo);
  cmds::Add(L"git.fetch", L"Git: 抓取", L"", [this] { scm->Fetch(); }, repo);
  cmds::Add(L"git.checkout", L"Git: 签出到...", L"", [this] { scm->PickBranch(); }, repo);
  cmds::Add(L"git.log", L"Git: 查看提交历史", L"", [this] { scm->ShowLog(); }, repo);
  cmds::Add(L"git.stageAll", L"Git: 暂存所有更改", L"", [this] { scm->StageAll(true); }, repo);
  cmds::Add(L"git.unstageAll", L"Git: 取消暂存所有更改", L"", [this] { scm->StageAll(false); }, repo);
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
  cmds::Add(L"git.fileHistory", L"Git: 查看当前文件历史", L"", [this] {
    Doc* d = ActiveDoc();
    if (!d || d->path.empty()) return;
    auto st = git::RepoFor(d->path);
    if (!st->repo) return;
    ProcResult r = Git(st->top, L"log -n 300 --date=format:\"%Y-%m-%d %H:%M\" --pretty=format:%h%x09%ad%x09%an%x09%s -- " +
                                    QuoteArg(PathRel(d->path, st->top)));
    std::vector<PickItem> items;
    wstring top = st->top, rel = PathRel(d->path, st->top);
    for (auto& line : Split(Widen(r.out), L'\n')) {
      auto f = Split(line, L'\t');
      if (f.size() < 4) continue;
      PickItem it;
      it.icon = ic::GitCommit;
      it.label = f[3];
      it.desc = f[0];
      it.detail = f[2] + L" · " + f[1];
      wstring hash = f[0];
      it.accept = [this, top, hash, rel] {
        ProcResult s = Git(top, L"show " + hash + L" -- " + QuoteArg(rel));
        OpenVirtual(PathName(rel) + L" @ " + hash, s.out, L"diff");
      };
      items.push_back(std::move(it));
    }
    if (items.empty()) Notify(L"此文件没有提交历史。", 1);
    else quick->OpenList(L"文件历史: " + rel, std::move(items));
  }, repo);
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

  // misc
  cmds::Add(L"workbench.openSettings", L"打开设置文件 (glance.ini)", L"Ctrl+,", [this] { OpenFile(settings::Path()); });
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
    Ask(L"Glance 0.2\n轻量级原生代码阅读器/编辑器\n\nWin32 + Direct2D + Scintilla/Lexilla + md4c + libvterm\n\n"
        L"当前内存 (私有): " + FormatSize(pm.PrivateUsage) + L"\n设置文件: " + settings::Path(),
        MB_OK | MB_ICONINFORMATION);
  });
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
      static const wchar_t* kinds[] = {L"text", L"huge", L"preview", L"diff", L"image"};
      wstring info = Format(L"%d.%d %s%s%s kind=%s lang=%s enc=%s eol=%s", gi, i, i == g->active ? L"*" : L"",
                            i == g->previewTab ? L"(preview)" : L"", d->title.c_str(), kinds[(int)d->kind],
                            d->lang ? d->lang->id : L"-", EncName(d->fmt).c_str(), EolName(d->fmt.eol));
      if (d->dirty) info += L" dirty";
      if (d->loading) info += L" loading";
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
  auto idx = fileindex::Get();
  kv(L"indexedFiles", std::to_wstring(idx ? idx->size() : 0));
  kv(L"status", status->message);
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
    } else out = L"error: no text editor";
  } else if (cmd == L"goto") {
    int line = 0, col = -1;
    swscanf_s(arg.c_str(), L"%d:%d", &line, &col);
    if (EditorGroup* g = ActiveGroup()) g->GotoLine(line, col);
  } else if (cmd == L"quick") {
    quick->Open(arg);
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
  else if (cmd == L"side") ShowSideView((SideView)std::clamp(_wtoi(arg.c_str()), 0, 2), false, true);
  else if (cmd == L"split") SplitEditor(true);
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
      dpi = HIWORD(wp);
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
      return 0;
    case WM_SETFOCUS:
      if (lastFocus_ && IsWindow(lastFocus_) && IsChild(hwnd, lastFocus_)) SetFocus(lastFocus_);
      else FocusActiveEditor();
      return 0;
    case WM_ACTIVATEAPP:
      if (wp) RunOnUI([this] { CheckFilesOnDisk(); });
      return 0;
    case WM_TIMER:
      if (wp == TIMER_GIT) {
        KillTimer(hwnd, TIMER_GIT);
        git::Refresh(root);
      } else if (wp == TIMER_INDEX) {
        KillTimer(hwnd, TIMER_INDEX);
        if (!root.empty()) fileindex::Rebuild(root);
      } else if (wp == TIMER_AUTOSAVE) {
        SaveSession();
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
      auto* cd = (COPYDATASTRUCT*)lp;
      wstring data((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t));
      auto parts = Split(data, L'\n');
      if (cd->dwData == 1) {  // args: cwd \n arg \n arg...
        wstring cwd = parts.empty() ? L"" : parts[0];
        std::vector<wstring> args(parts.begin() + (parts.empty() ? 0 : 1), parts.end());
        HandleArgs(args, cwd);
        return 1;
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
      SaveSession();
      return TRUE;
    case WM_CLOSE: {
      std::vector<Doc*> all;
      for (auto& d : docs_) all.push_back(d.get());
      if (!ConfirmClose(all)) return 0;
      SaveSession();
      for (auto& d : docs_) d->dirty = false;
      DestroyWindow(hwnd);
      return 0;
    }
    case WM_DESTROY:
      watcher_.reset();
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

Workbench::Workbench() = default;
Workbench::~Workbench() = default;
