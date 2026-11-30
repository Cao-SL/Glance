// The main window: layout of activity bar, side bar, editor groups, panel and status bar.
#pragma once
#include "doc.h"
#include "pane.h"

class EditorGroup;
class ActivityBar;
class StatusBar;
class Sash;
class QuickPick;
class ExplorerView;
class SearchView;
class ScmView;
class TerminalPanel;
class FsWatcher;

enum class SideView { Explorer = 0, Search = 1, Scm = 2 };

class Workbench {
 public:
  HWND hwnd = nullptr;
  float dpi = 96;
  wstring root;  // workspace folder, "" when none

  Workbench();
  ~Workbench();
  bool Create(int nCmdShow);
  void Restore(const std::vector<wstring>& args);  // session or command-line files
  bool HandleKey(MSG& m);                         // global keybindings; true if consumed
  void HandleArgs(const std::vector<wstring>& args, const wstring& cwd);

  // workspace
  void OpenFolder(const wstring& dir, bool restoreSession = true);
  void OpenFolderDialog();
  void OpenFileDialog();
  void CloseFolder();

  // documents
  Doc* OpenFile(const wstring& path, int line = -1, int col = -1, int group = -1, bool focus = true);
  void NewFile();
  void OpenDiff(const wstring& path, bool staged);
  void OpenPreview(DocPtr src, bool beside = true);
  void OpenVirtual(const wstring& title, const string& utf8, const wchar_t* langId, const wstring& tip = L"");
  DocPtr FindDoc(const wstring& path) const;
  DocPtr Share(Doc* d) const;
  void ForgetDoc(Doc* d);  // drops a doc no tab shows anymore
  bool AnyTabShows(Doc* d) const;
  std::vector<DocPtr>& Docs() { return docs_; }
  EditorGroup* ActiveGroup() const;
  EditorGroup* Group(int i) const { return i >= 0 && i < (int)groups_.size() ? groups_[i].get() : nullptr; }
  int GroupCount() const { return (int)groups_.size(); }
  int GroupIndex(EditorGroup* g) const;
  void SetActiveGroup(EditorGroup* g);
  EditorGroup* SplitEditor(bool focus = true);
  void CloseGroup(EditorGroup* g);
  Doc* ActiveDoc() const;
  bool SaveAll();
  bool ConfirmClose(std::vector<Doc*> docs);  // asks to save dirty docs; false = cancel
  void DocChanged(Doc* d);                    // dirty/title state changed
  void ReloadIfChanged(Doc* d, bool force = false);
  void CheckFilesOnDisk();

  // code navigation
  void GoToLocation(const sym::Location& l, const DocPtr& cur);  // l.path "" = cur
  void PickLocation(const std::vector<sym::Location>& locs, const wstring& word, const DocPtr& cur);
  void PushNav();      // remember the current position (before a jump)
  void NavGo(int dir); // -1 back, +1 forward

  // UI
  void ShowSideView(SideView v, bool toggle = false, bool focus = true);
  SideView CurrentSideView() const { return side_; }
  bool SidebarVisible() const { return sidebarOn_; }
  void ToggleSidebar();
  void ShowPanel(bool on, bool focus = true);
  bool PanelVisible() const { return panelOn_; }
  void TogglePanel();
  void ToggleMaximizePanel();
  void Layout();
  void UpdateStatus();
  void UpdateTitle();
  void Notify(const wstring& msg, int level = 0);  // 0 info, 1 warning, 2 error
  int Ask(const wstring& text, UINT flags = MB_YESNOCANCEL | MB_ICONQUESTION);
  bool Prompt(const wstring& title, const wstring& label, wstring& value);
  void SetTheme(bool dark);
  void ApplyZoom(int delta);  // editor font zoom
  void ShowMainMenu(int x, int y);
  void FocusActiveEditor();
  bool TerminalFocused() const;
  void RunInTerminal(const wstring& cmd);
  void NewTerminal(const wstring& cwd = L"");
  void SaveSession();
  void RefreshGit();      // debounced status refresh
  void OnFsChanged(const std::vector<wstring>& paths);
  void RecordRecentFolder(const wstring& dir);

  QuickPick* quick = nullptr;
  ExplorerView* explorer = nullptr;
  SearchView* search = nullptr;
  ScmView* scm = nullptr;
  TerminalPanel* terminal = nullptr;
  StatusBar* status = nullptr;
  ActivityBar* activity = nullptr;
  int editorZoom = 0;
  bool restoring = false;

  float sidebarW = 260, panelH = 260;  // DIPs

  LRESULT Proc(UINT msg, WPARAM wp, LPARAM lp);

 private:
  std::vector<DocPtr> docs_;
  std::vector<std::unique_ptr<EditorGroup>> groups_;
  int activeGroup_ = 0;
  SideView side_ = SideView::Explorer;
  bool sidebarOn_ = true, panelOn_ = false, panelMax_ = false;
  std::unique_ptr<Sash> sideSash_, panelSash_, groupSash_;
  float groupSplit_ = 0.5f;
  int untitledCounter_ = 0;
  std::unique_ptr<FsWatcher> watcher_;
  std::vector<wstring> closed_;  // recently closed file paths
  HWND lastFocus_ = nullptr;
  struct NavPos {
    std::weak_ptr<Doc> doc;
    wstring path;
    int line = 0, col = 0;
  };
  std::vector<NavPos> navBack_, navFwd_;
  bool CurrentNav(NavPos& p) const;
  void OpenNav(const NavPos& p);
  float Dip() const;  // client width in DIPs
  float EditorAreaW() const;
  void IndentMenu();
  void EolMenu();
  void EncodingMenu();
  void ToggleFullScreen();
  void RegisterCommands();
  void CreateChildren();
  void RemoteCommand(const wstring& cmd, std::string& reply);
  bool Screenshot(const wstring& file);
  wstring StateDump();
};

extern Workbench* g_wb;
