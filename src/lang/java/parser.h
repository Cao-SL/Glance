// The Java parser: recursive descent over the token array of lexer.h. Split over types.cpp (types, looking ahead for
// them), decls.cpp (everything outside function bodies), stmts.cpp and exprs.cpp (bodies). The choices it makes are
// described at the top of java.cpp.
#pragma once
#include "../frontend.h"
#include "lexer.h"
#include "lombok.h"

namespace lang::java {

// Binding strength of the binary operators, lowest first.
enum Prec : int {
  P_Assign = 1,
  P_Cond,
  P_OrOr,
  P_AndAnd,
  P_Bar,
  P_Caret,
  P_Amp,
  P_Equal,
  P_Relation,  // < > <= >= instanceof
  P_Shift,
  P_Add,
  P_Mul,
  P_Unary,
};

class Parser {
 public:
  Parser(std::string_view text, const ParseOptions& opt, Unit& u, const LombokConfig* config = nullptr);
  bool Run();

 private:
  friend class Lombok;
  // ---- tokens
  const Token& Cur() const { return toks_[i_]; }
  const Token& T(uint32_t k) const { return toks_[i_ + k]; }  // k < 8
  uint8_t Kind() const { return toks_[i_].kind; }
  bool Is(uint8_t kind) const { return toks_[i_].kind == kind; }
  bool IsKw(uint8_t kw) const { return toks_[i_].kw == kw; }  // reserved or contextual
  static bool Reserved(const Token& t, uint8_t kw) { return t.kind == T_Keyword && t.kw == kw; }
  static bool IsPrim(const Token& t) { return t.kind == T_Keyword && IsPrimKw(t.kw); }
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
    return std::min(t.flags & TF_Unmatched ? std::max(t.aux, i + 1) : t.aux + 1, n_);
  }
  // The token behind the closing bracket of a complete pair, else 0.
  uint32_t BehindPair(uint32_t i) const { return toks_[i].flags & TF_Unmatched ? 0 : toks_[i].aux + 1; }
  bool Adjacent(uint32_t i) const { return toks_[i].end() == toks_[i + 1].pos; }
  void Error() {

    if (errAt_ != i_) errAt_ = i_, u_.errors++;
  }
  // The file seems to end at token z from now on; returns what is there really.
  Token EndAt(uint32_t z) {
    Token t = toks_[z];
    toks_[z] = Token();
    toks_[z].pos = t.pos, toks_[z].flags = TF_NewLine;
    limit_ = z;
    return t;
  }
  // Both modes must find the same declarations, whatever the text is: the index keeps the stub, the editor looks at
  // the bodies. So every part that a stub skips (a body, an initializer, an annotation) is measured by the same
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
    const size_t locals = locals_.size();
    parse();
    while (i_ < z && !cancelled_) SkipOne();
    EndLocals(locals, locals_.size(), PrevEnd());
    locals_.resize(std::min(locals, locals_.size()));
    i_ = z, limit_ = limit, region_ = false;
    toks_[z] = behind;
  }
  bool Cancelled() { return cancelled_ || (cancel_ && (cancelled_ = cancel_->load(std::memory_order_relaxed))); }
  void SkipOne();                          // an error: steps over a token, or over a bracket and what is in it
  void Flatten(uint32_t a, uint32_t b);    // the identifiers in between become Name expressions (left on scratch_)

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
  // Looks whether a type starts at token i. Every '<' is decided once and remembered in its flags, which keeps
  // repeated looks linear.
  struct Scan {
    uint32_t end = 0;      // the token behind it; 0: there is none
    bool certain = false;  // cannot be an expression: a primitive type or an array
    bool generic = false;  // ends with '>'
    bool dotted = false;
  };
  Scan ScanType(uint32_t i);
  uint32_t ScanAnnotations(uint32_t i) const;  // the token behind the annotations at i
  bool TypeInExpr(uint32_t i);                 // a type like Foo<X>[] in front of :: or .class
  TypeId ParseType(bool arrays = true);
  TypeId ParseTypeName();
  List ParseTypeArgs();
  TypeId ParseTypeArg();
  TypeId ParseDims(TypeId t);  // [] [] behind a type or a name
  TypeId ArrayOf(TypeId t);
  bool CanStartExpr(uint32_t i) const;

  // ---- decls.cpp
  struct Mods {
    uint32_t flags = 0;
    bool access = false, dflt = false;
    uint32_t anns = 0, annCount = 0;  // in anns_
  };
  struct TypeCtx {
    DeclId decl = kNone;
    Atom name = 0;
    DeclKind kind = DeclKind::Class;
    bool record = false;
  };
  void ParseUnit();
  void ParsePackage(uint32_t start);
  void ParseImport();
  bool ModuleAhead(uint32_t i) const;
  void ParseModule(uint32_t start, Span doc);
  Atom Dotted(uint32_t a, uint32_t b);  // the text of the tokens [a, b)
  Mods ParseModifiers();
  void ParseAnnotation();
  ExprId ParseAnnotationValue();
  bool IsModifier(uint32_t i) const;
  uint8_t TypeKw(uint32_t i) const;     // K_class, K_interface, K_enum, K_record, K_at (an annotation type), or 0
  void ParseMember(TypeCtx& c, bool file = false);
  void ParseTypeDecl(uint8_t kw, uint32_t start, Span doc, Mods m, const TypeCtx* in);
  void ParseMembers(TypeCtx& c);
  void ParseBody(TypeCtx& c);           // at '{': of a type
  void ParseEnumConstants(DeclId en);
  void ParseTypeParams();               // of parent_
  void ParseParams(ExprId lambda = 0);  // behind '(': eats the ')'
  void EndParams(DeclId first, Span visible);
  void ParseRecordHeader(TypeCtx& c);
  void ParseFields(const TypeCtx& c, uint32_t flags, TypeId type, uint32_t start, Span doc, const Mods& m);
  void FunctionRest(DeclId fn, DeclId firstParam);
  void InitBlock(uint32_t start, bool isStatic);
  uint32_t FlagsFor(const TypeCtx* c, const Mods& m) const;
  void ImplicitClass();
  List TypeList();                      // A, B, C
  void SkipInit(bool comma);
  bool NextMember();
  static constexpr uint8_t K_at = 255;

  struct FnState {
    DeclId parent, fn;
    size_t rets, labels, yields;
    int switches;
  };
  FnState EnterFn(DeclId fn);
  void LeaveFn(const FnState& s);

  // ---- lombok.cpp
  struct LomAnn {
    uint8_t kind;
    uint32_t at, name, args;  // tokens: the '@', the last part of the name, the '(' or 0
  };
  struct LomNoted {
    DeclId decl;
    uint32_t first, count;  // in anns_
    bool init;
  };
  uint8_t LombokKind(uint32_t a, uint32_t b) const;
  void NoteAnnotation();
  void Note(DeclId d, const Mods& m, bool init = false) {
    if (lombok_) noted_.push_back({d, m.anns, m.annCount, init});
  }
  void AddLombok();

  // ---- stmts.cpp
  struct ScopeState {
    size_t locals;
  };
  ScopeState OpenScope() { return {locals_.size()}; }
  void CloseScope(const ScopeState& s, uint32_t end);
  void EndLocals(size_t from, size_t to, uint32_t end);  // these are visible up to `end`
  DeclId NewLocal(uint32_t tok, TypeId type, ExprId init, uint32_t flags = 0);
  void NoteLocal(DeclId d);
  // Statements return whether what is behind them can be reached (when in doubt: yes).
  bool ParseBlock();
  bool ParseStatements();
  bool ParseStatement();
  bool ParseEmbedded();  // the statement of an if / while / ...: a scope of its own
  bool ParseIf();
  void ParseLocalDecl(uint32_t flags, bool semicolon = true);
  bool LooksLikeDecl(uint32_t i);  // <type> <name> at token i
  bool LocalType(uint32_t i) const;
  bool ParseTry();
  void ParseFor();
  bool YieldAhead() const;
  ExprId Paren();  // ( expr )
  // The variables of patterns that are there when `e` is true / false.
  void Flow(ExprId e, bool when, std::vector<DeclId>& out, int depth = 0) const;

  // ---- exprs.cpp
  ExprId ParseExpr(int minPrec = P_Assign);
  ExprId ParseUnary();
  ExprId ParsePrimary();
  ExprId ParsePostfix(ExprId e, uint32_t start);
  ExprId FlattenExpr();
  ExprId Name(uint32_t tok);
  ExprId Member(ExprId a, uint32_t tok, uint32_t start);
  ExprId Literal(Lit l);
  ExprId TypeExpr(uint32_t start);  // Name with `type`: int[] in front of :: or .class
  bool IsCast();                    // at '('
  ExprId ParseCast();
  bool LambdaAhead() const;
  ExprId ParseLambda();
  ExprId ParseNew(ExprId outer, uint32_t start);
  ExprId ParseArrayInit();
  ExprId ParseInitValue() { return Is(T_LBrace) ? ParseArrayInit() : ParseExpr(); }
  List ParseArgs();                 // behind '('; eats the ')'
  ExprId ParseSwitch(bool statement);
  void ParseCaseLabel(ExprId on);
  void ParseCaseConstants(ExprId on);
  bool PatternAhead(uint32_t i);
  // record / index: the record pattern this is a component of. Returns an Is expression.
  ExprId ParsePattern(ExprId input, TypeId record, uint32_t index);

  std::string_view text_;
  std::wstring_view path_;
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
  Atom opAtoms_[T_Count] = {};

  std::vector<uint32_t> scratch_;
  std::vector<uint32_t> scan_;

  DeclId parent_ = kNone;  // the declaration new ones go into
  DeclId fn_ = kNone;      // the function being parsed
  DeclId lastType_ = kNone;      // the last type at file level
  DeclId implicit_ = kNone;      // the class of a file that has methods outside of any
  std::vector<ExprId> rets_;
  std::vector<ExprId> yields_;   // the values of the switch expressions around
  int switches_ = 0;             // how many of them, in this function
  bool overrides_ = false;       // @Override was among the modifiers
  ExprId last_ = 0;              // the last annotation
  std::vector<DeclId> locals_;   // whose `visible` still needs its end
  std::vector<DeclId> labels_;   // the same for the labels of the function
  struct Pattern {
    ExprId is;
    DeclId local;
  };
  std::vector<Pattern> patterns_;
  bool lombok_ = false;             // the file has something of Lombok: what follows is only kept then
  int annDepth_ = 0;                // inside the arguments of an annotation
  std::vector<LomAnn> anns_;
  std::vector<LomNoted> noted_;     // types, fields, methods and parameters
  const LombokConfig* config_ = nullptr;
};

}  // namespace lang::java
