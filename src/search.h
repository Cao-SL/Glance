// Find in files: background search over the workspace with a streamed results tree.
#pragma once
#include "findbar.h"
#include "pane.h"

class SearchView : public Pane {
 public:
  SearchView();
  ~SearchView();
  bool CreateView(HWND parent);
  void FocusInput(const wstring& seed = L"");
  void Clear();
  void Start();  // runs the current query
  void SearchWord(const wstring& word);  // whole word, case sensitive (find references)

  struct Match {
    int line = 0;  // 1-based
    int col = 0;   // 0-based UTF-16 offset in the line
    int len = 0;
    wstring preview;  // trimmed line
    int pvStart = 0;  // match offset in preview
  };
  struct FileResult {
    wstring path;
    std::vector<Match> matches;
    bool collapsed = false;
  };

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void Timer(UINT_PTR id) override;
  void FocusChanged(bool f) override { Invalidate(); }

 private:
  std::unique_ptr<TextInput> query_, include_, exclude_;
  FindOpts opts_;
  bool showFilters_ = false;
  std::vector<FileResult> results_;
  struct Row {
    int file, match;  // match -1 = file header
  };
  std::vector<Row> rows_;
  int totalMatches_ = 0, filesSearched_ = 0;
  bool searching_ = false, capped_ = false;
  wstring error_;
  std::shared_ptr<std::atomic<bool>> cancel_;
  int hover_ = -1, sel_ = -1, hoverToggle_ = -1, hoverAction_ = -1;
  float scroll_ = 0;
  ScrollBar vbar_;

  float RowH() const { return 22; }
  float ListTop() const;
  void Flatten();
  int HitRow(float y) const;
  int HitToggle(float x, float y) const;
  int HitAction(float x, float y) const;
  void Open(int row, bool focus);
  void EnsureVisible(int row);
  void Layout();
  void Schedule();
};
