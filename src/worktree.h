// Git worktrees: list the worktrees of the current repository, jump between them, create one for a new task,
// remove it when done. All git work runs on worker threads; the dialogs and pick lists on the UI thread.
#pragma once
#include "base.h"

namespace worktree {
// "Git: 工作树...": the worktrees (with their branch, markers and uncommitted changes), then the actions for
// the one picked; plus "新建工作树..." and, when there are stale records, "清理失效的工作树记录".
void ShowList();
// "Git: 新建工作树...": pick a branch (new / local / remote), then the folder.
void AddInteractive();

// Whether `top` (a repository root) is a linked worktree, read from its `.git` file (cached; no git process).
struct Linked {
  bool linked = false;
  wstring name;      // the worktree's administrative name (.git/worktrees/<name>)
  wstring mainPath;  // the main worktree ("" when the repository is bare)
};
Linked LinkedOf(const wstring& top);

// Test hook (remote command "worktree <op> [arg]"):
//   list                     one line per worktree: path | branch | flags | changes
//   add <branch>|<path>      existing local or remote branch ("origin/x"), skipping the pick and the prompt
//   addnew <branch>|<path>   new branch from the current HEAD
//   remove <path>            with the same confirmations as the pick list
//   prune                    with its confirmation
//   open <path> / opennew <path> / lock <path>[|reason] / unlock <path>
//   status                   "busy" while a git operation runs, else the last status / result text
wstring Remote(const wstring& arg);
}  // namespace worktree
