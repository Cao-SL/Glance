// Child processes: captured runs (git) without console windows.
#pragma once
#include "base.h"

struct ProcResult {
  int code = -1;
  string out, err;  // raw bytes (git emits UTF-8)
  bool ok() const { return code == 0; }
};

wstring QuoteArg(const wstring& a);
// Runs a command line and captures stdout/stderr. `input` is written to stdin when non-null.
ProcResult RunCapture(const wstring& cmdline, const wstring& cwd, const string* input = nullptr, bool gitEnv = false,
                      DWORD timeoutMs = 60000);
// Runs on a worker thread; `done` is invoked on the UI thread.
void RunAsync(const wstring& cmdline, const wstring& cwd, std::function<void(ProcResult)> done, bool gitEnv = false);

// Locates an executable on PATH (or a few well-known install locations for git/pwsh/bash).
wstring FindExe(const wstring& name);
const wstring& GitExe();
// git -C <cwd> with quotepath off and UTF-8 output.
wstring GitCmd(const wstring& args);
ProcResult Git(const wstring& cwd, const wstring& args, const string* input = nullptr);
void GitAsync(const wstring& cwd, const wstring& args, std::function<void(ProcResult)> done);
