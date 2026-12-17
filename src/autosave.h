// Auto-save, as VS Code's files.autoSave: [files] autoSave = off | afterDelay | onFocusChange | onWindowChange,
// autoSaveDelay (ms, 1000).
//   afterDelay      a document is saved autoSaveDelay ms after its last edit (every edit restarts its own timer).
//                   Nothing is changed in the text: no save-time fixes (trailing whitespace, final newline) and no
//                   format on save, so the caret, the text and the undo history stay exactly as typed.
//   onFocusChange   saved when its editor loses the focus or another tab becomes active; every document when the
//                   window is deactivated. The save-time fixes apply (not format on save: only Ctrl+S formats).
//   onWindowChange  every document when the window is deactivated (fixes apply, no format).
// With any mode on, closing a tab, the folder or the window saves instead of asking; what cannot be saved is
// still asked about.
// Only real files are saved: dirty, writable, not untitled / loading / virtual / large-file mode; never Save As.
// Conflicts: a file that changed on disk since it was loaded or saved is never overwritten. The auto-save is
// skipped and the usual question (reload and discard your changes?) decides; keeping the edits holds auto-save off
// that file until it is saved by hand or reloaded. A failed save (read-only, locked, disk full) says so once in
// the status bar and is retried after the next edit; nothing is saved while a dialog is open
// (or, after a delay, while an input method is composing in the document).
// Big documents: after a delay the wait is at least 20 times what the last save of the document took (a 5 MB file
// is not written on every pause in typing), and documents over 32 MB are only saved on focus / window changes.
// Local history: auto-saves of a file are recorded at most once every 30 s (with the latest content; also right
// before another program overwrites it), so typing does not push the older versions out.
#pragma once
#include "doc.h"

struct StatusItem;

namespace autosave {
enum class Mode { Off, AfterDelay, OnFocusChange, OnWindowChange };
Mode GetMode();
void SetMode(Mode m);
const wchar_t* ModeLabel(Mode m);  // "关", "延迟后", ...
int DelayMs();
void PickMode();  // quick pick of the modes
void Toggle();    // off <-> afterDelay (file.toggleAutoSave), said in the status bar

// events (UI thread)
void Edited(Doc* d);          // its text changed: restarts its delay
void FocusLost(Doc* d);       // its editor lost the focus, or another tab became active
void WindowDeactivated();     // WM_ACTIVATEAPP false
void BeforeClose(const std::vector<Doc*>& docs);  // tabs / the folder / the window are closing: save what can be
// EditorGroup::Save wrote d (automatic: by auto-save); `bytes`: what was written, `ms`: how long it took
void Saved(Doc* d, const string& bytes, bool automatic, double ms);
void Failed(Doc* d, const wstring& why);  // an auto-save could not write d (said once; retried after an edit)

// local history of auto-saved files (workbench OnFsChanged)
bool HoldHistory(const wstring& path);  // our own save of path: true = recorded later (coalesced)
void BeforeExternal(const wstring& path);  // another program changed path: the held version is recorded first
void FlushHistory();                    // records what is held (folder / window closing)

void AddStatusItems(std::vector<StatusItem>& items, Doc* active);
// test hook "autosave state|mode <off|afterDelay|onFocusChange|onWindowChange>|delay <ms>|due|flush|window|focus|
// compose 1|0"
wstring Remote(const wstring& arg);
}  // namespace autosave
