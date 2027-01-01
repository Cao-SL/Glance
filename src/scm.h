// Git integration: repository state (status, branch, ahead/behind) and the Source Control side view.
#pragma once
#include "pane.h"

struct ProcResult;
namespace commitsearch {
struct Run;
}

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
  // A submodule (gitlink) entry. subCommit: the checked-out commit differs from the index (porcelain v2
  // "S<c><m><u>"); subModified / subUntracked: changes inside it (with a .gitmodules: taken from the submodule's
  // own status, see Compute).
  bool sub = false;
  bool subCommit = false, subModified = false, subUntracked = false;
  wstring subHead, subIndex, subWork;  // full hashes: recorded in HEAD / in the index / checked out ("": none)
  int subAhead = -1, subBehind = -1;      // unstaged: commits of subWork not in subIndex / of subIndex not in subWork
  int subStAhead = -1, subStBehind = -1;  // staged: commits of subIndex not in subHead / of subHead not in subIndex
  // The submodule's checked-out commit differs from the one the index records (staging the row records it).
  bool SubPointer() const {
    return sub && y != L' ' && (subCommit || y == L'D' || (!subWork.empty() && subWork != subIndex));
  }
};
// A submodule declared in a repository's .gitmodules.
struct Submodule {
  wstring name;              // submodule.<name>
  wstring path;              // absolute
  wstring url;               // from .gitmodules
  wstring ignore;            // submodule.<name>.ignore in .gitmodules ("" when not set)
  wstring recorded;          // commit the index records ("" unknown)
  wstring head;              // commit checked out in it ("" when not initialized)
  bool initialized = false;  // its folder is a repository (a `.git` there)
};
// An operation git stopped in the middle of (on conflicts), waiting to be continued or aborted.
enum class Op : uint8_t { None, Merge, CherryPick, Revert, Rebase };
const wchar_t* OpName(Op op);  // "合并", "拣选", "还原", "变基" ("" for None)
const wchar_t* OpId(Op op);    // "none", "merge", "cherry-pick", "revert", "rebase" (test hooks)
struct State {
  bool repo = false;
  wstring top;  // repository root
  wstring branch, upstream;
  bool detached = false;
  bool unborn = false;  // the branch has no commits yet
  int ahead = 0, behind = 0;
  Op op = Op::None;
  wstring opHead;  // the commit being merged / picked / reverted (full hash), "" when unknown
  wstring opMsg;   // the commit message git prepared for it (MERGE_MSG without comment lines)
  // Op::Rebase stopped by "拆分此提交" (the view's split of a commit) and still at that stop: the commit being
  // split (full hash; also in opHead, its message in opMsg). "" otherwise.
  wstring opSplit;
  std::vector<Change> changes;
  wstring headOid;   // the commit HEAD points to (full hash), "" when unborn
  wstring superTop;  // this repository is a submodule of that one ("" otherwise)
  std::vector<Submodule> submodules;  // declared in its .gitmodules (sorted by path)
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
// The old path of a file renamed by the change shown (staged: HEAD -> index; else index -> working tree, which git only
// reports for a new name it was told of with add -N), or "".
wstring RenamedFrom(const State& s, const wstring& path, bool staged);
// The title of a comparison of `path`: its name; "old.txt → new.txt" when renamed (`from` not ""), with the folders
// that differ when the name stayed the same.
wstring RenameTitle(const wstring& from, const wstring& path);
// Display name: path relative to the workspace root, or the folder name.
wstring RepoName(const State& s);
// The branch for display: its name, or "分离的 HEAD (a1b2c3d)".
wstring BranchLabel(const State& s);
// What changed about a submodule entry, in words ("3 个新提交 · 含有未提交的更改"); `staged`: the index side.
wstring SubmoduleText(const Change& c, bool staged);
// The repository of the list whose root is `top`; an empty (repo == false) state when there is none.
StatePtr RepoAt(const wstring& top);
// How long the last refresh of all repositories took (test hook).
int LastRefreshMs();
// True for `.git` itself and anything below it, at any depth.
bool IsInternalPath(const wstring& path);
// Re-runs `git status` for every repository in the background (coalesced); onChanged fires on the UI thread.
void Refresh(const wstring& root);
void RefreshLost();  // again, when the last one got no memory
// Makes the next Refresh look for repositories in subdirectories again (the list is cached otherwise).
void Rescan();
extern std::function<void()> onChanged;
wchar_t DecoFor(const wstring& path);  // 'M','A','D','U','R','!','C' (conflict) or 0
D2D1_COLOR_F DecoColor(wchar_t letter);
}  // namespace git

namespace diffseq {
struct Step;
}

class ScmView : public Pane {
 public:
  ScmView();
  ~ScmView();
  // Test hook (remote command "view scm <op> [arg]"): "state" lists the rows, "open <row>" activates one,
  // "graph" lists the history rows with their graph lanes, "allbranches [0|1]", "limit <n>"; "menu <row>" lists a
  // commit row's context menu, "commit <row> <action> [text]" runs one of its items (with its confirmations),
  // ("reword <message>" with \n / \uXXXX escapes, "squash parent|this|both" skip the message prompt, "moveup" /
  // "movedown" take "index" or "rebase" to force a way of swapping), "op" names the stopped operation,
  // "continue" / "abort" end it; "remotes" lists what the menus know about the remotes, "fetchprune" runs
  // FetchPrune; "message [text]" reads / sets the commit message box (\n escapes), "commitbox" commits as the
  // commit button does; "commitmenu" lists the commit button's drop-down ("key | text [grayed] [checked]"),
  // "commitwith commit|commitpush|amend|amendnoedit" runs one of its commit items (with its questions),
  // "commitopt signoff|noverify [on|off]" reads / sets one of its toggles.
  wstring Remote(const wstring& op, const wstring& arg);
  bool CreateView(HWND parent);
  void Update();  // repository state changed
  void FocusInput();
  void Commit();  // the commit button (Ctrl+Enter)
  // The commit button's drop-down (VS Code style; Ctrl+Shift+Enter in the message box): commit, commit and push
  // (then the same push as Push(), publishing the branch when it has no upstream), amend (the staged changes and
  // the box's message, or HEAD's message edited in a dialog when the box is empty), amend keeping the message;
  // toggles --signoff and --no-verify (remembered in the settings). Commits run on a worker thread with
  // --cleanup=whitespace (lines starting with '#' are kept); a commit hook that rejects the commit is named in a
  // dialog with its output.
  enum CommitMode { kCommitPlain, kCommitPush, kCommitAmend, kCommitAmendNoEdit };
  void CommitWith(int mode);
  void OpenCommitMenu(bool keyboard);
  void Pull();
  void Push();
  void Fetch();
  // Remote branches and tags. Each asks first (naming the remote and what changes there) and runs git on a
  // worker thread. FetchPrune: `fetch --all --prune`, reporting the remote-tracking branches it removed;
  // PushAllTags: pushes the local tags the remote does not have yet.
  void FetchPrune();
  void PushAllTags();
  void PickBranch();
  void DeleteBranch();
  void MergeBranch();
  void Stash();
  void PickStash(int mode);  // 0 pop, 1 apply, 2 drop
  void UndoLastCommit();
  // In-progress merge / cherry-pick / revert / rebase (git::State::op): finish it (staging the resolved
  // conflict files first) or abort it. Both ask first when there is something to confirm.
  void ContinueOperation();
  void AbortOperation();
  // New branch (switched to) / lightweight tag at `rev` ("" for HEAD); `what` describes it in the prompt.
  // An empty `name` asks for it.
  void CreateBranchAt(const wstring& rev, const wstring& what, wstring name = L"");
  void CreateTagAt(const wstring& rev, const wstring& what, wstring name = L"");
  void ShowLog();
  // Search of all commits in place of the history (commitsearch.h). OpenSearch: its box, with the focus;
  // SearchSelection: the commits that brought in the code selected in the editor.
  void OpenSearch(bool focus = true);
  void SearchSelection();
  // Branch comparison ("what would this branch bring"): everything that changed from the merge base of `ref` and
  // HEAD to the working tree (uncommitted and untracked files included), or to HEAD ("committed only"), shown as
  // a group at the end of the changes pane. Read-only: only reading git commands run, all on worker threads.
  // Remembered per repository; recomputed whenever the repository state changes. PickCompare: the list of
  // branches and tags, the likely base first; picking one calls StartCompare (as the test hook does).
  void PickCompare();
  void StartCompare(const wstring& ref);
  void CloseCompare();
  void SetCompareMode(bool committed);
  // Files of the branch comparison that were read ("viewed", viewed.cpp), by the key of their comparison tab: -1 not
  // one of the comparison, 0 no, 1 yes, 2 changed since. `done` runs once it is marked.
  int ViewedState(const wstring& key) const;
  void SetViewed(const wstring& key, bool on, std::function<void()> done);
  // The change next to the one shown in the tab with this key, in the list it is in (diffseq.h)
  bool NearDiff(const wstring& key, int dir, diffseq::Step& out);
  void StageAll(bool stage);
  void Discard(const std::vector<const git::Change*>& items);
  void SetTreeMode(bool tree);
  // Submodules (submodule.cpp). SubmoduleUpdate: `submodule update [--init] --recursive` in the selected
  // repository (`path`: only that submodule), with its progress in the status bar (cancellable there); checking
  // out the recorded commits asks first when that moves a submodule away from what it has checked out.
  // SubmoduleSync: `submodule sync --recursive` (the remote URLs from .gitmodules).
  void SubmoduleUpdate(bool init, const wstring& path = L"");
  void SubmoduleSync();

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
  // kHistory: header of the history section; kCommit / kCommitFile / kMore: its rows; kCommitFolder: a folder of a
  // commit's files (tree mode)
  // kCompare: header of the branch comparison (group 4); kCompareInfo: its ahead/behind line; kCompareFile /
  // kCompareFolder: its files (tree mode: folders); kCompareMore: "N more files" (appended: existing kinds keep
  // their numbers)
  // kSubInit: a submodule that is not initialized (group 5 of its repository). New kinds go before kCompare, which
  // starts the kinds of the comparison (`kind >= kCompare`)
  enum Kind { kGroup, kChange, kFolder, kRepo, kHistory, kCommit, kCommitFile, kMore, kSubInit,
              kCommitFolder, kCompare, kCompareInfo, kCompareFile, kCompareFolder, kCompareMore };
  struct Row {
    Kind kind = kGroup;
    int repo = 0;    // index into repos_
    int group = 0;   // 0 conflicts, 1 staged, 2 changes, 3 history, 4 branch comparison, 5 uninitialized submodules
    int change = -1; // index into the repository's changes (kChange) or into log_ (kCommit, kCommitFile, kCommitFolder); into cmp_.files (kCompareFile); into submodules (kSubInit)
    int count = 0;
    int depth = 0;
    int file = -1;       // kCommitFile: index into the commit's files
    wchar_t letter = 0;  // decoration (kChange, kFolder, kCommitFile, kCommitFolder)
    wstring folder;      // kFolder, kCommitFolder: path relative to the repository root
    wstring label;       // kFolder, kCommitFolder: display name (compacted chains like "src/assets")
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
  // A ref decoration of a commit, drawn as a badge.
  enum RefKind : uint8_t { kRefHead, kRefCurrent, kRefBranch, kRefRemote, kRefTag };
  struct LogRef {
    RefKind kind = kRefBranch;
    wstring name;  // short name ("main", "origin/main", "v1.0", "HEAD")
  };
  // One line of the history graph inside a commit row. Top half (bottom == 0): from lane `from` at the
  // row's top edge to lane `to` at its middle (to == the commit's lane and from != to: a line converging
  // into the dot). Bottom half: from lane `from` at the middle to lane `to` at the bottom edge (from == the
  // commit's lane: a line leaving the dot towards a parent).
  struct GraphSeg {
    uint16_t from = 0, to = 0;
    uint8_t color = 0, bottom = 0;
  };
  struct LogCommit {
    wstring hash, abbrev, date, author, refs, subject;
    std::vector<wstring> parents;
    std::vector<LogRef> refList;
    bool expanded = false, loading = false, loaded = false;
    bool head = false;  // HEAD points here
    int8_t flow = 0;    // 1: outgoing (only on the local branch), -1: incoming (only on the upstream)
    uint8_t color = 0;  // palette index of the commit's lane
    int lane = 0;       // column of the dot
    int width = 1;      // lanes used by the row (graph width)
    int outLanes = 0;   // lanes running below the row (beside expanded files)
    std::vector<GraphSeg> segs;
    std::vector<LogFile> files;
  };
  // History of the selected repository, shown below the changes like VS Code's graph section.
  std::vector<LogCommit> log_;
  string logRaw_;  // last `git log` output, to skip rebuilding when nothing moved
  int logLimit_ = 200;
  bool logMore_ = false, logBusy_ = false, logAgain_ = false;
  bool logLoaded_ = false;     // a load finished for the selected repository (an empty log_ means no commits)
  bool allBranches_ = false;   // history of every branch instead of the current one and its upstream
  int logApplyMs_ = 0;        // time the last history update took on the UI thread (test hook)
  int logGen_ = 0;             // bumped when what the history shows changes, to drop results in flight
  UINT_PTR tipRow_ = 0;        // row + 1 whose tooltip the hover timer is waiting for
  struct LogReq {
    wstring top;
    int limit = 0, gen = 0;
    std::vector<wstring> revs;  // revision arguments to try in turn (the next one when git refuses one)
    size_t at = 0;
    string flow;  // `rev-list --left-right HEAD...@{upstream}` output
  };
  void LoadLog();
  void RunLog(std::shared_ptr<LogReq> q);
  void ApplyLog(const LogReq& q, const ProcResult& r);
  void ComputeGraph();
  static float RefBadges(Canvas* c, const LogCommit& lc, float left, float right, float y, float h);
  void SetAllBranches(bool all);
  void HistoryHeaderMenu();
  static bool ParseLogLine(const wstring& line, LogCommit& c);  // one line of RunLog's format
  // commitsearch.cpp; while srch_ is there, log_ holds the commits found
  struct Search;
  std::unique_ptr<Search> srch_;
  void SearchCode(const wstring& path, string text);
  void RunSearch();
  void StopSearch();
  void CloseSearch(bool reload);
  void SearchEscape();  // ends the search that runs, else the view of it
  void SearchTake();
  void SearchTick();
  void SearchEnded(const std::shared_ptr<commitsearch::Run>& run);
  wstring SearchStatus() const;
  float SearchH() const;  // height of its box and line, between the history's header and the list
  void PlaceSearch();
  int HitSearch(float x, float y) const;
  wstring SearchTip(int hit) const;
  void SearchClick(int hit);
  void PaintSearch(Canvas& c, float top);
  wstring SearchRemote(const wstring& op, const wstring& arg);
  void PaintGraph(Canvas& c, const Row& r, float y, float gx, int cap, D2D1_COLOR_F rowBg);
  float GraphX(int lane, float gx, int cap) const;
  int GraphCap() const;
  wstring CommitTip(const LogCommit& lc) const;
  void Timer(UINT_PTR id) override;
  void ToggleCommit(int commit);
  void OpenCommit(const LogCommit& c);
  void OpenCommitFile(const LogCommit& c, const LogFile& f);
  void HistoryMenu(int row);
  // Actions on a commit of the history (its context menu). The menu is a model so that the test hook runs
  // exactly what the menu offers: same items, same enabled state, same code path.
  struct MenuItem {
    UINT id = 0;        // 0 with no text: a separator
    wstring text, key;  // key: test hook name ("checkout-branch main", "reset hard", "branch")
    bool enabled = true, checked = false;
    std::vector<MenuItem> sub;
  };
  struct CommitRefs {
    std::vector<wstring> locals;   // local branches on the commit other than the current one
    std::vector<wstring> remotes;  // remote branches, when the commit carries no local branch
    std::vector<wstring> merges;   // branches that can be merged into the current one
    std::vector<wstring> tags;
    std::vector<wstring> remoteAll;  // every remote branch on the commit ("origin/x")
  };
  CommitRefs RefsOf(const LogCommit& c) const;
  std::unordered_set<wstring> localBranches_;  // names of the local branches, loaded with the history
  // What the menus know about the remotes, loaded with the history (local data only, no network).
  struct RemoteInfo {
    wstring top;                                    // repository it was read for
    std::vector<wstring> remotes;                   // `git remote`
    std::unordered_map<wstring, wstring> upstream;  // local branch -> its upstream on a remote ("origin/x")
    std::unordered_map<wstring, wstring> upRemote;  // local branch -> that remote ("origin")
    std::unordered_set<wstring> tracking;           // remote-tracking branches ("origin/x")
    std::unordered_set<wstring> defaults;           // targets of refs/remotes/<remote>/HEAD ("origin/main")
  };
  RemoteInfo rinfo_;
  bool HasRemote(const wstring& name) const;
  // The remote to use for a local branch ("" for a tag): its upstream's remote, else origin, else the only
  // one; "" when there is none or several to choose from.
  wstring RemoteFor(const wstring& branch) const;
  // "origin/x" -> {"origin", "x"} using the configured remote names (they may hold '/').
  std::pair<wstring, wstring> SplitRemoteRef(const wstring& name) const;
  static bool OnCommit(const LogCommit& c, const wstring& remoteRef);  // the commit carries that remote branch
  // Local branches of the commit a force push could change: with an upstream that points elsewhere.
  std::vector<wstring> ForcibleOf(const LogCommit& c, const std::vector<wstring>& locals) const;
  bool Behind(const LogCommit& c, const wstring& remoteRef) const;  // that remote branch is a loaded ancestor of c
  // Runs `then` with the remote to use: `preferred` when it is configured, else origin / the only one, else
  // the one picked from a list; tells the user when the repository has no remote. Reads `git remote` afresh.
  void WithRemote(const wstring& preferred, const wstring& placeholder, std::function<void(const wstring&)> then);
  void PushTag(const wstring& name, const wstring& remote, const wstring& abbrev);
  void DeleteRemoteTag(const wstring& name, const wstring& remote);
  void PushBranch(const wstring& name, const wstring& remote);
  void ForcePushBranch(const wstring& name);
  void DeleteRemoteBranch(const wstring& full);
  // A failed network operation, in plain words (authentication, unreachable remote, rejected push...).
  void ReportRemoteFailure(const wstring& what, const wstring& remote, const ProcResult& r);
  int InHead(int commit) const;  // 1: HEAD or an ancestor of it, 0: not, -1: unknown
  std::vector<MenuItem> CommitMenu(int row) const;
  // `menu`: the refs a menu listed when it was opened (ref items index them); else they are looked up now
  struct MenuRefs {
    CommitRefs refs;
    std::vector<wstring> compare, forcible;
  };
  void RunCommitCommand(const LogCommit& c, UINT id, const wstring& text, const MenuRefs* menu = nullptr);
  void CheckoutBranch(const wstring& name);
  void TrackRemote(const wstring& remote);
  void CheckoutDetached(const LogCommit& c);
  void CherryPickOrRevert(const LogCommit& c, bool revert);
  void ResetTo(const LogCommit& c, int mode);  // 0 soft, 1 mixed, 2 hard
  // Tidying commits of the current branch that are on no remote yet. kind 0: reword (any such commit; the
  // commit objects from it to the tip are recreated with `commit-tree`, the tip's tree, the index and the
  // working tree stay as they are), 1: squash into its parent (same technique), 2: drop (`rebase --onto`;
  // needs a clean working tree, conflicts stop in the usual rebase banner), 3 / 4: move up / down (swapped with
  // its parent / its child on the branch: recreated with `commit-tree` when the two sets of changes exchange
  // cleanly, which leaves the index and the working tree alone; otherwise an interactive rebase with a prepared
  // todo list, which needs a clean working tree), 5: split (at the tip: `reset -N` to the parent; deeper: an
  // interactive rebase stopped at the commit with `edit`, then the same reset; the user commits the pieces and
  // continues the rebase from the banner). `arg` (test hook / command) skips the message prompt: reword: the
  // new message ("\n" escapes), squash: parent | this | both; move: index | rebase forces a way (tests). The
  // confirmation is always shown. Everything git does runs on worker threads; the branch is moved with a
  // compare-and-swap at the end.
  struct TidyPlan;
  bool tidying_ = false;  // a tidy action is between its request and the start of its git work (UI thread only)
  void TidyCommit(const LogCommit& c, int kind, const wstring& arg);
  void ConfirmTidy(std::shared_ptr<TidyPlan> plan, const wstring& arg);
  static void PrepareTidy(TidyPlan& p, const wstring& hash);                   // worker thread: reads, checks
  static ProcResult ApplyTidy(const TidyPlan& p, const string& message);       // worker thread: rewrites
  static ProcResult ApplySplit(const TidyPlan& p);                              // worker thread: kind 5
  // Unpushed commits of HEAD, read with the history (`rev-list HEAD --not --remotes`, capped): for graying the
  // tidy items. 1: on a remote, 0: not, -1: unknown (the action checks with git anyway).
  struct Unpushed {
    wstring top;
    std::unordered_set<wstring> set;
    bool valid = false, capped = true;
  } unpushed_;
  int PushedState(const wstring& hash) const;
  void MergeRef(const wstring& name, bool confirm);
  void DeleteLocalBranch(const wstring& name);
  void DeleteTag(const wstring& name);
  // `prompt`: ask for the name (again, with `problem` shown, after an invalid or taken one)
  void CreateRefAt(bool tag, const wstring& rev, const wstring& what, wstring name, bool prompt, const wstring& problem);
  // Runs `work` (git calls only) on a worker thread while the view shows busy, then `done` on the UI thread;
  // open documents are reloaded and the repository state refreshed afterwards.
  void Background(std::function<ProcResult()> work, std::function<void(const ProcResult&)> done);
  void ReportFailure(const wstring& what, const ProcResult& r);
  // ---- commit options (the drop-down of the commit button)
  struct CommitReq;
  bool amendPending_ = false;    // an amend is between its request and the start of its git work (UI thread only)
  bool commitMenuOpen_ = false;  // the drop-down is open (its arrow drawn pressed)
  static constexpr float kSplitW = 26;  // width of the commit button's arrow part
  std::vector<MenuItem> CommitOptions() const;
  void RunCommitOption(UINT id);
  void AmendCommit(bool noEdit);
  void RunCommit(std::shared_ptr<CommitReq> q);
  void FinishCommit(const CommitReq& q, const ProcResult& r);
  wstring CommitButtonTip() const;
  wstring CurrentName() const;  // "“main”" or "HEAD (分离)"
  float BannerH() const;        // the in-progress operation banner below the commit button (0: none)
  float BannerY() const { return InputTop() + inputH_ + 8 + 28 + 8; }
  int HitBanner(float x, float y) const;  // -102 continue, -103 abort, -104 the text, -1 outside
  wstring prefill_;     // message put in the box for the in-progress operation (cleared with it)
  wstring prefillKey_;  // repository + commit it was put there for (not again once the user clears it)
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
  uint64_t discardGen_ = 0;  // Discard's files looked at on a worker (a network path): a newer discard drops the older
  struct DiscardLook;
  void DiscardAsk(wstring q, const DiscardLook& look, std::vector<wstring> files, std::vector<wstring> untracked,
                  std::vector<wstring> tracked, const wstring& top, std::vector<git::Change> subs);
  int hoverHeader_ = -1;
  float inputH_ = 60;

  std::unordered_map<wstring, wstring> drafts_;  // commit message per repository (lower-case top)

  // ---- branch comparison (branchcmp.cpp)
  struct CmpFile {
    wchar_t letter = L'M';  // A, M, D, R (T, U shown as M; untracked files as A)
    wstring path, orig;     // relative to the repository root, backslash separated; orig: rename source
    int add = -1, del = -1; // lines added / removed; -1 unknown
    bool binary = false, untracked = false, submodule = false;
    wstring oldSha, newSha;  // submodule: the commits it pointed to
    // for the "viewed" marks (viewed.cpp): ids of both versions; fixedId: newId is git's (else 0 until asked for)
    uint64_t oldId = 0, newId = 0;
    bool fixedId = false;
    uint8_t viewed = 0;  // 1: marked; 2: marked, and changed since
  };
  enum CmpStatus { kCmpOk, kCmpGone, kCmpNoHead, kCmpUnrelated, kCmpFailed };
  struct Cmp {
    wstring top, ref;        // repository, the ref as chosen ("main", "origin/main", "v1.0")
    bool committed = false;  // merge base..HEAD instead of merge base..working tree
    bool loaded = false;     // a result for this ref and mode is shown
    bool seen = false;       // a result was shown at some point (the ref existed)
    int status = kCmpOk;
    wstring message;                // kCmpFailed: git's words
    wstring refHash, head, base;    // full hashes
    wstring headName;               // current branch, "" when detached
    int ahead = 0, behind = 0;      // commits only on HEAD / only on ref
    int add = 0, del = 0, total = 0;  // line totals, number of changed files (also those not loaded)
    std::vector<CmpFile> files;     // sorted by path
    string raw;                     // what it was computed from, to skip rebuilding when nothing moved
    int ms = 0;                     // how long computing took (test hook)
  };
  struct CmpNode;
  Cmp cmp_;  // the comparison of the selected repository (ref empty: none)
  std::unordered_map<wstring, std::pair<wstring, bool>> cmpSpecs_;  // lower-case top -> (ref, committed)
  int cmpGen_ = 0, cmpCap_ = 0;  // cmpCap_: file rows shown (grows with "show more")
  bool cmpBusy_ = false, cmpAgain_ = false;
  int cmpApplyMs_ = 0;  // UI thread time of the last result (test hook)
  bool CompareActive() const;
  void LoadCompare();
  using ViewedMap = std::unordered_map<wstring, std::pair<uint64_t, uint64_t>>;  // lower-case path -> ids of both versions
  ViewedMap viewed_;  // the marks of viewedTop_ (viewed.cpp)
  wstring viewedTop_;
  uint64_t viewedTime_ = 0;
  void LoadViewed();
  void SaveViewed();
  static uint64_t ShortId(std::wstring_view sha);
  static std::unordered_map<wstring, uint64_t> WorkingIds(const wstring& top, const std::vector<wstring>& paths);
  static void ApplyViewed(Cmp& c, const ViewedMap& marks);
  wstring CompareKey(const CmpFile& f) const;
  int CompareFileOf(const wstring& key) const;  // index into cmp_.files, -1
  int ViewedCount() const;
  static std::shared_ptr<Cmp> ComputeCompare(const wstring& top, const wstring& ref, bool committed, const ViewedMap& marks);  // worker
  void ApplyCompare(std::shared_ptr<Cmp> res, int gen);
  void EmitCompareRows(int repo);
  void EmitCompareTree(int repo, const CmpNode& n, const wstring& prefix, int depth);
  void PaintCompareRow(Canvas& c, const Row& r, float y, float x0, bool showActions);
  wstring CompareTitle() const;
  wstring CompareInfo() const;
  wstring CompareTip() const;  // the long form of the info line
  bool OpenCompareImage(const CmpFile& f, bool pin);
  void OpenCompareFile(const CmpFile& f, bool pin);
  std::vector<MenuItem> CompareMenu(int row) const;
  void RunCompareItem(int row, UINT id);
  void CompareRowMenu(int row);
  wstring CompareRemote(const wstring& arg);
  std::vector<wstring> CompareRefsOf(const LogCommit& c) const;  // refs on a commit the comparison can use

  bool Multi() const { return git::Repos().size() > 1; }
  float InputTop() const { return 35.f; }
  float ListTop() const { return InputTop() + inputH_ + 46 + BannerH(); }
  float RowH() const { return 22; }
  const git::State& RS(const Row& r) const { return *repos_[r.repo]; }
  wstring Key(const Row& r) const;
  bool Collapsible(const Row& r) const {
    return r.kind == kGroup || r.kind == kFolder || r.kind == kRepo || r.kind == kHistory || r.kind == kCompare ||
           r.kind == kCompareFolder || r.kind == kCommitFolder;
  }
  bool HistoryCollapsed() const { return collapsed_.count(L"h") > 0; }
  bool IsCollapsed(const Row& r) const { return collapsed_.count(Key(r)) > 0; }
  void Toggle(int row);
  void BuildRows();
  // Rows of a tree of files: a group's changes, or (group 3) the files of the commit log_[commit].
  void EmitTree(int repo, int group, const TreeNode& n, const wstring& prefix, int depth, int commit = -1);
  void SelectRepo(int repo);
  void UpdateCue();
  int HitRow(float y) const;
  int HitAction(int row, float x) const;
  int HitHeaderAction(float x, float y) const;
  void RowActions(const Row& r, std::vector<wchar_t>& icons) const;
  void DoAction(int row, int action);
  void OpenRow(int row, bool pin);
  void RowMenu(int row);
  // What a row of the changes shows (kind, group, repository, file / folder / submodule), and the row now showing
  // it: a context menu's message loop may rebuild rows_ (a refresh), so an action picked there finds its row again
  // (-1 when it is gone) instead of acting on whichever row took its index.
  wstring RowId(const Row& r) const;
  int FindRow(const wstring& id) const;
  void MoreMenu(POINT at, bool fromHeader);
  void RunGit(const wstring& args, const wstring& progress, std::function<void(bool)> then = nullptr, const wstring& in = L"");  // `in`: the repository to run in (default: the selected one)
  void PickLocalBranch(const wstring& placeholder, std::function<void(const wstring&)> pick);
  static std::vector<const git::Change*> GroupChanges(const git::State& s, int group);
  std::vector<const git::Change*> GroupChanges(int group) const;
  std::vector<const git::Change*> ItemsOf(const Row& r) const;
  // ---- submodules (submodule.cpp)
  // The submodule entry of a change row: a text tab with the recorded and the checked-out commit, the commits
  // between them and the changes inside the submodule (worker thread).
  void OpenSubmoduleChange(const Row& row);
  // A submodule's commits from `from` to `to` (branch comparison, history); `label`: its path for display.
  static void ShowSubmoduleRange(const wstring& subTop, const wstring& label, const wstring& title, const wstring& from,
                                 const wstring& to, const wstring& fromName, const wstring& toName);
  // Selects the repository of a submodule (expanded, scrolled into view); tells when it is not initialized.
  void OpenSubmoduleRepo(const wstring& path);
  // Discarding submodule entries: checks out the recorded commit (`submodule update`), with a confirmation that
  // says so; refused for a submodule with uncommitted changes or with only changes inside it. True: handled
  // (the items held submodules only).
  bool DiscardSubmodules(const std::vector<git::Change>& subs, const wstring& top);
  void PullWithSubmodules();
  void RunSubmoduleJob(const wstring& top, const wstring& args, const wstring& label, const wstring& doneText);
  wstring SubmoduleRemote(const wstring& op, const wstring& arg);
  void SubmoduleRowMenu(int row);  // context menu of a submodule entry / an uninitialized submodule (group 5)
  // The repository state whose changes hold `c` (a pointer into one of repos_); null when none does.
  git::StatePtr OwnerOf(const git::Change* c) const;
};
