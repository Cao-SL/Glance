// Recursive directory watcher (ReadDirectoryChangesW on a worker thread, debounced).
#pragma once
#include "base.h"

class FsWatcher {
 public:
  // `onChange` runs on the UI thread with the changed absolute paths (deduplicated, ~150ms debounce).
  // The folder is opened on the worker thread (on a share that is slow or offline that can take 20 s and more):
  // the constructor waits for it up to `openWaitMs` only, and neither it nor the destructor ever waits longer.
  FsWatcher(const wstring& dir, std::function<void(std::vector<wstring>)> onChange, DWORD openWaitMs = 150);
  ~FsWatcher();
  // false once it stopped watching: the folder could not be opened, or went (deleted, renamed, the share dropped) —
  // that is reported once as a change of the folder itself; a new watcher is needed to follow it again. True while
  // the folder is still being opened (a failure then is not reported).
  bool Alive() const;

 private:
  std::shared_ptr<struct WatchState> st_;  // shared with the worker, which ends by itself once told to stop
};
