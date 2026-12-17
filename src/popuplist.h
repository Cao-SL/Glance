// A small list popup in the pickers' style: a filter box over a list of items with icons, opened under a point
// (the breadcrumbs' dropdowns) or at the top of the window (the bookmarks list). Type to filter, Up / Down /
// PageUp / PageDown / Home / End, Enter picks, Esc closes; a click picks. Items that can be removed (a bookmark)
// show a × button on hover and go with Delete (when the caret is at the end of the filter text).
#pragma once
#include "pane.h"

struct PopupItem {
  wstring label, desc, detail;  // desc: muted, after the label; detail: right-aligned
  wchar_t icon = 0;
  D2D1_COLOR_F iconColor{};
  bool colored = false;  // iconColor set (else the muted text color)
  bool current = false;  // the item the popup was opened from (bold)
  std::function<void()> accept;
  std::function<bool()> remove;  // optional; true: removed (the row goes away)
};

class PopupList : public Pane {
 public:
  static PopupList& Get();  // the one instance, a child of the main window (created on first use)
  // x, y: where its top-left corner goes, in the main window's client pixels (kept inside the window);
  // width in DIPs (0: fits the items). `owner` / `tag` say who opened it (a second click on the same crumb closes).
  void Open(std::vector<PopupItem> items, int selected, const wstring& placeholder, int x, int y, float width,
            const void* owner = nullptr, int tag = 0);
  void Close(bool refocus);
  bool IsOpen() const { return open_; }
  std::function<void()> onClose;  // (set after Open; called once when it closes or another list replaces it)
  bool OpenedBy(const void* owner, int tag = -1) const { return open_ && owner_ == owner && (tag < 0 || tag_ == tag); }
  // test hooks: the rows as shown ("label | desc | detail", the selected one marked "*"), pick / remove row i
  wstring State() const;
  bool AcceptRow(int i);
  bool RemoveRow(int i);
  void SetFilter(const wstring& s);

 protected:
  void Paint(Canvas& c) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseLeave() override;
  void Wheel(float n, bool h, unsigned mods) override;

 private:
  PopupList() = default;
  std::unique_ptr<TextInput> input_;
  bool open_ = false;
  const void* owner_ = nullptr;
  int tag_ = 0;
  float width_ = 0;  // as asked (0: fit)
  int ax_ = 0, ay_ = 0;
  std::vector<PopupItem> source_;
  std::vector<int> rows_;                // source indices shown (filtered)
  std::vector<std::vector<int>> hl_;     // matched label positions per row
  int sel_ = 0, top_ = 0, hover_ = -1;
  bool hoverX_ = false;
  void Filter(int keepSource = -1);
  void Place();
  void Accept(int row);
  bool Remove(int row);
  int VisibleRows() const;
  void EnsureVisible();
  float RowH() const { return 22; }
  float ListTop() const { return 36; }
  float FitWidth() const;
};
