// Folder comparison (side view): two directory trees, file by file — what only one side has, what differs, what is
// the same. For a project copy an assistant worked in, another git worktree, a release folder against a build output.
// Differing files open side by side in the diff view; files can be copied to the other side (confirmed; what is
// overwritten is kept in local history, or in the Recycle Bin when local history cannot keep it).
//
// The scan runs on worker threads and never blocks the UI: both trees are walked together (directory reparse points,
// symbolic links and junctions, are not followed, so a loop cannot hang it; the directories searches skip, .git,
// node_modules and the like, are left out unless asked for), then the files on both sides are classified: same size
// and modification time count as the same (unless "always compare content"), a different size as different (unless
// line ends or whitespace are ignored), everything else is compared by content, streamed in chunks, a few files at a
// time. Cancellable at any moment; the results of an older scan are dropped.
#pragma once
#include "pane.h"

class FsWatcher;

namespace foldercmp {
enum Kind : uint8_t { kOnlyLeft = 0, kOnlyRight = 1, kDiff = 2, kSame = 3 };
struct Options {
  bool all = false;      // include the directories searches skip (.git, node_modules, ...)
  bool eol = false;      // CRLF and LF count as the same line break (text files)
  bool ws = false;       // whitespace at the start and end of lines is ignored (text files; line breaks too)
  bool content = false;  // compare the content also when size and modification time are equal
};
struct Entry {
  wstring rel, lower;  // path relative to both roots (backslashes); lower-case with '/' (filter)
  Kind kind = kSame;
  bool binary = false;  // compared byte for byte (not text)
  bool loose = false;   // the same only with the ignore options (the bytes differ)
  bool error = false;   // could not be read (counted as different)
  uint64_t lsize = 0, rsize = 0, ltime = 0, rtime = 0;  // times: FILETIME
};
struct Result {
  wstring left, right;
  Options opt;
  std::vector<Entry> entries;  // by path
  std::vector<int> tree;       // entry indices in tree order (a folder's subfolders before its files)
  int count[4] = {};
  int links = 0, excluded = 0, unreadable = 0;  // directories not followed / left out; listings that failed
  bool cancelled = false;
  wstring error;  // the comparison could not run (a root is missing)
  int ms = 0;
};

// The two folders (pickers: the first one defaults to the open folder) — then the comparison in the side bar.
void PickAndCompare(const wstring& left = L"");
void Compare(const wstring& left, const wstring& right);
void Install();  // commands
// Test hook "foldercmp start <left>|<right>[|opts] | state | list | open <n> | copy <n> left|right | refresh |
// cancel | filter <t> | opt <eol|ws|all|content> 0|1 | kind <0-3> 0|1 | tree 0|1 | swap | toggle <n> | menu <n> |
// close | watch (what is watched, auto refresh state)"
wstring Remote(const wstring& arg);
}  // namespace foldercmp

namespace diffseq {
struct Step;
}

class FolderCompareView : public Pane {
 public:
  FolderCompareView();
  ~FolderCompareView();
  bool CreateView(HWND parent);
  void Start(const wstring& left, const wstring& right);  // a new comparison with the current options
  void Refresh();                                         // the same folders again
  void Cancel();
  void CloseCompare();
  bool Active() const { return !left_.empty(); }
  bool Copying() const { return copying_; }  // files are being copied (the window waits for it before closing)
  void FocusList();
  wstring Remote(const wstring& op, const wstring& arg);
  bool NearDiff(const wstring& key, int dir, diffseq::Step& out);  // the differing file next to that one (diffseq.h)

  struct Row;
  struct Prog;

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void FocusChanged(bool f) override { Invalidate(); }
  void Timer(UINT_PTR id) override;
  LRESULT Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) override;

 private:
  wstring left_, right_;
  foldercmp::Options opt_;
  bool show_[4] = {true, true, true, false};
  bool tree_ = true;
  std::shared_ptr<foldercmp::Result> res_;  // shown (null: none yet)
  std::shared_ptr<Prog> prog_;              // the running scan (null: none)
  uint64_t gen_ = 0;
  bool scanning_ = false, copying_ = false;
  int copyDone_ = 0, copyTotal_ = 0;
  std::shared_ptr<std::atomic<int>> copyProg_;
  wstring note_;  // status line after a cancel or an error
  wstring status_;  // the status line as painted (its tooltip when it does not fit)
  bool statusCut_ = false, hoverStatus_ = false;
  float pickY_ = 172;  // the empty state's button (below the wrapped text)
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

  // Auto refresh: while a comparison is shown both folders are watched (whether in the open folder or not); a
  // change under them (not in the directories left out) compares again after a quiet moment (~0.5 s, at most
  // ~2 s while changes keep coming), in the background: the list stays as it is (selection, scroll, collapsed
  // folders) until the new result replaces it, and the progress shows only if that takes a while. Never while
  // files are being copied, or while a menu or a dialog that acts on the rows is open (it runs afterwards).
  std::unique_ptr<FsWatcher> watch_[2];
  wstring watched_[2];
  bool autoDue_ = false;  // a change came since the last comparison started
  bool quiet_ = false;    // the running comparison is an automatic one
  uint64_t dueSince_ = 0, scanStart_ = 0;
  int modal_ = 0;         // menus / dialogs open
  int autoRuns_ = 0;      // automatic comparisons started (test hook)
  bool Watch();           // starts / stops watching to match the folders compared (true: a lost side is back)
  void FsChanged(const std::vector<wstring>& paths);
  void AutoRefresh();     // the debounce timer fired
  bool ScanShown() const;  // the running comparison is shown as such (not a quick automatic one)
  void CancelQuiet();     // drops an automatic comparison (it runs again later)
  void BeginModal();
  void EndModal();
  void SyncActivity();    // the activity bar's item: shown while a comparison exists

  std::unique_ptr<TextInput> filter_;
  wstring filterText_;
  std::vector<Row> rows_;
  std::unordered_set<wstring> collapsed_;  // lower-case folder paths
  int sel_ = -1, hover_ = -1, hoverAct_ = -1, hoverHead_ = -1, hoverChip_ = -1;
  bool hoverCancel_ = false, hoverPick_ = false, hoverClear_ = false;
  int hoverPath_ = -1;
  float scroll_ = 0;
  ScrollBar vbar_;
  ComPtr<IDWriteTextFormat> wrap_;

  float RowH() const { return 22; }
  float ListTop() const;
  void Launch();
  void Apply(uint64_t gen, std::shared_ptr<foldercmp::Result> r);
  void BuildRows();
  void ClampScroll();
  void EnsureVisible(int row);
  int HitRow(float y) const;
  int HitHead(float x, float y) const;
  int HitChip(float x, float y) const;
  int HitAction(int row, float x) const;
  void RowActions(int row, std::vector<int>& acts) const;  // 0 copy to right, 1 copy to left, 2 open file
  std::vector<int> EntriesOf(int row) const;               // the files a row stands for
  void Open(int row, bool pin);
  void OpenSide(int entry, bool right);
  void Toggle(int row);
  void ContextMenu(int row);
  void MoreMenu();
  void SetOption(int which, bool on);  // 0 eol, 1 ws, 2 all, 3 content: compared again
  void SetKindShown(int k, bool on);
  void SetTree(bool on);
  void Swap();
  void CopyEntries(std::vector<int> entries, bool toRight, bool ask = true);
  wstring RowKey(int row) const;
  int FindRowKey(const wstring& key) const;
  void SaveOptions();
  wstring StateText();
  wstring ListText();
  wstring MenuText(int row);
  wstring SideRoot(bool right) const { return right ? right_ : left_; }
};
