// C# types: looking ahead for them, and parsing them.
#include "parser.h"

namespace lang::cs {

static bool PrimType(const Token& t) {
  return t.kind == T_Keyword ? IsPrimKw(t.kw) : t.kw == K_dynamic || t.kw == K_nint || t.kw == K_nuint;
}

bool Parser::CanStartExpr(uint32_t i) const {
  const Token& t = toks_[i];
  switch (t.kind) {
    case T_Ident:
      if (query_ && QueryKw(i)) return false;
      if (pattern_ && (t.kw == K_and || t.kw == K_or || t.kw == K_when)) return false;
      return true;
    case T_Number: case T_String: case T_Char: case T_InterpStart: case T_LParen: case T_LBracket: case T_Bang:
    case T_Tilde: case T_PlusPlus: case T_MinusMinus: case T_Plus: case T_Minus: case T_Star: case T_Amp: case T_Caret:
    case T_DotDot:
      return true;
    case T_Keyword:
      switch (t.kw) {
        case K_base: case K_checked: case K_default: case K_delegate: case K_false: case K_new: case K_null:
        case K_sizeof: case K_stackalloc: case K_static: case K_this: case K_throw: case K_true: case K_typeof:
        case K_unchecked: case K_ref: case K___arglist: case K___makeref: case K___reftype: case K___refvalue:
          return true;
      }
      return IsPrimKw(t.kw);
  }
  return false;
}

Parser::Scan Parser::ScanType(uint32_t i) {
  Scan r;
  scan_.clear();
  enum { WantType, AfterType, AfterName } st = WantType;
  bool ident = false;  // the last thing was a name: '<' may follow
  auto fail = [&]() {
    uint32_t outer = scan_.empty() ? kNone : scan_[0].tok;
    for (ScanOpen& o : scan_) {
      Token& t = toks_[o.tok];
      if (t.kind == T_Lt) t.flags |= TF_NotGeneric;
      else if (t.kind == T_LParen) t.flags |= TF_NotTuple;
    }
    scan_.clear();
    // "a < b + c": the type ends in front of the '<'
    r.end = outer != kNone && toks_[outer].kind == T_Lt && outer != i ? outer : 0;
    r.pointer = r.nullable = r.generic = r.certain = false;
    return r;
  };
  for (;; i++) {
    const Token& t = toks_[i];
    if (st == WantType) {
      r.pointer = r.nullable = r.generic = false;
      if (t.kind == T_Ident) {
        ident = true, st = AfterType;
        if (!scan_.empty()) scan_.back().items++;
        continue;
      }
      if (t.kind == T_Keyword) {
        if (IsPrimKw(t.kw)) {
          r.certain = true, ident = false, st = AfterType;
          if (!scan_.empty()) scan_.back().items++;
          continue;
        }
        if (!scan_.empty() && (t.kw == K_ref || t.kw == K_out || t.kw == K_in || t.kw == K_readonly)) continue;
        if (t.kw == K_delegate && toks_[i + 1].kind == T_Star) {
          uint32_t k = i + 2;
          if (toks_[k].kw == K_managed || toks_[k].kw == K_unmanaged) {
            k++;
            if (toks_[k].kind == T_LBracket) k = Behind(k);
          }
          if (toks_[k].kind != T_Lt) return fail();
          r.certain = true;
          if (toks_[k].flags & TF_NotGeneric) return r.end = 0, scan_.empty() ? r : fail();
          if (!scan_.empty()) scan_.back().items++;
          scan_.push_back({k, 0});
          i = k;
          continue;
        }
        return fail();
      }
      if (t.kind == T_LParen && !(t.flags & TF_NotTuple)) {
        if (!scan_.empty()) scan_.back().items++;
        if (t.flags & TF_Tuple) {
          r.certain = true, ident = false, st = AfterType;
          i = t.aux;
          continue;
        }
        scan_.push_back({i, 0});
        continue;
      }
      // A<> and A<,>: unbound
      if ((t.kind == T_Comma || t.kind == T_Gt) && !scan_.empty() && scan_.back().items == 0 && toks_[scan_.back().tok].kind == T_Lt) {
        if (t.kind == T_Comma) continue;
        toks_[scan_.back().tok].aux = i;
        toks_[scan_.back().tok].flags |= TF_Generic;
        scan_.pop_back();
        r.certain = true, r.generic = true, ident = false, st = AfterType;
        continue;
      }
      return fail();
    }
    if (st == AfterName) {  // behind the name of a tuple element
      if (t.kind != T_Comma && t.kind != T_RParen) return fail();
    } else {
      switch (t.kind) {
        case T_Dot:
        case T_ColonColon:
          if (!ident && !r.generic) break;
          if (toks_[i + 1].kind != T_Ident) break;
          // "foo." on a line that is being written, and a statement on the next one
          if (scan_.empty() && (toks_[i + 1].flags & TF_NewLine) && toks_[i + 2].kind == T_Ident) break;
          r.generic = r.pointer = r.nullable = false;
          if (scan_.empty()) r.dotted = true;
          ident = true, i++;
          continue;
        case T_Lt:
          if (!ident) break;
          if (t.flags & TF_NotGeneric) break;
          ident = false;
          if (t.flags & TF_Generic) {
            i = t.aux, r.generic = true;
            continue;
          }
          scan_.push_back({i, 0});
          st = WantType;
          continue;
        case T_Question:
          if (r.nullable) break;
          r.nullable = true, r.pointer = r.generic = ident = false;
          if (!scan_.empty()) r.certain = true;
          continue;
        case T_Star:
          r.pointer = true, r.nullable = r.generic = ident = false;
          continue;
        case T_LBracket:
          if (!IsRank(i)) break;
          i++;
          while (toks_[i].kind == T_Comma) i++;
          if (toks_[i].kind != T_RBracket) return fail();
          r.certain = true, r.pointer = r.nullable = r.generic = ident = false;
          continue;
      }
      if (scan_.empty()) {
        r.end = i;
        return r;
      }
    }
    // inside brackets: what separates or ends the items
    ScanOpen& o = scan_.back();
    bool tuple = toks_[o.tok].kind == T_LParen;
    if (t.kind == T_Comma) {
      st = WantType;
      continue;
    }
    if (tuple && st == AfterType && t.kind == T_Ident) {
      st = AfterName;
      continue;
    }
    if (tuple ? t.kind != T_RParen || o.items < 2 : t.kind != T_Gt) return fail();
    if (!tuple) toks_[o.tok].aux = i;
    toks_[o.tok].flags |= tuple ? TF_Tuple : TF_Generic;
    scan_.pop_back();
    if (tuple) r.certain = true;
    r.generic = !tuple, r.pointer = r.nullable = false, ident = false;
    st = AfterType;
  }
}

// The rule of the language (C# specification, 6.2.5): "a < b, c > d" is generic when what follows the '>' could not
// continue an expression.
bool Parser::IsTypeArgs(uint32_t lt) {
  Token& t = toks_[lt];
  if (t.flags & TF_NotGeneric) return false;
  if (!(t.flags & TF_Generic)) ScanType(lt - 1);
  if (!(t.flags & TF_Generic)) return false;
  switch (toks_[t.aux + 1].kind) {
    case T_LParen: case T_RParen: case T_RBracket: case T_RBrace: case T_Colon: case T_Semi: case T_Comma: case T_Dot:
    case T_Question: case T_EqEq: case T_NotEq: case T_Bar: case T_Caret: case T_AndAnd: case T_OrOr: case T_Amp:
    case T_LBracket: case T_LBrace: case T_QDot: case T_FatArrow: case T_HoleClose: case T_Format: case T_End: case T_Gt:
    case T_Coalesce: case T_ColonColon: case T_Bang: case T_DotDot:
      return true;
    case T_Keyword: {
      uint8_t k = toks_[t.aux + 1].kw;
      return k == K_is || k == K_as || k == K_switch;
    }
  }
  // "a < int > b": a keyword settles it
  const Token& f = toks_[lt + 1];
  return PrimType(f) && f.kind == T_Keyword;
}

// ---------------------------------------------------------------- parsing
TypeId Parser::NewType(TypeKind k, uint32_t start) {
  Type& t = u_.types.emplace_back();
  t.kind = k;
  t.span.pos = start;
  return (TypeId)u_.types.size() - 1;
}

List Parser::ParseTypeArgs() {  // at '<'
  size_t base = scratch_.size();
  Next();
  bool empty = Is(T_Comma) || Is(T_Gt);
  while (!AtEnd()) {
    if (empty) {
      scratch_.push_back(0);  // A<,>
    } else {
      if (Is(T_LBracket) && !IsRank(i_)) ParseAttributes();
      uint32_t at = i_;
      TypeId t = ParseType();
      if (i_ == at) break;
      scratch_.push_back(t);
    }
    if (!Eat(T_Comma)) break;
  }
  Expect(T_Gt);
  return Take(base);
}

TypeId Parser::ParseTypeName(uint32_t stopDot) {
  TypeId left = 0;
  uint32_t start = Cur().pos;
  for (;;) {
    if (!Is(T_Ident)) {
      Error();
      break;
    }
    uint32_t tok = i_;
    Next();
    TypeId t = NewType(left ? TypeKind::Qualified : TypeKind::Name, start);
    Type& ty = Ty(t);
    ty.a = left, ty.name = toks_[tok].aux, ty.nameSpan = SpanOf(toks_[tok]);
    AddRef(RefKind::Type, tok, t);
    if (Is(T_Lt)) {
      List l = ParseTypeArgs();
      Ty(t).args = l;
    }
    EndType(t);
    left = t;
    if ((!Is(T_Dot) && !Is(T_ColonColon)) || i_ == stopDot) break;
    // "Foo." at the end of a line that is being written: the next line is not a part of it
    if (T(1).kind == T_Ident && (T(1).flags & TF_NewLine) && T(2).kind == T_Ident) {
      Next();
      Error();
      break;
    }
    Next();
  }
  return left;
}

TypeId Parser::ParseTupleType() {
  TypeId tup = NewType(TypeKind::Tuple, Cur().pos);
  size_t base = scratch_.size();
  Next();
  while (!AtEnd() && !Is(T_RParen)) {
    uint32_t at = i_, start = Cur().pos;
    TypeId t = ParseType();
    if (i_ == at) break;
    if (Is(T_Ident)) {
      TypeId el = NewType(TypeKind::Named, start);
      Ty(el).name = Cur().aux, Ty(el).nameSpan = SpanOf(Cur()), Ty(el).a = t;
      AddRef(RefKind::Type, i_, el);
      Next();
      EndType(el);
      t = el;
    }
    scratch_.push_back(t);
    if (!Eat(T_Comma)) break;
  }
  Expect(T_RParen);
  List l = Take(base);
  Ty(tup).args = l;
  EndType(tup);
  return tup;
}

TypeId Parser::ParseFnPtr() {  // delegate* unmanaged[Cdecl]<A, B, R>
  TypeId f = NewType(TypeKind::Function, Cur().pos);
  Next(), Next();
  if (IsKw(K_managed) || IsKw(K_unmanaged)) {
    Next();
    if (Is(T_LBracket)) {
      uint32_t z = Behind(i_);
      if (bodies_) {  // the calling conventions are type names
        for (Next(); i_ < z && i_ < limit_; Next())
          if (Is(T_Ident)) {
            TypeId t = NewType(TypeKind::Name, Cur().pos);
            Ty(t).name = Cur().aux, Ty(t).nameSpan = Ty(t).span = SpanOf(Cur());
            AddRef(RefKind::Type, i_, t);
          }
      }
      i_ = std::min(z, limit_);
    }
  }
  if (Is(T_Lt)) {
    size_t base = scratch_.size();
    Next();
    while (!AtEnd()) {
      while (IsKw(K_in) || IsKw(K_out) || IsKw(K_scoped)) Next();
      uint32_t at = i_;
      TypeId t = ParseType();
      if (i_ == at) break;
      scratch_.push_back(t);
      if (!Eat(T_Comma)) break;
    }
    Expect(T_Gt);
    if (scratch_.size() > base) Ty(f).a = scratch_.back(), scratch_.pop_back();
    List l = Take(base);
    Ty(f).args = l;
  } else {
    Error();
  }
  EndType(f);
  return f;
}

// Returns 0 for "var" and for what is no type; the latter leaves i_ where it was.
TypeId Parser::ParseType(TypeMode m) {
  Deep deep(*this);
  if (deep.over) return Error(), 0;
  const Token& t = Cur();
  uint32_t start = t.pos;
  TypeId ty = 0;
  if (t.kind == T_Keyword && t.kw == K_ref) {
    Next();
    if (Reserved(Cur(), K_readonly)) Next();
    TypeId r = NewType(TypeKind::Ref, start), a = ParseType(m);
    Ty(r).a = a;
    EndType(r);
    return r;
  }
  if (PrimType(t) && !(t.kind == T_Ident && (T(1).kind == T_Dot || T(1).kind == T_Lt || T(1).kind == T_ColonColon))) {
    ty = NewType(TypeKind::Prim, start);
    Ty(ty).name = KwAtom(t.kw), Ty(ty).nameSpan = SpanOf(t);
    Next();
    EndType(ty);
  } else if (t.kind == T_LParen) {
    ty = ParseTupleType();
  } else if (t.kind == T_Keyword && t.kw == K_delegate && T(1).kind == T_Star) {
    ty = ParseFnPtr();
  } else if (t.kind == T_Ident) {
    if (t.kw == K_scoped && (T(1).kind == T_Ident || (T(1).kind == T_Keyword && (T(1).kw == K_ref || IsPrimKw(T(1).kw)))) &&
        ScanType(i_ + 1).end && toks_[ScanType(i_ + 1).end].kind == T_Ident) {
      Next();
      return ParseType(m);
    }
    if (t.kw == K_var && T(1).kind != T_Dot && T(1).kind != T_Lt && T(1).kind != T_ColonColon) {
      Next();
      return 0;
    }
    ty = ParseTypeName();
  } else {
    Error();
    return 0;
  }
  for (;;) {
    TypeKind k;
    if (Is(T_Question)) {
      uint8_t n = T(1).kind;
      if (m == TypeMode::Expr && CanStartExpr(i_ + 1) && !IsRank(i_ + 1)) break;
      if (m == TypeMode::New && n != T_LBracket && n != T_LParen && n != T_LBrace) break;
      k = TypeKind::Nullable;
      Next();
    } else if (Is(T_Star)) {
      if (m == TypeMode::Expr && CanStartExpr(i_ + 1)) break;
      k = TypeKind::Pointer;
      Next();
    } else if (IsRank(i_)) {
      k = TypeKind::Array;
      Next();
      while (Eat(T_Comma)) {}
      Expect(T_RBracket);
    } else {
      break;
    }
    TypeId o = NewType(k, start);
    Ty(o).a = ty;
    EndType(o);
    ty = o;
  }
  return ty;
}

}  // namespace lang::cs
