// Language intelligence: the data model shared by the language front ends (parsers), the index and the resolver.
//
// A front end turns the UTF-8 text of one file into a Unit: flat arrays that refer to each other by index, so that a
// Unit can be written to disk and read back as it is. Nothing in a Unit is resolved: a name is the identifier as
// written, a type is the type expression as written. What a name means is worked out later, on demand, by the
// resolver, which reads the Units of other files from the index. That is what keeps the index cheap: no file is ever
// checked as a whole, only the chain a question needs is followed.
//
// A Unit has two parts:
//  - the declarations: decls, types, imports and idents. This part goes into the index for every file of the
//    workspace ("stub"). It must be complete whatever the options are.
//  - the bodies: exprs and refs (and the locals among the decls). Only made with ParseOptions::bodies, for the files
//    being looked at: the open documents and the files a question leads into. Never stored.
//
// All positions are byte offsets into the UTF-8 text that was parsed. Lines and columns are computed by the caller.
#pragma once
#include "../base.h"

namespace lang {

constexpr uint32_t kNone = 0xFFFFFFFF;  // "no index"

using Atom = uint32_t;    // index into Unit::atoms; 0 is the empty string ("no name")
using DeclId = uint32_t;  // index into Unit::decls, or kNone
using TypeId = uint32_t;  // index into Unit::types; 0 is "not written / unknown" (types[0] is a TypeKind::None node)
using ExprId = uint32_t;  // index into Unit::exprs; 0 is "none" (exprs[0] is an ExprKind::None node)

struct Span {
  uint32_t pos = 0, len = 0;
  uint32_t end() const { return pos + len; }
  bool has(uint32_t p) const { return p >= pos && p < pos + len; }
  bool empty() const { return len == 0; }
};

// A run of consecutive entries in Unit::lists.
struct List {
  uint32_t first = 0, count = 0;
};

// ---------------------------------------------------------------- declarations
enum class DeclKind : uint8_t {
  Namespace,    // C# namespace, TS namespace / module block, C++ namespace, Java / Go package
  Class,
  Struct,       // C# struct and record struct, C / C++ / Go / Rust struct
  Interface,    // also Rust trait, Go interface
  Enum,
  EnumMember,
  TypeAlias,    // TS type X = ..., C# using X = ..., typedef / using in C++
  Delegate,     // C# delegate: its type is the return type, its children are the parameters
  Function,     // free function (also a local function, with DeclFlag::Local)
  Method,
  Constructor,
  Destructor,
  Operator,     // operator overloads and conversion operators
  Property,     // C# property, TS / JS accessor (get / set), object literal member
  Indexer,      // C# this[...], TS index signature
  Event,
  Field,        // member variable
  Variable,     // variable outside any function: module level, namespace level
  Param,        // parameter of the enclosing function / method / delegate / lambda
  TypeParam,    // generic parameter of the enclosing declaration
  Local,        // variable inside a function: locals, pattern variables, loop variables, catch variables
  Macro,
  Object,       // an anonymous type: object type literal { a: T }, object literal value, anonymous class
  Label,        // a statement label (F_Local; visible: the function it is in). Referred to by ExprKind::Label.
};

enum DeclFlag : uint32_t {
  F_Static = 1 << 0,
  F_Abstract = 1 << 1,
  F_Virtual = 1 << 2,
  F_Override = 1 << 3,
  F_Readonly = 1 << 4,       // const, readonly, final
  F_Async = 1 << 5,
  F_Exported = 1 << 6,       // visible outside its file (ES export, public / internal top-level type, ...)
  F_DefaultExport = 1 << 7,  // ES "export default", CommonJS "module.exports =", TS "export ="
  F_Partial = 1 << 8,        // one of several declarations of the same thing (C# partial, TS merged interface)
  F_NoBody = 1 << 9,         // declaration only: prototype, abstract / interface member, ambient "declare"
  F_Extension = 1 << 10,     // C# extension method (first parameter has "this")
  F_Optional = 1 << 11,      // optional parameter / member (x?: T, default value)
  F_Rest = 1 << 12,          // params T[] / ...rest
  F_Getter = 1 << 13,
  F_Setter = 1 << 14,
  F_Private = 1 << 15,
  F_Protected = 1 << 16,
  F_Internal = 1 << 17,      // C# internal / file; neither private nor protected nor internal = public
  F_Local = 1 << 18,         // only visible inside a function: locals, parameters, local functions and types
  F_Implicit = 1 << 19,      // not written as such: record properties, the variable behind "export default <expr>"
  F_Generator = 1 << 20,
  F_Ref = 1 << 21,           // ref / out / in parameter, ref local
  F_Sealed = 1 << 22,
  F_Record = 1 << 23,        // C# record (kind Class or Struct)
  F_Ambient = 1 << 24,       // from a declaration file (.d.ts) or under "declare"
  F_Const = 1 << 25,         // compile-time constant (C# const, enum-like TS "const enum")
};

struct Decl {
  DeclKind kind = DeclKind::Variable;
  uint32_t flags = 0;
  Atom name = 0;            // 0 for an anonymous declaration (Object, a lambda's parameter list has named Params)
  DeclId parent = kNone;    // the enclosing declaration; kNone at file level. A parent always comes before its children.
  Span nameSpan;            // the name token (empty for anonymous / implicit declarations)
  Span span;                // the whole declaration: modifiers and attributes to the end of the body
  Span body;                // { ... } of a type / namespace / function, the expression of an arrow body; empty if none
  Span doc;                 // the documentation comment in front of it (/// lines, /** */); empty if none
  // Where the name can be used, for declarations with F_Local only: the scope the language gives it. C#: a local from
  // its declaration to the end of its block. JS / TS: the whole block for let / const / class (a closure may use a
  // name declared further down), the whole function for a hoisted "var" or function. A parameter: the whole
  // function, or the whole declaration when there is no body. Empty for everything else.
  Span visible;
  // The type as written: of a variable / field / property / parameter; the return type of a function / method /
  // delegate / operator / indexer; the target of a TypeAlias; the underlying type of an Enum. 0 when not written:
  // then `init`, or the function's `returns`, says where it comes from.
  TypeId type = 0;
  // Types: the base class and the implemented interfaces, in source order (TypeIds). TypeParam: its constraints.
  // A member that implements an interface member explicitly (C# "T I.M()"): the interface.
  List bases;
  // The expression the value comes from when no type is written (bodies only): the initializer of a variable / field /
  // local, the default value of a parameter, the value of an enum member. See ExprKind::Element and friends for
  // loop variables and destructuring. A class whose base is not a type but an expression (a mixin: "extends f(B)"):
  // that expression. 0 when there is none.
  ExprId init = 0;
  // Functions (bodies only): the expressions of its return statements, or the expression of an arrow body (ExprIds).
  // Generators: the yielded expressions.
  List returns;
  // Param of a lambda whose type is not written: the Lambda expression it belongs to and its position in it. The
  // resolver takes the type from what the lambda is passed to.
  ExprId lambda = 0;
  uint16_t paramIndex = 0;  // Param / TypeParam: position among its siblings (0-based)
};

// ---------------------------------------------------------------- types
enum class TypeKind : uint8_t {
  None,          // types[0]
  Prim,          // a built-in type keyword: int, string, number, void, bool, object, any, unknown, never, ... (name)
  Name,          // an identifier: Foo, or Foo<A, B> with the arguments in `args` (name)
  Qualified,     // a.Foo / a::Foo: `a` is the left side (a Name or Qualified type), name the right; `args` as for Name
  Array,         // a[] (any rank), a* in a C# unsafe context is Pointer
  Pointer,       // a*
  Ref,           // a&, ref a
  Nullable,      // a?
  Tuple,         // (A, B) / [A, B]: `args`
  Function,      // (p: A, q: B) => R / Func-like written types: `args` are the parameter types, `a` the result;
                 // `decl`, when the parameters have names, is a Function Decl (F_Implicit, F_NoBody) holding them
  Union,         // A | B: `args`
  Intersection,  // A & B: `args`
  Object,        // an inline object type { ... }: `decl` is its Decl (kind Object) whose children are the members
  Literal,       // a literal type: "abc", 42, true (name holds the text as written)
  TypeOf,        // typeof x.y: `a` is a Name / Qualified type node naming the value
  KeyOf,         // keyof a
  Index,         // a[b]
  Other,         // anything else (conditional, mapped, template literal types, ...): the types inside are in `args`
  Named,         // a named tuple element: (int Count, string Name) / [count: number]: name, nameSpan, `a` the type
  Import,        // TS import("module"): name is the module specifier, nameSpan the specifier with its quotes.
                 // import("m").A.B is Qualified over it.
  Predicate,     // TS "x is T" / "asserts x is T" / "asserts x": name and nameSpan are the parameter (or "this"),
                 // `a` the type (0 when not written). As a value it is a boolean.
};

struct Type {
  TypeKind kind = TypeKind::None;
  Atom name = 0;
  TypeId a = 0, b = 0;
  List args;            // TypeIds
  DeclId decl = kNone;  // Object; Function (optional)
  Span span;            // the whole type expression
  Span nameSpan;        // the identifier token of a Name / Qualified / Named / Predicate type, the specifier of Import
};

// ---------------------------------------------------------------- imports
enum class ImportKind : uint8_t {
  Namespace,   // C# "using N;", Java "import p.*;": everything in `module` is visible by its own name
  Static,      // C# "using static N.T;": the static members of the type `module`
  Alias,       // C# "using X = N.T;" (alias = X, module = N.T). A generic alias target also has `type`.
  Named,       // import { name as alias } from "module"   (alias = name when not renamed)
  Default,     // import alias from "module"
  All,         // import * as alias from "module"; also: const alias = require("module"), import alias = require(..)
  Side,        // import "module"
  Reexport,    // export { name as alias } from "module"; with name = 0: export * from "module" (alias: "* as alias")
  ExportName,  // export { name as alias };   (no module: a local declaration under another name)
  Include,     // #include "module" / <module>
};

enum ImportFlag : uint32_t {
  I_TypeOnly = 1 << 0,  // import type / export type
  I_Global = 1 << 1,    // C# global using
  I_System = 1 << 2,    // #include <...>
  I_Dynamic = 1 << 3,   // import("module") / a require() that is not at the top of the file
};

struct Import {
  ImportKind kind = ImportKind::Namespace;
  uint32_t flags = 0;
  Atom module = 0;       // the namespace / the module specifier as written, without quotes
  Atom name = 0;         // the name imported from it
  Atom alias = 0;        // the local name it gets (what the rest of the file writes)
  DeclId scope = kNone;  // the Namespace declaration it is written in; kNone: the whole file
  TypeId type = 0;       // Alias: the target as a type expression
  Span span;             // the whole directive
  Span moduleSpan;       // the specifier (a click on it opens the file)
  Span nameSpan;         // the imported name
  Span aliasSpan;        // the local name (equal to nameSpan when not renamed)
};

// ---------------------------------------------------------------- expressions (bodies)
enum class ExprKind : uint8_t {
  None,       // exprs[0]
  Name,       // an identifier used as a value or a type in an expression (name, nameSpan)
  Member,     // a.name, a?.name, a->name, a::name, a!.name (a, name, nameSpan)
  Call,       // a(args): `a` is the callee, `targs` the explicit type arguments
  New,        // new T(args): `type` is T; `decl` when it has an anonymous class body / is "new { ... }"
  Index,      // a[args]
  Literal,    // `lit` says which; name holds the text of a string / number literal when it is short (<= 64 bytes)
  Lambda,     // a lambda / arrow function / anonymous function / anonymous delegate: `decl` is its Function Decl
              // (F_Local, name 0) whose children are the Params; the body's result is in that Decl's `returns`
  This,
  Base,       // base / super
  Cast,       // (T)a, a as T, <T>a, a satisfies T, T(a) where that is a conversion: `type` is T
  Is,         // a is T / a instanceof T / typeof-style checks: the result is a boolean; `type` is T when written
  Await,      // await a
  Unary,      // op a / a op: the result has a's type, except "!" (boolean) and typeof (string)
  Binary,     // a op b: `op` tells the resolver how to type it
  Cond,       // a ? b : c
  Assign,     // a = b and the compound assignments: the result has a's type
  Array,      // [args] / new[] { args } / collection expressions: an array of the elements' type
  Object,     // { ... } object literal / anonymous object: `decl` is its Decl (kind Object). A class expression
              // (const X = class { }): `decl` is its Decl of kind Class.
  Tuple,      // (args)
  Element,    // not written: "one element of a", for the variable of foreach / for-of / LINQ range variables
  Key,        // not written: "one key of a" (for-in)
  Spread,     // ...a / a spread element
  Typeof,     // typeof(T) / T.class: `type`
  Default,    // default / default(T): `type` when written
  Tag,        // a JSX element: `a` is the tag (Name or Member; a lower-case intrinsic tag is a Name too), `args` the
              // attribute values (each an Assign whose `a` is a Name of the attribute and `b` the value) and children
  Template,   // a template string / interpolated string with holes: `args` are the hole expressions; a string
  Other,      // anything else: its sub-expressions are in `args`, so that the names inside stay reachable
  DeclValue,  // not written: "the value of the declaration `decl`" (the nameless parameter a destructuring pattern
              // stands for, so that the names it binds can say where their values come from)
  NamedArg,   // name: value in an argument list (C#): name and nameSpan are the parameter's name, `a` the value. It
              // stands in the Call's `args` where the argument is written. Also a named element of a tuple value,
              // (a: 1, b: 2), in the Tuple's `args`.
  OutArg,     // "out var x" / "out T x" as an argument: `decl` is the Local it declares, `a` the Call / New / Index it
              // is an argument of. It is in that expression's `args`, where its place says which parameter gives
              // the type, or inside a NamedArg there, whose name says it. The Local's `init` is this expression
              // when its type is not written.
  Switch,     // a switch expression: `a` is the value switched on, `args` the results of the arms (the patterns and
              // guards go into an Other node in `b`, so that the names in them stay reachable)
  Attribute,  // [Name(args)] / @Name(args) on a declaration: `type` is the name as written (the resolver also tries
              // it with "Attribute" appended), `args` the arguments
  Label,      // the label named by break / continue / goto: name, nameSpan
};

enum class Lit : uint8_t { None, String, Number, Bool, Null, Char, Regex, Undefined };

enum class Op : uint8_t {
  None,
  Arith,      // + - * / % ** << >> & | ^ : the type of the operands
  Compare,    // == != < > <= >= === !== in: boolean
  Logical,    // && || : the type of the right side (a union with the left for ||)
  Coalesce,   // ?? : the type of the left side without its null, or the right side
  Comma,      // , : the right side
  Range,      // .. : a range
  Not,        // ! : boolean
  Other,
};

struct Expr {
  ExprKind kind = ExprKind::None;
  Lit lit = Lit::None;
  Op op = Op::None;
  Atom name = 0;
  ExprId a = 0, b = 0, c = 0;
  List args;            // ExprIds
  List targs;           // TypeIds: explicit type arguments of a Call / New / Name
  TypeId type = 0;
  DeclId decl = kNone;
  Span span;            // the whole expression
  Span nameSpan;        // Name / Member: the identifier token
};

// ---------------------------------------------------------------- references (bodies)
// Every identifier token a click can land on, in text order: this is how a position in the text is turned into
// something to resolve, and what "find references" walks through.
enum class RefKind : uint8_t {
  Decl,    // the name of a declaration (id: DeclId)
  Expr,    // the identifier of a Name / Member / NamedArg / Label expression (id: ExprId)
  Type,    // the identifier of a Name / Qualified / Named / Predicate type, the specifier of Import (id: TypeId)
  Import,  // the name or alias of an import, or its module specifier (id: index into Unit::imports)
};

struct Ref {
  Span span;
  RefKind kind = RefKind::Expr;
  uint32_t id = 0;
};

// ---------------------------------------------------------------- the unit
struct Unit {
  std::vector<string> atoms;     // atoms[0] == ""; each string once
  std::vector<Decl> decls;       // parents before children; otherwise in text order
  std::vector<Type> types;       // types[0] is None
  std::vector<Import> imports;   // in text order
  std::vector<uint32_t> lists;   // the storage behind every List
  // Every distinct identifier the file contains, in code (not in comments or strings), as atoms, sorted by atom
  // value, each once. The index uses it to find the files that can mention a name.
  std::vector<Atom> idents;
  // bodies
  std::vector<Expr> exprs;       // exprs[0] is None
  std::vector<Ref> refs;         // sorted by span.pos, not overlapping
  bool bodies = false;           // exprs / refs / locals are there
  // Something could not be parsed and was skipped. The Unit is still valid and holds what was understood.
  uint32_t errors = 0;

  Unit() { Clear(); }
  void Clear();
  std::string_view Str(Atom a) const { return atoms[a]; }
};

// Building a Unit: interns names and appends lists.
class Builder {
 public:
  explicit Builder(Unit& u);
  Atom Intern(std::string_view s);
  List AddList(const std::vector<uint32_t>& ids);
  // Sorts and dedupes idents, sorts refs. Call once at the end.
  void Finish();
  Unit& u;

 private:
  struct Hash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const { return std::hash<std::string_view>()(s); }
  };
  std::unordered_map<string, Atom, Hash, std::equal_to<>> map_;
};

// Checks every rule above against the text the Unit was parsed from (indices in range, parents first, spans inside
// the text, name spans holding the name, refs sorted and matching what they point at, lists inside `lists`, atoms
// unique, nothing of the bodies without Unit::bodies, ...). Returns "" when the Unit is well formed, else the first
// problems found, one per line.
string Validate(const Unit& u, std::string_view text);
// A readable listing for tests: imports, declarations (indented by nesting) with their types, and with bodies every
// reference with what it points at. Positions are shown as line:column (both 1-based, the column in bytes).
string Dump(const Unit& u, std::string_view text);

}  // namespace lang
