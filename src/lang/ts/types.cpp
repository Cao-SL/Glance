// Types (TypeScript, and the types in JSDoc comments).
#include "parser.h"

namespace lang::ts {

TypeId Parser::ParseType() {
  if (Deep()) return DeepSkip(), 0;
  if (t.t == tLt || (t.t == tLParen && FunctionTypeAhead()) || Is(kNew)) return FunctionType();
  if (Is(kAbstract)) {
    if (Tok k = Peek(); k.kw == kNew) return FunctionType();
  }
  uint32_t pos = t.pos;
  TypeId a = UnionType();
  if (st.noCond || t.nl || !Is(kExtends)) return a;
  // A extends B ? C : D. What "infer" declares is visible in C.
  Next();
  size_t m = tmp.size(), lm = lets.size();
  tmp.push_back(a);
  bool nc = st.noCond;
  st.noCond = true;
  tmp.push_back(ParseType());
  st.noCond = nc;
  uint32_t from = t.pos;
  Expect(tQuestion);
  tmp.push_back(ParseType());
  SetVisible(lets, lm, from, prevEnd);
  if (Expect(tColon)) tmp.push_back(ParseType());
  TypeId r = NewType(TypeKind::Other, pos);
  List l = TakeT(m);
  Atom w = quiet ? 0 : Intern("?");
  T(r).args = l, T(r).name = w;
  return EndT(r);
}

TypeId Parser::UnionType() {
  uint32_t pos = t.pos;
  Eat(tBitOr);
  TypeId a = IntersectionType();
  if (t.t != tBitOr) return a;
  size_t m = tmp.size();
  tmp.push_back(a);
  while (Eat(tBitOr)) tmp.push_back(t.t == tLParen && FunctionTypeAhead() ? FunctionType() : IntersectionType());
  TypeId r = NewType(TypeKind::Union, pos);
  List l = TakeT(m);
  T(r).args = l;
  return EndT(r);
}

TypeId Parser::IntersectionType() {
  uint32_t pos = t.pos;
  Eat(tBitAnd);
  TypeId a = OperatorType();
  if (t.t != tBitAnd) return a;
  size_t m = tmp.size();
  tmp.push_back(a);
  while (Eat(tBitAnd)) tmp.push_back(OperatorType());
  TypeId r = NewType(TypeKind::Intersection, pos);
  List l = TakeT(m);
  T(r).args = l;
  return EndT(r);
}

TypeId Parser::OperatorType() {
  if (Deep()) return DeepSkip(), 0;
  uint32_t pos = t.pos;
  if (t.t == tIdent && (t.kw == kKeyof || t.kw == kReadonly || t.kw == kUnique || t.kw == kInfer)) {
    Tok k = Peek();
    bool op = k.t == tIdent || k.t == tLParen || k.t == tLBrace || k.t == tLBrack || k.t == tStr || k.t == tTpl || k.t == tTplHead;
    if (op && !k.nl && !(k.kw == kExtends || k.kw == kIs)) {
      Kw w = t.kw;
      Next();
      if (w == kKeyof) {
        TypeId a = OperatorType(), r = NewType(TypeKind::KeyOf, pos);
        T(r).a = a;
        return EndT(r);
      }
      if (w == kInfer && t.t == tIdent) {  // infer U: a type parameter of the conditional type
        DeclId d = NewDecl(DeclKind::TypeParam, F_Local, t.pos);
        TypeId r = NewType(TypeKind::Name, t.pos);
        Name nm = TokName(t);
        SetName(d, nm);
        T(r).name = nm.a, T(r).nameSpan = nm.sp;
        Next();
        if (d != kNone) lets.push_back(d);
        EndT(r);
        if (Is(kExtends)) {  // infer U extends X, unless that is the condition of "infer U extends X ? A : B"
          State sv = Save();
          size_t nt = u.types.size(), nd = u.decls.size(), nl = u.lists.size(), nr = u.refs.size(), nm2 = u.imports.size(), nv = lets.size();
          inferTry++;
          Next();
          bool nc = st.noCond;
          st.noCond = true;
          TypeId c = ParseType();
          st.noCond = nc;
          if (--inferTry < 3 && !nc && t.t == tQuestion) {
            Restore(sv);
            u.types.resize(nt), u.decls.resize(nd), u.lists.resize(nl), u.refs.resize(nr), u.imports.resize(nm2), lets.resize(nv);
          } else if (c) {
            size_t m = tmp.size();
            tmp.push_back(c);
            List l = TakeT(m);
            D(d).bases = l;
          }
        }
        EndD(d);
        return r;
      }
      const TypeId r = OperatorType();  // readonly T[], unique symbol: as T, with a name
      if (r && ((w == kReadonly && (T(r).kind == TypeKind::Array || T(r).kind == TypeKind::Tuple)) || (w == kUnique && T(r).kind == TypeKind::Prim))) {
        Atom a = Intern(w == kUnique ? "unique symbol" : "readonly");
        T(r).name = a;
      }
      return r;
    }
  }
  return PostfixType();
}

TypeId Parser::PostfixType() {
  uint32_t pos = t.pos;
  TypeId a = PrimaryType();
  for (;;) {
    if (t.t == tLBrack && !t.nl) {
      Next();
      if (Eat(tRBrack)) {
        TypeId r = NewType(TypeKind::Array, pos);
        T(r).a = a;
        a = EndT(r);
        continue;
      }
      bool nc = st.noCond;
      st.noCond = false;
      TypeId b = ParseType();
      st.noCond = nc;
      Expect(tRBrack);
      TypeId r = NewType(TypeKind::Index, pos);
      T(r).a = a, T(r).b = b;
      a = EndT(r);
    } else if (docMode && (t.t == tBang || t.t == tEq || t.t == tQuestion)) {
      bool opt = t.t == tQuestion;
      if (opt && st.noCond) return a;
      Next();
      if (!opt) continue;
      TypeId r = NewType(TypeKind::Nullable, pos);
      T(r).a = a;
      a = EndT(r);
    } else if (t.t == tBang && !t.nl) {
      Next();
    } else {
      return a;
    }
  }
}

// Foo, a.b.Foo<T>
TypeId Parser::TypeName() {
  uint32_t pos = t.pos;
  TypeId r = NewType(TypeKind::Name, pos);
  Name nm;
  if (Is(kThis)) nm = {TextAtom(t.span()), t.span()};
  else nm = TokName(t), Ref(nm.sp, RefKind::Type, r);
  T(r).name = nm.a, T(r).nameSpan = nm.sp;
  Next();
  for (;;) {
    if (docMode && t.t == tDot && At(t.end) == '<') Next();  // Array.<T>
    if (!t.nl) SplitLt();
    if (t.t == tLt && !t.nl) {
      List l = TypeArgs();
      T(r).args = l;
    }
    EndT(r);
    if (t.t != tDot && !(docMode && t.t == tTilde)) return r;
    Next();
    if (t.t != tIdent || (t.nl && t.reserved())) return Err(), r;
    TypeId q = NewType(TypeKind::Qualified, pos);
    nm = TokName(t);
    Ref(nm.sp, RefKind::Type, q);
    T(q).a = r, T(q).name = nm.a, T(q).nameSpan = nm.sp;
    r = q;
    Next();
  }
}

List Parser::TypeArgs() {
  size_t m = tmp.size();
  bool nc = st.noCond;
  st.noCond = false;
  Next();
  while (t.t != tGt && t.t != tEof) {
    uint32_t at = t.pos;
    tmp.push_back(ParseType());
    if (!Eat(tComma) && t.t != tGt) {
      Err();
      if (t.pos == at || t.t == tSemi || t.t == tRBrace || t.t == tRParen) break;
    }
  }
  Expect(tGt);
  st.noCond = nc;
  return TakeT(m);
}

void Parser::TypeParams() {
  Next();
  for (uint16_t i = 0; t.t != tGt && t.t != tEof; i++) {
    uint32_t at = t.pos;
    while ((Is(kConst) || Is(kIn) || Is(kOut)) && Peek().t == tIdent) Next();
    if (t.t != tIdent) {
      Err();
      break;
    }
    DeclId d = NewDecl(DeclKind::TypeParam, 0, at);
    SetName(d, TokName(t));
    D(d).paramIndex = i;
    Next();
    if (Is(kExtends)) {
      Next();
      size_t m = tmp.size();
      tmp.push_back(ParseType());
      List l = TakeT(m);
      D(d).bases = l;
    }
    if (Eat(tEq)) {
      TypeId v = ParseType();
      D(d).type = v;
    }
    EndD(d);
    if (!Eat(tComma)) break;
  }
  Expect(tGt);
}

bool Parser::FunctionTypeAhead() {
  State sv = Save();
  Next();
  bool res = false, look = false;
  if (t.t == tRParen || t.t == tDots) res = true;
  else if (t.t == tLBrace || t.t == tLBrack) look = true;
  else if (t.t == tIdent) {
    Next();
    if (t.t == tColon || t.t == tComma || t.t == tEq) res = true;
    else if (t.t == tQuestion) Next(), res = t.t == tColon || t.t == tComma || t.t == tRParen;
    else if (t.t == tRParen) Next(), res = t.t == tArrow;
  }
  Restore(sv);
  if (look) {
    if (uint32_t end = ParenEnd()) p = end, Lex(), res = t.t == tArrow;
    Restore(sv);
  }
  return res;
}

// (a: A) => R, <T>(a: A) => R, new (a: A) => R. The parameters are declarations of their own, below a nameless
// Function; a stub only has it for a generic one (its type parameters are needed to read the types).
TypeId Parser::FunctionType() {
  uint32_t pos = t.pos;
  const bool abs = Is(kAbstract);
  if (abs) Next();
  const bool ctor = Is(kNew);
  if (ctor) Next();
  TypeId r = NewType(TypeKind::Function, pos);
  if (ctor && r) {
    const Atom w = Intern("new");
    T(r).name = w;
  }
  const bool params = t.t == tLt || (t.t == tLParen && Peek().t != tRParen);
  DeclId d = params ? NewDecl(DeclKind::Function, F_NoBody | F_Local | F_Implicit | (abs ? F_Abstract : 0), pos) : kNone;
  T(r).decl = d;
  Ctx sv = st;
  if (d != kNone) st.owner = d;
  st.noCond = false;
  if (t.t == tLt) TypeParams();
  size_t vm = vars.size(), m = tmp.size();
  if (t.t == tLParen) {
    FnOpt o;
    o.sig = true;
    Params(d, o, tags.size(), true);
  } else {
    Err();
  }
  List l = TakeT(m);
  T(r).args = l;
  st.noCond = sv.noCond;
  if (Expect(tArrow)) {
    TypeId a = ReturnType();
    T(r).a = a, D(d).type = a;
  }
  st = sv;
  EndD(d);
  SetVisible(vars, vm, pos, prevEnd);
  return EndT(r);
}

// A type, or a predicate: x is T, asserts x, asserts x is T, this is T. 
TypeId Parser::ReturnType() {
  uint32_t pos = t.pos;
  Tok k;
  bool asserts = Is(kAsserts) && (k = Peek(), k.t == tIdent && !k.nl && k.kw != kIs && k.kw != kExtends);
  if (!asserts && !(t.t == tIdent && (k = Peek(), k.kw == kIs && !k.nl))) return ParseType();
  if (asserts) Next();
  const TypeId r = NewType(TypeKind::Predicate, pos);
  const bool self = Is(kThis);
  const Name w = self ? Name{TextAtom(t.span()), t.span()} : TokName(t);
  T(r).name = w.a, T(r).nameSpan = w.sp;
  if (!self && r) Ref(w.sp, RefKind::Type, r);
  Next();
  if (Is(kIs) && !t.nl) {
    Next();
    const TypeId a = ParseType();
    T(r).a = a;
  }
  return EndT(r);
}

// import("m"), import("m").A.B<T>
TypeId Parser::ImportType() {
  uint32_t pos = t.pos;
  Next();
  TypeId lit = NewType(TypeKind::Other, pos);
  if (Expect(tLParen)) {
    if (t.t == tStr) {
      const Atom a = StrAtom(t);
      const bool closed = t.end - t.pos >= 2 && s[t.end - 1] == s[t.pos];
      if (a && closed) {
        T(lit).kind = TypeKind::Import, T(lit).name = a, T(lit).nameSpan = t.span();
        if (lit) Ref(t.span(), RefKind::Type, lit);
      }
      uint32_t i = ReqModule(pos, true, !(a && closed));
      if (i != kNone) u.imports[i].flags |= I_TypeOnly;
      Next();
      if (Eat(tComma) && t.t == tLBrace) Skip(true);
    } else if (t.t != tRParen) {
      ParseType();
    }
    Expect(tRParen);
  }
  EndT(lit);
  TypeId r = lit;
  while (t.t == tDot) {
    Next();
    if (t.t != tIdent) {
      Err();
      break;
    }
    TypeId q = NewType(TypeKind::Qualified, pos);
    Name nm = TokName(t);
    Ref(nm.sp, RefKind::Type, q);
    T(q).a = r, T(q).name = nm.a, T(q).nameSpan = nm.sp;
    Next();
    r = q;
    if (!t.nl) SplitLt();
    if (t.t == tLt && !t.nl) {
      List l = TypeArgs();
      T(r).args = l;
    }
    EndT(r);
  }
  return r;
}

TypeId Parser::TemplateType() {
  uint32_t pos = t.pos;
  if (t.t == tTpl) {
    TypeId r = NewType(TypeKind::Literal, pos);
    if (t.end - t.pos <= 256) {
      Atom a = TextAtom(t.span());
      T(r).name = a;
    }
    Next();
    return EndT(r);
  }
  size_t m = tmp.size();
  string text;  // with a \1 for each hole
  uint32_t from = t.pos + 1;
  while (t.t == tTplHead) {
    if (!quiet && text.size() < 256) text.append(s + from, t.end - 2 > from ? t.end - 2 - from : 0), text += '\1';
    Next();
    tmp.push_back(ParseType());
    while (t.t != tRBrace && t.t != tEof) Err(), Next();
    if (t.t == tEof) break;
    from = t.pos + 1;
    TemplateNext();
  }
  if (t.t == tTpl) {
    if (!quiet && text.size() < 256) text.append(s + from, t.end - 1 > from ? t.end - 1 - from : 0);
    Next();
  }
  TypeId r = NewType(TypeKind::Other, pos);
  List l = TakeT(m);
  Atom w = quiet ? 0 : Intern("`" + text);
  T(r).args = l, T(r).name = w;
  return EndT(r);
}

TypeId Parser::TupleType() {
  uint32_t pos = t.pos;
  size_t m = tmp.size();
  Next();
  while (t.t != tRBrack && t.t != tEof) {
    uint32_t at = t.pos;
    bool rest = Eat(tDots), named = false;
    TypeId label = 0;
    if (t.t == tIdent) {  // name: T, name?: T
      Tok k = Peek();
      bool lab = k.t == tColon;
      if (k.t == tQuestion) {
        State sv = Save();
        Next(), Next();
        lab = t.t == tColon;
        Restore(sv);
      }
      if (lab) {
        named = true;
        label = NewType(TypeKind::Named, t.pos);
        Name nm = TokName(t);
        T(label).name = nm.a, T(label).nameSpan = nm.sp;
        Ref(nm.sp, RefKind::Type, label);
        Next();
        bool opt = Eat(tQuestion);
        Next();
        const uint32_t from = t.pos;
        TypeId e = ParseType();
        if (opt) {
          TypeId q = NewType(TypeKind::Nullable, from);
          T(q).a = e;
          e = EndT(q);
        }
        T(label).a = e;
        tmp.push_back(EndT(label));
      }
    }
    if (!named) {
      TypeId e = ParseType();
      if (t.t == tQuestion) {
        Next();
        TypeId q = NewType(TypeKind::Nullable, at);
        T(q).a = e;
        e = EndT(q);
      }
      tmp.push_back(e);
    }
    if (rest) {  // ...T: not an element but any number of them
      size_t m2 = tmp.size() - 1;
      TypeId q = NewType(TypeKind::Other, at);
      List l = TakeT(m2);
      Atom w = quiet ? 0 : Intern("...");
      T(q).args = l, T(q).name = w;
      tmp.push_back(EndT(q));
    }
    if (!Eat(tComma) && t.t != tRBrack) {
      Err();
      if (t.pos == at) break;
    }
  }
  Expect(tRBrack);
  TypeId r = NewType(TypeKind::Tuple, pos);
  List l = TakeT(m);
  T(r).args = l;
  return EndT(r);
}

// { members }, or a mapped type { [K in T as N]?: V }
TypeId Parser::BraceType() {
  uint32_t pos = t.pos;
  State sv = Save();
  Next();
  while (t.t == tPlus || t.t == tMinus || Is(kReadonly)) Next();
  bool mapped = false;
  if (t.t == tLBrack) {
    Next();
    if (t.t == tIdent) Next(), mapped = Is(kIn);
  }
  if (!mapped) {
    Restore(sv);
    TypeId r = NewType(TypeKind::Object, pos);
    DeclId d = NewDecl(DeclKind::Object, F_NoBody, pos);
    T(r).decl = d;
    ObjectMembers(d);
    To(D(d).body = {pos, 0}, prevEnd);
    EndD(d);
    return EndT(r);
  }
  Restore(sv);
  Next();
  string how = "in";
  while (t.t != tLBrack) {
    if (t.t == tMinus) how += '-';
    else if (Is(kReadonly)) how += 'r';
    Next();
  }
  Next();
  size_t m = tmp.size(), lm = lets.size();
  DeclId k = NewDecl(DeclKind::TypeParam, F_Local, t.pos);
  SetName(k, TokName(t));
  if (k != kNone) lets.push_back(k);
  Next(), Next();
  TypeId keys = ParseType();
  tmp.push_back(keys);
  size_t m2 = tmp.size();
  tmp.push_back(keys);
  List b = TakeT(m2);
  D(k).bases = b;
  EndD(k);
  if (Is(kAs)) Next(), tmp.push_back(ParseType());
  Expect(tRBrack);
  while (t.t == tPlus || t.t == tMinus || t.t == tQuestion) {
    if (t.t != tPlus) how += t.t == tMinus ? '-' : '?';
    Next();
  }
  if (Eat(tColon)) tmp.push_back(ParseType());
  while (t.t == tSemi || t.t == tComma) Next();
  if (!Expect(tRBrace)) {
    int left = 200;
    while (t.t != tRBrace && t.t != tEof && t.t != tSemi && left--) Next();
    Eat(tRBrace);
  }
  SetVisible(lets, lm, pos, prevEnd);
  TypeId r = NewType(TypeKind::Other, pos);
  List l = TakeT(m);
  Atom w = quiet ? 0 : Intern(how);
  T(r).args = l, T(r).name = w;
  return EndT(r);
}

TypeId Parser::PrimaryType() {
  uint32_t pos = t.pos;
  auto simple = [&](TypeKind k) {
    TypeId r = NewType(k, pos);
    if (t.end - pos <= 256) {
      Atom a = quiet ? 0 : TextAtom({pos, t.end - pos});
      T(r).name = a;
    }
    Next();
    return EndT(r);
  };
  switch (t.t) {
    case tLParen: {
      Next();
      bool nc = st.noCond;
      st.noCond = false;
      TypeId a = ParseType();
      while (docMode && Eat(tComma)) ParseType();
      st.noCond = nc;
      Expect(tRParen);
      return a;
    }
    case tLBrack: return TupleType();
    case tLBrace: return BraceType();
    case tStr: case tNum: return simple(TypeKind::Literal);
    case tMinus:
      Next();
      if (t.t == tNum) return simple(TypeKind::Literal);
      return Err(), 0;
    case tTpl: case tTplHead: return TemplateType();
    case tLt: return FunctionType();
    case tStar:
      if (docMode) {
        TypeId r = NewType(TypeKind::Prim, pos);
        Atom a = Intern("any");
        T(r).name = a;
        Next();
        return EndT(r);
      }
      break;
    case tBang: case tQuestion: case tDots:
      if (docMode) {  // !T, ?T, ...T
        Tk k = t.t;
        Next();
        if (k == tQuestion && (t.t == tEof || t.t == tComma || t.t == tGt || t.t == tRParen)) return 0;
        if (Deep()) return DeepSkip(), 0;
        TypeId a = PostfixType();
        if (k == tBang) return a;
        TypeId r = NewType(k == tDots ? TypeKind::Array : TypeKind::Nullable, pos);
        T(r).a = a;
        return EndT(r);
      }
      break;
    case tIdent: {
      switch (t.kw) {
        case kAny: case kBigint: case kBoolean: case kNever: case kNumber: case kObject: case kString: case kSymbol:
        case kUndefined: case kUnknown:
          if (Peek().t == tDot) return TypeName();
          [[fallthrough]];
        case kVoid: case kNull: case kThis:
          return simple(TypeKind::Prim);
        case kTrue: case kFalse: return simple(TypeKind::Literal);
        case kTypeof: {
          Next();
          TypeId a = 0;
          if (Is(kImport)) {
            a = ImportType();
          } else if (t.t == tIdent && (!t.reserved() || t.kw == kThis)) {
            a = TypeName();
          } else {
            return Err(), 0;
          }
          TypeId r = NewType(TypeKind::TypeOf, pos);
          T(r).a = a;
          return EndT(r);
        }
        case kImport: return ImportType();
        case kFunction:
          if (docMode && Peek().t == tLParen) {  // function(A, B): R
            Next(), Next();
            size_t m = tmp.size();
            while (t.t != tRParen && t.t != tEof) {
              uint32_t at = t.pos;
              if (t.t == tIdent && (t.kw == kNew || t.kw == kThis) && Peek().t == tColon) Next(), Next(), ParseType();
              else tmp.push_back(ParseType());
              if (!Eat(tComma) && t.pos == at) break;
            }
            Expect(tRParen);
            TypeId a = Eat(tColon) ? ParseType() : 0, r = NewType(TypeKind::Function, pos);
            List l = TakeT(m);
            T(r).args = l, T(r).a = a;
            return EndT(r);
          }
          break;
        default: break;
      }
      if (t.reserved() && !(docMode && t.kw == kFunction)) break;
      return TypeName();
    }
    default: break;
  }
  Err();
  return 0;
}

// { members } of an interface or an object type.
void Parser::ObjectMembers(DeclId d) {
  Ctx sv = st;
  if (d != kNone) st.owner = d;
  st.noCond = false;
  Next();
  const uint32_t amb = st.ambient ? F_Ambient : 0;
  while (t.t != tRBrace && t.t != tEof) {
    uint32_t at = t.pos;
    Span doc{t.docPos, t.docEnd ? t.docEnd - t.docPos : 0};
    uint32_t fl = F_NoBody | amb;
    if (t.t == tSemi || t.t == tComma) {
      Next();
      continue;
    }
    FnOpt o;
    o.sig = true;
    if (t.t == tLParen || t.t == tLt || (Is(kNew) && (Peek().t == tLParen || Peek().t == tLt))) {  // call / construct signature
      bool ctor = Is(kNew);
      if (ctor) Next();
      DeclId m = NewDecl(ctor ? DeclKind::Constructor : DeclKind::Method, fl, at);
      D(m).doc = doc;
      FnRest(m, at, o);
    } else {
      DeclKind kind = DeclKind::Field;
      while (t.t == tIdent && (t.kw == kReadonly || t.kw == kGet || t.kw == kSet || t.kw == kPublic || t.kw == kPrivate ||
                               t.kw == kProtected || t.kw == kStatic || t.kw == kExport) && ModifierHere()) {
        if (t.kw == kReadonly) fl |= F_Readonly;
        else if (t.kw == kGet) fl |= F_Getter, kind = DeclKind::Property;
        else if (t.kw == kSet) fl |= F_Setter, kind = DeclKind::Property;
        Next();
      }
      bool index = false;
      if (t.t == tLBrack) {
        State s2 = Save();
        Next();
        if (t.t == tIdent) Next(), index = t.t == tColon;
        Restore(s2);
      }
      if (index) {
        DeclId m = NewDecl(DeclKind::Indexer, fl, at);
        D(m).doc = doc;
        DeclId own = st.owner;
        if (m != kNone) st.owner = m;
        Next();
        DeclId q = NewDecl(DeclKind::Param, F_Local, t.pos);
        SetName(q, TokName(t));
        Next(), Next();
        TypeId k = ParseType();
        D(q).type = k;
        EndD(q);
        Expect(tRBrack);
        Eat(tQuestion);
        if (Eat(tColon)) {
          TypeId v = ParseType();
          D(m).type = v;
        }
        st.owner = own;
        EndD(m);
        if (q != kNone) D(q).visible = {at, prevEnd - at};
      } else {
        DeclId m = NewDecl(kind, fl, at);
        Name nm = MemberName();
        SetName(m, nm);
        D(m).doc = doc;
        if (Eat(tQuestion)) D(m).flags |= F_Optional;
        if (t.t == tLParen || t.t == tLt) {
          if (kind == DeclKind::Field) D(m).kind = DeclKind::Method;
          FnRest(m, at, o);
        } else if (Eat(tColon)) {
          DeclId own = st.owner;
          if (m != kNone) st.owner = m;
          TypeId v = ParseType();
          st.owner = own;
          D(m).type = v;
          EndD(m);
        } else {
          EndD(m);
        }
      }
    }
    if (t.t == tSemi || t.t == tComma) {
      Next();
    } else if (t.t != tRBrace && !t.nl) {
      Err();
      if (t.pos == at) Next();
    } else if (t.pos == at && t.t != tRBrace) {
      Err();
      Next();
    }
  }
  st = sv;
  Expect(tRBrace);
}

}  // namespace lang::ts
