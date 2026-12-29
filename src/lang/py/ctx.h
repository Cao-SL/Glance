// Python resolver: one question (see sema.cpp for how it all hangs together).
#pragma once
#include <climits>

#include "../sema.h"
#include "info.h"

namespace lang::py {

using T = uint32_t;  // a type, index into Ctx::ty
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
  bool operator==(const EH&) const = default;
  explicit operator bool() const { return f != kNone && id; }
  uint64_t key() const { return (uint64_t)f << 32 | id; }
};

// What a name leads to: a declaration, a module, or (fields of a namedtuple("P", "x y")) a place in the text.
struct Ent {
  DH d;
  uint32_t mod = 0;  // index into Ctx::mods, 0: none
  EH at;             // the string with the name
  Span place;        // ... and where it is in there
  bool operator==(const Ent& o) const { return d == o.d && mod == o.mod && at == o.at && place.pos == o.place.pos; }
  explicit operator bool() const { return d || mod || at; }
};

enum class K : uint8_t {
  Unk,    // not known
  Any,
  None,
  Never,
  Inst,   // a, b: DH of the class; args
  Cls,    // the class itself: a, b, args
  Func,   // a, b: DH of the function; c: 1 = its first parameter is bound; args: [what it was taken from, the class it was found in (Inst)]
  Over,   // args: the overloads (Func)
  Mod,    // a: index into Ctx::mods
  Tup,    // a tuple of known length: args
  Union,  // args
  TVar,   // a, b: DH of the TypeVar's variable or the TypeParam
  Call,   // Callable[[args..], ret]: the result last; b: 1 = the parameters are not told
  Lit,    // a: text, b: 0 str, 1 int, 2 bool, 3 bytes
  Super,  // args: [the object, the class (Inst) behind which to look]
  Self,   // the type of the object a method is called on
  Gen,    // a generator: args[0] what it yields; b: async
  Coro,   // what an async function gives: args[0] once awaited
  Named,  // an instance of a built-in class that no stub describes: a: name; args
  NCls,   // ... that class
};

struct Ty {
  K k = K::Unk;
  uint32_t a = 0, b = 0, c = 0;
  std::vector<T> args;
  bool operator==(const Ty&) const = default;
};

using Env = std::vector<std::pair<uint64_t, T>>;  // type variables (DH::key) and what they stand for

struct ClassInfo {
  DH d;
  std::vector<T> bases;             // Inst / Named
  std::vector<uint64_t> tparams;
  std::vector<T> mro;               // the class itself first, in terms of its own type variables
  bool open = false;                // a base is not known
  bool isEnum = false, typedDict = false, tuple = false, protocol = false, data = false;
  struct Field {
    string name;
    EH at;
    Span place;
    EH type;
  };
  std::vector<Field> fields;        // of a class made by namedtuple(..)
  bool named = false;               // NamedTuple itself is a base
  T items = 0;                      // tuple[int, str] is a base
};

struct Found {  // a member
  Ent e;
  T owner = 0;     // the class it was found in, with its arguments (Inst); 0: a module
  bool meta = false;  // found in the class of the class
};

enum class Tri : uint8_t { No, Maybe, Yes };

struct File {
  FileId id = kNone;
  wstring path;
  bool library = false;
  enum Special : uint8_t { Plain, Typing, Builtins, Collections, Enum, Abc } special = Plain;
  std::shared_ptr<const Info> stub;
  std::shared_ptr<const Body> body;
  bool tried = false;
};

struct ModRef {
  uint32_t f = kNone;  // its file
  wstring dir;         // of a package: where its modules are
};

struct Argu {
  string name;     // name=value
  EH e;
  T t = 0;         // when there is no expression
  bool star = false, dstar = false;
};

struct Param {
  DH d;
  string name;
  bool optional = false, args = false, kwargs = false;
  bool keywordOnly = false, positionalOnly = false;
};

// Names under which typing has something that is no ordinary class.
enum class Sp : uint8_t {
  None, Any, Optional, Union, Callable, ClassVar, Final, Annotated, Literal, Self, Never, Required, TypeGuard, LiteralString, Unpack, Generic, Protocol,
  Alias /* List, Dict ..: the class of the same name in lower case, or see AliasOf */, Type, Tuple, TypeAlias, NamedTuple, TypedDict, Concatenate,
};

class Ctx {
 public:
  Ctx(const Workspace& ws, const std::atomic<bool>* cancel);

  // ---- files and declarations (names.cpp)
  uint32_t FileOf(FileId id);  // index into files; kNone
  uint32_t FileAt(const wstring& path);
  const Body* BodyOf(uint32_t f);
  const Info& I(uint32_t f, uint32_t id) { return id & kBody ? *files[f].body : *files[f].stub; }
  const Info& I(DH d) { return I(d.f, d.id); }
  const Unit& U(DH d) { return *I(d).u; }
  const Decl& D(DH d) { return d ? U(d).decls[d.id & ~kBody] : none_; }
  const Type& N(NH n) { return I(n.f, n.id).u->types[n.id & ~kBody]; }
  const Unit& U(NH n) { return *I(n.f, n.id).u; }
  const Expr& E(EH e) { return files[e.f].body->u->exprs[e.id]; }
  const Unit& U(EH e) { return *files[e.f].body->u; }
  NH Sub(NH n, TypeId t) { return {n.f, t | (n.id & kBody)}; }
  EH Sub(EH e, ExprId x) { return {e.f, x}; }
  EH Arg(EH e, uint32_t i) { return {e.f, U(e).lists[E(e).args.first + i]}; }
  std::string_view Name(DH d) { return d ? std::string_view(U(d).atoms[D(d).name]) : std::string_view(); }
  std::string_view Name(EH e) { return U(e).atoms[E(e).name]; }
  std::string_view Text(EH e) { return std::string_view(*files[e.f].body->text).substr(E(e).span.pos, E(e).span.len); }
  DH FromBody(uint32_t f, DeclId d);  // the handle of a declaration of the Unit with bodies
  DH ToBody(DH d);                    // the same one in the Unit with bodies; empty: there is none
  DH Parent(DH d) { const DeclId p = D(d).parent; return p == kNone ? DH() : DH{d.f, p | (d.id & kBody)}; }
  NH TypeOf(DH d) { return {d.f, D(d).type | (d.id & kBody)}; }
  bool IsFn(DH d) { const DeclKind k = D(d).kind; return k == DeclKind::Function || k == DeclKind::Method || k == DeclKind::Property; }
  bool IsVar(DH d) { const DeclKind k = D(d).kind; return k == DeclKind::Variable || k == DeclKind::Field || k == DeclKind::Local; }
  uint32_t Builtins() { return builtins_; }

  // ---- names
  uint32_t ModOf(const Module& m);
  uint32_t ModOfFile(uint32_t f);
  uint32_t Resolve(uint32_t f, std::string_view name);
  // The names bound where `pos` is, outwards. `scope`: the scope they were found in (kNone: the file or the built-in names).
  bool Lookup(uint32_t f, bool body, std::string_view name, uint32_t pos, std::vector<Ent>& out, DeclId* scope = nullptr, std::vector<uint32_t>* imports = nullptr);
  void In(uint32_t f, bool body, DeclId scope, Atom a, uint32_t pos, bool localsOnly, std::vector<Ent>& out, std::vector<uint32_t>* imports);
  void Follow(uint32_t f, bool body, uint32_t import, std::vector<Ent>& out, int depth = 0);
  void Export(uint32_t mod, std::string_view name, std::vector<Ent>& out, int depth = 0);
  // offer: for a list to choose from: without what a module only imports for itself.
  void Exports(uint32_t mod, std::vector<std::pair<string, Ent>>& out, bool star, int depth = 0, bool offer = false);
  bool Private(uint32_t f, uint32_t import, const std::vector<Ent>& to);  // it is only there for the module itself
  void Names(uint32_t f, uint32_t pos, std::vector<std::pair<string, Ent>>& out);  // every visible one
  void Source(const Ent& e, std::vector<Ent>& out);  // the same thing in the .py when `e` is in a stub, else e
  void Tidy(std::vector<Ent>& v);  // without duplicates, and without what only stands in for a missing import
  DH OuterClass(DH fn);   // the class a function is a method of; empty: none
  DeclId FnAt(uint32_t f, uint32_t pos);  // in the body Unit

  // ---- types (types.cpp)
  T New(Ty t);
  const Ty& Y(T t) const { return *ty[t]; }
  bool Bad(T t) const { return ty[t]->k <= K::Any; }
  uint32_t StrId(std::string_view s);
  std::string_view Str(uint32_t id) const { return strs[id]; }
  T Inst(DH c, std::vector<T> args = {}) { return New({K::Inst, c.f, c.id, 0, std::move(args)}); }
  T Cls(DH c, std::vector<T> args = {}) { return New({K::Cls, c.f, c.id, 0, std::move(args)}); }
  T Lit(std::string_view text, uint32_t kind) { return New({K::Lit, StrId(text), kind}); }
  T Builtin(const char* name, std::vector<T> args = {});  // an instance
  T Typing(const char* name, std::vector<T> args = {});   // an instance of a class of typing; tUnk without it
  bool IsBuiltin(T t, const char* name);                  // an instance of that class
  T Union(const std::vector<T>& parts);
  template <class F> void Each(T t, F&& f) {  // the parts of a union
    if (Y(t).k != K::Union) return f(t);
    const std::vector<T> parts = Y(t).args;
    for (T x : parts) f(x);
  }
  T NonNone(T t);
  T Widen(T t);                // literals as what they are
  T Subst(T t, const Env& env, T self = 0, bool erase = false);  // erase: type variables without a value are not known
  bool Open(T t);              // it mentions type variables or Self
  T Annotation(NH n);          // what is written there, as the type of a value
  T TypeExpr(EH e);            // the same for an expression
  T EntType(const Ent& e, std::vector<T> args, bool have);  // a name in an annotation
  Sp SpecialOf(const Ent& e, std::string_view* name);
  T Special(Sp s, std::string_view name, const std::vector<T>& args, bool have);
  void TypeEnts(NH n, std::vector<Ent>& out);  // what a Name / Qualified names
  T TypeArg(NH n);
  T AliasOf(std::string_view name, const std::vector<T>& args);
  ClassInfo& Class(DH d);
  DH ClassOf(T t) const { const Ty& y = Y(t); return y.k == K::Inst || y.k == K::Cls ? DH{y.a, y.b} : DH(); }
  Env ClassEnv(T inst);
  T AsClass(T t);              // the instance whose class has the members of t: str for a literal, function for a Func; 0: none
  T Base(T inst, DH cls);      // the instance as one of a base class, with its arguments; 0: it is none
  bool Protocol(DH c) { return Class(c).protocol; }
  Tri Assignable(T a, T p, int depth = 0);
  Tri Assignable0(T a, T p, int depth);
  void Unify(T p, T a, Env& env, int depth = 0);
  T Generic(DH c);             // the class with its own type variables

  // ---- values (infer.cpp)
  T DeclType(DH d);            // of the thing as a value, in terms of the class's type variables
  T EntValue(const Ent& e);
  T AsTuple(T t);  // what a named tuple holds, 0: not one
  T FieldType(const ClassInfo& c, const ClassInfo::Field& f);
  T ParamType(DH p);
  T Returns(DH fn);            // what a call gives (Coro for an async one)
  T TypeOfExpr(EH e);
  T NameType(EH e);            // of a name at its place
  T Narrow(EH ref, T t, int64_t since = -1);  // since: only by what comes behind that place, where nothing writes to it
  uint32_t EndOf(EH value, int depth = 0);     // of what is written of it
  T NarrowBy(EH ref, T t, EH cond, bool truth, int depth);
  bool SameRef(EH a, EH b, int depth = 0);
  T Element(T t, bool async);
  T Awaited(T t);
  T ItemOf(T t, EH index);
  T CallType(EH call);
  struct Chosen {
    std::vector<T> fns;        // the functions that fit
    T ret = 0;
  };
  Chosen CallOf(EH call);      // memoized
  std::vector<Argu> Args(EH call);
  Chosen CallWith(T callee, std::vector<Argu>& args, ExprId except = 0, Env* env = nullptr, int depth = 0);
  T CallNoArgs(T callee) {
    std::vector<Argu> none;
    return CallWith(callee, none).ret;
  }
  T Method(T obj, const char* name);  // the result of obj.name() ; tUnk
  std::vector<Param> Params(DH fn);
  // The members `name` of a value; No: it has none, Maybe: can not be told.
  Tri Member(T t, std::string_view name, std::vector<Found>& out, int depth = 0);
  T MemberType(T t, std::string_view name);
  T FoundType(const Found& f, T obj);
  void Members(T t, std::vector<std::pair<string, Found>>& out);
  bool Own(DH cls, std::string_view name, std::vector<Ent>& out, bool instance);
  EH Decorator(DH fn, uint32_t i);
  T Decorated(DH fn, T f);
  T ArgType(Argu& a);
  bool Match(const std::vector<Param>& ps, std::vector<Argu>& args, bool bound, std::vector<int>& to);  // argument -> parameter
  void Guess(EH member, std::vector<Ent>& out);  // by the names that are used of a value of unknown type
  bool ByTruth(EH e, std::vector<std::pair<EH, bool>>& out);

  // ---- text (print.cpp)
  string Print(T t, int depth = 0);
  string Signature(DH fn, bool types, bool bound = false);
  string Label(const Ent& e);
  string QualName(DH d);
  string ModName(uint32_t mod);
  string DocOf(DH d);
  string HoverText(const Ent& e, T type, EH at);

  bool Stop() {
    if (stopped) return true;
    if (++steps > maxSteps || ((steps & 63) == 0 && cancel && cancel->load(std::memory_order_relaxed))) stopped = true;
    return stopped;
  }
  bool Deep() const;

  static constexpr T tUnk = 0, tAny = 1, tNone = 2, tNever = 3, tSelf = 4, tDots = 5;

  const Workspace& ws;
  const std::atomic<bool>* cancel;
  std::shared_ptr<Modules> mods_;
  std::deque<File> files;
  std::unordered_map<FileId, uint32_t> fileIx;
  std::deque<ModRef> mods;
  std::deque<Ty> tyStore;
  std::vector<const Ty*> ty;
  std::deque<string> strs;
  uint64_t steps = 0, maxSteps = 150000;
  bool stopped = false;
  void SetHome(uint32_t f);  // the file the question is about: its environment gives the built-in names

 private:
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
  std::unordered_map<const Ty*, T, TyHash, TyEq> tyIx_;
  std::unordered_map<string, uint32_t, SvHash, std::equal_to<>> strIx_;
  std::unordered_map<string, uint32_t, SvHash, std::equal_to<>> resolved_;  // file | name -> module
  std::unordered_map<uint32_t, uint32_t> modOfFile_;
  std::unordered_map<wstring, uint32_t> modOfDir_;
  std::unordered_map<uint64_t, std::unique_ptr<ClassInfo>> classes_;
  std::unordered_map<uint64_t, std::pair<Chosen, int>> calls_;
  std::unordered_map<string, T, SvHash, std::equal_to<>> builtinIx_;
  // What was worked out; and what is being worked out, with its place in the order: who runs into it again gets "not
  // known", and what follows from that is not remembered (cut_).
  struct Memo {
    std::unordered_map<uint64_t, T> known;
    std::unordered_map<uint64_t, int> busy;
  };
  Memo exprs_, decls_, returns_, notes_, alias_;
  std::vector<uint8_t> open_;  // 1: no, 2: yes
  std::unordered_map<uint64_t, T> guess_;  // for the expressions that are being worked out
  int order_ = 0, cut_ = INT_MAX;
  template <class F> T Once(Memo& m, uint64_t key, F&& f) {
    if (auto it = m.known.find(key); it != m.known.end()) return it->second;
    if (auto it = m.busy.find(key); it != m.busy.end()) {
      cut_ = std::min(cut_, it->second);
      if (&m != &exprs_ || guess_.empty()) return tUnk;
      const auto g = guess_.find(key);
      return g == guess_.end() ? tUnk : g->second;
    }
    if (Stop() || Deep()) return tUnk;
    const int at = ++order_, before = cut_;
    cut_ = INT_MAX;
    m.busy.emplace(key, at);
    const T r = f();
    m.busy.erase(key);
    order_--;
    if (cut_ >= at) {
      if (!stopped) m.known.emplace(key, r);
      cut_ = before;
    } else {
      cut_ = std::min(cut_, before);
    }
    return r;
  }
  std::unordered_set<uint64_t> narrowing_, exporting_;
  std::unordered_set<uint64_t> structural_;
  std::unordered_map<uint64_t, Tri> fits_;
  uint32_t builtins_ = kNone, typing_ = kNone, home_ = 0;
  const char* stackTop_ = nullptr;
  inline static const Decl none_{};

  T TypeOfExpr0(EH e);
  T DeclType0(DH d);
  T BinaryType(EH e);
  T LambdaParam(DH p);
  void Fields(ClassInfo& c, EH call);
  bool AllHas(uint32_t mod, std::string_view name, int depth);
  T Meta(DH cls);
  T FromValue(DH var, EH value);  // X = <a type>: the type X stands for; tUnk: it is a value
  void Fill(ClassInfo& c);
  T CallFunc(T fn, std::vector<Argu>& args, ExprId except, Tri& fits, Env* out);
  void Writes(DH d, std::vector<EH>& out);  // the values of a variable besides its first one
  T SpecialCall(EH call, std::string_view name, const Ent& e, bool& done);
};

inline void Add(std::vector<Ent>& v, const Ent& e) {
  if (e && std::find(v.begin(), v.end(), e) == v.end()) v.push_back(e);
}

}  // namespace lang::py
