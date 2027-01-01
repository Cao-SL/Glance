// Workbench chrome: activity bar, status bar, sashes, tooltip helper.
#pragma once
#include "pane.h"

class Sash : public Pane {
 public:
  bool vertical = true;  // vertical bar = drags horizontally
  // colors of the two neighbours (left/top, right/bottom): the sash paints like the seam between them
  const D2D1_COLOR_F* bgA = &g_theme.editorBg;
  const D2D1_COLOR_F* bgB = &g_theme.editorBg;
  bool drawLine = true;
  std::function<void(float delta)> onDrag;  // DIP delta from drag start
  std::function<void()> onStart, onEnd, onDoubleClick;

 protected:
  void Paint(Canvas& c) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override { Invalidate(); }
  HCURSOR CursorAt(float, float) override { return LoadCursor(nullptr, vertical ? IDC_SIZEWE : IDC_SIZENS); }

 private:
  bool drag_ = false;
  POINT start_{};
};

void HideTip();

class ActivityBar : public Pane {
 public:
  bool UiaByLine() const override { return false; }
  const wchar_t* UiaIcon(wchar_t g) const override { return g == 0xEB86 ? L"大纲" : g == 0xEAE1 ? L"比较文件夹" : g == 0xEB36 ? L"引用与层次" : nullptr; }
  int selected = 0;
  bool sidebarVisible = true;
  int scmBadge = 0, reviewBadge = 0;
  bool references = false;     // something was looked up: the item of SideView::References is shown (refsview.h)
  bool folderCompare = false;  // a folder comparison exists: its item (SideView::FolderCompare) is shown (foldercmp.h)
  std::function<void(int)> onSelect;
  std::function<void(float x, float y)> onMenu;  // DIPs, screen-relative handled by owner

 protected:
  void Paint(Canvas& c) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseLeave() override {
    hover_ = -1;
    HideTip();  // (the mouse can leave straight out of the window: nothing else would take the tip down)
    Invalidate();
  }

 private:
  int hover_ = -1;
  int HitItem(float x, float y);
  std::vector<int> Items() const;  // the items shown, from the top
};

struct StatusItem {
  wstring text;
  wchar_t icon = 0;
  wstring tip;
  bool right = false;
  std::function<void()> onClick;
  D2D1_COLOR_F* color = nullptr;  // optional text color override
  float x = 0, w = 0;             // computed
};

class StatusBar : public Pane {
 public:
  std::vector<StatusItem> left, right;
  wstring message;
  int messageLevel = 0;
  uint64_t messageUntil = 0;
  bool noFolder = false;
  void SetMessage(const wstring& m, int level, int ms = 6000);
  bool UiaByLine() const override { return false; }
  const wchar_t* UiaIcon(wchar_t) const override { return L""; }

 protected:
  void Paint(Canvas& c) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseLeave() override {
    hover_ = nullptr;
    HideTip();
    Invalidate();
  }
  void Timer(UINT_PTR id) override;

 private:
  StatusItem* hover_ = nullptr;
  StatusItem* Hit(float x);
};

// Shows a small tooltip window near the cursor (shared, one at a time).
void ShowTip(HWND owner, const wstring& text);
void HideTip();
wstring CurrentTip();  // text of the tooltip that is up, or empty
