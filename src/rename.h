// Rename symbol (F2) by meaning, across files, where a resolver knows the language (lang/service.h).
//
//   F2 -> Look    what the caret is on: which declaration(s), whether it may be renamed at all, how far it reaches
//      -> input   the new name; the prompt says the scope
//      -> Find    every place that has to change, found by the resolver from the declaration, with what it becomes there,
//                 and what is unsure or in the way (rename.cpp: both run on a worker, on one state of the workspace)
//      -> at once when all of it is certain and in the file being edited; else a preview over the search view
//                 (rename_view.cpp), where each place and each file can be left out
//      -> apply   first every file is looked at: is its text still the one the places are from, can it be written? If
//                 one is not, nothing is changed and the preview says which. Then open documents in the editor (one undo
//                 step each), closed files on disk through the writer of replace in files (filereplace, search.h).
//
// Nothing is changed that the resolver did not confirm unless the user ticks it, nothing outside the workspace or in a
// library, and nothing at all when the name's declaration is there.
#pragma once
#include <set>

#include "lang/core/workspace.h"
#include "lang/sema.h"
#include "pane.h"

class EditorGroup;
struct Doc;

namespace renaming {

enum class Mark : uint8_t {
  Sure,    // the resolver says it is this symbol
  Unsure,  // it may be: not resolved, or several things it could be. Not ticked
  Text,    // the same word in a comment or a string. Not ticked, and only listed when asked for
};

struct Place {
  int line = 0, col = 0, len = 0;  // 1-based line, UTF-16
  uint32_t pos = 0, len8 = 0;      // the same in bytes of the UTF-8 text
  wstring text, with;              // what is there (more than the name for { a } and the like), what it becomes
  wstring preview;                 // the line, cut around the place
  int pvStart = 0;                 // the place in it
  Mark mark = Mark::Sure;
  bool decl = false, on = true;
  wstring note;                    // why it is unsure, or what is in the way there
};

struct File {
  wstring path;
  uint64_t hash = 0;     // of the text the places are from (Hash)
  std::vector<Place> places;
  bool collapsed = false;
  wstring blocked;       // why it is not changed (read-only, a library; after applying: what went wrong)
};

struct Plan {
  wstring refuse;        // not empty: cannot be renamed, why
  wstring oldName, newName;
  wstring what;          // "方法 Order.Save"
  bool unknown = false;  // the name could not be resolved: everything is unsure
  std::vector<wstring> warnings;
  std::vector<File> files;
  std::vector<wstring> also;  // other paths of these files, through folder links in the workspace
  wstring moveFrom, moveTo;  // the file named after the type
  bool move = false;
  int texts = 0;         // places in comments and strings
  bool simple = false;   // certain, in the asked file only, nothing to warn about
  int ms = 0;
};

// What F2 was pressed on.
struct Subject {
  wstring refuse;
  bool unknown = false;
  bool local = false;    // cannot be seen outside its function
  bool alias = false;    // a name given by an import, or by an export: only that one is renamed
  bool wide = false;     // other files may use it all the same: an alias that is exported, a parameter given by name
  string name;           // as declared
  wstring what;          // "方法 Order.Save"
  bool family = false;   // a member that may override, implement or be overridden
  bool built = false;    // Java: a parameter Lombok makes a builder's setter from (wide)
  string word;           // what is written at the asked place, when it is not the name (a getter Lombok made from it)
};

// Worker thread. q: the asked position, on or right behind the name.
void Look(const lang::Semantics& sema, const lang::index::IndexWorkspace& ws, const lang::Query& q, Subject& out);
void Find(const lang::Semantics& sema, const lang::index::IndexWorkspace& ws, const lang::Query& q, const string& newName, Plan& out);

// "" or why the language of the file does not take it as a name.
wstring CheckName(const wstring& path, const string& oldName, const string& newName);
uint64_t Hash(std::string_view text);

// UI thread. F2 at a position of the document g shows. preset: this name, without asking (test hook).
void Start(EditorGroup* g, intptr_t pos, const wstring& preset = L"");
wstring Remote(const wstring& op, const wstring& arg);  // test hooks: "view search rename ..."
// F4 / Shift+F4 while the preview is on screen: its next / previous place in the editor. False: no preview there.
bool Step(int dir);

// The preview, a child window over the search view (SearchView::RenamePreview).
class View : public Pane {
 public:
  void Searching(const wstring& what, bool forIndex = false);  // the places are being looked for; or not yet: the index first
  void Show(Plan p);
  bool Writing() const { return writing_; }
  void Closing();                       // the host takes it away: what is under way is dropped
  void Stop();                          // the search is over (something else is shown, or it goes)
  void Next(int dir);
  wstring State() const;
  wstring Do(const wstring& op, const wstring& arg);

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

 private:
  struct Row {
    int file, place;  // place -1: the file
  };
  enum Hit { H_None = 0, H_Refresh, H_Collapse, H_Close, H_Apply, H_Cancel, H_Texts, H_Move, H_Warn, H_Row };
  Plan plan_;
  std::vector<Row> rows_;
  bool searching_ = false, writing_ = false, showTexts_ = false, applied_ = false;
  wstring busy_, status_;
  int total_ = 0;
  std::shared_ptr<std::atomic<int>> done_ = std::make_shared<std::atomic<int>>(0);
  std::shared_ptr<int> life_ = std::make_shared<int>(0);
  int sel_ = -1, hoverRow_ = -1, hover_ = H_None, hoverAt_ = -1;
  uint64_t waitFrom_ = 0;                           // for the index, since (0: no)
  int at_ = H_Row;                                  // what the keyboard is on (Tab)
  bool allWarnings_ = false, moreWarnings_ = false;  // every line of them is shown; some are not
  int warnRest_ = -1;                                // the warning from which on they are only counted
  float scroll_ = 0;
  ScrollBar vbar_;
  // laid out for a width: the lines of the warnings, and where things are
  float layoutW_ = -1, summaryY_ = 0, warnY_ = 0, optY_ = 0, listY_ = 0;
  std::vector<std::pair<int, wstring>> warnLines_;  // the warning it is of, a line of it

  bool Shown(const Place& p) const { return p.mark != Mark::Text || showTexts_; }
  int Picked(const File& f, int* of = nullptr) const;
  int Picked(int* files = nullptr, int* of = nullptr) const;
  void Lay();
  void Flatten();
  int HitAt(float x, float y, int* row) const;
  bool OnCheck(int row, float x) const;
  void Toggle(int row);
  void Open(int row, bool focus);
  void EnsureVisible(int row);
  void Apply();
  void Finish(std::vector<std::pair<int, wstring>> failed, int places, int files, int unsaved);
  void Click(int hit);
  bool Reachable(int hit) const;                    // by the keyboard, now
  int At() const { return HasFocus() && Reachable(at_) ? at_ : HasFocus() ? H_Row : H_None; }
};

// What the preview and the renaming at once share: changes the ticked places of a plan. Returns what was done and what
// was not through `done` (UI thread; at once when no closed file is among them).
struct Outcome {
  int places = 0, files = 0, unsaved = 0;               // changed; open documents left with unsaved changes
  bool held = false;                                    // nothing was changed at all: `failed` cannot be changed now
  bool moved = false;                                   // Plan::move was done
  wstring moveWhy;                                      // it was to be done, and was not
  std::vector<std::pair<int, wstring>> failed;          // file of the plan, why
};
void Carry(std::shared_ptr<Plan> plan, bool texts, std::shared_ptr<std::atomic<int>> progress, std::function<void(Outcome)> done);

}  // namespace renaming
