// The Python parser (see python.cpp for how it decides things and what its Units look like). One Parser parses one text
// once; the tokenizer is a part of it (lexer.cpp), as strings hold code too (f-strings, annotations in quotes).
#pragma once
#include "../frontend.h"

namespace lang::py {

enum class Tk : uint8_t {
  End, Newline, Indent, Dedent, Name, Num, Str, Bad,
  LPar, RPar, LBra, RBra, LCur, RCur, Comma, Colon, Dot, Semi, Set, Arrow, Walrus, Dots, Bang, Aug,
  At, Plus, Minus, Star, DStar, Slash, DSlash, Percent, Shl, Shr, Amp, Pipe, Caret, Tilde, Lt, Gt, Le, Ge, EqEq, Ne,
  False, None, True, And, As, Assert, Async, Await, Break, Class, Continue, Def, Del, Elif, Else, Except, Finally, For,
  From, Global, If, Import, In, Is, Lambda, Nonlocal, Not, Or, Pass, Raise, Return, Try, While, With, Yield,
};

enum StrFlag : uint8_t { kRaw = 1, kFormat = 2, kBytes = 4, kTriple = 8, kUnicode = 16, kOpen = 32 };  // kOpen: not closed

struct Tok {
  Tk k = Tk::End;
  uint8_t str = 0;     // Str: StrFlag
  uint8_t quote = 0;   // Str: length of prefix
  uint32_t pos = 0, end = 0;
  Atom a = 0;          // Name
  Span span() const { return {pos, end - pos}; }
};

class Parser {
 public:
  Parser(std::string_view text, const ParseOptions& opt, Unit& unit);
  bool Run();  // false: cancelled

 private:
  // ---- the tokenizer
  struct Lex {  // what a look ahead or a part of a string puts back
    uint32_t p, n, prevEnd;
    int depth, dedents;
    bool bol, open, sub;
    Tok t;
  };
  Lex Save() const { return {p, n, prevEnd, depth, dedents, bol, open, sub, t}; }
  void Restore(const Lex& x) {
    p = x.p, n = stopped ? 0 : x.n, prevEnd = x.prevEnd, depth = x.depth, dedents = x.dedents, bol = x.bol, open = x.open, sub = x.sub, t = x.t;
    if (stopped) t.k = Tk::End;
  }
  char At(uint32_t i) const { return i < n ? s[i] : 0; }
  void Next();
  bool LineStart();              // at the start of a logical line: indentation; true when a token came of it
  void Str(uint32_t start);      // p is at the quote
  uint32_t PlainEnd(uint32_t q, char quote, bool triple, bool& closed) const;
  uint32_t FormatEnd(uint32_t q, char quote, bool triple, bool raw, int level);  // behind the closing quote; 0: none
  uint32_t HoleEnd(uint32_t q, bool triple, int level);
  uint32_t Failed(uint32_t at) { return failed_ = std::max(failed_, at), 0; }
  void Number();
  bool Is(Tk k) const { return t.k == k; }
  bool Eat(Tk k) {
    if (t.k != k) return false;
    Next();
    return true;
  }
  bool IsWord(const char* w) const { return t.k == Tk::Name && std::string_view(s + t.pos, t.end - t.pos) == w; }
  bool LineEnd() const { return t.k <= Tk::Dedent; }  // of a statement, or of the text
  bool NamedArgNext() const;  // "=" follows

  // ---- the unit
  struct AtomInfo {
    uint32_t hash;
    bool ident = false;
  };
  Atom Intern(std::string_view v);
  Atom Word(const char* w) { return Intern(w); }
  std::string_view TextOf(Span x) const { return {s + x.pos, x.len}; }
  DeclId NewDecl(DeclKind k, uint32_t flags, uint32_t pos, DeclId parent);
  TypeId NewType(TypeKind k, uint32_t pos);
  ExprId NewExpr(ExprKind k, uint32_t pos);
  Decl& D(DeclId d) { return d == kNone ? noDecl_ : u.decls[d]; }
  Expr& E(ExprId e) { return u.exprs[e]; }
  Type& T(TypeId i) { return i ? u.types[i] : noType_; }
  ExprId EndE(ExprId e) {
    if (prevEnd > E(e).span.pos) E(e).span.len = prevEnd - E(e).span.pos;
    return e;
  }
  TypeId EndT(TypeId i) {
    if (prevEnd > T(i).span.pos) T(i).span.len = prevEnd - T(i).span.pos;
    return i;
  }
  void AddRef(Span x, RefKind k, uint32_t id) {
    if (bodies && x.len) u.refs.push_back({x, k, id});
  }
  List Take(size_t mark);         // tmp from `mark` on, as a list of types / declarations / what is kept
  List TakeE(size_t mark);        // ... of expressions
  uint32_t EL(List l, uint32_t i) const { return (bodies ? u.lists : elists_)[l.first + i]; }
  void SetName(DeclId d, Atom a, Span at);
  void Error() { u.errors++; }
  bool Deep() const;
  void SkipDeep();
  void Finish();

  // ---- scopes
  enum class In : uint8_t { Module, Class, Function, Comp };
  struct Scope {
    In kind = In::Module;
    bool hidden = false;        // a stub leaves out what is declared here
    DeclId decl = kNone;
    uint32_t serial = 0;
    Atom self = 0;              // the name of a method's first parameter
    DeclId cls = kNone;         // ... and its class
    uint32_t clsSerial = 0;     // 0: none
    size_t names = 0;           // start in outer_
    size_t locals = 0;          // start in locals_
    bool generator = false;
    Scope* up = nullptr;
  };
  struct Outer {
    Atom a;
    bool global;
  };
  struct Pending {  // a module variable that is only assigned under "global"
    Atom a;
    Span name, span;
    ExprId init;
    TypeId type;
  };
  Scope* FnScope() const {  // names bound by := in a comprehension belong outside
    Scope* c = sc;
    while (c->kind == In::Comp) c = c->up;
    return c;
  }
  struct Slot {
    uint64_t key = 0;
    DeclId d = 0;
  };
  Slot* Find(uint32_t serial, Atom a);  // the slot: key 0 when free
  DeclId Known(uint32_t serial, Atom a);
  void Know(uint32_t serial, Atom a, DeclId d);

  void Bind(ExprId target, ExprId value, uint32_t from, uint32_t to, TypeId type = 0);
  void BindName(ExprId target, ExprId value, uint32_t from, uint32_t to, TypeId type);
  void BindSelf(ExprId target, ExprId value, uint32_t from, uint32_t to, TypeId type);
  void BindAt(Atom a, Span name, ExprId expr, ExprId value, uint32_t from, uint32_t to, TypeId type);
  ExprId Item(ExprId v, const string& index);  // v[index], not written
  ExprId Made(ExprKind k, ExprId a);           // not written
  ExprId CallOf(ExprId a, const char* method);  // a() / a.method(), not written
  void CloseLocals(Scope& f, Span body);
  void Rebound(ExprId target, ExprId value);
  int Static(ExprId cond, int depth = 0);      // 1 / -1: a condition on the version or platform that holds / does not; 0: other

  // ---- statements
  void Statement();
  void SimpleLine();
  void Simple();
  void ExprStatement();
  Span Suite();                      // from ':' on; the span of the statements
  void Block();
  ExprId Guard(const char* name, ExprId cond, Lit truth, uint32_t from);
  void EndGuard(ExprId g);
  void Rest(ExprId cond, Lit truth);  // the condition holds for the rest of the block
  void CloseRests(size_t mark);
  void If();
  void While();
  void For(bool async = false);
  void Try();
  void With(bool async);
  void WithItem(uint32_t from, ExprId value, bool async);
  bool withParen_ = false, withAsync_ = false;
  bool MatchAhead();
  void Match();
  ExprId Pattern(ExprId subject);
  ExprId Pattern1(ExprId subject);
  void Decorated();
  struct Deco {
    uint32_t start = kNone;
    uint32_t flags = 0;
    bool property = false, isStatic = false, dataclass = false, other = false;
    size_t first = 0;  // in tmp
  };
  void Attach(const Deco& d, DeclId to);
  void Function(const Deco& d, uint32_t start, bool async);
  void Params(DeclId fn, Tk close, Scope& f);
  void TypeParams(DeclId d);
  void Class(const Deco& d, uint32_t start);
  lang::Import* NewImport(ImportKind k, uint32_t start, Atom module, Span at);
  void Import();
  void From();
  void All(ExprId value, bool add);
  bool TypeAliasNext();
  void TypeAlias();
  void SkipLine();
  void Reset();

  // ---- expressions
  ExprId Name1();                    // the Name token
  ExprId Expr1(ExprKind k, uint32_t pos, ExprId a, ExprId b = 0, Op op = Op::None, Atom name = 0);
  ExprId Tests();                    // a, *b, c
  ExprId Targets();                  // behind "for"
  ExprId StarTest();
  ExprId NamedTest();
  ExprId Test();
  ExprId Binary(int prec);
  ExprId Unary();
  ExprId Postfix();
  ExprId Atom1();
  ExprId Paren();
  ExprId ListOrComp();
  ExprId Braces();
  ExprId Lambda();
  ExprId YieldExpr();
  ExprId Strings();
  void Holes(uint32_t b, uint32_t e, uint8_t flags, bool spec);
  uint32_t Hole(uint32_t q, uint32_t e, uint8_t flags);
  void Args(Tk close);               // onto tmp
  void Subscripts();
  bool CompNext() const { return t.k == Tk::For || t.k == Tk::Async; }
  ExprId Comp(uint32_t start, const char* kind, size_t mark);  // the elements are in tmp from mark
  bool More(Tk close);
  uint32_t moreAt_ = kNone;
  bool Starts() const;               // the token can start an expression

  // ---- types
  TypeId Annotation();
  TypeId Union();
  TypeId Type1();
  TypeId Quoted();
  bool literal_ = false;             // inside Literal[..]: strings are strings

  // ----
  const char* s;
  uint32_t n, p = 0, prevEnd = 0;
  int depth = 0, dedents = 0;
  bool bol = true, open = false, sub = false, stopped = false;
  Tok t;
  std::vector<uint32_t> indents_{0};
  uint32_t ticks_ = 0;
  uint64_t waste_ = 0;     // read over in vain, looking for the ends of f-strings
  uint32_t failed_ = 0;
  Unit& u;
  const std::atomic<bool>* cancel;
  const bool bodies;
  bool stubFile = false;
  std::vector<AtomInfo> info_;
  std::vector<Atom> slots_;
  std::vector<Slot> bound_;
  size_t boundCount_ = 0;
  uint32_t serial_ = 0;
  Scope* sc = nullptr;
  std::vector<Outer> outer_;
  std::vector<DeclId> locals_;
  std::vector<Pending> pending_;
  std::vector<uint32_t> tmp, elists_, rests_, rets_, yields_;
  int dead_ = 0;                     // inside of what a Static condition leaves out
  bool left_ = false;                // the statement just read never goes on behind itself
  size_t keepTypes_ = 1, keepLists_ = 0;
  DeclId docFor_ = kNone;            // a variable just assigned: a string behind it describes it
  Span doc_;                         // the last statement that was only a string
  Atom first_ = 0;                   // the first parameter of the function just read
  const char* stackTop = nullptr;
  Decl noDecl_;
  Type noType_;
};

}  // namespace lang::py
