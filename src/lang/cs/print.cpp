// Types, signatures and documentation comments as text (see binder.h).
#include "binder.h"
#include "lexer.h"

namespace lang::cs {

static const char* Keyword(Special s) {
  switch (s) {
    case S_Object: return "object"; case S_Void: return "void"; case S_Bool: return "bool"; case S_Char: return "char";
    case S_SByte: return "sbyte"; case S_Byte: return "byte"; case S_Short: return "short"; case S_UShort: return "ushort";
    case S_Int: return "int"; case S_UInt: return "uint"; case S_Long: return "long"; case S_ULong: return "ulong";
    case S_NInt: return "nint"; case S_NUInt: return "nuint"; case S_Float: return "float"; case S_Double: return "double";
    case S_Decimal: return "decimal"; case S_String: return "string";
    default: return nullptr;
  }
}

string Binder::Str(TyP t, int depth) {
  if (!t || depth > 10) return "?";
  auto list = [&](std::span<const TyP> a) {
    string s;
    for (size_t i = 0; i < a.size(); i++) s += (i ? ", " : "") + Str(a[i], depth + 1);
    return s;
  };
  switch (t->k) {
    case TK::Named: {
      if (const char* k = Keyword(t->def->special)) return k;
      if (t->def->special == S_Nullable && t->args.size() == 1) return Str(t->args[0], depth + 1) + "?";
      string s;
      size_t own = t->def->arity, outer = t->args.size() - std::min(own, t->args.size());
      if (t->def->outer) {
        Ty o;
        o.k = TK::Named, o.def = t->def->outer, o.args = t->args.first(outer);
        s = Str(&o, depth + 1) + ".";
      }
      s += t->def->name;
      if (own) s += "<" + list(t->args.subspan(outer)) + ">";
      return s;
    }
    case TK::Missing: return string(t->name) + (t->args.empty() ? "" : "<" + list(t->args) + ">");
    case TK::Param: return string(t->name);
    case TK::Array: return Str(t->elem, depth + 1) + "[]";
    case TK::Pointer: return Str(t->elem, depth + 1) + "*";
    case TK::Tuple: {
      string s = "(";
      for (size_t i = 0; i < t->args.size(); i++) {
        s += (i ? ", " : "") + Str(t->args[i], depth + 1);
        if (i < t->names.size() && !t->names[i].empty()) s += " " + string(t->names[i]);
      }
      return s + ")";
    }
    case TK::FnPtr: return "delegate*<" + list(t->args) + (t->args.empty() ? "" : ", ") + Str(t->elem, depth + 1) + ">";
    case TK::Dynamic: return "dynamic";
    case TK::Anon: {
      string s = "{ ";
      Src* o = t->owner.s;
      bool first = true;
      int n = 0;
      for (DeclId c = o->First(t->owner.d); c != kNone; c = o->Next(c)) {
        if (o->u->decls[c].kind != DeclKind::Property) continue;
        s += (first ? "" : ", ") + Str((size_t)n < t->args.size() ? t->args[n] : unknown_, depth + 1) + " " + string(o->Str(o->u->decls[c].name));
        first = false, n++;
      }
      return "new " + s + " }";
    }
    default: return "?";
  }
}

// A type as the source writes it.
string Binder::TypeText(Src* s, TypeId id, int depth) {
  if (!id || depth > 12) return "?";
  const Type& t = s->u->types[id];
  auto list = [&] {
    string o;
    for (uint32_t i = 0; i < t.args.count; i++) {
      TypeId a = s->u->lists[t.args.first + i];
      o += (i ? ", " : "") + (a ? TypeText(s, a, depth + 1) : string());
    }
    return o;
  };
  switch (t.kind) {
    case TypeKind::Prim: return string(s->Str(t.name));
    case TypeKind::Name: return string(s->Str(t.name)) + (t.args.count ? "<" + list() + ">" : "");
    case TypeKind::Qualified: {
      string own = string(s->Str(t.name)) + (t.args.count ? "<" + list() + ">" : "");
      if (s->file != kNone) return TypeText(s, t.a, depth + 1) + "." + own;
      // an assembly's types are fully qualified: without the namespace, as code would write it
      TyP l = TypeAt(s, id, kNone);
      return l->k == TK::Named && l->def->outer ? TypeText(s, t.a, depth + 1) + "." + own : own;
    }
    case TypeKind::Array: return TypeText(s, t.a, depth + 1) + "[]";
    case TypeKind::Pointer: return TypeText(s, t.a, depth + 1) + "*";
    case TypeKind::Ref: return "ref " + TypeText(s, t.a, depth + 1);
    case TypeKind::Nullable: return TypeText(s, t.a, depth + 1) + "?";
    case TypeKind::Tuple: return "(" + list() + ")";
    case TypeKind::Named: return TypeText(s, t.a, depth + 1) + " " + string(s->Str(t.name));
    case TypeKind::Function: return "delegate*<" + list() + (t.args.count ? ", " : "") + TypeText(s, t.a, depth + 1) + ">";
    default: return "?";
  }
}

string Binder::Name(TypeSym* t) {
  string s;
  if (t->outer) s = Name(t->outer) + ".";
  if (const char* k = Keyword(t->special); k && !t->outer) return k;
  s += t->name;
  if (t->arity) {
    s += "<";
    for (size_t i = t->params.size() - t->arity, n = i; i < t->params.size(); i++) s += (i > n ? ", " : "") + string(t->params[i]->name);
    s += ">";
  }
  return s;
}

namespace {
bool Generic(TyP in) {  // constructed with arguments that are not its own parameters
  if (!in || in->k != TK::Named) return false;
  return in != in->def->self && !in->args.empty();
}
}  // namespace

// name(parameters), with types as written unless arguments are known
static string Signature(Binder& b, const MemberRef& m, const std::vector<TyP>* targs, bool full) {
  const Decl& d = *m.s;
  std::vector<net::Detail> details;  // of a library type, when a default value is shown
  std::shared_ptr<const string> text;
  auto standard = [&](const ParamInfo& p) -> string {
    const Sym q = p.sym;
    if (q.s->lib) {
      if (details.empty()) details = q.s->lib->Details(q.s->libId);
      return q.d < details.size() && !details[q.d].value.empty() ? details[q.d].value : "default";
    }
    if (!text) text = q.s->text ? q.s->text : b.Ws()->Bodies(q.s->file).text;
    sv t = text && q->span.end() <= text->size() ? sv(*text).substr(q->span.pos, q->span.len) : sv();
    size_t eq = t.find('=', q->nameSpan.end() - q->span.pos);
    if (eq == t.npos) return "...";
    t.remove_prefix(std::min(t.find_first_not_of(" \t\r\n", eq + 1), t.size()));
    return t.size() > 80 || t.find('\n') != t.npos ? "..." : string(t);
  };
  const Sig& g = b.SigOf(m.s);
  string s;
  const bool subst = Generic(m.in) || (targs && !targs->empty());
  auto type = [&](const ParamInfo& p) {
    return subst ? b.Str(b.Subst(p.ty, m.in, &g.tparams, targs ? targs : &g.tparams)) : b.TypeText(p.sym.s, p.sym->type);
  };
  if (!g.tparams.empty()) {
    s += "<";
    for (size_t i = 0; i < g.tparams.size(); i++) s += (i ? ", " : "") + (targs && i < targs->size() ? b.Str((*targs)[i]) : string(g.tparams[i]->name));
    s += ">";
  }
  s += d.kind == DeclKind::Indexer ? "[" : "(";
  for (size_t i = 0; i < g.params.size(); i++) {
    const ParamInfo& p = g.params[i];
    if (i) s += ", ";
    if (i == 0 && g.receiver) s += "this ";
    if (p.flags & F_Rest) s += "params ";
    if (p.flags & F_Ref) s += p.flags & F_Setter ? "out " : p.flags & F_Readonly ? "in " : "ref ";
    s += type(p);
    if (!p.name.empty()) s += " " + string(p.name);
    if (full && p.flags & F_Optional) s += " = " + standard(p);
  }
  return s + (d.kind == DeclKind::Indexer ? "]" : ")");
}

string Binder::Label(const MemberRef& m, const std::vector<TyP>* targs) {
  const Decl& d = *m.s;
  string name(m.s.s->Str(d.name));
  auto full = [&](TypeSym* t) { return t->ns.empty() || Keyword(t->special) ? Name(t) : string(t->ns) + "." + Name(t); };  // object, not System.object
  if (d.kind == DeclKind::Namespace) return string(NsOf(m.s.s, m.s.d));
  if (IsTypeKind(d.kind)) {
    TypeSym* t = TypeOfDecl(m.s);
    return full(t);
  }
  if (d.flags & F_Local || d.kind == DeclKind::TypeParam) {
    if (d.kind == DeclKind::Function) return name + Signature(*this, m, targs, false);
    return name;
  }
  TypeSym* t = d.parent != kNone && m.s.s->u->decls[d.parent].kind == DeclKind::Object ? nullptr : EnclosingType(m.s);
  string owner = t ? full(t) : string();
  switch (d.kind) {
    case DeclKind::Constructor: return owner + "." + string(t ? t->name : name) + Signature(*this, m, nullptr, false);
    case DeclKind::Destructor: return owner + ".~" + name + "()";
    case DeclKind::Operator: return owner + "." + (name == "operator" ? "operator " + TypeText(m.s.s, d.type) : "operator " + name) + Signature(*this, m, nullptr, false);
    case DeclKind::Method: return owner + "." + name + Signature(*this, m, targs, false);
    case DeclKind::Indexer: return owner + ".this" + Signature(*this, m, nullptr, false);
    default: return owner.empty() ? name : owner + "." + name;
  }
}

static string Modifiers(const Decl& d, bool inInterface, bool type) {
  string s;
  const uint32_t f = d.flags;
  if (!inInterface && !(d.bases.count && !type && f & F_Private)) {
    if (f & F_Private) s += f & F_Protected ? "private protected " : "private ";
    else if (f & F_Protected) s += f & F_Internal ? "protected internal " : "protected ";
    else if (f & F_Internal) s += "internal ";
    else s += "public ";
  }
  if (f & F_Const) return s + "const ";
  if (f & F_Static) s += "static ";
  if (f & F_Abstract && !inInterface && d.kind != DeclKind::Interface) s += "abstract ";
  if (f & F_Sealed) s += "sealed ";
  if (f & F_Override) s += "override ";
  else if (f & F_Virtual) s += "virtual ";
  if (f & F_Readonly) s += "readonly ";
  if (f & F_Async) s += "async ";
  return s;
}

// Is the setter of a property "init"? The Unit does not say which of the two it is: the text does.
static bool InitOnly(Binder& b, Sym x) {
  if (x.s->lib) {
    const auto details = x.s->lib->Details(x.s->libId);
    return x.d < details.size() && details[x.d].flags & net::D_InitOnly;
  }
  if (x->flags & F_Implicit) {  // a parameter of a record
    const TypeSym* t = b.EnclosingType(x);
    return t && t->flags & F_Record && (t->kind != DeclKind::Struct || t->flags & F_Readonly);
  }
  const auto text = b.Cur() && b.Cur()->file == x.s->file ? b.Cur()->text : b.Ws()->Bodies(x.s->file).text;
  const Span at = x->body;
  if (!text || at.end() > text->size()) return false;
  const sv t = sv(*text).substr(at.pos, at.len);
  auto word = [](char c) { return isalnum((unsigned char)c) || c == '_' || c == '@' || (unsigned char)c >= 0x80; };
  int depth = 0;
  bool value = false;  // behind the => of an accessor
  for (size_t i = 0; i < t.size(); i++) {
    const char c = t[i];
    if (c == '/' && i + 1 < t.size() && (t[i + 1] == '/' || t[i + 1] == '*')) {
      const bool line = t[i + 1] == '/';
      const size_t z = t.find(line ? "\n" : "*/", i + 2);
      if (z == t.npos) return false;
      i = z + (line ? 0 : 1);
    } else if (c == '"' || c == '\'') {
      for (i++; i < t.size() && t[i] != c && t[i] != '\n'; i++) i += t[i] == '\\';
    } else if (c == '{' || c == '(' || c == '[') {
      depth++;
    } else if (c == '}' || c == ')' || c == ']') {
      depth--;
    } else if (depth == 1 && c == ';') {
      value = false;
    } else if (depth == 1 && c == '=') {
      value = true;
    } else if (word(c)) {
      size_t z = i + 1;
      while (z < t.size() && word(t[z])) z++;
      if (depth == 1 && !value && t.substr(i, z - i) == "init") return true;
      i = z - 1;
    }
  }
  return false;
}

// The declaration in C# syntax, on one line: "public T? Repo<T>.Find(int id)", "(local) decimal total".
string Binder::Describe(const MemberRef& m, TyP type, const std::vector<TyP>* targs) {
  const Decl& d = *m.s;
  Src* s = m.s.s;
  string name(s->Str(d.name));
  if (d.kind == DeclKind::Namespace) return "namespace " + string(NsOf(s, m.s.d));
  if (IsTypeKind(d.kind)) {
    TypeSym* t = TypeOfDecl(m.s);
    Decl all = d;
    all.flags = t->flags;
    string o = Modifiers(all, false, true);
    if (d.kind == DeclKind::Enum) o = o.substr(0, o.find("static "));
    if (d.kind == DeclKind::Delegate) {
      const Sig& g = SigOf(m.s);
      return o + "delegate " + (type && type->k == TK::Named ? Str(Subst(g.ret, type)) : TypeText(s, d.type)) + " " + (type ? Str(type) : Name(t)) +
             Signature(*this, {m.s, type}, nullptr, true);
    }
    const char* k = d.kind == DeclKind::Interface ? "interface " : d.kind == DeclKind::Enum ? "enum " : d.kind == DeclKind::Struct ? "struct " : "class ";
    if (t->flags & F_Record) o += d.kind == DeclKind::Struct ? "record " : "", k = d.kind == DeclKind::Struct ? "struct " : "record ";
    o += k + (t->ns.empty() ? string() : string(t->ns) + ".");
    if (type && type->k == TK::Named && Generic(type)) return o + Str(type);
    return o + Name(t);
  }
  if (d.kind == DeclKind::TypeParam) {
    Sym owner{s, d.parent};
    string of;
    if (d.parent != kNone) of = IsTypeKind(owner->kind) && !IsBlock(*owner) ? " in " + Name(TypeOfDecl(Canon(owner))) : " in " + string(s->Str(owner->name));
    return "(type parameter) " + name + of;
  }
  auto written = [&] {
    if (type && Known(type) && (Generic(m.in) || !d.type || (targs && !targs->empty()))) return Str(type);
    if (d.type) return TypeText(s, d.type);
    return type && type->k != TK::Unknown ? Str(type) : string("var");
  };
  if (d.kind == DeclKind::Local) return string(d.flags & F_Const ? "(local constant) " : "(local) ") + (d.flags & F_Ref ? "ref " : "") + written() + " " + name;
  if (d.kind == DeclKind::Label) return "(label) " + name;
  if (d.kind == DeclKind::Param) {
    string mods = d.flags & F_Rest ? "params " : d.flags & F_Ref ? (d.flags & F_Setter ? "out " : d.flags & F_Readonly ? "in " : "ref ") : "";
    return "(parameter) " + mods + written() + " " + name;
  }
  if (d.kind == DeclKind::Function) return string(d.flags & F_Static ? "static " : "") + (d.flags & F_Async ? "async " : "") + "(local function) " + TypeText(s, d.type) + " " + name + Signature(*this, m, targs, true);
  TypeSym* t = EnclosingType(m.s);
  string owner = Generic(m.in) ? Str(m.in) : t ? Name(t) : string();
  if (m.in && m.in->k == TK::Anon) return written() + " " + name + " { get; }";
  if (!owner.empty()) owner += ".";
  string mods = Modifiers(d, t && t->kind == DeclKind::Interface, false);
  switch (d.kind) {
    case DeclKind::EnumMember: return owner + name;
    case DeclKind::Constructor: return mods + owner + string(t ? t->name : sv(name)) + Signature(*this, m, nullptr, true);
    case DeclKind::Destructor: return "~" + name + "()";
    case DeclKind::Operator:
      if (name == "operator") return mods + (d.flags & F_Optional ? "implicit" : "explicit") + " operator " + TypeText(s, d.type) + Signature(*this, m, nullptr, true);
      return mods + TypeText(s, d.type) + " " + owner + "operator " + name + Signature(*this, m, nullptr, true);
    case DeclKind::Method: return mods + written() + " " + owner + name + Signature(*this, m, targs, true);
    case DeclKind::Indexer: case DeclKind::Property: {
      const string set = !(d.flags & F_Setter) ? "" : InitOnly(*this, m.s) ? "init; " : "set; ";
      const string acc = string(" { ") + (d.flags & F_Getter || set.empty() ? "get; " : "") + set + "}";
      return mods + written() + " " + owner + (d.kind == DeclKind::Indexer ? "this" + Signature(*this, m, nullptr, true) : name) + acc;
    }
    case DeclKind::Event: return mods + "event " + written() + " " + owner + name;
    default: return mods + written() + " " + owner + name;
  }
}

// ---------------------------------------------------------------- documentation comments
static string Attribute(sv tag, sv name) {
  for (size_t i = 0; (i = tag.find(name, i)) != tag.npos; i += name.size()) {
    size_t q = tag.find_first_of("\"'", i);
    if (q == tag.npos) return {};
    if (tag.substr(i + name.size(), q - i - name.size()).find_first_not_of(" =\t") != sv::npos) continue;
    size_t z = tag.find(tag[q], q + 1);
    return string(tag.substr(q + 1, z == tag.npos ? z : z - q - 1));
  }
  return {};
}

string TidyDoc(sv raw, bool& inherit) {
  // the text without the comment signs
  string xml;
  bool block = raw.starts_with("/*");
  for (size_t i = 0; i < raw.size();) {
    size_t z = std::min(raw.find('\n', i), raw.size());
    sv l = raw.substr(i, z - i);
    i = z + 1;
    auto trim = [&] {
      while (!l.empty() && isspace((unsigned char)l.front())) l.remove_prefix(1);
      while (!l.empty() && isspace((unsigned char)l.back())) l.remove_suffix(1);
    };
    trim();
    if (block) {
      if (l.starts_with("/**")) l.remove_prefix(3);
      if (l.ends_with("*/")) l.remove_suffix(2);
      if (l.starts_with("*")) l.remove_prefix(1);
    } else if (l.starts_with("///")) {
      l.remove_prefix(3);
    }
    if (l.starts_with(" ")) l.remove_prefix(1);
    xml += string(l) + "\n";
  }
  string out;
  bool code = false;
  auto line = [&](int n) {  // at least n line ends
    while (!out.empty() && (out.back() == ' ')) out.pop_back();
    int have = 0;
    while (have < (int)out.size() && out[out.size() - 1 - (size_t)have] == '\n') have++;
    if (!out.empty())
      for (; have < n; have++) out += '\n';
  };
  for (size_t i = 0; i < xml.size();) {
    char c = xml[i];
    if (c == '<') {
      size_t z = xml.find('>', i);
      if (z == string::npos) break;
      sv tag = sv(xml).substr(i + 1, z - i - 1);
      i = z + 1;
      bool end = tag.starts_with("/");
      sv name = tag.substr(end, tag.find_first_of(" \t\r\n/", end) - end);
      if (name == "param" || name == "typeparam" || name == "exception") {
        if (!end) line(1), out += name == "exception" ? "Throws " + [&] { string v = Attribute(tag, "cref"); return v.size() > 2 && v[1] == ':' ? v.substr(2) : v; }() + ": " : Attribute(tag, "name") + ": ";
      } else if (name == "returns") {
        if (!end) line(1), out += "Returns: ";
      } else if (name == "value") {
        if (!end) line(1), out += "Value: ";
      } else if (name == "remarks" || name == "example" || name == "para" || name == "summary") {
        line(name == "summary" ? 1 : 2);
      } else if (name == "br") {
        line(1);
      } else if (name == "item" || name == "listheader") {
        if (!end) line(1), out += "- ";
      } else if (name == "term") {
        if (end) out += " ";
      } else if (name == "see" || name == "seealso") {
        if (!end) {
          string v = Attribute(tag, "cref");
          if (v.empty()) v = Attribute(tag, "langword");
          if (v.empty() && tag.ends_with("/")) v = Attribute(tag, "href");
          if (v.size() > 2 && v[1] == ':') {  // a resolved id: the last part of the name
            v = v.substr(2, v.find('(') == string::npos ? string::npos : v.find('(') - 2);
            v = v.substr(v.rfind('.') + 1);
            if (size_t t = v.find('`'); t != string::npos) v.resize(t);
          }
          for (char& ch : v) ch = ch == '{' ? '<' : ch == '}' ? '>' : ch;
          if (tag.ends_with("/")) out += v;
        }
      } else if (name == "paramref" || name == "typeparamref") {
        out += Attribute(tag, "name");
      } else if (name == "code") {
        code = !end;
        line(1);
      } else if (name == "inheritdoc") {
        inherit = true;
      } else if (tag.starts_with("![CDATA[")) {
        size_t e = xml.find("]]>", i > tag.size() ? i - tag.size() : 0);
        size_t from = z - tag.size() + 8;
        if (e == string::npos) e = xml.size();
        out += xml.substr(from, e - from);
        i = std::min(e + 3, xml.size());
      }
      continue;
    }
    if (c == '&') {
      static const std::pair<sv, char> kEnt[] = {{"&lt;", '<'}, {"&gt;", '>'}, {"&amp;", '&'}, {"&quot;", '"'}, {"&apos;", '\''}};
      bool done = false;
      for (auto& [e, ch] : kEnt)
        if (sv(xml).substr(i).starts_with(e)) out += ch, i += e.size(), done = true;
      if (done) continue;
    }
    i++;
    if (!code && (c == '\n' || c == '\r' || c == '\t' || c == ' ')) {
      if (!out.empty() && out.back() != ' ' && out.back() != '\n') out += ' ';
    } else {
      out += c;
    }
  }
  while (!out.empty() && isspace((unsigned char)out.back())) out.pop_back();
  size_t a = out.find_first_not_of(" \n");
  return a == string::npos ? string() : out.substr(a);
}

string Written(sv name) {
  static const std::unordered_set<sv> reserved = {
#define X(n) #n,
      CS_RESERVED(X)
#undef X
  };
  return (reserved.count(name) ? "@" : "") + string(name);
}

string Binder::DocText(Sym x) {
  for (int hops = 0; x && hops < 8; hops++) {
    x = Canon(x);
    const bool lib = x.s->lib != nullptr;
    Span at = x->doc;
    if (at.empty() && IsTypeKind(x->kind))  // the part that has one
      for (Sym p : TypeOfDecl(x)->parts)
        if (at.empty() && !p->doc.empty()) at = p->doc, x = p;
    if (at.empty())
      if (auto* other = OtherParts(x))
        for (Sym p : *other)
          if (at.empty() && !p->doc.empty()) at = p->doc, x = p;
    bool inherit = false;
    string out;
    if (lib) {
      auto details = x.s->lib->Details(x.s->libId);
      if (x.d >= details.size()) return {};
      string raw = x.s->lib->Doc(x.s->libId, details[x.d].docId);
      out = TidyDoc(raw, inherit);
      inherit |= raw.empty() && x->flags & F_Override;
    } else if (!at.empty()) {
      std::shared_ptr<const string> text = cur_ && cur_->file == x.s->file ? cur_->text : ws_->Bodies(x.s->file).text;
      if (!text || at.end() > text->size()) return {};
      out = TidyDoc(sv(*text).substr(at.pos, at.len), inherit);
    } else {
      inherit = x->flags & F_Override;
    }
    if (!out.empty() || !inherit) return out;
    // what it overrides or implements
    TypeSym* t = EnclosingType(x);
    if (!t || IsTypeKind(x->kind)) return {};
    LoadClosure(t);
    Sym next;
    sv name = x.s->Str(x->name);
    for (TyP b : t->closure) {
      for (Sym c : Declared(b->def, name))
        if (!next && SameSig({x, t->self}, {c, b})) next = c;
      if (next) break;
    }
    x = next;
  }
  return {};
}

}  // namespace lang::cs
