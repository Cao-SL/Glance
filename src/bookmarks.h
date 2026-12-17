// Bookmarks: lines of files marked to come back to, per workspace.
//
// In an open document they are Scintilla markers (kMarker, in the problems' gutter, drawn over a problem icon), so
// they move with the edits; a deleted line's bookmark stays where the line was (Scintilla keeps the markers of a
// removed line on the line that takes its place; two there become one). The store keeps those of the files that are
// not open (and the last known lines of the open ones); it is written to <settings dir>\bookmarks\<hash of the
// folder>.txt (paths and 1-based lines) when bookmarks are added or removed, when a file is closed and with the
// session. A file that changed on disk keeps its bookmarks' line numbers (past its end: its last line); a reload of an
// open file keeps them on the unchanged lines before and after what changed.
// Only saved text files in the editor have bookmarks (not untitled, huge-file, diff or preview tabs).
#pragma once
#include "base.h"

struct Doc;

namespace bookmarks {
constexpr int kMarker = 12;
bool Eligible(const Doc* d);
bool Has(const Doc* d);  // d's text carries bookmarks (its gutter shows them)
void Apply(Doc* d);      // puts the stored bookmarks into d's text (once: when it is first shown)
void Release(Doc* d);    // d is closed: its bookmarks back into the store
// the whole text of d is being replaced (a reload, a backup restored): the bookmarks follow; keepLines: they stay
// on their line numbers (else they follow the unchanged lines before and after the change)
void TextReplacing(Doc* d, std::string_view newText, bool keepLines = false);
void TextReplaced(Doc* d);
void Save();  // the store to disk, if it changed (with the session)

// commands (on the active editor)
void Toggle();
void Go(int dir);  // the next (+1) / previous (-1) bookmark, across the files in path order (wraps)
void ShowList();   // a picker of all bookmarks: Enter jumps, Delete / the × removes
void ClearFile();
void ClearAll();
// test hook "bookmark toggle|next|prev|list|pick <row>|remove <row>|filter <text>|close|clear|clearall|state"
wstring Remote(const wstring& op, const wstring& arg);
}  // namespace bookmarks
