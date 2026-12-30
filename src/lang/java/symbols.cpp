// Files, types and members (see binder.h).
#pragma optimize("s", on)
#include "binder.h"
#include <set>

#include "../frontend.h"
#include "lombok.h"

namespace lang {
const Frontend* JavaFrontend();
}

namespace lang::java {

constexpr int kMaxDepth = 60;
constexpr size_t kMaxSupers = 400;

// ---------------------------------------------------------------- indexes
BodyIndex::BodyIndex(std::shared_ptr<const UnitIndex> i) : x(std::move(i)) {
  const Unit& u = *x->unit;
  const size_t n = u.exprs.size();
  parent.assign(n, 0), initOf.assign(n, kNone), returnOf.assign(n, kNone);
  for (ExprId e = 1; e < n; e++) {
    const Expr& q = u.exprs[e];
    if (q.a) parent[q.a] = e;
    if (q.b) parent[q.b] = e;
    if (q.c && q.kind != ExprKind::Binary) parent[q.c] = e;
    for (uint32_t k = 0; k < q.args.count; k++) parent[u.lists[q.args.first + k]] = e;
    if (q.decl != kNone) owner[q.decl] = e;
    if (q.kind == ExprKind::Is && q.args.count) records[q.type] = e;
    if (q.kind == ExprKind::New && q.type) news[q.type] = e;
  }
  for (DeclId d = 0; d < u.decls.size(); d++) {
    if (u.decls[d].init) initOf[u.decls[d].init] = d;
    for (uint32_t k = 0; k < u.decls[d].returns.count; k++) returnOf[u.lists[u.decls[d].returns.first + k]] = d;
  }
}
size_t BodyIndex::Bytes() const { return parent.capacity() * 12 + (owner.size() + records.size() + news.size()) * 48 + sizeof *this; }

namespace {
struct Indexes {
  std::mutex mu;
  std::list<std::shared_ptr<const UnitIndex>> units;  // most recently used first
  std::list<std::shared_ptr<const BodyIndex>> bodies;
  template <class T>
  static size_t Trim(std::list<std::shared_ptr<const T>>& l, size_t max) {
    size_t sum = 0, n = 0;
    for (auto it = l.begin(); it != l.end();) {
      sum += (*it)->Bytes();
      if (n && sum > max) it = l.erase(it);
      else ++it, ++n;
    }
    return sum;
  }
};
Indexes g_indexes;
constexpr size_t kIndexBytes = 3 << 20, kBodyBytes = 1 << 20;
}  // namespace

std::shared_ptr<const UnitIndex> IndexOf(const std::shared_ptr<const Unit>& u) {
  auto& g = g_indexes;
  {
    std::lock_guard l(g.mu);
    for (auto it = g.units.begin(); it != g.units.end(); ++it)
      if ((*it)->unit == u) return g.units.splice(g.units.begin(), g.units, it), g.units.front();
  }
  auto x = std::make_shared<const UnitIndex>(u);
  std::lock_guard l(g.mu);
  g.units.push_front(x);
  Indexes::Trim(g.units, kIndexBytes);
  return x;
}
std::shared_ptr<const BodyIndex> BodyIndexOf(const std::shared_ptr<const Unit>& u) {
  auto& g = g_indexes;
  {
    std::lock_guard l(g.mu);
    for (auto it = g.bodies.begin(); it != g.bodies.end(); ++it)
      if ((*it)->x->unit == u) return g.bodies.splice(g.bodies.begin(), g.bodies, it), g.bodies.front();
  }
  auto x = std::make_shared<const BodyIndex>(IndexOf(u));
  std::lock_guard l(g.mu);
  g.bodies.push_front(x);
  Indexes::Trim(g.bodies, kBodyBytes);
  return x;
}
void DropIndexes() {
  std::lock_guard l(g_indexes.mu);
  g_indexes.units.clear(), g_indexes.bodies.clear();
}
size_t IndexCacheBytes() {
  std::lock_guard l(g_indexes.mu);
  size_t n = 0;
  for (auto& u : g_indexes.units) n += u->Bytes();
  for (auto& u : g_indexes.bodies) n += u->Bytes();
  return n;
}

// ---------------------------------------------------------------- files
namespace {
string Slashed(sv s) {
  string r(s);
  std::replace(r.begin(), r.end(), '.', '/');
  return r;
}
bool TypeKindOf(DeclKind k) { return k == DeclKind::Class || k == DeclKind::Interface || k == DeclKind::Enum || k == DeclKind::Object; }
}  // namespace

Binder::Binder(const Query& q) : ws(*q.ws), cancel_(q.cancel) {
  TyNode n;
  n.unknown = true;
  unknown_ = Intern(n);
  n.sub = 1;
  open_ = Intern(n);
  n = {}, n.kind = TyKind::Null;
  null_ = Intern(n);
  for (uint8_t p = 0; p < 9; p++) n = {}, n.kind = TyKind::Prim, n.sub = p, prims_[p] = Intern(n);
}

Src* Binder::Add(std::unique_ptr<Src> s) {
  s->id = (uint32_t)srcs_.size();
  s->u = s->x->unit.get();
  s->types.assign(s->u->types.size(), nullptr);
  for (const Decl& d : s->u->decls)
    if (d.kind == DeclKind::Namespace && !(d.flags & F_Ambient)) {
      s->package = Slashed(s->u->Str(d.name));
      break;
    } else if (d.parent == kNone && d.kind != DeclKind::Namespace) {
      break;
    }
  srcs_.push_back(std::move(s));
  return srcs_.back().get();
}

bool Binder::Open(FileId file) {
  Parsed p = ws.Bodies(file);
  if (!p) return false;
  const wstring path = ws.PathOf(file);
  auto s = std::make_unique<Src>();
  s->file = file, s->text = p.text;
  LibFile origin;
  string type;
  auto module = std::make_shared<Module>();
  if (OriginOf(path, origin, type)) {
    // a declaration file of a library: what the workspace is compiled with, and in any case this library
    if (!ws.Root().empty()) *module = *ModuleFor(ws.Root(), ws.Root());
    if (std::find(module->libs.begin(), module->libs.end(), origin) == module->libs.end()) module->libs.insert(module->libs.begin(), origin);
    if (module->libs.size() == 1)
      if (const Jdk j = FindJdk(0); !j.home.empty() && !(j.file == origin)) module->libs.push_back(j.file);
    s->jar = Jar::For(origin), s->path = type;
    if (!module_) module_ = module;
  } else if (!module_) {
    module_ = ModuleFor(PathParent(path), ws.Root());
  }
  if (!lib_) lib_ = LibraryFor(module_->libs);
  if (HasLombok(*p.unit)) p.unit = WithConfig(p.unit, *p.text, path, LombokConfigFor(PathParent(path)), cancel_);
  body_ = BodyIndexOf(p.unit);
  s->x = body_->x;
  const bool lib = s->jar != nullptr;
  cur_ = Add(std::move(s));
  asked_ = file;
  byFile_[file] = cur_;
  if (lib) byPath_[type] = cur_;
  wstring dir = Lower(PathParent(path)), pkg = L"\\" + Lower(Widen(cur_->package));
  std::replace(pkg.begin(), pkg.end(), L'/', L'\\');
  srcRoot_ = pkg.size() > 1 && dir.ends_with(pkg) ? dir.substr(0, dir.size() - pkg.size()) : dir;
  return true;
}

bool Binder::Reopen(FileId file) {
  if (byFile_.count(file)) return false;  // (its declarations are known under other names)
  const wstring dir = PathParent(ws.PathOf(file));
  if (IsLibraryFile(dir) || ModuleFor(dir, ws.Root()) != module_) return false;
  exprs_.clear(), calls_.clear(), fns_.clear(), inits_.clear(), log_.clear(), busy_.clear();
  tops_.clear();  // (what is near depends on the file)
  work_ = 0;
  return Open(file);
}

Src* Binder::Load(FileId f) {
  if (auto it = byFile_.find(f); it != byFile_.end()) return it->second;
  Src* r = nullptr;
  if (!Stopped())
    if (auto u = ws.Stub(f)) {
      auto s = std::make_unique<Src>();
      s->file = f;
      if (HasLombok(*u))
        if (const wstring path = ws.PathOf(f); const auto c = LombokConfigFor(PathParent(path)))
          if (const Parsed p = ws.Bodies(f)) u = WithConfig(u, *p.text, path, c, cancel_);
      s->x = IndexOf(u);
      r = Add(std::move(s));
    }
  return byFile_[f] = r;
}

Src* Binder::LoadLibrary(const std::shared_ptr<const Jar>& jar, sv path) {
  auto [it, fresh] = byPath_.try_emplace(string(path), nullptr);
  if (!fresh) return it->second;
  if (Stopped()) return nullptr;
  if (auto x = jar->Read(path)) {
    auto s = std::make_unique<Src>();
    held_ += x->Bytes() + UnitBytes(*x->unit);
    s->jar = jar, s->path = path, s->x = std::move(x);
    it->second = Add(std::move(s));
  }
  return it->second;
}

wstring Binder::LibraryFile(Src& s) { return s.jar ? s.jar->FileFor(s.path) : wstring(); }
FileId Binder::FileOf(Sym s) {
  Src& x = SrcOf(s);
  if (x.file == kNone && x.jar) {
    const wstring p = LibraryFile(x);
    if (!p.empty()) x.file = ws.FileAt(p);
  }
  return x.file;
}

// ---------------------------------------------------------------- symbols
bool Binder::IsType(Sym s) const {
  const Decl& d = D(s);
  return TypeKindOf(d.kind) || (d.kind == DeclKind::EnumMember && !d.body.empty());
}
Sym Binder::Enclosing(Sym s) const {
  for (Sym p = Parent(s); p; p = Parent(p))
    if (IsType(p)) return p;
  return {};
}
Sym Binder::Outermost(Sym s) const {
  for (Sym p = Enclosing(s); p; p = Enclosing(p)) s = p;
  return s;
}
DeclId Binder::DeclAt(const Src& s, uint32_t pos) const {
  const auto& d = s.u->decls;
  const auto& o = s.x->order;
  size_t a = 0, b = o.empty() ? d.size() : o.size();
  while (a < b) {
    const size_t m = (a + b) / 2;
    if (d[o.empty() ? m : o[m]].span.pos <= pos) a = m + 1;
    else b = m;
  }
  if (!a) return kNone;
  DeclId r = o.empty() ? (DeclId)(a - 1) : o[a - 1];
  while (r != kNone && !(pos >= d[r].span.pos && pos <= d[r].span.end())) r = d[r].parent;
  // (behind the last character of one: it belongs to what is around it, but for an unfinished end)
  while (r != kNone && pos == d[r].span.end() && pos < s.u->decls[0].span.end() && d[r].parent != kNone && !d[r].body.empty()) r = d[r].parent;
  return r;
}
bool Binder::Inner(Sym s) const {
  const Decl& d = D(s);
  if (d.kind != DeclKind::Class || d.flags & (F_Static | F_Record | F_Local)) return false;
  const Sym p = Parent(s);
  return p && IsType(p) && D(p).kind != DeclKind::Interface;
}

// How near a file of the workspace is in which `package` is expected, judged by its path.
int Binder::Rank(FileId f, sv package) {
  const wstring dir = Lower(PathParent(ws.PathOf(f)));
  wstring root = dir;
  if (!package.empty()) {
    wstring pkg = L"\\" + Lower(Widen(package));
    std::replace(pkg.begin(), pkg.end(), L'/', L'\\');
    if (!dir.ends_with(pkg)) return -1;
    root.resize(root.size() - pkg.size());
  } else if (cur_->package.empty() && dir != srcRoot_) {
    return -1;
  }
  if (root == srcRoot_) return 0;
  if (module_->dir.empty()) return 1;
  size_t own = PathUnder(root, module_->dir) ? module_->dir.size() + 1 : 0, other = 0;
  for (auto& u : module_->uses)
    if (PathUnder(root, u)) other = std::max(other, u.size() + 1);
  return own > other ? 1 : other ? 2 : 3;
}

void Binder::TopTypes(sv package, sv name, std::vector<Sym>& out) {
  string key(package);
  key += '/', key += name;
  if (auto it = tops_.find(key); it != tops_.end()) {
    out.insert(out.end(), it->second.begin(), it->second.end());
    return;
  }
  std::vector<Sym> r;
  auto in = [&](Src* s) {
    if (!s || s->package != package) return false;
    bool any = false;
    s->x->Named(name, [&](DeclId d) {
      const DeclId p = s->u->decls[d].parent;
      if (TypeKindOf(s->u->decls[d].kind) && (p == kNone || s->u->decls[p].kind == DeclKind::Namespace)) r.push_back({s->id, d}), any = true;
    });
    return any;
  };
  in(cur_);
  int best = r.empty() ? 100 : 0;
  std::vector<DeclRef> refs;
  ws.DeclsNamed(name, JavaFrontend(), refs, 5000);
  struct Cand {
    int rank;
    FileId file;
  };
  std::vector<Cand> cands;
  const wstring stem = Widen(name) + L".java";
  FileId last = kNone;
  for (auto& d : refs) {
    if (d.file == last || d.file == cur_->file) continue;
    last = d.file;
    const int k = Rank(d.file, package);
    if (k >= 0) cands.push_back({k * 2 + (PathName(ws.PathOf(d.file)) == stem ? 0 : 1), d.file});
  }
  std::stable_sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.rank < b.rank; });
  size_t i = 0;
  auto take = [&](int max) {
    int tries = 0;
    for (; i < cands.size() && cands[i].rank <= max && cands[i].rank / 2 <= best && tries < 80 && !Stopped(); i++, tries++)
      if (in(Load(cands[i].file))) best = std::min(best, cands[i].rank / 2);
  };
  take(5);
  if (r.empty()) {
    const string path = package.empty() ? string(name) : key;
    if (const int j = lib_->Find(path); j >= 0) {
      if (Src* s = LoadLibrary(lib_->Jars()[(size_t)j], path)) in(s);
    } else {
      take(7);
      if (r.empty() && !refs.empty()) {  // files that are not in the folder of their package
        int tries = 0;
        last = kNone;
        for (auto& d : refs) {
          if (d.file == last || tries > 40 || Stopped()) continue;
          last = d.file;
          if (Rank(d.file, package) < 0 && ++tries && in(Load(d.file)) && best == 100) break;
        }
      }
    }
  }
  out.insert(out.end(), r.begin(), r.end());
  if (!Stopped()) tops_[key] = std::move(r);
}
Sym Binder::TopType(sv package, sv name) {
  std::vector<Sym> v;
  TopTypes(package, name, v);
  return v.empty() ? Sym{} : v[0];
}

Sym Binder::TypeByPath(sv path) {
  for (size_t cut = path.rfind('/'), end = path.size();;) {
    const sv pkg = cut == sv::npos ? sv() : path.substr(0, cut);
    const size_t from = cut == sv::npos ? 0 : cut + 1;
    if (Sym s = TopType(pkg, path.substr(from, end - from))) {
      for (size_t i = end; i < path.size() && s;) {
        const size_t z = std::min(path.find('/', i + 1), path.size());
        const Ty t = MemberType(Self(s), path.substr(i + 1, z - i - 1));
        s = t && t->kind == TyKind::Class ? t->sym : Sym{};
        i = z;
      }
      if (s) return s;
    }
    if (cut == sv::npos) return {};
    end = cut;
    cut = path.rfind('/', end ? end - 1 : 0);
    if (end == 0) return {};
  }
}

Ty Binder::Known(sv path) {
  auto [it, fresh] = known_.try_emplace(string(path), unknown_);
  if (!fresh) return it->second;
  const Sym s = TypeByPath(path);
  const Ty t = s ? Raw(s) : unknown_;
  return known_[string(path)] = t;
}
bool Binder::Is(Ty t, sv path) {
  if (t->kind != TyKind::Class) return false;
  const Src& s = SrcOf(t->sym);
  const size_t k = path.rfind('/');
  return s.package.size() == k && NameOf(t->sym) == path.substr(k + 1) && path.substr(0, k) == s.package;
}

// ---------------------------------------------------------------- types
Ty Binder::Intern(TyNode n) {
  uint64_t h = (uint64_t)n.kind * 31 + n.sub;
  auto mix = [&](uint64_t v) { h = (h ^ v) * 0x9E3779B97F4A7C15ull, h ^= h >> 29; };
  mix(n.index), mix((uint64_t)n.sym.src << 32 | n.sym.decl);
  for (Ty a : n.args) {
    mix((uint64_t)a);
    n.infer |= a->infer, n.unknown |= a->unknown, n.var |= a->var;
  }
  auto& v = interned_[h];
  for (Ty t : v)
    if (t->kind == n.kind && t->sub == n.sub && t->index == n.index && t->sym == n.sym && t->args == n.args) return t;
  nodes_.push_back(std::move(n));
  v.push_back(&nodes_.back());
  return v.back();
}
Ty Binder::ClassOf(Sym s, std::vector<Ty> args) {
  TyNode n;
  n.kind = TyKind::Class, n.sym = s, n.args = std::move(args);
  return Intern(std::move(n));
}
Ty Binder::ArrayOf(Ty t) {
  TyNode n;
  n.kind = TyKind::Array, n.args = {t->kind == TyKind::Wild ? Upper(t) : t};
  return Intern(std::move(n));
}
Ty Binder::VarOf(Sym s) {
  TyNode n;
  n.kind = TyKind::Var, n.sym = s, n.var = true;
  return Intern(std::move(n));
}
Ty Binder::WildOf(uint8_t bound, Ty t) {
  // a wildcard in the place of a type argument of a wildcard
  while (bound && t->kind == TyKind::Wild) {
    if (t->sub == B_None || (bound == B_Extends && t->sub == B_Super)) bound = B_None;
    else t = t->args[0];
  }
  TyNode n;
  n.kind = TyKind::Wild, n.sub = bound;
  if (bound) n.args = {t};
  return Intern(std::move(n));
}
Ty Binder::InterOf(std::vector<Ty> all) {
  std::vector<Ty> v;
  for (Ty t : all) {
    if (t->kind == TyKind::Inter) {
      for (Ty x : t->args)
        if (std::find(v.begin(), v.end(), x) == v.end()) v.push_back(x);
    } else if (std::find(v.begin(), v.end(), t) == v.end()) {
      v.push_back(t);
    }
  }
  if (v.empty()) return unknown_;
  if (v.size() == 1) return v[0];
  TyNode n;
  n.kind = TyKind::Inter, n.args = std::move(v);
  return Intern(std::move(n));
}

std::vector<Ty> Binder::OwnParams(Sym s) {
  std::vector<Ty> r;
  Children(s, [&](Sym c) {
    if (D(c).kind == DeclKind::TypeParam) r.push_back(VarOf(c));
  });
  return r;
}
const std::vector<Ty>& Binder::Params(Sym cls) {
  if (auto it = params_.find(cls); it != params_.end()) return it->second;
  std::vector<Ty> r;
  if (Inner(cls)) r = Params(Parent(cls));
  const auto own = OwnParams(cls);
  r.insert(r.end(), own.begin(), own.end());
  return params_[cls] = std::move(r);
}
Ty Binder::Self(Sym cls) { return ClassOf(cls, Params(cls)); }

Ty Binder::TypeIn(const Src& s, TypeId t) {
  if (!t || t >= s.types.size()) return unknown_;
  Src& m = *srcs_[s.id];
  if (m.types[t]) return m.types[t];
  if (depth_ > kMaxDepth) return unknown_;
  depth_++;
  const Ty r = Make(s, t);
  depth_--;
  if (!Stopped()) m.types[t] = r;
  return r;
}

Ty Binder::WithArgs(const Src& s, Ty found, const Type& t) {
  if (found->kind != TyKind::Class) return found;
  const size_t all = Params(found->sym).size();
  if (!all) return found;
  std::vector<Ty> args = found->args;
  const size_t own = OwnParams(found->sym).size(), outer = all - own;
  if (!own) return args.size() == all ? found : Raw(found->sym);
  if (!t.args.count) return Raw(found->sym);
  if (args.size() != outer) args.assign(outer, unknown_);
  for (uint32_t k = 0; k < t.args.count && args.size() < all; k++) args.push_back(TypeIn(s, s.u->lists[t.args.first + k]));
  while (args.size() < all) args.push_back(unknown_);
  return ClassOf(found->sym, std::move(args));
}

Binder::Named Binder::TypeOrPackage(const Src& s, TypeId id) {
  const Type& t = s.u->types[id];
  Named r;
  if (t.kind == TypeKind::Name) {
    if (Ty f = t.nameSpan.len ? nullptr : Generated(s, s.u->Str(t.name), t.nameSpan.pos)) return {Meaning::Type, WithArgs(s, f, t), {}};
    if (Ty f = LookupType(s, s.u->Str(t.name), t.nameSpan.pos)) return {Meaning::Type, WithArgs(s, f, t), {}};
    r.kind = Meaning::Package, r.package = s.u->Str(t.name);
    return r;
  }
  if (t.kind != TypeKind::Qualified || !t.a) return {Meaning::Type, TypeIn(s, id), {}};
  if (depth_ > kMaxDepth) return r;
  depth_++;
  const Named a = TypeOrPackage(s, t.a);
  depth_--;
  const sv name = s.u->Str(t.name);
  if (a.kind == Meaning::Package) {
    if (const Sym c = TopType(a.package, name)) return {Meaning::Type, WithArgs(s, Raw(c), t), {}};
    r.kind = Meaning::Package, r.package = a.package + "/" + string(name);
  } else if (a.kind == Meaning::Type && a.type->kind == TyKind::Class) {
    if (Ty f = MemberType(a.type, name, &s)) return {Meaning::Type, WithArgs(s, f, t), {}};
  }
  return r;
}

Ty Binder::Make(const Src& s, TypeId id) {
  const Unit& u = *s.u;
  const Type& t = u.types[id];
  auto list = [&] {
    std::vector<Ty> v;
    for (uint32_t k = 0; k < t.args.count; k++) v.push_back(TypeIn(s, u.lists[t.args.first + k]));
    return v;
  };
  switch (t.kind) {
    case TypeKind::Prim: {
      static constexpr const char* k[] = {"void", "boolean", "byte", "short", "char", "int", "long", "float", "double"};
      for (uint8_t p = 0; p < 9; p++)
        if (u.Str(t.name) == k[p]) return prims_[p];
      return unknown_;
    }
    case TypeKind::Name:
    case TypeKind::Qualified: {
      const Named n = TypeOrPackage(s, id);
      return n.kind == Meaning::Type ? n.type : unknown_;
    }
    case TypeKind::Array: return ArrayOf(TypeIn(s, t.a));
    case TypeKind::Intersection: return InterOf(list());
    case TypeKind::Union: return Lub(list());
    case TypeKind::Other: {
      const sv w = u.Str(t.name);
      if (w.empty() || !t.args.count) return WildOf(B_None, nullptr);
      return WildOf(w == "super" ? B_Super : B_Extends, TypeIn(s, u.lists[t.args.first]));
    }
    default: return unknown_;
  }
}

// A field or a type in `of` or above it. One that cannot be used from `from` hides what is above it, but gives way to
// one from another side (and to none at all when `strict`).
Member Binder::Above(Ty of, const Src* from, bool strict, const std::function<Sym(Sym)>& in) {
  Sym found, hidden;
  std::vector<Sym> seen;
  std::function<void(Sym)> look = [&](Sym c) {
    if (found || seen.size() > kMaxSupers || std::find(seen.begin(), seen.end(), c) != seen.end()) return;
    seen.push_back(c);
    if (const Sym f = in(c)) {
      const uint32_t k = D(f).flags;
      if ((strict && c != seen[0] && k & F_Private) ||
          (from && f.src != from->id && (k & F_Private || (k & F_Internal && SrcOf(f).package != from->package)))) {
        if (!hidden && !strict) hidden = f;
      } else {
        found = f;
      }
      return;
    }
    for (Ty t : std::vector<Ty>(Supers(c))) look(t->sym);
  };
  if (of->kind == TyKind::Class) look(of->sym);
  else
    for (Ty c : std::vector<Ty>(Closure(of)))
      if (c->kind == TyKind::Class) look(c->sym);
  if (!found) found = hidden;
  if (!found) return {};
  const Ty site = AsSuper(of, Parent(found));
  return {found, site ? site : Raw(Parent(found))};
}

Ty Binder::MemberType(Ty of, sv name, const Src* from, bool strict) {
  const Member m = Above(of, from ? from : cur_, strict, [&](Sym c) {
    Sym f;
    const Src& s = SrcOf(c);
    s.x->Named(name, [&](DeclId d) {
      if (s.u->decls[d].parent == c.decl && TypeKindOf(s.u->decls[d].kind) && !f) f = {s.id, d};
    });
    return f;
  });
  return m.sym ? ClassOf(m.sym, Inner(m.sym) ? m.site->args : std::vector<Ty>()) : nullptr;
}

namespace {
// What "import module java.base" (and a file without a class) brings in. The other modules are not read.
constexpr const char* kBasePackages[] = {"java/util", "java/io", "java/util/function", "java/util/stream", "java/nio/file", "java/time", "java/util/concurrent",
                                         "java/math", "java/net", "java/text", "java/util/concurrent/atomic", "java/util/concurrent/locks", "java/util/regex",
                                         "java/nio", "java/nio/charset", "java/nio/channels", "java/nio/file/attribute", "java/time/format", "java/time/temporal",
                                         "java/time/chrono", "java/time/zone", "java/lang/reflect", "java/lang/annotation", "java/lang/invoke", "java/lang/ref",
                                         "java/security", "java/security/spec", "java/security/cert", "java/util/zip", "java/util/jar", "java/util/random",
                                         "java/util/spi", "java/lang/constant", "java/lang/foreign", "java/lang/module", "java/lang/runtime", "javax/crypto",
                                         "javax/crypto/spec", "javax/net", "javax/net/ssl", "java/text/spi", "java/net/spi"};
}  // namespace

Ty Binder::LookupType(const Src& s, sv name, uint32_t pos) {
  if (name.empty()) return nullptr;
  const Unit& u = *s.u;
  const DeclId at = DeclAt(s, pos);
  DeclId own[16];
  size_t n = 0;
  s.x->Named(name, [&](DeclId d) {
    const Decl& c = u.decls[d];
    if (n == 16 || c.flags & F_Generator || (c.kind != DeclKind::TypeParam && !TypeKindOf(c.kind))) return;
    // (the parameters of all methods can have this name: only what is around here)
    if (c.kind == DeclKind::TypeParam ? pos >= u.decls[c.parent].span.pos && pos <= u.decls[c.parent].span.end() : !(c.flags & F_Local) || c.visible.has(pos)) own[n++] = d;
  });
  bool crossed = false, compact = false;  // out of something static: no type parameters any more
  for (DeclId d = at; d != kNone; d = u.decls[d].parent) {
    const Decl& e = u.decls[d];
    if (e.kind == DeclKind::Namespace) break;
    const Sym here{s.id, d};
    const bool type = IsType(here);
    for (size_t i = 0; i < n; i++) {
      const Decl& c = u.decls[own[i]];
      if (c.parent != d) continue;
      if (c.kind == DeclKind::TypeParam) {
        if (!crossed) return VarOf({s.id, own[i]});
      } else if (c.flags & F_Local ? c.visible.has(pos) : false) {
        return ClassOf({s.id, own[i]}, {});
      }
    }
    if (type && !(d == at && pos < e.body.pos)) {
      if (Ty t = MemberType(Self(here), name, &s, true)) return t;
    }
    if ((type || e.kind == DeclKind::Method) && (e.flags & (F_Static | F_Record) || e.kind == DeclKind::Interface || e.kind == DeclKind::Enum)) crossed = true;
    compact |= type && e.flags & F_Implicit;
  }
  for (size_t i = 0; i < n; i++) {
    const Decl& c = u.decls[own[i]];
    if (TypeKindOf(c.kind) && !(c.flags & F_Local) && (c.parent == kNone || u.decls[c.parent].kind == DeclKind::Namespace)) return ClassOf({s.id, own[i]}, {});
  }
  // the imports of single types
  for (const Import& i : u.imports) {
    if ((i.kind != ImportKind::Named && i.kind != ImportKind::Static) || !i.name || u.Str(i.name) != name) continue;
    const string m = Slashed(u.Str(i.module));
    if (i.kind == ImportKind::Named) {
      const Sym t = TypeByPath(m.empty() ? string(name) : m + "/" + string(name));
      return t ? ClassOf(t, {}) : unknown_;  // (it is this one, wherever it may be)
    }
    if (const Sym t = TypeByPath(m))
      if (Ty x = MemberType(Self(t), name, &s)) return ClassOf(x->sym, {});
  }
  if (const Sym t = TopType(s.package, name)) return ClassOf(t, {});
  for (const Import& i : u.imports) {
    if (i.kind == ImportKind::Side && u.Str(i.module) == "java.base") compact = true;
    if ((i.kind != ImportKind::Namespace && i.kind != ImportKind::Static) || i.name) continue;
    const string m = Slashed(u.Str(i.module));
    if (i.kind == ImportKind::Namespace)
      if (const Sym t = TopType(m, name)) return ClassOf(t, {});
    // (the types in a type: a name with a capital letter in it)
    if (i.kind == ImportKind::Static || std::any_of(m.begin(), m.end(), [](char c) { return c >= 'A' && c <= 'Z'; }))
      if (const Sym t = TypeByPath(m))  // (inherited ones only with "static")
        if (Ty x = MemberType(Self(t), name, &s); x && (i.kind == ImportKind::Static || Parent(x->sym) == t)) return ClassOf(x->sym, {});
  }
  if (const Sym t = TopType("java/lang", name)) return ClassOf(t, {});
  if (compact)
    for (const char* p : kBasePackages)
      if (const Sym t = TopType(p, name)) return ClassOf(t, {});
  return nullptr;
}

const std::vector<Ty>& Binder::Supers(Sym cls) {
  static const std::vector<Ty> none;
  uint8_t& st = supersState_[cls];
  if (st == 1) return none;
  if (st) return supers_[cls];
  st = 1;
  const Src& s = SrcOf(cls);
  const Decl& d = D(cls);
  std::vector<Ty> r;
  bool complete = true, missing = false;  // missing: the class it extends
  auto add = [&](Ty t) {
    if (t->kind == TyKind::Class) r.push_back(t);
    else complete = false;
  };
  if (d.kind == DeclKind::Object) {
    ExprId e = 0;
    if (&s == cur_)
      if (auto it = body_->owner.find(cls.decl); it != body_->owner.end()) e = it->second;
    Ty t = e ? TypeIn(s, s.u->exprs[e].type) : unknown_;
    if (e && s.u->exprs[e].op == Op::Other && t->kind == TyKind::Class) {  // new T<>() { }
      const Ty x = Call(e).type;
      if (x && x->kind == TyKind::Class && x->sym == cls && !Call(e).sol.empty()) t = ClassOf(t->sym, Call(e).sol);
    }
    if (e && s.u->exprs[e].a) {  // outer.new T() { }
      const Ty o = TypeOf(s.u->exprs[e].a);
      if (Ty m = MemberType(o, s.u->Str(s.u->types[s.u->exprs[e].type].name))) t = m;
    }
    if (t->kind == TyKind::Class && IsInterface(t->sym)) add(Object());
    add(t);
  } else if (d.kind == DeclKind::EnumMember) {
    add(Self(Parent(cls)));
  } else if (d.kind == DeclKind::Enum) {
    const Ty e = Known("java/lang/Enum");
    add(e->kind == TyKind::Class ? ClassOf(e->sym, {Self(cls)}) : e);
  } else if (d.flags & F_Record) {
    add(Known("java/lang/Record"));
  } else if (d.kind == DeclKind::Class && !d.type) {
    if (!(s.package == "java/lang" && NameOf(cls) == "Object")) add(Object());
  }
  const bool known = complete;
  for (uint32_t k = 0; k < d.bases.count; k++) {
    add(Renew(cls, TypeIn(s, s.u->lists[d.bases.first + k])));
    if (!k && !complete && d.kind == DeclKind::Class && d.type) missing = true;
  }
  missing |= !known;
  if (d.kind == DeclKind::Interface && d.flags & F_Const) add(Known("java/lang/annotation/Annotation"));
  if (Stopped()) return supersState_.erase(cls), none;
  supersState_[cls] = complete ? 2 : missing ? 3 : 4;
  return supers_[cls] = std::move(r);
}

std::vector<Ty> Binder::SupersOf(Ty t) {
  std::vector<Ty> r = Supers(t->sym);
  const auto& p = Params(t->sym);
  if (p.empty() || p == t->args) return r;
  for (Ty& x : r) x = t->args.empty() ? Raw(x->sym) : Subst(x, p, t->args);
  return r;
}

const std::vector<Ty>& Binder::Closure(Ty t) {
  if (auto it = closures_.find(t); it != closures_.end()) return it->second;
  std::vector<Ty> r;
  bool sure = true;
  auto has = [&](Ty x) { return std::any_of(r.begin(), r.end(), [&](Ty y) { return y->sym == x->sym && y->kind == x->kind; }); };
  auto from = [&](Ty c) {
    // the classes first, then the interfaces, the near ones first
    const size_t begin = r.size();
    for (Ty x = c; x && !has(x) && r.size() < kMaxSupers;) {
      r.push_back(x);
      Ty up = nullptr;
      for (Ty y : SupersOf(x))
        if (!IsInterface(y->sym) && !up) up = y;
      const uint8_t st = supersState_[x->sym];
      if (st < 2) sure = false;
      if (IsInterface(x->sym)) break;
      x = up;
    }
    for (size_t i = begin; i < r.size() && r.size() < kMaxSupers; i++) {
      for (Ty y : SupersOf(r[i]))
        if (!has(y)) r.push_back(y);
      if (supersState_[r[i]->sym] < 2) sure = false;
    }
  };
  switch (t->kind) {
    case TyKind::Class:
      from(t);
      break;
    case TyKind::Var:
    case TyKind::Inter: {
      const uint64_t busy = (uint64_t)t;
      if (!busy_.insert(busy).second) {
        sure = false;
        break;
      }
      std::vector<Ty> parts = t->args;
      if (t->kind == TyKind::Var) {
        const Ty b = BoundOf(t->sym);
        parts = b->kind == TyKind::Inter ? b->args : std::vector<Ty>{b};
      }
      for (Ty p : parts) {
        const auto c = Closure(p);
        for (Ty x : c)
          if (!has(x)) r.push_back(x);
      }
      busy_.erase(busy);
      break;
    }
    case TyKind::Wild: r = Closure(Upper(t)); break;
    case TyKind::Array:
      for (const char* p : {"java/lang/Object", "java/lang/Cloneable", "java/io/Serializable"})
        if (const Ty x = Known(p); x->kind == TyKind::Class) r.push_back(x);
      break;
    default: break;
  }
  if (!r.empty() && r[0]->kind == TyKind::Class && IsInterface(r[0]->sym))
    if (const Ty o = Object(); o->kind == TyKind::Class && !has(o)) r.push_back(o);
  for (Ty x : r) Supers(x->sym);  // (so that Complete can tell)
  if (sure && !Stopped()) return closures_[t] = std::move(r);
  temps_.push_back(std::move(r));  // (not final: only for who asked)
  if (temps_.size() > 20000) temps_.pop_front();
  return temps_.back();
}

bool Binder::Complete(Ty t) {
  if (t->kind == TyKind::Unknown) return false;
  if (t->kind == TyKind::Var || t->kind == TyKind::Inter) {
    const Ty b = t->kind == TyKind::Var ? BoundOf(t->sym) : t;
    if (b->unknown) return false;
  }
  const auto& c = Closure(t);
  return std::all_of(c.begin(), c.end(), [&](Ty x) { return supersState_[x->sym] == 2 || t->kind == TyKind::Array; });
}

// Which classes are above it is known, whatever is missing of the interfaces.
bool Binder::ClassKnown(Ty t) {
  if (t->kind != TyKind::Class) return false;
  const auto& c = Closure(t);
  return std::all_of(c.begin(), c.end(), [&](Ty x) { return supersState_[x->sym] == 2 || supersState_[x->sym] == 4 || IsInterface(x->sym); });
}

Ty Binder::AsSuper(Ty t, Sym cls) {
  if (t->kind == TyKind::Class && t->sym == cls) return t;
  for (Ty x : Closure(t))
    if (x->sym == cls && x->kind == TyKind::Class) return x;
  return nullptr;
}

Ty Binder::BoundOf(Sym p) {
  const Decl& d = D(p);
  if (!d.bases.count) return Object();
  const Src& s = SrcOf(p);
  std::vector<Ty> v;
  for (uint32_t k = 0; k < d.bases.count; k++) v.push_back(TypeIn(s, s.u->lists[d.bases.first + k]));
  return Renew(p, InterOf(std::move(v)));
}

Ty Binder::Generated(const Src& s, sv name, uint32_t pos) {
  Ty r = nullptr;
  s.x->Named(name, [&](DeclId d) {
    const Decl& x = s.u->decls[d];
    if (r || !(x.flags & F_Generator) || x.doc.pos != pos) return;
    if (x.kind == DeclKind::TypeParam) r = VarOf({s.id, d});
    else if (x.kind == DeclKind::Class) r = ClassOf({s.id, d}, {});
  });
  return r;
}

Ty Binder::Renew(Sym s, Ty t) {
  if (!t->var || !(D(s).flags & F_Generator)) return t;
  if (D(s).kind == DeclKind::TypeParam) s = Parent(s);
  std::vector<Ty> own = OwnParams(s), from, to;
  if (const Sym p = Parent(s); own.empty() && !IsType(s) && p && IsType(p)) own = OwnParams(p);
  if (own.empty()) return t;
  std::function<void(Ty, int)> look = [&](Ty x, int depth) {
    if (!x->var || depth > 20) return;
    if (x->kind == TyKind::Var && std::find(own.begin(), own.end(), x) == own.end())
      for (Ty o : own)
        if (NameOf(o->sym) == NameOf(x->sym)) {
          from.push_back(x), to.push_back(o);
          break;
        }
    for (Ty a : x->args) look(a, depth + 1);
  };
  look(t, 0);
  return Subst(t, from, to);
}

Sym Binder::SourceOf(Sym s) const {
  Sym r;
  const DeclKind k = D(s).kind;
  if (!(D(s).flags & F_Generator) || !(k == DeclKind::Method || k == DeclKind::Field || k == DeclKind::EnumMember || k == DeclKind::Event)) return r;
  const auto& all = SrcOf(s).u->decls;
  for (DeclId d = 0; d < all.size() && !r; d++)
    if ((all[d].kind == DeclKind::Field || (k == DeclKind::Event && all[d].kind == DeclKind::Method)) && !(all[d].flags & F_Generator) && all[d].nameSpan.pos == D(s).nameSpan.pos) r = {s.src, d};
  return r;
}

bool Binder::IsVal(const Src& s, TypeId id) {
  if (!id) return false;
  const Unit& u = *s.u;
  const Type& t = u.types[id];
  const sv name = u.Str(t.name);
  if ((name != "val" && name != "var") || t.args.count || (t.kind != TypeKind::Name && t.kind != TypeKind::Qualified)) return false;
  auto ours = [&](sv package) { return package == "lombok" || (package == "lombok.experimental" && name == "var"); };
  const Ty c = TypeIn(s, id);
  if (c->kind == TyKind::Class) {
    const Sym p = Parent(c->sym);
    return p && D(p).kind == DeclKind::Namespace && ours(NameOf(p));
  }
  if (c->kind != TyKind::Unknown) return false;
  // lombok.jar is not there: what is written
  if (t.kind == TypeKind::Qualified) {
    const Type& l = u.types[t.a];
    return l.kind == TypeKind::Name ? ours(u.Str(l.name)) : l.kind == TypeKind::Qualified && u.types[l.a].kind == TypeKind::Name && ours(string(u.Str(u.types[l.a].name)) + "." + string(u.Str(l.name)));
  }
  for (const Import& i : u.imports)
    if (i.kind == ImportKind::Named && i.name && u.Str(i.name) == name) return ours(u.Str(i.module));
  return std::any_of(u.imports.begin(), u.imports.end(), [&](const Import& i) { return i.kind == ImportKind::Namespace && ours(u.Str(i.module)); });
}

Ty Binder::Subst(Ty t, const std::vector<Ty>& params, const std::vector<Ty>& args) {
  if (!t->var || params.empty() || depth_ > kMaxDepth) return t;
  if (t->kind == TyKind::Var) {
    for (size_t i = 0; i < params.size() && i < args.size(); i++)
      if (params[i] == t) {
        Ty a = args[i];
        if (a->kind == TyKind::Wild && a->sub == B_None && D(t->sym).bases.count) {
          const Ty b = Erase(BoundOf(t->sym));
          if (!Is(b, "java/lang/Object")) a = WildOf(B_Extends, b);
        }
        return a;
      }
    return t;
  }
  depth_++;
  std::vector<Ty> v = t->args;
  for (Ty& x : v) x = Subst(x, params, args);
  depth_--;
  if (v == t->args) return t;
  if (t->kind == TyKind::Array) return ArrayOf(v[0]);
  if (t->kind == TyKind::Wild) return WildOf(t->sub, v[0]);
  if (t->kind == TyKind::Inter) return InterOf(std::move(v));
  return ClassOf(t->sym, std::move(v));
}

Ty Binder::SubstSite(Ty t, Ty site) {
  if (!site || site->kind != TyKind::Class || !t->var) return t;
  const auto& p = Params(site->sym);
  if (p.empty() || p == site->args) return t;
  return site->args.empty() ? Erase(t) : Subst(t, p, site->args);
}

Ty Binder::Upper(Ty t) {
  for (int k = 0; k < 10 && t->kind == TyKind::Wild; k++) t = t->sub == B_Extends ? t->args[0] : Object();
  return t;
}
Ty Binder::Erase(Ty t) {
  if (depth_ > kMaxDepth) return unknown_;
  switch (t->kind) {
    case TyKind::Class: return t->args.empty() ? t : Raw(t->sym);
    case TyKind::Array: return ArrayOf(Erase(t->args[0]));
    case TyKind::Inter: return Erase(t->args[0]);
    case TyKind::Wild: return Erase(Upper(t));
    case TyKind::Var: {
      depth_++;
      const Ty b = BoundOf(t->sym), r = Erase(b);
      depth_--;
      return r;
    }
    default: return t;
  }
}

namespace {
constexpr const char* kBoxes[] = {"java/lang/Void", "java/lang/Boolean", "java/lang/Byte", "java/lang/Short", "java/lang/Character",
                                  "java/lang/Integer", "java/lang/Long", "java/lang/Float", "java/lang/Double"};
}
Ty Binder::Box(Ty t) { return t->kind == TyKind::Prim ? Known(kBoxes[t->sub]) : t; }
Ty Binder::Unbox(Ty t) {
  if (t->kind == TyKind::Prim) return t;
  if (t->kind == TyKind::Var || t->kind == TyKind::Inter || t->kind == TyKind::Wild) {
    for (Ty c : Closure(t))
      if (const Ty p = c->kind == TyKind::Class ? Unbox(c) : nullptr) return p;
    return nullptr;
  }
  if (t->kind != TyKind::Class || SrcOf(t->sym).package != "java/lang") return nullptr;
  for (uint8_t p = 1; p < 9; p++)
    if (NameOf(t->sym) == sv(kBoxes[p]).substr(10)) return prims_[p];
  return nullptr;
}

Ty Binder::Lub(const std::vector<Ty>& in, int depth) {
  std::vector<Ty> all;
  for (Ty t : in) {
    t = Box(Upper(t));
    if (t->kind == TyKind::Unknown) return unknown_;
    if (t->kind != TyKind::Null && std::find(all.begin(), all.end(), t) == all.end()) all.push_back(t);
  }
  if (all.empty()) return in.empty() ? unknown_ : null_;
  if (all.size() == 1) return all[0];
  for (Ty t : all)
    if (std::all_of(all.begin(), all.end(), [&](Ty x) { return IsSub(x, t); })) return t;
  if (std::all_of(all.begin(), all.end(), [](Ty t) { return t->kind == TyKind::Array && t->args[0]->kind != TyKind::Prim; })) {
    std::vector<Ty> e;
    for (Ty t : all) e.push_back(t->args[0]);
    return ArrayOf(Lub(e, depth + 1));
  }
  // what all have above them, without what is above another of these
  std::vector<Ty> common;
  for (Ty c : Closure(all[0]))
    if (std::all_of(all.begin() + 1, all.end(), [&](Ty x) { return AsSuper(x, c->sym) != nullptr; })) common.push_back(c);
  std::vector<Ty> r;
  for (Ty c : common) {
    if (std::any_of(common.begin(), common.end(), [&](Ty o) { return o != c && AsSuper(o, c->sym) && !AsSuper(c, o->sym); })) continue;
    std::vector<Ty> args = c->args;
    for (size_t i = 0; i < args.size(); i++) {
      std::vector<Ty> each{args[i]};
      for (Ty x : all) {
        const Ty s = AsSuper(x, c->sym);
        if (s && i < s->args.size()) {
          if (std::find(each.begin(), each.end(), s->args[i]) == each.end()) each.push_back(s->args[i]);
        } else {
          each.clear();
          break;
        }
      }
      if (each.empty()) {
        args.clear();
        break;
      }
      if (each.size() == 1) continue;
      const Ty l = depth < 2 ? Lub(each, depth + 1) : Object();
      args[i] = l->unknown || Is(l, "java/lang/Object") ? WildOf(B_None, nullptr) : WildOf(B_Extends, l);
    }
    r.push_back(ClassOf(c->sym, std::move(args)));
    if (r.size() >= 6) break;
  }
  return InterOf(std::move(r));
}

bool Binder::Contains(Ty b, Ty a, int depth) {
  if (loose_ && (b->kind == TyKind::Var || a->kind == TyKind::Var) &&
      (std::find(loose_->begin(), loose_->end(), b) != loose_->end() || std::find(loose_->begin(), loose_->end(), a) != loose_->end()))
    return true;
  if (a == b || a->kind == TyKind::Unknown || b->kind == TyKind::Unknown || a->kind == TyKind::Infer || b->kind == TyKind::Infer || depth > 6) return true;
  if (b->kind == TyKind::Wild) {
    if (b->sub == B_None) return true;
    if (b->sub == B_Extends) return IsSub(Upper(a), b->args[0], depth + 1);
    if (a->kind == TyKind::Wild) return a->sub == B_Super && IsSub(b->args[0], a->args[0], depth + 1);
    return IsSub(b->args[0], a, depth + 1);
  }
  if (a->kind == TyKind::Wild) return false;
  if (a->kind == TyKind::Class && b->kind == TyKind::Class && a->sym == b->sym) {
    for (size_t i = 0; i < a->args.size() && i < b->args.size(); i++)
      if (!Contains(b->args[i], a->args[i], depth + 1)) return false;
    return true;
  }
  if (a->kind == TyKind::Array && b->kind == TyKind::Array) return Contains(b->args[0], a->args[0], depth + 1);
  return false;
}

bool Binder::IsSub(Ty a, Ty b, int depth) {
  if (a == b || a->kind == TyKind::Unknown || b->kind == TyKind::Unknown || a->kind == TyKind::Infer || b->kind == TyKind::Infer || depth > 12) return true;
  if (a->kind == TyKind::Prim || b->kind == TyKind::Prim) return false;
  if (a->kind == TyKind::Null) return true;
  if (b->kind == TyKind::Null) return false;
  if (a->kind == TyKind::Wild) return IsSub(Upper(a), b, depth + 1);
  if (b->kind == TyKind::Wild) return b->sub == B_None || IsSub(a, b->args[0], depth + 1);
  if (b->kind == TyKind::Inter) return std::all_of(b->args.begin(), b->args.end(), [&](Ty x) { return IsSub(a, x, depth + 1); });
  if (loose_ && b->kind == TyKind::Var && std::find(loose_->begin(), loose_->end(), b) != loose_->end()) return IsSub(a, BoundOf(b->sym), depth + 1);
  if (loose_ && a->kind == TyKind::Var && depth && std::find(loose_->begin(), loose_->end(), a) != loose_->end()) return true;  // (something below `b`)
  if (b->kind == TyKind::Var) {
    if (a->kind == TyKind::Inter) return std::find(a->args.begin(), a->args.end(), b) != a->args.end();
    if (a->kind != TyKind::Var) return false;
    const Ty up = BoundOf(a->sym);
    return up->kind == TyKind::Var && IsSub(up, b, depth + 1);
  }
  if (b->kind == TyKind::Array) {
    if (a->kind != TyKind::Array) return (a->kind == TyKind::Inter || a->kind == TyKind::Var) && !Complete(a);
    const Ty x = a->args[0], y = b->args[0];
    return x->kind == TyKind::Prim || y->kind == TyKind::Prim ? x == y : IsSub(x, y, depth + 1);
  }
  if (Is(b, "java/lang/Object")) return true;
  const Ty s = AsSuper(a, b->sym);
  if (!s) return !Complete(a) && (IsInterface(b->sym) || !ClassKnown(a));
  if (s->args.empty() || b->args.empty()) return true;
  for (size_t i = 0; i < s->args.size() && i < b->args.size(); i++)
    if (!Contains(b->args[i], s->args[i], depth + 1)) return false;
  return true;
}

// ---------------------------------------------------------------- members
Member Binder::Field(Ty t, sv name, const Src* inside) {
  return Above(t, inside ? inside : cur_, inside != nullptr, [&](Sym c) {
    // (the implicit field of a record component comes after the constructor's parameter, which is not looked at)
    Sym f;
    const Src& s = SrcOf(c);
    s.x->Named(name, [&](DeclId d) {
      const Decl& x = s.u->decls[d];
      if (!f && x.parent == c.decl && (x.kind == DeclKind::Field || x.kind == DeclKind::EnumMember)) f = {s.id, d};
    });
    return f;
  });
}

const Binder::Sig& Binder::SigOf(Sym m) {
  if (auto it = sigs_.find(m); it != sigs_.end()) return it->second;
  Sig g;
  const Src& s = SrcOf(m);
  Children(m, [&](Sym c) {
    const Decl& d = D(c);
    if (d.kind == DeclKind::TypeParam) g.tparams.push_back(VarOf(c));
    if (d.kind != DeclKind::Param) return;
    g.decls.push_back(c);
    g.params.push_back(Renew(m, TypeIn(s, d.type)));
    g.varargs = (d.flags & F_Rest) != 0;
  });
  const Decl& d = D(m);
  if (d.kind == DeclKind::Constructor && d.flags & F_Partial) {  // compact: the parameters are those of the header
    Children(Parent(m), [&](Sym c) {
      if (D(c).kind == DeclKind::Constructor && D(c).flags & F_Implicit && !(D(c).flags & (F_Partial | F_Generator))) {
        const Sig& h = SigOf(c);
        g.params = h.params, g.decls = h.decls, g.varargs = h.varargs;
      }
    });
  }
  g.ret = d.kind == DeclKind::Constructor ? Self(Parent(m)) : d.kind == DeclKind::Method ? Renew(m, TypeIn(s, d.type)) : IsType(m) ? Self(m) : unknown_;
  return sigs_[m] = std::move(g);
}

void Binder::OwnMethods(Ty c, sv name, std::vector<Member>& out) {
  WrittenMethods(c, name, out);
  for (const Member& m : DelegatesOf(c->sym))
    if (NameOf(m.sym) == name) out.push_back({m.sym, SubstSite(m.site, c), m.via});
}

std::vector<Member> Binder::Delegates(Ty c) {
  std::vector<Member> r;
  if (c->kind == TyKind::Class) r = DelegatesOf(c->sym);
  for (Member& m : r) m.site = SubstSite(m.site, c);
  return r;
}
const std::vector<Member>& Binder::DelegatesOf(Sym cls) {
  auto [it, fresh] = delegates_.try_emplace(cls);
  std::vector<Member>& r = it->second;
  if (!fresh) return r;
  const Src& s = SrcOf(cls);
  const auto& all = s.u->decls;
  std::vector<DeclId> notes;
  for (DeclId d = (DeclId)all.size(); d-- && all[d].flags & F_Generator;)
    if (all[d].kind == DeclKind::Event && all[d].parent == cls.decl) notes.insert(notes.begin(), d);
  if (notes.empty()) return r;
  const Ty self = Self(cls);
  std::unordered_map<sv, std::vector<Member>> had;  // these are not delegated (any more)
  // the public methods of `t` and of everything above it
  auto each = [&](Ty t, const std::function<void(const Member&)>& f) {
    if (t->kind != TyKind::Class) return;
    for (Ty c : std::vector<Ty>(Closure(t))) {
      if (c->kind != TyKind::Class || Is(c, "java/lang/Object")) continue;
      std::unordered_set<sv> names;
      std::vector<Member> v;
      Children(c->sym, [&](Sym m) {
        if (D(m).kind == DeclKind::Method && names.insert(NameOf(m)).second) WrittenMethods(c, NameOf(m), v);
      });
      for (const Member& m : v) {
        if (D(m.sym).flags & (F_Static | F_Private | F_Protected | F_Internal)) continue;
        const sv name = NameOf(m.sym);
        const size_t n = SigOf(m.sym).params.size();
        if (name == "wait" || (n == 1 && (name == "equals" || name == "canEqual"))) continue;
        if (!n && (name == "hashCode" || name == "toString" || name == "getClass" || name == "clone" || name == "finalize" || name == "notify" || name == "notifyAll")) continue;
        auto [h, first] = had.try_emplace(name);
        if (first) WrittenMethods(self, name, h->second);
        if (std::any_of(h->second.begin(), h->second.end(), [&](const Member& o) { return SameParams(o.sym, o.site, m.sym, m.site); })) continue;
        h->second.push_back(m);
        f(m);
      }
    }
  };
  std::vector<Member> found;
  for (int pass = 0; pass < 2; pass++)
    for (DeclId d : notes) {
      const List l = all[d].bases;
      const uint32_t types = all[d].paramIndex;
      if (!pass) {
        for (uint32_t k = types; k < l.count; k++) each(TypeIn(s, s.u->lists[l.first + k]), [](const Member&) {});
        continue;
      }
      auto add = [&](const Member& m) { found.push_back({m.sym, m.site, {s.id, d}}); };
      for (uint32_t k = 0; k < types; k++) each(TypeIn(s, s.u->lists[l.first + k]), add);
      if (!types) each(TypeIn(s, all[d].type), add);
    }
  if (Stopped()) return delegates_.erase(cls), temporary_ = std::move(found);
  return r = std::move(found);
}

void Binder::WrittenMethods(Ty c, sv name, std::vector<Member>& out) {
  const Src& s = SrcOf(c->sym);
  const size_t from = out.size();
  s.x->Named(name, [&](DeclId d) {
    const Decl& x = s.u->decls[d];
    if (x.parent == c->sym.decl && x.kind == DeclKind::Method) out.push_back({{s.id, d}, c});
  });
  // the accessor of a record component that is written out hides the implicit one
  for (size_t i = from; i < out.size();) {
    const Sym m = out[i].sym;
    const bool hidden = D(m).flags & F_Implicit && !(D(m).flags & F_Generator) && std::any_of(out.begin() + (ptrdiff_t)from, out.end(), [&](const Member& o) {
                          return !(D(o.sym).flags & F_Implicit) && SigOf(o.sym).params.empty();
                        });
    if (hidden) out.erase(out.begin() + (ptrdiff_t)i);
    else i++;
  }
}

bool Binder::SameParams(Sym a, Ty siteA, Sym b, Ty siteB) {
  const Sig &x = SigOf(a), &y = SigOf(b);
  if (x.params.size() != y.params.size()) return false;
  // The bound of a type parameter of the method may name one of the class: "<E extends T> E max(E a, E b)"
  auto erased = [&](Sym m, Ty t, Ty site) {
    int dims = 0;
    for (; t->kind == TyKind::Array; t = t->args[0]) dims++;
    for (int n = 0; n < 8 && t->kind == TyKind::Var && Parent(t->sym) == m; n++) {
      t = BoundOf(t->sym);
      if (t->kind == TyKind::Inter) t = t->args[0];
    }
    for (t = Erase(SubstSite(t, site)); dims; dims--) t = ArrayOf(t);
    return t;
  };
  for (size_t i = 0; i < x.params.size(); i++) {
    const Ty p = erased(a, x.params[i], siteA), q = erased(b, y.params[i], siteB);
    if ((p->kind == TyKind::Unknown) != (q->kind == TyKind::Unknown) && i < x.decls.size() && i < y.decls.size()) {
      // of a type that is not there the name says enough
      const Sym u = p->kind == TyKind::Unknown ? x.decls[i] : y.decls[i];
      const Ty k = p->kind == TyKind::Unknown ? q : p;
      const sv n = SrcOf(u).u->Str(SrcOf(u).u->types[D(u).type].name);
      if (k->kind == TyKind::Class && x.params[i]->kind != TyKind::Var && y.params[i]->kind != TyKind::Var && !n.empty() && NameOf(k->sym) != n) return false;
    }
    if (p != q && p->kind != TyKind::Unknown && q->kind != TyKind::Unknown && p != Erase(y.params[i])) return false;
  }
  return true;
}
bool Binder::Overrides(Sym sub, Ty subSite, Sym super, Ty superSite) {
  const uint32_t f = D(super).flags;
  if (f & (F_Private | F_Static) || D(sub).flags & (F_Private | F_Static)) return false;
  if (f & F_Internal && SrcOf(sub).package != SrcOf(super).package) return false;
  return SameParams(sub, subSite, super, superSite);
}

// How long the longest way up from an interface is
int Binder::Height(Sym s, int depth) {
  int h = 0;
  if (depth < 12)
    for (Ty t : std::vector<Ty>(Supers(s))) h = std::max(h, Height(t->sym, depth + 1));
  return h + 1;
}

void Binder::Methods(Ty t, sv name, std::vector<Member>& out) {
  const std::vector<Ty> all = Closure(t);
  std::vector<Member> own;
  std::set<Sym> again;  // what overrides something in a class
  for (size_t i = 0; i < all.size(); i++) {
    if (all[i]->kind != TyKind::Class) continue;
    own.clear();
    OwnMethods(all[i], name, own);
    for (Member& m : own) {
      const uint32_t f = D(m.sym).flags;
      if (i && f & F_Static && IsInterface(m.site->sym)) continue;  // not inherited
      if (i && f & F_Private && t->kind == TyKind::Class) continue;
      bool add = true;
      for (Member& o : out) {
        if (!SameParams(o.sym, o.site, m.sym, m.site)) continue;
        if (o.via || m.via) {  // (it is a method of the class with the @Delegate)
          const Sym a = o.via ? Parent(o.via) : o.site->sym, b = m.via ? Parent(m.via) : m.site->sym;
          if (a == b) continue;
          add = false;
          if (IsInterface(a)) o = m;
          else if (!o.via && !IsInterface(b)) again.insert(o.sym);
          break;
        }
        if (o.site->sym == m.site->sym) continue;  // (broken code: twice in one class)
        add = false;
        if (AsSuper(o.site, m.site->sym)) {
          if (!IsInterface(m.site->sym)) again.insert(o.sym);
        } else if (IsInterface(o.site->sym) && AsSuper(m.site, o.site->sym)) {
          o = m;  // the interface further down
        } else if (IsInterface(m.site->sym) && D(m.sym).body.empty() && (IsInterface(o.site->sym) || D(o.sym).flags & F_Abstract) && !again.count(o.sym)) {
          // from two sides, both without a body: the language leaves it open, the compiler takes the one with less above it
          const int x = IsInterface(o.site->sym) ? Height(o.site->sym) : 99, y = Height(m.site->sym);
          if (x > y || (x == y && std::pair<sv, sv>(SrcOf(o.sym).package, NameOf(o.site->sym)) < std::pair<sv, sv>(SrcOf(m.sym).package, NameOf(m.site->sym)))) o = m;
        }
        break;
      }
      if (add) out.push_back(m);
    }
  }
  // what the compiler adds to an enum, and to an array
  if (t->kind == TyKind::Array && name == "clone") out = {{{}, t}};
  if (name == "values" || name == "valueOf")
    for (Ty c : all)
      if (c->kind == TyKind::Class && D(c->sym).kind == DeclKind::Enum) {
        // (there can be others with these names, that take something else)
        std::erase_if(out, [&](const Member& m) { return SigOf(m.sym).params.size() == (name == "values" ? 0 : 1) && Is(m.site, "java/lang/Enum"); });
        out.insert(out.begin(), {{}, name == "values" ? ArrayOf(c) : c});
        break;
      }
}

void Binder::Constructors(Ty t, std::vector<Member>& out) {
  if (t->kind != TyKind::Class) return;
  Sym implicit, compact;
  std::vector<Sym> made;
  const size_t from = out.size();
  Children(t->sym, [&](Sym c) {
    const Decl& d = D(c);
    if (d.kind != DeclKind::Constructor) return;
    if (d.flags & F_Partial) compact = c;
    else if (d.flags & F_Generator) made.push_back(c);
    else if (d.flags & F_Implicit) implicit = c;
    else out.push_back({c, t});
  });
  if (compact) out.push_back({compact, t});
  else if (implicit && std::none_of(out.begin() + (ptrdiff_t)from, out.end(), [&](const Member& m) { return SameParams(m.sym, t, implicit, t); })) out.push_back({implicit, t});
  for (Sym c : made)  // (broken code: one like it is there)
    if (std::none_of(out.begin() + (ptrdiff_t)from, out.end(), [&](const Member& m) { return SameParams(m.sym, t, c, t); })) out.push_back({c, t});
  if (out.size() == from) out.push_back({t->sym, t});
}

bool Binder::Accessible(const Member& m) {
  if (!m.sym) return true;
  const uint32_t f = D(m.sym).flags;
  if (!(f & (F_Private | F_Internal | F_Protected))) return true;
  if (f & F_Private) return m.sym.src == cur_->id;
  if (SrcOf(m.sym).package == cur_->package) return true;
  return (f & F_Protected) != 0;
}

Ty Binder::DeclType(Sym s) {
  const Decl& d = D(s);
  switch (d.kind) {
    case DeclKind::EnumMember: return Self(Parent(s));
    case DeclKind::TypeParam: return VarOf(s);
    case DeclKind::Class:
    case DeclKind::Interface:
    case DeclKind::Enum:
    case DeclKind::Object: return Self(s);
    case DeclKind::Method:
    case DeclKind::Constructor: return SigOf(s).ret;
    case DeclKind::Field:
    case DeclKind::Local:
    case DeclKind::Param: return d.type && !(d.init && d.kind == DeclKind::Local && IsVal(SrcOf(s), d.type)) ? TypeIn(SrcOf(s), d.type) : InitType(s);
    default: return unknown_;
  }
}
Ty Binder::FieldType(const Member& m) {
  const Ty t = DeclType(m.sym);
  return Upper(D(m.sym).flags & F_Static || !m.site ? t : SubstSite(t, m.site));
}

Fn Binder::FunctionOf(Ty t) {
  Fn r;
  if (t && t->kind == TyKind::Wild) t = Upper(t);
  if (t && t->kind == TyKind::Inter) {
    for (Ty x : t->args)
      if ((r = FunctionOf(x)).ok) return r;
    return r;
  }
  if (!t || t->kind != TyKind::Class || !IsInterface(t->sym)) return r;
  auto it = functions_.find(t->sym);
  if (it == functions_.end()) {
    Fn f;
    const Ty self = Self(t->sym);
    const std::vector<Ty> all = Closure(self);
    std::unordered_set<sv> names;
    std::vector<Member> v, found, obj;
    for (Ty c : all) {
      if (!IsInterface(c->sym)) continue;
      Children(c->sym, [&](Sym m) {
        const Decl& d = D(m);
        if (d.kind != DeclKind::Method || d.flags & (F_Static | F_Virtual | F_Private) || !d.body.empty()) return;
        if (!names.insert(NameOf(m)).second) return;
        v.clear(), obj.clear();
        Methods(self, NameOf(m), v);
        Methods(Object(), NameOf(m), obj);
        for (Member& x : v) {
          const Decl& y = D(x.sym);
          if (!IsInterface(x.site->sym) || y.flags & (F_Static | F_Virtual | F_Private) || !y.body.empty()) continue;
          if (std::any_of(obj.begin(), obj.end(), [&](Member& o) { return SameParams(x.sym, x.site, o.sym, o.site) && !(D(o.sym).flags & F_Protected); })) continue;
          found.push_back(x);
        }
      });
    }
    if (found.size() == 1) {
      const Sig& g = SigOf(found[0].sym);
      f.ok = true, f.method = found[0];
      for (Ty p : g.params) f.params.push_back(SubstSite(p, found[0].site));
      f.ret = SubstSite(g.ret, found[0].site);
    }
    it = functions_.emplace(t->sym, std::move(f)).first;
  }
  r = it->second;
  if (!r.ok) return r;
  const auto& p = Params(t->sym);
  if (p.empty()) return r;
  Ty site = t;
  if (!t->args.empty()) {
    std::vector<Ty> args = t->args;
    for (size_t i = 0; i < args.size(); i++)
      if (args[i]->kind == TyKind::Wild) args[i] = args[i]->sub ? args[i]->args[0] : i < p.size() ? Erase(p[i]) : Object();
    site = ClassOf(t->sym, std::move(args));
  }
  for (Ty& x : r.params) x = SubstSite(x, site);
  r.ret = SubstSite(r.ret, site);
  r.method.site = AsSuper(site, r.method.site->sym);
  if (!r.method.site) r.method.site = it->second.method.site;
  return r;
}

Key KeyOf(Binder& b, Sym s) {
  const Src& x = b.SrcOf(s);
  const Decl& d = b.D(s);
  Key k;
  k.file = x.jar ? 1ull << 63 | std::hash<string>()(x.path) >> 1 ^ x.jar->Stamp() : x.file;
  k.pos = d.nameSpan.empty() ? d.span.pos : d.nameSpan.pos, k.kind = d.kind;
  if (d.flags & F_Generator) {
    uint32_t n = 1;
    b.Children(s, [&](Sym c) { n += b.D(c).kind == DeclKind::Param; });
    const Sym p = b.Parent(s);
    k.made = (HashName(b.NameOf(s)) * 31 + n) * 31 + (p && b.IsType(p) ? HashName(b.NameOf(p)) : 0) | 1;
  }
  return k;
}

}  // namespace lang::java
