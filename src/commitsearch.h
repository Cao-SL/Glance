// Search of a repository's commits (git log over all of the history), shown in the history section of the source
// control view in place of the history: its box and options under the header, the commits found in the list, where they
// are opened as the history's are. Included by scm.cpp and commitsearch.cpp.
#pragma once
#include <mutex>

#include "scm.h"

namespace commitsearch {
struct Query {
  std::vector<wstring> words;  // in the message: all of them
  wstring author, path, code, hash, since, until;
};
// "修复 登录 作者:li 文件:src/*.cpp 代码:retry(" — what the box says. False: `error` says why it cannot be searched for.
// regex: the message is one regular expression instead of words.
bool Parse(const wstring& text, bool regex, Query& q, wstring& error);

// One search, shared by its worker and the view.
struct Run {
  std::atomic<bool> cancel{false};
  std::mutex mu;
  std::vector<string> lines;  // read, not taken by the view yet (mu)
  int code = 0;               // set once it is over
  string err;
  bool timedOut = false;
};
constexpr int kMaxHits = 500;
}  // namespace commitsearch
constexpr UINT_PTR kSearchTimer = 0x5C32;  // of the view, while a search runs

struct ScmView::Search {
  TextInput box;
  bool matchCase = false, regex = false;
  bool setting = false;  // the box's text is being set here, not typed
  // The commits that added or removed a text selected in the editor, instead of what the box says (until it is edited):
  // the text can span lines, and is searched for in its file only, under all the names that had.
  string code;
  wstring codePath;  // relative to the repository, with slashes
  // the history meanwhile
  std::vector<LogCommit> log;
  bool more = false, loaded = false;
  float scroll = 0;
  // the search
  std::shared_ptr<commitsearch::Run> run;  // null: none runs
  enum Status { Idle, Running, Done, Stopped, Failed } status = Idle;
  wstring error;
  bool truncated = false;
  uint64_t started = 0;
  std::unordered_set<wstring> seen;  // the hashes in the list
  RECT at{};                         // where the box was put last (pixels), and whether it is shown
  bool shown = false;
  int hover = -1;
  ~Search() {
    if (run) run->cancel = true;
  }
};
