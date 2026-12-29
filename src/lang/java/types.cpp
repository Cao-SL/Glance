// Java types: looking ahead for them, and parsing them.
#pragma optimize("s", on)
#include "parser.h"

namespace lang::java {

bool Parser::CanStartExpr(uint32_t i) const {
  const Token& t = toks_[i];
  switch (t.kind) {
    case T_Ident: case T_Number: case T_String: case T_Char: case T_LParen: case T_Bang: case T_Tilde: case T_PlusPlus:
    case T_MinusMinus: case T_Plus: case T_Minus:
      return true;
    case T_Keyword:
      switch (t.kw) {
        case K_this: case K_super: case K_new: case K_switch: case K_true: case K_false: case K_null: return true;
      }
      return IsPrimKw(t.kw);
  }
  return false;
}

uint32_t Parser::ScanAnnotations(uint32_t i) const {
  while (toks_[i].kind == T_At && toks_[i + 1].kind == T_Ident) {
    i += 2;
    while (toks_[i].kind == T_Dot && toks_[i + 1].kind == T_Ident) i += 2;
    if (toks_[i].kind == T_LParen) i = Behind(i);
  }
  return i;
}

Parser::Scan Parser::ScanType(uint32_t i) {
  Scan r;
  scan_.clear();
  bool want = true;    // a type has to come
  bool ident = false;  // the last thing was a name: '<' may follow
  auto fail = [&]() {
    // "a < b + c": the type ends in front of the '<'
    r.end = scan_.empty() || scan_[0] == i ? 0 : scan_[0];
    for (uint32_t o : scan_) toks_[o].flags |= TF_NotGeneric;
    scan_.clear();
    r.certain = r.generic = false;
    return r;
  };
  const uint32_t first = i;
  for (;; i++) {
    if (toks_[i].kind == T_At) i = ScanAnnotations(i);
    const Token& t = toks_[i];
    if (want) {
      r.generic = false;
      if (t.kind == T_Ident) {
        ident = true, want = false;
        continue;
      }
      if (IsPrim(t)) {
        r.certain |= scan_.empty(), ident = false, want = false;
        continue;
      }
      if (t.kind == T_Question && !scan_.empty()) {
        if (Reserved(toks_[i + 1], K_extends) || Reserved(toks_[i + 1], K_super)) i++;
        else ident = false, want = false;
        continue;
      }
      if (t.kind == T_Gt && i && !scan_.empty() && scan_.back() == i - 1) {  // <>
        toks_[i - 1].aux = i, toks_[i - 1].flags |= TF_Generic;
        scan_.pop_back();
        r.generic = true, ident = false, want = false;
        continue;
      }
      return fail();
    }
    switch (t.kind) {
      case T_Dot: {
        if (!ident && !r.generic) break;
        uint32_t k = ScanAnnotations(i + 1);
        if (toks_[k].kind != T_Ident) break;
        // "foo." on a line that is being written, and a statement on the next one
        if (scan_.empty() && (toks_[k].flags & TF_NewLine) && toks_[k + 1].kind == T_Ident) break;
        r.generic = false;
        if (scan_.empty()) r.dotted = true;
        ident = true, i = k;
        continue;
      }
      case T_Lt:
        if (!ident || t.flags & TF_NotGeneric) break;
        ident = false;
        if (t.flags & TF_Generic) {
          i = t.aux, r.generic = true;
          continue;
        }
        scan_.push_back(i);
        want = true;
        continue;
      case T_LBracket:
        if (toks_[i + 1].kind != T_RBracket) break;
        i++;
        r.certain |= scan_.empty(), r.generic = ident = false;
        continue;
    }
    if (scan_.empty()) {
      r.end = i > first ? i : 0;
      return r;
    }
    if (t.kind == T_Comma || t.kind == T_Amp) {
      want = true;
      continue;
    }
    if (t.kind != T_Gt) return fail();
    toks_[scan_.back()].aux = i;
    toks_[scan_.back()].flags |= TF_Generic;
    scan_.pop_back();
    r.generic = true, ident = false;
  }
}

bool Parser::TypeInExpr(uint32_t i) {
  uint32_t k = i;
  if (toks_[k].kind == T_Ident) {
    k++;
    while (toks_[k].kind == T_Dot && toks_[k + 1].kind == T_Ident) k += 2;
  } else {
    k++;
  }
  const uint8_t kind = toks_[k].kind;
  if (kind != T_Lt && !(kind == T_LBracket && toks_[k + 1].kind == T_RBracket)) return false;
  Scan s = ScanType(i);
  if (!s.end || (!s.certain && !s.generic)) return false;
  return toks_[s.end].kind == T_ColonColon || (toks_[s.end].kind == T_Dot && Reserved(toks_[s.end + 1], K_class));
}

// ---------------------------------------------------------------- parsing
TypeId Parser::NewType(TypeKind k, uint32_t start) {
  Type& t = u_.types.emplace_back();
  t.kind = k;
  t.span.pos = start;
  return (TypeId)u_.types.size() - 1;
}

TypeId Parser::ArrayOf(TypeId t) {
  if (!t) return 0;
  TypeId a = NewType(TypeKind::Array, Ty(t).span.pos);
  Ty(a).a = t;
  Ty(a).span = Ty(t).span;
  return a;
}

TypeId Parser::ParseDims(TypeId t) {
  for (;;) {
    if (Is(T_At)) {
      const uint8_t k = toks_[ScanAnnotations(i_)].kind;
      if (k != T_LBracket && k != T_Ellipsis) return t;
      while (Is(T_At)) ParseAnnotation();
    }
    if (!Is(T_LBracket) || T(1).kind != T_RBracket) return t;
    Next(), Next();
    t = ArrayOf(t);
    if (t) EndType(t);
  }
}

TypeId Parser::ParseType(bool arrays) {
  Deep deep(*this);
  if (deep.over) return Error(), 0;
  while (Is(T_At) && T(1).kind == T_Ident) ParseAnnotation();
  TypeId t = 0;
  if (IsPrim(Cur())) {
    t = NewType(TypeKind::Prim, Cur().pos);
    Ty(t).name = KwAtom(Cur().kw);
    Next();
    EndType(t);
  } else if (Is(T_Ident)) {
    t = ParseTypeName();
  } else {
    Error();
    return 0;
  }
  return arrays ? ParseDims(t) : t;
}

TypeId Parser::ParseTypeName() {
  TypeId left = 0;
  uint32_t start = Cur().pos;
  for (;;) {
    TypeId t = NewType(left ? TypeKind::Qualified : TypeKind::Name, start);
    Ty(t).a = left, Ty(t).name = Cur().aux, Ty(t).nameSpan = SpanOf(Cur());
    AddRef(RefKind::Type, i_, t);
    Next();
    if (Is(T_Lt) && !(Cur().flags & TF_NotGeneric)) {
      List l = ParseTypeArgs();
      Ty(t).args = l;
    }
    EndType(t);
    if (!Is(T_Dot)) return t;
    if (T(1).kind == T_At) {
      const uint32_t k = ScanAnnotations(i_ + 1);
      if (toks_[k].kind != T_Ident) return t;
      Next();
      while (Is(T_At)) ParseAnnotation();
      if (!Is(T_Ident)) return t;
    } else {
      if (T(1).kind != T_Ident) return t;
      Next();
    }
    left = t;
  }
}

List Parser::ParseTypeArgs() {  // at '<'
  size_t base = scratch_.size();
  Next();
  while (!AtEnd() && !Is(T_Gt)) {
    uint32_t at = i_;
    TypeId t = ParseTypeArg();
    if (t) scratch_.push_back(t);
    if (i_ == at || !Eat(T_Comma)) break;
  }
  if (!Eat(T_Gt)) Error();
  return Take(base);
}

TypeId Parser::ParseTypeArg() {
  while (Is(T_At) && T(1).kind == T_Ident) ParseAnnotation();
  if (!Is(T_Question)) return ParseType();
  TypeId w = NewType(TypeKind::Other, Cur().pos);
  Next();
  if (Reserved(Cur(), K_extends) || Reserved(Cur(), K_super)) {
    Ty(w).name = KwAtom(Cur().kw);
    Next();
    size_t base = scratch_.size();
    if (TypeId b = ParseType()) scratch_.push_back(b);
    List l = Take(base);
    Ty(w).args = l;
  }
  EndType(w);
  return w;
}

}  // namespace lang::java
