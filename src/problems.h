// Problems: diagnostics (compiler errors, test failures, tracebacks) recognized in a task's output.
// Pure text processing, no UI: tasks.cpp feeds a task's terminal output through it on a worker thread.
#pragma once
#include "base.h"

namespace problems {
enum Severity : int { Error = 0, Warning = 1, Info = 2 };

struct Problem {
  Severity sev = Error;
  wstring file;     // the resolved absolute path; "" if it was not found (or the message names no file)
  wstring printed;  // the path as printed (or the tool, e.g. "LINK"); "" for none
  int line = 0, col = 0;  // 1-based; 0 = not given
  int endLine = 0, endCol = 0;  // the end of the range when the tool prints one ("(l,c,el,ec)"), else 0
  wstring code;          // "C2065", "TS2304", "E0425", "no-undef", ...
  wstring text;           // the message
  wstring Key() const;    // for deduplication
  wstring Describe() const;  // "error C2065: 'x': undeclared identifier"
};
const wchar_t* SeverityName(Severity s);  // error / warning / info

// Turns a program's terminal output into lines: VT sequences removed, a carriage return starts the line over
// (progress bars), backspace erases. Feed it the raw bytes as they arrive.
class LineSplitter {
 public:
  void Feed(std::string_view data, std::vector<string>& out);
  void Flush(std::vector<string>& out);  // the unterminated last line

 private:
  enum St { Text, Esc, EscInter, Csi, Str, StrEsc } st_ = Text;
  string line_, params_;
  bool cr_ = false;
  void Emit(std::vector<string>& out);
};

// Where printed paths are looked up: absolute, relative to `bases` (the task's directory first), else the single
// file of `index` (paths relative to `root`) ending with it.
struct Context {
  std::vector<wstring> bases;
  std::shared_ptr<const std::vector<wstring>> index;
  wstring root;
};

// Recognizes diagnostics line by line. Feed lines in order (any thread, one at a time), then Finish().
class Parser {
 public:
  explicit Parser(Context ctx, size_t cap = 2000);
  Parser(Parser&& o) noexcept;
  ~Parser();
  void Feed(const string& utf8Line);
  void Finish();
  std::vector<Problem> problems;  // in order of appearance, without duplicates, at most `cap`
  int counts[3] = {};              // errors, warnings, infos, including those past the cap
  size_t dropped = 0;              // past the cap
  size_t lines = 0;

 private:
  struct Impl;
  std::unique_ptr<Impl> d_;
};

// Parses a whole text (the test hook).
Parser ParseText(std::string_view text, Context ctx, size_t cap = 2000);
}  // namespace problems
