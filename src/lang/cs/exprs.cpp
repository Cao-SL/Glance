// C# expressions, patterns and queries.
#include "parser.h"

namespace lang::cs {

// ---------------------------------------------------------------- nodes
ExprId Parser::New(ExprKind k, uint32_t start) {
  Expr& e = u_.exprs.emplace_back();
  e.kind = k;
  e.span.pos = start;
  return (ExprId)u_.exprs.size() - 1;
}

ExprId Parser::Name(uint32_t tok) {
  ExprId e = New(ExprKind::Name, toks_[tok].pos);
  Expr& x = E(e);
  x.name = toks_[tok].aux, x.nameSpan = x.span = SpanOf(toks_[tok]);
  AddRef(RefKind::Expr, tok, e);
  return e;
}

ExprId Parser::Named(ExprKind k) {
  ExprId e = New(k, Cur().pos);
  E(e).name = Cur().aux, E(e).nameSpan = E(e).span = SpanOf(Cur());
  AddRef(RefKind::Expr, i_, e);
  Next();
  return e;
}

ExprId Parser::Member(ExprId a, uint32_t tok, uint32_t start) {
  if (!a) return Name(tok);
  ExprId e = New(ExprKind::Member, start);
  Expr& x = E(e);
  x.a = a, x.name = toks_[tok].aux, x.nameSpan = SpanOf(toks_[tok]);
  x.span = Between(start, toks_[tok].end());
  AddRef(RefKind::Expr, tok, e);
  return e;
}

ExprId Parser::Literal(Lit l) {
  const Token& t = Cur();
  ExprId e = New(ExprKind::Literal, t.pos);
  E(e).lit = l;
  if ((l == Lit::String || l == Lit::Number) && t.len <= 64) E(e).name = in_.Str(text_.substr(t.pos, t.len));
  Next();
  return End(e);
}

ExprId Parser::Op1(ExprKind k, Op op, ExprId a, uint32_t start) {
  ExprId e = New(k, start);
  E(e).op = op, E(e).a = a;
  return End(e);
}

// What is nested too deeply: the names in it, up to the end of the expression.
ExprId Parser::FlattenExpr() {
  ExprId e = New(ExprKind::Other, Cur().pos);
  size_t base = scratch_.size();
  Error();
  while (!AtEnd() && !AtBoundary()) {
    uint8_t k = Kind();
    if (k == T_Comma || k == T_Semi || k == T_RParen || k == T_RBracket || k == T_RBrace) break;
    uint32_t z = i_ + 1;
    if (k == T_LParen || k == T_LBracket || k == T_LBrace || k == T_InterpStart) z = std::min(std::max(Behind(i_), i_ + 1), limit_);
    Flatten(i_, z);
    i_ = z;
  }
  List l = Take(base);
  E(e).args = l;
  return End(e);
}

// ---------------------------------------------------------------- binary operators
static int Precedence(uint8_t kind, Op& op) {
  switch (kind) {
    case T_OrOr: return op = Op::Logical, P_OrOr;
    case T_AndAnd: return op = Op::Logical, P_AndAnd;
    case T_Bar: return op = Op::Arith, P_Bar;
    case T_Caret: return op = Op::Arith, P_Caret;
    case T_Amp: return op = Op::Arith, P_Amp;
    case T_EqEq: case T_NotEq: return op = Op::Compare, P_Equal;
    case T_Lt: case T_Gt: case T_Le: case T_Ge: return op = Op::Compare, P_Relation;
    case T_Shl: return op = Op::Arith, P_Shift;
    case T_Plus: case T_Minus: return op = Op::Arith, P_Add;
    case T_Star: case T_Slash: case T_Percent: return op = Op::Arith, P_Mul;
    case T_DotDot: return op = Op::Range, P_Range;
  }
  return 0;
}

ExprId Parser::ParseExpr(int minPrec) {
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  if (cancel_ && Cancelled()) return i_ = limit_, 0;
  uint32_t start = Cur().pos;
  ExprId l = ParseUnary(minPrec <= P_Assign);
  return l ? ParseRest(l, start, minPrec) : 0;
}

ExprId Parser::ParseRest(ExprId l, uint32_t start, int minPrec) {
  auto binary = [&](Op op, ExprId r) {
    ExprId e = New(ExprKind::Binary, start);
    E(e).op = op, E(e).a = l, E(e).b = r;
    return End(e);
  };
  auto assign = [&](Op op) {
    Next();
    ExprId r = ParseExpr(), e = New(ExprKind::Assign, start);
    E(e).op = op, E(e).a = l, E(e).b = r;
    return End(e);
  };
  for (;;) {
    const Token& t = Cur();
    switch (t.kind) {
      case T_Eq: case T_OpAssign: case T_CoalesceEq:
        if (minPrec > P_Assign) return l;
        l = assign(t.kind == T_Eq ? Op::None : t.kind == T_OpAssign ? Op::Arith : Op::Coalesce);
        continue;
      case T_Question: {
        if (minPrec > P_Cond) return l;
        Next();
        ExprId b = ParseExpr(), c = 0;
        if (Expect(T_Colon)) c = ParseExpr();
        ExprId e = New(ExprKind::Cond, start);
        E(e).a = l, E(e).b = b, E(e).c = c;
        l = End(e);
        continue;
      }
      case T_Coalesce:
        if (minPrec > P_Coalesce) return l;
        Next();
        l = binary(Op::Coalesce, ParseExpr(P_Coalesce));
        continue;
      case T_Keyword:
        if (t.kw == K_is) {
          if (minPrec > P_Relation) return l;
          Next();
          ExprId p = ParsePattern(l, PatCtx::Is);
          ExprId e = New(ExprKind::Is, start);
          E(e).a = l;
          if (p && E(p).kind == ExprKind::Is && E(p).a == l) E(e).type = E(p).type;
          else E(e).b = p;
          l = End(e);
          continue;
        }
        if (t.kw == K_as) {
          if (minPrec > P_Relation) return l;
          Next();
          TypeId ty = ParseType(TypeMode::Expr);
          ExprId e = New(ExprKind::Cast, start);
          E(e).a = l, E(e).type = ty;
          l = End(e);
          continue;
        }
        if (t.kw == K_switch && T(1).kind == T_LBrace) {
          if (minPrec > P_Switch) return l;
          l = ParseSwitchExpr(l, start);
          continue;
        }
        return l;
      case T_Ident:
        if (t.kw == K_with && T(1).kind == T_LBrace && minPrec <= P_Switch) {
          Next();
          ExprId node = New(ExprKind::Other, Cur().pos);
          ParseInitializer(l, node);
          ExprId e = New(ExprKind::Unary, start);
          E(e).op = Op::Other, E(e).a = l, E(e).b = node;
          l = End(e);
          continue;
        }
        return l;
    }
    Op op = Op::None;
    int p = Precedence(t.kind, op);
    if (!p) return l;
    if (t.kind == T_Gt && Adjacent(i_)) {  // >> >>> >>= >>>=
      uint32_t k = i_ + 1;
      if (toks_[k].kind == T_Gt && Adjacent(k)) k++;
      else if (toks_[k].kind == T_Gt) p = P_Shift;
      if (toks_[k].kind == T_Ge) {
        if (minPrec > P_Assign) return l;
        i_ = k;
        l = assign(Op::Arith);
        continue;
      }
      if (toks_[i_ + 1].kind == T_Gt) {
        if (minPrec > P_Shift) return l;
        if (toks_[k].kind != T_Gt) k--;
        i_ = k + 1;
        l = binary(Op::Arith, ParseExpr(P_Shift + 1));
        continue;
      }
    }
    if (p < minPrec) return l;
    Next();
    if (p == P_Range && !CanStartExpr(i_)) {
      l = binary(op, 0);
      continue;
    }
    l = binary(op, ParseExpr(p + 1));
  }
}

// ---------------------------------------------------------------- unary, casts, lambdas
ExprId Parser::ParseUnary(bool lambda) {
  const Token& t = Cur();
  uint32_t start = t.pos;
  switch (t.kind) {
    case T_Plus: case T_Minus: case T_Tilde: case T_PlusPlus: case T_MinusMinus: case T_Bang: case T_Amp: case T_Caret:
    case T_Star: {
      Deep deep(*this);
      if (deep.over) return FlattenExpr();
      Next();
      ExprId a = ParseUnary(false);
      if (!a) Error();
      if (t.kind == T_Star) return Op1(ExprKind::Element, Op::None, a, start);
      Op op = t.kind == T_Bang ? Op::Not : t.kind == T_Amp || t.kind == T_Caret ? Op::Other : Op::Arith;
      return Op1(ExprKind::Unary, op, a, start);
    }
    case T_DotDot: {
      Next();
      ExprId b = CanStartExpr(i_) ? ParseExpr(P_Range + 1) : 0;
      ExprId e = New(ExprKind::Binary, start);
      E(e).op = Op::Range, E(e).b = b;
      return End(e);
    }
    case T_Keyword:
      if (t.kw == K_throw) {
        Next();
        size_t base = scratch_.size();
        ExprId a = ParseExpr();
        if (a) scratch_.push_back(a);
        ExprId e = New(ExprKind::Other, start);
        List l = Take(base);
        E(e).args = l;
        return End(e);
      }
      if (t.kw == K_ref) {
        if (lambda && LambdaAhead()) return ParseLambda();
        Next();
        if (Reserved(Cur(), K_readonly)) Next();
        return ParseExpr(P_Cond);
      }
      break;
    case T_Ident:
      if (t.kw == K_await && !(lambda && T(1).kind == T_FatArrow)) {
        uint8_t n = T(1).kind;
        bool sign = n == T_LBracket || n == T_Plus || n == T_Minus || n == T_Star || n == T_Amp || n == T_Caret || n == T_DotDot ||
                    n == T_PlusPlus || n == T_MinusMinus || n == T_Bang;
        if (CanStartExpr(i_ + 1) && (async_ || !sign)) {
          Deep deep(*this);
          if (deep.over) return FlattenExpr();
          Next();
          return Op1(ExprKind::Await, Op::None, ParseUnary(false), start);
        }
      }
      break;
    case T_LParen:
      if (!(lambda && LambdaAhead()) && IsCast()) {
        Deep deep(*this);
        if (deep.over) return FlattenExpr();
        Next();
        TypeId ty = ParseType();
        Expect(T_RParen);
        // "(Func<Task>)async delegate { }": a lambda with => would need brackets
        bool anonymous = (IsKw(K_async) || Reserved(Cur(), K_static)) && (Reserved(T(1), K_delegate) || Reserved(T(2), K_delegate));
        ExprId a = ParseUnary(anonymous), e = New(ExprKind::Cast, start);
        E(e).a = a, E(e).type = ty;
        return End(e);
      }
      break;
  }
  return ParsePrimary(lambda);
}

bool Parser::IsCast() {
  Scan s = ScanType(i_ + 1);
  if (!s.end || toks_[s.end].kind != T_RParen) return false;
  uint32_t k = s.end + 1;
  const Token& n = toks_[k];
  if (!CanStartExpr(k) || (n.kind == T_Ident && n.kw == K_with && toks_[k + 1].kind == T_LBrace)) return false;
  if (n.kind == T_DotDot) return false;
  if (s.certain || s.nullable || s.pointer || (s.generic && n.kind == T_LBracket)) return true;
  switch (n.kind) {
    case T_Plus: case T_Minus: case T_Star: case T_Amp: case T_Caret: case T_LBracket: case T_PlusPlus: case T_MinusMinus:
      return false;
    case T_LParen: return toks_[k + 1].kind != T_RParen || toks_[k + 2].kind == T_FatArrow;
    case T_Bang: return toks_[k + 1].kind != T_Dot && CanStartExpr(k + 1);  // (a)!.b
  }
  return true;
}

bool Parser::LambdaAhead() {
  uint32_t k = i_;
  while (toks_[k].kind == T_LBracket) {  // attributes
    uint32_t z = BehindPair(k);
    if (!z || z >= n_) return false;
    k = z;
  }
  bool attrs = k != i_;
  for (int i = 0; i < 4 && (toks_[k].kw == K_static || (toks_[k].kind == T_Ident && toks_[k].kw == K_async && toks_[k + 1].kind != T_FatArrow)); i++) {
    uint8_t n = toks_[k + 1].kind;
    if (n != T_Ident && n != T_Keyword && n != T_LParen) return false;
    k++;
  }
  const Token& t = toks_[k];
  if (t.kind == T_Keyword && t.kw == K_delegate) return !attrs && toks_[k + 1].kind != T_Star;
  if (t.kind == T_Ident && toks_[k + 1].kind == T_FatArrow) return true;
  if (t.kind == T_LParen && toks_[Behind(k)].kind == T_FatArrow) return true;
  // with a return type
  if (t.kind == T_Keyword ? !(IsPrimKw(t.kw) || t.kw == K_ref) : t.kind != T_Ident && t.kind != T_LParen) return false;
  if (t.kind == T_Keyword && t.kw == K_ref) k += toks_[k + 1].kw == K_readonly ? 2 : 1;
  if (toks_[k + 1].kind == T_Dot && t.kind == T_Ident && toks_[k + 3].kind != T_LParen && toks_[k + 3].kind != T_Dot && toks_[k + 3].kind != T_Lt)
    return false;  // "a.b" and nothing more: by far the most common
  uint32_t e = ScanType(k).end;
  return e && toks_[e].kind == T_LParen && !(toks_[e].flags & TF_Unmatched) && toks_[Behind(e)].kind == T_FatArrow;
}

ExprId Parser::ParseLambda() {
  uint32_t start = Cur().pos;
  ExprId lam = New(ExprKind::Lambda, start);
  ParseAttributes();
  uint32_t flags = F_Local;
  for (;; Next()) {
    if (Reserved(Cur(), K_static)) flags |= F_Static;
    else if (Is(T_Ident) && IsKw(K_async) && T(1).kind != T_FatArrow) flags |= F_Async;
    else break;
  }
  DeclId fn = NewDecl(DeclKind::Function, flags, kNone, start);
  E(lam).decl = fn;
  DeclId first = fn + 1;
  bool anonymous = Reserved(Cur(), K_delegate);
  if (anonymous) {
    Next();
    if (Eat(T_LParen)) ParseParams(fn, T_RParen, lam);
  } else if (Is(T_Ident) && T(1).kind == T_FatArrow) {
    DeclId saved = parent_;
    parent_ = fn;
    DeclId p = NewDecl(DeclKind::Param, F_Local, i_, Cur().pos);
    D(p).lambda = lam;
    parent_ = saved;
    Next();
  } else {
    if (!(Is(T_LParen) && toks_[Behind(i_)].kind == T_FatArrow)) {
      TypeId t = ParseType();
      D(fn).type = t;
    }
    if (Expect(T_LParen)) ParseParams(fn, T_RParen, lam);
  }
  DeclId last = (DeclId)u_.decls.size();
  if (anonymous ? Is(T_LBrace) : Is(T_FatArrow)) {
    if (!anonymous) Next();
    if (Is(T_LBrace)) {
      FunctionBody(fn, false);
    } else {
      uint32_t at = Cur().pos;
      FnState f = EnterFn(fn, (flags & F_Async) != 0);
      ScopeState s = OpenScope();
      ExprId e = ParseExpr();
      if (e) rets_.push_back(e);
      CloseScope(s, PrevEnd());
      LeaveFn(f);
      D(fn).body = Between(at, PrevEnd());
    }
  } else {
    Error();
  }
  EndDecl(fn);
  End(lam);
  EndParams(fn, first, last, D(fn).span);
  return lam;
}

// ---------------------------------------------------------------- primary expressions
ExprId Parser::ParsePrimary(bool lambda) {
  const Token &t = Cur(), &n = T(1);
  uint32_t start = t.pos;
  ExprId e = 0;
  switch (t.kind) {
    case T_Ident:
      if (lambda && (n.kind == T_FatArrow || n.kind == T_LParen || n.kind == T_Lt || n.kind == T_Dot || n.kind == T_LBracket ||
                     n.kind == T_Question || t.kw == K_async) && LambdaAhead())
        return ParseLambda();
      if (t.kw == K_from && QueryAhead()) return ParseQuery();
      if (t.kw == K_nameof && n.kind == T_LParen) {
        e = New(ExprKind::Template, start);
        size_t base = scratch_.size();
        Next(), Next();
        ExprId a = ParseExpr();
        if (a) scratch_.push_back(a);
        List l = Take(base);
        E(e).args = l;
        Expect(T_RParen);
        End(e);
        break;
      }
      if (t.kw == K_var && n.kind == T_LParen && BehindPair(i_ + 1) && toks_[BehindPair(i_ + 1)].kind == T_Eq) {
        Next();
        return ParseDeconAssign(start, true);
      }
      e = Name(i_);
      Next();
      break;
    case T_Number: e = Literal(Lit::Number); break;
    case T_String: e = Literal(Lit::String); break;
    case T_Char: e = Literal(Lit::Char); break;
    case T_InterpStart: e = ParseInterpolated(); break;
    case T_LParen:
      if (lambda && LambdaAhead()) return ParseLambda();
      e = ParseParen();
      break;
    case T_LBracket:
      if (lambda && LambdaAhead()) return ParseLambda();
      e = ParseCollection();
      break;
    case T_Keyword:
      switch (t.kw) {
        case K_true:
        case K_false: e = Literal(Lit::Bool); break;
        case K_null: e = Literal(Lit::Null); break;
        case K_this:
        case K_base:
          e = New(t.kw == K_this ? ExprKind::This : ExprKind::Base, start);
          Next();
          End(e);
          break;
        case K_new: e = ParseNew(); break;
        case K_stackalloc: e = ParseStackalloc(); break;
        case K_typeof:
        case K_sizeof: {
          e = New(t.kw == K_typeof ? ExprKind::Typeof : ExprKind::Literal, start);
          if (t.kw == K_sizeof) E(e).lit = Lit::Number;
          Next();
          if (Expect(T_LParen)) {
            TypeId ty = ParseType();
            E(e).type = ty;
            Expect(T_RParen);
          }
          End(e);
          break;
        }
        case K_default: {
          e = New(ExprKind::Default, start);
          Next();
          if (Eat(T_LParen)) {
            TypeId ty = ParseType();
            E(e).type = ty;
            Expect(T_RParen);
          }
          End(e);
          break;
        }
        case K_checked:
        case K_unchecked:
          Next();
          if (!Is(T_LParen)) return Error(), 0;
          Next();
          e = ParseExpr();
          Expect(T_RParen);
          break;
        case K_delegate:
          if (n.kind == T_Star) return 0;
          e = ParseLambda();
          break;
        case K_static:
          if (!LambdaAhead()) return Error(), 0;
          return ParseLambda();
        case K___arglist: case K___makeref: case K___reftype: case K___refvalue: {
          e = New(ExprKind::Other, start);
          Next();
          if (Eat(T_LParen)) {
            size_t base = scratch_.size();
            while (!AtEnd() && !Is(T_RParen)) {
              uint32_t at = i_;
              ExprId a = 0;
              if (t.kw == K___refvalue && scratch_.size() > base) ParseType();
              else a = ParseExpr();
              if (a) scratch_.push_back(a);
              if (i_ == at || !Eat(T_Comma)) break;
            }
            Expect(T_RParen);
            List l = Take(base);
            E(e).args = l;
          }
          End(e);
          break;
        }
        default:
          if (!IsPrimKw(t.kw)) return Error(), 0;
          if (lambda && LambdaAhead()) return ParseLambda();
          e = New(ExprKind::Name, start);
          {
            TypeId p = NewType(TypeKind::Prim, start);
            Ty(p).name = KwAtom(t.kw), Ty(p).nameSpan = Ty(p).span = SpanOf(t);
            E(e).name = KwAtom(t.kw), E(e).nameSpan = SpanOf(t), E(e).type = p;
          }
          Next();
          End(e);
      }
      break;
    default: return Error(), 0;
  }
  return e ? ParsePostfix(e, start) : 0;
}

ExprId Parser::ParsePostfix(ExprId e, uint32_t start) {
  for (;;) {
    const Token &t = Cur(), &n = T(1);
    switch (t.kind) {
      case T_Dot: case T_QDot: case T_Arrow: case T_ColonColon: {
        // "foo." with the next statement on the next line
        bool missing = n.kind != T_Ident || ((n.flags & TF_NewLine) && T(2).kind == T_Ident && !(query_ && QueryKw(i_ + 2)) &&
                                             T(2).kw != K_with && T(2).kw != K_and && T(2).kw != K_or && T(2).kw != K_when);
        Next();
        if (missing) {
          Error();
          return Op1(ExprKind::Member, Op::None, e, start);
        }
        e = Member(e, i_, start);
        Next();
        continue;
      }
      case T_Lt: {
        ExprKind k = E(e).kind;
        if ((k != ExprKind::Name && k != ExprKind::Member) || toks_[i_ - 1].kind != T_Ident || E(e).targs.count || !IsTypeArgs(i_)) return e;
        List l = ParseTypeArgs();
        E(e).targs = l;
        End(e);
        continue;
      }
      case T_LParen: {
        ExprId c = New(ExprKind::Call, start);
        E(c).a = e;
        if (E(e).kind == ExprKind::Name || E(e).kind == ExprKind::Member) std::swap(E(c).targs, E(e).targs);
        Next();
        List l = ParseArgs(T_RParen, c);
        E(c).args = l;
        e = End(c);
        continue;
      }
      case T_Question:
        if (n.kind != T_LBracket || !Adjacent(i_)) return e;
        Next();
        [[fallthrough]];
      case T_LBracket: {
        ExprId c = New(ExprKind::Index, start);
        E(c).a = e;
        Next();
        List l = ParseArgs(T_RBracket, c);
        E(c).args = l;
        e = End(c);
        continue;
      }
      case T_Bang: Next(); continue;  // e! is e
      case T_PlusPlus:
      case T_MinusMinus:
        if (t.flags & TF_NewLine) return e;
        Next();
        e = Op1(ExprKind::Unary, Op::Arith, e, start);
        continue;
    }
    return e;
  }
}

ExprId Parser::ParseInterpolated() {
  // (a string or a hole that is never closed ends in front of the token that ended it)
  const uint32_t start = Cur().pos, limit = limit_, behind = std::min(Behind(i_), limit);
  const uint32_t end = std::max(Cur().flags & TF_Unmatched ? behind : behind - 1, i_ + 1);
  size_t base = scratch_.size();
  bool holes = false;
  Next();
  int q = query_, p = pattern_;
  query_ = pattern_ = 0;
  while (i_ < end) {
    if (!Is(T_HoleOpen)) {
      Next();
      continue;
    }
    uint32_t next = std::max(std::min(Behind(i_), end), i_ + 1), close = Cur().flags & TF_Unmatched || Behind(i_) > end ? next : next - 1;
    holes = true;
    Next();
    Token behindHole = EndAt(close);
    ExprId e = ParseExpr();
    if (e) scratch_.push_back(e);
    if (Eat(T_Comma)) ParseExpr();
    if (Is(T_Format)) Next();
    while (i_ < close) SkipOne();
    toks_[close] = behindHole;
    limit_ = limit;
    i_ = next;
  }
  query_ = q, pattern_ = p;
  i_ = std::max(i_, behind);
  List l = Take(base);
  ExprId e = New(holes ? ExprKind::Template : ExprKind::Literal, start);
  if (!holes) E(e).lit = Lit::String;
  E(e).args = l;
  return End(e);
}

bool Parser::HasComma(uint32_t open) const {
  uint32_t z = toks_[open].aux;
  for (uint32_t k = open + 1; k < z;) {
    uint8_t c = toks_[k].kind;
    if (c == T_Comma) return true;
    k = c == T_LParen || c == T_LBracket || c == T_LBrace || c == T_InterpStart ? Behind(k) : k + 1;
  }
  return false;
}

ExprId Parser::ParseParen() {
  uint32_t start = Cur().pos;
  uint32_t behind = BehindPair(i_);
  if (behind && toks_[behind].kind == T_Eq && HasComma(i_)) return ParseDeconAssign(start, false);
  Next();
  size_t base = scratch_.size();
  bool tuple = false;
  int q = query_, p = pattern_;
  query_ = pattern_ = 0;
  while (!AtEnd() && !Is(T_RParen)) {
    uint32_t at = i_;
    ExprId name = 0;
    if (Is(T_Ident) && T(1).kind == T_Colon) {
      name = Named(ExprKind::NamedArg);
      Next();
      tuple = true;
    }
    ExprId e = ParseExpr();
    if (name) E(name).a = e, e = End(name);
    if (e) scratch_.push_back(e);
    if (i_ == at || !Eat(T_Comma)) break;
    tuple = true;
  }
  query_ = q, pattern_ = p;
  // something in between that is not understood: go on behind the bracket
  if (!Is(T_RParen) && behind) {
    while (i_ < behind - 1 && !AtEnd()) SkipOne();
  }
  Expect(T_RParen);
  if (!tuple && scratch_.size() == base + 1) {
    ExprId e = scratch_.back();
    scratch_.resize(base);
    return e;
  }
  List l = Take(base);
  ExprId e = New(ExprKind::Tuple, start);
  E(e).args = l;
  return End(e);
}

List Parser::ParseArgs(uint8_t close, ExprId call, bool attribute) {
  size_t base = scratch_.size(), outs = outs_.size();
  std::vector<uint32_t> props;
  int q = query_, p = pattern_;
  query_ = pattern_ = 0;
  while (!AtEnd() && !Is(close)) {
    uint32_t at = i_, from = Cur().pos;
    ExprId name = 0, e = 0;
    if (Is(T_Ident) && T(1).kind == T_Colon) {
      name = Named(ExprKind::NamedArg);
      Next();
    }
    if (attribute && Is(T_Ident) && T(1).kind == T_Eq) {
      ExprId m = Member(call, i_, from);
      Next(), Next();
      ExprId v = ParseExpr();
      e = New(ExprKind::Assign, from);
      E(e).a = m, E(e).b = v;
      props.push_back(End(e));
      e = 0;
    } else if (Reserved(Cur(), K_out)) {
      Next();
      Scan s = ScanType(i_);
      uint8_t z = s.end ? toks_[s.end + 1].kind : 0;
      if (s.end && toks_[s.end].kind == T_Ident && (z == T_Comma || z == close || z == T_End || z == T_Semi)) {  // out var x
        e = New(ExprKind::OutArg, from);
        uint32_t start = Cur().pos;
        TypeId ty = ParseType();
        i_ = s.end;  // ("var?" is no type for ParseType)
        DeclId d = NewLocal(i_, ty, ty ? 0 : e);
        D(d).span.pos = start;
        Next();
        EndDecl(d);
        E(e).decl = d;
        End(e);
        outs_.push_back(e);
      } else {
        e = ParseExpr();
      }
    } else {
      if (Reserved(Cur(), K_in)) Next();
      e = ParseExpr();
    }
    if (name) E(name).a = e, e = End(name);
    if (e) scratch_.push_back(e);
    if (Eat(T_Comma)) continue;
    if (Is(close)) break;
    if (i_ == at && !Is(T_RParen) && !Is(T_RBracket) && !Is(T_RBrace) && !Is(T_Semi) && !AtBoundary() && !AtEnd()) {
      SkipOne();
      continue;
    }
    // "f(a b)": what follows is still inside when the bracket is there and nothing in between ends a statement
    Error();
    uint32_t z = i_;
    while (z < limit_ && z < i_ + 64 && toks_[z].kind != close && toks_[z].kind != T_Semi && toks_[z].kind != T_LBrace &&
           toks_[z].kind != T_RBrace && !(toks_[z].flags & TF_NewLine) && toks_[z].kind != T_LParen)
      z++;
    if (z < limit_ && toks_[z].kind == close && z > i_) {
      SkipOne();
      Eat(T_Comma);
      continue;
    }
    break;
  }
  query_ = q, pattern_ = p;
  Expect(close);
  for (size_t i = outs; i < outs_.size(); i++) E(outs_[i]).a = call;
  outs_.resize(outs);
  if (!props.empty()) {
    size_t b = scratch_.size();
    scratch_.insert(scratch_.end(), props.begin(), props.end());
    List l = Take(b);
    ExprId node = New(ExprKind::Other, E(l.count ? u_.lists[l.first] : 0).span.pos);
    E(node).args = l;
    End(node);
    E(call).b = node;
  }
  return Take(base);
}

ExprId Parser::ParseCollection() {  // [a, ..b]
  ExprId e = New(ExprKind::Array, Cur().pos);
  size_t base = scratch_.size();
  Next();
  while (!AtEnd() && !Is(T_RBracket)) {
    uint32_t at = i_, start = Cur().pos;
    ExprId x;
    if (Is(T_DotDot)) {
      Next();
      x = Op1(ExprKind::Spread, Op::None, ParseExpr(), start);
    } else {
      x = ParseExpr();
    }
    if (x) scratch_.push_back(x);
    if (Eat(T_Comma)) continue;
    if (Is(T_RBracket) || i_ != at || Is(T_Semi) || Is(T_RBrace) || Is(T_RParen) || AtBoundary()) break;
    SkipOne();
  }
  Expect(T_RBracket);
  List l = Take(base);
  E(e).args = l;
  return End(e);
}

// ---------------------------------------------------------------- new and initializers
ExprId Parser::ParseArrayInit() {
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  ExprId e = New(ExprKind::Array, Cur().pos);
  size_t base = scratch_.size();
  Next();
  while (!AtEnd() && !Is(T_RBrace) && !AtBoundary()) {
    uint32_t at = i_;
    ExprId x = ParseInitValue();
    if (x) scratch_.push_back(x);
    if (Eat(T_Comma)) continue;
    if (Is(T_RBrace)) break;
    if (Is(T_Semi)) break;
    if (i_ == at) SkipOne();
    else Error();
  }
  Expect(T_RBrace);
  List l = Take(base);
  E(e).args = l;
  return End(e);
}

ExprId Parser::ParseInitValue() { return Is(T_LBrace) ? ParseArrayInit() : ParseExpr(); }

void Parser::ParseInitializer(ExprId target, ExprId node) {  // at '{'
  Deep deep(*this);
  if (deep.over) return SkipOne();
  size_t base = scratch_.size();
  Next();
  while (!AtEnd() && !Is(T_RBrace) && !AtBoundary()) {
    uint32_t at = i_, start = Cur().pos;
    ExprId left = 0, e = 0;
    if (Is(T_Ident) && T(1).kind == T_Eq) {
      left = Member(target, i_, start);
      Next();
    } else if (Is(T_LBracket) && BehindPair(i_) && toks_[BehindPair(i_)].kind == T_Eq) {
      left = New(ExprKind::Index, start);
      E(left).a = target;
      Next();
      List l = ParseArgs(T_RBracket, left);
      E(left).args = l;
      End(left);
    }
    if (left && Eat(T_Eq)) {
      ExprId v;
      if (Is(T_LBrace)) {
        v = New(ExprKind::Other, Cur().pos);
        ParseInitializer(left, v);
      } else {
        v = ParseExpr();
      }
      e = New(ExprKind::Assign, start);
      E(e).a = left, E(e).b = v;
      End(e);
    } else if (Is(T_LBrace)) {  // { key, value }: the arguments of Add
      e = ParseArrayInit();
      E(e).kind = ExprKind::Other;
    } else {
      e = ParseExpr();
    }
    if (e) scratch_.push_back(e);
    if (Eat(T_Comma)) continue;
    if (Is(T_RBrace) || Is(T_Semi)) break;
    if (i_ == at) SkipOne();
    else Error();
  }
  Expect(T_RBrace);
  List l = Take(base);
  E(node).args = l;
  End(node);
}

ExprId Parser::ParseAnonymousObject(uint32_t start) {  // new { A = 1, b.C }
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  ExprId e = New(ExprKind::New, start);
  DeclId obj = NewDecl(DeclKind::Object, F_Local, kNone, start), saved = parent_;
  E(e).decl = obj;
  parent_ = obj;
  uint32_t at = Cur().pos;
  Next();
  constexpr uint32_t kFlags = F_Getter | F_Readonly;
  while (!AtEnd() && !Is(T_RBrace) && !AtBoundary()) {
    uint32_t tok = i_, from = Cur().pos;
    if (Is(T_Ident) && T(1).kind == T_Eq) {
      DeclId d = NewDecl(DeclKind::Property, kFlags, i_, from);
      Next(), Next();
      ExprId v = ParseExpr();
      D(d).init = v;
      EndDecl(d);
    } else if (ExprId v = ParseExpr()) {
      if ((E(v).kind == ExprKind::Name || E(v).kind == ExprKind::Member) && E(v).name) {
        DeclId d = NewDecl(DeclKind::Property, kFlags | F_Implicit, kNone, from);
        D(d).name = E(v).name, D(d).init = v;
        EndDecl(d);
      }
    }
    if (Eat(T_Comma)) continue;
    if (Is(T_RBrace) || Is(T_Semi)) break;
    if (i_ == tok) SkipOne();
    else Error();
  }
  Expect(T_RBrace);
  parent_ = saved;
  D(obj).body = Between(at, PrevEnd());
  EndDecl(obj);
  return End(e);
}

ExprId Parser::ParseNew() {
  uint32_t start = Cur().pos;
  Next();
  if (Is(T_LBrace)) return ParseAnonymousObject(start);
  if (IsRank(i_)) {  // new[] { ... }
    Next();
    while (Eat(T_Comma)) {}
    Expect(T_RBracket);
    ExprId e = Is(T_LBrace) ? ParseArrayInit() : (Error(), New(ExprKind::Array, start));
    E(e).span.pos = start;
    return End(e);
  }
  TypeId type = 0;
  uint32_t end = Is(T_LParen) ? ScanType(i_).end : 0;  // a tuple type can only be the element type of an array
  if (!Is(T_LParen) || (end && (toks_[end].kind == T_LBracket || toks_[end - 1].kind == T_RBracket))) type = ParseType(TypeMode::New);
  bool array = type && Ty(type).kind == TypeKind::Array;
  if (array || (Is(T_LBracket) && type)) {
    ExprId dims = 0;
    if (!array) {
      dims = New(ExprKind::Other, Cur().pos);
      Next();
      List l = ParseArgs(T_RBracket, dims);
      E(dims).args = l;
      End(dims);
      uint32_t from = Ty(type).span.pos;
      for (;;) {
        TypeId a = NewType(TypeKind::Array, from);
        Ty(a).a = type;
        EndType(a);
        type = a;
        if (!IsRank(i_)) break;
        Next();
        while (Eat(T_Comma)) {}
        if (!Expect(T_RBracket)) break;
      }
    }
    ExprId e;
    if (Is(T_LBrace)) e = ParseArrayInit();
    else e = New(ExprKind::Array, start);
    if (E(e).kind != ExprKind::Array) return e;
    E(e).span.pos = start, E(e).type = type, E(e).b = dims;
    return End(e);
  }
  ExprId e = New(ExprKind::New, start);
  E(e).type = type;
  bool any = false;
  if (Is(T_LParen)) {
    Next();
    List l = ParseArgs(T_RParen, e);
    E(e).args = l;
    any = true;
  }
  if (Is(T_LBrace)) {
    ExprId node = New(ExprKind::Other, Cur().pos);
    End(e);
    ParseInitializer(e, node);
    E(e).b = node;
    any = true;
  }
  if (!any) Error();
  return End(e);
}

ExprId Parser::ParseStackalloc() {
  uint32_t start = Cur().pos;
  Next();
  TypeId type = 0;
  ExprId dims = 0;
  if (IsRank(i_)) {
    Next();
    Expect(T_RBracket);
  } else {
    type = ParseType(TypeMode::New);
    if (type && Ty(type).kind != TypeKind::Array && Is(T_LBracket)) {
      dims = New(ExprKind::Other, Cur().pos);
      Next();
      List l = ParseArgs(T_RBracket, dims);
      E(dims).args = l;
      End(dims);
      TypeId a = NewType(TypeKind::Array, Ty(type).span.pos);
      Ty(a).a = type;
      EndType(a);
      type = a;
    }
  }
  ExprId e;
  if (Is(T_LBrace)) e = ParseArrayInit();
  else e = New(ExprKind::Array, start);
  if (E(e).kind != ExprKind::Array) return e;
  E(e).span.pos = start, E(e).type = type, E(e).b = dims;
  return End(e);
}

// ---------------------------------------------------------------- deconstruction
// "part `index` of `from`": a Member ItemN without a place in the text. from 0: the right side, not parsed yet.
ExprId Parser::Component(ExprId from, int index) {
  ExprId e = New(ExprKind::Member, Cur().pos);
  E(e).a = from;
  E(e).name = in_.Str("Item" + std::to_string(index + 1));
  if (!from) decons_.push_back(e);
  return e;
}

void Parser::PatchDecon(size_t base, ExprId source) {
  for (size_t i = base; i < decons_.size(); i++) {
    E(decons_[i]).a = source;
    if (!source) E(decons_[i]).kind = ExprKind::Other;
  }
  decons_.resize(base);
}

ExprId Parser::ParseDeconAssign(uint32_t start, bool var) {  // ( ... ) = e
  size_t base = decons_.size();
  ExprId l = ParseDecon(0, var), r = 0;
  if (Expect(T_Eq)) r = ParseExpr();
  PatchDecon(base, r);
  ExprId e = New(ExprKind::Assign, start);
  E(e).a = l, E(e).b = r;
  return End(e);
}

ExprId Parser::ParseDecon(ExprId from, bool var) {  // at '('
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  uint32_t start = Cur().pos;
  size_t base = scratch_.size();
  Next();
  for (int index = 0; !AtEnd() && !Is(T_RParen); index++) {
    uint32_t at = i_, pos = Cur().pos;
    ExprId e = 0;
    bool declares = false;
    TypeId type = 0;
    if (var) {
      if (Is(T_LParen)) e = ParseDecon(Component(from, index), true);
      else declares = Is(T_Ident);
    } else if (IsKw(K_var) && T(1).kind == T_LParen) {
      Next();
      e = ParseDecon(Component(from, index), true);
    } else if (Is(T_LParen) && (toks_[Behind(i_)].kind == T_Comma || toks_[Behind(i_)].kind == T_RParen) && HasComma(i_)) {
      e = ParseDecon(Component(from, index), false);
    } else {
      Scan s = ScanType(i_);
      uint8_t z = s.end ? toks_[s.end + 1].kind : 0;
      if (s.end && toks_[s.end].kind == T_Ident && (z == T_Comma || z == T_RParen)) {
        type = ParseType();
        declares = true;
      } else {
        e = ParseExpr();
      }
    }
    if (declares) {
      ExprId init = type ? 0 : Component(from, index);
      DeclId d = NewLocal(i_, type, init);
      D(d).span.pos = pos;
      Next();
      EndDecl(d);
      e = New(ExprKind::Other, pos);
      E(e).decl = d;
      End(e);
    }
    if (e) scratch_.push_back(e);
    if (Eat(T_Comma)) continue;
    if (Is(T_RParen) || Is(T_Semi) || Is(T_RBrace) || Is(T_LBrace) || AtBoundary()) break;
    if (i_ == at) SkipOne();
    else Error();
  }
  Expect(T_RParen);
  List l = Take(base);
  ExprId e = New(ExprKind::Tuple, start);
  E(e).args = l;
  return End(e);
}

// ---------------------------------------------------------------- patterns
bool Parser::IsDesignator(uint32_t i) const {
  const Token& t = toks_[i];
  if (t.kind != T_Ident) return false;
  if (t.kw == K_and || t.kw == K_or || t.kw == K_when) return false;
  if (t.kw == K_with && toks_[i + 1].kind == T_LBrace) return false;
  return !(query_ && QueryKw(i));
}

ExprId Parser::ParsePattern(ExprId input, PatCtx c, bool brackets) {
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  uint32_t start = Cur().pos;
  size_t base = scratch_.size();
  pattern_++;
  bool plain = true;
  for (;;) {  // the names of all alternatives are bound to the same value, so "and", "or" and "not" need no structure
    while (Is(T_Ident) && IsKw(K_not)) {
      const Token& n = T(1);
      if (!CanStartExpr(i_ + 1) && n.kind != T_LBrace && n.kind != T_Lt && n.kind != T_Gt && n.kind != T_Le && n.kind != T_Ge) break;
      Next();
      plain = false;
    }
    ExprId e = ParsePrimaryPattern(input, c, brackets);
    if (e) scratch_.push_back(e);
    if (!Is(T_Ident) || (!IsKw(K_and) && !IsKw(K_or))) break;
    Next();
    plain = false;
  }
  pattern_--;
  if (plain) {
    ExprId e = scratch_.size() > base ? scratch_.back() : 0;
    scratch_.resize(base);
    return e;
  }
  List l = Take(base);
  ExprId e = New(ExprKind::Other, start);
  E(e).args = l;
  return End(e);
}

ExprId Parser::ParsePrimaryPattern(ExprId input, PatCtx c, bool brackets) {
  const Token &t = Cur(), &n = T(1);
  uint32_t start = t.pos;
  int prec = brackets ? P_Cond : c == PatCtx::Case ? P_Coalesce : P_Shift;
  switch (t.kind) {
    case T_Lt: case T_Gt: case T_Le: case T_Ge:
      Next();
      return ParseExpr(P_Shift);
    case T_LBrace: return ParsePatternTail(input, 0, start);
    case T_LBracket: {
      ExprId node = New(ExprKind::Other, start), item = Op1(ExprKind::Element, Op::None, input, start);
      E(item).span.len = 0;
      size_t base = scratch_.size();
      Next();
      while (!AtEnd() && !Is(T_RBracket)) {
        uint32_t at = i_;
        ExprId e = 0;
        if (Is(T_DotDot)) {
          Next();
          if (!Is(T_Comma) && !Is(T_RBracket)) e = ParsePattern(input, PatCtx::Case);
        } else {
          e = ParsePattern(item, PatCtx::Case);
        }
        if (e) scratch_.push_back(e);
        if (Eat(T_Comma)) continue;
        if (Is(T_RBracket) || i_ != at || Is(T_Semi) || Is(T_RParen) || Is(T_RBrace) || AtBoundary()) break;
        SkipOne();
      }
      Expect(T_RBracket);
      List l = Take(base);
      E(node).args = l;
      if (IsDesignator(i_)) {
        NewLocal(i_, 0, input);
        Next();
      }
      return End(node);
    }
    case T_LParen: {
      if (IsCast()) return ParseExpr(prec);
      uint32_t behind = Behind(i_);
      const Token& b = toks_[behind];
      if (!HasComma(i_) && T(2).kind != T_Colon && n.kind != T_RParen && b.kind != T_LBrace && !IsDesignator(behind)) {
        Next();
        ExprId e = ParsePattern(input, c, true);
        while (i_ + 1 < behind && !AtEnd() && !(toks_[behind - 1].flags & TF_Unmatched)) SkipOne();
        Expect(T_RParen);
        return e ? ParseRest(ParsePostfix(e, start), start, prec) : 0;
      }
      return ParsePatternTail(input, 0, start);
    }
    case T_Ident:
      if (t.kw == K_var && (n.kind == T_LParen || IsDesignator(i_ + 1))) {
        Next();
        return ParseDesignation(input);
      }
      if (t.kw == K_nameof && n.kind == T_LParen) return ParseExpr(prec);
      break;
  }
  Scan s = ScanType(i_);
  if (s.end && !s.pointer) {
    uint32_t e = s.nullable ? s.end - 1 : s.end;
    const Token& f = toks_[e];
    if (IsDesignator(e) || f.kind == T_LBrace || f.kind == T_LParen) {
      TypeId ty = ParseType();
      return ParsePatternTail(input, ty, start);
    }
    bool op = f.kind == T_Dot || f.kind == T_LBracket || f.kind == T_Shl || (f.kind >= T_Plus && f.kind <= T_Percent) || f.kind == T_Bang;
    if (!op && (s.certain || s.generic || s.nullable || (c == PatCtx::Is && !s.dotted))) {
      TypeId ty = ParseType(TypeMode::Expr);
      ExprId x = New(ExprKind::Is, start);
      E(x).a = input, E(x).type = ty;
      return End(x);
    }
  }
  return ParseExpr(prec);
}

// Behind the type of a pattern (if it has one): ( ... ) { ... } name
ExprId Parser::ParsePatternTail(ExprId input, TypeId type, uint32_t start) {
  ExprId node = New(ExprKind::Is, start), in = input;
  E(node).a = input, E(node).type = type;
  if (type && (Is(T_LParen) || Is(T_LBrace))) {
    in = New(ExprKind::Cast, start);
    E(in).a = input, E(in).type = type;
    End(in);
  }
  size_t base = scratch_.size();
  bool parts = false;
  if (Is(T_LParen)) {
    parts = true;
    Next();
    for (int index = 0; !AtEnd() && !Is(T_RParen); index++) {
      uint32_t at = i_;
      ExprId of;
      if (Is(T_Ident) && T(1).kind == T_Colon) {
        of = Member(in, i_, Cur().pos);
        Next(), Next();
      } else {
        of = in ? Component(in, index) : 0;
      }
      ExprId e = ParsePattern(of, PatCtx::Case);
      if (e) scratch_.push_back(e);
      if (Eat(T_Comma)) continue;
      if (Is(T_RParen) || i_ != at || Is(T_Semi) || Is(T_RBrace) || AtBoundary()) break;
      SkipOne();
    }
    Expect(T_RParen);
  }
  if (Is(T_LBrace)) {
    parts = true;
    Next();
    while (!AtEnd() && !Is(T_RBrace) && !AtBoundary()) {
      uint32_t at = i_, from = Cur().pos;
      ExprId m = in;
      while (Is(T_Ident) && (T(1).kind == T_Colon || T(1).kind == T_Dot)) {  // Name: or A.B:
        m = Member(m, i_, from);
        Next();
        if (Eat(T_Colon)) break;
        Next();
      }
      ExprId e = ParsePattern(m, PatCtx::Case);
      if (e) scratch_.push_back(e);
      if (Eat(T_Comma)) continue;
      if (Is(T_RBrace) || Is(T_Semi) || Is(T_RParen)) break;
      if (i_ == at) SkipOne();
      else Error();
    }
    Expect(T_RBrace);
  }
  if (parts) {
    List l = Take(base);
    E(node).kind = ExprKind::Other, E(node).a = 0, E(node).args = l;
  }
  if (IsDesignator(i_)) {
    DeclId d = NewLocal(i_, type, type ? 0 : input);
    D(d).span.pos = start;
    Next();
    EndDecl(d);
  }
  return End(node);
}

ExprId Parser::ParseDesignation(ExprId input) {  // behind "var"
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  ExprId e = New(ExprKind::Other, Cur().pos);
  if (Is(T_LParen)) {
    Next();
    for (int index = 0; !AtEnd() && !Is(T_RParen); index++) {
      if (!Is(T_LParen) && !Is(T_Ident)) break;
      ParseDesignation(input ? Component(input, index) : 0);
      if (!Eat(T_Comma)) break;
    }
    Expect(T_RParen);
    if (IsDesignator(i_)) NewLocal(i_, 0, input), Next();
  } else if (Is(T_Ident)) {
    DeclId d = NewLocal(i_, 0, input);
    E(e).decl = d;
    Next();
    EndDecl(d);
  } else {
    Error();
  }
  return End(e);
}

ExprId Parser::ParseSwitchExpr(ExprId a, uint32_t start) {  // at "switch"
  Next(), Next();
  size_t base = scratch_.size();
  std::vector<uint32_t> tests;  // the patterns and guards
  uint32_t from = Cur().pos;
  while (!AtEnd() && !Is(T_RBrace) && !AtBoundary()) {
    uint32_t at = i_;
    ScopeState s = OpenScope();
    if (ExprId p = ParsePattern(a, PatCtx::Case)) tests.push_back(p);
    if (Is(T_Ident) && IsKw(K_when)) {
      Next();
      if (ExprId g = ParseExpr(P_Cond)) tests.push_back(g);
    }
    if (Expect(T_FatArrow)) {
      ExprId e = ParseExpr();
      if (e) scratch_.push_back(e);
    }
    CloseScope(s, PrevEnd());
    if (Eat(T_Comma)) continue;
    if (Is(T_RBrace) || Is(T_Semi)) break;
    if (i_ == at) SkipOne();
    else Error();
  }
  Expect(T_RBrace);
  List l = Take(base);
  ExprId b = 0;
  if (!tests.empty()) {
    b = New(ExprKind::Other, from);
    End(b);
    scratch_.insert(scratch_.end(), tests.begin(), tests.end());
    List t = Take(base);
    E(b).args = t;
  }
  ExprId e = New(ExprKind::Switch, start);
  E(e).a = a, E(e).b = b, E(e).args = l;
  return End(e);
}

// ---------------------------------------------------------------- queries
bool Parser::QueryKw(uint32_t i) const {
  if (toks_[i].kind != T_Ident) return false;
  switch (toks_[i].kw) {
    case K_from: case K_where: case K_select: case K_group: case K_into: case K_orderby: case K_join: case K_let:
    case K_on: case K_equals: case K_by: case K_ascending: case K_descending:
      return true;
  }
  return false;
}

bool Parser::QueryAhead() {
  const Token& n = T(1);
  if (n.kind != T_Ident && n.kind != T_Keyword && n.kind != T_LParen) return false;
  if (n.kind == T_Ident && Reserved(T(2), K_in)) return true;
  uint32_t e = ScanType(i_ + 1).end;
  return e && toks_[e].kind == T_Ident && Reserved(toks_[e + 1], K_in);
}

ExprId Parser::ParseQuery() {
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  uint32_t start = Cur().pos;
  ScopeState scope = OpenScope();
  query_++;
  size_t base = scratch_.size();  // what the result is made of
  size_t live = locals_.size();   // the range variables since the last "into"
  bool group = false;
  ExprId source = 0;
  auto clause = [&] {  // what an expression declares stays in its clause
    ScopeState s = OpenScope();
    ExprId e = ParseExpr();
    CloseScope(s, PrevEnd());
    return e;
  };
  // from / join: [type] name in source
  auto range = [&] {
    Next();
    TypeId type = 0;
    if (!(Is(T_Ident) && Reserved(T(1), K_in))) type = ParseType();
    DeclId d = kNone;
    if (Is(T_Ident)) d = NewLocal(i_, type, 0, F_Readonly), Next();
    else Error();
    if (Reserved(Cur(), K_in)) Next();
    else Error();
    ExprId element = New(ExprKind::Element, PrevEnd());
    source = clause();
    E(element).a = source;
    if (d != kNone) D(d).init = element;
    return d;
  };
  auto finish = [&] {  // the value of the query so far
    List l = Take(base);
    ExprId e = New(group ? ExprKind::Other : ExprKind::Array, start);
    E(e).args = l;
    return End(e);
  };
  ExprId result = 0;
  size_t vars = 1;       // range variables
  bool ordered = false;  // the last clause was an orderby
  range();
  while (!AtEnd() && QueryKw(i_)) {
    uint8_t kw = Cur().kw;
    uint32_t at = i_;
    const bool wasOrdered = ordered;
    ordered = kw == K_orderby, vars += kw == K_from || kw == K_let || kw == K_join;
    if (kw == K_from) {
      range();
    } else if (kw == K_let) {
      Next();
      if (Is(T_Ident)) {
        DeclId d = NewLocal(i_, 0, 0, F_Readonly);
        Next();
        if (Expect(T_Eq)) {
          ExprId e = clause();
          D(d).init = e;
        }
      } else {
        Error();
      }
    } else if (kw == K_where) {
      Next();
      clause();
    } else if (kw == K_orderby) {
      do {
        Next();
        clause();
        if (IsKw(K_ascending) || IsKw(K_descending)) Next();
      } while (Is(T_Comma));
    } else if (kw == K_join) {
      size_t local = locals_.size();
      range();
      ExprId joined = source;
      size_t localEnd = locals_.size();
      if (IsKw(K_on)) Next(), clause();
      else Error();
      if (IsKw(K_equals)) Next(), clause();
      else Error();
      if (Is(T_Ident) && IsKw(K_into)) {
        EndLocals(local, localEnd, PrevEnd());
        Next();
        if (Is(T_Ident)) NewLocal(i_, 0, joined, F_Readonly), Next();
        else Error();
      }
    } else if (kw == K_select || kw == K_group) {
      Next();
      ExprId e = clause();
      if (e) scratch_.push_back(e);
      group = kw == K_group;
      if (group) {
        if (IsKw(K_by)) {
          Next();
          ExprId k = clause();
          if (k) scratch_.push_back(k);
        } else {
          Error();
        }
      }
      result = finish();
      if (wasOrdered && !group && vars == 1 && e && E(e).kind == ExprKind::Name) E(result).op = Op::Other;
      vars = 1;
      if (!(Is(T_Ident) && IsKw(K_into))) break;
      // a continuation: only the new name is left
      EndLocals(live, locals_.size(), PrevEnd());
      live = locals_.size();
      Next();
      group = false;
      ExprId element = New(ExprKind::Element, PrevEnd());
      E(element).a = result;
      if (Is(T_Ident)) NewLocal(i_, 0, element, F_Readonly), Next();
      else Error();
      result = 0;
    } else {
      break;  // on, equals, by, ascending without what they belong to
    }
    if (i_ == at) break;
  }
  query_--;
  if (!result) Error(), result = finish();
  CloseScope(scope, PrevEnd());
  return result;
}

}  // namespace lang::cs
