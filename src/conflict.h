// Git merge-conflict blocks in a text: detection and resolution (pure functions, no UI).
//   <<<<<<< ours-label
//   current (ours) lines
//   ||||||| base-label        (optional, diff3 / zdiff3)
//   common ancestor lines
//   =======
//   incoming (theirs) lines
//   >>>>>>> theirs-label
#pragma once
#include "base.h"

namespace conflict {
// One well-formed block. Lines are 0-based (line breaks: \r\n, \n or a lone \r, as in Scintilla);
// positions are byte offsets of line starts in the scanned text.
struct Block {
  int start = 0, base = -1, sep = 0, end = 0;  // lines of <<<<<<<, ||||||| (-1 none), =======, >>>>>>>
  size_t startPos = 0, oursPos = 0, basePos = 0, sepPos = 0, theirsPos = 0, endPos = 0, afterPos = 0;
  // oursPos: start of the line after <<<<<<<; basePos: start of ||||||| (== sepPos without base);
  // theirsPos: start of the line after =======; afterPos: start of the line after >>>>>>> (or the text end)
  bool operator==(const Block& o) const {
    return start == o.start && base == o.base && sep == o.sep && end == o.end && startPos == o.startPos &&
           afterPos == o.afterPos;
  }
};

// True when some line starts with "<<<<<<<" (cheap check before Scan).
bool MayContain(std::string_view text);
// All well-formed blocks in order. Malformed or nested markers are ignored: a block is reset when a new
// <<<<<<< starts before it is complete; stray =======, ||||||| or >>>>>>> lines are ordinary text.
std::vector<Block> Scan(std::string_view text, size_t maxBlocks = 20000);

enum Pick { Current = 0, Incoming = 1, Both = 2 };
// The text replacing [b.startPos, b.afterPos) when the block is resolved with `pick`: the chosen lines
// verbatim, each with its own line break.
std::string_view Ours(std::string_view text, const Block& b);
std::string_view Theirs(std::string_view text, const Block& b);
string Resolution(std::string_view text, const Block& b, Pick pick);
}  // namespace conflict
