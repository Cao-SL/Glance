// C / C++ statements, and what tells a declaration from an expression.
#include "parser.h"

namespace lang::cpp {

// ---------------------------------------------------------------- scopes and locals
void Parser::MarkVar(Atom a) {
  if (!a) return;
  if (a >= local_.size()) local_.resize(std::max<size_t>(u_.atoms.size(), a + 1));
  if (local_[a] == 0xFFFF) return;
  local_[a]++;
  vars_.push_back(a);
}

void Parser::AddLocal(DeclId d, bool var) {
  Decl& x = D(d);
  x.visible.pos = x.nameSpan.len ? x.nameSpan.pos : x.span.pos;
  locals_.push_back(d);
  if (var) MarkVar(x.name);
}

void Parser::CloseScope(const ScopeState& s, uint32_t end) {
  for (size_t i = s.locals; i < locals_.size(); i++) {
    Decl& d = D(locals_[i]);
    if (!d.visible.len) d.visible.len = std::max({end, d.nameSpan.end(), d.visible.pos}) - d.visible.pos;
  }
  if (locals_.size() > s.locals) locals_.resize(s.locals);
  while (vars_.size() > s.vars) {
    local_[vars_.back()]--;
    vars_.pop_back();
  }
  scopeStart_ = s.start;
}

DeclId Parser::NewLocal(uint32_t tok, TypeId type, ExprId init, uint32_t flags) {
  DeclId d = NewDecl(DeclKind::Local, F_Local | flags, tok, toks_[tok].pos);
  D(d).type = type, D(d).init = init;
  EndDecl(d);
  D(d).span = D(d).nameSpan;
  AddLocal(d, true);
  return d;
}

// ---------------------------------------------------------------- blocks
void Parser::ParseBlock() {  // at '{'
  ScopeState s = OpenScope();
  Next();
  ParseStatements();
  Expect(T_RBrace);
  CloseScope(s, PrevEnd());
}

void Parser::ParseStatements() {
  while (!AtEnd() && !Is(T_RBrace)) {
    if (Cancelled()) return;
    uint32_t at = i_;
    ParseStatement();
    if (i_ == at) SkipOne();
  }
}

void Parser::ParseEmbedded() {
  if (Is(T_LBrace)) return ParseBlock();
  if (AtEnd() || Is(T_RBrace)) return Error();
  ScopeState s = OpenScope();
  ParseStatement();
  CloseScope(s, PrevEnd());
}

// ---------------------------------------------------------------- declaration or expression?
// Two names next to each other are a declaration. "a * b", "a & b" is one when it could be nothing else of use: at the
// start of a statement (or in front of the "=" of a condition), unless a is known to be a variable.
bool Parser::LooksLikeDecl(DeclAt at) {
  const Token& t = Cur();
  uint32_t i = i_;
  if (t.kind == T_Keyword) {
    switch (t.kw) {
      case K_const: case K_constexpr: case K_static: case K_extern: case K_register: case K_typedef: case K_struct: case K_class:
      case K_union: case K_enum: case K_volatile: case K_thread_local: case K___thread: case K__Thread_local: case K_alignas:
      case K___declspec: case K_constinit: case K_inline: case K___inline: case K___forceinline: case K__Atomic: case K___unaligned:
      case K___attribute__: case K_consteval: case K___const:
        return true;
      case K_auto: return T(1).kind != T_LParen && T(1).kind != T_LBrace;
      case K___extension__: return T(1).kind == T_Keyword;
      case K_decltype: case K_typename: case K_typeof: case K___typeof__: {
        Scan s = ScanType(i);
        return s.end && (toks_[s.end].kind == T_Ident || toks_[s.end].kind == T_LBracket);
      }
    }
    if (!IsPrimKw(t.kw)) return false;
    uint32_t k = i + 1;
    while (toks_[k].kind == T_Keyword && IsPrimKw(toks_[k].kw)) k++;
    if (toks_[k].kind == T_LBrace) return false;
    if (toks_[k].kind != T_LParen) return true;
    uint32_t u = SkipNoise(k + 1), z = BehindPair(k);
    uint8_t c = toks_[u].kind;
    return z && (c == T_Star || c == T_Amp || c == T_AndAnd || (c == T_Ident && toks_[u + 1].kind == T_ColonColon)) &&
           (toks_[z].kind == T_LParen || toks_[z].kind == T_LBracket);
  }
  if (t.kind != T_Ident && t.kind != T_ColonColon) return false;
  if (IsNoise(i)) {
    i = SkipNoise(i);
    if (toks_[i].kind == T_Keyword) return toks_[i].kw < K_LastCommon && !(toks_[i].flags & TF_NewLine);
    if (toks_[i].kind != T_Ident && toks_[i].kind != T_ColonColon) return false;
  }
  Scan s = ScanType(i);
  if (!s.end) return false;
  uint32_t k = s.end;
  const Token& n = toks_[k];
  const bool plain = !s.dotted && !s.generic && !s.pointer && !s.certain;
  if (n.kind == T_Keyword) {
    if (n.kw == K_auto && !s.pointer) return true;  // Concept<T> auto x
    if (!plain || (n.flags & TF_NewLine)) return false;
    return IsPrimKw(n.kw) || n.kw == K_static || n.kw == K_struct || n.kw == K_auto || n.kw == K_constexpr || n.kw == K_enum;  // MACRO int x;
  }
  if (n.kind == T_LParen) {  // T (*f)(int), T (&a)[3]
    uint32_t z = BehindPair(k), u = SkipNoise(k + 1);
    if (!z || at != DeclAt::Statement || (toks_[u].kind != T_Star && toks_[u].kind != T_Amp) || toks_[u + 1].kind != T_Ident) return false;
    if (toks_[z].kind != T_LParen && toks_[z].kind != T_LBracket) return false;
    if (s.certain || (s.generic && !s.pointer)) return true;
    Atom a = toks_[s.name].aux;
    if (IsLocalVar(a)) return false;
    if (!s.pointer && (Hint(a) & (N_Type | N_Used))) return true;
    uint8_t e = toks_[Behind(z)].kind;
    return toks_[u + 2].kind == T_RParen && (e == T_Eq || e == T_Semi);
  }
  if (n.kind != T_Ident) return false;
  if (IsNoise(k)) k = SkipNoise(k);
  if (toks_[k].kind != T_Ident) return false;
  if ((n.flags & TF_NewLine) && !s.certain && !s.generic) return false;  // "FOO" or half a statement on the line before
  const Token& m = toks_[k + 1];
  if (!s.pointer) {
    switch (m.kind) {
      case T_Semi: return true;
      case T_Eq: case T_LBrace: return true;
      case T_Comma: case T_LParen: case T_LBracket: return true;
      case T_Colon: return at == DeclAt::For;
      case T_Star: case T_Amp: case T_AndAnd: return at == DeclAt::Statement && plain && toks_[k + 2].kind == T_Ident;  // MACRO T *x
      case T_Ident: return !(m.flags & TF_NewLine) || Caps(k + 1);
      case T_ColonColon:
      case T_Lt: {
        Scan y = ScanType(k);
        return y.end && toks_[y.end].kind == T_Ident;
      }
    }
    return false;
  }
  const uint8_t star = toks_[s.end - 1].kind;
  switch (m.kind) {
    case T_Eq: case T_LBrace: break;
    case T_Colon:
      if (at != DeclAt::For) return false;
      break;
    case T_Semi: case T_Comma: case T_LParen: case T_LBracket:
      if (at == DeclAt::Condition) return false;
      break;
    case T_Ident: 
      if (!TrailingAt(k + 1)) return false;
      break;
    default: return false;
  }
  if (s.certain) return true;
  Atom a = toks_[s.name].aux;
  uint8_t h = Hint(a);
  if (!s.dotted) {
    if (IsLocalVar(a)) return false;
    if (h & N_Type) return true;
    if ((h & N_Var) && !(h & N_Used)) return false;
  }
  CPP_STAT(guesses++);
  if (star == T_AndAnd && !(h & N_Used) && !s.generic) return m.kind == T_Eq && at == DeclAt::Statement;  // ok && run(x);
  return true;
}

void Parser::LocalDecl(bool single) {
  uint32_t start = Cur().pos;
  Span doc = DocAt(i_);
  size_t heads = heads_.size();
  Ctx c;
  c.scope = S_Local;
  c.decl = parent_;
  Specs s;
  CPP_STAT(decls++);
  if (!ParseSpecs(s, SpecAt::Decl, c, start, doc, heads)) return;
  if (Is(T_Semi) && !single) {
    Next();
    if (s.def != kNone) EndDecl(s.def);
    return;
  }
  uint32_t k = i_;
  while (toks_[k].kind == T_Amp || toks_[k].kind == T_AndAnd) k++;
  if (toks_[k].kind == T_LBracket && s.has && !s.type) {
    i_ = k;
    return ParseBinding(start, 0, !single);
  }
  if (single && s.def != kNone && !Is(T_Ident) && !Is(T_Star)) return;
  Declarators(c, s, start, doc, heads, single);
}

// auto [a, b] = from: each name is the component "0", "1", ... of it
void Parser::ParseBinding(uint32_t start, ExprId from, bool semicolon) {
  size_t base = scratch_.size();
  Next();
  while (!AtEnd() && !Is(T_RBracket)) {
    ParseAttributes();
    if (Is(T_Ellipsis)) Next();
    if (!Is(T_Ident)) {
      SkipOne();
      continue;
    }
    DeclId d = NewLocal(i_, 0, 0);
    scratch_.push_back(d);
    Next();
    ParseAttributes();
    if (!Eat(T_Comma) && !Is(T_RBracket)) Error();
  }
  Expect(T_RBracket);
  uint32_t end = PrevEnd();
  if (!from && !Is(T_Colon)) {
    if (Eat(T_Eq)) {
      from = Is(T_LBrace) ? ParseBraces() : ParseExpr(P_Assign);
    } else if (Is(T_LBrace)) {
      from = ParseBraces();
    } else if (Eat(T_LParen)) {
      from = ParseExpr(P_Assign);
      Expect(T_RParen);
    } else {
      Error();
    }
  }
  if (from)
    for (size_t i = base; i < scratch_.size(); i++) {
      DeclId d = scratch_[i];
      ExprId m = Member(from, in_.Str(std::to_string(i - base)), Span(), Op::None, start);
      E(m).span = Between(start, end);
      D(d).init = m;
    }
  if (semicolon) {
    scratch_.resize(base);
    if (!Eat(T_Semi)) Error();
  }  // (else ParseFor takes the ids)
}

// ---------------------------------------------------------------- statements
void Parser::ExprStatement() {
  uint32_t at = i_;
  const bool macro = Is(T_Ident) && Caps(i_);
  ParseExpr(P_Comma);
  if (i_ == at) return;  // the caller steps over it
  if (Eat(T_Semi)) return;
  const Token &p = toks_[i_ - 1], &t = Cur();
  bool complete = p.kind == T_RParen || (p.kind == T_Ident && macro);
  if (complete && (t.kind == T_LBrace || t.kind == T_RBrace || AtEnd() || (t.flags & TF_NewLine) || macro)) return;  // MACRO(x) { ... }
  Error();
  if (t.flags & TF_NewLine) return;
  while (!AtEnd() && !Is(T_Semi) && !Is(T_RBrace) && !Is(T_LBrace) && !(Cur().flags & TF_NewLine)) SkipOne();
  Eat(T_Semi);
}

void Parser::ParseCondition(bool) {  // behind '(': [init;] condition )
  for (int part = 0; part < 2; part++) {
    if (!Is(T_Semi) && !Is(T_RParen)) {
      if (Res(Cur(), K_using)) {
        Ctx c;
        c.scope = S_Local;
        ParseUsing(c, Cur().pos, Span(), heads_.size());
        continue;
      }
      if (LooksLikeDecl(DeclAt::Condition)) LocalDecl(true);
      else ParseExpr(P_Comma);
    }
    if (!Eat(T_Semi)) break;
  }
  if (Eat(T_RParen)) return;
  Error();
  // go on behind the bracket when it is near
  uint32_t close = kNone;
  for (uint32_t k = i_; k < limit_ && k < i_ + 64 && close == kNone; k++) {
    if (toks_[k].kind == T_RParen) close = k;
    if (toks_[k].kind == T_LParen || toks_[k].kind == T_Semi || toks_[k].kind == T_LBrace || toks_[k].kind == T_RBrace) break;
  }
  while (close != kNone && i_ < close) SkipOne();
  Eat(T_RParen);
}

void Parser::ParseFor() {
  ScopeState s = OpenScope();
  Next();
  if (Res(Cur(), K_co_await)) Next();
  if (Is(T_Ident)) Next();  // for each (
  if (!Expect(T_LParen)) return CloseScope(s, PrevEnd());
  bool range = false;
  for (int part = 0; part < 2 && !range; part++) {  // for (init; x : c)
    if (part && !LooksLikeDecl(DeclAt::For)) break;
    if (Is(T_Semi)) {
      Next();
      continue;
    }
    if (!LooksLikeDecl(DeclAt::For)) {
      if (Res(Cur(), K_using)) {
        Ctx c;
        c.scope = S_Local;
        ParseUsing(c, Cur().pos, Span(), heads_.size());
        continue;
      }
      if (!Is(T_RParen)) ParseExpr(P_Comma);
      if (!Expect(T_Semi)) break;
      continue;
    }
    uint32_t start = Cur().pos;
    size_t before = locals_.size(), base = scratch_.size();
    LocalDecl(true);
    if (Is(T_Colon)) {
      range = true;
      Next();
      ExprId el = New(ExprKind::Element, start);
      ExprId of = Is(T_LBrace) ? ParseBraces() : ParseExpr(P_Comma);
      E(el).a = of;
      End(el);
      if (scratch_.size() > base) {  // for (auto [a, b] : c)
        for (size_t i = base; i < scratch_.size(); i++) {
          ExprId m = Member(el, in_.Str(std::to_string(i - base)), Span(), Op::None, start);
          D(scratch_[i]).init = m;
        }
      } else if (locals_.size() > before) {
        DeclId d = locals_[before];
        if (D(d).kind == DeclKind::Local) D(d).init = el;
      }
    }
    scratch_.resize(base);
    if (!range && !Eat(T_Semi)) {
      Error();
      break;
    }
  }
  if (!range && !Is(T_RParen)) {
    if (!Is(T_Semi)) {
      if (LooksLikeDecl(DeclAt::Condition)) LocalDecl(true);
      else ParseExpr(P_Comma);
    }
    if (Is(T_Semi)) {
      Next();
      if (!Is(T_RParen)) ParseExpr(P_Comma);
    }
  }
  if (!Is(T_RParen)) {
    Error();
    while (!AtEnd() && !Is(T_RParen) && !Is(T_LBrace) && !Is(T_RBrace)) SkipOne();
  }
  Eat(T_RParen);
  ParseEmbedded();
  CloseScope(s, PrevEnd());
}

void Parser::ParseTry() {  // at try, or at the first catch
  if (!Res(Cur(), K_catch)) {
    Next();
    if (Is(T_LBrace)) ParseBlock();
    else Error();
  }
  for (;;) {
    if (Res(Cur(), K_catch)) {
      ScopeState s = OpenScope();
      Next();
      if (Expect(T_LParen)) {
        if (!Eat(T_Ellipsis)) {
          uint32_t start = Cur().pos;
          Specs x;
          Ctx c;
          c.scope = S_Local;
          ParseSpecs(x, SpecAt::Param, c, start, Span(), heads_.size());
          Dtor d = ScanDtor(i_, SpecAt::Param, c, x, true);
          DeclId l = kNone;
          if (d.name != kNone && d.kind == 0 && d.name < limit_) l = NewLocal(d.name, 0, 0);
          d.baseConst = x.isConst;
          TypeId t = BuildDtor(x.type, d, l, start);
          if (l != kNone) {
            D(l).type = t;
            D(l).span = Between(start, std::max(PrevEnd(), D(l).nameSpan.end()));
          }
        }
        if (!Eat(T_RParen)) {
          Error();
          while (!AtEnd() && !Is(T_RParen) && !Is(T_LBrace) && !Is(T_RBrace)) SkipOne();
          Eat(T_RParen);
        }
      }
      if (Is(T_LBrace)) ParseBlock();
      else Error();
      CloseScope(s, PrevEnd());
    } else if (Res(Cur(), K___except)) {
      Next();
      if (Expect(T_LParen)) {
        ParseExpr(P_Comma);
        Expect(T_RParen);
      }
      if (Is(T_LBrace)) ParseBlock();
      else Error();
    } else if (Res(Cur(), K___finally)) {
      Next();
      if (Is(T_LBrace)) ParseBlock();
      else Error();
    } else {
      return;
    }
  }
}

void Parser::ParseStatement() {
  Deep deep(*this);
  if (deep.over) return SkipOne();
  CPP_STAT(stmts++);
  if (Is(T_LBracket) && T(1).kind == T_LBracket) ParseAttributes();
  const Token &t = Cur(), &n = T(1);
  auto cond = [&] {
    if (Eat(T_LParen)) ParseCondition();
    else Error();
  };
  switch (t.kind) {
    case T_LBrace: return ParseBlock();
    case T_Semi: return Next();
    case T_RBrace: case T_End: return;
    case T_Ident:
      if (n.kind == T_Colon) {  // a label
        DeclId d = NewDecl(DeclKind::Label, F_Local, i_, t.pos);
        labels_.push_back(d);
        D(d).visible = D(d).nameSpan;
        Next(), Next();
        return EndDecl(d);
      }
      if (LooksLikeDecl(DeclAt::Statement)) return LocalDecl(false);
      return ExprStatement();
    case T_Keyword: break;
    default:
      if (t.kind == T_ColonColon && LooksLikeDecl(DeclAt::Statement)) return LocalDecl(false);
      return ExprStatement();
  }
  switch (t.kw) {
    case K_if: {
      // an "else if" chain is a loop here, whatever its length
      ScopeState s = OpenScope();
      for (;;) {
        Next();
        if (Res(Cur(), K_constexpr)) Next();
        if (Is(T_Ident) && T(1).kind == T_LParen) Next();  // if CONSTEXPR (
        if (Is(T_Bang) && Res(T(1), K_consteval)) Next();
        if (Res(Cur(), K_consteval)) Next();
        else cond();
        ParseEmbedded();
        if (!Res(Cur(), K_else)) break;
        Next();
        if (!Res(Cur(), K_if)) {
          ParseEmbedded();
          break;
        }
      }
      return CloseScope(s, PrevEnd());
    }
    case K_else:
      Error();
      Next();
      return ParseEmbedded();
    case K_while: case K_switch: {
      ScopeState s = OpenScope();
      Next();
      cond();
      ParseEmbedded();
      return CloseScope(s, PrevEnd());
    }
    case K_do:
      Next();
      ParseEmbedded();
      if (Res(Cur(), K_while)) {
        Next();
        cond();
        if (!Eat(T_Semi) && !(Cur().flags & TF_NewLine) && !Is(T_RBrace)) Error();
      } else {
        Error();
      }
      return;
    case K_for: return ParseFor();
    case K_case:
      Next();
      ParseExpr(P_Assign);
      if (Eat(T_Ellipsis)) ParseExpr(P_Assign);
      if (!Eat(T_Colon)) Error();
      return;
    case K_default:
      Next();
      if (!Eat(T_Colon)) Error();
      return;
    case K_try: case K___try: return ParseTry();
    case K_catch: case K___except: case K___finally: Error(); return ParseTry();
    case K_return: case K_co_return: {
      Next();
      if (Eat(T_Semi)) return;
      ExprId e = Is(T_LBrace) ? ParseBraces() : ParseExpr(P_Comma);
      if (e) rets_.push_back(e);
      if (!Eat(T_Semi)) {
        Error();
        while (!AtEnd() && !Is(T_Semi) && !Is(T_RBrace) && !Is(T_LBrace) && !(Cur().flags & TF_NewLine)) SkipOne();
        Eat(T_Semi);
      }
      return;
    }
    case K_break: case K_continue: case K___leave:
      Next();
      Expect(T_Semi);
      return;
    case K_goto:
      Next();
      if (Is(T_Ident)) Named(ExprKind::Label);
      else ParseExpr(P_Comma);
      Expect(T_Semi);
      return;
    case K_asm: case K___asm: case K___asm__:
      Next();
      while (Is(T_Keyword) && (IsKw(K_volatile) || IsKw(K___volatile__) || IsKw(K_goto) || IsKw(K_inline))) Next();
      if (Is(T_LBrace) || Is(T_LParen)) {
        uint32_t z = Behind(i_);
        Names(i_, z);
        i_ = z;
      } else {
        while (!AtEnd() && !(Cur().flags & TF_NewLine) && !Is(T_RBrace) && !Is(T_Semi)) Names(i_, i_ + 1), Next();
      }
      Eat(T_Semi);
      return;
    case K_using: case K_static_assert: case K__Static_assert: case K_namespace: case K_template: {
      Ctx c;
      c.scope = S_Local;
      c.decl = kNone;
      for (DeclId p = parent_; p != kNone && c.decl == kNone; p = D(p).parent)
        if (D(p).kind == DeclKind::Namespace) c.decl = p;
      return ParseDeclaration(c);
    }
    case K_public: case K_private: case K_protected:
      Error();
      Next();
      Eat(T_Colon);
      return;
    case K___pragma: case K__Pragma:
      ParseAttributes();
      return;
  }
  if (LooksLikeDecl(DeclAt::Statement)) return LocalDecl(false);
  ExprStatement();
}

}  // namespace lang::cpp
