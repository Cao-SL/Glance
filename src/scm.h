// Git integration: repository state (status, branch, ahead/behind) and the Source Control side view.
#pragma once
#include "pane.h"

namespace git {
struct Change {
  wstring path;  // absolute
  wstring orig;  // rename source (absolute) or ""
  wchar_t x = L' ', y = L' ';  // porcelain index / worktree status
  bool Staged() const { return x != L' ' && x != L'?' && !Conflict(); }
  bool Unstaged() const { return y != L' ' || x == L'?'; }
  bool Conflict() const {
    return (x == L'U' || y == L'U') || (x == L'A' && y == L'A') || (x == L'D' && y == L'D');
  }
};
struct State {
  bool repo = false;
  wstring top;  // repository root
  wstring branch, upstream;
  bool detached = false;
  int ahead = 0, behind = 0;
  std::vector<Change> changes;
  std::unordered_map<wstring, wchar_t> deco;  // lower-case absolute path (files and ancestor dirs) -> letter
};
std::shared_ptr<const State> Current();
// Re-runs `git status` in the background (coalesced); onChanged fires on the UI thread.
void Refresh(const wstring& root);
extern std::function<void()> onChanged;
wchar_t DecoFor(const wstring& path);  // 'M','A','D','U','R','!','C' (conflict) or 0
D2D1_COLOR_F DecoColor(wchar_t letter);
}  // namespace git

class ScmView : public Pane {
 public:
  ScmView();
  ~ScmView();
  bool CreateView(HWND parent);
  void Update();  // repository state changed
  void FocusInput();
  void Commit();
  void Pull();
  void Push();
  void Fetch();
  void PickBranch();
  void ShowLog();
  void StageAll(bool stage);
  void Discard(const std::vector<const git::Change*>& items);

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;

 private:
  struct Row {
    int kind = 0;  // 0 group header, 1 change
    int group = 0;  // 0 conflicts, 1 staged, 2 changes
    int change = -1;
    int count = 0;
  };
  std::shared_ptr<const git::State> state_;
  std::unique_ptr<TextInput> msg_;
  std::vector<Row> rows_;
  bool collapsed_[3] = {false, false, false};
  int hover_ = -1, hoverAction_ = -1, sel_ = -1;
  float scroll_ = 0;
  ScrollBar vbar_;
  bool busy_ = false;
  int hoverHeader_ = -1;
  float inputH_ = 60;

  float ListTop() const { return 35 + inputH_ + 46; }
  float RowH() const { return 22; }
  void BuildRows();
  int HitRow(float y) const;
  int HitAction(int row, float x) const;
  int HitHeaderAction(float x, float y) const;
  void RowActions(const Row& r, std::vector<wchar_t>& icons) const;
  void DoAction(int row, int action);
  void OpenRow(int row, bool pin);
  void RowMenu(int row);
  void MoreMenu();
  void RunGit(const wstring& args, const wstring& progress, std::function<void(bool)> then = nullptr);
  std::vector<const git::Change*> GroupChanges(int group) const;
};
