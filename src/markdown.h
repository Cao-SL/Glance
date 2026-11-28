// Native Markdown preview: md4c parse -> blocks -> DirectWrite layouts.
#pragma once
#include "doc.h"
#include "pane.h"

struct MdBlock;

class MarkdownView : public Pane {
 public:
  MarkdownView();
  ~MarkdownView();
  void SetDoc(DocPtr preview);  // preview doc (source weak ref inside)
  void Refresh();               // re-read source text (debounced by caller)
  void ScrollToSourceLine(int line);
  Doc* Current() const { return doc_.get(); }
  void ApplyZoom(int zoom);

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  HCURSOR CursorAt(float x, float y) override;

 private:
  DocPtr doc_;
  std::vector<std::unique_ptr<MdBlock>> blocks_;
  string text_;
  float contentH_ = 0, layoutW_ = 0;
  double scroll_ = 0;
  ScrollBar vbar_;
  int zoom_ = 0;
  wstring hoverLink_;
  void Parse();
  void LayoutBlocks();
  float Scale() const { return 1.f + zoom_ * 0.08f; }
  wstring LinkAt(float x, float y);
};
