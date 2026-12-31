// Native Markdown preview: md4c parse -> blocks -> DirectWrite layouts.
// Large documents are parsed on a worker thread; block heights are estimated from their text and only the blocks
// near the viewport are laid out with DirectWrite (an LRU of realised layouts), see Settle().
#pragma once
#include "doc.h"
#include "findbar.h"
#include "pane.h"

struct MdBlock;
struct MdText;
struct MdLayCtx;
struct MdParsed;
struct MdFindCorpus;  // the searched texts of a preview (immutable: shared with a search worker)
struct MdHitSpan;
struct MdZoom;  // the zoom viewer's state (mdzoom.h)
struct MdFindHit {
  int unit;
  uint32_t a, b;  // UTF-16 offsets in the unit's text (a formula: its U+FFFC, b = a + 1)
};

class MarkdownView : public Pane {
 public:
  MarkdownView();
  ~MarkdownView();
  void SetDoc(DocPtr preview);  // preview doc (source weak ref inside)
  void Refresh();               // re-read source text (debounced by caller)
  void Reparse();               // the same text again (what images are shown changed)
  void ScrollToSourceLine(int line);
  struct Spot {  // where the view is, to come back to: the source line at its top, and exactly
    int line = 0;
    double scroll = 0, height = 0;
  };
  Spot GetSpot() const;
  void SetSpot(const Spot& p);
  Doc* Current() const { return doc_.get(); }
  void ApplyZoom(int zoom);
  wstring Remote(const wstring& op, const wstring& arg);  // test hooks (remote `view markdown <op> [arg]`)
  // Markdown -> HTML (mdhtml.h): the selection (else the whole document) as rich text; the document as an HTML page
  wstring CopyRich();
  wstring ExportHtml(const wstring& path = L"");

  // ---- find in the preview, driven by the editor group's find bar (find only): the rendered text of every block is
  // searched (formulas by their TeX, one match each; Mermaid diagrams are skipped), off the UI thread for large
  // documents; every match is highlighted, the current one is scrolled into view. Closing makes it the selection.
  FindBar* findBar = nullptr;  // the group's bar
  std::function<void(int cur, int total, bool capped)> onFindCount;
  std::function<void(const wstring& seed)> onOpenFind;  // opens the group's bar (the context menu, tests)
  void Find(const FindOpts& o, int dir);  // 0: incremental (text / options changed), 1 next, -1 previous
  void FindClose();                       // the bar closed: the current match becomes the selection
  bool FindActive() const { return findOn_; }
  wstring FindSeed() const;  // what the bar opens with: the selection, when it is short and on one line

  // ---- the outline (outline.h) of a previewed document follows the preview: the heading at the top of the view, and
  // a click scrolls the view to a heading
  int TopHeadingLine();             // the source line (0-based) of the heading whose section is at the top, -1 none
  bool ScrollToHeadingLine(int line);  // the heading at that source line to the top (exact, laid out as needed)
  std::function<void()> onFocus;    // the pane got the focus (its group becomes the active one)

  // ---- zoom viewer (放大查看, mdzoom.cpp): a Mermaid diagram or an image of the document over the whole pane, at any
  // scale (diagrams redrawn as vectors, images from their full-resolution pixels); follows the document's changes
  bool ZoomIsOpen() const { return zv_ != nullptr; }
  void ZoomClose();

  // ---- printing (print.h): a hidden view made for a print job lays its whole document out for a column of `width`
  // DIPs at `scale` (in slices: PrintStep until it returns 2), cuts it into pages between lines / table rows (a heading
  // stays with what follows it) and draws a page at a time into any render target (the caller sets the light theme,
  // the clip and the transform; PrintEnd lets go of what was made for that target).
  bool PrintHasSelection() const { return HasSelection(); }
  string PrintSelectionMarkdown() const { return SelectionMarkdown(); }
  void PrintSetup(float width, float scale);
  int PrintStep(uint64_t deadlineMs);  // 0: more to lay out, 1: waiting (parse, images, diagrams), 2: ready
  std::vector<std::pair<double, double>> PrintPages(float pageH);  // [top, bottom) of each page (document DIPs)
  bool PrintPaint(Canvas& c, double top, double bottom);  // false: an image could not be drawn yet (draw it again)
  void PrintEnd(ID2D1RenderTarget* rt) { TargetGone(rt); }

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  bool KeyDown(UINT vk, unsigned mods) override;
  HCURSOR CursorAt(float x, float y) override;
  void FocusChanged(bool focused) override;
  void Timer(UINT_PTR id) override;
  void TargetGone(ID2D1RenderTarget* rt) override;

 private:
  DocPtr doc_;
  std::vector<std::unique_ptr<MdBlock>> blocks_;
  std::shared_ptr<const string> text_;  // the source text the blocks are (being) made from
  double contentH_ = 0;
  float layoutW_ = 0;
  double scroll_ = 0;
  ScrollBar vbar_;
  int zoom_ = 0;
  wstring hoverLink_;
  float Scale() const { return printS_ > 0 ? printS_ : 1.f + zoom_ * 0.08f; }
  float printW_ = 0, printS_ = 0;  // a print job's view: the column width and scale (0: a view on the screen)
  float paintH_ = 0;               // the height being painted (the view's, or a page's)
  bool printMissed_ = false;       // a page drew an image that was not ready
  float LayW() const { return printW_ > 0 ? printW_ : W(); }
  void PaintBlocks(Canvas& c, double scroll, float viewH);
  wstring LinkAt(float x, float y);

  // parsing: small texts on the UI thread, large ones on a worker (the first screen from a quick parse of the start)
  std::shared_ptr<int> alive_;  // (a worker's result is dropped when the view is gone)
  bool parsedAll_ = true;       // false: the parse of the present text got no memory
  uint64_t parseSeq_ = 0;       // a worker's result is dropped unless it is still the latest parse started
  bool parsing_ = false, reparse_ = false, partial_ = false, placed_ = false;
  int pendingLine_ = -1;  // a scroll-sync line beyond the partial parse: applied when the whole text is in
  bool pendingHeading_ = false;  // (pendingLine_ is a heading's: ScrollToHeadingLine)
  int partialLines_ = 0;
  void StartParse();
  void Install(MdParsed& p, bool partial);

  // layout: heights are estimates until a block is measured (laid out with DirectWrite) at the current generation
  std::unique_ptr<MdLayCtx> ctx_;
  uint32_t gen_ = 1;        // bumped when the width, zoom or fonts change: every measurement is stale
  bool small_ = true;       // a small document: every block is measured (as a browser would)
  bool anchorReq_ = false;  // an image changed size: keep the first visible block in place even when small
  int liveCount_ = 0;       // blocks holding DirectWrite layouts
  size_t chars_ = 0;        // text of all blocks (UTF-16 units)
  std::vector<int> mmdBlocks_;  // blocks drawn as Mermaid diagrams
  bool EnsureCtx();             // formats and estimate metrics for the scale and fonts; true when they changed
  void Place();                 // x / y / width of every block (estimated heights for the unmeasured)
  float Estimate(MdBlock& b);
  bool Measure(MdBlock& b);  // lays the block out; true when its height changed
  void Drop(MdBlock& b);     // releases its layouts (the measured geometry stays)
  bool Live(MdBlock& b);     // has layouts at the current geometry (laid out again when they were dropped)
  void Evict();
  // Measures the blocks around the viewport (all of them when small), keeping the anchor block's top (default: the
  // first visible block) where it is on the screen, or the end of the document when scrolled to the end.
  void Settle(MdBlock* anchor = nullptr, double within = 0);
  int FirstBlockAt(double y) const;  // the first block whose bottom is below y (document coordinates)

  // code blocks (fenced code with an info string is coloured like the editor; a copy button on hover)
  void LayoutCodeBlock(MdBlock& b, const MdLayCtx& k);
  void DrawCodeBlock(Canvas& c, MdBlock& b, float y);
  bool CopyButtonRect(const MdBlock& b, float& x, float& y, float& w, float& h);  // view coordinates
  int CodeBlockAt(float x, float y) const;                                        // block index, -1
  void CopyCode(int block);
  int hoverCode_ = -1, copiedCode_ = -1;
  // ---- Mermaid diagrams as images: on hover, "复制图片" and "⋯" (the export menu) left of the copy button
  bool DiagramButtons(const MdBlock& b, D2D1_RECT_F& image, D2D1_RECT_F& more);  // false: not a drawn diagram
  wstring DiagramAction(int block, int action, const wstring& path = L"", float scale = 0);  // mermaid::ExportAction
  void DiagramMenu(int block, float x, float y);  // the export menu at a view point
  int copiedImage_ = -1;
  wstring* menuProbe_ = nullptr;  // tests: menus list their items here instead of opening
  bool ProbeMenu(HMENU m);

  // ---- the zoom viewer (see ZoomIsOpen). markdown.cpp: opening it on a block / an image, following the document;
  // mdzoom.cpp: the viewer (geometry, painting, input)
  std::unique_ptr<MdZoom> zv_;
  int hoverImg_ = -1;   // an image under the mouse (imgRefs_ index): its "放大" button shows
  double outlineScroll_ = -1;  // the scroll position the outline was last told about
  int jumpLine_ = -1;   // ScrollToHeadingLine's heading, while the view stays where it put it (the heading may not
  double jumpScroll_ = -1;  // reach the top near the end of the document)
  bool ZoomBlock(int block);  // a drawn diagram
  bool ZoomImage(int ref);    // a loaded image (imgRefs_ index)
  void ZoomFollow();          // the blocks were replaced: the target followed (its new source drawn), else closed
  void ZoomImageChanged(const wstring& path);
  int ImageAt(float x, float y, D2D1_RECT_F* box = nullptr);  // imgRefs_ index of a drawn image at a view point, -1
  bool ZoomButtonRect(const MdBlock& b, D2D1_RECT_F& r);      // a hovered diagram's "放大" button
  bool ImageZoomButton(int ref, D2D1_RECT_F& r);              // a hovered (scaled-down) image's "放大" button
  bool ZoomNatural(float& w, float& h) const;  // the target's size at 100% (DIPs)
  float ZoomScale() const;
  void ZoomRect(float& x, float& y, float& w, float& h) const;  // where the target is drawn (view DIPs)
  void ZoomClampPan();
  // to scale z, keeping the target point at (cx, cy) where it is; step (wheel, +/-): stops at the fit and at 100%
  void ZoomSet(float z, float cx, float cy, bool step = false);
  void ZoomFit();
  void ZoomKey(int how);  // 1 in, -1 out, 0 fit, 2 actual size
  void ZoomUpdate();      // diagram: the newest build of its source (kept: the last good one meanwhile / on errors)
  void ZoomDecode();      // raster image: its full-resolution pixels on a worker
  struct ZoomBtn {
    int id;
    D2D1_RECT_F r;
  };
  std::vector<ZoomBtn> ZoomButtons();
  int ZoomBtnAt(float x, float y);
  void ZoomPress(int id);
  void ZoomMenu(float x, float y, bool fromButton);
  void ZoomPaint(Canvas& c);
  void ZoomWheel(float n, bool horizontal, unsigned mods);
  void ZoomMouseMove(float x, float y);
  void ZoomMouseDown(float x, float y, int b, bool dbl);
  void ZoomMouseUp();
  bool ZoomKeyDown(UINT vk, unsigned mods);
  HCURSOR ZoomCursor(float x, float y);
  wstring ZoomRemote(const wstring& op, const wstring& arg);

  // images
  int imgListen_ = 0;
  struct ImgRef {
    MdBlock* b;
    MdText* t;
    int i;  // index in t->imgs
  };
  std::vector<ImgRef> imgRefs_;  // every image
  void ImageChanged(const wstring& path);
  void DrawImages(Canvas& c, MdText& t, float x, float y);
  std::vector<wstring> LocalImages() const;

  // selection: character positions in the texts of the document, in reading order
  struct Unit {
    MdBlock* b;
    MdText* t;
    int row, col;  // table cells, else -1
  };
  struct UnitGeo {
    float x;
    double y;            // layout origin (document coordinates)
    double top, bottom;  // the band of the document it answers for (vertical)
    float left, right;   // (table cells: the column; else unbounded)
  };
  UnitGeo Geo(const Unit& u) const;
  struct TextPos {
    int unit = -1;
    uint32_t off = 0;
    bool operator<(const TextPos& o) const { return unit != o.unit ? unit < o.unit : off < o.off; }
    bool operator==(const TextPos& o) const { return unit == o.unit && off == o.off; }
  };
  std::vector<Unit> units_;
  TextPos selA_, selB_;  // anchor, caret
  bool selecting_ = false, dragged_ = false;
  float downX_ = 0, downY_ = 0;
  wstring pendingLink_;  // pressed on a link: followed on release unless the mouse dragged
  uint64_t lastDblMs_ = 0;
  float lastDblX_ = 0, lastDblY_ = 0;
  int UnitAt(double y) const;             // the first unit whose band ends below y (document coordinates)
  TextPos PosAt(float x, float y);        // view coordinates
  bool HasSelection() const { return selA_.unit >= 0 && !(selA_ == selB_); }
  void SelRange(const MdText& t, uint32_t& a, uint32_t& b) const;  // the selected part of t (a == b: none)
  wstring SelectedText() const;
  void SelectWord(TextPos p);
  void SelectAll();
  void ClearSelection();
  void CopySelection();
  void ContextMenu(float x, float y);
  void AutoScroll();
  string SelectionMarkdown() const;  // the Markdown the selection stands for (mdhtml), "" when none

  // links and headings
  int hoverHeading_ = -1;
  int HeadingAt(float x, float y) const;  // a heading whose anchor button is at the point, -1
  void FollowLink(const wstring& href);
  wstring LinkTip(const wstring& href);
  bool ScrollToAnchor(const wstring& frag);
  void ResolveFileLink(const wstring& href, wstring& path, int& line, wstring& frag) const;

  void Copy(const wstring& text);  // to the clipboard (or, in tests, to a test buffer)

  // ---- find in the preview (see Find above)
  bool findOn_ = false, findBusy_ = false, findCapped_ = false, findBad_ = false;
  FindOpts findOpts_;
  std::vector<MdFindHit> hits_;  // in reading order
  int curHit_ = -1;
  int findPending_ = 0;   // next / previous asked while a search was running
  TextPos selAtGo_;       // the caret when the current match was chosen (moved since by a click: next starts there)
  uint64_t findSeq_ = 0;  // the latest search started (a worker's result is dropped unless it is still this one)
  std::shared_ptr<std::atomic<uint64_t>> findLatest_;  // (a worker stops early when another search started)
  std::shared_ptr<const MdFindCorpus> corpus_;        // made when first searched, dropped when the blocks change
  int findMs_ = 0, findWallMs_ = 0;
  uint64_t findT0_ = 0;
  std::shared_ptr<const MdFindCorpus> Corpus();
  void FindStart(TextPos origin, bool scroll, int pending = 0);  // the current match: the first at or after origin
  void FindDone(std::vector<MdFindHit>&& hits, bool capped, bool bad, TextPos origin, bool scroll);
  void FindReset();     // forgets the matches (the blocks or the document changed)
  TextPos FindOrigin();  // where a new query starts: the current match if shown, else a shown selection, else the view top
  bool HitRect(int i, double& top, double& bottom);  // the match's lines (document coordinates; lays its block out)
  bool HitShown(int i);
  void GoToHit(int i, bool scroll);
  void Step(int dir);
  void ReportFind();
  int HitAtOrAfter(TextPos p) const;  // the first match starting at or after p (hits_.size(): none)
  void HitsFor(const MdText& t, MdHitSpan& hs) const;
  wstring FindRemote(const wstring& op, const wstring& arg);
};
