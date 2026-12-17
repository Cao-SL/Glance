// Recursive directory watcher (ReadDirectoryChangesW on a worker thread, debounced).
#pragma once
#include "base.h"

class FsWatcher {
 public:
  // `onChange` runs on the UI thread with the changed absolute paths (deduplicated, ~150ms debounce).
  FsWatcher(const wstring& dir, std::function<void(std::vector<wstring>)> onChange);
  ~FsWatcher();
  // false once it stopped watching: the folder could not be opened, or went (deleted, renamed, the share dropped) —
  // that is reported once as a change of the folder itself; a new watcher is needed to follow it again
  bool Alive() const { return alive_; }

 private:
  std::atomic<bool> alive_{false};
  wstring dir_;
  HANDLE handle_ = INVALID_HANDLE_VALUE, stopEvent_ = nullptr;
  std::thread thread_;
  std::shared_ptr<struct WatchSink> sink_;  // cleared on destruction (UI thread)
  void Run();
};
