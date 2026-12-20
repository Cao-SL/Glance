// Outline side view (大纲): the structure of the active editor's document as a tree — namespaces, types and their
// members, functions (from the symbol extractor, symbols.h), Markdown headings, JSON / YAML keys. Follows the caret,
// navigates on click / Enter, filters, sorts. The work runs on a timer after the editor changes (on a worker thread for
// large texts), never on every keystroke.
#pragma once
#include "pane.h"

struct Doc;
struct Lang;
class MarkdownView;
struct OutlineTree;  // the symbol tree of a text (outline.cpp)
namespace sym {
struct DocSymbols;
}

// The outline's tree for other views (the editors' breadcrumbs): built exactly as the view builds it, and cached on
// the document (Doc::outline) so the outline view and the breadcrumbs of every group share one computation.
namespace outline {
constexpr size_t kMaxBytes = 4u << 20;      // above: no tree
constexpr size_t kAsyncBytes = 256u << 10;  // above: build it on a worker thread
bool Supported(const Lang* lang);           // code with symbols, Markdown headings, JSON / YAML keys
// Builds the tree of a text (any thread). `cached`: the editor's symbols of this very text, if it has them.
std::shared_ptr<const OutlineTree> Build(const Lang* lang, const string& text,
                                         std::shared_ptr<const sym::DocSymbols> cached = nullptr);
// The tree cached on d when it was built from d's current text (`len`: its length), else null.
std::shared_ptr<const OutlineTree> Cached(const Doc* d, size_t len);
// Caches a tree built from d's text at `version` (also offers its extracted symbols to the editor).
void Store(Doc* d, const std::shared_ptr<const OutlineTree>& t, uint64_t version, const Lang* lang, size_t len);
struct Item {
  wstring name;
  wchar_t glyph = 0;
  D2D1_COLOR_F color{};
  const wchar_t* kind = L"";  // "函数", "类", "标题", ...
  int line = 0, col16 = 0, len16 = 0, endLine = 0;  // 0-based lines, UTF-16 column / length of the name
  int parent = -1;
  bool synthetic = false;  // a group for out-of-line members (A::f) whose type is not defined in the text
};
int Size(const OutlineTree& t);
Item Get(const OutlineTree& t, int node);
// The nodes whose lines hold `line`, outermost first (the deepest one as the outline view follows the caret).
std::vector<int> Chain(const OutlineTree& t, int line);
std::vector<int> Children(const OutlineTree& t, int node);  // node -1: the top level; in text order
}  // namespace outline

class OutlineView : public Pane {
 public:
  OutlineView();
  ~OutlineView();
  bool CreateView(HWND parent);
  // The active editor, its text, language or caret may have changed. Called very often (every caret move): it only
  // schedules the work, and does nothing while the view is hidden.
  void EditorChanged();
  // A Markdown preview scrolled (its paint): when it is the active group's view, the outline highlights the heading at
  // its top. (With a Markdown preview active, the outline shows the previewed document's headings, follows the preview
  // instead of the caret and scrolls the preview on a click.)
  void PreviewScrolled(MarkdownView* v);
  void FocusTree();
  void CollapseAll();
  void SetSort(int mode);  // 0 by position, 1 by name, 2 by kind (remembered)
  void SetFollow(bool on);  // follow the caret (remembered)
  // Test hook (remote command "view outline <op> [arg]"): returns "ok", a result, or "error: ...".
  wstring Remote(const wstring& op, const wstring& arg);

  struct Node;
  using Built = OutlineTree;

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void Char(wchar_t ch) override;
  void FocusChanged(bool f) override { Invalidate(); }
  void Timer(UINT_PTR id) override;
  LRESULT Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) override;

 private:
  std::unique_ptr<TextInput> filter_;
  std::shared_ptr<const Built> tree_;  // what is shown (null: nothing yet)
  wstring status_;                     // empty-state message when the tree has no rows to show
  // what tree_ was computed from
  std::weak_ptr<Doc> doc_;
  bool preview_ = false;  // doc_ is shown by the active group's Markdown preview (it follows that, not the caret)
  uint64_t version_ = 0;
  const void* lang_ = nullptr;
  uint64_t gen_ = 0;      // newest computation (results of older ones are dropped)
  bool computing_ = false;
  double lastMs_ = 0;     // duration of the last computation (test hook)
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

  // view state
  std::vector<int> rows_, depth_;          // visible node indices (flattened) and their depth
  std::unordered_set<wstring> collapsed_;  // node keys of the current document
  std::unordered_map<wstring, std::unordered_set<wstring>> collapsedByDoc_;  // other documents' (by path)
  wstring docKey_;
  std::vector<char> match_, hasMatch_;     // per node, while filtering
  std::vector<std::vector<int>> hl_;       // matched character positions per node
  wstring filterText_;
  int sel_ = -1, hover_ = -1, hoverAction_ = -1, active_ = -1;  // sel_: row; active_: node holding the caret
  bool hoverClear_ = false;
  float scroll_ = 0;
  ScrollBar vbar_;
  int sort_ = 0;
  bool follow_ = true;
  ComPtr<IDWriteTextFormat> wrap_;

  float RowH() const { return 22; }
  float ListTop() const { return 71; }
  void Refresh(bool sync);  // recompute from the active editor (sync: on this thread whatever the size)
  void Install(std::shared_ptr<const Built> b, const wstring& status, const std::shared_ptr<Doc>& d);
  void ApplyFilter();
  void Flatten();
  void FollowCaret(bool reveal);
  int RowOfNode(int node) const;
  int HitRow(float y) const;
  int HitAction(float x, float y) const;
  bool HitChevron(int row, float x) const;
  bool HasKids(int node) const;
  bool Expanded(int node) const;
  void SetExpanded(int node, bool on);
  void Toggle(int row);
  void Select(int row, bool ensure = true);
  void EnsureVisible(int row);
  void ClampScroll();
  void Open(int row, bool focusEditor);
  void ShowMenu();
  wstring StateText();
};
