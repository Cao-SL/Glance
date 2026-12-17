// Line diff (Myers) for the editor's change markers: which lines of the new text were added or modified
// relative to a base text, and where lines were deleted.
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
// maxEdits bounds the work; beyond it the differing middle region is reported as modified.
Result Diff(const std::vector<std::string_view>& base, const std::vector<std::string_view>& cur, int maxEdits = 2000);
std::vector<Hunk> Hunks(const std::vector<std::string_view>& base, const std::vector<std::string_view>& cur, int maxEdits = 2000);
}  // namespace linediff
