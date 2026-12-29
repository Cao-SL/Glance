// Python resolver: files, scopes, imports: from a name at a place to what it is bound to.
#include "ctx.h"

namespace lang::py {
namespace {
constexpr size_t kStack = 420 * 1024;  // of the thread's 1 MB
}

size_t Ctx::TyHash::operator()(const Ty* t) const {
  uint64_t h = (uint64_t)t->k * 0x9E3779B97F4A7C15ull;
  auto mix = [&](uint64_t v) { h = (h ^ v) * 0xD6E8FEB86659FD93ull, h ^= h >> 32; };
  mix((uint64_t)t->a << 32 | t->b), mix(t->c);
  for (T a : t->args) mix(a + 1);
  return (size_t)h;
}

Ctx::Ctx(const Workspace& w, const std::atomic<bool>* c) : ws(w), cancel(c), mods_(store::ModulesOf(w)) {
  char here;
  stackTop_ = &here;
  strs.push_back("");
  mods.push_back({});
  for (K k : {K::Unk, K::Any, K::None, K::Never, K::Self}) New({k});
  New({K::Unk, 1});  // tDots
}

bool Ctx::Deep() const {
  char here;
  const ptrdiff_t d = stackTop_ - &here;
  return (size_t)(d < 0 ? -d : d) > kStack;
}

// ---------------------------------------------------------------- files
uint32_t Ctx::FileOf(FileId id) {
  if (id == kNone) return kNone;
  auto [it, fresh] = fileIx.try_emplace(id, kNone);
  if (!fresh) return it->second;
  File x;
  x.id = id, x.path = ws.PathOf(id);
  x.library = !PathUnder(x.path, ws.Root()) || mods_->IsLibrary(x.path);
  x.stub = store::InfoOf(ws, id, x.path, x.library);
  if (!x.stub) return kNone;
  const wstring name = PathName(x.path);
  const auto has = [&](const char* n) {
    const Atom a = x.stub->Find(n);
    return a && !x.stub->Named(kNone, a).empty();
  };
  const bool shed = x.library || (name == L"enum.py" && has("EnumMeta")) || (name == L"typing.py" && has("_SpecialForm")) || (name == L"__init__.py" && has("namedtuple"));  // the workspace is Python itself
  if (shed && (name == L"typing.pyi" || name == L"typing_extensions.pyi" || name == L"typing.py" || name == L"typing_extensions.py")) x.special = File::Typing;
  else if (shed && name == L"builtins.pyi") x.special = File::Builtins;
  else if (shed && name.starts_with(L"__init__.py") && PathName(PathParent(x.path)) == L"collections") x.special = File::Collections;
  else if (shed && (name == L"enum.pyi" || name == L"enum.py")) x.special = File::Enum;
  files.push_back(std::move(x));
  return fileIx[id] = (uint32_t)files.size() - 1;
}

uint32_t Ctx::FileAt(const wstring& path) { return path.empty() ? kNone : FileOf(ws.FileAt(path)); }

void Ctx::SetHome(uint32_t f) {
  home_ = f;
  builtins_ = FileAt(mods_->Builtins(files[f].path));
}

const Body* Ctx::BodyOf(uint32_t f) {
  File& x = files[f];
  if (!x.tried) {
    x.tried = true;
    x.body = store::BodyOf(ws, x.id, x.path, x.stub, cancel);
  }
  return x.body.get();
}

DH Ctx::FromBody(uint32_t f, DeclId d) {
  if (d == kNone) return {};
  const DeclId s = files[f].body->toStub[d];
  return s != kNone ? DH{f, s} : DH{f, d | kBody};
}

DH Ctx::ToBody(DH d) {
  if (!d || (d.id & kBody)) return d;
  const Body* b = BodyOf(d.f);
  if (!b || d.id >= b->toBody.size() || b->toBody[d.id] == kNone) return {};
  return {d.f, b->toBody[d.id] | kBody};
}

// ---------------------------------------------------------------- modules
uint32_t Ctx::ModOfFile(uint32_t f) {
  if (f == kNone) return 0;
  auto [it, fresh] = modOfFile_.try_emplace(f, 0);
  if (!fresh) return it->second;
  ModRef m;
  m.f = f;
  if (files[f].stub->package) m.dir = PathParent(files[f].path);
  mods.push_back(std::move(m));
  return it->second = (uint32_t)mods.size() - 1;
}

uint32_t Ctx::ModOf(const Module& m) {
  if (!m) return 0;
  if (!m.Path().empty()) {
    uint32_t f = FileAt(m.Path());
    if (f == kNone && !m.source.empty()) f = FileAt(m.source);
    return ModOfFile(f);
  }
  auto [it, fresh] = modOfDir_.try_emplace(m.dir, 0);
  if (fresh) {
    ModRef r;
    r.dir = m.dir;
    mods.push_back(std::move(r));
    it->second = (uint32_t)mods.size() - 1;
  }
  return it->second;
}

uint32_t Ctx::Resolve(uint32_t f, std::string_view name) {
  if (name.empty()) return 0;
  string key = std::to_string(f) + "|";
  key += name;
  if (auto it = resolved_.find(key); it != resolved_.end()) return it->second;
  const uint32_t m = ModOf(mods_->Resolve(files[f].path, name));
  resolved_[key] = m;
  return m;
}

bool Ctx::AllHas(uint32_t mod, std::string_view name, int depth) {
  if (!mod || mods[mod].f == kNone || depth > 5) return false;
  const uint32_t f = mods[mod].f;
  const auto info = files[f].stub;
  const Unit& u = *info->u;
  if (info->all.empty()) {
    if (name.starts_with("_")) return false;
    if (!info->pyi) return true;
    // a stub passes on what it imported only by "from m import x as x" and by *
    const Atom a = info->Find(name);
    if (!a || !info->Named(kNone, a).empty()) return true;
    const Range r = info->Imports(kNone, a);
    if (r.empty()) return true;
    for (uint32_t i : r)
      if (u.imports[i].alias == u.imports[i].name && u.imports[i].aliasSpan.pos != u.imports[i].nameSpan.pos) return true;
    return false;
  }
  bool open = false;
  for (uint32_t i : info->all) {
    if (i == kNone) {
      open = true;
      continue;
    }
    const Import& m = u.imports[i];
    if (m.alias ? u.atoms[m.alias] == name : m.name && u.atoms[m.name] == name) return true;
    if (!m.alias && !m.name && m.module) {  // __all__ += m.__all__
      std::vector<Ent> e;
      const Atom a = m.module;
      const string word = u.atoms[a];
      Export(ModOfFile(f), word.substr(0, word.find('.')), e, depth + 1);
      if (e.empty() || !e[0].mod) open = true;
      for (const Ent& x : e)
        if (x.mod && AllHas(x.mod, name, depth + 1)) return true;
    }
  }
  return open && !name.starts_with("_");
}

void Ctx::Follow(uint32_t f, bool body, uint32_t import, std::vector<Ent>& out, int depth) {
  if (depth > 24 || Stop()) return;
  const Unit& u = body ? *files[f].body->u : *files[f].stub->u;
  const Import m = u.imports[import];
  const uint32_t mod = Resolve(f, u.atoms[m.module]);
  if (!mod) return;
  if (m.kind == ImportKind::All) {
    // (os.path is a module of its own name; "import a.b" binds a)
    return Add(out, Ent{{}, mod});
  }
  if (m.kind != ImportKind::Named) return;
  if (!mods[mod].dir.empty() && files[f].stub->package && PathParent(files[f].path) == mods[mod].dir)  // from . import x, in the package itself: x is not there yet
    if (const uint32_t s = ModOf(mods_->Sub(mods[mod].dir, u.atoms[m.name]))) return Add(out, Ent{{}, s});
  Export(mod, u.atoms[m.name], out, depth + 1);
}

void Ctx::Export(uint32_t mod, std::string_view name, std::vector<Ent>& out, int depth) {
  if (!mod || name.empty() || depth > 24 || Stop()) return;
  const ModRef m = mods[mod];
  const size_t was = out.size();
  const uint64_t key = (uint64_t)mod << 32 | StrId(name);
  if (exporting_.insert(key).second) {
    if (m.f != kNone) {
      const auto info = files[m.f].stub;
      const Atom a = info->Find(name);
      if (a) In(m.f, false, kNone, a, kNone, false, out, nullptr);
      // only for a version that is not looked at: a star that is may have it
      std::vector<Ent> old;
      if (!info->stars.empty() && out.size() > was && std::all_of(out.begin() + was, out.end(), [&](const Ent& e) { return e.d && e.d.f == m.f && (D(e.d).flags & F_Internal); })) {
        old.assign(out.begin() + was, out.end());
        out.resize(was);
      }
      for (int dead = 0; dead < 2 && out.size() == was; dead++) {
        if (dead && !old.empty()) {
          out.insert(out.end(), old.begin(), old.end());
          break;
        }
        for (uint32_t i : info->stars) {
          if (info->importIn[i] != kNone || ((info->u->imports[i].flags & I_Global) != 0) != (dead != 0)) continue;
          const uint32_t from = Resolve(m.f, info->u->atoms[info->u->imports[i].module]);
          if (from && from != mod && AllHas(from, name, 0)) Export(from, name, out, depth + 1);
        }
      }
    }
    exporting_.erase(key);
  }
  if (out.size() == was && !m.dir.empty()) {
    if (const uint32_t s = ModOf(mods_->Sub(m.dir, name))) Add(out, Ent{{}, s});
  }
  if (out.size() == was && m.f != kNone && files[m.f].stub->pyi) {  // more in the source than its stub tells
    const wstring src = mods_->SourceOf(files[m.f].path);
    if (!src.empty()) {
      const uint32_t g = FileAt(src);
      if (g != kNone && g != m.f) Export(ModOfFile(g), name, out, depth + 1);
    }
  }
}

// Does a module import that only to use it? In a stub everything is that is not said to be passed on ("import x as x",
// "from m import x as x", __all__); in a source the modules it imports are, while a class or function it has from
// another module is often meant to be found there.
bool Ctx::Private(uint32_t f, uint32_t import, const std::vector<Ent>& to) {
  const auto info = files[f].stub;
  const Unit& u = *info->u;
  const Import& m = u.imports[import];
  if (m.kind == ImportKind::Named ? m.alias == m.name && m.aliasSpan.pos != m.nameSpan.pos
                                  : m.alias == m.module && m.aliasSpan.pos != m.moduleSpan.pos) return false;
  for (uint32_t i : info->all)
    if (i != kNone && u.imports[i].alias == m.alias) return false;
  if (info->pyi || m.kind != ImportKind::Named || u.atoms[m.module] == "__future__") return true;
  return !to.empty() && to[0].mod;
}

void Ctx::Exports(uint32_t mod, std::vector<std::pair<string, Ent>>& out, bool star, int depth, bool offer) {
  if (!mod || depth > 6 || Stop() || out.size() > 20000) return;
  const ModRef m = mods[mod];
  if (m.f != kNone) {
    const auto info = files[m.f].stub;
    const Unit& u = *info->u;
    for (DeclId d : info->Kids(kNone)) {
      const Decl& x = u.decls[d];
      if (x.name && !(x.flags & F_Local) && (!star || AllHas(mod, u.atoms[x.name], 0))) out.push_back({u.atoms[x.name], Ent{{m.f, d}}});
    }
    for (uint32_t i : info->imports)
      if (info->importIn[i] == kNone && (!star || AllHas(mod, u.atoms[u.imports[i].alias], 0))) {
        std::vector<Ent> e;
        Follow(m.f, false, i, e);
        if (offer && Private(m.f, i, e)) continue;
        out.push_back({u.atoms[u.imports[i].alias], e.empty() ? Ent() : e[0]});
      }
    for (uint32_t i : info->stars)
      if (info->importIn[i] == kNone) {
        const uint32_t from = Resolve(m.f, u.atoms[u.imports[i].module]);
        if (from != mod) Exports(from, out, true, depth + 1, offer);
      }
  }
  if (!star && !m.dir.empty())
    for (string& n : mods_->List(m.dir)) out.push_back({std::move(n), Ent()});
}

// ---------------------------------------------------------------- scopes
// What `a` is bound to in one scope. pos: where it is used (for the variables of comprehensions), kNone: from outside.
void Ctx::In(uint32_t f, bool body, DeclId scope, Atom a, uint32_t pos, bool localsOnly, std::vector<Ent>& out, std::vector<uint32_t>* imports) {
  const Info& info = body ? *files[f].body : *files[f].stub;
  const Unit& u = *info.u;
  const auto handle = [&](DeclId d) { return body ? FromBody(f, d) : DH{f, d}; };
  const Range r = info.Named(scope, a);
  // variables of comprehensions: the innermost around the place
  if (body) {
    DeclId best = kNone;
    uint32_t size = kNone;
    const Span whole = scope == kNone ? Span{0, kNone} : u.decls[scope].body;
    for (DeclId d : r) {
      const Decl& x = u.decls[d];
      if (x.kind != DeclKind::Local || pos == kNone || !(x.visible.has(pos) || x.nameSpan.has(pos)) || x.visible.len >= whole.len || x.visible.len >= size) continue;
      bool first = false;
      for (auto& [span, comp] : files[f].body->firsts) first = first || (span.has(pos) && u.exprs[comp].span.pos == x.visible.pos && u.exprs[comp].span.len == x.visible.len);
      if (!first) best = d, size = x.visible.len;
    }
    if (best != kNone) return Add(out, Ent{handle(best)});
    if (localsOnly) return;
  }
  const size_t was = out.size();
  const bool cls = scope != kNone && u.decls[scope].kind == DeclKind::Class;
  for (DeclId d : r) {
    const Decl& x = u.decls[d];
    if (cls && (x.flags & F_Implicit)) continue;
    if (x.kind == DeclKind::Local && body) {
      const Span whole = scope == kNone ? Span{0, kNone} : u.decls[scope].body;
      if (scope == kNone || cls || x.visible.len < whole.len) continue;  // of a comprehension
    }
    Add(out, Ent{handle(d)});
  }
  const Range im = info.Imports(scope, a);
  const auto left = [&](uint32_t i) { return (u.imports[i].flags & I_Global) != 0; };
  const bool live = std::any_of(im.begin(), im.end(), [&](uint32_t i) { return !left(i); });
  uint32_t last = 0;  // from _socket import AF_INET, and then AF_INET = AddressFamily.AF_INET: what is said last
  if (info.pyi && out.size() > was)
    for (DeclId d : r)
      if (!(u.decls[d].flags & F_Internal)) last = std::max(last, u.decls[d].nameSpan.pos);
  for (uint32_t i : im) {
    if ((live && left(i)) || u.imports[i].span.pos < last) continue;
    if (imports) imports->push_back(i);
    Follow(f, body, i, out);
  }
  if (out.size() == was && (!imports || imports->empty()) && !info.stars.empty()) {
    const string name = u.atoms[a];
    for (int dead = 0; dead < 2 && out.size() == was; dead++)
    for (uint32_t i : info.stars) {
      if (info.importIn[i] != scope || left(i) != (dead != 0)) continue;
      const uint32_t from = Resolve(f, u.atoms[u.imports[i].module]);
      if (from && mods[from].f != f && AllHas(from, name, 0)) Export(from, name, out, 1);
    }
  }
}

void Ctx::Tidy(std::vector<Ent>& v) {
  auto dead = [&](const Ent& e) { return e.d && (D(e.d).flags & F_Internal); };
  size_t live = 0;
  for (const Ent& e : v) live += !dead(e);
  if (live && live < v.size()) v.erase(std::remove_if(v.begin(), v.end(), dead), v.end());
}

bool Ctx::Lookup(uint32_t f, bool body, std::string_view name, uint32_t pos, std::vector<Ent>& out, DeclId* scope, std::vector<uint32_t>* imports) {
  if (body && !BodyOf(f)) body = false;
  const Info& info = body ? *files[f].body : *files[f].stub;
  const Unit& u = *info.u;
  const Atom a = info.Find(name);
  if (scope) *scope = kNone;
  const size_t was = out.size();
  // Is all that binds the name in this scope behind the place? Then it is not what is meant, in code that runs in order.
  auto later = [&](size_t from) {
    if (pos == kNone) return false;
    for (size_t i = from; i < out.size(); i++) {
      const Ent& e = out[i];
      if (!e.d || e.d.f != f) return false;
      const Decl& x = D(e.d);
      if (x.kind == DeclKind::TypeParam || x.kind == DeclKind::Param) return false;
      const bool var = IsVar(e.d);
      const uint32_t since = var ? x.span.end() : x.nameSpan.pos;
      if (pos >= since || x.nameSpan.has(pos)) return false;
      if (info.pyi && !(var && x.type && x.span.has(pos))) return false;  // x: x
    }
    return out.size() > from;
  };
  if (a) {
    std::vector<Ent> kept;
    bool direct = true;     // still in the scope the place is in
    bool global = false;
    for (DeclId d = info.ScopeAt(pos == kNone ? 0 : pos);; d = u.decls[d].parent) {
      const bool cls = d != kNone && u.decls[d].kind == DeclKind::Class;
      const DeclKind kind = d == kNone ? DeclKind::Namespace : u.decls[d].kind;
      const bool scopeful = d == kNone || cls || kind == DeclKind::Function || kind == DeclKind::Method || kind == DeclKind::Property;
      if (scopeful) {
        // type parameters are seen in the head too
        if (d != kNone && !global)
          for (DeclId k : info.Named(d, a))
            if (u.decls[k].kind == DeclKind::TypeParam) Add(out, Ent{body ? FromBody(f, k) : DH{f, k}});
        if (out.size() > was) return true;
        std::vector<uint32_t> im;
        const size_t at = out.size();
        bool inner = false;  // in a comprehension of the class
        if (cls && body && direct && pos != kNone)
          for (auto& [span, comp] : files[f].body->firsts) inner = inner || (u.exprs[comp].span.has(pos) && !span.has(pos) && u.decls[d].body.has(u.exprs[comp].span.pos));
        if (d != kNone && body) In(f, body, d, a, pos, true, out, &im);  // of a comprehension
        if (out.size() == at && !(global && d != kNone) && !(cls && (!direct || inner))) {
          bool elsewhere = false;
          if (body && d != kNone) {
            const auto& o = files[f].body->outer;
            auto it = std::lower_bound(o.begin(), o.end(), std::pair<uint64_t, bool>((uint64_t)d << 32 | a, false));
            if (it != o.end() && it->first == ((uint64_t)d << 32 | a)) elsewhere = true, global = global || it->second;
          }
          if (!elsewhere) In(f, body, d, a, pos, false, out, &im);
        }
        if (out.size() > at || !im.empty()) {
          if (scope) *scope = d;
          if (direct && (cls || d == kNone) && kept.empty() && im.empty() && later(at)) {
            kept.assign(out.begin() + at, out.end());
            out.resize(at);
          } else {
            if (imports) *imports = im;
            Tidy(out);
            return true;
          }
        }
        direct = false;
      }
      if (d == kNone) break;
    }
    // type parameters in the head of what the place is in the head of
    if (body || pos != kNone)
      for (DeclId k : info.named) {
        const Decl& x = u.decls[k];
        if (x.name == a && x.kind == DeclKind::TypeParam && x.visible.has(pos)) out.clear(), Add(out, Ent{body ? FromBody(f, k) : DH{f, k}});
      }
    if (out.size() > was) return true;
    if (!kept.empty()) {
      if (builtins_ != kNone && builtins_ != f) {
        const auto& b = files[builtins_].stub;
        if (const Atom x = b->Find(name); x && !b->Named(kNone, x).empty()) {
          In(builtins_, false, kNone, x, kNone, false, out, nullptr);
          Tidy(out);
          if (scope) *scope = kNone;
          return out.size() > was;
        }
      }
      out.insert(out.end(), kept.begin(), kept.end());
      Tidy(out);
      return true;
    }
  }
  if (files[f].stub->package && a)  // from .x import y, in the package itself: that makes x a name of it too
    for (const lang::Import& i : u.imports)
      if (i.module && u.atoms[i.module].size() == name.size() + 1 && u.atoms[i.module][0] == '.' && u.atoms[i.module].ends_with(name)) {
        if (const uint32_t m = Resolve(f, u.atoms[i.module])) Add(out, Ent{{}, m});
        if (out.size() > was) return true;
        break;
      }
  if (builtins_ != kNone && builtins_ != f && name != "reveal_type") {
    const auto b = files[builtins_].stub;
    if (const Atom x = b->Find(name); x && !b->Named(kNone, x).empty()) In(builtins_, false, kNone, x, kNone, false, out, nullptr);
    Tidy(out);
  }
  if (imports) imports->clear();
  return out.size() > was;
}

void Ctx::Names(uint32_t f, uint32_t pos, std::vector<std::pair<string, Ent>>& out) {
  if (!BodyOf(f)) return;
  const Body& info = *files[f].body;
  const Unit& u = *info.u;
  // Behind the last line of a function its body is over for the parser, not for who writes there: the indentation says.
  DeclId at = info.ScopeAt(pos);
  const string& s = *info.text;
  uint32_t line = std::min<uint32_t>(pos, (uint32_t)s.size()), col = 0;
  while (line && s[line - 1] != '\n') line--;
  for (uint32_t i = line; i < pos && i < s.size() && (s[i] == ' ' || s[i] == '\t'); i++) col = s[i] == '\t' ? (col | 7) + 1 : col + 1;
  if (col) {
    auto column = [&](uint32_t p) {
      uint32_t b = p, c = 0;
      while (b && s[b - 1] != '\n') b--;
      for (; b < p; b++) c = s[b] == '\t' ? (c | 7) + 1 : c + 1;
      return c;
    };
    DeclId best = kNone;
    for (DeclId d : info.scopes) {
      if (u.decls[d].span.pos >= line) break;
      if (!u.decls[d].name || column(u.decls[d].span.pos) >= col) continue;
      // nothing with less indentation between
      bool over = false;
      for (uint32_t p = u.decls[d].body.end(); p < line && !over; p++)
        if (s[p] == '\n' && p + 1 < line && s[p + 1] != ' ' && s[p + 1] != '\t' && s[p + 1] != '\n' && s[p + 1] != '\r' && s[p + 1] != '#') over = true;
      if (!over && u.decls[d].body.end() + 4096 > pos) best = d;
    }
    if (best != kNone && !u.decls[best].body.has(pos)) at = best;
  }
  bool direct = true;
  for (DeclId d = at;; d = u.decls[d].parent) {
    const bool cls = d != kNone && u.decls[d].kind == DeclKind::Class;
    for (DeclId k : info.Kids(d)) {
      const Decl& x = u.decls[k];
      if (!x.name) continue;
      if (cls && x.kind != DeclKind::TypeParam && (!direct || (x.flags & F_Implicit))) continue;
      if (x.kind == DeclKind::Local && !x.visible.has(pos)) {
        const Span whole = d == kNone ? Span{0, kNone} : u.decls[d].body;
        if (x.visible.len < whole.len) continue;
      }
      out.push_back({u.atoms[x.name], Ent{FromBody(f, k)}});
    }
    if (!cls || direct)
      for (uint32_t i : info.imports)
        if (info.importIn[i] == d) {
          std::vector<Ent> e;
          Follow(f, true, i, e);
          out.push_back({u.atoms[u.imports[i].alias], e.empty() ? Ent() : e[0]});
        }
    direct = false;
    if (d == kNone || Stop()) break;
  }
  for (uint32_t i : info.stars) Exports(Resolve(f, u.atoms[u.imports[i].module]), out, true);
  if (builtins_ != kNone && builtins_ != f) {
    const auto b = files[builtins_].stub;
    for (DeclId d : b->Kids(kNone)) {
      const string& n = b->u->atoms[b->u->decls[d].name];
      if (!n.empty() && (n[0] != '_' || n.starts_with("__")) && n != "function" && n != "ellipsis" && n != "reveal_type" && n != "reveal_locals")
        out.push_back({n, Ent{{builtins_, d}}});
    }
  }
}

// ---------------------------------------------------------------- from a stub to its source
void Ctx::Source(const Ent& e, std::vector<Ent>& out) {
  if (e.mod) {
    const uint32_t f = mods[e.mod].f;
    if (f != kNone && files[f].stub->pyi)
      if (const wstring src = mods_->SourceOf(files[f].path); !src.empty())
        if (const uint32_t g = FileAt(src); g != kNone) return Add(out, Ent{{}, ModOfFile(g)});
    return Add(out, e);
  }
  if (!e.d || !files[e.d.f].stub->pyi) return Add(out, e);
  const wstring src = mods_->SourceOf(files[e.d.f].path);
  const uint32_t g = src.empty() ? kNone : FileAt(src);
  if (g == kNone) return Add(out, e);
  std::vector<std::string_view> names;
  for (DH d = e.d; d; d = Parent(d)) names.push_back(Name(d));
  std::vector<Ent> at;
  Export(ModOfFile(g), names.back(), at);
  Tidy(at);
  for (size_t i = names.size() - 1; i-- > 0 && !at.empty();) {
    std::vector<Ent> in;
    for (const Ent& x : at)
      if (x.d && D(x.d).kind == DeclKind::Class && in.empty()) Own(x.d, names[i], in, true);
    at = std::move(in);
  }
  Tidy(at);
  size_t n = 0;
  const bool cls = D(e.d).kind == DeclKind::Class;
  for (const Ent& x : at)
    if (x.d && !files[x.d.f].stub->pyi && (!cls || D(x.d).kind == DeclKind::Class)) Add(out, x), n++;
  if (!n && !at.empty())
    for (const Ent& x : at)
      if (x.d && !files[x.d.f].stub->pyi) Add(out, x), n++;
  if (!n) Add(out, e);
}

DH Ctx::OuterClass(DH fn) {
  const DH p = Parent(fn);
  return p && D(p).kind == DeclKind::Class ? p : DH();
}

DeclId Ctx::FnAt(uint32_t f, uint32_t pos) {
  const Info& i = *files[f].body;
  DeclId d = i.ScopeAt(pos);
  while (d != kNone && i.u->decls[d].kind == DeclKind::Class) d = i.u->decls[d].parent;
  return d;
}

}  // namespace lang::py
