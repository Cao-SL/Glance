// The parameter hint (signature help): a small box over the line being typed that shows how the function called there
// is written, with the parameter at the caret in bold, "2/5" with arrows when it has overloads, and a few words of its
// documentation. It never takes the focus; the editor (EditorGroup::Sig*) decides what it shows and when.
#pragma once
#include "pane.h"

class ParamHint : public Pane {
 public:
  static ParamHint& Get();  // the one instance, a child of the main window (created on first use)

  struct View {
    wstring label;
    int from = -1, len = 0;  // the current parameter in it (-1: none)
    int index = 0, count = 1;
    wstring param, paramDoc;  // its name and what is said about it
    wstring doc;              // what the function does
  };
  // x: where the call starts, top: the upper edge of the line with the caret (it stays above that), bottom: its lower
  // edge; all in the main window's client pixels. `area`: what it may cover.
  void Open(const void* owner, View v, int x, int top, int bottom, const RECT& area);
  void MoveTo(int x, int top, int bottom, const RECT& area);
  void Close();
  bool IsOpen(const void* owner = nullptr) const { return owner_ && (!owner || owner_ == owner); }
  std::function<void(int dir)> onSwitch;  // an arrow was clicked
  wstring State() const;                  // test hook

 protected:
  void Paint(Canvas& c) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseLeave() override;
  LRESULT Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) override;

 private:
  const void* owner_ = nullptr;
  View v_;
  int x_ = 0, top_ = 0, bottom_ = 0;
  RECT area_{};
  int arrow_ = 0;  // the arrow under the mouse: -1 up, 1 down
  int lines_ = 0;  // how many blocks of documentation fit (0 to 2)
  ComPtr<IDWriteTextLayout> label_, param_, doc_;
  float lead_ = 0;  // width of the overload switch
  float wdip_ = 0, hdip_ = 0;
  void Build(float maxW);
  void Place();
  int ArrowAt(float x, float y) const;
};
