// Editor group: a tab strip plus one Scintilla view (documents switched via SCI_SETDOCPOINTER),
// a huge-file view, a Markdown preview and a find bar.
#pragma once
#include "doc.h"
#include "pane.h"
#include "sci.h"

class HugeView;
class MarkdownView;
class FindBar;
class ImageView;
struct Lang;

// Size thresholds
constexpr uint64_t kLexLimit = 8ull << 20;    // above: no lexing (plain)
constexpr uint64_t kHugeLimit = 64ull << 20;  // above: HugeDoc engine

Sci& HelperSci();                    // hidden view used to read/modify documents not shown
string DocText(Doc* d);              // UTF-8 contents of a Text/Diff doc
bool LoadDoc(const DocPtr& d, wstring* err);  // fills sdoc (sync or background) or opens HugeDoc
DocPtr MakeTextDoc(const wstring& title, const string& utf8, const Lang* lang, bool readOnly);
void ReleaseDoc(Doc* d);
bool Previewable(const Doc* d);      // Markdown or SVG text document

class EditorGroup : public Pane {
 public:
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

  void ShowDoc(const DocPtr& d, bool focus, bool preview = false);
  void ActivateTab(int i, bool focus = true);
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
  void DocTitleChanged() { Invalidate(); }

  // editor operations (act on the current document)
  void FocusEditor();
  bool EditorFocused() const;
  void GotoLine(int line, int col = -1, int len = 0, bool focus = true);  // 1-based; col in UTF-16 units
  int CurrentLine() const;
  int LineCount() const;
  void Find(bool replace);
  void FindNext(int dir);
  bool Save(Doc* d, bool saveAs);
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
  void TriggerSuggest(bool manual);
  void RefreshGitBase(Doc* d);  // re-read the index version of d (change markers)
  void UpdateChangeMarkers();

  // code intelligence (current document)
  bool GoToDefinition();             // at the caret; false when nothing was found
  wstring WordAtCaret() const;       // identifier under the caret
  void RefreshSemantic();            // re-color the visible range soon
  const sym::DocSymbols* Symbols();  // symbols of the current text document (nullptr if unsupported)

  struct Cursor {
    bool valid = false;
    int64_t line = 0, col = 0, sel = 0, selLines = 0, carets = 1;
  };
  Cursor GetCursor() const;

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
  struct ViewState {
    sptr_t first = 0, anchor = 0, caret = 0, xoff = 0;
    uint64_t hugeTop = 0, hugeLine = 0;
    uint32_t hugeCol = 0;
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

  const sym::DocSymbols* EnsureSyms(Doc* d);
  void UpdateSemantic();
  bool WordAt(sptr_t pos, sptr_t& ws, sptr_t& we, bool& member) const;
  std::vector<sym::Location> DefinitionsAt(sptr_t pos, sptr_t* ws = nullptr, sptr_t* we = nullptr);
  bool GoToDefinitionAt(sptr_t pos);
  bool OpenImportAt(sptr_t pos);
  void SetLink(sptr_t a, sptr_t b);
  void ShowDefinitionTip(sptr_t pos);
  void ApplySaveFixes(Sci& s);
  void SelectedLines(sptr_t& l1, sptr_t& l2);
  void ReplaceLines(sptr_t l1, sptr_t l2, const std::vector<string>& lines);
  static LRESULT CALLBACK SciSubclass(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref);

  float TabsH() const { return 35; }
  void Attach(Doc* d);
  void SaveState();
  void RestoreState(Doc* d);
  void ApplyGoto(int line, int col, int len);
  void LayoutContent();
  void LayoutTabs();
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
