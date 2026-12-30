// Find in files: background search over the workspace with a streamed results tree, and replace in files.
#pragma once
#include <regex>

#include "findbar.h"
#include "pane.h"

namespace renaming {
class View;
}

// The writing half of replace in files, for whoever has the places already (rename.h): one file, one atomic write, with
// everything the search view's replace does (every place compared first, encoding / BOM / line ends kept, the content
// before kept in local history).
namespace filereplace {
struct Edit {
  int line = 0, col = 0, len = 0;  // 1-based line, UTF-16
  wstring text, with;              // what has to be there, and what takes its place
};
struct Result {
  wstring error;     // not empty: nothing was written
  int replaced = 0;
};
// Any thread. `same` gets the file's text now (UTF-8, no BOM); false: not the one the places are from, nothing is
// written. Nothing is written either when one of the places is not what it was.
Result Write(const wstring& path, const std::vector<Edit>& edits, const std::function<bool(const string& utf8)>& same);
// Whether Write would do it now: everything it looks at, and that nobody keeps the file from being replaced.
Result Check(const wstring& path, const std::vector<Edit>& edits, const std::function<bool(const string& utf8)>& same);
}  // namespace filereplace

class SearchView : public Pane {
 public:
  SearchView();
  ~SearchView();
  bool CreateView(HWND parent);
  void FocusInput(const wstring& seed = L"");
  void ShowReplace(bool on, bool focus = true);  // shows/hides the replace input (Ctrl+Shift+H style)
  void Clear();
  void Start();  // runs the current query
  void SearchWord(const wstring& word);  // whole word, case sensitive (find references)
  // A multi-file replace is running on a worker thread (UI thread only).
  bool Replacing() const;
  // The preview of a rename (rename.h), over the whole view as long as it is there; made when asked for.
  renaming::View* RenamePreview(bool make = true);
  void CloseRename();
  // Asks a running replace to stop after the file it is writing (never mid-file). The worker still reports back: the
  // files done so far are reflected in the list and Replacing() turns false then.
  void CancelReplace();
  // Test hook (remote command "view search <op> [arg]"): returns "ok", a result, or "error: ...".
  wstring Remote(const wstring& op, const wstring& arg);

  struct Match {
    int line = 0;  // 1-based
    int col = 0;   // 0-based UTF-16 offset in the line
    int len = 0;
    wstring preview;  // trimmed line
    int pvStart = 0;  // match offset in preview
    wstring text;     // the matched text (verified again before replacing)
    std::vector<wstring> groups;  // regex capture groups 1..n ("" when a group did not participate)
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
  std::unique_ptr<TextInput> query_, replace_, include_, exclude_;
  std::unique_ptr<renaming::View> rename_;
  FindOpts opts_;
  bool showFilters_ = false, showReplace_ = false;
  std::vector<FileResult> results_;
  struct Row {
    int file, match;  // match -1 = file header
  };
  std::vector<Row> rows_;
  int totalMatches_ = 0, filesSearched_ = 0;
  int skippedLost_ = 0;   // files there was no memory for
  int skippedLarge_ = 0;  // files over the size limit (kMaxFileSize)
  bool searching_ = false, capped_ = false;
  wstring error_;
  std::shared_ptr<std::atomic<bool>> cancel_;
  int hover_ = -1, sel_ = -1, hoverToggle_ = -1, hoverAction_ = -1, hoverRowAct_ = -1;
  int hoverSum_ = 0;  // over the summary line (1), over the outcome of the last replace (2)
  float scroll_ = 0;
  ScrollBar vbar_;
  // what the current results were searched with: replace re-matches with exactly this
  wstring searchedText_, searchedInclude_, searchedExclude_, searchedRoot_;
  FindOpts searchedOpts_;
  std::shared_ptr<std::wregex> searchedRe_;
  int searchGen_ = 0;  // bumped whenever results_ is cleared: a replace finishing later must not merge into a new list
  std::shared_ptr<int> life_ = std::make_shared<int>(0);  // expires with the view (worker callbacks check it)
  // replace in progress (results_ stay owned by the UI thread; the worker gets a copy)
  bool replacing_ = false, pendingSearch_ = false;
  int replaceTotal_ = 0;
  std::shared_ptr<std::atomic<int>> replaceDone_;
  std::shared_ptr<std::atomic<bool>> replaceCancel_;
  wstring status_, statusTip_;  // outcome of the last replace; in full, on several lines
  bool statusBad_ = false;

  enum class DirtyMode { Ask, Save, Skip };
  enum RowAct { ACT_REPLACE, ACT_DISMISS };

  float RowH() const { return 22; }
  float Off() const { return showReplace_ ? 34.f : 0.f; }  // extra height of the replace row
  float ListTop() const;
  void Flatten();
  void AppendRows(size_t from);  // the rows of results_[from...], behind those there are
  float SummaryTop() const;
  wstring Summary(bool* bad) const;  // the line above the results
  int HitRow(float y) const;
  int HitToggle(float x, float y) const;
  int HitAction(float x, float y) const;
  std::vector<int> RowActs(int row) const;
  int HitRowAct(float x, float y) const;
  bool CanReplace() const { return showReplace_ && !replacing_ && !results_.empty(); }
  void Open(int row, bool focus);
  void EnsureVisible(int row);
  void Layout();
  void Schedule();
  void TabFrom(TextInput* in, bool back);
  wstring Expanded(const Match& m) const;  // the replacement for one match (preview)
  void Dismiss(int row);
  bool InputsChanged() const;  // query, options, filters or folder differ from what the results were searched with
  // The row of a file (match null) or of a match (same line, column and text) in the current results, or -1.
  int FindRow(const wstring& path, const Match* match) const;
  // file < 0: every result; match < 0: every match of the file. Returns "" or why nothing was started.
  wstring Replace(int file, int match, DirtyMode dirty, bool confirm);
  void ReplaceAllInteractive();
};
