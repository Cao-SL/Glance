// Rust: files, modules, imports and paths (see check.h).
#pragma optimize("s", on)
#include "check.h"

namespace lang::rust {
using sv = std::string_view;

const char* const kPrims[P_Count] = {"bool", "char", "str", "i8", "i16", "i32", "i64", "i128", "isize", "u8", "u16", "u32", "u64", "u128", "usize", "f16", "f32", "f64", "f128"};

static uint64_t Key(const Item& i) { return Mix(Mix(i.k, i.f), i.d); }

Check::Check(const Workspace& w, FileId body, const std::atomic<bool>* cancel) : ws(w), cancel_(cancel), body_(body) {
  project = Project::For(ws.Root());
  store = Store::Get();
  Parsed p = ws.Bodies(body);
  if (!p) return;
  auto in = store->InfoOf(ws.PathOf(body), p.unit, p.text);
  files_[body] = in, b_ = in.get();
}

const Info* Check::File(FileId f) {
  if (f == kNone) return nullptr;
  auto [it, fresh] = files_.try_emplace(f);
  if (fresh) {
    if (ws.FrontendOf(f) == RustFrontend())
      if (auto u = ws.Stub(f)) {
        auto in = store->InfoOf(PathOf(f), u, nullptr);
        return (files_[f] = in).get();
      }
    return nullptr;
  }
  return it->second.get();
}

sv Check::NameOf(const Item& i) {
  if (i.k == Item::Prim) return kPrims[i.d];
  if (i.k != Item::Decl) return {};
  if (i.d == kNone) {
    const Home& h = HomeOf(i.f);
    if (h.parent && h.decl == kNone) return IEq(PathName(PathParent(PathOf(i.f))), L"de") ? "de" : "ser";  // (see InModule)
    if (h.parent) {
      const Item m = ModOf(h);
      const Info* p = File(m.f);
      return p && m.d < p->u->decls.size() ? sv(p->S(p->u->decls[m.d].name)) : sv();
    }
    auto c = CrateBy(h.crate);
    return c ? sv(c->name) : sv();
  }
  const Info* in = File(i.f);
  return in ? sv(in->S(in->u->decls[i.d].name)) : sv();
}

// ---------------------------------------------------------------- modules
wstring IncludePath(const Info& in, uint32_t import, const wstring& path) {
  wstring w = Widen(in.S(in.u->imports[import].module));
  std::replace(w.begin(), w.end(), L'/', L'\\');
  return FullPath(PathJoin(PathParent(path), w));
}

std::vector<wstring> ModuleFiles(const Info& in, DeclId d, const wstring& path, bool beside, bool& byPath) {
  const Decl& x = in.u->decls[d];
  const wstring dir = PathParent(path), file = PathName(path);
  wstring base = beside ? dir : PathJoin(dir, file.substr(0, file.find_last_of(L'.')));
  auto slashes = [](sv s) {
    wstring w = Widen(s);
    std::replace(w.begin(), w.end(), L'/', L'\\');
    return w;
  };
  std::vector<DeclId> around;
  for (DeclId p = x.parent; p != kNone; p = in.u->decls[p].parent)
    if (IsMod(in.u->decls[p])) around.push_back(p);
  for (size_t k = around.size(); k--;) {
    const Decl& m = in.u->decls[around[k]];
    base = PathJoin(base, slashes(m.type ? sv(in.S(in.u->types[m.type].name)) : Plain(in.S(m.name))));
  }
  byPath = x.type != 0;
  if (x.type) return {FullPath(PathJoin(around.empty() ? dir : base, slashes(in.S(in.u->types[x.type].name))))};
  const wstring n = Widen(Plain(in.S(x.name)));
  return {PathJoin(base, n + L".rs"), PathJoin(PathJoin(base, n), L"mod.rs")};
}

const Check::Home& Check::HomeOf(FileId f) {
  {
    auto [it, fresh] = homes_.try_emplace(f);
    if (!fresh) return it->second;
  }
  Home h;
  const wstring path = PathOf(f), dir = PathParent(path), name = PathName(path);
  const std::vector<uint32_t> crates = project->CratesOf(path);
  for (uint32_t c : crates)
    if (IEq(CrateBy(c)->root, path)) {
      h.crate = c, h.done = true;
      return homes_[f] = h;
    }
  Store::ParentOf was, keep;
  auto from = [&](const wstring& parent) {  // does it have a `mod x;` for this file?
    if (IEq(parent, path) || !project->Exists(parent)) return false;
    const FileId p = ws.FileAt(parent);
    const Info* in = File(p);
    if (!in) return false;
    const Home up = HomeOf(p);
    if (up.crate == kNone) return false;  // (a circle)
    if (was.path.size() && in->u == was.u.lock() && was.dir == up.dirMod) {
      h.crate = up.crate, h.parent = {Item::Decl, p, was.in}, h.decl = was.decl, h.dirMod = was.dirMod, h.included = was.included, h.done = true;
      return true;
    }
    keep = {parent, in->u, kNone, kNone, true, false, up.dirMod};
    for (uint32_t k : in->includes)
      if (IEq(IncludePath(*in, k, parent), path)) {
        h.crate = up.crate, h.parent = {Item::Decl, p, in->u->imports[k].scope}, h.done = h.included = true;
        keep.in = h.parent.d, keep.included = true;
        return true;
      }
    DeclId found = kNone;
    bool byPath = false;
    for (DeclId d = 0; d < in->u->decls.size() && (found == kNone || in->u->decls[found].flags & F_Off); d++) {
      const Decl& x = in->u->decls[d];
      if (x.kind != DeclKind::Namespace || !(x.flags & F_NoBody)) continue;
      if (!x.type && !IEq(Widen(Plain(in->S(x.name))) + L".rs", name) && !IEq(name, L"mod.rs")) continue;
      for (auto& m : ModuleFiles(*in, d, parent, up.dirMod, byPath))
        if (IEq(m, path)) {
          found = d;
          break;
        }
    }
    if (found == kNone) return false;
    h.crate = up.crate, h.parent = ModuleOf(p, in->u->decls[found].parent), h.decl = found, h.done = true;
    h.dirMod = in->u->decls[found].type || IEq(name, L"mod.rs");
    if (h.parent.f == p) keep.in = h.parent.d, keep.decl = found, keep.dirMod = h.dirMod;
    else keep.u.reset();
    return true;
  };
  if (store->Parent(path, was)) {
    const wstring at = was.path;
    if (from(at)) {
      if (!keep.path.empty()) store->SetParent(path, std::move(keep));
      return homes_[f] = h;
    }
    was = {};
  }
  wstring base = IEq(name, L"mod.rs") ? PathParent(dir) : dir;
  for (int up = 0; up < 4 && !h.done && base.size() > 3; up++) {
    std::vector<wstring> tries{PathJoin(base, L"mod.rs"), base + L".rs", PathJoin(base, L"lib.rs"), PathJoin(base, L"main.rs")};
    for (uint32_t c : crates)
      if (const wstring& r = CrateBy(c)->root; IEq(PathParent(r), base)) tries.push_back(r);
    for (auto& t : tries)
      if (from(t)) {
        store->SetParent(path, std::move(keep));
        return homes_[f] = h;
      }
    base = PathParent(base);
  }
  for (uint32_t c : crates) {  // #[path]
    auto x = store->IndexOf(*CrateBy(c), cancel_);
    if (!x) break;
    for (auto& k : x->files)
      if (k.parent != kNone && IEq(k.path, path) && from(x->files[k.parent].path)) {
        store->SetParent(path, std::move(keep));
        return homes_[f] = h;
      }
  }
  for (uint32_t c : crates)
    if (auto x = CrateBy(c); x->name == "serde_core" && IEq(name, L"mod.rs") && IEq(PathParent(dir), PathParent(x->root)) && (IEq(PathName(dir), L"de") || IEq(PathName(dir), L"ser"))) {
      h = {c, RootOf(c), kNone, true, true};
      return homes_[f] = h;
    }
  h.crate = project->CrateAt(path), h.done = true;
  return homes_[f] = h;
}

Item Check::ModuleOf(FileId f, DeclId d) {
  const Info* in = File(f);
  if (!in) return {};
  for (; d != kNone; d = in->u->decls[d].parent)
    if (IsMod(in->u->decls[d])) return {Item::Decl, f, d};
  if (IsMade(f)) return HomeOf(f).parent;  // what a macro makes stands in the module of its call
  return {Item::Decl, f, kNone};
}

Item Check::ParentModule(const Item& m) {
  if (m.d == kNone) {
    const Home h = HomeOf(m.f);
    return h.included ? ParentModule(h.parent) : h.parent;
  }
  return ModuleOf(m.f, D(m).parent);
}
Item Check::Included(FileId f, uint32_t import) {
  auto [it, fresh] = moduleFiles_.try_emplace(1ull << 62 | (uint64_t)f << 32 | import);
  if (fresh) {
    const Item r = FindIncluded(f, import);
    moduleFiles_[1ull << 62 | (uint64_t)f << 32 | import] = r;  // (bit 63: the files of macros)
    return r;
  }
  return it->second;
}
Item Check::FindIncluded(FileId f, uint32_t import) {
  const Info* in = File(f);
  const wstring path = IncludePath(*in, import, PathOf(f));
  if (!project->Exists(path)) return {};
  const FileId to = ws.FileAt(path);
  if (to == kNone || to == f || !File(to)) return {};
  Home h{CrateOf(f), {Item::Decl, f, File(f)->u->imports[import].scope}, kNone, true, true, true};
  if (Home& now = homes_[to]; !now.done) now = std::move(h);
  return {Item::Decl, to, kNone};
}

const Crate* Check::CrateBy(uint32_t id) {
  if (id == kNone) return nullptr;
  if (id >= crates_.size()) crates_.resize(id + 16);
  CrateNow& k = crates_[id];
  if (!k.asked) {
    k.c = project->Get(id);
    k.asked = k.c != nullptr;
    if (k.c) k.own = PathUnder(k.c->root, ws.Root());
  }
  return k.c.get();
}

bool Check::OwnFile(FileId f) {
  auto [it, fresh] = ownFiles_.try_emplace(f, false);
  if (fresh) it->second = PathUnder(PathOf(f), ws.Root());
  return it->second;
}

FileId Check::IndexFile(const CrateIndex& x, uint32_t file) {
  constexpr FileId kUnknown = kNone - 1;
  auto& v = indexFiles_[&x];
  if (v.empty()) v.resize(x.files.size(), kUnknown);
  return v[file] == kUnknown ? v[file] = ws.FileAt(x.files[file].path) : v[file];
}

Item Check::RootOf(uint32_t crate) {
  const Crate* c = CrateBy(crate);
  if (!c) return {};
  if (!crates_[crate].rooted) {
    const FileId f = ws.FileAt(c->root);
    crates_[crate].root = f, crates_[crate].rooted = true;
  }
  const FileId f = crates_[crate].root;
  if (f == kNone) return {};
  Home& h = homes_[f];
  if (!h.done) h = {crate, {}, kNone, true, true};
  return {Item::Decl, f, kNone};
}

Item Check::CrateRoot(FileId f) { return RootOf(CrateOf(f)); }

Item Check::ModuleFile(const Item& mod) {
  if (mod.d == kNone || !(D(mod).flags & F_NoBody)) return mod;
  auto [it, fresh] = moduleFiles_.try_emplace((uint64_t)mod.f << 32 | mod.d);
  if (fresh) {
    const Item r = FindModuleFile(mod);
    moduleFiles_[(uint64_t)mod.f << 32 | mod.d] = r;
    return r;
  }
  return it->second ? it->second : mod;
}
Item Check::FindModuleFile(const Item& mod) {
  // (mod x; that a macro makes stands beside the file of the call; one called in mod y { } is left alone)
  if (IsMade(mod.f) && ModuleOf(mod.f, kNone).d != kNone) return mod;
  const Info& in = *File(mod.f);
  bool byPath = false;
  const bool beside = HomeOf(mod.f).dirMod;
  for (auto& m : ModuleFiles(in, mod.d, PathOf(mod.f), beside, byPath)) {
    if (!project->Exists(m)) continue;
    const FileId f = ws.FileAt(m);
    if (f == kNone) continue;
    Home& h = homes_[f];
    if (!h.done) h = {CrateOf(mod.f), ModuleOf(mod.f, D(mod).parent), mod.d, byPath || IEq(PathName(m), L"mod.rs"), true, false, IsMade(mod.f) ? mod.f : kNone};
    return {Item::Decl, f, kNone};
  }
  return mod;
}

DeclId Check::ScopeAt(const Info& in, uint32_t pos) {
  auto& ds = in.u->decls;
  auto it = std::upper_bound(ds.begin(), ds.end(), pos, [](uint32_t p, const Decl& d) { return p < d.span.pos; });
  DeclId d = it == ds.begin() ? kNone : (DeclId)(it - ds.begin() - 1);
  for (int n = 0; d != kNone && n < 100000; n++) {
    const Decl& x = ds[d];
    const bool minor = x.kind == DeclKind::Local || x.kind == DeclKind::Label || x.kind == DeclKind::Param;
    if (!minor && x.span.has(pos)) {
      // (a block stands in front of the first item in it, which can be behind this place)
      for (bool in2 = !IsMod(x) && x.flags & (F_Local | F_Implicit) || IsFn(x.kind) || x.kind == DeclKind::Variable; in2;) {
        in2 = false;
        const auto [b, e] = in.Kids(d);
        for (auto k = b; k != e && !in2; ++k)
          if (IsBlock(ds[*k]) && ds[*k].span.has(pos)) d = *k, in2 = true;
      }
      return d;
    }
    // (a block with items is no parent of the locals in it)
    if (minor || x.flags & F_Local) d--;
    else d = x.parent;
  }
  return kNone;
}

bool Check::FitsNs(const Info& in, DeclId d, uint8_t ns) {
  const Decl& x = in.u->decls[d];
  switch (x.kind) {
    case DeclKind::Struct: return ns & (x.flags & F_Value ? N_Type | N_Value : N_Type);
    case DeclKind::Enum: case DeclKind::Interface: case DeclKind::TypeAlias: return ns & N_Type;
    case DeclKind::Namespace: return IsMod(x) && ns & N_Type;
    case DeclKind::EnumMember: return ns & (N_Type | N_Value);
    case DeclKind::Function: return ns & (x.flags & F_ProcMacro ? N_Value | N_Macro : N_Value);
    case DeclKind::Method: case DeclKind::Variable: return ns & N_Value;
    case DeclKind::Field: return ns & N_Value && x.flags & F_Const;
    case DeclKind::TypeParam: return ns & (x.flags & F_Const ? N_Value : N_Type) && !(x.flags & F_Lifetime);
    case DeclKind::Macro: return ns & N_Macro;
    default: return false;
  }
}

// The cfg attributes in this part of the text, with what is known of the crate's features.
Tri Check::Cfg(FileId f, uint32_t from, uint32_t to) {
  auto text = TextOf(f);
  if (!text || from >= to || to > text->size()) return Tri::Maybe;
  const sv s = Cut(*text, from, std::min(to - from, 4000u));
  if (s.find("cfg") == sv::npos) return Tri::Yes;
  Unit u;
  Interner in(u, 64);
  Lexed l;
  Lex(s, u, in, nullptr, l);
  const uint32_t crate = CrateOf(f);
  bool strict = false;
  const std::function<Tri(sv)> feature = [&](sv n) {
    const Tri t = n.starts_with("cfg ") ? Tri::Maybe : project->Feature(crate, n);
    return strict && t == Tri::Maybe ? Tri::No : t;
  };
  Tri r = Tri::Yes;
  for (uint32_t i = 0; i + 1 < l.count && l.toks[i].kind == T_Pound && l.toks[i + 1].kind == T_LBracket;) {
    const uint32_t end = std::min(l.toks[i + 1].aux, l.count), a = i + 2;
    if (a + 1 < end && s.substr(l.toks[a].pos, l.toks[a].len) == "cfg" && l.toks[a + 1].kind == T_LParen) {
      uint32_t k = a + 2;
      Tri v = EvalCfg(s, l.toks, k, std::min(end, l.toks[a + 1].aux), &feature);
      if (v == Tri::Maybe) {
        strict = true, k = a + 2;
        if (EvalCfg(s, l.toks, k, std::min(end, l.toks[a + 1].aux), &feature) == Tri::Yes) v = Tri::Yes;
        strict = false;
      }
      r = std::min(r, v);
    }
    i = std::max(end + 1, i + 1);
  }
  return r;
}

// #![no_std], or what a cfg_attr says about it
bool Check::NoStd(uint32_t crate) {
  auto [it, fresh] = noStd_.try_emplace(crate, false);
  if (!fresh) return it->second;
  auto c = CrateBy(crate);
  if (!c || c->std) return false;
  const Item root = RootOf(crate);
  auto text = root ? TextOf(root.f) : nullptr;
  if (!text) return false;
  size_t at = 0, from = 0;
  for (;; at++) {  // (not in the text of a comment)
    at = text->find("no_std", at);
    if (at == string::npos) return false;
    from = text->rfind('\n', at) + 1;
    if (text->compare(from, 3, "#![") == 0) break;
  }
  const sv s = Cut(*text, from + 3, at - from - 3);
  if (s.find("cfg_attr") == sv::npos) return noStd_[crate] = true;
  Unit u;
  Interner in(u, 64);
  Lexed l;
  Lex(s, u, in, nullptr, l);
  const std::function<Tri(sv)> feature = [&](sv n) { return project->Feature(crate, n); };
  uint32_t k = 2;
  return noStd_[crate] = l.count > 3 && EvalCfg(s, l.toks, k, l.count, &feature) == Tri::Yes;
}

Tri Check::On(const Item& i) {
  if (i.k != Item::Decl || i.d == kNone) return Tri::Yes;
  const Decl& x = D(i);
  if (x.flags & F_Off) return Tri::No;
  if (!(x.flags & F_Cfg)) return Tri::Yes;
  auto [it, fresh] = live_.try_emplace(Key(i), Tri::Maybe);
  if (!fresh) return it->second;
  const Info* in = IsMade(i.f) ? nullptr : File(i.f);
  const uint64_t of = in ? Mix(project->Id(), CrateOf(i.f)) : 0;
  Tri on;
  if (in && in->Cfg(i.d, of, on)) return live_[Key(i)] = on;
  on = Cfg(i.f, x.span.pos, x.nameSpan.len ? x.nameSpan.pos : x.span.end());
  if (in && TextOf(i.f)) in->KeepCfg(i.d, of, on);
  return live_[Key(i)] = on;
}

void Check::Prefer(Items& v) {
  if (v.size() < 2) return;
  for (auto& i : v)
    if (On(i) == Tri::Yes) {
      std::erase_if(v, [&](auto& o) { return On(o) != Tri::Yes; });
      return;
    }
}

Tri Check::OnImport(FileId f, uint32_t import) {
  const Import& m = File(f)->u->imports[import];
  if (m.flags & I_Off) return Tri::No;
  if (!(m.flags & I_Cfg)) return Tri::Yes;
  const uint64_t key = Mix(Mix(5, f), import);
  auto [it, fresh] = live_.try_emplace(key, Tri::Maybe);
  if (!fresh) return it->second;
  const Info* in = IsMade(f) ? nullptr : File(f);
  const uint64_t of = in ? Mix(project->Id(), CrateOf(f)) : 0;
  if (Tri on; in && in->Cfg(import | Info::kImport, of, on)) return live_[key] = on;
  // (the attributes are in front of its span)
  auto text = TextOf(f);
  if (!text) return Tri::Maybe;
  uint32_t from = m.span.pos;
  while (from) {
    uint32_t p = from;
    while (p && isspace((unsigned char)(*text)[p - 1])) p--;
    if (!p || (*text)[p - 1] != ']') break;
    int depth = 0;
    while (p) {
      const char c = (*text)[--p];
      if (c == ']') depth++;
      if (c == '[' && !--depth) break;
    }
    if (!p || (*text)[p - 1] != '#') break;
    from = p - 1;
  }
  const Tri on = Cfg(f, from, m.span.pos);
  if (in) in->KeepCfg(import | Info::kImport, of, on);
  return live_[key] = on;
}

// Types that core makes with macros in a file: f: 0 NonZero<d>, 1 Atomic<d>, 2 an iterator of &str, 3 one of (usize, &str).
static Item MadeByCore(sv name, const wstring& path) {
  auto prim = [&](sv n, uint32_t f) -> Item {
    string s(n);
    for (char& c : s) c = (char)tolower((unsigned char)c);
    if (s == "ptr") return {};
    for (uint32_t p = 0; p < P_Count; p++)
      if (s == kPrims[p] && n != s) return {Item::Made, f, p};
    return {};
  };
  if (name.starts_with("NonZero") && path.ends_with(L"\\num\\nonzero.rs")) return prim(name.substr(7), 0);
  if (name.starts_with("Atomic") && path.ends_with(L"\\sync\\atomic.rs")) return prim(name.substr(6), 1);
  if (path.ends_with(L"\\str\\iter.rs")) {
    if (name.ends_with("MatchIndices")) return {Item::Made, 3, 0};
    for (sv n : {"Split", "RSplit", "SplitN", "RSplitN", "SplitTerminator", "RSplitTerminator", "Matches", "RMatches"})
      if (n == name) return {Item::Made, 2, 0};
  }
  return {};
}

Item Check::Child(const Item& of, sv name, uint8_t ns) {
  const Info* in = File(of.f);
  if (!in) return {};
  Item off;
  Tri offOn = Tri::No;
  const uint32_t h = Hash(Plain(name));
  for (auto it = std::lower_bound(in->names.begin(), in->names.end(), std::make_pair(h, 0u)); it != in->names.end() && it->first == h; ++it) {
    const Decl& x = in->u->decls[it->second];
    if (x.parent != of.d || !FitsNs(*in, it->second, ns) || Plain(in->S(x.name)) != Plain(name)) continue;
    const Item i{Item::Decl, of.f, it->second};
    const Tri on = On(i);
    if (on == Tri::Yes) return i;
    if (!off || on > offOn) off = i, offOn = on;
  }
  if (!off && !in->calls.empty() && of.d != kNone && IsImpl(in->u->decls[of.d]))
    EachMade(of, h, MacroDef::Any, [&](FileId f) {
      if (const Item i = MadeImpl(f)) off = Child(i, name, ns);
      return !off;
    });
  return off;
}

static void Put(Items& out, const Item& i) {
  if (i && std::find(out.begin(), out.end(), i) == out.end()) out.push_back(i);
}

uint32_t Check::TypeChildren(const Item& i, std::vector<DeclId>& out) {
  out.clear();
  const Info* in = i.k == Item::Decl && i.d != kNone ? File(i.f) : nullptr;
  if (!in) return 0;
  const auto [b, e] = in->Kids(i.d);
  for (auto k = b; k != e; ++k) {
    const Decl& x = in->u->decls[*k];
    if (x.kind == DeclKind::TypeParam && !(x.flags & F_Lifetime)) out.push_back(*k);
  }
  return (uint32_t)out.size();
}

// What `name` is in a module, as seen from the module `from`.
void Check::InModule(const Item& m0, sv name, uint8_t ns, const Item& from, Items& out, int depth) {
  if (!m0 || depth > 40 || Stop() || TooDeep()) return void(circles_++);
  const Item m = ModuleFile(m0);
  const Info* in = File(m.f);
  if (!in) return;
  const uint32_t h = Hash(Plain(name));
  const uint64_t key = Mix(Mix(Mix(Key(m), h), ns), Key(from));
  if (auto it = memo_.find(key); it != memo_.end()) {
    for (auto& i : it->second) Put(out, i);
    return;
  }
  if (!busyModules_.insert(key).second) return void(circles_++);
  Items r;
  const uint32_t circles = circles_;
  uint8_t got = 0;
  // its own
  for (auto it = std::lower_bound(in->names.begin(), in->names.end(), std::make_pair(h, 0u)); it != in->names.end() && it->first == h; ++it) {
    const Decl& x = in->u->decls[it->second];
    if (x.parent != m.d || x.flags & F_Off || Plain(in->S(x.name)) != Plain(name)) continue;
    if (x.kind == DeclKind::Macro && !(x.flags & F_ByPath)) continue;
    if (!FitsNs(*in, it->second, ns) || !Live({Item::Decl, m.f, it->second})) continue;
    for (uint8_t n : {N_Type, N_Value, N_Macro})
      if (FitsNs(*in, it->second, n)) got |= n;
    r.push_back({Item::Decl, m.f, it->second});
  }
  if (r.size() > 1) {
    for (uint8_t n : {N_Type, N_Value, N_Macro}) {
      Items v, o;
      for (auto& i : r) (FitsNs(*in, i.d, n) ? v : o).push_back(i);
      if (v.size() < 2) continue;
      Prefer(v);
      r = std::move(v), r.insert(r.end(), o.begin(), o.end());
    }
  }
  for (auto& i : r) i = ModuleFile(i);
  // named imports
  const Item self = IsMade(m.f) ? ModuleOf(m.f, m.d) : m;
  const bool inside = [&] {  // from is in m
    Item p = from;
    for (int n = 0; p && n < 30; n++, p = ParentModule(p))
      if (p == self) return true;
    return !from;
  }();
  const uint32_t mine = CrateOf(m.f);
  const bool sameCrate = !from || inside || CrateOf(from.f) == mine;
  auto seen = [&](const Import& u) {
    if (u.kind != ImportKind::Reexport) return inside;
    return !(u.flags & I_Restricted) || sameCrate;
  };
  for (const Tri on : {Tri::Yes, Tri::Maybe}) {  // (those that need a feature that is not on count when there are no others)
    if (!(ns & ~got) || (on == Tri::Maybe && !r.empty())) break;
    for (auto it = std::lower_bound(in->uses.begin(), in->uses.end(), std::make_pair(h, 0u)); it != in->uses.end() && it->first == h; ++it) {
      const Import& u = in->u->imports[it->second];
      if (u.scope != m.d || Plain(in->S(u.alias)) != Plain(name) || (depth && !seen(u)) || OnImport(m.f, it->second) != on) continue;
      Items t;
      for (uint8_t n : {N_Type, N_Value, N_Macro})
        if (n & ns & ~got) UseTarget(m.f, it->second, n, t, depth + 1);
      if (t.empty() && !(ns == N_Macro)) t.push_back({Item::Use, m.f, it->second});
      for (auto& i : t) Put(r, i);
    }
  }
  if (r.empty())
    for (uint32_t k : in->includes)
      if (in->u->imports[k].scope == m.d && LiveImport(m.f, k))
        if (const Item i = Included(m.f, k)) InModule(i, name, ns, from, r, depth + 1);
  if (ns & (N_Type | N_Value) && !in->calls.empty() && std::all_of(r.begin(), r.end(), [](auto& i) { return i.k == Item::Use; })) {  // what macros make here
    Items g;  // (serde: pub use serde_derive::Serialize is the derive only, the trait comes from a macro)
    EachMade(m, h, MacroDef::Any & ~MacroDef::Impl, [&](FileId f) {
      InModule({Item::Decl, f, kNone}, name, ns, from, g, depth + 1);
      return !Stop();
    });
    if (std::any_of(g.begin(), g.end(), [](auto& i) { return i.k != Item::Use; })) r = std::move(g);
    else if (r.empty()) r = std::move(g);
  }
  // the macros of the whole crate that are exported
  auto exported = [&] {
    if (!(ns & N_Macro && r.empty() && m.d == kNone && !HomeOf(m.f).parent)) return;
    auto look = [&](FileId f) {
      const Info* x = File(f);
      if (!x) return;
      for (auto it = std::lower_bound(x->names.begin(), x->names.end(), std::make_pair(h, 0u)); it != x->names.end() && it->first == h; ++it)
        if (const Decl& y = x->u->decls[it->second]; y.kind == DeclKind::Macro && y.flags & F_Exported && !(y.flags & (F_Off | F_ByPath)) && x->S(y.name) == name)
          Put(r, {Item::Decl, f, it->second});
    };
    auto [known, fresh] = exported_.try_emplace(m.f);
    if (fresh) {
      std::vector<Exported> v;
      auto all = [&](FileId f, auto&& self, uint32_t n) -> void {
        const Info* x = File(f);
        if (!x || n > 3) return;
        for (DeclId d = 0; d < x->u->decls.size(); d++) {
          const Decl& y = x->u->decls[d];
          if (y.kind == DeclKind::Macro && y.flags & F_Exported && !(y.flags & (F_Off | F_ByPath))) v.push_back({Hash(Plain(x->S(y.name))), n, {Item::Decl, f, d}});
          if (y.kind == DeclKind::Namespace && (y.flags & (F_MacroUse | F_NoBody | F_Off)) == (F_MacroUse | F_NoBody))
            if (const Item t = ModuleFile({Item::Decl, f, d}); t.d == kNone) self(t.f, self, n + 1);
        }
      };
      all(m.f, all, 0);
      std::stable_sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.name != b.name ? a.name < b.name : a.depth < b.depth; });
      exported_[m.f] = std::move(v);
    }
    const auto& v = exported_[m.f];
    auto at = std::lower_bound(v.begin(), v.end(), h, [](auto& a, uint32_t q) { return a.name < q; });
    for (auto k = at; k != v.end() && k->name == h && k->depth == at->depth; ++k)
      if (NameOf(k->item) == name) Put(r, k->item);
    auto c = CrateBy(mine);
    if (r.empty() && c) {
      if (PathUnder(c->root, ws.Root())) {
        std::vector<DeclRef> v;
        ws.DeclsNamed(name, RustFrontend(), v, 200);
        for (auto& x : v) {
          const Info* i = File(x.file);
          if (!i) continue;
          // (the ids of the file asked about are those of its bodies)
          const DeclId d = x.file == body_ ? kNone : x.decl;
          if (d == kNone) {
            look(x.file);
            continue;
          }
          if (d >= i->u->decls.size()) continue;
          const Decl& y = i->u->decls[d];
          if (y.kind == DeclKind::Macro && y.flags & F_Exported && !(y.flags & F_ByPath) && CrateOf(x.file) == mine) Put(r, {Item::Decl, x.file, d});
        }
      } else if (name.size() > 1) {
        auto [it, fresh] = indexes_.try_emplace(mine);
        if (fresh) it->second = store->IndexOf(*c, cancel_);
        if (auto x = it->second)
          for (auto k = std::lower_bound(x->macros.begin(), x->macros.end(), h, [](auto& a, uint32_t v) { return a.trait < v; }); k != x->macros.end() && k->trait == h; ++k)
            look(ws.FileAt(x->files[k->file].path));
      }
    }
  };
  const bool std = [&] {
    auto c = CrateBy(mine);
    return c && c->std;
  }();
  if (std) exported();
  const bool only = std::all_of(r.begin(), r.end(), [](auto& i) { return i.k == Item::Use; });
  // what globs bring
  if ((r.empty() || only) || (ns & (ns - 1) && !in->globs.empty() && r.size() == 1)) {
    Items g;
    for (uint32_t k : in->globs) {
      const Import& u = in->u->imports[k];
      if (u.scope != m.d || (depth && !seen(u)) || Stop() || !LiveImport(m.f, k)) continue;
      Found t;
      const Item scope{Item::Decl, m.f, m.d};
      if (!Resolve(PathOfType(*in->u, u.type), scope, N_Type, u.span.pos, t, depth + 1)) continue;
      for (const Item& i : t.items) {
        if (IsModule(i)) {
          Items sub;
          InModule(i, name, ns, m, sub, depth + 1);
          for (auto& x : sub) {
            if (x.k == Item::Use) continue;
            if (x.k == Item::Decl && x.d != kNone) {  // may it be seen from here?
              const Decl& y = D(x);
              if (y.flags & F_Private && y.kind != DeclKind::EnumMember) {
                const Item home = ModuleOf(x.f, y.parent);
                bool ok = false;
                Item p = m;
                for (int n = 0; p && n < 30 && !ok; n++, p = ParentModule(p)) ok = p == home;
                if (!ok) continue;
              }
              if (y.flags & F_Internal && CrateOf(x.f) != mine) continue;
            }
            Put(g, x);
          }
        } else if (Is(i, DeclKind::Enum) && ns & (N_Type | N_Value)) {
          Put(g, Child(i, name, ns));
        }
      }
    }
    if (only && !g.empty()) r.clear();
    for (auto& i : g) {
      if (!r.empty() && i.k == Item::Decl && i.d != kNone) {  // what is named itself comes first
        bool hidden = false;
        for (uint8_t n : {N_Type, N_Value, N_Macro})
          if (got & n && FitsNs(*File(i.f), i.d, n)) hidden = true;
        if (hidden) continue;
      }
      Put(r, i);
    }
  }
  if (r.empty() && ns & N_Type && !IsMade(m.f))
    if (auto c = CrateBy(mine); c && c->std && m.d == kNone) Put(r, MadeByCore(name, PathOf(m.f)));
  if (!std) exported();
  // The roots of serde and serde_core are the body of a macro. Everybody uses them, so what is in it is said here.
  if (r.empty() && m.d == kNone)
    if (auto c = CrateBy(mine); c && c->pkg && (c->name == "serde" || c->name == "serde_core") && IEq(c->root, PathOf(m.f))) {
      if (c->name == "serde") {
        if (const uint32_t o = project->Extern(mine, "serde_core"); o != kNone) InModule(RootOf(o), name, ns, {}, r, depth + 1);
      } else if (ns & N_Type) {
        const bool de = name.starts_with("De") || name == "de";
        if (de || name == "ser" || name == "Serialize" || name == "Serializer") {
          const FileId f = ws.FileAt(PathJoin(PathParent(c->root), de ? L"de\\mod.rs" : L"ser\\mod.rs"));
          if (File(f)) {
            homes_[f] = {mine, m, kNone, true, true};
            if (name.size() < 4) Put(r, {Item::Decl, f, kNone});
            else Put(r, Child({Item::Decl, f, kNone}, name, N_Type));
          }
        }
      }
    }
  if (r.empty() && m.d == kNone && !IsMade(m.f))
    if (const Home up = HomeOf(m.f); up.included) InModule(up.parent, name, ns, from, r, depth + 1);
  busyModules_.erase(key);
  if (!Stop() && (circles_ == circles || busyModules_.empty())) memo_[key] = r;  // (inside a circle the answer may be a part of it)
  for (auto& i : r) Put(out, i);
}

void Check::UseTarget(FileId f, uint32_t import, uint8_t ns, Items& out, int depth) {
  const Info* in = File(f);
  if (!in || depth > 40 || Stop()) return;
  const Import& m = in->u->imports[import];
  const uint64_t key = Mix(Mix(Mix(77, f), import), ns);
  if (!busyModules_.insert(key).second) return void(circles_++);
  if (m.kind == ImportKind::Default) {
    if (ns & N_Type) {
      const string& n = in->S(m.name);
      Put(out, n == "self" ? CrateRoot(f) : RootOf(project->Extern(CrateOf(f), n)));
    }
  } else {
    Found r;
    const Item scope{Item::Decl, f, m.scope};
    if (Resolve(PathOfType(*in->u, m.type), scope, ns, m.span.pos, r, depth + 1))
      for (auto& i : r.items) Put(out, i);
    if (const sv n = in->S(m.name); out.empty() && ns & N_Type && m.name && m.name == m.alias)  // use a_crate;
      if (const Path p = PathOfType(*in->u, m.type); p.segs.size() == 1 && !p.self) Put(out, RootOf(project->Extern(CrateOf(f), n)));
    if (out.empty() && ns & N_Macro && !m.module) Put(out, FindMacro(in->S(m.name), scope, m.span.pos));
  }
  busyModules_.erase(key);
}

// ---------------------------------------------------------------- names from the inside out
bool Check::SameHand(uint32_t a, uint32_t b) {
  if (!IsMade(body_)) return true;
  const Expansion& x = *MadeBy(body_).x;
  const auto *p = x.Around(a), *q = x.Around(b);
  return !p || !q || p->ctx == q->ctx;
}

Item Check::LocalAt(sv name, uint32_t pos) {
  if (!b_) return {};
  const Info& in = *b_;
  const Expansion* made = IsMade(body_) ? MadeBy(body_).x.get() : nullptr;
  const Expansion::Run* run = made ? made->Around(pos) : nullptr;
  DeclId fn = kNone;  // locals do not reach into functions
  for (DeclId d = ScopeAt(in, pos); d != kNone; d = in.u->decls[d].parent)
    if (const Decl& x = in.u->decls[d]; (IsFn(x.kind) && x.name) || x.kind == DeclKind::Variable || x.kind == DeclKind::Field || IsImpl(x)) {
      fn = d;
      break;
    }
  const uint32_t from = fn == kNone ? 0 : in.u->decls[fn].span.pos;
  const uint32_t h = Hash(Plain(name));
  DeclId best = kNone;
  for (auto it = std::lower_bound(in.locals.begin(), in.locals.end(), std::make_pair(h, 0u)); it != in.locals.end() && it->first == h; ++it) {
    const Decl& x = in.u->decls[it->second];
    if (x.span.pos < from || !x.visible.has(pos) || in.S(x.name) != name || (run && !SameHand(x.nameSpan.pos, pos))) continue;
    if (best != kNone && in.u->decls[best].flags & x.flags & F_Cfg && On({Item::Decl, body_, best}) == Tri::Yes && On({Item::Decl, body_, it->second}) != Tri::Yes)
      continue;  // #[cfg(a)] let x = ..; #[cfg(not(a))] let x = ..;
    if (best == kNone || !(x.flags & F_Off) || in.u->decls[best].flags & F_Off) best = it->second;
  }
  if (best == kNone && run && run->ctx)  // in a macro that is defined in the function: what is seen from there
    for (auto& r : made->runs)
      if (r.pos == run->pos && !r.ctx && r.src == run->src) return LocalAt(name, r.at);
  return best == kNone ? Item() : Item{Item::Decl, body_, best};
}

// A crate by its name: extern crate a as b; at the top counts before what the package says.
void Check::External(FileId f, sv name, Items& out) {
  const uint32_t h = Hash(Plain(name));
  if (const Item root = CrateRoot(f))
    if (const Info* r = File(root.f))
      for (auto it = std::lower_bound(r->uses.begin(), r->uses.end(), std::make_pair(h, 0u)); it != r->uses.end() && it->first == h; ++it)
        if (const Import& u = r->u->imports[it->second]; u.kind == ImportKind::Default && u.scope == kNone && r->S(u.alias) == name && LiveImport(root.f, it->second))
          UseTarget(root.f, it->second, N_Type, out);
  if (out.empty())
    if (const uint32_t c = project->Extern(CrateOf(f), name); c != kNone) Put(out, RootOf(c));
}

void Check::Visible(const Item& scope, sv name, uint8_t ns, uint32_t pos, Items& out) {
  const Info* in = File(scope.f);
  if (!in) return;
  const uint32_t h = Hash(Plain(name));
  const Item module = ModuleOf(scope.f, scope.d);
  for (DeclId d = scope.d; d != kNone && !(d == module.d && scope.f == module.f); d = in->u->decls[d].parent) {
    const Decl& x = in->u->decls[d];
    const auto [b, e] = in->Kids(d);
    if (IsBlock(x)) {
      for (auto it = std::lower_bound(in->names.begin(), in->names.end(), std::make_pair(h, 0u)); it != in->names.end() && it->first == h; ++it)
        if (const Decl& y = in->u->decls[it->second]; y.parent == d && y.kind != DeclKind::Macro && FitsNs(*in, it->second, ns) && Plain(in->S(y.name)) == Plain(name))
          Put(out, {Item::Decl, scope.f, it->second});
      if (out.empty())
        for (auto it = std::lower_bound(in->uses.begin(), in->uses.end(), std::make_pair(h, 0u)); it != in->uses.end() && it->first == h; ++it)
          if (in->u->imports[it->second].scope == d && Plain(in->S(in->u->imports[it->second].alias)) == Plain(name)) UseTarget(scope.f, it->second, ns, out);
      if (out.empty())
        for (uint32_t k : in->globs) {
          const Import& u = in->u->imports[k];
          if (u.scope != d || !LiveImport(scope.f, k)) continue;
          Found t;
          const uint64_t busy = Mix(Mix(78, scope.f), k);
          if (!busyModules_.insert(busy).second) continue;  // (its own path is looked up here too)
          const bool ok = Resolve(PathOfType(*in->u, u.type), {Item::Decl, scope.f, d}, N_Type, u.span.pos, t, 1);
          busyModules_.erase(busy);
          if (!ok) continue;
          for (const Item& i : t.items) {
            if (IsModule(i)) InModule(i, name, ns, module, out, 1);
            else if (Is(i, DeclKind::Enum) && ns & 3) Put(out, Child(i, name, ns));
          }
        }
    } else if (x.kind != DeclKind::TypeParam) {
      for (auto k = b; k != e; ++k) {
        const Decl& y = in->u->decls[*k];
        if (y.kind == DeclKind::TypeParam && FitsNs(*in, *k, ns) && in->S(y.name) == name) Put(out, {Item::Decl, scope.f, *k});
      }
    }
    if (!out.empty()) return;
    if (const Item o = OuterOf(scope.f, d)) return Visible(o, name, ns, MadeBy(scope.f).pos, out);
  }
  InModule(module, name, ns, module, out);
  if (ns & N_Type && !out.empty() && std::all_of(out.begin(), out.end(), [](auto& i) { return i.k == Item::Use; })) {  // use smallvec::{smallvec};
    Items v;
    External(scope.f, name, v);
    if (!v.empty()) out = std::move(v);
  }
  if (!out.empty()) return;
  const uint32_t crate = CrateOf(scope.f);
  if (ns & N_Type) {
    External(scope.f, name, out);
    if (!out.empty()) return;
  }
  auto c = CrateBy(crate);
  if (!c) return;
  if (ns & N_Macro) {
    if (const Item root = CrateRoot(scope.f))
      if (const Info* r = File(root.f))
        for (auto& [a, k] : r->uses)
          if (const Import& u = r->u->imports[k]; u.kind == ImportKind::Default && u.flags & I_Restricted)
            if (const Item t = RootOf(project->Extern(crate, r->S(u.name)))) InModule(t, name, ns, module, out);
    if (!out.empty()) return;
  }
  const Item prelude = Known(c->std && c->name == "core"     ? "core::prelude::rust_2024"
                             : c->edition >= 2024 ? "std::prelude::rust_2024"
                             : c->edition >= 2021 ? "std::prelude::rust_2021"
                                                  : "std::prelude::rust_2018");
  const bool bare = ns & N_Macro && NoStd(crate);
  InModule(prelude && !bare ? prelude : Known("core::prelude::rust_2021"), name, ns, module, out);
  if (!out.empty()) return;
  if (ns & N_Macro) InModule(RootOf(StdCrate(bare ? "core" : "std")), name, ns, module, out);
  if (ns & N_Type)
    for (uint32_t p = 0; p < P_Count; p++)
      if (name == kPrims[p]) return Put(out, {Item::Prim, kNone, p});
}

Item Check::MacroOf(FileId file, sv name, int depth) {
  const Info* o = File(file);
  if (!o || depth > 8) return {};
  const uint32_t h = Hash(Plain(name));
  DeclId best = kNone;
  for (auto it = std::lower_bound(o->names.begin(), o->names.end(), std::make_pair(h, 0u)); it != o->names.end() && it->first == h; ++it)
    if (const Decl& y = o->u->decls[it->second]; y.kind == DeclKind::Macro && !(y.flags & (F_ByPath | F_Off)) && o->S(y.name) == name && Live({Item::Decl, file, it->second})) best = it->second;
  if (best != kNone) return {Item::Decl, file, best};
  const auto [b, e] = o->Kids(kNone);
  for (auto k = b; k != e; ++k) {
    if ((o->u->decls[*k].flags & (F_MacroUse | F_NoBody | F_Off)) != (F_MacroUse | F_NoBody) || o->u->decls[*k].kind != DeclKind::Namespace) continue;
    const Item m = ModuleFile({Item::Decl, file, *k});
    if (m.d != kNone) continue;
    if (const Item r = MacroOf(m.f, name, depth + 1)) return r;
  }
  return {};
}

Item Check::FindMacro(sv name, const Item& scope, uint32_t pos) {
  // macro_rules! counts from where it stands on
  FileId f = scope.f;
  const uint32_t h = Hash(Plain(name));
  // Where no macro of this file can be meant, the place in it makes no difference.
  uint64_t key = 0;
  if (const Info* in = File(f)) {
    auto it = std::lower_bound(in->names.begin(), in->names.end(), std::make_pair(h, 0u));
    const bool none = in->macroUse.empty() && (it == in->names.end() || it->first != h);
    if (none && (scope.d == kNone || IsMod(in->u->decls[scope.d]) || IsImpl(in->u->decls[scope.d]))) key = Mix(Mix(std::hash<sv>()(name), f), scope.d);
  }
  if (key)
    if (auto it = macroUp_.find(key); it != macroUp_.end()) return it->second;
  const uint32_t circles = circles_;
  const Item r = FindMacro0(name, scope, pos);
  if (key && !Stop() && circles == circles_) macroUp_[key] = r;
  return r;
}

Item Check::FindMacro0(sv name, const Item& scope, uint32_t pos) {
  FileId f = scope.f;
  const uint32_t h = Hash(Plain(name));
  for (int n = 0; f != kNone && n < 20; n++) {
    const Info* in = File(f);
    if (!in) break;
    DeclId best = kNone;
    const DeclId at = n ? kNone : scope.d;
    auto around = [&](DeclId p) {  // p is around the place
      if (p == kNone) return true;
      const Decl& x = in->u->decls[p];
      if (x.span.has(pos)) return true;
      for (DeclId q = at; q != kNone; q = in->u->decls[q].parent)
        if (q == p) return true;
      return IsMod(x) && x.flags & F_MacroUse && x.span.pos < pos;
    };
    for (auto it = std::lower_bound(in->names.begin(), in->names.end(), std::make_pair(h, 0u)); it != in->names.end() && it->first == h; ++it) {
      const Decl& x = in->u->decls[it->second];
      if (x.kind != DeclKind::Macro || x.flags & (F_ByPath | F_Off) || in->S(x.name) != name || x.nameSpan.pos > pos || !around(x.parent) || !Live({Item::Decl, f, it->second})) continue;
      if (best == kNone || x.span.pos > in->u->decls[best].span.pos) best = it->second;
    }
    if (best != kNone) return {Item::Decl, f, best};
    // #[macro_use] mod x; in front of it
    for (DeclId d : in->macroUse) {
      const Decl& x = in->u->decls[d];
      if (x.span.pos > pos) break;
      if (!around(x.parent)) continue;
      const Item m = ModuleFile({Item::Decl, f, d});
      if (m.d != kNone) continue;
      if (const Item r = MacroOf(m.f, name, 0)) return r;
    }
    const Home& home = HomeOf(f);
    if (!home.parent) break;
    const Item m = ModOf(home);
    if (IsMade(f) && MadeBy(f).import == kNone) {  // (a function: right there)
      pos = MadeBy(f).pos, f = MadeBy(f).f;
      continue;
    }
    f = home.parent.f;
    if (const Info* p = File(f)) pos = !m ? kNone - 1 : IsMade(m.f) ? p->u->imports[MadeBy(m.f).import].span.pos : p->u->decls[m.d].span.pos;
  }
  Items v;
  Visible(scope, name, N_Macro, pos, v);
  for (auto& i : v)
    if (i.k == Item::Decl) return i;
  return {};
}

// ---------------------------------------------------------------- paths
Path Check::PathOfType(const Unit& u, TypeId t) {
  Path p;
  for (int n = 0; t && n < 64; n++) {
    const Type& x = u.types[t];
    if (x.kind == TypeKind::Name || x.kind == TypeKind::Qualified || x.kind == TypeKind::Named) {
      p.segs.push_back({u.atoms[x.name], x.args});
      if (x.kind != TypeKind::Qualified) break;
      t = x.a;
      continue;
    }
    if (x.kind == TypeKind::Prim && u.atoms[x.name] == "::") p.global = true;
    else p.self = t;
    break;
  }
  std::reverse(p.segs.begin(), p.segs.end());
  return p;
}

Path Check::PathOfExpr(const Unit& u, ExprId e) {
  Path p;
  for (int n = 0; e && n < 64; n++) {
    const Expr& x = u.exprs[e];
    if (x.kind == ExprKind::Typeof) {
      p.self = x.type;
      break;
    }
    if (x.kind != ExprKind::Name && x.kind != ExprKind::Member) {
      p.segs.clear();
      break;
    }
    p.segs.push_back({u.atoms[x.name], x.targs});
    if (x.kind == ExprKind::Name) {
      p.global = x.op == kGlobalPath, p.loose = x.op == kLoose;
      break;
    }
    e = x.a;
  }
  std::reverse(p.segs.begin(), p.segs.end());
  return p;
}

bool Check::Resolve(const Path& p, const Item& scope, uint8_t ns, uint32_t pos, Found& out, int depth) {
  if (depth > 40 || Stop() || (p.segs.empty() && !p.self && !p.global) || TooDeep()) return false;
  const Info* in = File(scope.f);
  if (!in) return false;
  size_t i = 0;
  const Item module = ModuleOf(scope.f, scope.d);
  Items cur;
  T self = nullptr;       // the type so far, when it is not (only) an item
  std::vector<T> args;    // written at the item so far
  bool hasArgs = false;
  const size_t last = p.segs.size() - 1;
  if (p.self) {
    const Type& x = in->u->types[p.self];
    if (x.kind == TypeKind::Index) {
      self = Lower(scope.f, x.a, scope, depth + 1);
      if (!self && in->S(in->u->types[x.a].name) == "_") self = Fresh();
      Bound b;
      if (p.segs.empty() || !LowerBound(scope.f, x.b, scope, b, depth + 1)) return false;
      const sv name = p.segs[0].name;
      Item m = Child(b.trait, name, last ? N_Type : ns);
      if (!m) {
        std::vector<Bound> all{b};
        Supers(all, self);
        for (auto& s : all)
          if (!m) m = Child(s.trait, name, last ? N_Type : ns), b = m ? s : b;
      }
      if (!m) return false;
      if (Is(m, DeclKind::TypeAlias)) {
        Ty t{TK::Proj};
        t.def = b.trait, t.a = self, t.args = b.args, t.s = name;
        self = Make(std::move(t));
        if (!last) {
          out.items = {InImpl(m, Shallow(((T)self)->a))}, out.type = self, out.self = ((T)self)->a;
          return true;
        }
        self = Shallow(self), i = 1;
      } else {
        out.self = self;
        out.sub.v.push_back({b.trait, self});
        std::vector<DeclId> ps;
        TypeChildren(b.trait, ps);
        for (size_t k = 0; k < ps.size(); k++) out.sub.v.push_back({{Item::Decl, b.trait.f, ps[k]}, k < b.args.size() ? b.args[k] : Fresh()});
        out.items = {m};
        return !last;
      }
    } else {
      self = Lower(scope.f, p.self, scope, depth + 1);
    }
    if (!self || p.segs.empty()) return out.type = self, self != nullptr;
  } else {
    const sv name = p.segs.empty() ? sv() : p.segs[0].name;
    const uint8_t n = last ? (uint8_t)N_Type : ns;
    if (p.segs.empty()) return out.items = {CrateRoot(scope.f)}, true;  // use ::*
    if (p.global) {
      auto c = CrateBy(CrateOf(scope.f));
      if (c && c->edition < 2018) InModule(CrateRoot(scope.f), name, n, module, cur, depth + 1);
      if (cur.empty()) External(scope.f, name, cur);
    } else if (name == "crate") {
      cur = {CrateRoot(scope.f)};
    } else if (name.starts_with(kCratePrefix) && IsMade(scope.f)) {  // $crate
      const auto& srcs = MadeBy(scope.f).x->srcs;
      const size_t k = strtoul(string(name.substr(kCratePrefix.size())).c_str(), nullptr, 10);
      const FileId f = k < srcs.size() ? ws.FileAt(srcs[k]) : kNone;
      if (f == kNone) return false;
      cur = {CrateRoot(f)};
    } else if (name == "super") {
      cur = {ParentModule(module)};
    } else if (name == "self" && (last || !(ns & N_Value))) {
      cur = {module};
    } else if (name == "Self") {
      self = SelfOf(scope);
      if (!self) return false;
      if (!last) {
        out.type = self, out.self = self;
        if (self->k == TK::Adt || self->k == TK::Param) out.items = {self->def};
        return true;
      }
    } else {
      if (!last && ns & N_Value && scope.f == body_ && b_ && b_->u->bodies) {
        if (const Item l = LocalAt(name, pos)) return out.items = {l}, true;
        if (p.loose) return false;
      }
      if (!last && ns == N_Macro) {
        Put(cur, FindMacro(name, scope, pos));
      } else {
        auto c = CrateBy(CrateOf(scope.f));
        const bool old = c && c->edition < 2018 && depth && in == File(scope.f) && [&] {  // a path of a use declaration
          auto it = std::upper_bound(in->u->imports.begin(), in->u->imports.end(), pos, [](uint32_t q, const Import& m) { return q < m.span.pos; });
          return it != in->u->imports.begin() && (it - 1)->span.has(pos);
        }();
        if (old) {
          InModule(CrateRoot(scope.f), name, n, module, cur, depth + 1);
          if (cur.empty() && n & N_Type) External(scope.f, name, cur);
        } else {
          Visible(scope, name, n, pos, cur);
        }
      }
    }
    if (!self) {
      std::erase_if(cur, [](auto& x) { return !x || x.k == Item::Use; });
      if (!cur.empty() && IsModule(cur[0]) && !p.global && (ns & N_Type || last))  // (use std::str; does not hide the type)
        for (uint32_t k = 0; k < P_Count; k++)
          if (name == kPrims[k]) {
            Items v;
            if (last) InModule(cur[0], p.segs[1].name, last == 1 ? ns : (uint8_t)N_Type, module, v, depth + 1);
            std::erase_if(v, [](auto& x) { return !x || x.k == Item::Use; });
            if (v.empty() && !p.prefix) cur = {{Item::Prim, kNone, k}};
          }
      if (cur.empty()) return false;
      if (p.segs[0].args.count) args = LowerArgs(scope.f, p.segs[0].args, scope, depth), hasArgs = true;
    }
    i = 1;
  }
  for (; i < p.segs.size(); i++) {
    if (Stop()) return false;
    const sv name = p.segs[i].name;
    const bool end = i == last;
    const uint8_t n = end ? ns : (uint8_t)N_Type;
    Items next;
    if (!self) {
      const Item c = cur[0];
      if (IsModule(c)) {
        if (name == "super") {
          Put(next, ParentModule(c));
        } else if (name == "self") {
          next.push_back(c);
        } else {
          InModule(c, name, n, module, next, depth + 1);
          std::erase_if(next, [](auto& x) { return !x || x.k == Item::Use; });
          if (next.empty() && cur.size() > 1 && IsModule(cur[1])) InModule(cur[1], name, n, module, next, depth + 1);
        }
        if (next.empty()) return false;
        cur = std::move(next), args.clear(), hasArgs = false;
        if (p.segs[i].args.count) args = LowerArgs(scope.f, p.segs[i].args, scope, depth), hasArgs = true;
        continue;
      }
      if (Is(c, DeclKind::Interface)) {
        std::vector<Bound> all{{c, {}, {}}};
        std::vector<DeclId> ps;
        TypeChildren(c, ps);
        for (size_t k = 0; k < ps.size(); k++) all[0].args.push_back(k < args.size() ? args[k] : Fresh());
        const T me = Fresh();
        Item m = Child(c, name, n);
        if (!m) Supers(all, me);
        Bound at = all[0];
        for (size_t k = 1; k < all.size() && !m; k++) m = Child(all[k].trait, name, n), at = all[k];
        if (!m || !end) return false;
        out.items = {m}, out.self = me;
        out.sub.v.push_back({at.trait, me});
        TypeChildren(at.trait, ps);
        for (size_t k = 0; k < ps.size(); k++) out.sub.v.push_back({{Item::Decl, at.trait.f, ps[k]}, k < at.args.size() ? at.args[k] : Fresh()});
        return true;
      }
      if (c.k == Item::Decl && !Is(c, DeclKind::Struct) && !Is(c, DeclKind::Enum) && !Is(c, DeclKind::TypeAlias) && !Is(c, DeclKind::TypeParam)) return false;
      if (c.k == Item::Prim && !Is(c, DeclKind::Struct)) {
        // (std::u32 and the like are modules too: u32::MAX is a constant of the type)
      }
      if (!hasArgs && ns & N_Value && (Is(c, DeclKind::Struct) || Is(c, DeclKind::Enum))) {  // (defaults do not count in expressions)
        std::vector<DeclId> ps;
        for (size_t k = TypeChildren(c, ps); k--;) args.push_back(Fresh());
        hasArgs = !args.empty();
      }
      self = TypeOfItem(c, hasArgs ? &args : nullptr);
      if (!self) return false;
    }
    self = Shallow(self);
    if (!self) return false;
    if (self->k == TK::Adt && Is(self->def, DeclKind::Enum) && n & (N_Type | N_Value))
      if (const Item v = Child(self->def, name, N_Type | N_Value)) {
        std::vector<DeclId> ps;
        TypeChildren(self->def, ps);
        std::vector<T> va;
        if (p.segs[i].args.count) va = LowerArgs(scope.f, p.segs[i].args, scope, depth);
        for (size_t k = 0; k < ps.size(); k++) out.sub.v.push_back({{Item::Decl, self->def.f, ps[k]}, k < va.size() ? va[k] : k < self->args.size() ? self->args[k] : Fresh()});
        out.items = {v}, out.self = self;
        return end;
      }
    Found f;
    AssocItem(self, name, n, scope, f);
    if (f.items.empty() && !f.type) return false;
    if (end) {
      out = std::move(f);
      return true;
    }
    self = f.type ? Shallow(f.type) : nullptr;
    if (!self) return false;
  }
  out.items = std::move(cur);
  if (hasArgs && !out.items.empty() && out.items[0].k == Item::Decl && out.items[0].d != kNone) {
    std::vector<DeclId> ps;
    Item owner = out.items[0];
    if (Is(owner, DeclKind::EnumMember)) owner.d = D(owner).parent;
    TypeChildren(owner, ps);
    for (size_t k = 0; k < ps.size() && k < args.size(); k++) out.sub.v.push_back({{Item::Decl, owner.f, ps[k]}, args[k]});
  }
  if (out.items.empty()) out.type = self;
  return !out.items.empty() || out.type;
}

Item Check::Known(const char* path) {
  auto [it, fresh] = known_.try_emplace(path);
  if (!fresh) return it->second;
  sv s(path);
  const size_t c = s.find("::");
  Item at = RootOf(StdCrate(s.substr(0, c)));
  s = c == s.npos ? sv() : s.substr(c + 2);
  while (at && !s.empty()) {
    const size_t z = s.find("::");
    const sv name = s.substr(0, z);
    s = z == s.npos ? sv() : s.substr(z + 2);
    Items v;
    if (IsModule(at)) InModule(at, name, N_Type, at, v, 1);
    else if (const Item x = Child(at, name, N_All)) v.push_back(x);
    at = v.empty() ? Item() : v[0];
  }
  return known_[path] = at.k == Item::Use ? Item() : at;
}

void Check::Everything(const Item& m0, const Item& from, const std::function<void(sv, const Item&)>& each, int depth, uint32_t what) {
  if (!m0 || depth > 12 || Stop()) return;
  const Item m = ModuleFile(m0);
  const Info* in = File(m.f);
  if (!in) return;
  const uint64_t key = Mix(Key(m), 991);
  if (!busyModules_.insert(key).second) return void(circles_++);
  const bool sameCrate = CrateOf(from.f) == CrateOf(m.f);
  bool inside = false;
  const Item self = IsMade(m.f) ? ModuleOf(m.f, m.d) : m;
  Item p = from;
  for (int n = 0; p && n < 30 && !inside; n++, p = ParentModule(p)) inside = p == self;
  const auto [b, e] = in->Kids(m.d);
  for (auto k = b; k != e; ++k) {
    const Decl& x = in->u->decls[*k];
    if (!x.name || x.flags & F_Off || x.flags & F_Implicit || (x.flags & F_Private && !inside) || (x.flags & F_Internal && !sameCrate)) continue;
    if (x.kind == DeclKind::Macro && !(x.flags & F_ByPath) && !inside) continue;
    each(in->S(x.name), {Item::Decl, m.f, *k});
  }
  for (uint32_t k = 0; k < in->u->imports.size() && !Stop(); k++) {
    const Import& u = in->u->imports[k];
    if (u.scope != m.d || u.flags & I_Off || (u.kind != ImportKind::Reexport && !inside) || (u.flags & I_Restricted && u.kind == ImportKind::Reexport && !sameCrate)) continue;
    if (u.alias || u.kind == ImportKind::Default) {
      each(in->S(u.alias), {Item::Use, m.f, k});
      continue;
    }
    if (u.kind != ImportKind::Namespace && u.kind != ImportKind::Reexport) continue;
    Found t;
    if (!Resolve(PathOfType(*in->u, u.type), {Item::Decl, m.f, m.d}, N_Type, u.span.pos, t, 1)) continue;
    for (const Item& i : t.items) {
      if (IsModule(i)) {
        Everything(i, self, each, depth + 1, what);
      } else if (Is(i, DeclKind::Enum)) {
        const Info* o = File(i.f);
        const auto [vb, ve] = o->Kids(i.d);
        for (auto v = vb; v != ve; ++v)
          if (o->u->decls[*v].kind == DeclKind::EnumMember) each(o->S(o->u->decls[*v].name), {Item::Decl, i.f, *v});
      }
    }
  }
  if (!in->calls.empty())
    EachMade(m, 0, what & ~MacroDef::Impl, [&](FileId f) {
      const bool wrapped = MadeBy(f).wrapped;
      Everything({Item::Decl, f, kNone}, from, [&](sv name, const Item& i) {
        if (wrapped && i.k == Item::Decl && i.f == f && Child(m, name, N_All)) return;
        each(name, i);
      }, depth + 1, what);
      return !Stop();
    });
  busyModules_.erase(key);
}

}  // namespace lang::rust
