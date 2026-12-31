// PDF view (DocKind::Pdf): the pages one below the other, drawn by PDFium (pdfdoc.h) on a worker.
// Only what is on the screen is drawn, and then the page after and before it; a page larger than a few million pixels
// is drawn in parts. While a part is not there yet at the size wanted, what there is of it at another size is shown
// stretched. The bitmaps kept are limited (kBudget) and go when the view is hidden, so memory does not grow with the
// number of pages.
// Text is selected with the mouse (double click: a word, three clicks: a line; Shift extends), across pages; Ctrl+C
// copies it, Ctrl+A selects the document. A page without text (a scan) is dragged instead. Ctrl+F searches the document
// from the page shown on, page by page, in the group's find bar. Links open; the ones within the document move the
// view, and Alt+Left comes back. The document's own outline is shown in the outline view.
// A page is what a line is elsewhere: Ctrl+G, the session and the navigation history name pages.
#pragma once
#include "doc.h"
#include "findbar.h"
#include "pane.h"
#include "pdfdoc.h"
#include "pdfspot.h"

struct StatusItem;

class PdfView : public Pane {
 public:
  PdfView();
  ~PdfView();
  void SetDoc(DocPtr d);
  Doc* Current() const { return doc_.get(); }
  void Reload();  // the file changed on disk: read again (the place stays; what is shown stays until it is read)
  bool Ready() const { return file_ != nullptr; }

  pdf::Spot GetSpot() const;
  void SetSpot(const pdf::Spot& s);
  int PageCount() const { return file_ ? (int)file_->pages.size() : 0; }
  int CurrentPage() const;                             // 0-based; the page that fills most of the view
  void GoToPage(int page, float y = -1);               // 0-based; y: points from its top (-1: the top)
  void Zoom(int how);                                  // 1 in, -1 out, 0 the size it opens with
  void ZoomMenu();
  void StatusItems(std::vector<StatusItem>& out);

  // for the outline view: where the view is and where an entry leads, in one order (page, then down the page)
  int OutlinePos() const;
  static int OutlinePos(const pdf::Mark& m, const pdf::File& f);

  bool HasSelection() const { return selA_ != selB_; }
  wstring SelectedText() const;  // what is known of it: "" while a page of it has not been read
  void Copy();
  void SelectAll();

  FindBar* findBar = nullptr;
  void Find(const FindOpts& o, int dir);  // 0 as typed, 1 next, -1 previous
  void FindClose();
  bool FindActive() const { return findOn_; }
  wstring FindSeed() const;

  std::function<void()> onState;  // page, zoom or selection changed, or the file was read
  std::function<void()> onFocus;
  std::function<void(int cur, int total, bool capped)> onFindCount;
  std::function<void(const wstring& seed)> onOpenFind;

  // test hook (view editor pdf.<op>), see the end of pdfview.cpp
  wstring Remote(const wstring& op, const wstring& arg);

 protected:
  void Paint(Canvas& c) override;
  void TargetGone(ID2D1RenderTarget* rt) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void FocusChanged(bool f) override;
  HCURSOR CursorAt(float x, float y) override;
  LRESULT Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) override;
  void Timer(UINT_PTR id) override;

 private:
  struct Pos {  // between two characters
    int page = 0, at = 0;
    auto operator<=>(const Pos&) const = default;
  };
  struct Bits {  // a part of a page that was drawn
    pdf::Tile tile;
    std::vector<uint8_t> px;
    ComPtr<ID2D1Bitmap> bmp;  // px on `rt`
    ID2D1RenderTarget* rt = nullptr;
    uint64_t used = 0;
  };
  struct Hit {
    int page = 0, a = 0, b = 0;
    pdf::Box box;  // (of its first line)
    bool operator<(const Hit& o) const { return page != o.page ? page < o.page : a < o.a; }
  };

  DocPtr doc_;
  std::shared_ptr<pdf::File> file_;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);  // (tasks hold it weakly: the view went away)
  uint64_t gen_ = 0;  // another document or version: what a task brings for an earlier one is dropped
  bool opening_ = false, slow_ = false;
  int retries_ = 0;     // a file that changed could not be read (it is still being written?)
  pdf::OpenError error_ = pdf::OpenError::None;
  wstring why_;
  std::unique_ptr<TextInput> pass_;  // asked for in the view
  bool passWrong_ = false;

  // layout, in DIPs
  pdf::Fit fit_ = pdf::Fit::Auto;
  float zoom_ = 1;                   // Fixed (1: 100%, 96 DIPs an inch)
  float typicalW_ = 0;               // the width the pages are fitted to, points
  float scale_ = 1;                  // DIPs a point
  std::vector<double> top_;          // of each page, and the end
  float contentW_ = 0;
  double scroll_ = 0;
  float hscroll_ = 0;
  pdf::Spot pending_;                // for when the file is read
  bool hasPending_ = false;
  ScrollBar vbar_;
  bool hdrag_ = false;
  float hdragX_ = 0, hdragPos_ = 0;

  std::vector<Bits> bits_;
  uint64_t clock_ = 0;
  bool drawing_ = false;
  pdf::Tile drawingTile_;
  std::vector<pdf::Tile> undrawable_;
  std::shared_ptr<std::atomic<bool>> stop_;
  std::unordered_map<int, std::shared_ptr<const pdf::PageText>> text_;
  std::unordered_set<int> textAsked_;

  Pos selA_, selB_;                  // anchor, caret
  Pos wordA_, wordB_;                // what a double or triple click selected: a drag extends by whole ones
  int grain_ = 0;                    // 0 characters, 1 words, 2 lines
  bool selecting_ = false, panning_ = false;
  float downX_ = 0, downY_ = 0, panH_ = 0;
  double panV_ = 0;
  bool moved_ = false;
  uint64_t lastDbl_ = 0;
  int linkPage_ = -1, linkIdx_ = -1;  // pressed
  wstring tip_;

  FindOpts findOpts_;
  bool findOn_ = false, findBad_ = false, findCapped_ = false, findBusy_ = false;
  uint64_t findSeq_ = 0;
  std::shared_ptr<std::atomic<uint64_t>> findLatest_ = std::make_shared<std::atomic<uint64_t>>(0);
  std::vector<Hit> hits_;            // in order
  int cur_ = -1;
  int findPending_ = 0;              // Enter while the search runs
  Pos findFrom_;
  int findRead_ = 0;                 // pages searched

  void Open(const wstring& password);
  void Opened(std::shared_ptr<pdf::File> f, pdf::OpenError e, const wstring& why, bool again);
  void TakeFile();
  void AskPassword(bool on);
  void PlacePassword();
  void Drop();  // everything that belongs to the file shown

  float ViewW() const { return std::max(1.f, W() - 12); }
  float ScaleFor() const;
  void Relayout(bool keep);  // keep: the place in the document
  void Clamp();
  void ScrollTo(double y);
  void ZoomTo(pdf::Fit fit, float zoom, float cx, float cy);
  float PageW(int p) const { return file_->pages[p].w * scale_; }
  float PageH(int p) const { return file_->pages[p].h * scale_; }
  float PageX(int p) const;           // on the screen
  float PageY(int p) const { return (float)(std::round((top_[p] - scroll_) * dpi / 96) * 96 / dpi); }
  int PageAt(double y) const;         // the page at a place of the document (or the gap above it)
  bool HShown() const { return contentW_ > ViewW() + 0.5f; }
  float HMid() const { return std::max(0.f, (contentW_ - ViewW()) / 2); }  // the pages centred
  void HThumb(float& x, float& w) const;
  void Changed();

  std::vector<pdf::Tile> TilesOf(int page, float from, float to) const;  // of its part between two screen heights
  void Request();
  void Got(const pdf::Tile& t, std::vector<uint8_t>&& px);
  void Trim();
  void NeedText(int page);

  D2D1_RECT_F OnScreen(int page, const pdf::Box& b) const;
  std::vector<pdf::Box> RangeBoxes(const pdf::PageText& t, int a, int b) const;
  bool PosAt(float x, float y, Pos& p) const;  // false: the text there is not known, or there is none
  bool OverText(float x, float y) const;
  const pdf::Link* LinkAt(float x, float y, int* page = nullptr, int* idx = nullptr) const;
  void OpenLink(const pdf::Link& l);
  void Grow(Pos p, Pos& a, Pos& b) const;      // the word or line at p
  void DragTo(float x, float y);
  void Menu();

  void FindStart(bool jump);
  struct FindJob;
  static void FindRun(std::shared_ptr<FindJob> j);
  void FindGot(std::vector<Hit>&& h, int read, bool last, bool capped, bool noText);
  void GoToHit(int i, bool scroll);
  void Report();
};
