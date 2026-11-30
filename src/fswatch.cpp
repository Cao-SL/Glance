#include "fswatch.h"

#include <set>

// Shared so a callback queued on the UI thread never runs after the watcher is gone.
struct WatchSink {
  std::function<void(std::vector<wstring>)> fn;
};

FsWatcher::FsWatcher(const wstring& dir, std::function<void(std::vector<wstring>)> onChange)
    : dir_(dir), sink_(std::make_shared<WatchSink>(WatchSink{std::move(onChange)})) {
  handle_ = CreateFileW(dir.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
  if (handle_ == INVALID_HANDLE_VALUE) return;
  stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  thread_ = std::thread([this] { Run(); });
}

FsWatcher::~FsWatcher() {
  sink_->fn = nullptr;
  if (stopEvent_) SetEvent(stopEvent_);
  if (thread_.joinable()) thread_.join();
  if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
  if (stopEvent_) CloseHandle(stopEvent_);
}


void FsWatcher::Run() {
  std::vector<BYTE> buf(64 * 1024);
  OVERLAPPED ov{};
  ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  std::set<wstring> pending;
  uint64_t lastEvent = 0;
  auto sink = sink_;
  auto flush = [&] {
    if (pending.empty()) return;
    std::vector<wstring> v(pending.begin(), pending.end());
    pending.clear();
    RunOnUI([sink, v = std::move(v)]() mutable {
      if (sink->fn) sink->fn(std::move(v));
    });
  };
  const DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE |
                       FILE_NOTIFY_CHANGE_SIZE;
  bool armed = false;
  for (;;) {
    if (!armed) {
      ResetEvent(ov.hEvent);
      if (!ReadDirectoryChangesW(handle_, buf.data(), (DWORD)buf.size(), TRUE, filter, nullptr, &ov, nullptr)) break;
      armed = true;
    }
    HANDLE hs[2] = {ov.hEvent, stopEvent_};
    DWORD timeout = pending.empty() ? INFINITE : 150;
    DWORD r = WaitForMultipleObjects(2, hs, FALSE, timeout);
    if (r == WAIT_OBJECT_0 + 1) break;
    if (r == WAIT_TIMEOUT) {
      if (NowMs() - lastEvent >= 150) flush();
      continue;
    }
    armed = false;
    DWORD bytes = 0;
    if (!GetOverlappedResult(handle_, &ov, &bytes, FALSE)) break;
    lastEvent = NowMs();
    if (bytes == 0) {  // overflow: report the root
      pending.insert(dir_);
      continue;
    }
    auto* p = (FILE_NOTIFY_INFORMATION*)buf.data();
    for (;;) {
      wstring rel(p->FileName, p->FileNameLength / sizeof(wchar_t));
      // .git internals: only the files that matter for status
      bool skip = false;
      // (the root's own .git as well as those of repositories in subdirectories)
      size_t g = IStarts(rel, L".git\\") ? 0 : Lower(rel).find(L"\\.git\\");
      if (g != wstring::npos) {
        wstring tail = rel.substr(g + (g ? 6 : 5));
        skip = !(IEq(tail, L"index") || IEq(tail, L"HEAD") || IStarts(tail, L"refs\\"));
      }
      if (!skip) pending.insert(PathJoin(dir_, rel));
      if (!p->NextEntryOffset) break;
      p = (FILE_NOTIFY_INFORMATION*)((BYTE*)p + p->NextEntryOffset);
    }
    if (pending.size() > 5000) flush();
  }
  if (armed) {
    CancelIoEx(handle_, &ov);
    DWORD b;
    GetOverlappedResult(handle_, &ov, &b, TRUE);
  }
  CloseHandle(ov.hEvent);
}
