// The resolver: what a variable is at one place (see check.h). Known here: conditions (if, while, ?:, && and ||, switch,
// and what follows an if that leaves) made of truthiness, typeof, instanceof, "in", comparing with a literal, null or
// undefined, a discriminant member (x.kind === "a") and functions that return "x is T". Not looked at: what was assigned
// before, "asserts x is T", conditions kept in a variable. Where that would say more, the wider type stays.
#include "check.h"
#include "keys.h"

namespace lang::ts {

// ---------------------------------------------------------------- places
DeclId Ctx::FnAt(uint32_t f, uint32_t pos) {
  return files[f].body->Around(pos, [](const Decl& d) {
    return d.kind == DeclKind::Function || d.kind == DeclKind::Method || d.kind == DeclKind::Constructor || (d.kind == DeclKind::Property && (d.flags & (F_Getter | F_Setter)));
  });
}

bool Ctx::SameRef(EH a, EH b, int depth) {
  if (!a || !b || a.f != b.f || depth > 20) return false;
  if (a.id == b.id) return true;
  const Expr &x = E(a), &y = E(b);
  if (x.kind != y.kind) return false;
  switch (x.kind) {
    case ExprKind::This: return FnAt(a.f, x.span.pos) == FnAt(b.f, y.span.pos) || ThisAt(a.f, x.span.pos) == ThisAt(b.f, y.span.pos);
    case ExprKind::Name:
      return x.name == y.name && Lookup(a.f, true, U(a).atoms[x.name], x.span.pos, mValue).sym == Lookup(b.f, true, U(b).atoms[y.name], y.span.pos, mValue).sym;
    case ExprKind::Member: return x.name == y.name && SameRef({a.f, x.a}, {b.f, y.a}, depth + 1);
    case ExprKind::Index: {
      if (x.args.count != 1 || y.args.count != 1 || !SameRef({a.f, x.a}, {b.f, y.a}, depth + 1)) return false;
      const EH k{a.f, U(a).lists[x.args.first]}, l{b.f, U(b).lists[y.args.first]};
      return k && l && ((E(k).kind == ExprKind::Literal && E(l).kind == ExprKind::Literal && Text(k, E(k).span) == Text(l, E(l).span)) || SameRef(k, l, depth + 1));
    }
    default: return false;
  }
}

EH Ctx::Root(EH e) {
  for (int i = 0; i < 60 && (E(e).kind == ExprKind::Member || E(e).kind == ExprKind::Index) && E(e).a; i++) e.id = E(e).a;
  return e;
}

// Is the variable, or a part of the path, assigned to in there?
bool Ctx::Written(EH ref, Span in, uint32_t pos) {
  const Body& b = *files[ref.f].body;
  // an assignment further down counts only in a loop, or in another function
  auto before = [&](ExprId w) {
    const Expr& x = b.u->exprs[w];
    const uint32_t o = b.owner[w];
    const bool own = (o & Body::Mask) == Body::Child && b.u->exprs[o & ~Body::Mask].kind == ExprKind::Assign && b.u->exprs[o & ~Body::Mask].span.has(pos);  // x = x.next
    if (x.span.pos < pos && !own) return true;
    for (auto& l : b.Conditions().loops)
      if (l.has(pos) && l.has(x.span.pos) && l.pos >= in.pos && l.end() <= in.end()) return true;
    return FnAt(ref.f, x.span.pos) != FnAt(ref.f, pos);
  };
  for (EH e = ref;; e.id = E(e).a) {
    const Expr& x = E(e);
    if (x.name)
      if (auto it = b.writes.find(x.name); it != b.writes.end())
        for (ExprId w : it->second)
          if (in.has(b.u->exprs[w].span.pos) && SameRef(e, {ref.f, w}) && (pos == kNone || before(w))) return true;
    if ((x.kind != ExprKind::Member && x.kind != ExprKind::Index) || !x.a) return false;
  }
}

// ---------------------------------------------------------------- filters
T Ctx::FilterUnion(T t, const std::function<bool(T)>& keep) {
  t = Eval(t);
  if (t == tBoolean) {
    const bool a = keep(tTrue), b = keep(tFalse);
    return a && b ? t : a ? tTrue : b ? tFalse : tNever;
  }
  const Ty& y = Y(t);
  if (y.k != K::Union) return keep(t) ? t : tNever;
  std::vector<T> v;
  for (T a : std::vector<T>(y.args)) {
    if (a == tBoolean) {
      if (keep(tTrue)) v.push_back(tTrue);
      if (keep(tFalse)) v.push_back(tFalse);
    } else if (keep(a)) {
      v.push_back(a);
    }
  }
  return v.size() == Y(t).args.size() && std::find(v.begin(), v.end(), tTrue) == v.end() ? t : Union(std::move(v));
}

T Ctx::Truthy(T t, bool truth) {
  return FilterUnion(t, [&](T a) {
    const Ty& y = Y(a);
    switch (y.k) {
      case K::Undefined: case K::Null: case K::Void: return !truth;
      case K::StrLit: return strs[y.a].empty() != truth;
      case K::NumLit: return (strs[y.a] == "0" || strs[y.a] == "NaN") != truth;
      case K::BoolLit: return (y.a != 0) == truth;
      case K::Ref: case K::Obj: case K::Fn: case K::FnType: case K::Arr: case K::Tup: case K::NonPrim: case K::Val: case K::Symbol: return truth;
      default: return true;
    }
  });
}

T Ctx::NarrowTypeof(T t, std::string_view what, bool truth) {
  t = Eval(t);
  if (truth && (t == tUnknown || t == tAny)) {
    if (what == "string") return tString;
    if (what == "number") return tNumber;
    if (what == "boolean") return tBoolean;
    if (what == "bigint") return tBigInt;
    if (what == "symbol") return tSymbol;
    if (what == "undefined") return tUndefined;
    if (t == tAny) return t;
    if (what == "object") return Union({tObject, tNull});
    if (what == "function") return GlobalRef(home, "Function");
    return t;
  }
  auto is = [&](T a) -> Tri {
    const Ty& y = Y(a);
    std::string_view k;
    switch (y.k) {
      case K::String: case K::StrLit: case K::Tpl: k = "string"; break;
      case K::Number: case K::NumLit: k = "number"; break;
      case K::Boolean: case K::BoolLit: k = "boolean"; break;
      case K::BigInt: case K::BigLit: k = "bigint"; break;
      case K::Symbol: k = "symbol"; break;
      case K::Undefined: case K::Void: k = "undefined"; break;
      case K::Null: case K::Arr: case K::Tup: k = "object"; break;
      case K::Fn: case K::FnType: k = "function"; break;
      case K::Enum: case K::EnumLit: {
        const T b = EnumBase(a);
        if (Bad(b)) return Tri::Maybe;
        k = b == tString ? "string" : "number";
        break;
      }
      case K::NonPrim: return what == "object" || what == "function" ? Tri::Maybe : Tri::No;
      case K::Ref: case K::Obj: case K::Val: case K::Inter: {
        std::vector<Sig> sg;
        Sigs(a, false, sg);
        if (sg.empty()) Sigs(a, true, sg);
        if (y.k == K::Inter && what != "function" && what != "object") return Tri::Maybe;
        k = sg.empty() && !IsLibNamed(a, "Function") ? "object" : "function";
        if (k == "object" && what == "function") return IsObjectItself(a) ? Tri::Maybe : Tri::No;
        break;
      }
      default: return Tri::Maybe;
    }
    return k == what ? Tri::Yes : Tri::No;
  };
  const T r = FilterUnion(t, [&](T a) { return truth ? is(a) != Tri::No : is(a) != Tri::Yes; });
  if (truth && Y(r).k == K::Param) {
    const T w = NarrowTypeof(tUnknown, what, true);
    return Inter({r, w});
  }
  if (r == tNever && truth && what == "function") {  // an interface that something callable can implement
    return Inter({t, GlobalRef(home, "Function")});
  }
  return r;
}

// x === lit
T Ctx::NarrowEqual(T t, T lit, bool truth) {
  t = Eval(t), lit = Regular(Eval(lit));
  const Ty& l = Y(lit);
  const bool unit = l.k == K::StrLit || l.k == K::NumLit || l.k == K::BoolLit || l.k == K::BigLit || l.k == K::EnumLit || l.k == K::Null || l.k == K::Undefined;
  if (!truth) return unit ? FilterUnion(t, [&](T a) { return Regular(a) != lit; }) : t;
  if (Bad(lit) || lit == tAny) return t;
  if (t == tUnknown || t == tAny) return unit && t == tUnknown ? lit : t;
  const T r = FilterUnion(t, [&](T a) {
    if (Y(a).k == K::Param || Y(a).k == K::Idx || Y(a).k == K::Cond) return true;
    return Assignable(lit, a) != Tri::No || Assignable(a, lit) != Tri::No;
  });
  return r == tNever ? t : r;
}

// x.prop === lit
T Ctx::NarrowMember(T t, std::string_view prop, T lit, bool truth) {
  t = Eval(t), lit = Regular(Eval(lit));
  if (Y(t).k != K::Union || Bad(lit) || lit == tAny) return t;
  const string n(prop);
  const Ty& l = Y(lit);
  const bool unit = l.k == K::StrLit || l.k == K::NumLit || l.k == K::BoolLit || l.k == K::BigLit || l.k == K::EnumLit || l.k == K::Null || l.k == K::Undefined;
  if (!truth && !unit) return t;
  return FilterUnion(t, [&](T a) {
    if (Y(a).k == K::Undefined || Y(a).k == K::Null) return truth ? lit == tUndefined : lit != tUndefined;  // from x?.prop
    std::vector<Prop> p;
    const Tri r = GetProp(a, n, p);
    if (r == Tri::No) return !truth || lit == tUndefined;
    if (r == Tri::Maybe || p.empty()) return true;
    T v = Eval(PropType(a, n));
    if (Bad(v)) return true;
    if (truth) return NarrowableTo(v, lit);
    return Regular(v) != lit;
  });
}

bool Ctx::NarrowableTo(T v, T lit) {
  for (T a : Y(v).k == K::Union ? std::vector<T>(Y(v).args) : std::vector<T>{v})
    if (Assignable(lit, a) != Tri::No || Assignable(a, lit) != Tri::No) return true;
  return false;
}

// To the type c: by instanceof, or a function that says "x is c".
T Ctx::NarrowInstance(T t, T c) {
  t = Eval(t);
  if (Bad(c)) return t;
  if (t == tUnknown || t == tAny || t == tObject || IsObjectItself(t)) return c;
  std::vector<T> v;
  bool some = false;
  const std::vector<T> parts = Y(t).k == K::Union ? Y(t).args : std::vector<T>{t};
  const std::vector<T> to = Y(Eval(c)).k == K::Union ? Y(Eval(c)).args : std::vector<T>{c};
  for (T a : parts) {
    bool here = false;
    for (T x : to) {
      if (Assignable(a, x) == Tri::Yes) {
        v.push_back(a), here = some = true;
        break;
      }
    }
    if (here) continue;
    for (T x : to)
      if (Assignable(x, a) != Tri::No) v.push_back(x), some = true;
  }
  if (some) return Union(std::move(v));
  for (T a : parts) {
    const K k = Y(a).k;
    if (k == K::Ref || k == K::Obj || k == K::Param || k == K::Inter || k == K::This || k == K::Fn || k == K::FnType) v.push_back(Inter({a, c}));
  }
  return v.empty() ? c : Union(std::move(v));
}

// ---------------------------------------------------------------- conditions
T Ctx::NarrowBy(EH ref, T t, EH cond, bool truth, int depth) {
  if (!cond || depth > 24 || Stop() || Deep() || t == tNever) return t;
  const Expr x = E(cond);
  if (SameRef(ref, cond)) return Truthy(t, truth);
  const EH a{cond.f, x.a}, b{cond.f, x.b};
  // x?.a.b being there says that x is
  auto through = [&](EH e) {
    for (int i = 0; i < 30 && e; i++) {
      const Expr& m = E(e);
      if ((m.kind != ExprKind::Member && m.kind != ExprKind::Call && m.kind != ExprKind::Index) || !m.a) return false;
      const EH l{e.f, m.a};
      if (SameRef(ref, l)) return After(l).starts_with("?.");
      e = l;
    }
    return false;
  };
  switch (x.kind) {
    case ExprKind::Unary: return x.op == Op::Not ? NarrowBy(ref, t, a, !truth, depth + 1) : t;
    case ExprKind::Assign: {
      const std::string_view op = OpText(cond);
      return op == "=" && SameRef(ref, a) ? Truthy(t, truth) : t;
    }
    case ExprKind::Member: case ExprKind::Index:
      if (truth && through(cond)) t = NonNull(t);
      if (x.kind == ExprKind::Member && SameRef(ref, a) && Y(Eval(t)).k == K::Union) {  // x.ok ? .. : ..
        const string n(U(cond).atoms[x.name]);
        return FilterUnion(t, [&](T m) {
          if (Y(m).k == K::Undefined || Y(m).k == K::Null) return !truth;
          std::vector<Prop> p;
          const Tri has = GetProp(m, n, p);
          if (has == Tri::No && IsLiteralObject(m)) return !truth;
          if (has != Tri::Yes) return true;
          const T v = PropType(m, n);
          return Bad(v) || Truthy(v, truth) != tNever;
        });
      }
      return t;
    case ExprKind::Binary: {
      const std::string_view op = OpText(cond);
      if (x.op == Op::Logical) {
        const bool both = op.starts_with("&&");
        if (truth == both) return NarrowBy(ref, NarrowBy(ref, t, a, truth, depth + 1), b, truth, depth + 1);
        const T l = NarrowBy(ref, t, a, truth, depth + 1);
        return Union({l, NarrowBy(ref, NarrowBy(ref, t, a, !truth, depth + 1), b, truth, depth + 1)});
      }
      if (x.op == Op::Comma) return NarrowBy(ref, t, b, truth, depth + 1);
      if (x.op != Op::Compare) return t;
      if (op.starts_with("in")) {  // "a" in x
        if (!SameRef(ref, b) || E(a).kind != ExprKind::Literal) return t;
        const T k = TypeOfExpr(a);
        if (Y(k).k != K::StrLit) return t;
        const string n = strs[Y(k).a];
        return FilterUnion(t, [&](T m) {
          std::vector<Prop> p;
          const Tri r = GetProp(m, n, p);
          const bool opt = !p.empty() && (p[0].optional || (p[0].sym && (D(First(p[0].sym)).flags & F_Optional)));
          return truth ? r != Tri::No : r != Tri::Yes || opt;
        });
      }
      const bool strict = op.size() >= 3 && op.substr(1, 2) == "==";
      if (op.size() < 2 || op[1] != '=' || (op[0] != '=' && op[0] != '!')) return t;
      const bool eq = (op[0] == '=') == truth;
      for (int side = 0; side < 2; side++) {
        const EH l = side ? b : a, r = side ? a : b;
        if (!l || !r) return t;
        const Expr& m = E(l);
        if (m.kind == ExprKind::Unary && m.a && Text(l, m.span).starts_with("typeof")) {
          const T k = TypeOfExpr(r);
          if (Y(k).k != K::StrLit) continue;
          const EH of{l.f, m.a};
          if (SameRef(ref, of)) return NarrowTypeof(t, strs[Y(k).a], eq);
          if (eq && strs[Y(k).a] != "undefined" && through(of)) return NonNull(t);
          // typeof x.a === "string"
          if (E(of).kind == ExprKind::Member && SameRef(ref, {of.f, E(of).a}) && Y(Eval(t)).k == K::Union) {
            const string n(U(of).atoms[E(of).name]);
            return FilterUnion(t, [&](T q) {
              const T v = PropType(q, n);
              return Bad(v) || NarrowTypeof(v, strs[Y(k).a], eq) != tNever;
            });
          }
          return t;
        }
        const bool self = SameRef(ref, l), member = !self && m.kind == ExprKind::Member && SameRef(ref, {l.f, m.a}), chain = !self && through(l);
        if (!self && !member && !chain) continue;
        const T k = TypeOfExpr(r);
        const bool null = k == tNull || k == tUndefined;
        if (self) {
          if (null && !strict) return FilterUnion(t, [&](T q) { return (Y(q).k == K::Null || Y(q).k == K::Undefined) == eq || Y(q).k == K::Unknown || Y(q).k == K::Any || (eq && Y(q).k == K::Param); });
          return NarrowEqual(t, k, eq);
        }
        if (chain && !Bad(k) && k != tAny && (null ? !eq && (k == tUndefined || !strict) : eq && !HasNull(k))) t = NonNull(t);
        if (!member) return t;
        if (null && !strict) {
          if (Y(Eval(t)).k != K::Union) return t;
          const string n(U(l).atoms[m.name]);
          return FilterUnion(t, [&](T q) {
            const T v = PropType(q, n);
            if (Bad(v)) return true;
            const bool all = NonNull(v) == tNever;
            return eq ? HasNull(v) || v == tAny : !all;
          });
        }
        return NarrowMember(t, U(l).atoms[m.name], k, eq);
      }
      return t;
    }
    case ExprKind::Is: {  // instanceof
      if (!SameRef(ref, a)) return truth && through(a) ? NonNull(t) : t;
      T c = tErr;
      if (x.b) {
        const T ct = TypeOfExpr(b);
        const T p = Eval(PropType(ct, "prototype"));
        if (!Bad(p) && p != tAny) {
          c = p;
        } else {
          std::vector<Sig> sg;
          Sigs(ct, true, sg);
          std::vector<T> v;
          for (auto& s : sg) {
            Env e = 0;
            for (DH d : SigTypeParams(s)) e = Bind(e, d, tAny);
            v.push_back(Subst(RetType(s), e));
          }
          if (!v.empty()) c = Union(std::move(v));
        }
        if (Y(c).k == K::Ref) {
          std::vector<T> args(Y(c).args.size(), tAny);
          c = Ref(Y(c).a, std::move(args));
        }
      }
      if (Bad(c)) return truth && (t == tUnknown || Y(Eval(t)).k == K::Union) ? tErr : t;
      if (truth) return NarrowInstance(t, c);
      return FilterUnion(t, [&](T q) { return Assignable(q, c) != Tri::Yes; });
    }
    case ExprKind::Call: {
      if (!x.a) return t;
      if (truth && through(cond)) t = NonNull(t);
      int at = -1;
      for (uint32_t i = 0; i < x.args.count; i++)
        if (SameRef(ref, {cond.f, U(cond).lists[x.args.first + i]})) at = (int)i;
      const bool self = E(a).kind == ExprKind::Member && SameRef(ref, {a.f, E(a).a});
      if (at < 0 && !self) return t;
      if (at == 0 && E(a).kind == ExprKind::Name && U(cond).atoms[E(a).name] == "Boolean" && x.args.count == 1) return Truthy(t, truth);
      const Call c = Resolve(cond);
      if (c.sigs.size() != 1) return t;
      const Sig& s = c.sigs[0];
      const NH n = RetNode(s);
      T to = tErr;
      if (n && N(n).kind == TypeKind::Predicate && N(n).a && N(n).span.pos == N(n).nameSpan.pos) {
        const std::string_view who = U(n).atoms[N(n).name];
        if (who == "this") {
          if (!self) return t;
        } else {
          const auto ps = Params(s);
          if (at < 0 || at >= (int)ps.size() || ps[at].name != who) return t;
        }
        to = TypeOfNode(Sub(n, N(n).a), s.inferred ? BindAll(s.env, envs[s.inferred]) : s.env);
      } else if (!n && at == 0 && s.d && !(D(s.d).flags & F_NoBody)) {
        to = PredicateOf(s.d);
        if (!Bad(to) && s.inferred) to = Subst(to, s.inferred);
      }
      if (Bad(to)) return t;
      if (truth) return NarrowInstance(t, to);
      return FilterUnion(t, [&](T q) { return q == tAny || Assignable(q, to) != Tri::Yes; });
    }
    default: return t;
  }
}

// ---------------------------------------------------------------- what holds where e stands
T Ctx::TypeOfRef(EH e, S sym, T declared) {
  if (Bad(declared) || Stop() || Deep()) return declared;
  const T t0 = Eval(declared);
  const Ty& y = Y(t0);
  // what no condition can say more about
  switch (y.k) {
    case K::Union: case K::Unknown: case K::Any: case K::Boolean: case K::Param: case K::NonPrim: case K::Ref: case K::Obj: case K::Inter: case K::This: case K::Idx: case K::Enum: break;
    default: return declared;
  }
  const EH root = Root(e);
  if (E(root).kind != ExprKind::Name && E(root).kind != ExprKind::This) return declared;
  if (!E(e).span.len) return declared;  // not written
  // is it assigned to here?
  const uint32_t own = OwnerOf(e);
  if ((own & Body::Mask) == Body::Child)
    if (const Expr& p = E({e.f, own & ~Body::Mask}); p.kind == ExprKind::Assign && p.a == e.id && OpText({e.f, own & ~Body::Mask}) == "=") return declared;
  if (sym && !syms[sym].d.empty() && E(e).kind == ExprKind::Name) {
    const DeclKind k = D(First(sym)).kind;
    if (k != DeclKind::Local && k != DeclKind::Param && k != DeclKind::Variable) return declared;
  }
  if (!narrowing_.insert(e.key()).second) return declared;
  const Body& body = *files[e.f].body;
  const uint32_t pos = E(e).span.pos;
  struct Fact {
    Span span;
    EH cond;
    bool truth;
    int kind;  // 0 condition, 1 case
  };
  std::vector<Fact> facts;
  // inside of the expression
  int alike = 0;
  for (EH c = e;;) {
    const Span was = E(c).span;
    const uint32_t o = OwnerOf(c), id = o & ~Body::Mask;
    if ((o & Body::Mask) == Body::Child) {
      const Expr& p = E({e.f, id});
      if (p.kind == ExprKind::Binary && p.op == Op::Logical && p.b == c.id && E({e.f, p.a}).span.pos < E(c).span.pos)
        facts.push_back({E(c).span, {e.f, p.a}, OpText({e.f, id}).starts_with("&&"), 0});
      if (p.kind == ExprKind::Cond && c.id != p.a) facts.push_back({E(c).span, {e.f, p.a}, c.id == p.b, 0});
      c.id = id;
    } else if ((o & Body::Mask) == Body::Return && body.ExprOf(id) && body.ExprOf(id) != c.id) {
      c.id = body.ExprOf(id);
    } else if ((o & Body::Mask) == Body::Init && body.u->decls[id].kind == DeclKind::Property && body.u->decls[id].parent != kNone && body.ExprOf(body.u->decls[id].parent)) {
      c.id = body.ExprOf(body.u->decls[id].parent);
    } else {
      // out of a function in an expression
      const DeclId fn = FnAt(e.f, E(c).span.pos);
      if (fn == kNone || !body.ExprOf(fn) || body.ExprOf(fn) == c.id || !E({e.f, body.ExprOf(fn)}).span.has(E(c).span.pos)) break;
      c.id = body.ExprOf(fn);
    }
    // in broken code the owners can lead round in a circle
    const Span now = E(c).span;
    if (now.pos > was.pos || now.end() < was.end() || (now.len == was.len && ++alike > 30)) break;
    if (facts.size() > 60) break;
  }
  const Flow& flow = body.Conditions();
  for (auto& g : flow.guards) {
    if (g.yes.has(pos)) facts.push_back({g.yes, {e.f, g.cond}, true, 0});
    else if (g.no.has(pos)) facts.push_back({g.no, {e.f, g.cond}, false, 0});
  }
  for (auto& c : flow.cases)
    if (c.span.has(pos)) facts.push_back({c.span, {e.f, c.on}, true, 1});
  if (facts.empty()) return narrowing_.erase(e.key()), declared;
  std::stable_sort(facts.begin(), facts.end(), [](const Fact& a, const Fact& b) { return a.span.len > b.span.len; });
  // across the border of a function only for what never changes
  const DeclId here = FnAt(e.f, pos);
  int fixed = -1;
  auto constant = [&] {
    if (fixed >= 0) return fixed != 0;
    bool ok = true;
    for (EH p = e; ok && p.id != root.id; p.id = E(p).a) {
      if (E(p).kind != ExprKind::Member || !E(p).a) return fixed = 0, false;
      std::vector<Prop> ps;
      ok = GetProp(NonNull(TypeOfExpr({p.f, E(p).a})), U(p).atoms[E(p).name], ps) == Tri::Yes && !ps.empty() && ps[0].sym && (D(First(ps[0].sym)).flags & F_Readonly);
    }
    if (ok && E(root).kind == ExprKind::Name) {
      const S s = Lookup(e.f, true, body.u->atoms[E(root).name], E(root).span.pos, mValue).sym;
      ok = s && !syms[s].d.empty() && ((D(First(s)).flags & F_Readonly) || !Written(root, {0, (uint32_t)body.text->size()}));
    }
    return fixed = ok, ok;
  };
  T t = t0;
  std::unordered_set<uint32_t> switches;
  for (size_t i = 0; i < facts.size() && !Stop(); i++) {
    const Fact& f = facts[i];
    if (!f.cond || E(f.cond).span.has(pos)) continue;
    // most conditions are about something else
    if (f.kind == 0 && !Mentioned(root, f.cond)) continue;
    const DeclId there = FnAt(e.f, E(f.cond).span.pos);
    if (there != here && !constant()) continue;
    if (Written(e, f.span, pos)) continue;
    if (f.kind == 0) {
      t = NarrowBy(e, t, f.cond, f.truth, 0);
      continue;
    }
    if (!switches.insert(f.cond.id).second) continue;
    t = NarrowSwitch(e, t, f.cond, pos);
  }
  narrowing_.erase(e.key());
  return t == t0 ? declared : t;
}

// switch (on) { case a: case b: <here> }
T Ctx::NarrowSwitch(EH ref, T t, EH on, uint32_t pos) {
  const Flow& flow = files[ref.f].body->Conditions();
  const Expr& x = E(on);
  const bool self = SameRef(ref, on), member = !self && x.kind == ExprKind::Member && SameRef(ref, {on.f, x.a});
  const bool what = !self && !member && x.kind == ExprKind::Unary && x.a && Text(on, x.span).starts_with("typeof") && SameRef(ref, {on.f, x.a});
  const bool always = E(on).kind == ExprKind::Literal && Text(on, {x.span.pos, 4}) == "true";
  if (!self && !member && !what && !always) return t;
  std::vector<T> in;
  bool def = false;
  for (auto& c : flow.cases) {
    if (c.on != on.id || !c.span.has(pos)) continue;
    if (!c.value) {
      def = true;
      continue;
    }
    const EH v{on.f, c.value};
    if (always) {
      in.push_back(NarrowBy(ref, t, v, true, 1));
      continue;
    }
    const T k = TypeOfExpr(v);
    if (Bad(k)) return t;
    in.push_back(self ? NarrowEqual(t, k, true) : member ? NarrowMember(t, U(on).atoms[x.name], k, true) : Y(k).k == K::StrLit ? NarrowTypeof(t, strs[Y(k).a], true) : t);
  }
  if (def) {
    T rest = t;
    for (auto& c : flow.cases) {
      if (c.on != on.id || !c.value) continue;
      const EH v{on.f, c.value};
      if (always) {
        rest = NarrowBy(ref, rest, v, false, 1);
        continue;
      }
      const T k = TypeOfExpr(v);
      if (Bad(k)) continue;
      rest = self ? NarrowEqual(rest, k, false) : member ? NarrowMember(rest, U(on).atoms[x.name], k, false) : Y(k).k == K::StrLit ? NarrowTypeof(rest, strs[Y(k).a], false) : rest;
    }
    in.push_back(rest);
  }
  return in.empty() ? t : Union(std::move(in));
}

// Is the variable's name anywhere in the condition?
bool Ctx::Mentioned(EH root, EH cond) {
  const Expr& r = E(root);
  const std::string_view n = r.kind == ExprKind::This ? std::string_view("this") : std::string_view(U(root).atoms[r.name]);
  return Text(cond, E(cond).span).find(n) != std::string_view::npos;
}

// function (x) { return typeof x === "string" }: TypeScript takes it for "x is string".
T Ctx::PredicateOf(DH fn) {
  const DH b = ToBody(fn);
  if (!b || Stop() || Deep()) return tErr;
  const Decl& x = D(b);
  if (x.type || x.returns.count != 1 || (x.flags & (F_Async | F_Generator))) return tErr;
  const Body& body = *files[b.f].body;
  const EH ret{b.f, body.u->lists[x.returns.first]};
  if (!ret) return tErr;
  const ExprKind rk = E(ret).kind;
  if (rk != ExprKind::Binary && rk != ExprKind::Is && rk != ExprKind::Unary && rk != ExprKind::Call) return tErr;
  DeclId p = kNone;
  for (DeclId k : body.Kids(b.id & ~kBody))
    if (body.u->decls[k].kind == DeclKind::Param && !(body.u->decls[k].flags & F_Implicit)) {
      if (p == kNone) p = k;
    }
  if (p == kNone || !body.u->decls[p].name) return tErr;
  if (!busyPred_.insert(b.key()).second) return tErr;
  T r = tErr;
  const DH ph = FromBody(b.f, p);
  const S s = SymOf(ph);
  const Span in = E(ret).span;
  EH ref;
  for (ExprId e = ret.id; e-- > 1 && !ref;) {
    const Expr& q = body.u->exprs[e];
    if (q.span.end() < in.pos) break;
    if (q.kind == ExprKind::Name && in.has(q.span.pos) && q.name == body.u->decls[p].name && Lookup(b.f, true, body.u->atoms[q.name], q.span.pos, mValue).sym == s) ref = {b.f, e};
  }
  if (ref && TypeOfExpr(ret) == tBoolean && !Written(ref, x.span)) {
    const T t = Eval(TypeOfDecl(ph));
    if (!Bad(t) && t != tAny) {
      const T y = NarrowBy(ref, t, ret, true, 0);
      if (y != t && !Bad(y) && y != tNever && NarrowBy(ref, y, ret, false, 0) == tNever) r = y;
    }
  }
  busyPred_.erase(b.key());
  return r;
}

}  // namespace lang::ts
