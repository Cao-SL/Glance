// Reading the changes of several files in a row: F7 at the last change of a comparison goes on to the next file of the
// list it was opened from (the change review, the Git changes, a branch comparison, a commit, a folder comparison),
// Shift+F7 at the first one back to the last change of the previous file. The first press says so, the second goes.
// Which list, and where in it, is told by the comparison's key (Doc::diffKey), so it works however it was opened.
// UI thread only.
#pragma once
#include "base.h"

struct Doc;

namespace diffseq {
struct Step {
  wstring name;                // what the file is called in the message
  wstring key, path;           // the comparison it opens: its Doc::diffKey, the file
  int index = 0, total = 0;    // 1-based place in the list
  std::function<void()> open;
};
// The comparison is at its end in direction `dir` (+1 / -1). `now`: there is nothing to walk in it, no question first.
// True when that was dealt with (a message, or another file being opened); false: a single comparison, walk around.
bool AtEnd(Doc* d, uint64_t version, int dir, bool now);
// F7 in a tab that is not a side-by-side comparison but was reached this way (an image, a binary file).
bool Reached(const Doc* d);
void GoOn(Doc* d, int dir);
// The file next to d's in its list opens at once.
bool Go(Doc* d, int dir);
// For a comparison shown for the first time or again: where to start: 1 its first change, -1 its last, 0 as usual.
int Landing(const Doc* d);
void Shown(const Doc* d);  // a tab came up: if it is what was gone to, that one did open
void Install();  // the header buttons of a branch comparison (viewed) and of the change review (accept)

// Helper for the lists: the entry of `items` (their lower-case paths, in the order shown) next to `cur`; when `cur` is
// not among them any more (accepted, staged), next to where `less` would have put it. -1: none.
int Near(const std::vector<wstring>& items, const wstring& cur, int dir, const std::function<bool(const wstring&, const wstring&)>& less);
bool ByPath(const wstring& a, const wstring& b);  // the order of a plain list
bool ByTree(const wstring& a, const wstring& b);  // the order of a tree: a folder's subfolders before its files
}  // namespace diffseq
