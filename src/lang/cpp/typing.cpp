// C / C++ resolver: what written types mean, templates and their arguments (see binder.h).
#include "binder.h"

namespace lang::cpp {

static const uint32_t kStd = Inside(kGlobal, "std");

size_t Binder::TyHash::operator()(const Ty* t) const {
  uint64_t h = (uint64_t)t->k * 0x9E3779B97F4A7C15ull;
  auto mix = [&](uint64_t v) { h = (h ^ v) * 0x100000001B3ull, h ^= h >> 31; };
  mix(t->d.key()), mix((uint64_t)t->a << 32 | t->env), mix((uint64_t)t->name << 32 | t->hint);
  for (T a : t->args) mix(a);
  return (size_t)h;
}

T Binder::New(Ty t) {
  auto it = tyIx_.find(&t);
  if (it != tyIx_.end()) return it->second * 2;
  tyStore_.push_back(std::move(t));
  const uint32_t i = (uint32_t)ty.size();
  ty.push_back(&tyStore_.back());
  tyIx_[ty.back()] = i;
  return i * 2;
}

uint32_t Binder::StrId(sv s) {
  auto [it, fresh] = strIx_.try_emplace(string(s), (uint32_t)strs.size());
  if (fresh) strs.emplace_back(s);
  return it->second;
}

// "unsigned long long int" and the like by one name each.
T Binder::Prim(sv name) {
  bool uns = false, sig = false, chr = false, shrt = false, num = false;
  int lng = 0;
  sv other;
  for (sv rest = name; !rest.empty();) {
    const size_t c = rest.find(' ');
    const sv w = rest.substr(0, c);
    rest = c == rest.npos ? sv() : rest.substr(c + 1);
    if (w == "unsigned") uns = true;
    else if (w == "signed" || w == "__signed__") sig = true;
    else if (w == "char" || w == "__int8") chr = true;
    else if (w == "short" || w == "__int16") shrt = true;
    else if (w == "long") lng++;
    else if (w == "__int64") lng = 2;
    else if (w == "int" || w == "__int32") num = true;
    else if (!w.empty()) other = w;
  }
  Ty t;
  t.k = K::Prim;
  if (other == "_Bool") other = "bool";
  if (other == "auto") return 0;
  if (!other.empty()) t.name = StrId(other == "double" && lng ? "long double" : other);
  else if (chr) t.name = StrId(uns ? "unsigned char" : sig ? "signed char" : "char");
  else if (shrt) t.name = StrId(uns ? "unsigned short" : "short");
  else if (lng > 1) t.name = StrId(uns ? "unsigned long long" : "long long");
  else if (lng) t.name = StrId(uns ? "unsigned long" : "long");
  else t.name = StrId(uns ? "unsigned int" : "int");
  return New(std::move(t));
}

T Binder::Decay(T t) {
  t = Bare(NoRef(t));
  if (Y(t).k == K::Arr) return PtrTo(Y(t).a);
  return t;
}

T Binder::WithHint(T t, T hint) {
  if (!hint || Y(t).hint == hint) return t;
  Ty y = Y(t);
  y.hint = hint;
  return New(std::move(y)) | (t & 1);
}

bool Binder::Depends(T t, int depth) {
  const Ty& y = Y(t);
  if (depth > 12) return false;
  if (y.k == K::Param || y.k == K::Dep) return true;
  if (y.a && Depends(y.a, depth + 1)) return true;
  for (T a : y.args)
    if (Depends(a, depth + 1)) return true;
  return y.hint && Depends(y.hint, depth + 1);
}

bool Binder::Knows(T t, int depth) {
  const Ty& y = Y(t);
  if (y.k == K::Unknown) return false;
  if (depth > 12) return true;
  if ((y.k == K::Ptr || y.k == K::Ref || y.k == K::Arr || y.k == K::MemPtr) && !Knows(y.a, depth + 1)) return false;
  for (T a : y.args)
    if (!Knows(a, depth + 1)) return false;
  return true;
}

// ---------------------------------------------------------------- template parameters
const std::vector<DH>& Binder::TypeParams(DH d) {
  auto [it, fresh] = typeParams_.try_emplace(d.key());
  if (!fresh) return it->second;
  std::vector<DH> v;
  const Info& i = I(d);
  for (uint32_t k : i.Kids(d.id & ~kBody))
    if (i.u->decls[k].kind == DeclKind::TypeParam) v.push_back(Canon(Same(d, k)));
  return typeParams_[d.key()] = std::move(v);
}

// template <class U> void A<U>::f(): U is the T of A.
DH Binder::CanonParam(DH p) {
  p = Canon(p);
  if (auto it = params_.find(p.key()); it != params_.end()) return it->second;
  params_[p.key()] = p;
  const DH owner = Parent(p);
  if (!owner || !Outside(owner) || !D(owner).bases.count || IsClassKind(D(owner).kind)) return p;
  DH cls = QualifierClass(owner);
  NH n = {owner.f, I(owner).u->lists[D(owner).bases.first] | (owner.id & kBody)};
  for (int k = 0; cls && n && k < 16; k++) {
    const Type t = N(n);
    const auto params = TypeParams(cls);
    for (uint32_t i = 0; i < t.args.count && i < params.size(); i++) {
      const NH a = Sub(n, I(n).u->lists[t.args.first + i]);
      if (N(a).kind == TypeKind::Name && Str(a, N(a).name) == Name(p) && !Name(p).empty()) return params_[p.key()] = params[i];
    }
    n = Sub(n, t.a);
    cls = ClassAround(cls);
  }
  return p;
}

T Binder::EnvGet(Env env, DH param) const {
  if (!env) return 0;
  auto& v = envs[env];
  auto it = std::lower_bound(v.begin(), v.end(), param.key(), [](auto& a, uint64_t k) { return a.first < k; });
  return it != v.end() && it->first == param.key() ? it->second : 0;
}

Env Binder::Bind(Env env, const std::vector<std::pair<DH, T>>& add) {
  auto v = envs[env];
  for (auto& [d, t] : add) {
    auto it = std::lower_bound(v.begin(), v.end(), d.key(), [](auto& a, uint64_t k) { return a.first < k; });
    const T x = t ? t : tNothing();
    if (it != v.end() && it->first == d.key()) it->second = x;
    else v.insert(it, {d.key(), x});
  }
  auto [it, fresh] = envIx_.try_emplace(v, (Env)envs.size());
  if (fresh) envs.push_back(std::move(v));
  return it->second;
}

T Binder::Self(DH cls) {
  if (auto it = self_.find(cls.key()); it != self_.end()) return it->second;
  Ty y;
  y.k = D(cls).kind == DeclKind::Enum ? K::Enum : K::Class, y.d = cls;
  if (!D(cls).type && y.k == K::Class)
    for (DH p : TypeParams(cls)) {
      Ty a;
      a.k = K::Param, a.d = p;
      const T t = New(std::move(a));
      if (D(p).flags & F_Rest) {
        Ty pack;
        pack.k = K::Pack, pack.args = {t};
        y.args.push_back(New(std::move(pack)));
      } else {
        y.args.push_back(t);
      }
    }
  return self_[cls.key()] = New(std::move(y));
}

// ---------------------------------------------------------------- types the standard library computes
// What std::remove_reference_t<X> and its like are; false: not one of those, or not to be told.
static bool IsBuiltin(sv n) {
  static const std::unordered_set<sv> all{
      "void_t", "enable_if_t", "conditional_t", "decay_t", "remove_reference_t", "remove_cv_t", "remove_const_t", "remove_volatile_t", "remove_cvref_t",
      "_Remove_cvref_t", "add_const_t", "add_cv_t", "add_pointer_t", "add_lvalue_reference_t", "add_rvalue_reference_t", "remove_pointer_t",
      "remove_extent_t", "remove_all_extents_t", "type_identity_t", "is_same_v", "is_void_v", "is_pointer_v", "is_const_v", "is_reference_v",
      "is_lvalue_reference_v", "underlying_type_t", "make_unsigned_t", "make_signed_t", "common_type_t", "_SMF_control"};
  return all.count(n) > 0;
}

static T Builtin(Binder& b, sv n, const std::vector<T>& a) {
  auto flag = [&](bool v) { return b.ValOf(v ? "true" : "false"); };
  const T x = a.empty() ? 0 : a[0];
  if (n == "void_t") {
    for (T t : a)
      if (!b.Knows(t)) return 0;
    return b.Prim("void");
  }
  if (n == "enable_if_t") {
    if (b.Y(x).k == K::Val && b.strs[b.Y(x).name] == "false") return 0;
    return a.size() > 1 ? a[1] : b.Prim("void");
  }
  if (n == "conditional_t") {
    if (a.size() < 3) return 0;
    if (b.Y(x).k == K::Val) return b.strs[b.Y(x).name] == "true" ? a[1] : b.strs[b.Y(x).name] == "false" ? a[2] : 0;
    return a[1] == a[2] ? a[1] : 0;
  }
  if (!x && n != "add_pointer_t") return 0;
  const T plain = b.NoRef(x);
  if (n == "decay_t") return b.Decay(x);
  if (n == "remove_reference_t") return plain;
  if (n == "remove_cv_t" || n == "remove_const_t" || n == "remove_volatile_t") return b.Y(x).k == K::Ref ? x : Binder::Bare(x);
  if (n == "remove_cvref_t" || n == "_Remove_cvref_t") return Binder::Bare(plain);
  if (n == "add_const_t" || n == "add_cv_t") return b.Y(x).k == K::Ref ? x : Binder::Const(x);
  if (n == "add_pointer_t") return b.PtrTo(plain);
  if (n == "add_lvalue_reference_t" || n == "add_rvalue_reference_t") return b.RefTo(plain);
  if (n == "remove_pointer_t") return b.Y(x).k == K::Ptr ? b.Y(x).a : x;
  if (n == "remove_extent_t" || n == "remove_all_extents_t") return b.Y(x).k == K::Arr ? b.Y(x).a : x;
  if (n == "type_identity_t" || n == "_SMF_control") return x;  // (the latter: layers that only have special members)
  if (n == "is_same_v") return a.size() == 2 && b.Knows(a[0]) && b.Knows(a[1]) ? flag(a[0] == a[1]) : 0;
  if (n == "is_void_v") return b.Knows(x) ? flag(Binder::Bare(x) == b.Prim("void")) : 0;
  if (n == "is_pointer_v") return b.Knows(x) ? flag(b.Y(x).k == K::Ptr) : 0;
  if (n == "is_const_v") return b.Knows(x) ? flag(x & 1) : 0;
  if (n == "is_reference_v" || n == "is_lvalue_reference_v") return b.Knows(x) && n[3] == 'r' ? flag(b.Y(x).k == K::Ref) : 0;
  if (n == "make_unsigned_t" || n == "make_signed_t") {
    if (b.Y(x).k != K::Prim) return 0;
    sv p = b.strs[b.Y(x).name];
    if (p.starts_with("unsigned ")) p.remove_prefix(9);
    if (p.starts_with("signed ")) p.remove_prefix(7);
    return b.Prim(n[5] == 'u' ? "unsigned " + string(p) : p == "char" ? "signed char" : string(p));
  }
  if (n == "common_type_t") {
    for (T t : a)
      if (t != x) return 0;
    return x;
  }
  return 0;
}

// ---------------------------------------------------------------- putting in what parameters stand for
T Binder::Subst(T t, Env env) {
  if (!env || !t || Deep() || Stop()) return t;
  const Ty y = Y(t);
  const T c = t & 1;
  auto [it, fresh] = nodes_.try_emplace({(uint64_t)t | 1ull << 63, env}, t);
  if (!fresh) return it->second;
  auto list = [&](const std::vector<T>& v) {
    std::vector<T> r;
    for (T a : v) {
      const T s = Subst(a, env);
      if (Y(a).k == K::Param && Y(s).k == K::Pack) r.insert(r.end(), Y(s).args.begin(), Y(s).args.end());
      else r.push_back(s);
    }
    return r;
  };
  T r = t;
  switch (y.k) {
    case K::Param: {
      const T g = EnvGet(env, y.d);
      r = g == tNothing() ? 0 : g ? g : t;
      break;
    }
    case K::Dep: {
      const std::vector<T> args = list(y.args);
      const string name = strs[y.name];
      if (!y.a) {
        bool dep = false;
        for (T a : args) dep = dep || Depends(a);
        if (dep) {
          Ty n = y;
          n.args = args;
          r = New(std::move(n));
        } else {
          r = Builtin(*this, name, args);
        }
        break;
      }
      const T base = Subst(y.a, env);
      Ty n = y;
      n.a = base, n.args = args;
      r = MemberType(base, name, args, !args.empty());
      break;
    }
    case K::Unknown:
      if (!y.hint) return t;
      [[fallthrough]];
    default: {
      Ty n = y;
      n.a = Subst(y.a, env);
      if (y.k == K::Ref && Y(n.a).k == K::Ref) return nodes_[{(uint64_t)t | 1ull << 63, env}] = n.a;
      n.args = list(y.args);
      n.hint = y.hint ? Subst(y.hint, env) : 0;
      if (y.env) {
        std::vector<std::pair<DH, T>> add;
        for (auto& [k, v] : std::vector<std::pair<uint64_t, T>>(envs[y.env])) add.push_back({DH{(uint32_t)(k >> 32), (uint32_t)k}, Subst(v, env)});
        n.env = Bind(y.env, add);
      } else if (y.k == K::Class) {
        n.env = Around(y.d, env);
      }
      r = New(std::move(n));
    }
  }
  if (Y(r).k != K::Ref) r |= c;
  return nodes_[{(uint64_t)t | 1ull << 63, env}] = r;
}

// Of `env`, what a class nested in templates needs to know.
Env Binder::Around(DH cls, Env env) {
  if (!env) return 0;
  std::vector<std::pair<DH, T>> keep;
  for (DH p = ClassAround(cls); p; p = ClassAround(p))
    for (DH q2 : TypeParams(p))
      if (const T t = EnvGet(env, q2)) keep.push_back({q2, t});
  return keep.empty() ? 0 : Bind(0, keep);
}

// ---------------------------------------------------------------- nodes
std::vector<T> Binder::ArgsOf(NH n, Env env) {
  std::vector<T> v;
  const List l = N(n).args;
  for (uint32_t i = 0; i < l.count; i++) v.push_back(TypeOfNode(Sub(n, I(n).u->lists[l.first + i]), env));
  return v;
}

T Binder::TypeOfNode(NH n, Env env) {
  if (!n || Deep() || Stop()) return 0;
  T t = 0;
  if (auto it = nodes_.find({n.key(), 0}); it != nodes_.end()) {
    t = it->second;
  } else {
    Busy b(busyNode_, n.key());
    if (!b.ok) return 0;
    t = TypeOfNode0(n, 0);
    if (!stopped) nodes_[{n.key(), 0}] = t;
  }
  return env ? Subst(t, env) : t;
}

T Binder::TypeOfNode0(NH n, Env) {
  const Type t = N(n);
  switch (t.kind) {
    case TypeKind::Prim: return Prim(Str(n, t.name));
    case TypeKind::Pointer:
    case TypeKind::Ref:
    case TypeKind::Array: {
      T e = TypeOfNode(Sub(n, t.a));
      if (t.b) {  // to a member
        const T c = TypeOfNode(Sub(n, t.b));
        return t.kind == TypeKind::Pointer && c ? MemberPtr(e, c) : 0;
      }
      if (t.name) e = Const(e);
      if (t.kind == TypeKind::Array) return ArrOf(e);
      if (t.kind == TypeKind::Pointer) return PtrTo(e);
      return Y(e).k == K::Ref ? e : RefTo(e);
    }
    case TypeKind::Function: {
      Ty y;
      y.k = K::Fn, y.a = TypeOfNode(Sub(n, t.a));
      y.args = ArgsOf(n, 0);
      return New(std::move(y));
    }
    case TypeKind::Object: {
      if (t.decl == kNone) return 0;
      Ty y;
      y.k = K::Class, y.d = Canon({n.f, t.decl | (n.id & kBody)});
      return New(std::move(y));
    }
    case TypeKind::Literal: {
      const sv s = Str(n, t.name);
      if (s.empty() || !(isdigit((unsigned char)s[0]) || s == "true" || s == "false" || s[0] == '\'')) return 0;
      return ValOf(s);
    }
    case TypeKind::TypeOf: {
      const NH a = Sub(n, t.a);
      const Found f = NodeName(a, 0);
      if (f.v.empty()) return 0;
      const Mem& m = f.v[0];
      if (IsFn(D(m.d).kind) && f.v.size() > 1) return 0;
      return DeclType(m);
    }
    case TypeKind::Name:
    case TypeKind::Qualified: break;
    default: return 0;
  }
  const string name(Str(n, t.name));
  const bool given = t.args.count || t.span.end() > t.nameSpan.end();
  if (t.kind == TypeKind::Qualified) {
    const NH left = Sub(n, t.a);
    const TypeKind lk = N(left).kind;
    const bool space = (lk == TypeKind::Name || lk == TypeKind::Qualified) && NodeName(left, L_Type | L_Space).space;
    if (!space) {
      const T base = TypeOfNode(left);
      return MemberType(base, name, ArgsOf(n, 0), given);
    }
  }
  const Found f = NodeName(n, L_Type);
  if (!f) {
    if (IsBuiltin(name)) return Later(name, ArgsOf(n, 0));
    if (name == "size_t") return Prim("unsigned long long");
    if (t.kind != TypeKind::Name || given) return 0;
    if (const DeclId s = I(n).ScopeAt(t.nameSpan.pos); s != kNone && (IsClassKind(D({n.f, s | (n.id & kBody)}).kind) || ClassAround({n.f, s | (n.id & kBody)}))) {
      const Found c = NodeName(n, 0);
      if (c.v.size() == 1 && c.v[0].in) return Constant(c.v[0]);
      if (!c.v.empty()) return 0;
    }
    return MacroAsType(n.f, name);
  }
  return TypeOfFound(f, n, 0);
}

// std::x<args> by what is known of it, now or when the arguments are.
T Binder::Later(sv name, std::vector<T> args) {
  bool dep = false;
  for (T a : args) dep = dep || Depends(a);
  if (!dep) return Builtin(*this, name, args);
  Ty y;
  y.k = K::Dep, y.name = StrId(name), y.args = std::move(args);
  return New(std::move(y));
}

// #define WNDCLASSEX WNDCLASSEXW
T Binder::MacroAsType(uint32_t f, sv name) {
  T r = 0;
  Busy busy(busyNode_, 1ull << 63 | HashOn(1, name));
  if (!busy.ok) return 0;
  const std::vector<Mem> all = Macro(f, name).v;
  for (auto& m : all) {
    const Decl& d = D(m.d);
    const sv t = Text(m.d.f);
    if (!d.body.len || d.body.end() > t.size()) return 0;
    const sv s = t.substr(d.body.pos, d.body.len);
    if (!std::all_of(s.begin(), s.end(), [](char c) { return isalnum((unsigned char)c) || c == '_'; })) return 0;
    const Found& x = InSpace(f, kGlobal, s, false);
    const T k = !x.v.empty() && IsType(D(x.v[0].d).kind) ? TypeOfFound(x, {}, 0) : MacroAsType(f, s);
    if (r && k != r) return 0;
    r = k;
  }
  return r;
}

// static constexpr bool x = Traits::x; what a member stands for as an argument of a template
T Binder::Constant(const Mem& m) {
  const Decl& d = D(m.d);
  Busy busy(busyNode_, 1ull << 63 | m.d.key());
  if (!busy.ok || d.kind != DeclKind::Field || !(d.flags & F_Static) || Deep()) return 0;
  const sv t = Text(m.d.f);
  if (d.span.end() > t.size()) return 0;
  sv s = t.substr(d.nameSpan.end(), d.span.end() - d.nameSpan.end());
  s = s.substr(std::min(s.find('='), s.size()));
  if (s.empty()) return 0;
  s.remove_prefix(1);
  while (!s.empty() && (s.back() == ';' || s.back() <= ' ')) s.remove_suffix(1);
  while (!s.empty() && s.front() <= ' ') s.remove_prefix(1);
  if (s == "true" || s == "false") return ValOf(s);
  if (s.empty() || !std::all_of(s.begin(), s.end(), [](char c) { return isalnum((unsigned char)c) || c == '_' || c == ':'; })) return 0;
  const size_t c = s.find("::");
  const sv first = s.substr(0, c), last = c == s.npos ? sv() : s.substr(c + 2);
  if (last.find(':') != last.npos) return 0;
  if (isdigit((unsigned char)first[0])) return ValOf(first);
  T r = 0;
  for (DH p : TypeParams(PartOf(m.in).d))
    if (Name(p) == first) {
      Ty y;
      y.k = K::Param, y.d = CanonParam(p);
      r = New(std::move(y));
    }
  if (!r) return 0;
  r = Subst(r, EnvIn(m.in));
  return last.empty() ? r : MemberType(r, last, {}, false);
}

T Binder::MemberType(T base, sv name, std::vector<T> args, bool given) {
  base = Bare(NoRef(base));
  const Ty& y = Y(base);
  auto dep = [&] {
    Ty r;
    r.k = K::Dep, r.a = base, r.name = StrId(name), r.args = args;
    return New(std::move(r));
  };
  if (y.k == K::Param || y.k == K::Dep) return dep();
  if (y.k == K::Unknown || !base) return 0;
  const bool open = y.k == K::Class && Depends(base);
  if (open && !D(y.d).type && !Specs(y.d).empty()) return dep();
  const Found f = Member(base, name, L_Type);
  if (f.v.empty()) {
    const Found v = Member(base, name);
    if (v.v.size() == 1 && v.v[0].in) return Constant(v.v[0]);
    return open ? dep() : 0;
  }
  return TypeOfFound(f, {}, 0, &args, given);
}

T Binder::TypeOfFound(const Found& f, NH at, Env, const std::vector<T>* args, bool given) {
  if (f.type) return f.type;
  if (f.v.empty()) return 0;
  // of several declarations of a class the template itself, not one of its specializations
  const Mem* m = nullptr;
  for (auto& x : f.v) {
    const Decl& d = D(x.d);
    if (!IsType(d.kind)) continue;
    if (!m || (D(m->d).type && IsClassKind(D(m->d).kind) && !d.type)) m = &x;
  }
  if (!m) return 0;
  const DH d = m->d;
  const Decl& x = D(d);
  if (x.kind == DeclKind::TypeParam) {
    Ty y;
    y.k = K::Param, y.d = CanonParam(d);
    return New(std::move(y));
  }
  std::vector<T> own;
  if (!args && at) {
    const Type& t = N(at);
    given = t.args.count || t.span.end() > t.nameSpan.end();
    if (given) own = ArgsOf(at, 0);
    args = &own;
  }
  if (!given && IsClassKind(x.kind)) {
    // the name of a class inside of itself
    if (m->in && Y(m->in).k == K::Class && PartOf(m->in).d == d) return Bare(m->in);
    const DH def = ClassDef(d);
    if (at && !TypeParams(def).empty()) {
      const Info& i = I(at);
      const DeclId s = i.ScopeAt(N(at).nameSpan.pos);
      for (DH c = s == kNone ? DH() : DH{at.f, s | (at.id & kBody)}; c;) {
        c = IsClassKind(D(c).kind) && c.id != kNone && ClassDef(Canon(c)) == def ? def : ClassAround(c);
        if (c == def) return Self(def);
      }
    }
  }
  if (x.kind == DeclKind::TypeAlias && m->in)
    if (const T s = Shortcut(m->in, Name(d))) return s;
  return TypeFrom(d, args ? *args : std::vector<T>(), given, EnvIn(m->in));
}

// The template arguments as far as they are written, defaults, and what is left for a pack.
std::vector<T> Binder::FillArgs(DH d, std::vector<T> args, bool given, Env env) {
  const std::vector<DH> ps = TypeParams(d);
  std::vector<T> out;
  std::vector<std::pair<DH, T>> now;
  for (size_t i = 0; i < ps.size(); i++) {
    T t = 0;
    const Decl p = D(ps[i]);
    if (p.flags & F_Rest) {
      Ty pack;
      pack.k = K::Pack;
      if (args.size() == i + 1 && Y(args[i]).k == K::Pack) pack = Y(args[i]);
      else if (args.size() > i) pack.args.assign(args.begin() + i, args.end());
      t = given ? New(std::move(pack)) : 0;
      args.resize(std::min(args.size(), i));
    } else if (i < args.size()) {
      t = args[i];
    } else if (given) {
      DH from = ps[i];
      if (!(p.flags & F_Optional) && IsClassKind(D(d).kind) && !(d.id & kBody)) {  // a declaration in front of it can have the default
        for (auto& m : InSpace(d.f, SpaceOf(d), Name(d), false).v) {
          if (!IsClassKind(D(m.d).kind) || D(m.d).type) continue;
          const auto& o = TypeParams(m.d);
          if (i < o.size() && D(o[i]).flags & F_Optional) {
            from = o[i];
            for (size_t k = 0; k < i && k < o.size(); k++) now.push_back({o[k], out[k]});
            break;
          }
        }
      }
      const Decl& q2 = D(from);
      if (q2.kind == DeclKind::TypeParam && q2.type && !(q2.flags & F_Const)) {
        t = TypeOfNode(TypeNode(from), Bind(env, now));
      } else if (q2.flags & F_Const) {
        sv s = Text(from.f).substr(std::min<size_t>(q2.span.pos, Text(from.f).size()), q2.span.len);
        const size_t e = s.find('=');
        s = e == s.npos ? sv() : s.substr(e + 1);
        while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
        if (s == "true" || s == "false" || (!s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }))) t = ValOf(s);
      }
    }
    out.push_back(t);
    now.push_back({ps[i], t});
  }
  return out;
}

T Binder::TypeFrom(DH d, std::vector<T> args, bool given, Env env) {
  const Decl x = D(d);
  if (x.kind == DeclKind::Enum) {
    Ty y;
    y.k = K::Enum, y.d = ClassDef(d);
    return New(std::move(y));
  }
  if (x.kind == DeclKind::TypeAlias) {
    if (InStd(d) && IsBuiltin(Name(d))) return Later(Name(d), std::move(args));
    if (!x.type) return 0;
    T t = TypeOfNode(TypeNode(d));
    const std::vector<DH> ps = TypeParams(d);
    if (!ps.empty()) {
      args = FillArgs(d, std::move(args), true, env);
      std::vector<std::pair<DH, T>> add;
      for (size_t i = 0; i < ps.size(); i++) add.push_back({ps[i], args[i]});
      env = Bind(env, add);
    }
    if (env) t = Subst(t, env);
    return x.flags & F_Readonly && Y(t).k != K::Ref ? Const(t) : t;
  }
  if (!IsClassKind(x.kind)) return 0;
  Ty y;
  y.k = K::Class, y.d = ClassDef(d);
  if (D(y.d).type) return New(std::move(y));  // a specialization itself
  if (!TypeParams(y.d).empty()) y.args = FillArgs(y.d, std::move(args), given, env);
  y.env = Around(y.d, env);
  return New(std::move(y));
}

// ---------------------------------------------------------------- specializations
const std::vector<DH>& Binder::Specs(DH d) {
  if (auto it = specs_.find(d.key()); it != specs_.end()) return it->second;
  specs_[d.key()];
  std::vector<DH> v;
  if (!TypeParams(d).empty() && !(d.id & kBody) && !(D(d).flags & F_Local)) {
    const DH p = Parent(d);
    auto add = [&](DH o) {
      if (IsClassKind(D(o).kind) && D(o).type && D(o).body.len && !IsOff(o)) v.push_back(o);
    };
    if (p && IsClassKind(D(p).kind)) {
      auto [b, e] = I(p).Named(p.id, D(d).name);
      for (; b != e; ++b) add({d.f, b->d});
    } else {
      const std::vector<Mem> all = InSpace(d.f, SpaceOf(d), Name(d), false).v;
      for (auto& m : all) add(m.d);
    }
  }
  return specs_[d.key()] = std::move(v);
}

Binder::Part Binder::PartOf(T cls) {
  cls = Bare(NoRef(cls));
  const Ty y = Y(cls);
  if (y.k == K::Enum) return {y.d};
  if (y.k != K::Class) return {};
  if (auto it = parts_.find(cls); it != parts_.end()) return it->second;
  Part r{y.d, y.env};
  if (D(y.d).type) return parts_[cls] = r;
  const std::vector<DH> ps = TypeParams(y.d);
  std::vector<std::pair<DH, T>> add;
  for (size_t i = 0; i < ps.size(); i++) add.push_back({ps[i], i < y.args.size() ? y.args[i] : 0});
  for (auto& a : add)
    if (!a.second) a.second = tNothing();
  r.env = Bind(y.env, add);
  parts_[cls] = r;
  if (cls == Self(y.d)) return r;
  Busy busy(busyPart_, cls);
  if (!busy.ok || ps.empty()) return r;
  // the specialization that fits, the closest one of several
  const std::vector<DH> specs = Specs(y.d);
  std::vector<T> flat;
  for (T a : y.args)
    if (Y(a).k == K::Pack) flat.insert(flat.end(), Y(a).args.begin(), Y(a).args.end());
    else flat.push_back(a);
  DH best;
  std::vector<std::pair<DH, T>> bestBound;
  std::vector<T> bestPattern;
  for (DH s : specs) {
    if (Stop()) break;
    const std::vector<T> pattern = FillArgs(y.d, ArgsOf(TypeNode(s), 0), true, 0);
    std::vector<T> pat;
    for (T a : pattern)
      if (Y(a).k == K::Pack) pat.insert(pat.end(), Y(a).args.begin(), Y(a).args.end());
      else pat.push_back(a);
    std::vector<std::pair<DH, T>> bound;
    if (MatchAll(pat, flat, bound, false) != 2) continue;
    if (best) {
      std::vector<std::pair<DH, T>> x;
      if (MatchAll(bestPattern, pat, x, false) != 2) continue;  // not closer than the one before
    }
    best = s, bestBound = std::move(bound), bestPattern = std::move(pat);
  }
  if (best) r = {best, Bind(y.env, bestBound)};
  return parts_[cls] = r;
}

int Binder::MatchAll(const std::vector<T>& p, const std::vector<T>& a, std::vector<std::pair<DH, T>>& bound, bool deduce, int depth) {
  int r = 2;
  size_t i = 0;
  for (; i < p.size(); i++) {
    const Ty y = Y(p[i]);
    if (y.k == K::Param && D(y.d).flags & F_Rest && i + 1 == p.size()) {
      Ty pack;
      pack.k = K::Pack;
      if (a.size() > i) pack.args.assign(a.begin() + i, a.end());
      bound.push_back({y.d, New(std::move(pack))});
      return r;
    }
    if (y.k == K::Pack && i + 1 == p.size()) {
      std::vector<T> rest(a.begin() + std::min(i, a.size()), a.end());
      if (rest.size() == 1 && Y(rest[0]).k == K::Pack) rest = Y(rest[0]).args;
      return std::min(r, MatchAll(y.args, rest, bound, deduce, depth + 1));
    }
    if (i >= a.size()) return 0;
    r = std::min(r, Match(p[i], a[i], bound, deduce, depth + 1));
    if (!r) return 0;
  }
  return i == a.size() ? r : 0;
}

int Binder::Match(T p, T a, std::vector<std::pair<DH, T>>& bound, bool deduce, int depth) {
  if (depth > 24 || Deep()) return 1;
  const Ty y = Y(p), z = Y(a);
  if (y.k == K::Param) {
    if (p & 1) {  // const T
      if (!(a & 1) && a && !deduce) return 0;
      a = Bare(a);
    }
    for (auto& [d, t] : bound)
      if (d == y.d) return !t || !a ? 1 : t == a || (deduce && Bare(t) == Bare(a)) ? 2 : deduce && (!Knows(t) || !Knows(a)) ? 1 : 0;
    bound.push_back({y.d, a});
    return a ? 2 : 1;
  }
  if (!p || !a || y.k == K::Unknown || z.k == K::Unknown) return 1;
  if (y.k == K::Dep || z.k == K::Dep) return 1;
  if (z.k == K::Param) return deduce ? 1 : 0;
  if (!deduce && (p & 1) != (a & 1)) return 0;
  if (y.k != z.k) return 0;
  switch (y.k) {
    case K::Ptr: case K::Ref: case K::Arr: return Match(y.a, z.a, bound, deduce, depth + 1);
    case K::MemPtr:
    case K::Fn: {
      const int r = Match(y.a, z.a, bound, deduce, depth + 1);
      return std::min(r, MatchAll(y.args, z.args, bound, deduce, depth + 1));
    }
    case K::Class: {
      if (y.d == z.d) return MatchAll(y.args, z.args, bound, deduce, depth + 1);
      if (!deduce) return 0;
      std::vector<T> bases;
      Bases(a, bases);
      int r = 0;
      for (T b : bases) {
        if (!b) {
          r = std::max(r, 1);
          continue;
        }
        auto save = bound;
        const int m = Match(p, b, bound, deduce, depth + 1);
        if (m == 2) return 2;
        r = std::max(r, m);
        bound = std::move(save);
      }
      return r;
    }
    default: return Bare(p) == Bare(a) ? 2 : 0;
  }
}

void Binder::Bases(T cls, std::vector<T>& out) {
  cls = Bare(cls);
  if (auto it = bases_.find(cls); it != bases_.end()) {
    out.insert(out.end(), it->second.begin(), it->second.end());
    return;
  }
  Busy busy(busyBase_, cls);
  if (!busy.ok) return;
  const Part p = PartOf(cls);
  std::vector<T> v;
  if (p.d && IsClassKind(D(p.d).kind)) {
    const List l = D(p.d).bases;
    for (uint32_t i = 0; i < l.count; i++) {
      const T t = NoRef(TypeOfNode({p.d.f, I(p.d).u->lists[l.first + i] | (p.d.id & kBody)}, p.env));
      if (Y(t).k == K::Pack) {
        for (T a : Y(t).args) v.push_back(Y(a).k == K::Class ? Bare(a) : 0);
      } else {
        v.push_back(Y(t).k == K::Class && Bare(t) != cls ? Bare(t) : 0);
      }
    }
  }
  out.insert(out.end(), v.begin(), v.end());
  bases_[cls] = std::move(v);
}

// ---------------------------------------------------------------- the standard library
bool Binder::InStd(DH d) { return d && SpaceOf(d) == kStd; }

bool Binder::IsStd(T t, sv name) {
  const Ty& y = Y(t);
  return y.k == K::Class && Name(y.d) == name && InStd(y.d);
}

T Binder::Alias(T cls, sv name) {
  const Found f = Member(cls, name, L_Type);
  if (f.v.empty()) return 0;
  return TypeOfFound(f, {}, 0);
}

// Its containers say what they hold in ways that take a whole compiler to work out; value_type is plain in most of them.
T Binder::Shortcut(T cls, sv alias) {
  static const std::unordered_set<sv> names{"iterator", "const_iterator", "reverse_iterator", "const_reverse_iterator", "local_iterator", "const_local_iterator",
                                            "reference", "const_reference", "pointer", "const_pointer"};
  if (!names.count(alias) || Y(cls).k != K::Class || !InStd(Y(cls).d)) return 0;
  const DH d = Y(cls).d;
  const Found f = Member(cls, alias, L_Type);
  if (f.v.empty()) return 0;
  const Mem m = f.v[0];
  if (D(m.d).kind != DeclKind::TypeAlias) return 0;
  T value = 0;
  if (Name(d) == "unique_ptr") {
    if (alias != "pointer" || Y(cls).args.empty() || !Y(cls).args[0]) return 0;
    value = Y(cls).args[0];
    if (Y(value).k == K::Arr) value = Y(value).a;
  } else {
    value = Alias(cls, "value_type");
  }
  if (!value) return 0;
  const bool constant = alias.starts_with("const_");
  if (constant) value = Const(value);
  if (alias.ends_with("pointer")) return PtrTo(value);
  if (alias.ends_with("reference")) return RefTo(value);
  Busy busy(busyNode_, (uint64_t)cls << 32 | HashOn(1, alias));
  if (!busy.ok) return 0;
  const T t = D(m.d).type ? TypeOfNode(TypeNode(m.d), EnvIn(m.in)) : 0;
  return WithHint(Y(t).k == K::Class || Y(t).k == K::Ptr ? t : 0, value);
}

static bool Points(Binder& b, T t) {
  for (sv n : {"unique_ptr", "shared_ptr", "optional", "auto_ptr"})
    if (b.IsStd(t, n)) return !b.Y(t).args.empty() && b.Y(t).args[0];
  return false;
}

T Binder::PointeeOf(T t) {
  t = NoRef(t);
  const Ty& y = Y(t);
  if (y.hint) return y.hint;
  if (y.k == K::Ptr || y.k == K::Arr) return y.a;
  if (y.k != K::Class) return 0;
  if (Points(*this, t)) return Y(y.args[0]).k == K::Arr ? Y(y.args[0]).a : y.args[0];
  const Found f = Member(t, "operator*");
  for (auto& m : f.v)
    if (SigOf(m).ps.empty()) return NoRef(ReturnType(m.d, EnvIn(m.in)));
  return 0;
}

T Binder::Arrow(T t) {
  for (int i = 0; i < 6; i++) {
    t = NoRef(t);
    const Ty& y = Y(t);
    if (y.hint) return y.hint;
    if (y.k == K::Ptr || y.k == K::Arr) return y.a;
    if (y.k != K::Class) return 0;
    if (Points(*this, t)) return Y(y.args[0]).k == K::Arr ? Y(y.args[0]).a : y.args[0];
    const Found f = Member(t, "operator->");
    if (f.v.empty()) return 0;
    t = ReturnType(f.v[0].d, EnvIn(f.v[0].in));
  }
  return 0;
}

T Binder::ElementOf(T t) {
  t = NoRef(t);
  const Ty y = Y(t);
  if (y.k == K::Arr) return y.a;
  if (y.k == K::Init) return y.args.empty() ? 0 : y.args[0];
  if (y.k != K::Class) return 0;
  T e = 0;
  if (InStd(y.d)) e = Alias(t, "value_type");
  if (!e) {
    const Found f = Member(t, "begin");
    if (!f.v.empty()) e = PointeeOf(ReturnType(f.v[0].d, EnvIn(f.v[0].in)));
    if (!e) e = Alias(t, "value_type");
  }
  return t & 1 ? Const(e) : e;
}

// ---------------------------------------------------------------- declarations
T Binder::DeclType(Mem m) {
  const DH d = m.d;
  if (!d || Deep() || Stop()) return 0;
  const Decl x = D(d);
  switch (x.kind) {
    case DeclKind::Class: case DeclKind::Struct: case DeclKind::Interface: case DeclKind::Object: case DeclKind::Enum: case DeclKind::TypeAlias: {
      Found f;
      f.v.push_back(m);
      return TypeOfFound(f, {}, 0);
    }
    case DeclKind::TypeParam: {
      if (x.flags & F_Const) return TypeOfNode(TypeNode(d));
      Found f;
      f.v.push_back(m);
      return TypeOfFound(f, {}, 0);
    }
    case DeclKind::EnumMember: {
      const DH p = Parent(d);
      if (!p) return 0;
      Ty y;
      y.k = K::Enum, y.d = Canon(p);
      return New(std::move(y));
    }
    case DeclKind::Macro: return MacroType(d, false);
    case DeclKind::Label: case DeclKind::Namespace: return 0;
    default: break;
  }
  T t = 0;
  if (IsFn(x.kind)) {
    const Sig s = SigOf(m);
    Ty y;
    y.k = K::Fn, y.a = ReturnType(d, EnvIn(m.in));
    for (auto& p : s.ps) y.args.push_back(p.t);
    return New(std::move(y));
  }
  if (x.type) t = TypeOfNode(TypeNode(d));
  else t = LocalType(d);
  if (x.flags & F_Rest) return 0;
  if (x.kind == DeclKind::Param && Y(t).k == K::Arr) t = PtrTo(Y(t).a);
  if (x.flags & F_Readonly && Y(t).k != K::Ref) t = Const(t);
  return m.in ? Subst(t, EnvIn(m.in)) : t;
}

}  // namespace lang::cpp
