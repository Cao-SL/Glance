// Git integration: repository state (status, branch, ahead/behind) and the Source Control side view.
#pragma once
#include "pane.h"

namespace git {
struct Change {
  wstring path;  // absolute
  wstring orig;  // rename source (absolute) or ""
  wchar_t x = L' ', y = L' ';  // porcelain index / worktree status
  bool Staged() const { return x != L' ' && x != L'?' && !Conflict(); }
  bool Unstaged() const { return y != L' ' || x == L'?'; }
  bool Conflict() const {
    return (x == L'U' || y == L'U') || (x == L'A' && y == L'A') || (x == L'D' && y == L'D');
  }
};
struct State {
  bool repo = false;
  wstring top;  // repository root
  wstring branch, upstream;
  bool detached = false;
  int ahead = 0, behind = 0;
  std::vector<Change> changes;
  std::unordered_map<wstring, wchar_t> deco;  // lower-case absolute path (files and ancestor dirs) -> letter
};
using StatePtr = std::shared_ptr<const State>;
// Every repository of the workspace: the one containing the root (if any) plus repositories found in
// subdirectories, sorted by path.
const std::vector<StatePtr>& Repos();
// The selected repository (the one the Source Control view and status bar act on); never null.
StatePtr Current();
// The innermost repository containing `path`; an empty (repo == false) state when there is none.
StatePtr RepoFor(const wstring& path);
// Both return true when the selection changed; onChanged is not fired.
bool Select(const wstring& top);
bool SelectFor(const wstring& path);
// Display name: path relative to the workspace root, or the folder name.
wstring RepoName(const State& s);
// True for `.git` itself and anything below it, at any depth.
bool IsInternalPath(const wstring& path);
// Re-runs `git status` for every repository in the background (coalesced); onChanged fires on the UI thread.
void Refresh(const wstring& root);
// Makes the next Refresh look for repositories in subdirectories again (the list is cached otherwise).
void Rescan();
extern std::function<void()> onChanged;
wchar_t DecoFor(const wstring& path);  // 'M','A','D','U','R','!','C' (conflict) or 0
D2D1_COLOR_F DecoColor(wchar_t letter);
}  // namespace git

class ScmView : public Pane {
 public:
  ScmView();
  ~ScmView();
  bool CreateView(HWND parent);
  void Update();  // repository state changed
  void FocusInput();
  void Commit();
  void Pull();
  void Push();
  void Fetch();
  void PickBranch();
  void ShowLog();
  void StageAll(bool stage);
  void Discard(const std::vector<const git::Change*>& items);
  void SetTreeMode(bool tree);

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  HCURSOR CursorAt(float x, float y) override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;

 private:
  // kHistory: header of the history section; kCommit / kCommitFile / kMore: its rows
  enum Kind { kGroup, kChange, kFolder, kRepo, kHistory, kCommit, kCommitFile, kMore };
  struct Row {
    Kind kind = kGroup;
    int repo = 0;    // index into repos_
    int group = 0;   // 0 conflicts, 1 staged, 2 changes, 3 history
    int change = -1; // index into the repository's changes (kChange) or into log_ (kCommit, kCommitFile)
    int count = 0;
    int depth = 0;
    int file = -1;       // kCommitFile: index into the commit's files
    wchar_t letter = 0;  // decoration (kChange, kFolder, kCommitFile)
    wstring folder;      // kFolder: path relative to the repository root
    wstring label;       // kFolder: display name (compacted chains like "src/assets")
  };
  struct TreeNode;
  git::StatePtr state_;               // the selected repository (input box, commit, menus act on it)
  std::vector<git::StatePtr> repos_;  // repositories shown in the list
  std::unique_ptr<TextInput> msg_;
  std::vector<Row> rows_;
  std::unordered_set<wstring> collapsed_;  // keys from Key()
  bool tree_ = false;
  struct LogFile {
    wchar_t letter = L'M';  // A, M, D, R, C, T
    wstring path, orig;  // relative to the repository root, backslash separated
  };
  struct LogCommit {
    wstring hash, abbrev, date, author, refs, subject;
    bool expanded = false, loading = false, loaded = false;
    std::vector<LogFile> files;
  };
  // History of the selected repository, shown below the changes like VS Code's graph section.
  std::vector<LogCommit> log_;
  string logRaw_;  // last `git log` output, to skip rebuilding when nothing moved
  int logLimit_ = 200;
  bool logMore_ = false, logBusy_ = false, logAgain_ = false;
  void LoadLog();
  void ToggleCommit(int commit);
  void OpenCommit(const LogCommit& c);
  void OpenCommitFile(const LogCommit& c, const LogFile& f);
  void HistoryMenu(int row);
  int hover_ = -1, hoverAction_ = -1, sel_ = -1;
  // The list is split in two panes: changes (repositories, groups, files) on top with an adjustable
  // height, and the history below it (fixed header + scrolling commits), separated by a sash.
  float scroll_ = 0, histScroll_ = 0;
  ScrollBar vbar_, histBar_;
  float topH_ = -1;  // height of the changes pane (DIPs); -1: default
  bool sashHot_ = false, sashDrag_ = false;
  float mouseY_ = 0;
  int histStart_ = 0;  // index of the kHistory row in rows_
  struct Panes {
    float listTop, topH, sashY, headY, histTop;  // sashY: top of the sash gap
    bool histOpen;
  };
  Panes Layout() const;
  float RowY(int row) const;
  void ClampScroll();
  void EnsureRowVisible(int row);
  bool OnSash(float y) const;
  bool busy_ = false;
  int hoverHeader_ = -1;
  float inputH_ = 60;

  std::unordered_map<wstring, wstring> drafts_;  // commit message per repository (lower-case top)

  bool Multi() const { return git::Repos().size() > 1; }
  float InputTop() const { return 35.f; }
  float ListTop() const { return InputTop() + inputH_ + 46; }
  float RowH() const { return 22; }
  const git::State& RS(const Row& r) const { return *repos_[r.repo]; }
  wstring Key(const Row& r) const;
  bool Collapsible(const Row& r) const {
    return r.kind == kGroup || r.kind == kFolder || r.kind == kRepo || r.kind == kHistory;
  }
  bool HistoryCollapsed() const { return collapsed_.count(L"h") > 0; }
  bool IsCollapsed(const Row& r) const { return collapsed_.count(Key(r)) > 0; }
  void Toggle(int row);
  void BuildRows();
  void EmitTree(int repo, int group, const TreeNode& n, const wstring& prefix, int depth);
  void SelectRepo(int repo);
  void UpdateCue();
  int HitRow(float y) const;
  int HitAction(int row, float x) const;
  int HitHeaderAction(float x, float y) const;
  void RowActions(const Row& r, std::vector<wchar_t>& icons) const;
  void DoAction(int row, int action);
  void OpenRow(int row, bool pin);
  void RowMenu(int row);
  void MoreMenu(POINT at, bool fromHeader);
  void RunGit(const wstring& args, const wstring& progress, std::function<void(bool)> then = nullptr);
  static std::vector<const git::Change*> GroupChanges(const git::State& s, int group);
  std::vector<const git::Change*> GroupChanges(int group) const;
  std::vector<const git::Change*> ItemsOf(const Row& r) const;
};
