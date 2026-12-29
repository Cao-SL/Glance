// The resolver: assignability, inference, overloads, JSX (see check.h).
#include "check.h"
#include "keys.h"

namespace lang::ts {

namespace {
using Found1 = std::vector<std::pair<uint64_t, std::vector<T>>>;

std::vector<T>* Slot(Found1& f, uint64_t key) {
  for (auto& x : f)
    if (x.first == key) return &x.second;
  return nullptr;
}
Tri Min(Tri a, Tri b) { return std::min(a, b); }
Tri Max(Tri a, Tri b) { return std::max(a, b); }
}  // namespace

// ---------------------------------------------------------------- assignability
Tri Ctx::Assignable(T s, T t, int depth) {
  if (s == t || t == tAny || t == tUnknown || s == tNever) return Tri::Yes;
  if (Bad(s) || Bad(t)) return s == tAny ? Tri::Yes : Tri::Maybe;
  if (s == tAny) return t == tNever ? Tri::No : Tri::Yes;
  if (depth > 5 || Stop() || Deep()) return Tri::Maybe;
  uint32_t v;
  if (Known(assign_, s, t, v)) return (Tri)v;
  int index = 0;
  if (!Enter(busyAssign_, s, t, index)) return Tri::Yes;  // recursive types: assumed while it is being looked at
  const int before = low_;
  low_ = INT_MAX;
  const Tri r = Assignable0(s, t, depth);
  Leave(busyAssign_, s, t, index);
  if (r == Tri::Maybe && depth) low_ = std::min(low_, before);  // could be told with more depth
  else Keep(assign_, s, t, (uint32_t)r, before);
  return r;
}

Tri Ctx::Assignable0(T s0, T t0, int depth) {
  const bool part = std::exchange(part_, false);
  const T s = Eval(s0), t = Eval(t0);
  if (s == t) return Tri::Yes;
  if (Bad(s) || Bad(t)) return Tri::Maybe;
  if (t == tAny || t == tUnknown || s == tNever || s == tAny) return Tri::Yes;
  const Ty a = Y(s), b = Y(t);
  if (Regular(s) == Regular(t)) return Tri::Yes;
  if (a.k == K::Global || b.k == K::Global) return Tri::Maybe;
  if (a.k == K::Union) {
    Tri r = Tri::Yes;
    for (T x : a.args) {
      r = Min(r, Assignable(x, t, depth));
      if (r == Tri::No) return r;
    }
    return r;
  }
  if (s == tBoolean && b.k == K::Union) {
    const bool f = Assignable(tTrue, t, depth) == Tri::Yes && Assignable(tFalse, t, depth) == Tri::Yes;
    if (f) return Tri::Yes;
  }
  if (b.k == K::Union) {
    Tri r = Tri::No;
    for (T x : b.args) {
      r = Max(r, Assignable(s, x, depth));
      if (r == Tri::Yes) return r;
    }
    if (a.k == K::Param || a.k == K::This || a.k == K::Idx || a.k == K::KeyOf || a.k == K::Cond) r = Max(r, SourceParam(s, t, depth));
    return r;
  }
  if (b.k == K::Inter) {
    Tri r = Tri::Yes;
    bool weak = true, common = false;
    for (T x : b.args) {
      const K k = Y(Eval(x)).k;
      if (k != K::Obj && k != K::Ref && k != K::Map) {
        weak = false;
        r = Min(r, Assignable(s, x, depth));
        continue;
      }
      // names in common are asked of all the parts together
      std::vector<Prop> ps;
      Props(x, ps);
      bool own = !ps.empty();
      for (auto& p : ps) own = own && (p.optional || (p.sym && !p.hasType && (D(First(p.sym)).flags & F_Optional)));
      weak = weak && own;
      if (!own) {
        r = Min(r, Assignable(s, x, depth));
        continue;
      }
      for (auto& p : ps) {
        std::vector<Prop> q;
        common = common || GetProp(s, p.name, q) != Tri::No;
      }
      part_ = true;
      r = Min(r, Assignable0(s, x, depth));
      part_ = false;
    }
    return weak && !common ? Tri::No : r;
  }
  if (!strictNull && (a.k == K::Undefined || a.k == K::Null)) return Tri::Yes;
  if (a.k == K::Unknown) return Tri::No;
  switch (b.k) {
    case K::Never: return Tri::No;
    case K::Void: return a.k == K::Undefined ? Tri::Yes : Tri::No;
    case K::Undefined: case K::Null: return Tri::No;
    case K::String: return a.k == K::StrLit || a.k == K::Tpl || ((a.k == K::EnumLit || a.k == K::Enum) && EnumBase(s) == tString) ? Tri::Yes
                           : a.k == K::Param || a.k == K::KeyOf || a.k == K::Idx || a.k == K::Cond ? SourceParam(s, t, depth) : a.k == K::Inter ? SourceInter(s, t, depth) : Tri::No;
    case K::Number: return a.k == K::NumLit || ((a.k == K::EnumLit || a.k == K::Enum) && EnumBase(s) != tString) ? Tri::Yes
                           : a.k == K::Param || a.k == K::KeyOf || a.k == K::Idx || a.k == K::Cond ? SourceParam(s, t, depth) : a.k == K::Inter ? SourceInter(s, t, depth) : Tri::No;
    case K::Boolean: return a.k == K::BoolLit ? Tri::Yes : a.k == K::Param || a.k == K::Idx || a.k == K::Cond ? SourceParam(s, t, depth) : Tri::No;
    case K::BigInt: return a.k == K::BigLit ? Tri::Yes : a.k == K::Param ? SourceParam(s, t, depth) : Tri::No;
    case K::Symbol: return a.k == K::Param || a.k == K::KeyOf ? SourceParam(s, t, depth) : Tri::No;
    case K::StrLit: case K::NumLit: case K::BigLit: case K::BoolLit: case K::EnumLit:
      if (b.k == K::EnumLit && a.k == K::NumLit) return EnumBase(t) == tString ? Tri::No : Tri::Maybe;
      return a.k == K::Param || a.k == K::Idx || a.k == K::Cond || a.k == K::KeyOf ? SourceParam(s, t, depth) : a.k == K::Inter ? SourceInter(s, t, depth) : Tri::No;
    case K::Enum:
      if (a.k == K::EnumLit) return a.b == b.a ? Tri::Yes : Tri::No;
      return a.k == K::NumLit || a.k == K::Number ? (EnumBase(t) == tString ? Tri::No : Tri::Yes) : a.k == K::Param ? SourceParam(s, t, depth) : Tri::No;
    case K::Tpl: {
      if (a.k == K::StrLit) return MatchTemplate(strs[a.a], b, nullptr);
      if (strs[b.a] == "\2") return Tri::Maybe;
      return a.k == K::String ? Tri::No : Tri::Maybe;
    }
    case K::Param: case K::This: case K::Idx: case K::KeyOf: case K::Cond:
      if (b.k == K::This && a.k == K::Ref) return Tri::Maybe;
      if (b.k == K::KeyOf && (a.k == K::Param || a.k == K::KeyOf)) return Tri::Maybe;
      return b.k == K::Param ? Tri::No : Tri::Maybe;
    default: break;
  }
  if (a.k == K::Undefined || a.k == K::Null || a.k == K::Void) return Tri::No;
  if (a.k == K::Param || a.k == K::This || a.k == K::Idx || a.k == K::KeyOf || a.k == K::Cond) return SourceParam(s, t, depth);
  const bool prim = a.k == K::String || a.k == K::Number || a.k == K::Boolean || a.k == K::BigInt || a.k == K::Symbol || a.k == K::StrLit ||
                    a.k == K::NumLit || a.k == K::BigLit || a.k == K::BoolLit || a.k == K::Tpl || a.k == K::Enum || a.k == K::EnumLit;
  if (b.k == K::NonPrim) return prim ? Tri::No : Tri::Yes;
  if (IsObjectItself(t)) return Tri::Yes;
  if (b.k == K::Ref && !prim) {
    const DH td = syms[b.a].d.empty() ? DH() : First(b.a);
    const bool lib = td && IsLib(td);
    const string tn = td ? string(Name(td)) : string();
    if (lib && tn == "Function") {
      std::vector<Sig> sg;
      Sigs(s, false, sg);
      if (sg.empty()) Sigs(s, true, sg);
      return sg.empty() ? (a.k == K::Ref && Name(First(a.a)) == "Function" ? Tri::Yes : Tri::No) : Tri::Yes;
    }
    if (a.k == K::Ref && a.a == b.a) return ArgsAssignable(a.args, b.args, depth);
    if (a.k == K::Ref) {
      std::vector<T> todo{s};
      std::unordered_set<T> seen;
      bool maybe = false;
      while (!todo.empty() && seen.size() < 200) {
        const T x = todo.back();
        todo.pop_back();
        if (!seen.insert(x).second) continue;
        const Ty y = Y(Eval(x));
        if (y.k == K::Err) maybe = true;
        if (y.k == K::Inter) todo.insert(todo.end(), y.args.begin(), y.args.end());
        if (y.k != K::Ref) continue;
        if (y.a == b.a) return ArgsAssignable(y.args, b.args, depth);
        std::vector<T> bs;
        Bases(y.a, y.args, bs);
        todo.insert(todo.end(), bs.begin(), bs.end());
      }
      if (maybe) return Tri::Maybe;
    }
    if (lib && !b.args.empty() && (a.k == K::Arr || a.k == K::Tup) &&
        (tn == "Iterable" || tn == "ArrayLike" || tn == "ConcatArray" || tn == "RelativeIndexable" || tn == "ReadonlyArray"))
      return Assignable(ElementOf(s), b.args[0], depth + 1);
    if (lib && tn == "Iterable" && !b.args.empty()) {
      const T e = ElementOf(s);
      std::vector<Prop> p;
      if (Bad(e) && GetProp(s, "[Symbol.iterator]", p) == Tri::No) return Tri::No;
      return Bad(e) ? Tri::Maybe : Assignable(e, b.args[0], depth + 1);
    }
  }
  if (b.k == K::Arr) {
    if (a.k == K::Arr) return a.b && !b.b ? Tri::No : Assignable(a.a, b.a, depth + 1);
    if (a.k == K::Tup) return a.b && !b.b ? Tri::No : Assignable(IndexType(s, tNumber), b.a, depth + 1);
    if (a.k == K::Inter) return SourceInter(s, t, depth);
    if (a.k == K::Ref) {  // a class derived from Array
      std::vector<T> bs;
      Bases(a.a, a.args, bs);
      for (T x : bs)
        if (Assignable(x, t, depth + 1) == Tri::Yes) return Tri::Yes;
    }
    return Tri::No;
  }
  if (b.k == K::Tup) {
    if (a.k != K::Tup) return a.k == K::Inter ? SourceInter(s, t, depth) : Tri::No;
    if (a.b && !b.b) return Tri::No;
    size_t need = 0;
    bool rest = false;
    for (size_t i = 0; i < b.args.size(); i++)
      if (b.list2[i] & kRest) rest = true;
      else if (!(b.list2[i] & kOptional)) need++;
    if (a.args.size() < need || (a.args.size() > b.args.size() && !rest)) return Tri::No;
    Tri r = Tri::Yes;
    for (size_t i = 0; i < a.args.size(); i++) {
      const T x = IndexType(t, Lit(K::NumLit, std::to_string(i)));
      r = Min(r, Bad(x) ? Tri::Maybe : Assignable(a.args[i], x, depth + 1));
    }
    return r;
  }
  if (a.k == K::Inter) {
    const Tri r = SourceInter(s, t, depth);
    if (r != Tri::No) return r;
  }
  // functions
  Tri res = Tri::Yes;
  for (bool ctor : {false, true}) {
    std::vector<Sig> ts, ss;
    Sigs(t, ctor, ts);
    if (ts.empty()) continue;
    Sigs(s, ctor, ss);
    if (ss.empty()) return Tri::No;
    for (auto& x : ts) {
      Tri r = Tri::No;
      for (auto& y : ss) r = Max(r, SigAssignable(y, x, depth + 1));
      if (r == Tri::No) return r;
      res = Min(res, r);
    }
  }
  if (b.k == K::Fn || b.k == K::FnType) return res;
  if (b.k == K::Val) return res == Tri::Yes ? Tri::Maybe : res;
  // member by member
  std::vector<Prop> want;
  Props(t, want);
  if (want.empty() && b.k == K::Obj && Kids({b.a, b.b}).empty()) return Tri::Yes;
  bool weak = !want.empty(), common = false;
  int types = 0;
  for (auto& w : want) {
    if (Stop()) return Tri::Maybe;
    const bool opt = w.optional || (w.sym && !w.hasType && (D(First(w.sym)).flags & F_Optional));
    weak = weak && opt;
    if (w.sym && (D(First(w.sym)).flags & (F_Private | F_Protected))) {
      std::vector<Prop> p;
      GetProp(s, w.name, p);
      if (p.empty() || p[0].sym != w.sym) return Tri::No;
      continue;
    }
    std::vector<Prop> p;
    const Tri has = GetProp(s, w.name, p);
    if (has == Tri::No || (has == Tri::Yes && !p.empty() && p[0].sym && IsLib(First(p[0].sym)) && !IsObjectItself(s) && Name(Parent(First(p[0].sym))) == "Object" && !w.name.starts_with("to"))) {
      if (!opt) return Tri::No;
      continue;
    }
    if (has == Tri::Maybe) {
      res = Min(res, Tri::Maybe);
      continue;
    }
    common = true;
    if (++types > 60) {
      res = Min(res, Tri::Maybe);
      continue;
    }
    T vt = TypeOfProp(w), vs = PropType(s, w.name);
    if (opt && strictNull) vt = Union({vt, tUndefined});
    const Tri r = Assignable(Y(vs).fresh ? vs : vs, vt, depth + 1);
    if (r == Tri::No) return r;
    res = Min(res, r);
  }
  if (weak && !common && !part) {
    std::vector<Prop> have;
    if (prim) return Tri::No;
    Props(s, have);
    std::vector<Sig> sg;
    Sigs(s, false, sg);
    if (!have.empty() || !sg.empty()) return Tri::No;
  }
  if (const T i = IndexSig(t, false); !Bad(i)) {
    const T j = IndexSig(s, false);
    if (!Bad(j)) return Min(res, Assignable(j, i, depth + 1));
    if (a.k == K::Obj || a.k == K::Map || a.k == K::Rest) {
      std::vector<Prop> have;
      Props(s, have);
      if (a.k == K::Map && Refs(s)) return i == tAny ? res : Tri::No;
      for (auto& p : have) res = Min(res, Assignable(TypeOfProp(p), i, depth + 1));
      if (const T k = IndexSig(s, true); !Bad(k)) res = Min(res, Assignable(k, i, depth + 1));
      return res;
    }
    return i == tAny ? res : Tri::No;
  }
  if (const T i = IndexSig(t, true); !Bad(i)) {
    const T j = IndexSig(s, true);
    if (Bad(j)) return a.k == K::Obj && Kids({a.a, a.b}).empty() ? res : Tri::No;
    return Min(res, Assignable(j, i, depth + 1));
  }
  return res;
}

Tri Ctx::ArgsAssignable(const std::vector<T>& a, const std::vector<T>& b, int depth) {
  Tri r = Tri::Yes;
  for (size_t i = 0; i < a.size() && i < b.size(); i++) {
    Tri x = Assignable(a[i], b[i], depth + 1);
    if (x == Tri::No && Assignable(b[i], a[i], depth + 1) != Tri::No) x = Tri::Maybe;  // the parameter could be contravariant
    r = Min(r, x);
  }
  return r;
}

Tri Ctx::SourceParam(T s, T t, int depth) {
  const T c = Eval(Constraint(s));
  if (c == s) return Tri::Maybe;
  if (c == tUnknown) return Y(t).k == K::Obj && Kids({Y(t).a, Y(t).b}).empty() ? Tri::Maybe : Tri::No;
  return Assignable(c, t, depth + 1);
}

Tri Ctx::SourceInter(T s, T t, int depth) {
  Tri r = Tri::No;
  for (T x : std::vector<T>(Y(s).args)) {
    r = Max(r, Assignable(x, t, depth + 1));
    if (r == Tri::Yes) return r;
  }
  return r;
}

Tri Ctx::SigAssignable(const Sig& s, const Sig& t, int depth) {
  const auto a = Params(s), b = Params(t);
  size_t need = 0;
  for (auto& p : a) need += !p.optional && !p.rest;
  const bool open = !b.empty() && b.back().rest;
  if (need > b.size() - open && !open) return Tri::No;
  Tri r = Tri::Yes;
  const size_t n = std::min<size_t>(a.empty() ? 0 : a.back().rest ? std::max(a.size(), b.size()) : a.size(), 20);
  for (size_t i = 0; i < n; i++) {
    if (i < a.size() && a[i].d && !D(a[i].d).type) continue;  // it takes what is expected
    const T x = ParamAt(s, a, i), y = ParamAt(t, b, i);
    if (x == tAny || y == tAny) continue;
    if (Bad(x) || Bad(y)) {
      if (Bad(x) && i + 1 >= a.size() && a.back().rest && Y(Eval(ParType(s, a.back(), a.size() - 1))).k == K::Tup) continue;  // it takes no more
      if (i < b.size()) r = Min(r, Tri::Maybe);
      continue;
    }
    if (!SigTypeParams(s).empty() || !SigTypeParams(t).empty()) {
      r = Min(r, Tri::Maybe);
      continue;
    }
    const Tri q = Max(Assignable(y, x, depth + 1), Assignable(x, y, depth + 1));
    if (q == Tri::No) return q;
    r = Min(r, q);
  }
  const NH tr = RetNode(t), sr = RetNode(s);
  if (tr && N(tr).kind == TypeKind::Predicate && N(tr).span.pos == N(tr).nameSpan.pos) {
    if (!sr || N(sr).kind != TypeKind::Predicate) return !sr && s.d && D(s.d).kind == DeclKind::Function && !(D(s.d).flags & F_NoBody) && PredicateOf(s.d) != tErr ? r : Tri::No;
  }
  const T y = RetType(t);
  if (y == tVoid || y == tAny || y == tUnknown) return r;
  if (s.d && !D(s.d).type && !(D(s.d).flags & F_NoBody) && depth > 2) return Min(r, Tri::Maybe);
  const T x = RetType(s);
  if (x != y && (Refs(x) || Refs(y))) return Min(r, Tri::Maybe);
  return Min(r, Assignable(x, y, depth + 1));
}

NH Ctx::RetNode(const Sig& s) {
  if (s.cls || s.hasRet) return {};
  if (s.d) return D(s.d).type ? NH{s.d.f, D(s.d).type | (s.d.id & kBody)} : NH();
  return s.n ? Sub(s.n, N(s.n).a) : NH();
}

// `text` against a template type; with `out` what its holes stand for.
Tri Ctx::MatchTemplate(const string& text, const Ty& t, std::vector<string>* out) {
  const string& p = strs[t.a];
  if (p == "\2") return Tri::No;
  size_t at = 0, q = 0;
  size_t hole = 0;
  Tri r = Tri::Yes;
  while (q < p.size() && p[q] != '\1') q++;
  if (text.compare(0, q, p, 0, q)) return Tri::No;
  at = q;
  while (q < p.size()) {
    size_t e = p.find('\1', q + 1);
    if (e == p.npos) e = p.size();
    const string lit = p.substr(q + 1, e - q - 1);
    const bool last = e == p.size();
    size_t f;
    if (last) {
      if (text.size() < at + lit.size() || !text.ends_with(lit)) return Tri::No;
      f = text.size() - lit.size();
    } else {
      f = lit.empty() ? std::min(at + 1, text.size()) : text.find(lit, at);
      if (f == text.npos) return Tri::No;
    }
    const string got = text.substr(at, f - at);
    if (out) {
      out->push_back(got);
    } else if (hole < t.args.size()) {
      const T h = Eval(t.args[hole]);
      const K k = Y(h).k;
      if (k == K::Number) {
        if (got.empty() || got.find_first_not_of("0123456789.-+e") != got.npos) return Tri::No;
      } else if (k != K::String && k != K::Any) {
        r = Min(r, Assignable(Lit(K::StrLit, got), h, 3));
        if (r == Tri::No) return r;
      }
    }
    hole++;
    at = f + lit.size(), q = e;
  }
  return at == text.size() ? r : Tri::No;
}

// ---------------------------------------------------------------- inference
void Ctx::InferTo(T target, T source, Found1& out, int depth, bool ret) {
  if (depth > 8 || Bad(source) || Bad(target) || target <= tFalse || Stop() || Deep()) return;
  const Ty t = Y(target);
  if (t.k == K::Param) {
    if (auto* v = Slot(out, DH{t.a, t.b}.key())) {
      if (source != target && std::find(v->begin(), v->end(), source) == v->end()) v->push_back(source);
    }
    return;
  }
  if (t.k == K::Arr && Y(source).k == K::Ref && !Y(source).args.empty() && IsLib(First(Y(source).a)) && Name(First(Y(source).a)).find("Iterable") != std::string_view::npos)
    return InferTo(t.a, Y(source).args[0], out, depth + 1, ret);
  // Alias<A> to Alias<T>
  if (t.alias && !t.aliasArgs.empty() && Y(source).alias == t.alias && Y(source).aliasArgs.size() == t.aliasArgs.size()) {
    const std::vector<T> a = t.aliasArgs, b = Y(source).aliasArgs;
    for (size_t i = 0; i < a.size(); i++) InferTo(a[i], b[i], out, depth + 1, ret);
    return;
  }
  if (t.k == K::Lazy) {
    if (Y(source).k == K::Lazy && Y(source).a == t.a) {
      const std::vector<T> b = Y(source).args;
      for (size_t i = 0; i < t.args.size() && i < b.size(); i++) InferTo(t.args[i], b[i], out, depth + 1, ret);
      return;
    }
    if (depth < 5) InferTo(Res(target), source, out, depth + 2, ret);
    return;
  }
  const T sr = Res(source);
  const Ty s = Y(sr);
  if (t.k == K::Union) {
    std::vector<T> left = s.k == K::Union ? s.args : std::vector<T>{sr}, naked, other;
    for (T x : t.args) (Y(x).k == K::Param && Slot(out, DH{Y(x).a, Y(x).b}.key()) ? naked : other).push_back(x);
    if (sr == tBoolean && std::find(other.begin(), other.end(), tTrue) != other.end()) left = {tTrue, tFalse};
    // what both have says nothing
    left.erase(std::remove_if(left.begin(), left.end(), [&](T x) {
      for (T o : other)
        if (o == x || Regular(o) == Regular(x) || (o == tString && Y(x).k == K::StrLit) || (o == tNumber && Y(x).k == K::NumLit)) return true;
      return false;
    }), left.end());
    std::vector<T> rest;
    for (T x : left) {
      bool used = false;
      for (T o : other) {
        if (Y(o).k <= K::EnumLit) continue;
        const size_t before = Count(out);
        const Ty& p = Y(o);
        const Ty& q = Y(Res(x));
        const bool like = p.k == K::Arr ? q.k == K::Arr || q.k == K::Tup : p.k == K::Ref ? q.k == K::Ref || q.k == K::Obj || q.k == K::Arr
                          : p.k == K::FnType ? q.k == K::Fn || q.k == K::FnType || q.k == K::Val || q.k == K::Ref : true;
        if (!like) continue;
        InferTo(o, x, out, depth + 1, ret);
        used = used || Count(out) > before;
      }
      if (!used) rest.push_back(x);
    }
    if (naked.size() == 1 && !rest.empty()) InferTo(naked[0], Union(rest), out, depth + 1, ret);
    else if (naked.size() > 1)
      for (T n : naked)
        if (!rest.empty()) InferTo(n, Union(rest), out, depth + 1, ret);
    return;
  }
  if (t.k == K::Inter) {
    for (T x : t.args) InferTo(x, sr, out, depth + 1, ret);
    return;
  }
  if (s.k == K::Union) {
    for (T x : s.args) InferTo(target, x, out, depth + 1, ret);
    return;
  }
  if (sr == tAny) {  // every name in it is any
    std::function<void(T, int)> go = [&](T x, int d) {
      if (d > 6) return;
      const Ty y = Y(x);
      if (y.k == K::Param) {
        if (auto* v = Slot(out, DH{y.a, y.b}.key()); v && v->empty()) v->push_back(tAny);
      } else if (y.k == K::Arr) {
        go(y.a, d + 1);
      } else {
        for (T a : y.args) go(a, d + 1);
      }
    };
    return go(target, 0);
  }
  switch (t.k) {
    case K::Arr: {
      T e = tErr;
      if (s.k == K::Arr) e = s.a;
      else if (s.k == K::Tup) e = IndexType(sr, tNumber);
      else if (s.k == K::Ref) {
        std::vector<T> bs;
        Bases(s.a, s.args, bs);
        for (T b : bs) InferTo(target, b, out, depth + 1, ret);
      }
      InferTo(t.a, e, out, depth + 1, ret);
      return;
    }
    case K::Tup: {
      if (s.k == K::Tup) {
        size_t i = 0;
        for (; i < t.args.size() && !(t.list2[i] & (kRest | kSpread)); i++)
          if (i < s.args.size()) InferTo(t.args[i], s.args[i], out, depth + 1, ret);
        if (i < t.args.size()) {
          const size_t after = t.args.size() - i - 1, end = s.args.size() > after + i ? s.args.size() - after : i;
          if (t.list2[i] & kSpread) {
            Ty m;
            m.k = K::Tup;
            for (size_t j = i; j < end; j++) m.args.push_back(s.args[j]), m.list2.push_back(s.list2[j]);
            InferTo(t.args[i], New(std::move(m)), out, depth + 1, ret);
          } else {
            for (size_t j = i; j < end; j++) InferTo(t.args[i], s.args[j], out, depth + 1, ret);
          }
          for (size_t j = 0; j < after && end + j < s.args.size(); j++) InferTo(t.args[i + 1 + j], s.args[end + j], out, depth + 1, ret);
        }
      } else if (s.k == K::Arr) {
        for (size_t i = 0; i < t.args.size(); i++) InferTo(t.args[i], t.list2[i] & kSpread ? sr : s.a, out, depth + 1, ret);
      }
      return;
    }
    case K::KeyOf: return;
    case K::Tpl: {
      if (s.k != K::StrLit) return;
      std::vector<string> got;
      if (MatchTemplate(strs[s.a], t, &got) == Tri::No) return;
      for (size_t i = 0; i < got.size() && i < t.args.size(); i++) InferTo(t.args[i], Lit(K::StrLit, got[i]), out, depth + 1, ret);
      return;
    }
    case K::Cond: {
      const NH n{t.a, t.b};
      const List l = N(n).args;
      InferTo(TypeOfNode(Sub(n, U(n).lists[l.first + 2]), t.c), sr, out, depth + 1, ret);
      InferTo(TypeOfNode(Sub(n, U(n).lists[l.first + 3]), t.c), sr, out, depth + 1, ret);
      return;
    }
    case K::Map: {  // { [K in keyof T]: F<T[K]> }: T is what it is made from, when the values are T[K]
      const NH n{t.a, t.b};
      const NH keys = Sub(n, U(n).lists[N(n).args.first]);
      const NH val = Sub(n, U(n).lists[N(n).args.first + N(n).args.count - 1]);
      if (keys && N(keys).kind == TypeKind::KeyOf) {
        const T src = TypeOfNode(Sub(keys, N(keys).a), t.c);
        if (val && N(val).kind == TypeKind::Index) InferTo(src, sr, out, depth + 1, ret);
        return;
      }
      const T kt = TypeOfNode(keys, t.c);
      Ty ko;
      ko.k = K::KeyOf, ko.a = sr;
      InferTo(kt, Eval(New(ko)), out, depth + 1, ret);
      std::vector<Prop> ps;
      Props(sr, ps);
      std::vector<T> v;
      for (auto& p : ps) v.push_back(TypeOfProp(p));
      if (!v.empty()) InferTo(TypeOfNode(val, t.c), Union(std::move(v)), out, depth + 1, ret);
      return;
    }
    case K::Idx: return;
    case K::Ref: {
      if (s.k == K::Ref) {
        std::vector<T> todo{sr};
        std::unordered_set<T> seen;
        while (!todo.empty() && seen.size() < 100) {
          const T x = todo.back();
          todo.pop_back();
          if (!seen.insert(x).second) continue;
          const Ty y = Y(Eval(x));
          if (y.k != K::Ref) continue;
          if (y.a == t.a) {
            for (size_t i = 0; i < y.args.size() && i < t.args.size(); i++) InferTo(t.args[i], y.args[i], out, depth + 1, ret);
            return;
          }
          std::vector<T> bs;
          Bases(y.a, y.args, bs);
          todo.insert(todo.end(), bs.begin(), bs.end());
        }
      }
      if (t.args.empty() && !Refs(target)) return;
      if ((s.k == K::Arr || s.k == K::Tup || s.k == K::String || s.k == K::StrLit || s.k == K::Ref) && t.args.size() >= 1 && IsLib(First(t.a))) {
        const std::string_view n = Name(First(t.a));
        if (n == "Iterable" || n == "ArrayLike" || n == "ReadonlyArray" || n == "ConcatArray" || n == "AsyncIterable") {
          InferTo(t.args[0], ElementOf(sr, n == "AsyncIterable"), out, depth + 1, ret);
          return;
        }
      }
      break;
    }
    case K::Obj: case K::Fn: case K::FnType: case K::Val: break;
    default: return;
  }
  // by structure
  if (s.k <= K::EnumLit && s.k != K::StrLit && s.k != K::String) return;
  for (bool ctor : {false, true}) {
    std::vector<Sig> ts, ss;
    Sigs(target, ctor, ts);
    if (ts.empty()) continue;
    Sigs(sr, ctor, ss);
    if (ss.empty()) continue;
    for (size_t i = 0; i < ts.size(); i++) {
      const size_t from = ss.size() + i >= ts.size() ? ss.size() + i - ts.size() : 0;  // the last ones to the last ones
      const Sig& a = ts[i];
      Sig b = ss[std::min(from, ss.size() - 1)];
      const auto pa = Params(a), pb = Params(b);
      if (const auto own = SigTypeParams(b); !own.empty()) {  // a generic function: its names become what is expected of them
        Found1 f;
        for (DH d : own) f.push_back({d.key(), {}});
        for (size_t j = 0; j < pa.size() && j < pb.size(); j++) InferTo(ParamAt(b, pb, j), Subst(ParamAt(a, pa, j), EnvNow(out)), f, depth + 1);
        std::vector<std::pair<uint64_t, T>> add;
        for (size_t j = 0; j < own.size(); j++) add.push_back({f[j].first, f[j].second.empty() ? tUnknown : Union(f[j].second)});
        b.inferred = BindAll(b.inferred, add);
      }
      if (!pa.empty() && pa.back().rest) {  // (...args: A)
        const T r = ParType(a, pa.back(), pa.size() - 1);
        if (Y(r).k == K::Param) {
          Ty m;
          m.k = K::Tup;
          for (size_t j = pa.size() - 1; j < pb.size(); j++) {
            T x = ParType(b, pb[j], j);
            if (pb[j].rest) x = Y(Eval(x)).k == K::Arr ? Y(Eval(x)).a : tAny;
            m.args.push_back(x), m.list2.push_back(StrId(pb[j].name) | (pb[j].rest ? kRest : pb[j].optional ? kOptional : 0));
          }
          InferTo(r, New(std::move(m)), out, depth + 1, ret);
        }
      }
      for (size_t j = 0; j < pa.size() && j < pb.size(); j++) {
        if (pa[j].rest) break;
        if (pb[j].d && !D(pb[j].d).type && !(D(b.d).flags & F_NoBody)) continue;  // it has its type from the target
        InferTo(ParamAt(a, pa, j), ParamAt(b, pb, j), out, depth + 1, true);
      }
      const NH ra = RetNode(a), rb = RetNode(b);
      if (ra && N(ra).kind == TypeKind::Predicate && N(ra).a) {
        T p = tErr;
        if (rb && N(rb).kind == TypeKind::Predicate && N(rb).a) p = TypeOfNode(Sub(rb, N(rb).a), b.inferred ? BindAll(b.env, envs[b.inferred]) : b.env);
        else if (b.d && !D(b.d).type) p = PredicateOf(b.d);
        InferTo(TypeOfNode(Sub(ra, N(ra).a), a.env), p, out, depth + 1, ret);
        continue;
      }
      const T want = RetType(a);
      if (want > tFalse && (Refs(want) || Y(want).k == K::Param)) InferTo(want, RetType(b), out, depth + 1, ret);
    }
  }
  if (t.k != K::Ref && t.k != K::Obj) return;
  std::vector<Prop> want;
  Props(target, want);
  int left = 60;
  for (auto& w : want) {
    if (Stop() || --left < 0) return;
    const T wt = TypeOfProp(w);
    if (!Refs(wt)) continue;
    std::vector<Prop> have;
    if (GetProp(sr, w.name, have) != Tri::Yes) continue;
    T ht = PropType(sr, w.name);
    if (w.optional || (w.sym && (D(First(w.sym)).flags & F_Optional))) ht = strictNull ? Union({NonNull(ht)}) : ht;
    InferTo(wt, ht, out, depth + 1, ret);
  }
  if (const T i = IndexSig(target, false); !Bad(i) && Refs(i)) {
    T j = IndexSig(sr, false);
    if (Bad(j)) {
      std::vector<Prop> have;
      Props(sr, have);
      std::vector<T> v;
      if (const T k = IndexSig(sr, true); !Bad(k)) v.push_back(k);
      if (s.k == K::Obj || s.k == K::Map || s.k == K::Rest || s.k == K::Inter)
        for (auto& p : have) v.push_back(TypeOfProp(p));
      if (!v.empty()) j = Union(std::move(v));
    }
    InferTo(i, j, out, depth + 1, ret);
  } else if (const T k = IndexSig(target, true); !Bad(k) && Refs(k)) {
    InferTo(k, IndexSig(sr, true), out, depth + 1, ret);
  }
}

size_t Ctx::Count(const Found1& f) {
  size_t n = 0;
  for (auto& x : f) n += x.second.size();
  return n;
}

Env Ctx::EnvNow(const Found1& f) {
  std::vector<std::pair<uint64_t, T>> add;
  for (auto& x : f)
    if (!x.second.empty()) add.push_back({x.first, Union(x.second)});
  return BindAll(0, add);
}

// What is inferred for one type parameter from the types found for it.
T Ctx::Combine(const std::vector<T>& v, DH param, T ret, bool ofReturn) {
  if (v.empty()) return tErr;
  bool prim = false;
  if (D(param).bases.count) {
    const T c = Eval(TypeOfNode({param.f, U(param).lists[D(param).bases.first] | (param.id & kBody)}, 0));
    std::function<bool(T, int)> has = [&](T x, int d) -> bool {
      const Ty& y = Y(x);
      if (y.k == K::Union && d < 4) {
        for (T a : y.args)
          if (has(a, d + 1)) return true;
        return false;
      }
      return (y.k >= K::String && y.k <= K::Symbol) || (y.k >= K::StrLit && y.k <= K::EnumLit) || y.k == K::KeyOf || y.k == K::Tpl ||
             (y.k == K::Param && has(Eval(Constraint(x)), d + 1));
    };
    prim = has(c, 0);
  }
  // T at the top of what is returned: the literal stays
  bool top = false;
  std::function<void(T, int)> tops = [&](T x, int d) {
    const Ty& y = Y(x);
    if (y.k == K::Param && y.a == param.f && y.b == param.id) top = true;
    if (y.k == K::Union && d < 4)
      for (T a : y.args) tops(a, d + 1);
  };
  tops(ret, 0);
  std::vector<T> w;
  for (T x : v) {
    const T y = prim ? Regular(x) : top ? x : Widen(x);
    if (std::find(w.begin(), w.end(), y) == w.end()) w.push_back(y);
  }
  if (w.size() == 1) return w[0];
  if (ofReturn) return Union(w, true);
  // literals of one kind are taken together
  bool lits = true;
  for (T x : w) lits = lits && Y(x).k >= K::StrLit && Y(x).k <= K::EnumLit;
  if (lits) return Union(w);
  std::vector<T> solid;
  T nulls = tNever;
  for (T x : w) {
    const T n = NonNull(x);
    if (n != x) nulls = Union({nulls, x == tUndefined || x == tNull ? x : HasNull(x) ? Union({Y(x).k == K::Union && std::find(Y(x).args.begin(), Y(x).args.end(), tNull) != Y(x).args.end() ? tNull : tUndefined}) : tNever});
    if (n != tNever) solid.push_back(n);
  }
  if (solid.empty()) return Union(w);
  T best = solid[0];
  for (T c : solid) {
    bool all = true;
    for (T o : solid) all = all && Assignable(o, c) != Tri::No;
    if (all) {
      best = c;
      break;
    }
  }
  return nulls == tNever ? best : Union({best, nulls});
}

// ---------------------------------------------------------------- calls
// An argument whose own type depends on what is expected: a function with parameters without types, or holding one.
bool Ctx::ContextSensitive(EH e) {
  if (!e || Deep()) return false;
  const Expr& x = E(e);
  switch (x.kind) {
    case ExprKind::Lambda:
      for (DeclId k : files[e.f].body->Kids(x.decl)) {
        const Decl& d = U(e).decls[k];
        if (d.kind == DeclKind::Param && !d.type) return true;
      }
      return false;
    case ExprKind::Object: {
      if (U(e).decls[x.decl].kind != DeclKind::Object) return false;
      for (DeclId k : files[e.f].body->Kids(x.decl)) {
        const Decl& d = U(e).decls[k];
        if (d.kind == DeclKind::Property && d.init && ContextSensitive({e.f, d.init})) return true;
        if (d.kind == DeclKind::Method)
          for (DeclId p : files[e.f].body->Kids(k))
            if (U(e).decls[p].kind == DeclKind::Param && !U(e).decls[p].type) return true;
      }
      return false;
    }
    case ExprKind::Array: case ExprKind::Tuple:
      for (uint32_t i = 0; i < x.args.count; i++)
        if (ContextSensitive({e.f, U(e).lists[x.args.first + i]})) return true;
      return false;
    case ExprKind::Cond: return ContextSensitive({e.f, x.b}) || ContextSensitive({e.f, x.c});
    case ExprKind::Binary: return (x.op == Op::Logical || x.op == Op::Coalesce) && (ContextSensitive({e.f, x.a}) || ContextSensitive({e.f, x.b}));
    default: return false;
  }
}

bool Ctx::ReadArgs(EH call, std::vector<EH>& out) {
  const Expr& x = E(call);
  for (uint32_t i = 0; i < x.args.count; i++) out.push_back({call.f, U(call).lists[x.args.first + i]});
  // f`a${b}`: the first argument is the strings, the others what is in the holes
  if (x.kind == ExprKind::Call && out.size() == 1 && out[0] && x.a) {
    const Expr& a = E(out[0]);
    if ((a.kind == ExprKind::Template || (a.kind == ExprKind::Literal && a.lit == Lit::String)) && a.span.end() == x.span.end() && Text(call, {a.span.pos, 1}) == "`") {
      const List l = a.kind == ExprKind::Template ? a.args : List();
      out.clear();
      out.push_back({call.f, 0});
      for (uint32_t i = 0; i < l.count; i++) out.push_back({call.f, U(call).lists[l.first + i]});
      return true;
    }
  }
  return false;
}

Call Ctx::Resolve(EH call) {
  if (auto it = calls_.find(call.key()); it != calls_.end()) return low_ = std::min(low_, it->second.second), it->second.first;
  if (auto it = inCall_.find(call.key()); it != inCall_.end()) return low_ = std::min(low_, it->second.depth), Call();
  const Closed closed(open_);
  Call c;
  if (Stop() || Deep()) return c;
  const int before = low_, depth = ++depth_;
  low_ = INT_MAX;
  inCall_[call.key()] = {Sig(), depth, false};
  Resolve0(call, c);
  inCall_.erase(call.key());
  Forget(depth);
  depth_--;
  if (low_ >= depth) low_ = INT_MAX;  // what depended on this call is settled now
  if (!stopped) {
    calls_[call.key()] = {c, low_};
    if (low_ != INT_MAX) temp_.push_back({nullptr, {call.key(), 0}, low_});
  }
  low_ = std::min(low_, before);
  return c;
}

void Ctx::Try(EH call, const Sig& s) {
  auto& t = inCall_[call.key()];
  if (t.known && t.sig.d == s.d && t.sig.n.key() == s.n.key() && t.sig.env == s.env && t.sig.inferred == s.inferred && t.sig.cls == s.cls) return;
  const int depth = t.depth;
  Forget(depth);
  inCall_[call.key()] = {s, depth, true};
}

void Ctx::Resolve0(EH call, Call& out) {
  const Expr x = E(call);
  const bool tag = x.kind == ExprKind::Tag;
  bool ctor = x.kind == ExprKind::New;
  if (!x.a) return;
  const EH callee{call.f, x.a};
  T ct = tErr;
  if (E(callee).kind == ExprKind::Base) {
    ctor = true;
    ct = TypeOfExpr(callee);
  } else {
    ct = NonNull(TypeOfExpr(callee));
  }
  if (const T a = Apparent(ct); Y(a).k == K::Union) {  // one of several functions: what it is for each of them
    std::set<std::pair<uint64_t, uint64_t>> seen;
    std::vector<Sig> all;
    bool open = false;
    for (T m : std::vector<T>(Y(a).args)) {
      std::vector<Sig> sigs;
      Sigs(m, ctor, sigs);
      if (sigs.empty() || !seen.insert({sigs[0].d.key(), sigs[0].n.key()}).second) continue;
      if (seen.size() > 16) break;
      Call c;
      Resolve1(call, m, ctor, c);
      out.sigs.insert(out.sigs.end(), c.sigs.begin(), c.sigs.end());
      open = open || !c.open.empty();
      const auto& v = c.open.empty() ? c.sigs : c.open;
      all.insert(all.end(), v.begin(), v.end());
    }
    if (open) out.open = std::move(all);
    return;
  }
  Resolve1(call, ct, ctor, out);
}

// The order overloads are tried in, as in TypeScript: of merged declarations the later ones first, and before all
// others the ones with a literal as the type of a parameter.
void Ctx::Order(std::vector<Sig>& sigs) {
  if (sigs.size() < 2) return;
  std::vector<Sig> r;
  S last = 0;
  DH parent;
  bool begun = false;
  size_t index = 0, cut = 0;
  int special = -1;
  for (auto& s : sigs) {
    const S y = s.d ? SymOf(s.d) : 0;
    const DH p = s.d ? Parent(s.d) : DH();
    if (!begun || y == last) {
      if (begun && p == parent) index++;
      else parent = p, index = cut;
    } else {
      index = cut = r.size(), parent = p;
    }
    last = y, begun = true;
    bool lit = false;
    if (s.d)
      for (DeclId k : Kids(s.d)) {
        const DH h{s.d.f, k | (s.d.id & kBody)};
        if (D(h).kind == DeclKind::Param && D(h).type && N({h.f, D(h).type | (h.id & kBody)}).kind == TypeKind::Literal) lit = true;
      }
    size_t at = index;
    if (lit) at = (size_t)++special, cut++;
    r.insert(r.begin() + std::min(at, r.size()), s);
  }
  sigs = std::move(r);
}

void Ctx::Resolve1(EH call, T ct, bool ctor, Call& out) {
  const Expr x = E(call);
  const bool tag = x.kind == ExprKind::Tag;
  std::vector<Sig> sigs;
  Sigs(ct, ctor, sigs);
  if (tag && sigs.empty()) Sigs(ct, true, sigs), ctor = true;
  if (sigs.empty()) return;
  Order(sigs);
  std::vector<EH> args;
  if (!tag) ReadArgs(call, args);
  const size_t n = tag ? 1 : args.size();
  bool spread = false;
  size_t firstSpread = n;
  for (size_t i = 0; i < args.size(); i++)
    if (args[i] && E(args[i]).kind == ExprKind::Spread) spread = true, firstSpread = std::min(firstSpread, i);

  std::vector<T> targs;
  for (uint32_t i = 0; i < x.targs.count; i++) targs.push_back(TypeOfNode({call.f, U(call).lists[x.targs.first + i] | kBody}, 0));

  auto argType = [&](size_t i) -> T {
    if (tag) {
      Ty a;
      a.k = K::Attrs, a.a = call.f, a.b = call.id;
      return New(std::move(a));
    }
    if (!args[i]) return GlobalRef(home, "TemplateStringsArray");
    if (E(args[i]).kind == ExprKind::Spread) return tErr;
    return TypeOfExpr(args[i]);
  };
  // the ones that take that many arguments (and type arguments)
  std::vector<Sig> fit;
  for (auto& s : sigs) {
    const auto ps = Params(s);
    size_t need = 0;
    for (auto& p : ps)
      if (!p.optional && !p.rest) need++;
    // a last parameter of type void can be left out
    const bool open = !ps.empty() && ps.back().rest;
    const bool js = s.d && files[s.d.f].stub->js;
    if (!spread && n < need) {
      bool ok = true;
      for (size_t i = n; i < ps.size() && ok; i++)
        if (!ps[i].optional && !ps[i].rest) {
          const T t = ParType(s, ps[i], i);
          ok = t == tVoid || (Y(t).k == K::Union && std::find(Y(t).args.begin(), Y(t).args.end(), tVoid) != Y(t).args.end());
        }
      if (!ok) continue;
    }
    if (firstSpread >= n && n > ps.size() && !open && !js) continue;
    if (spread && firstSpread > ps.size() && !open && !js) continue;
    if (!targs.empty()) {
      size_t min = 0;
      const auto tp = SigTypeParams(s);
      for (DH d : tp) min += !D(d).type;
      if (targs.size() > tp.size() || targs.size() < min) continue;
    }
    fit.push_back(s);
  }
  if (fit.empty()) {  // the call is wrong, or not all there yet: all of them are candidates
    fit = sigs;
    for (auto& s : sigs)
      if (const auto ps = Params(s); n <= ps.size() || (!ps.empty() && ps.back().rest)) out.open.push_back(s);
    if (out.open.empty()) out.open = sigs;
  }

  // `sensitive`: with the functions among the arguments, whose parameters get their types from here
  auto infer = [&](Sig& s, bool sensitive) {
    const auto tp = SigTypeParams(s);
    if (tp.empty()) return;
    std::vector<std::pair<uint64_t, T>> add;
    if (!targs.empty()) {
      Env e = 0;
      for (size_t i = 0; i < tp.size(); i++) {
        T t = tUnknown;
        if (i < targs.size()) t = targs[i];
        else if (D(tp[i]).type) t = TypeOfNode({tp[i].f, D(tp[i]).type | (tp[i].id & kBody)}, BindAll(s.env, envs[e]));
        e = Bind(e, tp[i], t);
      }
      s.inferred = e;
      return;
    }
    s.inferred = 0;
    const auto ps = Params(s);
    Found1 f, r;
    for (DH d : tp) f.push_back({d.key(), {}}), r.push_back({d.key(), {}});
    Sig open = s;
    const T ret = RetTypeOpen(open);
    Try(call, s);
    bool asked = Bad(ret) || tag || !Refs(ret);
    const bool js = files[call.f].stub->js;
    auto settle = [&](bool last) {
      std::vector<std::pair<uint64_t, T>> v;
      std::vector<size_t> bound;
      Env e = 0;
      for (size_t i = 0; i < tp.size(); i++) {
        T t = Combine(f[i].second, tp[i], ret, fromReturn_.count(tp[i].key()) != 0);
        const bool found = !Bad(t);
        if (!found && !asked) {  // what is expected of the result
          asked = true;
          const T want = Contextual(call);
          if (!Bad(want) && want != tAny && want != tUnknown) InferTo(ret, want, r, 0);
        }
        if (!found && !r[i].second.empty()) t = Regular(Union(r[i].second));
        if (Bad(t) && last) {
          if (D(tp[i]).type) t = TypeOfNode({tp[i].f, D(tp[i]).type | (tp[i].id & kBody)}, BindAll(s.env, envs[e]));
          else if (D(tp[i]).bases.count) t = TypeOfNode({tp[i].f, U(tp[i]).lists[D(tp[i]).bases.first] | (tp[i].id & kBody)}, BindAll(s.env, envs[e]));
          else t = js ? tAny : tUnknown;
        } else if (found && last && D(tp[i]).bases.count) {
          bound.push_back(i);
        }
        if (!Bad(t)) v.push_back({tp[i].key(), t}), e = BindAll(0, v);
      }
      for (size_t i : bound) {
        const T c = TypeOfNode({tp[i].f, U(tp[i]).lists[D(tp[i]).bases.first] | (tp[i].id & kBody)}, BindAll(s.env, envs[e]));
        for (auto& [k, t] : v)
          if (k == tp[i].key() && Assignable(t, c) == Tri::No) t = Assignable(Widen(t), c) == Tri::No ? c : Widen(t);
        e = BindAll(0, v);
      }
      return e;
    };
    for (int pass = 0; pass < (sensitive ? 2 : 1); pass++)
      for (size_t i = 0; i < n && !Stop(); i++) {
        if (!tag && i >= firstSpread) break;
        const bool cs = tag ? false : ContextSensitive(args[i]);
        if (cs != (pass == 1)) continue;
        const T p = ParamAt(open, ps, i);
        if (Bad(p) || !(Y(p).k == K::Param || Refs(p) || Mentions(p, tp))) continue;
        if (pass == 1 || (!tag && args[i])) {
          Sig now = s;
          now.inferred = settle(false);
          Try(call, now);
        }
        if (tag) {
          Sig now = s;
          now.inferred = settle(false);
          Try(call, now);
        }
        const size_t before = Count(f);
        InferTo(p, argType(i), f, 0);
        if (pass == 1 && Count(f) > before) {
          for (size_t k = 0; k < tp.size(); k++)
            if (!f[k].second.empty()) fromReturn_.insert(tp[k].key());
        }
      }
    // f(...xs): the elements for the rest parameter
    if (firstSpread < n && !ps.empty() && ps.back().rest && firstSpread == ps.size() - 1) {
      const T st = TypeOfExpr({call.f, E(args[firstSpread]).a});
      InferTo(ParType(open, ps.back(), ps.size() - 1), n == firstSpread + 1 ? st : ArrayOf(ElementOf(st)), f, 0);
    }
    s.inferred = settle(true);
    for (DH d : tp) fromReturn_.erase(d.key());
  };

  if (fit.size() > 1) {
    std::vector<Sig> ok;
    Tri best = Tri::No;
    // TypeScript asks first for an overload whose parameters are no narrower than the arguments: for `any` that is any or unknown
    bool any = false;
    for (size_t i = 0; i < n && !tag && i < firstSpread; i++) any = any || (args[i] && !ContextSensitive(args[i]) && argType(i) == tAny);
    const std::vector<Sig> two = any ? std::vector<Sig>(fit) : std::vector<Sig>();
    if (any) fit.insert(fit.begin(), two.begin(), two.end());
    size_t at = 0;
    for (auto& s0 : fit) {
      const bool narrow = at++ < two.size();
      Sig s = s0;
      infer(s, false);
      const auto ps = Params(s);
      Tri r = Tri::Yes;
      for (size_t i = 0; i < n && r != Tri::No; i++) {
        if (!tag && i >= firstSpread) {
          r = Min(r, Tri::Maybe);
          break;
        }
        const T p = ParamAt(s, ps, i);
        if (Bad(p)) {
          if (i < ps.size() && !(s.d && files[s.d.f].stub->js)) r = Min(r, Tri::Maybe);
          continue;
        }
        Try(call, s);
        if (!tag && args[i] && ContextSensitive(args[i])) {
          r = Min(r, LambdaFits(args[i], p));
          continue;
        }
        T a = argType(i);
        T pt = p;
        if (i < ps.size() && ps[i].optional && strictNull) pt = Union({p, tUndefined});
        r = Min(r, narrow && a == tAny && Eval(pt) != tAny && Eval(pt) != tUnknown ? Tri::No : Assignable(a, pt));
      }
      if (narrow && r != Tri::Yes) continue;
      if (r == Tri::No) continue;
      ok.push_back(s0);
      best = std::max(best, r);
      if (r == Tri::Yes) break;
    }
    if (!ok.empty()) fit = ok;
  }
  for (size_t i = 0; i < fit.size(); i++) {
    if (i == 0) infer(fit[i], true);
    else infer(fit[i], false);
  }
  out.sigs = std::move(fit);
}

// A function without written parameter types against what is expected: only its form can be compared.
Tri Ctx::LambdaFits(EH e, T want) {
  const Expr x = E(e);
  if (x.kind == ExprKind::Object) return Y(NonNull(want)).k <= K::EnumLit && NonNull(want) != tAny && NonNull(want) != tUnknown && want != tObject ? Tri::No : Tri::Maybe;
  if (x.kind != ExprKind::Lambda) return Tri::Maybe;
  const T w = NonNull(want);
  if (w == tAny || w == tUnknown || w == tObject) return Tri::Yes;
  std::vector<Sig> sg;
  Sigs(w, false, sg);
  if (sg.empty()) {
    if (Y(w).k == K::Param || Y(w).k == K::Err) return Tri::Maybe;
    if (IsLibNamed(w, "Function") || IsObjectItself(w)) return Tri::Yes;
    std::vector<Prop> ps;  // {} takes everything
    if (Y(w).k == K::Obj || Y(w).k == K::Ref) Props(w, ps);
    return (Y(w).k == K::Obj || Y(w).k == K::Ref) && ps.empty() ? Tri::Yes : Tri::No;
  }
  size_t need = 0;
  for (DeclId k : files[e.f].body->Kids(x.decl)) {
    const Decl& d = U(e).decls[k];
    if (d.kind == DeclKind::Param && !(d.flags & (F_Optional | F_Rest)) && !(d.flags & F_Implicit)) need++;
  }
  Tri r = Tri::No;
  for (auto& s : sg) {
    const auto ps = Params(s);
    if (need > ps.size() && !(!ps.empty() && ps.back().rest)) continue;
    const NH ret = RetNode(s);
    if (ret && N(ret).kind == TypeKind::Predicate && N(ret).span.pos == N(ret).nameSpan.pos) {
      const DH fn = FromBody(e.f, x.decl);
      if (D(fn).type) {
        if (N({fn.f, D(fn).type | (fn.id & kBody)}).kind != TypeKind::Predicate) continue;
      } else if (const T p = PredicateOf(fn); Bad(p)) {
        continue;
      }
    }
    r = Tri::Yes;
  }
  return r;
}

bool Ctx::IsLibNamed(T t, const char* name) {
  const Ty& y = Y(t);
  return y.k == K::Ref && !syms[y.a].d.empty() && IsLib(First(y.a)) && Name(First(y.a)) == name;
}

// Does the type have one of these names in it (through what an Env holds, too)?
bool Ctx::Mentions(T t, const std::vector<DH>& names) {
  const Ty& y = Y(t);
  if (y.k == K::Obj || y.k == K::FnType || y.k == K::Cond || y.k == K::Map) return true;
  (void)names;
  return false;
}

T Ctx::RetTypeOpen(const Sig& s) {
  if (s.d && !s.cls && !s.hasRet && !D(s.d).type) return tErr;  // worked out from its body: nothing generic to match
  return RetType(s);
}

T Ctx::CallType(EH call) {
  const Expr& x = E(call);
  if (x.kind == ExprKind::Call && x.a) {
    const Expr& c = E({call.f, x.a});
    if (c.kind == ExprKind::Name && (U(call).atoms[c.name] == "require" || U(call).atoms[c.name] == "import") && x.args.count) {
      string spec;
      bool dyn = false;
      if (RequireArg(call, spec, dyn)) {
        const S m = Module(call.f, spec, !dyn);
        if (!m) return dyn ? GlobalRef(home, "Promise", {tAny}) : tAny;
        const T t = TypeOfSym(dyn ? m : Whole(m));
        return dyn ? GlobalRef(home, "Promise", {t}) : t;
      }
    }
    if (c.kind == ExprKind::Base) return tVoid;
  }
  const T ct = x.a ? TypeOfExpr({call.f, x.a}) : tErr;
  if (ct == tAny) return tAny;
  const Call c = Resolve(call);
  if (c.sigs.empty()) return IsLibNamed(ct, "Function") ? tAny : tErr;
  T r = RetType(c.sigs[0]);
  if (c.sigs.size() > 1) {
    const T u = NonNull(ct);
    if (Y(u).k == K::Union) {  // one of several functions is called
      std::vector<T> v;
      for (auto& s : c.sigs) v.push_back(RetType(s));
      return Union(std::move(v));
    }
    for (size_t i = 1; i < c.sigs.size(); i++)
      if (RetType(c.sigs[i]) != r) return tErr;
  }
  return r;
}

bool Ctx::RequireArg(EH call, string& spec, bool& dynamic) {
  const Expr& x = E(call);
  if (x.kind != ExprKind::Call || !x.a || !x.args.count) return false;
  const Expr& c = E({call.f, x.a});
  if (c.kind != ExprKind::Name) return false;
  const std::string_view n = U(call).atoms[c.name];
  dynamic = n == "import";
  if (n != "require" && !dynamic) return false;
  if (!dynamic && (!files[call.f].stub->js || Lookup(call.f, true, "require", c.span.pos, mValue).imp)) return false;
  const ExprId a = U(call).lists[x.args.first];
  if (!a) return false;
  const Expr& l = E({call.f, a});
  if (l.kind != ExprKind::Literal || l.lit != Lit::String || l.span.len < 2) return false;
  spec = Text(call, {l.span.pos + 1, l.span.len - 2});
  return true;
}

// ---------------------------------------------------------------- JSX
S Ctx::JsxNamespace(uint32_t f) {
  auto [it, fresh] = jsx_.try_emplace(f, 0);
  if (!fresh) return it->second;
  S r = 0;
  const string src = Opt(f).jsxSource;
  if (!src.empty())
    for (const char* e : {"/jsx-runtime", ""})
      if (!r)
        if (const S m = Module(f, src + e, false)) r = InNamespace(Whole(m), "JSX", mNamespace);
  if (!r)
    if (const S react = FileOwn(f, "React")) r = InNamespace(react, "JSX", mNamespace);
  if (!r) r = Global(f, "JSX", mNamespace);
  if (!r)
    for (const char* e : {"react/jsx-runtime", "react", "preact"})
      if (!r)
        if (const S m = Module(f, e, false)) r = InNamespace(Whole(m), "JSX", mNamespace);
  return jsx_[f] = r;
}

S Ctx::FileOwn(uint32_t f, std::string_view name) {
  Found x;
  FileScope(f, false, name, mNamespace, x, kNone);
  return x.sym;
}

S Ctx::JsxIntrinsic(uint32_t f, std::string_view name) {
  const S ns = JsxNamespace(f);
  const S all = ns ? InNamespace(ns, "IntrinsicElements", mType) : 0;
  if (!all) return 0;
  std::vector<Prop> p;
  return GetProp(Ref(all, {}), name, p) == Tri::Yes && !p.empty() && !p[0].hasType ? p[0].sym : 0;
}

T Ctx::JsxElement(uint32_t f) {
  const S ns = JsxNamespace(f);
  const S e = ns ? InNamespace(ns, "Element", mType) : 0;
  return e ? Ref(e, {}) : tErr;
}

T Ctx::JsxProps(EH tag) {
  const Expr x = E(tag);
  if (!x.a) return tErr;
  const EH a{tag.f, x.a};
  const Expr n = E(a);
  if (n.kind == ExprKind::Name && n.name) {
    const string name(U(tag).atoms[n.name]);
    if ((name[0] >= 'a' && name[0] <= 'z') || name.find('-') != name.npos) {
      const S s = JsxIntrinsic(tag.f, name);
      if (s) return TypeOfSym(s);
      const S ns = JsxNamespace(tag.f);
      const S all = ns ? InNamespace(ns, "IntrinsicElements", mType) : 0;
      return all ? IndexSig(Ref(all, {}), false) : tErr;
    }
  }
  Sig s;
  if (auto it = inCall_.find(tag.key()); it != inCall_.end()) {
    low_ = std::min(low_, it->second.depth);
    if (!it->second.known) return tErr;
    s = it->second.sig;
  } else {
    const Call c = Resolve(tag);
    if (c.sigs.empty()) return tErr;
    s = c.sigs[0];
  }
  const auto ps = Params(s);
  if (s.cls || (s.d && D(s.d).kind == DeclKind::Constructor)) {  // a component class: the type of its "props"
    const T t = PropType(RetType(s), "props");
    if (!Bad(t)) return t;
  }
  return ps.empty() ? tErr : ParamAt(s, ps, 0);
}

}  // namespace lang::ts
