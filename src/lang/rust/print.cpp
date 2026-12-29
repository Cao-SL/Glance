// Rust: how declarations and types read (see check.h).
#pragma optimize("s", on)
#include "check.h"

#include "../core/workspace.h"

namespace lang::rust {
using sv = std::string_view;

std::shared_ptr<const string> Check::TextOf(FileId f) {
  if (f == body_ && b_) return b_->text;
  auto [it, fresh] = texts_.try_emplace(f);
  if (!fresh) return it->second;
  if (auto* w = dynamic_cast<const index::IndexWorkspace*>(&ws)) return texts_[f] = w->TextOf(f);
  return texts_[f] = ws.Bodies(f).text;
}

string Check::Print(T t, int depth) {
  t = Shallow(t);
  if (!t || depth > 8) return "_";
  auto list = [&](const std::vector<T>& v) {
    string s;
    for (T a : v) s += (s.empty() ? "" : ", ") + Print(a, depth + 1);
    return s;
  };
  auto bounds = [&] {
    string s;
    for (auto& b : t->bounds) {
      if (!s.empty()) s += " + ";
      const sv n = NameOf(b.trait);
      s += n;
      const T tuple = b.args.empty() ? nullptr : Shallow(b.args[0]);
      if ((n == "Fn" || n == "FnMut" || n == "FnOnce") && tuple && tuple->k == TK::Tuple) {
        s += "(" + list(tuple->args) + ")";
        for (auto& [k, a] : b.assoc)
          if (const T r = Shallow(a); r && !(r->k == TK::Tuple && r->args.empty())) s += " -> " + Print(r, depth + 1);
        continue;
      }
      string in = list(b.args);
      for (auto& [k, a] : b.assoc) in += (in.empty() ? "" : ", ") + string(k) + " = " + Print(a, depth + 1);
      if (!in.empty()) s += "<" + in + ">";
    }
    return s;
  };
  switch (t->k) {
    case TK::Adt: {
      string s(NameOf(t->def));
      size_t n = t->args.size();
      std::vector<DeclId> ps;
      TypeChildren(t->def, ps);
      while (n && n <= ps.size() && D({Item::Decl, t->def.f, ps[n - 1]}).flags & F_Optional && [&] {  // (what is there by default is not said)
        const T a = Shallow(t->args[n - 1]);
        return !a || a->k == TK::Var || Same(a, Lower(t->def.f, D({Item::Decl, t->def.f, ps[n - 1]}).type, t->def));
      }())
        n--;
      if (n) s += "<" + list({t->args.begin(), t->args.begin() + n}) + ">";
      if (t->lit) s += " (pin projection)";  // what project() gives has a type that a macro makes
      return s;
    }
    case TK::Param: return Is(t->def, DeclKind::Interface) ? "Self" : string(NameOf(t->def));
    case TK::Ref: return string(t->lit ? "&mut " : "&") + Print(t->a, depth + 1);
    case TK::Ptr: return string(t->lit ? "*mut " : "*const ") + Print(t->a, depth + 1);
    case TK::Slice: return "[" + Print(t->a, depth + 1) + "]";
    case TK::Array: return "[" + Print(t->a, depth + 1) + "; " + string(t->s) + "]";
    case TK::Tuple: return "(" + list(t->args) + (t->args.size() == 1 ? ",)" : ")");
    case TK::Fn: {
      const T r = Shallow(t->a);
      return "fn(" + list(t->args) + ")" + (r && !(r->k == TK::Tuple && r->args.empty()) ? " -> " + Print(r, depth + 1) : "");
    }
    case TK::Prim: return kPrims[t->n];
    case TK::Never: return "!";
    case TK::Dyn: return "dyn " + bounds();
    case TK::Opaque: return "impl " + bounds();
    case TK::Closure: case TK::FnDef: {
      std::vector<T> ps;
      T r = nullptr;
      if (!FnParts(t, ps, r)) return "_";
      r = Shallow(r);
      return (t->k == TK::Closure ? "|" : "fn(") + list(ps) + (t->k == TK::Closure ? "|" : ")") + (r && !(r->k == TK::Tuple && r->args.empty()) ? " -> " + Print(r, depth + 1) : "");
    }
    case TK::Proj: {
      const T a = Shallow(t->a);
      if (a && a->k == TK::Param) return Print(a, depth + 1) + "::" + string(t->s);
      return "<" + Print(a, depth + 1) + " as " + string(NameOf(t->def)) + ">::" + string(t->s);
    }
    case TK::Var: return t->lit == 1 && doubt_.count(t->n) ? "{integer}" : t->lit == 1 ? "i32" : t->lit == 2 ? "f64" : "_";
    case TK::Const: return string(t->s);
  }
  return "_";
}

// The source of [from, to) on one line, without comments.
static string OneLine(sv s) {
  string r;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '/') {
      while (i < s.size() && s[i] != '\n') i++;
      i--;
      if (i + 1 >= s.size()) break;
      continue;
    }
    if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '*') {
      const size_t z = s.find("*/", i + 2);
      if (z == s.npos) break;
      i = z + 1;
      continue;
    }
    if (isspace((unsigned char)s[i])) {
      if (!r.empty() && r.back() != ' ') r += ' ';
      continue;
    }
    if (r.size() > 1 && r.back() == ' ' && (r[r.size() - 2] == '(' || r[r.size() - 2] == '<' || r[r.size() - 2] == '[') ) r.pop_back();
    if ((s[i] == ')' || s[i] == '>' || s[i] == ']') && r.size() > 1 && r.back() == ' ' && r[r.size() - 2] == ',') r.resize(r.size() - 2);
    r += s[i];
  }
  while (!r.empty() && (r.back() == ' ' || r.back() == ',' || r.back() == ';')) r.pop_back();
  return r;
}

// Behind the attributes and comments at the start of a declaration.
static size_t SkipAttributes(sv s, size_t p, size_t end) {
  end = std::min(end, s.size());
  for (;;) {
    while (p < end && isspace((unsigned char)s[p])) p++;
    if (p + 1 < end && s[p] == '/' && s[p + 1] == '/') {
      while (p < end && s[p] != '\n') p++;
    } else if (p + 1 < end && s[p] == '/' && s[p + 1] == '*') {
      const size_t z = s.find("*/", p + 2);
      p = z == s.npos ? end : z + 2;
    } else if (p + 1 < end && s[p] == '#' && s[p + 1] == '[') {
      int depth = 0;
      bool text = false;
      for (p++; p < end; p++) {
        if (s[p] == '"' && s[p - 1] != '\\') text = !text;
        if (text) continue;
        if (s[p] == '[') depth++;
        if (s[p] == ']' && !--depth) break;
      }
      p++;
    } else {
      return std::min(p, end);
    }
  }
}

// The name of the type or trait a member is in, with "::"
string Check::Around(const Item& i) {
  if (i.k != Item::Decl || i.d == kNone) return {};
  const Info& in = *File(i.f);
  const DeclId p = in.u->decls[i.d].parent;
  if (p == kNone) return {};
  const Decl& x = in.u->decls[p];
  if (x.kind == DeclKind::EnumMember) return Around({Item::Decl, i.f, p}) + in.S(x.name) + "::";
  if (x.kind == DeclKind::Struct || x.kind == DeclKind::Enum || x.kind == DeclKind::Interface) return in.S(x.name) + "::";
  if (!IsImpl(x)) return {};
  auto t = TextOf(i.f);
  if (!t || !x.type) return {};
  const Span s = in.u->types[x.type].span;
  string self = s.len < 80 ? OneLine(Cut(*t, s.pos, s.len)) : in.S(x.name);
  const TypeKind k = in.u->types[x.type].kind;
  if ((k != TypeKind::Name && k != TypeKind::Qualified) || (x.flags & F_TraitImpl && x.bases.count)) {
    if (x.flags & F_TraitImpl && x.bases.count) {
      const Span b = in.u->types[in.u->lists[x.bases.first]].span;
      self = "<" + self + " as " + OneLine(Cut(*t, b.pos, b.len)) + ">";
    } else {
      self = "<" + self + ">";
    }
  }
  return self + "::";
}

string Check::Label(const Item& i) {
  if (i.k == Item::Prim) return kPrims[i.d];
  if (i.k != Item::Decl) return {};
  if (i.d == kNone) return "mod " + string(NameOf(i));
  const Info* in = File(i.f);
  if (!in) return {};
  const Decl& x = in->u->decls[i.d];
  // (the text is only read for what shows some of it)
  auto t = x.kind == DeclKind::Struct || x.kind == DeclKind::Enum || x.kind == DeclKind::Interface || x.kind == DeclKind::Macro || (x.kind == DeclKind::Namespace && !IsImpl(x)) ? nullptr : TextOf(i.f);
  const string name = in->S(x.name);
  auto text = [&](uint32_t a, uint32_t b) { return t && a < b && b <= t->size() ? OneLine(Cut(*t, a, std::min(b - a, 600u))) : string(); };
  switch (x.kind) {
    case DeclKind::Function: case DeclKind::Method: return Around(i) + name + text(x.nameSpan.end(), x.body.len ? x.body.pos : x.span.end());
    case DeclKind::Field: case DeclKind::Variable: case DeclKind::Param: case DeclKind::Local:
      return (x.kind == DeclKind::Field ? Around(i) : string()) + name + (x.type ? ": " + text(in->u->types[x.type].span.pos, in->u->types[x.type].span.end()) : string());
    case DeclKind::EnumMember: return Around(i) + name + (x.body.len ? text(x.body.pos, x.body.end()) : string());
    case DeclKind::Struct: return "struct " + name;
    case DeclKind::Enum: return "enum " + name;
    case DeclKind::Interface: return "trait " + name;
    case DeclKind::TypeAlias: return "type " + Around(i) + name;
    case DeclKind::Macro: return name + "!";
    case DeclKind::Namespace: {
      if (!IsImpl(x)) return "mod " + name;
      size_t p = t ? SkipAttributes(*t, x.span.pos, x.span.end()) : 0;
      return text((uint32_t)p, x.body.len ? x.body.pos : x.span.end());
    }
    default: return name;
  }
}

string Check::HoverText(const Item& i, T type) {
  if (i.k == Item::Prim) return kPrims[i.d];
  if (i.k != Item::Decl) return {};
  if (i.d == kNone) return (HomeOf(i.f).parent ? "mod " : "crate ") + string(NameOf(i));
  const Info* in = File(i.f);
  if (!in) return {};
  const Decl& x = in->u->decls[i.d];
  auto t = TextOf(i.f);
  if (!t) return Label(i);
  const string name = in->S(x.name);
  auto text = [&](size_t a, size_t b) { return a < b && b <= t->size() ? OneLine(Cut(*t, a, std::min<size_t>(b - a, 3000))) : string(); };
  const size_t from = SkipAttributes(*t, x.span.pos, x.span.end());
  switch (x.kind) {
    case DeclKind::Local: return "(local) " + name + ": " + Print(type);
    case DeclKind::Param: return "(param) " + name + ": " + Print(type);
    case DeclKind::Label: return "(label) " + name;
    case DeclKind::TypeParam: return "(type parameter) " + text(from, x.span.end());
    case DeclKind::Function: case DeclKind::Method:
      return text(from, x.nameSpan.pos) + " " + Around(i) + name + text(x.nameSpan.end(), x.body.len ? x.body.pos : x.span.end());
    case DeclKind::Field: case DeclKind::Variable: {
      if (x.kind == DeclKind::Field && !(x.flags & F_Const)) {
        const string own = x.type ? text(in->u->types[x.type].span.pos, in->u->types[x.type].span.end()) : string();
        const string is = type ? Print(type) : own;
        return "(field) " + Around(i) + name + ": " + (is.find('_') == is.npos || own.empty() ? is : own);
      }
      string s = text(from, x.nameSpan.pos) + " " + Around(i) + name;
      s += x.span.len < 160 ? text(x.nameSpan.end(), x.span.end()) : ": " + (x.type ? text(in->u->types[x.type].span.pos, in->u->types[x.type].span.end()) : string("_"));
      return s;
    }
    case DeclKind::EnumMember: return "(variant) " + Around(i) + name + text(x.nameSpan.end(), x.span.len < 400 || !x.body.len ? x.span.end() : x.body.pos);
    case DeclKind::Struct: {
      if (x.span.end() - from < 300) return text(from, x.span.end());
      return text(from, x.body.len ? x.body.pos : x.span.end());
    }
    case DeclKind::TypeAlias: return text(from, x.span.end());
    case DeclKind::Macro: return t->compare(from, 11, "macro_rules") ? "macro " + name : "macro_rules! " + name;
    case DeclKind::Namespace: if (!IsImpl(x)) return text(from, x.nameSpan.end()); [[fallthrough]];
    default: return text(from, x.body.len ? x.body.pos : x.span.end());
  }
}

string Check::DocOf(const Item& i) {
  if (i.k != Item::Decl) return {};
  auto t = TextOf(i.f);
  if (!t) return {};
  sv s;
  if (i.d == kNone) {  // the //! at its start
    size_t p = 0, b = string::npos, e = 0;
    while (p < t->size()) {
      const size_t z = std::min(t->find('\n', p), t->size());
      size_t q = p;
      while (q < z && isspace((unsigned char)(*t)[q])) q++;
      const sv line = Cut(*t, q, z - q);
      if (line.starts_with("//!")) b = std::min(b, q), e = z;
      else if (line.starts_with("/*!") && b == string::npos) {
        const size_t c = t->find("*/", q);
        b = q, e = c == string::npos ? t->size() : c + 2;
        break;
      } else if (!line.empty() && !line.starts_with("//") && !line.starts_with("#![")) break;
      p = z + 1;
    }
    if (b != string::npos) s = Cut(*t, b, e - b);
    if (s.empty() && HomeOf(i.f).parent) {
      const Item d{Item::Decl, HomeOf(i.f).parent.f, HomeOf(i.f).decl};
      const Span q = D(d).doc;
      if (auto pt = TextOf(d.f); pt && q.len) return Tidy(Cut(*pt, q.pos, q.len));
    }
  } else {
    const Span q = D(i).doc;
    if (q.end() <= t->size()) s = Cut(*t, q.pos, q.len);
  }
  return Tidy(s);
}

string Check::Tidy(sv s) {
  string r;
  bool block = false;
  for (size_t p = 0; p < s.size() && r.size() < 20000;) {
    const size_t z = std::min(s.find('\n', p), s.size());
    sv line = s.substr(p, z - p);
    p = z + 1;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
    size_t q = 0;
    while (q < line.size() && (line[q] == ' ' || line[q] == '\t')) q++;
    sv l = line.substr(q);
    if (!block && (l.starts_with("///") || l.starts_with("//!"))) {
      l.remove_prefix(3);
      if (l.starts_with(" ")) l.remove_prefix(1);
    } else if (!block && (l.starts_with("/**") || l.starts_with("/*!"))) {
      l.remove_prefix(3), block = true;
      while (l.starts_with(" ")) l.remove_prefix(1);
      if (l.ends_with("*/")) l.remove_suffix(2), block = false;
      if (l.empty()) continue;
    } else if (block) {
      if (l.ends_with("*/")) l.remove_suffix(2), block = false;
      if (l.starts_with("*")) l.remove_prefix(1), l = l.starts_with(" ") ? l.substr(1) : l;
      if (!block && l.find_first_not_of(' ') == l.npos) continue;
    } else {
      continue;
    }
    r += l, r += '\n';
  }
  while (!r.empty() && (r.back() == '\n' || r.back() == ' ')) r.pop_back();
  return r;
}

}  // namespace lang::rust
