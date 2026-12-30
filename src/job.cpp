#include "base.h"

#include <system_error>

// ---------------------------------------------------------------- allocation
namespace {
constexpr size_t kReserve = 2 << 20;       // committed, never touched: costs no memory, only the right to some
constexpr DWORD kStack = 0x100000 - 0x4000;  // of the 1 MB reserved (the guard page needs room to move)
constexpr size_t kPaint = 4 << 20;         // what painting may want of new memory at a time
constexpr size_t kPatient = 64 << 20;      // larger blocks are not waited for

DWORD g_ui = 0;
std::atomic<void*> g_reserve{nullptr};
std::atomic<uint64_t> g_refused{0};     // allocations that failed
std::atomic<uint64_t> g_failedJobs{0};  // jobs ended for it
std::atomic<uint64_t> g_uiFailed{0};    // on the UI thread
bool g_missed = false;                  // the UI thread's
std::atomic<int> g_live{0};             // threads running now
thread_local int t_critical = 0;
thread_local bool t_job = false;
thread_local bool t_starved = false;    // no job can run on this thread

// test hook: allocations of job threads (or the UI thread) that are refused
std::atomic<bool> g_armed{false};
std::atomic<bool> g_testUi{false};
std::atomic<int64_t> g_testLeft{0};  // allocations until the first refused one
std::atomic<int64_t> g_testMany{0};  // how many are refused from there on
std::atomic<size_t> g_testOver{0};   // every one of at least this size (0: off)

bool Refuse(size_t n) {
  if (t_critical || (g_testUi ? GetCurrentThreadId() != g_ui : !t_job)) return false;
  if (const size_t over = g_testOver) return n >= over;
  const int64_t left = --g_testLeft;
  return left < 0 && left >= -g_testMany;
}

void FreeReserve() {
  if (void* p = g_reserve.exchange(nullptr)) VirtualFree(p, 0, MEM_RELEASE);
}

__declspec(noinline) void* NewSlow(size_t n) {
  if (g_armed && Refuse(n)) {
    g_refused++;
    if (g_testUi) g_missed = true;
    throw std::bad_alloc();
  }
  void* p = malloc(n);
  if (p) return p;
  g_refused++;
  if (t_critical || GetCurrentThreadId() == g_ui) {
    FreeReserve();
    if ((p = malloc(n))) return p;
    static std::atomic<uint64_t> waited{0};  // (jobs that failed are giving back what they had: a moment, now and then)
    if (n <= kPatient && NowMs() - waited > 1000) {
      for (int i = 0; i < 5; i++) {
        Sleep(20);
        if ((p = malloc(n))) return p;
      }
      waited = NowMs();
    }
    if (GetCurrentThreadId() == g_ui) g_missed = true;
  }
  throw std::bad_alloc();
}
}  // namespace

// The runtime's own, but for the test hook and the reserve. (new[] and the nothrow ones call it; delete is free.)
void* operator new(size_t n) {
  if (!g_armed.load(std::memory_order_relaxed)) [[likely]]
    if (void* p = malloc(n)) return p;
  return NewSlow(n);
}

// ---------------------------------------------------------------- the UI thread's queue
namespace {
struct UiTask {
  std::function<void()> fn;
  UiTask* next = nullptr;
};
HWND s_uiTarget;
std::mutex s_uiMutex;
UiTask *s_uiFirst, *s_uiLast;
bool s_uiPosted;

void Post(std::unique_ptr<UiTask> t) noexcept {
  if (!t) return;
  bool post = false;
  {
    std::lock_guard lock(s_uiMutex);
    UiTask* p = t.release();
    p->next = nullptr;
    (s_uiFirst ? s_uiLast->next : s_uiFirst) = p;
    s_uiLast = p;
    if (!s_uiPosted) s_uiPosted = post = true;
  }
  if (post) PostMessageW(s_uiTarget, WM_APP_RUN, 0, 0);
}
}  // namespace

void InitRunOnUI(HWND target) { s_uiTarget = target; }

void RunOnUI(std::function<void()> fn) {
  job::Critical c;
  auto t = std::make_unique<UiTask>();
  t->fn = std::move(fn);
  Post(std::move(t));
}

// Called by the main window on WM_APP_RUN.
void DrainUIQueue() {
  UiTask* q;
  {
    std::lock_guard lock(s_uiMutex);
    q = std::exchange(s_uiFirst, nullptr);
    s_uiPosted = false;
  }
  while (q) {
    std::unique_ptr<UiTask> t(q);
    q = q->next;
    job::Ui([&] { t->fn(); });
  }
}

// ---------------------------------------------------------------- threads
namespace {
bool OutOfResources(const std::system_error& e) {
  return e.code() == std::errc::resource_unavailable_try_again || e.code() == std::errc::not_enough_memory;
}

// f on this thread: false when it got no memory
bool Guarded(const std::function<void()>& f) {
  if (t_starved) return false;
  try {
    f();
    return true;
  } catch (const std::bad_alloc&) {
  } catch (const std::system_error& e) {
    if (!OutOfResources(e)) throw;
  }
  return false;
}

struct Entry {
  std::function<void()> f;
};
extern "C" void** __cdecl __current_exception();  // (the runtime's: makes what it keeps for exceptions; vcruntime trnsctrl.h)

// What the runtime keeps for each thread is made when it is first needed, and it ends the program when there is no
// memory for that: made here, after a look whether there is some.
bool RuntimeReady() {
  for (int i = 0; i < 2; i++) {
    void* p = HeapAlloc(GetProcessHeap(), 0, 8192);
    if (!p) return false;
    HeapFree(GetProcessHeap(), 0, p);
    if (i == 0) (void)_errno();
    else (void)__current_exception();
  }
  return true;
}

DWORD WINAPI ThreadMain(void* p) {
  t_job = true;
  t_starved = !RuntimeReady();
  g_live++;
  {
    std::unique_ptr<Entry> e((Entry*)p);
    e->f();
  }
  g_live--;
  return 0;
}

HANDLE StartThread(std::function<void()> f) {
  auto e = std::make_unique<Entry>();
  e->f = std::move(f);
  HANDLE h = CreateThread(nullptr, kStack, ThreadMain, e.get(), 0, nullptr);
  if (h) e.release();
  return h;
}
}  // namespace

void StartJob(std::function<void()> work, NoMem failed) {
  struct J {
    std::function<void()> work;
    std::unique_ptr<UiTask> fail;
  };
  auto j = std::make_shared<J>();
  j->work = std::move(work);
  if (failed.fn) {
    j->fail = std::make_unique<UiTask>();
    j->fail->fn = std::move(failed.fn);
  }
  HANDLE h = StartThread([j] {
    if (Guarded(j->work)) return;
    g_failedJobs++;
    j->work = nullptr;  // (what it holds goes first: the report may need some of it)
    Post(std::move(j->fail));
  });
  if (h) return (void)CloseHandle(h);
  g_failedJobs++;
  Post(std::move(j->fail));
}

namespace {
struct Soon {
  std::function<void()> work, done;
  NoMem failed;
  std::unique_ptr<UiTask> end;  // (holds this: given away or cleared)
  HANDLE ev = nullptr;
  std::atomic<int> state{0};  // 0 running, 1 finished while the caller waits, 2 the caller gave up waiting
  bool noMem = false;
  explicit Soon(NoMem f) : failed(std::move(f)) {}
  ~Soon() {
    if (ev) CloseHandle(ev);
  }
  void Work() {
    noMem = !Guarded(work);
    if (!noMem) return;
    g_failedJobs++;
    work = nullptr;
  }
  void Finish() {
    if (noMem && failed.fn) failed.fn();
    if ((!noMem || failed.done) && done) done();
  }
};
std::shared_ptr<Soon> MakeSoon(std::function<void()> work, std::function<void()> done, NoMem failed) {
  auto s = std::make_shared<Soon>(std::move(failed));
  s->work = std::move(work);
  s->done = std::move(done);
  s->end = std::make_unique<UiTask>();
  s->end->fn = [s] { s->Finish(); };
  return s;
}
}  // namespace

void StartJob(std::function<void()> work, std::function<void()> done, NoMem failed) {
  auto s = MakeSoon(std::move(work), std::move(done), std::move(failed));
  HANDLE h = StartThread([s] {
    s->Work();
    Post(std::move(s->end));
  });
  if (h) return (void)CloseHandle(h);
  s->noMem = true;
  g_failedJobs++;
  Post(std::move(s->end));
}

bool RunSoon(std::function<void()> work, std::function<void()> done, NoMem failed, DWORD waitMs) {
  auto s = MakeSoon(std::move(work), std::move(done), std::move(failed));
  s->ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE h = s->ev ? StartThread([s] {
    s->Work();
    int running = 0;
    if (s->state.compare_exchange_strong(running, 1)) SetEvent(s->ev);
    else Post(std::move(s->end));
  }) : nullptr;
  if (!h) {
    s->end.reset();
    if (!s->ev) s->Work();  // (out of handles: right here)
    else s->noMem = true, g_failedJobs++;
    s->Finish();
    return false;
  }
  CloseHandle(h);
  if (WaitForSingleObject(s->ev, waitMs) != WAIT_OBJECT_0) {
    int running = 0;
    if (s->state.compare_exchange_strong(running, 2)) return true;  // the worker posts `end` when it is through
    WaitForSingleObject(s->ev, INFINITE);  // (it finished this very moment)
  }
  s->end.reset();
  s->Finish();
  return false;
}

namespace job {
struct Thread::State {
  bool noMem = false;
};
Thread::Thread(std::function<void()> f) {
  try {
    s_ = std::make_shared<State>();
    h_ = StartThread([s = s_, f = std::move(f)] {
      if (!Guarded(f)) s->noMem = true;
    });
  } catch (const std::bad_alloc&) {
    h_ = nullptr;
  }
}
Thread& Thread::operator=(Thread&& o) noexcept {
  join();
  h_ = std::exchange(o.h_, nullptr);
  s_ = std::move(o.s_);
  return *this;
}
bool Thread::join() {
  if (!h_) return true;
  WaitForSingleObject(h_, INFINITE);
  CloseHandle(std::exchange(h_, nullptr));
  return !s_->noMem;
}

void Crew::Add(std::function<void()> f) {
  threads_.reserve(threads_.size() + 1);
  threads_.emplace_back(std::move(f));
}
bool Crew::Wait() {
  bool ok = true;
  for (auto& t : threads_) ok &= t.join();
  threads_.clear();
  return ok;
}
void Crew::Join() {
  if (!Wait()) throw std::bad_alloc();
}

// ---------------------------------------------------------------- the UI thread
Critical::Critical() { t_critical++; }
Critical::~Critical() { t_critical--; }

namespace {
void (*g_backup)() = nullptr;
void (*g_notice)() = nullptr;
bool g_paintLost = false, g_inNoMemory = false;
uint64_t g_noticeAt = 0;
}  // namespace

void OnUiNoMemory(void (*backup)(), void (*notice)()) { g_backup = backup, g_notice = notice; }

void UiNoMemory() {
  g_uiFailed++;
  g_missed = false;
  if (g_inNoMemory) return;
  g_inNoMemory = true;
  Critical c;
  FreeReserve();
  Try([] {
    if (g_backup) g_backup();
  });
  if (NowMs() - g_noticeAt > 5000 && Try([] {
        if (g_notice) RunOnUI(g_notice);
      }))
    g_noticeAt = NowMs();
  g_inNoMemory = false;
}

bool UiMissed() { return std::exchange(g_missed, false); }

void KeepReserve() {
  if (!g_reserve) g_reserve = VirtualAlloc(nullptr, kReserve, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

void PaintLost(HWND h) {
  ValidateRect(h, nullptr);  // (or it would be asked for again at once, and again)
  g_paintLost = true;
}
// (a few microseconds: nothing is touched)
bool PaintRoom() {
  void* p = VirtualAlloc(nullptr, kPaint, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  return p && VirtualFree(p, 0, MEM_RELEASE);
}
bool PaintFailed() { return std::exchange(g_paintLost, false); }

void InitUiThread() {
  g_ui = GetCurrentThreadId();
  (void)__current_exception();
  // The stack, committed below its guard page as far as it reaches: growing it cannot fail later. Not touched, so it
  // takes no memory until it is used.
  ULONG_PTR lo = 0, hi = 0;
  GetCurrentThreadStackLimits(&lo, &hi);
  MEMORY_BASIC_INFORMATION mbi{};
  if (VirtualQuery((void*)lo, &mbi, sizeof mbi) && mbi.State == MEM_RESERVE && mbi.RegionSize > 0x4000)
    VirtualAlloc((char*)lo + 0x3000, mbi.RegionSize - 0x3000, MEM_COMMIT, PAGE_READWRITE);
  KeepReserve();
}

// mem state | fail <n> [<count>|all] | over <bytes> | ui <n> [<count>|all] | off
//   fail: the n-th allocation from now on by job threads is refused (and so many after it); over: every one that large
std::wstring Remote(const std::wstring& arg) {
  auto w = Split(arg, L' ');
  const wstring op = w.empty() ? L"" : w[0];
  if (op == L"fail" || op == L"ui") {
    if (w.size() < 2) return L"error: mem " + op + L" <n> [<count>|all]";
    g_armed = false;
    g_testUi = op == L"ui";
    g_testOver = 0;
    g_testLeft = std::max(0, _wtoi(w[1].c_str()) - 1);
    g_testMany = w.size() < 3 ? 1 : w[2] == L"all" ? INT64_MAX / 2 : _wtoi(w[2].c_str());
    g_armed = true;
    return L"ok";
  }
  if (op == L"over") {
    g_testUi = false;
    g_testOver = w.size() > 1 ? (size_t)_wtoi64(w[1].c_str()) : 0;
    g_armed = g_testOver != 0;
    return L"ok";
  }
  if (op == L"off") {
    g_armed = false;
    g_testUi = false;
    return L"ok";
  }
  if (op == L"state" || op.empty()) {
    const int64_t left = g_testLeft;
    return Format(L"refused=%llu jobs=%llu ui=%llu live=%d reserve=%d left=%lld", g_refused.load(), g_failedJobs.load(),
                  g_uiFailed.load(), g_live.load(), (int)(g_reserve != nullptr), g_armed ? (long long)left : 0ll);
  }
  return L"error: mem state|fail|over|ui|off";
}
}  // namespace job
