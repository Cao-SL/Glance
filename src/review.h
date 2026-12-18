// Change review: tracks what other programs (command-line tools, scripts, git) changed in the workspace since
// a checkpoint, so the changes can be inspected as diffs, accepted or reverted — without committing first.
//
// A background worker keeps the last content it saw of every file that changed (blobs on disk, next to the
// settings). The first time a file changes after the checkpoint, the content it had before becomes its base:
//   - the last content seen in this session, else
//   - the committed version (`git show HEAD:path`) for files in a repository, else
//   - nothing (the file is new) or unknown (no repository: the change is listed, but cannot be diffed).
// Files whose content is back to the base drop out of the list on their own.
// The content before each change it sees also goes to the local history (localhistory.h: lhist::Before), and a
// revert lets it keep what is overwritten.
#pragma once
#include "base.h"

namespace review {
struct Entry {
  wstring path;          // absolute
  wchar_t letter = L'M'; // 'M' modified, 'A' created, 'D' deleted
  int added = 0, removed = 0;
  uint64_t time = 0;     // wall clock (ms) of the last change
  bool hasBase = true;   // false: the content before the change is unknown (no diff / revert)
  bool committed = false;  // the content before the change is the committed (HEAD) version of that time
};

// Starts tracking `root` ("" stops). Restores the checkpoint of the previous session of that folder.
void Open(const wstring& root);
void Close();
bool Enabled();
// Remembers the current content of these files (the uncommitted ones when the folder is opened, everything in
// a small folder without a repository), so a later change is compared with it rather than with the committed
// version. Files larger than maxBytes are skipped (0 = the general limit).
void Seed(const std::vector<wstring>& paths, uint64_t maxBytes = 0);
// A file changed on disk. `top` is the root of its repository ("" when none); `own` marks a save made by
// this program (not listed by itself, but it updates a file that is already listed).
void FileChanged(const wstring& path, const wstring& top, bool own);

// UI thread
const std::vector<Entry>& Entries();  // sorted by path
uint64_t CheckpointTime();            // wall clock ms
void NewCheckpoint();                 // accept everything: the list empties
void Accept(const wstring& path);
bool Revert(const wstring& path, wstring* err);  // restore the base content (or delete a created file)
// Revert for each path on a worker (a network path: the share may be slow); true when it is still running, and
// `done` (UI thread) gets the failures ("name: reason") then; false: done already ran.
bool RevertSoon(const std::vector<wstring>& paths, std::function<void(const std::vector<wstring>& errors)> done);
// Unified diff (UTF-8) from the base to the file on disk; false when there is no base.
bool DiffText(const wstring& path, string& out);
// Both versions as UTF-8 text: the checkpoint's ("" when the file did not exist) and the current one
// ("" when it is gone). False when there is no base for the file or a side cannot be read.
bool Sides(const wstring& path, string& base, string& cur);
// The same readings as functions to run on a worker (a file on a network path: the share may be slow). They hold
// the tracker as it is now; null when nothing is tracked.
std::function<bool(string& base, string& cur)> SidesReader(const wstring& path);
std::function<bool(string& out)> DiffTextReader(const wstring& path);
wstring TimeText(uint64_t ms);        // "14:05" (today) or "12-03 14:05"
extern std::function<void()> onChanged;  // UI thread: Entries() changed
}  // namespace review
