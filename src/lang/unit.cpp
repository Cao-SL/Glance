// Unit: building, validation and the readable dump (see model.h).
#include "model.h"

namespace lang {

void Unit::Clear() {
  atoms.assign(1, string());
  decls.clear();
  types.assign(1, Type());
  imports.clear();
  lists.clear();
  idents.clear();
  exprs.assign(1, Expr());
  refs.clear();
  bodies = false;
  errors = 0;
}

Builder::Builder(Unit& unit) : u(unit) {
  if (u.atoms.empty() || u.types.empty() || u.exprs.empty()) u.Clear();
  for (Atom i = 0; i < u.atoms.size(); i++) map_.emplace(u.atoms[i], i);
}

Atom Builder::Intern(std::string_view s) {
  if (s.empty()) return 0;
  auto it = map_.find(s);
  if (it != map_.end()) return it->second;
  Atom a = (Atom)u.atoms.size();
  u.atoms.emplace_back(s);
  map_.emplace(u.atoms.back(), a);
  return a;
}

List Builder::AddList(const std::vector<uint32_t>& ids) {
  List l{(uint32_t)u.lists.size(), (uint32_t)ids.size()};
  u.lists.insert(u.lists.end(), ids.begin(), ids.end());
  return l;
}

void Builder::Finish() {
  std::sort(u.idents.begin(), u.idents.end());
  u.idents.erase(std::unique(u.idents.begin(), u.idents.end()), u.idents.end());
  std::stable_sort(u.refs.begin(), u.refs.end(), [](const Ref& a, const Ref& b) { return a.span.pos < b.span.pos; });
}

// ---------------------------------------------------------------- validation
static bool Same(Span a, Span b) { return a.pos == b.pos && a.len == b.len; }

string Validate(const Unit& u, std::string_view text) {
  string out;
  int n = 0;
  auto bad = [&](const char* what, size_t i) {
    if (n++ < 12) out += string(what) + " #" + std::to_string(i) + "\n";
  };
  const size_t len = text.size();
  auto spanOk = [&](Span s) { return (uint64_t)s.pos + s.len <= len; };
  auto in = [&](Span inner, Span outer) { return inner.empty() || (inner.pos >= outer.pos && inner.end() <= outer.end()); };
  auto listOk = [&](List l, size_t limit) {
    if ((uint64_t)l.first + l.count > u.lists.size()) return false;
    for (uint32_t i = 0; i < l.count; i++)
      if (u.lists[l.first + i] >= limit) return false;
    return true;
  };
  // the text at `s` is the identifier `a`: as it is, behind an '@', inside quotes, or written with escapes
  auto nameAt = [&](Span s, Atom a) {
    if (s.empty()) return true;
    if (!spanOk(s) || a >= u.atoms.size()) return false;
    std::string_view t = text.substr(s.pos, s.len), nm = u.atoms[a];
    if (t == nm) return true;
    if (t.size() > 1 && t[0] == '@' && t.substr(1) == nm) return true;
    if (t.size() >= 2 && (t[0] == '"' || t[0] == '\'' || t[0] == '`') && t.substr(1, t.size() - 2) == nm) return true;
    return t.find('\\') != std::string_view::npos;
  };

  if (u.atoms.empty() || !u.atoms[0].empty()) bad("atoms[0] is not the empty string", 0);
  {
    std::unordered_set<std::string_view> seen;
    for (size_t i = 0; i < u.atoms.size(); i++)
      if (!seen.insert(u.atoms[i]).second) bad("atom twice", i);
  }
  if (u.types.empty() || u.types[0].kind != TypeKind::None) bad("types[0] is not None", 0);
  if (u.exprs.empty() || u.exprs[0].kind != ExprKind::None) bad("exprs[0] is not None", 0);
  if (!out.empty()) return out;  // the checks below index into these
  const size_t nd = u.decls.size(), nt = u.types.size(), ne = u.exprs.size(), na = u.atoms.size();

  for (size_t i = 0; i < nd; i++) {
    const Decl& d = u.decls[i];
    if (d.name >= na) { bad("decl: name out of range", i); continue; }
    if (d.parent != kNone && d.parent >= i) bad("decl: parent does not come before it", i);
    if (!spanOk(d.span) || !spanOk(d.nameSpan) || !spanOk(d.body) || !spanOk(d.doc) || !spanOk(d.visible))
      bad("decl: span outside the text", i);
    if (!(d.flags & F_Implicit) && !in(d.nameSpan, d.span)) bad("decl: name span outside its span", i);
    if (!in(d.body, d.span)) bad("decl: body outside its span", i);
    if (d.type >= nt) bad("decl: type out of range", i);
    if (!listOk(d.bases, nt)) bad("decl: bases", i);
    if (d.init >= ne || d.lambda >= ne) bad("decl: expression out of range", i);
    if (!listOk(d.returns, ne)) bad("decl: returns", i);
    if ((d.kind == DeclKind::Local || d.kind == DeclKind::Label) && (!(d.flags & F_Local) || d.visible.empty()))
      bad("local: no F_Local / visible", i);
    if (d.lambda && u.exprs[d.lambda].kind != ExprKind::Lambda) bad("decl: lambda is not a Lambda", i);
    if (!u.bodies && (d.init || d.returns.count || d.lambda || d.kind == DeclKind::Local || d.kind == DeclKind::Label))
      bad("decl: body data without Unit::bodies", i);
    bool named = d.kind != DeclKind::Operator && d.kind != DeclKind::Destructor && d.kind != DeclKind::Indexer &&
                 d.kind != DeclKind::Constructor && !(d.flags & F_Implicit);
    if (named && !nameAt(d.nameSpan, d.name)) bad("decl: name span does not hold the name", i);
  }
  for (size_t i = 1; i < nt; i++) {
    const Type& t = u.types[i];
    if (t.kind == TypeKind::None) bad("type: None beyond types[0]", i);
    if (t.name >= na || t.a >= nt || t.b >= nt || t.a == i || t.b == i) { bad("type: field out of range", i); continue; }
    if (!listOk(t.args, nt)) bad("type: args", i);
    if (!spanOk(t.span) || !spanOk(t.nameSpan)) bad("type: span outside the text", i);
    if (t.kind == TypeKind::Object && (t.decl >= nd || u.decls[t.decl].kind != DeclKind::Object))
      bad("type: Object without its Decl", i);
    if (t.kind == TypeKind::Function && t.decl != kNone && (t.decl >= nd || u.decls[t.decl].kind != DeclKind::Function))
      bad("type: Function whose decl is not a Function Decl", i);
    if (t.kind != TypeKind::Object && t.kind != TypeKind::Function && t.decl != kNone)
      bad("type: decl on a type that is neither Object nor Function", i);
    if ((t.kind == TypeKind::Name || t.kind == TypeKind::Qualified || t.kind == TypeKind::Named ||
         t.kind == TypeKind::Predicate || t.kind == TypeKind::Import) &&
        (!t.name || !nameAt(t.nameSpan, t.name)))
      bad("type: name span does not hold the name", i);
    if (t.kind == TypeKind::Qualified && !t.a) bad("type: Qualified without left side", i);
  }
  for (size_t i = 0; i < u.imports.size(); i++) {
    const Import& m = u.imports[i];
    if (m.module >= na || m.name >= na || m.alias >= na || m.type >= nt) { bad("import: field out of range", i); continue; }
    if (m.scope != kNone && (m.scope >= nd || u.decls[m.scope].kind != DeclKind::Namespace)) bad("import: scope", i);
    if (!spanOk(m.span) || !in(m.moduleSpan, m.span) || !in(m.nameSpan, m.span) || !in(m.aliasSpan, m.span))
      bad("import: span", i);
    if (!nameAt(m.nameSpan, m.name) || !nameAt(m.aliasSpan, m.alias)) bad("import: span does not hold the name", i);
  }
  for (size_t i = 0; i < u.idents.size(); i++)
    if (!u.idents[i] || u.idents[i] >= na || (i && u.idents[i] <= u.idents[i - 1])) {
      bad("idents: not sorted, not unique or out of range", i);
      break;
    }
  if (!u.bodies) {
    if (ne != 1 || !u.refs.empty()) bad("exprs / refs without Unit::bodies", 0);
  }
  for (size_t i = 1; i < ne; i++) {
    const Expr& e = u.exprs[i];
    if (e.kind == ExprKind::None) bad("expr: None beyond exprs[0]", i);
    if (e.name >= na || e.a >= ne || e.b >= ne || e.c >= ne || e.type >= nt || e.a == i || e.b == i || e.c == i) {
      bad("expr: field out of range", i);
      continue;
    }
    if (!listOk(e.args, ne) || !listOk(e.targs, nt)) bad("expr: list", i);
    if (!spanOk(e.span) || !spanOk(e.nameSpan)) bad("expr: span outside the text", i);
    if (e.decl != kNone && e.decl >= nd) { bad("expr: decl out of range", i); continue; }
    if (e.kind == ExprKind::Lambda && (e.decl == kNone || u.decls[e.decl].kind != DeclKind::Function))
      bad("expr: Lambda without its Function Decl", i);
    if (e.kind == ExprKind::Object &&
        (e.decl == kNone || (u.decls[e.decl].kind != DeclKind::Object && u.decls[e.decl].kind != DeclKind::Class)))
      bad("expr: Object without its Decl", i);
    if ((e.kind == ExprKind::DeclValue || e.kind == ExprKind::OutArg) && e.decl == kNone) bad("expr: without its Decl", i);
    if (e.kind == ExprKind::OutArg && !e.a) bad("expr: OutArg without its call", i);
    if ((e.kind == ExprKind::NamedArg || e.kind == ExprKind::Label) && !e.name) bad("expr: without a name", i);
    if ((e.kind == ExprKind::Name || e.kind == ExprKind::Member || e.kind == ExprKind::NamedArg ||
         e.kind == ExprKind::Label) &&
        e.name && !nameAt(e.nameSpan, e.name))
      bad("expr: name span does not hold the name", i);
    if (e.kind == ExprKind::Member && !e.a) bad("expr: Member without left side", i);
    if (e.kind == ExprKind::Call && !e.a) bad("expr: Call without callee", i);
  }
  for (size_t i = 0; i < u.refs.size(); i++) {
    const Ref& r = u.refs[i];
    if (r.span.empty() || !spanOk(r.span)) { bad("ref: empty or outside the text", i); continue; }
    if (i && r.span.pos < u.refs[i - 1].span.end()) bad("ref: not sorted or overlapping", i);
    bool ok = false;
    switch (r.kind) {
      case RefKind::Decl: ok = r.id < nd && Same(u.decls[r.id].nameSpan, r.span); break;
      case RefKind::Expr: ok = r.id < ne && Same(u.exprs[r.id].nameSpan, r.span); break;
      case RefKind::Type: ok = r.id < nt && Same(u.types[r.id].nameSpan, r.span); break;
      case RefKind::Import:
        ok = r.id < u.imports.size() && (Same(u.imports[r.id].moduleSpan, r.span) || Same(u.imports[r.id].nameSpan, r.span) ||
                                         Same(u.imports[r.id].aliasSpan, r.span));
        break;
    }
    if (!ok) bad("ref: does not match what it points at", i);
  }
  if (n > 12) out += "... " + std::to_string(n) + " problems\n";
  return out;
}

// ---------------------------------------------------------------- dump
static const char* const kDeclKinds[] = {"Namespace", "Class", "Struct", "Interface", "Enum", "EnumMember", "TypeAlias",
                                         "Delegate", "Function", "Method", "Constructor", "Destructor", "Operator",
                                         "Property", "Indexer", "Event", "Field", "Variable", "Param", "TypeParam",
                                         "Local", "Macro", "Object", "Label"};
static const char* const kFlags[] = {"static", "abstract", "virtual", "override", "readonly", "async", "exported",
                                     "default", "partial", "nobody", "extension", "optional", "rest", "getter", "setter",
                                     "private", "protected", "internal", "local", "implicit", "generator", "ref",
                                     "sealed", "record", "ambient", "const"};
static const char* const kImportKinds[] = {"Namespace", "Static", "Alias", "Named", "Default", "All", "Side", "Reexport",
                                           "ExportName", "Include"};
static const char* const kOps[] = {"?", "arith", "compare", "logical", "coalesce", "comma", "range", "not", "op"};
static const char* const kLits[] = {"lit", "string", "number", "bool", "null", "char", "regex", "undefined"};

static string TypeStr(const Unit& u, TypeId id, int depth = 0);

static string TypeList(const Unit& u, List l, const char* sep, int depth) {
  string s;
  for (uint32_t i = 0; i < l.count && l.first + i < u.lists.size(); i++)
    s += (i ? sep : "") + TypeStr(u, u.lists[l.first + i], depth + 1);
  return s;
}

static string TypeStr(const Unit& u, TypeId id, int depth) {
  if (!id || id >= u.types.size()) return "?";
  if (depth > 8) return "...";
  const Type& t = u.types[id];
  string nm(u.atoms[t.name < u.atoms.size() ? t.name : 0]);
  string args = t.args.count ? "<" + TypeList(u, t.args, ", ", depth) + ">" : "";
  switch (t.kind) {
    case TypeKind::None: return "?";
    case TypeKind::Prim: return nm;
    case TypeKind::Name: return nm + args;
    case TypeKind::Qualified: return TypeStr(u, t.a, depth + 1) + "." + nm + args;
    case TypeKind::Array: return TypeStr(u, t.a, depth + 1) + "[]";
    case TypeKind::Pointer: return TypeStr(u, t.a, depth + 1) + "*";
    case TypeKind::Ref: return TypeStr(u, t.a, depth + 1) + "&";
    case TypeKind::Nullable: return TypeStr(u, t.a, depth + 1) + "?";
    case TypeKind::Tuple: return "(" + TypeList(u, t.args, ", ", depth) + ")";
    case TypeKind::Function:
      return "fn(" + TypeList(u, t.args, ", ", depth) + ") => " + TypeStr(u, t.a, depth + 1) +
             (t.decl != kNone ? " #" + std::to_string(t.decl) : "");
    case TypeKind::Union: return TypeList(u, t.args, " | ", depth);
    case TypeKind::Intersection: return TypeList(u, t.args, " & ", depth);
    case TypeKind::Object: return "{object #" + std::to_string(t.decl) + "}";
    case TypeKind::Literal: return "literal " + nm;
    case TypeKind::TypeOf: return "typeof " + TypeStr(u, t.a, depth + 1);
    case TypeKind::KeyOf: return "keyof " + TypeStr(u, t.a, depth + 1);
    case TypeKind::Index: return TypeStr(u, t.a, depth + 1) + "[" + TypeStr(u, t.b, depth + 1) + "]";
    case TypeKind::Other: return "other(" + TypeList(u, t.args, ", ", depth) + ")";
    case TypeKind::Named: return nm + ": " + TypeStr(u, t.a, depth + 1);
    case TypeKind::Import: return "import(" + nm + ")";
    case TypeKind::Predicate: return nm + " is " + TypeStr(u, t.a, depth + 1);
  }
  return "?";
}

static string ExprStr(const Unit& u, ExprId id, int depth = 0);

static string ExprList(const Unit& u, List l, int depth) {
  string s;
  for (uint32_t i = 0; i < l.count && l.first + i < u.lists.size(); i++)
    s += (i ? ", " : "") + ExprStr(u, u.lists[l.first + i], depth + 1);
  return s;
}

static string ExprStr(const Unit& u, ExprId id, int depth) {
  if (!id || id >= u.exprs.size()) return "_";
  if (depth > 6) return "...";
  const Expr& e = u.exprs[id];
  string nm(u.atoms[e.name < u.atoms.size() ? e.name : 0]);
  auto sub = [&](ExprId x) { return ExprStr(u, x, depth + 1); };
  string targs = e.targs.count ? "<" + TypeList(u, e.targs, ", ", depth) + ">" : "";
  switch (e.kind) {
    case ExprKind::None: return "_";
    case ExprKind::Name: return nm + targs;
    case ExprKind::Member: return sub(e.a) + "." + nm + targs;
    case ExprKind::Call: return sub(e.a) + targs + "(" + ExprList(u, e.args, depth) + ")";
    case ExprKind::New:
      return "new " + TypeStr(u, e.type) + "(" + ExprList(u, e.args, depth) + ")" +
             (e.decl != kNone ? "{object #" + std::to_string(e.decl) + "}" : "");
    case ExprKind::Index: return sub(e.a) + "[" + ExprList(u, e.args, depth) + "]";
    case ExprKind::Literal: return string(kLits[(int)e.lit]) + (nm.empty() ? "" : " " + nm);
    case ExprKind::Lambda: return "lambda #" + std::to_string(e.decl);
    case ExprKind::This: return "this";
    case ExprKind::Base: return "base";
    case ExprKind::Cast: return "cast<" + TypeStr(u, e.type) + ">(" + sub(e.a) + ")";
    case ExprKind::Is: return "is<" + TypeStr(u, e.type) + ">(" + sub(e.a) + ")";
    case ExprKind::Await: return "await " + sub(e.a);
    case ExprKind::Unary: return string(kOps[(int)e.op]) + "(" + sub(e.a) + ")";
    case ExprKind::Binary: return "(" + sub(e.a) + " " + kOps[(int)e.op] + " " + sub(e.b) + ")";
    case ExprKind::Cond: return "(" + sub(e.a) + " ? " + sub(e.b) + " : " + sub(e.c) + ")";
    case ExprKind::Assign: return sub(e.a) + " = " + sub(e.b);
    case ExprKind::Array: return "[" + ExprList(u, e.args, depth) + "]";
    case ExprKind::Object: return "{object #" + std::to_string(e.decl) + "}";
    case ExprKind::Tuple: return "(" + ExprList(u, e.args, depth) + ")";
    case ExprKind::Element: return "element(" + sub(e.a) + ")";
    case ExprKind::Key: return "key(" + sub(e.a) + ")";
    case ExprKind::Spread: return "..." + sub(e.a);
    case ExprKind::Typeof: return "typeof(" + TypeStr(u, e.type) + ")";
    case ExprKind::Default: return "default(" + TypeStr(u, e.type) + ")";
    case ExprKind::Tag: return "<" + sub(e.a) + " " + ExprList(u, e.args, depth) + ">";
    case ExprKind::Template: return "template(" + ExprList(u, e.args, depth) + ")";
    case ExprKind::Other: return "other(" + ExprList(u, e.args, depth) + ")";
    case ExprKind::DeclValue: return "value-of #" + std::to_string(e.decl);
    case ExprKind::NamedArg: return nm + ": " + sub(e.a);
    case ExprKind::OutArg: return "out #" + std::to_string(e.decl);
    case ExprKind::Switch: return "switch(" + sub(e.a) + " => " + ExprList(u, e.args, depth) + ")";
    case ExprKind::Attribute: return "[" + TypeStr(u, e.type) + "(" + ExprList(u, e.args, depth) + ")]";
    case ExprKind::Label: return "label " + nm;
  }
  return "_";
}

string Dump(const Unit& u, std::string_view text) {
  std::vector<uint32_t> starts{0};
  for (size_t i = 0; i < text.size(); i++)
    if (text[i] == '\n') starts.push_back((uint32_t)i + 1);
  auto at = [&](uint32_t pos) {
    size_t li = std::upper_bound(starts.begin(), starts.end(), pos) - starts.begin() - 1;
    return std::to_string(li + 1) + ":" + std::to_string(pos - starts[li] + 1);
  };
  auto atom = [&](Atom a) { return a < u.atoms.size() ? string(u.atoms[a]) : string("<bad atom>"); };
  string s = "unit decls=" + std::to_string(u.decls.size()) + " types=" + std::to_string(u.types.size() - 1) +
             " imports=" + std::to_string(u.imports.size()) + " idents=" + std::to_string(u.idents.size()) +
             " exprs=" + std::to_string(u.exprs.size() - 1) + " refs=" + std::to_string(u.refs.size()) +
             " errors=" + std::to_string(u.errors) + " bodies=" + (u.bodies ? "1" : "0") + "\n";
  if (!u.imports.empty()) s += "imports:\n";
  for (auto& m : u.imports) {
    s += string("  ") + kImportKinds[(int)m.kind] + " module=\"" + atom(m.module) + "\"";
    if (m.name) s += " name=" + atom(m.name);
    if (m.alias) s += " alias=" + atom(m.alias);
    if (m.type) s += " type=" + TypeStr(u, m.type);
    if (m.flags & I_TypeOnly) s += " typeonly";
    if (m.flags & I_Global) s += " global";
    if (m.flags & I_System) s += " system";
    if (m.flags & I_Dynamic) s += " dynamic";
    if (m.scope != kNone) s += " scope=#" + std::to_string(m.scope);
    s += " @" + at(m.span.pos) + "\n";
  }
  s += "decls:\n";
  std::vector<int> depth(u.decls.size(), 0);
  for (size_t i = 0; i < u.decls.size(); i++) {
    const Decl& d = u.decls[i];
    if (d.parent != kNone && d.parent < i) depth[i] = depth[d.parent] + 1;
    s += string(2 + 2 * (size_t)std::min(depth[i], 20), ' ') + "#" + std::to_string(i) + " " + kDeclKinds[(int)d.kind] +
         " " + (d.name ? atom(d.name) : string("(anonymous)"));
    for (int b = 0; b < 26; b++)
      if (d.flags & (1u << b)) s += string(" ") + kFlags[b];
    if (d.kind == DeclKind::Param || d.kind == DeclKind::TypeParam) s += " [" + std::to_string(d.paramIndex) + "]";
    if (d.type) s += " : " + TypeStr(u, d.type);
    if (d.bases.count) s += " bases(" + TypeList(u, d.bases, ", ", 0) + ")";
    if (d.init) s += " = " + ExprStr(u, d.init);
    if (d.returns.count) s += " returns(" + ExprList(u, d.returns, 0) + ")";
    if (d.lambda) s += " of-lambda";
    if (!d.nameSpan.empty()) s += " @" + at(d.nameSpan.pos);
    s += " span " + at(d.span.pos) + "-" + at(d.span.end());
    if (!d.body.empty()) s += " body " + at(d.body.pos) + "-" + at(d.body.end());
    if (!d.visible.empty()) s += " visible " + at(d.visible.pos) + "-" + at(d.visible.end());
    if (!d.doc.empty()) s += " doc " + at(d.doc.pos);
    s += "\n";
  }
  if (u.bodies) {
    s += "refs:\n";
    for (auto& r : u.refs) {
      string what;
      switch (r.kind) {
        case RefKind::Decl:
          what = r.id < u.decls.size() ? string("decl #") + std::to_string(r.id) + " " + kDeclKinds[(int)u.decls[r.id].kind]
                                       : string("decl <bad>");
          break;
        case RefKind::Expr: what = "expr " + ExprStr(u, r.id); break;
        case RefKind::Type: what = "type " + TypeStr(u, r.id); break;
        case RefKind::Import:
          what = r.id < u.imports.size() ? "import \"" + atom(u.imports[r.id].module) + "\"" : string("import <bad>");
          break;
      }
      string tok = (uint64_t)r.span.pos + r.span.len <= text.size() ? string(text.substr(r.span.pos, r.span.len)) : string("<bad span>");
      s += "  " + at(r.span.pos) + " " + tok + " -> " + what + "\n";
    }
  }
  return s;
}

}  // namespace lang
