// Rust: traits: which types implement them, what methods and associated items a type has (see check.h).
#pragma optimize("s", on)
#include "check.h"

namespace lang::rust {
using sv = std::string_view;

static uint64_t KeyOf(const Item& i) { return (uint64_t)i.f << 32 | i.d; }

static bool OneOf(sv n, std::initializer_list<sv> l) { return std::find(l.begin(), l.end(), n) != l.end(); }

// ---------------------------------------------------------------- impls
// The impls of a trait (its name's hash; 0: of none) for types with this head, the likely places first.
void Check::ImplsFor(uint32_t trait, uint32_t head, const Item& def, T self, const std::function<bool(const Item&)>& each0, const Bound* b) {
  struct {  // the files that were looked at
    std::vector<FileId> v;
    std::unordered_set<FileId> many;
    bool Has(FileId f) const { return many.empty() ? std::find(v.begin(), v.end(), f) != v.end() : many.count(f) != 0; }
    void Add(FileId f) {
      v.push_back(f);
      if (v.size() == 32) many.insert(v.begin(), v.end());
      if (v.size() > 32) many.insert(f);
    }
  } done;
  bool own = false;
  std::vector<Item> seen;  // (what macros make can be come to in two ways)
  const std::function<bool(const Item&)> each = [&](const Item& i) {
    if (IsMade(i.f)) {
      if (std::find(seen.begin(), seen.end(), i) != seen.end()) return true;
      seen.push_back(i);
    }
    return each0(i);
  };
  auto file = [&](FileId f) {
    if (f == kNone || done.Has(f)) return true;
    done.Add(f);
    const Info* in = File(f);
    if (!in) return true;
    auto imported = [&](uint32_t h) {  // (it may be an alias from elsewhere)
      if (h <= H_Other || !own) return false;
      auto u = std::lower_bound(in->uses.begin(), in->uses.end(), std::make_pair(h, 0u));
      return u != in->uses.end() && u->first == h;
    };
    auto byPath = [&](DeclId d) {  // impl Trait for atomic::AtomicUsize: it may be an alias as well
      const TypeId t = in->u->decls[d].type;
      return own && t && in->u->types[t].kind == TypeKind::Qualified;
    };
    for (auto& i : in->impls)
      if (i.trait == trait && (i.head == head || (trait && (i.head == H_Any || i.head == H_Other || head == H_Other || (head != H_Blanket && (imported(i.head) || byPath(i.d)))))) && !each({Item::Decl, f, i.d})) return false;
    // (of a library: its CrateIndex knows them, but for calls of macros of other crates)
    if (!in->calls.empty() && ((self && self->k == TK::Adt && self->def.f == f) || (def && def.f == f) || OwnFile(f))) return MadeImpls(f, trait, head, each);
    return true;
  };
  const bool adt = self && self->k == TK::Adt;
  T core = self;  // impl Trait for &Type is where Type is
  while (trait && core && (core->k == TK::Ref || core->k == TK::Ptr || core->k == TK::Slice || core->k == TK::Array)) core = Shallow(core->a);
  const Item of = core && core->k == TK::Adt ? core->def : core && core->k == TK::Dyn && !core->bounds.empty() ? core->bounds[0].trait : Item();  // impl dyn Trait
  if (trait && def) own = OwnCrate(CrateOf(def.f));
  if (of && !file(of.f)) return;
  if (def && !file(def.f)) return;
  if (!trait && self && !adt) {  // the primitives' own
    const char* const* m = nullptr;
    static const char* const kStr[] = {"core::str", "alloc::str", nullptr}, *const kSlice[] = {"core::slice", "alloc::slice", nullptr}, *const kNum[] = {"core::num", nullptr},
                             *const kChar[] = {"core::char::methods", nullptr}, *const kArray[] = {"core::array", nullptr},
                             *const kPtr[] = {"core::ptr::const_ptr", "core::ptr::mut_ptr", nullptr},
                             *const kFloat[] = {"core::num::f32", "core::num::f64", "std::f32", "std::f64", "std::num::f32", "std::num::f64", nullptr};
    if (self->k == TK::Prim) m = self->n == P_str ? kStr : self->n == P_char ? kChar : self->n >= P_f16 ? kFloat : self->n >= P_i8 ? kNum : nullptr;
    if (self->k == TK::Slice) m = kSlice;
    if (self->k == TK::Array) m = kArray;
    if (self->k == TK::Ptr) m = kPtr;
    for (; m && *m; m++)
      if (const Item i = Known(*m); i && !file(i.f)) return;
  }
  bool std = !adt;
  std::vector<uint32_t> crates;
  std::vector<FileId> files;
  auto add = [&](FileId f) {
    if (f == kNone) return;
    const uint32_t c = CrateOf(f);
    if (auto x = CrateBy(c); x && x->std) std = true;
    if (std::find(crates.begin(), crates.end(), c) == crates.end()) crates.push_back(c);
  };
  if (of) add(of.f);
  if (def) add(def.f);
  auto part = [&](T t, auto&& self, int n) -> void {  // impl From<Type> for u8, impl Trait for (Type, u8)
    t = Shallow(t);
    if (!t || n > 3) return;
    if (t->k == TK::Adt && t->def.f != kNone) add(t->def.f), files.push_back(t->def.f);
    if (t->a) self(t->a, self, n + 1);
    if (t->k == TK::Tuple || t->k == TK::Adt)
      for (T a : t->args) self(a, self, n + 1);
  };
  if (trait) {
    if (self && self->k == TK::Tuple) part(self, part, 0);
    if (b)
      for (T a : b->args) part(a, part, 0);
  }
  for (FileId f : files)
    if (f != of.f && !file(f)) return;
  auto isOwn = [&](uint32_t c) { return OwnCrate(c); };
  bool any = false;
  for (uint32_t c : crates) any |= isOwn(c);
  const bool ownTrait = def && isOwn(CrateOf(def.f));
  const bool ownSelf = of && isOwn(CrateOf(of.f));
  if (any || trait) {
    auto mentioning = [&](sv name) -> const Items& {
      const uint64_t key = Hash(name);
      auto [it, fresh] = mentioned_.try_emplace(key);
      if (fresh) {
        std::vector<FileId> v;
        ws.FilesMentioning(name, RustFrontend(), v);
        std::sort(v.begin(), v.end());
        for (FileId f : v) it->second.push_back({Item::Decl, f, kNone});
      }
      return it->second;
    };
    const Items* a = def ? &mentioning(NameOf(def)) : nullptr;
    const Items* named = of || (self && self->k == TK::Prim) ? &mentioning(self->k == TK::Prim ? sv(kPrims[self->n]) : NameOf(of)) : nullptr;
    int n = 0;
    auto both = [&](const Item& i, const Items* o) { return !o || std::binary_search(o->begin(), o->end(), i, [](auto& x, auto& y) { return x.f < y.f; }); };
    if (!trait) {
      if (ownSelf && named)
        for (auto& i : *named)
          if (n++ > 2000 || Stop() || !file(i.f)) return;
    } else if (a) {
      for (auto& i : *a) {
        if (!ownTrait && !both(i, named)) continue;
        if (n++ > (ownSelf || ownTrait ? 2000 : 100) || Stop()) break;
        if (!file(i.f)) return;
      }
    }
    // the files that call a macro of the workspace which says impl Trait for $t
    if (ownTrait || ownSelf) {
      const Items* from = trait ? a : named;
      const uint32_t hash = trait ? trait : head;
      if (from && hash > H_Blanket)
        for (auto& m : ImplMacros(hash, trait ? NameOf(def) : self->k == TK::Prim ? sv(kPrims[self->n]) : NameOf(of), *from))
          for (auto& i : mentioning(m))
            if (n++ > 3000 || Stop() || !file(i.f)) return;
    }
  }
  if (std)
    for (const char* n : {"core", "alloc", "std"})
      if (const uint32_t c = StdCrate(n); c != kNone && std::find(crates.begin(), crates.end(), c) == crates.end()) crates.push_back(c);
  job::Crew threads;
  for (uint32_t c : crates) {
    if (isOwn(c)) continue;
    auto [it, fresh] = indexes_.try_emplace(c);
    if (fresh)
      if (const Crate* x = CrateBy(c); x && !(it->second = store->Kept(*x))) threads.Add([this, x, to = &it->second] { *to = store->IndexOf(*x, cancel_); });
  }
  threads.Join();
  for (uint32_t c : crates) {
    auto x = indexes_[c];
    if (!x) continue;
    auto range = [&](uint32_t h) {
      auto k = std::lower_bound(x->impls.begin(), x->impls.end(), std::make_pair(trait, h), [](auto& i, auto& v) { return std::make_pair(i.trait, i.head) < v; });
      for (; k != x->impls.end() && k->trait == trait && k->head == h; ++k) {
        const FileId f = IndexFile(*x, k->file);
        if (f == kNone || (k->call == kNone && done.Has(f))) continue;
        if (f == body_ && k->call == kNone) {
          if (!file(f)) return false;
          continue;
        }
        const Info* in = File(f);
        if (!in) continue;
        if (k->call != kNone) {  // a macro makes it
          for (uint32_t c : in->calls) {
            if (in->u->imports[c].span.pos != k->call) continue;
            const FileId v = Made(f, c);
            const Info* o = v == kNone ? nullptr : File(v);
            for (size_t j = 0; o && j < o->impls.size(); j++)
              if (o->impls[j].trait == trait && o->impls[j].head == h && !each({Item::Decl, v, o->impls[j].d})) return false;
          }
          continue;
        }
        if (k->d >= in->u->decls.size() || !IsImpl(in->u->decls[k->d])) continue;
        if (!each({Item::Decl, f, k->d})) return false;
      }
      return true;
    };
    if (!range(head)) return;
    if (trait && head != H_Any && !range(H_Any)) return;
    if (trait && !range(H_Other)) return;
  }
}

// a part of it could not be resolved (a type that a macro makes)
static bool Holes(T t, int depth = 0) {
  if (!t) return true;
  if (depth > 8) return false;
  if ((t->k == TK::Ref || t->k == TK::Ptr || t->k == TK::Slice || t->k == TK::Array) && Holes(t->a, depth + 1)) return true;
  return (t->k == TK::Adt || t->k == TK::Tuple) && std::any_of(t->args.begin(), t->args.end(), [&](T a) { return Holes(a, depth + 1); });
}

// (only what Unify says no to whatever else is known)
bool Check::Apart(T a, T b, int depth) {
  while (a && a->k == TK::Var && vars_[a->n]) a = vars_[a->n];  // (nothing is worked out for this: a Proj can be anything)
  while (b && b->k == TK::Var && vars_[b->n]) b = vars_[b->n];
  if (!a || !b || a == b || depth > 4) return false;
  auto plain = [](T t) { return t->k == TK::Adt || t->k == TK::Prim || t->k == TK::Ref || t->k == TK::Ptr || t->k == TK::Slice || t->k == TK::Array || t->k == TK::Tuple; };
  if (!plain(a) || !plain(b)) return false;
  if (a->k != b->k) return true;
  switch (a->k) {
    case TK::Prim: return a->n != b->n;
    case TK::Ref: case TK::Ptr: return a->lit != b->lit || Apart(a->a, b->a, depth + 1);
    case TK::Slice: case TK::Array: return Apart(a->a, b->a, depth + 1);
    case TK::Adt:
      if (a->def != b->def || a->lit != b->lit) return true;
      if (a->args.size() != b->args.size()) return false;
      break;
    default:
      if (a->args.size() != b->args.size()) return true;
  }
  for (size_t k = 0; k < a->args.size(); k++)
    if (Apart(a->args[k], b->args[k], depth + 1)) return true;
  return false;
}

bool Check::FitImpl(const Item& impl, T self, const Bound* b, Subst& sub, Tri& sure, int depth) {
  const Info* in = File(impl.f);
  if (!in || Stop()) return false;
  const Decl& x = in->u->decls[impl.d];
  const T of = Lower(impl.f, x.type, impl);
  if (!of || Holes(of) || (of->k == TK::Never && self->k != TK::Never) || Apart(of, self)) return false;
  std::vector<DeclId> ps;
  TypeChildren(impl, ps);
  sub.v.reserve(ps.size());
  for (DeclId p : ps) sub.v.push_back({{Item::Decl, impl.f, p}, Fresh()});
  fitting_ = true;
  const bool fits = Unify(Apply(of, sub), self);
  fitting_ = false;
  if (!fits) return false;
  if (b) {
    Bound mine;
    if (!LowerBound(impl.f, in->u->lists[x.bases.first], impl, mine)) return false;
    if (mine.trait != b->trait) return false;
    Subst me = sub;
    me.v.push_back({b->trait, self});
    for (size_t k = 0; k < mine.args.size() && k < b->args.size(); k++)
      if (!Unify(Apply(mine.args[k], me), b->args[k])) return false;
  }
  if (On(impl) == Tri::No) return false;
  std::vector<Pred> preds;
  PredsOf(impl, preds);
  for (auto& p : preds) {
    Bound q = p.b;
    for (T& a : q.args) a = Apply(a, sub);
    for (auto& [n, a] : q.assoc) a = Apply(a, sub);
    const Tri r = Implements(Apply(p.t, sub), q, nullptr, depth + 1);
    if (r == Tri::No) return false;
    sure = std::min(sure, r);
  }
  if (b)
    for (auto& [n, t] : b->assoc) {
      const Item m = Child(impl, n, N_Type);
      if (m) Also(m, impl, sub);
      if (m && !Unify(Apply(TypeOfItem(m, nullptr), sub), t)) return false;
    }
  return true;
}

void Check::Supers(std::vector<Bound>& io, T self) {
  for (size_t i = 0; i < io.size() && io.size() < 64; i++) {
    const Item tr = io[i].trait;
    const Info* in = File(tr.f);
    if (!in) continue;
    const Decl& x = in->u->decls[tr.d];
    Subst s;
    s.v.push_back({tr, self});
    std::vector<DeclId> ps;
    TypeChildren(tr, ps);
    for (size_t k = 0; k < ps.size() && k < io[i].args.size(); k++) s.v.push_back({{Item::Decl, tr.f, ps[k]}, io[i].args[k]});
    for (uint32_t k = 0; k < x.bases.count; k++) {
      Bound b;
      if (!LowerBound(tr.f, in->u->lists[x.bases.first + k], tr, b)) continue;
      s.v.push_back({b.trait, self});
      for (T& a : b.args) a = Apply(a, s);
      for (auto& [n, a] : b.assoc) a = Apply(a, s);
      if (std::none_of(io.begin(), io.end(), [&](auto& o) { return o.trait == b.trait && o.args.size() == b.args.size() && std::equal(o.args.begin(), o.args.end(), b.args.begin(), [&](T p, T q) { return Same(p, q); }); }))
        io.push_back(std::move(b));
    }
  }
}

const Check::Above& Check::AboveOf(const Item& trait) {
  const uint64_t key = KeyOf(trait);
  if (auto it = above_.find(key); it != above_.end()) return it->second;
  above_[key];
  Above r;
  Items all{trait};
  for (size_t i = 0; i < all.size() && all.size() < 64; i++) {
    const Item tr = all[i];
    const Info* in = File(tr.f);
    if (!in) continue;
    const List l = in->u->decls[tr.d].bases;
    for (uint32_t k = 0; k < l.count; k++) {
      const TypeId t = in->u->lists[l.first + k];
      const Item up = TraitOf(tr.f, t, tr);
      if (!up) continue;
      if (std::find(all.begin(), all.end(), up) == all.end()) all.push_back(up);
      const List args = in->u->types[t].args;
      for (uint32_t j = 0; j < args.count; j++)
        if (const Type& a = in->u->types[in->u->lists[args.first + j]]; a.kind == TypeKind::Named && a.a) r.assoc.push_back(in->S(a.name));
    }
  }
  r.traits.assign(all.begin() + 1, all.end());
  return above_[key] = std::move(r);
}

// What the function, impl or trait around the place says about a type.
void Check::EnvBounds(T t, std::vector<Bound>& out) {
  const Info* in = env_ ? File(env_.f) : nullptr;
  if (!in) return;
  for (DeclId d = env_.d; d != kNone; d = in->u->decls[d].parent) {
    const Decl& x = in->u->decls[d];
    if (IsMod(x)) break;
    if (const Item o = OuterOf(env_.f, d)) {
      const Item env = env_;
      env_ = o;
      EnvBounds(t, out);
      env_ = env;
      return;
    }
    if (!((IsFn(x.kind) && x.name) || IsImpl(x) || x.kind == DeclKind::Interface || x.kind == DeclKind::Struct || x.kind == DeclKind::Enum)) continue;
    if (t->k == TK::Param && env_.f == t->def.f && D(t->def).parent == d) continue;
    std::vector<Pred> v;
    PredsOf({Item::Decl, env_.f, d}, v, t);
    for (auto& p : v)
      if (p.t && p.t->k == t->k && p.t->def == t->def && (p.t == t || Same(p.t, t))) out.push_back(p.b);
  }
}

void Check::BoundsLike(T t, const std::function<bool(const Item&)>& want, std::vector<Bound>& out) {
  t = Shallow(t);
  BoundsOf(t, out, false);
  for (size_t i = 0; i < out.size(); i++)
    for (auto& x : AboveOf(out[i].trait).traits)
      if (want(x)) return Supers(out, t);
}

void Check::BoundsOf(T t, std::vector<Bound>& out, bool supers) {
  t = Shallow(t);
  if (!t) return;
  if (t->k == TK::Dyn || t->k == TK::Opaque) {
    out = t->bounds;
  } else if (t->k == TK::Param || t->k == TK::Proj) {
    auto from = [&](const Item& owner) {
      std::vector<Pred> v;
      PredsOf(owner, v, t);
      for (auto& p : v)
        if (p.t && p.t->k == t->k && p.t->def == t->def && (p.t == t || Same(p.t, t))) out.push_back(p.b);
    };
    if (t->k == TK::Param) {
      if (Is(t->def, DeclKind::Interface)) {
        Bound b;
        b.trait = t->def;
        std::vector<DeclId> ps;
        TypeChildren(t->def, ps);
        for (DeclId p : ps) b.args.push_back(TypeOfItem({Item::Decl, t->def.f, p}, nullptr));
        out.push_back(std::move(b));
      } else {
        from({Item::Decl, t->def.f, D(t->def).parent});
      }
    } else if (const Item a = Child(t->def, t->s, N_Type)) {  // type Item: Bound;
      const Info& in = *File(a.f);
      const List l = in.u->decls[a.d].bases;
      Subst s;
      s.v.push_back({t->def, t->a});
      std::vector<DeclId> ps;
      TypeChildren(t->def, ps);
      for (size_t k = 0; k < ps.size() && k < t->args.size(); k++) s.v.push_back({{Item::Decl, t->def.f, ps[k]}, t->args[k]});
      for (uint32_t k = 0; k < l.count; k++) {
        Bound b;
        if (!LowerBound(a.f, in.u->lists[l.first + k], a, b)) continue;
        for (T& y : b.args) y = Apply(y, s);
        for (auto& [n, y] : b.assoc) y = Apply(y, s);
        out.push_back(std::move(b));
      }
      std::vector<Pred> v;  // trait X where Self::Item: Bound
      PredsOf(t->def, v);
      for (auto& p : v)
        if (p.t && Same(Apply(p.t, s), t)) out.push_back(p.b);
    }
    EnvBounds(t, out);
  } else {  // where Vec<T>: Bound
    if (!t->gen) return;
    EnvBounds(t, out);
    if (out.empty()) return;
  }
  for (auto& b : out) {
    Subst s;
    s.v.push_back({b.trait, t});
    if (t->k != TK::Param || t->def != b.trait)
      for (T& a : b.args) a = Apply(a, s);
  }
  if (supers) Supers(out, t);
}

Tri Check::HasDerive(const Item& adt, const Item& trait) {
  const Info* in = File(adt.f);
  if (!in) return Tri::No;
  const Decl& x = in->u->decls[adt.d];
  const sv name = NameOf(trait);
  for (uint32_t k = 0; k < x.bases.count; k++) {
    const Type& t = in->u->types[in->u->lists[x.bases.first + k]];
    if ((t.kind != TypeKind::Name && t.kind != TypeKind::Qualified) || in->S(t.name) != name) continue;
    auto c = CrateBy(CrateOf(trait.f));
    if (c && c->std) return Tri::Yes;
    // Whose derive is it? serde::Serialize is the trait and the macro: the same path leads to both.
    const Path p = PathOfType(*in->u, in->u->lists[x.bases.first + k]);
    const Item scope{Item::Decl, adt.f, x.parent};
    auto known = [&](uint8_t ns) {
      Found f;
      Item r;
      if (Resolve(p, scope, ns, t.span.pos, f))
        for (auto& i : f.items)
          if (!r && i.k == Item::Decl && i.d != kNone) r = i;
      return r;
    };
    const Item macro = known(N_Macro);
    auto from = macro ? CrateBy(CrateOf(macro.f)) : nullptr;
    if (from && from->std) continue;  // derive(Hash), and a trait Hash of somebody else
    if (from && c && from->name.starts_with(c->name)) return Tri::Yes;  // serde_derive
    if (const Item same = known(N_Type); Is(same, DeclKind::Interface)) {
      if (same == trait) return Tri::Yes;
      continue;
    }
    if (!macro && OneOf(name, {"Clone", "Copy", "Debug", "Default", "PartialEq", "Eq", "PartialOrd", "Ord", "Hash"})) continue;
    return Tri::Maybe;
  }
  return Tri::No;
}

// derive(Clone) on S<T> is impl<T: Clone> Clone for S<T>.
Tri Check::Derived(T t, const Bound& b, int depth) {
  Tri r = HasDerive(t->def, b.trait);
  if (r == Tri::No || t->args.empty()) return r;
  auto c = CrateBy(CrateOf(b.trait.f));
  if (!c || !c->std) return r;
  for (T a : t->args) {
    a = Shallow(a);
    if (!a || a->k == TK::Var || a->k == TK::Const) continue;
    Bound q;
    q.trait = b.trait;
    if (!b.args.empty()) q.args.push_back(a);
    r = std::min(r, Implements(a, q, nullptr, depth + 1));
    if (r == Tri::No) break;
  }
  return r;
}

Item Check::Operator(const char* trait, sv method, T self, T rhs, sv instead) {
  const Item tr = Known(trait);
  const Item m = tr ? Child(tr, method, N_Value) : Item();
  self = Shallow(self);
  if (!m || !self || self->k == TK::Var) return m && self && self->lit ? m : Item();
  Subst s;
  if (rhs) {
    std::vector<DeclId> ps;
    if (TypeChildren(tr, ps)) s.v.push_back({{Item::Decl, tr.f, ps[0]}, rhs});
  }
  const Item r = InImpl(m, self, &s);
  if (r != m || instead.empty()) return r;
  const Item o = Child(tr, instead, N_Value), q = o ? InImpl(o, self, &s) : Item();  // != where only eq is written
  return q && q != o ? q : m;
}

// The iterators core makes with macros: what they give.
static int MacroIterator(sv name) {
  if (OneOf(name, {"Iter", "IterMut"})) return 1;
  if (OneOf(name, {"Split", "RSplit", "SplitN", "RSplitN", "SplitTerminator", "RSplitTerminator", "Matches", "RMatches", "SplitInclusive"})) return 2;
  if (OneOf(name, {"MatchIndices", "RMatchIndices"})) return 3;
  return 0;
}

Tri Check::Implements(T t, const Bound& b0, ImplFit* fit, int depth) {
  t = Shallow(t);
  if (!t || depth > 7 || Stop() || TooDeep()) return Tri::Maybe;
  if (t->flex && !t->gen && t->k != TK::Var && t->k != TK::Proj && Mentions(t, [](T x) { return x->k == TK::Param; })) t = Deep(t);  // &T, found out meanwhile: something may be said about it
  Bound b = b0;
  {
    Subst s;
    s.v.push_back({b.trait, t});
    if (t->k != TK::Param || t->def != b.trait)
      for (T& a : b.args) a = Apply(a, s);
  }
  const sv name = NameOf(b.trait);
  auto tc = CrateBy(CrateOf(b.trait.f));
  const bool std = tc && tc->std;
  if (std && OneOf(name, {"Send", "Sync", "Sized", "Unpin", "UnwindSafe", "RefUnwindSafe", "Freeze", "Any", "Pointee", "MetaSized", "PointeeSized", "Destruct", "Tuple"})) return Tri::Yes;
  if (t->k == TK::Var && t->lit == 1 && std && name == "SliceIndex") return Unify(t, MakePrim(P_usize)), Tri::Yes;
  if (t->k == TK::Var) return t->lit && std && OneOf(name, {"Copy", "Clone", "PartialEq", "PartialOrd", "Eq", "Ord", "Debug", "Display", "Default", "Hash", "Step"}) ? Tri::Yes : Tri::Maybe;
  if (t->k == TK::Never) return Tri::Yes;
  if (std && (name == "Fn" || name == "FnMut" || name == "FnOnce" || name == "AsyncFn" || name == "AsyncFnMut" || name == "AsyncFnOnce") &&
      (t->k == TK::Closure || t->k == TK::Fn || t->k == TK::FnDef)) {
    const T tuple = b.args.empty() ? nullptr : Shallow(b.args[0]);
    if (t->k == TK::Closure) {  // what it is given first: its result comes from that
      const auto [kb, ke] = b_->Kids(t->def.d);
      size_t n = 0;
      if (tuple && tuple->k == TK::Tuple)
        for (auto k = kb; k != ke; ++k)
          if (b_->u->decls[*k].kind == DeclKind::Param && n < tuple->args.size()) Coerce(TypeOfLocal(*k), tuple->args[n++]);
    }
    std::vector<T> ps;
    T ret = nullptr;
    if (!FnParts(t, ps, ret)) return Tri::Maybe;
    if (t->k != TK::Closure && tuple && tuple->k == TK::Tuple) {
      if (ps.size() != tuple->args.size()) return Tri::No;
      for (size_t k = 0; k < ps.size(); k++) Unify(ps[k], tuple->args[k]);
    }
    for (auto& [n, o] : b.assoc)
      if (n == "Output") {
        T r = ret;
        if (name.starts_with("Async") && r) r = Assoc(r, Known("core::future::Future"), "Output");
        Unify(o, r);
      }
    return Tri::Yes;
  }
  if (t->k == TK::Param || t->k == TK::Opaque || t->k == TK::Dyn || t->k == TK::Proj || t->gen) {
    std::vector<Bound> v;
    BoundsLike(t, [&](const Item& x) { return x == b.trait; }, v);
    int same = 0;
    for (auto& x : v) same += x.trait == b.trait;
    for (auto& x : v) {
      if (x.trait != b.trait) continue;
      const bool ok = Trial([&] {
        for (size_t k = 0; k < x.args.size() && k < b.args.size(); k++)
          if (!Unify(x.args[k], b.args[k])) return false;
        for (auto& [n, o] : b.assoc) {
          bool known = false;
          for (auto& [m, y] : x.assoc)
            if (m == n) Unify(y, o), known = true;
          if (!known) {
            Ty p{TK::Proj};
            p.def = b.trait, p.a = t, p.args = x.args, p.s = n;
            const T q = Make(std::move(p));
            Unify(o, q);
          }
        }
        return true;
      }, true);
      if (ok) return Tri::Yes;
    }
    if (t->k == TK::Proj && Mentions(t, [](T x) { return x->k == TK::Var; })) return Tri::Maybe;
    if (same && b.args.empty() && (t->k == TK::Param || t->k == TK::Proj)) return Tri::No;  // (it is, but not with that Item)
  }
  if (std && (name == "Copy" || name == "Clone")) {
    switch (t->k) {
      case TK::Prim: return t->n == P_str ? Tri::No : Tri::Yes;
      case TK::Ref: return t->lit ? Tri::No : Tri::Yes;
      case TK::Ptr: case TK::Fn: case TK::FnDef: case TK::Closure: return Tri::Yes;
      case TK::Slice: case TK::Dyn: return Tri::No;
      case TK::Array: return Implements(t->a, b, nullptr, depth + 1);
      case TK::Tuple: {
        Tri r = Tri::Yes;
        for (T a : t->args) r = std::min(r, Implements(a, b, nullptr, depth + 1));
        return r;
      }
      default: break;
    }
  }
  if (std && name == "FnPtr") return t->k == TK::Fn ? Tri::Yes : Tri::No;
  if (t->k == TK::Adt)
    if (const Tri d = Derived(t, b, depth); d != Tri::No)
      if (b.args.empty() || !b.args[0] || Open(b.args[0]) || Trial([&] { return Unify(b.args[0], t); }, true)) return d;  // (or an impl for another type)
  auto builtIn = [&] {  // what core does with macros
    if (std && t->k == TK::Prim) {
      if (OneOf(name, {"PartialEq", "PartialOrd", "Eq", "Ord", "Debug", "Display", "Hash", "Default", "ToString"}) && !(name == "Default" && t->n == P_str) && !(t->n >= P_f16 && OneOf(name, {"Eq", "Ord", "Hash"}))) {
        if (!b.args.empty() && t->n != P_str) Trial([&] { return Unify(b.args[0], t); }, true);  // (str is also compared with other strings)
        if (name != "ToString") return true;
      }
      if (t->n >= P_i8 && OneOf(name, {"Add", "Sub", "Mul", "Div", "Rem", "BitAnd", "BitOr", "BitXor", "Shl", "Shr", "Neg", "Not", "Step", "Sum", "Product", "AddAssign", "SubAssign", "MulAssign",
                                       "DivAssign", "RemAssign", "BitAndAssign", "BitOrAssign", "BitXorAssign", "ShlAssign", "ShrAssign"})) {
        for (auto& [n, o] : b.assoc)
          if (n == "Output") Unify(o, t);
        return true;
      }
    }
    if (std && t->k == TK::Tuple && OneOf(name, {"PartialEq", "PartialOrd", "Eq", "Ord", "Debug", "Hash", "Default"})) return true;
    return false;
  };
  if (!fit && builtIn()) return Tri::Yes;
  // impls
  struct Hit {
    Item impl;
    Tri sure;
  };
  std::vector<Hit> hits;
  const bool open = Open(t) || std::any_of(b.args.begin(), b.args.end(), [&](T a) { return Open(a); });  // (then the others that may be count too)
  bool settled = false;
  ImplsFor(Hash(NameOf(b.trait)), HeadOf(t), b.trait, t, [&](const Item& i) {
    Subst s;
    Tri sure = Tri::Yes;
    bool fits = false;
    // Nothing else can be: what it settles stays. (To do that a second time would double the work with each level.)
    settled = Trial([&] { return (fits = FitImpl(i, t, &b, s, sure, depth)) && !open && hits.empty() && sure == Tri::Yes; }, true);
    if (fits) hits.push_back({i, sure});
    if (settled && fit) fit->impl = i, fit->sub = std::move(s), fit->sure = sure;
    return !settled && !Stop();
  }, &b);
  if (settled) return Tri::Yes;
  const Hit* best = nullptr;
  int yes = 0;
  for (auto& h : hits) {
    yes += h.sure == Tri::Yes;
    if (!best || h.sure > best->sure) best = &h;
  }
  if (std && t->k == TK::Prim && OneOf(name, {"From", "TryFrom"}) && !b.args.empty())  // usize::from(n): most of these are made by macros
    if (const T a = Shallow(b.args[0]); a && a->k == TK::Var) return Doubt(a), Tri::Maybe;
  if (best && open && std && OneOf(name, {"From", "TryFrom"}) && !b.args.empty())  // X::from(what is not known yet): nobody means From<T> for T, and it can be the only one found
    if (const T a = Shallow(b.args[0]), of = Lower(best->impl.f, D(best->impl).type, best->impl); a && a->k == TK::Var && !a->lit && of && of->k == TK::Param) return best->sure;
  if (best && (hits.size() == 1 || (yes == 1 && !open))) {
    Subst s;
    Tri sure = Tri::Yes;
    if (fit && best->sure != Tri::Yes && builtIn()) return Tri::Yes;
    Trial([&] { return FitImpl(best->impl, t, &b, s, sure, depth); }, true);
    if (fit) fit->impl = best->impl, fit->sub = std::move(s), fit->sure = sure;
    return best->sure;
  }
  if (!hits.empty()) return yes ? Tri::Yes : Tri::Maybe;
  if (fit && builtIn()) return Tri::Yes;
  if (std && t->k == TK::Adt && OneOf(name, {"Iterator", "DoubleEndedIterator", "ExactSizeIterator", "FusedIterator"}) && MacroIterator(NameOf(t->def)))
    if (auto c = CrateBy(CrateOf(t->def.f)); c && c->std) {
      for (auto& [n, o] : b.assoc)
        if (n == "Item") Unify(o, Assoc(t, b.trait, "Item"));
      return Tri::Yes;
    }
  if (std && OneOf(name, {"Iterator", "DoubleEndedIterator", "ExactSizeIterator", "Deref", "DerefMut", "Future", "Error"})) return Tri::No;
  if (t->k == TK::Fn || t->k == TK::FnDef) return Tri::Maybe;
  return Tri::No;
}

T Check::Assoc(T self, const Item& trait, sv name, std::vector<T> args) {
  if (!self || !trait) return nullptr;
  Ty p{TK::Proj};
  p.def = trait, p.a = self, p.s = name, p.args = std::move(args);
  std::vector<DeclId> ps;
  for (size_t k = TypeChildren(trait, ps); p.args.size() < k;) p.args.push_back(Fresh());
  const T t = Shallow(Make(std::move(p)));
  return t;
}

T Check::Projected(T t, int) {
  if (auto it = projected_.find(t); it != projected_.end()) return it->second;
  const T s = Shallow(t->a);
  if (!s || s->k == TK::Var || projecting_ > 12 || Stop()) return t;
  projecting_++;
  struct Out {
    int& n;
    ~Out() { n--; }
  } out{projecting_};
  auto done = [&](T r) {
    if (!r) return t;
    if (!Stop() && !r->flex) projected_[t] = r;
    return r;
  };
  const sv tn = NameOf(t->def);
  if (t->s == "Output" && (tn == "FnOnce" || tn == "FnMut" || tn == "Fn")) {
    std::vector<T> ps;
    T ret = nullptr;
    if (FnParts(s, ps, ret)) return done(ret);
  }
  if (s->k == TK::Param || s->k == TK::Opaque || s->k == TK::Dyn || s->k == TK::Proj) {
    std::vector<Bound> v;
    BoundsOf(s, v, false);
    bool has = false;
    auto look = [&]() -> T {
      for (auto& b : v) {
        if (b.trait == t->def) has = true;
        for (auto& [n, a] : b.assoc)
          if (n == t->s && a && a != t && (b.trait == t->def || !Child(b.trait, n, N_Type))) return a;
      }
      return nullptr;
    };
    if (const T a = look()) return done(a);
    bool more = false;
    for (auto& b : v) {
      const Above& up = AboveOf(b.trait);
      more |= std::find(up.assoc.begin(), up.assoc.end(), t->s) != up.assoc.end();
      has |= std::find(up.traits.begin(), up.traits.end(), t->def) != up.traits.end();
    }
    if (more) {
      Supers(v, s);
      if (const T a = look()) return done(a);
    }
    if (has) return t;
  }
  ImplFit fit;
  Bound b;
  b.trait = t->def, b.args = t->args;
  const Tri r = Implements(s, b, &fit, 0);
  if (r == Tri::No) return t;
  if (fit.impl) {
    if (const Item m = Child(fit.impl, t->s, N_Type)) {
      std::vector<DeclId> ps;
      TypeChildren(m, ps);
      const Info& in = *File(m.f);
      const Decl& d = in.u->decls[m.d];
      if (!d.type) return t;
      Also(m, fit.impl, fit.sub);
      return done(Apply(Lower(m.f, d.type, m), fit.sub));
    }
    if (const Item m = Child(t->def, t->s, N_Type)) {
      const Decl& d = D(m);
      Subst sub;
      sub.v.push_back({t->def, s});
      if (d.type) return done(Apply(Lower(m.f, d.type, m), sub));
    }
    return t;
  }
  auto c = CrateBy(CrateOf(t->def.f));
  if (!c || !c->std) return t;
  if (tn == "Iterator" && t->s == "Item" && s->k == TK::Adt) {
    const int k = MacroIterator(NameOf(s->def));
    if (k == 1 && !s->args.empty()) return done(MakeRef(s->args[0], NameOf(s->def) == "IterMut"));
    const bool slice = k == 2 && s->args.size() > 1 && Shallow(s->args[0]) && PathName(PathParent(PathOf(s->def.f))) == L"slice";
    if (slice) {
      Ty x{TK::Slice};
      x.a = s->args[0];
      return done(MakeRef(Make(std::move(x)), false));
    }
    if (k == 2) return done(MakeRef(MakePrim(P_str), false));
    if (k == 3) {
      Ty x{TK::Tuple};
      x.args = {MakePrim(P_usize), MakeRef(MakePrim(P_str), false)};
      return done(Make(std::move(x)));
    }
  }
  if (s->k == TK::Prim && t->s == "Output" && s->n >= P_i8) return done(s);
  if (s->k == TK::Prim && t->s == "Err" && tn == "FromStr" && s->n >= P_i8) return done(MakeKnown(s->n >= P_f16 ? "core::num::ParseFloatError" : "core::num::ParseIntError", {}));
  if (s->k == TK::Prim && t->s == "Error" && tn == "TryFrom" && s->n >= P_i8) return done(MakeKnown("core::num::TryFromIntError", {}));
  if (s->k == TK::Prim && t->s == "Owned" && tn == "ToOwned") return done(s);
  return t;
}

void Check::AddPreds(const Item& owner, const Subst& s) {
  std::vector<Pred> v;
  PredsOf(owner, v);
  for (auto& p : v) {
    for (T& a : p.b.args) a = Apply(a, s);
    for (auto& [n, a] : p.b.assoc) a = Apply(a, s);
    p.t = Apply(p.t, s);
    if (open_.size() < 4000) open_.push_back(std::move(p));
  }
}

void Check::Work() {
  if (working_) return;
  working_ = true;
  for (int round = 0; round < 4 && !Stop(); round++) {
    bool moved = false;
    std::vector<Pred> v;
    v.swap(open_);
    for (auto& p : v) {
      const T t = Shallow(p.t);
      const size_t mark = trail_.size();
      Tri r = Tri::Maybe;
      const bool useful = p.b.assoc.size() || p.b.args.size();
      if (!useful) continue;  // (it says nothing about others)
      if (t && (t->k != TK::Var || t->lit)) r = Implements(t, p.b);
      moved |= trail_.size() != mark;
      if (r == Tri::Maybe && open_.size() < 4000) open_.push_back(std::move(p));
    }
    if (!moved) break;
  }
  working_ = false;
}

// ---------------------------------------------------------------- methods
T Check::Deref(T t) {
  t = Shallow(t);
  if (!t) return nullptr;
  if (t->k == TK::Ref) return Shallow(t->a);
  if (t->k != TK::Adt && t->k != TK::Param && t->k != TK::Opaque && t->k != TK::Proj) return nullptr;
  const Item d = Known("core::ops::Deref");
  if (!d) return nullptr;
  const T r = Assoc(t, d, "Target");
  if (r && r->k == TK::Proj && r->def == d && Same(r->a, t)) {
    std::vector<Bound> v;
    auto is = [&](const Item& x) { return x == d; };
    BoundsLike(t, is, v);
    return std::any_of(v.begin(), v.end(), [&](auto& b) { return is(b.trait); }) ? r : nullptr;
  }
  return r;
}

void Check::Steps(T t, std::vector<T>& out) {
  t = Shallow(t);
  for (int n = 0; t && n < 10 && !Stop(); n++) {
    if (std::any_of(out.begin(), out.end(), [&](T o) { return Same(o, t); })) return;
    out.push_back(t);
    if (t->k == TK::Array) {
      Ty s{TK::Slice};
      s.a = t->a;
      out.push_back(Make(std::move(s)));
      return;
    }
    t = Deref(t);
  }
}

// The traits in scope that have something of this name.
void Check::InScope(const Item& scope, sv method, Items& out) {
  const Info* in = File(scope.f);
  if (!in) return;
  auto put = [&](const Item& tr) {
    if (tr && (method.empty() || Child(tr, method, N_Value)) && std::find(out.begin(), out.end(), tr) == out.end()) out.push_back(tr);
  };
  auto camel = [](sv n) {
    n = Plain(n);
    if (n == "_") return true;
    if (n.empty() || !(n[0] >= 'A' && n[0] <= 'Z')) return false;
    return n.find('_') == sv::npos || std::any_of(n.begin(), n.end(), [](char c) { return c >= 'a' && c <= 'z'; });  // (not the constants)
  };
  DeclId d = scope.d;
  for (;; d = in->u->decls[d].parent) {
    if (const Item o = OuterOf(scope.f, d)) return InScope(o, method, out);
    const bool mod = d == kNone || IsMod(in->u->decls[d]);
    if (mod || IsBlock(in->u->decls[d])) {
      const uint64_t key = (uint64_t)scope.f << 32 | d;
      auto it = scopeTraits_.find(key);
      if (it == scopeTraits_.end()) {
        Items all;
        auto each = [&](sv n, const Item& i) {
          if (!camel(n)) return;
          Items v;
          if (i.k == Item::Use) UseTarget(i.f, i.d, N_Type, v);
          else v.push_back(i);
          for (auto& x : v)
            if (Is(x, DeclKind::Interface) && std::find(all.begin(), all.end(), x) == all.end()) all.push_back(x);
        };
        const Item m{Item::Decl, scope.f, d};
        if (mod) {
          Everything(m, m, each, 0, MacroDef::Trait);
        } else {
          const auto [b, e] = in->Kids(d);
          for (auto k = b; k != e; ++k)
            if (in->u->decls[*k].kind == DeclKind::Interface) each(in->S(in->u->decls[*k].name), {Item::Decl, scope.f, *k});
          for (uint32_t k = 0; k < in->u->imports.size(); k++) {
            const Import& u = in->u->imports[k];
            if (u.scope != d || u.flags & I_Off) continue;
            if (u.alias) {
              each(in->S(u.alias), {Item::Use, scope.f, k});
              continue;
            }
            Found t;
            if (Resolve(PathOfType(*in->u, u.type), m, N_Type, u.span.pos, t, 1))
              for (auto& i : t.items)
                if (IsModule(i)) Everything(i, ModuleOf(scope.f, d), each);
          }
        }
        it = scopeTraits_.emplace(key, std::move(all)).first;
      }
      for (auto& i : it->second) put(i);
      if (mod) break;
    } else if (const Decl& x = in->u->decls[d]; IsImpl(x) && x.flags & F_TraitImpl) {
      Bound b;
      if (LowerBound(scope.f, in->u->lists[x.bases.first], {Item::Decl, scope.f, d}, b)) put(b.trait);
    } else if (x.kind == DeclKind::Interface) {
      put({Item::Decl, scope.f, d});
    }
  }
  static const struct {
    const char *method, *trait;
  } kPrelude[] = {{"into_iter", "core::iter::IntoIterator"}, {"extend", "core::iter::Extend"}, {"next_back", "core::iter::DoubleEndedIterator"}, {"rfold", "core::iter::DoubleEndedIterator"},
                  {"rfind", "core::iter::DoubleEndedIterator"}, {"nth_back", "core::iter::DoubleEndedIterator"}, {"try_rfold", "core::iter::DoubleEndedIterator"},
                  {"len", "core::iter::ExactSizeIterator"}, {"clone", "core::clone::Clone"}, {"clone_from", "core::clone::Clone"}, {"eq", "core::cmp::PartialEq"}, {"ne", "core::cmp::PartialEq"},
                  {"partial_cmp", "core::cmp::PartialOrd"}, {"lt", "core::cmp::PartialOrd"}, {"le", "core::cmp::PartialOrd"}, {"gt", "core::cmp::PartialOrd"}, {"ge", "core::cmp::PartialOrd"},
                  {"cmp", "core::cmp::Ord"}, {"max", "core::cmp::Ord"}, {"min", "core::cmp::Ord"}, {"clamp", "core::cmp::Ord"}, {"default", "core::default::Default"},
                  {"as_ref", "core::convert::AsRef"}, {"as_mut", "core::convert::AsMut"}, {"into", "core::convert::Into"}, {"from", "core::convert::From"},
                  {"try_into", "core::convert::TryInto"}, {"try_from", "core::convert::TryFrom"}, {"to_owned", "alloc::borrow::ToOwned"}, {"clone_into", "alloc::borrow::ToOwned"},
                  {"to_string", "alloc::string::ToString"}, {"from_iter", "core::iter::FromIterator"}, {"drop", "core::ops::Drop"}, {"into_future", "core::future::IntoFuture"}};
  put(Known("core::iter::Iterator"));
  for (auto& p : kPrelude)
    if (method.empty() || method == p.method) put(Known(p.trait));
}

SelfKind KindOfSelf(const Info& in, DeclId d) {
  const Decl& x = in.u->decls[d];
  if (x.flags & F_SelfRef) return S_Ref;
  if (x.flags & F_SelfMut) return S_Mut;
  if (x.flags & F_Static || x.kind != DeclKind::Method) return S_None;
  const auto [b, e] = in.Kids(d);
  for (auto k = b; k != e; ++k) {
    const Decl& p = in.u->decls[*k];
    if (p.kind != DeclKind::Param) continue;
    const Type& t = in.u->types[p.type];
    if (t.kind == TypeKind::Ref) return in.u->types[t.a].kind == TypeKind::Name && !in.u->types[t.a].args.count ? (t.name ? S_Mut : S_Ref) : S_Other;
    if (t.kind == TypeKind::Name && in.S(t.name) == "Self") return S_Value;
    return S_Other;
  }
  return S_None;
}

bool Check::FindMethod(T recv, sv name, const Item& scope, Callee& out) {
  std::vector<T> steps;
  Steps(recv, steps);
  if (steps.empty()) return false;
  struct Cand {
    Item fn;
    Subst sub;
    SelfKind kind;
    Tri sure;
    Item trait;
    Bound bound;
    Tri on = Tri::Yes;  // (the impl)
  };
  struct Of {
    T t;
    std::vector<Cand> own, traits;
  };
  std::deque<Of> seen;
  Items scopeTraits;
  bool haveTraits = false;
  auto of = [&](T v) -> Of& {
    for (auto& o : seen)
      if (o.t == v || Same(o.t, v)) return o;
    Of& o = seen.emplace_back();
    o.t = v;
    if (v->k == TK::Adt && v->lit) return o;
    const bool rigid = v->k == TK::Param || v->k == TK::Opaque || v->k == TK::Dyn || v->k == TK::Proj;
    if (rigid) {
      std::vector<Bound> bs;
      BoundsLike(v, [&](const Item& x) { return (bool)Child(x, name, N_Value); }, bs);
      for (auto& b : bs)
        if (const Item m = Child(b.trait, name, N_Value); m && Is(m, DeclKind::Method)) {
          Cand c{m, {}, KindOfSelf(*File(m.f), m.d), Tri::Yes, b.trait, b};
          c.sub.v.push_back({b.trait, v});
          std::vector<DeclId> ps;
          TypeChildren(b.trait, ps);
          for (size_t k = 0; k < ps.size() && k < b.args.size(); k++) c.sub.v.push_back({{Item::Decl, b.trait.f, ps[k]}, b.args[k]});
          o.own.push_back(std::move(c));
        }
    }
    if (!rigid || v->k == TK::Dyn)
      if (v->k != TK::Ref && v->k != TK::Tuple && v->k != TK::Fn && v->k != TK::FnDef && v->k != TK::Closure && v->k != TK::Var)
        ImplsFor(0, HeadOf(v), {}, v, [&](const Item& i) {
          const Item m = Child(i, name, N_Value);
          if (!m || !Is(m, DeclKind::Method) || D(m).flags & F_Off) return !Stop();
          Cand c{m, {}, KindOfSelf(*File(m.f), m.d), Tri::Yes, {}, {}};
          if (c.kind == S_None) return !Stop();
          c.on = On(i);
          if (Trial([&] { return FitImpl(i, v, nullptr, c.sub, c.sure, 1); })) o.own.push_back(std::move(c));
          return !Stop() && !(o.own.size() == 1 && !Open(v) && o.own[0].sure == Tri::Yes && o.own[0].on == Tri::Yes);
        });
    if (!haveTraits) haveTraits = true, InScope(scope, name, scopeTraits);
    for (auto& tr : scopeTraits) {
      if (std::any_of(o.own.begin(), o.own.end(), [&](auto& c) { return c.trait == tr; })) continue;
      const Item m = Child(tr, name, N_Value);
      if (!m || !Is(m, DeclKind::Method)) continue;
      Cand c{m, {}, KindOfSelf(*File(m.f), m.d), Tri::Maybe, tr, {}};
      if (c.kind == S_None) continue;
      c.bound.trait = tr;
      std::vector<DeclId> ps;
      for (size_t k = TypeChildren(tr, ps); k--;) c.bound.args.push_back(Fresh());
      Trial([&] {
        c.sure = Implements(v, c.bound);
        return false;
      });
      if (c.sure == Tri::No) continue;
      o.traits.push_back(std::move(c));
    }
    return o;
  };
  const Cand* maybe = nullptr;
  T maybeT = nullptr;
  std::vector<const Cand*> others;
  auto pick = [&](const std::vector<Cand>& v, SelfKind k, T self) {
    const Cand* hit = nullptr;
    int n = 0;
    const bool on = std::any_of(v.begin(), v.end(), [&](auto& c) { return c.kind == k && c.on == Tri::Yes && c.sure != Tri::No; });
    for (auto& c : v) {
      if (c.kind != k || (on && c.on != Tri::Yes)) continue;
      if (c.sure == Tri::Yes) {
        if (!hit) hit = &c;
        n++;
        others.push_back(&c);
      } else {
        if (!maybe) maybe = &c, maybeT = self;
        others.push_back(&c);
      }
    }
    if (!hit && maybe && maybeT == self && !maybe->trait) {  // its own method, for all that can be seen: the one a call takes
      int own = 0;
      for (auto& c : v) own += c.kind == k && !(on && c.on != Tri::Yes);
      if (own == 1) hit = maybe, n = 1, maybe = nullptr;
    }
    if (!hit) return false;
    if (n == 1) others.clear();
    else std::erase_if(others, [&](auto* c) { return c->sure != Tri::Yes; });
    out.fn = hit->fn, out.self = self, out.sub = hit->sub, out.sure = n == 1;
    if (hit->trait && out.sub.v.empty()) {
      out.sub.v.push_back({hit->trait, self});
      std::vector<DeclId> ps;
      TypeChildren(hit->trait, ps);
      for (size_t j = 0; j < ps.size(); j++) out.sub.v.push_back({{Item::Decl, hit->trait.f, ps[j]}, hit->bound.args[j]});
    }
    if (!hit->trait) {  // solve for its parameters again, for good
      Subst s;
      Tri sure = Tri::Yes;
      const Item impl{Item::Decl, hit->fn.f, D(hit->fn).parent};
      Trial([&] { return FitImpl(impl, self, nullptr, s, sure, 1); }, true);
      out.sub = std::move(s);
    }
    if (n > 1)
      for (auto* c : others) out.others.push_back(c->fn);
    return true;
  };
  for (size_t i = 0; i < steps.size() && !Stop(); i++) {
    const T u = steps[i];
    if (u->k == TK::Var && !u->lit) break;
    for (bool traits : {false, true}) {
      auto list = [&](T v) -> const std::vector<Cand>& {
        Of& o = of(v);
        return traits ? o.traits : o.own;
      };
      if (pick(list(u), S_Value, u)) return true;
      if (u->k == TK::Ref && u->a) {
        const T a = Shallow(u->a);
        if (a && !(a->k == TK::Var && !a->lit) && pick(list(a), u->lit ? S_Mut : S_Ref, a)) return true;
      }
      if (u->k == TK::Adt && !u->args.empty() && OneOf(NameOf(u->def), {"Box", "Rc", "Arc", "Pin"})) {
        T a = Shallow(u->args[0]);
        if (a && a->k == TK::Ref) a = Shallow(a->a);
        if (a && a->k == TK::Adt && !a->args.empty() && NameOf(u->def) == "Pin" && !pick(list(a), S_Other, a)) a = Shallow(a->args[0]);
        if (a && a->k != TK::Var && pick(list(a), S_Other, a)) return true;
      }
    }
    for (bool mut : {false, true})
      for (bool traits : {false, true}) {
        Of& o = of(u);
        if (pick(traits ? o.traits : o.own, mut ? S_Mut : S_Ref, u)) return true;
        if (traits) {
          const T r = MakeRef(u, mut);
          if (!scopeTraits.empty() && pick(of(r).traits, S_Value, r)) return true;
        }
      }
    if (maybe && u->k == TK::Adt && maybeT == u && Open(u)) break;  // (what is behind it comes later)
  }
  if (!maybe) return false;
  // (what may be: one candidate is taken, several are all given)
  out.fn = maybe->fn, out.self = maybeT, out.sub = maybe->sub;
  for (auto* c : others)
    if (std::find(out.others.begin(), out.others.end(), c->fn) == out.others.end()) out.others.push_back(c->fn);
  out.sure = out.others.size() <= 1;
  if (out.sure) out.others.clear();
  if (maybe->trait && out.sub.v.empty()) {
    out.sub.v.push_back({maybe->trait, maybeT});
    std::vector<DeclId> ps;
    TypeChildren(maybe->trait, ps);
    for (size_t j = 0; j < ps.size(); j++) out.sub.v.push_back({{Item::Decl, maybe->trait.f, ps[j]}, maybe->bound.args[j]});
  }
  return true;
}

void Check::AssocItem(T self, sv name, uint8_t ns, const Item& scope, Found& out) {
  self = Shallow(self);
  if (!self || Stop()) return;
  out.self = self;
  auto fromBound = [&](const Bound& b, const Item& m) {
    if (Is(m, DeclKind::TypeAlias)) {
      Ty t{TK::Proj};
      t.def = b.trait, t.a = self, t.args = b.args, t.s = name;
      out.items = {m}, out.type = Shallow(Make(std::move(t)));
      return;
    }
    out.items.push_back(m);
    if (out.items.size() > 1) return;
    out.sub.v.push_back({b.trait, self});
    std::vector<DeclId> ps;
    TypeChildren(b.trait, ps);
    for (size_t k = 0; k < ps.size(); k++) out.sub.v.push_back({{Item::Decl, b.trait.f, ps[k]}, k < b.args.size() && b.args[k] ? b.args[k] : Fresh()});
  };
  if (self->k == TK::Param || self->k == TK::Opaque || self->k == TK::Dyn || self->k == TK::Proj) {
    std::vector<Bound> v;
    BoundsOf(self, v, false);
    for (auto& b : v)
      if (const Item m = Child(b.trait, name, ns)) return fromBound(b, m);
    if (std::any_of(v.begin(), v.end(), [&](auto& b) { auto& up = AboveOf(b.trait).traits; return std::any_of(up.begin(), up.end(), [&](auto& x) { return (bool)Child(x, name, ns); }); })) {
      Supers(v, self);
      for (auto& b : v)
        if (const Item m = Child(b.trait, name, ns)) return fromBound(b, m);
    }
    if (scope.f != env_.f || scope.d != env_.d) {  // a where-clause around the place that is read
      const Item env = env_;
      env_ = scope, v.clear();
      EnvBounds(self, v);
      Supers(v, self);
      env_ = env;
      for (auto& b : v)
        if (const Item m = Child(b.trait, name, ns)) return fromBound(b, m);
    }
  }
  if (ns & N_Type) {  // Self::Item in an impl of the trait
    for (Item impl = scope.d == kNone || !File(scope.f) ? Item() : scope; impl; impl = Up(impl))
      if (const Decl& x = D(impl); IsImpl(x)) {
        if (!Same(SelfOf(impl), self)) break;
        if (const Item m = Child(impl, name, N_Type)) {
          out.items = {m}, out.type = TypeOfItem(m, nullptr);
          return;
        }
        Bound b;
        if (x.flags & F_TraitImpl && LowerBound(impl.f, File(impl.f)->u->lists[x.bases.first], impl, b)) {
          std::vector<Bound> all{b};
          Supers(all, self);
          for (auto& s : all)
            if (const Item m = Child(s.trait, name, N_Type)) return fromBound(s, m);
        }
        break;
      }
  }
  if (self->k == TK::Var) return;
  Item first;
  Tri best = Tri::No;
  ImplsFor(0, HeadOf(self), {}, self, [&](const Item& i) {
    const Item m = Child(i, name, ns);
    if (!m || D(m).flags & F_Off) return !Stop();
    Subst s;
    Tri sure = Tri::Yes;
    if (!Trial([&] { return FitImpl(i, self, nullptr, s, sure, 1); })) return !Stop();
    sure = std::min(sure, On(i));
    if (sure > best) out.items.clear(), best = sure, first = IsMade(m.f) ? Item{Item::Decl, m.f, D(m).parent} : i;
    if (sure == best) out.items.push_back(m);
    return !Stop() && !(best == Tri::Yes && !Open(self));
  });
  if (!out.items.empty()) {
    if (out.items.size() == 1) {
      Tri sure = Tri::Yes;
      Trial([&] { return FitImpl(first, self, nullptr, out.sub, sure, 1); }, true);
      if (Is(out.items[0], DeclKind::TypeAlias)) out.type = Shallow(Apply(TypeOfItem(out.items[0], nullptr), out.sub));
    }
    return;
  }
  if (!(ns & N_Value)) return;
  Items traits;
  InScope(scope, name, traits);
  std::vector<std::pair<Bound, Tri>> hits;
  for (auto& tr : traits) {
    Bound b;
    b.trait = tr;
    std::vector<DeclId> ps;
    for (size_t k = TypeChildren(tr, ps); k--;) b.args.push_back(Fresh());
    Tri r = Tri::No;
    Trial([&] {
      r = Implements(self, b);
      return false;
    });
    if (r != Tri::No) hits.push_back({std::move(b), r});
  }
  const bool yes = std::any_of(hits.begin(), hits.end(), [](auto& h) { return h.second == Tri::Yes; });
  for (auto& [b, r] : hits)
    if (!yes || r == Tri::Yes)
      if (const Item m = Child(b.trait, name, ns)) fromBound(b, m);
}

Item Check::InImpl(const Item& m, T self, Subst* sub) {
  if (!m || m.k != Item::Decl || m.d == kNone) return m;
  const Decl& x = D(m);
  self = Shallow(self);
  if (x.parent == kNone || !self || self->k == TK::Var) return m;
  const Item trait{Item::Decl, m.f, x.parent};
  if (!Is(trait, DeclKind::Interface)) return m;
  if (self->k == TK::Param || self->k == TK::Dyn || self->k == TK::Opaque || self->k == TK::Proj) return m;
  Bound b;
  b.trait = trait;
  std::vector<DeclId> ps;
  TypeChildren(trait, ps);
  for (DeclId p : ps) {
    const T a = sub ? sub->Get({Item::Decl, m.f, p}) : nullptr;
    b.args.push_back(a ? a : Fresh());
  }
  ImplFit fit;
  Trial([&] {
    Implements(self, b, &fit);
    return false;
  });
  if (!fit.impl) return m;
  const Item r = Child(fit.impl, NameOf(m), N_All);
  return r ? r : m;
}

}  // namespace lang::rust
