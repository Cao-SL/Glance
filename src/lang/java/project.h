// What a Java file is compiled with: the module it belongs to (Maven, Gradle, or a plain folder), the modules that one
// uses, and the libraries behind both. Read from files only, nothing is run. Everything here depends on files outside of
// the workspace's index, so it is cached process-wide (by folder and time of the last write).
#pragma once
#include "library.h"

namespace lang::java {

struct Module {
  wstring dir;                   // its folder, lower case; empty: a file without a build
  std::vector<wstring> uses;     // the folders of the modules of this build it depends on, at any distance (lower case)
  std::vector<LibFile> libs;     // jars in the order they are looked at, the JDK last
  int release = 0;               // the version of the language, 0: not said
};

// The module a file in `dir` belongs to. `root`: the folder that is open; nothing above it is taken for a plain
// folder's libraries. Never nullptr. Looks at the disk at most every few seconds for the same folder.
std::shared_ptr<const Module> ModuleFor(const wstring& dir, const wstring& root);

struct Jdk {
  wstring home;
  int version = 0;
  LibFile file;
};
// The JDK for this version of the language (0: any): the same one, a later one, or the newest there is; one with sources
// goes before one without. Empty home: there is none.
Jdk FindJdk(int release);

void DropModules();
size_t ModuleCacheBytes();

// For tests: another user folder (.m2, .gradle, .jdks) and these JDKs only.
void SetPlaces(const wstring& userHome, const std::vector<wstring>& jdks);

}  // namespace lang::java
