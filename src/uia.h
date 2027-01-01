// UI Automation for the views Glance draws itself (Pane), for screen readers and tools that drive windows.
//
// There is no second description of every view to keep in step with what it paints: when something asks, the view is
// painted once more into nothing and what it draws is written down (CanvasRec). Text on one line becomes one element
// (a row of a list), or one element each where a line holds separate things (tabs, status bar: Pane::UiaByLine);
// icons that are buttons get their name from a table. The row painted in the selection's color is the selected one.
//
// Costs nothing until something asks: uiautomationcore.dll is loaded then, and nothing is recorded before.
#pragma once
#include "gfx.h"

class Pane;

// What a Canvas draws, while Canvas::rec is set
struct CanvasRec {
  struct Piece {
    wstring text;  // "" for an icon
    wchar_t icon = 0;
    D2D1_RECT_F r{};
  };
  std::vector<Piece> pieces;
  std::vector<D2D1_RECT_F> selected;  // areas filled with a selection color
  std::vector<D2D1_RECT_F> clips;
  void Text(std::wstring_view s, float x, float y, float w, float h);
  void Icon(wchar_t glyph, float cx, float cy);
  void Fill(float x, float y, float w, float h, const D2D1_COLOR_F& c);
  void Clip(float x, float y, float w, float h);
};

namespace uia {
struct Element {
  wstring name;
  D2D1_RECT_F r{};  // DIPs, in the view
  bool button = false, selected = false;
};
std::vector<Element> Snapshot(Pane* p);
// WM_GETOBJECT of a view: true when it was a UI Automation request, answered in `result`
bool GetObject(Pane* p, WPARAM wp, LPARAM lp, LRESULT& result);
void Changed(Pane* p);                // after a key or a focus change: the selected element may be another one
void Handle(Pane* p);                 // the posted part of it
void Say(HWND from, const wstring& text);  // a message that is shown for a while (status bar)
void Gone(Pane* p);                   // the view is destroyed
wstring Dump(Pane* p);                // test hook
constexpr UINT kMessage = WM_APP + 0x3A1;
}  // namespace uia
