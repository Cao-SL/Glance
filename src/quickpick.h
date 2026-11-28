// Quick open / command palette / generic picker popup.
#pragma once
#include "pane.h"

struct PickItem {
  wstring label, desc, detail;
  wchar_t icon = 0;
  bool separatorAbove = false;
  std::vector<int> hl;
  int score = 0;
  std::function<void()> accept;
};

class QuickPick : public Pane {
 public:
  QuickPick();
  ~QuickPick();
  bool CreatePick(HWND parent);
  void Open(const wstring& text);  // "" files, ">" commands, ":" go to line
  void OpenList(const wstring& placeholder, std::vector<PickItem> items, int selected = 0);
  void Close(bool refocus = true);
  bool IsOpen() const { return open_; }
  void Reposition();
  void AddRecentFile(const wstring& path);
  void AddRecentCommand(const wstring& id);

 protected:
  void Paint(Canvas& c) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void Wheel(float n, bool h, unsigned mods) override;

 private:
  std::unique_ptr<TextInput> input_;
  bool open_ = false;
  bool custom_ = false;
  std::vector<PickItem> source_, items_;
  int sel_ = 0, top_ = 0, hover_ = -1;
  std::vector<wstring> recentFiles_, recentCmds_;
  void Filter();
  void Accept(int i);
  int VisibleRows() const;
  void EnsureVisible();
  float ListTop() const { return 40; }
};
