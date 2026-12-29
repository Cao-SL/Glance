// The Go parser: recursive descent over the token array of lexer.h. decls.cpp has everything outside function bodies and
// the types, body.cpp statements and expressions. The choices it makes are described at the top of go.cpp.
#pragma once
#include "../frontend.h"
#include "lexer.h"

namespace lang::go {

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
  void Next() {
    if (i_ < limit_) i_++;
  }
  bool Eat(uint8_t kind) { return Is(kind) ? (Next(), true) : false; }
  bool Expect(uint8_t kind) { return Eat(kind) || (Error(), false); }
  bool AtEnd() const { return i_ >= limit_; }
  uint32_t PrevEnd() const { return i_ ? toks_[i_ - 1].end() : 0; }
  // The token behind the partner of the opening bracket at `i` (what ends the construct when it has none).
  uint32_t Behind(uint32_t i) const {
    const Token& t = toks_[i];
    return std::min(t.flags & TF_Unmatched ? std::max(t.aux, i + 1) : t.aux + 1, n_);
  }
  // The next token, over what is in braces: a stub has nothing there.
  uint32_t Step(uint32_t i) const { return toks_[i].kind == T_LBrace ? Behind(i) : i + 1; }
  static bool Opens(uint8_t k) { return k == T_LBrace || k == T_LParen || k == T_LBracket; }
  static bool Closes(uint8_t k) { return k == T_RBrace || k == T_RParen || k == T_RBracket; }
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
  // The tokens [i_, z) are something a stub leaves out (a body, an initializer, the length of an array): with bodies
  // `parse` runs over exactly this part, as if the file ended there; in both cases i_ is behind it afterwards.
  template <class Parse>
  void Within(uint32_t z, Parse&& parse) {
    if (bodies_ && z > i_) {
      const uint32_t limit = limit_;
      const bool inside = inside_;
      Token behind = EndAt(z);
      inside_ = true;
      parse();
      while (i_ < z && !cancelled_) SkipOne();
      limit_ = limit, inside_ = inside;
      toks_[z] = behind;
    }
    i_ = z;
  }
  bool Cancelled() { return cancelled_ || (cancel_ && (cancelled_ = cancel_->load(std::memory_order_relaxed))); }
  void SkipOne();                        // an error: steps over a token, or over a bracket and what is in it
  void Flatten(uint32_t a, uint32_t b);  // the identifiers in between become Name expressions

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
  List One(uint32_t id) {
    const size_t b = scratch_.size();
    if (id) scratch_.push_back(id);
    return Take(b);
  }
  static Span SpanOf(const Token& t) { return {t.pos, t.len}; }
  static Span Between(uint32_t a, uint32_t b) { return {a, b > a ? b - a : 0}; }
  void AddRef(RefKind k, uint32_t tok, uint32_t id) {
    if (bodies_) u_.refs.push_back({SpanOf(toks_[tok]), k, id});
  }
  Decl& D(DeclId d) { return u_.decls[d]; }
  Type& Ty(TypeId t) { return u_.types[t]; }
  Expr& E(ExprId e) { return u_.exprs[e]; }
  std::string_view Text(const Token& t) const { return text_.substr(t.pos, t.len); }
  bool Blank(uint32_t tok) const { return toks_[tok].len == 1 && text_[toks_[tok].pos] == '_'; }
  // `tok`: the name token (adds the reference), or kNone
  DeclId NewDecl(DeclKind k, uint32_t flags, uint32_t tok, uint32_t start);
  void EndDecl(DeclId d) {
    Decl& x = D(d);
    x.span.len = std::max({PrevEnd(), x.nameSpan.end(), x.span.pos}) - x.span.pos;
  }
  uint32_t Access(uint32_t tok) const;  // F_Exported or F_Internal, by the first letter
  TypeId NewType(TypeKind k, uint32_t start);
  TypeId EndType(TypeId t) {
    Ty(t).span = Between(Ty(t).span.pos, PrevEnd());
    return t;
  }
  Span DocAt(uint32_t tok) const;
  Span TrailingDoc() const;  // behind the declaration that ends at i_, on the same line

  // ---- decls.cpp
  void ParseFile();
  void ParseImports();
  void ParseImport();
  template <class Spec>
  void Group(Spec&& spec);       // one, or ( several )
  void ParseVars(bool constant);  // const, var; at the keyword
  void ParseTypes();
  void ParseTypeSpec(uint32_t start, Span doc);
  void ParseFunc();
  void ParseReceiver(TypeId& type);
  void ParseTypeParams(DeclId owner);
  bool TypeParamsAhead() const;  // at the [ behind the name in a type declaration
  bool NamedParams(uint32_t at) const;  // at the ( of parameters or results
  void ParseParams(DeclId owner, bool results, std::vector<TypeId>* types);
  TypeId ParseResult(DeclId owner);
  // Parameters and results behind func / a name. Without an owner the types only.
  void ParseSignature(DeclId owner);
  void EndFunc(DeclId fn, DeclId first);  // fills in `visible` of the parameters
  uint32_t InitEnd() const;               // the end of the expression at i_, without parsing it
  TypeId ParseType();
  TypeId ParseTypeName();
  TypeId ParseArrayType();
  TypeId ParseFuncType();
  TypeId ParseObjectType();
  TypeId ParseUnion();
  void ParseStructBody(DeclId owner);
  void ParseInterfaceBody(DeclId owner);
  static bool StartsType(uint8_t k) {
    return k == T_Ident || k == T_Star || k == T_LBracket || k == T_LParen || k == T_Arrow || k == K_func || k == K_struct ||
           k == K_interface || k == K_map || k == K_chan;
  }
  bool AtDecl() const { return (Kind() == K_func || Kind() == K_type || Kind() == K_var || Kind() == K_const || Kind() == K_import); }

  // ---- body.cpp: scopes
  struct Bound {
    Atom name;
    DeclId decl;
    uint32_t prev;  // what the name was bound to before
  };
  struct Scope {
    size_t base, outer;
  };
  Scope Open() {
    Scope s{bound_.size(), scope_};
    scope_ = bound_.size();
    return s;
  }
  void Close(const Scope& s, uint32_t end);
  void Bind(DeclId d, uint32_t from);  // visible from there on, to the end of the scope
  DeclId Find(Atom a) const { return a < now_.size() && now_[a] ? bound_[now_[a] - 1].decl : kNone; }
  bool Here(Atom a) const { return a < now_.size() && now_[a] > scope_; }  // declared in the innermost scope

  // ---- statements
  void ParseFuncBody(DeclId fn);  // the { } at i_, with the parameters in scope
  void ParseBlock();              // { } with a scope of its own
  void ParseStatements();         // up to } case default or the end
  void ParseStatement();
  void ParseIf();
  void ParseFor();
  void ParseSwitch();
  void ParseSelect();
  bool DefineAhead() const;       // a, b :=
  // `binding`: gets the variable of "x := v.(type)". The result: the expression when it is nothing but one.
  ExprId ParseSimple(bool range = false, DeclId* binding = nullptr);
  void ParseDefine(bool range, DeclId* binding);
  ExprId Of(ExprKind k, ExprId a);  // Key / Element
  ExprId TupleOf(const std::vector<ExprId>& e);
  ExprId Component(ExprId tuple, uint32_t index);
  std::vector<ExprId> ParseExprs();

  // ---- expressions
  ExprId New(ExprKind k, uint32_t start);
  ExprId End(ExprId e) {
    E(e).span = Between(E(e).span.pos, PrevEnd());
    return e;
  }
  ExprId Name(uint32_t tok);
  ExprId ParseExpr(int minPrec = 1);
  ExprId ParseUnary();
  ExprId ParseOperand();
  ExprId ParsePostfix(ExprId e, uint32_t start);
  ExprId ParseTypeExpr();
  ExprId ParseLambda();
  ExprId ParseLiteral(TypeId type, uint32_t start);  // { ... }
  ExprId ParseElement();
  bool LiteralAhead() const;  // at a name: T{, p.T{, T[A]{
  List ParseArgs(uint8_t close);
  Atom OpAtom(uint8_t kind, const Token& t) {
    Atom& a = ops_[kind];
    return a ? a : a = in_.Str(Text(t));
  }

  std::string_view text_;
  Unit& u_;
  const bool bodies_;
  const std::atomic<bool>* cancel_;
  bool cancelled_ = false;
  Interner in_;
  Lexed lexed_;
  std::vector<Token>& toks_ = lexed_.toks;
  uint32_t i_ = 0, n_ = 0, limit_ = 0;
  uint32_t errAt_ = kNone;
  bool inside_ = false;  // inside Within
  bool noLit_ = false;   // in the header of a statement: the { behind a name begins its block
  int depth_ = 0;
  Atom ops_[T_Count] = {}, index_[2] = {};

  std::vector<uint32_t> scratch_;
  DeclId package_ = kNone, parent_ = kNone;
  std::unordered_map<Atom, DeclId> types_, implied_;  // what methods are put into, by name

  std::vector<Bound> bound_;
  std::vector<uint32_t> now_;  // by atom: index into bound_ + 1 of what it means here, 0: nothing local
  size_t scope_ = 0;
  std::vector<DeclId> labels_;
};

}  // namespace lang::go
