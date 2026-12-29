// The Go parser: statements and expressions (see parser.h, go.cpp). Only with ParseOptions::bodies.
#include "parser.h"

namespace lang::go {

// ---------------------------------------------------------------- scopes
void Parser::Bind(DeclId d, uint32_t from) {
  const Atom a = D(d).name;
  D(d).visible = {from, 0};
  if (!bodies_ || !a || a >= now_.size() || Text(Token{D(d).nameSpan.pos, D(d).nameSpan.len}) == "_") {
    D(d).visible = D(d).nameSpan;
    return;
  }
  bound_.push_back({a, d, now_[a]});
  now_[a] = (uint32_t)bound_.size();
}

void Parser::Close(const Scope& s, uint32_t end) {
  while (bound_.size() > s.base) {
    const Bound& b = bound_.back();
    Decl& d = D(b.decl);
    if (d.kind != DeclKind::Param && d.kind != DeclKind::TypeParam) {
      if (end > d.visible.pos) d.visible.len = end - d.visible.pos;
      else d.visible = d.nameSpan;
    }
    now_[b.name] = b.prev;
    bound_.pop_back();
  }
  scope_ = s.outer;
}

// ---------------------------------------------------------------- statements
void Parser::ParseFuncBody(DeclId fn) {
  const Scope s = Open();
  for (DeclId d = fn + 1; d < u_.decls.size(); d++) {
    if (D(d).parent != fn || (D(d).kind != DeclKind::Param && D(d).kind != DeclKind::TypeParam) || !D(d).name || D(d).name >= now_.size()) continue;
    bound_.push_back({D(d).name, d, now_[D(d).name]});
    now_[D(d).name] = (uint32_t)bound_.size();
  }
  const DeclId parent = parent_;
  const bool lit = noLit_;
  const size_t labels = labels_.size();
  parent_ = fn, noLit_ = false;
  const uint32_t start = Cur().pos;
  Next();
  ParseStatements();
  while (!AtEnd() && !Is(T_RBrace) && !Cancelled()) SkipOne(), ParseStatements();
  Expect(T_RBrace);
  const uint32_t end = PrevEnd();
  for (size_t i = labels; i < labels_.size(); i++) D(labels_[i]).visible = Between(start, end);
  labels_.resize(labels);
  parent_ = parent, noLit_ = lit;
  Close(s, end);
}

void Parser::ParseBlock() {
  if (!Is(T_LBrace)) return Error();
  const Scope s = Open();
  const bool lit = noLit_;
  noLit_ = false;
  Next();
  ParseStatements();
  while (!AtEnd() && !Is(T_RBrace) && !Cancelled()) SkipOne(), ParseStatements();
  Expect(T_RBrace);
  noLit_ = lit;
  Close(s, PrevEnd());
}

void Parser::ParseStatements() {
  while (!AtEnd() && !Is(T_RBrace) && !Is(K_case) && !Is(K_default) && !Cancelled()) {
    if (Eat(T_Semi)) continue;
    const uint32_t at = i_;
    ParseStatement();
    if (i_ == at) SkipOne();
    else if (!Is(T_Semi) && !Is(T_RBrace) && !AtEnd() && toks_[i_ - 1].kind != T_Colon) Error();
  }
}

void Parser::ParseStatement() {
  Deep deep(*this);
  if (deep.over) return SkipOne();
  switch (Kind()) {
    case K_var: return ParseVars(false);
    case K_const: return ParseVars(true);
    case K_type: return ParseTypes();
    case T_LBrace: return ParseBlock();
    case K_if: return ParseIf();
    case K_for: return ParseFor();
    case K_switch: return ParseSwitch();
    case K_select: return ParseSelect();
    case K_return:
      Next();
      if (!Is(T_Semi) && !Is(T_RBrace) && !AtEnd()) ParseExprs();
      return;
    case K_go:
    case K_defer:
      Next();
      if (!ParseExpr()) Error();
      return;
    case K_break:
    case K_continue:
    case K_goto:
      Next();
      if (Is(T_Ident)) {
        const ExprId e = New(ExprKind::Label, Cur().pos);
        E(e).name = Cur().aux, E(e).nameSpan = SpanOf(Cur());
        AddRef(RefKind::Expr, i_, e);
        Next();
        End(e);
      }
      return;
    case K_fallthrough: return Next();
    case T_Ident:
      if (T(1).kind == T_Colon) {
        const DeclId d = NewDecl(DeclKind::Label, F_Local, i_, Cur().pos);
        D(d).visible = D(d).nameSpan;
        labels_.push_back(d);
        Next(), Next();
        return;
      }
      break;
  }
  ParseSimple();
}

void Parser::ParseIf() {
  std::vector<Scope> open;
  const bool lit = noLit_;
  while (Eat(K_if)) {
    open.push_back(Open());
    noLit_ = true;
    if (!Is(T_Semi) && !Is(T_LBrace)) ParseSimple();
    if (Eat(T_Semi) && !Is(T_LBrace)) ParseSimple();
    noLit_ = false;
    ParseBlock();
    if (Cancelled() || !Eat(K_else)) break;
    if (Is(K_if)) continue;
    ParseBlock();
    break;
  }
  noLit_ = lit;
  while (!open.empty()) Close(open.back(), PrevEnd()), open.pop_back();
}

void Parser::ParseFor() {
  const Scope s = Open();
  const bool lit = noLit_;
  noLit_ = true;
  Next();
  if (Eat(K_range)) {
    ParseExpr();
  } else if (!Is(T_LBrace)) {
    if (!Is(T_Semi)) ParseSimple(true);
    if (Eat(T_Semi)) {
      if (!Is(T_Semi) && !Is(T_LBrace)) ParseSimple();
      if (Eat(T_Semi) && !Is(T_LBrace)) ParseSimple();
    }
  }
  noLit_ = false;
  ParseBlock();
  noLit_ = lit;
  Close(s, PrevEnd());
}

void Parser::ParseSwitch() {
  const Scope s = Open();
  const bool lit = noLit_;
  noLit_ = true;
  Next();
  DeclId binding = kNone;
  ExprId e = 0;
  if (!Is(T_Semi) && !Is(T_LBrace)) e = ParseSimple(false, &binding);
  if (Eat(T_Semi)) {
    e = 0;
    if (!Is(T_LBrace)) e = ParseSimple(false, &binding);
  }
  const bool types = binding != kNone || (e && E(e).kind == ExprKind::Cast && !E(e).type);
  noLit_ = false;
  const uint32_t start = Cur().pos;
  if (!Is(T_LBrace)) Error();
  else {
    const uint32_t end = Behind(i_);
    Next();
    while (!AtEnd() && !Is(T_RBrace) && i_ < end && !Cancelled()) {
      if (Eat(T_Semi)) continue;
      const bool other = Is(K_default);
      if (!other && !Is(K_case)) {
        SkipOne();
        continue;
      }
      const Scope c = Open();
      const uint32_t from = Cur().pos;
      Next();
      TypeId type = 0;
      uint32_t n = 0;
      while (!other && !AtEnd() && !Is(T_Colon) && !Is(T_RBrace)) {
        const uint32_t at = i_;
        const bool nil = types && Is(T_Ident) && Text(Cur()) == "nil" && (T(1).kind == T_Comma || T(1).kind == T_Colon);
        type = 0;
        if (types && !nil) type = ParseType();
        else ParseExpr();
        n++;
        if (!Eat(T_Comma) && !Is(T_Colon)) {
          Error();
          if (i_ == at) SkipOne();
          else if (!types || Is(T_Semi) || Is(T_LBrace)) break;
        }
      }
      Expect(T_Colon);
      DeclId d = kNone;
      if (binding != kNone) {
        d = NewDecl(DeclKind::Local, F_Local | F_Implicit, kNone, from);
        D(d).name = D(binding).name, D(d).nameSpan = D(binding).nameSpan;
        if (n == 1) D(d).type = type;
        if (n != 1 || !type) D(d).init = D(binding).init;
        Bind(d, PrevEnd());
      }
      ParseStatements();
      if (d != kNone) EndDecl(d), D(d).span = Between(from, PrevEnd());
      Close(c, std::max(PrevEnd(), Cur().pos));
    }
    Expect(T_RBrace);
  }
  if (binding != kNone) D(binding).visible = PrevEnd() > start ? Between(start, PrevEnd()) : D(binding).nameSpan;
  noLit_ = lit;
  Close(s, PrevEnd());
}

void Parser::ParseSelect() {
  Next();
  if (!Is(T_LBrace)) return Error();
  const uint32_t end = Behind(i_);
  const bool lit = noLit_;
  noLit_ = false;
  Next();
  while (!AtEnd() && !Is(T_RBrace) && i_ < end && !Cancelled()) {
    if (Eat(T_Semi)) continue;
    const bool other = Is(K_default);
    if (!other && !Is(K_case)) {
      SkipOne();
      continue;
    }
    const Scope c = Open();
    Next();
    if (!other) ParseSimple();
    Expect(T_Colon);
    ParseStatements();
    Close(c, std::max(PrevEnd(), Cur().pos));
  }
  Expect(T_RBrace);
  noLit_ = lit;
}

bool Parser::DefineAhead() const {
  uint32_t k = i_;
  while (toks_[k].kind == T_Ident && toks_[k + 1].kind == T_Comma) k += 2;
  return toks_[k].kind == T_Ident && toks_[k + 1].kind == T_Define;
}

ExprId Parser::Of(ExprKind k, ExprId a) {
  if (!a) return 0;
  const ExprId e = New(k, 0);
  E(e).a = a, E(e).span = E(a).span;
  return e;
}

ExprId Parser::Component(ExprId tuple, uint32_t index) {
  if (!tuple) return 0;
  const ExprId e = Of(ExprKind::Member, tuple);
  Atom a = index < 2 ? index_[index] : 0;
  if (!a) {
    a = in_.Str(std::to_string(index));
    if (index < 2) index_[index] = a;
  }
  E(e).name = a;
  return e;
}

ExprId Parser::TupleOf(const std::vector<ExprId>& v) {
  if (v.size() < 2) return v.empty() ? 0 : v[0];
  const ExprId t = New(ExprKind::Tuple, 0);
  const size_t base = scratch_.size();
  scratch_.insert(scratch_.end(), v.begin(), v.end());
  const List l = Take(base);
  const uint32_t from = v[0] ? E(v[0]).span.pos : 0;
  E(t).args = l, E(t).span = Between(from, v.back() ? E(v.back()).span.end() : from);
  return t;
}

std::vector<ExprId> Parser::ParseExprs() {
  std::vector<ExprId> v;
  do {
    const ExprId e = ParseExpr();
    if (!e) Error();
    v.push_back(e);
  } while (Eat(T_Comma));
  while (!v.empty() && !v.back()) v.pop_back();
  return v;
}

ExprId Parser::ParseSimple(bool range, DeclId* binding) {
  if (Is(T_Ident) && DefineAhead()) return ParseDefine(range, binding), 0;
  if (Is(K_range) && range) {
    Next();
    ParseExpr();
    return 0;
  }
  const uint32_t start = Cur().pos;
  const std::vector<ExprId> l = ParseExprs();
  if (l.empty()) return 0;
  switch (Kind()) {
    case T_Define: Error(); [[fallthrough]];
    case T_Assign:
    case T_OpAssign: {
      const bool plain = !Is(T_OpAssign);
      Next();
      if (range && Eat(K_range)) {
        const ExprId x = ParseExpr();
        for (size_t i = 0; i < l.size() && i < 2; i++) {
          const ExprId v = Of(i ? ExprKind::Element : ExprKind::Key, x), e = New(ExprKind::Assign, start);
          E(e).a = l[i], E(e).b = v;
          End(e);
        }
        return 0;
      }
      const std::vector<ExprId> r = ParseExprs();
      // a = b, c = d: each on its own
      const size_t n = l.size() == r.size() ? l.size() : 1;
      for (size_t i = 0; i < n; i++) {
        const ExprId a = n > 1 ? l[i] : TupleOf(l), b = n > 1 ? r[i] : TupleOf(r);
        if (!a) continue;
        const ExprId e = New(ExprKind::Assign, E(a).span.pos);
        E(e).a = a, E(e).b = b;
        if (!plain) E(e).op = Op::Arith;
        End(e);
      }
      return 0;
    }
    case T_Inc:
    case T_Dec: {
      Next();
      if (!l[0]) return 0;
      const ExprId e = New(ExprKind::Assign, start);
      E(e).a = l[0], E(e).op = Op::Arith;
      End(e);
      return 0;
    }
    case T_Arrow: {
      const Atom op = OpAtom(T_Arrow, Cur());
      Next();
      const ExprId r = ParseExpr();
      if (!l[0]) return 0;
      const ExprId e = New(ExprKind::Binary, start);
      E(e).a = l[0], E(e).b = r, E(e).op = Op::Other, E(e).name = op;
      End(e);
      return 0;
    }
  }
  return l.size() == 1 ? l[0] : 0;
}

void Parser::ParseDefine(bool range, DeclId* binding) {
  struct Var {
    uint32_t tok;
    DeclId decl;  // kNone: declared in this scope before, only assigned here
  };
  std::vector<Var> vars;
  for (;;) {
    Var v{i_, kNone};
    if (Blank(i_) || !Here(Cur().aux) || binding) v.decl = NewDecl(DeclKind::Local, F_Local, i_, Cur().pos);
    vars.push_back(v);
    Next();
    if (!Eat(T_Comma)) break;
  }
  Next();
  ExprId source = 0;
  std::vector<ExprId> values;
  const bool ranged = range && Eat(K_range);
  if (ranged) source = ParseExpr();
  else values = ParseExprs();
  if (binding && vars.size() == 1 && values.size() == 1 && E(values[0]).kind == ExprKind::Cast && !E(values[0]).type) {
    D(vars[0].decl).init = E(values[0]).a;
    D(vars[0].decl).visible = D(vars[0].decl).nameSpan;
    EndDecl(vars[0].decl);
    *binding = vars[0].decl;
    return;
  }
  const uint32_t end = PrevEnd();
  for (size_t i = 0; i < vars.size(); i++) {
    ExprId init = 0;
    if (ranged) init = i < 2 ? Of(i ? ExprKind::Element : ExprKind::Key, source) : 0;
    else if (values.size() == 1 && vars.size() > 1) init = Component(values[0], (uint32_t)i);
    else if (i < values.size()) init = values[i];
    if (vars[i].decl == kNone) {
      const ExprId a = Name(vars[i].tok), e = New(ExprKind::Assign, toks_[vars[i].tok].pos);
      E(e).a = a, E(e).b = init;
      E(e).span = Between(toks_[vars[i].tok].pos, end);
    } else {
      D(vars[i].decl).init = init;
      D(vars[i].decl).span.len = end - D(vars[i].decl).span.pos;
    }
  }
  for (auto& v : vars)
    if (v.decl != kNone) Bind(v.decl, end);
}

// ---------------------------------------------------------------- expressions
ExprId Parser::New(ExprKind k, uint32_t start) {
  Expr& e = u_.exprs.emplace_back();
  e.kind = k, e.span.pos = start;
  return (ExprId)u_.exprs.size() - 1;
}

ExprId Parser::Name(uint32_t tok) {
  const ExprId e = New(ExprKind::Name, toks_[tok].pos);
  Expr& x = E(e);
  x.name = toks_[tok].aux, x.span = x.nameSpan = SpanOf(toks_[tok]), x.decl = Find(x.name);
  AddRef(RefKind::Expr, tok, e);
  return e;
}

static int PrecOf(uint8_t k) {
  if (k < T_OrOr || k > T_AndNot) return 0;
  if (k == T_OrOr) return 1;
  if (k == T_AndAnd) return 2;
  if (k <= T_Ge) return 3;
  return k <= T_Caret ? 4 : 5;
}

ExprId Parser::ParseExpr(int minPrec) {
  Deep deep(*this);
  if (deep.over) return SkipOne(), 0;
  const uint32_t start = Cur().pos;
  ExprId l = ParseUnary();
  for (int p; (p = PrecOf(Kind())) >= minPrec && !AtEnd();) {
    const uint8_t k = Kind();
    const Atom op = OpAtom(k, Cur());
    Next();
    const ExprId r = ParseExpr(p + 1);
    if (!r) Error();
    const ExprId e = New(ExprKind::Binary, start);
    E(e).a = l, E(e).b = r, E(e).name = op;
    E(e).op = p == 3 ? Op::Compare : p < 3 ? Op::Logical : Op::Arith;
    l = End(e);
  }
  return l;
}

ExprId Parser::ParseUnary() {
  const uint32_t start = Cur().pos;
  const uint8_t k = Kind();
  if (k == T_Arrow && T(1).kind == K_chan) return ParsePostfix(ParseTypeExpr(), start);
  if (k == T_Star || k == T_Amp || k == T_Minus || k == T_Not || k == T_Arrow || k == T_Plus || k == T_Caret || k == T_Tilde) {
    Deep deep(*this);
    if (deep.over) return SkipOne(), 0;
    const Atom op = OpAtom(k, Cur());
    Next();
    const ExprId a = ParseUnary();
    if (!a) return Error(), 0;
    const ExprId e = New(ExprKind::Unary, start);
    E(e).a = a, E(e).name = op, E(e).op = k == T_Not ? Op::Not : k == T_Minus || k == T_Plus || k == T_Caret ? Op::Arith : Op::Other;
    return End(e);
  }
  const ExprId e = ParseOperand();
  return e ? ParsePostfix(e, start) : 0;
}

bool Parser::LiteralAhead() const {
  if (noLit_) return false;
  uint32_t k = i_ + 1;
  if (toks_[k].kind == T_Dot && toks_[k + 1].kind == T_Ident) k += 2;
  if (toks_[k].kind == T_LBracket) k = Behind(k);
  return toks_[k].kind == T_LBrace;
}

ExprId Parser::ParseOperand() {
  const uint32_t start = Cur().pos;
  switch (Kind()) {
    case T_Ident: {
      if (LiteralAhead()) {
        const TypeId t = ParseTypeName();
        if (Is(T_LBrace)) return ParseLiteral(t, start);
        const ExprId e = New(ExprKind::Typeof, start);
        E(e).type = t;
        return End(e);
      }
      Next();
      return Name(i_ - 1);
    }
    case T_Int:
    case T_Float:
    case T_Imag:
    case T_Char:
    case T_String: {
      const uint8_t k = Kind();
      const ExprId e = New(ExprKind::Literal, start);
      E(e).lit = k == T_String ? Lit::String : k == T_Char ? Lit::Char : Lit::Number;
      E(e).op = k == T_Float ? Op::Arith : k == T_Imag ? Op::Other : Op::None;
      if (k == T_Int && Cur().len <= 24) {
        const Atom a = in_.Str(Text(Cur()));
        E(e).name = a;
      }
      Next();
      return End(e);
    }
    case T_LParen: {
      Next();
      const bool lit = noLit_;
      noLit_ = false;
      const ExprId e = ParseExpr();
      if (!e) Error();
      noLit_ = lit;
      Expect(T_RParen);
      return e;
    }
    case K_func: return ParseLambda();
    case T_LBracket:
    case K_struct:
    case K_interface:
    case K_map:
    case K_chan: return ParseTypeExpr();
  }
  return 0;
}

ExprId Parser::ParseTypeExpr() {
  const uint32_t start = Cur().pos;
  const TypeId t = ParseType();
  if (!t) return Error(), 0;
  if (Is(T_LBrace)) return ParseLiteral(t, start);
  if (Is(T_LParen)) {
    Next();
    const bool lit = noLit_;
    noLit_ = false;
    const ExprId a = Is(T_RParen) ? 0 : ParseExpr();
    noLit_ = lit;
    Eat(T_Comma);
    Expect(T_RParen);
    const ExprId e = New(ExprKind::Cast, start);
    E(e).type = t, E(e).a = a;
    return End(e);
  }
  const ExprId e = New(ExprKind::Typeof, start);
  E(e).type = t;
  return End(e);
}

ExprId Parser::ParseLambda() {
  Deep deep(*this);
  if (deep.over) return SkipOne(), 0;
  const uint32_t start = Cur().pos;
  const DeclId fn = NewDecl(DeclKind::Function, F_Local, kNone, start);
  Next();
  if (!Is(T_LParen)) {
    D(fn).flags |= F_NoBody | F_Implicit;
    EndDecl(fn);
    return Error(), 0;
  }
  const DeclId first = (DeclId)u_.decls.size();
  ParseSignature(fn);
  if (!Is(T_LBrace)) {  // a type
    D(fn).flags |= F_NoBody | F_Implicit;
    EndDecl(fn), EndFunc(fn, first);
    const TypeId t = NewType(TypeKind::Function, start);
    const size_t base = scratch_.size();
    for (DeclId d = first; d < u_.decls.size(); d++)
      if (D(d).parent == fn && D(d).kind == DeclKind::Param && !(D(d).flags & F_Setter)) scratch_.push_back(D(d).type);
    const List l = Take(base);
    Ty(t).args = l, Ty(t).a = D(fn).type, Ty(t).decl = fn;
    EndType(t);
    const bool cast = Eat(T_LParen);
    ExprId a = 0;
    if (cast) a = ParseExpr(), Expect(T_RParen);
    const ExprId e = New(cast ? ExprKind::Cast : ExprKind::Typeof, start);
    E(e).type = t, E(e).a = a;
    return End(e);
  }
  const uint32_t open = Cur().pos;
  ParseFuncBody(fn);
  D(fn).body = Between(open, PrevEnd());
  EndDecl(fn), EndFunc(fn, first);
  const ExprId e = New(ExprKind::Lambda, start);
  E(e).decl = fn;
  return End(e);
}

ExprId Parser::ParsePostfix(ExprId e, uint32_t start) {
  while (e && !AtEnd()) {
    switch (Kind()) {
      case T_Dot: {
        Next();
        if (Is(T_LParen)) {
          Next();
          const TypeId t = Eat(K_type) ? 0 : ParseType();
          Expect(T_RParen);
          const ExprId c = New(ExprKind::Cast, start);
          E(c).a = e, E(c).type = t;
          e = End(c);
          continue;
        }
        const ExprId m = New(ExprKind::Member, start);
        E(m).a = e;
        if (Is(T_Ident)) {
          E(m).name = Cur().aux, E(m).nameSpan = SpanOf(Cur());
          AddRef(RefKind::Expr, i_, m);
          Next();
          e = End(m);
          continue;
        }
        Error();
        return End(m);
      }
      case T_LBracket: {
        const uint32_t end = Behind(i_), close = toks_[i_].flags & TF_Unmatched ? end : end - 1;
        Next();
        const bool lit = noLit_;
        noLit_ = false;
        const size_t base = scratch_.size();
        bool slice = false;
        while (i_ < close && !AtEnd() && !Is(T_Semi)) {
          if (Eat(T_Colon)) {
            slice = true;
            continue;
          }
          const uint32_t at = i_;
          if (const ExprId a = ParseExpr()) scratch_.push_back(a);
          if (i_ < close && !Is(T_Colon) && !Eat(T_Comma)) SkipOne();
          if (i_ == at) SkipOne();
        }
        if (close != end) i_ = std::max(i_, end);
        else Error();
        noLit_ = lit;
        const List l = Take(base);
        const ExprId x = New(ExprKind::Index, start);
        E(x).a = e, E(x).args = l;
        if (slice) E(x).op = Op::Range;
        e = End(x);
        continue;
      }
      case T_LParen: {
        const List l = ParseArgs(T_RParen);
        const ExprId c = New(ExprKind::Call, start);
        E(c).a = e, E(c).args = l;
        e = End(c);
        continue;
      }
    }
    break;
  }
  return e;
}

List Parser::ParseArgs(uint8_t closer) {
  const uint32_t end = Behind(i_);
  const bool open = toks_[i_].flags & TF_Unmatched;
  const uint32_t close = open ? end : end - 1;
  Next();
  const bool lit = noLit_;
  noLit_ = false;
  const size_t base = scratch_.size();
  while (i_ < close && !AtEnd() && !Is(closer)) {
    if (open && (Is(T_Semi) || AtDecl())) break;
    const uint32_t at = i_, start = Cur().pos;
    ExprId a = ParseExpr();
    if (Is(T_Ellipsis)) {
      Next();
      if (a) {
        const ExprId s = New(ExprKind::Spread, start);
        E(s).a = a;
        a = End(s);
      }
    }
    if (a) scratch_.push_back(a);
    if (i_ < close && !Eat(T_Comma)) SkipOne();
    if (i_ == at) SkipOne();
  }
  if (!open) i_ = std::max(i_, end);
  else Error();
  noLit_ = lit;
  return Take(base);
}

ExprId Parser::ParseElement() {
  if (Is(T_LBrace)) return ParseLiteral(0, Cur().pos);
  return ParseExpr();
}

ExprId Parser::ParseLiteral(TypeId type, uint32_t start) {
  Deep deep(*this);
  if (deep.over) return SkipOne(), 0;
  const uint32_t end = Behind(i_), close = toks_[i_].flags & TF_Unmatched ? end : end - 1;
  Next();
  const bool lit = noLit_;
  noLit_ = false;
  const size_t base = scratch_.size();
  while (i_ < close && !AtEnd() && !Cancelled()) {
    const uint32_t at = i_, from = Cur().pos;
    ExprId e = 0;
    if (Is(T_Ident) && T(1).kind == T_Colon) {
      e = New(ExprKind::NamedArg, from);
      Expr& x = E(e);
      x.name = Cur().aux, x.nameSpan = SpanOf(Cur()), x.decl = Find(x.name);
      AddRef(RefKind::Expr, i_, e);
      Next(), Next();
      const ExprId v = i_ < close ? ParseElement() : 0;
      E(e).a = v;
      End(e);
    } else {
      e = ParseElement();
      if (Eat(T_Colon)) {
        const ExprId v = i_ < close ? ParseElement() : 0, k = New(ExprKind::Assign, from);
        E(k).a = e, E(k).b = v, E(k).op = Op::Other;
        e = End(k);
      }
    }
    if (e) scratch_.push_back(e);
    if (i_ < close && !Eat(T_Comma)) SkipOne();
    if (i_ == at) SkipOne();
  }
  if (close != end) i_ = std::max(i_, end);
  else Error();
  noLit_ = lit;
  const List l = Take(base);
  const ExprId e = New(ExprKind::New, start);
  E(e).type = type, E(e).args = l;
  return End(e);
}

}  // namespace lang::go
