// Patches as text: apply a unified diff copied from a chat or a review, copy the repository's changes as one.
#pragma once
#include "base.h"

namespace patch {

// The diff inside `text` (UTF-8), ready for `git apply`: the contents of its ``` fences when it has fenced blocks
// that hold a diff (an answer copied whole from a chat), otherwise the text itself; LF line ends and a final
// newline. A "*** Begin Patch" block (the format OpenAI's models write) is turned into a unified diff against the
// files as they are now. Empty when the text is neither, or, with `err` set, when such a block does not fit the files.
string Extract(const string& text, wstring* err = nullptr);

// Asks, then applies the patch to the workspace (the selected repository, or the open folder when it is not a
// repository). `text` is what the user copied; nothing is changed without the confirmation, when a file of the
// patch has unsaved changes in an editor, or when any part of the patch does not fit.
void Apply(const wstring& text);
void ApplyFromClipboard();

// which: 0 working tree changes, 1 staged changes, 2 both (against the last commit); 0 and 2 include untracked
// files as new files, `skipped` counting those left out (too large, unreadable). Empty when there are none.
string Diff(int which, wstring* err = nullptr, int* skipped = nullptr);
void CopyChanges();  // lets the user choose which, then copies it

}  // namespace patch
