// The Binder's view of files and packages, and what a plain name means at a place.
#pragma optimize("s", on)
#include "binder.h"

namespace lang::go {

bool IsExported(sv name) {
  if (name.empty()) return false;
  const unsigned char c = (unsigned char)name[0];
  if (c < 0x80) return c >= 'A' && c <= 'Z';
  const wstring w = Widen(name.substr(0, c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2));
  return w.size() == 1 && IsCharUpperW(w[0]);
}
bool IsTypeKind(DeclKind k) { return k == DeclKind::Struct || k == DeclKind::Interface || k == DeclKind::TypeAlias || k == DeclKind::TypeParam; }
bool IsConst(const Decl& d) { return d.flags & F_Const; }

namespace {
// The predeclared types that are more than a name. (builtin.go, which the user gets to see, is only documentation.)
constexpr sv kUniverse = "package builtin\ntype error interface { Error() string }\ntype comparable interface { }\ntype any = interface { }\n";

// Hands out the constraint of a file: the line, and whether it uses cgo.
Context OwnContext(const Src& s, const wstring& root) {
  const Unit& u = *s.stub.u;
  Context c = ContextFor(PathName(s.path), !u.decls.empty() && u.decls[0].type ? u.Str(u.types[u.decls[0].type].name) : sv(), root);
  for (auto& im : u.imports)
    if (u.Str(im.module) == "C") c.cgo = true;
  return c;
}
bool FitsIn(const Src& s, const Context& c) {
  const Unit& u = *s.stub.u;
  for (auto& im : u.imports)
    if (u.Str(im.module) == "C" && !c.cgo) return false;
  return NameFits(c, PathName(s.path)) && ConstraintFits(c, !u.decls.empty() && u.decls[0].type ? u.Str(u.types[u.decls[0].type].name) : sv());
}
}  // namespace

Binder::Binder(const Workspace& ws, FileId file, const std::atomic<bool>* cancel, const Context* prefer) : ws_(ws), cancel_(cancel) {
  tys_.emplace_back();
  unknown_ = &tys_[0];
  for (int b = 0; b < B_Count; b++) {
    Ty t;
    t.k = TK::Basic, t.b = (uint8_t)b;
    basic_[b] = Make(std::move(t));
  }
  Ty t = *basic_[B_Uint8];
  t.len = 1, byte_ = Make(t);
  t.b = B_Int32, rune_ = Make(t);
  MakeUniverse();
  asked_ = Load(file);
  if (!asked_) return;
  build_ = BuildFor(asked_->dir, ws.Root());
  if (prefer && FitsIn(*asked_, *prefer)) ctx_ = *prefer;
  else ctx_ = OwnContext(*asked_, build_->goroot);
}

bool Binder::Move(FileId file, const Context& prefer) {
  Src* s = Load(file);
  if (!s || s->test || asked_->test) return false;  // (tests see more of their package)
  if ((FitsIn(*s, prefer) ? prefer : OwnContext(*s, build_->goroot)).Key() != ctx_.Key() || BuildFor(s->dir, ws_.Root()) != build_) return false;
  asked_ = s;
  return true;
}

// ---------------------------------------------------------------- files
Src* Binder::New(FileId f, const wstring& path, std::shared_ptr<const Unit> u) {
  Src& s = src_.emplace_back();
  s.id = f, s.path = path, s.dir = PathParent(path), s.unit = std::move(u);
  s.test = path.size() > 8 && path.ends_with(L"_test.go");
  s.stub.src = s.full.src = &s;
  s.stub.u = s.unit.get();
  s.full.full = true;
  return &s;
}

void Binder::MakeUniverse() {
  static const std::shared_ptr<const Unit> unit = [] {
    auto u = std::make_shared<Unit>();
    GoFrontend()->Parse(kUniverse, {}, *u);
    return u;
  }();
  universe_ = New(kNone, L"builtin.go", unit);
  for (DeclId d = 1; d < unit->decls.size(); d++)
    if (unit->decls[d].parent == 0) universeAt_[string(unit->Str(unit->decls[d].name))] = {&universe_->stub, d};
}

Src* Binder::Load(FileId f) {
  if (f == kNone) return nullptr;
  auto [it, fresh] = srcs_.try_emplace(f, nullptr);
  if (!fresh) return it->second;
  auto u = ws_.Stub(f);
  if (!u || u->decls.empty() || u->decls[0].kind != DeclKind::Namespace) return nullptr;
  return srcs_[f] = New(f, ws_.PathOf(f), std::move(u));
}

const View* Binder::Full(Src* s) {
  if (s->full.u) return &s->full;
  if (s->noFull || s->id == kNone) return nullptr;
  s->noFull = true;
  s->parsed = ws_.Bodies(s->id);
  if (!s->parsed) return nullptr;
  const Unit &a = *s->stub.u, &b = *s->parsed.unit;
  s->up.assign(b.decls.size(), kNone), s->down.assign(a.decls.size(), kNone);
  DeclId i = 0;
  for (DeclId j = 0; j < b.decls.size() && i < a.decls.size(); j++) {
    const Decl &x = a.decls[i], &y = b.decls[j];
    if (x.kind == y.kind && x.span.pos == y.span.pos && x.nameSpan.pos == y.nameSpan.pos && x.nameSpan.len == y.nameSpan.len && x.name + 1 > 0 && a.Str(x.name) == b.Str(y.name))
      s->up[j] = i, s->down[i] = j, i++;
  }
  if (i < a.decls.size()) return nullptr;  // (the text changed in between)
  s->full.u = s->parsed.unit.get();
  return &s->full;
}

Sym Binder::Canon(Sym s) {
  if (!s || !s.v->full) return s;
  Src* f = s.v->src;
  if (f->up[s.d] != kNone) return {&f->stub, f->up[s.d]};
  return s;
}

Sym Binder::InFull(Sym s) {
  if (!s || s.v->full) return s;
  const View* v = Full(s.v->src);
  return v ? Sym{v, s.v->src->down[s.d]} : Sym{};
}

// ---------------------------------------------------------------- packages
Pkg* Binder::PkgAt(const wstring& dir, bool tests) {
  const string name = PackageName(dir, !PathUnder(dir, ws_.Root()));
  Pkg*& p = pkgs_[Narrow(Lower(dir)) + (tests ? "|t|" : "|") + name];
  if (p) return p;
  p = &pkg_.emplace_back();
  p->dir = dir, p->name = name, p->tests = tests;
  p->table = TableFor({&ws_, dir, &ctx_, false, tests, false, cancel_});
  if (p->table) p->srcs.resize(p->table->files.size());
  return p;
}

Pkg* Binder::PkgOf(Src* s) {
  if (s->pkg) return s->pkg;
  if (s->id == kNone) {
    s->pkg = &pkg_.emplace_back();
    s->pkg->table = std::make_shared<Table>();
    return s->pkg;
  }
  const string name(s->Package());
  // The tests see what is only there for tests, in the package itself too.
  const bool tests = s->test || (asked_ && asked_->test && IEq(asked_->dir, s->dir));
  Pkg*& p = pkgs_[Narrow(Lower(s->dir)) + (tests ? "|t|" : "|") + name];
  if (!p) {
    p = &pkg_.emplace_back();
    p->dir = s->dir, p->name = name, p->tests = tests;
    p->table = TableFor({&ws_, s->dir, &ctx_, false, tests, false, cancel_});
    if (p->table) p->srcs.resize(p->table->files.size());
  }
  return s->pkg = p;
}

Src* Binder::SrcAt(Pkg& p, uint32_t file) {
  Src*& s = p.srcs[file];
  if (!s) s = Load(ws_.FileAt(PathJoin(p.dir, p.table->files[file].at.name)));
  return s;
}

Sym Binder::SymOf(Pkg& p, const Row& r) {
  Src* s = SrcAt(p, r.file);
  if (!s || r.decl >= s->stub.u->decls.size()) return {};
  const Sym y{&s->stub, r.decl};
  return y.D().kind == r.kind && y.Name() == p.table->Str(r.name) ? y : Sym{};  // (else the file changed just now)
}

const string& Binder::PathOf(Pkg& p) {
  if (!p.path) p.path = build_ ? build_->PathOf(p.dir) : string();
  return *p.path;
}

void Binder::InPackage(Pkg& p, sv name, Src* own, std::vector<Sym>& out, bool elsewhere) {
  if (!p.table || name.empty() || name == "_") return;
  const size_t base = out.size();
  auto look = [&](const Table& t, bool any) {
    auto [a, b] = t.Find({}, name);
    for (; a != b; a++) {
      const Table::File& f = t.files[a->file];
      if (f.package != p.name || (!any && !f.fits)) continue;
      Sym s;
      if (any) {
        Src* src = Load(ws_.FileAt(PathJoin(p.dir, f.at.name)));
        if (src && a->decl < src->stub.u->decls.size()) s = {&src->stub, a->decl};
        if (s && s.Name() != name) s = {};
      } else {
        s = SymOf(p, *a);
      }
      if (s) out.push_back(s);
    }
  };
  look(*p.table, false);
  if (out.size() == base && p.table->files.size() > 64 && PathUnder(p.dir, ws_.Root())) {
    // A folder too large to be compared with every document every time: is the name in one that was changed?
    std::vector<DeclRef> refs;
    ws_.DeclsNamed(name, GoFrontend(), refs, 2000);
    for (auto& r : refs)
      if (IEq(PathParent(ws_.PathOf(r.file)), p.dir)) {
        if (auto t = TableFor({&ws_, p.dir, &ctx_, false, p.tests, true, cancel_})) p.table = t, p.srcs.assign(t->files.size(), nullptr);
        look(*p.table, false);
        break;
      }
  }
  if (out.size() == base && elsewhere) {  // only in files for other systems
    if (!p.all) p.all = TableFor({&ws_, p.dir, &ctx_, true, p.tests, false, cancel_});
    if (p.all) look(*p.all, true);
  }
  if (out.size() - base > 1 && own)  // several programs in one folder
    for (size_t i = base; i < out.size(); i++)
      if (out[i].v->src == own) {
        const Sym s = out[i];
        out.resize(base), out.push_back(s);
        break;
      }
}

Pkg* Binder::Imported(const View* v, uint32_t import) {
  const Unit& u = *v->u;
  auto [it, fresh] = imported_.try_emplace((uint64_t)v->src->id << 32 | u.imports[import].moduleSpan.pos, nullptr);
  if (!fresh) return it->second;
  Src* s = v->src;
  const sv module = u.Str(u.imports[import].module);
  const wstring dir = build_->Resolve(module, s->dir);
  if (dir.empty()) return nullptr;
  return imported_[(uint64_t)s->id << 32 | u.imports[import].moduleSpan.pos] = PkgAt(dir, asked_->test && s->test && IEq(dir, asked_->dir));
}

string Binder::ImportName(const View* v, uint32_t import) {
  const Import& im = v->u->imports[import];
  if (im.kind == ImportKind::Side || im.kind == ImportKind::Namespace) return {};
  if (im.alias) return string(v->u->Str(im.alias));
  if (Pkg* p = Imported(v, import); p && !p->name.empty()) return p->name;
  // not here: the last part of the path, without the version
  string n(v->u->Str(im.module));
  auto last = [&] {
    const size_t i = n.rfind('/');
    return i == string::npos ? n : n.substr(i + 1);
  };
  string l = last();
  if (l.size() > 1 && l[0] == 'v' && l.find_first_not_of("0123456789", 1) == string::npos && n.size() > l.size()) n.resize(n.size() - l.size() - 1), l = last();
  if (const size_t dot = l.find(".v"); dot != string::npos) l.resize(dot);
  if (l.starts_with("go-")) l.erase(0, 3);
  return l;
}

// ---------------------------------------------------------------- names
Sym Binder::Universe(sv name) {
  if (!triedBuiltin_) {
    triedBuiltin_ = true;
    if (!build_->goroot.empty()) builtin_ = PkgAt(PathJoin(build_->goroot, L"src\\builtin"), false);
  }
  std::vector<Sym> s;
  if (builtin_) InPackage(*builtin_, name, nullptr, s);
  return s.empty() ? Sym{} : s[0];
}

Sym Binder::ShownFor(Sym s) {
  if (!FromUniverse(s)) return s;
  const Decl& d = s.D();
  if (d.parent == 0) return Universe(s.Name());
  const Sym owner = Universe(Sym{s.v, d.parent}.Name());
  if (!owner) return {};
  std::vector<Sym> c;
  Children(owner, c);
  for (Sym x : c)
    if (x.Name() == s.Name()) return x;
  return {};
}

Sym Binder::LocalAt(const View* v, Atom name, uint32_t pos, bool label) {
  if (!name) return {};
  if (!v->sorted) {
    v->sorted = true;
    for (DeclId d = 0; d < v->u->decls.size(); d++) {
      const Decl& x = v->u->decls[d];
      if (x.flags & F_Local && x.name && !x.visible.empty()) v->locals.push_back({x.name, d});
    }
    std::sort(v->locals.begin(), v->locals.end());
  }
  DeclId best = kNone;
  for (auto it = std::lower_bound(v->locals.begin(), v->locals.end(), std::pair<Atom, DeclId>{name, 0}); it != v->locals.end() && it->first == name; ++it) {
    const Decl& x = v->u->decls[it->second];
    if ((x.kind == DeclKind::Label) != label || !x.visible.has(pos)) continue;
    if (x.kind == DeclKind::Param && x.parent != kNone && v->u->decls[x.parent].body.empty()) continue;  // (seen by nobody)
    if (best == kNone || x.visible.pos >= v->u->decls[best].visible.pos) best = it->second;
  }
  return best == kNone ? Sym{} : Sym{v, best};
}

Val Binder::Many(std::vector<Sym> s) {
  if (s.empty()) return {};
  if (s.size() == 1) return ValOf(s[0]);
  Val v;
  v.k = VK::Value, v.t = unknown_, v.many = std::move(s);
  return v;
}

Val Binder::NameAt(const View* v, sv name, Atom atom, uint32_t pos) {
  if (name.empty() || name == "_") return {};
  if (v->src->c) return CType(v, name);
  if (Sym s = LocalAt(v, atom, pos)) return ValOf(s);
  Src* src = v->src;
  std::vector<Sym> found;
  if (src->id != kNone) {
    Pkg& p = *PkgOf(src);
    InPackage(p, name, src, found, false);
    if (!found.empty()) return Many(std::move(found));
    // imports: those that look like it first, so that the others need not be opened
    const auto& im = v->u->imports;
    auto isIt = [&](uint32_t i) { return ImportName(v, i) == name; };
    Val r;
    r.k = VK::Package;
    for (int round = 0; round < 2; round++)
      for (uint32_t i = 0; i < im.size(); i++) {
        const bool like = im[i].alias || v->u->Str(im[i].module).find(name) != sv::npos;
        if (like == (round == 0) && isIt(i)) return r.import = i, r;
      }
    for (uint32_t i = 0; i < im.size(); i++)
      if (im[i].kind == ImportKind::Namespace && IsExported(name))
        if (Pkg* q = Imported(v, i)) InPackage(*q, name, nullptr, found);
    if (!found.empty()) return Many(std::move(found));
  }
  // the universe
  static constexpr struct {
    sv name;
    Basic b;
  } kTypes[] = {{"bool", B_Bool}, {"int", B_Int}, {"int8", B_Int8}, {"int16", B_Int16}, {"int32", B_Int32}, {"int64", B_Int64}, {"uint", B_Uint},
                {"uint8", B_Uint8}, {"uint16", B_Uint16}, {"uint32", B_Uint32}, {"uint64", B_Uint64}, {"uintptr", B_Uintptr}, {"float32", B_Float32},
                {"float64", B_Float64}, {"complex64", B_Complex64}, {"complex128", B_Complex128}, {"string", B_String}};
  Val r;
  if (name == "byte" || name == "rune") return r.k = VK::Type, r.t = name == "byte" ? byte_ : rune_, r;
  for (auto& t : kTypes)
    if (t.name == name) return r.k = VK::Type, r.t = BasicTy(t.b), r;
  if (auto it = universeAt_.find(string(name)); it != universeAt_.end()) return ValOf(it->second);
  r.k = VK::Value, r.constant = true;
  if (name == "true" || name == "false") return r.t = BasicTy(B_UBool), r;
  if (name == "nil") return r.t = BasicTy(B_UNil), r;
  if (name == "iota") return r.t = BasicTy(B_UInt), r;
  for (const char* b : {"append", "cap", "clear", "close", "complex", "copy", "delete", "imag", "len", "make", "max", "min", "new", "panic", "print", "println", "real", "recover"})
    if (name == b) return r.k = VK::Builtin, r.constant = false, r;
  if (src->id != kNone) InPackage(*PkgOf(src), name, src, found);
  return Many(std::move(found));
}

Val Binder::BindImport(const View* v, uint32_t import) {
  Val r;
  r.k = VK::Package, r.import = import;
  return r;
}

Sym Binder::Method(Sym type, sv name) {
  Pkg& p = *PkgOf(type.v->src);
  if (!p.table || type.D().parent != 0) return {};
  auto [a, b] = p.table->Find(type.Name(), name);
  Sym first;
  for (; a != b; a++) {
    if (!In(p, p.table->files[a->file])) continue;
    const Sym s = SymOf(p, *a);
    if (s && (!first || s.v->src == type.v->src)) first = s;
  }
  if (!first)
    for (auto& [alias, to] : Aliases(p)) {
      if (!(to == type)) continue;
      auto [x, y] = p.table->Find(alias, name);
      for (; x != y && !first; x++)
        if (In(p, p.table->files[x->file])) first = SymOf(p, *x);
    }
  return first;
}

const std::vector<std::pair<string, Sym>>& Binder::Aliases(Pkg& p) {
  if (p.aliases) return *p.aliases;
  p.aliases.emplace();
  std::vector<std::pair<string, Sym>> all;
  const Table& t = *p.table;
  for (auto& r : t.rows) {
    if (r.recv) break;
    if (!r.alias || !In(p, t.files[r.file])) continue;
    if (auto [a, b] = t.Find(t.Str(r.name), {}); a == b) continue;
    const Sym s = SymOf(p, r);
    if (const Ty* to = s ? SymType(s) : unknown_; to->k == TK::Named) all.push_back({string(t.Str(r.name)), to->sym});
  }
  return *(p.aliases = std::move(all));
}

void Binder::Methods(Sym type, std::vector<Sym>& out) {
  Pkg& p = *PkgOf(type.v->src);
  if (!p.table || type.D().parent != 0) return;
  auto [a, b] = p.table->Find(type.Name(), {});
  sv last;
  for (; a != b; a++) {
    if (!In(p, p.table->files[a->file]) || p.table->Str(a->name) == "_") continue;
    if (const Sym s = SymOf(p, *a); s && s.Name() != last) out.push_back(s), last = s.Name();
  }
  for (auto& [alias, to] : Aliases(p)) {
    if (!(to == type)) continue;
    auto [x, y] = p.table->Find(alias, {});
    for (; x != y; x++)
      if (const Sym s = In(p, p.table->files[x->file]) ? SymOf(p, *x) : Sym{}) out.push_back(s);
  }
}

}  // namespace lang::go
