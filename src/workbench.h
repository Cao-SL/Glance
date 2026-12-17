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
class ReviewView;
class OutlineView;
class FolderCompareView;
class TerminalPanel;
class FsWatcher;

// FolderCompare: an activity bar item only while a folder comparison exists (foldercmp.h)
enum class SideView { Explorer = 0, Search = 1, Scm = 2, Review = 3, Outline = 4, FolderCompare = 5 };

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
  // "file", "file:line" or a folder given on the command line, as a full path. False: not a path (an option).
  static bool ParsePathArg(const wstring& arg, const wstring& cwd, wstring& path, int& line);

  // workspace
  void OpenFolder(const wstring& dir, bool restoreSession = true);
  void OpenFolderDialog(bool newWindow = false);
  void NewWindow(const wstring& folder = L"");  // another window (its own process); empty: no folder
  void OpenFileDialog();
  void CloseFolder();

  // documents
  Doc* OpenFile(const wstring& path, int line = -1, int col = -1, int group = -1, bool focus = true);
  void NewFile(const string& utf8 = {}, const Lang* lang = nullptr);  // utf8 / lang: piped text (cli.h)
  void OpenDiff(const wstring& path, bool staged);
  void OpenReviewDiff(const wstring& path);  // changes since the review checkpoint
  // Side-by-side comparison of two texts (UTF-8). `key` identifies the comparison: opening it again updates
  // the existing tab. `path` is the file the right side belongs to ("" when none).
  DocPtr OpenCompare(const wstring& title, const string& left, const string& right, const wstring& leftLabel,
                     const wstring& rightLabel, const wstring& key, const wstring& path = L"", bool focus = true,
                     bool preview = false);
  // An empty path is an empty side (git's /dev/null); labels / title "": the defaults. Null when it cannot compare.
  DocPtr CompareFiles(const wstring& leftPath, const wstring& rightPath, const wstring& leftLabel = L"",
                      const wstring& rightLabel = L"", const wstring& title = L"");
  bool BackgroundWorkBlocks(const wchar_t* what);  // a file operation / replace is running: says so, true
  void RefreshBufferCompares();  // comparisons against an unsaved buffer follow its edits (timer)
  void WatchBufferCompares();    // starts that timer (a comparison with a diffSource was opened)
  bool GitSides(const wstring& path, bool staged, string& left, string& right);
  void CompareWithClipboard();  // the active file, or its selection, against the clipboard text
  // unsaved changes of the active file (or d) against the file on disk; conflict: asked from a save over a file
  // another program changed (d need not have unsaved changes)
  void CompareWithSaved(Doc* d = nullptr, bool conflict = false);
  void CompareWithFile();       // pick a workspace file to compare the active file with
  void FileHistory(bool compare);  // the commits (and, to compare, the branches and tags) holding the active file
  // `names`: the paths to look for in `rev`, in order (the current one, then older names of the file)
  void CompareWithRevisionOf(const wstring& path, const wstring& top, const wstring& rev, std::vector<wstring> names,
                             const wstring& label);
  void CopyAsMarkdown();        // selection (or file) as a fenced code block headed by path:lines
  // Re-reads open comparisons whose sources changed: a file (path), or the git state (path == nullptr).
  void RefreshCompares(const wstring* path);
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
  void ShowPanel(bool on, bool focus = true, bool newShell = true);  // newShell: open a shell if the panel has no terminal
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
  // references to files/lines, to paste into a chat or a command-line tool in the terminal
  wstring FileReference(const wstring& path, int firstLine = 0, int lastLine = 0) const;  // "@src/a.c#L10-20"
  wstring FileReferenceForEditor() const;  // the active file, with the selected lines if any
  void SendToTerminal(const wstring& text);  // typed into the active terminal, not submitted
  void SaveSession();
  void RefreshGit();      // debounced status refresh
  void OnFsChanged(const std::vector<wstring>& paths);
  void RecordRecentFolder(const wstring& dir);

  QuickPick* quick = nullptr;
  ExplorerView* explorer = nullptr;
  SearchView* search = nullptr;
  ScmView* scm = nullptr;
  ReviewView* reviewView = nullptr;
  OutlineView* outline = nullptr;
  FolderCompareView* folderCmp = nullptr;
  TerminalPanel* terminal = nullptr;
  StatusBar* status = nullptr;
  ActivityBar* activity = nullptr;
  int editorZoom = 0;
  bool restoring = false;

  // Unsaved changes are written to <settings>\backups\<workspace>\<session> every few seconds and brought
  // back the next time the workspace opens after a crash, a kill or a Windows shutdown. A session that
  // saved or discarded its changes on purpose leaves nothing behind.
  void BackupUnsaved();
  void BackupClear();
  void BackupAdopt();  // restore what dead sessions of this workspace left behind

  float sidebarW = 260, panelH = 260;  // DIPs

  LRESULT Proc(UINT msg, WPARAM wp, LPARAM lp);

 private:
  std::vector<DocPtr> docs_;
  std::vector<std::unique_ptr<EditorGroup>> groups_;
  struct BackupEntry {
    uint64_t hash = 0;
    int id = 0;
  };
  struct BackupRestore {
    std::weak_ptr<Doc> doc;
    string text;
    wstring file;          // the adopted backup file: deleted only once the text is safe in this session
    wstring path, lang;    // for the untitled fallback
    bool applied = false;  // the text is in its document; waiting for this session's own backup of it
  };
  wstring backupDir_;
  HANDLE backupLock_ = INVALID_HANDLE_VALUE;  // held while this session lives: tells others the folder is in use
  std::unordered_map<Doc*, BackupEntry> backups_;
  int backupSeq_ = 0;
  std::vector<BackupRestore> backupPending_;                // restored texts not yet safe in this session's backup
  std::vector<std::pair<wstring, HANDLE>> backupAdopted_;  // folders being restored from (lock held meanwhile)
  DocPtr BackupUntitled(const wstring& path, const wstring& langId);
  bool BackupApplyPending();
  void BackupWrite();
  int activeGroup_ = 0;
  SideView side_ = SideView::Explorer;
  bool sidebarOn_ = true, panelOn_ = false, panelMax_ = false;
  std::unique_ptr<Sash> sideSash_, panelSash_, groupSash_;
  float groupSplit_ = 0.5f;
  int untitledCounter_ = 0;
  std::unique_ptr<FsWatcher> watcher_;
  bool reviewSeeded_ = false, gitKnown_ = false;
  std::unordered_set<wstring> reviewSeenDirty_;  // lower-case paths of review entries git has listed as changed
  void SeedReview();       // snapshots the uncommitted files once the folder's git state is known
  void ReconcileReview();  // committed changes count as accepted
  void OnReviewChanged();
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
  void SettingsMenu(int selected = 0);  // the settings picker; `selected`: the row to start on
  void EncodingMenu();
  void ToggleFullScreen();
  void RegisterCommands();
  void CreateChildren();
  void RemoteCommand(const wstring& cmd, std::string& reply);
  bool Screenshot(const wstring& file);
  wstring StateDump();
};

extern Workbench* g_wb;

// What commit `hash` did to the file `file` (`name`: its path in that commit, `orig`: in the parent, when the
// commit renamed it), as the file history shows it. Used by the blame margin.
void OpenFileCommitChanges(const wstring& top, const wstring& hash, const wstring& subject, const wstring& name,
                           const wstring& orig, const wstring& file);
