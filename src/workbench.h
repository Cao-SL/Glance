// The main window: layout of activity bar, side bar, editor groups, panel and status bar.
#pragma once
#include "doc.h"
#include "lang/service.h"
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
class RefsView;
class TerminalPanel;
class FsWatcher;

// FolderCompare: an activity bar item only while a folder comparison exists (foldercmp.h); References: only once
// something was looked up (refsview.h). Neither is restored at the next start.
enum class SideView { Explorer = 0, Search = 1, Scm = 2, Review = 3, Outline = 4, FolderCompare = 5, References = 6 };

class Workbench {
 public:
  HWND hwnd = nullptr;
  float dpi = 96;
  wstring root;  // workspace folder, "" when none
  bool GitKnown() const { return gitKnown_ || root.empty(); }  // the repositories of the folder have been read

  Workbench();
  ~Workbench();
  bool Create(int nCmdShow);
  void Restore(const std::vector<wstring>& args);  // session or command-line files
  bool HandleKey(MSG& m);                         // global keybindings; true if consumed
  void HandleArgs(const std::vector<wstring>& args, const wstring& cwd);
  // "file", "file:line" or a folder given on the command line, as a full path. False: not a path (an option).
  static bool ParsePathArg(const wstring& arg, const wstring& cwd, wstring& path, int& line);

  // workspace
  // A folder that does not answer at once (a share that is slow or offline) is looked for in the background: the
  // status bar and the explorer say 正在连接… (a click cancels; a newer request replaces it). `wait`: here and now,
  // however long it takes (a launch that opens files in it right after).
  void OpenFolder(const wstring& dir, bool restoreSession = true, bool wait = false);
  // Something the user waits for on a path that is slow to answer (正在连接… in the status bar; a click calls
  // `cancel`). Returns a token for EndWait; a newer wait replaces the shown one.
  uint64_t BeginWait(const wstring& text, const wstring& tip, std::function<void()> cancel);
  void EndWait(uint64_t token);
  void OpenFolderDialog(bool newWindow = false);
  void NewWindow(const wstring& folder = L"");  // another window (its own process); empty: no folder
  void OpenFileDialog();
  void CloseFolder();

  // documents
  Doc* OpenFile(const wstring& path, int line = -1, int col = -1, int group = -1, bool focus = true);
  void NewFile(const string& utf8 = {}, const Lang* lang = nullptr);  // utf8 / lang: piped text (cli.h)
  void OpenDiff(const wstring& path, bool staged);
  void OpenReviewDiff(const wstring& path);  // changes since the review checkpoint
  void OpenReviewText(const wstring& path, const string& text);  // the same as unified diff text
  // Side-by-side comparison of two texts (UTF-8). `key` identifies the comparison: opening it again updates
  // the existing tab. `path` is the file the right side belongs to ("" when none).
  DocPtr OpenCompare(const wstring& title, const string& left, const string& right, const wstring& leftLabel,
                     const wstring& rightLabel, const wstring& key, const wstring& path = L"", bool focus = true,
                     bool preview = false);
  // Reads both texts of a comparison (thread-safe when it is run on a worker: file and git I/O only)
  using DiffRead = std::function<bool(string& left, string& right)>;
  // OpenCompare for texts that `read` gets on a worker (a side on a network path: the share may be slow). Read within
  // 150 ms: opened right here, as OpenCompare. Else the tab shows at once (a new one says 正在读取…; one open already
  // keeps its texts) and is filled when the reading is done. `opened` (UI thread) sets the tab up (its reloads) as
  // soon as it is there; when the reading fails, a new tab is closed again and `failed` (UI thread) says why — unless
  // the tab was closed or the comparison opened again meanwhile. Returns the tab (null: failed at once).
  DocPtr OpenCompareSoon(const wstring& title, const wstring& leftLabel, const wstring& rightLabel, const wstring& key,
                         const wstring& path, bool focus, bool preview, DiffRead read,
                         std::function<void(const DocPtr&)> opened, std::function<void()> failed);
  // Re-reads a comparison's texts: diffReload right here, or diffReloadOff's reading on a worker (applied when done).
  void ReloadCompare(const DocPtr& d);
  // An empty path is an empty side (git's /dev/null); labels / title "": the defaults. Null when it cannot compare.
  DocPtr CompareFiles(const wstring& leftPath, const wstring& rightPath, const wstring& leftLabel = L"",
                      const wstring& rightLabel = L"", const wstring& title = L"");
  bool BackgroundWorkBlocks(const wchar_t* what);  // a file operation / replace is running: says so, true
  void RefreshBufferCompares();  // comparisons against an unsaved buffer follow its edits (timer)
  void WatchBufferCompares();    // starts that timer (a comparison with a diffSource was opened)
  void NameGitDiff(Doc* d, const wstring& path, bool staged);  // title and labels, with both names of a renamed file
  bool GitSides(const wstring& path, bool staged, string& left, string& right);
  // The same reading, worked out here (the repository's state) and done by the returned function on any thread (a
  // repository on a network path); null when the change cannot be shown side by side (merge conflict, no repository)
  DiffRead GitSidesReader(const wstring& path, bool staged);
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
  // knownTime: the file's time stamp, read already (0: gone); knownSize: its size, read with it. A file on a network
  // path with nothing known is looked at on a worker (then this runs again with what it found).
  void ReloadIfChanged(Doc* d, bool force = false, const uint64_t* knownTime = nullptr, const uint64_t* knownSize = nullptr);
  // Every open file against the disk (the window was activated). Files on network paths are looked at on a worker
  // thread: one that is offline never holds up the window, nor the others.
  void CheckFilesOnDisk();

  // code navigation
  void GoToLocation(const sym::Location& l, const DocPtr& cur);  // l.path "" = cur
  void PickLocation(const std::vector<sym::Location>& locs, const wstring& word, const DocPtr& cur,
                    const wchar_t* what = L"的定义");
  // language intelligence (lang/service.h): the open documents a resolver may be asked about
  std::vector<lang::service::DocState> LangDocs();
  // an answer of a resolver: jumps to the one place, or lets the user pick
  void GoToLocs(const std::vector<lang::service::Loc>& locs, const wstring& word, const DocPtr& cur,
                const wchar_t* what = L"的定义");
  void FindReferences();
  // The places that refer to `word` in the references view (none: every whole-word occurrence, in the search view).
  // `from`: the document they were asked for in.
  void ShowReferences(const wstring& word, std::vector<lang::service::Loc> refs, bool more, const DocPtr& from);
  void ForgetReferences();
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
  RefsView* refs = nullptr;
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
    bool live = false;  // (BackupWrite) still unsaved
  };
  struct BackupRestore {
    std::weak_ptr<Doc> doc;
    string text;
    wstring file;          // the adopted backup file: deleted only once the text is safe in this session
    wstring path, lang;    // for the untitled fallback
    bool applied = false;  // the text is in its document; waiting for this session's own backup of it
    wstring mtime;         // the file's time stamp when backed up: compared once its file (network path) has loaded
  };
  wstring backupDir_;
  HANDLE backupLock_ = INVALID_HANDLE_VALUE;  // held while this session lives: tells others the folder is in use
  std::unordered_map<Doc*, BackupEntry> backups_;
  int backupSeq_ = 0;
  bool backupIndexDue_ = false;
  std::vector<BackupRestore> backupPending_;                // restored texts not yet safe in this session's backup
  std::vector<std::pair<wstring, HANDLE>> backupAdopted_;  // folders being restored from (lock held meanwhile)
  DocPtr BackupUntitled(const wstring& path, const wstring& langId);
  // a file on a network path not open yet: read on a worker, its tab shown at once while that takes long (netio.h)
  Doc* OpenNetFile(const wstring& path, int line, int col, EditorGroup* g, bool focus);
  void ShowCompareRead(const DocPtr& d, string left, string right, uint64_t seq);  // (OpenCompareSoon, ReloadCompare)
  bool BackupApplyPending();
  void BackupWrite();
  int activeGroup_ = 0;
  SideView side_ = SideView::Explorer;
  bool closing_ = false;  // the window is being destroyed: nothing new is begun
  bool sidebarOn_ = true, panelOn_ = false, panelMax_ = false;
  std::unique_ptr<Sash> sideSash_, panelSash_, groupSash_;
  float groupSplit_ = 0.5f;
  int untitledCounter_ = 0;
  std::unique_ptr<FsWatcher> watcher_;
  // ---- paths that are slow to answer (a share that is slow or offline): never waited for on the UI thread
  void OpenFolderNow(const wstring& dir, bool restoreSession);  // (the folder is there)
  // looks for the folder in the background (OpenFolder); after(false): not there, or cancelled (null: says so)
  // loud: says what went wrong although `after` is given (a non-null after is otherwise the quiet start-up)
  void ConnectFolder(const wstring& dir, bool restoreSession, std::function<void(bool opened)> after, bool loud = false);
  std::function<void(bool)> StopConnecting();  // drops the one being looked for; returns what was to follow it
  void OnFsChangedNow(const std::vector<wstring>& paths);
  wstring connecting_;          // the folder OpenFolder is looking for
  uint64_t connectGen_ = 0, connectWait_ = 0;
  std::function<void(bool opened)> connectAfter_;  // (at startup: what follows; also when it is cancelled)
  struct WaitItem {
    uint64_t token = 0;
    wstring text, tip;
    std::function<void()> cancel;
  } wait_;
  uint64_t waitSeq_ = 0;
  // The open folder stopped answering (its watcher went with it): nothing in it is touched meanwhile; it is looked
  // for again every few seconds in the background, and once back, watched and refreshed again.
  bool rootLost_ = false, rootProbing_ = false;
  void ProbeRoot(bool lost);
  bool diskCheckBusy_ = false, diskCheckAgain_ = false;  // (CheckFilesOnDisk: network files being looked at)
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
    int side = -1;  // a comparison: the version the line is of (0 old, 1 new)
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
