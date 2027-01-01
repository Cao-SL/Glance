// Editor group: a tab strip plus one Scintilla view (documents switched via SCI_SETDOCPOINTER),
// a huge-file view, a Markdown preview and a find bar.
#pragma once
#include "conflict.h"
#include "doc.h"
#include "hunk.h"
#include "pane.h"
#include "pdfspot.h"
#include "sci.h"

class HugeView;
class MarkdownView;
class FindBar;
class ImageView;
class HexView;
class PdfView;
class DiffView;
class Breadcrumbs;
class StickyScroll;
class CsvView;
namespace imgcmp {
class View;
}
struct Lang;

// Size thresholds
constexpr uint64_t kLexLimit = 8ull << 20;    // above: no lexing (plain)
constexpr uint64_t kHugeLimit = 64ull << 20;  // above: HugeDoc engine

Sci& HelperSci();                    // hidden view used to read/modify documents not shown
string DocText(Doc* d);              // UTF-8 contents of a Text/Diff doc
bool LoadDoc(const DocPtr& d, wstring* err);  // fills sdoc (sync or background) or opens HugeDoc
// The same from the file's bytes read already (a file on a network path, read on a worker; below kHugeLimit)
bool LoadDocBytes(const DocPtr& d, std::shared_ptr<string> data, wstring* err);
DocPtr MakeTextDoc(const wstring& title, const string& utf8, const Lang* lang, bool readOnly);
void ReleaseDoc(Doc* d);
bool Previewable(const Doc* d);      // Markdown or SVG text document

// Problems found in the tasks' output (tasks.h), shown in the text of every open document of the files they
// name: a squiggle under the reported range, an icon in the gutter and the messages on hover. They are placed
// from line / column when applied (a document opened later gets them when it is first shown), then move with
// the edits (Scintilla indicators and markers live in the document, so split views share them) until their
// owner publishes again.
struct Diagnostic {
  int line = 0, col = 0;        // 1-based; col in UTF-16 code units (a tab counts 1), 0: none (the line's text)
  int endLine = 0, endCol = 0;  // end (exclusive) when the tool printed a range, else 0: the token at col
  int sev = 0;                  // 0 error, 1 warning, 2 info
  wstring code, message;
  bool operator==(const Diagnostic&) const = default;
};
namespace diag {
// Replaces all problems of `owner` (a task), by file (full paths). They show while `root` is the open folder;
// `label` names the task in the hover; `since` (FILETIME): when the task started reading the files — a file
// changed on disk after that keeps its marks where the change moved them when it is reloaded (else they are
// placed again from line / column: the task saw that text).
void Publish(const wstring& owner, const wstring& root, const wstring& label, uint64_t since,
             std::unordered_map<wstring, std::vector<Diagnostic>> files);
bool Enabled();            // setting problems.showInEditor (问题: 在编辑器中显示问题)
void SetEnabled(bool on);  // hidden marks keep following the edits
void Show(Doc* d);         // applies what was published since d last got its marks (cheap when nothing was)
// The whole text of d is about to be replaced (reload from disk, reopen with another encoding) / was replaced.
void TextReplacing(Doc* d, std::string_view newText);
void TextReplaced(Doc* d);
// Where a published problem is now in its open document (moved by the edits): false when it is not shown there.
bool Locate(const wstring& path, const wstring& owner, const Diagnostic& p, int& line, int& col);
}  // namespace diag

class EditorGroup : public Pane {
 public:
  bool UiaByLine() const override { return false; }
  EditorGroup();
  ~EditorGroup();
  bool CreateGroup(HWND parent);

  std::vector<DocPtr> tabs;
  int active = -1;
  int previewTab = -1;  // index of the italic "preview" tab, -1 none
  Sci sci;
  std::unique_ptr<HugeView> huge;
  std::unique_ptr<MarkdownView> md;
  std::unique_ptr<FindBar> find;
  std::unique_ptr<ImageView> img;
  std::unique_ptr<HexView> hex;    // DocKind::Hex docs (hexview.h)
  std::unique_ptr<PdfView> pdf;    // DocKind::Pdf docs (pdfview.h)
  std::unique_ptr<DiffView> diff;  // side-by-side / inline diff of DocKind::Diff docs with sideBySide
  std::unique_ptr<Breadcrumbs> crumbs;  // the bar under the tabs (breadcrumbs.h)
  std::unique_ptr<StickyScroll> sticky;  // pinned scope headers at the top of the text (stickyscroll.h)
  std::unique_ptr<CsvView> table;       // CSV / TSV table documents (csvview.h)
  std::unique_ptr<imgcmp::View> imgCmp;  // DocKind::ImageCmp docs (imagecmp.h); null until the first one is shown
  void UpdateCrumbs();  // shown or hidden (the setting): the layout again

  void ShowDoc(const DocPtr& d, bool focus, bool preview = false);
  // Test hook (remote command "view editor <op> [arg]"): returns "ok", a result, or "error: ...".
  wstring Remote(const wstring& op, const wstring& arg);
  // 粘贴为 Markdown (htmlmd.h): the clipboard's HTML as Markdown at the caret, one undo step (plain paste without
  // HTML). Returns "ok …" / "plain" / "error: …".
  wstring PasteMarkdown();
  // side-by-side diff documents (DiffView)
  bool DiffActive() const;     // the current tab is a side-by-side diff shown in the DiffView
  void DiffNav(int dir);       // next (+1) / previous (-1) change
  void DiffToggleInline();     // switch between side by side and inline (remembered)
  void DiffRefresh(Doc* d);    // d's texts were replaced: re-diff now if it is shown here (else when next shown)
  void ActivateTab(int i, bool focus = true);
  void ReplaceTab(int i, const DocPtr& d);  // another document in the tab's place (the one there is let go of)
  bool CloseTab(int i, bool ask = true);
  bool CloseDoc(Doc* d, bool ask = true);
  void CloseOthers(int keep);
  void CloseRight(int from);
  bool CloseAll(bool ask = true);
  void NextTab(int dir);
  void PinPreview();
  int IndexOf(Doc* d) const;
  Doc* Current() const { return active >= 0 && active < (int)tabs.size() ? tabs[active].get() : nullptr; }
  DocPtr CurrentPtr() const { return active >= 0 && active < (int)tabs.size() ? tabs[active] : nullptr; }
  void DocLoaded(Doc* d);      // background load finished
  void DocTitleChanged();  // (the tab, the breadcrumbs)

  // editor operations (act on the current document)
  void FocusEditor();
  bool EditorFocused() const;
  void GotoLine(int line, int col = -1, int len = 0, bool focus = true);  // 1-based; col in UTF-16 units
  int CurrentLine() const;
  int LineCount() const;
  void Find(bool replace);
  void FindNext(int dir);
  bool MdActive() const;  // the current document is shown in the Markdown preview (find acts on it)
  bool PdfActive() const;  // the current document is shown in the PDF view (find acts on it)
  // autoSave (autosave.h): 0 by hand, 1 after a delay (the text is written as it is: no save-time fixes), 2 on a
  // focus / window change or a close (fixes apply). An auto-save never asks: a problem is reported once.
  bool Save(Doc* d, bool saveAs, int autoSave = 0);
  bool SaveNow(Doc* d, bool saveAs, int autoSave);  // (Save, which turns a lack of memory into a failed save)
  void Reload(Doc* d);
  void SetLanguage(const Lang* l);
  void SetEol(int eol);
  void SetIndent(bool spaces, int width);
  void ToggleComment();
  void DuplicateLines(bool down);
  void MoveLines(bool up);
  void DeleteLines();
  void SelectNextOccurrence();
  void SelectAllOccurrences();
  void AddCaret(int dir);
  void Fold(bool fold);
  void FoldAll(bool fold);
  void SetWrap(bool on);
  void ApplyTheme();
  void ExpandSelectionLine();
  wstring WordOrSelection() const;
  void RefreshPreviews(Doc* src);
  void SyncPreview(Doc* src, int line);
  // more editing commands
  void ToggleBlockComment();
  void InsertLine(bool above);
  void JumpToBracket();
  void TrimTrailingWhitespace();
  void JoinLines();
  void TransformCase(int mode);  // 0 upper, 1 lower, 2 title
  void SortLines(bool desc);
  void ShiftLines(bool out);
  void RenameSymbol();
  // uncommitted changes of the current document (against the git index)
  void GoToChange(int dir);  // next (+1) / previous (-1) change, showing the lines it replaced
  void RevertChange();       // puts back the original lines of the change at the caret
  bool OnChange() const;     // the caret is on a changed line
  // Stages the changed lines of the selection (whole: the change at the caret) into the index, computed in the
  // background from the index and the file on disk (refused while the document has unsaved edits: what is staged
  // is the saved file). The picking follows the markers: hunk::PickEditorLines.
  void StageChangeLines(bool whole);
  void RevertChangeLines();  // puts back the index's lines for the changed lines of the selection (one undo step)
  // the changed lines of the selection (or of the caret's line), against the index; hasSel: there is a selection
  std::vector<hunk::Block> ChangePicks(bool whole, bool* hasSel = nullptr) const;
  wstring GitRemote(const wstring& op, const wstring& arg);  // test hook ops git.*
  bool SelectionLines(int& first, int& last) const;  // 1-based; false when nothing is selected
  wstring SelectedText() const;
  void TriggerSuggest(bool manual);
  void SigTrigger(bool manual);  // shows the signature of the call around the caret (the parameter hint)
  void RefreshGitBase(Doc* d);  // re-read the index version of d (change markers)
  // Actions that compare with the index version (editor_git.cpp). It is read again after every change of the repository:
  // an action asked for meanwhile waits for it and then runs where it was asked for, unless the document changed.
  enum class GitAct { None, StageLines, StageChange, RevertLines, RevertChange, NextChange, PrevChange };
  bool GitBaseReady(GitAct a);   // false: `a` waits, or the reason why there is no such version was said
  void GitBaseArrived(Doc* d);   // the reading for d ended: runs what waited for it
  void RunGitAct(GitAct a);
  void UpdateChangeMarkers();
  void ClearChangePeek();
  sptr_t peekLine_ = -1;  // caret line of the change whose original lines are shown

  // full-file blame (blame.h): the document shown in the Scintilla view, and the margin width for it
  Doc* Attached() const { return attached_; }
  void UpdateBlameMargin();
  int BlameHovered() const { return blameHover_; }  // first line of the entry under the mouse, -1 none
  int blameClicked_ = -1;  // test hook: line of the blame entry the last WM_LBUTTONDOWN opened, -1 none

  // git merge conflicts (<<<<<<< / ||||||| / ======= / >>>>>>>) in the current text document
  int ConflictCount() const;         // well-formed conflict blocks (0 when none, or not an editable text doc)
  int ConflictIndexAtCaret() const;  // 0-based index of the conflict containing the caret line, -1 none
  bool ConflictNav(int dir);         // caret to the next (+1) / previous (-1) conflict (wraps); false if none
  // Resolves the conflict at the caret (all: every conflict of the file) keeping the current (0), incoming (1)
  // or both (2: current then incoming) lines. One undo step. False (with a notification) when nothing was done.
  bool ConflictAccept(int which, bool all);
  bool ConflictCompare();  // side-by-side comparison of the two sides of the conflict at the caret

  // code intelligence (current document)
  bool GoToDefinition();             // at the caret; false when nothing was found
  sptr_t CaretPos() const { return sci(SCI_GETCURRENTPOS); }
  void GoToTypeDefinition();  // at the caret: the declaration of the type of the thing there
  void GoToImplementation();  // at the caret: what implements or overrides it
  // test hook: "at" shows the hover tip of the name at the caret as if the mouse rested there; "" = the tip shown last
  wstring TestTip(const wstring& arg);
  wstring TestSuggest();  // test hook: whether the completion list is up, and the list shown last ("members ..." / "words ...")
  wstring WordAtCaret() const;       // identifier under the caret
  // for text that is not in the editor (the diff view): opens the file an import on this line names (col: in bytes)
  static bool OpenImport(const string& L, int col, const Lang* lang, const wstring& path);
  // hover tips as text: a resolver's answer; what is known by name (locs: not empty) of the word at byte `ws` of a
  // text whose lines `lineOf` gives ("" when that is the definition itself)
  static string TipText(string text, string doc);
  static string NameTipText(const std::vector<sym::Location>& locs, int ws, const std::function<string(int)>& lineOf);
  void RefreshSemantic();            // re-color the visible range soon
  const sym::DocSymbols* Symbols();  // symbols of the current text document (nullptr if unsupported)

  struct Cursor {
    bool valid = false;
    int64_t line = 0, col = 0, sel = 0, selLines = 0, carets = 1;
  };
  Cursor GetCursor() const;

  // problems in the text (diag::): looks of this view (theme, DPI, zoom, shown or hidden) and the gutter's width
  void SetupDiagStyles();
  void UpdateDiagMargin();
  void DiffRepaint();   // what its header offers changed
  void NotesChanged();  // the review notes (notes.h): the markers and the comparison show them
  bool NoteDwell(int x, int y);

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  LRESULT Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) override;
  void Timer(UINT_PTR id) override;
  void FocusChanged(bool f) override;

 private:
  // saves to / reloads from a network path (netio.h): the I/O on a worker
  struct NetSave;
  bool SaveNet(Doc* d, std::shared_ptr<NetSave> s);
  static bool NetSaveDone(const std::shared_ptr<NetSave>& s);
  void ReloadWith(Doc* d, uint64_t t, const string& data);  // the text read from disk at time stamp t into d
  // problems in the text: the hover (a call tip, like the definition tip) and the gutter
  uint64_t diagIcon_ = 0;  // look (size, theme, gutter color) of the gutter icons defined in this view, 0 none
  wstring diagTip_;                      // what the last problem tip said (test hook)
  bool DiagDwell(int x, int y);          // the mouse rests on a squiggle or a gutter icon: shows the line's problems
  wstring DiagHoverText(sptr_t line) const;  // "error C2065: … · 任务 build" per problem of the line, "" none
  void ShowDiagTip(sptr_t line, sptr_t pos);
  void DiagGutterClick(sptr_t line);     // caret to the line's first problem, with its messages
  bool DiagRange(sptr_t line, sptr_t& a, sptr_t& b) const;  // squiggle of the line's first problem
  wstring DiagRemote(const wstring& op, const wstring& arg);  // test hook ops diag*

  struct ViewState {
    sptr_t first = 0, anchor = 0, caret = 0, xoff = 0;
    uint64_t hugeTop = 0, hugeLine = 0;
    uint32_t hugeCol = 0;
    pdf::Spot pdfSpot;
    uint64_t hexTop = 0, hexCaret = 0, hexAnchor = 0;
    int gotoLine = 0, gotoCol = -1, gotoLen = 0;  // pending GotoLine while loading
    bool valid = false;
  };
  std::unordered_map<Doc*, ViewState> states_;
  Doc* attached_ = nullptr;
  struct TabRect {
    float x, w;
  };
  std::vector<TabRect> tabRects_;
  float tabScroll_ = 0;
  int hoverTab_ = -1;
  bool hoverClose_ = false;
  int hoverAction_ = -1;
  int dragTab_ = -1;
  float dragStartX_ = 0;
  bool dragMoved_ = false;
  int marginDigits_ = 0;
  bool wrap_ = false;
  bool identStyles_[256] = {};
  sptr_t linkStart_ = -1, linkEnd_ = -1;  // Ctrl+hover link range
  sptr_t dwellPos_ = -1;                  // where the mouse rests (hover tips that arrive later)
  string lastTip_;                        // the hover tip shown last (test hook)
  string lastSuggest_;                    // the completion list shown last (test hook)

  struct {
    GitAct act = GitAct::None;
    std::weak_ptr<Doc> doc;
    uint64_t version = 0;
    sptr_t anchor = 0, caret = 0;
    bool told = false;  // 正在读取… is shown
  } gitWait_;
  // merge conflicts (see ConflictCount)
  std::vector<conflict::Block> conflicts_;  // of attached_, as of the last scan
  int conflictHover_ = -1;                  // inline action under the mouse: block * 8 + action, -1 none
  bool conflictScanDue_ = false;            // text changed since the last scan (TIMER_CONFLICT pending)
  void ScanConflicts();                     // re-detects and re-decorates now
  void SetupConflictStyles();               // marker / indicator / annotation looks of this view (theme)
  void UpdateConflictActions();             // full or compact inline actions for the current view width
  bool ConflictResolve(int idx, int which, bool notify);  // idx -1: all; scans first
  int ConflictActionAt(int x, int y, int* block) const;   // inline action under a client point, -1 none
  bool ConflictActionRect(int block, int action, RECT& r) const;
  bool ConflictClick(int x, int y);  // left click on an inline action: performs it (true when it hit one)
  wstring ConflictRemote(const wstring& op, const wstring& arg);  // test hook ops conflict.*
  bool conflictClicked_ = false;     // test hook: the last WM_LBUTTONDOWN hit an inline action

  // blame margin under the mouse: first line of the hovered entry (-1 none); its tooltip is shown after a pause
  int blameHover_ = -1;
  bool blameTip_ = false;  // the shared tooltip shows our entry
  void BlameHover(int x, int y, bool buttons);
  void BlameHideTip();

  const sym::DocSymbols* EnsureSyms(Doc* d);
  void UpdateSemantic();
  // colouring by meaning and the parameter hint (editor_lang.cpp)
  struct LangUi;
  std::shared_ptr<LangUi> lu_;
  bool asking_ = false, askHeld_ = false;
  LangUi& Lu();
  void LangGone();  // another document, or none
  void ApplySemantic(sptr_t from, const string& text, const std::vector<unsigned char>& styles,
                     const std::vector<sym::SemSpan>& spans, sptr_t seenFrom, sptr_t seenTo);
  bool SigOpen() const;
  void SigClose();
  void SigUpdate(bool answered = false);
  bool SigPlaceAt(int& x, int& top, int& bottom, RECT& area) const;
  void SigMoved();  // scrolled, resized, the completion list came or went
  void SigSwitch(int dir);
  bool SigKey(UINT vk, unsigned mods);
  wstring LangRemote(const wstring& op, const wstring& arg);  // test hook ops tones, sig
  bool WordAt(sptr_t pos, sptr_t& ws, sptr_t& we, bool& member) const;
  std::vector<sym::Location> DefinitionsAt(sptr_t pos, sptr_t* ws = nullptr, sptr_t* we = nullptr);
  bool GoToDefinitionAt(sptr_t pos);
  bool GoToDefinitionByName(sptr_t pos, bool candidates);  // the name-based lookup (sym::); candidates: never jumps
  bool JumpAt(sptr_t pos, int what);                       // what: lang::service::Jump
  void SuggestWords(bool manual);                          // completion from the document's words and the index
  void SuggestMembers(sptr_t ws, bool manual);             // completion after "." from the language's resolver
  bool MemberAccessBefore(sptr_t pos);  // "." ends there, or "->" (C, C++) or "::" (C, C++, Java, Rust)
  void ShowNameTip(sptr_t pos);                            // its hover tip
  bool OpenImportAt(sptr_t pos);
  void SetLink(sptr_t a, sptr_t b);
  void ShowDefinitionTip(sptr_t pos);
  void ApplySaveFixes(Sci& s);
  void SelectedLines(sptr_t& l1, sptr_t& l2);
  void ReplaceLines(sptr_t l1, sptr_t l2, const std::vector<string>& lines);
  static LRESULT CALLBACK SciSubclass(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref);

  float TabsH() const { return 35; }
  float CrumbsH() const;  // the breadcrumbs bar under the tabs (0: not shown)
  void Attach(Doc* d);
  void LetGo(Doc* d);
  void ShowNothing();
  void TabsClosed();
  void SaveState();
  void RestoreState(Doc* d);
  void ApplyGoto(int line, int col, int len);
  void LayoutContent();
  void LayoutTabs();
  std::vector<int> Actions() const;
  float ActionsW() const;
  int HitTab(float x, float y, bool* onClose) const;
  int HitAction(float x, float y) const;
  void ShowTabMenu(int i);
  void ShowEditorMenu();
  void OnNotify(void* scn);
  void UpdateMargin(bool force = false);
  void HighlightOccurrences();
  void HighlightFindVisible();
  void UpdateFindCount();
  void UpdateBraces();
  void OnCharAdded(int ch);
  void ConfigureSci();
  void SetupDocOnce(Doc* d);
  void ApplyDocLang(Doc* d);
  void OnFind(int dir);
  void OnReplace(bool all);
  int SearchFlags() const;
};
