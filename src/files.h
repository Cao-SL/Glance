// Workspace file index (git ls-files or a directory walk), rebuilt in the background.
#pragma once
#include "base.h"

namespace fileindex {
using List = std::vector<wstring>;  // paths relative to the root, backslash separated
void Rebuild(const wstring& root);
std::shared_ptr<const List> Get();
bool Building();
extern std::function<void()> onReady;  // UI thread
// Directory names skipped by walks and searches.
bool IsSkippedDir(const wstring& name);
// Walks a directory tree (no git); stops after `limit` files.
void Walk(const wstring& root, List& out, size_t limit, const std::atomic<bool>* cancel = nullptr);
}  // namespace fileindex
