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
//
// Two kinds of reference points:
//   - the baseline (id 0): what was accepted so far. Accept (per file or all) moves it, git commits settle its entries.
//   - checkpoints the user made (AddCheckpoint; accepting everything makes one too). They never move. Each keeps only
//     the files that changed between it and the next one, so a file's content at a checkpoint is found in the first one,
//     from it onwards, that has the file; a file none has was not changed since.
// The list, the diffs and the reverts are relative to the one that is compared with (Compared).
//
// Binary files and text above [review] maxFileKB have no text diff (Entry::noText). They are known by size + time stamp
// and a streamed hash; what they held is found in git, or in a copy while [review] maxCopyMB allows, or not at all.
#pragma once
#include "base.h"

namespace review {
struct Entry {
  wstring path;          // absolute
  wchar_t letter = L'M'; // 'M' modified, 'A' created, 'D' deleted
  int added = 0, removed = 0;
  uint64_t time = 0;     // wall clock (ms) of the last change
  bool hasBase = true;   // false: the content before the change is unknown or was not kept (no diff / revert)
  bool committed = false;  // the content before the change is the committed (HEAD) version of that time
  bool noText = false;   // a side is binary or too large: no text diff, no line counts
  bool binary = false;   // (noText) a side is binary; else it is the size
  bool unsure = false;   // (noText) same size, and the content before was never read: it may be unchanged
  int64_t oldSize = 0, newSize = 0;  // (noText) bytes, -1 unknown
  bool beyond = false;   // (compared with a checkpoint) over the limit of the baseline: not in Pending(), nor accepted
};
struct Checkpoint {
  uint64_t id = 0, time = 0;  // time: wall clock ms
  wstring name;               // "" none given
  bool accepted = false;      // made by accepting everything
  int changed = 0;            // files that differ from it now
};
constexpr int kMaxCheckpoints = 20;  // (the oldest goes)
constexpr uint64_t kCompared = ~0ull;  // the one that is compared with, whichever it is

// Starts tracking `root` ("" stops). Restores the checkpoints of the previous session of that folder.
void Open(const wstring& root);
void Close();
bool Enabled();
// Remembers the current content of these files (the uncommitted ones when the folder is opened, everything in
// a small folder without a repository), so a later change is compared with it rather than with the committed
// version. Of files larger than maxBytes (0 = the general limit) and of binary ones only a hash is taken, and a copy
// while there is room.
void Seed(const std::vector<wstring>& paths, uint64_t maxBytes = 0);
// A file changed on disk. `top` is the root of its repository ("" when none); `own` marks a save made by
// this program (not listed by itself, but it updates a file that is already listed).
void FileChanged(const wstring& path, const wstring& top, bool own);

// UI thread
const std::vector<Entry>& Entries();   // against the one compared with, sorted by path
const std::vector<Entry>& Pending();   // against the baseline: what is not accepted yet
const Entry* Find(const wstring& path);  // in Entries()
int Unlisted();                        // changed files beyond [review] maxFiles, not in Entries()
bool Loading();                        // the list for a checkpoint just chosen is being made
bool Busy();                           // changes reported so far are still being looked at (test hook)
bool Seeded();                         // Seed() was called, and what it was given has been read (test hook)
bool Temporary();                      // another window has this folder open: nothing here is kept after this one closes
uint64_t BaselineTime();               // wall clock ms
void NewCheckpoint();                  // accept everything: the baseline moves here, and a checkpoint marks the place
void AddCheckpoint(const wstring& name);  // remembers this state, accepts nothing
void DeleteCheckpoint(uint64_t id);
const std::vector<Checkpoint>& Checkpoints();  // newest first
uint64_t Compared();                   // 0: the baseline
void Compare(uint64_t id);
wstring Label(uint64_t id = kCompared);  // "基线 14:05", "检查点 “name”"
wstring TakeNotice();                  // something to tell the user since the last call ("" nothing)
void Accept(const wstring& path);      // the baseline takes the file's content now (checkpoints stay as they are)
bool Revert(const wstring& path, wstring* err);  // restore the base content (or recycle a created file)
// Revert for each path on a worker (large files, a network path); true when it is still running, and
// `done` (UI thread) gets the failures ("name: reason") then; false: done already ran. `against`: what the user was asked
// about (while a question is open, the checkpoint compared with can be deleted to save space).
bool RevertSoon(const std::vector<wstring>& paths, std::function<void(const std::vector<wstring>& errors)> done,
                uint64_t against = kCompared);
// Unified diff (UTF-8) from the base to the file on disk; false when there is no base or no text to compare.
bool DiffText(const wstring& path, string& out);
// Both versions as UTF-8 text: the checkpoint's ("" when the file did not exist) and the current one
// ("" when it is gone). False when there is no base for the file, a side is no text or cannot be read.
bool Sides(const wstring& path, string& base, string& cur, uint64_t against = kCompared);
// The same readings as functions to run on a worker (a file on a network path: the share may be slow). They hold
// the tracker as it is now; null when nothing is tracked.
std::function<bool(string& base, string& cur)> SidesReader(const wstring& path, uint64_t against = kCompared);
std::function<bool(string& out)> DiffTextReader(const wstring& path);
// The raw bytes a listed file had before the change, binary ones too: a function to run on a worker (it may ask git).
// False when they are not known, were not kept, are more than maxBytes, or the file did not exist (letter 'A').
std::function<bool(string& bytes)> BaseBytesReader(const wstring& path, uint64_t maxBytes, uint64_t against = kCompared);
wstring TimeText(uint64_t ms);        // "14:05" (today) or "12-03 14:05"
extern std::function<void()> onChanged;  // UI thread: Entries() changed
}  // namespace review
