// The resolver: what declarations and expressions are (see check.h).
#include "check.h"
#include "keys.h"

namespace lang::ts {

// ---------------------------------------------------------------- memory of results
// What was worked out while a call is being resolved can depend on the signature that is tried ("low_": the outermost
// such call it looked at). Those results are forgotten when the next signature is tried.
bool Ctx::Known(Memo& m, uint64_t a, uint64_t b, T& out) {
  auto it = m.find({a, b});
  if (it == m.end()) return false;
  low_ = std::min(low_, it->second.low);
  out = it->second.v;
  return true;
}

void Ctx::Keep(Memo& m, uint64_t a, uint64_t b, T v, int before) {
  if (!stopped) {
    m[{a, b}] = {v, low_};
    if (low_ != INT_MAX) temp_.push_back({&m, {a, b}, low_});
  }
  low_ = std::min(low_, before);
}

bool Ctx::Enter(Busy& b, uint64_t k1, uint64_t k2, int& index) {
  auto [it, fresh] = b.try_emplace({k1, k2}, depth_ + 1);
  if (!fresh) return low_ = std::min(low_, it->second), false;
  index = ++depth_;
  return true;
}

void Ctx::Leave(Busy& b, uint64_t k1, uint64_t k2, int index) {
  b.erase({k1, k2});
  if (low_ != INT_MAX && low_ >= index) Forget(index), low_ = INT_MAX;
  depth_--;
}

void Ctx::Forget(int depth) {
  size_t n = 0;
  for (auto& t : temp_) {
    if (t.low >= depth && !t.m) {
      if (auto it = calls_.find(t.key.first); it != calls_.end() && it->second.second >= depth && it->second.second != INT_MAX) calls_.erase(it);
    } else if (t.low >= depth) {
      if (auto it = t.m->find(t.key); it != t.m->end() && it->second.low >= depth && it->second.low != INT_MAX) t.m->erase(it);
    } else {
      temp_[n++] = t;
    }
  }
  temp_.resize(n);
}

namespace {
bool FnKind(DeclKind k) { return k == DeclKind::Function || k == DeclKind::Method || k == DeclKind::Constructor; }
bool SkipSpace(std::string_view s, size_t& i) {
  while (i < s.size()) {
    if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '/') {
      while (i < s.size() && s[i] != '\n') i++;
    } else if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '*') {
      const size_t e = s.find("*/", i + 2);
      i = e == s.npos ? s.size() : e + 2;
    } else if ((uint8_t)s[i] <= ' ') {
      i++;
    } else {
      break;
    }
  }
  return i < s.size();
}
}  // namespace

string Unescape(std::string_view s) {
  string r;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] != '\\' || i + 1 >= s.size()) {
      r += s[i];
      continue;
    }
    const char c = s[++i];
    uint32_t v = 0;
    auto hex = [&](size_t n) {
      size_t k = 0;
      for (; k < n && i + 1 < s.size() && isxdigit((uint8_t)s[i + 1]); k++, i++) v = v * 16 + (isdigit((uint8_t)s[i + 1]) ? s[i + 1] - '0' : (s[i + 1] | 32) - 'a' + 10);
    };
    switch (c) {
      case 'n': r += '\n'; break;
      case 't': r += '\t'; break;
      case 'r': r += '\r'; break;
      case 'b': r += '\b'; break;
      case 'f': r += '\f'; break;
      case 'v': r += '\v'; break;
      case '0': r += '\0'; break;
      case '\r': case '\n': break;
      case 'x': case 'u':
        if (c == 'x') hex(2);
        else if (i + 1 < s.size() && s[i + 1] == '{') i++, hex(6), i += i + 1 < s.size();
        else hex(4);
        if (v < 0x80) r += (char)v;
        else if (v < 0x800) r += (char)(0xC0 | v >> 6), r += (char)(0x80 | (v & 63));
        else r += (char)(0xE0 | (v >> 12 & 15)), r += (char)(0x80 | (v >> 6 & 63)), r += (char)(0x80 | (v & 63));
        break;
      default: r += c;
    }
  }
  return r;
}

string NumText(std::string_view s) {
  string t;
  for (char c : s)
    if (c != '_') t += c;
  const bool big = !t.empty() && t.back() == 'n' && !(t.size() > 1 && (t[1] == 'x' || t[1] == 'X') && false);
  if (big) t.pop_back();
  double v = 0;
  if (t.size() > 2 && t[0] == '0' && !isdigit((uint8_t)t[1]) && t[1] != '.' && t[1] != 'e' && t[1] != 'E') {
    const char k = (char)(t[1] | 32);
    const int base = k == 'x' ? 16 : k == 'o' ? 8 : 2;
    for (size_t i = 2; i < t.size(); i++) v = v * base + (isdigit((uint8_t)t[i]) ? t[i] - '0' : (t[i] | 32) - 'a' + 10);
  } else {
    if (big) return t;
    v = strtod(t.c_str(), nullptr);
  }
  char b[40];
  if (v == (double)(int64_t)v && v < 1e15) snprintf(b, sizeof b, "%lld", (long long)v);
  else {
    for (int p = 1; p <= 17; p++) {
      snprintf(b, sizeof b, "%.*g", p, v);
      if (strtod(b, nullptr) == v) break;
    }
  }
  return b;
}

// The first characters behind the expression `a`, with the brackets around it left out.
std::string_view Ctx::After(EH a, bool* paren) {
  const std::string_view s = *files[a.f].body->text;
  size_t i = E(a).span.end();
  while (SkipSpace(s, i) && (s[i] == ')' || (s[i] == '!' && (i + 1 >= s.size() || s[i + 1] != '=')))) {
    if (s[i] == ')' && paren) *paren = true;
    i++;
  }
  return i < s.size() ? s.substr(i) : std::string_view();
}

// The operator between the two sides.
std::string_view Ctx::OpText(EH e) {
  const Expr& x = E(e);
  if (!x.a) return {};
  std::string_view s = After({e.f, x.a});
  size_t n = 0;
  if (s.starts_with("in") || s.starts_with("as")) return s.substr(0, 2);
  while (n < s.size() && n < 4 && strchr("=!<>&|?+-*/%^~,", s[n])) n++;
  return s.substr(0, n);
}

bool Ctx::IsAttribute(EH tag, EH assign) {
  // <a b={c = d}> and <a>{b = c}</a> differ only in the text in front: a child stands behind '{'
  const std::string_view s = *files[tag.f].body->text;
  size_t i = E(assign).span.pos;
  while (i > 0 && (uint8_t)s[i - 1] <= ' ') i--;
  return !i || s[i - 1] != '{';
}

// ---------------------------------------------------------------- declarations
T Ctx::TypeOfSym(S s, Env env, T recv) {
  if (!s || Stop() || Deep()) return tErr;
  if (recv) env = Bind2(env, kThisKey, recv);
  auto val = [&] {
    Ty t;
    t.k = K::Val, t.a = s, t.c = env;
    return New(std::move(t));
  };
  if (syms[s].at) return syms[s].type;
  if (syms[s].mod != kNone || !syms[s].amb.empty()) return val();
  const std::vector<DH> ds = syms[s].d;
  bool js = false, value = false;
  for (DH d : ds) {
    const DeclKind k = D(d).kind;
    if (k == DeclKind::Class || k == DeclKind::Function || k == DeclKind::Enum || k == DeclKind::Method) return val();
    js = js || files[d.f].stub->js;
    value = value || (KindMeaning(k) & mValue);
  }
  if (!value) return tErr;
  // a value with a written type goes before the others
  std::vector<DH> open;
  for (DH d : ds) {
    const DeclKind k = D(d).kind;
    if (!(KindMeaning(k) & mValue)) continue;
    if (k == DeclKind::Namespace) {
      open.push_back(d);
      continue;
    }
    if (D(d).type) return TypeOfDecl(d, env);
    if (k == DeclKind::Property && (D(d).flags & F_Setter)) {
      for (DeclId p : Kids(d))
        if (U(d).decls[p].kind == DeclKind::Param && U(d).decls[p].type) return TypeOfDecl(Canon({d.f, p | (d.id & kBody)}), env);
      if (ds.size() > 1) continue;
      return tAny;
    }
    open.push_back(d);
  }
  if (open.empty()) return tErr;
  if (D(open[0]).kind == DeclKind::Namespace) {
    for (DH d : open)
      if (D(d).kind != DeclKind::Namespace) return TypeOfDecl(d, env);
    return val();
  }
  if (open.size() == 1 || !js) return TypeOfDecl(open[0], env);
  std::vector<T> v;  // this.x = 1, this.x = null
  for (DH d : open) {
    const T t = Widen(TypeOfDecl(d, env));
    if (t != tUndefined && t != tNull) v.push_back(t);
    else if (strictNull) v.push_back(t);
  }
  const T r = Union(v, true);
  return r == tUndefined || r == tNull || (Y(r).k == K::Union && NonNull(r) == tNever) ? tAny : r;
}

T Ctx::TypeOfDecl(DH d, Env env) {
  if (!d || Stop() || Deep()) return tErr;
  const Closed closed(open_);
  T r;
  if (Known(decls_, d.key(), env, r)) return r;
  int index = 0;
  if (busyDecl_.count({d.key(), env})) {
    // the parameter of a function in a call that was asked for first: the call knows it by now
    if (D(d).kind == DeclKind::Param && !D(d).type && again_.insert(d.key()).second) {
      const int before = low_;
      low_ = INT_MAX;
      const T t = DeclaredType0(d, env);
      again_.erase(d.key());
      const bool known = !Bad(t) && low_ != INT_MAX;
      if (known) return low_ = std::min(low_, before), t;
      low_ = before;
    }
  }
  if (!Enter(busyDecl_, d.key(), env, index)) return tErr;
  const int before = low_;
  low_ = INT_MAX;
  r = DeclaredType0(d, env);
  Leave(busyDecl_, d.key(), env, index);
  Keep(decls_, d.key(), env, r, before);
  return r;
}

EH Ctx::ValueOf(DH d) {
  const DH b = ToBody(d);
  return b && D(b).init ? EH{b.f, D(b).init} : EH();
}

T Ctx::DeclaredType0(DH d, Env env) {
  const Decl& x = D(d);
  const DeclKind k = x.kind;
  const bool js = files[d.f].stub->js;
  switch (k) {
    case DeclKind::Class: case DeclKind::Function: case DeclKind::Method: case DeclKind::Enum: case DeclKind::Namespace: return TypeOfSym(SymOf(d), env);
    case DeclKind::EnumMember: {
      Ty t;
      t.k = K::EnumLit, t.a = SymOf(d), t.b = SymOf(Canon2(Parent(d))), t.fresh = true;
      return New(std::move(t));
    }
    case DeclKind::Object: {
      Ty t;
      t.k = K::Obj, t.a = d.f, t.b = d.id, t.c = env;
      return New(std::move(t));
    }
    default: break;
  }
  if (x.type) {
    T t = TypeOfNode({d.f, x.type | (d.id & kBody)}, env);
    if (k == DeclKind::Param && (x.flags & F_Optional) && strictNull && !Bad(t)) {
      bool def = false;
      if (!files[d.f].stub->dts)
        if (const DH b = ToBody(d)) def = D(b).init != 0;
      if (!def) t = Union({t, tUndefined});
    }
    if (k == DeclKind::Param && js && (x.flags & F_Rest) && Y(Eval(t)).k != K::Arr && Y(Eval(t)).k != K::Tup) t = ArrayOf(t);
    return t;
  }
  if (k == DeclKind::Property && (x.flags & F_Getter)) return Subst(ReturnOf(d, 0), env);
  const DH b = ToBody(d);
  if (!b) return files[d.f].stub->dts ? tAny : tErr;
  const Decl& y = D(b);
  if (k == DeclKind::Param) {
    T t = LambdaParam(b);
    if (t == kNone && y.init) {
      const T v = Eval(TypeOfExpr({b.f, y.init}));
      t = Widen(v);
      if (Y(t).k == K::Arr && Y(t).a == tNever) t = ArrayOf(tAny);
      if (t == tUndefined || t == tNull) t = tAny;
    } else if (t != kNone && y.init) {
      t = Eval(t);
      std::vector<T> v;
      for (T a : Y(t).k == K::Union ? std::vector<T>(Y(t).args) : std::vector<T>{t})
        if (a != tUndefined) v.push_back(a);
      t = Union(std::move(v));
    }
    if (t == kNone) t = y.flags & F_Rest ? ArrayOf(tAny) : tAny;
    return Subst(t, env);
  }
  if (!y.init) {
    if (k == DeclKind::Local && !(y.flags & F_Readonly)) {
      const std::string_view s = Src(b.f);
      size_t i = y.nameSpan.pos;
      while (i > 0 && ((uint8_t)s[i - 1] <= ' ' || s[i - 1] == '(')) i--;
      if (i >= 5 && s.substr(i - 5, 5) == "catch" && y.visible.pos >= i - 5 && y.visible.pos <= y.nameSpan.pos) return Opt(home).strict && !js ? tUnknown : tAny;
    }
    if (k == DeclKind::Local || k == DeclKind::Variable) return Subst(Assigned(b, tErr), env);
    if (k == DeclKind::Field && !files[b.f].stub->dts && (js || Opt(home).strict)) return Subst(FieldWrites(b), env);
    return tAny;
  }
  if (k == DeclKind::Field && js && (y.flags & F_Implicit) && D(Parent(b)).kind == DeclKind::Class) return Subst(FieldWrites(b), env);
  const EH i{b.f, y.init};
  if (E(i).kind == ExprKind::Spread) return Subst(RestOf(b, i), env);
  T t = TypeOfExpr(i);
  if (Bad(t)) return t;
  if (k == DeclKind::Property) {  // of an object literal
    if (Y(t).fresh || Y(t).k == K::Union) {
      if (ConstContext(i)) return Subst(Regular(t), env);
      const T c = Contextual(i);
      t = !Bad(c) && WantsLiteral(c, t) ? Regular(t) : Widen(t);
    }
    if (Y(t).k == K::Arr && Y(t).a == tNever) t = ArrayOf(strictNull ? tNever : tAny);
    return Subst(t, env);
  }
  if ((t == tNull || t == tUndefined) && !(y.flags & F_Readonly)) return Subst(k != DeclKind::Field ? Assigned(b, t) : js && !(y.flags & F_Static) ? FieldWrites(b) : tAny, env);
  if (Y(t).k == K::Arr && Y(t).a == tNever) t = k == DeclKind::Field ? ArrayOf(tAny) : Grown(b);  // const a = []
  if (!(y.flags & F_Readonly)) t = Widen(t);
  return Subst(t, env);
}

// let x; x = 1; x = "a": what is assigned to it.
T Ctx::Assigned(DH b, T first) {
  const Body& body = *files[b.f].body;
  const Decl& y = D(b);
  const S s = SymOf(b);
  std::vector<T> v;
  if (!Bad(first)) v.push_back(first);
  if (auto it = body.writes.find(y.name); it != body.writes.end()) {
    int n = 0;
    for (ExprId w : it->second) {
      const Expr& l = body.u->exprs[w];
      if (l.kind != ExprKind::Name || ++n > 40) continue;
      if (Lookup(b.f, true, body.u->atoms[l.name], l.span.pos, mValue).sym != s) continue;
      const uint32_t o = body.owner[w];
      if ((o & Body::Mask) != Body::Child) continue;
      const Expr& p = body.u->exprs[o & ~Body::Mask];
      if (p.kind != ExprKind::Assign || p.a != w || !p.b) return tAny;
      v.push_back(Widen(TypeOfExpr({b.f, p.b})));
    }
  }
  if (v.empty()) return tAny;
  const T r = Union(std::move(v), true);
  return r == tNull || r == tUndefined ? tAny : r;
}

// A field without a type: what is assigned to it, in the constructor when it is done there.
T Ctx::FieldWrites(DH b) {
  const Body& body = *files[b.f].body;
  const DeclId cls = D(b).parent;
  std::vector<T> in, other;
  bool inEmpty = false, otherEmpty = false;
  if (auto it = body.writes.find(D(b).name); it != body.writes.end()) {
    int n = 0;
    for (ExprId w : it->second) {
      const Expr& l = body.u->exprs[w];
      if (l.kind != ExprKind::Member || !l.a || body.u->exprs[l.a].kind != ExprKind::This || ++n > 40) continue;
      const uint32_t o = body.owner[w];
      if ((o & Body::Mask) != Body::Child) continue;
      const Expr& p = body.u->exprs[o & ~Body::Mask];
      if (p.kind != ExprKind::Assign || p.a != w || !p.b) continue;
      const DeclId m = body.Around(l.span.pos, [&](const Decl& d) { return d.parent == cls || d.kind == DeclKind::Class; });
      if (m == kNone || body.u->decls[m].parent != cls || (body.u->decls[m].flags & F_Static)) continue;
      const bool ctor = body.u->decls[m].kind == DeclKind::Constructor;
      if (!ctor && !body.js) continue;
      T t = Widen(TypeOfExpr({b.f, p.b}));
      if (Y(t).k == K::Arr && Y(t).a == tNever) {
        (ctor ? inEmpty : otherEmpty) = true;
        continue;
      }
      (ctor ? in : other).push_back(t);
    }
  }
  auto& v = !in.empty() || inEmpty ? in : other;
  bool array = false;
  for (T t : v) array = array || Y(Eval(t)).k == K::Arr;
  if ((!in.empty() || inEmpty ? inEmpty : otherEmpty) && !array) v.push_back(ArrayOf(tAny));
  if (v.empty()) return tAny;
  const T r = Union(v, true);
  return r == tNull || r == tUndefined || (Y(r).k == K::Union && NonNull(r) == tNever) ? tAny : r;
}

// const a = []; a.push(x); a[0] = y: what is put into it.
T Ctx::Grown(DH b) {
  const Body& body = *files[b.f].body;
  const Decl& y = D(b);
  const auto it = body.grown.find(y.name);
  if (it == body.grown.end()) return ArrayOf(tAny);
  const S s = SymOf(b);
  std::vector<T> v;
  int n = 0;
  for (ExprId e : it->second) {
    const Expr& x = body.u->exprs[e];
    const Expr& m = x.kind == ExprKind::Call ? body.u->exprs[body.u->exprs[x.a].a] : body.u->exprs[x.a];
    if (++n > 40 || Lookup(b.f, true, body.u->atoms[m.name], m.span.pos, mValue).sym != s) continue;
    if (x.kind == ExprKind::Index) {
      const uint32_t o = body.owner[e];
      if ((o & Body::Mask) == Body::Child && body.u->exprs[o & ~Body::Mask].b) v.push_back(Widen(TypeOfExpr({b.f, body.u->exprs[o & ~Body::Mask].b})));
      continue;
    }
    for (uint32_t i = 0; i < x.args.count; i++) {
      const EH a{b.f, body.u->lists[x.args.first + i]};
      if (a) v.push_back(E(a).kind == ExprKind::Spread ? ElementOf(TypeOfExpr({b.f, E(a).a})) : Widen(TypeOfExpr(a)));
    }
  }
  return ArrayOf(v.empty() ? tAny : Union(std::move(v), true));
}

// const { a, ...r } = v and const [a, ...r] = v: r. Its siblings take their values from the same expression.
T Ctx::RestOf(DH d, EH i) {
  const EH src{i.f, E(i).a};
  const T t = NonNull(TypeOfExpr(src));
  if (Bad(t)) return t;
  const Unit& u = U(i);
  const Ty y = Y(t);
  std::vector<T> names;
  size_t from = 0;
  const Decl& x = D(d);
  for (ExprId e = i.id; e-- > 1;) {
    const Expr& a = u.exprs[e];
    if (a.a != src.id || (a.kind != ExprKind::Member && a.kind != ExprKind::Index)) {
      if (i.id - e > 400) break;
      continue;
    }
    if (a.kind == ExprKind::Member) names.push_back(Lit(K::StrLit, u.atoms[a.name]));
    else if (a.args.count) from = std::max<size_t>(from, strtoul(u.atoms[u.exprs[u.lists[a.args.first]].name].c_str(), nullptr, 10) + 1);
  }
  (void)x;
  if (y.k == K::Arr) return ArrayOf(y.a);
  if (y.k == K::Tup) {
    Ty r;
    r.k = K::Tup;
    for (size_t k = from; k < y.args.size(); k++) r.args.push_back(y.args[k]), r.list2.push_back(y.list2[k]);
    if (r.args.size() == 1 && (r.list2[0] & kRest)) return ArrayOf(r.args[0]);
    return New(std::move(r));
  }
  if (y.k == K::Any) return tAny;
  if (y.k == K::Ref && ElementOf(t) != tErr && names.empty()) return ArrayOf(ElementOf(t));
  if (names.empty()) return t;
  Ty r;
  r.k = K::Rest, r.a = t, r.args = std::move(names);
  return New(std::move(r));
}

// The type a parameter without one has from where its function stands; kNone: nothing is expected there.
T Ctx::LambdaParam(DH p) {
  const DH fn = Parent(p);
  if (!fn) return kNone;
  const Decl& x = D(p);
  uint32_t i = 0;
  for (DeclId k : files[p.f].body->Kids(fn.id & ~kBody)) {
    const Decl& o = U(p).decls[k];
    if (k == (p.id & ~kBody)) break;
    if (o.kind == DeclKind::Param && !(o.flags & F_Implicit)) i++;
  }
  T c = tErr;
  bool any = false;
  if (D(fn).kind == DeclKind::Function) {
    const ExprId l = files[p.f].body->ExprOf(fn.id & ~kBody);
    if (!l) return kNone;
    const EH e{p.f, l};
    if (const uint32_t o = OwnerOf(e); (o & Body::Mask) == Body::Child) {  // (function (x) { .. })(1)
      const EH call{p.f, o & ~Body::Mask};
      if (E(call).kind == ExprKind::Call && E(call).a == l) {
        if (i >= E(call).args.count) return tUndefined;
        const EH a{p.f, U(e).lists[E(call).args.first + i]};
        return a ? Widen(TypeOfExpr(a)) : tErr;
      }
    }
    c = Contextual(e, &any);
  } else if (D(fn).kind == DeclKind::Method && D(Parent(fn)).kind == DeclKind::Object) {
    const ExprId o = files[p.f].body->ExprOf(D(fn).parent);
    if (!o) return kNone;
    const T t = Contextual({p.f, o}, &any);
    if (Bad(t)) return any ? tErr : kNone;
    c = PropType(NonNull(t), Name(fn));
  } else {
    return kNone;
  }
  if (Bad(c)) return any ? tErr : kNone;
  if (c == tAny) return tAny;
  c = NonNull(c);
  std::vector<Sig> sg;
  Sigs(c, false, sg);
  if (sg.empty()) return Y(c).k == K::Err ? tErr : kNone;
  std::vector<T> v;
  for (auto& s : sg) {
    const auto ps = Params(s);
    T t = tErr;
    if (x.flags & F_Rest) {
      if (i < ps.size() && ps[i].rest) {
        t = ParType(s, ps[i], i);
      } else {
        Ty r;
        r.k = K::Tup;
        for (size_t k = i; k < ps.size(); k++) {
          T a = ParType(s, ps[k], k);
          if (ps[k].rest) a = Y(Eval(a)).k == K::Arr ? Y(Eval(a)).a : tAny;
          r.args.push_back(a), r.list2.push_back(StrId(ps[k].name) | (ps[k].rest ? kRest : ps[k].optional ? kOptional : 0));
        }
        t = New(std::move(r));
      }
    } else {
      t = ParamAt(s, ps, i);
      if (Bad(t) && i >= ps.size() && !(!ps.empty() && ps.back().rest)) continue;
    }
    v.push_back(t);
  }
  if (v.empty()) return kNone;
  if (std::any_of(v.begin(), v.end(), [&](T t) { return Bad(t); })) return v.size() == 1 ? v[0] : tErr;
  return Union(std::move(v));
}

void Ctx::ObjectParts(DH d, std::vector<EH>& out) {
  if (D(d).flags & F_NoBody) return;
  const DH b = ToBody(d);
  if (!b) return;
  const ExprId o = files[b.f].body->ExprOf(b.id & ~kBody);
  if (!o) return;
  const Expr& x = E({b.f, o});
  for (uint32_t i = 0; i < x.args.count; i++) {
    const EH a{b.f, U(b).lists[x.args.first + i]};
    if (a && E(a).kind == ExprKind::Spread) out.push_back({b.f, E(a).a});
  }
}

// ---------------------------------------------------------------- what is expected
bool Ctx::ConstContext(EH e) {
  for (int i = 0; i < 40; i++) {
    const uint32_t o = OwnerOf(e), id = o & ~Body::Mask;
    if ((o & Body::Mask) == Body::Init) {
      const Decl& d = U(e).decls[id];
      if (d.kind != DeclKind::Property || d.parent == kNone) return false;
      const ExprId x = files[e.f].body->ExprOf(d.parent);
      if (!x) return false;
      e.id = x;
      continue;
    }
    if ((o & Body::Mask) != Body::Child) return false;
    const Expr& p = E({e.f, id});
    if (p.kind == ExprKind::Cast) {
      const Type& t = U(e).types[p.type];
      if (t.kind == TypeKind::Prim && U(e).atoms[t.name] == "const") return true;
      if (t.kind != TypeKind::None) return false;
    } else if (p.kind != ExprKind::Array && p.kind != ExprKind::Spread && p.kind != ExprKind::Cond) {
      return false;
    }
    e.id = id;
  }
  return false;
}

// Does the expected type c have literals of the kind of t, so that t does not become string / number?
bool Ctx::WantsLiteral(T c, T t, int depth) {
  if (depth > 6) return false;
  c = Eval(c);
  const Ty y = Y(c);
  const Ty& x = Y(t);
  if (x.k == K::Union) {
    for (T a : std::vector<T>(x.args))
      if (Y(a).fresh && WantsLiteral(c, a, depth + 1)) return true;
    return false;
  }
  switch (y.k) {
    case K::Union: case K::Inter:
      for (T a : y.args)
        if (WantsLiteral(a, t, depth + 1)) return true;
      return false;
    case K::StrLit: case K::Tpl: case K::KeyOf: return x.k == K::StrLit;
    case K::NumLit: return x.k == K::NumLit;
    case K::BoolLit: return x.k == K::BoolLit;
    case K::Boolean: return false;
    case K::EnumLit: return x.k == K::EnumLit;
    case K::Param: {
      const T k = Constraint(c);
      const K q = Y(Eval(k)).k;
      if (q == K::String) return x.k == K::StrLit;
      if (q == K::Number) return x.k == K::NumLit;
      if (q == K::Boolean) return x.k == K::BoolLit;
      return k != tUnknown && k != c && WantsLiteral(k, t, depth + 1);
    }
    case K::Idx: {
      const T k = Constraint(c);
      return k != tUnknown && k != c && WantsLiteral(k, t, depth + 1);
    }
    default: return false;
  }
}

// `any`: something is expected, even when it is not known what.
T Ctx::Contextual(EH e, bool* any) {
  bool dummy;
  if (!any) any = &dummy;
  *any = false;
  if (!e || Stop() || Deep()) return tErr;
  const uint32_t o = OwnerOf(e), id = o & ~Body::Mask;
  const Unit& u = U(e);
  switch (o & Body::Mask) {
    case Body::Init: {
      const Decl& d = u.decls[id];
      const DH h = FromBody(e.f, id);
      if (d.type) return *any = true, TypeOfNode({e.f, d.type | kBody}, 0);
      if (d.kind == DeclKind::Property && d.parent != kNone) {
        const ExprId x = files[e.f].body->ExprOf(d.parent);
        if (!x) return tErr;
        const T c = Contextual({e.f, x}, any);
        return Bad(c) ? tErr : PropOrIndex(Discriminate(c, {e.f, x}), NameOf(h));
      }
      if (d.kind == DeclKind::Param) {
        const T t = LambdaParam({e.f, id | kBody});
        if (t == kNone) return tErr;
        return *any = true, t;
      }
      return tErr;
    }
    case Body::Return: {
      const Decl& d = u.decls[id];
      const DH fn = FromBody(e.f, id);
      T r = tErr;
      if (d.type) {
        *any = true;
        r = TypeOfNode({e.f, d.type | kBody}, 0);
        if (Y(r).k == K::Boolean && u.types[d.type].kind == TypeKind::Predicate) return tBoolean;
      } else {
        T c = tErr;
        if (d.kind == DeclKind::Function) {
          const ExprId l = files[e.f].body->ExprOf(id);
          if (!l) return tErr;
          c = Contextual({e.f, l}, any);
        } else if ((d.kind == DeclKind::Method || d.kind == DeclKind::Property) && d.parent != kNone && u.decls[d.parent].kind == DeclKind::Object) {
          const ExprId x = files[e.f].body->ExprOf(d.parent);
          if (!x) return tErr;
          c = Contextual({e.f, x}, any);
          if (!Bad(c)) c = PropOrIndex(c, Name(fn));
          if (d.kind == DeclKind::Property) return c;
        }
        if (Bad(c)) return tErr;
        std::vector<Sig> sg;
        Sigs(NonNull(c), false, sg);
        if (sg.empty()) return tErr;
        std::vector<T> v;
        for (auto& s : sg) v.push_back(RetType(s));
        r = Union(std::move(v));
      }
      if (d.flags & F_Generator) return ElementOf(NonNull(r), d.flags & F_Async);
      if (d.flags & F_Async) return Awaited(r);
      return r;
    }
    case Body::Child: break;
    default: return tErr;
  }
  const EH p{e.f, id};
  const Expr x = E(p);
  uint32_t at = kNone;
  for (uint32_t i = 0; i < x.args.count && at == kNone; i++)
    if (u.lists[x.args.first + i] == e.id) at = i;
  switch (x.kind) {
    case ExprKind::Call: case ExprKind::New: {
      if (at == kNone || e.id == x.a) return tErr;
      *any = true;
      if (x.kind == ExprKind::Call && x.a && E({e.f, x.a}).kind == ExprKind::Name && u.atoms[E({e.f, x.a}).name] == "import") return tErr;
      if (auto it = inCall_.find(p.key()); it != inCall_.end()) {
        low_ = std::min(low_, it->second.depth);
        if (!it->second.known) return tErr;
        const Sig s = it->second.sig;
        return ParamAt(s, Params(s), at);
      }
      const Call c = Resolve(p);
      std::vector<T> v;
      for (auto& s : c.sigs) {
        if (open_ && s.inferred && !x.targs.count) {  // what the result is expected to be, or nothing but the constraints
          Sig o = s;
          std::vector<std::pair<uint64_t, std::vector<T>>> f;
          o.inferred = 0;
          for (DH d : SigTypeParams(s)) f.push_back({d.key(), {}});
          const T ret = RetTypeOpen(o), want = !Bad(ret) && Refs(ret) ? Contextual(p) : tErr;
          if (!Bad(want) && want != tAny && want != tUnknown) InferTo(ret, want, f, 0);
          for (DH d : SigTypeParams(s))
            if (D(d).type)
              for (auto& q : f)
                if (q.first == d.key() && q.second.empty()) q.second.push_back(TypeOfNode({d.f, D(d).type | (d.id & kBody)}, s.env));
          o.inferred = EnvNow(f);
          v.push_back(ParamAt(o, Params(o), at));
          continue;
        }
        v.push_back(ParamAt(s, Params(s), at));
      }
      if (v.empty()) return TypeOfExpr({e.f, x.a}) == tAny ? tAny : tErr;
      for (T t : v)
        if (Bad(t)) return v.size() == 1 ? t : tErr;
      return c.sigs.size() == 1 ? v[0] : Union(std::move(v));
    }
    case ExprKind::Array: {
      const T c = Contextual(p, any);
      if (Bad(c) || at == kNone) return tErr;
      T n = Eval(NonNull(c));
      if (Y(n).k == K::Param) n = Apparent(n);
      std::vector<T> v;
      for (T a : Y(n).k == K::Union ? std::vector<T>(Y(n).args) : std::vector<T>{n}) {
        const Ty& y = Y(a);
        T q = tErr;
        if (y.k == K::Tup) q = IndexType(a, Lit(K::NumLit, std::to_string(at)));
        else if (y.k == K::Arr) q = y.a;
        else if (y.k == K::Ref) q = ElementOf(a);
        if (!Bad(q) && q != tUndefined) v.push_back(q);
      }
      return v.empty() ? tErr : Union(std::move(v));
    }
    case ExprKind::Cond: return e.id == x.a ? tErr : Contextual(p, any);
    case ExprKind::Binary: {
      if (x.op != Op::Logical && x.op != Op::Coalesce && x.op != Op::Comma) return tErr;
      if (x.op == Op::Comma && e.id == x.a) return tErr;
      const T c = Contextual(p, any);
      if (!Bad(c) || e.id == x.a || x.op == Op::Comma || OpText(p).starts_with("&&")) return c;
      const T l = TypeOfExpr({e.f, x.a});
      return l;
    }
    case ExprKind::Assign: {
      if (e.id == x.a || !x.a) return tErr;
      if (const uint32_t t = OwnerOf(p); (t & Body::Mask) == Body::Child && E({e.f, t & ~Body::Mask}).kind == ExprKind::Tag && E({e.f, x.a}).kind == ExprKind::Name) {
        const EH tag{e.f, t & ~Body::Mask};
        if (IsAttribute(tag, p)) {
          *any = true;
          const T c = JsxProps(tag);
          return Bad(c) ? tErr : PropOrIndex(c, u.atoms[E({e.f, x.a}).name]);
        }
      }
      const EH l{e.f, x.a};
      if (E(l).kind == ExprKind::Member) {
        if (files[e.f].stub->js) {  // this.x = v is where x comes from
          std::vector<Prop> ps;
          if (GetProp(NonNull(TypeOfExpr({e.f, E(l).a})), u.atoms[E(l).name], ps) != Tri::Yes || ps.empty() || !ps[0].sym) return tErr;
          bool typed = false;
          for (DH d : syms[ps[0].sym].d) typed = typed || D(d).type;
          if (!typed) return tErr;
        }
        *any = true;
        return PropType(NonNull(TypeOfExpr({e.f, E(l).a})), u.atoms[E(l).name]);
      }
      if (E(l).kind == ExprKind::Name) {
        const S s = Lookup(e.f, true, u.atoms[E(l).name], E(l).span.pos, mValue).sym;
        if (!s || syms[s].d.empty()) return tErr;
        if (!D(First(s)).type) {  // let x = f(); x = v: what f gives
          const EH i = ValueOf(First(s));
          if (!i || E(i).kind == ExprKind::Literal || (E(i).kind == ExprKind::Object && !E(i).args.count)) return tErr;
          const T t = TypeOfSym(s);
          return t == tAny ? tErr : (*any = true, t);
        }
        return *any = true, TypeOfSym(s);
      }
      return tErr;
    }
    case ExprKind::Cast: {
      const Type& t = u.types[x.type];
      if (t.kind == TypeKind::Prim && u.atoms[t.name] == "const") return Contextual(p, any);
      return *any = true, TypeOfNode({e.f, x.type | kBody}, 0);
    }
    case ExprKind::Await: return Contextual(p, any);
    case ExprKind::Spread: {
      const uint32_t t = OwnerOf(p);
      if ((t & Body::Mask) == Body::Child && E({e.f, t & ~Body::Mask}).kind == ExprKind::Object) return Contextual({e.f, t & ~Body::Mask}, any);
      if ((t & Body::Mask) == Body::Child && E({e.f, t & ~Body::Mask}).kind == ExprKind::Tag) return *any = true, JsxProps({e.f, t & ~Body::Mask});
      return tErr;
    }
    case ExprKind::Tag: {
      if (at == kNone) return tErr;
      *any = true;
      const T c = JsxProps(p);
      if (Bad(c)) return tErr;
      const T k = PropType(NonNull(c), "children");
      if (Bad(k) || Y(NonNull(k)).k != K::Union) return k;
      std::vector<T> v;
      for (T a : std::vector<T>(Y(NonNull(k)).args)) v.push_back(Y(a).k == K::Arr ? Y(a).a : a);
      return Union(std::move(v));
    }
    default: return tErr;
  }
}

// The property `name` of an expected type: of those members of a union that have it.
// Of a union, the members that have the literals the object has: { kind: "a", .. }.
T Ctx::Discriminate(T c, EH obj) {
  c = NonNull(c);
  if (Y(c).k != K::Union) return c;
  const Info& in = *files[obj.f].body;
  std::vector<T> v = Y(c).args;
  for (DeclId k : in.Kids(E(obj).decl)) {
    const Decl& d = in.u->decls[k];
    if (d.kind != DeclKind::Property || !d.init || !d.name || v.size() < 2) continue;
    const Expr& i = in.u->exprs[d.init];
    if (i.kind != ExprKind::Literal && i.kind != ExprKind::Member) continue;
    const string n = NameOf({obj.f, k | kBody});
    const T t = Regular(TypeOfExpr({obj.f, d.init}));
    if (Y(t).k < K::Undefined || (Y(t).k > K::Null && Y(t).k < K::StrLit) || Y(t).k > K::EnumLit) continue;
    std::vector<T> w;
    for (T a : v)
      if (Y(a).k > K::EnumLit)
        if (const T p = PropType(a, n); !Bad(p) && Assignable(t, p) != Tri::No) w.push_back(a);
    if (!w.empty()) v = std::move(w);
  }
  return Union(std::move(v));
}

T Ctx::PropOrIndex(T c, std::string_view name) {
  c = NonNull(c);
  if (Y(c).k == K::Param || Y(c).k == K::Idx) c = Apparent(c);
  std::vector<T> v;
  const string n(name);
  for (T a : Y(c).k == K::Union ? std::vector<T>(Y(c).args) : std::vector<T>{c}) {
    std::vector<Prop> p;
    if (Y(a).k >= K::Any && Y(a).k <= K::EnumLit) {
      if (a == tAny) return tAny;
      continue;
    }
    const Tri r = GetProp(a, n, p);
    if (r == Tri::Yes && !p.empty() && !(p[0].sym && IsLib(First(p[0].sym)) && Name(Parent(First(p[0].sym))) == "Object")) {
      v.push_back(PropType(a, n));
      continue;
    }
    if (const T x = IndexSig(a, !n.empty() && isdigit((uint8_t)n[0])); !Bad(x)) v.push_back(x);
  }
  if (v.empty()) return tErr;
  for (T x : v)
    if (Bad(x)) return tErr;
  return Union(std::move(v));
}

// ---------------------------------------------------------------- expressions
T Ctx::TypeOfExpr(EH e) {
  if (!e || Stop() || Deep()) return tErr;
  const Closed closed(open_);
  T r;
  if (Known(exprs_, e.key(), 0, r)) return r;
  int index = 0;
  if (!Enter(busyExpr_, e.key(), 0, index)) return tErr;
  const int before = low_;
  low_ = INT_MAX;
  r = TypeOfExpr0(e);
  if (Banged(e)) r = NonNull(r);
  Leave(busyExpr_, e.key(), 0, index);
  Keep(exprs_, e.key(), 0, r, before);
  return r;
}

// x!, (x)!: the parser leaves no node for it.
bool Ctx::Banged(EH e) {
  const Expr& x = E(e);
  if (!x.span.len || files[e.f].stub->js) return false;
  const std::string_view s = *files[e.f].body->text;
  size_t i = x.span.end(), j = x.span.pos;
  for (int n = 0; n < 20; n++) {
    while (i < s.size() && s[i] == ' ') i++;
    if (i >= s.size()) return false;
    if (s[i] == '!') return i + 1 >= s.size() || s[i + 1] != '=';
    if (s[i] != ')') return false;
    i++;
    while (j > 0 && (uint8_t)s[j - 1] <= ' ') j--;
    if (!j || s[j - 1] != '(') return false;
    j--;
    // brackets of a call are not around the expression
    size_t k = j;
    while (k > 0 && (uint8_t)s[k - 1] <= ' ') k--;
    size_t w = k;
    while (w > 0 && (isalnum((uint8_t)s[w - 1]) || s[w - 1] == '_' || s[w - 1] == '$' || (uint8_t)s[w - 1] >= 0x80)) w--;
    if (k > 0 && (s[k - 1] == ')' || s[k - 1] == ']' || s[k - 1] == '>' && (k < 2 || s[k - 2] != '='))) return false;
    if (w < k) {
      const std::string_view word = s.substr(w, k - w);
      bool key = false;
      for (const char* q : {"return", "typeof", "await", "in", "of", "case", "yield", "void", "delete", "throw", "else", "do", "instanceof"}) key = key || word == q;
      if (!key) return false;
    }
  }
  return false;
}

// a?.b.c: can the chain have ended early?
bool Ctx::Broken(EH e) {
  if (!strictNull) return false;
  for (int i = 0; i < 200; i++) {
    const Expr& x = E(e);
    if ((x.kind != ExprKind::Member && x.kind != ExprKind::Call && x.kind != ExprKind::Index) || !x.a) return false;
    const EH a{e.f, x.a};
    if (E(a).span.end() > x.span.end() || E(a).span.len == 0) return false;
    bool paren = false;
    if (After(a, &paren).starts_with("?.") && HasNull(TypeOfExpr(a))) return true;
    if (paren) return false;
    e = a;
  }
  return false;
}

T Ctx::ThisAt(uint32_t f, uint32_t pos) {
  const Body& b = *files[f].body;
  const Unit& u = *b.u;
  for (DeclId d = b.Around(pos, [](const Decl&) { return true; }); d != kNone; d = u.decls[d].parent) {
    const Decl& x = u.decls[d];
    const DH h = FromBody(f, d);
    const bool member = x.kind == DeclKind::Method || x.kind == DeclKind::Property || x.kind == DeclKind::Field || x.kind == DeclKind::Constructor;
    if (FnKind(x.kind) || x.kind == DeclKind::Property)
      for (DeclId k : b.Kids(d))
        if (u.decls[k].kind == DeclKind::Param && (u.decls[k].flags & F_Implicit) && u.atoms[u.decls[k].name] == "this") return TypeOfDecl(FromBody(f, k));
    if (member && x.parent != kNone) {
      const Decl& p = u.decls[x.parent];
      if (p.kind == DeclKind::Class || p.kind == DeclKind::Interface || p.kind == DeclKind::Function) {
        if (p.kind == DeclKind::Function && !b.js) continue;
        const S s = SymOf(FromBody(f, x.parent));
        if (x.kind == DeclKind::Field && p.kind == DeclKind::Function && x.init && !u.exprs[x.init].span.has(pos)) continue;
        if (x.flags & F_Static) return TypeOfSym(s);
        Ty t;
        t.k = K::This, t.a = s;
        return New(std::move(t));
      }
      if (p.kind == DeclKind::Object && x.kind != DeclKind::Field) {
        if (x.kind == DeclKind::Property && !(x.flags & (F_Getter | F_Setter))) {
          // a: function () { this }: goes on below, when the function is met
          continue;
        }
        return ThisOfObject(f, x.parent);
      }
    }
    if (x.kind != DeclKind::Function) continue;
    const ExprId l = b.ExprOf(d);
    if (l) {
      const std::string_view s = std::string_view(*b.text).substr(x.span.pos, x.span.len);
      size_t i = 0;
      SkipSpace(s, i);
      if (s.substr(i).starts_with("async")) i += 5, SkipSpace(s, i);
      if (!s.substr(i).starts_with("function")) continue;  // an arrow function
      // what is expected can say it: (this: T) => ..
      const EH e{f, l};
      const T c = Contextual(e);
      if (!Bad(c)) {
        std::vector<Sig> sg;
        Sigs(NonNull(c), false, sg);
        for (auto& g : sg)
          if (g.d)
            for (DeclId k : Kids(g.d)) {
              const DH ph{g.d.f, k | (g.d.id & kBody)};
              if (D(ph).kind == DeclKind::Param && (D(ph).flags & F_Implicit) && Name(ph) == "this") return TypeOfDecl(Canon(ph), g.inferred ? BindAll(g.env, envs[g.inferred]) : g.env);
            }
      }
      const uint32_t o = OwnerOf(e);
      if ((o & Body::Mask) == Body::Init) {
        const Decl& v = u.decls[o & ~Body::Mask];
        if (v.kind == DeclKind::Property && v.parent != kNone) return ThisOfObject(f, v.parent);
        if (v.kind == DeclKind::Field && v.parent != kNone) {
          const S s = SymOf(FromBody(f, v.parent));
          return v.flags & F_Static ? TypeOfSym(s) : InstanceOf(s);
        }
      }
      if ((o & Body::Mask) == Body::Child) {  // a.b = function () { this }: a
        const Expr& p = u.exprs[o & ~Body::Mask];
        if (p.kind == ExprKind::Assign && p.b == l && p.a && u.exprs[p.a].kind == ExprKind::Member) return TypeOfExpr({f, u.exprs[p.a].a});
      }
    }
    if (b.js) {
      const S s = SymOf(h);
      if (IsClassLike(s)) return InstanceOf(s);
    }
    return tErr;
  }
  if (b.js && !b.module) return tErr;
  return tErr;
}

T Ctx::ThisOfObject(uint32_t f, DeclId obj) {
  const Body& b = *files[f].body;
  const DH h = FromBody(f, obj);
  if (const ExprId o = b.ExprOf(obj)) {
    const T c = Contextual({f, o});
    if (!Bad(c)) {
      const T n = NonNull(c);
      for (T a : Y(n).k == K::Inter ? std::vector<T>(Y(n).args) : std::vector<T>{n})
        if (IsLibNamed(a, "ThisType")) return Y(a).args[0];
      if (n != tAny && n != tUnknown && Y(n).k != K::Param && Y(n).k != K::Union) return n;
    }
    // Foo.prototype = { a() { this } }
    const uint32_t w = b.owner[o];
    if ((w & Body::Mask) == Body::Init) {
      const Decl& v = b.u->decls[w & ~Body::Mask];
      if (v.kind == DeclKind::Field && b.u->atoms[v.name] == "prototype" && v.parent != kNone) return InstanceOf(SymOf(FromBody(f, v.parent)));
    }
  }
  Ty t;
  t.k = K::Obj, t.a = h.f, t.b = h.id;
  return New(std::move(t));
}

T Ctx::TypeOfExpr0(EH e) {
  const Expr x = E(e);
  const Unit& u = U(e);
  const EH a{e.f, x.a}, b{e.f, x.b}, c{e.f, x.c};
  const bool js = files[e.f].stub->js;
  auto chain = [&](T t) { return !Bad(t) && Broken(e) ? Union({t, tUndefined}) : t; };
  switch (x.kind) {
    case ExprKind::Name: {
      const string name(u.atoms[x.name]);
      const Found r = Lookup(e.f, true, name, x.span.pos, mValue);
      if (!r.sym) {
        if (r.imp) return tErr;
        if (name == "arguments") return GlobalRef(home, "IArguments");
        if (name == "undefined") return tUndefined;
        if (name == "globalThis") return GlobalThis();
        if (js && name == "module") return tAny;
        if (js && name == "exports" && files[e.f].stub->module) return TypeOfSym(ModSym(files[e.f].id));
        return tErr;
      }
      return TypeOfRef(e, r.sym, TypeOfSym(r.sym));
    }
    case ExprKind::Member: {
      if (!x.a) return tErr;
      if (E(a).kind == ExprKind::Name && u.atoms[E(a).name] == "import") return GlobalRef(home, "ImportMeta");
      const string name(u.atoms[x.name]);
      if (js && name == "exports" && E(a).kind == ExprKind::Name && u.atoms[E(a).name] == "module" && !Lookup(e.f, true, "module", E(a).span.pos, mValue).sym) return TypeOfSym(Whole(ModSym(files[e.f].id)));
      const T l = NonNull(TypeOfExpr(a));
      if (l == tAny) return tAny;
      std::vector<Prop> p;
      const Tri r = GetProp(l, name, p);
      if (r == Tri::Yes) {
        const T t = PropType(l, name);
        return chain(x.span.len ? TypeOfRef(e, p.size() == 1 ? p[0].sym : 0, t) : t);
      }
      if (r == Tri::Maybe) return tErr;
      const T i = IndexSig(l, false);
      if (!Bad(i)) return chain(TypeOfRef(e, 0, i));
      return tErr;
    }
    case ExprKind::Call: return chain(CallType(e));
    case ExprKind::New: {
      if (!x.a) return tErr;
      const T ct = TypeOfExpr(a);
      if (ct == tAny) return tAny;
      const Call r = Resolve(e);
      if (r.sigs.empty()) return tErr;
      const T t = RetType(r.sigs[0]);
      for (auto& s : r.sigs)
        if (RetType(s) != t) return tErr;
      return t;
    }
    case ExprKind::Index: {
      const T l = NonNull(TypeOfExpr(a));
      if (l == tAny) return TypeOfRef(e, 0, tAny);
      if (!x.args.count) return tErr;
      const EH k{e.f, u.lists[x.args.first]};
      const T t = IndexType(l, Regular(TypeOfExpr(k)));
      return chain(Bad(t) ? t : TypeOfRef(e, 0, t));
    }
    case ExprKind::Literal: {
      std::string_view s = x.name ? std::string_view(u.atoms[x.name]) : Text(e, x.span);
      switch (x.lit) {
        case Lit::String: {
          std::string_view s = Text(e, x.span);
          if (s.size() < 2) return tString;
          if (s.size() > 2000) return tString;
          return Lit_(K::StrLit, Unescape(s.substr(1, s.size() - 2)));
        }
        case Lit::Number:
          if (s.empty()) return tNumber;
          return Lit_(s.back() == 'n' ? K::BigLit : K::NumLit, NumText(s));
        case Lit::Bool: return Lit_(K::BoolLit, Text(e, {x.span.pos, 1}) == "t" ? "1" : "");
        case Lit::Null: return tNull;
        case Lit::Undefined: return tUndefined;
        case Lit::Regex: return GlobalRef(home, "RegExp");
        default: return tErr;
      }
    }
    case ExprKind::Lambda: {
      if (x.decl == kNone) return tErr;
      const DH d = FromBody(e.f, x.decl);
      Ty t;
      t.k = K::Fn, t.a = d.f, t.b = d.id;
      return New(std::move(t));
    }
    case ExprKind::This: return TypeOfRef(e, 0, ThisAt(e.f, x.span.pos));
    case ExprKind::Base: {
      T t = ThisAt(e.f, x.span.pos);
      S cls = 0;
      bool stat = false;
      if (Y(t).k == K::This || (Y(t).k == K::Ref && js)) cls = Y(t).a;
      else if (Y(t).k == K::Val) cls = Y(t).a, stat = true;
      if (!cls) return tErr;
      const uint32_t o = OwnerOf(e);
      const bool call = (o & Body::Mask) == Body::Child && E({e.f, o & ~Body::Mask}).kind == ExprKind::Call && E({e.f, o & ~Body::Mask}).a == e.id;
      if (call || stat) {
        T ctor = tErr;
        const S s = BaseClass(cls, 0, &ctor);
        return s ? TypeOfSym(s) : ctor;
      }
      std::vector<T> args, bs;
      for (DH p : TypeParams(cls)) {
        Ty q;
        q.k = K::Param, q.a = p.f, q.b = p.id;
        args.push_back(New(std::move(q)));
      }
      Bases(cls, args, bs);
      return bs.empty() ? tErr : bs[0];
    }
    case ExprKind::Cast: {
      const Type& t = u.types[x.type];
      if (t.kind == TypeKind::Prim && u.atoms[t.name] == "const") return Regular(TypeOfExpr(a));
      if (x.a && x.type && t.span.pos > E(a).span.end() && After(a).starts_with("satisfies")) return TypeOfExpr(a);
      return TypeOfNode({e.f, x.type | kBody}, 0);
    }
    case ExprKind::Is: return tBoolean;
    case ExprKind::Await: return Awaited(TypeOfExpr(a));
    case ExprKind::Unary: {
      const char ch = Text(e, {x.span.pos, 1})[0];
      if (x.op == Op::Not || ch == '!') {
        return tBoolean;
      }
      const std::string_view s = Text(e, x.span);
      if (s.starts_with("typeof")) {
        std::vector<T> v;
        for (const char* n : {"string", "number", "bigint", "boolean", "symbol", "undefined", "object", "function"}) v.push_back(Lit(K::StrLit, n));
        return Union(std::move(v));
      }
      if (s.starts_with("delete")) return tBoolean;
      if (s.starts_with("void")) return tUndefined;
      const T t = TypeOfExpr(a);
      if (Y(t).k == K::NumLit && ch == '-' && s.size() > 1 && s[1] != '-') return Lit_(K::NumLit, "-" + strs[Y(t).a]);
      if (Y(t).k == K::NumLit && ch == '+' && s.size() > 1 && s[1] != '+') return t;
      const K k = Y(Eval(t)).k;
      return k == K::BigInt || k == K::BigLit ? tBigInt : tNumber;
    }
    case ExprKind::Binary: return BinaryType(e);
    case ExprKind::Cond: return Union({TypeOfExpr(b), TypeOfExpr(c)}, true);
    case ExprKind::Assign: {
      if (!x.b) return tErr;
      const std::string_view op = OpText(e);
      if (op == "=" || op.empty() || !x.a) return TypeOfExpr(b);
      if (op == "||=" || op == "&&=") return Union({TypeOfExpr(a), TypeOfExpr(b)}, true);
      if (op == "\?\?=") return Union({NonNull(TypeOfExpr(a)), TypeOfExpr(b)}, true);
      return Arith(TypeOfExpr(a), TypeOfExpr(b), op == "+=");
    }
    case ExprKind::Array: return ArrayType(e);
    case ExprKind::Object: {
      if (x.decl == kNone) return tErr;
      const DH d = FromBody(e.f, x.decl);
      if (D(d).kind == DeclKind::Class) return TypeOfSym(SymOf(d));
      Ty t;
      t.k = K::Obj, t.a = d.f, t.b = d.id;
      return New(std::move(t));
    }
    case ExprKind::Element: {
      const T t = TypeOfExpr(a);
      const std::string_view s = *files[e.f].body->text;
      // for await (const x of y)
      size_t i = x.span.pos ? x.span.pos : E(a).span.pos;
      bool async = false;
      const uint32_t from = (uint32_t)(i > 300 ? i - 300 : 0);
      if (const size_t w = s.substr(from, i - from).rfind("for"); w != s.npos) {
        size_t j = from + w + 3;
        SkipSpace(s, j);
        async = s.substr(j).starts_with("await");
      }
      return ElementOf(NonNull(t), async);
    }
    case ExprKind::Key: return tString;
    case ExprKind::Spread: return TypeOfExpr(a);
    case ExprKind::Tag: return JsxElement(e.f);
    case ExprKind::Template: return tString;
    case ExprKind::DeclValue: return x.decl == kNone ? tErr : TypeOfDecl(FromBody(e.f, x.decl));
    default: return tErr;
  }
}

T Ctx::Lit_(K k, const string& s) {
  if (k != K::BoolLit) return Lit(k, s, true);
  Ty t;
  t.k = K::BoolLit, t.a = !s.empty(), t.fresh = true;
  return New(std::move(t));
}

T Ctx::Arith(T l, T r, bool plus) {
  l = Eval(l), r = Eval(r);
  auto base = [&](T t) -> T {
    if (Y(t).k == K::Param || Y(t).k == K::Idx || Y(t).k == K::This) t = Eval(Constraint(t));
    const Ty& y = Y(t);
    if (y.k == K::Union) {
      T r = 0;
      for (T a : y.args) {
        const T q = Y(a).k == K::StrLit ? tString : Y(a).k == K::NumLit || Y(a).k == K::Enum || Y(a).k == K::EnumLit ? tNumber : a;
        if (r && r != q) return tErr;
        r = q;
      }
      return r;
    }
    if (y.k == K::StrLit || y.k == K::Tpl) return tString;
    if (y.k == K::NumLit) return tNumber;
    if (y.k == K::Enum || y.k == K::EnumLit) return EnumBase(t);
    if (y.k == K::BigLit) return tBigInt;
    return t;
  };
  const T a = base(l), b = base(r);
  if (plus) {
    if (a == tString || b == tString) return tString;
    if (a == tNumber && b == tNumber) return tNumber;
    if (a == tBigInt && b == tBigInt) return tBigInt;
    if (Bad(a) || Bad(b)) return tErr;
    return a == tAny || b == tAny ? tAny : tErr;
  }
  return a == tBigInt || b == tBigInt ? tBigInt : tNumber;
}

T Ctx::BinaryType(EH e) {
  const Expr x = E(e);
  const EH a{e.f, x.a}, b{e.f, x.b};
  switch (x.op) {
    case Op::Compare: case Op::Not: return tBoolean;
    case Op::Arith: return Arith(TypeOfExpr(a), TypeOfExpr(b), OpText(e) == "+");
    case Op::Comma: return TypeOfExpr(b);
    case Op::Coalesce: {
      T l = TypeOfExpr(a);
      const T r = TypeOfExpr(b);
      if (Bad(l)) return tErr;
      if (!E(a).span.len || E(b).span.pos <= E(a).span.pos || !OpText(e).starts_with("??")) {  // the default of a pattern: only for undefined
        l = Eval(l);
        std::vector<T> v;
        for (T t : Y(l).k == K::Union ? std::vector<T>(Y(l).args) : std::vector<T>{l})
          if (t != tUndefined) v.push_back(t);
        const T c = Union(std::vector<T>(v));
        v.push_back(WantsLiteral(c, r) ? Regular(r) : Widen(r));
        return Union(std::move(v), true);
      }
      return strictNull && !HasNull(Eval(l)) && Y(Eval(l)).k != K::Param && l != tAny && l != tUnknown ? l : Union({NonNull(l), r}, true);
    }
    case Op::Logical: {
      const T l = TypeOfExpr(a), r = TypeOfExpr(b);
      if (OpText(e).starts_with("&&")) {
        if (Bad(l)) return tErr;
        T f = Truthy(l, false);
        std::vector<T> v = Y(f).k == K::Union ? Y(f).args : std::vector<T>{f};
        for (T& t : v)
          if (t == tString) t = Lit(K::StrLit, "");
          else if (t == tNumber) t = Lit(K::NumLit, "0");
          else if (t == tBoolean) t = tFalse;
        f = Union(std::move(v));
        return !strictNull || f == tNever ? r : Union({f, r}, true);
      }
      return Bad(l) ? tErr : strictNull && Truthy(l, false) == tNever ? l : Union({Truthy(l, true), r}, true);
    }
    default: return tErr;
  }
}

T Ctx::ArrayType(EH e) {
  const Expr x = E(e);
  const Unit& u = U(e);
  const bool lit = ConstContext(e);
  bool tuple = lit;
  T want = tErr;
  if (!lit) {
    want = Contextual(e);
    if (!Bad(want)) {
      T n = Eval(NonNull(want));
      if (Y(n).k == K::Param) n = Apparent(n);
      for (T t : Y(n).k == K::Union ? std::vector<T>(Y(n).args) : std::vector<T>{n}) tuple = tuple || Y(t).k == K::Tup;
    }
  }
  Ty y;
  y.k = K::Tup, y.b = lit;
  std::vector<T> v;
  for (uint32_t i = 0; i < x.args.count; i++) {
    const EH a{e.f, u.lists[x.args.first + i]};
    if (!a) {
      v.push_back(tUndefined), y.args.push_back(tUndefined), y.list2.push_back(0);
      continue;
    }
    if (Stop()) return tErr;
    if (i > 200) break;
    if (E(a).kind == ExprKind::Spread) {
      const T s = NonNull(TypeOfExpr({e.f, E(a).a}));
      const Ty q = Y(s);
      if (q.k == K::Tup) {
        y.args.insert(y.args.end(), q.args.begin(), q.args.end()), y.list2.insert(y.list2.end(), q.list2.begin(), q.list2.end());
        v.insert(v.end(), q.args.begin(), q.args.end());
        continue;
      }
      const T t = s == tAny ? tAny : ElementOf(s);
      v.push_back(t), y.args.push_back(t), y.list2.push_back(kRest);
      continue;
    }
    T t = TypeOfExpr(a);
    if (Y(t).fresh || Y(t).k == K::Union) {
      const T c = lit ? tErr : Contextual(a);
      t = lit || (!Bad(c) && WantsLiteral(c, t)) ? Regular(t) : Widen(t);
    }
    v.push_back(t), y.args.push_back(t), y.list2.push_back(0);
  }
  if (tuple) return New(std::move(y));
  return ArrayOf(v.empty() ? tNever : Union(std::move(v), true));
}

T Ctx::Awaited(T t) {
  if (Stop() || Deep()) return tErr;
  t = Eval(t);
  const Ty y = Y(t);
  switch (y.k) {
    case K::Union: {
      std::vector<T> v;
      for (T a : y.args) v.push_back(Awaited(a));
      return Union(std::move(v));
    }
    case K::Ref: {
      if (syms[y.a].d.empty()) return t;
      if (IsLib(First(y.a)) && !y.args.empty())
        if (const std::string_view n = Name(First(y.a)); n == "Promise" || n == "PromiseLike") return Awaited(y.args[0]);
      [[fallthrough]];
    }
    case K::Obj: case K::Inter: {
      std::vector<Prop> p;
      const Tri r = GetProp(t, "then", p);
      if (r == Tri::No) return t;
      if (r == Tri::Maybe) return tErr;
      std::vector<Sig> sg;
      Sigs(PropType(t, "then"), false, sg);
      if (sg.empty()) return t;
      std::vector<Sig> cb;
      Sigs(NonNull(ParamAt(sg[0], Params(sg[0]), 0)), false, cb);
      return cb.empty() ? tErr : Awaited(ParamAt(cb[0], Params(cb[0]), 0));
    }
    default: return t;
  }
}

T Ctx::ElementOf(T t, bool async) {
  if (Stop() || Deep()) return tErr;
  t = Eval(t);
  if (Y(t).k == K::Param || Y(t).k == K::This || Y(t).k == K::Idx) t = Apparent(t);
  const Ty y = Y(t);
  auto wrap = [&](T r) { return async && !Bad(r) ? Awaited(r) : r; };
  switch (y.k) {
    case K::Any: return tAny;
    case K::Arr: return wrap(y.a);
    case K::Tup: return wrap(IndexType(t, tNumber));
    case K::String: case K::StrLit: case K::Tpl: return tString;
    case K::Union: {
      std::vector<T> v;
      for (T a : y.args) {
        const T x = ElementOf(a, async);
        if (Bad(x)) return tErr;
        v.push_back(x);
      }
      return Union(std::move(v));
    }
    case K::Ref: case K::Obj: case K::Inter: break;
    default: return tErr;
  }
  for (const char* n : {"[Symbol.asyncIterator]", "[Symbol.iterator]"}) {
    if (!async && n[8] == 'a') continue;
    std::vector<Sig> sg;
    Sigs(PropType(t, n), false, sg);
    if (sg.empty()) continue;
    const T it = Eval(RetType(sg[0]));
    const Ty z = Y(it);
    const bool sync = n[8] != 'a';
    if (z.k == K::Ref && !z.args.empty() && IsLib(First(z.a))) return sync ? wrap(z.args[0]) : z.args[0];
    std::vector<Sig> nx;
    Sigs(PropType(it, "next"), false, nx);
    if (nx.empty()) return tErr;
    const T res = Eval(Awaited(RetType(nx[0])));
    std::vector<T> v;
    for (T a : Y(res).k == K::Union ? std::vector<T>(Y(res).args) : std::vector<T>{res}) {
      if (Eval(PropType(a, "done")) == tTrue) continue;
      v.push_back(PropType(a, "value"));
    }
    return v.empty() ? tErr : sync ? wrap(Union(v)) : Union(v);
  }
  return tErr;
}

// What a function without a written result gives back.
T Ctx::ReturnOf(DH fn, Env env) {
  T r;
  const DH b = ToBody(fn);
  if (!b || Stop() || Deep()) return tErr;
  if (Known(returns_, fn.key(), 0, r)) return Subst(r, env);
  int index = 0;
  if (!Enter(busyRet_, fn.key(), 0, index)) return tErr;
  const int before = low_;
  low_ = INT_MAX;
  const Decl x = D(b);
  const Unit& u = U(b);
  const Body& body = *files[b.f].body;
  const bool block = x.body.len && (*body.text)[x.body.pos] == '{', gen = x.flags & F_Generator;
  std::vector<T> v;
  for (uint32_t i = 0; i < x.returns.count && i < 200; i++) {
    T t = TypeOfExpr({b.f, u.lists[x.returns.first + i]});
    if (x.flags & F_Async && !gen) t = Awaited(t);
    v.push_back(t);
  }
  const DeclId id = b.id & ~kBody;
  auto has = [&](const std::vector<DeclId>& l) { return std::binary_search(l.begin(), l.end(), id); };
  if (gen) {
    r = v.empty() ? tNever : Widen(Union(std::move(v), true));
    r = GlobalRef(home, x.flags & F_Async ? "AsyncGenerator" : "Generator", {r, tVoid, tUnknown});
  } else {
    const bool ends = block && !has(body.Conditions().endless);
    if (v.empty()) {
      r = !ends && block && x.kind == DeclKind::Function && body.ExprOf(id) ? tNever : tVoid;
    } else {
      if (block && (ends || has(body.Conditions().bare))) {
        bool isVoid = true;
        for (T t : v) isVoid = isVoid && (t == tVoid || t == tUndefined);
        if (strictNull && !isVoid) v.push_back(tUndefined);
      }
      r = Union(std::move(v), true);
      if (Y(r).fresh) {
        const T c = Contextual({b.f, u.lists[x.returns.first]});
        r = !Bad(c) && WantsLiteral(c, r) ? Regular(r) : Widen(r);
      } else {
        r = Regular(r);
      }
    }
    if (x.flags & F_Async) r = Bad(r) ? tErr : GlobalRef(home, "Promise", {r});
  }
  Leave(busyRet_, fn.key(), 0, index);
  Keep(returns_, fn.key(), 0, r, before);
  return Subst(r, env);
}

}  // namespace lang::ts
