// Java statements.
#pragma optimize("s", on)
#include "parser.h"

namespace lang::java {

// ---------------------------------------------------------------- scopes and locals
void Parser::EndLocals(size_t from, size_t to, uint32_t end) {
  for (size_t i = from; i < to; i++) {
    Decl& d = D(locals_[i]);
    if (d.visible.len) continue;
    end = std::max(end, d.nameSpan.end());
    if (d.visible.pos >= end) d.visible.pos = d.nameSpan.pos;  // (the text ends in the head of a "for")
    d.visible.len = end - d.visible.pos;
  }
}

void Parser::CloseScope(const ScopeState& s, uint32_t end) {
  EndLocals(s.locals, locals_.size(), end);
  locals_.resize(s.locals);
}

void Parser::NoteLocal(DeclId d) { locals_.push_back(d); }

DeclId Parser::NewLocal(uint32_t tok, TypeId type, ExprId init, uint32_t flags) {
  DeclId d = NewDecl(DeclKind::Local, F_Local | flags, tok, toks_[tok].pos);
  D(d).type = type, D(d).init = init;
  D(d).visible.pos = toks_[tok].pos;
  locals_.push_back(d);
  return d;
}

// Which pattern variables are there when `e` turned out to be `when` (JLS 6.3.1).
void Parser::Flow(ExprId e, bool when, std::vector<DeclId>& out, int depth) const {
  if (!e || patterns_.empty() || depth > 200) return;
  const Expr& x = u_.exprs[e];
  if (x.kind == ExprKind::Unary && x.op == Op::Not) return Flow(x.a, !when, out, depth + 1);
  if (x.kind == ExprKind::Binary && x.op == Op::Logical) {
    if ((x.lit != Lit::Bool) != when) return;  // && tells about both sides when true, || when false
    Flow(x.a, when, out, depth + 1), Flow(x.b, when, out, depth + 1);
  } else if (x.kind == ExprKind::Is && when) {
    auto it = std::lower_bound(patterns_.begin(), patterns_.end(), x.span.pos, [&](const Pattern& p, uint32_t pos) { return u_.exprs[p.is].span.pos < pos; });
    for (; it != patterns_.end() && u_.exprs[it->is].span.pos < x.span.end(); ++it)
      if (it->is == e) out.push_back(it->local);
  }
}

// ---------------------------------------------------------------- blocks
bool Parser::ParseBlock() {  // at '{'
  ScopeState s = OpenScope();
  if (!Is(T_LBrace)) return Error(), true;
  Next();
  const bool on = ParseStatements();
  Expect(T_RBrace);
  CloseScope(s, PrevEnd());
  return on;
}

bool Parser::ParseStatements() {
  bool on = true;
  while (!AtEnd() && !Is(T_RBrace) && !Cancelled()) {
    const uint32_t at = i_;
    on = ParseStatement();
    if (i_ == at) SkipOne();
  }
  return on;
}

bool Parser::ParseEmbedded() {
  if (Is(T_LBrace)) return ParseBlock();
  if (AtEnd() || Is(T_RBrace)) return Error(), true;
  ScopeState s = OpenScope();
  const bool on = ParseStatement();
  CloseScope(s, PrevEnd());
  return on;
}

ExprId Parser::Paren() {
  if (!Expect(T_LParen)) return 0;
  ExprId e = ParseExpr();
  if (!Is(T_RParen)) {
    Error();
    // "if (a b) {": go on behind the bracket when it is near
    uint32_t open = kNone;
    for (uint32_t k = i_; k < limit_ && k < i_ + 64 && open == kNone; k++) {
      if (toks_[k].kind == T_RParen) open = k;
      if (toks_[k].kind == T_LParen || toks_[k].kind == T_Semi || toks_[k].kind == T_LBrace || toks_[k].kind == T_RBrace) break;
    }
    while (open != kNone && i_ < open) SkipOne();
  }
  Eat(T_RParen);
  return e;
}

// ---------------------------------------------------------------- declarations
// <type> <name> at token i, and what follows the name fits a declaration.
bool Parser::LooksLikeDecl(uint32_t i) {
  if (toks_[i].kind != T_Ident && !IsPrim(toks_[i])) return false;
  Scan s = ScanType(i);
  if (!s.end || toks_[s.end].kind != T_Ident) return false;
  const Token &name = toks_[s.end], &n = toks_[s.end + 1];
  if (s.certain) return true;
  // half-written code: "foo" on a line of its own and the next statement behind it
  const bool split = (name.flags & TF_NewLine) != 0;
  switch (n.kind) {
    case T_Semi: case T_Comma: case T_Eq: case T_Colon: return true;
    case T_LBracket: return n.kind == T_LBracket && toks_[s.end + 2].kind == T_RBracket;
    case T_LParen: case T_Lt: case T_Dot: return false;
  }
  return !split;
}

bool Parser::LocalType(uint32_t i) const {
  const uint8_t kw = TypeKw(i);
  if (kw == K_class) return toks_[i + 1].kind == T_Ident;
  return kw && (kw != K_enum || toks_[i + 1].kind == T_Ident);
}

void Parser::ParseLocalDecl(uint32_t flags, bool semicolon) {
  uint32_t start = Cur().pos;
  TypeId type = 0;
  if (IsKw(K_var) && T(1).kind == T_Ident && T(2).kind != T_LBracket) Next();
  else type = ParseType();
  for (;;) {
    if (!Is(T_Ident)) {
      Error();
      break;
    }
    const DeclId d = NewLocal(i_, type, 0, flags);
    Next();
    if (Is(T_LBracket)) {
      const TypeId t = ParseDims(type);
      D(d).type = t;
    }
    if (Eat(T_Eq)) {
      const ExprId e = ParseInitValue();
      D(d).init = e;
    }
    D(d).span = Between(start, PrevEnd());
    if (!Eat(T_Comma)) break;
    start = Cur().pos;
  }
  if (semicolon) Expect(T_Semi);
}

// ---------------------------------------------------------------- statements
bool Parser::ParseIf() {
  // an "else if" chain is a loop here, whatever its length
  const ScopeState all = OpenScope();
  bool on = false;
  std::vector<DeclId> hoist;
  for (;;) {
    Next();
    const ScopeState s = OpenScope();
    const ExprId cond = Paren();
    std::vector<DeclId> yes, no;
    Flow(cond, true, yes), Flow(cond, false, no);
    const bool through = ParseEmbedded();
    on |= through;
    for (DeclId d : yes) D(d).visible.len = std::max(PrevEnd(), D(d).nameSpan.end()) - D(d).visible.pos;
    if (!Reserved(Cur(), K_else)) {
      on = true;
      if (!through && s.locals == all.locals) hoist = no;
      break;
    }
    Next();
    if (!Reserved(Cur(), K_if)) {
      on |= ParseEmbedded();
      break;
    }
  }
  for (size_t i = all.locals; i < locals_.size(); i++)
    if (std::find(hoist.begin(), hoist.end(), locals_[i]) == hoist.end()) EndLocals(i, i + 1, PrevEnd());
  locals_.resize(all.locals);
  locals_.insert(locals_.end(), hoist.begin(), hoist.end());
  return on;
}

bool Parser::YieldAhead() const {  // at "yield"
  const Token& n = T(1);
  switch (n.kind) {
    case T_Ident: return !((n.flags & TF_NewLine) && T(2).kind == T_Eq);
    case T_LParen: case T_PlusPlus: case T_MinusMinus: case T_Plus: case T_Minus: return switches_ > 0;
  }
  return CanStartExpr(i_ + 1);
}

bool Parser::ParseStatement() {
  Deep deep(*this);
  if (deep.over) return SkipOne(), true;
  const Token &t = Cur(), &n = T(1);
  if (t.kind == T_Keyword) {
    switch (t.kw) {
      case K_if: return ParseIf();
      case K_else:
        Error();
        Next();
        return ParseEmbedded();
      case K_while: {
        const ScopeState s = OpenScope();
        Next();
        const ExprId cond = Paren();
        std::vector<DeclId> no;
        Flow(cond, false, no);
        ParseEmbedded();
        for (size_t i = s.locals; i < locals_.size(); i++)
          if (std::find(no.begin(), no.end(), locals_[i]) == no.end()) EndLocals(i, i + 1, PrevEnd());
        locals_.resize(s.locals);
        locals_.insert(locals_.end(), no.begin(), no.end());
        return true;
      }
      case K_do: {
        Next();
        ParseEmbedded();
        const ScopeState s = OpenScope();
        if (Reserved(Cur(), K_while)) {
          Next();
          Paren();
          Expect(T_Semi);
        } else {
          Error();
        }
        CloseScope(s, PrevEnd());
        return true;
      }
      case K_for: return ParseFor(), true;
      case K_switch: ParseSwitch(true); return true;
      case K_try: return ParseTry();
      case K_return: {
        Next();
        if (Eat(T_Semi)) return false;
        const ScopeState s = OpenScope();
        if (const ExprId e = ParseExpr()) rets_.push_back(e);
        Expect(T_Semi);
        CloseScope(s, PrevEnd());
        return false;
      }
      case K_throw: {
        Next();
        const ScopeState s = OpenScope();
        if (!Is(T_Semi)) ParseExpr();
        Expect(T_Semi);
        CloseScope(s, PrevEnd());
        return false;
      }
      case K_break:
      case K_continue:
        Next();
        if (Is(T_Ident) && !(Cur().flags & TF_NewLine)) {
          const ExprId e = New(ExprKind::Label, Cur().pos);
          E(e).name = Cur().aux, E(e).nameSpan = SpanOf(Cur());
          AddRef(RefKind::Expr, i_, e);
          Next();
          End(e);
        }
        Expect(T_Semi);
        return false;
      case K_synchronized:
        if (n.kind == T_LParen) {
          Next();
          Paren();
          return ParseEmbedded();
        }
        break;
      case K_assert: {
        Next();
        const ScopeState s = OpenScope();
        ParseExpr();
        if (Eat(T_Colon)) ParseExpr();
        Expect(T_Semi);
        CloseScope(s, PrevEnd());
        return true;
      }
      case K_case:
      case K_default:
      case K_catch:
      case K_finally:
        SkipOne();
        if (Is(T_LParen)) SkipOne();
        return true;
    }
  }
  if (t.kind == T_LBrace) return ParseBlock();
  if (t.kind == T_Semi) return Next(), true;
  if (t.kind == T_Ident) {
    if (n.kind == T_Colon) {  // a label
      const DeclId d = NewDecl(DeclKind::Label, F_Local, i_, t.pos);
      labels_.push_back(d);
      Next(), Next();
      if (AtEnd() || Is(T_RBrace)) return EndDecl(d), true;
      ParseStatement();
      EndDecl(d);
      D(d).visible = D(d).span;
      return true;  // (a break may lead here)
    }
    if (t.kw == K_yield && YieldAhead()) {
      Next();
      const ScopeState s = OpenScope();
      if (const ExprId e = ParseExpr()) yields_.push_back(e);
      Expect(T_Semi);
      CloseScope(s, PrevEnd());
      return false;
    }
  }
  if (t.kind == T_At || IsModifier(i_) || LocalType(i_)) {  // a class, or a variable with annotations or "final"
    const uint32_t start = t.pos, at = i_;
    const Span doc = DocAt(i_);
    const Mods m = ParseModifiers();
    if (LocalType(i_)) {
      ParseTypeDecl(TypeKw(i_), start, doc, m, nullptr);
      return true;
    }
    if (LooksLikeDecl(i_)) {
      ParseLocalDecl(m.flags & F_Readonly);
      return true;
    }
    if (i_ > at) Error();
    if (AtEnd() || Is(T_RBrace)) return true;
  } else if (LooksLikeDecl(i_)) {
    ParseLocalDecl(0);
    return true;
  }
  const ScopeState s = OpenScope();
  const uint32_t at = i_;
  ParseExpr();
  if (i_ != at) Expect(T_Semi);  // else the caller steps over it
  CloseScope(s, PrevEnd());
  return true;
}

void Parser::ParseFor() {
  const ScopeState s = OpenScope();
  Next();
  if (!Expect(T_LParen)) return CloseScope(s, PrevEnd());
  auto list = [&] {
    while (!AtEnd() && !Is(T_Semi) && !Is(T_RParen)) {
      const uint32_t at = i_;
      ParseExpr();
      if (i_ == at || !Eat(T_Comma)) break;
    }
  };
  const uint32_t start = Cur().pos;
  Mods m;
  if (Is(T_At) || Reserved(Cur(), K_final)) m = ParseModifiers();
  bool each = false;
  if (LooksLikeDecl(i_)) {
    // for (T x : e)
    const uint32_t name = ScanType(i_).end;
    if (toks_[name + 1].kind == T_Colon) {
      each = true;
      TypeId type = 0;
      if (IsKw(K_var) && T(1).kind == T_Ident) Next();
      else type = ParseType();
      DeclId d = kNone;
      if (Is(T_Ident)) {
        d = NewLocal(i_, type, 0, m.flags & F_Readonly);
        Next();
        D(d).span = Between(start, PrevEnd());
      }
      Eat(T_Colon);
      const uint32_t at = Cur().pos;
      const ExprId of = ParseExpr();
      const ExprId e = New(ExprKind::Element, at);
      E(e).a = of;
      End(e);
      if (d != kNone) D(d).init = e, D(d).visible.pos = PrevEnd();  // (not in what it goes over)
    } else {
      ParseLocalDecl(m.flags & F_Readonly, false);
    }
  } else {
    list();
  }
  if (!each) {
    Expect(T_Semi);
    if (!Is(T_Semi) && !Is(T_RParen)) ParseExpr();
    Expect(T_Semi);
    list();
  }
  if (!Is(T_RParen)) {
    Error();
    while (!AtEnd() && !Is(T_RParen) && !Is(T_LBrace) && !Is(T_RBrace) && !Is(T_Semi)) SkipOne();
  }
  Eat(T_RParen);
  ParseEmbedded();
  CloseScope(s, PrevEnd());
}

bool Parser::ParseTry() {
  const ScopeState all = OpenScope();
  Next();
  if (Is(T_LParen)) {
    Next();
    while (!AtEnd() && !Is(T_RParen)) {
      const uint32_t at = i_;
      Mods m;
      if (Is(T_At) || Reserved(Cur(), K_final)) m = ParseModifiers();
      if (LooksLikeDecl(i_)) ParseLocalDecl(F_Readonly, false);
      else ParseExpr();
      if (!Eat(T_Semi) && !Is(T_RParen)) {
        Error();
        if (i_ == at || Is(T_LBrace) || Is(T_RBrace)) break;
      }
    }
    Expect(T_RParen);
  }
  bool on = true;
  if (Is(T_LBrace)) on = ParseBlock();
  else Error();
  CloseScope(all, PrevEnd());
  for (;;) {
    if (Reserved(Cur(), K_catch)) {
      const ScopeState s = OpenScope();
      Next();
      if (Expect(T_LParen)) {
        const uint32_t start = Cur().pos;
        const Mods m = ParseModifiers();
        TypeId type = ParseType();
        if (Is(T_Bar)) {
          const TypeId u = NewType(TypeKind::Union, Ty(type).span.pos);
          size_t base = scratch_.size();
          if (type) scratch_.push_back(type);
          while (Eat(T_Bar))
            if (const TypeId t = ParseType()) scratch_.push_back(t);
          List l = Take(base);
          Ty(u).args = l;
          EndType(u);
          type = u;
        }
        if (Is(T_Ident)) {
          const DeclId d = NewLocal(i_, type, 0, m.flags & F_Readonly);
          Next();
          D(d).span = Between(start, PrevEnd());
        }
        Expect(T_RParen);
      }
      if (Is(T_LBrace)) on |= ParseBlock();
      else Error();
      CloseScope(s, PrevEnd());
    } else if (Reserved(Cur(), K_finally)) {
      Next();
      if (Is(T_LBrace)) on &= ParseBlock();
      else Error();
    } else {
      return on;
    }
  }
}

}  // namespace lang::java
