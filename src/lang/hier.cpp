// See hier.h.
#include "hier.h"

#include "rust/flags.h"

namespace lang::hier {
namespace {

// Limits of one level.
constexpr size_t kMaxOccurrences = 5000, kMaxCallers = 500, kMaxCallees = 500, kMaxTypes = 1000;
constexpr int kMaxViaChecks = 300, kMaxCallSites = 1500, kMaxBaseMethods = 4;

bool IsFunction(DeclKind k) {
  return k == DeclKind::Function || k == DeclKind::Method || k == DeclKind::Constructor || k == DeclKind::Destructor || k == DeclKind::Operator ||
         k == DeclKind::Indexer;
}
bool IsType(DeclKind k) {
  return k == DeclKind::Class || k == DeclKind::Struct || k == DeclKind::Interface || k == DeclKind::Enum || k == DeclKind::TypeAlias || k == DeclKind::Delegate;
}
bool IsVariable(DeclKind k) {
  return k == DeclKind::Variable || k == DeclKind::Field || k == DeclKind::Local || k == DeclKind::Param || k == DeclKind::Property || k == DeclKind::Event;
}

const Ref* RefAt(const Unit& u, uint32_t pos) {
  auto it = std::upper_bound(u.refs.begin(), u.refs.end(), pos, [](uint32_t p, const Ref& r) { return p < r.span.pos; });
  if (it == u.refs.begin()) return nullptr;
  --it;
  return it->span.has(pos) || it->span.end() == pos ? &*it : nullptr;
}

DeclId DeclAt(const Unit& u, uint32_t namePos) {
  DeclId implicit = kNone;
  for (DeclId d = 0; d < u.decls.size(); d++)
    if (u.decls[d].name && u.decls[d].nameSpan.pos == namePos && u.decls[d].nameSpan.len) {
      if (!(u.decls[d].flags & F_Implicit)) return d;
      if (implicit == kNone) implicit = d;
    }
  return implicit;
}

// The types and functions around a declaration ("Repo", "Main.Dog"); explicit namespaces are left out.
string ContainerOf(const Unit& u, DeclId d, const char* sep) {
  string s;
  int n = 0;
  for (DeclId p = u.decls[d].parent; p != kNone && n < 3; p = u.decls[p].parent) {
    const Decl& x = u.decls[p];
    if (!x.name || (x.kind == DeclKind::Namespace && !(x.flags & F_Implicit))) continue;
    s = string(u.Str(x.name)) + (s.empty() ? "" : sep + s);
    n++;
  }
  return s;
}

// A file with bodies, and which of its names are called.
struct View {
  Parsed p;
  std::vector<bool> callee;     // by ExprId: the name is called (or a JSX element made of it)
  std::vector<bool> made;       // by TypeId: behind "new", or T(...)
  std::vector<bool> built;      // by TypeId: an object of it is made without a call being written (C++ "T x", Go "T{}")
  std::vector<DeclId> holders;  // variables whose value is a lambda
  const Unit& U() const { return *p.unit; }

  View(Parsed parsed, const Frontend* fe) : p(std::move(parsed)) {
    if (!p) return;
    const Unit& u = *p.unit;
    callee.resize(u.exprs.size()), made.resize(u.types.size()), built.resize(u.types.size());
    const bool literal = fe == GoFrontend() || fe == RustFrontend();  // (there "new" is a literal: T{...})
    for (const Expr& e : u.exprs) {
      if (e.kind == ExprKind::Call || e.kind == ExprKind::Tag) {
        ExprId c = e.a;
        for (int i = 0; i < 4 && c && u.exprs[c].kind == ExprKind::Unary; i++) c = u.exprs[c].a;  // f!(), (*f)()
        callee[c] = true;
      } else if (e.kind == ExprKind::New) {
        (literal ? built : made)[e.type] = true;
        if (!literal) callee[e.a] = true;  // (TypeScript: any expression can stand behind "new")
      } else if (e.kind == ExprKind::Cast && e.type && u.types[e.type].span.pos == e.span.pos) {
        made[e.type] = true;  // T(a)
      }
    }
    for (DeclId d = 0; d < u.decls.size(); d++) {
      const Decl& x = u.decls[d];
      if (!IsVariable(x.kind)) continue;
      if (x.name && x.init && u.exprs[x.init].kind == ExprKind::Lambda) holders.push_back(d);
      if (fe == CppFrontend() && (x.kind == DeclKind::Local || x.kind == DeclKind::Variable)) built[x.type] = true;
    }
    if (!callee.empty()) callee[0] = false;
    made[0] = built[0] = false;
  }
  bool Holder(DeclId d) const { return std::find(holders.begin(), holders.end(), d) != holders.end(); }
  bool Called(const Ref& r) const { return r.kind == RefKind::Expr ? (bool)callee[r.id] : r.kind == RefKind::Type && made[r.id]; }
  bool Makes(const Ref& r) const { return Called(r) || (r.kind == RefKind::Type && built[r.id]); }

  // Whose code is at a position (see hier.h); kNone: the file's own.
  DeclId Around(uint32_t pos) const {
    const Unit& u = U();
    DeclId best[3] = {kNone, kNone, kNone};  // function, variable, type
    auto take = [&](int tier, DeclId d) {
      if (best[tier] == kNone || u.decls[d].span.len <= u.decls[best[tier]].span.len) best[tier] = d;
    };
    for (DeclId d = 0; d < u.decls.size(); d++) {
      const Decl& x = u.decls[d];
      if (!x.span.has(pos) || !x.name || x.flags & F_Implicit) continue;
      if (IsFunction(x.kind)) take(0, d);
      else if (x.kind == DeclKind::Property && (x.parent == kNone || u.decls[x.parent].kind != DeclKind::Object)) take(0, d);
      else if (x.kind == DeclKind::Variable || x.kind == DeclKind::Field || x.kind == DeclKind::EnumMember || x.kind == DeclKind::Event || x.kind == DeclKind::Macro) take(1, d);
      else if (IsType(x.kind)) take(2, d);
    }
    for (DeclId d : holders)
      if (u.decls[d].span.has(pos)) take(0, d);
    for (DeclId d : best)
      if (d != kNone) return d;
    return kNone;
  }
};

struct Asker {
  const Workspace& ws;
  const Semantics& sema;
  const Query& q;
  Answer out;
  std::vector<std::pair<FileId, std::shared_ptr<View>>> views;  // the last few

  bool Stop() const { return q.cancel && q.cancel->load(std::memory_order_relaxed); }
  std::shared_ptr<View> Of(FileId f) {
    for (auto& [id, v] : views)
      if (id == f) return v;
    auto v = std::make_shared<View>(ws.Bodies(f), ws.FrontendOf(f));
    if (views.size() >= 4) views.erase(views.begin());
    views.push_back({f, v});
    return v;
  }
  Query At(FileId f, uint32_t pos) const {
    Query x = q;
    x.file = f, x.pos = pos;
    return x;
  }
  const char* Sep(FileId f) const {
    const Frontend* fe = ws.FrontendOf(f);
    return fe == CppFrontend() || fe == RustFrontend() ? "::" : ".";
  }

  Node NodeOf(FileId f, const Unit& u, DeclId d) const {
    Node n;
    const Decl& x = u.decls[d];
    n.in = f, n.name = x.nameSpan, n.kind = x.kind, n.flags = x.flags;
    n.ident = u.Str(x.name), n.container = ContainerOf(u, d, Sep(f));
    if (n.name.empty()) n.name.pos = x.span.pos;
    return n;
  }
  Node FileNode(FileId f) const {
    Node n;
    n.in = f, n.kind = DeclKind::Namespace, n.file = n.leaf = true;
    return n;
  }

  // ---- what a name stands for
  // The declarations the resolver gives, those of one thing (a prototype and its definition, overload signatures, the
  // parts of a type) as one: the one with a body.
  std::vector<Node> Settle(const std::vector<Target>& targets, bool oneThing) const {
    std::vector<Node> v;
    const bool ts = &sema == TypeScriptSemantics();
    for (const Target& t : targets) {
      Node n;
      n.in = t.file, n.name = t.name, n.kind = t.kind, n.flags = t.flags, n.label = t.label, n.ident = t.ident;
      if (t.file != kNone && n.name.empty()) n.name.pos = t.whole.pos;
      Node* same = nullptr;
      for (Node& o : v)
        if (oneThing || (o.in == n.in && o.name.pos == n.name.pos) || (o.label == n.label && !n.label.empty() && o.kind == n.kind && (o.flags | n.flags) & (F_NoBody | F_Partial)) || (ts && o.in == n.in && o.kind == n.kind && NameOf(o) == NameOf(n)))
          same = &o;
      if (!same) v.push_back(std::move(n));
      else if (same->flags & F_NoBody && !(n.flags & F_NoBody)) *same = std::move(n);
    }
    for (Node& n : v) {
      n.candidate = v.size() > 1;
      if (n.in == kNone) {
        n.leaf = true;
        continue;
      }
      if (auto u = ws.Stub(n.in))
        if (const DeclId d = DeclAt(*u, n.name.pos); d != kNone) n.container = ContainerOf(*u, d, Sep(n.in)), n.ident = u->Str(u->decls[d].name);
    }
    return v;
  }
  string NameOf(const Node& n) const {
    if (n.in == kNone || !n.name.len) return n.ident;
    auto u = ws.Stub(n.in);
    const DeclId d = u ? DeclAt(*u, n.name.pos) : kNone;
    return d == kNone ? n.label : string(u->Str(u->decls[d].name));
  }

  // What a macro gives has no Refs and declarations (Rust: macro_rules! and what its calls are given); the resolver may
  // still know what a name there is.
  bool InMacro(const Unit& u, uint32_t pos) const {
    if (&sema != RustSemantics()) return false;
    for (const Decl& d : u.decls)
      if (d.kind == DeclKind::Macro && d.body.len && d.body.has(pos)) return true;
    for (const Import& m : u.imports)
      if (m.kind == ImportKind::Side && m.type && m.span.has(pos)) return true;
    for (const Expr& e : u.exprs)  // (a call in a function: what is given, where that is no expression)
      if (e.kind == ExprKind::Call && e.op == rust::kMacro && e.span.has(pos) && pos > u.exprs[e.a].span.end()) return true;
    return false;
  }

  // The things named at a place. On the name of a declaration: that one, or the part of it that has a body.
  std::vector<Node> Named(FileId f, uint32_t pos) {
    auto v = Of(f);
    if (!v->p) return {};
    const Ref* r = RefAt(v->U(), pos);
    if (!r && !InMacro(v->U(), pos)) return {};
    std::vector<Target> t;
    sema.Definition(At(f, r ? r->span.pos : pos), t);
    if (!r) return Settle(t, false);
    if (r->kind != RefKind::Decl) return Settle(t, false);
    Node own = NodeOf(f, v->U(), r->id);
    for (const Target& x : t)
      if (x.file == f && x.name.pos == own.name.pos) own.label = x.label;
    if (own.flags & F_NoBody)
      for (Node& n : Settle(t, true))
        if (!(n.flags & F_NoBody)) return {n};
    if (own.label.empty() && !t.empty()) own.label = t[0].label;
    return {own};
  }

  // Whether calls can be asked for: true for functions and types; a variable when it holds a lambda, else it is a leaf.
  bool Callable(Node& n) {
    if (n.kind == DeclKind::Enum || n.kind == DeclKind::TypeAlias || n.kind == DeclKind::Interface) return false;
    if (IsFunction(n.kind) || IsType(n.kind) || n.kind == DeclKind::Macro) return true;
    if (n.kind == DeclKind::Property && n.in != kNone) {
      auto u = ws.Stub(n.in);
      const DeclId d = u ? DeclAt(*u, n.name.pos) : kNone;
      if (d != kNone && (u->decls[d].parent == kNone || u->decls[u->decls[d].parent].kind != DeclKind::Object)) return true;
    }
    return IsVariable(n.kind) && Holds(n);
  }
  bool Holds(const Node& n) {
    if (n.in == kNone || !(n.in == q.file || PathUnder(ws.PathOf(n.in), ws.Root()))) return false;
    auto v = Of(n.in);
    const DeclId d = v->p ? DeclAt(v->U(), n.name.pos) : kNone;
    return d != kNone && v->Holder(d);
  }

  // ---- calls
  void CallRoot(bool around) {
    auto v = Of(q.file);
    if (!v->p) return;
    for (Node& n : Named(q.file, q.pos))
      if (Callable(n)) out.nodes.push_back(std::move(n));
    if (out.nodes.size() == 1) out.nodes[0].candidate = false;
    if (!out.nodes.empty() || !around) return;
    const DeclId d = v->Around(q.pos);
    if (d == kNone) return;
    Node n = NodeOf(q.file, v->U(), d);
    if (Callable(n)) out.nodes.push_back(std::move(n));
  }

  static bool Applied(const string& s, uint32_t p) {
    while (p < s.size() && isspace((unsigned char)s[p])) p++;
    return p < s.size() && (s[p] == '(' || s.compare(p, 2, "!(") == 0 || s.compare(p, 2, "!{") == 0 || s.compare(p, 2, "![") == 0);
  }
  void Incoming() {
    auto home = Of(q.file);
    if (!home->p) return;
    const DeclId self = DeclAt(home->U(), q.pos);
    Decl me;
    if (self != kNone) {
      me = home->U().decls[self];
    } else {
      std::vector<Target> t;
      if (InMacro(home->U(), q.pos)) sema.Definition(q, t);
      if (t.empty() || t[0].file != q.file || q.pos < t[0].name.pos || q.pos > t[0].name.end()) return;
      me.kind = t[0].kind, me.flags = t[0].flags, me.nameSpan = t[0].name;
    }
    const bool type = IsType(me.kind), ctor = me.kind == DeclKind::Constructor || home->U().Str(me.name) == "__init__";
    struct Asked {
      FileId file;
      uint32_t pos;
      bool via, calls;  // calls: only those
    };
    std::vector<Asked> todo{{q.file, me.nameSpan.pos, false, type || me.kind == DeclKind::Constructor}};
    const Unit& hu = home->U();
    if (type && self != kNone)
      for (DeclId d = self + 1; d < hu.decls.size(); d++)
        if (hu.decls[d].parent == self && hu.decls[d].kind == DeclKind::Constructor && !(hu.decls[d].flags & F_Implicit)) todo.push_back({q.file, hu.decls[d].nameSpan.pos, false, true});
    if (ctor && me.parent != kNone && IsType(hu.decls[me.parent].kind) && (&sema == PythonSemantics() || &sema == TypeScriptSemantics())) todo.push_back({q.file, hu.decls[me.parent].nameSpan.pos, false, true});
    bool check = false;  // calls the resolver gives can mean another method of the family
    const bool method = (me.kind == DeclKind::Method || me.kind == DeclKind::Property || me.kind == DeclKind::Indexer) && !ctor && !(me.flags & F_Static);
    if (method) {  // what it overrides or implements, in this workspace
      std::vector<Target> up;
      sema.Implementations(At(q.file, me.nameSpan.pos), true, up);
      int n = 0;
      check = !up.empty() || me.flags & (F_Virtual | F_Override | F_Abstract) || &sema == JavaSemantics();
      for (const Target& t : up)
        if (t.file != kNone && t.name.len && !(t.file == q.file && t.name.pos == me.nameSpan.pos) && PathUnder(ws.PathOf(t.file), ws.Root()) && n++ < kMaxBaseMethods)
          todo.push_back({t.file, t.name.pos, true, false});
    }
    // where it is declared: what a call must lead to
    std::unordered_set<uint64_t> places{Key(q.file, me.nameSpan.pos)};
    if (method) {
      std::vector<Target> own;
      sema.Definition(At(q.file, me.nameSpan.pos), own);
      for (const Target& t : own) places.insert(Key(t.file, t.name.pos)), check |= (t.flags & (F_Virtual | F_Override | F_Abstract)) != 0;
    }

    std::unordered_map<uint64_t, size_t> at;  // caller -> node
    std::unordered_set<uint64_t> seen;
    int checks = 0;
    size_t count = 0;
    for (const Asked& a : todo) {
      std::vector<Occurrence> batch;  // of one file
      auto flush = [&] {
        if (batch.empty()) return;
        const FileId f = batch[0].file;
        auto v = Of(f);
        if (v->p)
          for (const Occurrence& o : batch) {
            const Ref* r = RefAt(v->U(), o.span.pos);
            if (!r ? !InMacro(v->U(), o.span.pos) : r->kind == RefKind::Import || r->kind == RefKind::Decl) continue;
            const bool call = !r ? Applied(*v->p.text, o.span.end()) : type || ctor ? v->Makes(*r) : me.kind == DeclKind::Property || v->Called(*r);  // (a property: read or written)
            if (a.calls && !call) continue;
            const DeclId d = v->Around(o.span.pos);
            const uint64_t key = Key(f, d == kNone ? kNone : d);
            auto it = at.find(key);
            if (it == at.end()) {
              if (out.nodes.size() >= kMaxCallers) {
                out.more = true;
                continue;
              }
              it = at.emplace(key, out.nodes.size()).first;
              out.nodes.push_back(d == kNone ? FileNode(f) : NodeOf(f, v->U(), d));
              Node& n = out.nodes.back();
              if (d != kNone && !IsFunction(n.kind) && n.kind != DeclKind::Property && !v->Holder(d)) n.leaf = n.file = true;  // (nothing calls a field)
              n.via = true;
            }
            Node& n = out.nodes[it->second];
            n.sites.push_back(o);
            n.calls += call || n.kind == DeclKind::Macro;  // (what a macro's text does with it is not known)
            if (!n.via) continue;
            // called as itself, or as what it stands for? (one direct call decides it for the caller)
            bool via = a.via;
            if (check && !a.via && checks < kMaxViaChecks && !Stop()) {
              checks++;
              std::vector<Target> t;
              sema.Definition(At(f, o.span.pos), t);
              via = !t.empty() && std::none_of(t.begin(), t.end(), [&](const Target& x) { return places.count(Key(x.file, x.name.pos)) > 0; });
            }
            n.via = via;
          }
        batch.clear();
      };
      sema.References(At(a.file, a.pos), [&](const Occurrence& o) {
        if (!batch.empty() && batch[0].file != o.file) flush();
        if (o.isDecl || !seen.insert(Key(o.file, o.span.pos)).second) return !Stop();
        if (++count > kMaxOccurrences) return out.more = true, false;
        batch.push_back(o);
        return !Stop();
      });
      flush();
      if (Stop()) return;
    }
    if ((type || ctor) && (&sema == CSharpSemantics() || &sema == TypeScriptSemantics())) Chained(type ? self : me.parent, type ? kNone : self);
    for (Node& n : out.nodes) std::sort(n.sites.begin(), n.sites.end(), [](auto& x, auto& y) { return x.span.pos < y.span.pos; });
  }
  // Constructors that call this one as base(...) / super(...) / this(...): no name is written there, so that the
  // resolver's references do not have them (Java's do). ctor kNone: any of the type.
  void Chained(DeclId type, DeclId ctor) {
    auto home = Of(q.file);
    if (type == kNone || !IsType(home->U().decls[type].kind)) return;
    const Unit& hu = home->U();
    auto fits = [&](DeclId c, size_t args) {
      size_t least = 0, most = 0;
      for (DeclId d = c + 1; d < hu.decls.size() && hu.decls[c].span.has(hu.decls[d].span.pos); d++)
        if (const Decl& p = hu.decls[d]; p.kind == DeclKind::Param && p.parent == c) {
          if (p.flags & F_Rest) most += 1000;
          else most++, least += !p.init && !(p.flags & F_Optional);
        }
      return args >= least && args <= most;
    };
    auto calls = [&](FileId f, DeclId of, ExprKind by) {
      auto v = Of(f);
      if (!v->p || of == kNone) return;
      const Unit& u = v->U();
      for (const Expr& e : u.exprs) {
        if (e.kind != ExprKind::Call || u.exprs[e.a].kind != by || !u.decls[of].span.has(e.span.pos)) continue;
        const DeclId d = v->Around(e.span.pos);
        if (d == kNone || u.decls[d].kind != DeclKind::Constructor || u.decls[d].parent != of) continue;
        int fit = 0;
        if (ctor != kNone) {
          if (!fits(ctor, e.args.count)) continue;
          for (DeclId c = type + 1; c < hu.decls.size(); c++) fit += hu.decls[c].parent == type && hu.decls[c].kind == DeclKind::Constructor && !(hu.decls[c].flags & F_NoBody) && fits(c, e.args.count);
        }
        const Span name = u.exprs[e.a].span;
        Node* n = nullptr;
        for (Node& o : out.nodes)
          if (o.in == f && o.name.pos == u.decls[d].nameSpan.pos) n = &o;
        if (!n) {
          if (out.nodes.size() >= kMaxCallers) return void(out.more = true);
          out.nodes.push_back(NodeOf(f, u, d));
          n = &out.nodes.back();
          n->candidate = fit > 1;  // (told apart by the number of arguments only)
        }
        n->sites.push_back({f, name}), n->calls++;
      }
    };
    if (ctor != kNone) calls(q.file, type, ExprKind::This);
    const Query at = At(q.file, hu.decls[type].nameSpan.pos);
    Asker types{ws, sema, at};
    types.Derived();
    for (const Node& n : types.out.nodes)
      if (n.in != kNone && n.name.len && !Stop())
        if (auto v = Of(n.in); v->p) calls(n.in, DeclAt(v->U(), n.name.pos), ExprKind::Base);
  }
  static uint64_t Key(FileId f, uint32_t pos) { return (uint64_t)f << 32 | pos; }

  void Outgoing() {
    FileId file = q.file;
    uint32_t pos = q.pos;
    auto v = Of(file);
    if (!v->p) return;
    DeclId self = DeclAt(v->U(), pos);
    if (self == kNone) return void(out.noBody = InMacro(v->U(), pos));  // (what a macro makes is not looked into)
    if (v->U().decls[self].flags & F_NoBody) {
      auto n = Named(file, pos);
      if (n.empty() || n[0].flags & F_NoBody || n[0].in == kNone) return void(out.noBody = true);
      file = n[0].in, pos = n[0].name.pos;
      v = Of(file);
      self = v->p ? DeclAt(v->U(), pos) : kNone;
      if (self == kNone) return;
    }
    const Unit& u = v->U();
    // a type stands for its constructors, and for what is run for each object
    std::vector<DeclId> whose{self};
    if (IsType(u.decls[self].kind))
      for (DeclId d = self + 1; d < u.decls.size(); d++)
        if (const Decl& x = u.decls[d]; x.parent == self && (x.kind == DeclKind::Constructor || u.Str(x.name) == "__init__" || (x.kind == DeclKind::Field && !(x.flags & F_Static)))) whose.push_back(d);
    std::unordered_map<uint64_t, size_t> at;  // callee -> node
    int sites = 0;
    const Span span = u.decls[self].span;
    std::unordered_set<Atom> inner;  // functions made in here: also where they are only named (passed on)
    for (DeclId d = self + 1; d < u.decls.size(); d++)
      if (const Decl& x = u.decls[d]; x.name && span.has(x.span.pos) && (x.kind == DeclKind::Function || v->Holder(d))) inner.insert(x.name);
    auto first = std::lower_bound(u.refs.begin(), u.refs.end(), span.pos, [](const Ref& r, uint32_t p) { return r.span.pos < p; });
    for (auto it = first; it != u.refs.end() && it->span.pos < span.end(); ++it) {
      const Ref& r = *it;
      const bool call = v->Called(r);
      if (!call && !(r.kind == RefKind::Expr && !inner.empty() && inner.count(u.exprs[r.id].name))) continue;
      if (std::find(whose.begin(), whose.end(), v->Around(r.span.pos)) == whose.end()) continue;
      if (Stop()) return;
      if (++sites > kMaxCallSites) {
        out.more = true;
        break;
      }
      std::vector<Target> t;
      sema.Definition(At(file, r.span.pos), t);
      std::vector<Node> to = Settle(t, false);
      std::erase_if(to, [](const Node& n) {
        return n.kind == DeclKind::TypeAlias || n.kind == DeclKind::Enum || n.kind == DeclKind::EnumMember || n.kind == DeclKind::Namespace || n.kind == DeclKind::Interface || n.kind == DeclKind::TypeParam || n.kind == DeclKind::Label;
      });
      if (to.empty()) {
        if (!call || !t.empty()) continue;
        out.unresolved++;
        const string name(std::string_view(*v->p.text).substr(r.span.pos, r.span.len));
        if (out.unresolvedNames.size() < 200 && (", " + out.unresolvedNames + ", ").find(", " + name + ", ") == string::npos) out.unresolvedNames += (out.unresolvedNames.empty() ? "" : ", ") + name;
        continue;
      }
      for (Node& n : to) {
        const uint64_t key = n.in == kNone ? std::hash<string>()(n.label) | 1ull << 63 : Key(n.in, n.name.pos);
        auto k = at.find(key);
        if (k == at.end()) {
          if (!call && !IsFunction(n.kind) && !Holds(n)) continue;
          if (out.nodes.size() >= kMaxCallees) {
            out.more = true;
            break;
          }
          k = at.emplace(key, out.nodes.size()).first;
          n.candidate = to.size() > 1;
          n.leaf = n.in == kNone || n.kind == DeclKind::Macro || (IsVariable(n.kind) && n.kind != DeclKind::Property && !Holds(n));
          out.nodes.push_back(std::move(n));
        } else if (to.size() == 1) {
          out.nodes[k->second].candidate = false;
        }
        out.nodes[k->second].sites.push_back({file, r.span});
        out.nodes[k->second].calls += call;
      }
    }
  }

  // ---- types
  static bool Hierarchic(DeclKind k) { return k == DeclKind::Class || k == DeclKind::Struct || k == DeclKind::Interface || k == DeclKind::Enum; }

  // The type a declaration is in, as a node; false when there is none.
  bool TypeAround(FileId f, uint32_t namePos, Node& n) {
    auto v = Of(f);
    if (!v->p) return false;
    const Unit& u = v->U();
    DeclId d = DeclAt(u, namePos);
    if (d == kNone) return false;
    if (IsFunction(u.decls[d].kind) && u.decls[d].bases.count) {  // "int Dog::Speak()", "func (d *Dog) Speak()"
      std::vector<std::pair<Span, string>> names;
      BaseNames(u, u.decls[d], names);
      for (auto& [span, name] : names) {
        std::vector<Target> t;
        sema.Definition(At(f, span.pos), t);
        for (Node& y : Settle(t, false))
          if (Hierarchic(y.kind)) return n = y, true;
      }
    }
    for (d = u.decls[d].parent; d != kNone; d = u.decls[d].parent) {
      const Decl& x = u.decls[d];
      if (x.name && Hierarchic(x.kind)) return n = NodeOf(f, u, d), true;
      if (const uint32_t pos = x.nameSpan.len ? x.nameSpan.pos : u.types[x.type].nameSpan.pos; x.kind == DeclKind::Namespace && x.flags & F_Implicit && (x.nameSpan.len || x.type)) {  // "Dog::" of a member written outside, "impl Dog"
        for (Node& t : Named(f, pos))
          if (Hierarchic(t.kind)) return n = t, true;
        std::vector<Target> t;
        sema.Definition(At(f, pos), t);
        for (Node& y : Settle(t, false))
          if (Hierarchic(y.kind)) return n = y, true;
      }
    }
    return false;
  }

  void TypeRoot(bool around) {
    auto v = Of(q.file);
    if (!v->p) return;
    auto add = [&](const std::vector<Node>& list) {
      for (const Node& n : list)
        if (Hierarchic(n.kind) && n.in != kNone) out.nodes.push_back(n);
      return !out.nodes.empty();
    };
    std::vector<Node> named = Named(q.file, q.pos);
    if (add(named)) return;
    Node n;
    for (const Node& x : named)
      if (x.kind == DeclKind::Constructor && x.in != kNone && TypeAround(x.in, x.name.pos, n)) return out.nodes.push_back(n);
    if (!named.empty()) {
      std::vector<Target> t;
      if (!IsFunction(named[0].kind)) sema.TypeDefinition(q, t);
      if (add(Settle(t, false))) return;
      for (const Node& x : named)
        if (IsFunction(x.kind) && x.in != kNone && TypeAround(x.in, x.name.pos, n)) return out.nodes.push_back(n);
    }
    if (!around) return;
    const Unit& u = v->U();
    DeclId best = kNone;
    for (DeclId d = 0; d < u.decls.size(); d++)
      if (Hierarchic(u.decls[d].kind) && u.decls[d].name && u.decls[d].span.has(q.pos)) best = d;  // (children come later)
    if (best != kNone) return out.nodes.push_back(NodeOf(q.file, u, best));
    if (const DeclId d = v->Around(q.pos); d != kNone && TypeAround(q.file, u.decls[d].nameSpan.pos, n)) out.nodes.push_back(n);
  }

  // Go and Rust do not write what a type implements at the type: the resolver knows.
  bool Written() const { return &sema != GoSemantics() && &sema != RustSemantics(); }

  // The type names in the list of bases of a declaration, with the units they are in: where each is written.
  static void BaseNames(const Unit& u, const Decl& d, std::vector<std::pair<Span, string>>& v) {
    for (uint32_t i = 0; i < d.bases.count; i++) {
      TypeId t = u.lists[d.bases.first + i];
      for (int k = 0; k < 4 && t && u.types[t].kind != TypeKind::Name && u.types[t].kind != TypeKind::Qualified; k++) t = u.types[t].a;
      if (t && u.types[t].nameSpan.len) v.push_back({u.types[t].nameSpan, string(u.Str(u.types[t].name))});
    }
  }

  void Add(Node n) {
    for (const Node& o : out.nodes)
      if (o.in == n.in && o.name.pos == n.name.pos && (n.in != kNone || o.ident == n.ident)) return;
    if (out.nodes.size() >= kMaxTypes) return void(out.more = true);
    out.nodes.push_back(std::move(n));
  }

  void Bases() {
    if (!Written()) {
      std::vector<Target> t;
      sema.Implementations(q, true, t);
      for (Node& n : Settle(t, false)) n.candidate = false, Add(std::move(n));
      return;
    }
    // every part of the type
    std::vector<Target> parts;
    sema.Definition(q, parts);
    std::vector<std::pair<FileId, uint32_t>> places{{q.file, q.pos}};
    for (const Target& t : parts)
      if (t.file != kNone && Hierarchic(t.kind) && std::find(places.begin(), places.end(), std::pair{t.file, t.name.pos}) == places.end()) places.push_back({t.file, t.name.pos});
    for (auto& [f, pos] : places) {
      auto v = Of(f);
      const DeclId d = v->p ? DeclAt(v->U(), pos) : kNone;
      if (d == kNone) continue;
      std::vector<std::pair<Span, string>> names;
      BaseNames(v->U(), v->U().decls[d], names);
      for (auto& [span, name] : names) {
        if (Stop()) return;
        std::vector<Target> t;
        sema.Definition(At(f, span.pos), t);
        std::vector<Node> to = Settle(t, false);
        for (Node& n : to) {
          if (n.kind == DeclKind::Constructor) {  // (a base with arguments: its constructor)
            Node c;
            if (TypeAround(n.in, n.name.pos, c)) n = c;
          }
          if (n.kind == DeclKind::TypeAlias && n.in != kNone) {  // "using Base = Other;": what it stands for
            std::vector<Target> y;
            sema.TypeDefinition(At(f, span.pos), y);
            for (Node& z : Settle(y, false))
              if (Hierarchic(z.kind)) n = z;
          }
          n.leaf = n.in == kNone || !Hierarchic(n.kind);
          Add(std::move(n));
        }
        if (to.empty()) {
          Node n;
          n.ident = n.label = name, n.kind = DeclKind::Class, n.leaf = true;
          Add(std::move(n));
        }
      }
    }
  }

  // The resolver gives every type that derives from this one, however far: kept are those that name it as a base.
  void Derived() {
    std::vector<Target> all;
    sema.Implementations(q, false, all);
    if (Stop()) return;
    if (!Written()) {
      for (const Target& t : all) {
        Node n;
        n.in = t.file, n.name = t.name, n.kind = t.kind, n.flags = t.flags, n.label = t.label, n.ident = t.ident;
        if (auto u = t.file != kNone ? ws.Stub(t.file) : nullptr) {
          const DeclId d = DeclAt(*u, t.name.pos);
          if (d != kNone) n.ident = u->Str(u->decls[d].name), n.kind = u->decls[d].kind;
          if (!Hierarchic(n.kind) || d == kNone) {  // "impl Trait for Dog": the type
            for (Node& x : Named(t.file, t.name.pos))
              if (Hierarchic(x.kind) && x.in != kNone) n = x;
          }
        }
        n.leaf = n.in == kNone || !Hierarchic(n.kind);
        if (n.in == q.file && n.name.pos == q.pos) continue;  // (its own "impl")
        Add(std::move(n));
      }
      return;
    }
    std::unordered_set<uint64_t> own{Key(q.file, q.pos)};
    std::vector<Target> parts;
    sema.Definition(q, parts);
    for (const Target& t : parts) own.insert(Key(t.file, t.name.pos));
    string me;
    if (auto v = Of(q.file); v->p)
      if (const DeclId d = DeclAt(v->U(), q.pos); d != kNone) me = v->U().Str(v->U().decls[d].name);
    // a name that only one type of the workspace has needs no asking
    std::vector<DeclRef> named;
    ws.DeclsNamed(me, ws.FrontendOf(q.file), named, 200);
    int types = 0;
    for (const DeclRef& r : named)
      if (auto u = ws.Stub(r.file); u && r.decl < u->decls.size() && IsType(u->decls[r.decl].kind) && !(u->decls[r.decl].flags & F_NoBody) && !own.count(Key(r.file, u->decls[r.decl].nameSpan.pos))) types++;
    for (const Target& t : all) {
      if (Stop()) return;
      if (t.file == kNone) continue;
      Node n;
      n.in = t.file, n.name = t.name, n.kind = t.kind, n.flags = t.flags, n.label = t.label, n.ident = t.ident;
      auto u = ws.Stub(t.file);
      DeclId d = u && t.name.len ? DeclAt(*u, t.name.pos) : kNone;
      if (d == kNone) {  // anonymous (Java: new Shape() { ... }, a lambda), or local
        auto v = Of(t.file);
        if (!v->p) continue;
        if (!t.name.len) {
          n.name = {t.whole.pos, 0}, n.leaf = true;
          bool direct = true;
          for (const Expr& e : v->U().exprs)
            if (e.kind == ExprKind::New && e.decl != kNone && v->U().decls[e.decl].span.pos == t.whole.pos && e.type) direct = Leads(t.file, v->U().types[e.type].nameSpan.pos, own);
          if (direct) Add(std::move(n));
          continue;
        }
        u = v->p.unit;
        d = DeclAt(*u, t.name.pos);
        if (d == kNone) continue;
      }
      n.ident = u->Str(u->decls[d].name), n.container = ContainerOf(*u, d, Sep(t.file));
      std::vector<std::pair<Span, string>> names;
      BaseNames(*u, u->decls[d], names);
      bool direct = false;
      for (auto& [span, name] : names)
        if (name == me && !types) direct = true;
      if (!direct)
        for (auto& [span, name] : names) {
          if (name != me && !Renamed(*u, me)) continue;
          if (Leads(t.file, span.pos, own)) {
            direct = true;
            break;
          }
        }
      n.leaf = !Hierarchic(n.kind);
      if (direct) Add(std::move(n));
    }
  }
  // Whether a file can call the type by another name.
  static bool Renamed(const Unit& u, const string& name) {
    for (const Import& i : u.imports)
      if (i.alias && i.alias != i.name && (i.name == 0 || u.Str(i.name) == name)) return true;
    return std::any_of(u.decls.begin(), u.decls.end(), [](const Decl& d) { return d.kind == DeclKind::TypeAlias; });
  }
  bool Leads(FileId f, uint32_t pos, const std::unordered_set<uint64_t>& own) {
    std::vector<Target> t;
    sema.Definition(At(f, pos), t);
    if (std::any_of(t.begin(), t.end(), [&](const Target& x) { return own.count(Key(x.file, x.name.pos)) > 0; })) return true;
    if (std::none_of(t.begin(), t.end(), [](const Target& x) { return x.kind == DeclKind::TypeAlias || x.kind == DeclKind::Constructor; })) return false;
    for (const Target& x : t)
      if (Node c; x.kind == DeclKind::Constructor && x.file != kNone && TypeAround(x.file, x.name.pos, c) && own.count(Key(c.in, c.name.pos))) return true;
    t.clear();
    sema.TypeDefinition(At(f, pos), t);
    return std::any_of(t.begin(), t.end(), [&](const Target& x) { return own.count(Key(x.file, x.name.pos)) > 0; });
  }
};

}  // namespace

Answer Ask(service::Hier what, const Workspace& ws, const Semantics& sema, const Query& q, bool around) {
  Asker a{ws, sema, q};
  switch (what) {
    case service::Hier::CallRoot: a.CallRoot(around); break;
    case service::Hier::Incoming: a.Incoming(); break;
    case service::Hier::Outgoing: a.Outgoing(); break;
    case service::Hier::TypeRoot: a.TypeRoot(around); break;
    case service::Hier::Bases: a.Bases(); break;
    case service::Hier::Derived: a.Derived(); break;
  }
  return std::move(a.out);
}

}  // namespace lang::hier
