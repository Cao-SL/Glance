// TypeScript / JavaScript: from what is written behind "from" to a file, and the options of a project (tsconfig.json).
//
// Answers come from the file system and are kept, the ones that found nothing too: a question must not probe the disk
// for what was asked a moment ago. One Modules belongs to one root folder, and is thrown away after some seconds
// (info.cpp), which is how it notices packages that were installed meanwhile; what was not there is looked for again
// sooner (kMissing).
#pragma once
#include "../frontend.h"

namespace lang::ts {

// JSON as configuration files have it: comments and trailing commas are let through.
struct Json {
  enum Kind : uint8_t { Null, Bool, Number, String, Array, Object } kind = Null;
  bool b = false;
  string s;  // String; Number as written
  std::vector<std::pair<string, Json>> v;  // Object, in order; Array (without names)
  const Json* Get(std::string_view key) const;
  static Json Parse(std::string_view text);  // what can not be read is left out
  static Json Load(const wstring& path);     // Null when there is no such file
};

// What matters of the compiler options for a file.
struct Options {
  wstring config;  // the tsconfig.json / jsconfig.json; empty: none
  bool strictNull = true, strict = true;
  bool interop = true;     // esModuleInterop: the default import of a CommonJS module is the module
  bool noLib = false;
  bool allTypes = true;    // every package in node_modules/@types is there; else only `types`
  std::vector<string> types;
  std::vector<string> lib;  // lower case, without "lib." and ".d.ts"; empty: by `target`
  string target;            // lower case, "" = the latest
  string jsxSource;         // jsxImportSource
  wstring baseUrl;
  std::vector<std::pair<string, std::vector<wstring>>> paths;  // pattern -> absolute patterns
  std::vector<wstring> rootDirs;
};

class Modules {
 public:
  explicit Modules(const wstring& root) : root_(root) {}
  // The absolute path of the file that `spec`, written in the file `from`, stands for; empty when there is none.
  // `require`: it stands in a require(), for packages that make a difference.
  wstring Resolve(const wstring& from, std::string_view spec, bool require);
  // A package of declarations: "node" for <reference types="node" />, or of the list `types`.
  wstring ResolveTypes(const wstring& from, std::string_view name);
  std::shared_ptr<const Options> OptionsOf(const wstring& file);
  // The folder with TypeScript's lib.*.d.ts: of the project's own typescript package, else LibFolder().
  wstring LibDir(const wstring& file);
  // The folders node_modules/@types from the file's folder upwards: the declaration files of the packages in there.
  std::shared_ptr<const std::vector<wstring>> AllTypes(const wstring& file);

 private:
  enum Want { Types, Any };  // only TypeScript and declarations / also JavaScript
  bool IsSource(const wstring& path);
  wstring AsFile(const wstring& path, Want want);
  wstring AsFolder(const wstring& path, Want want, bool require);
  wstring Local(const wstring& path, Want want, bool require) {
    wstring r = AsFile(path, want);
    return r.empty() ? AsFolder(path, want, require) : r;
  }
  wstring Package(const wstring& dir, std::string_view sub, Want want, bool require, bool source = false);
  wstring Exports(const Json& e, const wstring& dir, const string& sub, Want want, bool require);
  wstring Target(const Json& t, const wstring& dir, std::string_view star, Want want, bool require, int depth);
  bool CommonJs(const wstring& file);
  wstring Find(const wstring& from, const string& spec, bool require);
  std::shared_ptr<const Json> PackageJson(const wstring& dir);
  std::shared_ptr<const Options> Config(const wstring& path, int depth);
  void Packages();  // the packages of the workspace itself (monorepo)

  const wstring root_;
  std::recursive_mutex mu_;
  struct Place {
    wstring path;
    uint64_t at = 0;
  };
  std::unordered_map<wstring, Place> found_;                          // folder | spec -> path
  std::unordered_map<wstring, std::shared_ptr<const Json>> packages_;   // folder -> package.json (null: none)
  std::unordered_map<wstring, std::shared_ptr<const Options>> byDir_, configs_;
  std::unordered_map<wstring, wstring> libs_;
  std::unordered_map<wstring, std::shared_ptr<const std::vector<wstring>>> allTypes_;
  bool listed_ = false;
  std::unordered_map<string, wstring> own_;  // name -> folder
};

// Where TypeScript's own declarations of the language and the browser (lib.*.d.ts) are when a project has no
// typescript package: the folder given to SetLibFolder, else what the function given to SetLibSource returns (it is
// called once, the first time the folder is needed, and may take a moment), else empty (none).
wstring LibFolder();
void SetLibFolder(const wstring& dir);
void SetLibSource(std::function<wstring()> get);

}  // namespace lang::ts
