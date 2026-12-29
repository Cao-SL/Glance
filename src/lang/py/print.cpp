// Python resolver: how things read.
#include "ctx.h"

namespace lang::py {

string Ctx::ModName(uint32_t mod) {
  if (!mod) return {};
  const ModRef& m = mods[mod];
  wstring p = m.f != kNone ? files[m.f].path : m.dir;
  if (m.f != kNone) p.resize(p.size() - PathExt(p).size() - 1);
  if (p.ends_with(L"\\__init__")) p.resize(p.size() - 9);
  string n = ::Narrow(PathName(p));
  for (wstring d = PathParent(p); d.size() > 3 && (IsFile(d + L"\\__init__.py") || IsFile(d + L"\\__init__.pyi")); d = PathParent(d)) n = ::Narrow(PathName(d)) + "." + n;
  return n;
}

string Ctx::QualName(DH d) {
  string n(Name(d));
  for (DH p = Parent(d); p; p = Parent(p))
    if (D(p).name) n = string(Name(p)) + "." + n;
  return n;
}

string Ctx::Print(T t, int depth) {
  const Ty y = Y(t);
  if (depth > 5) return "...";
  auto args = [&](size_t from = 0) {
    string s;
    for (size_t i = from; i < y.args.size(); i++) s += (i > from ? ", " : "") + Print(y.args[i], depth + 1);
    return s;
  };
  const auto quoted = [&](const Ty& l) { return l.b == 0 ? "'" + string(Str(l.a)) + "'" : l.b == 3 ? "b'" + string(Str(l.a)) + "'" : string(Str(l.a)); };
  const auto known = [&] { return std::any_of(y.args.begin(), y.args.end(), [&](T a) { return a != tUnk; }); };
  switch (y.k) {
    case K::Unk: return y.a ? "..." : "Unknown";
    case K::Any: return "Any";
    case K::None: return "None";
    case K::Never: return "Never";
    case K::Self: return "Self";
    case K::Inst: {
      string s(Name(DH{y.a, y.b}));
      if (known()) s += "[" + args() + (IsBuiltin(t, "tuple") && y.args.size() == 1 ? ", ..." : "") + "]";
      return s;
    }
    case K::Named: return string(Str(y.a)) + (known() ? "[" + args() + "]" : "");
    case K::NCls: return "type[" + string(Str(y.a)) + "]";
    case K::Cls: return "type[" + (y.a == kNone ? args() : string(Name(DH{y.a, y.b})) + (known() ? "[" + args() + "]" : "")) + "]";
    case K::Func: return Signature({y.a, y.b}, true, y.c);
    case K::Over: return y.args.empty() ? "" : Print(y.args[0], depth + 1);
    case K::Mod: return "module " + ModName(y.a);
    case K::Tup: return y.args.empty() ? "tuple[()]" : "tuple[" + args() + "]";
    case K::Union: {
      std::vector<string> v;
      string lits;
      for (T a : y.args) {
        if (Y(a).k == K::Lit) {
          lits += (lits.empty() ? "" : ", ") + quoted(Y(a));
          continue;
        }
        string s = Print(a, depth + 1);
        if (a != tUnk && std::find(v.begin(), v.end(), s) == v.end()) v.push_back(std::move(s));
      }
      if (!lits.empty()) v.insert(v.begin(), "Literal[" + lits + "]");
      string s;
      for (const string& x : v)
        if (x != "None") s += (s.empty() ? "" : " | ") + x;
      if (std::find(v.begin(), v.end(), "None") != v.end()) s += s.empty() ? "None" : " | None";
      return s.empty() ? "Unknown" : s;
    }
    case K::TVar: return string(Name(DH{y.a, y.b}));
    case K::Call: {
      string s = "(";
      if (y.b) s += "...";
      else
        for (size_t i = 0; i + 1 < y.args.size(); i++) s += (i ? ", " : "") + Print(y.args[i], depth + 1);
      return s + ") -> " + Print(y.args.back(), depth + 1);
    }
    case K::Lit: return y.b == 1 || y.b == 2 ? (depth ? "Literal[" + quoted(y) + "]" : y.b == 1 ? "int" : "bool") : depth ? "Literal[" + quoted(y) + "]" : y.b == 3 ? "bytes" : "str";
    case K::Super: return Print(y.args[0], depth + 1);
    case K::Gen: return string(y.b ? "AsyncGenerator[" : "Generator[") + args() + "]";
    case K::Coro: return "Coroutine[Any, Any, " + args() + "]";
  }
  return {};
}

// def f(a: int, *, b=1) -> str, from the text.
string Ctx::Signature(DH fn, bool types, bool bound) {
  string s = "(";
  const auto ps = Params(fn);
  const Body* b = types ? BodyOf(fn.f) : nullptr;
  auto text = [&](Span x) {
    string r;
    if (!b || x.end() > b->text->size()) return r;
    for (uint32_t i = x.pos; i < x.end(); i++) {
      const char c = (*b->text)[i];
      if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
        if (!r.empty() && r.back() != ' ') r += ' ';
      } else {
        r += c;
      }
    }
    if (r.size() > 200) r = r.substr(0, 197) + "...";
    return r;
  };
  bool star = false, first = true, slash = false;
  for (size_t i = bound ? 1 : 0; i < ps.size(); i++) {
    const Param& p = ps[i];
    if (slash && !p.positionalOnly) s += ", /", slash = false;
    if (p.positionalOnly) slash = true;
    if (!first) s += ", ";
    first = false;
    if (p.keywordOnly && !star) s += "*, ", star = true;
    if (p.args) s += "*", star = true;
    if (p.kwargs) s += "**";
    s += p.name;
    if (!types) continue;
    const Decl& x = D(p.d);
    if (x.type) s += ": " + text(N(TypeOf(p.d)).span);
    if (p.optional) {
      const DH q = ToBody(p.d);
      string v = q && D(q).init ? text(E({q.f, D(q).init}).span) : "";
      if (v.empty()) v = "...";
      s += x.type ? " = " + v : "=" + v;
    }
  }
  if (slash) s += ", /";
  s += ")";
  if (types) {
    const Decl& x = D(fn);
    if (x.type) s += " -> " + text(N(TypeOf(fn)).span);
    else if (!files[fn.f].stub->pyi)
      if (const T r = Returns(fn); !Bad(r)) s += " -> " + Print((x.flags & F_Async) && Y(r).k == K::Coro ? Y(r).args[0] : Widen(r), 1);
  }
  return s;
}

string Ctx::Label(const Ent& e) {
  if (e.mod) return "module " + ModName(e.mod);
  if (e.at) return string(std::string_view(*files[e.at.f].body->text).substr(e.place.pos, e.place.len));
  const Decl& d = D(e.d);
  string n = QualName(e.d);
  if (IsFn(e.d)) return ((d.kind == DeclKind::Property) ? "property " : (d.flags & F_Async) ? "async def " : "def ") + n + (d.kind == DeclKind::Property ? "" : Signature(e.d, false));
  if (d.kind == DeclKind::Class) return "class " + n;
  if (d.kind == DeclKind::TypeAlias) return "type " + n;
  return n;
}

string Ctx::DocOf(DH d) {
  if (!D(d).doc.len) return {};
  const Body* b = BodyOf(d.f);
  if (!b || D(d).doc.end() > b->text->size()) return {};
  return b->text->substr(D(d).doc.pos, D(d).doc.len);
}

string Ctx::HoverText(const Ent& e, T type, EH at) {
  if (e.mod) return "(module) " + ModName(e.mod);
  if (e.at) return "(field) " + Label(e) + (Bad(type) ? "" : ": " + Print(type));
  const Decl& d = D(e.d);
  const string n(Name(e.d));
  const DH p = Parent(e.d);
  const bool inClass = p && D(p).kind == DeclKind::Class;
  switch (d.kind) {
    case DeclKind::Class: {
      string s = "class " + QualName(e.d);
      if (const Body* b = BodyOf(e.d.f)) {
        string bases;
        for (uint32_t i = 0; i < d.bases.count; i++) {
          const Span x = N({e.d.f, U(e.d).lists[d.bases.first + i] | (e.d.id & kBody)}).span;
          if (x.len && x.end() <= b->text->size()) bases += (bases.empty() ? "" : ", ") + b->text->substr(x.pos, std::min(x.len, 120u));
        }
        if (!bases.empty()) s += "(" + bases + ")";
      }
      return s;
    }
    case DeclKind::Function: case DeclKind::Method: return string(d.flags & F_Async ? "async " : "") + "def " + QualName(e.d) + Signature(e.d, true);
    case DeclKind::Property: {
      const T t = !Bad(type) && Y(type).k != K::Inst ? type : Bad(type) ? Returns(e.d) : type;
      return "(property) " + QualName(e.d) + (Bad(t) ? "" : ": " + Print(t));
    }
    case DeclKind::TypeAlias: return "(type) " + n + " = " + Print(Annotation(TypeOf(e.d)), 1);
    case DeclKind::TypeParam: return "(type parameter) " + n;
    default: break;
  }
  const char* what = d.kind == DeclKind::Param ? "(parameter) " : inClass ? "(attribute) " : d.kind == DeclKind::Local ? "(local) " : "(variable) ";
  string s = what + (inClass ? QualName(e.d) : n);
  if (Bad(type)) type = DeclType(e.d);
  if (!Bad(type)) {
    s += Y(type).k == K::Func || Y(type).k == K::Over ? ": " + Print(type) : ": " + Print(type);
  } else if (d.type) {
    if (const Body* b = BodyOf(e.d.f)) {
      const Span x = N(TypeOf(e.d)).span;
      if (x.end() <= b->text->size()) s += ": " + b->text->substr(x.pos, std::min(x.len, 200u));
    }
  }
  // the value of what looks like a constant
  if ((d.kind == DeclKind::Variable || d.kind == DeclKind::Field) && !(d.flags & F_Implicit))
    if (const DH b = ToBody(e.d); b && D(b).init) {
      const Expr& v = E({b.f, D(b).init});
      if (v.kind == ExprKind::Literal && v.span.len && v.span.len <= 80) s += " = " + string(Text({b.f, D(b).init}));
    }
  return s;
}

}  // namespace lang::py
