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
#include <shared_mutex>

#include "expand.h"
#include "project.h"

namespace lang { const Frontend* RustFrontend(); const Semantics* RustSemantics(); }

namespace lang::rust {

// The text of a file can be newer than what is known about it (it is being edited): places may lie behind its end.
inline std::string_view Cut(std::string_view s, size_t pos, size_t len) { return pos < s.size() ? s.substr(pos, len) : std::string_view(); }

// What an impl is for: the hash of a name, or one of these.
enum Head : uint32_t { H_Any = 0, H_Ref = 1, H_Ptr, H_Slice, H_Array, H_Tuple, H_Fn, H_Dyn, H_Never, H_Other, H_Blanket /* only what is for every type */ };

// Behind the attributes and comments at the start of a declaration (print.cpp).
size_t SkipAttributes(std::string_view s, size_t p, size_t end);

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
  std::vector<uint32_t> calls;   // imports: macros that are called where items stand
  std::vector<DeclId> macros;    // macro_rules!
  struct Impl {
    uint32_t trait, head;  // trait: 0 without one
    DeclId d;
  };
  std::vector<Impl> impls;
  std::vector<DeclId> macroUse;  // #[macro_use] mod x;
  std::vector<ExprId> parent;  // of an expression; with bodies only
  std::vector<ExprId> bodyCalls;  // name!(..) in expressions
  std::vector<uint32_t> idents;  // hashes of the names in the file, sorted; when it has calls

  // What was worked out about it once and holds as long as it does (the tables above never change).
  struct Kept {
    std::shared_mutex mu;
    uint64_t of = 0;  // of which project and crate the cfgs are
    std::vector<std::pair<uint32_t, Tri>> cfgs;  // sorted; a declaration, an import with kImport
    std::vector<std::weak_ptr<const MacroDef>> defs;  // of `macros`
  };
  static constexpr uint32_t kImport = 0x80000000u;
  mutable Kept kept;
  bool Cfg(uint32_t key, uint64_t of, Tri& out) const;
  void KeepCfg(uint32_t key, uint64_t of, Tri v) const;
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
    uint32_t call = kNone;  // the place of the call of a macro that makes it; d is kNone then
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

// What the call of a macro makes, as a file of its own.
struct MadeFile {
  std::shared_ptr<const Expansion> x;  // null: nothing
  std::shared_ptr<const Info> in;
};

class Store {
 public:
  static std::shared_ptr<Store> Get();
  static void Drop();
  std::shared_ptr<const Info> InfoOf(const wstring& path, const std::shared_ptr<const Unit>& u, const std::shared_ptr<const string>& text);
  std::shared_ptr<const CrateIndex> Kept(const Crate& c);
  std::shared_ptr<const CrateIndex> IndexOf(const Crate& c, const std::atomic<bool>* cancel);
  string Report();
  // Of macros. What was worked out for other Units than these is out of date (null: a file of a library, it stays).
  using Units = std::vector<std::pair<wstring, std::shared_ptr<const Unit>>>;
  bool FindDef(const wstring& key, const std::shared_ptr<const Unit>& u, std::shared_ptr<const MacroDef>& out);
  void KeepDef(const wstring& key, const std::shared_ptr<const Unit>& u, const std::shared_ptr<const MacroDef>& d);
  bool FindMade(const wstring& key, const std::shared_ptr<const Unit>& u, const std::function<const Unit*(const wstring&)>& now, MadeFile& out);
  void KeepMade(const wstring& key, const std::shared_ptr<const Unit>& u, const Units& more, const MadeFile& m);
  // Where the parent of a file is, as it was found last. The rest holds for this Unit of the parent.
  struct ParentOf {
    wstring path;
    std::weak_ptr<const Unit> u;
    DeclId in = kNone, decl = kNone;  // see Check::Home
    bool dirMod = true, included = false, dir = true;  // dir: the parent's own dirMod
  };
  bool Parent(const wstring& file, ParentOf& parent);
  void SetParent(const wstring& file, ParentOf parent);

 private:
  struct Entry {
    wstring key;
    std::shared_ptr<const Info> v;
    size_t bytes;
  };
  void Out(std::list<Entry>::iterator e);
  std::mutex mu_;
  struct MacroEntry {
    wstring key;
    std::weak_ptr<const Unit> u;
    bool stays;
    std::vector<std::pair<wstring, std::weak_ptr<const Unit>>> more;
    std::shared_ptr<const MacroDef> def;
    MadeFile made;
    size_t bytes;
  };
  void Keep(MacroEntry e);
  std::list<MacroEntry> macros_;
  std::unordered_map<wstring, std::list<MacroEntry>::iterator> macroAt_;
  size_t macroBytes_ = 0;
  std::list<Entry> lru_;
  std::unordered_map<wstring, std::list<Entry>::iterator> at_;
  std::unordered_map<const Unit*, std::list<Entry>::iterator> byUnit_;
  size_t bytes_ = 0;
  std::unordered_map<wstring, std::shared_ptr<const CrateIndex>> crates_;
  size_t crateBytes_ = 0;
  std::unordered_map<wstring, ParentOf> parents_;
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
// How a method takes its self: Self, &Self, &mut Self, Box<Self> and the like.
enum SelfKind : uint8_t { S_None, S_Value, S_Ref, S_Mut, S_Other };
SelfKind KindOfSelf(const Info& in, DeclId d);

struct ImplFit {
  Item impl;
  Subst sub;
  Tri sure = Tri::No;
};

inline uint64_t Mix(uint64_t h, uint64_t v) {
  h = (h * 0xD6E8FEB86659FD93ull + v + 1) * 0x9E3779B97F4A7C15ull;  // (not symmetric: both are small numbers)
  return h ^ h >> 29;
}

// What macros make are files too, known to one Check only.
constexpr FileId kMadeFiles = 0x80000000u;
inline bool IsMade(FileId f) { return f >= kMadeFiles && f != kNone; }

class Check {
 public:
  Check(const Workspace& ws, FileId body, const std::atomic<bool>* cancel);
  // The body is what the call of a macro at `call` (its name) in `f` makes: for questions about names in there.
  struct Call;
  Check(const Workspace& ws, const Call& call, const std::atomic<bool>* cancel);

  // ---- macros (macros.cpp)
  struct Virtual {
    FileId f;         // the file with the call, and which it is
    uint32_t import;  // kNone: a function, see Call
    std::shared_ptr<const Expansion> x;
    bool wrapped;     // what it was given are items that are known already
    uint32_t pos = 0;         // of a function: where it is
    DeclId outer = kNone;     // and the impl or trait it stands in: declaration 0 takes its place
  };
  const Virtual& MadeBy(FileId f) const { return made_[f - kMadeFiles]; }
  std::shared_ptr<const MacroDef> DefOf(const Item& macro);
  Item MacroAt(FileId f, uint32_t import);
  FileId Made(FileId f, uint32_t import);  // the file of what a call makes; kNone: nothing
  bool MayGive(FileId f, uint32_t import, uint32_t name, uint32_t what);  // a declaration with this name in it (0: any), of this kind (MacroDef::gives)
  // What the calls right in this scope (a module or impl) make, when they may give this.
  void EachMade(const Item& scope, uint32_t name, uint32_t what, const std::function<bool(FileId)>& each);
  struct Call {
    FileId f;
    uint32_t at;  // of the name of the macro (Unit and Unit with bodies count imports differently)
    uint32_t len = 0;  // not 0: this is a function (or constant) of the file, with the macros written out that are called in it. at: where it
  };                   // starts, behind its attributes
  // The calls in modules and impls that take this macro, itself or through others. false: there may be more.
  bool CallsOf(const Item& macro, size_t limit, std::vector<Call>& out, std::vector<string>* through = nullptr);  // through: gets the names of these macros
  uint32_t ImportAt(FileId f, uint32_t call);
  // ---- macros called in functions (bodies.cpp)
  Item WritesOut(ExprId call);  // the macro called there, when it is one that can be written out
  // The functions of the body that take the macro, itself or through others.
  void BodyCallsOf(const MacroDef& macro, const std::vector<string>& names, size_t limit, std::vector<Call>& out);
  // The function or constant right in a module, impl or trait that this place of the body is in; kNone: none.
  DeclId HolderAt(uint32_t pos);
  bool WrittenOf(DeclId holder, Call& out);  // false: no macro is called in it that can be written out
  const std::vector<Span>& LocalMacros();  // what is in the braces of macro_rules! in functions
  bool Given(uint32_t pos);    // whether this is in what such a macro is given
  bool GivenAbove(DeclId holder, uint32_t pos, std::string_view name);  // whether one in front of the place is given the name
  // The places in a function that is written out which came from `pos` of a file, wherever in a token that is.
  void ImagesOf(const wstring& path, uint32_t pos, std::vector<uint32_t>& ats);
  bool SameHand(uint32_t a, uint32_t b);  // whether both places of the body were written by the same: the function, or one call of a macro
  uint32_t ImageAt(uint32_t pos);  // where one can stand in it that stands there in the function; kNone: nowhere
 private:
  void Body(const Call& fn);

 public:
  // What stands for declaration `d` of `f`: the impl or trait a function that is written out is from.
  Item OuterOf(FileId f, DeclId d) const { return !d && IsMade(f) && MadeBy(f).outer != kNone ? Item{Item::Decl, MadeBy(f).f, MadeBy(f).outer} : Item(); }
  Item Up(const Item& i) {  // the declaration around; None: the file
    const DeclId p = D(i).parent;
    if (const Item o = OuterOf(i.f, p)) return o;
    return p == kNone ? Item() : Item{Item::Decl, i.f, p};
  }
  Item MacroNamed(FileId f, Span word);  // of a call written in a macro or in what one is given: name!
  bool Mentions(FileId f, uint32_t import, std::string_view name);  // in what a call is given
  Item MadeImpl(FileId f);  // what is made in an impl stands in one of its own
  void EachMember(const Item& impl, const std::function<void(const Item&)>& each);  // also those that macros make
  // The impls in a file with this trait and head, also those that macros make. exact: no others that may be meant
  bool MadeImpls(FileId f, uint32_t trait, uint32_t head, const std::function<bool(const Item&)>& each);
  void Also(const Item& member, const Item& impl, Subst& sub);  // the parameters of the impl a macro's member stands in
  struct Spot {
    FileId f = kNone;
    Span name, whole;
    bool def = false;  // in the definition of the macro
  };
  Spot SpotOf(const Item& i);  // where a declaration is written: for one made by a macro, where its name is from
  wstring PathOf(FileId f) { return ws.PathOf(IsMade(f) ? MadeBy(f).f : f); }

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
  void MoreSteps() {
    if (stop_) above_.clear(), implMacros_.clear();  // (some may be in part only)
    steps_ = 0, stop_ = cancel_ && *cancel_;
  }

  // ---- modules (names.cpp)
  struct Home {
    uint32_t crate = kNone;
    Item parent;        // the module that has `mod x;`; None for a crate root
    DeclId decl = kNone;  // that declaration, see ModOf
    bool dirMod = true;   // its modules are beside it
    bool done = false;
    bool included = false;  // by include!: a part of parent
    FileId made = kNone;    // decl is in this one: a macro makes it
  };
  static Item ModOf(const Home& h) { return h.decl == kNone ? Item() : Item{Item::Decl, h.made != kNone ? h.made : h.parent.f, h.decl}; }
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
  uint32_t StdCrate(std::string_view name) {  // core, alloc or std
    uint32_t& c = std_[name[0] == 'c' ? 0 : name[0] == 'a' ? 1 : 2];
    return c != kNone - 1 ? c : c = project->Std(name);
  }
  uint32_t std_[3] = {kNone - 1, kNone - 1, kNone - 1};
  const Crate* CrateBy(uint32_t id);      // null: none
  bool OwnCrate(uint32_t id) { return CrateBy(id) && crates_[id].own; }  // below the folder of the workspace
  bool OwnFile(FileId f);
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
  Item FindMacro0(std::string_view name, const Item& scope, uint32_t pos);
  uint32_t TypeChildren(const Item& i, std::vector<DeclId>& out);  // its type and const parameters
  Item Child(const Item& of, std::string_view name, uint8_t ns);
  bool FitsNs(const Info& in, DeclId d, uint8_t ns);
  Item LocalAt(std::string_view name, uint32_t pos);
  // everything a module has, for lists and for the traits in scope
  void Everything(const Item& m, const Item& from, const std::function<void(std::string_view, const Item&)>& each, int depth = 0, uint32_t what = MacroDef::Any);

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
  Item TraitOf(FileId f, TypeId t, const Item& scope);  // the trait a bound names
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
  void BoundsOf(T t, std::vector<Bound>& out, bool supers = true);  // of a parameter, impl Trait, dyn Trait, T::Item; with the supertraits
  // The same when only traits like this are looked at: the supertraits are left out when none of them is one.
  void BoundsLike(T t, const std::function<bool(const Item&)>& want, std::vector<Bound>& out);
  void Supers(std::vector<Bound>& io, T self);
  struct Above {
    Items traits;
    std::vector<std::string_view> assoc;  // names written at them: Iterator<Item = X>
  };
  // The supertraits of a trait, without what is given to them: to work that out can lead back to the trait.
  const Above& AboveOf(const Item& trait);
  Tri Implements(T t, const Bound& b, ImplFit* fit = nullptr, int depth = 0);
  T Projected(T t, int depth = 0);  // a Proj
  bool Apart(T a, T b, int depth = 0);     // whether they cannot be the same, for sure
  T Assoc(T self, const Item& trait, std::string_view name, std::vector<T> args = {});  // <self as trait>::name
  Tri HasDerive(const Item& adt, const Item& trait);
  Tri Derived(T t, const Bound& b, int depth);  // also what it asks of the parameters
  void InScope(const Item& scope, std::string_view method, Items& out);  // the traits with such a method
  bool fitting_ = false;
  bool FitImpl(const Item& impl, T self, const Bound* b, Subst& sub, Tri& sure, int depth);
  T Deref(T t);
  void Steps(T t, std::vector<T>& out);  // t, *t, ...
  // What stands behind an operator: the method of its trait, or of the impl for these types. rhs: null: it has none.
  Item Operator(const char* trait, std::string_view method, T self, T rhs, std::string_view instead = {});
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
  string LabelOf(const Item& i);
  string HoverOf(const Item& i, T type);
  string NoMarks(string s, FileId f);
  string DocBefore(FileId f, uint32_t pos, std::string_view self);
  string DocOf(const Item& i);
  std::shared_ptr<const string> TextOf(FileId f);
  string Around(const Item& i);
  static string Tidy(std::string_view comment);

  const Workspace& ws;
  std::shared_ptr<Project> project;
  std::shared_ptr<Store> store;

 private:
  struct Reach {  // of a macro, with those it calls
    std::vector<std::shared_ptr<const MacroDef>> defs;
    uint32_t gives = 0;
  };
  const Reach& ReachOf(const Item& macro, int depth = 0);
  FileId MakeFile(FileId f, uint32_t import);
  std::shared_ptr<Expansion> ExpandCall(FileId f, uint32_t import, bool full);
  FileId AddMade(FileId f, uint32_t import, const MadeFile& made);
  std::shared_ptr<const MacroDef> CalledIn(const std::vector<string>& path, const wstring* crateOf, const MacroDef& in, const Item& scope, uint32_t pos);
  bool HasIdent(FileId f, uint32_t hash);
  const std::vector<string>& ImplMacros(uint32_t hash, std::string_view name, const Items& files);  // that may give an impl with this name
  std::unordered_map<uint64_t, std::vector<string>> implMacros_;
  std::vector<Virtual> made_;
  std::unordered_map<ExprId, Item> writesOut_;
  std::vector<Span> localMacros_;
  bool localsRead_ = false;
  std::unordered_map<string, bool> usual_;  // a macro of the standard library: whether the name means that one
  std::unordered_map<uint64_t, FileId> madeAt_;
  std::unordered_map<uint64_t, Item> macroAt_;
  std::unordered_map<uint64_t, Item> macroUp_;  // FindMacro: what is seen from the parent of a file, and where there is none in front
  std::unordered_set<uint64_t> busyMade_;
  std::unordered_map<uint64_t, std::shared_ptr<const MacroDef>> defs_;
  std::unordered_map<uint64_t, Reach> reach_;
  size_t madeBytes_ = 0;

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
  struct CrateNow {
    std::shared_ptr<const Crate> c;
    FileId root = kNone;
    bool asked = false, own = false, rooted = false;
  };
  std::vector<CrateNow> crates_;
  std::unordered_map<FileId, bool> ownFiles_;
  std::unordered_map<const CrateIndex*, std::vector<FileId>> indexFiles_;
  FileId IndexFile(const CrateIndex& x, uint32_t file);
  std::unordered_map<uint64_t, Item> traitOf_;
  std::unordered_map<uint64_t, Above> above_;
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
  struct {  // (a deque takes a block of memory for each)
    std::vector<std::vector<Ty>> v;
    size_t n = 0;
    T Put(Ty&& t) {
      if (v.empty() || v.back().size() == v.back().capacity()) v.emplace_back().reserve(v.size() < 3 ? 32 : 256);
      return n++, &v.back().emplace_back(std::move(t));
    }
  } pool_;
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
