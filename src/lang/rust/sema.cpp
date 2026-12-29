// Rust: the questions of the editor (sema.h). Every one makes a Check (check.h), finds the identifier it is about and
// follows it.
#pragma optimize("s", on)
#include "check.h"

namespace lang::rust {
using sv = std::string_view;
namespace {

struct Answer {
  Items items;
  T type = nullptr;
  bool sure = true;
};

const Ref* RefAt(const Unit& u, uint32_t pos) {
  auto it = std::upper_bound(u.refs.begin(), u.refs.end(), pos, [](uint32_t p, const Ref& r) { return p < r.span.pos; });
  if (it == u.refs.begin()) return nullptr;
  --it;
  return pos <= it->span.end() ? &*it : nullptr;
}

void Add(Items& v, const Item& i) {
  if (i && i.k != Item::Use && i.k != Item::Made && std::find(v.begin(), v.end(), i) == v.end()) v.push_back(i);
}

class Asker {
 public:
  Asker(const Workspace& ws, FileId f, const std::atomic<bool>* cancel) : c(ws, f, cancel), ok(ws.FrontendOf(f) == RustFrontend() && c.Ready()) {}
  Check c;
  const bool ok;
  std::vector<TypeId> holder;  // of a Named type: the type it is an argument of

  // On the name of a lifetime
  Item Lifetime(sv name, uint32_t pos) {
    const Info& in = c.B();
    for (DeclId d = c.ScopeAt(in, pos); d != kNone; d = in.u->decls[d].parent) {
      const auto [b, e] = in.Kids(d);
      for (auto k = b; k != e; ++k)
        if (const Decl& x = in.u->decls[*k]; x.kind == DeclKind::TypeParam && x.flags & F_Lifetime && in.S(x.name) == name) return {Item::Decl, c.body(), *k};
    }
    return {};
  }

  void OfType(TypeId id, Answer& a) {
    const Info& in = c.B();
    const Unit& u = *in.u;
    const Type& t = u.types[id];
    const sv name = in.S(t.name);
    if (name.starts_with("'")) return Add(a.items, Lifetime(name, t.span.pos));
    const Item scope = ScopeOf(t.span.pos);
    if (t.kind == TypeKind::Named) {
      if (holder.empty()) {
        holder.assign(u.types.size(), 0);
        for (TypeId k = 1; k < u.types.size(); k++)
          if (u.types[k].kind == TypeKind::Name || u.types[k].kind == TypeKind::Qualified)
            for (uint32_t j = 0; j < u.types[k].args.count; j++) holder[u.lists[u.types[k].args.first + j]] = k;
      }
      Bound b;
      if (!holder[id] || !c.LowerBound(c.body(), holder[id], scope, b)) return;
      std::vector<Bound> all{b};
      c.Supers(all, nullptr);
      for (auto& x : all)
        if (const Item m = c.Child(x.trait, name, N_Type)) return Add(a.items, m);
      return;
    }
    Found f;
    Path p = c.PathOfType(u, id);
    p.prefix = Follows(t.nameSpan.end());
    if (c.Resolve(p, scope, N_Type, t.span.pos, f)) {
      for (auto& i : f.items) Add(a.items, i.k == Item::Made ? HeadItem(c.TypeOfItem(i, nullptr)) : i);
      a.type = f.type;
      if (f.type && a.items.empty()) Add(a.items, name == "Self" ? SelfItem(f.type, scope) : HeadItem(f.type));
    }
    const bool derive = InBases(id);
    if (a.items.empty() || derive) {
      Found m;
      if (c.Resolve(p, scope, N_Macro, t.span.pos, m))
        for (auto& i : m.items) Add(a.items, i);
    }
    if (a.items.empty()) {
      Found v;
      if (c.Resolve(p, scope, N_Value, t.span.pos, v))
        for (auto& i : v.items) Add(a.items, i);
    }
  }

  // A derive of a struct or enum
  bool InBases(TypeId id) {
    const Unit& u = *c.B().u;
    auto it = std::upper_bound(u.decls.begin(), u.decls.end(), u.types[id].span.pos, [](uint32_t p, const Decl& d) { return p < d.span.pos; });
    for (int n = 0; it != u.decls.begin() && n < 3; n++) {
      const Decl& d = *--it;
      if (d.kind != DeclKind::Struct && d.kind != DeclKind::Enum) continue;
      for (uint32_t k = 0; k < d.bases.count; k++)
        if (u.lists[d.bases.first + k] == id) return true;
      return false;
    }
    return false;
  }

  bool Follows(uint32_t pos) const { return sv(*c.B().text).substr(pos, 2) == "::"; }

  // Self that is no struct or enum: the impl
  Item SelfItem(T t, const Item& scope) {
    t = c.Shallow(t);
    if (t && (t->k == TK::Adt || t->k == TK::Param)) return t->def;
    for (DeclId d = scope.d; d != kNone; d = c.B().u->decls[d].parent)
      if (IsImpl(c.B().u->decls[d])) return {Item::Decl, scope.f, d};
    return {};
  }

  Item HeadItem(T t) {
    t = c.Shallow(t);
    for (int n = 0; t && (t->k == TK::Ref || t->k == TK::Ptr || t->k == TK::Slice || t->k == TK::Array) && n < 8; n++) t = c.Shallow(t->a);
    if (!t) return {};
    if (t->k == TK::Adt || t->k == TK::Param) return t->def;
    if ((t->k == TK::Dyn || t->k == TK::Opaque) && !t->bounds.empty()) return t->bounds[0].trait;
    if (t->k == TK::Proj) return c.Child(t->def, t->s, N_Type);
    if (t->k == TK::FnDef) return t->def;
    return {};
  }

  Item ScopeOf(uint32_t pos) {
    const Item s = c.ScopeItem(pos);
    c.env_ = s;
    return s;
  }

  void OfExpr(ExprId id, Answer& a, bool types) {
    const Info& in = c.B();
    const Unit& u = *in.u;
    const Expr& x = u.exprs[id];
    const Item scope = ScopeOf(x.nameSpan.pos);
    const ExprId up = in.parent[id];
    if (x.kind == ExprKind::Label) {
      Add(a.items, c.LocalAt(in.S(x.name), x.nameSpan.pos));
      return;
    }
    if (x.kind == ExprKind::Name && x.op == kBind) {
      for (DeclId d = (DeclId)(std::upper_bound(u.decls.begin(), u.decls.end(), x.span.pos, [](uint32_t p, const Decl& y) { return p < y.span.pos; }) - u.decls.begin()), n = 0; d-- && n < 200; n++)
        if (u.decls[d].kind == DeclKind::Local && u.decls[d].name == x.name) return Add(a.items, {Item::Decl, c.body(), d});
      return;
    }
    if (x.kind == ExprKind::NamedArg) {
      const Item f = c.FieldNamed(id);
      Add(a.items, f);
      const Expr& v = u.exprs[x.a];
      if (v.kind == ExprKind::Name && v.nameSpan.pos == x.nameSpan.pos) {
        Found r;
        if (c.PathValue(x.a, r, nullptr))
          for (auto& i : r.items) Add(a.items, i);
      }
      if (types && x.a) a.type = c.Closed(x.a);
      return;
    }
    if (x.kind == ExprKind::Member && x.op == Op::None) {
      if (up && u.exprs[up].kind == ExprKind::Call && u.exprs[up].op != kMacro && u.exprs[up].a == id) {
        Callee m;
        if (c.MethodOf(up, m)) {
          if (const DeclId tr = c.D(m.fn).parent; tr != kNone && c.Is({Item::Decl, m.fn.f, tr}, DeclKind::Interface)) {
            std::vector<DeclId> ps;
            if (c.TypeChildren({Item::Decl, m.fn.f, tr}, ps)) c.Closed(up);  // (the arguments say which impl)
          }
          if (m.others.empty()) Add(a.items, c.InImpl(m.fn, c.Deep(m.self), &m.sub));
          for (auto& i : m.others) Add(a.items, i);
          a.sure = m.sure;
          if (types) a.type = c.Closed(up);
          if (!a.items.empty()) return;
        }
      }
      T t = c.TypeOf(x.a);
      c.TypeOf(id);
      t = c.Shallow(c.TypeOf(x.a));
      const string name = in.S(x.name);
      Add(a.items, c.FieldOf(t, name.substr(0, name.find('.')), nullptr));
      if (types) a.type = c.Closed(id);
      return;
    }
    if (x.kind == ExprKind::Member && x.op == kBind) {
      const Expr& v = u.exprs[x.a];
      if (v.kind == ExprKind::Cast) Add(a.items, c.Part(c.Shape(v.type, nullptr), in.S(x.name)));
      if (types) a.type = c.Closed(id);
      return;
    }
    Path p = c.PathOfExpr(u, id);
    p.prefix = Follows(x.nameSpan.end());
    const bool prefix = up && u.exprs[up].kind == ExprKind::Member && u.exprs[up].op == kPath && u.exprs[up].a == id;
    const bool macro = up && u.exprs[up].kind == ExprKind::Call && u.exprs[up].op == kMacro && u.exprs[up].a == id;
    Found f;
    if (macro || prefix) {
      if (c.Resolve(p, scope, macro ? N_Macro : N_Type, x.nameSpan.pos, f))
        for (auto& i : f.items) Add(a.items, i.k == Item::Made ? HeadItem(c.TypeOfItem(i, nullptr)) : i);
      a.type = f.type;
      if (f.type && a.items.empty()) Add(a.items, in.S(x.name) == "Self" ? SelfItem(f.type, scope) : HeadItem(f.type));
      return;
    }
    if (c.PathValue(id, f, nullptr)) {
      if (f.items.size() == 1 && f.self) {
        const Item m = f.items[0];
        const DeclId parent = m.k == Item::Decl && m.d != kNone ? c.D(m).parent : kNone;
        if (parent != kNone && c.Is({Item::Decl, m.f, parent}, DeclKind::Interface)) {
          // T::f of a trait: the impl, when what it is for is known
          const T t = c.Closed(up && u.exprs[up].kind == ExprKind::Call && u.exprs[up].a == id ? up : id);
          (void)t;
          const T fn = c.Shallow(c.TypeOf(id));
          if (fn && fn->k == TK::FnDef) {
            Subst s = fn->sub;
            Add(a.items, c.InImpl(m, c.Deep(s.Get({Item::Decl, m.f, parent})), &s));
          }
        }
      }
      if (a.items.empty())
        for (auto& i : f.items) Add(a.items, i);
      if (types) a.type = c.Closed(id);
      return;
    }
    if (p.segs.size() > 1) {
      for (uint8_t ns : {N_Type, N_Macro}) {
        Found g;
        if (c.Resolve(p, scope, ns, x.nameSpan.pos, g))
          for (auto& i : g.items) Add(a.items, i);
        if (!a.items.empty()) return;
      }
    } else if (p.loose) {
      Items v;
      c.Visible(scope, in.S(x.name), N_Type, x.nameSpan.pos, v);
      for (auto& i : v)
        if (i.k == Item::Decl && i.d != kNone && c.D(i).kind == DeclKind::TypeParam) Add(a.items, i);
    }
  }

  Answer Look(const Ref& r, bool types) {
    Answer a;
    const Info& in = c.B();
    const Unit& u = *in.u;
    switch (r.kind) {
      case RefKind::Decl: {
        const Decl& d = u.decls[r.id];
        ScopeOf(r.span.pos);
        const Item i{Item::Decl, c.body(), r.id};
        Add(a.items, IsMod(d) ? c.ModuleFile(i) : i);
        if (types && (d.kind == DeclKind::Local || d.kind == DeclKind::Param)) {
          a.type = c.TypeOfLocal(r.id);
          c.Work();
          if (!c.Shallow(a.type) || c.Vague(a.type)) {
            c.Settle(r.span.pos);
            if (!a.type) a.type = c.TypeOfLocal(r.id);
          }
          a.type = c.Deep(a.type);
        } else if (types && d.type && (d.kind == DeclKind::Field || d.kind == DeclKind::Variable)) {
          a.type = c.Lower(c.body(), d.type, {Item::Decl, c.body(), d.kind == DeclKind::Field && d.parent != kNone ? d.parent : r.id});
        }
        break;
      }
      case RefKind::Import: {
        const Import& m = u.imports[r.id];
        const Item scope{Item::Decl, c.body(), m.scope};
        for (uint8_t ns : {N_Type, N_Value, N_Macro}) {
          Items v;
          c.UseTarget(c.body(), r.id, ns, v);
          for (auto& i : v) Add(a.items, i);
        }
        break;
      }
      case RefKind::Type: OfType(r.id, a); break;
      case RefKind::Expr: OfExpr(r.id, a, types); break;
    }
    return a;
  }

  // ---- answers
  Target At(const Item& i, bool members = false) {
    Target t;
    if (i.k == Item::Prim) {
      t.label = t.ident = kPrims[i.d], t.kind = DeclKind::Struct;
      return t;
    }
    t.file = i.f;
    if (i.d == kNone) {
      t.kind = DeclKind::Namespace;
    } else {
      const Info& in = *c.File(i.f);
      const Decl& d = in.u->decls[i.d];
      t.name = d.nameSpan, t.whole = d.span, t.kind = d.kind, t.flags = d.flags;
      if (IsImpl(d) && d.type) t.name = in.u->types[d.type].nameSpan.len ? in.u->types[d.type].nameSpan : Span{in.u->types[d.type].span.pos, 0};
    }
    t.label = members ? string() : c.Label(i);
    if (members) t.ident = string(c.NameOf(i));
    return t;
  }
  void Out(const Items& v, std::vector<Target>& out) {
    for (auto& i : v)
      if (i.k == Item::Decl) out.push_back(At(i));
  }

  // What an item is one of: a member of an impl of a trait stands for the trait's.
  Item Canon(const Item& i) {
    if (i.k != Item::Decl || i.d == kNone) return i;
    const Info& in = *c.File(i.f);
    const Decl& d = in.u->decls[i.d];
    if (!(d.flags & F_TraitImpl) || IsImpl(d) || d.parent == kNone) return i;
    const Decl& p = in.u->decls[d.parent];
    Bound b;
    if (!IsImpl(p) || !p.bases.count || !c.LowerBound(i.f, in.u->lists[p.bases.first], {Item::Decl, i.f, d.parent}, b)) return i;
    const Item m = c.Child(b.trait, in.S(d.name), d.kind == DeclKind::TypeAlias ? N_Type : N_Value);
    return m ? m : i;
  }
};

struct Place {
  FileId f;
  uint32_t pos;
  bool module;
  bool operator==(const Place&) const = default;
};
Place PlaceOf(Check& c, const Item& i) {
  if (i.d == kNone) return {i.f, 0, true};
  const Decl& d = c.D(i);
  return {i.f, d.nameSpan.len ? d.nameSpan.pos : d.span.pos, false};
}

class RustSema final : public Semantics {
 public:
  void Definition(const Query& q, std::vector<Target>& out) const override {
    Asker a(*q.ws, q.file, q.cancel);
    const Ref* r = a.ok ? RefAt(*a.c.B().u, q.pos) : nullptr;
    if (r) a.Out(a.Look(*r, false).items, out);
  }

  void TypeDefinition(const Query& q, std::vector<Target>& out) const override {
    Asker a(*q.ws, q.file, q.cancel);
    const Ref* r = a.ok ? RefAt(*a.c.B().u, q.pos) : nullptr;
    if (!r) return;
    const Answer x = a.Look(*r, true);
    T type = a.c.Shallow(x.type);
    if (type && (type->k == TK::FnDef || type->k == TK::Closure || type->k == TK::Fn)) {  // of a function: of its result
      std::vector<T> ps;
      T ret = nullptr;
      type = a.c.FnParts(type, ps, ret) ? ret : nullptr;
    }
    Item i = a.HeadItem(type);
    if (!i && x.items.size() == 1 && x.items[0].k == Item::Decl && x.items[0].d != kNone) {
      const DeclKind k = a.c.D(x.items[0]).kind;
      if (k == DeclKind::Struct || k == DeclKind::Enum || k == DeclKind::Interface || k == DeclKind::TypeParam) i = x.items[0];
      if (k == DeclKind::EnumMember) i = {Item::Decl, x.items[0].f, a.c.D(x.items[0]).parent};
      if (k == DeclKind::TypeAlias) i = a.HeadItem(a.c.TypeOfItem(x.items[0], nullptr));
    }
    if (i.k == Item::Decl) out.push_back(a.At(i));
  }

  bool Hover(const Query& q, HoverInfo& out) const override {
    Asker a(*q.ws, q.file, q.cancel);
    const Ref* r = a.ok ? RefAt(*a.c.B().u, q.pos) : nullptr;
    if (!r) return false;
    const Answer x = a.Look(*r, true);
    out.token = r->span;
    size_t n = 0;
    for (auto& i : x.items) {
      const string s = a.c.HoverText(i, x.items.size() == 1 || i.f == q.file ? x.type : nullptr);
      if (s.empty()) continue;
      if (!out.text.empty()) out.text += "\n";
      out.text += s;
      if (out.doc.empty()) out.doc = a.c.DocOf(i);
      if (++n == 10) break;
    }
    if (out.text.empty() && x.type) out.text = a.c.Print(x.type);  // (a field of a tuple)
    if (out.text == "_") out.text.clear();
    return !out.text.empty() && !a.c.Stop();
  }

  void References(const Query& q, const std::function<bool(const Occurrence&)>& found) const override {
    std::vector<Place> places;
    std::vector<string> names;
    bool local = true;
    {
      Asker a(*q.ws, q.file, q.cancel);
      const Ref* r = a.ok ? RefAt(*a.c.B().u, q.pos) : nullptr;
      if (!r) return;
      const Answer x = a.Look(*r, false);
      if (!x.sure) return;
      for (auto& i : x.items) {
        if (i.k != Item::Decl) continue;
        const Item c = i;
        places.push_back(PlaceOf(a.c, c));
        const string n(Plain(a.c.NameOf(c)));
        if (!n.empty() && std::find(names.begin(), names.end(), n) == names.end()) names.push_back(n);
        local &= c.f == q.file && c.d != kNone && a.c.D(c).flags & F_Local && !IsBlock(a.c.D(c));
      }
      if (places.empty()) return;
    }
    std::vector<FileId> done;
    bool more = true;
    auto file = [&](FileId f) {
      if (!more || (q.cancel && *q.cancel) || std::find(done.begin(), done.end(), f) != done.end()) return;
      done.push_back(f);
      Asker a(*q.ws, f, q.cancel);
      if (!a.ok) return;
      const Unit& u = *a.c.B().u;
      std::vector<sv> here(names.begin(), names.end());
      auto wanted = [&](sv s) { return std::find(here.begin(), here.end(), Plain(s)) != here.end(); };
      auto matches = [&](const Items& v) {
        for (auto& i : v)
          if (i.k == Item::Decl && (std::find(places.begin(), places.end(), PlaceOf(a.c, i)) != places.end() ||
                                    std::find(places.begin(), places.end(), PlaceOf(a.c, a.Canon(i))) != places.end())) return true;  // (what implements the member of a trait counts for that one)
        return false;
      };
      for (uint32_t k = 0; k < u.imports.size(); k++) {  // use a as b
        const Import& m = u.imports[k];
        if (!m.name || m.alias == m.name || !m.aliasSpan.len || !wanted(u.Str(m.name))) continue;
        Items v;
        for (uint8_t ns : {N_Type, N_Value, N_Macro}) a.c.UseTarget(f, k, ns, v);
        if (!matches(v)) continue;
        const sv n = Plain(u.Str(m.alias));
        here.push_back(n);
        if (m.kind == ImportKind::Reexport && std::find(names.begin(), names.end(), n) == names.end()) later_.push_back(string(n));
      }
      const sv text = *a.c.B().text;
      for (auto& r : u.refs) {
        if (q.cancel && *q.cancel) return;
        if (!wanted(text.substr(r.span.pos, r.span.len))) continue;
        a.c.MoreSteps();
        if (!matches(a.Look(r, false).items)) continue;
        Occurrence o;
        o.file = f, o.span = r.span, o.isDecl = r.kind == RefKind::Decl;
        if (r.kind == RefKind::Expr) {
          const ExprId p = a.c.B().parent[r.id];
          o.write = p && u.exprs[p].kind == ExprKind::Assign && u.exprs[p].a == r.id;
        }
        if (!found(o)) return void(more = false);
      }
    };
    std::vector<string>& later = later_;
    later.clear();
    file(q.file);
    if (local) return;
    for (auto& p : places) file(p.f);
    for (size_t k = 0; k < names.size() && k < 8 && more; k++) {
      std::vector<FileId> v;
      q.ws->FilesMentioning(names[k], RustFrontend(), v);
      q.ws->FilesMentioning("r#" + names[k], RustFrontend(), v);
      for (FileId f : v) file(f);
      for (auto& n : later)
        if (std::find(names.begin(), names.end(), n) == names.end()) names.push_back(n);
      later.clear();
    }
  }

  void Implementations(const Query& q, bool up, std::vector<Target>& out) const override {
    Asker a(*q.ws, q.file, q.cancel);
    Check& c = a.c;
    const Ref* r = a.ok ? RefAt(*c.B().u, q.pos) : nullptr;
    if (!r) return;
    const Answer x = a.Look(*r, false);
    if (x.items.empty() || x.items[0].k != Item::Decl || x.items[0].d == kNone) return;
    const Item i = x.items[0];
    const Decl d = c.D(i);
    Items v;
    auto each = [&](uint32_t hash, uint32_t head, const Item& def, const std::function<void(const Item&)>& f) {
      // (all of them: also those of the crates the item is from)
      std::vector<FileId> files;
      q.ws->FilesMentioning(c.NameOf(def), RustFrontend(), files);
      if (std::find(files.begin(), files.end(), def.f) == files.end()) files.push_back(def.f);
      if (auto k = c.project->Get(c.CrateOf(def.f)); k && !PathUnder(k->root, q.ws->Root()))
        if (auto ix = c.store->IndexOf(*k, q.cancel))
          for (auto& m : ix->impls)
            if (hash ? m.trait == hash : m.head == head) {
              const FileId g = q.ws->FileAt(ix->files[m.file].path);
              if (std::find(files.begin(), files.end(), g) == files.end()) files.push_back(g);
            }
      for (FileId g : files) {
        c.MoreSteps();
        const Info* in = c.File(g);
        if (!in || c.Stop() || out.size() > 5000) continue;
        for (auto& m : in->impls)
          if (hash ? m.trait == hash : m.head == head) f({Item::Decl, g, m.d});
      }
    };
    if (d.kind == DeclKind::Interface || (d.parent != kNone && c.Is({Item::Decl, i.f, d.parent}, DeclKind::Interface))) {
      const Item trait = d.kind == DeclKind::Interface ? i : Item{Item::Decl, i.f, d.parent};
      if (up) {
        std::vector<Bound> all{{trait, {}, {}}};
        c.Supers(all, nullptr);
        for (size_t k = 1; k < all.size() && d.kind == DeclKind::Interface; k++) Add(v, all[k].trait);
      } else {
        each(Hash(Plain(c.NameOf(trait))), 0, trait, [&](const Item& m) {
          Bound b;
          const Info& in = *c.File(m.f);
          if (!c.LowerBound(m.f, in.u->lists[in.u->decls[m.d].bases.first], m, b) || b.trait != trait) return;
          if (d.kind == DeclKind::Interface) Add(v, m);
          else Add(v, c.Child(m, c.NameOf(i), N_All));
        });
      }
    } else if (d.kind == DeclKind::Struct || d.kind == DeclKind::Enum) {
      if (up) {
        for (uint32_t k = 0; k < d.bases.count; k++) {
          Bound b;
          if (c.LowerBound(i.f, c.File(i.f)->u->lists[d.bases.first + k], i, b)) Add(v, b.trait);
        }
      }
      each(0, Hash(Plain(c.NameOf(i))), i, [&](const Item& m) {
        const Info& in = *c.File(m.f);
        const Decl& p = in.u->decls[m.d];
        const T t = c.Shallow(c.Lower(m.f, p.type, m));
        if (!t || t->k != TK::Adt || t->def != i) return;
        if (!up) return Add(v, m);
        Bound b;
        if (p.flags & F_TraitImpl && c.LowerBound(m.f, in.u->lists[p.bases.first], m, b)) Add(v, b.trait);
      });
    } else if (d.flags & F_TraitImpl) {
      const Item m = a.Canon(i);
      if (up && m != i) Add(v, m);
    }
    a.Out(v, out);
  }

  void Members(const Query& q, std::vector<Target>& out, size_t limit) const override {
    Asker a(*q.ws, q.file, q.cancel);
    if (!a.ok) return;
    Check& c = a.c;
    const Info& in = c.B();
    const Unit& u = *in.u;
    const string& text = *in.text;
    uint32_t p = std::min<uint32_t>(q.pos, (uint32_t)text.size());
    auto word = [&](char ch) { return isalnum((unsigned char)ch) || ch == '_' || (unsigned char)ch >= 0x80; };
    uint32_t k = p;
    while (k && word(text[k - 1])) k--;  // (a name that is begun)
    if (k && (text[k - 1] == '.' || (text[k - 1] == ':' && k > 1 && text[k - 2] == ':')) && !(k > 1 && text[k - 1] == '.' && text[k - 2] == '.')) p = k;
    const bool dot = p && text[p - 1] == '.' && !(p > 1 && text[p - 2] == '.'), path = p > 1 && text[p - 1] == ':' && text[p - 2] == ':';
    std::unordered_set<string> have;
    const Item scope = a.ScopeOf(p ? p - 1 : 0), module = c.ModuleOf(scope.f, scope.d);
    const uint32_t crate = c.CrateOf(q.file);
    auto put = [&](sv name, const Item& i, bool shadow = true) {
      if (out.size() >= limit || i.k != Item::Decl || name.empty() || name == "_" || (shadow && !have.insert(string(name)).second)) return;
      Target t = a.At(i, true);
      t.ident = name, t.label = c.Label(i);
      out.push_back(std::move(t));
    };
    auto seen = [&](const Item& m) {
      const Decl& d = c.D(m);
      if (d.flags & F_Off) return false;
      if (d.flags & F_Private) {
        const Item home = c.ModuleOf(m.f, d.parent);
        Item x = module;
        for (int n = 0; x && n < 30; n++, x = c.ParentModule(x))
          if (x == home) return true;
        return false;
      }
      return !(d.flags & F_Internal) || c.CrateOf(m.f) == crate;
    };
    auto ofType = [&](T t, bool methods) {  // methods: only those
      std::vector<T> steps;
      if (methods) c.Steps(t, steps);
      else if (c.Shallow(t)) steps.push_back(c.Shallow(t));
      Items traits;
      c.InScope(scope, {}, traits);
      for (T s : steps) {
        if (c.Stop()) break;
        if (s->k == TK::Tuple && methods) continue;
        if (methods && s->k == TK::Adt && c.Is(s->def, DeclKind::Struct)) {
          const Info& o = *c.File(s->def.f);
          const auto [b, e] = o.Kids(s->def.d);
          for (auto f = b; f != e; ++f)
            if (o.u->decls[*f].kind == DeclKind::Field && seen({Item::Decl, s->def.f, *f})) put(o.S(o.u->decls[*f].name), {Item::Decl, s->def.f, *f});
        }
        auto from = [&](const Item& of, bool all) {
          const Info& o = *c.File(of.f);
          const auto [b, e] = o.Kids(of.d);
          for (auto f = b; f != e; ++f) {
            const Decl& d = o.u->decls[*f];
            if (d.kind != DeclKind::Method && !(!methods && (d.kind == DeclKind::Field || d.kind == DeclKind::TypeAlias))) continue;
            if (methods && d.flags & F_Static) continue;
            if (all || seen({Item::Decl, of.f, *f})) put(o.S(d.name), {Item::Decl, of.f, *f});
          }
        };
        std::vector<Bound> bs;
        c.BoundsOf(s, bs);
        for (auto& b : bs) from(b.trait, true);
        if (s->k != TK::Param && s->k != TK::Opaque && s->k != TK::Proj && s->k != TK::Ref && s->k != TK::Var && s->k != TK::Tuple)
          c.ImplsFor(0, c.HeadOf(s), {}, s, [&](const Item& i) {
            Subst sub;
            Tri sure = Tri::Yes;
            if (c.Trial([&] { return c.FitImpl(i, s, nullptr, sub, sure, 1); })) from(i, false);
            return !c.Stop();
          });
        for (auto& tr : traits) {
          Bound b;
          b.trait = tr;
          std::vector<DeclId> ps;
          for (size_t n = c.TypeChildren(tr, ps); n--;) b.args.push_back(c.Fresh());
          Tri is = Tri::No;
          c.Trial([&] {
            is = c.Implements(s, b);
            return false;
          });
          T of = s;
          while (of && of->k == TK::Ref) of = c.Shallow(of->a);
          if (is == Tri::Maybe && of && of->k == TK::Prim && (c.NameOf(tr) == "IntoIterator" || c.NameOf(tr) == "Extend")) continue;
          if (is != Tri::No) from(tr, true);
        }
      }
    };
    if (dot) {
      uint32_t end = p - 1;
      while (end && isspace((unsigned char)text[end - 1])) end--;
      ExprId best = 0;
      for (ExprId e = 1; e < u.exprs.size(); e++) {
        const Expr& x = u.exprs[e];
        if (x.span.end() != end || !x.span.len || x.op == kBind) continue;
        const bool post = x.kind == ExprKind::Name || x.kind == ExprKind::Member || x.kind == ExprKind::Call || x.kind == ExprKind::Index || x.kind == ExprKind::Literal ||
                          x.kind == ExprKind::Array || x.kind == ExprKind::Await || x.kind == ExprKind::New || x.kind == ExprKind::Tuple || x.kind == ExprKind::Switch || x.kind == ExprKind::Cond ||
                          (x.kind == ExprKind::Unary && (x.op == kTry || x.op == Op::None));
        if (post && (!best || x.span.pos < u.exprs[best].span.pos)) best = e;
      }
      if (!best) return;
      const T t = c.Closed(best);
      if (t && t->k != TK::Var) ofType(t, true);
      return;
    }
    if (path) {
      uint32_t end = p - 2;
      if (end && text[end - 1] == '>') {  // Vec::<u8>::, <T as Tr>::
        for (TypeId t = 1; t < u.types.size(); t++)
          if (u.types[t].kind == TypeKind::Index && u.types[t].span.end() == end) {
            Bound b;
            if (c.LowerBound(q.file, u.types[t].b, scope, b)) ofTrait(a, b.trait, put);
            return;
          }
      }
      const Ref* r = nullptr;
      for (auto& x : u.refs)
        if (x.span.end() == end) r = &x;
      if (!r) return;
      Answer x;
      if (r->kind == RefKind::Type) {
        a.OfType(r->id, x);
      } else if (r->kind == RefKind::Expr) {
        Found f;
        const Item s2 = a.ScopeOf(r->span.pos);
        if (c.Resolve(c.PathOfExpr(u, r->id), s2, N_Type, r->span.pos, f)) x.items = f.items, x.type = f.type;
      }
      if (x.items.empty() && !x.type) return;
      const Item i = x.items.empty() ? Item() : x.items[0];
      if (i && c.IsModule(i)) {
        c.Everything(i, module, [&](sv name, const Item& m) {
          if (m.k != Item::Use) return put(name, m);
          for (uint8_t ns : {N_Type, N_Value, N_Macro}) {
            Items v;
            c.UseTarget(m.f, m.d, ns, v);
            if (!v.empty()) return put(name, v[0]);
          }
        });
        return;
      }
      if (c.Is(i, DeclKind::Interface)) return ofTrait(a, i, put);
      T t = x.type ? x.type : c.TypeOfItem(i, nullptr);
      t = c.Shallow(t);
      if (t && t->k == TK::Adt && c.Is(t->def, DeclKind::Enum)) {
        const Info& o = *c.File(t->def.f);
        const auto [b, e] = o.Kids(t->def.d);
        for (auto f = b; f != e; ++f)
          if (o.u->decls[*f].kind == DeclKind::EnumMember) put(o.S(o.u->decls[*f].name), {Item::Decl, t->def.f, *f});
      }
      ofType(t, false);
      return;
    }
    // names that can be used here
    {  // Type { | }: its fields come first
      ExprId lit = 0;
      for (ExprId e = 1; e < u.exprs.size(); e++) {
        const Expr& x = u.exprs[e];
        if ((x.kind == ExprKind::New || (x.kind == ExprKind::Cast && x.op == kBind)) && x.type && x.span.pos < p && p < x.span.end() && u.types[x.type].span.end() < p && (!lit || x.span.len <= u.exprs[lit].span.len)) lit = e;
      }
      uint32_t z = p;
      while (z && word(text[z - 1])) z--;
      while (z && isspace((unsigned char)text[z - 1])) z--;
      if (lit && z && (text[z - 1] == '{' || text[z - 1] == ',')) {
        // (nothing else with braces, parentheses or a value of its own between)
        int depth = 0;
        for (uint32_t i = u.types[u.exprs[lit].type].span.end(); i < z; i++) depth += strchr("({[", text[i]) ? 1 : strchr(")}]", text[i]) ? -1 : 0;
        const Item shape = depth == 1 ? c.Shape(u.exprs[lit].type, nullptr) : Item();
        if (shape) {
          const Info& o = *c.File(shape.f);
          const auto [b, e] = o.Kids(shape.d);
          for (auto f = b; f != e; ++f)
            if (o.u->decls[*f].kind == DeclKind::Field && o.u->decls[*f].nameSpan.len && seen({Item::Decl, shape.f, *f})) put(o.S(o.u->decls[*f].name), {Item::Decl, shape.f, *f});
        }
      }
    }
    DeclId fn = kNone;
    for (DeclId d = scope.d; d != kNone && fn == kNone; d = u.decls[d].parent)
      if (IsFn(u.decls[d].kind) && u.decls[d].name) fn = d;
    std::vector<DeclId> locals;
    for (auto& [h, d] : in.locals)
      if (u.decls[d].kind != DeclKind::Label && u.decls[d].visible.has(q.pos) && (fn == kNone || u.decls[d].span.pos >= u.decls[fn].span.pos)) locals.push_back(d);
    std::sort(locals.begin(), locals.end(), std::greater<>());
    for (DeclId d : locals) put(in.S(u.decls[d].name), {Item::Decl, q.file, d});
    for (DeclId d = scope.d; d != module.d; d = u.decls[d].parent) {
      const auto [b, e] = in.Kids(d);
      for (auto f = b; f != e; ++f) {
        const Decl& x = u.decls[*f];
        if ((x.kind == DeclKind::TypeParam && !(x.flags & F_Lifetime)) || (IsBlock(u.decls[d]) && x.name && x.kind != DeclKind::Local)) put(in.S(x.name), {Item::Decl, q.file, *f});
      }
    }
    auto all = [&](sv name, const Item& m) {
      if (m.k != Item::Use) return put(name, m);
      if (have.count(string(name))) return;
      for (uint8_t ns : {N_Type, N_Value, N_Macro}) {
        Items v;
        c.UseTarget(m.f, m.d, ns, v);
        if (!v.empty()) return put(name, v[0]);
      }
    };
    for (DeclId d = scope.d; d != kNone && d != module.d; d = u.decls[d].parent)
      if (IsBlock(u.decls[d])) c.Everything({Item::Decl, q.file, d}, {Item::Decl, q.file, d}, all);
    c.Everything(module, module, all);
    auto macros = [&](FileId f, auto&& self, int n) -> void {  // #[macro_use] mod macros;
      const Info* o = c.File(f);
      if (!o || n > 2) return;
      for (DeclId d = 0; d < o->u->decls.size(); d++) {
        const Decl& x = o->u->decls[d];
        if (x.flags & F_Off) continue;
        if (x.kind == DeclKind::Macro && x.name && !(x.flags & F_ByPath)) put(o->S(x.name), {Item::Decl, f, d});
        if (x.kind == DeclKind::Namespace && x.flags & F_MacroUse && x.flags & F_NoBody)
          if (const Item m = c.ModuleFile({Item::Decl, f, d}); m.d == kNone) self(m.f, self, n + 1);
      }
    };
    if (const Item root = c.RootOf(crate)) macros(root.f, macros, 0);
    std::vector<std::pair<string, uint32_t>> ex;
    c.project->Externs(crate, ex);
    for (auto& [n, id] : ex) put(n, c.RootOf(id));
    if (const Item pre = c.Known("std::prelude::rust_2021")) c.Everything(pre, module, all);
  }

  void DropCaches() const override { Store::Drop(), Project::Drop(); }

 private:
  static void ofTrait(Asker& a, const Item& trait, const std::function<void(sv, const Item&, bool)>& put) {
    std::vector<Bound> all{{trait, {}, {}}};
    a.c.Supers(all, nullptr);
    for (auto& b : all) {
      const Info& o = *a.c.File(b.trait.f);
      const auto [x, e] = o.Kids(b.trait.d);
      for (auto f = x; f != e; ++f)
        if (o.u->decls[*f].kind != DeclKind::TypeParam) put(o.S(o.u->decls[*f].name), {Item::Decl, b.trait.f, *f}, true);
    }
  }
  static thread_local std::vector<string> later_;
};
thread_local std::vector<string> RustSema::later_;

}  // namespace
}  // namespace lang::rust

namespace lang {
const Semantics* RustSemantics() {
  static const rust::RustSema s;
  return &s;
}
}  // namespace lang
