// Rust: the types of expressions, in the file the question is about (see check.h).
//
// An expression is typed when it is asked for, and once. What is not known at that point is a Var; other expressions
// may say later what it is. When a question runs into a Var, the whole function is read (Settle).
#pragma optimize("s", on)
#include "check.h"

namespace lang::rust {
using sv = std::string_view;

static bool OneOf(sv n, std::initializer_list<sv> l) { return std::find(l.begin(), l.end(), n) != l.end(); }

Item Check::ScopeItem(uint32_t pos) {
  if (pos == lastPos_) return {Item::Decl, body_, lastScope_};
  lastPos_ = pos, lastScope_ = ScopeAt(*b_, pos);
  return {Item::Decl, body_, lastScope_};
}

T Check::TypeOf(ExprId e) {
  if (!e || e >= b_->u->exprs.size() || Stop() || depth_ > 140 || TooDeep()) return nullptr;
  if (types_.empty()) types_.resize(b_->u->exprs.size()), state_.resize(b_->u->exprs.size());
  if (state_[e]) return types_[e];
  state_[e] = 1;
  depth_++;
  const T t = Typed(e);
  depth_--;
  if (state_[e] == 1) types_[e] = t;
  state_[e] = 2;
  return types_[e];
}

T Check::TypeOfLocal(DeclId d) {
  if (auto it = locals_.find(d); it != locals_.end()) return it->second;
  const Unit& u = *b_->u;
  const Decl& x = u.decls[d];
  if (!localBusy_.insert(d).second) return nullptr;
  T t = nullptr;
  if (x.type) t = Lower(body_, x.type, ScopeItem(x.span.pos));
  if (x.lambda && (!t || locals_.find(d) == locals_.end())) {
    Expect(x.lambda);
    if (auto it = locals_.find(d); it != locals_.end()) {
      localBusy_.erase(d);
      return it->second;
    }
  }
  if (!x.type && x.init) {
    // (mut a in a pattern is the value itself, up to the edition of 2024)
    const Expr& v = u.exprs[x.init];
    sv before = sv(*b_->text).substr(0, x.nameSpan.pos);
    auto word = [&](sv w) {
      while (!before.empty() && isspace((unsigned char)before.back())) before.remove_suffix(1);
      return before.ends_with(w) && (before.remove_suffix(w.size()), true);
    };
    if (v.op == kBind && (v.kind == ExprKind::Member || v.kind == ExprKind::Element) && word("mut") && !word("ref")) plain_ = true, t = PatternPart(x.init);
    else t = TypeOf(x.init);
  }
  if (x.type && x.init && !x.lambda) Coerce(t, TypeOf(x.init)), Work();
  localBusy_.erase(d);
  if (!t && x.kind == DeclKind::Local) t = Fresh();
  locals_[d] = t;
  return t;
}

// ---------------------------------------------------------------- paths
T Check::ValueType(const Item& i, const Found& f, const std::vector<T>* targs) {
  if (i.k != Item::Decl || i.d == kNone) return nullptr;
  const Info* in = File(i.f);
  if (!in) return nullptr;
  const Decl& x = in->u->decls[i.d];
  std::vector<DeclId> ps;
  switch (x.kind) {
    case DeclKind::Local: case DeclKind::Param: return TypeOfLocal(i.d);
    case DeclKind::TypeParam: return x.flags & F_Const ? Lower(i.f, x.type, i) : nullptr;
    case DeclKind::Variable:
      if (x.flags & F_Keyed) {
        const Item key = Known("std::thread::LocalKey");
        std::vector<T> a{Lower(i.f, x.type, i)};
        return key ? TypeOfItem(key, &a) : nullptr;
      }
      [[fallthrough]];
    case DeclKind::Field: return Apply(Lower(i.f, x.type, i), f.sub);
    case DeclKind::Function: case DeclKind::Method: {
      Ty t{TK::FnDef};
      t.def = i, t.sub = f.sub;
      TypeChildren(i, ps);
      for (size_t k = 0; k < ps.size(); k++) {
        const Item p{Item::Decl, i.f, ps[k]};
        const T a = targs && k < targs->size() && (*targs)[k] ? (*targs)[k] : nullptr;
        if (a || !t.sub.Get(p)) t.sub.v.push_back({p, a ? a : Fresh()});
      }
      return Make(std::move(t));
    }
    case DeclKind::Struct: case DeclKind::EnumMember: {
      const Item owner{Item::Decl, i.f, x.kind == DeclKind::Struct ? i.d : x.parent};
      Ty t{TK::FnDef};
      t.def = i;
      std::vector<T> args;
      const T self = Shallow(f.self);
      TypeChildren(owner, ps);
      for (size_t k = 0; k < ps.size(); k++) {
        const Item p{Item::Decl, i.f, ps[k]};
        T a = f.sub.Get(p);
        if (!a && self && self->k == TK::Adt && self->def == owner && k < self->args.size()) a = self->args[k];
        if (!a) a = Fresh();
        args.push_back(a), t.sub.v.push_back({p, a});
      }
      bool fields = false;
      const auto [b, e] = in->Kids(i.d);
      for (auto k = b; k != e; ++k) fields |= in->u->decls[*k].kind == DeclKind::Field;
      if (fields) return Make(std::move(t));
      return TypeOfItem(owner, &args);
    }
    default: return nullptr;
  }
}

bool Check::PathValue(ExprId e, Found& f, T* type) {
  const Unit& u = *b_->u;
  const Expr& x = u.exprs[e];
  const Path p = PathOfExpr(u, e);
  const Item scope = ScopeItem(x.span.pos);
  if (!Resolve(p, scope, N_Value, x.nameSpan.pos, f) || f.items.empty()) return false;
  if (!type) return true;
  if (f.items.size() > 1) {  // (one of several: the type only when it is the same)
    *type = nullptr;
    return true;
  }
  std::vector<T> targs;
  if (x.targs.count && !Is(f.items[0], DeclKind::EnumMember)) targs = LowerArgs(body_, x.targs, scope, 0);
  *type = ValueType(f.items[0], f, targs.empty() ? nullptr : &targs);
  return true;
}

// ---------------------------------------------------------------- members
Item Check::FieldOf(T t, sv name, T* type, bool deref) {
  std::vector<T> steps;
  if (deref) Steps(t, steps);
  else if (Shallow(t)) steps.push_back(Shallow(t));
  const bool number = !name.empty() && name[0] >= '0' && name[0] <= '9';
  for (T s : steps) {
    if (s->k == TK::Tuple && number) {
      const size_t k = strtoul(string(name).c_str(), nullptr, 10);
      if (k < s->args.size()) {
        if (type) *type = Shallow(s->args[k]);
        return {};
      }
    }
    if (s->k != TK::Adt || !Is(s->def, DeclKind::Struct)) continue;
    const Item f = Part(s->def, name);
    if (!f) continue;
    if (type) *type = PartType(f, s);
    if (type && *type && s->lit) {
      *type = MakeRef(*type, s->lit == 2);
      if (D(f).flags & F_Pin) *type = MakeKnown("core::pin::Pin", {*type});
    }
    return f;
  }
  return {};
}

// A field of a struct or variant.
Item Check::Part(const Item& of, sv name) {
  const Info* in = of.k == Item::Decl && of.d != kNone ? File(of.f) : nullptr;
  if (!in) return {};
  const auto [b, e] = in->Kids(of.d);
  Item off;
  for (auto k = b; k != e; ++k) {
    const Decl& x = in->u->decls[*k];
    if (x.kind != DeclKind::Field || x.flags & F_Const || Plain(in->S(x.name)) != Plain(name)) continue;
    const Item i{Item::Decl, of.f, *k};
    if (On(i) == Tri::Yes) return i;
    if (!off || On(off) == Tri::No) off = i;
  }
  return off;
}

T Check::PartType(const Item& field, T adt) {
  const Decl& x = D(field);
  Subst s;
  std::vector<DeclId> ps;
  TypeChildren(adt->def, ps);
  for (size_t k = 0; k < ps.size() && k < adt->args.size(); k++) s.v.push_back({{Item::Decl, adt->def.f, ps[k]}, adt->args[k]});
  return Shallow(Apply(Lower(field.f, x.type, adt->def), s));
}

// What S { .. } or a pattern S(..) names: the struct or variant, and the type.
Item Check::Shape(TypeId type, T* adt) {
  const Unit& u = *b_->u;
  Found f;
  const Item scope = ScopeItem(u.types[type].span.pos);
  if (adt) *adt = nullptr;
  if (!Resolve(PathOfType(u, type), scope, N_Type, u.types[type].span.pos, f)) return {};
  Item i = f.items.empty() ? Item() : f.items[0];
  if (Is(i, DeclKind::EnumMember)) {
    if (adt) {
      std::vector<T> a;
      std::vector<DeclId> ps;
      const Item owner{Item::Decl, i.f, D(i).parent};
      TypeChildren(owner, ps);
      for (DeclId p : ps) a.push_back(f.sub.Get({Item::Decl, i.f, p}));
      *adt = TypeOfItem(owner, &a);
    }
    return i;
  }
  T t = f.type ? Shallow(f.type) : nullptr;
  if (!t && i) {
    std::vector<T> args = LowerArgs(body_, u.types[type].args, scope, 0);
    std::vector<DeclId> ps;
    for (size_t k = TypeChildren(i, ps); args.size() < k && k < 100;) args.push_back(Fresh());
    t = Shallow(TypeOfItem(i, &args));
  }
  if (adt) *adt = t;
  return t && t->k == TK::Adt ? t->def : i;
}

// The part of a value a pattern binds: through references, which it then has itself.
T Check::PatternPart(ExprId e) {
  const Unit& u = *b_->u;
  const Expr& x = u.exprs[e];
  const Expr& v = u.exprs[x.a];
  const bool plain = std::exchange(plain_, false);
  int refs = 0;
  bool mut = true;
  auto peel = [&](T t) {
    t = Shallow(t);
    for (int n = 0; t && t->k == TK::Ref && n < 8; n++) refs++, mut &= t->lit != 0, t = Shallow(t->a);
    return t;
  };
  auto wrap = [&](T t) { return refs && t && !plain ? MakeRef(t, mut) : t; };
  const string& name = b_->S(x.name);
  if (v.kind == ExprKind::Cast && v.op == kBind) {
    T of = peel(TypeOf(v.a)), adt = nullptr;
    const Item shape = Shape(v.type, &adt);
    if (!shape || !adt) return nullptr;
    if (of && of->k == TK::Var) Unify(of, adt), of = Shallow(of);
    if (of && of->k == TK::Adt && of->def == adt->def) adt = of;
    string n = name;
    if (!n.empty() && n[0] == '-') {
      int count = 0;
      const auto [b, k] = File(shape.f)->Kids(shape.d);
      for (auto i = b; i != k; ++i) count += D({Item::Decl, shape.f, *i}).kind == DeclKind::Field;
      n = std::to_string(count + atoi(n.c_str()));
    }
    const Item f = Part(shape, n);
    return f ? wrap(PartType(f, adt)) : nullptr;
  }
  T t = peel(TypeOf(x.a));
  if (!t) return nullptr;
  if (x.kind == ExprKind::Element) {
    if (t->k == TK::Adt) {
      std::vector<T> s;
      Steps(t, s);
      t = s.empty() ? t : s.back();
    }
    return t->k == TK::Slice || t->k == TK::Array ? wrap(t->a) : nullptr;
  }
  if (t->k != TK::Tuple) return nullptr;
  const int k = atoi(name.c_str()), n = k < 0 ? (int)t->args.size() + k : k;
  return n >= 0 && n < (int)t->args.size() ? wrap(t->args[n]) : nullptr;
}

// ---------------------------------------------------------------- calls
bool Check::MethodOf(ExprId call, Callee& out) {
  if (auto it = callees_.find(call); it != callees_.end()) return out = it->second.second, it->second.first;
  const Unit& u = *b_->u;
  const Expr c = u.exprs[call], m = u.exprs[c.a];
  auto known = [&](T t) {
    t = Shallow(t);
    for (int n = 0; t && t->k == TK::Ref && n < 5; n++) t = Shallow(t->a);
    return t && !(t->k == TK::Var && !t->lit) && !(t->k == TK::Proj && Mentions(t, [](T x) { return x->k == TK::Var; }));
  };
  T r = TypeOf(m.a);
  if (!known(r)) Work();
  if (!known(r) && !settling_) Settle(m.span.pos), r = TypeOf(m.a);
  const Item scope = ScopeItem(m.nameSpan.pos);
  bool ok = known(r) && FindMethod(r, b_->S(m.name), scope, out);
  if (ok) {
    std::vector<DeclId> ps;
    TypeChildren(out.fn, ps);
    std::vector<T> targs;
    if (c.targs.count) targs = LowerArgs(body_, c.targs, scope, 0);
    for (size_t k = 0; k < ps.size(); k++) out.sub.v.push_back({{Item::Decl, out.fn.f, ps[k]}, k < targs.size() && targs[k] ? targs[k] : Fresh()});
  }
  if (!Stop()) callees_[call] = {ok, out};
  return ok;
}

void Check::Args(const Sig& s, const Expr& call, size_t skip) {
  const Unit& u = *b_->u;
  auto lambda = [&](ExprId e) {
    while (e && u.exprs[e].kind == ExprKind::Unary && u.exprs[e].op == Op::None && u.exprs[u.exprs[e].a].kind == ExprKind::Lambda) e = u.exprs[e].a;
    return u.exprs[e].kind == ExprKind::Lambda;
  };
  bool any = false;
  for (uint32_t k = 0; k < call.args.count && k + skip < s.params.size(); k++) {
    const ExprId a = u.lists[call.args.first + k];
    if (lambda(a)) any = true;
    else Coerce(s.params[k + skip], TypeOf(a));
  }
  if (!any) return;
  Work();
  for (uint32_t k = 0; k < call.args.count && k + skip < s.params.size(); k++) {
    const ExprId a = u.lists[call.args.first + k];
    if (!lambda(a)) continue;
    Unify(s.params[k + skip], TypeOf(a));
    Work();
  }
}

T Check::Projection(T of, bool mut) {
  std::vector<T> steps;
  Steps(of, steps);
  for (T s : steps) {
    if (s->k != TK::Adt || s->lit || !Is(s->def, DeclKind::Struct)) continue;
    const Info* in = File(s->def.f);
    const auto [b, e] = in->Kids(s->def.d);
    if (std::none_of(b, e, [&](DeclId k) { return in->u->decls[k].kind == DeclKind::Field && in->u->decls[k].flags & F_Pin; })) continue;
    Ty t = *s;
    t.lit = mut ? 2 : 1;
    return Make(std::move(t));
  }
  return nullptr;
}

T Check::CallType(ExprId e) {
  const Unit& u = *b_->u;
  const Expr x = u.exprs[e];
  if (x.op == kMacro) return MacroType(e);
  const Expr& f = u.exprs[x.a];
  if (f.kind == ExprKind::Member && f.op == Op::None && !(b_->S(f.name)[0] >= '0' && b_->S(f.name)[0] <= '9')) {
    Callee c;
    if (!MethodOf(e, c)) {
      const T r = Shallow(TypeOf(f.a));
      for (uint32_t k = 0; k < x.args.count; k++) Doubt(TypeOf(u.lists[x.args.first + k]));
      Doubt(r);
      if (const sv m = b_->S(f.name); !x.args.count && (m == "project" || m == "project_ref"))
        if (const T p = Projection(r, m == "project")) return p;
      // the methods core makes with macros
      T n = r;
      while (n && n->k == TK::Ref) n = Shallow(n->a);
      if (n && ((n->k == TK::Prim && n->n >= P_i8) || (n->k == TK::Var && n->lit))) {
        const sv m = b_->S(f.name);
        if (m.starts_with("wrapping_") || m.starts_with("saturating_") || OneOf(m, {"pow", "abs", "rotate_left", "rotate_right", "swap_bytes", "to_be", "to_le", "rem_euclid", "div_euclid", "div_ceil",
            "next_multiple_of", "isqrt", "reverse_bits", "next_power_of_two", "midpoint", "sqrt", "powi", "powf", "floor", "ceil", "round", "trunc", "signum", "exp", "ln", "log10", "log2", "sin", "cos", "tan"}))
          return n;
        if (m.starts_with("checked_")) return MakeKnown("core::option::Option", {n});
        if (OneOf(m, {"count_ones", "count_zeros", "leading_zeros", "trailing_zeros", "leading_ones", "trailing_ones", "ilog2", "ilog10"})) return MakePrim(P_u32);
        if (m.starts_with("is_")) return MakePrim(P_bool);
        if (m.starts_with("overflowing_")) {
          Ty t{TK::Tuple};
          t.args = {n, MakePrim(P_bool)};
          return Make(std::move(t));
        }
        if (n->k == TK::Prim && OneOf(m, {"to_le_bytes", "to_be_bytes", "to_ne_bytes"})) {
          Ty t{TK::Array};
          t.a = MakePrim(P_u8), t.s = n->n == P_u8 || n->n == P_i8 ? "1" : n->n == P_u16 || n->n == P_i16 ? "2" : n->n == P_u32 || n->n == P_i32 || n->n == P_f32 ? "4" : n->n == P_u128 || n->n == P_i128 ? "16" : "8";
          return Make(std::move(t));
        }
      }
      return nullptr;
    }
    if (!c.sure) return nullptr;
    Ty t{TK::FnDef};
    t.def = c.fn, t.sub = c.sub;
    const Sig s = SigOf(Make(std::move(t)));
    AddPreds(c.fn, c.sub);
    if (const DeclId p = D(c.fn).parent; p != kNone && Is({Item::Decl, c.fn.f, p}, DeclKind::Interface)) {
      const Item tr{Item::Decl, c.fn.f, p};
      Pred q;
      q.t = c.sub.Get(tr), q.b.trait = tr;
      std::vector<DeclId> ps;
      TypeChildren(tr, ps);
      for (DeclId k : ps) q.b.args.push_back(c.sub.Get({Item::Decl, tr.f, k}));
      if (q.t && !ps.empty() && std::all_of(q.b.args.begin(), q.b.args.end(), [](T a) { return a; })) open_.push_back(std::move(q));
    }
    if (!s.params.empty() && s.self) Coerce(s.params[0], TypeOf(f.a));
    Args(s, x, s.self ? 1 : 0);
    Work();
    return Shallow(s.ret);
  }
  const T callee = Shallow(TypeOf(x.a));
  if (!callee || callee->k == TK::Var) {
    for (uint32_t k = 0; k < x.args.count; k++) Doubt(TypeOf(u.lists[x.args.first + k]));
    return nullptr;
  }
  Sig s = SigOf(callee);
  if (!s.ok) s.ok = FnParts(callee, s.params, s.ret);
  if (!s.ok) return nullptr;
  if (callee->k == TK::FnDef && IsFn(D(callee->def).kind)) {
    AddPreds(callee->def, callee->sub);
    // Trait::f(..): what is known of the type it is for
    if (const DeclId p = D(callee->def).parent; p != kNone && Is({Item::Decl, callee->def.f, p}, DeclKind::Interface)) {
      const Item tr{Item::Decl, callee->def.f, p};
      Pred q;
      q.t = callee->sub.Get(tr), q.b.trait = tr;
      std::vector<DeclId> ps;
      TypeChildren(tr, ps);
      for (DeclId k : ps) q.b.args.push_back(callee->sub.Get({Item::Decl, tr.f, k}));
      if (q.t && !ps.empty()) open_.push_back(std::move(q));
    }
  }
  Args(s, x, 0);
  Work();
  return Shallow(s.ret);
}

T Check::LambdaType(ExprId e) {
  const Unit& u = *b_->u;
  const Expr& x = u.exprs[e];
  Ty t{TK::Closure};
  t.def = {Item::Decl, body_, x.decl};
  const T r = Make(std::move(t));
  const auto [b, z] = b_->Kids(x.decl);
  for (auto k = b; k != z; ++k) {
    const Decl& p = u.decls[*k];
    if (p.kind != DeclKind::Param || locals_.count(*k)) continue;
    T v = p.type ? Lower(body_, p.type, ScopeItem(p.span.pos)) : nullptr;
    locals_[*k] = v ? v : Fresh();
  }
  return r;
}

// Types what a closure is an argument of, which says what its parameters are.
void Check::Expect(ExprId lambda) {
  if (!lambda) return;
  TypeOf(lambda);
  const Unit& u = *b_->u;
  ExprId e = b_->parent[lambda];
  for (int n = 0; e && n < 6; n++, e = b_->parent[e]) {
    const Expr& x = u.exprs[e];
    if (x.kind == ExprKind::Call || x.kind == ExprKind::New) {
      TypeOf(e);
      return;
    }
    if (x.kind != ExprKind::Unary && x.kind != ExprKind::NamedArg && x.kind != ExprKind::Cast) return;
    if (x.kind == ExprKind::Cast) return void(TypeOf(e));
  }
}

T Check::TypeOfNew(ExprId e) {
  const Unit& u = *b_->u;
  const Expr& x = u.exprs[e];
  T adt = nullptr;
  const Item shape = Shape(x.type, &adt);
  for (uint32_t k = 0; k < x.args.count; k++) {
    const Expr& a = u.exprs[u.lists[x.args.first + k]];
    if (a.kind == ExprKind::Spread) {
      Unify(adt, TypeOf(a.a));
      continue;
    }
    if (a.kind != ExprKind::NamedArg) continue;
    const T v = TypeOf(a.a);
    if (const Item f = shape && adt && adt->k == TK::Adt ? Part(shape, b_->S(a.name)) : Item()) Coerce(PartType(f, adt), v);
  }
  return adt;
}

Item Check::FieldNamed(ExprId e) {
  const ExprId n = b_->parent[e];
  const Expr& x = b_->u->exprs[n];
  if (!n || x.kind != ExprKind::New) return {};
  return Part(Shape(x.type, nullptr), b_->S(b_->u->exprs[e].name));
}

// ---------------------------------------------------------------- operators
T Check::Wrapped(T t, const char*) {  // t?
  t = Shallow(t);
  if (!t || t->k != TK::Adt || t->args.empty()) return nullptr;
  const sv n = NameOf(t->def);
  if (n == "Option" || n == "Result" || n == "ControlFlow") return Shallow(t->args[n == "ControlFlow" && t->args.size() > 1 ? 1 : 0]);
  if (n == "Poll") {
    const T in = Wrapped(t->args[0], nullptr);
    return in ? MakeKnown("core::task::Poll", {in}) : nullptr;
  }
  const T r = Assoc(t, Known("core::ops::Try"), "Output");
  return r && r->k != TK::Proj ? r : nullptr;
}

T Check::BinaryType(ExprId e) {
  const Unit& u = *b_->u;
  const Expr x = u.exprs[e];
  if (x.op == Op::Range) {
    const T l = x.a ? TypeOf(x.a) : nullptr, r = x.b ? TypeOf(x.b) : nullptr;
    if (l && r) Unify(l, r);
    const string p = "core::ops::" + b_->S(x.name);
    return MakeKnown(p.c_str(), l || r ? std::vector<T>{l ? l : r} : std::vector<T>{});
  }
  if (x.op == Op::Logical) return TypeOf(x.a), TypeOf(x.b), MakePrim(P_bool);
  auto peel = [&](T t) {
    t = Shallow(t);
    return t && t->k == TK::Ref ? Shallow(t->a) : t;
  };
  T l0 = Shallow(TypeOf(x.a)), r0 = Shallow(TypeOf(x.b));
  T l = peel(l0), r = peel(r0);
  auto number = [](T t) { return t && ((t->k == TK::Prim && t->n >= P_i8) || (t->k == TK::Var && t->lit)); };
  const string& op = b_->S(x.name);
  const bool shift = op == "<<" || op == ">>";
  auto unknown = [&](T a, T b) {  // n == something that is not known: that says nothing
    auto lit = [](T t) { return t && t->k == TK::Var && t->lit; };
    auto open = [](T t) { return !t || (t->k == TK::Var && !t->lit) || t->k == TK::Proj; };
    if (!(lit(a) && open(b)) && !(open(a) && lit(b))) return false;
    Doubt(a), Doubt(b);
    return true;
  };
  if (x.op == Op::Compare) {
    if (l && r && (l->k == TK::Var || r->k == TK::Var) && !unknown(l, r)) Unify(l, r);
    return MakePrim(P_bool);
  }
  if (unknown(l, r)) return shift ? l : nullptr;
  if (number(l) && (number(r) || (r && r->k == TK::Var) || shift)) {
    if (!shift) Unify(l, r);
    return Shallow(l);
  }
  if (l && l->k == TK::Prim && l->n == P_bool) return l;
  static const struct {
    const char *op, *trait;
  } kOps[] = {{"+", "core::ops::Add"}, {"-", "core::ops::Sub"}, {"*", "core::ops::Mul"}, {"/", "core::ops::Div"}, {"%", "core::ops::Rem"}, {"&", "core::ops::BitAnd"},
              {"|", "core::ops::BitOr"}, {"^", "core::ops::BitXor"}, {"<<", "core::ops::Shl"}, {">>", "core::ops::Shr"}};
  if (!l0 || l0->k == TK::Var) return nullptr;
  for (auto& o : kOps)
    if (op == o.op) {
      const T t = Assoc(l0, Known(o.trait), "Output", {r0 ? r0 : Fresh()});
      return t && t->k == TK::Proj && l0->k != TK::Param && l0->k != TK::Proj && !Mentions(t, [](T y) { return y->k == TK::Param; }) ? nullptr : t;
    }
  return nullptr;
}

T Check::IndexType(ExprId e) {
  const Unit& u = *b_->u;
  const Expr x = u.exprs[e];
  const T i = x.args.count ? Shallow(TypeOf(u.lists[x.args.first])) : nullptr;
  std::vector<T> steps;
  Steps(TypeOf(x.a), steps);
  const bool range = i && i->k == TK::Adt && NameOf(i->def).starts_with("Range");
  T element = nullptr;
  for (T s : steps) {
    if (s->k == TK::Slice || s->k == TK::Array) {
      if (range) {
        Ty t{TK::Slice};
        t.a = s->a;
        return Make(std::move(t));
      }
      if (i && i->k == TK::Var && i->lit) Unify(i, MakePrim(P_usize));
      if (i && i->k == TK::Adt) {  // impl Index<StateID> for [T]
        element = s->a;
        break;
      }
      return Shallow(s->a);
    }
    if (s->k == TK::Prim && s->n == P_str) return s;
  }
  for (T s : steps) {
    if (s->k == TK::Ref || s->k == TK::Var) continue;
    const Item tr = Known("core::ops::Index");
    if (i && i->k == TK::Adt && s->k == TK::Array) continue;
    const T o = tr ? Assoc(s, tr, "Output", {i ? i : Fresh()}) : nullptr;
    if (o && (o->k != TK::Proj || s->k == TK::Param)) return o;
  }
  // An index of a type of its own, whose impl is made by a macro: such an id gives an element.
  if (element) {
    const sv n = NameOf(i->def);
    for (sv end : {sv("Id"), sv("ID"), sv("Index"), sv("Idx")})
      if (n.ends_with(end)) return Shallow(element);
  }
  return nullptr;
}

// ok!(x), some!(x) of a crate: what x holds, or return. (macro_rules! ok { ($e:expr) => { match $e { Ok(v) => v, .. return .. } } })
bool Check::Tries(const Expr& name, ExprId at) {
  if (name.kind != ExprKind::Name) return false;
  const Item m = FindMacro(b_->S(name.name), ScopeItem(b_->u->exprs[at].span.pos), name.span.pos);
  return m && m.k == Item::Decl && m.d != kNone && Is(m, DeclKind::Macro) && D(m).flags & F_Tries;
}

T Check::MacroType(ExprId e) {
  const Unit& u = *b_->u;
  const Expr x = u.exprs[e];
  std::vector<T> args;
  for (uint32_t k = 0; k < x.args.count; k++) args.push_back(TypeOf(u.lists[x.args.first + k]));
  const sv n = b_->S(u.exprs[x.a].name);
  auto str = [&] { return MakeRef(MakePrim(P_str), false); };
  if (OneOf(n, {"assert_eq", "assert_ne", "debug_assert_eq", "debug_assert_ne"}) && args.size() > 1) {
    T a = Shallow(args[0]), b = Shallow(args[1]);
    if (a && a->k == TK::Ref) a = Shallow(a->a);
    if (b && b->k == TK::Ref) b = Shallow(b->a);
    auto number = [](T t) { return t && ((t->k == TK::Var && t->lit) || (t->k == TK::Prim && t->n >= P_i8)); };
    if (number(a) && number(b)) Unify(a, b);
    else Doubt(a), Doubt(b);
  }
  if (OneOf(n, {"println", "print", "eprintln", "eprint", "assert", "assert_eq", "assert_ne", "debug_assert", "debug_assert_eq", "debug_assert_ne"})) return Unit0();
  if (n == "format") return MakeKnown("alloc::string::String", {});
  if (OneOf(n, {"panic", "unreachable", "todo", "unimplemented", "compile_error"})) return Never();
  if (args.size() == 1 && Tries(u.exprs[x.a], e)) return Wrapped(args[0], nullptr);
  if (n == "vec") {
    T el = nullptr;
    const Span s = x.span;
    bool repeat = false;
    if (args.size() == 2) {  // vec![x; n]
      const uint32_t a = u.exprs[u.lists[x.args.first]].span.end(), b = u.exprs[u.lists[x.args.first + 1]].span.pos;
      repeat = a < b && b <= s.end() && sv(*b_->text).substr(a, b - a).find(';') != sv::npos;
    }
    for (size_t k = 0; k < (repeat ? 1 : args.size()); k++) {
      if (!el) el = args[k];
      else Coerce(el, args[k]);
    }
    return MakeKnown("alloc::vec::Vec", {el ? el : Fresh()});
  }
  if (OneOf(n, {"matches", "cfg"})) return MakePrim(P_bool);
  if (OneOf(n, {"write", "writeln"})) {
    const T w = args.empty() ? nullptr : Shallow(args[0]);
    std::vector<T> st;
    Steps(w, st);
    for (T s : st)
      if (s->k == TK::Adt && NameOf(s->def) == "Formatter") return MakeKnown("core::result::Result", {Unit0(), MakeKnown("core::fmt::Error", {})});
    Callee c;
    if (w && w->k != TK::Var && FindMethod(w, "write_fmt", ScopeItem(x.span.pos), c) && c.sure) {
      Ty t{TK::FnDef};
      t.def = c.fn, t.sub = c.sub;
      return SigOf(Make(std::move(t))).ret;
    }
    return nullptr;
  }
  if (OneOf(n, {"concat", "stringify", "file", "env", "include_str", "module_path"})) return str();
  if (OneOf(n, {"line", "column"})) return MakePrim(P_u32);
  if (OneOf(n, {"addr_of", "addr_of_mut"}) && args.size() == 1) {
    Ty t{TK::Ptr};
    t.a = args[0], t.lit = n == "addr_of_mut";
    return Make(std::move(t));
  }
  if (n == "dbg" && args.size() == 1) return args[0];
  if (n == "option_env") return MakeKnown("core::option::Option", {str()});
  if (n == "pin" && args.size() == 1) return MakeKnown("core::pin::Pin", {MakeRef(args[0], true)});
  if (n == "format_args") return MakeKnown("core::fmt::Arguments", {});
  if (n == "ready" && args.size() == 1) {
    const T t = Shallow(args[0]);
    return t && t->k == TK::Adt && NameOf(t->def) == "Poll" && !t->args.empty() ? Shallow(t->args[0]) : nullptr;
  }
  if (OneOf(n, {"try", "tri"}) && args.size() == 1) return Wrapped(args[0], nullptr);
  for (T a : args) Doubt(a);
  return nullptr;
}

// ---------------------------------------------------------------- everything else
T Check::Typed(ExprId e) {
  const Unit& u = *b_->u;
  const Expr x = u.exprs[e];
  auto join = [&](T a, T b) {
    a = Shallow(a), b = Shallow(b);
    if (!a || a->k == TK::Never) return b;
    if (b && b->k != TK::Never) Coerce(a, b);
    return a;
  };
  switch (x.kind) {
    case ExprKind::Name: {
      Found f;
      T t = nullptr;
      PathValue(e, f, &t);
      return t;
    }
    case ExprKind::Member: {
      if (x.op == kPath) {
        Found f;
        T t = nullptr;
        PathValue(e, f, &t);
        return t;
      }
      if (x.op == kBind) return PatternPart(e);
      T a = Shallow(TypeOf(x.a)), t = nullptr;
      if ((!a || Open(a)) && !settling_) {
        Work();
        T b = Shallow(a);
        while (b && b->k == TK::Ref) b = Shallow(b->a);
        if (!b || b->k == TK::Var) Settle(x.span.pos), a = Shallow(TypeOf(x.a));
      }
      const string name = b_->S(x.name);
      const size_t dot = name.find('.');  // a.0.1 is one number
      if (dot != string::npos) {
        FieldOf(a, name.substr(0, dot), &t);
        a = t, t = nullptr;
        FieldOf(a, name.substr(dot + 1), &t);
        return t;
      }
      FieldOf(a, name, &t);
      return t;
    }
    case ExprKind::Element: {
      if (x.op == kDeref) {
        T t = Shallow(TypeOf(x.a));
        if (!t || t->k == TK::Var) return nullptr;
        return t->k == TK::Ref || t->k == TK::Ptr ? Shallow(t->a) : Deref(t);
      }
      if (x.op == kBind) return PatternPart(e);
      const T t = Shallow(TypeOf(x.a));
      if (!t || t->k == TK::Var) return nullptr;
      const T i = Assoc(t, Known("core::iter::IntoIterator"), "Item");
      return i;
    }
    case ExprKind::Unary: {
      const Expr& of = u.exprs[x.a];
      const bool part = x.op == kAddr && of.op == kBind && (of.kind == ExprKind::Member || of.kind == ExprKind::Element);  // Some(ref x): one reference, whatever is matched
      T t = Shallow(part ? (plain_ = true, PatternPart(x.a)) : TypeOf(x.a));
      if (x.op == kTry) {
        if (t && t->k == TK::Var && !settling_) Work(), t = Shallow(t);
        return Wrapped(t, nullptr);
      }
      if (x.op == kAddr) {
        const string& n = b_->S(x.name);
        if (n.size() > 1 && n[0] == '*') {
          Ty p{TK::Ptr};
          p.a = t, p.lit = n == "*mut";
          return Make(std::move(p));
        }
        return MakeRef(t, n == "mut");
      }
      if (x.op == Op::Not || x.op == Op::Arith) {
        const Item tr = Known(x.op == Op::Not ? "core::ops::Not" : "core::ops::Neg");
        if (t && t->k == TK::Ref) {  // impl Neg for &T
          const T of = Shallow(t->a);
          if (of && of->k == TK::Adt)
            if (const T o = Assoc(t, tr, "Output"); o && o->k != TK::Proj) return o;
          t = of;
        }
        if (t && (t->k == TK::Adt || t->k == TK::Param)) {
          const T o = Assoc(t, tr, "Output");
          return o && (o->k != TK::Proj || t->k == TK::Param) ? o : nullptr;
        }
      }
      return t;
    }
    case ExprKind::Tuple: {
      if (x.op == kNever) return Never();
      Ty t{TK::Tuple};
      for (uint32_t k = 0; k < x.args.count; k++) t.args.push_back(TypeOf(u.lists[x.args.first + k]));
      return t.args.empty() ? Unit0() : Make(std::move(t));
    }
    case ExprKind::Cond: {
      if (!x.c) return Unit0();
      const T a = TypeOf(x.b);
      return join(a, TypeOf(x.c));
    }
    case ExprKind::Switch: {
      T t = nullptr;
      if (!x.args.count) return x.a ? Unit0() : nullptr;
      for (uint32_t k = 0; k < x.args.count; k++) t = join(t, TypeOf(u.lists[x.args.first + k]));
      return t ? t : Never();
    }
    case ExprKind::Literal: switch (x.lit) {
      case Lit::Bool: return MakePrim(P_bool);
      case Lit::Char: return MakePrim(x.op == kBytes ? P_u8 : P_char);
      case Lit::String: {
        if (x.op == kCStr) return MakeRef(MakeKnown("core::ffi::CStr", {}), false);
        if (x.op == kBytes) {
          Ty t{TK::Array};
          t.a = MakePrim(P_u8), t.s = "_";
          return MakeRef(Make(std::move(t)), false);
        }
        return MakeRef(MakePrim(P_str), false);
      }
      case Lit::Number: {
        const sv n = b_->S(x.name);
        for (uint32_t p = P_i8; p < P_Count; p++)
          if (const size_t l = strlen(kPrims[p]); n.size() > l && n.ends_with(kPrims[p]) && !(n.starts_with("0x") && kPrims[p][0] == 'f')) return MakePrim(p);
        return Fresh(x.op == Op::Arith ? 2 : 1);
      }
      default: return nullptr;
    }
    case ExprKind::Array: {
      T el = nullptr;
      for (uint32_t k = 0; k < x.args.count; k++) el = join(el, TypeOf(u.lists[x.args.first + k]));
      Ty t{TK::Array};
      t.a = el ? el : Fresh(), t.s = "_";
      if (x.b) {
        TypeOf(x.b);
        const Expr& n = u.exprs[x.b];
        if (n.kind == ExprKind::Literal || n.kind == ExprKind::Name) t.s = b_->S(n.name);
      } else if (x.args.count) {
        t.s = strings_.emplace_back(std::to_string(x.args.count));
      }
      return Make(std::move(t));
    }
    case ExprKind::Index: return IndexType(e);
    case ExprKind::Call: return CallType(e);
    case ExprKind::New: return TypeOfNew(e);
    case ExprKind::Lambda: return LambdaType(e);
    case ExprKind::Cast: {
      if (x.op == kBind) return TypeOf(x.a);
      const T t = Lower(body_, x.type, ScopeItem(x.span.pos)), v = TypeOf(x.a);
      if (t && t->flex) Unify(t, v);
      else if (const Expr& of = u.exprs[x.a]; x.op == kLet || of.kind == ExprKind::Literal || of.kind == ExprKind::Lambda || !v || v->k != TK::Var) Coerce(t, v);  // (a cast says nothing of what it is given)
      Work();
      return t;
    }
    case ExprKind::Is: TypeOf(x.a); return MakePrim(P_bool);
    case ExprKind::Await: {
      const T t = Shallow(TypeOf(x.a));
      if (!t || t->k == TK::Var) return nullptr;
      const Item f = Known("core::future::Future");
      T o = Assoc(t, f, "Output");
      if (!o || (o->k == TK::Proj && o->def == f && o->a == t)) {
        const T i = Assoc(t, Known("core::future::IntoFuture"), "Output");
        if (i && i->k != TK::Proj) o = i;
      }
      return o;
    }
    case ExprKind::Binary: return BinaryType(e);
    case ExprKind::Assign: {
      const T a = TypeOf(x.a), b = TypeOf(x.b);
      if (!a) Doubt(b);
      if (!b) Doubt(a);
      if (x.op == Op::None) Coerce(a, b);
      else if (const T l = Shallow(a), r = Shallow(b); l && r && ((l->k == TK::Var && l->lit) || (r->k == TK::Var && r->lit))) Unify(l, r);
      return Unit0();
    }
    case ExprKind::DeclValue: return x.decl == kNone ? nullptr : TypeOfLocal(x.decl);
    case ExprKind::NamedArg: case ExprKind::Spread: return TypeOf(x.a);
    case ExprKind::Other:
      if (x.op == kNever) {
        if (x.a) TypeOf(x.a);
        return Never();
      }
      if (x.op == kAsync) {
        T r = nullptr;
        for (uint32_t k = 0; k < x.args.count; k++) r = join(r, TypeOf(u.lists[x.args.first + k]));
        Ty t{TK::Opaque};
        Bound& b = t.bounds.emplace_back();
        b.trait = Known("core::future::Future"), b.assoc.push_back({"Output", r ? r : Unit0()});
        t.def = {Item::Decl, body_, kNone}, t.n = e;
        return b.trait ? Make(std::move(t)) : nullptr;
      }
      return nullptr;
    default: return nullptr;
  }
}

void Check::Settle(uint32_t pos) {
  if (settling_) return;
  const Unit& u = *b_->u;
  DeclId fn = kNone;
  for (DeclId d = ScopeAt(*b_, pos); d != kNone; d = u.decls[d].parent) {
    const Decl& x = u.decls[d];
    if ((IsFn(x.kind) && x.name) || x.kind == DeclKind::Variable || x.kind == DeclKind::Field) {
      fn = d;
      break;
    }
  }
  if (fn == kNone || !settled_.insert(fn).second) return;
  settling_ = true;
  const Span s = u.decls[fn].span;
  std::vector<std::pair<uint32_t, ExprId>> v;
  auto from = std::lower_bound(u.refs.begin(), u.refs.end(), s.pos, [](const Ref& r, uint32_t p) { return r.span.pos < p; });
  (void)from;
  for (ExprId e = 1; e < u.exprs.size(); e++) {
    const Expr& x = u.exprs[e];
    if (x.span.pos < s.pos || x.span.end() > s.end() || !x.span.len) continue;
    if (x.kind == ExprKind::Call || x.kind == ExprKind::Assign || x.kind == ExprKind::New || x.kind == ExprKind::Cast || x.kind == ExprKind::Binary || x.kind == ExprKind::Cond ||
        x.kind == ExprKind::Switch)
      if (x.op != kBind || x.kind == ExprKind::Binary) v.push_back({x.span.end(), e});
  }
  std::stable_sort(v.begin(), v.end());
  for (auto& [end, e] : v) {
    if (Stop()) break;
    TypeOf(e);
  }
  const Decl& f = u.decls[fn];
  if (f.returns.count && f.type && !(f.flags & F_Async)) {
    const T r = Lower(body_, f.type, {Item::Decl, body_, fn});
    for (uint32_t k = 0; k < f.returns.count; k++) Coerce(r, TypeOf(u.lists[f.returns.first + k]));
  } else if (f.returns.count && f.type) {
    const T r = Lower(body_, f.type, {Item::Decl, body_, fn});
    for (uint32_t k = 0; k < f.returns.count; k++) Coerce(r, TypeOf(u.lists[f.returns.first + k]));
  }
  Work();
  settling_ = false;
  // what was asked too early is asked again
  for (ExprId e = 1; e < types_.size(); e++)
    if (state_[e] == 2 && (!types_[e] || Open(types_[e]))) {
      if (!types_[e]) state_[e] = 0;
    }
  std::erase_if(callees_, [](auto& c) { return !c.second.first; });
}

T Check::Closed(ExprId e) {
  T t = TypeOf(e);
  Work();
  t = Shallow(t);
  if (!t || Vague(t)) {
    Settle(b_->u->exprs[e].span.pos);
    if (!t) t = TypeOf(e);
    Work();
  }
  return Deep(t);
}

}  // namespace lang::rust
