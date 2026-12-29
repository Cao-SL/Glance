// What names and expressions of Go code mean. A Binder lives for one question (or for the files of one search): it holds
// the files it had to look at, and everything it found out about them. Nothing is worked out before it is asked for.
//
// Types are nodes that exist once each (made by Make), so the same type is the same pointer; only struct and
// interface types written in place are compared by what is in them (Identical).
#pragma once
#include <unordered_set>

#include "../sema.h"
#include "pkgs.h"

namespace lang {
const Frontend* GoFrontend();
}

namespace lang::go {
using sv = std::string_view;

struct Src;
// One of the two Units of a file: the declarations only, or everything.
struct View {
  Src* src = nullptr;
  const Unit* u = nullptr;
  bool full = false;
  mutable bool sorted = false;
  mutable std::vector<std::pair<Atom, DeclId>> locals;  // F_Local ones with a place where they are visible
};

// A declaration. In the stub of its file if it is there (Binder::Canon), so two are the same if they are equal.
struct Sym {
  const View* v = nullptr;
  DeclId d = kNone;
  explicit operator bool() const { return v != nullptr; }
  bool operator==(const Sym&) const = default;
  const Decl& D() const { return v->u->decls[d]; }
  sv Name() const { return v->u->Str(D().name); }
};

struct Pkg;
struct CSide;  // what a file with import "C" sees of C (cgo.cpp)
struct CSideFree {
  void operator()(CSide* c) const;
};
struct CDecl {
  CSide* side = nullptr;         // where the names in it are looked up
  std::optional<int64_t> value;  // of a constant
  string text, doc;              // what a macro stands for; the comment
};
struct Src {
  FileId id = kNone;
  wstring path, dir;
  std::shared_ptr<const Unit> unit;
  Parsed parsed;
  bool noFull = false;        // tried
  View stub, full;
  std::vector<DeclId> up, down;  // full -> stub (kNone: only in the bodies), stub -> full
  Pkg* pkg = nullptr;
  std::vector<ExprId> literal;   // by ExprId: the composite literal a key or an element without a type stands in
  bool test = false;
  std::unique_ptr<CDecl> c;      // it is not a file but one declaration of C, written down as one of Go
  sv Package() const { return stub.u->decls.empty() ? sv() : stub.u->Str(stub.u->decls[0].name); }
};

// The files that make up a package together.
struct Pkg {
  wstring dir;
  string name;
  bool tests = false;
  std::shared_ptr<const Table> table, all;  // all: with the files that are not built here
  std::vector<Src*> srcs;                   // by index in table
  std::optional<string> path;
  std::optional<std::vector<std::pair<string, Sym>>> aliases;  // names of types that methods are declared with
};

enum class TK : uint8_t { Unknown, Basic, Named, Pointer, Slice, Array, Map, Chan, Func, Struct, Interface, Tuple, Param };
enum Basic : uint8_t {
  B_Bool, B_Int, B_Int8, B_Int16, B_Int32, B_Int64, B_Uint, B_Uint8, B_Uint16, B_Uint32, B_Uint64, B_Uintptr,
  B_Float32, B_Float64, B_Complex64, B_Complex128, B_String, B_Pointer,  // unsafe.Pointer
  B_UBool, B_UInt, B_URune, B_UFloat, B_UComplex, B_UString, B_UNil,     // untyped constants
  B_Count
};

struct Env;
struct Ty {
  TK k = TK::Unknown;
  uint8_t b = 0;                   // Basic; Chan: 0 both, 1 receive only, 2 send only; Func: 1 variadic
  const Ty* e = nullptr;           // the element
  const Ty* key = nullptr;         // Map
  std::vector<const Ty*> args;     // Named: type arguments; Func: parameters; Tuple
  std::vector<const Ty*> res;      // Func: results
  int64_t len = -1;                // Array: -1 when it is not known
  Sym sym;                         // Named, Param: the declaration; Struct, Interface: its body; Func: when it is generic
  const Env* env = nullptr;        // Struct, Interface: what the type parameters in there stand for
};
// What type parameters stand for.
struct Env {
  std::vector<std::pair<Sym, const Ty*>> to;
};

enum class VK : uint8_t { None, Value, Type, Package, Builtin };
// What an identifier or an expression is.
struct Val {
  VK k = VK::None;
  const Ty* t = nullptr;            // Value: its type; Type: the type (nullptr when it is not known)
  Sym sym;                          // the declaration, if it is one
  uint32_t import = kNone;          // Package: in the imports of the file
  bool constant = false;
  std::vector<Sym> many;            // it could be any of these
};

// A field or method found in a type.
struct Sel {
  Sym sym;
  const Env* env = nullptr;
  bool method = false;
};
struct Member {
  Sym sym;
  const Env* env = nullptr;
  int depth = 0;
  bool pointer = false;  // a method that only the pointer has
};

class Binder {
 public:
  Binder(const Workspace& ws, FileId file, const std::atomic<bool>* cancel, const Context* prefer = nullptr);
  bool Ok() const { return asked_ != nullptr; }
  bool Stop() {
    if (!stop_ && (++steps_ > kMaxSteps || (!(steps_ & 63) && cancel_ && cancel_->load(std::memory_order_relaxed)))) stop_ = true;
    return stop_;
  }
  bool Large() const { return tys_.size() > 40000 || srcs_.size() > 400; }  // (time for a new one)
  void Again() { steps_ = 0; }
  // The next file of a search; false when it is built in another way, so that it takes a new Binder.
  bool Move(FileId file, const Context& prefer);

  // ---- files and packages
  Src* asked_ = nullptr;
  Context ctx_;
  const Workspace& ws_;
  std::shared_ptr<const Build> build_;
  Src* Load(FileId f);
  const View* Full(Src* s);  // nullptr when there is none
  Sym Canon(Sym s);
  Sym InFull(Sym s);         // where the expressions are; {} if that is not possible
  Pkg* PkgOf(Src* s);
  Pkg* PkgAt(const wstring& dir, bool tests);
  Pkg* Imported(const View* v, uint32_t import);  // nullptr: not found
  string ImportName(const View* v, uint32_t import);
  Src* SrcAt(Pkg& p, uint32_t file);
  Sym SymOf(Pkg& p, const Row& r);
  bool In(const Pkg& p, const Table::File& f) const { return f.fits && f.package == p.name; }
  const string& PathOf(Pkg& p);
  // `elsewhere`: when there is none, what files for other systems have.
  void InPackage(Pkg& p, sv name, Src* own, std::vector<Sym>& out, bool elsewhere = true);
  Sym Universe(sv name);     // in builtin.go; {} without GOROOT
  bool FromUniverse(Sym s) const { return s.v && s.v->src == universe_; }
  Sym ShownFor(Sym s);       // what the user gets to see for a declaration of the built-in universe
  Sym Method(Sym type, sv name);
  const std::vector<std::pair<string, Sym>>& Aliases(Pkg& p);
  void Methods(Sym type, std::vector<Sym>& out);

  // ---- cgo.cpp
  Val CName(const View* v, sv name);  // C.name
  Val CType(const View* v, sv name);  // a name in what cgo.cpp made
  void CMembers(const View* v, const std::function<bool(Sym)>& put);
  Src* CBuiltin();
  Src* cBuiltin_ = nullptr;           // C.int, C.CString, ...
  string cText_;                      // its text

  // ---- types
  const Ty* unknown_;
  const Ty* Make(Ty t);
  const Ty* BasicTy(Basic b) { return basic_[b]; }
  const Ty *byte_, *rune_;  // uint8 and int32, written so (len 1): Identical to them, but not the same
  const Ty* PointerTo(const Ty* e);
  const Ty* SliceOf(const Ty* e);
  const Env* MakeEnv(std::vector<std::pair<Sym, const Ty*>> to);
  const Ty* Subst(const Ty* t, const Env* env, int depth = 0);
  const Ty* Eval(const View* v, TypeId t, const Env* env, int depth = 0);
  const Ty* Instantiate(Sym def, std::vector<const Ty*> args);
  const std::vector<Sym>& TypeParams(Sym def);
  const Ty* Under(const Ty* t);     // the underlying type; of a type parameter: itself
  const Ty* Core(const Ty* t);      // the same, of a type parameter the one all its types have
  const Ty* Default(const Ty* t);   // of a constant
  const Ty* Signature(Sym fn, const Env* env);
  const Ty* SymType(Sym s);
  const Ty* SelType(const Sel& s);
  bool Identical(const Ty* a, const Ty* b, int depth = 0);
  struct Term {
    const Ty* t;
    bool tilde;
  };
  struct Set {  // what a constraint asks for
    std::vector<Term> terms;
    bool limited = false;  // only `terms`
  };
  Set Terms(const Ty* t, int depth = 0);  // of a TypeParam or an interface
  std::pair<Sym, const Env*> Constraint(Sym param);
  void Children(Sym s, std::vector<Sym>& out);

  // ---- members
  bool Lookup(const Ty* t, sv name, Src* from, Sel& out);
  void AllMembers(const Ty* t, Src* from, std::vector<Member>& out);
  void MethodSet(const Ty* iface, std::vector<Sel>& out);  // of an interface
  // 1: `t` (or *t) has all methods of the interface, 0: no, -1: something is not known
  int Implements(const Ty* t, const Ty* iface);
  bool ImplementsSome(const Ty* t, Sym def, const Ty* iface);  // a generic interface, for some type arguments

  // ---- names and expressions
  Val NameAt(const View* v, sv name, Atom atom, uint32_t pos);
  Val Bind(const View* v, ExprId e);
  Val BindType(const View* v, TypeId t);
  Val BindImport(const View* v, uint32_t import);
  Val ValOf(Sym s);
  Val Many(std::vector<Sym> s);
  Sym LocalAt(const View* v, Atom name, uint32_t pos, bool label = false);
  const Ty* TypeOf(const View* v, ExprId e);  // of the value; nullptr is never returned
  const Ty* AsType(const View* v, ExprId e);  // an expression that is a type
  const Ty* LiteralType(const View* v, ExprId literal);
  bool ConstInt(const View* v, ExprId e, int64_t& out, int64_t iota, int depth = 0);
  bool ConstOf(Sym s, int64_t& out, int depth = 0);

  // ---- print.cpp
  string Show(const Ty* t, Src* from, int depth = 0);
  string ShowWritten(const View* v, TypeId t, Src* from, int depth = 0);  // as it is in the file, seen from another one
  // (a int, b string) error. Without `type`: as written.
  string ShowSig(Sym fn, const Ty* type, Src* from, int depth = 0);
  string ShowSym(Sym s, Src* from, const Ty* type);  // the line a hover shows
  string Label(Sym s, Src* from);

 private:
  static constexpr uint32_t kMaxSteps = 3000000;
  static constexpr int kMaxDepth = 200;
  const std::atomic<bool>* cancel_;
  uint32_t steps_ = 0;
  bool stop_ = false;
  struct Level {
    explicit Level(int& d) : d(d) { d++; }
    ~Level() { d--; }
    int& d;
  };
  int depth_ = 0;

  CSide* CSideOf(Src* s);
  std::unordered_map<Src*, std::unique_ptr<CSide, CSideFree>> c_;
  std::unordered_map<string, Src*> cSrc_;  // by file, place and name
  std::unordered_map<string, Sym> cBuiltinAt_;
  Pkg* cPkg_ = nullptr;

  Src* New(FileId f, const wstring& path, std::shared_ptr<const Unit> u);
  void MakeUniverse();
  int64_t ArrayLen(const View* v, TypeId b);
  Val Compute(const View* v, ExprId e);
  Val BindCall(const View* v, ExprId e);
  Val BindIndex(const View* v, ExprId e);
  Val BindMember(const View* v, ExprId e);
  Val BindBinary(const View* v, ExprId e);
  Val InType(const Ty* t, sv name, Src* from);
  Val Value(const Ty* t) { return {VK::Value, t ? t : unknown_}; }
  const Ty* CallBuiltin(const View* v, sv name, ExprId e, bool unsafe);
  const Ty* Mixed(const Ty* a, const Ty* b);  // of two operands
  const Ty* Unsafe(sv name);
  const Ty* Infer(const Ty* fn, const std::vector<const Ty*>& explicitly, const std::vector<const Ty*>& args);
  bool Unify(const Ty* p, const Ty* a, std::vector<std::pair<Sym, const Ty*>>& to, bool exact, int depth = 0);
  const std::vector<Sel>& Set_(const Ty* iface);

  std::deque<Src> src_;
  std::unordered_map<FileId, Src*> srcs_;
  std::deque<Pkg> pkg_;
  std::unordered_map<string, Pkg*> pkgs_;
  std::unordered_map<uint64_t, Pkg*> imported_;
  Src* universe_ = nullptr;
  std::shared_ptr<const Unit> universeUnit_;
  std::unordered_map<string, Sym> universeAt_;
  Pkg* builtin_ = nullptr;
  bool triedBuiltin_ = false;

  std::deque<Ty> tys_;
  std::unordered_map<string, const Ty*> tyAt_;
  std::deque<Env> envs_;
  std::unordered_map<string, const Env*> envAt_;
  const Ty* basic_[B_Count] = {};
  struct SymHash {
    size_t operator()(const Sym& s) const { return std::hash<const void*>()(s.v) * 31 + s.d * 0x9E3779B1u; }
  };
  std::unordered_map<Sym, const Ty*, SymHash> symTy_;
  std::unordered_map<Sym, std::vector<Sym>, SymHash> params_;
  std::unordered_map<const Ty*, const Ty*> under_, core_;
  std::unordered_map<const Ty*, std::vector<Sel>> sets_;
  std::unordered_map<const Ty*, Set> terms_;
  std::unordered_map<Sym, std::optional<int64_t>, SymHash> consts_;
  std::unordered_map<string, Sel> found_;
  struct Memo {
    Val val;
    bool busy = true;
  };
  std::unordered_map<uint64_t, Memo> memo_;  // by view (its file) and expression
};

bool IsExported(sv name);
bool IsTypeKind(DeclKind k);
bool IsConst(const Decl& d);
void DropCgo();

}  // namespace lang::go
