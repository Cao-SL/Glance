// The Rust parser: types, paths and bounds (see rust.cpp for how they are mapped to the model).
#include "parser.h"

namespace lang::rust {

TypeId Parser::NewType(TypeKind k, uint32_t start, Atom name, Span nameSpan) {
  const TypeId id = (TypeId)u_.types.size();
  Type& t = u_.types.emplace_back();
  t.kind = k, t.name = name, t.nameSpan = nameSpan;
  t.span = {start, nameSpan.len ? nameSpan.end() - std::min(start, nameSpan.end()) : 0};
  return id;
}

TypeId Parser::NameType(uint32_t tok, TypeId left, uint32_t start) {
  const Token& t = toks_[tok];
  const TypeId id = NewType(left ? TypeKind::Qualified : TypeKind::Name, start, NameOf(t), SpanOf(t));
  Ty(id).a = left;
  AddRef(RefKind::Type, SpanOf(t), id);
  return id;
}

void Parser::Lifetime() {
  if (bodies_ && Text(toks_[i_]) != "'static" && Text(toks_[i_]) != "'_") {
    const TypeId t = NewType(TypeKind::Name, Pos(), toks_[i_].aux, SpanOf(toks_[i_]));
    AddRef(RefKind::Type, SpanOf(toks_[i_]), t);
  }
  i_++;
}

// for<'a, 'b>
void Parser::Generic() {
  if (!Kw(K_for) || !IsAt(i_ + 1, T_Lt)) return;
  i_ += 2;
  while (i_ < limit_ && !Is(T_Gt) && !Is(T_LBrace) && !Is(T_Semi)) i_++;
  Accept(T_Gt);
}

std::string_view Parser::Short(uint32_t from, uint32_t to) const {
  if (from >= to) return {};
  const uint32_t a = toks_[from].pos, b = toks_[to - 1].end();
  return b - a <= 40 ? text_.substr(a, b - a) : std::string_view("..");
}

// A literal, -1 or { expr } in an argument list.
void Parser::ConstArg(std::vector<uint32_t>& out) {
  const uint32_t start = Pos(), from = i_;
  if (Is(T_LBrace)) {
    // The expression between the braces, not a block of a function: there may be no function around it (a bound of
    // an item's where-clause).
    const uint32_t z = Behind(i_), close = Close(i_);
    if (bodies_) i_++, Region(close);
    i_ = z;
  } else {
    Accept(T_Minus);
    if (Is(T_Number) || Is(T_Char) || Is(T_String) || Kw(K_true) || Kw(K_false)) i_++;
    else if (NameAt(i_)) {
      out.push_back(ParsePath());
      return;
    } else {
      Error();
      return;
    }
  }
  const TypeId t = NewType(TypeKind::Literal, start, in_.Str(Short(from, i_)));
  out.push_back(EndType(t));
}

// < .. >, i_ at the '<'.
void Parser::Args(std::vector<uint32_t>& out) {
  i_++;
  while (i_ < limit_ && !Is(T_Gt)) {
    const uint32_t at = i_, start = Pos();
    if (Is(T_Lifetime)) {
      Lifetime();
    } else if (Is(T_Number) || Is(T_Minus) || Is(T_LBrace) || Is(T_Char) || Is(T_String) || Kw(K_true) || Kw(K_false)) {
      ConstArg(out);
    } else if (NameAt(i_) && (IsAt(i_ + 1, T_Eq) || IsAt(i_ + 1, T_Colon) ||
                              (IsAt(i_ + 1, T_Lt) && (IsAt(i_ + 2, T_Lifetime) && IsAt(i_ + 3, T_Gt) && (IsAt(i_ + 4, T_Eq) || IsAt(i_ + 4, T_Colon)))))) {
      // Item = T, Item: Bound, Item<'a> = T
      const TypeId n = NewType(TypeKind::Named, start, NameOf(toks_[i_]), SpanOf(toks_[i_]));
      AddRef(RefKind::Type, SpanOf(toks_[i_]), n);
      i_++;
      if (Is(T_Lt)) i_++, Lifetime(), i_++;
      if (Accept(T_Eq)) {
        TypeId t = 0;
        if (Is(T_Number) || Is(T_Minus) || Is(T_LBrace) || Kw(K_true) || Kw(K_false)) {
          std::vector<uint32_t> v;
          ConstArg(v);
          t = v.empty() ? 0 : v[0];
        } else {
          t = ParseType();
        }
        Ty(n).a = t;
      } else {
        i_++;
        std::vector<TypeId> v;
        ParseBounds(v);
        const TypeId b = NewType(TypeKind::Intersection, start, in_.Str("impl"));
        const List l = AddList(v);
        Ty(b).args = l, Ty(n).a = EndType(b);
      }
      out.push_back(EndType(n));
    } else {
      const TypeId t = ParseType();
      if (t && Ty(t).kind == TypeKind::Name && (Is(T_Eq) || Is(T_Colon))) {  // Item<T> = U
        TypeId a = 0;
        if (Accept(T_Eq)) {
          a = ParseType();
        } else {
          i_++;
          std::vector<TypeId> v;
          ParseBounds(v);
        }
        Ty(t).kind = TypeKind::Named, Ty(t).a = a;
        EndType(t);
      }
      if (t) out.push_back(t);
    }
    if (!Accept(T_Comma) && !Is(T_Gt)) {
      Error();
      if (i_ == at || Is(T_LBrace) || Is(T_Semi) || Is(T_RBrace) || Is(T_RParen)) break;
    }
  }
  if (!Accept(T_Gt)) Error();
}

// <A, B>, ::<A, B> or (A, B) -> C behind a name.
void Parser::PathArgs(TypeId t) {
  if (Is(T_ColonColon) && (IsAt(i_ + 1, T_Lt) || IsAt(i_ + 1, T_LParen))) i_++;
  std::vector<uint32_t> v;
  if (Is(T_Lt) && Joint(i_) && IsAt(i_ + 1, T_Eq)) return;  // a as u8 <= b
  if (Is(T_Lt)) {
    Args(v);
  } else if (Is(T_LParen)) {
    const uint32_t start = Pos(), z = Behind(i_), limit = limit_;
    limit_ = Close(i_), i_++;
    if (Is(T_DotDot)) {  // T::f(..): Bound
      i_ = z, limit_ = limit;
      return;
    }
    std::vector<uint32_t> ps;
    while (i_ < limit_) {
      const uint32_t at = i_;
      if (const TypeId p = ParseType()) ps.push_back(p);
      if (!Accept(T_Comma) && i_ < limit_) {
        Error();
        if (i_ == at) i_++;
      }
    }
    limit_ = limit, i_ = z;
    const TypeId tuple = NewType(TypeKind::Tuple, start);
    const List l = AddList(ps);
    Ty(tuple).args = l, EndType(tuple);
    v.push_back(tuple);
    TypeId out = 0;
    if (Accept(T_Arrow)) {
      out = ParseType(false);
    } else {
      out = NewType(TypeKind::Tuple, PrevEnd());
    }
    const TypeId n = NewType(TypeKind::Named, start, in_.Str("Output"));
    Ty(n).a = out;
    v.push_back(EndType(n));
  } else {
    return;
  }
  const List l = AddList(v);
  Ty(t).args = l;
  EndType(t);
}

TypeId Parser::ParsePath(bool plain) {
  Deeper deeper(depth_);
  if (depth_ > kDeep) {
    SkipOne();
    return 0;
  }
  const uint32_t start = Pos();
  TypeId left = 0;
  if (Is(T_Lt)) {  // <T as Trait>::X
    i_++;
    const TypeId t = ParseType();
    left = t;
    if (AcceptKw(K_as)) {
      const TypeId tr = ParsePath();
      left = NewType(TypeKind::Index, start);
      Ty(left).a = t, Ty(left).b = tr;
    }
    if (!Accept(T_Gt)) Error();
    if (left && Ty(left).kind == TypeKind::Index) EndType(left);
    if (!Accept(T_ColonColon)) {
      Error();
      return left;
    }
  } else if (Is(T_ColonColon)) {
    left = NewType(TypeKind::Prim, start, in_.Str("::"));
    i_++, EndType(left);
  }
  for (;;) {
    if (Is(T_Dollar) && IsAt(i_ + 1, T_Ident)) i_++;
    if (!Is(T_Ident)) {
      Error();
      return left;
    }
    const uint8_t kw = toks_[i_].kw;
    if (kw && kw < K_LastReserved && kw != K_self && kw != K_Self && kw != K_super && kw != K_crate) {
      Error();
      return left;
    }
    left = NameType(i_, left, start);
    i_++;
    if (!plain) PathArgs(left);
    if (!Is(T_ColonColon)) return left;
    i_++;
  }
}

// One bound; 0 for a lifetime or what says nothing about the members.
TypeId Parser::ParseBound() {
  Deeper deeper(depth_);
  if (depth_ > kDeep) {
    SkipOne();
    return 0;
  }
  if (Is(T_LParen)) {
    const uint32_t z = Behind(i_), limit = limit_;
    limit_ = Close(i_), i_++;
    const TypeId t = ParseBound();
    if (i_ < limit_) Error();
    limit_ = limit, i_ = z;
    return t;
  }
  if (Is(T_Lifetime)) {
    Lifetime();
    return 0;
  }
  if (Kw(K_use) && IsAt(i_ + 1, T_Lt)) {  // use<'a, T>
    i_++;
    std::vector<uint32_t> v;
    Args(v);
    return 0;
  }
  const uint32_t start = Pos();
  Generic();
  if (Accept(T_Tilde)) AcceptKw(K_const);
  else if (Is(T_LBracket) && KwAt(i_ + 1, K_const)) i_ = Behind(i_);
  else AcceptKw(K_const);
  AcceptKw(K_async);
  const bool maybe = Accept(T_Question);
  Generic();
  if (!Is(T_Ident) && !Is(T_ColonColon) && !Is(T_Lt) && !Is(T_Dollar)) {
    Error();
    return 0;
  }
  const TypeId t = ParsePath();
  if (!maybe || !t) return t;
  const TypeId n = NewType(TypeKind::Nullable, start);
  Ty(n).a = t;
  return EndType(n);
}

void Parser::ParseBounds(std::vector<TypeId>& out) {
  for (;;) {
    if (Is(T_Ident) ? (Kw(K_where) || Kw(K_as)) : !(Is(T_Lifetime) || Is(T_LParen) || Is(T_ColonColon) || Is(T_Question) || Is(T_Tilde) || Is(T_Lt) || Is(T_LBracket)))
      return;
    if (const TypeId t = ParseBound()) out.push_back(t);
    if (!Accept(T_Plus)) return;
  }
}

TypeId Parser::ParseType(bool plus) {
  const uint32_t start = Pos();
  if (depth_ > kDeep) {
    SkipOne();
    return 0;
  }
  Deeper deeper(depth_);
  switch (Kind(i_)) {
    case T_Amp: case T_AndAnd: {
      const bool two = Is(T_AndAnd);
      i_++;
      if (Is(T_Lifetime)) Lifetime();
      const bool mut = AcceptKw(K_mut);
      const TypeId a = ParseType(false);
      TypeId t = NewType(TypeKind::Ref, start + (two ? 1 : 0), mut ? in_.Str("mut") : 0);
      Ty(t).a = a, EndType(t);
      if (two) {
        const TypeId o = NewType(TypeKind::Ref, start);
        Ty(o).a = t, t = EndType(o);
      }
      return t;
    }
    case T_Star: {
      i_++;
      const bool mut = AcceptKw(K_mut);
      if (!mut && !AcceptKw(K_const)) Error();
      const TypeId a = ParseType(false), t = NewType(TypeKind::Pointer, start, in_.Str(mut ? "mut" : "const"));
      Ty(t).a = a;
      return EndType(t);
    }
    case T_LParen: {
      const uint32_t z = Behind(i_), limit = limit_;
      limit_ = Close(i_), i_++;
      std::vector<uint32_t> v;
      bool comma = i_ >= limit_;
      while (i_ < limit_) {
        const uint32_t at = i_;
        const TypeId t = ParseType();
        if (t) v.push_back(t);
        if (Accept(T_Comma)) comma = true;
        else if (i_ < limit_) {
          Error();
          if (i_ == at) i_++;
        }
      }
      limit_ = limit, i_ = z;
      if (!comma && v.size() == 1) return v[0];
      const TypeId t = NewType(TypeKind::Tuple, start);
      const List l = AddList(v);
      Ty(t).args = l;
      return EndType(t);
    }
    case T_LBracket: {
      const uint32_t z = Behind(i_), limit = limit_;
      limit_ = Close(i_), i_++;
      const TypeId a = ParseType();
      Atom n = 0;
      if (Accept(T_Semi)) {
        const uint32_t from = i_;
        n = in_.Str(Short(from, limit_));
        if (bodies_) Region(limit_);
        i_ = limit_;
      } else if (i_ < limit_) {
        Error();
      }
      limit_ = limit, i_ = z;
      const TypeId t = NewType(TypeKind::Array, start, n);
      Ty(t).a = a;
      return EndType(t);
    }
    case T_Bang: {
      i_++;
      const TypeId t = NewType(TypeKind::Prim, start, in_.Str("!"));
      return EndType(t);
    }
    case T_Ident: break;
    case T_ColonColon: case T_Lt: case T_Dollar: {
      const TypeId t = ParsePath();
      if (Is(T_Bang) && Opens(Kind(i_ + 1))) break;
      return t;
    }
    case T_Question: case T_Tilde: case T_Lifetime: {  // (a trait object without dyn)
      std::vector<TypeId> v;
      ParseBounds(v);
      const TypeId t = NewType(TypeKind::Intersection, start, in_.Str("dyn"));
      const List l = AddList(v);
      Ty(t).args = l;
      return EndType(t);
    }
    default: Error(); return 0;
  }
  switch (toks_[i_].kw) {
    case K__: {
      i_++;
      const TypeId t = NewType(TypeKind::Prim, start, in_.Str("_"));
      return EndType(t);
    }
    case K_for: {
      Generic();
      if (Is(T_Ident) || Is(T_ColonColon)) return ParseType(plus);
      Error();
      return 0;
    }
    case K_impl: case K_dyn: {
      if (toks_[i_].kw == K_dyn && !(IsAt(i_ + 1, T_Ident) || IsAt(i_ + 1, T_Lifetime) || IsAt(i_ + 1, T_Question) || IsAt(i_ + 1, T_LParen) || IsAt(i_ + 1, T_Lt) ||
                                     IsAt(i_ + 1, T_ColonColon)))
        break;
      if (toks_[i_].kw == K_dyn && (KwAt(i_ + 1, K_as) || KwAt(i_ + 1, K_where))) break;
      const Atom n = in_.Str(Text(toks_[i_]));
      i_++;
      std::vector<TypeId> v;
      if (plus) {
        ParseBounds(v);
      } else if (const TypeId b = ParseBound()) {
        v.push_back(b);
      } else if (Accept(T_Plus)) {
        ParseBounds(v);
      }
      const TypeId t = NewType(TypeKind::Intersection, start, n);
      const List l = AddList(v);
      Ty(t).args = l;
      return EndType(t);
    }
    case K_unsafe: case K_extern: case K_fn: {
      while (Kw(K_unsafe) || Kw(K_extern) || Is(T_String)) i_++;
      if (!AcceptKw(K_fn) || !Is(T_LParen)) {
        Error();
        return 0;
      }
      const uint32_t z = Behind(i_), limit = limit_;
      limit_ = Close(i_), i_++;
      std::vector<uint32_t> v;
      while (i_ < limit_) {
        const uint32_t at = i_;
        while (Is(T_Pound) && IsAt(i_ + 1, T_LBracket)) i_ = Behind(i_ + 1);
        if (Is(T_Ident) && IsAt(i_ + 1, T_Colon)) i_ += 2;
        else if (Kw(K_mut) && IsAt(i_ + 2, T_Colon)) i_ += 3;
        if (Is(T_DotDotEq)) i_++;
        else if (const TypeId t = ParseType()) v.push_back(t);
        if (!Accept(T_Comma) && i_ < limit_) {
          Error();
          if (i_ == at) i_++;
        }
      }
      limit_ = limit, i_ = z;
      TypeId r = 0;
      if (Accept(T_Arrow)) r = ParseType(false);
      else r = NewType(TypeKind::Tuple, PrevEnd());
      const TypeId t = NewType(TypeKind::Function, start);
      const List l = AddList(v);
      Ty(t).args = l, Ty(t).a = r;
      return EndType(t);
    }
    default: break;
  }
  TypeId t = Is(T_Bang) ? 0 : ParsePath();
  if (Is(T_Bang) && Opens(Kind(i_ + 1))) {  // a macro
    i_++;
    i_ = Behind(i_);
    t = NewType(TypeKind::Other, start);
    return EndType(t);
  }
  if (plus && t && Is(T_Plus) && (IsAt(i_ + 1, T_Ident) || IsAt(i_ + 1, T_Lifetime))) {  // Trait + Send without dyn
    std::vector<TypeId> v{t};
    i_++;
    ParseBounds(v);
    t = NewType(TypeKind::Intersection, start, in_.Str("dyn"));
    const List l = AddList(v);
    Ty(t).args = l;
    return EndType(t);
  }
  return t;
}

}  // namespace lang::rust
