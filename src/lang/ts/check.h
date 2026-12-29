// TypeScript / JavaScript resolver: one question (see sema.cpp for how it all hangs together).
#pragma once
#include <climits>
#include <set>

#include "../sema.h"
#include "info.h"

namespace lang::ts {

using T = uint32_t;  // a type, index into Ctx::ty; the first ones are the built-in ones below
using S = uint32_t;  // a symbol, index into Ctx::syms; 0: none
using Env = uint32_t;  // what type parameters stand for, index into Ctx::envs; 0: nothing is replaced

constexpr uint32_t kBody = 1u << 31;  // the id is one of the Unit with bodies, not of the stub

struct DH {  // a declaration: of the stub when that has it
  uint32_t f = kNone, id = kNone;
  bool operator==(const DH&) const = default;
  explicit operator bool() const { return f != kNone; }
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

enum class K : uint8_t {
  Err,  // not known: something could not be resolved. a: its name as written or 0, args
  Any, Unknown, Never, Void, Undefined, Null, String, Number, Boolean, BigInt, Symbol, NonPrim,
  StrLit,   // a: text (Ctx::strs)
  NumLit,   // a: text
  BigLit,   // a: text
  BoolLit,  // a: 0 / 1
  Enum,     // a: symbol
  EnumLit,  // a: symbol of the member, b: of the enum
  Ref,      // a: symbol of a class / interface (or an old-style JS class), args
  Obj,      // a, b: DH of an Object declaration, c: env
  FnType,   // a, b: NH of a function type, c: env
  Fn,       // a, b: DH of a Function declaration (a lambda), c: env
  Val,      // a: symbol of a class, function, method, enum, namespace, module: the value it is; c: env
  Arr,      // a: element, b: readonly
  Tup,      // args; names in `list2` (string ids); per element flags in the name entry: see TupFlag; b: readonly
  Union, Inter,  // args
  Param,    // a, b: DH of a TypeParam
  This,     // a: symbol of the class: the type "this" inside of it
  KeyOf,    // a
  Idx,      // a[b]
  Cond,     // a, b: NH, c: env
  Map,      // a, b: NH, c: env
  Tpl,      // a: text with \1 for the holes, args
  Lazy,     // a: symbol of a type alias, args: it is being worked out (recursive); see Res
  Rest,     // { ...r } = a without the names in args (StrLit)
  Attrs,    // a, b: EH of a JSX element: its attributes, as an object
  Global,   // globalThis: what is declared for every file
};
enum TupFlag : uint32_t { kOptional = 1u << 31, kRest = 1u << 30, kNameMask = (1u << 29) - 1 };

struct Ty {
  K k = K::Err;
  bool fresh = false;    // a literal type that widens
  uint32_t a = 0, b = 0, c = 0;
  std::vector<uint32_t> args, list2;
  S alias = 0;           // the name it was given: type Alias<aliasArgs> = ..
  std::vector<T> aliasArgs;
  bool operator==(const Ty&) const = default;
};

struct Sym {
  std::vector<DH> d;
  FileId mod = kNone;    // it is a module: a file
  string amb;            // ... or an ambient one: d are its Namespaces
  EH at;                 // ... or what f.name = v made, without a declaration; its type
  T type = 0;
};

// A member found: a symbol and what the type parameters around it stand for; or only a type.
struct Prop {
  S sym = 0;
  Env env = 0;
  T type = 0;       // when it does not come from the symbol as it is (mapped types)
  bool hasType = false, optional = false, readonly = false, strip = false;  // strip: -?
  EH at;            // f.name = v: where that is, when no declaration says it
  string name;
};

struct Sig {
  DH d;          // the declaration, or
  NH n;          // a function type without one
  Env env = 0;
  T recv = 0;    // the object it is called on
  S cls = 0;     // a constructor: its class (no declaration when that has none)
  std::vector<T> args;  // ... with these type arguments
  Env inferred = 0;     // what a call found for its own type parameters, on top of env
  T ret = 0;            // when it is given
  bool hasRet = false;
};
struct Par {
  string name;
  DH d;
  bool optional = false, rest = false;
};

struct Call {
  std::vector<Sig> sigs;  // the ones that fit; one: it is certain
  std::vector<Sig> open;  // none takes that many arguments: the ones that take more, or all; `sigs` is a guess among them then
  bool done = false;
};

enum Meaning : uint8_t { mValue = 1, mType = 2, mNamespace = 4, mAll = 7 };
enum class Tri : uint8_t { No, Maybe, Yes };

struct File {
  FileId id = kNone;
  wstring path;
  std::shared_ptr<const Info> stub;
  std::shared_ptr<const Body> body;
  bool triedBody = false;
  std::shared_ptr<const string> text;  // Src
  std::shared_ptr<const Options> opt;
};

// A name that was found: the symbol, or the import that brings it in (its index + 1) with `sym` what that leads to.
struct Found {
  S sym = 0;
  uint32_t imp = 0;
};

class Ctx {
 public:
  Ctx(const Workspace& ws, const std::atomic<bool>* cancel);

  // ---- files and declarations (symbols.cpp)
  uint32_t FileOf(FileId id, std::shared_ptr<const Info> known = nullptr);  // index into files; kNone
  uint32_t FileAt(const wstring& path);
  const Body* BodyOf(uint32_t f);
  const Options& Opt(uint32_t f);
  const Info& I(uint32_t f, uint32_t id) { return id & kBody ? *files[f].body : *files[f].stub; }
  const Info& I(DH d) { return I(d.f, d.id); }
  const Unit& U(DH d) { return *I(d).u; }
  const Decl& D(DH d) { return d ? U(d).decls[d.id & ~kBody] : none_; }
  DH First(S s) const { return s && !syms[s].d.empty() ? syms[s].d[0] : DH(); }  // empty for a module
  const Type& N(NH n) { return I(n.f, n.id).u->types[n.id & ~kBody]; }
  const Unit& U(NH n) { return *I(n.f, n.id).u; }
  const Expr& E(EH e) { return files[e.f].body->u->exprs[e.id]; }
  const Unit& U(EH e) { return *files[e.f].body->u; }
  NH Sub(NH n, TypeId t) { return {n.f, t | (n.id & kBody)}; }
  std::string_view Str(DH d, Atom a) { return U(d).atoms[a]; }
  std::string_view Name(DH d) { return !d ? std::string_view() : U(d).atoms[D(d).name]; }
  std::string_view Text(EH e, Span s) { return std::string_view(*files[e.f].body->text).substr(s.pos, s.len); }
  DH FromBody(uint32_t f, DeclId d);  // the handle of a declaration of the Unit with bodies
  DH ToBody(DH d);                    // the same one in the Unit with bodies; empty: there is none
  DH Parent(DH d) { const DeclId p = D(d).parent; return p == kNone ? DH() : DH{d.f, p | (d.id & kBody)}; }
  Info::Range Kids(DH d) { return !d ? Info::Range{} : I(d).Kids(d.id & ~kBody); }
  std::string_view Src(uint32_t f);   // the text of a file whose BodyOf was asked for, read again when that left it on disk
  DH Canon(DH d) { return d.id & kBody ? FromBody(d.f, d.id & ~kBody) : d; }

  // ---- symbols
  S SymOf(DH d);                 // the symbol a declaration is one of
  S Make(std::vector<DH> d);
  S AtSym(const Prop& p);  // for a Prop with `at`
  S ModSym(FileId file);
  S AmbSym(const string& name, uint32_t from);  // declare module "name"; 0: there is none
  uint8_t MeaningOf(S s);
  bool IsValue(S s, int depth = 0);  // there is something at run time: not a namespace of types only
  static uint8_t KindMeaning(DeclKind k);
  bool IsClassLike(S s);         // has instances: class, or a JS function that sets this.x
  Found Lookup(uint32_t f, bool body, std::string_view name, uint32_t pos, uint8_t meaning);
  S Global(uint32_t from, std::string_view name, uint8_t meaning = mAll);
  S Import1(uint32_t f, bool body, uint32_t i, uint8_t meaning);  // what an import leads to
  S Module(uint32_t f, std::string_view spec, bool require);      // 0: not there
  S Export(S mod, std::string_view name, uint8_t meaning);
  void Exports(S mod, std::vector<std::pair<string, S>>& out);
  S Whole(S mod);                // what "import * as" / require gives: "export =" or the module itself
  S InNamespace(S ns, std::string_view name, uint8_t meaning);
  S TypeName(NH n, uint8_t meaning, uint32_t* import = nullptr);  // the symbol a Name / Qualified / Import type names
  const Globals& G(uint32_t f);

  // ---- types (types: eval.cpp)
  T New(Ty t);
  const Ty& Y(T t) const { return *ty[t]; }
  bool Bad(T t) const { return ty[t]->k == K::Err; }  // not known, perhaps with a name
  T GlobalThis() { Ty t; t.k = K::Global; return New(std::move(t)); }
  T Lit(K k, std::string_view text, bool fresh = false);
  uint32_t StrId(std::string_view s);
  T Ref(S s, std::vector<T> args) { Ty t; t.k = K::Ref, t.a = s, t.args = std::move(args); return New(std::move(t)); }
  T ArrayOf(T e, bool ro = false) { Ty t; t.k = K::Arr, t.a = e, t.b = ro; return New(std::move(t)); }
  T Union(std::vector<T> parts, bool reduce = false);
  T Inter(std::vector<T> parts);
  T TypeOfNode(NH n, Env env);
  T Res(T t);           // a Lazy one as what it is
  T Eval(T t);          // also Cond, Idx, KeyOf, Map over known types, as far as that can be told
  T Subst(T t, Env env);
  Env Bind(Env env, DH param, T t);
  Env BindAll(Env env, const std::vector<std::pair<uint64_t, T>>& v);
  T EnvGet(Env env, uint64_t key);
  Env EnvOf(DH decl, const std::vector<T>& args, Env outer = 0);  // the type parameters of a declaration
  std::vector<DH> TypeParams(DH decl);
  std::vector<DH> TypeParams(S s);
  T AliasType(S s, std::vector<T> args);
  T Constraint(T param);
  T Apparent(T t);      // the interface behind a primitive, the constraint of a type parameter
  T NonNull(T t);
  bool HasNull(T t);
  T Widen(T t);         // of fresh literals; null and undefined
  T Regular(T t);       // not fresh
  T GlobalRef(uint32_t f, const char* name, std::vector<T> args = {});
  bool Refs(T t);       // it mentions type parameters
  bool IsLib(DH d);
  T InstanceOf(S cls, uint32_t f = kNone);   // C<any ..> / with its own parameters
  T ThisOf(DH inside, uint32_t pos);

  // ---- the types of declarations and expressions (exprs: infer.cpp)
  T TypeOfSym(S s, Env env = 0, T recv = 0);     // as a value
  T TypeOfDecl(DH d, Env env = 0);
  T TypeOfProp(const Prop& p);
  T TypeOfExpr(EH e);
  T TypeOfRef(EH e, S sym, T declared);          // as narrowed at that place (narrow.cpp)
  T NarrowBy(EH ref, T t, EH cond, bool truth, int depth);
  bool SameRef(EH a, EH b, int depth = 0);
  T Contextual(EH e, bool* any = nullptr);                            // what is expected where e stands; Err: nothing
  T ElementOf(T t, bool async = false);          // of what for..of goes over
  T Awaited(T t);
  T ReturnOf(DH fn, Env env);
  uint32_t OwnerOf(EH e) { return files[e.f].body->owner[e.id]; }
  bool ReadArgs(EH e, std::vector<EH>& out);
  bool RequireArg(EH call, string& spec, bool& dynamic);
  EH ValueOf(DH decl);                           // the expression that makes it: the initializer, or what an object / lambda is
  T EnumLitType(DH member);

  // ---- members and calls (members.cpp, calls.cpp)
  // Tri::Yes: found. No: the type does not have it. Maybe: can not be told.
  Tri GetProp(T t, std::string_view name, std::vector<Prop>& out, int depth = 0, T recv = 0);
  void Props(T t, std::vector<Prop>& out, int depth = 0, T recv = 0);
  T PropType(T t, std::string_view name);  // Err when it is not there; the union of what several give
  T IndexType(T t, T key);                 // t[key]
  T IndexSig(T t, bool number, DH* decl = nullptr, int depth = 0);
  void Bases(S s, const std::vector<T>& args, std::vector<T>& out);
  S BaseClass(S s, Env env, T* type = nullptr);
  void Sigs(T t, bool construct, std::vector<Sig>& out, int depth = 0);
  std::vector<Par> Params(const Sig& s);
  T ParType(const Sig& s, const Par& p, size_t i);
  T ParamAt(const Sig& s, const std::vector<Par>& ps, size_t i);  // of the i-th argument
  T RetType(const Sig& s);
  std::vector<DH> SigTypeParams(const Sig& s);
  Call Resolve(EH call);
  void Try(EH call, const Sig& s);
  T CallType(EH call);
  void InferTo(T target, T source, std::vector<std::pair<uint64_t, std::vector<T>>>& out, int depth, bool ret = false);
  Tri Assignable(T s, T t, int depth = 0);
  Tri SigAssignable(const Sig& s, const Sig& t, int depth);
  T JsxProps(EH tag);
  S JsxIntrinsic(uint32_t f, std::string_view name);

  // ---- text (print.cpp)
  string Print(T t);
  string PrintSig(const Sig& s, const char* arrow, bool withTypeParams = true);
  string FullName(S s);
  string PrintParam(DH p, Env env);
  string PrintTypeParams(S s);
  string PatternText(DH p);
  int printing_ = 0;

  bool Stop() {
    if (stopped) return true;
    if (++steps > maxSteps || ((steps & 63) == 0 && cancel && cancel->load(std::memory_order_relaxed))) stopped = true;
    return stopped;
  }
  bool Deep() const;  // the stack: nothing goes deeper then

  const Workspace& ws;
  const std::atomic<bool>* cancel;
  std::shared_ptr<Modules> mods;
  std::deque<File> files;
  std::unordered_map<FileId, uint32_t> fileIx;
  std::deque<Sym> syms;
  std::deque<Ty> tyStore;
  std::vector<const Ty*> ty;
  std::deque<string> strs;
  std::vector<std::vector<std::pair<uint64_t, T>>> envs;
  uint64_t steps = 0, maxSteps = 400000;
  bool stopped = false;
  bool strictNull = true;
  const char* stackTop = nullptr;
  uint32_t home = 0;  // the file the question is about: its project's libraries are used for all

  static constexpr T tErr = 0, tAny = 1, tUnknown = 2, tNever = 3, tVoid = 4, tUndefined = 5, tNull = 6, tString = 7,
                     tNumber = 8, tBoolean = 9, tBigInt = 10, tSymbol = 11, tObject = 12, tTrue = 13, tFalse = 14;

  DH Canon2(DH d) { return d ? Canon(d) : d; }
  bool IsLibName(T t, const char* n) { return IsLibNamed(t, n); }
  bool Own(DH d, std::string_view name, std::vector<S>& out) { return OwnMembers(d, false, name, out); }
  std::vector<T> HeritageOf(S s);  // the types a class or interface names as its bases, "implements" too

 protected:
  struct SvHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const { return std::hash<std::string_view>()(s); }
  };
  struct TyHash {
    size_t operator()(const Ty* t) const;
  };
  struct TyEq {
    bool operator()(const Ty* a, const Ty* b) const { return *a == *b; }
  };
  struct PairHash {
    size_t operator()(const std::pair<uint64_t, uint64_t>& p) const { return std::hash<uint64_t>()(p.first * 0x9E3779B97F4A7C15ull ^ p.second); }
  };
  std::unordered_map<const Ty*, T, TyHash, TyEq> tyIx_;
  std::unordered_map<string, uint32_t, SvHash, std::equal_to<>> strIx_;
  std::map<std::vector<std::pair<uint64_t, T>>, Env> envIx_;
  std::unordered_map<uint64_t, S> symIx_;
  std::unordered_map<FileId, S> modIx_;
  std::unordered_map<string, S> ambIx_, globalIx_;
  std::unordered_map<uint32_t, std::shared_ptr<const Globals>> globals_;
  std::unordered_map<string, std::shared_ptr<const Globals>> byDir_;
  struct Memory {
    uint32_t v;
    int low;
  };
  using Memo = std::unordered_map<std::pair<uint64_t, uint64_t>, Memory, PairHash>;
  struct Temp {
    Memo* m;
    std::pair<uint64_t, uint64_t> key;
    int low;
  };
  Memo nodes_, decls_, returns_, subst_, exprs_, evals_, assign_;
  std::vector<Temp> temp_;
  int low_ = INT_MAX, depth_ = 0;
  bool Known(Memo& m, uint64_t a, uint64_t b, T& out);
  void Keep(Memo& m, uint64_t a, uint64_t b, T v, int before);
  void Forget(int depth);
  std::unordered_set<uint64_t> narrowing_, busyPred_;
  // What is being worked out, with its place in the order: who runs into it again gets "not known", and what follows
  // from that is forgotten when it is done.
  using Busy = std::unordered_map<std::pair<uint64_t, uint64_t>, int, PairHash>;
  Busy busyExpr_, busyCond_, busyDecl_, busyRet_, busyAssign_, busySubst_;
  bool Enter(Busy& b, uint64_t k1, uint64_t k2, int& index);
  void Leave(Busy& b, uint64_t k1, uint64_t k2, int index);
  std::unordered_set<uint64_t> again_;
  std::unordered_map<uint64_t, std::pair<Call, int>> calls_;
  struct Trial {
    Sig sig;
    int depth;
    bool known;
  };
  std::unordered_map<uint64_t, Trial> inCall_;  // calls being resolved: the signature tried, as far as it is known
  std::set<std::pair<S, std::vector<T>>> busyAlias_;
  std::set<std::pair<S, std::string>> busyExport_;
  std::unordered_map<uint64_t, S> atSyms_;
  inline static const Decl none_{};
  std::set<std::pair<uint64_t, uint32_t>> busyImport_;
  std::unordered_map<uint64_t, bool> generic_;

  T TypeOfNode0(NH n, Env env);
  T TypeOfExpr0(EH e);
  T DeclaredType0(DH d, Env env);
  T Eval0(T t);
  T NameType(NH n, Env env);
  T ArrayOrRef(S s, std::vector<T> args);
  void Resolve0(EH call, Call& out);
  void Order(std::vector<Sig>& sigs);
  bool ComputedName(DH d, string& out);  // { [Role.Admin]: .. }: "admin"
  string NameOf(DH d) {
    string s(Name(d));
    if (s.starts_with("[")) ComputedName(d, s);
    return s;
  }
  std::vector<T> EnumKeys(T t);  // the members of enums in a type of keys
  T EnumValue(DH d);  // StrLit / NumLit; Err when it is not told
  T Discriminate(T c, EH obj);
  void Resolve1(EH call, T callee, bool ctor, Call& out);
  bool ContextSensitive(EH e);
  T LambdaParam(DH p);
  void ObjectParts(DH obj, std::vector<EH>& spreads);
  std::string_view After(EH a, bool* paren = nullptr);
  std::string_view OpText(EH e);
  T Assigned(DH b, T first);
  T Grown(DH b);
  T FieldWrites(DH b);
  T RestOf(DH d, EH i);
  bool ConstContext(EH e);
  bool WantsLiteral(T c, T t, int depth = 0);
  T PropOrIndex(T c, std::string_view name);
  bool Broken(EH e);
  bool Banged(EH e);
  bool open_ = false;  // Contextual: for the names in a literal, type parameters found from it do not count
  struct Closed {      // that is for the literal and what is around it only: what other things are is remembered
    bool& open;
    const bool was;
    explicit Closed(bool& o) : open(o), was(o) { o = false; }
    ~Closed() { open = was; }
  };
  T ThisAt(uint32_t f, uint32_t pos);
  T ThisOfObject(uint32_t f, DeclId obj);
  T Lit_(K k, const string& s);
  T Arith(T l, T r, bool plus);
  T BinaryType(EH e);
  T ArrayType(EH e);
  EH Root(EH e);
  bool Mentioned(EH root, EH cond);
  bool NarrowableTo(T v, T lit);
  T NarrowSwitch(EH ref, T t, EH on, uint32_t pos);
  bool FileScope(uint32_t f, bool body, std::string_view name, uint8_t meaning, Found& out, DeclId ns);
  void Augment(S mod, std::string_view name, std::vector<DH>& out);
  Tri Assignable0(T s, T t, int depth);
  T CondType(T check, NH ext, NH yes, NH no, Env env, T self);
  DH MapKey(NH n);
  NH awaited_;
  std::unordered_map<T, T> named_;  // a union -> the same one with the name of an alias
  T MapSource(NH n, Env env);
  bool MapProp(const Ty& y, const Prop* from, std::string_view name, T key, Prop& out);
  bool IsLiteralObject(T t);
  bool AssignedOnly(S s);
  void Exported(S s, std::string_view name, std::vector<Prop>& out);
  void Expando(T fn, std::string_view name, std::vector<Prop>& out);  // what was assigned to a function: f.x = 1
  Tri FunctionProp(bool ctor, std::string_view name, std::vector<Prop>& out, int depth, T recv);
  bool OwnMembers(DH d, bool statics, std::string_view name, std::vector<S>& out);
  T EnumBase(T t);
  bool Written1(T t);  // the type of an object literal
  Tri ArgsAssignable(const std::vector<T>& a, const std::vector<T>& b, int depth);
  Tri SourceParam(T s, T t, int depth);
  Tri SourceInter(T s, T t, int depth);
  NH RetNode(const Sig& s);
  Tri MatchTemplate(const string& text, const Ty& t, std::vector<string>* out);
  static size_t Count(const std::vector<std::pair<uint64_t, std::vector<T>>>& f);
  Env EnvNow(const std::vector<std::pair<uint64_t, std::vector<T>>>& f);
  T Combine(const std::vector<T>& v, DH param, T ret, bool ofReturn);
  Tri LambdaFits(EH e, T want);
  bool IsLibNamed(T t, const char* name);
  bool Mentions(T t, const std::vector<DH>& names);
  T RetTypeOpen(const Sig& s);
  T PredicateOf(DH fn);  // the type a function without a written result tells its first parameter to have; tErr: none
  S JsxNamespace(uint32_t f);
  S FileOwn(uint32_t f, std::string_view name);
  T JsxElement(uint32_t f);
  std::unordered_map<uint32_t, S> jsx_;
  std::unordered_set<uint64_t> fromReturn_;
  bool IsObjectItself(T t);
  bool HasBase(S s);
  bool IsAttribute(EH tag, EH assign);
  T ValuePath(NH n);
  Env Bind2(Env env, uint64_t key, T t) { return BindAll(env, {{key, t}}); }
  std::map<std::pair<S, std::vector<T>>, std::vector<T>> bases_;
  bool Generic(DH d);
  string PrintAt(T t, int depth, int prec);
  string PrintAt1(T t, int depth, int prec);
  std::vector<T> inPrint_;
  bool part_ = false;  // Assignable0: the target is a part of an intersection
  T FilterUnion(T t, const std::function<bool(T)>& keep);
  T NarrowInstance(T t, T c);
  T NarrowTypeof(T t, std::string_view what, bool truth);
  T NarrowEqual(T t, T lit, bool truth);
  T NarrowMember(T t, std::string_view prop, T lit, bool truth);
  T Truthy(T t, bool truth);
  bool Written(EH ref, Span in, uint32_t pos = kNone);  // is it assigned to there (before `pos`)?
  DeclId FnAt(uint32_t f, uint32_t pos);
};

}  // namespace lang::ts
