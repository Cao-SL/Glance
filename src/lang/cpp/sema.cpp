// C and C++: the questions of an editor (sema.h).
//
// How it works. Nothing is preprocessed and no translation unit is put together. A question starts at the identifier
// asked about, in the file's Unit with bodies, and follows what it needs: the scopes outwards, the classes and their
// bases, then the namespaces, whose names come from every file that is included, directly or not. For that each file has
// a Table (tables.h): hashes of the names it declares, and what it includes. A program's whole closure, with windows.h
// and the standard library, is a few MB of them; the Units behind them are made for the few files a name is found in.
// One Binder (binder.h) answers one question and forgets everything after it; Tables and a few Units stay in the Store.
//
// What is decided how:
//  - What is visible: what the file and its includes declare, in the order of the language's lookup, but not by where in
//    the file (a use in front of the declaration finds it too). When no included file has a name, every declaration of
//    the workspace with that qualified name is a candidate; the same for a class of which only "class X;" is included.
//  - #if: what is certainly not compiled (project.h's defines, the compiler's own macros and what the file itself defines
//    are known, everything else is not) is left out when something else is there. Otherwise all branches count.
//  - Macros: locals and members win over a macro of the same name, a macro over what a namespace has. Uses inside of a
//    macro's arguments are resolved like any code; what a macro's body declares is not seen.
//  - Definition of a use: the definition when the workspace has one, else the declaration(s). On the name of a
//    definition its declarations, on the one of a declaration its definition, else itself. Of several definitions the
//    ones whose files include the declaration.
//  - Overloads: by number of arguments, then by types as far as they are known. What is not known never decides: then all
//    that fit are given. Templates: arguments are deduced for parameters like T, T*, X<T>; constraints and SFINAE are
//    not worked out. What depends on a template parameter gives nothing.
//  - A class whose base can not be found: a function or variable from another file is not given for a name in it, as the
//    base could have it.
//  - Specializations: the one that fits the arguments for members, the primary template for the name itself.
//  - The standard library is read as it is written. A few things in it take a real compiler and are known here:
//    value_type stands for what iterators and references of containers lead to; get, move, begin and some algorithms.
//  - References: a function that overrides another is counted with it and with all other overrides; overloads are
//    different things. The names of constructors and destructors count for the class. A use that could be one of several
//    overloads counts for each of them.
#include "../sema.h"

#include "../core/workspace.h"
#include "binder.h"

namespace lang::cpp {
namespace {

const Ref* RefAt(const Unit& u, uint32_t pos) {
  auto it = std::upper_bound(u.refs.begin(), u.refs.end(), pos, [](uint32_t p, const Ref& r) { return p < r.span.pos; });
  if (it == u.refs.begin()) return nullptr;
  --it;
  return it->span.has(pos) || it->span.end() == pos ? &*it : nullptr;
}

struct Meaning {
  Span token;
  std::vector<Mem> v;
  uint32_t space = 0;      // a namespace
  DH alias;                // "namespace x = y": the import that names it
  uint32_t file = kNone;   // #include: Binder's file
  T type = 0;              // of the value, when it is one that has more to say than the declaration
  bool own = false;        // it is the name of the declaration itself
  bool sure = true;
  explicit operator bool() const { return !v.empty() || space || file != kNone; }
};

// A name that a class with an unknown base might have itself.
void Doubt(Binder& b, Found& f) {
  if (!f.unsure) return;
  std::vector<Mem> v;
  for (auto& m : f.v) {
    const Decl& d = b.D(m.d);
    if (m.in || m.d.f == b.home || Binder::IsType(d.kind) || d.kind == DeclKind::Macro || d.flags & F_Local || d.kind == DeclKind::Param) v.push_back(m);
  }
  f.v.swap(v);
}

void Unique(std::vector<Mem>& v) {
  std::vector<Mem> r;
  for (auto& m : v)
    if (std::none_of(r.begin(), r.end(), [&](auto& x) { return x.d == m.d; })) r.push_back(m);
  v.swap(r);
}

Meaning At(Binder& b, const Ref& ref) {
  Meaning m;
  m.token = ref.span;
  const uint32_t h = b.home;
  const Info& home = *b.files[h].body;
  const Unit& u = *home.u;
  auto take = [&](Found f) {
    Doubt(b, f);
    // the name of a template is that of the template, not of its specializations
    if (std::any_of(f.v.begin(), f.v.end(), [&](auto& x) { return IsClassKind(b.D(x.d).kind) && !b.D(x.d).type; }))
      std::erase_if(f.v, [&](auto& x) { return IsClassKind(b.D(x.d).kind) && b.D(x.d).type; });
    m.v = std::move(f.v), m.space = m.v.empty() ? f.space : 0, m.alias = f.alias;
    m.sure = !f.unsure && !f.remote;
  };
  switch (ref.kind) {
    case RefKind::Decl: {
      const Decl& d = u.decls[ref.id];
      if (d.kind == DeclKind::Namespace) {
        m.space = home.PathOf(ref.id), m.own = true;
        return m;
      }
      if (d.kind == DeclKind::TypeAlias && d.flags & F_Implicit && d.type) {  // using Base::f;
        take(b.NodeName({h, d.type}, 0));
        if (m) return m;
      }
      m.v.push_back({{h, ref.id}});
      m.own = true;
      return m;
    }
    case RefKind::Import: {
      const Import& i = u.imports[ref.id];
      if (i.kind == ImportKind::Include) {
        const wstring at = FindInclude(*b.set->cfg, b.files[h].name, u.atoms[i.module], (i.flags & I_System) != 0);
        if (!at.empty()) m.file = b.FileOf(b.store->PathId(at));
        return m;
      }
      if (i.type) {
        const bool name = i.aliasSpan.pos == ref.span.pos && !(i.nameSpan.pos == i.aliasSpan.pos);
        const Found f = b.NodeName({h, i.type}, 0);
        if (name && f.space) m.space = f.space, m.alias = {h, ref.id}, m.own = true;
        else take(f);
      }
      return m;
    }
    case RefKind::Type: {
      const NH n{h, ref.id};
      const Type& t = u.types[ref.id];
      if (t.kind == TypeKind::Predicate || t.kind == TypeKind::Import) return m;
      Found f = b.NodeName(n, L_Type | L_Space);
      if (!f || (f.unsure && f.v.empty())) f = b.NodeName(n, 0);
      if (f.v.empty() && !f.space) {
        const Found& k = b.Macro(h, u.atoms[t.name]);
        if (!k.v.empty()) f = k, b.MacroAt(f.v, ref.span.pos);
      }
      // Foo(int) and "Foo::Foo": the class of that name
      take(f);
      return m;
    }
    case RefKind::Expr: {
      const EH e{h, ref.id};
      const Expr& x = b.E(e);
      if (x.kind == ExprKind::Label) {
        for (DeclId d = 0; d < u.decls.size(); d++)
          if (u.decls[d].kind == DeclKind::Label && u.decls[d].name == x.name && u.decls[d].visible.has(ref.span.pos)) m.v.push_back({{h, d}});
        return m;
      }
      const Binder::Bound f = b.BindName(e);
      const EH up = b.Up(e);
      if (up && b.E(up).kind == ExprKind::Call && b.E(up).a == e.id && !f.f.v.empty() && Binder::IsFn(b.D(f.f.v[0].d).kind)) {
        const Binder::Call& c = b.BindCall(up);
        Found g = f.f;
        if (!c.v.empty()) g.v = c.v;
        take(g);
        m.sure &= c.settled;
      } else if (!f.f && up && b.E(up).kind == ExprKind::Call && b.E(up).a == e.id && x.kind == ExprKind::Name) {
        Found g;  // only the arguments lead to it
        g.unsure = f.f.unsure;
        g.v = b.BindCall(up).v;
        take(g);
      } else {
        take(f.f);
      }
      return m;
    }
  }
  return m;
}

// "auto x = ...": x, for the word auto.
DH AutoAt(Binder& b, uint32_t pos, Span* token = nullptr) {
  const Info& i = *b.files[b.home].body;
  const sv t = b.Text(b.home);
  uint32_t a = std::min<uint32_t>(pos, (uint32_t)t.size());
  while (a && isalpha((unsigned char)t[a - 1])) a--;
  if (t.substr(a, 4) != "auto" || (a && (isalnum((unsigned char)t[a - 1]) || t[a - 1] == '_')) || (a + 4 < t.size() && (isalnum((unsigned char)t[a + 4]) || t[a + 4] == '_')))
    return {};
  const auto& ds = i.u->decls;
  for (auto it = std::lower_bound(i.byPos.begin(), i.byPos.end(), a > 200 ? a - 200 : 0, [&](DeclId d, uint32_t p) { return ds[d].span.pos < p; });
       it != i.byPos.end() && ds[*it].span.pos <= a; ++it) {
    const Decl& d = ds[*it];
    if (d.type || !d.span.has(a) || d.nameSpan.pos < a + 4 || (d.kind != DeclKind::Local && d.kind != DeclKind::Variable && d.kind != DeclKind::Field)) continue;
    const sv between = t.substr(a + 4, d.nameSpan.pos - a - 4);
    if (!std::all_of(between.begin(), between.end(), [](char c) { return (unsigned char)c <= ' ' || c == '&' || c == '*'; }) &&
        between.find("const") == between.npos)
      continue;
    if (token) *token = {a, 4};
    return {b.home, *it | (b.files[b.home].same ? 0 : kBody)};
  }
  return {};
}

// "a + b": the overload, when it is certain.
bool OperatorAt(Binder& b, uint32_t pos, Meaning& m) {
  const Unit& u = *b.files[b.home].body->u;
  const sv t = b.Text(b.home);
  if (pos >= t.size() || !strchr("+-*/%&|^<>=!~[", t[pos])) return false;
  ExprId best = 0;
  for (ExprId e = 1; e < u.exprs.size(); e++) {
    const Expr& x = u.exprs[e];
    if (x.kind != ExprKind::Binary && x.kind != ExprKind::Assign && x.kind != ExprKind::Index) continue;
    if (!x.span.has(pos) || !x.a || u.exprs[x.a].span.end() > pos) continue;
    if (x.b && u.exprs[x.b].span.pos <= pos) continue;
    if (!best || x.span.len < u.exprs[best].span.len) best = e;
  }
  if (!best) return false;
  const EH e{b.home, best};
  const Expr& x = b.E(e);
  if (x.kind == ExprKind::Index && t[pos] != '[') return false;
  const sv op = x.kind == ExprKind::Index ? sv("[]") : b.OpText(e);
  if (op.empty()) return false;
  const size_t at = x.kind == ExprKind::Index ? pos : t.find(op, u.exprs[x.a].span.end());
  if (at == t.npos || pos < at || pos >= at + op.size()) return false;
  const T l = b.NoRef(b.TypeOf({b.home, x.a}));
  std::vector<Mem> v;
  if (x.kind == ExprKind::Index) {
    if (b.Y(l).k != K::Class) return false;
    std::vector<T> args;
    for (uint32_t i = 0; i < x.args.count; i++) args.push_back(b.TypeOf({b.home, u.lists[x.args.first + i]}));
    v = b.Pick(b.Member(l, "operator[]").v, args, {}, l, nullptr, nullptr);
  } else {
    b.OperatorType(e, "operator" + string(op), l, b.NoRef(b.TypeOf({b.home, x.b})), &v);
  }
  for (size_t i = 1; i < v.size(); i++)
    if (!b.SameSignature(v[0].d, v[i].d)) return false;
  if (v.empty()) return false;
  m.token = {(uint32_t)at, (uint32_t)op.size()}, m.v = std::move(v);
  return true;
}

Meaning AtPos(Binder& b, uint32_t pos) {
  const Unit& u = *b.files[b.home].body->u;
  Meaning m;
  if (const Ref* r = RefAt(u, pos)) return At(b, *r);
  OperatorAt(b, pos, m);
  return m;
}

// ---------------------------------------------------------------- answers
struct Answer {
  Binder& b;
  std::vector<Target>& out;
  std::unordered_set<uint64_t> seen;

  bool Add(Mem m, string ident = {}) {
    const DH d = b.Canon(m.d);
    if (!d) return false;
    const Decl& x = b.D(d);
    const Span at = x.nameSpan.len ? x.nameSpan : Span{x.span.pos, 0};
    if (!seen.insert((uint64_t)d.f << 32 | at.pos).second) return false;
    Target t;
    t.file = b.IdOf(d.f);
    if (t.file == kNone) return false;
    t.name = at, t.whole = x.span, t.kind = x.kind, t.flags = x.flags;
    t.label = b.Label({d, m.in});
    t.ident = std::move(ident);
    out.push_back(std::move(t));
    return true;
  }
  void File(uint32_t f) {
    Target t;
    t.file = b.IdOf(f);
    if (t.file == kNone) return;
    t.kind = DeclKind::Namespace;
    const wstring& p = b.files[f].name;
    t.label = Narrow(p.substr(p.find_last_of(L'\\') + 1));
    out.push_back(std::move(t));
  }
  // The places that open the namespace called `name`: the files around first, then a few of the libraries. An inline
  // namespace has the path of the one around it (std::literals that of std) and is meant by its own name only; what is
  // called otherwise here (a macro) is the one around.
  void Space(uint32_t space, sv name) {
    std::vector<DH> named, others;
    auto from = [&](uint32_t f, bool own) {
      const Info* i = b.Stub(f);
      if (!i) return;
      bool any = false, other = false;  // of a library's file the first place says enough
      for (auto& [h, d] : i->spaces) {
        if (h != space || d == Info::kFile || (any && !own)) continue;
        const Decl& x = i->u->decls[d];
        if (!x.name || !x.nameSpan.len) continue;
        if (i->u->atoms[x.name] == name) named.push_back({f, d}), any = true;
        else if (!(x.flags & F_Partial) && (!other || own)) others.push_back({f, d}), other = true;
      }
    };
    from(b.home, true);
    const Binder::Reach* more = nullptr;
    for (const Binder::Reach* r = &b.ReachOf(b.home); r; r = more) {
      const uint32_t inner = Inside(space, name);  // (how a Table has an inline one)
      const bool isInline = std::any_of(r->files.begin(), r->files.end(), [&](auto& e) { return e.second->Has(inner); });
      int looked = 0;  // files of the libraries: they are read for this, and nearly all of them open std
      for (auto& [path, t] : r->files) {
        if (std::max(named.size(), others.size()) >= 50 || b.Stop()) break;
        if (!t->own && (std::max(named.size(), others.size()) >= 3 || looked >= (named.empty() && others.empty() ? 64 : 24))) continue;
        if (isInline ? t->Has(inner) : t->Opens(space)) looked += !t->own, from(b.FileOf(path), t->own);
      }
      more = more || !named.empty() || !others.empty() ? nullptr : b.Through();
    }
    for (DH d : named.empty() ? others : named) Add({d});
  }
};

bool Included(Binder& b, uint32_t by, uint32_t f) { return by == f || b.ReachOf(by).ids.count(b.files[f].path); }

// Where a use of `d` leads, or (own) the name of `d` itself.
void Places(Binder& b, Mem m, bool own, std::vector<Mem>& out) {
  const DH d = b.Canon(m.d);
  const Decl x = b.D(d);
  if (IsClassKind(x.kind) || x.kind == DeclKind::Enum) {
    out.push_back({b.ClassDef(d), m.in});
    return;
  }
  const bool redeclared = Binder::IsFn(x.kind) || x.kind == DeclKind::Variable || x.kind == DeclKind::Field;
  if (!redeclared) {
    out.push_back({d, m.in});
    return;
  }
  std::vector<DH> all, defs, decls;
  b.Redeclarations(d, all);
  for (DH o : all) {
    if (o == d && own) continue;
    (b.Defines(o) ? defs : decls).push_back(o);
  }
  auto on = [&](std::vector<DH>& v) {
    std::vector<DH> r;
    for (DH o : v)
      if (!b.IsOff(o)) r.push_back(o);
    if (!r.empty()) v = r;
  };
  on(defs), on(decls);
  if (own && b.Defines(d)) {
    if (decls.size() > 1) {
      std::vector<DH> r;
      for (DH o : decls)
        if (Included(b, d.f, o.f)) r.push_back(o);
      if (!r.empty()) decls = r;
    }
    if (decls.empty()) decls.push_back(d);
    for (DH o : decls) out.push_back({o, m.in});
    return;
  }
  if (defs.size() > 1) {
    std::vector<DH> r;
    for (DH o : defs)
      if (Included(b, o.f, d.f)) r.push_back(o);
    if (!r.empty()) defs = r;
  }
  if (defs.empty()) {
    if (own) defs.push_back(d);
    else defs = decls;
    if (defs.size() > 1 && std::find(defs.begin(), defs.end(), d) != defs.end()) defs = {d};
  }
  for (DH o : defs) out.push_back({o, m.in});
}

// The place of the class behind a type.
void TypePlaces(Binder& b, T t, std::vector<Mem>& out, int depth = 0) {
  t = b.NoRef(t);
  const Ty& y = b.Y(t);
  if (depth > 6) return;
  switch (y.k) {
    case K::Ptr: case K::Arr: return TypePlaces(b, y.a, out, depth + 1);
    case K::Class: case K::Enum: out.push_back({b.ClassDef(y.d)}); return;
    case K::Param: out.push_back({y.d}); return;
    case K::Fn: return TypePlaces(b, y.a, out, depth + 1);
    default: return;
  }
}

// ---------------------------------------------------------------- hierarchies
struct Tree {
  Binder& b;
  std::unordered_map<uint32_t, std::vector<std::pair<Atom, std::pair<DeclId, TypeId>>>> bases;  // of a file: what is named as one, and by which class
  // The classes that name `cls` as a base.
  void Derived(DH cls, std::vector<DH>& out) {
    const string name(b.Name(cls));
    if (name.empty()) return;
    std::vector<FileId> files;
    b.ws.FilesMentioning(name, CppFrontend(), files);
    for (FileId id : files) {
      if (b.Stop()) return;
      const uint32_t f = b.FileOfId(id);
      const Info* i = b.Stub(f);
      if (!i) continue;
      const Atom a = i->Find(name);
      if (!a) continue;
      const Unit& u = *i->u;
      auto [it, fresh] = bases.try_emplace(f);
      if (fresh) {
        for (DeclId d = 0; d < u.decls.size(); d++)
          if (const Decl& x = u.decls[d]; IsClassKind(x.kind))
            for (uint32_t k = 0; k < x.bases.count; k++) it->second.push_back({u.types[u.lists[x.bases.first + k]].name, {d, u.lists[x.bases.first + k]}});
        std::sort(it->second.begin(), it->second.end());
      }
      const auto& all = it->second;
      for (auto p = std::lower_bound(all.begin(), all.end(), a, [](auto& x, Atom y) { return x.first < y; }); p != all.end() && p->first == a; ++p) {
        if (b.Stop()) return;
        const DH d{f, p->second.first};
        if (!out.empty() && out.back() == d) continue;
        const T base = b.TypeOfNode({f, p->second.second});
        if (b.Y(base).k == K::Class && b.ClassDef(b.Y(base).d) == cls) out.push_back(d);
      }
    }
  }
  void AllDerived(DH cls, std::vector<DH>& out) {
    std::vector<DH> todo{cls};
    std::unordered_set<uint64_t> seen{cls.key()};
    for (size_t i = 0; i < todo.size() && !b.Stop(); i++) {
      std::vector<DH> v;
      Derived(todo[i], v);
      for (DH d : v)
        if (seen.insert(d.key()).second) todo.push_back(d), out.push_back(d);
    }
  }
  void AllBases(DH cls, std::vector<DH>& out) {
    std::vector<T> todo{b.Self(cls)};
    std::unordered_set<uint64_t> seen{cls.key()};
    for (size_t i = 0; i < todo.size() && !b.Stop() && i < 1000; i++) {
      std::vector<T> v;
      b.Bases(todo[i], v);
      for (T t : v) {
        if (!t) continue;
        const DH d = b.PartOf(t).d;
        if (d && seen.insert(d.key()).second) todo.push_back(t), out.push_back(d);
      }
    }
  }
  // `base` as `cls` has it among its bases: Box<int>
  T As(DH cls, DH base) {
    std::vector<T> todo{b.Self(cls)};
    for (size_t i = 0; i < todo.size() && i < 200 && !b.Stop(); i++) {
      std::vector<T> v;
      b.Bases(todo[i], v);
      for (T t : v) {
        if (!t) continue;
        if (b.PartOf(t).d == base) return t;
        todo.push_back(t);
      }
    }
    return 0;
  }
  bool Fits(DH a, DH c) {
    if (b.SameSignature(a, c)) return true;
    const DH x = b.ClassAround(a), y = b.ClassAround(c);
    if (!x || !y || (b.TypeParams(x).empty() && b.TypeParams(y).empty()) || (b.D(a).flags ^ b.D(c).flags) & F_Readonly) return false;
    T s = b.Self(x), t = As(x, y);
    if (!t) t = b.Self(y), s = As(y, x);
    if (!s) return false;
    const auto p = b.SigOf({a, s}), r = b.SigOf({c, t});
    if (p.ps.size() != r.ps.size()) return false;
    for (size_t i = 0; i < p.ps.size(); i++)
      if (p.ps[i].t != r.ps[i].t || !b.Knows(p.ps[i].t)) return false;
    return true;
  }
  // The function in `cls` that has the name and parameters of `fn`; its declaration there.
  DH Same(DH cls, DH fn) {
    const Info& i = b.I(cls);
    const bool gone = b.D(fn).kind == DeclKind::Destructor;
    if (gone) {
      for (uint32_t k : i.Kids(cls.id & ~kBody))
        if (i.u->decls[k].kind == DeclKind::Destructor) return b.Same(cls, k);
      return {};
    }
    auto [s, e] = i.Named(cls.id & ~kBody, i.Find(b.Name(fn)));
    for (; s != e; ++s) {
      const DH d = b.Same(cls, s->d);
      const DeclKind k = b.D(d).kind;
      if ((k == DeclKind::Method || k == DeclKind::Operator) && !(b.D(d).flags & F_Static) && Fits(fn, d)) return d;
    }
    return {};
  }
  static constexpr uint32_t kVirtual = F_Virtual | F_Override | F_Abstract | F_Sealed;
  // The declaration in the class of a member, wherever it was asked.
  DH InClass(DH fn, DH* cls) {
    const DeclKind k = b.D(fn).kind;
    if (k != DeclKind::Method && k != DeclKind::Operator && k != DeclKind::Destructor) return {};
    *cls = b.ClassAround(fn);
    if (!*cls) return {};
    if (b.Outside(fn)) {
      const DH in = Same(*cls, fn);
      if (in) return in;
    }
    return fn;
  }
  // Every function that is one with `fn` for a caller: what it overrides and all that override the same.
  void Family(DH fn, std::vector<DH>& out, bool up, bool down) {
    DH cls;
    fn = InClass(fn, &cls);
    if (!fn) return;
    std::vector<DH> bases, roots;
    bool isVirtual = (b.D(fn).flags & kVirtual) != 0;
    AllBases(cls, bases);
    for (DH c : bases)
      if (const DH o = Same(c, fn); o && b.D(o).flags & kVirtual) {
        isVirtual = true, roots.push_back(o);
        if (up) out.push_back(o);
      }
    if (!isVirtual || !down) return;
    std::vector<DH> from{cls}, below;
    if (up)
      for (DH o : roots) from.push_back(b.ClassAround(o));
    for (DH c : from) AllDerived(c, below);
    for (DH c : below)
      if (const DH o = Same(c, fn)) out.push_back(o);
  }
};

// ---------------------------------------------------------------- who may use a member
struct Access {
  Binder& b;
  std::vector<DH> around;  // the classes the place is in, the innermost first
  std::vector<string> names;  // and the functions
  Access(Binder& binder, uint32_t pos) : b(binder) {
    const Info& i = *b.files[b.home].body;
    const DeclId s = i.ScopeAt(pos ? pos - 1 : 0);
    if (s == kNone) return;
    for (DH d{b.home, s}; d; d = b.Parent(d))
      if (Binder::IsFn(b.D(d).kind)) names.emplace_back(b.Name(d));
    DH c{b.home, s};
    if (!IsClassKind(b.D(c).kind) || !b.D(c).name) c = b.ClassAround(c);
    else c = b.ClassDef(c);
    for (int n = 0; c && n < 32; n++) around.push_back(c), names.emplace_back(b.Name(c)), c = b.ClassAround(c);
  }
  bool Friend(DH cls) {
    if (names.empty()) return false;
    const Decl& x = b.D(cls);
    const string t = b.Slice(cls.f, 0, 0);
    const sv all = b.Text(cls.f);
    if (x.body.end() > all.size()) return false;
    const sv body = Cut(all, x.body.pos, x.body.len);
    for (size_t i = body.find("friend"); i != body.npos; i = body.find("friend", i + 6)) {
      const sv s = body.substr(i, std::min(body.find_first_of(";{", i), body.size()) - i);
      for (auto& n : names)
        for (size_t k = s.find(n); k != s.npos && !n.empty(); k = s.find(n, k + 1)) {
          auto word = [&](size_t p) { return p < s.size() && (isalnum((unsigned char)s[p]) || s[p] == '_'); };
          if ((!k || !word(k - 1)) && !word(k + n.size())) return true;
        }
    }
    return false;
  }
  std::unordered_map<uint64_t, bool> friends;
  bool Ok(DH m, DH cls) {
    const uint32_t f = b.D(m).flags;
    if (!(f & (F_Private | F_Protected))) return true;
    for (DH c : around) {
      if (c == cls) return true;
      if (f & F_Protected) {
        std::vector<DH> bases;
        Tree{b}.AllBases(c, bases);
        if (std::find(bases.begin(), bases.end(), cls) != bases.end()) return true;
      }
    }
    auto [it, fresh] = friends.try_emplace(cls.key());
    if (fresh) it->second = Friend(cls);
    return it->second;
  }
};

struct Lister {
  Binder& b;
  Answer& a;
  Access& access;
  size_t limit;
  std::unordered_set<string> hidden;  // by a scope further in
  bool Full() { return a.out.size() >= limit || b.Stop(); }

  static bool Reserved(sv n) { return n.starts_with("__") || (n.size() > 1 && n[0] == '_' && n[1] >= 'A' && n[1] <= 'Z'); }

  // What a class has; `value`: after an object.
  void Class(T cls, bool value, int depth, std::unordered_set<uint64_t>& seen) {
    cls = Binder::Bare(b.NoRef(cls));
    const Ty y = b.Y(cls);
    if (y.k == K::Enum && !value) return Enum(y.d);
    if (y.k != K::Class || depth > 40 || Full() || !seen.insert(cls).second) return;
    const Binder::Part p = b.PartOf(cls);
    if (!p.d) return;
    const Info& i = b.I(p.d);
    const DeclId id = p.d.id & ~kBody;
    const bool lib = !b.files[p.d.f].own;
    std::vector<string> here;
    // (the ones of unnamed structs and unscoped enums are in the index of names only)
    auto from = std::lower_bound(i.named.begin(), i.named.end(), id, [](const Info::Entry& e, uint32_t s) { return e.scope < s; });
    std::vector<DeclId> v;
    for (; from != i.named.end() && from->scope == id; ++from) v.push_back(from->d);
    std::sort(v.begin(), v.end());
    for (DeclId k : v) {
      if (Full()) return;
      DH d = b.Same(p.d, k);
      const Decl& x = b.D(d);
      if (x.kind == DeclKind::Constructor || x.kind == DeclKind::Destructor || x.kind == DeclKind::Operator || x.kind == DeclKind::Macro || x.kind == DeclKind::TypeParam)
        continue;
      if (!x.nameSpan.len) continue;
      const string n(b.Name(d));
      if (value && (Binder::IsType(x.kind) || x.kind == DeclKind::EnumMember) && !(x.flags & F_Implicit)) continue;
      if (hidden.count(n) || (lib && Reserved(n))) continue;
      if (!access.Ok(d, p.d) && !(x.flags & F_Implicit)) continue;
      here.push_back(n);
      a.Add({d, cls}, n);
    }
    for (auto& n : here) hidden.insert(n);
    std::vector<T> bases;
    b.Bases(cls, bases);
    for (T t : bases)
      if (t) Class(t, value, depth + 1, seen);
  }
  void Enum(DH e) {
    const Info& i = b.I(e);
    for (uint32_t k : i.Kids(e.id & ~kBody))
      if (i.u->decls[k].kind == DeclKind::EnumMember && !Full()) a.Add({b.Same(e, k)}, string(b.Name(b.Same(e, k))));
  }
  void SpaceIn(uint32_t f, uint32_t space, bool library) {
    const Info* i = b.Stub(f);
    if (!i) return;
    const Unit& u = *i->u;
    auto r = std::equal_range(i->spaces.begin(), i->spaces.end(), std::pair<uint32_t, DeclId>{space, 0}, [](auto& x, auto& y) { return x.first < y.first; });
    for (auto it = r.first; it != r.second; ++it) {
      auto from = std::lower_bound(i->named.begin(), i->named.end(), it->second, [](const Info::Entry& e, uint32_t s) { return e.scope < s; });
      for (; from != i->named.end() && from->scope == it->second; ++from) {
        if (Full()) return;
        const Decl& x = u.decls[from->d];
        if (x.flags & F_Local || x.kind == DeclKind::Operator || !x.nameSpan.len || (IsClassKind(x.kind) && x.type)) continue;
        const string n(u.atoms[x.name]);
        if (library && Reserved(n)) continue;
        if (x.kind == DeclKind::Namespace || IsClassKind(x.kind)) {
          if (!hidden.insert(n + "\x01").second) continue;
          DH d{f, from->d};
          if (IsClassKind(x.kind)) d = b.ClassDef(d);
          a.Add({d}, n);
          continue;
        }
        if (hidden.count(n)) continue;
        // a function is declared and defined: once is enough
        string key = n + "\x02";
        if (Binder::IsFn(x.kind)) key += b.Params({f, from->d});
        if (!hidden.insert(key).second) continue;
        a.Add({{f, from->d}}, n);
      }
    }
    for (uint32_t k = 0; k < u.imports.size() && !Full(); k++) {  // using ::abs;
      const Import& m = u.imports[k];
      if (m.kind != ImportKind::Alias || !m.alias || m.flags & I_Dynamic || (m.scope == kNone ? kGlobal : i->PathOf(m.scope)) != space) continue;
      const string n(u.atoms[m.alias]);
      if ((library && Reserved(n)) || hidden.count(n + "\x02")) continue;
      const Found r2 = b.ResolveImport(f, 0, m, k);
      if (r2.v.empty() || !hidden.insert(n + "\x02").second) continue;
      a.Add(r2.v[0], n);
    }
  }
  void Space(uint32_t space, bool library) {
    SpaceIn(b.home, space, false);
    for (auto& [path, t] : b.ReachOf(b.home).files) {
      if (Full()) return;
      if (!t->own && !library) continue;
      if (space != kGlobal && !t->Opens(space)) continue;
      SpaceIn(b.FileOf(path), space, !t->own);
    }
  }
};

// The expression or name that ends in front of `end`, the place of a ".", "->" or "::".
struct Left {
  EH e;
  NH n;
};
Left LeftOf(Binder& b, uint32_t end) {
  const Unit& u = *b.files[b.home].body->u;
  Left r;
  auto closed = [](ExprKind k) {
    switch (k) {
      case ExprKind::Unary: case ExprKind::Binary: case ExprKind::Cond: case ExprKind::Assign: case ExprKind::New: case ExprKind::Element: case ExprKind::Spread:
      case ExprKind::NamedArg: case ExprKind::Other: case ExprKind::Lambda: case ExprKind::Label: return false;
      default: return true;
    }
  };
  for (ExprId e = 1; e < u.exprs.size(); e++) {
    const Expr& x = u.exprs[e];
    if (x.span.end() != end || !x.span.len || (x.kind == ExprKind::Member && x.nameSpan.empty())) continue;
    if (x.kind == ExprKind::Cast && b.Text(b.home)[x.span.pos] == '(') continue;  // (T)a.
    if (!closed(x.kind)) continue;
    if (!r.e || x.span.len > u.exprs[r.e.id].span.len) r.e = {b.home, e};
  }
  if (!r.e && end && b.Text(b.home)[end - 1] == ')') {  // (a + b).
    for (ExprId e = 1; e < u.exprs.size(); e++) {
      const Expr& x = u.exprs[e];
      if (x.span.end() >= end || x.span.end() + 8 < end || !x.span.len) continue;
      if (b.Slice(b.home, x.span.end(), end) != ")") continue;
      if (!r.e || x.span.len > u.exprs[r.e.id].span.len) r.e = {b.home, e};
    }
  }
  for (TypeId t = 1; t < u.types.size(); t++) {
    const Type& x = u.types[t];
    if ((x.kind != TypeKind::Name && x.kind != TypeKind::Qualified) || x.span.end() != end) continue;
    if (!r.n || x.span.len > u.types[r.n.id].span.len) r.n = {b.home, t};
  }
  return r;
}

// ---------------------------------------------------------------- the interface
class CppSema : public Semantics {
 public:
  void Definition(const Query& q, std::vector<Target>& out) const override {
    Binder b(q);
    if (!b.Open()) return;
    const Meaning m = AtPos(b, q.pos);
    Answer a{b, out};
    if (m.file != kNone) return a.File(m.file);
    if (m.space) {
      if (m.alias && !m.own) {
        const Import& i = (m.alias.id & kBody ? *b.files[m.alias.f].body : *b.Stub(m.alias.f)).u->imports[m.alias.id & ~kBody];
        Target t;
        t.file = b.IdOf(m.alias.f), t.name = i.aliasSpan, t.whole = i.span, t.kind = DeclKind::Namespace;
        t.label = "namespace " + b.Slice(m.alias.f, i.aliasSpan.pos, i.span.end());
        if (t.file != kNone) out.push_back(std::move(t));
        return;
      }
      return a.Space(m.space, b.Slice(b.home, m.token.pos, m.token.end()));
    }
    std::vector<Mem> v;
    for (auto& x : m.v) Places(b, x, m.own, v);
    if (b.stopped) return out.clear();
    for (auto& x : v) a.Add(x);
    if (b.stopped) out.clear();
  }

  void TypeDefinition(const Query& q, std::vector<Target>& out) const override {
    Binder b(q);
    if (!b.Open()) return;
    std::vector<Mem> v;
    if (const DH d = AutoAt(b, q.pos)) {
      TypePlaces(b, b.DeclType({b.Canon(d)}), v);
      if (b.stopped) return;
      Answer a{b, out};
      for (auto& x : v) a.Add(x);
      return;
    }
    const Meaning m = AtPos(b, q.pos);
    const Ref* r = RefAt(*b.files[b.home].body->u, q.pos);
    if (m.v.empty()) return;
    const T t = r && r->kind == RefKind::Expr && b.D(m.v[0].d).kind != DeclKind::EnumMember ? b.TypeOf({b.home, r->id}) : 0;
    if (t) TypePlaces(b, t, v);
    if (v.empty())
      for (auto& x : m.v) TypePlaces(b, b.DeclType(x), v);
    if (b.stopped) return;
    Answer a{b, out};
    for (auto& x : v) a.Add(x);
  }

  bool Hover(const Query& q, HoverInfo& out) const override {
    Binder b(q);
    if (!b.Open()) return false;
    if (const DH d = AutoAt(b, q.pos, &out.token)) {
      const T t = Binder::IsFn(b.D(d).kind) ? 0 : b.DeclType({b.Canon(d)});
      out.text = b.Knows(t) ? b.Print(t) : b.IteratorName(b.Canon(d));
      return !b.stopped && !out.text.empty();
    }
    const Meaning m = AtPos(b, q.pos);
    if (!m) return false;
    out.token = m.token;
    if (m.file != kNone) {
      out.text = "#include " + Narrow(b.files[m.file].name);
      return true;
    }
    if (m.space) {
      const Unit& u = *b.files[b.home].body->u;
      std::vector<Target> t;
      Answer a{b, t};
      a.Space(m.space, b.Slice(b.home, m.token.pos, m.token.end()));
      out.text = "namespace " + (t.empty() ? string(b.Text(b.home).substr(m.token.pos, m.token.len)) : t[0].label);
      if (m.alias && m.alias.f == b.home) {
        const Import& i = u.imports[m.alias.id & ~kBody];
        out.text = "namespace " + b.Slice(b.home, i.aliasSpan.pos, i.span.end());
        while (!out.text.empty() && out.text.back() == ';') out.text.pop_back();
      }
      return !b.stopped;
    }
    const Ref* r = RefAt(*b.files[b.home].body->u, q.pos);
    int n = 0;
    std::unordered_set<string> seen;
    for (auto& x : m.v) {
      Mem of{b.Canon(x.d), x.in};
      if (IsClassKind(b.D(of.d).kind) || b.D(of.d).kind == DeclKind::Enum) of.d = b.ClassDef(of.d);
      T t = 0;
      const DeclKind k = b.D(of.d).kind;
      if (!Binder::IsFn(k) && !Binder::IsType(k) && k != DeclKind::Macro && !b.D(of.d).type) {
        t = b.DeclType(x);
        if (!b.Knows(t) && r && r->kind == RefKind::Expr) t = b.TypeOf({b.home, r->id});
      }
      if (k == DeclKind::Field && x.in && !t) t = b.DeclType(x);
      const string s = b.Describe(of, t);
      if (s.empty() || !seen.insert(s).second) continue;
      if (++n > 8) {
        out.text += "\n(+" + std::to_string(m.v.size() - 8) + ")";
        break;
      }
      out.text += (out.text.empty() ? "" : "\n") + s;
      if (out.doc.empty()) {
        out.doc = b.Doc(of.d);
        if (out.doc.empty() && (Binder::IsFn(k) || k == DeclKind::Variable || k == DeclKind::Field)) {
          std::vector<DH> all;
          b.Redeclarations(of.d, all);
          for (DH o : all)
            if (out.doc.empty()) out.doc = b.Doc(o);
        }
      }
    }
    return !b.stopped && !out.text.empty();
  }

  void References(const Query& q, const std::function<bool(const Occurrence&)>& found) const override;
  void Members(const Query& q, std::vector<Target>& out, size_t limit) const override;
  void Implementations(const Query& q, bool up, std::vector<Target>& out) const override;
  void DropCaches() const override {
    Store::Drop();
    DropProjectCaches();
    Store::GiveBack();
  }
};

void CppSema::Implementations(const Query& q, bool up, std::vector<Target>& out) const {
  Binder b(q);
  b.maxSteps = 50000000;
  if (!b.Open()) return;
  const Meaning m = AtPos(b, q.pos);
  Answer a{b, out};
  Tree tree{b};
  for (auto& x : m.v) {
    DH d = b.Canon(x.d);
    if (b.D(d).kind == DeclKind::TypeAlias) {
      const Ty& y = b.Y(b.DeclType(x));
      if (y.k == K::Class) d = y.d;
    }
    if (IsClassKind(b.D(d).kind)) {
      d = b.ClassDef(d);
      std::vector<DH> v;
      if (up) tree.AllBases(d, v);
      else tree.AllDerived(d, v);
      for (DH o : v) a.Add({o});
    } else if (Binder::IsFn(b.D(d).kind)) {
      std::vector<DH> v;
      tree.Family(d, v, up, !up);
      for (DH o : v) {
        std::vector<Mem> p;
        Places(b, {o}, false, p);
        for (auto& y : p) a.Add(y);
      }
    }
  }
  if (b.Cancelled()) out.clear();
}

void CppSema::Members(const Query& q, std::vector<Target>& out, size_t limit) const {
  Binder b(q);
  b.maxSteps = 5000000;
  if (!b.Open()) return;
  const sv t = b.Text(b.home);
  Answer a{b, out};
  Access access(b, q.pos);
  Lister l{b, a, access, limit};
  std::unordered_set<uint64_t> seen;
  uint32_t p = std::min<uint32_t>(q.pos, (uint32_t)t.size());
  const bool colons = p >= 2 && t.substr(p - 2, 2) == "::", arrow = p >= 2 && t.substr(p - 2, 2) == "->";
  const bool dot = p >= 1 && t[p - 1] == '.' && !(p >= 2 && (t[p - 2] == '.' || isdigit((unsigned char)t[p - 2])) && !(p >= 3 && isalpha((unsigned char)t[p - 3])));
  if (colons || arrow || dot) {
    p -= dot ? 1 : 2;
    while (p && (unsigned char)t[p - 1] <= ' ') p--;
    const Left left = LeftOf(b, p);
    if (colons) {
      Found f;
      T type = 0;
      if (left.n) {
        f = b.NodeName(left.n, L_Type | L_Space);
        if (!f.space) type = b.TypeOfNode(left.n);
      }
      if (!f && left.e) {
        const Binder::Bound x = b.BindName(left.e);
        f = x.f;
        if (!f.space) type = b.TypeOf(left.e);
      }
      if (!f) {  // the parser made nothing of it: the names as they stand
        std::vector<string> parts;
        uint32_t e = p;
        for (;;) {
          uint32_t s = e;
          while (s && (isalnum((unsigned char)t[s - 1]) || t[s - 1] == '_')) s--;
          if (s == e) break;
          parts.emplace_back(t.substr(s, e - s));
          if (s < 2 || t.substr(s - 2, 2) != "::") break;
          e = s - 2;
        }
        if (parts.empty() && (!p || !strchr(">)]}", t[p - 1]))) return l.Space(kGlobal, false);
        for (size_t i = parts.size(); i--;) {
          if (i + 1 == parts.size()) f = b.Lookup(b.home, 0, p, parts[i], L_Type | L_Space);
          else if (f.space) f = b.In(b.home, f.space, parts[i]), b.Clean(f, L_Type | L_Space);
          else f = b.Member(b.TypeOfFound(f, {}, 0), parts[i], L_Type);
          if (!f) return;
        }
        if (!f.space) type = b.TypeOfFound(f, {}, 0);
      }
      if (f.space) l.Space(f.space, true);
      else if (type) {
        l.Class(type, false, 0, seen);  // what needs no object first
        std::stable_partition(out.begin(), out.end(), [](const Target& x) { return Binder::IsType(x.kind) || x.kind == DeclKind::EnumMember || x.flags & F_Static; });
      }
    } else if (left.e) {
      T x = b.TypeOf(left.e);
      if (arrow) x = b.Arrow(x);
      l.Class(x, true, 0, seen);
    }
    if (b.Cancelled()) out.clear();
    return;
  }
  // The names that can be used here.
  while (p && (isalnum((unsigned char)t[p - 1]) || t[p - 1] == '_')) p--;
  const Info& home = *b.files[b.home].body;
  const Unit& u = *home.u;
  std::vector<DeclId> loc;
  for (DeclId d : home.locals) {
    const Decl& x = u.decls[d];
    const Span at = x.kind == DeclKind::TypeParam && x.parent != kNone ? u.decls[x.parent].span : x.visible;
    if (at.has(p) && x.nameSpan.len) loc.push_back(d);
  }
  std::sort(loc.begin(), loc.end(), [&](DeclId x, DeclId y) { return u.decls[x].visible.pos > u.decls[y].visible.pos; });
  for (DeclId d : loc) {
    const string n(u.atoms[u.decls[d].name]);
    if (l.hidden.insert(n).second) a.Add({{b.home, d}}, n);
  }
  for (DH c : access.around) l.Class(b.Self(c), false, 0, seen);
  std::vector<uint32_t> spaces;
  for (DeclId s = home.ScopeAt(p); s != kNone; s = u.decls[s].parent)
    if (u.decls[s].kind == DeclKind::Namespace) {
      const uint32_t h = home.PathOf(s);
      if (std::find(spaces.begin(), spaces.end(), h) == spaces.end()) spaces.push_back(h);
    }
  if (std::find(spaces.begin(), spaces.end(), kGlobal) == spaces.end()) spaces.push_back(kGlobal);
  for (uint32_t s : spaces) l.Space(s, false);
  if (b.Cancelled()) out.clear();
}

// ---------------------------------------------------------------- references
void CppSema::References(const Query& q, const std::function<bool(const Occurrence&)>& found) const {
  std::shared_ptr<Store> store = Store::Get();
  std::unordered_set<uint64_t> same;  // path, place of the name
  string name;
  uint32_t space = 0, header = kNone;
  bool local = false, cls = false;
  auto key = [](Binder& b, DH d) { return (uint64_t)b.files[d.f].path << 32 | b.D(d).nameSpan.pos; };
  {
    Binder b(q, store);
    b.maxSteps = 50000000;
    if (!b.Open()) return;
    const Ref* r = RefAt(*b.files[b.home].body->u, q.pos);
    if (!r) return;
    const Meaning m = At(b, *r);
    name = b.Text(b.home).substr(r->span.pos, r->span.len);
    if (m.file != kNone) {
      header = b.files[m.file].path;
      name = Narrow(b.files[m.file].name.substr(b.files[m.file].name.find_last_of(L'\\') + 1));
    }
    space = m.space;
    if (!space && header == kNone) {
      if (m.v.empty()) return;
      std::vector<DH> all;
      for (auto& x : m.v) {
        DH d = b.Canon(x.d);
        const DeclKind k = b.D(d).kind;
        if (k == DeclKind::Constructor || k == DeclKind::Destructor)
          if (const DH c = b.ClassAround(d)) d = c;
        const Decl& y = b.D(d);
        if (y.flags & F_Local || y.kind == DeclKind::Param || y.kind == DeclKind::TypeParam || y.kind == DeclKind::Local || y.kind == DeclKind::Label) {
          local = d.f == b.home;
          cls |= IsClassKind(y.kind);
          all.push_back(d);
          continue;
        }
        name = b.Name(d);
        if (y.kind == DeclKind::Macro) {
          all.push_back(d);
          continue;
        }
        std::vector<DH> family{d};
        if (IsClassKind(y.kind) || y.kind == DeclKind::Enum) {
          cls = true;
          if (const DH full = b.ClassDef(d); !(full == d)) family.push_back(full);  // (it can be in a file this one does not see)
        }
        if (Binder::IsFn(y.kind)) Tree{b}.Family(d, family, true, true);
        for (DH f : family) b.Redeclarations(f, all);
      }
      for (DH d : all) same.insert(key(b, d));
      if (b.Cancelled() || same.empty()) return;
    }
  }
  std::vector<FileId> files;
  if (!local) {
    if (header != kNone) q.ws->Files(CppFrontend(), files);
    else q.ws->FilesMentioning(name, CppFrontend(), files);
  }
  files.erase(std::remove(files.begin(), files.end(), q.file), files.end());
  files.insert(files.begin(), q.file);
  if (name.starts_with("operator")) return;
  for (FileId f : files) {
    if (q.cancel && *q.cancel) return;
    if (header != kNone) {  // the stub says whether it can be
      auto u = q.ws->Stub(f);
      if (!u || std::none_of(u->imports.begin(), u->imports.end(), [&](auto& i) { return i.kind == ImportKind::Include && u->atoms[i.module].ends_with(name); })) continue;
    }
    Query at = q;
    at.file = f;
    Binder b(at, store);
    if (!b.Open()) continue;
    const sv text = b.Text(b.home);
    std::unordered_map<uint64_t, bool> known;
    for (const Ref& r : b.files[b.home].body->u->refs) {
      const bool include = header != kNone && r.kind == RefKind::Import;
      if (header != kNone ? !include : text.substr(r.span.pos, r.span.len) != name && !(cls && r.kind == RefKind::Decl && text[r.span.pos] == '~' && text.substr(r.span.pos, r.span.len).ends_with(name)))
        continue;
      if (q.cancel && *q.cancel) return;
      b.steps = 0, b.stopped = false, b.q.pos = r.span.pos;
      const Meaning m = At(b, r);
      Occurrence o{f, r.span};
      bool hit = false;
      if (header != kNone) {
        hit = m.file != kNone && b.files[m.file].path == header;
      } else if (space) {
        hit = m.space == space, o.isDecl = m.own;
      } else {
        for (auto& x : m.v) {
          DH d = b.Canon(x.d);
          const DeclKind k = b.D(d).kind;
          if (cls && (k == DeclKind::Constructor || k == DeclKind::Destructor))
            if (const DH c = b.ClassAround(d)) d = c;
          auto [it, fresh] = known.try_emplace(key(b, d));
          if (fresh) {
            it->second = same.count(it->first) > 0;
            if (!it->second && !local && !(b.D(d).flags & F_Local) && (Binder::IsFn(k) || IsClassKind(k) || k == DeclKind::Variable || k == DeclKind::Field)) {
              const uint64_t at0 = it->first;
              std::vector<DH> all;
              b.Redeclarations(d, all);
              if (IsClassKind(k))
                if (const DH full = b.ClassDef(d); !(full == d)) all.push_back(full), b.Redeclarations(full, all);
              bool any = false;
              for (DH z : all) any |= same.count(key(b, z)) > 0;
              known[at0] = any;
              hit |= any;
              continue;
            }
          }
          hit |= it->second;
        }
        o.isDecl = r.kind == RefKind::Decl;
      }
      if (!hit) continue;
      if (cls && text[r.span.pos] == '~') o.span = {r.span.end() - (uint32_t)name.size(), (uint32_t)name.size()};
      if (r.kind == RefKind::Expr) {
        const EH e{b.home, r.id}, up = b.Up(e);
        if (up) {
          const Expr& x = b.E(up);
          if (x.kind == ExprKind::Assign && x.a == e.id) o.write = true;
          if (x.kind == ExprKind::Unary) {
            const sv op = b.OpText(up);
            o.write = op == "++" || op == "--";
          }
        }
      }
      if (!found(o)) return;
    }
  }
}

// A question that runs into a file that changes while it is read has no answer. (One that runs out of memory ends with
// the job that asked: a part of the references must not pass for all of them.)
struct Guarded final : public CppSema {
  template <class F>
  static void Try(F f, std::vector<Target>& out) {
    try {
      f();
    } catch (const std::bad_alloc&) {
      out.clear();
      throw;
    } catch (const std::exception&) {
      out.clear();
    }
  }
  void Definition(const Query& q, std::vector<Target>& out) const override {
    Try([&] { CppSema::Definition(q, out); }, out);
  }
  void TypeDefinition(const Query& q, std::vector<Target>& out) const override {
    Try([&] { CppSema::TypeDefinition(q, out); }, out);
  }
  bool Hover(const Query& q, HoverInfo& out) const override {
    try {
      return CppSema::Hover(q, out);
    } catch (const std::bad_alloc&) {
      throw;
    } catch (const std::exception&) {
      return false;
    }
  }
  void References(const Query& q, const std::function<bool(const Occurrence&)>& found) const override {
    std::vector<Target> none;
    ScopeExit back([] { Store::GiveBack(); });  // (many files were parsed for it)
    Try([&] { CppSema::References(q, found); }, none);
  }
  void Members(const Query& q, std::vector<Target>& out, size_t limit) const override {
    Try([&] { CppSema::Members(q, out, limit); }, out);
  }
  void Implementations(const Query& q, bool up, std::vector<Target>& out) const override {
    Try([&] { CppSema::Implementations(q, up, out); }, out);
  }
};

const Guarded g_sema;

}  // namespace
}  // namespace lang::cpp

namespace lang {
const Semantics* CppSemantics() { return &cpp::g_sema; }
}  // namespace lang
