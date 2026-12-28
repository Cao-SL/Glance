// The resolver: written types (see check.h).
#include <set>

#include "check.h"
#include "keys.h"

namespace lang::ts {

size_t Ctx::TyHash::operator()(const Ty* t) const {
  uint64_t h = (uint64_t)t->k * 0x9E3779B97F4A7C15ull + t->fresh;
  auto mix = [&](uint64_t v) { h = (h ^ v) * 0xD6E8FEB86659FD93ull, h ^= h >> 32; };
  mix(t->a), mix(t->b), mix(t->c), mix(t->alias);
  for (auto x : t->args) mix(x);
  for (auto x : t->list2) mix(x);
  for (auto x : t->aliasArgs) mix(x);
  return (size_t)h;
}

T Ctx::New(Ty t) {
  if (auto it = tyIx_.find(&t); it != tyIx_.end()) return it->second;
  tyStore.push_back(std::move(t));
  const T id = (T)ty.size();
  ty.push_back(&tyStore.back());
  tyIx_.emplace(ty.back(), id);
  return id;
}

uint32_t Ctx::StrId(std::string_view s) {
  if (auto it = strIx_.find(s); it != strIx_.end()) return it->second;
  strs.emplace_back(s);
  return strIx_[strs.back()] = (uint32_t)strs.size() - 1;
}

T Ctx::Lit(K k, std::string_view text, bool fresh) {
  Ty t;
  t.k = k, t.a = StrId(text), t.fresh = fresh;
  return New(std::move(t));
}

T Ctx::Regular(T t) {
  const Ty& y = Y(t);
  if (y.k == K::Union) {
    bool any = false;
    for (T a : y.args) any = any || Y(a).fresh;
    if (!any) return t;
    std::vector<T> v = y.args;
    for (T& a : v) a = Regular(a);
    return Union(std::move(v));
  }
  if (!y.fresh) return t;
  if (y.k == K::BoolLit) return y.a ? tTrue : tFalse;
  Ty c = y;
  c.fresh = false;
  return New(std::move(c));
}

T Ctx::Union(std::vector<T> parts, bool reduce) {
  std::vector<T> v;
  bool unknown = false, str = false, num = false, big = false, bol = false;
  std::function<bool(const std::vector<T>&, int)> add = [&](const std::vector<T>& l, int depth) {
    for (T t : l) {
      const Ty& y = Y(t);
      switch (y.k) {
        case K::Any: return false;
        case K::Unknown: unknown = true; continue;
        case K::Never: continue;
        case K::Union:
          if (depth < 8 && !add(y.args, depth + 1)) return false;
          continue;
        case K::String: str = true; break;
        case K::Number: num = true; break;
        case K::BigInt: big = true; break;
        case K::Boolean: bol = true; break;
        default: break;
      }
      if (std::find(v.begin(), v.end(), t) == v.end()) v.push_back(t);
    }
    return true;
  };
  if (!add(parts, 0)) return tAny;
  if (!strictNull && v.size() > 1) {
    std::vector<T> w;
    for (T t : v)
      if (Y(t).k != K::Undefined && Y(t).k != K::Null) w.push_back(t);
    if (!w.empty()) v = std::move(w);
  }
  if (unknown) return tUnknown;
  if (v.empty()) return tNever;
  if (v.size() == 1) return v[0];
  bool t1 = false, f1 = false;
  for (T t : v)
    if (Y(t).k == K::BoolLit) (Y(t).a ? t1 : f1) = true;
  if (t1 && f1 && !bol) {
    bol = true;
    for (T& t : v)
      if (Y(t).k == K::BoolLit) {
        t = tBoolean;
        break;
      }
  }
  std::vector<T> w;
  for (T t : v) {
    const Ty& y = Y(t);
    if ((y.k == K::StrLit || y.k == K::Tpl) && str) continue;
    if (y.k == K::NumLit && num) continue;
    if (y.k == K::BigLit && big) continue;
    if (y.k == K::BoolLit && bol) continue;
    if (y.fresh)  // "a" and a fresh "a" are one
      if (const T r = Regular(t); std::find(v.begin(), v.end(), r) != v.end()) continue;
    if (y.k == K::EnumLit) {
      bool whole = false;
      for (T o : v) whole = whole || (Y(o).k == K::Enum && Y(o).a == y.b);
      if (whole) continue;
    }
    w.push_back(t);
  }
  if (reduce && w.size() > 1 && w.size() <= 24) {
    for (size_t i = 0; i < w.size();) {
      bool gone = false;
      for (size_t j = 0; j < w.size() && !gone; j++) {
        const K a = Y(w[i]).k, b = Y(w[j]).k;
        if (i == j || a == K::Err || b == K::Err || b == K::Void || a == K::Any) continue;
        if (Assignable(w[i], w[j]) != Tri::Yes) continue;
        const bool lit = Written1(w[i]), lit2 = Written1(w[j]);
        // of two alike the one made first stays: for literals the one that stands first in the file
        const bool first = lit && lit2 && Y(w[i]).k == K::Obj && Y(w[j]).k == K::Obj && Y(w[i]).a == Y(w[j]).a ? Y(w[j]).b < Y(w[i]).b : j < i;
        if (!(first || (lit && !lit2) || Assignable(w[j], w[i]) != Tri::Yes)) continue;
        if (!lit && lit2 && Assignable(w[j], w[i]) == Tri::Yes) continue;
        if (!lit && lit2 && a >= K::Ref) {  // {} written as a default does not take in what has members
          std::vector<Prop> ps;
          Props(w[j], ps);
          if (ps.empty()) continue;
        }
        if (lit) {  // an object literal keeps the names the other one does not have
          std::vector<Prop> ps, qs;
          Props(w[i], ps);
          bool all = true;
          for (auto& p : ps) all = all && GetProp(w[j], p.name, qs) == Tri::Yes;
          if (!all) continue;
        }
        gone = true;
      }
      if (gone) w.erase(w.begin() + i);
      else i++;
    }
  }
  if (w.size() == 1) return w[0];
  // all the members of an enum are the enum
  if (std::all_of(w.begin(), w.end(), [&](T t) { return Y(t).k == K::EnumLit && Y(t).b == Y(w[0]).b; })) {
    size_t n = 0;
    for (DH d : syms[Y(w[0]).b].d) n += Kids(d).size();
    if (n == w.size()) {
      Ty e;
      e.k = K::Enum, e.a = Y(w[0]).b;
      return New(std::move(e));
    }
  }
  Ty u;
  u.k = K::Union, u.args = std::move(w);
  const T r = New(std::move(u));
  const auto it = named_.find(r);  // what an alias stands for keeps its name when null comes and goes
  return it == named_.end() ? r : it->second;
}

bool Ctx::Written1(T t) { return Y(t).k == K::Obj && !(D({Y(t).a, Y(t).b}).flags & F_NoBody); }

T Ctx::Inter(std::vector<T> parts) {
  std::vector<T> v;
  for (size_t i = 0; i < parts.size(); i++) {
    const Ty& y = Y(parts[i]);
    if (y.k == K::Inter) {
      parts.insert(parts.end(), y.args.begin(), y.args.end());
      continue;
    }
    if (y.k == K::Never || y.k == K::Any) return parts[i];
    if (y.k == K::Unknown) continue;
    if (std::find(v.begin(), v.end(), parts[i]) == v.end()) v.push_back(parts[i]);
  }
  if (v.empty()) return tUnknown;
  if (v.size() == 1) return v[0];
  // (A | B) & C = A & C | B & C
  for (size_t i = 0; i < v.size(); i++) {
    if (Y(v[i]).k != K::Union || Y(v[i]).args.size() > 40) continue;
    std::vector<T> out;
    const std::vector<T> parts2 = Y(v[i]).args;
    for (T p : parts2) {
      std::vector<T> w = v;
      w[i] = p;
      out.push_back(Inter(std::move(w)));
    }
    return Union(std::move(out));
  }
  // "a" & string = "a"; string & number = never; string & {} = string (but kept with other objects: brands)
  auto prim = [&](T t) -> K {
    switch (Y(t).k) {
      case K::StrLit: case K::String: case K::Tpl: return K::String;
      case K::NumLit: case K::Number: return K::Number;
      case K::BoolLit: case K::Boolean: return K::Boolean;
      case K::BigLit: case K::BigInt: return K::BigInt;
      case K::Undefined: case K::Null: case K::Symbol: case K::Void: return Y(t).k;
      default: return K::Err;
    }
  };
  T lit = 0, base = 0;
  for (T t : v) {
    const K p = prim(t);
    if (p == K::Err) continue;
    if (base && prim(base) != p) return tNever;
    base = base ? base : t;
    if (Y(t).k == K::StrLit || Y(t).k == K::NumLit || Y(t).k == K::BoolLit) {
      if (lit && Regular(lit) != Regular(t)) return tNever;
      lit = t;
    }
  }
  if (base) {
    std::vector<T> w;
    bool put = false;
    for (T t : v) {
      if (prim(t) != K::Err) {
        if (!put) w.push_back(lit ? lit : base);
        put = true;
      } else if (Y(t).k == K::Obj && Kids({Y(t).a, Y(t).b}).empty()) {
        continue;
      } else {
        w.push_back(t);
      }
    }
    v = std::move(w);
    if (v.size() == 1) return v[0];
    if ((prim(base) == K::Undefined || prim(base) == K::Null) && v.size() > 1) return tNever;
  } else if (v.size() == 2) {
    for (int i = 0; i < 2; i++)
      if (Y(v[i]).k == K::NonPrim && (Y(v[1 - i]).k == K::Ref || Y(v[1 - i]).k == K::Obj || Y(v[1 - i]).k == K::Arr)) return v[1 - i];
  }
  Ty u;
  u.k = K::Inter, u.args = std::move(v);
  return New(std::move(u));
}

// ---------------------------------------------------------------- environments
T Ctx::EnvGet(Env env, uint64_t key) {
  const auto& e = envs[env];
  auto it = std::lower_bound(e.begin(), e.end(), key, [](const auto& p, uint64_t k) { return p.first < k; });
  return it != e.end() && it->first == key ? it->second : (T)kNone;
}

Env Ctx::BindAll(Env env, const std::vector<std::pair<uint64_t, T>>& add) {
  if (add.empty()) return env;
  std::vector<std::pair<uint64_t, T>> e = envs[env];
  for (auto& a : add) {
    auto it = std::lower_bound(e.begin(), e.end(), a.first, [](const auto& p, uint64_t k) { return p.first < k; });
    if (it != e.end() && it->first == a.first) it->second = a.second;
    else e.insert(it, a);
  }
  auto [it, fresh] = envIx_.try_emplace(e, (Env)envs.size());
  if (fresh) envs.push_back(std::move(e));
  return it->second;
}

Env Ctx::Bind(Env env, DH param, T t) { return BindAll(env, {{param.key(), t}}); }

std::vector<DH> Ctx::TypeParams(DH d) {
  std::vector<DH> r;
  for (DeclId k : Kids(d)) {
    const DH h{d.f, k | (d.id & kBody)};
    if (D(h).kind != DeclKind::TypeParam || (D(h).flags & F_Local)) continue;
    r.push_back(First(SymOf(h)));
  }
  return r;
}

std::vector<DH> Ctx::TypeParams(S s) {
  const std::vector<DH> ds = syms[s].d;
  for (DH d : ds) {
    const DeclKind k = D(d).kind;
    if (k != DeclKind::Class && k != DeclKind::Interface && k != DeclKind::TypeAlias && k != DeclKind::Function) continue;
    if (auto p = TypeParams(d); !p.empty()) return p;
  }
  return {};
}

// The type parameters of `decl` stand for `args`; what is missing for its default.
Env Ctx::EnvOf(DH decl, const std::vector<T>& args, Env outer) {
  const std::vector<DH> ps = TypeParams(decl);
  Env e = outer;
  const bool js = files[decl.f].stub->js;
  for (size_t i = 0; i < ps.size(); i++) {
    T t = tAny;
    if (i < args.size()) t = args[i];
    else if (const TypeId def = D(ps[i]).type) t = TypeOfNode({ps[i].f, def | (ps[i].id & kBody)}, e);
    else if (!js) t = tUnknown;
    e = Bind(e, ps[i], t);
  }
  return e;
}

// ---------------------------------------------------------------- names in types
T Ctx::ArrayOrRef(S s, std::vector<T> args) {
  if (args.size() == 1 && !syms[s].d.empty() && IsLib(First(s))) {
    const std::string_view n = Name(First(s));
    if (n == "Array") return ArrayOf(args[0]);
    if (n == "ReadonlyArray") return ArrayOf(args[0], true);
  }
  return Ref(s, std::move(args));
}

T Ctx::GlobalRef(uint32_t f, const char* name, std::vector<T> args) {
  const S s = Global(f, name, mType);
  if (!s) return tErr;
  const size_t n = TypeParams(s).size();
  while (args.size() < n) args.push_back(tAny);
  return Ref(s, std::move(args));
}

T Ctx::InstanceOf(S cls, uint32_t) {
  std::vector<T> args;
  for (DH p : TypeParams(cls)) {
    Ty t;
    t.k = K::Param, t.a = p.f, t.b = p.id;
    args.push_back(New(std::move(t)));
  }
  return Ref(cls, std::move(args));
}

T Ctx::AliasType(S s, std::vector<T> args) {
  DH d;
  for (DH x : syms[s].d)
    if (D(x).kind == DeclKind::TypeAlias) d = x;
  if (!d) return tErr;
  auto lazy = [&] {
    Ty t;
    t.k = K::Lazy, t.a = s, t.args = args;
    return New(std::move(t));
  };
  if (busyAlias_.size() > 60 || Deep()) return tErr;
  for (auto& b : busyAlias_)
    if (b.first == s) return lazy();
  const auto key = std::make_pair(s, args);
  busyAlias_.insert(key);
  const NH n{d.f, D(d).type | (d.id & kBody)};
  T r = TypeOfNode(n, EnvOf(d, args));
  busyAlias_.erase(key);
  const TypeKind k = n ? N(n).kind : TypeKind::None;
  // of a conditional type the name stays only with what is still open, and with a union made member by member
  if (k == TypeKind::Other && U(n).atoms[N(n).name] == "?" && Y(r).k != K::Cond && (Y(r).k != K::Union || (IsLib(d) && Name(d) == "Awaited"))) return r;
  const Ty& y = Y(r);
  if ((k == TypeKind::Name || k == TypeKind::Qualified ? N(n).args.count && y.alias : !y.alias) &&
      (y.k == K::Union || y.k == K::Inter || y.k == K::Obj || y.k == K::FnType || y.k == K::Map || y.k == K::Cond || y.k == K::Idx || y.k == K::KeyOf)) {
    Ty c = y;
    c.alias = s, c.aliasArgs = args;
    size_t solid = 0;
    if (c.k == K::Union)
      for (T a : c.args) solid += a != tNull && a != tUndefined;
    r = New(std::move(c));
    if (solid > 1) {
      Ty plain = Y(r);
      plain.alias = 0, plain.aliasArgs.clear();
      named_.try_emplace(New(std::move(plain)), r);
    }
  }
  return r;
}

T Ctx::NameType(NH n, Env env) {
  const Type& t = N(n);
  const string name(U(n).atoms[t.name]);
  std::vector<T> args;
  for (uint32_t i = 0; i < t.args.count; i++) args.push_back(TypeOfNode(Sub(n, U(n).lists[t.args.first + i]), env));
  const bool js = files[n.f].stub->js;
  if (t.kind == TypeKind::Name) {
    if (name == "intrinsic") return tString;
    if (js) {
      if (name == "Object" && args.size() == 2) {
        Ty m;  // Object<string, T>
        m.k = K::Tpl, m.a = StrId("\2"), m.args = args;
        return New(std::move(m));
      }
      if (name == "Object") return tAny;
      if (name == "String" || name == "string") return tString;
      if (name == "Number") return tNumber;
      if (name == "Boolean" || name == "bool") return tBoolean;
      if (name == "Void" || name == "void") return tVoid;
      if (name == "Undefined") return tUndefined;
      if (name == "Null") return tNull;
      if ((name == "Array" || name == "array") && args.empty()) return ArrayOf(tAny);
      if (name == "function") return GlobalRef(n.f, "Function");
    }
    if (name == "this") return tErr;
  }
  S s = TypeName(n, mType);
  if (!s && js) {  // in JavaScript a value can stand for its instances
    s = TypeName(n, mValue);
    if (s && !IsClassLike(s)) {
      std::vector<Sig> sg;
      const T v = TypeOfSym(s);
      Sigs(v, true, sg);
      return sg.size() == 1 ? RetType(sg[0]) : Y(v).k == K::Enum ? v : tErr;
    }
  }
  if (!s) {
    if (t.kind == TypeKind::Import) return tErr;
    Ty y;  // not known, but it has a name to show
    y.a = StrId(name);
    if (std::none_of(args.begin(), args.end(), [&](T a) { return Refs(a); })) y.args = std::move(args);
    return New(std::move(y));
  }
  DH d;
  for (DH x : syms[s].d) {
    const uint8_t m = KindMeaning(D(x).kind);
    if (m & mType) {
      d = x;
      break;
    }
  }
  if (!d) {
    if (js && IsClassLike(s)) return Ref(s, {});
    return tErr;
  }
  switch (D(d).kind) {
    case DeclKind::TypeParam: {
      const DH p = First(s);
      if (const T b = EnvGet(env, p.key()); b != kNone) return b;
      Ty y;
      y.k = K::Param, y.a = p.f, y.b = p.id;
      return New(std::move(y));
    }
    case DeclKind::Enum: {
      Ty y;
      y.k = K::Enum, y.a = s;
      return New(std::move(y));
    }
    case DeclKind::EnumMember: return EnumLitType(d);
    case DeclKind::TypeAlias: case DeclKind::Class: case DeclKind::Interface: {
      const std::vector<DH> ps = TypeParams(s);
      if (args.size() > ps.size()) args.resize(ps.size());
      if (args.size() < ps.size()) {
        const Env e = EnvOf(ps.empty() ? d : Canon(Parent(ps[0])), args);
        for (size_t i = args.size(); i < ps.size(); i++) args.push_back(js && !D(ps[i]).type ? tAny : EnvGet(e, ps[i].key()));
      }
      if (D(d).kind != DeclKind::TypeAlias) return ArrayOrRef(s, std::move(args));
      if (args.size() == 1 && IsLib(d)) {
        if (name == "NoInfer") return args[0];
        const Ty& a = Y(args[0]);
        if ((name == "Uppercase" || name == "Lowercase" || name == "Capitalize" || name == "Uncapitalize")) {
          auto conv = [&](T x) {
            if (Y(x).k != K::StrLit) return Y(x).k == K::Err ? tErr : Refs(x) ? x : tString;
            string v = strs[Y(x).a];
            const size_t to = name[0] == 'C' || name.size() == 12 ? 1 : v.size();
            const bool up = name[0] == 'U' && name.size() == 9 ? true : name[0] == 'C';
            for (size_t i = 0; i < to && i < v.size(); i++) v[i] = (char)(up ? toupper((uint8_t)v[i]) : tolower((uint8_t)v[i]));
            return Lit(K::StrLit, v);
          };
          if (a.k != K::Union) return conv(args[0]);
          std::vector<T> u = a.args;
          for (T& x : u) x = conv(x);
          return Union(std::move(u));
        }
      }
      return AliasType(s, std::move(args));
    }
    default: return tErr;
  }
}

// ---------------------------------------------------------------- written types
T Ctx::TypeOfNode(NH n, Env env) {
  if (!n) return tErr;
  if (Stop() || Deep()) return tErr;
  T r;
  if (Known(nodes_, n.key(), env, r)) return r;
  const size_t busy = busyAlias_.size();
  const int before = low_;
  low_ = INT_MAX;
  r = TypeOfNode0(n, env);
  if (busy) low_ = std::min(low_, before);  // inside of an alias being read, a recursive use of it is only a Lazy one
  else Keep(nodes_, n.key(), env, r, before);
  return r;
}

T Ctx::TypeOfNode0(NH n, Env env) {
  const Type& t = N(n);
  const Unit& u = U(n);
  const std::string_view name = u.atoms[t.name];
  auto list = [&](std::vector<T>& v) {
    for (uint32_t i = 0; i < t.args.count; i++) v.push_back(TypeOfNode(Sub(n, u.lists[t.args.first + i]), env));
  };
  switch (t.kind) {
    case TypeKind::Prim: {
      static const std::pair<const char*, T> prims[] = {{"string", tString}, {"number", tNumber}, {"boolean", tBoolean}, {"any", tAny},
        {"void", tVoid}, {"undefined", tUndefined}, {"null", tNull}, {"unknown", tUnknown}, {"never", tNever}, {"object", tObject},
        {"bigint", tBigInt}, {"symbol", tSymbol}, {"unique symbol", tSymbol}, {"*", tAny}};
      for (auto& p : prims)
        if (name == p.first) return p.second;
      if (name == "this") {
        if (const T b = EnvGet(env, kThisKey); b != kNone) return b;
        return ThisOf({n.f, n.id & kBody}, t.span.pos);
      }
      return tErr;
    }
    case TypeKind::Name: case TypeKind::Qualified: case TypeKind::Import: return NameType(n, env);
    case TypeKind::Array: return ArrayOf(TypeOfNode(Sub(n, t.a), env), name == "readonly");
    case TypeKind::Nullable: return Union({TypeOfNode(Sub(n, t.a), env), files[n.f].stub->js ? tNull : tUndefined});
    case TypeKind::Tuple: {
      Ty y;
      y.k = K::Tup, y.b = name == "readonly";
      for (uint32_t i = 0; i < t.args.count; i++) {
        NH e = Sub(n, u.lists[t.args.first + i]);
        if (!e) {
          y.args.push_back(tErr), y.list2.push_back(0);
          continue;
        }
        uint32_t fl = 0, nm = 0;
        if (N(e).kind == TypeKind::Other && N(e).args.count && u.atoms[N(e).name] == "...") fl |= kRest, e = Sub(e, u.lists[N(e).args.first]);
        if (e && N(e).kind == TypeKind::Named) nm = StrId(u.atoms[N(e).name]), e = Sub(e, N(e).a);
        if (e && N(e).kind == TypeKind::Nullable) fl |= kOptional, e = Sub(e, N(e).a);
        T x = TypeOfNode(e, env);
        if (fl & kRest) {
          x = Res(x);
          const Ty& r = Y(x);
          if (r.k == K::Arr) {
            x = r.a;
          } else if (r.k == K::Tup) {
            const Ty c = r;
            y.args.insert(y.args.end(), c.args.begin(), c.args.end()), y.list2.insert(y.list2.end(), c.list2.begin(), c.list2.end());
            continue;
          } else if (r.k == K::Param) {
            fl |= kSpread;
          }
        }
        y.args.push_back(x), y.list2.push_back((nm & kNameMask) | fl);
      }
      return New(std::move(y));
    }
    case TypeKind::Function: {
      Ty y;
      y.k = K::FnType, y.a = n.f, y.b = n.id, y.c = env;
      return New(std::move(y));
    }
    case TypeKind::Union: {
      std::vector<T> v;
      list(v);
      return Union(std::move(v));
    }
    case TypeKind::Intersection: {
      std::vector<T> v;
      list(v);
      return Inter(std::move(v));
    }
    case TypeKind::Object: {
      const DH d = Canon({n.f, t.decl | (n.id & kBody)});
      Ty y;
      y.k = K::Obj, y.a = d.f, y.b = d.id, y.c = env;
      return New(std::move(y));
    }
    case TypeKind::Literal:
      if (name.empty()) return tErr;
      if (name == "true") return tTrue;
      if (name == "false") return tFalse;
      if (name[0] == '"' || name[0] == '\'' || name[0] == '`') return Lit(K::StrLit, Unescape(name.substr(1, name.size() < 2 ? 0 : name.size() - 2)));
      return Lit(name.back() == 'n' && name.find('x') == name.npos ? K::BigLit : K::NumLit, NumText(name));
    case TypeKind::TypeOf: {
      std::function<T(NH, int)> value = [&](NH v, int depth) -> T {
        if (!v || depth > 60) return tErr;
        const Type& x = N(v);
        const std::string_view nm = U(v).atoms[x.name];
        if (x.kind == TypeKind::Import) {
          const S m = Module(v.f, nm, false);
          return m ? TypeOfSym(Whole(m)) : tErr;
        }
        if (x.kind == TypeKind::Qualified) {
          const T l = value(Sub(v, x.a), depth + 1);
          return PropType(l, nm);
        }
        if (x.kind != TypeKind::Name) return tErr;
        if (nm == "this") return ThisOf({v.f, v.id & kBody}, x.span.pos);
        if (nm == "undefined") return tUndefined;
        if (nm == "globalThis") return GlobalThis();
        const S s = Lookup(v.f, v.id & kBody, nm, x.nameSpan.pos, mValue).sym;
        return s ? TypeOfSym(s) : tErr;
      };
      return Regular(value(Sub(n, t.a), 0));
    }
    case TypeKind::KeyOf: {
      Ty y;
      y.k = K::KeyOf, y.a = TypeOfNode(Sub(n, t.a), env);
      return Eval(New(std::move(y)));
    }
    case TypeKind::Index: {
      Ty y;
      y.k = K::Idx, y.a = TypeOfNode(Sub(n, t.a), env), y.b = TypeOfNode(Sub(n, t.b), env);
      return Eval(New(std::move(y)));
    }
    case TypeKind::Named: return TypeOfNode(Sub(n, t.a), env);
    case TypeKind::Predicate: return t.span.pos == t.nameSpan.pos ? tBoolean : tVoid;
    case TypeKind::Other: {
      if (name == "?" && t.args.count == 4) {
        Ty y;
        y.k = K::Cond, y.a = n.f, y.b = n.id, y.c = env;
        return Eval(New(std::move(y)));
      }
      if (name.starts_with("in") && t.args.count >= 2) {
        Ty y;
        y.k = K::Map, y.a = n.f, y.b = n.id, y.c = env;
        return Eval(New(std::move(y)));
      }
      if (name.starts_with("`")) {
        Ty y;
        y.k = K::Tpl, y.a = StrId(name.substr(1));
        list(y.args);
        return Eval(New(std::move(y)));
      }
      if (name == "..." && t.args.count) return TypeOfNode(Sub(n, u.lists[t.args.first]), env);
      return tErr;
    }
    default: return tErr;
  }
}

T Ctx::ThisOf(DH inside, uint32_t pos) {
  const uint32_t bit = inside.id & kBody;
  const Unit& u = *I(inside.f, inside.id).u;
  DeclId best = kNone;
  auto it = std::upper_bound(u.decls.begin(), u.decls.end(), pos, [](uint32_t p, const Decl& d) { return p < d.span.pos; });
  for (DeclId d = (DeclId)(it - u.decls.begin()); d-- > 0;) {
    const Decl& x = u.decls[d];
    if (!x.span.has(pos)) continue;
    for (best = d; best != kNone && u.decls[best].kind != DeclKind::Class && u.decls[best].kind != DeclKind::Interface;) best = u.decls[best].parent;
    break;
  }
  if (best == kNone) return tErr;
  Ty t;
  t.k = K::This, t.a = SymOf({inside.f, best | bit});
  return New(std::move(t));
}

// ---------------------------------------------------------------- derived types
T Ctx::Res(T t) {
  for (int i = 0; i < 20 && Y(t).k == K::Lazy; i++) {
    const Ty y = Y(t);
    std::set<std::pair<S, std::vector<T>>> busy;
    busy.swap(busyAlias_);
    const uint64_t k = t;
    int index = 0;
    if (!Enter(busyCond_, k, 1, index)) return busy.swap(busyAlias_), tErr;
    const int before = low_;
    low_ = INT_MAX;
    t = AliasType(y.a, y.args);
    Leave(busyCond_, k, 1, index);
    low_ = std::min(low_, before);
    busy.swap(busyAlias_);
  }
  return t;
}

bool Ctx::Refs(T t) {
  std::unordered_set<T> seen;
  std::function<bool(T)> go = [&](T x) {
    if (!seen.insert(x).second || seen.size() > 300) return false;
    const Ty& y = Y(x);
    switch (y.k) {
      case K::Param: return true;
      case K::Obj: case K::FnType: case K::Fn: case K::Val: case K::Cond: case K::Map:
        for (auto& [k, v] : envs[y.c])
          if (k != kThisKey && go(v)) return true;
        if (y.k == K::Obj || y.k == K::Val || y.k == K::Fn || y.k == K::Map) return false;
        if (y.k == K::Cond || y.k == K::FnType) {  // names of its own around it?
          const NH n{y.a, y.b};
          std::function<bool(NH, int)> node = [&](NH m, int d) -> bool {
            if (!m || d > 20) return false;
            const Type& q = N(m);
            if (q.kind == TypeKind::Name) {
              const S s = TypeName(m, mType);
              if (s && D(First(s)).kind == DeclKind::TypeParam && !(D(First(s)).flags & F_Local) && EnvGet(y.c, First(s).key()) == kNone) return true;
            }
            if (node(Sub(m, q.a), d + 1) || node(Sub(m, q.b), d + 1)) return true;
            for (uint32_t i = 0; i < q.args.count; i++)
              if (node(Sub(m, U(m).lists[q.args.first + i]), d + 1)) return true;
            return false;
          };
          return node(n, 0);
        }
        return false;
      case K::Arr: case K::KeyOf: case K::Rest: return go(y.a);
      case K::Idx: return go(y.a) || go(y.b);
      default:
        for (T a : y.args)
          if (go(a)) return true;
        return false;
    }
  };
  return go(t);
}

T Ctx::Subst(T t, Env env) {
  if (!env || t <= tFalse) return t;
  if (Deep() || Stop()) return tErr;
  const Ty& y = Y(t);
  switch (y.k) {
    case K::StrLit: case K::NumLit: case K::BigLit: case K::BoolLit: case K::Enum: case K::EnumLit: return t;
    case K::Param: {
      const T b = EnvGet(env, DH{y.a, y.b}.key());
      return b == kNone ? t : b;
    }
    case K::This: {
      const T b = EnvGet(env, kThisKey);
      return b == kNone ? t : b;
    }
    default: break;
  }
  T r;
  if (Known(subst_, t, env, r)) return r;
  int index = 0;
  if (!Enter(busySubst_, t, env, index)) return t;
  const int before = low_;
  low_ = INT_MAX;
  Ty c = y;
  c.alias = 0, c.aliasArgs.clear();
  auto all = [&](std::vector<T>& v) {
    for (T& x : v) x = Subst(x, env);
  };
  r = t;
  switch (y.k) {
    case K::Union: all(c.args), r = Union(std::move(c.args)); break;
    case K::Inter: all(c.args), r = Inter(std::move(c.args)); break;
    case K::Ref: case K::Lazy: all(c.args), r = New(c); break;
    case K::Tup: {
      Ty d = c;
      d.args.clear(), d.list2.clear();
      for (size_t i = 0; i < c.args.size(); i++) {
        const T x = Res(Subst(c.args[i], env));
        if (c.list2[i] & kSpread) {
          const Ty& s = Y(x);
          if (s.k == K::Tup) {
            const Ty q = s;
            d.args.insert(d.args.end(), q.args.begin(), q.args.end()), d.list2.insert(d.list2.end(), q.list2.begin(), q.list2.end());
            continue;
          }
          d.args.push_back(s.k == K::Arr ? s.a : x), d.list2.push_back(s.k == K::Arr ? c.list2[i] & ~kSpread : c.list2[i]);
          continue;
        }
        d.args.push_back(x), d.list2.push_back(c.list2[i]);
      }
      r = New(d);
      break;
    }
    case K::Arr: c.a = Subst(c.a, env), r = New(c); break;
    case K::KeyOf: c.a = Subst(c.a, env), r = Eval(New(c)); break;
    case K::Rest: c.a = Subst(c.a, env), r = New(c); break;
    case K::Idx: c.a = Subst(c.a, env), c.b = Subst(c.b, env), r = Eval(New(c)); break;
    case K::Tpl: all(c.args), r = Eval(New(c)); break;
    case K::Obj: case K::FnType: case K::Fn: case K::Val: case K::Cond: case K::Map: {
      if ((y.k == K::Obj || y.k == K::Fn || y.k == K::Val) && !Generic(y.k == K::Val ? (syms[y.a].d.empty() ? DH() : First(y.a)) : DH{y.a, y.b})) break;
      std::vector<std::pair<uint64_t, T>> add;
      const std::vector<std::pair<uint64_t, T>> old = envs[y.c], now = envs[env];
      for (auto& [k, v] : old) add.push_back({k, Subst(v, env)});
      for (auto& [k, v] : now)
        if (EnvGet(y.c, k) == kNone) add.push_back({k, v});
      c.c = BindAll(0, add);
      if (c.c == y.c) break;
      r = New(c);
      if (y.k == K::Cond || y.k == K::Map) r = Eval(r);
      break;
    }
    default: break;
  }
  // the name of an alias stays, with its arguments
  if (y.alias && r != t) {
    const Ty& q = Y(r);
    if (q.k == y.k && !q.alias) {
      Ty z = q;
      z.alias = y.alias, z.aliasArgs = y.aliasArgs;
      all(z.aliasArgs);
      r = New(std::move(z));
    }
  } else if (y.alias && !y.aliasArgs.empty()) {
    std::vector<T> aa = y.aliasArgs;
    all(aa);
    if (aa != y.aliasArgs) {
      Ty z = Y(r);
      z.aliasArgs = aa;
      r = New(std::move(z));
    }
  }
  Leave(busySubst_, t, env, index);
  Keep(subst_, t, env, r, before);
  return r;
}

// Is the declaration inside of something with type parameters (or in a class: "this")?
bool Ctx::Generic(DH d) {
  if (!d) return false;
  auto [it, fresh] = generic_.try_emplace(d.key(), false);
  if (!fresh) return it->second;
  bool r = false;
  for (DH p = d; p && !r; p = Canon2(Parent(p))) {
    const DeclKind k = D(p).kind;
    if (k == DeclKind::Class || k == DeclKind::Interface) r = true;
    for (DeclId c : Kids(p))
      if (U(p).decls[c].kind == DeclKind::TypeParam) r = true;
    // what a lambda is given can be generic: its parameters have their types from there
  }
  return generic_[d.key()] = r;
}

T Ctx::Eval(T t) {
  t = Res(t);
  const K k = Y(t).k;
  if (k != K::Cond && k != K::Idx && k != K::KeyOf && k != K::Map && k != K::Tpl) return t;
  T r;
  if (Known(evals_, t, 0, r)) return r;
  if (Deep() || Stop()) return tErr;
  int index = 0;
  if (!Enter(busyCond_, t, 0, index)) return tErr;
  const int before = low_;
  low_ = INT_MAX;
  r = Eval0(t);
  Leave(busyCond_, t, 0, index);
  Keep(evals_, t, 0, r, before);
  return r;
}

T Ctx::Eval0(T t) {
  const Ty y = Y(t);
  switch (y.k) {
    case K::Tpl: {
      if (!y.a || strs[y.a] == "\2") return t;
      std::vector<string> done{""};
      const string& text = strs[y.a];
      size_t hole = 0;
      bool open = false;
      for (char c : text) {
        if (c != '\1') {
          for (auto& s : done) s += c;
          continue;
        }
        const T h = hole < y.args.size() ? Res(y.args[hole++]) : tErr;
        if (Bad(h)) return tString;
        std::vector<T> parts = Y(h).k == K::Union ? Y(h).args : std::vector<T>{h};
        if (h == tBoolean) parts = {tTrue, tFalse};
        std::vector<string> next;
        for (T p : parts) {
          const Ty& q = Y(p);
          string s;
          if (q.k == K::StrLit || q.k == K::NumLit) s = strs[q.a];
          else if (q.k == K::BoolLit) s = q.a ? "true" : "false";
          else if (q.k == K::Null) s = "null";
          else if (q.k == K::Undefined) s = "undefined";
          else open = true;
          for (auto& d : done)
            if (next.size() < 5000) next.push_back(d + s);
        }
        if (open) return t;
        done = std::move(next);
      }
      std::vector<T> v;
      for (auto& s : done) v.push_back(Lit(K::StrLit, s));
      return Union(std::move(v));
    }
    case K::KeyOf: {
      const T a = Res(y.a);
      const Ty& x = Y(a);
      switch (x.k) {
        case K::Err: return tErr;
        case K::Any: return Union({tString, tNumber, tSymbol});
        case K::Unknown: case K::Undefined: case K::Null: case K::Void: case K::NonPrim: return tNever;
        case K::Param: case K::Idx: case K::Cond: case K::This: case K::Lazy: return t;
        case K::Union: {
          std::vector<T> v;
          for (T p : std::vector<T>(x.args)) {
            Ty q;
            q.k = K::KeyOf, q.a = p;
            v.push_back(Eval(New(q)));
          }
          return Inter(std::move(v));
        }
        case K::Map: {  // the keys of { [K in X]: .. } are X
          const NH n{x.a, x.b};
          if (N(n).args.count == 2) {
            const T keys = Res(TypeOfNode(Sub(n, U(n).lists[N(n).args.first]), x.c));
            return keys;
          }
          break;
        }
        default: break;
      }
      std::vector<Prop> ps;
      Props(a, ps);
      std::vector<T> v;
      if (IndexSig(a, false) != tErr) v.push_back(tString), v.push_back(tNumber);
      else if (IndexSig(a, true) != tErr) v.push_back(tNumber);
      for (auto& p : ps) {
        if (p.sym && (D(First(p.sym)).flags & (F_Private | F_Protected))) continue;
        if (p.name.starts_with("[")) {
          v.push_back(tSymbol);
          continue;
        }
        const bool num = p.sym && !p.name.empty() && isdigit((uint8_t)p.name[0]) && p.name.find_first_not_of("0123456789.") == p.name.npos;
        v.push_back(Lit(num ? K::NumLit : K::StrLit, p.name));
      }
      return Union(std::move(v));
    }
    case K::Idx: {
      const T a = Eval(y.a), b = Eval(y.b);
      if (Bad(a) || Bad(b)) return tErr;
      if (Refs(a) || Refs(b)) {
        const K ka = Y(a).k, kb = Y(b).k;
        if (ka == K::Param || kb == K::Param || kb == K::KeyOf || ka == K::Idx || kb == K::Idx || ka == K::Cond || kb == K::Cond || ka == K::This || ka == K::Map) {
          if (ka == K::Map && kb == K::Param && N(NH{Y(a).a, Y(a).b}).args.count == 2) {  // what it says for K
            const NH n{Y(a).a, Y(a).b};
            const Env env = Y(a).c;
            const std::string_view how = U(n).atoms[N(n).name];
            const bool opt = how.find('?') != how.npos && how.find("-?") == how.npos;
            const T v = TypeOfNode(Sub(n, U(n).lists[N(n).args.first + 1]), Bind(env, MapKey(n), b));
            return opt && strictNull && !Bad(v) ? Union({v, tUndefined}) : v;
          }
          Ty z = y;
          z.a = a, z.b = b;
          return New(z);
        }
      }
      return IndexType(a, b);
    }
    case K::Cond: {
      const NH n{y.a, y.b};
      const Type& q = N(n);
      const List l = q.args;
      if (!awaited_) {  // Awaited<T> of the libraries is worked out directly
        awaited_ = {0, kBody};
        if (const S s = Global(home, "Awaited", mType))
          for (DH d : syms[s].d)
            if (IsLib(d) && D(d).kind == DeclKind::TypeAlias) awaited_ = {d.f, D(d).type | (d.id & kBody)};
      }
      if (n.f == awaited_.f && n.id == awaited_.id) {
        const T c = Eval(TypeOfNode(Sub(n, U(n).lists[l.first]), y.c));
        return Y(c).k == K::Param || (Y(c).k == K::Idx || Y(c).k == K::Cond) || (Y(c).k == K::Union && Refs(c)) ? t : Awaited(c);
      }
      auto arg = [&](int i) { return Sub(n, U(n).lists[l.first + i]); };
      const NH check = arg(0);
      const T c = Res(TypeOfNode(check, y.c));
      // over each member of a union, when what is checked is a type parameter
      if (check && N(check).kind == TypeKind::Name && Y(c).k == K::Union) {
        const S s = TypeName(check, mType);
        if (s && D(First(s)).kind == DeclKind::TypeParam && EnvGet(y.c, First(s).key()) != kNone) {
          std::vector<T> v;
          for (T p : std::vector<T>(Y(c).args)) {
            Ty z = y;
            z.alias = 0, z.aliasArgs.clear();
            z.c = Bind(y.c, First(s), p);
            const T r = Eval(New(z));
            v.push_back(r);
            if (Stop()) return tErr;
          }
          return Union(std::move(v));
        }
        if (s && D(First(s)).kind == DeclKind::TypeParam && c == tNever) return tNever;
      }
      if (c == tNever && N(check).kind == TypeKind::Name) return tNever;
      return CondType(c, arg(1), arg(2), arg(3), y.c, t);
    }
    case K::Map: {  // over arrays, tuples and primitives element by element
      const NH n{y.a, y.b};
      if (N(n).args.count != 2) return t;
      const NH keys = Sub(n, U(n).lists[N(n).args.first]);
      if (!keys || N(keys).kind != TypeKind::KeyOf) return t;
      const NH src = Sub(keys, N(keys).a);
      if (!src || N(src).kind != TypeKind::Name) return t;
      const T s = Res(TypeOfNode(src, y.c));
      const Ty x = Y(s);
      const NH val = Sub(n, U(n).lists[N(n).args.first + 1]);
      const DH k = MapKey(n);
      const string how(U(n).atoms[N(n).name]);
      switch (x.k) {
        case K::Arr: {
          const T e = TypeOfNode(val, Bind(y.c, k, tNumber));
          return ArrayOf(e, how.find("-r") != how.npos ? false : x.b || how.find('r') != how.npos);
        }
        case K::Tup: {
          Ty z = x;
          for (size_t i = 0; i < z.args.size(); i++) {
            z.args[i] = TypeOfNode(val, Bind(y.c, k, z.list2[i] & kRest ? tNumber : Lit(K::StrLit, std::to_string(i))));
            if (how.find("-?") != how.npos) z.list2[i] &= ~kOptional;
            else if (how.find('?') != how.npos && !(z.list2[i] & kRest)) z.list2[i] |= kOptional;
          }
          return New(std::move(z));
        }
        case K::Union: {
          std::vector<T> v;
          const S ps = TypeName(src, mType);
          if (!ps) return t;
          for (T p : x.args) {
            Ty z = y;
            z.alias = 0, z.aliasArgs.clear();
            z.c = Bind(y.c, First(ps), p);
            v.push_back(Eval(New(z)));
          }
          return Union(std::move(v));
        }
        case K::String: case K::Number: case K::Boolean: case K::Undefined: case K::Null: case K::StrLit: case K::NumLit:
        case K::BoolLit: case K::Any: case K::Unknown: case K::Symbol: case K::BigInt: case K::Never:
          return s == tUnknown ? t : s == tAny ? t : s;
        default: return t;
      }
    }
    default: return t;
  }
}

// The type parameter K of { [K in ..]: .. }.
DH Ctx::MapKey(NH n) {
  const Unit& u = U(n);
  const Span s = N(n).span;
  auto it = std::lower_bound(u.decls.begin(), u.decls.end(), s.pos, [](const Decl& d, uint32_t p) { return d.span.pos < p; });
  for (; it != u.decls.end() && it->span.pos < s.end(); ++it)
    if (it->kind == DeclKind::TypeParam && (it->flags & F_Local)) return Canon({n.f, (DeclId)(it - u.decls.begin()) | (n.id & kBody)});
  return {n.f, 0x7FFFFFF0};
}

// check extends ext ? yes : no
T Ctx::CondType(T check, NH ext, NH yes, NH no, Env env, T self) {
  if (Bad(check)) return tErr;
  // the names behind "infer"
  const Unit& u = U(ext);
  const Span s = N(ext).span;
  std::vector<DH> infer;
  auto it = std::lower_bound(u.decls.begin(), u.decls.end(), s.pos, [](const Decl& d, uint32_t p) { return d.span.pos < p; });
  for (; it != u.decls.end() && it->span.pos < s.end(); ++it)
    if (it->kind == DeclKind::TypeParam && (it->flags & F_Local)) infer.push_back(Canon({ext.f, (DeclId)(it - u.decls.begin()) | (ext.id & kBody)}));
  T e = Res(TypeOfNode(ext, env));
  if (Bad(e)) return tErr;
  if (Refs(check) && !(Y(check).k == K::Ref || Y(check).k == K::Arr || Y(check).k == K::Obj || Y(check).k == K::FnType)) return self;
  if (check == tAny && e != tAny && e != tUnknown) {
    Env en = env;
    for (DH d : infer) en = Bind(en, d, tUnknown);
    return Union({TypeOfNode(yes, en), TypeOfNode(no, env)});
  }
  Env bound = env;
  if (!infer.empty()) {
    std::vector<std::pair<uint64_t, std::vector<T>>> found;
    for (DH d : infer) found.push_back({First(SymOf(d)).key(), {}});
    InferTo(e, check, found, 0);
    std::vector<std::pair<uint64_t, T>> add;
    for (size_t i = 0; i < found.size(); i++) {
      T v = found[i].second.empty() ? tUnknown : Union(found[i].second);
      if (D(infer[i]).bases.count) {
        const T c = TypeOfNode({infer[i].f, U(infer[i]).lists[D(infer[i]).bases.first] | (infer[i].id & kBody)}, env);
        if (found[i].second.empty()) v = c;
        else if (Assignable(v, c) == Tri::No) return TypeOfNode(no, env);
      }
      add.push_back({found[i].first, v});
    }
    bound = BindAll(env, add);
    e = Subst(e, BindAll(0, add));
  }
  switch (Assignable(check, e)) {
    case Tri::Yes: return TypeOfNode(yes, bound);
    case Tri::No: return Refs(check) || Refs(e) ? self : TypeOfNode(no, env);
    default: return Refs(check) || Refs(e) ? self : tErr;
  }
}

// ---------------------------------------------------------------- views of types
T Ctx::Constraint(T p) {
  const Ty& y = Y(p);
  if (y.k == K::This) return InstanceOf(y.a);
  if (y.k == K::Param) {
    const DH d{y.a, y.b};
    if (!D(d).bases.count) return tUnknown;
    return Res(TypeOfNode({d.f, U(d).lists[D(d).bases.first] | (d.id & kBody)}, 0));
  }
  if (y.k == K::Idx) {
    const T a = Y(y.a).k == K::Param || Y(y.a).k == K::This ? Constraint(y.a) : y.a;
    T b = y.b;
    if (Y(b).k == K::Param) b = Constraint(b);
    if (Y(b).k == K::KeyOf && Y(b).a == y.a) {
      Ty k;
      k.k = K::KeyOf, k.a = a;
      b = Eval(New(k));
    }
    if (a == y.a && b == y.b) return tUnknown;
    Ty z;
    z.k = K::Idx, z.a = a, z.b = b;
    return Eval(New(std::move(z)));
  }
  if (y.k == K::KeyOf) return Union({tString, tNumber, tSymbol});
  if (y.k == K::Cond) {
    const NH n{y.a, y.b};
    const List l = N(n).args;
    return Union({TypeOfNode(Sub(n, U(n).lists[l.first + 2]), y.c), TypeOfNode(Sub(n, U(n).lists[l.first + 3]), y.c)});
  }
  return p;
}

T Ctx::Apparent(T t) {
  t = Eval(t);
  for (int i = 0; i < 12; i++) {
    const Ty& y = Y(t);
    switch (y.k) {
      case K::String: case K::StrLit: case K::Tpl:
        if (y.k == K::Tpl && strs[y.a] == "\2") return t;
        return GlobalRef(home, "String");
      case K::Number: case K::NumLit: return GlobalRef(home, "Number");
      case K::Boolean: case K::BoolLit: return GlobalRef(home, "Boolean");
      case K::BigInt: case K::BigLit: return GlobalRef(home, "BigInt");
      case K::Symbol: return GlobalRef(home, "Symbol");
      case K::NonPrim: return GlobalRef(home, "Object");
      case K::Enum: case K::EnumLit: {
        const T v = EnumBase(t);
        return Bad(v) ? tErr : GlobalRef(home, v == tString ? "String" : "Number");
      }
      case K::Param: case K::This: case K::Idx: case K::KeyOf: case K::Cond: {
        const T c = Eval(Constraint(t));
        if (c == t) return tUnknown;
        t = c;
        continue;
      }
      default: return t;
    }
  }
  return tErr;
}

// What the values of an enum are: string, number, or tErr when mixed.
T Ctx::EnumBase(T t) {
  const Ty& y = Y(t);
  auto one = [&](DH d) {
    const DH b = ToBody(d);
    const ExprId i = b ? D(b).init : 0;
    if (!i) return tNumber;
    const Expr& e = E({b.f, i});
    return e.kind == ExprKind::Literal && e.lit == Lit::String ? tString : e.kind == ExprKind::Template ? tString : tNumber;
  };
  if (y.k == K::EnumLit) return one(First(y.a));
  T r = 0;
  for (DH d : syms[y.a].d)
    for (DeclId k : Kids(d)) {
      const T v = one({d.f, k | (d.id & kBody)});
      if (r && r != v) return tErr;
      r = v;
    }
  return r ? r : tNumber;
}

T Ctx::NonNull(T t) {
  t = Eval(t);
  const Ty& y = Y(t);
  if (y.k == K::Undefined || y.k == K::Null || y.k == K::Void) return tNever;
  if (y.k != K::Union) return t;
  std::vector<T> v;
  for (T a : y.args)
    if (const K k = Y(a).k; k != K::Undefined && k != K::Null && k != K::Void) v.push_back(a);
  return v.size() == y.args.size() ? t : Union(std::move(v));
}

bool Ctx::HasNull(T t) {
  const Ty& y = Y(Res(t));
  if (y.k == K::Undefined || y.k == K::Null) return true;
  if (y.k == K::Union)
    for (T a : y.args)
      if (Y(a).k == K::Undefined || Y(a).k == K::Null) return true;
  return false;
}

T Ctx::Widen(T t) {
  const Ty& y = Y(t);
  switch (y.k) {
    case K::StrLit: return y.fresh ? tString : t;
    case K::NumLit: return y.fresh ? tNumber : t;
    case K::BigLit: return y.fresh ? tBigInt : t;
    case K::BoolLit: return y.fresh ? tBoolean : t;
    case K::EnumLit: {
      if (!y.fresh) return t;
      Ty e;
      e.k = K::Enum, e.a = y.b;
      return New(std::move(e));
    }
    case K::Union: {
      bool any = false;
      for (T a : y.args) any = any || Y(a).fresh;
      if (!any) return t;
      std::vector<T> v = y.args;
      for (T& a : v) a = Widen(a);
      return Union(std::move(v));
    }
    default: return t;
  }
}

T Ctx::EnumLitType(DH d) {
  Ty y;
  y.k = K::EnumLit, y.a = SymOf(d), y.b = SymOf(Canon2(Parent(d)));
  return New(std::move(y));
}

}  // namespace lang::ts
