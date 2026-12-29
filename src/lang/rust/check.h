// Rust: what one question knows. A Check follows only what the question needs: modules and names (names.cpp), types,
// traits and methods (types of written types in typing.cpp, traits in traits.cpp, expressions in infer.cpp), and how
// they read (print.cpp). sema.cpp asks.
//
// What is kept between questions is in the Store: the tables of files (Info) and, for each library crate, where its
// impls are. Everything of it can be dropped at any time.
#pragma once
#include "../sema.h"
#include "flags.h"
#include <intrin.h>
#include <condition_variable>
#include <list>

#include "project.h"

namespace lang { const Frontend* RustFrontend(); const Semantics* RustSemantics(); }

namespace lang::rust {

inline uint32_t Hash(std::string_view s) {
  uint32_t h = 2166136261u;
  for (unsigned char c : s) h = (h ^ c) * 16777619u;
  return h < 16 ? h + 16 : h;  // (0..15: see HeadOf)
}
// A name without r#
// The text of a file can be newer than what is known about it (it is being edited): places may lie behind its end.
inline std::string_view Cut(std::string_view s, size_t pos, size_t len) { return pos < s.size() ? s.substr(pos, len) : std::string_view(); }
inline std::string_view Plain(std::string_view s) { return s.starts_with("r#") ? s.substr(2) : s; }

// What an impl is for: the hash of a name, or one of these.
enum Head : uint32_t { H_Any = 0, H_Ref = 1, H_Ptr, H_Slice, H_Array, H_Tuple, H_Fn, H_Dyn, H_Never, H_Other, H_Blanket /* only what is for every type */ };

// A file's Unit with what makes looking things up in it quick.
struct Info {
  std::shared_ptr<const Unit> u;
  std::shared_ptr<const string> text;  // with bodies only
  std::vector<uint32_t> start;   // children of declaration d: kids[start[d + 1] .. start[d + 2]); of the file: d = kNone
  std::vector<DeclId> kids;
  std::vector<std::pair<uint32_t, DeclId>> names;   // hash of the name, not local (items of blocks are here too)
  std::vector<std::pair<uint32_t, DeclId>> locals;  // Local, Param, Label
  std::vector<std::pair<uint32_t, uint32_t>> uses;  // hash of the alias, import
  std::vector<uint32_t> globs, includes;
  struct Impl {
    uint32_t trait, head;  // trait: 0 without one
    DeclId d;
  };
  std::vector<Impl> impls;
  std::vector<ExprId> parent;  // of an expression; with bodies only
  Info(std::shared_ptr<const Unit> unit, std::shared_ptr<const string> t);
  size_t Bytes() const;
  const string& S(Atom a) const { return u->atoms[a]; }
  std::pair<const DeclId*, const DeclId*> Kids(DeclId d) const { return {kids.data() + start[d + 1], kids.data() + start[d + 2]}; }
};

// The files `mod x;` can stand for, the declaration `d` of the file `path`. beside: its modules are in its own folder.
wstring IncludePath(const Info& in, uint32_t import, const wstring& path);
std::vector<wstring> ModuleFiles(const Info& in, DeclId d, const wstring& path, bool beside, bool& byPath);

// Where the impls and macros of a library crate are.
struct CrateIndex {
  struct Impl {
    uint32_t trait, head, file;
    DeclId d;
  };
  struct File {
    wstring path;
    uint32_t parent;  // kNone: the root
    DeclId mod;       // its declaration in the parent
  };
  std::vector<File> files;
  std::vector<Impl> impls;  // by trait, head
  std::vector<Impl> macros;  // trait: hash of the name; exported ones
  size_t Bytes() const;
};

class Store {
 public:
  static std::shared_ptr<Store> Get();
  static void Drop();
  std::shared_ptr<const Info> InfoOf(const wstring& path, const std::shared_ptr<const Unit>& u, const std::shared_ptr<const string>& text);
  std::shared_ptr<const CrateIndex> Kept(const Crate& c);
  std::shared_ptr<const CrateIndex> IndexOf(const Crate& c, const std::atomic<bool>* cancel);
  string Report();
  // where the parent of a file is, as it was found last
  bool Parent(const wstring& file, wstring& parent);
  void SetParent(const wstring& file, const wstring& parent);

 private:
  struct Entry {
    wstring key;
    std::shared_ptr<const Info> v;
    size_t bytes;
  };
  std::mutex mu_;
  std::list<Entry> lru_;
  std::unordered_map<wstring, std::list<Entry>::iterator> at_;
  size_t bytes_ = 0;
  std::unordered_map<wstring, std::shared_ptr<const CrateIndex>> crates_;
  size_t crateBytes_ = 0;
  std::unordered_map<wstring, wstring> parents_;
  std::unordered_map<wstring, std::shared_ptr<std::mutex>> build_;
};

// ---------------------------------------------------------------- items
struct Item {
  enum Kind : uint8_t { None, Decl, Prim, Use, Made } k = None;  // Decl with d == kNone: a file as a module. Use: an import nobody can
  // follow. Made: a type core makes with a macro, f says which (see MadeByCore)
  FileId f = kNone;
  DeclId d = kNone;  // Prim: which
  explicit operator bool() const { return k != None; }
  bool operator==(const Item&) const = default;
};
using Items = std::vector<Item>;
enum Ns : uint8_t { N_Type = 1, N_Value = 2, N_Macro = 4, N_All = 7 };

enum PrimId : uint8_t { P_bool, P_char, P_str, P_i8, P_i16, P_i32, P_i64, P_i128, P_isize, P_u8, P_u16, P_u32, P_u64, P_u128, P_usize, P_f16, P_f32, P_f64, P_f128, P_Count };
extern const char* const kPrims[P_Count];

// ---------------------------------------------------------------- types
enum class TK : uint8_t { Adt, Param, Ref, Ptr, Slice, Array, Tuple, Fn, Prim, Never, Dyn, Opaque, Closure, FnDef, Proj, Var, Const };
struct Ty;
using T = const Ty*;  // null: not known

struct Bound {
  Item trait;
  std::vector<T> args;
  std::vector<std::pair<std::string_view, T>> assoc;
};
struct Subst {
  std::vector<std::pair<Item, T>> v;  // a TypeParam; a trait: its Self
  T Get(const Item& i) const {
    for (auto& [k, t] : v)
      if (k == i) return t;
    return nullptr;
  }
};
struct Ty {
  TK k;
  uint8_t lit = 0;  // Var: 1 an integer, 2 a float. Ref, Ptr: mut. Adt: what project_ref (1), project (2) of pin_project give: the fields are references
  Item def;         // Adt, Param (a trait: its Self), FnDef (function, struct, variant), Proj (the trait), Closure (its Decl)
  uint32_t n = 0;   // Prim, Var
  T a = nullptr;    // Ref, Ptr, Slice, Array; Fn: the result; Proj: of what
  std::vector<T> args;        // Adt, Tuple, Fn; Proj: of the trait and of itself
  std::vector<Bound> bounds;  // Dyn, Opaque
  std::string_view s;         // Proj: the name; Const; Array: the length
  Subst sub;                  // FnDef
  bool flex = false, gen = false;  // has Vars or Projs, Params inside
};

struct Seg {
  std::string_view name;
  List args;
};
struct Path {
  std::vector<Seg> segs;
  bool global = false, loose = false, prefix = false;  // prefix: more of it follows
  TypeId self = 0;  // <T as Trait>::..., an Index or a type
};
// What a path leads to. When it is a part of a type (an associated function, a variant): of which.
struct Found {
  Items items;
  Subst sub;
  T self = nullptr;
  T type = nullptr;  // a type that is not an item: <T>::Item
  bool sure = true;
};

struct Pred {
  T t = nullptr;
  Bound b;
};
struct Sig {
  std::vector<T> params;
  T ret = nullptr;
  bool self = false;  // params[0] is self
  bool ok = false;
};
struct Callee {
  Item fn;
  Subst sub;
  T self = nullptr;  // the type the method was found for
  Items others;      // when it is not certain
  bool sure = true;
};
struct ImplFit {
  Item impl;
  Subst sub;
  Tri sure = Tri::No;
};

inline uint64_t Mix(uint64_t h, uint64_t v) {
  h = (h * 0xD6E8FEB86659FD93ull + v + 1) * 0x9E3779B97F4A7C15ull;  // (not symmetric: both are small numbers)
  return h ^ h >> 29;
}

class Check {
 public:
  Check(const Workspace& ws, FileId body, const std::atomic<bool>* cancel);

  // ---- files
  const Info* File(FileId f);  // null: cannot be read. Of body(): with its bodies
  bool Ready() const { return b_ && b_->u->bodies; }
  FileId body() const { return body_; }
  const Info& B() const { return *b_; }
  const Decl& D(const Item& i) { return File(i.f)->u->decls[i.d]; }
  std::string_view NameOf(const Item& i);
  bool Is(const Item& i, DeclKind k) { return i.k == Item::Decl && i.d != kNone && D(i).kind == k; }
  bool IsModule(const Item& i) { return i.k == Item::Decl && (i.d == kNone || IsMod(D(i))); }
  bool Stop() { return stop_ || (stop_ = ++steps_ > limit_ || (cancel_ && *cancel_)); }
  void MoreSteps() { steps_ = 0, stop_ = cancel_ && *cancel_; }

  // ---- modules (names.cpp)
  struct Home {
    uint32_t crate = kNone;
    Item parent;        // the module that has `mod x;`; None for a crate root
    DeclId decl = kNone;  // that declaration, in parent.f
    bool dirMod = true;   // its modules are beside it
    bool done = false;
    bool included = false;  // by include!: a part of parent
  };
  const Home& HomeOf(FileId f);
  Item FindModuleFile(const Item& mod);
  Item FindIncluded(FileId f, uint32_t import);
  std::unordered_map<uint64_t, Item> moduleFiles_;
  uint32_t circles_ = 0;  // how often a search was cut short because it was under way already
  Item Included(FileId f, uint32_t import);   // the file of an include!
  Item ModuleOf(FileId f, DeclId d);          // around a declaration
  Item ParentModule(const Item& m);
  Item CrateRoot(FileId f);
  Item ModuleFile(const Item& mod);           // of mod x;
  uint32_t CrateOf(FileId f) { return HomeOf(f).crate; }
  Item RootOf(uint32_t crate);
  // Behind a #[cfg]: No: it is false in this crate. Maybe: it needs a feature that is not on by itself.
  Tri On(const Item& i);
  bool Live(const Item& i) { return On(i) != Tri::No; }
  Tri OnImport(FileId f, uint32_t import);
  bool LiveImport(FileId f, uint32_t import) { return OnImport(f, import) != Tri::No; }
  Tri Cfg(FileId f, uint32_t from, uint32_t to);
  void Prefer(Items& v);  // of several that are there for different features: the ones that are on
  bool NoStd(uint32_t crate);
  DeclId ScopeAt(const Info& in, uint32_t pos);
  void InModule(const Item& m, std::string_view name, uint8_t ns, const Item& from, Items& out, int depth = 0);
  void Visible(const Item& scope, std::string_view name, uint8_t ns, uint32_t pos, Items& out);  // a single name, from a declaration outwards
  void UseTarget(FileId f, uint32_t import, uint8_t ns, Items& out, int depth = 0);
  bool Resolve(const Path& p, const Item& scope, uint8_t ns, uint32_t pos, Found& out, int depth = 0);
  Path PathOfType(const Unit& u, TypeId t);
  Path PathOfExpr(const Unit& u, ExprId e);
  Item Known(const char* path);               // "core::iter::Iterator"
  bool IsKnown(const Item& i, const char* path) { return i && Known(path) == i; }
  void External(FileId f, std::string_view name, Items& out);
  Item MacroOf(FileId file, std::string_view name, int depth);  // of a #[macro_use] mod
  Item FindMacro(std::string_view name, const Item& scope, uint32_t pos);
  uint32_t TypeChildren(const Item& i, std::vector<DeclId>& out);  // its type and const parameters
  Item Child(const Item& of, std::string_view name, uint8_t ns);
  bool FitsNs(const Info& in, DeclId d, uint8_t ns);
  Item LocalAt(std::string_view name, uint32_t pos);
  // everything a module has, for lists and for the traits in scope
  void Everything(const Item& m, const Item& from, const std::function<void(std::string_view, const Item&)>& each, int depth = 0);

  // ---- types (typing.cpp)
  T Make(Ty t);
  T MakeRef(T a, bool mut);
  T MakePrim(uint32_t p);
  T MakeAdt(const Item& def, std::vector<T> args);
  T MakeKnown(const char* path, std::vector<T> args);
  T Unit0();
  T Never();
  T Fresh(uint8_t lit = 0);
  T Shallow(T t);      // a Var's value, a Proj worked out
  T Deep(T t, int depth = 0);
  T Apply(T t, const Subst& s, int depth = 0);
  T Lower(FileId f, TypeId t, const Item& scope, int depth = 0);
  bool LowerBound(FileId f, TypeId t, const Item& scope, Bound& out, int depth = 0);
  T SelfOf(const Item& scope);  // what Self is
  T TypeOfItem(const Item& i, const std::vector<T>* args);  // struct, enum, alias, parameter, primitive
  std::vector<T> LowerArgs(FileId f, List args, const Item& scope, int depth);
  void PredsOf(const Item& owner, std::vector<Pred>& out, T of = nullptr);  // written at it; of: only what may be about this type
  bool Same(T a, T b, int depth = 0);
  bool Unify(T a, T b, int depth = 0);
  bool Coerce(T to, T from);
  bool Trial(const std::function<bool()>& f, bool keep = false);
  Sig SigOf(T fn);
  uint32_t HeadOf(T t);
  bool Mentions(T t, const std::function<bool(T)>& f, int depth = 0);
  bool Vague(T t) { return !t || Mentions(t, [](T x) { return x->k == TK::Var; }); }  // (also a number of a kind that is not known yet)
  bool Open(T t) { return !t || Mentions(t, [](T x) { return x->k == TK::Var && !x->lit; }); }

  // ---- traits (traits.cpp)
  void ImplsFor(uint32_t trait, uint32_t head, const Item& traitDef, T self, const std::function<bool(const Item&)>& each, const Bound* b = nullptr);
  void EnvBounds(T t, std::vector<Bound>& out);
  void BoundsOf(T t, std::vector<Bound>& out);  // of a parameter, impl Trait, dyn Trait, T::Item; with the supertraits
  void Supers(std::vector<Bound>& io, T self);
  Tri Implements(T t, const Bound& b, ImplFit* fit = nullptr, int depth = 0);
  T Projected(T t, int depth = 0);  // a Proj
  T Assoc(T self, const Item& trait, std::string_view name, std::vector<T> args = {});  // <self as trait>::name
  Tri HasDerive(const Item& adt, const Item& trait);
  void InScope(const Item& scope, std::string_view method, Items& out);  // the traits with such a method
  bool fitting_ = false;
  bool FitImpl(const Item& impl, T self, const Bound* b, Subst& sub, Tri& sure, int depth);
  T Deref(T t);
  void Steps(T t, std::vector<T>& out);  // t, *t, ...
  bool FindMethod(T recv, std::string_view name, const Item& scope, Callee& out);
  void AssocItem(T self, std::string_view name, uint8_t ns, const Item& scope, Found& out);  // Type::name
  Item InImpl(const Item& traitMember, T self, Subst* sub = nullptr);  // the member of the impl for it
  bool FnParts(T f, std::vector<T>& params, T& ret);  // of anything that can be called
  void AddPreds(const Item& owner, const Subst& s);
  void Work();  // on what is known of the open preds

  // ---- expressions (infer.cpp), of body()
  T TypeOf(ExprId e);
  T TypeOfLocal(DeclId d);
  bool MethodOf(ExprId call, Callee& out);
  void Settle(uint32_t pos);  // reads the whole function: what later statements say about a variable
  Item FieldOf(T t, std::string_view name, T* type, bool deref = true);
  bool PathValue(ExprId e, Found& f, T* type);
  T ValueType(const Item& i, const Found& f, const std::vector<T>* targs);
  Item ScopeItem(uint32_t pos);
  Item Part(const Item& of, std::string_view name);  // a field
  T PartType(const Item& field, T adt);
  Item Shape(TypeId type, T* adt);
  Item FieldNamed(ExprId namedArg);
  T Closed(ExprId e);  // the type of an expression, everything done for it

  // ---- text (print.cpp)
  string Print(T t, int depth = 0);
  string Label(const Item& i);
  string HoverText(const Item& i, T type);
  string DocOf(const Item& i);
  std::shared_ptr<const string> TextOf(FileId f);
  string Around(const Item& i);
  static string Tidy(std::string_view comment);

  const Workspace& ws;
  std::shared_ptr<Project> project;
  std::shared_ptr<Store> store;

 private:
  T Typed(ExprId e);
  T TypeOfNew(ExprId e);
  T PatternPart(ExprId e);
  T CallType(ExprId e);
  T Projection(T of, bool mut);  // self.project(), pin_project
  bool Tries(const Expr& name, ExprId at);
  T MacroType(ExprId e);
  T LambdaType(ExprId e);
  void Expect(ExprId lambda);
  T IndexType(ExprId e);
  T BinaryType(ExprId e);
  T Wrapped(T t, const char* what);
  void Args(const Sig& s, const Expr& call, size_t skip);

  const std::atomic<bool>* cancel_;
  FileId body_;
  const Info* b_ = nullptr;
  bool stop_ = false;
  uint32_t steps_ = 0, limit_ = 400000;
  std::unordered_map<FileId, std::shared_ptr<const Info>> files_;
  std::unordered_map<FileId, Home> homes_;
  std::unordered_map<uint64_t, Items> memo_;     // InModule
  std::unordered_map<string, Item> known_;
  std::unordered_map<uint64_t, Tri> live_;
  std::unordered_map<uint32_t, bool> noStd_;
  bool plain_ = false;  // the next PatternPart: without the references of the value around it
  std::unordered_map<uint64_t, Items> scopeTraits_;
  std::unordered_map<uint32_t, std::shared_ptr<const CrateIndex>> indexes_;
  // Recursion goes through many functions, so what is limited is the stack that is used.
  const char* const stack_ = [] { return static_cast<const char*>(_AddressOfReturnAddress()); }();
  bool TooDeep() {
    const char* now = static_cast<const char*>(_AddressOfReturnAddress());
    if ((stack_ > now ? stack_ - now : now - stack_) < 384 * 1024) return false;
    cuts_++;
    return true;
  }
  uint32_t cuts_ = 0;  // how often something was left out because of that, or because it was being worked out already
  std::unordered_set<uint64_t> predsBusy_;
  std::unordered_map<uint64_t, std::vector<Pred>> pred_;  // of one written bound
  std::unordered_map<uint64_t, T> lowered_;
  std::unordered_map<uint64_t, std::vector<Pred>> preds_;
  std::unordered_map<uint64_t, Items> mentioned_;
  std::unordered_set<uint64_t> busyModules_;
  std::unordered_map<FileId, std::shared_ptr<const string>> texts_;
  std::deque<Ty> pool_;
  std::deque<string> strings_;
  T prims_[P_Count] = {}, unit_ = nullptr, never_ = nullptr;
  struct Exported {
    uint32_t name, depth;
    Item item;
  };
  std::unordered_map<FileId, std::vector<Exported>> exported_;  // #[macro_export] macros below the root of a crate
  std::vector<T> vars_;
  std::unordered_set<uint32_t> doubt_;  // numbers that were given to something unknown: their kind is not i32 for sure
  void Doubt(T t) {
    t = Shallow(t);
    if (t && t->k == TK::Ref) t = Shallow(t->a);
    if (t && t->k == TK::Var && t->lit) doubt_.insert(t->n);
  }
  std::vector<uint32_t> trail_;
  std::vector<Pred> open_;
  std::vector<T> types_;            // of expressions
  std::vector<uint8_t> state_;      // 1 under way, 2 done
  std::unordered_map<DeclId, T> locals_;
  std::unordered_set<DeclId> localBusy_, settled_;
  std::unordered_map<ExprId, std::pair<bool, Callee>> callees_;
  std::unordered_map<T, T> projected_;
  int depth_ = 0, projecting_ = 0;
  bool working_ = false, settling_ = false;
  uint32_t lastPos_ = kNone;
  DeclId lastScope_ = kNone;

 public:
  Item env_;                        // where the question is asked: whose bounds hold
};

}  // namespace lang::rust
