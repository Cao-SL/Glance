// How a C or C++ file is built, as far as the resolver needs to know: where its #includes are looked for and which
// macros the build defines. Read from what the project has (compile_commands.json, .vcxproj, CMakeLists.txt, ...),
// else guessed from the folders; the compiler's and the SDK's own folders are found on this machine. Nothing is run:
// no compiler, no build tool, no other process.
//
// Every function may be called from any thread (the resolver asks from worker threads) and answers from memory after
// the first time; what is kept is bounded and can be dropped at any time.
#pragma once
#include "../../base.h"

namespace lang::cpp {

struct Config {
  enum class Source { Guess, CompileCommands, Vcxproj, CMake, Other };
  Source source = Source::Guess;
  wstring from;  // the file it was read from (compile_commands.json, x.vcxproj, CMakeLists.txt); empty for a guess

  // Absolute folders, in the order they are searched.
  std::vector<wstring> quoteDirs;   // for "x.h" only, after the folder of the including file (-iquote)
  std::vector<wstring> dirs;        // for "x.h" and <x.h> (-I, /I, AdditionalIncludeDirectories)
  std::vector<wstring> systemDirs;  // after `dirs`: -isystem, /external:I, and the compiler's, the C library's and
                                    // the SDK's own folders
  std::vector<wstring> forced;      // files included in front of every file (/FI, -include), absolute

  // -D / /D / PreprocessorDefinitions in order, -U applied: the name with its parameters as written ("NDEBUG",
  // "F(x)") and what it stands for ("1" when nothing was given). Not the compiler's built-in macros.
  std::vector<std::pair<string, string>> defines;

  int standard = 0;  // 11, 14, 17, 20, 23, 26 of C++ or (c) of C; older ones: 3 (C++98/03), 9 (C99), 1 (C89/90), so
                     // that "standard >= 11" holds; "latest" is 23; 0 = not said
  bool c = false;    // compiled as C (by its extension, -x c, /TC)
};

// The configuration of `file` (an absolute path) in the workspace whose root folder is `root`. Never null: a guess
// when the project says nothing about the file. A header takes the configuration of a source file that is likely to
// include it (see project.cpp). The same object is returned for files that are built alike, so it is cheap to keep and
// to compare.
std::shared_ptr<const Config> ConfigFor(const wstring& root, const wstring& file);

// The absolute path of the file that `#include "name"` (angled: `#include <name>`) written in `fromFile` names:
// the folder of `fromFile` first when not angled, then the folders of `cfg` in order. Empty when there is none.
// `name` is as written between the quotes or brackets (either kind of slash, may contain ..).
wstring FindInclude(const Config& cfg, const wstring& fromFile, std::string_view name, bool angled);

// Gives back what is kept in memory; the next question reads the project again.
void DropProjectCaches();

}  // namespace lang::cpp
