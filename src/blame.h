// Full-file blame beside the text (command git.toggleBlame): the author, date and commit of every line,
// shown in the editor's leftmost margin (a Scintilla text margin).
//
// The margin text lives in the Scintilla document, so every view of a document shows it; each view sizes
// the margin for its own font / DPI (MarginWidth). `git blame --porcelain` runs on a worker thread, on the
// unsaved buffer when there is one (--contents -), and again after edits, reloads and commits / checkouts.
#pragma once
#include "doc.h"
#include "sci.h"

class EditorGroup;

namespace blame {
constexpr int kMargin = 0;        // margin index in the editor views (0: left of the line numbers)
constexpr int kStyleCount = 13;   // extended styles each view allocates for the margin text

struct Commit {
  string hash;                  // full hash; all zeros for lines that are not committed
  bool uncommitted = false;
  wstring author, summary;
  int64_t time = 0;             // author time (unix)
  wstring filename, prevFile;   // the file's path in this commit / in its parent (repo-relative, '/')
  string head, label;           // margin text of a run's first line: hash part (dim) + date and author (UTF-8)
  int age = 0;                  // 0 newest .. 5 oldest (tint of the strip)
};

struct Data {
  std::vector<Commit> commits;
  std::vector<int> lines;       // commit index of each line of the blamed text
  std::vector<string> text, styles;  // margin text / style bytes of each line
  int runs = 0;                 // runs of consecutive lines from the same commit
};

struct State {
  bool on = false;
  int status = 0;               // 1 loading (nothing shown yet), 2 ready, 3 error
  wstring error;
  uint64_t gen = 0;             // bumped per request (and when switched off): older results are dropped
  bool inflight = false, again = false;  // a request is running / another is wanted after it
  ULONGLONG due = 0;            // a refresh is scheduled for this tick (0 none)
  uint64_t version = 0;         // Doc::version the shown data was computed for
  wstring top, rel;             // repository root and the file's path in it
  string headHash;              // HEAD when last blamed: a commit / checkout moves it
  std::shared_ptr<const Data> data;
};

bool On(const Doc* d);
void Toggle(Doc* d);           // the command; notifies when blame cannot be shown for d
void Edited(Doc* d);           // the text changed: re-blame after a pause
void Reloaded(Doc* d);         // re-read from disk, or saved under another name
void RepoChanged();            // git state refreshed: re-blame the documents whose HEAD moved
// Per view, after every theme / language change (SCI_STYLECLEARALL resets the extended styles).
void SetupStyles(Sci& sci);
int MarginWidth(Sci& sci, Doc* d);                    // pixels for this view; 0 when blame is off
int LineAtPoint(Sci& sci, Doc* d, int x, int y);      // document line of a point in the blame margin, -1 none
int EntryAt(Doc* d, int line);                        // first line of the run holding `line`, -1 none
wstring Tooltip(Doc* d, int line);
void Open(Doc* d, int line);                          // click: what that line's commit did to the file
wstring Remote(EditorGroup& g, const wstring& op, const wstring& arg);  // test ops blame.*
}  // namespace blame
