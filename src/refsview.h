// The references side view (引用与层次): where a name is used, what calls a function and what it calls, what a type
// derives from and what derives from it. One symbol at a time, shown three ways (Mode); the symbols asked about before
// stay in a short history with what was found.
//
// The entries are places (lang::service::Loc) that outlive edits: when a file changes — in its editor, or on disk by
// another program — its entries move to where their lines are now (lang/place.h). One whose code is gone stays in the
// list, struck out, and says so when it is opened.
#pragma once
#include "lang/service.h"
#include "pane.h"

struct Doc;
namespace lang::service {
class Lines;
}

class RefsView : public Pane {
 public:
  using Loc = lang::service::Loc;
  enum class Mode { Refs, Calls, Types };

  RefsView();
  ~RefsView();
  bool CreateView(HWND parent);

  // ---- filled by the commands (each makes the asked symbol the current one)
  // `from`: the document it was asked in. When the caret there is on the word, a refresh asks from there again.
  void ShowRefs(const wstring& word, std::vector<Loc> refs, bool more, const std::shared_ptr<Doc>& from);
  void Asking(const wstring& word);  // a search for references is under way ("" : it ended)
  // calls or types of what is at the caret of the active editor; dir: 0 incoming / derived, 1 outgoing / bases, -1 as last
  bool ShowHierarchy(Mode mode, int dir);

  void Step(int dir);       // the next (+1) / previous (-1) entry, in the editor
  bool CanStep() const;
  void Refresh();
  void ShowHistory();
  void Clear();             // another folder: nothing of the old one stays
  bool Any() const { return cur_ != nullptr; }
  void FocusList();

  void EditorChanged();     // text, tabs or caret of an editor may have changed (called often; cheap)
  void FilesChanged(const std::vector<wstring>& paths);  // on disk
  // A rename changed these files. `now`: brings a place in one of them to where it is and what it is called now; false
  // when its line is as it was. What was found is asked for again (when the view is next seen).
  void Renamed(const std::vector<wstring>& paths, const std::function<bool(Loc&)>& now);
  // Test hook (remote command "view refs <op> [arg]"): returns "ok", a result, or "error: ...".
  wstring Remote(const wstring& op, const wstring& arg);

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  void MouseLeave() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  void FocusChanged(bool f) override { Invalidate(); }
  void Timer(UINT_PTR id) override;
  LRESULT Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) override;

 private:
  enum class State { None, Busy, Ready };
  struct Entry {
    Loc at;
    bool lost = false;  // its code is not there any more
  };
  struct File {
    wstring path;
    std::vector<Entry> refs;
    bool collapsed = false;
  };
  // A node of a hierarchy: a function or type (service::HierItem), its place and its call sites as entries.
  struct Node {
    lang::service::HierItem item;
    Node* parent = nullptr;
    std::vector<std::unique_ptr<Node>> kids;
    State state = State::None;  // of the kids
    bool open = false;
    bool recursive = false;  // also above itself: not opened again
    bool lost = false;
    size_t site = 0;         // the call site shown last
    lang::service::HierAnswer said;  // what else the answer for the kids said (its items are moved out)
    bool Leaf() const { return item.leaf || recursive; }
  };
  struct Tree {
    State state = State::None;
    bool gone = false;  // the place asked about is not there any more
    bool noMemory = false;
    std::vector<std::unique_ptr<Node>> roots;
  };
  struct Symbol {
    wstring word;
    Loc origin;           // where to ask again
    bool around = false;  // asked at a place rather than a name: the function / type around it will do
    State refs = State::None;
    bool noMemory = false;  // the last answer: there was none
    std::vector<File> files;
    bool more = false;
    // Asked in a comparison: the references in the compared files are places in its texts, not in the files on disk.
    // They are left as they are (never followed) and opened through it.
    std::weak_ptr<Doc> diff;
    wstring sides[2];
    Tree trees[4];        // incoming, outgoing, derived, bases
    bool partial = false; // answered while the folder was still being indexed: asked again when that is done
    bool stale = false;   // a file with entries changed since they were found
    int count = 0;        // references found
  };
  using SymbolPtr = std::shared_ptr<Symbol>;
  struct Row {
    int file = -1, ref = -1;  // Refs: ref -1 = the file
    Node* node = nullptr;     // Calls, Types
    int depth = 0;
    wstring note;             // a line of text under a node (or in place of the roots)
  };

  SymbolPtr cur_;
  std::vector<SymbolPtr> history_;  // the newest first; cur_ among them
  wstring asking_;                  // (Asking)
  Mode mode_ = Mode::Refs;
  int filter_ = 0;                  // 0 all, 1 writes, 2 declarations
  int calls_ = 0, types_ = 0;       // the direction shown: index into trees, less 0 / 2
  uint64_t gen_ = 0;                // of the question under way for the list or a tree
  bool busy_ = false;               // a question of ours is under way
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  double lastMs_ = 0;
  bool indexing_ = false;           // the folder was being indexed when it was asked
  int quiet_ = 0;                   // times in a row the timer has found it done
  uint64_t askedAt_ = 0;

  std::vector<Row> rows_;
  int sel_ = -1, hover_ = -1, hoverAction_ = -1, hoverMode_ = -1, hoverChip_ = -1;
  bool hoverClose_ = false;
  float scroll_ = 0;
  ScrollBar vbar_;
  ComPtr<IDWriteTextFormat> wrap_;
  struct Chip {
    wstring text;
    float x = 0, w = 0;
  };
  std::vector<Chip> chips_;

  // ---- what the entries were last checked against
  std::unordered_map<const Doc*, uint64_t> seen_;  // open documents: their version
  uint64_t docs_ = 0;  // of all of them, at the last EditorChanged
  struct Last {  // where the last entry was shown in an editor
    std::weak_ptr<Doc> doc;
    int line = -1;
  } last_;
  std::optional<Loc> landing_;  // shown in a document that is still loading: checked once it is there
  bool landingFocus_ = false;

  static float RowH() { return 22; }
  static float ListTop() { return 116; }
  int TreeIndex() const { return mode_ == Mode::Calls ? calls_ : 2 + types_; }
  Tree* CurTree() const { return cur_ && mode_ != Mode::Refs ? &cur_->trees[TreeIndex()] : nullptr; }
  void SetCurrent(SymbolPtr s);
  void SetMode(Mode m);
  void SetChip(int i);
  int ChipOn() const { return mode_ == Mode::Refs ? filter_ : mode_ == Mode::Calls ? calls_ : types_; }
  void Stop();  // cancels the question under way
  void Load();  // asks for what the shown part still needs: the references, the roots, the next opened node
  void LoadRefs();
  void Partial();  // after an answer: is the index complete?
  void SetRefs(Symbol& s, std::vector<Loc> refs, bool more);
  static std::unique_ptr<Node> MakeNode(lang::service::HierItem item, Node* parent);
  bool Passes(const Entry& e) const { return filter_ == 0 || (filter_ == 1 ? e.at.write : e.at.isDecl); }
  void Flatten();
  void SelectOrigin();
  void Select(int row, bool ensure = true);
  void EnsureVisible(int row);
  void ClampScroll();
  void Toggle(int row);
  void CollapseAll();
  void Dismiss(int row);
  void Open(int row, bool focus);
  void OpenSite(Node& n, size_t site, bool focus);
  void OpenDecl(Node& n, bool focus);
  bool GoTo(Loc& at, bool& lost, bool focus);
  void Land();
  void SyncDocs();                  // the entries of every open document that changed
  bool SyncDoc(const Doc* d);
  void SyncLines(const wstring& path, const lang::service::Lines& lines);
  bool Has(const wstring& path) const;
  static bool Aside(const Symbol& s, const wstring& path);  // a compared file (Symbol::diff)
  bool GoToAside(const Loc& at, bool focus);
  void EachPlace(Symbol& s, const wstring& path, const std::function<void(Loc&, bool& lost)>& fn);
  void Reroot(const Node& n, Mode mode);
  void RowMenu(int row);
  void RunMenu(int cmd, int row);
  void LayoutChips();
  wstring Summary() const;
  wstring RowTip(int row) const;
  wstring EmptyText() const;
  int HitRow(float y) const;
  int HitAction(float x, float y) const;
  int HitMode(float x, float y) const;
  int HitChip(float x, float y) const;
  bool HitClose(int row, float x) const;
  wstring StateText();
};
