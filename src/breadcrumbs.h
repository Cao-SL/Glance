// The breadcrumbs bar of an editor group, between its tabs and its text: the file's path in the workspace, then the
// symbols that hold the caret (the outline's tree: classes and functions, Markdown headings, JSON / YAML keys).
// A click on a folder or the file lists that folder (a sibling file opens, a folder opens its list); a click on a
// symbol lists the symbols beside it (one is jumped to). Narrow: the first segments give way to "…".
// Shown for text, huge-file and image tabs (only the path for the last two), not for diffs or previews.
#pragma once
#include "pane.h"

struct Doc;
struct OutlineTree;
class EditorGroup;

class Breadcrumbs : public Pane {
 public:
  bool UiaByLine() const override { return false; }
  explicit Breadcrumbs(EditorGroup* g) : g_(g) {}
  ~Breadcrumbs();
  static bool Enabled();  // setting [editor] breadcrumbs (default on)
  static void SetEnabled(bool on);
  static constexpr float kHeight = 22;
  bool Wanted() const;  // the bar is shown for the group's current tab
  void DocShown();      // another tab, or the group's layout changed: now
  void CaretMoved();    // soon
  void TextChanged();   // later (the tree is built again)
  // test hook (view editor crumbs | crumbclick <i> | crumbpick <i> <row> | crumbpopup | crumbfilter <t> | crumbclose)
  wstring Remote(const wstring& op, const wstring& arg);

 protected:
  void Paint(Canvas& c) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseLeave() override;
  void Timer(UINT_PTR id) override;

 private:
  enum class Kind { Folder, File, Symbol };
  struct Seg {
    Kind kind;
    wstring text, path;  // path: the folder / the file
    int node = -1;       // Symbol: the tree's node
    wchar_t icon = 0;
    D2D1_COLOR_F color{};
    float x = 0, w = 0;  // laid out (w 0: not shown)
  };
  EditorGroup* g_;
  std::vector<Seg> segs_;
  int first_ = 0;            // the first segment shown (before it: "…")
  float laidW_ = -1;         // the width it was laid out for
  int hover_ = -1;
  wstring pathKey_;          // what the path segments are of
  std::weak_ptr<Doc> treeDoc_;
  std::shared_ptr<const OutlineTree> tree_;
  uint64_t treeVersion_ = 0;
  uint64_t gen_ = 0;         // background builds: only the latest one counts
  bool building_ = false;
  int caretLine_ = -1;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

  void Rebuild(bool buildTree, bool sync);
  void PathSegs(Doc* d, std::vector<Seg>& out);
  void EnsureTree(bool sync);
  void Layout();
  int HitSeg(float x) const;
  void OpenSeg(int i);
  void OpenFolder(const wstring& dir, const wstring& current, float x, int tag);
  int CaretLine() const;
};
