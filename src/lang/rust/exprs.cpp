// The Rust parser: function bodies, statements, expressions and patterns (see rust.cpp for how they are mapped to the
// model). Only with ParseOptions::bodies.
#include "parser.h"

namespace lang::rust {

ExprId Parser::NewExpr(ExprKind k, uint32_t start) {
  const ExprId id = (ExprId)u_.exprs.size();
  Expr& e = u_.exprs.emplace_back();
  e.kind = k, e.span.pos = start;
  return id;
}

ExprId Parser::Value(ExprKind k, ExprId a, Op op, uint32_t start) {
  const ExprId e = NewExpr(k, start);
  E(e).a = a, E(e).op = op;
  return EndExpr(e);
}

ExprId Parser::MakeName(uint32_t tok) {
  const Token& t = toks_[tok];
  const ExprId e = NewExpr(ExprKind::Name, t.pos);
  E(e).name = NameOf(t), E(e).nameSpan = E(e).span = SpanOf(t);
  AddRef(RefKind::Expr, SpanOf(t), e);
  return e;
}

ExprId Parser::MakeMember(ExprId a, uint32_t tok, Op op) {
  const Token& t = toks_[tok];
  const ExprId e = NewExpr(ExprKind::Member, E(a).span.pos);
  E(e).a = a, E(e).op = op, E(e).name = NameOf(t), E(e).nameSpan = SpanOf(t);
  E(e).span.len = t.end() - E(e).span.pos;
  AddRef(RefKind::Expr, SpanOf(t), e);
  return e;
}

void Parser::StartVisible(size_t mark, uint32_t pos) {
  pos = std::min(pos, std::max<uint32_t>(1, (uint32_t)text_.size()) - 1);
  for (size_t k = mark; k < bound_.size(); k++) D(bound_[k]).visible.pos = pos;
}

void Parser::EndVisible(size_t mark, uint32_t end) {
  if (bound_.size() <= mark) return;
  end = std::min(end, (uint32_t)text_.size());
  for (size_t k = mark; k < bound_.size(); k++) {
    Span& s = D(bound_[k]).visible;
    s.pos = std::min(s.pos, (uint32_t)text_.size() ? (uint32_t)text_.size() - 1 : 0);
    s.len = std::max(end, s.pos + 1) - s.pos;
  }
  bound_.resize(mark);
}

bool Parser::Never(ExprId e) const {
  for (int n = 0; e && n < 8; n++) {
    const Expr& x = u_.exprs[e];
    if ((x.kind == ExprKind::Other || x.kind == ExprKind::Tuple) && x.op == kNever) return true;
    if (x.kind == ExprKind::Call && x.op == kMacro) {
      const string& s = u_.atoms[u_.exprs[x.a].name];
      return s == "panic" || s == "unreachable" || s == "todo" || s == "unimplemented" || s == "bail" || s == "compile_error";
    }
    if (x.kind != ExprKind::Unary || x.op != Op::None) return false;
    e = x.a;
  }
  return false;
}

bool Parser::Starts(uint32_t flags) const {
  switch (Kind(i_)) {
    case T_Ident: {
      const uint8_t k = toks_[i_].kw;
      return !(k == K_as || k == K_else || k == K_in || k == K_where || k == K_let);
    }
    case T_LBrace: return !(flags & NoStruct);
    case T_Number: case T_String: case T_Char: case T_LParen: case T_LBracket: case T_Amp: case T_AndAnd: case T_Star: case T_Minus: case T_Bang: case T_Bar:
    case T_OrOr: case T_Lt: case T_ColonColon: case T_DotDot: case T_DotDotEq: case T_Lifetime: return true;
    default: return false;
  }
}

ExprId Parser::Region(uint32_t end) {
  const uint32_t limit = limit_;
  limit_ = std::min(end, limit);
  ExprId e = i_ < limit_ ? ParseExpr() : 0;
  if (i_ < limit_ && !cancelled_) Error();
  limit_ = limit;
  i_ = std::min(end, limit);
  return e;
}

// ---------------------------------------------------------------- functions and blocks
void Parser::FnBody(DeclId fn, uint32_t open, const std::vector<DeclId>& patterns) {
  const DeclId outer = fn_, parent = parent_;
  const bool local = local_;
  const Span span = blockSpan_;
  const size_t mark = bound_.size();
  std::vector<ExprId> returns, breaks;
  returns.swap(returns_), breaks.swap(breaks_);
  fn_ = parent_ = fn, local_ = true;
  const uint32_t from = toks_[open].pos;
  for (size_t k = 0; k + 1 < patterns.size(); k += 2) {  // (a, b): (A, B)
    const DeclId p = patterns[k];
    const ExprId v = NewExpr(ExprKind::DeclValue, D(p).span.pos);
    E(v).decl = p;
    const uint32_t keep = i_, limit = limit_;
    i_ = patterns[k + 1], limit_ = std::max(i_, std::min(limit_, open));
    limit_ = Find(T_Colon);
    names_.clear(), alternative_ = false;
    Pattern(v);
    i_ = keep, limit_ = limit;
  }
  StartVisible(mark, from);
  i_ = open;
  const ExprId e = Block();
  EndVisible(mark, PrevEnd());
  if (e && !Never(e)) returns_.insert(returns_.begin(), e);
  const List l = AddList(returns_);
  D(fn).returns = l;
  returns_.swap(returns), breaks_.swap(breaks);
  fn_ = outer, parent_ = parent, local_ = local, blockSpan_ = span;
}

// i_ at the '{'. The value is that of the last expression.
ExprId Parser::Block(ExprKind) {
  const uint32_t open = i_, start = Pos();
  if (!Is(T_LBrace)) {
    Error();
    return 0;
  }
  const uint32_t z = Behind(i_), limit = limit_;
  Deeper deeper(depth_, 3);
  if (depth_ > kDeep) {
    Error();
    Loose(open, z);
    i_ = z;
    return EndExpr(NewExpr(ExprKind::Other, start));
  }
  const ExprId b = NewExpr(ExprKind::Unary, start);
  const DeclId parent = parent_;
  const Span span = blockSpan_;
  const bool local = local_;
  const size_t mark = bound_.size();
  limit_ = Close(open), i_ = open + 1, local_ = true;
  blockSpan_ = {start, std::max(1u, Tok(limit_).pos - start)};
  bool made = false, never = false;
  ExprId tail = 0, chosen = 0;  // #[cfg(a)] { x } #[cfg(b)] { y }: the one that is on, when it can be said
  int cfgs = 0;
  Tri best = Tri::No;
  InnerAttrs();
  while (i_ < limit_ && !Stop()) {
    tail = 0;
    if (Accept(T_Semi)) continue;
    const uint32_t at = i_;
    const Tri region = region_;
    if (Is(T_Pound)) {
      Attrs a;
      ParseAttrs(a);
      region_ = std::min(region_, a.cfg);
      if (i_ >= limit_) {
        region_ = region;
        break;
      }
    }
    if (ItemAhead()) {
      region_ = region, i_ = at;
      if (!made) {
        const DeclId d = NewDecl(DeclKind::Namespace, F_Implicit | F_Local, 0, {}, start);
        D(d).body = D(d).span = blockSpan_, D(d).visible = blockSpan_;
        parent_ = d, made = true;
      }
      if (!ParseItem(In::Block)) SkipOne();
    } else if (Kw(K_let)) {
      LetStatement(toks_[at].pos);
    } else {
      const ExprId e = ParseExpr(Stmt);
      never = Never(e);
      const bool semi = Accept(T_Semi);
      if (!semi && toks_[at].kind == T_Pound && region_ < region) {
        if (!cfgs++ || region_ > best) chosen = e, best = region_;
        else if (region_ == best) chosen = 0;
      } else {
        cfgs = 0, chosen = 0, best = Tri::No;
      }
      if (!semi) {
        if (i_ >= limit_) {
          tail = e;
        } else {
          const uint8_t k = toks_[i_ - 1].kind;
          if (i_ == at) SkipOne();
          else if (k != T_RBrace) Error();
        }
      }
    }
    region_ = region;
    if (i_ == at) SkipOne();
  }
  if (tail && cfgs > 1) tail = chosen;
  else cfgs = 0;
  EndVisible(mark, Tok(limit_).pos);
  limit_ = limit, i_ = z;
  parent_ = parent, blockSpan_ = span, local_ = local;
  if (tail) E(b).a = tail;
  else if (cfgs) E(b).kind = ExprKind::Other;
  else E(b).kind = ExprKind::Tuple, E(b).op = never ? kNever : Op::None;
  return EndExpr(b);
}

void Parser::LetStatement(uint32_t from) {
  const uint32_t start = Pos();
  i_++;
  const size_t mark = bound_.size(), first = u_.decls.size();
  const ExprId v = NewExpr(ExprKind::Other, start);
  names_.clear(), alternative_ = false;
  let_ = NameAt(i_);
  Pattern(v);
  let_ = false;
  TypeId t = 0;
  if (Accept(T_Colon)) t = ParseType();
  ExprId e = 0;
  if (Accept(T_Eq)) {
    const size_t inner = bound_.size();
    e = ParseExpr();
    if (Kw(K_else)) {
      i_++;
      EndVisible(inner, Pos());
      Block();
    }
  }
  if (!Accept(T_Semi)) Error();
  StartVisible(mark, PrevEnd());
  Expr& x = E(v);
  if (t) x.kind = ExprKind::Cast, x.type = t, x.a = e, x.op = kLet, EndExpr(v);
  else if (e) x.kind = ExprKind::Unary, x.a = e;
  for (size_t d = first; d < u_.decls.size() && d < first + 1; d++)
    if (D((DeclId)d).init == v) D((DeclId)d).init = e, D((DeclId)d).type = t, D((DeclId)d).span = {from, PrevEnd() - from};
}

// ---------------------------------------------------------------- operators
ExprId Parser::Binary(int min, uint32_t flags) {
  Deeper deeper(depth_);
  const uint32_t start = Pos(), first = i_;
  if (depth_ > kDeep) {
    const uint32_t z = Find(T_Semi, T_Comma);
    Error();
    Loose(i_, z);
    i_ = z;
    return 0;
  }
  const uint32_t inner = flags & ~(uint32_t)Stmt;
  ExprId l;
  if (Is(T_DotDot) || Is(T_DotDotEq)) {  // ..b
    i_++;
    const ExprId r = Starts(flags) ? Binary(2, inner) : 0;
    l = NewExpr(ExprKind::Binary, start);
    E(l).op = Op::Range, E(l).b = r, E(l).name = in_.Str(r ? toks_[first].len == 3 ? "RangeToInclusive" : "RangeTo" : "RangeFull");
    EndExpr(l);
  } else {
    l = Unary(flags);
    if (flags & Stmt && l && i_ > first && toks_[i_ - 1].kind == T_RBrace) {  // if .. { } and the like: a statement
      const ExprKind k = E(l).kind;
      const uint8_t kw = toks_[first].kw;
      if (toks_[first].kind == T_LBrace || toks_[first].kind == T_Lifetime || kw == K_if || kw == K_match || kw == K_while || kw == K_for || kw == K_loop ||
          (kw == K_unsafe && k != ExprKind::Lambda) || (k == ExprKind::Call && E(l).op == kMacro)) {
        if (Behind(first) == i_ || toks_[first].kind != T_LBrace) return l;
      }
    }
  }
  for (;;) {
    if (i_ >= limit_ || !l) break;
    int prec = -1, len = 1;
    Op op = Op::None;
    switch (toks_[i_].kind) {
      case T_Eq: case T_OpAssign: prec = 0; break;
      case T_DotDot: case T_DotDotEq: prec = 1, op = Op::Range; break;
      case T_OrOr: prec = 2, op = Op::Logical; break;
      case T_AndAnd: prec = 3, op = Op::Logical; break;
      case T_EqEq: case T_NotEq: prec = 4, op = Op::Compare; break;
      case T_Lt: case T_Gt: {
        const uint8_t k = toks_[i_].kind;
        prec = 4, op = Op::Compare;
        if (Joint(i_) && IsAt(i_ + 1, T_Eq)) len = 2;
        else if (Joint(i_) && IsAt(i_ + 1, k)) {
          prec = 8, op = Op::Arith, len = 2;
          if (Joint(i_ + 1) && IsAt(i_ + 2, T_Eq)) prec = 0, len = 3;
        }
        break;
      }
      case T_Bar: prec = 5, op = Op::Arith; break;
      case T_Caret: prec = 6, op = Op::Arith; break;
      case T_Amp: prec = 7, op = Op::Arith; break;
      case T_Plus: case T_Minus: prec = 9, op = Op::Arith; break;
      case T_Star: case T_Slash: case T_Percent: prec = 10, op = Op::Arith; break;
      case T_Ident:
        if (toks_[i_].kw == K_as) prec = 11;
        break;
      default: break;
    }
    if (prec < min) break;
    const uint32_t at = i_;
    const uint32_t from = E(l).span.pos;
    i_ += len;
    if (prec == 11) {
      const TypeId t = ParseType(false);
      const ExprId c = NewExpr(ExprKind::Cast, from);
      E(c).a = l, E(c).type = t;
      l = EndExpr(c);
      continue;
    }
    if (prec == 0) {
      const ExprId r = Binary(0, inner), a = NewExpr(ExprKind::Assign, from);
      E(a).a = l, E(a).b = r, E(a).op = toks_[at].kind == T_Eq ? Op::None : Op::Arith;
      l = EndExpr(a);
      break;
    }
    if (prec == 1) {
      const ExprId r = Starts(flags) ? Binary(2, inner) : 0, a = NewExpr(ExprKind::Binary, from);
      E(a).a = l, E(a).b = r, E(a).op = op;
      E(a).name = in_.Str(!r ? "RangeFrom" : toks_[at].len == 3 ? "RangeInclusive" : "Range");
      l = EndExpr(a);
      continue;
    }
    const ExprId r = Binary(prec + 1, inner), a = NewExpr(ExprKind::Binary, from);
    E(a).a = l, E(a).b = r, E(a).op = op;
    if (op == Op::Arith) E(a).name = in_.Str(text_.substr(toks_[at].pos, len));
    l = EndExpr(a);
  }
  return l;
}

ExprId Parser::Unary(uint32_t flags) {
  Deeper deeper(depth_);
  const uint32_t start = Pos(), inner = flags & ~(uint32_t)Stmt;
  if (depth_ > kDeep) return Binary(0, flags);  // (which gives up)
  switch (Kind(i_)) {
    case T_Amp: case T_AndAnd: {
      const bool two = Is(T_AndAnd);
      i_++;
      Atom name = 0;
      bool pointer = false;
      if (Kw(K_raw) && (KwAt(i_ + 1, K_const) || KwAt(i_ + 1, K_mut))) name = in_.Str(KwAt(i_ + 1, K_mut) ? "*mut" : "*const"), i_ += 2, pointer = true;
      else if (AcceptKw(K_mut)) name = in_.Str("mut");
      ExprId e = Unary(inner);
      (void)pointer;
      e = Value(ExprKind::Unary, e, kAddr, start), E(e).name = name;
      if (two) e = Value(ExprKind::Unary, e, kAddr, start);
      return e;
    }
    case T_Star: {
      i_++;
      const ExprId e = Unary(inner);
      return Value(ExprKind::Element, e, kDeref, start);
    }
    case T_Minus: {
      i_++;
      const ExprId e = Unary(inner);
      return Value(ExprKind::Unary, e, Op::Arith, start);
    }
    case T_Bang: {
      i_++;
      const ExprId e = Unary(inner);
      return Value(ExprKind::Unary, e, Op::Not, start);
    }
    case T_Pound: {
      Attrs a;
      ParseAttrs(a);
      return i_ < limit_ ? Unary(flags) : 0;
    }
    default: break;
  }
  if (Kw(K_let)) {  // if let P = e && ..
    i_++;
    const size_t mark = bound_.size();
    const ExprId v = NewExpr(ExprKind::Other, start);
    names_.clear(), alternative_ = false;
    Pattern(v);
    const size_t mine = bound_.size();
    ExprId e = 0;
    if (Expect(T_Eq)) e = Binary(4, (inner | NoLet));
    for (size_t k = mark; k < mine; k++) D(bound_[k]).visible.pos = PrevEnd();
    if (e) E(v).kind = ExprKind::Unary, E(v).a = e;
    return Value(ExprKind::Is, e, Op::None, start);
  }
  const uint32_t first = i_;
  const ExprId e = Primary(flags);
  if (!e) return 0;
  if (flags & Stmt && i_ > first && toks_[i_ - 1].kind == T_RBrace && !Is(T_Dot) && !Is(T_Question)) {
    const uint8_t kw = toks_[first].kw;
    if (toks_[first].kind == T_LBrace || toks_[first].kind == T_Lifetime || kw == K_if || kw == K_match || kw == K_while || kw == K_for || kw == K_loop ||
        kw == K_unsafe || (E(e).kind == ExprKind::Call && E(e).op == kMacro))
      return e;
  }
  return Postfix(e, flags);
}

void Parser::CallArgs(uint32_t open, ExprId call) {
  const uint32_t limit = limit_, z = Behind(open);
  const size_t mark = scratch_.size();
  limit_ = Close(open), i_ = open + 1;
  while (i_ < limit_ && !Stop()) {
    const uint32_t at = i_;
    if (const ExprId e = ParseExpr()) scratch_.push_back(e);
    if (!Accept(T_Comma) && i_ < limit_) {
      Error();
      if (i_ == at) SkipOne();
    }
  }
  limit_ = limit, i_ = z;
  const List l = TakeList(mark);
  E(call).args = l;
}

ExprId Parser::Postfix(ExprId e, uint32_t) {
  for (;;) {
    const uint32_t start = E(e).span.pos;
    switch (Kind(i_)) {
      case T_Question:
        i_++;
        e = Value(ExprKind::Unary, e, kTry, start);
        break;
      case T_LParen: {
        const uint32_t open = i_;
        const ExprId c = NewExpr(ExprKind::Call, start);
        E(c).a = e;
        CallArgs(open, c);
        e = EndExpr(c);
        break;
      }
      case T_LBracket: {
        const uint32_t open = i_;
        const ExprId c = NewExpr(ExprKind::Index, start);
        E(c).a = e;
        CallArgs(open, c);
        e = EndExpr(c);
        break;
      }
      case T_Dot: {
        i_++;
        if (Kw(K_await)) {
          i_++;
          e = Value(ExprKind::Await, e, Op::None, start);
          break;
        }
        if (Is(T_Number)) {
          const ExprId m = NewExpr(ExprKind::Member, start);
          E(m).a = e, E(m).name = in_.Str(Text(toks_[i_])), E(m).nameSpan = SpanOf(toks_[i_]);
          AddRef(RefKind::Expr, E(m).nameSpan, m);
          i_++;
          e = EndExpr(m);
          break;
        }
        if (!NameAt(i_)) {
          Error();
          return e;
        }
        e = MakeMember(e, i_++, Op::None);
        List targs;
        if (Is(T_ColonColon) && IsAt(i_ + 1, T_Lt)) {
          i_++;
          std::vector<uint32_t> v;
          Args(v);
          targs = AddList(v);
          EndExpr(e);
        }
        if (Is(T_LParen)) {
          const uint32_t open = i_;
          const ExprId c = NewExpr(ExprKind::Call, start);
          E(c).a = e, E(c).targs = targs;
          CallArgs(open, c);
          e = EndExpr(c);
        }
        break;
      }
      default: return e;
    }
  }
}

// ---------------------------------------------------------------- the smallest parts
ExprId Parser::Primary(uint32_t flags) {
  const uint32_t start = Pos();
  auto literal = [&](Lit l, Op op = Op::None) {
    const ExprId e = NewExpr(ExprKind::Literal, start);
    E(e).lit = l, E(e).op = op;
    if (toks_[i_].len <= 64 && l != Lit::Bool) E(e).name = in_.Str(Text(toks_[i_]));
    i_++;
    return EndExpr(e);
  };
  switch (Kind(i_)) {
    case T_Number: return literal(Lit::Number, toks_[i_].flags & TF_Float ? Op::Arith : Op::None);
    case T_String: {
      const uint8_t k = toks_[i_].kw;
      return literal(Lit::String, k == 'b' ? kBytes : k == 'c' ? kCStr : Op::None);
    }
    case T_Char: return literal(Lit::Char, toks_[i_].kw == 'b' ? kBytes : Op::None);
    case T_LParen: return Group(flags);
    case T_LBracket: return ArrayLit();
    case T_LBrace: return Block();
    case T_Bar: case T_OrOr: return Closure(flags);
    case T_Lifetime:
      if (IsAt(i_ + 1, T_Colon)) {
        const uint32_t label = i_;
        i_ += 2;
        return BlockWithLabel(label, flags);
      }
      Error();
      return 0;
    case T_Lt: case T_ColonColon: return PathExpr(flags);
    case T_Ident: break;
    default: Error(); return 0;
  }
  switch (toks_[i_].kw) {
    case K_true: case K_false: return literal(Lit::Bool);
    case K_if: return If();
    case K_match: return Match();
    case K_loop: case K_while: case K_for:
      if (Kw(K_for) && IsAt(i_ + 1, T_Lt)) return Closure(flags);
      return BlockWithLabel(kNone, flags);
    case K_unsafe:
      if (IsAt(i_ + 1, T_LBrace)) {
        i_++;
        const ExprId e = Block();
        E(e).span = {start, PrevEnd() - start};
        return e;
      }
      break;
    case K_const:
      if (IsAt(i_ + 1, T_LBrace)) return i_++, Block();
      return Closure(flags);
    case K_static: case K_move: return Closure(flags);
    case K_async: {
      uint32_t k = i_ + 1;
      if (KwAt(k, K_move)) k++;
      if (!IsAt(k, T_LBrace)) return Closure(flags);
      i_ = k;
      std::vector<ExprId> returns, breaks;
      returns.swap(returns_), breaks.swap(breaks_);
      const ExprId b = Block(), e = NewExpr(ExprKind::Other, start);
      if (b) returns_.insert(returns_.begin(), b);
      const List l = AddList(returns_);
      E(e).args = l, E(e).op = kAsync;
      returns_.swap(returns), breaks_.swap(breaks);
      return EndExpr(e);
    }
    case K_return: case K_break: case K_continue: case K_yield: {
      const uint8_t kw = toks_[i_].kw;
      if (kw == K_yield && !Starts(flags)) break;
      if (kw == K_yield && (IsAt(i_ + 1, T_Dot) || IsAt(i_ + 1, T_LParen) || IsAt(i_ + 1, T_Bang) || IsAt(i_ + 1, T_ColonColon))) break;
      i_++;
      bool label = false;
      ExprId l = 0;
      if (kw != K_return && Is(T_Lifetime) && !IsAt(i_ + 1, T_Colon)) {
        l = NewExpr(ExprKind::Label, Pos());
        E(l).name = toks_[i_].aux, E(l).nameSpan = E(l).span = SpanOf(toks_[i_]);
        AddRef(RefKind::Expr, SpanOf(toks_[i_]), l);
        i_++, label = true;
      }
      ExprId v = 0;
      if (kw != K_continue && Starts(flags)) v = Binary(0, flags & ~(uint32_t)Stmt);
      if (v && kw == K_return) returns_.push_back(v);
      if (v && kw == K_break && !label) breaks_.push_back(v);
      const ExprId e = NewExpr(ExprKind::Other, start);
      E(e).op = kw == K_yield ? Op::None : kNever, E(e).a = v, E(e).b = l;
      return EndExpr(e);
    }
    case K_crate: case K_self: case K_Self: case K_super: return PathExpr(flags);
    case K_box:
      if (Starts(flags) && !Joint(i_) && IsAt(i_ + 1, T_Ident)) return i_++, Unary(flags & ~(uint32_t)Stmt);
      break;
    default:
      if (toks_[i_].kw && toks_[i_].kw < K_LastReserved) {
        Error();
        return 0;
      }
  }
  if (IsAt(i_ + 1, T_LBrace) && !toks_[i_].kw && Text(toks_[i_]) == "try") return i_++, Block();
  if (Kw(K__)) {  // (_, x) = ..
    i_++;
    return EndExpr(NewExpr(ExprKind::Other, start));
  }
  return PathExpr(flags);
}

ExprId Parser::Group(uint32_t) {
  const uint32_t start = Pos(), limit = limit_, z = Behind(i_);
  const size_t mark = scratch_.size();
  limit_ = Close(i_), i_++;
  bool comma = i_ >= limit_;
  while (i_ < limit_ && !Stop()) {
    const uint32_t at = i_;
    if (const ExprId e = ParseExpr()) scratch_.push_back(e);
    if (Accept(T_Comma)) comma = true;
    else if (i_ < limit_) {
      Error();
      if (i_ == at) SkipOne();
    }
  }
  limit_ = limit, i_ = z;
  if (!comma && scratch_.size() == mark + 1) {
    const ExprId e = scratch_[mark];
    scratch_.resize(mark);
    return Value(ExprKind::Unary, e, Op::None, start);
  }
  const ExprId t = NewExpr(ExprKind::Tuple, start);
  const List l = TakeList(mark);
  E(t).args = l;
  return EndExpr(t);
}

ExprId Parser::ArrayLit() {
  const uint32_t start = Pos(), limit = limit_, z = Behind(i_);
  const size_t mark = scratch_.size();
  limit_ = Close(i_), i_++;
  ExprId count = 0;
  while (i_ < limit_ && !Stop()) {
    const uint32_t at = i_;
    if (const ExprId e = ParseExpr()) scratch_.push_back(e);
    if (Accept(T_Semi)) {
      count = Region(limit_);
      break;
    }
    if (!Accept(T_Comma) && i_ < limit_) {
      Error();
      if (i_ == at) SkipOne();
    }
  }
  limit_ = limit, i_ = z;
  const ExprId e = NewExpr(ExprKind::Array, start);
  const List l = TakeList(mark);
  E(e).args = l, E(e).b = count;
  return EndExpr(e);
}

ExprId Parser::PathExpr(uint32_t flags) {
  const uint32_t start = Pos();
  ExprId e = 0;
  bool global = false;
  if (Is(T_Lt)) {  // <T as Trait>::f
    i_++;
    TypeId t = ParseType();
    if (AcceptKw(K_as)) {
      const TypeId tr = ParsePath(), x = NewType(TypeKind::Index, start);
      Ty(x).a = t, Ty(x).b = tr, t = EndType(x);
    }
    if (!Accept(T_Gt)) Error();
    e = NewExpr(ExprKind::Typeof, start);
    E(e).type = t;
    EndExpr(e);
    if (!Expect(T_ColonColon)) return e;
  } else if (Is(T_ColonColon)) {
    i_++, global = true;
  }
  for (;;) {
    if (Is(T_Dollar) && IsAt(i_ + 1, T_Ident)) i_++;
    const uint8_t kw = i_ < limit_ ? toks_[i_].kw : 0;
    if (!Is(T_Ident) || (kw && kw < K_LastReserved && kw != K_self && kw != K_Self && kw != K_super && kw != K_crate)) {
      Error();
      if (!e) e = EndExpr(NewExpr(ExprKind::Other, start));
      return e;
    }
    if (e) {
      e = MakeMember(e, i_, kPath);
    } else {
      e = MakeName(i_);
      if (global) E(e).op = kGlobalPath;
      global = false;
    }
    i_++;
    if (!Is(T_ColonColon)) break;
    i_++;
    if (Is(T_Lt)) {
      std::vector<uint32_t> v;
      Args(v);
      const List l = AddList(v);
      E(e).targs = l;
      EndExpr(e);
      if (!Accept(T_ColonColon)) break;
    }
  }
  E(e).span = {start, PrevEnd() - start};
  if (Is(T_Bang) && Opens(Kind(i_ + 1)) && !(flags & NoMacro)) return MacroCall(e, start);
  if (Is(T_LBrace) && !(flags & NoStruct)) {
    const uint32_t k = i_ + 1, c = Close(i_);
    if (k >= c || IsAt(k, T_DotDot) || IsAt(k, T_Pound) ||
        ((NameAt(k) || IsAt(k, T_Number)) && (k + 1 >= c || IsAt(k + 1, T_Colon) || IsAt(k + 1, T_Comma))))
      return StructLit(e, start);
  }
  return e;
}

// The same path as a type; the references go with it.
TypeId Parser::TypeOfPath(ExprId path) {
  const Expr x = E(path);
  if (x.kind == ExprKind::Typeof) return x.type;
  if (x.kind != ExprKind::Name && x.kind != ExprKind::Member) return 0;
  std::vector<ExprId> parts;
  for (ExprId e = path; e; e = E(e).kind == ExprKind::Member ? E(e).a : 0) parts.push_back(e);
  TypeId left = 0;
  size_t r = u_.refs.size();
  while (r && u_.refs[r - 1].span.pos >= x.span.pos) r--;
  for (size_t k = parts.size(); k--;) {
    const Expr p = E(parts[k]);
    if (p.kind == ExprKind::Typeof) {
      left = p.type;
      continue;
    }
    if (p.kind != ExprKind::Name && p.kind != ExprKind::Member) return 0;
    if (p.op == kGlobalPath) left = NewType(TypeKind::Prim, p.span.pos, in_.Str("::"));
    const TypeId t = NewType(left ? TypeKind::Qualified : TypeKind::Name, p.span.pos, p.name, p.nameSpan);
    Ty(t).a = left, Ty(t).args = p.targs, Ty(t).span = p.span;
    for (size_t q = r; q < u_.refs.size(); q++)
      if (u_.refs[q].kind == RefKind::Expr && u_.refs[q].id == parts[k]) {
        u_.refs[q].kind = RefKind::Type, u_.refs[q].id = t;
        break;
      }
    left = t;
  }
  return left;
}

ExprId Parser::StructLit(ExprId path, uint32_t start) {
  const TypeId type = TypeOfPath(path);
  const uint32_t limit = limit_, z = Behind(i_);
  const size_t mark = scratch_.size();
  const ExprId n = NewExpr(ExprKind::New, start);
  E(n).type = type;
  limit_ = Close(i_), i_++;
  while (i_ < limit_ && !Stop()) {
    const uint32_t at = i_;
    if (Is(T_Pound)) {
      Attrs a;
      ParseAttrs(a);
    }
    if (Is(T_DotDot)) {
      const uint32_t s = Pos();
      i_++;
      if (i_ < limit_) {
        const ExprId b = ParseExpr();
        scratch_.push_back(Value(ExprKind::Spread, b, Op::None, s));
      }
    } else if (NameAt(i_) || Is(T_Number)) {
      const uint32_t tok = i_++;
      const ExprId f = NewExpr(ExprKind::NamedArg, toks_[tok].pos);
      E(f).name = NameOf(toks_[tok]), E(f).nameSpan = SpanOf(toks_[tok]);
      AddRef(RefKind::Expr, SpanOf(toks_[tok]), f);
      ExprId v;
      if (Accept(T_Colon)) {
        v = ParseExpr();
      } else {  // S { a }: also the variable
        v = NewExpr(ExprKind::Name, toks_[tok].pos);
        E(v).name = E(f).name, E(v).nameSpan = E(v).span = SpanOf(toks_[tok]);
      }
      E(f).a = v;
      scratch_.push_back(EndExpr(f));
    }
    if (!Accept(T_Comma) && i_ < limit_) {
      Error();
      if (i_ == at) SkipOne();
    }
  }
  limit_ = limit, i_ = z;
  const List l = TakeList(mark);
  E(n).args = l;
  return EndExpr(n);
}

ExprId Parser::Closure(uint32_t flags) {
  const uint32_t start = Pos();
  Generic();
  uint32_t f = F_Local;
  while (Kw(K_static) || Kw(K_move) || Kw(K_async) || Kw(K_const)) {
    if (Kw(K_async)) f |= F_Async;
    i_++;
  }
  if (!Is(T_Bar) && !Is(T_OrOr)) {
    Error();
    return 0;
  }
  const ExprId e = NewExpr(ExprKind::Lambda, start);
  const DeclId d = NewDecl(DeclKind::Function, f, 0, {}, start);
  E(e).decl = d;
  const DeclId outer = fn_, parent = parent_;
  const bool local = local_;
  const size_t mark = bound_.size();
  std::vector<ExprId> returns, breaks;
  returns.swap(returns_), breaks.swap(breaks_);
  fn_ = parent_ = d, local_ = true;
  std::vector<DeclId> params;
  if (!Accept(T_OrOr)) {
    i_++;
    uint16_t index = 0;
    while (i_ < limit_ && !Is(T_Bar) && !Stop()) {
      const uint32_t at = i_, s = Pos();
      while (Is(T_Pound) && IsAt(i_ + 1, T_LBracket)) i_ = Behind(i_ + 1);
      const uint32_t k = i_ + (Kw(K_mut) ? 1 : 0);
      const bool simple = NameAt(k) && (IsAt(k + 1, T_Bar) || IsAt(k + 1, T_Comma) || IsAt(k + 1, T_Colon));
      const DeclId p = simple ? NewDecl(DeclKind::Param, F_Local, NameOf(toks_[k]), SpanOf(toks_[k]), s) : NewDecl(DeclKind::Param, F_Local, 0, {}, s);
      params.push_back(p);
      D(p).paramIndex = index++;
      if (simple) {
        i_ = k + 1;
      } else {
        const ExprId v = NewExpr(ExprKind::DeclValue, s);
        E(v).decl = p;
        names_.clear(), alternative_ = false;
        Pattern(v, false);
      }
      if (Accept(T_Colon)) {
        const TypeId t = ParseType();
        D(p).type = t;
      }
      if (!D(p).type || Ty(D(p).type).kind == TypeKind::Prim) D(p).lambda = e;
      EndDecl(p);
      if (!Accept(T_Comma) && !Is(T_Bar)) {
        Error();
        if (i_ == at) SkipOne();
        if (Is(T_Semi) || Is(T_FatArrow)) break;
      }
    }
    Accept(T_Bar);
  }
  if (Accept(T_Arrow)) {
    const TypeId t = ParseType(false);
    D(d).type = t;
  }
  const uint32_t from = Pos();
  StartVisible(mark, from);
  const ExprId b = Binary(0, flags & ~(uint32_t)Stmt);
  const uint32_t end = std::max(PrevEnd(), from + 1);
  EndVisible(mark, end);
  for (DeclId p : params) D(p).visible = {std::min(from, D(p).span.pos), std::min<uint32_t>(end, (uint32_t)text_.size()) - std::min(from, D(p).span.pos)};
  if (b) returns_.insert(returns_.begin(), b);
  const List l = AddList(returns_);
  D(d).returns = l;
  returns_.swap(returns), breaks_.swap(breaks);
  if (b) D(d).body = E(b).span;
  EndDecl(d);
  fn_ = outer, parent_ = parent, local_ = local;
  return EndExpr(e);
}

ExprId Parser::BlockWithLabel(uint32_t label, uint32_t) {
  const uint32_t start = label == kNone ? Pos() : toks_[label].pos;
  DeclId l = kNone;
  if (label != kNone) {
    l = NewDecl(DeclKind::Label, F_Local, toks_[label].aux, SpanOf(toks_[label]), start);
    D(l).parent = fn_ != kNone ? fn_ : parent_;
    D(l).visible = {start, 1};
  }
  ExprId e = 0;
  const size_t mark = bound_.size();
  if (Is(T_LBrace)) {
    e = Block();
  } else if (Kw(K_loop)) {
    i_++;
    std::vector<ExprId> breaks;
    breaks.swap(breaks_);
    Block();
    e = NewExpr(ExprKind::Switch, start);
    const List v = AddList(breaks_);
    E(e).args = v;
    breaks_.swap(breaks);
  } else if (Kw(K_while)) {
    i_++;
    const ExprId c = ParseExpr(NoStruct);
    Block();
    e = NewExpr(ExprKind::Tuple, start);
    E(e).b = c;
  } else if (Kw(K_for)) {
    i_++;
    const ExprId v = NewExpr(ExprKind::Element, start);
    names_.clear(), alternative_ = false;
    Pattern(v);
    if (!AcceptKw(K_in)) Error();
    const ExprId x = ParseExpr(NoStruct);
    E(v).a = x;
    StartVisible(mark, PrevEnd());
    Block();
    e = NewExpr(ExprKind::Tuple, start);
    E(e).b = v;
  } else {
    Error();
    e = NewExpr(ExprKind::Other, start);
  }
  EndVisible(mark, PrevEnd());
  if (!e) e = NewExpr(ExprKind::Other, start);
  E(e).span.pos = start;
  EndExpr(e);
  if (l != kNone) D(l).visible = {start, std::max(1u, PrevEnd() - start)};
  return e;
}

ExprId Parser::If() {
  struct Arm {
    ExprId cond, then;
    uint32_t start;
  };
  std::vector<Arm> arms;
  ExprId last = 0;
  for (;;) {
    const uint32_t start = Pos();
    i_++;
    const size_t mark = bound_.size();
    const ExprId c = ParseExpr(NoStruct);
    const ExprId t = Block();
    EndVisible(mark, PrevEnd());
    arms.push_back({c, t, start});
    if (!AcceptKw(K_else)) break;
    if (Kw(K_if)) continue;
    last = Block();
    break;
  }
  for (size_t k = arms.size(); k--;) {
    const ExprId e = NewExpr(ExprKind::Cond, arms[k].start);
    E(e).a = arms[k].cond, E(e).b = arms[k].then, E(e).c = last;
    last = EndExpr(e);
  }
  return last;
}

ExprId Parser::Match() {
  const uint32_t start = Pos();
  i_++;
  ExprId v = ParseExpr(NoStruct);
  if (!v) v = EndExpr(NewExpr(ExprKind::Other, start));
  const ExprId e = NewExpr(ExprKind::Switch, start);
  E(e).a = v;
  if (!Is(T_LBrace)) {
    Error();
    return EndExpr(e);
  }
  const uint32_t z = Behind(i_), limit = limit_;
  const size_t mark = scratch_.size();
  limit_ = Close(i_), i_++;
  InnerAttrs();
  while (i_ < limit_ && !Stop()) {
    const uint32_t at = i_;
    const Tri region = region_;
    if (Is(T_Pound)) {
      Attrs a;
      ParseAttrs(a);
      region_ = std::min(region_, a.cfg);
    }
    const size_t locals = bound_.size();
    names_.clear(), alternative_ = false;
    Pattern(v);
    StartVisible(locals, PrevEnd());
    if (AcceptKw(K_if)) ParseExpr(NoStruct);
    if (Accept(T_FatArrow)) {
      if (const ExprId x = ParseExpr(Stmt)) scratch_.push_back(x);
    } else {
      Error();
      i_ = std::max(i_, Find(T_Comma));
    }
    EndVisible(locals, PrevEnd());
    region_ = region;
    if (!Accept(T_Comma) && i_ < limit_ && toks_[i_ - 1].kind != T_RBrace) Error();
    if (i_ == at) SkipOne();
  }
  limit_ = limit, i_ = z;
  const List l = TakeList(mark);
  E(e).args = l;
  return EndExpr(e);
}

// ---------------------------------------------------------------- macros
static bool OneOf(std::string_view n, std::initializer_list<std::string_view> l) { return std::find(l.begin(), l.end(), n) != l.end(); }

Parser::Sizes Parser::Now() const {
  return {u_.exprs.size(), u_.decls.size(), u_.types.size(), u_.refs.size(), u_.lists.size(), u_.imports.size(), bound_.size(), returns_.size(), breaks_.size(), u_.errors, lastError_};
}

void Parser::Back(const Sizes& s) {
  u_.exprs.resize(s.exprs), u_.decls.resize(s.decls), u_.types.resize(s.types), u_.refs.resize(s.refs), u_.lists.resize(s.lists);
  u_.imports.resize(s.imports), bound_.resize(s.bound), returns_.resize(s.returns), breaks_.resize(s.breaks);
  u_.errors = s.errors, lastError_ = s.last;
#ifdef GL_RUST_STATS
  g_nerr = std::min(g_nerr, s.errors);
#endif
}

ExprId Parser::MacroCall(ExprId path, uint32_t start) {
  const uint32_t bang = i_++, open = i_, z = Behind(i_);
  const ExprId c = NewExpr(ExprKind::Call, start);
  E(c).a = path, E(c).op = kMacro;
  std::vector<uint32_t> args;
  const string name(u_.atoms[E(path).name]);
  if (name == "cfg_if" || name == "cfg_select") {
    CfgIf(bang, In::Block, false);
  } else {
    const Sizes s = Now();
    if (!MacroArgs(open, name, args)) {
      Back(s);
      args.clear();
      if (!name.starts_with("quote") && !name.starts_with("parse_quote")) Loose(open + 1, Close(open));
      else  // #name in quote!: a variable
        for (uint32_t k = open + 1; k < Close(open); k++)
          if (toks_[k].kind == T_Pound && NameAt(k + 1)) E(MakeName(k + 1)).op = kLoose;
    }
  }
  i_ = z;
  const List l = AddList(args);
  E(c).args = l;
  return EndExpr(c);
}

// The arguments as expressions; false: they are not.
bool Parser::MacroArgs(uint32_t open, std::string_view name, std::vector<uint32_t>& args) {
  if (name.starts_with("quote") || name.starts_with("parse_quote") || name == "macro_rules" || name == "asm" || name == "global_asm" || name == "stringify")
    return false;
  const uint32_t limit = limit_, errors = u_.errors, start = toks_[open].pos;
  struct Back {
    uint32_t &limit, was;
    ~Back() { limit = was; }
  } back{limit_, limit};
  limit_ = Close(open), i_ = open + 1;
  const size_t mark = bound_.size();
  const bool format = OneOf(name, {"println", "print", "eprintln", "eprint", "format", "write", "writeln", "panic", "todo", "unimplemented", "unreachable", "assert",
                                   "assert_eq", "assert_ne", "debug_assert", "debug_assert_eq", "debug_assert_ne", "format_args", "error", "warn", "info", "debug",
                                   "trace", "log", "anyhow", "bail", "ensure", "format_err", "span", "event"});
  // While one of these is typed (n.kids. and nothing yet), its arguments are expressions all the same.
  const bool sure = format || OneOf(name, {"matches", "assert_matches", "debug_assert_matches", "vec", "dbg"});
  auto good = [&] { return u_.errors == errors || (sure && (u_.errors = errors, true)); };
  if (OneOf(name, {"matches", "assert_matches", "debug_assert_matches"})) {
    ExprId v = ParseExpr();
    if (!v || !Accept(T_Comma)) return false;
    names_.clear(), alternative_ = false;
    Pattern(v);
    StartVisible(mark, PrevEnd());
    if (AcceptKw(K_if)) ParseExpr();
    EndVisible(mark, Tok(limit_).pos);
    args.push_back(v);
    if (Accept(T_Comma) && i_ < limit_) return false;
    return i_ >= limit_ && good();
  }
  bool text = false;
  while (i_ < limit_ && !Stop()) {
    if (Is(T_Percent) || Is(T_Question)) i_++;  // tracing: %x, ?x
    uint32_t k = i_;
    while (NameAt(k) && IsAt(k + 1, T_Dot) && NameAt(k + 2)) k += 2;
    if (IsAt(k, T_Ident) && (IsAt(k + 1, T_Eq) || (k == i_ && IsAt(k + 1, T_Colon)))) {  // name = x, target: x
      i_ = k + 2;
      if (Is(T_Percent) || Is(T_Question)) i_++;
    }
    if (Is(T_String) && format && !text && (IsAt(i_ + 1, T_Comma) || i_ + 1 >= limit_)) text = true, FormatNames(toks_[i_], args);
    const ExprId e = ParseExpr();
    if (!e || (u_.errors != errors && !sure)) return false;
    args.push_back(e);
    if (i_ >= limit_) break;
    if (!Accept(T_Comma) && !Accept(T_Semi) && !Accept(T_FatArrow)) return false;
  }
  EndVisible(mark, std::max(Tok(limit_).pos, start + 1));
  return good();
}

// println!("{name} {0:>width$}"): the variables in it.
void Parser::FormatNames(const Token& t, std::vector<uint32_t>&) {
  const std::string_view s = Text(t);
  auto word = [&](size_t p) { return p < s.size() && (isalnum((unsigned char)s[p]) || s[p] == '_' || (unsigned char)s[p] >= 0x80); };
  auto name = [&](size_t b, size_t e) {
    if (b == e || isdigit((unsigned char)s[b])) return;
    const Span at{t.pos + (uint32_t)b, (uint32_t)(e - b)};
    const ExprId x = NewExpr(ExprKind::Name, at.pos);
    E(x).name = in_.Str(s.substr(b, e - b)), E(x).nameSpan = E(x).span = at;
    AddRef(RefKind::Expr, at, x);
  };
  for (size_t p = 0; p < s.size(); p++) {
    if (s[p] != '{') continue;
    if (p + 1 < s.size() && s[p + 1] == '{') {
      p++;
      continue;
    }
    const size_t z = s.find('}', p);
    if (z == s.npos) return;
    size_t e = p + 1;
    while (word(e)) e++;
    if (s[e] == '}' || s[e] == ':') name(p + 1, e);
    if (s[e] == ':')
      for (size_t q = e + 1; q < z; q++)
        if (s[q] == '$') {
          size_t b = q;
          while (b > e + 1 && word(b - 1)) b--;
          name(b, q);
        }
    p = z;
  }
}

// The names in what is not understood: a::b as a path, a alone as what may be a variable.
void Parser::Loose(uint32_t from, uint32_t to) {
  if (!bodies_) return;
  to = std::min(to, end_);
  const uint32_t limit = limit_;
  limit_ = to;
  for (uint32_t k = from; k < to; k++) {
    if (toks_[k].kind != T_Ident || (toks_[k].kw && toks_[k].kw < K_LastReserved && toks_[k].kw != K_self && toks_[k].kw != K_crate && toks_[k].kw != K_Self &&
                                     toks_[k].kw != K_super) || toks_[k].kw == K__)
      continue;
    if (k > from && (toks_[k - 1].kind == T_Dot || toks_[k - 1].kind == T_Dollar || toks_[k - 1].kind == T_ColonColon)) continue;
    if (IsAt(k + 1, T_ColonColon) && IsAt(k + 2, T_Ident)) {
      ExprId e = MakeName(k);
      while (IsAt(k + 1, T_ColonColon) && IsAt(k + 2, T_Ident)) k += 2, e = MakeMember(e, k, kPath);
      continue;
    }
    if (IsAt(k + 1, T_Colon) || IsAt(k + 1, T_Eq) || IsAt(k + 1, T_Bang)) continue;
    const ExprId e = MakeName(k);
    E(e).op = kLoose;
  }
  limit_ = limit;
}

// ---------------------------------------------------------------- patterns
ExprId Parser::Part(ExprId of, std::string_view name) {
  const ExprId e = NewExpr(ExprKind::Member, Pos());
  E(e).a = of, E(e).op = kBind, E(e).name = in_.Str(name);
  return e;
}

// by: 0 the value as it is, 1 ref, 2 ref mut
void Parser::Bind(uint32_t tok, ExprId value, uint8_t by) {
  const Token& t = toks_[tok];
  const Atom name = NameOf(t);
  if (alternative_ && std::find(names_.begin(), names_.end(), name) != names_.end()) {  // A(x) | B(x): the same x
    E(MakeName(tok)).op = kBind;
    return;
  }
  names_.push_back(name);
  if (by) {
    const ExprId r = NewExpr(ExprKind::Unary, t.pos);
    E(r).a = value, E(r).op = kAddr, E(r).name = by == 2 ? in_.Str("mut") : 0;
    value = r;
  }
  const DeclId parent = parent_;
  parent_ = fn_ != kNone ? fn_ : parent_;
  const DeclId d = NewDecl(DeclKind::Local, F_Local, name, SpanOf(t), t.pos);
  parent_ = parent;
  D(d).init = value;
  if (region_ != Tri::Yes) D(d).flags |= region_ == Tri::No ? F_Off : F_Cfg;
  D(d).visible = {t.end() < text_.size() ? t.end() : t.pos, 1};
  bound_.push_back(d);
}

void Parser::Pattern(ExprId value, bool alternatives) {
  if (alternatives) Accept(T_Bar);
  const bool was = alternative_;
  PatternOne(value);
  while (alternatives && Is(T_Bar)) {
    i_++;
    alternative_ = true;
    PatternOne(value);
  }
  alternative_ = was;
}

void Parser::PatternOne(ExprId value) {
  Deeper deeper(depth_);
  const uint32_t start = Pos();
  if (depth_ > kDeep) {
    Error();
    i_ = Find(T_Comma, T_Eq);
    return;
  }
  auto range = [&] {  // behind a literal or path: ..= b
    if (!Is(T_DotDot) && !Is(T_DotDotEq)) return;
    i_++;
    Accept(T_Minus);
    if (Is(T_Number) || Is(T_Char) || Is(T_String)) i_++;
    else if (Is(T_Ident) && !Kw(K_if) && !Kw(K_in)) PathExpr(NoStruct);
  };
  auto list = [&](auto&& each) {  // ( a, .., b ): each(index from the start, or from the end)
    const uint32_t z = Behind(i_), limit = limit_;
    limit_ = Close(i_), i_++;
    int count = 0, rest = -1;
    for (uint32_t k = i_; k < limit_;) {  // how many there are
      if (toks_[k].kind == T_Comma) count++;
      k = Opens(toks_[k].kind) ? Behind(k) : k + 1;
      if (k >= limit_ && toks_[limit_ - 1].kind != T_Comma) count++;
    }
    for (int n = 0; i_ < limit_ && !Stop(); n++) {
      const uint32_t at = i_;
      while (Is(T_Pound) && IsAt(i_ + 1, T_LBracket)) i_ = Behind(i_ + 1);
      if (Is(T_DotDot) && (IsAt(i_ + 1, T_Comma) || i_ + 1 >= limit_)) rest = n, i_++;
      else each(rest < 0 ? n : n - count);
      if (!Accept(T_Comma) && i_ < limit_) {
        Error();
        if (i_ == at) SkipOne();
      }
    }
    limit_ = limit, i_ = z;
    return count;
  };
  switch (Kind(i_)) {
    case T_Number: case T_String: case T_Char: i_++, range(); return;
    case T_Minus: i_++, Accept(T_Number), range(); return;
    case T_DotDot: case T_DotDotEq:
      i_++;
      Accept(T_Minus);
      if (Is(T_Number) || Is(T_Char)) i_++;
      else if (Is(T_Ident) && !Kw(K_if)) PathExpr(NoStruct);
      return;
    case T_Amp: case T_AndAnd: {
      const bool two = Is(T_AndAnd);
      i_++;
      AcceptKw(K_mut);
      ExprId v = NewExpr(ExprKind::Element, start);
      E(v).a = value, E(v).op = kDeref;
      if (two) {
        const ExprId w = NewExpr(ExprKind::Element, start);
        E(w).a = v, E(w).op = kDeref, v = w;
      }
      PatternOne(v);
      return;
    }
    case T_LParen: {
      const uint32_t open = i_, c = Close(i_), limit = limit_;
      i_++, limit_ = c;
      const bool comma = Is(T_DotDot) ? IsAt(i_ + 1, T_Comma) || i_ + 1 >= limit_ : Find(T_Comma) < limit_;
      if (!comma && i_ < limit_) {  // (p)
        Pattern(value);
        if (i_ < limit_) Error();
        limit_ = limit, i_ = Behind(open);
        return;
      }
      limit_ = limit, i_ = open;
      list([&](int n) { Pattern(Part(value, std::to_string(n))); });
      return;
    }
    case T_LBracket:
      list([&](int) {
        if (NameAt(i_) && IsAt(i_ + 1, T_At) && IsAt(i_ + 2, T_DotDot)) {
          Bind(i_, value, 0);
          i_ += 3;
          return;
        }
        const ExprId v = NewExpr(ExprKind::Element, Pos());
        E(v).a = value, E(v).op = kBind;
        Pattern(v);
      });
      return;
    case T_Lt: case T_ColonColon: break;
    case T_Ident: {
      const uint8_t kw = toks_[i_].kw;
      if (kw == K__) return void(i_++);
      if (kw == K_true || kw == K_false) return void(i_++);
      if (kw == K_box && NameAt(i_ + 1)) {
        i_++;
        const ExprId v = NewExpr(ExprKind::Element, start);
        E(v).a = value, E(v).op = kDeref;
        PatternOne(v);
        return;
      }
      if (kw == K_const && IsAt(i_ + 1, T_LBrace)) {
        i_++;
        Block();
        return;
      }
      uint8_t by = 0;
      bool plain = false;
      if (kw == K_ref) i_++, by = 1, plain = true;
      if (AcceptKw(K_mut)) by = by ? 2 : 0, plain = true;
      if (NameAt(i_)) {
        const char c = text_[toks_[i_].pos];
        const uint8_t next = Kind(i_ + 1);
        const bool path = next == T_ColonColon || next == T_LParen || next == T_LBrace || (next == T_Bang && Opens(Kind(i_ + 2))) || next == T_DotDotEq || next == T_DotDot;
        if (plain || (!path && (next == T_At || next == T_Colon || (let_ && next == T_Eq) || !(c >= 'A' && c <= 'Z')))) {
          const uint32_t tok = i_++;
          Bind(tok, value, by);
          if (Accept(T_At)) PatternOne(value);
          return;
        }
      } else if (plain) {
        Error();
        return;
      }
      break;
    }
    default: Error(); return;
  }
  // a path: a constant, S(..), S { .. }
  const uint32_t at = i_;
  const ExprId p = PathExpr(NoStruct);
  if (i_ == at) return;
  if (!Is(T_LParen) && !Is(T_LBrace)) return range();
  const TypeId t = TypeOfPath(p);
  const ExprId v = NewExpr(ExprKind::Cast, start);
  E(v).a = value, E(v).type = t, E(v).op = kBind;
  if (Is(T_LParen)) {
    list([&](int n) { Pattern(Part(v, std::to_string(n))); });
    return;
  }
  list([&](int) {
    if (Is(T_DotDot)) return void(i_++);
    if ((NameAt(i_) || Is(T_Number)) && IsAt(i_ + 1, T_Colon)) {
      const ExprId f = NewExpr(ExprKind::Member, start);
      E(f).a = v, E(f).op = kBind, E(f).name = NameOf(toks_[i_]), E(f).nameSpan = SpanOf(toks_[i_]);
      E(f).span = {start, E(f).nameSpan.end() - start};
      AddRef(RefKind::Expr, SpanOf(toks_[i_]), f);
      i_ += 2;
      Pattern(f);
      return;
    }
    uint32_t k = i_;
    AcceptKw(K_box);
    const bool ref = AcceptKw(K_ref), mut = AcceptKw(K_mut);
    k = i_;
    if (!NameAt(k)) return Error();
    const ExprId f = Part(v, Text(toks_[k]));
    i_++;
    Bind(k, f, ref ? (mut ? 2 : 1) : 0);
  });
}

}  // namespace lang::rust
