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
  // single-line text prompt (e.g. rename): Enter calls onAccept with the text
  void OpenInput(const wstring& prompt, const wstring& initial, std::function<void(const wstring&)> onAccept);
  void Close(bool refocus = true);
  bool IsOpen() const { return open_; }
  void IndexChanged();  // the files or symbols of the workspace are known now, or others
  void Reposition();
  void AddRecentFile(const wstring& path);
  void AddRecentCommand(const wstring& id);
  wstring Remote(const wstring& arg);  // test hooks: state | rows [n] | enter <text>

 protected:
  void Paint(Canvas& c) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void Wheel(float n, bool h, unsigned mods) override;

 private:
  std::unique_ptr<TextInput> input_;
  bool open_ = false;
  bool custom_ = false;
  bool inputMode_ = false;
  wstring prompt_;
  std::function<void(const wstring&)> onInput_;
  std::vector<PickItem> source_, items_;
  int sel_ = 0, top_ = 0, hover_ = -1;
  std::vector<wstring> recentFiles_, recentCmds_;
  // File names are matched on a worker when the workspace is large. pending_ is the query under way (its results
  // replace the list when they arrive; ListKey keeps keys pressed meanwhile), done_ the one that is listed.
  struct FileQuery;
  std::shared_ptr<FileQuery> pending_, done_;
  std::vector<UINT> pendingKeys_;
  void FilterFiles(const wstring& text, int gotoLine);
  void FilterSymbols(const wstring& text);  // workspace symbols: likewise on a worker when there are many
  void StartQuery(std::shared_ptr<FileQuery> q);
  void ShowSymbols(const FileQuery& q);
  void ShowFiles(std::shared_ptr<FileQuery> q);
  void CancelQuery();
  PickItem FileItem(const wstring& rel, const wstring& full, int gotoLine) const;
  void ListKey(UINT vk);
  void Filter();
  void Accept(int i);
  int VisibleRows() const;
  void EnsureVisible();
  float ListTop() const { return 40; }
};
