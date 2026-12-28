// The TypeScript / JavaScript front end: a hand-written tokenizer (lexer.cpp) that a recursive-descent parser drives
// (decls.cpp, exprs.cpp, types.cpp, commonjs.cpp, jsdoc.cpp), with bounded looks ahead (skip.cpp).
//
// Dialects, by file name: .ts .mts .cts and no name = TypeScript; .tsx = TypeScript with JSX; .js .mjs .cjs .jsx =
// JavaScript with JSX, CommonJS and JSDoc types, without TypeScript syntax. ".d." in a TypeScript name = ambient.
//
// How the ambiguous places are decided:
//  - '/': the parser asks for a regular expression where an operand is expected; everywhere else it is a division. Code
//    that is only read over (Skip) goes by the token before: behind an operand it divides; behind "if (..)" and behind
//    the '}' of a block a regular expression starts.
//  - '(': an arrow function when "=>" follows the matching ')', or in TypeScript ": Type =>". One or two tokens rule out
//    nearly every other parenthesis; the ends of the parentheses passed are remembered, so nothing is looked over twice.
//    Between '?' and ':' the form "(a) : T =>" also needs the ':' of the conditional behind it (TypeScript's rule).
//  - '<' where an operand starts: JSX in .tsx and JavaScript, unless (.tsx) it reads <T,> or <T extends U>. In .ts an
//    arrow function when '>' is followed by one, else a cast.
//  - '<' behind an operand: type arguments only in TypeScript, and only when what stands up to the '>' can be types and
//    what follows is '(' or a template, or can not go on an expression ("a < b > (c)" is a call, as in TypeScript).
//    In JavaScript it is always "less than".
//  - Semicolons: a statement ends at ';', '}' or a line break the grammar can not read over. A line break counts before
//    ++ -- ! => as, behind return / break / continue / throw / yield, and behind contextual keywords.
//  - Contextual keywords (type, declare, namespace, async, get, of ...) are names unless the next token makes them what
//    they can be; modifiers of members count as such when a member name follows.
//  - Decorators are expressions; they belong to the span of what they decorate and nothing else refers to them.
//  - "await" is an operator in async functions, at module level and in front of something only an operand can be;
//    "yield" in generators.
//  - Errors: a list or block skips what it can not use and goes on. A name missing behind '.' is noticed when the next
//    line starts with two words (TypeScript's rule) or with if / for / while / switch / try.
//  - JSX: a closing tag that belongs to an element further out closes those inside of it too. Text can not hold a '}', and
//    a line of it that starts, in the first column, like a declaration is taken for one: the elements before are not
//    closed then, and code goes on there.
//  - Nesting is bounded by the stack used (kStack), not by a count: deeper brackets are read over, their names kept.
//
// What the Unit looks like where the model leaves room:
//  - Function types with parameters have a nameless Function Decl (F_NoBody | F_Local | F_Implicit, the span of the type)
//    that holds their Params and TypeParams, in a stub too.
//  - A parameter that is a pattern is a nameless Param; the names in it are Locals. Their `init` starts at a DeclValue.
//  - A stub and a Unit with bodies have the same declarations that are not local (F_Local, or inside of one that is).
//    Objects, classes and functions in expressions a stub does not look into are F_Local therefore. Where the braces of
//    code with errors do not match, the body of a function ends where a stub, which only counts brackets, says (Body).
//  - "visible" of let / const / class is the whole block, not only what follows: closures use names declared below them.
//  - { a } in an object literal: the Ref is the use of the variable a; the Property has the same nameSpan. { a } in a
//    pattern: the Ref is the Local; its init is the Member. "constructor(private x)": the Ref is the Field.
//  - import("m") and import.meta: `a` is a Name "import"; new.target: a Name "new". They have no Ref.
//  - Types: ...T in a tuple is Other(T), an optional element Nullable (of a named one, inside the Named); "this" is a Prim;
//    "extends f()" is an Other with the expression in the class's init.
//  - The names in a decorator are references to expressions, as those behind "new".
//  - "export default foo" and "module.exports = foo" also give an ExportName foo -> default, so that a stub tells.
//  - "exports.a = b" is an ExportName b -> a and no declaration, like "export { b as a }".
//  - "module.exports = v" is a Variable "export=" (nameless span in front of v), or for a class or a name an ExportName
//    leading to it; a nameless class is itself called "export=". "const x = module.exports" makes "x.a = b" an export.
//  - Imports made from require() have I_Global: a package can give require() and import different files. /// <reference
//    lib="x"/> is an Include with I_System | I_Global, types="x" one with I_System.
//  - A conditional type is an Other "?", a mapped one an Other "in" with its modifiers, a template an Other "`"; a function
//    type with "new" in front has the name "new". The Object of a type literal has F_NoBody, that of a value has not.
//  - "this.x = v" in a method of a JavaScript class makes an implicit Field behind the class's own members, out of text
//    order. In JavaScript a comment gives types: @type and @param of what follows, and /** @type {T} */ in front of a
//    parameter.
//  - paramIndex of a Class is the number of its "extends" bases; the "implements" ones follow them in bases.
//  - What holds where (conditions, cases, loops, functions that never end) is not in the Unit: ParseFlow (flow.h).
//  - A function around a whole CommonJS or UMD module (FindWrapper) is not there: what it declares directly is at the top
//    of the file, its Params (only with bodies) belong to a nameless Function beside it. Not looked for: AMD's define(..),
//    "var Foo = (function () { .. return Foo })()", modules bundled as functions in a list, and UMD whose header gives
//    "exports" away under another name or sets only exports["Name"].
//  - In a stub the value of a declaration is looked into for object literals, classes and functions only. "x = v as T" and
//    "x = <T>v" give x the type T there; with bodies the Cast in its init does.
#include "parser.h"

namespace lang {
namespace ts {
namespace {
constexpr size_t kStack = 400 * 1024;  // of the thread's 1 MB

uint32_t HashOf(std::string_view v) {
  uint64_t h = v.size() * 0x9E3779B97F4A7C15ull;
  const char* c = v.data();
  size_t l = v.size();
  uint64_t x = 0;
  for (; l > 8; c += 8, l -= 8) {
    memcpy(&x, c, 8);
    h = (h ^ x) * 0xD6E8FEB86659FD93ull;
    h ^= h >> 32;
  }
  x = 0;
  if (l >= 4) {
    uint32_t a, b;
    memcpy(&a, c, 4), memcpy(&b, c + l - 4, 4);
    x = (uint64_t)a << 32 | b;
  } else if (l) {
    x = (uint8_t)c[0] | (uint64_t)(uint8_t)c[l / 2] << 8 | (uint64_t)(uint8_t)c[l - 1] << 16;
  }
  h = (h ^ x) * 0xD6E8FEB86659FD93ull;
  return (uint32_t)(h >> 32);
}

void AppendUtf8(string& o, uint32_t c) {
  if (c < 0x80) o += (char)c;
  else if (c < 0x800) o += (char)(0xC0 | c >> 6), o += (char)(0x80 | (c & 63));
  else if (c < 0x10000) o += (char)(0xE0 | c >> 12), o += (char)(0x80 | (c >> 6 & 63)), o += (char)(0x80 | (c & 63));
  else o += (char)(0xF0 | (c >> 18 & 7)), o += (char)(0x80 | (c >> 12 & 63)), o += (char)(0x80 | (c >> 6 & 63)), o += (char)(0x80 | (c & 63));
}
}  // namespace

Parser::Parser(std::string_view text, const ParseOptions& opt, Unit& unit) : u(unit), cancel(opt.cancel), bodies(opt.bodies) {
  s = text.data(), n = (uint32_t)std::min<size_t>(text.size(), 0x7FFFFFFF);
  wstring name(opt.path.substr(opt.path.find_last_of(L"\\/") + 1));
  for (auto& c : name)
    if (c >= 'A' && c <= 'Z') c += 32;
  js = name.ends_with(L".js") || name.ends_with(L".mjs") || name.ends_with(L".cjs") || name.ends_with(L".jsx");
  jsx = js || name.ends_with(L".tsx");
  dts = !js && name.find(L".d.") != wstring::npos;
  u.Clear();
  u.bodies = bodies;
  size_t names = std::min<size_t>(n / 64, 20000) + 64;
  u.atoms.reserve(names), info.reserve(names);
  info.push_back({});
  slots.assign(1024, 0);
  if (bodies) u.exprs.reserve(n / 24 + 16), u.refs.reserve(n / 24 + 16), u.decls.reserve(n / 200 + 16);
}

Atom Parser::Intern(std::string_view v) {
  if (v.empty()) return 0;
  uint32_t h = HashOf(v), mask = (uint32_t)slots.size() - 1;
  for (uint32_t i = h & mask;; i = (i + 1) & mask) {
    Atom a = slots[i];
    if (!a) {
      a = (Atom)u.atoms.size();
      u.atoms.emplace_back(v);
      info.push_back({h});
      slots[i] = a;
      if (u.atoms.size() * 2 > slots.size()) {
        slots.assign(slots.size() * 4, 0);
        mask = (uint32_t)slots.size() - 1;
        for (Atom b = 1; b < info.size(); b++) {
          uint32_t j = info[b].hash & mask;
          while (slots[j]) j = (j + 1) & mask;
          slots[j] = b;
        }
      }
      return a;
    }
    if (info[a].hash == h && u.atoms[a] == v) return a;
  }
}

Atom Parser::IdentAtom(const Tok& k) {
  std::string_view v(s + k.pos, k.end - k.pos);
  if (!k.esc) return Mark(Intern(v));
  string o;  // a name written with \u0061 or \u{61}
  for (size_t i = 0; i < v.size(); i++) {
    if (v[i] != '\\' || i + 1 >= v.size() || v[i + 1] != 'u') {
      o += v[i];
      continue;
    }
    size_t q = i + 2, stop = q + 4;
    bool br = q < v.size() && v[q] == '{';
    if (br) q++, stop = v.size();
    uint32_t c = 0;
    for (; q < stop && q < v.size() && isxdigit((uint8_t)v[q]); q++) c = c << 4 | (v[q] <= '9' ? v[q] - '0' : (v[q] | 32) - 'a' + 10);
    if (br && q < v.size() && v[q] == '}') q++;
    AppendUtf8(o, c > 0x10FFFF ? 0xFFFD : c);
    i = q - 1;
  }
  return Mark(Intern(o));
}

Atom Parser::StrAtom(const Tok& k) {
  uint32_t a = k.pos + 1, b = k.end;
  if (b > a && s[b - 1] == s[k.pos]) b--;
  return Intern({s + a, b > a ? b - a : 0});
}

// Without its closing quote only the text is the name; an empty one is none.
Name Parser::StrName(const Tok& k) {
  Name nm;
  nm.a = Mark(StrAtom(k)), nm.str = true;
  bool closed = k.end - k.pos >= 2 && s[k.end - 1] == s[k.pos];
  if (nm.a) nm.sp = closed ? k.span() : Span{k.pos + 1, k.end - k.pos - 1};
  return nm;
}

DeclId Parser::NewDecl(DeclKind k, uint32_t flags, uint32_t pos) {
  if (quiet) return kNone;
  Decl d;
  d.kind = k, d.parent = st.owner, d.span.pos = pos;
  d.flags = flags | (st.ambient ? F_Ambient : 0);
  switch (k) {  // members belong to something that says it
    case DeclKind::Field: case DeclKind::Property: case DeclKind::Method: case DeclKind::Constructor: case DeclKind::Indexer:
    case DeclKind::EnumMember: case DeclKind::TypeParam: break;
    default:
      if (hide) d.flags |= F_Local;
  }
  u.decls.push_back(d);
  return (DeclId)u.decls.size() - 1;
}

TypeId Parser::NewType(TypeKind k, uint32_t pos) {
  if (quiet) return 0;
  Type x;
  x.kind = k, x.span.pos = pos;
  u.types.push_back(x);
  return (TypeId)u.types.size() - 1;
}

ExprId Parser::NewExpr(ExprKind k, uint32_t pos) {
  if (!bodies) return 0;
  Expr& x = u.exprs.emplace_back();
  x.kind = k, x.span.pos = pos;
  return (ExprId)u.exprs.size() - 1;
}

void Parser::SetName(DeclId d, const Name& nm, bool ref) {
  if (d == kNone) return;
  Decl& x = u.decls[d];
  x.name = nm.a, x.nameSpan = nm.a ? nm.sp : Span();
  if (ref && nm.a) Ref(nm.sp, RefKind::Decl, d);
  if (x.parent == kNone && nm.a && st.fn == 0 && !(x.flags & F_Local) && info[nm.a].top == kNone) info[nm.a].top = d;
}

List Parser::Take(size_t mark, bool keep) {
  List l;
  if (keep && tmp.size() > mark) {
    l = {(uint32_t)u.lists.size(), (uint32_t)(tmp.size() - mark)};
    u.lists.insert(u.lists.end(), tmp.begin() + mark, tmp.end());
  }
  tmp.resize(mark);
  return l;
}

ExprId Parser::Name1(const Name& nm) {
  ExprId e = NewExpr(ExprKind::Name, nm.sp.pos);
  if (!e) return 0;
  Expr& x = u.exprs[e];
  x.name = nm.a, x.span = x.nameSpan = nm.sp;
  Ref(nm.sp, RefKind::Expr, e);
  return e;
}

ExprId Parser::Member(ExprId a, const Name& nm, uint32_t pos, bool ref) {
  ExprId e = NewExpr(ExprKind::Member, pos);
  if (!e) return 0;
  Expr& x = u.exprs[e];
  x.a = a, x.name = nm.a, x.nameSpan = nm.sp;
  To(x.span, nm.sp.end());
  if (ref) Ref(nm.sp, RefKind::Expr, e);
  return e;
}

ExprId Parser::Un(ExprKind k, Op op, uint32_t pos, ExprId a) {
  ExprId e = NewExpr(k, pos);
  E(e).op = op, E(e).a = a;
  return EndE(e);
}

ExprId Parser::Bin(Op op, uint32_t pos, ExprId a, ExprId b) {
  ExprId e = NewExpr(ExprKind::Binary, pos);
  if (!e) return 0;
  Expr& x = u.exprs[e];
  x.op = op, x.a = a, x.b = b;
  To(x.span, prevEnd);
  return e;
}

Tok Parser::Peek() {
  State sv = Save();
  Next();
  Tok k = t;
  Restore(sv);
  return k;
}

bool Parser::Deep() {
  char here;
  return stackTop && (size_t)(stackTop - &here) > kStack;
}

void Parser::Finish() {
  for (Atom a = 1; a < info.size(); a++)
    if (info[a].ident) u.idents.push_back(a);
  auto less = [](const lang::Ref& a, const lang::Ref& b) { return a.span.pos < b.span.pos; };
  if (!std::is_sorted(u.refs.begin(), u.refs.end(), less)) std::stable_sort(u.refs.begin(), u.refs.end(), less);
  size_t out = 0;
  for (size_t i = 0; i < u.refs.size(); i++)
    if (!out || u.refs[i].span.pos >= u.refs[out - 1].span.end()) u.refs[out++] = u.refs[i];
  u.refs.resize(out);

  // export { a }: a is visible outside
  for (auto& im : u.imports)
    if (im.kind == ImportKind::ExportName && im.scope == kNone && im.name && im.name == im.alias)
      if (DeclId d = NewTopLevel(im.name); d != kNone) u.decls[d].flags |= F_Exported;
  // several interfaces / namespaces / classes / enums of one name are one thing
  std::unordered_map<uint64_t, DeclId> seen;
  for (DeclId i = 0; i < u.decls.size(); i++) {
    Decl& d = u.decls[i];
    if ((d.kind != DeclKind::Interface && d.kind != DeclKind::Namespace && d.kind != DeclKind::Class && d.kind != DeclKind::Enum) || !d.name) continue;
    auto [it, fresh] = seen.emplace((uint64_t)d.parent << 32 | d.name, i);
    if (!fresh) d.flags |= F_Partial, u.decls[it->second].flags |= F_Partial;
  }
}

bool Parser::Run() {
  char here;
  stackTop = &here;
  if (n >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) p = 3;
  if (At(p) == '#' && At(p + 1) == '!')
    while (p < n && s[p] != '\n') p++;
  st.ambient = dts;
  // /// <reference path="x" />, <reference types="node" /> at the top
  for (uint32_t q = p; !js && q < n;) {
    while (q < n && (s[q] == ' ' || s[q] == '\t' || s[q] == '\r' || s[q] == '\n')) q++;
    if (At(q) == '/' && At(q + 1) == '*') {  // the licence above them
      q += 2;
      while (q < n && !(s[q] == '*' && At(q + 1) == '/')) q++;
      q = std::min(q + 2, n);
      continue;
    }
    if (At(q) != '/' || At(q + 1) != '/') break;
    const char* e = (const char*)memchr(s + q, '\n', n - q);
    uint32_t end = e ? (uint32_t)(e - s) : n;
    std::string_view line(s + q, end - q);
    if (line.starts_with("///") && line.find("<reference") != std::string_view::npos)
      for (const char* key : {"path=", "types=", "lib="}) {
        size_t at = line.find(key);
        if (at == std::string_view::npos) continue;
        at += strlen(key);
        size_t z = at < line.size() && (line[at] == '"' || line[at] == '\'') ? line.find(line[at], at + 1) : std::string_view::npos;
        if (z == std::string_view::npos || z == at + 1) continue;
        Import& im = NewImport(ImportKind::Include, key[0] == 't' ? I_System : key[0] == 'l' ? I_System | I_Global : 0, q);
        Atom a = Intern(line.substr(at + 1, z - at - 1));
        im.module = a, im.moduleSpan = {q + (uint32_t)at, (uint32_t)(z - at) + 1}, im.span = {q, (uint32_t)line.size()};
        Ref(im.moduleSpan, RefKind::Import, (uint32_t)u.imports.size() - 1);
      }
    q = end;
  }
  Next();
  Module();
  if (cancel && cancel->load(std::memory_order_relaxed)) return false;
  Finish();
  // Units are kept: without what the vectors grew too far
  auto fit = [](auto& v) {
    if (v.capacity() - v.size() > v.size() / 16) v.shrink_to_fit();
  };
  fit(u.atoms), fit(u.decls), fit(u.types), fit(u.imports), fit(u.lists), fit(u.idents), fit(u.exprs), fit(u.refs);
  return true;
}

bool ParseFlow(std::string_view text, const ParseOptions& opt, Flow& out) {
  Unit u;
  Parser p(text, opt, u);
  p.flow = &out;
  const bool ok = p.Run();
  std::sort(out.endless.begin(), out.endless.end());
  std::sort(out.bare.begin(), out.bare.end());
  return ok;
}

}  // namespace ts

namespace {
class TypeScript final : public Frontend {
 public:
  const wchar_t* Name() const override { return L"TypeScript / JavaScript"; }
  std::vector<const wchar_t*> LangIds() const override { return {L"typescript", L"javascript"}; }
  bool Parse(std::string_view text, const ParseOptions& opt, Unit& out) const override {
    return ts::Parser(text, opt, out).Run();
  }
};
}  // namespace

const Frontend* TypeScriptFrontend() {
  static const TypeScript fe;
  return &fe;
}
}  // namespace lang
