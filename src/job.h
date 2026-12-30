// Work on other threads, and what happens when it gets no memory (job.cpp). Included by base.h.
//
// An exception leaving a thread or a window procedure ends the program. So every thread is started here: a job that
// runs out of memory is ended, what it held is freed, and what its caller gave for that case (NoMem) runs on the UI
// thread. There is no default: work that only informs says "no answer", work that writes says that it failed. The
// calling thread never waits, and the report itself needs no memory (its place in the queue is made with the job).
// Only a lack of memory is handled; any other exception is a bug and still ends in crash.log.
#pragma once
#include <windows.h>

#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <new>
#include <vector>

namespace job {
// Within it this thread may use the reserve the UI thread has for reporting and for the backup of unsaved text.
struct Critical {
  Critical();
  ~Critical();
};
}  // namespace job

// ---- the UI thread's queue ----
void InitRunOnUI(HWND target);
// Queue a callable to run on the UI thread (safe from any thread).
void RunOnUI(std::function<void()> fn);

// ---- jobs ----
struct NoMemDone {};   // `done` runs all the same: the result it was given, untouched, reads as "no answer"
struct NoMemQuiet {};  // nothing waits for it, and nobody has to know
inline constexpr NoMemDone kNoMemDone;
inline constexpr NoMemQuiet kNoMemQuiet;
class NoMem {
 public:
  NoMem(NoMemDone) : done(true) {}
  NoMem(NoMemQuiet) {}
  template <class F>
    requires std::is_invocable_v<F&>
  NoMem(F f) : fn(std::move(f)) {}
  std::function<void()> fn;  // UI thread, in place of the result: clears what waits, and says so or tries again later
  bool done = false;         // `done` runs (after fn)
};
// `done` runs all the same, after f has put the failure into the result.
template <class F>
NoMem NoMemResult(F f) {
  NoMem n(std::move(f));
  n.done = true;
  return n;
}
inline const wchar_t* const kNoMemText = L"内存不足";
// UI thread: "<what>: 内存不足" in the status bar (what: L"无法 ..."; null: the work did not finish).
void TellNoMemory(const wchar_t* what = nullptr);

// Runs `work` on a worker thread; it hands its result over itself (RunOnUI).
void StartJob(std::function<void()> work, NoMem failed);
void StartJob(std::function<void()> work, NoMemDone) = delete;  // (there is no `done`)
// Runs `work`, then `done` on the UI thread. For work that writes: once it is over nothing can fail any more, so what
// was done is always reported.
void StartJob(std::function<void()> work, std::function<void()> done, NoMem failed);
// For file system calls that can block for long on a path that is slow or offline (a network share: an SMB connect
// times out after 20 s and more). Runs `work` on a worker thread and waits up to `waitMs` for it (UI thread): done by
// then, `done` runs before this returns false; else true (pending: the caller shows that it waits) and `done` runs on
// the UI thread when the work ends, so it must check that what it serves is still there (and still wanted). `failed`
// runs where `done` would have.
bool RunSoon(std::function<void()> work, std::function<void()> done, NoMem failed, DWORD waitMs = 150);

namespace job {
// A thread that is waited for (std::thread's part of it), with its stack committed: a stack that has to grow while
// memory is short ends the program (0xC00000FD). It catches a lack of memory: join() says false then.
class Thread {
 public:
  Thread() = default;
  explicit Thread(std::function<void()> f);  // joinable() is false when it could not be started
  Thread(Thread&& o) noexcept : h_(std::exchange(o.h_, nullptr)), s_(std::move(o.s_)) {}
  Thread& operator=(Thread&& o) noexcept;
  ~Thread() { join(); }
  bool joinable() const { return h_ != nullptr; }
  bool join();
  void detach() {
    if (h_) CloseHandle(std::exchange(h_, nullptr));
  }
  HANDLE native_handle() const { return h_; }

 private:
  struct State;
  HANDLE h_ = nullptr;
  std::shared_ptr<State> s_;
};

// Threads that share the work of one job. A thread that cannot be started is left out (the caller works too); one that
// runs out of memory makes Join() throw, so its job fails as a whole. Always waited for.
class Crew {
 public:
  void Add(std::function<void()> f);
  void Join();
  ~Crew() { Wait(); }

 private:
  bool Wait();
  std::vector<Thread> threads_;
};

// Runs f; false when there was no memory for it. (Everything else goes on up.)
template <class F>
bool Try(F&& f) {
  try {
    f();
    return true;
  } catch (const std::bad_alloc&) {
    return false;
  }
}

// Runs f only when an exception leaves the scope: puts back what waited for the rest of it.
template <class F>
struct OnThrow {
  F f;
  int n = std::uncaught_exceptions();
  explicit OnThrow(F g) : f(std::move(g)) {}
  ~OnThrow() {
    if (std::uncaught_exceptions() <= n) return;
    Critical c;
    f();
  }
};

// ---- the UI thread: nothing may leave a window procedure, a hook or a timer ----
// `backup` saves unsaved text (at once, on the stack of what failed), `notice` tells the user (from the queue).
void OnUiNoMemory(void (*backup)(), void (*notice)());
void UiNoMemory();
bool UiMissed();      // since the last call: this thread got no memory, and nothing was told (Scintilla catches its own)
void KeepReserve();   // (every few seconds: makes the reserve again once it has been used)
bool PaintFailed();   // since the last call
void PaintLost(HWND h);
bool PaintRoom();     // Direct3D ends the program when it gets no memory: not painted then
template <class F, class R>
R Ui(F&& f, R otherwise) {
  try {
    return f();
  } catch (const std::bad_alloc&) {
    UiNoMemory();
    return otherwise;
  }
}
template <class F>
void Ui(F&& f) {
  Ui([&] { return f(), 0; }, 0);
}
template <auto F>
LRESULT CALLBACK UiProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_PAINT && !PaintRoom()) return PaintLost(h), 0;
  try {
    return F(h, m, w, l);
  } catch (const std::bad_alloc&) {
    UiNoMemory();
    if (m == WM_PAINT) PaintLost(h);
    return 0;
  }
}
template <auto F>
LRESULT CALLBACK UiSubclass(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref) {
  if (m == WM_PAINT && !PaintRoom()) return PaintLost(h), 0;
  try {
    return F(h, m, w, l, id, ref);
  } catch (const std::bad_alloc&) {
    UiNoMemory();
    if (m == WM_PAINT) PaintLost(h);
    return 0;
  }
}
template <auto F>
LRESULT CALLBACK UiHook(int code, WPARAM w, LPARAM l) {
  return Ui([&] { return F(code, w, l); }, (LRESULT)0);
}
template <auto F>
void CALLBACK UiTimer(HWND h, UINT m, UINT_PTR id, DWORD t) {
  Ui([&] { F(h, m, id, t); });
}

void InitUiThread();  // first thing in wWinMain: its stack, and the reserve

std::wstring Remote(const std::wstring& arg);  // mem ...
}  // namespace job
