// Python resolver: values: names, members, calls.
#include "ctx.h"

namespace lang::py {

// ---------------------------------------------------------------- declarations
void Ctx::Writes(DH d, std::vector<EH>& out) {
  const DH b = ToBody(d);
  if (!b) return;
  const Body& body = *files[b.f].body;
  const Decl& x = D(b);
  for (auto& [_, w] : body.Writes(x.name)) {
    if (out.size() >= 24) break;
    const Expr& t = body.u->exprs[w.target];
    if (t.kind == ExprKind::Member) {
      if (x.kind != DeclKind::Field) continue;
      // self.x: of this class?
      const DeclId fn = FnAt(b.f, w.pos);
      DeclId c = fn;
      while (c != kNone && body.u->decls[c].kind != DeclKind::Class) c = body.u->decls[c].parent;
      if (c != (b.id & ~kBody) && c != x.parent) continue;
    } else {
      const DeclId in = body.ScopeAt(w.pos);
      if (in != x.parent) {
        const uint64_t k = (uint64_t)in << 32 | x.name;
        auto it = std::lower_bound(body.outer.begin(), body.outer.end(), std::pair<uint64_t, bool>(k, false));
        if (it == body.outer.end() || it->first != k) continue;
        if (it->second != (x.parent == kNone)) continue;
      }
      if (x.kind == DeclKind::Local && !x.visible.has(w.pos)) continue;
    }
    out.push_back({b.f, w.value});
  }
}

T Ctx::DeclType(DH d) {
  if (!d) return tUnk;
  return Once(decls_, d.key(), [&] { return DeclType0(d); });
}

T Ctx::DeclType0(DH d) {
  const Decl x = D(d);
  switch (x.kind) {
    case DeclKind::Class: return Cls(d);
    case DeclKind::Function: case DeclKind::Method: {
      const DH p = Parent(d);
      std::vector<T> over;
      if (x.name)
        for (DeclId k : I(d).Named(x.parent, x.name)) {
          const Decl& q = U(d).decls[k];
          if ((q.flags & F_Partial) && !(q.flags & F_Internal)) over.push_back(New({K::Func, d.f, k | (d.id & kBody)}));
        }
      if (over.size() > 1) return New({K::Over, 0, 0, 0, std::move(over)});
      const T f = New({K::Func, d.f, d.id});
      return x.flags & F_Record ? Decorated(d, f) : f;
    }
    case DeclKind::Property: return Builtin("property");
    case DeclKind::Param: return ParamType(d);
    case DeclKind::Variable: case DeclKind::Field: case DeclKind::Local: break;
    default: return tUnk;
  }
  const DH outer = Parent(d);
  const bool cls = outer && D(outer).kind == DeclKind::Class;
  if (cls && !(x.flags & F_Implicit) && Class(outer).isEnum && (!x.type || !files[d.f].stub->pyi)) {
    const std::string_view n = Name(d);
    if (!n.starts_with("_")) return Inst(outer);
  }
  if (cls && files[d.f].stub->pyi && Class(outer).isEnum && !(x.flags & F_Implicit) && !Name(d).starts_with("_") && x.type && files[d.f].special != File::Enum) {
    // in stubs: RED: int
    const T t = Annotation(TypeOf(d));
    if (IsBuiltin(t, "int") || IsBuiltin(t, "str")) return Inst(outer);
  }
  if (x.type) {
    std::vector<Ent> e;
    const Type& t = N(TypeOf(d));
    if (t.kind == TypeKind::Name || t.kind == TypeKind::Qualified) TypeEnts(TypeOf(d), e);
    const Sp s = e.empty() ? Sp::None : SpecialOf(e[0], nullptr);
    if ((s == Sp::Final || s == Sp::ClassVar) && !t.args.count) {
    } else if (s == Sp::TypeAlias) {
      const T a = EntType({d}, {}, false);
      const Ty y = Y(a);
      return y.k == K::Inst ? New({K::Cls, y.a, y.b, 0, y.args}) : tUnk;
    } else {
      return Annotation(TypeOf(d));
    }
  }
  const DH b = ToBody(d);
  if (!b) return tUnk;
  std::vector<EH> v;
  if (D(b).init) v.push_back({b.f, D(b).init});
  const bool first = !v.empty();
  Writes(d, v);
  std::vector<T> parts;
  if (!first) parts.push_back(tUnk);
  bool list = false;
  for (EH e : v) {
    if (!e) {
      parts.push_back(tUnk);
      continue;
    }
    const Expr& q = E(e);
    if (q.kind == ExprKind::Call && q.a && !cls && x.kind == DeclKind::Variable) {  // T = TypeVar(..), P = namedtuple(..)
      const T t = FromValue(d, e);
      if (Y(t).k == K::Inst && ClassOf(t) == d) return Cls(d);
      if (Y(t).k == K::TVar) return tUnk;
    }
    if (q.span.empty() && q.kind == ExprKind::Array) list = true;
    parts.push_back(TypeOfExpr(e));
  }
  // x = None, x = [] say little next to what comes later
  std::vector<T> good;
  for (T t : parts)
    if (!Bad(t)) good.push_back(t);
  T r = Union(parts);
  if (x.kind != DeclKind::Local && !(cls && Class(outer).isEnum)) r = Widen(r);
  return r;
}

T Ctx::EntValue(const Ent& e) {
  if (e.mod) return New({K::Mod, e.mod});
  if (!e.d) return tUnk;
  return DeclType(e.d);
}

T Ctx::AsTuple(T t) {
  if (Y(t).k != K::Inst || Y(t).a == builtins_) return 0;
  const Env env = ClassEnv(t);
  for (T m : std::vector<T>(Class(ClassOf(t)).mro)) {
    if (Y(m).k != K::Inst) return 0;
    const DH d = ClassOf(m);
    const ClassInfo& c = Class(d);
    if (c.items) return Subst(Subst(c.items, ClassEnv(m)), env);
    if (!c.named) continue;
    std::vector<T> v;
    for (size_t i = 0; i < c.fields.size(); i++) v.push_back(FieldType(c, c.fields[i]));
    if (v.empty())
      for (DeclId k : I(d).Kids(d.id & ~kBody))
        if (const DH f{d.f, k | (d.id & kBody)}; IsVar(f) && D(f).type) v.push_back(Subst(DeclType(f), env));
    return v.empty() ? 0 : New({K::Tup, 0, 0, 0, std::move(v)});
  }
  return 0;
}

T Ctx::FieldType(const ClassInfo& c, const ClassInfo::Field& f) { return f.type ? TypeExpr(f.type) : tUnk; }

T Ctx::ParamType(DH p) {
  const Decl x = D(p);
  const DH fn = Parent(p);
  T t = tUnk;
  if (x.type) {
    t = Annotation(TypeOf(p));
    if (x.flags & F_Rest) return x.flags & F_Ref ? Builtin("dict", {Builtin("str"), t}) : Builtin("tuple", {t});
    return t;
  }
  if (x.flags & F_Rest) return x.flags & F_Ref ? Builtin("dict", {Builtin("str"), tUnk}) : Builtin("tuple");
  if (x.lambda) return LambdaParam(p);
  const DH cls = fn ? OuterClass(fn) : DH();
  const uint32_t ff = D(fn).flags;
  if (cls && x.paramIndex == 0 && !(ff & F_Static && !(ff & F_Ref))) {
    const std::string_view n = Name(fn);
    const T self = Generic(cls);
    const bool meta = [&] {
      const T type = Builtin("type");
      return Y(type).k == K::Inst && Base(Inst(cls), ClassOf(type));
    }();
    if ((ff & F_Ref) || n == "__new__" || n == "__init_subclass__" || n == "__class_getitem__") return New({K::Cls, cls.f, cls.id, 0, Y(self).args});
    (void)meta;
    return self;
  }
  const std::string_view name = Name(p);
  if (cls) {  // the method it overrides may say
    const auto mro = Class(cls).mro;
    for (size_t i = 1; i < mro.size() && !Stop(); i++) {
      if (Y(mro[i]).k != K::Inst) continue;
      std::vector<Ent> e;
      if (!Own(ClassOf(mro[i]), Name(fn), e, false)) continue;
      for (const Ent& m : e) {
        if (!m.d || !IsFn(m.d) || (D(m.d).flags & F_Partial)) continue;
        for (const Param& q : Params(m.d))
          if (q.name == name && D(q.d).type && !(D(q.d).flags & F_Rest)) return Subst(Annotation(TypeOf(q.d)), ClassEnv(mro[i]), Generic(cls));
      }
      break;
    }
  }
  if (x.flags & F_Optional)
    if (const DH b = ToBody(p); b && D(b).init) {
      const T v = Widen(TypeOfExpr({b.f, D(b).init}));
      if (v != tNone && !Bad(v)) return Union({v, tUnk});
    }
  return tUnk;
}

T Ctx::LambdaParam(DH p) {
  const Decl x = D(p);
  if (!(p.id & kBody)) return tUnk;
  const Body& b = *files[p.f].body;
  ExprId at = x.lambda;
  // the call it is an argument of
  uint32_t o = b.owner[at];
  string name;
  if ((o & Body::Mask) == Body::Child && b.u->exprs[o & ~Body::Mask].kind == ExprKind::NamedArg) at = o & ~Body::Mask, name = b.u->atoms[b.u->exprs[at].name], o = b.owner[at];
  if ((o & Body::Mask) != Body::Child) return tUnk;
  const EH call{p.f, o & ~Body::Mask};
  const Expr& c = E(call);
  if (c.kind != ExprKind::Call || c.a == at) return tUnk;
  const uint64_t key = call.key();
  if (!narrowing_.insert(key).second) return tUnk;
  T r = tUnk;
  std::vector<Argu> args = Args(call);
  int index = -1;
  for (size_t i = 0; i < args.size(); i++)
    if (args[i].e.id == x.lambda) index = (int)i;
  const T callee = TypeOfExpr(Sub(call, c.a));
  Env env;
  const Chosen ch = CallWith(callee, args, x.lambda, &env);
  for (T f : ch.fns) {
    const Ty y = Y(f);
    if (y.k != K::Func || index < 0) continue;
    const auto ps = Params({y.a, y.b});
    std::vector<int> to;
    if (!Match(ps, args, y.c, to) || to[index] < 0) continue;
    const T want = Subst(Annotation(TypeOf(ps[to[index]].d)), env, y.args.empty() ? 0 : y.args[0], true);
    Each(want, [&](T w) {
      const Ty q = Y(w);
      if (q.k == K::Call && !q.b && x.paramIndex + 1u < q.args.size() && r == tUnk) r = q.args[x.paramIndex];
    });
    if (r != tUnk) break;
  }
  narrowing_.erase(key);
  return r;
}

std::vector<Param> Ctx::Params(DH fn) {
  std::vector<Param> v;
  const auto u = I(fn).u;
  bool only = false;
  for (DeclId k : I(fn).Kids(fn.id & ~kBody)) {
    const Decl& x = u->decls[k];
    if (x.kind != DeclKind::Param) continue;
    Param p;
    p.d = {fn.f, k | (fn.id & kBody)};
    p.name = u->atoms[x.name];
    p.optional = x.flags & F_Optional;
    p.args = (x.flags & F_Rest) && !(x.flags & F_Ref), p.kwargs = (x.flags & F_Rest) && (x.flags & F_Ref);
    p.keywordOnly = only && !p.kwargs;
    if (p.args) only = true;
    v.push_back(std::move(p));
  }
  // f(a, *, b): the bare star is no parameter. The text tells
  if (v.size() && !only) {
    if (const Body* b = BodyOf(fn.f)) {
      const string& s = *b->text;
      for (size_t i = 0; i < v.size(); i++) {
        uint32_t at = D(v[i].d).span.pos;
        const uint32_t from = i ? D(v[i - 1].d).span.end() : D(fn).nameSpan.end();
        bool star = false, slash = false;
        for (uint32_t q = from; q < at && q < s.size(); q++) {
          if (s[q] == '#')
            while (q < at && s[q] != '\n') q++;
          star = star || s[q] == '*', slash = slash || s[q] == '/';
        }
        if (slash)
          for (size_t k = 0; k < i; k++) v[k].positionalOnly = true;
        if (star && !v[i].kwargs) {
          for (size_t k = i; k < v.size(); k++) v[k].keywordOnly = !v[k].kwargs;
          break;
        }
      }
    }
  }
  return v;
}

EH Ctx::Decorator(DH fn, uint32_t i) {
  const DH b = ToBody(fn);
  if (!b) return {};
  const auto a = files[b.f].body->Attributes(b.id & ~kBody);
  if (i >= a.size()) return {};
  return {b.f, files[b.f].body->u->exprs[a[i].second].a};
}

T Ctx::Decorated(DH fn, T f) {
  std::vector<EH> ds;
  for (uint32_t i = 0; i < 12; i++) {
    const EH e = Decorator(fn, i);
    if (!e) break;
    ds.push_back(e);
  }
  for (size_t i = ds.size(); i-- > 0;) {
    const EH e = ds[i];
    const EH callee = E(e).kind == ExprKind::Call && E(e).a ? Sub(e, E(e).a) : e;
    const std::string_view text = Text(callee);
    const auto is = [&](std::string_view w) { return text == w || (text.size() > w.size() && text.ends_with(w) && text[text.size() - w.size() - 1] == '.'); };
    if (is("staticmethod") || is("classmethod") || is("abstractmethod") || is("override") || is("final") || is("wraps") || is("lru_cache") || is("cache") || is("overload") || is("property") ||
        is("cached_property"))
      continue;
    const bool sync = is("contextmanager");
    if (sync || is("asynccontextmanager")) {
      T item = tUnk;
      Each(Y(f).k == K::Func ? Returns({Y(f).a, Y(f).b}) : tUnk, [&](T t) { item = Element(t, !sync); });
      std::vector<Ent> v;
      const uint32_t m = Resolve(fn.f, "contextlib");
      Export(m, sync ? "_GeneratorContextManager" : "_AsyncGeneratorContextManager", v);
      if (v.empty() || !v[0].d) return tUnk;
      const DH c = v[0].d;
      f = New({K::Call, 0, 1, 0, {Inst(c, {item})}});
      continue;
    }
    // what the decorator gives, when that is known; otherwise it is taken for one that leaves the function as it is
    std::vector<Argu> args(1);
    args[0].t = f;
    const T r = CallWith(TypeOfExpr(e), args).ret;
    if (!Bad(r) && !Open(r) && r != tNone && !(Y(r).k == K::Call && Y(r).b)) f = r;
  }
  return f;
}

// ---------------------------------------------------------------- what a call gives
T Ctx::Returns(DH fn) {
  return Once(returns_, fn.key(), [&]() -> T {
    const Decl x = D(fn);
    if (x.type) {
      const T t = Annotation(TypeOf(fn));
      return (x.flags & F_Async) && !(x.flags & F_Generator) && t != tUnk ? New({K::Coro, 0, 0, 0, {t}}) : t;
    }
    if (files[fn.f].stub->pyi) return tUnk;
    const std::string_view n = Name(fn);
    if (n == "__init__") return tNone;
    const DH b = ToBody(fn);
    if (!b || (x.flags & F_Abstract)) return tUnk;
    const List l = D(b).returns;
    std::vector<T> v;
    for (uint32_t i = 0; i < l.count && i < 24; i++) {
      const ExprId e = U(b).lists[l.first + i];
      v.push_back(e ? TypeOfExpr({b.f, e}) : tNone);
    }
    const bool gen = D(b).flags & F_Generator;
    if (v.empty() && !gen) return x.kind == DeclKind::Function && x.name ? tNone : tUnk;
    T r = Union(v);
    if (gen) return New({K::Gen, 0, (x.flags & F_Async) ? 1u : 0u, 0, {Widen(r)}});
    return x.flags & F_Async ? New({K::Coro, 0, 0, 0, {r}}) : r;
  });
}

std::vector<Argu> Ctx::Args(EH call) {
  std::vector<Argu> v;
  const Expr& x = E(call);
  for (uint32_t i = 0; i < x.args.count; i++) {
    const EH e = Arg(call, i);
    Argu a;
    if (e) {
      const Expr& y = E(e);
      if (y.kind == ExprKind::NamedArg) a.name = Name(e), a.e = Sub(e, y.a);
      else if (y.kind == ExprKind::Spread) a.e = Sub(e, y.a), a.star = y.op != Op::Other, a.dstar = !a.star;
      else a.e = e;
    }
    v.push_back(std::move(a));
  }
  return v;
}

T Ctx::ArgType(Argu& a) {
  if (!a.t && a.e) a.t = TypeOfExpr(a.e);
  return a.t;
}

bool Ctx::Match(const std::vector<Param>& ps, std::vector<Argu>& args, bool bound, std::vector<int>& to) {
  to.assign(args.size(), -1);
  std::vector<char> given(ps.size(), 0);
  size_t at = bound && !ps.empty() && !ps[0].args ? 1 : 0;
  if (at) given[0] = 1;
  bool ok = true, spread = false, dspread = false;
  for (size_t i = 0; i < args.size(); i++) {
    if (args[i].star) {
      spread = true;
      continue;
    }
    if (args[i].dstar) {
      dspread = true;
      continue;
    }
    if (!args[i].name.empty()) {
      int hit = -1;
      for (size_t k = 0; k < ps.size(); k++)
        if (ps[k].kwargs && hit < 0) hit = (int)k;
        else if (ps[k].name == args[i].name && !ps[k].args && !ps[k].positionalOnly) hit = (int)k;
      if (hit < 0 || (given[hit] && !ps[hit].kwargs)) ok = false;
      else to[i] = hit, given[hit] = 1;
      continue;
    }
    if (spread) continue;
    if (at < ps.size() && !ps[at].kwargs && !ps[at].keywordOnly) {
      to[i] = (int)at, given[at] = 1;
      if (!ps[at].args) at++;
    } else {
      ok = false;
    }
  }
  if (!spread && !dspread)
    for (size_t k = 0; k < ps.size(); k++)
      if (!given[k] && !ps[k].optional && !ps[k].args && !ps[k].kwargs) ok = false;
  return ok;
}

T Ctx::CallFunc(T fn, std::vector<Argu>& args, ExprId except, Tri& fits, Env* out) {
  const Ty y = Y(fn);
  const DH d{y.a, y.b};
  const auto ps = Params(d);
  std::vector<int> to;
  fits = Match(ps, args, y.c, to) ? Tri::Yes : Tri::No;
  const T obj = y.args.empty() ? 0 : y.args[0], owner = y.args.size() < 2 ? 0 : y.args[1];
  Env env = owner ? ClassEnv(owner) : Env();
  const size_t mine = env.size();
  if (fits != Tri::No || !out) {
    const Env cls = env;
    auto one = [&](T p, T a) {
      p = Subst(p, cls, obj ? (Y(obj).k == K::Cls && Y(obj).a != kNone ? Inst(ClassOf(obj), Y(obj).args) : obj) : 0);
      fits = std::min(fits, Assignable(a, p));
      Env own(env.begin() + mine, env.end());
      Unify(p, a, own);
      env.resize(mine);
      env.insert(env.end(), own.begin(), own.end());
    };
    if (y.c && obj && !ps.empty() && D(ps[0].d).type) one(Annotation(TypeOf(ps[0].d)), obj);
    for (int pass = 0; pass < 2; pass++)
      for (size_t i = 0; i < args.size() && fits != Tri::No; i++) {
        if (to[i] < 0) continue;
        if (except && args[i].e.id == except) {
          if (pass && D(ps[to[i]].d).type) fits = std::min(fits, Assignable(New({K::Call, 0, 1, 0, {tUnk}}), Annotation(TypeOf(ps[to[i]].d))));
          continue;
        }
        const bool lambda = args[i].e && E(args[i].e).kind == ExprKind::Lambda;
        if (lambda != (pass == 1)) continue;
        const Param& p = ps[to[i]];
        if (!D(p.d).type) continue;
        const T pt = Annotation(TypeOf(p.d));
        if (lambda) {
          // only by its form: what it gives is asked for when the result depends on it
          if (Y(pt).k == K::Call || Y(pt).k == K::Union) {
            if (Open(pt) && !except) one(pt, ArgType(args[i]));
          } else {
            fits = std::min(fits, Assignable(New({K::Call, 0, 1, 0, {tUnk}}), pt));
          }
          continue;
        }
        one(pt, ArgType(args[i]));
      }
  }
  if (out) *out = env;
  if (except) return tUnk;
  T self = obj;
  if (self && Y(self).k == K::Cls) self = Y(self).a == kNone ? (Y(self).args.empty() ? 0 : Y(self).args[0]) : Inst(ClassOf(self), Y(self).args);
  if (self && Y(self).k == K::Lit) self = Widen(self);
  if (!y.c && !args.empty() && Name(d) == "__new__")  // object.__new__(cls)
    if (const T c = ArgType(args[0]); Y(c).k == K::Cls && Y(c).a != kNone) self = Inst(ClassOf(c), Y(c).args);
  return Subst(Returns(d), env, self, true);
}

Ctx::Chosen Ctx::CallWith(T callee, std::vector<Argu>& args, ExprId except, Env* env, int depth) {
  Chosen c;
  const Ty y = Y(callee);
  if (depth > 6 || Stop() || Deep()) return c;
  switch (y.k) {
    case K::Union: {
      std::vector<T> v;
      for (T t : y.args) {
        if (t == tNone) continue;
        const Chosen one = CallWith(t, args, except, env, depth + 1);
        c.fns.insert(c.fns.end(), one.fns.begin(), one.fns.end());
        v.push_back(one.ret);
      }
      c.ret = Union(v);
      return c;
    }
    case K::Func: {
      Tri fits;
      c.fns = {callee};
      if (!except && !env)  // the arguments make no difference to what it gives
        if (const T r = Returns({y.a, y.b}); !Open(r)) return c.ret = r, c;
      c.ret = CallFunc(callee, args, except, fits, env);
      return c;
    }
    case K::Over: {
      std::vector<std::pair<T, T>> may;
      for (T f : y.args) {
        Tri fits;
        Env e;
        const T r = CallFunc(f, args, except, fits, env ? &e : nullptr);
        if (fits == Tri::No) continue;
        if (may.empty() && env) *env = e;
        may.push_back({f, r});
        if (fits == Tri::Yes) break;
      }
      std::vector<T> v;
      for (auto& [f, r] : may) c.fns.push_back(f), v.push_back(r);
      if (may.empty()) {
        c.fns = y.args;
        return c;
      }
      c.ret = Union(v);
      return c;
    }
    case K::Cls: {
      if (y.a == kNone) {
        c.ret = y.args.empty() ? tUnk : y.args[0];
        return c;
      }
      const DH d{y.a, y.b};
      ClassInfo& ci = Class(d);
      T self = y.args.empty() ? Generic(d) : Inst(d, y.args);
      if (ci.isEnum && args.size() == 1) {
        c.ret = Inst(d);
        return c;
      }
      std::vector<Found> v;
      const T obj = Builtin("object");
      // whichever of __init__ and __new__ comes first
      for (const char* name : {"__init__", "__new__"}) {
        std::vector<Found> w;
        Member(Inst(d, Y(self).args), name, w);
        if (w.empty() || !w[0].owner || w[0].owner == obj) continue;
        if (v.empty()) {
          v = w;
          continue;
        }
        size_t a = 0, b = 0;
        for (size_t i = 0; i < ci.mro.size(); i++) {
          if (Y(ci.mro[i]).k == K::Inst && Y(v[0].owner).k == K::Inst && ClassOf(ci.mro[i]) == ClassOf(v[0].owner)) a = i;
          if (Y(ci.mro[i]).k == K::Inst && Y(w[0].owner).k == K::Inst && ClassOf(ci.mro[i]) == ClassOf(w[0].owner)) b = i;
        }
        if (b < a) v = w;
      }
      c.ret = y.args.empty() ? Subst(self, {}, 0, true) : self;
      if (v.empty()) return c;
      if (!except && !env && ci.tparams.empty() && v[0].e.d && Name(v[0].e.d) == "__init__" && Y(DeclType(v[0].e.d)).k == K::Func) {
        c.fns = {FoundType(v[0], self)};
        return c;
      }
      const bool isNew = v[0].e.d && Name(v[0].e.d) == "__new__";
      T f = FoundType(v[0], self);
      std::vector<T> fs = Y(f).k == K::Over ? Y(f).args : std::vector<T>{f};
      std::vector<T> rets;
      const auto& tp = ci.tparams;
      for (T one : fs) {
        if (Y(one).k != K::Func) continue;
        if (isNew) {
          Ty n = Y(one);
          n.c = 1;
          one = New(n);
        }
        Tri fits;
        Env e;
        // the class's own variables are what is looked for: they stay in the parameters
        CallFunc(one, args, except, fits, &e);
        if (fits == Tri::No && fs.size() > 1) continue;
        c.fns.push_back(one);
        T r = self;
        if (y.args.empty() && !tp.empty()) {
          Env found;
          // behind those of the owner, which stand for themselves
          const size_t skip = Y(one).args.size() > 1 ? ClassEnv(Y(one).args[1]).size() : 0;
          for (size_t i = skip; i < e.size(); i++) found.push_back(e[i]);
          r = Subst(self, found, 0, true);
          if (env && c.fns.size() == 1) *env = found;
        } else if (env && c.fns.size() == 1) {
          *env = e;
        }
        if (isNew) {
          const T n = Subst(Returns({Y(one).a, Y(one).b}), e, r, true);
          if (!Bad(n) && Y(n).k == K::Inst && !(ClassOf(n) == d)) r = n;
        }
        rets.push_back(r);
        if (fits == Tri::Yes) break;
      }
      if (!rets.empty()) c.ret = Union(rets);
      return c;
    }
    case K::NCls: c.ret = New({K::Named, y.a}); return c;
    case K::Call:
      c.ret = y.args.back(), c.fns = {callee};
      return c;
    case K::Inst: {
      const T m = MemberType(callee, "__call__");
      if (Y(m).k == K::Func || Y(m).k == K::Over || Y(m).k == K::Call) return CallWith(m, args, except, env, depth + 1);
      return c;
    }
    case K::TVar: {
      const T b = AsClass(callee);
      return b ? CallWith(b, args, except, env, depth + 1) : c;
    }
    default: return c;
  }
}

T Ctx::SpecialCall(EH call, std::string_view n, const Ent& e, bool& done) {
  const Expr& x = E(call);
  done = true;
  const uint32_t argc = x.args.count;
  if (e.d && e.d.f == builtins_ && !Parent(e.d)) {
    if (n == "super") {
      const DeclId fn = FnAt(call.f, x.span.pos);
      DeclId m = fn;
      const Unit& u = U(call);
      while (m != kNone && !(u.decls[m].parent != kNone && u.decls[u.decls[m].parent].kind == DeclKind::Class && u.decls[m].kind != DeclKind::Class)) m = u.decls[m].parent;
      if (m == kNone) return tUnk;
      const DH mh = FromBody(call.f, m);
      DH cls = OuterClass(mh);
      T self = Generic(cls);
      if (argc >= 1 && Arg(call, 0)) {
        const T t = TypeOfExpr(Arg(call, 0));
        if (Y(t).k != K::Cls || Y(t).a == kNone) return tUnk;
        cls = ClassOf(t);
        if (argc > 1) self = TypeOfExpr(Arg(call, 1));
        if (Y(self).k == K::Union) self = NonNone(self);
        if (Bad(self)) self = Generic(cls);
      }
      const uint32_t fl = D(mh).flags;
      if ((fl & F_Ref) || Name(mh) == "__new__" || Name(mh) == "__init_subclass__")
        if (Y(self).k == K::Inst) self = New({K::Cls, Y(self).a, Y(self).b, 0, Y(self).args});
      return New({K::Super, 0, 0, 0, {self, Generic(cls)}});
    }
    if (n == "type" && argc == 1) {
      std::vector<T> v;
      Each(TypeOfExpr(Arg(call, 0)), [&](T t) {
        const T c = Y(t).k == K::Cls || Y(t).k == K::NCls ? Builtin("type") : AsClass(t);
        if (Bad(t)) return v.push_back(New({K::Cls, kNone, 0, 0, {t}}));
        v.push_back(c && Y(c).k == K::Inst ? (Y(t).k == K::Cls ? c : New({K::Cls, Y(c).a, Y(c).b, 0, Y(c).args})) : tUnk);
      });
      return Union(v);
    }
    if (n == "type" && argc == 3) {
      const EH b = Arg(call, 1);
      if (b && E(b).kind == ExprKind::Tuple && E(b).args.count) return TypeOfExpr(Arg(b, 0));
      return tUnk;
    }
    if (n == "getattr" && argc >= 2) {
      const EH a = Arg(call, 1);
      if (!a || E(a).kind != ExprKind::Literal || !E(a).name) return tUnk;
      const std::string_view s = Name(a);
      return MemberType(TypeOfExpr(Arg(call, 0)), s);
    }
  }
  if (e.d && files[e.d.f].special == File::Typing) {
    if (n == "cast" && argc == 2) return TypeExpr(Arg(call, 0));
    if (n == "TypeVar" || n == "ParamSpec" || n == "TypeVarTuple" || n == "NewType") return tUnk;
    if (n == "assert_type" || n == "reveal_type") return TypeOfExpr(Arg(call, 0));
  }
  done = false;
  return tUnk;
}

Ctx::Chosen Ctx::CallOf(EH call) {
  if (auto it = calls_.find(call.key()); it != calls_.end()) {
    if (it->second.second == 0) return it->second.first;
    cut_ = std::min(cut_, it->second.second);
    return {};
  }
  if (Stop() || Deep()) return {};
  const Expr x = E(call);
  if (!x.a) return {};
  const int at = ++order_, before = cut_;
  cut_ = INT_MAX;
  calls_[call.key()].second = at;
  Chosen c;
  bool done = false;
  const EH f = Sub(call, x.a);
  if (E(f).kind == ExprKind::Name || (E(f).kind == ExprKind::Member && !E(f).span.empty())) {
    const string n(Name(f));
    static const char* const special[] = {"super", "type", "getattr", "cast", "TypeVar", "ParamSpec", "TypeVarTuple", "NewType", "assert_type", "reveal_type"};
    bool may = false;
    for (const char* s : special) may = may || n == s;
    if (may) {
      std::vector<Ent> v;
      if (E(f).kind == ExprKind::Name) {
        Lookup(call.f, true, n, E(f).nameSpan.pos, v);
      } else {
        std::vector<Found> m;
        Member(TypeOfExpr(Sub(f, E(f).a)), n, m);
        for (auto& k : m) Add(v, k.e);
      }
      if (!v.empty()) c.ret = SpecialCall(call, n, v[0], done);
      if (n == "super" && !done && builtins_ == kNone && v.empty()) done = true, c.ret = SpecialCall(call, n, Ent{{builtins_, 0}}, done);
    }
  }
  if (!done) {
    std::vector<Argu> args = Args(call);
    c = CallWith(TypeOfExpr(f), args);
  }
  order_--;
  if (cut_ >= at && !stopped) {
    calls_[call.key()] = {c, 0};
    cut_ = before;
  } else {
    calls_.erase(call.key());
    if (cut_ >= at) cut_ = before;
    else cut_ = std::min(cut_, before);
  }
  return c;
}

T Ctx::CallType(EH call) { return CallOf(call).ret; }

T Ctx::Method(T obj, const char* name) {
  const T m = MemberType(obj, name);
  return Bad(m) ? tUnk : CallNoArgs(m);
}

// ---------------------------------------------------------------- expressions
T Ctx::TypeOfExpr(EH e) {
  if (!e) return tUnk;
  return Once(exprs_, e.key(), [&] { return TypeOfExpr0(e); });
}

T Ctx::TypeOfExpr0(EH e) {
  const Expr x = E(e);
  switch (x.kind) {
    case ExprKind::Literal:
      switch (x.lit) {
        case Lit::String: return x.name ? Lit(Name(e), x.op == Op::Other ? 3 : 0) : Builtin(x.op == Op::Other ? "bytes" : "str");
        case Lit::Number: {
          const std::string_view s = x.name ? Name(e) : std::string_view("1");
          const bool hex = s.size() > 1 && s[0] == '0' && (s[1] | 32) == 'x';
          if (!hex && (s.back() | 32) == 'j') return Builtin("complex");
          if (!hex && s.find_first_of(".eE") != s.npos) return Builtin("float");
          return Lit(s, 1);
        }
        case Lit::Bool: return Lit(Name(e), 2);
        case Lit::Null: return tNone;
        default: return tDots;
      }
    case ExprKind::Template: return Builtin("str");
    case ExprKind::Name: return NameType(e);
    case ExprKind::Member: {
      if (!x.a || !x.name) return tUnk;
      const T t = MemberType(TypeOfExpr(Sub(e, x.a)), Name(e));
      return x.span.empty() ? t : Narrow(e, t);
    }
    case ExprKind::Call: return CallType(e);
    case ExprKind::Index: return x.a ? Narrow(e, ItemOf(TypeOfExpr(Sub(e, x.a)), e)) : tUnk;
    case ExprKind::Lambda: return x.decl == kNone ? tUnk : New({K::Func, e.f, x.decl | kBody});
    case ExprKind::Array: {
      const std::string_view n = x.name ? Name(e) : std::string_view();
      const bool dict = n == "dict";
      std::vector<T> k, v;
      for (uint32_t i = 0; i < x.args.count && i < 128; i++) {
        const EH a = Arg(e, i);
        if (dict) {
          if (i % 2 == 0) {
            const EH b = i + 1 < x.args.count ? Arg(e, i + 1) : EH();
            if (!a) {  // **other
              T t = TypeOfExpr(b);
              if (b && E(b).kind == ExprKind::Spread) t = TypeOfExpr(Sub(b, E(b).a));
              const T d = Builtin("dict");
              const T m = Y(d).k == K::Inst && Y(t).k == K::Inst ? Base(t, ClassOf(d)) : 0;
              k.push_back(m && Y(m).args.size() > 1 ? Y(m).args[0] : tUnk), v.push_back(m && Y(m).args.size() > 1 ? Y(m).args[1] : tUnk);
              i++;
              continue;
            }
            k.push_back(Widen(TypeOfExpr(a)));
          } else {
            v.push_back(Widen(TypeOfExpr(a)));
          }
          continue;
        }
        if (!a) continue;
        v.push_back(E(a).kind == ExprKind::Spread ? Element(TypeOfExpr(Sub(a, E(a).a)), false) : Widen(TypeOfExpr(a)));
      }
      if (n == "generator") return New({K::Gen, 0, 0, 0, {Union(v)}});
      if (dict) return Builtin("dict", {Union(k), Union(v)});
      return Builtin(n == "set" ? "set" : "list", {Union(v)});
    }
    case ExprKind::Tuple: {
      std::vector<T> v;
      bool open = false;
      for (uint32_t i = 0; i < x.args.count; i++) {
        const EH a = Arg(e, i);
        if (!a) {
          v.push_back(tUnk);
        } else if (E(a).kind == ExprKind::Spread) {
          const T t = TypeOfExpr(Sub(a, E(a).a));
          if (Y(t).k == K::Tup) v.insert(v.end(), Y(t).args.begin(), Y(t).args.end());
          else open = true, v.push_back(Element(t, false));
        } else {
          v.push_back(TypeOfExpr(a));
        }
      }
      if (open || v.size() > 64) return Builtin("tuple", {Union(v)});
      return New({K::Tup, 0, 0, 0, std::move(v)});
    }
    case ExprKind::Cond: return Union({TypeOfExpr(Sub(e, x.b)), TypeOfExpr(Sub(e, x.c))});
    case ExprKind::Binary: return BinaryType(e);
    case ExprKind::Unary: {
      if (x.op == Op::Not) return Builtin("bool");
      const T t = TypeOfExpr(Sub(e, x.a));
      if (Y(t).k == K::Lit) {
        if (Y(t).b == 1 && Text(e).starts_with("-")) return Lit("-" + string(Str(Y(t).a)), 1);
        return Y(t).b == 2 ? Builtin("int") : Widen(t);
      }
      const char c = Text(e).empty() ? ' ' : Text(e)[0];
      const T r = Method(t, c == '-' ? "__neg__" : c == '~' ? "__invert__" : "__pos__");
      return r;
    }
    case ExprKind::Await: return Awaited(TypeOfExpr(Sub(e, x.a)));
    case ExprKind::Assign: return TypeOfExpr(Sub(e, x.b));
    case ExprKind::NamedArg: case ExprKind::Spread: return TypeOfExpr(Sub(e, x.a));
    case ExprKind::Element: return Element(TypeOfExpr(Sub(e, x.a)), x.op == Op::Other);
    default: return tUnk;
  }
}

T Ctx::BinaryType(EH e) {
  const Expr x = E(e);
  if (x.op == Op::Range) return Builtin("slice");
  if (!x.a || !x.b) return tUnk;
  const EH a = Sub(e, x.a), b = Sub(e, x.b);
  if (x.op == Op::Compare) {
    const string n(Name(e));
    if (n == "in" || n == "not in" || n == "is" || n == "is not" || n == "isa") return Builtin("bool");
    const T l = TypeOfExpr(a);
    static const char* const ops[][2] = {{"==", "__eq__"}, {"!=", "__ne__"}, {"<", "__lt__"}, {">", "__gt__"}, {"<=", "__le__"}, {">=", "__ge__"}};
    if (Y(l).k == K::Inst && !Bad(l) && ClassOf(l).f != builtins_)
      for (auto& o : ops)
        if (n == o[0]) {
          const T r = Method(l, o[1]);
          return Bad(r) ? tUnk : r;
        }
    return Y(l).k == K::Lit || Y(l).k == K::Tup || (Y(l).k == K::Inst && ClassOf(l).f == builtins_) ? Builtin("bool") : tUnk;
  }
  if (x.op == Op::Logical) {
    const T l = TypeOfExpr(a), r = TypeOfExpr(b);
    if (Name(e) == "or") return Union({NonNone(l) == tNone ? tNever : NonNone(l), r});
    // and: the left when it is false
    std::vector<T> v;
    Each(l, [&](T t) {
      const Ty& y = Y(t);
      if (y.k == K::Func || y.k == K::Over || y.k == K::Cls || y.k == K::Mod) return;
      if (y.k == K::Inst && ClassOf(t).f != builtins_) {
        std::vector<Found> f;
        if (Member(t, "__bool__", f) == Tri::No && Member(t, "__len__", f) == Tri::No) return;
      }
      if (y.k == K::Lit) return;
      v.push_back(t);
    });
    v.push_back(r);
    return Union(v);
  }
  const T l = TypeOfExpr(a), r = TypeOfExpr(b);
  if (x.span.empty() && !Bad(l) && Y(l).k == K::Inst && ClassOf(l).f == builtins_ && Name(ClassOf(l)) != "int" && Name(ClassOf(l)) != "float") return l;  // list += ..
  const string n(Name(e));
  static const char* const ops[][3] = {{"+", "__add__", "__radd__"}, {"-", "__sub__", "__rsub__"}, {"*", "__mul__", "__rmul__"}, {"/", "__truediv__", "__rtruediv__"},
                                       {"//", "__floordiv__", "__rfloordiv__"}, {"%", "__mod__", "__rmod__"}, {"**", "__pow__", "__rpow__"}, {"@", "__matmul__", "__rmatmul__"},
                                       {"&", "__and__", "__rand__"}, {"|", "__or__", "__ror__"}, {"^", "__xor__", "__rxor__"}, {"<<", "__lshift__", "__rlshift__"},
                                       {">>", "__rshift__", "__rrshift__"}};
  for (auto& o : ops) {
    if (n != o[0]) continue;
    if (n == "+" && Y(l).k == K::Tup && Y(r).k == K::Tup) {
      std::vector<T> v = Y(l).args;
      v.insert(v.end(), Y(r).args.begin(), Y(r).args.end());
      return New({K::Tup, 0, 0, 0, std::move(v)});
    }
    if (Bad(l) || (Bad(r) && Y(l).k != K::Lit)) {
      // (a string stays one)
      return n == "%" && IsBuiltin(Widen(l), "str") ? Builtin("str") : tUnk;
    }
    std::vector<T> out;
    Each(Widen(l), [&](T t) {
      if (t == tNone) return;
      std::vector<Found> f;
      std::vector<Argu> args(1);
      args[0].t = r;
      if (Member(t, o[1], f) == Tri::Yes) {
        const T m = FoundType(f[0], t);
        Tri fits = Tri::Yes;
        T res = 0;
        if (Y(m).k == K::Func) res = CallFunc(m, args, 0, fits, nullptr);
        else if (Y(m).k == K::Over) {
          const Chosen c = CallWith(m, args);
          fits = c.ret == tUnk && c.fns.size() == Y(m).args.size() ? Tri::No : Tri::Yes, res = c.ret;
        }
        if (fits != Tri::No && res) return out.push_back(res);
      }
      std::vector<Found> g;
      if (Member(Widen(r), o[2], g) == Tri::Yes) {
        args[0].t = t;
        const T res = CallWith(FoundType(g[0], Widen(r)), args).ret;
        return out.push_back(res);
      }
      out.push_back(tUnk);
    });
    return Union(out);
  }
  return tUnk;
}

T Ctx::Awaited(T t) {
  std::vector<T> v;
  Each(t, [&](T p) {
    const Ty y = Y(p);
    if (y.k == K::Coro) return v.push_back(y.args[0]);
    if (y.k != K::Inst) return v.push_back(tUnk);
    const T g = Method(p, "__await__");
    v.push_back(Y(g).k == K::Inst && Y(g).args.size() > 2 ? Y(g).args[2] : tUnk);
  });
  return Union(v);
}

T Ctx::Element(T t, bool async) {
  std::vector<T> v;
  Each(t, [&](T p) {
    if (p == tNone) return;
    const T q = AsTuple(p);
    const Ty y = Y(q ? q : p);
    if (y.k == K::Tup) return v.push_back(y.args.empty() ? tUnk : Union(y.args));
    if (y.k == K::Lit) return v.push_back(y.b == 3 ? Builtin("int") : Builtin("str"));
    if (y.k == K::Gen) return v.push_back(y.args[0]);
    if (y.k == K::Named) return v.push_back(y.args.empty() ? (Str(y.a) == "str" ? p : tUnk) : y.args[0]);
    if (y.k == K::Cls && y.a != kNone && Class(ClassOf(p)).isEnum) return v.push_back(Inst(ClassOf(p)));
    if (y.k != K::Inst && y.k != K::TVar && y.k != K::Super) return v.push_back(tUnk);
    if (y.k == K::Inst && y.a == builtins_ && y.args.size() == 1) {
      const std::string_view n = Name(DH{y.a, y.b});
      if (n == "list" || n == "set" || n == "tuple" || n == "frozenset") return v.push_back(y.args[0]);
    }
    T it = Method(p, async ? "__aiter__" : "__iter__");
    if (Y(it).k == K::Gen) return v.push_back(Y(it).args[0]);
    T n = Bad(it) ? tUnk : Method(it, async ? "__anext__" : "__next__");
    if (async) n = Awaited(n);
    if (Bad(it) && !async) n = Method(p, "__getitem__");
    v.push_back(n);
  });
  return Union(v);
}

T Ctx::ItemOf(T t, EH index) {
  const Expr& x = E(index);
  const EH i = x.args.count ? Arg(index, 0) : EH();
  std::vector<T> v;
  Each(t, [&](T p) {
    if (p == tNone) return;
    const T q = i ? AsTuple(p) : 0;
    const Ty y = Y(q ? q : p);
    if (y.k == K::Tup && i) {
      const T n = TypeOfExpr(i);
      if (Y(n).k == K::Lit && Y(n).b == 1) {
        int k = atoi(string(Str(Y(n).a)).c_str());
        if (k < 0) k += (int)y.args.size();
        return v.push_back(k >= 0 && k < (int)y.args.size() ? y.args[k] : tUnk);
      }
      if (E(i).kind == ExprKind::Binary && E(i).op == Op::Range) {
        const auto at = [&](ExprId e, int none) {
          if (!e) return none;
          const T q = TypeOfExpr(Sub(i, e));
          return Y(q).k == K::Lit && Y(q).b == 1 ? atoi(string(Str(Y(q).a)).c_str()) : INT_MIN;
        };
        const int n1 = (int)y.args.size();
        int a = at(E(i).a, 0), b = at(E(i).b, n1);
        if (a != INT_MIN && b != INT_MIN && !E(i).c) {
          if (a < 0) a = std::max(0, a + n1);
          if (b < 0) b = std::max(0, b + n1);
          b = std::min(b, n1), a = std::min(a, b);
          return v.push_back(New({K::Tup, 0, 0, 0, std::vector<T>(y.args.begin() + a, y.args.begin() + b)}));
        }
        return v.push_back(Builtin("tuple", {y.args.empty() ? tUnk : Union(y.args)}));
      }
      return v.push_back(y.args.empty() ? tUnk : Union(y.args));
    }
    if (y.k == K::Named) {
      const std::string_view n = Str(y.a);
      if (n == "dict") return v.push_back(y.args.size() > 1 ? y.args[1] : tUnk);
      if (n == "list" && i && E(i).kind != ExprKind::Binary) return v.push_back(y.args.empty() ? tUnk : y.args[0]);
      return v.push_back(tUnk);
    }
    if (y.k == K::Cls) {
      if (y.a != kNone && Class(ClassOf(p)).isEnum) return v.push_back(Inst(ClassOf(p)));
      const T c = TypeExpr(index);  // list[int]
      return v.push_back(Y(c).k == K::Inst ? New({K::Cls, Y(c).a, Y(c).b, 0, Y(c).args}) : tUnk);
    }
    if (y.k == K::Inst && Class(ClassOf(p)).typedDict && i && E(i).kind == ExprKind::Literal && E(i).lit == lang::Lit::String && E(i).name) {
      return v.push_back(MemberType(p, "\x01" + string(Name(i))));
    }
    const T m = MemberType(p, "__getitem__");
    if (Bad(m)) return v.push_back(tUnk);
    std::vector<Argu> args = Args(index);
    if (args.size() > 1) {  // a[1, 2]: one tuple
      std::vector<T> ts;
      for (auto& a : args) ts.push_back(ArgType(a));
      args.resize(1);
      args[0] = {}, args[0].t = New({K::Tup, 0, 0, 0, std::move(ts)});
    }
    v.push_back(CallWith(m, args).ret);
  });
  return Union(v);
}

// ---------------------------------------------------------------- names, and what the code around says about them
namespace {
struct Gu {
  ExprId id;
  enum { If, Loop, Try, Case, Rest } k;
};
Gu Kind(const Unit& u, ExprId g) {
  const string& n = u.atoms[u.exprs[g].name];
  return {g, n == "if" ? Gu::If : n == "loop" ? Gu::Loop : n == "try" ? Gu::Try : n == "case" ? Gu::Case : Gu::Rest};
}
}  // namespace

T Ctx::NameType(EH e) {
  const Expr x = E(e);
  if (!x.name) return tUnk;
  std::vector<Ent> v;
  DeclId scope = kNone;
  Lookup(e.f, true, Name(e), x.nameSpan.pos, v, &scope);
  if (v.empty()) return tUnk;
  const Body& b = *files[e.f].body;
  const Unit& u = *b.u;
  const uint32_t pos = x.nameSpan.pos;
  T t = tUnk;
  bool flow = false;  // narrowed already
  const Ent d = v[0];
  DH bd = d.d && d.d.f == e.f ? ToBody(d.d) : DH();
  // several bindings, or a variable that is assigned more than once: which of them get here
  const DeclId here = b.ScopeAt(pos);
  if (bd && (IsVar(bd) || D(bd).kind == DeclKind::Param) && v.size() == 1 && here == scope) {
    const Decl& q = D(bd);
    struct W {
      uint32_t pos;
      EH value;
      bool param;
    };
    std::vector<W> ws;
    const auto all = b.Writes(q.name);
    if (all.empty() && !(q.type && q.init)) {
      t = DeclType(d.d);
    } else {
      ws.push_back({q.nameSpan.pos, {e.f, q.init}, q.kind == DeclKind::Param});
      for (auto& [_, w] : all) {
        if (u.exprs[w.target].kind != ExprKind::Name || b.ScopeAt(w.pos) != here || ws.size() > 200) continue;
        if (q.kind == DeclKind::Local && !q.visible.has(w.pos)) continue;
        ws.push_back({w.pos, {e.f, w.value}, false});
      }
      // the blocks of this scope
      const Span whole = here == kNone ? Span{0, kNone} : u.decls[here].body;
      std::vector<Gu> gs;
      auto it = std::lower_bound(b.guards.begin(), b.guards.end(), whole.pos, [&](ExprId g, uint32_t p) { return u.exprs[g].span.pos < p; });
      for (; it != b.guards.end() && u.exprs[*it].span.pos < whole.end() && gs.size() < 4000; ++it) {
        const Gu g = Kind(u, *it);
        if (g.k != Gu::Rest) gs.push_back(g);
      }
      std::vector<T> parts;
      std::vector<std::pair<ExprId, lang::Lit>> done;  // branches that end with a value
      bool closed = false;
      auto value = [&](const W& w) { return w.param ? ParamType(bd) : w.value ? TypeOfExpr(w.value) : tUnk; };
      // what depends on the name itself (a, _, text = text.partition(..) in a loop) is asked for again, with what the others give
      std::vector<std::pair<const W*, uint32_t>> again;
      auto add = [&](const W& w, uint32_t since) {
        const int before = cut_;
        cut_ = INT_MAX;
        const T r = value(w);
        const bool self = cut_ != INT_MAX && Bad(r);
        cut_ = std::min(cut_, before);
        if (self) again.push_back({&w, since});
        else parts.push_back(Narrow(e, r, since));
      };
      auto end = [&](const W& w) {  // the statement is over at the place
        if (w.param) return w.pos;
        return std::max(w.pos, EndOf(w.value));
      };
      for (size_t i = ws.size(); i-- > 0 && !closed;) {
        const W& w = ws[i];
        if (w.pos >= pos || (end(w) > pos && w.pos != pos)) continue;
        // the outermost block with the write but not the place
        const Expr* block = nullptr;
        bool leaves = false, other = false;
        for (const Gu& g : gs) {
          const Expr& y = u.exprs[g.id];
          if (y.span.pos > w.pos) break;
          if (!y.span.has(w.pos) || y.span.has(pos)) continue;
          if (!block) block = &y;
          leaves = leaves || y.op == Op::Other;
          if (y.a)  // the other branch of the same if
            for (const Gu& h : gs) {
              const Expr& z = u.exprs[h.id];
              if (h.id != g.id && z.a == y.a && z.lit != y.lit && z.span.has(pos)) other = true;
            }
        }
        if (block && block->op == Op::Other) leaves = true;
        if (leaves || other) continue;
        // hidden by a value that comes later in the same block
        bool hidden = false;
        for (auto& [cond, lit] : done)
          if (block && block->a == cond && block->lit == lit) hidden = true;
        if (hidden) continue;
        add(w, end(w));
        if (!block) closed = true;
        else if (block->a) {
          // as the last thing the branch does (no block of its own around it)?
          int inside = 0;
          for (const Gu& g : gs) inside += u.exprs[g.id].span.has(w.pos) && !u.exprs[g.id].span.has(pos);
          if (inside == 1) {
            for (auto& [cond, lit] : done) closed = closed || (cond == block->a && lit != block->lit);
            done.push_back({block->a, block->lit});
          }
        }
      }
      // around a loop
      for (const Gu& g : gs) {
        const Expr& y = u.exprs[g.id];
        if (g.k != Gu::Loop || !y.span.has(pos)) continue;
        for (const W& w : ws)
          if (w.pos > pos && y.span.has(w.pos)) add(w, y.span.pos);
        break;
      }
      if (!again.empty()) {
        const bool can = !parts.empty() && guess_.size() < 2 && !guess_.count(e.key());
        if (can) guess_[e.key()] = Union(parts);
        for (auto& [w, since] : again) parts.push_back(can ? Narrow(e, value(*w), since) : tUnk);
        if (can) guess_.erase(e.key());
      }
      flow = !parts.empty();
      if (parts.empty()) t = DeclType(d.d);
      else t = Union(parts);
      if (q.type) {
        const T decl = DeclType(d.d);
        // a value narrows what is declared, when it is one of that
        if (Bad(t) || Y(t).k == K::Lit || Assignable(t, decl) != Tri::Yes) t = decl, flow = false;
      }
    }
  } else {
    std::vector<T> parts;
    for (const Ent& k : v) {
      if (k.d && IsFn(k.d) && (D(k.d).flags & F_Partial) && !parts.empty()) continue;
      parts.push_back(EntValue(k));
    }
    // def twice in a row: the later one
    t = v.size() > 1 && std::all_of(v.begin(), v.end(), [&](const Ent& k) { return k.d && IsFn(k.d) && k.d.f == e.f; }) ? parts.back() : Union(parts);
  }
  if (Y(t).k == K::Self || (Open(t) && here != kNone)) {
    DH f = FromBody(e.f, FnAt(e.f, pos));
    while (f && !OuterClass(f)) f = Parent(f);
    if (f) t = Subst(t, {}, Generic(OuterClass(f)));
  }
  return flow ? t : Narrow(e, t);
}

uint32_t Ctx::EndOf(EH v, int depth) {
  if (!v || depth > 8) return 0;
  const Expr& x = E(v);
  return x.span.empty() ? std::max(EndOf(Sub(v, x.a), depth + 1), EndOf(Sub(v, x.b), depth + 1)) : x.span.end();
}

bool Ctx::SameRef(EH a, EH b, int depth) {
  if (!a || !b || depth > 8) return false;
  const Expr &x = E(a), &y = E(b);
  if (x.kind == ExprKind::Assign && x.a) return SameRef(Sub(a, x.a), b, depth + 1);
  if (x.kind != y.kind || x.name != y.name) return false;
  if (x.kind == ExprKind::Name) return true;
  if (x.kind == ExprKind::Member) return SameRef(Sub(a, x.a), Sub(b, y.a), depth + 1);
  if (x.kind == ExprKind::Literal) return x.lit == y.lit && x.name;
  if (x.kind == ExprKind::Index && x.args.count == 1 && y.args.count == 1) return SameRef(Sub(a, x.a), Sub(b, y.a), depth + 1) && Arg(a, 0) && Arg(b, 0) && E(Arg(a, 0)).kind == ExprKind::Literal && SameRef(Arg(a, 0), Arg(b, 0), depth + 1);
  return false;
}

T Ctx::NarrowBy(EH ref, T t, EH cond, bool truth, int depth) {
  if (!cond || depth > 12 || Stop()) return t;
  const Expr x = E(cond);
  const T original = t;
  switch (x.kind) {
    case ExprKind::Unary: return x.op == Op::Not ? NarrowBy(ref, t, Sub(cond, x.a), !truth, depth + 1) : t;
    case ExprKind::Name: case ExprKind::Member: case ExprKind::Index: case ExprKind::Assign:
      if (x.kind == ExprKind::Assign && !SameRef(cond, ref)) return NarrowBy(ref, t, Sub(cond, x.b), truth, depth + 1);
      return truth && SameRef(cond, ref) && t != tNone ? NonNone(t) : t;
    case ExprKind::Binary: {
      const string op(Name(cond));
      if (x.op == Op::Logical) {
        const bool both = op == "and" ? truth : !truth;
        const T a = NarrowBy(ref, t, Sub(cond, x.a), truth, depth + 1);
        if (both) return NarrowBy(ref, a, Sub(cond, x.b), truth, depth + 1);
        // one of them: the left one, or the right one where the left did not hold
        const T l = NarrowBy(ref, t, Sub(cond, x.a), !truth, depth + 1);
        const T b = NarrowBy(ref, l, Sub(cond, x.b), truth, depth + 1);
        return Union({a, b});
      }
      if (op == "isa" || op == "is" || op == "is not" || op == "==" || op == "!=") {
        const EH r = Sub(cond, x.b), l = Sub(cond, x.a);
        const bool eq = (op == "is" || op == "==" || op == "isa") == truth;
        if (op == "isa") {
          if (!SameRef(l, ref)) return t;
          const T c = TypeOfExpr(r);
          if (!truth) return t;
          if (Y(c).k != K::Cls || Y(c).a == kNone) return tUnk;
          const T want = Inst(ClassOf(c));
          std::vector<T> v;
          Each(t, [&](T p) {
            if (!Bad(p) && Assignable(p, want) == Tri::Yes) v.push_back(p);
          });
          return v.empty() ? want : Union(v);
        }
        if (r && E(r).kind == ExprKind::Literal && E(r).lit == lang::Lit::Null && SameRef(l, ref)) {
          if (!eq) return t == tNone ? tNever : NonNone(t);
          return op == "==" || op == "!=" || Bad(t) ? (Y(t).k == K::Union ? tNone : t) : tNone;
        }
        // type(x) is C
        if (l && E(l).kind == ExprKind::Call && E(l).args.count == 1 && E(l).a && Text(Sub(l, E(l).a)) == "type" && SameRef(Arg(l, 0), ref) && eq) {
          const T c = TypeOfExpr(r);
          if (Y(c).k == K::Cls && Y(c).a != kNone) return Inst(ClassOf(c));
        }
        // of an enum, or of a tagged union: x.kind == "a"
        if (l && r && E(l).kind == ExprKind::Member && SameRef(Sub(l, E(l).a), ref) && Y(t).k == K::Union && eq) {
          const T want = TypeOfExpr(r);
          if (Y(want).k == K::Lit) {
            std::vector<T> v;
            for (T p : std::vector<T>(Y(t).args)) {
              const T m = MemberType(p, Name(l));
              bool can = Bad(m);
              Each(m, [&](T q) { can = can || q == want || Y(q).k != K::Lit; });
              if (can) v.push_back(p);
            }
            if (!v.empty()) return Union(v);
          }
        }
      }
      return t;
    }
    case ExprKind::Call: {
      if (!x.a || !x.args.count) return t;
      const EH f = Sub(cond, x.a);
      const std::string_view n = Text(f);
      if ((n == "isinstance" || n == "issubclass") && x.args.count == 2 && SameRef(Arg(cond, 0), ref)) {
        const bool cls = n == "issubclass";
        std::vector<T> want;
        bool open = false;
        std::function<void(T)> add = [&](T c) {
          Each(c, [&](T p) {
            const Ty y = Y(p);
            if (y.k == K::Tup) {
              for (T q : y.args) add(q);
            } else if (y.k == K::Cls && y.a != kNone) {
              want.push_back(cls ? Cls(ClassOf(p)) : Inst(ClassOf(p)));
            } else if (y.k == K::NCls) {
              want.push_back(cls ? p : New({K::Named, y.a}));
            } else if (y.k == K::Cls && !y.args.empty()) {
              want.push_back(cls ? p : y.args[0]);
            } else {
              open = true;
            }
          });
        };
        const EH what = Arg(cond, 1);
        if (what && E(what).kind == ExprKind::Binary && Name(what) == "|") {
          Each(TypeExpr(what), [&](T p) {
            if (Y(p).k == K::Inst) want.push_back(cls ? Cls(ClassOf(p)) : p);
            else if (p == tNone) want.push_back(p);
            else open = true;
          });
        } else {
          add(TypeOfExpr(what));
        }
        if (want.empty()) return truth ? tUnk : t;
        std::vector<T> v;
        if (truth) {
          for (T w : want) {
            bool any = false;
            Each(t, [&](T p) {
              if (Bad(p)) return;
              if (Assignable(p, w) == Tri::Yes) v.push_back(p), any = true;
              else if (Assignable(w, p) == Tri::Yes) {
                // list[int] | str: isinstance(x, list) keeps the arguments
                v.push_back(w), any = true;
              }
            });
            if (!any) {
              const bool only = !Bad(t) && Y(t).k == K::Union && std::none_of(Y(t).args.begin(), Y(t).args.end(), [&](T p) { return Bad(p); });
              if (!only || want.size() == 1) v.push_back(w);
            }
          }
          if (open) v.push_back(tUnk);
          return v.empty() ? original : Union(v);
        }
        if (open) return t;
        Each(t, [&](T p) {
          for (T w : want)
            if (!Bad(p) && Assignable(p, w) == Tri::Yes) return;
          v.push_back(p);
        });
        return v.empty() ? t : Union(v);
      }
      if (n == "callable" && SameRef(Arg(cond, 0), ref) && Y(t).k == K::Union) {
        std::vector<T> v;
        for (T p : std::vector<T>(Y(t).args)) {
          const bool c = Bad(p) || Assignable(p, New({K::Call, 0, 1, 0, {tUnk}})) != Tri::No;
          if (c == truth || Bad(p)) v.push_back(p);
        }
        return v.empty() ? t : Union(v);
      }
      // def is_x(v) -> TypeGuard[X]
      if (truth && SameRef(Arg(cond, 0), ref)) {
        T is = 0;
        Each(TypeOfExpr(f), [&](T p) {
          for (T one : Y(p).k == K::Over ? Y(p).args : std::vector<T>{p}) {
            if (is || Y(one).k != K::Func) continue;
            const DH d{Y(one).a, Y(one).b};
            const NH r = D(d).type ? TypeOf(d) : NH();
            if (!r || (N(r).kind != TypeKind::Name && N(r).kind != TypeKind::Qualified) || !N(r).args.count) continue;
            std::vector<Ent> e;
            TypeEnts(r, e);
            if (!e.empty() && SpecialOf(e[0], nullptr) == Sp::TypeGuard) is = TypeArg(Sub(r, U(r).lists[N(r).args.first]));
          }
        });
        if (is && !Open(is) && !Bad(is)) return is;
      }
      return t;
    }
    default: return t;
  }
}

T Ctx::Narrow(EH ref, T t, int64_t since) {
  const Body& b = *files[ref.f].body;
  const Unit& u = *b.u;
  const Expr& x = u.exprs[ref.id];
  if (x.span.empty()) return t;
  EH root = ref;
  while (root && (E(root).kind == ExprKind::Member || E(root).kind == ExprKind::Index)) root = Sub(root, E(root).a);
  if (!root || E(root).kind != ExprKind::Name || Stop()) return t;
  const uint32_t pos = x.span.pos;
  const Atom rootName = E(root).name;
  const DeclId fn = b.ScopeAt(pos);
  const Span whole = fn == kNone ? Span{0, kNone} : u.decls[fn].body;
  const uint64_t key = ref.key() | 1ull << 63;
  if (since < 0 && !narrowing_.insert(key).second) return t;
  const auto w1 = b.Writes(rootName), w2 = x.kind == ExprKind::Member ? b.Writes(x.name) : std::span<const std::pair<Atom, Write>>();
  auto written = [&](uint32_t from, uint32_t to) {
    for (auto& [_, w] : w1)
      if (since < 0 && w.pos >= from && w.pos < to && u.exprs[w.target].kind == ExprKind::Name && EndOf({ref.f, w.value}) < to) return true;
    if (x.kind == ExprKind::Member)
      for (auto& [_, w] : w2)
        if (w.pos >= from && w.pos < to && SameRef({ref.f, w.target}, ref)) return true;
    return false;
  };
  // self.x = value, further up in the same block: what it is now
  if (x.kind == ExprKind::Member) {
    const Write* last = nullptr;
    for (auto& [_, w] : w2)
      if (w.pos < pos && whole.has(w.pos) && w.value && SameRef({ref.f, w.target}, ref)) last = &w;
    if (last && (E({ref.f, last->value}).span.empty() || E({ref.f, last->value}).span.end() <= pos)) {
      bool same = !written(last->pos + 1, pos);
      for (auto it = std::lower_bound(b.guards.begin(), b.guards.end(), whole.pos, [&](ExprId g, uint32_t p) { return u.exprs[g].span.pos < p; });
           same && it != b.guards.end() && u.exprs[*it].span.pos <= last->pos; ++it)
        if (Kind(u, *it).k != Gu::Rest && u.exprs[*it].span.has(last->pos) && !u.exprs[*it].span.has(pos)) same = false;
      if (same) {
        const T v = TypeOfExpr({ref.f, last->value});
        if (!Bad(v) && (Bad(t) || Assignable(v, t) == Tri::Yes) && Y(v).k != K::Lit) t = v;
      }
    }
  }
  int n = 0;
  for (auto it = std::lower_bound(b.guards.begin(), b.guards.end(), whole.pos, [&](ExprId g, uint32_t p) { return u.exprs[g].span.pos < p; });
       it != b.guards.end() && u.exprs[*it].span.pos <= pos; ++it) {
    const Expr& g = u.exprs[*it];
    if (!g.a || g.lit == lang::Lit::None || !g.span.has(pos) || (int64_t)u.exprs[g.a].span.end() < since) continue;
    // does the condition speak of it at all?
    const std::string_view text = std::string_view(*b.text).substr(u.exprs[g.a].span.pos, u.exprs[g.a].span.len);
    if (text.find(u.atoms[rootName]) == text.npos || ++n > 64) continue;
    const uint32_t from = std::max(g.span.pos, u.exprs[g.a].span.end());
    if (written(std::min(from, pos), pos)) continue;
    t = NarrowBy(ref, t, {ref.f, g.a}, g.lit == lang::Lit::Bool, 0);
  }
  // a and a.b, a.b if a else c, [a.b for a in c if a]
  ExprId at = ref.id;
  for (int i = 0; i < 64; i++) {
    const uint32_t o = b.owner[at];
    if ((o & Body::Mask) != Body::Child) break;
    const ExprId p = o & ~Body::Mask;
    const Expr& y = u.exprs[p];
    if (y.kind == ExprKind::Binary && y.op == Op::Logical && y.b == at) t = NarrowBy(ref, t, {ref.f, y.a}, u.atoms[y.name] == "and", 0);
    else if (y.kind == ExprKind::Cond && y.a && y.a != at) t = NarrowBy(ref, t, {ref.f, y.a}, y.b == at, 0);
    else if (y.kind == ExprKind::Array && y.b && y.b != at) {
      const Expr& f = u.exprs[y.b];
      for (uint32_t k = 1; k < f.args.count; k++)
        if (const ExprId c = u.lists[f.args.first + k]) t = NarrowBy(ref, t, {ref.f, c}, true, 0);
    } else if (y.kind == ExprKind::Other && !y.a && y.name && u.atoms[y.name] == "for") {
      for (uint32_t k = 1; k < y.args.count; k++) {
        const ExprId c = u.lists[y.args.first + k];
        if (c == at) break;
        if (c) t = NarrowBy(ref, t, {ref.f, c}, true, 0);
      }
    }
    at = p;
  }
  if (since < 0) narrowing_.erase(key);
  return t;
}

}  // namespace lang::py
