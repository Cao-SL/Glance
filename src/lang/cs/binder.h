// The C# resolver: works out what a name in one file means, on demand. One Binder answers one question (or the many
// small ones of a find-references) and is used by one thread; nothing in it outlives the question but the process-wide
// caches of project.h and library.h.
//
//  - symbols.cpp   declarations as symbols: types with their partial parts, bases, members, signatures
//  - lookup.cpp    what a type name or a namespace means at a place; extension methods in scope
//  - convert.cpp   conversions, type inference, overload resolution
//  - bind.cpp      expressions: the type of each and what its name refers to
//  - print.cpp     types, signatures and documentation as text
//  - sema.cpp      the questions of sema.h
#pragma once
#include <span>

#include "../sema.h"
#include "library.h"
#include "project.h"

namespace lang::cs {

using sv = std::string_view;

struct Src;
struct TypeSym;
struct View;

// A declaration: in a file's stub, in the bodies of the file asked about (locals and what is inside functions), or in
// a type read from an assembly. A declaration that a stub also has is always given in the stub (Binder::Canon), so
// that two of them can be compared.
struct Sym {
  Src* s = nullptr;
  DeclId d = kNone;
  bool operator==(const Sym&) const = default;
  explicit operator bool() const { return s != nullptr; }
  const Decl& operator*() const;
  const Decl* operator->() const { return &**this; }
};
struct SymHash {
  size_t operator()(const Sym& x) const { return std::hash<const void*>()(x.s) * 31 + x.d; }
};

// ---------------------------------------------------------------- types
enum Special : uint8_t {
  S_None, S_Object, S_Void, S_Bool, S_Char, S_SByte, S_Byte, S_Short, S_UShort, S_Int, S_UInt, S_Long, S_ULong, S_NInt, S_NUInt,
  S_Float, S_Double, S_Decimal, S_String, S_Nullable, S_Array, S_Enum, S_ValueType, S_Delegate, S_Multicast, S_Type, S_Range,
  S_Index, S_Attribute, S_Exception, S_FormattableString, S_IFormattable, S_Task, S_Task1, S_ValueTask, S_ValueTask1, S_Expression,
  S_IEnumerable, S_IEnumerable1, S_IAsyncEnumerable1, S_IList1, S_ICollection1, S_IReadOnlyList1, S_IReadOnlyCollection1, S_Span,
  S_ReadOnlySpan, S_IQueryable1, S_IGrouping, S_Func, S_Action, S_ValueTuple, S_Count
};

enum class TK : uint8_t {
  Unknown,  // nothing is known
  Missing,  // a type name that leads nowhere (an assembly that is not there): name and args as written
  Named,    // a class, struct, interface, enum or delegate: def, and args for its parameters and those of its outer types
  Param,    // a type parameter: of a type (def, index into its args) or of a function (owner, index)
  Array,
  Pointer,
  Tuple,    // args, names
  FnPtr,    // args, elem is the result
  Dynamic,
  Anon,     // an anonymous object: owner is its Object Decl, args the types of its properties
};

struct Ty {  // interned: the same type is the same pointer (but for tuples, whose elements remember where they are named)
  TK k = TK::Unknown;
  TypeSym* def = nullptr;
  const Ty* elem = nullptr;
  std::span<const Ty* const> args;
  std::span<const sv> names;      // Tuple: "" for the ones without
  std::span<const Span> places;   // Tuple: where the names, or the elements without one, are written, in `src`
  Src* src = nullptr;
  Sym owner;
  uint32_t index = 0;
  sv name;
};
using TyP = const Ty*;

// A type definition with all its partial parts.
struct TypeSym {
  sv name, ns;
  uint16_t arity = 0;            // own parameters
  DeclKind kind = DeclKind::Class;
  uint32_t flags = 0;
  Special special = S_None;
  TypeSym* outer = nullptr;
  std::vector<Sym> parts;        // empty: known by name only (int without its assembly)
  std::vector<TyP> params;       // all, the outer types' first
  TyP self = nullptr;
  bool library = false;
  // filled on demand
  enum : uint8_t { No, Working, Done } basesState = No, closureState = No;
  std::vector<TyP> bases;        // as written, base class first when there is one
  TyP base = nullptr;            // the base class
  bool baseUnknown = false;      // a base that may be a class could not be found (of any class up the chain)
  bool anyUnknown = false;       // some base type or interface could not be found (transitively)
  std::vector<TyP> closure;      // every base class and interface, nearest first
  std::unordered_map<sv, std::vector<Sym>> members;  // DeclaredMembers
  bool membersAll = false;
};

struct MemberRef {
  Sym s;
  TyP in = nullptr;    // the constructed type that declares it
  int depth = 0;       // how far up the bases (of an override: where the overridden method was declared first)
};

struct ParamInfo {
  sv name;
  TyP ty = nullptr;
  uint32_t flags = 0;
  Sym sym;
};
struct Sig {
  std::vector<ParamInfo> params;
  TyP ret = nullptr;
  std::vector<TyP> tparams;     // of the function; for a member of an extension block, the block's first
  bool receiver = false;        // params[0] is what an extension member is called on
};

// ---------------------------------------------------------------- sources
struct Src {
  FileId file = kNone;                    // kNone: a type of an assembly
  std::shared_ptr<const UnitIndex> ix;
  const Unit* u = nullptr;
  View* view = nullptr;
  sv ns;                                  // library types: the namespace
  uint64_t libKey = 0;                    // library types: which one
  std::shared_ptr<const Library> lib;     // and of what
  Library::Id libId;
  // the file asked about, parsed with bodies
  bool body = false;
  Src* stub = nullptr;
  std::shared_ptr<const string> text;
  std::vector<DeclId> toStub;
  // a file generated from an assembly (generate.h), and the type it shows: the declarations of the one in the other
  Src* twin = nullptr;
  std::vector<DeclId> toTwin;
  std::vector<ExprId> parent;             // the expression around each expression
  std::unordered_map<ExprId, DeclId> initOf, returnOf;
  std::unordered_map<TypeId, ExprId> typeOwner;  // the New or Attribute a type name belongs to
  std::vector<std::pair<Atom, DeclId>> locals;  // sorted by name
  // memos
  std::vector<TyP> types;                 // by TypeId
  std::unordered_map<DeclId, TypeSym*> syms;
  std::unordered_map<DeclId, std::unique_ptr<Sig>> sigs;
  std::unordered_map<DeclId, sv> spaces;

  sv Str(Atom a) const { return u->Str(a); }
  DeclId First(DeclId d) const { return ix->first[d == kNone ? u->decls.size() : d]; }
  DeclId Next(DeclId d) const { return ix->next[d]; }
};
inline const Decl& Sym::operator*() const { return s->u->decls[d]; }

// What a project sees.
struct View {
  std::shared_ptr<const Project> project;   // nullptr: files without one, or a library
  std::unordered_map<const Project*, int> tier;  // the projects it refers to
  std::shared_ptr<const Library> lib;
  bool libraryOnly = false;
  bool wantLib = true;
  bool spans = true;                        // C# 14
  std::unordered_map<string, std::vector<TypeSym*>> types;
  std::unordered_map<string, bool> spaces;
  bool globalsReady = false;
  std::vector<std::pair<Src*, uint32_t>> globals;   // global usings: import `second` of the file
};

struct Hit {  // what a type or namespace name means
  std::vector<TyP> types;   // several: ambiguous
  sv ns;
  bool isNs = false;
  explicit operator bool() const { return isNs || !types.empty(); }
  TyP Type() const { return types.size() == 1 ? types[0] : nullptr; }
};

// ---------------------------------------------------------------- expressions
struct Place {  // something with a name in the source that is no declaration: a tuple element
  Src* s = nullptr;
  Span at;
  sv name;
  TyP ty = nullptr;
};

struct Res {
  enum K : uint8_t { None, Value, Type, Ns, Methods, Null, Default, Lambda, New, Throw, Collection } k = None;
  TyP ty = nullptr;             // the value's type, or the type itself; nullptr: not known
  sv ns;
  std::vector<MemberRef> syms;  // what the name (of a call: the called name) refers to
  std::vector<Place> places;
  std::vector<TyP> types;       // an ambiguous type name: all of them
  bool constant = false;        // an int constant ...
  bool known = false;           // ... with this value
  int64_t value = 0;
  bool viaType = false;         // Methods: called on a type name, not on a value
  bool viaBoth = false;         // "Color Color": the left side can be both
  bool colorType = false;       // Member / Call: its left name was meant as the type
  bool hidden = false;          // Methods: none can be used here
  bool unseen = false;          // Methods: there may be others, in a type that is not known
  bool uncertain = false;       // no overload fits: the candidates are a guess
  TyP recv = nullptr;           // Methods: the type of the left side
};

enum class Tri : uint8_t { No, Maybe, Yes };
inline Tri Min(Tri a, Tri b) { return a < b ? a : b; }

struct Arg {
  ExprId e = 0;          // the value (behind "name:")
  ExprId outer = 0;      // as it stands in the list
  sv name;
  bool byRef = false;    // ref / out
  bool outVar = false;
  TyP fixed = nullptr;   // without an expression: the type (operands, method group parameters)
};

struct Cand {
  MemberRef m;
  const Sig* sig = nullptr;
  std::vector<TyP> targs;
  std::vector<TyP> ptys;    // per argument: the type of its parameter, all substituted
  std::vector<int> map;     // per argument: the parameter's index in sig
  Tri ok = Tri::Yes;
  bool expanded = false;
  int defaults = 0;         // parameters left out
};

struct DelegateSig {
  std::vector<TyP> params;
  TyP ret = nullptr;
  bool ok = false;
};

class Binder {
 public:
  Binder(const Workspace* ws, const std::atomic<bool>* cancel) : ws_(ws), cancel_(cancel) {
    unknown_ = Intern({});
    Ty d;
    d.k = TK::Dynamic;
    dynamic_ = Intern(d);
  }
  Binder(const Binder&) = delete;

  // The file whose bodies are asked about. May be called again for another file.
  Src* Open(FileId file);
  Src* Cur() const { return cur_; }
  bool Stop() const { return (cancel_ && cancel_->load(std::memory_order_relaxed)) || steps_ > kMaxSteps; }
  bool Cancelled() const { return cancel_ && cancel_->load(std::memory_order_relaxed); }
  void NewQuestion() { steps_ = 0; }
  const Workspace* Ws() const { return ws_; }

  // ---- symbols.cpp
  Src* StubOf(FileId file);
  Sym InFile(Sym library);                 // where the generated file declares it; {} when there is none
  bool Pair(Src* file, Src* lib);
  Src* LibSrc(const std::shared_ptr<const Library>& lib, Library::Id id);
  Sym Canon(Sym x) const;
  Sym InBody(Sym x) const;                 // the other way round: in the current file's bodies, where it has them
  View* ViewOf(FileId file);
  int Tier(View* v, FileId file);          // 0 own project, 1 referenced, 2 other
  sv NsOf(Src* s, DeclId ns);              // the full name of a Namespace Decl; "" for kNone
  sv Keep(string s);                       // a string that lives as long as the Binder
  // how the constraints of a type parameter are looked up: the ones of a type do not see what is in the type
  static int InConstraints(Sym param) {
    return param->parent != kNone && IsTypeKind(param.s->u->decls[param->parent].kind) ? N_InBases : 0;
  }
  static bool IsTypeKind(DeclKind k) {
    return k == DeclKind::Class || k == DeclKind::Struct || k == DeclKind::Interface || k == DeclKind::Enum || k == DeclKind::Delegate;
  }
  static bool IsBlock(const Decl& d) { return d.kind == DeclKind::Class && !d.name && (d.flags & F_Extension); }
  TypeSym* TypeOfDecl(Sym s);
  TypeSym* EnclosingType(Sym s);           // of a member or local; of a type: the outer one
  Sym EnclosingDecl(Sym s, bool includeSelf);  // the type declaration part around it
  void LoadBases(TypeSym* t);
  void LoadClosure(TypeSym* t);
  TyP BaseClass(TyP t);
  TyP AsBase(TyP t, const TypeSym* def, bool* unknown = nullptr);
  TyP AsBase(TyP t, Special s, bool* unknown = nullptr);
  void AllBases(TyP t, std::vector<TyP>& out, bool* unknown = nullptr);
  const std::vector<Sym>& Declared(TypeSym* t, sv name);  // members (nested types too) of its own
  void EachMember(TypeSym* t, const std::function<bool(Sym)>& fn);
  const Sig& SigOf(Sym s);
  TyP MemberType(const MemberRef& m);
  TyP AnonOf(DeclId object);               // the type of new { ... } in the current file
  static int AnonIndex(Sym property);      // which argument of that type is its type
  bool SameSig(const MemberRef& a, const MemberRef& b);
  bool Overrides(const MemberRef& derived, const MemberRef& base) { return SameSig(derived, base); }
  bool Accessible(Sym m, TypeSym* container, DeclId from);
  bool Usable(Sym m, TypeSym* container, DeclId from, TyP through);  // exactly, for lists; through: the value's type, nullptr for this and base
  bool Friend(FileId file);                // the project of the file lets others see what is internal
  struct Found {
    std::vector<MemberRef> all;
    std::vector<Place> places;
    TyP placeType = nullptr;
    bool hidden = false;     // none can be used here: private, or internal elsewhere
    bool never = false;      // it has one, in an assembly that is not there: no extension method is meant
    bool unknown = false;    // something it could come from is not known
  };
  enum : int { L_Invoked = 1, L_Indexer = 2, L_TypesOnly = 4, L_NoAccess = 8 };
  void FindMembers(TyP t, sv name, DeclId from, int flags, Found& out);
  bool Invocable(const MemberRef& m);

  TyP Intern(const Ty& t);
  TyP Named(TypeSym* d, std::span<const TyP> args);
  TyP ArrayOf(TyP e);
  TyP TupleOf(std::vector<TyP> args);
  TyP SpecialTy(Special s);
  TyP SpecialOf(Special s, TyP arg);        // Task<T>, IEnumerable<T>, ...
  TyP NullableOf(TyP t);
  TyP Unwrap(TyP t);                        // int? -> int
  TyP Subst(TyP t, TyP in, const std::vector<TyP>* from = nullptr, const std::vector<TyP>* to = nullptr);
  bool Same(TyP a, TyP b, int depth = 0);
  bool IsValue(TyP t);
  bool IsRef(TyP t);
  static Special Sp(TyP t);
  static bool Known(TyP t, int depth = 0);
  TypeSym* Synthetic(sv ns, sv name, int arity, DeclKind kind);

  // ---- lookup.cpp
  struct NameSet {
    std::vector<Sym> types, spaces, ext;
  };
  const NameSet& Names(sv name);
  const std::vector<TypeSym*>& FindTypes(View* v, sv ns, sv name, int arity);  // arity -1: any
  bool HasNamespace(View* v, sv ns);
  DeclId ScopeAt(uint32_t pos);            // in the current file's bodies: the innermost declaration around it
  enum : int { N_Attribute = 1, N_InBases = 2, N_NamespacesOnly = 4 };
  Hit LookupName(Src* s, DeclId scope, sv name, int arity, int flags);
  bool LookupInNamespace(Src* s, DeclId nsDecl, sv name, int arity, Hit& hit);
  Hit ResolveTypeNode(Src* s, TypeId t, DeclId scope, int flags = 0);
  Hit ResolveDotted(Src* s, DeclId scope, sv text);
  TyP TypeAt(Src* s, TypeId t, DeclId scope, int flags = 0);
  TyP Construct(TyP outer, TypeSym* def, std::span<const TyP> own);
  void NestedTypes(TyP t, sv name, int arity, std::vector<TyP>& out);
  struct Using {
    ImportKind kind = ImportKind::Namespace;
    sv ns, alias;
    Src* s = nullptr;
    uint32_t import = kNone;
    TyP type = nullptr;
    bool ready = false;
  };
  std::vector<Using>& UsingsOf(Src* s, DeclId nsDecl);
  void Resolve(Using& u, DeclId scope);
  void LoadGlobals(View* v);
  // One step of the search for extension methods: the namespaces and static types looked at together.
  struct ExtLevel {
    std::vector<sv> spaces;
    std::vector<TyP> types;
  };
  const std::vector<ExtLevel>& ExtLevels(DeclId scope);
  void ExtensionsIn(const ExtLevel& l, sv name, std::vector<MemberRef>& out);
  void AllExtensions(const ExtLevel& l, const std::function<bool(MemberRef)>& fn);

  // ---- convert.cpp
  Tri Conv(TyP from, TyP to, int depth = 0);
  Tri ConvStd(TyP from, TyP to, int depth);   // without user-defined conversions
  Tri ConvUser(TyP from, TyP to, int depth);
  Tri ConvArg(const Arg& a, TyP to, bool refParam, uint32_t flags);
  Tri ConvE(ExprId e, TyP to);
  Tri ConvLambda(ExprId lam, TyP to);
  Tri ConvGroup(const Res& group, TyP to);
  DelegateSig SigOfDelegate(TyP t);
  int BetterSpan(TyP from, TyP x, TyP y);
  bool Spans() const { return cur_ && cur_->view && cur_->view->spans; }  // conversions to spans are part of the language
  int BetterConv(const Arg& a, TyP x, TyP y);        // < 0: x is better
  int BetterTarget(TyP x, TyP y);
  int Better(const Cand& a, const Cand& b, const std::vector<Arg>& args);
  bool MoreSpecific(TyP a, TyP b);
  Tri ConvReceiver(TyP from, TyP to);  // what an extension method is called on
  bool Satisfied(const Cand& c);        // the constraints of its type parameters
  bool Takes(const MemberRef& ext, TyP receiver);  // whether the extension member can be written behind it
  bool Applicable(Cand& c, const std::vector<Arg>& args, std::span<const TyP> targs);
  bool Infer(Cand& c, const std::vector<Arg>& args, const std::vector<TyP>& ptys);
  std::vector<Cand> Overload(const std::vector<MemberRef>& group, const std::vector<Arg>& args, std::span<const TyP> targs, bool& fits);
  TyP CommonType(const std::vector<TyP>& all);
  TyP LambdaResult(ExprId lam, const std::vector<TyP>& params);  // nullptr: no value
  TyP AwaitType(TyP t);
  TyP ElementType(TyP t);

  // ---- bind.cpp
  const Res& Bind(ExprId e);
  TyP TypeOf(ExprId e);                     // of a value; unknown_ when it has none
  const Res& BindInvoked(ExprId callee);
  TyP LocalType(Sym s);                     // of a local, a parameter, an anonymous object's member
  TyP TargetType(ExprId e);
  TyP Unknown() const { return unknown_; }
  std::vector<Arg> ArgsOf(const Expr& e);
  sv TextOf(Span s) const { return sv(*cur_->text).substr(s.pos, s.len); }
  void ConstructorsOf(TyP t, std::vector<MemberRef>& out);
  bool ViaNull(ExprId e) const;             // written with ?. or ?[
  void SetFile(Src* s);
  void Deconstruct(TyP t, uint32_t index, Res& r);

  // ---- print.cpp
  string Str(TyP t, int depth = 0);
  string Name(TypeSym* t);                  // Outer<T>.Inner
  string Label(const MemberRef& m, const std::vector<TyP>* targs = nullptr);
  string Describe(const MemberRef& m, TyP type = nullptr, const std::vector<TyP>* targs = nullptr);
  string TypeText(Src* s, TypeId t, int depth = 0);
  string DocText(Sym s);

  std::unordered_map<const Project*, bool> friends_;
  struct Origin {
    std::shared_ptr<const Library> lib;
    Library::Id id;
    View* view = nullptr;
  };
  Origin* OriginOf(FileId file);  // of a generated file
  std::unordered_map<FileId, Origin> origins_;
  std::unordered_map<const Src*, Src*> files_;  // library type -> its generated file

 private:
  struct Frame {  // the body of a lambda, looked at with these parameter types
    ExprId lam = 0;
    Span span;
    std::vector<TyP> params;
    std::unordered_map<ExprId, std::unique_ptr<Res>> memo;
    std::unordered_map<ExprId, TyP> target;
    TyP result = nullptr;
    bool resultReady = false;
    uint32_t id = 0;
  };
  Frame* FrameOf(ExprId e);
  Frame* Enter(ExprId lam, const std::vector<TyP>& params);  // pushes; Leave() pops
  void Leave() { frames_.pop_back(); }

  void Compute(ExprId e, Res& r);
  void BindName(ExprId e, bool invoked, Res& r);
  void BindMember(ExprId e, bool invoked, Res& r);
  void BindCall(ExprId e, Res& r);
  void BindNew(ExprId e, Res& r);
  void BindIndex(ExprId e, Res& r);
  void BindBinary(ExprId e, Res& r);
  void BindUnary(ExprId e, Res& r);
  void BindLiteral(const Expr& e, Res& r);
  void FromMembers(Found& f, std::span<const TyP> targs, Res& r);
  void FromHit(const Hit& h, Res& r);
  void Finish(const std::vector<Cand>& best, const std::vector<Arg>& args, bool fits, Res& r);
  void SetTarget(ExprId e, TyP t);
  TyP ComputeTarget(ExprId e);
  bool Extension(ExprId callee, TyP recv, const std::vector<Arg>& args, std::span<const TyP> targs, Res& r, bool unseen = false);
  sv OperatorText(const Expr& e) const;
  bool UserOperator(sv op, const std::vector<Arg>& args, Res& r);
  TyP LiftedNumeric(TyP a, TyP b, bool shift);

  const Workspace* ws_;
  const std::atomic<bool>* cancel_;
  mutable size_t steps_ = 0;
  static constexpr size_t kMaxSteps = 400000;

  Src* cur_ = nullptr;
  std::deque<Src> srcs_;
  std::unordered_map<FileId, Src*> stubs_;
  std::unordered_map<uint64_t, Src*> libs_;
  std::deque<View> views_;
  std::unordered_map<const Project*, View*> viewOf_;
  std::unordered_map<const Library*, View*> libViews_;
  std::unordered_map<FileId, View*> fileView_;
  std::unordered_map<wstring, View*> dirView_;
  std::vector<std::shared_ptr<const Project>> keepProjects_;

  std::deque<Ty> tys_;
  std::unordered_multimap<size_t, TyP> interned_;
  std::deque<TypeSym> typeSyms_;
  std::deque<string> strings_;
  std::deque<std::vector<TyP>> tyLists_;
  std::deque<std::vector<sv>> svLists_;
  std::deque<std::vector<Span>> spanLists_;
  std::unordered_map<string, TypeSym*> synthetic_;
  TyP special_[S_Count] = {};
  TyP unknown_ = nullptr, dynamic_ = nullptr;
  std::unordered_map<sv, NameSet> names_;
  std::unordered_map<Sym, std::vector<Using>, SymHash> usings_;
  std::unordered_map<Sym, std::vector<ExtLevel>, SymHash> extLevels_;

  std::unordered_map<Sym, std::vector<Sym>, SymHash> partial_;  // the other part of a partial method
 public:
  const std::vector<Sym>* OtherParts(Sym s) {
    if (s->kind == DeclKind::Method || s->kind == DeclKind::Property || s->kind == DeclKind::Constructor || s->kind == DeclKind::Event)
      if (TypeSym* t = !s->name || s->flags & F_Local ? nullptr : EnclosingType(s)) Declared(t, s.s->Str(s->name));
    auto it = partial_.find(s);
    return it == partial_.end() ? nullptr : &it->second;
  }

 private:
  Frame base_;
  std::deque<Frame> framePool_;
  std::unordered_map<uint64_t, std::vector<Frame*>> frameOf_;
  std::vector<Frame*> frames_;
  std::unordered_set<uint64_t> working_;
  int depth_ = 0, convDepth_ = 0;
  friend struct InferState;
};

// A name as it has to be written: @class.
string Written(sv name);
// The text of a documentation comment without its tags.
string TidyDoc(sv raw, bool& inherit);

}  // namespace lang::cs
