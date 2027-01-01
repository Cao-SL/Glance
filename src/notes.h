// Review notes: remarks on lines of code, written while reading what an assistant changed (in a comparison or in the
// editor), collected per workspace and handed back to it as one Markdown text: pasted into the terminal it runs in
// (never submitted) or copied for a chat.
//
// A note keeps the lines it is about as they were. Line numbers go stale as soon as the assistant works on the file, so
// a note is placed by looking for its lines, nearest first; when they are gone it is still listed, marked 代码已改动.
// side: 1 the current version of the file (a comparison's right side, the editor), 0 the older one (what was removed).
//
// The store is <settings dir>\notes\<hash of the folder>.txt, written at every change and read again when another window
// on the same folder wrote it. UI thread only.
#pragma once
#include "base.h"

struct Doc;

namespace notes {
constexpr int kMarker = 13;  // the Scintilla marker (in the problems' gutter)

struct Note {
  int id = 0;
  wstring path;  // absolute
  int side = 1;
  int line = 0, end = 0;  // 1-based, as last placed
  string code;            // the lines (UTF-8, LF, at most kMaxCode bytes)
  wstring text;
  uint64_t time = 0;  // wall clock ms
  bool sent = false;
};
struct Placed {
  int id, line, end;  // 0-based, inclusive
  bool sent;
};

const std::vector<Note>& All();
uint64_t Stamp();  // changes with every change of the notes
// The notes on `path` whose lines are found in the text. `lines`: without line ends.
std::vector<Placed> Place(const wstring& path, int side, const std::vector<std::string_view>& lines);
wstring Tip(const std::vector<int>& ids);  // for a hover tip
void EditOne(int id);  // asks for its text again (empty: removes it)
// Asks for a note on these lines (0-based, inclusive) of a text; one that is there already is edited.
void AddFor(const wstring& path, int side, const std::vector<std::string_view>& lines, int first, int last);

// The editor: puts the markers of the notes into d (when the notes or the text changed since)
void ApplyMarkers(Doc* d);
void TextReplaced(Doc* d);  // the whole text was replaced (which took the markers)
void Moved(const wstring& from, const wstring& to);  // a file or a folder was renamed or moved here in Glance
bool Has(const Doc* d);
wstring TipAt(Doc* d, int line);   // "" when no note is there
bool EditAt(Doc* d, int line);     // false: none there

// commands
void Add();        // on the selection / the caret's line of the active editor or comparison
void ShowList();   // a picker: Enter jumps, Delete removes; its first rows send and copy
void Send();       // the notes not sent yet, pasted into the terminal
void Copy();       // the same as Markdown on the clipboard
void ClearSent();
void ClearAll();   // asks
int NewCount();    // not sent yet
extern std::function<void()> onChanged;
wstring Remote(const wstring& op, const wstring& arg);  // test hook "note ..."
}  // namespace notes
