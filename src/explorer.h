// File tree side view (lazy directory loading, git decorations, file operations).
#pragma once
#include "pane.h"

class ExplorerView : public Pane {
 public:
  ExplorerView();
  ~ExplorerView();
  void SetRoot(const wstring& root);
  void Reveal(const wstring& path, bool select = true);  // expands ancestors
  void OnFsChanged(const std::vector<wstring>& paths);
  void Refresh();
  void CollapseAll();
  void NewEntry(bool folder);
  void SetActiveFile(const wstring& path);
  bool RenameFile(const wstring& path, const wstring& name);  // as F2 there does; says itself what went wrong
  // the folder being looked for (Workbench::OpenFolder: a share slow to answer), said where no folder is open; "": none
  void SetConnecting(const wstring& dir);
  // File operations on the selection (keys, context menu). Copies/moves/deletes run through the shell on a worker
  // thread (progress, conflict dialogs, undo in Windows Explorer); the tree updates when they finish.
  void CopySelection(bool cut);  // to the shell clipboard (CF_HDROP + Preferred DropEffect)
  void Paste();
  void DuplicateSelection();
  void DeleteSelection(bool permanent);
  void CancelCut();
  bool Busy() const { return busy_; }  // a shell file operation (copy / move / delete) is running
  // The same actions as the context menu, for the focused selection (global shortcuts while the tree has focus).
  void CopySelectedPaths(bool relative);
  void CopySelectedReferences();
  void RevealSelected();
  // "Copy as context for an assistant" (context menu and palette commands). Both act on the tree selection, or when
  // nothing is selected: the Markdown copy on the active file, the tree on the workspace root. The work (git ls-files,
  // reading and decoding files) runs on a worker thread; only the newest request delivers, to the clipboard.
  // outFile / ask: test hooks (write the text there instead of the clipboard; skip the confirmation).
  void CopyContextMarkdown(const wstring& outFile = L"", bool ask = true);  // the selected files (folders expanded, ignore rules applied) as Markdown code blocks
  void CopyContextTree(const wstring& outFile = L"");  // a folder's structure as a text tree (see ContextTreeDir)
  // Test hook (remote command "view explorer <op> [arg]"): returns "ok", a result, or "error: ...".
  wstring Remote(const wstring& op, const wstring& arg);

  struct FileOp;
  struct OpCheck;
  void OpDone(std::shared_ptr<FileOp> op);  // UI thread, when a background operation has finished

 protected:
  void Paint(Canvas& c) override;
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
  struct Node {
    wstring name, path;
    bool dir = false, expanded = false, loaded = false;
    // a folder on a network path is listed on a worker (ListNet): listing meanwhile; relist: listed again after
    // (changed while listing); failed: the last listing failed (not retried by itself, only when asked: expand,
    // refresh, reveal)
    bool listing = false, relist = false, failed = false;
    Node* parent = nullptr;
    std::vector<std::unique_ptr<Node>> kids;
  };
  std::unique_ptr<Node> root_;
  std::vector<Node*> rows_;
  // nodes dropped by Reload stay alive until the next Flatten, so rows_ never holds dangling pointers
  std::vector<std::unique_ptr<Node>> dead_;
  int hover_ = -1, sel_ = -1, hoverAction_ = -1;  // sel_: focused row
  std::unordered_set<wstring> selSet_;            // selected rows (lower-case paths)
  wstring anchor_;                                // Shift range anchor
  std::unordered_set<wstring> cutSet_;            // cut items (lower-case paths), dimmed while the clipboard holds them
  DWORD cutSeq_ = 0;                              // clipboard sequence number after the cut
  float scroll_ = 0;
  ScrollBar vbar_;
  wstring active_;
  std::vector<wstring> recent_;
  wstring connecting_;
  int hoverRecent_ = -1;
  bool busy_ = false;         // a shell operation is running
  bool autoConfirm_ = false;  // test hook: skip confirmation dialogs
  // a folder on a network path (net_): listed on a worker, the tree filled in when that is done (a share that is
  // slow or gone never holds up the window). sync_: file operations that list right after their own (already
  // synchronous) work on the share, as before.
  bool net_ = false;
  int sync_ = 0;
  uint64_t gen_ = 0;          // SetRoot: listings of an earlier root are dropped
  int listings_ = 0;          // listings in flight
  bool findWaiting_ = false;  // Find(load) met a folder still being listed
  wstring revealPath_;        // Reveal waiting for listings: tried again when one is done
  bool revealSelect_ = false;
  bool Async() const { return net_ && !sync_; }
  void ListNet(Node* n);
  void Merge(Node* n, std::vector<std::pair<wstring, bool>>& entries);

  // mouse press / drag and drop inside the tree
  enum class Drag { None, Pending, Active } drag_ = Drag::None;
  enum class Click { None, Open, Toggle, SelectOpen } click_ = Click::None;  // action of a press released without drag
  wstring downPath_;
  float downX_ = 0, downY_ = 0, dragX_ = 0, dragY_ = 0;
  unsigned dragMods_ = 0;
  std::vector<wstring> dragItems_;
  wstring dropDir_;     // highlighted target folder ("" = cannot drop here)
  wstring expandPath_;  // collapsed folder under the cursor, expanded after a delay

  float RowH() const { return 22; }
  float ListTop() const { return 35; }
  void Load(Node* n);
  void Reload(Node* n);
  void Flatten();
  void FlattenInto(Node* n, int depth);
  int DepthOf(Node* n) const;
  int HitRow(float y) const;
  int HitAction(float x, float y) const;
  int RowOf(const wstring& path) const;
  void Activate(int row, bool pin);
  void Toggle(Node* n);
  void EnsureVisible(int row);
  void ContextMenu(int row);
  HMENU BuildMenu(Node* n);
  void RunMenuCommand(int cmd, Node* n);
  void Rename(Node* n);
  bool RenameTo(Node* n, wstring name);
  bool RenameNet(const wstring& from, const wstring& target, bool wasExpanded);  // net_: on a worker
  Node* Find(const wstring& path, bool load);
  Node* TargetDir();

  // selection
  bool IsSelected(int row) const;
  int SelCount() const { return (int)selSet_.size(); }
  void SelectOnly(int row);
  void SelectRange(int to, bool additive);
  void ToggleSelected(int row);
  void SelectPaths(const std::vector<wstring>& paths);  // reveals them; the first gets the focus
  std::vector<wstring> SelectedPaths() const;           // row order; the focused row when nothing is selected
  bool CutActive() const;
  int ensurePending_ = -1;  // EnsureVisible() while the view had no height (hidden side view): applied when painted
  wstring compareLeft_;  // "选择以进行比较": the file (or folder) remembered as the left side

  // operations
  void Transfer(std::vector<wstring> items, const wstring& dstDir, bool copy, DWORD clipSeq = 0);
  void Prepare(std::shared_ptr<FileOp> op);  // Copy / Move: its checks on the disk, then StartOp
  bool Prepared(FileOp& op);
  void StartOp(std::shared_ptr<FileOp> op);
  void OpApply(std::shared_ptr<FileOp> op, const OpCheck& c);  // OpDone, once what is on disk was looked at
  bool CanDrop(const std::vector<wstring>& items, const wstring& dir, bool copy) const;
  void DropFiles(std::vector<wstring> files, float x, float y);  // dropped from outside (Windows Explorer)
  wstring FolderAt(float x, float y) const;                     // drop target under a point ("" = none)
  void UpdateDrag();
  void EndDrag();
  wstring StateText();

  // copy as context (see CopyContextMarkdown)
  struct CtxResult;
  std::shared_ptr<std::atomic<uint64_t>> ctxGen_ = std::make_shared<std::atomic<uint64_t>>(0);  // newest request
  bool ctxBusy_ = false;  // the newest request is still running
  wstring ctxStatus_;     // test hook: the outcome of the last request
  std::vector<wstring> CommandSelection() const;  // palette commands: the tree selection or the active file
  wstring ContextTreeDir(const std::vector<wstring>& sel) const;
  // Collects on a worker thread, then (UI thread) confirms when large (ask) and puts the text on the clipboard, or
  // writes it to `outFile` instead (test hook; everything else is the same path).
  void StartContext(bool tree, std::vector<wstring> targets, wstring outFile, bool ask);
  void DeliverContext(uint64_t gen, std::shared_ptr<CtxResult> r);
};
