// The C# parser: recursive descent over the token array of lexer.h. Split over types.cpp (types, looking ahead for
// them), decls.cpp (everything outside function bodies), stmts.cpp and exprs.cpp (bodies). The choices it makes are
// described at the top of csharp.cpp.
#pragma once
#include "../frontend.h"
#include "lexer.h"

namespace lang::cs {

// Binding strength of the binary operators, lowest first.
enum Prec : int {
  P_Assign = 1,  // = += =>
  P_Cond,        // ?:
  P_Coalesce,    // ??
  P_OrOr,
  P_AndAnd,
  P_Bar,
  P_Caret,
  P_Amp,
  P_Equal,
  P_Relation,  // < > <= >= is as
  P_Shift,
  P_Add,
  P_Mul,
  P_Switch,  // switch, with
  P_Range,
  P_Unary,
};

enum class TypeMode : uint8_t {
  Decl,  // certainly a type: every ? and * behind it belongs to it
  Expr,  // behind is / as: "x is T ? a : b"
  New,   // behind new: the [ of "new T[3]" is not a part of it
};

enum class PatCtx : uint8_t {
  Is,    // x is <pattern>: a plain name is a type
  Case,  // case <pattern>: / <pattern> =>: a plain name is a constant
};

class Parser {
 public:
  Parser(std::string_view text, const ParseOptions& opt, Unit& u);
  bool Run();

 private:
  // ---- tokens
  const Token& Cur() const { return toks_[i_]; }
  const Token& T(uint32_t k) const { return toks_[i_ + k]; }  // k < 8
  uint8_t Kind() const { return toks_[i_].kind; }
  bool Is(uint8_t kind) const { return toks_[i_].kind == kind; }
  bool IsKw(uint8_t kw) const { return toks_[i_].kw == kw; }  // reserved or contextual
  static bool Reserved(const Token& t, uint8_t kw) { return t.kind == T_Keyword && t.kw == kw; }
  void Next() {
    if (i_ < limit_) i_++;
  }
  bool Eat(uint8_t kind) { return Is(kind) ? (Next(), true) : false; }
  bool Expect(uint8_t kind) { return Eat(kind) || (Error(), false); }
  // The end of the file, or of the hole of an interpolated string that is being parsed.
  bool AtEnd() const { return i_ >= limit_; }
  bool AtBoundary() const { return Is(T_Keyword) && IsBoundaryKw(Cur().kw); }
  uint32_t PrevEnd() const { return i_ ? toks_[i_ - 1].end() : 0; }
  // The token behind the partner of the opening bracket at `i` (behind the whole construct when it has none).
  uint32_t Behind(uint32_t i) const {
    const Token& t = toks_[i];
    return std::min(t.flags & TF_Unmatched ? std::max(t.aux, i + 1) : t.aux + 1, n_);
  }
  // The token behind the closing bracket of a complete pair, else 0.
  uint32_t BehindPair(uint32_t i) const { return toks_[i].flags & TF_Unmatched ? 0 : toks_[i].aux + 1; }
  bool Adjacent(uint32_t i) const { return toks_[i].end() == toks_[i + 1].pos; }
  void Error() {
    if (errAt_ != i_) errAt_ = i_, u_.errors++;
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
  // the bodies. So every part that a stub skips (a body, an initializer, attributes, ...) is measured by the same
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
  bool Cancelled() { return cancelled_ || (cancel_ && (cancelled_ = cancel_->load(std::memory_order_relaxed))); }
  void SkipOne();                          // an error: steps over a token, or over a bracket and what is in it
  void Flatten(uint32_t a, uint32_t b);    // the identifiers in between become Name expressions (left on scratch_)
  uint32_t FirstBoundary(uint32_t a, uint32_t b) const;  // or b

  struct Deep {  // the recursion limit
    explicit Deep(Parser& p) : p(p), over(++p.depth_ > kMaxDepth) {}
    ~Deep() { p.depth_--; }
    Parser& p;
    bool over;
  };
  static constexpr int kMaxDepth = 256;

  // ---- building
  List Take(size_t base) {  // the ids on scratch_ from `base` on become a List
    List l{(uint32_t)u_.lists.size(), (uint32_t)(scratch_.size() - base)};
    u_.lists.insert(u_.lists.end(), scratch_.begin() + (ptrdiff_t)base, scratch_.end());
    scratch_.resize(base);
    return l;
  }
  Atom KwAtom(uint8_t kw) { return kwAtoms_[kw] ? kwAtoms_[kw] : kwAtoms_[kw] = in_.Str(KwText(kw)); }
  static Span SpanOf(const Token& t) { return {t.pos, t.len}; }
  static Span Between(uint32_t a, uint32_t b) { return {a, b > a ? b - a : 0}; }
  void AddRef(RefKind k, uint32_t tok, uint32_t id) {
    if (bodies_) u_.refs.push_back({SpanOf(toks_[tok]), k, id});
  }
  Decl& D(DeclId d) { return u_.decls[d]; }
  Type& Ty(TypeId t) { return u_.types[t]; }
  Expr& E(ExprId e) { return u_.exprs[e]; }
  // `tok`: the name token (adds the reference), or kNone
  DeclId NewDecl(DeclKind k, uint32_t flags, uint32_t tok, uint32_t start);
  void EndDecl(DeclId d) {
    Decl& x = D(d);
    x.span.len = std::max({PrevEnd(), x.nameSpan.end(), x.span.pos}) - x.span.pos;
  }
  TypeId NewType(TypeKind k, uint32_t start);
  void EndType(TypeId t) { Ty(t).span = Between(Ty(t).span.pos, PrevEnd()); }
  ExprId New(ExprKind k, uint32_t start);
  ExprId End(ExprId e) {
    E(e).span = Between(E(e).span.pos, PrevEnd());
    return e;
  }
  Span DocAt(uint32_t tok) const;

  // ---- types.cpp
  // Looks whether a type starts at token i and returns the token behind it, 0 if there is none. Every '<' and '(' is
  // decided once and remembered in its flags, which keeps repeated looks linear.
  struct Scan {
    uint32_t end = 0;
    bool pointer = false;   // ends with '*'
    bool certain = false;   // cannot be an expression: has a keyword, [], ?, a tuple
    bool nullable = false;  // ends with '?'
    bool generic = false;   // ends with '>'
    bool dotted = false;
  };
  Scan ScanType(uint32_t i);
  bool IsTypeArgs(uint32_t lt);  // the '<' at a name in an expression: type arguments, or less-than?
  bool IsRank(uint32_t i) const { return toks_[i].kind == T_LBracket && (toks_[i + 1].kind == T_RBracket || toks_[i + 1].kind == T_Comma); }
  TypeId ParseType(TypeMode m = TypeMode::Decl);
  TypeId ParseTypeName(uint32_t stopDot = kNone);  // A.B<C>.D, up to the dot at token `stopDot`
  List ParseTypeArgs();
  TypeId ParseTupleType();
  TypeId ParseFnPtr();
  bool CanStartExpr(uint32_t i) const;

  // ---- decls.cpp
  struct Mods {
    uint32_t flags = 0;
    bool access = false, external = false, isRef = false, isRefReadonly = false;
  };
  struct TypeCtx {
    DeclId decl = kNone;
    Atom name = 0;
    DeclKind kind = DeclKind::Namespace;  // Namespace also for the file itself
    bool extension = false;               // inside extension(...) { }
  };
  void ParseUnit();
  void ParseNamespaceItems(DeclId ns, bool file);
  void ParseUsing(DeclId ns, bool global);
  void ParseNamespace();
  bool IsMemberAhead(uint32_t i) const;
  void ParseAttributes(bool atFile = false);
  Mods ParseModifiers();
  bool ContextualModifier(uint32_t i) const;
  void ParseMember(const TypeCtx& c);
  void ParseTypeDecl(const TypeCtx& c, uint32_t start, Span doc, Mods m, DeclKind k, bool record);
  void ParseExtensionBlock(const TypeCtx& c, uint32_t start, Span doc);
  void ParseEnumBody(DeclId en);
  void ParseMembers(const TypeCtx& c);
  void ParseDelegate(const TypeCtx& c, uint32_t start, Span doc, Mods m);
  void ParseFields(DeclKind k, uint32_t flags, TypeId type, uint32_t start, Span doc);
  void PropertyRest(DeclId prop);  // { accessors } = init; or => expr;
  void ParseAccessors(DeclId prop);
  uint32_t LastDot();
  // A namespace cannot stand in a type: its } is missing.
  bool IsKwEndsType() const { return Is(T_Keyword) && Cur().kw == K_namespace; }
  void ParseOperator(const TypeCtx& c, uint32_t start, Span doc, Mods m, TypeId type, TypeId iface);
  uint32_t FlagsFor(const TypeCtx& c, const Mods& m, DeclKind k) const;
  List OneType(TypeId t) {
    size_t b = scratch_.size();
    if (t) scratch_.push_back(t);
    return Take(b);
  }
  void ParseTypeParams(DeclId owner);
  void ParseConstraints(DeclId owner, DeclId firstTp, DeclId lastTp);
  bool ParseParams(DeclId owner, uint8_t close, ExprId lambda = 0);  // true: the first one has "this"
  void EndParams(DeclId owner, DeclId first, DeclId last, Span visible);
  void FunctionRest(DeclId fn, DeclId firstTp, DeclId lastTp, bool semicolon = true);
  void FunctionBody(DeclId fn, bool semicolon);
  // ---- measuring what a stub leaves out (see Within)
  enum class SkipAt : uint8_t { Semi, Comma, Param, Enum };  // the initializer of a property / field / parameter / enum member
  void SkipBody();         // the { } of a function
  void SkipInit(SkipAt m); // an expression, up to ; ) ] } (and the comma, but for Semi)
  void SkipStatement();    // a top-level statement
  void SkipAttributes();   // [ ... ]
  void SkipArgs();         // ( ... ) of a constructor call
  bool NextMember(SkipAt m);  // at a new line: the ; is missing, here is the next declaration
  bool UsingStatement();
  bool StatementAhead();   // at file level
  void ParseAttributeList();
  void InitDecl(DeclId d, SkipAt m);  // behind the "=": an initializer

  struct FnState {
    DeclId parent, fn;
    size_t rets, labels;
    uint32_t start;
    bool async;
  };
  FnState EnterFn(DeclId fn, bool async);
  void LeaveFn(const FnState& s);

  // ---- stmts.cpp
  struct ScopeState {
    size_t locals;
    uint32_t start;
  };
  ScopeState OpenScope() {
    ScopeState s{locals_.size(), scopeStart_};
    scopeStart_ = Cur().pos;
    return s;
  }
  void CloseScope(const ScopeState& s, uint32_t end);
  void EndLocals(size_t from, size_t to, uint32_t end);  // these are visible up to `end`
  DeclId NewLocal(uint32_t tok, TypeId type, ExprId init, uint32_t flags = 0);
  void ParseBlock();
  void ParseStatements(uint8_t until);
  void ParseStatement();
  void ParseEmbedded();  // the statement of an if / while / ...: a scope of its own
  void ParseLocalDecl(uint32_t flags, bool semicolon = true);
  void ParseLocalFunction();
  bool LooksLikeDecl(uint32_t i);  // <type> <name> at token i
  void ParseForeach();
  void ParseSwitch();
  void ParseTry();
  void ExprStatement();
  ExprId Paren();  // ( expr )

  // ---- exprs.cpp
  ExprId ParseExpr(int minPrec = P_Assign);
  ExprId ParseRest(ExprId l, uint32_t start, int minPrec);
  ExprId ParseUnary(bool lambda);
  ExprId ParsePrimary(bool lambda);
  ExprId ParsePostfix(ExprId e, uint32_t start);
  ExprId FlattenExpr();
  ExprId Name(uint32_t tok);
  ExprId Named(ExprKind k);  // NamedArg / Label: the identifier at i_, which it steps over
  ExprId Member(ExprId a, uint32_t tok, uint32_t start);
  ExprId Literal(Lit l);
  ExprId Op1(ExprKind k, Op op, ExprId a, uint32_t start);
  ExprId ParseInterpolated();
  ExprId ParseParen();
  bool IsCast();  // at '('
  bool HasComma(uint32_t open) const;
  bool LambdaAhead();
  ExprId ParseLambda();
  ExprId ParseAnonymousObject(uint32_t start);
  ExprId ParseNew();
  ExprId ParseStackalloc();
  void ParseInitializer(ExprId target, ExprId node);  // { A = 1, B = { ... }, x, {k, v}, [i] = v } into node.args
  ExprId ParseArrayInit();                            // { 1, 2 }
  ExprId ParseInitValue();                            // an expression or { ... }
  List ParseArgs(uint8_t close, ExprId call, bool attribute = false);  // behind the opening bracket; eats the closing one
  ExprId ParseCollection();
  ExprId ParseSwitchExpr(ExprId a, uint32_t start);
  ExprId ParseQuery();
  bool QueryAhead();
  bool QueryKw(uint32_t i) const;
  ExprId ParseDecon(ExprId from, bool var);  // ( ... ) on the left of a deconstruction
  ExprId ParseDeconAssign(uint32_t start, bool var);
  ExprId Component(ExprId from, int index);
  void PatchDecon(size_t base, ExprId source);
  ExprId ParsePattern(ExprId input, PatCtx c, bool brackets = false);
  ExprId ParsePrimaryPattern(ExprId input, PatCtx c, bool brackets);
  ExprId ParsePatternTail(ExprId input, TypeId type, uint32_t start);
  ExprId ParseDesignation(ExprId input);
  bool IsDesignator(uint32_t i) const;

  std::string_view text_;
  Unit& u_;
  bool bodies_;
  const std::atomic<bool>* cancel_;
  bool cancelled_ = false;
  Interner in_;
  Lexed lexed_;
  std::vector<Token>& toks_ = lexed_.toks;
  uint32_t i_ = 0, n_ = 0, limit_ = 0;
  uint32_t errAt_ = kNone;
  bool region_ = false;    // inside Within
  int depth_ = 0;
  Atom kwAtoms_[K_Count] = {};

  std::vector<uint32_t> scratch_;
  struct ScanOpen {
    uint32_t tok, items;
  };
  std::vector<ScanOpen> scan_;

  DeclId parent_ = kNone;  // the declaration new ones go into
  DeclId fn_ = kNone;      // the function being parsed
  bool async_ = false;     // "await" is a keyword here for certain
  int query_ = 0;          // inside a query expression: its keywords end expressions
  int pattern_ = 0;        // inside a pattern: "and", "or" and "when" end expressions
  std::vector<ExprId> rets_;
  std::vector<DeclId> locals_;   // whose `visible` still needs its end
  std::vector<DeclId> labels_;   // the same for the labels of the function
  uint32_t scopeStart_ = 0;
  std::vector<ExprId> outs_;     // "out var x" arguments waiting for their call
  std::vector<ExprId> decons_;   // components of a deconstruction waiting for its right side
};

}  // namespace lang::cs
