// Python resolver: types, written ones and classes.
#include "ctx.h"

namespace lang::py {

T Ctx::New(Ty t) {
  if (auto it = tyIx_.find(&t); it != tyIx_.end()) return it->second;
  tyStore.push_back(std::move(t));
  const T id = (T)ty.size();
  ty.push_back(&tyStore.back());
  tyIx_.emplace(&tyStore.back(), id);
  return id;
}

uint32_t Ctx::StrId(std::string_view s) {
  if (s.empty()) return 0;
  if (auto it = strIx_.find(s); it != strIx_.end()) return it->second;
  strs.emplace_back(s);
  strIx_.emplace(string(s), (uint32_t)strs.size() - 1);
  return (uint32_t)strs.size() - 1;
}

T Ctx::Builtin(const char* name, std::vector<T> args) {
  if (args.empty())
    if (auto it = builtinIx_.find(name); it != builtinIx_.end()) return it->second;
  T t = 0;
  if (builtins_ != kNone) {
    const auto i = files[builtins_].stub;
    for (DeclId d : i->Named(kNone, i->Find(name)))
      if (i->u->decls[d].kind == DeclKind::Class && !t) t = Inst({builtins_, d}, args);
  }
  if (!t) t = New({K::Named, StrId(name), 0, 0, args});
  if (args.empty()) builtinIx_[name] = t;
  return t;
}

T Ctx::Typing(const char* name, std::vector<T> args) {
  if (typing_ == kNone && builtins_ != kNone) {
    const uint32_t m = Resolve(builtins_, "typing");
    typing_ = m ? mods[m].f : kNone;
  }
  if (typing_ == kNone) return tUnk;
  const auto i = files[typing_].stub;
  for (DeclId d : i->Named(kNone, i->Find(name)))
    if (i->u->decls[d].kind == DeclKind::Class) return Inst({typing_, d}, std::move(args));
  return tUnk;
}

bool Ctx::IsBuiltin(T t, const char* name) {
  const Ty& y = Y(t);
  if (y.k == K::Named || y.k == K::NCls) return Str(y.a) == name;
  return y.k == K::Inst && y.a == builtins_ && builtins_ != kNone && Name(DH{y.a, y.b}) == name;
}

T Ctx::Union(const std::vector<T>& parts) {
  std::vector<T> v;
  auto add = [&](T t) {
    if (t != tNever && v.size() < 80 && std::find(v.begin(), v.end(), t) == v.end()) v.push_back(t);
  };
  for (T p : parts) Each(p, add);
  if (v.empty()) return parts.empty() ? tUnk : tNever;
  if (v.size() == 1) return v[0];
  if (v.size() > 60) {  // literals: enough to know what they are
    std::vector<T> w;
    for (T t : v)
      if (t = Widen(t); std::find(w.begin(), w.end(), t) == w.end()) w.push_back(t);
    if (w.size() == 1) return w[0];
    v = std::move(w);
  }
  return New({K::Union, 0, 0, 0, std::move(v)});
}

T Ctx::NonNone(T t) {
  if (Y(t).k != K::Union) return t;
  std::vector<T> v;
  for (T x : Y(t).args)
    if (x != tNone) v.push_back(x);
  return Union(v);
}

T Ctx::Widen(T t) {
  const Ty& y = Y(t);
  if (y.k == K::Lit) {
    static const char* const names[] = {"str", "int", "bool", "bytes"};
    return Builtin(names[y.b & 3]);
  }
  if (y.k == K::Union) {
    std::vector<T> v;
    for (T x : std::vector<T>(y.args)) v.push_back(Widen(x));
    return Union(v);
  }
  if (y.k == K::Tup) {
    std::vector<T> v;
    for (T x : std::vector<T>(y.args)) v.push_back(Widen(x));
    return New({K::Tup, y.a, y.b, 0, std::move(v)});
  }
  return t;
}

T Ctx::Subst(T t, const Env& env, T self, bool erase) {
  const Ty y = Y(t);
  if (y.k == K::Self) return self ? self : t;
  if (y.k == K::TVar) {
    const uint64_t key = (uint64_t)y.a << 32 | y.b;
    for (auto& [k, v] : env)
      if (k == key) return v;
    return erase ? tUnk : t;
  }
  if (y.args.empty() || y.k == K::Func || y.k == K::Over || y.k == K::Super || Deep() || Stop()) return t;
  std::vector<T> v;
  bool same = true;
  for (T a : y.args) {
    v.push_back(Subst(a, env, self, erase));
    same = same && v.back() == a;
  }
  if (same) return t;
  if (y.k == K::Union) return Union(v);
  Ty n = y;
  n.args = std::move(v);
  return New(std::move(n));
}

bool Ctx::Open(T t) {
  const Ty& y = Y(t);
  if (y.k == K::TVar || y.k == K::Self) return true;
  if (y.k == K::Func || y.k == K::Over || y.args.empty() || Deep()) return false;
  if (open_.size() <= t) open_.resize(ty.size() + 64);
  if (open_[t]) return open_[t] == 2;
  bool r = false;
  for (T a : y.args)
    if (Open(a)) {
      r = true;
      break;
    }
  open_[t] = r ? 2 : 1;
  return r;
}

// ---------------------------------------------------------------- names of typing
Sp Ctx::SpecialOf(const Ent& e, std::string_view* name) {
  if (!e.d || Parent(e.d)) return Sp::None;
  const std::string_view n = Name(e.d);
  if (name) *name = n;
  const auto sp = files[e.d.f].special;
  if (sp == File::Builtins) return n == "tuple" ? Sp::Tuple : n == "type" ? Sp::Type : Sp::None;
  if (sp != File::Typing) return Sp::None;
  static const struct {
    const char* n;
    Sp s;
  } known[] = {{"Any", Sp::Any}, {"Optional", Sp::Optional}, {"Union", Sp::Union}, {"Callable", Sp::Callable}, {"ClassVar", Sp::ClassVar}, {"Final", Sp::Final},
               {"Annotated", Sp::Annotated}, {"Literal", Sp::Literal}, {"Self", Sp::Self}, {"Never", Sp::Never}, {"NoReturn", Sp::Never}, {"Required", Sp::Required},
               {"NotRequired", Sp::Required}, {"ReadOnly", Sp::Required}, {"TypeGuard", Sp::TypeGuard}, {"TypeIs", Sp::TypeGuard}, {"LiteralString", Sp::LiteralString},
               {"Unpack", Sp::Unpack}, {"Generic", Sp::Generic}, {"Protocol", Sp::Protocol}, {"Tuple", Sp::Tuple}, {"Type", Sp::Type}, {"TypeAlias", Sp::TypeAlias},
               {"NamedTuple", Sp::NamedTuple}, {"TypedDict", Sp::TypedDict}, {"Concatenate", Sp::Concatenate}, {"List", Sp::Alias}, {"Dict", Sp::Alias},
               {"Set", Sp::Alias}, {"FrozenSet", Sp::Alias}, {"DefaultDict", Sp::Alias}, {"OrderedDict", Sp::Alias}, {"Counter", Sp::Alias}, {"ChainMap", Sp::Alias},
               {"Deque", Sp::Alias}};
  for (auto& k : known)
    if (n == k.n) return k.s;
  return Sp::None;
}

T Ctx::AliasOf(std::string_view name, const std::vector<T>& args) {
  static const char* const own[][2] = {{"List", "list"}, {"Dict", "dict"}, {"Set", "set"}, {"FrozenSet", "frozenset"}};
  for (auto& o : own)
    if (name == o[0]) return Builtin(o[1], args);
  const string n = name == "DefaultDict" ? "defaultdict" : name == "Deque" ? "deque" : string(name);
  std::vector<Ent> e;
  Export(Resolve(builtins_ != kNone ? builtins_ : home_, "collections"), n, e);
  for (const Ent& x : e)
    if (x.d && D(x.d).kind == DeclKind::Class) return Inst(x.d, args);
  return tUnk;
}

T Ctx::Special(Sp s, std::string_view name, const std::vector<T>& args, bool have) {
  const T first = args.empty() ? tUnk : args[0];
  switch (s) {
    case Sp::Any: return tAny;
    case Sp::Optional: return Union({first, tNone});
    case Sp::Union: return have ? Union(args) : tUnk;
    case Sp::Callable: {
      if (args.size() < 2) return New({K::Call, 0, 1, 0, {tUnk}});
      const Ty p = Y(first);
      const T ret = args.back();
      if (p.k != K::Tup || p.b != 1) return New({K::Call, 0, 1, 0, {ret}});
      std::vector<T> v = p.args;
      v.push_back(ret);
      return New({K::Call, 0, 0, 0, std::move(v)});
    }
    case Sp::ClassVar: case Sp::Final: case Sp::Annotated: case Sp::Required: return first;
    case Sp::Literal: {
      std::vector<T> v;
      for (T a : args) v.push_back(a == tDots ? tUnk : a);
      return Union(v);
    }
    case Sp::Self: return tSelf;
    case Sp::Never: return tNever;
    case Sp::TypeGuard: return Builtin("bool");
    case Sp::LiteralString: return Builtin("str");
    case Sp::Alias: return AliasOf(name, args);
    case Sp::Tuple: {
      if (!have) return Builtin("tuple");
      if (args.size() == 2 && args[1] == tDots) return Builtin("tuple", {first});
      for (T a : args)
        if (a == tDots) return Builtin("tuple");
      return New({K::Tup, 0, 0, 0, args});
    }
    case Sp::Type: {
      if (!have) return Builtin("type");
      std::vector<T> v;
      Each(first, [&](T t) {
        const Ty y = Y(t);
        v.push_back(y.k == K::Inst ? New({K::Cls, y.a, y.b, 0, y.args}) : y.k == K::Named ? New({K::NCls, y.a}) : y.k == K::TVar || y.k == K::Self ? New({K::Cls, kNone, 0, 0, {t}}) : Builtin("type"));
      });
      return Union(v);
    }
    default: return tUnk;
  }
}

// ---------------------------------------------------------------- written types
void Ctx::TypeEnts(NH n, std::vector<Ent>& out) {
  const Type t = N(n);
  if (t.kind == TypeKind::Name) {
    Lookup(n.f, n.id & kBody, U(n).atoms[t.name], t.nameSpan.pos, out);
  } else if (t.kind == TypeKind::Qualified && !Deep()) {
    std::vector<Ent> l;
    TypeEnts(Sub(n, t.a), l);
    const string name = U(n).atoms[t.name];
    for (const Ent& e : l) {
      if (e.mod) Export(e.mod, name, out);
      else if (e.d && D(e.d).kind == DeclKind::Class) {
        std::vector<Found> v;
        Member(Cls(e.d), name, v);
        for (const Found& x : v) Add(out, x.e);
      }
    }
  }
}

T Ctx::TypeArg(NH n) {
  const Type t = N(n);
  if (t.kind == TypeKind::Prim && U(n).atoms[t.name] == "...") return tDots;
  if (t.kind == TypeKind::Tuple) {
    std::vector<T> v;
    for (uint32_t i = 0; i < t.args.count; i++) v.push_back(TypeArg(Sub(n, U(n).lists[t.args.first + i])));
    return New({K::Tup, 0, 1, 0, std::move(v)});
  }
  if (t.kind == TypeKind::Literal) {
    const string s = U(n).atoms[t.name];
    if (s.empty()) return tUnk;
    if (s == "True" || s == "False") return Lit(s, 2);
    if (s.back() == '"' || s.back() == '\'') {  // without its quotes, as the expressions have it
      const size_t q = s.find(s.back());
      return Lit(s.substr(q + 1, s.size() - q - 2), s[0] == 'b' || s[0] == 'B' ? 3 : 0);
    }
    return Lit(s, 1);
  }
  return Annotation(n);
}

T Ctx::Annotation(NH n) {
  if (!n) return tUnk;
  return Once(notes_, n.key(), [&]() -> T {
    const Type t = N(n);
    const auto args = [&] {
      std::vector<T> v;
      for (uint32_t i = 0; i < t.args.count; i++) v.push_back(TypeArg(Sub(n, U(n).lists[t.args.first + i])));
      return v;
    };
    switch (t.kind) {
      case TypeKind::Prim: return U(n).atoms[t.name] == "None" ? tNone : tUnk;
      case TypeKind::Union: return Union(args());
      case TypeKind::Literal: return TypeArg(n);
      case TypeKind::Name: case TypeKind::Qualified: {
        std::vector<Ent> e;
        TypeEnts(n, e);
        if (e.empty()) {
          if (builtins_ != kNone || t.kind != TypeKind::Name) return tUnk;
          static const char* const plain[] = {"str", "int", "float", "bool", "bytes", "list", "dict", "set", "frozenset", "tuple", "object", "complex", "bytearray"};
          for (const char* p : plain)
            if (U(n).atoms[t.name] == p) return New({K::Named, StrId(p), 0, 0, args()});
          return tUnk;
        }
        T r = tUnk;
        for (const Ent& x : e) {  // several (try: import / except ImportError): the first that is a type
          r = EntType(x, args(), t.args.count > 0);
          if (r != tUnk) break;
        }
        return r;
      }
      default: return tUnk;
    }
  });
}

T Ctx::EntType(const Ent& e, std::vector<T> args, bool have) {
  if (!e.d) return tUnk;
  std::string_view name;
  const Sp s = SpecialOf(e, &name);
  if (s != Sp::None && s != Sp::NamedTuple && s != Sp::TypedDict) return Special(s, name, args, have);
  const Decl& d = D(e.d);
  if (d.kind == DeclKind::Class) {
    if (args.size() > 1 || (args.size() == 1 && args[0] == tDots)) {
      const size_t n = Class(e.d).tparams.size();
      if (n == 1 && args.size() > 1) args = {args[0]};
    }
    for (T& a : args)
      if (a == tDots) a = tUnk;
    return Inst(e.d, std::move(args));
  }
  if (d.kind == DeclKind::TypeParam) return New({K::TVar, e.d.f, e.d.id});
  T t = tUnk;
  if (d.kind == DeclKind::TypeAlias) {
    t = Once(alias_, e.d.key(), [&] { return Annotation(TypeOf(e.d)); });
  } else if (IsVar(e.d)) {
    if (d.type) {
      // X: TypeAlias = ..; anything else that has a type is a value
      std::vector<Ent> a;
      TypeEnts(TypeOf(e.d), a);
      bool alias = false;
      for (const Ent& x : a) alias = alias || SpecialOf(x, nullptr) == Sp::TypeAlias;
      if (!alias) return tUnk;
    }
    const DH b = ToBody(e.d);
    if (!b) return tUnk;
    t = Once(alias_, e.d.key(), [&] { return FromValue(e.d, {b.f, D(b).init}); });
  } else {
    return tUnk;
  }
  if (!Open(t)) return t;
  if (d.kind != DeclKind::TypeAlias && Y(t).k == K::TVar && Y(t).a == e.d.f && Y(t).b == e.d.id) return t;
  // an alias with parameters: in the order they come in
  std::vector<uint64_t> ps;
  if (d.kind == DeclKind::TypeAlias) {
    for (DeclId k : I(e.d).Kids(e.d.id & ~kBody))
      if (U(e.d).decls[k].kind == DeclKind::TypeParam) ps.push_back((uint64_t)e.d.f << 32 | k | (e.d.id & kBody));
  }
  if (ps.empty()) {
    std::function<void(T)> walk = [&](T x) {
      const Ty& y = Y(x);
      const uint64_t key = (uint64_t)y.a << 32 | y.b;
      if (y.k == K::TVar) {
        if (std::find(ps.begin(), ps.end(), key) == ps.end()) ps.push_back(key);
      } else if (y.k != K::Func && y.k != K::Over && !Deep()) {
        for (T a : y.args) walk(a);
      }
    };
    walk(t);
  }
  Env env;
  for (size_t i = 0; i < ps.size(); i++) env.push_back({ps[i], i < args.size() && args[i] != tDots ? args[i] : tUnk});
  return Subst(t, env);
}

static bool Last(std::string_view text, std::string_view word) {
  return text == word || (text.size() > word.size() && text.ends_with(word) && text[text.size() - word.size() - 1] == '.');
}

T Ctx::FromValue(DH var, EH value) {
  if (!value || Stop() || Deep()) return tUnk;
  const Expr& x = E(value);
  if (x.kind == ExprKind::Call && x.a) {
    const std::string_view c = Text(Sub(value, x.a));
    if (Last(c, "TypeVar") || Last(c, "ParamSpec") || Last(c, "TypeVarTuple")) return New({K::TVar, var.f, var.id});
    if (Last(c, "NewType") && x.args.count > 1) return TypeExpr(Arg(value, 1));
    if (Last(c, "namedtuple") || Last(c, "NamedTuple") || Last(c, "TypedDict") || Last(c, "make_dataclass")) return Inst(var);
    return tUnk;
  }
  if (x.kind == ExprKind::Literal) return x.lit == Lit::String ? TypeExpr(value) : tUnk;
  return TypeExpr(value);
}

T Ctx::TypeExpr(EH e) {
  if (!e || Stop() || Deep()) return tUnk;
  const Expr x = E(e);
  switch (x.kind) {
    case ExprKind::Literal:
      if (x.lit == Lit::Null) return tNone;
      if (x.lit == Lit::Undefined) return tDots;
      if (x.lit == Lit::String && x.op != Op::Other && x.name) {
        const std::string_view s = Name(e);
        for (char c : s)
          if (!isalnum((uint8_t)c) && c != '_') return tUnk;
        std::vector<Ent> v;
        Lookup(e.f, true, s, x.span.pos, v);
        return v.empty() ? tUnk : EntType(v[0], {}, false);
      }
      return tUnk;
    case ExprKind::Name: case ExprKind::Member: case ExprKind::Index: {
      std::vector<Ent> v;
      const EH base = x.kind == ExprKind::Index ? Sub(e, x.a) : e;
      if (!base) return tUnk;
      if (E(base).kind == ExprKind::Name) {
        Lookup(e.f, true, Name(base), E(base).nameSpan.pos, v);
      } else if (E(base).kind == ExprKind::Member) {
        std::vector<Found> m;
        if (E(base).name) Member(TypeOfExpr(Sub(e, E(base).a)), Name(base), m);
        for (const Found& f : m) Add(v, f.e);
      }
      std::vector<T> args;
      if (x.kind == ExprKind::Index)
        for (uint32_t i = 0; i < x.args.count; i++) {
          const EH a = Arg(e, i);
          if (!a) continue;
          const Expr& y = E(a);
          if (y.kind == ExprKind::Array && !y.b) {
            std::vector<T> l;
            for (uint32_t k = 0; k < y.args.count; k++) l.push_back(TypeExpr(Arg(a, k)));
            args.push_back(New({K::Tup, 0, 1, 0, std::move(l)}));
          } else if (y.kind == ExprKind::Tuple) {
            for (uint32_t k = 0; k < y.args.count; k++) {
              const EH b = Arg(a, k);
              if (b && E(b).kind == ExprKind::Array && !E(b).b) {
                std::vector<T> l;
                for (uint32_t m = 0; m < E(b).args.count; m++) l.push_back(TypeExpr(Arg(b, m)));
                args.push_back(New({K::Tup, 0, 1, 0, std::move(l)}));
              } else {
                args.push_back(b && E(b).kind == ExprKind::Literal && E(b).lit != Lit::Null && E(b).lit != Lit::Undefined && !v.empty() && SpecialOf(v[0], nullptr) == Sp::Literal ? TypeOfExpr(b) : TypeExpr(b));
              }
            }
          } else {
            args.push_back(y.kind == ExprKind::Literal && !v.empty() && SpecialOf(v[0], nullptr) == Sp::Literal ? TypeOfExpr(a) : TypeExpr(a));
          }
        }
      for (const Ent& n : v)
        if (const T t = EntType(n, args, x.kind == ExprKind::Index); t != tUnk) return t;
      return tUnk;
    }
    case ExprKind::Binary:
      if (x.a && x.b && Name(e) == "|") {
        const T a = TypeExpr(Sub(e, x.a)), b = TypeExpr(Sub(e, x.b));
        return a == tUnk && b == tUnk ? tUnk : Union({a, b});
      }
      return tUnk;
    default: return tUnk;
  }
}

// ---------------------------------------------------------------- classes
ClassInfo& Ctx::Class(DH d) {
  auto& slot = classes_[d.key()];
  if (!slot) {
    slot = std::make_unique<ClassInfo>();
    ClassInfo& c = *slot;
    c.d = d;
    c.mro = {Inst(d)}, c.open = true;  // as long as it is being worked out
    Fill(c);
    return c;
  }
  return *slot;
}

T Ctx::Generic(DH c) {
  std::vector<T> v;
  for (uint64_t k : Class(c).tparams) v.push_back(New({K::TVar, (uint32_t)(k >> 32), (uint32_t)k}));
  return Inst(c, std::move(v));
}

// The fields of namedtuple("P", "x y") / NamedTuple("P", [("x", int)]) / TypedDict("P", {"x": int}).
void Ctx::Fields(ClassInfo& c, EH call) {
  const Expr& x = E(call);
  if (x.args.count < 2) return;
  const EH list = Arg(call, 1);
  if (!list) return;
  const Expr& l = E(list);
  auto words = [&](EH s, bool one) {
    const std::string_view t = Text(s);
    const uint32_t base = E(s).span.pos;
    for (size_t i = 0; i < t.size();) {
      if (!isalpha((uint8_t)t[i]) && t[i] != '_') {
        i++;
        continue;
      }
      size_t e = i;
      while (e < t.size() && (isalnum((uint8_t)t[e]) || t[e] == '_')) e++;
      if (c.fields.size() < 200) c.fields.push_back({string(t.substr(i, e - i)), s, {base + (uint32_t)i, (uint32_t)(e - i)}, {}});
      i = e;
      if (one) break;
    }
  };
  if (l.kind == ExprKind::Literal && l.lit == Lit::String) return words(list, false);
  if (l.kind == ExprKind::Array && !l.b && l.name && Name(list) == "dict") {
    c.typedDict = true;
    for (uint32_t i = 0; i + 1 < l.args.count; i += 2)
      if (const EH k = Arg(list, i); k && E(k).kind == ExprKind::Literal && E(k).lit == Lit::String) {
        words(k, true);
        if (!c.fields.empty()) c.fields.back().type = Arg(list, i + 1);
      }
    return;
  }
  if (l.kind != ExprKind::Array && l.kind != ExprKind::Tuple) return;
  for (uint32_t i = 0; i < l.args.count; i++) {
    const EH a = Arg(list, i);
    if (!a) continue;
    if (E(a).kind == ExprKind::Literal && E(a).lit == Lit::String) {
      words(a, true);
    } else if (E(a).kind == ExprKind::Tuple && E(a).args.count > 0) {
      const EH k = Arg(a, 0);
      if (!k || E(k).kind != ExprKind::Literal) continue;
      words(k, true);
      if (E(a).args.count > 1 && !c.fields.empty()) c.fields.back().type = Arg(a, 1);
    }
  }
}

void Ctx::Fill(ClassInfo& c) {
  if (Stop() || Deep()) return;
  const Decl d = D(c.d);
  bool open = false;
  std::vector<uint64_t> found;  // type variables in the bases
  auto vars = [&](auto&& self, T t) -> void {
    const Ty& y = Y(t);
    if (y.k == K::TVar) {
      const uint64_t k = (uint64_t)y.a << 32 | y.b;
      if (std::find(found.begin(), found.end(), k) == found.end()) found.push_back(k);
    } else if (y.k != K::Func && y.k != K::Over && !Deep()) {
      for (T a : y.args) self(self, a);
    }
  };
  bool generic = false;
  auto special = [&](Sp s) {
    if (s == Sp::NamedTuple) {
      c.tuple = c.named = true;
      const T t = Typing("NamedTuple");
      c.bases.push_back(t != tUnk ? t : Builtin("tuple"));
    } else if (s == Sp::TypedDict) {
      c.typedDict = true;
      const T t = Typing("_TypedDict");
      c.bases.push_back(t != tUnk ? t : Builtin("dict"));
    } else if (s == Sp::Protocol) {
      c.protocol = true;
    }
  };
  if (d.kind != DeclKind::Class) {  // X = namedtuple(..)
    const DH b = ToBody(c.d);
    if (b && D(b).init) {
      const EH call{b.f, D(b).init};
      if (E(call).kind == ExprKind::Call) {
        Fields(c, call);
        special(c.typedDict ? Sp::TypedDict : Sp::NamedTuple);
        c.tuple = c.named = !c.typedDict;
      }
    }
  } else {
    c.data = d.flags & F_Record;
    bool made = false;
    for (uint32_t i = 0; i < d.bases.count; i++) {
      const NH n{c.d.f, U(c.d).lists[d.bases.first + i] | (c.d.id & kBody)};
      const Type t = N(n);
      if (t.kind == TypeKind::Other) {
        made = true;
        continue;
      }
      std::vector<Ent> e;
      TypeEnts(n, e);
      Sp s = Sp::None;
      for (const Ent& x : e)
        if (s == Sp::None) s = SpecialOf(x, nullptr);
      if (s == Sp::NamedTuple || s == Sp::TypedDict) {
        special(s);
        continue;
      }
      if (s == Sp::Generic || s == Sp::Protocol) {
        special(s);
        std::vector<uint64_t> was = std::move(found);
        found.clear();
        for (uint32_t k = 0; k < t.args.count; k++) vars(vars, TypeArg(Sub(n, U(n).lists[t.args.first + k])));
        if (!found.empty()) generic = true, c.tparams = found;
        found = std::move(was);
        continue;
      }
      T b = Annotation(n);
      if (Y(b).k == K::Tup) c.items = b, b = Builtin("tuple", {Union(Y(b).args)});
      if (s == Sp::Callable) continue;
      if (Y(b).k != K::Inst && Y(b).k != K::Named && Y(b).k != K::NCls && !e.empty()) {
        // a variable that holds a class
        std::vector<T> v;
        for (const Ent& x : e) v.push_back(EntValue(x));
        Each(Union(v), [&](T x) {
          if (Y(x).k == K::Cls && ClassOf(x).f != kNone) b = Inst(ClassOf(x), Y(x).args);
        });
      }
      if (Y(b).k != K::Inst && Y(b).k != K::Named) {
        open = true;
        continue;
      }
      vars(vars, b);
      if (std::find(c.bases.begin(), c.bases.end(), b) == c.bases.end()) c.bases.push_back(b);
    }
    if (made) {
      const DH b = ToBody(c.d);
      const EH init = b ? EH{b.f, D(b).init} : EH();
      bool ok = false;
      if (init && E(init).kind == ExprKind::Call && E(init).a) {
        const std::string_view f = Text(Sub(init, E(init).a));
        if (Last(f, "namedtuple") || Last(f, "NamedTuple")) {
          Fields(c, init), special(Sp::NamedTuple), ok = true;
        } else if (Last(f, "with_metaclass")) {
          for (uint32_t i = 1; i < E(init).args.count; i++)
            if (const T t = TypeExpr(Arg(init, i)); Y(t).k == K::Inst) c.bases.push_back(t);
          ok = true;
        }
      }
      if (init && !ok)
        Each(TypeOfExpr(init), [&](T t) {
          if (Y(t).k == K::Cls && ClassOf(t).f != kNone) c.bases.push_back(Inst(ClassOf(t), Y(t).args)), ok = true;
        });
      if (!ok) open = true;
    }
    // class C[T]:
    for (DeclId k : I(c.d).Kids(c.d.id & ~kBody))
      if (U(c.d).decls[k].kind == DeclKind::TypeParam) {
        if (!generic) c.tparams.clear(), generic = true;
        c.tparams.push_back((uint64_t)c.d.f << 32 | k | (c.d.id & kBody));
      }
    if (!generic) c.tparams = found;
  }
  std::vector<T> self;
  for (uint64_t k : c.tparams) self.push_back(New({K::TVar, (uint32_t)(k >> 32), (uint32_t)k}));
  const T own = Inst(c.d, self);
  const T object = Builtin("object");
  const bool isObject = own == object;
  // C3
  std::vector<std::vector<T>> lists;
  for (T b : c.bases) {
    if (Y(b).k == K::Named) {
      lists.push_back({b});
      open = open || builtins_ == kNone;
      continue;
    }
    const DH bd = ClassOf(b);
    if (bd == c.d) continue;
    ClassInfo& bc = Class(bd);
    open = open || bc.open;
    c.isEnum = c.isEnum || bc.isEnum;
    c.typedDict = c.typedDict || bc.typedDict;
    c.tuple = c.tuple || bc.tuple;
    const Env env = ClassEnv(b);
    std::vector<T> l;
    for (T t : bc.mro) l.push_back(Subst(t, env));
    lists.push_back(std::move(l));
  }
  if (!c.bases.empty()) lists.push_back(c.bases);
  auto same = [&](T a, T b) { return a == b || (Y(a).k == K::Inst && Y(b).k == K::Inst && ClassOf(a) == ClassOf(b)); };
  std::vector<T> mro{own};
  std::vector<size_t> at(lists.size(), 0);
  for (;;) {
    T next = 0;
    bool any = false;
    for (int strict = 1; strict >= 0 && !next; strict--)
      for (size_t i = 0; i < lists.size() && !next; i++) {
        if (at[i] >= lists[i].size()) continue;
        any = true;
        const T head = lists[i][at[i]];
        bool later = false;
        for (size_t j = 0; strict && j < lists.size() && !later; j++)
          for (size_t k = at[j] + 1; k < lists[j].size() && !later; k++) later = same(lists[j][k], head);
        if (!later && !(same(head, object) && strict)) next = head;
      }
    if (!any || !next || mro.size() > 200) break;
    if (std::none_of(mro.begin(), mro.end(), [&](T t) { return same(t, next); }) && !same(next, object)) mro.push_back(next);
    for (size_t i = 0; i < lists.size(); i++)
      while (at[i] < lists[i].size() && (same(lists[i][at[i]], next) || same(lists[i][at[i]], object))) at[i]++;
  }
  if (!isObject) mro.push_back(object);
  c.mro = std::move(mro);
  c.open = open || stopped;
  if (files[c.d.f].special == File::Enum && Name(c.d) == "Enum") c.isEnum = true;
}

Env Ctx::ClassEnv(T inst) {
  const Ty y = Y(inst);
  Env env;
  if (y.k != K::Inst && y.k != K::Cls) return env;
  if (y.a == kNone) return env;
  const auto& ps = Class({y.a, y.b}).tparams;
  for (size_t i = 0; i < ps.size(); i++) env.push_back({ps[i], i < y.args.size() ? y.args[i] : tUnk});
  return env;
}

T Ctx::AsClass(T t) {
  const Ty y = Y(t);
  switch (y.k) {
    case K::Inst: case K::Named: return t;
    case K::Lit: return Widen(t);
    case K::Func: {
      const DH d{y.a, y.b};
      std::vector<Ent> e;
      if (D(d).flags & F_Record)
        for (uint32_t i = 0; i < 12; i++) {
          EH q = Decorator(d, i);
          if (!q) break;
          if (E(q).kind == ExprKind::Call && E(q).a) q = Sub(q, E(q).a);
          if (Last(Text(q), "lru_cache") || Last(Text(q), "cache")) Export(Resolve(d.f, "functools"), "_lru_cache_wrapper", e);
        }
      if (e.empty() && y.c) Export(Resolve(builtins_ != kNone ? builtins_ : home_, "types"), "MethodType", e);
      return !e.empty() && e[0].d && D(e[0].d).kind == DeclKind::Class ? Inst(e[0].d) : Builtin("function");
    }
    case K::Over: case K::Call: return Builtin("function");
    case K::Tup: return Builtin("tuple", {y.args.empty() ? tUnk : Union(y.args)});
    case K::None: {
      std::vector<Ent> e;
      Export(Resolve(builtins_ != kNone ? builtins_ : home_, "types"), "NoneType", e);
      return !e.empty() && e[0].d && D(e[0].d).kind == DeclKind::Class ? Inst(e[0].d) : Builtin("object");
    }
    case K::Mod: {
      std::vector<Ent> e;
      Export(Resolve(builtins_ != kNone ? builtins_ : home_, "types"), "ModuleType", e);
      return !e.empty() && e[0].d ? Inst(e[0].d) : 0;
    }
    case K::Gen: {
      const T g = y.b ? Typing("AsyncGenerator", {y.args[0], tUnk}) : Typing("Generator", {y.args[0], tUnk, tUnk});
      return g == tUnk ? 0 : g;
    }
    case K::Coro: {
      const T g = Typing("Coroutine", {tUnk, tUnk, y.args[0]});
      return g == tUnk ? 0 : g;
    }
    case K::TVar: {
      const DH d{y.a, y.b};
      std::vector<T> v;
      if (D(d).kind == DeclKind::TypeParam) {
        for (uint32_t i = 0; i < D(d).bases.count; i++) v.push_back(TypeArg({d.f, U(d).lists[D(d).bases.first + i] | (d.id & kBody)}));
        if (v.size() == 1 && Y(v[0]).k == K::Tup && Y(v[0]).b == 1) v = Y(v[0]).args;
      } else if (const DH b = ToBody(d); b && D(b).init) {
        const EH call{b.f, D(b).init};
        for (uint32_t i = 1; i < E(call).args.count; i++) {
          const EH a = Arg(call, i);
          if (!a) continue;
          if (E(a).kind != ExprKind::NamedArg) v.push_back(TypeExpr(a));
          else if (Name(a) == "bound") v.push_back(TypeExpr(Sub(a, E(a).a)));
        }
      }
      if (v.empty()) return 0;
      const T u = Union(v);
      return u == t || Y(u).k == K::TVar ? 0 : u;
    }
    default: return 0;
  }
}

T Ctx::Base(T inst, DH cls) {
  const Ty y = Y(inst);
  if (y.k != K::Inst) return 0;
  if (DH{y.a, y.b} == cls) return inst;
  for (T b : Class({y.a, y.b}).mro)
    if (Y(b).k == K::Inst && ClassOf(b) == cls) return Subst(b, ClassEnv(inst));
  return 0;
}

// ---------------------------------------------------------------- fitting
Tri Ctx::Assignable(T a, T p, int depth) {
  if (a == p || Y(p).k == K::Any || Y(p).k == K::TVar || Y(p).k == K::Self) return Tri::Yes;
  if (p == tUnk || p == tDots || Bad(a) || depth > 8 || Stop() || Deep()) return Tri::Maybe;
  const uint64_t key = (uint64_t)a << 32 | p;
  if (auto it = fits_.find(key); it != fits_.end()) return it->second;
  const Tri r = Assignable0(a, p, depth);
  // (what follows from a question that is still open is not kept)
  if (structural_.empty() && cut_ == INT_MAX && !stopped && depth < 4) fits_[key] = r;
  return r;
}

Tri Ctx::Assignable0(T a, T p, int depth) {
  const Ty x = Y(a), y = Y(p);
  if (x.k == K::Never) return Tri::Yes;
  if (x.k == K::Union) {
    Tri r = Tri::Yes;
    for (T t : x.args) r = std::min(r, Assignable(t, p, depth + 1));
    if (r == Tri::No)  // one that does not fit, the others do: narrowing we do not do may be why
      for (T t : x.args)
        if (Assignable(t, p, depth + 1) != Tri::No) return Tri::Maybe;
    return r;
  }
  if (y.k == K::Union) {
    Tri r = Tri::No;
    for (T t : y.args) r = std::max(r, Assignable(a, t, depth + 1));
    return r;
  }
  if (IsBuiltin(p, "object")) return Tri::Yes;
  if (x.k == K::TVar || x.k == K::Self) {
    const T b = x.k == K::TVar ? AsClass(a) : 0;
    return b ? Assignable(b, p, depth + 1) : Tri::Maybe;
  }
  if (y.k == K::None) return x.k == K::None ? Tri::Yes : Tri::No;
  if (y.k == K::Lit) return x.k == K::Lit ? Tri::No : Assignable(p, a, depth + 1) == Tri::Yes ? Tri::Maybe : Tri::No;
  if (y.k == K::Call) {
    if (x.k == K::Func || x.k == K::Over || x.k == K::Cls || x.k == K::Call || x.k == K::NCls) return Tri::Yes;
    std::vector<Found> v;
    if (x.k == K::Inst) return Member(a, "__call__", v, depth + 1);
    return Tri::No;
  }
  if (y.k == K::Cls || y.k == K::NCls) {
    if (x.k == K::NCls || y.k == K::NCls) return x.k == y.k && x.a == y.a ? Tri::Yes : Tri::Maybe;
    if (x.k != K::Cls) return IsBuiltin(a, "type") ? Tri::Maybe : Tri::No;
    if (y.a == kNone || x.a == kNone) return Tri::Yes;
    return Assignable(Inst(ClassOf(a)), Inst(ClassOf(p)), depth + 1);
  }
  if (y.k == K::Tup) {
    if (x.k != K::Tup) return x.k == K::Inst && (IsBuiltin(a, "tuple") || Class(ClassOf(a)).tuple) ? Tri::Maybe : Tri::No;
    if (x.args.size() != y.args.size()) return Tri::No;
    Tri r = Tri::Yes;
    for (size_t i = 0; i < x.args.size(); i++) r = std::min(r, Assignable(x.args[i], y.args[i], depth + 1));
    return r;
  }
  if (y.k == K::Named || x.k == K::Named) {
    if (y.k == K::Named && x.k == K::Lit) return Str(Y(Widen(a)).a) == Str(y.a) ? Tri::Yes : Tri::No;
    return y.k == K::Named && x.k == K::Named ? (x.a == y.a ? Tri::Yes : Tri::No) : Tri::Maybe;
  }
  if (y.k != K::Inst) return Tri::Maybe;
  if (x.k == K::Cls || x.k == K::NCls) {
    if (IsBuiltin(p, "type")) return Tri::Yes;
    if (!Protocol(ClassOf(p))) return x.k == K::Cls && x.a != kNone && Class(ClassOf(a)).isEnum && y.k == K::Inst ? Tri::Maybe : Tri::No;
    std::vector<Found> v;
    for (DeclId k : I(ClassOf(p)).Kids(y.b & ~kBody)) {
      const std::string_view n = U(DH{y.a, y.b}).atoms[U(DH{y.a, y.b}).decls[k].name];
      if (n == "__call__") return Tri::Yes;
    }
    return Tri::Maybe;
  }
  const T c = AsClass(a);
  if (!c || Y(c).k != K::Inst) return x.k == K::None ? Tri::No : Tri::Maybe;
  const DH cp = ClassOf(p);
  if (const T b = Base(c, cp)) {
    const Ty bt = Y(b);
    Tri r = Tri::Yes;
    for (size_t i = 0; i < bt.args.size() && i < y.args.size(); i++) {
      const Tri one = Assignable(bt.args[i], y.args[i], depth + 1);
      if (one == Tri::No && Assignable(y.args[i], bt.args[i], depth + 1) != Tri::No) r = std::min(r, Tri::Maybe);
      else r = std::min(r, one);
    }
    return r;
  }
  if (cp.f == builtins_ && cp.f != kNone) {
    const std::string_view n = Name(cp);
    if (n == "float" && IsBuiltin(c, "int")) return Tri::Yes;
    if (n == "complex" && (IsBuiltin(c, "int") || IsBuiltin(c, "float"))) return Tri::Yes;
    if (n == "bytes" && (IsBuiltin(c, "bytearray") || IsBuiltin(c, "memoryview"))) return Tri::Yes;
  }
  const bool open = Class(ClassOf(c)).open;
  if (Protocol(cp)) {
    const uint64_t key = ((uint64_t)c << 32) | p;
    if (!structural_.insert(key).second) return Tri::Maybe;
    Tri r = Tri::Yes;
    for (T m : std::vector<T>(Class(cp).mro)) {
      if (Y(m).k != K::Inst || !Protocol(ClassOf(m)) || r == Tri::No) continue;
      const DH md = ClassOf(m);
      const auto info = I(md).u;
      for (DeclId k : I(md).Kids(md.id & ~kBody)) {
        const Decl& q = info->decls[k];
        if (!q.name || q.kind == DeclKind::TypeParam || q.kind == DeclKind::Class) continue;
        const string n = info->atoms[q.name];
        if (n == "__slots__" || n == "__doc__") continue;
        std::vector<Found> v;
        const Tri has = Member(c, n, v, depth + 1);
        // __hash__: None says that there is none
        if (has == Tri::No || (n == "__hash__" && !v.empty() && v[0].e.d && IsVar(v[0].e.d))) {
          r = Tri::No;
          break;
        }
        r = std::min(r, has);
      }
    }
    structural_.erase(key);
    return r == Tri::No && open ? Tri::Maybe : r;
  }
  return open ? Tri::Maybe : Tri::No;
}

void Ctx::Unify(T p, T a, Env& env, int depth) {
  if (p == a || depth > 8 || Stop() || Deep()) return;
  const Ty y = Y(p);
  if (y.k == K::TVar) {
    const uint64_t key = (uint64_t)y.a << 32 | y.b;
    for (auto& [k, v] : env)
      if (k == key) {
        if (Bad(v)) v = Widen(a);
        else if (!Bad(a) && Assignable(a, v) != Tri::Yes) v = Assignable(v, a) == Tri::Yes ? Widen(a) : Union({v, Widen(a)});
        return;
      }
    env.push_back({key, Widen(a)});
    return;
  }
  if (!Open(p) || Bad(a)) return;
  const Ty x = Y(a);
  if (y.k == K::Union) {
    // what is there as such is not for the variable
    std::vector<T> rest;
    Each(a, [&](T t) {
      for (T q : y.args)
        if (q == t || (!Open(q) && Assignable(t, q) == Tri::Yes)) return;
      rest.push_back(t);
    });
    if (rest.empty()) return;
    T var = 0;
    std::vector<T> left;
    for (T t : rest) {
      bool done = false;
      for (T q : y.args) {
        if (Y(q).k == K::TVar || !Open(q)) continue;
        if (Assignable(t, Subst(q, {}, 0, true)) != Tri::No) Unify(q, t, env, depth + 1), done = true;
      }
      if (!done) left.push_back(t);
    }
    for (T q : y.args)
      if (Y(q).k == K::TVar) var = q;
    if (var && !left.empty()) Unify(var, Union(left), env, depth + 1);
    return;
  }
  if (x.k == K::Union) {
    for (T t : x.args) Unify(p, t, env, depth + 1);
    return;
  }
  if (y.k == K::Tup && x.k == K::Tup) {
    for (size_t i = 0; i < y.args.size() && i < x.args.size(); i++) Unify(y.args[i], x.args[i], env, depth + 1);
    return;
  }
  if (y.k == K::Cls) {
    if (x.k == K::Cls && x.a != kNone) {
      if (y.a == kNone && !y.args.empty()) Unify(y.args[0], Inst(ClassOf(a), x.args), env, depth + 1);
      else if (y.a != kNone) Unify(Inst(ClassOf(p), y.args), Inst(ClassOf(a), x.args), env, depth + 1);
    } else if (x.k == K::NCls && y.a == kNone && !y.args.empty()) {
      Unify(y.args[0], New({K::Named, x.a}), env, depth + 1);
    }
    return;
  }
  if (y.k == K::Call) {
    T ret = tUnk;
    if (x.k == K::Func || x.k == K::Over || x.k == K::Cls || x.k == K::NCls || x.k == K::Inst) ret = CallNoArgs(a);
    else if (x.k == K::Call) {
      ret = x.args.back();
      for (size_t i = 0; !y.b && !x.b && i + 1 < y.args.size() && i + 1 < x.args.size(); i++) Unify(y.args[i], x.args[i], env, depth + 1);
    }
    if (x.k == K::Func && !y.b) {
      const std::vector<Param> ps = Params({x.a, x.b});
      for (size_t i = 0; i + 1 < y.args.size() && i + x.c < ps.size(); i++)
        if (!ps[i + x.c].args && !ps[i + x.c].kwargs && Y(y.args[i]).k == K::TVar)
          if (const T t = DeclType(ps[i + x.c].d); !Bad(t) && !Open(t)) Unify(y.args[i], t, env, depth + 1);
    }
    Unify(y.args.back(), ret, env, depth + 1);
    return;
  }
  if (y.k == K::Named) {
    if (x.k == K::Named && x.a == y.a)
      for (size_t i = 0; i < y.args.size() && i < x.args.size(); i++) Unify(y.args[i], x.args[i], env, depth + 1);
    return;
  }
  if (y.k != K::Inst) return;
  const DH cp = ClassOf(p);
  if (x.k == K::Cls && x.a != kNone && !Protocol(cp)) return;
  T c = AsClass(a);
  if (x.k == K::Cls && Protocol(cp)) c = 0;
  if (c && Y(c).k == K::Inst)
    if (const T b = Base(c, cp)) {
      const Ty bt = Y(b);
      for (size_t i = 0; i < y.args.size() && i < bt.args.size(); i++) Unify(y.args[i], bt.args[i], env, depth + 1);
      return;
    }
  if (!Protocol(cp)) return;
  // by what the methods give
  const Env pe = ClassEnv(p);
  int n = 0;
  const auto unit = I(cp).u;
  for (DeclId k : I(cp).Kids(cp.id & ~kBody)) {
    const Decl& q = unit->decls[k];
    if (q.kind != DeclKind::Method || n++ > 3) continue;
    const string name = unit->atoms[q.name];
    const T want = Subst(Returns({cp.f, k | (cp.id & kBody)}), pe);
    if (!Open(want)) continue;
    const T have = name == "__call__" && x.k == K::Cls ? CallNoArgs(a) : Method(a, name.c_str());
    if (!Bad(have)) Unify(want, have, env, depth + 1);
  }
}

}  // namespace lang::py
