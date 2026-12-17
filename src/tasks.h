// Tasks: the build / test / run commands of the open folder (package.json scripts, Makefile targets, cargo, go,
// root scripts, .vscode/tasks.json, user tasks in .glance/tasks.json), run in their own terminal tabs.
#pragma once
#include "base.h"

struct StatusItem;

namespace tasks {
struct Task {
  wstring label, source, command, cwd;  // cwd: "" = the folder; may hold ${...} variables, like command
  wstring group;                         // "build", "test" or ""
  bool isDefault = false;                // the group's default task (.vscode/.glance "isDefault")
  wstring Key() const { return source + L"::" + label; }
};

void Init();  // once the terminal panel exists
// The tasks of a folder, in order of relevance (the project's own definitions first). Any thread.
std::vector<Task> Detect(const wstring& root);

void PickAndRun();                     // 任务: 运行任务...
void RunGroup(const wstring& group);   // 任务: 运行生成任务 / 运行测试任务
void Rerun();                          // the last task; none yet: the default build task (Ctrl+Shift+B)
void PickAndKill();                    // 任务: 终止任务...
void Configure();                      // opens .glance/tasks.json, created with a commented example
bool AnyRunning();
void AddStatusItems(std::vector<StatusItem>& items);  // running tasks, problems (⊗ 3  ⚠ 2)
// Problems found in the tasks' output (compiler errors, test failures, tracebacks: see problems.h)
void ShowProblems();          // 问题: 显示问题列表 (the current task's; an item shows all tasks')
void GoToProblem(int dir);    // F8 / Shift+F8: opens the next / previous problem
bool HasProblems();
wstring Remote(const wstring& arg);    // test hook: list | run <label> | rerun | state | kill <label> | text <label> | link <label>|<text>
                                       // | problems [label] | nextproblem | prevproblem | showproblems [all] | parse <file>
}  // namespace tasks
