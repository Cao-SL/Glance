// Native Markdown preview: md4c parse -> blocks -> DirectWrite layouts.
// Large documents are parsed on a worker thread; block heights are estimated from their text and only the blocks
// near the viewport are laid out with DirectWrite (an LRU of realised layouts), see Settle().
#pragma once
#include "doc.h"
#include "pane.h"

struct MdBlock;
struct MdText;
struct MdLayCtx;
struct MdParsed;

class MarkdownView : public Pane {
 public:
  MarkdownView();
  ~MarkdownView();
  void SetDoc(DocPtr preview);  // preview doc (source weak ref inside)
  void Refresh();               // re-read source text (debounced by caller)
  void ScrollToSourceLine(int line);
  Doc* Current() const { return doc_.get(); }
  void ApplyZoom(int zoom);
  wstring Remote(const wstring& op, const wstring& arg);  // test hooks (remote `view markdown <op> [arg]`)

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
  float Scale() const { return 1.f + zoom_ * 0.08f; }
  wstring LinkAt(float x, float y);

  // parsing: small texts on the UI thread, large ones on a worker (the first screen from a quick parse of the start)
  std::shared_ptr<int> alive_;  // (a worker's result is dropped when the view is gone)
  uint64_t parseSeq_ = 0;       // a worker's result is dropped unless it is still the latest parse started
  bool parsing_ = false, reparse_ = false, partial_ = false, placed_ = false;
  int pendingLine_ = -1;  // a scroll-sync line beyond the partial parse: applied when the whole text is in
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

  // links and headings
  int hoverHeading_ = -1;
  int HeadingAt(float x, float y) const;  // a heading whose anchor button is at the point, -1
  void FollowLink(const wstring& href);
  wstring LinkTip(const wstring& href);
  bool ScrollToAnchor(const wstring& frag);
  void ResolveFileLink(const wstring& href, wstring& path, int& line, wstring& frag) const;

  void Copy(const wstring& text);  // to the clipboard (or, in tests, to a test buffer)
};
