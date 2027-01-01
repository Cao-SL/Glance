// Line diff for the editor's change markers, the comparisons and patches: which lines of the new text were added or
// modified relative to a base text, and where lines were deleted. Runs on the UI thread too: time and memory are
// bounded whatever the texts are (linear memory; a hard region gets a coarser answer, never the whole file).
#pragma once
#include "base.h"

namespace linediff {
enum class Mark : uint8_t { None, Added, Modified };
struct Result {
  std::vector<Mark> lines;     // one entry per line of the new text
  std::vector<int> deletedAt;  // new-text line indexes before which base lines were removed (may equal lines.size())
};
// One hunk of the edit script: base lines [a0, a1) replaced by new lines [b0, b1).
struct Hunk {
  int a0, a1, b0, b1;
};
// Splits on \n; a trailing \r is ignored when comparing.
std::vector<std::string_view> SplitLines(std::string_view text);
// maxEdits bounds only the first, direct search (Myers' shortest script, which keeps all its steps; more than 1000
// counts as 1000, so that every caller gets the same answer for the same texts). Texts further apart than that are
// taken apart at the lines they share: about as accurate, just not certainly the shortest script. Hunks are in order,
// with at least one equal line between two of them, and base with every hunk applied is exactly cur.
Result Diff(const std::vector<std::string_view>& base, const std::vector<std::string_view>& cur, int maxEdits = 2000);
std::vector<Hunk> Hunks(const std::vector<std::string_view>& base, const std::vector<std::string_view>& cur, int maxEdits = 2000);
// The lines as a comparison that ignores white space sees them: none at either end, one space for every run inside.
// Hunks of these are hunks of the lines given (same indexes). `store` keeps what had to be rewritten: it must outlive
// the result and not be touched meanwhile.
std::vector<std::string_view> SqueezeSpace(const std::vector<std::string_view>& lines, string& store);

wstring SelfTest();  // test hook "diff.selftest": "ok N" or the failures
}  // namespace linediff
