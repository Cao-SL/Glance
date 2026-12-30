// Local history: a timeline of the versions of each text file of the workspace, independent of git. What an
// assistant (or any other program) wrote over a file, and what was saved from the editor, can be compared and
// brought back without having committed — also a version from two edits ago, or a file that was deleted.
//
// When a version is recorded (on a worker thread; the UI never waits for it):
//   - a save from this program (the watcher reports it as our own): the saved content ("保存"), and before it the
//     content the file had when it was opened here, if that was never recorded ("打开时");
//   - a change by another program: the new content ("外部修改", "创建"), and before it the content the file had
//     before the change if that was not recorded yet — as last seen here, or as the change review knew it ("修改前");
//   - a deletion ("删除"; it carries the last known content, so the file can be brought back);
//   - right before this program overwrites a file or the editor's text: discarding changes ("放弃更改前"),
//     reverting a reviewed change ("撤销审阅前"), restoring a version into the editor ("还原前"), replacing in files
//     ("替换前"), copying a file over another in a folder comparison ("覆盖前"; also outside the workspace, see
//     Keep); a deleted file written back is "恢复".
// A change of another program waits a moment before it is recorded, so the window that saved a file labels it.
//
// Storage, next to the settings in history\local\ (the change review keeps its own folders beside it):
//   blobs\<2 hex>\<32 hex>   contents, addressed by their SHA-256: identical content is stored once
//   index\<16 hex>.tsv       one per file: "#glance-local-history 1\t<path>", then a line per version
//                            "<ms>\t<source>\t<blob>\t<added>\t<removed>\t<bytes>" (oldest first)
//   lock, dropped            the lock file below; ids of blobs whose versions were dropped, for the next prune
// Only text files up to [history] maxFileKB (4096) are kept; .git, the usual generated directories and, for
// changes of other programs, files git ignores are left out. Pruned on the worker when a folder is opened and
// after many new versions (or MBs): [history] maxVersions (50) per file, maxDays (30), maxMB (256) in all, oldest
// first. A blob nothing refers to goes then too (one no index ever referred to, e.g. the baseline of a file open
// in some window, after a day).
// Several windows (processes) share the store: every index update takes an exclusive lock file and replaces the
// index file as a whole (unique temp file + rename); blobs are written the same way and checked against their id
// when read. The second window to see the same change finds it recorded and adds nothing.
#pragma once
#include "base.h"

struct Doc;

namespace lhist {
struct Version {
  uint64_t time = 0;  // wall clock, ms
  string src;  // save opened before external create delete restore prerestore prediscard prerevert prereplace precopy
  string blob;        // content id
  int added = 0, removed = 0;  // lines, against the version before it
  uint64_t size = 0;           // bytes
};
const wchar_t* SourceLabel(const string& src);  // "外部修改"

// UI thread
void Open(const wstring& root);  // starts recording for this folder ("" or the setting off: nothing)
void Close();                    // stops; what is queued is still written (in the background)
bool Enabled();                  // setting [history] enabled
void SetEnabled(bool on);        // stores the setting; starts / stops recording for the current folder
void Drain(int timeoutMs);       // waits (bounded) until what is queued is written: before the process exits
// A file changed on disk (the workspace watcher). `top`: its repository ("" none); `own`: a save of ours.
void FileChanged(const wstring& path, const wstring& top, bool own);
void FileOpened(const wstring& path);  // its content now is what a later change or save is compared with
void Saved(const wstring& path);       // saved from the editor just now (when the watcher may not get to report it)

// Any thread. `bytes`: the file's raw content.
void Snapshot(const wstring& path, const string& bytes, const char* src);  // keep this content (before an overwrite)
void SnapshotDisk(const wstring& path, const char* src);                   // the same with the file's content now
// The file's content now, before it is overwritten: also a file outside the workspace (a folder comparison copies
// over files anywhere). False when nothing will be kept: no folder open or history off, not a text file, larger than
// maxFileKB, unreadable or missing, or the store could not be written (within 10 s). Reads the file on the calling
// thread and returns once the version is in the store (not on the history worker). Without memory for it: throws
// std::bad_alloc, so that what was to be kept is not overwritten.
bool Keep(const wstring& path, const char* src);
void Before(const wstring& path, const string& bytes);  // the content a file had before a change (the review's)

// Store queries (any thread; no lock needed: index files are replaced whole)
std::vector<Version> Versions(const wstring& path);  // oldest first
bool LoadBlob(const string& id, string& bytes);       // false: missing or damaged
struct Deleted {
  wstring path;
  Version last;  // the deletion, or (gone while no window watched) the last version: its blob is the content
};
std::vector<Deleted> DeletedUnder(const wstring& dir);  // files with a history that do not exist now, newest first

// UI (localhistory.cpp, on the workbench)
void Install();                       // the diff view's actions on local history comparisons
void ShowTimeline(const wstring& path);  // the versions of a file: Enter compares with the current content
void ShowDeleted(const wstring& dir);    // deleted files under dir that can be brought back
wstring ActivePath();                    // the file the active tab is about ("" none)
// test hook "history state|list <path>|show <path>|pick <n>|compare <n>|comparePrev <n>|restore <n>|deleted|
// restoreDeleted <path>|prune|wait"
wstring Remote(const wstring& op, const wstring& arg);
}  // namespace lhist
