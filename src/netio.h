// Files on network paths (a share that is slow or offline: an SMB call can take 20 s and more before it fails).
// The UI thread does not wait for them: opening a file (Workbench::OpenFile), saving one (EditorGroup::Save),
// reloading one and listing a folder of the file tree run on worker threads. Each waits up to 150 ms for its worker
// (RunSoon) so that a share that answers at once behaves exactly like a local disk; past that the tab says
// 正在打开… / the status bar 正在保存…, and the result is applied when it comes (if what it was for is still there).
// This module keeps the registry of what is in flight, the status bar items and the wait before closing.
#pragma once
#include "doc.h"

struct StatusItem;

namespace netio {
// ---- saves in flight (registered once a save was not done within its 150 ms)
// returns the token for SaveEnd. waited: how long the caller already waited for it (shown in the status bar from 150 ms)
uint64_t SaveBegin(const DocPtr& d, const wstring& target, DWORD waited);
struct SaveEnded {
  int again = -1;        // another save was asked for meanwhile: its autoSave level (0 by hand), -1 none
  bool recheck = false;  // the file changed on disk meanwhile (the watcher): to be looked at again now
  bool history = false;  // record the written content in local history (a save before closing)
};
SaveEnded SaveEnd(uint64_t token);
bool Saving(const Doc* d);                  // a write of d is in flight
void SaveAgain(const Doc* d, int autoSave);  // asked to save d while it is written: done after (by hand wins)
void Recheck(const Doc* d);                 // a change on disk seen while d is written
void RecordHistory(const Doc* d);           // lhist::Saved once the write of d has ended well
int Saves();                                // writes in flight (any document, also closed ones)
// A write of ours to `path` ended (written) just now: the watcher's report of it is not another program's change
void Wrote(const wstring& path);
bool WroteRecently(const wstring& path);  // within the last 5 s
// Waits until no write of `docs` (null: no write at all, also of documents closed already) is in flight. The
// window keeps working; after a moment a small dialog says what is being saved and closes by itself when done. False:
// the user stopped waiting (the writes go on in the background).
bool WaitSaves(const std::vector<Doc*>* docs);
bool Waiting();  // inside WaitSaves (closing): a save that ends there asks no question about the disk

// ---- renames in flight (the file tree on a network path: moved on a worker, the documents follow once it is done).
// A save of a file under one waits for it and is then written under the name the file has by then (written at once,
// it would bring the old name back). Meanwhile it counts as a write in flight: Saving, SaveAgain, WaitSaves.
// The file tree's copy / move / delete (local or not, run by the shell on a worker) registers the same way what it
// moves away, deletes or may write over, from its start until the documents have followed it.
void RenameBegin(const wstring& from);
// The rename ended (moved or not), after the documents followed it: the saves that waited are started now.
void RenameEnd(const wstring& from);
// d is under a rename in flight (and not being written already): its save waits for it (true).
bool HoldSave(const DocPtr& d, int autoSave);

// ---- opens in flight (the tab shows 正在打开… until the file was read)
void OpenBegin(const DocPtr& d);
void OpenEnd(const Doc* d);
bool Opening(const Doc* d);
int Opens();

// 150 ms normally; 0 while another operation of the same kind is already late (one share that does not answer must
// not cost 150 ms per file: restoring ten tabs, saving all)
DWORD WaitMs(bool save);

void AddStatusItems(std::vector<StatusItem>& items);

// Test hook (remote "net delay <ms>|state"): worker threads sleep that long before their I/O on a network path,
// a share that is slow but works. Never set outside tests.
void TestDelay(const wstring& path);
wstring Remote(const wstring& arg);
}  // namespace netio
