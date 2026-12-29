// Java expressions.
#pragma optimize("s", on)
#include "parser.h"

namespace lang::java {

ExprId Parser::New(ExprKind k, uint32_t start) {
  Expr& e = u_.exprs.emplace_back();
  e.kind = k;
  e.span.pos = start;
  return (ExprId)u_.exprs.size() - 1;
}

ExprId Parser::Name(uint32_t tok) {
  const ExprId e = New(ExprKind::Name, toks_[tok].pos);
  Expr& x = E(e);
  x.name = toks_[tok].aux, x.nameSpan = x.span = SpanOf(toks_[tok]);
  AddRef(RefKind::Expr, tok, e);
  return e;
}

ExprId Parser::Member(ExprId a, uint32_t tok, uint32_t start) {
  const ExprId e = New(ExprKind::Member, start);
  Expr& x = E(e);
  x.a = a, x.name = toks_[tok].aux, x.nameSpan = SpanOf(toks_[tok]);
  x.span = Between(start, toks_[tok].end());
  AddRef(RefKind::Expr, tok, e);
  return e;
}

ExprId Parser::Literal(Lit l) {
  const ExprId e = New(ExprKind::Literal, Cur().pos);
  E(e).lit = l;
  if (l == Lit::Number && Cur().len <= 64) {
    const Atom a = in_.Str(text_.substr(Cur().pos, Cur().len));
    E(e).name = a;
  }
  Next();
  return End(e);
}

ExprId Parser::FlattenExpr() {
  const uint32_t start = Cur().pos;
  size_t base = scratch_.size();
  SkipOne();
  const ExprId e = New(ExprKind::Other, start);
  scratch_.resize(base);
  return End(e);
}

// ---------------------------------------------------------------- binary operators
ExprId Parser::ParseExpr(int minPrec) {
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  const uint32_t start = Cur().pos, first = i_;
  ExprId l = ParseUnary();
  if (!l && i_ == first) return 0;
  // (a loop for what binds to the left, a recursion for the right side)
  for (;;) {
    const Token& t = Cur();
    int prec = 0;
    uint32_t len = 1;  // tokens of the operator
    Op op = Op::Arith;
    uint8_t kind = t.kind;
    switch (kind) {
      case T_Eq: case T_OpAssign: prec = P_Assign; break;
      case T_Question: prec = P_Cond; break;
      case T_OrOr: prec = P_OrOr, op = Op::Logical; break;
      case T_AndAnd: prec = P_AndAnd, op = Op::Logical; break;
      case T_Bar: prec = P_Bar; break;
      case T_Caret: prec = P_Caret; break;
      case T_Amp: prec = P_Amp; break;
      case T_EqEq: case T_NotEq: prec = P_Equal, op = Op::Compare; break;
      case T_Lt: case T_Le: prec = P_Relation, op = Op::Compare; break;
      case T_Gt: {
        while (len < 3 && T(len).kind == T_Gt && Adjacent(i_ + len - 1)) len++;
        const uint8_t z = Adjacent(i_ + len - 1) ? T(len).kind : (uint8_t)T_End;
        if (z == T_Eq || z == T_EqEq) {
          if (z == T_EqEq) break;  // (no such thing)
          len++;
          prec = len == 2 ? P_Relation : P_Assign, op = Op::Compare;
        } else {
          prec = len == 1 ? P_Relation : P_Shift, op = len == 1 ? Op::Compare : Op::Arith, kind = len == 1 ? (uint8_t)T_Gt : (uint8_t)T_Shl;
        }
        break;
      }
      case T_Shl: prec = P_Shift; break;
      case T_Plus: case T_Minus: prec = P_Add; break;
      case T_Star: case T_Slash: case T_Percent: prec = P_Mul; break;
      case T_Keyword:
        if (t.kw == K_instanceof) prec = P_Relation;
        break;
    }
    if (!prec || prec < minPrec) return l;
    if (kind == T_Keyword) {
      Next();
      if (PatternAhead(i_)) {
        l = ParsePattern(l, 0, 0);
        E(l).span = Between(start, PrevEnd());
      } else {
        const ExprId e = New(ExprKind::Is, start);
        while (Reserved(Cur(), K_final)) Next();
        const TypeId ty = ParseType();
        E(e).a = l, E(e).type = ty;
        l = End(e);
      }
      continue;
    }
    for (uint32_t k = 0; k < len; k++) Next();
    if (prec == P_Assign) {
      const ExprId r = Is(T_LBrace) ? ParseArrayInit() : ParseExpr(P_Assign);
      const ExprId e = New(ExprKind::Assign, start);
      E(e).a = l, E(e).b = r;
      return End(e);
    }
    if (prec == P_Cond) {
      const ExprId yes = ParseExpr(P_Assign);
      Expect(T_Colon);
      const ExprId no = LambdaAhead() ? ParseLambda() : ParseExpr(P_Cond);
      const ExprId e = New(ExprKind::Cond, start);
      E(e).a = l, E(e).b = yes, E(e).c = no;
      return End(e);
    }
    const ExprId r = ParseExpr(prec + 1);
    if (!r) Error();
    const ExprId e = New(ExprKind::Binary, start);
    Expr& x = E(e);
    x.a = l, x.b = r, x.op = op;
    if (kind == T_OrOr) x.lit = Lit::Bool;
    if (op == Op::Arith) {
      static const char* const kText[] = {"+", "-", "*", "/", "%", "&", "", "|", "^"};  // from T_Plus on
      static_assert(T_Slash == T_Plus + 3 && T_Caret == T_Plus + 7);
      const int k = kind - T_Plus;
      if (!opAtoms_[kind]) {
        const char* s = kind == T_Shl ? "<<" : k < 6 ? kText[k] : kText[k + 1];
        const Atom a = in_.Str(s);
        opAtoms_[kind] = a;
      }
      x.name = opAtoms_[kind];
    }
    l = End(e);
  }
}

ExprId Parser::ParseUnary() {
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  const uint32_t start = Cur().pos;
  switch (Kind()) {
    case T_Bang: case T_Tilde: case T_Plus: case T_Minus: case T_PlusPlus: case T_MinusMinus: {
      const uint8_t k = Kind();
      Next();
      const ExprId a = ParseUnary();
      const ExprId e = New(ExprKind::Unary, start);
      E(e).op = k == T_Bang ? Op::Not : Op::Arith, E(e).a = a;
      if (k == T_PlusPlus || k == T_MinusMinus) E(e).lit = Lit::Number;  // writes to it
      return End(e);
    }
    case T_LParen:
      if (!LambdaAhead() && IsCast()) return ParseCast();
      break;
  }
  const ExprId e = ParsePrimary();
  return e ? ParsePostfix(e, start) : 0;
}

// ---------------------------------------------------------------- casts and lambdas
bool Parser::IsCast() {
  const uint32_t z = BehindPair(i_);
  if (!z || !CanStartExpr(z)) return false;
  uint32_t k = ScanAnnotations(i_ + 1);
  Scan s = ScanType(k);
  if (!s.end) return false;
  bool several = false;
  while (toks_[s.end].kind == T_Amp) {
    s = ScanType(ScanAnnotations(s.end + 1)), several = true;
    if (!s.end) return false;
  }
  if (s.end != z - 1) return false;
  const bool prim = IsPrim(toks_[k]) && s.end == k + 1;
  const uint8_t n = toks_[z].kind;
  if (!prim && (n == T_Plus || n == T_Minus || n == T_PlusPlus || n == T_MinusMinus)) return s.certain || (several && n != T_Plus && n != T_Minus);
  return true;
}

ExprId Parser::ParseCast() {
  const uint32_t start = Cur().pos;
  Next();
  TypeId t = ParseType();
  if (Is(T_Amp) && t) {
    const TypeId x = NewType(TypeKind::Intersection, Ty(t).span.pos);
    size_t base = scratch_.size();
    scratch_.push_back(t);
    while (Eat(T_Amp))
      if (const TypeId o = ParseType()) scratch_.push_back(o);
    List l = Take(base);
    Ty(x).args = l;
    EndType(x);
    t = x;
  }
  Expect(T_RParen);
  const ExprId a = LambdaAhead() ? ParseLambda() : ParseUnary();
  const ExprId e = New(ExprKind::Cast, start);
  E(e).type = t, E(e).a = a;
  return End(e);
}

bool Parser::LambdaAhead() const {
  if (Is(T_Ident)) return T(1).kind == T_Arrow;
  if (!Is(T_LParen)) return false;
  const uint32_t z = BehindPair(i_);
  return z && toks_[z].kind == T_Arrow;
}

ExprId Parser::ParseLambda() {
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  const uint32_t start = Cur().pos;
  const ExprId e = New(ExprKind::Lambda, start);
  const DeclId fn = NewDecl(DeclKind::Function, F_Local, kNone, start);
  E(e).decl = fn;
  const FnState s = EnterFn(fn);
  const ScopeState scope = OpenScope();
  const DeclId first = (DeclId)u_.decls.size();
  if (Is(T_Ident)) {
    const DeclId d = NewDecl(DeclKind::Param, F_Local, i_, start);
    D(d).lambda = e;
    Next();
    EndDecl(d);
  } else {
    Next();
    ParseParams(e);
  }
  const DeclId last = (DeclId)u_.decls.size();
  Expect(T_Arrow);
  const uint32_t body = Cur().pos;
  if (Is(T_LBrace)) {
    const std::vector<ExprId> yields = std::exchange(yields_, {});
    ParseBlock();
    yields_ = yields;
  } else if (const ExprId r = ParseExpr()) {
    rets_.push_back(r);
    E(e).op = Op::Other;  // its body is an expression
  }
  CloseScope(scope, PrevEnd());
  LeaveFn(s);
  D(fn).body = Between(body, PrevEnd());
  EndDecl(fn);
  D(fn).visible = D(fn).span;
  for (DeclId d = first; d < last; d++)
    if (D(d).kind == DeclKind::Param) D(d).visible = D(fn).span;
  return End(e);
}

// ---------------------------------------------------------------- primaries
ExprId Parser::TypeExpr(uint32_t start) {
  const TypeId t = ParseType();
  const ExprId e = New(ExprKind::Name, start);
  E(e).type = t;
  return End(e);
}

ExprId Parser::ParsePrimary() {
  const uint32_t start = Cur().pos;
  const Token& t = Cur();
  switch (t.kind) {
    case T_Number: return Literal(Lit::Number);
    case T_String: return Literal(Lit::String);
    case T_Char: return Literal(Lit::Char);
    case T_LParen: {
      if (LambdaAhead()) return ParseLambda();
      Next();
      const ExprId e = ParseExpr();
      if (!Is(T_RParen)) {
        Error();
        while (!AtEnd() && !Is(T_RParen) && !Is(T_Semi) && !Is(T_LBrace) && !Is(T_RBrace)) SkipOne();
      }
      Eat(T_RParen);
      return e ? e : End(New(ExprKind::Other, start));
    }
    case T_Ident: {
      if (T(1).kind == T_Arrow) return ParseLambda();
      if (TypeInExpr(i_)) return TypeExpr(start);
      const ExprId e = Name(i_);
      Next();
      return e;
    }
    case T_At:  // List<@A String>[]::new and the like begin with one now and then
      if (T(1).kind != T_Ident) return 0;
      ParseAnnotation();
      return ParsePrimary();
    case T_Keyword: break;
    default: return 0;
  }
  if (IsPrimKw(t.kw)) {
    // int.class, int[]::new
    if (T(1).kind == T_Dot || T(1).kind == T_LBracket || T(1).kind == T_ColonColon) return TypeExpr(start);
    return 0;
  }
  switch (t.kw) {
    case K_true: case K_false: return Literal(Lit::Bool);
    case K_null: return Literal(Lit::Null);
    case K_new: return ParseNew(0, start);
    case K_switch: return ParseSwitch(false);
    case K_this:
    case K_super: {
      const ExprId e = New(t.kw == K_this ? ExprKind::This : ExprKind::Base, start);
      E(e).nameSpan = SpanOf(t);
      if (T(1).kind == T_LParen) AddRef(RefKind::Expr, i_, e);
      Next();
      return End(e);
    }
  }
  return 0;
}

ExprId Parser::ParsePostfix(ExprId e, uint32_t start) {
  for (;;) {
    if (AtEnd()) return e;
    switch (Kind()) {
      case T_Dot: {
        const Token& n = T(1);
        if (n.kind == T_Ident) {
          // "foo." at the end of a line that is being written: the next line is a statement of its own
          if (n.flags & TF_NewLine && T(2).kind == T_Ident) {
            Next();
            Error();
            return e;
          }
          Next();
          e = Member(e, i_, start);
          Next();
        } else if (n.kind == T_Lt) {  // a.<T>f()
          Next();
          ScanType(i_ - 2);  // (marks the bracket)
          const List l = ParseTypeArgs();
          if (Is(T_Ident)) {
            e = Member(e, i_, start);
            Next();
          } else if (Reserved(Cur(), K_super) || Reserved(Cur(), K_this)) {
            break;
          } else {
            Error();
            return e;
          }
          E(e).targs = l;
        } else if (Reserved(n, K_this) || Reserved(n, K_super)) {
          const ExprId x = New(n.kw == K_this ? ExprKind::This : ExprKind::Base, start);
          Next();
          E(x).a = e, E(x).nameSpan = SpanOf(Cur());
          if (T(1).kind == T_LParen) AddRef(RefKind::Expr, i_, x);
          Next();
          e = End(x);
        } else if (Reserved(n, K_class)) {
          Next(), Next();
          const ExprId x = New(ExprKind::Typeof, start);
          E(x).a = e;
          E(x).type = E(e).type;
          e = End(x);
        } else if (Reserved(n, K_new)) {
          Next();
          e = ParseNew(e, start);
        } else {
          Next();
          Error();
          return e;
        }
        continue;
      }
      case T_LParen: {
        const ExprKind k = E(e).kind;
        if (k != ExprKind::Name && k != ExprKind::Member && k != ExprKind::This && k != ExprKind::Base) return e;
        if (E(e).op == Op::Other) return e;
        const ExprId x = New(ExprKind::Call, start);
        Next();
        const List l = ParseArgs();
        E(x).a = e, E(x).args = l, E(x).targs = E(e).targs;
        E(e).targs = {};
        e = End(x);
        continue;
      }
      case T_LBracket: {
        const ExprId x = New(ExprKind::Index, start);
        Next();
        size_t base = scratch_.size();
        if (!Is(T_RBracket))
          if (const ExprId k = ParseExpr()) scratch_.push_back(k);
        const List l = Take(base);
        if (!Expect(T_RBracket)) {
          while (!AtEnd() && !Is(T_RBracket) && !Is(T_Semi) && !Is(T_LBrace) && !Is(T_RBrace) && !Is(T_RParen)) SkipOne();
          Eat(T_RBracket);
        }
        E(x).a = e, E(x).args = l;
        e = End(x);
        continue;
      }
      case T_ColonColon: {
        Next();
        List l;
        if (Is(T_Lt)) {
          Token& lt = toks_[i_];
          if (!(lt.flags & (TF_Generic | TF_NotGeneric))) ScanType(i_ - 1);
          l = ParseTypeArgs();
        }
        const ExprId x = New(ExprKind::Member, start);
        E(x).a = e, E(x).op = Op::Other, E(x).targs = l;
        if (Is(T_Ident)) {
          E(x).name = Cur().aux, E(x).nameSpan = SpanOf(Cur());
          AddRef(RefKind::Expr, i_, x);
          Next();
        } else if (Reserved(Cur(), K_new)) {
          const Atom a = KwAtom(K_new);
          E(x).name = a, E(x).nameSpan = SpanOf(Cur());
          AddRef(RefKind::Expr, i_, x);
          Next();
        } else {
          Error();
        }
        e = End(x);
        continue;
      }
      case T_PlusPlus:
      case T_MinusMinus: {
        const ExprId x = New(ExprKind::Unary, start);
        Next();
        E(x).op = Op::Arith, E(x).a = e, E(x).lit = Lit::Number;
        e = End(x);
        continue;
      }
    }
    return e;
  }
}

List Parser::ParseArgs() {
  size_t base = scratch_.size();
  while (!AtEnd() && !Is(T_RParen)) {
    const uint32_t at = i_;
    if (const ExprId e = ParseExpr()) scratch_.push_back(e);
    if (i_ == at) {
      if (Is(T_Semi) || Is(T_RBrace) || Is(T_RBracket) || Is(T_LBrace)) break;
      if (!Is(T_Comma)) {
        SkipOne();
        continue;
      }
      Error();
    }
    if (Eat(T_Comma)) continue;
    if (Is(T_RParen)) break;
    Error();
    if (Is(T_Semi) || Is(T_RBrace) || Is(T_LBrace) || (Cur().flags & TF_NewLine && !CanStartExpr(i_))) break;
    if (!CanStartExpr(i_)) SkipOne();
  }
  Expect(T_RParen);
  return Take(base);
}

ExprId Parser::ParseArrayInit() {  // at '{'
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  const ExprId e = New(ExprKind::Array, Cur().pos);
  Next();
  size_t base = scratch_.size();
  while (!AtEnd() && !Is(T_RBrace)) {
    const uint32_t at = i_;
    if (const ExprId x = ParseInitValue()) scratch_.push_back(x);
    if (Eat(T_Comma)) continue;
    if (Is(T_RBrace)) break;
    Error();
    if (Is(T_Semi)) break;
    if (i_ == at) SkipOne();
  }
  Expect(T_RBrace);
  const List l = Take(base);
  E(e).args = l;
  return End(e);
}

// new T(...) { }, new T[n], outer.new T()
ExprId Parser::ParseNew(ExprId outer, uint32_t start) {  // at "new"
  Next();
  while (Is(T_At) && T(1).kind == T_Ident) ParseAnnotation();
  List targs;
  if (Is(T_Lt)) targs = ParseTypeArgs();
  if (!Is(T_Ident) && !IsPrim(Cur())) {
    Error();
    return outer ? outer : End(New(ExprKind::Other, start));
  }
  TypeId t = ParseType(false);
  const bool diamond = i_ >= 2 && toks_[i_ - 1].kind == T_Gt && toks_[i_ - 2].kind == T_Lt;
  while (Is(T_At) && T(1).kind == T_Ident) ParseAnnotation();
  if (Is(T_LBracket)) {
    const ExprId e = New(ExprKind::Array, start);
    ExprId size = 0;
    while (Is(T_LBracket) || (Is(T_At) && T(1).kind == T_Ident)) {
      if (Is(T_At)) {
        ParseAnnotation();
        continue;
      }
      Next();
      if (!Is(T_RBracket)) {
        const uint32_t at = Cur().pos;
        const ExprId x = ParseExpr();
        if (size && x) {
          const ExprId both = New(ExprKind::Other, at);
          size_t base = scratch_.size();
          scratch_.push_back(size), scratch_.push_back(x);
          const List l = Take(base);
          E(both).args = l;
          size = End(both);
        } else if (x) {
          size = x;
        }
      }
      Expect(T_RBracket);
      t = ArrayOf(t);
      if (t) EndType(t);
      if (AtEnd()) break;
    }
    E(e).type = t, E(e).b = size;
    if (Is(T_LBrace)) {
      const ExprId init = ParseArrayInit();
      E(e).args = E(init).args;
      E(init).args = {};
    }
    return End(e);
  }
  const ExprId e = New(ExprKind::New, start);
  E(e).a = outer, E(e).type = t, E(e).targs = targs;
  if (diamond) E(e).op = Op::Other;
  if (Eat(T_LParen)) {
    const List l = ParseArgs();
    E(e).args = l;
  } else {
    Error();
  }
  if (Is(T_LBrace)) {
    const DeclId d = NewDecl(DeclKind::Object, F_Local, kNone, start);
    E(e).decl = d;
    TypeCtx c{d, 0, DeclKind::Object, false};
    const std::vector<ExprId> yields = std::exchange(yields_, {});
    ParseBody(c);
    yields_ = yields;
    EndDecl(d);
  }
  return End(e);
}

// ---------------------------------------------------------------- switch and patterns
ExprId Parser::ParseSwitch(bool statement) {  // at "switch"
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  const uint32_t start = Cur().pos;
  Next();
  const ExprId on = Paren();
  const ExprId sw = New(ExprKind::Switch, start);
  E(sw).a = on;
  if (statement) E(sw).op = Op::Other;
  if (!Is(T_LBrace)) return Error(), End(sw);
  const size_t yields = yields_.size();
  if (!statement) switches_++;
  const ScopeState s = OpenScope();
  Next();
  auto label = [&] { return Reserved(Cur(), K_case) || (Reserved(Cur(), K_default) && (T(1).kind == T_Colon || T(1).kind == T_Arrow)); };
  while (!AtEnd() && !Is(T_RBrace) && !Cancelled()) {
    const uint32_t at = i_;
    const size_t labels = locals_.size();
    bool arrow = false;
    while (label()) {
      const bool def = IsKw(K_default);
      Next();
      if (!def) ParseCaseLabel(on);
      if (Eat(T_Arrow)) {
        arrow = true;
        break;
      }
      if (!Eat(T_Colon)) {
        Error();
        while (!AtEnd() && !Is(T_Colon) && !Is(T_Semi) && !Is(T_RBrace) && !Is(T_LBrace) && !(Cur().flags & TF_NewLine)) SkipOne();
        Eat(T_Colon);
      }
    }
    const size_t labelsEnd = locals_.size();
    if (arrow) {
      if (Is(T_LBrace) || Reserved(Cur(), K_throw)) {
        ParseStatement();
      } else {
        const ScopeState arm = OpenScope();
        const ExprId e = ParseExpr();
        if (e && !statement) yields_.push_back(e);
        Expect(T_Semi);
        CloseScope(arm, PrevEnd());
      }
    } else {
      while (!AtEnd() && !Is(T_RBrace) && !label() && !Cancelled()) {
        const uint32_t p = i_;
        ParseStatement();
        if (i_ == p) SkipOne();
      }
    }
    EndLocals(labels, labelsEnd, PrevEnd());  // pattern variables: this section only
    if (i_ == at) SkipOne();
  }
  Expect(T_RBrace);
  CloseScope(s, PrevEnd());
  if (!statement) {
    switches_--;
    size_t base = scratch_.size();
    const size_t from = std::min(yields, yields_.size());
    scratch_.insert(scratch_.end(), yields_.begin() + (ptrdiff_t)from, yields_.end());
    yields_.resize(from);
    const List l = Take(base);
    E(sw).args = l;
  }
  return End(sw);
}

bool Parser::PatternAhead(uint32_t i) {
  if (Reserved(toks_[i], K_final)) return true;
  i = ScanAnnotations(i);
  if (toks_[i].kind != T_Ident && !IsPrim(toks_[i])) return false;
  const Scan s = ScanType(i);
  if (!s.end) return false;
  const Token &n = toks_[s.end], &m = toks_[s.end + 1];
  if (n.kind == T_LParen) return true;
  if (n.kind != T_Ident) return false;
  if (n.flags & TF_NewLine && !s.certain && (m.kind == T_Eq || m.kind == T_Dot || m.kind == T_LParen)) return false;
  // "case A when b": `when` is the name only when something else follows
  if (n.kw == K_when) return m.kind == T_Arrow || m.kind == T_Colon || m.kind == T_Comma || m.kind == T_RParen || m.kind == T_AndAnd || m.kw == K_when;
  return true;
}

void Parser::ParseCaseLabel(ExprId on) {
  // The arrow of the arm does not make a lambda of what is in front of it ("case (int) X ->"): it is hidden meanwhile.
  uint32_t z = i_;
  while (z < limit_ && toks_[z].kind != T_Arrow && toks_[z].kind != T_Colon && toks_[z].kind != T_Semi && toks_[z].kind != T_RBrace) {
    const uint8_t k = toks_[z].kind;
    z = k == T_LParen || k == T_LBracket || k == T_LBrace ? Behind(z) : z + 1;
  }
  if (z >= limit_ || toks_[z].kind != T_Arrow) return ParseCaseConstants(on);
  const uint32_t limit = limit_;
  const Token behind = EndAt(z);
  ParseCaseConstants(on);
  while (i_ < z) SkipOne();
  limit_ = limit, toks_[z] = behind;
}

void Parser::ParseCaseConstants(ExprId on) {
  for (;;) {
    const uint32_t at = i_, start = Cur().pos;
    if (Reserved(Cur(), K_default)) {
      Next();
    } else if (PatternAhead(i_)) {
      ParsePattern(on, 0, 0);
    } else {
      const ExprId c = ParseExpr(P_Cond);
      if (c) {
        const ExprId e = New(ExprKind::Binary, start);
        E(e).op = Op::Compare, E(e).b = c, E(e).c = on;
        End(e);
      }
    }
    if (i_ == at) return Error();
    if (!Eat(T_Comma)) break;
  }
  if (Is(T_Ident) && IsKw(K_when)) {
    Next();
    ParseExpr();
  }
}

ExprId Parser::ParsePattern(ExprId input, TypeId record, uint32_t index) {
  Deep deep(*this);
  if (deep.over) return FlattenExpr();
  const uint32_t start = Cur().pos;
  const ExprId e = New(ExprKind::Is, start);
  // what is matched, for a variable without a type
  auto component = [&]() -> ExprId {
    if (!record) return input;
    const ExprId c = New(ExprKind::Element, start);
    E(c).type = record;
    return End(c);
  };
  uint32_t flags = 0;
  while (Is(T_At) || Reserved(Cur(), K_final)) {
    if (Is(T_At)) {
      if (T(1).kind != T_Ident) break;
      ParseAnnotation();
    } else {
      flags = F_Readonly;
      Next();
    }
  }
  TypeId t = 0;
  bool inferred = false;
  if (IsKw(K_var) && T(1).kind == T_Ident) Next(), inferred = true;
  else if (Is(T_Ident) && Cur().len == 1 && text_[Cur().pos] == '_' && (T(1).kind == T_Comma || T(1).kind == T_RParen)) return Next(), End(e);
  else t = ParseType();
  E(e).a = record ? 0 : input, E(e).type = t;
  if (Is(T_LParen)) {
    Next();
    size_t base = scratch_.size();
    uint32_t n = 0;
    while (!AtEnd() && !Is(T_RParen)) {
      const uint32_t at = i_;
      const size_t before = patterns_.size();
      const ExprId x = ParsePattern(0, t, n++);
      for (size_t k = before; k < patterns_.size(); k++) patterns_[k].is = e;  // they come with the whole
      if (x) scratch_.push_back(x);
      if (!Eat(T_Comma)) {
        if (!Is(T_RParen)) {
          Error();
          if (i_ == at || Is(T_Semi) || Is(T_LBrace) || Is(T_RBrace) || Is(T_Arrow)) break;
          SkipOne();
        }
      }
    }
    Expect(T_RParen);
    const List l = Take(base);
    E(e).args = l;
    if (!Is(T_Ident) || IsKw(K_when)) return End(e);
  }
  if (Is(T_Ident)) {
    const ExprId init = inferred ? component() : 0;
    const DeclId d = NewLocal(i_, t, init, flags);
    D(d).paramIndex = (uint16_t)index;
    D(d).span = Between(start, Cur().pos + Cur().len);
    patterns_.push_back({e, d});
    Next();
  } else {
    Error();
  }
  return End(e);
}

}  // namespace lang::java
