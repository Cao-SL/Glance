// Rust: what macros make (see expand.h), as the rest of the resolver sees it: the call of a macro in a module or impl
// stands for a file of its own whose declarations belong to that module (check.h). Such a file is made when a question
// needs it: the name it asks for must be in the call or in the macro.
#pragma optimize("s", on)
#include "check.h"

namespace lang::rust {
using sv = std::string_view;

static uint64_t KeyOf(const Item& i) { return (uint64_t)i.f << 32 | i.d; }
static constexpr size_t kMadeBytes = 12u << 20;  // of one question

std::shared_ptr<const MacroDef> Check::DefOf(const Item& m) {
  if (m.k != Item::Decl || m.d == kNone || IsMade(m.f)) return nullptr;
  if (auto it = defs_.find(KeyOf(m)); it != defs_.end()) return it->second;
  std::shared_ptr<const MacroDef> d;
  const Info* in = File(m.f);
  const Decl x = D(m);
  if (in && x.kind == DeclKind::Macro && !(x.flags & F_ByPath) && x.body.len) {
    const auto at = std::lower_bound(in->macros.begin(), in->macros.end(), m.d);
    const size_t nth = at != in->macros.end() && *at == m.d ? at - in->macros.begin() : in->macros.size();
    if (nth < in->macros.size()) {
      std::shared_lock l(in->kept.mu);
      if (nth < in->kept.defs.size()) d = in->kept.defs[nth].lock();
      if (d) return defs_[KeyOf(m)] = d;
    }
    const wstring path = PathOf(m.f), key = path + L"#d" + std::to_wstring(x.nameSpan.pos);
    const auto& u = PathUnder(path, ws.Root()) ? in->u : nullptr;
    if (!store->FindDef(key, u, d)) {
      if (auto text = TextOf(m.f)) {
        MacroSrc s;
        s.text = std::make_shared<const string>(Cut(*text, x.body.pos, x.body.len)), s.base = x.body.pos, s.path = path;
        d = ReadMacro(std::move(s), in->S(x.name));
      }
      store->KeepDef(key, u, d);
    }
    if (d && nth < in->macros.size()) {
      std::unique_lock l(in->kept.mu);
      if (in->kept.defs.empty()) in->kept.defs.resize(in->macros.size());
      in->kept.defs[nth] = d;
    }
  }
  return defs_[KeyOf(m)] = d;
}

Item Check::MacroAt(FileId f, uint32_t import) {
  const uint64_t key = (uint64_t)f << 32 | import;
  auto [it, fresh] = macroAt_.try_emplace(key);
  if (!fresh) {
    if (!it->second) circles_++;
    return it->second;
  }
  const uint32_t circles = circles_;
  const Unit& u = *File(f)->u;
  const Import& m = u.imports[import];
  const Path p = PathOfType(u, m.type);
  const Item scope{Item::Decl, f, m.scope};
  Item r;
  if (p.segs.size() == 1 && !p.global && !p.self) {
    r = FindMacro(p.segs[0].name, scope, m.span.pos);
  } else if (Found v; Resolve(p, scope, N_Macro, m.span.pos, v)) {
    for (auto& i : v.items)
      if (!r && Is(i, DeclKind::Macro)) r = i;
  }
  if (!r && circles == circles_) r = {Item::Made};  // (nobody knows it)
  if (!r) macroAt_.erase(key);
  else macroAt_[key] = r;
  return r;
}

// The macro a macro calls.
std::shared_ptr<const MacroDef> Check::CalledIn(const std::vector<string>& path, const wstring* crateOf, const MacroDef& in, const Item& scope, uint32_t pos) {
  Item r;
  auto along = [&](Item at) {
    for (size_t k = 0; at && k < path.size(); k++) {
      Items v;
      InModule(at, path[k], k + 1 < path.size() ? N_Type : N_Macro, {}, v);
      at = v.empty() ? Item() : v[0];
    }
    return at;
  };
  if (crateOf) {
    const FileId f = ws.FileAt(*crateOf);
    if (f != kNone) r = along(CrateRoot(f));
  } else if (path.size() == 1) {
    r = FindMacro(path[0], scope, pos);
    if (!Is(r, DeclKind::Macro) && !in.src.path.empty())
      if (const FileId f = ws.FileAt(in.src.path); f != kNone && File(f)) r = FindMacro(path[0], {Item::Decl, f, kNone}, kNone - 1);
  } else {
    ::lang::rust::Path p;
    for (auto& s : path) p.segs.push_back({s, {}});
    if (Found v; Resolve(p, scope, N_Macro, pos, v) && !v.items.empty()) r = v.items[0];
  }
  return Is(r, DeclKind::Macro) ? DefOf(r) : nullptr;
}

const Check::Reach& Check::ReachOf(const Item& macro, int depth) {
  if (auto it = reach_.find(KeyOf(macro)); it != reach_.end()) return it->second;
  reach_[KeyOf(macro)];  // (it may lead back to itself)
  Reach r;
  if (auto d = DefOf(macro)) {
    r.defs.push_back(d), r.gives = d->gives;
    for (auto& n : d->calls) {
      if (depth > 6 || r.defs.size() > 40) break;
      const Item i = FindMacro(n, {Item::Decl, macro.f, kNone}, kNone - 1);
      if (!Is(i, DeclKind::Macro) || IsMade(i.f)) continue;
      const Reach more = ReachOf(i, depth + 1);
      r.gives |= more.gives;
      for (auto& x : more.defs)
        if (std::find(r.defs.begin(), r.defs.end(), x) == r.defs.end()) r.defs.push_back(x);
    }
  }
  return reach_[KeyOf(macro)] = std::move(r);
}

const std::vector<string>& Check::ImplMacros(uint32_t hash, sv name, const Items& files) {
  const uint64_t key = Mix(hash, Hash(name));
  if (auto it = implMacros_.find(key); it != implMacros_.end()) return it->second;
  std::vector<string> names;
  for (auto& i : files) {
    const Info* in = File(i.f);
    if (!in || in->macros.empty() || Stop() || names.size() > 60) continue;
    for (DeclId d : in->macros)
      if (const auto m = DefOf({Item::Decl, i.f, d}); m && m->gives & MacroDef::Impl && m->Has(hash) && std::find(names.begin(), names.end(), m->name) == names.end()) names.push_back(m->name);
  }
  return implMacros_[key] = std::move(names);
}

bool Check::HasIdent(FileId f, uint32_t hash) {
  const Info* in = File(f);
  if (!in) return false;
  if (!in->calls.empty()) return std::binary_search(in->idents.begin(), in->idents.end(), hash);
  return std::any_of(in->u->idents.begin(), in->u->idents.end(), [&](Atom a) { return Hash(Plain(in->S(a))) == hash; });
}

bool Check::MayGive(FileId f, uint32_t import, uint32_t name, uint32_t what) {
  const Item m = MacroAt(f, import);
  if (!Is(m, DeclKind::Macro)) return false;
  const Reach& r = ReachOf(m);
  if (r.defs.empty()) return false;
  const uint32_t gives = r.gives & MacroDef::Any;
  const bool wrapped = File(f)->u->imports[import].flags & I_Restricted;
  if (gives || wrapped ? !(gives & what) : false) return false;  // (one without any such word passes on what it is given)
  if (!name || r.gives & MacroDef::MakesNames) return true;
  return ((!wrapped || what & MacroDef::Impl) && HasIdent(f, name)) || std::any_of(r.defs.begin(), r.defs.end(), [&](auto& d) { return d->Has(name); });
}

FileId Check::Made(FileId f, uint32_t import) {
  const uint64_t key = (uint64_t)f << 32 | import;
  if (busyMade_.count(key)) return circles_++, kNone;
  if (auto it = madeAt_.find(key); it != madeAt_.end()) return it->second;
  if (IsMade(f) || madeBytes_ > kMadeBytes || Stop() || TooDeep()) return kNone;
  busyMade_.insert(key);
  const uint32_t circles = circles_;
  const FileId r = MakeFile(f, import);
  busyMade_.erase(key);
  if (r != kNone || circles == circles_) madeAt_[key] = r;
  return r;
}

std::shared_ptr<Expansion> Check::ExpandCall(FileId f, uint32_t import, bool full) {
  const Info& in = *File(f);
  const Import m = in.u->imports[import];
  const auto def = DefOf(MacroAt(f, import));
  auto text = def ? TextOf(f) : nullptr;
  if (!text) return nullptr;
  MacroCall c;
  c.full = full;
  c.src.base = m.moduleSpan.end(), c.src.path = PathOf(f);
  c.src.text = std::make_shared<const string>(Cut(*text, c.src.base, m.span.end() - std::min(m.span.end(), c.src.base)));
  if (m.scope != kNone && IsImpl(in.u->decls[m.scope])) {
    const Decl& x = in.u->decls[m.scope];
    c.headPos = (uint32_t)SkipAttributes(*text, x.span.pos, x.span.end());
    if (x.body.pos <= c.headPos) return nullptr;
    c.head = Cut(*text, c.headPos, x.body.pos - c.headPos);
    if (c.head.find("//") != string::npos) c.head += "\n";
  }
  const Item scope{Item::Decl, f, m.scope};
  const FindMacroFn find = [&](const std::vector<string>& p, const wstring* crateOf, const MacroDef& from) { return CalledIn(p, crateOf, from, scope, m.span.pos); };
  return Expand(c, def, find, cancel_);
}

FileId Check::MakeFile(FileId f, uint32_t import) {
  const Info& in = *File(f);
  const Import m = in.u->imports[import];
  const auto def = DefOf(MacroAt(f, import));
  if (!def) return kNone;
  const wstring path = PathOf(f), key = path + L"#m" + std::to_wstring(m.moduleSpan.pos);
  const bool own = PathUnder(path, ws.Root());
  const auto unit = own ? in.u : nullptr;
  auto now = [&](const wstring& p) -> const Unit* {
    const FileId g = ws.FileAt(p);
    const Info* i = g == kNone ? nullptr : File(g);
    return i ? i->u.get() : nullptr;
  };
  MadeFile made;
  if (!store->FindMade(key, unit, now, made)) {
    if (!TextOf(f)) return kNone;
    std::shared_ptr<Expansion> x = ExpandCall(f, import, false);
    if (cancel_ && *cancel_) return kNone;
    Store::Units more;
    if (own)
      for (auto& d : x ? x->defs : std::vector<std::shared_ptr<const MacroDef>>{def})
        if (PathUnder(d->src.path, ws.Root()) && !d->src.path.empty())
          if (const Unit* u = now(d->src.path))
            if (std::none_of(more.begin(), more.end(), [&](auto& o) { return o.first == d->src.path; })) more.emplace_back(d->src.path, File(ws.FileAt(d->src.path))->u);
    if (x) {
      Unit u;
      ParseOptions o;
      o.path = path;
      if (RustFrontend()->Parse(*x->text, o, u)) {
        x->Keep(u);
        x->defs.clear(), x->defs.shrink_to_fit();
        u.decls.shrink_to_fit(), u.types.shrink_to_fit(), u.lists.shrink_to_fit(), u.atoms.shrink_to_fit(), u.idents.clear(), u.idents.shrink_to_fit();
        made.x = x, made.in = std::make_shared<const Info>(std::make_shared<const Unit>(std::move(u)), nullptr);
      }
    }
    store->KeepMade(key, unit, more, made);
  }
  return AddMade(f, import, made);
}

FileId Check::AddMade(FileId f, uint32_t import, const MadeFile& made) {
  if (!made.x || made.in->u->decls.empty()) return kNone;
  if (made_.size() > 200000) return kNone;
  const Import& m = File(f)->u->imports[import];
  const Item module = ModuleOf(f, m.scope);
  madeBytes_ += made.x->text->size() * 3;
  const FileId id = kMadeFiles + (FileId)made_.size();
  const bool wrapped = m.flags & I_Restricted;
  made_.push_back({f, import, made.x, wrapped});
  files_[id] = made.in, texts_[id] = made.x->text;
  const Home h = HomeOf(f);
  homes_[id] = {h.crate, module, kNone, h.dirMod, true, true};
  return id;
}

uint32_t Check::ImportAt(FileId f, uint32_t call) {
  if (const Info* in = File(f))
    for (uint32_t k : in->calls)
      if (in->u->imports[k].moduleSpan.pos == call) return k;
  return kNone;
}

Check::Check(const Workspace& w, const Call& k, const std::atomic<bool>* cancel) : ws(w), cancel_(cancel), body_(kNone) {
  project = Project::For(ws.Root());
  store = Store::Get();
  if (k.len) {
    Body(k);
    return;
  }
  const FileId f = k.f;
  const uint32_t call = k.at;
  const uint32_t import = ImportAt(f, call);
  if (import == kNone) return;
  auto x = ExpandCall(f, import, true);
  if (!x) return;
  Unit u;
  ParseOptions o;
  o.path = PathOf(f), o.bodies = true;
  if (!RustFrontend()->Parse(*x->text, o, u)) return;
  x->defs.clear();
  MadeFile made;
  made.in = std::make_shared<const Info>(std::make_shared<const Unit>(std::move(u)), x->text);
  made.x = std::move(x);
  const FileId id = AddMade(f, import, made);
  if (id == kNone) return;
  madeAt_[(uint64_t)f << 32 | import] = id;
  body_ = id, b_ = made.in.get();
}

bool Check::CallsOf(const Item& macro, size_t limit, std::vector<Call>& out, std::vector<string>* through) {
  const auto def = DefOf(macro);
  if (!def) return true;
  std::vector<string> names{def->name};
  std::vector<FileId> done;
  const wstring home = PathOf(macro.f);
  const bool own = PathUnder(home, ws.Root());
  bool all = true;
  auto calls = [&](FileId f) {
    if (std::find(done.begin(), done.end(), f) != done.end()) return;
    done.push_back(f);
    const Info* in = File(f);
    if (!in) return;
    for (uint32_t k : in->calls) {
      if (out.size() >= limit || Stop()) return void(all = false);
      const Item m = MacroAt(f, k);
      const DeclId scope = in->u->imports[k].scope;
      if (!Is(m, DeclKind::Macro) || !LiveImport(f, k) || (scope != kNone && !Live({Item::Decl, f, scope}))) continue;
      const Reach& r = ReachOf(m);
      if (std::find(r.defs.begin(), r.defs.end(), def) != r.defs.end()) out.push_back({f, in->u->imports[k].moduleSpan.pos});
    }
  };
  // the macros of a file that call one of the names
  auto more = [&](FileId f, const string& name) {
    const Info* in = File(f);
    if (!in) return;
    for (DeclId d : in->macros)
      if (const auto x = DefOf({Item::Decl, f, d}); x && std::find(x->calls.begin(), x->calls.end(), name) != x->calls.end() && std::find(names.begin(), names.end(), x->name) == names.end())
        names.size() < 30 ? names.push_back(x->name) : void(all = false);
  };
  if (!own) {  // The files of a library are in no list of names: this one, the modules around it, those its index says have such calls.
    std::vector<FileId> files{macro.f};
    for (Item m = HomeOf(macro.f).parent; m && files.size() < 20; m = HomeOf(m.f).parent) {
      if (std::find(files.begin(), files.end(), m.f) != files.end()) break;
      files.push_back(m.f);
    }
    if (auto c = CrateBy(CrateOf(macro.f)))
      if (auto x = store->IndexOf(*c, cancel_)) {
        std::vector<uint32_t> v;
        for (auto& i : x->impls)
          if (i.call != kNone) v.push_back(i.file);
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
        const wstring dir = PathParent(home);
        std::stable_sort(v.begin(), v.end(), [&](uint32_t a, uint32_t b) { return PathUnder(x->files[a].path, dir) && !PathUnder(x->files[b].path, dir); });
        if (v.size() > 80) v.resize(80), all = false;
        for (uint32_t k : v)
          if (const FileId f = ws.FileAt(x->files[k].path); f != kNone) files.push_back(f);
      }
    for (size_t n = 0; n < names.size(); n++)
      for (FileId f : files) more(f, names[n]);
    for (FileId f : files)
      if (std::any_of(names.begin(), names.end(), [&](auto& n) { return HasIdent(f, Hash(Plain(n))); })) calls(f);
  }
  for (size_t n = 0; n < names.size(); n++) {
    std::vector<FileId> v;
    if (own) v.push_back(macro.f);
    ws.FilesMentioning(names[n], RustFrontend(), v);
    for (FileId f : v) {
      if (Stop()) return false;
      more(f, names[n]), calls(f);
    }
  }
  if (through) *through = std::move(names);
  return all;
}

Item Check::MacroNamed(FileId f, Span word) {
  const Info* in = File(f);
  auto text = TextOf(f);
  if (!in || !text || word.end() + 1 >= text->size() || (*text)[word.end()] != '!' || (*text)[word.end() + 1] == '=') return {};
  const string name(Plain(Cut(*text, word.pos, word.len)));
  Item r;
  if (const sv before = sv(*text).substr(0, word.pos); before.ends_with("$crate::")) {
    Items v;
    InModule(CrateRoot(f), name, N_Macro, {}, v);
    if (!v.empty()) r = v[0];
  } else if (!before.ends_with(':')) {
    DeclId scope = kNone;
    for (DeclId d = 0; d < in->u->decls.size(); d++)
      if (const Decl& x = in->u->decls[d]; x.kind == DeclKind::Namespace && x.body.len && x.body.has(word.pos)) scope = d;
    r = FindMacro(name, {Item::Decl, f, scope}, kNone - 1);  // (looked for where the macro is called, which is further down)
  }
  return Is(r, DeclKind::Macro) ? r : Item();
}

bool Check::Mentions(FileId f, uint32_t import, sv name) {
  const Import& m = File(f)->u->imports[import];
  auto text = TextOf(f);
  if (!text) return false;
  const sv s = Cut(*text, m.moduleSpan.end(), m.span.end() - std::min(m.span.end(), m.moduleSpan.end()));
  auto word = [](char c) { return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; };
  for (size_t p = 0; (p = s.find(name, p)) != sv::npos; p++)
    if ((!p || !word(s[p - 1])) && (p + name.size() >= s.size() || !word(s[p + name.size()]))) return true;
  return false;
}

void Check::EachMade(const Item& scope, uint32_t name, uint32_t what, const std::function<bool(FileId)>& each) {
  if (scope.k != Item::Decl || IsMade(scope.f)) return;
  const Info* in = File(scope.f);
  if (!in) return;
  for (uint32_t k : in->calls) {
    if (in->u->imports[k].scope != scope.d || !MayGive(scope.f, k, name, what) || !LiveImport(scope.f, k)) continue;
    if (const FileId f = Made(scope.f, k); f != kNone && !each(f)) return;
    if (Stop()) return;
  }
}

Item Check::MadeImpl(FileId f) {
  const Info* in = File(f);
  return in && !in->u->decls.empty() && IsImpl(in->u->decls[0]) ? Item{Item::Decl, f, 0} : Item();
}

void Check::EachMember(const Item& impl, const std::function<void(const Item&)>& each) {
  const Info* in = File(impl.f);
  if (!in || impl.d == kNone) return;
  const auto [b, e] = in->Kids(impl.d);
  for (auto k = b; k != e; ++k) each({Item::Decl, impl.f, *k});
  if (!IsImpl(in->u->decls[impl.d]) || in->calls.empty()) return;
  EachMade(impl, 0, MacroDef::Any, [&](FileId f) {
    const Item i = MadeImpl(f);
    if (!i) return true;
    const Info& o = *File(f);
    const auto [x, y] = o.Kids(i.d);
    for (auto k = x; k != y; ++k) each({Item::Decl, f, *k});
    return true;
  });
}

bool Check::MadeImpls(FileId f, uint32_t trait, uint32_t head, const std::function<bool(const Item&)>& each) {
  const Info* in = IsMade(f) ? nullptr : File(f);
  if (!in || in->calls.empty()) return true;
  bool go = true;
  for (uint32_t k : in->calls) {
    const Import& m = in->u->imports[k];
    if (m.scope != kNone && IsImpl(in->u->decls[m.scope])) continue;
    if (!MayGive(f, k, trait ? trait : head > H_Blanket ? head : 0, MacroDef::Impl) || !LiveImport(f, k)) continue;
    const FileId v = Made(f, k);
    if (v == kNone) continue;
    const Virtual by = MadeBy(v);
    const Info& o = *File(v);
    for (auto& i : o.impls) {
      if (i.trait != trait) continue;
      if (by.wrapped)  // (it is the one that is known already)
        if (const auto* r = by.x->At(o.u->decls[i.d].span.pos); !r || r->src == 1) continue;
      if (i.head == head || (trait && (i.head == H_Any || i.head == H_Other || head == H_Other)))
        if (!each({Item::Decl, v, i.d})) return false;
    }
    if (Stop()) return go;
  }
  return go;
}

void Check::Also(const Item& member, const Item& impl, Subst& sub) {
  if (!member || member.f == impl.f || !IsMade(member.f)) return;
  std::vector<DeclId> a, b;
  TypeChildren(impl, a), TypeChildren({Item::Decl, member.f, D(member).parent}, b);
  for (size_t k = 0; k < a.size() && k < b.size(); k++)
    if (const T t = sub.Get({Item::Decl, impl.f, a[k]})) sub.v.push_back({{Item::Decl, member.f, b[k]}, t});
}

Check::Spot Check::SpotOf(const Item& i) {
  Spot s;
  s.f = i.f;
  if (i.k != Item::Decl || i.d == kNone) return s;
  const Info& in = *File(i.f);
  const Decl& d = in.u->decls[i.d];
  s.name = d.nameSpan, s.whole = d.span;
  if (IsImpl(d) && d.type) s.name = in.u->types[d.type].nameSpan.len ? in.u->types[d.type].nameSpan : Span{in.u->types[d.type].span.pos, 0};
  if (!IsMade(i.f)) return s;
  const Virtual& v = MadeBy(i.f);
  const auto* r = v.x->At(s.name.pos);
  if (!r && !s.name.len) r = v.x->At(d.span.pos);
  if (r && r->src < v.x->srcs.size())
    if (const FileId f = r->src == 1 ? v.f : ws.FileAt(v.x->srcs[r->src]); f != kNone) {
      s.f = f, s.def = r->src != 1;
      uint32_t n = 0;
      if (auto t = TextOf(f); t && s.name.len)
        while (r->pos + n < t->size() && (isalnum((unsigned char)(*t)[r->pos + n]) || (*t)[r->pos + n] == '_' || (*t)[r->pos + n] == '#' || (unsigned char)(*t)[r->pos + n] >= 0x80)) n++;
      s.name = s.whole = {r->pos, n};
      return s;
    }
  if (v.import == kNone) return s.f = v.f, s.name = s.whole = {v.pos, 0}, s;
  const Import& m = File(v.f)->u->imports[v.import];  // (its name is put together somewhere: the call)
  s.f = v.f, s.name = m.moduleSpan, s.whole = m.span;
  return s;
}

}  // namespace lang::rust
