// Python resolver: members of values and classes.
#include "ctx.h"

namespace lang::py {

// What a class itself has under that name. instance: also what is only assigned to self.
bool Ctx::Own(DH cls, std::string_view name, std::vector<Ent>& out, bool instance) {
  if (D(cls).kind != DeclKind::Class) {  // P = namedtuple(..)
    for (const auto& f : Class(cls).fields)
      if (f.name == name) return Add(out, Ent{{}, 0, f.at, f.place}), true;
    return false;
  }
  const Info& i = I(cls);
  const DeclId id = cls.id & ~kBody;
  const size_t was = out.size();
  const Atom a = i.Find(name);
  if (a) {
    size_t implicit = 0;
    for (DeclId d : i.Named(id, a)) {
      const Decl& x = i.u->decls[d];
      if (x.kind == DeclKind::TypeParam || (x.kind == DeclKind::Local && !(x.visible.len >= i.u->decls[id].body.len))) continue;
      if (x.flags & F_Implicit) {
        implicit++;
        if (!instance) continue;
      }
      Add(out, Ent{{cls.f, d | (cls.id & kBody)}});
    }
    if (implicit && out.size() - was > implicit)  // the class says it too: that is where it is told
      out.erase(std::remove_if(out.begin() + was, out.end(), [&](const Ent& e) { return e.d && (D(e.d).flags & F_Implicit); }), out.end());
    for (uint32_t m : i.Imports(id, a)) Follow(cls.f, cls.id & kBody, m, out);
    Tidy(out);
  }
  if (out.size() == was)
    for (const auto& f : Class(cls).fields)
      if (f.name == name) return Add(out, Ent{{}, 0, f.at, f.place}), true;
  if (out.size() == was && instance && !i.pyi)  // __slots__ = ("x", ..)
    for (DeclId d : i.Named(id, i.Find("__slots__"))) {
      const DH b = ToBody({cls.f, d | (cls.id & kBody)});
      if (!b || !D(b).init) continue;
      const EH list{b.f, D(b).init};
      if (E(list).kind != ExprKind::Tuple && E(list).kind != ExprKind::Array) continue;
      for (uint32_t k = 0; k < E(list).args.count; k++)
        if (const EH s = Arg(list, k); s && E(s).kind == ExprKind::Literal && E(s).lit == lang::Lit::String && E(s).name && Name(s) == name)
          return Add(out, Ent{{}, 0, s, {E(s).span.pos + 1, (uint32_t)name.size()}}), true;
    }
  return out.size() > was;
}

T Ctx::Meta(DH cls) {
  const DH b = ToBody(cls);
  if (!b || D(b).kind != DeclKind::Class) return 0;
  const Unit& u = U(b);
  const Decl& x = D(b);
  const uint32_t from = x.nameSpan.end(), to = x.body.len ? x.body.pos : x.span.end();
  auto it = std::lower_bound(u.refs.begin(), u.refs.end(), from, [](const Ref& r, uint32_t p) { return r.span.pos < p; });
  for (; it != u.refs.end() && it->span.pos < to; ++it)
    if (it->kind == RefKind::Expr && u.exprs[it->id].kind == ExprKind::NamedArg && u.atoms[u.exprs[it->id].name] == "metaclass") {
      const T t = TypeOfExpr({b.f, u.exprs[it->id].a});
      return Y(t).k == K::Cls && Y(t).a != kNone ? Inst(ClassOf(t)) : tUnk;
    }
  return 0;
}

Tri Ctx::Member(T t, std::string_view name, std::vector<Found>& out, int depth) {
  if (name.empty() || depth > 8 || Stop() || Deep()) return Tri::Maybe;
  if (name[0] == 1) name = name.substr(1);
  const Ty y = Y(t);
  auto inClass = [&](T inst, bool instance, bool meta) -> Tri {
    const DH d = ClassOf(inst);
    ClassInfo& c = Class(d);
    const Env env = ClassEnv(inst);
    bool open = c.open, had = false;
    for (T m : std::vector<T>(c.mro)) {
      if (Y(m).k != K::Inst) {
        open = true;
        continue;
      }
      std::vector<Ent> e;
      if (!Own(ClassOf(m), name, e, instance)) continue;
      const T owner = Subst(m, env);
      // self.x = ..: a base class may have declared it
      const bool told = std::any_of(e.begin(), e.end(), [&](const Ent& x) { return !x.d || !IsVar(x.d) || D(x.d).type; });
      if (had && !told) continue;
      if (had) out.clear();
      for (const Ent& x : e) out.push_back({x, owner, meta});
      if (told || !instance || !(D(e[0].d).flags & F_Implicit)) return Tri::Yes;
      had = true;
    }
    if (had) return Tri::Yes;
    return open ? Tri::Maybe : Tri::No;
  };
  auto dynamic = [&](T inst) {  // __getattr__
    std::vector<Ent> e;
    for (T m : std::vector<T>(Class(ClassOf(inst)).mro))
      if (Y(m).k == K::Inst && !IsBuiltin(m, "object") && (Own(ClassOf(m), "__getattr__", e, false) || Own(ClassOf(m), "__getattribute__", e, false))) return true;
    return false;
  };
  switch (y.k) {
    case K::Union: {
      size_t yes = 0, maybe = 0;
      for (T p : y.args) {
        if (p == tNone) continue;
        std::vector<Found> v;
        const Tri r = Member(p, name, v, depth + 1);
        if (r == Tri::Yes) {
          yes++;
          for (const Found& f : v)
            if (std::none_of(out.begin(), out.end(), [&](const Found& o) { return o.e == f.e; })) out.push_back(f);
        } else if (r == Tri::Maybe) {
          maybe++;
        }
      }
      if (!yes && !maybe && std::find(y.args.begin(), y.args.end(), tNone) != y.args.end()) return Member(tNone, name, out, depth + 1);
      return yes ? Tri::Yes : maybe ? Tri::Maybe : Tri::No;
    }
    case K::Inst: {
      const Tri r = inClass(t, true, false);
      return r == Tri::No && dynamic(t) ? Tri::Maybe : r;
    }
    case K::Cls: {
      if (y.a == kNone) {
        T b = y.args.empty() ? 0 : AsClass(y.args[0]);
        if (!b) b = Builtin("object");
        return b && Y(b).k == K::Inst ? std::max(Tri::Maybe, Member(New({K::Cls, Y(b).a, Y(b).b, 0, Y(b).args}), name, out, depth + 1)) : Tri::Maybe;
      }
      const T inst = Inst(ClassOf(t), y.args);
      Tri r = Tri::No;
      const bool fromMeta = name == "__call__" || name == "mro" || name == "__name__" || name == "__mro__" || name == "__bases__" || name == "__subclasses__" || name == "__qualname__" ||
                            (Class(ClassOf(t)).isEnum && (name == "__iter__" || name == "__members__" || name == "__len__" || name == "__getitem__"));
      if (!fromMeta) r = inClass(inst, false, false);
      if (r != Tri::Yes || (!out.empty() && IsBuiltin(out[0].owner, "object") && name != "__init__" && name != "__new__")) {
        // the class of the class
        const std::vector<Found> kept = out;
        T meta = 0;
        for (T m : std::vector<T>(Class(ClassOf(t)).mro))
          if (Y(m).k == K::Inst && ClassOf(m).f != builtins_) {
            meta = Meta(ClassOf(m));
            if (meta) break;
          }
        if (meta && Bad(meta)) return r == Tri::Yes ? r : Tri::Maybe;
        if (!meta) meta = Builtin("type");
        if (Y(meta).k != K::Inst) return r == Tri::Yes ? r : Tri::Maybe;
        out.clear();
        const Tri s = inClass(meta, true, true);
        if (s != Tri::Yes || (!kept.empty() && IsBuiltin(out[0].owner, "object"))) {
          out = kept;
          if (r != Tri::Yes) r = std::max(r, s);
          if (r == Tri::No && dynamic(meta)) r = Tri::Maybe;
        } else {
          r = s;
        }
      }
      if (r == Tri::No && fromMeta) r = inClass(inst, false, false);
      return r;
    }
    case K::Mod: {
      std::vector<Ent> e;
      Export(y.a, name, e);
      Tidy(e);
      for (const Ent& x : e) out.push_back({x, 0});
      if (!e.empty()) return Tri::Yes;
      const T m = AsClass(t);
      if (m && name != "__getattr__" && Member(m, name, out, depth + 1) == Tri::Yes) return Tri::Yes;
      return Tri::Maybe;
    }
    case K::Super: {
      const T obj = y.args[0];
      const DH from = ClassOf(y.args[1]);
      const DH d = ClassOf(obj);
      if (!d) return Tri::Maybe;
      ClassInfo& c = Class(d);
      bool behind = false, open = c.open;
      for (T m : std::vector<T>(c.mro)) {
        if (Y(m).k != K::Inst) {
          open = true;
          continue;
        }
        if (!behind) {
          behind = ClassOf(m) == from;
          continue;
        }
        std::vector<Ent> e;
        if (!Own(ClassOf(m), name, e, true)) continue;
        if (open && IsBuiltin(m, "object")) return Tri::Maybe;
        const T owner = Subst(m, ClassEnv(obj));
        for (const Ent& x : e) out.push_back({x, owner});
        return Tri::Yes;
      }
      return Tri::Maybe;
    }
    case K::Unk: case K::Any: case K::Never: case K::Self: case K::NCls: return Tri::Maybe;
    case K::Named: {
      const T b = Builtin(string(Str(y.a)).c_str());
      return Y(b).k == K::Inst ? Member(b, name, out, depth + 1) : Tri::Maybe;
    }
    default: {
      const T c = AsClass(t);
      if (!c && y.k == K::TVar) return std::max(Tri::Maybe, Member(Builtin("object"), name, out, depth + 1));
      if (!c || c == t) return Tri::Maybe;
      return Y(c).k == K::Union || Y(c).k == K::Inst ? Member(c, name, out, depth + 1) : Tri::Maybe;
    }
  }
}

T Ctx::FoundType(const Found& f, T obj) {
  if (f.e.mod) return New({K::Mod, f.e.mod});
  if (f.e.at) {
    for (const auto& x : Class(ClassOf(f.owner)).fields)
      if (x.at == f.e.at && x.place.pos == f.e.place.pos) return FieldType(Class(ClassOf(f.owner)), x);
    return tUnk;
  }
  const DH d = f.e.d;
  if (!f.owner) return DeclType(d);
  const Env env = ClassEnv(f.owner);
  const Ty o = Y(obj);
  if (o.k == K::Super) obj = o.args[0];
  const bool viaClass = Y(obj).k == K::Cls && !f.meta;
  T self = viaClass || (f.meta && Y(obj).k == K::Cls) ? (Y(obj).a == kNone ? (Y(obj).args.empty() ? tUnk : Y(obj).args[0]) : Inst(ClassOf(obj), Y(obj).args)) : obj;
  if (Y(self).k == K::Lit || Y(self).k == K::Tup || Y(self).k == K::Gen || Y(self).k == K::Coro) self = AsClass(self) ? AsClass(self) : self;
  const Decl& x = D(d);
  auto bind = [&](T fn, uint32_t flags, std::string_view name) {
    const Ty y = Y(fn);
    if (y.k != K::Func) return fn;
    const bool cm = (flags & F_Static) && (flags & F_Ref), sm = (flags & F_Static) && !cm;
    const bool implicit = name == "__new__" || name == "__init_subclass__" || name == "__class_getitem__";
    Ty n = y;
    n.c = sm ? 0 : cm || (implicit && name != "__new__") ? 1 : viaClass || name == "__new__" ? 0 : 1;
    T first = f.meta ? obj : self;
    if (cm || implicit) first = Y(self).k == K::Inst ? New({K::Cls, Y(self).a, Y(self).b, 0, Y(self).args}) : obj;
    n.args = {first, f.owner};
    return New(std::move(n));
  };
  if (x.kind == DeclKind::Property) {
    if (viaClass) return Builtin("property");
    if (!(x.flags & F_Getter)) return tUnk;
    T r = Returns(d);
    if (Y(r).k == K::TVar || Open(r)) {
      Env e = env;
      const auto ps = Params(d);
      if (!ps.empty() && D(ps[0].d).type) Unify(Subst(Annotation(TypeOf(ps[0].d)), env), f.meta ? obj : self, e);
      return Subst(r, e, self, true);
    }
    return r;
  }
  if (IsFn(d)) {
    const T t = DeclType(d);
    if (Y(t).k == K::Over) {
      std::vector<T> v;
      for (T p : std::vector<T>(Y(t).args)) v.push_back(bind(p, D({Y(p).a, Y(p).b}).flags, Name(d)));
      return New({K::Over, 0, 0, 0, std::move(v)});
    }
    if (Y(t).k == K::Func) return bind(t, x.flags, Name(d));
    return Subst(t, env, self);
  }
  if (x.kind == DeclKind::Class) return Cls(d);
  T t = DeclType(d);
  if (IsVar(d) && !x.type) {
    // a base class may tell the type
    const T own = f.owner;
    if (Y(own).k == K::Inst && (Bad(t) || (x.flags & F_Implicit) || Y(t).k == K::Union)) {
      const auto& mro = Class(ClassOf(own)).mro;
      for (size_t i = 1; i < mro.size() && !Stop(); i++) {
        if (Y(mro[i]).k != K::Inst) continue;
        std::vector<Ent> e;
        if (!Own(ClassOf(mro[i]), Name(d), e, true)) continue;
        if (e[0].d && IsVar(e[0].d) && D(e[0].d).type) return Subst(Subst(DeclType(e[0].d), ClassEnv(mro[i])), env, self);
        if (e[0].d && D(e[0].d).kind != DeclKind::Property) break;
      }
    }
    // __radd__ = __add__
    if (!(x.flags & F_Implicit) && !viaClass) {
      if (Y(t).k == K::Func && !Y(t).c && Y(t).args.empty() && !D({Y(t).a, Y(t).b}).name) return t;
      if (Y(t).k == K::Func && !Y(t).c && Y(t).args.empty()) return bind(t, D({Y(t).a, Y(t).b}).flags, Name(DH{Y(t).a, Y(t).b}));
      if (Y(t).k == K::Over) {
        std::vector<T> v;
        for (T p : std::vector<T>(Y(t).args)) v.push_back(Y(p).k == K::Func && Y(p).args.empty() ? bind(p, D({Y(p).a, Y(p).b}).flags, Name(DH{Y(p).a, Y(p).b})) : p);
        return New({K::Over, 0, 0, 0, std::move(v)});
      }
    }
  }
  t = Subst(t, env, self);
  // descriptors
  if (Y(t).k == K::Inst && !(x.flags & F_Implicit) && ClassOf(t).f != builtins_) {
    std::vector<Found> g;
    if (Member(t, "__get__", g) == Tri::Yes) {
      std::vector<Argu> args(2);
      args[0].t = viaClass ? tNone : self;
      args[1].t = viaClass ? obj : Y(self).k == K::Inst ? New({K::Cls, Y(self).a, Y(self).b, 0, Y(self).args}) : tUnk;
      return CallWith(FoundType(g[0], t), args).ret;
    }
  }
  return t;
}

T Ctx::MemberType(T t, std::string_view name) {
  std::vector<T> v;
  bool all = true;
  Each(t, [&](T p) {
    if (p == tNone && Y(t).k == K::Union) return;
    std::vector<Found> f;
    if (Member(p, name, f) != Tri::Yes) {
      all = false;
      return;
    }
    const Found* pick = &f[0];
    for (const Found& k : f)
      if (k.e.d && D(k.e.d).kind == DeclKind::Property && (D(k.e.d).flags & F_Getter)) pick = &k;
    if (f.size() > 1 && f[0].e.d && IsFn(f[0].e.d) && D(f[0].e.d).kind != DeclKind::Property && !(D(f[0].e.d).flags & F_Partial)) pick = &f.back();
    if (f.size() > 1 && !f[0].owner) {  // a module's: try: import a / except ImportError: a = None
      std::vector<T> w;
      for (const Found& k : f) {
        if (k.e.d && IsFn(k.e.d) && (D(k.e.d).flags & F_Partial) && !w.empty()) continue;
        w.push_back(FoundType(k, p));
      }
      v.push_back(Union(w));
      return;
    }
    v.push_back(FoundType(*pick, p));
  });
  if (!all || v.empty()) v.push_back(tUnk);
  return Union(v);
}

void Ctx::Members(T t, std::vector<std::pair<string, Found>>& out) {
  Each(t, [&](T p) {
    if ((p == tNone && Y(t).k == K::Union) || Stop()) return;
    const Ty y = Y(p);
    if (y.k == K::Mod) {
      std::vector<std::pair<string, Ent>> v;
      Exports(y.a, v, false, 0, true);
      for (auto& [n, e] : v) out.push_back({n, {e, 0}});
      return;
    }
    T c = y.k == K::Cls && y.a != kNone ? Inst(ClassOf(p), y.args) : y.k == K::Super ? y.args[0] : AsClass(p);
    const bool instance = y.k != K::Cls;
    if (y.k == K::Named) c = Builtin(string(Str(y.a)).c_str());
    if (y.k == K::Super && c && Y(c).k == K::Cls) c = Inst(ClassOf(c), Y(c).args);
    if (!c) return;
    if (Y(c).k == K::Union) return Members(c, out);
    if (Y(c).k != K::Inst) return;
    bool behind = y.k != K::Super;
    auto add = [&](T cls) {
      for (T m : std::vector<T>(Class(ClassOf(cls)).mro)) {
        if (Y(m).k != K::Inst || Stop()) continue;
        const DH d = ClassOf(m);
        if (!behind) {
          behind = d == ClassOf(y.args[1]);
          continue;
        }
        const T owner = Subst(m, ClassEnv(cls));
        const Info& i = I(d);
        if (D(d).kind == DeclKind::Class) {
          for (DeclId k : i.Kids(d.id & ~kBody)) {
            const Decl& x = i.u->decls[k];
            if (!x.name || x.kind == DeclKind::TypeParam || x.kind == DeclKind::Local || (!instance && (x.flags & F_Implicit))) continue;
            out.push_back({i.u->atoms[x.name], {Ent{{d.f, k | (d.id & kBody)}}, owner}});
          }
        }
        for (const auto& f : Class(d).fields) out.push_back({f.name, {Ent{{}, 0, f.at, f.place}, owner}});
      }
    };
    add(c);
    if (y.k == K::Cls)
      if (const T m = Builtin("type"); Y(m).k == K::Inst) add(m);
  });
}

// `member` is one of a value that nothing is known about: the members of that name in the classes of the workspace that
// have the other names used of the same value too. One alone is only given when there is more than its name to say so.
void Ctx::Guess(EH member, std::vector<Ent>& out) {
  const Expr x = E(member);
  const string name(Name(member));
  if (!x.a || name.size() < 3 || name.starts_with("__")) return;
  const EH obj = Sub(member, x.a);
  EH root = obj;
  while (root && (E(root).kind == ExprKind::Member || E(root).kind == ExprKind::Call || E(root).kind == ExprKind::Index)) root = Sub(root, E(root).a);
  if (root && E(root).kind == ExprKind::Name) {  // of a package that is not there: nothing of the workspace
    std::vector<Ent> v;
    std::vector<uint32_t> im;
    Lookup(root.f, true, Name(root), E(root).nameSpan.pos, v, nullptr, &im);
    if (!im.empty() || (!v.empty() && v[0].mod)) return;
  }
  for (const char* c : {"str", "list", "dict", "set", "bytes", "tuple", "int"}) {
    std::vector<Found> f;
    if (Member(Builtin(c), name, f) == Tri::Yes) return;
  }
  // what else is asked of it here
  const Body& b = *files[member.f].body;
  const Unit& u = *b.u;
  const DeclId fn = FnAt(member.f, x.span.pos);
  const Span whole = fn == kNone ? Span{0, kNone} : u.decls[fn].body;
  std::vector<string> also;
  if (E(obj).kind == ExprKind::Name || E(obj).kind == ExprKind::Member) {
    auto it = std::lower_bound(u.refs.begin(), u.refs.end(), whole.pos, [](const Ref& r, uint32_t p) { return r.span.pos < p; });
    for (int n = 0; it != u.refs.end() && it->span.pos < whole.end() && also.size() < 12 && n < 20000; ++it, n++) {
      if (it->kind != RefKind::Expr) continue;
      const Expr& y = u.exprs[it->id];
      if (y.kind != ExprKind::Member || !y.a || y.name == x.name || u.exprs[y.a].kind != E(obj).kind || u.exprs[y.a].name != E(obj).name) continue;
      if (!SameRef({member.f, y.a}, obj)) continue;
      const string& w = u.atoms[y.name];
      if (std::find(also.begin(), also.end(), w) == also.end()) also.push_back(w);
    }
  }
  std::vector<DeclRef> v;
  ws.DeclsNamed(name, ws.FrontendOf(files[member.f].id), v, 200);
  if (v.size() >= 200) return;
  std::vector<Ent> found;
  for (const DeclRef& r : v) {
    if (Stop()) return;
    const uint32_t f = FileOf(r.file);
    if (f == kNone || r.decl >= files[f].stub->u->decls.size()) continue;
    const DH d{f, r.decl}, c = Parent(d);
    if (!c || D(c).kind != DeclKind::Class || D(d).kind == DeclKind::Class) continue;
    bool fits = true;
    for (const string& w : also) {
      std::vector<Found> m;
      if (Member(Inst(c), w, m) == Tri::No) {
        fits = false;
        break;
      }
    }
    if (fits) Add(found, Ent{d});
    if (found.size() > 12) return;
  }
  if (found.size() == 1 && also.empty()) return;
  if (found.size() == 1) {
    // the others have to be there for certain
    std::vector<Found> m;
    size_t sure = 0;
    for (const string& w : also) sure += (m.clear(), Member(Inst(Parent(found[0].d)), w, m) == Tri::Yes);
    if (sure < 2) return;
  }
  Tidy(found);
  for (const Ent& e : found) Add(out, e);
}

}  // namespace lang::py
