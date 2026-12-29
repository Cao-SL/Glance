// Python: expressions, the inside of f-strings, annotations (see parser.h).
#include "parser.h"

namespace lang::py {
namespace {
constexpr int kOr = 1, kAnd = 2, kNot = 3, kCompare = 4, kBitOr = 5, kUnary = 11;

int Level(Tk k) {
  switch (k) {
    case Tk::Or: return kOr;
    case Tk::And: return kAnd;
    case Tk::Not: case Tk::In: case Tk::Is: case Tk::Lt: case Tk::Gt: case Tk::Le: case Tk::Ge: case Tk::EqEq: case Tk::Ne: return kCompare;
    case Tk::Pipe: return kBitOr;
    case Tk::Caret: return 6;
    case Tk::Amp: return 7;
    case Tk::Shl: case Tk::Shr: return 8;
    case Tk::Plus: case Tk::Minus: return 9;
    case Tk::Star: case Tk::Slash: case Tk::DSlash: case Tk::Percent: case Tk::At: return 10;
    default: return 0;
  }
}
}  // namespace

bool Parser::Starts() const {
  switch (t.k) {
    case Tk::Name: case Tk::Num: case Tk::Str: case Tk::LPar: case Tk::LBra: case Tk::LCur: case Tk::Dots: case Tk::None: case Tk::True:
    case Tk::False: case Tk::Not: case Tk::Minus: case Tk::Plus: case Tk::Tilde: case Tk::Lambda: case Tk::Await: case Tk::Star:
    case Tk::DStar: case Tk::Yield: return true;
    default: return false;
  }
}

// Behind an element of a bracket: is there another one?
bool Parser::More(Tk close) {
  if (Eat(Tk::Comma)) return !Is(close) && !LineEnd();
  if (Is(close) || LineEnd()) return false;
  Error();
  while (!LineEnd() && !Is(close) && !Is(Tk::Comma) && !Starts()) {
    if (Is(Tk::RPar) || Is(Tk::RBra) || Is(Tk::RCur)) return false;
    Next();
  }
  if (Eat(Tk::Comma)) return !Is(close) && !LineEnd();
  if (!Starts()) return false;
  if (moreAt_ == t.pos) Next();  // the caller could not do anything with it
  moreAt_ = t.pos;
  return !Is(close) && !LineEnd();
}

ExprId Parser::Name1() {
  const Tok k = t;
  Next();
  const ExprId e = NewExpr(ExprKind::Name, k.pos);
  Expr& x = E(e);
  x.name = k.a, x.span = x.nameSpan = k.span();
  AddRef(k.span(), RefKind::Expr, e);
  return e;
}

// ---------------------------------------------------------------- lists and levels
ExprId Parser::Tests() {
  const uint32_t start = t.pos;
  if (Is(Tk::Yield)) return YieldExpr();
  ExprId e = StarTest();
  if (!Is(Tk::Comma)) return e;
  const size_t mark = tmp.size();
  tmp.push_back(e);
  while (Eat(Tk::Comma)) {
    if (!Starts()) break;
    tmp.push_back(StarTest());
  }
  e = NewExpr(ExprKind::Tuple, start);
  const List l = TakeE(mark);
  E(e).args = l;
  return EndE(e);
}

ExprId Parser::Targets() {
  const uint32_t start = t.pos;
  auto one = [&]() -> ExprId {
    const uint32_t at = t.pos;
    if (!Eat(Tk::Star)) return Binary(kBitOr);
    const ExprId a = Binary(kBitOr);
    return Expr1(ExprKind::Spread, at, a);
  };
  ExprId e = one();
  if (!Is(Tk::Comma)) return e;
  const size_t mark = tmp.size();
  tmp.push_back(e);
  while (Eat(Tk::Comma)) {
    if (!Starts()) break;
    tmp.push_back(one());
  }
  e = NewExpr(ExprKind::Tuple, start);
  const List l = TakeE(mark);
  E(e).args = l;
  return EndE(e);
}

ExprId Parser::StarTest() {
  const uint32_t at = t.pos;
  if (Is(Tk::Star) || Is(Tk::DStar)) {
    const Op op = Is(Tk::DStar) ? Op::Other : Op::None;
    Next();
    const ExprId a = Test();
    return Expr1(ExprKind::Spread, at, a, 0, op);
  }
  return NamedTest();
}

ExprId Parser::NamedTest() {
  const uint32_t at = t.pos;
  const ExprId e = Test();
  if (!Is(Tk::Walrus)) return e;
  Next();
  const ExprId v = Test();
  const ExprId as = Expr1(ExprKind::Assign, at, e, v);
  if (e && E(e).kind == ExprKind::Name) {
    Scope* was = sc;
    sc = FnScope();
    BindName(e, v, at, prevEnd, 0);
    sc = was;
  } else {
    Error();
  }
  return as;
}

ExprId Parser::Test() {
  if (Is(Tk::Lambda)) return Lambda();
  const uint32_t at = t.pos;
  const ExprId a = Binary(kOr);
  if (!Is(Tk::If)) return a;
  Next();
  const ExprId c = Binary(kOr);
  ExprId b = 0;
  if (Eat(Tk::Else)) b = Test();
  else Error();
  const ExprId e = NewExpr(ExprKind::Cond, at);
  E(e).a = c, E(e).b = a, E(e).c = b;
  return EndE(e);
}

ExprId Parser::Binary(int prec) {
  if (Deep()) return SkipDeep(), 0;
  const uint32_t start = t.pos;
  ExprId a;
  if (Is(Tk::Not)) {
    if (prec > kNot) Error();
    Next();
    const ExprId x = Binary(kNot);
    a = Expr1(ExprKind::Unary, start, x, 0, Op::Not);
  } else {
    a = Unary();
  }
  for (;;) {
    const Tk k = t.k;
    const int level = Level(k);
    if (!level || level < prec) return a;
    uint32_t end = t.end;
    const uint32_t at = t.pos;
    Next();
    Op op = level == kCompare ? Op::Compare : level <= kAnd ? Op::Logical : Op::Arith;
    bool isNot = false;
    if (k == Tk::Not) {
      if (Is(Tk::In)) end = t.end, Next();
      else Error();
    } else if (k == Tk::Is && Is(Tk::Not)) {
      end = t.end, Next(), isNot = true;
    }
    const ExprId b = Binary(level + 1);
    const Atom name = !bodies ? 0 : k == Tk::Not ? Intern("not in") : isNot ? Intern("is not") : Intern({s + at, end - at});
    a = Expr1(ExprKind::Binary, start, a, b, op, name);
  }
}

ExprId Parser::Unary() {
  const uint32_t start = t.pos;
  if (Is(Tk::Minus) || Is(Tk::Plus) || Is(Tk::Tilde)) {
    if (Deep()) return SkipDeep(), 0;
    Next();
    const ExprId a = Unary();
    return Expr1(ExprKind::Unary, start, a, 0, Op::Arith);
  }
  ExprId a;
  if (Is(Tk::Await)) {
    Next();
    a = Postfix();
    a = Expr1(ExprKind::Await, start, a);
  } else {
    a = Postfix();
  }
  if (!Is(Tk::DStar)) return a;
  if (Deep()) return SkipDeep(), a;
  Next();
  const ExprId b = Unary();
  return Expr1(ExprKind::Binary, start, a, b, Op::Arith, bodies ? Intern("**") : 0);
}

ExprId Parser::Postfix() {
  const uint32_t start = t.pos;
  ExprId a = Atom1();
  if (!a) return 0;
  for (;;) {
    if (Is(Tk::Dot)) {
      const uint32_t dot = t.end;
      Next();
      const ExprId e = NewExpr(ExprKind::Member, start);
      E(e).a = a, E(e).nameSpan = {dot, 0};
      if (Is(Tk::Name) || (t.k >= Tk::False && t.pos == dot)) {
        if (!Is(Tk::Name)) Error(), t.a = Intern({s + t.pos, t.end - t.pos});
        E(e).name = t.a, E(e).nameSpan = t.span();
        AddRef(t.span(), RefKind::Expr, e);
        Next();
      } else {
        Error();
      }
      a = EndE(e);
    } else if (Is(Tk::LPar)) {
      Next();
      const size_t mark = tmp.size();
      Args(Tk::RPar);
      const ExprId e = NewExpr(ExprKind::Call, start);
      const List l = TakeE(mark);
      E(e).a = a, E(e).args = l;
      if (!Eat(Tk::RPar)) Error();
      a = EndE(e);
    } else if (Is(Tk::LBra)) {
      Next();
      const size_t mark = tmp.size();
      Subscripts();
      const ExprId e = NewExpr(ExprKind::Index, start);
      const List l = TakeE(mark);
      E(e).a = a, E(e).args = l;
      if (!Eat(Tk::RBra)) Error();
      a = EndE(e);
    } else {
      return a;
    }
  }
}

void Parser::Args(Tk close) {
  if (Is(close) || LineEnd()) return;
  do {
    const uint32_t at = t.pos;
    if (Is(Tk::Name) && NamedArgNext()) {
      const Tok k = t;
      Next(), Next();
      const ExprId v = Test();
      const ExprId e = Expr1(ExprKind::NamedArg, at, v, 0, Op::None, k.a);
      E(e).nameSpan = k.span();
      AddRef(k.span(), RefKind::Expr, e);
      tmp.push_back(e);
      continue;
    }
    const ExprId e = StarTest();
    tmp.push_back(e);
    if (CompNext()) {
      const size_t one = tmp.size() - 1;
      const ExprId g = Comp(at, "generator", one);
      tmp.push_back(g);
    }
  } while (More(close));
}

void Parser::Subscripts() {
  if (Is(Tk::RBra)) return Error();
  do {
    const uint32_t at = t.pos;
    ExprId a = Is(Tk::Colon) || Is(Tk::Walrus) ? 0 : StarTest();
    if (Is(Tk::Colon) || Is(Tk::Walrus)) {
      ExprId part[2] = {};
      for (int i = 0; i < 2 && (Is(Tk::Colon) || Is(Tk::Walrus)); i++) {
        Next();
        if (!Is(Tk::Colon) && !Is(Tk::Comma) && !Is(Tk::RBra) && !LineEnd()) part[i] = Test();
      }
      a = Expr1(ExprKind::Binary, at, a, part[0], Op::Range);
      E(a).c = part[1];
    }
    tmp.push_back(a);
  } while (More(Tk::RBra));
}

// ---------------------------------------------------------------- operands
ExprId Parser::Atom1() {
  while (Is(Tk::Bad)) Error(), Next();
  const uint32_t at = t.pos;
  auto literal = [&](Lit l) {
    const ExprId e = NewExpr(ExprKind::Literal, at);
    E(e).lit = l, E(e).span = t.span();
    if (bodies && l != Lit::Null && t.end - t.pos <= 64) {
      const Atom a = Intern({s + t.pos, t.end - t.pos});
      E(e).name = a;
    }
    Next();
    return e;
  };
  switch (t.k) {
    case Tk::Name: return Name1();
    case Tk::Num: return literal(Lit::Number);
    case Tk::Str: return Strings();
    case Tk::None: return literal(Lit::Null);
    case Tk::True: case Tk::False: return literal(Lit::Bool);
    case Tk::Dots: return literal(Lit::Undefined);
    case Tk::LPar: return Deep() ? (SkipDeep(), 0) : Paren();
    case Tk::LBra: return Deep() ? (SkipDeep(), 0) : ListOrComp();
    case Tk::LCur: return Deep() ? (SkipDeep(), 0) : Braces();
    case Tk::Lambda: return Lambda();
    case Tk::Yield: return YieldExpr();
    default: Error(); return 0;
  }
}

ExprId Parser::Paren() {
  const uint32_t start = t.pos;
  const bool with = withParen_;
  withParen_ = false;
  Next();
  const size_t mark = tmp.size();
  bool tuple = Is(Tk::RPar);
  if (!tuple) {
    do {
      const uint32_t at = t.pos;
      const ExprId e = Is(Tk::Yield) ? YieldExpr() : StarTest();
      if (with && Is(Tk::As)) WithItem(at, e, withAsync_);
      tmp.push_back(e);
      if (CompNext() && tmp.size() == mark + 1) {
        const ExprId g = Comp(start, "generator", mark);
        if (!Eat(Tk::RPar)) Error();
        return EndE(g);
      }
      if (Is(Tk::Comma)) tuple = true;
    } while (More(Tk::RPar));
  }
  if (!tuple && tmp.size() == mark + 1) {
    const ExprId e = tmp.back();
    tmp.resize(mark);
    if (!Eat(Tk::RPar)) Error();
    if (e) return e;
  }
  const ExprId e = NewExpr(ExprKind::Tuple, start);
  const List l = TakeE(mark);
  E(e).args = l;
  if (tuple && !Eat(Tk::RPar)) Error();
  return EndE(e);
}

ExprId Parser::ListOrComp() {
  const uint32_t start = t.pos;
  Next();
  const size_t mark = tmp.size();
  if (!Is(Tk::RBra)) {
    do {
      tmp.push_back(StarTest());
      if (CompNext() && tmp.size() == mark + 1) {
        const ExprId g = Comp(start, nullptr, mark);
        if (!Eat(Tk::RBra)) Error();
        return EndE(g);
      }
    } while (More(Tk::RBra));
  }
  const ExprId e = NewExpr(ExprKind::Array, start);
  const List l = TakeE(mark);
  E(e).args = l;
  if (!Eat(Tk::RBra)) Error();
  return EndE(e);
}

ExprId Parser::Braces() {
  const uint32_t start = t.pos;
  Next();
  const size_t mark = tmp.size();
  bool dict = Is(Tk::RCur);
  if (!dict) {
    bool first = true;
    do {
      if (Is(Tk::DStar)) {
        Next();
        const ExprId v = Binary(kBitOr);
        dict = true;
        tmp.push_back(0), tmp.push_back(v);
      } else {
        const ExprId k = StarTest();
        if (Is(Tk::Colon)) {
          Next();
          if (first) dict = true;
          const ExprId v = Test();
          if (dict) tmp.push_back(k);
          tmp.push_back(v);
        } else {
          if (dict) Error(), tmp.push_back(k), tmp.push_back(0);
          else tmp.push_back(k);
        }
      }
      if (CompNext() && first) {
        const ExprId g = Comp(start, dict ? "dict" : "set", mark);
        if (!Eat(Tk::RCur)) Error();
        return EndE(g);
      }
      first = false;
    } while (More(Tk::RCur));
  }
  if (dict && (tmp.size() - mark) & 1) tmp.push_back(0);
  const ExprId e = NewExpr(ExprKind::Array, start);
  const Atom kind = bodies ? Intern(dict ? "dict" : "set") : 1;
  const List l = TakeE(mark);
  E(e).args = l, E(e).name = kind;
  if (!Eat(Tk::RCur)) Error();
  return EndE(e);
}

ExprId Parser::Comp(uint32_t start, const char* kind, size_t mark) {
  const ExprId e = NewExpr(ExprKind::Array, start);
  const Atom name = !kind ? 0 : bodies ? Intern(kind) : 1;
  List l = TakeE(mark);
  E(e).args = l, E(e).name = name;
  Scope c;
  c.kind = In::Comp, c.hidden = sc->hidden || !bodies, c.decl = sc->decl, c.serial = ++serial_, c.names = outer_.size(), c.locals = locals_.size(), c.up = sc;
  const uint32_t from = t.pos;
  while (CompNext()) {
    const bool async = Eat(Tk::Async);
    if (!Eat(Tk::For)) {
      Error();
      break;
    }
    const uint32_t at = t.pos;
    const ExprId target = Targets();
    if (!Eat(Tk::In)) Error();
    const ExprId it = Binary(kOr);
    tmp.push_back(it);
    const ExprId el = Made(ExprKind::Element, it);
    if (el && async) E(el).op = Op::Other;
    sc = &c;
    Bind(target, el, at, prevEnd);
    sc = c.up;
    while (Eat(Tk::If)) {
      const uint32_t w = t.pos;
      ExprId x = Binary(kOr);
      if (Is(Tk::Walrus) && x && E(x).kind == ExprKind::Name) {
        Next();
        const ExprId v = Binary(kOr);
        Scope* was = sc;
        sc = FnScope();
        BindName(x, v, w, prevEnd, 0);
        sc = was;
        x = Expr1(ExprKind::Assign, w, x, v);
      }
      tmp.push_back(x);
    }
  }
  const ExprId f = NewExpr(ExprKind::Other, from);
  const Atom fname = bodies ? Intern("for") : 0;
  l = TakeE(mark);
  E(f).args = l, E(f).name = fname;
  EndE(f);
  E(e).b = f;
  CloseLocals(c, {start, prevEnd > start ? prevEnd - start : 1});
  return EndE(e);
}

ExprId Parser::YieldExpr() {
  const uint32_t start = t.pos;
  Next();
  const bool from = Eat(Tk::From);
  ExprId v = 0;
  if (Starts() && !Is(Tk::Yield)) v = from ? Test() : Tests();
  Scope* f = FnScope();
  f->generator = true;
  if (bodies && f->kind == In::Function) yields_.push_back(from ? Made(ExprKind::Element, v) : v);
  const size_t mark = tmp.size();
  if (v) tmp.push_back(v);
  const ExprId e = NewExpr(ExprKind::Other, start);
  const List l = TakeE(mark);
  const Atom name = bodies ? Intern(from ? "yield from" : "yield") : 0;
  E(e).args = l, E(e).name = name;
  return EndE(e);
}

ExprId Parser::Lambda() {
  if (Deep()) return SkipDeep(), 0;
  const uint32_t start = t.pos;
  Next();
  const DeclId d = !bodies ? kNone : NewDecl(DeclKind::Function, F_Local, start, sc->decl);
  Scope f;
  f.kind = In::Function, f.hidden = sc->hidden || !bodies, f.decl = d, f.serial = ++serial_, f.names = outer_.size(), f.locals = locals_.size(), f.up = sc;
  const Scope* o = FnScope();
  if (o->kind == In::Function) f.self = o->self, f.cls = o->cls, f.clsSerial = o->clsSerial;
  const size_t mark = tmp.size();
  Params(d, Tk::Colon, f);
  if (!Eat(Tk::Colon)) Error();
  const uint32_t from = t.pos;
  sc = &f;
  const size_t yields = yields_.size();
  const ExprId v = Test();
  sc = f.up;
  yields_.resize(yields);
  const Span body{from, prevEnd > from ? prevEnd - from : 0};
  CloseLocals(f, body);
  const ExprId e = NewExpr(ExprKind::Lambda, start);
  E(e).decl = d;
  EndE(e);
  if (d != kNone) {
    D(d).span = E(e).span, D(d).body = body;
    for (size_t i = mark; i < tmp.size(); i++) {
      Decl& x = D(tmp[i]);
      x.visible = E(e).span;
      if (bodies) x.lambda = e;
    }
    tmp.resize(mark);
    if (bodies && v) {
      tmp.push_back(v);
      const List l = TakeE(mark);
      D(d).returns = l;
    }
  }
  tmp.resize(mark);
  return e;
}

// ---------------------------------------------------------------- strings
static Span Inside(const Tok& k) {
  const uint32_t q = k.str & kTriple ? 3 : 1, a = k.pos + k.quote + q, b = k.end - (k.str & kOpen ? 0 : q);
  return {a, b > a ? b - a : 0};
}

ExprId Parser::Strings() {
  const uint32_t start = t.pos;
  const Tok first = t;
  const size_t mark = tmp.size();
  bool fmt = false;
  int count = 0;
  while (Is(Tk::Str)) {
    count++;
    if (t.str & kFormat) {
      fmt = true;
      const Span in = Inside(t);
      Holes(in.pos, in.end(), t.str, false);
    }
    Next();
  }
  const ExprId e = NewExpr(fmt ? ExprKind::Template : ExprKind::Literal, start);
  if (fmt) {
    const List l = TakeE(mark);
    E(e).args = l;
  } else {
    E(e).lit = Lit::String, E(e).op = first.str & kBytes ? Op::Other : Op::None;
    const Span in = Inside(first);
    if (bodies && count == 1 && in.len <= 64) {
      const Atom a = Intern(TextOf(in));
      E(e).name = a;
    }
  }
  return EndE(e);
}

// The {holes} between b and e; in a format specification a '{' always starts one.
void Parser::Holes(uint32_t b, uint32_t e, uint8_t flags, bool spec) {
  for (uint32_t q = b; q < e;) {
    const char c = s[q];
    if (c == '\\' && !(flags & kRaw) && q + 2 < e && s[q + 1] == 'N' && s[q + 2] == '{') {
      while (q < e && s[q] != '}') q++;
    } else if (c == '\\' && q + 1 < e && s[q + 1] != '{') {
      q += 2;
    } else if (c == '{') {
      if (!spec && q + 1 < e && s[q + 1] == '{') q += 2;
      else q = Hole(q + 1, e, flags);
    } else {
      q++;
    }
  }
}

uint32_t Parser::Hole(uint32_t q, uint32_t e, uint8_t flags) {
  if (Deep()) return Error(), e;
  const Lex was = Save();
  const uint32_t from = q;
  n = e, p = q, depth = 1, dedents = 0, bol = false, sub = true;
  Next();
  const ExprId x = Is(Tk::Yield) ? YieldExpr() : [&] {
    const uint32_t at = t.pos;
    ExprId a = Is(Tk::Star) ? StarTest() : Test();
    if (!Is(Tk::Comma)) return a;
    const size_t mark = tmp.size();
    tmp.push_back(a);
    while (Eat(Tk::Comma))
      if (Starts()) tmp.push_back(StarTest());
    a = NewExpr(ExprKind::Tuple, at);
    const List l = TakeE(mark);
    E(a).args = l;
    return EndE(a);
  }();
  if (x) tmp.push_back(x);
  if (Is(Tk::Set)) Next();
  if (Is(Tk::Bang)) {
    Next();
    if (Is(Tk::Name)) Next();
  }
  uint32_t end = e;
  if (Is(Tk::Colon) || Is(Tk::Walrus)) {
    q = t.pos + 1;
    // up to the '}' of this hole
    int nest = 0;
    uint32_t r = q;
    for (; r < e; r++) {
      if (s[r] == '{') nest++;
      else if (s[r] == '}' && nest-- == 0) break;
    }
    Holes(q, r, flags, true);
    end = std::min(r + 1, e);
  } else if (Is(Tk::RCur)) {
    end = t.end;
  } else {
    if (!stopped) Error();
    const void* c = t.pos < e ? memchr(s + t.pos, '}', e - t.pos) : nullptr;
    end = c ? (uint32_t)((const char*)c - s) + 1 : e;
  }
  Restore(was);
  return std::max(end, from);
}

// ---------------------------------------------------------------- annotations
TypeId Parser::Annotation() {
  const bool was = literal_;
  literal_ = false;
  const TypeId x = Union();
  literal_ = was;
  return x;
}

TypeId Parser::Union() {
  const uint32_t pos = t.pos;
  TypeId x = Type1();
  if (Is(Tk::Pipe)) {
    const size_t mark = tmp.size();
    tmp.push_back(x);
    while (Eat(Tk::Pipe)) tmp.push_back(Type1());
    x = NewType(TypeKind::Union, pos);
    size_t out = mark;
    for (size_t i = mark; i < tmp.size(); i++)
      if (tmp[i]) tmp[out++] = tmp[i];
    tmp.resize(out);
    const List l = Take(mark);
    T(x).args = l;
    EndT(x);
  }
  if (Is(Tk::LPar) || Is(Tk::If) || Level(t.k) || Is(Tk::DStar)) {  // an expression after all
    const size_t mark = tmp.size();
    while (!LineEnd()) {
      if (Is(Tk::LPar)) {
        Next();
        Args(Tk::RPar);
        tmp.resize(mark);
        if (!Eat(Tk::RPar)) Error();
      } else if (Is(Tk::Dot)) {
        Next();
        if (!Eat(Tk::Name)) break;
      } else if (Is(Tk::LBra)) {
        Next();
        Subscripts();
        tmp.resize(mark);
        if (!Eat(Tk::RBra)) Error();
      } else if (Level(t.k) || Is(Tk::DStar) || Is(Tk::If) || Is(Tk::Else)) {
        Next();
        if (Starts()) Binary(kNot);
      } else {
        break;
      }
    }
    const TypeId o = NewType(TypeKind::Other, pos);
    if (x) {
      tmp.push_back(x);
      const List l = Take(mark);
      T(o).args = l;
    }
    return EndT(o);
  }
  return x;
}

TypeId Parser::Type1() {
  if (Deep()) return SkipDeep(), 0;
  const uint32_t pos = t.pos;
  switch (t.k) {
    case Tk::Name: {
      TypeId x = NewType(TypeKind::Name, pos);
      T(x).name = t.a, T(x).nameSpan = t.span();
      AddRef(t.span(), RefKind::Type, x);
      Next();
      EndT(x);
      for (;;) {
        if (Is(Tk::Dot)) {
          Next();
          if (!Is(Tk::Name)) return Error(), x;
          const TypeId q = NewType(TypeKind::Qualified, pos);
          T(q).a = x, T(q).name = t.a, T(q).nameSpan = t.span();
          AddRef(t.span(), RefKind::Type, q);
          Next();
          x = EndT(q);
        } else if (Is(Tk::LBra)) {
          const std::string_view name = T(x).name ? std::string_view(u.atoms[T(x).name]) : std::string_view();
          const bool was = literal_, annotated = name == "Annotated";
          literal_ = name == "Literal";
          Next();
          const size_t mark = tmp.size();
          if (!Is(Tk::RBra)) {
            do {
              TypeId y;
              if (annotated && tmp.size() > mark) {
                y = NewType(TypeKind::Other, t.pos);
                Test();
                EndT(y);
              } else {
                y = Union();
                if (Is(Tk::Colon)) {
                  Next();
                  if (Starts()) Test();
                }
              }
              if (y) tmp.push_back(y);
            } while (More(Tk::RBra));
          }
          literal_ = was;
          const List l = Take(mark);
          if (T(x).args.count || (T(x).kind != TypeKind::Name && T(x).kind != TypeKind::Qualified)) {
            const TypeId y = NewType(TypeKind::Index, pos);
            T(y).a = x, T(y).b = l.count ? u.lists[l.first] : 0, x = y;
          } else {
            T(x).args = l;
          }
          if (!Eat(Tk::RBra)) Error();
          EndT(x);
        } else {
          return x;
        }
      }
    }
    case Tk::None: case Tk::Dots: {
      const TypeId x = NewType(TypeKind::Prim, pos);
      const Atom a = Intern({s + t.pos, t.end - t.pos});
      T(x).name = a;
      Next();
      return EndT(x);
    }
    case Tk::Str: return Quoted();
    case Tk::LBra: {
      Next();
      const size_t mark = tmp.size();
      if (!Is(Tk::RBra)) {
        do {
          if (const TypeId y = Union()) tmp.push_back(y);
          if (CompNext()) {
            Error();
            break;
          }
        } while (More(Tk::RBra));
      }
      const TypeId x = NewType(TypeKind::Tuple, pos);
      const Atom a = Intern("[");
      const List l = Take(mark);
      T(x).args = l, T(x).name = a;
      if (!Eat(Tk::RBra)) Error();
      return EndT(x);
    }
    case Tk::LPar: {
      Next();
      const size_t mark = tmp.size();
      bool tuple = Is(Tk::RPar);
      if (!tuple) {
        do {
          if (const TypeId y = Union()) tmp.push_back(y);
          if (Is(Tk::Comma)) tuple = true;
        } while (More(Tk::RPar));
      }
      if (!Eat(Tk::RPar)) Error();
      if (!tuple && tmp.size() == mark + 1) {
        const TypeId y = tmp.back();
        tmp.resize(mark);
        return y;
      }
      const TypeId x = NewType(TypeKind::Tuple, pos);
      const List l = Take(mark);
      T(x).args = l;
      return EndT(x);
    }
    case Tk::Star: case Tk::DStar: {
      const Atom a = Intern({s + t.pos, t.end - t.pos});
      Next();
      const TypeId y = Type1(), x = NewType(TypeKind::Other, pos);
      const size_t mark = tmp.size();
      if (y) tmp.push_back(y);
      const List l = Take(mark);
      T(x).args = l, T(x).name = a;
      return EndT(x);
    }
    case Tk::Num: case Tk::Minus: case Tk::True: case Tk::False: {
      if (Eat(Tk::Minus) && !Is(Tk::Num)) {
        if (Starts()) Unary();
        const TypeId x = NewType(TypeKind::Other, pos);
        return EndT(x);
      }
      const TypeId x = NewType(TypeKind::Literal, pos);
      const Atom a = Intern({s + pos, std::min<uint32_t>(t.end - pos, 64)});
      T(x).name = a;
      Next();
      return EndT(x);
    }
    default: break;
  }
  if (!Starts()) return Error(), 0;
  Test();
  return EndT(NewType(TypeKind::Other, pos));
}

// "List[Foo]" is what stands in it, when that can be a type.
TypeId Parser::Quoted() {
  const Tok k = t;
  const Span in = Inside(k);
  if (!literal_ && !(k.str & (kFormat | kBytes | kOpen)) && in.len && in.len < 4000 && !memchr(s + in.pos, '\\', in.len)) {
    const size_t types = u.types.size(), refs = u.refs.size(), lists = u.lists.size(), exprs = u.exprs.size(), decls = u.decls.size();
    const size_t temp = tmp.size(), el = elists_.size();
    const uint32_t errors = u.errors;
    const Lex was = Save();
    n = in.end(), p = in.pos, depth = 1, dedents = 0, bol = false, sub = true;
    Next();
    const TypeId x = Union();
    const bool ok = x && Is(Tk::End) && u.errors == errors && u.decls.size() == decls;
    Restore(was);
    if (ok) {
      Next();
      if (!Is(Tk::Str)) return x;
      while (Is(Tk::Str)) Next();
      return x;
    }
    if (!stopped) {
      if (u.decls.size() > decls) locals_.erase(std::remove_if(locals_.begin(), locals_.end(), [&](DeclId d) { return d >= decls; }), locals_.end());
      u.types.resize(types), u.refs.resize(refs), u.lists.resize(lists), u.exprs.resize(exprs), u.decls.resize(decls);
      tmp.resize(temp), elists_.resize(el);
      u.errors = errors;
    }
  }
  const TypeId x = NewType(TypeKind::Literal, k.pos);
  const Atom a = k.end - k.pos <= 80 ? Intern({s + k.pos, k.end - k.pos}) : 0;
  T(x).name = a;
  while (Is(Tk::Str)) Next();
  return EndT(x);
}

}  // namespace lang::py
