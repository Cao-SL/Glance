// Language intelligence: the questions an editor asks, answered per language family from Units and a Workspace.
//
// Nothing is checked ahead of time. A question starts from one position in one file: the Ref under it is found in the
// file's bodies Unit, and only the chain that Ref needs is followed: scopes outwards, imports to other files' stubs,
// the type of the left side of a member access, the declaration that type names, its members and bases, and so on.
// Other files are read through their stubs; the bodies of another file are parsed only when the chain runs into
// something whose type is not written there (an initializer, a function's returned expressions).
//
// Rules for every implementation:
//  - Never a wrong single answer. When a name cannot be resolved for certain (an overload that the argument types do
//    not settle, a type from a library that is not there, dynamic code), give every candidate that fits what is
//    known, or nothing. A list of candidates the user picks from is fine; a confident jump to the wrong place is not.
//  - Bounded work: every chain has a depth limit and a visited set (types can be recursive, imports cyclic), and
//    `cancel` is checked while following it. A question about one position must not read the whole workspace:
//    look names up (DeclsNamed), do not scan.
//  - No state between questions except caches that are safe to drop, bounded in size and safe to use from several
//    threads. A Workspace object is immutable from the resolver's point of view; a new one may replace it at any
//    time, so caches are keyed by the Workspace they came from (or kept inside one question).
#pragma once
#include "workspace.h"

namespace lang {

struct Query {
  const Workspace* ws = nullptr;
  FileId file = kNone;
  uint32_t pos = 0;  // byte offset in the file's current text (Workspace::Bodies(file).text)
  const std::atomic<bool>* cancel = nullptr;
};

// A declaration an answer points at.
struct Target {
  FileId file = kNone;
  Span name;   // its name token in that file's current text (where the caret goes); may be empty for a nameless one
  Span whole;  // the whole declaration
  DeclKind kind = DeclKind::Variable;
  uint32_t flags = 0;
  // How it reads in a list, without its file: "Shop.Core.Repo<T>.Find(int id)", "function load(name, opts)".
  string label;
  // Members: the name to insert ("Find"), also for members that have no place in a file (file == kNone: declared in
  // library metadata). Other questions may leave it empty.
  string ident;
};

struct HoverInfo {
  Span token;   // the identifier asked about
  // What it is, in the language's own syntax, one declaration per line when there are several candidates:
  // "(local) var total: decimal", "public T? Repo<T>.Find(int id)", "(property) User.name?: string".
  // The type of a variable whose type is not written is the inferred one, when it could be inferred.
  string text;
  string doc;   // the documentation comment, as plain text (markers and XML / JSDoc tags tidied away); may be empty
};

struct Occurrence {
  FileId file = kNone;
  Span span;            // the identifier
  bool isDecl = false;  // the declaration itself (or one of them: partial types, overloads share nothing)
  bool write = false;   // assigned to at this place, when that is cheap to tell
};

class Semantics {
 public:
  virtual ~Semantics() = default;
  // Go to definition: the declaration(s) the identifier at q.pos refers to. On the name of a declaration: that
  // declaration (and its other parts: partial types, overload signatures with their implementation). On an import:
  // the declaration it brings in, or the file itself for a module specifier (Target with an empty name span at 0).
  // Empty when there is no identifier there or nothing is known.
  virtual void Definition(const Query& q, std::vector<Target>& out) const = 0;
  // Go to type definition: the declaration of the type of the thing at q.pos.
  virtual void TypeDefinition(const Query& q, std::vector<Target>& out) const = 0;
  // false when there is nothing to say.
  virtual bool Hover(const Query& q, HoverInfo& out) const = 0;
  // Every place that refers to the same declaration(s) as the identifier at q.pos, the declarations included.
  // Candidates come from Workspace::FilesMentioning; each is confirmed by resolving it (so a same-named member of
  // another type is not reported). Calls `found` as results come in, the current file first; stops when it returns
  // false. For a local, only the current file is looked at.
  virtual void References(const Query& q, const std::function<bool(const Occurrence&)>& found) const = 0;
  // The members that can follow the expression ending at q.pos - 1 (the caret is right after "expr."; in C and C++
  // also after "expr->" and "Scope::"), and with
  // q.pos not after a member access: the names visible at that position. For completion and for showing what a
  // type has. At most `limit`.
  virtual void Members(const Query& q, std::vector<Target>& out, size_t limit = 2000) const = 0;
  // Implementations / overrides of the type or member at q.pos (derived types, implementing members), and with
  // `up`: what it implements or overrides.
  virtual void Implementations(const Query& q, bool up, std::vector<Target>& out) const = 0;
  // Gives back the memory of what is kept between questions (the editor calls it when nothing was asked for a while).
  // Questions under way are not disturbed; the next ones build again what they need.
  virtual void DropCaches() const {}
};

// The resolver for the files a front end parses; nullptr when there is none yet.
const Semantics* SemanticsFor(const Frontend* fe);

// One function per language family, defined in its own folder.
const Semantics* CSharpSemantics();
const Semantics* TypeScriptSemantics();
const Semantics* CppSemantics();  // C and C++
const Semantics* PythonSemantics();
const Semantics* GoSemantics();
const Semantics* JavaSemantics();
const Semantics* RustSemantics();

}  // namespace lang
