// What a type or namespace name means at a place, and which extension methods are in scope (see binder.h).
#include "binder.h"

namespace lang::cs {

// Every declaration of the workspace with this name that can be found from outside its type.
const Binder::NameSet& Binder::Names(sv name) {
  if (auto it = names_.find(name); it != names_.end()) return it->second;
  NameSet& n = names_[Keep(string(name))];
  std::vector<DeclRef> all;
  ws_->DeclsNamed(name, CSharpFrontend(), all, 20000);
  FileId last = kNone;
  Src* s = nullptr;
  for (const DeclRef& r : all) {
    if (r.file != last) last = r.file, s = StubOf(r.file);
    if (!s || r.decl >= s->u->decls.size()) continue;
    const Decl& d = s->u->decls[r.decl];
    if (d.kind == DeclKind::Namespace) n.spaces.push_back({s, r.decl});
    else if (IsTypeKind(d.kind)) n.types.push_back({s, r.decl});
    else if (d.flags & F_Extension) n.ext.push_back({s, r.decl});
    if (Cancelled()) break;
  }
  return n;
}

static void LoadLibrary(View* v) {
  if (v->wantLib) v->wantLib = false, v->lib = LibraryFor(AssembliesOf(v->project.get()));
}

// The top-level types ns.name. Those of the own project come before those of the projects it refers to, these before
// the assemblies'; what only some other project of the workspace has is taken when nothing else is there.
const std::vector<TypeSym*>& Binder::FindTypes(View* v, sv ns, sv name, int arity) {
  static const std::vector<TypeSym*> none;
  if (!v) return none;
  string key = string(ns) + "." + string(name) + "`" + std::to_string(arity);
  if (auto it = v->types.find(key); it != v->types.end()) return it->second;
  std::vector<TypeSym*> tiers[3];
  if (!v->libraryOnly) {
    bool hidden[3] = {};
    for (Sym s : Names(name).types) {
      const Decl& d = *s;
      if (d.parent != kNone && s.s->u->decls[d.parent].kind != DeclKind::Namespace) continue;
      if (NsOf(s.s, d.parent) != ns) continue;
      int tier = Tier(v, s.s->file);
      TypeSym* t = TypeOfDecl(s);
      if (arity >= 0 && t->arity != arity) continue;
      auto& to = tiers[tier];
      if (std::find(to.begin(), to.end(), t) != to.end()) continue;
      // of another project: public ones before internal ones
      if (tier && (t->flags & F_Internal)) {
        if (to.empty() || hidden[tier]) to.push_back(t), hidden[tier] = true;
        continue;
      }
      if (hidden[tier]) to.clear(), hidden[tier] = false;
      to.push_back(t);
    }
  }
  std::vector<TypeSym*> found = !tiers[0].empty() ? tiers[0] : tiers[1];
  if (found.empty()) {
    LoadLibrary(v);
    if (v->lib) {
      std::vector<Library::Id> ids;
      v->lib->Find(name, ids);
      for (auto& id : ids) {
        const auto n = v->lib->Name(id);
        if (n.ns != ns || (arity >= 0 && n.arity != arity)) continue;
        if (Src* s = LibSrc(v->lib, id)) found.push_back(TypeOfDecl({s, 0}));
        if (arity >= 0) break;
      }
    }
  }
  if (found.empty()) found = tiers[2];
  return v->types[key] = std::move(found);
}

bool Binder::HasNamespace(View* v, sv ns) {
  if (ns.empty()) return true;
  string key(ns);
  if (auto it = v->spaces.find(key); it != v->spaces.end()) return it->second;
  bool has = false;
  LoadLibrary(v);
  if (v->lib && v->lib->HasNamespace(ns)) has = true;
  if (!has && !v->libraryOnly) {
    size_t dot = ns.rfind('.');
    int looked = 0;
    for (Sym s : Names(dot == ns.npos ? ns : ns.substr(dot + 1)).spaces) {
      if (NsOf(s.s, s.d) != ns) continue;
      if (Tier(v, s.s->file) < 2 || ++looked > 2000) {
        has = true;
        break;
      }
    }
  }
  return v->spaces[key] = has;
}

DeclId Binder::ScopeAt(uint32_t pos) {
  const auto& decls = cur_->u->decls;
  auto it = std::upper_bound(decls.begin(), decls.end(), pos, [](uint32_t p, const Decl& d) { return p < d.span.pos; });
  if (it == decls.begin()) return kNone;
  DeclId d = (DeclId)(it - decls.begin()) - 1;
  while (d != kNone && !(decls[d].span.has(pos) || decls[d].span.end() == pos && decls[d].body.end() != pos)) d = decls[d].parent;
  return d;
}

// ---------------------------------------------------------------- using directives
void Binder::LoadGlobals(View* v) {
  if (v->globalsReady) return;
  v->globalsReady = true;
  if (v->libraryOnly) return;
  std::vector<FileId> files;
  ws_->FilesMentioning("global", CSharpFrontend(), files);
  for (FileId f : files) {
    if (Cancelled()) return;
    if (Tier(v, f) != 0) continue;
    Src* s = StubOf(f);
    if (!s) continue;
    for (uint32_t i = 0; i < s->u->imports.size(); i++)
      if (s->u->imports[i].flags & I_Global) v->globals.push_back({s, i});
  }
}

std::vector<Binder::Using>& Binder::UsingsOf(Src* s, DeclId ns) {
  auto [it, fresh] = usings_.try_emplace(Sym{s, ns});
  auto& v = it->second;
  if (!fresh) return v;
  auto add = [&](Src* from, uint32_t i) {
    const Import& m = from->u->imports[i];
    Using u;
    u.kind = m.kind, u.s = from, u.import = i, u.alias = from->Str(m.alias), u.ns = from->Str(m.module);
    v.push_back(u);
  };
  for (uint32_t i = 0; i < s->u->imports.size(); i++)
    if (s->u->imports[i].scope == ns) add(s, i);
  if (ns == kNone) {
    View* view = s->view;
    LoadGlobals(view);
    for (auto& [from, i] : view->globals)
      if (from != s && !(from->body ? from->stub == s : s->stub == from)) add(from, i);
    if (view->project)
      for (auto& u : view->project->usings) {
        Using x;
        x.kind = !u.alias.empty() ? ImportKind::Alias : u.isStatic ? ImportKind::Static : ImportKind::Namespace;
        x.ns = u.name, x.alias = u.alias;
        v.push_back(x);
      }
  }
  return v;
}

// Finds out what the directive names, as seen from outside the directives beside it.
void Binder::Resolve(Using& u, DeclId scope) {
  if (u.ready) return;
  u.ready = true;
  Src* s = u.s;
  DeclId outside = scope;
  if (!s) {  // from the project file
    s = cur_ ? cur_->stub : nullptr;
    outside = kNone;
    if (!s) return;
  }
  const Import* m = u.s ? &u.s->u->imports[u.import] : nullptr;
  if (m) outside = m->scope;
  if (u.kind == ImportKind::Namespace) {
    sv name = u.ns;
    if (name.starts_with("global::")) name.remove_prefix(8);
    else
      for (DeclId d = outside; d != kNone; d = s->u->decls[d].parent) {
        string full = string(NsOf(s, d)) + "." + string(name.substr(0, name.find('.')));
        if (!HasNamespace(s->view, full)) continue;
        name = Keep(string(NsOf(s, d)) + "." + string(name));
        break;
      }
    u.ns = name;
    return;
  }
  Hit h;
  if (m && m->type) h = ResolveTypeNode(s, m->type, outside, N_NamespacesOnly);
  else h = ResolveDotted(s, outside, u.ns);
  if (h.isNs) u.ns = h.ns;
  else u.ns = {};
  u.type = h.Type();
}

// A name written as plain text: "System.Math", "global::A.B"
Hit Binder::ResolveDotted(Src* s, DeclId scope, sv text) {
  Hit h;
  if (text.starts_with("global::")) text.remove_prefix(8), h.isNs = true;
  bool first = !h.isNs;
  while (!text.empty()) {
    size_t dot = text.find_first_of(".:");
    sv name = text.substr(0, dot);
    text = dot == text.npos ? sv() : text.substr(text.find_first_not_of(".:", dot));
    if (first) {
      h = LookupName(s, scope, name, 0, N_NamespacesOnly);
    } else if (h.isNs) {
      string full = h.ns.empty() ? string(name) : string(h.ns) + "." + string(name);
      Hit n;
      for (TypeSym* t : FindTypes(s->view, h.ns, name, 0)) n.types.push_back(t->self);
      if (n.types.empty() && HasNamespace(s->view, full)) n.isNs = true, n.ns = Keep(full);
      h = n;
    } else {
      Hit n;
      if (TyP t = h.Type()) NestedTypes(t, name, 0, n.types);
      h = n;
    }
    first = false;
    if (!h) break;
  }
  return h;
}

// ---------------------------------------------------------------- names
TyP Binder::Construct(TyP outer, TypeSym* def, std::span<const TyP> own) {
  std::vector<TyP> args;
  if (outer && outer->k == TK::Named) args.assign(outer->args.begin(), outer->args.end());
  for (TyP a : own) args.push_back(a ? a : unknown_);
  // its own parameters stand for arguments that are not given: typeof(List<>), nameof(List<T>)
  while (args.size() < def->params.size()) args.push_back(def->params[args.size()]);
  args.resize(def->params.size());
  if (def->special == S_ValueTuple && def->arity >= 2 && def->arity <= 7 && own.size() == def->arity) return TupleOf(args);
  if (def->special == S_Nullable && own.size() == 1 && IsRef(own[0])) return own[0];
  return Named(def, args);
}

// The types nested in `t` or in one of its base classes.
void Binder::NestedTypes(TyP t, sv name, int arity, std::vector<TyP>& out) {
  if (t->k != TK::Named) return;
  // (step by step and not through LoadClosure: the bases may be what is being worked out)
  std::vector<TyP> levels{t};
  for (size_t i = 0; i < levels.size() && levels.size() < 100; i++) {
    const TyP level = levels[i];
    for (Sym s : Declared(level->def, name)) {
      if (!IsTypeKind(s->kind)) continue;
      TypeSym* n = TypeOfDecl(s);
      if (arity >= 0 && n->arity != arity) continue;
      TyP x = Construct(level, n, {});
      if (std::find(out.begin(), out.end(), x) == out.end()) out.push_back(x);
    }
    if (!out.empty()) return;
    LoadBases(level->def);
    if (level->def->kind == DeclKind::Interface) {
      for (TyP b : level->def->bases)
        if (TyP x = Subst(b, level); x->k == TK::Named && std::find(levels.begin(), levels.end(), x) == levels.end()) levels.push_back(x);
    } else if (TyP b = BaseClass(level); b && b->k == TK::Named) {
      levels.push_back(b);
    }
  }
}

// In the namespace `nsDecl` (kNone: the global one, at file level): its own types and namespaces, then what the
// using directives written there bring in.
bool Binder::LookupInNamespace(Src* s, DeclId nsDecl, sv name, int arity, Hit& hit) {
  sv ns = NsOf(s, nsDecl);
  if (s->file == kNone && nsDecl == kNone) ns = {};
  for (TypeSym* t : FindTypes(s->view, ns, name, arity)) hit.types.push_back(t->self);
  if (hit) return true;
  if (arity <= 0) {
    string full = ns.empty() ? string(name) : string(ns) + "." + string(name);
    if (HasNamespace(s->view, full)) return hit.isNs = true, hit.ns = Keep(full), true;
  }
  if (s->file == kNone) return false;
  auto& usings = UsingsOf(s, nsDecl);
  for (size_t i = 0; i < usings.size(); i++) {
    if (usings[i].kind != ImportKind::Alias || usings[i].alias != name || arity > 0) continue;
    Resolve(usings[i], nsDecl);
    const Using& u = usings_[Sym{s, nsDecl}][i];
    if (u.type) return hit.types = {u.type}, true;
    if (!u.ns.empty()) return hit.isNs = true, hit.ns = u.ns, true;
    return true;  // it hides everything further out, and leads nowhere
  }
  for (size_t i = 0; i < usings.size(); i++) {
    ImportKind k = usings[i].kind;
    if (k == ImportKind::Alias) continue;
    Resolve(usings[i], nsDecl);
    const Using& u = usings_[Sym{s, nsDecl}][i];
    std::vector<TyP> found;
    if (k == ImportKind::Namespace) {
      for (TypeSym* t : FindTypes(s->view, u.ns, name, arity)) found.push_back(t->self);
    } else if (u.type) {
      NestedTypes(u.type, name, arity, found);
    }
    for (TyP t : found)
      if (std::find(hit.types.begin(), hit.types.end(), t) == hit.types.end()) hit.types.push_back(t);
  }
  return (bool)hit;
}

// scope: the declaration (of s) the name is written in or belongs to.
Hit Binder::LookupName(Src* s, DeclId scope, sv name, int arity, int flags) {
  if (flags & N_Attribute) {
    // [Foo] is FooAttribute, or Foo when that is an attribute
    string full = string(name) + "Attribute";
    Hit h = LookupName(s, scope, Keep(full), arity, flags & ~N_Attribute);
    if (h && !h.isNs) return h;
    return LookupName(s, scope, name, arity, flags & ~N_Attribute);
  }
  Hit hit;
  for (DeclId d = scope; d != kNone; d = s->u->decls[d].parent) {
    const Decl& x = s->u->decls[d];
    if (x.kind == DeclKind::Namespace) {
      if (LookupInNamespace(s, d, name, arity, hit)) return hit;
      continue;
    }
    if (flags & N_NamespacesOnly) continue;
    const bool type = IsTypeKind(x.kind) && !IsBlock(x);
    if (arity <= 0)
      for (DeclId c = s->First(d); c != kNone; c = s->Next(c)) {
        const Decl& p = s->u->decls[c];
        if (p.kind != DeclKind::TypeParam || s->Str(p.name) != name) continue;
        if (type) {
          TypeSym* t = TypeOfDecl({s, d});
          size_t i = t->params.size() - t->arity + p.paramIndex;
          if (i < t->params.size()) hit.types = {t->params[i]};
        } else {
          Sym q = Canon({s, c});
          for (TyP t : SigOf(Canon({s, d})).tparams)
            if (t->owner == q) hit.types = {t};
          if (hit.types.empty()) {
            Ty t;
            t.k = TK::Param, t.owner = q, t.index = p.paramIndex, t.name = q.s->Str(q->name);
            hit.types = {Intern(t)};
          }
        }
        if (hit) return hit;
      }
    if (!type) continue;
    if (flags & N_InBases) {  // the bases of a type cannot use what they bring in
      flags &= ~N_InBases;
      continue;
    }
    NestedTypes(TypeOfDecl({s, d})->self, name, arity, hit.types);
    if (hit) return hit;
  }
  LookupInNamespace(s, kNone, name, arity, hit);
  return hit;
}

static const std::pair<const char*, Special> kKeywords[] = {
    {"int", S_Int}, {"string", S_String}, {"bool", S_Bool}, {"object", S_Object}, {"void", S_Void}, {"byte", S_Byte}, {"char", S_Char},
    {"long", S_Long}, {"double", S_Double}, {"float", S_Float}, {"uint", S_UInt}, {"ulong", S_ULong}, {"short", S_Short}, {"ushort", S_UShort},
    {"sbyte", S_SByte}, {"decimal", S_Decimal}, {"nint", S_NInt}, {"nuint", S_NUInt}};

Hit Binder::ResolveTypeNode(Src* s, TypeId id, DeclId scope, int flags) {
  Hit h;
  const Type& t = s->u->types[id];
  if (++depth_ > 90) return depth_--, h;
  ScopeExit leave{[&] { depth_--; }};
  steps_++;
  auto one = [&](TyP x) {
    h.types = {x};
    return h;
  };
  const uint32_t* lists = s->u->lists.data();
  const int inner = flags & ~N_Attribute;
  switch (t.kind) {
    case TypeKind::Prim: {
      sv n = s->Str(t.name);
      if (n == "dynamic") return one(dynamic_);
      for (auto& [k, sp] : kKeywords)
        if (n == k) return one(SpecialTy(sp));
      return h;
    }
    case TypeKind::Name:
    case TypeKind::Qualified: {
      sv name = s->Str(t.name);
      int arity = (int)t.args.count;
      if (t.kind == TypeKind::Name) {
        if (name == "global" && id + 1 < s->u->types.size() && s->u->types[id + 1].kind == TypeKind::Qualified && s->u->types[id + 1].a == id) return h.isNs = true, h;
        h = LookupName(s, scope, name, arity, flags);
      } else {
        Hit left = ResolveTypeNode(s, t.a, scope, inner);
        std::vector<sv> names{name};
        if (flags & N_Attribute) names.insert(names.begin(), Keep(string(name) + "Attribute"));
        for (sv n : names) {
          if (left.isNs) {
            for (TypeSym* d : FindTypes(s->view, left.ns, n, arity)) h.types.push_back(d->self);
            string full = left.ns.empty() ? string(n) : string(left.ns) + "." + string(n);
            if (h.types.empty() && !arity && HasNamespace(s->view, full)) h.isNs = true, h.ns = Keep(full);
          } else if (TyP l = left.Type()) {
            NestedTypes(l, n, arity, h.types);
          }
          if (h) break;
        }
      }
      if (arity && !h.types.empty()) {
        std::vector<TyP> args;
        for (int i = 0; i < arity; i++) {
          TypeId a = lists[t.args.first + (uint32_t)i];
          args.push_back(a ? TypeAt(s, a, scope, inner) : nullptr);
        }
        if (args[0] || arity > 1)
          for (TyP& x : h.types) {
            if (x->k != TK::Named || !x->def->arity) continue;
            size_t outer = x->args.size() - x->def->arity;
            Ty o = *x;
            o.args = x->args.first(outer);
            bool open = std::find(args.begin(), args.end(), nullptr) != args.end();
            if (!open) x = Construct(&o, x->def, args);
          }
      }
      return h;
    }
    case TypeKind::Array: return one(ArrayOf(TypeAt(s, t.a, scope, inner)));
    case TypeKind::Pointer: {
      Ty p;
      p.k = TK::Pointer, p.elem = TypeAt(s, t.a, scope, inner);
      return one(Intern(p));
    }
    case TypeKind::Ref: case TypeKind::Named: return one(TypeAt(s, t.a, scope, inner));
    case TypeKind::Nullable: return one(NullableOf(TypeAt(s, t.a, scope, inner)));
    case TypeKind::Tuple: {
      Ty p;
      std::vector<TyP> args;
      std::vector<sv> names;
      std::vector<Span> places;
      bool named = false;
      for (uint32_t i = 0; i < t.args.count; i++) {
        const Type& a = s->u->types[lists[t.args.first + i]];
        args.push_back(TypeAt(s, lists[t.args.first + i], scope, inner));
        bool n = a.kind == TypeKind::Named;
        names.push_back(n ? s->Str(a.name) : sv());
        places.push_back(n ? a.nameSpan : Span());
        named |= n;
      }
      p.k = TK::Tuple, p.args = args;
      if (named) p.names = names;
      if (named && s->file != kNone) p.places = places, p.src = s;
      return one(Intern(p));
    }
    case TypeKind::Function: {
      Ty p;
      std::vector<TyP> args;
      for (uint32_t i = 0; i < t.args.count; i++) args.push_back(TypeAt(s, lists[t.args.first + i], scope, inner));
      p.k = TK::FnPtr, p.args = args, p.elem = t.a ? TypeAt(s, t.a, scope, inner) : SpecialTy(S_Void);
      return one(Intern(p));
    }
    default: return h;
  }
}

// Does what a type node means not depend on where in the file it stands?
static bool SameEverywhere(TyP t, int depth) {
  if (!t) return true;
  if (t->k == TK::Param || t->k == TK::Missing || t->k == TK::Unknown || depth > 20) return false;
  return SameEverywhere(t->elem, depth + 1) && std::all_of(t->args.begin(), t->args.end(), [&](TyP a) { return SameEverywhere(a, depth + 1); });
}

TyP Binder::TypeAt(Src* s, TypeId id, DeclId scope, int flags) {
  if (!id || id >= s->u->types.size()) return unknown_;
  if (s->types.empty()) s->types.assign(s->u->types.size(), nullptr);
  if (s->types[id]) return s->types[id];
  Hit h = ResolveTypeNode(s, id, scope, flags);
  TyP r = h.Type();
  if (!r) {
    const Type& t = s->u->types[id];
    if (!h && (t.kind == TypeKind::Name || t.kind == TypeKind::Qualified)) {
      Ty m;
      std::vector<TyP> args;
      for (uint32_t i = 0; i < t.args.count; i++) args.push_back(TypeAt(s, s->u->lists[t.args.first + i], scope, flags & ~N_Attribute));
      m.k = TK::Missing, m.name = s->Str(t.name), m.args = args;
      r = Intern(m);
    } else {
      r = unknown_;
    }
  }
  // Deeper it may have been cut short. In a library type equal nodes are one: the "T" of two methods, for example.
  if (depth_ < 60 && (!s->lib || SameEverywhere(r, 0))) s->types[id] = r;
  return r;
}

// ---------------------------------------------------------------- extension methods
const std::vector<Binder::ExtLevel>& Binder::ExtLevels(DeclId scope) {
  DeclId ns = scope;
  while (ns != kNone && cur_->u->decls[ns].kind != DeclKind::Namespace) ns = cur_->u->decls[ns].parent;
  auto [it, fresh] = extLevels_.try_emplace(Sym{cur_, ns});
  if (!fresh) return it->second;
  std::vector<ExtLevel> levels;
  for (DeclId d = ns;; d = cur_->u->decls[d].parent) {
    levels.push_back({{NsOf(cur_, d)}, {}});
    ExtLevel l;
    auto& usings = UsingsOf(cur_, d);
    for (size_t i = 0; i < usings.size(); i++) {
      Resolve(usings[i], d);
      const Using& u = usings_[Sym{cur_, d}][i];
      if (u.kind == ImportKind::Namespace && std::find(l.spaces.begin(), l.spaces.end(), u.ns) == l.spaces.end()) l.spaces.push_back(u.ns);
      if (u.kind == ImportKind::Static && u.type) l.types.push_back(u.type);
    }
    if (!l.spaces.empty() || !l.types.empty()) levels.push_back(std::move(l));
    if (d == kNone) break;
  }
  return extLevels_[Sym{cur_, ns}] = std::move(levels);
}

void Binder::ExtensionsIn(const ExtLevel& l, sv name, std::vector<MemberRef>& out) {
  View* v = cur_->view;
  for (Sym s : Names(name).ext) {
    TypeSym* t = EnclosingType(s);
    if (!t || t->outer) continue;
    bool in = std::find(l.spaces.begin(), l.spaces.end(), t->ns) != l.spaces.end();
    for (TyP x : l.types) in |= x->k == TK::Named && x->def == t;
    if (in && Tier(v, s.s->file) < 2) out.push_back({s, t->self});
  }
  LoadLibrary(v);
  if (!v->lib) return;
  std::vector<Library::Id> ids;
  for (sv ns : l.spaces) v->lib->Extensions(ns, name, ids);
  std::vector<TypeSym*> types;
  for (auto id : ids)
    if (Src* s = LibSrc(v->lib, id)) types.push_back(TypeOfDecl({s, 0}));
  for (TyP x : l.types)
    if (x->k == TK::Named && x->def->library) types.push_back(x->def);
  for (TypeSym* t : types) {
    // (source of the same type has been looked at)
    auto& twin = FindTypes(v, t->ns, t->name, t->arity);
    if (std::find(twin.begin(), twin.end(), t) == twin.end()) continue;
    for (Sym s : Declared(t, name))
      if (s->flags & F_Extension) out.push_back({s, t->self});
  }
}

void Binder::AllExtensions(const ExtLevel& l, const std::function<bool(MemberRef)>& fn) {
  View* v = cur_->view;
  LoadLibrary(v);
  std::vector<TypeSym*> types;
  for (TyP x : l.types)
    if (x->k == TK::Named) types.push_back(x->def);
  if (v->lib)
    for (sv ns : l.spaces) {
      std::vector<Library::Id> ids;
      v->lib->Extensions(ns, {}, ids);
      for (auto id : ids)
        if (Src* s = LibSrc(v->lib, id)) types.push_back(TypeOfDecl({s, 0}));
    }
  for (TypeSym* t : types)
    for (Sym p : t->parts)
      for (DeclId c = p.s->First(p.d); c != kNone; c = p.s->Next(c))
        if (p.s->u->decls[c].kind == DeclKind::Method && (p.s->u->decls[c].flags & F_Extension) && !fn({{p.s, c}, t->self})) return;
}

}  // namespace lang::cs
