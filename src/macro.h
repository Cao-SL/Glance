// 键盘宏: records what is done in the text editor and plays it back (one undo step per play).
//  - Recorded: Scintilla's own keyboard commands (SCI_STARTRECORD / SCN_MACRORECORD: caret moves, selection
//    extends, Delete / Backspace, Tab, cut / copy / paste, line commands of its key map, ...) while a key, a
//    character or the IME is being handled by an editor (or its context menu's 剪切 / 复制 / 粘贴 / 全选); typed
//    text (keyboard and IME results, multi-caret typing; played as typing again, so auto-indent and closing
//    brackets behave as they did); Enter as a line break in the document's own line end; an accepted completion;
//    Ctrl+Z / Ctrl+Y; the Markdown helpers' Enter / Tab (lists, table cells); find next / previous (F3, Shift+F3,
//    Enter in the find bar; the search as its text is typed: where it ends up) and replace / replace all with their
//    text and options; the editing commands of
//    Glance listed in macro.cpp (line ops, comments, case, multi-cursor, text tools, Markdown emphasis, ...) and
//    the text tools that ask for a value (插入序号, 按字符对齐) with the value given.
//  - Not recorded: mouse clicks and selections, drag and drop, commands that open a list or ask in a prompt
//    (go to line, rename, ...), commands that leave the editor (other files, panels); a command of Glance that
//    changed the text without being recordable says so in the status bar right away.
//  - Recording goes on across tab switches (what is done in any text editor is recorded) and ends with the same
//    key (Ctrl+Alt+R) or a click on the status bar's "● 正在录制宏".
//  - Playing: into the active text editor (refused, with a message, for read-only, huge and non-text documents);
//    once (Ctrl+Alt+P), N times, or until the end of the file (stops when the caret no longer gets nearer to the
//    end of the text, at the end, when a find fails, or at 10 000 000 runs). Long plays show their progress in
//    the status bar, keep painting and are cancelled with Esc (input is ignored meanwhile); the whole play is one
//    undo step (a macro that itself undoes is played as it was recorded, without the grouping).
//  - Saved macros: in glance-macros.txt next to glance.ini (UTF-8, one action per line, editable by hand).
#pragma once
#include "base.h"

class EditorGroup;
struct StatusItem;

namespace macro {
void RegisterCommands();  // macro.* (宏: in the command palette): Ctrl+Alt+R record / stop, Ctrl+Alt+P play
void AddStatusItems(std::vector<StatusItem>& items);  // "● 正在录制宏" (click stops), a long play's progress
bool Recording();
bool Playing();
void CancelPlay();  // a play stops at its next pause (the window is closing)

// ---- hooks of the editor (editor.cpp)
void EditorNotify(EditorGroup* g, void* scn);  // every Scintilla notification of a group
// Around every message of the Scintilla view (its subclass): key, character, IME and context-menu messages are
// the user's input, which is what gets recorded.
struct InputScope {
  explicit InputScope(UINT msg);
  ~InputScope();
  int kind;
};
// What Glance itself does meanwhile (auto-indent, closing brackets, ...) is not recorded.
struct Quiet {
  Quiet();
  ~Quiet();
};
// A key the editor's own handling took (Markdown lists / table cells): Handled(true) records the key.
struct KeyScope {
  KeyScope(UINT vk, unsigned mods);
  ~KeyScope();
  bool Handled(bool handled);
  UINT vk;
  unsigned mods;
};
// Find (what: 1 next, -1 previous; 0 as the text is typed: the last of a run of them), replace (2) and replace all
// (3) of the find bar.
struct FindScope {
  FindScope(EditorGroup* g, int what);
  ~FindScope();
};

// ---- commands that ask for a value (texttools.cpp): recorded with the value, played by run(value)
void RegisterArgCommand(const wstring& id, std::function<bool(const wstring& arg)> run);
void RecordCmd(const wstring& id, const wstring& arg);

// test hook ("macro <op>"): see macro.cpp
wstring Remote(const wstring& arg);
}  // namespace macro
