// What names and expressions mean in Java. A Binder answers one question (or the many of one "find references"): it
// loads the files a chain leads to, and keeps what it found out until it is dropped. Only the file that is asked about
// has bodies; of everything else the declarations are enough, since Java writes the types of its members.
//
// Library types are Units like the ones of the workspace (library.h), so the code below makes no difference.
//
// The rules follow the language specification, simplified in these points:
//  - Captured wildcards are not types of their own: a type argument stays the wildcard, and a value of it has the bound.
//  - An overload is chosen in the three phases of the language, with the type parameters of the method taken for
//    anything their bounds allow. When types are missing, all that fit are given.
//  - Inference goes through the arguments once: first those with a type of their own, then the expected type of the
//    result, then lambdas, method references and generic calls from left to right.
#pragma once
#include "../sema.h"
#include "library.h"
#include "project.h"

namespace lang::java {

struct Src {
  uint32_t id = 0;
  FileId file = kNone;              // a file of the workspace, or
  std::shared_ptr<const Jar> jar;   // a type of a library: `path` in this jar
  string path;
  std::shared_ptr<const UnitIndex> x;
  const Unit* u = nullptr;
  string package;                   // "java/util"
  std::shared_ptr<const string> text;  // of the file asked about
  std::vector<const struct TyNode*> types;  // by TypeId, what is known already
};

struct Sym {
  uint32_t src = kNone;
  DeclId decl = kNone;
  explicit operator bool() const { return decl != kNone; }
  bool operator==(const Sym&) const = default;
  bool operator<(const Sym& o) const { return src != o.src ? src < o.src : decl < o.decl; }
};
struct SymHash {
  size_t operator()(const Sym& s) const { return ((uint64_t)s.src << 32 | s.decl) * 0x9E3779B97F4A7C15ull >> 20; }
};

enum class TyKind : uint8_t {
  Unknown,  // not known, or not found: goes with everything
  Null,
  Prim,     // also void
  Class,    // sym; args for its own parameters and those of the classes around it (Info::params). None though it has parameters: raw
  Array,    // args[0]
  Var,      // sym: a TypeParam
  Wild,     // ?, ? extends args[0], ? super args[0]
  Inter,    // all of args
  Infer,    // a type argument that is being worked out: index
};
enum Prim : uint8_t { P_Void, P_Boolean, P_Byte, P_Short, P_Char, P_Int, P_Long, P_Float, P_Double };
enum Bound : uint8_t { B_None, B_Extends, B_Super };

struct TyNode {
  TyKind kind = TyKind::Unknown;
  uint8_t sub = 0;  // Prim, Bound
  bool infer = false, unknown = false, var = false;  // there is one inside
  uint32_t index = 0;
  Sym sym;
  std::vector<const TyNode*> args;
};
using Ty = const TyNode*;  // equal types are the same object

struct Member {
  Sym sym;            // none: made by the compiler (values and valueOf of an enum, length of an array)
  Ty site = nullptr;  // the class that declares it, as the receiver has it
  Sym via = {};       // Lombok's @Delegate: the note of it (lombok.h) in the class that has the method so
  bool operator==(const Member& o) const { return sym == o.sym; }
};

struct Fn {  // a functional interface as a function
  bool ok = false;
  Member method;
  std::vector<Ty> params;
  Ty ret = nullptr;
};

struct CallInfo {
  std::vector<Member> all;    // what fits; one: it is certain
  Member m;                   // the first of them
  std::vector<Ty> params;     // for each argument, the type it goes to
  Ty type = nullptr;          // of the call
  bool found = false, poly = false, spread = false;  // spread: the arguments at the end go into an array
  bool done = false;                                 // `params`, `type` and `sol` are there
  std::vector<Ty> sol;        // of the type parameters of the method
};

struct Meaning {
  enum Kind : uint8_t { None, Package, Type, Value, Method, Label } kind = None;
  std::vector<Member> syms;
  Ty type = nullptr;
  string package;
};

// What is needed of a Unit with bodies besides its index; kept between questions.
struct BodyIndex {
  std::shared_ptr<const UnitIndex> x;
  std::vector<ExprId> parent;               // of an expression
  std::vector<DeclId> initOf, returnOf;     // by ExprId: the declaration it is the value of / the function it is returned from
  std::unordered_map<DeclId, ExprId> owner; // of a lambda's function, an anonymous class
  std::unordered_map<TypeId, ExprId> records;  // the record patterns by their type
  std::unordered_map<TypeId, ExprId> news;     // new T(...) by its type
  explicit BodyIndex(std::shared_ptr<const UnitIndex> x);
  size_t Bytes() const;
};
std::shared_ptr<const UnitIndex> IndexOf(const std::shared_ptr<const Unit>& u);
std::shared_ptr<const BodyIndex> BodyIndexOf(const std::shared_ptr<const Unit>& u);
void DropIndexes();
size_t IndexCacheBytes();

class Binder {
 public:
  Binder(const Query& q);
  // The file asked about; false when it cannot be read.
  bool Open(FileId file);
  // Another file in place of the last one, keeping what is known. false: it needs a Binder of its own.
  bool Reopen(FileId file);
  Src* LoadFile(FileId f) { return Load(f); }
  size_t Held() const { return held_; }  // bytes of library types that stay in memory with it
  const Library& Lib() const { return *lib_; }
  Src* Cur() const { return cur_; }
  const Unit& U() const { return *cur_->u; }
  bool Stopped() const { return cancel_ && *cancel_; }

  // ---- symbols
  Src& SrcOf(Sym s) const { return *srcs_[s.src]; }
  const Decl& D(Sym s) const { return srcs_[s.src]->u->decls[s.decl]; }
  sv Str(Sym s, Atom a) const { return srcs_[s.src]->u->atoms[a]; }
  sv NameOf(Sym s) const { return Str(s, D(s).name); }
  Sym Parent(Sym s) const { return {s.src, D(s).parent}; }
  bool IsType(Sym s) const;            // class, interface, enum, record, anonymous class, enum constant with a body
  Sym Enclosing(Sym s) const;          // the innermost type around it (not itself), or none
  Sym Outermost(Sym s) const;
  DeclId DeclAt(const Src& s, uint32_t pos) const;  // the innermost declaration around it
  template <class F>
  void Children(Sym s, F&& f) const {
    const UnitIndex& x = *srcs_[s.src]->x;
    for (DeclId d = x.first[s.decl]; d != kNone; d = x.next[d]) f(Sym{s.src, d});
  }
  FileId FileOf(Sym s);                // of a library type: the file on disk made for it
  wstring LibraryFile(Src& s);

  // ---- types
  Ty Unknown() const { return unknown_; }
  Ty NullType() const { return null_; }
  Ty PrimOf(uint8_t p) const { return prims_[p]; }
  Ty ClassOf(Sym s, std::vector<Ty> args);
  Ty ArrayOf(Ty t);
  Ty VarOf(Sym s);
  Ty WildOf(uint8_t bound, Ty t);
  Ty InterOf(std::vector<Ty> all);
  Ty Self(Sym cls);                    // with its own parameters
  Ty Raw(Sym cls) { return ClassOf(cls, {}); }
  Ty Known(sv path);                   // "java/lang/Object"
  Ty Object() { return Known("java/lang/Object"); }
  bool Is(Ty t, sv path);
  Ty TypeIn(const Src& s, TypeId t);   // a type as written there
  struct Named {
    Meaning::Kind kind = Meaning::None;
    Ty type = nullptr;
    string package;
  };
  Named TypeOrPackage(const Src& s, TypeId t);
  Ty LookupType(const Src& s, sv name, uint32_t pos);  // a simple name at this place; nullptr: there is none
  Ty MemberType(Ty of, sv name, const Src* from = nullptr, bool strict = false);  // as seen from this file (none: the one asked about)
  Sym TopType(sv package, sv name);
  void TopTypes(sv package, sv name, std::vector<Sym>& out);  // all that are equally near (the same type in two source roots)
  Sym TypeByPath(sv path);             // "java/util/Map/Entry": the split is found
  const std::vector<Ty>& Params(Sym cls);
  std::vector<Ty> OwnParams(Sym s);    // of a class or a method
  const std::vector<Ty>& Supers(Sym cls);
  std::vector<Ty> SupersOf(Ty cls);
  const std::vector<Ty>& Closure(Ty t);  // itself and everything above, the classes first
  bool Complete(Ty t);                 // everything above was found
  bool ClassKnown(Ty t);
  Ty AsSuper(Ty t, Sym cls);           // nullptr: it is not one
  Ty BoundOf(Sym param);
  Ty Generated(const Src& s, sv name, uint32_t pos);  // a type Lombok makes, named where it is made (lombok.h)
  Ty Renew(Sym of, Ty t);              // in a generated declaration: the type parameters it has itself
  Sym SourceOf(Sym s) const;           // of a generated accessor, a constant for a name, the note of a @Delegate: the field (or method), or none
  bool IsVal(const Src& s, TypeId t);  // "val" of Lombok, or its "var": no type
  Ty Subst(Ty t, const std::vector<Ty>& params, const std::vector<Ty>& args);
  Ty SubstSite(Ty t, Ty site);         // the type of a member as seen through `site`
  Ty Upper(Ty t);                      // what a value of it can be used as: the bound of a wildcard
  Ty Erase(Ty t);
  Ty Box(Ty t);
  Ty Unbox(Ty t);                      // nullptr: it has no primitive type
  Ty Lub(const std::vector<Ty>& all, int depth = 0);
  bool IsSub(Ty a, Ty b, int depth = 0);    // Unknown goes with everything
  bool Contains(Ty b, Ty a, int depth);     // type arguments: is `a` one of `b`
  bool IsInterface(Sym s) const { return D(s).kind == DeclKind::Interface; }
  bool Inner(Sym s) const;             // has an instance of the class around it

  // ---- members
  struct Sig {
    std::vector<Ty> params, tparams;
    std::vector<Sym> decls;            // of the parameters
    Ty ret = nullptr;
    bool varargs = false;
  };
  const Sig& SigOf(Sym method);
  Member Field(Ty t, sv name, const Src* inside = nullptr);      // `inside`: as a plain name in this file, only what is inherited
  void Methods(Ty t, sv name, std::vector<Member>& out);        // without the overridden ones
  void Constructors(Ty t, std::vector<Member>& out);            // none declared: the class itself
  // The methods a class has by @Delegate. What the types it delegates to have that way themselves is not among them
  // (Lombok refuses it), so there is no end to look for.
  std::vector<Member> Delegates(Ty cls);
  bool Accessible(const Member& m);
  bool Overrides(Sym sub, Ty subSite, Sym super, Ty superSite);  // the same name is given
  Ty FieldType(const Member& m);
  Ty DeclType(Sym s);                  // of a variable, field, parameter; the result of a method; a type
  Fn FunctionOf(Ty t);

  // ---- expressions of the file asked about
  Ty TypeOf(ExprId e);
  // To be called first for whatever is asked about something at `pos`: the lambdas around it get their types from the
  // outside in, so that no question about what is in one comes back to itself.
  void Settle(uint32_t pos);
  Meaning NameMeaning(ExprId e);       // Name, Member, This / Base as a call, NamedArg, Label
  Ty Target(ExprId e);                 // the type its place wants, nullptr: none
  const CallInfo& Call(ExprId e);      // Call, New
  const Fn& LambdaFn(ExprId e);        // Lambda, method reference
  Ty ThisType(uint32_t pos);
  Member EnumCaseName(ExprId e);       // RED in "case RED"
  void MethodRef(ExprId e, std::vector<Member>& out);
  const BodyIndex& Body() const { return *body_; }
  void StaticImports(const Src& s, sv name, bool method, std::vector<Member>& out);
  bool FindVariable(const Src& s, sv name, uint32_t pos, Member& out);
  void FindMethods(const Src& s, sv name, uint32_t pos, std::vector<Member>& out);
  Ty MatchedType(ExprId pattern);      // what an Is looks at

  const Workspace& ws;

  // ---- printing
  string Show(Ty t, int depth = 0);
  string ShowWritten(const Src& s, TypeId t, int depth = 0);  // as it stands in the source
  string ShowType(const Src& s, TypeId t, Ty site);  // seen through `site`; what is not known as it stands in the source
  string Label(const Member& m);       // for lists: "Map.Entry<K, V>.getKey()"
  string Describe(const Member& m);    // for a hover
  string TypeName(Sym s);              // "Map.Entry"
  string DocOf(Sym s);
  string MadeBy(Sym s);                // of a generated declaration: "@Getter"

 private:
  friend class Inference;
  Src* Load(FileId f);
  Src* LoadLibrary(const std::shared_ptr<const Jar>& jar, sv path);
  Src* Add(std::unique_ptr<Src> s);
  Ty Intern(TyNode n);
  Ty Make(const Src& s, TypeId t);
  Ty WithArgs(const Src& s, Ty found, const Type& t);
  int Rank(FileId f, sv package);      // how near the file is: 0 best, -1: it is not in this package
  void OwnMethods(Ty cls, sv name, std::vector<Member>& out);
  void WrittenMethods(Ty cls, sv name, std::vector<Member>& out);  // without the delegated ones
  const std::vector<Member>& DelegatesOf(Sym cls);                 // the sites with its own parameters
  int Height(Sym s, int depth = 0);
  Member Above(Ty of, const Src* from, bool strict, const std::function<Sym(Sym)>& in);
  bool SameParams(Sym a, Ty siteA, Sym b, Ty siteB);
  Ty InitType(Sym s);
  Ty Compute(ExprId e);
  Meaning ComputeName(ExprId e);
  void ComputeMember(const Expr& x, ExprId e, Meaning& m);
  // ---- calls (infer.cpp)
  struct Arg {
    ExprId e = 0;                 // or
    Ty fixed = nullptr;           // a value of this type
    std::vector<ExprId> leaves;   // the results of a conditional or a switch, each for itself
  };
  enum Leaf : uint8_t { L_Plain, L_Lambda, L_Ref, L_Call };  // L_Call: its type depends on where it is used
  struct Result {
    Ty type;
    std::vector<Ty> sol, params;
  };
  void Leaves(ExprId e, std::vector<ExprId>& out);
  Arg ArgOf(ExprId e);
  Leaf LeafOf(ExprId e);
  CallInfo& Selected(ExprId e);
  void Candidates(ExprId e, std::vector<Member>& out);
  std::vector<Arg> ArgsOf(ExprId e);
  // The best of the candidates first; one that is left is certain.
  void Choose(std::vector<Member>& cands, const std::vector<Arg>& args, bool& spread);
  bool ShapeFits(const Member& m, const std::vector<Arg>& args, bool spread);
  bool LambdaShape(ExprId lambda, Ty to, const Sig& of);
  int TypesFit(const Member& m, const std::vector<Arg>& args, int phase);
  bool BodiesFit(const Member& m, const std::vector<Arg>& args, bool spread);
  bool MoreSpecific(const Member& a, const Member& b, const std::vector<Arg>& args, bool spread);
  Ty ParamAt(const Member& m, const Sig& g, size_t i, bool spread);
  bool Compat(Ty from, Ty to, bool boxing);
  void LambdaResults(ExprId lambda, std::vector<ExprId>& out);
  Ty ResultType(ExprId leaf);     // of an expression a lambda returns, without what it is for
  Ty Infer(ExprId e, Ty target, bool commit);
  Result Solve(const Member& m, const std::vector<Arg>& args, const std::vector<Ty>& explicitArgs, bool diamond, bool spread, Ty target, bool commit);
  void Commit(ExprId leaf, Ty target);
  void RefCandidates(ExprId e, std::vector<Member>& out, Ty& left, bool& type);
  // The method a reference stands for when it is given these; its result.
  Ty RefResult(ExprId e, const std::vector<Ty>& params, Ty target, std::vector<Member>* chosen);
  void Note(uint8_t table, uint32_t key) { log_.push_back({table, key}); }
  void Undo(size_t mark);

  FileId asked_ = kNone;
  const std::atomic<bool>* cancel_;
  std::shared_ptr<const Module> module_;
  std::shared_ptr<const Library> lib_;
  wstring srcRoot_;                    // of the file asked about, lower case
  Src* cur_ = nullptr;
  std::shared_ptr<const BodyIndex> body_;
  std::vector<std::unique_ptr<Src>> srcs_;
  std::unordered_map<FileId, Src*> byFile_;
  std::unordered_map<string, Src*> byPath_;                    // types of libraries
  std::unordered_map<string, std::vector<Sym>> tops_;
  std::unordered_map<uint64_t, std::vector<Ty>> interned_;
  std::deque<TyNode> nodes_;
  Ty unknown_, null_, prims_[9];
  std::unordered_map<Sym, std::vector<Ty>, SymHash> params_, supers_;
  std::unordered_map<Sym, uint8_t, SymHash> supersState_;      // 1: being worked out, 2: done, 3: the class above was not found, 4: an interface was not
  std::unordered_map<Ty, std::vector<Ty>> closures_;
  std::deque<std::vector<Ty>> temps_;
  std::unordered_map<Sym, Sig, SymHash> sigs_;
  std::unordered_map<Sym, std::vector<Member>, SymHash> delegates_;
  std::unordered_map<Sym, Fn, SymHash> functions_;             // by interface, with its own parameters
  std::unordered_map<string, Ty> known_;
  std::unordered_map<ExprId, Ty> exprs_;                       // 0
  std::unordered_map<ExprId, std::unique_ptr<CallInfo>> calls_;  // 1
  std::unordered_map<ExprId, Fn> fns_;                         // 2
  std::unordered_map<Sym, Ty, SymHash> inits_;                 // 3 (by DeclId of the file asked about)
  std::vector<std::pair<uint8_t, uint32_t>> log_;
  std::unordered_set<uint64_t> busy_;
  size_t held_ = 0;
  int depth_ = 0;
  uint32_t work_ = 0;
  uint32_t infers_ = 0;
  std::vector<Member> temporary_;
  const std::vector<Ty>* loose_ = nullptr;  // type parameters of the method that is looked at: anything within their bounds
  const std::vector<Ty>* given_ = nullptr;  // the type arguments that are written in the call that is looked at
  Ty open_ = nullptr;                       // an Unknown that only stands for "not yet"
};

// The same declaration in any Binder.
struct Key {
  uint64_t file = 0;  // of the workspace, or of a library type (its jar and path)
  uint32_t pos = 0;
  DeclKind kind = DeclKind::Class;
  uint32_t made = 0;  // of a generated one: which of those with this place
  bool operator==(const Key&) const = default;
};
Key KeyOf(Binder& b, Sym s);

}  // namespace lang::java
