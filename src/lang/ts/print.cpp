// The resolver: types and declarations as text, the way TypeScript writes them (see check.h).
#include "check.h"
#include "keys.h"

namespace lang::ts {

namespace {
constexpr size_t kLong = 4000;  // enough of a type for a tooltip

bool IsIdent(const string& s) {
  if (s.empty() || isdigit((uint8_t)s[0])) return false;
  for (char c : s)
    if (!isalnum((uint8_t)c) && c != '_' && c != '$' && c != '#' && (uint8_t)c < 0x80) return false;
  return true;
}
string Quote(const string& s) {
  string r = "\"";
  for (char c : s) {
    if (c == '"' || c == '\\') r += '\\', r += c;
    else if (c == '\n') r += "\\n";
    else if (c == '\t') r += "\\t";
    else if (c == '\r') r += "\\r";
    else r += c;
  }
  return r + "\"";
}
}  // namespace

// The name with the namespaces it is in.
string Ctx::FullName(S s) {
  if (syms[s].mod != kNone) return "\"" + Narrow(files[FileOf(syms[s].mod)].path) + "\"";
  if (!syms[s].amb.empty()) return "\"" + syms[s].amb + "\"";
  if (syms[s].d.empty()) return {};
  const DH d = First(s);
  string r(Name(d));
  if (r.empty() && (D(d).flags & F_DefaultExport)) r = "default";
  for (DH p = Parent(d); p; p = Parent(p)) {
    const DeclKind k = D(p).kind;
    if (k != DeclKind::Namespace && k != DeclKind::Enum) break;
    const Decl& x = D(p);
    if (k == DeclKind::Namespace && (Name(p) == "global" || x.nameSpan.len == Name(p).size() + 2)) break;
    r = string(Name(p)) + "." + r;
  }
  return r;
}

string Ctx::Print(T t) {
  string s = PrintAt(t, 0, 0);
  if (s.size() > kLong) {
    size_t n = kLong;
    while (n > 0 && ((uint8_t)s[n] & 0xC0) == 0x80) n--;
    s.resize(n), s += "...";
  }
  return s;
}

// prec: 0 anything, 1 a member of a union, 2 of an intersection or behind an operator, 3 in front of []
string Ctx::PrintAt(T t, int depth, int prec) {
  if (depth > 12 || Stop() || Deep()) return "...";
  const Ty y = Y(t);
  if ((y.k == K::Obj || y.k == K::Fn || y.k == K::Rest) && !y.alias) {  // an object with itself inside
    if (std::find(inPrint_.begin(), inPrint_.end(), t) != inPrint_.end() || inPrint_.size() > 12) return "...";
    inPrint_.push_back(t);
    string s = PrintAt1(t, depth, prec);
    inPrint_.pop_back();
    return s;
  }
  return PrintAt1(t, depth, prec);
}

string Ctx::PrintAt1(T t, int depth, int prec) {
  const Ty y = Y(t);
  auto wrap = [&](string s, int own) { return own < prec ? "(" + s + ")" : s; };
  auto args = [&](const std::vector<T>& a) {
    if (a.empty()) return string();
    string s = "<";
    for (size_t i = 0; i < a.size(); i++) s += (i ? ", " : "") + PrintAt(a[i], depth + 1, 0);
    return s + ">";
  };
  if (y.alias) return FullName(y.alias) + args(y.aliasArgs);
  auto object = [&](T o, int d) {
    std::vector<Prop> ps;
    std::vector<Sig> call, make;
    Sigs(o, false, call), Sigs(o, true, make);
    bool fixed = false;  // as const
    if (Y(o).k == K::Obj && !(D({Y(o).a, Y(o).b}).flags & F_NoBody)) {
      const DH b = ToBody({Y(o).a, Y(o).b});
      if (const ExprId x = b ? files[b.f].body->ExprOf(b.id & ~kBody) : 0) fixed = ConstContext({b.f, x});
    }
    Props(o, ps);
    DH ix;
    const T str = Y(o).k == K::Obj || Y(o).k == K::Map ? IndexSig(o, false, &ix) : tErr;
    const T num = Bad(str) && (Y(o).k == K::Obj || Y(o).k == K::Map) ? IndexSig(o, true, &ix) : tErr;
    string key = "x";
    if (ix)
      for (DeclId k : Kids(ix))
        if (const DH h{ix.f, k | (ix.id & kBody)}; D(h).kind == DeclKind::Param && !Name(h).empty()) key = Name(h);
    if (ps.empty() && Bad(str) && Bad(num) && call.size() + make.size() == 1)
      return wrap((make.empty() ? "" : "new ") + PrintSig(call.empty() ? make[0] : call[0], " => "), 0);
    if (ps.empty() && call.empty() && make.empty() && Bad(str) && Bad(num)) return string("{}");
    const string in((size_t)(d + 1) * 4, ' ');
    string s = "{\n";
    if (d > 6) return string("{ ... }");
    for (auto& g : call) s += in + PrintSig(g, ": ") + ";\n";
    for (auto& g : make) s += in + "new " + PrintSig(g, ": ") + ";\n";
    if (!Bad(str)) s += in + "[" + key + ": string]: " + PrintAt(str, d + 1, 0) + ";\n";
    if (!Bad(num)) s += in + "[" + key + ": number]: " + PrintAt(num, d + 1, 0) + ";\n";
    int n = 0;
    for (auto& p : ps) {
      if (s.size() > kLong || Stop()) break;
      if (++n > 60) {
        s += in + "... " + std::to_string(ps.size() - 60) + " more ...;\n";
        break;
      }
      const uint32_t fl = p.sym && !syms[p.sym].d.empty() ? D(First(p.sym)).flags : 0;
      const bool opt = p.optional || (!p.hasType && (fl & F_Optional));
      T v = p.hasType ? p.type : TypeOfSym(p.sym, p.env);
      const string nm = IsIdent(p.name) || p.name.starts_with("[") ? p.name : !p.name.empty() && isdigit((uint8_t)p.name[0]) ? p.name : Quote(p.name);
      if (opt) v = FilterUnion(v, [&](T a) { return a != tUndefined; });
      bool method = p.sym && !p.hasType && D(First(p.sym)).kind == DeclKind::Method;
      if (p.at && files[p.at.f].body) {  // f.name = () => ..
        const uint32_t up = OwnerOf(p.at);
        const EH set{p.at.f, up & ~Body::Mask};
        if ((up & Body::Mask) == Body::Child && E(set).kind == ExprKind::Assign && E(set).a == p.at.id && E(set).b) method = E({set.f, E(set).b}).kind == ExprKind::Lambda;
      }
      if (method) {
        std::vector<Sig> g;
        Sigs(v, false, g);
        for (auto& m : g) s += in + nm + (opt ? "?" : "") + PrintSig(m, ": ") + ";\n";
        if (!g.empty()) continue;
      }
      s += in + (Y(o).k == K::Rest ? "" : fixed || p.readonly || (!p.hasType && (fl & F_Readonly)) || (fl & (F_Getter | F_Setter)) == F_Getter && p.sym && syms[p.sym].d.size() == 1 ? "readonly " : "") + nm + (opt ? "?" : "") + ": " + PrintAt(v, d + 1, 0) + ";\n";
    }
    return s + string((size_t)d * 4, ' ') + "}";
  };
  switch (y.k) {
    case K::Err:
      if (y.a) {  // named, but it leads nowhere: a package that is not installed
        string s = strs[y.a];
        for (size_t i = 0; i < y.args.size(); i++) s += (i ? ", " : "<") + PrintAt(y.args[i], depth + 1, 0);
        return y.args.empty() ? s : s + ">";
      }
      return "any";
    case K::Any: return "any";
    case K::Unknown: return "unknown";
    case K::Never: return "never";
    case K::Void: return "void";
    case K::Undefined: return "undefined";
    case K::Global: return "typeof globalThis";
    case K::Null: return "null";
    case K::String: return "string";
    case K::Number: return "number";
    case K::Boolean: return "boolean";
    case K::BigInt: return "bigint";
    case K::Symbol: return "symbol";
    case K::NonPrim: return "object";
    case K::StrLit: return Quote(strs[y.a]);
    case K::NumLit: return strs[y.a];
    case K::BigLit: return strs[y.a] + "n";
    case K::BoolLit: return y.a ? "true" : "false";
    case K::Enum: return FullName(y.a);
    case K::EnumLit: return FullName(y.b) + "." + string(Name(First(y.a)));
    case K::Ref: return FullName(y.a) + args(y.args);
    case K::Lazy: return FullName(y.a) + args(y.args);
    case K::Obj: case K::Rest: case K::Attrs: return object(t, depth);
    case K::Fn: case K::FnType: {
      std::vector<Sig> g;
      const bool ctor = y.k == K::FnType && U(NH{y.a, y.b}).atoms[N(NH{y.a, y.b}).name] == "new";
      Sigs(t, ctor, g);
      if (std::vector<Prop> ps; y.k == K::Fn && g.size() == 1) {
        Expando(t, {}, ps);
        if (!ps.empty()) return object(t, depth);
      }
      return g.empty() ? "Function" : wrap((ctor ? "new " : "") + PrintSig(g[0], " => "), 0);
    }
    case K::Val: {
      if (syms[y.a].mod != kNone || !syms[y.a].amb.empty()) return "typeof import(" + FullName(y.a) + ")";
      const DeclKind k = syms[y.a].d.empty() ? DeclKind::Variable : D(First(y.a)).kind;
      if (k == DeclKind::Function || k == DeclKind::Method) {
        std::vector<Sig> g;
        Sigs(t, false, g);
        std::vector<Prop> ps;
        for (DH d : syms[y.a].d)
          if (D(d).kind == DeclKind::Namespace) return "typeof " + FullName(y.a);
        if (g.size() == 1) return wrap(PrintSig(g[0], " => "), 0);
        const string in((size_t)(depth + 1) * 4, ' ');
        string s = "{\n";
        for (auto& m : g) s += in + PrintSig(m, ": ") + ";\n";
        return s + string((size_t)depth * 4, ' ') + "}";
      }
      return "typeof " + FullName(y.a);
    }
    case K::Arr: return (y.b ? wrap("readonly " + PrintAt(y.a, depth, 3) + "[]", 2) : PrintAt(y.a, depth, 3) + "[]");
    case K::Tup: {
      if (y.b && prec > 2) {
        return "(" + PrintAt(t, depth, 0) + ")";
      }
      string s = "[";
      for (size_t i = 0; i < y.args.size(); i++) {
        const uint32_t n = y.list2[i] & kNameMask & ~kSpread;
        if (i) s += ", ";
        const bool rest = y.list2[i] & kRest, opt = y.list2[i] & kOptional;
        if (rest || (y.list2[i] & kSpread)) s += "...";
        if (n) s += strs[n] + (opt ? "?: " : ": ");
        s += PrintAt(y.args[i], depth + 1, rest && !(y.list2[i] & kSpread) ? 3 : 0) + (rest && !(y.list2[i] & kSpread) ? "[]" : "") + (opt && !n ? "?" : "");
      }
      return (y.b ? "readonly " : "") + s + "]";
    }
    case K::Union: {
      std::vector<T> v, last;
      for (T a : y.args)
        if (Bad(a)) return "any";
      for (T a : y.args) (a == tNull || a == tUndefined ? last : v).push_back(a);
      std::sort(last.begin(), last.end(), [](T a, T b) { return a > b; });  // null | undefined
      if (last.size() == 2) std::swap(last[0], last[1]), std::swap(last[0], last[1]);
      v.insert(v.end(), last.begin(), last.end());
      string s;
      for (size_t i = 0; i < v.size() && s.size() < kLong; i++) s += (i ? " | " : "") + PrintAt(v[i], depth, 1);
      return wrap(s, 1 > prec || prec == 0 || prec == 1 ? prec : 1);
    }
    case K::Inter: {
      string s;
      for (size_t i = 0; i < y.args.size() && s.size() < kLong; i++) s += (i ? " & " : "") + PrintAt(y.args[i], depth, 2);
      return wrap(s, 2);
    }
    case K::Param: return string(Name({y.a, y.b}));
    case K::This: return "this";
    case K::KeyOf: return wrap("keyof " + PrintAt(y.a, depth, 2), 2);
    case K::Idx: return PrintAt(y.a, depth, 3) + "[" + PrintAt(y.b, depth, 0) + "]";
    case K::Tpl: {
      if (strs[y.a] == "\2") return "Record<" + PrintAt(y.args[0], depth + 1, 0) + ", " + PrintAt(y.args[1], depth + 1, 0) + ">";
      string s = "`";
      size_t h = 0;
      for (char c : strs[y.a])
        if (c == '\1') s += "${" + (h < y.args.size() ? PrintAt(y.args[h++], depth + 1, 0) : string()) + "}";
        else s += c;
      return s + "`";
    }
    case K::Cond: {
      const NH n{y.a, y.b};
      const List l = N(n).args;
      auto part = [&](int i) { return PrintAt(TypeOfNode(Sub(n, U(n).lists[l.first + i]), y.c), depth + 1, i < 2 ? 1 : 0); };
      return wrap(part(0) + " extends " + part(1) + " ? " + part(2) + " : " + part(3), 0);
    }
    case K::Map: {
      const NH n{y.a, y.b};
      const Type& q = N(n);
      const string how(U(n).atoms[q.name]);
      std::vector<Prop> ps;
      Props(t, ps);
      if (!ps.empty()) return object(t, depth);
      const DH k = MapKey(n);
      const string in((size_t)(depth + 1) * 4, ' ');
      string s = "{\n" + in;
      if (how.find("-r") != how.npos) s += "-readonly ";
      else if (how.find('r') != how.npos) s += "readonly ";
      s += "[" + string(U(k).decls.size() > (k.id & ~kBody) ? Name(k) : std::string_view("K")) + " in " + PrintAt(TypeOfNode(Sub(n, U(n).lists[q.args.first]), y.c), depth + 1, 0) + "]";
      if (how.find("-?") != how.npos) s += "-?";
      else if (how.find('?') != how.npos) s += "?";
      return s + ": " + PrintAt(TypeOfNode(Sub(n, U(n).lists[q.args.first + q.args.count - 1]), y.c), depth + 1, 0) + ";\n" + string((size_t)depth * 4, ' ') + "}";
    }
  }
  return "any";
}

// <T>(a: A, b?: B) => R
string Ctx::PrintSig(const Sig& s, const char* arrow, bool withTypeParams) {
  string r;
  if (Deep() || Stop() || ++printing_ > 24) return printing_--, "(...)";
  const Env env = s.inferred ? BindAll(s.env, envs[s.inferred]) : s.env;
  if (withTypeParams && s.d && !s.cls) {
    const auto ps = TypeParams(s.d);
    std::vector<T> given;
    if (s.inferred)
      for (DH p : ps) given.push_back(EnvGet(env, p.key()));
    if (!ps.empty()) {
      r += "<";
      for (size_t i = 0; i < ps.size(); i++) {
        if (i) r += ", ";
        if (s.inferred && given[i] != kNone) {
          r += PrintAt(given[i], 1, 0);
          continue;
        }
        r += PrintParam(ps[i], env);
      }
      r += ">";
    }
  }
  r += "(";
  const auto ps = Params(s);
  bool first = true;
  if (s.d && !s.cls)
    for (DeclId k : Kids(s.d))
      if (const DH h{s.d.f, k | (s.d.id & kBody)}; D(h).kind == DeclKind::Param && (D(h).flags & F_Implicit) && Name(h) == "this") r += "this: " + PrintAt(TypeOfDecl(Canon(h), env), 1, 0), first = false;
  for (size_t i = 0; i < ps.size(); i++) {
    if (!first) r += ", ";
    first = false;
    T t = ParType(s, ps[i], i);
    if (ps[i].rest && !ps[i].name.empty() && Y(Eval(t)).k == K::Tup) {  // ...a: [A, B] is a_0: A, a_1: B
      const Ty y = Y(Eval(t));
      if (y.args.empty()) first = r.back() == '(';
      if (y.args.empty() && !first) r.resize(r.size() - 2);
      for (size_t k = 0; k < y.args.size(); k++) {
        const uint32_t n = y.list2[k] & kNameMask & ~kSpread;
        const bool rest = y.list2[k] & kRest, spread = y.list2[k] & kSpread;
        r += (k ? ", " : "") + string(rest || spread ? "..." : "") + (n ? strs[n] : ps[i].name + "_" + std::to_string(k)) + (y.list2[k] & kOptional ? "?: " : ": ");
        r += PrintAt(rest && !spread ? ArrayOf(y.args[k]) : y.args[k], 1, 0);
      }
      continue;
    }
    const bool opt = ps[i].d ? (D(ps[i].d).flags & F_Optional) : ps[i].optional;
    if (opt && strictNull) t = FilterUnion(t, [&](T a) { return a != tUndefined; });
    r += (ps[i].rest ? "..." : "") + (ps[i].name.empty() ? PatternText(ps[i].d) : ps[i].name) + (opt ? "?: " : ": ") + PrintAt(t, 1, 0);
  }
  r += ")";
  r += arrow;
  const NH n = RetNode(s);
  if (n && N(n).kind == TypeKind::Predicate) {
    if (N(n).span.pos != N(n).nameSpan.pos) r += "asserts ";
    r += U(n).atoms[N(n).name];
    if (N(n).a) r += " is " + PrintAt(TypeOfNode(Sub(n, N(n).a), env), 1, 0);
  } else if (const T p = !n && !s.cls && s.d && !(D(s.d).flags & F_NoBody) ? PredicateOf(s.d) : tErr; !Bad(p)) {
    r += (ps.empty() ? string() : ps[0].name) + " is " + PrintAt(p, 1, 0);
  } else {
    r += PrintAt(RetType(s), 1, 0);
  }
  printing_--;
  return r;
}

// T extends X = Y
string Ctx::PrintParam(DH p, Env env) {
  string r(Name(p));
  if (D(p).bases.count) {
    const NH n{p.f, U(p).lists[D(p).bases.first] | (p.id & kBody)};
    if (n && N(n).kind == TypeKind::KeyOf) r += " extends keyof " + PrintAt(TypeOfNode(Sub(n, N(n).a), env), 1, 2);
    else r += " extends " + PrintAt(TypeOfNode(n, env), 1, 0);
  }
  if (D(p).type) r += " = " + PrintAt(TypeOfNode({p.f, D(p).type | (p.id & kBody)}, env), 1, 0);
  return r;
}

// { a, b: c } as it is written, without defaults
string Ctx::PatternText(DH p) {
  const DH b = ToBody(p);
  if (!b) return "__0";
  const std::string_view s = Src(b.f);
  const Span sp = D(b).span;
  string r;
  int depth = 0;
  for (uint32_t i = sp.pos; i < sp.end() && i < s.size(); i++) {
    const char c = s[i];
    if (c == '{' || c == '[' || c == '(') depth++;
    if (c == '\n' || c == '\r' || c == '\t' || (c == ' ' && (r.empty() || r.back() == ' '))) {
      if (!r.empty() && r.back() != ' ') r += ' ';
      continue;
    }
    r += c;
    if ((c == '}' || c == ']' || c == ')') && --depth <= 0) break;
    if (r.size() > 200) return r + "...";
  }
  return r;
}

string Ctx::PrintTypeParams(S s) {
  string r;
  for (DH p : TypeParams(s)) r += (r.empty() ? "<" : ", ") + PrintParam(p, 0);
  return r.empty() ? r : r + ">";
}

}  // namespace lang::ts
