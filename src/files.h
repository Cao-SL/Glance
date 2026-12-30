// Workspace file index (git ls-files or a directory walk), built in the background and kept up to date by applying the
// paths that changed.
#pragma once
#include "base.h"

namespace fileindex {
// Paths relative to the root, backslash separated, without duplicates, in one canonical order whatever built the list:
// by UTF-16 code unit with the separator taking the place of '/' (the order git lists tracked files in). Everything
// under a directory is therefore contiguous. A linked worktree (git worktree add) of a repository it lies in is left out:
// its files are the repository's own once more.
using List = std::vector<wstring>;
// Builds the list from scratch and drops what an earlier folder's build still does. onReady always follows.
void Rebuild(const wstring& root);
// Files or directories under `root` (absolute paths) were created, deleted, renamed or written; `root` itself among them
// means anything may have changed. Cheap, to be called for every batch the folder watcher reports, git's index files
// included: once changes pause, a worker brings the list to what a rebuild would give (see files.cpp). onReady follows
// when the list or the content of an indexed source file changed. Ignored when `root` is not the indexed folder.
void Update(const wstring& root, const std::vector<wstring>& paths);
// Changes that wait for a pause are applied now. True while there are any, or while they are being applied. Any thread.
bool Hurry();
std::shared_ptr<const List> Get();
// Gives a list back: a large one nobody else holds is freed on a worker thread (it takes a while).
void Release(std::shared_ptr<const List>&& list);
bool Building();                       // the first list of the folder is not there yet
extern std::function<void()> onReady;  // UI thread
// Directory names skipped by walks and searches.
bool IsSkippedDir(const wstring& name);
// Walks a directory tree (no git) in the canonical order; stops after `limit` files.
void Walk(const wstring& root, List& out, size_t limit, const std::atomic<bool>* cancel = nullptr);
// Test hooks: state | verify | dump <file> | load <file> | rebuild (see files.cpp)
wstring Remote(const wstring& arg);
}  // namespace fileindex
