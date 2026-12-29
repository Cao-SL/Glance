// Which folder an import path stands for, and which files of a folder are built together: go.mod, go.work, vendor, the
// module cache, GOROOT and build constraints, all read from files (nothing is run). Everything here depends on files
// outside the index, so it is cached process-wide and shared by all workspaces; DropProjects gives it back.
#pragma once
#include "../../base.h"

namespace lang::go {

// What build constraints are measured against: windows/amd64, or, for a file that is not built there, the nearest
// configuration it is built in.
struct Context {
  string os = "windows", arch = "amd64";
  bool cgo = false;
  string tag;           // one more tag that is set, for a file that asks for it ("integration")
  bool alone = false;   // "ignore": the file is a program of its own
  wstring root;         // GOROOT: says which version it is and which experiments are on
  int go = 0;           // the version (1.x) when it is another one
  string Key() const { return os + "/" + arch + (cgo ? "+c" : "") + "+" + tag + "+" + std::to_string(go) + Narrow(root); }
};
// Whether the name of a file (foo_windows_amd64.go) lets it be built.
bool NameFits(const Context& c, std::wstring_view name);
// Whether a //go:build line (or // +build lines) does; an empty one does.
bool ConstraintFits(const Context& c, std::string_view constraint);
// The configuration to look at a file in.
Context ContextFor(const wstring& name, std::string_view constraint, const wstring& root);

struct ModFile;

// What imports mean for the files of a module, of a workspace of modules (go.work), or of GOROOT.
class Build {
 public:
  wstring goroot;    // "D:\Go", empty: not found
  bool std = false;  // the files of GOROOT itself
  // The folder of the package; empty when it is not on this machine. `dir`: of the importing file.
  wstring Resolve(std::string_view import, const wstring& dir) const;
  // The import path of the package in a folder; empty when it is not known. Only for showing it.
  string PathOf(const wstring& dir) const;

 private:
  friend struct Builds;
  struct Root {
    string path;      // of the module
    wstring dir;
    string version;   // empty: a module that is worked on, or a replacement by a folder
  };
  wstring Look(std::string_view import, const wstring& dir) const;
  std::vector<Root> mains_, deps_;
  wstring vendor_;
  std::vector<wstring> gopath_;
  wstring cache_;     // GOMODCACHE
  struct Seen {
    wstring dir;
    uint64_t at;
  };
  mutable std::mutex mu_;
  mutable std::unordered_map<string, Seen> seen_;
  std::vector<std::pair<wstring, uint64_t>> stamps_;  // the files it was made from
};

// For the files in `dir`; `root`: the workspace folder (its module decides about versions when the file is in a library).
std::shared_ptr<const Build> BuildFor(const wstring& dir, const wstring& root);

// The .go files of a folder, by name, those that begin with _ or . left out. Listed again after some seconds, or with
// `stable` (a library) after a minute.
struct Listed {
  wstring name;
  uint64_t size = 0, time = 0;
};
std::shared_ptr<const std::vector<Listed>> GoFiles(const wstring& dir, bool stable);
// The name in the package clause of the files in the folder, tests and programs of their own left aside.
string PackageName(const wstring& dir, bool stable);

void DropProjects();

}  // namespace lang::go
