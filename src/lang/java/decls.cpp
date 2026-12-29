// Java declarations: everything outside function bodies.
#pragma optimize("s", on)
#include "parser.h"

namespace lang::java {

// ---------------------------------------------------------------- measuring what a stub leaves out
// At a new line: the ; is missing, here is the next declaration?
bool Parser::NextMember() {
  const Token& t = Cur();
  if (!(t.flags & TF_NewLine) || !i_) return false;
  const Token& p = toks_[i_ - 1];
  switch (p.kind) {
    case T_Ident: case T_Number: case T_String: case T_Char: case T_RParen: case T_RBracket: case T_RBrace: break;
    case T_Keyword:
      if (p.kw == K_this || p.kw == K_null || p.kw == K_true || p.kw == K_false || p.kw == K_super) break;
      return false;
    default: return false;
  }
  if (t.kind == T_At) return T(1).kind == T_Ident || Reserved(T(1), K_interface);
  if (t.kind == T_Keyword) switch (t.kw) {
      case K_public: case K_private: case K_protected: case K_static: case K_final: case K_abstract: case K_class: case K_interface:
      case K_enum: case K_native: case K_synchronized: case K_transient: case K_volatile: case K_void:
        return true;
      case K_int: case K_long: case K_boolean: case K_byte: case K_char: case K_short: case K_double: case K_float: return T(1).kind == T_Ident;
      default: return false;
    }
  return t.kind == T_Ident && T(1).kind == T_Ident && !(T(1).flags & TF_NewLine) &&
         (T(2).kind == T_Eq || T(2).kind == T_Semi || T(2).kind == T_LParen);
}

void Parser::SkipInit(bool comma) {
  while (!AtEnd()) {
    switch (Kind()) {
      case T_Semi: case T_RBrace: case T_RParen: case T_RBracket: return;
      case T_Comma:
        if (comma) return;
        break;
      case T_LBrace: case T_LParen: case T_LBracket: i_ = std::min(Behind(i_), limit_); continue;
      case T_Lt:  // new HashMap<A, B>()
        if (i_ && toks_[i_ - 1].kind == T_Ident) {
          if (!(Cur().flags & (TF_Generic | TF_NotGeneric))) ScanType(i_ - 1);
          if (Cur().flags & TF_Generic) {
            i_ = Cur().aux + 1;
            continue;
          }
        } else if (i_) {  // Map.<A, B>of(), new <A, B>C()
          uint32_t k = i_ + 1;
          for (;;) {
            const uint32_t z = ScanType(k).end;
            if (z <= k || (toks_[z].kind != T_Comma && toks_[z].kind != T_Gt)) break;
            k = z + 1;
            if (toks_[z].kind == T_Comma) continue;
            i_ = k;
            break;
          }
          if (i_ == k) continue;
        }
        break;
      default:
        if (NextMember()) return;
    }
    i_++;
  }
}

// ---------------------------------------------------------------- the file
Atom Parser::Dotted(uint32_t a, uint32_t b) {
  if (a >= b) return 0;
  std::string_view s = text_.substr(toks_[a].pos, toks_[b - 1].end() - toks_[a].pos);
  bool plain = true;
  for (char c : s) plain &= c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '/' && c != '\\';
  if (plain) return in_.Str(s);
  string t;
  for (uint32_t i = a; i < b; i++) t += toks_[i].kind == T_Ident ? u_.atoms[toks_[i].aux] : string(".");
  return in_.Str(t);
}

void Parser::ParseUnit() {
  TypeCtx file;
  while (!AtEnd() && !Cancelled()) {
    uint32_t at = i_;
    if (Reserved(Cur(), K_import)) {
      ParseImport();
    } else if (Reserved(Cur(), K_package)) {
      ParsePackage(Cur().pos);
    } else if (Is(T_At) && Reserved(toks_[ScanAnnotations(i_)], K_package)) {
      const uint32_t start = Cur().pos;
      while (Is(T_At)) ParseAnnotation();
      ParsePackage(start);
    } else if (ModuleAhead(ScanAnnotations(i_))) {
      const uint32_t start = Cur().pos;
      const Span doc = DocAt(i_);
      while (Is(T_At)) ParseAnnotation();
      ParseModule(start, doc);
    } else {
      ParseMember(file, true);
    }
    if (i_ == at) SkipOne();
  }
  if (implicit_ != kNone) EndDecl(implicit_), D(implicit_).body = Between(D(implicit_).span.pos, D(implicit_).span.end());
}

void Parser::ParsePackage(uint32_t start) {
  Next();
  const uint32_t a = i_;
  if (!Is(T_Ident)) return Error();
  Next();
  while (Is(T_Dot) && T(1).kind == T_Ident) Next(), Next();
  const uint32_t b = i_;
  parent_ = kNone;
  DeclId d = NewDecl(DeclKind::Namespace, 0, kNone, start);
  const Atom name = Dotted(a, b);
  const Span span = Between(toks_[a].pos, PrevEnd());
  D(d).name = name, D(d).nameSpan = span;
  if (u_.atoms[name].size() != span.len) D(d).flags |= F_Implicit;  // written with spaces or comments in it
  if (bodies_) u_.refs.push_back({span, RefKind::Decl, d});
  Expect(T_Semi);
  D(d).span = Between(start, (uint32_t)text_.size());
  D(d).body = Between(PrevEnd(), (uint32_t)text_.size());
  parent_ = d;
}

void Parser::ParseImport() {
  Import m;
  const uint32_t start = Cur().pos;
  Next();
  bool isStatic = false, module = false;
  if (Reserved(Cur(), K_static)) Next(), isStatic = true;
  else if (IsKw(K_module) && T(1).kind == T_Ident) Next(), module = true;
  if (!Is(T_Ident)) return Error();
  const uint32_t a = i_;
  uint32_t last = i_;
  Next();
  bool all = false;
  while (Is(T_Dot)) {
    if (T(1).kind == T_Ident && !((T(1).flags & TF_NewLine) && T(2).kind != T_Dot && T(2).kind != T_Semi)) {
      Next();
      last = i_;
      Next();
    } else if (T(1).kind == T_Star) {
      Next(), Next();
      all = true;
      break;
    } else {
      Next();
      Error();
      break;
    }
  }
  if (all || module) {
    m.kind = module ? ImportKind::Side : isStatic ? ImportKind::Static : ImportKind::Namespace;
    m.module = Dotted(a, last + 1);
    m.moduleSpan = Between(toks_[a].pos, toks_[last].end());
  } else {
    m.kind = isStatic ? ImportKind::Static : ImportKind::Named;
    if (last > a) m.module = Dotted(a, last - 1), m.moduleSpan = Between(toks_[a].pos, toks_[last - 2].end());
    m.name = m.alias = toks_[last].aux;
    m.nameSpan = m.aliasSpan = SpanOf(toks_[last]);
  }
  if (Is(T_Semi)) Next();
  else Error();
  m.span = Between(start, PrevEnd());
  if (u_.atoms[toks_[a].aux] == "lombok") lombok_ = true;
  if (bodies_) {
    const uint32_t id = (uint32_t)u_.imports.size();
    if (!m.moduleSpan.empty()) u_.refs.push_back({m.moduleSpan, RefKind::Import, id});
    if (!m.nameSpan.empty()) u_.refs.push_back({m.nameSpan, RefKind::Import, id});
  }
  u_.imports.push_back(m);
}

bool Parser::ModuleAhead(uint32_t i) const {
  if (toks_[i].kw == K_open && toks_[i + 1].kw == K_module) i++;
  if (toks_[i].kw != K_module || toks_[i + 1].kind != T_Ident) return false;
  i += 2;
  while (toks_[i].kind == T_Dot && toks_[i + 1].kind == T_Ident) i += 2;
  return toks_[i].kind == T_LBrace;
}

void Parser::ParseModule(uint32_t start, Span doc) {
  if (IsKw(K_open)) Next();
  Next();
  const uint32_t a = i_;
  while (Is(T_Ident) || Is(T_Dot)) Next();
  DeclId d = NewDecl(DeclKind::Namespace, F_Ambient, kNone, start);
  const Atom name = Dotted(a, i_);
  const Span span = Between(toks_[a].pos, PrevEnd());
  D(d).name = name, D(d).nameSpan = span, D(d).doc = doc;
  if (u_.atoms[name].size() != span.len) D(d).flags |= F_Implicit;
  if (bodies_) u_.refs.push_back({span, RefKind::Decl, d});
  const uint32_t open = Cur().pos;
  Next();
  while (!AtEnd() && !Is(T_RBrace) && !Cancelled()) {
    const uint8_t kw = Cur().kw;
    const uint32_t from = Cur().pos;
    if (kw == K_requires) {
      Next();
      while (Reserved(Cur(), K_static) || (IsKw(K_transitive) && T(1).kind == T_Ident)) Next();
      const uint32_t b = i_;
      if (Is(T_Ident)) {
        Next();
        while (Is(T_Dot) && T(1).kind == T_Ident) Next(), Next();
        Import m;
        m.kind = ImportKind::Side, m.module = Dotted(b, i_), m.moduleSpan = Between(toks_[b].pos, PrevEnd());
        m.span = Between(from, PrevEnd());
        if (bodies_) u_.refs.push_back({m.moduleSpan, RefKind::Import, (uint32_t)u_.imports.size()});
        u_.imports.push_back(m);
      }
    } else if (kw == K_exports || kw == K_opens || kw == K_uses || kw == K_provides) {
      Next();
      if (Is(T_Ident)) ParseTypeName();
      if (IsKw(K_to)) {
        while (!AtEnd() && !Is(T_Semi) && !Is(T_RBrace)) Next();
      } else if (IsKw(K_with)) {
        do {
          Next();
          if (Is(T_Ident)) ParseTypeName();
        } while (Is(T_Comma));
      }
    }
    if (!Eat(T_Semi)) SkipOne();
  }
  Eat(T_RBrace);
  EndDecl(d);
  D(d).body = Between(open, PrevEnd());
}

// ---------------------------------------------------------------- modifiers and annotations
void Parser::ParseAnnotation() {  // at '@'
  if (T(1).kw == K_Override && T(2).kind != T_Dot && parent_ != kNone) overrides_ = true;
  if (!annDepth_ && T(1).kind == T_Ident) NoteAnnotation();
  Within(
      [&] {
        i_ += 2;
        while (Is(T_Dot) && T(1).kind == T_Ident) i_ += 2;
        if (Is(T_LParen)) i_ = Behind(i_);
        i_ = std::min(i_, limit_);
      },
      [&] {
        const ExprId e = New(ExprKind::Attribute, Cur().pos);
        annDepth_++;
        Next();
        // (the name only: a '<' cannot follow)
        TypeId t = 0;
        while (Is(T_Ident)) {
          TypeId x = NewType(t ? TypeKind::Qualified : TypeKind::Name, t ? Ty(t).span.pos : Cur().pos);
          Ty(x).a = t, Ty(x).name = Cur().aux, Ty(x).nameSpan = SpanOf(Cur());
          AddRef(RefKind::Type, i_, x);
          Next();
          EndType(x);
          t = x;
          if (!Is(T_Dot) || T(1).kind != T_Ident) break;
          Next();
        }
        E(e).type = t;
        if (Eat(T_LParen)) {
          size_t base = scratch_.size();
          while (!AtEnd() && !Is(T_RParen)) {
            const uint32_t at = i_;
            ExprId v = 0;
            if (Is(T_Ident) && T(1).kind == T_Eq) {
              v = New(ExprKind::NamedArg, Cur().pos);
              E(v).name = Cur().aux, E(v).nameSpan = SpanOf(Cur());
              AddRef(RefKind::Expr, i_, v);
              Next(), Next();
              ExprId x = ParseAnnotationValue();
              E(v).a = x;
              End(v);
            } else {
              v = ParseAnnotationValue();
            }
            if (v) scratch_.push_back(v);
            if (i_ == at) {
              if (Is(T_RBrace) || Is(T_Semi)) break;
              SkipOne();
            } else if (!Eat(T_Comma) && !Is(T_RParen)) {
              Error();
              if (!CanStartExpr(i_) && !Is(T_At)) break;
            }
          }
          Expect(T_RParen);
          List l = Take(base);
          E(e).args = l;
        }
        last_ = End(e);
        annDepth_--;
      });
}

ExprId Parser::ParseAnnotationValue() {
  Deep deep(*this);
  if (deep.over) return SkipOne(), 0;
  if (Is(T_At) && T(1).kind == T_Ident) {
    last_ = 0;
    ParseAnnotation();
    return last_;
  }
  if (!Is(T_LBrace)) return ParseExpr(P_Cond);
  const ExprId e = New(ExprKind::Array, Cur().pos);
  size_t base = scratch_.size();
  Next();
  while (!AtEnd() && !Is(T_RBrace)) {
    const uint32_t at = i_;
    if (ExprId x = ParseAnnotationValue()) scratch_.push_back(x);
    if (i_ == at) break;
    if (!Eat(T_Comma)) break;
  }
  Expect(T_RBrace);
  List l = Take(base);
  E(e).args = l;
  return End(e);
}

bool Parser::IsModifier(uint32_t i) const {
  const Token& t = toks_[i];
  if (t.kind == T_Keyword) switch (t.kw) {
      case K_public: case K_private: case K_protected: case K_static: case K_final: case K_abstract: case K_native: case K_strictfp:
      case K_transient: case K_volatile: case K_synchronized: case K_default:
        return true;
      default: return false;
    }
  if (t.kind != T_Ident) return false;
  auto more = [&](uint32_t k) { return toks_[k].kind == T_Keyword || toks_[k].kind == T_At || (toks_[k].kind == T_Ident && toks_[k + 1].kind == T_Ident); };
  if (t.kw == K_sealed) return more(i + 1);
  if (t.kw == K_non) return toks_[i + 1].kind == T_Minus && toks_[i + 2].kw == K_sealed && Adjacent(i) && more(i + 3);
  return false;
}

Parser::Mods Parser::ParseModifiers() {
  Mods m;
  m.anns = (uint32_t)anns_.size();
  overrides_ = false;
  for (;;) {
    if (Is(T_At)) {
      if (T(1).kind != T_Ident) break;
      ParseAnnotation();
      continue;
    }
    if (!IsModifier(i_)) break;
    switch (Cur().kw) {
      case K_public: m.access = true; break;
      case K_private: m.flags |= F_Private, m.access = true; break;
      case K_protected: m.flags |= F_Protected, m.access = true; break;
      case K_static: m.flags |= F_Static; break;
      case K_final: m.flags |= F_Readonly; break;
      case K_abstract: m.flags |= F_Abstract; break;
      case K_default: m.dflt = true; break;
      case K_sealed: m.flags |= F_Sealed; break;
      case K_non: Next(), Next(); break;
    }
    Next();
  }
  if (overrides_) m.flags |= F_Override;
  m.annCount = (uint32_t)anns_.size() - m.anns;
  return m;
}

uint32_t Parser::FlagsFor(const TypeCtx* c, const Mods& m) const {
  uint32_t f = m.flags;
  if (!m.access && !(c && c->kind == DeclKind::Interface)) f |= F_Internal;
  if (m.dflt) f |= F_Virtual;
  return f;
}

uint8_t Parser::TypeKw(uint32_t i) const {
  const Token& t = toks_[i];
  if (t.kind == T_Keyword) return t.kw == K_class || t.kw == K_interface || t.kw == K_enum ? t.kw : 0;
  if (t.kind == T_At) return Reserved(toks_[i + 1], K_interface) ? K_at : 0;
  if (t.kind == T_Ident && t.kw == K_record && toks_[i + 1].kind == T_Ident && (toks_[i + 2].kind == T_LParen || toks_[i + 2].kind == T_Lt)) return K_record;
  return 0;
}

// ---------------------------------------------------------------- types
void Parser::ParseTypeParams() {  // at '<'
  Next();
  uint16_t n = 0;
  while (!AtEnd() && !Is(T_Gt)) {
    const uint32_t start = Cur().pos;
    while (Is(T_At) && T(1).kind == T_Ident) ParseAnnotation();
    if (!Is(T_Ident)) {
      Error();
      break;
    }
    DeclId d = NewDecl(DeclKind::TypeParam, 0, i_, start);
    D(d).paramIndex = n++;
    Next();
    if (Reserved(Cur(), K_extends)) {
      size_t base = scratch_.size();
      do {
        Next();
        if (TypeId t = ParseType()) scratch_.push_back(t);
        else break;
      } while (Is(T_Amp));
      List l = Take(base);
      D(d).bases = l;
    }
    EndDecl(d);
    if (!Eat(T_Comma)) break;
  }
  if (!Eat(T_Gt)) Error();
}

List Parser::TypeList() {
  size_t base = scratch_.size();
  do {
    Next();  // the keyword, or the comma
    if (!Is(T_Ident) && !Is(T_At)) {
      Error();
      break;
    }
    if (TypeId t = ParseType()) scratch_.push_back(t);
  } while (Is(T_Comma));
  return Take(base);
}

void Parser::ParseTypeDecl(uint8_t kw, uint32_t start, Span doc, Mods m, const TypeCtx* in) {
  Deep deep(*this);
  if (deep.over) return SkipOne();
  if (kw == K_at) Next();
  Next();
  if (!Is(T_Ident)) return Error();
  uint32_t flags = FlagsFor(in, m);
  DeclKind kind = DeclKind::Class;
  if (kw == K_interface) kind = DeclKind::Interface, flags |= F_Abstract;
  if (kw == K_at) kind = DeclKind::Interface, flags |= F_Abstract | F_Const;
  if (kw == K_enum) kind = DeclKind::Enum;
  if (kw == K_record) flags |= F_Record | F_Readonly;
  if (!in && fn_ != kNone) flags = (flags & ~F_Internal) | F_Local;
  else if (!in) flags |= F_Exported;
  if (in && (kw != K_class || in->kind == DeclKind::Interface)) flags |= F_Static;
  const DeclId parent = parent_;
  const DeclId d = NewDecl(kind, flags, i_, start);
  D(d).doc = doc;
  if (flags & F_Local) {
    D(d).visible.pos = D(d).nameSpan.pos;
    NoteLocal(d);
  }
  if (!in && !(flags & F_Local)) lastType_ = d;
  Note(d, m);
  TypeCtx c{d, D(d).name, kind, kw == K_record};
  Next();
  parent_ = d;
  if (Is(T_Lt)) ParseTypeParams();
  if (kw == K_record && Is(T_LParen)) ParseRecordHeader(c);
  size_t base = scratch_.size();
  for (;;) {
    if (Reserved(Cur(), K_extends) || Reserved(Cur(), K_implements)) {
      const bool ext = Cur().kw == K_extends;
      List l = TypeList();
      if (ext && kind == DeclKind::Class && l.count) D(d).type = u_.lists[l.first];
      for (uint32_t k = 0; k < l.count; k++) scratch_.push_back(u_.lists[l.first + k]);
    } else if (Is(T_Ident) && IsKw(K_permits)) {
      TypeList();
    } else {
      break;
    }
  }
  List l = Take(base);
  D(d).bases = l;
  if (Is(T_LBrace)) ParseBody(c);
  else Error();
  parent_ = parent;
  EndDecl(d);
}

void Parser::ParseBody(TypeCtx& c) {  // at '{'
  const uint32_t open = i_, start = Cur().pos;
  // (the end is where the brackets were paired: a '}' in front of that is one too many)
  const uint32_t z = std::min(toks_[open].flags & TF_Unmatched ? std::max(toks_[open].aux, open + 1) : toks_[open].aux, limit_);
  Next();
  const FnState s = EnterFn(kNone);
  parent_ = c.decl;
  if (c.kind == DeclKind::Enum) ParseEnumConstants(c.decl);
  while (i_ < z && !AtEnd() && !Cancelled()) {
    const uint32_t at = i_;
    if (Is(T_RBrace)) SkipOne();
    else ParseMember(c);
    if (i_ == at) SkipOne();
  }
  LeaveFn(s);
  if (i_ == z && !(toks_[open].flags & TF_Unmatched)) Next();
  D(c.decl).body = Between(start, PrevEnd());
}

void Parser::ParseEnumConstants(DeclId en) {
  while (!AtEnd() && !Is(T_RBrace)) {
    const uint32_t start = Cur().pos;
    const Span doc = DocAt(i_);
    if (Is(T_Semi)) {
      Next();
      return;
    }
    if (Is(T_Comma)) {
      Next();
      continue;
    }
    // (the ; is missing: "public ..." or "Type name" begins the members)
    uint32_t k = ScanAnnotations(i_);
    const Token& after = toks_[k + 1];
    if (toks_[k].kind != T_Ident || after.kind == T_Lt || (after.kind == T_Ident && !(after.flags & TF_NewLine))) return Error();
    while (Is(T_At)) ParseAnnotation();
    if (!Is(T_Ident)) return Error();
    const DeclId d = NewDecl(DeclKind::EnumMember, F_Static | F_Readonly | F_Const, i_, start);
    D(d).doc = doc;
    Next();
    if (Is(T_LParen)) {
      Within([&] { i_ = std::min(Behind(i_), limit_); },
             [&] {
               const ExprId e = New(ExprKind::New, Cur().pos);
               Next();
               List l = ParseArgs();
               E(e).args = l;
               End(e);
               D(d).init = e;
             });
    }
    if (Is(T_LBrace)) {
      TypeCtx c{d, 0, DeclKind::EnumMember, false};
      ParseBody(c);
      parent_ = en;
    }
    EndDecl(d);
    if (!Is(T_Comma) && !Is(T_Semi) && !Is(T_RBrace)) Error();
  }
}

void Parser::ParseRecordHeader(TypeCtx& c) {  // at '('
  // the canonical constructor
  const DeclId ctor = NewDecl(DeclKind::Constructor, F_Implicit | (D(c.decl).flags & (F_Private | F_Protected | F_Internal)), kNone, Cur().pos);
  D(ctor).name = c.name, D(ctor).nameSpan = D(c.decl).nameSpan;
  parent_ = ctor;
  const DeclId first = (DeclId)u_.decls.size();
  Next();
  ParseParams();
  const DeclId last = (DeclId)u_.decls.size();
  EndDecl(ctor);
  EndParams(first, D(ctor).span);
  parent_ = c.decl;
  for (DeclKind k : {DeclKind::Field, DeclKind::Method})
    for (DeclId p = first; p < last; p++) {
      if (D(p).kind != DeclKind::Param || D(p).parent != ctor || !D(p).name) continue;
      if (lombok_ && k == DeclKind::Field)
        for (size_t i = noted_.size(); i--;)
          if (noted_[i].decl == p) {
            LomNoted n = noted_[i];
            n.decl = (DeclId)u_.decls.size();
            noted_.push_back(n);
            break;
          }
      const DeclId d = NewDecl(k, F_Implicit | (k == DeclKind::Field ? F_Private | F_Readonly : F_Getter), kNone, D(p).span.pos);
      Decl &x = D(d), &from = D(p);
      x.name = from.name, x.nameSpan = from.nameSpan, x.span = from.span, x.type = from.type;
    }
}

// ---------------------------------------------------------------- members
void Parser::ImplicitClass() {
  if (implicit_ != kNone || lexed_.extraClosers && lastType_ != kNone) return;
  const DeclId d = NewDecl(DeclKind::Class, F_Implicit | F_Readonly, kNone, Cur().pos);
  std::wstring_view f = path_.substr(path_.find_last_of(L"\\/") + 1);
  f = f.substr(0, f.rfind(L'.'));
  string name;
  for (wchar_t w : f) name += w < 128 ? (char)w : '_';
  D(d).name = in_.Str(name);
  implicit_ = d;
}

void Parser::ParseMember(TypeCtx& c, bool file) {
  if (Eat(T_Semi)) return;
  const uint32_t start = Cur().pos, first = i_;
  const Span doc = DocAt(i_);
  if (Is(T_LBrace)) {
    if (file) return SkipOne();
    return InitBlock(start, false);
  }
  if (Reserved(Cur(), K_static) && T(1).kind == T_LBrace && !file) {
    Next();
    return InitBlock(start, true);
  }
  const Mods m = ParseModifiers();
  if (uint8_t kw = TypeKw(i_)) return ParseTypeDecl(kw, start, doc, m, file ? nullptr : &c);
  if (AtEnd()) return i_ > first ? Error() : void();

  const bool member = IsPrim(Cur()) || Is(T_Lt) || Is(T_Ident);
  if (!member) {
    if (i_ == first) return;  // the caller steps over it
    return Error();
  }
  // A method or a field at file level: the file is a class itself, or a '}' too many ended one.
  const DeclId outer = parent_;
  TypeCtx top;
  if (file) {
    const uint32_t k = Is(T_Lt) ? 1 : ScanType(i_).end;
    if (!k || (k > 1 && toks_[k].kind != T_Ident && !(Is(T_Ident) && T(1).kind == T_LParen))) return i_ == first ? void() : Error();
    ImplicitClass();
    const DeclId d = implicit_ != kNone ? implicit_ : lastType_;
    top = {d, D(d).name, D(d).kind, (D(d).flags & F_Record) != 0};
    parent_ = d;
  }
  TypeCtx& in = file ? top : c;
  uint32_t flags = FlagsFor(&in, m);
  const bool iface = in.kind == DeclKind::Interface;


  // <T> void f(): the function has to exist before its type parameters do
  DeclId fn = kNone;
  if (Is(T_Lt)) {
    fn = NewDecl(DeclKind::Method, flags, kNone, start);
    parent_ = fn;
    ParseTypeParams();
    while (Is(T_At) && T(1).kind == T_Ident) ParseAnnotation();
  }
  auto name = [&](DeclKind kind, TypeId type) {
    if (fn == kNone) {
      fn = NewDecl(kind, flags, i_, start);
    } else {
      D(fn).kind = kind, D(fn).name = Cur().aux, D(fn).nameSpan = SpanOf(Cur());
      AddRef(RefKind::Decl, i_, fn);
    }
    D(fn).type = type, D(fn).doc = doc;
    Next();
    parent_ = fn;
  };
  if (Is(T_Ident) && (T(1).kind == T_LParen || (in.record && T(1).kind == T_LBrace && Cur().aux == in.name))) {
    if (Cur().aux != in.name) {  // the result type is missing
      const Token& z = toks_[Behind(i_ + 1)];
      if (z.kind != T_LBrace && !Reserved(z, K_throws)) {
        parent_ = outer;
        return Error();
      }
      Error();
    }
    name(Cur().aux == in.name ? DeclKind::Constructor : DeclKind::Method, 0);
    if (Is(T_LBrace)) D(fn).flags |= F_Partial;  // its parameters are those of the record
  } else {
    const uint32_t tp = i_;
    const TypeId type = ParseType();
    if (Is(T_Ident) && T(1).kind == T_LParen) {
      name(DeclKind::Method, type);
      if (iface && !(flags & (F_Static | F_Private | F_Virtual))) D(fn).flags |= F_Abstract;
    } else if (Is(T_Ident) && fn == kNone) {
      if (iface) flags |= F_Static | F_Readonly;
      if ((flags & (F_Static | F_Readonly)) == (F_Static | F_Readonly)) flags |= F_Const;
      ParseFields(in, flags, type, start, doc, m);
      parent_ = outer;
      return;
    } else {
      Error();
      if (fn != kNone) {
        D(fn).flags |= F_Implicit;
        EndDecl(fn);
      }
      parent_ = outer;
      if (i_ == tp) SkipOne();
      return;
    }
  }
  if (iface && D(fn).flags & F_Internal) D(fn).flags &= ~F_Internal;
  if (m.annCount) Note(fn, m);
  const DeclId firstParam = (DeclId)u_.decls.size();
  if (Eat(T_LParen)) ParseParams();
  FunctionRest(fn, firstParam);
  parent_ = outer;
}

void Parser::ParseFields(const TypeCtx&, uint32_t flags, TypeId type, uint32_t start, Span doc, const Mods& m) {
  for (;;) {
    if (!Is(T_Ident)) {
      Error();
      break;
    }
    const DeclId d = NewDecl(DeclKind::Field, flags & ~F_Override, i_, start);
    D(d).doc = doc;
    Next();
    const TypeId t = Is(T_LBracket) ? ParseDims(type) : type;
    D(d).type = t;
    Note(d, m, Is(T_Eq));
    if (Eat(T_Eq)) {
      Within([&] { SkipInit(true); },
             [&] {
               const ExprId e = ParseInitValue();
               D(d).init = e;
             });
    }
    EndDecl(d);
    if (!Eat(T_Comma)) break;
    start = Cur().pos;
  }
  if (!Is(T_Semi)) {
    Error();
    // what follows on the line is not understood
    while (!AtEnd() && !Is(T_Semi) && !Is(T_RBrace) && !(Cur().flags & TF_NewLine) && !Is(T_LBrace)) SkipOne();
  }
  Eat(T_Semi);
}

// Behind the '(': <modifiers> <type> <name>, ... )
void Parser::ParseParams(ExprId lambda) {
  uint16_t n = 0;
  while (!AtEnd() && !Is(T_RParen)) {
    const uint32_t at = i_, start = Cur().pos;
    uint32_t flags = F_Local;
    Mods m;
    m.anns = (uint32_t)anns_.size();
    while (Is(T_At) || Reserved(Cur(), K_final)) {
      if (Is(T_At)) {
        if (T(1).kind != T_Ident) break;
        ParseAnnotation();
      } else {
        flags |= F_Readonly;
        Next();
      }
    }
    m.annCount = (uint32_t)anns_.size() - m.anns;
    TypeId type = 0;
    const bool inferred = lambda && (IsKw(K_var) || T(1).kind == T_Comma || T(1).kind == T_RParen);
    if (inferred) {
      if (IsKw(K_var) && T(1).kind == T_Ident) Next();
    } else {
      type = ParseType();
      while (Is(T_At) && T(1).kind == T_Ident) ParseAnnotation();
      if (Eat(T_Ellipsis)) {
        flags |= F_Rest;
        type = ArrayOf(type);
        if (type) EndType(type);
      }
    }
    if (Is(T_Ident) && T(1).kind != T_Dot) {
      const DeclId d = NewDecl(DeclKind::Param, flags, i_, start);
      Next();
      if (Is(T_LBracket)) type = ParseDims(type);
      D(d).type = type, D(d).paramIndex = n++;
      if (inferred) D(d).lambda = lambda;
      if (m.annCount) Note(d, m);
      EndDecl(d);
    } else if (Reserved(Cur(), K_this)) {  // the receiver: f(Outer this)
      Next();
    } else if (Is(T_Ident) && Reserved(T(2), K_this)) {
      Next(), Next(), Next();
    } else {
      Error();
      if (Is(T_LBrace) || Is(T_Semi) || Is(T_RBrace)) break;
    }
    if (Eat(T_Comma)) continue;
    if (Is(T_RParen)) break;
    if (Is(T_LBrace) || Is(T_Semi) || Is(T_RBrace)) break;
    Error();
    if (i_ == at || !(Is(T_Ident) || IsPrim(Cur()) || Is(T_At))) SkipOne();
  }
  Expect(T_RParen);
}

void Parser::EndParams(DeclId first, Span visible) {
  for (DeclId d = first; d < u_.decls.size(); d++)
    if (D(d).kind == DeclKind::Param && !D(d).visible.len) D(d).visible = visible;
}

Parser::FnState Parser::EnterFn(DeclId fn) {
  FnState s{parent_, fn_, rets_.size(), labels_.size(), yields_.size(), switches_};
  if (fn != kNone) parent_ = fn;
  fn_ = fn, switches_ = 0;
  return s;
}

void Parser::LeaveFn(const FnState& s) {
  for (size_t i = s.labels; i < labels_.size(); i++) {
    Decl& d = D(labels_[i]);
    if (!d.visible.len) d.visible = Between(d.span.pos, std::max(PrevEnd(), d.span.end()));
  }
  labels_.resize(s.labels);
  yields_.resize(std::min(yields_.size(), s.yields));
  if (fn_ != kNone && bodies_) {
    List l{(uint32_t)u_.lists.size(), (uint32_t)(rets_.size() - s.rets)};
    u_.lists.insert(u_.lists.end(), rets_.begin() + (ptrdiff_t)s.rets, rets_.end());
    D(fn_).returns = l;
  }
  rets_.resize(s.rets);
  parent_ = s.parent, fn_ = s.fn, switches_ = s.switches;
}

void Parser::FunctionRest(DeclId fn, DeclId firstParam) {
  if (Is(T_LBracket)) {  // int f()[]
    const TypeId t = ParseDims(D(fn).type);
    D(fn).type = t;
  }
  if (Reserved(Cur(), K_throws)) {
    List l = TypeList();
    D(fn).bases = l;
  }
  if (Reserved(Cur(), K_default)) {  // of an annotation's element
    Next();
    D(fn).flags |= F_Optional;
    Within([&] { SkipInit(false); },
           [&] {
             const ExprId e = ParseAnnotationValue();
             D(fn).init = e;
           });
  }
  if (Is(T_LBrace)) {
    const uint32_t start = Cur().pos;
    const FnState s = EnterFn(fn);
    Within([&] { i_ = std::min(Behind(i_), limit_); }, [&] { ParseBlock(); });
    LeaveFn(s);
    D(fn).body = Between(start, PrevEnd());
  } else {
    D(fn).flags |= F_NoBody;
    if (!Is(T_Semi)) Error();
    Eat(T_Semi);
  }
  EndDecl(fn);
  EndParams(firstParam, D(fn).span);
}

void Parser::InitBlock(uint32_t start, bool isStatic) {
  DeclId fn = kNone;
  const DeclId parent = parent_;
  if (bodies_) fn = NewDecl(DeclKind::Method, F_Local | F_Implicit | (isStatic ? F_Static : 0), kNone, start), parent_ = fn;
  const uint32_t open = Cur().pos;
  const FnState s = EnterFn(fn);
  Within([&] { i_ = std::min(Behind(i_), limit_); }, [&] { ParseBlock(); });
  LeaveFn(s);
  parent_ = parent;
  if (fn == kNone) return;
  D(fn).body = Between(open, PrevEnd());
  EndDecl(fn);
  D(fn).visible = D(fn).span;
}

}  // namespace lang::java
