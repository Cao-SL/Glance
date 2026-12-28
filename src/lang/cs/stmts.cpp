// C# statements.
#include "parser.h"

namespace lang::cs {

// ---------------------------------------------------------------- scopes and locals
void Parser::EndLocals(size_t from, size_t to, uint32_t end) {
  for (size_t i = from; i < to; i++) {
    Decl& d = D(locals_[i]);
    if (!d.visible.len) d.visible.len = std::max(end, d.nameSpan.end()) - d.visible.pos;
  }
}

void Parser::CloseScope(const ScopeState& s, uint32_t end) {
  EndLocals(s.locals, locals_.size(), end);
  locals_.resize(s.locals);
  scopeStart_ = s.start;
}

DeclId Parser::NewLocal(uint32_t tok, TypeId type, ExprId init, uint32_t flags) {
  DeclId d = NewDecl(DeclKind::Local, F_Local | flags, tok, toks_[tok].pos);
  D(d).type = type, D(d).init = init;
  D(d).visible.pos = toks_[tok].pos;
  locals_.push_back(d);
  return d;
}

// ---------------------------------------------------------------- blocks
void Parser::ParseBlock() {  // at '{'
  ScopeState s = OpenScope();
  Next();
  ParseStatements(T_RBrace);
  Expect(T_RBrace);
  CloseScope(s, PrevEnd());
}

void Parser::ParseStatements(uint8_t until) {
  while (!AtEnd() && !Is(until)) {
    if (AtBoundary() || Cancelled()) return;
    uint32_t at = i_;
    ParseStatement();
    if (i_ == at && !AtBoundary()) SkipOne();
  }
}

void Parser::ParseEmbedded() {
  if (Is(T_LBrace)) return ParseBlock();
  if (AtEnd() || Is(T_RBrace) || AtBoundary()) return Error();
  ScopeState s = OpenScope();
  ParseStatement();
  CloseScope(s, PrevEnd());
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
  if (toks_[i].kind != T_Ident && toks_[i].kind != T_Keyword && toks_[i].kind != T_LParen) return false;
  Scan s = ScanType(i);
  if (!s.end || toks_[s.end].kind != T_Ident) return false;
  const Token &name = toks_[s.end], &n = toks_[s.end + 1];
  if (toks_[i].kind == T_Ident && toks_[i].kw == K_await && !s.dotted && !s.generic) return false;
  if ((name.kw == K_with && n.kind == T_LBrace) || (query_ && QueryKw(s.end))) return false;
  // half-written code: "foo" on a line of its own and the next statement behind it
  bool split = (name.flags & TF_NewLine) && !s.certain;
  switch (n.kind) {
    case T_Semi: case T_Comma: return true;
    case T_Eq: return true;
    case T_LParen: {
      if (!split) return true;
      uint8_t z = toks_[Behind(s.end + 1)].kind;
      return z == T_LBrace || z == T_FatArrow;
    }
    case T_Lt: return !split;
    case T_Keyword: return n.kw == K_in || !split;
  }
  return !split && n.kind != T_Dot && n.kind != T_Colon;
}

void Parser::ParseLocalDecl(uint32_t flags, bool semicolon) {
  uint32_t start = Cur().pos;
  TypeId type = ParseType();
  if (type && Ty(type).kind == TypeKind::Ref) {
    flags |= F_Ref;
    type = Ty(type).a;
  }
  for (;;) {
    if (!Is(T_Ident)) {
      Error();
      break;
    }
    DeclId d = NewLocal(i_, type, 0, flags);
    Next();
    if (Is(T_LBracket)) {
      Next();
      size_t base = scratch_.size();
      if (!Is(T_RBracket)) ParseExpr();
      scratch_.resize(base);
      Expect(T_RBracket);
    }
    if (Eat(T_Eq)) {
      ExprId e = ParseInitValue();
      D(d).init = e;
    }
    D(d).span = Between(start, PrevEnd());
    if (!Eat(T_Comma)) break;
    start = Cur().pos;
  }
  if (semicolon) Expect(T_Semi);
}

void Parser::ParseLocalFunction() {
  Deep deep(*this);
  if (deep.over) return SkipOne();
  uint32_t start = Cur().pos;
  Span doc = DocAt(i_);
  ParseAttributes();
  Mods m = ParseModifiers();
  TypeId type = ParseType();
  if (!Is(T_Ident)) return Error();
  DeclId d = NewDecl(DeclKind::Function, F_Local | m.flags, i_, start);
  D(d).type = type, D(d).doc = doc;
  // usable in the whole block, also in front of it
  D(d).visible.pos = scopeStart_;
  locals_.push_back(d);
  Next();
  DeclId tp = (DeclId)u_.decls.size();
  if (Is(T_Lt)) ParseTypeParams(d);
  DeclId tpEnd = (DeclId)u_.decls.size();
  if (Expect(T_LParen)) ParseParams(d, T_RParen);
  FunctionRest(d, tp, tpEnd);
}

// ---------------------------------------------------------------- statements
void Parser::ExprStatement() {
  uint32_t at = i_;
  ParseExpr();
  if (i_ == at) return;  // the caller steps over it
  Expect(T_Semi);
}

void Parser::ParseStatement() {
  Deep deep(*this);
  if (deep.over) return SkipOne();
  const Token &t = Cur(), &n = T(1);
  if (t.kind == T_Keyword) {
    switch (t.kw) {
      case K_if: {
        // an "else if" chain is a loop here, whatever its length
        ScopeState chain{};
        bool open = false;
        for (;;) {
          Next();
          Paren();
          ParseEmbedded();
          if (!Reserved(Cur(), K_else)) break;
          Next();
          if (!open) chain = OpenScope(), open = true;
          if (!Reserved(Cur(), K_if)) {
            ParseEmbedded();
            break;
          }
        }
        if (open) CloseScope(chain, PrevEnd());
        return;
      }
      case K_else:
        Error();
        Next();
        return ParseEmbedded();
      case K_while: {
        ScopeState s = OpenScope();
        Next();
        Paren();
        ParseEmbedded();
        return CloseScope(s, PrevEnd());
      }
      case K_do: {
        Next();
        ParseEmbedded();
        ScopeState s = OpenScope();
        if (Reserved(Cur(), K_while)) {
          Next();
          Paren();
          Expect(T_Semi);
        } else {
          Error();
        }
        return CloseScope(s, PrevEnd());
      }
      case K_for: {
        ScopeState s = OpenScope();
        Next();
        if (Expect(T_LParen)) {
          auto list = [&] {
            while (!AtEnd() && !Is(T_Semi) && !Is(T_RParen)) {
              uint32_t at = i_;
              ParseExpr();
              if (i_ == at || !Eat(T_Comma)) break;
            }
          };
          if (Reserved(Cur(), K_ref) || LooksLikeDecl(i_) || (IsKw(K_scoped) && LooksLikeDecl(i_ + 1))) ParseLocalDecl(0, false);
          else list();
          Expect(T_Semi);
          list();
          Expect(T_Semi);
          ScopeState step = OpenScope();  // what the incrementors declare is only visible there
          list();
          CloseScope(step, PrevEnd());
          Expect(T_RParen);
        }
        ParseEmbedded();
        return CloseScope(s, PrevEnd());
      }
      case K_foreach: return ParseForeach();
      case K_switch:
        return ParseSwitch();
      case K_try: return ParseTry();
      case K_return: {
        Next();
        if (Eat(T_Semi)) return;
        ExprId e = ParseExpr();
        if (e) rets_.push_back(e);
        Expect(T_Semi);
        return;
      }
      case K_throw:
        Next();
        if (!Is(T_Semi)) ParseExpr();
        Expect(T_Semi);
        return;
      case K_break:
      case K_continue:
        Next();
        Expect(T_Semi);
        return;
      case K_goto:
        Next();
        if (Reserved(Cur(), K_case)) {
          Next();
          ParseExpr();
        } else if (Is(T_Ident)) {
          Named(ExprKind::Label);
        } else if (Reserved(Cur(), K_default)) {
          Next();
        }
        Expect(T_Semi);
        return;
      case K_lock:  // what the operand declares belongs to the block around it
        Next();
        Paren();
        return ParseEmbedded();
      case K_using:
      case K_fixed:
        if (n.kind == T_LParen) {
          ScopeState s = OpenScope();
          Next(), Next();
          if (LooksLikeDecl(i_) || Reserved(Cur(), K_ref)) ParseLocalDecl(F_Readonly, false);
          else ParseExpr();
          Expect(T_RParen);
          ParseEmbedded();
          return CloseScope(s, PrevEnd());
        }
        Next();
        return ParseLocalDecl(F_Readonly);
      case K_checked:
      case K_unchecked:
        if (n.kind != T_LBrace) break;
        Next();
        return ParseBlock();
      case K_const:
        Next();
        return ParseLocalDecl(F_Readonly | F_Const);
      case K_unsafe:
      case K_static:
      case K_extern: {
        if (t.kw == K_unsafe && n.kind == T_LBrace) {
          Next();
          return ParseBlock();
        }
        uint32_t k = i_ + 1, last = std::min(i_ + 8, n_ - 1);  // (more of them are no code: without a limit "static static ..." is quadratic)
        while (k < last && (Reserved(toks_[k], K_static) || Reserved(toks_[k], K_extern) || Reserved(toks_[k], K_unsafe) || ContextualModifier(k))) k++;
        if (!Reserved(toks_[k], K_ref) && !LooksLikeDecl(k)) break;
        return ParseLocalFunction();
      }
      case K_case:
      case K_default:
        if (t.kw == K_default && n.kind != T_Colon) break;
        SkipOne();
        return;
      case K_ref: {
        uint32_t k = i_ + 1 + (Reserved(n, K_readonly) ? 1 : 0);
        if (!LooksLikeDecl(k)) break;
        uint32_t e = ScanType(k).end;
        if (toks_[e + 1].kind == T_LParen || toks_[e + 1].kind == T_Lt) return ParseLocalFunction();
        return ParseLocalDecl(0);
      }
      case K_catch:
      case K_finally: {
        SkipOne();
        if (Is(T_LParen)) SkipOne();
        return;
      }
    }
  }
  switch (t.kind) {
    case T_LBrace: return ParseBlock();
    case T_Semi: return Next();
    case T_LBracket: {  // attributes of a local function, or a collection expression
      uint32_t k = i_;
      while (toks_[k].kind == T_LBracket) k = Behind(k);
      if (toks_[k].kind == T_Ident || toks_[k].kind == T_Keyword) return ParseLocalFunction();
      break;
    }
    case T_Ident: {
      if (n.kind == T_Colon) {  // a label
        DeclId d = NewDecl(DeclKind::Label, F_Local, i_, t.pos);
        labels_.push_back(d);
        Next(), Next();
        return EndDecl(d);
      }
      if (t.kw == K_yield && n.kind == T_Keyword && (n.kw == K_return || n.kw == K_break)) {
        if (fn_ != kNone) D(fn_).flags |= F_Generator;
        Next(), Next();
        if (n.kw == K_return) {
          ExprId e = ParseExpr();
          if (e) rets_.push_back(e);
        }
        Expect(T_Semi);
        return;
      }
      if (t.kw == K_await && n.kind == T_Keyword && (n.kw == K_foreach || n.kw == K_using)) {
        Next();
        return ParseStatement();
      }
      if (ContextualModifier(i_) && LooksLikeDecl(i_ + 1)) return ParseLocalFunction();
      if (t.kw == K_scoped && (Reserved(n, K_ref) || LooksLikeDecl(i_ + 1))) {
        if (Reserved(n, K_ref)) Next();
        return ParseLocalDecl(0);
      }
      break;
    }
  }
  if (LooksLikeDecl(i_)) {
    uint32_t e = ScanType(i_).end;
    if (toks_[e + 1].kind == T_LParen || toks_[e + 1].kind == T_Lt) return ParseLocalFunction();
    return ParseLocalDecl(0);
  }
  ExprStatement();
}

void Parser::ParseForeach() {
  ScopeState s = OpenScope();
  Next();
  if (!Expect(T_LParen)) return CloseScope(s, PrevEnd());
  size_t base = decons_.size();
  DeclId d = kNone;
  uint32_t start = Cur().pos;
  ExprId element = New(ExprKind::Element, start);
  if (Is(T_LParen) && Reserved(toks_[Behind(i_)], K_in)) {
    ParseDecon(0, false);
  } else if (IsKw(K_var) && T(1).kind == T_LParen) {
    Next();
    ParseDecon(0, true);
  } else {
    TypeId type = ParseType();
    uint32_t flags = F_Readonly;
    if (type && Ty(type).kind == TypeKind::Ref) type = Ty(type).a, flags = F_Ref;
    if (Is(T_Ident)) {
      d = NewLocal(i_, type, 0, flags);
      Next();
      D(d).span = Between(start, PrevEnd());
    } else {
      Error();
    }
  }
  ExprId of = 0;
  if (Reserved(Cur(), K_in)) {
    Next();
    of = ParseExpr();
  } else {
    Error();
  }
  E(element).a = of;
  End(element);
  if (d != kNone) D(d).init = element;
  PatchDecon(base, element);
  Expect(T_RParen);
  ParseEmbedded();
  CloseScope(s, PrevEnd());
}

void Parser::ParseSwitch() {
  Next();
  ExprId on = 0;
  if (Is(T_LParen)) {
    // switch (a, b): the brackets of a tuple are those of the statement
    on = ParseExpr(P_Unary);
  } else {
    Error();
  }
  if (!Is(T_LBrace)) return Error();
  ScopeState s = OpenScope();
  Next();
  while (!AtEnd() && !Is(T_RBrace) && !AtBoundary() && !Cancelled()) {
    uint32_t at = i_;
    size_t labels = locals_.size();
    while (Reserved(Cur(), K_case) || (Reserved(Cur(), K_default) && T(1).kind == T_Colon)) {
      bool def = IsKw(K_default);
      Next();
      if (!def) {
        ParsePattern(on, PatCtx::Case);
        if (Is(T_Ident) && IsKw(K_when)) {
          Next();
          ParseExpr();
        }
      }
      if (!Eat(T_Colon)) {
        Error();
        while (!AtEnd() && !Is(T_Colon) && !Is(T_Semi) && !Is(T_RBrace) && !Is(T_LBrace) && !(Cur().flags & TF_NewLine)) SkipOne();
        Eat(T_Colon);
      }
    }
    size_t labelsEnd = locals_.size();
    while (!AtEnd() && !Is(T_RBrace) && !Reserved(Cur(), K_case) && !(Reserved(Cur(), K_default) && T(1).kind == T_Colon)) {
      if (AtBoundary() || Cancelled()) break;
      uint32_t p = i_;
      ParseStatement();
      if (i_ == p && !AtBoundary()) SkipOne();
    }
    EndLocals(labels, labelsEnd, PrevEnd());  // pattern variables: this section only
    if (i_ == at) SkipOne();
  }
  Expect(T_RBrace);
  CloseScope(s, PrevEnd());
}

void Parser::ParseTry() {
  Next();
  if (Is(T_LBrace)) ParseBlock();
  else Error();
  for (;;) {
    if (Reserved(Cur(), K_catch)) {
      ScopeState s = OpenScope();
      Next();
      if (Eat(T_LParen)) {
        uint32_t start = Cur().pos;
        TypeId type = ParseType();
        if (Is(T_Ident)) {
          DeclId d = NewLocal(i_, type, 0);
          Next();
          D(d).span = Between(start, PrevEnd());
        }
        Expect(T_RParen);
      }
      if (Is(T_Ident) && IsKw(K_when)) {
        Next();
        Paren();
      }
      if (Is(T_LBrace)) ParseBlock();
      else Error();
      CloseScope(s, PrevEnd());
    } else if (Reserved(Cur(), K_finally)) {
      Next();
      if (Is(T_LBrace)) ParseBlock();
      else Error();
    } else {
      return;
    }
  }
}

}  // namespace lang::cs
