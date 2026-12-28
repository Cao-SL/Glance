// The TypeScript / JavaScript parser (see typescript.cpp for how it decides things). One Parser parses one text once.
#pragma once
#include "../frontend.h"
#include "flow.h"
#include "lexer.h"

namespace lang::ts {

// A name as it stands in the text.
struct Name {
  Atom a = 0;
  Span sp;
  bool computed = false;  // [expr]: no name
  bool str = false;       // "name" or 0
  ExprId key = 0;         // the expression of a computed name
};

// What precedes a declaration.
struct Mods {
  uint32_t start = 0;  // the first modifier / decorator / keyword
  uint32_t flags = 0;
  Span doc;
};

// One tag of a JSDoc comment.
struct DocTag {
  enum Kind : uint8_t { Type, Param, Returns, Typedef, Callback, Property, Template, Import, Private, Protected, Readonly } kind;
  bool optional = false, used = false;
  Span type;       // inside the braces
  Span name;       // of a parameter / property / typedef; the text of an import
};

class Parser : public Lexer {
  friend struct Hide;

 public:
  Parser(std::string_view text, const ParseOptions& opt, Unit& unit);
  bool Run();  // false: cancelled
  Flow* flow = nullptr;  // filled when set

 private:
  // ---- the unit
  struct AtomInfo {
    uint32_t hash;
    DeclId top = kNone;  // the declaration at file level with this name
    bool ident = false;
  };
  Atom Intern(std::string_view v);
  Atom TextAtom(Span sp) { return Intern({s + sp.pos, sp.len}); }
  Atom Mark(Atom a) {
    if (a) info[a].ident = true;
    return a;
  }
  Atom IdentAtom(const Tok& k);  // the name of an identifier token, noted as an identifier of the file
  Atom StrAtom(const Tok& k);    // the text between the quotes
  Name StrName(const Tok& k);    // a name in quotes
  Name TokName(const Tok& k) { return {IdentAtom(k), k.span()}; }

  // With `quiet` (a stub leaves out what no declaration needs) nothing is made and 0 / kNone comes back; the accessors
  // then give a dummy, so that callers need not care.
  DeclId NewDecl(DeclKind k, uint32_t flags, uint32_t pos);
  TypeId NewType(TypeKind k, uint32_t pos);
  ExprId NewExpr(ExprKind k, uint32_t pos);
  Decl& D(DeclId i) { return i == kNone ? dDummy = Decl() : u.decls[i]; }
  Type& T(TypeId i) { return i ? u.types[i] : tDummy = Type(); }
  Expr& E(ExprId i) { return i ? u.exprs[i] : eDummy = Expr(); }
  static void To(Span& sp, uint32_t end) { sp.len = end > sp.pos ? end - sp.pos : 0; }
  DeclId EndD(DeclId i) { return To(D(i).span, prevEnd), i; }
  TypeId EndT(TypeId i) { return To(T(i).span, prevEnd), i; }
  ExprId EndE(ExprId i) { return To(E(i).span, prevEnd), i; }
  void Ref(Span sp, RefKind k, uint32_t id) {
    if (bodies && sp.len) u.refs.push_back({sp, k, id});
  }
  void SetName(DeclId d, const Name& nm, bool ref = true);
  // the entries pushed on `tmp` since `mark`, as a List
  List Take(size_t mark, bool keep);
  List TakeT(size_t mark) { return Take(mark, !quiet); }
  List TakeE(size_t mark) { return Take(mark, bodies); }
  ExprId Name1(const Name& nm);  // a Name expression with its reference
  ExprId Member(ExprId a, const Name& nm, uint32_t pos, bool ref = true);
  ExprId Un(ExprKind k, Op op, uint32_t pos, ExprId a);
  ExprId Bin(Op op, uint32_t pos, ExprId a, ExprId b);
  ExprId Missing() { return EndE(NewExpr(ExprKind::Other, prevEnd)); }

  void Err() {
    if (errAt != t.pos || !u.errors) u.errors++, errAt = t.pos;
  }
  bool Eat(Tk k) { return t.t == k ? (Next(), true) : false; }
  bool Expect(Tk k) { return Eat(k) || (Err(), false); }
  bool Is(Kw k) const { return t.kw == k && t.t == tIdent; }
  bool IsName() const { return t.t == tIdent && !t.reserved(); }
  Tok Peek();
  void Semi();
  bool Deep();  // the stack is used up: whoever asks must not go deeper

  // ---- skipping and looking ahead (skip.cpp)
  struct Frame {
    uint8_t kind, flags;
    uint32_t slot;
  };
  bool Skip(bool mark, uint32_t budget = 0xFFFFFFFF);
  void SkipName(const Tok& k, bool member);
  uint32_t ParenEnd();        // the current '(': behind its ')', 0 when there is none
  bool ParenArrow();          // the current '(' starts the parameters of an arrow function
  bool TypeThenArrow();       // behind a ':' that may start a return type
  bool AngleSkip(uint32_t budget);  // from '<' to behind its '>', over what can stand in a type
  bool GenericArrow();        // the current '<' starts an arrow function
  bool CallTypeArgs();        // the current '<' starts type arguments of a call
  void DeepSkip();
  bool SameTag(uint32_t a, uint32_t b) const;
  int TagCloses(uint32_t q) const;
  bool SelfAssign(uint32_t from, Span name) const;
  uint32_t ReqModule(uint32_t at, bool dyn, bool ref = true);

  // ---- types (types.cpp)
  TypeId ParseType();
  TypeId UnionType();
  TypeId IntersectionType();
  TypeId OperatorType();
  TypeId PostfixType();
  TypeId PrimaryType();
  TypeId ReturnType();
  TypeId TypeName();
  TypeId ImportType();
  TypeId TupleType();
  TypeId BraceType();
  TypeId FunctionType();
  bool FunctionTypeAhead();
  TypeId TemplateType();
  List TypeArgs();       // at '<'
  void TypeParams();     // at '<', children of the owner
  void ObjectMembers(DeclId d);  // at '{'

  // ---- declarations (decls.cpp)
  struct FnOpt {
    ExprId lambda = 0;
    bool arrow = false, keepThis = false, gen = false, async = false;
    bool sig = false;  // a signature, never a body
    Span doc;
  };
  bool FnRest(DeclId fn, uint32_t start, const FnOpt& o);  // false: it has no body
  void Params(DeclId fn, const FnOpt& o, size_t tags, bool types);
  void Module();
  void Statement();
  void Body();             // of a function
  void Block();
  bool Declaration(Mods m);
  void ImportDecl(Mods m);
  void ExportDecl(Mods m);
  void ImportClause(uint32_t start, uint32_t flags);
  void ModuleSpec(size_t first, uint32_t start, uint32_t flags);
  Name ImportName();
  void VarDecl(Mods m, bool isVar, bool inFor);
  bool RequireDecl(Mods m);
  void FunctionDecl(Mods m);
  DeclId ClassDecl(Mods m, DeclId id, bool isExpr);
  void ClassMember(DeclId cls);
  void Heritage(DeclId d);
  void InterfaceDecl(Mods m);
  void AliasDecl(Mods m);
  void EnumDecl(Mods m);
  void NamespaceDecl(Mods m);
  void Decorators();
  void If();
  void While();
  void Loop(ExprId c, uint32_t from);
  void Return();
  void For();
  void Switch();
  void Try();
  void ExpressionStatement();
  Name MemberName();
  bool ModifierHere();
  void DropValue();
  ExprId Init(DeclId d, Span doc);  // the value of a declaration, behind the '='
  ExprId ExportValue(uint32_t start, Span doc, bool whole = false);
  void Statements();        // up to the '}' that ends them
  void Sub() {  // a statement inside another one
    const size_t m = pending.size();
    Statement();
    Settle(m, prevEnd);
  }
  void Settle(size_t mark, uint32_t end);
  void AddScoped(DeclId d, bool isVar);
  uint32_t LocalFlag() const { return st.fn ? F_Local : 0; }
  void SetVisible(std::vector<DeclId>& v, size_t mark, uint32_t from, uint32_t to);
  DeclId NewTopLevel(Atom a) const { return a < info.size() ? info[a].top : kNone; }
  void Finish();

  // where the names of a pattern go
  struct Bind {
    DeclKind kind = DeclKind::Local;
    uint32_t flags = 0;
    uint32_t start = 0xFFFFFFFF;
    Span doc;
    bool isVar = false;
    bool target = false;  // an assignment: the names are expressions, nothing is declared
    bool make = true;     // false: read over
  };
  void Pattern(const Bind& b, ExprId src);
  void PatternTarget(const Bind& b, ExprId src, uint32_t pos);
  void PatternLeaf(const Bind& b, const Name& nm, ExprId src, uint32_t pos);
  ExprId From(ExprKind k, uint32_t pos, ExprId src);
  void Patch(size_t mark, ExprId src);

  // CommonJS and prototype members (JavaScript, commonjs.cpp)
  struct ReqShape {
    Tok module, member;  // member.t == tEof: none
    uint32_t end = 0;
  };
  bool Require(ReqShape& r);  // the current token starts require("m"), require("m").x or helper(require("m")), and nothing else
  bool ValueEnds() const;
  bool NameOnly();
  bool AssignDecl(ExprId& out);
  void ExportCall();
  void FindWrapper();
  void WrapperBody();
  bool IsExports(const Tok& k) const {
    return k.t == tIdent && (k.kw == kExports || (wrapExports.len && k.end - k.pos == wrapExports.len && !memcmp(s + k.pos, s + wrapExports.pos, wrapExports.len)));
  }
  bool ThisTarget();
  uint32_t ThisField(size_t mark, uint32_t pos, ExprId left);
  void AddThisFields(size_t mark, DeclId owner);
  Import& NewImport(ImportKind k, uint32_t flags, uint32_t start);

  // JSDoc (jsdoc.cpp)
  Span DocOf(const Tok& k) const { return {k.docPos, k.docEnd ? k.docEnd - k.docPos : 0}; }
  TypeId DocTypeOf(Span doc);  // the @type of a comment
  size_t DocTags(Span doc);  // reads the tags of a comment onto `tags`; the size before
  TypeId DocType(Span sp);
  TypeId DocFind(size_t mark, DocTag::Kind k, std::string_view name, bool* optional = nullptr);
  TypeId DocObject(size_t from, DocTag::Kind k, std::string_view prefix, Span at);
  void DocTemplates(size_t mark);
  void DocIdents(Span doc);
  uint32_t DocFlags(size_t mark);
  void DocDecls();  // @typedef, @callback, @import seen since the last time

  // ---- expressions (exprs.cpp)
  ExprId Expression();
  ExprId Assign();
  bool ArrowStart(ExprId& out);
  ExprId Arrow(uint32_t pos, bool async);
  ExprId Conditional();
  ExprId Binary(int min);
  ExprId Unary();
  ExprId AsConst(ExprId a, uint32_t pos);
  bool NewStatement();
  ExprId Postfix(ExprId a, uint32_t pos, bool calls);
  ExprId Primary();
  ExprId New();
  ExprId ImportExpr();
  ExprId FunctionExpr(uint32_t pos, bool async, bool dir);
  ExprId ClassExpr(uint32_t pos, bool dir);
  ExprId Object(bool dir);
  ExprId Array();
  ExprId Template();
  ExprId Jsx(bool child);
  ExprId JsxTagName();
  ExprId LitExpr(Lit k);  // the current token
  List Args(bool req, uint32_t pos);
  ExprId DestructAssign();
  TypeId TypeOfExpr(ExprId e, List args, int depth = 0);
  static int Prec(const Tok& k);

  Unit& u;
  const std::atomic<bool>* cancel;
  bool bodies, jsx = false, dts = false;
  int quiet = 0;           // (a stub) nothing is made of what is read
  int hide = 0;            // (with bodies) a stub would leave out what is read
  bool inBody = false;     // in the body of a function that a stub reads over
  bool strict = false;     // where bodies end is what Skip says, not what the parser finds: see Body
  uint32_t failAt = kNone; // where Primary found no expression
  std::vector<AtomInfo> info;     // beside Unit::atoms
  std::vector<uint32_t> slots;    // hash table of the atoms
  Decl dDummy;
  Type tDummy;
  Expr eDummy;
  std::vector<uint32_t> tmp;
  uint32_t errAt = 0;
  const char* stackTop = nullptr;

  // what surrounds the current token
  struct Ctx {
    DeclId owner = kNone;   // the parent of what is declared here
    DeclId scope = kNone;   // the innermost Namespace
    int fn = 0;             // functions around it
    int block = 0;          // blocks around it, inside the function or module
    bool gen = false, async = false;
    bool noIn = false;      // the head of a for: "in" ends the expression
    bool inCond = false;    // between ? and : of a conditional expression
    bool noCond = false;    // no conditional type here (infer U extends X ? ..)
    bool ambient = false;
    bool allExported = false;  // directly in an ambient namespace
    bool thisFields = false;   // "this.x = .." declares a field (JavaScript)
  } st;
  bool direct = false;    // the expression that starts here is the value of a declaration
  Span fnDoc;             // ... and this is the comment of that declaration
  uint32_t initPos = kNone;  // where the value of the declaration starts; a stub takes the type of "value as T" for it
  size_t initTypes = 0, initDecls = 0, initLists = 0;  // what there was before it
  TypeId castType = 0;
  uint32_t castEnd = 0;
  bool compound = false;  // it turned out to be only a part of the value
  bool exportsObj = false;  // it is the object given to module.exports
  uint32_t reqEnd = 0;      // the end of a "require" that is being called
  uint32_t stmtPos = kNone; // the start of an expression statement
  std::vector<DeclId> vars, lets;  // declarations whose `visible` is not known yet
  std::vector<ExprId> rets;
  std::vector<ExprId> patches;     // expressions whose `a` is the value of the pattern being read
  std::vector<DocTag> tags;
  std::unordered_set<uint64_t> assigned;  // names declared by an assignment: owner << 32 | atom
  struct ThisF {
    Atom a;
    Span name, all, doc;
    ExprId init;
    uint32_t ref;
  };
  std::vector<ThisF> thisF;
  bool noteThis = false;           // Skip notes them although it only looks ahead
  DeclId direct1 = kNone;          // the object, function or class that is the value being read
  std::unordered_map<DeclId, DeclId> values;  // declaration at file level -> its value, when it is one of those
  // the function around a whole module, (function () { exports.x = .. })(): see FindWrapper
  uint32_t wrapFn = kNone;    // where it starts, until its body is read
  Atom exportsName = 0;                    // const x = module.exports: x
  Span nextExports, wrapExports;           // the parameter that is "exports", outside and inside of its body
  bool nextReturns = false, wrapReturns = false;  // what it returns is module.exports
  int hasExports = -1;        // the text has that word; -1: not known yet
  bool wrapped = false;       // its body is being read
  std::vector<uint32_t> tagsOpen;  // the names of the JSX elements around, kNone: a { } between
  uint32_t pendingImport = kNone;  // the Import the next require() / import() belongs to
  struct Paren {
    uint32_t pos, end;
  };
  std::vector<Paren> parens;  // '(' seen while looking ahead, in text order
  std::vector<Frame> frames;
  // For `flow`: the statement read last does not go on to the next one; a "break" was seen; guards that hold up to the end
  // of the block (index << 1, | 1: the `no` part).
  bool jump = false, broke = false;
  std::vector<uint32_t> pending;
  int inferTry = 0;           // nested tries to read "infer U extends X"
  uint32_t angleFail = 0;     // no '<' before this position starts type arguments
};

// What is read here is no part of a stub: there nothing is made of it, with bodies its declarations are local.
struct Hide {
  int& q;
  bool on;
  Hide(Parser& p, bool o) : q(p.bodies ? p.hide : p.quiet), on(o) { q += on; }
  ~Hide() { q -= on; }
};

}  // namespace lang::ts
