// C# outside of function bodies: namespaces, usings, types and their members.
#include "parser.h"

namespace lang::cs {

static bool IsTypeKw(uint8_t kw) { return kw == K_class || kw == K_struct || kw == K_interface || kw == K_enum; }

static bool IsAccessorKw(uint8_t kw) {
  return kw == K_get || kw == K_set || kw == K_init || kw == K_add || kw == K_remove;
}

static bool IsModifierKw(uint8_t kw) {
  switch (kw) {
    case K_public: case K_private: case K_protected: case K_internal: case K_static: case K_abstract: case K_virtual:
    case K_override: case K_sealed: case K_readonly: case K_extern: case K_unsafe: case K_volatile: case K_new:
      return true;
  }
  return false;
}

// ---------------------------------------------------------------- files and namespaces
void Parser::ParseUnit() {
  ScopeState s = OpenScope();
  ParseNamespaceItems(kNone, true);
  CloseScope(s, (uint32_t)text_.size());
  for (DeclId d : labels_) D(d).visible = {0, (uint32_t)text_.size()};
}

// "async", "partial", "file" and "required" are modifiers when a declaration goes on behind them.
bool Parser::ContextualModifier(uint32_t i) const {
  uint8_t k = toks_[i].kw;
  if (toks_[i].kind != T_Ident || (k != K_partial && k != K_async && k != K_file && k != K_required)) return false;
  const Token& n = toks_[i + 1];
  if (n.kind == T_Ident) return true;
  if (n.kind == T_LParen) return n.aux < n_ && toks_[Behind(i + 1)].kind == T_Ident;
  if (n.kind != T_Keyword) return false;
  return IsTypeKw(n.kw) || IsModifierKw(n.kw) || IsPrimKw(n.kw) || n.kw == K_delegate || n.kw == K_event || n.kw == K_ref ||
         n.kw == K_const || n.kw == K_implicit || n.kw == K_explicit;
}

// Attributes and modifiers and then a type, or a modifier that no statement has.
bool Parser::IsMemberAhead(uint32_t i) const {
  while (toks_[i].kind == T_LBracket) i = Behind(i);
  for (int k = 0; k < 16; k++, i++) {  // (no declaration has more modifiers; without a limit a run of them is quadratic)
    const Token &t = toks_[i], &n = toks_[i + 1];
    if (t.kind == T_Ident) {
      if (ContextualModifier(i)) continue;
      return t.kw == K_record && (n.kind == T_Ident || (n.kind == T_Keyword && (n.kw == K_class || n.kw == K_struct)));
    }
    if (t.kind != T_Keyword) return false;
    if (IsBoundaryKw(t.kw)) return true;
    if (t.kw == K_delegate) return n.kind != T_Star && n.kind != T_LParen && n.kind != T_LBrace;
    if (!IsModifierKw(t.kw) && t.kw != K_ref) return false;
  }
  return false;
}

// At "using": using (x), using var x = ..., using T x = ...; otherwise it is a directive.
bool Parser::UsingStatement() {
  const Token& n = T(1);
  if (n.kind == T_LParen || (n.kind == T_Ident && n.kw == K_var && T(2).kind == T_Ident) || Reserved(n, K_ref)) return true;
  if (Reserved(n, K_static) || Reserved(n, K_unsafe) || T(2).kind == T_Eq) return false;
  uint32_t e = ScanType(i_ + 1).end;
  return e && toks_[e].kind == T_Ident && !(toks_[e].flags & TF_NewLine);
}

bool Parser::StatementAhead() {
  const Token &t = Cur(), &n = T(1);
  if (AtEnd() || t.kind == T_RBrace || Reserved(t, K_namespace)) return false;
  if (Reserved(t, K_using)) return UsingStatement();
  if (t.kind == T_Ident && t.kw == K_global && Reserved(n, K_using)) return false;
  if (Reserved(t, K_extern) && n.kw == K_alias && T(2).kind == T_Ident) return false;
  if (t.kind == T_LBracket && T(2).kind == T_Colon && n.kind == T_Ident) return false;
  return !IsMemberAhead(i_);
}

void Parser::ParseNamespaceItems(DeclId ns, bool file) {
  TypeCtx ctx;
  while (!AtEnd()) {
    if (Cancelled()) return;
    uint32_t at = i_;
    const Token &t = Cur(), &n = T(1);
    if (t.kind == T_RBrace) {
      if (!file) return;
      SkipOne();
      continue;
    }
    if (t.kind == T_Semi) {
      Next();
      continue;
    }
    if (Reserved(t, K_using)) {
      if (!UsingStatement()) {
        ParseUsing(ns, false);
        continue;
      }
    } else if (t.kind == T_Ident && t.kw == K_global && Reserved(n, K_using)) {
      ParseUsing(ns, true);
      continue;
    } else if (Reserved(t, K_namespace)) {
      ParseNamespace();
      continue;
    } else if (Reserved(t, K_extern) && n.kw == K_alias && T(2).kind == T_Ident) {
      Import m;
      m.kind = ImportKind::Alias, m.scope = ns;
      m.alias = T(2).aux, m.aliasSpan = SpanOf(T(2));
      AddRef(RefKind::Import, i_ + 2, (uint32_t)u_.imports.size());
      i_ += 3;
      Expect(T_Semi);
      m.span = Between(t.pos, PrevEnd());
      u_.imports.push_back(m);
      continue;
    } else if (t.kind == T_LBracket && T(2).kind == T_Colon && n.kind == T_Ident && !IsMemberAhead(i_)) {
      ParseAttributes(true);
      continue;
    }
    if (t.kind == T_LBracket && T(2).kind == T_Colon && (text_.substr(n.pos, n.len) == "assembly" || text_.substr(n.pos, n.len) == "module"))
      ParseAttributes(true);
    else if (!file || !StatementAhead())
      ParseMember(ctx);
    else  // all the statements up to the next declaration
      Within(
          [&] {
            do {
              uint32_t p = i_;
              if (!Eat(T_Semi)) SkipStatement();
              if (i_ == p) break;
            } while (StatementAhead());
          },
          [&] {
            while (!AtEnd() && !Cancelled()) {
              ParseStatements(T_RBrace);
              if (!AtEnd()) SkipOne();
            }
          });
    if (i_ == at) SkipOne();
  }
}

void Parser::ParseUsing(DeclId ns, bool global) {
  Import m;
  uint32_t start = Cur().pos, id = (uint32_t)u_.imports.size();
  m.scope = ns;
  if (global) m.flags |= I_Global, Next();
  Next();
  bool stat = Reserved(Cur(), K_static);
  if (stat) Next();
  if (Reserved(Cur(), K_unsafe)) Next();
  u_.imports.push_back(m);
  if (Is(T_Ident) && T(1).kind == T_Eq) {
    m.kind = ImportKind::Alias;
    m.alias = Cur().aux, m.aliasSpan = SpanOf(Cur());
    AddRef(RefKind::Import, i_, id);
    Next(), Next();
  } else {
    m.kind = stat ? ImportKind::Static : ImportKind::Namespace;
  }
  // a plain dotted name?
  uint32_t z = i_;
  string name;
  while (toks_[z].kind == T_Ident) {
    name.append(text_.substr(toks_[z].pos, toks_[z].len));
    if (toks_[z + 1].kind != T_Dot && toks_[z + 1].kind != T_ColonColon) {
      z++;
      break;
    }
    if (toks_[z + 2].kind != T_Ident) break;
    name += toks_[z + 1].kind == T_Dot ? "." : "::";
    z += 2;
  }
  bool plain = z > i_ && toks_[z].kind != T_Lt && toks_[z].kind != T_LBracket && toks_[z].kind != T_Question && toks_[z].kind != T_Star;
  if (plain) {
    m.module = in_.Str(name);
    m.moduleSpan = Between(Cur().pos, toks_[z - 1].end());
  }
  if (plain && m.kind != ImportKind::Alias) {
    if (bodies_) u_.refs.push_back({m.moduleSpan, RefKind::Import, id});
    i_ = z;
  } else {
    m.type = ParseType();
  }
  if (!Eat(T_Semi)) {
    Error();
    while (!AtEnd() && !(Cur().flags & TF_NewLine) && !Is(T_Semi)) SkipOne();
    Eat(T_Semi);
  }
  m.span = Between(start, PrevEnd());
  u_.imports[id] = m;
}

void Parser::ParseNamespace() {
  Deep deep(*this);
  if (deep.over) return SkipOne();
  uint32_t start = Cur().pos;
  Span doc = DocAt(i_);
  Next();
  DeclId saved = parent_, first = (DeclId)u_.decls.size(), last = kNone;
  while (Is(T_Ident)) {
    last = NewDecl(DeclKind::Namespace, F_Exported, i_, start);
    D(last).doc = doc;
    parent_ = last;
    Next();
    if (!Is(T_Dot)) break;
    Next();
  }
  if (last == kNone) Error();
  Span body;
  if (Is(T_LBrace)) {
    body.pos = Cur().pos;
    Next();
    ParseNamespaceItems(last, false);
    Expect(T_RBrace);
    body.len = PrevEnd() - body.pos;
  } else if (Is(T_Semi)) {
    Next();
    body.pos = PrevEnd();
    ParseNamespaceItems(last, true);
    body.len = (uint32_t)text_.size() - body.pos;
  } else {
    Error();
  }
  if (last != kNone)
    for (DeclId d = first; d <= last; d++) {
      D(d).body = body;
      D(d).span.len = std::max(std::max(body.end(), PrevEnd()), D(d).nameSpan.end()) - start;
    }
  parent_ = saved;
}

// ---------------------------------------------------------------- attributes and modifiers
void Parser::ParseAttributes(bool atFile) {
  while (Is(T_LBracket)) {
    Within([&] { SkipAttributes(); }, [&] { ParseAttributeList(); });
    if (atFile) return;
  }
}

void Parser::SkipAttributes() {
  uint32_t a = i_, z = FirstBoundary(a + 1, std::min(Behind(a), limit_));
  if (toks_[a].flags & TF_Unmatched) {  // never closed: up to the end of the line
    Error();
    uint32_t k = a + 1;
    while (k < z && (!(toks_[k].flags & TF_NewLine) || toks_[k - 1].kind == T_Comma || toks_[k - 1].kind == T_LParen || k == a + 1)) k++;
    z = k;
  }
  i_ = std::max(z, a + 1);
}

void Parser::ParseAttributeList() {
  uint32_t z = Behind(i_);
  Next();
  if (T(1).kind == T_Colon) Next(), Next();  // assembly: return: field: ...
  while (Is(T_Ident) && !AtEnd()) {
    ExprId e = New(ExprKind::Attribute, Cur().pos);
    TypeId t = ParseTypeName();
    E(e).type = t;
    if (Eat(T_LParen)) {
      List l = ParseArgs(T_RParen, e, true);
      E(e).args = l;
    }
    End(e);
    if (!Eat(T_Comma)) break;
  }
  if (Eat(T_RBracket)) return;
  Error();
  if (toks_[z - 1].kind != T_RBracket) return;  // not closed: what follows is the declaration
  while (i_ < z && !AtEnd()) SkipOne();
}

Parser::Mods Parser::ParseModifiers() {
  Mods m;
  for (;; Next()) {
    const Token& t = Cur();
    if (t.kind == T_Ident) {
      if (!ContextualModifier(i_)) return m;
      if (t.kw == K_partial) m.flags |= F_Partial;
      else if (t.kw == K_async) m.flags |= F_Async;
      else if (t.kw == K_file) m.flags |= F_Internal, m.access = true, m.external = true;
      continue;
    }
    if (t.kind != T_Keyword) return m;
    switch (t.kw) {
      case K_public: m.access = true; break;
      case K_private: m.access = true, m.flags |= F_Private; break;
      case K_protected: m.access = true, m.flags |= F_Protected; break;
      case K_internal: m.access = true, m.flags |= F_Internal; break;
      case K_static: m.flags |= F_Static; break;
      case K_abstract: m.flags |= F_Abstract; break;
      case K_virtual: m.flags |= F_Virtual; break;
      case K_override: m.flags |= F_Override; break;
      case K_sealed: m.flags |= F_Sealed; break;
      case K_readonly: m.flags |= F_Readonly; break;
      case K_extern: m.flags |= F_NoBody; break;
      case K_unsafe:
      case K_volatile:
      case K_new: break;
      case K_ref:  // "ref struct"; otherwise it belongs to the type
        if (Reserved(T(1), K_struct) || T(1).kw == K_partial) break;
        return m;
      default: return m;
    }
  }
}

uint32_t Parser::FlagsFor(const TypeCtx& c, const Mods& m, DeclKind k) const {
  uint32_t f = m.flags;
  bool type = k == DeclKind::Class || k == DeclKind::Struct || k == DeclKind::Interface || k == DeclKind::Enum || k == DeclKind::Delegate;
  if (!m.access) {
    if (c.kind == DeclKind::Namespace) {
      if (type) f |= F_Internal;
    } else if (c.kind != DeclKind::Interface && !c.extension) {
      f |= F_Private;
    }
  }
  if (type && c.kind == DeclKind::Namespace && !m.external) f |= F_Exported;  // m.external: "file"
  if (!type && c.extension) f |= F_Extension;
  return f;
}

// ---------------------------------------------------------------- members
void Parser::ParseMembers(const TypeCtx& c) {
  while (!AtEnd() && !Is(T_RBrace)) {
    if (Cancelled() || IsKwEndsType()) return;
    if (Eat(T_Semi)) continue;
    uint32_t at = i_;
    ParseMember(c);
    if (i_ == at) SkipOne();
  }
}

void Parser::ParseMember(const TypeCtx& c) {
  Deep deep(*this);
  if (deep.over) return SkipOne();
  uint32_t start = Cur().pos;
  Span doc = DocAt(i_);
  ParseAttributes();
  if (doc.empty()) doc = DocAt(i_);
  Mods m = ParseModifiers();
  const Token& t = Cur();
  if (t.kind == T_Keyword) {
    switch (t.kw) {
      case K_class: return ParseTypeDecl(c, start, doc, m, DeclKind::Class, false);
      case K_struct: return ParseTypeDecl(c, start, doc, m, DeclKind::Struct, false);
      case K_interface: return ParseTypeDecl(c, start, doc, m, DeclKind::Interface, false);
      case K_enum: return ParseTypeDecl(c, start, doc, m, DeclKind::Enum, false);
      case K_delegate:
        if (T(1).kind == T_Star) break;
        return ParseDelegate(c, start, doc, m);
      case K_const: {
        Next();
        TypeId ty = ParseType();
        return ParseFields(DeclKind::Field, FlagsFor(c, m, DeclKind::Field) | F_Const | F_Readonly | F_Static, ty, start, doc);
      }
      case K_fixed: {
        Next();
        TypeId ty = ParseType();
        return ParseFields(DeclKind::Field, FlagsFor(c, m, DeclKind::Field), ty, start, doc);
      }
      case K_implicit:
      case K_explicit: {
        if (t.kw == K_implicit) m.flags |= F_Optional;
        Next();
        TypeId iface = 0;
        if (Is(T_Ident)) {
          uint32_t dot = LastDot();
          iface = ParseTypeName(dot);
          Eat(T_Dot);
        }
        return ParseOperator(c, start, doc, m, 0, iface);
      }
      case K_event: {
        Next();
        TypeId ty = ParseType();
        uint32_t f = FlagsFor(c, m, DeclKind::Event) | (c.kind == DeclKind::Interface && !(m.flags & F_Static) ? F_NoBody | F_Abstract : 0);
        TypeId iface = 0;
        if (uint32_t dot = LastDot(); dot != kNone) iface = ParseTypeName(dot), Next();
        if (Is(T_Ident) && (T(1).kind == T_LBrace)) {
          DeclId d = NewDecl(DeclKind::Event, f & ~(F_NoBody | F_Abstract), i_, start);
          D(d).type = ty, D(d).doc = doc;
          if (iface) D(d).flags |= F_Private, D(d).bases = OneType(iface);
          Next();
          ParseAccessors(d);
          return EndDecl(d);
        }
        return ParseFields(DeclKind::Event, f, ty, start, doc);
      }
    }
  }
  if (t.kind == T_Tilde && T(1).kind == T_Ident) {
    Next();
    DeclId d = NewDecl(DeclKind::Destructor, m.flags, i_, start);
    D(d).doc = doc;
    Next();
    DeclId first = (DeclId)u_.decls.size();
    if (Eat(T_LParen)) ParseParams(d, T_RParen);
    return FunctionRest(d, first, first);
  }
  if (t.kind == T_Ident) {
    const Token& n = T(1);
    if (t.kw == K_record && (n.kind == T_Ident || (n.kind == T_Keyword && (n.kw == K_class || n.kw == K_struct)))) {
      if (n.kind == T_Keyword) Next();
      return ParseTypeDecl(c, start, doc, m, Reserved(n, K_struct) ? DeclKind::Struct : DeclKind::Class, true);
    }
    if (t.kw == K_extension && c.kind == DeclKind::Class && t.aux != c.name && (n.kind == T_LParen || n.kind == T_Lt) && !c.extension)
      return ParseExtensionBlock(c, start, doc);
    if (n.kind == T_LParen) {  // a constructor, or a method whose type is still missing
      bool ctor = t.aux == c.name;
      if (!ctor) Error();
      DeclKind k = ctor ? DeclKind::Constructor : DeclKind::Method;
      DeclId d = NewDecl(k, FlagsFor(c, m, k), i_, start);
      D(d).doc = doc;
      Next(), Next();
      DeclId first = (DeclId)u_.decls.size();
      ParseParams(d, T_RParen);
      return FunctionRest(d, first, first);
    }
  }
  uint32_t at = i_;
  TypeId type = ParseType();
  if (i_ == at) return;  // the caller steps over it
  TypeId iface = 0;
  if (uint32_t dot = LastDot(); dot != kNone) iface = ParseTypeName(dot), Next();
  if (Reserved(Cur(), K_operator)) return ParseOperator(c, start, doc, m, type, iface);

  auto finish = [&](DeclId d) {
    Decl& x = D(d);
    x.type = type, x.doc = doc;
    if (iface) x.flags |= F_Private, x.bases = OneType(iface);
    if (c.kind == DeclKind::Interface && !(m.flags & (F_Static | F_Virtual))) x.flags |= F_Abstract | F_NoBody;
    if (x.flags & F_Abstract) x.flags |= F_NoBody;
  };
  if (Reserved(Cur(), K_this) && T(1).kind == T_LBracket) {
    DeclId d = NewDecl(DeclKind::Indexer, FlagsFor(c, m, DeclKind::Indexer), kNone, start);
    D(d).nameSpan = SpanOf(Cur()), D(d).name = KwAtom(K_this);
    finish(d);
    Next(), Next();
    DeclId first = (DeclId)u_.decls.size(), saved = parent_;
    ParseParams(d, T_RBracket);
    DeclId last = (DeclId)u_.decls.size();
    parent_ = saved;
    PropertyRest(d);
    return EndParams(d, first, last, D(d).span);
  }
  if (!Is(T_Ident)) return Error();
  const Token& n = T(1);
  if (n.kind == T_LParen || n.kind == T_Lt) {
    DeclKind k = c.kind == DeclKind::Namespace ? DeclKind::Function : DeclKind::Method;
    DeclId d = NewDecl(k, FlagsFor(c, m, k), i_, start);
    finish(d);
    Next();
    DeclId tp = (DeclId)u_.decls.size();
    if (Is(T_Lt)) ParseTypeParams(d);
    DeclId tpEnd = (DeclId)u_.decls.size();
    if (Expect(T_LParen) && ParseParams(d, T_RParen)) D(d).flags |= F_Extension;
    return FunctionRest(d, tp, tpEnd);
  }
  if (n.kind == T_LBrace || n.kind == T_FatArrow) {
    DeclId d = NewDecl(DeclKind::Property, FlagsFor(c, m, DeclKind::Property), i_, start);
    finish(d);
    Next();
    return PropertyRest(d);
  }
  ParseFields(c.kind == DeclKind::Namespace ? DeclKind::Variable : DeclKind::Field, FlagsFor(c, m, DeclKind::Field), type, start, doc);
}

// "IFoo<T>.Bar": the last dot in front of a member's name, kNone when there is none
uint32_t Parser::LastDot() {
  uint32_t dot = kNone, j = i_;
  while (toks_[j].kind == T_Ident) {
    uint32_t k = j + 1;
    if (toks_[k].kind == T_Lt) {
      if (!(toks_[k].flags & (TF_Generic | TF_NotGeneric))) ScanType(j);
      if (!(toks_[k].flags & TF_Generic)) break;
      k = toks_[k].aux + 1;
    }
    if (toks_[k].kind != T_Dot && toks_[k].kind != T_ColonColon) break;
    if (toks_[k].kind == T_Dot) dot = k;
    j = k + 1;
  }
  return dot;
}

void Parser::ParseFields(DeclKind kind, uint32_t flags, TypeId type, uint32_t start, Span doc) {
  if (!Is(T_Ident)) return Error();
  for (;;) {
    DeclId d = NewDecl(kind, flags, i_, start);
    D(d).type = type, D(d).doc = doc;
    Next();
    if (Is(T_LBracket)) {  // fixed int buffer[16]
      Within(
          [&] {
            if (Cur().flags & TF_Unmatched) Error(), Next();
            else i_ = FirstBoundary(i_ + 1, std::min(Behind(i_), limit_));
          },
          [&] {
            Next();
            DeclId saved = parent_;
            parent_ = d;
            ParseExpr();
            parent_ = saved;
            Expect(T_RBracket);
          });
      TypeId p = NewType(TypeKind::Pointer, type ? Ty(type).span.pos : D(d).nameSpan.pos);
      Ty(p).a = type, Ty(p).span = type ? Ty(type).span : D(d).nameSpan;
      D(d).type = p;
    }
    if (Eat(T_Eq)) InitDecl(d, SkipAt::Comma);
    EndDecl(d);
    if (!Is(T_Comma) || T(1).kind != T_Ident) {
      if (Eat(T_Semi)) EndDecl(d);
      else Error();
      return;
    }
    Next();
    start = Cur().pos;
  }
}

void Parser::InitDecl(DeclId d, SkipAt m) {
  Within([&] { SkipInit(m); },
         [&] {
           FnState f = EnterFn(d, false);
           ScopeState s = OpenScope();
           ExprId e = ParseInitValue();
           D(d).init = e;
           CloseScope(s, PrevEnd());
           LeaveFn(f);
         });
}

bool Parser::NextMember(SkipAt m) {
  const Token &p = toks_[i_ - 1], &t = Cur(), &n = T(1);
  switch (p.kind) {  // is the expression complete in front of it?
    case T_Ident:
      if (p.kw) return false;
      break;
    case T_Number: case T_String: case T_Char: case T_InterpEnd: case T_RParen: case T_RBracket: case T_RBrace: break;
    case T_Keyword:
      if (p.kw != K_true && p.kw != K_false && p.kw != K_null && p.kw != K_this && p.kw != K_default) return false;
      break;
    default: return false;
  }
  bool cast = p.kind == T_RParen || p.kind == T_RBracket;  // or the attributes of a lambda
  if (t.kind == T_Keyword) {
    switch (t.kw) {
      case K_const: case K_static: case K_readonly: case K_extern: case K_volatile: case K_unsafe: return !cast;
    }
    return IsPrimKw(t.kw) && LooksLikeDecl(i_);
  }
  if (t.kind != T_Ident || t.kw) return false;
  if (m == SkipAt::Enum) return n.kind == T_Eq || n.kind == T_Comma || n.kind == T_RBrace;
  return LooksLikeDecl(i_) || (n.kind == T_LParen && (toks_[Behind(i_ + 1)].kind == T_LBrace || (!cast && toks_[Behind(i_ + 1)].kind == T_Colon)));  // (a constructor)
}

void Parser::SkipInit(SkipAt m) {
  uint32_t at = i_;
  bool type = false;                  // behind "is": a type
  bool query = false, order = false;  // in a query / behind its "orderby", which has commas
  while (!AtEnd()) {
    const Token& t = Cur();
    if ((t.flags & TF_NewLine) && i_ > at && NextMember(m)) return Error();
    switch (t.kind) {
      case T_Semi: case T_RParen: case T_RBracket: case T_RBrace: return;
      case T_Comma:
        if (m != SkipAt::Semi && !order) return;
        break;
      case T_LBrace:
        if (m == SkipAt::Param) return;
        SkipBody();
        type = false;
        continue;
      case T_LParen: case T_LBracket: case T_InterpStart: {
        type = false;
        if (t.kind != T_InterpStart && (t.flags & TF_Unmatched)) {
          Error();
          break;
        }
        uint32_t z = std::min(Behind(i_), limit_), b = FirstBoundary(i_ + 1, z);
        i_ = b;
        if (b < z) return Error();
        continue;
      }
      case T_Lt:
        if (toks_[i_ - 1].kind == T_Ident && (IsTypeArgs(i_) || (type && (t.flags & TF_Generic)))) {
          i_ = t.aux + 1;
          continue;
        }
        type = false;
        break;
      case T_Dot: case T_ColonColon: break;
      case T_Ident:
        switch (t.kw) {
          case K_and: case K_or: case K_not: type = true; break;
          case K_from: query |= !query && QueryAhead(); order = false; break;
          case K_orderby: order = query; break;
          case K_select: case K_group: case K_where: case K_let: case K_join: order = false; break;
        }
        break;
      case T_Keyword:
        if (IsBoundaryKw(t.kw)) return;
        type = t.kw == K_is || t.kw == K_as;
        break;
      default: type = false;
    }
    Next();
  }
}

void Parser::SkipBody() {
  uint32_t z = std::min(Behind(i_), limit_), b = FirstBoundary(i_ + 1, z);
  if (b < z || (Cur().flags & TF_Unmatched)) Error();
  i_ = b;
}

void Parser::SkipArgs() {
  if (!(Cur().flags & TF_Unmatched)) {
    i_ = FirstBoundary(i_ + 1, std::min(Behind(i_), limit_));
    return;
  }
  Error();
  for (Next(); !AtEnd() && !Is(T_LBrace) && !Is(T_RBrace) && !Is(T_Semi) && !AtBoundary();) Next();
}

void Parser::SkipStatement() {
  while (!AtEnd()) {
    if (Is(T_LBrace)) return SkipBody();
    if (Is(T_LParen) || Is(T_LBracket) || Is(T_InterpStart)) {
      if (!Is(T_InterpStart) && (Cur().flags & TF_Unmatched)) Next();
      else i_ = FirstBoundary(i_ + 1, std::min(Behind(i_), limit_));
      continue;
    }
    if (AtBoundary() || Is(T_RBrace)) return;
    if (Eat(T_Semi)) return;
    Next();
  }
}

void Parser::PropertyRest(DeclId d) {
  if (Is(T_LBrace)) {
    ParseAccessors(d);
    if (Is(T_Eq)) {
      Next();
      InitDecl(d, SkipAt::Semi);
      Expect(T_Semi);
    }
  } else if (Is(T_FatArrow)) {
    D(d).flags |= F_Getter;
    D(d).flags &= ~(uint32_t)(F_NoBody | F_Abstract);
    FunctionBody(d, true);
  } else {
    Error();
  }
  EndDecl(d);
}

void Parser::ParseAccessors(DeclId prop) {
  Span body{Cur().pos, 0};
  bool code = false;
  Next();
  while (!AtEnd() && !Is(T_RBrace)) {
    uint32_t start = Cur().pos;
    ParseAttributes();
    uint32_t k = i_;
    while (k < i_ + 8 && toks_[k].kind == T_Keyword && IsModifierKw(toks_[k].kw)) k++;
    if (toks_[k].kind != T_Ident || !IsAccessorKw(toks_[k].kw)) {
      if (AtBoundary()) break;  // the } is missing
      SkipOne();
      continue;
    }
    uint8_t kw = toks_[k].kw;
    i_ = k + 1;
    bool setter = kw != K_get;
    D(prop).flags |= setter ? F_Setter : F_Getter;
    if (Eat(T_Semi)) continue;
    code = true;
    if (!Is(T_LBrace) && !Is(T_FatArrow)) {
      Error();
      continue;
    }
    DeclId value = kNone;
    if (setter && bodies_) {
      DeclId saved = parent_;
      parent_ = prop;
      value = NewDecl(DeclKind::Param, F_Local | F_Implicit, kNone, start);
      parent_ = saved;
      D(value).name = KwAtom(K_value), D(value).type = D(prop).type;
    }
    Span keep = D(prop).body;
    FunctionBody(prop, true);
    D(prop).body = keep;
    if (value != kNone) D(value).span = D(value).visible = Between(start, PrevEnd());
  }
  if (code) D(prop).flags &= ~(uint32_t)(F_NoBody | F_Abstract);
  Expect(T_RBrace);
  body.len = PrevEnd() - body.pos;
  D(prop).body = body;
}

// at "operator" (behind the return type), or for conversions with type 0
void Parser::ParseOperator(const TypeCtx& c, uint32_t start, Span doc, Mods m, TypeId type, TypeId iface) {
  if (!Reserved(Cur(), K_operator)) return Error();
  uint32_t tok = i_;
  Next();
  if (Reserved(Cur(), K_checked)) Next();
  DeclId d = NewDecl(DeclKind::Operator, FlagsFor(c, m, DeclKind::Operator), kNone, start);
  D(d).doc = doc;
  if (!type) {
    TypeId t = ParseType();
    D(d).type = t, D(d).nameSpan = SpanOf(toks_[tok]), D(d).name = KwAtom(K_operator), D(d).flags |= m.flags & F_Optional;
  } else {
    // the symbol: up to three tokens (>>>)
    uint32_t from = i_;
    D(d).type = type;
    if (!Is(T_LParen) && !AtEnd()) Next();
    while ((Is(T_Gt) || Is(T_Ge)) && i_ - from < 3 && toks_[i_ - 1].kind == T_Gt && Adjacent(i_ - 1)) Next();
    if (i_ > from) {
      D(d).nameSpan = Between(toks_[from].pos, PrevEnd());
      D(d).name = in_.Str(text_.substr(D(d).nameSpan.pos, D(d).nameSpan.len));
    }
  }
  if (iface) D(d).flags |= F_Private, D(d).bases = OneType(iface);
  if (m.flags & F_Abstract) D(d).flags |= F_NoBody;
  DeclId first = (DeclId)u_.decls.size();
  if (Expect(T_LParen)) ParseParams(d, T_RParen);
  FunctionRest(d, first, first);
}

void Parser::ParseDelegate(const TypeCtx& c, uint32_t start, Span doc, Mods m) {
  Next();
  TypeId t = ParseType();
  if (!Is(T_Ident)) return Error();
  DeclId d = NewDecl(DeclKind::Delegate, FlagsFor(c, m, DeclKind::Delegate), i_, start);
  D(d).type = t, D(d).doc = doc;
  Next();
  DeclId tp = (DeclId)u_.decls.size();
  if (Is(T_Lt)) ParseTypeParams(d);
  DeclId tpEnd = (DeclId)u_.decls.size();
  if (Expect(T_LParen)) ParseParams(d, T_RParen);
  DeclId last = (DeclId)u_.decls.size();
  DeclId saved = parent_;
  parent_ = d;
  ParseConstraints(d, tp, tpEnd);
  parent_ = saved;
  Expect(T_Semi);
  EndDecl(d);
  EndParams(d, tpEnd, last, D(d).span);
}

// ---------------------------------------------------------------- types
void Parser::ParseTypeDecl(const TypeCtx& c, uint32_t start, Span doc, Mods m, DeclKind k, bool record) {
  Next();
  if (!Is(T_Ident)) return Error();
  DeclId d = NewDecl(k, FlagsFor(c, m, k) | (record ? F_Record : 0), i_, start);
  D(d).doc = doc;
  uint32_t nameTok = i_;
  Next();
  DeclId saved = parent_;
  parent_ = d;
  DeclId tp = (DeclId)u_.decls.size();
  if (Is(T_Lt)) ParseTypeParams(d);
  DeclId tpEnd = (DeclId)u_.decls.size();

  DeclId ctor = kNone, first = 0, last = 0;
  if (Is(T_LParen)) {
    ctor = NewDecl(DeclKind::Constructor, F_Implicit, kNone, Cur().pos);
    D(ctor).name = toks_[nameTok].aux;
    Next();
    first = (DeclId)u_.decls.size();
    ParseParams(ctor, T_RParen);
    last = (DeclId)u_.decls.size();
    EndDecl(ctor);
    if (record)
      for (DeclId p = first; p < last; p++) {
        if (D(p).kind != DeclKind::Param || D(p).parent != ctor || !D(p).name) continue;
        DeclId prop = NewDecl(DeclKind::Property, F_Implicit | F_Getter | F_Setter, kNone, D(p).span.pos);
        D(prop).span = D(p).span, D(prop).name = D(p).name, D(prop).type = D(p).type;
      }
  }
  if (Eat(T_Colon)) {
    if (k == DeclKind::Enum) {
      TypeId t = ParseType();
      D(d).type = t;
    } else {
      size_t base = scratch_.size();
      for (;;) {
        uint32_t at = i_;
        TypeId t = ParseType();
        if (i_ == at) break;
        if (t) scratch_.push_back(t);
        if (Is(T_LParen)) {  // the arguments of the base's constructor
          Within([&] { SkipArgs(); },
                 [&] {
                   ExprId e = New(ExprKind::New, toks_[at].pos);
                   E(e).type = t;
                   Next();
                   FnState f = EnterFn(ctor == kNone ? d : ctor, false);
                   ScopeState s = OpenScope();
                   List l = ParseArgs(T_RParen, e);
                   E(e).args = l;
                   End(e);
                   CloseScope(s, PrevEnd());
                   LeaveFn(f);
                 });
        }
        if (!Eat(T_Comma)) break;
      }
      D(d).bases = Take(base);
    }
  }
  ParseConstraints(d, tp, tpEnd);
  if (Is(T_LBrace)) {
    uint32_t at = Cur().pos;
    Next();
    if (k == DeclKind::Enum) {
      ParseEnumBody(d);
    } else {
      TypeCtx in;
      in.decl = d, in.name = D(d).name, in.kind = k;
      ParseMembers(in);
    }
    Expect(T_RBrace);
    D(d).body = Between(at, PrevEnd());
    Eat(T_Semi);
  } else if (!Eat(T_Semi)) {
    Error();
  }
  parent_ = saved;
  EndDecl(d);
  if (ctor != kNone) EndParams(ctor, first, last, D(d).span);
}

void Parser::ParseExtensionBlock(const TypeCtx& c, uint32_t start, Span doc) {
  DeclId d = NewDecl(DeclKind::Class, F_Extension | F_Static, kNone, start);
  D(d).doc = doc;
  Next();
  DeclId saved = parent_;
  parent_ = d;
  DeclId tp = (DeclId)u_.decls.size();
  if (Is(T_Lt)) ParseTypeParams(d);
  DeclId tpEnd = (DeclId)u_.decls.size();
  if (Expect(T_LParen)) ParseParams(d, T_RParen);
  DeclId last = (DeclId)u_.decls.size();
  ParseConstraints(d, tp, tpEnd);
  if (Is(T_LBrace)) {
    uint32_t at = Cur().pos;
    Next();
    TypeCtx in = c;
    in.decl = d, in.extension = true;
    ParseMembers(in);
    Expect(T_RBrace);
    D(d).body = Between(at, PrevEnd());
  } else if (!Eat(T_Semi)) {
    Error();
  }
  parent_ = saved;
  EndDecl(d);
  EndParams(d, tpEnd, last, D(d).span);
}

void Parser::ParseEnumBody(DeclId) {
  while (!AtEnd() && !Is(T_RBrace)) {
    if (AtBoundary()) return;
    uint32_t start = Cur().pos;
    Span doc = DocAt(i_);
    ParseAttributes();
    if (doc.empty()) doc = DocAt(i_);
    if (!Is(T_Ident)) {
      if (AtEnd() || Is(T_RBrace)) return;
      SkipOne();
      continue;
    }
    DeclId d = NewDecl(DeclKind::EnumMember, F_Static | F_Readonly | F_Const, i_, start);
    D(d).doc = doc;
    Next();
    if (Eat(T_Eq)) InitDecl(d, SkipAt::Enum);
    EndDecl(d);
    if (!Eat(T_Comma) && !Is(T_RBrace)) Error();
  }
}

// ---------------------------------------------------------------- generics and parameters
void Parser::ParseTypeParams(DeclId owner) {  // at '<'
  DeclId saved = parent_;
  parent_ = owner;
  Next();
  uint16_t index = 0;
  while (!AtEnd() && !Is(T_Gt)) {
    uint32_t start = Cur().pos;
    ParseAttributes();
    uint32_t variance = Reserved(Cur(), K_in) ? F_Setter : Reserved(Cur(), K_out) ? F_Getter : 0;
    if (variance) Next();
    if (!Is(T_Ident)) break;
    DeclId d = NewDecl(DeclKind::TypeParam, variance, i_, start);
    D(d).paramIndex = index;
    if (index < 0xFFFF) index++;
    Next();
    EndDecl(d);
    if (!Eat(T_Comma)) break;
  }
  Expect(T_Gt);
  parent_ = saved;
}

void Parser::ParseConstraints(DeclId, DeclId firstTp, DeclId lastTp) {
  while (Is(T_Ident) && IsKw(K_where) && T(1).kind == T_Ident) {
    Next();
    DeclId tp = kNone;
    for (DeclId d = firstTp; d < lastTp && tp == kNone; d++)
      if (D(d).kind == DeclKind::TypeParam && D(d).name == Cur().aux) tp = d;
    TypeId n = NewType(TypeKind::Name, Cur().pos);
    Ty(n).name = Cur().aux, Ty(n).nameSpan = Ty(n).span = SpanOf(Cur());
    AddRef(RefKind::Type, i_, n);
    Next();
    if (!Expect(T_Colon)) return;
    size_t base = scratch_.size();
    for (;;) {
      const Token& t = Cur();
      if (Reserved(t, K_class) || Reserved(t, K_struct) || Reserved(t, K_default) ||
          (t.kind == T_Ident && (t.kw == K_unmanaged || t.kw == K_notnull) && T(1).kind != T_Dot && T(1).kind != T_Lt)) {
        if (tp != kNone && t.kw != K_default && t.kw != K_notnull) D(tp).flags |= t.kw == K_class ? F_Ref : F_Sealed;
        Next();
        Eat(T_Question);
      } else if (Reserved(t, K_new)) {
        Next();
        if (Eat(T_LParen)) Expect(T_RParen);
      } else if (t.kind == T_Ident && t.kw == K_allows && Reserved(T(1), K_ref)) {
        Next(), Next();
        if (Reserved(Cur(), K_struct)) Next();
      } else {
        uint32_t at = i_;
        TypeId ty = ParseType();
        if (i_ == at) break;
        if (ty) scratch_.push_back(ty);
      }
      if (!Eat(T_Comma)) break;
    }
    List l = Take(base);
    if (tp != kNone) D(tp).bases = l;
  }
}

bool Parser::ParseParams(DeclId owner, uint8_t close, ExprId lambda) {  // behind the opening bracket
  DeclId saved = parent_;
  parent_ = owner;
  uint32_t index = 0;
  bool ext = false;
  while (!AtEnd() && !Is(close)) {
    uint32_t start = Cur().pos, at = i_, flags = F_Local;
    ParseAttributes();
    for (;; Next()) {
      const Token& t = Cur();
      if (t.kind == T_Keyword) {
        if (t.kw == K_this) ext |= index == 0;
        else if (t.kw == K_ref || t.kw == K_out || t.kw == K_in) flags |= F_Ref | (t.kw == K_out ? F_Setter : t.kw == K_in ? F_Readonly : 0);
        else if (t.kw == K_params) flags |= F_Rest;
        else if (t.kw == K_readonly) flags |= F_Readonly;
        else break;
      } else if (!(t.kind == T_Ident && t.kw == K_scoped && (T(1).kind == T_Ident || T(1).kind == T_Keyword) &&
                   !(lambda && (T(2).kind == T_Comma || T(2).kind == T_RParen) && T(1).kind != T_Ident))) {
        break;
      }
    }
    TypeId type = 0;
    bool untyped = Is(T_Ident) && (T(1).kind == T_Comma || T(1).kind == close || T(1).kind == T_Eq) && lambda;
    if (!untyped) {
      if (Reserved(Cur(), K___arglist)) {
        Next();
        if (!Eat(T_Comma)) break;
        continue;
      }
      if (Is(T_Ident) || Is(T_Keyword) || Is(T_LParen)) type = ParseType();
    }
    DeclId d = NewDecl(DeclKind::Param, flags, Is(T_Ident) ? i_ : kNone, start);
    D(d).type = type;
    D(d).paramIndex = (uint16_t)std::min(index++, 0xFFFFu);
    if (!type) D(d).lambda = lambda;
    if (Is(T_Ident)) Next();
    else if (!(type && D(owner).kind == DeclKind::Class && (D(owner).flags & F_Extension))) Error();  // extension(int)
    if (Eat(T_Eq)) {
      D(d).flags |= F_Optional;
      Within([&] { SkipInit(SkipAt::Param); },
             [&] {
               ExprId e = ParseExpr();
               D(d).init = e;
             });
    }
    EndDecl(d);
    if (Eat(T_Comma)) continue;
    if (Is(close)) break;
    Error();
    if (Is(T_LBrace) || Is(T_RBrace) || Is(T_Semi) || Is(T_FatArrow) || AtBoundary()) break;
    if (i_ == at) SkipOne();
  }
  Expect(close);
  parent_ = saved;
  return ext;
}

void Parser::EndParams(DeclId owner, DeclId first, DeclId last, Span visible) {
  for (DeclId d = first; d < last; d++)
    if (D(d).kind == DeclKind::Param && D(d).parent == owner && !(D(d).flags & F_Implicit)) D(d).visible = visible;
}

// ---------------------------------------------------------------- functions
Parser::FnState Parser::EnterFn(DeclId fn, bool async) {
  FnState s{parent_, fn_, rets_.size(), labels_.size(), Cur().pos, async_};
  parent_ = fn_ = fn;
  async_ = async;
  return s;
}

void Parser::LeaveFn(const FnState& s) {
  if (rets_.size() > s.rets) {
    size_t base = scratch_.size();
    // (a property has two accessors)
    List old = D(fn_).returns;
    for (uint32_t i = 0; i < old.count; i++) scratch_.push_back(u_.lists[old.first + i]);
    scratch_.insert(scratch_.end(), rets_.begin() + (ptrdiff_t)s.rets, rets_.end());
    D(fn_).returns = Take(base);
    rets_.resize(s.rets);
  }
  for (size_t i = s.labels; i < labels_.size(); i++) D(labels_[i]).visible = Between(s.start, PrevEnd());
  labels_.resize(s.labels);
  parent_ = s.parent, fn_ = s.fn, async_ = s.async;
}

// Behind the parameters: constraints, the call of another constructor, the body. Ends the declaration.
void Parser::FunctionRest(DeclId fn, DeclId firstTp, DeclId lastTp, bool semicolon) {
  DeclId last = (DeclId)u_.decls.size();
  ParseConstraints(fn, firstTp, lastTp);
  ScopeState scope = OpenScope();  // what the arguments of base(...) declare can be used in the body
  if (Is(T_Colon)) {  // : base(...) / : this(...)
    Next();
    if ((Reserved(Cur(), K_base) || Reserved(Cur(), K_this)) && T(1).kind == T_LParen) {
      bool base = IsKw(K_base);
      Next();
      Within([&] { SkipArgs(); },
             [&] {
               FnState f = EnterFn(fn, false);
               const Token& word = toks_[i_ - 1];
               ExprId callee = New(base ? ExprKind::Base : ExprKind::This, word.pos);
               E(callee).span = SpanOf(word);
               ExprId e = New(ExprKind::Call, word.pos);
               E(e).a = callee;
               Next();
               List l = ParseArgs(T_RParen, e);
               E(e).args = l;
               End(e);
               LeaveFn(f);
             });
    } else {
      Error();
    }
  }
  if (Is(T_LBrace) || Is(T_FatArrow)) {
    D(fn).flags &= ~(uint32_t)(F_NoBody | F_Abstract);
    FunctionBody(fn, semicolon);
  } else {
    D(fn).flags |= F_NoBody;
    if (!Eat(T_Semi)) Error();
  }
  CloseScope(scope, PrevEnd());
  EndDecl(fn);
  EndParams(fn, fn + 1, last, D(fn).span);
}

void Parser::FunctionBody(DeclId fn, bool semicolon) {  // { ... } or => expr;
  uint32_t start = Cur().pos;
  bool arrow = Is(T_FatArrow);
  if (arrow) Next(), start = Cur().pos;
  bool whole = !region_;
  Within(
      [&] {
        if (arrow) SkipInit(SkipAt::Semi);
        else SkipBody();
      },
      [&] {
        FnState f = EnterFn(fn, (D(fn).flags & F_Async) != 0);
        int q = query_, p = pattern_;
        query_ = pattern_ = 0;
        if (arrow) {
          ScopeState s = OpenScope();
          ExprId e = ParseExpr();
          if (e) rets_.push_back(e);
          CloseScope(s, PrevEnd());
        } else {
          ParseBlock();
          // closed too early (broken code): what follows is still this function's
          while (whole && !AtEnd() && !Cancelled()) {
            SkipOne();
            ScopeState s = OpenScope();
            ParseStatements(T_RBrace);
            CloseScope(s, PrevEnd());
          }
        }
        query_ = q, pattern_ = p;
        LeaveFn(f);
      });
  D(fn).body = Between(start, PrevEnd());
  if (arrow && semicolon) Expect(T_Semi);
}

}  // namespace lang::cs
