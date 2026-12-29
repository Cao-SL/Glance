// Declarations as symbols: files, types with their parts, bases, members, signatures (see binder.h).
#include "binder.h"
#include "generate.h"

namespace lang::cs {

// ---------------------------------------------------------------- files and projects
sv Binder::Keep(string s) { return strings_.emplace_back(std::move(s)); }

View* Binder::ViewOf(FileId file) {
  if (auto it = fileView_.find(file); it != fileView_.end()) return it->second;
  wstring path = ws_->PathOf(file), dir = PathParent(path);
  if (Origin* o = OriginOf(file)) return fileView_[file] = o->view;
  View*& byDir = dirView_[dir];
  if (!byDir) {
    auto p = ProjectFor(dir);
    View*& v = viewOf_[p.get()];
    if (!v) {
      v = &views_.emplace_back();
      v->project = p, v->spans = LangVersion(p.get()) >= 140;
      if (p) {
        keepProjects_.push_back(p);
        // everything it refers to, directly or not
        std::vector<std::pair<std::shared_ptr<const Project>, int>> todo{{p, 0}};
        v->tier[p.get()] = 0;
        for (size_t i = 0; i < todo.size() && todo.size() < 500; i++)
          for (auto& r : todo[i].first->projectRefs)
            if (auto q = ProjectAt(r); q && v->tier.emplace(q.get(), 1).second) todo.push_back({q, 1}), keepProjects_.push_back(q);
      }
    }
    byDir = v;
  }
  return fileView_[file] = byDir;
}

int Binder::Tier(View* v, FileId file) {
  if (file == kNone) return 1;
  View* o = ViewOf(file);
  if (v->project && v->project != o->project)
    if (int c = CompileItem(*v->project, ws_->PathOf(file)); c > 0) return 0;
  if (v == o) return v->project && CompileItem(*v->project, ws_->PathOf(file)) < 0 ? 2 : 0;
  auto it = v->tier.find(o->project.get());
  return it == v->tier.end() ? 2 : it->second;
}

Src* Binder::StubOf(FileId file) {
  auto [it, fresh] = stubs_.try_emplace(file, nullptr);
  if (!fresh) return it->second;
  steps_ += 8;
  auto u = ws_->Stub(file);
  if (!u) return nullptr;
  Src& s = srcs_.emplace_back();
  s.file = file, s.ix = std::make_shared<const UnitIndex>(u), s.u = s.ix->unit.get(), s.view = ViewOf(file);
  stubs_[file] = &s;
  if (Origin* o = OriginOf(file))
    if (Src* lib = LibSrc(o->lib, o->id); lib && Pair(&s, lib)) files_[lib] = &s;
  return &s;
}

Binder::Origin* Binder::OriginOf(FileId file) {
  if (auto it = origins_.find(file); it != origins_.end()) return it->second.lib ? &it->second : nullptr;
  Origin& o = origins_[file];
  const wstring path = ws_->PathOf(file);
  if (!IsGenerated(path)) return nullptr;
  o.lib = LibraryOfGenerated(path, o.id);
  if (!o.lib) return nullptr;
  o.view = &views_.emplace_back();
  o.view->lib = o.lib, o.view->libraryOnly = true, o.view->wantLib = false;
  return &o;
}

// The declarations of both, which stand in the same order.
bool Binder::Pair(Src* file, Src* lib) {
  const Unit &f = *file->u, &l = *lib->u;
  DeclId top = kNone;
  for (DeclId d = 0; d < f.decls.size() && top == kNone; d++)
    if (IsTypeKind(f.decls[d].kind)) top = d;
  if (top == kNone || l.decls.empty()) return false;
  std::vector<DeclId> to(f.decls.size(), kNone);
  std::function<bool(DeclId, DeclId)> pair = [&](DeclId a, DeclId b) {
    if (f.decls[a].kind != l.decls[b].kind || (f.decls[a].kind != DeclKind::Param && file->Str(f.decls[a].name) != lib->Str(l.decls[b].name))) return false;
    to[a] = b;
    for (bool inner : {true, false}) {  // (type) parameters, then members
      auto next = [&](Src* s, DeclId c) {
        for (; c != kNone; c = s->Next(c)) {
          const DeclKind k = s->u->decls[c].kind;
          if ((k == DeclKind::Param || k == DeclKind::TypeParam) ? inner : !inner && (s == file || Writable(l, c))) break;
        }
        return c;
      };
      DeclId x = next(file, file->First(a)), y = next(lib, lib->First(b));
      for (; x != kNone && y != kNone; x = next(file, file->Next(x)), y = next(lib, lib->Next(y)))
        if (!pair(x, y)) return false;
      if (x != y) return false;
    }
    return true;
  };
  if (!pair(top, 0)) return false;
  file->toTwin = std::move(to), file->twin = lib;
  return true;
}

Sym Binder::InFile(Sym x) {
  if (!x.s || !x.s->lib) return {};
  auto [it, fresh] = files_.try_emplace(x.s, nullptr);
  if (fresh) {
    const wstring path = GeneratedFile(*x.s->lib, x.s->libId);
    const FileId file = path.empty() ? kNone : ws_->FileAt(path);
    if (file != kNone) {
      Remember(path, x.s->lib, x.s->libId);
      StubOf(file);  // (puts itself there)
    }
  }
  Src* f = files_[x.s];
  if (!f) return {};
  auto at = std::find(f->toTwin.begin(), f->toTwin.end(), x.d);
  return at == f->toTwin.end() ? Sym{} : Sym{f, (DeclId)(at - f->toTwin.begin())};
}

Src* Binder::LibSrc(const std::shared_ptr<const Library>& lib, Library::Id id) {
  Src*& at = libs_[(uint64_t)(uintptr_t)lib.get() * 0x9E3779B97F4A7C15ull ^ ((uint64_t)id.pack << 32 | id.type)];
  if (at) return at->u ? at : nullptr;
  steps_ += 8;
  Src& s = srcs_.emplace_back();
  at = &s;
  s.ix = lib->Read(id);
  if (!s.ix) return nullptr;
  s.u = s.ix->unit.get();
  s.ns = lib->Name(id).ns, s.libKey = lib->KeyOf(id), s.lib = lib, s.libId = id;
  View*& v = libViews_[lib.get()];
  if (!v) v = &views_.emplace_back(), v->lib = lib, v->libraryOnly = true, v->wantLib = false;
  s.view = v;
  return at;
}

Src* Binder::Open(FileId file) {
  if (cur_ && cur_->file == file) return cur_;
  cur_ = nullptr;
  Parsed p = ws_->Bodies(file);
  Src* stub = StubOf(file);
  if (!p || !stub) return nullptr;
  Src& s = srcs_.emplace_back();
  s.file = file, s.ix = std::make_shared<const UnitIndex>(p.unit), s.u = p.unit.get(), s.text = p.text;
  s.view = stub->view, s.body = true, s.stub = stub;
  const Unit &u = *s.u, &t = *stub->u;
  // the declarations both have: the same ones in the same order, with more in between here
  s.toStub.assign(u.decls.size(), kNone);
  DeclId k = 0;
  const DeclId n = (DeclId)t.decls.size();
  for (DeclId d = 0; d < u.decls.size() && k < n; d++) {
    const Decl &a = u.decls[d], &b = t.decls[k];
    if (a.kind == b.kind && a.span.pos == b.span.pos && a.nameSpan.pos == b.nameSpan.pos && u.Str(a.name) == t.Str(b.name) &&
        (a.parent == kNone ? b.parent == kNone : s.toStub[a.parent] == b.parent))
      s.toStub[d] = k++;
  }
  s.parent.assign(u.exprs.size(), 0);
  for (ExprId e = 1; e < u.exprs.size(); e++) {
    const Expr& x = u.exprs[e];
    if (x.type && (x.kind == ExprKind::New || x.kind == ExprKind::Attribute)) s.typeOwner[x.type] = e;
    // Patterns, initializers and deconstructions refer to an expression that stands elsewhere: the parent is the one
    // it is written in.
    auto child = [&](ExprId c) {
      if (!c || c == e) return;
      const Span in = u.exprs[c].span;
      if (in.pos >= x.span.pos && in.end() <= x.span.end() && x.kind != ExprKind::OutArg) s.parent[c] = e;
    };
    child(x.a), child(x.b), child(x.c);
    for (uint32_t i = 0; i < x.args.count; i++) child(u.lists[x.args.first + i]);
  }
  for (DeclId d = 0; d < u.decls.size(); d++) {
    const Decl& x = u.decls[d];
    if (x.init) s.initOf.try_emplace(x.init, d);
    for (uint32_t i = 0; i < x.returns.count; i++) s.returnOf.try_emplace(u.lists[x.returns.first + i], d);
    if (x.flags & F_Local && x.name) s.locals.push_back({x.name, d});
  }
  std::stable_sort(s.locals.begin(), s.locals.end(), [](auto& a, auto& b) { return a.first < b.first; });
  SetFile(&s);
  return &s;
}

Sym Binder::Canon(Sym x) const {
  if (x.s && x.s->body && x.d < x.s->toStub.size() && x.s->toStub[x.d] != kNone) x = {x.s->stub, x.s->toStub[x.d]};
  if (x.s && x.s->twin && x.s->toTwin[x.d] != kNone) return {x.s->twin, x.s->toTwin[x.d]};
  return x;
}

Sym Binder::InBody(Sym x) const {
  if (!cur_ || x.s != cur_->stub || !x.s) return x;
  auto it = std::find(cur_->toStub.begin(), cur_->toStub.end(), x.d);
  return it == cur_->toStub.end() ? x : Sym{cur_, (DeclId)(it - cur_->toStub.begin())};
}

// ---------------------------------------------------------------- types as symbols
sv Binder::NsOf(Src* s, DeclId ns) {
  if (ns == kNone) return s->ns;
  if (auto it = s->spaces.find(ns); it != s->spaces.end()) return it->second;
  const Decl& d = s->u->decls[ns];
  sv outer = NsOf(s, d.parent), name = s->Str(d.name);
  sv full = outer.empty() ? name : Keep(string(outer) + "." + string(name));
  return s->spaces[ns] = full;
}

Sym Binder::EnclosingDecl(Sym x, bool self) {
  x = Canon(x);
  DeclId d = self ? x.d : x->parent;
  while (d != kNone) {
    const Decl& e = x.s->u->decls[d];
    if (IsTypeKind(e.kind) && !IsBlock(e)) return Canon({x.s, d});
    if (e.kind == DeclKind::Namespace) return {};
    d = e.parent;
  }
  return {};
}

TypeSym* Binder::EnclosingType(Sym x) {
  Sym d = EnclosingDecl(x, false);
  return d ? TypeOfDecl(d) : nullptr;
}

static Special SpecialOfName(sv ns, sv name, int arity) {
  struct Row {
    const char* name;
    int arity;
    Special s;
  };
  static const Row kSystem[] = {
      {"Object", 0, S_Object}, {"Void", 0, S_Void}, {"Boolean", 0, S_Bool}, {"Char", 0, S_Char}, {"SByte", 0, S_SByte}, {"Byte", 0, S_Byte},
      {"Int16", 0, S_Short}, {"UInt16", 0, S_UShort}, {"Int32", 0, S_Int}, {"UInt32", 0, S_UInt}, {"Int64", 0, S_Long}, {"UInt64", 0, S_ULong},
      {"IntPtr", 0, S_NInt}, {"UIntPtr", 0, S_NUInt}, {"Single", 0, S_Float}, {"Double", 0, S_Double}, {"Decimal", 0, S_Decimal},
      {"String", 0, S_String}, {"Nullable", 1, S_Nullable}, {"Array", 0, S_Array}, {"Enum", 0, S_Enum}, {"ValueType", 0, S_ValueType},
      {"Delegate", 0, S_Delegate}, {"MulticastDelegate", 0, S_Multicast}, {"Type", 0, S_Type}, {"Range", 0, S_Range}, {"Index", 0, S_Index},
      {"Attribute", 0, S_Attribute}, {"Exception", 0, S_Exception}, {"FormattableString", 0, S_FormattableString},
      {"IFormattable", 0, S_IFormattable}, {"Span", 1, S_Span}, {"ReadOnlySpan", 1, S_ReadOnlySpan}, {"Func", -1, S_Func},
      {"Action", -1, S_Action}, {"ValueTuple", -1, S_ValueTuple}};
  static const Row kTasks[] = {{"Task", 0, S_Task}, {"Task", 1, S_Task1}, {"ValueTask", 0, S_ValueTask}, {"ValueTask", 1, S_ValueTask1}};
  static const Row kGeneric[] = {{"IEnumerable", 1, S_IEnumerable1}, {"IAsyncEnumerable", 1, S_IAsyncEnumerable1}, {"IList", 1, S_IList1},
                                 {"ICollection", 1, S_ICollection1}, {"IReadOnlyList", 1, S_IReadOnlyList1},
                                 {"IReadOnlyCollection", 1, S_IReadOnlyCollection1}};
  static const Row kLinq[] = {{"IQueryable", 1, S_IQueryable1}, {"IGrouping", 2, S_IGrouping}};
  auto in = [&](std::span<const Row> rows) {
    for (auto& r : rows)
      if (name == r.name && (r.arity < 0 || r.arity == arity)) return r.s;
    return S_None;
  };
  if (ns == "System") return in(kSystem);
  if (ns == "System.Threading.Tasks") return in(kTasks);
  if (ns == "System.Collections.Generic") return in(kGeneric);
  if (ns == "System.Linq") return in(kLinq);
  if (ns == "System.Linq.Expressions" && name == "Expression" && arity == 1) return S_Expression;
  if (ns == "System.Collections" && name == "IEnumerable") return S_IEnumerable;
  return S_None;
}

TypeSym* Binder::TypeOfDecl(Sym x) {
  x = Canon(x);
  Src* s = x.s;
  if (auto it = s->syms.find(x.d); it != s->syms.end()) return it->second;
  const Decl& d = *x;
  TypeSym* outer = nullptr;
  if (Sym o = EnclosingDecl(x, false)) outer = TypeOfDecl(o);
  if (auto it = s->syms.find(x.d); it != s->syms.end()) return it->second;
  auto arity = [](Sym q) {
    int n = 0;
    for (DeclId c = q.s->First(q.d); c != kNone; c = q.s->Next(c)) n += q.s->u->decls[c].kind == DeclKind::TypeParam;
    return n;
  };
  TypeSym& t = typeSyms_.emplace_back();
  t.name = s->Str(d.name), t.arity = (uint16_t)arity(x), t.kind = d.kind, t.outer = outer, t.library = s->file == kNone;
  if (!outer) {
    DeclId p = d.parent;
    while (p != kNone && s->u->decls[p].kind != DeclKind::Namespace) p = s->u->decls[p].parent;
    t.ns = NsOf(s, p);
  } else {
    t.ns = outer->ns;
  }
  if (d.flags & F_Partial && s->file != kNone) {
    // the other parts: in the same project, in the same namespace or type
    std::vector<Sym> all;
    if (outer) {
      for (Sym part : outer->parts)
        for (DeclId c = part.s->First(part.d); c != kNone; c = part.s->Next(c)) all.push_back({part.s, c});
    } else {
      all = Names(t.name).types;
    }
    for (Sym p : all) {
      const Decl& e = *p;
      if (p == x) t.parts.push_back(p);
      if (p == x || !(e.flags & F_Partial) || e.kind != d.kind || p.s->Str(e.name) != t.name || arity(p) != t.arity) continue;
      if (!outer) {
        if (Sym o = EnclosingDecl(p, false)) continue;
        if (NsOf(p.s, e.parent) != t.ns || p.s->view != s->view) continue;
      }
      t.parts.push_back(p);
    }
  }
  if (t.parts.empty()) t.parts.push_back(x);
  for (Sym p : t.parts) p.s->syms[p.d] = &t, t.flags |= p->flags;
  if (!outer) t.special = SpecialOfName(t.ns, t.name, t.arity);
  if (outer) t.params = outer->params;
  for (DeclId c = s->First(x.d); c != kNone; c = s->Next(c)) {
    if (s->u->decls[c].kind != DeclKind::TypeParam) continue;
    Ty p;
    p.k = TK::Param, p.def = &t, p.index = (uint32_t)t.params.size(), p.name = s->Str(s->u->decls[c].name), p.owner = {s, c};
    t.params.push_back(Intern(p));
  }
  t.self = Named(&t, t.params);
  return &t;
}

TypeSym* Binder::Synthetic(sv ns, sv name, int arity, DeclKind kind) {
  TypeSym*& at = synthetic_[string(ns) + "." + string(name) + "`" + std::to_string(arity)];
  if (at) return at;
  at = &typeSyms_.emplace_back();
  at->name = Keep(string(name)), at->ns = Keep(string(ns)), at->arity = (uint16_t)arity, at->kind = kind, at->library = true;
  at->special = SpecialOfName(ns, name, arity);
  at->anyUnknown = kind != DeclKind::Struct, at->baseUnknown = false;
  at->basesState = at->closureState = TypeSym::Done;
  for (int i = 0; i < arity; i++) {
    Ty p;
    p.k = TK::Param, p.def = at, p.index = (uint32_t)i, p.name = Keep("T" + std::to_string(i));
    at->params.push_back(Intern(p));
  }
  at->self = Named(at, at->params);
  return at;
}

// ---------------------------------------------------------------- interned types
static size_t Mix(size_t h, size_t v) { return (h ^ v) * 0x9E3779B97F4A7C15ull + (h >> 29); }

TyP Binder::Intern(const Ty& t) {
  size_t h = Mix((size_t)t.k, (size_t)t.def);
  h = Mix(h, (size_t)t.elem), h = Mix(h, (size_t)t.owner.s), h = Mix(h, t.owner.d), h = Mix(h, t.index);
  if (t.k == TK::Missing) h = Mix(h, std::hash<sv>()(t.name));
  for (TyP a : t.args) h = Mix(h, (size_t)a);
  if (!t.places.empty()) h = Mix(h, t.places[0].pos);
  for (auto [it, end] = interned_.equal_range(h); it != end; ++it) {
    const Ty& o = *it->second;
    if (o.k != t.k || o.def != t.def || o.elem != t.elem || o.owner != t.owner || o.index != t.index || o.args.size() != t.args.size() ||
        o.src != t.src || o.names.size() != t.names.size() || o.places.size() != t.places.size())
      continue;
    if (t.k == TK::Missing && o.name != t.name) continue;
    if (!std::equal(o.args.begin(), o.args.end(), t.args.begin())) continue;
    if (!std::equal(o.names.begin(), o.names.end(), t.names.begin())) continue;
    if (!t.places.empty() && t.places[0].pos != o.places[0].pos) continue;
    return &o;
  }
  Ty& n = tys_.emplace_back(t);
  if (!t.args.empty()) n.args = tyLists_.emplace_back(t.args.begin(), t.args.end());
  if (!t.names.empty()) n.names = svLists_.emplace_back(t.names.begin(), t.names.end());
  if (!t.places.empty()) n.places = spanLists_.emplace_back(t.places.begin(), t.places.end());
  interned_.emplace(h, &n);
  return &n;
}

TyP Binder::Named(TypeSym* d, std::span<const TyP> args) {
  Ty t;
  t.k = TK::Named, t.def = d, t.args = args;
  return Intern(t);
}

TyP Binder::ArrayOf(TyP e) {
  Ty t;
  t.k = TK::Array, t.elem = e;
  return Intern(t);
}

TyP Binder::TupleOf(std::vector<TyP> args) {
  Ty t;
  t.k = TK::Tuple, t.args = args;
  return Intern(t);
}

TyP Binder::SpecialTy(Special s) {
  if (special_[s]) return special_[s];
  static const struct {
    Special s;
    const char *ns, *name;
    int arity;
    DeclKind kind;
  } kRows[] = {
      {S_Object, "System", "Object", 0, DeclKind::Class}, {S_Void, "System", "Void", 0, DeclKind::Struct}, {S_Bool, "System", "Boolean", 0, DeclKind::Struct},
      {S_Char, "System", "Char", 0, DeclKind::Struct}, {S_SByte, "System", "SByte", 0, DeclKind::Struct}, {S_Byte, "System", "Byte", 0, DeclKind::Struct},
      {S_Short, "System", "Int16", 0, DeclKind::Struct}, {S_UShort, "System", "UInt16", 0, DeclKind::Struct}, {S_Int, "System", "Int32", 0, DeclKind::Struct},
      {S_UInt, "System", "UInt32", 0, DeclKind::Struct}, {S_Long, "System", "Int64", 0, DeclKind::Struct}, {S_ULong, "System", "UInt64", 0, DeclKind::Struct},
      {S_NInt, "System", "IntPtr", 0, DeclKind::Struct}, {S_NUInt, "System", "UIntPtr", 0, DeclKind::Struct}, {S_Float, "System", "Single", 0, DeclKind::Struct},
      {S_Double, "System", "Double", 0, DeclKind::Struct}, {S_Decimal, "System", "Decimal", 0, DeclKind::Struct}, {S_String, "System", "String", 0, DeclKind::Class},
      {S_Nullable, "System", "Nullable", 1, DeclKind::Struct}, {S_Array, "System", "Array", 0, DeclKind::Class}, {S_Enum, "System", "Enum", 0, DeclKind::Class},
      {S_ValueType, "System", "ValueType", 0, DeclKind::Class}, {S_Delegate, "System", "Delegate", 0, DeclKind::Class},
      {S_Multicast, "System", "MulticastDelegate", 0, DeclKind::Class}, {S_Type, "System", "Type", 0, DeclKind::Class}, {S_Range, "System", "Range", 0, DeclKind::Struct},
      {S_Index, "System", "Index", 0, DeclKind::Struct}, {S_Attribute, "System", "Attribute", 0, DeclKind::Class}, {S_Exception, "System", "Exception", 0, DeclKind::Class},
      {S_FormattableString, "System", "FormattableString", 0, DeclKind::Class}, {S_IFormattable, "System", "IFormattable", 0, DeclKind::Interface},
      {S_Task, "System.Threading.Tasks", "Task", 0, DeclKind::Class}, {S_Task1, "System.Threading.Tasks", "Task", 1, DeclKind::Class},
      {S_ValueTask, "System.Threading.Tasks", "ValueTask", 0, DeclKind::Struct}, {S_ValueTask1, "System.Threading.Tasks", "ValueTask", 1, DeclKind::Struct},
      {S_Expression, "System.Linq.Expressions", "Expression", 1, DeclKind::Class}, {S_IEnumerable, "System.Collections", "IEnumerable", 0, DeclKind::Interface},
      {S_IEnumerable1, "System.Collections.Generic", "IEnumerable", 1, DeclKind::Interface},
      {S_IAsyncEnumerable1, "System.Collections.Generic", "IAsyncEnumerable", 1, DeclKind::Interface},
      {S_IList1, "System.Collections.Generic", "IList", 1, DeclKind::Interface}, {S_ICollection1, "System.Collections.Generic", "ICollection", 1, DeclKind::Interface},
      {S_IReadOnlyList1, "System.Collections.Generic", "IReadOnlyList", 1, DeclKind::Interface},
      {S_IReadOnlyCollection1, "System.Collections.Generic", "IReadOnlyCollection", 1, DeclKind::Interface}, {S_Span, "System", "Span", 1, DeclKind::Struct},
      {S_ReadOnlySpan, "System", "ReadOnlySpan", 1, DeclKind::Struct}, {S_IQueryable1, "System.Linq", "IQueryable", 1, DeclKind::Interface},
      {S_IGrouping, "System.Linq", "IGrouping", 2, DeclKind::Interface}};
  for (auto& r : kRows) {
    if (r.s != s) continue;
    TypeSym* t = nullptr;
    if (cur_) {
      auto& found = FindTypes(cur_->view, r.ns, r.name, r.arity);
      if (found.size() == 1) t = found[0];
    }
    if (!t) t = Synthetic(r.ns, r.name, r.arity, r.kind);
    return special_[s] = t->self;
  }
  return unknown_;
}

TyP Binder::SpecialOf(Special s, TyP arg) {
  TyP d = SpecialTy(s);
  return d->k == TK::Named ? Named(d->def, std::span(&arg, 1)) : unknown_;
}

Special Binder::Sp(TyP t) { return t && t->k == TK::Named ? t->def->special : S_None; }

bool Binder::Known(TyP t, int depth) {
  if (!t || t->k == TK::Unknown || t->k == TK::Missing || depth > 12) return false;
  if (t->elem && !Known(t->elem, depth + 1)) return false;
  for (TyP a : t->args)
    if (!Known(a, depth + 1)) return false;
  return true;
}

bool Binder::IsValue(TyP t) {
  if (t->k == TK::Tuple || t->k == TK::Pointer || t->k == TK::FnPtr) return true;
  if (t->k == TK::Param) return t->owner && (t->owner->flags & F_Sealed);
  if (t->k == TK::Missing) {  // structs that everybody uses, for when their assembly is not there
    for (sv n : {"DateTime", "DateTimeOffset", "TimeSpan", "DateOnly", "TimeOnly", "Guid", "CancellationToken", "KeyValuePair", "BigInteger", "Span",
                 "ReadOnlySpan", "Memory", "ReadOnlyMemory", "ImmutableArray", "ValueTask", "Half", "Int128", "UInt128", "JsonElement"})
      if (t->name == n) return true;
    return false;
  }
  return t->k == TK::Named && (t->def->kind == DeclKind::Struct || t->def->kind == DeclKind::Enum);
}

bool Binder::IsRef(TyP t) {
  if (t->k == TK::Param) {
    if (!t->owner) return false;
    if (t->owner->flags & F_Ref) return true;
    const Decl& d = *t->owner;
    for (uint32_t i = 0; i < d.bases.count; i++) {
      TyP b = TypeAt(t->owner.s, t->owner.s->u->lists[d.bases.first + i], t->owner->parent);
      if (b->k == TK::Named && b->def->kind == DeclKind::Class && Sp(b) != S_Enum && Sp(b) != S_ValueType) return true;
    }
    return false;
  }
  return t->k == TK::Array || t->k == TK::Anon || t->k == TK::Dynamic || (t->k == TK::Named && !IsValue(t));
}

TyP Binder::NullableOf(TyP t) {
  if (!IsValue(t) || t->k == TK::Pointer || Sp(t) == S_Nullable || Sp(t) == S_Void) return t;
  return SpecialOf(S_Nullable, t);
}

TyP Binder::Unwrap(TyP t) { return Sp(t) == S_Nullable && t->args.size() == 1 ? t->args[0] : t; }

bool Binder::Same(TyP a, TyP b, int depth) {
  if (a == b) return true;
  if (!a || !b || a->k != b->k || depth > 12) return false;
  if (a->args.size() != b->args.size()) return false;
  switch (a->k) {
    case TK::Named:
      // the same assembly seen from two projects, or a name without its assembly
      if (a->def != b->def && !(a->def->name == b->def->name && a->def->ns == b->def->ns && a->def->arity == b->def->arity && !a->def->outer &&
                                !b->def->outer && (a->def->library || b->def->library)))
        return false;
      break;
    case TK::Missing:
      if (a->name != b->name) return false;
      break;
    case TK::Array: case TK::Pointer: case TK::FnPtr:
      if (!Same(a->elem, b->elem, depth + 1)) return false;
      break;
    case TK::Tuple: break;
    case TK::Anon: {  // two of them with the same properties are one type
      DeclId x = a->owner.s->First(a->owner.d), y = b->owner.s->First(b->owner.d);
      for (; x != kNone && y != kNone; x = a->owner.s->Next(x), y = b->owner.s->Next(y))
        if (a->owner.s->Str(a->owner.s->u->decls[x].name) != b->owner.s->Str(b->owner.s->u->decls[y].name)) return false;
      break;
    }
    case TK::Param:
      // the same parameter as another part of a partial method writes it
      return a->owner && b->owner && a->index == b->index && !a->def && !b->def && a->owner->name && a->name == b->name;
    default: return false;
  }
  for (size_t i = 0; i < a->args.size(); i++)
    if (!Same(a->args[i], b->args[i], depth + 1)) return false;
  return true;
}

// Replaces the type parameters of the type that `in` constructs by its arguments, and `from` by `to`.
TyP Binder::Subst(TyP t, TyP in, const std::vector<TyP>* from, const std::vector<TyP>* to) {
  if (!t) return unknown_;
  if (t->k == TK::Param) {
    if (from)
      for (size_t i = 0; i < from->size() && i < to->size(); i++)
        if ((*from)[i] == t) return (*to)[i] ? (*to)[i] : unknown_;
    if (in && in->k == TK::Named && t->def)
      for (TypeSym* d = in->def; d; d = d->outer)
        if (d == t->def) return t->index < in->args.size() ? in->args[t->index] : unknown_;
    return t;
  }
  if (!t->elem && t->args.empty()) return t;
  if (++convDepth_ > 60) return convDepth_--, unknown_;
  Ty n = *t;
  std::vector<TyP> args(t->args.begin(), t->args.end());
  bool changed = false;
  for (TyP& a : args) {
    TyP b = Subst(a, in, from, to);
    changed |= a != b, a = b;
  }
  if (n.elem) {
    TyP b = Subst(n.elem, in, from, to);
    changed |= n.elem != b, n.elem = b;
  }
  convDepth_--;
  if (!changed) return t;
  n.args = args;
  // T? where T turned out to be a reference
  if (Sp(t) == S_Nullable && args.size() == 1 && (Sp(args[0]) == S_Nullable || IsRef(args[0]))) return args[0];
  return Intern(n);
}

// ---------------------------------------------------------------- bases
void Binder::LoadBases(TypeSym* t) {
  if (t->basesState != TypeSym::No) return;
  t->basesState = TypeSym::Working;
  const bool cls = t->kind == DeclKind::Class;
  for (Sym p : t->parts) {
    const Decl& d = *p;
    for (uint32_t i = 0; i < d.bases.count; i++) {
      TypeId id = p.s->u->lists[d.bases.first + i];
      if (!id) continue;
      TyP b = TypeAt(p.s, id, p.d, N_InBases);
      if (b->k == TK::Named) {
        if (std::find(t->bases.begin(), t->bases.end(), b) != t->bases.end()) continue;
        if (cls && b->def->kind == DeclKind::Class && !t->base) t->base = b, t->bases.insert(t->bases.begin(), b);
        else t->bases.push_back(b);
      } else {
        t->anyUnknown = true;
        sv n = b->name;
        bool iface = n.size() > 1 && n[0] == 'I' && isupper((unsigned char)n[1]);
        if (cls && i == 0 && !iface) t->baseUnknown = true;
      }
    }
  }
  if (cls && !t->base && !t->baseUnknown && t->special != S_Object) t->base = SpecialTy(S_Object);
  else if (t->kind == DeclKind::Struct) t->base = SpecialTy(S_ValueType);
  else if (t->kind == DeclKind::Enum) t->base = SpecialTy(S_Enum);
  else if (t->kind == DeclKind::Delegate) t->base = SpecialTy(S_Multicast);
  if (t->base && t->base->k != TK::Named) t->base = nullptr;
  if (t->base && t->base->def == t) t->base = nullptr;
  if (t->base && std::find(t->bases.begin(), t->bases.end(), t->base) == t->bases.end()) t->bases.insert(t->bases.begin(), t->base);
  t->basesState = TypeSym::Done;
}

// The bases of the bases, in terms of the type's own parameters.
void Binder::LoadClosure(TypeSym* t) {
  if (t->closureState != TypeSym::No) return;
  LoadBases(t);
  t->closureState = TypeSym::Working;
  // while the bases of one of them are still being worked out (class C : B<C.Nested>) this is only half of it
  bool half = t->basesState != TypeSym::Done;
  std::unordered_set<TyP> seen{t->self};
  std::vector<TyP> todo;
  for (TyP b = t->base; b && seen.insert(b).second && todo.size() < 100;) {  // the class chain first
    todo.push_back(b);
    LoadBases(b->def);
    half |= b->def->basesState != TypeSym::Done;
    t->baseUnknown |= b->def->baseUnknown, t->anyUnknown |= b->def->anyUnknown;
    b = b->def->base ? Subst(b->def->base, b) : nullptr;
  }
  for (TyP b : t->bases)
    if (seen.insert(b).second) todo.push_back(b);
  for (size_t i = 0; i < todo.size() && todo.size() < 1000; i++) {
    TyP b = todo[i];
    LoadBases(b->def);
    half |= b->def->basesState != TypeSym::Done;
    t->anyUnknown |= b->def->anyUnknown;
    for (TyP c : b->def->bases)
      if (TyP x = Subst(c, b); x->k == TK::Named && seen.insert(x).second) todo.push_back(x);
  }
  t->closure = std::move(todo);
  t->closureState = half ? TypeSym::No : TypeSym::Done;
}

TyP Binder::BaseClass(TyP t) {
  if (t->k != TK::Named) return nullptr;
  LoadBases(t->def);
  return t->def->base ? Subst(t->def->base, t) : nullptr;
}

void Binder::AllBases(TyP t, std::vector<TyP>& out, bool* unknown) {
  switch (t->k) {
    case TK::Named: {
      LoadClosure(t->def);
      if (unknown) *unknown |= t->def->anyUnknown;
      for (size_t i = 0; i < t->def->closure.size(); i++) out.push_back(Subst(t->def->closure[i], t));
      break;
    }
    case TK::Array: {
      for (Special s : {S_IList1, S_IReadOnlyList1, S_ICollection1, S_IReadOnlyCollection1, S_IEnumerable1}) out.push_back(SpecialOf(s, t->elem));
      TyP a = SpecialTy(S_Array);
      out.push_back(a);
      AllBases(a, out, unknown);
      break;
    }
    case TK::Param: {
      static thread_local int depth = 0;
      if (!t->owner || depth > 8) break;
      depth++;
      const Decl& d = *t->owner;
      for (uint32_t i = 0; i < d.bases.count; i++) {
        TyP b = TypeAt(t->owner.s, t->owner.s->u->lists[d.bases.first + i], t->owner->parent, InConstraints(t->owner));
        if (b == t) continue;
        if (b->k == TK::Named) out.push_back(b);
        else if (unknown && b->k != TK::Param) *unknown = true;
        AllBases(b, out, unknown);
      }
      depth--;
      if (t->owner->flags & F_Sealed) out.push_back(SpecialTy(S_ValueType));
      out.push_back(SpecialTy(S_Object));
      break;
    }
    case TK::Tuple: {
      auto& vt = FindTypes(cur_ ? cur_->view : nullptr, "System", "ValueTuple", (int)t->args.size());
      if (vt.size() == 1) AllBases(Named(vt[0], t->args), out, unknown);
      break;
    }
    case TK::Anon: out.push_back(SpecialTy(S_Object)); break;
    case TK::Unknown: case TK::Missing:
      if (unknown) *unknown = true;
      break;
    default: break;
  }
}

TyP Binder::AsBase(TyP t, const TypeSym* def, bool* unknown) {
  if (t->k == TK::Named && t->def == def) return t;
  if (t->k == TK::Named) {
    LoadClosure(t->def);
    if (unknown) *unknown |= t->def->anyUnknown;
    for (TyP b : t->def->closure)
      if (b->def == def) return Subst(b, t);
    // (a library type and its twin of another version, or without its assembly)
    if (def->library)
      for (TyP b : t->def->closure)
        if (b->def->library && b->def->name == def->name && b->def->ns == def->ns && b->def->arity == def->arity) return Subst(b, t);
    return nullptr;
  }
  std::vector<TyP> all;
  AllBases(t, all, unknown);
  for (TyP b : all)
    if (b->k == TK::Named && (b->def == def || (def->library && b->def->library && b->def->name == def->name && b->def->ns == def->ns && b->def->arity == def->arity))) return b;
  return nullptr;
}

TyP Binder::AsBase(TyP t, Special s, bool* unknown) {
  if (Sp(t) == s) return t;
  TyP d = SpecialTy(s);
  if (d->k != TK::Named) return nullptr;
  if (TyP b = AsBase(t, d->def, unknown)) return b;
  std::vector<TyP> all;
  if (t->k == TK::Named) {
    for (TyP b : t->def->closure)
      if (b->def->special == s) return Subst(b, t);
  }
  return nullptr;
}

// ---------------------------------------------------------------- members
static bool IsMember(const Decl& d) {
  switch (d.kind) {
    case DeclKind::Method: case DeclKind::Property: case DeclKind::Indexer: case DeclKind::Event: case DeclKind::Field:
    case DeclKind::EnumMember:
      // an explicit implementation has no name of its own
      return !(d.bases.count && (d.flags & F_Private));
    default: return Binder::IsTypeKind(d.kind) && d.name;
  }
}

void Binder::EachMember(TypeSym* t, const std::function<bool(Sym)>& fn) {
  for (Sym p : t->parts)
    for (DeclId c = p.s->First(p.d); c != kNone; c = p.s->Next(c))
      if (IsMember(p.s->u->decls[c]) && !fn({p.s, c})) return;
}

const std::vector<Sym>& Binder::Declared(TypeSym* t, sv name) {
  if (auto it = t->members.find(name); it != t->members.end()) return it->second;
  std::vector<Sym> v;
  size_t looked = 0;
  for (Sym p : t->parts) {
    const Unit& u = *p.s->u;
    Atom atom = kNone;
    for (DeclId c = p.s->First(p.d); c != kNone; c = p.s->Next(c), looked++) {
      const Decl& d = u.decls[c];
      if (!d.name || (atom != kNone ? d.name != atom : u.Str(d.name) != name)) continue;
      atom = d.name;
      if (IsMember(d)) v.push_back({p.s, c});
    }
  }
  steps_ += looked / 64;
  // the two parts of a partial method are one: the declaring one stands for both
  for (size_t i = 0; i < v.size(); i++) {
    const uint32_t f = v[i]->flags;
    if (!(f & F_Partial) || IsTypeKind(v[i]->kind)) continue;
    for (size_t k = i + 1; k < v.size(); k++) {
      if (!(v[k]->flags & F_Partial) || v[k]->kind != v[i]->kind) continue;
      if (v[i]->kind == DeclKind::Method && !SameSig({v[i], t->self}, {v[k], t->self})) continue;
      size_t keep = v[i]->flags & F_NoBody || !(v[k]->flags & F_NoBody) ? i : k;
      partial_[v[i]].push_back(v[k]), partial_[v[k]].push_back(v[i]);
      std::swap(v[i], v[keep]);
      v.erase(v.begin() + (ptrdiff_t)k);
      break;
    }
  }
  return t->members.emplace(Keep(string(name)), std::move(v)).first->second;
}

const Sig& Binder::SigOf(Sym x) {
  x = Canon(x);
  auto& at = x.s->sigs[x.d];
  if (at) return *at;
  auto own = std::make_unique<Sig>();
  Sig& g = *own;
  at = std::move(own);
  const Decl& d = *x;
  Src* s = x.s;
  auto params = [&](DeclId of) {
    for (DeclId c = s->First(of); c != kNone; c = s->Next(c)) {
      const Decl& p = s->u->decls[c];
      if (p.kind == DeclKind::TypeParam) {
        if (IsTypeKind(d.kind)) continue;
        Ty t;
        t.k = TK::Param, t.owner = {s, c}, t.index = (uint32_t)g.tparams.size(), t.name = s->Str(p.name);
        g.tparams.push_back(Intern(t));
      } else if (p.kind == DeclKind::Param && !(p.flags & F_Implicit)) {
        g.params.push_back({s->Str(p.name), nullptr, p.flags, {s, c}});
      }
    }
  };
  if (d.parent != kNone && IsBlock(s->u->decls[d.parent])) {
    params(d.parent);
    if (g.params.size() > 1) g.params.resize(1);
    g.receiver = g.params.size() == 1;
  } else {
    g.receiver = (d.flags & F_Extension) != 0;
  }
  params(x.d);
  // (after the parameters: their types can name the function's own type parameters)
  for (ParamInfo& p : g.params) p.ty = p.sym->type ? TypeAt(s, p.sym->type, p.sym.d) : unknown_;
  if (d.kind == DeclKind::EnumMember) {
    TypeSym* e = EnclosingType(x);
    g.ret = e ? e->self : unknown_;
  } else if (d.kind == DeclKind::Constructor) {
    TypeSym* e = EnclosingType(x);
    g.ret = e ? e->self : unknown_;
  } else {
    g.ret = d.type ? TypeAt(s, d.type, x.d) : unknown_;
  }
  return g;
}

TyP Binder::MemberType(const MemberRef& m) {
  if (m.in && m.in->k == TK::Anon && m.s->kind == DeclKind::Property) {
    const int i = AnonIndex(m.s);
    return i < (int)m.in->args.size() ? m.in->args[i] : unknown_;
  }
  return Subst(SigOf(m.s).ret, m.in);
}

TyP Binder::AnonOf(DeclId object) {
  std::vector<TyP> args;
  for (DeclId c = cur_->First(object); c != kNone; c = cur_->Next(c))
    if (cur_->u->decls[c].kind == DeclKind::Property) args.push_back(LocalType({cur_, c}));
  Ty t;
  t.k = TK::Anon, t.owner = {cur_, object}, t.args = args;
  return Intern(t);
}

int Binder::AnonIndex(Sym p) {
  int n = 0;
  for (DeclId c = p.s->First(p->parent); c != kNone && c != p.d; c = p.s->Next(c)) n += p.s->u->decls[c].kind == DeclKind::Property;
  return n;
}

// The same name is given: do both take the same parameters?
bool Binder::SameSig(const MemberRef& a, const MemberRef& b) {
  if (a.s->kind != b.s->kind) return false;
  if (a.s->kind != DeclKind::Method && a.s->kind != DeclKind::Indexer && a.s->kind != DeclKind::Operator) return true;
  const Sig &x = SigOf(a.s), &y = SigOf(b.s);
  if (x.params.size() != y.params.size() || x.tparams.size() != y.tparams.size()) return false;
  for (size_t i = 0; i < x.params.size(); i++) {
    if ((x.params[i].flags & F_Ref) != (y.params[i].flags & F_Ref)) return false;
    TyP p = Subst(x.params[i].ty, a.in), q = Subst(y.params[i].ty, b.in, &y.tparams, &x.tparams);
    if (!Same(p, q)) return false;
  }
  return true;
}

// May code inside the declaration `from` (of the current file) name `m`, a member of `container`?
bool Binder::Accessible(Sym m, TypeSym* container, DeclId from) {
  const uint32_t f = m->flags;
  if (!(f & (F_Private | F_Protected)) || !container) return true;
  if (!(f & F_Private) && (f & F_Internal) && m.s->file != kNone) return true;
  if (!cur_) return true;
  for (Sym d = from == kNone ? Sym{} : EnclosingDecl({cur_, from}, true); d; d = EnclosingDecl(d, false)) {
    TypeSym* t = TypeOfDecl(d);
    for (TypeSym* c = container; c && f & F_Private; c = nullptr)
      if (t == c) return true;
    if (f & F_Protected) {
      if (t == container) return true;
      LoadClosure(t);
      if (t->baseUnknown) return true;
      for (TyP b : t->closure)
        if (b->def == container) return true;
    }
  }
  return false;
}

bool Binder::Friend(FileId file) {
  const Project* p = ViewOf(file)->project.get();
  if (!p) return true;
  auto [it, fresh] = friends_.try_emplace(p, p->friends);
  if (fresh && !it->second) {
    std::vector<FileId> files;
    ws_->FilesMentioning("InternalsVisibleTo", CSharpFrontend(), files);
    ws_->FilesMentioning("InternalsVisibleToAttribute", CSharpFrontend(), files);
    for (FileId f : files) it->second |= ViewOf(f)->project.get() == p;
  }
  return it->second;
}

bool Binder::Usable(Sym m, TypeSym* container, DeclId from, TyP through) {
  uint32_t f = m->flags;
  if (f & F_Internal || (f & F_Private && f & F_Protected)) {
    const bool inside = m.s->file != kNone && (Tier(cur_->view, m.s->file) != 1 || Friend(m.s->file));
    if (inside && f & F_Internal) return true;
    if (!inside && !((f & F_Internal) && (f & F_Protected))) return false;
  }
  if (!(f & (F_Private | F_Protected))) return true;
  if (!Accessible(m, container, from)) return false;
  if (!(f & F_Protected) || !through || m->flags & F_Static || IsTypeKind(m->kind)) return true;
  // through another value only when that is one of the own kind
  for (Sym d = from == kNone ? Sym{} : EnclosingDecl({cur_, from}, true); d; d = EnclosingDecl(d, false)) {
    TypeSym* t = TypeOfDecl(d);
    if (t != container) {
      LoadClosure(t);
      if (std::none_of(t->closure.begin(), t->closure.end(), [&](TyP b) { return b->def == container; })) continue;
    }
    if (AsBase(through, t)) return true;
  }
  return false;
}

bool Binder::Invocable(const MemberRef& m) {
  switch (m.s->kind) {
    case DeclKind::Method: case DeclKind::Function: return true;
    case DeclKind::Property: case DeclKind::Field: case DeclKind::Event: {
      TyP t = MemberType(m);
      return t->k == TK::Unknown || t->k == TK::Missing || t->k == TK::Dynamic || t->k == TK::FnPtr || t->k == TK::Param ||
             (t->k == TK::Named && t->def->kind == DeclKind::Delegate);
    }
    default: return false;
  }
}

// The members called `name` of a value or type `t`, nearest first, without the hidden and overridden ones.
void Binder::FindMembers(TyP t, sv name, DeclId from, int flags, Found& out) {
  if (!t) return void(out.unknown = true);
  std::vector<TyP> levels;
  bool interfaces = false;
  switch (t->k) {
    case TK::Named:
      LoadClosure(t->def);
      levels.push_back(t);
      if (t->def->kind == DeclKind::Interface || t->def->parts.empty()) {
        interfaces = true;
        AllBases(t, levels, &out.unknown);
        levels.push_back(SpecialTy(S_Object));
        if (t->def->parts.empty()) out.unknown = true;
      } else {
        out.unknown |= t->def->baseUnknown;
        for (TyP b : t->def->closure)
          if (b->def->kind == DeclKind::Class) levels.push_back(Subst(b, t));
      }
      break;
    case TK::Tuple: {
      for (size_t i = 0; i < t->args.size(); i++) {
        bool named = i < t->names.size() && t->names[i] == name;
        if (!named && !(name.size() > 4 && name.starts_with("Item") && name.substr(4) == std::to_string(i + 1))) continue;
        out.placeType = t->args[i];
        if (i < t->places.size() && t->places[i].len && t->src)
          out.places.push_back({t->src, t->places[i], i < t->names.size() && !t->names[i].empty() ? t->names[i] : Keep(string(name)), t->args[i]});
        return;
      }
      auto& vt = FindTypes(cur_->view, "System", "ValueTuple", (int)t->args.size());
      if (vt.size() == 1) return FindMembers(Named(vt[0], t->args), name, from, flags, out);
      out.unknown = true;
      return;
    }
    case TK::Anon: {
      Src* s = t->owner.s;
      for (DeclId c = s->First(t->owner.d); c != kNone; c = s->Next(c))
        if (s->u->decls[c].kind == DeclKind::Property && s->Str(s->u->decls[c].name) == name) return out.all.push_back({{s, c}, t});
      levels.push_back(SpecialTy(S_Object));
      break;
    }
    case TK::Array: {
      TyP a = SpecialTy(S_Array);
      return FindMembers(a, name, from, flags, out);
    }
    case TK::Param: AllBases(t, levels, &out.unknown); interfaces = true; break;
    case TK::Unknown: case TK::Missing: case TK::Dynamic: out.unknown = true; return;
    default: return;
  }
  std::vector<MemberRef> hidden;  // not accessible from here
  int depth = 0;
  for (TyP level : levels) {
    if (level->k != TK::Named) continue;
    auto& found = Declared(level->def, name);
    bool stop = false;
    for (Sym s : found) {
      const Decl& d = *s;
      if (flags & L_Indexer ? d.kind != DeclKind::Indexer : d.kind == DeclKind::Indexer) continue;
      if (flags & L_TypesOnly && !IsTypeKind(d.kind)) continue;
      MemberRef m{s, level, depth};
      if (flags & L_Invoked && !Invocable(m)) continue;
      if (!(flags & L_NoAccess) && !Accessible(s, level->def, from)) {
        hidden.push_back(m);
        continue;
      }
      bool covered = false;
      for (MemberRef& o : out.all) {
        if (o.depth == depth && o.in == level) continue;
        if (SameSig(o, m)) {
          if (interfaces && o.in->k == TK::Named && !AsBase(o.in, level->def)) {
            // neither hides the other, unless this one comes later but is derived from it
            if (AsBase(level, o.in->def)) o = m, covered = true;
            continue;
          }
          covered = true;
          if (o.s->flags & F_Override) o.depth = depth;
        }
      }
      if (covered) continue;
      out.all.push_back(m);
      stop |= d.kind != DeclKind::Method && d.kind != DeclKind::Indexer;
    }
    if (stop && !interfaces) break;
    if (stop) {
      // an interface's own member hides what its bases have; others may come from a sibling
      if (depth == 0) break;
    }
    depth++;
  }
  // the members of object are known, also where its assembly is not; those of an enum and of a string are few
  auto oneOf = [&](std::initializer_list<const char*> names) { return std::find(names.begin(), names.end(), name) != names.end(); };
  if (out.all.empty() && t->k == TK::Named && t->def->kind == DeclKind::Enum && SpecialTy(S_Enum)->def->parts.empty() && oneOf({"HasFlag", "CompareTo", "GetTypeCode"})) out.never = true;
  if (Sp(t) == S_String && t->def->parts.empty() &&
      oneOf({"Contains", "EndsWith", "IndexOf", "IndexOfAny", "Insert", "LastIndexOf", "PadLeft", "PadRight", "Remove", "Replace", "Split", "StartsWith", "Substring", "ToCharArray", "ToLower", "ToUpper", "Trim", "TrimEnd", "TrimStart"}))
    out.never = true;
  if (!out.unknown && SpecialTy(S_Object)->def->parts.empty()) out.unknown = oneOf({"Equals", "GetHashCode", "GetType", "MemberwiseClone", "ReferenceEquals", "ToString"});
  if (out.all.empty()) out.hidden = !hidden.empty(), out.all = std::move(hidden);
  else if (interfaces) {
    // nothing that a base interface of its owner declares under the same name
    std::vector<MemberRef> keep;
    for (auto& m : out.all) {
      bool covered = false;
      for (auto& o : out.all)
        if (o.in != m.in && o.in->k == TK::Named && m.s->kind != DeclKind::Method && AsBase(o.in, m.in->def) && !(o.in->def == m.in->def)) covered = true;
      if (!covered) keep.push_back(m);
    }
    out.all = std::move(keep);
  }
}

}  // namespace lang::cs
