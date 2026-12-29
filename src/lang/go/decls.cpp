// The Go parser: declarations and types (see parser.h, go.cpp).
#include "parser.h"

namespace lang::go {

// ---------------------------------------------------------------- the file
void Parser::ParseFile() {
  while (Eat(T_Semi)) {}
  if (Is(K_package)) {
    const uint32_t start = i_;
    Next();
    package_ = NewDecl(DeclKind::Namespace, 0, Is(T_Ident) ? i_ : kNone, toks_[start].pos);
    Decl& d = D(package_);
    d.doc = DocAt(start);
    d.span.len = (uint32_t)text_.size() - d.span.pos;
    if (lexed_.constraint.len) {
      const TypeId t = NewType(TypeKind::Literal, lexed_.constraint.pos);
      Ty(t).span = lexed_.constraint, Ty(t).name = in_.Str(text_.substr(lexed_.constraint.pos, lexed_.constraint.len));
      d.type = t;
    }
    Expect(T_Ident);
    if (!d.name) d.flags |= F_Implicit;
    parent_ = package_;
  } else {
    Error();
  }
  while (!AtEnd() && !Cancelled()) {
    if (Eat(T_Semi)) continue;
    switch (Kind()) {
      case K_import: ParseImports(); break;
      case K_const: ParseVars(true); break;
      case K_var: ParseVars(false); break;
      case K_type: ParseTypes(); break;
      case K_func: ParseFunc(); break;
      default: SkipOne(); continue;
    }
    if (!AtEnd() && !Is(T_Semi)) {  // something is left over: up to the next declaration
      Error();
      while (!AtEnd() && !Is(T_Semi) && !(AtDecl() && Cur().flags & TF_NewLine)) SkipOne();
    }
  }
}

template <class Spec>
void Parser::Group(Spec&& spec) {
  if (!Is(T_LParen)) return spec();
  const uint32_t end = Behind(i_), close = toks_[i_].flags & TF_Unmatched ? end : end - 1;
  Next();
  while (i_ < close && !AtEnd() && !Cancelled()) {
    if (Eat(T_Semi)) continue;
    if (close == end && AtDecl() && Cur().flags & TF_NewLine) return;
    const uint32_t at = i_;
    spec();
    if (i_ >= close) break;
    if (!Is(T_Semi)) {
      Error();
      while (i_ < close && !AtEnd() && !Is(T_Semi) && !(close == end && AtDecl() && Cur().flags & TF_NewLine)) SkipOne();
    }
    if (i_ == at) SkipOne();
  }
  if (close != end) i_ = end;
  else Error();
}

void Parser::ParseImports() {
  Next();
  Group([&] { ParseImport(); });
}

void Parser::ParseImport() {
  Import m;
  m.span.pos = Cur().pos;
  uint32_t name = kNone;
  bool dot = false;
  if (Is(T_Ident)) name = i_, Next();
  else if (Eat(T_Dot)) dot = true;
  if (!Is(T_String)) return Error();
  const Token& t = Cur();
  if (t.len < 2) return Error(), Next();
  m.kind = dot ? ImportKind::Namespace : ImportKind::All;
  m.module = in_.Str(text_.substr(t.pos + 1, t.len - 2));
  m.moduleSpan = SpanOf(t);
  if (name != kNone) {
    if (Blank(name)) m.kind = ImportKind::Side;
    m.alias = toks_[name].aux, m.aliasSpan = SpanOf(toks_[name]);
  }
  Next();
  m.span.len = PrevEnd() - m.span.pos;
  const uint32_t id = (uint32_t)u_.imports.size();
  if (name != kNone) AddRef(RefKind::Import, name, id);
  AddRef(RefKind::Import, i_ - 1, id);
  u_.imports.push_back(m);
}

uint32_t Parser::InitEnd() const {
  uint32_t k = i_;
  while (k < limit_ && toks_[k].kind != T_Semi && !Closes(toks_[k].kind)) k = Opens(toks_[k].kind) ? Behind(k) : k + 1;
  return std::min(std::max(k, i_), limit_);
}

void Parser::ParseVars(bool constant) {
  const uint32_t start = Cur().pos;
  const Span doc = DocAt(i_);
  Next();
  const bool group = Is(T_LParen);
  std::vector<ExprId> inits;  // of the last constant that had some
  TypeId type = 0;
  uint32_t row = 0;
  Group([&] {
    if (!Is(T_Ident)) return Error();
    const uint32_t from = group ? Cur().pos : start;
    Span own = group ? DocAt(i_) : doc;
    const DeclId first = (DeclId)u_.decls.size();
    const DeclKind kind = inside_ ? DeclKind::Local : DeclKind::Variable;
    while (Is(T_Ident)) {
      const DeclId d = NewDecl(kind, (constant ? F_Const | F_Readonly : 0) | (inside_ ? 0 : Access(i_)), i_, from);
      if (constant) D(d).paramIndex = (uint16_t)row;
      Next();
      if (!Is(T_Comma) || T(1).kind != T_Ident) break;
      Next();
    }
    const DeclId last = (DeclId)u_.decls.size();
    row++;
    TypeId t = 0;
    if (!Is(T_Assign) && !Is(T_Semi) && !AtEnd() && StartsType(Kind())) t = ParseType();
    std::vector<ExprId> values;
    const bool assigned = Eat(T_Assign);
    if (assigned) Within(InitEnd(), [&] { values = ParseExprs(); });
    if (constant) {
      if (assigned || t) inits = values, type = t;
      else values = inits, t = type;
    }
    if (own.empty()) own = TrailingDoc();
    if (own.empty() && group) own = doc;
    for (DeclId d = first; d < last; d++) {
      D(d).type = t, D(d).doc = own;
      if (values.size() == 1 && last - first > 1) D(d).init = Component(values[0], d - first);
      else if (d - first < values.size()) D(d).init = values[d - first];
      EndDecl(d);
      if (inside_) Bind(d, D(d).span.end());
    }
  });
}

void Parser::ParseTypes() {
  const uint32_t start = Cur().pos;
  const Span doc = DocAt(i_);
  Next();
  const bool group = Is(T_LParen);
  Group([&] {
    Span own = group ? DocAt(i_) : doc;
    ParseTypeSpec(group ? Cur().pos : start, own.empty() ? doc : own);
  });
}

// "[P any]", "[P, Q any]", "[P interface{ ... }]" but not "[N]int", "[N*2]int", "[pkg.N]int"
bool Parser::TypeParamsAhead() const {
  const Token* t = &toks_[i_ + 1];
  if (t[1].kind != T_Ident) return false;
  switch (t[2].kind) {
    case T_Ident: case T_Comma: case T_Tilde: case T_LBracket: case K_interface: case K_struct: case K_func: case K_map: case K_chan: return true;
    case T_Star: {  // P *C, or P *C | ...
      const uint32_t end = Behind(i_ + 1);
      for (uint32_t k = i_ + 4; k + 1 < end; k = Opens(toks_[k].kind) ? Behind(k) : k + 1)
        if (toks_[k].kind == T_Comma || toks_[k].kind == T_Tilde || toks_[k].kind == K_struct || toks_[k].kind == K_interface) return true;
      return false;
    }
    case T_LParen: {
      const uint32_t end = Behind(i_ + 1), in = Behind(i_ + 3);
      return in < end && toks_[in].kind == T_Comma;
    }
  }
  return false;
}

void Parser::ParseTypeSpec(uint32_t start, Span doc) {
  if (!Is(T_Ident)) return Error();
  const uint32_t name = i_;
  const bool generic = T(1).kind == T_LBracket && TypeParamsAhead();
  uint32_t k = generic ? Behind(i_ + 1) : i_ + 1;
  const bool alias = toks_[k].kind == T_Assign;
  k += alias;
  const uint8_t what = toks_[k].kind;
  const DeclKind kind = alias ? DeclKind::TypeAlias : what == K_struct ? DeclKind::Struct : what == K_interface ? DeclKind::Interface : DeclKind::TypeAlias;
  const DeclId d = NewDecl(kind, (kind == DeclKind::TypeAlias && !alias ? F_Sealed : 0) | (inside_ ? 0 : Access(name)), name, start);
  D(d).doc = doc;
  if (!inside_) types_.try_emplace(D(d).name, d);
  else if (bodies_) Bind(d, D(d).nameSpan.pos);
  Next();
  const DeclId parent = parent_;
  parent_ = d;
  const DeclId first = (DeclId)u_.decls.size();
  if (generic) ParseTypeParams(d);
  const DeclId last = (DeclId)u_.decls.size();
  if (alias) Eat(T_Assign);
  if (kind == DeclKind::Struct || kind == DeclKind::Interface) {
    Next();
    kind == DeclKind::Struct ? ParseStructBody(d) : ParseInterfaceBody(d);
  } else {
    const TypeId t = ParseType();
    D(d).type = t;
    if (!t) Error();
  }
  parent_ = parent;
  EndDecl(d);
  if (D(d).doc.empty()) D(d).doc = TrailingDoc();
  for (DeclId c = first; c < last; c++)
    if (D(c).kind == DeclKind::TypeParam && D(c).parent == d) D(c).visible = D(d).span;
}

// ---------------------------------------------------------------- functions
void Parser::ParseFunc() {
  const uint32_t start = Cur().pos;
  const Span doc = DocAt(i_);
  Next();
  const bool method = Is(T_LParen);
  const DeclId parent = parent_;
  uint32_t name = i_;
  if (method) {
    // the type it belongs to: the last name before the brackets
    const uint32_t end = Behind(i_);
    uint32_t type = kNone;
    for (uint32_t k = i_ + 1; k < end && toks_[k].kind != T_LBracket && toks_[k].kind != T_LBrace; k++)
      if (toks_[k].kind == T_Ident) type = k;
    name = end;
    if (type != kNone) {
      const Atom a = toks_[type].aux;
      auto it = types_.find(a);
      if (it == types_.end()) {
        auto [im, fresh] = implied_.try_emplace(a, (DeclId)u_.decls.size());
        if (fresh) {
          const DeclId n = NewDecl(DeclKind::Namespace, F_Implicit, kNone, start);
          D(n).name = a;
        }
        parent_ = im->second;
      } else {
        parent_ = it->second;
      }
    }
  }
  if (toks_[name].kind != T_Ident) name = kNone;
  const DeclId fn = NewDecl(method ? DeclKind::Method : DeclKind::Function, name == kNone ? 0 : Access(name), name, start);
  D(fn).doc = doc;
  if (name == kNone) D(fn).flags |= F_Implicit;
  parent_ = fn;
  const DeclId first = (DeclId)u_.decls.size();
  if (method) {
    TypeId type = 0;
    ParseReceiver(type);
    const List l = One(type);
    D(fn).bases = l;
  }
  if (!Eat(T_Ident)) Error();
  if (Is(T_LBracket)) ParseTypeParams(fn);
  if (Is(T_LParen)) ParseSignature(fn);
  else Error();
  if (Is(T_LBrace)) {
    const uint32_t open = i_, end = Behind(i_);
    Within(end, [&] { ParseFuncBody(fn); });
    D(fn).body = Between(toks_[open].pos, PrevEnd());
  } else {
    D(fn).flags |= F_NoBody;
  }
  EndDecl(fn);
  EndFunc(fn, first);
  parent_ = parent;
}

void Parser::EndFunc(DeclId fn, DeclId first) {
  const Span body = D(fn).body.empty() ? D(fn).span : D(fn).body, whole = D(fn).span;
  for (DeclId d = first; d < u_.decls.size(); d++) {
    Decl& x = D(d);
    if (x.parent != fn || x.span.pos >= body.end()) continue;
    if (x.kind == DeclKind::Param) x.visible = body;
    else if (x.kind == DeclKind::TypeParam) x.visible = whole;
    else if (!D(fn).body.empty() && x.span.pos >= body.pos) break;
  }
}

void Parser::ParseReceiver(TypeId& type) {
  const uint32_t end = Behind(i_), close = toks_[i_].flags & TF_Unmatched ? end : end - 1;
  Next();
  uint32_t name = kNone;
  if (Is(T_Ident) && i_ + 1 < close && T(1).kind != T_LBracket) name = i_, Next();
  else if (Is(T_Ident) && T(1).kind == T_LBracket && Behind(i_ + 1) < close) name = i_, Next();
  const uint32_t from = name != kNone ? toks_[name].pos : Cur().pos;
  // the names in brackets are declared here
  uint32_t k = i_;
  while (k < close && toks_[k].kind != T_LBracket) k = Step(k);
  if (k < close) {
    const uint32_t z = std::min(Behind(k), close);
    uint16_t n = 0;
    for (uint32_t j = k + 1; j < z; j = Step(j))
      if (toks_[j].kind == T_Ident) {
        const DeclId p = NewDecl(DeclKind::TypeParam, F_Local | F_Extension, j, toks_[j].pos);
        D(p).paramIndex = n++;
      }
  }
  const DeclId d = NewDecl(DeclKind::Param, F_Local | F_Extension, name, from);
  // the type itself, without references for the names in brackets
  uint32_t parens = 0;
  std::vector<uint32_t> star;
  while (i_ < close && (Is(T_Star) || Is(T_LParen))) {
    if (Is(T_Star)) star.push_back(Cur().pos);
    else parens++;
    Next();
  }
  if (Is(T_Ident) && i_ < close) {
    type = NewType(TypeKind::Name, Cur().pos);
    Ty(type).name = Cur().aux, Ty(type).nameSpan = SpanOf(Cur());
    AddRef(RefKind::Type, i_, type);
    Next();
    if (Is(T_LBracket) && i_ < close) {
      const uint32_t z = std::min(Behind(i_), close);
      const size_t base = scratch_.size();
      for (uint32_t j = i_ + 1; j < z; j = Step(j))
        if (toks_[j].kind == T_Ident) {
          const TypeId a = NewType(TypeKind::Name, toks_[j].pos);
          Ty(a).span = Ty(a).nameSpan = SpanOf(toks_[j]), Ty(a).name = toks_[j].aux;
          scratch_.push_back(a);
        }
      const List l = Take(base);
      Ty(type).args = l;
      i_ = z;
    }
    EndType(type);
  }
  while (parens-- && i_ < close && Eat(T_RParen)) {}
  for (size_t s = star.size(); s-- > 0 && type;) {
    const TypeId p = NewType(TypeKind::Pointer, star[s]);
    Ty(p).a = type;
    type = EndType(p);
  }
  if (!type || i_ < close) Error();
  i_ = end;
  D(d).type = type;
  D(d).span.len = std::max(type ? Ty(type).span.end() : 0, D(d).span.end()) - D(d).span.pos;
}

void Parser::ParseTypeParams(DeclId owner) {
  const uint32_t end = Behind(i_), close = toks_[i_].flags & TF_Unmatched ? end : end - 1;
  const DeclId parent = parent_;
  parent_ = owner;
  Next();
  uint16_t n = 0;
  while (i_ < close && !AtEnd()) {
    if (!Is(T_Ident)) {
      SkipOne();
      continue;
    }
    const DeclId first = (DeclId)u_.decls.size();
    while (Is(T_Ident) && i_ < close) {
      const DeclId d = NewDecl(DeclKind::TypeParam, F_Local, i_, Cur().pos);
      D(d).paramIndex = n++;
      Next();
      if (!Is(T_Comma) || i_ >= close) break;
      Next();
    }
    const DeclId last = (DeclId)u_.decls.size();
    const TypeId t = i_ < close ? ParseUnion() : 0;
    if (!t) Error();
    const List l = One(t);
    for (DeclId d = first; d < last; d++) D(d).bases = l, EndDecl(d);
    if (i_ < close && !Eat(T_Comma)) SkipOne();
  }
  i_ = end;
  parent_ = parent;
}

// Whether the list at the ( has names: "(a, b int)", not "(int, string)".
bool Parser::NamedParams(uint32_t at) const {
  if (toks_[at].kind != T_LParen) return false;
  const uint32_t end = Behind(at), close = toks_[at].flags & TF_Unmatched ? end : end - 1;
  for (uint32_t k = at + 1; k < close;) {
    if (toks_[k].kind == T_Ident) {
      const uint8_t n = toks_[k + 1].kind;
      if (n == T_LBracket) {
        const uint32_t z = Behind(k + 1);
        if (z < close && toks_[z].kind != T_Comma && toks_[z].kind != T_Dot) return true;
      } else if (k + 1 < close && n != T_Comma && n != T_Dot && n != T_Semi) {
        return true;
      }
    }
    while (k < close && toks_[k].kind != T_Comma) {
      if (toks_[k].kind == T_Semi || toks_[k].kind == T_LBrace) {
        if (close == end) return false;
      }
      k = Opens(toks_[k].kind) ? Behind(k) : k + 1;
    }
    k++;
  }
  return false;
}

void Parser::ParseParams(DeclId owner, bool results, std::vector<TypeId>* types) {
  const uint32_t end = Behind(i_);
  const bool open = toks_[i_].flags & TF_Unmatched;
  const uint32_t close = open ? end : end - 1;
  const bool named = NamedParams(i_);
  Next();
  uint16_t n = 0;
  const uint32_t flags = F_Local | (results ? F_Setter : 0);
  const DeclId parent = parent_;
  if (owner != kNone) parent_ = owner;
  while (i_ < close && !AtEnd()) {
    if (open && (Is(T_Semi) || Is(T_LBrace) || AtDecl())) break;
    const uint32_t at = i_;
    const DeclId first = (DeclId)u_.decls.size();
    uint32_t names = 0;
    if (named)
      while (Is(T_Ident) && i_ < close && T(1).kind != T_Dot) {
        if (owner != kNone) D(NewDecl(DeclKind::Param, flags, i_, Cur().pos)).paramIndex = n++;
        names++;
        Next();
        if (!Is(T_Comma) || i_ >= close) break;
        Next();
      }
    if (!names && owner != kNone && !results) D(NewDecl(DeclKind::Param, flags, kNone, Cur().pos)).paramIndex = n++;
    const DeclId last = (DeclId)u_.decls.size();
    TypeId t = 0;
    if (i_ < close) {
      if (Is(T_Ellipsis)) {
        const uint32_t a = i_;
        t = NewType(TypeKind::Array, Cur().pos);
        Ty(t).name = OpAtom(T_Ellipsis, toks_[a]);
        Next();
        const TypeId e = i_ < close ? ParseType() : 0;
        Ty(t).a = e;
        EndType(t);
        for (DeclId d = first; d < last; d++) D(d).flags |= F_Rest;
      } else if (!Is(T_Comma)) {
        t = ParseType();
      }
    }
    if (!t) Error();
    for (DeclId d = first; d < last; d++)
      if (D(d).kind == DeclKind::Param && D(d).parent == parent_) D(d).type = t, EndDecl(d);
    if (types)
      for (uint32_t k = 0; k < std::max(names, 1u); k++) types->push_back(t);
    if (i_ < close && !Eat(T_Comma)) SkipOne();
    if (i_ == at) SkipOne();
  }
  if (!open) i_ = end;
  else Error();
  parent_ = parent;
}

TypeId Parser::ParseResult(DeclId owner) {
  if (Is(T_LParen)) {
    std::vector<TypeId> types;
    const uint32_t start = Cur().pos;
    ParseParams(owner, true, &types);
    if (types.size() == 1) return types[0];
    if (types.empty()) return 0;
    const TypeId t = NewType(TypeKind::Tuple, start);
    const size_t base = scratch_.size();
    scratch_.insert(scratch_.end(), types.begin(), types.end());
    const List l = Take(base);
    Ty(t).args = l;
    return EndType(t);
  }
  return StartsType(Kind()) && !AtEnd() ? ParseType() : 0;
}

void Parser::ParseSignature(DeclId owner) {
  ParseParams(owner, false, nullptr);
  const TypeId r = ParseResult(owner);
  D(owner).type = r;
}

// ---------------------------------------------------------------- types
TypeId Parser::ParseType() {
  Deep deep(*this);
  if (deep.over) return SkipOne(), 0;
  const uint32_t start = Cur().pos;
  switch (Kind()) {
    case T_Ident: return ParseTypeName();
    case T_Star: {
      Next();
      const TypeId p = NewType(TypeKind::Pointer, start), a = ParseType();
      Ty(p).a = a;
      return EndType(p);
    }
    case T_LParen: {
      Next();
      const TypeId t = ParseType();
      Expect(T_RParen);
      return t;
    }
    case T_LBracket: return ParseArrayType();
    case K_struct:
    case K_interface: return ParseObjectType();
    case K_func: return ParseFuncType();
    case K_map: {
      const TypeId t = NewType(TypeKind::Prim, start);
      Ty(t).name = in_.Str("map"), Ty(t).nameSpan = SpanOf(Cur());
      Next();
      const size_t base = scratch_.size();
      if (Expect(T_LBracket)) {
        const TypeId k = ParseType();
        Expect(T_RBracket);
        const TypeId v = ParseType();
        scratch_.push_back(k), scratch_.push_back(v);
      }
      const List l = Take(base);
      Ty(t).args = l;
      return EndType(t);
    }
    case T_Arrow:
    case K_chan: {
      const TypeId t = NewType(TypeKind::Prim, start);
      const bool recv = Eat(T_Arrow);
      Ty(t).nameSpan = SpanOf(Cur());
      Expect(K_chan);
      const bool send = !recv && Eat(T_Arrow);
      Ty(t).name = in_.Str(recv ? "<-chan" : send ? "chan<-" : "chan");
      const TypeId e = ParseType();
      const List l = One(e);
      Ty(t).args = l;
      return EndType(t);
    }
  }
  Error();
  return 0;
}

TypeId Parser::ParseTypeName() {
  const uint32_t start = Cur().pos;
  TypeId t = NewType(TypeKind::Name, start);
  Ty(t).name = Cur().aux, Ty(t).nameSpan = SpanOf(Cur());
  AddRef(RefKind::Type, i_, t);
  Next();
  EndType(t);
  if (Is(T_Dot)) {
    Next();
    if (!Is(T_Ident)) return Error(), t;
    const TypeId q = NewType(TypeKind::Qualified, start);
    Ty(q).a = t, Ty(q).name = Cur().aux, Ty(q).nameSpan = SpanOf(Cur());
    AddRef(RefKind::Type, i_, q);
    Next();
    t = EndType(q);
  }
  if (Is(T_LBracket) && T(1).kind != T_RBracket && !AtEnd()) {
    const uint32_t end = Behind(i_), close = toks_[i_].flags & TF_Unmatched ? end : end - 1;
    Next();
    const size_t base = scratch_.size();
    while (i_ < close && !AtEnd()) {
      const uint32_t at = i_;
      if (const TypeId a = ParseType()) scratch_.push_back(a);
      if (i_ < close && !Eat(T_Comma)) SkipOne();
      if (i_ == at) SkipOne();
    }
    i_ = std::max(i_, end);
    const List l = Take(base);
    Ty(t).args = l;
    EndType(t);
  }
  return t;
}

TypeId Parser::ParseArrayType() {
  const TypeId t = NewType(TypeKind::Array, Cur().pos);
  const uint32_t end = Behind(i_);
  const bool open = toks_[i_].flags & TF_Unmatched;
  Next();
  if (open) Error();
  if (!open && i_ < end - 1) {
    const Span s = Between(Cur().pos, toks_[end - 2].end());
    const TypeId n = NewType(TypeKind::Literal, s.pos);
    Ty(n).span = s;
    if (s.len <= 64) Ty(n).name = in_.Str(text_.substr(s.pos, s.len));
    Ty(t).b = n;
    if (Is(T_Ellipsis)) i_ = end - 1;
    else {
      const bool lit = noLit_;
      noLit_ = false;
      Within(end - 1, [&] { ParseExpr(); });
      noLit_ = lit;
    }
  }
  if (!open) i_ = end;
  else Eat(T_RBracket);
  const TypeId e = StartsType(Kind()) ? ParseType() : (Error(), 0);
  Ty(t).a = e;
  return EndType(t);
}

TypeId Parser::ParseFuncType() {
  const uint32_t start = Cur().pos;
  const TypeId t = NewType(TypeKind::Function, start);
  Next();
  if (!Is(T_LParen)) return Error(), EndType(t);
  DeclId fn = kNone;
  if (NamedParams(i_) || (!(Cur().flags & TF_Unmatched) && NamedParams(Behind(i_)))) {
    fn = NewDecl(DeclKind::Function, F_Implicit | F_NoBody, kNone, start);
    Ty(t).decl = fn;
  }
  std::vector<TypeId> params;
  const DeclId first = (DeclId)u_.decls.size();
  ParseParams(fn, false, &params);
  const size_t base = scratch_.size();
  scratch_.insert(scratch_.end(), params.begin(), params.end());
  const List l = Take(base);
  Ty(t).args = l;
  const TypeId r = ParseResult(fn);
  Ty(t).a = r;
  EndType(t);
  if (fn != kNone) {
    D(fn).type = r;
    EndDecl(fn);
    EndFunc(fn, first);
  }
  return t;
}

TypeId Parser::ParseObjectType() {
  const uint32_t start = Cur().pos;
  const bool iface = Is(K_interface);
  const TypeId t = NewType(TypeKind::Object, start);
  const DeclId d = NewDecl(DeclKind::Object, iface ? F_Abstract : 0, kNone, start);
  Ty(t).decl = d;
  Next();
  iface ? ParseInterfaceBody(d) : ParseStructBody(d);
  EndDecl(d);
  return EndType(t);
}

void Parser::ParseStructBody(DeclId owner) {
  if (!Is(T_LBrace)) return Error();
  const uint32_t open = i_, end = Behind(i_);
  const bool broken = toks_[i_].flags & TF_Unmatched;
  const uint32_t close = broken ? end : end - 1;
  Next();
  const DeclId parent = parent_;
  parent_ = owner;
  while (i_ < close && !AtEnd()) {
    if (Eat(T_Semi)) continue;
    if (broken && AtDecl() && Cur().flags & TF_NewLine) break;
    const uint32_t at = i_;
    Span doc = DocAt(i_);
    const uint32_t from = Cur().pos;
    const DeclId first = (DeclId)u_.decls.size();
    DeclId last = first;
    auto embedded = [&] {
      if (Is(T_Star) || Is(T_LParen)) return true;
      const uint8_t n = T(1).kind;
      if (n == T_Dot || n == T_Semi || n == T_String || i_ + 1 >= close) return true;
      if (n != T_LBracket || T(2).kind == T_RBracket) return false;
      const uint32_t z = Behind(i_ + 1);
      return z >= close || toks_[z].kind == T_Semi || toks_[z].kind == T_String;
    };
    if (Is(T_Ident) || Is(T_Star) || Is(T_LParen)) {
      if (embedded()) {
        const DeclId d = NewDecl(DeclKind::Field, F_Implicit, kNone, from);
        last = d + 1;
        const TypeId t = ParseType();
        D(d).type = t;
        TypeId n = t;
        for (int k = 0; k < 4 && n && Ty(n).kind == TypeKind::Pointer; k++) n = Ty(n).a;
        if (n && (Ty(n).kind == TypeKind::Name || Ty(n).kind == TypeKind::Qualified)) {
          D(d).name = Ty(n).name, D(d).nameSpan = Ty(n).nameSpan;
          const char c = text_[Ty(n).nameSpan.pos];
          D(d).flags |= c >= 'A' && c <= 'Z' ? F_Exported : F_Internal;
        } else {
          Error();
        }
      } else {
        while (Is(T_Ident) && i_ < close) {
          NewDecl(DeclKind::Field, Access(i_), i_, from);
          Next();
          if (!Is(T_Comma)) break;
          Next();
        }
        last = (DeclId)u_.decls.size();
        const TypeId t = i_ < close ? ParseType() : 0;
        if (!t) Error();
        for (DeclId d = first; d < last; d++) D(d).type = t;
      }
      Eat(T_String);
      if (doc.empty()) doc = TrailingDoc();
      for (DeclId d = first; d < last; d++) D(d).doc = doc, EndDecl(d);
    }
    if (i_ < close && !Is(T_Semi)) {
      Error();
      while (i_ < close && !AtEnd() && !Is(T_Semi) && !(broken && AtDecl() && Cur().flags & TF_NewLine)) SkipOne();
    }
    if (i_ == at) SkipOne();
  }
  if (!broken) i_ = end;
  else Error();
  parent_ = parent;
  D(owner).body = Between(toks_[open].pos, PrevEnd());
}

void Parser::ParseInterfaceBody(DeclId owner) {
  if (!Is(T_LBrace)) return Error();
  const uint32_t open = i_, end = Behind(i_);
  const bool broken = toks_[i_].flags & TF_Unmatched;
  const uint32_t close = broken ? end : end - 1;
  Next();
  const DeclId parent = parent_;
  parent_ = owner;
  std::vector<TypeId> bases;
  while (i_ < close && !AtEnd()) {
    if (Eat(T_Semi)) continue;
    if (broken && AtDecl() && Cur().flags & TF_NewLine && !(Is(K_func))) break;
    const uint32_t at = i_;
    if (Is(T_Ident) && T(1).kind == T_LParen) {
      Span doc = DocAt(i_);
      const DeclId m = NewDecl(DeclKind::Method, F_NoBody | F_Abstract | Access(i_), i_, Cur().pos);
      const DeclId first = (DeclId)u_.decls.size();
      Next();
      parent_ = m;
      ParseSignature(m);
      parent_ = owner;
      EndDecl(m);
      EndFunc(m, first);
      D(m).doc = doc.empty() ? TrailingDoc() : doc;
    } else if (const TypeId t = ParseUnion()) {
      bases.push_back(t);
    }
    if (i_ < close && !Is(T_Semi)) {
      Error();
      while (i_ < close && !AtEnd() && !Is(T_Semi) && !(broken && AtDecl() && Cur().flags & TF_NewLine)) SkipOne();
    }
    if (i_ == at) SkipOne();
  }
  if (!broken) i_ = end;
  else Error();
  parent_ = parent;
  const size_t base = scratch_.size();
  scratch_.insert(scratch_.end(), bases.begin(), bases.end());
  const List l = Take(base);
  D(owner).bases = l;
  D(owner).body = Between(toks_[open].pos, PrevEnd());
}

TypeId Parser::ParseUnion() {
  const uint32_t start = Cur().pos;
  const size_t base = scratch_.size();
  for (;;) {
    TypeId t = 0;
    if (Is(T_Tilde)) {
      t = NewType(TypeKind::Other, Cur().pos);
      Next();
      const TypeId a = StartsType(Kind()) ? ParseType() : (Error(), 0);
      const List l = One(a);
      Ty(t).args = l;
      EndType(t);
    } else if (StartsType(Kind())) {
      t = ParseType();
    } else {
      Error();
    }
    if (t) scratch_.push_back(t);
    if (!Eat(T_Bar)) break;
  }
  const size_t n = scratch_.size() - base;
  if (n <= 1) {
    const TypeId t = n ? scratch_.back() : 0;
    scratch_.resize(base);
    return t;
  }
  const TypeId t = NewType(TypeKind::Union, start);
  const List l = Take(base);
  Ty(t).args = l;
  return EndType(t);
}

}  // namespace lang::go
