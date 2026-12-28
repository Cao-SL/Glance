// C / C++ expressions.
#include "parser.h"

namespace lang::cpp {

// ---------------------------------------------------------------- nodes
ExprId Parser::New(ExprKind k, uint32_t start) {
  Expr& e = u_.exprs.emplace_back();
  e.kind = k;
  e.span.pos = start;
  return (ExprId)u_.exprs.size() - 1;
}

ExprId Parser::Name(const Token& t) {
  ExprId e = New(ExprKind::Name, t.pos);
  Expr& x = E(e);
  x.name = t.aux, x.nameSpan = x.span = SpanOf(t);
  AddRef(RefKind::Expr, x.nameSpan, e);
  return e;
}

ExprId Parser::Named(ExprKind k) {
  ExprId e = New(k, Cur().pos);
  E(e).name = Cur().aux, E(e).nameSpan = E(e).span = SpanOf(Cur());
  AddRef(RefKind::Expr, SpanOf(Cur()), e);
  Next();
  return e;
}

ExprId Parser::Member(ExprId a, Atom name, Span nameSpan, Op op, uint32_t start) {
  ExprId e = New(a ? ExprKind::Member : ExprKind::Name, start);
  Expr& x = E(e);
  x.a = a, x.name = name, x.nameSpan = nameSpan, x.op = op;
  x.span = Between(start, nameSpan.len ? nameSpan.end() : PrevEnd());
  AddRef(RefKind::Expr, nameSpan, e);
  return e;
}

ExprId Parser::Literal(Lit l) {
  const Token& t = Cur();
  ExprId e = New(ExprKind::Literal, t.pos);
  E(e).lit = l;
  if ((l == Lit::String || l == Lit::Number) && t.len <= 64) {
    Atom a = in_.Str(Text(i_));
    E(e).name = a;
  }
  Next();
  return End(e);
}

ExprId Parser::Op1(ExprKind k, Op op, ExprId a, uint32_t start) {
  ExprId e = New(k, start);
  E(e).op = op, E(e).a = a;
  return End(e);
}

ExprId Parser::TypeValue(ExprKind k, uint32_t start, TypeId t) {
  ExprId e = New(k, start);
  E(e).type = t;
  return End(e);
}

// What is nested too deeply: the names in it, up to the end of the expression.
ExprId Parser::FlattenExpr() {
  ExprId e = New(ExprKind::Other, Cur().pos);
  size_t base = scratch_.size();
  Error();
  while (!AtEnd()) {
    uint8_t k = Kind();
    if (k == T_Comma || k == T_Semi || k == T_RParen || k == T_RBracket || k == T_RBrace) break;
    uint32_t z = i_ + 1;
    if (k == T_LParen || k == T_LBracket || k == T_LBrace) z = std::min(std::max(Behind(i_), i_ + 1), limit_);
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
    case T_Spaceship: return op = Op::Other, P_Spaceship;
    case T_Shl: return op = Op::Arith, P_Shift;
    case T_Plus: case T_Minus: return op = Op::Arith, P_Add;
    case T_Star: case T_Slash: case T_Percent: return op = Op::Arith, P_Mul;
    case T_DotStar: case T_ArrowStar: return op = Op::Other, P_PtrMem;
  }
  return 0;
}

ExprId Parser::ParseExpr(int minPrec) {
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  if (cancel_ && Cancelled()) return i_ = limit_, 0;
  uint32_t start = Cur().pos;
  ExprId l = ParseUnary();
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
    ExprId r = Is(T_LBrace) ? ParseBraces() : ParseExpr(P_Assign);
    ExprId e = New(ExprKind::Assign, start);
    E(e).op = op, E(e).a = l, E(e).b = r;
    return End(e);
  };
  for (;;) {
    const Token& t = Cur();
    switch (t.kind) {
      case T_Comma: {
        if (minPrec > P_Comma) return l;
        Next();
        ExprId r = Is(T_Ellipsis) ? 0 : ParseExpr(P_Assign);
        if (!r) Eat(T_Ellipsis);
        l = binary(Op::Comma, r);
        continue;
      }
      case T_Eq: case T_OpAssign:
        if (minPrec > P_Assign) return l;
        l = assign(t.kind == T_Eq ? Op::None : Op::Arith);
        continue;
      case T_Question: {
        if (minPrec > P_Assign) return l;
        Next();
        ExprId b = Is(T_Colon) ? 0 : ParseExpr(P_Comma), c = 0;
        if (Expect(T_Colon)) c = ParseExpr(P_Assign);
        ExprId e = New(ExprKind::Cond, start);
        E(e).a = l, E(e).b = b, E(e).c = c;
        l = End(e);
        continue;
      }
    }
    Op op = Op::None;
    int p = Precedence(t.kind, op);
    if (!p) return l;
    if (t.kind == T_Gt && Adjacent(i_)) {  // >> >>=
      uint8_t k = T(1).kind;
      if (k == T_Ge) {
        if (minPrec > P_Assign) return l;
        Next();
        l = assign(Op::Arith);
        continue;
      }
      if (k == T_Gt) p = P_Shift, op = Op::Arith;
      if (p < minPrec) return l;
      if (k == T_Gt) Next();
    }
    if (p < minPrec) return l;
    Next();
    if (Is(T_Ellipsis)) {  // (xs + ...), (xs + ... + 1)
      Next();
      l = binary(op, 0);
      continue;
    }
    uint32_t at = i_;
    ExprId r = ParseExpr(p + 1);
    if (!r && i_ == at) Error();
    l = binary(op, r);
  }
}

// ---------------------------------------------------------------- unary operators and casts
bool Parser::CanStartExpr(uint32_t i) const {
  const Token& t = toks_[i];
  switch (t.kind) {
    case T_Ident: case T_Number: case T_String: case T_Char: case T_LParen: case T_Tilde: case T_Bang: case T_Star: case T_Amp:
    case T_Minus: case T_Plus: case T_PlusPlus: case T_MinusMinus: case T_ColonColon: case T_LBracket: case T_LBrace: case T_AndAnd:
      return true;
    case T_Keyword:
      switch (t.kw) {
        case K_this: case K_new: case K_delete: case K_sizeof: case K_alignof: case K_nullptr: case K_true: case K_false:
        case K_static_cast: case K_reinterpret_cast: case K_const_cast: case K_dynamic_cast: case K_typeid: case K_noexcept:
        case K_co_await: case K_requires: case K_operator: case K_decltype: case K_typename: case K___alignof: case K__Alignof:
        case K___alignof__: case K__Generic: case K___extension__: case K_throw: case K_auto:
          return true;
      }
      return IsPrimKw(t.kw);
  }
  return false;
}

// At '(': does it hold a type and nothing else?
bool Parser::TypeInParens(uint32_t open) {
  Scan s = ScanType(open + 1, true);
  if (!s.end || toks_[s.end].kind != T_RParen || s.end >= limit_) return false;
  if (s.certain || s.pointer) return true;
  if (!s.dotted && IsLocalVar(toks_[s.name].aux)) return false;
  return s.generic || (Hint(toks_[s.name].aux) & (N_Type | N_Used)) != 0;
}

bool Parser::IsCast() {
  Scan s = ScanType(i_ + 1, true);
  if (!s.end || toks_[s.end].kind != T_RParen || s.end >= limit_) return false;
  uint32_t k = s.end + 1;
  const Token& n = toks_[k];
  if (!CanStartExpr(k) || k >= limit_) return false;
  if (n.kind == T_LParen && toks_[k + 1].kind == T_RParen) return false;  // (decltype(a)::max)()
  if (n.kw && n.kind != T_Keyword && n.kind != T_Ident && n.kind != T_Bang && n.kind != T_Tilde) return false;  // (a) and b
  if (s.certain || s.pointer) return n.kind != T_AndAnd;
  Atom a = toks_[s.name].aux;
  if (!s.dotted && IsLocalVar(a)) return false;
  std::string_view name = Text(s.name);
  bool known = s.generic || (Hint(a) & (N_Type | N_Used));
  bool likely = known || (name[0] >= 'A' && name[0] <= 'Z' && !(Hint(a) & N_Var)) || name.ends_with("_t");
  switch (n.kind) {
    case T_LBrace: return known || likely;
    case T_LBracket: return known && LambdaAhead();
    case T_LParen: return likely && toks_[k + 1].kind != T_RParen;
    case T_AndAnd: return false;
    case T_PlusPlus: case T_MinusMinus: return likely && CanStartExpr(k + 1) && toks_[k + 1].kind != T_LBrace;
    case T_Star: case T_Amp: case T_Minus: case T_Plus:
      if (known) return true;
      return likely && Adjacent(s.end) && Adjacent(k);  // (DWORD)-1, but (MAX) - 1
  }
  return true;
}

ExprId Parser::ParseUnary() {
  const Token &t = Cur(), &n = T(1);
  uint32_t start = t.pos;
  switch (t.kind) {
    case T_AndAnd:  // &&label
      if (n.kind != T_Ident || t.kw) break;
      Next();
      return Op1(ExprKind::Unary, Op::Other, Named(ExprKind::Label), start);
    case T_Plus: case T_Minus: case T_Tilde: case T_PlusPlus: case T_MinusMinus: case T_Bang: case T_Amp: case T_Star: {
      Deep deep(*this);
      if (deep.over) return FlattenExpr();
      Next();
      ExprId a = ParseUnary();
      if (!a) Error();
      if (t.kind == T_Star) return Op1(ExprKind::Element, Op::Other, a, start);
      return Op1(ExprKind::Unary, t.kind == T_Bang ? Op::Not : t.kind == T_Amp ? Op::Other : Op::Arith, a, start);
    }
    case T_ColonColon:
      if (Res(n, K_new) || Res(n, K_delete)) {
        Next();
        return ParseUnary();
      }
      break;
    case T_LParen:
      if (IsCast()) {
        Deep deep(*this);
        if (deep.over) return FlattenExpr();
        Next();
        TypeId ty = ParseType();
        Expect(T_RParen);
        ExprId a = Is(T_LBrace) ? ParseBraces() : ParseUnary();
        ExprId e = New(ExprKind::Cast, start);
        E(e).a = a, E(e).type = ty;
        End(e);
        return ParsePostfix(e, start);  // (T){1}.x
      }
      break;
    case T_Keyword: {
      switch (t.kw) {
        case K_sizeof: case K_alignof: case K___alignof: case K__Alignof: case K___alignof__: {
          Deep deep(*this);
          if (deep.over) return FlattenExpr();
          Next();
          Eat(T_Ellipsis);
          TypeId ty = 0;
          ExprId a = 0;
          if (Is(T_LParen) && TypeInParens(i_) && toks_[Behind(i_)].kind != T_LBrace) {
            Next();
            ty = ParseType();
            Expect(T_RParen);
          } else {
            a = ParseUnary();
          }
          ExprId e = New(ExprKind::Literal, start);
          E(e).lit = Lit::Number, E(e).type = ty, E(e).a = a;
          return End(e);
        }
        case K_co_await: {
          Deep deep(*this);
          if (deep.over) return FlattenExpr();
          Next();
          return Op1(ExprKind::Await, Op::None, ParseUnary(), start);
        }
        case K_throw: case K_co_yield: {
          Next();
          size_t base = scratch_.size();
          if (ExprId a = Is(T_LBrace) ? ParseBraces() : CanStartExpr(i_) ? ParseExpr(P_Assign) : 0) scratch_.push_back(a);
          ExprId e = New(ExprKind::Other, start);
          List l = Take(base);
          E(e).args = l;
          return End(e);
        }
        case K_delete: {
          Deep deep(*this);
          if (deep.over) return FlattenExpr();
          Next();
          if (Is(T_LBracket) && T(1).kind == T_RBracket) Next(), Next();
          ExprId a = ParseUnary(), e = New(ExprKind::Other, start);
          List l = One(a);
          E(e).args = l;
          return End(e);
        }
        case K_new: return ParsePostfix(ParseNew(start), start);
        case K___extension__: {
          Deep deep(*this);
          if (deep.over) return FlattenExpr();
          Next();
          return ParseUnary();
        }
      }
      break;
    }
  }
  return ParsePrimary();
}

// ---------------------------------------------------------------- names
ExprId Parser::ParseOperatorName(ExprId a, Op op, uint32_t start) {  // at "operator"
  bool conv;
  uint32_t z = ScanOperator(i_, conv), at = i_;
  Dtor d;
  d.name = d.first = i_, d.after = std::max(z, i_ + 1), d.kind = conv ? 3 : 2;
  Span span;
  Atom name = DtorName(d, span);
  if (Text(span) != u_.atoms[name]) span = Span();
  if (conv) ParseDtorName(d);
  i_ = std::min(d.after, limit_);
  if (i_ == at) Next();
  ExprId e = Member(a, name, span, op, start);
  return End(e);
}

ExprId Parser::MemberName(ExprId a, Op op, uint32_t start) {  // behind . -> or ::
  if (Res(Cur(), K_template)) Next();
  if (Is(T_Tilde)) {
    Next();
    if (Is(T_Keyword) && (IsPrimKw(Cur().kw) || IsKw(K_decltype))) {
      ParseType(false);
      return End(Member(a, 0, Span(), op, start));
    }
    if (!Is(T_Ident)) return Error(), a;
    uint32_t tilde = toks_[i_ - 1].pos;
    Atom name = in_.Str("~" + string(Text(i_)));
    Span s = Adjacent(i_ - 1) ? Between(tilde, Cur().end()) : Span();
    Next();
    ExprId e = End(Member(a, name, s, op, start));
    if (Is(T_Lt) && IsArgs(i_)) ParseArgList();
    return e;
  }
  if (Res(Cur(), K_operator)) return ParseOperatorName(a, op, start);
  if (!Is(T_Ident)) {
    Error();
    return a;
  }
  if (!a && op == Op::None)  // NAMESPACE_MACRO name
    while ((T(1).kind == T_Ident || Res(T(1), K_operator)) && !(T(1).flags & TF_NewLine) && (IsPrefix(Cur().kw) || Caps(i_))) NameAt(i_), Next();
  if (Res(Cur(), K_operator)) return ParseOperatorName(a, op, start);
  ExprId e = Member(a, Cur().aux, SpanOf(Cur()), op, start);
  Next();
  if (Is(T_Lt) && IsArgs(i_)) {
    List l = ParseArgList();
    E(e).targs = l;
    End(e);
  }
  return e;
}

ExprId Parser::ParseIdExpr() {
  uint32_t start = Cur().pos;
  ExprId e = 0;
  if (Is(T_ColonColon)) {
    Next();
    e = MemberName(0, Op::Range, start);
    if (!e) return 0;
  } else if (Is(T_Ident) || Res(Cur(), K_operator)) {
    e = MemberName(0, Op::None, start);
  } else {
    return 0;
  }
  while (Is(T_ColonColon)) {
    const Token& n = T(1);
    if (n.kind != T_Ident && n.kind != T_Tilde && !Res(n, K_template) && !Res(n, K_operator)) {
      Next();
      Error();
      break;
    }
    Next();
    e = MemberName(e, Op::Range, start);
  }
  return e;
}

// ---------------------------------------------------------------- primary expressions
ExprId Parser::ParsePrimary() {
  const Token &t = Cur(), &n = T(1);
  uint32_t start = t.pos;
  ExprId e = 0;
  switch (t.kind) {
    case T_Ident: case T_ColonColon:
      e = ParseIdExpr();
      break;
    case T_Number: e = Literal(Lit::Number); break;
    case T_Char: e = Literal(Lit::Char); break;
    case T_String:
      e = Literal(Lit::String);
      for (;;) {  // "a" "b" MACRO "c"
        if (Is(T_String)) Next();
        else if (Is(T_Ident) && T(1).kind == T_LParen) {
          uint8_t b = toks_[Behind(i_ + 1)].kind;
          if (b != T_String && b != T_RParen && b != T_Comma && b != T_Semi) break;
          NameAt(i_), Next();
          ParseMacroArgs();
        } else if (Is(T_Ident) && (!(Cur().flags & TF_NewLine) || T(1).kind == T_String)) NameAt(i_), Next();
        else break;
      }
      End(e);
      break;
    case T_LParen: {
      if (n.kind == T_LBrace) {  // ({ ... })
        Deep deep(*this);
        if (deep.over) return FlattenExpr();
        Next();
        e = New(ExprKind::Other, start);
        ParseBlock();
        Expect(T_RParen);
        End(e);
        break;
      }
      Next();
      if (Is(T_Ellipsis)) {  // (... + xs)
        Next();
        Op op = Op::None;
        Precedence(Kind(), op);
        if (Is(T_Gt) && Adjacent(i_) && T(1).kind == T_Gt) Next();
        Next();
        ExprId a = ParseExpr(P_Assign);
        e = New(ExprKind::Binary, start);
        E(e).op = op, E(e).b = a;
      } else {
        e = ParseExpr(P_Comma);
        if (!e) e = New(ExprKind::Other, start);
      }
      if (!Eat(T_RParen)) {
        Error();
        uint32_t z = kNone;
        for (uint32_t k = i_; k < limit_ && k < i_ + 32; k++) {
          uint8_t c = toks_[k].kind;
          if (c == T_RParen) z = k;
          if (c == T_RParen || c == T_LParen || c == T_Semi || c == T_LBrace || c == T_RBrace) break;
        }
        while (z != kNone && i_ < z) SkipOne();
        Eat(T_RParen);
      }
      break;
    }
    case T_LBracket:
      if (LambdaAhead()) {
        e = ParseLambda();
        break;
      }
      return 0;
    case T_LBrace: return ParseBraces();
    case T_Keyword:
      switch (t.kw) {
        case K_true: case K_false: e = Literal(Lit::Bool); break;
        case K_nullptr: e = Literal(Lit::Null); break;
        case K_this:
          e = New(ExprKind::This, start);
          Next();
          End(e);
          break;
        case K_static_cast: case K_reinterpret_cast: case K_const_cast: case K_dynamic_cast: {
          Next();
          TypeId ty = 0;
          ExprId a = 0;
          if (Expect(T_Lt)) {
            ty = ParseType();
            Expect(T_Gt);
          }
          if (Expect(T_LParen)) {
            a = ParseExpr(P_Comma);
            Expect(T_RParen);
          }
          e = New(ExprKind::Cast, start);
          E(e).a = a, E(e).type = ty;
          End(e);
          break;
        }
        case K_typeid: case K_noexcept: {
          Next();
          TypeId ty = 0;
          size_t base = scratch_.size();
          if (Is(T_LParen)) {
            bool type = t.kw == K_typeid && TypeInParens(i_);
            Next();
            if (type) ty = ParseType();
            else if (ExprId a = ParseExpr(P_Comma)) scratch_.push_back(a);
            Expect(T_RParen);
          }
          e = New(t.kw == K_typeid ? ExprKind::Other : ExprKind::Unary, start);
          List l = Take(base);
          E(e).args = l, E(e).type = ty;
          if (t.kw == K_noexcept) E(e).op = Op::Not;
          End(e);
          break;
        }
        case K_requires: e = ParseRequires(); break;
        case K_operator: e = ParseIdExpr(); break;
        case K__Generic: {
          e = New(ExprKind::Other, start);
          Next();
          if (Is(T_LParen)) {
            uint32_t z = Behind(i_);
            size_t base = scratch_.size();
            Next();
            for (bool first = true; !AtEnd() && !Is(T_RParen) && i_ < z; first = false) {
              uint32_t at = i_;
              if (!first) {
                if (Res(Cur(), K_default)) Next();
                else ParseType();
                Eat(T_Colon);
              }
              if (ExprId a = ParseExpr(P_Assign)) scratch_.push_back(a);
              if (!Eat(T_Comma) && i_ == at) break;
            }
            List l = Take(base);
            E(e).args = l;
            Expect(T_RParen);
          }
          End(e);
          break;
        }
        case K___pragma: case K__Pragma: case K___declspec: case K___attribute__: {
          uint32_t at = i_;
          ParseAttributes();
          if (i_ == at) Next();
          Deep deep(*this);
          if (deep.over) return FlattenExpr();
          return CanStartExpr(i_) ? ParseUnary() : New(ExprKind::Other, start);
        }
        default: {
          bool type = IsPrimKw(t.kw) || t.kw == K_typename || t.kw == K_decltype || t.kw == K_auto || t.kw == K_struct || t.kw == K_enum ||
                      t.kw == K_const || t.kw == K_union || t.kw == K_class || t.kw == K_typeof || t.kw == K___typeof__ || t.kw == K_volatile;
          if (!type) return Error(), 0;
          uint32_t at = i_;
          TypeId ty = ParseType(false);
          if (i_ == at) return Error(), 0;
          if (Is(T_LParen) || Is(T_LBrace)) {  // int(x), typename T::x{...}
            ExprId a = 0;
            List l;
            if (Is(T_LBrace)) {
              a = ParseBraces();
            } else {
              Next();
              size_t base = scratch_.size();
              l = ParseArgs(T_RParen);
              scratch_.resize(base);
              if (l.count) a = u_.lists[l.first];
            }
            e = New(ExprKind::Cast, start);
            E(e).a = a, E(e).type = ty;
            if (l.count > 1) E(e).args = l;
            End(e);
          } else {
            while (Is(T_Star) || Is(T_Amp) || Res(Cur(), K_const)) {  // a type in the arguments of a macro
              bool c = Is(T_Keyword), p = Is(T_Star);
              if (!c && CanStartExpr(i_ + 1) && T(1).kind != T_Star) break;
              Next();
              if (!c && ty) ty = Wrap(p ? TypeKind::Pointer : TypeKind::Ref, ty, start);
            }
            e = TypeValue(ExprKind::Typeof, start, ty);
          }
        }
      }
      break;
    default: return Error(), 0;
  }
  return e ? ParsePostfix(e, start) : 0;
}

ExprId Parser::ParsePostfix(ExprId e, uint32_t start) {
  for (;;) {
    const Token& t = Cur();
    switch (t.kind) {
      case T_LParen: {
        Deep deep(*this);
        if (deep.over) {
          uint32_t z = Behind(i_);
          Error();
          Names(i_, z);
          i_ = z;
          continue;
        }
        Next();
        List l = ParseArgs(T_RParen);
        ExprId c = New(ExprKind::Call, start);
        E(c).a = e, E(c).args = l;
        e = End(c);
        continue;
      }
      case T_LBracket: {
        Next();
        List l = ParseArgs(T_RBracket);
        ExprId c = New(ExprKind::Index, start);
        E(c).a = e, E(c).args = l;
        e = End(c);
        continue;
      }
      case T_Dot: case T_Arrow: {
        Next();
        uint32_t at = i_;
        e = MemberName(e, t.kind == T_Arrow ? Op::Other : Op::None, start);
        if (i_ == at) return e;
        while (Is(T_ColonColon)) {  // p->Base::f()
          Next();
          at = i_;
          e = MemberName(e, Op::Range, start);
          if (i_ == at) return e;
        }
        continue;
      }
      case T_PlusPlus: case T_MinusMinus:
        if (t.flags & TF_NewLine) return e;  // MACRO, and a new statement
        Next();
        e = Op1(ExprKind::Unary, Op::Arith, e, start);
        continue;
      case T_LBrace: {  // T{...}
        const ExprKind k = E(e).kind;
        if ((k != ExprKind::Name && k != ExprKind::Member) || toks_[i_ - 1].kind == T_RParen || (t.flags & TF_NewLine)) return e;
        bool first = i_ >= 2 && (toks_[i_ - 2].kind == T_Semi || toks_[i_ - 2].kind == T_RBrace || toks_[i_ - 2].kind == T_LBrace);
        if (first && !Adjacent(i_ - 1)) return e;  // forever {
        ExprId b = ParseBraces();
        ExprId c = New(ExprKind::Call, start);
        List l = E(b).args;
        E(c).a = e, E(c).args = l;
        E(b).args = {};  // (they have one parent)
        e = End(c);
        continue;
      }
      case T_String:
        if (E(e).kind != ExprKind::Name && E(e).kind != ExprKind::Call) return e;  // PREFIX "text"
        while (Is(T_String) || (Is(T_Ident) && Caps(i_))) {
          if (Is(T_Ident)) NameAt(i_);
          Next();
        }
        End(e);
        continue;
    }
    return e;
  }
}

// Behind the opening bracket; eats the closing one.
List Parser::ParseArgs(uint8_t close) {
  size_t base = scratch_.size();
  while (!AtEnd() && !Is(close)) {
    uint32_t at = i_, start = Cur().pos;
    if (Eat(T_Comma)) continue;  // F(a,,b)
    ExprId a = 0;
    bool type = false;
    if (Is(T_Ident) || Is(T_ColonColon) || Is(T_Keyword)) {
      const Token& t = Cur();
      if (t.kind == T_Keyword ? IsPrimKw(t.kw) || t.kw == K_const || t.kw == K_struct || t.kw == K_enum || t.kw == K_union || t.kw == K_volatile ||
                                    t.kw == K_typename || t.kw == K_class || t.kw == K_auto
                              : T(1).kind == T_Star || T(1).kind == T_Lt || T(1).kind == T_Amp || T(1).kind == T_ColonColon) {
        Scan s = ScanType(i_, true);
        type = s.end && !s.weak && (s.certain || s.pointer) && (toks_[s.end].kind == T_Comma || toks_[s.end].kind == close);
        if (type) {
          TypeId ty = ParseType();
          i_ = std::max(i_, s.end);
          a = TypeValue(ExprKind::Typeof, start, ty);
        }
      }
    }
    if (!type) a = Is(T_LBrace) ? ParseBraces() : ParseExpr(P_Assign);
    if (Is(T_Ellipsis)) {
      Next();
      a = Op1(ExprKind::Spread, Op::None, a, start);
    }
    if (a) scratch_.push_back(a);
    if (Is(close)) break;
    if (Eat(T_Comma)) continue;
    if (Is(T_Semi) && close == T_RBracket) break;
    Error();
    while (!AtEnd() && !Is(T_Comma) && !Is(close)) {
      if (!quiet_ && (Is(T_Semi) || Is(T_RBrace) || Is(T_RParen) || Is(T_RBracket))) break;
      SkipOne();
    }
    if (!Is(T_Comma) || i_ == at) break;
  }
  Expect(close);
  return Take(base);
}

// { a, .b = c, [d] = e }
ExprId Parser::ParseBraces() {
  uint32_t start = Cur().pos;
  Deep deep(*this);
  if (deep.over) {
    uint32_t z = Behind(i_);
    Error();
    Names(i_, z);
    i_ = z;
    return New(ExprKind::Other, start);
  }
  ExprId e = New(ExprKind::Array, start);
  size_t base = scratch_.size();
  Next();
  while (!AtEnd() && !Is(T_RBrace)) {
    if (Eat(T_Comma)) continue;
    if (cancel_ && Cancelled()) break;
    uint32_t at = i_, from = Cur().pos;
    const Token& t = Cur();
    ExprId a = 0;
    if (scratch_.size() - base >= 64 && (t.kind == T_Number || t.kind == T_Char || t.kind == T_String) && (T(1).kind == T_Comma || T(1).kind == T_RBrace)) {
      Next();  // a table: its elements say no more than the first ones did
      continue;
    }
    auto value = [&]() -> ExprId { return Is(T_LBrace) ? ParseBraces() : ParseExpr(P_Assign); };
    if (t.kind == T_Dot && T(1).kind == T_Ident) {
      Next();
      a = Named(ExprKind::NamedArg);
      while (Is(T_Dot) && T(1).kind == T_Ident) Next(), NameAt(i_), Next();
      while (Is(T_LBracket)) {
        Next();
        size_t b = scratch_.size();
        ParseArgs(T_RBracket);
        scratch_.resize(b);
      }
      if (!Is(T_LBrace)) Expect(T_Eq);
      ExprId v = value();
      E(a).a = v;
      E(a).span.pos = from;
      End(a);
    } else if (t.kind == T_LBracket && !LambdaAhead()) {
      a = New(ExprKind::Other, from);
      size_t b = scratch_.size();
      while (Is(T_LBracket)) {
        Next();
        if (ExprId x = ParseExpr(P_Assign)) scratch_.push_back(x);
        if (Eat(T_Ellipsis)) ParseExpr(P_Assign);
        Expect(T_RBracket);
      }
      while (Is(T_Dot) && T(1).kind == T_Ident) Next(), NameAt(i_), Next();
      Eat(T_Eq);
      if (ExprId x = value()) scratch_.push_back(x);
      List l = Take(b);
      E(a).args = l;
      End(a);
    } else {
      a = value();
      if (Is(T_Ellipsis)) {
        Next();
        a = Op1(ExprKind::Spread, Op::None, a, from);
      }
    }
    if (a) scratch_.push_back(a);
    if (Is(T_RBrace)) break;
    if (Eat(T_Comma)) continue;
    const Token& p = toks_[i_ - 1];
    if (i_ > at && (Cur().flags & TF_NewLine) && (p.kind == T_RParen || p.kind == T_Ident || p.kind == T_RBrace) && CanStartExpr(i_)) continue;  // macros that make elements
    Error();
    if (Is(T_Semi) || Is(T_RParen) || Is(T_RBracket)) {
      SkipOne();
      continue;
    }
    if (i_ == at) SkipOne();
  }
  Expect(T_RBrace);
  List l = Take(base);
  E(e).args = l;
  return End(e);
}

ExprId Parser::ParseNew(uint32_t start) {
  Next();
  size_t base = scratch_.size();
  if (Is(T_LParen)) {
    uint32_t z = BehindPair(i_);
    const Token& n = toks_[z ? z : i_];
    if (z && (n.kind == T_Ident || n.kind == T_ColonColon || n.kind == T_LParen || (n.kind == T_Keyword && (IsPrimKw(n.kw) || n.kw == K_typename || n.kw == K_const || n.kw == K_struct || n.kw == K_decltype || n.kw == K_auto)))) {
      Next();
      List l = ParseArgs(T_RParen);
      for (uint32_t i = 0; i < l.count; i++) scratch_.push_back(u_.lists[l.first + i]);
    }
  }
  TypeId ty = 0;
  uint32_t from = Cur().pos;
  if (Is(T_LParen)) {
    Next();
    ty = ParseType();
    Expect(T_RParen);
  } else {
    ty = ParseType(false);
    while (Is(T_Star) || Res(Cur(), K_const)) {
      bool p = Is(T_Star);
      Next();
      if (p && ty) ty = Wrap(TypeKind::Pointer, ty, from);
    }
  }
  while (Is(T_LBracket)) {
    Next();
    if (!Is(T_RBracket))
      if (ExprId x = ParseExpr(P_Comma)) scratch_.push_back(x);
    Expect(T_RBracket);
  }
  ExprId more = 0;
  if (scratch_.size() > base) {
    more = New(ExprKind::Other, from);
    List l = Take(base);
    E(more).args = l;
    End(more);
  }
  List args;
  if (Eat(T_LParen)) {
    args = ParseArgs(T_RParen);
  } else if (Is(T_LBrace)) {
    ExprId b = ParseBraces();
    args = E(b).args;
  }
  ExprId e = New(ExprKind::New, start);
  E(e).type = ty, E(e).args = args, E(e).b = more;
  return End(e);
}

// ---------------------------------------------------------------- lambdas, requires
bool Parser::LambdaAhead() const {  // at '['
  if (T(1).kind == T_LBracket || lexed_.c) return false;
  uint32_t k = i_;
  if (toks_[k].kind != T_LBracket) {  // (from IsCast: the '[' is behind the ')')
    while (k < limit_ && toks_[k].kind != T_LBracket) k++;
  }
  uint32_t z = BehindPair(k);
  if (!z) return false;
  const Token& n = toks_[z];
  if (n.kind == T_LParen || n.kind == T_LBrace || n.kind == T_Lt || n.kind == T_Arrow || n.kind == T_LBracket) return true;
  return n.kind == T_Keyword && (n.kw == K_mutable || n.kw == K_noexcept || n.kw == K_constexpr || n.kw == K_static || n.kw == K_consteval);
}

ExprId Parser::ParseLambda() {
  uint32_t start = Cur().pos;
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  ExprId lam = New(ExprKind::Lambda, start);
  DeclId fn = NewDecl(DeclKind::Function, F_Local, kNone, start);
  E(lam).decl = fn;
  DeclId saved = parent_;
  ScopeState scope = OpenScope();
  size_t base = scratch_.size();
  Next();
  while (!AtEnd() && !Is(T_RBracket)) {  // the captures
    uint32_t at = i_;
    if (Eat(T_Comma)) continue;
    while (Is(T_Amp) || Is(T_Star) || Is(T_Eq) || Is(T_Ellipsis)) Next();
    if (Res(Cur(), K_this)) {
      Next();
    } else if (Is(T_Ident)) {
      uint32_t tok = i_;
      if (T(1).kind == T_Eq || T(1).kind == T_LBrace || T(1).kind == T_LParen) {
        Next();
        ExprId v = 0;
        if (Is(T_LBrace)) {
          v = ParseBraces();
        } else if (Eat(T_LParen)) {
          v = ParseExpr(P_Assign);
          Expect(T_RParen);
        } else {
          Next();
          v = Is(T_LBrace) ? ParseBraces() : ParseExpr(P_Assign);
        }
        parent_ = fn;
        DeclId d = NewLocal(tok, 0, v);
        parent_ = saved;
        D(d).span = Between(toks_[tok].pos, PrevEnd());
      } else {
        scratch_.push_back(NameAt(i_));
        Next();
      }
      Eat(T_Ellipsis);
    }
    if (i_ == at) SkipOne();
  }
  Expect(T_RBracket);
  List l = Take(base);
  E(lam).args = l;
  size_t heads = heads_.size();
  if (Is(T_Lt)) {
    heads_.push_back(i_);
    SkipHead();
    if (Res(Cur(), K_requires)) SkipRequires();
    AttachHeads(fn, heads);
  }
  ParseAttributes();
  DeclId first = (DeclId)u_.decls.size();
  if (Is(T_LParen)) {
    size_t types = scratch_.size();
    ParseParams(fn, true);
    scratch_.resize(types);
    for (DeclId d = first; d < u_.decls.size(); d++)
      if (D(d).parent == fn && D(d).kind == DeclKind::Param && !D(d).type) D(d).lambda = lam;
  }
  for (;;) {
    uint32_t at = i_;
    ParseAttributes();
    if (Is(T_Keyword)) {
      if (IsKw(K_noexcept) || IsKw(K_throw)) {
        Next();
        if (Is(T_LParen)) ParseMacroArgs();
      } else if (IsKw(K_mutable) || IsKw(K_constexpr) || IsKw(K_consteval) || IsKw(K_static)) {
        Next();
      } else if (IsKw(K_requires)) {
        uint32_t k = i_;
        SkipRequires();
        uint32_t z = i_;
        i_ = k;
        Upto(z, [&] {
          Next();
          ParseExpr(P_OrOr);
        });
      }
    } else if (Is(T_Arrow)) {
      Next();
      TypeId r = ParseType();
      D(fn).type = r;
    } else if (Is(T_Ident) && (T(1).kind == T_LBrace || T(1).kind == T_Arrow || Res(T(1), K_noexcept) || Res(T(1), K_mutable))) {  // a macro
      NameAt(i_);
      Next();
    }
    if (i_ == at) break;
  }
  if (Is(T_LBrace)) FunctionBody(fn);
  else Error();
  EndDecl(fn);
  EndParams(fn, first, D(fn).span);
  D(fn).visible = D(fn).span;
  CloseScope(scope, PrevEnd());
  parent_ = saved;
  return End(lam);
}

ExprId Parser::ParseRequires() {  // requires (T a) { ... }
  uint32_t start = Cur().pos;
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  ExprId e = New(ExprKind::Other, start);
  ScopeState scope = OpenScope();
  size_t base = scratch_.size();
  Next();
  DeclId saved = parent_, fn = kNone;
  if (Is(T_LParen)) {
    fn = NewDecl(DeclKind::Function, F_Local | F_Implicit | F_NoBody, kNone, start);
    DeclId first = (DeclId)u_.decls.size();
    ParseParams(fn, true);
    scratch_.resize(base);
    parent_ = fn;
    for (DeclId d = first; d < u_.decls.size(); d++)
      if (D(d).parent == fn && D(d).kind == DeclKind::Param) MarkVar(D(d).name);
  }
  if (!Is(T_LBrace)) {  // requires C<T>: a nested one
    if (ExprId a = ParseExpr(P_OrOr)) scratch_.push_back(a);
  } else {
    Next();
    while (!AtEnd() && !Is(T_RBrace)) {
      uint32_t at = i_;
      if (Eat(T_Semi)) continue;
      if (Res(Cur(), K_typename)) {
        ParseType();
      } else if (Is(T_LBrace)) {
        Next();
        if (ExprId a = ParseExpr(P_Comma)) scratch_.push_back(a);
        Expect(T_RBrace);
        if (Res(Cur(), K_noexcept)) Next();
        if (Eat(T_Arrow)) ParseType(false);
      } else if (ExprId a = ParseExpr(P_Comma)) {
        scratch_.push_back(a);
      }
      if (!Eat(T_Semi)) Error();
      if (i_ == at) SkipOne();
    }
    Expect(T_RBrace);
  }
  if (fn != kNone) {
    EndDecl(fn);
    EndParams(fn, fn + 1, D(fn).span);
    D(fn).visible = D(fn).span;
  }
  parent_ = saved;
  CloseScope(scope, PrevEnd());
  List l = Take(base);
  E(e).args = l;
  return End(e);
}

}  // namespace lang::cpp
