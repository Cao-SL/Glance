// How types and declarations are written for the user.
#pragma optimize("s", on)
#include "binder.h"

namespace lang::go {

namespace {
constexpr const char* kNames[] = {"bool", "int", "int8", "int16", "int32", "int64", "uint", "uint8", "uint16", "uint32", "uint64", "uintptr", "float32", "float64",
                                  "complex64", "complex128", "string", "unsafe.Pointer", "untyped bool", "untyped int", "untyped rune", "untyped float",
                                  "untyped complex", "untyped string", "untyped nil"};
bool Same(Src* a, Src* b) { return a == b || (a && b && IEq(a->dir, b->dir) && a->Package() == b->Package()); }
bool Simple(const string& s) { return s.size() < 200; }
}  // namespace

string Binder::ShowWritten(const View* v, TypeId id, Src* from, int depth) {
  const Unit& u = *v->u;
  const Type& t = u.types[id];
  if (!id) return "?";
  if (depth > 8) return "...";
  auto list = [&](List l, const char* sep = ", ") {
    string s;
    for (uint32_t i = 0; i < l.count && Simple(s); i++) s += (i ? sep : "") + ShowWritten(v, u.lists[l.first + i], from, depth + 1);
    return s;
  };
  const string name(u.Str(t.name));
  switch (t.kind) {
    case TypeKind::Name: {
      string s = name;
      if (!Same(v->src, from) && v->src->id != kNone && !v->src->c && v->src->Package() != "builtin") {  // a name of its package needs the package in front of it now
        const Val r = NameAt(v, name, t.name, t.nameSpan.pos);
        if (r.k == VK::Type && r.sym && !FromUniverse(r.sym) && r.sym.D().parent == 0 && !Same(r.sym.v->src, from)) s = string(r.sym.v->src->Package()) + "." + name;
      }
      return t.args.count ? s + "[" + list(t.args) + "]" : s;
    }
    case TypeKind::Qualified: return ShowWritten(v, t.a, from, depth + 1) + "." + name + (t.args.count ? "[" + list(t.args) + "]" : "");
    case TypeKind::Pointer: return "*" + ShowWritten(v, t.a, from, depth + 1);
    case TypeKind::Array: return (name == "..." ? "..." : t.b ? "[" + string(u.Str(u.types[t.b].name)) + "]" : "[]") + ShowWritten(v, t.a, from, depth + 1);
    case TypeKind::Prim:
      if (name == "map" && t.args.count == 2) return "map[" + ShowWritten(v, u.lists[t.args.first], from, depth + 1) + "]" + ShowWritten(v, u.lists[t.args.first + 1], from, depth + 1);
      return t.args.count ? name + " " + list(t.args) : name;
    case TypeKind::Tuple: return "(" + list(t.args) + ")";
    case TypeKind::Named: return name + " " + ShowWritten(v, t.a, from, depth + 1);
    case TypeKind::Union: return list(t.args, " | ");
    case TypeKind::Other: return "~" + list(t.args);
    case TypeKind::Function: return "func(" + list(t.args) + ")" + (t.a ? " " + ShowWritten(v, t.a, from, depth + 1) : "");
    case TypeKind::Object: return Show(Eval(v, id, nullptr), from, depth + 1);
    default: return name.empty() ? "?" : name;
  }
}

string Binder::Show(const Ty* t, Src* from, int depth) {
  if (!t) return "?";
  if (depth > 8) return "...";
  auto list = [&](const std::vector<const Ty*>& l, bool rest = false) {
    string s;
    for (size_t i = 0; i < l.size() && Simple(s); i++) {
      if (i) s += ", ";
      if (rest && i + 1 == l.size() && l[i]->k == TK::Slice) s += "..." + Show(l[i]->e, from, depth + 1);
      else s += Show(l[i], from, depth + 1);
    }
    return s;
  };
  switch (t->k) {
    case TK::Unknown: return "?";
    case TK::Basic: return t->len == 1 ? t->b == B_Uint8 ? "byte" : "rune" : kNames[t->b];
    case TK::Param: return string(t->sym.Name());
    case TK::Named: {
      string s(t->sym.Name());
      if (!FromUniverse(t->sym) && t->sym.D().parent == 0 && !Same(t->sym.v->src, from)) s = string(t->sym.v->src->Package()) + "." + s;
      return t->args.empty() ? s : s + "[" + list(t->args) + "]";
    }
    case TK::Pointer: return "*" + Show(t->e, from, depth + 1);
    case TK::Slice: return "[]" + Show(t->e, from, depth + 1);
    case TK::Array: return "[" + (t->len < 0 ? string("?") : std::to_string(t->len)) + "]" + Show(t->e, from, depth + 1);
    case TK::Map: return "map[" + Show(t->key, from, depth + 1) + "]" + Show(t->e, from, depth + 1);
    case TK::Chan: {
      const string e = Show(t->e, from, depth + 1);
      return t->b == 1 ? "<-chan " + e : (t->b == 2 ? "chan<- " : "chan ") + (!t->b && e.starts_with("<-") ? "(" + e + ")" : e);
    }
    case TK::Tuple: return "(" + list(t->args) + ")";
    case TK::Func: {
      string s = "func(" + list(t->args, t->b) + ")";
      if (t->res.size() == 1) s += " " + Show(t->res[0], from, depth + 1);
      else if (!t->res.empty()) s += " (" + list(t->res) + ")";
      return s;
    }
    case TK::Struct: {
      std::vector<Sym> c;
      Children(t->sym, c);
      string s;
      for (Sym f : c) {
        if (f.D().kind != DeclKind::Field) continue;
        if (!Simple(s)) {
          s += "; ...";
          break;
        }
        s += (s.empty() ? "" : "; ") + (f.D().flags & F_Implicit ? "" : string(f.Name()) + " ") + Show(SelType({f, t->env}), from, depth + 1);
      }
      return "struct{" + s + "}";
    }
    case TK::Interface: {
      const auto m = Set_(t);
      const Set terms = Terms(t);
      if (m.empty() && !terms.limited) return FromUniverse(t->sym) ? "any" : "interface{}";
      string s;
      for (auto& x : m) {
        if (!Simple(s)) {
          s += "; ...";
          break;
        }
        s += (s.empty() ? "" : "; ") + string(x.sym.Name()) + Show(SelType(x), from, depth + 1).substr(4);
      }
      if (terms.limited) {
        string l;
        for (auto& x : terms.terms) l += (l.empty() ? "" : " | ") + string(x.tilde ? "~" : "") + Show(x.t, from, depth + 1);
        s += (s.empty() ? "" : "; ") + l;
      }
      return "interface{" + s + "}";
    }
  }
  return "?";
}

string Binder::ShowSig(Sym fn, const Ty* type, Src* from, int depth) {
  const Unit& u = *fn.v->u;
  const Decl& d = fn.D();
  string s = "(", r;
  size_t i = 0, k = 0;
  auto put = [&](string& to, const Decl& p, const std::vector<const Ty*>* l, size_t at, bool rest) {
    if (!to.empty() && to != "(") to += ", ";
    if (p.name) to += string(u.Str(p.name)) + " ";
    if (l && at < l->size()) to += rest && (*l)[at]->k == TK::Slice ? "..." + Show((*l)[at]->e, from, depth + 1) : Show((*l)[at], from, depth + 1);
    else to += ShowWritten(fn.v, p.type, from, depth + 1);
  };
  const bool given = type && type->k == TK::Func;
  const uint32_t end = d.body.empty() ? d.span.end() : d.body.pos;
  for (DeclId c = fn.d + 1; c < u.decls.size() && u.decls[c].span.pos < end; c++) {
    const Decl& p = u.decls[c];
    if (p.parent != fn.d) continue;
    if (p.kind != DeclKind::Param || p.flags & F_Extension) continue;
    if (p.flags & F_Setter) put(r, p, given ? &type->res : nullptr, k++, false);
    else put(s, p, given ? &type->args : nullptr, i++, (p.flags & F_Rest) != 0);
  }
  s += ")";
  if (!r.empty()) return s + " (" + r + ")";
  if (given && type->res.size() == 1) return s + " " + Show(type->res[0], from, depth + 1);
  if (given && type->res.size() > 1) {
    Ty t;
    t.k = TK::Tuple, t.args = type->res;
    return s + " " + Show(Make(std::move(t)), from, depth);
  }
  return !given && d.type ? s + " " + ShowWritten(fn.v, d.type, from, depth + 1) : s;
}

namespace {
string Generic(Binder& b, Sym s, Src* from) {  // [K comparable, V any]
  string r, open;
  for (Sym p : b.TypeParams(s)) {
    if (p.D().flags & F_Extension) return {};
    const List l = p.D().bases;
    r += (r.empty() ? "" : ", ") + string(p.Name());
    for (uint32_t i = 0; i < l.count; i++) r += (i ? " | " : " ") + b.ShowWritten(p.v, p.v->u->lists[l.first + i], from);
  }
  return r.empty() ? r : "[" + r + "]";
}
}  // namespace

string Binder::ShowSym(Sym s, Src* from, const Ty* type) {
  const Unit& u = *s.v->u;
  const Decl& d = s.D();
  const string name(s.Name());
  const bool foreign = d.parent == 0 && !FromUniverse(s) && !Same(s.v->src, from) && s.v->src->Package() != "builtin";
  const string full = foreign ? string(s.v->src->Package()) + "." + name : name;
  const Ty* own = d.kind == DeclKind::Label || d.kind == DeclKind::Namespace ? nullptr : SymType(s);
  // Seen through an instantiated type it can be more exact than what is written.
  auto shown = [&] { return d.type && (!type || type == own) ? ShowWritten(s.v, d.type, from) : Show(type && type->k != TK::Unknown ? type : own, from); };
  switch (d.kind) {
    case DeclKind::Namespace: return "package " + name;
    case DeclKind::Label: return "label " + name;
    case DeclKind::Function: return "func " + full + (type && type != own ? "" : Generic(*this, s, from)) + ShowSig(s, type && type != own ? type : nullptr, from);
    case DeclKind::Method: {
      string r;
      if (d.bases.count) {
        r = "(";
        for (DeclId i = s.d + 1; i < u.decls.size() && u.decls[i].span.pos < d.span.end(); i++)
          if (u.decls[i].parent == s.d && u.decls[i].flags & F_Extension && u.decls[i].kind == DeclKind::Param) {
            if (u.decls[i].name) r += string(u.Str(u.decls[i].name)) + " ";
            break;
          }
        r += ShowWritten(s.v, u.lists[d.bases.first], from) + ") ";
      } else if (d.parent != kNone && u.decls[d.parent].name) {
        r = "(" + ShowSym({s.v, d.parent}, from, nullptr).substr(5);
        r = r.substr(0, r.find_first_of(" [")) + ") ";
      }
      return "func " + r + name + ShowSig(s, type && type != own ? type : nullptr, from);
    }
    case DeclKind::Struct: return "type " + full + Generic(*this, s, from) + " struct";
    case DeclKind::Interface: return "type " + full + Generic(*this, s, from) + " interface";
    case DeclKind::TypeAlias: return "type " + full + Generic(*this, s, from) + (d.flags & F_Sealed ? " " : " = ") + ShowWritten(s.v, d.type, from);
    case DeclKind::TypeParam: {
      const List l = d.bases;
      string r = "type parameter " + name;
      for (uint32_t i = 0; i < l.count; i++) r += (i ? " | " : " ") + ShowWritten(s.v, u.lists[l.first + i], from);
      return r;
    }
    case DeclKind::Field: return "field " + name + " " + shown();
    default: break;
  }
  if (!IsConst(d)) return "var " + full + " " + shown();
  string r = "const " + full;
  if (own && !(own->k == TK::Basic && own->b >= B_UBool) && own->k != TK::Unknown) r += " " + shown();
  int64_t n;
  if (ConstOf(s, n)) {
    r += " = " + std::to_string(n);
  } else if (s.v->src->c) {
    if (const string& t = s.v->src->c->text; !t.empty()) r += " = " + (t.size() > 80 ? t.substr(0, 80) + "..." : t);
  } else if (const Sym f = InFull(s); f && f.D().init) {
    const Span at = f.v->u->exprs[f.D().init].span;
    const sv text = sv(*f.v->src->parsed.text).substr(at.pos, at.len);
    if (text.size() <= 80 && text.find('\n') == sv::npos && text.find("iota") == sv::npos) r += " = " + string(text);
  }
  return r;
}

string Binder::Label(Sym s, Src* from) {
  const Unit& u = *s.v->u;
  const Decl& d = s.D();
  string r(s.Name());
  if (d.kind == DeclKind::Namespace) return "package " + r;
  if (d.kind == DeclKind::Method && d.bases.count) {
    TypeId t = u.lists[d.bases.first];
    if (u.types[t].kind == TypeKind::Pointer) t = u.types[t].a;
    r = string(u.Str(u.types[t].name)) + "." + r;
  } else if (d.parent != kNone && d.parent != 0 && (d.kind == DeclKind::Method || d.kind == DeclKind::Field)) {
    if (const Decl& p = u.decls[d.parent]; p.name) r = string(u.Str(p.name)) + "." + r;
  }
  if (!(d.flags & F_Local) && d.kind != DeclKind::TypeParam && s.v->src->id != kNone && s.v->src->Package() != "builtin") r = string(s.v->src->Package()) + "." + r;
  switch (d.kind) {
    case DeclKind::Function:
    case DeclKind::Method: return r + ShowSig(s, nullptr, from);
    case DeclKind::Struct: return r + " struct";
    case DeclKind::Interface: return r + " interface";
    case DeclKind::TypeAlias: return r + (d.flags & F_Sealed ? " " : " = ") + ShowWritten(s.v, d.type, from);
    default:
      if (int64_t n; s.v->src->c && IsConst(d)) return r + " = " + (ConstOf(s, n) ? std::to_string(n) : s.v->src->c->text.substr(0, 80));
      return d.type ? r + " " + ShowWritten(s.v, d.type, from) : r;
  }
}

}  // namespace lang::go
