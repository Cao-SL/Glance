// C / C++ resolver: files, scopes and names (see binder.h).
#include "binder.h"

#include "../../textio.h"

namespace lang::cpp {

static bool IsImplied(const Decl& d) { return d.kind == DeclKind::Namespace && (d.flags & (F_Implicit | F_Exported)) == F_Implicit; }

Binder::Binder(const Query& query, std::shared_ptr<Store> keep) : q(query), ws(*query.ws), store(keep ? std::move(keep) : Store::Get()), top_(&topMark_) {
  char here;
  top_ = &here;
  strs = {"", "?"}, strIx_[""] = 0;
  envs.emplace_back(), envIx_[{}] = 0;
  tyStore_.emplace_back();
  ty.push_back(&tyStore_.back());
  tyIx_[ty[0]] = 0;
  Ty nothing;
  nothing.name = 1;
  New(std::move(nothing));  // tNothing
}

bool Binder::Open() {
  const wstring path = ws.PathOf(q.file);
  if (path.empty()) return false;
  set = store->SetFor(ws.Root(), path);
  home = FileOf(store->PathId(path));
  File& f = files[home];
  f.id = q.file, f.own = true;
  f.body = f.stub = store->BodyOf(ws, f.path, q.cancel);
  if (!f.body) return false;
  f.text = f.body->text;
  f.triedBody = f.triedStub = f.triedText = f.same = true;
  return true;
}

// ---------------------------------------------------------------- files
uint32_t Binder::FileOf(uint32_t path) {
  auto [it, fresh] = fileIx_.try_emplace(path, (uint32_t)files.size());
  if (fresh) {
    File& f = files.emplace_back();
    f.path = path, f.name = store->Path(path), f.own = PathUnder(f.name, ws.Root());
  }
  return it->second;
}

uint32_t Binder::FileOfId(FileId id) {
  const uint32_t f = FileOf(store->PathId(ws.PathOf(id)));
  files[f].id = id;
  return f;
}

FileId Binder::IdOf(uint32_t f) {
  if (files[f].id == kNone) files[f].id = ws.FileAt(files[f].name);
  return files[f].id;
}

const Info* Binder::Stub(uint32_t f) {
  File& x = files[f];
  if (!x.triedStub) x.triedStub = true, x.stub = store->InfoOf(ws, x.path, q.cancel);
  return x.stub.get();
}

// The declarations that a stub and a Unit with bodies have in common: in the same order in both.
static std::vector<DeclId> Shared(const Unit& u) {
  std::vector<DeclId> v;
  std::vector<bool> drop(u.decls.size());
  v.reserve(u.decls.size());
  for (DeclId d = 0; d < u.decls.size(); d++) {
    const Decl& x = u.decls[d];
    drop[d] = (x.parent != kNone && drop[x.parent]) || x.kind == DeclKind::Local || x.kind == DeclKind::Label ||
              (x.flags & F_Local && x.kind != DeclKind::Param && x.kind != DeclKind::TypeParam);
    if (!drop[d]) v.push_back(d);
  }
  return v;
}

static void Pair(const Unit& stub, const Unit& body, std::vector<uint32_t>& toStub, std::vector<uint32_t>& toBody) {
  const auto a = Shared(stub), b = Shared(body);
  toStub.assign(body.decls.size(), kNone), toBody.assign(stub.decls.size(), kNone);
  if (a.size() != b.size()) return;  // (two states of the file)
  for (size_t i = 0; i < a.size(); i++) toBody[a[i]] = b[i], toStub[b[i]] = a[i];
}

const Info* Binder::Body(uint32_t f) {
  File& x = files[f];
  if (!x.triedBody) {
    x.triedBody = true;
    if (!Stub(f)) return nullptr;
    x.body = store->BodyOf(ws, x.path, q.cancel);
    if (x.body) x.text = x.body->text, x.triedText = true, Pair(*x.stub->u, *x.body->u, x.toStub, x.toBody);
  }
  return x.body.get();
}

const Table* Binder::TableOf(uint32_t f) {
  File& x = files[f];
  if (!x.triedTable) {
    x.triedTable = true;
    x.table = x.same ? store->HomeTable(*set, x.path, x.name, x.body) : store->TableOf(ws, *set, x.path, q.cancel);
  }
  return x.table.get();
}

sv Binder::Text(uint32_t f) {
  File& x = files[f];
  if (!x.triedText) {
    x.triedText = true;
    x.text = store->TextFor(ws, x.path);
  }
  return x.text ? sv(*x.text) : sv();
}

DH Binder::FromBody(uint32_t f, DeclId d) {
  File& x = files[f];
  if (x.same) return {f, d};
  return d < x.toStub.size() && x.toStub[d] != kNone ? DH{f, x.toStub[d]} : DH{f, d | kBody};
}

DH Binder::ToBody(DH d) {
  File& x = files[d.f];
  if (d.id & kBody || x.same) return d;
  if (!Body(d.f) || d.id >= x.toBody.size() || x.toBody[d.id] == kNone) return {};
  return {d.f, x.toBody[d.id] | kBody};
}

bool Binder::IsOff(DH d) {
  const Table* t = TableOf(d.f);
  return t && t->Off(D(d).nameSpan.len ? D(d).nameSpan.pos : D(d).span.pos);
}

bool Binder::Defines(DH d) {
  const Decl& x = D(d);
  if (x.kind == DeclKind::Field && !(x.flags & F_Static)) return true;
  if (x.kind == DeclKind::Field && !Outside(d)) return (x.flags & (F_Const | F_NoBody)) == F_Const;
  if (IsType(x.kind) && x.kind != DeclKind::TypeAlias && x.kind != DeclKind::TypeParam) return x.body.len != 0;
  return !(x.flags & F_NoBody) || (x.flags & F_Abstract);
}

// ---------------------------------------------------------------- what is included
const Binder::Reach& Binder::ReachOf(uint32_t f) {
  auto& r = reach_[f];
  if (r) return *r;
  r = std::make_unique<Reach>();
  Reach& x = *r;
  std::vector<uint32_t> todo;
  for (auto& p : set->cfg->forced) todo.push_back(store->PathId(p));
  if (const Table* t = TableOf(f)) todo.insert(todo.end(), t->includes.begin(), t->includes.end());
  x.ids.insert(files[f].path);
  std::reverse(todo.begin(), todo.end());
  if (todo.size()) store->Warm(ws, *set, todo, q.cancel);
  while (!todo.empty() && !Stop()) {
    const uint32_t p = todo.back();
    todo.pop_back();
    if (!x.ids.insert(p).second) continue;
    auto t = store->TableOf(ws, *set, p, q.cancel);
    if (!t) continue;
    todo.insert(todo.end(), t->includes.rbegin(), t->includes.rend());
    x.files.push_back({p, std::move(t)});
  }
  // the workspace's own first
  std::stable_partition(x.files.begin(), x.files.end(), [](auto& e) { return e.second->own; });
  return x;
}

const Binder::Reach* Binder::Through() {
  if (triedThrough_) return through_;
  triedThrough_ = true;
  const wstring& n = files[home].name;
  const size_t dot = n.find_last_of(L'.');
  if (!files[home].own || dot == n.npos || (n[dot + 1] | 32) == L'c') return nullptr;
  const uint32_t p = store->SourceOf(ws, *set, files[home].path, *files[home].body, q.cancel);
  if (p == kNone || files[home].path == p) return nullptr;
  throughFile_ = FileOf(p);
  return through_ = &ReachOf(throughFile_);
}

const Binder::Reach& Binder::View(uint32_t f) {
  if (f == home) return ReachOf(home);
  const Reach& h = ReachOf(home);
  return h.ids.count(files[f].path) ? h : ReachOf(f);
}

// ---------------------------------------------------------------- namespaces
void Binder::AddFound(Found& to, const Found& more) {
  for (auto& m : more.v)
    if (std::none_of(to.v.begin(), to.v.end(), [&](const Mem& x) { return x.d == m.d; })) to.v.push_back(m);
  if (!to.space) to.space = more.space, to.alias = more.alias;
  if (!to.type) to.type = more.type;
  to.unsure |= more.unsure;
}

Found Binder::ResolveImport(uint32_t f, uint32_t body, const Import& m, uint32_t index) {
  Busy b(busyImport_, (uint64_t)f << 32 | index | body);
  if (!b.ok || !m.type) return {};
  Found r = NodeName({f, m.type | body}, 0);
  if (r.space && !r.alias) r.alias = {f, index | body};
  return r;
}

// The names of one file in a namespace.
void Binder::FromFile(uint32_t f, uint32_t space, sv name, Found& out) {
  const Info* i = Stub(f);
  if (!i) return;
  const Atom a = i->Find(name);
  if (!a) return;
  const Unit& u = *i->u;
  for (auto* list : {&i->spaces, &i->implied}) {
    auto r = std::equal_range(list->begin(), list->end(), std::pair<uint32_t, DeclId>{space, 0}, [](auto& x, auto& y) { return x.first < y.first; });
    for (auto it = r.first; it != r.second; ++it) {
      auto [b, e] = i->Named(it->second, a);
      for (; b != e; ++b) {
        const Decl& d = u.decls[b->d];
        if (d.kind == DeclKind::Macro || d.flags & F_Local) continue;
        if (d.kind == DeclKind::Namespace) {
          if (!IsImplied(d)) out.space = i->PathOf(b->d);
          continue;
        }
        out.v.push_back({{f, b->d}});
      }
    }
  }
  if (set->cfg->c && space == kGlobal)  // C: what is declared in a struct is declared around it as well
    for (auto& e : i->named) {
      if (e.name != a || e.scope >= u.decls.size()) continue;
      const DeclKind k = u.decls[e.d].kind;
      if (k == DeclKind::EnumMember || k == DeclKind::Enum || (IsClassKind(k) && u.decls[e.scope].kind != DeclKind::Namespace)) out.v.push_back({{f, e.d}});
    }
  for (uint32_t k = 0; k < u.imports.size(); k++) {
    const Import& m = u.imports[k];
    if (m.kind == ImportKind::Alias && m.alias == a && !(m.flags & I_Dynamic) && (m.scope == kNone ? kGlobal : i->PathOf(m.scope)) == space)
      AddFound(out, ResolveImport(f, 0, m, k));
  }
}

const Found& Binder::InSpace(uint32_t from, uint32_t space, sv name, bool everywhere) {
  static const Found none;
  if (name.empty()) return none;
  const Reach& r = View(from);
  const uint32_t view = &r == reach_[home].get() ? home : from;
  auto key = std::make_tuple(view * 8 + level_ * 2 + everywhere, space, string(name));
  if (auto it = spaces_.find(key); it != spaces_.end()) return *it->second;
  Busy busy(busySpace_, ((uint64_t)space << 32 | HashOn(view * 4 + level_, name)));
  if (!busy.ok) return none;
  auto out = std::make_unique<Found>();
  const uint32_t h = Inside(space, name);
  FromFile(view, space, name, *out);
  for (auto& [path, t] : r.files) {
    if (t->Has(h)) FromFile(FileOf(path), space, name, *out);
    else if (!out->space && t->Opens(h)) out->space = h;
    if (Stop()) break;
  }
  if (view != from) FromFile(from, space, name, *out);
  if (!*out && level_ >= 1 && view == home && !stopped)
    if (const Reach* more = Through()) {
      FromFile(throughFile_, space, name, *out);
      for (auto& [path, t] : more->files) {
        if (r.ids.count(path)) continue;
        if (t->Has(h)) FromFile(FileOf(path), space, name, *out);
        else if (!out->space && t->Opens(h)) out->space = h;
        if (Stop()) break;
      }
    }
  {
    std::vector<Mem> v;
    for (auto& m : out->v)
      if (std::none_of(v.begin(), v.end(), [&](auto& x) { return x.d == m.d; })) v.push_back(m);
    out->v.swap(v);
  }
  // Nothing but "class X;"? Then what the workspace has counts as well.
  if (everywhere && !out->space && (level_ == 2 || !out->v.empty()) && std::all_of(out->v.begin(), out->v.end(), [&](auto& m) { return IsClassKind(D(m.d).kind) && !Defines(m.d); })) {
    std::vector<DH> all;
    Everywhere(space, name, all);
    const bool empty = out->v.empty();
    for (DH d : all) {
      if (D(d).kind == DeclKind::Namespace) {
        if (empty && !out->space && !IsImplied(D(d))) out->space = h, out->remote = true;
        continue;
      }
      if (std::any_of(out->v.begin(), out->v.end(), [&](auto& m) { return m.d == d; })) continue;
      if (!empty && !(IsClassKind(D(d).kind) && Defines(d))) continue;
      out->v.push_back({d});
      out->remote = empty;
    }
  }
  return *(spaces_[key] = std::move(out));
}

Found Binder::In(uint32_t from, uint32_t space, sv name) {
  const int was = level_;
  Found r;
  for (int l = was; l < 3 && !r; l++) {
    if (l == 1 && !Through()) continue;
    level_ = l;
    r = InSpace(from, space, name);
  }
  level_ = was;
  return r;
}

void Binder::Everywhere(uint32_t scope, sv name, std::vector<DH>& out, uint32_t close) {
  std::vector<DeclRef> refs;
  ws.DeclsNamed(name, CppFrontend(), refs, 20000);
  FileId last = kNone;
  std::shared_ptr<const Unit> u;
  uint32_t f = kNone;
  for (auto& r : refs) {
    if (Stop()) return;
    if (r.file != last) last = r.file, u = ws.Stub(r.file), f = kNone;
    if (!u || r.decl >= u->decls.size()) continue;
    const Decl& d = u->decls[r.decl];
    if (d.kind == DeclKind::Macro || d.kind == DeclKind::Param || d.kind == DeclKind::TypeParam) continue;
    // the path of its scope, without making tables for the file
    DeclId p = ScopeOf(*u, r.decl), chain[64];
    int n = 0;
    for (; p < u->decls.size() && n < 64; p = u->decls[p].parent) chain[n++] = p;
    uint32_t h = kGlobal;
    while (n--) {
      const Decl& e = u->decls[chain[n]];
      if (e.name && !(e.kind == DeclKind::Namespace && !IsImplied(e) && e.flags & F_Partial)) h = Inside(h, u->atoms[e.name]);
    }
    if (h != scope) continue;
    if (f == kNone) {
      f = FileOfId(r.file);
      if (!Stub(f)) continue;
    }
    DeclId id = r.decl;
    if (files[f].same) {  // the file of the question is only there with bodies
      if (files[f].toBody.empty()) Pair(*u, *files[f].body->u, files[f].toStub, files[f].toBody);
      id = id < files[f].toBody.size() ? files[f].toBody[id] : kNone;
      if (id == kNone) continue;
    } else if (id >= files[f].stub->u->decls.size()) {
      continue;
    }
    out.push_back({f, id});
  }
}

const Found& Binder::Macro(uint32_t from, sv name) {
  const Reach& r = View(from);
  const uint32_t view = &r == reach_[home].get() ? home : from;
  auto key = std::make_tuple(view * 8, 1u, string(name));
  if (auto it = spaces_.find(key); it != spaces_.end()) return *it->second;
  auto out = std::make_unique<Found>();
  auto add = [&](uint32_t f) {
    const Info* i = Stub(f);
    if (!i) return;
    auto [b, e] = i->Named(Info::kFile, i->Find(name));
    for (; b != e; ++b)
      if (i->u->decls[b->d].kind == DeclKind::Macro) out->v.push_back({{f, b->d}});
  };
  add(view);
  if (view != from) add(from);
  const uint32_t h = MacroHash(name);
  for (auto& [path, t] : r.files) {
    if (!t->Has(h)) continue;
    const uint32_t f = FileOf(path);
    if (f == from || f == view) continue;
    add(f);
  }
  if (out->v.empty() && view == home && !stopped)
    if (const Reach* more = Through())
      for (auto& [path, t] : more->files)
        if (t->Has(h)) add(FileOf(path));
  if (out->v.size() > 1) Clean(*out, 0);
  return *(spaces_[key] = std::move(out));
}

// Of several definitions of a macro those that can be the one at a place of the question's file.
void Binder::MacroAt(std::vector<Mem>& v, uint32_t pos) {
  if (v.size() < 2) return;
  const sv t = Text(home);
  std::vector<Mem> mine;
  for (auto& m : v)
    if (m.d.f == home && D(m.d).span.pos < pos) mine.push_back(m);
  if (mine.empty()) return;
  std::sort(mine.begin(), mine.end(), [&](auto& a, auto& b) { return D(a.d).span.pos > D(b.d).span.pos; });
  std::vector<Mem> keep;
  for (auto& m : mine) {
    keep.push_back(m);
    // Is the place in the same branch of every #if?
    int depth = 0;
    bool same = true;
    for (size_t i = t.find('\n', D(m.d).span.pos); i < pos && same; i = t.find('\n', i + 1)) {
      size_t k = i + 1;
      while (k < pos && (t[k] == ' ' || t[k] == '\t')) k++;
      if (k >= pos || t[k] != '#') continue;
      k++;
      while (k < pos && (t[k] == ' ' || t[k] == '\t')) k++;
      const sv w = t.substr(k, 5);
      if (w.starts_with("if")) depth++;
      else if (w.starts_with("endif")) same = --depth >= 0;
      else if (w.starts_with("el") && !depth) same = false;
    }
    if (same) {
      v = std::move(keep);
      return;
    }
  }
}


// "a::b|x::y": a::b of a using-directive, written in the namespace x::y.
uint32_t Binder::ResolveSpace(uint32_t from, sv path) {
  sv around = path.substr(path.find('|') + 1);
  path = path.substr(0, path.find('|'));
  uint32_t at = 0;
  bool first = true;
  while (!path.empty()) {
    const size_t c = path.find("::");
    sv part = path.substr(0, c);
    path = c == path.npos ? sv() : path.substr(c + 2);
    while (!part.empty() && (unsigned char)part.front() <= ' ') part.remove_prefix(1);
    while (!part.empty() && (unsigned char)part.back() <= ' ') part.remove_suffix(1);
    if (part.empty()) {
      if (!first) return 0;
      at = kGlobal, first = false;
      continue;
    }
    if (!first) {
      at = InSpace(from, at, part).space;
    } else {
      for (;;) {
        uint32_t scope = kGlobal;
        for (size_t i = 0; i < around.size();) {
          const size_t e = std::min(around.find("::", i), around.size());
          scope = Inside(scope, around.substr(i, e - i));
          i = e + 2;
        }
        at = InSpace(from, scope, part).space;
        if (at || around.empty()) break;
        const size_t c2 = around.rfind("::");
        around = c2 == around.npos ? sv() : around.substr(0, c2);
      }
    }
    if (!at) return 0;
    first = false;
  }
  return at;
}

// The namespaces that using-directives add to `space` as seen at a place.
bool Binder::UsingSpaces(uint32_t from, uint32_t space, uint32_t f, uint32_t body, uint32_t pos, std::vector<uint32_t>& out) {
  auto add = [&](uint32_t s) {
    if (s && s != space && std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
  };
  const Info* i = body ? Body(f) : Stub(f);
  if (i) {
    const Unit& u = *i->u;
    for (auto& m : u.imports) {
      if (m.kind != ImportKind::Namespace || (m.scope == kNone ? kGlobal : i->PathOf(m.scope)) != space) continue;
      if (m.flags & I_Dynamic) {
        const DeclId fn = i->ScopeAt(m.span.pos);
        if (pos < m.span.pos || fn == kNone || !u.decls[fn].span.has(pos)) continue;
      }
      add(ResolveSpace(from, string(u.atoms[m.module]) + "|" + i->PathText(m.scope)));
    }
  }
  std::vector<const std::pair<uint32_t, string>*> list;
  const Reach& r = View(from);
  for (auto& [path, t] : r.files)
    for (auto& x : t->usings)
      if (x.first == space && path != files[f].path) list.push_back(&x);
  for (auto* x : list) add(ResolveSpace(from, x->second));
  return !out.empty();
}

// ---------------------------------------------------------------- scopes
sv Binder::WordBefore(uint32_t f, uint32_t pos) {
  sv t = Text(f).substr(0, pos);
  bool line = false;
  while (!t.empty() && (unsigned char)t.back() <= ' ') line |= t.back() == '\n', t.remove_suffix(1);
  if (line) {  // not out of a comment
    const size_t b = t.find_last_of('\n') + 1;
    if (t.substr(b).find("//") != t.npos || t.ends_with("*/")) return {};
  }
  size_t n = t.size();
  while (n && (isalnum((unsigned char)t[n - 1]) || t[n - 1] == '_')) n--;
  return t.substr(n);
}

void Binder::Clean(Found& f, int flags, sv before) {
  auto keep = [&](auto&& want) {
    std::vector<Mem> v;
    for (auto& m : f.v)
      if (want(m)) v.push_back(m);
    if (!v.empty()) f.v.swap(v);
  };
  if (flags & (L_Type | L_Space)) {
    std::vector<Mem> v;
    for (auto& m : f.v)
      if (IsType(D(m.d).kind)) v.push_back(m);
    f.v.swap(v);
    if (flags & L_Tag) keep([&](auto& m) { return D(m.d).kind != DeclKind::TypeAlias; });
    else keep([&](auto& m) { return D(m.d).kind == DeclKind::TypeAlias || D(m.d).kind == DeclKind::TypeParam; });  // typedef struct X {} X;
  } else {
    keep([&](auto& m) { return !IsType(D(m.d).kind); });
  }
  if (f.v.size() > 1) {
    const Table* t = TableOf(home);
    if (!t || !t->Off(q.pos)) keep([&](auto& m) { return !IsOff(m.d); });
  }
}

DH Binder::QualifierClass(DH fn, uint32_t* space) {
  // the names in front of it, outermost first
  std::vector<DH> chain;
  for (DH p = Parent(fn); p && IsImplied(D(p)); p = Parent(p)) chain.push_back(p);
  if (chain.empty()) return {};
  const uint64_t key = chain[0].key();
  if (auto it = defs_.find(key); it != defs_.end()) {
    if (it->second || !space) return it->second;
  }
  defs_[key] = {};
  std::reverse(chain.begin(), chain.end());
  const DH outer = Parent(chain[0]);
  const uint32_t body = fn.id & kBody;
  Found at;
  for (size_t i = 0; i < chain.size(); i++) {
    const sv name = Name(chain[i]);
    if (!i) at = LookupAt(fn.f, body, outer ? outer.id & ~kBody : kNone, D(chain[i]).span.pos, name, L_Type | L_Space | L_NoLocals);
    else if (at.space) at = In(fn.f, at.space, name), Clean(at, L_Type | L_Space);
    else if (!at.v.empty()) at = Member(DeclType(at.v[0]), name, L_Type);
    if (!at) return {};
  }
  if (!at.v.empty()) {
    DH d = at.v[0].d;
    if (D(d).kind == DeclKind::TypeAlias) d = Y(DeclType(at.v[0])).d;
    if (d) d = ClassDef(d);
    return defs_[key] = d;
  }
  if (space) *space = at.space;
  return {};
}

bool Binder::Outside(DH d) {
  const DH p = Parent(d);
  return p && IsImplied(D(p));
}

DH Binder::ClassAround(DH d) {
  for (int i = 0; d && i < 100; i++) {
    if (Outside(d))
      if (DH c = QualifierClass(d)) return c;
    d = Parent(d);
    if (d && IsClassKind(D(d).kind) && !(D(d).kind == DeclKind::Struct && !D(d).name)) return ClassDef(Canon(d));
  }
  return {};
}

uint32_t Binder::SpaceOf(DH d) {
  while (d && !(D(d).kind == DeclKind::Namespace && !IsImplied(D(d)))) d = Parent(d);
  return d ? I(d).PathOf(d.id & ~kBody) : kGlobal;
}

Found Binder::Lookup(uint32_t f, uint32_t body, uint32_t pos, sv name, int flags) {
  const Info* i = body ? Body(f) : Stub(f);
  if (!i) return {};
  return LookupAt(f, body, i->ScopeAt(pos), pos, name, flags);
}

Found Binder::LookupAt(uint32_t f, uint32_t body, DeclId scope, uint32_t pos, sv name, int flags) {
  const int was = level_;
  Found r;
  for (int l = was; l < 3; l++) {
    if (l == 1 && !Through()) continue;
    level_ = l;
    r = LookupIn(f, body, scope, pos, name, flags);
    if (r || flags & L_Members || Stop()) break;
  }
  level_ = was;
  return r;
}

// Whether `to` is still in the block that `from` stands in.
static bool SameBlock(sv t, size_t from, size_t to) {
  int depth = 0;
  to = std::min(to, t.size());
  for (size_t i = from; i < to; i++) {
    const char c = t[i];
    if (c == '{') {
      depth++;
    } else if (c == '}') {
      if (--depth < 0) return false;
    } else if (c == '/' && i + 1 < to && (t[i + 1] == '/' || t[i + 1] == '*')) {
      i = t[i + 1] == '/' ? t.find('\n', i) : t.find("*/", i + 2);
      if (i == t.npos) return true;
    } else if (c == '"' || (c == '\'' && (!i || !isalnum((unsigned char)t[i - 1])))) {
      for (i++; i < to && t[i] != c && t[i] != '\n'; i++) i += t[i] == '\\';
    }
  }
  return true;
}

Found Binder::LookupIn(uint32_t f, uint32_t body, DeclId scope, uint32_t pos, sv name, int flags) {
  if (files[f].same) body = 0;
  const Info* i = body ? Body(f) : Stub(f);
  Found out;
  if (!i || name.empty() || Deep() || Stop()) return out;
  const Unit& u = *i->u;
  struct Loc {
    uint32_t start;
    DeclId d;
    uint32_t import = kNone;
  };
  std::vector<Loc> loc;
  if (!(flags & (L_NoLocals | L_Members))) {
    auto [b, e] = i->Locals(i->Find(name));
    for (; b != e; ++b) {
      const Decl& x = u.decls[*b];
      Span at = x.visible;
      if (x.kind == DeclKind::TypeParam) {
        if (x.parent == kNone) continue;
        at = u.decls[x.parent].span;
      } else {
        const uint32_t s = ScopeOf(u, *b);
        if (s < u.decls.size() && (IsClassKind(u.decls[s].kind) || u.decls[s].kind == DeclKind::Enum)) continue;
      }
      if (!at.has(pos) && !(pos == at.end() && pos == u.decls[*b].span.end())) continue;
      if (flags & (L_Type | L_Space) && !IsType(x.kind)) continue;
      // [x = x]: the value is the x outside
      if (x.kind == DeclKind::Local && !x.type && x.span.pos == x.nameSpan.pos && pos > x.nameSpan.pos && x.span.has(pos) && x.parent != kNone &&
          u.decls[x.parent].kind == DeclKind::Function && !u.decls[x.parent].name && !u.decls[x.parent].body.has(pos))
        continue;
      loc.push_back({at.pos, *b});
    }
    if (const Atom a = i->Find(name))  // using a::b; in a function
      for (uint32_t k = 0; k < u.imports.size(); k++) {
        const Import& m = u.imports[k];
        if (m.alias != a || !(m.flags & I_Dynamic) || m.kind != ImportKind::Alias || pos < m.span.end()) continue;
        const DeclId fn = i->ScopeAt(m.span.pos);
        if (fn != kNone && u.decls[fn].span.has(pos) && SameBlock(Text(f), m.span.end(), pos)) loc.push_back({m.span.pos, 0, k});
      }
    std::sort(loc.begin(), loc.end(), [](auto& a, auto& b) { return a.start != b.start ? a.start > b.start : a.d > b.d; });
  }
  const uint32_t view = f;
  auto local = [&](uint32_t from) {  // one that belongs to a scope which begins there
    for (; !loc.empty() && loc[0].start >= from; loc.erase(loc.begin())) {
      if (loc[0].import == kNone) {
        out.v.push_back({Canon({f, loc[0].d | body})});
        return true;
      }
      Found m = ResolveImport(f, body, u.imports[loc[0].import], loc[0].import);
      if (flags & (L_Type | L_Space)) std::erase_if(m.v, [&](auto& x) { return !IsType(D(x.d).kind); });
      if (!m) continue;
      AddFound(out, m);
      return true;
    }
    return false;
  };
  auto member = [&](T cls) {
    Found m = Member(cls, name, flags);
    if (flags & (L_Type | L_Space)) std::erase_if(m.v, [&](auto& x) { return !IsType(D(x.d).kind); });
    if (m) {
      m.unsure |= out.unsure;
      out = std::move(m);
      return true;
    }
    out.unsure |= m.unsure;
    return false;
  };
  auto space = [&](uint32_t s) {
    Found m = InSpace(view, s, name);
    std::vector<uint32_t> more;
    if ((!m || m.remote || std::all_of(m.v.begin(), m.v.end(), [&](auto& x) { return IsFn(D(x.d).kind); })) && UsingSpaces(view, s, f, body, pos, more))
      for (size_t k = 0; k < more.size() && k < 32; k++) {
        const Found& g = InSpace(view, more[k], name, false);
        if (m.remote && g) m = {};
        AddFound(m, g);
        UsingSpaces(view, more[k], f, body, pos, more);
      }
    if (!m) return false;
    Clean(m, flags);
    if (!m) return false;
    m.unsure |= out.unsure;
    out = std::move(m);
    return true;
  };
  auto classes = [&](DH c) {  // a class and the ones around it, then its namespaces
    for (int n = 0; c && n < 32; n++) {
      if (member(Self(c))) return true;
      const DH p = Parent(c);
      if (Outside(c)) {
        c = QualifierClass(c);
        continue;
      }
      DH q2 = p;
      while (q2 && !IsClassKind(D(q2).kind)) q2 = Parent(q2);
      if (!q2) return false;
      c = q2;
    }
    return false;
  };
  auto spacesOf = [&](DH c, uint32_t stop) {  // namespaces around a class of another place, inner ones first
    DH p = c;
    while (p && !(D(p).kind == DeclKind::Namespace)) p = Parent(p);
    for (; p; p = Parent(p)) {
      if (IsImplied(D(p))) continue;
      const uint32_t s = I(p).PathOf(p.id & ~kBody);
      if (s != stop && s != kGlobal && space(s)) return true;
    }
    return false;
  };
  uint32_t done = 0;  // the namespace looked into last (an unnamed one has the path of the one around it)
  for (DeclId d = scope; d != kNone; d = u.decls[d].parent) {
    const Decl& x = u.decls[d];
    const DH h{f, d | body};
    if (IsClassKind(x.kind)) {
      if (x.kind == DeclKind::Struct && !x.name) continue;
      if (!x.body.has(pos)) continue;
      if (local(x.span.pos)) return out;
      if (member(Self(Canon(h)))) return out;
      if (flags & L_Members) return out;
      if (Outside(h)) {
        const DH c = QualifierClass(h);
        if (c && (classes(c) || spacesOf(c, 0))) return out;
      }
      continue;
    }
    if (x.kind == DeclKind::Enum) {
      if (x.body.has(pos)) {
        auto [b, e] = i->Named(d, i->Find(name));
        if (b != e) {
          out.v.push_back({Canon({f, b->d | body})});
          return out;
        }
      }
      continue;
    }
    if (x.kind == DeclKind::Namespace) {
      if (IsImplied(x)) continue;
      const uint32_t s = i->PathOf(d);
      if (!x.name && s != done) {  // the unnamed one of this file: what it has hides what is around it
        Found m;
        auto r = std::equal_range(i->spaces.begin(), i->spaces.end(), std::pair<uint32_t, DeclId>{s, 0}, [](auto& p, auto& q2) { return p.first < q2.first; });
        for (auto it = r.first; it != r.second; ++it) {
          if (it->second == Info::kFile || u.decls[it->second].name) continue;
          auto [b, e] = i->Named(it->second, i->Find(name));
          for (; b != e; ++b)
            if (u.decls[b->d].kind != DeclKind::Macro && u.decls[b->d].kind != DeclKind::Namespace) m.v.push_back({Canon({f, b->d | body})});
        }
        Clean(m, flags);
        if (m) {
          m.unsure |= out.unsure;
          return m;
        }
      }
      if (s == done || s == kGlobal) continue;
      done = s;
      if (local(x.span.pos)) return out;
      if (space(s)) return out;
      continue;
    }
    if (local(x.span.pos)) return out;
    if (IsImplied(x.parent == kNone ? Decl() : u.decls[x.parent])) {
      if (pos <= (x.nameSpan.len ? x.nameSpan.pos : x.span.pos)) continue;
      uint32_t ns = 0;
      const DH c = QualifierClass(h, &ns);
      if (c) {
        if (classes(c)) return out;
        if (flags & L_Members) return out;
        if (spacesOf(c, 0)) return out;
      } else if (ns && space(ns)) {
        return out;
      }
    }
  }
  if (local(0) || (flags & L_Members)) return out;
  space(kGlobal);
  return out;
}

// ---------------------------------------------------------------- members
void Binder::MembersIn(T cls, sv name, int flags, Found& out, int depth, std::unordered_set<uint64_t>& seen) {
  cls = Bare(NoRef(cls));
  const Ty& y = Y(cls);
  if (y.k == K::Enum) {
    const Info& i = I(y.d);
    auto [b, e] = i.Named(y.d.id & ~kBody, i.Find(name));
    for (; b != e; ++b) out.v.push_back({Same(y.d, b->d), cls});
    return;
  }
  if (y.k != K::Class) {
    if (y.k == K::Unknown || y.k == K::Param || y.k == K::Dep) out.unsure = true;
    return;
  }
  if (depth > 40 || Deep() || Stop() || !seen.insert(cls).second) return;
  const Part p = PartOf(cls);
  if (!p.d) {
    out.unsure = true;
    return;
  }
  const Info& i = I(p.d);
  const Unit& u = *i.u;
  const DeclId id = p.d.id & ~kBody;
  const size_t before = out.v.size();
  const bool own = u.atoms[u.decls[id].name] == name;
  if (own) out.v.push_back({p.d, cls});
  auto [b, e] = i.Named(id, i.Find(name));
  for (; b != e; ++b) {
    const Decl& d = u.decls[b->d];
    if (d.kind == DeclKind::Constructor || (own && b->d == id)) continue;
    if (d.kind == DeclKind::TypeAlias && d.flags & F_Implicit) {  // using Base::name;
      const Type& t = u.types[d.type];
      if (t.kind != TypeKind::Qualified) continue;
      const T base = TypeOfNode({p.d.f, t.a | (p.d.id & kBody)}, p.env);
      if (Y(base).k == K::Class) MembersIn(base, name, flags, out, depth + 1, seen);
      else out.unsure = true;
      continue;
    }
    if (d.kind == DeclKind::Macro) continue;
    out.v.push_back({Same(p.d, b->d), cls});
  }
  if (flags & L_Type) {  // (a type is looked for: a function of that name does not hide it)
    size_t w = before;
    for (size_t k = before; k < out.v.size(); k++)
      if (IsType(D(out.v[k].d).kind)) out.v[w++] = out.v[k];
    out.v.resize(w);
  }
  if (out.v.size() > before) return;
  if (!Defines(p.d)) out.unsure = true;  // only "class X;" is known
  std::vector<T> bases;
  Bases(cls, bases);
  for (T t : bases) {
    if (!t) out.unsure = true;
    else MembersIn(t, name, flags, out, depth + 1, seen);
  }
  // Two definitions, by #if? Then what the other one has.
  if (out.v.size() == before && !Parent(p.d) && !(p.d.id & kBody) && u.decls[id].name && !u.decls[id].type) {
    std::vector<Mem> more;
    for (auto& m : InSpace(p.d.f, kGlobal, u.atoms[u.decls[id].name], false).v)
      if (m.d.f == p.d.f && !(m.d == p.d) && IsClassKind(D(m.d).kind) && Defines(m.d) && !D(m.d).type) more.push_back(m);
    for (auto& m : more) {
      auto [x, z] = i.Named(m.d.id, i.Find(name));
      for (; x != z; ++x) out.v.push_back({{p.d.f, x->d}, cls});
    }
  }
}

Found Binder::Member(T cls, sv name, int flags) {
  Found out;
  if (!cls || name.empty()) {
    out.unsure = true;
    return out;
  }
  std::unordered_set<uint64_t> seen;
  MembersIn(cls, name, flags, out, 0, seen);
  if (out.v.size() > 1) Clean(out, flags);
  return out;
}

// ---------------------------------------------------------------- written names
// What stands in front of a name that begins at `start` and has its identifier at `at`: "::" or a macro for it.
static uint32_t PrefixSpace(sv t, uint32_t start, uint32_t at, bool stub) {
  if (at < start + 2) return 0;
  if (t.empty()) return stub && at - start == 2 ? kGlobal : 0;
  if (at > t.size()) return 0;
  t = t.substr(start, at - start);
  static const uint32_t std = Inside(kGlobal, "std");
  if (t.starts_with("::") || t.starts_with("_CSTD")) return kGlobal;
  if (t.starts_with("_STDEXT")) return Inside(kGlobal, "stdext");
  if (t.starts_with("_STD")) return std;
  if (t.starts_with("_CHRONO")) return Inside(std, "chrono");
  if (t.starts_with("_RANGES")) return Inside(std, "ranges");
  return 0;
}

Found Binder::NodeName(NH n, int flags) {
  if (!n || Deep() || Stop()) return {};
  const Type t = N(n);
  const uint32_t body = n.id & kBody;
  const sv name = Str(n, t.name);
  if (t.kind == TypeKind::Name) {
    if (files[n.f].text || files[n.f].same || t.nameSpan.pos >= t.span.pos + 5) {
      const sv before = Text(n.f).empty() ? sv() : WordBefore(n.f, t.span.pos);
      if (before == "struct" || before == "union" || before == "enum" || before == "class") flags |= L_Tag | L_Type;
    }
    if (const uint32_t s = PrefixSpace(files[n.f].text ? sv(*files[n.f].text) : sv(), t.span.pos, t.nameSpan.pos, true)) {
      Found r = In(n.f, s, name);
      Clean(r, flags);
      return r;
    }
    Found r = Lookup(n.f, body, t.nameSpan.pos, name, flags);
    // "typedef struct X X;" (its text is not always at hand)
    if (!(flags & L_Tag) && std::any_of(r.v.begin(), r.v.end(), [&](auto& m) {
          return D(m.d).kind == DeclKind::TypeAlias && m.d.f == n.f && (m.d.id & kBody) == body && D(m.d).span.has(t.nameSpan.pos) && D(m.d).nameSpan.pos != t.nameSpan.pos;
        }))
      flags |= L_Tag | L_Type, r = Lookup(n.f, body, t.nameSpan.pos, name, flags);
    if (flags & L_Tag && std::none_of(r.v.begin(), r.v.end(), [&](auto& m) { return D(m.d).kind != DeclKind::TypeAlias; })) {
      std::vector<DH> all;
      Everywhere(kGlobal, name, all);
      Found x;
      for (DH d : all)
        if ((IsClassKind(D(d).kind) || D(d).kind == DeclKind::Enum) && Defines(d)) x.v.push_back({d});
      x.remote = true;
      return x;
    }
    return r;
  }
  if (t.kind != TypeKind::Qualified) return {};
  const TypeKind left = N(Sub(n, t.a)).kind;
  if (left == TypeKind::Name || left == TypeKind::Qualified) {
    Found l = NodeName(Sub(n, t.a), L_Type | L_Space);
    if (l.space) {
      Found r = InSpace(n.f, l.space, name);
      if (!r) {
        std::vector<uint32_t> more;
        UsingSpaces(n.f, l.space, n.f, body, 0, more);
        for (uint32_t s : more) AddFound(r, InSpace(n.f, s, name, false));
      }
      if (!r) r = In(n.f, l.space, name);
      Clean(r, flags);
      return r;
    }
    if (!l) return {};
  }
  Found r = Member(TypeOfNode(Sub(n, t.a)), name, flags);
  Clean(r, flags);
  return r;
}

// ---------------------------------------------------------------- the same thing elsewhere
DH Binder::ClassDef(DH d) {
  if (!d) return d;
  const Decl& x = D(d);
  if (!(IsClassKind(x.kind) || x.kind == DeclKind::Enum) || x.body.len || !x.name || d.id & kBody || x.flags & F_Local) return d;
  if (auto it = defs_.find(d.key()); it != defs_.end()) return it->second;
  defs_[d.key()] = d;
  DH best = d;
  auto fits = [&](DH o) {
    const Decl& y = D(o);
    return (IsClassKind(y.kind) || y.kind == DeclKind::Enum) && y.body.len && (y.type != 0) == (x.type != 0) && (!x.type || SameSignature(o, d));
  };
  const DH p = Parent(d);
  if (p && IsClassKind(D(p).kind)) {  // class A { class B; };
    const Info& i = I(p);
    auto [b, e] = i.Named(p.id, x.name);
    for (; b != e; ++b)
      if (fits({d.f, b->d})) best = {d.f, b->d};
    if (best == d) {
      const uint32_t scope = i.PathOf(p.id);
      const uint32_t h = Inside(scope, Name(d));
      std::vector<DH> all;
      for (auto& [path, t] : View(d.f).files)
        if (t->Has(h)) {
          const uint32_t f = FileOf(path);
          Found r;
          FromFile(f, scope, Name(d), r);
          for (auto& m : r.v) all.push_back(m.d);
        }
      Everywhere(scope, Name(d), all);
      for (DH o : all)
        if (fits(o)) {
          best = o;
          break;
        }
    }
  } else {
    const Found& f = InSpace(d.f, SpaceOf(d), Name(d));
    std::vector<DH> v;
    for (auto& m : f.v)
      if (fits(m.d)) v.push_back(m.d);
    if (v.size() > 1) {
      std::vector<DH> on;
      for (DH o : v)
        if (!IsOff(o)) on.push_back(o);
      if (!on.empty()) v = on;
    }
    if (v.empty() && files[d.f].own && !x.type) {
      // Only announced here: in what a source that includes this header sees, or else the only one of the workspace.
      const wstring& n = files[d.f].name;
      const size_t dot = n.find_last_of(L'.');
      if (dot != n.npos && (n[dot + 1] | 32) != L'c' && Stub(d.f)) {
        const uint32_t p = store->SourceOf(ws, *set, files[d.f].path, *Stub(d.f), q.cancel);
        if (p != kNone && p != files[d.f].path)
          for (auto& m : InSpace(FileOf(p), SpaceOf(d), Name(d)).v)
            if (fits(m.d)) {
              v.push_back(m.d);
              break;
            }
      }
      if (v.empty()) {
        std::vector<DH> all;
        Everywhere(SpaceOf(d), Name(d), all);
        for (DH o : all)
          if (fits(o)) v.push_back(o);
        if (v.size() > 1) v.clear();
      }
    }
    if (!v.empty()) best = v[0];
  }
  return defs_[d.key()] = best;
}

bool Binder::Alike(T a, T b, int depth) {
  if (a == b) return true;
  const Ty &x = Y(a), &y = Y(b);
  if (depth > 12 || !a || !b) return !a == !b;
  if (x.k == K::Param && y.k == K::Param) return !((a ^ b) & 1) && D(x.d).paramIndex == D(y.d).paramIndex;
  if (x.k != y.k || (a ^ b) & 1 || !(x.d == y.d) || x.name != y.name || x.args.size() != y.args.size() || !Alike(x.a, y.a, depth + 1)) return false;
  for (size_t i = 0; i < x.args.size(); i++)
    if (!Alike(x.args[i], y.args[i], depth + 1)) return false;
  return true;
}

bool Binder::SameSignature(DH a, DH b) {
  // As written: names are compared without what qualifies them.
  std::function<int(NH, NH, int)> same = [&](NH x, NH y, int depth) -> int {
    if (!x || !y || depth > 20) return !x == !y;
    const Type &s = N(x), &t = N(y);
    if (s.kind == TypeKind::Qualified || s.kind == TypeKind::Name) {
      if (t.kind != TypeKind::Qualified && t.kind != TypeKind::Name) return 0;
      if (Str(x, s.name) != Str(y, t.name)) return 0;
    } else {
      if (s.kind != t.kind || Str(x, s.name) != Str(y, t.name)) return 0;
      if (!same(Sub(x, s.a), Sub(y, t.a), depth + 1)) return 0;
    }
    if (s.args.count != t.args.count) return 0;
    for (uint32_t i = 0; i < s.args.count; i++)
      if (!same(Sub(x, I(x).u->lists[s.args.first + i]), Sub(y, I(y).u->lists[t.args.first + i]), depth + 1)) return 0;
    return 1;
  };
  const Decl &x = D(a), &y = D(b);
  if (IsClassKind(x.kind)) return same(TypeNode(a), TypeNode(b), 0);
  std::vector<DH> p, r;
  for (DH d : {a, b})
    for (uint32_t k : I(d).Kids(d.id & ~kBody))
      if (I(d).u->decls[k].kind == DeclKind::Param) (d == a ? p : r).push_back(Same(d, k));
  if (a == b) return true;
  if (p.size() != r.size()) return false;
  if ((x.flags ^ y.flags) & F_Readonly && ClassAround(a)) return false;  // f() and f() const
  if (x.kind == DeclKind::Operator && x.flags & F_Optional && !same(TypeNode(a), TypeNode(b), 0)) return false;
  for (size_t i = 0; i < p.size(); i++) {
    if (same(TypeNode(p[i]), TypeNode(r[i]), 0)) continue;
    auto plain = [&](T t) {
      t = Bare(t);
      return Y(t).k == K::Arr ? PtrTo(Y(t).a) : t;
    };
    const T s = plain(DeclType({p[i]})), t = plain(DeclType({r[i]}));
    if (s != t && (Knows(s) || Knows(t))) {
      if (Depends(s) && Depends(t) && Alike(s, t)) continue;  // template parameters of two heads
      return false;
    }
  }
  return true;
}

void Binder::Redeclarations(DH d, std::vector<DH>& out) {
  d = Canon(d);
  out.push_back(d);
  const Decl x = D(d);
  if (d.id & kBody || x.flags & F_Local || !x.name || x.kind == DeclKind::Param || x.kind == DeclKind::TypeParam || x.kind == DeclKind::EnumMember ||
      x.kind == DeclKind::Label)
    return;
  std::vector<DH> all;
  const string name(Name(d));
  if (x.kind == DeclKind::Macro) return;
  const uint32_t s = ScopeOf(*I(d).u, d.id);
  uint32_t scope = I(d).PathOf(s == Info::kFile ? kNone : s);
  const DH cls = ClassAround(d);
  const bool member = cls && !(x.kind == DeclKind::Function && !Outside(d));
  if (member) {
    scope = I(cls).PathOf(cls.id & ~kBody);
    if (Outside(cls)) scope = I(cls).PathOf(cls.id);
    const Info& i = I(cls);  // the ones in the class
    auto [b, e] = i.Named(cls.id & ~kBody, i.Find(name));
    for (; b != e; ++b) all.push_back(Same(cls, b->d));
  }
  // in the files that are included, and in the workspace
  const uint32_t h = Inside(scope, name);
  auto from = [&](uint32_t f) {
    Found r;
    FromFile(f, scope, name, r);
    for (auto& m : r.v) all.push_back(m.d);
  };
  from(d.f);
  if (cls && cls.f != d.f) from(cls.f);
  for (auto& [path, t] : View(d.f).files)
    if (t->Has(h) && path != files[d.f].path) from(FileOf(path));
  if (files[d.f].own) Everywhere(scope, name, all);
  // what only its own file sees
  auto hidden = [&](DH o) {
    if (!member && D(o).flags & F_Static) return true;
    for (DH p = Parent(o); p; p = Parent(p))
      if (D(p).kind == DeclKind::Namespace && !D(p).name) return true;
    return false;
  };
  const bool mine = hidden(d);
  auto kind = [](DeclKind k) {
    return IsFn(k) && k != DeclKind::Constructor && k != DeclKind::Destructor ? 1 : k == DeclKind::Constructor ? 2 : k == DeclKind::Destructor ? 3
         : IsClassKind(k) ? 4 : k == DeclKind::Variable || k == DeclKind::Field ? 5 : k == DeclKind::Enum ? 6 : 7;
  };
  for (DH o : all) {
    if (std::find(out.begin(), out.end(), o) != out.end()) continue;
    const Decl& y = D(o);
    if (kind(y.kind) != kind(x.kind) || kind(x.kind) == 7) continue;
    if (o.f != d.f && (mine || hidden(o))) continue;
    if (IsClassKind(x.kind) || IsFn(x.kind)) {
      if (IsClassKind(x.kind) && (x.type != 0) != (y.type != 0)) continue;
      if (!SameSignature(d, o)) continue;
    }
    if (y.kind == DeclKind::Field && !(y.flags & F_Static) && !Outside(o) && !(D(d).flags & F_Static) && !Outside(d)) continue;
    out.push_back(o);
  }
}

void Binder::Associated(T t, std::vector<uint32_t>& spaces, int depth) {
  t = Bare(NoRef(t));
  const Ty& y = Y(t);
  if (depth > 4) return;
  auto add = [&](uint32_t s) {
    if (std::find(spaces.begin(), spaces.end(), s) == spaces.end()) spaces.push_back(s);
  };
  if (y.k == K::Ptr || y.k == K::Arr) return Associated(y.a, spaces, depth + 1);
  if (y.k != K::Class && y.k != K::Enum) return;
  add(SpaceOf(y.d));
  if (y.k == K::Enum) return;
  std::vector<T> bases;
  Bases(t, bases);
  for (T b : bases)
    if (b) Associated(b, spaces, depth + 1);
  for (T a : std::vector<T>(y.args)) Associated(a, spaces, depth + 1);
}

}  // namespace lang::cpp
