#include "fswatch.h"

#include <set>

// Shared by the watcher (UI thread) and its worker: the worker holds it to the end, so the watcher never waits for
// the worker (stuck opening a folder on an offline share) and a callback queued on the UI thread never runs after the
// watcher is gone (fn is cleared on destruction, on the UI thread).
struct WatchState {
  wstring dir;
  std::function<void(std::vector<wstring>)> fn;  // UI thread only
  HANDLE stop = nullptr, opened = nullptr, finished = nullptr;  // manual-reset events
  std::atomic<bool> alive{true};
  ~WatchState() {
    for (HANDLE h : {stop, opened, finished})
      if (h) CloseHandle(h);
  }
};

namespace {
void Run(std::shared_ptr<WatchState> st);
void Lost(const std::shared_ptr<WatchState>& st);
}

FsWatcher::FsWatcher(const wstring& dir, std::function<void(std::vector<wstring>)> onChange, DWORD openWaitMs)
    : st_(std::make_shared<WatchState>()) {
  st_->dir = dir;
  st_->fn = std::move(onChange);
  st_->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  st_->opened = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  st_->finished = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!st_->stop || !st_->opened || !st_->finished) {
    st_->alive = false;
    return;
  }
  StartJob([st = st_] { Run(st); }, [st = st_] { Lost(st); });
  // a local folder opens at once: Alive() tells right away whether it could be opened
  WaitForSingleObject(st_->opened, openWaitMs);
}

FsWatcher::~FsWatcher() {
  st_->fn = nullptr;
  if (!st_->stop) return;
  SetEvent(st_->stop);
  // the directory handle closes in a moment (a folder that is deleted or renamed next is not held up); a worker still
  // opening a folder on an unreachable share is not waited for
  WaitForSingleObject(st_->finished, 200);
}

bool FsWatcher::Alive() const { return st_->alive; }

namespace {
// (UI thread) No memory for watching: as a folder that cannot be watched any more, told once.
void Lost(const std::shared_ptr<WatchState>& st) {
  st->alive = false;
  SetEvent(st->opened), SetEvent(st->finished);
  if (st->fn) st->fn({st->dir});
}

void Run(std::shared_ptr<WatchState> st) {
  ScopeExit fin{[&] { SetEvent(st->opened), SetEvent(st->finished); }};
  HANDLE handle = CreateFileW(st->dir.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    st->alive = false;
    SetEvent(st->opened);
    return;
  }
  SetEvent(st->opened);
  std::vector<BYTE> buf;
  OVERLAPPED ov{};
  bool armed = false;
  ScopeExit close([&] {  // (a read under way writes into buf)
    if (armed) {
      CancelIoEx(handle, &ov);
      DWORD b;
      GetOverlappedResult(handle, &ov, &b, TRUE);
    }
    if (ov.hEvent) CloseHandle(ov.hEvent);
    CloseHandle(handle);  // (now: it would keep a deleted folder pending)
  });
  if (WaitForSingleObject(st->stop, 0) == WAIT_OBJECT_0) return;  // (gone while the folder was being opened)
  const wstring& dir_ = st->dir;
  HANDLE stopEvent_ = st->stop;
  buf.resize(64 * 1024);
  ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  std::set<wstring> pending;
  uint64_t lastEvent = 0, firstEvent = 0;  // firstEvent: of those pending
  auto flush = [&] {
    if (pending.empty()) return;
    std::vector<wstring> v(pending.begin(), pending.end());
    pending.clear();
    RunOnUI([st, v = std::move(v)]() mutable {
      if (st->fn) st->fn(std::move(v));
    });
  };
  const DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE |
                       FILE_NOTIFY_CHANGE_SIZE;
  bool stopped = false;
  for (;;) {
    if (!armed) {
      ResetEvent(ov.hEvent);
      if (!ReadDirectoryChangesW(handle, buf.data(), (DWORD)buf.size(), TRUE, filter, nullptr, &ov, nullptr)) break;
      armed = true;
    }
    HANDLE hs[2] = {ov.hEvent, stopEvent_};
    DWORD timeout = pending.empty() ? INFINITE : 150;
    DWORD r = WaitForMultipleObjects(2, hs, FALSE, timeout);
    if (r == WAIT_OBJECT_0 + 1) {
      stopped = true;
      break;
    }
    if (r == WAIT_TIMEOUT) {
      if (NowMs() - lastEvent >= 150) flush();
      continue;
    }
    armed = false;
    DWORD bytes = 0;
    if (!GetOverlappedResult(handle, &ov, &bytes, FALSE)) {
      if (GetLastError() != ERROR_NOTIFY_ENUM_DIR) break;  // (an overflow, as network shares report it)
      bytes = 0;
    }
    lastEvent = NowMs();
    if (pending.empty()) firstEvent = lastEvent;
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
        // a submodule's git directory (.git\modules\<name>[\modules\<name>...]): its index, HEAD and refs too
        if (skip && IStarts(tail, L"modules\\")) {
          wstring last = tail.substr(tail.rfind(L'\\') + 1), l = Lower(tail);
          skip = !(IEq(last, L"index") || (IEq(last, L"HEAD") && l.find(L"\\logs\\") == wstring::npos) ||
                   l.find(L"\\refs\\") != wstring::npos);
        }
      }
      if (!skip) pending.insert(PathJoin(dir_, rel));
      if (!p->NextEntryOffset) break;
      p = (FILE_NOTIFY_INFORMATION*)((BYTE*)p + p->NextEntryOffset);
    }
    // (a program that writes without a pause must not keep everything else from being seen)
    if (pending.size() > 5000 || lastEvent - firstEvent >= 1000) flush();
  }
  if (!stopped) {
    // the folder went (deleted, renamed, the share dropped) or cannot be read: told once, as a change of the folder
    // itself
    st->alive = false;
    pending.insert(dir_);
    flush();
  }
}
}  // namespace
