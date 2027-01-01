// Child processes: captured runs (git) without console windows.
#pragma once
#include "base.h"

struct ProcResult {
  int code = -1;
  string out, err;  // raw bytes (git emits UTF-8)
  bool ok() const { return code == 0; }
};

wstring QuoteArg(const wstring& a);
// Runs a command line and captures stdout/stderr. `input` is written to stdin when non-null. `extraEnv`
// ("NAME=value" each; only with gitEnv) is added to the environment, replacing inherited variables of those names.
// The run (with everything it starts) is ended after `timeoutMs`; when it has exited, a process it left behind
// still holding its output pipes is ended too. A run that was ended returns code 1.
ProcResult RunCapture(const wstring& cmdline, const wstring& cwd, const string* input = nullptr, bool gitEnv = false,
                      DWORD timeoutMs = 60000, const std::vector<wstring>* extraEnv = nullptr);
// No memory for the run or for what it printed: throws std::bad_alloc (a part of the output is never taken for all of
// it), after the process has ended: it is not cut off half way.
// Runs on a worker thread; without memory code is kProcNoMemory, and err says so. `done` is invoked on the UI thread.
void RunAsync(const wstring& cmdline, const wstring& cwd, std::function<void(ProcResult)> done, bool gitEnv = false);

ProcResult NoMemoryResult();  // what a run without memory is reported as

// Locates an executable on PATH (or a few well-known install locations for git/pwsh/bash).
wstring FindExe(const wstring& name);
const wstring& GitExe();
// git -C <cwd> with quotepath off and UTF-8 output.
wstring GitCmd(const wstring& args);
ProcResult Git(const wstring& cwd, const wstring& args, const string* input = nullptr);
// Same with extra environment variables ("GIT_AUTHOR_NAME=...", replacing inherited ones of those names).
ProcResult Git(const wstring& cwd, const wstring& args, const string* input, const std::vector<wstring>& env);
void GitAsync(const wstring& cwd, const wstring& args, std::function<void(ProcResult)> done);

// A long git run that the user can stop (submodule clones): the process and everything it starts run in a job
// object, ended as a whole when `cancel` becomes true (checked every 100 ms) or after `timeoutMs`. `onOutput`
// (worker threads, one call at a time) gets the output as it comes (err: from stderr). A cancelled run returns
// code kProcCancelled. keepOut false: stdout only goes to onOutput, the result does not collect it (output of any size).
constexpr int kProcCancelled = -1100;
constexpr int kProcNoMemory = -1190;
bool TellNoMemory(const ProcResult& r, const wchar_t* what);  // when it is that (UI thread, job.h): true, and what it says is told
ProcResult RunCancellable(const wstring& cmdline, const wstring& cwd, const std::atomic<bool>& cancel,
                          std::function<void(const char* data, size_t n, bool err)> onOutput, DWORD timeoutMs,
                          bool keepOut = true);
