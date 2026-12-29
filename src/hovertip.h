// The tip shown over a name the mouse rests on, for text drawn outside Scintilla (the diff view): looks and placement of
// the editor's call tip (above the line, below it where there is no room), long lines wrapped.
#pragma once
#include "pane.h"

class HoverTip : public Pane {
 public:
  ~HoverTip() override { Hide(); }
  // x, y: screen pixels of the left end of the name's line; lineH: its height in pixels; font: size in DIPs
  void ShowAt(HWND owner, const wstring& text, int x, int y, int lineH, float font);
  void Hide();
  const wstring& Text() const { return text_; }  // of the tip that is up, "" when none is
  static HWND Shown();                           // the one that is up (screenshots)

 protected:
  void Paint(Canvas& c) override;
  LRESULT Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) override;

 private:
  wstring text_;
  ComPtr<IDWriteTextLayout> layout_;
};
