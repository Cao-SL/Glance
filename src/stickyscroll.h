// Sticky scroll (粘性滚动): the header lines of the scopes that enclose the top of an editor view (namespace,
// class, function, if / for blocks, Markdown headings…) stay pinned at the top of the view, as in VS Code.
//
// Scopes come from the lexers' fold levels (any language that folds; Markdown: its headings), read live from the
// document, so they follow every edit at once and cost O(depth) per update.
//
// Each pinned line is a small read-only Scintilla view that shares the editor's document (SCI_SETDOCPOINTER) and
// is scrolled to that line: the very same text rendering as the editor (font, zoom, DPI, syntax and semantic
// colours, tabs, indent guides, line number), with no copy of the text to keep in sync. The views live in a
// container that is a child of the editor's Scintilla window: they never take the focus (clicks are handled here,
// the wheel is passed to the editor) and move with it.
#pragma once
#include "sci.h"

class EditorGroup;

class StickyScroll {
 public:
  explicit StickyScroll(EditorGroup* g);
  ~StickyScroll();
  StickyScroll(const StickyScroll&) = delete;
  StickyScroll& operator=(const StickyScroll&) = delete;

  static bool Enabled();            // [editor] stickyScroll (default on)
  static void SetEnabled(bool on);  // saves it and applies it to every editor group
  static int MaxLines();            // [editor] stickyScrollMaxLines (1 – 10, default 5)

  // The editor's view may have changed (scroll, edit, fold, size, document): recomputed when it did (cheap when not).
  void Update(bool force = false);
  void StylesChanged();  // the editor's styles changed (theme, language, zoom): copied again before the next show
  // test hook (view editor sticky | stickytext | stickyclick <i> | stickyhover <i> | stickywheel <delta> |
  // stickyrow <display row> | stickyline <line> | stickybench [step] | stickyinfo)
  wstring Remote(const wstring& op, const wstring& arg);

 private:
  struct Pin {
    sptr_t header = -1;  // the scope's fold header (Markdown: the heading)
    sptr_t line = -1;    // the line shown for it (the line before a lone '{': the declaration)
    bool operator==(const Pin&) const = default;
  };
  struct Key {  // what the pins depend on: recomputed only when it changes
    sptr_t doc = 0, top = -1, firstDoc = -1, lastDoc = -1, lines = 0, endStyled = 0;
    uint64_t version = 0;
    int w = 0, h = 0, lineH = 0, maxPins = 0, mode = 0;
    bool operator==(const Key&) const = default;
  };
  struct Props {  // view properties copied from the editor (checked on every update)
    int margins = 0, widths[8] = {}, types[8] = {}, marginLeft = 0, marginRight = 0, zoom = 0, viewWs = 0,
        wsSize = 1, tabDraw = 0, guides = 0, ascent = 0, descent = 0;
    COLORREF marginBack = 0;
    sptr_t xoff = 0;
    bool operator==(const Props&) const = default;
  };
  struct StyleRec {
    sptr_t fore = 0, back = 0, weight = 0, size = 0, caseForce = 0, charset = 0;
    bool italic = false, underline = false, eol = false, visible = true, hotspot = false;
    string font;
    bool operator==(const StyleRec&) const = default;
  };
  struct IndicRec {
    sptr_t style = 0, fore = 0, alpha = 0, outline = 0, under = 0, hoverStyle = 0, hoverFore = 0, flags = 0,
           stroke = 0;
    bool operator==(const IndicRec&) const = default;
  };

  EditorGroup* g_;
  HWND box_ = nullptr;        // container: child of the editor's Scintilla window
  std::vector<Sci> views_;    // one per pinned line, created on demand
  std::vector<sptr_t> shownLine_;  // line each view is scrolled to
  std::vector<Pin> pins_;     // shown
  std::vector<Pin> next_, chain_, tmp_;  // scratch (kept: no allocation per update)
  std::vector<std::pair<sptr_t, sptr_t>> memo_;  // fold parent of a header, within one computation
  std::vector<std::pair<sptr_t, int>> heads_;    // Markdown headings (line, level), within one computation
  // "} else {" lines (a brace that closes a scope and opens the next one: one fold, header and all, for Lexilla
  // without fold.at.else): per scope, the last one up to a line, kept while the document and its lexing stay
  struct Reopen {
    sptr_t header = -1, upTo = -1, at = -1;  // at: the last such line in (header, upTo], or -1
    uint64_t used = 0;
  };
  std::vector<Reopen> reopen_;
  uint64_t reopenVersion_ = 0, reopenTick_ = 0;
  sptr_t reopenStyled_ = -1, reopenDoc_ = 0;
  Key key_;
  Props props_;
  bool propsApplied_ = false;
  std::vector<StyleRec> styles_;
  std::vector<IndicRec> indics_;
  bool stylesDue_ = true;
  bool skipStyle_[256] = {};  // comment / preprocessor / string styles: a fold header starting with one is no scope
  sptr_t doc_ = 0;            // the document the views show
  int mode_ = 0;              // 0 none, 1 fold levels, 2 Markdown headings
  int lineH_ = 0, shadow_ = 0;
  int hover_ = -1;
  bool tracking_ = false;
  sptr_t caret_ = -1;       // the editor's caret at the last update (a moved caret is kept clear of the pins)
  bool revealing_ = false, typed_ = false;

  int Mode() const;
  void Compute(std::vector<Pin>& out);
  void Chain(sptr_t n);  // chain_: the scopes containing line n, outermost first
  sptr_t FoldParent(sptr_t line, bool header);
  bool Skip(sptr_t header) const;
  sptr_t Shown(sptr_t header) const;
  sptr_t Reopened(sptr_t header, sptr_t below);  // the last "} else {" of a scope before line `below`, or -1
  sptr_t ScanReopen(sptr_t header, sptr_t from, sptr_t stop);
  bool IsReopen(sptr_t line) const;
  bool Blank(sptr_t line) const;
  int HeadingLevel(sptr_t line) const;
  void Apply(const std::vector<Pin>& pins);
  bool ViewsStale() const;  // a view no longer shows its pinned line (the text above it changed)
  void RevealCaret();       // scrolls a caret that went under the pinned lines into view
  void Hide();
  void EnsureBox();
  Sci& View(int i);
  void ReadStyles();
  void ApplyStyles(Sci& v);
  void ApplyProps(Sci& v);
  bool SyncProps();  // reads the editor's view properties: true when they changed
  void SetDoc(sptr_t doc);
  void SetHover(int i);
  void Click(int i);
  void Destroy();
  wstring State() const;
  static LRESULT CALLBACK BoxProc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
  static LRESULT CALLBACK ViewProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref);
  static LRESULT CALLBACK EditorProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref);
  void PaintBox(HDC dc);
};
