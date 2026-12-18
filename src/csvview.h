// CSV / TSV table view: a CSV document (csv.h) shown as a grid, in a tab of its own (a Preview document with
// Doc::csvTable, like the Markdown preview: 以表格查看 Ctrl+Shift+V, in the side group Ctrl+K V).
//
// The grid is drawn here (Direct2D) and only the rows on screen are decoded: the first row is the header
// (frozen, can be switched off), a row-number column on the left, columns sized from the first rows (long text
// cut with an ellipsis; drag a header edge to resize, double-click it to fit). Click a cell, Shift / drag to select
// a rectangle, the arrows / PageUp / PageDown / Home / End (Ctrl: to the edges) move, Ctrl+C copies the selection
// as tab-separated text. Clicking a header sorts by that column (ascending, descending, back to file order;
// numbers when the column holds numbers); the filter box (Ctrl+F) keeps the rows containing a text, in any column
// or one. Double click / Enter jumps to the cell's text in the editor; Ctrl+G goes to a row. Rows with another
// field count than the first are tinted, with a tooltip. The table follows the document: edits and reloads from
// disk read it again, keeping the scroll position, the sort and the filter. Read-only.
//
// JSON Lines documents (.jsonl / .ndjson / .jsonlines, or 按 JSONL 查看) show the same grid with a record per line:
// the columns are the top-level keys of the first records (and paths added by hand: 添加列), lines that are not JSON
// are tinted. The record under the caret is shown as a tree beside or below the grid (JsonDetail: 详情, F6 moves the
// focus there): nested values expand, strings wrap with their real line breaks; its menu copies a value or its path
// and adds a path as a column.
#pragma once
#include <unordered_map>

#include "doc.h"
#include "jsonl.h"
#include "pane.h"

struct StatusItem;
class EditorGroup;
class CsvView;
class JsonDetail;

namespace csvview {
void RegisterCommands();
bool IsTable(const Doc* d);  // a table document (Preview with csvTable)
// shows src (a CSV document) as a table: in the active group, or beside it (beside)
void OpenTable(const DocPtr& src, bool beside);
// the editor's CSV documents: column colours (SCN_STYLENEEDED), set up after the language's styles
void EditorNotify(EditorGroup* g, void* scn);
void SetupEditor(EditorGroup* g, Doc* d);
// status bar: the editor's caret column ("列 3: 名称"), the delimiter; a table's row / column
void AddStatusItems(std::vector<StatusItem>& L, std::vector<StatusItem>& R, Doc* d);
// the editor title button for d (a CSV document: 以表格查看; a table: its source), 0 none
wchar_t TitleAction(Doc* d, wstring* tip);
void RunTitleAction(EditorGroup* g);
void AddTabMenu(HMENU m, Doc* d);           // ids 80..
void TabMenuPick(int id, const DocPtr& d);  // (other ids are ignored)
// Ctrl+F / Ctrl+G in a table: true when handled
bool Find(EditorGroup* g);
bool GotoPrompt(EditorGroup* g);
CsvView* Create(EditorGroup* g);  // the group's table view
// test hook (remote `view csv <op> [arg]`): the table shown in the active group (else any group)
//   state | status | info | scroll <rows> | top <row> | hscroll <dips> |
//   select <r1> <c1> [<r2> <c2>] | cell <r> <c> | row <r> | copy (the TSV Ctrl+C would copy) | sort <col> asc|desc|none |
//   clicksort <col> | filter <text> (- clears) | filtercol <col|-1> | key <name> | click <x> <y> [shift] |
//   dblclick <x> <y> | hover <x> <y> | tip | delim auto|comma|tab|semicolon|pipe|<c> | header 0|1 | widths |
//   fit <col> | resize <col> <dips> | jump (Enter) | goto <row> | open [side] (the active CSV document as a table) |
//   editor (the editor's caret column)
//   JSONL: viewjsonl (按 JSONL 查看) | statusbar | clickrecord | columns | addcol <path> | delcol <col> |
//   rowerror <row> | kinds <row> | splitdrag <dips> |
//   detailpane on|off|toggle|right|bottom|size <dips> | detail (the record tree, a row per line) | dsel <i> |
//   dtoggle <i> | dcopy <i> value|path (the text, not put on the clipboard) | dcol <i> (添加为列) | dkey <key> |
//   dclick <x> <y> | ddbl <x> <y> | dhover <x> <y> | dscroll <n> | dexpand <i> | dcollapse <i> (all below) |
//   djump <i> | dfocus
wstring Remote(const wstring& op, const wstring& arg);
}  // namespace csvview

namespace csv {
class Table;
}

class CsvView : public Pane {
 public:
  CsvView();
  ~CsvView();
  bool CreateView(HWND parent);
  void SetDoc(DocPtr d);
  Doc* Current() const { return doc_.get(); }
  void ApplyZoom(int zoom);
  void FocusFilter();
  bool OwnsFocus() const;  // the grid or its filter box has the focus
  void PromptGoto();       // 转到行 (Ctrl+G)
  void StatusItems(std::vector<StatusItem>& out);
  wstring Remote(const wstring& op, const wstring& arg);
  void TableChanged();  // the model has new rows / order / progress
  std::function<void()> onState;
  std::function<void()> onFocus;
  // JSONL
  bool DetailOn() const;        // the record detail is shown
  void SetDetail(int on);       // 1 show, 0 hide, -1 toggle (all tables: a setting)
  void SetDetailRight(bool right);
  bool DetailRight() const;     // beside the grid (else below)
  void FocusDetail();
  void PromptAddColumn();       // 添加列（路径）...
  bool AddPathColumn(const wstring& path, wstring* err);
  void JumpToSource(int64_t line, int64_t col, int64_t len);  // (1-based line / column in the source)
  csv::Table* Model() const { return t_; }
  void ApplyDetailLayout();     // the setting changed: lay out again

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void FocusChanged(bool f) override;
  HCURSOR CursorAt(float x, float y) override;
  void Timer(UINT_PTR id) override;

 private:
  friend class JsonDetail;
  DocPtr doc_;
  csv::Table* t_ = nullptr;
  std::unique_ptr<TextInput> filter_;
  std::unique_ptr<JsonDetail> detail_;
  bool splitDrag_ = false;
  float splitPos0_ = 0, splitSize0_ = 0;
  ScrollBar vbar_;
  float scale_ = 1, fontSize_ = 13, rowH_ = 22, charW_ = 7;
  ComPtr<IDWriteTextFormat> cell_, head_, num_;
  // hover / drag
  int resizeCol_ = -1;  // dragging a column edge
  float resizeX0_ = 0, resizeW0_ = 0;
  bool selecting_ = false, hdragging_ = false;
  float hdragX0_ = 0, hdragOff0_ = 0;
  int hoverPart_ = 0;  // toolbar part under the mouse (Part)
  int64_t tipRow_ = -2;
  int tipCol_ = -2;
  wstring tip_;  // the tooltip shown (test hook)
  uint64_t paintGen_ = UINT64_MAX;

  // geometry (DIPs); the grid takes TW() x TH() (the record detail, when shown, the rest)
  float BarH() const { return 36; }
  float HeadH() const { return std::round(rowH_ + 4); }
  float GridY() const { return BarH() + HeadH(); }
  float GutterW() const;
  float HBarH() const { return 10; }
  bool HBarShown() const;
  float TW() const;
  float TH() const;
  float SplitW() const { return 5; }
  float DetailSize() const;  // its width (right) / height (bottom), clamped to the view
  bool SplitterAt(float x, float y) const;
  void LayoutDetail();
  float GridH() const { return std::max(0.f, TH() - GridY() - (HBarShown() ? HBarH() : 0)); }
  float ViewW() const { return std::max(0.f, TW() - GutterW() - 14); }
  float ColW(uint32_t c) const;
  float ColX(uint32_t c) const;  // from the start of the first column (before scrolling)
  float TotalW() const;
  int VisibleRows() const { return std::max(1, (int)(GridH() / rowH_)); }
  float MaxXOff() const { return std::max(0.f, TotalW() - ViewW()); }

  void EnsureWidths();
  void FitColumn(uint32_t c);
  void ClampScroll();
  void EnsureVisible(uint64_t row, uint32_t col);
  void MoveCaret(int64_t row, int64_t col, bool extend);
  void SelectAll();
  void Changed();  // caret moved: repaint, status
  enum Part { kNone, kFilterClear, kFilterCol, kDelim, kHeaderToggle };
  int PartAt(float x, float y) const;
  void PartRect(int part, float& x, float& w) const;
  // a point in the grid: view row (-1 header), column (-1 row numbers); false: outside
  bool HitCell(float x, float y, int64_t& row, int& col) const;
  int EdgeAt(float x, float y) const;  // the column whose right edge is under the point (header), -1 none
  void ShowMenu();
  void ColumnMenu();
  void DelimiterMenu();
  void Jump();  // the caret cell in the editor
  wstring SelectionTsv(size_t* rowsCopied = nullptr, bool* capped = nullptr);
  void Copy();
  void UpdateTip(float x, float y);
  void LayoutFilter();
  void ApplyFilterText();
  wstring InfoText() const;
};

// The record under a JSONL table's caret as a tree (a child of the CsvView): a row per member / item, containers
// expand and collapse (what the user opened or closed stays so for the next records, by path), strings wrap.
class JsonDetail : public Pane {
 public:
  explicit JsonDetail(CsvView* owner) : owner_(owner) {}
  void Reset();                    // another table
  void Sync();                     // the caret's record: read again when it changed
  void ApplyZoom(float scale);
  wstring Remote(const wstring& op, const wstring& arg);
  wstring SelectedPath() const;    // (the selected row's path, lead dot)

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void FocusChanged(bool f) override;
  HCURSOR CursorAt(float x, float y) override;

 private:
  struct Row {
    jsonl::Node* n = nullptr;  // null: a note ("还有 N 项")
    int depth = 0, parent = -1;
    bool open = false;         // a container shown expanded
    jsonl::Path path;
    wstring key, val, preview;  // the label, the value shown, a collapsed container's compact text
    float y = 0, h = 0, keyW = 0;
    ComPtr<IDWriteTextLayout> lay;  // a value over several lines
  };
  CsvView* owner_;
  uint64_t rec_ = UINT64_MAX, gen_ = UINT64_MAX;
  string text_;  // the record (UTF-8)
  jsonl::Node root_;
  bool bad_ = false;
  wstring why_, title_, sub_;
  int64_t errLine_ = 0, errCol_ = 0;
  ComPtr<IDWriteTextLayout> badLay_;
  std::vector<Row> rows_;
  std::unordered_map<wstring, bool> open_;  // the user's choice, by path
  int sel_ = -1, hover_ = -1, hoverBtn_ = 0;
  float scroll_ = 0, contentH_ = 0, measuredW_ = -1;
  ScrollBar vbar_;
  float scale_ = 1, fontSize_ = 13, lineH_ = 20;
  ComPtr<IDWriteTextFormat> mono_, wrap_, head_;
  wstring tip_;

  float HeadH() const { return std::round(fontSize_ * 2.3f); }
  float ViewH() const { return std::max(0.f, H() - HeadH()); }
  float ValueX(const Row& r) const;
  float TextW() const { return std::max(40.f, W() - 16); }
  void Load(uint64_t rec);
  void Build();    // rows_ from the tree and open_
  void Measure();  // the rows' heights for the width
  bool DefaultOpen(const jsonl::Node& n, int depth) const;
  void Toggle(int i, int open = -1);  // -1 toggle
  void SetAll(int i, bool open);      // the row and everything below (-1: all)
  void Select(int i, bool reveal = true);
  void Reveal(int i);
  int RowAt(float y) const;
  int ButtonAt(float x, float y) const;  // 1 orientation, 2 close
  void ClampScroll();
  string ValueOf(int i) const;          // 复制值
  wstring PathOf(int i) const;          // 复制路径
  void CopyValue(int i);
  void CopyPath(int i);
  void AddColumn(int i);
  void Jump(int i);
  void ShowMenu(int i);
};
