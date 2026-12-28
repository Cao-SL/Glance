// The C / C++ parser: recursive descent over the token array of lexer.h. Split over types.cpp (looking ahead for types and
// template arguments, type nodes), decls.cpp (declarations, inside and outside of functions), stmts.cpp and exprs.cpp
// (bodies). The choices it makes are described at the top of cpp.cpp.
#pragma once
#include "../frontend.h"
#include "lexer.h"

namespace lang::cpp {

// Counted for tests only (tools that measure the front end define GL_CPP_STATS).
struct Stats {
  uint32_t groups = 0, fallbacks = 0;  // #if groups with several branches; those of which only one was parsed
  uint32_t stmts = 0, decls = 0, guesses = 0;  // statements; those that are declarations; those that were guessed
  uint32_t angles = 0, angleGuesses = 0;       // '<' behind a name in an expression; decided without knowing the name
  uint32_t errPos[8] = {}, nerr = 0;           // where the first errors are
};
#ifdef GL_CPP_STATS
extern thread_local Stats g_stats;
#define CPP_STAT(x) (void)(g_stats.x)
#else
#define CPP_STAT(x) (void)0
#endif

// Binding strength of the binary operators, lowest first.
enum Prec : int {
  P_Comma = 1,
  P_Assign,  // = += ?: throw co_yield
  P_OrOr,
  P_AndAnd,
  P_Bar,
  P_Caret,
  P_Amp,
  P_Equal,
  P_Relation,
  P_Spaceship,
  P_Shift,
  P_Add,
  P_Mul,
  P_PtrMem,
  P_Unary,
};

class Parser {
 public:
  Parser(std::string_view text, const ParseOptions& opt, Unit& u, Dialect d);
  ~Parser();
  bool Run();

 private:
  // ---- tokens
  const Token& Cur() const { return toks_[i_]; }
  const Token& T(uint32_t k) const { return toks_[i_ + k]; }  // k < 8
  uint8_t Kind() const { return toks_[i_].kind; }
  bool Is(uint8_t kind) const { return toks_[i_].kind == kind; }
  bool IsKw(uint8_t kw) const { return toks_[i_].kw == kw; }
  static bool Res(const Token& t, uint8_t kw) { return t.kw == kw && t.kind == T_Keyword; }
  void Next() {
    if (i_ < limit_) i_++;
  }
  bool Eat(uint8_t kind) { return Is(kind) ? (Next(), true) : false; }
  bool Expect(uint8_t kind) { return Eat(kind) || (Error(), false); }
  bool AtEnd() const { return i_ >= limit_; }
  uint32_t PrevEnd() const { return i_ ? toks_[i_ - 1].end() : 0; }
  // The token behind the partner of the opening bracket at `i` (behind the whole construct when it has none).
  uint32_t Behind(uint32_t i) const {
    const Token& t = toks_[i];
    return std::min(t.flags & TF_Unmatched ? std::max(t.aux, i + 1) : t.aux + 1, limit_);
  }
  // The same for a complete pair; else 0
  uint32_t BehindPair(uint32_t i) const {
    const Token& t = toks_[i];
    return t.flags & TF_Unmatched || t.aux >= limit_ ? 0 : t.aux + 1;
  }
  bool Adjacent(uint32_t i) const { return toks_[i].end() == toks_[i + 1].pos; }
  void Error() {
    if (errAt_ == i_ || quiet_) return;
    errAt_ = i_, u_.errors++;
#ifdef GL_CPP_STATS
    if (g_stats.nerr < 8) g_stats.errPos[g_stats.nerr++] = Cur().pos;
#endif
  }
  // The file seems to end at token z from now on; returns what is there really. (limit_ always has a T_End behind it,
  // or a loop over tokens would not stop there: Next() does not go further.)
  Token EndAt(uint32_t z) {
    Token t = toks_[z];
    toks_[z] = Token();
    toks_[z].pos = t.pos, toks_[z].flags = TF_NewLine;
    limit_ = z;
    return t;
  }
  // Both modes must find the same declarations, whatever the text is: the index keeps the stub, the editor looks at
  // the bodies. So every part that a stub skips (a body, an initializer, an array bound, ...) is measured by the same
  // function in both: `skip` moves i_ behind it, and with bodies `parse` then runs over exactly this part, as if the
  // file ended there. What it leaves over only gives name references. Parts inside such a part need no measuring.
  template <class Skip, class Parse>
  void Within(Skip&& skip, Parse&& parse) {
    if (region_) return parse();
    uint32_t at = i_, errors = u_.errors, errAt = errAt_, limit = limit_;
    skip();
    if (!bodies_) return;
    uint32_t z = i_;
    if (z == at) return Error();
    i_ = at, u_.errors = errors, errAt_ = errAt;
    Token behind = EndAt(z);
    region_ = true;
    parse();
    while (i_ < z && !cancelled_) SkipOne();
    i_ = z, limit_ = limit, region_ = false;
    toks_[z] = behind;
  }
  // The same for a part that ends at token z whatever is in it (a bracket pair, most of the time), also inside of one.
  template <class Parse>
  void Upto(uint32_t z, Parse&& parse) {
    z = std::min(z, limit_);
    if (!bodies_ || z <= i_) {
      i_ = std::max(i_, z);
      return;
    }
    uint32_t limit = limit_;
    bool region = region_;
    Token behind = EndAt(z);
    region_ = true;
    parse();
    while (i_ < z && !cancelled_) SkipOne();
    i_ = z, limit_ = limit, region_ = region;
    toks_[z] = behind;
  }
  bool Cancelled() { return cancelled_ || (cancel_ && (cancelled_ = cancel_->load(std::memory_order_relaxed))); }
  void SkipOne();                        // an error: steps over a token, or over a bracket and what is in it
  void Flatten(uint32_t a, uint32_t b);  // the identifiers in between become Name expressions (left on scratch_)
  void Names(uint32_t a, uint32_t b) {   // the same, left nowhere
    size_t base = scratch_.size();
    Flatten(a, b);
    scratch_.resize(base);
  }

  struct Deep {  // the recursion limit
    explicit Deep(Parser& p) : p(p), over(++p.depth_ > kMaxDepth) {}
    ~Deep() { p.depth_--; }
    Parser& p;
    bool over;
  };
  static constexpr int kMaxDepth = 200;

  // ---- building
  List Take(size_t base) {  // the ids on scratch_ from `base` on become a List
    if (scratch_.size() == base) return {};
    List l{(uint32_t)u_.lists.size(), (uint32_t)(scratch_.size() - base)};
    u_.lists.insert(u_.lists.end(), scratch_.begin() + (ptrdiff_t)base, scratch_.end());
    scratch_.resize(base);
    return l;
  }
  Atom KwAtom(uint8_t kw) { return kwAtoms_[kw] ? kwAtoms_[kw] : kwAtoms_[kw] = in_.Str(KwText(kw)); }
  std::string_view Text(uint32_t tok) const { return text_.substr(toks_[tok].pos, toks_[tok].len); }
  std::string_view Text(Span s) const { return text_.substr(s.pos, s.len); }
  static Span SpanOf(const Token& t) { return {t.pos, t.len}; }
  static Span Between(uint32_t a, uint32_t b) { return {a, b > a ? b - a : 0}; }
  void AddRef(RefKind k, Span s, uint32_t id) {
    if (bodies_ && s.len) u_.refs.push_back({s, k, id});
  }
  Decl& D(DeclId d) { return u_.decls[d]; }
  Type& Ty(TypeId t) { return u_.types[t]; }
  Expr& E(ExprId e) { return u_.exprs[e]; }
  DeclId NewDecl(DeclKind k, uint32_t flags, Atom name, Span nameSpan, uint32_t start);
  DeclId NewDecl(DeclKind k, uint32_t flags, uint32_t tok, uint32_t start) {  // tok: the name, or kNone
    if (tok == kNone || toks_[tok].kind != T_Ident) return NewDecl(k, flags, 0, Span(), start);
    return NewDecl(k, flags, toks_[tok].aux, SpanOf(toks_[tok]), start);
  }
  void Macros(uint32_t before);  // the #defines in front of this place become declarations
  void EndDecl(DeclId d) {
    Decl& x = D(d);
    x.span.len = std::max({PrevEnd(), x.nameSpan.end(), x.span.pos}) - x.span.pos;
  }
  TypeId NewType(TypeKind k, uint32_t start);
  TypeId Wrap(TypeKind k, TypeId a, uint32_t start);
  ExprId New(ExprKind k, uint32_t start);
  ExprId End(ExprId e) {
    E(e).span = Between(E(e).span.pos, PrevEnd());
    return e;
  }
  Span DocAt(uint32_t tok) const;
  void TrailDoc(DeclId d);  // the comment behind a member, when there is none in front of it
  List One(uint32_t id) {
    size_t b = scratch_.size();
    if (id) scratch_.push_back(id);
    return Take(b);
  }

  // ---- what is known of a name without looking at other files: where the tokens show it to be a type (or a template)
  enum : uint8_t { N_Type = 1, N_Used = 2, N_Template = 4, N_Var = 8, N_Concept = 16 };  // N_Used: only used like one; N_Var: declared
  void Learn();
  uint8_t Hint(Atom a) {
    if (!learned_) Learn();
    return a < hint_.size() ? hint_[a] : (uint8_t)0;
  }
  bool IsLocalVar(Atom a) const { return a < local_.size() && local_[a]; }
  static bool AllCaps(std::string_view s);
  bool Caps(uint32_t tok) const { return AllCaps(Text(tok)); }

  // ---- types.cpp
  struct Scan {
    uint32_t end = 0;      // the token behind the type; 0: there is none
    uint32_t name = 0;     // the last identifier of its name
    bool certain = false;  // cannot be an expression: has a keyword
    bool pointer = false;  // ends with * or &
    bool generic = false, dotted = false;
    bool weak = false;  // reads as a function type, but could be a call: a(), a(b)
  };
  Scan ScanType(uint32_t i, bool abstract = false, int depth = 0);
  Scan ScanName(uint32_t i, int depth = 0);        // a::b<c>::d; stops in front of ::*, ::~ and ::operator
  bool IsArgs(uint32_t lt, int depth = 0);         // the '<' behind a name opens template arguments
  uint32_t ScanArgs(uint32_t lt, int depth, bool& typey, bool& logic);  // the closing '>' or 0
  uint32_t SkipNoise(uint32_t i) const;            // attributes and macros that are none of the declaration's business
  bool IsNoise(uint32_t i) const;
  bool NoiseArgs(uint32_t i) const;
  bool IsParams(uint32_t open, bool local, int depth = 0);  // ( ... ) are parameters, not arguments
  TypeId ParseTypeName(uint32_t stop = kNone);     // a::b<c>::d, up to token `stop`
  List ParseArgList();                             // at '<' (flagged)
  void SkipArg(uint32_t close);
  TypeId ParseType(bool abstract = true);          // a type-id
  TypeId LiteralType(uint32_t from, uint32_t to);  // an expression as a template argument

  // ---- decls.cpp
  enum Scope : uint8_t { S_Namespace, S_Class, S_Local };
  struct Ctx {
    Scope scope = S_Namespace;
    DeclId decl = kNone;
    Atom name = 0;
    uint32_t access = 0;  // F_Private / F_Protected of what follows
    bool hidden = false;  // in an anonymous namespace
  };
  enum class SpecAt : uint8_t { Decl, Param, Type };
  struct Specs {
    TypeId type = 0;
    bool has = false;  // a type was written (also auto)
    bool isTypedef = false, isFriend = false, isExtern = false, isStatic = false, isConst = false, isConstexpr = false,
         isVirtual = false, isExplicit = false, macro = false, restart = false;  // macro: one stood in front; restart: it was a thing of its own
    DeclId def = kNone;       // the class or enum written in it
    uint32_t alias = kNone;   // typedef struct { } X: the token X, which named the struct
    uint32_t method = kNone;  // STDMETHOD(name): the token of the name
  };
  struct Dtor {  // a declarator, looked over before anything is made of it
    uint32_t name = kNone;  // the token of the (last) name
    uint32_t first = kNone;  // where the name begins, with what qualifies it
    uint32_t after = 0;     // the token behind the name (and its template arguments)
    uint8_t kind = 0;       // 0 a name, 1 ~name, 2 operator, 3 conversion operator
    bool function = false, pack = false;
    bool typeOnly = false;  // a "(" behind the name makes it a function type: typedef, parameter
    bool baseConst = false;  // what the first * or & leads to is const
    // set by BuildDtor
    bool isConst = false, indirect = false, reference = false;  // of the outermost part: "* const"; it is a pointer or reference
    TypeId qualifier = 0, conversion = 0;
    uint32_t params = kNone;  // where the "(" of the function itself is
  };
  void ParseItems(Ctx& c, bool file);
  void ParseDeclaration(Ctx& c);
  bool WrapsDecl(uint32_t i);
  void Recover();
  void ParseNamespace(Ctx& c, uint32_t start, Span doc, bool isInline);
  void ParseUsing(Ctx& c, uint32_t start, Span doc, size_t heads);
  bool NamespaceMacro(Ctx& c, uint32_t start);
  void CloseNamespace(Ctx* c);
  bool ParseModule();
  void AddImport(Import m);
  void ParseAttributes();
  void ParseMacroArgs();
  bool ParseSpecs(Specs& s, SpecAt at, Ctx& c, uint32_t start, Span doc, size_t heads);
  bool NoiseAhead(uint32_t i, SpecAt at, const Ctx& c, int depth = 0);
  bool Convention(uint32_t open) const;  // (CALLCONV *name)(
  bool ParseClass(Specs& s, SpecAt at, Ctx& c, uint32_t start, Span doc, size_t heads, bool macro);
  void ClassBody(DeclId d, Atom name, uint8_t kw, Ctx& outer);
  void ParseBases(DeclId d);
  void ParseEnum(Specs& s, SpecAt at, Ctx& c, uint32_t start, Span doc);
  void EnumBody(DeclId d);
  Dtor ScanDtor(uint32_t i, SpecAt at, const Ctx& c, const Specs& s, bool isParam = false);
  uint32_t ScanOperator(uint32_t i, bool& conversion);
  TypeId BuildDtor(TypeId base, Dtor& d, DeclId owner, uint32_t start);
  TypeId BuildSuffix(TypeId base, DeclId owner, uint32_t start, bool function);
  TypeId FunctionType(TypeId result, DeclId owner, uint32_t start);
  void ParseDtorName(Dtor& d);
  Atom DtorName(const Dtor& d, Span& span);
  bool HasNames(uint32_t open) const;
  bool Trailing();      // a macro behind a declarator: int x GUARDED_BY(m);
  bool TrailingAt(uint32_t i) const;
  DeclId Declare(Ctx& c, Specs& s, Dtor& d, uint32_t start, Span doc, size_t heads, bool& body);
  void ParseDecltype(Specs& s);
  void MacroFunction(Ctx& c, uint32_t start, Span doc);
  TypeId NameType(uint32_t tok);
  void Declarators(Ctx& c, Specs& s, uint32_t start, Span doc, size_t heads, bool single = false);
  DeclId Implied(DeclId parent, uint32_t from, uint32_t to);  // the scope named by the qualifiers of A::B::f
  void ParseParams(DeclId owner, bool decls);  // behind '('; types stay on scratch_ when !decls or for function types
  void EndParams(DeclId owner, DeclId first, Span visible);
  void FunctionRest(DeclId fn, DeclId first);
  void FunctionBody(DeclId fn);
  void SkipBody();
  void SkipCtorInit();
  void ParseCtorInit();
  void SkipInit();
  bool Strict() const { return (region_ || strict_) && !plain_; }
  void InitDecl(DeclId d);  // behind the "=", or at '{'
  void SkipHead();                    // template < ... >
  size_t ParseHeads();                // template <...> requires ...; leaves the '<' of each on heads_
  void SkipRequires();
  void AttachHeads(DeclId d, size_t base);
  void ParseTypeParams(DeclId owner, uint32_t lt);
  bool IsDummyName(uint32_t i) const;
  void MacroDecl(Ctx& c, uint32_t start, Span doc);
  bool ClassAhead(uint32_t i, const Ctx& c, bool macro);  // X { / X : public Y {, behind a macro that says "class"
  uint32_t FlagsFor(const Ctx& c, const Specs& s) const;

  struct FnState {
    DeclId parent, fn;
    size_t rets, labels;
    uint32_t start;
  };
  FnState EnterFn(DeclId fn);
  void LeaveFn(const FnState& s);

  // ---- stmts.cpp
  struct ScopeState {
    size_t locals, vars;
    uint32_t start;
  };
  ScopeState OpenScope() {
    ScopeState s{locals_.size(), vars_.size(), scopeStart_};
    scopeStart_ = Cur().pos;
    return s;
  }
  void CloseScope(const ScopeState& s, uint32_t end);
  void MarkVar(Atom a);
  void AddLocal(DeclId d, bool var);  // `visible` from its name to the end of the scope that is open
  DeclId NewLocal(uint32_t tok, TypeId type, ExprId init, uint32_t flags = 0);
  void ParseBlock();
  void ParseStatements();
  void ParseStatement();
  void ParseEmbedded();
  void ParseCondition(bool isFor = false);
  void ParseFor();
  void ParseTry();
  void ExprStatement();
  enum class DeclAt : uint8_t { Statement, Condition, For };
  bool LooksLikeDecl(DeclAt at);
  void LocalDecl(bool single);
  void ParseBinding(uint32_t start, ExprId from, bool semicolon);  // at '[' of auto [a, b]

  // ---- exprs.cpp
  ExprId ParseExpr(int minPrec = P_Assign);
  ExprId ParseRest(ExprId l, uint32_t start, int minPrec);
  ExprId ParseUnary();
  ExprId ParsePrimary();
  ExprId ParsePostfix(ExprId e, uint32_t start);
  ExprId FlattenExpr();
  ExprId Name(const Token& t);
  ExprId NameAt(uint32_t tok) { return Name(toks_[tok]); }
  ExprId Named(ExprKind k);
  ExprId ParseIdExpr();  // a, a::b<c>::d, ~a, operator+
  ExprId Member(ExprId a, Atom name, Span nameSpan, Op op, uint32_t start);
  ExprId MemberName(ExprId a, Op op, uint32_t start);
  ExprId Literal(Lit l);
  ExprId Op1(ExprKind k, Op op, ExprId a, uint32_t start);
  ExprId TypeValue(ExprKind k, uint32_t start, TypeId t);
  bool IsCast();
  bool TypeInParens(uint32_t open);  // ( type )
  ExprId ParseLambda();
  bool LambdaAhead() const;
  ExprId ParseNew(uint32_t start);
  ExprId ParseBraces();  // { a, .b = c, [d] = e }
  List ParseArgs(uint8_t close);
  ExprId ParseRequires();
  ExprId ParseOperatorName(ExprId a, Op op, uint32_t start);
  bool CanStartExpr(uint32_t i) const;

  std::string_view text_;
  Unit& u_;
  bool bodies_;
  const std::atomic<bool>* cancel_;
  bool cancelled_ = false;
  Dialect dialect_;
  Interner in_;
  Lexed lexed_;
  std::vector<Token>& toks_ = lexed_.toks;
  uint32_t i_ = 0, n_ = 0, limit_ = 0;
  uint32_t errAt_ = kNone;
  int quiet_ = 0;        // errors do not count: the arguments of a macro can be anything
  bool region_ = false;  // inside Within
  bool plain_ = false;   // in "using x = ...", where only a type can stand
  bool strict_ = false;  // looking over an expression: '<' is not taken for a template bracket that easily
  int depth_ = 0;
  Atom kwAtoms_[K_Count] = {};

  std::vector<uint32_t> scratch_;
  std::vector<uint32_t> heads_;  // the '<' of the template heads in front of a declaration
  bool learned_ = false;
  std::vector<uint8_t> hint_;    // by atom
  std::vector<uint16_t> local_;  // by atom: how many locals of that name are visible
  std::vector<Atom> vars_;       // the ones counted in local_, by scope
  size_t macro_ = 0;             // the next #define
  std::unordered_map<uint64_t, DeclId> implied_;
  struct Opened {  // by _STD_BEGIN and the like
    DeclId ns, parent, scope;
  };
  std::vector<Opened> opened_;
  std::vector<Import> later_;                             // imports that are not #include
  std::vector<std::pair<uint32_t, Span>> importRefs_;     // (index into later_, where)
  std::vector<Import> inner_;                             // using inside of functions

  DeclId parent_ = kNone;  // the declaration new ones go into
  DeclId fn_ = kNone;      // the function being parsed
  std::vector<ExprId> rets_;
  std::vector<DeclId> locals_;  // whose `visible` still needs its end
  std::vector<DeclId> labels_;
  uint32_t scopeStart_ = 0;
  uint32_t start_ = kNone;  // where the declaration began of which ParseDeclaration reads the rest, and its comment
  Span doc_;
};

}  // namespace lang::cpp
