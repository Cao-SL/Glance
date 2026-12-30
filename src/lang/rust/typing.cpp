// Rust: types: from what is written, comparing them, solving for what is not known yet (see check.h).
#pragma optimize("s", on)
#include "check.h"

namespace lang::rust {
using sv = std::string_view;

T Check::Make(Ty t) {
  auto look = [&](T x) {
    if (x) t.flex |= x->flex, t.gen |= x->gen;
  };
  t.flex = t.k == TK::Var || t.k == TK::Proj, t.gen = t.k == TK::Param;
  look(t.a);
  for (T x : t.args) look(x);
  for (auto& b : t.bounds) {
    for (T x : b.args) look(x);
    for (auto& [n, x] : b.assoc) look(x);
  }
  for (auto& [k, x] : t.sub.v) look(x);
  if (pool_.n > 200000) stop_ = true;
  return pool_.Put(std::move(t));
}

T Check::MakeRef(T a, bool mut) {
  Ty t{TK::Ref};
  t.a = a, t.lit = mut;
  return Make(std::move(t));
}
T Check::MakePrim(uint32_t p) {
  if (!prims_[p]) {
    Ty t{TK::Prim};
    t.n = p;
    prims_[p] = Make(std::move(t));
  }
  return prims_[p];
}
T Check::MakeAdt(const Item& def, std::vector<T> args) {
  if (!def) return nullptr;
  std::vector<DeclId> ps;
  if (args.size() < TypeChildren(def, ps)) return TypeOfItem(def, &args);
  Ty t{TK::Adt};
  t.def = def, t.args = std::move(args);
  return Make(std::move(t));
}
T Check::MakeKnown(const char* path, std::vector<T> args) { return MakeAdt(Known(path), std::move(args)); }
T Check::Unit0() { return unit_ ? unit_ : unit_ = Make({TK::Tuple}); }
T Check::Never() { return never_ ? never_ : never_ = Make({TK::Never}); }
T Check::Fresh(uint8_t lit) {
  Ty t{TK::Var};
  t.lit = lit, t.n = (uint32_t)vars_.size();
  vars_.push_back(nullptr);
  return Make(std::move(t));
}

T Check::Shallow(T t) {
  for (int n = 0; t && n < 50; n++) {
    if (t->k == TK::Var) {
      if (!vars_[t->n]) return t;
      t = vars_[t->n];
    } else if (t->k == TK::Proj) {
      const T x = Projected(t);
      if (x == t) return t;
      t = x;
    } else {
      return t;
    }
  }
  return t;
}

T Check::Deep(T t, int depth) {
  t = Shallow(t);
  if (!t || !t->flex || depth > 12) return t;
  Ty x = *t;
  if (x.a) x.a = Deep(x.a, depth + 1);
  for (T& a : x.args) a = Deep(a, depth + 1);
  for (auto& b : x.bounds) {
    for (T& a : b.args) a = Deep(a, depth + 1);
    for (auto& [n, a] : b.assoc) a = Deep(a, depth + 1);
  }
  for (auto& [n, a] : x.sub.v) a = Deep(a, depth + 1);
  return t->k == TK::Var ? t : Make(std::move(x));
}

T Check::Apply(T t, const Subst& s, int depth) {
  if (!t || !t->gen || s.v.empty() || depth > 20) return t;
  if (t->k == TK::Param) {
    const T x = s.Get(t->def);
    return x ? x : t;
  }
  Ty x = *t;
  if (x.a) x.a = Apply(x.a, s, depth + 1);
  for (T& a : x.args) a = Apply(a, s, depth + 1);
  for (auto& b : x.bounds) {
    for (T& a : b.args) a = Apply(a, s, depth + 1);
    for (auto& [n, a] : b.assoc) a = Apply(a, s, depth + 1);
  }
  for (auto& [n, a] : x.sub.v) a = Apply(a, s, depth + 1);
  return Make(std::move(x));
}

bool Check::Mentions(T t, const std::function<bool(T)>& f, int depth) {
  if (!t || depth > 12) return false;
  if (t->k == TK::Var && vars_[t->n]) return Mentions(vars_[t->n], f, depth + 1);
  if (f(t)) return true;
  if (Mentions(t->a, f, depth + 1)) return true;
  for (T a : t->args)
    if (Mentions(a, f, depth + 1)) return true;
  for (auto& b : t->bounds) {
    for (T a : b.args)
      if (Mentions(a, f, depth + 1)) return true;
    for (auto& [n, a] : b.assoc)
      if (Mentions(a, f, depth + 1)) return true;
  }
  return false;
}

// ---------------------------------------------------------------- what is written
std::vector<T> Check::LowerArgs(FileId f, List args, const Item& scope, int depth) {
  std::vector<T> v;
  const Info* in = File(f);
  for (uint32_t k = 0; in && k < args.count; k++) {
    const TypeId a = in->u->lists[args.first + k];
    if (in->u->types[a].kind != TypeKind::Named) v.push_back(Lower(f, a, scope, depth + 1));
  }
  return v;
}

T Check::SelfOf(const Item& scope) {
  const Info* in = File(scope.f);
  if (!in) return nullptr;
  for (DeclId d = scope.d; d != kNone; d = in->u->decls[d].parent) {
    const Decl& x = in->u->decls[d];
    if (const Item o = OuterOf(scope.f, d)) return SelfOf(o);
    if (IsImpl(x)) return Lower(scope.f, x.type, {Item::Decl, scope.f, d});
    if (x.kind == DeclKind::Interface) {
      Ty t{TK::Param};
      t.def = {Item::Decl, scope.f, d};
      return Make(std::move(t));
    }
    if (x.kind == DeclKind::Struct || x.kind == DeclKind::Enum) {
      Ty t{TK::Adt};
      t.def = {Item::Decl, scope.f, d};
      std::vector<DeclId> ps;
      TypeChildren(t.def, ps);
      for (DeclId p : ps) {
        Ty q{TK::Param};
        q.def = {Item::Decl, scope.f, p};
        t.args.push_back(Make(std::move(q)));
      }
      return Make(std::move(t));
    }
    if (IsMod(x)) break;
  }
  return nullptr;
}

T Check::TypeOfItem(const Item& i, const std::vector<T>* args) {
  if (i.k == Item::Prim) return MakePrim(i.d);
  if (i.k == Item::Made) {
    if (i.f < 2) return MakeKnown(i.f ? "core::sync::atomic::Atomic" : "core::num::NonZero", {MakePrim(i.d)});
    Ty t{TK::Opaque}, pair{TK::Tuple};
    Bound b;
    b.trait = Known("core::iter::DoubleEndedIterator");
    T item = MakeRef(MakePrim(P_str), false);
    if (i.f == 3) pair.args = {MakePrim(P_usize), item}, item = Make(std::move(pair));
    b.assoc.push_back({"Item", item});
    t.bounds.push_back(b);
    b.trait = Known("core::iter::Iterator");
    t.bounds.push_back(std::move(b));
    t.n = i.f;
    return b.trait ? Make(std::move(t)) : nullptr;
  }
  if (i.k != Item::Decl || i.d == kNone || depth_ > 60) return nullptr;
  const Info* in = File(i.f);
  if (!in) return nullptr;
  const Decl& x = in->u->decls[i.d];
  std::vector<DeclId> ps;
  switch (x.kind) {
    case DeclKind::EnumMember: return TypeOfItem({Item::Decl, i.f, x.parent}, args);
    case DeclKind::TypeParam: {
      Ty t{TK::Param};
      t.def = i;
      return Make(std::move(t));
    }
    case DeclKind::Struct: case DeclKind::Enum: case DeclKind::TypeAlias: {
      Subst s;
      std::vector<T> all;
      TypeChildren(i, ps);
      for (size_t k = 0; k < ps.size(); k++) {
        const Decl& p = in->u->decls[ps[k]];
        T a = nullptr;
        if (args && k < args->size()) a = (*args)[k];
        else if (p.flags & F_Optional && !(p.flags & F_Const) && p.type) depth_++, a = Apply(Lower(i.f, p.type, i), s), depth_--;
        if (!a) a = Fresh();
        all.push_back(a), s.v.push_back({{Item::Decl, i.f, ps[k]}, a});
      }
      if (x.kind != DeclKind::TypeAlias) {
        Ty t{TK::Adt};
        t.def = i, t.args = std::move(all);
        return Make(std::move(t));
      }
      if (x.parent != kNone && in->u->decls[x.parent].kind == DeclKind::Interface) {
        Ty t{TK::Proj}, me{TK::Param};
        me.def = {Item::Decl, i.f, x.parent};
        t.def = me.def, t.a = Make(std::move(me)), t.s = in->S(x.name), t.args = all;
        return Make(std::move(t));
      }
      if (!x.type) return nullptr;
      depth_++;
      const T t = Apply(Lower(i.f, x.type, i), s);
      depth_--;
      return t;
    }
    case DeclKind::Interface: {
      Ty t{TK::Dyn};
      Bound& b = t.bounds.emplace_back();
      b.trait = i;
      if (args) b.args = *args;
      return Make(std::move(t));
    }
    default: return nullptr;
  }
}

Item Check::TraitOf(FileId f, TypeId t, const Item& scope) {
  const Info* in = File(f);
  const Type x = in->u->types[t];
  if (x.kind != TypeKind::Name && x.kind != TypeKind::Qualified) return {};
  const uint64_t key = Mix(Mix(f, t), scope.d);
  if (auto it = traitOf_.find(key); it != traitOf_.end()) return it->second;
  const uint32_t cuts = cuts_, circles = circles_;
  Found r;
  Item i;
  if (Resolve(PathOfType(*in->u, t), scope, N_Type, x.span.pos, r, 1))
    for (auto& y : r.items)
      if (Is(y, DeclKind::Interface)) {
        i = y;
        break;
      }
  if (!Stop() && cuts == cuts_ && circles == circles_) traitOf_[key] = i;
  return i;
}

bool Check::LowerBound(FileId f, TypeId t, const Item& scope, Bound& out, int depth) {
  const Info* in = File(f);
  if (!in || depth > 30) return false;
  const Type x = in->u->types[t];
  if (x.kind != TypeKind::Name && x.kind != TypeKind::Qualified) return false;
  const Item i = TraitOf(f, t, scope);
  if (!i) return false;
  out.trait = i;
  out.args = LowerArgs(f, x.args, scope, depth);
  for (uint32_t k = 0; k < x.args.count; k++) {
    const Type a = in->u->types[in->u->lists[x.args.first + k]];
    if (a.kind == TypeKind::Named && a.a) out.assoc.push_back({in->S(a.name), Lower(f, a.a, scope, depth + 1)});
  }
  std::vector<DeclId> ps;
  TypeChildren(i, ps);
  const Info* ti = File(i.f);
  for (size_t k = out.args.size(); k < ps.size(); k++) {
    const Decl& p = ti->u->decls[ps[k]];
    out.args.push_back(p.flags & F_Optional && p.type && !(p.flags & F_Const) ? Lower(i.f, p.type, i, depth + 1) : Fresh());  // (Self in it: see Implements)
  }
  return true;
}

T Check::Lower(FileId f, TypeId id, const Item& scope, int depth) {
  const Info* in = File(f);
  if (!in || !id || depth > 40 || Stop() || TooDeep()) return nullptr;
  const uint64_t key = Mix(Mix(f, id), scope.d);
  if (auto it = lowered_.find(key); it != lowered_.end()) return it->second;
  const uint32_t cuts = cuts_;
  const Type& x = in->u->types[id];
  T r = nullptr;
  switch (x.kind) {
    case TypeKind::Name: case TypeKind::Qualified: {
      Found o;
      if (depth_ > 60) return nullptr;
      depth_++;
      const bool ok = Resolve(PathOfType(*in->u, id), scope, N_Type, x.span.pos, o, 1);
      depth_--;
      if (!ok) break;
      if (o.type) {
        r = Shallow(o.type);
        break;
      }
      if (o.items.empty()) break;
      const Item i = o.items[0];
      if (Is(i, DeclKind::EnumMember)) {
        const Item e{Item::Decl, i.f, D(i).parent};
        std::vector<DeclId> ps;
        TypeChildren(e, ps);
        std::vector<T> a;
        for (DeclId p : ps) a.push_back(o.sub.Get({Item::Decl, i.f, p}));
        r = TypeOfItem(e, &a);
        break;
      }
      if (Is(i, DeclKind::Interface)) {
        Ty t{TK::Dyn};
        if (LowerBound(f, id, scope, t.bounds.emplace_back(), depth + 1)) r = Make(std::move(t));
        break;
      }
      const std::vector<T> args = LowerArgs(f, x.args, scope, depth);
      r = Shallow(TypeOfItem(i, &args));
      break;
    }
    case TypeKind::Named: case TypeKind::Nullable: return Lower(f, x.a, scope, depth + 1);
    case TypeKind::Ref: r = MakeRef(Lower(f, x.a, scope, depth + 1), x.name != 0); break;
    case TypeKind::Pointer: {
      Ty t{TK::Ptr};
      t.a = Lower(f, x.a, scope, depth + 1), t.lit = in->S(x.name) == "mut";
      r = Make(std::move(t));
      break;
    }
    case TypeKind::Array: {
      Ty t{x.name ? TK::Array : TK::Slice};
      t.a = Lower(f, x.a, scope, depth + 1), t.s = in->S(x.name);
      r = Make(std::move(t));
      break;
    }
    case TypeKind::Tuple: {
      Ty t{TK::Tuple};
      t.args = LowerArgs(f, x.args, scope, depth);
      r = Make(std::move(t));
      break;
    }
    case TypeKind::Function: {
      Ty t{TK::Fn};
      t.args = LowerArgs(f, x.args, scope, depth), t.a = Lower(f, x.a, scope, depth + 1);
      r = Make(std::move(t));
      break;
    }
    case TypeKind::Prim: return in->S(x.name) == "!" ? Never() : Fresh();
    case TypeKind::Literal: {
      Ty t{TK::Const};
      t.s = in->S(x.name);
      r = Make(std::move(t));
      break;
    }
    case TypeKind::Intersection: {
      Ty t{in->S(x.name) == "impl" ? TK::Opaque : TK::Dyn};
      for (uint32_t k = 0; k < x.args.count; k++) {
        Bound b;
        if (LowerBound(f, in->u->lists[x.args.first + k], scope, b, depth + 1)) t.bounds.push_back(std::move(b));
      }
      t.def = {Item::Decl, f, kNone}, t.n = id;  // (each impl Trait is a type of its own)
      if (!t.bounds.empty()) r = Make(std::move(t));
      break;
    }
    default: break;
  }
  if (!Stop() && (!r || !r->flex) && cuts == cuts_) lowered_[key] = r;
  return r;
}

// where F: Fn(I::Item), I: Iterator: to understand what is said about F, what is said about I is needed. So each bound is
// worked out by itself, and only those that can be about the type asked for.
void Check::PredsOf(const Item& owner, std::vector<Pred>& out, T of) {
  const Info* in = owner.k == Item::Decl && owner.d != kNone ? File(owner.f) : nullptr;
  if (!in) return;
  const uint64_t key = (uint64_t)owner.f << 32 | owner.d;
  if (auto it = preds_.find(key); it != preds_.end()) {
    out.insert(out.end(), it->second.begin(), it->second.end());
    return;
  }
  const uint32_t cuts = cuts_;
  std::vector<Pred> r;
  const Decl& x = in->u->decls[owner.d];
  std::vector<DeclId> ps;
  TypeChildren(owner, ps);
  auto bound = [&](T t, TypeId b) {
    Pred p{t, {}};
    if (!t || !LowerBound(owner.f, b, owner, p.b)) return;
    std::vector<Pred> more;  // I: Iterator<Item: Bound>
    std::erase_if(p.b.assoc, [&](auto& a) {
      if (!a.second || a.second->k != TK::Opaque) return false;
      Ty o{TK::Proj};
      o.def = p.b.trait, o.a = t, o.args = p.b.args, o.s = a.first;
      if (!Child(o.def, a.first, N_Type)) {  // DerefMut<Target: Bound>
        std::vector<Bound> up{p.b};
        Supers(up, t);
        for (auto& s : up)
          if (Child(s.trait, a.first, N_Type)) {
            o.def = s.trait, o.args = s.args;
            break;
          }
      }
      const T of = Make(std::move(o));
      for (auto& q : a.second->bounds) more.push_back({of, q});
      return true;
    });
    r.push_back(std::move(p));
    for (auto& q : more) r.push_back(std::move(q));
  };
  std::string_view name;
  if (of && of->k == TK::Param) name = Is(of->def, DeclKind::Interface) ? std::string_view("Self") : File(of->def.f)->u->Str(D(of->def).name);
  const auto about = [&](const Type* s, std::string_view param, TypeId b) {
    if (!of) return true;
    const bool plain = !s || (s->kind == TypeKind::Name && !s->args.count);
    if (of->k == TK::Param) return plain && (s ? in->u->Str(s->name) : param) == name;
    if (of->k != TK::Proj) return !plain;
    if (s && s->kind == TypeKind::Qualified) return in->u->Str(s->name) == of->s;
    for (uint32_t k = 0; k < in->u->types[b].args.count; k++)  // I: Iterator<Item: Bound>
      if (const Type& a = in->u->types[in->u->lists[in->u->types[b].args.first + k]]; a.kind == TypeKind::Named && in->u->Str(a.name) == of->s) return true;
    return !plain;
  };
  auto add = [&](auto subject, TypeId b) {
    const uint64_t one = Mix(Mix(owner.f, b), owner.d);
    if (auto it = pred_.find(one); it != pred_.end()) {
      r.insert(r.end(), it->second.begin(), it->second.end());
      return;
    }
    if (!predsBusy_.insert(one).second) return void(cuts_++);
    const uint32_t before = cuts_;
    const size_t from = r.size();
    bound(subject(), b);
    predsBusy_.erase(one);
    const bool open = std::any_of(r.begin() + from, r.end(), [](auto& p) { return std::any_of(p.b.args.begin(), p.b.args.end(), [](T a) { return a && a->k == TK::Var; }); });
    if (!Stop() && !open && before == cuts_) pred_[one].assign(r.begin() + from, r.end());
  };
  for (DeclId p : ps) {
    const List l = in->u->decls[p].bases;
    if (!l.count) continue;
    for (uint32_t k = 0; k < l.count; k++)
      if (const TypeId b = in->u->lists[l.first + k]; about(nullptr, in->u->Str(in->u->decls[p].name), b)) add([&] { return TypeOfItem({Item::Decl, owner.f, p}, nullptr); }, b);
  }
  for (uint32_t k = 0; k < x.bases.count; k++) {
    const Type& o = in->u->types[in->u->lists[x.bases.first + k]];
    if (o.kind != TypeKind::Other || o.args.count < 2) continue;
    const TypeId s = in->u->lists[o.args.first];
    for (uint32_t j = 1; j < o.args.count; j++)
      if (const TypeId b = in->u->lists[o.args.first + j]; about(&in->u->types[s], {}, b)) add([&] { return Lower(owner.f, s, owner); }, b);
  }
  out.insert(out.end(), r.begin(), r.end());
  bool open = false;
  for (auto& p : r) open |= std::any_of(p.b.args.begin(), p.b.args.end(), [](T a) { return !a || a->k == TK::Var; });
  if (!of && !Stop() && !open && cuts == cuts_) preds_[key] = std::move(r);
}

// ---------------------------------------------------------------- comparing
static bool SameTraits(T a, T b) {
  return a->bounds.size() == b->bounds.size() &&
         std::all_of(a->bounds.begin(), a->bounds.end(), [&](auto& x) { return std::any_of(b->bounds.begin(), b->bounds.end(), [&](auto& y) { return x.trait == y.trait; }); });
}

bool Check::Same(T a, T b, int depth) {
  a = Shallow(a), b = Shallow(b);
  if (a == b) return true;
  if (!a || !b || depth > 12) return false;
  if (a->k == TK::Dyn && b->k == TK::Dyn) return SameTraits(a, b) && (a->bounds.empty() || std::equal(a->bounds[0].args.begin(), a->bounds[0].args.end(), b->bounds[0].args.begin(), b->bounds[0].args.end(), [&](T x, T y) { return Same(x, y, depth + 1); }));
  if (a->k != b->k || a->def != b->def || a->args.size() != b->args.size()) return false;
  if (a->k == TK::Var) return a->n == b->n;
  if (a->k == TK::Prim) return a->n == b->n;
  if ((a->k == TK::Ref || a->k == TK::Ptr || a->k == TK::Adt) && a->lit != b->lit) return false;
  if (a->k == TK::Opaque && a->n != b->n) return false;
  if ((a->k == TK::Proj || a->k == TK::Const) && a->s != b->s) return false;
  if ((a->a || b->a) && !Same(a->a, b->a, depth + 1)) return false;
  for (size_t k = 0; k < a->args.size(); k++)
    if (!Same(a->args[k], b->args[k], depth + 1)) return false;
  return true;
}

bool Check::Unify(T a, T b, int depth) {
  a = Shallow(a), b = Shallow(b);
  if (a == b || !a || !b || depth > 16) return true;
  auto bind = [&](T v, T to) {
    if (v->lit && to->k != TK::Var) {
      if (to->k != TK::Prim) return to->k == TK::Param || to->k == TK::Proj || to->k == TK::Never;
      if (v->lit == 1 ? to->n < P_i8 : to->n < P_f16) return false;
    }
    if (to->k == TK::Var && v->lit && !to->lit) std::swap(v, to);
    if (to->flex && Mentions(to, [&](T x) { return x->k == TK::Var && x->n == v->n; })) return true;
    if (to->k == TK::Var && doubt_.count(v->n)) doubt_.insert(to->n);
    vars_[v->n] = to, trail_.push_back(v->n);
    return true;
  };
  if (a->k == TK::Var) return bind(a, b);
  if (b->k == TK::Var) return bind(b, a);
  if (a->k == TK::Never || b->k == TK::Never) return true;
  if (a->k == TK::Proj || b->k == TK::Proj) return Same(a, b) || (a->flex && b->flex) || a->k == TK::Proj && Mentions(a, [](T x) { return x->k == TK::Var; }) || b->k == TK::Proj && Mentions(b, [](T x) { return x->k == TK::Var; });
  if (a->k != b->k) {
    if ((a->k == TK::Fn && (b->k == TK::FnDef || b->k == TK::Closure)) || (b->k == TK::Fn && (a->k == TK::FnDef || a->k == TK::Closure))) {
      std::vector<T> p, q;
      T r = nullptr, s = nullptr;
      if (!FnParts(a, p, r) || !FnParts(b, q, s) || p.size() != q.size()) return true;
      for (size_t k = 0; k < p.size(); k++) Unify(p[k], q[k], depth + 1);
      Unify(r, s, depth + 1);
      return true;
    }
    return false;
  }
  switch (a->k) {
    case TK::Prim: return a->n == b->n;
    case TK::Param: return a->def == b->def;
    case TK::Closure: case TK::FnDef: return a->def == b->def;
    case TK::Const: return a->s == b->s;
    case TK::Opaque: return a->def == b->def && a->n == b->n;
    case TK::Dyn: {
      if (a->bounds.empty() || b->bounds.empty()) return true;
      if (a->bounds[0].trait != b->bounds[0].trait || (fitting_ && !SameTraits(a, b))) return false;  // (impl dyn Any + Send is another one)
      for (size_t k = 0; k < a->bounds[0].args.size() && k < b->bounds[0].args.size(); k++) Unify(a->bounds[0].args[k], b->bounds[0].args[k], depth + 1);
      return true;
    }
    case TK::Ref: case TK::Ptr:
      if (a->lit != b->lit) return false;
      [[fallthrough]];
    case TK::Slice: case TK::Array: return Unify(a->a, b->a, depth + 1);
    case TK::Adt:
      if (a->def != b->def || a->lit != b->lit) return false;
      break;
    default: break;
  }
  if (a->args.size() != b->args.size()) return a->k == TK::Adt;
  for (size_t k = 0; k < a->args.size(); k++)
    if (!Unify(a->args[k], b->args[k], depth + 1)) return false;
  if (a->k == TK::Fn) Unify(a->a, b->a, depth + 1);
  return true;
}

bool Check::Trial(const std::function<bool()>& f, bool keep) {
  const size_t mark = trail_.size(), open = open_.size();
  const bool ok = f();
  if (ok && keep) return true;
  while (trail_.size() > mark) vars_[trail_.back()] = nullptr, trail_.pop_back();
  if (open_.size() > open) open_.resize(open);
  return ok;
}

// `from` goes where `to` is asked for.
bool Check::Coerce(T to, T from) {
  to = Shallow(to), from = Shallow(from);
  if (!to || !from || from->k == TK::Never) return true;
  if (to->k == TK::Opaque) return true;
  if (Trial([&] { return Unify(to, from); }, true)) return true;
  if (to->k == TK::Ref && from->k == TK::Ref) {
    std::vector<T> steps;
    Steps(from->a, steps);
    for (T s : steps)
      if (Trial([&] { return Unify(to->a, s); }, true)) return true;
  }
  if (to->k == TK::Ptr && from->k == TK::Ref) {
    const T a = Shallow(from->a), p = Shallow(to->a);
    if (Trial([&] { return Unify(p, a); }, true)) return true;
    if (a && p && a->k == TK::Array && p->k == TK::Slice) return Unify(p->a, a->a);
  }
  if (to->k == TK::Fn && (from->k == TK::FnDef || from->k == TK::Closure)) {
    std::vector<T> ps;
    T ret = nullptr;
    if (!FnParts(from, ps, ret) || ps.size() != to->args.size()) return false;
    for (size_t k = 0; k < ps.size(); k++) Trial([&] { return Unify(to->args[k], ps[k]); }, true);
    return Trial([&] { return Unify(to->a, ret); }, true);
  }
  return false;
}

uint32_t Check::HeadOf(T t) {
  switch (t->k) {
    case TK::Adt: return Hash(Plain(NameOf(t->def)));
    case TK::Prim: return Hash(kPrims[t->n]);
    case TK::Ref: return H_Ref;
    case TK::Ptr: return H_Ptr;
    case TK::Slice: return H_Slice;
    case TK::Array: return H_Array;
    case TK::Tuple: return H_Tuple;
    case TK::Fn: return H_Fn;
    case TK::Dyn: return H_Dyn;
    case TK::Never: return H_Never;
    default: return H_Blanket;
  }
}

// ---------------------------------------------------------------- functions
Sig Check::SigOf(T fn) {
  Sig s;
  fn = Shallow(fn);
  if (!fn) return s;
  if (fn->k == TK::Fn) return s.params = fn->args, s.ret = fn->a, s.ok = true, s;
  if (fn->k == TK::Closure) {
    s.ok = FnParts(fn, s.params, s.ret);
    return s;
  }
  if (fn->k != TK::FnDef) return s;
  const Item& i = fn->def;
  const Info* in = File(i.f);
  if (!in) return s;
  const Decl& x = in->u->decls[i.d];
  const auto [b, e] = in->Kids(i.d);
  if (x.kind == DeclKind::Struct || x.kind == DeclKind::EnumMember) {
    const Item owner{Item::Decl, i.f, x.kind == DeclKind::Struct ? i.d : x.parent};
    for (auto k = b; k != e; ++k)
      if (in->u->decls[*k].kind == DeclKind::Field) s.params.push_back(Apply(Lower(i.f, in->u->decls[*k].type, owner), fn->sub));
    std::vector<DeclId> ps;
    TypeChildren(owner, ps);
    std::vector<T> args;
    for (DeclId p : ps) args.push_back(fn->sub.Get({Item::Decl, i.f, p}));
    s.ret = TypeOfItem(owner, &args), s.ok = true;
    return s;
  }
  for (auto k = b; k != e; ++k) {
    const Decl& p = in->u->decls[*k];
    if (p.kind != DeclKind::Param) continue;
    if (s.params.empty() && p.name && in->S(p.name) == "self") s.self = true;
    T t = Apply(Lower(i.f, p.type, i), fn->sub);
    if (t && t->k == TK::Opaque) {
      const T v = Fresh();
      for (auto& bd : t->bounds) open_.push_back({v, bd});
      t = v;
    }
    s.params.push_back(t);
  }
  s.ret = x.type ? Apply(Lower(i.f, x.type, i), fn->sub) : Unit0();
  if (x.flags & F_Async) {
    Ty t{TK::Opaque};
    Bound& bd = t.bounds.emplace_back();
    bd.trait = Known("core::future::Future"), bd.assoc.push_back({"Output", s.ret});
    t.def = i;
    s.ret = bd.trait ? Make(std::move(t)) : nullptr;
  }
  s.ok = true;
  return s;
}

bool Check::FnParts(T f, std::vector<T>& params, T& ret) {
  f = Shallow(f);
  if (!f) return false;
  if (f->k == TK::Fn || f->k == TK::FnDef) {
    const Sig s = SigOf(f);
    params = s.params, ret = s.ret;
    return s.ok;
  }
  if (f->k == TK::Closure) {
    const Info& in = *b_;
    const auto [b, e] = in.Kids(f->def.d);
    for (auto k = b; k != e; ++k)
      if (in.u->decls[*k].kind == DeclKind::Param) params.push_back(TypeOfLocal(*k));
    const Decl& x = in.u->decls[f->def.d];
    if (x.type) {
      ret = Lower(body_, x.type, ScopeItem(x.span.pos));
    } else {
      ret = nullptr;
      for (uint32_t k = 0; k < x.returns.count; k++) {
        const T r = Shallow(TypeOf(in.u->lists[x.returns.first + k]));
        if (!r || r->k == TK::Never) continue;
        if (!ret) ret = r;
        else Unify(ret, r);
      }
      if (!ret && !x.returns.count) ret = Unit0();
    }
    if (x.flags & F_Async && ret) {
      Ty t{TK::Opaque};
      Bound& bd = t.bounds.emplace_back();
      bd.trait = Known("core::future::Future"), bd.assoc.push_back({"Output", ret});
      t.def = f->def;
      ret = bd.trait ? Make(std::move(t)) : nullptr;
    }
    return true;
  }
  std::vector<T> steps;
  Steps(f, steps);
  for (T s : steps) {
    if (s->k == TK::Fn || s->k == TK::FnDef || s->k == TK::Closure) return s != f && FnParts(s, params, ret);
    std::vector<Bound> v;
    BoundsOf(s, v);
    for (auto& b : v) {
      const sv n = NameOf(b.trait);
      if (n != "Fn" && n != "FnMut" && n != "FnOnce" && !n.starts_with("AsyncFn")) continue;
      const T tuple = b.args.empty() ? nullptr : Shallow(b.args[0]);
      if (!tuple || tuple->k != TK::Tuple) continue;
      params = tuple->args;
      for (auto& [k, t] : b.assoc)
        if (k == "Output") ret = t;
      return true;
    }
  }
  return false;
}

}  // namespace lang::rust
