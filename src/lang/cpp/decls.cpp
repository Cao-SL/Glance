// C / C++ declarations: at file, namespace and class level, and (through LocalDecl in stmts.cpp) inside of functions.
#include "parser.h"

namespace lang::cpp {

static bool IsAccess(uint8_t kw) { return kw == K_public || kw == K_private || kw == K_protected; }
// Macros that stand for "namespace x {" and "}". What they are is written in another file, but whole libraries hang on it.
static std::string_view OpensNamespace(std::string_view s) {
  if (s == "_STD_BEGIN" || s == "_LIBCPP_BEGIN_NAMESPACE_STD") return "std";
  if (s == "_STDEXT_BEGIN") return "stdext";
  if (s == "FMT_BEGIN_NAMESPACE") return "fmt";
  if (s == "NLOHMANN_JSON_NAMESPACE_BEGIN") return "nlohmann";
  if (s == "RAPIDJSON_NAMESPACE_BEGIN") return "rapidjson";
  return {};
}
static bool ClosesNamespace(std::string_view s) {
  return s == "_STD_END" || s == "_LIBCPP_END_NAMESPACE_STD" || s == "_STDEXT_END" || s == "FMT_END_NAMESPACE" ||
         s == "NLOHMANN_JSON_NAMESPACE_END" || s == "RAPIDJSON_NAMESPACE_END";
}

static bool IsClassKw(uint8_t kw) { return kw == K_class || kw == K_struct || kw == K_union; }

// ---------------------------------------------------------------- items
void Parser::ParseItems(Ctx& c, bool file) {
  while (!AtEnd()) {
    if (Cancelled()) return;
    if (Is(T_RBrace)) {
      if (!file) return;
      SkipOne();
      continue;
    }
    if (Eat(T_Semi)) continue;
    uint32_t at = i_;
    ParseDeclaration(c);
    if (i_ == at) SkipOne();
  }
}

// What could not be understood ends at a ; or behind a block, or where a new line begins with a word that starts a
// declaration.
void Parser::Recover() {
  Error();
  uint32_t at = i_;
  while (!AtEnd() && !Is(T_RBrace)) {
    const Token& t = Cur();
    if (i_ > at && (t.flags & TF_NewLine) && t.kind == T_Keyword) {
      switch (t.kw) {
        case K_class: case K_struct: case K_union: case K_enum: case K_namespace: case K_template: case K_typedef: case K_using:
        case K_public: case K_private: case K_protected: case K_static: case K_extern: case K_inline: case K_virtual:
        case K_constexpr: case K_friend: case K_void:
          return;
      }
    }
    if (Eat(T_Semi)) return;
    bool block = Is(T_LBrace);
    if (block || Is(T_LParen) || Is(T_LBracket)) {
      uint32_t z = Behind(i_);
      Names(i_, z);
      i_ = z;
      if (!block) continue;
      Eat(T_Semi);
      return;
    }
    Names(i_, i_ + 1);
    Next();
  }
}

uint32_t Parser::FlagsFor(const Ctx& c, const Specs& s) const {
  uint32_t f = s.isStatic ? F_Static : 0;
  if (c.scope == S_Class) f |= c.access;
  if (c.scope == S_Local || region_) f |= F_Local;
  else if (c.scope == S_Namespace && !s.isStatic && !c.hidden) f |= F_Exported;
  if (s.isConstexpr) f |= F_Const;
  return f;
}

// NAME(int f(int)): a macro with one function declaration in it
bool Parser::WrapsDecl(uint32_t i) {
  if (toks_[i].kind != T_Ident || toks_[i + 1].kind != T_LParen || !Caps(i)) return false;
  const uint32_t z = BehindPair(i + 1);
  if (!z) return false;
  Scan s = ScanType(SkipNoise(i + 2));
  uint32_t k = s.end ? SkipNoise(s.end) : 0;
  if (!k || k >= z) return false;
  if (toks_[k].kind == T_Ident && toks_[k + 1].kind == T_Ident && Caps(k)) k++;  // int CONVENTION f(int)
  return toks_[k].kind == T_Ident && toks_[k + 1].kind == T_LParen && BehindPair(k + 1) == z - 1 && IsParams(k + 1, false);
}

void Parser::ParseDeclaration(Ctx& c) {
  Deep deep(*this);
  if (deep.over) return SkipOne();
  uint32_t start = Cur().pos, at = i_;
  Span doc = DocAt(i_);
  if (start_ != kNone) start = start_, doc = doc_, start_ = kNone;
  size_t heads = ParseHeads();
  auto done = [&] { heads_.resize(heads); };
  if (c.scope != S_Local && WrapsDecl(i_)) {
    const uint32_t z = Behind(i_ + 1);
    if (bodies_) NameAt(i_);
    Next(), Next();
    const uint8_t kind = toks_[z - 1].kind;
    toks_[z - 1].kind = T_Semi;
    ParseDeclaration(c);
    toks_[z - 1].kind = kind;
    i_ = std::max(i_, z);
    Eat(T_Semi);
    return done();
  }
  auto block = [&] {  // { more of the same }
    Next();
    ParseItems(c, false);
    Expect(T_RBrace);
  };
  const Token &t = Cur(), &n = T(1);
  if (t.kind == T_Keyword) {
    switch (t.kw) {
      case K_namespace:
        ParseNamespace(c, start, doc, false);
        return done();
      case K_inline:
        if (!Res(n, K_namespace)) break;
        Next();
        ParseNamespace(c, start, doc, true);
        return done();
      case K_using:
        ParseUsing(c, start, doc, heads);
        return done();
      case K_static_assert:
      case K__Static_assert:
        Next();
        if (Is(T_LParen)) {
          Upto(Behind(i_), [&] {
            Next();
            size_t base = scratch_.size();
            ParseArgs(T_RParen);
            scratch_.resize(base);
          });
        }
        Eat(T_Semi);
        return done();
      case K_public:
      case K_private:
      case K_protected: {
        uint8_t kw = t.kw;
        Next();
        if (Is(T_Ident) && T(1).kind == T_Colon) Next();  // public slots:
        if (c.scope == S_Class) c.access = kw == K_private ? F_Private : kw == K_protected ? F_Protected : 0;
        if (!Eat(T_Colon)) Error();
        return done();
      }
      case K_extern:
        if (n.kind == T_String && T(2).kind == T_LBrace) {
          Next(), Next();
          block();
          return done();
        }
        if (Res(n, K_template)) {
          Next();
          goto instance;
        }
        break;
      case K_template:  // template class X<int>;
      instance: {
        uint32_t k = i_ + 1;
        while (k < limit_ && toks_[k].kind != T_Semi && toks_[k].kind != T_LBrace && toks_[k].kind != T_RBrace) k++;
        Names(i_, k);
        i_ = k;
        Eat(T_Semi);
        return done();
      }
      case K_export:
        Next();
        if (Is(T_LBrace)) block();
        else if (Is(T_Ident) && ParseModule()) return done();
        else ParseDeclaration(c);
        return done();
      case K_asm:
      case K___asm:
      case K___asm__:
        Next();
        while (!AtEnd() && !(Cur().flags & TF_NewLine) && !Is(T_Semi) && !Is(T_RBrace)) i_ = Is(T_LParen) || Is(T_LBrace) ? Behind(i_) : i_ + 1;
        Eat(T_Semi);
        return done();
      case K_concept: {
        Next();
        if (!Is(T_Ident)) {
          Recover();
          return done();
        }
        Specs s;
        DeclId d = NewDecl(DeclKind::Interface, FlagsFor(c, s), i_, start);
        D(d).doc = doc;
        Next();
        AttachHeads(d, heads);
        if (Expect(T_Eq)) InitDecl(d);
        Expect(T_Semi);
        EndDecl(d);
        return done();
      }
    }
  } else if (t.kind == T_Ident) {
    if (!t.kw && heads_.size() == heads && NamespaceMacro(c, start)) return done();
    if ((t.kw == K_import || t.kw == K_module) && c.scope == S_Namespace && ParseModule()) return done();
    if ((t.kw == K___if_exists || t.kw == K___if_not_exists) && n.kind == T_LParen && toks_[Behind(i_ + 1)].kind == T_LBrace) {
      i_ = Behind(i_ + 1);
      block();
      return done();
    }
    if (c.scope == S_Class && n.kind == T_Colon && T(2).kind != T_Number && !ClassAhead(i_, c, false)) {  // signals:
      if (bodies_) NameAt(i_);
      Next(), Next();
      c.access = 0;
      return done();
    }
  }

  Specs s;
  if (!ParseSpecs(s, SpecAt::Decl, c, start, doc, heads)) return done();
  if (s.restart) return done();
  if (!s.has && s.macro && i_ > at && Is(T_Keyword) && !(Cur().flags & TF_NewLine) && heads_.size() == heads && !AtEnd()) {
    start_ = start, doc_ = doc;  // EXPORT template <class T> ...: goes on as if that word was not there
    return ParseDeclaration(c);
  }
  if (Is(T_Semi)) {
    Next();
    if (s.def != kNone) {
      EndDecl(s.def);
      TrailDoc(s.def);
    }
    return done();
  }
  if (!s.has) {
    bool name = Is(T_Ident) || Is(T_ColonColon) || Is(T_Tilde) || Res(Cur(), K_operator);
    if (!name) {
      if (i_ > at && !Is(T_LBrace)) return done();  // only macros
      Recover();
      return done();
    }
  } else if (s.def != kNone && (AtEnd() || Is(T_RBrace) || ((Cur().flags & TF_NewLine) && Is(T_Keyword)))) {
    Error();  // the ; is missing
    return done();
  }
  Declarators(c, s, start, doc, heads);
  done();
}

// ---------------------------------------------------------------- namespaces, using, modules
void Parser::ParseNamespace(Ctx& c, uint32_t start, Span doc, bool isInline) {
  Next();
  ParseAttributes();
  if (Is(T_Ident) && T(1).kind == T_Eq) {  // namespace a = b::c;
    Import m;
    m.kind = ImportKind::Alias;
    m.scope = c.decl;
    m.alias = Cur().aux, m.aliasSpan = SpanOf(Cur());
    if (bodies_) importRefs_.push_back({(uint32_t)(region_ ? inner_.size() : later_.size()) | (region_ ? 0x80000000u : 0), m.aliasSpan});
    Next(), Next();
    uint32_t from = Cur().pos;
    m.type = ParseTypeName();
    m.moduleSpan = Between(from, PrevEnd());
    m.module = in_.Str(Text(m.moduleSpan));
    if (!Expect(T_Semi)) Recover();
    m.span = Between(start, PrevEnd());
    return AddImport(m);
  }
  DeclId saved = parent_, first = kNone, last = kNone;
  Ctx in;
  in.hidden = c.hidden;
  std::vector<DeclId> all;
  for (;;) {
    while (Is(T_Ident) && T(1).kind == T_Ident) {  // namespace EXPORT a
      if (bodies_) NameAt(i_);
      Next();
      ParseAttributes();
    }
    uint32_t inl = isInline ? F_Partial : 0;
    if (Res(Cur(), K_inline)) Next(), inl = F_Partial;
    if (!Is(T_Ident)) break;
    last = NewDecl(DeclKind::Namespace, inl | (in.hidden ? 0 : F_Exported) | (region_ ? F_Local : 0), i_, start);
    if (region_) AddLocal(last, false);
    if (first == kNone) first = last;
    D(last).doc = doc;
    all.push_back(last);
    parent_ = last;
    isInline = false;
    Next();
    if (Is(T_LParen)) ParseMacroArgs();  // namespace NS(a) {
    ParseAttributes();
    if (!Eat(T_ColonColon)) break;
  }
  if (last == kNone) {
    if (!Is(T_LBrace)) {
      Recover();
      return;
    }
    last = NewDecl(DeclKind::Namespace, (isInline ? F_Partial : 0) | (region_ ? F_Local : 0), kNone, start);
    if (region_) AddLocal(last, false);
    D(last).doc = doc;
    all.push_back(last);
    parent_ = last;
    in.hidden = true;
  }
  Span body;
  if (Is(T_LBrace)) {
    body.pos = Cur().pos;
    Next();
    in.decl = last;
    const size_t open = opened_.size();
    ParseItems(in, false);
    while (opened_.size() > open) CloseNamespace(nullptr);
    Expect(T_RBrace);
    body.len = PrevEnd() - body.pos;
  } else {
    Error();
    Eat(T_Semi);
  }
  for (DeclId d : all) {
    D(d).body = body;
    D(d).span.len = std::max({body.end(), PrevEnd(), D(d).nameSpan.end()}) - start;
  }
  parent_ = saved;
}

void Parser::AddImport(Import m) {
  while (m.scope != kNone && D(m.scope).kind != DeclKind::Namespace) m.scope = D(m.scope).parent;
  if (region_) {
    m.flags |= I_Dynamic;
    inner_.push_back(m);
  } else {
    later_.push_back(m);
  }
}

void Parser::ParseUsing(Ctx& c, uint32_t start, Span doc, size_t heads) {
  Next();
  DeclId ns = parent_;
  while (ns != kNone && D(ns).kind != DeclKind::Namespace) ns = D(ns).parent;
  Import m;
  m.scope = ns;
  auto target = [&] {
    uint32_t from = Cur().pos;
    m.type = ParseTypeName();
    m.moduleSpan = Between(from, PrevEnd());
    if (m.type) m.module = in_.Str(Text(m.moduleSpan));
  };
  auto semi = [&] {
    ParseAttributes();
    Trailing();
    if (!Eat(T_Semi)) Recover();
  };
  if (Res(Cur(), K_namespace) || Res(Cur(), K_enum)) {
    m.kind = Res(Cur(), K_enum) ? ImportKind::Static : ImportKind::Namespace;
    Next();
    ParseAttributes();
    target();
    semi();
    m.span = Between(start, PrevEnd());
    if (m.type) AddImport(m);
    return;
  }
  if (Is(T_Ident) && (T(1).kind == T_Eq || (T(1).kind == T_Ident && T(2).kind == T_Eq) || (T(1).kind != T_ColonColon && toks_[SkipNoise(i_ + 1)].kind == T_Eq))) {
    Specs s;
    DeclId d = NewDecl(DeclKind::TypeAlias, FlagsFor(c, s), i_, start);
    D(d).doc = doc;
    if (region_) AddLocal(d, false);
    Next();
    ParseAttributes();
    if (Is(T_Ident)) {
      if (bodies_) NameAt(i_);
      Next();
    }
    AttachHeads(d, heads);
    Expect(T_Eq);
    DeclId saved = parent_;
    parent_ = d;  // (a struct can be written there)
    const bool plain = plain_;
    plain_ = true;
    TypeId t = ParseType();
    plain_ = plain;
    if (Is(T_Ident) && Caps(i_) && T(1).kind == T_LParen) {  // using F = void CONVENTION(int)
      if (bodies_) NameAt(i_);
      Next();
      Dtor f;
      t = BuildDtor(t, f, d, start);
    }
    if (Is(T_Ident) && Caps(i_) && T(1).kind == T_Semi) {
      if (bodies_) NameAt(i_);
      Next();
    }
    parent_ = saved;
    D(d).type = t;
    semi();
    EndDecl(d);
    TrailDoc(d);
    return;
  }
  for (;;) {
    if (Res(Cur(), K_typename)) Next();
    uint32_t from = Cur().pos;
    m.type = 0, m.module = 0;
    target();
    if (Is(T_ColonColon)) {  // a::operator+
      Next();
      bool conv;
      if (Res(Cur(), K_operator)) i_ = std::min(ScanOperator(i_, conv), limit_);
    } else if (m.type) {
      const Type last = Ty(m.type);
      if (c.scope == S_Class) {
        Specs s;
        DeclId d = NewDecl(DeclKind::TypeAlias, FlagsFor(c, s), last.name, Span(), from);
        D(d).flags |= F_Implicit;
        D(d).type = m.type, D(d).doc = doc;
        D(d).nameSpan = last.nameSpan;  // (the name is a reference to what it stands for, not to this)
        EndDecl(d);
        if (region_) AddLocal(d, false);
      } else {
        m.kind = ImportKind::Alias;
        m.name = 0;
        m.alias = last.name, m.aliasSpan = last.nameSpan;
        m.span = Between(start, PrevEnd());
        AddImport(m);
      }
    }
    Eat(T_Ellipsis);
    if (!Eat(T_Comma)) break;
    start = Cur().pos;
  }
  semi();
}

// At a name that opens or closes a namespace? The Namespace has no place in the text: F_Implicit, and F_Exported to tell it
// from the ones that a qualified name stands for.
bool Parser::NamespaceMacro(Ctx& c, uint32_t start) {
  if (region_ || c.scope != S_Namespace || Cur().len < 8 || !Caps(i_)) return false;
  const std::string_view s = Text(i_);
  if (std::string_view name = OpensNamespace(s); !name.empty()) {
    const DeclId d = NewDecl(DeclKind::Namespace, F_Implicit | F_Exported, in_.Str(name), Span(), start);
    opened_.push_back({d, parent_, c.decl});
    parent_ = c.decl = d;
  } else if (!ClosesNamespace(s)) {
    return false;
  } else if (!opened_.empty() && opened_.back().ns == parent_) {
    if (bodies_) NameAt(i_);
    Next();
    CloseNamespace(&c);
    return true;
  }
  if (bodies_) NameAt(i_);
  Next();
  return true;
}

void Parser::CloseNamespace(Ctx* c) {
  const Opened o = opened_.back();
  opened_.pop_back();
  EndDecl(o.ns);
  D(o.ns).body = D(o.ns).span;
  parent_ = o.parent;
  if (c) c->decl = o.scope;
}

// At "module" or "import" (behind "export"). False: it is an ordinary name here.
bool Parser::ParseModule() {
  const bool import = IsKw(K_import);
  if (!import && !IsKw(K_module)) return false;
  if (lexed_.c) return false;
  const Token& n = T(1);
  uint32_t start = Cur().pos;
  if (i_ && Res(toks_[i_ - 1], K_export)) start = toks_[i_ - 1].pos;
  Import m;
  uint32_t k = i_ + 1;
  if (!import && n.kind == T_Semi) {  // module;
    Next(), Next();
    return true;
  }
  if (import && (n.kind == T_String || n.kind == T_Lt)) {
    m.kind = ImportKind::Include;
    if (n.kind == T_Lt) {
      while (k < limit_ && toks_[k].kind != T_Gt && toks_[k].kind != T_Semi) k++;
      if (toks_[k].kind != T_Gt) return false;
      m.flags = I_System;
    }
    k++;
    m.moduleSpan = Between(n.pos, toks_[k - 1].end());
    std::string_view s = Text(m.moduleSpan);
    if (s.size() < 3) return false;
    m.module = in_.Str(s.substr(1, s.size() - 2));
  } else {
    if (n.kind != T_Ident && n.kind != T_Colon) return false;
    while (toks_[k].kind == T_Ident || toks_[k].kind == T_Dot || toks_[k].kind == T_Colon || Res(toks_[k], K_private)) k++;
    if (toks_[k].kind != T_Semi && !(toks_[k].kind == T_LBracket && toks_[k + 1].kind == T_LBracket)) return false;
    if (import && toks_[k - 1].kind != T_Ident) return false;
    m.moduleSpan = Between(n.pos, toks_[k - 1].end());
    m.module = in_.Str(Text(m.moduleSpan));
    m.kind = import ? ImportKind::Side : ImportKind::ExportName;
  }
  if (bodies_) importRefs_.push_back({(uint32_t)later_.size(), m.moduleSpan});
  i_ = k;
  ParseAttributes();
  Eat(T_Semi);
  m.span = Between(start, PrevEnd());
  later_.push_back(m);
  return true;
}

// ---------------------------------------------------------------- template heads
// Moves behind the '>' of a template head; its '<' gets the TF_Generic flag and the place of the '>'.
void Parser::SkipHead() {
  const uint32_t lt = i_;
  int depth = 1;
  uint32_t k = lt + 1;
  for (; k < limit_; k++) {
    const Token& t = toks_[k];
    if (t.kind == T_Gt) {
      if (!--depth) break;
    } else if (t.kind == T_Lt) {
      if (Res(toks_[k - 1], K_template)) depth++;
      else if (toks_[k - 1].kind == T_Ident && IsArgs(k)) k = toks_[k].aux;
    } else if (t.kind == T_LParen || t.kind == T_LBracket || t.kind == T_LBrace) {
      uint32_t z = BehindPair(k);
      if (!z) break;
      k = z - 1;
    } else if (t.kind == T_Semi || t.kind == T_RBrace || t.kind == T_RParen) {
      break;
    }
  }
  k = std::min(k, limit_);
  toks_[lt].flags |= TF_Generic;
  toks_[lt].flags &= ~TF_NotGeneric;
  toks_[lt].aux = k;
  i_ = k;
  if (Is(T_Gt)) Next();
  else Error();
}

void Parser::SkipRequires() {  // at "requires": a && b || (c)
  Next();
  for (;;) {
    while (Is(T_Bang)) Next();
    if (Is(T_LParen)) {
      i_ = Behind(i_);
    } else if (Res(Cur(), K_requires)) {
      Next();
      if (Is(T_LParen)) i_ = Behind(i_);
      if (Is(T_LBrace)) i_ = Behind(i_);
    } else if (Is(T_Ident) || Is(T_ColonColon)) {
      Scan s = ScanName(i_);
      i_ = std::max(s.end, i_ + 1);
      if (Is(T_LParen)) i_ = Behind(i_);
    } else if (Is(T_Keyword) && (IsKw(K_true) || IsKw(K_false))) {
      Next();
    } else {
      return;
    }
    if (!Is(T_AndAnd) && !Is(T_OrOr)) return;
    Next();
  }
}

size_t Parser::ParseHeads() {
  size_t base = heads_.size();
  while (Res(Cur(), K_template) && T(1).kind == T_Lt) {
    Next();
    heads_.push_back(i_);
    SkipHead();
    if (Res(Cur(), K_requires)) SkipRequires();
  }
  return base;
}

// The heads in front of a declaration become its children.
void Parser::AttachHeads(DeclId d, size_t base) {
  if (heads_.size() == base) return;
  uint32_t at = i_;
  DeclId saved = parent_;
  for (size_t i = base; i < heads_.size(); i++) {
    ParseTypeParams(d, heads_[i]);
    if (Res(Cur(), K_requires)) {
      uint32_t k = i_;
      SkipRequires();
      uint32_t z = i_;
      i_ = k;
      Upto(z, [&] {
        Next();
        ParseExpr(P_OrOr);
      });
    }
  }
  heads_.resize(base);
  parent_ = saved;
  i_ = at;
}

void Parser::ParseTypeParams(DeclId owner, uint32_t lt) {
  Deep deep(*this);
  i_ = lt;
  const uint32_t close = std::min(toks_[lt].aux, limit_);
  if (deep.over) {
    i_ = close;
    Eat(T_Gt);
    return;
  }
  Next();
  DeclId saved = parent_;
  uint16_t index = 0;
  while (i_ < close) {
    if (Cancelled()) break;
    parent_ = owner;
    uint32_t start = Cur().pos, at = i_;
    DeclId d = kNone;
    size_t inner = heads_.size();
    if (Res(Cur(), K_template) && T(1).kind == T_Lt) ParseHeads();
    bool constrained = false;
    if (Is(T_Ident) || Is(T_ColonColon)) {  // Concept T, or Type value
      Scan s = ScanName(i_);
      uint32_t k = s.end;
      if (k && toks_[k].kind == T_Ellipsis) k++;
      if (k && k < close && toks_[k].kind == T_Ident) {
        uint8_t h = Hint(toks_[s.name].aux);
        std::string_view type = Text(s.name), name = Text(k);
        constrained = (h & N_Concept) || (!(h & N_Type) && !type.ends_with("_t") && (name[0] == 'T' || name[0] == 'U' || name.starts_with("_T")) &&
                                          type != "size_type" && !(type.size() > 3 && AllCaps(type)));
      } else if (k && (Hint(toks_[s.name].aux) & N_Concept)) {
        constrained = true;  // a nameless one
      }
    }
    bool type = (Res(Cur(), K_typename) || Res(Cur(), K_class));
    if (type) {
      uint32_t k = i_ + 1;
      if (toks_[k].kind == T_Ellipsis) k++;
      if (toks_[k].kind == T_Ident) k++;
      type = k >= close || toks_[k].kind == T_Comma || toks_[k].kind == T_Eq;
    }
    if (type || constrained) {
      TypeId concept_ = 0;
      if (type) Next();
      else concept_ = ParseTypeName();
      uint32_t flags = Eat(T_Ellipsis) ? F_Rest : 0;
      d = NewDecl(DeclKind::TypeParam, flags, Is(T_Ident) && i_ < close ? i_ : kNone, start);
      if (Is(T_Ident) && i_ < close) Next();
      if (concept_) {
        List l = One(concept_);
        D(d).bases = l;
      }
      AttachHeads(d, inner);
      if (i_ < close && Eat(T_Eq)) {
        D(d).flags |= F_Optional;
        TypeId t = ParseType();
        D(d).type = t;
      }
    } else {
      heads_.resize(inner);
      Specs s;
      Ctx c;
      c.scope = S_Local;
      ParseSpecs(s, SpecAt::Param, c, start, Span(), inner);
      if (i_ > at) {
        Dtor x = ScanDtor(i_, SpecAt::Param, c, s, true);
        if (x.name != kNone && x.name >= close) x = Dtor(), x.typeOnly = true;
        d = NewDecl(DeclKind::TypeParam, F_Const | (x.pack ? F_Rest : 0), x.name, start);
        x.baseConst = s.isConst;
        TypeId t = BuildDtor(s.type, x, d, start);
        D(d).type = t;
        if (i_ < close && Eat(T_Eq)) {
          D(d).flags |= F_Optional;
          uint32_t k = i_;
          SkipArg(close);
          uint32_t z = i_;
          i_ = k;
          Upto(z, [&] {
            ExprId e = Is(T_LBrace) ? ParseBraces() : ParseExpr(P_Assign);
            D(d).init = e;
          });
        }
      }
    }
    uint32_t k = std::min(i_, close);
    i_ = k;
    SkipArg(close);
    if (i_ > k) {  // not understood
      uint32_t z = i_;
      i_ = k;
      Error();
      Names(k, z);
      i_ = z;
    }
    if (d != kNone) {
      D(d).paramIndex = index;
      EndDecl(d);
    }
    if (index < 0xFFFF) index++;
    if (i_ < close) Next();  // the comma
  }
  i_ = close;
  Eat(T_Gt);
  parent_ = saved;
}

// ---------------------------------------------------------------- the words in front of a declarator
void Parser::ParseDecltype(Specs& s) {
  uint32_t start = Cur().pos, open = i_ + 1;
  Next();
  s.has = true;
  if (!Is(T_LParen)) return Error();
  uint32_t z = Behind(open);
  if (Res(T(1), K_auto)) {  // decltype(auto)
    i_ = z;
    return;
  }
  Scan n = ScanName(i_ + 1);
  TypeId t;
  if (n.end && n.end + 1 == z) {
    t = NewType(TypeKind::TypeOf, start);
    Next();
    TypeId a = ParseTypeName();
    Ty(t).a = a;
    i_ = z;
  } else {
    t = NewType(TypeKind::Other, start);
    bool isType = toks_[start == Cur().pos ? i_ : open].kind == T_LParen && ScanType(open + 1, true).certain && !Res(toks_[open - 1], K_decltype);
    Upto(z, [&] {
      Next();
      if (isType) ParseType();
      else ParseExpr(P_Comma);
      Eat(T_RParen);
    });
  }
  Ty(t).span = Between(start, PrevEnd());
  s.type = t;
  while (Is(T_ColonColon) && T(1).kind == T_Ident) {  // decltype(x)::type
    Next();
    TypeId q = NewType(TypeKind::Qualified, start);
    Ty(q).a = s.type, Ty(q).name = Cur().aux, Ty(q).nameSpan = SpanOf(Cur());
    AddRef(RefKind::Type, SpanOf(Cur()), q);
    Next();
    if (Is(T_Lt) && IsArgs(i_)) {
      List l = ParseArgList();
      Ty(q).args = l;
    }
    Ty(q).span = Between(start, PrevEnd());
    s.type = q;
  }
}

// X { or X : public Y {: a class that a macro in front of it announces.
bool Parser::ClassAhead(uint32_t i, const Ctx& c, bool macro) {
  if (c.scope == S_Local) return false;
  if (toks_[i + 1].kind == T_LBrace) return macro;
  if (toks_[i + 1].kind != T_Colon) return false;
  const Token& n = toks_[i + 2];
  if (n.kind == T_Keyword && (IsAccess(n.kw) || n.kw == K_virtual)) return macro || c.scope == S_Namespace;
  if (!macro || n.kind != T_Ident) return false;
  Scan s = ScanName(i + 2);
  return s.end && (toks_[s.end].kind == T_LBrace || toks_[s.end].kind == T_Comma);
}

// The identifier at i stands where a type is expected. Is it a macro that only decorates the declaration behind it?
// (That there is a type and a name behind it says so.)
bool Parser::NoiseAhead(uint32_t i, SpecAt at, const Ctx& c, int depth) {
  uint32_t k = SkipNoise(i + 1);
  const Token& n = toks_[k];
  if (n.kind == T_LBracket) return at == SpecAt::Decl && Caps(i) && BehindPair(k) && toks_[BehindPair(k)].kind == T_Keyword;
  if (n.kind == T_Keyword) {
    if (IsPrimKw(n.kw)) return true;
    switch (n.kw) {
      case K_struct: case K_class: case K_union: case K_enum: case K_typename: case K_auto: case K_decltype: return true;
      case K_const: case K_volatile: {
        do k++;
        while (Res(toks_[k], K_const) || Res(toks_[k], K_volatile));
        k = SkipNoise(k);
        if (toks_[k].kind == T_Keyword) return IsPrimKw(toks_[k].kw) || toks_[k].kw == K_struct || toks_[k].kw == K_typename || toks_[k].kw == K_auto;
        Scan y = ScanName(k);
        if (!y.end || IsNoise(k)) return false;
        const Token& m = toks_[SkipNoise(y.end)];
        return m.kind == T_Ident || m.kind == T_Star || m.kind == T_Amp || m.kind == T_AndAnd;
      }
      case K_static: case K_inline: case K_virtual: case K_extern: case K_constexpr: case K_friend: case K_typedef: case K_template:
      case K_using: case K_namespace: case K_public: case K_private: case K_protected: case K_explicit: case K_static_assert:
      case K_consteval: case K_constinit: case K___forceinline: case K___inline: case K_mutable: case K_thread_local: case K_export:
      case K__Static_assert: case K_concept:
        return at == SpecAt::Decl;
      case K_operator: {
        bool conv = false;
        ScanOperator(k, conv);
        return conv;
      }
    }
    return false;
  }
  if (at == SpecAt::Decl && (n.kind == T_RBrace || n.kind == T_End || n.kind == T_Tilde)) return true;
  if (n.kind != T_Ident && n.kind != T_ColonColon) return false;
  if (n.kw == K_final || n.kw == K_override) return false;
  if (at == SpecAt::Decl && (n.kw == K_STDMETHOD || n.kw == K_STDMETHOD_)) return true;
  Scan y = ScanName(k);
  if (!y.end) return false;
  const uint32_t skipped = SkipNoise(y.end);
  if (skipped != y.end && toks_[y.end].kind == T_Keyword) {  // MACRO type __cdecl name
    uint8_t q = toks_[skipped].kind;
    if (q == T_Ident || q == T_Star || q == T_LParen || Res(toks_[skipped], K_operator)) return true;
  }
  const Token& m = toks_[y.end];
  if (m.kind == T_LParen) {
    const Token& o = toks_[Behind(y.end)];
    uint32_t u = SkipNoise(y.end + 1);
    if (o.kind == T_LParen && (toks_[u].kind == T_Star || (toks_[u].kind == T_Ident && u + 2 == Behind(y.end)))) return true;  // MACRO type (*name)( / (name)(
  }
  if (m.kind == T_ColonColon) {
    const Token& o = toks_[y.end + 1];
    if (o.kind == T_Tilde) return true;
    if (Res(o, K_operator)) {
      bool conv = false;
      ScanOperator(y.end + 1, conv);
      return conv;
    }
    return false;  // X A::*p
  }
  bool more = m.kind == T_Star || m.kind == T_Amp || m.kind == T_AndAnd || Res(m, K_const) || Res(m, K_operator);
  if (y.dotted) {
    if (m.kind == T_LParen) {
      uint32_t q = y.name;  // X A::A( or X A<T>::A(
      if (q < 2 || toks_[q - 1].kind != T_ColonColon) return false;
      q -= 2;
      if (toks_[q].kind == T_Gt)
        while (q > k && !(toks_[q].kind == T_Lt && (toks_[q].flags & TF_Generic) && toks_[q].aux == y.name - 2)) q--;
      if (toks_[q].kind == T_Lt) q--;
      return toks_[q].kind == T_Ident && toks_[q].aux == toks_[y.name].aux;
    }
    return more || m.kind == T_Ident;
  }
  if (y.generic) return more || m.kind == T_Ident;
  if (at == SpecAt::Decl && depth < 6 && Caps(k)) {  // the next word is one, too?
    if (m.kind == T_LParen) {
      const Token& o = toks_[Behind(y.end)];
      if ((o.kind == T_Ident || o.kind == T_Keyword || o.kind == T_RBrace || o.kind == T_End) && NoiseAhead(Behind(y.end) - 1, at, c, depth + 1)) return true;
      if (o.kind == T_Semi && Caps(i) && (n.flags & TF_NewLine) && !IsParams(y.end, false)) return true;  // X_END, then ASSERT(a == b);
    } else if (NoiseAhead(k, at, c, depth + 1)) {
      return true;
    }
  }
  if (m.kind == T_Ident) {
    if (IsNoise(y.end)) {
      uint32_t z = SkipNoise(y.end);
      return toks_[z].kind == T_Ident || toks_[z].kind == T_Star;
    }
    if (m.kw == K_override || m.kw == K_final) return false;
    if (at != SpecAt::Type && !Caps(k) && TrailingAt(y.end)) return false;  // Foo x GUARDED_BY(m);
    return true;
  }
  if (m.kind == T_LParen && at == SpecAt::Decl) return c.scope == S_Class && toks_[y.name].aux == c.name;
  if (m.kind == T_Colon) return ClassAhead(k, c, true) && toks_[y.end + 1].kind == T_Keyword;
  return more;
}

bool Parser::Convention(uint32_t open) const {
  uint32_t u = SkipNoise(open + 1), z = BehindPair(open);
  if (!z || toks_[z].kind != T_LParen || toks_[u].kind != T_Ident || (toks_[u + 1].kind != T_Star && toks_[u + 1].kind != T_Caret)) return false;
  if (toks_[u + 2].kind == T_RParen) return true;
  const uint8_t n = toks_[u + 3].kind;
  if (toks_[u + 2].kind == T_LParen && n == T_Star) return true;
  return toks_[u + 2].kind == T_Ident && (n == T_RParen || n == T_LBracket || n == T_LParen);
}

TypeId Parser::NameType(uint32_t tok) {
  TypeId t = NewType(TypeKind::Name, toks_[tok].pos);
  Ty(t).name = toks_[tok].aux, Ty(t).nameSpan = Ty(t).span = SpanOf(toks_[tok]);
  return t;
}

// Reads specifiers, attributes, macros and the type. False: the whole declaration has been dealt with.
bool Parser::ParseSpecs(Specs& s, SpecAt at, Ctx& c, uint32_t start, Span doc, size_t heads) {
  uint32_t prims = 0;  // unsigned long long
  auto type = [&](TypeId t) { s.type = t, s.has = true; };
  for (;;) {
    const Token &t = Cur(), &n = T(1);
    if (AtEnd()) return true;
    if (s.macro && !s.has && (t.flags & (TF_NewLine | TF_Doc)) == (TF_NewLine | TF_Doc) && at == SpecAt::Decl && c.scope != S_Local && !s.isStatic &&
        !s.isExtern && !s.isTypedef && !s.isConst && !s.isVirtual && heads_.size() == heads) {
      s.restart = true;  // BEGIN_SOMETHING, and then a declaration with a comment of its own
      return true;
    }
    if (s.macro && !s.has && at == SpecAt::Decl && c.scope != S_Local && (t.flags & TF_NewLine) && heads_.size() == heads &&
        (WrapsDecl(i_) || (c.scope == S_Namespace && t.kind == T_Ident && !t.kw && Caps(i_) && (ClosesNamespace(Text(i_)) || !OpensNamespace(Text(i_)).empty())))) {
      s.restart = true;
      return true;
    }
    if (t.kind == T_Keyword) {
      if (s.macro && !s.has && at == SpecAt::Decl) {  // behind a macro something begins that is not read here
        switch (t.kw) {
          case K_extern:
            if (!Res(n, K_template) && (n.kind != T_String || (T(2).kind != T_LBrace && !Res(T(2), K_template)))) break;
            return true;
          case K_inline:
            if (!Res(n, K_namespace)) break;
            return true;
          case K_template: case K_using: case K_namespace: case K_public: case K_private: case K_protected: case K_concept: case K_static_assert:
          case K_export: case K__Static_assert:
            return true;
        }
      }
      switch (t.kw) {
        case K_typedef: s.isTypedef = true, Next(); continue;
        case K_friend: s.isFriend = true, Next(); continue;
        case K_extern:
          s.isExtern = true, Next();
          Eat(T_String);
          continue;
        case K_static: s.isStatic = true, Next(); continue;
        case K_constexpr: case K_consteval: s.isConstexpr = true, Next(); continue;
        case K_virtual: s.isVirtual = true, Next(); continue;
        case K_const: case K___const: s.isConst = true, Next(); continue;
        case K_inline: case K___inline: case K___inline__: case K___forceinline: case K_mutable: case K_register: case K_volatile:
        case K___volatile__: case K_thread_local: case K__Thread_local: case K___thread: case K__Noreturn: case K_constinit:
          Next();
          continue;
        case K_explicit:
          s.isExplicit = true;
          Next();
          if (Is(T_LParen)) ParseMacroArgs();
          continue;
        case K_typename: {
          if (s.has) return true;
          Next();
          if (Res(Cur(), K_decltype)) continue;
          TypeId x = ParseTypeName();
          type(x);
          continue;
        }
        case K_struct: case K_class: case K_union:
          if (s.has) return true;
          if (!ParseClass(s, at, c, start, doc, heads, false)) return false;
          continue;
        case K_enum:
          if (s.has) return true;
          ParseEnum(s, at, c, start, doc);
          continue;
        case K_auto:
          if (s.has && !prims && !(at == SpecAt::Decl && s.type && s.def == kNone)) return true;
          s.has = true, s.type = 0, Next();  // (behind a type: Concept<T> auto x)
          continue;
        case K_decltype: case K_typeof: case K___typeof__:
          if (s.has) return true;
          ParseDecltype(s);
          continue;
        case K__Atomic:
          if (n.kind == T_LParen && !s.has) {
            uint32_t z = Behind(i_ + 1);
            Next(), Next();
            type(ParseType());
            i_ = std::max(i_, z);
            continue;
          }
          Next();
          continue;
      }
      if (IsPrimKw(t.kw)) {
        if (s.has && !prims) return true;
        if (!prims++) {
          TypeId x = NewType(TypeKind::Prim, t.pos);
          Ty(x).name = KwAtom(t.kw);
          Ty(x).span = SpanOf(t);
          type(x);
        } else {
          Type& x = Ty(s.type);
          string name = u_.atoms[x.name] + " " + KwText(t.kw);
          x.span.len = t.end() - x.span.pos;
          if (prims < 8) x.name = in_.Str(name);
        }
        Next();
        continue;
      }
      uint32_t k = i_;
      ParseAttributes();
      if (i_ == k) return true;
      continue;
    }
    if (t.kind == T_LBracket) {
      uint32_t k = i_;
      ParseAttributes();
      if (i_ > k) continue;
      if (s.has || at == SpecAt::Type || c.scope == S_Local || (n.kind != T_Ident && n.kind != T_Keyword) || !BehindPair(i_)) return true;
      Names(i_, Behind(i_));  // [in, out] of an interface definition
      i_ = Behind(i_);
      s.macro = true;
      continue;
    }
    if (t.kind != T_Ident && t.kind != T_ColonColon) return true;
    if (s.has) return true;
    if (t.kind == T_ColonColon || n.kind == T_ColonColon || (n.kind == T_Lt && IsArgs(i_ + 1))) {
      Scan q = ScanName(i_);
      if (!q.end) return true;
      const Token& a = toks_[q.end];
      if (a.kind == T_ColonColon && toks_[q.end + 1].kind != T_Star) return true;  // A::~A, A::operator x
      if (a.kind == T_LParen && at == SpecAt::Decl && q.dotted && q.name > i_ + 1) {
        const uint32_t z = Behind(q.end);
        const Token& b = toks_[z];
        uint32_t u = SkipNoise(q.end + 1);
        bool ptr = toks_[u].kind == T_Star || toks_[u].kind == T_Amp;
        if (!ptr && b.kind != T_LParen) return true;  // A::A(...), or a function whose type is missing
      }
      type(ParseTypeName());
      continue;
    }

    // a plain name
    switch (t.kw) {
      case K_STDMETHOD: case K_STDMETHOD_: case K_STDMETHODV: case K_STDMETHODV_: {
        if (n.kind != T_LParen || at != SpecAt::Decl) break;
        uint32_t z = Behind(i_ + 1);
        if (z < i_ + 4 || toks_[z - 2].kind != T_Ident) break;
        if (bodies_) NameAt(i_);
        s.method = z - 2;
        Next(), Next();
        if (toks_[z - 3].kind == T_Comma) type(ParseType());
        s.has = s.isVirtual = true;
        i_ = z;
        return true;
      }
      case K_DECLARE_INTERFACE: case K_DECLARE_INTERFACE_: case K_DECLARE_INTERFACE_IID: case K_DECLARE_INTERFACE_IID_:
        if (n.kind != T_LParen || at != SpecAt::Decl || T(2).kind != T_Ident) break;
        if (!ParseClass(s, at, c, start, doc, heads, true)) return false;
        continue;
      case K_interface: case K___interface:
        if (n.kind != T_Ident) break;
        if (T(2).kind != T_LBrace && T(2).kind != T_Colon && T(2).kind != T_Semi && T(2).kind != T_LParen && T(2).kind != T_Ident) break;
        if (!ParseClass(s, at, c, start, doc, heads, false)) return false;
        continue;
    }
    if (IsNoise(i_)) {
      ParseAttributes();
      s.macro = true;
      continue;
    }
    if (n.kind == T_LParen) {
      uint32_t z = Behind(i_ + 1);
      const Token& a = toks_[z];
      auto macro = [&] {
        if (bodies_) NameAt(i_);
        Next();
        ParseMacroArgs();
        s.macro = true;
      };
      if (at != SpecAt::Decl) {
        if ((Caps(i_) || Text(i_).starts_with("__")) && (a.kind == T_Ident || (a.kind == T_Keyword && (!Res(a, K_const) || Text(i_)[0] == '_')))) {
          macro();
          continue;
        }
        type(ParseTypeName());
        continue;
      }
      if (c.scope == S_Class && t.aux == c.name && !(a.kind == T_LParen && T(2).kind == T_Ident && i_ + 4 == z)) return true;  // a constructor
      if (Text(i_).ends_with("_") && Caps(i_) && a.kind == T_Ident && toks_[z + 1].kind == T_LParen) {  // STDMETHODIMP_(ULONG) AddRef()
        Scan x = ScanType(i_ + 2, true);
        if (x.end && x.end + 1 == z) {
          if (bodies_) NameAt(i_);
          Next(), Next();
          type(ParseType());
          i_ = z;
          continue;
        }
      }
      uint32_t u = SkipNoise(i_ + 2);
      uint8_t in = toks_[u].kind;
      if ((a.kind != T_Ident && a.kind != T_Keyword && (in == T_Star || in == T_Amp || in == T_AndAnd || in == T_Caret)) ||
          Convention(i_ + 1) ||
          (in == T_Ident && toks_[u + 1].kind == T_ColonColon && toks_[u + 2].kind == T_Star)) {  // T (*name)...
        type(ParseTypeName());
        continue;
      }
      switch (a.kind) {
        case T_LParen:
          if (in == T_Ident && u + 2 == z) {  // T (name)(...)
            type(ParseTypeName());
            continue;
          }
          if (toks_[z - 2].kind == T_Ident && toks_[z - 1].kind == T_RParen && c.scope != S_Local) {  // DEFINE_FN(void, name)(int a)
            if (bodies_) NameAt(i_);
            s.method = z - 2;
            Names(i_ + 2, z - 2);
            s.has = true;
            i_ = z;
            return true;
          }
          break;
        case T_Ident: case T_Tilde: case T_ColonColon: case T_RBrace: case T_LBracket: case T_End:
          if (a.kind == T_Ident && (a.kw == K_override || a.kw == K_final || (!(a.flags & TF_NewLine) && !Caps(i_) && TrailingAt(z)))) return true;
          macro();
          continue;
        case T_Keyword:
          if (a.kw == K_const && Caps(i_) && (a.flags & TF_NewLine)) {
            macro();
            continue;
          }
          if (a.kw == K_const || a.kw == K_noexcept || a.kw == K_try || a.kw == K_volatile || a.kw == K_throw || a.kw == K_requires) return true;
          macro();
          continue;
        case T_Arrow: {  // a deduction guide
          if (c.scope == S_Local) return true;
          uint32_t k = z;
          while (k < limit_ && toks_[k].kind != T_Semi && toks_[k].kind != T_LBrace && toks_[k].kind != T_RBrace) k++;
          if (toks_[k].kind == T_LBrace) return true;
          Names(i_, k);
          i_ = k;
          Eat(T_Semi);
          return false;
        }
        case T_LBrace: case T_Colon:
          if (!Caps(i_)) return true;
          if (a.kind == T_Colon && c.scope != S_Local && T(2).kind == T_Ident) {  // BEGIN_INTERFACE(X, "...") : Base {
            Scan b = ScanName(z + 1);
            if ((toks_[z + 1].kind == T_Keyword && IsAccess(toks_[z + 1].kw)) || (b.end && toks_[b.end].kind == T_LBrace)) {
              if (!ParseClass(s, at, c, start, doc, heads, true)) return false;
              continue;
            }
          }
          MacroFunction(c, start, doc);
          return false;
        case T_Eq: return true;
      }
      if (s.macro && a.kind == T_Semi && !Caps(i_) && IsParams(i_ + 1, false)) return true;
      if (a.kind == T_Semi && lexed_.c && !Caps(i_) && IsParams(i_ + 1, false) && T(2).kind != T_RParen && ScanType(i_ + 2, true).certain) return true;
      MacroDecl(c, start, doc);
      return false;
    }
    if (at == SpecAt::Decl) {
      if (ClassAhead(i_, c, s.macro)) {
        if (!ParseClass(s, at, c, start, doc, heads, true)) return false;
        continue;
      }
      if (n.kind == T_LBrace && c.scope == S_Namespace && Caps(i_)) {  // EXTERN_C_BLOCK {
        if (bodies_) NameAt(i_);
        Next(), Next();
        ParseItems(c, false);
        Expect(T_RBrace);
        return false;
      }
    }
    if (at == SpecAt::Decl && Text(i_).starts_with("ENUM") && Caps(i_) && n.kind == T_Ident && (T(2).kind == T_LBrace || T(2).kind == T_Colon)) {
      if (bodies_) NameAt(i_);
      ParseEnum(s, at, c, start, doc);
      continue;
    }
    if (NoiseAhead(i_, at, c)) {
      if (bodies_) NameAt(i_);
      Next();
      s.macro = true;
      continue;
    }
    type(ParseTypeName());
  }
}

// The SDK's name for a union or struct that has none.
bool Parser::IsDummyName(uint32_t i) const {
  if (toks_[i].kind != T_Ident || toks_[i + 1].kind != T_Semi) return false;
  const std::string_view t = Text(i);
  return t.starts_with("DUMMYUNIONNAME") || t.starts_with("DUMMYSTRUCTNAME");
}

// NAME(args);
void Parser::MacroDecl(Ctx& c, uint32_t start, Span doc) {
  uint8_t kw = Cur().kw;
  const uint32_t name = i_;
  if (bodies_) NameAt(i_);
  std::string_view word = Text(i_);
  const bool guid = kw == K_DEFINE_GUID || kw == K_DEFINE_PROPERTYKEY ||  // DEFINE_KNOWN_FOLDER(X, 0x1234, ...
                    (T(3).kind == T_Comma && (word.starts_with("DEFINE_") || word.starts_with("EXTERN_")) &&
                     (T(4).kind == T_Number || word.ends_with("GUID") || word.ends_with("KEY")));
  if ((kw == K_DECLARE_HANDLE || guid) && T(2).kind == T_Ident) {
    Specs s;
    DeclKind k = kw == K_DECLARE_HANDLE ? DeclKind::TypeAlias : region_ ? DeclKind::Local : DeclKind::Variable;
    DeclId d = NewDecl(k, FlagsFor(c, s) | (kw == K_DECLARE_HANDLE ? 0 : F_NoBody), i_ + 2, start);
    D(d).doc = doc;
    if (region_) AddLocal(d, false);
    uint32_t z = Behind(i_ + 1);
    Names(i_ + 3, z);
    i_ = z;
    Eat(T_Semi);
    EndDecl(d);
    return;
  }
  // __DEFINE_CPP_OVERLOAD_STANDARD_FUNC_0_1(char*, __RETURN_POLICY_DST, _ACRTIMP, strcpy, ...
  if (word.starts_with("__DEFINE_CPP_OVERLOAD_STANDARD_") && !region_) {
    const uint32_t z = Behind(i_ + 1);
    uint32_t k = i_ + 2;
    int commas = 0;
    for (; k < z && commas < 3; k++) commas += toks_[k].kind == T_Comma;
    if (k + 1 < z && toks_[k].kind == T_Ident && toks_[k + 1].kind == T_Comma) {
      Specs s;
      DeclId d = NewDecl(DeclKind::Function, FlagsFor(c, s) | F_NoBody, k, start);
      D(d).doc = doc;
      Names(i_ + 2, k);
      Names(k + 1, z);
      i_ = z;
      Eat(T_Semi);
      EndDecl(d);
      return;
    }
  }
  Next();
  ParseMacroArgs();
  if (Eat(T_Semi) || Is(T_RBrace) || AtEnd() || ((Cur().flags & TF_NewLine) && Caps(name))) return;
  Recover();
}

// TEST(Suite, Name) { ... }: a function named by an argument
void Parser::MacroFunction(Ctx& c, uint32_t start, Span doc) {
  uint32_t open = i_ + 1, z = Behind(open), name = kNone, first = kNone;
  if (bodies_) NameAt(i_);
  for (uint32_t k = open + 1; k + 1 <= z && k < open + 24; k++) {
    uint8_t b = toks_[k - 1].kind, a = toks_[k].kind == T_Ident ? toks_[k + 1].kind : (uint8_t)T_End;
    if ((b == T_LParen || b == T_Comma) && (a == T_Comma || a == T_RParen) && k + 1 < z) {
      if (first == kNone) first = k;
      name = k;
    }
  }
  if (!Text(i_).starts_with("TEST") && !Text(i_).ends_with("TEST") && !Text(i_).starts_with("BENCH")) name = first;
  if (name == kNone) name = i_;
  Specs s;
  DeclId d;
  if (name == i_) d = NewDecl(DeclKind::Function, FlagsFor(c, s) | F_Implicit, toks_[name].aux, Span(), start);
  else d = NewDecl(DeclKind::Function, FlagsFor(c, s), name, start);
  D(d).doc = doc;
  Names(open, std::min(name == i_ ? z : name, z));
  if (name != i_) Names(name + 1, z);
  i_ = z;
  DeclId f = (DeclId)u_.decls.size();
  FunctionRest(d, f);
}

// ---------------------------------------------------------------- classes
bool Parser::ParseClass(Specs& s, SpecAt at, Ctx& c, uint32_t start, Span doc, size_t heads, bool macro) {
  uint8_t kw = Cur().kw;
  const uint32_t head = i_;
  DeclKind kind = kw == K_class ? DeclKind::Class : kw == K_interface || kw == K___interface || (macro && kw) ? DeclKind::Interface : DeclKind::Struct;
  Scan n;
  uint32_t name = kNone;
  size_t bases = scratch_.size();
  bool named = false;
  if (macro && Is(T_Ident) && T(1).kind == T_LParen) {  // DECLARE_INTERFACE_(IFoo, IUnknown)
    uint32_t z = Behind(i_ + 1);
    if (bodies_) NameAt(i_);
    name = i_ + 2;
    n.name = name, n.end = name + 1;
    i_ = name + 1;
    if (Eat(T_Comma) && Is(T_Ident) && toks_[z].kind == T_LBrace) {
      TypeId b = ParseTypeName();
      if (b) scratch_.push_back(b);
    }
    Names(i_, z);
    i_ = z;
    named = true;
    if (!Is(T_LBrace) && !Is(T_Colon)) {  // a forward declaration of some kind
      scratch_.resize(bases);
      s.has = true;
      return true;
    }
  } else {
    if (!macro) Next();
    for (;;) {
      ParseAttributes();
      if (!Is(T_Ident) && !Is(T_ColonColon)) break;
      n = ScanName(i_);
      if (!n.end) break;
      const Token& m = toks_[n.end];
      bool plain = !n.dotted && !n.generic;
      const Token& o = toks_[m.kind == T_LParen ? Behind(n.end) : n.end];
      if (plain && m.kind == T_LParen && ((o.kind == T_Ident && Caps(i_)) || o.kind == T_LBrace || (o.kind == T_Semi && at == SpecAt::Decl && c.scope != S_Local))) {  // class EXPORT(x) Foo
        if (bodies_) NameAt(i_);
        Next();
        ParseMacroArgs();
        continue;
      }
      if (plain && m.kind == T_Ident && m.kw != K_final && m.kw != K_sealed && m.kw != K_abstract) {  // a macro and the name?
        uint32_t k = SkipNoise(n.end);
        Scan y = ScanName(k);
        const Token& w = toks_[y.end];
        bool def = y.end && (w.kind == T_LBrace || (w.kind == T_Colon && toks_[y.end + 1].kind != T_Number) || w.kw == K_final ||
                             w.kw == K_sealed || w.kw == K_abstract);
        if (def && w.kind == T_LBrace && !s.isTypedef && region_ && kw != K_class && !Caps(i_)) def = false;  // struct a b{1};
        if (def || (y.end && w.kind == T_Semi && kw == K_class && Caps(i_)) || (y.end && w.kind == T_Ident && Caps(i_))) {
          if (bodies_) NameAt(i_);
          Next();
          continue;
        }
      }
      name = i_;
      break;
    }
  }
  const uint32_t after = named ? i_ : name == kNone ? i_ : n.end;
  const Token& m = toks_[after];
  bool finalWord = m.kind == T_Ident && (m.kw == K_final || m.kw == K_sealed || m.kw == K_abstract) &&
                   (toks_[after + 1].kind == T_LBrace || toks_[after + 1].kind == T_Colon || toks_[after + 1].kind == T_Ident);
  if (m.kind == T_Ident && name != kNone && at == SpecAt::Decl && toks_[after + 1].kind == T_Colon && toks_[after + 2].kind == T_Keyword &&
      IsAccess(toks_[after + 2].kw))
    finalWord = true;  // class X WrlFinal : public Base
  bool defines = m.kind == T_LBrace || finalWord || (m.kind == T_Colon && name != kNone && toks_[after + 1].kind != T_Number && at == SpecAt::Decl);
  bool forward = m.kind == T_Semi && at == SpecAt::Decl && name != kNone && !s.isFriend && !s.isTypedef && !s.isExtern;
  if (!defines && !forward) {
    if (name == kNone) {
      if (i_ < head + 2 || !Is(T_Semi)) Error();  // (struct NAME(x); is fine)
      s.has = true;
      if (i_ == head) Next();
      return true;
    }
    s.type = ParseTypeName(), s.has = true;
    return true;
  }

  uint32_t nameTok = name == kNone ? kNone : n.name;
  if (nameTok == kNone) {
    uint32_t z = BehindPair(after);
    uint32_t k = z ? SkipNoise(z) : 0;
    const bool dummy = z && toks_[k].kind == T_Ident && Caps(k) && toks_[k + 1].kind == T_LParen && toks_[Behind(k + 1)].kind == T_Semi;
    if (dummy) k = Behind(k + 1);  // union { } DUMMYUNIONNAMEN(1);
    if (z && IsDummyName(k)) k++;
    if (z && s.isTypedef && toks_[k].kind == T_Ident && (toks_[k + 1].kind == T_Semi || toks_[k + 1].kind == T_Comma)) nameTok = s.alias = k;
    else if (z && toks_[k].kind != T_Semi && toks_[k].kind != T_RBrace && toks_[k].kind != T_End &&
             !(toks_[k].kind == T_Keyword && (toks_[k].flags & TF_NewLine)))
      kind = DeclKind::Object;
    else if (at != SpecAt::Decl) kind = DeclKind::Object;
  }
  DeclId saved = parent_;
  uint32_t last = kNone;  // the "::" in front of the name
  if (name != kNone && n.dotted && nameTok > name + 1) {
    last = nameTok - 1;
    if (!region_) parent_ = Implied(parent_, name, last);
  }
  uint32_t flags = FlagsFor(c, s) & ~(uint32_t)(F_Static | F_Const);
  DeclId d = NewDecl(kind, flags | (forward ? F_NoBody : 0), nameTok, start);
  parent_ = saved;
  D(d).doc = doc;
  if (region_) {
    AddLocal(d, false);
  }
  AttachHeads(d, heads);
  if (name != kNone && !named) {
    if (last != kNone) ParseTypeName(last);
    i_ = nameTok + 1;
    if (Is(T_Lt) && n.generic) {  // a specialization: its type is the name with the arguments
      TypeId t = NameType(nameTok);
      List l = ParseArgList();
      Ty(t).args = l;
      Ty(t).span = Between(toks_[nameTok].pos, PrevEnd());
      D(d).type = t;
    }
    i_ = n.end;
  }
  while (Is(T_Ident) && !Is(T_LBrace) && !AtEnd()) {
    if (IsKw(K_final) || IsKw(K_sealed)) D(d).flags |= F_Sealed;
    else if (IsKw(K_abstract)) D(d).flags |= F_Abstract;
    else if (bodies_) NameAt(i_);
    Next();
  }
  if (Is(T_Colon)) ParseBases(d);
  else {
    List l = Take(bases);
    D(d).bases = l;
  }
  if (Is(T_LBrace)) ClassBody(d, nameTok == kNone ? 0 : toks_[nameTok].aux, kw, c);
  else if (!forward) Error();
  EndDecl(d);
  s.def = d, s.has = true;
  if (nameTok == kNone && kind != DeclKind::Object && IsDummyName(i_)) {
    if (bodies_) NameAt(i_);
    Next();
  }
  if (nameTok == kNone && Is(T_Ident) && T(1).kind == T_LParen && Caps(i_) && toks_[Behind(i_ + 1)].kind == T_Semi) {
    if (bodies_) NameAt(i_);
    Next();
    ParseMacroArgs();
  }
  if (kind == DeclKind::Object) {
    TypeId t = NewType(TypeKind::Object, start);
    Ty(t).decl = d, Ty(t).span = D(d).span;
    s.type = t;
  } else if (nameTok != kNone) {
    s.type = NameType(nameTok);
  }
  return true;
}

void Parser::ParseBases(DeclId d) {
  Next();
  size_t base = scratch_.size();
  while (!AtEnd() && !Is(T_LBrace) && !Is(T_Semi) && !Is(T_RBrace)) {
    uint32_t at = i_;
    ParseAttributes();
    while (Is(T_Keyword) && (IsAccess(Cur().kw) || IsKw(K_virtual) || IsKw(K_typename))) Next();
    ParseAttributes();
    if (Is(T_Ident) && T(1).kind == T_Ident) {  // a macro for the access
      if (bodies_) NameAt(i_);
      Next();
    }
    TypeId t = 0;
    if (Is(T_Ident) || Is(T_ColonColon)) t = ParseTypeName();
    else if (Res(Cur(), K_decltype)) t = ParseType(false);
    if (t) scratch_.push_back(t);
    if (Is(T_LParen)) ParseMacroArgs();
    Eat(T_Ellipsis);
    if (Eat(T_Comma)) continue;
    if (Is(T_LBrace)) break;
    if (!Is(T_Ident) || i_ == at) SkipOne();
  }
  List l = Take(base);
  D(d).bases = l;
}

void Parser::ClassBody(DeclId d, Atom name, uint8_t kw, Ctx& outer) {
  Span body{Cur().pos, 0};
  Next();
  Ctx c;
  c.scope = S_Class, c.decl = d, c.name = name, c.hidden = outer.hidden;
  c.access = kw == K_class ? F_Private : 0;
  DeclId saved = parent_;
  parent_ = d;
  ParseItems(c, false);
  parent_ = saved;
  Expect(T_RBrace);
  body.len = PrevEnd() - body.pos;
  D(d).body = body;
}

void Parser::ParseEnum(Specs& s, SpecAt at, Ctx& c, uint32_t start, Span doc) {
  Next();
  uint32_t flags = FlagsFor(c, s) & ~(uint32_t)(F_Static | F_Const);
  if (Res(Cur(), K_class) || Res(Cur(), K_struct)) flags |= F_Sealed, Next();
  for (;;) {
    ParseAttributes();
    if (Is(T_Ident) && T(1).kind == T_LParen && Caps(i_) && toks_[Behind(i_ + 1)].kind == T_Ident) {  // enum DEPRECATED("...") X
      if (bodies_) NameAt(i_);
      Next();
      ParseMacroArgs();
      continue;
    }
    if (!Is(T_Ident) || T(1).kind != T_Ident || (T(2).kind != T_LBrace && T(2).kind != T_Colon)) break;
    if (bodies_) NameAt(i_);  // enum EXPORT X {
    Next();
  }
  Scan n;
  if (Is(T_Ident) || Is(T_ColonColon)) n = ScanName(i_);
  const uint32_t name = i_, after = n.end ? n.end : i_;
  const Token& m = toks_[after];
  bool typed = false;
  if (m.kind == T_Colon && at == SpecAt::Decl) {
    Scan u = ScanType(after + 1);
    typed = u.end && (toks_[u.end].kind == T_LBrace || toks_[u.end].kind == T_Semi || (s.isTypedef && toks_[u.end].kind == T_Ident));
  }
  bool defines = m.kind == T_LBrace || typed;
  bool forward = m.kind == T_Semi && at == SpecAt::Decl && n.end && !s.isTypedef && !s.isFriend && !s.isExtern;
  s.has = true;
  if (!defines && !forward) {
    if (!n.end) return Error();
    s.type = ParseTypeName();
    return;
  }
  uint32_t nameTok = n.end ? n.name : kNone;
  if (nameTok == kNone && s.isTypedef && m.kind == T_LBrace) {
    uint32_t z = BehindPair(after), k = z ? SkipNoise(z) : 0;
    if (z && toks_[k].kind == T_Ident && (toks_[k + 1].kind == T_Semi || toks_[k + 1].kind == T_Comma)) nameTok = s.alias = k;
  }
  DeclId saved = parent_;
  if (n.dotted && nameTok > name + 1 && !region_) parent_ = Implied(parent_, name, nameTok - 1);
  DeclId d = NewDecl(DeclKind::Enum, flags | (forward ? F_NoBody : 0), nameTok, start);
  parent_ = saved;
  D(d).doc = doc;
  if (region_) AddLocal(d, false);
  if (n.dotted) ParseTypeName(nameTok - 1);
  i_ = after;
  if (typed) {
    Next();
    TypeId t = ParseType(false);
    D(d).type = t;
  }
  if (Is(T_LBrace)) EnumBody(d);
  else D(d).flags |= F_NoBody;
  EndDecl(d);
  s.def = d;
  if (nameTok != kNone) s.type = NameType(nameTok);
}

void Parser::EnumBody(DeclId en) {
  Span body{Cur().pos, 0};
  Next();
  DeclId saved = parent_;
  parent_ = en;
  while (!AtEnd() && !Is(T_RBrace)) {
    if (Cancelled()) break;
    uint32_t at = i_, start = Cur().pos;
    Span doc = DocAt(i_);
    ParseAttributes();
    if (Is(T_Ident) && T(1).kind == T_LParen && toks_[Behind(i_ + 1)].kind != T_Eq) {  // X(...): a macro that makes members
      if (bodies_) NameAt(i_);
      Next();
      ParseMacroArgs();
      Eat(T_Comma);
      continue;
    }
    if (!Is(T_Ident)) {
      if (i_ > at || Eat(T_Comma)) continue;
      if (Is(T_Semi)) break;
      SkipOne();
      continue;
    }
    DeclId d = NewDecl(DeclKind::EnumMember, 0, i_, start);
    D(d).doc = doc;
    if (region_) D(d).flags |= F_Local, AddLocal(d, false);
    Next();
    ParseAttributes();
    if (Is(T_Ident) && Caps(i_) && T(1).kind == T_LParen && (toks_[Behind(i_ + 1)].kind == T_Eq || toks_[Behind(i_ + 1)].kind == T_Comma)) {
      if (bodies_) NameAt(i_);
      Next();
      ParseMacroArgs();
    } else if (Is(T_Ident) && !(Cur().flags & TF_NewLine) && (T(1).kind == T_Eq || T(1).kind == T_Comma)) {  // X DEPRECATED = 1,
      if (bodies_) NameAt(i_);
      Next();
    }
    if (Eat(T_Eq)) InitDecl(d);
    EndDecl(d);
    if (!Eat(T_Comma) && !Is(T_RBrace)) {
      if (Is(T_Semi)) break;
      if (!Is(T_Ident)) SkipOne();
      else if (T(1).kind != T_LParen && !(Cur().flags & TF_NewLine)) Error();
    }
    TrailDoc(d);
  }
  parent_ = saved;
  Expect(T_RBrace);
  body.len = PrevEnd() - body.pos;
  D(en).body = body;
}

// ---------------------------------------------------------------- declarators
uint32_t Parser::ScanOperator(uint32_t i, bool& conversion) {
  uint32_t k = i + 1;
  const Token &t = toks_[k], &n = toks_[k + 1];
  conversion = false;
  switch (t.kind) {
    case T_LParen: return n.kind == T_RParen ? k + 2 : k;
    case T_LBracket: return n.kind == T_RBracket ? k + 2 : k;
    case T_String: return n.kind == T_Ident ? k + 2 : k + 1;
    case T_Gt: return (n.kind == T_Gt || n.kind == T_Ge) && Adjacent(k) ? k + 2 : k + 1;
    case T_Comma: case T_Arrow: case T_ArrowStar: case T_Eq: case T_OpAssign: case T_Bang: case T_Tilde: case T_PlusPlus:
    case T_MinusMinus:
      return k + 1;
    case T_Keyword:
      if (t.kw == K_new || t.kw == K_delete) return n.kind == T_LBracket && toks_[k + 2].kind == T_RBracket ? k + 3 : k + 1;
      if (t.kw == K_co_await) return k + 1;
      break;
    default:
      if (t.kind >= T_Lt) return k + 1;
  }
  conversion = true;
  Scan s = ScanType(k);
  return s.end ? s.end : k;
}

bool Parser::TrailingAt(uint32_t i) const {
  if (toks_[i].kind != T_Ident || (!Caps(i) && !IsNoise(i))) return false;
  uint32_t k = i + 1;
  if (toks_[k].kind == T_LParen) k = Behind(k);
  const Token& n = toks_[k];
  if (n.kind == T_Semi || n.kind == T_Eq || n.kind == T_LBrace || n.kind == T_Comma || n.kind == T_Colon || n.kind == T_RParen) return true;
  return n.kind == T_Ident && !(n.flags & TF_NewLine) && (Caps(k) || n.kw == K_override || n.kw == K_final);
}

bool Parser::Trailing() {
  if (!TrailingAt(i_)) return false;
  if (bodies_) NameAt(i_);
  Next();
  if (Is(T_LParen)) ParseMacroArgs();
  return true;
}

// Looks a declarator over: where its name is and whether it is a function.
Parser::Dtor Parser::ScanDtor(uint32_t i, SpecAt at, const Ctx& c, const Specs& s, bool isParam) {
  Dtor d;
  d.typeOnly = s.isTypedef || isParam;
  uint32_t k = i;
  int nest = 0;
  bool ptr = false;
  for (int guard = 0;; guard++) {
    if (guard > 64) return d;
    k = SkipNoise(k);
    const Token& t = toks_[k];
    if (t.kind == T_Star || t.kind == T_Caret || ((t.kind == T_Amp || t.kind == T_AndAnd) && !t.kw)) {
      ptr = true, k++;
      continue;
    }
    if (t.kind == T_Ellipsis) {
      d.pack = true, k++;
      continue;
    }
    if (t.kind == T_Keyword) {
      if (t.kw == K_const || t.kw == K_volatile || t.kw == K___const) {
        k++;
        continue;
      }
      if (t.kw != K_operator) return d;
      bool conv;
      d.first = d.name = k;
      d.after = ScanOperator(k, conv);
      d.kind = conv ? 3 : 2;
      break;
    }
    if (t.kind == T_LParen) {
      if (!BehindPair(k)) return d;
      uint32_t u = SkipNoise(k + 1);
      const Token &a = toks_[u], &b = toks_[u + 1];
      bool in = a.kind == T_Star || a.kind == T_Amp || a.kind == T_AndAnd || a.kind == T_Caret || a.kind == T_LParen || Res(a, K_operator);
      if (a.kind == T_Ident) {
        if (b.kind == T_RParen) in = !isParam || !(Hint(a.aux) & (N_Type | N_Used));
        else if (b.kind == T_LBracket || b.kind == T_LParen) in = !isParam;
        else if (b.kind == T_ColonColon || b.kind == T_Lt) {
          Scan n = ScanName(u);
          in = n.end && toks_[n.end].kind == T_ColonColon && toks_[n.end + 1].kind == T_Star;
          if (n.end && toks_[n.end].kind == T_RParen && !isParam) in = true;
        } else {
          in = Convention(k);
        }
      }
      if (!in) return d;
      nest++, ptr = false;
      k++;
      continue;
    }
    if (t.kind == T_Tilde) {
      if (toks_[k + 1].kind != T_Ident) return d;
      d.first = k, d.name = k + 1, d.after = k + 2, d.kind = 1;
      break;
    }
    if (t.kind != T_Ident && t.kind != T_ColonColon) return d;
    Scan n = ScanName(k);
    if (!n.end) return d;
    const Token& a = toks_[n.end];
    if (a.kind == T_ColonColon) {
      const Token& b = toks_[n.end + 1];
      if (b.kind == T_Star) {
        ptr = true, k = n.end + 2;
        continue;
      }
      d.first = k;
      if (b.kind == T_Tilde && toks_[n.end + 2].kind == T_Ident) {
        d.name = n.end + 2, d.after = n.end + 3, d.kind = 1;
        break;
      }
      if (!Res(b, K_operator)) return d = Dtor(), d;
      bool conv;
      d.name = n.end + 1;
      d.after = ScanOperator(d.name, conv);
      d.kind = conv ? 3 : 2;
      break;
    }
    if (nest && a.kind == T_Star && !n.dotted && !n.generic) {  // (CALLCONV *name)
      k++;
      continue;
    }
    if (!n.dotted && !n.generic && !nest) {
      if (a.kind == T_LParen && Caps(k) && !isParam && toks_[n.end + 1].kind == T_Ident && toks_[n.end + 2].kind == T_RParen && toks_[n.end + 3].kind == T_LParen) {
        nest = 1, ptr = false;  // T RENAME(name)(int)
        d.first = d.name = n.end + 1, d.after = n.end + 2;
        break;
      }
      const Token& b = toks_[SkipNoise(n.end)];
      if (a.kind == T_Keyword && (b.kind == T_Ident || b.kind == T_Star || Res(b, K_operator)) && (Caps(k) || Res(a, K_operator))) {
        k++;  // T DLLAPI __cdecl name
        continue;
      }
      if (a.kind == T_Star && (Caps(k) || Text(k) == "near" || Text(k) == "far" || Text(k) == "_huge")) {
        k++;  // T FAR *name
        continue;
      }
      if (a.kind == T_Ident && (b.kind == T_Ident || Res(b, K_operator)) &&
          (!(a.flags & TF_NewLine) || Caps(k) || toks_[SkipNoise(n.end) + 1].kind == T_LParen) && a.kw != K_override && a.kw != K_final &&
          !(!Caps(k) && TrailingAt(n.end))) {
        k++;  // T CALLCONV name
        continue;
      }
      if (a.kind == T_LParen && (Caps(k) || Text(k).starts_with("__"))) {
        uint32_t z = Behind(n.end);
        if (toks_[z].kind == T_Ident && !IsNoise(z) && !TrailingAt(z) && !(toks_[z].flags & TF_NewLine) && toks_[z].kw != K_override && toks_[z].kw != K_final) {
          k = z;
          continue;
        }
      }
    }
    d.first = k, d.name = n.name, d.after = n.end;
    break;
  }
  if (d.typeOnly) return d;
  uint32_t open = d.after;
  if (nest && !ptr && toks_[open].kind == T_RParen) open++;
  if (toks_[open].kind != T_LParen) return d;
  if (d.kind || c.scope == S_Class || (lexed_.c && c.scope != S_Local) || at != SpecAt::Decl) d.function = true;
  else if (!s.has) d.function = true;
  else if (!ptr && s.type && Ty(s.type).kind == TypeKind::Prim && u_.atoms[Ty(s.type).name] == "void") d.function = true;
  else d.function = IsParams(open, c.scope == S_Local);
  return d;
}

Atom Parser::DtorName(const Dtor& d, Span& span) {
  const Token& t = toks_[d.name];
  if (d.kind == 0) {
    span = SpanOf(t);
    return t.aux;
  }
  if (d.kind == 1) {
    span = Between(toks_[d.name - 1].pos, t.end());
    return in_.Str("~" + string(Text(d.name)));
  }
  string s = "operator";
  for (uint32_t k = d.name + 1; k < d.after && k < d.name + 40; k++) {
    std::string_view w = Text(k);
    unsigned char a = (unsigned char)s.back(), b = w.empty() ? 0 : (unsigned char)w[0];
    auto word = [](unsigned char x) { return isalnum(x) || x == '_' || x >= 0x80; };
    if (word(a) && word(b)) s += ' ';
    s += w;
  }
  span = d.kind == 3 || d.after <= d.name + 1 ? SpanOf(t) : Between(t.pos, toks_[d.after - 1].end());
  return in_.Str(s);
}

// At the name of a declarator: its qualifiers (A<T>::B::) become a type.
void Parser::ParseDtorName(Dtor& d) {
  uint32_t last = d.kind == 1 ? d.name - 1 : d.name;
  if (last > d.first) {
    if (last - 1 > d.first) d.qualifier = ParseTypeName(last - 1);
  }
  if (d.kind == 3) {
    i_ = d.name + 1;
    Specs s;
    Ctx c;
    c.scope = S_Local;
    uint32_t start = Cur().pos;
    ParseSpecs(s, SpecAt::Type, c, start, Span(), heads_.size());
    TypeId t = s.type;
    while (i_ < d.after) {
      if (Is(T_Star)) Next(), t = Wrap(TypeKind::Pointer, t, start);
      else if (Is(T_Amp) || Is(T_AndAnd)) Next(), t = Wrap(TypeKind::Ref, t, start);
      else Next();
    }
    d.conversion = t;
  } else if (d.kind == 0 && toks_[d.name + 1].kind == T_Lt && d.name + 1 < d.after) {  // f<int>: a specialization
    i_ = d.name + 1;
    ParseArgList();
  }
  i_ = d.after;
}

TypeId Parser::BuildDtor(TypeId base, Dtor& d, DeclId owner, uint32_t start) {
  Deep deep(*this);
  if (deep.over) return Error(), base;
  bool own = false;  // "(name)"
  for (int guard = 0; guard < 256; guard++) {
    if (d.name != kNone && i_ == d.first) break;
    const Token& t = Cur();
    if (AtEnd()) return base;
    if (t.kind == T_Star || t.kind == T_Caret) {
      Next();
      if (base) base = Wrap(TypeKind::Pointer, base, start);
      if (base && (d.isConst || d.baseConst)) Ty(base).name = KwAtom(K_const);
      d.isConst = d.baseConst = false, d.indirect = true;
      continue;
    }
    if ((t.kind == T_Amp || t.kind == T_AndAnd) && !t.kw) {
      Next();
      if (base) base = Wrap(TypeKind::Ref, base, start);
      if (base && (d.isConst || d.baseConst)) Ty(base).name = KwAtom(K_const);
      d.isConst = d.baseConst = false, d.indirect = d.reference = true;
      continue;
    }
    if (t.kind == T_Ellipsis) {
      Next();
      continue;
    }
    if (t.kind == T_Keyword) {
      if (t.kw == K_const || t.kw == K___const || t.kw == K_volatile) {
        if (t.kw != K_volatile) d.isConst = true;
        Next();
        continue;
      }
      uint32_t k = i_;
      ParseAttributes();
      if (i_ == k) return base;
      continue;
    }
    if (t.kind == T_LBracket && T(1).kind == T_LBracket) {
      uint32_t k = i_;
      ParseAttributes();
      if (i_ == k) return base;
      continue;
    }
    if (t.kind == T_LParen) {
      uint32_t z = BehindPair(i_);
      if (!z) return base;
      uint32_t u = SkipNoise(i_ + 1);
      bool in = d.name != kNone && d.first > i_ && d.first < z;
      if (in && u == d.first && toks_[d.after].kind == T_RParen && d.after + 1 == z) {
        Next();
        ParseAttributes();
        own = true;
        break;
      }
      const Token& a = toks_[u];
      if (!in && d.name == kNone) {
        in = a.kind == T_Star || a.kind == T_Amp || a.kind == T_AndAnd || a.kind == T_Caret || a.kind == T_LParen;
        if (a.kind == T_Ident && toks_[u + 1].kind == T_ColonColon) {
          Scan n = ScanName(u);
          in = n.end && toks_[n.end].kind == T_ColonColon && toks_[n.end + 1].kind == T_Star;
        }
        in |= Convention(i_);
      }
      if (!in) break;  // ( parameters ) of a function type
      uint32_t open = i_;
      i_ = z;
      base = BuildSuffix(base, owner, start, true);
      uint32_t end = i_;
      i_ = open + 1;
      base = BuildDtor(base, d, owner, start);
      i_ = std::max(end, z);
      return base;
    }
    if (t.kind == T_Ident || t.kind == T_ColonColon) {
      Scan n = ScanName(i_);
      if (n.end && toks_[n.end].kind == T_ColonColon && toks_[n.end + 1].kind == T_Star) {  // C::*
        TypeId cls = ParseTypeName(n.end);
        i_ = n.end + 2;
        if (base) {
          base = Wrap(TypeKind::Pointer, base, start);
          Ty(base).b = cls;
        }
        d.isConst = false, d.indirect = true;
        continue;
      }
      if (d.name == kNone && !IsNoise(i_) && T(1).kind != T_Star && !(T(1).kind == T_RParen && Caps(i_) && toks_[i_ - 1].kind == T_Star)) return base;
      if (t.kind != T_Ident) return base;
      if (bodies_) NameAt(i_);
      Next();
      if (Is(T_LParen) && i_ + 1 == d.first && toks_[d.after].kind == T_RParen) {
        Next();
        own = true;
        break;
      }
      if (Is(T_LParen) && i_ < d.first) ParseMacroArgs();
      continue;
    }
    break;
  }
  if (d.name == kNone) return BuildSuffix(base, owner, start, true);
  if (i_ != d.first && !own) return base;
  i_ = d.first;
  ParseDtorName(d);
  if (own) Eat(T_RParen);
  if (d.function) {
    d.params = i_;
    return base;
  }
  return BuildSuffix(base, owner, start, d.typeOnly);
}

TypeId Parser::BuildSuffix(TypeId base, DeclId owner, uint32_t start, bool function) {
  for (;;) {
    if (Is(T_LBracket)) {
      if (T(1).kind == T_LBracket && BehindPair(i_)) {
        ParseAttributes();
        continue;
      }
      Upto(Behind(i_), [&] {
        Next();
        if (Is(T_Star) && T(1).kind == T_RBracket) Next();
        if (!Is(T_RBracket)) ParseExpr(P_Assign);
        Expect(T_RBracket);
      });
      base = Wrap(TypeKind::Array, base, start);
      continue;
    }
    if (!function || !Is(T_LParen)) return base;
    Deep deep(*this);
    if (deep.over) {
      Error();
      i_ = Behind(i_);
      return base;
    }
    base = FunctionType(base, owner, start);
  }
}

// ( ... ) with a name for one of the parameters?
bool Parser::HasNames(uint32_t open) const {
  uint32_t z = BehindPair(open);
  if (!z) return true;
  for (uint32_t k = open + 1; k < z; k++) {
    uint8_t c = toks_[k].kind;
    if (c == T_LParen || c == T_LBracket || c == T_LBrace) {
      if (c == T_LParen && k > open + 1 && k + 2 < z && toks_[k + 1].kind == T_Star && toks_[k + 2].kind == T_Ident) return true;
      k = Behind(k) - 1;
      continue;
    }
    if (c != T_Ident || k == open + 1) continue;
    uint8_t n = toks_[k + 1].kind;
    if (n != T_Comma && n != T_RParen && n != T_Eq && n != T_LBracket) continue;
    const Token& p = toks_[k - 1];
    if (p.kind == T_Ident ? !IsNoise(k - 1) : p.kind == T_Star || p.kind == T_Amp || p.kind == T_AndAnd || p.kind == T_Gt || p.kind == T_Ellipsis ||
                                                  (p.kind == T_Keyword && IsPrimKw(p.kw)))
      return true;
  }
  return false;
}

TypeId Parser::FunctionType(TypeId result, DeclId owner, uint32_t start) {
  DeclId saved = parent_, fn = kNone;
  if (owner != kNone) parent_ = owner;
  uint32_t open = Cur().pos;
  if (HasNames(i_)) fn = NewDecl(DeclKind::Function, F_Implicit | F_NoBody | (region_ ? F_Local : 0), kNone, open);
  size_t base = scratch_.size();
  ParseParams(fn, fn != kNone);
  List l = Take(base);
  while (Res(Cur(), K_const) || Res(Cur(), K_noexcept) || Res(Cur(), K_throw)) {
    Next();
    if (Is(T_LParen)) ParseMacroArgs();
  }
  if (Is(T_Arrow)) {  // auto (int) -> int
    Next();
    result = ParseType();
  }
  if (fn != kNone) {
    EndDecl(fn);
    D(fn).type = result;
    EndParams(fn, fn + 1, D(fn).span);
    if (region_) D(fn).visible = D(fn).span;
  }
  parent_ = saved;
  TypeId t = NewType(TypeKind::Function, start);
  Type& x = Ty(t);
  x.a = result, x.args = l, x.decl = fn;
  x.span = Between(start, PrevEnd());
  return t;
}

// At '('. The types are left on scratch_.
void Parser::ParseParams(DeclId owner, bool decls) {
  const uint32_t open = i_;
  const uint32_t end = BehindPair(open);  // 0: never closed
  Next();
  DeclId saved = parent_;
  uint16_t index = 0;
  bool first = true;
  while (!AtEnd() && !Is(T_RParen)) {
    if (Is(T_Semi) || Is(T_LBrace) || Is(T_RBrace) || Cancelled()) break;
    if (decls) parent_ = owner;
    uint32_t at = i_, start = Cur().pos;
    if (Is(T_Ellipsis)) {
      Next();
      if (decls) {
        DeclId d = NewDecl(DeclKind::Param, F_Local | F_Rest | F_Implicit, kNone, start);
        D(d).paramIndex = index;
        EndDecl(d);
      }
      Eat(T_Comma);
      continue;
    }
    if (Res(Cur(), K_this)) {  // the explicit object parameter
      Next();
      if (decls) D(owner).flags |= F_Extension;
    }
    Specs s;
    Ctx c;
    c.scope = S_Local;
    ParseSpecs(s, SpecAt::Param, c, start, Span(), heads_.size());
    if (!s.has && !s.isConst && (Is(T_RParen) || Is(T_Comma))) {  // a macro, or nothing
      if (i_ == at) Error();
      if (!Eat(T_Comma)) break;
      continue;
    }
    if (first && Is(T_RParen) && s.type && i_ == at + 1 && Res(toks_[at], K_void)) break;
    first = false;
    Dtor d = ScanDtor(i_, SpecAt::Param, c, s, true);
    if (end && d.name != kNone && d.name >= end) {
      bool pack = d.pack;
      d = Dtor(), d.pack = pack, d.typeOnly = true;
    }
    DeclId p = kNone;
    if (decls) {
      p = NewDecl(DeclKind::Param, F_Local | (d.pack ? F_Rest : 0), d.name != kNone && d.kind == 0 ? d.name : kNone, start);
      D(p).paramIndex = index;
    }
    if (index < 0xFFFF) index++;
    d.baseConst = s.isConst;
    TypeId t = BuildDtor(s.type, d, p, start);
    scratch_.push_back(t);
    if (p != kNone) {
      D(p).type = t;
      if (d.isConst || (s.isConst && !d.indirect)) D(p).flags |= F_Readonly;
      if (d.indirect && t && Ty(t).kind == TypeKind::Ref) D(p).flags |= F_Ref;
    }
    ParseAttributes();
    while (Trailing()) {}
    if (Eat(T_Eq)) {
      if (p != kNone) {
        D(p).flags |= F_Optional;
        InitDecl(p);
      } else {
        Within([&] { SkipInit(); }, [&] { ParseExpr(P_Assign); });
      }
    }
    if (p != kNone) EndDecl(p);
    if (Eat(T_Comma)) continue;
    if (Is(T_RParen)) break;
    Error();
    uint32_t k = i_;
    while (!AtEnd() && !Is(T_Comma) && !Is(T_RParen) && !Is(T_Semi) && !Is(T_LBrace) && !Is(T_RBrace)) i_ = Is(T_LParen) || Is(T_LBracket) ? Behind(i_) : i_ + 1;
    Names(k, i_);
    if (!Eat(T_Comma) && i_ == at) break;
  }
  parent_ = saved;
  if (end && !Is(T_RParen)) {  // a brace or ; in the list: go on behind it
    Error();
    if (i_ < end) Names(i_, end), i_ = end;
    return;
  }
  Expect(T_RParen);
}

void Parser::EndParams(DeclId owner, DeclId first, Span visible) {
  for (DeclId d = first; d < u_.decls.size(); d++)
    if (D(d).kind == DeclKind::Param && D(d).parent == owner) D(d).visible = visible;
}

// The scopes named in front of A::B::f: nameless places, one for each name, under what the declaration stands in.
DeclId Parser::Implied(DeclId parent, uint32_t from, uint32_t to) {
  DeclId saved = parent_;
  for (uint32_t k = from; k < to; k++) {
    const Token& t = toks_[k];
    if (t.kind == T_Lt && (t.flags & TF_Generic) && t.aux < to) {
      k = t.aux;
      continue;
    }
    if (t.kind != T_Ident) continue;
    uint64_t key = (uint64_t)parent << 32 | t.aux;
    auto it = implied_.find(key);
    if (it == implied_.end()) {
      parent_ = parent;
      DeclId d = NewDecl(DeclKind::Namespace, F_Implicit, t.aux, Span(), t.pos);
      D(d).span.len = t.len;
      it = implied_.emplace(key, d).first;
    }
    parent = it->second;
  }
  parent_ = saved;
  return parent;
}

void Parser::Declarators(Ctx& c, Specs& s, uint32_t start, Span doc, size_t heads, bool single) {
  DeclId last = kNone;
  for (;;) {
    uint32_t at = i_;
    Dtor d;
    if (s.method != kNone) {
      d.first = d.name = s.method, d.after = d.params = i_;
      d.function = Is(T_LParen);
    } else {
      d = ScanDtor(i_, SpecAt::Decl, c, s);
    }
    if (d.name == kNone) {
      if (Is(T_Colon) && s.has) {  // int : 3;
        Next();
        Within([&] { SkipInit(); }, [&] { ParseExpr(P_Assign); });
        if (Eat(T_Comma)) continue;
        Expect(T_Semi);
        return;
      }
      if (single) return Error();
      if (s.def != kNone && last == kNone && (Cur().flags & TF_NewLine)) return Error();
      return Recover();
    }
    bool body = false;
    if (s.alias != kNone && s.alias == d.name) {
      ParseAttributes();
      i_ = d.after;
      last = s.def;
    } else {
      last = Declare(c, s, d, start, doc, heads, body);
      if (body) return TrailDoc(last);
    }

    if (!Is(T_Comma)) {
      if (single) return;
      break;
    }
    Next();
    if (i_ == at) break;
    start = Cur().pos;
    s.method = kNone;
  }
  if (Eat(T_Semi)) {
    EndDecl(last);
    if (s.alias != kNone) EndDecl(s.def);
    TrailDoc(last);
    return;
  }
  if (s.alias != kNone) EndDecl(s.def);
  if ((Cur().flags & TF_NewLine) || Is(T_RBrace)) return Error();
  Recover();
}

DeclId Parser::Declare(Ctx& c, Specs& s, Dtor& d, uint32_t start, Span doc, size_t heads, bool& body) {
  const uint32_t at = i_;
  const uint32_t before = d.kind == 1 ? d.name - 1 : d.name;
  const bool qualified = d.first < before;
  Span nameSpan;
  Atom name = DtorName(d, nameSpan);
  uint32_t flags = FlagsFor(c, s);
  DeclKind kind;
  bool ctor = false;
  if (d.function) {
    if (d.kind == 0 && !s.has && s.method == kNone) {
      if (c.scope == S_Class) ctor = name == c.name;
      if (qualified) {  // A::A, A<T>::A
        uint32_t q = d.name - 2;
        while (q > d.first && toks_[q].kind != T_Ident) q--;
        if (toks_[d.name - 2].kind == T_Gt) {
          q = d.first;
          for (uint32_t k = d.first; k < d.name - 1; k++) {
            if (toks_[k].kind == T_Lt && (toks_[k].flags & TF_Generic)) k = toks_[k].aux;
            else if (toks_[k].kind == T_Ident) q = k;
          }
        }
        ctor = toks_[q].aux == name;
      }
    }
    kind = d.kind == 1 ? DeclKind::Destructor : d.kind ? DeclKind::Operator : ctor ? DeclKind::Constructor
         : (c.scope == S_Class && !s.isFriend) || qualified ? DeclKind::Method : DeclKind::Function;
    if (s.isVirtual) flags |= F_Virtual;
    if (d.kind == 3 && !s.isExplicit) flags |= F_Optional;
  } else {
    kind = s.isTypedef ? DeclKind::TypeAlias : c.scope == S_Local ? DeclKind::Local : c.scope == S_Class || qualified ? DeclKind::Field : DeclKind::Variable;
    if (d.kind) kind = d.kind == 1 ? DeclKind::Destructor : DeclKind::Operator, flags |= F_NoBody;  // (broken code)
    if (s.isExtern) flags |= F_NoBody;
  }
  if (region_) flags |= F_Local;
  DeclId saved = parent_;
  if (qualified && !region_) parent_ = Implied(parent_, d.first, before - 1);
  DeclId id = NewDecl(kind, flags, name, nameSpan, start);
  parent_ = saved;
  D(id).doc = doc;
  if (region_) AddLocal(id, kind == DeclKind::Local);
  AttachHeads(id, heads);
  i_ = at;
  TypeId type = s.type;
  d.baseConst = s.isConst;
  if (s.method == kNone) type = BuildDtor(s.type, d, id, start);
  if (d.conversion) type = d.conversion;
  D(id).type = type;
  if (d.qualifier) {
    List l = One(d.qualifier);
    D(id).bases = l;
  }
  if (d.function && d.params != kNone && toks_[d.params].kind == T_LParen) {
    uint32_t rest = i_;
    i_ = d.params;
    DeclId first = (DeclId)u_.decls.size();
    size_t base = scratch_.size();
    ParseParams(id, true);
    scratch_.resize(base);
    if (rest > d.params) i_ = std::max(rest, i_);
    FunctionRest(id, first);
    body = i_ && (toks_[i_ - 1].kind == T_RBrace || toks_[i_ - 1].kind == T_Semi);
    return id;
  }
  const bool constant = d.isConst || (s.isConst && (!d.indirect || (!type && d.reference)));  // (const auto& x)
  if (constant || s.isConstexpr) D(id).flags |= F_Readonly;
  ParseAttributes();
  while (Trailing()) ParseAttributes();
  if (Res(Cur(), K_asm) || Res(Cur(), K___asm__)) {
    Next();
    if (Is(T_LParen)) i_ = Behind(i_);
  }
  if (Is(T_Colon) && c.scope == S_Class) {  // a bit field
    Next();
    Within(
        [&] {
          uint32_t k = i_;
          while (!AtEnd() && !Is(T_Eq) && !Is(T_Semi) && !Is(T_Comma) && !Is(T_RBrace) && (!Is(T_LBrace) || i_ == k)) i_ = Is(T_LParen) ? Behind(i_) : i_ + 1;
        },
        [&] { ParseExpr(P_OrOr); });
  }
  if (Is(T_Eq)) {
    if (constant && c.scope != S_Local && type && Ty(type).kind == TypeKind::Prim) D(id).flags |= F_Const;
    D(id).flags &= ~(uint32_t)F_NoBody;
    Next();
    InitDecl(id);
  } else if (Is(T_LBrace)) {
    D(id).flags &= ~(uint32_t)F_NoBody;
    InitDecl(id);
  } else if (Is(T_LParen) && !s.isTypedef) {
    Upto(Behind(i_), [&] {
      FnState f = EnterFn(id);
      ExprId e = New(ExprKind::Other, Cur().pos);
      Next();
      List l = ParseArgs(T_RParen);
      E(e).args = l;
      End(e);
      D(id).init = e;
      LeaveFn(f);
    });
  }
  EndDecl(id);
  return id;
}

// ---------------------------------------------------------------- initializers
// An initializer, a default argument, the width of a bit field: up to the , or ; or the bracket that ends it.
void Parser::SkipInit() {
  uint32_t at = i_;
  bool strict = strict_;
  strict_ = true;
  while (!AtEnd()) {
    const Token& t = Cur();
    if (i_ > at && (t.flags & TF_NewLine) && t.kind == T_Keyword) {
      bool stop = false;
      switch (t.kw) {
        case K_class: case K_namespace: case K_template: case K_typedef: case K_using: case K_public: case K_private: case K_protected:
        case K_static: case K_extern: case K_virtual: case K_enum: case K_friend:
          stop = true;
      }
      if (stop) {
        Error();
        break;
      }
    }
    if (t.kind == T_Semi || t.kind == T_RParen || t.kind == T_RBracket || t.kind == T_RBrace || t.kind == T_Comma) break;
    if (t.kind == T_LParen || t.kind == T_LBracket || t.kind == T_LBrace) {
      i_ = Behind(i_);
      continue;
    }
    if (t.kind == T_Lt && i_ > at && toks_[i_ - 1].kind == T_Ident && IsArgs(i_)) {
      i_ = t.aux + 1;
      continue;
    }
    Next();
  }
  strict_ = strict;
}

void Parser::InitDecl(DeclId d) {
  Within([&] { SkipInit(); },
         [&] {
           FnState f = EnterFn(d);
           ScopeState s = OpenScope();
           ExprId e = Is(T_LBrace) ? ParseBraces() : ParseExpr(P_Assign);
           D(d).init = e;
           CloseScope(s, PrevEnd());
           LeaveFn(f);
         });
}

// ---------------------------------------------------------------- functions
Parser::FnState Parser::EnterFn(DeclId fn) {
  FnState s{parent_, fn_, rets_.size(), labels_.size(), Cur().pos};
  parent_ = fn_ = fn;
  return s;
}

void Parser::LeaveFn(const FnState& s) {
  if (rets_.size() > s.rets) {
    size_t base = scratch_.size();
    scratch_.insert(scratch_.end(), rets_.begin() + (ptrdiff_t)s.rets, rets_.end());
    List l = Take(base);
    if (D(fn_).returns.count == 0) D(fn_).returns = l;
    rets_.resize(s.rets);
  }
  for (size_t i = s.labels; i < labels_.size(); i++) {
    Decl& l = D(labels_[i]);
    l.visible = Between(s.start, std::max(PrevEnd(), l.nameSpan.end()));
  }
  labels_.resize(s.labels);
  parent_ = s.parent, fn_ = s.fn;
}

// Behind the parameters: qualifiers, the trailing type, initializers of members, the body or the ;
void Parser::FunctionRest(DeclId fn, DeclId first) {
  bool inits = false;
  for (int guard = 0; guard < 4096; guard++) {
    if (IsKw(K_PURE)) D(fn).flags |= F_Abstract | F_NoBody;
    uint32_t k = i_;
    ParseAttributes();
    if (i_ > k) continue;
    const Token& t = Cur();
    if (t.kind == T_Keyword) {
      if (t.kw == K_const) {
        D(fn).flags |= F_Readonly;
        Next();
        continue;
      }
      if (t.kw == K_volatile || t.kw == K_mutable || t.kw == K_constexpr || t.kw == K_static || t.kw == K_consteval || t.kw == K_try) {
        if (t.kw == K_static && fn_ == kNone && !(D(fn).name == 0)) break;
        Next();
        continue;
      }
      if (t.kw == K_noexcept || t.kw == K_throw || t.kw == K_asm || t.kw == K___asm__) {
        bool expr = t.kw == K_noexcept;
        Next();
        if (Is(T_LParen)) {
          if (expr)
            Upto(Behind(i_), [&] {
              Next();
              ParseExpr(P_Comma);
              Expect(T_RParen);
            });
          else
            ParseMacroArgs();
        }
        continue;
      }
      if (t.kw == K_requires) {
        SkipRequires();
        uint32_t z = i_;
        i_ = k;
        Upto(z, [&] {
          Next();
          ParseExpr(P_OrOr);
        });
        continue;
      }
      break;
    }
    if ((t.kind == T_Amp || t.kind == T_AndAnd) && !t.kw) {
      Next();
      continue;
    }
    if (t.kind == T_Ident) {
      if (t.kw == K_override) {
        D(fn).flags |= F_Override | F_Virtual;
      } else if (t.kw == K_final || t.kw == K_sealed) {
        D(fn).flags |= F_Sealed | F_Virtual;
      } else if (t.kw == K_abstract) {
        D(fn).flags |= F_Abstract | F_NoBody;
      } else {
        uint32_t z = i_ + 1;
        if (toks_[z].kind == T_LParen) z = Behind(z);
        const Token& n = toks_[z];
        bool line = (t.flags & TF_NewLine) && !Caps(i_);
        bool more = n.kind == T_Semi || n.kind == T_LBrace || n.kind == T_Eq || n.kind == T_Colon || n.kind == T_Arrow || n.kind == T_Comma ||
                    (n.kind == T_Ident && !(n.flags & TF_NewLine)) || Res(n, K_const) || Res(n, K_noexcept) || Res(n, K_requires);
        if (line || !more) break;
        if (bodies_) NameAt(i_);
        Next();
        if (Is(T_LParen)) ParseMacroArgs();
        continue;
      }
      Next();
      continue;
    }
    if (t.kind == T_Arrow) {
      Next();
      TypeId r = ParseType();
      D(fn).type = r;
      if (i_ == k + 1) break;
      continue;
    }
    if (t.kind == T_Eq) {
      const Token& n = T(1);
      if (Res(n, K_default) || Res(n, K_delete)) {
        if (n.kw == K_delete) D(fn).flags |= F_NoBody;
        Next(), Next();
        if (Is(T_LParen)) i_ = Behind(i_);
      } else {
        if (n.kind == T_Number || (n.kind == T_Ident && Caps(i_ + 1))) D(fn).flags |= F_Abstract | F_Virtual | F_NoBody;
        else Error();
        Next(), Next();
      }
      break;
    }
    if (t.kind == T_Colon && !inits) {
      inits = true;
      Within([&] { SkipCtorInit(); }, [&] {
        FnState f = EnterFn(fn);
        ScopeState s = OpenScope();
        for (DeclId d = first; d < u_.decls.size(); d++)
          if (D(d).parent == fn && D(d).kind == DeclKind::Param) MarkVar(D(d).name);
        ParseCtorInit();
        CloseScope(s, PrevEnd());
        LeaveFn(f);
      });
      continue;
    }
    break;
  }
  if (lexed_.c && !Is(T_LBrace) && !Is(T_Semi) && !region_ && (Is(T_Ident) || Is(T_Keyword)) && !AtEnd()) {
    // int f(a, b) int a; char* b; { ... }
    uint32_t k = i_;
    while (k < limit_ && k < i_ + 512 && toks_[k].kind != T_LBrace && toks_[k].kind != T_LParen && toks_[k].kind != T_RBrace && toks_[k].kind != T_Eq) k++;
    if (toks_[k].kind == T_LBrace && toks_[k - 1].kind == T_Semi) {
      Names(i_, k);
      i_ = k;
    }
  }
  if (Is(T_LBrace)) {
    FunctionBody(fn);
    while (Res(Cur(), K_catch) && T(1).kind == T_LParen) {  // a function try block
      Within(
          [&] {
            Next();
            i_ = Behind(i_);
            if (Is(T_LBrace)) SkipBody();
          },
          [&] {
            FnState f = EnterFn(fn);
            ParseTry();
            LeaveFn(f);
          });
    }
  } else if (Eat(T_Semi)) {
    if (toks_[i_ - 2].kw != K_default) D(fn).flags |= F_NoBody;
  } else if (toks_[i_ - 1].kw != K_default) {
    D(fn).flags |= F_NoBody;
  }
  EndDecl(fn);
  EndParams(fn, first, D(fn).span);
}

void Parser::SkipBody() {
  if (Cur().flags & TF_Unmatched) Error();
  i_ = Behind(i_);
}

void Parser::FunctionBody(DeclId fn) {
  uint32_t start = Cur().pos;
  bool whole = !region_;
  Within([&] { SkipBody(); },
         [&] {
           FnState f = EnterFn(fn);
           ScopeState s = OpenScope();
           for (DeclId d = fn + 1; d < u_.decls.size(); d++)
             if (D(d).parent == fn && D(d).kind == DeclKind::Param) MarkVar(D(d).name);
           ParseBlock();
           // closed too early (broken code): what follows is still this function's
           while (whole && !AtEnd() && !Cancelled()) {
             SkipOne();
             ScopeState s2 = OpenScope();
             ParseStatements();
             CloseScope(s2, PrevEnd());
           }
           CloseScope(s, PrevEnd());
           LeaveFn(f);
         });
  D(fn).body = Between(start, PrevEnd());
}

void Parser::SkipCtorInit() {  // : a(1), b<c>{2}, d(e)...
  Next();
  for (;;) {
    ParseAttributes();
    if (Res(Cur(), K_decltype) && T(1).kind == T_LParen) {
      i_ = Behind(i_ + 1);
    } else {
      if (Res(Cur(), K_typename)) Next();
      Scan s = ScanName(i_);
      if (!s.end) return;
      i_ = s.end;
    }
    if (!Is(T_LParen) && !Is(T_LBrace)) return Error();
    i_ = Behind(i_);
    Eat(T_Ellipsis);
    if (!Eat(T_Comma)) return;
  }
}

void Parser::ParseCtorInit() {
  Next();
  while (!AtEnd()) {
    ParseAttributes();
    uint32_t start = Cur().pos, at = i_;
    ExprId m = ParseIdExpr();
    if (!m && !Res(Cur(), K_decltype)) return;
    if (!m) {
      TypeId t = ParseType(false);
      m = TypeValue(ExprKind::Typeof, start, t);
    }
    ExprId v = 0;
    if (Is(T_LBrace)) {
      v = ParseBraces();
    } else if (Is(T_LParen)) {
      v = New(ExprKind::Other, Cur().pos);
      Next();
      List l = ParseArgs(T_RParen);
      E(v).args = l;
      End(v);
    }
    ExprId e = New(ExprKind::Assign, start);
    E(e).a = m, E(e).b = v;
    End(e);
    Eat(T_Ellipsis);
    if (!Eat(T_Comma) || i_ == at) return;
  }
}

}  // namespace lang::cpp
