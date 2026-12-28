// The resolver: what types have (see check.h).
#include "check.h"
#include "keys.h"

namespace lang::ts {

namespace {
bool Member(DeclKind k) {
  return k == DeclKind::Field || k == DeclKind::Property || k == DeclKind::Method || k == DeclKind::EnumMember;
}
void Put(std::vector<Prop>& out, Prop p) {
  for (auto& q : out)
    if (q.sym && q.sym == p.sym && q.env == p.env && q.type == p.type) return;
  out.push_back(std::move(p));
}
}  // namespace

// The members a declaration itself has: `name`, or all of them when it is empty. One symbol per name.
bool Ctx::OwnMembers(DH d, bool statics, std::string_view name, std::vector<S>& out) {
  const Info& in = I(d);
  const uint32_t bit = d.id & kBody;
  const bool type = D(d).kind == DeclKind::Class || D(d).kind == DeclKind::Function;
  const size_t before = out.size();
  auto one = [&](DeclId k) {
    const Decl& x = in.u->decls[k];
    if (!Member(x.kind) || !x.name || (type && !!(x.flags & F_Static) != statics)) return;
    const S s = SymOf({d.f, k | bit});
    if (std::find(out.begin() + before, out.end(), s) == out.end()) out.push_back(s);
  };
  if (!name.empty()) {
    const Atom a = in.Find(name);
    if (a)
      for (DeclId k : in.Named(d.id & ~kBody, a)) one(k);
  } else {
    for (DeclId k : in.Kids(d.id & ~kBody)) one(k);
  }
  if (in.js && type && !statics)  // Foo.prototype = { .. }
    if (const Atom a = in.Find("prototype"))
      for (DeclId k : in.Named(d.id & ~kBody, a))
        for (DeclId o : in.Kids(k))
          if (in.u->decls[o].kind == DeclKind::Object) OwnMembers({d.f, o | bit}, false, name, out);
  return out.size() > before;
}

// Is it a field only made by "this.x = v"?
bool Ctx::AssignedOnly(S s) {
  for (DH d : syms[s].d)
    if (D(d).kind != DeclKind::Field || !(D(d).flags & F_Implicit) || D(d).type) return false;
  return true;
}

// { .. } without a spread: what it does not have is undefined.
bool Ctx::IsLiteralObject(T t) {
  const Ty& y = Y(t);
  if (y.k != K::Obj || (D({y.a, y.b}).flags & F_NoBody) || files[y.a].stub->dts) return false;
  std::vector<EH> spreads;
  ObjectParts({y.a, y.b}, spreads);
  return spreads.empty();
}

// module.exports = f; module.exports.x = v: x is a member of f too.
void Ctx::Exported(S s, std::string_view name, std::vector<Prop>& out) {
  if (!s || syms[s].d.empty()) return;
  const uint32_t f = First(s).f;
  const Info& in = *files[f].stub;
  if (!in.js || !in.module || s != Whole(ModSym(files[f].id))) return;
  auto one = [&](DeclId k) {
    const Decl& x = in.u->decls[k];
    if (!(x.flags & F_Exported) || !(x.flags & F_Implicit) || x.kind != DeclKind::Variable || in.u->atoms[x.name] == "export=") return;
    Prop p;
    p.sym = SymOf({f, k}), p.name = in.u->atoms[x.name];
    Put(out, p);
  };
  if (name.empty())
    for (DeclId k : in.Kids(kNone)) one(k);
  else if (const Atom a = in.Find(name))
    for (DeclId k : in.Named(kNone, a)) one(k);
  else
    return;
  for (uint32_t i = 0; i < in.u->imports.size(); i++) {  // module.exports.x = y
    const Import& m = in.u->imports[i];
    if ((m.kind != ImportKind::ExportName && m.kind != ImportKind::Reexport) || !m.alias || m.scope != kNone) continue;
    const std::string_view to = in.u->atoms[m.alias];
    if (to == "export=" || (!name.empty() && to != name)) continue;
    Prop p;
    p.sym = Import1(f, false, i, mValue), p.name = to;
    if (p.sym) Put(out, p);
  }
}

void Ctx::Expando(T fn, std::string_view name, std::vector<Prop>& out) {
  const Ty y = Y(fn);
  std::vector<DH> of;
  if (y.k == K::Fn || y.k == K::Obj) {
    if (y.k == K::Obj && !files[y.a].stub->js) return;
    const DH b = ToBody({y.a, y.b});
    if (!b || files[b.f].stub->dts) return;
    const bool empty = files[b.f].body->Kids(b.id & ~kBody).empty();
    const Body& body = *files[b.f].body;
    const ExprId x = body.ExprOf(b.id & ~kBody);
    if (!x) return;
    uint32_t o = body.owner[x];
    for (ExprId e = x; (o & Body::Mask) == Body::Child && body.u->exprs[o & ~Body::Mask].kind == ExprKind::Assign && body.u->exprs[o & ~Body::Mask].b == e;) {
      e = o & ~Body::Mask, o = body.owner[e];
      const Expr& l = body.u->exprs[body.u->exprs[e].a];
      if (body.js && l.kind == ExprKind::Member && l.name && body.u->atoms[l.name] == "exports") {
        Exported(Whole(ModSym(files[b.f].id)), name, out);
        if (!name.empty() && !out.empty()) return;
      }
    }
    const uint32_t v = o & ~Body::Mask;
    if ((o & Body::Mask) != Body::Init || (body.u->decls[v].kind != DeclKind::Local && body.u->decls[v].kind != DeclKind::Variable) || (!(body.u->decls[v].flags & F_Readonly) && !body.js)) return;
    if (y.k == K::Obj && !empty) return Exported(SymOf(FromBody(b.f, v)), name, out);  // only {} is a place to put things
    of.push_back(FromBody(b.f, v));
  } else if (y.k == K::Val) {
    for (DH d : syms[y.a].d)
      if (D(d).kind == DeclKind::Function) of.push_back(d);
  }
  if (of.empty() || files[of[0].f].stub->dts || !BodyOf(of[0].f)) return;
  const DH d = of[0];
  const Body& body = *files[d.f].body;
  const S s = SymOf(d);
  auto add = [&](const std::vector<ExprId>& w) {
    Prop p;
    std::vector<T> v;
    int n = 0;
    for (ExprId e : w) {
      const Expr& m = body.u->exprs[e];
      if (m.kind != ExprKind::Member || !m.a || ++n > 40) continue;
      const Expr& l = body.u->exprs[m.a];
      if (l.kind == ExprKind::Member) {  // module.exports.a.b = v, exports.a.b = v
        if (!body.js || !l.a) continue;
        const Expr& r = body.u->exprs[l.a];
        const bool own = r.kind == ExprKind::Name ? body.u->atoms[r.name] == "exports"
                                                  : r.kind == ExprKind::Member && r.a && body.u->atoms[r.name] == "exports" && body.u->exprs[r.a].kind == ExprKind::Name && body.u->atoms[body.u->exprs[r.a].name] == "module";
        if (!own || Export(ModSym(files[d.f].id), body.u->atoms[l.name], mValue) != s) continue;
      } else if (l.kind != ExprKind::Name || body.u->atoms[l.name] != Name(d) || Lookup(d.f, true, Name(d), l.span.pos, mValue).sym != s) {
        continue;
      }
      const uint32_t o = body.owner[e];
      if ((o & Body::Mask) != Body::Child) continue;
      const Expr& a = body.u->exprs[o & ~Body::Mask];
      if (a.kind != ExprKind::Assign || a.a != e || !a.b) continue;
      if (!p.at) p.at = {d.f, e}, p.name = body.u->atoms[m.name];
      v.push_back(Widen(TypeOfExpr({d.f, a.b})));
    }
    if (!p.at) return;
    p.type = Subst(Union(std::move(v), true), y.c), p.hasType = true;
    out.push_back(std::move(p));
  };
  if (Exported(s, name, out); !name.empty() && !out.empty()) return;
  if (!name.empty()) {
    if (const Atom a = body.Find(name))
      if (auto it = body.writes.find(a); it != body.writes.end()) add(it->second);
    return;
  }
  std::vector<std::pair<ExprId, Atom>> order;
  for (auto& [a, w] : body.writes)
    if (!w.empty()) order.push_back({w[0], a});
  std::sort(order.begin(), order.end());
  for (auto& [e, a] : order) add(body.writes.find(a)->second);
}

std::vector<T> Ctx::EnumKeys(T t) {
  std::vector<T> r;
  for (T a : Y(t).k == K::Union ? std::vector<T>(Y(t).args) : std::vector<T>{t}) {
    if (Y(a).k == K::EnumLit) r.push_back(a);
    if (Y(a).k == K::Enum)
      for (DH d : std::vector<DH>(syms[Y(a).a].d))
        for (DeclId k : Kids(d)) r.push_back(EnumLitType(Canon({d.f, k | (d.id & kBody)})));
  }
  return r;
}

T Ctx::EnumValue(DH d) {
  const DH b = ToBody(d);
  if (!b) return tErr;
  auto value = [&](EH e) {
    const T t = Regular(TypeOfExpr(e));
    return Y(t).k == K::StrLit || Y(t).k == K::NumLit ? t : Y(t).k == K::EnumLit ? EnumValue(First(Y(t).a)) : tErr;
  };
  if (Deep() || Stop()) return tErr;
  if (D(b).init) return value({b.f, D(b).init});
  long long n = 0;
  for (DeclId k : files[b.f].body->Kids(Parent(b).id & ~kBody)) {
    const DH o{b.f, k | kBody};
    if (D(o).init) {
      const T v = value({b.f, D(o).init});
      if (Y(v).k != K::NumLit) return tErr;
      n = atoll(strs[Y(v).a].c_str());
    }
    if (o == b) return Lit(K::NumLit, std::to_string(n));
    n++;
  }
  return tErr;
}

bool Ctx::ComputedName(DH d, string& out) {
  const string n(Name(d));
  if (n.size() < 3 || n[0] != '[' || n.starts_with("[Symbol.") || Deep()) return false;
  size_t i = 1;
  auto word = [&] {
    const size_t a = i;
    while (i < n.size() && (isalnum((uint8_t)n[i]) || n[i] == '_' || n[i] == '$' || (uint8_t)n[i] >= 0x80)) i++;
    return std::string_view(n).substr(a, i - a);
  };
  const std::string_view first = word();
  if (first.empty() || (first[0] >= '0' && first[0] <= '9')) return false;
  const S s = Lookup(d.f, d.id & kBody, first, D(d).span.pos, mValue).sym;
  if (!s) return false;
  T t = TypeOfSym(s);
  while (i < n.size() && n[i] == '.') {
    i++;
    t = PropType(t, word());
  }
  if (i + 1 != n.size() || n[i] != ']') return false;
  t = Regular(Eval(t));
  if (Y(t).k == K::EnumLit) t = EnumValue(First(Y(t).a));
  if (Y(t).k != K::StrLit && Y(t).k != K::NumLit) return false;
  return out = strs[Y(t).a], true;
}

Tri Ctx::FunctionProp(bool ctor, std::string_view name, std::vector<Prop>& out, int depth, T recv) {
  if (strictNull || Opt(home).strict) {
    const Tri r = GetProp(GlobalRef(home, ctor ? "NewableFunction" : "CallableFunction"), name, out, depth + 1, recv);
    if (r == Tri::Yes) return r;
  }
  return GetProp(GlobalRef(home, "Function"), name, out, depth + 1, recv);
}

Tri Ctx::GetProp(T t0, std::string_view name, std::vector<Prop>& out, int depth, T recv) {
  if (depth > 40 || Stop() || Deep() || name.empty()) return Tri::Maybe;
  const T t = Eval(t0);
  const Ty& y = Y(t);
  if (!recv) recv = t;
  switch (y.k) {
    case K::Err: case K::Any: case K::Lazy: return Tri::Maybe;
    case K::Global: {
      Prop p;
      p.sym = Global(home, name, mValue), p.name = name;
      if (!p.sym) return Tri::Maybe;  // what a script of the workspace may put there is not known
      Put(out, p);
      return Tri::Yes;
    }
    case K::Unknown: case K::Never: case K::Void: case K::Undefined: case K::Null: return Tri::No;
    case K::Union: {
      Tri all = Tri::Yes;
      bool some = false, none = false;
      for (T a : std::vector<T>(y.args)) {
        const K k = Y(a).k;
        if (k == K::Undefined || k == K::Null || k == K::Void) continue;
        const Tri r = GetProp(a, name, out, depth + 1);
        if (r == Tri::No && IsLiteralObject(a)) {
          none = true;
          continue;
        }
        some = some || r == Tri::Yes;
        all = std::min(all, r == Tri::No ? Tri::Maybe : r);
      }
      if (none && some) {
        Prop p;
        p.type = tUndefined, p.hasType = true, p.name = name;
        out.push_back(std::move(p));
      }
      return some ? all : all == Tri::Yes ? Tri::No : out.empty() ? all : Tri::Maybe;
    }
    case K::Inter: {
      Tri best = Tri::No;
      bool object = false;
      for (T a : std::vector<T>(y.args)) {
        std::vector<Prop> p;
        const Tri r = GetProp(a, name, p, depth + 1, recv);
        // what every object has counts only when nothing else has it
        const bool base = !p.empty() && p[0].sym && IsLib(First(p[0].sym)) && Name(Parent(First(p[0].sym))) == "Object";
        if (r == Tri::Yes && base && best == Tri::Yes) continue;
        if (r == Tri::Yes && !base && object) out.clear(), object = false;
        if (r == Tri::Yes && base) object = true;
        for (auto& q : p) Put(out, q);
        best = std::max(best, r);
      }
      return best;
    }
    case K::Param: case K::This: case K::Idx: case K::Cond: case K::KeyOf: {
      const T a = Apparent(t);
      if (a == t || a == tUnknown) return GetProp(GlobalRef(home, "Object"), name, out, depth + 1, recv);
      return GetProp(a, name, out, depth + 1, recv);
    }
    case K::String: case K::Number: case K::Boolean: case K::BigInt: case K::Symbol: case K::StrLit: case K::NumLit: case K::BigLit:
    case K::BoolLit: case K::Tpl: case K::Enum: case K::EnumLit: case K::NonPrim: {
      const T a = Apparent(t);
      return a == t ? Tri::No : GetProp(a, name, out, depth + 1, recv);
    }
    case K::Arr: {
      const T e = y.a;
      const bool ro = y.b;
      return GetProp(GlobalRef(home, ro ? "ReadonlyArray" : "Array", {e}), name, out, depth + 1, recv);
    }
    case K::Tup: {
      if (isdigit((uint8_t)name[0])) {
        const size_t i = strtoul(string(name).c_str(), nullptr, 10);
        if (i < y.args.size() && !(y.list2[i] & kRest)) {
          Prop p;
          p.type = y.args[i], p.hasType = true, p.optional = y.list2[i] & kOptional, p.name = name;
          return out.push_back(p), Tri::Yes;
        }
      }
      const bool ro = y.b;
      const T e = IndexType(t, tNumber);
      return GetProp(GlobalRef(home, ro ? "ReadonlyArray" : "Array", {e}), name, out, depth + 1, recv);
    }
    case K::Fn: case K::FnType: {
      const bool ctor = y.k == K::FnType && U(NH{y.a, y.b}).atoms[N(NH{y.a, y.b}).name] == "new";
      const Tri r = FunctionProp(ctor, name, out, depth, recv);
      std::vector<Prop> more;
      if (r == Tri::No && y.k == K::Fn) Expando(t, name, more);
      for (auto& p : more) Put(out, std::move(p));
      return !more.empty() ? Tri::Yes : r;
    }
    case K::Ref: {
      const S s = y.a;
      const std::vector<T> args = y.args;
      for (DH d : std::vector<DH>(syms[s].d)) {
        const DeclKind k = D(d).kind;
        if (k != DeclKind::Class && k != DeclKind::Interface && k != DeclKind::Function) continue;
        std::vector<S> m;
        if (!OwnMembers(d, false, name, m)) continue;
        if (files[d.f].stub->js && HasBase(s) && AssignedOnly(m[0])) {  // this.x = v for an x that is inherited
          std::vector<T> up;
          Bases(s, args, up);
          bool found = false;
          for (T b : up) {
            std::vector<Prop> q;
            if (GetProp(b, name, q, depth + 1, recv) != Tri::Yes || q.empty() || (q[0].sym && (IsLib(First(q[0].sym)) || D(First(q[0].sym)).kind == DeclKind::Method))) continue;
            for (auto& x : q) Put(out, x);
            found = true;
          }
          if (found) return Tri::Yes;
        }
        Prop p;
        p.sym = m[0], p.env = Bind2(EnvOf(d, args), kThisKey, recv), p.name = name;
        return Put(out, p), Tri::Yes;
      }
      std::vector<T> bases;
      Bases(s, args, bases);
      bool maybe = false, object = false;
      std::vector<Prop> last;
      for (T b : bases) {
        std::vector<Prop> p;
        const Tri r = GetProp(b, name, p, depth + 1, recv);
        maybe = maybe || r == Tri::Maybe;
        if (r != Tri::Yes) continue;
        if (!p.empty() && p[0].sym && IsLib(First(p[0].sym)) && Name(Parent(First(p[0].sym))) == "Object") {
          last = p, object = true;
          continue;
        }
        for (auto& q : p) Put(out, q);
        return Tri::Yes;
      }
      if (maybe) return Tri::Maybe;
      if (object) {
        for (auto& q : last) Put(out, q);
        return Tri::Yes;
      }
      std::vector<Sig> sg;
      Sigs(t, false, sg);
      if (sg.empty()) Sigs(t, true, sg);
      if (!sg.empty()) {
        const Tri r = FunctionProp(false, name, out, depth, recv);
        if (r == Tri::Yes) return r;
      }
      if (!syms[s].d.empty() && IsLib(First(s)) && Name(First(s)) == "Object") return Tri::No;
      return GetProp(GlobalRef(home, "Object"), name, out, depth + 1, recv);
    }
    case K::Obj: {
      const DH d{y.a, y.b};
      const Env env = y.c;
      std::vector<S> m;
      if (OwnMembers(d, false, name, m)) {
        Prop p;
        p.sym = m[0], p.env = env, p.name = name;
        return Put(out, p), Tri::Yes;
      }
      if (name[0] != '[')
        for (DeclId k : Kids(d)) {
          const DH h{d.f, k | (d.id & kBody)};
          string n;
          if (!Name(h).starts_with("[") || !ComputedName(h, n) || n != name) continue;
          Prop p;
          p.sym = SymOf(Canon(h)), p.env = env, p.name = name;
          return Put(out, p), Tri::Yes;
        }
      std::vector<EH> spreads;
      ObjectParts(d, spreads);
      bool maybe = false;
      for (size_t i = spreads.size(); i-- > 0;) {
        std::vector<Prop> p;
        const Tri r = GetProp(NonNull(Subst(TypeOfExpr(spreads[i]), env)), name, p, depth + 1);
        if (r == Tri::Yes && !p.empty()) {
          if (p[0].sym && IsLib(First(p[0].sym)) && Name(Parent(First(p[0].sym))) == "Object") continue;
          for (auto& q : p) Put(out, q);
          return maybe ? Tri::Maybe : Tri::Yes;
        }
        if (r == Tri::Maybe) {
          for (auto& q : p) Put(out, q);
          maybe = true;
        }
      }
      if (maybe) return Tri::Maybe;
      if (y.k == K::Obj) {
        std::vector<Prop> more;
        Expando(t, name, more);
        for (auto& p : more) Put(out, std::move(p));
        if (!more.empty()) return Tri::Yes;
      }
      std::vector<Sig> sg;
      Sigs(t, false, sg);
      if (sg.empty()) Sigs(t, true, sg);
      if (!sg.empty())
        if (FunctionProp(false, name, out, depth, recv) == Tri::Yes) return Tri::Yes;
      return GetProp(GlobalRef(home, "Object"), name, out, depth + 1, recv);
    }
    case K::Val: {
      const S s = y.a;
      const Env env = y.c;
      if (syms[s].mod != kNone || !syms[s].amb.empty()) {
        const S m = Export(s, name, mValue);
        if (m) {
          Prop p;
          p.sym = m, p.name = name;
          return Put(out, p), Tri::Yes;
        }
        return Tri::No;
      }
      bool cls = false, fn = false, en = false;
      for (DH d : std::vector<DH>(syms[s].d)) {
        const DeclKind k = D(d).kind;
        cls = cls || k == DeclKind::Class, fn = fn || k == DeclKind::Function || k == DeclKind::Method, en = en || k == DeclKind::Enum;
        if (k != DeclKind::Class && k != DeclKind::Function) continue;
        std::vector<S> m;
        if (OwnMembers(d, true, name, m)) {
          Prop p;
          p.sym = m[0], p.env = env, p.name = name;
          return Put(out, p), Tri::Yes;
        }
      }
      if (const S m = InNamespace(s, name, mValue)) {
        Prop p;
        p.sym = m, p.name = name;
        return Put(out, p), Tri::Yes;
      }
      if ((cls || fn) && name == "prototype") {
        Prop p;
        std::vector<Prop> base;
        if (FunctionProp(cls, name, base, depth, recv) == Tri::Yes && !base.empty()) p.sym = base[0].sym;
        p.type = InstanceOf(s), p.hasType = true, p.name = name;
        return Put(out, p), Tri::Yes;
      }
      if (cls) {
        T base = 0;
        const S b = BaseClass(s, env, &base);
        if (b && b != s) return GetProp(TypeOfSym(b), name, out, depth + 1, recv);
        if (!Bad(base)) {
          const Tri r = GetProp(base, name, out, depth + 1, recv);
          if (r != Tri::No) return r;
        } else if (b == 0 && HasBase(s)) {
          return Tri::Maybe;
        }
      }
      if (cls || fn) {
        const Tri r = FunctionProp(cls, name, out, depth, recv);
        std::vector<Prop> more;
        if (r == Tri::No && fn) Expando(t, name, more);
        if (r == Tri::No && cls) Exported(s, name, more);
        for (auto& p : more) Put(out, std::move(p));
        return !more.empty() ? Tri::Yes : r;
      }
      return GetProp(GlobalRef(home, "Object"), name, out, depth + 1, recv);
    }
    case K::Map: {
      Prop p;
      const NH n{y.a, y.b};
      const Ty c = y;
      const T src = MapSource(n, c.c);
      if (N(n).args.count == 3) {  // renamed: they have to be made one after the other
        std::vector<Prop> all;
        Props(t, all, depth + 1);
        for (auto& q : all)
          if (q.name == name) return Put(out, q), Tri::Yes;
        return Tri::Maybe;
      }
      const NH keys = Sub(n, U(n).lists[N(n).args.first]);
      const T kt = Eval(TypeOfNode(keys, c.c));
      if (!Bad(src)) {
        std::vector<Prop> from;
        const Tri r = GetProp(src, name, from, depth + 1);
        if (r == Tri::Yes && !from.empty() && !(from[0].sym && IsLib(First(from[0].sym)) && Name(Parent(First(from[0].sym))) == "Object" && !IsObjectItself(src))) {
          const T k = Lit(K::StrLit, name);
          if (keys && N(keys).kind != TypeKind::KeyOf && Assignable(k, kt) == Tri::No) return Tri::No;
          for (auto& q : from)
            if (MapProp(c, &q, name, k, p)) Put(out, p);
          return Tri::Yes;
        }
        if (r == Tri::Maybe) return r;
      }
      if (Bad(kt)) return Tri::Maybe;
      const T k = Lit(K::StrLit, name);
      if (Y(kt).k == K::Param || Y(kt).k == K::Cond || Y(kt).k == K::Idx) return Tri::Maybe;
      for (T e : EnumKeys(kt))
        if (const T v = EnumValue(First(Y(e).a)); !Bad(v) && strs[Y(v).a] == name && MapProp(c, nullptr, name, e, p)) return Put(out, p), Tri::Yes;
      const bool index = kt == tString || (Y(kt).k == K::Union && std::find(Y(kt).args.begin(), Y(kt).args.end(), tString) != Y(kt).args.end());
      const Tri has = index ? Tri::No : Assignable(k, kt);
      if (has == Tri::Yes && MapProp(c, nullptr, name, k, p)) return Put(out, p), Tri::Yes;
      if (has == Tri::Maybe && Bad(src)) return has;
      return GetProp(GlobalRef(home, "Object"), name, out, depth + 1, recv);
    }
    case K::Rest: {
      for (T a : y.args)
        if (strs[Y(a).a] == name) return Tri::No;
      return GetProp(y.a, name, out, depth + 1);
    }
    case K::Attrs: {
      std::vector<Prop> all;
      Props(t, all, depth + 1);
      for (auto& p : all)
        if (p.name == name) return Put(out, p), Tri::Yes;
      return Tri::No;
    }
    default: return Tri::No;
  }
}

bool Ctx::IsObjectItself(T t) {
  const Ty& y = Y(t);
  return y.k == K::Ref && !syms[y.a].d.empty() && IsLib(First(y.a)) && Name(First(y.a)) == "Object";
}

// { [K in keyof X]: .. } or { [K in P]: .. } with P extends keyof X: X. tErr: it is not about the members of a type.
T Ctx::MapSource(NH n, Env env) {
  const NH keys = Sub(n, U(n).lists[N(n).args.first]);
  if (!keys) return tErr;
  if (N(keys).kind == TypeKind::KeyOf) return Res(TypeOfNode(Sub(keys, N(keys).a), env));
  if (N(keys).kind == TypeKind::Name && !N(keys).args.count) {
    const S s = TypeName(keys, mType);
    if (!s) return tErr;
    const DH d = First(s);
    if (D(d).kind != DeclKind::TypeParam || !D(d).bases.count) return tErr;
    const NH c{d.f, U(d).lists[D(d).bases.first] | (d.id & kBody)};
    if (c && N(c).kind == TypeKind::KeyOf) {
      const T t = Res(TypeOfNode(Sub(c, N(c).a), env));
      return t == tAny ? tErr : t;  // keyof any: any key
    }
  }
  return tErr;
}

bool Ctx::MapProp(const Ty& y, const Prop* from, std::string_view name, T key, Prop& out) {
  const NH n{y.a, y.b};
  const List l = N(n).args;
  const string how(U(n).atoms[N(n).name]);
  const NH val = Sub(n, U(n).lists[l.first + l.count - 1]);
  const DH k = MapKey(n);
  out = from ? *from : Prop();
  const Env env = Bind(y.c, k, key);
  out.name = name;
  if (l.count == 3) {
    const T as = Res(TypeOfNode(Sub(n, U(n).lists[l.first + 1]), env));
    if (Y(as).k != K::StrLit) return false;
    out.name = strs[Y(as).a];
  }
  if (how.find("-r") != how.npos) out.readonly = false;
  else if (how.find('r') != how.npos) out.readonly = true;
  else if (from && from->sym && (D(First(from->sym)).flags & F_Readonly)) out.readonly = true;
  const bool opt = from && (from->optional || (from->sym && !from->hasType && (D(First(from->sym)).flags & F_Optional)));
  if (how.find("-?") != how.npos) out.optional = false, out.strip = true;
  else if (how.find('?') != how.npos) out.optional = true;
  else out.optional = opt;
  // T[K] of the member itself: no need to look it up again
  out.type = TypeOfNode(val, env);
  if (out.strip) out.type = NonNull(out.type);
  out.hasType = true;
  return true;
}

void Ctx::Props(T t0, std::vector<Prop>& out, int depth, T recv) {
  if (depth > 30 || Stop() || Deep()) return;
  const T t = Eval(t0);
  const Ty y = Y(t);
  if (!recv) recv = t;
  std::unordered_set<string> have;
  for (auto& p : out) have.insert(p.name);
  auto put = [&](Prop p) {
    if (have.insert(p.name).second) out.push_back(std::move(p));
  };
  auto own = [&](DH d, bool statics, Env env) {
    std::vector<S> m;
    OwnMembers(d, statics, {}, m);
    for (S s : m) {
      Prop p;
      p.sym = s, p.env = env, p.name = Name(First(s));
      put(std::move(p));
    }
  };
  switch (y.k) {
    case K::Union: {  // what all of them have
      std::vector<Prop> first;
      bool begun = false;
      for (T a : y.args) {
        const K k = Y(a).k;
        if (k == K::Undefined || k == K::Null) continue;
        std::vector<Prop> p;
        Props(a, p, depth + 1);
        if (!begun) {
          first = std::move(p), begun = true;
          continue;
        }
        std::unordered_set<string> names;
        for (auto& q : p) names.insert(q.name);
        first.erase(std::remove_if(first.begin(), first.end(), [&](const Prop& q) { return !names.count(q.name); }), first.end());
      }
      for (auto& p : first) {
        if (std::vector<Prop> all; GetProp(t, p.name, all, depth + 1) != Tri::No && all.size() > 1) {
          p.type = PropType(t, p.name), p.hasType = true;
        }
        put(std::move(p));
      }
      return;
    }
    case K::Inter:
      for (T a : y.args) {
        std::vector<Prop> p;
        Props(a, p, depth + 1, recv);
        for (auto& q : p) {
          if (std::vector<Prop> all; have.count(q.name)) {  // several say something about it
            for (auto& o : out)
              if (o.name == q.name) {
                const bool opt = o.optional || (o.sym && !o.hasType && (D(First(o.sym)).flags & F_Optional));
                const bool opt2 = q.optional || (q.sym && !q.hasType && (D(First(q.sym)).flags & F_Optional));
                o.type = Inter({TypeOfProp(o), TypeOfProp(q)}), o.hasType = true, o.optional = opt && opt2;
              }
            continue;
          }
          put(std::move(q));
        }
      }
      return;
    case K::Param: case K::This: case K::Idx: case K::Cond: case K::KeyOf: case K::String: case K::Number: case K::Boolean: case K::BigInt:
    case K::Symbol: case K::StrLit: case K::NumLit: case K::BigLit: case K::BoolLit: case K::Tpl: case K::Enum: case K::EnumLit: {
      const T a = Apparent(t);
      if (a != t) Props(a, out, depth + 1, recv);
      return;
    }
    case K::Tup:
      for (size_t i = 0; i < y.args.size(); i++) {
        if (y.list2[i] & kRest) break;
        Prop p;
        p.type = y.args[i], p.hasType = true, p.optional = y.list2[i] & kOptional, p.name = std::to_string(i);
        put(std::move(p));
      }
      [[fallthrough]];
    case K::Arr: return Props(GlobalRef(home, y.b ? "ReadonlyArray" : "Array", {y.k == K::Arr ? y.a : IndexType(t, tNumber)}), out, depth + 1, recv);
    case K::Ref: {
      for (DH d : std::vector<DH>(syms[y.a].d))
        if (const DeclKind k = D(d).kind; k == DeclKind::Class || k == DeclKind::Interface || k == DeclKind::Function)
          own(d, false, Bind2(EnvOf(d, y.args), kThisKey, recv));
      std::vector<T> bases;
      Bases(y.a, y.args, bases);
      for (T b : bases) Props(b, out, depth + 1, recv);
      return;
    }
    case K::Obj: {
      const DH d{y.a, y.b};
      own(d, false, y.c);
      std::vector<EH> spreads;
      ObjectParts(d, spreads);
      for (size_t i = spreads.size(); i-- > 0;) Props(NonNull(Subst(TypeOfExpr(spreads[i]), y.c)), out, depth + 1);
      std::vector<Prop> more;
      Expando(t, {}, more);
      for (auto& p : more) put(std::move(p));
      return;
    }
    case K::Global:
      for (auto& [n, at] : G(home).names) {
        const auto& a = at[0];
        const Decl& d = G(home).files[a.file]->u->decls[a.decl];
        if (!(KindMeaning(d.kind) & mValue) && at.size() == 1) continue;
        Prop p;
        p.sym = Global(home, n, mValue), p.name = n;
        if (p.sym) put(std::move(p));
      }
      return;
    case K::Val: {
      const S s = y.a;
      if (syms[s].mod != kNone || !syms[s].amb.empty()) {
        std::vector<std::pair<string, S>> ex;
        Exports(s, ex);
        for (auto& [n, e] : ex) {
          if (!(MeaningOf(e) & mValue)) continue;
          Prop p;
          p.sym = e, p.name = n;
          put(std::move(p));
        }
        return;
      }
      for (DH d : std::vector<DH>(syms[s].d)) {
        const DeclKind k = D(d).kind;
        if (k == DeclKind::Class || k == DeclKind::Function) own(d, true, y.c);
        if (k != DeclKind::Namespace && k != DeclKind::Enum) continue;
        for (DeclId c : Kids(d)) {
          const Decl& x = U(d).decls[c];
          if (!x.name || !(KindMeaning(x.kind) & mValue) || (k == DeclKind::Namespace && !(x.flags & (F_Exported | F_Ambient)))) continue;
          Prop p;
          p.sym = SymOf({d.f, c | (d.id & kBody)}), p.name = U(d).atoms[x.name];
          put(std::move(p));
        }
      }
      T base = 0;
      if (const S b = BaseClass(s, y.c, &base); b && b != s) Props(TypeOfSym(b), out, depth + 1);
      std::vector<Prop> more;
      Expando(t, {}, more);
      for (auto& p : more) put(std::move(p));
      return;
    }
    case K::Fn: {
      std::vector<Prop> more;
      Expando(t, {}, more);
      for (auto& p : more) put(std::move(p));
      return;
    }
    case K::Map: {
      const NH n{y.a, y.b};
      const T src = MapSource(n, y.c);
      const NH keys = Sub(n, U(n).lists[N(n).args.first]);
      const bool all = keys && N(keys).kind == TypeKind::KeyOf;
      if (!Bad(src) && all) {
        std::vector<Prop> from;
        Props(src, from, depth + 1);
        for (auto& f : from) {
          Prop p;
          if (f.sym && (D(First(f.sym)).flags & (F_Private | F_Protected))) continue;
          if (MapProp(y, &f, f.name, Lit(K::StrLit, f.name), p)) put(std::move(p));
          if (Stop()) return;
        }
        return;
      }
      const T kt = Eval(TypeOfNode(keys, y.c));
      std::vector<T> ks = Y(kt).k == K::Union ? std::vector<T>(Y(kt).args) : std::vector<T>{kt};
      for (T e : EnumKeys(kt))
        if (std::find(ks.begin(), ks.end(), e) == ks.end()) ks.push_back(e);
      for (T k : ks) {
        T v = k;
        if (Y(k).k == K::EnumLit) v = EnumValue(First(Y(k).a));
        const Ty& q = Y(v);
        if (q.k != K::StrLit && q.k != K::NumLit) continue;
        const string name = strs[q.a];
        Prop p;
        std::vector<Prop> from;
        if (!Bad(src)) GetProp(src, name, from, depth + 1);
        if (MapProp(y, from.empty() ? nullptr : &from[0], name, k, p)) put(std::move(p));
      }
      return;
    }
    case K::Rest: {
      std::vector<Prop> p;
      Props(y.a, p, depth + 1);
      for (auto& q : p) {
        bool gone = false;
        for (T a : y.args) gone = gone || strs[Y(a).a] == q.name;
        if (!gone && !(q.sym && D(First(q.sym)).kind == DeclKind::Method && D(Parent(First(q.sym))).kind == DeclKind::Class)) put(std::move(q));
      }
      return;
    }
    case K::Attrs: {
      const EH tag{y.a, y.b};
      std::vector<EH> args, inside;
      ReadArgs(tag, args);
      for (EH a : args) {
        if (!a) continue;
        const Expr x = E(a);
        if (x.kind == ExprKind::Spread) {
          Props(TypeOfExpr({a.f, x.a}), out, depth + 1);
        } else if (x.kind == ExprKind::Assign && x.a && E({a.f, x.a}).kind == ExprKind::Name && IsAttribute(tag, a)) {
          Prop p;
          p.name = U(a).atoms[E({a.f, x.a}).name], p.hasType = true;
          p.type = x.b ? TypeOfExpr({a.f, x.b}) : tTrue;
          put(std::move(p));
        } else {
          inside.push_back(a);
        }
      }
      if (!inside.empty()) {
        Prop p;
        p.name = "children", p.hasType = true;
        std::vector<T> v;
        for (EH a : inside) v.push_back(TypeOfExpr(a));
        p.type = v.size() == 1 ? v[0] : ArrayOf(Union(v));
        put(std::move(p));
      }
      return;
    }
    default: return;
  }
}

T Ctx::TypeOfProp(const Prop& p) {
  T t;
  bool opt = p.optional;
  if (p.hasType) {
    t = p.type;
  } else {
    t = TypeOfSym(p.sym, p.env);
    if (!syms[p.sym].d.empty() && (D(First(p.sym)).flags & F_Optional)) opt = true;
  }
  return opt && strictNull && !Bad(t) ? Union({t, tUndefined}) : t;
}

T Ctx::PropType(T t, std::string_view name) {
  std::vector<Prop> p;
  if (GetProp(t, name, p) != Tri::Yes || p.empty()) return tErr;
  std::vector<T> v;
  for (auto& q : p) v.push_back(TypeOfProp(q));
  return Y(Eval(t)).k == K::Inter ? Inter(std::move(v)) : Union(std::move(v));
}

T Ctx::IndexSig(T t0, bool number, DH* decl, int depth) {
  if (depth > 20 || Stop() || Deep()) return tErr;
  const T t = Apparent(t0);
  const Ty y = Y(t);
  auto own = [&](DH d, Env env) -> T {
    T str = tErr;
    for (DeclId k : Kids(d)) {
      const DH h{d.f, k | (d.id & kBody)};
      if (D(h).kind != DeclKind::Indexer) continue;
      T key = tString;
      for (DeclId p : Kids(h))
        if (U(h).decls[p].kind == DeclKind::Param) key = TypeOfNode({d.f, U(h).decls[p].type | (d.id & kBody)}, env);
      const bool num = key == tNumber, sym = key == tSymbol;
      if (sym || (num && !number)) continue;
      const T v = D(h).type ? TypeOfNode({d.f, D(h).type | (d.id & kBody)}, env) : tAny;
      if (num || !number) {
        if (decl) *decl = Canon(h);
        return v;
      }
      if (Bad(str)) {
        str = v;
        if (decl) *decl = Canon(h);
      }
    }
    return str;
  };
  switch (y.k) {
    case K::Any: return tAny;
    case K::Arr: return number ? y.a : tErr;
    case K::Tup: return number ? IndexType(t, tNumber) : tErr;
    case K::Union: {
      std::vector<T> v;
      for (T a : y.args) {
        const K k = Y(a).k;
        if (k == K::Undefined || k == K::Null) continue;
        const T x = IndexSig(a, number, decl, depth + 1);
        if (Bad(x)) return tErr;
        v.push_back(x);
      }
      return Union(std::move(v));
    }
    case K::Inter: {
      std::vector<T> v;
      for (T a : y.args)
        if (const T x = IndexSig(a, number, decl, depth + 1); !Bad(x)) v.push_back(x);
      return v.empty() ? tErr : Inter(std::move(v));
    }
    case K::Obj: {
      const T r = own({y.a, y.b}, y.c);
      if (!Bad(r)) return r;
      // { [name]: v }: a computed name says the kind of the key
      const DH d{y.a, y.b};
      std::vector<T> v;
      if (D(d).flags & F_NoBody) return tErr;
      for (DeclId k : Kids(d)) {
        const DH h{d.f, k | (d.id & kBody)};
        if (D(h).kind == DeclKind::Property && Name(h).starts_with("[") && !Name(h).starts_with("[Symbol.")) v.push_back(TypeOfDecl(Canon(h), y.c));
      }
      return v.empty() ? tErr : Union(std::move(v));
    }
    case K::Ref: {
      for (DH d : std::vector<DH>(syms[y.a].d))
        if (const T r = own(d, EnvOf(d, y.args)); !Bad(r)) return r;
      std::vector<T> bases;
      Bases(y.a, y.args, bases);
      for (T b : bases)
        if (const T r = IndexSig(b, number, decl, depth + 1); !Bad(r)) return r;
      return tErr;
    }
    case K::Val: {
      for (DH d : syms[y.a].d)
        if (D(d).kind == DeclKind::Enum) return number ? tString : tErr;
      return tErr;
    }
    case K::Map: {
      const NH n{y.a, y.b};
      const NH keys = Sub(n, U(n).lists[N(n).args.first]);
      const T kt = Eval(TypeOfNode(keys, y.c));
      const T src = MapSource(n, y.c);
      const NH val = Sub(n, U(n).lists[N(n).args.first + N(n).args.count - 1]);
      auto has = [&](T k) { return kt == k || (Y(kt).k == K::Union && std::find(Y(kt).args.begin(), Y(kt).args.end(), k) != Y(kt).args.end()); };
      if (has(tString) || (number && has(tNumber))) {
        if (!Bad(src) && N(keys).kind == TypeKind::KeyOf && src != tAny && IndexSig(src, number) == tErr) return tErr;
        const T v = TypeOfNode(val, Bind(y.c, MapKey(n), has(tString) ? tString : tNumber));
        const std::string_view how = U(n).atoms[N(n).name];
        return how.find('?') != how.npos && how.find("-?") == how.npos ? Union({v, tUndefined}) : v;
      }
      if (Y(kt).k == K::Tpl) return TypeOfNode(val, Bind(y.c, MapKey(n), kt));
      return tErr;
    }
    case K::Tpl: return y.a && strs[y.a] == "\2" && y.args.size() == 2 ? y.args[1] : tErr;
    case K::Rest: return IndexSig(y.a, number, decl, depth + 1);
    default: return tErr;
  }
}

T Ctx::IndexType(T t0, T k0) {
  const T t = Eval(t0), k = Eval(k0);
  if (Bad(t) || Bad(k) || Stop()) return tErr;
  if (t == tAny) return tAny;
  const Ty key = Y(k);
  if (key.k == K::Union) {
    std::vector<T> v;
    for (T a : key.args) {
      const T x = IndexType(t, a);
      if (Bad(x)) return tErr;
      v.push_back(x);
    }
    return Union(std::move(v));
  }
  if (k == tNever) return tNever;
  const Ty y = Y(t);
  if (y.k == K::Union) {
    std::vector<T> v;
    for (T a : y.args) {
      if (Y(a).k == K::Undefined || Y(a).k == K::Null) continue;
      const T x = IndexType(a, k);
      if (Bad(x)) return tErr;
      v.push_back(x);
    }
    return Union(std::move(v));
  }
  if (y.k == K::Tup && (k == tNumber || key.k == K::NumLit || key.k == K::StrLit)) {
    std::vector<T> v;
    if (k != tNumber && isdigit((uint8_t)strs[key.a][0])) {
      const size_t i = strtoul(strs[key.a].c_str(), nullptr, 10);
      size_t rest = kNone;
      for (size_t j = 0; j < y.args.size() && rest == kNone; j++)
        if (y.list2[j] & kRest) rest = j;
      if (i < y.args.size() && i < rest) return y.list2[i] & kOptional && strictNull ? Union({y.args[i], tUndefined}) : y.args[i];
      if (rest == kNone) return tUndefined;
      for (size_t j = rest; j < y.args.size(); j++) v.push_back(y.args[j]);
      return Union(std::move(v));
    }
    if (k == tNumber) {
      for (size_t j = 0; j < y.args.size(); j++) {
        v.push_back(y.args[j]);
        if (y.list2[j] & kOptional && strictNull) v.push_back(tUndefined);
      }
      return Union(std::move(v));
    }
  }
  if (key.k == K::StrLit || key.k == K::NumLit) {
    std::vector<Prop> p;
    const string name = strs[key.a];
    const Tri r = GetProp(t, name, p);
    if (r == Tri::Yes) return PropType(t, name);
    if (r == Tri::Maybe) return tErr;
    return IndexSig(t, key.k == K::NumLit || (!name.empty() && isdigit((uint8_t)name[0])));
  }
  if (key.k == K::EnumLit)
    if (const T v = EnumValue(First(key.a)); !Bad(v)) {
      std::vector<Prop> p;
      const string name = strs[Y(v).a];
      if (GetProp(t, name, p) == Tri::Yes) return PropType(t, name);
    }
  if (key.k == K::EnumLit || key.k == K::Enum) {
    const T b = EnumBase(k);
    const T r = IndexSig(t, b != tString);
    if (!Bad(r)) return r;
    if (key.k == K::Enum && y.k == K::Map) {
      const NH n{y.a, y.b};
      const NH val = Sub(n, U(n).lists[N(n).args.first + N(n).args.count - 1]);
      return TypeOfNode(val, Bind(y.c, MapKey(n), k));
    }
    if (key.k == K::EnumLit && y.k == K::Map) {
      const NH n{y.a, y.b};
      const NH val = Sub(n, U(n).lists[N(n).args.first + N(n).args.count - 1]);
      return TypeOfNode(val, Bind(y.c, MapKey(n), k));
    }
    return tErr;
  }
  if (k == tNumber) return IndexSig(t, true);
  if (k == tString || key.k == K::Tpl) return IndexSig(t, false);
  if (k == tAny) {
    const T n = IndexSig(t, true);
    return !Bad(n) ? n : tAny;
  }
  if (key.k == K::Param && y.k == K::Map) {
    Ty z;
    z.k = K::Idx, z.a = t, z.b = k;
    if (const T r = Eval(New(std::move(z))); Y(r).k != K::Idx) return r;
  }
  if (key.k == K::Param) {
    const T c = Constraint(k);
    return c == tUnknown ? tErr : IndexType(t, c);
  }
  if (key.k == K::KeyOf) {  // t[keyof t]
    std::vector<Prop> ps;
    Props(t, ps);
    std::vector<T> v;
    for (auto& p : ps) v.push_back(TypeOfProp(p));
    return v.empty() ? tErr : Union(std::move(v));
  }
  return tErr;
}

// ---------------------------------------------------------------- bases
bool Ctx::HasBase(S s) {
  for (DH d : syms[s].d)
    if (D(d).kind == DeclKind::Class && D(d).paramIndex) return true;
  return false;
}

// The type a class inherits from: the instance side in `inst`, the class itself in the result.
S Ctx::BaseClass(S s, Env env, T* ctor) {
  if (ctor) *ctor = tErr;
  for (DH d : std::vector<DH>(syms[s].d)) {
    if (D(d).kind != DeclKind::Class || !D(d).paramIndex || !D(d).bases.count) continue;
    const NH n{d.f, U(d).lists[D(d).bases.first] | (d.id & kBody)};
    if (!n) return 0;
    if (N(n).kind != TypeKind::Other) {
      S v = TypeName(n, mValue);
      if (!v) v = TypeName(n, mAll);
      if (!v) {  // a.b.C where a is an object
        if (N(n).kind == TypeKind::Qualified && ctor) *ctor = ValuePath(n);
        return 0;
      }
      for (DH x : syms[v].d)
        if (D(x).kind == DeclKind::Class || D(x).kind == DeclKind::Function) return v;
      if (ctor) *ctor = TypeOfSym(v);
      return 0;
    }
    const DH b = ToBody(d);
    if (b && D(b).init && ctor) *ctor = TypeOfExpr({b.f, D(b).init});
    return 0;
  }
  return 0;
}

T Ctx::ValuePath(NH n) {
  if (!n) return tErr;
  const string name(U(n).atoms[N(n).name]);
  if (N(n).kind == TypeKind::Name) {
    const S s = Lookup(n.f, n.id & kBody, name, N(n).nameSpan.pos, mValue).sym;
    return s ? TypeOfSym(s) : tErr;
  }
  return N(n).kind == TypeKind::Qualified ? PropType(ValuePath(Sub(n, N(n).a)), name) : tErr;
}

void Ctx::Bases(S s, const std::vector<T>& args, std::vector<T>& out) {
  auto [it, fresh] = bases_.try_emplace({s, args});
  if (!fresh) {
    out = it->second;
    return;
  }
  std::vector<T> r;
  for (DH d : std::vector<DH>(syms[s].d)) {
    const DeclKind k = D(d).kind;
    if ((k != DeclKind::Class && k != DeclKind::Interface) || !D(d).bases.count) continue;
    const Env env = EnvOf(d, args);
    const List l = D(d).bases;
    const uint32_t n = k == DeclKind::Class ? D(d).paramIndex : l.count;
    for (uint32_t i = 0; i < n && i < l.count; i++) {
      const NH b{d.f, U(d).lists[l.first + i] | (d.id & kBody)};
      T t = b && N(b).kind != TypeKind::Other ? TypeOfNode(b, env) : tErr;
      if (Bad(t) && k == DeclKind::Class) {
        T ctor = tErr;
        const S c = BaseClass(s, env, &ctor);
        if (c && c != s) ctor = TypeOfSym(c);
        std::vector<Sig> sg;
        if (!Bad(ctor)) Sigs(ctor, true, sg);
        if (!sg.empty()) t = RetType(sg[0]);
      }
      if (std::find(r.begin(), r.end(), t) == r.end()) r.push_back(t);
    }
  }
  bases_[{s, args}] = r;
  out = std::move(r);
}

std::vector<T> Ctx::HeritageOf(S s) {
  std::vector<T> r;
  for (DH d : std::vector<DH>(syms[s].d)) {
    if (D(d).kind != DeclKind::Class && D(d).kind != DeclKind::Interface) continue;
    const List l = D(d).bases;
    for (uint32_t i = 0; i < l.count; i++) {
      const NH n{d.f, U(d).lists[l.first + i] | (d.id & kBody)};
      const T t = n && N(n).kind != TypeKind::Other ? TypeOfNode(n, 0) : tErr;
      if (!Bad(t)) r.push_back(t);
    }
  }
  std::vector<T> args, more;
  Bases(s, args, more);
  for (T t : more)
    if (!Bad(t) && std::find(r.begin(), r.end(), t) == r.end()) r.push_back(t);
  return r;
}

// ---------------------------------------------------------------- signatures
void Ctx::Sigs(T t0, bool construct, std::vector<Sig>& out, int depth) {
  if (depth > 20 || Stop() || Deep()) return;
  const T t = Apparent(t0);
  const Ty y = Y(t);
  auto own = [&](DH d, Env env) {
    for (DeclId k : Kids(d)) {
      const DH h{d.f, k | (d.id & kBody)};
      const Decl& x = D(h);
      if (x.kind != (construct ? DeclKind::Constructor : DeclKind::Method) || x.name) continue;
      Sig s;
      s.d = Canon(h), s.env = env;
      out.push_back(std::move(s));
    }
  };
  switch (y.k) {
    case K::Union: case K::Inter:
      for (T a : y.args) Sigs(a, construct, out, depth + 1);
      return;
    case K::Obj: return own({y.a, y.b}, y.c);
    case K::Fn:
      if (!construct || files[y.a].stub->js) {
        Sig s;
        s.d = {y.a, y.b}, s.env = y.c;
        if (construct) s.ret = tAny, s.hasRet = true;
        out.push_back(std::move(s));
      }
      return;
    case K::FnType: {
      const NH n{y.a, y.b};
      if ((U(n).atoms[N(n).name] == "new") != construct) return;
      Sig s;
      if (N(n).decl != kNone) s.d = Canon({n.f, N(n).decl | (n.id & kBody)});
      s.n = n, s.env = y.c;
      out.push_back(std::move(s));
      return;
    }
    case K::Ref: {
      for (DH d : std::vector<DH>(syms[y.a].d))
        if (D(d).kind == DeclKind::Interface || D(d).kind == DeclKind::Class) own(d, Bind2(EnvOf(d, y.args), kThisKey, t));
      std::vector<T> bases;
      Bases(y.a, y.args, bases);
      for (T b : bases) Sigs(b, construct, out, depth + 1);
      return;
    }
    case K::Val: {
      const S s = y.a;
      std::vector<DH> all, open;
      bool cls = false;
      for (DH d : std::vector<DH>(syms[s].d)) {
        const DeclKind k = D(d).kind;
        if (k == DeclKind::Class && construct) {
          cls = true;
          for (DeclId c : Kids(d)) {
            const DH h{d.f, c | (d.id & kBody)};
            if (D(h).kind == DeclKind::Constructor) (D(h).flags & F_NoBody ? all : open).push_back(Canon(h));
          }
        } else if (k == DeclKind::Function || k == DeclKind::Method) {
          (D(d).flags & F_NoBody ? all : open).push_back(d);
        }
      }
      if (construct && !cls) {  // function Foo() { this.x = 1 }
        for (DH d : open) {
          if (!files[d.f].stub->js) continue;
          Sig g;
          g.d = d, g.env = y.c, g.cls = s;
          if (!IsClassLike(s)) g.hasRet = true, g.ret = tAny;
          out.push_back(std::move(g));
        }
        return;
      }
      if (all.empty()) all = open;
      if (cls) {
        std::vector<T> args;
        for (DH p : TypeParams(s)) {
          Ty q;
          q.k = K::Param, q.a = p.f, q.b = p.id;
          args.push_back(New(std::move(q)));
        }
        if (all.empty()) {  // the one of the base class
          T ctor = tErr;
          const S b = BaseClass(s, y.c, &ctor);
          std::vector<Sig> base;
          if (b && b != s) ctor = TypeOfSym(b);
          if (!Bad(ctor)) Sigs(ctor, true, base, depth + 1);
          std::vector<T> inst;
          Bases(s, args, inst);
          for (auto& g : base) {
            // the parameters of the base class are what the "extends" says they are
            if (g.cls && !inst.empty()) {
              const Ty& r = Y(inst[0]);
              const std::vector<DH> ps = TypeParams(g.cls);
              if (r.k == K::Ref && r.a == g.cls && r.args.size() == ps.size())
                for (size_t i = 0; i < ps.size(); i++) g.env = Bind(g.env, ps[i], r.args[i]);
            }
            g.cls = s, g.args = args, g.hasRet = false;
            out.push_back(g);
          }
          if (!base.empty()) return;
          Sig g;
          g.cls = s, g.args = args, g.env = y.c;
          out.push_back(std::move(g));
          return;
        }
        for (DH d : all) {
          Sig g;
          g.d = d, g.cls = s, g.args = args, g.env = y.c;
          out.push_back(std::move(g));
        }
        return;
      }
      if (construct) return;
      for (DH d : all) {
        Sig g;
        g.d = d, g.env = y.c;
        out.push_back(std::move(g));
      }
      return;
    }
    default: return;
  }
}

std::vector<Par> Ctx::Params(const Sig& s) {
  std::vector<Par> r;
  if (!s.d) {
    if (s.n && N(s.n).args.count)  // function(A, B) of a JSDoc comment
      for (uint32_t i = 0; i < N(s.n).args.count; i++) r.push_back({"arg" + std::to_string(i), {}, false, false});
    return r;
  }
  for (DeclId k : Kids(s.d)) {
    const DH h{s.d.f, k | (s.d.id & kBody)};
    const Decl& x = D(h);
    if (x.kind != DeclKind::Param || ((x.flags & F_Implicit) && Name(h) == "this")) continue;
    Par p;
    p.name = Name(h), p.d = Canon(h), p.optional = x.flags & F_Optional, p.rest = x.flags & F_Rest;
    if (files[h.f].stub->js && !x.type) p.optional = true;  // in JavaScript arguments can be left out
    r.push_back(std::move(p));
  }
  return r;
}

T Ctx::ParType(const Sig& s, const Par& p, size_t i) {
  const Env env = s.inferred ? BindAll(s.env, envs[s.inferred]) : s.env;
  if (!p.d) return s.n ? TypeOfNode(Sub(s.n, U(s.n).lists[N(s.n).args.first + i]), env) : tErr;
  return TypeOfDecl(p.d, env);
}

T Ctx::ParamAt(const Sig& s, const std::vector<Par>& ps, size_t i) {
  if (ps.empty()) return tErr;
  if (i >= ps.size() && !ps.back().rest) return tErr;
  const size_t k = std::min(i, ps.size() - 1);
  T t = ParType(s, ps[k], k);
  if (!ps[k].rest) return t;
  t = Eval(t);
  if (Y(t).k == K::Param) t = Apparent(t);
  if (Y(t).k == K::Tup) {
    const T x = IndexType(t, Lit(K::NumLit, std::to_string(i - k)));
    return x == tUndefined && i - k >= Y(t).args.size() ? tErr : x;
  }
  if (Y(t).k == K::Union) {  // ...args: [a: A] | [a: A, b: B]
    std::vector<T> v;
    for (T a : std::vector<T>(Y(t).args))
      if (const T x = IndexType(a, Lit(K::NumLit, std::to_string(i - k))); !Bad(x)) v.push_back(x);
    return v.empty() ? tErr : Union(std::move(v));
  }
  const T e = IndexSig(t, true);
  return !Bad(e) ? e : t == tAny ? tAny : tErr;
}

std::vector<DH> Ctx::SigTypeParams(const Sig& s) {
  std::vector<DH> r;
  if (s.cls && !s.args.empty())
    for (T a : s.args)
      if (Y(a).k == K::Param) r.push_back({Y(a).a, Y(a).b});
  if (s.d && !(s.cls && D(s.d).kind == DeclKind::Function)) {
    const auto own = TypeParams(s.d);
    r.insert(r.end(), own.begin(), own.end());
  }
  return r;
}

T Ctx::RetType(const Sig& s) {
  const Env env = s.inferred ? BindAll(s.env, envs[s.inferred]) : s.env;
  if (s.hasRet) return s.inferred ? Subst(s.ret, s.inferred) : s.ret;
  if (s.cls) return s.args.empty() ? InstanceOf(s.cls) : Subst(Ref(s.cls, s.args), env);
  if (s.d) {
    const Decl& d = D(s.d);
    if (d.type) return TypeOfNode({s.d.f, d.type | (s.d.id & kBody)}, env);
    if (d.flags & F_NoBody) return tAny;
    const T r = ReturnOf(s.d, 0);
    return Subst(r, env);
  }
  if (s.n) return TypeOfNode(Sub(s.n, N(s.n).a), env);
  return tErr;
}

}  // namespace lang::ts
