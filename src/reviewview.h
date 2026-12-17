// Change review side view: the files other programs (command-line tools, scripts) changed since the
// checkpoint, with per-file diff, accept and revert.
#pragma once
#include "pane.h"

class ReviewView : public Pane {
 public:
  void Update();  // review::Entries() changed
  void AcceptAll();
  void RevertAll();

 protected:
  void Paint(Canvas& c) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void FocusChanged(bool f) override { Invalidate(); }

 private:
  int hover_ = -1, sel_ = -1;
  int hoverAction_ = -1;  // row action under the mouse (0 open file, 1 revert, 2 accept)
  int hoverHead_ = -1;    // header action (0 accept all, 1 revert all)
  float scroll_ = 0;
  ScrollBar vbar_;
  ComPtr<IDWriteTextFormat> wrap_;

  float RowH() const { return 22; }
  float ListTop() const { return 61; }
  int HitRow(float y) const;
  int HitAction(float x, float y) const;
  int HitHead(float x, float y) const;
  void ClampScroll();
  void EnsureVisible(int row);
  void OpenDiff(int row);
  void OpenFile(int row);
  void Revert(int row);
  void Accept(int row);
  void ContextMenu(int row);
};
