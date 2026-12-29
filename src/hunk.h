// One change block (hunk) of a git comparison applied on its own: staged into the index, unstaged from it, or
// discarded from the working file. Instead of handing git a textual patch (fragile with CRLF, autocrlf, missing final
// newlines and whitespace settings), the new full content of the changed side is built from the exact bytes of both
// versions: untouched lines keep their bytes, the hunk's lines are copied from the other side (line endings follow
// the target). Every source is re-read and compared with the texts the diff was computed from first; anything that
// changed meanwhile makes the operation refuse instead of writing stale content.
//
// Selected lines (Request::lines) work the same way, with only some lines of one or more change blocks applied:
// staging, a picked added line is taken and a picked removed line is removed, while unpicked added lines are left
// out and unpicked removed lines are kept (git's line-level staging); unstaging and discarding undo exactly the
// picked lines the same way. Rows of a block (a removed line and the added line shown beside it) keep their display
// order: a row with both lines picked is replaced in place, and a run of other rows emits its removed-side lines
// first, then its added-side lines (as the comparison lists a replaced block), so that new lines picked next to the
// old ones stay one block: staging only the new line of a modified line keeps the old line and adds the new one
// after it.
#pragma once
#include "base.h"
#include "textio.h"

namespace linediff {
struct Hunk;
}

namespace hunk {
enum class Op { Stage, Unstage, Discard };

// One row of a change block: a line of the old (left) side and/or of the new (right) side, and which are picked.
struct LineRow {
  int l = -1, r = -1;  // line indexes (-1: none on that side)
  bool selL = false, selR = false;
};
// A change block (left lines [a0, a1) <-> right lines [b0, b1)) with its rows in display order: every line of both
// ranges appears in exactly one row, increasing on each side.
struct Block {
  int a0 = 0, a1 = 0, b0 = 0, b1 = 0;
  std::vector<LineRow> rows;
};

struct Request {
  Op op = Op::Stage;
  wstring path;  // the file (absolute)
  wstring top;   // its repository root
  wstring from;  // the file was renamed: its old path (absolute), which the old (left) side is stored under; else ""
  // The texts the diff was computed from (UTF-8, as the comparison shows them): Stage / Discard: index -> working
  // file; Unstage: HEAD -> index.
  string left, right;
  int a0 = 0, a1 = 0, b0 = 0, b1 = 0;  // left lines [a0, a1) <-> right lines [b0, b1)
  // Not empty: only the picked lines of these blocks (in order, not overlapping) are applied; a0..b1 are unused.
  std::vector<Block> lines;
  // Set: the texts are compared with the raw bytes decoded in this format (as the editor loaded the file) instead
  // of with DecodeText's detection.
  std::optional<TextFormat> fmt;
};

struct Result {
  enum Status { Ok, Stale, Failed } status = Failed;
  wstring message;  // Stale / Failed: what to tell the user
  // Discard: the working file is replaced by `bytes` on the UI thread, provided it still holds `expect` and has no
  // unsaved buffer.
  bool writeFile = false;
  string expect, bytes;
};

// Runs the git commands of the operation; blocking (call it on a worker thread).
Result Apply(const Request& q);

// ---- pure helpers (no I/O) ----
// Lines of raw file bytes, each with its terminator; a UTF-8 BOM is split off.
struct Lines {
  string bom;
  std::vector<std::string_view> v;  // views into the buffer passed to SplitRaw
};
Lines SplitRaw(const string& raw);
// Number of lines the diff view counts for a (decoded) text: a final line break ends the last line.
int LineCount(std::string_view text);
// target lines [t0, t1) replaced by source lines [s0, s1). Inserted lines take the target's line ending (when it uses
// one consistently); a last line without a line break gets one when more lines follow. `conv` (optional) converts the
// text of an inserted line (without its line break) to the target's encoding; returning false fails the splice.
bool Splice(const Lines& target, int t0, int t1, const Lines& source, int s0, int s1, string& out,
            const std::function<bool(std::string_view, string&)>& conv = nullptr);
// The picked lines of `blocks` applied to the target. forward: target = left side (lines picked on the right are
// taken, picked left lines removed: staging); otherwise target = right side (picked right lines removed, picked left
// lines put back: unstaging, discarding). Line endings and conversion as in Splice. False when the blocks do not
// fit the lines (or conv fails).
bool SpliceRows(const Lines& target, const Lines& source, const std::vector<Block>& blocks, bool forward, string& out,
                const std::function<bool(std::string_view, string&)>& conv = nullptr);
// Every line of every row picked (the blocks applied whole).
bool AllPicked(const std::vector<Block>& blocks);
// Lines of a decoded text as the comparison counts them (a final line break ends the last line; "" has none).
std::vector<std::string_view> TextLines(std::string_view text);
// The editor's view of a change: it shows the new version only, a replaced line beside the line it replaced
// (paired in order, like its change markers), extra removed lines after the last new line, a pure deletion at the
// line it is marked on (the line after it, the last line at the end). Picks the rows whose new line lies in lines
// [first, last] (0-based; a removed line goes with its partner, extra removed lines with the block's last new line,
// a pure deletion when its marker line is inside). whole: a block touched at all is picked whole.
std::vector<Block> PickEditorLines(const std::vector<linediff::Hunk>& hunks, int lineCount, int first, int last, bool whole);
}  // namespace hunk

namespace hunk {
wstring SelfTest();  // runs the pure helpers on a table of cases: "ok N" or the failures
}
