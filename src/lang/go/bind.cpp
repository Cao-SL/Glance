// What an expression is, and its type.
#pragma optimize("s", on)
#include "binder.h"

namespace lang::go {

namespace {
bool Untyped(const Ty* t) { return t->k == TK::Basic && t->b >= B_UBool; }
}  // namespace

const Ty* Binder::TypeOf(const View* v, ExprId e) {
  const Val r = Bind(v, e);
  return r.k == VK::Value && r.t ? r.t : unknown_;
}

const Ty* Binder::AsType(const View* v, ExprId e) {
  const Val r = Bind(v, e);
  return r.k == VK::Type && r.t ? r.t : unknown_;
}

Val Binder::Bind(const View* v, ExprId e) {
  if (!e || depth_ > kMaxDepth || Stop()) return {};
  const uint64_t key = (uint64_t)v->src->id << 32 | e;
  auto [it, fresh] = memo_.try_emplace(key);
  if (!fresh) return it->second.val;  // (nothing, while it is worked out)
  Level level(depth_);
  Val r = Compute(v, e);
  Memo& m = memo_[key];
  m.busy = false;
  return m.val = std::move(r);
}

Val Binder::InType(const Ty* t, sv name, Src* from) {
  Sel s;
  if (!Lookup(t, name, from, s)) return {};
  Val r = Value(SelType(s));
  r.sym = s.sym;
  return r;
}

Val Binder::Compute(const View* v, ExprId e) {
  const Unit& u = *v->u;
  const Expr& x = u.exprs[e];
  switch (x.kind) {
    case ExprKind::Name:
      if (u.Str(x.name) == "_") return {};
      if (x.decl != kNone) return ValOf({v, x.decl});
      return NameAt(v, u.Str(x.name), 0, x.nameSpan.pos);
    case ExprKind::Label: {
      Val r;
      if (const Sym s = x.decl != kNone ? Sym{v, x.decl} : LocalAt(v, x.name, x.nameSpan.pos, true)) r.k = VK::Value, r.sym = s, r.t = unknown_;
      return r;
    }
    case ExprKind::NamedArg: {  // a field, or the name of a key
      if (const ExprId lit = v->src->literal.empty() ? (LiteralType(v, e), v->src->literal[e]) : v->src->literal[e]) {
        const Ty* t = TypeOf(v, lit);
        if (t->k == TK::Pointer) t = t->e;
        t = Core(t);
        if (t->k == TK::Unknown) return {};
        if (t->k == TK::Struct) {  // (since 1.27 also one of an embedded struct)
          Val r = InType(t, u.Str(x.name), v->src);
          return r.sym && r.sym.D().kind == DeclKind::Field ? r : Val{};
        }
      }
      if (x.decl != kNone) return ValOf({v, x.decl});
      return NameAt(v, u.Str(x.name), 0, x.nameSpan.pos);
    }
    case ExprKind::Member: return BindMember(v, e);
    case ExprKind::Call: return BindCall(v, e);
    case ExprKind::Index: return BindIndex(v, e);
    case ExprKind::Binary: return BindBinary(v, e);
    case ExprKind::Literal: {
      Val r = Value(BasicTy(x.lit == Lit::String ? B_UString : x.lit == Lit::Char ? B_URune : x.op == Op::Arith ? B_UFloat : x.op == Op::Other ? B_UComplex : B_UInt));
      r.constant = true;
      return r;
    }
    case ExprKind::Lambda: return x.decl == kNone ? Val{} : Value(Signature({v, x.decl}, nullptr));
    case ExprKind::Cast: return x.type ? Value(Eval(v, x.type, nullptr)) : Value(TypeOf(v, x.a));
    case ExprKind::Typeof: {
      Val r;
      r.k = VK::Type, r.t = Eval(v, x.type, nullptr);
      return r;
    }
    case ExprKind::New: return Value(LiteralType(v, e));
    case ExprKind::Unary: {
      const sv op = u.Str(x.name);
      Val a = Bind(v, x.a);
      if (a.k == VK::Type && op == "*") {
        Val r;
        r.k = VK::Type, r.t = PointerTo(a.t ? a.t : unknown_);
        return r;
      }
      if (a.k != VK::Value) return {};
      if (op == "&") return Value(PointerTo(a.t));
      if (op == "*") {
        const Ty* p = Core(a.t);
        return Value(p->k == TK::Pointer ? p->e : unknown_);
      }
      if (op == "<-") {
        const Ty* c = Core(a.t);
        return Value(c->k == TK::Chan ? c->e : unknown_);
      }
      Val r = Value(a.t);
      r.constant = a.constant;
      return r;
    }
    case ExprKind::Element:
    case ExprKind::Key: {
      const bool key = x.kind == ExprKind::Key;
      const Ty* whole = TypeOf(v, x.a);
      const Ty* t = Core(whole);
      if (t->k == TK::Pointer && Under(t->e)->k == TK::Array) t = Under(t->e);
      switch (t->k) {
        case TK::Array:
        case TK::Slice: return Value(key ? BasicTy(B_Int) : t->e);
        case TK::Map: return Value(key ? t->key : t->e);
        case TK::Chan: return Value(t->e);
        case TK::Basic:
          if (t->b == B_String || t->b == B_UString) return Value(key ? BasicTy(B_Int) : rune_);
          return Value(key ? whole : unknown_);  // for i := range n
        case TK::Func: {
          const Ty* y = t->args.size() == 1 ? Core(t->args[0]) : unknown_;
          const size_t i = key ? 0 : 1;
          return Value(y->k == TK::Func && y->args.size() > i ? y->args[i] : unknown_);
        }
        default: return Value(unknown_);
      }
    }
    case ExprKind::Assign: return Value(TypeOf(v, x.a));
    case ExprKind::Spread: return Value(TypeOf(v, x.a));
    case ExprKind::Tuple: {
      Ty t;
      t.k = TK::Tuple;
      for (uint32_t i = 0; i < x.args.count; i++) t.args.push_back(TypeOf(v, u.lists[x.args.first + i]));
      return Value(Make(std::move(t)));
    }
    default: return {};
  }
}

const Ty* Binder::LiteralType(const View* v, ExprId e) {
  Src* s = v->src;
  const Unit& u = *v->u;
  if (s->literal.empty()) {
    s->literal.assign(u.exprs.size(), 0);
    auto element = [&](ExprId x, ExprId in) {
      if (u.exprs[x].kind == ExprKind::New && !u.exprs[x].type) s->literal[x] = in;
    };
    for (ExprId n = 1; n < u.exprs.size(); n++) {
      const Expr& x = u.exprs[n];
      if (x.kind != ExprKind::New) continue;
      for (uint32_t i = 0; i < x.args.count; i++) {
        const ExprId a = u.lists[x.args.first + i];
        const Expr& y = u.exprs[a];
        if (y.kind == ExprKind::NamedArg) s->literal[a] = n, element(y.a, a);
        else if (y.kind == ExprKind::Assign && y.op == Op::Other) s->literal[a] = n, element(y.a, a), element(y.b, a);
        else element(a, n);
      }
    }
  }
  const Expr& x = u.exprs[e];
  if (x.kind != ExprKind::New) return unknown_;
  if (x.type) {
    const Type& t = u.types[x.type];
    const Ty* r = Eval(v, x.type, nullptr);
    if (r->k == TK::Array && r->len < 0 && t.b && u.Str(u.types[t.b].name) == "...") {  // as many as there are
      int64_t next = 0, len = 0;
      for (uint32_t i = 0; i < x.args.count && len >= 0; i++) {
        const Expr& y = u.exprs[u.lists[x.args.first + i]];
        const Val key = y.kind == ExprKind::NamedArg ? NameAt(v, u.Str(y.name), 0, y.nameSpan.pos) : Val{};
        if (y.kind == ExprKind::NamedArg ? !(y.decl != kNone ? ConstOf(Canon({v, y.decl}), next) : key.sym && ConstOf(key.sym, next))
                                         : y.kind == ExprKind::Assign && y.op == Op::Other && !ConstInt(v, y.a, next, 0))
          len = -1;
        else len = std::max(len, ++next);
      }
      if (len >= 0) {
        Ty n = *r;
        n.len = len;
        r = Make(std::move(n));
      }
    }
    return r;
  }
  // { ... } inside another one
  const ExprId up = s->literal[e];
  if (!up) return unknown_;
  const Expr& p = u.exprs[up];
  const ExprId in = p.kind == ExprKind::New ? up : s->literal[up];
  const Ty* t = in ? TypeOf(v, in) : unknown_;
  if (t->k == TK::Pointer) t = t->e;
  t = Core(t);
  switch (t->k) {
    case TK::Array:
    case TK::Slice: return t->e;
    case TK::Map: return p.kind == ExprKind::Assign && p.a == e ? t->key : t->e;
    case TK::Struct: {
      if (p.kind == ExprKind::NamedArg) return TypeOf(v, up);
      return unknown_;  // (not allowed there)
    }
    default: return unknown_;
  }
}

Val Binder::BindMember(const View* v, ExprId e) {
  const Unit& u = *v->u;
  const Expr& x = u.exprs[e];
  const sv name = u.Str(x.name);
  if (x.nameSpan.empty()) {  // one of several values
    const Expr& a = u.exprs[x.a];
    const bool second = name == "1";
    const bool ok = (a.kind == ExprKind::Index && a.op != Op::Range) || a.kind == ExprKind::Cast || (a.kind == ExprKind::Unary && u.Str(a.name) == "<-");
    const Ty* t = TypeOf(v, x.a);
    if (a.kind == ExprKind::Call)  // r, err := C.f()
      if (const Val f = Bind(v, a.a); f.k == VK::Value && f.sym && f.sym.v->src->c) return Value(second ? ValOf(universeAt_["error"]).t : t->k == TK::Tuple ? CName(v, "void").t : t);
    if (t->k == TK::Tuple) {
      const size_t i = (size_t)atoi(string(name).c_str());
      return Value(i < t->args.size() ? t->args[i] : unknown_);
    }
    if (ok) return Value(second ? BasicTy(B_UBool) : t);
    return Value(second ? unknown_ : t);
  }
  const Val a = Bind(v, x.a);
  if (a.k == VK::Package) {
    const sv module = u.Str(u.imports[a.import].module);
    if (module == "C") return CName(v, name);
    std::vector<Sym> found;
    if (Pkg* p = Imported(v, a.import)) InPackage(*p, name, nullptr, found);
    if (module == "unsafe") {
      Val r;
      if (!found.empty()) r.sym = found[0];
      if (name == "Pointer") r.k = VK::Type, r.t = BasicTy(B_Pointer);
      else r.k = VK::Builtin;
      return r;
    }
    return Many(std::move(found));
  }
  if (!a.t) return {};
  if (a.k == VK::Type) {  // T.Method: a function with the receiver as its first parameter
    Sel s;
    if (!Lookup(a.t, name, v->src, s)) return {};
    Val r = Value(SelType(s));
    r.sym = s.sym;
    if (s.method && r.t->k == TK::Func) {
      Ty f = *r.t;
      f.args.insert(f.args.begin(), a.t);
      r.t = Make(std::move(f));
    }
    return r;
  }
  return a.k == VK::Value ? InType(a.t, name, v->src) : Val{};
}

Val Binder::BindIndex(const View* v, ExprId e) {
  const Unit& u = *v->u;
  const Expr& x = u.exprs[e];
  const Val a = Bind(v, x.a);
  if (a.k == VK::Type) {
    Val r = a;
    if (!a.sym) return {};
    std::vector<const Ty*> args;
    for (uint32_t i = 0; i < x.args.count; i++) args.push_back(AsType(v, u.lists[x.args.first + i]));
    r.t = Instantiate(a.sym, std::move(args));
    return r;
  }
  if (a.k != VK::Value) return {};
  if (a.t->k == TK::Func) {
    if (!a.t->sym) return Value(unknown_);
    std::vector<const Ty*> args;
    for (uint32_t i = 0; i < x.args.count; i++) args.push_back(AsType(v, u.lists[x.args.first + i]));
    Val r = Value(Infer(a.t, args, {}));
    r.sym = a.sym;
    return r;
  }
  const Ty* t = Core(a.t);
  if (t->k == TK::Pointer && Under(t->e)->k == TK::Array) t = Under(t->e);
  if (x.op == Op::Range) {
    if (t->k == TK::Array) return Value(SliceOf(t->e));
    if (t->k == TK::Basic && t->b == B_UString) return Value(BasicTy(B_String));
    return Value(a.t);
  }
  if (t->k == TK::Basic && (t->b == B_String || t->b == B_UString)) return Value(byte_);
  if (t->k == TK::Slice || t->k == TK::Array || t->k == TK::Map) return Value(t->e);
  return Value(unknown_);
}

const Ty* Binder::Mixed(const Ty* a, const Ty* b) {
  if (Untyped(a) && Untyped(b)) return a->b >= b->b ? a : b;
  return Untyped(a) || a->k == TK::Unknown ? b : a;
}

Val Binder::BindBinary(const View* v, ExprId e) {
  // "a + b + c ..." can be long: down the left side without recursion
  const Unit& u = *v->u;
  std::vector<ExprId> spine;
  ExprId x = e;
  const Ty* t = nullptr;
  bool constant = true;
  for (;;) {
    const Expr& b = u.exprs[x];
    if (b.kind != ExprKind::Binary) break;
    if (x != e)
      if (auto it = memo_.find((uint64_t)v->src->id << 32 | x); it != memo_.end() && !it->second.busy) {
        t = it->second.val.t, constant = it->second.val.constant;
        break;
      }
    spine.push_back(x);
    if (b.op == Op::Compare) {
      t = BasicTy(B_UBool), constant = false;
      spine.pop_back();
      break;
    }
    x = b.a;
  }
  if (!t) {
    const Val a = Bind(v, x);
    t = a.k == VK::Value && a.t ? a.t : unknown_, constant = a.constant;
  }
  for (size_t i = spine.size(); i-- > 0;) {
    const Expr& b = u.exprs[spine[i]];
    const sv op = u.Str(b.name);
    if (op == "<<" || op == ">>") {
      if (t->k == TK::Basic && t->b >= B_URune && t->b <= B_UComplex && t->b != B_URune) t = BasicTy(B_UInt);
      constant = false;
    } else {
      const Val r = Bind(v, b.b);
      t = Mixed(t, r.k == VK::Value && r.t ? r.t : unknown_);
      constant &= r.constant;
    }
    if (i) {
      Memo& m = memo_[(uint64_t)v->src->id << 32 | spine[i]];
      m.busy = false, m.val = Value(t), m.val.constant = constant;
    }
  }
  Val r = Value(t);
  r.constant = constant;
  return r;
}

// ---------------------------------------------------------------- calls
Val Binder::BindCall(const View* v, ExprId e) {
  const Unit& u = *v->u;
  const Expr& x = u.exprs[e];
  const Val f = Bind(v, x.a);
  if (f.k == VK::Type) return Value(f.t);  // a conversion
  if (f.k == VK::Builtin) {
    const Expr& a = u.exprs[x.a];
    return Value(CallBuiltin(v, u.Str(a.name), e, a.kind == ExprKind::Member || (f.sym && f.sym.v->src->Package() == "unsafe")));
  }
  if (f.k != VK::Value) return {};
  const Ty* t = f.t->k == TK::Func ? f.t : Core(f.t);
  if (t->k != TK::Func) return Value(unknown_);
  if (t->sym) {
    std::vector<const Ty*> args;
    for (uint32_t i = 0; i < x.args.count; i++) args.push_back(TypeOf(v, u.lists[x.args.first + i]));
    if (args.size() == 1 && args[0]->k == TK::Tuple) args = std::vector<const Ty*>(args[0]->args);
    if (x.args.count && u.exprs[u.lists[x.args.first + x.args.count - 1]].kind == ExprKind::Spread && t->b && args.size() == t->args.size()) {
      // f(a, b...): the slice itself
      Ty n = *t;
      n.b = 0;
      t = Make(std::move(n));
    }
    t = Infer(t, {}, args);
  }
  if (t->res.size() == 1) return Value(t->res[0]);
  Ty r;
  r.k = TK::Tuple, r.args = t->res;
  return Value(Make(std::move(r)));
}

const Ty* Binder::CallBuiltin(const View* v, sv name, ExprId e, bool unsafe) {
  const Unit& u = *v->u;
  const Expr& x = u.exprs[e];
  auto arg = [&](uint32_t i) { return i < x.args.count ? u.lists[x.args.first + i] : 0; };
  // f(g()) with several results of g
  const Ty* whole = x.args.count == 1 && name != "new" && name != "make" ? TypeOf(v, arg(0)) : nullptr;
  const bool spread = whole && whole->k == TK::Tuple;
  const uint32_t count = spread ? (uint32_t)whole->args.size() : x.args.count;
  auto type = [&](uint32_t i) { return spread ? (i < count ? whole->args[i] : unknown_) : TypeOf(v, arg(i)); };
  if (unsafe) {
    if (name == "Add") return BasicTy(B_Pointer);
    if (name == "String") return BasicTy(B_String);
    if (name == "StringData") return PointerTo(byte_);
    const Ty* a = Core(type(0));
    if (name == "Slice") return a->k == TK::Pointer ? SliceOf(a->e) : unknown_;
    if (name == "SliceData") return a->k == TK::Slice ? PointerTo(a->e) : unknown_;
    return BasicTy(B_Uintptr);
  }
  if (name == "len" || name == "cap" || name == "copy") return BasicTy(B_Int);
  if (name == "append") {
    const Ty* t = type(0);
    return t->k == TK::Basic ? unknown_ : t;
  }
  if (name == "make") return AsType(v, arg(0));
  if (name == "new") {
    const Val a = Bind(v, arg(0));  // (since 1.26 a value too)
    return a.k == VK::Type && a.t ? PointerTo(a.t) : a.k == VK::Value && a.t ? PointerTo(Default(a.t)) : unknown_;
  }
  if (name == "min" || name == "max") {
    const Ty* t = type(0);
    for (uint32_t i = 1; i < count; i++) t = Mixed(t, type(i));
    return t;
  }
  if (name == "complex") {
    const Ty *t = Mixed(type(0), type(1)), *b = Under(t);
    return b == BasicTy(B_Float32) ? BasicTy(B_Complex64) : b == BasicTy(B_Float64) ? BasicTy(B_Complex128) : BasicTy(B_UComplex);
  }
  if (name == "real" || name == "imag") {
    const Ty* b = Under(type(0));
    return b == BasicTy(B_Complex64) ? BasicTy(B_Float32) : b == BasicTy(B_Complex128) ? BasicTy(B_Float64) : BasicTy(B_UFloat);
  }
  if (name == "recover") return SymType(universeAt_["any"]);
  Ty t;
  t.k = TK::Tuple;
  return Make(std::move(t));
}

// ---------------------------------------------------------------- type arguments that are not written
bool Binder::Unify(const Ty* p, const Ty* a, std::vector<std::pair<Sym, const Ty*>>& to, bool exact, int depth) {
  if (depth > 30 || Stop() || a->k == TK::Unknown) return false;
  if (p->k == TK::Param)
    for (auto& [s, bound] : to)
      if (s == p->sym) {
        if (!bound) return bound = a, true;
        if (bound == a) return true;
        if (!exact && a->k == TK::Named && bound->k != TK::Named && Identical(Under(a), bound)) return bound = a, true;
        if (!exact && bound->k == TK::Chan && a->k == TK::Chan && bound->b && !a->b) return true;
        return Identical(bound, a) || (!exact && Identical(Under(bound), Under(a)));
      }
  if (p->k == TK::Named && a->k == TK::Named && p->sym == a->sym) {
    bool all = true;
    for (size_t i = 0; i < p->args.size() && i < a->args.size(); i++) all &= Unify(p->args[i], a->args[i], to, true, depth + 1);
    return all;
  }
  if (!exact) {
    if (const Ty* pu = Under(p); pu->k == TK::Interface) {  // what the methods of the argument say
      bool all = true;
      const std::vector<Sel> want = Set_(pu);
      for (auto& m : want) {
        Sel h;
        if (!Lookup(a, m.sym.Name(), nullptr, h) || !h.method) return false;
        all &= Unify(SelType(m), SelType(h), to, true, depth + 1);
      }
      return all;
    }
    if (a->k == TK::Named && p->k != TK::Named) a = Under(a);
    else if (p->k == TK::Named && a->k != TK::Named) p = Under(p);
  }
  if (p->k != a->k) return false;
  switch (p->k) {
    case TK::Array:
      if (p->len != a->len) return false;
      [[fallthrough]];
    case TK::Pointer:
    case TK::Slice: return Unify(p->e, a->e, to, true, depth + 1);
    case TK::Chan: return (!exact || p->b == a->b) && Unify(p->e, a->e, to, true, depth + 1);
    case TK::Map: {
      const bool k = Unify(p->key, a->key, to, true, depth + 1);
      return Unify(p->e, a->e, to, true, depth + 1) && k;
    }
    case TK::Func: {
      if (p->args.size() != a->args.size() || p->res.size() != a->res.size() || p->b != a->b) return false;
      bool all = true;
      for (size_t i = 0; i < p->args.size(); i++) all &= Unify(p->args[i], a->args[i], to, true, depth + 1);
      for (size_t i = 0; i < p->res.size(); i++) all &= Unify(p->res[i], a->res[i], to, true, depth + 1);
      return all;
    }
    case TK::Struct: {
      std::vector<Sym> x, y;
      Children(p->sym, x), Children(a->sym, y);
      if (x.size() != y.size()) return false;
      bool all = true;
      for (size_t i = 0; i < x.size(); i++)
        if (x[i].D().kind == DeclKind::Field && y[i].D().kind == DeclKind::Field) all &= Unify(SelType({x[i], p->env}), SelType({y[i], a->env}), to, true, depth + 1);
      return all;
    }
    default: return p == a || Identical(p, a);
  }
}

// The signature `fn` of a generic function for these type arguments (the first ones) and arguments.
const Ty* Binder::Infer(const Ty* fn, const std::vector<const Ty*>& explicitly, const std::vector<const Ty*>& args) {
  const auto params = TypeParams(fn->sym);
  std::vector<std::pair<Sym, const Ty*>> to;
  for (size_t i = 0; i < params.size(); i++) to.push_back({params[i], i < explicitly.size() && explicitly[i]->k != TK::Unknown ? explicitly[i] : nullptr});
  auto paramAt = [&](size_t i) -> const Ty* {
    if (fn->b && i + 1 >= fn->args.size()) return fn->args.back()->k == TK::Slice ? fn->args.back()->e : unknown_;
    return i < fn->args.size() ? fn->args[i] : unknown_;
  };
  // Type arguments given earlier (f[A](x)) are in the types already: what is left of `params` is still to be found.
  std::vector<std::pair<size_t, const Ty*>> constants;
  for (size_t i = 0; i < args.size(); i++) {
    const Ty *p = paramAt(i), *a = args[i];
    if (Untyped(a)) {
      if (p->k == TK::Param && a->b != B_UNil) constants.push_back({i, a});
    } else if (a->k != TK::Unknown && !(a->k == TK::Func && a->sym)) {
      Unify(p, a, to, false);
    }
  }
  auto core = [&] {
    for (size_t round = 0; round < to.size() + 1; round++) {
      bool changed = false;
      for (size_t i = 0; i < to.size(); i++) {
        Ty n;
        n.k = TK::Param, n.sym = params[i];
        const Set s = Terms(Make(std::move(n)));
        if (!s.limited || s.terms.size() != 1) {
          // methods of the constraint can say something too
          continue;
        }
        const Ty* c = s.terms[0].t;
        if (to[i].second) {
          const auto before = to;
          Unify(c, s.terms[0].tilde || to[i].second->k == TK::Param ? Core(to[i].second) : to[i].second, to, false);
          changed |= before != to;
        } else {
          std::vector<std::pair<Sym, const Ty*>> known;
          for (auto& k : to)
            if (k.second) known.push_back(k);
          const Ty* r = Subst(c, MakeEnv(std::move(known)));
          bool open = false;
          std::function<void(const Ty*, int)> look = [&](const Ty* t, int depth) {
            if (!t || depth > 10 || open) return;
            if (t->k == TK::Param)
              for (auto& k : to) open |= k.first == t->sym && !k.second;
            look(t->e, depth + 1), look(t->key, depth + 1);
            for (auto* y : t->args) look(y, depth + 1);
            for (auto* y : t->res) look(y, depth + 1);
          };
          look(r, 0);
          if (!open) to[i].second = r, changed = true;
        }
      }
      if (!changed) break;
    }
  };
  core();
  for (auto& [i, a] : constants)
    for (auto& [s, bound] : to)
      if (s == paramAt(i)->sym && (!bound || Untyped(bound))) bound = bound ? Mixed(bound, a) : a;
  for (auto& [s, bound] : to)
    if (bound) bound = Default(bound);
  core();
  const bool calling = !args.empty() || explicitly.empty();
  std::vector<std::pair<Sym, const Ty*>> known;
  bool all = true;
  for (auto& k : to) {
    if (!k.second) all = false;
    if (k.second || calling) known.push_back({k.first, k.second ? k.second : unknown_});
  }
  Ty bare = *fn;
  if (all || calling) bare.sym = {};
  return Subst(Make(std::move(bare)), MakeEnv(std::move(known)));
}

// ---------------------------------------------------------------- constants
bool Binder::ConstOf(Sym s, int64_t& out, int depth) {
  auto [it, fresh] = consts_.try_emplace(s);
  if (!fresh) return it->second ? (out = *it->second, true) : false;
  if (const auto& c = s.v->src->c) {
    if (s.d == 1) it->second = c->value;
    return it->second ? (out = *it->second, true) : false;
  }
  const Sym f = InFull(s);
  if (!f || !IsConst(f.D()) || !f.D().init) return false;
  if (!ConstInt(f.v, f.D().init, out, f.D().paramIndex, depth + 1)) return false;
  consts_[s] = out;
  return true;
}

bool Binder::ConstInt(const View* v, ExprId e, int64_t& out, int64_t iota, int depth) {
  if (!e || depth > 60 || Stop()) return false;
  const Unit& u = *v->u;
  const Expr& x = u.exprs[e];
  switch (x.kind) {
    case ExprKind::Literal: {
      if (x.lit != Lit::Number || x.op != Op::None) return false;
      string s(u.Str(x.name));
      s.erase(std::remove(s.begin(), s.end(), '_'), s.end());
      if (s.empty()) return false;
      int base = 10;
      size_t skip = 0;
      if (s.size() > 1 && s[0] == '0') {
        const char c = s[1] | 32;
        base = c == 'x' ? 16 : c == 'b' ? 2 : 8, skip = c == 'x' || c == 'b' || c == 'o' ? 2 : 1;
      }
      errno = 0;
      out = strtoll(s.c_str() + skip, nullptr, base);
      return errno == 0;
    }
    case ExprKind::Name:
    case ExprKind::Member: {
      const Val r = Bind(v, e);
      if (r.sym && r.constant) return ConstOf(r.sym, out, depth);
      if (x.kind == ExprKind::Name && r.constant && !r.sym && u.Str(x.name) == "iota") return out = iota, true;
      return false;
    }
    case ExprKind::Call:
      if (x.args.count == 1 && Bind(v, x.a).k == VK::Builtin && u.Str(u.exprs[x.a].name) == "len") {
        const ExprId of = u.lists[x.args.first];
        const Ty* t = TypeOf(v, of);
        if (t->k == TK::Pointer) t = t->e;
        if (Under(t)->k == TK::Array) return out = Under(t)->len, out >= 0;
        const View* w = v;
        ExprId e2 = of;
        if (const Val c = Bind(v, of); c.sym && c.constant)
          if (const Sym f = InFull(c.sym)) w = f.v, e2 = f.D().init;
        const Expr& y = w->u->exprs[e2];
        const sv lit = y.kind == ExprKind::Literal && y.lit == Lit::String ? sv(*w->src->parsed.text).substr(y.span.pos, y.span.len) : sv();
        if (lit.size() < 2 || (lit[0] == '"' && lit.find('\\') != sv::npos)) return false;
        return out = (int64_t)lit.size() - 2, true;
      }
      if (x.args.count != 1 || Bind(v, x.a).k != VK::Type || Under(Bind(v, x.a).t)->k != TK::Basic || Under(Bind(v, x.a).t)->b >= B_Uintptr) return false;
      return ConstInt(v, u.lists[x.args.first], out, iota, depth + 1);
    case ExprKind::Unary: {
      if (!ConstInt(v, x.a, out, iota, depth + 1)) return false;
      const sv op = u.Str(x.name);
      if (op == "-") return out = (int64_t)(0 - (uint64_t)out), true;
      return op == "+";  // (^x depends on the type)
    }
    case ExprKind::Binary: {
      int64_t a, b;
      if (!ConstInt(v, x.a, a, iota, depth + 1) || !ConstInt(v, x.b, b, iota, depth + 1)) return false;
      const sv op = u.Str(x.name);
      const bool fits = std::abs(a / 2) < (1ll << 61) && std::abs(b / 2) < (1ll << 61);
      if (op == "+") return out = a + b, fits;
      if (op == "-") return out = a - b, fits;
      if (op == "*") return out = (int64_t)((uint64_t)a * (uint64_t)b), std::abs(a) < (1ll << 31) && std::abs(b) < (1ll << 31);
      if (op == "/" && b && b != -1) return out = a / b, true;
      if (op == "%" && b && b != -1) return out = a % b, true;
      if (op == "<<") return b >= 0 && b < 62 && a >= 0 && a < (1ll << (62 - b)) && (out = a << b, true);
      if (op == ">>") return b >= 0 && b < 64 && (out = a >> b, true);
      if (op == "&") return out = a & b, true;
      if (op == "|") return out = a | b, true;
      if (op == "^") return out = a ^ b, true;
      if (op == "&^") return out = a & ~b, true;
      return false;
    }
    default: return false;
  }
}

}  // namespace lang::go
