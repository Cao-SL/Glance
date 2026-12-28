// Conversions, type inference and overload resolution (see binder.h). The rules are those of the C# specification
// (10.2 implicit conversions, 12.6.3 type inference, 12.6.4 overload resolution), with a third answer wherever a type
// is not known: Maybe. What only may fit is never preferred to anything, so the caller gets all that is possible.
#include "binder.h"

namespace lang::cs {

// ---------------------------------------------------------------- conversions
static bool Numeric(Special s) { return s >= S_Char && s <= S_Decimal && s != S_Bool; }

static bool Widens(Special a, Special b) {  // implicit numeric conversions
  auto in = [&](std::initializer_list<Special> l) { return std::find(l.begin(), l.end(), b) != l.end(); };
  switch (a) {
    case S_SByte: return in({S_Short, S_Int, S_Long, S_NInt, S_Float, S_Double, S_Decimal});
    case S_Byte: return in({S_Short, S_UShort, S_Int, S_UInt, S_Long, S_ULong, S_NInt, S_NUInt, S_Float, S_Double, S_Decimal});
    case S_Short: return in({S_Int, S_Long, S_NInt, S_Float, S_Double, S_Decimal});
    case S_UShort: return in({S_Int, S_UInt, S_Long, S_ULong, S_NInt, S_NUInt, S_Float, S_Double, S_Decimal});
    case S_Int: return in({S_Long, S_NInt, S_Float, S_Double, S_Decimal});
    case S_UInt: return in({S_Long, S_ULong, S_NUInt, S_Float, S_Double, S_Decimal});
    case S_Long: case S_ULong: return in({S_Float, S_Double, S_Decimal});
    case S_NInt: return in({S_Long, S_Float, S_Double, S_Decimal});
    case S_NUInt: return in({S_ULong, S_Float, S_Double, S_Decimal});
    case S_Char: return in({S_UShort, S_Int, S_UInt, S_Long, S_ULong, S_NInt, S_NUInt, S_Float, S_Double, S_Decimal});
    case S_Float: return b == S_Double;
    default: return false;
  }
}

Tri Binder::Conv(TyP from, TyP to, int depth) {
  if (!from || !to) return Tri::Maybe;
  if (Same(from, to)) return Tri::Yes;
  if (depth > 12) return Tri::Maybe;
  steps_++;
  Tri r = ConvStd(from, to, depth);
  if (r != Tri::No) return r;
  return ConvUser(from, to, depth);
}

// F_Getter: out T, F_Setter: in T, 0: neither
static uint32_t Variance(const TypeSym* t, size_t i) {
  if (i < t->params.size() && t->params[i]->owner) return t->params[i]->owner->flags & (F_Getter | F_Setter);
  switch (t->special) {  // made up because its assembly is not there
    case S_IEnumerable1: case S_IReadOnlyList1: case S_IReadOnlyCollection1: case S_IAsyncEnumerable1: case S_IQueryable1: case S_IGrouping: return F_Getter;
    case S_Func: return i + 1 == t->params.size() ? F_Getter : F_Setter;
    case S_Action: return F_Setter;
    default: return 0;
  }
}

Tri Binder::ConvStd(TyP from, TyP to, int depth) {
  if (Same(from, to)) return Tri::Yes;
  if (depth > 12 || from->k == TK::Unknown || to->k == TK::Unknown) return Tri::Maybe;
  if (from->k == TK::Dynamic || to->k == TK::Dynamic) return from->k == TK::Pointer || to->k == TK::Pointer ? Tri::No : Tri::Yes;
  if (Sp(from) == S_Void || Sp(to) == S_Void) return Tri::No;
  if (from->k == TK::Pointer || to->k == TK::Pointer || from->k == TK::FnPtr || to->k == TK::FnPtr)
    return to->k == TK::Pointer && Sp(to->elem) == S_Void && (from->k == TK::Pointer || from->k == TK::FnPtr) ? Tri::Yes : from->k == TK::Missing || to->k == TK::Missing ? Tri::Maybe : Tri::No;
  if (Sp(to) == S_Object) return Tri::Yes;
  if (from->k == TK::Missing || to->k == TK::Missing) return Tri::Maybe;
  const Special a = Sp(from), b = Sp(to);
  if (Numeric(a) && Numeric(b)) return Widens(a, b) ? Tri::Yes : Tri::No;
  if (b == S_Nullable && to->args.size() == 1) return ConvStd(Unwrap(from), to->args[0], depth + 1);
  if (to->k == TK::Param) {
    if (from->k != TK::Param) return Tri::No;
    // T : U
    std::vector<TyP> all{from};
    for (size_t i = 0; i < all.size() && i < 10; i++) {
      if (all[i] == to) return Tri::Yes;
      const Decl& d = *all[i]->owner;
      for (uint32_t k = 0; k < d.bases.count; k++) {
        TyP c = TypeAt(all[i]->owner.s, all[i]->owner.s->u->lists[d.bases.first + k], all[i]->owner->parent, InConstraints(all[i]->owner));
        if (c->k == TK::Param) all.push_back(c);
      }
    }
    return Tri::No;
  }
  if (to->k == TK::Tuple) {
    if (from->k != TK::Tuple || from->args.size() != to->args.size()) return Tri::No;
    Tri r = Tri::Yes;
    for (size_t i = 0; i < to->args.size() && r != Tri::No; i++) r = Min(r, Conv(from->args[i], to->args[i], depth + 1));
    return r;
  }
  if (from->k == TK::Array) {
    if (to->k == TK::Array) {
      if (IsValue(from->elem) || IsValue(to->elem)) return Known(from->elem) && Known(to->elem) ? Tri::No : Tri::Maybe;
      return ConvStd(from->elem, to->elem, depth + 1);
    }
    if (b == S_Span || b == S_ReadOnlySpan) {
      if (Same(from->elem, to->args[0])) return Tri::Yes;
      if (!Known(from->elem) || !Known(to->args[0])) return Tri::Maybe;
      return b == S_ReadOnlySpan && IsRef(from->elem) ? ConvStd(from->elem, to->args[0], depth + 1) : Tri::No;
    }
    if ((b == S_IList1 || b == S_ICollection1 || b == S_IEnumerable1 || b == S_IReadOnlyList1 || b == S_IReadOnlyCollection1)) {
      if (IsValue(from->elem)) return Same(from->elem, to->args[0]) ? Tri::Yes : Known(to->args[0]) ? Tri::No : Tri::Maybe;
      return ConvStd(from->elem, to->args[0], depth + 1);
    }
  }
  if (b == S_ReadOnlySpan && a == S_Span) return Same(from->args[0], to->args[0]) ? Tri::Yes : Known(from) && Known(to) ? Tri::No : Tri::Maybe;
  if (b == S_ReadOnlySpan && a == S_String) return Sp(to->args[0]) == S_Char ? Tri::Yes : Known(to) ? Tri::No : Tri::Maybe;
  if (to->k != TK::Named || (to->def->kind != DeclKind::Class && to->def->kind != DeclKind::Interface && to->def->kind != DeclKind::Delegate)) return Tri::No;
  bool unknown = false;
  std::vector<TyP> all{from};
  if (a == S_Nullable) return ConvStd(from->args[0], to, depth + 1);
  AllBases(from, all, &unknown);
  Tri best = Tri::No;
  for (TyP x : all) {
    if (x->k != TK::Named) continue;
    if (x->def != to->def && !(x->def->library && to->def->library && x->def->name == to->def->name && x->def->ns == to->def->ns && x->def->arity == to->def->arity)) continue;
    Tri r = Tri::Yes;
    const bool varies = to->def->kind == DeclKind::Interface || to->def->kind == DeclKind::Delegate;
    for (size_t i = 0; i < to->args.size() && i < x->args.size() && r != Tri::No; i++) {
      TyP p = x->args[i], q = to->args[i];
      if (Same(p, q)) continue;
      if (!Known(p) || !Known(q)) {
        r = Min(r, Tri::Maybe);
        continue;
      }
      const uint32_t v = varies ? Variance(to->def, i) : 0;
      if (!v || IsValue(p) || IsValue(q)) r = Tri::No;
      else r = Min(r, v & F_Getter ? ConvStd(p, q, depth + 1) : ConvStd(q, p, depth + 1));
    }
    best = std::max(best, r);
    if (best == Tri::Yes) return best;
  }
  if (best == Tri::No && unknown && b != S_String) {
    // what is not known are interfaces only: it is no class for that
    if (to->def->kind != DeclKind::Interface && from->k == TK::Named && !from->def->parts.empty() && !from->def->baseUnknown) return Tri::No;
    return Tri::Maybe;
  }
  return best;
}

// implicit operator in either type
Tri Binder::ConvUser(TyP from, TyP to, int depth) {
  if (depth > 3) return Tri::No;
  Tri best = Tri::No;
  if (Sp(to) == S_Nullable && Sp(from) != S_Nullable) to = Unwrap(to);
  for (TyP t : {Unwrap(from), Unwrap(to)}) {
    for (int up = 0; t && t->k == TK::Named && up < 20; up++, t = BaseClass(t)) {
      const Special sp = t->def->special;
      if (sp == S_Object || sp == S_ValueType || sp == S_Enum || (sp >= S_Bool && sp <= S_Double) || sp == S_String || sp == S_Multicast) break;
      if (t->def->kind != DeclKind::Class && t->def->kind != DeclKind::Struct) break;
      for (Sym p : t->def->parts)
        for (DeclId c = p.s->First(p.d); c != kNone; c = p.s->Next(c)) {
          const Decl& d = p.s->u->decls[c];
          if (d.kind != DeclKind::Operator) continue;
          if (!(d.flags & F_Optional) || p.s->Str(d.name) != "operator") continue;  // explicit, or no conversion
          MemberRef m{{p.s, c}, t};
          const Sig& g = SigOf(m.s);
          if (g.params.size() != 1) continue;
          Tri r = Min(ConvStd(from, Subst(g.params[0].ty, t), depth + 1), ConvStd(Subst(g.ret, t), to, depth + 1));
          best = std::max(best, r);
        }
      if (best == Tri::Yes) return best;
    }
  }
  return best;
}

DelegateSig Binder::SigOfDelegate(TyP t) {
  DelegateSig d;
  if (!t) return d;
  if (Sp(t) == S_Expression && t->args.size() == 1) t = t->args[0];
  if (t->k == TK::Named && t->def->kind == DeclKind::Delegate && !t->def->parts.empty()) {
    const Sig& g = SigOf(t->def->parts[0]);
    for (auto& p : g.params) d.params.push_back(Subst(p.ty, t));
    d.ret = Subst(g.ret, t), d.ok = true;
    return d;
  }
  // the usual ones, without the assembly they are in
  if (t->k != TK::Missing) return d;
  std::vector<TyP> a(t->args.begin(), t->args.end());
  if (t->name == "Func" && !a.empty()) d.ret = a.back(), a.pop_back(), d.params = a, d.ok = true;
  else if (t->name == "Action") d.params = a, d.ret = SpecialTy(S_Void), d.ok = true;
  else if (t->name == "Predicate" && a.size() == 1) d.params = a, d.ret = SpecialTy(S_Bool), d.ok = true;
  else if (t->name == "Expression" && a.size() == 1) return SigOfDelegate(a[0]);
  else if (t->name == "EventHandler") {
    d.params = {SpecialTy(S_Object), a.empty() ? unknown_ : a[0]}, d.ret = SpecialTy(S_Void), d.ok = true;
  }
  return d;
}

// ---------------------------------------------------------------- conversions of expressions
static const Expr& ExprOf(const Src* s, ExprId e) { return s->u->exprs[e]; }

Tri Binder::ConvE(ExprId e, TyP to) {
  if (!e || !to) return Tri::Maybe;
  if (Stop()) return Tri::Maybe;
  const Expr& x = ExprOf(cur_, e);
  if (++depth_ > 90) return depth_--, Tri::Maybe;
  ScopeExit leave{[&] { depth_--; }};
  if (x.kind == ExprKind::NamedArg) return ConvE(x.a, to);
  if (x.kind == ExprKind::Lambda) return ConvLambda(e, to);
  if (to->k == TK::Unknown) return Tri::Maybe;
  const Res& r = Bind(e);
  switch (r.k) {
    case Res::Null:
      if (to->k == TK::Missing) return Tri::Maybe;
      return Sp(to) == S_Nullable || to->k == TK::Pointer || to->k == TK::FnPtr || IsRef(to) ? Tri::Yes : Tri::No;
    case Res::Default: case Res::Throw: return Tri::Yes;
    case Res::New: {
      TyP t = Unwrap(to);
      if (t->k == TK::Missing) return Tri::Maybe;
      return t->k == TK::Named && t->def->kind != DeclKind::Interface && t->def->kind != DeclKind::Delegate ? Tri::Yes : Tri::No;
    }
    case Res::Methods: return ConvGroup(r, to);
    case Res::Collection: {
      if (to->k == TK::Missing) return Tri::Maybe;
      TyP el = to->k == TK::Array || Sp(to) == S_Span || Sp(to) == S_ReadOnlySpan ? (to->k == TK::Array ? to->elem : to->args[0]) : nullptr;
      if (!el) {
        if (to->k != TK::Named || Sp(to) == S_String || Sp(to) == S_Object || to->def->kind == DeclKind::Enum) return Tri::No;
        TyP b = AsBase(to, S_IEnumerable1);
        if (!b) return AsBase(to, S_IEnumerable) ? Tri::Maybe : Tri::No;
        el = b->args[0];
      }
      Tri all = Tri::Yes;
      for (uint32_t i = 0; i < x.args.count && all != Tri::No; i++) {
        ExprId a = cur_->u->lists[x.args.first + i];
        const Expr& ax = ExprOf(cur_, a);
        all = Min(all, ax.kind == ExprKind::Spread ? Conv(ElementType(TypeOf(ax.a)), el) : ConvE(a, el));
      }
      return all;
    }
    default: break;
  }
  if (x.kind == ExprKind::Cond) {
    if (!r.ty || r.ty->k == TK::Unknown) return Min(ConvE(x.b, to), ConvE(x.c, to));
  } else if (x.kind == ExprKind::Switch) {
    if (!r.ty || r.ty->k == TK::Unknown) {
      Tri all = Tri::Yes;
      for (uint32_t i = 0; i < x.args.count; i++) all = Min(all, ConvE(cur_->u->lists[x.args.first + i], to));
      return all;
    }
  } else if (x.kind == ExprKind::Tuple) {
    TyP t = Unwrap(to);
    if (t->k == TK::Tuple) {
      if (t->args.size() != x.args.count) return Tri::No;
      Tri all = Tri::Yes;
      for (uint32_t i = 0; i < x.args.count && all != Tri::No; i++) all = Min(all, ConvE(cur_->u->lists[x.args.first + i], t->args[i]));
      return all;
    }
  } else if (x.kind == ExprKind::Template) {
    if (Sp(to) == S_FormattableString || Sp(to) == S_IFormattable) return Tri::Yes;
    if (to->k == TK::Named && to->def->name.ends_with("InterpolatedStringHandler")) return Tri::Yes;
  } else if (x.kind == ExprKind::Array && Sp(to) == S_Span && r.ty && r.ty->k == TK::Array) {
    return Same(r.ty->elem, to->args[0]) ? Tri::Yes : Conv(r.ty, to);
  }
  if (r.k == Res::None || r.k == Res::Ns) return Tri::Maybe;
  if (r.k == Res::Type) return Tri::Maybe;
  if (!r.ty) return Tri::Maybe;
  if (r.constant) {
    const Special b = Sp(Unwrap(to));
    TyP t = Unwrap(to);
    if (t->k == TK::Named && t->def->kind == DeclKind::Enum) return r.known ? r.value == 0 ? Tri::Yes : Tri::No : Tri::No;
    const Special a = Sp(r.ty);
    if ((a == S_Int || a == S_Long) && Numeric(b) && b != S_Char && !Widens(a, b) && a != b) {
      if (!r.known) return a == S_Int && b <= S_NUInt ? Tri::Maybe : Tri::No;
      const int64_t v = r.value;
      switch (b) {
        case S_SByte: return v >= -128 && v <= 127 ? Tri::Yes : Tri::No;
        case S_Byte: return v >= 0 && v <= 255 ? Tri::Yes : Tri::No;
        case S_Short: return v >= -32768 && v <= 32767 ? Tri::Yes : Tri::No;
        case S_UShort: return v >= 0 && v <= 65535 ? Tri::Yes : Tri::No;
        case S_UInt: return a == S_Int && v >= 0 && v <= 0xFFFFFFFFll ? Tri::Yes : Tri::No;
        case S_ULong: case S_NUInt: return v >= 0 ? Tri::Yes : Tri::No;
        default: break;
      }
    }
  }
  return Conv(r.ty, to);
}

Tri Binder::ConvGroup(const Res& g, TyP to) {
  if (to->k == TK::Unknown) return Tri::Maybe;
  if (to->k == TK::Missing && !SigOfDelegate(to).ok) return Tri::Maybe;
  if (Sp(to) == S_Object || Sp(to) == S_Delegate || Sp(to) == S_Multicast) return Tri::Yes;
  DelegateSig d = SigOfDelegate(to);
  if (!d.ok) return to->k == TK::FnPtr ? Tri::Maybe : Tri::No;
  std::vector<Arg> args;
  for (TyP p : d.params) {
    Arg a;
    a.fixed = p;
    args.push_back(a);
  }
  bool fits = false;
  std::vector<MemberRef> group = g.syms;
  auto best = Overload(group, args, {}, fits);
  if (!fits || best.empty()) return Tri::No;
  Tri r = Tri::No;
  for (auto& c : best) {
    TyP ret = Subst(c.sig->ret, c.m.in, &c.sig->tparams, &c.targs);
    Tri x = Sp(d.ret) == S_Void || Same(ret, d.ret) ? Tri::Yes : Sp(ret) == S_Void ? Tri::No : Known(ret) && Known(d.ret) && (IsValue(ret) || IsValue(d.ret)) ? Tri::No : ConvStd(ret, d.ret, 0);
    r = std::max(r, Min(c.ok, x));
  }
  return r;
}

// Can the statement-less body of a lambda be used without its value?
static bool IsStatement(const Expr& x) {
  return x.kind == ExprKind::Call || x.kind == ExprKind::Assign || x.kind == ExprKind::New || x.kind == ExprKind::Await ||
         (x.kind == ExprKind::Unary && x.op == Op::Arith) || (x.kind == ExprKind::Other);
}

Tri Binder::ConvLambda(ExprId lam, TyP to) {
  if (to->k == TK::Unknown) return Tri::Maybe;
  const Expr& x = ExprOf(cur_, lam);
  const Decl& f = cur_->u->decls[x.decl];
  if (Sp(to) == S_Object || Sp(to) == S_Delegate || Sp(to) == S_Multicast) return Tri::Yes;
  DelegateSig d = SigOfDelegate(to);
  if (!d.ok) return to->k == TK::Missing ? Tri::Maybe : Tri::No;
  size_t n = 0;
  Tri r = Tri::Yes;
  for (DeclId c = cur_->First(x.decl); c != kNone; c = cur_->Next(c)) {
    const Decl& p = cur_->u->decls[c];
    if (p.kind != DeclKind::Param || p.flags & F_Implicit) continue;
    if (n < d.params.size() && p.type) {
      TyP t = TypeAt(cur_, p.type, c);
      if (!Same(t, d.params[n])) r = Known(t) && Known(d.params[n]) ? Tri::No : Min(r, Tri::Maybe);
    }
    n++;
  }
  bool noList = n == 0 && TextOf({f.span.pos, std::min(f.span.len, 40u)}).find("delegate") != sv::npos && TextOf({f.span.pos, f.body.pos - f.span.pos}).find('(') == sv::npos;
  if (n != d.params.size() && !noList) return Tri::No;
  if (r == Tri::No) return r;
  const bool block = !f.body.empty() && cur_->text->at(f.body.pos) == '{';
  const bool async = f.flags & F_Async;
  TyP want = d.ret;
  bool none = Sp(want) == S_Void;
  if (async && !none) {
    if (Sp(want) == S_Task || Sp(want) == S_ValueTask) none = true;
    else if (Sp(want) == S_Task1 || Sp(want) == S_ValueTask1) want = want->args[0];
    else if (want->k == TK::Named && !AwaitType(want)) return Tri::No;
    else return Tri::Maybe;
  }
  const uint32_t* rets = cur_->u->lists.data() + f.returns.first;
  if (none) {
    if (block) return f.returns.count ? Tri::No : r;
    return f.returns.count && !IsStatement(ExprOf(cur_, rets[0])) ? Tri::No : r;
  }
  if (!f.returns.count) {
    if (!block) return Tri::Maybe;
    sv body = TextOf(f.body);
    return body.find("throw") != sv::npos || body.find("while") != sv::npos || body.find("for") != sv::npos ? r : Tri::No;
  }
  if (want->k == TK::Unknown) return Min(r, Tri::Maybe);
  std::vector<TyP> ps = d.params;
  if (!Enter(lam, ps)) return Tri::Maybe;
  for (uint32_t i = 0; i < f.returns.count && r != Tri::No; i++) {
    const Res& b = Bind(rets[i]);
    if (!block && b.k == Res::Value && Sp(b.ty) == S_Void) r = Tri::No;
    else r = Min(r, ConvE(rets[i], want));
  }
  Leave();
  return r;
}

// What the body of a lambda gives when its parameters have these types; nullptr when it gives no value.
TyP Binder::LambdaResult(ExprId lam, const std::vector<TyP>& params) {
  const Decl& f = cur_->u->decls[ExprOf(cur_, lam).decl];
  const bool async = f.flags & F_Async;
  if (f.type) return TypeAt(cur_, f.type, ExprOf(cur_, lam).decl);
  Frame* fr = Enter(lam, params);
  if (!fr) return unknown_;
  if (!fr->resultReady) {
    fr->resultReady = true, fr->result = unknown_;
    std::vector<TyP> all;
    bool none = false;
    for (uint32_t i = 0; i < f.returns.count; i++) {
      const Res& r = Bind(cur_->u->lists[f.returns.first + i]);
      if (r.k == Res::Null || r.k == Res::Default || r.k == Res::Throw) continue;
      TyP t = r.k == Res::Value && r.ty ? r.ty : r.k == Res::Methods || r.k == Res::Lambda || r.k == Res::New || r.k == Res::Collection ? nullptr : unknown_;
      if (!t) continue;
      if (Sp(t) == S_Void) none = true;
      else all.push_back(t);
    }
    TyP t = f.returns.count == 0 || (none && all.empty()) ? nullptr : all.empty() ? unknown_ : CommonType(all);
    if (async) t = t ? (t == unknown_ ? unknown_ : SpecialOf(S_Task1, t)) : SpecialTy(S_Task);
    fr->result = t;
  }
  TyP r = fr->result;
  Leave();
  return r;
}

TyP Binder::CommonType(const std::vector<TyP>& all) {
  if (all.empty()) return unknown_;
  std::vector<TyP> set;
  for (TyP t : all) {
    if (!t || t->k == TK::Unknown) return unknown_;
    if (std::none_of(set.begin(), set.end(), [&](TyP s) { return Same(s, t); })) set.push_back(t);
  }
  if (set.size() == 1) return set[0];
  TyP best = nullptr;
  for (TyP t : set) {
    bool ok = true;
    for (TyP s : set) ok &= Conv(s, t) == Tri::Yes;
    if (!ok) continue;
    if (best) return unknown_;
    best = t;
  }
  return best ? best : unknown_;
}

TyP Binder::AwaitType(TyP t) {
  if (!t) return nullptr;
  const Special s = Sp(t);
  if (s == S_Task1 || s == S_ValueTask1) return t->args[0];
  if (s == S_Task || s == S_ValueTask) return SpecialTy(S_Void);
  if (t->k == TK::Dynamic) return t;
  if (t->k == TK::Missing) {
    if ((t->name == "Task" || t->name == "ValueTask")) return t->args.size() == 1 ? t->args[0] : SpecialTy(S_Void);
    return nullptr;
  }
  if (TyP b = AsBase(t, S_Task1)) return b->args[0];
  Found f;
  FindMembers(t, "GetAwaiter", kNone, L_NoAccess, f);
  for (auto& m : f.all) {
    if (m.s->kind != DeclKind::Method || !SigOf(m.s).params.empty()) continue;
    Found g;
    FindMembers(MemberType(m), "GetResult", kNone, L_NoAccess, g);
    for (auto& n : g.all)
      if (n.s->kind == DeclKind::Method && SigOf(n.s).params.empty()) return MemberType(n);
  }
  return nullptr;
}

TyP Binder::ElementType(TyP t) {
  if (!t) return unknown_;
  switch (t->k) {
    case TK::Array: case TK::Pointer: return t->elem;
    case TK::Dynamic: return t;
    case TK::Missing: case TK::Unknown: return unknown_;
    default: break;
  }
  if (Sp(t) == S_String) return SpecialTy(S_Char);
  if (Sp(t) == S_Span || Sp(t) == S_ReadOnlySpan) return t->args[0];
  // GetEnumerator().Current, then the interfaces
  if (t->k == TK::Named && t->def->kind != DeclKind::Interface) {
    for (const char* get : {"GetEnumerator", "GetAsyncEnumerator"}) {
      Found f;
      FindMembers(t, get, kNone, L_NoAccess, f);
      for (auto& m : f.all) {
        if (m.s->kind != DeclKind::Method || m.s->flags & (F_Private | F_Protected | F_Internal | F_Static)) continue;
        const Sig& g = SigOf(m.s);
        if (std::any_of(g.params.begin(), g.params.end(), [](auto& p) { return !(p.flags & (F_Optional | F_Rest)); })) continue;
        Found c;
        FindMembers(MemberType(m), "Current", kNone, L_NoAccess, c);
        for (auto& p : c.all)
          if (p.s->kind == DeclKind::Property) return MemberType(p);
      }
    }
  }
  bool unknown = false;
  if (TyP b = AsBase(t, S_IEnumerable1, &unknown)) return b->args[0];
  if (TyP b = AsBase(t, S_IAsyncEnumerable1, &unknown)) return b->args[0];
  if (!unknown && AsBase(t, S_IEnumerable)) return SpecialTy(S_Object);
  return unknown_;
}

// ---------------------------------------------------------------- applicability
Tri Binder::ConvArg(const Arg& a, TyP to, bool refParam, uint32_t flags) {
  if (a.outVar) {
    if (!refParam) return Tri::No;
    const Decl& d = cur_->u->decls[ExprOf(cur_, a.e).decl];
    if (!d.type) return Tri::Yes;
    TyP t = TypeAt(cur_, d.type, ExprOf(cur_, a.e).decl);
    return Same(t, to) ? Tri::Yes : Known(t) && Known(to) ? Tri::No : Tri::Maybe;
  }
  if (a.byRef != refParam) {
    if (a.byRef) return Tri::No;                       // ref given, none wanted
    if (a.fixed) return Same(a.fixed, to) ? Tri::Maybe : Conv(a.fixed, to);
    if (flags & F_Setter) return Tri::No;              // out
    if (!(flags & F_Readonly)) return Min(ConvE(a.e, to), Tri::Maybe);  // `in` is not told apart everywhere
    return ConvE(a.e, to);
  }
  if (a.byRef) {
    TyP t = a.fixed ? a.fixed : TypeOf(a.e);
    if (Sp(t) == S_None && a.e) {
      const Expr& x = ExprOf(cur_, a.e);
      if (x.kind == ExprKind::Name && cur_->Str(x.name) == "_") return Tri::Yes;
    }
    return Same(t, to) ? Tri::Yes : Known(t) && Known(to) && t->k != TK::Dynamic ? Tri::No : Tri::Maybe;
  }
  if (a.fixed) return Conv(a.fixed, to);
  return ConvE(a.e, to);
}

static bool Mentions(TyP t, const std::vector<TyP>& ps, int depth = 0) {
  if (depth > 12) return false;
  if (t->k == TK::Param) return std::find(ps.begin(), ps.end(), t) != ps.end();
  if (t->elem && Mentions(t->elem, ps, depth + 1)) return true;
  for (TyP a : t->args)
    if (Mentions(a, ps, depth + 1)) return true;
  return false;
}

struct InferState {
  struct Bounds {
    std::vector<TyP> exact, lower, upper;
    TyP fixed = nullptr;
    bool open = false;  // something unknown was given for it
  };
  Binder& b;
  const std::vector<TyP>& tps;
  std::vector<Bounds> v;

  Bounds* Of(TyP t) {
    if (t->k != TK::Param) return nullptr;
    for (size_t i = 0; i < tps.size(); i++)
      if (tps[i] == t) return &v[i];
    return nullptr;
  }
  static void Add(std::vector<TyP>& to, TyP t) {
    if (std::find(to.begin(), to.end(), t) == to.end()) to.push_back(t);
  }
  void Unknown(TyP to, int depth = 0) {
    if (depth > 12) return;
    if (auto* x = Of(to)) return void(x->open = true);
    if (to->elem) Unknown(to->elem, depth + 1);
    for (TyP a : to->args) Unknown(a, depth + 1);
  }
  // kind: 0 exact, 1 lower, 2 upper
  void Go(TyP from, TyP to, int kind, int depth = 0) {
    if (depth > 12 || !Mentions(to, tps)) return;
    if (!from || from->k == TK::Unknown || from->k == TK::Dynamic || (from->k == TK::Missing && !(to->k == TK::Param))) {
      if (from && from->k == TK::Dynamic && Of(to)) return Add(kind == 0 ? Of(to)->exact : Of(to)->lower, from);
      return Unknown(to);
    }
    if (auto* x = Of(to)) {
      if (from->k == TK::Missing) x->open = true;
      return Add(kind == 0 ? x->exact : kind == 1 ? x->lower : x->upper, from);
    }
    if (Binder::Sp(to) == S_Nullable) {
      if (Binder::Sp(from) == S_Nullable) return Go(from->args[0], to->args[0], kind, depth + 1);
      if (kind == 1) return Go(from, to->args[0], kind, depth + 1);
      return;
    }
    if (to->k == TK::Tuple) {
      if (from->k == TK::Tuple && from->args.size() == to->args.size())
        for (size_t i = 0; i < to->args.size(); i++) Go(from->args[i], to->args[i], kind == 0 ? 0 : 1, depth + 1);
      return;
    }
    if (to->k == TK::Array) {
      if (from->k == TK::Array) Go(from->elem, to->elem, kind && b.IsRef(from->elem) ? kind : 0, depth + 1);
      return;
    }
    if (to->k == TK::Pointer) {
      if (from->k == TK::Pointer) Go(from->elem, to->elem, 0, depth + 1);
      return;
    }
    if (to->k != TK::Named) return;
    if (from->k == TK::Array && to->args.size() == 1) {
      const Special s = Binder::Sp(to);
      if (s == S_Span || s == S_ReadOnlySpan) return b.Spans() ? Go(from->elem, to->args[0], 0, depth + 1) : (void)0;
      if (s == S_IEnumerable1 || s == S_IList1 || s == S_ICollection1 || s == S_IReadOnlyList1 || s == S_IReadOnlyCollection1)
        return Go(from->elem, to->args[0], kind && b.IsRef(from->elem) ? kind : 0, depth + 1);
    }
    if (Binder::Sp(to) == S_ReadOnlySpan && kind == 1 && b.Spans()) {
      if (Binder::Sp(from) == S_Span) return Go(from->args[0], to->args[0], 0, depth + 1);
      if (Binder::Sp(from) == S_String) return Go(b.SpecialTy(S_Char), to->args[0], 0, depth + 1);
    }
    TyP same = nullptr;
    bool unknown = false;
    if (kind == 2) {
      // `to` seen as what `from` is
      TyP u = b.AsBase(to, from->k == TK::Named ? from->def : nullptr, &unknown);
      if (!u || from->k != TK::Named) return;
      for (size_t i = 0; i < u->args.size() && i < from->args.size(); i++) Go(from->args[i], u->args[i], 0, depth + 1);
      return;
    }
    if (from->k == TK::Named && from->def == to->def) same = from;
    else if (kind == 1) {
      std::vector<TyP> all;
      b.AllBases(from, all, &unknown);
      for (TyP x : all) {
        if (x->k != TK::Named) continue;
        if (x->def != to->def && !(x->def->library && to->def->library && x->def->name == to->def->name && x->def->ns == to->def->ns && x->def->arity == to->def->arity)) continue;
        if (same && !b.Same(same, x)) return;  // not unique: no inference
        same = x;
      }
    } else if (from->def && from->def->library && to->def->library && from->def->name == to->def->name && from->def->ns == to->def->ns) {
      same = from;
    }
    if (!same) {
      if (unknown) Unknown(to);
      return;
    }
    const bool varies = to->def->kind == DeclKind::Interface || to->def->kind == DeclKind::Delegate;
    for (size_t i = 0; i < to->args.size() && i < same->args.size(); i++) {
      int k = 0;
      if (varies && kind && b.IsRef(same->args[i])) {
        const uint32_t f = Variance(to->def, i);
        k = f & F_Getter ? kind : f & F_Setter ? 3 - kind : 0;
      }
      Go(same->args[i], to->args[i], k, depth + 1);
    }
  }
  // Picks the type for parameter i. false: there is none.
  bool Fix(size_t i) {
    Bounds& x = v[i];
    std::vector<TyP> all;
    for (auto* l : {&x.exact, &x.lower, &x.upper})
      for (TyP t : *l)
        if (std::none_of(all.begin(), all.end(), [&](TyP o) { return b.Same(o, t); })) all.push_back(t);
    if (all.empty()) return x.open ? (x.fixed = b.Unknown(), true) : false;
    std::vector<TyP> ok;
    for (TyP t : all) {
      bool fits = true;
      for (TyP e : x.exact) fits &= b.Same(e, t);
      for (TyP l : x.lower) fits &= b.Conv(l, t) != Tri::No;
      for (TyP u : x.upper) fits &= b.Conv(t, u) != Tri::No;
      if (fits) ok.push_back(t);
    }
    if (ok.empty()) return false;
    TyP best = nullptr;
    int n = 0;
    for (TyP t : ok) {
      bool top = true;
      for (TyP o : ok) top &= b.Conv(o, t) != Tri::No;
      if (top && (!best || !b.Same(best, t))) best = t, n++;
    }
    if (n > 1) {  // (dynamic, or the direction could not be told)
      x.fixed = b.Unknown();
      return true;
    }
    if (!best) return false;
    x.fixed = best;
    return true;
  }
};

// Finds the type arguments of a generic function from what is passed to it.
bool Binder::Infer(Cand& c, const std::vector<Arg>& args, const std::vector<TyP>& ptys) {
  const auto& tps = c.sig->tparams;
  InferState st{*this, tps, std::vector<InferState::Bounds>(tps.size())};
  struct Late {
    size_t arg;
    DelegateSig d;
    bool done = false;
  };
  std::vector<Late> late;
  std::function<void(ExprId, TyP, int)> value = [&](ExprId e, TyP to, int depth) {
    const Expr& x = ExprOf(cur_, e);
    if (depth > 8 || !Mentions(to, tps)) return;
    if (x.kind == ExprKind::NamedArg) return value(x.a, to, depth + 1);
    if (x.kind == ExprKind::Tuple && to->k == TK::Tuple && to->args.size() == x.args.count) {
      for (uint32_t i = 0; i < x.args.count; i++) value(cur_->u->lists[x.args.first + i], to->args[i], depth + 1);
      return;
    }
    const Res& r = Bind(e);
    if (r.k == Res::Collection) {
      TyP el = to->k == TK::Array ? to->elem : nullptr;
      if (!el && to->k == TK::Named && to->args.size() == 1) el = to->args[0];
      if (el)
        for (uint32_t i = 0; i < x.args.count; i++) {
          ExprId a = cur_->u->lists[x.args.first + i];
          const Expr& ax = ExprOf(cur_, a);
          if (ax.kind == ExprKind::Spread) st.Go(ElementType(TypeOf(ax.a)), el, 1);
          else value(a, el, depth + 1);
        }
      return;
    }
    if (r.k == Res::Value) return st.Go(r.ty ? r.ty : unknown_, to, 1);
    if (r.k == Res::None || r.k == Res::Type || r.k == Res::Ns) return st.Unknown(to);
    if (x.kind == ExprKind::Cond) value(x.b, to, depth + 1), value(x.c, to, depth + 1);
  };
  for (size_t i = 0; i < args.size(); i++) {
    const Arg& a = args[i];
    TyP p = ptys[i];
    if (!p || !Mentions(p, tps)) continue;
    if (a.fixed) {
      st.Go(a.fixed, p, a.byRef ? 0 : 1);
      continue;
    }
    if (a.outVar) {
      const Decl& d = cur_->u->decls[ExprOf(cur_, a.e).decl];
      if (d.type) st.Go(TypeAt(cur_, d.type, ExprOf(cur_, a.e).decl), p, 0);
      continue;
    }
    const Expr& x = ExprOf(cur_, a.e);
    if (x.kind == ExprKind::Lambda) {
      if (st.Of(p)) {  // f(T t) with a lambda: its own delegate type, when it says all its types
        value(a.e, p, 0);
        continue;
      }
      DelegateSig d = SigOfDelegate(p);
      if (!d.ok) continue;
      size_t n = 0;
      for (DeclId q = cur_->First(x.decl); q != kNone; q = cur_->Next(q)) {
        const Decl& pd = cur_->u->decls[q];
        if (pd.kind != DeclKind::Param || pd.flags & F_Implicit) continue;
        if (n < d.params.size() && pd.type) st.Go(TypeAt(cur_, pd.type, q), d.params[n], 0);
        n++;
      }
      late.push_back({i, d});
      continue;
    }
    if (!a.byRef && Bind(a.e).k == Res::Methods) {
      DelegateSig d = SigOfDelegate(p);
      if (d.ok) late.push_back({i, d});
      continue;
    }
    if (a.byRef) st.Go(TypeOf(a.e), p, 0);
    else value(a.e, p, 0);
  }
  auto fixedAll = [&](TyP t) {
    for (size_t i = 0; i < tps.size(); i++)
      if (!st.v[i].fixed && Mentions(t, {tps[i]})) return false;
    return true;
  };
  auto now = [&] {
    std::vector<TyP> to;
    for (auto& x : st.v) to.push_back(x.fixed);
    return to;
  };
  auto put = [&](TyP t) {
    std::vector<TyP> from, to;
    for (size_t i = 0; i < tps.size(); i++)
      if (st.v[i].fixed) from.push_back(tps[i]), to.push_back(st.v[i].fixed);
    return Subst(t, nullptr, &from, &to);
  };
  bool failed = false;
  for (size_t round = 0; round < tps.size() + late.size() + 2 && !Stop(); round++) {
    // a parameter that an unfinished lambda gives depends on that lambda's own parameters
    bool any = false;
    std::vector<size_t> ready, fallback;
    for (size_t i = 0; i < tps.size(); i++) {
      if (st.v[i].fixed) continue;
      any = true;
      bool waits = false, needed = false;
      for (auto& l : late) {
        if (l.done) continue;
        bool in = std::any_of(l.d.params.begin(), l.d.params.end(), [&](TyP p) { return Mentions(p, {tps[i]}); });
        bool out = l.d.ret && Mentions(l.d.ret, {tps[i]});
        if (out && !std::all_of(l.d.params.begin(), l.d.params.end(), fixedAll)) waits = true;
        if (out && !in && std::all_of(l.d.params.begin(), l.d.params.end(), fixedAll)) waits = true;  // about to be known
        needed |= in;
      }
      bool has = !st.v[i].exact.empty() || !st.v[i].lower.empty() || !st.v[i].upper.empty() || st.v[i].open;
      if (!waits) ready.push_back(i);
      else if (needed && has) fallback.push_back(i);
    }
    bool moved = false;
    for (auto& l : late) {
      if (l.done || !std::all_of(l.d.params.begin(), l.d.params.end(), fixedAll)) continue;
      l.done = moved = true;
      if (!l.d.ret || !Mentions(l.d.ret, tps)) continue;
      std::vector<TyP> ps;
      for (TyP p : l.d.params) ps.push_back(put(p));
      const Arg& a = args[l.arg];
      if (ExprOf(cur_, a.e).kind == ExprKind::Lambda) {
        const Decl& f = cur_->u->decls[ExprOf(cur_, a.e).decl];
        size_t n = 0;
        for (DeclId q = cur_->First(ExprOf(cur_, a.e).decl); q != kNone; q = cur_->Next(q)) n += cur_->u->decls[q].kind == DeclKind::Param;
        if (n != ps.size()) return false;
        TyP r = LambdaResult(a.e, ps);
        if (r && r->k == TK::Unknown) {
          // literals, new() and the like say nothing; anything else may
          bool silent = f.returns.count > 0;
          for (uint32_t k = 0; k < f.returns.count && silent; k++) {
            Res::K rk = Res::None;
            if (Enter(a.e, ps)) rk = Bind(cur_->u->lists[f.returns.first + k]).k, Leave();
            silent = rk != Res::None && rk != Res::Value;
          }
          if (!silent) st.Unknown(l.d.ret);
        } else if (r) {
          // (a lambda can stand for both Func<Task<T>> and Func<T>: its result is matched as it is)
          st.Go(r, l.d.ret, 1);
        }
      } else {
        const Res& g = Bind(a.e);
        std::vector<Arg> as;
        for (TyP p : ps) {
          Arg q;
          q.fixed = p;
          as.push_back(q);
        }
        bool fits = false;
        auto best = Overload(g.syms, as, {}, fits);
        if (fits && best.size() == 1) st.Go(Subst(best[0].sig->ret, best[0].m.in, &best[0].sig->tparams, &best[0].targs), l.d.ret, 1);
        else if (fits) st.Unknown(l.d.ret);
      }
    }
    if (!any) break;
    if (moved) continue;
    if (ready.empty()) ready = fallback;
    if (ready.empty()) break;
    for (size_t i : ready)
      if (!st.Fix(i)) failed = true, st.v[i].fixed = unknown_;
    if (failed) break;
  }
  c.targs = now();
  for (TyP& t : c.targs)
    if (!t) failed = true, t = unknown_;
  return !failed;
}

// Can the function be called like this? Fills in the rest of `c`.
// Identity, reference and boxing conversions only.
Tri Binder::ConvReceiver(TyP f, TyP to) {
  if (f->k == TK::Dynamic) return Tri::No;
  if (!Same(f, to)) {
    if (Numeric(Sp(f)) && Numeric(Sp(to))) return Tri::No;
    if (!Spans() && (Sp(to) == S_Span || Sp(to) == S_ReadOnlySpan)) return Tri::No;
  }
  if (Sp(to) == S_Nullable && Sp(f) != S_Nullable) return Tri::No;
  return ConvStd(f, to, 0);
}

bool Binder::Satisfied(const Cand& c) {
  const Sig& g = *c.sig;
  for (size_t i = 0; i < g.tparams.size(); i++) {
    TyP a = c.targs[i];
    const Sym o = g.tparams[i]->owner;
    if (!Known(a) || !o || a->k == TK::Dynamic) continue;
    // (an overriding method does not repeat the constraints of its type parameters)
    const bool inherits = a->k == TK::Param && a->owner && a->owner->parent != kNone && a->owner.s->u->decls[a->owner->parent].flags & F_Override;
    if (o->flags & F_Sealed && (!IsValue(a) || Sp(a) == S_Nullable) && !inherits) return false;
    if (o->flags & F_Ref && !IsRef(a) && !inherits) return false;
    for (uint32_t k = 0; k < o->bases.count; k++) {
      TyP b = Subst(TypeAt(o.s, o.s->u->lists[o->bases.first + k], o->parent, InConstraints(o)), c.m.in, &g.tparams, &c.targs);
      if (b->k == TK::Named && ConvStd(a, b, 0) == Tri::No && !inherits) return false;
    }
  }
  return true;
}

bool Binder::Takes(const MemberRef& m, TyP receiver) {
  steps_ += 2;
  const Sig& g = SigOf(m.s);
  if (!g.receiver || g.params.empty()) return false;
  Cand c;
  c.m = m, c.sig = &g;
  TyP p = g.params[0].ty;
  if (!g.tparams.empty()) {
    std::vector<Arg> one(1);
    one[0].fixed = receiver;
    Infer(c, one, {p});  // (says no as well when a type parameter is not in there)
    c.targs.resize(g.tparams.size(), unknown_);
    if (Known(receiver))
      for (size_t i = 0; i < c.targs.size(); i++)
        if (!Known(c.targs[i]) && Mentions(p, {g.tparams[i]})) return false;
    if (Sp(receiver) == S_String && Sp(p) == S_ReadOnlySpan && p->args[0]->k == TK::Param) return false;  // (the element is not inferred from a string)
    p = Subst(p, nullptr, &g.tparams, &c.targs);
  }
  return ConvReceiver(receiver, p) != Tri::No && Satisfied(c);
}

bool Binder::Applicable(Cand& c, const std::vector<Arg>& args, std::span<const TyP> targs) {
  steps_ += 2;
  c.sig = &SigOf(c.m.s);
  const Sig& g = *c.sig;
  if (!targs.empty() && targs.size() != g.tparams.size()) return false;
  const size_t n = g.params.size();
  const bool rest = n && (g.params[n - 1].flags & F_Rest);
  // which parameter takes which argument, in the normal form or with the last one spread out
  auto place = [&](bool expanded) {
    c.map.assign(args.size(), -1);
    std::vector<char> used(n, 0);
    bool named = false;
    for (size_t i = 0; i < args.size(); i++) {
      size_t p = i;
      if (!args[i].name.empty()) {
        for (p = 0; p < n && g.params[p].name != args[i].name; p++) {}
        if (p == n) return false;
        named |= p != i;
      } else if (named) {
        return false;
      } else if (expanded && i >= n - 1) {
        p = n - 1;
      }
      if (p >= n || (used[p] && !(expanded && p == n - 1))) return false;
      used[p] = 1, c.map[i] = (int)p;
    }
    c.defaults = 0;
    for (size_t p = 0; p < n; p++)
      if (!used[p]) {
        if (expanded && p == n - 1) continue;
        if (!(g.params[p].flags & F_Optional)) return false;
        c.defaults++;
      }
    return true;
  };
  auto test = [&](bool expanded) {
    if (!place(expanded)) return false;
    c.expanded = expanded, c.ok = Tri::Yes;
    std::vector<TyP> open(args.size());
    for (size_t i = 0; i < args.size(); i++) {
      TyP t = Subst(g.params[(size_t)c.map[i]].ty, c.m.in);
      if (expanded && (size_t)c.map[i] == n - 1) t = t->k == TK::Array ? t->elem : ElementType(t);
      open[i] = t;
    }
    c.targs.assign(targs.begin(), targs.end());
    if (g.tparams.size() && targs.empty()) {
      if (!Infer(c, args, open)) return false;
      for (TyP t : c.targs)
        if (!Known(t)) c.ok = Tri::Maybe;
    }
    c.ptys.resize(args.size());
    for (size_t i = 0; i < args.size(); i++) {
      const ParamInfo& p = g.params[(size_t)c.map[i]];
      c.ptys[i] = g.tparams.empty() ? open[i] : Subst(open[i], nullptr, &g.tparams, &c.targs);
      if (g.receiver && i == 0 && args[0].fixed) {
        c.ok = Min(c.ok, ConvReceiver(args[0].fixed, c.ptys[i]));
      } else {
        c.ok = Min(c.ok, ConvArg(args[i], c.ptys[i], (p.flags & F_Ref) != 0, p.flags));
      }
      if (c.ok == Tri::No) return false;
    }
    return Satisfied(c);
  };
  if (test(false)) return true;
  return rest && test(true);
}

// ---------------------------------------------------------------- which one is better
int Binder::BetterTarget(TyP x, TyP y) {
  if (Same(x, y)) return 0;
  if (!Known(x) || !Known(y)) return 0;
  // spans: ReadOnlySpan<T> before Span<T>
  if (Sp(x) == S_ReadOnlySpan && Sp(y) == S_Span) return -1;
  if (Sp(y) == S_ReadOnlySpan && Sp(x) == S_Span) return 1;
  Tri a = Conv(x, y), b = Conv(y, x);
  if (a == Tri::Yes && b == Tri::No) return -1;
  if (b == Tri::Yes && a == Tri::No) return 1;
  if (a == Tri::Maybe || b == Tri::Maybe) return 0;
  if ((Sp(x) == S_Task1 && Sp(y) == S_Task1) || (Sp(x) == S_ValueTask1 && Sp(y) == S_ValueTask1)) return BetterTarget(x->args[0], y->args[0]);
  auto sign = [](Special s) { return s == S_SByte || s == S_Short || s == S_Int || s == S_Long || s == S_NInt; };
  auto unsign = [](Special s) { return s == S_Byte || s == S_UShort || s == S_UInt || s == S_ULong || s == S_NUInt; };
  const Special p = Sp(Unwrap(x)), q = Sp(Unwrap(y));
  if (sign(p) && unsign(q)) return -1;
  if (sign(q) && unsign(p)) return 1;
  return 0;
}

// C# 14: an array or a string is a span before it is a sequence or an object.
int Binder::BetterSpan(TyP from, TyP x, TyP y) {
  if (!Spans() || (from->k != TK::Array && Sp(from) != S_String && Sp(from) != S_Span)) return 0;
  auto span = [](TyP t) { return Sp(t) == S_Span || Sp(t) == S_ReadOnlySpan; };
  return span(x) && !span(y) ? -1 : span(y) && !span(x) ? 1 : 0;
}

int Binder::BetterConv(const Arg& a, TyP x, TyP y) {
  if (Same(x, y)) return 0;
  if (a.outVar) return 0;
  ExprId e = a.e;
  if (!a.fixed) {
    const Expr& ex = ExprOf(cur_, e);
    if (ex.kind == ExprKind::Lambda) {
      DelegateSig p = SigOfDelegate(x), q = SigOfDelegate(y);
      if (!p.ok || !q.ok) return p.ok ? -1 : q.ok ? 1 : 0;
      if (Sp(x) == S_Expression != (Sp(y) == S_Expression)) return 0;
      if (p.params.size() != q.params.size()) return 0;
      for (size_t i = 0; i < p.params.size(); i++)
        if (!Same(p.params[i], q.params[i])) return BetterTarget(x, y);
      const bool pv = Sp(p.ret) == S_Void, qv = Sp(q.ret) == S_Void;
      if (pv != qv) return pv ? 1 : -1;
      if (pv) return 0;
      const Decl& f = cur_->u->decls[ex.decl];
      TyP r = LambdaResult(e, p.params);
      if (r && Known(r)) {
        if (Same(r, p.ret) && !Same(r, q.ret)) return -1;
        if (Same(r, q.ret) && !Same(r, p.ret)) return 1;
      }
      if (f.flags & F_Async) {
        if (Sp(p.ret) == S_Task1 && Sp(q.ret) == S_ValueTask1) return -1;
        if (Sp(q.ret) == S_Task1 && Sp(p.ret) == S_ValueTask1) return 1;
      }
      return BetterTarget(p.ret, q.ret);
    }
    const Res& r = Bind(e);
    if (r.k == Res::Collection) {
      auto elem = [&](TyP t) { return t->k == TK::Array ? t->elem : Sp(t) == S_Span || Sp(t) == S_ReadOnlySpan ? t->args[0] : nullptr; };
      const bool sx = Sp(x) == S_Span || Sp(x) == S_ReadOnlySpan, sy = Sp(y) == S_Span || Sp(y) == S_ReadOnlySpan;
      if (sx && !sy && elem(x)) return -1;
      if (sy && !sx && elem(y)) return 1;
      return BetterTarget(x, y);
    }
    if (ex.kind == ExprKind::Template) {
      auto handler = [&](TyP t) { return t->k == TK::Named && t->def->name.ends_with("InterpolatedStringHandler"); };
      if (handler(x) && !handler(y)) return -1;
      if (handler(y) && !handler(x)) return 1;
    }
    if (r.k == Res::Value && r.ty) {
      if (Same(r.ty, x)) return -1;
      if (Same(r.ty, y)) return 1;
      if (!Known(r.ty)) return 0;
      if (int s = BetterSpan(r.ty, x, y)) return s;
    }
    if (ex.kind == ExprKind::Tuple && Unwrap(x)->k == TK::Tuple && Unwrap(y)->k == TK::Tuple && r.k != Res::Value) return 0;
  } else {
    if (Same(a.fixed, x)) return -1;
    if (Same(a.fixed, y)) return 1;
    if (int s = BetterSpan(a.fixed, x, y)) return s;
  }
  return BetterTarget(x, y);
}

bool Binder::MoreSpecific(TyP a, TyP b) {
  if (a->k == TK::Param) return false;
  if (b->k == TK::Param) return true;
  if (a->k != b->k || a->args.size() != b->args.size()) return false;
  bool more = false;
  if (a->elem && b->elem) {
    if (MoreSpecific(b->elem, a->elem)) return false;
    more |= MoreSpecific(a->elem, b->elem);
  }
  for (size_t i = 0; i < a->args.size(); i++) {
    if (MoreSpecific(b->args[i], a->args[i])) return false;
    more |= MoreSpecific(a->args[i], b->args[i]);
  }
  return more;
}

// < 0: a is better, > 0: b, 0: neither
int Binder::Better(const Cand& a, const Cand& b, const std::vector<Arg>& args) {
  bool ab = false, ba = false, same = true;
  for (size_t i = 0; i < args.size(); i++) {
    if (!Same(a.ptys[i], b.ptys[i])) same = false;
    int r = BetterConv(args[i], a.ptys[i], b.ptys[i]);
    ab |= r < 0, ba |= r > 0;
  }
  if (ab != ba) return ab ? -1 : 1;
  if (ab) return 0;
  if (!same) return 0;
  if (a.sig->tparams.empty() != b.sig->tparams.empty()) return a.sig->tparams.empty() ? -1 : 1;
  if (a.expanded != b.expanded) return a.expanded ? 1 : -1;
  if (a.expanded && a.sig->params.size() != b.sig->params.size()) return a.sig->params.size() > b.sig->params.size() ? -1 : 1;
  if ((a.defaults == 0) != (b.defaults == 0)) return a.defaults ? 1 : -1;
  // the more specific declaration
  auto open = [&](const Cand& c, size_t i) {
    TyP t = c.sig->params[(size_t)c.map[i]].ty;
    return c.expanded && (size_t)c.map[i] == c.sig->params.size() - 1 && t->elem ? t->elem : t;
  };
  for (size_t i = 0; i < args.size(); i++) {
    ab |= MoreSpecific(open(a, i), open(b, i));
    ba |= MoreSpecific(open(b, i), open(a, i));
  }
  if (ab != ba) return ab ? -1 : 1;
  // `params` with a span before one with an array; by value before `in`
  if (a.expanded && b.expanded) {
    const bool x = a.sig->params.back().ty->k == TK::Array, y = b.sig->params.back().ty->k == TK::Array;
    if (x != y) return x ? 1 : -1;
  }
  for (size_t i = 0; i < args.size(); i++) {
    const bool x = a.sig->params[(size_t)a.map[i]].flags & F_Ref, y = b.sig->params[(size_t)b.map[i]].flags & F_Ref;
    if (x != y && !args[i].byRef) return x ? 1 : -1;
  }
  return 0;
}

// The members of the group that can be meant: one when the language settles it, more when something is not known.
// fits: false when none can be called like this; then all that take this number of arguments are given.
std::vector<Cand> Binder::Overload(const std::vector<MemberRef>& group, const std::vector<Arg>& args, std::span<const TyP> targs, bool& fits) {
  std::vector<Cand> ok;
  fits = false;
  if (++depth_ > 90) return depth_--, ok;
  ScopeExit leave{[&] { depth_--; }};
  for (const MemberRef& m : group) {
    if (m.s->kind != DeclKind::Method && m.s->kind != DeclKind::Function && m.s->kind != DeclKind::Constructor && m.s->kind != DeclKind::Indexer &&
        m.s->kind != DeclKind::Operator)
      continue;
    Cand c;
    c.m = m;
    if (Applicable(c, args, targs)) ok.push_back(std::move(c));
    if (Stop()) break;
  }
  if (ok.empty()) {
    for (const MemberRef& m : group) {
      const Sig& g = SigOf(m.s);
      size_t need = 0;
      for (auto& p : g.params) need += !(p.flags & (F_Optional | F_Rest));
      bool count = args.size() >= need && (args.size() <= g.params.size() || (!g.params.empty() && g.params.back().flags & F_Rest));
      if (!count || (!targs.empty() && targs.size() != g.tparams.size())) continue;
      Cand c;
      c.m = m, c.sig = &g, c.ok = Tri::No;
      c.targs.assign(targs.begin(), targs.end());
      c.targs.resize(g.tparams.size(), unknown_);
      ok.push_back(std::move(c));
    }
    if (ok.empty())
      for (const MemberRef& m : group) {
        Cand c;
        c.m = m, c.sig = &SigOf(m.s), c.ok = Tri::No;
        c.targs.assign(c.sig->tparams.size(), unknown_);
        ok.push_back(std::move(c));
      }
    return ok;
  }
  fits = true;
  // what a derived type declares comes before what its bases do
  int nearest = INT_MAX;
  for (auto& c : ok)
    if (c.ok == Tri::Yes && c.m.s->kind != DeclKind::Constructor) nearest = std::min(nearest, c.m.depth);
  std::erase_if(ok, [&](const Cand& c) { return c.m.depth > nearest && !(c.m.in && c.m.in->k == TK::Named && c.m.in->def->kind == DeclKind::Interface); });
  if (ok.size() == 1) return ok;
  std::vector<char> worse(ok.size(), 0);
  for (size_t i = 0; i < ok.size(); i++)
    for (size_t k = i + 1; k < ok.size() && !Stop(); k++) {
      int r = Better(ok[i], ok[k], args);
      if (r < 0 && ok[i].ok == Tri::Yes) worse[k] = 1;
      if (r > 0 && ok[k].ok == Tri::Yes) worse[i] = 1;
      // the same signature from two interfaces, or a library's twin
    }
  std::vector<Cand> best;
  for (size_t i = 0; i < ok.size(); i++)
    if (!worse[i]) best.push_back(std::move(ok[i]));
  if (best.empty()) return ok;
  return best;
}

}  // namespace lang::cs
