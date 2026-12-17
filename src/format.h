// Format Document / Format Selection / format on save, by the formatter the project itself uses
// (prettier, biome, clang-format, ruff, black, gofmt, rustfmt) or a command named in .glance/format.json.
// The formatter runs on a worker thread (text on stdin, result on stdout) inside a job object; the result is
// applied as one undo step, replacing only the lines that changed.
//
// Choosing the command yourself: .glance/format.json in the project (the nearest one walking up from the file
// wins), or [formatters] in glance.ini for every project. Keys are file patterns ("*.sql", matched on the file
// name, tried first) or language ids ("python"); the value is a command line that reads the text on stdin and
// writes the result to stdout, run by cmd.exe in the folder holding .glance (the workspace for glance.ini).
// "" turns formatting off for those files. Placeholders: ${file} ${fileBasename} ${fileDirname} ${fileExtname}
// ${workspaceFolder} (inserted as is: quote them, "${file}", when paths may contain spaces).
//   { "python": "black -q -", "*.sql": "sqlfluff fix -", "markdown": "" }
//   [formatters]
//   *.lua=stylua -
// Settings ([format] in glance.ini): onSave (false), onSaveTimeoutMs (3000: after it the file is saved
// unformatted), timeoutMs (20000: a formatter still running then is killed).
#pragma once
#include "doc.h"
#include "sci.h"

struct StatusItem;

namespace formatter {
// The formatter for a file, as found from its language and the project's configuration (any thread).
struct Spec {
  bool found = false;
  wstring name;     // "prettier", "clang-format", ... or "format.json" for a user command
  wstring exe;      // the program (empty for a shell command)
  wstring args;     // its arguments, quoted (without the range arguments)
  wstring shell;    // user command, run by cmd.exe (placeholders expanded)
  wstring cwd;      // where it runs: the folder of the configuration
  wstring reason;   // what made it the choice (the configuration file)
  int ranges = 0;   // range support: 0 none, 1 prettier offsets, 2 clang-format lines, 3 ruff line:col, 4 black lines
  bool configured = false;  // the project asks for a formatter (found or not)
  wstring missing;  // when not found: what was looked for, as a message for the user
  wstring CommandLine() const;  // for display
};
Spec Resolve(const wstring& path, const wstring& langId, const wstring& langName);
Spec ResolveFor(const Doc* d);  // cached for a short while

// commands (the active document)
void FormatDocument();
void FormatSelection();
void ToggleOnSave();
bool OnSaveEnabled();  // [format] onSave
// Whether 格式化选定内容 can run for d; `why` gets the reason when not.
bool SelectionSupported(const Doc* d, wstring* why);
// Save with format on save: true when the save was taken over (it happens once the formatter is done, or after
// the time budget); false: save the usual way (setting off, no formatter configured, not a file...).
bool SaveFormatted(const DocPtr& d);
void SaveAll();  // every dirty document, each formatted first where a formatter is configured

bool Busy(const Doc* d);
void AddStatusItems(std::vector<StatusItem>& items);  // running format, last failure

// Replaces the text of the document shown by `s` with `next` changing only the lines that differ, as one undo
// step; the caret and the scroll position follow the text. Returns the number of changed blocks (0: equal).
int ApplyMinimal(const Sci& s, std::string_view next);

// test hook: which [path] | doc | sel | save | state | cancel | apply <file> | mark <line> | marks | text
wstring Remote(const wstring& arg);
}  // namespace formatter
