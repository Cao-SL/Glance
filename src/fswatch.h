// Recursive directory watcher (ReadDirectoryChangesW on a worker thread, debounced).
#pragma once
#include "base.h"

class FsWatcher {
 public:
  // `onChange` runs on the UI thread with the changed absolute paths (deduplicated, ~150ms debounce).
  FsWatcher(const wstring& dir, std::function<void(std::vector<wstring>)> onChange);
  ~FsWatcher();

 private:
  wstring dir_;
  HANDLE handle_ = INVALID_HANDLE_VALUE, stopEvent_ = nullptr;
  std::thread thread_;
  std::shared_ptr<struct WatchSink> sink_;  // cleared on destruction (UI thread)
  void Run();
};
