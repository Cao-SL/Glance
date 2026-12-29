// The answers to the questions of ../sema.h for Go. Every question makes a Binder (binder.h), which works out what it
// needs; what stays between questions is in pkgs.cpp (tables of packages) and project.cpp (where packages are).
#pragma optimize("s", on)
#include "binder.h"

namespace lang {
const Semantics* GoSemantics();
}

namespace lang::go {
namespace {

struct Asked {
  const View* v = nullptr;
  const Ref* ref = nullptr;
  Val val;
};

const Ref* RefAt(const Unit& u, uint32_t pos) {
  auto it = std::partition_point(u.refs.begin(), u.refs.end(), [&](const Ref& r) { return r.span.end() < pos; });
  if (it == u.refs.end() || it->span.pos > pos) return nullptr;
  if (it->span.end() == pos && it + 1 != u.refs.end() && (it + 1)->span.has(pos)) ++it;
  return &*it;
}

// The declaration at the field name a type embedded in a struct gives.
Sym EmbeddedAt(Binder& b, const View* v, const Ref& r) {
  if (r.kind != RefKind::Type) return {};
  for (DeclId d = 1; d < v->u->decls.size(); d++) {
    const Decl& x = v->u->decls[d];
    if (x.kind == DeclKind::Field && x.flags & F_Implicit && x.nameSpan.pos == r.span.pos) return b.Canon({v, d});
  }
  return {};
}

Val BindRef(Binder& b, const View* v, const Ref& r) {
  switch (r.kind) {
    case RefKind::Decl: return b.ValOf({v, r.id});
    case RefKind::Expr: return b.Bind(v, r.id);
    case RefKind::Type: return b.BindType(v, r.id);
    case RefKind::Import: return b.BindImport(v, r.id);
  }
  return {};
}

bool Ask(Binder& b, uint32_t pos, Asked& a) {
  if (!b.Ok()) return false;
  a.v = b.Full(b.asked_);
  if (!a.v) return false;
  a.ref = RefAt(*a.v->u, pos);
  if (!a.ref) return false;
  a.val = BindRef(b, a.v, *a.ref);
  return true;
}

// Predeclared names are explained in builtin.go.
Sym Predeclared(Binder& b, const Asked& a) {
  if (a.val.sym || !a.val.many.empty() || a.val.k == VK::None || a.val.k == VK::Package || a.ref->kind == RefKind::Import) return {};
  if (a.ref->kind == RefKind::Expr && a.v->u->exprs[a.ref->id].kind == ExprKind::Member) return {};
  return b.Universe(sv(*a.v->src->parsed.text).substr(a.ref->span.pos, a.ref->span.len));
}

// The declarations an identifier stands for.
std::vector<Sym> SymsOf(Binder& b, const Asked& a) {
  std::vector<Sym> s = a.val.many;
  if (a.val.sym) s.push_back(a.val.sym);
  else if (const Sym p = Predeclared(b, a)) s.push_back(p);
  for (Sym& x : s) x = b.ShownFor(x);
  std::erase_if(s, [](Sym x) { return !x; });
  return s;
}

// `once`: nothing comes twice. (Looking for it would take quadratic time in a list of thousands of names.)
void Put(Binder& b, Sym s, std::vector<Target>& out, bool once = false) {
  if (!s || s.v->src->id == kNone) return;
  const Decl& d = s.D();
  Target t;
  t.file = s.v->src->id, t.name = d.nameSpan, t.whole = d.span, t.kind = d.kind, t.flags = d.flags;
  t.label = b.Label(s, b.asked_), t.ident = s.Name();
  for (size_t i = once ? out.size() : 0; i < out.size(); i++)
    if (out[i].file == t.file && out[i].name.pos == t.name.pos && out[i].kind == t.kind) return;
  out.push_back(std::move(t));
}

// The package clause that speaks for a package: the one with the documentation.
Sym Clause(Binder& b, Pkg* p) {
  Sym best;
  int score = -1;
  if (!p || !p->table) return best;
  const Table* t = p->table.get();
  for (int round = 0; round < 2 && !best; round++) {
    for (uint32_t i = 0; i < t->files.size() && !b.Stop(); i++) {
      const auto& f = t->files[i];
      if (f.package != p->name || (!round && !f.fits) || (f.at.name.ends_with(L"_test.go") && !p->name.ends_with("_test"))) continue;
      Src* s = b.Load(b.ws_.FileAt(PathJoin(p->dir, f.at.name)));
      if (!s) continue;
      const Sym c{&s->stub, 0};
      const int n = (c.D().doc.empty() ? 0 : 4) + (IEq(f.at.name, L"doc.go") ? 2 : IEq(f.at.name, Widen(p->name) + L".go") ? 1 : 0);
      if (n > score) best = c, score = n;
    }
  }
  return best;
}

Target ImportTarget(const View* v, uint32_t import) {
  const Import& im = v->u->imports[import];
  Target t;
  t.file = v->src->id, t.name = im.alias ? im.aliasSpan : im.moduleSpan, t.whole = im.span, t.kind = DeclKind::Namespace;
  t.label = "import \"" + string(v->u->Str(im.module)) + "\"";
  t.ident = v->u->Str(im.alias ? im.alias : im.module);
  return t;
}

// A comment without its markers.
string Tidy(sv raw) {
  string out;
  if (raw.starts_with("/*")) {
    raw.remove_prefix(2);
    if (raw.ends_with("*/")) raw.remove_suffix(2);
    for (char c : raw)
      if (c != '\r') out += c;
  } else {
    while (!raw.empty()) {
      const size_t nl = raw.find('\n');
      sv line = raw.substr(0, nl);
      raw = nl == sv::npos ? sv() : raw.substr(nl + 1);
      while (!line.empty() && (unsigned char)line.back() <= ' ') line.remove_suffix(1);
      const size_t a = line.find_first_not_of(" \t");
      line = a == sv::npos ? sv() : line.substr(a);
      if (!line.starts_with("//")) continue;
      line.remove_prefix(2);
      if (line.starts_with("go:") || line.starts_with("line ") || line.starts_with("export ") || line.starts_with("nolint")) continue;  // directives
      if (!line.empty() && line[0] == ' ') line.remove_prefix(1);
      out += line, out += '\n';
    }
  }
  while (!out.empty() && (unsigned char)out.back() <= ' ') out.pop_back();
  const size_t a = out.find_first_not_of("\n ");
  return a == string::npos ? string() : out.substr(a);
}

string DocOf(Binder& b, Sym s) {
  if (const auto& c = s.v->src->c) return s.d == 1 ? Tidy(c->doc) : string();
  const Span d = s.D().doc;
  if (s.v->src == b.cBuiltin_) return Tidy(sv(b.cText_).substr(d.pos, d.len));
  if (d.empty() || s.v->src->id == kNone) return {};
  if (s.v->src->parsed.text) return Tidy(sv(*s.v->src->parsed.text).substr(d.pos, d.len));
  const Parsed p = b.ws_.Bodies(s.v->src->id);
  return p && p.text->size() >= d.end() ? Tidy(sv(*p.text).substr(d.pos, d.len)) : string();
}

// The type one goes to for a value: pointers, slices and channels lead to what they hold.
Sym TypeSym(Binder& b, const Ty* t) {
  for (int i = 0; i < 20 && t; i++) {
    switch (t->k) {
      case TK::Named:
      case TK::Param: return t->sym;
      case TK::Pointer:
      case TK::Slice:
      case TK::Array:
      case TK::Map:
      case TK::Chan: t = t->e; continue;
      case TK::Func: {  // the one result that is not an error
        const Ty* r = nullptr;
        for (auto* x : t->res)
          if (!(x->k == TK::Named && b.FromUniverse(x->sym))) {
            if (r) return {};
            r = x;
          }
        t = r;
        continue;
      }
      case TK::Basic: return b.Universe(b.Show(b.Default(t), nullptr));
      default: return {};
    }
  }
  return {};
}

// A generic type with its own parameters as arguments: how it looks from inside.
const Ty* Self(Binder& b, Sym type) {
  std::vector<const Ty*> args;
  for (Sym p : b.TypeParams(type)) args.push_back(b.ValOf(p).t);
  return b.Instantiate(type, std::move(args));
}

class GoSema final : public Semantics {
 public:
  void Definition(const Query& q, std::vector<Target>& out) const override {
    Binder b(*q.ws, q.file, q.cancel);
    Asked a;
    if (!Ask(b, q.pos, a)) return;
    if (a.ref->kind == RefKind::Import) {
      if (Pkg* p = b.Imported(a.v, a.ref->id)) Put(b, Clause(b, p), out);
      return;
    }
    if (a.val.k == VK::Package) return out.push_back(ImportTarget(a.v, a.val.import));
    for (Sym s : SymsOf(b, a)) Put(b, s, out);
  }

  void TypeDefinition(const Query& q, std::vector<Target>& out) const override {
    Binder b(*q.ws, q.file, q.cancel);
    Asked a;
    if (!Ask(b, q.pos, a)) return;
    if (a.val.k == VK::Package) {
      if (Pkg* p = b.Imported(a.v, a.val.import)) Put(b, Clause(b, p), out);
      return;
    }
    if (a.val.k == VK::Type && a.val.sym) return Put(b, b.ShownFor(a.val.sym), out);
    if (!a.val.t) return;
    Put(b, b.ShownFor(TypeSym(b, a.val.t)), out);
  }

  bool Hover(const Query& q, HoverInfo& out) const override {
    Binder b(*q.ws, q.file, q.cancel);
    Asked a;
    if (!Ask(b, q.pos, a)) return false;
    out.token = a.ref->span;
    if (a.val.k == VK::Package) {
      Pkg* p = b.Imported(a.v, a.val.import);
      out.text = "package " + b.ImportName(a.v, a.val.import) + " (\"" + string(a.v->u->Str(a.v->u->imports[a.val.import].module)) + "\")";
      if (const Sym c = Clause(b, p)) {
        out.text = "package " + string(c.Name()) + " (\"" + string(a.v->u->Str(a.v->u->imports[a.val.import].module)) + "\")";
        out.doc = DocOf(b, c);
      }
      return true;
    }
    const auto syms = SymsOf(b, a);
    if (syms.empty()) return false;
    for (size_t i = 0; i < syms.size() && i < 8; i++) {
      if (i) out.text += "\n";
      out.text += b.ShowSym(syms[i], b.asked_, syms.size() == 1 && a.val.k == VK::Value ? a.val.t : nullptr);
    }
    for (Sym s : syms)
      if (out.doc = DocOf(b, s); !out.doc.empty()) break;
    if (syms.size() == 1 && syms[0].D().kind == DeclKind::Namespace && out.doc.empty())
      if (const Sym c = Clause(b, b.PkgOf(b.asked_))) out.doc = DocOf(b, c);
    return true;
  }

  void References(const Query& q, const std::function<bool(const Occurrence&)>& found) const override {
    auto b = std::make_unique<Binder>(*q.ws, q.file, q.cancel);
    Asked a;
    if (!Ask(*b, q.pos, a)) return;
    const Context ctx = b->ctx_;
    if (a.val.k == VK::Package && a.ref->kind != RefKind::Import) return Imports(*b, a, a.val.import, found);
    if (a.ref->kind == RefKind::Import) return Imports(*b, a, a.ref->id, found);
    std::vector<Sym> syms = SymsOf(*b, a);
    if (syms.empty()) return;
    if (syms[0].D().kind == DeclKind::Namespace) return Clauses(*b, found);
    const bool c = syms[0].v->src->c != nullptr || syms[0].v->src == b->cBuiltin_;
    if (c)  // written in C, where no reference of Go stands
      for (Sym s : syms)
        if (s.v->src->id != kNone && !found({s.v->src->id, s.D().nameSpan, true, false})) return;
    const string name(syms[0].Name());
    struct Place {
      FileId file;
      uint32_t pos;
      bool operator==(const Place&) const = default;
    };
    std::vector<Place> at;
    bool local = true, inside = !IsExported(name) && !c, field = false;
    wstring home = syms[0].v->src->dir;
    const bool predeclared = syms[0].v->src->Package() == "builtin";
    for (Sym s : syms) {
      at.push_back({s.v->src->id, s.D().nameSpan.pos});
      local &= (s.D().flags & F_Local) != 0;
      field |= s.D().kind == DeclKind::Field && s.D().flags & F_Implicit;
    }
    std::vector<FileId> files{q.file};
    if (!local) {
      std::vector<FileId> all;
      q.ws->FilesMentioning(name, GoFrontend(), all);
      // A library is not in the lists of the workspace: at least the package itself.
      if (!predeclared && !c && !PathUnder(home, q.ws->Root()))
        if (Pkg* p = b->PkgOf(syms[0].v->src); p && p->table)
          for (auto& f : p->table->files) all.push_back(q.ws->FileAt(PathJoin(home, f.at.name)));
      if (c && syms[0].D().kind != DeclKind::Field)  // only behind "C."
        std::erase_if(all, [&](FileId f) {
          const auto u = q.ws->Stub(f);
          return !u || std::none_of(u->imports.begin(), u->imports.end(), [&](auto& im) { return u->Str(im.module) == "C"; });
        });
      std::unordered_set<FileId> had{q.file, kNone};
      for (FileId f : all)
        if (had.insert(f).second && (!inside || predeclared || IEq(PathParent(q.ws->PathOf(f)), home))) files.push_back(f);
    }
    int uses = 0;
    for (FileId f : files) {
      if (q.cancel && q.cancel->load(std::memory_order_relaxed)) return;
      if (f != q.file) {
        // Another file can be for another system; what it means is asked in the configuration it is built in.
        if (!(b->Ok() && ++uses % 16 && !b->Large() && b->Move(f, ctx))) b = std::make_unique<Binder>(*q.ws, f, q.cancel, &ctx);
        if (!b->Ok()) continue;
      }
      b->Again();
      const View* v = b->Full(b->asked_);
      if (!v) continue;
      const Unit& u = *v->u;
      const sv text = *b->asked_->parsed.text;
      std::vector<bool> written;
      for (const Ref& r : u.refs) {
        if (r.span.len != name.size() || text.substr(r.span.pos, r.span.len) != name) continue;
        if (b->Stop()) return;
        Asked x{v, &r, BindRef(*b, v, r)};
        std::vector<Sym> s = SymsOf(*b, x);
        if (field)
          if (const Sym e = EmbeddedAt(*b, v, r)) s.push_back(e);
        if (s.size() > 1 && at.size() == 1 && !field) continue;  // (it could be another one)
        bool hit = false;
        for (Sym y : s) hit |= (y.v->src->id != kNone || !c || y.v->src == b->cBuiltin_) && std::find(at.begin(), at.end(), Place{y.v->src->id, y.D().nameSpan.pos}) != at.end();
        if (!hit) continue;
        Occurrence o{b->asked_->id, r.span, r.kind == RefKind::Decl, false};
        for (auto& p : at) o.isDecl |= p.file == o.file && p.pos == r.span.pos;
        if (r.kind == RefKind::Expr) {
          if (written.empty()) {
            written.resize(u.exprs.size());
            for (auto& e : u.exprs)
              if (e.kind == ExprKind::Assign && e.op != Op::Other) {
                written[e.a] = true;
                if (u.exprs[e.a].kind == ExprKind::Tuple)
                  for (uint32_t i = 0; i < u.exprs[e.a].args.count; i++) written[u.lists[u.exprs[e.a].args.first + i]] = true;
              }
          }
          o.write = written[r.id];
        }
        if (!found(o)) return;
      }
    }
  }

  void Members(const Query& q, std::vector<Target>& out, size_t limit) const override {
    Binder b(*q.ws, q.file, q.cancel);
    const View* v = b.Ok() ? b.Full(b.asked_) : nullptr;
    if (!v) return;
    const Unit& u = *v->u;
    const sv text = *b.asked_->parsed.text;
    auto wordy = [&](size_t i) { return (unsigned char)text[i] >= 0x80 || isalnum((unsigned char)text[i]) || text[i] == '_'; };
    size_t p = std::min<size_t>(q.pos, text.size());
    while (p && wordy(p - 1)) p--;  // (in the middle of a name: what could stand there)
    size_t dot = p;
    while (dot && (unsigned char)text[dot - 1] <= ' ') dot--;
    if (dot && text[dot - 1] == '.' && !(dot > 1 && text[dot - 2] == '.')) {
      dot--;
      while (dot && (unsigned char)text[dot - 1] <= ' ') dot--;
      return AfterDot(b, v, (uint32_t)dot, out, limit);
    }
    // the names that can be used here
    std::unordered_set<string> had;
    auto put = [&](Sym s) {
      if (s && out.size() < limit && s.Name() != "_" && had.insert(string(s.Name())).second) Put(b, s, out, true);
    };
    std::vector<std::pair<uint32_t, DeclId>> locals;
    for (DeclId d = 0; d < u.decls.size(); d++)
      if (const Decl& x = u.decls[d]; x.flags & F_Local && x.name && x.kind != DeclKind::Label && x.visible.pos <= p && p <= x.visible.end() && !x.visible.empty())
        locals.push_back({x.visible.pos, d});
    std::sort(locals.rbegin(), locals.rend());
    for (auto& [at, d] : locals) put(b.ValOf({v, d}).sym);
    Package(b, b.PkgOf(b.asked_), false, put);
    for (uint32_t i = 0; i < u.imports.size() && out.size() < limit; i++) {
      if (u.imports[i].kind == ImportKind::Namespace) {
        Package(b, b.Imported(v, i), true, put);
        continue;
      }
      const string n = b.ImportName(v, i);
      if (n.empty() || !had.insert(n).second) continue;
      Target t = ImportTarget(v, i);
      t.ident = n;
      out.push_back(std::move(t));
    }
    b.Universe("int");
    if (!b.build_->goroot.empty()) Package(b, b.PkgAt(PathJoin(b.build_->goroot, L"src\\builtin"), false), false, [&](Sym s) {
      const sv n = s.Name();
      if (n != "Type" && n != "Type1" && n != "IntegerType" && n != "FloatType" && n != "ComplexType" && n != "TypeOrExpr") put(s);
    });
  }

  void Implementations(const Query& q, bool up, std::vector<Target>& out) const override {
    Binder b(*q.ws, q.file, q.cancel);
    Asked a;
    if (!Ask(b, q.pos, a) || a.val.k == VK::Package || a.val.k == VK::Builtin) return;
    Sym s = a.val.sym;
    if (!s || s.v->src->c) return;
    string method;
    Sym type;
    if (s.D().kind == DeclKind::Method) {
      method = s.Name();
      if (s.D().bases.count) {  // of a receiver
        const Val r = b.BindType(s.v, Bare(s));
        type = r.k == VK::Type ? r.sym : Sym{};
      } else {
        type = {s.v, s.D().parent};
        if (type.d == kNone || !type.D().name) return;
      }
    } else if (IsTypeKind(s.D().kind)) {
      type = s;
    } else {
      type = a.val.t ? TypeSym(b, a.val.t) : Sym{};
    }
    if (!type || type.D().kind == DeclKind::TypeParam || type.D().flags & F_Local) return;
    if (type.D().kind == DeclKind::TypeAlias && !(type.D().flags & F_Sealed)) type = TypeSym(b, b.SymType(type));
    if (!type) return;
    const Ty* self = Self(b, type);
    const bool iface = b.Under(self)->k == TK::Interface;
    auto answer = [&](Sym t, const Ty* ty) {
      if (method.empty()) return Put(b, b.ShownFor(t), out);
      Sel h;
      if (b.Lookup(ty, method, IsExported(method) ? nullptr : s.v->src, h) && h.method && !(h.sym == s)) Put(b, b.ShownFor(h.sym), out);
    };
    if (!up) {
      if (!iface) return;
      std::vector<Sel> want;
      b.MethodSet(b.Under(self), want);
      if (want.empty()) return;
      for (Sym t : Having(b, want, type)) {
        if (b.Stop()) return;
        if (t == type) continue;
        const Ty* x = Self(b, t);
        if (Fits(b, x, type, self)) answer(t, x);
      }
      return;
    }
    // Which interfaces ask for nothing but what the type has?
    std::vector<go::Member> has;
    b.AllMembers(self, type.v->src, has);
    std::unordered_set<string> names;
    for (auto& m : has)
      if (m.sym.D().kind == DeclKind::Method) names.insert(string(m.sym.Name()));
    std::vector<Sym> candidates;
    std::unordered_set<uint64_t> had;
    auto add = [&](Sym i) {
      if (i && !IsExported(i.Name()) && !b.FromUniverse(i) && !IEq(i.v->src->dir, type.v->src->dir) && !PathUnder(i.v->src->path, q.ws->Root())) return;
      if (i && i.D().kind == DeclKind::Interface && !(i == type) && had.insert((uint64_t)i.v->src->id << 32 | i.d).second) candidates.push_back(i);
    };
    for (auto& n : names) {
      if (!method.empty() && n != method) continue;
      std::vector<DeclRef> refs;
      q.ws->DeclsNamed(n, GoFrontend(), refs, 20000);
      for (auto& r : refs)
        if (Src* f = b.Load(r.file); f && r.decl < f->stub.u->decls.size()) {
          const Decl& d = f->stub.u->decls[r.decl];
          if (d.kind == DeclKind::Method && !d.bases.count && d.parent != kNone && !(f->stub.u->decls[d.parent].flags & F_Local)) add({&f->stub, d.parent});
        }
    }
    auto package = [&](Pkg* p) {
      if (!p || !p->table) return;
      for (auto& r : p->table->rows)
        if (r.kind == DeclKind::Interface && b.In(*p, p->table->files[r.file])) add(b.SymOf(*p, r));
    };
    add(b.NameAt(&type.v->src->stub, "error", 0, 0).sym);
    package(b.PkgOf(type.v->src));
    for (Src* f : {b.asked_, type.v->src})
      for (uint32_t i = 0; i < f->stub.u->imports.size() && !b.Stop(); i++) package(b.Imported(&f->stub, i));
    if (!b.build_->goroot.empty())
      for (const wchar_t* d : {L"fmt", L"io", L"io\\fs", L"sort", L"context", L"encoding", L"encoding\\json", L"flag", L"container\\heap"})
        package(b.PkgAt(PathJoin(b.build_->goroot, wstring(L"src\\") + d), false));
    // Interfaces that only put others together have no methods of their own: found by what they embed.
    for (size_t i = 0; i < candidates.size() && candidates.size() < 4000; i++) {
      if (b.Stop()) return;
      const Sym c = candidates[i];
      std::vector<Sel> want;
      const Ty* x = Self(b, c);
      b.MethodSet(b.Under(x), want);
      if (want.empty() || (!method.empty() && std::none_of(want.begin(), want.end(), [&](auto& m) { return m.sym.Name() == method; }))) continue;
      if (std::any_of(want.begin(), want.end(), [&](auto& m) { return !names.count(string(m.sym.Name())); })) continue;
      if (b.Terms(b.Under(x)).limited) continue;
      if (!Fits(b, self, c, x)) continue;
      answer(c, x);
      if (!b.FromUniverse(c)) Embedders(b, c, false, add);
    }
  }

  void DropCaches() const override { DropTables(), DropProjects(), DropCgo(); }

 private:
  static TypeId Bare(Sym method) {
    TypeId t = method.v->u->lists[method.D().bases.first];
    for (int i = 0; i < 8 && method.v->u->types[t].kind == TypeKind::Pointer; i++) t = method.v->u->types[t].a;
    return t;
  }

  // Does `t` (or a pointer to it) satisfy the interface `def`? For a generic one: with some type arguments.
  static bool Fits(Binder& b, const Ty* t, Sym def, const Ty* self) {
    const Ty* p = b.Under(t)->k == TK::Interface ? t : b.PointerTo(t);
    if (b.TypeParams(def).empty()) return b.Implements(p, self) == 1;
    return b.ImplementsSome(p, def, self);
  }

  template <class F>
  static void Package(Binder& b, Pkg* p, bool exported, F&& put) {
    if (!p || !p->table) return;
    for (auto& r : p->table->rows) {
      if (r.recv) break;
      const sv n = p->table->Str(r.name);
      if (b.Stop() || !b.In(*p, p->table->files[r.file]) || (exported && !IsExported(n)) || n == "init" || n == "_") continue;
      put(b.SymOf(*p, r));
    }
  }

  static void AfterDot(Binder& b, const View* v, uint32_t dot, std::vector<Target>& out, size_t limit) {
    const Unit& u = *v->u;
    ExprId best = 0;
    for (ExprId e = 1; e < u.exprs.size(); e++) {
      const Expr& x = u.exprs[e];
      if (x.kind == ExprKind::Member && x.a && u.exprs[x.a].span.end() <= dot && x.span.end() > dot) {
        const Span s = u.exprs[x.a].span;
        const sv between = sv(*v->src->parsed.text).substr(s.end(), dot - s.end());
        if (between.find_first_not_of(" \t\r\n)") == sv::npos && (!best || s.pos <= u.exprs[best].span.pos)) best = x.a;
      }
    }
    if (!best)
      for (ExprId e = 1; e < u.exprs.size(); e++) {
        const Expr& x = u.exprs[e];
        if (x.span.end() == dot && (x.kind == ExprKind::Name || x.kind == ExprKind::Member || x.kind == ExprKind::Call || x.kind == ExprKind::Index || x.kind == ExprKind::New || x.kind == ExprKind::Cast) &&
            !(x.kind == ExprKind::Member && x.nameSpan.empty()) && (!best || x.span.pos < u.exprs[best].span.pos))
          best = e;
      }
    Val a;
    if (best) {
      a = b.Bind(v, best);
    } else {  // in a type that is being written
      const sv text = *v->src->parsed.text;
      uint32_t s = dot;
      while (s && ((unsigned char)text[s - 1] >= 0x80 || isalnum((unsigned char)text[s - 1]) || text[s - 1] == '_')) s--;
      const sv name = text.substr(s, dot - s);
      Atom atom = 0;
      for (Atom i : u.idents)
        if (u.Str(i) == name) atom = i;
      a = b.NameAt(v, name, atom, s);
    }
    if (a.k == VK::Package && u.Str(u.imports[a.import].module) == "C")
      return b.CMembers(v, [&](Sym s) {
        const size_t n = out.size();
        Put(b, s, out);
        if (out.size() == n) {  // it is written nowhere
          Target t;
          t.kind = s.D().kind, t.ident = s.Name(), t.label = b.Label(s, b.asked_);
          out.push_back(std::move(t));
        }
        return out.size() < limit;
      });
    if (a.k == VK::Package) {
      Package(b, b.Imported(v, a.import), true, [&](Sym s) {
        if (s && out.size() < limit) Put(b, s, out, true);
      });
      return;
    }
    if (!a.t || a.k == VK::None || a.k == VK::Builtin) return;
    std::vector<go::Member> m;
    b.AllMembers(a.t, v->src, m);
    for (auto& x : m)
      if (out.size() < limit && (a.k != VK::Type || x.sym.D().kind == DeclKind::Method)) Put(b, b.ShownFor(x.sym), out, true);
  }

  // Interfaces, and with `structs` also structs, of the workspace that embed a type.
  template <class F>
  static void Embedders(Binder& b, Sym type, bool structs, F&& add) {
    std::vector<string> names{string(type.Name())};
    if (Pkg* p = b.PkgOf(type.v->src); structs && p->table)  // an embedded field can have the name of an alias
      for (auto& r : p->table->rows) {
        if (r.recv) break;
        if (!r.alias || !b.In(*p, p->table->files[r.file])) continue;
        const Sym s = b.SymOf(*p, r);
        if (const Ty* t = s ? b.SymType(s) : nullptr; t && t->k == TK::Named && t->sym == type) names.emplace_back(s.Name());
      }
    for (auto& name : names) {
      std::vector<DeclRef> refs;
      if (structs) b.ws_.DeclsNamed(name, GoFrontend(), refs, 20000);
      for (auto& r : refs)
        if (Src* f = b.Load(r.file); f && r.decl < f->stub.u->decls.size()) {
          const Decl& d = f->stub.u->decls[r.decl];
          if (d.kind == DeclKind::Field && d.flags & F_Implicit && d.parent != kNone && TypeSym(b, b.SymType({&f->stub, r.decl})) == type) add({&f->stub, d.parent});
        }
      if (b.Under(b.Instantiate(type, {}))->k != TK::Interface) continue;
      std::vector<FileId> files;
      b.ws_.FilesMentioning(name, GoFrontend(), files);
      for (size_t k = 0; k < files.size() && k < 2000 && !b.Stop(); k++) {
        Src* f = b.Load(files[k]);
        if (!f) continue;
        const Unit& u = *f->stub.u;
        for (DeclId d = 1; d < u.decls.size(); d++)
          if (u.decls[d].kind == DeclKind::Interface)
            for (uint32_t j = 0; j < u.decls[d].bases.count; j++) {
              const TypeId t = u.lists[u.decls[d].bases.first + j];
              if (u.Str(u.types[t].name) == name && b.BindType(&f->stub, t).sym == type) add({&f->stub, d});
            }
      }
    }
  }

  // Types of the workspace with a method of each of these names: those that have the rarest themselves, and those that
  // embed one of these, however deep.
  static std::vector<Sym> Having(Binder& b, const std::vector<Sel>& want, Sym iface) {
    std::vector<DeclRef> best;
    bool first = true;
    for (size_t i = 0; i < want.size() && i < 12; i++) {
      std::vector<DeclRef> refs;
      b.ws_.DeclsNamed(want[i].sym.Name(), GoFrontend(), refs, 50000);
      if (first || refs.size() < best.size()) best.swap(refs), first = false;
    }
    std::vector<Sym> out;
    std::unordered_set<uint64_t> had;
    std::vector<Sym> todo;
    auto add = [&](Sym t) {
      if (!t || !t.D().name || t.D().flags & F_Local || !had.insert((uint64_t)t.v->src->id << 32 | t.d).second) return;
      todo.push_back(t);
    };
    for (auto& r : best) {
      if (b.Stop()) return out;
      Src* f = b.Load(r.file);
      if (!f || r.decl >= f->stub.u->decls.size()) continue;
      const Sym m{&f->stub, r.decl};
      if (m.D().kind != DeclKind::Method) continue;
      if (m.D().bases.count) {
        if (f->stub.u->types[Bare(m)].kind == TypeKind::Name) add(b.BindType(m.v, Bare(m)).sym);
      } else if (m.D().parent != kNone) {
        add({m.v, m.D().parent});
      }
    }
    add(iface);
    for (size_t i = 0; i < todo.size() && i < 20000 && !b.Stop(); i++) {
      out.push_back(todo[i]);
      Embedders(b, todo[i], true, add);
    }
    return out;
  }

  // An imported package by its name in the file.
  static void Imports(Binder& b, const Asked& a, uint32_t import, const std::function<bool(const Occurrence&)>& found) {
    const Unit& u = *a.v->u;
    for (const Ref& r : u.refs) {
      if (b.Stop()) return;
      if (r.kind == RefKind::Import ? r.id != import : r.kind == RefKind::Decl) continue;
      if (r.kind != RefKind::Import) {
        if (r.kind == RefKind::Expr && u.exprs[r.id].kind != ExprKind::Name) continue;
        if (r.kind == RefKind::Type && u.types[r.id].kind != TypeKind::Name) continue;
        const Val x = BindRef(b, a.v, r);
        if (x.k != VK::Package || x.import != import) continue;
      }
      if (!found({a.v->src->id, r.span, r.kind == RefKind::Import, false})) return;
    }
  }

  // A package by its clause: the clauses of its files, and who imports it.
  static void Clauses(Binder& b, const std::function<bool(const Occurrence&)>& found) {
    Src* own = b.asked_;
    const string name(own->Package());
    const auto listed = GoFiles(own->dir, false);
    for (auto& f : *listed) {
      Src* s = b.Load(b.ws_.FileAt(PathJoin(own->dir, f.name)));
      if (s && s->Package() == name && !found({s->id, s->stub.u->decls[0].nameSpan, true, false})) return;
    }
    std::vector<FileId> files;
    b.ws_.FilesMentioning(name, GoFrontend(), files);
    for (FileId f : files) {
      if (b.Stop()) return;
      Src* s = b.Load(f);
      if (!s) continue;
      const auto build = BuildFor(s->dir, b.ws_.Root());
      for (auto& im : s->stub.u->imports)
        if (IEq(build->Resolve(s->stub.u->Str(im.module), s->dir), own->dir) && !found({s->id, im.moduleSpan, false, false})) return;
    }
  }
};

}  // namespace

bool Binder::ImplementsSome(const Ty* t, Sym def, const Ty* iface) {
  std::vector<std::pair<Sym, const Ty*>> to;
  for (Sym p : TypeParams(def)) to.push_back({p, nullptr});
  const std::vector<Sel> want = Set_(Under(iface));
  for (auto& w : want) {
    Sel h;
    if (!Lookup(t, w.sym.Name(), IsExported(w.sym.Name()) ? nullptr : w.sym.v->src, h) || !h.method) return false;
    if (!Unify(SelType(w), SelType(h), to, true)) return false;
  }
  std::vector<const Ty*> args;
  for (auto& [s, x] : to) args.push_back(x ? x : unknown_);
  return Implements(t, Instantiate(def, std::move(args))) != 0;
}

}  // namespace lang::go

namespace lang {
const Semantics* GoSemantics() {
  static const go::GoSema s;
  return &s;
}
}  // namespace lang
