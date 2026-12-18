// Renders and edits a HugeDoc with DirectWrite (one text layout per visible line).
#pragma once
#include "hugedoc.h"
#include "pane.h"

class HugeView : public Pane {
 public:
  std::function<void()> onState;  // caret/selection/dirty changed
  std::function<void()> onFocus;
  ~HugeView() override;  // (leaves the list of views that a document's progress repaints)
  void SetDoc(std::shared_ptr<HugeDoc> d);
  std::shared_ptr<HugeDoc> GetDoc() const { return doc_; }
  void GotoLine(uint64_t line, uint32_t col = 0);  // 0-based
  uint64_t CaretLine() const { return caretLine_; }
  uint32_t CaretCol() const { return caretCol_; }
  uint64_t SelectedLines() const;
  bool HasSelection() const { return caretLine_ != anchorLine_ || caretCol_ != anchorCol_; }
  wstring SelectedText() const;
  void Find(const FindOpts& o, int dir, std::function<void(bool found)> done);
  void SetHighlight(const FindOpts& o) {
    hl_ = o;
    Invalidate();
  }
  void ApplyZoom(int zoom);
  void Copy();
  void Cut();
  void Paste();
  void SelectAll();
  void SetWrap(bool) {}
  void SaveView(uint64_t& top, uint64_t& line, uint32_t& col) const {
    top = top_, line = caretLine_, col = caretCol_;
  }
  // follow mode (logview.h): the caret on the last line (no selection) and that line in view / put there
  bool AtEnd() const;
  void ShowEnd();
  void SetView(uint64_t top, uint64_t line, uint32_t col);  // as SaveView gave it (clamped)
  void Type(const wstring& s) { InsertText(s); }  // (the remote "type" test hook: as typed at the caret)

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void Char(wchar_t ch) override;
  void FocusChanged(bool f) override;
  HCURSOR CursorAt(float x, float y) override;
  void Timer(UINT_PTR id) override;

 private:
  std::shared_ptr<HugeDoc> doc_;
  ComPtr<IDWriteTextFormat> fmt_;
  float fontSize_ = 14, lineH_ = 19, charW_ = 8, gutterW_ = 60;
  uint64_t top_ = 0;
  double left_ = 0;  // horizontal scroll (DIPs)
  uint64_t caretLine_ = 0, anchorLine_ = 0;
  uint32_t caretCol_ = 0, anchorCol_ = 0;
  float wantX_ = -1;
  bool selecting_ = false, caretOn_ = true;
  ScrollBar vbar_;
  FindOpts hl_;
  std::atomic<bool> cancel_{false};
  bool searching_ = false;
  wstring pending_;  // typed text not yet committed (merged undo)

  int VisibleLines() const { return std::max(1, (int)(H() / lineH_)); }
  void EnsureCaretVisible();
  void ScrollTo(uint64_t top);
  bool HitTest(float x, float y, uint64_t& line, uint32_t& col);
  float ColToX(const wstring& text, uint32_t col);
  void MoveCaret(uint64_t line, uint32_t col, bool extend);
  void DeleteSelection();
  void InsertText(const wstring& s);
  void Normalize(uint64_t& l1, uint32_t& c1, uint64_t& l2, uint32_t& c2) const;
  ComPtr<IDWriteTextLayout> Layout(const wstring& text);
  void UpdateGutter();
  void BlinkReset();
};
