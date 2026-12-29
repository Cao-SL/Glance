// Python resolver: tables over Units, and the caches (see info.h).
#include "info.h"

#include "../core/workspace.h"

#include <list>

namespace lang {
const Frontend* PythonFrontend();
}

namespace lang::py {

// One sort for all of them: by a number, and what is equal stays as it was.
using Keyed = std::vector<std::pair<uint64_t, uint32_t>>;
static void Sort(Keyed& k) {
  if (!std::is_sorted(k.begin(), k.end())) std::sort(k.begin(), k.end());
}
template <class V, class F> static void SortBy(std::vector<V>& v, F&& key) {
  Keyed k(v.size());
  for (uint32_t i = 0; i < k.size(); i++) k[i] = {key(v[i]), i};
  Sort(k);
  std::vector<V> r(v.size());
  for (size_t i = 0; i < k.size(); i++) r[i] = v[k[i].second];
  v = std::move(r);
}

Info::Info(std::shared_ptr<const Unit> unit, const wstring& p) : u(std::move(unit)), path(p) {
  pyi = p.ends_with(L".pyi");
  package = PathName(p).starts_with(L"__init__.");
  const auto& ds = u->decls;
  const size_t n = ds.size();
  auto up = [&](DeclId d) { return ds[d].parent == kNone ? n : (size_t)ds[d].parent; };
  kidAt.assign(n + 2, 0);
  for (DeclId d = 0; d < n; d++) kidAt[up(d) + 1]++;
  for (size_t i = 1; i < kidAt.size(); i++) kidAt[i] += kidAt[i - 1];
  kids.resize(n);
  std::vector<uint32_t> at(kidAt.begin(), kidAt.end() - 1);
  for (DeclId d = 0; d < n; d++) kids[at[up(d)]++] = d;
  named.reserve(n);
  for (DeclId d = 0; d < n; d++) {
    if (ds[d].name) named.push_back(d);
    if (ds[d].body.len && (ds[d].kind == DeclKind::Class || ds[d].kind == DeclKind::Function || ds[d].kind == DeclKind::Method || ds[d].kind == DeclKind::Property)) scopes.push_back(d);
  }
  SortBy(named, [&](DeclId a) { return (uint64_t)up(a) << 32 | ds[a].name; });
  SortBy(scopes, [&](DeclId a) { return ds[a].body.pos; });
  atoms.resize(u->atoms.size());
  for (Atom a = 0; a < atoms.size(); a++) atoms[a] = a;
  std::sort(atoms.begin(), atoms.end(), [&](Atom a, Atom b) { return u->atoms[a] < u->atoms[b]; });
  importIn.assign(u->imports.size(), kNone);
  bool open = false;
  for (uint32_t i = 0; i < u->imports.size(); i++) {
    const Import& m = u->imports[i];
    if (m.kind == ImportKind::ExportName) {
      if (m.name || m.module) all.push_back(i);
      else open = true;
      continue;
    }
    importIn[i] = ScopeAt(m.span.pos);
    if (m.kind == ImportKind::Namespace) stars.push_back(i);
    else if (m.alias) imports.push_back(i);
  }
  if (open && !all.empty()) all.push_back(kNone);
  SortBy(imports, [&](uint32_t i) { return (uint64_t)importIn[i] << 32 | u->imports[i].alias; });
}

Atom Info::Find(std::string_view s) const {
  auto it = std::lower_bound(atoms.begin(), atoms.end(), s, [&](Atom a, std::string_view v) { return u->atoms[a] < v; });
  return it != atoms.end() && u->atoms[*it] == s ? *it : 0;
}

Range Info::Named(DeclId parent, Atom name) const {
  if (!name) return {};
  auto key = [&](DeclId d) { return std::pair<uint32_t, Atom>(u->decls[d].parent, u->decls[d].name); };  // (kNone is the largest)
  const std::pair<uint32_t, Atom> k(parent, name);
  auto b = std::lower_bound(named.begin(), named.end(), k, [&](DeclId d, const auto& v) { return key(d) < v; });
  auto e = b;
  while (e != named.end() && key(*e) == k) ++e;
  return {named.data() + (b - named.begin()), named.data() + (e - named.begin())};
}

Range Info::Imports(DeclId scope, Atom alias) const {
  if (!alias) return {};
  auto key = [&](uint32_t i) { return std::pair<uint32_t, Atom>(importIn[i], u->imports[i].alias); };
  const std::pair<uint32_t, Atom> k(scope, alias);
  auto b = std::lower_bound(imports.begin(), imports.end(), k, [&](uint32_t i, const auto& v) { return key(i) < v; });
  auto e = b;
  while (e != imports.end() && key(*e) == k) ++e;
  return {imports.data() + (b - imports.begin()), imports.data() + (e - imports.begin())};
}

DeclId Info::ScopeAt(uint32_t pos) const {
  const auto& ds = u->decls;
  auto it = std::upper_bound(scopes.begin(), scopes.end(), pos, [&](uint32_t p, DeclId d) { return p < ds[d].body.pos; });
  if (it == scopes.begin()) return kNone;
  DeclId d = *--it;
  while (d != kNone && !ds[d].body.has(pos)) d = ds[d].parent;
  return d;
}

static size_t UnitBytes(const Unit& u) {
  size_t a = 0;
  for (auto& s : u.atoms) a += sizeof(string) + (s.capacity() > 15 ? s.capacity() + 1 : 0);
  return a + u.decls.capacity() * sizeof(Decl) + u.types.capacity() * sizeof(Type) + u.imports.capacity() * sizeof(Import) +
         (u.lists.capacity() + u.idents.capacity()) * 4 + u.exprs.capacity() * sizeof(Expr) + u.refs.capacity() * sizeof(Ref);
}

size_t Info::Bytes() const {
  return sizeof(*this) + UnitBytes(*u) + (kidAt.capacity() + kids.capacity() + named.capacity() + imports.capacity() + stars.capacity() + all.capacity() + importIn.capacity() + scopes.capacity() + atoms.capacity()) * 4;
}

// ---------------------------------------------------------------- bodies
Body::Body(const Parsed& p, const wstring& path, std::shared_ptr<const Info> stub) : Info(p.unit, path), text(p.text), of(std::move(stub)) {
  const Unit& x = *u;
  const size_t n = x.exprs.size();
  owner.assign(n, 0);
  auto own = [&](ExprId e, uint32_t v) {
    if (e && e < n && !owner[e]) owner[e] = v;
  };
  for (int pass = 0; pass < 2; pass++) {  // what is written first; then what stands for values
    for (ExprId e = 1; e < n; e++) {
      const Expr& a = x.exprs[e];
      const bool made = a.span.empty();
      if (made != (pass == 1)) continue;
      if (made && a.kind == ExprKind::Assign) continue;
      if (a.kind == ExprKind::Other && a.a) continue;  // a guard
      own(a.a, Child | e), own(a.b, Child | e), own(a.c, Child | e);
      for (uint32_t i = 0; i < a.args.count; i++) own(x.lists[a.args.first + i], Child | e);
    }
    if (!pass)
      for (DeclId d = 0; d < x.decls.size(); d++) {
        const Decl& a = x.decls[d];
        if (a.kind == DeclKind::Param || a.kind == DeclKind::Class) own(a.init, Init | d);
        for (uint32_t i = 0; i < a.returns.count; i++) own(x.lists[a.returns.first + i], Return | d);
      }
  }
  const Atom gl = Find("global"), nl = Find("nonlocal");
  for (ExprId e = 1; e < n; e++) {
    const Expr& a = x.exprs[e];
    if (a.kind == ExprKind::Assign && a.op == Op::Comma && a.a) {
      const Expr& l = x.exprs[a.a];
      if (l.name) writes.push_back({l.name, {l.nameSpan.pos, a.a, a.b}});
    } else if (a.kind == ExprKind::Attribute && a.decl != kNone) {
      attributes.push_back({a.decl, e});
    } else if (a.kind == ExprKind::Other && a.name) {
      if (a.lit != Lit::None || (a.a == 0 && a.args.count == 0 && (x.atoms[a.name] == "loop" || x.atoms[a.name] == "try" || x.atoms[a.name] == "case"))) {
        guards.push_back(e);
      } else if (a.name == gl || a.name == nl) {
        const DeclId in = ScopeAt(a.span.pos);
        for (uint32_t i = 0; i < a.args.count; i++)
          if (const ExprId v = x.lists[a.args.first + i]) outer.push_back({(uint64_t)in << 32 | x.exprs[v].name, a.name == gl});
      }
    } else if (a.kind == ExprKind::Array && a.b) {
      const Expr& f = x.exprs[a.b];
      if (f.args.count)
        if (const ExprId it = x.lists[f.args.first]) firsts.push_back({x.exprs[it].span, e});
    }
    if (!a.span.empty() && (a.kind != ExprKind::Other || a.args.count)) byEnd.push_back(e);
  }
  SortBy(byEnd, [&](ExprId a) { return x.exprs[a].span.end(); });
  SortBy(writes, [](auto& a) { return (uint64_t)a.first << 32 | a.second.pos; });
  SortBy(guards, [&](ExprId a) { return x.exprs[a].span.pos; });
  SortBy(attributes, [](auto& a) { return a.first; });
  SortBy(outer, [](auto& a) { return a.first << 1 | (a.second ? 1 : 0); });

  toStub.assign(x.decls.size(), kNone);
  if (!of) return;
  // the declarations of the stub are here too, in the same order; what is local stands between them
  const Unit& s = *of->u;
  toBody.assign(s.decls.size(), kNone);
  DeclId j = 0;
  for (DeclId i = 0; i < x.decls.size() && j < s.decls.size(); i++) {
    const Decl &a = x.decls[i], &b = s.decls[j];
    if (a.kind == b.kind && a.span.pos == b.span.pos && a.nameSpan.pos == b.nameSpan.pos && a.nameSpan.len == b.nameSpan.len) toStub[i] = j, toBody[j] = i, j++;
  }
  if (j < s.decls.size()) {  // not of the same text: nothing of the stub is used
    std::fill(toStub.begin(), toStub.end(), kNone), std::fill(toBody.begin(), toBody.end(), kNone);
  }
}

std::span<const std::pair<Atom, Write>> Body::Writes(Atom a) const {
  auto b = std::lower_bound(writes.begin(), writes.end(), a, [](auto& w, Atom v) { return w.first < v; });
  auto e = b;
  while (e != writes.end() && e->first == a) ++e;
  return {writes.data() + (b - writes.begin()), (size_t)(e - b)};
}

std::span<const std::pair<DeclId, ExprId>> Body::Attributes(DeclId d) const {
  auto b = std::lower_bound(attributes.begin(), attributes.end(), d, [](auto& w, DeclId v) { return w.first < v; });
  auto e = b;
  while (e != attributes.end() && e->first == d) ++e;
  return {attributes.data() + (b - attributes.begin()), (size_t)(e - b)};
}

size_t Body::BodyBytes() const {
  return Bytes() + text->capacity() + (owner.capacity() + toStub.capacity() + toBody.capacity() + guards.capacity() + byEnd.capacity()) * 4 +
         writes.capacity() * sizeof(writes[0]) + attributes.capacity() * 8 + outer.capacity() * 16 + firsts.capacity() * 12;
}

// ---------------------------------------------------------------- caches
namespace store {
namespace {
constexpr size_t kInfoBytes = 6 << 20, kBodyBytes = 9 << 20;  // the newest entry stays in any case
constexpr size_t kModules = 2;
constexpr uint64_t kFresh = 5000, kModulesFor = 20000;  // ms

template <class V>
struct Lru {
  struct Item {
    wstring key;
    std::shared_ptr<const V> v;
    size_t bytes;
    uint64_t checked = 0, stamp = 0;
  };
  std::list<Item> items;
  std::unordered_map<wstring, typename std::list<Item>::iterator> by;
  size_t bytes = 0;

  Item* Get(const wstring& k) {
    auto it = by.find(k);
    if (it == by.end()) return nullptr;
    items.splice(items.begin(), items, it->second);
    return &items.front();
  }
  Item* Put(const wstring& k, std::shared_ptr<const V> v, size_t size, size_t limit) {
    if (auto it = by.find(k); it != by.end()) bytes -= it->second->bytes, items.erase(it->second), by.erase(it);
    items.push_front({k, std::move(v), size});
    by[k] = items.begin(), bytes += size;
    while (bytes > limit && items.size() > 1) bytes -= items.back().bytes, by.erase(items.back().key), items.pop_back();
    return &items.front();
  }
};

std::mutex mu;
Lru<Info> infos;
Lru<Body> bodies;
struct ModulesItem {
  wstring root;
  std::shared_ptr<Modules> m;
  uint64_t born;
};
std::list<ModulesItem> modules;

uint64_t Stamp(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
  return ((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime) ^ (uint64_t)d.nFileSizeLow << 40;
}

std::shared_ptr<const string> TextOf(const Workspace& ws, FileId file) {
  if (auto* w = dynamic_cast<const index::IndexWorkspace*>(&ws)) return w->TextOf(file);
  return ws.Bodies(file).text;
}

// Is it the same Unit? An indexed file's is decoded anew for every Workspace.
bool Same(const Unit& a, const Unit& b) {
  if (&a == &b) return true;
  auto sp = [](Span x, Span y) { return x.pos == y.pos && x.len == y.len; };
  auto li = [](List x, List y) { return x.first == y.first && x.count == y.count; };
  auto eq = [](auto& x, auto& y, auto&& f) { return x.size() == y.size() && std::equal(x.begin(), x.end(), y.begin(), f); };
  return a.lists == b.lists &&
         eq(a.decls, b.decls, [&](const Decl& x, const Decl& y) {
           return x.kind == y.kind && x.flags == y.flags && x.name == y.name && x.parent == y.parent && sp(x.nameSpan, y.nameSpan) && sp(x.span, y.span) &&
                  sp(x.body, y.body) && sp(x.doc, y.doc) && x.type == y.type && li(x.bases, y.bases);
         }) &&
         eq(a.types, b.types, [&](const Type& x, const Type& y) {
           return x.kind == y.kind && x.name == y.name && x.a == y.a && x.b == y.b && li(x.args, y.args) && sp(x.span, y.span);
         }) &&
         eq(a.imports, b.imports, [&](const Import& x, const Import& y) {
           return x.kind == y.kind && x.flags == y.flags && x.module == y.module && x.name == y.name && x.alias == y.alias && sp(x.span, y.span) && sp(x.nameSpan, y.nameSpan);
         }) &&
         a.atoms == b.atoms;
}
}  // namespace

std::shared_ptr<Modules> ModulesOf(const Workspace& ws) {
  std::lock_guard l(mu);
  const uint64_t now = NowMs();
  for (auto it = modules.begin(); it != modules.end(); ++it) {
    if (it->root != ws.Root()) continue;
    if (now - it->born > kModulesFor) {
      modules.erase(it);
      break;
    }
    modules.splice(modules.begin(), modules, it);
    return modules.front().m;
  }
  modules.push_front({ws.Root(), std::make_shared<Modules>(ws.Root()), now});
  if (modules.size() > kModules) modules.pop_back();
  return modules.front().m;
}

std::shared_ptr<const Info> InfoOf(const Workspace& ws, FileId file, const wstring& path, bool library) {
  const uint64_t now = NowMs();
  if (library) {
    std::lock_guard l(mu);
    if (auto* i = infos.Get(path)) {
      if (now - i->checked < kFresh) return i->v;
      if (Stamp(path) == i->stamp) return i->checked = now, i->v;
    }
  }
  auto u = ws.Stub(file);
  if (!u) return nullptr;
  std::shared_ptr<const Info> old;
  {
    std::lock_guard l(mu);
    if (auto* i = infos.Get(path)) old = i->v;
  }
  if (!old || !Same(*old->u, *u)) old = std::make_shared<const Info>(std::move(u), path);
  const uint64_t stamp = library ? Stamp(path) : 0;
  std::lock_guard l(mu);
  auto* i = infos.Get(path);
  if (!i || i->v != old) i = infos.Put(path, old, old->Bytes(), kInfoBytes);
  i->checked = now, i->stamp = stamp;
  return old;
}

std::shared_ptr<const Body> BodyOf(const Workspace& ws, FileId file, const wstring& path, std::shared_ptr<const Info> stub, const std::atomic<bool>* cancel) {
  std::shared_ptr<const Body> old;
  {
    std::lock_guard l(mu);
    if (auto* i = bodies.Get(path)) old = i->v;
  }
  std::shared_ptr<const string> text = TextOf(ws, file);
  if (!text) return nullptr;
  Parsed p;
  if (old && (old->text == text || *old->text == *text)) {
    if (old->of == stub) return old;
    p = {old->u, old->text};
  } else {
    auto u = std::make_shared<Unit>();
    ParseOptions o;
    o.bodies = true, o.path = path, o.cancel = cancel;
    if (!PythonFrontend()->Parse(*text, o, *u)) return nullptr;
    p = {std::move(u), std::move(text)};
  }
  old.reset();
  auto v = std::make_shared<const Body>(p, path, std::move(stub));
  std::lock_guard l(mu);
  bodies.Put(path, v, v->BodyBytes(), kBodyBytes);
  return v;
}

string Report() {
  std::lock_guard l(mu);
  return "infos " + std::to_string(infos.items.size()) + " files " + std::to_string(infos.bytes) + " bytes; bodies " + std::to_string(bodies.items.size()) + " files " +
         std::to_string(bodies.bytes) + " bytes";
}

void Clear() {
  std::lock_guard l(mu);
  infos = {}, bodies = {}, modules.clear();
}
}  // namespace store

}  // namespace lang::py
