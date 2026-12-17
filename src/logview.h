// Log files: follow the end of a file (tail -f), filter its lines into a read-only view, and color its lines.
//
// 跟随文件末尾 (log.toggleFollow; on by itself for .log files, [log] autoFollow, once the caret reaches the end):
//   a worker per followed document polls the file (100 ms while it grows, 250 ms when quiet; also woken by the file
//   watcher) and reads only the bytes appended since the last read, decoded with the document's encoding (a
//   character or a CRLF split by the write boundary is completed by the next read). The text is appended without an
//   undo step and without touching the save point, so nothing asks, auto-saves or marks the tab dirty. At most ~10
//   updates per second. A view whose caret is on the last line with that line in sight keeps following; scrolling up
//   or moving the caret off the last line pauses it (状态栏 "跟随 (已暂停)"), Ctrl+End or scrolling back to the
//   bottom resumes. A file that shrank, was replaced (another file id) or rewritten (its first / last bytes differ)
//   is read again whole, in the background, and following goes on. Only a document without unsaved edits follows:
//   with edits the usual question (reload?) is asked. Large-file mode (HugeDoc) follows too: the file is opened again
//   and only the new lines are indexed. A text document stops following above [log] maxFollowMB (256).
// 筛选行 (log.filterLines, Ctrl+K Ctrl+L): a bar takes the text (区分大小写 / 正则 / 反向); the matching lines go to a
//   read-only tab "app.log (筛选: error)" beside the source, each with its line number in the source. Enter, a double
//   click or a click on the number shows that line in the source. Runs on a worker with progress and cancel; when
//   the source is followed, new matching lines are added as they come.
// Colors (.log files and the filter views; [log] highlight): errors / exceptions red, warnings yellow, debug / trace
//   dimmed, the level token INFO blue, a leading time stamp muted. Only the lines in view are looked at.
#pragma once
#include "doc.h"

class EditorGroup;
struct StatusItem;
struct SCNotification;

namespace logview {
void RegisterCommands();
// Workbench::ReloadIfChanged: d's file differs from what d holds. True when d is followed (the worker reads the new
// bytes; nothing else to do), false: the usual reload / question.
bool DiskChanged(Doc* d);
void AddStatusItems(std::vector<StatusItem>& left, std::vector<StatusItem>& right, Doc* active);
void EditorNotify(EditorGroup* g, SCNotification* n);  // every Scintilla notification of a group (UI thread)
void AddTabMenu(HMENU m, Doc* d);                      // the tab's context menu: ids 70, 71
void TabMenuPick(int id, const DocPtr& d);
void ToggleFollow(const DocPtr& d);
void OpenFilterBar(const DocPtr& d);
void Shutdown();  // the window is closing: the workers stop and are joined
// test hook: "log state|follow 1|0|filter <flags|-> <text>|filterstate|jump <n>|cancel|bar [text]|..." (see .cpp)
wstring Remote(const wstring& arg);
}  // namespace logview
