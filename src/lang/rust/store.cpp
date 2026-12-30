// Rust: what is kept between questions (see check.h).
#include "check.h"

#include "../../textio.h"

namespace lang::rust {

Info::Info(std::shared_ptr<const Unit> unit, std::shared_ptr<const string> t) : u(std::move(unit)), text(std::move(t)) {
  const size_t n = u->decls.size();
  start.assign(n + 3, 0);
  for (auto& d : u->decls) start[(size_t)(d.parent + 1) + 1]++;
  for (size_t i = 1; i < start.size(); i++) start[i] += start[i - 1];
  kids.resize(n);
  std::vector<uint32_t> at(start.begin(), start.end());
  for (DeclId d = 0; d < n; d++) kids[at[u->decls[d].parent + 1]++] = d;
  std::vector<uint32_t> hashes(u->atoms.size(), 1);
  auto hash = [&](Atom a) {
    if (hashes[a] == 1) hashes[a] = Hash(Plain(u->atoms[a]));
    return hashes[a];
  };
  // The name of a type in an impl, behind the aliases and renames of this file.
  std::unordered_map<Atom, std::pair<Atom, TypeId>> also;
  for (DeclId d = 0; d < n; d++)
    if (const Decl& x = u->decls[d]; x.kind == DeclKind::TypeAlias && x.type && (x.parent == kNone || !IsImpl(u->decls[x.parent])))
      if (const TypeKind k = u->types[x.type].kind; x.parent == kNone || u->decls[x.parent].kind == DeclKind::Namespace)
        if (k == TypeKind::Name || k == TypeKind::Qualified) also.try_emplace(x.name, u->types[x.type].name, x.type);
  for (auto& m : u->imports)
    if (m.name && m.alias && m.alias != m.name && u->atoms[m.name] != "self") also.try_emplace(m.alias, m.name, 0);
  auto real = [&](Atom a) {
    for (int k = 0; k < 4; k++) {
      auto it = also.find(a);
      if (it == also.end()) break;
      a = it->second.first;
    }
    return hash(a);
  };
  auto head = [&](DeclId impl, TypeId x) -> uint32_t {
    if (!x) return H_Other;
    const Type& ty = u->types[x];
    switch (ty.kind) {
      case TypeKind::Name: {
        const auto [b, e] = Kids(impl);
        for (auto k = b; k != e && u->decls[*k].kind == DeclKind::TypeParam; ++k)
          if (u->decls[*k].name == ty.name) return H_Any;
        return real(ty.name);
      }
      case TypeKind::Qualified: {
        const TypeKind a = u->types[ty.a].kind;
        if (a == TypeKind::Index) return H_Any;
        if (a == TypeKind::Name) {  // T::Item
          const auto [b, e] = Kids(impl);
          for (auto k = b; k != e && u->decls[*k].kind == DeclKind::TypeParam; ++k)
            if (u->decls[*k].name == u->types[ty.a].name) return H_Any;
        }
        return hash(ty.name);
      }
      case TypeKind::Ref: return H_Ref;
      case TypeKind::Pointer: return H_Ptr;
      case TypeKind::Array: return ty.name ? H_Array : H_Slice;
      case TypeKind::Tuple: return H_Tuple;
      case TypeKind::Function: return H_Fn;
      case TypeKind::Intersection: return H_Dyn;
      case TypeKind::Prim: return H_Never;
      default: return H_Other;
    }
  };
  for (DeclId d = 0; d < n; d++) {
    const Decl& x = u->decls[d];
    if (IsImpl(x)) {
      if (x.flags & (F_Off | F_Negative)) continue;
      uint32_t trait = 0;
      if (x.flags & F_TraitImpl && x.bases.count) {
        const Type& b = u->types[u->lists[x.bases.first]];
        trait = b.kind == TypeKind::Name ? real(b.name) : hash(b.name);
      }
      impls.push_back({trait, head(d, x.type), d});
      continue;
    }
    if (!x.name) continue;
    if (x.kind == DeclKind::Namespace && (x.flags & (F_MacroUse | F_NoBody | F_Off)) == (F_MacroUse | F_NoBody)) macroUse.push_back(d);
    if (x.kind == DeclKind::Macro && !(x.flags & (F_ByPath | F_Off | F_Local))) macros.push_back(d);
    if (x.kind == DeclKind::Local || x.kind == DeclKind::Param || x.kind == DeclKind::Label) {
      if (u->bodies) locals.push_back({hash(x.name), d});
    } else if (x.kind != DeclKind::TypeParam) {
      names.push_back({hash(x.name), d});
    }
  }
  for (uint32_t k = 0; k < u->imports.size(); k++) {
    const Import& m = u->imports[k];
    if (m.flags & I_Off) continue;
    if (m.kind == ImportKind::Side) (m.type ? calls : includes).push_back(k);
    else if (m.kind == ImportKind::Namespace || (m.kind == ImportKind::Reexport && !m.name && !m.alias)) globs.push_back(k);
    else uses.push_back({hash(m.alias), k});
  }
  std::sort(names.begin(), names.end()), std::sort(locals.begin(), locals.end()), std::sort(uses.begin(), uses.end());
  names.shrink_to_fit(), locals.shrink_to_fit(), uses.shrink_to_fit(), globs.shrink_to_fit(), includes.shrink_to_fit(), calls.shrink_to_fit(), macros.shrink_to_fit(), impls.shrink_to_fit();
  if (!calls.empty()) {
    idents.reserve(u->idents.size());
    for (Atom a : u->idents) idents.push_back(hash(a));
    std::sort(idents.begin(), idents.end());
  }
  if (u->bodies) {
    parent.assign(u->exprs.size(), 0);
    for (ExprId e = 1; e < u->exprs.size(); e++) {
      const Expr& x = u->exprs[e];
      if (x.kind == ExprKind::Call && x.op == kMacro) bodyCalls.push_back(e);
      auto put = [&](ExprId c) {
        if (c && !parent[c]) parent[c] = e;
      };
      if (x.op == kBind && (x.kind == ExprKind::Member || x.kind == ExprKind::Cast || x.kind == ExprKind::Element)) continue;  // (a pattern looks at the value)
      put(x.a), put(x.b), put(x.c);
      if (x.kind == ExprKind::Switch && !x.a) continue;  // loop: the values of its breaks are elsewhere
      for (uint32_t k = 0; k < x.args.count; k++) put(u->lists[x.args.first + k]);
    }
  }
}

size_t Info::Bytes() const {
  size_t n = 400 + start.capacity() * 4 + kids.capacity() * 4 + (names.capacity() + locals.capacity() + uses.capacity()) * 8 + (globs.capacity() + includes.capacity() + calls.capacity() + macros.capacity()) * 4 + impls.capacity() * 12 +
             (parent.capacity() + idents.capacity() + bodyCalls.capacity()) * 4;
  n += u->decls.capacity() * sizeof(Decl) + u->types.capacity() * sizeof(Type) + u->imports.capacity() * sizeof(Import) + u->lists.capacity() * 4 + u->idents.capacity() * 4 +
       u->exprs.capacity() * sizeof(Expr) + u->refs.capacity() * sizeof(Ref) + u->atoms.capacity() * sizeof(string);
  for (auto& a : u->atoms)
    if (a.capacity() > 15) n += a.capacity() + 17;
  if (text) n += text->capacity();
  return n;
}

bool Info::Cfg(uint32_t key, uint64_t of, Tri& out) const {
  std::shared_lock l(kept.mu);
  if (kept.of != of) return false;
  auto it = std::lower_bound(kept.cfgs.begin(), kept.cfgs.end(), key, [](auto& a, uint32_t k) { return a.first < k; });
  if (it == kept.cfgs.end() || it->first != key) return false;
  out = it->second;
  return true;
}

void Info::KeepCfg(uint32_t key, uint64_t of, Tri v) const {
  std::unique_lock l(kept.mu);
  if (kept.of != of) kept.of = of, kept.cfgs.clear();
  auto it = std::lower_bound(kept.cfgs.begin(), kept.cfgs.end(), key, [](auto& a, uint32_t k) { return a.first < k; });
  if (it == kept.cfgs.end() || it->first != key) kept.cfgs.insert(it, {key, v});
}

size_t CrateIndex::Bytes() const {
  size_t n = 200 + files.capacity() * sizeof(File) + (impls.capacity() + macros.capacity()) * sizeof(Impl);
  for (auto& f : files) n += f.path.capacity() * 2;
  return n;
}

namespace {
std::mutex g_mu;
std::shared_ptr<Store> g_store;
constexpr size_t kInfoBytes = 9u << 20, kIndexBytes = 5u << 20, kMacroBytes = 5u << 20;
}  // namespace

std::shared_ptr<Store> Store::Get() {
  std::lock_guard l(g_mu);
  if (!g_store) g_store = std::make_shared<Store>();
  return g_store;
}

void Store::Drop() {
  std::shared_ptr<Store> old;
  std::lock_guard l(g_mu);
  old.swap(g_store);
}

std::shared_ptr<const Info> Store::InfoOf(const wstring& path, const std::shared_ptr<const Unit>& u, const std::shared_ptr<const string>& text) {
  {
    std::lock_guard l(mu_);
    if (auto it = byUnit_.find(u.get()); it != byUnit_.end() && !it->second->v->text == !text) {
      lru_.splice(lru_.begin(), lru_, it->second);
      return it->second->v;
    }
  }
  const wstring key = (text ? L"b" : L"s") + path;
  auto v = std::make_shared<const Info>(u, text);
  const size_t bytes = v->Bytes();
  std::lock_guard l(mu_);
  if (auto it = at_.find(key); it != at_.end()) Out(it->second);
  if (auto it = byUnit_.find(u.get()); it != byUnit_.end()) Out(it->second);
  if (bytes > kInfoBytes / 2) return v;
  lru_.push_front({key, v, bytes});
  at_[key] = byUnit_[u.get()] = lru_.begin(), bytes_ += bytes;
  while (bytes_ > kInfoBytes && lru_.size() > 1) Out(std::prev(lru_.end()));
  return v;
}

void Store::Out(std::list<Entry>::iterator e) {
  bytes_ -= e->bytes, at_.erase(e->key), byUnit_.erase(e->v->u.get());
  lru_.erase(e);
}

void Store::Keep(MacroEntry e) {
  e.bytes = 200 + e.key.capacity() * 2 + e.more.capacity() * sizeof(e.more[0]) + (e.def ? e.def->Bytes() : 0) + (e.made.x ? e.made.x->Bytes() : 0) + (e.made.in ? e.made.in->Bytes() : 0);
  std::lock_guard l(mu_);
  if (auto it = macroAt_.find(e.key); it != macroAt_.end()) macroBytes_ -= it->second->bytes, macros_.erase(it->second), macroAt_.erase(it);
  if (e.bytes > kMacroBytes / 2) return;
  macroBytes_ += e.bytes;
  macros_.push_front(std::move(e));
  macroAt_[macros_.front().key] = macros_.begin();
  while (macroBytes_ > kMacroBytes && macros_.size() > 1) macroBytes_ -= macros_.back().bytes, macroAt_.erase(macros_.back().key), macros_.pop_back();
}

bool Store::FindDef(const wstring& key, const std::shared_ptr<const Unit>& u, std::shared_ptr<const MacroDef>& out) {
  std::lock_guard l(mu_);
  auto it = macroAt_.find(key);
  if (it == macroAt_.end() || (!it->second->stays && it->second->u.lock() != u)) return false;
  macros_.splice(macros_.begin(), macros_, it->second);
  out = it->second->def;
  return true;
}
void Store::KeepDef(const wstring& key, const std::shared_ptr<const Unit>& u, const std::shared_ptr<const MacroDef>& d) {
  Keep({key, u, !u, {}, d, {}, 0});
}
bool Store::FindMade(const wstring& key, const std::shared_ptr<const Unit>& u, const std::function<const Unit*(const wstring&)>& now, MadeFile& out) {
  std::vector<std::pair<wstring, std::weak_ptr<const Unit>>> more;
  {
    std::lock_guard l(mu_);
    auto it = macroAt_.find(key);
    if (it == macroAt_.end() || (!it->second->stays && it->second->u.lock() != u)) return false;
    macros_.splice(macros_.begin(), macros_, it->second);
    out = it->second->made, more = it->second->more;
  }
  for (auto& [path, was] : more)
    if (auto k = was.lock(); !k || k.get() != now(path)) return false;
  return true;
}
void Store::KeepMade(const wstring& key, const std::shared_ptr<const Unit>& u, const Units& more, const MadeFile& m) {
  MacroEntry e{key, u, !u, {}, nullptr, m, 0};
  for (auto& [p, k] : more) e.more.emplace_back(p, k);
  Keep(std::move(e));
}

bool Store::Parent(const wstring& file, ParentOf& parent) {
  std::lock_guard l(mu_);
  auto it = parents_.find(file);
  if (it == parents_.end()) return false;
  parent = it->second;
  return true;
}

void Store::SetParent(const wstring& file, ParentOf parent) {
  std::lock_guard l(mu_);
  if (parents_.size() > 4000) parents_.clear();
  parents_[file] = std::move(parent);
}

// Reads the crate once, from its root down.
std::shared_ptr<const CrateIndex> Store::Kept(const Crate& c) {
  std::lock_guard l(mu_);
  auto it = crates_.find(c.root);
  return it == crates_.end() ? nullptr : it->second;
}

std::shared_ptr<const CrateIndex> Store::IndexOf(const Crate& c, const std::atomic<bool>* cancel) {
  if (auto x = Kept(c)) return x;
  std::shared_ptr<std::mutex> mine;
  {
    std::lock_guard l(mu_);
    auto& m = build_[c.root];
    if (!m) m = std::make_shared<std::mutex>();
    mine = m;
  }
  std::lock_guard building(*mine);  // (one builds it, the others wait)
  {
    std::lock_guard l(mu_);
    if (auto it = crates_.find(c.root); it != crates_.end()) return it->second;
  }
  auto x = std::make_shared<CrateIndex>();
  x->files.push_back({c.root, kNone, kNone});
  std::vector<uint8_t> dirMod{1};
  std::mutex mu;
  std::condition_variable more;
  size_t next = 0, busy = 0;
  // the calls of macros in modules, and the macros that may give impls
  struct Call {
    uint32_t file, pos;
    string name;
    MacroCall c;
    bool wrapped;
  };
  struct Macro {
    uint32_t file, pos;
    std::shared_ptr<const MacroDef> d;
  };
  std::vector<Call> calls;
  std::unordered_map<string, std::vector<Macro>> macroDefs;
  std::atomic<bool> lost{false};  // no memory for a part of it: no index, rather than one that misses things
  auto work = [&] {
    std::unique_lock l(mu);
    for (;;) {
      more.wait(l, [&] { return next < x->files.size() || !busy; });
      if (next >= x->files.size() || lost || (cancel && *cancel)) break;
      const uint32_t id = (uint32_t)next++;
      const wstring path = x->files[id].path;
      const bool beside = dirMod[id];
      busy++;
      l.unlock();
      try {
      string raw, text;
      Unit u;
      ParseOptions o;
      o.path = path, o.cancel = cancel;
      std::vector<CrateIndex::Impl> impls, macros;
      std::vector<CrateIndex::File> mods;
      std::vector<uint8_t> modDirs;
      std::vector<Call> myCalls;
      std::vector<Macro> myMacros;
      if (ReadAll(path, raw, 32u << 20) && DecodeText(raw, text) && RustFrontend()->Parse(text, o, u)) {
        raw = string();
        const Info in(std::make_shared<const Unit>(std::move(u)), nullptr);
        for (auto& i : in.impls) impls.push_back({i.trait, i.head, id, i.d});
        for (uint32_t k : in.calls) {
          const Import& m = in.u->imports[k];
          if (m.scope != kNone && IsImpl(in.u->decls[m.scope])) continue;
          MacroCall y;
          y.src.base = m.moduleSpan.end(), y.src.path = path, y.src.text = std::make_shared<const string>(Cut(text, y.src.base, m.span.end() - y.src.base));
          myCalls.push_back({id, m.span.pos, in.S(in.u->types[m.type].name), std::move(y), (m.flags & I_Restricted) != 0});
        }
        for (DeclId d : in.macros) {
          const Decl& m = in.u->decls[d];
          MacroSrc y;
          y.text = std::make_shared<const string>(Cut(text, m.body.pos, m.body.len)), y.base = m.body.pos, y.path = path;
          if (auto r = ReadMacro(std::move(y), in.S(m.name)); r && (r->gives & (MacroDef::Impl | MacroDef::MakesNames) || !r->calls.empty())) myMacros.push_back({id, m.nameSpan.pos, r});
        }
        for (uint32_t k : in.includes)
          if (const wstring f = IncludePath(in, k, path); IsFile(f)) mods.push_back({f, id, kNone}), modDirs.push_back(1);
        for (DeclId d = 0; d < in.u->decls.size(); d++) {
          const Decl& y = in.u->decls[d];
          if (y.flags & F_Off) continue;
          if (y.kind == DeclKind::Macro && y.flags & F_Exported) macros.push_back({Hash(Plain(in.S(y.name))), 0, id, d});
          if (y.kind != DeclKind::Namespace || !(y.flags & F_NoBody) || y.flags & F_Local) continue;
          const string& name = in.S(y.name);
          if (c.std && (name == "core_arch" || name == "core_simd" || name == "std_detect" || name == "tests")) continue;
          bool dm = false;
          for (const wstring& f : ModuleFiles(in, d, path, beside, dm))
            if (IsFile(f)) {
              mods.push_back({f, id, d}), modDirs.push_back(dm || PathName(f) == L"mod.rs");
              break;
            }
        }
      }
      if (!id && c.name == "serde_core")  // (see Check::InModule)
        for (const wchar_t* m : {L"de\\mod.rs", L"ser\\mod.rs"}) mods.push_back({PathJoin(PathParent(path), m), id, kNone}), modDirs.push_back(1);
      l.lock();
      x->impls.insert(x->impls.end(), impls.begin(), impls.end());
      x->macros.insert(x->macros.end(), macros.begin(), macros.end());
      calls.insert(calls.end(), std::make_move_iterator(myCalls.begin()), std::make_move_iterator(myCalls.end()));
      for (auto& m : myMacros) macroDefs[m.d->name].push_back(m);
      for (size_t k = 0; k < mods.size() && x->files.size() < 20000; k++) {
        if (std::any_of(x->files.begin(), x->files.end(), [&](auto& f) { return f.path == mods[k].path; })) continue;
        x->files.push_back(mods[k]), dirMod.push_back(modDirs[k]);
      }
      } catch (const std::bad_alloc&) {
        lost = true;
        if (!l.owns_lock()) l.lock();
      }
      busy--;
      more.notify_all();
    }
    more.notify_all();
  };
  job::Crew threads;
  const unsigned n = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u);
  for (unsigned k = 1; k < n; k++) threads.Add(work);
  work();
  threads.Join();
  if (lost) throw std::bad_alloc();
  if (cancel && *cancel) return nullptr;
  // What the macros make. It only says where to look: the names are followed again then (Check::ImplsFor).
  auto macroOf = [&](const string& name, uint32_t file, uint32_t pos) -> const Macro* {
    auto it = macroDefs.find(name);
    if (it == macroDefs.end()) return nullptr;
    const Macro* best = nullptr;
    for (auto& m : it->second)
      if (!best || (m.file == file && m.pos < pos && (best->file != file || m.pos > best->pos))) best = &m;
    return best;
  };
  std::atomic<size_t> turn{0};
  auto expand = [&] {
    std::vector<CrateIndex::Impl> impls;
    for (size_t k; (k = turn++) < calls.size() && !(cancel && *cancel);) try {
        const Call& y = calls[k];
        const Macro* m = macroOf(y.name, y.file, y.pos);
        if (!m) continue;
        const FindMacroFn find = [&](const std::vector<string>& p, const wstring*, const MacroDef& in) -> std::shared_ptr<const MacroDef> {
          const Macro* n = macroOf(p.back(), y.file, y.pos);
          if (n && n->file != y.file && in.src.path != y.c.src.path)  // (the one beside the macro that calls it)
            for (auto& o : macroDefs[p.back()])
              if (o.d->src.path == in.src.path) n = &o;
          return n ? n->d : nullptr;
        };
        auto made = Expand(y.c, m->d, find, cancel);
        if (!made) continue;
        Unit u;
        ParseOptions o;
        o.cancel = cancel;
        if (!RustFrontend()->Parse(*made->text, o, u)) continue;
        const Info in(std::make_shared<const Unit>(std::move(u)), nullptr);
        for (auto& i : in.impls) {
          if (y.wrapped)
            if (const auto* r = made->At(in.u->decls[i.d].span.pos); !r || r->src == 1) continue;
          impls.push_back({i.trait, i.head, y.file, kNone, y.pos});
        }
      } catch (const std::bad_alloc&) {
        lost = true;
      }
    std::lock_guard l(mu);
    x->impls.insert(x->impls.end(), impls.begin(), impls.end());
  };
  for (unsigned k = 1; k < n && calls.size() > 40; k++) threads.Add(expand);
  expand();
  threads.Join();
  if (lost) throw std::bad_alloc();
  if (cancel && *cancel) return nullptr;
  auto less = [](const CrateIndex::Impl& a, const CrateIndex::Impl& b) {
    return std::tie(a.trait, a.head, a.file, a.d, a.call) < std::tie(b.trait, b.head, b.file, b.d, b.call);
  };
  std::sort(x->impls.begin(), x->impls.end(), less), std::sort(x->macros.begin(), x->macros.end(), less);
  x->impls.erase(std::unique(x->impls.begin(), x->impls.end(), [&](auto& a, auto& b) { return !less(a, b) && !less(b, a); }), x->impls.end());
  x->impls.shrink_to_fit(), x->macros.shrink_to_fit(), x->files.shrink_to_fit();
  std::lock_guard l(mu_);
  crateBytes_ += x->Bytes();
  if (crateBytes_ > kIndexBytes) crates_.clear(), crateBytes_ = x->Bytes();
  crates_[c.root] = x;
  return x;
}

string Store::Report() {
  std::lock_guard l(mu_);
  return "files " + std::to_string(lru_.size()) + ": " + std::to_string(bytes_) + " bytes; macros " + std::to_string(macros_.size()) + ": " + std::to_string(macroBytes_) + " bytes; crates " + std::to_string(crates_.size()) + ": " + std::to_string(crateBytes_) + " bytes";
}

}  // namespace lang::rust

#ifdef GL_RUST_REPORT
namespace lang::rust {
string StoreReport() { return Store::Get()->Report(); }
}  // namespace lang::rust
#endif
