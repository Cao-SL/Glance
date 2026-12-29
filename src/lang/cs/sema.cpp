// The questions of sema.h for C#, answered with a Binder (binder.h). No state of its own: every question makes a
// Binder and drops it.
//
// What counts as a reference: the declaration and its other parts; for a type also "new T(...)" (which leads to a
// constructor), attributes and aliases; for a constructor what calls it by the name of the type; for a member also
// the ones it overrides or implements and everything else that overrides or implements those.
#include "binder.h"

namespace lang::cs {
namespace {

struct Meaning {  // what an identifier refers to
  std::vector<MemberRef> syms;
  std::vector<Place> places;
  sv item;  // Item1 of a tuple: declared by nobody
  TyP tuple = nullptr;  // ... of this one
  std::vector<TyP> types;
  sv ns;
  bool isNs = false;
  TyP value = nullptr;       // the type of the thing (a value's type, a function's result)
  std::vector<TyP> targs;
  bool viaNew = false;       // the name of the type in new T(...): `types` holds the type, `syms` the constructor
  explicit operator bool() const { return isNs || !syms.empty() || !places.empty() || !types.empty(); }
};

const Ref* RefAt(const Unit& u, uint32_t pos) {
  auto it = std::upper_bound(u.refs.begin(), u.refs.end(), pos, [](uint32_t p, const Ref& r) { return p < r.span.pos; });
  if (it == u.refs.begin()) return nullptr;
  --it;
  if (it->span.has(pos)) return &*it;
  return it->span.end() == pos ? &*it : nullptr;  // the caret behind the last character
}

// A method that is named but not called: the one the delegate it goes to can take.
void PickGroup(Binder& b, ExprId e, std::vector<MemberRef>& group) {
  if (group.size() < 2) return;
  DelegateSig d = b.SigOfDelegate(b.TargetType(e));
  if (!d.ok) return;
  std::vector<Arg> args;
  for (TyP p : d.params) {
    Arg a;
    a.fixed = p;
    args.push_back(a);
  }
  bool fits = false;
  auto best = b.Overload(group, args, {}, fits);
  if (!fits) return;
  group.clear();
  for (auto& c : best) group.push_back(c.m);
}

void OfExpr(Binder& b, ExprId e, Meaning& m) {
  Src* s = b.Cur();
  const Unit& u = *s->u;
  const Expr& x = u.exprs[e];
  if (x.kind == ExprKind::Label) {
    for (DeclId d = 0; d < u.decls.size(); d++)
      if (u.decls[d].kind == DeclKind::Label && u.decls[d].name == x.name && u.decls[d].visible.has(x.nameSpan.pos)) m.syms.push_back({{s, d}});
    return;
  }
  if (x.kind == ExprKind::NamedArg) {
    ExprId p = s->parent[e];
    if (!p) return;
    if (u.exprs[p].kind == ExprKind::Tuple) {
      m.places.push_back({s, x.nameSpan, s->Str(x.name), b.TypeOf(x.a)});
      m.value = b.TypeOf(x.a);
      return;
    }
    const Res r = b.Bind(p);
    for (auto& c : r.syms) {
      const Sig& g = b.SigOf(c.s);
      for (auto& q : g.params)
        if (q.name == s->Str(x.name)) m.syms.push_back({q.sym, c.in}), m.value = b.Subst(q.ty, c.in);
    }
    return;
  }
  const ExprId p = s->parent[e];
  const bool called = p && u.exprs[p].kind == ExprKind::Call && u.exprs[p].a == e;
  if (x.kind == ExprKind::Name && p && u.exprs[p].kind == ExprKind::Member && u.exprs[p].a == e && !u.exprs[p].nameSpan.empty()) {
    // "Color Color": which of the two is meant depends on what follows
    ExprId q = s->parent[p];
    const bool call = q && u.exprs[q].kind == ExprKind::Call && u.exprs[q].a == p;
    if (b.Bind(call ? q : p).colorType) {
      Hit h = b.LookupName(s, b.ScopeAt(x.span.pos), s->Str(x.name), 0, 0);
      if (TyP t = h.Type()) return void(m.types = {t});
    }
    const Res l = b.Bind(e);
    if (l.k == Res::Value && l.ty && l.ty->k == TK::Missing && l.ty->name == s->Str(x.name) && !b.ViaNull(p)) return;  // the type is not known: either
  }
  if (called) {
    const Res r = b.Bind(p);
    m.syms = r.syms, m.places = r.places, m.value = r.ty;
    if (!m.syms.empty() || !m.places.empty()) {
      const Res l = b.BindInvoked(e);
      if (l.k == Res::Value) m.value = l.ty;
      return;
    }
    const Res l = b.BindInvoked(e);
    if (l.k == Res::Methods) return;  // none of the known ones can be meant
    m.syms = l.syms, m.places = l.places, m.value = l.ty;
    return;
  }
  const Res r = b.Bind(e);
  switch (r.k) {
    case Res::Ns: m.isNs = true, m.ns = r.ns; break;
    case Res::Type:
      if (!r.types.empty()) m.types = r.types;
      else if (r.ty && (r.ty->k == TK::Named || r.ty->k == TK::Param)) m.types = {r.ty};
      break;
    case Res::Methods: {
      m.syms = r.syms;
      PickGroup(b, e, m.syms);
      break;
    }
    case Res::Value:
      m.syms = r.syms, m.places = r.places, m.value = r.ty;
      if (!m && x.kind == ExprKind::Member && r.ty) {
        const Res l = b.Bind(x.a);
        if (l.k == Res::Value && l.ty && b.Unwrap(l.ty)->k == TK::Tuple) m.item = s->Str(x.name), m.tuple = b.Unwrap(l.ty);
      }
      break;
    default: break;
  }
}

// pos: which part of a dotted name in a using directive is meant (kNone: all of it).
Meaning At(Binder& b, const Ref& ref, uint32_t pos = kNone) {
  Meaning m;
  Src* s = b.Cur();
  const Unit& u = *s->u;
  switch (ref.kind) {
    case RefKind::Decl: {
      const Decl& d = u.decls[ref.id];
      Sym x = b.Canon({s, ref.id});
      if (d.kind == DeclKind::Namespace) {
        m.isNs = true, m.ns = b.NsOf(s, ref.id);
      } else if (Binder::IsTypeKind(d.kind)) {
        m.types = {b.TypeOfDecl(x)->self};
      } else if (d.kind == DeclKind::TypeParam) {
        Hit h = b.LookupName(s, d.parent, s->Str(d.name), 0, 0);
        if (h.Type() && h.Type()->k == TK::Param) m.types = {h.Type()};
        else m.syms = {{x}};
      } else {
        TypeSym* t = b.EnclosingType(x);
        m.syms = {{x, t ? t->self : nullptr}};
        if (d.flags & F_Local || d.kind == DeclKind::Local || (d.parent != kNone && u.decls[d.parent].kind == DeclKind::Object)) m.value = b.LocalType({s, ref.id});
        else if (d.type || d.kind == DeclKind::EnumMember) m.value = b.SigOf(x).ret;
        if (d.parent != kNone && u.decls[d.parent].kind == DeclKind::Object) {
          m.syms[0].in = b.AnonOf(d.parent);
        }
      }
      break;
    }
    case RefKind::Expr: OfExpr(b, ref.id, m); break;
    case RefKind::Type: {
      const Type& t = u.types[ref.id];
      DeclId scope = b.ScopeAt(ref.span.pos);
      if (t.kind == TypeKind::Named) {
        m.value = b.TypeAt(s, t.a, scope);
        m.places.push_back({s, t.nameSpan, s->Str(t.name), m.value});
        break;
      }
      int flags = 0;
      auto owner = s->typeOwner.find(ref.id);
      if (owner != s->typeOwner.end() && u.exprs[owner->second].kind == ExprKind::Attribute) flags |= Binder::N_Attribute;
      // in the bases and constraints of a type its members are not in scope
      if (scope != kNone && Binder::IsTypeKind(u.decls[scope].kind) && !u.decls[scope].body.has(ref.span.pos) && ref.span.pos > u.decls[scope].nameSpan.pos) flags |= Binder::N_InBases;
      Hit h = b.ResolveTypeNode(s, ref.id, scope, flags);
      if (h.isNs) {
        m.isNs = true, m.ns = h.ns;
        break;
      }
      for (TyP x : h.types)
        if (x->k == TK::Named || x->k == TK::Param) m.types.push_back(x);
      if (owner != s->typeOwner.end() && m.types.size() == 1) {
        const Res& r = b.Bind(owner->second);
        m.syms = r.syms, m.viaNew = true;
      }
      break;
    }
    case RefKind::Import: {
      const Import& i = u.imports[ref.id];
      if (pos != kNone && i.moduleSpan.has(pos)) {
        sv text = sv(*s->text).substr(i.moduleSpan.pos, i.moduleSpan.len);
        size_t dot = text.find('.', pos - i.moduleSpan.pos);
        if (dot != text.npos && text.find('<') == text.npos) {  // the first part of A.B.C
          const DeclId outside = i.scope;
          Hit h = b.ResolveDotted(s, outside, text.substr(0, dot));
          if (h.isNs) m.isNs = true, m.ns = h.ns;
          else if (h.Type()) m.types = {h.Type()};
          break;
        }
      }
      auto& all = b.UsingsOf(s, i.scope);
      for (size_t k = 0; k < all.size(); k++) {
        if (all[k].s != s || all[k].import != ref.id) continue;
        b.Resolve(all[k], i.scope);
        const auto& v = b.UsingsOf(s, i.scope)[k];
        if (v.type && (v.type->k == TK::Named || v.type->k == TK::Param)) m.types = {v.type};
        else if (!v.type && !v.ns.empty()) m.isNs = true, m.ns = v.ns;
      }
      break;
    }
  }
  return m;
}

// ---------------------------------------------------------------- where things are
Span NameOf(Sym x) {
  const Decl& d = *x;
  if (!d.nameSpan.empty()) return d.nameSpan;
  const Unit& u = *x.s->u;
  if (d.kind == DeclKind::Constructor && d.parent != kNone) return u.decls[d.parent].nameSpan;  // class C(int x)
  if (d.kind == DeclKind::Property && d.init && !u.exprs[d.init].nameSpan.empty()) return u.exprs[d.init].nameSpan;  // new { a.B }
  if (d.kind == DeclKind::Property && d.flags & F_Implicit)  // record R(int X)
    for (DeclId c = x.d; c-- > 0;) {
      if (u.decls[c].kind == DeclKind::Param && u.decls[c].span.pos == d.span.pos) return u.decls[c].nameSpan;
      if (u.decls[c].span.pos < d.span.pos && u.decls[c].kind == DeclKind::Constructor) break;
    }
  return d.nameSpan.empty() ? Span{d.span.pos, 0} : d.nameSpan;
}

struct Answer {
  Binder& b;
  std::vector<Target>& out;
  size_t limit = 10000;

  bool libraries = false;  // what comes from an assembly is shown in a file made for that (generate.h)

  void Add(const MemberRef& m, const std::vector<TyP>* targs = nullptr, bool parts = true) {
    if (!m.s || out.size() >= limit) return;
    Sym at = m.s;
    if (at.s->lib && libraries) at = b.InFile(at);
    if (!at || at.s->file == kNone) return;
    Target t;
    t.file = at.s->file, t.name = NameOf(at), t.whole = at->span, t.kind = m.s->kind, t.flags = m.s->flags;
    for (auto& o : out)
      if (o.file == t.file && o.name.pos == t.name.pos && o.whole.pos == t.whole.pos && o.kind == t.kind) return;
    t.label = b.Label({m.s}, targs);
    out.push_back(std::move(t));
    if (parts)
      if (auto* other = b.OtherParts(m.s))
        for (Sym p : *other) Add({p, m.in}, targs, false);
  }
  void Add(TyP t) {
    if (t->k == TK::Param) {
      if (t->def) {  // every part of a partial type writes it
        for (Sym p : t->def->parts) {
          uint32_t n = (uint32_t)(t->def->params.size() - t->def->arity);
          for (DeclId c = p.s->First(p.d); c != kNone; c = p.s->Next(c))
            if (p.s->u->decls[c].kind == DeclKind::TypeParam && n++ == t->index) Add({{p.s, c}});
        }
      } else {
        Add({t->owner});
      }
      return;
    }
    if (t->k == TK::Named)
      for (Sym p : t->def->parts) Add({p});
  }
  void Add(const Place& p) {
    Target t;
    t.file = p.s->file, t.name = t.whole = p.at, t.kind = DeclKind::Field, t.label = string(p.name);
    out.push_back(std::move(t));
  }
  void Namespace(sv ns) {
    View* v = b.Cur()->view;
    size_t dot = ns.rfind('.');
    for (Sym s : b.Names(dot == ns.npos ? ns : ns.substr(dot + 1)).spaces) {
      if (out.size() >= std::min<size_t>(limit, 200)) return;
      if (b.NsOf(s.s, s.d) == ns && b.Tier(v, s.s->file) < 2) Add({s});
    }
  }
};

// The declared type behind arrays, nullables and pointers.
TyP Bare(TyP t) {
  for (int i = 0; t && i < 10; i++) {
    if (t->k == TK::Array || t->k == TK::Pointer) t = t->elem;
    else if (Binder::Sp(t) == S_Nullable) t = t->args[0];
    else break;
  }
  return t;
}

// ---------------------------------------------------------------- identity across Binders
struct Key {
  uint64_t where = 0;  // a file, or a library type
  uint32_t decl = kNone;
  uint8_t kind = 0;    // 0 in a stub, 1 in an assembly, 2 inside a function
  bool operator==(const Key&) const = default;
};
struct KeyHash {
  size_t operator()(const Key& k) const { return (size_t)((k.where * 31 + k.decl) * 0x9E3779B97F4A7C15ull) + k.kind; }
};
using Keys = std::unordered_set<Key, KeyHash>;

Key KeyOf(Binder& b, Sym s) {
  s = b.Canon(s);
  if (s.s->file == kNone) return {s.s->libKey, s.d, 1};
  return {s.s->file, s.d, (uint8_t)(s.s->body ? 2 : 0)};
}

// Members that `m` overrides or implements, at any distance. direct: only the nearest ones.
void Above(Binder& b, Sym m, std::vector<MemberRef>& out, bool hidden = false) {
  TypeSym* t = b.EnclosingType(m);
  const DeclKind k = m->kind;
  if (!t || (k != DeclKind::Method && k != DeclKind::Property && k != DeclKind::Event && k != DeclKind::Indexer)) return;
  b.LoadClosure(t);
  sv name = m.s->Str(m->name);
  const bool explicitly = m->bases.count && m->flags & F_Private;
  TyP only = explicitly ? b.TypeAt(m.s, m.s->u->lists[m->bases.first], m->parent) : nullptr;
  // A member of an interface hides, it does not implement. For references (`hidden`) it still counts: what implements
  // the one implements the other.
  if (t->kind == DeclKind::Interface && !explicitly && !hidden) return;
  for (TyP c : t->closure) {
    const bool iface = c->def->kind == DeclKind::Interface;
    if (explicitly ? !b.Same(c, only) : iface ? (m->flags & (F_Private | F_Protected)) != 0 || (m->flags & F_Static && !(m->flags & F_Override)) : !(m->flags & F_Override)) continue;
    for (Sym o : b.Declared(c->def, name))
      if (b.SameSig({m, t->self}, {o, c})) {
        if (!iface && !(o->flags & (F_Virtual | F_Abstract | F_Override))) continue;
        if (iface && !explicitly) {  // it has to give the very same type
          const Sig &a = b.SigOf(m), &g = b.SigOf(o);
          const TyP want = g.ret ? b.Subst(g.ret, c, &g.tparams, &a.tparams) : nullptr;
          if (want && a.ret && Binder::Known(want) && Binder::Known(a.ret) && !b.Same(want, a.ret)) continue;
          bool taken = false;  // by an explicit one next to it
          for (Sym x : b.Declared(t, name))
            if (x->bases.count && x->flags & F_Private && x->kind == k && b.SameSig({x, t->self}, {o, c}))
              if (TyP of = b.TypeAt(x.s, x.s->u->lists[x->bases.first], x->parent); of && b.Same(of, c)) taken = true;
          if (taken) continue;
        }
        out.push_back({o, c});
      }
  }
}

// What all members that stand for one another have in common: the declarations at the top.
void Roots(Binder& b, Sym m, Keys& out) {
  m = b.Canon(m);
  std::vector<MemberRef> up;
  Above(b, m, up, true);
  bool any = false;
  for (auto& o : up) {
    if (o.s->flags & F_Override) continue;
    out.insert(KeyOf(b, o.s)), any = true;
  }
  if (!any) out.insert(KeyOf(b, m));
}

// ---------------------------------------------------------------- derived types
// The types of the workspace that have `t` among their bases, directly or not.
void Derived(Binder& b, TypeSym* t, std::vector<TypeSym*>& out, size_t limit) {
  std::unordered_set<TypeSym*> seen{t};
  std::vector<TypeSym*> todo{t};
  for (size_t i = 0; i < todo.size() && out.size() < limit; i++) {
    TypeSym* of = todo[i];
    std::vector<FileId> files;
    b.Ws()->FilesMentioning(of->name, CSharpFrontend(), files);
    for (FileId f : files) {
      if (b.Cancelled()) return;
      Src* s = b.StubOf(f);
      if (!s) continue;
      for (DeclId d = 0; d < s->u->decls.size(); d++) {
        const Decl& x = s->u->decls[d];
        if (!Binder::IsTypeKind(x.kind) || !x.bases.count || !x.name) continue;
        bool named = false;  // cheap first: does a base (or an alias) have this name?
        for (uint32_t k = 0; k < x.bases.count && !named; k++) {
          const Type& bt = s->u->types[s->u->lists[x.bases.first + k]];
          named = s->Str(bt.name) == of->name;
          for (auto& im : s->u->imports) named |= im.kind == ImportKind::Alias && im.alias == bt.name;
        }
        if (!named) continue;
        TypeSym* y = b.TypeOfDecl({s, d});
        if (seen.count(y)) continue;
        b.LoadBases(y);
        if (std::none_of(y->bases.begin(), y->bases.end(), [&](TyP q) { return q->def == of; })) continue;
        seen.insert(y), todo.push_back(y), out.push_back(y);
        if (out.size() >= limit) return;
      }
    }
  }
}

bool Writes(const Src* s, ExprId e) {
  const Unit& u = *s->u;
  ExprId p = s->parent[e];
  if (!p) return false;
  const Expr& x = u.exprs[p];
  if (x.kind == ExprKind::Assign) return x.a == e;
  if (x.kind == ExprKind::Unary && x.op == Op::Arith) {
    sv t = sv(*s->text).substr(x.span.pos, x.span.len);
    return t.starts_with("++") || t.starts_with("--") || t.ends_with("++") || t.ends_with("--");
  }
  if (x.kind == ExprKind::Tuple && s->parent[p] && u.exprs[s->parent[p]].kind == ExprKind::Assign) return u.exprs[s->parent[p]].a == p;
  if (x.kind == ExprKind::Call || x.kind == ExprKind::New) {
    sv t = sv(*s->text).substr(0, u.exprs[e].span.pos);
    while (!t.empty() && isspace((unsigned char)t.back())) t.remove_suffix(1);
    return t.ends_with("ref") || t.ends_with("out");
  }
  return false;
}

// ---------------------------------------------------------------- the interface
class CSharpSema final : public Semantics {
 public:
  void Definition(const Query& q, std::vector<Target>& out) const override {
    Binder b(q.ws, q.cancel);
    Src* s = b.Open(q.file);
    const Ref* r = s ? RefAt(*s->u, q.pos) : nullptr;
    if (!r) return;
    Meaning m = At(b, *r, q.pos);
    Answer a{b, out};
    a.libraries = true;
    if (m.viaNew && !m.syms.empty()) {
      const size_t n = out.size();
      for (auto& x : m.syms) a.Add(x);
      if (out.size() > n) return;
    }
    if (m.viaNew) m.syms.clear();
    for (auto& x : m.syms) a.Add(x);
    for (auto& x : m.places) a.Add(x);
    for (TyP t : m.types) a.Add(t);
    if (m.isNs) a.Namespace(m.ns);
    if (out.empty() && m.tuple)  // of a library's signature: the field behind the name
      for (size_t i = 0; i < m.tuple->args.size(); i++) {
        const string field = "Item" + std::to_string(i + 1);
        if (m.item != field && !(i < m.tuple->names.size() && m.tuple->names[i] == m.item)) continue;
        auto& vt = b.FindTypes(s->view, "System", "ValueTuple", (int)m.tuple->args.size());
        Binder::Found f;
        if (vt.size() == 1) b.FindMembers(b.Named(vt[0], m.tuple->args), field, kNone, 0, f);
        for (auto& x : f.all) a.Add(x);
        break;
      }
  }

  void TypeDefinition(const Query& q, std::vector<Target>& out) const override {
    Binder b(q.ws, q.cancel);
    Src* s = b.Open(q.file);
    const Ref* r = s ? RefAt(*s->u, q.pos) : nullptr;
    if (!r) return;
    Meaning m = At(b, *r, q.pos);
    Answer a{b, out};
    a.libraries = true;
    if (!m.types.empty()) {
      for (TyP t : m.types) a.Add(t);
      return;
    }
    if (TyP t = Bare(m.value); t && t->k != TK::Unknown) a.Add(t);
  }

  bool Hover(const Query& q, HoverInfo& out) const override {
    Binder b(q.ws, q.cancel);
    Src* s = b.Open(q.file);
    const Ref* r = s ? RefAt(*s->u, q.pos) : nullptr;
    if (!r) return false;
    Meaning m = At(b, *r, q.pos);
    if (!m && m.item.empty()) return false;
    out.token = r->span;
    auto line = [&](string t) { out.text += (out.text.empty() ? "" : "\n") + t; };
    Sym doc;
    if (m.viaNew && !m.syms.empty()) m.types.clear();
    for (auto& x : m.syms) {
      const Decl& d = *x.s;
      TyP type = m.syms.size() == 1 ? m.value : nullptr;
      std::vector<TyP> targs;
      if (d.kind == DeclKind::Method || d.kind == DeclKind::Function) type = b.Subst(b.SigOf(x.s).ret, x.in);
      else if (!type && !(d.flags & F_Local) && d.kind != DeclKind::Constructor) type = b.MemberType(x);
      line(b.Describe(x, type, targs.empty() ? nullptr : &targs));
      if (!doc) doc = x.s;
    }
    for (auto& x : m.places) line("(tuple element) " + b.Str(x.ty) + " " + string(x.name));
    if (!m.item.empty()) line("(tuple element) " + b.Str(m.value) + " " + string(m.item));
    for (TyP t : m.types) {
      if (t->k == TK::Param) {
        line(b.Describe({t->owner}));
      } else if (t->def->parts.empty()) {
        line(b.Str(t));
      } else {
        line(b.Describe({t->def->parts[0]}, t));
        if (!doc) doc = t->def->parts[0];
      }
    }
    if (m.isNs) line("namespace " + string(m.ns));
    if (doc && !Cancelled(q)) {
      out.doc = b.DocText(doc);
      if (out.doc.empty() && doc->kind == DeclKind::Constructor)
        if (TypeSym* t = b.EnclosingType(doc)) out.doc = b.DocText(t->parts[0]);
    }
    return !out.text.empty();
  }

  void References(const Query& q, const std::function<bool(const Occurrence&)>& found) const override {
    auto b = std::make_unique<Binder>(q.ws, q.cancel);
    Src* s = b->Open(q.file);
    const Ref* r = s ? RefAt(*s->u, q.pos) : nullptr;
    if (!r) return;
    Meaning m = At(*b, *r, q.pos);
    if (!m) return;
    if (m.viaNew && !m.syms.empty()) m.types.clear();
    // what is looked for
    Keys keys;
    std::unordered_set<string> names;
    string ns;
    Span place;
    bool isLocal = false;
    FileId home = kNone;  // where it is declared
    auto add = [&](Sym x) {
      const Decl& d = *x;
      home = x.s->file;
      names.insert(string(x.s->Str(d.name)));
      isLocal |= (d.flags & F_Local) || x.s->body;
      if (d.kind == DeclKind::Param && !x.s->body) {
        // a parameter can be named by callers, and the one of a record is a property as well
        const Decl& p = x.s->u->decls[d.parent];
        isLocal = p.kind == DeclKind::Function;
        if (p.kind == DeclKind::Constructor && p.flags & F_Implicit)
          for (DeclId c = x.s->First(p.parent); c != kNone; c = x.s->Next(c))
            if (x.s->u->decls[c].kind == DeclKind::Property && x.s->u->decls[c].flags & F_Implicit && x.s->u->decls[c].name == d.name) keys.insert(KeyOf(*b, {x.s, c}));
        keys.insert(KeyOf(*b, x));
        if (auto* other = b->OtherParts({x.s, d.parent})) {  // the same one in the other part of a partial method
          uint32_t n = 0;
          for (DeclId c = x.s->First(d.parent); c != kNone && c != x.d; c = x.s->Next(c)) n += x.s->u->decls[c].kind == DeclKind::Param;
          for (Sym y : *other) {
            uint32_t k = 0;
            for (DeclId c = y.s->First(y.d); c != kNone; c = y.s->Next(c))
              if (y.s->u->decls[c].kind == DeclKind::Param && k++ == n) keys.insert(KeyOf(*b, {y.s, c}));
          }
        }
        return;
      }
      if (d.kind == DeclKind::Property && d.flags & F_Implicit && !x.s->body)
        for (DeclId c = 0; c < x.d; c++)
          if (x.s->u->decls[c].kind == DeclKind::Param && x.s->u->decls[c].span.pos == d.span.pos) keys.insert(KeyOf(*b, {x.s, c}));
      Roots(*b, x, keys);
      if (auto* other = b->OtherParts(x))
        for (Sym y : *other) keys.insert(KeyOf(*b, y));
    };
    for (auto& x : m.syms) add(b->Canon(x.s));
    for (TyP t : m.types) {
      if (t->k == TK::Param) {
        if (t->def)
          for (Sym p : t->def->parts) {
            uint32_t n = (uint32_t)(t->def->params.size() - t->def->arity);
            for (DeclId c = p.s->First(p.d); c != kNone; c = p.s->Next(c))
              if (p.s->u->decls[c].kind == DeclKind::TypeParam && n++ == t->index) keys.insert(KeyOf(*b, {p.s, c}));
          }
        else keys.insert(KeyOf(*b, t->owner));
        names.insert(string(t->name)), home = t->owner.s->file, isLocal = !t->def || t->def->parts.size() == 1;
        continue;
      }
      for (Sym p : t->def->parts) keys.insert(KeyOf(*b, p)), home = p.s->file;
      names.insert(string(t->def->name));
      if (t->def->name.ends_with("Attribute") && t->def->name.size() > 9) names.insert(string(t->def->name.substr(0, t->def->name.size() - 9)));
    }
    if (!m.places.empty()) {
      // an element of a tuple: it has no declaration of its own, its name is where the type is written. In a signature
      // that can be seen from other files, inside a body only from this one.
      place = m.places[0].at, isLocal = true, home = m.places[0].s->file;
      if (Src* o = home == kNone ? nullptr : b->StubOf(home))
        for (auto& t : o->u->types) {
          if (t.kind == TypeKind::Named) isLocal &= t.nameSpan.pos != place.pos;
          else if (t.kind == TypeKind::Tuple)  // an element without a name
            for (uint32_t i = 0; i < t.args.count; i++) isLocal &= o->u->types[o->u->lists[t.args.first + i]].span.pos != place.pos;
        }
      names.insert(string(m.places[0].name));
    }
    if (m.isNs) ns = m.ns, names.insert(ns.substr(ns.rfind('.') + 1));
    if (keys.empty() && ns.empty() && place.empty()) return;

    std::vector<FileId> files{q.file};
    if (!isLocal) {
      std::vector<FileId> all;
      for (auto& n : names) q.ws->FilesMentioning(n, CSharpFrontend(), all);
      std::sort(all.begin(), all.end());
      all.erase(std::unique(all.begin(), all.end()), all.end());
      for (FileId f : all)
        if (f != q.file) files.push_back(f);
    }
    size_t bytes = 0;
    for (FileId f : files) {
      if (Cancelled(q)) return;
      if (bytes > (12u << 20)) b = std::make_unique<Binder>(q.ws, q.cancel), bytes = 0;  // (what it has seen adds up)
      if (home != kNone && !isLocal && b->Tier(b->ViewOf(f), home) == 2) continue;  // cannot see it
      Src* c = b->Open(f);
      if (!c) continue;
      bytes += UnitBytes(*c->u);
      // the names it goes by in this file
      std::vector<Atom> atoms;
      const Unit& u = *c->u;
      for (Atom a : u.idents)
        if (names.count(string(u.Str(a)))) atoms.push_back(a);
      if (!m.types.empty())
        for (uint32_t i = 0; i < u.imports.size(); i++) {
          if (u.imports[i].kind != ImportKind::Alias) continue;
          Meaning x = At(*b, {u.imports[i].aliasSpan, RefKind::Import, i});
          for (TyP t : x.types)
            if (t->k == TK::Named && !t->def->parts.empty() && keys.count(KeyOf(*b, t->def->parts[0]))) atoms.push_back(u.imports[i].alias);
        }
      std::unordered_map<Key, bool, KeyHash> known;
      for (const Ref& ref : u.refs) {
        Atom name = 0;
        switch (ref.kind) {
          case RefKind::Decl: name = u.decls[ref.id].name; break;
          case RefKind::Expr: name = u.exprs[ref.id].name; break;
          case RefKind::Type: name = u.types[ref.id].name; break;
          case RefKind::Import: name = u.imports[ref.id].alias; break;
        }
        const bool import = ref.kind == RefKind::Import && (!m.types.empty() || m.isNs);
        if (!import && std::find(atoms.begin(), atoms.end(), name) == atoms.end()) continue;
        b->NewQuestion();
        if (Cancelled(q)) return;
        Meaning x = At(*b, ref);
        bool hit = false;
        if (!ns.empty()) hit = x.isNs && x.ns == ns;
        for (auto& p : x.places) hit |= !place.empty() && p.s->file == home && p.at.pos == place.pos;
        auto one = [&](Sym y) {
          y = b->Canon(y);
          Key k = KeyOf(*b, y);
          if (keys.count(k)) return true;
          if (y->flags & F_Local || Binder::IsTypeKind(y->kind)) return false;
          auto [it, fresh] = known.try_emplace(k, false);
          if (fresh) {
            Keys up;
            Roots(*b, y, up);
            for (auto& z : up) it->second |= keys.count(z) > 0;
          }
          return it->second;
        };
        for (auto& y : x.syms) hit |= one(y.s);
        // the constructors of a type carry its name
        if (ref.kind == RefKind::Decl && !m.types.empty() && u.decls[ref.id].kind == DeclKind::Constructor) hit |= one({c, u.decls[ref.id].parent});
        for (TyP t : x.types) {
          if (t->k == TK::Named)
            for (Sym p : t->def->parts) hit |= keys.count(KeyOf(*b, p)) > 0;
          else if (t->owner) {
            hit |= keys.count(KeyOf(*b, t->owner)) > 0;
          }
        }
        if (!hit) continue;
        Occurrence o;
        o.file = f, o.span = ref.span, o.isDecl = ref.kind == RefKind::Decl;
        if (ref.kind == RefKind::Expr) o.write = Writes(c, ref.id);
        else if (o.isDecl) o.write = u.decls[ref.id].init != 0 && !Binder::IsTypeKind(u.decls[ref.id].kind);
        if (!found(o)) return;
      }
    }
  }

  void DropCaches() const override {
    DropLibraries();
    DropAssemblyLists();
    DropProjects();
  }

  void Members(const Query& q, std::vector<Target>& out, size_t limit) const override {
    Binder b(q.ws, q.cancel);
    Src* s = b.Open(q.file);
    if (!s || q.pos > s->text->size()) return;
    const Unit& u = *s->u;
    const string& text = *s->text;
    Answer a{b, out, limit};
    uint32_t dot = q.pos;
    if (dot && text[dot - 1] == '.') dot--;
    else if (dot > 1 && (text.compare(dot - 2, 2, "->") == 0 || text.compare(dot - 2, 2, "::") == 0)) dot -= 2;
    else dot = kNone;
    const DeclId scope = b.ScopeAt(q.pos ? q.pos - 1 : 0);
    b.HasNamespace(s->view, "System");  // (opens the library)
    std::unordered_set<string> seen;  // what is written behind the dot, with the parameter types
    auto add = [&](const MemberRef& m) {
      if (out.size() >= limit) return false;
      const Decl& d = *m.s;
      if (!d.name) return true;
      Target t;
      t.label = b.Label({m.s});
      size_t at = t.label.rfind('.', t.label.find('('));
      if (!seen.insert(at == string::npos ? t.label : t.label.substr(at)).second) return true;
      t.kind = d.kind, t.flags = d.flags, t.ident = Written(m.s.s->Str(d.name));
      if (m.s.s->file != kNone) t.file = m.s.s->file, t.name = NameOf(m.s), t.whole = d.span;
      out.push_back(std::move(t));
      return true;
    };
    // outside: through a value that is not this or base: a protected member only when the value is one of the own kind
    auto members = [&](TyP t, bool wantStatic, bool wantInstance, bool outside) {
      std::vector<TyP> levels{t};
      if (t->k == TK::Tuple)
        for (size_t i = 0; i < t->args.size(); i++) {
          Target x;
          x.kind = DeclKind::Field, x.label = i < t->names.size() && !t->names[i].empty() ? string(t->names[i]) : "Item" + std::to_string(i + 1);
          x.ident = Written(x.label);
          if (i < t->places.size() && t->places[i].len && t->src) x.file = t->src->file, x.name = x.whole = t->places[i];
          out.push_back(std::move(x));
        }
      // what nobody wrote, but is there
      auto implied = [&](Sym at, const char* name) {
        Target x;
        x.kind = DeclKind::Method, x.ident = name, x.label = b.Label({at}) + "." + name + "(...)";
        if (!seen.insert(string(".") + name + "(...)").second) return;
        if (at.s->file != kNone) x.file = at.s->file, x.name = NameOf(at), x.whole = at->span;
        out.push_back(std::move(x));
      };
      if (wantInstance && t->k == TK::Named && !t->def->parts.empty()) {
        const Sym p = t->def->parts[0];
        if (t->def->kind == DeclKind::Delegate)
          for (const char* n : {"Invoke", "BeginInvoke", "EndInvoke"}) implied(p, n);
        for (Sym r : t->def->parts) {
          if (!(r->flags & F_Record)) continue;
          bool any = false;  // (the parameters behind its name belong to a constructor, or to the record itself)
          for (DeclId c = r.s->First(r.d); c != kNone; c = r.s->Next(c)) {
            const Decl& x = r.s->u->decls[c];
            any |= x.kind == DeclKind::Param || (x.kind == DeclKind::Constructor && x.flags & F_Implicit && r.s->First(c) != kNone);
          }
          if (any && b.Declared(t->def, "Deconstruct").empty()) implied(r, "Deconstruct");
        }
      }
      if (t->k == TK::Tuple && wantInstance) {
        auto& vt = b.FindTypes(s->view, "System", "ValueTuple", (int)std::min<size_t>(t->args.size(), 8));
        if (vt.size() == 1) levels[0] = b.Named(vt[0], t->args);
      }
      if (t->k == TK::Anon)
        for (DeclId c = t->owner.s->First(t->owner.d); c != kNone; c = t->owner.s->Next(c)) add({{t->owner.s, c}, t});
      if (t->k == TK::Array) levels[0] = b.SpecialTy(S_Array);
      const TyP top = levels[0];  // (a copy: the list grows)
      b.AllBases(top, levels);
      const bool iface = t->k == TK::Param || (t->k == TK::Named && t->def->kind == DeclKind::Interface);
      if (iface) levels.push_back(b.SpecialTy(S_Object));
      for (TyP l : levels) {
        if (l->k != TK::Named || (!iface && l != levels[0] && l->def->kind == DeclKind::Interface)) continue;
        b.EachMember(l->def, [&](Sym m) {
          const Decl& d = *m;
          const bool st = (d.flags & F_Static) || d.kind == DeclKind::EnumMember || Binder::IsTypeKind(d.kind);
          if (d.kind == DeclKind::Indexer || (st ? !wantStatic : !wantInstance) || !b.Usable(m, l->def, scope, outside ? t : nullptr)) return true;
          return add({m, l});
        });
        if (wantStatic && l == levels[0])  // methods of extension blocks can be called as the static methods they are
          for (Sym p : l->def->parts)
            for (DeclId c = p.s->First(p.d); c != kNone; c = p.s->Next(c))
              if (Binder::IsBlock(p.s->u->decls[c]))
                for (DeclId m = p.s->First(c); m != kNone; m = p.s->Next(m))
                  if (p.s->u->decls[m].kind == DeclKind::Method && b.Usable({p.s, m}, l->def, scope, nullptr)) add({{p.s, m}, l});
      }
    };
    // the stubs of the files this one can see: only for what no name can be asked for
    // (in these namespaces: a file with something in A.B mentions "B"; whether `wanted` is in it is seen before more
    // is made of it)
    auto everyFile = [&](const std::vector<sv>& spaces, auto&& wanted, const std::function<void(Src*)>& fn) {
      std::vector<FileId> files;
      if (std::find(spaces.begin(), spaces.end(), sv()) != spaces.end()) {
        b.Ws()->Files(CSharpFrontend(), files);
      } else {
        for (sv ns : spaces) b.Ws()->FilesMentioning(ns.substr(ns.rfind('.') + 1), CSharpFrontend(), files);
        std::sort(files.begin(), files.end());
        files.erase(std::unique(files.begin(), files.end()), files.end());
      }
      size_t n = 0;
      for (FileId f : files) {
        if (Cancelled(q) || out.size() >= limit || ++n > 5000) return;
        if (b.Tier(s->view, f) > 1) continue;
        auto unit = b.Ws()->Stub(f);
        if (unit && std::any_of(unit->decls.begin(), unit->decls.end(), wanted))
          if (Src* o = b.StubOf(f)) fn(o);
      }
    };
    auto isType = [](const Decl& x) { return Binder::IsTypeKind(x.kind) && x.name; };
    auto isSpace = [](const Decl& x) { return x.kind == DeclKind::Namespace; };
    auto isExtension = [](const Decl& x) { return (x.flags & F_Extension) && (x.kind == DeclKind::Method || x.kind == DeclKind::Property); };
    auto typesIn = [&](const std::vector<sv>& spaces) {
      everyFile(spaces, isType, [&](Src* o) {
        for (DeclId d = 0; d < o->u->decls.size(); d++) {
          const Decl& x = o->u->decls[d];
          if (!isType(x) || (x.parent != kNone && o->u->decls[x.parent].kind != DeclKind::Namespace)) continue;
          if (std::find(spaces.begin(), spaces.end(), b.NsOf(o, x.parent)) != spaces.end()) add({{o, d}});
        }
      });
      if (s->view->lib)
        for (sv n : spaces) {
          std::vector<Library::Id> ids;
          s->view->lib->TypesIn(n, ids);
          for (auto id : ids) {
            if (out.size() >= limit) return;
            const auto t = s->view->lib->Name(id);
            Target x;
            x.kind = t.kind, x.flags = t.flags;
            x.label = (t.ns.empty() ? "" : string(t.ns) + ".") + string(t.name);
            x.ident = Written(t.name);
            if (t.arity) x.label += "<" + string(t.arity - 1u, ',') + ">";
            out.push_back(std::move(x));
          }
        }
    };
    auto subspaces = [&](sv ns) {
      std::unordered_set<string> names;
      everyFile({ns}, isSpace, [&](Src* o) {
        for (DeclId d = 0; d < o->u->decls.size(); d++)
          if (o->u->decls[d].kind == DeclKind::Namespace && b.NsOf(o, o->u->decls[d].parent) == ns && names.insert(string(o->Str(o->u->decls[d].name))).second) add({{o, d}});
      });
      if (s->view->lib) {
        std::vector<string> more;
        s->view->lib->Namespaces(ns, more);
        for (auto& n : more) {
          if (!names.insert(n).second || out.size() >= limit) continue;
          Target t;
          t.kind = DeclKind::Namespace, t.label = ns.empty() ? n : string(ns) + "." + n, t.ident = Written(n);
          out.push_back(std::move(t));
        }
      }
    };

    if (dot != kNone) {
      uint32_t end = dot;
      if (end && text[end - 1] == '?') end--;
      while (end && isspace((unsigned char)text[end - 1])) end--;
      // the expression in front: the left side of the member access that stands here, or the longest one ending here
      ExprId e = 0;
      for (ExprId i = 1; i < u.exprs.size(); i++) {
        const Expr& x = u.exprs[i];
        if (x.kind == ExprKind::Member && x.a && u.exprs[x.a].span.end() <= dot && u.exprs[x.a].span.end() + 8 > end && x.span.pos < dot && x.span.end() + 1 >= dot &&
            text.find_first_not_of(" \t\r\n?!)", u.exprs[x.a].span.end()) == dot)
          e = x.a;
      }
      Res r;
      if (e) {
        r = b.Bind(e);
      } else {
        TypeId best = 0;
        for (TypeId t = 1; t < u.types.size(); t++)
          if (u.types[t].span.end() == end && (!best || u.types[t].span.len > u.types[best].span.len)) best = t;
        if (best) {
          Hit h = b.ResolveTypeNode(s, best, scope);
          if (h.isNs) r.k = Res::Ns, r.ns = h.ns;
          else if (h.Type()) r.k = Res::Type, r.ty = h.Type();
        } else {
          for (auto& i : u.imports)
            if (i.moduleSpan.pos < dot && i.span.end() >= dot) {
              Hit h = b.ResolveDotted(s, i.scope, sv(text).substr(i.moduleSpan.pos, dot - i.moduleSpan.pos));
              if (h.isNs) r.k = Res::Ns, r.ns = h.ns;
            }
          for (DeclId d = 0; d < u.decls.size(); d++)  // namespace A.B
            if (u.decls[d].kind == DeclKind::Namespace && u.decls[d].nameSpan.end() == end) r.k = Res::Ns, r.ns = b.NsOf(s, d);
          if (r.k == Res::None)
            for (ExprId i = 1; i < u.exprs.size(); i++) {
              ExprKind k = u.exprs[i].kind;
              if (u.exprs[i].span.end() == end && (k == ExprKind::Name || k == ExprKind::Member || k == ExprKind::Call || k == ExprKind::Index || k == ExprKind::This || k == ExprKind::Literal) &&
                  (!e || u.exprs[i].span.len > u.exprs[e].span.len))
                e = i;
            }
          if (e) r = b.Bind(e);
        }
      }
      if (r.k == Res::Ns) {
        typesIn({r.ns});
        subspaces(r.ns);
        return;
      }
      if (r.k == Res::Type && r.ty) return members(r.ty, true, false, false);
      if (r.k != Res::Value || !r.ty || !Known(r.ty)) {
        if (!r.ty || r.ty->k == TK::Unknown || r.ty->k == TK::Missing) return;
      }
      TyP t = r.ty;
      if (dot && text[dot - 1] == '?') t = b.Unwrap(t);
      if (t->k == TK::Pointer) t = t->elem;
      const ExprKind left = e ? u.exprs[e].kind : ExprKind::Name;
      if (left == ExprKind::Name && !r.syms.empty()) {  // "Color Color": the name can also be meant as the type
        TyP c = b.Unwrap(t);
        if (c->k == TK::Named && c->def->name == s->Str(u.exprs[e].name)) {
          Hit h = b.LookupName(s, scope, c->def->name, 0, 0);
          if (h.Type() && h.Type()->k == TK::Named && h.Type()->def == c->def) members(c, true, false, false);
        }
      }
      members(t, false, true, left != ExprKind::This && left != ExprKind::Base);
      if (left == ExprKind::Base) return;  // (no extension methods)
      // extension methods that take it
      auto offer = [&](const MemberRef& m) { return !b.Usable(m.s, b.EnclosingType(m.s), scope, nullptr) || !b.Takes(m, t) || add(m); };
      std::vector<sv> spaces;
      const auto levels = b.ExtLevels(scope);
      for (auto& l : levels) spaces.insert(spaces.end(), l.spaces.begin(), l.spaces.end());
      everyFile(spaces, isExtension, [&](Src* o) {
        for (DeclId d = 0; d < o->u->decls.size(); d++) {
          const Decl& x = o->u->decls[d];
          if (!isExtension(x)) continue;
          TypeSym* y = b.EnclosingType({o, d});
          if (y && std::find(spaces.begin(), spaces.end(), y->ns) != spaces.end()) offer({{o, d}, y->self});
        }
      });
      for (auto& l : levels) b.AllExtensions(l, offer);
      return;
    }

    // names in scope: locals, then the types around with their members, then types
    for (auto& [_, d] : s->locals) {
      const Decl& x = u.decls[d];
      if (x.kind != DeclKind::Label && (x.visible.has(q.pos) || x.visible.end() == q.pos)) add({b.Canon({s, d})});
    }
    for (DeclId d = scope; d != kNone; d = u.decls[d].parent) {
      for (DeclId c = s->First(d); c != kNone; c = s->Next(c))
        if (u.decls[c].kind == DeclKind::TypeParam) add({b.Canon({s, c})});
      if (Binder::IsTypeKind(u.decls[d].kind) && !Binder::IsBlock(u.decls[d])) members(b.TypeOfDecl({s, d})->self, true, true, false);
    }
    std::vector<sv> spaces;
    for (auto& l : b.ExtLevels(scope)) {
      spaces.insert(spaces.end(), l.spaces.begin(), l.spaces.end());
      for (TyP t : l.types) members(t, true, false, false);
    }
    typesIn(spaces);
  }

  void Implementations(const Query& q, bool up, std::vector<Target>& out) const override {
    Binder b(q.ws, q.cancel);
    Src* s = b.Open(q.file);
    const Ref* r = s ? RefAt(*s->u, q.pos) : nullptr;
    if (!r) return;
    Meaning m = At(b, *r, q.pos);
    Answer a{b, out};
    a.libraries = up;
    if (m.viaNew) m.syms.clear();
    for (TyP t : m.types) {
      if (t->k != TK::Named) continue;
      if (up) {
        b.LoadClosure(t->def);
        for (TyP c : t->def->closure) a.Add(c);
      } else {
        std::vector<TypeSym*> all;
        Derived(b, t->def, all, 5000);
        for (TypeSym* d : all) a.Add(d->self);
      }
    }
    for (auto& x : m.syms) {
      Sym y = b.Canon(x.s);
      if (y->kind == DeclKind::Param && y->parent != kNone)  // of a record: the property it makes
        if (const Decl& ctor = y.s->u->decls[y->parent]; ctor.kind == DeclKind::Constructor && ctor.flags & F_Implicit)
          for (DeclId c = y.s->First(ctor.parent); c != kNone; c = y.s->Next(c))
            if (const Decl& p = y.s->u->decls[c]; p.kind == DeclKind::Property && p.flags & F_Implicit && p.name == y->name) y = {y.s, c};
      if (up) {
        std::vector<MemberRef> all;
        Above(b, y, all);
        for (auto& o : all) a.Add(o);
        continue;
      }
      TypeSym* t = b.EnclosingType(y);
      if (!t || y->flags & F_Local) continue;
      const Key want = KeyOf(b, y);
      std::vector<TypeSym*> all;
      Derived(b, t, all, 5000);
      sv name = y.s->Str(y->name);
      for (TypeSym* d : all) {
        const size_t before = out.size();
        for (Sym p : d->parts)
          for (DeclId c = p.s->First(p.d); c != kNone; c = p.s->Next(c)) {
            if (p.s->Str(p.s->u->decls[c].name) != name || p.s->u->decls[c].kind != y->kind) continue;
            std::vector<MemberRef> above;
            Above(b, {p.s, c}, above);
            for (auto& o : above)
              if (KeyOf(b, o.s) == want) a.Add({{p.s, c}});
          }
        if (t->kind != DeclKind::Interface || d->kind == DeclKind::Interface || out.size() != before) continue;
        // a base class that knows nothing of the interface can have the member that does it
        TyP as = b.AsBase(d->self, t);
        for (TyP base : d->closure) {
          if (!as || base->def->kind == DeclKind::Interface || base->def->library) continue;
          if (b.AsBase(base, t)) break;
          bool any = false;
          for (Sym o : b.Declared(base->def, name))
            if (o->kind == y->kind && !(o->flags & (F_Private | F_Protected | F_Static)) && b.SameSig({o, base}, {y, as})) a.Add({o}), any = true;
          if (any) break;
        }
      }
    }
  }

 private:
  static bool Cancelled(const Query& q) { return q.cancel && q.cancel->load(std::memory_order_relaxed); }
  static bool Known(TyP t) { return Binder::Known(t); }
};

}  // namespace
}  // namespace lang::cs

namespace lang {
const Semantics* CSharpSemantics() {
  static const cs::CSharpSema s;
  return &s;
}
}  // namespace lang
