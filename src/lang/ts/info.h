// TypeScript / JavaScript resolver: tables over Units, and what is kept between questions.
#pragma once
#include "flow.h"
#include "../workspace.h"
#include "modules.h"

#include <span>

namespace lang::ts {

// Beside a Unit: its declarations by parent and name. Nothing in it depends on a Workspace.
struct Info {
  std::shared_ptr<const Unit> u;
  wstring path;
  bool dts = false, js = false;
  bool module = false;   // it has imports or exports: what it declares is its own
  // Slices of `mem`, which copies share.
  std::span<const uint32_t> kidAt;  // children of decl d: kids[kidAt[d] .. kidAt[d + 1]); the last one is the file level
  std::span<const DeclId> kids;
  std::span<const DeclId> named;    // named declarations by (parent, name, id); file level: parent = size of decls
  std::span<const DeclId> locals;   // named ones that have a `visible`, and type parameters, by (name, id)
  std::span<const DeclId> spaces;   // namespaces with a body, and enums
  std::span<const Atom> atoms;      // by text
  std::shared_ptr<const std::vector<uint32_t>> mem;

  Info(std::shared_ptr<const Unit> unit, const wstring& path);
  bool Plain() const;  // a declaration file in which every type is written: nothing of it needs bodies
  Atom Find(std::string_view name) const;  // 0: the file does not have it
  struct Range {
    const DeclId *b, *e;
    const DeclId* begin() const { return b; }
    const DeclId* end() const { return e; }
    bool empty() const { return b == e; }
    size_t size() const { return (size_t)(e - b); }
  };
  Range Kids(DeclId d) const {
    const size_t i = d == kNone ? u->decls.size() : d;
    return {kids.data() + kidAt[i], kids.data() + kidAt[i + 1]};
  }
  Range Named(DeclId parent, Atom name) const;
  Range Locals(Atom name) const;
  size_t Bytes() const;
};

// A file parsed with bodies. Of a library's declaration file (Plain) it is only the stub once more (`light`): without
// expressions, the text left on disk (Ctx::Src). lib.dom.d.ts with bodies takes 15 MB, and nothing is in them.
struct Body : Info {
  std::shared_ptr<const string> text;  // light: null
  std::shared_ptr<const Info> of;      // the stub that toStub, toBody belong to
  bool light = false;
  enum Role : uint32_t { None = 0, Child = 1u << 30, Init = 2u << 30, Return = 3u << 30, Mask = 3u << 30 };
  std::vector<uint32_t> owner;   // per expression: what it is a part of, Role | id
  std::vector<ExprId> exprOf;    // per declaration: the Object / Lambda expression that is its value
  std::vector<DeclId> byPos;     // the declarations in text order, without the fields that "this.x = .." makes: they stand behind their class
  std::vector<DeclId> toStub, toBody;  // between this Unit and the stub; kNone: the other one does not have it
  std::unordered_map<Atom, std::vector<ExprId>> writes;  // assignments to a name (Name expressions), in text order

  std::unordered_map<Atom, std::vector<ExprId>> grown;   // name.push(..), name.unshift(..) and name[i] = .. (the Index), by the name

  Body(const Parsed& p, const wstring& path, std::shared_ptr<const Info> stub);
  explicit Body(std::shared_ptr<const Info> stub);  // light
  ExprId ExprOf(DeclId d) const { return d < exprOf.size() ? exprOf[d] : 0; }
  // The innermost declaration around a place that `want` takes; kNone: none.
  template <class F> DeclId Around(uint32_t pos, F&& want) const {
    const auto& ds = u->decls;
    auto it = std::upper_bound(byPos.begin(), byPos.end(), pos, [&](uint32_t p, DeclId d) { return p < ds[d].span.pos; });
    DeclId best = kNone;
    for (int back = 0; it != byPos.begin() && back < 6; back++) {
      DeclId c = *--it;
      while (c != kNone && !(ds[c].span.has(pos) && want(ds[c]))) c = ds[c].parent;
      if (c != kNone && (best == kNone || ds[c].span.len < ds[best].span.len)) best = c;
    }
    return best;
  }
  const Flow& Conditions() const;  // made when first asked for
  size_t BodyBytes() const;

 private:
  mutable std::once_flag once_;
  mutable Flow flow_;
};

// The declarations every file of a project sees without importing them: TypeScript's lib files and @types packages.
struct Globals {
  struct At {
    uint32_t file;  // in `files`
    DeclId decl;    // in its stub
  };
  std::vector<std::shared_ptr<const Info>> files;
  std::vector<char> lib;  // per file: one of lib.*.d.ts
  std::unordered_map<std::string_view, std::vector<At>> names, modules;  // modules: declare module "x"
  std::vector<std::pair<string, At>> wild;                                // declare module "*.svg"
  std::unordered_map<std::string_view, uint32_t> umd;                     // export as namespace X
};

namespace store {
// None of it belongs to a Workspace object: the editor makes a new one whenever a document changed. Infos and bodies are
// kept by path and are good as long as what they were made from is the same (the Unit's contents, the text); Modules
// by the root folder.
std::shared_ptr<Modules> ModulesOf(const Workspace& ws);
// The table of a file's stub; null when it can not be read. The file's Unit is asked for each time, except for library
// files, which are taken to be unchanged for some seconds, unless it is the file the question is about (`home`).
std::shared_ptr<const Info> InfoOf(const Workspace& ws, FileId file, const wstring& path, bool home = false);
std::shared_ptr<const Body> BodyOf(const Workspace& ws, FileId file, const wstring& path, std::shared_ptr<const Info> stub, bool home,
                                   const std::atomic<bool>* cancel);
// The current text of a file; null when it can not be read.
std::shared_ptr<const string> TextOf(const Workspace& ws, FileId file);
std::shared_ptr<const Globals> GlobalsOf(const Workspace& ws, Modules& m, const wstring& file, const Options& opt);
// For tests: what the caches hold, in bytes.
string Report();
void Clear();
}  // namespace store

}  // namespace lang::ts
