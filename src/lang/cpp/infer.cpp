// C / C++ resolver: what expressions are and what the names in them stand for; overloads (see binder.h).
#include "binder.h"

namespace lang::cpp {

static const uint32_t kStd = Inside(kGlobal, "std");

sv Binder::OpText(EH e) {
  const Expr& x = E(e);
  const auto& ex = files[e.f].body->u->exprs;
  const sv t = Text(e.f);
  uint32_t a = x.a ? ex[x.a].span.end() : x.span.pos, b = x.b ? ex[x.b].span.pos : x.span.end();
  if (x.kind == ExprKind::Unary || x.kind == ExprKind::Element) {
    if (x.a && ex[x.a].span.pos > x.span.pos) a = x.span.pos, b = ex[x.a].span.pos;
    else b = x.span.end();
  }
  if (b > t.size() || a >= b) return {};
  sv s = t.substr(a, b - a);
  // brackets around the operands and comments are not part of the expressions
  static constexpr sv kChars = "+-*/%&|^<>=!~,";
  size_t i = 0;
  while (i < s.size() && kChars.find(s[i]) == sv::npos) i++;
  if (s.substr(i, 2) == "/*" || s.substr(i, 2) == "//") return {};
  size_t z = i;
  while (z < s.size() && kChars.find(s[z]) != sv::npos) z++;
  return s.substr(i, z - i);
}

// ---------------------------------------------------------------- literals
static T NumberType(Binder& b, sv s) {
  bool u = false;
  int l = 0;
  const bool hex = s.size() > 1 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
  const bool flt = !hex && s.find_first_of(".eEfF") != s.npos;
  size_t n = s.size();
  while (n && (s[n - 1] == 'u' || s[n - 1] == 'U' || s[n - 1] == 'l' || s[n - 1] == 'L' || s[n - 1] == 'z' || s[n - 1] == 'Z')) {
    n--;
    if (s[n] == 'u' || s[n] == 'U') u = true;
    else l += s[n] == 'z' || s[n] == 'Z' ? 2 : 1;
  }
  if (flt) {
    if (s.ends_with('f') || s.ends_with('F')) return b.Prim("float");
    return b.Prim(l ? "long double" : "double");
  }
  if (s.ends_with("i64")) l = 2;
  if (!l && !u) {
    const unsigned long long v = strtoull(string(s).c_str(), nullptr, 0);
    if (v > 0x7FFFFFFFull) return b.Prim(hex && v <= 0xFFFFFFFFull ? "unsigned int" : v >> 63 ? "unsigned long long" : "long long");
  }
  const string p = l > 1 ? "long long" : l ? "long" : "int";
  return b.Prim(u ? "unsigned " + p : p);
}

static T CharType(Binder& b, sv s) {
  return b.Prim(s.starts_with("L") ? "wchar_t" : s.starts_with("u8") ? "char8_t" : s.starts_with("u") ? "char16_t" : s.starts_with("U") ? "char32_t" : "char");
}

T Binder::LiteralType(EH e) {
  const Expr& x = E(e);
  const sv s = Cut(Text(e.f), x.span.pos, x.span.len);
  switch (x.lit) {
    case Lit::Number:
      if (s.starts_with("sizeof") || s.starts_with("alignof") || s.starts_with("_") || x.a || x.type) return Prim("unsigned long long");
      return NumberType(*this, s);
    case Lit::String: {
      for (sv suffix : {"\"s", "\"sv"})
        if (s.ends_with(suffix)) {
          const Found& f = InSpace(e.f, kStd, suffix == "\"s" ? (CharType(*this, s) == Prim("wchar_t") ? "wstring" : "string")
                                                              : (CharType(*this, s) == Prim("wchar_t") ? "wstring_view" : "string_view"), false);
          return f.v.empty() ? 0 : TypeOfFound(f, {}, 0);
        }
      return ArrOf(Const(CharType(*this, s)));
    }
    case Lit::Char: return CharType(*this, s);
    case Lit::Bool: return Prim("bool");
    case Lit::Null: {
      Ty y;
      y.k = K::Null;
      return New(std::move(y));
    }
    default: return 0;
  }
}

T Binder::MacroType(DH m, bool called) {
  static thread_local int depth = 0;
  if (depth > 6) return 0;
  struct In {
    In() { depth++; }
    ~In() { depth--; }
  } in;
  const Decl x = D(m);
  sv s = Text(m.f);
  if (x.body.end() > s.size()) return 0;
  s = s.substr(x.body.pos, x.body.len);
  auto trim = [&] {
    while (!s.empty() && (unsigned char)s.front() <= ' ') s.remove_prefix(1);
    while (!s.empty() && (unsigned char)s.back() <= ' ') s.remove_suffix(1);
  };
  auto ident = [](sv t) {
    size_t n = 0;
    while (n < t.size() && (isalnum((unsigned char)t[n]) || t[n] == '_')) n++;
    return n && !isdigit((unsigned char)t[0]) ? t.substr(0, n) : sv();
  };
  auto close = [](sv t) {  // the partner of the bracket it begins with
    int open = 0;
    for (size_t i = 0; i < t.size(); i++) {
      open += t[i] == '(' ? 1 : t[i] == ')' ? -1 : 0;
      if (!open) return i;
    }
    return sv::npos;
  };
  trim();
  while (s.size() > 2 && s[0] == '(' && close(s) == s.size() - 1) s = s.substr(1, s.size() - 2), trim();
  if (s.empty()) return 0;
  if (isdigit((unsigned char)s[0]) && std::all_of(s.begin(), s.end(), [](char c) { return isalnum((unsigned char)c) || c == '.' || c == '\''; })) return NumberType(*this, s);
  if (s[0] == '"' || s.starts_with("L\"")) return ArrOf(Const(CharType(*this, s)));
  if (s[0] == '\'' || s.starts_with("L'")) return CharType(*this, s);
  if (s[0] == '-' && s.size() > 1 && isdigit((unsigned char)s[1])) return NumberType(*this, s.substr(1));
  auto named = [&](sv n, bool call) -> T {
    const Found& k = Macro(home, n);
    if (!k.v.empty()) return MacroType(k.v[0].d, call);
    const Found& f = InSpace(home, kGlobal, n, false);
    if (f.v.empty()) return 0;
    if (call && IsFn(D(f.v[0].d).kind)) {
      T r = 0;
      for (auto& v : f.v) {
        const T t = ReturnType(v.d, 0);
        if (r && t != r) return 0;
        r = t;
      }
      return r;
    }
    return DeclType(f.v[0]);
  };
  if (s[0] == '(') {  // (T)x
    const size_t z = close(s);
    if (z == s.npos || z + 1 >= s.size()) return 0;
    sv t = s.substr(1, z - 1);
    const sv n = ident(t);
    if (n.empty()) return 0;
    const Found& f = InSpace(home, kGlobal, n, false);
    T r = 0;
    if (!f.v.empty() && IsType(D(f.v[0].d).kind)) r = TypeOfFound(f, {}, 0);
    else if (n == "int" || n == "long" || n == "unsigned" || n == "char" || n == "void" || n == "short") r = Prim(n);
    t.remove_prefix(n.size());
    for (char c : t) {
      if (c == '*') r = PtrTo(r);
      else if (c != ' ') return 0;
    }
    return r;
  }
  const sv n = ident(s);
  if (n.empty()) return 0;
  if (n.size() == s.size()) return named(n, called);
  if (called && s[n.size()] == '(' && close(s.substr(n.size())) == s.size() - n.size() - 1) return named(n, true);
  return 0;
}

// ---------------------------------------------------------------- names
T Binder::ThisType(uint32_t f, uint32_t pos) {
  const Info* i = Body(f);
  if (!i) return 0;
  const uint32_t bit = files[f].same ? 0 : kBody;
  const DeclId s = i->ScopeAt(pos);
  bool constant = false;
  for (DH d = s == kNone ? DH() : DH{f, s | bit}; d; d = Parent(d)) {
    const Decl& x = D(d);
    if (IsClassKind(x.kind)) return PtrTo(constant ? Const(Self(ClassDef(Canon(d)))) : Self(ClassDef(Canon(d))));
    if (IsFn(x.kind)) {
      constant |= (x.flags & F_Readonly) != 0;
      if (Outside(d)) {
        const DH c = QualifierClass(d);
        return c ? PtrTo(constant ? Const(Self(c)) : Self(c)) : 0;
      }
    }
  }
  return 0;
}

Binder::Bound Binder::BindName(EH e) {
  Bound r;
  if (!e || Deep() || Stop()) return r;
  const Expr x = E(e);
  const uint32_t bit = files[e.f].same ? 0 : kBody;
  const string name(Str(e, x.name));
  const EH up = Up(e);
  const bool scope = up && E(up).kind == ExprKind::Member && E(up).op == Op::Range && E(up).a == e.id;
  const int flags = scope ? L_Space : 0;
  auto types = [&] { r.type = !r.f.v.empty() && IsType(D(r.f.v[0].d).kind); };
  if (x.kind == ExprKind::NamedArg) {
    if (up && E(up).kind == ExprKind::Call) r.obj = TypeOf(up);  // X{.a = 1}
    else if (up && E(up).kind == ExprKind::New) r.obj = TypeOfNode({e.f, E(up).type | bit});
    if (!r.obj && up) r.obj = NoRef(Expected(up));
    r.f = Member(r.obj, name);
    return r;
  }
  if (x.kind == ExprKind::Name) {
    if (x.op == Op::Range || x.nameSpan.pos >= x.span.pos + 5) {
      sv t = Cut(Text(e.f), x.span.pos, x.nameSpan.pos - x.span.pos);
      uint32_t s = t.starts_with("::") || t.starts_with("_CSTD") ? kGlobal : 0;
      if (t.starts_with("_STD")) s = kStd;
      if (t.starts_with("_CHRONO")) s = Inside(kStd, "chrono");
      if (t.starts_with("_RANGES")) s = Inside(kStd, "ranges");
      if (s) {
        r.f = In(e.f, s, name);
        if (!r.f && s == kGlobal) r.f = Macro(e.f, name);
        Clean(r.f, flags);
        return types(), r;
      }
    }
    if (up && E(up).kind == ExprKind::Call && E(up).a != e.id && E({e.f, E(up).a}).kind == ExprKind::Name) {  // offsetof(X, a)
      const sv fn = Str(e, E({e.f, E(up).a}).name);
      const uint32_t n = fn == "offsetof" || fn == "FIELD_OFFSET" ? 1 : fn == "CONTAINING_RECORD" ? 2 : 0;
      const Expr c = E(up);
      if (n && c.args.count == n + 1 && files[e.f].body->u->lists[c.args.first + n] == e.id) {
        const EH a{e.f, files[e.f].body->u->lists[c.args.first + n - 1]};
        const Bound b = BindName(a);
        r.obj = b.type ? TypeOfFound(b.f, {}, 0) : E(a).kind == ExprKind::Typeof ? TypeOfNode({e.f, E(a).type | bit}) : 0;
        r.f = Member(r.obj, name);
        return r;
      }
    }
    int more = flags;
    if (up && E(up).kind == ExprKind::Assign && E(up).a == e.id && !files[e.f].body->owner[up.id]) {  // A::A() : x(1)
      const DeclId s = files[e.f].body->ScopeAt(x.nameSpan.pos);
      if (s != kNone) {
        const Decl& d = files[e.f].body->u->decls[s];
        if (d.kind == DeclKind::Constructor && x.nameSpan.pos > d.nameSpan.pos && (!d.body.len || x.nameSpan.pos < d.body.pos)) more |= L_Members;
      }
    }
    r.f = Lookup(e.f, bit, x.nameSpan.pos, name, more);
    if (more & L_Members && !r.f) r.f = Lookup(e.f, bit, x.nameSpan.pos, name, L_NoLocals | L_Type);
    const bool close = std::any_of(r.f.v.begin(), r.f.v.end(), [&](const Mem& m) {
      return m.in || D(m.d).flags & F_Local || D(m.d).kind == DeclKind::Param || D(m.d).kind == DeclKind::TypeParam;
    });
    if (!close) {
      const Found& m = Macro(e.f, name);
      if (!m.v.empty()) {
        const bool called = up && E(up).kind == ExprKind::Call && E(up).a == e.id;
        std::vector<Mem> v;
        for (auto& k : m.v) {
          const Decl& d = D(k.d);
          const bool function = d.body.pos > d.nameSpan.end() && Cut(Text(k.d.f), d.nameSpan.end(), 1) == "(";
          if (called || !function || !r.f) v.push_back(k);
        }
        if (!v.empty()) {
          if (e.f == home) MacroAt(v, x.nameSpan.pos);
          r.f = {};
          r.f.v = std::move(v);
          return r;
        }
      }
    }
    return types(), r;
  }
  if (x.kind != ExprKind::Member) return r;
  if (x.op == Op::Range) {
    const Expr l = E({e.f, x.a});
    T t = 0;
    if (l.kind == ExprKind::Name || l.kind == ExprKind::Member) {
      const Bound b = BindName({e.f, x.a});
      if (b.f.space) {
        r.f = InSpace(e.f, b.f.space, name);
        std::vector<uint32_t> more;
        if (!r.f || r.f.remote) {
          UsingSpaces(e.f, b.f.space, e.f, bit, 0, more);
          for (uint32_t s : more)
            if (const Found& g = InSpace(e.f, s, name, false)) {
              if (r.f.remote) r.f = {};
              AddFound(r.f, g);
            }
        }
        if (!r.f) r.f = In(e.f, b.f.space, name);
        Clean(r.f, flags);
        return types(), r;
      }
      if (!b.f.v.empty()) {
        std::vector<T> args;
        for (uint32_t i = 0; i < l.targs.count; i++) args.push_back(TypeOfNode({e.f, files[e.f].body->u->lists[l.targs.first + i] | bit}));
        if (l.targs.count) t = TypeOfFound(b.f, {}, 0, &args, true);
        else t = TypeOfFound(b.f, {}, 0);
        if (!l.targs.count && Y(t).k == K::Class && !TypeParams(Y(t).d).empty()) {  // the class around it
          for (T s = NoRef(PointeeOf(ThisType(e.f, x.span.pos))); s; s = 0)
            if (Y(s).k == K::Class && Y(s).d == Y(t).d) t = s;
        }
      } else if (b.f.type) {
        t = b.f.type;
      }
    } else {
      t = TypeOf({e.f, x.a});
    }
    r.obj = Bare(NoRef(t));
    r.f = Member(r.obj, name, 0);
    Clean(r.f, flags);
    return types(), r;
  }
  if (x.nameSpan.empty()) return r;
  T t = TypeOf({e.f, x.a});
  if (x.op == Op::Other) t = Arrow(t);
  r.obj = NoRef(t);
  if (!r.obj) {
    r.f.unsure = true;
    return r;
  }
  r.f = Member(r.obj, name);
  return types(), r;
}

// ---------------------------------------------------------------- conversions
static int NumRank(sv n) {  // 0: not a number
  static const std::unordered_map<sv, int> k{{"bool", 1}, {"char", 2}, {"signed char", 2}, {"unsigned char", 2}, {"char8_t", 2}, {"short", 3},
                                             {"unsigned short", 3}, {"wchar_t", 3}, {"char16_t", 3}, {"int", 4}, {"unsigned int", 4}, {"char32_t", 4},
                                             {"long", 5}, {"unsigned long", 5}, {"long long", 6}, {"unsigned long long", 6}, {"float", 7},
                                             {"double", 8}, {"long double", 9}};
  auto it = k.find(n);
  return it == k.end() ? 0 : it->second;
}

int Binder::Convert(T from, T to, bool user) {
  if (Deep()) return 1;
  const bool ref = Y(to).k == K::Ref;
  bool zero = false;
  if (Y(from).k == K::Prim && Y(from).a) zero = true, from = Prim("int");
  const T target = NoRef(to), source = NoRef(from);
  const Ty a = Y(source), b = Y(target);
  if (a.k == K::Unknown || b.k == K::Unknown || a.k == K::Dep || b.k == K::Dep || a.k == K::Param || b.k == K::Param) return 1;
  if (Bare(source) == Bare(target)) return !ref || (source & 1) == (target & 1) ? 10 : (target & 1) ? 9 : 0;
  auto name = [&](const Ty& y) { return sv(strs[y.name]); };
  const int na = a.k == K::Prim ? NumRank(name(a)) : 0, nb = b.k == K::Prim ? NumRank(name(b)) : 0;
  if (ref && !(target & 1) && (na || nb || a.k == K::Ptr) && b.k != K::Class) {
    if (a.k != K::Ptr && a.k != K::Prim) return 1;
    return a.k == b.k && a.k == K::Ptr && !Knows(a.a) ? 1 : 0;  // int& from long; (an rvalue reference looks the same: rare)
  }
  if (b.k == K::Class) {
    if (a.k == K::Class) {
      if (a.d == b.d) {
        std::vector<std::pair<DH, T>> none;
        return MatchAll(b.args, a.args, none, true) ? (Knows(source) && Knows(target) ? 0 : 1) : 0;
      }
      std::vector<T> todo{Bare(source)};
      bool open = false;
      for (size_t i = 0; i < todo.size() && i < 64; i++) {
        std::vector<T> bases;
        Bases(todo[i], bases);
        for (T t : bases) {
          if (!t) open = true;
          else if (Y(t).d == b.d) return ref && (source & 1) > (target & 1) ? 0 : 5;
          else todo.push_back(t);
        }
      }
      if (open) return 1;
    }
    if (!user) return 0;
    if (a.k == K::Init) return 3;
    if (IsStd(target, "function")) return a.k == K::Lambda || a.k == K::Fn || a.k == K::Null || a.k == K::Class || (a.k == K::Ptr && Y(a.a).k == K::Fn) ? 3 : 0;
    if (IsStd(target, "basic_string") || IsStd(target, "basic_string_view")) {  // (their constructors are templates over what converts)
      const T c = b.args.empty() ? 0 : b.args[0];
      if (a.k == K::Arr || a.k == K::Ptr) return !c || !a.a ? 1 : Bare(a.a) == Bare(c) ? 3 : 0;
      if (a.k == K::Class && (IsStd(source, "basic_string") || IsStd(source, "basic_string_view")))
        return IsStd(target, "basic_string_view") && !a.args.empty() && a.args[0] == c ? 3 : 0;
      if (a.k == K::Prim || a.k == K::Enum) return 0;
    }
    int best = 0;
    const Part p = PartOf(target);
    if (!Defines(p.d)) return 1;
    auto [i, e] = I(p.d).Named(p.d.id & ~kBody, D(p.d).name);
    for (; i != e; ++i) {
      const DH d = Same(p.d, i->d);
      if (D(d).kind != DeclKind::Constructor) continue;
      const Sig s = SigOf({d, target});
      if (s.ps.empty() || (s.ps.size() > 1 && !s.ps[1].optional && !s.ps[1].pack)) continue;
      const int c = Depends(s.ps[0].t) || s.ps[0].pack ? 1 : Convert(source, s.ps[0].t, false);
      best = std::max(best, c >= 4 ? 3 : c ? 1 : 0);
    }
    if (best == 3 || a.k != K::Class) return best;
  }
  if (a.k == K::Class) {
    if (!user) return 0;
    // operator bool() and the like
    std::vector<T> todo{Bare(source)};
    int best = 0;
    for (size_t i = 0; i < todo.size() && i < 64; i++) {
      const Part p = PartOf(todo[i]);
      if (!p.d || !Defines(p.d)) return 1;
      for (uint32_t k : I(p.d).Kids(p.d.id & ~kBody)) {
        const DH d = Same(p.d, k);
        if (D(d).kind != DeclKind::Operator || !(D(d).flags & F_Optional) || !Name(d).starts_with("operator ") || D(d).type == 0) continue;
        const int c = Convert(TypeOfNode(TypeNode(d), p.env), to, false);
        best = std::max(best, c >= 4 ? 3 : c ? 1 : 0);
      }
      Bases(todo[i], todo);
      for (T t : todo)
        if (!t) return 1;
    }
    return best;
  }
  if (b.k == K::MemPtr) {
    if (a.k == K::Null || zero) return 5;
    if (a.k != K::MemPtr) return 0;
    const int m = Bare(a.a) == Bare(b.a) ? 10 : Knows(a.a) && Knows(b.a) && !Depends(a.a) && !Depends(b.a) ? 0 : 1;
    return !m ? 0 : a.args[0] == b.args[0] ? m : Depends(b.args[0]) || !Knows(b.args[0]) ? 1 : std::min(m, Convert(b.args[0], a.args[0], false) ? 5 : 1);
  }
  if (a.k == K::MemPtr) return b.k == K::Prim && name(b) == "bool" ? 5 : 0;
  if (a.k == K::Init) return a.args.empty() || b.k == K::Arr ? 5 : a.args.size() > 1 ? 0 : std::min(5, Convert(a.args[0], to, user));
  if (na && nb) {
    if (name(b) == "bool") return 5;
    if (nb == 4 && name(b) == "int" && na < 4) return 7;
    if (name(a) == "float" && name(b) == "double") return 7;
    return 5;
  }
  if (a.k == K::Enum) {
    const bool scoped = D(a.d).flags & F_Sealed;
    return nb && !scoped ? (name(b) == "int" || name(b) == "unsigned int" ? 7 : 5) : 0;
  }
  if (b.k == K::Enum) return set->cfg->c && na ? 5 : 0;
  if (a.k == K::Arr && b.k == K::Arr) return 1;
  if (b.k == K::Ptr) {
    if (a.k == K::Null) return 5;
    if (a.k == K::Lambda) return Y(b.a).k == K::Fn ? 3 : 0;
    if (a.k == K::Fn) return Y(b.a).k == K::Fn ? 9 : 0;
    if (na) return zero ? 5 : 0;
    if (a.k != K::Ptr && a.k != K::Arr) return 0;
    const T x = a.a, y = b.a;
    if ((x & 1) && !(y & 1)) return 0;
    if (!x || !y) return 1;
    if (Bare(x) == Bare(y)) return x == y ? 10 : 9;
    if (Bare(y) == Prim("void")) return 4;
    if (Bare(x) == Prim("void")) return set->cfg->c ? 5 : 0;
    if (Y(x).k == K::Class && Y(y).k == K::Class) {
      const int c = Convert(Bare(x), Bare(y), false);
      return c >= 4 && c < 10 ? 5 : c == 10 ? 9 : c;
    }
    if (!Knows(x) || !Knows(y) || Depends(x) || Depends(y)) return 1;
    return set->cfg->c ? 2 : 0;
  }
  if (a.k == K::Ptr || a.k == K::Arr) return b.k == K::Prim && name(b) == "bool" ? 5 : 0;
  if (a.k == K::Null) return b.k == K::Prim && name(b) == "bool" ? 5 : 0;
  if (a.k == K::Lambda) return 0;
  return 1;
}

// ---------------------------------------------------------------- calls
Sig Binder::SigOf(Mem m, Env env) {
  Sig s;
  const Env in = EnvIn(m.in);
  const Info& i = I(m.d);
  for (uint32_t k : i.Kids(m.d.id & ~kBody)) {
    const Decl& p = i.u->decls[k];
    if (p.kind != DeclKind::Param) continue;
    if (p.flags & F_Rest && p.flags & F_Implicit) {
      s.variadic = true;
      continue;
    }
    Sig::Par x;
    x.d = Canon(Same(m.d, k));
    x.optional = p.flags & F_Optional, x.pack = p.flags & F_Rest;
    x.t = p.type ? TypeOfNode(TypeNode(x.d), in) : 0;
    if (Y(x.t).k == K::Arr) x.t = PtrTo(Y(x.t).a);
    if (env) x.t = Subst(x.t, env);
    s.ps.push_back(x);
  }
  if (s.ps.size() == 1 && Y(s.ps[0].t).k == K::Prim && strs[Y(s.ps[0].t).name] == "void") s.ps.clear();
  return s;
}

T Binder::ReturnType(DH fn, Env env) {
  if (!fn || Deep() || Stop()) return 0;
  const Decl x = D(fn);
  if (x.kind == DeclKind::Constructor) {
    const DH c = ClassAround(fn);
    return c ? Subst(Self(c), env) : 0;
  }
  if (x.type) return TypeOfNode(TypeNode(fn), env);
  if (x.kind == DeclKind::Destructor) return Prim("void");
  auto key = std::pair<uint64_t, uint64_t>{fn.key(), 0};
  T t = 0;
  if (auto it = returns_.find(key); it != returns_.end()) {
    t = it->second;
  } else {
    Busy b(busyRet_, fn.key());
    if (!b.ok) return 0;
    // C++20's "bool operator==(const X&) const = default" and "auto operator<=>"
    const DH d = ToBody(fn);
    if (d) {
      const List l = D(d).returns;
      if (!l.count && D(d).body.len && D(d).kind != DeclKind::Operator) t = Prim("void");
      for (uint32_t i = 0; i < l.count && !t; i++) t = Decay(TypeOf({d.f, I(d).u->lists[l.first + i]}));
    }
    if (!stopped) returns_[key] = t;
  }
  return Subst(t, env);
}

std::vector<Mem> Binder::Pick(std::vector<Mem> group, const std::vector<T>& args, const std::vector<T>& targs, T obj, T* ret, bool* settled, bool open) {
  struct Cand {
    Mem m;
    std::vector<int> rank;
    std::vector<T> want;
    std::vector<bool> base;  // taken by a base of the argument, if at all: worse than its own class
    T ret = 0;
    int shape = 0;  // parameters that say more than T: X<T>, T*, T (&)[N]
    bool tmpl = false, constant = false;
  };
  std::vector<Cand> all;
  if (settled) *settled = false;
  for (auto& m : group) {
    if (Stop()) return {};
    Cand c;
    c.m = m;
    const Decl x = D(m.d);
    Sig s = SigOf(m);
    size_t need = 0;
    bool pack = false;
    for (auto& p : s.ps) need += !p.optional && !p.pack, pack |= p.pack;
    if ((args.size() < need && !open) || (args.size() > s.ps.size() && !pack && !s.variadic)) continue;
    std::vector<std::pair<DH, T>> bound;
    std::vector<DH> own;
    if (IsFn(x.kind))
      for (DH p : TypeParams(m.d))
        if (DH k = CanonParam(p); k == p) own.push_back(p);
    c.tmpl = !own.empty();
    if (targs.size() > own.size() && (own.empty() || !(D(own.back()).flags & F_Rest))) continue;
    bool kinds = true;  // get<P>(x) is not get<size_t N>
    for (size_t i = 0; i < targs.size() && i < own.size(); i++) {
      if (targs[i] && Knows(targs[i]) && Y(targs[i]).k != K::Param && Y(targs[i]).k != K::Dep && (Y(targs[i]).k == K::Val) != ((D(own[i]).flags & F_Const) != 0)) kinds = false;
      if (D(own[i]).flags & F_Rest) {
        Ty y;
        y.k = K::Pack, y.args.assign(targs.begin() + i, targs.end());
        bound.push_back({own[i], New(std::move(y))});
        break;
      }
      bound.push_back({own[i], targs[i]});
    }
    if (!kinds) continue;
    c.constant = x.flags & F_Readonly;
    const bool member = m.in && !(x.flags & F_Static) && x.kind != DeclKind::Constructor;
    bool ok = !(member && (obj & 1) && !c.constant);
    for (size_t i = 0; i < args.size() && ok; i++) {
      if (i >= s.ps.size() && !(pack && !s.ps.empty())) {
        c.rank.push_back(2), c.want.push_back(0);
        continue;
      }
      const auto& p = s.ps[std::min(i, s.ps.size() - 1)];
      int r = 1;
      const T own1 = NoRef(p.t), own2 = NoRef(args[i]);
      c.base.resize(i + 1);
      c.base[i] = Y(own1).k == K::Class && Y(own2).k == K::Class && !(Y(own1).d == Y(own2).d);
      if (p.pack) {
        r = args[i] ? 8 : 1;
      } else if (c.tmpl && Depends(p.t)) {
        const T pt = Y(p.t).k == K::Ref ? NoRef(p.t) : p.t;
        const T at = Y(p.t).k == K::Ref ? NoRef(args[i]) : Decay(args[i]);
        if (!at || Y(at).k == K::Init) {
          r = 1;
        } else {
          r = Match(pt, at, bound, true);
          if (!r && Y(pt).k != K::Ptr && Y(pt).k != K::Class && !(Y(pt).k == K::Arr && Y(at).k == K::Class)) r = 1;
          if (!r && Y(pt).k == K::Class && Y(at).k == K::Class) r = 0;
          if (r == 2) r = Y(p.t).k == K::Ref && pt & 1 && !(at & 1) ? 9 : Y(pt).k == K::Ptr && Y(at).k == K::Ptr && Y(pt).a & 1 && !(Y(at).a & 1) ? 9 : 10;
          if (Y(pt).k != K::Param) c.shape++;
        }
      } else {
        r = Convert(args[i], p.t);
      }
      if (!r) ok = false;
      c.rank.push_back(r), c.want.push_back(p.pack ? 0 : p.t);
    }
    if (!ok) continue;
    if (ret) {
      Env env = EnvIn(m.in);
      if (c.tmpl) {
        std::vector<std::pair<DH, T>> now = bound;
        for (DH p : own) {
          if (std::any_of(now.begin(), now.end(), [&](auto& b) { return b.first == p; })) continue;
          T t = 0;
          if (D(p).flags & F_Rest && D(p).kind == DeclKind::TypeParam) {
            Ty y;
            y.k = K::Pack;
            for (size_t i = 0; i < s.ps.size(); i++)
              if (s.ps[i].pack && Y(NoRef(s.ps[i].t)).k == K::Param && Y(NoRef(s.ps[i].t)).d == p)
                for (size_t k = i; k < args.size(); k++) y.args.push_back(Bare(NoRef(args[k])));
            t = New(std::move(y));
          } else if (D(p).flags & F_Optional && D(p).type && !(D(p).flags & F_Const)) {
            t = TypeOfNode(TypeNode(p), Bind(env, now));
          }
          now.push_back({p, t ? t : tNothing()});
        }
        for (auto& b : now)
          if (!b.second) b.second = tNothing();
        env = Bind(env, now);
      }
      c.ret = ReturnType(m.d, env);
    }
    all.push_back(std::move(c));
  }
  if (all.empty()) return {};
  // Which one is not worse in anything and better in something? What is not known of an argument only counts when both ask
  // for the same there.
  auto better = [&](const Cand& a, const Cand& b) {
    bool more = false;
    for (size_t i = 0; i < args.size(); i++) {
      const int x = a.rank[i], y = b.rank[i];
      if (x == 1 || y == 1) {
        if (x >= 9 && b.base.size() > i && b.base[i]) {
          more = true;
          continue;
        }
        if (a.want[i] != b.want[i]) return false;
        continue;
      }
      if (x < y) return false;
      more |= x > y;
    }
    if (more) return true;
    if (a.tmpl != b.tmpl) return !a.tmpl;
    if (a.tmpl && a.shape != b.shape) return a.shape > b.shape;
    if (obj && a.constant != b.constant && a.m.in && b.m.in) return !a.constant;
    return false;
  };
  std::vector<Cand*> best;
  for (auto& a : all)
    if (std::none_of(all.begin(), all.end(), [&](auto& b) { return &a != &b && better(b, a) && !better(a, b); })) best.push_back(&a);
  std::vector<Mem> out;
  for (auto* c : best) out.push_back(c->m);
  if (ret) {
    auto same = [&](bool constant) {
      T r = 0;
      bool first = true;
      for (auto* c : best) {
        if (c->constant && !constant) continue;
        if (!first && c->ret != r) return 0u;
        r = c->ret, first = false;
      }
      return r;
    };
    *ret = same(true);
    if (!*ret && obj && !(obj & 1)) *ret = same(false);  // find() and find() const
  }
  if (settled) {
    *settled = true;
    for (size_t i = 1; i < out.size() && *settled; i++) *settled = i < 12 && SameSignature(out[0].d, out[i].d);
    if (group.size() > 1 && *settled)
      for (size_t i = 0; i < args.size(); i++)
        if (best[0]->rank[i] == 1 && all.size() > out.size()) *settled = *settled;
  }
  return out;
}

T Binder::CallValue(T t, const std::vector<T>& args, std::vector<Mem>* which) {
  t = NoRef(t);
  const Ty y = Y(t);
  if (y.k == K::Ptr || y.k == K::Fn) {
    const Ty& f = y.k == K::Fn ? y : Y(y.a);
    return f.k == K::Fn ? f.a : 0;
  }
  if (y.k == K::Lambda) return ReturnType(y.d, 0);
  if (y.k != K::Class) return 0;
  if (IsStd(t, "function") || IsStd(t, "move_only_function") || IsStd(t, "packaged_task"))
    return !y.args.empty() && Y(y.args[0]).k == K::Fn ? Y(y.args[0]).a : 0;
  const Found f = Member(t, "operator()");
  T r = 0;
  const auto v = Pick(f.v, args, {}, t, &r, nullptr);
  if (which) *which = v;
  return r;
}

T Binder::ArgType(EH e) {
  const T t = TypeOf(e);
  if (t != Prim("int")) return t;
  const Expr& x = E(e);
  bool zero = x.kind == ExprKind::Literal && Cut(Text(e.f), x.span.pos, x.span.len) == "0";
  if (x.kind == ExprKind::Name) {
    const Bound b = BindName(e);
    zero = !b.f.v.empty() && D(b.f.v[0].d).kind == DeclKind::Macro;  // NULL
  }
  if (!zero) return t;
  Ty y = Y(t);
  y.a = 1;
  return New(std::move(y));
}

const Binder::Call& Binder::BindCall(EH e) {
  if (auto it = calls_.find(e.key()); it != calls_.end()) return it->second;
  static const Call none;
  Busy busy(busyExpr_, e.key() | 1ull << 63);
  if (!busy.ok || Stop()) return none;
  Call c;
  const Expr x = E(e);
  const Unit& u = *files[e.f].body->u;
  const uint32_t bit = files[e.f].same ? 0 : kBody;
  bool spread = false;
  for (uint32_t i = 0; i < x.args.count; i++) {
    const EH a{e.f, u.lists[x.args.first + i]};
    if (E(a).kind == ExprKind::NamedArg) continue;
    spread |= E(a).kind == ExprKind::Spread;
    c.args.push_back(ArgType(a));
  }
  const EH callee{e.f, x.a};
  const Expr y = E(callee);
  if (y.kind != ExprKind::Name && y.kind != ExprKind::Member) {
    c.ret = CallValue(TypeOf(callee), c.args, &c.v);
    return calls_[e.key()] = std::move(c);
  }
  Bound b = BindName(callee);
  std::vector<T> targs;
  for (uint32_t i = 0; i < y.targs.count; i++) targs.push_back(TypeOfNode({e.f, u.lists[y.targs.first + i] | bit}));
  std::vector<Mem> group;
  for (auto& m : b.f.v)
    if (IsFn(D(m.d).kind)) group.push_back(m);
  const bool names = group.size() == b.f.v.size();
  const bool member = std::any_of(group.begin(), group.end(), [](auto& m) { return m.in != 0; });
  if (names && !member && y.kind == ExprKind::Name && y.op != Op::Range && !set->cfg->c) {
    std::vector<uint32_t> spaces;
    for (T a : c.args) Associated(a, spaces);
    // (std::move and swap are declared in many files: only when nothing else is there)
    for (uint32_t s : spaces) {
      if (s == kStd && !group.empty()) continue;
      for (auto& m : InSpace(e.f, s, Str(callee, y.name), false).v)
        if (IsFn(D(m.d).kind) && std::none_of(group.begin(), group.end(), [&](auto& g) { return g.d == m.d; })) group.push_back(m);
    }
  }
  if (group.empty()) {
    if (b.type || b.f.type) {
      std::vector<Mem> one = b.f.v;
      c.made = TypeOfFound(b.f, {}, 0, &targs, !targs.empty());
      if (c.made && Y(c.made).k == K::Class && targs.empty() && !TypeParams(Y(c.made).d).empty()) c.made = Deduced(c.made, c.args);
      c.v = std::move(one), c.ret = c.made, c.settled = true;
    } else if (!b.f.v.empty() && D(b.f.v[0].d).kind == DeclKind::Macro) {
      c.v = b.f.v, c.settled = b.f.v.size() == 1;
      c.ret = MacroType(b.f.v[0].d, true);
    } else if (!b.f.v.empty()) {
      c.v = b.f.v, c.settled = b.f.v.size() == 1;
      c.ret = CallValue(TypeOf(callee), c.args, nullptr);
    }
    return calls_[e.key()] = std::move(c);
  }
  T obj = b.obj;
  if (y.kind == ExprKind::Name || y.op == Op::Range) {
    const T self = member ? ThisType(e.f, y.nameSpan.pos) : 0;
    obj = self ? Y(self).a : 0;
  }
  if (spread) {
    c.v = group;
    if (group.size() == 1) c.ret = ReturnType(group[0].d, EnvIn(group[0].in)), c.settled = true;
  } else {
    c.v = Pick(group, c.args, targs, obj, &c.ret, &c.settled);
    if (c.v.empty()) {  // none can take them, as far as that is seen here
      c.v = group, c.settled = false;
      // (more: also the ones that take what is there and want further arguments: "std::max(1, " is not all there yet)
      std::vector<Mem> fit, more;
      for (auto& m : group) {
        const Sig s = SigOf(m);
        size_t need = 0;
        bool pack = s.variadic;
        for (auto& p : s.ps) need += !p.optional && !p.pack, pack |= p.pack;
        if (c.args.size() > s.ps.size() && !pack) continue;
        if (c.args.size() >= need) fit.push_back(m), more.push_back(m);
        else if (!Pick({m}, c.args, targs, obj, nullptr, nullptr, true).empty()) more.push_back(m);
      }
      if (!fit.empty()) c.v = fit;
      c.ret = ReturnType(c.v[0].d, EnvIn(c.v[0].in));
      for (auto& m : c.v)
        if (ReturnType(m.d, EnvIn(m.in)) != c.ret) {
          c.ret = 0;
          break;
        }
      if (Depends(c.ret)) c.ret = 0;
      if (!more.empty()) c.v = more;
    }
  }
  if (!c.ret && !c.v.empty() && c.v[0].in && InStd(c.v[0].d) && (Str(callee, y.name) == "emplace_back" || Str(callee, y.name) == "emplace_front"))
    if (const T t = Alias(c.v[0].in, "value_type")) c.ret = RefTo(t);  // (decltype(auto) there)
  if (IsStdCall(c.v)) c.ret = StdCall(Str(callee, y.name), c.args, targs, c.ret);
  if (stopped) return none;
  return calls_[e.key()] = std::move(c);
}

bool Binder::IsStdCall(const std::vector<Mem>& v) { return !v.empty() && !v[0].in && InStd(v[0].d); }

// Functions of the standard library whose results are written in ways that are not followed here.
T Binder::StdCall(sv n, const std::vector<T>& args, const std::vector<T>& targs, T ret) {
  if (n == "get" && targs.size() == 1 && args.size() == 1) {
    const T t = NoRef(args[0]);
    const Ty& y = Y(targs[0]);
    if (y.k != K::Val) return targs[0];
    return Component(t, strs[y.name]) | (t & 1);
  }
  if ((n == "move" || n == "as_const") && args.size() == 1) return NoRef(args[0]);
  if (n == "forward" && targs.size() == 1) return NoRef(targs[0]);
  if (n == "get_if" && targs.size() == 1 && Y(targs[0]).k != K::Val) return PtrTo(targs[0]);
  if ((n == "ref" || n == "cref") && args.size() == 1) {
    const Found& f = InSpace(home, kStd, "reference_wrapper", false);
    const std::vector<T> one{n == "cref" ? Const(NoRef(args[0])) : NoRef(args[0])};
    return f.v.empty() || !one[0] ? 0 : TypeOfFound(f, {}, 0, &one, true);
  }
  if (n == "async" && !args.empty()) {
    const T fn = args.size() > 1 && Y(NoRef(args[0])).k == K::Enum ? args[1] : args[0];
    const Found& f = InSpace(home, kStd, "future", false);
    const std::vector<T> one{Decay(CallValue(fn, {}, nullptr))};
    return f.v.empty() || !one[0] ? 0 : TypeOfFound(f, {}, 0, &one, true);
  }
  if (n == "make_unique" && targs.size() == 1) {
    const Found& f = InSpace(home, kStd, "unique_ptr", false);
    return f.v.empty() ? 0 : TypeOfFound(f, {}, 0, &targs, true);
  }
  if (ret || args.empty()) return ret;
  if ((n == "min" || n == "max" || n == "clamp") && Bare(NoRef(args[0])) == Bare(NoRef(args.back()))) return Bare(NoRef(args[0]));
  if ((n == "find" || n == "find_if" || n == "find_if_not" || n == "lower_bound" || n == "upper_bound" || n == "remove_if" || n == "remove" || n == "min_element" ||
       n == "max_element" || n == "next" || n == "prev" || n == "unique" || n == "partition" || n == "stable_partition"))
    return Bare(NoRef(args[0]));
  if (n == "exchange") return Bare(NoRef(args[0]));
  if ((n == "begin" || n == "end" || n == "data") && ElementOf(args[0])) return PtrTo(ElementOf(args[0]));
  return ret;
}

// std::pair(a, b), std::lock_guard l(mu): what the arguments say of the class.
T Binder::Deduced(T cls, const std::vector<T>& args) {
  const Ty y = Y(cls);
  if (y.k != K::Class || args.empty()) return cls;
  const std::vector<DH> ps = TypeParams(y.d);
  T r = 0;
  auto [i, e] = I(y.d).Named(y.d.id & ~kBody, D(y.d).name);
  for (; i != e; ++i) {
    const DH d = Same(y.d, i->d);
    if (D(d).kind != DeclKind::Constructor) continue;
    const Sig s = SigOf({d});
    if (s.ps.size() < args.size()) continue;
    if (s.ps.size() > args.size() && !s.ps[args.size()].optional) continue;
    std::vector<std::pair<DH, T>> bound;
    bool ok = true;
    for (size_t k = 0; k < args.size() && ok; k++) ok = !Depends(s.ps[k].t) || Match(NoRef(s.ps[k].t), Decay(args[k]), bound, true) == 2;
    if (!ok) continue;
    std::vector<T> given;
    for (DH p : ps) {
      auto b = std::find_if(bound.begin(), bound.end(), [&](auto& x) { return x.first == p; });
      if (b == bound.end()) break;
      given.push_back(b->second);
    }
    if (given.empty()) continue;
    const T t = TypeFrom(y.d, given, true, y.env);
    if (r && r != t) return cls;
    r = t;
  }
  return r ? r : cls;
}

// ---------------------------------------------------------------- operators
T Binder::OperatorType(EH e, sv name, T a, T b, std::vector<Mem>* which) {
  auto user = [&](T t) { return Y(NoRef(t)).k == K::Class || Y(NoRef(t)).k == K::Enum; };
  if (!user(a) && !user(b)) return 0;
  std::vector<Mem> group;
  T r = 0;
  if (Y(NoRef(a)).k == K::Class) {
    const Found f = Member(NoRef(a), name);
    std::vector<T> args;
    if (b) args.push_back(b);
    const auto v = Pick(f.v, args, {}, NoRef(a), &r, nullptr);
    if (!v.empty()) {
      if (which) *which = v;
      return r;
    }
  }
  std::vector<uint32_t> spaces;
  Associated(a, spaces), Associated(b, spaces);
  if (std::find(spaces.begin(), spaces.end(), kGlobal) == spaces.end()) spaces.push_back(kGlobal);
  // Beside the classes themselves, and in the workspace. (std has hundreds of them in all its files.)
  std::vector<uint32_t> at{e.f};
  for (T t : {a, b}) {
    std::vector<T> todo{Bare(NoRef(t))};
    for (size_t i = 0; i < todo.size() && i < 16; i++) {
      const Ty y = Y(todo[i]);
      if (y.k != K::Class && y.k != K::Enum) continue;
      if (std::find(at.begin(), at.end(), y.d.f) == at.end()) at.push_back(y.d.f);
      if (y.k == K::Class) Bases(todo[i], todo);
    }
  }
  for (uint32_t s : spaces) {
    Found f;
    const uint32_t h = Inside(s, name);
    std::vector<uint32_t> files2 = at;
    for (auto& [path, t] : View(e.f).files)
      if (t->own && t->Has(h)) {
        const uint32_t k = FileOf(path);
        if (std::find(files2.begin(), files2.end(), k) == files2.end()) files2.push_back(k);
      }
    for (uint32_t k : files2) FromFile(k, s, name, f);
    for (auto& m : f.v)
      if (IsFn(D(m.d).kind)) group.push_back(m);
  }
  std::vector<T> args{a};
  if (b) args.push_back(b);
  const auto v = Pick(group, args, {}, 0, &r, nullptr);
  if (which) *which = v;
  return r;
}

T Binder::Common(T a, T b) {
  a = NoRef(a), b = NoRef(b);
  if (Bare(a) == Bare(b)) return (a | b) & 1 ? Const(a) : a;
  const Ty &x = Y(a), &y = Y(b);
  if (x.k == K::Null || !a) return x.k == K::Null ? Decay(b) : 0;
  if (y.k == K::Null || !b) return y.k == K::Null ? Decay(a) : 0;
  const int m = x.k == K::Prim ? NumRank(strs[x.name]) : x.k == K::Enum ? 4 : 0, n = y.k == K::Prim ? NumRank(strs[y.name]) : y.k == K::Enum ? 4 : 0;
  if (m && n) {
    if (m <= 4 && n <= 4) return strs[x.name] == "unsigned int" || strs[y.name] == "unsigned int" ? Prim("unsigned int") : Prim("int");
    if (m == n) return strs[x.name].starts_with("unsigned") ? Bare(a) : Bare(b);
    return Bare(m > n ? a : b);
  }
  if (x.k == K::Ptr && y.k != K::Ptr && y.k != K::Arr) return y.k == K::Class ? 0 : a;
  if (y.k == K::Ptr && x.k != K::Ptr && x.k != K::Arr) return x.k == K::Class ? 0 : b;
  if (x.k == K::Arr && y.k == K::Arr) return Bare(x.a) == Bare(y.a) ? PtrTo(Const(x.a)) : 0;
  if ((x.k == K::Ptr || x.k == K::Arr) && (y.k == K::Ptr || y.k == K::Arr)) {
    if (Bare(x.a) == Bare(y.a)) return PtrTo(Const(x.a));
    if (Convert(a, b, false) >= 4) return Decay(b);
    return Convert(b, a, false) >= 4 ? Decay(a) : 0;
  }
  if (x.k == K::Class && Convert(b, a) >= 3 && Convert(a, b) < 3) return Bare(a);
  if (y.k == K::Class && Convert(a, b) >= 3 && Convert(b, a) < 3) return Bare(b);
  return 0;
}

// ---------------------------------------------------------------- what is expected at a place
T Binder::Expected(EH e) {
  if (!e || Deep() || Stop()) return 0;
  const Info& i = *files[e.f].body;
  const uint32_t o = i.owner[e.id], bit = files[e.f].same ? 0 : kBody;
  const uint32_t id = o & ~Info::Mask;
  if ((o & Info::Mask) == Info::Init) {
    const DH d = {e.f, id | bit};
    return D(d).type ? NoRef(DeclType({Canon(d)})) : 0;
  }
  if ((o & Info::Mask) == Info::Return) {
    const DH d = {e.f, id | bit};
    return D(d).type ? NoRef(ReturnType(d, 0)) : 0;
  }
  if ((o & Info::Mask) != Info::Child) return 0;
  const EH p{e.f, id};
  const Expr x = E(p);
  switch (x.kind) {
    case ExprKind::Cond: return Expected(p);
    case ExprKind::Cast: return TypeOfNode({e.f, x.type | bit});
    case ExprKind::NamedArg: {
      const Bound b = BindName(p);
      return b.f.v.size() == 1 ? NoRef(DeclType(b.f.v[0])) : 0;
    }
    case ExprKind::Assign: return x.b == e.id ? NoRef(TypeOf({e.f, x.a})) : 0;
    case ExprKind::Array:
    case ExprKind::Other: {
      T t = Expected(p);
      if (!t) return 0;
      if (Y(t).k == K::Arr) return Y(t).a;
      if (Y(t).k != K::Class) return 0;
      if (InStd(Y(t).d) && !IsStd(t, "pair") && !IsStd(t, "tuple") && !IsStd(t, "optional") && !IsStd(t, "array")) return Alias(t, "value_type");
      uint32_t n = 0;
      while (n < x.args.count && i.u->lists[x.args.first + n] != e.id) n++;
      if (x.kind == ExprKind::Other) {  // T x(a, { b })
        const T c = CtorParam(t, x.args.count, n);
        return c;
      }
      const T c = Component(t, std::to_string(n));
      return c ? NoRef(c) : CtorParam(t, x.args.count, n);
    }
    case ExprKind::Call: {
      if (x.a == e.id) return 0;
      uint32_t n = 0;
      while (n < x.args.count && i.u->lists[x.args.first + n] != e.id) n++;
      const Call& c = BindCall(p);
      if (c.made) {
        const T f = CtorParam(c.made, x.args.count, n);
        return f ? f : NoRef(Component(c.made, std::to_string(n)));
      }
      T r = 0;
      for (auto& m : c.v) {
        if (!IsFn(D(m.d).kind)) return 0;
        const Sig s = SigOf(m);
        const T t = n < s.ps.size() ? NoRef(s.ps[n].t) : 0;
        if (r && t != r) return 0;
        r = t;
      }
      return Depends(r) ? 0 : r;
    }
    case ExprKind::New: {
      uint32_t n = 0;
      while (n < x.args.count && i.u->lists[x.args.first + n] != e.id) n++;
      const T t = TypeOfNode({e.f, x.type | bit});
      return CtorParam(t, x.args.count, n);
    }
    default: return 0;
  }
}

// The type that the n-th of `count` arguments of a constructor has; 0 when they do not agree.
T Binder::CtorParam(T t, uint32_t count, uint32_t n) {
  const Part p = PartOf(t);
  if (!p.d || Y(NoRef(t)).k != K::Class) return 0;
  auto [i, e] = I(p.d).Named(p.d.id & ~kBody, D(p.d).name);
  T r = 0;
  for (; i != e; ++i) {
    const DH d = Same(p.d, i->d);
    if (D(d).kind != DeclKind::Constructor) continue;
    const Sig s = SigOf({d, Bare(NoRef(t))});
    if (s.ps.size() < count || n >= s.ps.size() || (s.ps.size() > count && !s.ps[count].optional)) continue;
    const T x = NoRef(s.ps[n].t);
    if (r && x != r) return 0;
    r = x;
  }
  return Depends(r) ? 0 : r;
}

T Binder::Component(T t, sv index) {
  t = NoRef(t);
  const Ty y = Y(t);
  if (y.k == K::Arr) return y.a;
  if (y.k != K::Class) return 0;
  size_t n = 0;
  for (char c : index) {
    if (c < '0' || c > '9') return 0;
    n = n * 10 + (c - '0');
  }
  if (IsStd(t, "pair") || IsStd(t, "tuple") || IsStd(t, "variant")) {
    std::vector<T> v = y.args;
    if (v.size() == 1 && Y(v[0]).k == K::Pack) v = Y(v[0]).args;
    return n < v.size() ? v[n] : 0;
  }
  if (IsStd(t, "array")) return y.args.empty() ? 0 : y.args[0];
  const Part p = PartOf(t);
  if (!p.d) return 0;
  const Info& i = I(p.d);
  if (D(p.d).bases.count) {
    std::vector<T> b;
    Bases(t, b);
    bool any = false;
    for (uint32_t k : i.Kids(p.d.id & ~kBody)) any |= i.u->decls[k].kind == DeclKind::Field && !(i.u->decls[k].flags & F_Static);
    return any || b.size() != 1 || !b[0] ? 0 : Component(b[0], index);
  }
  for (uint32_t k : i.Kids(p.d.id & ~kBody)) {
    const Decl& d = i.u->decls[k];
    if (d.kind != DeclKind::Field || d.flags & F_Static) continue;
    if (!n--) return DeclType({Same(p.d, k), Bare(t)});
  }
  return 0;
}

// ---------------------------------------------------------------- variables without a written type
T Binder::LambdaParam(DH d) {
  const Decl x = D(d);
  const EH lam{d.f, x.lambda};
  const EH call = Up(lam);
  if (!call || E(call).kind != ExprKind::Call) {
    const T t = Expected(lam);
    if (IsStd(t, "function") && !Y(t).args.empty()) {
      const Ty& f = Y(Y(t).args[0]);
      return f.k == K::Fn && x.paramIndex < f.args.size() ? NoRef(f.args[x.paramIndex]) : 0;
    }
    return 0;
  }
  const Expr c = E(call);
  const Unit& u = *files[d.f].body->u;
  uint32_t n = 0;
  while (n < c.args.count && u.lists[c.args.first + n] != lam.id) n++;
  if (n >= c.args.count) return 0;
  const EH callee{d.f, c.a};
  if (E(callee).kind != ExprKind::Name && E(callee).kind != ExprKind::Member) return 0;
  const Bound b = BindName(callee);
  T r = 0;
  bool std = false;
  for (auto& m : b.f.v) {
    if (!IsFn(D(m.d).kind)) return 0;
    std |= !m.in && InStd(m.d);
    const Sig s = SigOf(m);
    if (n >= s.ps.size()) continue;
    const T t = NoRef(s.ps[n].t);
    if (!IsStd(t, "function") || Y(t).args.empty()) continue;
    const Ty& f = Y(Y(t).args[0]);
    if (f.k != K::Fn || x.paramIndex >= f.args.size()) continue;
    const T p = NoRef(f.args[x.paramIndex]);
    if (r && p != r) return 0;
    r = p;
  }
  if (r || !std || !n) return r;
  // the algorithms: what the iterators lead to
  static const std::unordered_set<sv> kAll{"sort", "stable_sort", "partial_sort", "nth_element", "for_each", "find_if", "find_if_not", "any_of", "all_of", "none_of",
                                           "count_if", "remove_if", "partition", "stable_partition", "partition_point", "min_element", "max_element", "minmax_element",
                                           "unique", "adjacent_find", "is_sorted", "is_partitioned", "make_heap", "push_heap", "pop_heap", "sort_heap", "copy_if",
                                           "remove_copy_if", "replace_if", "lower_bound", "upper_bound", "equal_range", "binary_search", "transform", "erase_if"};
  const sv name = Str(callee, E(callee).name);
  if (!kAll.count(name)) return 0;
  const uint32_t bit = files[d.f].same ? 0 : kBody;
  uint32_t params = 0;
  for (uint32_t k : files[d.f].body->Kids(x.parent)) params += u.decls[k].kind == DeclKind::Param;
  (void)bit;
  if (name == "transform" && params != 1) return 0;
  const T first = TypeOf({d.f, u.lists[c.args.first]});
  const T elem = PointeeOf(first) && Y(NoRef(first)).k != K::Arr ? PointeeOf(first) : ElementOf(first);
  if (name == "lower_bound" || name == "upper_bound") {
    const uint32_t value = name == "lower_bound" ? 1 : 0;  // the place of the value looked for
    if (x.paramIndex == value && c.args.count >= 3) return NoRef(TypeOf({d.f, u.lists[c.args.first + n - 1]}));
  }
  return NoRef(elem);
}

T Binder::LocalType(DH d) {
  const DH b = ToBody(d);
  if (!b || Deep() || Stop()) return 0;
  if (auto it = locals_.find(b.key()); it != locals_.end()) return it->second;
  Busy busy(busyLocal_, b.key());
  if (!busy.ok) return 0;
  const Decl x = D(b);
  T t = 0;
  if (x.lambda) {
    t = LambdaParam(b);
  } else if (x.init) {
    const EH e{b.f, x.init};
    t = TypeOf(e);
    if (E(e).kind == ExprKind::Other && E(e).args.count == 1) t = TypeOf({b.f, I(b).u->lists[E(e).args.first]});  // auto x(1)
    bool ref = E(e).kind == ExprKind::Member && E(e).nameSpan.empty();
    sv s = Text(b.f).substr(0, x.nameSpan.pos);
    while (!s.empty() && (unsigned char)s.back() <= ' ') s.remove_suffix(1);
    ref |= s.ends_with('&');
    t = ref ? NoRef(t) : Y(t).k == K::Lambda || Y(t).k == K::Init ? Bare(t) : Decay(t);
    if (!t && ref) t = 0;
  }
  if (!stopped) locals_[b.key()] = t;
  return t;
}

// ---------------------------------------------------------------- expressions
T Binder::TypeOf(EH e) {
  if (!e || Deep() || Stop()) return 0;
  if (auto it = exprs_.find(e.key()); it != exprs_.end()) return it->second;
  Busy b(busyExpr_, e.key());
  if (!b.ok) return 0;
  const T t = TypeOf0(e);
  if (!stopped) exprs_[e.key()] = t;
  return t;
}

T Binder::TypeOf0(EH e) {
  const Expr x = E(e);
  const uint32_t bit = files[e.f].same ? 0 : kBody;
  const Unit& u = *files[e.f].body->u;
  auto sub = [&](ExprId i) { return TypeOf({e.f, i}); };
  auto node = [&](TypeId t) { return t ? TypeOfNode({e.f, t | bit}) : 0; };
  switch (x.kind) {
    case ExprKind::Name:
    case ExprKind::Member: {
      if (x.kind == ExprKind::Member && x.nameSpan.empty()) return Component(sub(x.a), Str(e, x.name)) | (NoRef(sub(x.a)) & 1);
      const Bound b = BindName(e);
      if (b.f.type) return b.f.type;
      if (b.f.v.empty()) return 0;
      const Mem m = b.f.v[0];
      const Decl d = D(m.d);
      if (b.type) {
        std::vector<T> args;
        for (uint32_t i = 0; i < x.targs.count; i++) args.push_back(node(u.lists[x.targs.first + i]));
        return TypeOfFound(b.f, {}, 0, &args, x.targs.count != 0);
      }
      if (IsFn(d.kind) && b.f.v.size() > 1) {
        for (auto& o : b.f.v)
          if (!SameSignature(m.d, o.d)) return 0;
      }
      T t = NoRef(DeclType(m));
      if (d.kind == DeclKind::Field && !(d.flags & F_Static) && t) {
        T obj = b.obj;
        if (x.kind == ExprKind::Name) obj = m.in ? Y(ThisType(e.f, x.nameSpan.pos)).a : 0;
        if (obj & 1 && Y(DeclType(m)).k != K::Ref && !Cut(Text(m.d.f), d.span.pos, 8).starts_with("mutable")) t = Const(t);
      }
      return t;
    }
    case ExprKind::Call: return NoRef(BindCall(e).ret);
    case ExprKind::New: {
      T t = node(x.type);
      if (Y(t).k == K::Arr) t = Y(t).a;
      return PtrTo(t);
    }
    case ExprKind::Index: {
      const T t = NoRef(sub(x.a));
      if (Y(t).hint) return Y(t).hint;
      if (Y(t).k == K::Ptr || Y(t).k == K::Arr) return Y(t).a;
      if (Y(t).k != K::Class) return 0;
      std::vector<T> args;
      for (uint32_t i = 0; i < x.args.count; i++) args.push_back(sub(u.lists[x.args.first + i]));
      if (IsStd(t, "unique_ptr") || IsStd(t, "shared_ptr")) return PointeeOf(t);
      const Found f = Member(t, "operator[]");
      T r = 0;
      if (Pick(f.v, args, {}, t, &r, nullptr).empty() && f.v.size()) r = ReturnType(f.v[0].d, EnvIn(f.v[0].in));
      return NoRef(r);
    }
    case ExprKind::Literal: return LiteralType(e);
    case ExprKind::Lambda: {
      Ty y;
      y.k = K::Lambda, y.d = {e.f, x.decl | bit};
      return New(std::move(y));
    }
    case ExprKind::This: return ThisType(e.f, x.span.pos);
    case ExprKind::Cast: {
      const T t = node(x.type);
      return NoRef(t);
    }
    case ExprKind::Typeof: return node(x.type);
    case ExprKind::Element: {
      const T t = sub(x.a);
      return NoRef(x.op == Op::Other ? PointeeOf(t) : ElementOf(t));
    }
    case ExprKind::Unary: {
      if (x.op == Op::Not) return Prim("bool");
      if (x.op == Op::Other) {
        const EH a{e.f, x.a};
        if (E(a).kind == ExprKind::Member && E(a).op == Op::Range) {  // &A::f
          const Bound b = BindName(a);
          if (!b.f.v.empty() && b.f.v[0].in && !(D(b.f.v[0].d).flags & F_Static) && !b.type) {
            const T t = sub(x.a);
            return t ? MemberPtr(t, b.f.v[0].in) : 0;
          }
        }
        const T t = sub(x.a);
        return t ? PtrTo(t) : 0;
      }
      const T t = NoRef(sub(x.a));
      if (Y(t).k == K::Prim && NumRank(strs[Y(t).name]) < 4) {
        const sv op = OpText(e);
        if (op == "-" || op == "+" || op == "~") return Prim("int");
      }
      if (Y(t).k == K::Class && !Y(t).hint) {
        const sv op = OpText(e);
        if (op == "-" || op == "~") return OperatorType(e, "operator" + string(op), t, 0);
      }
      return Bare(t);
    }
    case ExprKind::Binary: {
      if (!x.a || !x.b) return 0;
      if (x.op == Op::Comma) return sub(x.b);
      if (x.op == Op::Logical) return Prim("bool");
      const T a = NoRef(sub(x.a)), b = NoRef(sub(x.b));
      if (x.op == Op::Compare) {
        const sv op = OpText(e);
        return op == "<=>" ? 0 : Prim("bool");
      }
      const Ty &y = Y(a), &z = Y(b);
      const sv op = OpText(e);
      if (y.hint || z.hint) {  // iterators
        if (y.hint && z.hint) return Prim("long long");
        return Bare(y.hint ? a : b);
      }
      if (IsStd(a, "basic_string") && op == "+") return Bare(a);
      if (IsStd(b, "basic_string") && op == "+") return Bare(b);
      if (y.k == K::Class || z.k == K::Class || y.k == K::Enum || z.k == K::Enum) {
        const T r = OperatorType(e, "operator" + string(op), a, b);
        if (r || y.k == K::Class || z.k == K::Class) return NoRef(r);
      }
      const bool p = y.k == K::Ptr || y.k == K::Arr, q2 = z.k == K::Ptr || z.k == K::Arr;
      if (p && q2) return Prim("long long");
      if (p) return Decay(a);
      if (q2) return Decay(b);
      if (op == "<<" || op == ">>") return Common(a, Prim("int")) == Prim("int") ? Prim("int") : Bare(a);
      return Common(a, b) == Bare(a) && y.k == K::Prim && NumRank(strs[y.name]) < 4 ? Prim("int") : Common(a, b);
    }
    case ExprKind::Cond: return Common(sub(x.b), sub(x.c));
    case ExprKind::Assign: return NoRef(sub(x.a));
    case ExprKind::Array: {
      if (const T t = Expected(e)) return t;
      Ty y;
      y.k = K::Init;
      for (uint32_t i = 0; i < x.args.count && i < 8; i++) y.args.push_back(Decay(sub(u.lists[x.args.first + i])));
      return New(std::move(y));
    }
    case ExprKind::Spread: return 0;
    default: return 0;
  }
}

}  // namespace lang::cpp
