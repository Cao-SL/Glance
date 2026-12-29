// Python: from the name of a module to a file, without running Python: the folders of the workspace, the virtual
// environment or interpreter that belongs to a file, and the declarations of typeshed for what has no source.
//
// Answers come from the file system and are kept, the ones that found nothing too. One Modules belongs to one root folder
// and is thrown away after some seconds (info.cpp): that is how it notices what was installed meanwhile.
#pragma once
#include "../frontend.h"

namespace lang::py {

struct Module {
  wstring stub;    // the .pyi, or empty
  wstring source;  // the .py, or empty
  wstring dir;     // a package without an __init__ file: only its folder
  explicit operator bool() const { return !stub.empty() || !source.empty() || !dir.empty(); }
  const wstring& Path() const { return stub.empty() ? source : stub; }
};

class Modules {
 public:
  explicit Modules(const wstring& root);
  // `name` as written in the file `from`: "a.b", "..x.y", ".".
  Module Resolve(const wstring& from, std::string_view name);
  // A module inside the package at `dir`.
  Module Sub(const wstring& dir, std::string_view name);
  // The names of the modules in a folder.
  std::vector<string> List(const wstring& dir);
  // The names an import can start with in a file.
  std::vector<string> Top(const wstring& from);
  // The .py a stub describes; empty when there is none.
  wstring SourceOf(const wstring& stub);
  bool IsLibrary(const wstring& path) const;
  bool IsTypeshed(const wstring& path) const;
  // The stub with the built-in names (builtins.pyi) for a file; empty without a typeshed.
  wstring Builtins(const wstring& from);

 private:
  struct Env {
    wstring lib;                 // the interpreter's Lib
    std::vector<wstring> sites;  // site-packages, the virtual environment's first
    wstring typeshed;            // the folder with the stubs of the standard library
    wstring extra;               // ... of other packages: a folder per distribution
  };
  std::shared_ptr<const Env> EnvOf(const wstring& file);
  std::shared_ptr<const Env> MakeEnv(const wstring& venv);
  const std::vector<wstring>& RootsOf(const wstring& dir);  // where the modules of the project start
  Module In(const wstring& dir, std::string_view name);
  bool Is(const wstring& path, bool dir);
  int Kind(const wstring& path);  // 0: not there, 1: a file, 2: a folder. The case of the name has to be right.
  struct Listing {
    std::unordered_map<wstring, char> names;
  };

  const wstring root_;
  mutable std::recursive_mutex mu_;  // (methods use each other)
  std::unordered_map<wstring, std::shared_ptr<const Listing>> dirs_;
  std::unordered_map<wstring, std::vector<wstring>> roots_;
  std::unordered_map<wstring, wstring> venvs_;  // folder -> the environment for it
  std::unordered_map<wstring, std::shared_ptr<const Env>> envs_;
  std::unordered_map<wstring, Module> found_;
  std::vector<wstring> dists_;                  // folders in Env::extra
  std::unordered_map<string, std::vector<wstring>> distOf_;  // top-level name -> folders with stubs
  bool listedDists_ = false;
};

// Where typeshed's declarations of the standard library are: a folder with builtins.pyi, or with "stdlib" in it. The
// function given to SetStubSource is called once, when a question first needs it, and may take a moment. Without one, a
// typeshed that comes with a tool in the environment (mypy, jedi, basedpyright) is used.
void SetStubFolder(const wstring& dir);
void SetStubSource(std::function<wstring()> get);
wstring StubFolder();
// For tests: the folder of the interpreter to use when a workspace has no environment of its own.
void SetInterpreter(const wstring& home);

}  // namespace lang::py
