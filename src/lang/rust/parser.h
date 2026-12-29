// The Rust parser: recursive descent over the token array (see rust.cpp for how things are mapped to the model).
#pragma once
#include "../frontend.h"
#include "flags.h"
#include "lexer.h"

namespace lang::rust {

enum class Tri : uint8_t { No, Maybe, Yes };

// Reads what stands in cfg( ), from `i` up to `end`. feature: what is known of a feature, or of a
// name that is set from outside ("cfg name"); none given: Maybe.
Tri EvalCfg(std::string_view text, const std::vector<Token>& toks, uint32_t& i, uint32_t end, const std::function<Tri(std::string_view)>* feature);

#ifdef GL_RUST_STATS
inline thread_local uint32_t g_err[8], g_nerr;
#endif

class Parser {
 public:
  Parser(std::string_view text, const ParseOptions& opt, Unit& u);
  ~Parser();
  bool Run();

 private:
  enum class In : uint8_t { Mod, Trait, Impl, TraitImpl, Extern, Block };
  struct Attrs {
    uint32_t start = kNone;  // position of the first token
    Span doc;
    Tri cfg = Tri::Yes;
    bool macroExport = false, macroUse = false, procMacro = false, pin = false;
    Atom path = 0;
    std::vector<TypeId> derives;
  };
  struct Vis {
    uint32_t flags = F_Private;
    bool restricted = false;
  };
  struct Bounds {
    std::vector<std::pair<DeclId, std::vector<TypeId>>> params;
    std::vector<TypeId> others;  // where-clauses about something that is not a parameter
  };

  // ---- tokens
  const Token& Tok(uint32_t k) const { return toks_[std::min(k, end_)]; }
  uint8_t Kind(uint32_t k) const { return k < limit_ ? toks_[k].kind : (uint8_t)T_End; }
  bool Is(uint8_t k) const { return Kind(i_) == k; }
  bool IsAt(uint32_t i, uint8_t k) const { return Kind(i) == k; }
  bool Kw(uint8_t kw) const { return i_ < limit_ && toks_[i_].kw == kw && toks_[i_].kind == T_Ident; }
  bool KwAt(uint32_t i, uint8_t kw) const { return i < limit_ && toks_[i].kw == kw && toks_[i].kind == T_Ident; }
  bool NameAt(uint32_t i) const { return i < limit_ && toks_[i].kind == T_Ident && (!toks_[i].kw || toks_[i].kw > K_LastReserved) && toks_[i].kw != K__; }
  bool Accept(uint8_t k) { return Is(k) ? (i_++, true) : false; }
  bool AcceptKw(uint8_t kw) { return Kw(kw) ? (i_++, true) : false; }
  bool Expect(uint8_t k) {
    if (Accept(k)) return true;
    Error();
    return false;
  }
  bool Joint(uint32_t i) const { return i < limit_ && toks_[i].flags & TF_Joint; }
  uint32_t Behind(uint32_t i) const {  // the token behind the bracket group at i
    // (Plain comparisons: with std::min(limit_, std::max(..)) inlined into ConstArg, MSVC 14.52 /GL read a stack slot
    // it never wrote.)
    const uint32_t c = toks_[i].aux + (toks_[i].flags & TF_Unmatched ? 0u : 1u);
    const uint32_t z = c > i + 1 ? c : i + 1;
    return z < limit_ ? z : limit_;
  }
  uint32_t Close(uint32_t i) const {  // its closing token
    const uint32_t c = toks_[i].aux;
    const uint32_t z = c > i + 1 ? c : i + 1;
    return z < limit_ ? z : limit_;
  }
  Span GroupSpan(uint32_t i) const { return {toks_[i].pos, toks_[Behind(i) - 1].end() - toks_[i].pos}; }
  static bool Opens(uint8_t k) { return k == T_LBrace || k == T_LParen || k == T_LBracket; }
  static bool Closes(uint8_t k) { return k == T_RBrace || k == T_RParen || k == T_RBracket; }
  uint32_t Pos() const { return Tok(i_).pos; }
  uint32_t PrevEnd() const { return i_ ? toks_[i_ - 1].end() : 0; }
  Span SpanOf(const Token& t) const { return {t.pos, t.len}; }
  std::string_view Text(const Token& t) const { return text_.substr(t.pos, t.len); }
  Atom NameOf(const Token& t) { return t.aux && t.kind == T_Ident ? t.aux : in_.Str(Text(t)); }
  void Error() {
    if (lastError_ == i_) return;
#ifdef GL_RUST_STATS
    if (g_nerr < 8) g_err[g_nerr++] = toks_[std::min(i_, end_)].pos;
#endif
    u_.errors++, lastError_ = i_;
  }
  void SkipOne() {
    Error();
    if (i_ < limit_) i_ = Opens(toks_[i_].kind) ? Behind(i_) : i_ + 1;
  }
  // The next of these at this level, from i_ on; limit_ when there is none.
  uint32_t Find(uint8_t a, uint8_t b = T_End, uint8_t c = T_End) const;
  bool Stop() {
    if (cancel_ && !(++tick_ & 0xFF) && *cancel_) cancelled_ = true, i_ = limit_;
    return cancelled_;
  }

  // ---- making things
  DeclId NewDecl(DeclKind k, uint32_t flags, Atom name, Span nameSpan, uint32_t start);
  Decl& D(DeclId d) { return u_.decls[d]; }
  void EndDecl(DeclId d) { D(d).span.len = std::max(PrevEnd(), D(d).span.pos) - D(d).span.pos; }
  TypeId NewType(TypeKind k, uint32_t start, Atom name = 0, Span nameSpan = {});
  Type& Ty(TypeId t) { return u_.types[t]; }
  TypeId EndType(TypeId t) {
    Ty(t).span.len = std::max(PrevEnd(), Ty(t).span.pos) - Ty(t).span.pos;
    return t;
  }
  ExprId NewExpr(ExprKind k, uint32_t start);
  Expr& E(ExprId e) { return u_.exprs[e]; }
  ExprId EndExpr(ExprId e) {
    E(e).span.len = std::max(PrevEnd(), E(e).span.pos) - E(e).span.pos;
    return e;
  }
  void AddRef(RefKind k, Span s, uint32_t id) {
    if (bodies_ && s.len) u_.refs.push_back({s, k, id});
  }
  List AddList(const std::vector<uint32_t>& v) {
    const List l{(uint32_t)u_.lists.size(), (uint32_t)v.size()};
    u_.lists.insert(u_.lists.end(), v.begin(), v.end());
    return l;
  }
  List TakeList(size_t mark) {
    const List l{(uint32_t)u_.lists.size(), (uint32_t)(scratch_.size() - mark)};
    u_.lists.insert(u_.lists.end(), scratch_.begin() + mark, scratch_.end());
    scratch_.resize(mark);
    return l;
  }
  Span DocAt(uint32_t tok) const;

  // ---- items (rust.cpp)
  void ParseItems(uint32_t end, In in);
  bool ParseItem(In in);
  void ParseAttrs(Attrs& a);
  void ReadAttr(Attrs& a, uint32_t i, uint32_t end);
  void InnerAttrs();
  Vis ParseVis();
  void Finish(DeclId d, const Attrs& a, const Vis& v, In in);
  void ParseUse(const Attrs& a, const Vis& v, uint32_t start);
  void UseTree(const Attrs& a, const Vis& v, uint32_t start, TypeId prefix, uint32_t prefixTok);
  void AddImport(const Attrs& a, const Vis& v, Import m);
  void ParseExternCrate(const Attrs& a, const Vis& v, uint32_t start);
  void ParseMod(const Attrs& a, const Vis& v, uint32_t start, In in);
  void ParseFn(const Attrs& a, const Vis& v, uint32_t start, In in, uint32_t flags);
  void ParseParams(DeclId fn, uint32_t end, std::vector<DeclId>& patterns);
  void ParseStruct(const Attrs& a, const Vis& v, uint32_t start, In in);
  void ParseFields(DeclId owner, uint32_t open);
  void ParseEnum(const Attrs& a, const Vis& v, uint32_t start, In in);
  void ParseTrait(const Attrs& a, const Vis& v, uint32_t start, In in);
  void ParseImpl(const Attrs& a, uint32_t start, In in);
  void ParseTypeAlias(const Attrs& a, const Vis& v, uint32_t start, In in);
  void ParseConst(const Attrs& a, const Vis& v, uint32_t start, In in);
  void ParseMacroRules(const Attrs& a, const Vis& v, uint32_t start, In in);
  void ItemMacro(const Attrs& a, In in);
  bool CfgIf(uint32_t bang, In in, bool items);
  bool Statics(uint32_t bang, In in);
  bool Wrapped(In in);  // name! { items }
  uint32_t Called(uint32_t start, uint32_t bang, uint32_t end);
  void Include(const Attrs& a, uint32_t start, uint32_t tok);
  void ParseGenerics(DeclId owner, Bounds& b);
  void ParseWhere(Bounds& b);
  void EndBounds(DeclId owner, Bounds& b, std::vector<TypeId> first = {});
  void Initializer(DeclId d, bool whole = false);  // = expr, up to the ; or , or (whole) to limit_
  bool ItemAhead() const;      // the statement at i_ is an item

  // ---- types (types.cpp)
  TypeId ParseType(bool plus = true);
  TypeId ParsePath(bool plain = false);  // plain: a (..) behind it is not its arguments
  void PathArgs(TypeId t);
  void Args(std::vector<uint32_t>& out);
  void ParseBounds(std::vector<TypeId>& out);
  TypeId ParseBound();
  void Lifetime();
  TypeId NameType(uint32_t tok, TypeId left, uint32_t start);
  void ConstArg(std::vector<uint32_t>& out);
  void Generic();  // for<'a>
  std::string_view Short(uint32_t from, uint32_t to) const;

  // ---- expressions (exprs.cpp), only with bodies
  enum : uint32_t { NoStruct = 1, Stmt = 2, NoLet = 4, NoMacro = 8 };
  ExprId ParseExpr(uint32_t flags = 0) { return Binary(0, flags); }
  ExprId Binary(int min, uint32_t flags);
  ExprId Unary(uint32_t flags);
  ExprId Postfix(ExprId e, uint32_t flags);
  ExprId Primary(uint32_t flags);
  ExprId PathExpr(uint32_t flags);
  ExprId StructLit(ExprId path, uint32_t start);
  TypeId TypeOfPath(ExprId path);
  ExprId MacroCall(ExprId path, uint32_t start);
  bool MacroArgs(uint32_t open, std::string_view name, std::vector<uint32_t>& args);
  struct Sizes {
    size_t exprs, decls, types, refs, lists, imports, bound, returns, breaks;
    uint32_t errors, last;
  };
  Sizes Now() const;
  void Back(const Sizes& s);  // forgets what was read since
  void Loose(uint32_t from, uint32_t to);
  void FormatNames(const Token& t, std::vector<uint32_t>& args);
  ExprId Closure(uint32_t flags);
  ExprId Block(ExprKind = ExprKind::Unary);
  ExprId BlockWithLabel(uint32_t label, uint32_t flags);
  ExprId If();
  ExprId Match();
  ExprId Group(uint32_t flags);
  ExprId ArrayLit();
  void CallArgs(uint32_t open, ExprId call);
  ExprId MakeName(uint32_t tok);
  ExprId MakeMember(ExprId a, uint32_t tok, Op op);
  ExprId Value(ExprKind k, ExprId a, Op op, uint32_t start);
  void LetStatement(uint32_t from);  // from: where its attributes start
  void Pattern(ExprId value, bool alternatives = true);
  void PatternOne(ExprId value);
  void Bind(uint32_t tok, ExprId value, uint8_t by);
  ExprId Part(ExprId of, std::string_view name);
  ExprId Region(uint32_t end);  // the expression from i_ to end; all of it is passed over
  void EndVisible(size_t mark, uint32_t end);
  void FnBody(DeclId fn, uint32_t open, const std::vector<DeclId>& patterns);
  struct Deeper {
    int &d, n;
    explicit Deeper(int& x, int by = 1) : d(x), n(by) { d += n; }
    ~Deeper() { d -= n; }
  };
  static constexpr int kDeep = 300;
  bool Never(ExprId e) const;
  bool Starts(uint32_t flags) const;  // an expression can start at i_
  std::vector<ExprId> breaks_;   // the values of the breaks of the loop being read
  void StartVisible(size_t mark, uint32_t pos);

  std::string_view text_;
  Unit& u_;
  bool bodies_;
  const std::atomic<bool>* cancel_;
  Lexed lexed_;
  Interner in_;
  const Token* toks_ = nullptr;
  uint32_t i_ = 0, limit_ = 0, end_ = 0;
  uint32_t lastError_ = kNone, tick_ = 0;
  int depth_ = 0;
  bool cancelled_ = false;
  DeclId parent_ = kNone;   // of items
  DeclId fn_ = kNone;       // the function or closure around: of locals
  Span blockSpan_;          // items in a block: where they can be used
  bool local_ = false;      // in a function
  uint32_t keyed_ = 0;      // F_Keyed: in thread_local!
  bool statics_ = false;    // in thread_local! or lazy_static!
  Tri region_ = Tri::Yes;   // of cfg_if!
  std::vector<uint32_t> scratch_;
  std::vector<DeclId> bound_;    // locals whose scope is still open
  std::vector<Atom> names_;      // bound by the present pattern (A(x) | B(x))
  bool let_ = false;  // the pattern is a name by itself: let N = 1;
  bool alternative_ = false;
  std::vector<ExprId> returns_;  // of the function being read
  bool never_ = false;           // the statement just read does not come back
};

}  // namespace lang::rust
