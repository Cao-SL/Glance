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
#pragma once
#include "doc.h"
#include "pane.h"

struct StatusItem;
class EditorGroup;
class CsvView;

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
  DocPtr doc_;
  csv::Table* t_ = nullptr;
  std::unique_ptr<TextInput> filter_;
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

  // geometry (DIPs)
  float BarH() const { return 36; }
  float HeadH() const { return std::round(rowH_ + 4); }
  float GridY() const { return BarH() + HeadH(); }
  float GutterW() const;
  float HBarH() const { return 10; }
  bool HBarShown() const;
  float GridH() const { return std::max(0.f, H() - GridY() - (HBarShown() ? HBarH() : 0)); }
  float ViewW() const { return std::max(0.f, W() - GutterW() - 14); }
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
