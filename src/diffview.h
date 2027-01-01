// Read-only diff viewer for DocKind::Diff documents with sideBySide: the two versions (Doc::diffLeft / diffRight)
// side by side with aligned rows, or inline (removed lines above added lines). Rows are painted virtually with one
// cached DirectWrite layout per visible line, so 20k-line files stay smooth.
#pragma once
#include "doc.h"
#include "findbar.h"
#include "hovertip.h"
#include "hunk.h"
#include "linediff.h"
#include "pane.h"
#include "sci.h"

namespace lang::service {
struct DocState;
}

// Actions some comparisons offer besides the view's own (local history: restore the version shown). The first is a
// button in the header, all of them are in the context menu. Set by their owner (lhist::Install); called with the
// comparison shown, empty for the others.
struct DiffExtraAction {
  wstring label, tip;
  std::function<void()> run;
};
extern std::function<std::vector<DiffExtraAction>(const Doc*)> g_diffExtraActions;

class DiffView : public Pane {
 public:
  const wchar_t* UiaIcon(wchar_t g) const override { return g == 0xEB84 ? L"内联显示" : g == 0xEB56 ? L"并排显示" : g == 0xEB7D ? L"忽略空白差异" : nullptr; }
  DiffView();
  ~DiffView();
  std::function<void()> onFocus;
  std::function<void()> onState;  // selection / position changed (status bar)

  // Shows d. Re-diffs when d->diffVersion changed since it was last shown (keeping the position for a known doc);
  // a doc seen for the first time starts at its first change.
  void SetDoc(DocPtr d);
  Doc* Current() const { return doc_.get(); }
  void Refresh();       // the texts of the current doc were replaced: re-diff, keep scroll and current change
  void Forget(Doc* d);  // the doc was closed: drop its remembered view state
  void ApplyZoom(int zoom);
  void ApplyTheme() { Invalidate(); }  // (syntax colours are re-read from the theme when painting)

  // Find, driven by the editor group's find bar: matches on both sides (every occurrence shown), the current one
  // selected. Re-evaluated when the texts or the mode change.
  FindBar* findBar = nullptr;  // the group's bar (the test hooks open and close it)
  std::function<void(int cur, int total, bool capped)> onFindCount;
  void Find(const FindOpts& o, int dir);  // 0: incremental (from the selection start), 1 next, -1 previous
  void FindClose();                       // the bar closed: forget the query and the highlights
  bool FindActive() const { return findOn_; }
  float HeaderHeight() const { return HeaderH(); }  // the find bar is placed below it

  void NextChange(int dir);  // +1 next, -1 previous (wraps around)
  void SetInline(bool on);   // preference, remembered in settings; narrow panes are always inline
  bool InlinePref() const { return inlinePref_; }
  bool IsInline() const { return inline_; }
  // Lines that differ only in white space (at their ends, in its amount) are no changes: they show as unchanged lines,
  // each side with its own text, and the header says how many there are. Remembered in settings.
  void SetIgnoreSpace(bool on);
  bool IgnoresSpace() const { return ignoreSpace_; }
  // Long lines go on below instead of beyond the right edge (no horizontal scrolling); beside each other, a row is as
  // tall as the taller of its two lines. Remembered in settings.
  void SetWrap(bool on);
  bool Wraps() const { return wrap_; }
  int ChangeCount() const { return (int)hunks_.size(); }
  int CurrentChange() const { return curHunk_; }
  void Copy();
  void SelectAll();
  bool OpenAtCaret();     // opens diffPath at the caret's line of the new version; false if there is no file
  void GotoLine(int line);  // 1-based line of the new version
  int LineCount() const { return (int)R_.size(); }
  // status bar: 1-based line/column of the caret on its side, selected characters / lines
  bool CaretInfo(int64_t& line, int64_t& col, int64_t& selChars, int64_t& selLines) const;
  wstring SelectedText() const;
  wstring Remote(const wstring& op, const wstring& arg);  // test hooks "diff.*"

  // Change block (hunk) actions of git comparisons, on the current change. A worktree comparison (index ↔ working
  // file) can stage a hunk or discard it from the working file (asks first; never writes under unsaved edits), a
  // staged one (HEAD ↔ index) can unstage it. They run in the background; the comparison refreshes afterwards and
  // the next remaining change becomes current. An untracked file's only hunk is the whole file: staging stages it.
  bool CanStageHunk() const;
  bool CanUnstageHunk() const;
  bool CanDiscardHunk() const;
  void StageHunk();
  void UnstageHunk();
  void DiscardHunk();
  bool HunkBusy() const { return hunkBusy_; }
  // The same for only the changed lines in the selection (without one: the caret's line), across all the change
  // blocks it touches (hunk.h has the rules). Side by side a selected row takes both of its lines: the removed line
  // and the added one beside it go together (inline view: each line is its own row). When the selection covers
  // changed lines of a block, that block's action buttons act on the selected lines.
  bool CanStageLines() const { return CanLines(kStage); }
  bool CanUnstageLines() const { return CanLines(kUnstage); }
  bool CanDiscardLines() const { return CanLines(kDiscard); }
  void StageLines() { RunLines(kStage); }
  void UnstageLines() { RunLines(kUnstage); }
  void DiscardLines() { RunLines(kDiscard); }

  // Language navigation (diffnav.cpp), as in the editor: Ctrl+hover, Ctrl+click, hover tips, and these for the name at
  // the caret. A question is about the text of the side it is asked in (lang::service, DocState::aside), whatever the
  // file on disk says by now; what is found in the same file is shown here, in that text.
  // Review notes (diffnotes.cpp): the lines the selection or the caret is on, 0-based, in the file `path`; side: notes.h
  bool NoteSpot(wstring& path, int& side, int& first, int& last, std::vector<string>& lines) const;
  wstring NotesText();

  bool GoTo(int what);  // what: lang::service::Jump
  void FindReferences();
  // Shows an answer: l.path "" is a place in the version definitions were last asked about in, the path of the version
  // references were asked about in a place there. False when this text does not have it.
  bool GoToLoc(const sym::Location& l);
  bool CaretPlace(int& side, int& line, int& col) const;  // the version (0 old, 1 new), 1-based line and UTF-16 column
  void GoToPlace(int side, int line, int col, int len);   // selects it, scrolled into view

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
  LRESULT Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) override;

 private:
  enum Kind : uint8_t { Same, Del, Add, Mod };
  struct Row {
    int l = -1, r = -1;  // line indexes on the old / new side (-1: filler)
    int pair = -1;       // inline mode: the line of the other side this one is compared with (intra-line)
    int hunk = -1;
    Kind kind = Same;
  };
  struct Range {
    int a, b;  // UTF-16 offsets [a, b)
  };
  struct Intra {
    std::vector<Range> left, right;
  };
  struct LineLayout {
    ComPtr<IDWriteTextLayout> layout;
    wstring text;
    float width = 0;
    uint32_t used = 0;
    uint32_t synStamp = 0;   // syntax colours applied as of this synStamp_
    bool styled = false;     // has colour / weight runs
    bool truncated = false;  // text holds only the start of the line (kMaxLayoutChars)
    // wrapped: the indentation (the first `skip` units) is not part of the layout, which stands `indent` to the right,
    // so that the lines the text goes on in are indented as its first (as in the editor)
    int skip = 0;
    float indent = 0;
    int lines = 1;  // how many lines it takes
  };
  struct Saved {
    int topRow = 0;  // the row at the top of the view and how much of it is above
    double topOff = 0, scrollX = 0;
    int hunk = -1;
    int side = 1, anchorRow = 0, anchorCol = 0, caretRow = 0, caretCol = 0;  // selection
  };
  struct Pos {
    int row = 0, col = 0;
  };

  DocPtr doc_;
  uint64_t version_ = 0;
  std::unordered_map<Doc*, Saved> saved_;
  // model (own copies: the doc's strings may be replaced at any time)
  string leftText_, rightText_;
  std::vector<std::string_view> L_, R_;
  std::vector<linediff::Hunk> hunks_;
  std::vector<std::vector<std::pair<int, int>>> align_;  // per hunk: (old, new) line pairs in display order
  int added_ = 0, removed_ = 0;
  bool identical_ = false, eolOnly_ = false;
  bool ignoreSpace_ = false;
  int spaceRows_ = 0;  // ignoring white space: the lines shown as unchanged whose texts differ
  bool crlfL_ = false, crlfR_ = false;
  int maxCols_ = 0;
  // rows of the current mode
  std::vector<Row> rows_;
  std::vector<std::pair<int, int>> hunkRows_;  // [first, end) row of each hunk
  bool inlinePref_ = false, inline_ = false;
  int curHunk_ = -1;
  bool pendingFirst_ = false;  // reveal the first change once the pane has a size
  int diffMs_ = 0, paintMs_ = 0;  // timings for the test hooks
  // view
  ComPtr<IDWriteTextFormat> fmt_, numFmt_;
  float fontSize_ = 14, lineH_ = 19, charW_ = 8;
  int tabWidth_ = 4;
  double scrollY_ = 0, scrollX_ = 0;
  float maxLineW_ = 0;
  ScrollBar vbar_;
  bool hdrag_ = false, hhot_ = false;
  float hdragX_ = 0;
  double hdragPos_ = 0;
  // caches
  std::unordered_map<uint64_t, LineLayout> layouts_;  // key: side << 32 | line
  std::unordered_map<uint64_t, Intra> intra_;         // key: left << 32 | right
  uint32_t frame_ = 0;
  // selection: within one side (side-by-side) or the single column (inline, side 0)
  int selSide_ = 1;
  Pos anchor_, caret_;
  bool selecting_ = false;
  float lastX_ = 0, lastY_ = 0;
  // header buttons: 0 previous, 1 next, 2 toggle inline, 3 ignore white space (w 0: no room for it)
  struct Btn {
    float x = 0, y = 0, w = 0, h = 0;
  } btn_[4];
  int hoverBtn_ = -1;
  Btn xbtn_;           // the first extra action's button (w 0: none shown)
  bool xhot_ = false;  // the mouse is on it
  void RunExtra(int i);
  // hunk actions
  enum HunkAct : uint8_t { kStage, kUnstage, kDiscard };
  int gitKind_ = 0;          // 0 none, 1 worktree (index ↔ working file), 2 staged (HEAD ↔ index)
  bool untracked_ = false;   // worktree comparison of a file git does not track
  bool hunkBusy_ = false;
  struct NoteMark {
    std::vector<int> ids;  // the notes that start on the line
    bool more = false;     // a line further down in one
    bool sent = false;
  };
  std::unordered_map<uint64_t, NoteMark> noteAt_;  // version << 32 | line
  uint64_t noteStamp_ = 0, noteVersion_ = 0;       // what noteAt_ was made from
  const Doc* noteDoc_ = nullptr;
  int noteHover_ = -1;
  int NoteSide(int ver) const;
  void PlaceNotes();
  const NoteMark* NoteOf(int ver, int line) const;
  const NoteMark* NoteUnder(float x, float y, int* rowOut = nullptr);
  bool PaintNote(Canvas& c, int ver, int line, float x, float y, float w, float h);
  bool NoteClick(float x, float y);
  void NoteHover(float x, float y);
  bool RowUnder(float y, int& row) const;
  int hoverHunk_ = -1, hoverAct_ = -1;  // hunk under the mouse; its action button under the mouse (slot)
  Doc* pendingDoc_ = nullptr;  // after an action: the next refresh of this doc makes the following change current
  int pendingB0_ = -1;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  ComPtr<IDWriteTextFormat> iconFmt_;
  int HunkSlots(HunkAct* out) const;  // available actions in button order (at most 2)
  bool CanHunk(HunkAct a) const;
  void RunHunk(HunkAct a, int k);
  void StartHunkOp(HunkAct a, hunk::Request q, int oldB0);  // runs q in the background (checks done)
  void HunkFinished(HunkAct a, const wstring& path, Doc* doc, int oldB0, hunk::Result& r);
  bool CanLines(HunkAct a) const;
  void RunLines(HunkAct a);
  // the changed lines of the selection (caret: without one, the caret's row) as blocks in hunk order
  std::vector<hunk::Block> PickedLines(bool caret) const;
  bool SelectionPicks(int k) const;  // a (non-empty) selection covers changed lines of hunk k
  void ClassifyDoc();
  float BtnH() const { return std::max(14.f, lineH_ - 2); }
  float BtnW() const { return BtnH() + 4; }
  float ActW() const;  // width of the action strip at the start of the new version's gutter (0: none)
  float StripW(int side) const { return inline_ || side == 1 ? ActW() : 0.f; }
  bool HunkBtnRect(int k, int slot, float& x, float& y, float& w, float& h) const;
  bool HitHunkBtn(float x, float y, int& k, int& slot) const;
  int HunkAtY(float y) const;
  void PaintHunkButtons(Canvas& c, int k);
  wstring HunkLabel(HunkAct a, bool tip = false, bool lines = false) const;

  // syntax colouring: one Lexilla style byte per text byte of each side, lexed like the editor does (lexstyle)
  struct SynSide {
    std::vector<uint8_t> st;  // styles of the side's text; only the first `valid` bytes are current
    size_t valid = 0;
    bool done = true;  // nothing (more) to lex for this side
  };
  SynSide syn_[2];
  const Lang* synLang_ = nullptr;  // language syn_ is (being) made for
  bool synPending_ = false;        // a background lex is running
  uint64_t synGen_ = 0;            // request number (stale background results are dropped)
  int synMs_ = 0;                  // duration of the last lex
  std::shared_ptr<std::atomic<bool>> synCancel_;
  struct SynColor {
    D2D1_COLOR_F c{};
    bool on = false, bold = false, italic = false;  // on: differs from the default text look
  };
  SynColor pal_[256];
  uint64_t palKey_ = 0;  // theme + language the palette was read for
  Sci palSci_;           // hidden Scintilla: ApplyLang on it gives the editor's exact style colours
  std::vector<ComPtr<ID2D1SolidColorBrush>> synBrush_;  // per style, of brushRT_ (null: default colour)
  ComPtr<ID2D1RenderTarget> brushRT_;
  uint32_t synStamp_ = 1;  // bumped whenever styles, palette or brushes change: layouts re-style when drawn
  void StartSyntax(const string* oldL, const string* oldR);  // the texts (or the language) changed
  void SynFinished(uint64_t gen, std::vector<std::pair<int, std::vector<uint8_t>>>& res, int ms);
  void EnsurePalette();
  void EnsureBrushes(Canvas& c);
  void StyleLayout(LineLayout* ll, int side, int line);
  struct SynRun {
    uint32_t a, b;
    int style;
  };
  bool SynRuns(int side, int line, size_t units, bool truncated, std::vector<SynRun>& out) const;

  // find
  struct LMatch {
    int line, a, b;  // UTF-16 offsets within the (whole) line
  };
  struct RMatch {
    int row, col, a, b;  // col: display column (side-by-side 0 old / 1 new, inline 0)
  };
  bool findOn_ = false, findCapped_ = false, findBad_ = false;
  FindOpts findOpts_;
  std::vector<LMatch> fm_[2];    // matches per version, in line order
  std::vector<int> fmIdx_[2];    // per line: first index into fm_ (size lines + 1)
  std::vector<RMatch> matches_;  // what is shown, in row / column / offset order
  int curMatch_ = -1;            // the match that is the selection, -1 none
  int findMs_ = 0;
  void SearchTexts();     // fm_ from the texts and findOpts_
  void BuildMatchRows();  // matches_ from fm_ and rows_
  void SyncCurMatch();    // curMatch_ from the selection
  void ReportFind();
  void GoToMatch(int i);
  int MatchAt(int row, int col) const;  // first index of matches_ at or after (row, col)
  int64_t MatchKey(int row, int col, int a) const { return ((int64_t)row * 2 + col) << 32 | (uint32_t)a; }

  void Rebuild();  // re-diff the doc's texts (copies them)
  void Compare();  // hunks_ and what follows from them, from L_ and R_
  void BuildRows();
  // Changes what the rows are (`change` rebuilds them) and keeps the line at the top of the view and the find match.
  void Relayout(const std::function<void()>& change);
  void ClearCaches();
  bool UpdateMode();  // effective inline from the preference and the width; true if it changed
  void ChangeMode(bool inl);
  // geometry (DIPs)
  float HeaderH() const { return 30; }
  float BannerH() const { return identical_ ? 26.f : 0.f; }
  float BodyTop() const { return HeaderH() + BannerH(); }
  float HBarH() const { return MaxScrollX() > 0 ? 10.f : 0.f; }
  float BodyH() const { return std::max(0.f, H() - BodyTop() - HBarH()); }
  float ContentW() const { return std::max(0.f, W() - 14); }
  float ColW() const { return inline_ ? ContentW() : std::floor(ContentW() / 2); }
  float NumGutterW() const;  // line numbers and the +/- sign
  float GutterW(int side) const { return StripW(side) + NumGutterW(); }
  float TextX(int side) const { return (inline_ ? 0 : side * ColW()) + GutterW(side); }
  float TextW() const { return std::max(0.f, ColW() - NumGutterW() - ActW()); }  // the narrower column's
  // Rows. Where a row is and how tall it is goes through these only (DIPs from the top of the first row); nothing else
  // may count on rows being one line tall.
  double RowY(int row) const;      // its top edge; rows_.size(): the end of the last one
  float RowH(int row) const;
  int RowAtY(double y) const;      // -1 above the first row, rows_.size() below the last
  double ContentH() const { return RowY((int)rows_.size()); }
  // While wrapping: the lines each row takes, estimated until the row comes into view, and their sums as a Fenwick tree
  // (rows are measured while scrolling: changing one height and finding a row both take log n). Else empty.
  std::vector<int> rowLines_, rowSums_;
  std::vector<int> cols_[2];  // display columns of each line, for the estimate
  float wrapW_ = 0;           // the text width layouts_ and rowLines_ are for
  bool wrap_ = false;
  float WrapW() const;                 // the text width to wrap at: the same on both sides
  void SizeRows();                     // rowLines_ anew: the rows, the width or the font changed
  bool MeasureRow(int row);            // true if it is taller or lower than thought
  void Place(int row, double pos, bool end = false);  // scrolls: the row's top edge `pos` below the body's (end: to the end)
  struct Top {
    int row = 0;
    double off = 0;  // how much of the row is above the view
  };
  Top TopNow() const { return {TopRow(), scrollY_ - RowY(TopRow())}; }
  void Keep(const Top& t);  // scrolls to where that is after the rows' heights changed

  double MaxScrollY() const { return std::max(0.0, ContentH() - BodyH()); }
  double MaxScrollX() const { return wrap_ ? 0.0 : std::max(0.0, (double)maxLineW_ + charW_ * 4 - TextW()); }
  int VisibleRows() const { return std::max(1, (int)(BodyH() / lineH_)); }  // lines that fit
  int TopRow() const;
  int EndRow() const;  // the row after the last one in view (at its first line)
  void SetScrollY(double y);
  void ScrollToY(double y);
  void ScrollToX(double x);
  void Reveal(int row0, int row1);
  // text
  const std::string_view* LineOf(const Row& r, int side, int* lineIdx = nullptr, int* whichSide = nullptr) const;
  LineLayout* Layout(int side, int line);
  const Intra& IntraFor(int l, int r);
  bool HitTest(float x, float y, int& side, Pos& p, bool clampSide = false);
  int ColAt(int row, int side, float x, float y);  // y: from the row's top edge
  // Where a column stands in its line, and the other way round (x from the text's left edge, y from the row's top).
  void PointOfCol(LineLayout* ll, int col, float& x, float& y) const;
  int ColOfPoint(LineLayout* ll, float x, float y, bool* inside = nullptr, bool* trailing = nullptr) const;
  // The place in b, a line that differs from a in white space only, that corresponds to col in a (UTF-16).
  static int MapSpaceCol(const wstring& a, const wstring& b, int col);
  // The rectangles columns [a, b) take: one, or one per line they go across.
  void Rects(LineLayout* ll, int a, int b, const std::function<void(float x0, float x1, float y)>& f) const;
  void SelRange(Pos& a, Pos& b) const;
  bool HasSelection() const { return anchor_.row != caret_.row || anchor_.col != caret_.col; }
  int RowLen(int row, int side) const;
  int RightLineForRow(int row) const;
  int RowForLine(int side, int line) const;
  void SelectWord(int row, int side, int col);
  void SetCurHunkFromRow(int row);
  void Land();
  // language navigation (diffnav.cpp)
  struct At {                    // a point of the text
    int row = -1, col16 = 0;     // -1: none
    int side = 0;                // display column (inline: 0)
    int ver = 0, line = 0;       // the version (0 old, 1 new) and its line
    int a = 0, b = 0;            // the name there (a == b: none)
    bool member = false;         // it follows "." or "->"
    bool SameName(const At& o) const { return row == o.row && side == o.side && a == o.a && b == o.b; }
  };
  uint64_t sideVer_[2] = {};     // a new number whenever a side's text changes
  std::shared_ptr<const sym::DocSymbols> syms_[2];  // the names of a side, once something was looked up by name
  bool ident_[256] = {};         // the lexer styles that are names (EnsurePalette)
  At link_, probed_;             // the name underlined; the one last looked at for that
  At tipAt_;                     // the name whose tip is up or asked for
  float hoverX_ = -1, hoverY_ = -1;
  HoverTip tip_;
  bool Locate(int row, int side, int col, At& at) const;  // false: no text there
  bool AtCaret(At& at) const;
  bool AtPoint(float x, float y, At& at);  // only on a character
  wstring SidePath(int ver) const;
  const Lang* SideLang(int ver) const;
  std::vector<lang::service::DocState> SideDocs(int ver) const;
  uint32_t ByteAt(int ver, int line, int col16) const;
  wstring Word(const At& at) const;
  bool IsName(const At& at) const;  // by its colouring: not a keyword, not in a comment
  bool JumpFrom(const At& at, int what);
  bool JumpByName(const At& at, bool candidates);
  void ReferencesFrom(const At& at);
  void Names(const At& at, DWORD waitMs, std::function<void(std::vector<sym::Location>)> done);
  void HoverMove(float x, float y, unsigned mods);
  void ProbeLink(float x, float y);
  void SetLink(const At& at);
  bool HoverStill() const;
  void AskTip(const At& at);
  void NameTip(const At& at);
  void PutTip(const At& at, int col16, const string& text);
  void HideHover();   // the tip, and what would show one
  void ClearHover() { SetLink({}), probed_ = {}, HideHover(); }
  wstring NavRemote(const wstring& op, const wstring& arg);  // test hooks
  void ShowMenu(int hunk, const At& at);  // hunk: the change under the mouse (its actions are offered), -1 none
  void Changed();
  // painting helpers
  void PaintHeader(Canvas& c);
  void PaintHatch(Canvas& c, float x, float y, float w, float h, double absY);
  void PaintOverview(Canvas& c);
  void PaintHBar(Canvas& c);
  void HBarThumb(float& x, float& w) const;
};
