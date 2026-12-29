// The Python front end: a hand-written tokenizer (lexer.cpp) that a recursive-descent parser drives (stmts.cpp, exprs.cpp).
// The syntax is that of Python 3.8 - 3.14 taken together; Python 2 code is read as far as it goes (print x, exec,
// "except E, e:"), with errors counted.
//
// How the places that leave a choice are decided:
//  - match / case / type / _ are names unless the line is a statement of that kind: "match" when the logical line ends in
//    ':' and what follows is not '=' '.' ',' ')' ..., "type" when a name and '=' or '[' follow.
//  - An open bracket ends at a line that starts with a keyword no bracket can hold (def, class, return, import ...): what
//    follows an unfinished call is still read. (for, if, else, from, async ... do not count, they can stand there.)
//  - f-strings: the end is looked for by the rules of 3.12 (the quote may come again inside of a hole); when there is none
//    by those, the string ends at the first quote, as before 3.12.
//  - Indentation: a tab goes to the next multiple of 8. A line between two levels belongs to the inner one.
//  - Nesting is bounded by the stack used (kStack), not by a count: deeper brackets are read over, their names kept.
//
// What the Unit looks like where the model leaves room:
//  - One declaration per name and scope for variables: the first binding (assignment, for, with, import excepted). What
//    is assigned later is a Name expression in an Assign. Functions and classes are declarations each time. An annotation
//    that comes later gives the first one its type.
//  - self.x = v in a method (by the name of its first parameter; also in functions inside of it) makes a Field of the class
//    with F_Implicit, unless the class has a variable x of its own already.
//  - "global x" + assignment, without x at the level of the module: a Variable, behind all others.
//  - Locals: `visible` is the body of the function (Python has no smaller scopes), for the variables of a comprehension the
//    comprehension.  Its first iterable does not see them; it is the first of `args` of the Other "for" in the
//    comprehension's `b`. A Local of a comprehension outside of any function has no parent.
//  - Function flags: F_Static staticmethod; F_Static | F_Ref classmethod; Property with F_Getter / F_Setter; F_Abstract;
//    F_Partial | F_NoBody overload; F_Record: there are other decorators, which may change what it is. The decorators are
//    Attribute expressions with `a` the expression and `decl` what they stand on. A class with F_Record is a dataclass.
//  - Params: F_Rest *args, F_Rest | F_Ref **kwargs, F_Optional with a default value.
//  - F_Internal (imports: I_Global): behind a condition on sys.version_info / sys.platform that does not hold for Python 3.14
//    on Windows, or in the "else" of one that does (TYPE_CHECKING counts as true).
//  - What binds a name again (the declaration is the first one) is an Assign with Op::Comma without a span: the target and
//    the value. The Assign of the statement itself stands beside it.
//  - F_Ambient: in a .pyi. F_Exported: at file level, not starting with '_'.
//  - doc: the docstring; of a variable a string in the line below it.
//  - Types are the annotations: X[A, B] is a Name / Qualified with args; "X | Y" a Union; [A, B] (of Callable) a Tuple with
//    the name "["; None and ... are Prim; strings are read as what they hold, except inside Literal[]; *T is an Other "*";
//    what is no type an Other. A base class that is a call: an Other, and the call is the class's `init`.
//    Unpack / Annotated / ClassVar ... stay as written.
//  - Imports: import a.b.c gives an All for each part ("a", "a.b", "a.b.c", moduleSpan the part); the first, or without the
//    name of the last one, has the alias it binds. from .a.b import c: a Side for each part of the module, then a Named for
//    each name. from m import *: Namespace. The names of a literal __all__: ExportName (alias = name, the span with the
//    quotes); one without a name: more names are added, those of `module`'s __all__ or (no module) unknown ones.
//    Imports in functions (I_Dynamic) are only there with bodies: they bind their name in the function around them.
//  - Values that are not written (their span is empty): Index with a Literal for a, b = v; Element of what "for" goes over;
//    Binary for x += v; Call of a Member __enter__ for "with"; Call of the class for "except E as e" and class patterns.
//  - Array: a list; with the name "set", "dict" (args: key, value, key, value ..; key 0: **value), "generator" (also for
//    comprehensions, which have `b`). Spread with Op::Other: **x. Binary has the operator as its name. Literal: Undefined
//    is "...", Op::Other a bytes string.
//  - yield / global / nonlocal / del: Other with that name.
//  - What holds where, for the resolver: Other expressions whose span is a block. "if": reached only when `a` is true (lit
//    Bool) or false (lit Null); "loop", "try", "case": may be left out (or come again); "rest": as "if" for what follows an
//    assert or a block that leaves (no block of its own). Op::Other: the block never goes on behind itself.
#include "parser.h"

namespace lang {
namespace py {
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
}  // namespace

Parser::Parser(std::string_view text, const ParseOptions& opt, Unit& unit) : u(unit), cancel(opt.cancel), bodies(opt.bodies) {
  s = text.data(), n = (uint32_t)std::min<size_t>(text.size(), 0x7FFFFFFF);
  stubFile = opt.path.size() > 4 && (opt.path.ends_with(L".pyi") || opt.path.ends_with(L".PYI"));
  u.Clear();
  u.bodies = bodies;
  const size_t names = std::min<size_t>(n / 64, 20000) + 64;
  u.atoms.reserve(names), info_.reserve(names);
  info_.push_back({});
  slots_.assign(1024, 0), bound_.assign(256, {});
  if (bodies) u.exprs.reserve(n / 12 + 16), u.refs.reserve(n / 14 + 16), u.decls.reserve(n / 200 + 16);
  else u.exprs.reserve(256);
}

Atom Parser::Intern(std::string_view v) {
  if (v.empty()) return 0;
  const uint32_t h = HashOf(v);
  uint32_t mask = (uint32_t)slots_.size() - 1;
  for (uint32_t i = h & mask;; i = (i + 1) & mask) {
    Atom a = slots_[i];
    if (!a) {
      a = (Atom)u.atoms.size();
      u.atoms.emplace_back(v);
      info_.push_back({h});
      slots_[i] = a;
      if (u.atoms.size() * 2 > slots_.size()) {
        slots_.assign(slots_.size() * 4, 0);
        mask = (uint32_t)slots_.size() - 1;
        for (Atom b = 1; b < info_.size(); b++) {
          uint32_t j = info_[b].hash & mask;
          while (slots_[j]) j = (j + 1) & mask;
          slots_[j] = b;
        }
      }
      return a;
    }
    if (info_[a].hash == h && u.atoms[a] == v) return a;
  }
}

// ---------------------------------------------------------------- nodes
DeclId Parser::NewDecl(DeclKind k, uint32_t flags, uint32_t pos, DeclId parent) {
  Decl d;
  d.kind = k, d.parent = parent, d.span.pos = pos;
  d.flags = flags | (stubFile ? F_Ambient : 0) | (dead_ ? F_Internal : 0);
  u.decls.push_back(d);
  keepTypes_ = u.types.size(), keepLists_ = u.lists.size();
  return (DeclId)u.decls.size() - 1;
}

TypeId Parser::NewType(TypeKind k, uint32_t pos) {
  Type x;
  x.kind = k, x.span.pos = pos;
  u.types.push_back(x);
  return (TypeId)u.types.size() - 1;
}

ExprId Parser::NewExpr(ExprKind k, uint32_t pos) {
  Expr& x = u.exprs.emplace_back();
  x.kind = k, x.span.pos = pos;
  return (ExprId)u.exprs.size() - 1;
}

ExprId Parser::Expr1(ExprKind k, uint32_t pos, ExprId a, ExprId b, Op op, Atom name) {
  const ExprId e = NewExpr(k, pos);
  Expr& x = E(e);
  x.a = a, x.b = b, x.op = op, x.name = name;
  return EndE(e);
}

List Parser::Take(size_t mark) {
  List l{(uint32_t)u.lists.size(), (uint32_t)(tmp.size() - mark)};
  if (!l.count) return {};
  u.lists.insert(u.lists.end(), tmp.begin() + mark, tmp.end());
  tmp.resize(mark);
  return l;
}

List Parser::TakeE(size_t mark) {
  auto& to = bodies ? u.lists : elists_;
  List l{(uint32_t)to.size(), (uint32_t)(tmp.size() - mark)};
  if (!l.count) return {};
  to.insert(to.end(), tmp.begin() + mark, tmp.end());
  tmp.resize(mark);
  return l;
}

void Parser::SetName(DeclId d, Atom a, Span at) {
  if (d == kNone || !a) return;
  Decl& x = u.decls[d];
  x.name = a, x.nameSpan = at;
  AddRef(at, RefKind::Decl, d);
}

bool Parser::Deep() const {
  char here;
  return (size_t)(stackTop - &here) > kStack;
}

// Reads over what is left of the innermost bracket or line.
void Parser::SkipDeep() {
  Error();
  const bool opener = Is(Tk::LPar) || Is(Tk::LBra) || Is(Tk::LCur);
  const int d = depth - opener;
  while (!LineEnd()) {
    const bool closer = Is(Tk::RPar) || Is(Tk::RBra) || Is(Tk::RCur);
    if (closer ? depth < d : depth <= d && (Is(Tk::Comma) || Is(Tk::Colon))) break;
    if (closer && !depth && !d) break;
    Next();
  }
}

// ---------------------------------------------------------------- names
Parser::Slot* Parser::Find(uint32_t serial, Atom a) {
  const uint64_t key = (uint64_t)serial << 32 | a;
  const size_t mask = bound_.size() - 1;
  for (size_t i = (key * 0x9E3779B97F4A7C15ull >> 32) & mask;; i = (i + 1) & mask)
    if (bound_[i].key == key || !bound_[i].key) return &bound_[i];
}

DeclId Parser::Known(uint32_t serial, Atom a) {
  Slot* f = Find(serial, a);
  return f->key ? f->d : kNone;
}

void Parser::Know(uint32_t serial, Atom a, DeclId d) {
  if (++boundCount_ * 2 > bound_.size()) {
    std::vector<Slot> old(bound_.size() * 4);
    old.swap(bound_);
    for (const Slot& x : old)
      if (x.key) *Find((uint32_t)(x.key >> 32), (Atom)x.key) = x;
  }
  Slot* f = Find(serial, a);
  f->key = (uint64_t)serial << 32 | a, f->d = d;
}

ExprId Parser::Made(ExprKind k, ExprId a) {
  if (!bodies || !a) return 0;
  const ExprId e = NewExpr(k, E(a).span.pos);
  E(e).a = a;
  return e;
}

ExprId Parser::Item(ExprId v, const string& index) {
  if (!bodies || !v) return 0;
  const ExprId i = NewExpr(ExprKind::Literal, E(v).span.pos);
  E(i).lit = Lit::Number, E(i).name = Intern(index);
  const ExprId e = Made(ExprKind::Index, v);
  tmp.push_back(i);
  const List l = TakeE(tmp.size() - 1);
  E(e).args = l;
  return e;
}

ExprId Parser::CallOf(ExprId a, const char* method) {
  if (!bodies || !a) return 0;
  if (method) {
    a = Made(ExprKind::Member, a);
    E(a).name = Intern(method);
  }
  return Made(ExprKind::Call, a);
}

void Parser::Bind(ExprId target, ExprId value, uint32_t from, uint32_t to, TypeId type) {
  if (!target) return;
  const Expr x = E(target);
  switch (x.kind) {
    case ExprKind::Name: BindName(target, value, from, to, type); break;
    case ExprKind::Member: BindSelf(target, value, from, to, type); break;
    case ExprKind::Tuple:
    case ExprKind::Array: {
      if (x.kind == ExprKind::Array && (x.name || x.b)) break;
      const List l = x.args;
      uint32_t star = l.count;
      for (uint32_t i = 0; i < l.count; i++)
        if (const ExprId a = EL(l, i); a && E(a).kind == ExprKind::Spread) star = std::min(star, i);
      // a, b = c, d: each its own
      bool same = false;
      List r;
      if (value && star == l.count && (E(value).kind == ExprKind::Tuple || (E(value).kind == ExprKind::Array && !E(value).name && !E(value).b)) &&
          E(value).args.count == l.count) {
        r = E(value).args, same = true;
        for (uint32_t i = 0; i < r.count; i++)
          if (const ExprId a = EL(r, i); !a || E(a).kind == ExprKind::Spread) same = false;
      }
      for (uint32_t i = 0; i < l.count; i++) {
        const ExprId a = EL(l, i);
        if (!a) continue;
        if (i == star) {
          ExprId rest = 0;
          if (bodies && value) {
            const ExprId el = Made(ExprKind::Element, value);
            rest = NewExpr(ExprKind::Array, E(value).span.pos);
            tmp.push_back(el);
            const List one = TakeE(tmp.size() - 1);
            E(rest).args = one;
          }
          Bind(E(a).a, rest, from, to);
        } else if (same) {
          Bind(a, EL(r, i), from, to);
        } else {
          Bind(a, !bodies || !value ? 0 : Item(value, i < star ? std::to_string(i) : std::to_string((int)i - (int)l.count)), from, to);
        }
      }
      break;
    }
    case ExprKind::Spread: Bind(x.a, 0, from, to); break;
    default: break;
  }
}

void Parser::BindName(ExprId target, ExprId value, uint32_t from, uint32_t to, TypeId type) {
  BindAt(E(target).name, E(target).nameSpan, target, value, from, to, type);
}

void Parser::BindAt(Atom a, Span name, ExprId expr, ExprId value, uint32_t from, uint32_t to, TypeId type) {
  if (!a) return;
  docFor_ = kNone;
  Scope* c = sc;
  DeclKind kind = DeclKind::Variable;
  uint32_t flags = 0;
  if (c->kind == In::Function) {
    for (size_t i = c->names; i < outer_.size(); i++)
      if (outer_[i].a == a) {
        Rebound(expr, value);
        if (outer_[i].global) {
          pending_.push_back({a, name, {from, to > from ? to - from : 0}, bodies ? value : 0, type});
          if (type) keepTypes_ = u.types.size(), keepLists_ = u.lists.size();
        }
        return;
      }
  }
  if (const DeclId old = Known(c->serial, a); old != kNone && (dead_ || !(D(old).flags & F_Internal))) {
    if (expr) Rebound(expr, value);
    if (type && !D(old).type && D(old).kind != DeclKind::Param) D(old).type = type, keepTypes_ = u.types.size(), keepLists_ = u.lists.size();
    docFor_ = old;
    return;
  }
  if (c->hidden) return;
  if (c->kind == In::Class) kind = DeclKind::Field;
  else if (c->kind != In::Module) kind = DeclKind::Local, flags = F_Local;
  else if (u.atoms[a][0] != '_') flags = F_Exported;
  const DeclId d = NewDecl(kind, flags, from, c->decl);
  Decl& x = D(d);
  x.name = a, x.nameSpan = name;
  x.span = {std::min(from, name.pos), 0};
  x.span.len = std::max(to, name.end()) - x.span.pos;
  x.type = type;
  if (bodies) x.init = value;
  if (kind == DeclKind::Local) locals_.push_back(d);
  Know(c->serial, a, d);
  docFor_ = d;
  if (!bodies) return;
  // the reference made for the name is one to the declaration
  auto it = std::lower_bound(u.refs.begin(), u.refs.end(), name.pos, [](const Ref& r, uint32_t q) { return r.span.pos < q; });
  if (it != u.refs.end() && it->span.pos == name.pos && (it->kind != RefKind::Expr || it->id == expr)) it->kind = RefKind::Decl, it->id = d;
}

void Parser::BindSelf(ExprId target, ExprId value, uint32_t from, uint32_t to, TypeId type) {
  const Expr x = E(target);
  if (!x.name || !x.a || E(x.a).kind != ExprKind::Name) return;
  const Scope* c = FnScope();
  if (!c->self || E(x.a).name != c->self || !c->clsSerial) return;
  if (const DeclId own = Known(c->clsSerial, x.name); own != kNone) return Rebound(target, value);
  const uint32_t serial = c->clsSerial | 1u << 31;
  if (const DeclId old = Known(serial, x.name); old != kNone) {
    Rebound(target, value);
    if (type && !D(old).type) D(old).type = type, keepTypes_ = u.types.size(), keepLists_ = u.lists.size();
    docFor_ = old;
    return;
  }
  const DeclId d = NewDecl(DeclKind::Field, F_Implicit, from, c->cls);
  Decl& f = D(d);
  f.name = x.name, f.nameSpan = x.nameSpan;
  f.span = {from, std::max(to, x.nameSpan.end()) - from};
  f.type = type;
  if (bodies) f.init = value;
  Know(serial, x.name, d);
  docFor_ = d;
  if (!bodies) return;
  auto it = std::lower_bound(u.refs.begin(), u.refs.end(), x.nameSpan.pos, [](const Ref& r, uint32_t q) { return r.span.pos < q; });
  if (it != u.refs.end() && it->kind == RefKind::Expr && it->id == target) it->kind = RefKind::Decl, it->id = d;
}

// A name that has its declaration already gets another value.
void Parser::Rebound(ExprId target, ExprId value) {
  if (!bodies || !target) return;
  const ExprId e = NewExpr(ExprKind::Assign, E(target).span.pos);
  E(e).a = target, E(e).b = value, E(e).op = Op::Comma;
}

int Parser::Static(ExprId cond, int depth) {
  if (!cond || depth > 8) return 0;
  const Expr x = E(cond);
  const auto text = [&](ExprId e) { return e ? TextOf(E(e).span) : std::string_view(); };
  if (x.kind == ExprKind::Name || x.kind == ExprKind::Member) return x.name && u.atoms[x.name] == "TYPE_CHECKING" ? 1 : 0;
  if (x.kind == ExprKind::Unary && x.op == Op::Not) return -Static(x.a, depth + 1);
  if (x.kind == ExprKind::Call && x.args.count == 1 && text(x.a) == "sys.platform.startswith") {
    const std::string_view v = text(EL(x.args, 0));
    return v == "'win'" || v == "\"win\"" || v == "'win32'" || v == "\"win32\"" ? 1 : -1;
  }
  if (x.kind != ExprKind::Binary || !x.a || !x.b) return 0;
  uint32_t q = E(x.a).span.end(), z = E(x.b).span.pos;
  while (q < z && (s[q] == ' ' || s[q] == ')')) q++;
  while (z > q && (s[z - 1] == ' ' || s[z - 1] == '(')) z--;
  const std::string_view op(s + q, z > q ? z - q : 0), l = text(x.a), r = text(x.b);
  if (x.op == Op::Logical) {
    const int a = Static(x.a, depth + 1), b = Static(x.b, depth + 1);
    if (op == "and") return a < 0 || b < 0 ? -1 : a > 0 && b > 0 ? 1 : 0;
    return a > 0 || b > 0 ? 1 : a < 0 && b < 0 ? -1 : 0;
  }
  if (x.op != Op::Compare) return 0;
  int order;  // of Python 3.14 on Windows against what is on the right
  if (l == "sys.platform" || l == "os.name") {
    if (r.size() < 3 || (r[0] != '\'' && r[0] != '"')) return 0;
    order = r.substr(1, r.size() - 2) == (l[0] == 's' ? "win32" : "nt") ? 0 : 1;
    return op == "==" ? (order ? -1 : 1) : op == "!=" ? (order ? 1 : -1) : 0;
  }
  if (l != "sys.version_info" && l != "sys.version_info[0]" && l != "sys.version_info.major" && l != "sys.version_info[:2]") return 0;
  int v[2] = {}, n = 0;
  for (size_t i = 0; i < r.size() && n < 2; i++) {
    if (r[i] < '0' || r[i] > '9') continue;
    while (i < r.size() && r[i] >= '0' && r[i] <= '9' && v[n] < 1000) v[n] = v[n] * 10 + r[i++] - '0';
    n++;
  }
  if (!n || (r[0] != '(' && (r[0] < '0' || r[0] > '9'))) return 0;
  order = v[0] != 3 ? (v[0] < 3 ? 1 : -1) : n < 2 ? (l == "sys.version_info" ? 1 : 0) : v[1] < 14 ? 1 : v[1] > 14 ? -1 : l == "sys.version_info" ? 1 : 0;
  const bool yes = op == ">=" ? order >= 0 : op == ">" ? order > 0 : op == "<" ? order < 0 : op == "<=" ? order <= 0 : op == "==" ? !order : op == "!=" ? order != 0 : false;
  return op.empty() || (op[0] != '<' && op[0] != '>' && op[0] != '=' && op[0] != '!') ? 0 : yes ? 1 : -1;
}

void Parser::CloseLocals(Scope& f, Span body) {
  for (size_t i = f.locals; i < locals_.size(); i++) {
    Decl& d = D(locals_[i]);
    const uint32_t a = std::min(body.pos, d.nameSpan.pos), b = std::max(body.end(), d.nameSpan.end());
    d.visible = {a, b - a};
  }
  locals_.resize(f.locals);
}

// ---------------------------------------------------------------- the whole
void Parser::Finish() {
  for (const Pending& x : pending_) {
    if (Known(1, x.a) != kNone) continue;
    Scope* was = sc;
    Scope top;
    top.serial = 1, sc = &top;
    BindAt(x.a, x.name, 0, x.init, x.span.pos, x.span.end(), x.type);
    sc = was;
  }
  if (!bodies) u.exprs.resize(1), u.refs.clear();
  for (Atom a = 1; a < info_.size(); a++)
    if (info_[a].ident) u.idents.push_back(a);
  auto less = [](const Ref& a, const Ref& b) { return a.span.pos < b.span.pos; };
  if (!std::is_sorted(u.refs.begin(), u.refs.end(), less)) std::stable_sort(u.refs.begin(), u.refs.end(), less);
  size_t out = 0;
  for (size_t i = 0; i < u.refs.size(); i++)
    if (!out || u.refs[i].span.pos >= u.refs[out - 1].span.end()) u.refs[out++] = u.refs[i];
  u.refs.resize(out);
}

bool Parser::Run() {
  char here;
  stackTop = &here;
  if (n >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) p = 3;
  Scope top;
  top.serial = ++serial_;
  sc = &top;
  Next();
  while (!Is(Tk::End)) {
    if (Is(Tk::Indent)) {
      Error(), Next();
    } else if (Is(Tk::Newline) || Is(Tk::Dedent)) {
      Next();
    } else {
      Statement();
    }
  }
  if (stopped) return false;
  CloseRests(0);
  CloseLocals(top, {0, n});
  Finish();
  auto fit = [](auto& v) {
    if (v.capacity() - v.size() > v.size() / 16) v.shrink_to_fit();
  };
  fit(u.atoms), fit(u.decls), fit(u.types), fit(u.imports), fit(u.lists), fit(u.idents), fit(u.exprs), fit(u.refs);
  return true;
}

}  // namespace py

namespace {
class Python final : public Frontend {
 public:
  const wchar_t* Name() const override { return L"Python"; }
  std::vector<const wchar_t*> LangIds() const override { return {L"python"}; }
  bool Parse(std::string_view text, const ParseOptions& opt, Unit& out) const override { return py::Parser(text, opt, out).Run(); }
};
}  // namespace

const Frontend* PythonFrontend() {
  static const Python fe;
  return &fe;
}
}  // namespace lang
