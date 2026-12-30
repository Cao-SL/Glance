// How types and declarations read, and documentation comments as plain text (see binder.h).
#pragma optimize("s", on)
#include "binder.h"

namespace lang::java {

string Binder::TypeName(Sym s) {
  string r(NameOf(s));
  if (D(s).kind == DeclKind::Object) return "(anonymous)";
  for (Sym p = Parent(s); p && IsType(p) && D(p).name; p = Parent(p)) r = string(NameOf(p)) + "." + r;
  return r;
}

string Binder::Show(Ty t, int depth) {
  if (depth > 8) return "...";
  auto list = [&](const std::vector<Ty>& v, size_t from, const char* between) {
    string r;
    for (size_t i = from; i < v.size(); i++) r += (i > from ? between : "") + Show(v[i], depth + 1);
    return r;
  };
  switch (t->kind) {
    case TyKind::Unknown: return "?";
    case TyKind::Null: return "null";
    case TyKind::Prim: {
      static constexpr const char* k[] = {"void", "boolean", "byte", "short", "char", "int", "long", "float", "double"};
      return k[t->sub];
    }
    case TyKind::Class: {
      if (D(t->sym).kind == DeclKind::Object) {  // an anonymous class goes by what it extends
        const auto& s = Supers(t->sym);
        return s.empty() ? "?" : Show(s.back(), depth + 1);
      }
      string r = TypeName(t->sym);
      const size_t own = OwnParams(t->sym).size();
      if (own && t->args.size() >= own) r += "<" + list(t->args, t->args.size() - own, ", ") + ">";
      return r;
    }
    case TyKind::Array: return Show(t->args[0], depth + 1) + "[]";
    case TyKind::Var: return string(NameOf(t->sym));
    case TyKind::Wild: return t->sub == B_None ? "?" : (t->sub == B_Extends ? "? extends " : "? super ") + Show(t->args[0], depth + 1);
    case TyKind::Inter: return list(t->args, 0, " & ");
    case TyKind::Infer: return "?";
  }
  return "?";
}

string Binder::ShowWritten(const Src& s, TypeId id, int depth) {
  const Unit& u = *s.u;
  const Type& t = u.types[id];
  if (depth > 8) return "...";
  auto list = [&](const char* between) {
    string r;
    for (uint32_t k = 0; k < t.args.count; k++) r += (k ? between : "") + ShowWritten(s, u.lists[t.args.first + k], depth + 1);
    return r;
  };
  switch (t.kind) {
    case TypeKind::Prim: return string(u.Str(t.name));
    case TypeKind::Name:
    case TypeKind::Qualified: return string(u.Str(t.name)) + (t.args.count ? "<" + list(", ") + ">" : "");
    case TypeKind::Array: return ShowWritten(s, t.a, depth + 1) + "[]";
    case TypeKind::Union: return list(" | ");
    case TypeKind::Intersection: return list(" & ");
    case TypeKind::Other: return u.Str(t.name).empty() ? "?" : "? " + string(u.Str(t.name)) + " " + list(", ");
    default: return "?";
  }
}

string Binder::ShowType(const Src& s, TypeId id, Ty site) {
  if (!id) return "?";
  if (s.u->types[id].kind == TypeKind::Union) return ShowWritten(s, id);
  const Ty t = TypeIn(s, id);
  return t->unknown ? ShowWritten(s, id) : Show(site && !site->args.empty() ? SubstSite(t, site) : t);
}

string Binder::Label(const Member& m) {
  if (!m.sym) return m.site ? Show(m.site) : string();
  const Decl& d = D(m.sym);
  const Src& s = SrcOf(m.sym);
  if (IsType(m.sym) && d.kind != DeclKind::EnumMember) {
    string r = s.package;
    std::replace(r.begin(), r.end(), '/', '.');
    return (r.empty() || d.flags & F_Local ? "" : r + ".") + Show(Self(m.sym));
  }
  if (d.kind == DeclKind::Local || d.kind == DeclKind::Param || d.kind == DeclKind::Label || d.kind == DeclKind::TypeParam) return string(NameOf(m.sym));
  const Sym cls = Enclosing(m.sym);
  string r = cls ? (m.site && !m.site->args.empty() ? Show(m.site) : TypeName(cls)) : string();
  if (d.kind != DeclKind::Constructor) r += (r.empty() ? "" : ".") + string(NameOf(m.sym));
  if (d.kind == DeclKind::Method || d.kind == DeclKind::Constructor) {
    const Sig& g = SigOf(m.sym);
    r += "(";
    for (size_t i = 0; i < g.decls.size(); i++) {
      const Decl& p = D(g.decls[i]);
      string t = ShowType(s, p.type, m.site);
      if (p.flags & F_Rest && t.ends_with("[]")) t.resize(t.size() - 2), t += "...";
      r += (i ? ", " : "") + t + " " + string(NameOf(g.decls[i]));
    }
    r += ")";
  }
  return r;
}

string Binder::Describe(const Member& m) {
  if (!m.sym) return m.site ? Show(m.site) : string();
  const Decl& d = D(m.sym);
  const Src& s = SrcOf(m.sym);
  const string name(NameOf(m.sym));
  auto access = [&] {
    string r = d.flags & F_Private ? "private " : d.flags & F_Protected ? "protected " : d.flags & F_Internal ? "" : "public ";
    if (d.flags & F_Static && d.kind != DeclKind::Enum && d.kind != DeclKind::Interface && !(d.flags & F_Record)) r += "static ";
    if (d.flags & F_Abstract && d.kind != DeclKind::Interface) r += "abstract ";
    if (d.flags & F_Virtual) r += "default ";
    if (d.flags & F_Readonly && d.kind != DeclKind::EnumMember && !(d.flags & F_Record) && d.kind != DeclKind::Enum) r += "final ";
    if (d.flags & F_Sealed) r += "sealed ";
    return r;
  };
  auto typed = [&] {  // the type of a variable; an unknown one that was not written: var
    if (d.type && !(d.kind == DeclKind::Local && IsVal(s, d.type))) return ShowType(s, d.type, d.flags & F_Static ? nullptr : m.site);
    const Ty t = DeclType(m.sym);
    return t->kind == TyKind::Unknown ? string("var") : Show(t);
  };
  switch (d.kind) {
    case DeclKind::Local: return "(local) " + typed() + " " + name;
    case DeclKind::Param: {
      string t = typed();
      if (d.flags & F_Rest && t.ends_with("[]")) t.resize(t.size() - 2), t += "...";
      return "(parameter) " + t + " " + name;
    }
    case DeclKind::Label: return "(label) " + name;
    case DeclKind::TypeParam: {
      string r = "(type parameter) " + name;
      for (uint32_t k = 0; k < d.bases.count; k++) r += (k ? " & " : " extends ") + ShowType(s, s.u->lists[d.bases.first + k], nullptr);
      const Sym of = Parent(m.sym);
      return of && D(of).name ? r + " of " + (IsType(of) ? TypeName(of) : string(NameOf(of))) : r;
    }
    case DeclKind::Namespace: return (d.flags & F_Ambient ? "module " : "package ") + name;
    case DeclKind::EnumMember: return "(enum constant) " + TypeName(Parent(m.sym)) + "." + name;
    case DeclKind::Field: {
      if (d.flags & F_Implicit && !(d.flags & F_Generator)) return "(record component) " + typed() + " " + TypeName(Parent(m.sym)) + "." + name;
      return access() + typed() + " " + Label(m);
    }
    case DeclKind::Method:
    case DeclKind::Constructor: {
      string r = access();
      const auto& tp = SigOf(m.sym).tparams;
      if (!tp.empty()) {
        r += "<";
        for (size_t i = 0; i < tp.size(); i++) {
          const Decl& p = D(tp[i]->sym);
          r += (i ? ", " : "") + Show(tp[i]);
          for (uint32_t k = 0; k < p.bases.count; k++) r += (k ? " & " : " extends ") + ShowType(s, s.u->lists[p.bases.first + k], m.site);
        }
        r += "> ";
      }
      if (d.kind == DeclKind::Method) r += ShowType(s, d.type, d.flags & F_Static ? nullptr : m.site) + " ";
      r += Label(m);
      for (uint32_t k = 0; k < d.bases.count; k++) r += (k ? ", " : " throws ") + ShowType(s, s.u->lists[d.bases.first + k], m.site);
      return r;
    }
    default: break;
  }
  string r = access();
  r += d.kind == DeclKind::Interface ? (d.flags & F_Const ? "@interface " : "interface ") : d.kind == DeclKind::Enum ? "enum " : d.flags & F_Record ? "record " : "class ";
  r += Label(m);
  if (d.flags & F_Record) {  // with its components
    Children(m.sym, [&](Sym c) {
      if (D(c).kind != DeclKind::Constructor || !(D(c).flags & F_Implicit) || D(c).flags & F_Generator) return;
      const Sig& g = SigOf(c);
      r += "(";
      for (size_t i = 0; i < g.decls.size(); i++) {
        string t = ShowType(s, D(g.decls[i]).type, nullptr);
        if (D(g.decls[i]).flags & F_Rest && t.ends_with("[]")) t.resize(t.size() - 2), t += "...";
        r += (i ? ", " : "") + t + " " + string(NameOf(g.decls[i]));
      }
      r += ")";
    });
  }
  bool first = true;
  for (uint32_t k = 0; k < d.bases.count; k++) {
    const string t = ShowType(s, s.u->lists[d.bases.first + k], nullptr);
    if (d.kind == DeclKind::Class && d.type && k == 0) {
      r += " extends " + t;
      continue;
    }
    r += (first ? d.kind == DeclKind::Interface ? " extends " : " implements " : ", ") + t;
    first = false;
  }
  return r;
}

// ---------------------------------------------------------------- Javadoc
namespace {
// Text with {@tags}, HTML and entities to plain text
string Plain(sv in, int depth = 0) {
  string out;
  auto lower = [](sv s) {
    string r(s);
    for (char& c : r) c = (char)tolower((unsigned char)c);
    return r;
  };
  bool pre = false;
  auto lineBreak = [&](int n) {
    while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) out.pop_back();
    if (!out.empty()) out.append((size_t)n, '\n');
  };
  for (size_t i = 0; i < in.size();) {
    const char c = in[i];
    if (c == '{' && i + 1 < in.size() && in[i + 1] == '@') {
      size_t z = i + 1;
      int open = 1;
      while (z < in.size() && open) open += in[z] == '{' ? 1 : in[z] == '}' ? -1 : 0, z++;
      sv body = in.substr(i + 2, z - i - 2 - (open ? 0 : 1));
      i = z;
      size_t e = 0;
      while (e < body.size() && isalpha((unsigned char)body[e])) e++;
      const sv tag = body.substr(0, e);
      body.remove_prefix(e);
      while (!body.empty() && isspace((unsigned char)body[0])) body.remove_prefix(1);
      if (tag == "code" || tag == "literal" || tag == "snippet") {
        out += body;
      } else if (tag == "link" || tag == "linkplain" || tag == "value") {
        // Type#member(params) label
        size_t k = 0;
        int paren = 0;
        while (k < body.size() && (paren || !isspace((unsigned char)body[k]))) paren += body[k] == '(' ? 1 : body[k] == ')' ? -1 : 0, k++;
        sv label = body.substr(k);
        while (!label.empty() && isspace((unsigned char)label[0])) label.remove_prefix(1);
        if (!label.empty() && depth < 4) {
          out += Plain(label, depth + 1);
        } else {
          string t(body.substr(0, k));
          if (!t.empty() && t[0] == '#') t.erase(0, 1);
          std::replace(t.begin(), t.end(), '#', '.');
          out += t;
        }
      } else if (tag != "inheritDoc" && depth < 4) {
        out += Plain(body, depth + 1);
      }
      continue;
    }
    if (c == '<' && i + 1 < in.size() && (isalpha((unsigned char)in[i + 1]) || in[i + 1] == '/' || in[i + 1] == '!')) {
      const size_t z = in.find('>', i);
      if (z != sv::npos && z - i < 300) {
        size_t a = i + 1;
        const bool close = in[a] == '/';
        if (close) a++;
        size_t e = a;
        while (e < z && isalnum((unsigned char)in[e])) e++;
        const string tag = lower(in.substr(a, e - a));
        i = z + 1;
        if (tag == "p" || tag == "ul" || tag == "ol" || tag == "dl" || tag == "table" || tag == "blockquote" || (tag.size() == 2 && tag[0] == 'h' && isdigit((unsigned char)tag[1]))) lineBreak(tag == "p" || close ? 2 : 1);
        else if (tag == "br" || tag == "tr" || tag == "dt" || tag == "dd" || tag == "div") lineBreak(1);
        else if (tag == "li" && !close) lineBreak(1), out += "- ";
        else if (tag == "pre") lineBreak(1), pre = !close;
        else if ((tag == "td" || tag == "th") && close) out += "  ";
        continue;
      }
    }
    if (c == '&') {
      static constexpr std::pair<const char*, const char*> k[] = {{"&lt;", "<"}, {"&gt;", ">"}, {"&amp;", "&"}, {"&quot;", "\""}, {"&nbsp;", " "}, {"&#64;", "@"}, {"&apos;", "'"},
                                                                 {"&le;", "\xE2\x89\xA4"}, {"&ge;", "\xE2\x89\xA5"}, {"&ndash;", "\xE2\x80\x93"}, {"&mdash;", "\xE2\x80\x94"}, {"&hellip;", "..."}, {"&times;", "\xC3\x97"}};
      bool done = false;
      for (auto& [from, to] : k)
        if (in.substr(i, strlen(from)) == from) {
          out += to, i += strlen(from), done = true;
          break;
        }
      if (done) continue;
    }
    if (c == '\r') {
      i++;
    } else if (pre) {
      out += c, i++;
    } else if (isspace((unsigned char)c)) {
      if (!out.empty() && out.back() != ' ' && out.back() != '\n') out += ' ';
      i++;
    } else {
      out += c, i++;
    }
  }
  while (!out.empty() && isspace((unsigned char)out.back())) out.pop_back();
  return out;
}

string DocText(sv raw) {
  const bool markdown = raw.starts_with("///");
  // the lines without what frames them
  std::vector<sv> lines;
  for (size_t i = 0; i <= raw.size();) {
    const size_t z = std::min(raw.find('\n', i), raw.size());
    sv l = raw.substr(i, z - i);
    i = z + 1;
    if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
    size_t a = 0;
    while (a < l.size() && (l[a] == ' ' || l[a] == '\t')) a++;
    if (markdown) {
      if (l.substr(a, 3) == "///") l.remove_prefix(a + 3);
    } else {
      if (lines.empty() && l.substr(a, 3) == "/**") l.remove_prefix(a + 3);
      else if (a < l.size() && l[a] == '*' && l.substr(a, 2) != "*/") {
        while (a < l.size() && l[a] == '*' && l.substr(a, 2) != "*/") a++;
        l.remove_prefix(a);
      }
      if (l.ends_with("*/")) {
        l.remove_suffix(2);
        while (!l.empty() && l.back() == '*') l.remove_suffix(1);
      }
    }
    lines.push_back(l);
  }
  // the description, then the block tags
  string text, block;
  std::vector<string> blocks;
  bool inTag = false;
  for (sv l : lines) {
    size_t a = 0;
    while (a < l.size() && (l[a] == ' ' || l[a] == '\t')) a++;
    if (a + 1 < l.size() && l[a] == '@' && isalpha((unsigned char)l[a + 1])) {
      if (inTag) blocks.push_back(block);
      block = l.substr(a), inTag = true;
      continue;
    }
    string& to = inTag ? block : text;
    to += '\n', to += l;
  }
  if (inTag) blocks.push_back(block);
  string out;
  if (markdown) {  // as it is, but for the links
    out = text;
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    size_t s = 0;
    while (s < out.size() && (out[s] == '\n' || out[s] == ' ')) s++;
    out.erase(0, s);
    for (size_t i = 0; (i = out.find("\n ", i)) != string::npos; i++) out.erase(i + 1, 1);
  } else {
    out = Plain(text);
  }
  string params, rest;
  for (auto& b : blocks) {
    size_t e = 1;
    while (e < b.size() && isalpha((unsigned char)b[e])) e++;
    const string tag = b.substr(1, e - 1), body = Plain(sv(b).substr(e));
    if (body.empty()) continue;
    const size_t w = body.find_first_of(" \n");
    const string first = body.substr(0, w), after = w == string::npos ? "" : body.substr(w + 1);
    if (tag == "param") params += "\n" + first + (after.empty() ? "" : ": " + after);
    else if (tag == "return") rest += "\nReturns: " + body;
    else if (tag == "throws" || tag == "exception") rest += "\nThrows " + first + (after.empty() ? "" : ": " + after);
    else if (tag == "deprecated") rest += "\nDeprecated: " + body;
    else if (tag == "since") rest += "\nSince: " + body;
  }
  rest = params + rest;
  if (!rest.empty()) out += (out.empty() ? "" : "\n") + (out.empty() ? rest.substr(1) : rest);
  return out;
}
}  // namespace

string Binder::MadeBy(Sym s) {
  const Src& x = SrcOf(s);
  const Span at = D(s).doc;
  string text;
  Parsed p;
  sv t;
  if (x.text) t = *x.text;
  else if (x.jar) x.jar->Text(x.path, text), t = text;
  else if (p = ws.Bodies(x.file); p) t = *p.text;
  if (at.end() > t.size()) return {};
  t = t.substr(at.pos, at.len);
  t = t.substr(0, t.find_first_of("( \t\r\n"));
  return "@" + string(t.substr(std::max(t.rfind('.') + 1, (size_t)1)));  // (npos + 1 is 0)
}

string Binder::DocOf(Sym at) {
  if (const Sym f = SourceOf(at)) at = f;
  std::vector<Sym> todo{at};
  std::unordered_set<uint64_t> seen;
  for (size_t i = 0; i < todo.size() && i < 20 && !Stopped(); i++) {
    const Sym s = todo[i];
    if (!seen.insert((uint64_t)s.src << 32 | s.decl).second) continue;
    const Decl& d = D(s);
    if (!d.doc.empty()) {
      const Src& x = SrcOf(s);
      string text;
      sv t;
      Parsed p;
      if (x.text) t = *x.text;
      else if (x.jar) x.jar->Text(x.path, text), t = text;
      else if (p = ws.Bodies(x.file); p) t = *p.text;
      if (d.doc.end() <= t.size() && t.substr(d.doc.pos, 1) == "/") {
        string r = DocText(t.substr(d.doc.pos, d.doc.len));
        if (!r.empty()) return r;
      }
    }
    if (d.kind != DeclKind::Method || d.flags & (F_Static | F_Private)) continue;
    // without one of its own: that of what it overrides
    const Sym cls = Parent(s);
    if (!cls || !IsType(cls)) continue;
    const Ty self = Self(cls);
    const std::vector<Ty> all = Closure(self);
    std::vector<Member> v;
    for (size_t k = 1; k < all.size(); k++) {
      v.clear();
      OwnMethods(all[k], NameOf(s), v);
      for (auto& m : v)
        if (Overrides(s, self, m.sym, m.site)) todo.push_back(m.sym);
    }
  }
  return {};
}

}  // namespace lang::java
