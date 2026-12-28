// Tables over Units and the caches of the resolver (see info.h).
#include "info.h"

#include "../core/workspace.h"

#include <list>

namespace lang::ts {

Info::Info(std::shared_ptr<const Unit> unit, const wstring& p) : u(std::move(unit)), path(p) {
  const wstring name = Lower(PathName(p));
  js = name.ends_with(L".js") || name.ends_with(L".mjs") || name.ends_with(L".cjs") || name.ends_with(L".jsx");
  dts = !js && name.find(L".d.") != wstring::npos;
  const size_t n = u->decls.size();
  std::vector<uint32_t> kidAt(n + 2, 0), kids, named, locals, spaces, atoms;
  auto up = [&](DeclId d) { return u->decls[d].parent == kNone ? n : (size_t)u->decls[d].parent; };
  for (DeclId d = 0; d < n; d++) kidAt[up(d) + 1]++;
  for (size_t i = 1; i < kidAt.size(); i++) kidAt[i] += kidAt[i - 1];
  kids.resize(n);
  std::vector<uint32_t> at(kidAt.begin(), kidAt.end() - 1);
  for (DeclId d = 0; d < n; d++) kids[at[up(d)]++] = d;
  named.reserve(n);
  for (DeclId d = 0; d < n; d++) {
    if ((u->decls[d].kind == DeclKind::Namespace || u->decls[d].kind == DeclKind::Enum) && u->decls[d].body.len) spaces.push_back(d);
    if (!u->decls[d].name) continue;
    named.push_back(d);
    if (!u->decls[d].visible.empty() || u->decls[d].kind == DeclKind::TypeParam) locals.push_back(d);
  }
  std::sort(named.begin(), named.end(), [&](DeclId a, DeclId b) {
    const Decl &x = u->decls[a], &y = u->decls[b];
    const size_t p = up(a), q = up(b);
    return p != q ? p < q : x.name != y.name ? x.name < y.name : a < b;
  });
  std::stable_sort(locals.begin(), locals.end(), [&](DeclId a, DeclId b) { return u->decls[a].name < u->decls[b].name; });
  atoms.resize(u->atoms.size());
  for (Atom a = 0; a < atoms.size(); a++) atoms[a] = a;
  std::sort(atoms.begin(), atoms.end(), [&](Atom a, Atom b) { return u->atoms[a] < u->atoms[b]; });
  auto all = std::make_shared<std::vector<uint32_t>>();
  all->reserve(kidAt.size() + kids.size() + named.size() + locals.size() + spaces.size() + atoms.size());
  auto keep = [&](const std::vector<uint32_t>& v) {
    const size_t at = all->size();
    all->insert(all->end(), v.begin(), v.end());
    return std::span<const uint32_t>(all->data() + at, v.size());
  };
  this->kidAt = keep(kidAt), this->kids = keep(kids), this->named = keep(named), this->locals = keep(locals), this->spaces = keep(spaces), this->atoms = keep(atoms);
  mem = std::move(all);
  for (auto& i : u->imports) {
    if (i.kind == ImportKind::Include || (i.kind == ImportKind::All && (!i.alias || (i.flags & I_Dynamic)))) continue;
    if (i.kind != ImportKind::Alias && i.scope == kNone) module = true;
  }
  if (!module)
    for (DeclId d : Kids(kNone))
      if (u->decls[d].flags & F_Exported) {
        // the types of JSDoc comments are exported, but do not make a module
        if (js && u->decls[d].kind == DeclKind::TypeAlias) continue;
        module = true;
        break;
      }
}

bool Info::Plain() const {
  if (!dts) return false;
  for (auto& d : u->decls) {
    if (d.kind == DeclKind::EnumMember || (d.flags & F_DefaultExport)) return false;
    if (!d.type && !(d.flags & (F_Getter | F_Setter)) && (d.kind == DeclKind::Variable || d.kind == DeclKind::Field || d.kind == DeclKind::Property)) return false;
  }
  return true;
}

Atom Info::Find(std::string_view s) const {
  auto it = std::lower_bound(atoms.begin(), atoms.end(), s, [&](Atom a, std::string_view v) { return u->atoms[a] < v; });
  return it != atoms.end() && u->atoms[*it] == s ? *it : 0;
}

Info::Range Info::Named(DeclId parent, Atom name) const {
  if (!name) return {nullptr, nullptr};
  const size_t n = u->decls.size(), p = parent == kNone ? n : parent;
  auto key = [&](DeclId d) { return std::pair<size_t, Atom>(u->decls[d].parent == kNone ? n : u->decls[d].parent, u->decls[d].name); };
  const std::pair<size_t, Atom> k(p, name);
  auto b = std::lower_bound(named.begin(), named.end(), k, [&](DeclId d, const auto& v) { return key(d) < v; });
  auto e = b;
  while (e != named.end() && key(*e) == k) ++e;
  return {named.data() + (b - named.begin()), named.data() + (e - named.begin())};
}

Info::Range Info::Locals(Atom name) const {
  if (!name) return {nullptr, nullptr};
  auto r = std::equal_range(locals.begin(), locals.end(), kNone, [&](DeclId a, DeclId b) {
    return (a == kNone ? name : u->decls[a].name) < (b == kNone ? name : u->decls[b].name);
  });
  return {locals.data() + (r.first - locals.begin()), locals.data() + (r.second - locals.begin())};
}

static size_t UnitBytes(const Unit& u) {
  size_t a = 0;
  for (auto& s : u.atoms) a += sizeof(string) + (s.capacity() > 15 ? s.capacity() + 1 : 0);
  return a + u.decls.capacity() * sizeof(Decl) + u.types.capacity() * sizeof(Type) + u.imports.capacity() * sizeof(Import) +
         (u.lists.capacity() + u.idents.capacity()) * 4 + u.exprs.capacity() * sizeof(Expr) + u.refs.capacity() * sizeof(Ref);
}

size_t Info::Bytes() const {
  return sizeof(*this) + mem->capacity() * 4 + UnitBytes(*u);
}

// ---------------------------------------------------------------- bodies
Body::Body(std::shared_ptr<const Info> stub) : Info(*stub), of(std::move(stub)), light(true) { owner.assign(1, 0); }

Body::Body(const Parsed& p, const wstring& path, std::shared_ptr<const Info> stub) : Info(p.unit, path), text(p.text), of(stub) {
  const Unit& x = *u;
  const size_t n = x.exprs.size();
  owner.assign(n, 0);
  exprOf.assign(x.decls.size(), 0);
  auto own = [&](ExprId e, uint32_t v) {
    if (e && e < n && !owner[e]) owner[e] = v;
  };
  // the not-written ones of patterns share their sources: what is written comes first
  auto written = [](ExprKind k) { return k != ExprKind::Element && k != ExprKind::Key && k != ExprKind::DeclValue; };
  for (int pass = 0; pass < 2; pass++) {
    for (ExprId e = 1; e < n; e++) {
      const Expr& a = x.exprs[e];
      if (written(a.kind) != !pass) continue;
      if (a.kind != ExprKind::OutArg) own(a.a, Child | e), own(a.b, Child | e), own(a.c, Child | e);
      for (uint32_t i = 0; i < a.args.count; i++) own(x.lists[a.args.first + i], Child | e);
    }
    if (!pass)
      for (DeclId d = 0; d < x.decls.size(); d++) {
        const Decl& a = x.decls[d];
        if (a.init && a.init < n) {  // `const { a } = v` gives a an init of its own making around v
          const Expr& v = x.exprs[a.init];
          if (a.nameSpan.empty() || v.span.pos >= a.nameSpan.end() || v.span.pos == a.nameSpan.pos) own(a.init, Init | d);
        }
        for (uint32_t i = 0; i < a.returns.count; i++) own(x.lists[a.returns.first + i], Return | d);
      }
  }
  byPos.reserve(x.decls.size());
  for (DeclId d = 0; d < x.decls.size(); d++)
    if (!(x.decls[d].kind == DeclKind::Field && (x.decls[d].flags & F_Implicit))) byPos.push_back(d);
  std::stable_sort(byPos.begin(), byPos.end(), [&](DeclId a, DeclId b) { return x.decls[a].span.pos < x.decls[b].span.pos; });
  const Atom push = Find("push"), unshift = Find("unshift");
  for (ExprId e = 1; e < n; e++) {
    const Expr& a = x.exprs[e];
    if (a.kind == ExprKind::Call && a.a) {
      const Expr& m = x.exprs[a.a];
      if (m.kind == ExprKind::Member && m.name && (m.name == push || m.name == unshift) && m.a && x.exprs[m.a].kind == ExprKind::Name) grown[x.exprs[m.a].name].push_back(e);
    }
    if ((a.kind == ExprKind::Object || a.kind == ExprKind::Lambda) && a.decl < exprOf.size()) exprOf[a.decl] = e;
    if (a.kind == ExprKind::Assign) {
      const Expr& l = x.exprs[a.a];
      if ((l.kind == ExprKind::Name || l.kind == ExprKind::Member) && l.name) writes[l.name].push_back(a.a);
      if (l.kind == ExprKind::Index && l.a && x.exprs[l.a].kind == ExprKind::Name) grown[x.exprs[l.a].name].push_back(a.a);
      if (l.kind == ExprKind::Other)  // [a, b] = v
        for (uint32_t i = 0; i < l.args.count; i++)
          if (const Expr& m = x.exprs[x.lists[l.args.first + i]]; m.kind == ExprKind::Name && m.name) writes[m.name].push_back(x.lists[l.args.first + i]);
    }
  }
  toStub.assign(x.decls.size(), kNone);
  if (!stub) return;
  const Unit& s = *stub->u;
  toBody.assign(s.decls.size(), kNone);
  std::vector<char> local(x.decls.size()), sl(s.decls.size());
  DeclId j = 0;
  for (DeclId i = 0; i < x.decls.size(); i++) {
    const Decl& a = x.decls[i];
    local[i] = (a.flags & F_Local) || (a.parent != kNone && local[a.parent]);
    if (local[i]) continue;
    for (; j < s.decls.size(); j++) {
      const Decl& b = s.decls[j];
      sl[j] = (b.flags & F_Local) || (b.parent != kNone && sl[b.parent]);
      if (!sl[j]) break;
    }
    if (j == s.decls.size() || s.decls[j].kind != a.kind || s.decls[j].span.pos != a.span.pos || s.decls[j].nameSpan.pos != a.nameSpan.pos) {
      // not of the same text: nothing of the stub is used
      std::fill(toStub.begin(), toStub.end(), kNone), std::fill(toBody.begin(), toBody.end(), kNone);
      return;
    }
    toStub[i] = j, toBody[j] = i, j++;
  }
  // parameters and the function types around them are there on both sides, marked local
  std::unordered_map<uint64_t, DeclId> by;
  for (DeclId d = 0; d < s.decls.size(); d++)
    if (toBody[d] == kNone) by.emplace((uint64_t)s.decls[d].span.pos << 32 | (uint32_t)s.decls[d].kind << 24 | (s.decls[d].nameSpan.pos & 0xFFFFFF), d);
  for (DeclId d = 0; d < x.decls.size(); d++) {
    if (toStub[d] != kNone) continue;
    const Decl& a = x.decls[d];
    auto it = by.find((uint64_t)a.span.pos << 32 | (uint32_t)a.kind << 24 | (a.nameSpan.pos & 0xFFFFFF));
    if (it == by.end() || toBody[it->second] != kNone) continue;
    const DeclId sp = s.decls[it->second].parent;
    if ((a.parent == kNone) != (sp == kNone) || (sp != kNone && toStub[a.parent] != sp)) continue;
    toStub[d] = it->second, toBody[it->second] = d;
  }
}

const Flow& Body::Conditions() const {
  std::call_once(once_, [&] {
    if (light) return;
    ParseOptions o;
    o.bodies = true, o.path = path;
    ParseFlow(*text, o, flow_);
  });
  return flow_;
}

size_t Body::BodyBytes() const {
  if (light) return sizeof(*this);
  return Bytes() + text->capacity() + (owner.capacity() + exprOf.capacity() + toStub.capacity() + toBody.capacity() + byPos.capacity()) * 4 +
         (writes.size() + grown.size()) * 64 + flow_.guards.capacity() * sizeof(Flow::Guard) + flow_.cases.capacity() * sizeof(Flow::Case) + flow_.loops.capacity() * sizeof(Span);
}

// ---------------------------------------------------------------- caches
namespace store {
namespace {
constexpr size_t kInfoBytes = 10 << 20, kBodyBytes = 10 << 20;  // the newest entry stays in any case
constexpr size_t kGlobals = 2, kModules = 2;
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
struct GlobalsItem {
  wstring key;
  std::shared_ptr<const Globals> v;
  uint64_t checked;
};
std::list<GlobalsItem> globals;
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

bool IsLibrary(const wstring& path) {
  return path.find(L"\\node_modules\\") != path.npos || (PathName(path).starts_with(L"lib.") && path.ends_with(L".d.ts"));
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

std::shared_ptr<const string> TextOf(const Workspace& ws, FileId file) {
  if (auto* w = dynamic_cast<const index::IndexWorkspace*>(&ws)) return w->TextOf(file);
  return ws.Bodies(file).text;
}

namespace {
// Is it the same Unit? An indexed file's is decoded anew for every Workspace.
bool Same(const Unit& a, const Unit& b) {
  if (&a == &b) return true;
  auto sp = [](Span x, Span y) { return x.pos == y.pos && x.len == y.len; };
  auto li = [](List x, List y) { return x.first == y.first && x.count == y.count; };
  auto eq = [](auto& x, auto& y, auto&& f) { return x.size() == y.size() && std::equal(x.begin(), x.end(), y.begin(), f); };
  return a.decls.size() == b.decls.size() && a.types.size() == b.types.size() && a.atoms.size() == b.atoms.size() && a.lists == b.lists &&
         eq(a.decls, b.decls, [&](const Decl& x, const Decl& y) {
           return x.kind == y.kind && x.flags == y.flags && x.name == y.name && x.parent == y.parent && sp(x.nameSpan, y.nameSpan) && sp(x.span, y.span) &&
                  sp(x.body, y.body) && sp(x.doc, y.doc) && sp(x.visible, y.visible) && x.type == y.type && li(x.bases, y.bases) && x.paramIndex == y.paramIndex;
         }) &&
         eq(a.types, b.types, [&](const Type& x, const Type& y) {
           return x.kind == y.kind && x.name == y.name && x.a == y.a && x.b == y.b && li(x.args, y.args) && x.decl == y.decl && sp(x.span, y.span) && sp(x.nameSpan, y.nameSpan);
         }) &&
         eq(a.imports, b.imports, [&](const Import& x, const Import& y) {
           return x.kind == y.kind && x.flags == y.flags && x.module == y.module && x.name == y.name && x.alias == y.alias && x.scope == y.scope && x.type == y.type &&
                  sp(x.span, y.span) && sp(x.moduleSpan, y.moduleSpan) && sp(x.nameSpan, y.nameSpan) && sp(x.aliasSpan, y.aliasSpan);
         }) &&
         a.atoms == b.atoms;
}
}  // namespace

std::shared_ptr<const Info> InfoOf(const Workspace& ws, FileId file, const wstring& path, bool home) {
  const bool lib = IsLibrary(path) && !home;
  const uint64_t now = NowMs();
  if (lib) {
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
  const uint64_t stamp = IsLibrary(path) ? Stamp(path) : 0;
  std::lock_guard l(mu);
  auto* i = infos.Get(path);
  if (!i || i->v != old) i = infos.Put(path, old, old->Bytes(), kInfoBytes);
  i->checked = now, i->stamp = stamp;
  return old;
}

std::shared_ptr<const Body> BodyOf(const Workspace& ws, FileId file, const wstring& path, std::shared_ptr<const Info> stub, bool home,
                                   const std::atomic<bool>* cancel) {
  if (!home && stub && stub->Plain()) return std::make_shared<const Body>(std::move(stub));
  std::shared_ptr<const string> text = TextOf(ws, file);
  if (!text) return nullptr;
  std::shared_ptr<const Body> old;
  {
    std::lock_guard l(mu);
    if (auto* i = bodies.Get(path)) {
      old = i->v;
      const size_t now = old->BodyBytes();  // Conditions may have come to it
      bodies.bytes += now - i->bytes, i->bytes = now;
    }
  }
  Parsed p;
  if (old && (old->text == text || *old->text == *text)) {
    if (old->of == stub) return old;
    p = {old->u, old->text};  // the index knows more or less of the file than before
  } else {
    auto u = std::make_shared<Unit>();
    ParseOptions o;
    o.bodies = true, o.path = path, o.cancel = cancel;
    if (!TypeScriptFrontend()->Parse(*text, o, *u)) return nullptr;
    p = {std::move(u), std::move(text)};
  }
  old.reset();
  auto v = std::make_shared<const Body>(p, path, std::move(stub));
  std::lock_guard l(mu);
  bodies.Put(path, v, v->BodyBytes(), kBodyBytes);
  return v;
}

namespace {
struct Loader {
  const Workspace& ws;
  Modules& m;
  std::shared_ptr<Globals> g = std::make_shared<Globals>();
  std::unordered_set<wstring> seen;

  void Load(const wstring& path, bool lib, int depth) {
    if (path.empty() || depth > 40 || g->files.size() > 3000 || !seen.insert(Lower(path)).second) return;
    const FileId id = ws.FileAt(path);
    auto info = id == kNone ? nullptr : InfoOf(ws, id, path);
    if (!info) return;
    const Unit& u = *info->u;
    const wstring dir = PathParent(path);
    for (auto& i : u.imports) {
      if (i.kind != ImportKind::Include) continue;
      const string name = u.atoms[i.module];
      if ((i.flags & I_System) && (i.flags & I_Global)) {
        if (lib) Load(PathJoin(dir, L"lib." + Lower(Widen(name)) + L".d.ts"), true, depth + 1);
      } else if (i.flags & I_System) {
        Load(m.ResolveTypes(path, name), false, depth + 1);
      } else {
        Load(FullPath(PathJoin(dir, NormPath(Widen(name)))), lib, depth + 1);
      }
    }
    const uint32_t f = (uint32_t)g->files.size();
    g->files.push_back(info), g->lib.push_back(lib);
    for (DeclId d : info->Kids(kNone)) {
      const Decl& x = u.decls[d];
      if (!x.name) continue;
      const std::string_view name = u.atoms[x.name];
      if (x.kind == DeclKind::Namespace && x.nameSpan.len == name.size() + 2) {
        if (name.find('*') != name.npos) g->wild.push_back({string(name), {f, d}});
        else g->modules[name].push_back({f, d});
        for (DeclId k : info->Kids(d))  // declare module "x" { global { .. } }
          if (u.decls[k].kind == DeclKind::Namespace && u.atoms[u.decls[k].name] == "global")
            for (DeclId q : info->Kids(k)) g->names[u.atoms[u.decls[q].name]].push_back({f, q});
      } else if (x.kind == DeclKind::Namespace && name == "global") {
        for (DeclId k : info->Kids(d))
          if (u.decls[k].name) g->names[u.atoms[u.decls[k].name]].push_back({f, k});
      } else if (!info->module) {
        g->names[name].push_back({f, d});
      }
    }
    for (auto& i : u.imports)
      if (i.kind == ImportKind::ExportName && !i.name && i.alias) g->umd.emplace(u.atoms[i.alias], f);
  }
};
}  // namespace

std::shared_ptr<const Globals> GlobalsOf(const Workspace& ws, Modules& m, const wstring& file, const Options& opt) {
  std::vector<std::pair<wstring, bool>> roots;
  const wstring dir = opt.noLib ? wstring() : m.LibDir(file);
  if (!dir.empty()) {
    auto lib = [&](const string& name) { roots.push_back({PathJoin(dir, L"lib." + Widen(name) + L".d.ts"), true}); };
    if (!opt.lib.empty()) {
      for (auto& l : opt.lib) lib(l == "es6" ? "es2015" : l == "es7" ? "es2016" : l);
    } else {
      const string& t = opt.target;
      wstring p = PathJoin(dir, t == "es3" || t == "es5" ? L"lib.d.ts" : t == "es6" || t == "es2015" ? L"lib.es6.d.ts"
                                : L"lib." + Widen(t) + L".full.d.ts");
      if (!IsFile(p)) p = PathJoin(dir, L"lib.esnext.full.d.ts");
      if (!IsFile(p)) p = PathJoin(dir, L"lib.d.ts");
      roots.push_back({p, true});
    }
  }
  if (opt.allTypes)
    for (auto& p : *m.AllTypes(file)) roots.push_back({p, false});
  for (auto& t : opt.types)
    if (t != "*") roots.push_back({m.ResolveTypes(opt.config.empty() ? file : opt.config, t), false});
  wstring key;
  for (auto& r : roots) key += r.first + L"|";
  const uint64_t now = NowMs();
  {
    std::lock_guard l(mu);
    for (auto it = globals.begin(); it != globals.end(); ++it) {
      if (it->key != key) continue;
      bool ok = true;
      if (now - it->checked > kFresh)  // has one of the files changed?
        for (auto& f : it->v->files) {
          auto* i = infos.Get(f->path);
          ok = ok && (!i || i->v != f || (i->checked > now - kFresh) || Stamp(f->path) == i->stamp);
          if (i && ok) i->checked = now;
        }
      if (!ok) {
        globals.erase(it);
        break;
      }
      it->checked = now;
      globals.splice(globals.begin(), globals, it);
      return globals.front().v;
    }
  }
  Loader l{ws, m};
  for (auto& r : roots) l.Load(r.first, r.second, 0);
  std::lock_guard lock(mu);
  globals.push_front({key, l.g, now});
  if (globals.size() > kGlobals) globals.pop_back();
  return l.g;
}

string Report() {
  std::lock_guard l(mu);
  size_t g = 0, files = 0;
  for (auto& x : globals) {
    files += x.v->files.size();
    for (auto& [_, v] : x.v->names) g += 64 + v.capacity() * sizeof(Globals::At);
  }
  return "infos " + std::to_string(infos.items.size()) + " files " + std::to_string(infos.bytes) + " bytes; bodies " +
         std::to_string(bodies.items.size()) + " files " + std::to_string(bodies.bytes) + " bytes; globals " +
         std::to_string(globals.size()) + " sets of " + std::to_string(files) + " files, tables " + std::to_string(g) + " bytes";
}

void Clear() {
  std::lock_guard l(mu);
  infos = {}, bodies = {}, globals.clear(), modules.clear();
}
}  // namespace store

}  // namespace lang::ts
