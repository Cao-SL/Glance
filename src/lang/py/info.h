// Python resolver: tables over Units, and what is kept between questions.
#pragma once
#include "../workspace.h"
#include "modules.h"

#include <span>

namespace lang::py {

struct Range {
  const uint32_t *b = nullptr, *e = nullptr;
  const uint32_t* begin() const { return b; }
  const uint32_t* end() const { return e; }
  bool empty() const { return b == e; }
  size_t size() const { return (size_t)(e - b); }
};

// Beside a Unit: its declarations by parent and name, its imports by scope and name. Nothing in it depends on a Workspace.
struct Info {
  std::shared_ptr<const Unit> u;
  wstring path;
  bool package = false;  // an __init__ file
  bool pyi = false;
  std::vector<uint32_t> kidAt;  // children of decl d: kids[kidAt[d] .. kidAt[d + 1]); the last one is the file level
  std::vector<DeclId> kids;
  std::vector<DeclId> named;    // named declarations by (parent, name, id); file level: parent = size of decls
  std::vector<uint32_t> imports;  // those that bind a name, by (scope, alias, id)
  std::vector<uint32_t> stars;    // from m import *
  std::vector<uint32_t> all;      // the names of __all__; ends with kNone when there are unknown ones
  std::vector<DeclId> importIn;   // per import: the function or class around it, kNone: the file
  std::vector<DeclId> scopes;     // functions, lambdas and classes with a body, by its start
  std::vector<Atom> atoms;        // by text

  Info(std::shared_ptr<const Unit> unit, const wstring& path);
  Atom Find(std::string_view name) const;  // 0: the file does not have it
  Range Kids(DeclId d) const {
    const size_t i = d == kNone ? u->decls.size() : d;
    return {kids.data() + kidAt[i], kids.data() + kidAt[i + 1]};
  }
  Range Named(DeclId parent, Atom name) const;
  Range Imports(DeclId scope, Atom alias) const;
  DeclId ScopeAt(uint32_t pos) const;  // the innermost function, lambda or class whose body has the place; kNone: the file
  size_t Bytes() const;
};

struct Write {
  uint32_t pos;    // of the name
  ExprId target;
  ExprId value;    // 0: not known
};

// A file parsed with bodies.
struct Body : Info {
  std::shared_ptr<const string> text;
  std::shared_ptr<const Info> of;  // the stub's
  enum Role : uint32_t { Child = 1u << 30, Init = 2u << 30, Return = 3u << 30, Mask = 3u << 30 };
  std::vector<uint32_t> owner;             // per expression: what it is a part of, Role | id; 0: a statement
  std::vector<DeclId> toStub, toBody;      // between this Unit and the stub; kNone: the other one does not have it
  std::vector<std::pair<Atom, Write>> writes;  // what binds a name again, by (name, place)
  std::vector<ExprId> guards;              // "if", "loop", "try", "case", "rest": by place
  std::vector<std::pair<DeclId, ExprId>> attributes;  // decorators, by declaration
  std::vector<std::pair<uint64_t, bool>> outer;       // (scope, name) under "global" (true) or "nonlocal"
  std::vector<std::pair<Span, ExprId>> firsts;        // comprehensions: where the first iterable is
  std::vector<ExprId> byEnd;               // expressions by their end: what stands in front of a '.'

  Body(const Parsed& p, const wstring& path, std::shared_ptr<const Info> stub);
  std::span<const std::pair<Atom, Write>> Writes(Atom a) const;
  std::span<const std::pair<DeclId, ExprId>> Attributes(DeclId d) const;
  size_t BodyBytes() const;
};

namespace store {
// None of it belongs to a Workspace object: the editor makes a new one whenever a document changed. Infos and bodies are
// kept by path and are good as long as what they were made from is the same (the Unit's contents, the text); Modules by
// the root folder.
std::shared_ptr<Modules> ModulesOf(const Workspace& ws);
std::shared_ptr<const Info> InfoOf(const Workspace& ws, FileId file, const wstring& path, bool library);
std::shared_ptr<const Body> BodyOf(const Workspace& ws, FileId file, const wstring& path, std::shared_ptr<const Info> stub, const std::atomic<bool>* cancel);
// For tests: what the caches hold.
string Report();
void Clear();
}  // namespace store

}  // namespace lang::py
