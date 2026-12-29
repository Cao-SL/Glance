// Types: making them from what is written, what is under a name, generics, and the fields and methods they have.
#pragma optimize("s", on)
#include "binder.h"

namespace lang::go {

namespace {
bool IsWord(sv s) {
  for (char c : s)
    if (!((unsigned char)c >= 0x80 || isalnum((unsigned char)c) || c == '_')) return false;
  return !s.empty();
}
}  // namespace

// ---------------------------------------------------------------- making
const Ty* Binder::Make(Ty t) {
  string key;
  auto put = [&](const void* p, size_t n) { key.append((const char*)p, n); };
  auto ptr = [&](const void* p) { put(&p, sizeof p); };
  key += (char)t.k, key += (char)t.b;
  ptr(t.e), ptr(t.key), ptr(t.sym.v), ptr(t.env);
  put(&t.sym.d, 4), put(&t.len, 8);
  const uint32_t n = (uint32_t)t.args.size();
  put(&n, 4);
  for (auto* a : t.args) ptr(a);
  for (auto* a : t.res) ptr(a);
  auto [it, fresh] = tyAt_.try_emplace(std::move(key), nullptr);
  if (fresh) it->second = &tys_.emplace_back(std::move(t));
  return it->second;
}

const Ty* Binder::PointerTo(const Ty* e) {
  Ty t;
  t.k = TK::Pointer, t.e = e;
  return Make(std::move(t));
}
const Ty* Binder::SliceOf(const Ty* e) {
  Ty t;
  t.k = TK::Slice, t.e = e;
  return Make(std::move(t));
}

const Env* Binder::MakeEnv(std::vector<std::pair<Sym, const Ty*>> to) {
  if (to.empty()) return nullptr;
  std::sort(to.begin(), to.end(), [](auto& a, auto& b) { return a.first.v != b.first.v ? a.first.v < b.first.v : a.first.d < b.first.d; });
  string key;
  for (auto& [s, t] : to) key.append((const char*)&s.v, 8), key.append((const char*)&s.d, 4), key.append((const char*)&t, 8);
  auto [it, fresh] = envAt_.try_emplace(std::move(key), nullptr);
  if (fresh) envs_.push_back({std::move(to)}), it->second = &envs_.back();
  return it->second;
}

const Ty* Binder::Subst(const Ty* t, const Env* env, int depth) {
  if (!env || !t || depth > 40 || Stop()) return t;
  switch (t->k) {
    case TK::Unknown:
    case TK::Basic: return t;
    case TK::Param:
      for (auto& [s, to] : env->to)
        if (s == t->sym) return to;
      return t;
    case TK::Struct:
    case TK::Interface: {
      std::vector<std::pair<Sym, const Ty*>> to;
      if (t->env)
        for (auto& [s, x] : t->env->to) to.push_back({s, Subst(x, env, depth + 1)});
      for (auto& x : env->to)
        if (std::none_of(to.begin(), to.end(), [&](auto& y) { return y.first == x.first; })) to.push_back(x);
      Ty n = *t;
      n.env = MakeEnv(std::move(to));
      return Make(std::move(n));
    }
    default: break;
  }
  Ty n = *t;
  bool changed = false;
  auto sub = [&](const Ty*& x) {
    if (const Ty* y = Subst(x, env, depth + 1); y != x) x = y, changed = true;
  };
  if (n.e) sub(n.e);
  if (n.key) sub(n.key);
  for (auto& a : n.args) sub(a);
  for (auto& a : n.res) sub(a);
  return changed ? Make(std::move(n)) : t;
}

void Binder::Children(Sym s, std::vector<Sym>& out) {
  const auto& decls = s.v->u->decls;
  const uint32_t end = s.D().span.end();
  for (DeclId i = s.d + 1; i < decls.size() && decls[i].span.pos < end; i++)
    if (decls[i].parent == s.d) out.push_back({s.v, i});
}

const std::vector<Sym>& Binder::TypeParams(Sym def) {
  auto [it, fresh] = params_.try_emplace(def);
  if (fresh) {
    std::vector<Sym> c;
    const auto& decls = def.v->u->decls;
    for (DeclId i = def.d + 1; i < decls.size() && (decls[i].kind == DeclKind::TypeParam || decls[i].parent != def.d) && decls[i].span.pos < def.D().span.end(); i++)
      if (decls[i].parent == def.d) c.push_back({def.v, i});
    return params_[def] = std::move(c);
  }
  return it->second;
}

const Ty* Binder::Instantiate(Sym def, std::vector<const Ty*> args) {
  const Decl& d = def.D();
  if (d.kind == DeclKind::TypeAlias && !(d.flags & F_Sealed)) {  // an alias is what it stands for
    const auto& tp = TypeParams(def);
    std::vector<std::pair<Sym, const Ty*>> to;
    for (size_t i = 0; i < tp.size() && i < args.size(); i++) to.push_back({tp[i], args[i]});
    return Subst(SymType(def), MakeEnv(std::move(to)));
  }
  Ty t;
  t.k = TK::Named, t.sym = def, t.args = std::move(args);
  return Make(std::move(t));
}

// [N]T: a number, a constant by its name, or a constant expression.
int64_t Binder::ArrayLen(const View* v, TypeId b) {
  const Unit& u = *v->u;
  const Span at = u.types[b].span;
  const sv len = u.Str(u.types[b].name);
  if (len.empty() || len == "...") return -1;
  int64_t x = -1;
  if (len.find_first_not_of("0123456789") == sv::npos && (len[0] != '0' || len.size() == 1)) return strtoll(string(len).c_str(), nullptr, 10);
  if (IsWord(len) && !isdigit((unsigned char)len[0])) {
    Atom atom = 0;
    for (Atom a : u.idents)
      if (u.Str(a) == len) atom = a;
    const Val c = NameAt(v, len, atom, at.pos);
    return c.sym && c.constant && ConstOf(c.sym, x) ? x : -1;
  }
  const View* f = Full(v->src);
  if (!f) return -1;
  for (ExprId e = 1; e < f->u->exprs.size(); e++)
    if (f->u->exprs[e].span.pos == at.pos && f->u->exprs[e].span.len == at.len) return ConstInt(f, e, x, 0) ? x : -1;
  return -1;
}

const Ty* Binder::Eval(const View* v, TypeId id, const Env* env, int depth) {
  if (!id || depth > 100 || Stop()) return unknown_;
  const Unit& u = *v->u;
  const Type& t = u.types[id];
  Ty n;
  switch (t.kind) {
    case TypeKind::Name:
    case TypeKind::Qualified: {
      Val r = BindType(v, id);
      if (r.k != VK::Type || !r.t) return unknown_;
      if (t.args.count && r.sym) {
        std::vector<const Ty*> args;
        for (uint32_t i = 0; i < t.args.count; i++) args.push_back(Eval(v, u.lists[t.args.first + i], env, depth + 1));
        return Instantiate(r.sym, std::move(args));
      }
      return Subst(r.t, env);
    }
    case TypeKind::Pointer: return PointerTo(Eval(v, t.a, env, depth + 1));
    case TypeKind::Array:
      n.k = TK::Slice, n.e = Eval(v, t.a, env, depth + 1);
      if (t.b) {
        n.k = TK::Array;
        n.len = ArrayLen(v, t.b);
      }
      return Make(std::move(n));
    case TypeKind::Prim: {
      const sv name = u.Str(t.name);
      if (name == "map" && t.args.count == 2) {
        n.k = TK::Map, n.key = Eval(v, u.lists[t.args.first], env, depth + 1), n.e = Eval(v, u.lists[t.args.first + 1], env, depth + 1);
        return Make(std::move(n));
      }
      if (name.find("chan") == sv::npos || !t.args.count) return unknown_;
      n.k = TK::Chan, n.b = name[0] == '<' ? 1 : name.ends_with("<-") ? 2 : 0, n.e = Eval(v, u.lists[t.args.first], env, depth + 1);
      return Make(std::move(n));
    }
    case TypeKind::Tuple:
      n.k = TK::Tuple;
      for (uint32_t i = 0; i < t.args.count; i++) n.args.push_back(Eval(v, u.lists[t.args.first + i], env, depth + 1));
      return Make(std::move(n));
    case TypeKind::Named: return Eval(v, t.a, env, depth + 1);
    case TypeKind::Function: {
      n.k = TK::Func;
      for (uint32_t i = 0; i < t.args.count; i++) {
        const TypeId p = u.lists[t.args.first + i];
        n.b = u.types[p].kind == TypeKind::Array && u.Str(u.types[p].name) == "...";
        n.args.push_back(Eval(v, p, env, depth + 1));
      }
      if (t.a && u.types[t.a].kind == TypeKind::Tuple)
        for (uint32_t i = 0; i < u.types[t.a].args.count; i++) n.res.push_back(Eval(v, u.lists[u.types[t.a].args.first + i], env, depth + 1));
      else if (t.a) n.res.push_back(Eval(v, t.a, env, depth + 1));
      return Make(std::move(n));
    }
    case TypeKind::Object:
      if (t.decl == kNone) return unknown_;
      n.sym = Canon({v, t.decl}), n.env = env;
      n.k = u.decls[t.decl].flags & F_Abstract ? TK::Interface : TK::Struct;
      return Make(std::move(n));
    default: return unknown_;
  }
}

Val Binder::ValOf(Sym s) {
  Val r;
  if (!s) return r;
  // the variable of a type switch is another one in every clause, but it is written once
  const Decl& d = s.D();
  if (d.kind == DeclKind::Local && d.flags & F_Implicit) {
    r.k = VK::Value, r.t = SymType(s), r.sym = s;
    for (DeclId i = s.d; i-- > 0;)
      if (s.v->u->decls[i].nameSpan.pos == d.nameSpan.pos && !(s.v->u->decls[i].flags & F_Implicit)) {
        r.sym = {s.v, i};
        break;
      }
    return r;
  }
  s = Canon(s);
  r.sym = s;
  if (IsTypeKind(d.kind)) {
    r.k = VK::Type;
    if (d.kind == DeclKind::TypeParam) {
      Ty t;
      t.k = TK::Param, t.sym = s;
      r.t = Make(std::move(t));
    } else if (d.kind == DeclKind::TypeAlias && !(d.flags & F_Sealed)) {
      r.t = SymType(s);
    } else {
      r.t = Instantiate(s, {});
    }
    return r;
  }
  r.k = VK::Value, r.t = SymType(s), r.constant = IsConst(d);
  return r;
}

Val Binder::BindType(const View* v, TypeId id) {
  const Unit& u = *v->u;
  const Type& t = u.types[id];
  if (t.kind == TypeKind::Name) return NameAt(v, u.Str(t.name), t.name, t.nameSpan.pos);
  if (t.kind != TypeKind::Qualified || u.types[t.a].kind != TypeKind::Name) return {};
  if (v->src == cBuiltin_) return CType(v, string(u.Str(u.types[t.a].name)) + "." + string(u.Str(t.name)));
  const Val p = NameAt(v, u.Str(u.types[t.a].name), u.types[t.a].name, u.types[t.a].nameSpan.pos);
  if (p.k != VK::Package) return {};
  const sv module = u.Str(u.imports[p.import].module), name = u.Str(t.name);
  if (module == "C") return CName(v, name);
  Pkg* q = Imported(v, p.import);
  std::vector<Sym> found;
  if (q) InPackage(*q, name, nullptr, found);
  if (module == "unsafe" && name == "Pointer") {
    Val r;
    r.k = VK::Type, r.t = BasicTy(B_Pointer);
    if (!found.empty()) r.sym = found[0];
    return r;
  }
  return Many(std::move(found));
}

const Ty* Binder::Signature(Sym fn, const Env* env) {
  Ty n;
  n.k = TK::Func;
  const Unit& u = *fn.v->u;
  const Decl& d = fn.D();
  const uint32_t end = d.body.empty() ? d.span.end() : d.body.pos;
  for (DeclId i = fn.d + 1; i < u.decls.size() && u.decls[i].span.pos < end; i++) {
    const Decl& p = u.decls[i];
    if (p.parent != fn.d) continue;
    if (p.kind != DeclKind::Param || p.flags & (F_Setter | F_Extension)) continue;
    n.args.push_back(Eval(fn.v, p.type, env));
    n.b = (p.flags & F_Rest) != 0;
  }
  if (d.type && u.types[d.type].kind == TypeKind::Tuple)
    for (uint32_t i = 0; i < u.types[d.type].args.count; i++) n.res.push_back(Eval(fn.v, u.lists[u.types[d.type].args.first + i], env));
  else if (d.type) n.res.push_back(Eval(fn.v, d.type, env));
  if (d.kind == DeclKind::Function && !TypeParams(fn).empty()) n.sym = fn;
  return Make(std::move(n));
}

const Ty* Binder::SymType(Sym s) {
  auto [it, fresh] = symTy_.try_emplace(s, unknown_);  // (what is asked for while it is worked out: a cycle)
  if (!fresh || Stop()) return it->second;
  const Decl& d = s.D();
  const Ty* t = unknown_;
  switch (d.kind) {
    case DeclKind::Function:
    case DeclKind::Method: t = Signature(s, nullptr); break;
    case DeclKind::TypeAlias:
      if (!(d.flags & F_Sealed)) t = Eval(s.v, d.type, nullptr);
      break;
    case DeclKind::Field:
    case DeclKind::Variable:
    case DeclKind::Param:
    case DeclKind::Local:
      if (d.type) {
        t = Eval(s.v, d.type, nullptr);
      } else if (const Sym f = InFull(s); f && f.D().init) {
        t = TypeOf(f.v, f.D().init);
        if (!IsConst(d)) t = Default(t);
      }
      break;
    default: break;
  }
  return symTy_[s] = t;
}

const Ty* Binder::SelType(const Sel& s) {
  if (!s.sym) return unknown_;
  return Subst(SymType(s.sym), s.env);
}

const Ty* Binder::Default(const Ty* t) {
  if (t->k != TK::Basic) return t;
  switch (t->b) {
    case B_UBool: return BasicTy(B_Bool);
    case B_UInt: return BasicTy(B_Int);
    case B_URune: return rune_;
    case B_UFloat: return BasicTy(B_Float64);
    case B_UComplex: return BasicTy(B_Complex128);
    case B_UString: return BasicTy(B_String);
    case B_UNil: return unknown_;
  }
  return t;
}

// ---------------------------------------------------------------- underlying types
const Ty* Binder::Under(const Ty* t) {
  if (t->k != TK::Named) return t;
  auto [it, fresh] = under_.try_emplace(t, unknown_);
  if (!fresh) return it->second;
  const Decl& d = t->sym.D();
  const auto& tp = TypeParams(t->sym);
  std::vector<std::pair<Sym, const Ty*>> to;
  for (size_t i = 0; i < tp.size() && i < t->args.size(); i++) to.push_back({tp[i], t->args[i]});
  const Env* env = MakeEnv(std::move(to));
  const Ty* r = unknown_;
  if (d.kind == DeclKind::Struct || d.kind == DeclKind::Interface) {
    Ty n;
    n.k = d.kind == DeclKind::Struct ? TK::Struct : TK::Interface, n.sym = t->sym, n.env = env;
    r = Make(std::move(n));
  } else if (d.kind == DeclKind::TypeAlias) {
    r = Under(Eval(t->sym.v, d.type, env));
  }
  return under_[t] = r;
}

// Where the constraint of a type parameter is written. For the names in the brackets of a receiver that is the type.
std::pair<Sym, const Env*> Binder::Constraint(Sym p) {
  if (!(p.D().flags & F_Extension) || p.D().parent == kNone) return {p, nullptr};
  const Sym method{p.v, p.D().parent};
  const Unit& u = *p.v->u;
  const List b = method.D().bases;
  if (!b.count) return {p, nullptr};
  TypeId t = u.lists[b.first];
  for (int i = 0; i < 8 && u.types[t].kind == TypeKind::Pointer; i++) t = u.types[t].a;
  const Val type = u.types[t].kind == TypeKind::Name ? BindType(p.v, t) : Val{};
  if (type.k != VK::Type || !type.sym) return {p, nullptr};
  const auto own = TypeParams(type.t && type.t->k == TK::Named ? type.t->sym : type.sym), mine = TypeParams(method);
  if (p.D().paramIndex >= own.size()) return {p, nullptr};
  std::vector<std::pair<Sym, const Ty*>> to;
  for (size_t i = 0; i < own.size() && i < mine.size(); i++) to.push_back({own[i], ValOf(mine[i]).t});
  return {own[p.D().paramIndex], MakeEnv(std::move(to))};
}

Binder::Set Binder::Terms(const Ty* t, int depth) {
  Set all;
  if (depth > 20 || Stop()) return all;
  if (auto it = terms_.find(t); it != terms_.end()) return it->second;
  auto meet = [&](Set s) {  // both are asked for
    if (!s.limited) return;
    if (!all.limited) {
      all = std::move(s);
      return;
    }
    std::vector<Term> both;
    for (auto& a : all.terms)
      for (auto& b : s.terms)
        if (Identical(a.t, b.t) || (a.tilde && Identical(Under(b.t), a.t)) || (b.tilde && Identical(Under(a.t), b.t))) both.push_back(a.tilde ? b : a);
    all.terms = std::move(both);
  };
  auto elements = [&](Sym s, const Env* env) {
    const Unit& u = *s.v->u;
    const List l = s.D().bases;
    for (uint32_t i = 0; i < l.count; i++) {
      const TypeId b = u.lists[l.first + i];
      std::vector<TypeId> parts{b};
      if (u.types[b].kind == TypeKind::Union) parts.assign(u.lists.begin() + u.types[b].args.first, u.lists.begin() + u.types[b].args.first + u.types[b].args.count);
      Set one;
      one.limited = true;
      for (TypeId p : parts) {
        const bool tilde = u.types[p].kind == TypeKind::Other;
        if (tilde) p = u.types[p].args.count ? u.lists[u.types[p].args.first] : 0;
        const Ty* x = Eval(s.v, p, env);
        if (Under(x)->k == TK::Interface && !tilde) {
          Set in = Terms(x, depth + 1);
          if (!in.limited) one.limited = false;
          one.terms.insert(one.terms.end(), in.terms.begin(), in.terms.end());
        } else {
          one.terms.push_back({x, tilde});
        }
      }
      meet(std::move(one));
    }
  };
  if (t->k == TK::Param) {
    const auto [p, env] = Constraint(t->sym);
    elements(p, env);
  } else if (const Ty* u = Under(t); u->k == TK::Interface) elements(u->sym, u->env);
  return terms_[t] = all;
}

const Ty* Binder::Core(const Ty* t) {
  if (t->k != TK::Param) return Under(t);
  auto [it, fresh] = core_.try_emplace(t, unknown_);
  if (!fresh) return it->second;
  const Set s = Terms(t);
  const Ty* r = nullptr;
  if (s.limited)
    for (auto& x : s.terms) {
      const Ty* u = Under(x.t);
      if (u->k == TK::Param) u = Core(u);
      if (!r || Identical(r, u)) r = u;
      else if (r == BasicTy(B_String) && Identical(u, SliceOf(byte_))) continue;
      else if (u == BasicTy(B_String) && Identical(r, SliceOf(byte_))) r = u;
      else {
        r = unknown_;
        break;
      }
    }
  return core_[t] = r ? r : unknown_;
}

bool Binder::Identical(const Ty* a, const Ty* b, int depth) {
  if (a == b) return true;
  if (a->k != b->k || depth > 30 || Stop()) return false;
  auto all = [&](auto& x, auto& y) {
    if (x.size() != y.size()) return false;
    for (size_t i = 0; i < x.size(); i++)
      if (!Identical(x[i], y[i], depth + 1)) return false;
    return true;
  };
  switch (a->k) {
    case TK::Basic: return a->b == b->b;
    case TK::Named: return a->sym == b->sym && all(a->args, b->args);
    case TK::Array:
      if (a->len != b->len) return false;
      [[fallthrough]];
    case TK::Pointer:
    case TK::Slice: return Identical(a->e, b->e, depth + 1);
    case TK::Chan: return a->b == b->b && Identical(a->e, b->e, depth + 1);
    case TK::Map: return Identical(a->e, b->e, depth + 1) && Identical(a->key, b->key, depth + 1);
    case TK::Func: return a->b == b->b && all(a->args, b->args) && all(a->res, b->res);
    case TK::Tuple: return all(a->args, b->args);
    case TK::Struct: {
      std::vector<Sym> x, y;
      Children(a->sym, x), Children(b->sym, y);
      std::erase_if(x, [](Sym s) { return s.D().kind != DeclKind::Field; }), std::erase_if(y, [](Sym s) { return s.D().kind != DeclKind::Field; });
      if (x.size() != y.size()) return false;
      for (size_t i = 0; i < x.size(); i++)
        if (x[i].Name() != y[i].Name() || (x[i].D().flags ^ y[i].D().flags) & F_Implicit || !Identical(SelType({x[i], a->env}), SelType({y[i], b->env}), depth + 1)) return false;
      return true;
    }
    case TK::Interface: {
      auto x = Set_(a), y = Set_(b);
      if (x.size() != y.size()) return false;
      for (auto& m : x) {
        auto it = std::find_if(y.begin(), y.end(), [&](auto& n) { return n.sym.Name() == m.sym.Name(); });
        if (it == y.end() || !Identical(SelType(m), SelType(*it), depth + 1)) return false;
      }
      const Set s = Terms(a), t = Terms(b);
      return s.limited == t.limited && s.terms.size() == t.terms.size();
    }
    default: return false;
  }
}

// ---------------------------------------------------------------- fields and methods
const std::vector<Sel>& Binder::Set_(const Ty* t) {
  auto [it, fresh] = sets_.try_emplace(t);
  if (!fresh || depth_ > kMaxDepth) return it->second;
  Level level(depth_);
  std::vector<Sel> out;
  Sym s = t->sym;
  const Env* env = t->env;
  if (t->k == TK::Named) {
    const Ty* u = Under(t);
    if (u->k == TK::Interface) return sets_[t] = Set_(u);
    return sets_[t];
  }
  if (t->k != TK::Interface && t->k != TK::Param) return it->second;
  if (t->k == TK::Interface) {
    std::vector<Sym> c;
    Children(s, c);
    for (Sym m : c)
      if (m.D().kind == DeclKind::Method) out.push_back({m, env, true});
  }
  if (t->k == TK::Param) std::tie(s, env) = Constraint(s);
  const Unit& u = *s.v->u;
  const List l = s.D().bases;
  for (uint32_t i = 0; i < l.count && !Stop(); i++) {
    const Ty* b = Eval(s.v, u.lists[l.first + i], env);
    if (Under(b)->k != TK::Interface) continue;
    const std::vector<Sel> in = Set_(Under(b));
    for (auto& m : in)
      if (std::none_of(out.begin(), out.end(), [&](auto& x) { return x.sym.Name() == m.sym.Name(); })) out.push_back(m);
  }
  return sets_[t] = std::move(out);
}

void Binder::MethodSet(const Ty* t, std::vector<Sel>& out) { out = Set_(t); }

namespace {
// What the names in the brackets of the receiver stand for in a method of an instantiated type.
const Env* ReceiverEnv(Binder& b, Sym method, const Ty* type) {
  std::vector<std::pair<Sym, const Ty*>> to;
  const auto& tp = b.TypeParams(method);
  for (size_t i = 0; i < tp.size() && i < type->args.size(); i++) to.push_back({tp[i], type->args[i]});
  return b.MakeEnv(std::move(to));
}
bool SamePackage(Src* a, Src* b) { return !a || a == b || b->c || (a->dir.size() == b->dir.size() && IEq(a->dir, b->dir) && a->Package() == b->Package()); }
}  // namespace

bool Binder::Lookup(const Ty* t, sv name, Src* from, Sel& out) {
  if (name.empty() || name == "_") return false;
  string key((const char*)&t, 8);
  key += name;
  const bool exported = IsExported(name);
  if (!exported && from) key.append((const char*)&from, 8);
  if (auto it = found_.find(key); it != found_.end()) return out = it->second, (bool)out.sym;
  Sel r;
  std::vector<const Ty*> level{t}, next;
  std::vector<const Ty*> seen;
  bool several = false;
  for (int depth = 0; depth < 32 && !level.empty() && !r.sym && !several && !Stop(); depth++) {
    next.clear();
    int hits = 0;
    for (const Ty*& x : level)
      if (x->k == TK::Pointer && x->e->k != TK::Param) x = x->e;
    for (const Ty* x : level) {
      if (std::find(seen.begin(), seen.end(), x) != seen.end()) continue;
      seen.push_back(x);
      const int times = (int)std::count(level.begin(), level.end(), x);  // (twice on a level: ambiguous)
      if (x->k == TK::Named)
        if (const Sym m = Method(x->sym, name); m && (exported || SamePackage(from, m.v->src))) {
          hits += times, r = {m, ReceiverEnv(*this, m, x), true};
          continue;
        }
      const Ty* u = Under(x);
      if (depth == 0 && u->k == TK::Pointer) u = Under(u->e);  // (type P *T: fields, no methods)
      if (u->k == TK::Interface || u->k == TK::Param) {
        for (auto& m : Set_(u))
          if (m.sym.Name() == name && (exported || SamePackage(from, m.sym.v->src))) {
            hits += times, r = m;
            break;
          }
        if (u->k == TK::Param && !hits)
          if (const Ty* c = Core(u); c->k == TK::Struct || c->k == TK::Pointer) u = c->k == TK::Pointer ? Under(c->e) : c;
      }
      if (u->k != TK::Struct) continue;
      std::vector<Sym> f;
      Children(u->sym, f);
      bool here = false;
      for (Sym s : f)
        if (s.D().kind == DeclKind::Field && s.Name() == name && (exported || SamePackage(from, s.v->src))) {
          hits += times, r = {s, u->env, false}, here = true;
          break;
        }
      if (here) continue;
      for (Sym s : f)
        if (s.D().kind == DeclKind::Field && s.D().flags & F_Implicit) next.push_back(SelType({s, u->env}));
    }
    if (hits > 1) several = true, r = {};
    level.swap(next);
  }
  found_[std::move(key)] = r;
  out = r;
  return (bool)r.sym;
}

void Binder::AllMembers(const Ty* t, Src* from, std::vector<Member>& out) {
  std::vector<std::pair<const Ty*, bool>> level{{t, false}}, next;  // with: reached through a pointer
  std::vector<const Ty*> seen;
  std::unordered_map<string, int> depthOf, count;
  for (int depth = 0; depth < 16 && !level.empty() && !Stop(); depth++) {
    next.clear();
    std::vector<Member> here;
    for (auto [x, ptr] : level) {
      if (x->k == TK::Pointer) x = x->e, ptr = true;
      if (std::find(seen.begin(), seen.end(), x) != seen.end()) continue;
      seen.push_back(x);
      auto add = [&](Sym s, const Env* env, bool pointer) {
        if (IsExported(s.Name()) || SamePackage(from, s.v->src)) here.push_back({s, env, depth, pointer && !ptr});
      };
      if (x->k == TK::Named) {
        std::vector<Sym> m;
        Methods(x->sym, m);
        for (Sym s : m) {
          const List b = s.D().bases;
          add(s, ReceiverEnv(*this, s, x), b.count && s.v->u->types[s.v->u->lists[b.first]].kind == TypeKind::Pointer);
        }
      }
      const Ty* u = Under(x);
      if (depth == 0 && u->k == TK::Pointer) u = Under(u->e);
      if (u->k == TK::Interface || u->k == TK::Param)
        for (auto& m : Set_(u)) add(m.sym, m.env, false);
      if (u->k == TK::Param) u = Core(u);
      if (u->k != TK::Struct) continue;
      std::vector<Sym> f;
      Children(u->sym, f);
      for (Sym s : f)
        if (s.D().kind == DeclKind::Field) {
          if (s.Name() != "_") add(s, u->env, false);
          if (s.D().flags & F_Implicit) next.push_back({SelType({s, u->env}), ptr});
        }
    }
    std::unordered_map<string, int> n;
    for (auto& m : here) n[string(m.sym.Name())]++;
    for (auto& m : here)
      if (const string name(m.sym.Name()); !depthOf.count(name) && n[name] == 1) out.push_back(m);
    for (auto& [name, c] : n) depthOf.try_emplace(name, depth);
    level.swap(next);
  }
}

int Binder::Implements(const Ty* t, const Ty* iface) {
  const Ty* u = Under(iface);
  if (u->k != TK::Interface) return 0;
  const std::vector<Sel> want = Set_(u);
  bool unsure = false;
  for (auto& w : want) {
    if (Stop()) return -1;
    Sel h;
    if (!Lookup(t, w.sym.Name(), IsExported(w.sym.Name()) ? nullptr : w.sym.v->src, h) || !h.method) return 0;
    const Ty *a = SelType(w), *b = SelType(h);
    if (Identical(a, b)) continue;
    std::function<bool(const Ty*, int)> holes = [&](const Ty* x, int depth) {
      if (!x) return false;
      if (x->k == TK::Unknown) return true;
      if (depth > 6) return false;
      for (auto* y : x->args)
        if (holes(y, depth + 1)) return true;
      for (auto* y : x->res)
        if (holes(y, depth + 1)) return true;
      return holes(x->e, depth + 1) || holes(x->key, depth + 1) || (x->k == TK::Array && x->len < 0);
    };
    if (!holes(a, 0) && !holes(b, 0)) return 0;
    unsure = true;
  }
  return unsure ? -1 : 1;
}

}  // namespace lang::go
