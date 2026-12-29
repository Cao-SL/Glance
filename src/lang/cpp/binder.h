// C / C++ resolver: one question (see sema.cpp for how it all hangs together). lookup.cpp finds names, types.cpp's
// counterpart typing.cpp says what written types mean, infer.cpp what expressions are, print.cpp writes it down.
#pragma once
#include <climits>

#include "../sema.h"
#include "tables.h"

namespace lang::cpp {

using sv = std::string_view;

constexpr uint32_t kBody = 1u << 31;  // the id is one of the Unit with bodies, not of the stub

struct DH {  // a declaration: of the stub when that has it
  uint32_t f = kNone, id = kNone;
  bool operator==(const DH&) const = default;
  explicit operator bool() const { return f != kNone && id != kNone; }
  uint64_t key() const { return (uint64_t)f << 32 | id; }
};
struct NH {  // a written type
  uint32_t f = kNone, id = 0;
  explicit operator bool() const { return f != kNone && (id & ~kBody); }
  uint64_t key() const { return (uint64_t)f << 32 | id; }
};
struct EH {  // an expression
  uint32_t f = kNone;
  ExprId id = 0;
  explicit operator bool() const { return f != kNone && id; }
  uint64_t key() const { return (uint64_t)f << 32 | id; }
};

using T = uint32_t;    // a type: index into Binder::ty, times two; the lowest bit: it is const. 0: not known
using Env = uint32_t;  // what template parameters stand for, index into Binder::envs; 0: nothing

enum class K : uint8_t {
  Unknown,
  Prim,    // name
  Null,    // nullptr_t
  Class,   // d: the class (the template itself, or a specialization taken by name), args; env: of the classes around it
  Enum,    // d
  Ptr,     // a
  Ref,     // a (&& too)
  Arr,     // a
  Fn,      // a: the result, args: the parameters
  Param,   // d: a template parameter that nothing is known for
  Dep,     // name: a member of `a` that depends on template parameters; args
  Val,     // name: a template argument that is a value, as text
  Pack,    // args
  Init,    // { args }
  Lambda,  // d: its Function (a kBody id), env
  MemPtr,  // a: of a member of that type, args: { the class }
};

struct Ty {
  K k = K::Unknown;
  DH d;
  T a = 0;
  Env env = 0;
  uint32_t name = 0;  // Binder::strs
  // An iterator (also one whose type is not known otherwise): what it leads to.
  T hint = 0;
  std::vector<T> args;
  bool operator==(const Ty&) const = default;
};

// A declaration that was found, and the class it was found in.
struct Mem {
  DH d;
  T in = 0;
};

struct Found {
  std::vector<Mem> v;
  uint32_t space = 0;      // it is a namespace: the hash of its path
  DH alias;                // ... named by "namespace x = y": id is the import's index
  T type = 0;              // it is a type without a declaration of its own here (a bound template parameter)
  bool unsure = false;     // there may be more: a base class is not known
  bool remote = false;        // no file that is included declares it
  explicit operator bool() const { return !v.empty() || space || type; }
};

// The parameters of a function as a call sees them.
struct Sig {
  struct Par {
    DH d;
    T t = 0;
    bool optional = false, pack = false;
  };
  std::vector<Par> ps;
  bool variadic = false;  // ends with ...
  T ret = 0;
};

enum LookFlag : int {
  L_Type = 1,      // only types and namespaces
  L_Tag = 2,       // struct X, enum X: no typedefs
  L_Members = 4,   // only the class around it and what follows (the names of a constructor's initializers)
  L_NoLocals = 8,
  L_Space = 16,    // in front of "::"
};

class Binder {
 public:
  explicit Binder(const Query& q, std::shared_ptr<Store> keep = nullptr);
  bool Open();  // the file of the question, with bodies; false: there is nothing

  struct File {
    uint32_t path = 0;  // Store::PathId
    wstring name;
    bool own = false;
    std::shared_ptr<const Info> stub, body;
    std::shared_ptr<const string> text;
    bool triedStub = false, triedBody = false, triedText = false, same = false;  // same: stub and body are one
    std::vector<uint32_t> toStub, toBody;
    std::shared_ptr<const Table> table;
    bool triedTable = false;
    FileId id = kNone;
  };
  // What can be seen from a file: it, and everything it includes.
  struct Reach {
    std::vector<std::pair<uint32_t, std::shared_ptr<const Table>>> files;  // path ids
    std::unordered_set<uint32_t> ids;
  };

  // ---- files and declarations (lookup.cpp)
  uint32_t FileOf(uint32_t path);
  uint32_t FileOfId(FileId id);
  const Info* Stub(uint32_t f);
  const Info* Body(uint32_t f);
  const Table* TableOf(uint32_t f);
  sv Text(uint32_t f);
  FileId IdOf(uint32_t f);
  const Info& I(DH d) { return d.id & kBody ? *files[d.f].body : *files[d.f].stub; }
  const Info& I(NH n) { return n.id & kBody ? *files[n.f].body : *files[n.f].stub; }
  const Decl& D(DH d) { return I(d).u->decls[d.id & ~kBody]; }
  const Type& N(NH n) { return I(n).u->types[n.id & ~kBody]; }
  const Expr& E(EH e) { return files[e.f].body->u->exprs[e.id]; }
  sv Str(DH d, Atom a) { return I(d).u->atoms[a]; }
  sv Str(NH n, Atom a) { return I(n).u->atoms[a]; }
  sv Str(EH e, Atom a) { return files[e.f].body->u->atoms[a]; }
  sv Name(DH d) { return Str(d, D(d).name); }
  NH Sub(NH n, TypeId t) { return {n.f, t ? t | (n.id & kBody) : 0}; }
  NH TypeNode(DH d) { return {d.f, D(d).type ? D(d).type | (d.id & kBody) : 0}; }
  DH Same(DH d, DeclId id) { return {d.f, id == kNone ? kNone : id | (d.id & kBody)}; }
  DH Parent(DH d) { return Same(d, D(d).parent); }
  DH FromBody(uint32_t f, DeclId d);
  DH ToBody(DH d);
  DH Canon(DH d) { return d && d.id & kBody ? FromBody(d.f, d.id & ~kBody) : d; }
  bool IsOff(DH d);  // taken away by #if
  bool Defines(DH d);  // not a mere declaration
  static bool IsType(DeclKind k) {
    return k == DeclKind::Class || k == DeclKind::Struct || k == DeclKind::Interface || k == DeclKind::Object || k == DeclKind::Enum || k == DeclKind::TypeAlias ||
           k == DeclKind::TypeParam;
  }
  static bool IsFn(DeclKind k) {
    return k == DeclKind::Function || k == DeclKind::Method || k == DeclKind::Operator || k == DeclKind::Constructor || k == DeclKind::Destructor;
  }

  // ---- names
  const Reach& ReachOf(uint32_t f);
  const Reach* Through();         // for a header that does not include all it needs: of a source file that includes it
  const Reach& View(uint32_t f);  // of the question's file when that sees f, else of f
  const Found& InSpace(uint32_t from, uint32_t space, sv name, bool everywhere = true);
  // The same, first in what is included, then in what a source with this header includes, then in the workspace.
  Found In(uint32_t from, uint32_t space, sv name);
  const Found& Macro(uint32_t from, sv name);
  void MacroAt(std::vector<Mem>& v, uint32_t pos);
  Found Lookup(uint32_t f, uint32_t body, uint32_t pos, sv name, int flags = 0);
  Found Member(T cls, sv name, int flags = 0);  // of a class or enum
  Found ResolveImport(uint32_t f, uint32_t body, const Import& m, uint32_t index);
  Found NodeName(NH n, int flags = 0);          // what a Name or Qualified type stands for
  void Everywhere(uint32_t scope, sv name, std::vector<DH>& out, uint32_t close = kNone);  // in the workspace, by the path of its scope
  DH ClassDef(DH d);                            // the definition behind a declaration of a class or enum; itself when there is none
  void Redeclarations(DH d, std::vector<DH>& out);  // all declarations and definitions of the same thing, itself too
  bool SameSignature(DH a, DH b);
  bool Alike(T a, T b, int depth = 0);  // the same but for which template's parameters are in it
  DH ClassAround(DH d);        // the class a declaration (also "A::f" outside of it) belongs to; the innermost one
  DH QualifierClass(DH fn, uint32_t* space = nullptr);  // of a declaration that stands outside: A of "A::f"
  bool Outside(DH d);          // it is such a declaration
  uint32_t SpaceOf(DH d);      // the namespace it is in
  void Clean(Found& f, int flags, sv before = {});
  sv WordBefore(uint32_t f, uint32_t pos);
  void Associated(T t, std::vector<uint32_t>& spaces, int depth = 0);

  // ---- types (typing.cpp)
  const Ty& Y(T t) const { return *ty[t >> 1]; }
  T New(Ty t);
  T Prim(sv name);
  T PtrTo(T t) { Ty y; y.k = K::Ptr, y.a = t; return New(std::move(y)); }
  T RefTo(T t) { Ty y; y.k = K::Ref, y.a = t; return New(std::move(y)); }
  T ArrOf(T t) { Ty y; y.k = K::Arr, y.a = t; return New(std::move(y)); }
  T ValOf(sv text) { Ty y; y.k = K::Val, y.name = StrId(text); return New(std::move(y)); }
  T MemberPtr(T t, T cls) { Ty y; y.k = K::MemPtr, y.a = t, y.args = {Bare(cls)}; return New(std::move(y)); }
  uint32_t StrId(sv s);
  static T Const(T t) { return t ? t | 1 : 0; }
  static T Bare(T t) { return t & ~1u; }
  T NoRef(T t) const { return Y(t).k == K::Ref ? Y(t).a | (t & 1) : t; }
  T Decay(T t);  // as a value passed on: without const and reference, arrays as pointers
  T WithHint(T t, T hint);
  T TypeOfNode(NH n, Env env = 0);
  T TypeOfFound(const Found& f, NH at, Env env, const std::vector<T>* args = nullptr, bool given = false);
  T MemberType(T base, sv name, std::vector<T> args, bool given);
  T Later(sv name, std::vector<T> args);
  T MacroAsType(uint32_t f, sv name);
  T Constant(const Mem& m);
  std::vector<T> FillArgs(DH d, std::vector<T> args, bool given, Env env);
  Env Around(DH cls, Env env);
  const std::vector<DH>& Specs(DH d);
  int MatchAll(const std::vector<T>& p, const std::vector<T>& a, std::vector<std::pair<DH, T>>& bound, bool deduce, int depth = 0);
  static constexpr T tNothing() { return 2; }  // what a parameter stands for that is known not to be known
  T DeclType(Mem m);                      // of a thing: as declared; of a type: the type
  T TypeFrom(DH d, std::vector<T> args, bool given, Env env);  // the type a class, enum or alias declares
  T Self(DH cls);                         // a class as its own body sees it
  T Subst(T t, Env env);
  T EnvGet(Env env, DH param) const;
  Env Bind(Env env, const std::vector<std::pair<DH, T>>& add);
  const std::vector<DH>& TypeParams(DH d);
  DH CanonParam(DH p);
  struct Part {  // the declaration that has the members of a class type, and what its parameters stand for
    DH d;
    Env env = 0;
  };
  Part PartOf(T cls);
  Env EnvIn(T cls) { return cls ? PartOf(cls).env : 0; }
  void Bases(T cls, std::vector<T>& out);  // an unknown one is 0
  int Match(T pattern, T t, std::vector<std::pair<DH, T>>& bound, bool deduce, int depth = 0);  // 0 no, 1 can not be told, 2 yes
  bool Depends(T t, int depth = 0);
  bool Knows(T t, int depth = 0);  // nothing in it is unknown
  bool IsStd(T t, sv name);
  bool InStd(DH d);
  T Shortcut(T cls, sv alias);  // iterator, reference, ... of a standard container
  T Alias(T cls, sv name);      // the type a member of a class names; 0
  T ElementOf(T t);             // what a range-based for goes over
  T PointeeOf(T t);             // of *t
  T Arrow(T t);                 // of t-> : the class

  // ---- expressions (infer.cpp)
  T TypeOf(EH e);
  struct Bound {  // what a Name or Member stands for
    Found f;
    T obj = 0;      // what it is a member of
    bool type = false;
  };
  Bound BindName(EH e);
  struct Call {
    std::vector<Mem> v;  // the ones that fit
    std::vector<T> args;
    T ret = 0;
    bool settled = false;  // it is certain
    T made = 0;            // T(...): the class
  };
  const Call& BindCall(EH e);
  std::vector<Mem> Pick(std::vector<Mem> group, const std::vector<T>& args, const std::vector<T>& targs, T obj, T* ret, bool* settled, bool open = false);
  Sig SigOf(Mem m, Env env = 0);
  int Convert(T from, T to, bool user = true);  // how well: 0 not at all, 1 can not be told, ... 10 the same
  T LocalType(DH d);                            // of a variable without a written type
  T ReturnType(DH fn, Env env);
  T LiteralType(EH e);
  T Expected(EH e);  // what { ... } or a lambda is given to
  T ThisType(uint32_t f, uint32_t pos);
  T CallValue(T t, const std::vector<T>& args, std::vector<Mem>* which);
  bool IsStdCall(const std::vector<Mem>& v);
  T StdCall(sv n, const std::vector<T>& args, const std::vector<T>& targs, T ret);
  T Deduced(T cls, const std::vector<T>& args);
  T CtorParam(T t, uint32_t count, uint32_t n);
  T LambdaParam(DH d);
  T ArgType(EH e);  // TypeOf, but a 0 that can be a pointer is told apart
  T Component(T t, sv index);
  T MacroType(DH m, bool called);
  T Common(T a, T b);
  T OperatorType(EH e, sv name, T a, T b, std::vector<Mem>* which = nullptr);
  sv OpText(EH e);
  EH Up(EH e) {
    const uint32_t o = files[e.f].body->owner[e.id];
    return (o & Info::Mask) == Info::Child ? EH{e.f, o & ~Info::Mask} : EH();
  }

  // ---- text (print.cpp)
  string Print(T t, int depth = 0);
  string PrintDecl(T t, string name, int depth = 0);  // "int *x", "void (*f)(int)"
  string NodeDecl(NH n, string name, bool constant = false, int depth = 0);  // the same of a type as it is written
  string Params(DH fn);            // "(int a, char b)" as written
  string IteratorName(DH local);
  string Value(DH enumerator);     // "" when it can not be told
  bool ValueOf(DH enumerator, long long& v, int depth = 0);
  string PathName(DH d);           // Scintilla::Internal::Editor::Paint
  string Label(Mem m);             // for lists
  string Describe(Mem m, T type);  // for a hover
  string Doc(DH d);
  string Slice(uint32_t f, uint32_t a, uint32_t b);  // text on one line, without comments

  bool Stop() {
    if (stopped) return true;
    if (++steps > maxSteps || ((steps & 31) == 0 && q.cancel && q.cancel->load(std::memory_order_relaxed))) stopped = true;
    return stopped;
  }
  bool Cancelled() const { return q.cancel && q.cancel->load(std::memory_order_relaxed); }
  bool Deep() const { char c; return top_ - &c > 380 * 1024 || &c - top_ > 380 * 1024; }

  Query q;
  const Workspace& ws;
  std::shared_ptr<Store> store;
  std::shared_ptr<Store::Set> set;
  std::deque<File> files;
  std::vector<const Ty*> ty;
  std::vector<string> strs;
  std::vector<std::vector<std::pair<uint64_t, T>>> envs;
  uint64_t steps = 0, maxSteps = 600000;
  bool stopped = false;
  uint32_t home = kNone;
  static constexpr T tUnknown = 0;

 private:
  struct TyHash {
    size_t operator()(const Ty* t) const;
  };
  struct TyEq {
    bool operator()(const Ty* a, const Ty* b) const { return *a == *b; }
  };
  struct PairHash {
    size_t operator()(const std::pair<uint64_t, uint64_t>& p) const { return std::hash<uint64_t>()(p.first * 0x9E3779B97F4A7C15ull ^ p.second); }
  };
  template <class V>
  using Memo = std::unordered_map<std::pair<uint64_t, uint64_t>, V, PairHash>;
  // Works something out once; who runs into it again meanwhile gets nothing.
  struct Busy {
    std::unordered_set<uint64_t>& s;
    uint64_t k;
    bool ok;
    Busy(std::unordered_set<uint64_t>& set, uint64_t key) : s(set), k(key), ok(set.insert(key).second) {}
    ~Busy() {
      if (ok) s.erase(k);
    }
  };
  void FromFile(uint32_t f, uint32_t space, sv name, Found& out);
  void AddFound(Found& to, const Found& more);
  Found LookupAt(uint32_t f, uint32_t body, DeclId scope, uint32_t pos, sv name, int flags);
  Found LookupIn(uint32_t f, uint32_t body, DeclId scope, uint32_t pos, sv name, int flags);
  bool UsingSpaces(uint32_t from, uint32_t space, uint32_t f, uint32_t body, uint32_t pos, std::vector<uint32_t>& out);
  uint32_t ResolveSpace(uint32_t from, sv path);
  void MembersIn(T cls, sv name, int flags, Found& out, int depth, std::unordered_set<uint64_t>& seen);
  T TypeOfNode0(NH n, Env env);
  T TypeOf0(EH e);
  std::vector<T> ArgsOf(NH n, Env env);

  std::unordered_map<const Ty*, uint32_t, TyHash, TyEq> tyIx_;
  std::deque<Ty> tyStore_;
  std::unordered_map<string, uint32_t> strIx_;
  std::map<std::vector<std::pair<uint64_t, T>>, Env> envIx_;
  std::unordered_map<uint32_t, uint32_t> fileIx_;
  std::unordered_map<uint32_t, std::unique_ptr<Reach>> reach_;
  const Reach* through_ = nullptr;
  uint32_t throughFile_ = kNone;
  bool triedThrough_ = false;
  int level_ = 0;  // how far InSpace looks: 0 what is included, 1 Through(), 2 everywhere
  std::map<std::tuple<uint32_t, uint32_t, string>, std::unique_ptr<Found>> spaces_;
  std::unordered_map<uint64_t, DH> defs_, params_;
  std::unordered_map<uint64_t, std::vector<DH>> typeParams_, specs_;
  Memo<T> nodes_;
  std::unordered_map<uint64_t, T> exprs_, locals_, self_;
  std::unordered_map<uint64_t, Call> calls_;
  Memo<T> returns_;
  std::unordered_map<uint64_t, Part> parts_;
  std::unordered_map<uint64_t, std::vector<T>> bases_;
  std::unordered_set<uint64_t> busyNode_, busyExpr_, busyLocal_, busyRet_, busyPart_, busyImport_, busyBase_, busySpace_;
  char topMark_;
  const char* top_;
};

}  // namespace lang::cpp
