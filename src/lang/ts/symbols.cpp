// The resolver: files, declarations, scopes, modules (see check.h).
#include "check.h"

namespace lang::ts {

namespace {
constexpr size_t kStack = 420 * 1024;  // of the thread's 1 MB

bool Quoted(const Info& i, DeclId d) {  // declare module "x"
  const Decl& x = i.u->decls[d];
  return x.kind == DeclKind::Namespace && x.name && x.nameSpan.len == i.u->atoms[x.name].size() + 2;
}
bool IsGlobalNs(const Info& i, DeclId d) {
  const Decl& x = i.u->decls[d];
  return x.kind == DeclKind::Namespace && i.u->atoms[x.name] == "global" && !Quoted(i, d);
}
// exports.x = ..: visible outside, but no name in the file
bool ExportOnly(const Decl& d) {
  return d.kind == DeclKind::Variable && (d.flags & (F_Implicit | F_Exported)) == (F_Implicit | F_Exported);
}
bool Member(DeclKind k) {
  return k == DeclKind::Field || k == DeclKind::Property || k == DeclKind::Method || k == DeclKind::EnumMember;
}
}  // namespace

Ctx::Ctx(const Workspace& w, const std::atomic<bool>* c) : ws(w), cancel(c), mods(store::ModulesOf(w)) {
  char here;
  stackTop = &here;
  syms.emplace_back();
  strs.emplace_back();
  strIx_[""] = 0;
  envs.emplace_back();
  envIx_[{}] = 0;
  for (K k : {K::Err, K::Any, K::Unknown, K::Never, K::Void, K::Undefined, K::Null, K::String, K::Number, K::Boolean, K::BigInt,
              K::Symbol, K::NonPrim}) {
    Ty t;
    t.k = k;
    New(t);
  }
  for (uint32_t v : {1u, 0u}) {
    Ty t;
    t.k = K::BoolLit, t.a = v;
    New(t);
  }
}

bool Ctx::Deep() const {
  char here;
  const ptrdiff_t d = stackTop - &here;
  return (size_t)(d < 0 ? -d : d) > kStack;
}

// ---------------------------------------------------------------- files
uint32_t Ctx::FileOf(FileId id, std::shared_ptr<const Info> known) {
  if (id == kNone) return kNone;
  auto [it, fresh] = fileIx.try_emplace(id, kNone);
  if (!fresh) return it->second;
  File f;
  f.id = id;
  f.path = known ? known->path : ws.PathOf(id);
  if (ws.FrontendOf(id) != TypeScriptFrontend()) return kNone;
  f.stub = known ? std::move(known) : store::InfoOf(ws, id, f.path, files.empty());
  if (!f.stub) return kNone;
  files.push_back(std::move(f));
  return fileIx[id] = (uint32_t)files.size() - 1;
}

uint32_t Ctx::FileAt(const wstring& path) { return path.empty() ? kNone : FileOf(ws.FileAt(path)); }

const Body* Ctx::BodyOf(uint32_t f) {
  File& x = files[f];
  if (!x.triedBody) x.triedBody = true, x.body = store::BodyOf(ws, x.id, x.path, x.stub, f == home, cancel);
  return x.body.get();
}

std::string_view Ctx::Src(uint32_t f) {
  File& x = files[f];
  if (x.body && x.body->text) return *x.body->text;
  if (!x.text) x.text = store::TextOf(ws, x.id);
  if (!x.text) x.text = std::make_shared<const string>();
  return *x.text;
}

const Options& Ctx::Opt(uint32_t f) {
  if (!files[f].opt) files[f].opt = mods->OptionsOf(files[f].path);
  return *files[f].opt;
}

const Globals& Ctx::G(uint32_t) {
  auto& g = globals_[home];
  if (!g) g = store::GlobalsOf(ws, *mods, files[home].path, Opt(home));
  return *g;
}

DH Ctx::FromBody(uint32_t f, DeclId d) {
  const Body* b = files[f].body.get();
  const DeclId s = b && b->light ? d : b && d < b->toStub.size() ? b->toStub[d] : kNone;
  return s != kNone ? DH{f, s} : DH{f, d | kBody};
}

DH Ctx::ToBody(DH d) {
  if (!d) return d;
  if (d.id & kBody) return d;
  const Body* b = BodyOf(d.f);
  if (b && b->light) return {d.f, d.id | kBody};
  if (!b || d.id >= b->toBody.size() || b->toBody[d.id] == kNone) return {};
  return {d.f, b->toBody[d.id] | kBody};
}

bool Ctx::IsLib(DH d) {
  if (!d) return false;
  const wstring& p = files[d.f].path;
  const size_t s = p.find_last_of(L'\\') + 1;
  return p.compare(s, 4, L"lib.") == 0 && p.ends_with(L".d.ts");
}

// ---------------------------------------------------------------- symbols
S Ctx::Make(std::vector<DH> d) {
  if (d.empty()) return 0;
  if (auto it = symIx_.find(d[0].key()); it != symIx_.end()) return it->second;
  const S s = (S)syms.size();
  Sym x;
  x.d = std::move(d);
  for (DH h : x.d) symIx_.emplace(h.key(), s);
  syms.push_back(std::move(x));
  return s;
}

S Ctx::ModSym(FileId file) {
  auto [it, fresh] = modIx_.try_emplace(file, 0);
  if (fresh) {
    it->second = (S)syms.size();
    syms.emplace_back().mod = file;
  }
  return it->second;
}

uint8_t Ctx::KindMeaning(DeclKind k) {
  switch (k) {
    case DeclKind::Class: case DeclKind::Enum: case DeclKind::EnumMember: return k == DeclKind::Enum ? mAll : mValue | mType;
    case DeclKind::Interface: case DeclKind::TypeAlias: case DeclKind::TypeParam: return mType;
    case DeclKind::Namespace: return mValue | mNamespace;
    case DeclKind::Label: return 0;
    default: return mValue;
  }
}

S Ctx::AtSym(const Prop& p) {
  S& s = atSyms_[p.at.key()];
  if (!s) syms.push_back({}), s = (S)syms.size() - 1;
  syms[s].at = p.at, syms[s].type = p.type;
  return s;
}

uint8_t Ctx::MeaningOf(S s) {
  if (!s) return 0;
  const Sym& x = syms[s];
  if (x.at) return mValue;
  if (x.mod != kNone || !x.amb.empty()) return mValue | mNamespace;
  uint8_t m = 0;
  for (DH d : x.d) m |= KindMeaning(D(d).kind);
  return m;
}

bool Ctx::IsValue(S s, int depth) {
  if (!(MeaningOf(s) & mValue)) return false;
  if (syms[s].d.empty() || syms[s].mod != kNone || !syms[s].amb.empty() || depth > 20) return true;
  std::function<bool(DH, int)> some = [&](DH ns, int deep) {
    for (DeclId k : Kids(ns)) {
      const DeclKind c = U(ns).decls[k].kind;
      if (c == DeclKind::Namespace ? deep < 20 && some({ns.f, k | (ns.id & kBody)}, deep + 1) : (KindMeaning(c) & mValue) != 0) return true;
    }
    return false;
  };
  for (DH d : syms[s].d)
    if (D(d).kind == DeclKind::Namespace ? some(d, 0) : (KindMeaning(D(d).kind) & mValue) != 0) return true;
  return false;
}

bool Ctx::IsClassLike(S s) {
  for (DH d : syms[s].d) {
    const DeclKind k = D(d).kind;
    if (k == DeclKind::Class || k == DeclKind::Interface) return true;
    if (k == DeclKind::Function && files[d.f].stub->js)
      for (DeclId c : Kids(d))
        if (U(d).decls[c].kind == DeclKind::Field) return true;
  }
  return false;
}

S Ctx::SymOf(DH d) {
  if (!d) return 0;
  d = Canon(d);
  if (auto it = symIx_.find(d.key()); it != symIx_.end()) return it->second;
  const Info& in = I(d);
  const Unit& u = *in.u;
  const DeclId id = d.id & ~kBody;
  const uint32_t bit = d.id & kBody;
  const Decl& x = u.decls[id];
  std::vector<DH> g{d};
  auto add = [&](DH h) {
    h = Canon(h);
    if (std::find(g.begin(), g.end(), h) == g.end()) g.push_back(h);
  };
  auto finish = [&] {
    if (g.size() > 1 && g[0].f == g.back().f) std::sort(g.begin(), g.end(), [](DH a, DH b) { return a.key() < b.key(); });
    const S s = Make(g);
    symIx_[d.key()] = s;
    return s;
  };
  if (!x.name || x.kind == DeclKind::Label) return finish();
  const DeclKind k = x.kind;
  if (!x.visible.empty() && k != DeclKind::TypeParam) {
    for (DeclId o : in.Locals(x.name)) {
      const Decl& y = u.decls[o];
      if (y.kind != DeclKind::TypeParam && y.kind != DeclKind::Label && y.parent == x.parent && y.visible.pos == x.visible.pos && y.visible.len == x.visible.len)
        add({d.f, o | bit});
    }
    return finish();
  }
  const string name(u.atoms[x.name]);
  auto named = [&](DH parent, auto&& keep) {
    const Info& i = I(parent);
    for (DeclId o : i.Named(parent.id & ~kBody, i.Find(name)))
      if (keep(i.u->decls[o])) add({parent.f, o | (parent.id & kBody)});
  };
  if (x.parent == kNone) {
    if (name == "export=") return finish();
    const bool only = ExportOnly(x);
    for (DeclId o : in.Named(kNone, x.name)) {
      const Decl& y = u.decls[o];
      if (ExportOnly(y) == only && y.visible.empty()) add({d.f, o | bit});
    }
    if (bit || only) return finish();
    if (in.module) {
      if (k == DeclKind::Interface || k == DeclKind::Class || k == DeclKind::Enum || k == DeclKind::Namespace) {
        std::vector<DH> more;
        Augment(ModSym(files[d.f].id), name, more);
        for (DH h : more) add(h);
      }
      return finish();
    }
    if (const S s = Global(d.f, name))
      if (auto it = symIx_.find(d.key()); it != symIx_.end()) return s;
    return finish();
  }
  const DH p = Canon({d.f, x.parent | bit});
  const Decl& up = D(p);
  if (up.kind == DeclKind::Namespace) {
    if (IsGlobalNs(I(p), p.id & ~kBody)) {
      if (const S s = Global(d.f, name))
        if (auto it = symIx_.find(d.key()); it != symIx_.end()) return s;
      return finish();
    }
    const S ps = SymOf(p);
    std::vector<DH> parents = syms[ps].d;
    if (Quoted(I(p), p.id & ~kBody)) {
      const S a = AmbSym(string(Name(p)), d.f);
      if (a) parents = syms[a].d;
    }
    for (DH q : parents)
      if (D(q).kind == DeclKind::Namespace)
        named(q, [&](const Decl& y) { return q == p || (y.flags & F_Exported) || (y.flags & F_Ambient); });
    if (Quoted(I(p), p.id & ~kBody) && I(p).module) {  // it adds to another module
      if (const S m = Module(d.f, Name(p), false); m && syms[m].mod != kNone)
        if (const S t = Export(m, name, mAll); t && std::find(syms[t].d.begin(), syms[t].d.end(), d) != syms[t].d.end()) return t;
    }
    return finish();
  }
  if (k == DeclKind::Constructor) {
    named(p, [&](const Decl& y) { return y.kind == k; });
    return finish();
  }
  if (up.kind == DeclKind::Class || up.kind == DeclKind::Interface || up.kind == DeclKind::Enum || up.kind == DeclKind::Function) {
    const uint32_t st = x.flags & F_Static;
    const S ps = Member(k) || k == DeclKind::TypeParam ? SymOf(p) : 0;
    const std::vector<DH> parents = ps ? syms[ps].d : std::vector<DH>{p};
    for (DH q : parents) {
      if (D(q).kind == DeclKind::Namespace || (D(q).kind != up.kind && k == DeclKind::TypeParam)) continue;
      if (D(q).kind == DeclKind::Function && k == DeclKind::TypeParam && !(q == p)) continue;
      named(q, [&](const Decl& y) { return k == DeclKind::TypeParam ? y.kind == k : Member(k) ? Member(y.kind) && (y.flags & F_Static) == st : y.kind == k; });
    }
    return finish();
  }
  named(p, [&](const Decl& y) { return Member(k) ? Member(y.kind) : y.kind == k; });
  return finish();
}

// ---------------------------------------------------------------- global names, ambient modules
S Ctx::Global(uint32_t from, std::string_view name, uint8_t meaning) {
  if (name.empty()) return 0;
  const string key(name);
  if (auto it = globalIx_.find(key); it != globalIx_.end()) return it->second && (MeaningOf(it->second) & meaning) ? it->second : 0;
  globalIx_[key] = 0;
  std::vector<DH> g;
  const Globals& gl = G(from);
  if (auto it = gl.names.find(name); it != gl.names.end())
    for (auto& a : it->second)
      if (const uint32_t f = FileAt(gl.files[a.file]->path); f != kNone && a.decl < files[f].stub->u->decls.size()) g.push_back({f, a.decl});
  std::vector<DeclRef> refs;
  ws.DeclsNamed(name, TypeScriptFrontend(), refs, 3000);
  for (auto& r : refs) {
    if (Stop()) break;
    auto u = ws.Stub(r.file);
    if (!u || r.decl >= u->decls.size()) continue;
    const Decl& d = u->decls[r.decl];
    if (d.kind == DeclKind::TypeParam || !d.visible.empty()) continue;
    if (d.parent != kNone) {
      if (u->decls[d.parent].kind != DeclKind::Namespace || u->atoms[u->decls[d.parent].name] != "global") continue;
    }
    const uint32_t f = FileOf(r.file);
    if (f == kNone) continue;
    if (d.parent == kNone && (files[f].stub->module || (d.kind == DeclKind::Namespace && Quoted(*files[f].stub, r.decl)))) continue;
    if (d.parent != kNone && !IsGlobalNs(*files[f].stub, d.parent)) continue;
    const DH h{f, r.decl};
    if (std::find(g.begin(), g.end(), h) == g.end()) g.push_back(h);
  }
  S s = Make(std::move(g));
  if (!s)
    if (auto it = gl.umd.find(name); it != gl.umd.end())
      if (const uint32_t f = FileAt(gl.files[it->second]->path); f != kNone) s = Whole(ModSym(files[f].id));
  globalIx_[key] = s;
  return s && (MeaningOf(s) & meaning) ? s : 0;
}

S Ctx::AmbSym(const string& name, uint32_t from) {
  auto [it, fresh] = ambIx_.try_emplace(name, 0);
  if (!fresh) return it->second;
  std::vector<DH> d;
  auto ask = [&](std::string_view n) {
    std::vector<DeclRef> refs;
    ws.DeclsNamed(n, TypeScriptFrontend(), refs, 500);
    for (auto& r : refs) {
      auto u = ws.Stub(r.file);
      if (!u || r.decl >= u->decls.size() || u->decls[r.decl].kind != DeclKind::Namespace || u->decls[r.decl].parent != kNone) continue;
      const uint32_t f = FileOf(r.file);
      if (f != kNone && !files[f].stub->module && Quoted(*files[f].stub, r.decl)) d.push_back({f, r.decl});
    }
  };
  const Globals& gl = G(from);
  auto take = [&](const Globals::At& a) {
    const uint32_t f = FileAt(gl.files[a.file]->path);
    if (f == kNone || a.decl >= files[f].stub->u->decls.size() || files[f].stub->module) return;
    const DH h{f, a.decl};
    if (std::find(d.begin(), d.end(), h) == d.end()) d.push_back(h);
  };
  if (auto m = gl.modules.find(name); m != gl.modules.end())
    for (auto& a : m->second) take(a);
  ask(name);
  if (d.empty()) {
    for (size_t i = 0; i < name.size() && d.empty(); i++)
      if (name[i] == '.' || name[i] == '?') ask("*" + name.substr(i));
    for (auto& [p, a] : gl.wild) {
      if (!d.empty()) break;
      const size_t s = p.find('*');
      if (name.size() + 1 >= p.size() && name.starts_with(p.substr(0, s)) && name.ends_with(p.substr(s + 1))) take(a);
    }
  }
  S s = 0;
  if (!d.empty()) {
    s = (S)syms.size();
    Sym x;
    x.d = std::move(d), x.amb = name;
    syms.push_back(std::move(x));
  }
  return ambIx_[name] = s;
}

// What "declare module '../x' { .. }" in other files adds to the module.
void Ctx::Augment(S mod, std::string_view name, std::vector<DH>& out) {
  if (syms[mod].mod == kNone) return;
  std::vector<DeclRef> refs;
  ws.DeclsNamed(name, TypeScriptFrontend(), refs, 2000);
  for (auto& r : refs) {
    auto u = ws.Stub(r.file);
    if (!u || r.decl >= u->decls.size()) continue;
    const DeclId p = u->decls[r.decl].parent;
    if (p == kNone || u->decls[p].kind != DeclKind::Namespace || u->decls[p].parent != kNone) continue;
    const uint32_t f = FileOf(r.file);
    if (f == kNone || !files[f].stub->module || !Quoted(*files[f].stub, p)) continue;
    const wstring path = mods->Resolve(files[f].path, u->atoms[u->decls[p].name], false);
    if (!path.empty() && ws.FileAt(path) == syms[mod].mod) out.push_back({f, r.decl});
  }
}

// ---------------------------------------------------------------- modules
S Ctx::Module(uint32_t f, std::string_view spec, bool require) {
  if (spec.empty()) return 0;
  const bool rel = spec[0] == '.' || spec[0] == '/';
  if (!rel)
    if (const S s = AmbSym(string(spec), f)) return s;
  const wstring p = mods->Resolve(files[f].path, spec, require);
  if (p.empty()) {
    if (rel)
      for (const char* e : {"."})  // "./logo.svg"
        if (spec.rfind(e) != spec.npos && spec.rfind(e) > 1) return AmbSym(string(spec), f);
    return 0;
  }
  const uint32_t m = FileAt(p);
  if (m == kNone) return 0;
  if (!rel && !files[m].stub->module && files[m].stub->dts)  // a package whose declarations are declare module "itself"
    if (const Atom a = files[m].stub->Find(spec))
      for (DeclId d : files[m].stub->Named(kNone, a))
        if (Quoted(*files[m].stub, d)) {
          const S s = (S)syms.size();
          Sym x;
          x.d = {{m, d}}, x.amb = spec;
          syms.push_back(std::move(x));
          return ambIx_[string(spec)] = s;
        }
  return ModSym(files[m].id);
}

S Ctx::Whole(S mod) {
  if (!mod || (syms[mod].mod == kNone && syms[mod].amb.empty())) return mod;
  if (!busyExport_.insert({mod, "export="}).second) return mod;
  S r = 0;
  auto look = [&](uint32_t f, DeclId ns) {
    const Info& in = *files[f].stub;
    const Unit& u = *in.u;
    const Atom eq = in.Find("export=");
    if (!eq) return;
    DeclId var = kNone;
    for (DeclId d : in.Named(ns, eq)) var = d;
    for (uint32_t i = 0; i < u.imports.size() && !r; i++) {
      const Import& m = u.imports[i];
      if (m.scope != ns) continue;
      if (m.kind == ImportKind::ExportName && m.alias == eq) {
        Found x;
        if (FileScope(f, false, u.atoms[m.name], mAll, x, ns)) r = x.sym;
        else if (!x.imp) r = Global(f, u.atoms[m.name]);
      } else if (m.kind == ImportKind::Reexport && (m.alias == eq || (in.js && !m.alias && !m.name && var != kNone && m.span.pos == u.decls[var].span.pos))) {
        const S to = Module(f, u.atoms[m.module], m.flags & I_Global);
        r = m.name ? Export(to, u.atoms[m.name], mAll) : Whole(to);
      }
    }
    if (!r && var != kNone) r = SymOf({f, var});
  };
  if (syms[mod].mod != kNone) {
    if (const uint32_t f = FileOf(syms[mod].mod); f != kNone) look(f, kNone);
  } else {
    const std::vector<DH> ds = syms[mod].d;
    for (DH d : ds)
      if (!r) look(d.f, d.id);
  }
  busyExport_.erase({mod, "export="});
  return r ? r : mod;
}

S Ctx::Export(S mod, std::string_view name, uint8_t meaning) {
  if (!mod || name.empty() || Stop() || Deep()) return 0;
  if (syms[mod].mod == kNone && syms[mod].amb.empty()) return InNamespace(mod, name, meaning);
  if (!busyExport_.insert({mod, string(name)}).second) return 0;
  S r = 0, other = 0;  // other: has the name with another meaning
  auto ok = [&](S s) {
    if (!s) return false;
    if (MeaningOf(s) & meaning) return r = s, true;
    if (!other) other = s;
    return false;
  };
  const bool def = name == "default";
  auto look = [&](uint32_t f, DeclId ns) {
    const Info& in = *files[f].stub;
    const Unit& u = *in.u;
    const Atom a = in.Find(name);
    if (def)
      for (DeclId d : in.Kids(ns))
        if ((u.decls[d].flags & F_DefaultExport) && u.atoms[u.decls[d].name] != "export=" && u.decls[d].visible.empty()) {
          // "export default foo": what foo is
          if (u.decls[d].kind == DeclKind::Variable && (u.decls[d].flags & F_Implicit) && !u.decls[d].name) {
            bool alias = false;
            for (auto& m : u.imports) alias = alias || (m.kind == ImportKind::ExportName && m.scope == ns && m.alias && u.atoms[m.alias] == "default");
            if (alias) continue;
          }
          if (ok(SymOf({f, d}))) return;
        }
    if (a) {
      for (DeclId d : in.Named(ns, a))
        if ((u.decls[d].flags & F_Exported) && !(u.decls[d].flags & F_DefaultExport && !def) && u.decls[d].visible.empty() && ok(SymOf({f, d}))) return;
      for (uint32_t i = 0; i < u.imports.size(); i++) {
        const Import& m = u.imports[i];
        if (m.alias != a || m.scope != ns || (m.kind != ImportKind::ExportName && m.kind != ImportKind::Reexport)) continue;
        if (m.kind == ImportKind::ExportName && !m.name) continue;  // export as namespace X
        if (ok(Import1(f, false, i, meaning))) return;
      }
    }
    if (const S w = Whole(mod); w && w != mod && !def) {
      if (ok(InNamespace(w, name, meaning))) return;
      if (meaning & mValue) {
        std::vector<Prop> p;
        if (GetProp(TypeOfSym(w), name, p) == Tri::Yes && p.size() == 1 && ok(p[0].sym || !p[0].at ? p[0].sym : AtSym(p[0]))) return;
      }
    }
    if (!def)
      for (uint32_t i = 0; i < u.imports.size(); i++) {
        const Import& m = u.imports[i];
        if (m.kind != ImportKind::Reexport || m.name || m.alias || m.scope != ns) continue;
        if (ok(Export(Module(f, u.atoms[m.module], m.flags & I_Global), name, meaning))) return;
      }
    if (a && (in.dts || ns != kNone))
      for (DeclId d : in.Named(ns, a))
        if (u.decls[d].visible.empty() && ok(SymOf({f, d}))) return;
  };
  if (syms[mod].mod != kNone) {
    if (const uint32_t f = FileOf(syms[mod].mod); f != kNone) look(f, kNone);
    if (!r && !def) {
      std::vector<DH> more;
      Augment(mod, name, more);
      if (!more.empty()) ok(Make(more));
    }
  } else {
    const std::vector<DH> ds = syms[mod].d;
    for (DH d : ds)
      if (!r) look(d.f, d.id);
  }
  busyExport_.erase({mod, string(name)});
  return r ? r : meaning == mAll ? other : 0;
}

void Ctx::Exports(S mod, std::vector<std::pair<string, S>>& out) {
  std::unordered_set<string> seen;
  std::unordered_set<S> visited;
  std::function<void(S)> go = [&](S m) {
    if (!m || !visited.insert(m).second || visited.size() > 500 || Stop()) return;
    auto look = [&](uint32_t f, DeclId ns) {
      const Info& in = *files[f].stub;
      const Unit& u = *in.u;
      auto add = [&](Atom a) {
        const string n = u.atoms[a];
        if (n.empty() || n == "export=" || !seen.insert(n).second) return;
        if (const S s = Export(m, n, mAll)) out.push_back({n, s});
      };
      for (DeclId d : in.Kids(ns))
        if ((u.decls[d].flags & F_Exported) || (in.dts && ns != kNone)) {
          add(u.decls[d].name);
          if ((u.decls[d].flags & F_DefaultExport) && !seen.count("default"))
            if (const S s = Export(m, "default", mAll)) seen.insert("default"), out.push_back({"default", s});
        }
      for (auto& i : u.imports)
        if (i.scope == ns && (i.kind == ImportKind::ExportName || i.kind == ImportKind::Reexport) && (i.name || i.kind == ImportKind::Reexport)) {
          if (i.alias) add(i.alias);
        }
      for (auto& i : u.imports)
        if (i.scope == ns && i.kind == ImportKind::Reexport && !i.alias && !i.name) go(Module(f, u.atoms[i.module], i.flags & I_Global));
    };
    if (syms[m].mod != kNone) {
      if (const uint32_t f = FileOf(syms[m].mod); f != kNone) look(f, kNone);
    } else {
      const std::vector<DH> ds = syms[m].d;
      for (DH d : ds)
        if (D(d).kind == DeclKind::Namespace) look(d.f, d.id);
    }
  };
  go(mod);
}

S Ctx::InNamespace(S ns, std::string_view name, uint8_t meaning) {
  if (!ns) return 0;
  if (syms[ns].mod != kNone || !syms[ns].amb.empty()) return Export(ns, name, meaning);
  const std::vector<DH> ds = syms[ns].d;
  S other = 0;
  for (DH d : ds) {
    const DeclKind k = D(d).kind;
    if (k != DeclKind::Namespace && k != DeclKind::Enum) continue;
    const Info& in = I(d);
    const Atom a = in.Find(name);
    if (!a) continue;
    for (DeclId c : in.Named(d.id & ~kBody, a)) {
      if (k == DeclKind::Namespace && !(in.u->decls[c].flags & (F_Exported | F_Ambient))) continue;
      const S s = SymOf({d.f, c | (d.id & kBody)});
      if (MeaningOf(s) & meaning) return s;
      if (!other) other = s;
    }
    for (uint32_t i = 0; i < in.u->imports.size(); i++) {
      const Import& m = in.u->imports[i];
      if (m.scope == (d.id & ~kBody) && m.alias == a && m.kind == ImportKind::ExportName && m.name)
        if (const S s = Import1(d.f, d.id & kBody, i, meaning)) return s;
    }
  }
  return meaning == mAll ? other : 0;
}

S Ctx::Import1(uint32_t f, bool body, uint32_t i, uint8_t meaning) {
  if (Stop() || Deep()) return 0;
  const uint64_t key = (uint64_t)f << 32 | i | (body ? kBody : 0);
  if (!busyImport_.insert({key, meaning}).second) return 0;
  const Info& in = body ? *files[f].body : *files[f].stub;
  const Unit& u = *in.u;
  const Import& m = u.imports[i];
  const std::string_view spec = u.atoms[m.module];
  S r = 0;
  switch (m.kind) {
    case ImportKind::Named: r = Export(Module(f, spec, m.flags & I_Global), u.atoms[m.name], meaning); break;
    case ImportKind::Default: {
      const S mod = Module(f, spec, false);
      r = Export(mod, "default", meaning);
      if (!r && mod) {
        const S w = Whole(mod);
        if (w != mod || (syms[mod].mod != kNone && files[FileOf(syms[mod].mod)].stub->js)) r = w;
        if (r && !(MeaningOf(r) & meaning)) r = 0;
      }
      break;
    }
    case ImportKind::All: r = Whole(Module(f, spec, m.flags & I_Global)); break;
    case ImportKind::Alias: r = m.type ? TypeName({f, m.type | (body ? kBody : 0)}, meaning) : 0; break;
    case ImportKind::Reexport: {
      const S mod = Module(f, spec, m.flags & I_Global);
      if (m.name) {
        r = Export(mod, u.atoms[m.name], meaning);
        if (!r && u.atoms[m.name] == "default" && mod)
          if (const S w = Whole(mod); w != mod) r = w;
      } else {
        r = in.js ? Whole(mod) : mod;
      }
      break;
    }
    case ImportKind::ExportName: {
      Found x;
      const std::string_view name = u.atoms[m.name];
      DeclId ns = m.scope;
      for (;; ns = u.decls[ns].parent) {
        if (FileScope(f, body, name, meaning, x, ns) || ns == kNone) break;
      }
      r = x.sym;
      if (!r && !x.imp) r = Global(f, name, meaning);
      if (!r && !m.name) r = Whole(ModSym(files[f].id));  // export as namespace X
      break;
    }
    default: break;
  }
  busyImport_.erase({key, meaning});
  return r;
}

// ---------------------------------------------------------------- scopes
// A name at the top of a file, or directly in the namespace `ns`. True: it is there with that meaning.
bool Ctx::FileScope(uint32_t f, bool body, std::string_view name, uint8_t meaning, Found& out, DeclId ns) {
  const Info& in = body ? *files[f].body : *files[f].stub;
  const Unit& u = *in.u;
  const Atom a = in.Find(name);
  if (a) {
    for (DeclId d : in.Named(ns, a)) {
      const Decl& x = u.decls[d];
      if (!x.visible.empty() || ExportOnly(x)) continue;
      const S s = SymOf({f, d | (body ? kBody : 0)});
      if (MeaningOf(s) & meaning) return out = {s, 0}, true;
    }
    for (uint32_t i = 0; i < u.imports.size(); i++) {
      const Import& m = u.imports[i];
      if (m.alias != a || m.scope != ns) continue;
      if (m.kind != ImportKind::Named && m.kind != ImportKind::Default && m.kind != ImportKind::All && m.kind != ImportKind::Alias) continue;
      const S s = Import1(f, body, i, meaning);
      if (s) return out = {s, i + 1}, true;
      out.imp = i + 1;
      if (!Import1(f, body, i, mAll)) return out.sym = 0, true;  // leads nowhere: still what the name means
    }
  }
  if (ns != kNone) {
    const DH h = Canon({f, ns | (body ? kBody : 0)});
    if (!Quoted(I(h), h.id & ~kBody))
      if (const S s = InNamespace(SymOf(h), name, meaning)) return out = {s, 0}, (MeaningOf(s) & meaning) != 0;
  }
  return false;
}

Found Ctx::Lookup(uint32_t f, bool body, std::string_view name, uint32_t pos, uint8_t meaning) {
  Found out;
  if (body && !BodyOf(f)) return out;
  const Info& in = body ? *files[f].body : *files[f].stub;
  const Unit& u = *in.u;
  const uint32_t bit = body ? kBody : 0;
  const Atom a = in.Find(name);
  struct Scope {
    uint32_t len;
    DeclId d;
    int kind;  // 0 a declaration, 1 a namespace
  };
  std::vector<Scope> sc;
  for (DeclId d : in.Locals(a)) {
    const Decl& x = u.decls[d];
    if (x.kind == DeclKind::Label || !(KindMeaning(x.kind) & meaning)) continue;
    if (x.visible.empty()) {  // a type parameter
      if (x.parent == kNone) continue;
      Span s = u.decls[x.parent].span;
      if (in.js && x.nameSpan.pos < s.pos) s = {x.nameSpan.pos > 3000 ? x.nameSpan.pos - 3000 : 0, s.end()}, s.len -= s.pos;
      if (s.has(pos) || s.end() == pos) sc.push_back({s.len, d, 0});
    } else if (x.visible.has(pos) || x.nameSpan.has(pos)) {
      sc.push_back({x.visible.len, d, 0});
    }
  }
  for (DeclId d : in.spaces)
    if (u.decls[d].body.has(pos)) sc.push_back({u.decls[d].body.len, d, 1});
  std::sort(sc.begin(), sc.end(), [](const Scope& x, const Scope& y) { return x.len != y.len ? x.len < y.len : x.d > y.d; });
  for (auto& s : sc) {
    if (s.kind == 0) return {SymOf({f, s.d | bit}), 0};
    if (u.decls[s.d].kind == DeclKind::Enum) {
      if (!(meaning & mValue)) continue;
      if (const S r = InNamespace(SymOf({f, s.d | bit}), name, meaning)) return {r, 0};
    } else if (FileScope(f, body, name, meaning, out, s.d)) {
      return out;
    }
  }
  if (FileScope(f, body, name, meaning, out, kNone)) return out;
  if (const S g = Global(f, name, meaning)) return {g, 0};
  if (out.imp) out.sym = 0;
  return out;
}

S Ctx::TypeName(NH n, uint8_t meaning, uint32_t* import) {
  if (!n || Stop() || Deep()) return 0;
  const Type& t = N(n);
  const std::string_view name = U(n).atoms[t.name];
  switch (t.kind) {
    case TypeKind::Name: {
      const Found x = Lookup(n.f, n.id & kBody, name, t.nameSpan.pos, meaning);
      if (import) *import = x.imp;
      return x.sym;
    }
    case TypeKind::Qualified: {
      const S l = TypeName(Sub(n, t.a), mNamespace);
      return l ? InNamespace(l, name, meaning) : 0;
    }
    case TypeKind::Import: {
      const S m = Module(n.f, name, false);
      return meaning & mNamespace ? m : m ? Whole(m) : 0;
    }
    default: return 0;
  }
}

}  // namespace lang::ts
