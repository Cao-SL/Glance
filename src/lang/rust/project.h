// Rust: which crates there are, from files only: Cargo.toml, Cargo.lock, the folders of Cargo's registry and of the
// toolchain. No cargo is run.
//
// One Project belongs to the folder that is open. What it read it keeps, the things it did not find too, and looks at
// the files again after some seconds.
#pragma once
#include "../../base.h"
#include "parser.h"

namespace lang::rust {

// A value of a TOML file.
struct Toml {
  enum Kind : uint8_t { None, String, Bool, Other, Array, Table } kind = None;
  bool b = false;
  string s;
  std::vector<std::pair<string, Toml>> v;  // Table; Array (without names)
  const Toml* Get(std::string_view key) const;
  const Toml* At(std::initializer_list<const char*> path) const;
  std::string_view Str(std::string_view key) const {
    const Toml* t = Get(key);
    return t && t->kind == String ? std::string_view(t->s) : std::string_view();
  }
  static Toml Parse(std::string_view text);
};

struct Dep {
  string name;     // as the code writes it: with '_'
  string package;  // the package's own name
  string version, git;
  wstring path;    // of its folder
  std::vector<string> features;
  bool defaults = true, optional = false;
};

struct CrateTarget {
  enum Kind : uint8_t { Lib, Bin, Example, Test, Bench, Build } kind;
  string name;  // with '_'
  wstring path;
};

struct Package {
  wstring dir;
  string name, version;
  int edition = 2015;
  bool procMacro = false;
  std::vector<Dep> deps;
  std::vector<CrateTarget> targets;  // the library first
  std::vector<std::pair<string, std::vector<string>>> features;
  const CrateTarget* Lib() const { return !targets.empty() && targets[0].kind == CrateTarget::Lib ? &targets[0] : nullptr; }
};

struct Lock {
  struct Pkg {
    string name, version, source;
    std::vector<string> deps;  // "name", "name version", "name version (source)"
  };
  wstring dir;  // of Cargo.lock
  std::vector<Pkg> pkgs;  // by name
  const Pkg* Find(std::string_view name, std::string_view version) const;
};

// A crate: the module tree that starts at one file.
struct Crate {
  uint32_t id = 0;
  wstring root;
  string name;       // "serde_json", "crate" when it has none
  int edition = 2021;
  bool lib = false, std = false;  // std: one of the toolchain's
  std::shared_ptr<const Package> pkg;
  std::shared_ptr<const Lock> lock;
};

class Project {
 public:
  explicit Project(const wstring& root) : root_(root) {}
  uint64_t Id() const { return id_; }  // another one for each: crates are numbered anew

  // The package whose folder a file is in; null: none.
  std::shared_ptr<const Package> PackageOf(const wstring& file);
  // The crate that starts at a file: a target of a package, or whatever is there.
  uint32_t CrateAt(const wstring& file);
  // The crates of the package of a file, in the order they are asked whether the file is a part of them.
  std::vector<uint32_t> CratesOf(const wstring& file);
  std::shared_ptr<const Crate> Get(uint32_t id);
  // What a crate can name without declaring it: a dependency, its own package's library, core, alloc and std.
  uint32_t Extern(uint32_t crate, std::string_view name);
  void Externs(uint32_t crate, std::vector<std::pair<string, uint32_t>>& out);
  uint32_t Std(std::string_view name);  // "core", ...; kNone without the source of the standard library
  Tri Feature(uint32_t crate, std::string_view name);
  bool Exists(const wstring& file);  // kept for some seconds
  size_t Bytes();

  static std::shared_ptr<Project> For(const wstring& root);
  static void Drop();

 private:
  std::shared_ptr<const Package> Load(const wstring& dir);  // Cargo.toml in it with a [package]
  std::shared_ptr<const Toml> TomlAt(const wstring& path);
  std::shared_ptr<const Lock> LockFor(const wstring& dir);
  uint32_t MakeCrate(const wstring& file, const std::shared_ptr<const Package>& pkg, const CrateTarget* t, const std::shared_ptr<const Lock>& lock, bool std);
  wstring Folder(const Crate& from, const Dep& d);  // where the sources of a dependency are
  wstring Registry(std::string_view name, std::string_view version, std::string_view want);
  wstring GitFolder(std::string_view source, std::string_view name);
  wstring SysRoot();
  bool ExistsNow(const wstring& path);
  const std::unordered_map<string, Tri>& Features(const Crate& c);

  const wstring root_;
  std::recursive_mutex mu_;
  uint64_t born_ = NowMs();
  const uint64_t id_ = [] { static std::atomic<uint64_t> n{0}; return ++n; }();
  std::unordered_map<wstring, std::pair<bool, uint64_t>> exists_;
  std::unordered_map<wstring, std::shared_ptr<const Toml>> tomls_;
  std::unordered_map<wstring, std::shared_ptr<const Package>> packages_, byDir_;
  std::unordered_map<wstring, std::shared_ptr<const Lock>> locks_;
  std::deque<std::shared_ptr<const Crate>> crates_;
  std::unordered_map<wstring, uint32_t> byRoot_;
  std::unordered_map<string, uint32_t> externs_;  // "crate id|name"
  std::unordered_map<uint32_t, std::unordered_map<string, Tri>> features_;
  std::unordered_map<wstring, std::vector<uint32_t>> cratesOf_;
  bool listed_ = false;
  std::unordered_map<string, std::vector<std::pair<string, wstring>>> registry_;  // name -> version, folder
  bool sysKnown_ = false;
  wstring sys_;
};

}  // namespace lang::rust
