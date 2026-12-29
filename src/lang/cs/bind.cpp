// Expressions: the type of each, and what the name in it refers to (see binder.h).
//
// Results are remembered per expression. The body of a lambda can be looked at several times with different parameter
// types while a call is being decided, so every such look has a Frame with results of its own; an expression belongs
// to the innermost frame whose lambda contains it.
#include "binder.h"

namespace lang::cs {

void Binder::SetFile(Src* s) {
  cur_ = s;
  base_.memo.clear(), base_.target.clear();
  frames_.clear(), framePool_.clear(), frameOf_.clear(), working_.clear();
}

// ---------------------------------------------------------------- frames
Binder::Frame* Binder::FrameOf(ExprId e) {
  const Span s = cur_->u->exprs[e].span;
  for (size_t i = frames_.size(); i--;)
    if (s.pos >= frames_[i]->span.pos && s.end() <= frames_[i]->span.end() && e != frames_[i]->lam) return frames_[i];
  return &base_;
}

Binder::Frame* Binder::Enter(ExprId lam, const std::vector<TyP>& params) {
  if (frames_.size() > 12) return nullptr;
  // the same lambda with the same types inside the same outer frame: what is known already
  uint64_t h = (uint64_t)lam * 0x9E3779B97F4A7C15ull;
  Frame* outer = FrameOf(lam);
  h ^= outer->id * 0xC2B2AE3D27D4EB4Full;
  for (TyP p : params) h = (h ^ (uint64_t)(uintptr_t)p) * 0x9E3779B97F4A7C15ull;
  for (Frame* f : frameOf_[h])
    if (f->lam == lam && f->params == params) return frames_.push_back(f), f;
  Frame& f = framePool_.emplace_back();
  f.lam = lam, f.params = params, f.id = (uint32_t)framePool_.size();
  f.span = cur_->u->exprs[lam].span;
  frameOf_[h].push_back(&f);
  frames_.push_back(&f);
  return &f;
}

// ---------------------------------------------------------------- the entry points
static bool Written(const Expr& x) { return !x.nameSpan.empty(); }

const Res& Binder::Bind(ExprId e) {
  static const Res none;
  if (!e || !cur_ || e >= cur_->u->exprs.size()) return none;
  Frame* f = FrameOf(e);
  if (auto it = f->memo.find(e); it != f->memo.end()) return *it->second;
  steps_++;
  if (Stop() || depth_ > 80) return none;
  // a long chain (a.b().c() ..., a + b + c ...) from its beginning, not by recursion
  std::vector<ExprId> chain;
  for (ExprId x = e; x;) {
    const Expr& n = cur_->u->exprs[x];
    if (n.kind == ExprKind::Call && cur_->u->exprs[n.a].kind == ExprKind::Member) x = cur_->u->exprs[n.a].a;
    else if (n.kind == ExprKind::Member || n.kind == ExprKind::Call || n.kind == ExprKind::Index || (n.kind == ExprKind::Binary && n.op != Op::Range)) x = n.a;
    else break;
    if (!x || FrameOf(x) != f || f->memo.count(x)) break;
    chain.push_back(x);
    if (chain.size() > 20000) break;
  }
  for (size_t i = chain.size(); i-- > 6;) Bind(chain[i]);
  const uint64_t key = (uint64_t)f->id << 32 | e;
  if (!working_.insert(key).second) return none;  // it depends on itself
  depth_++;
  auto r = std::make_unique<Res>();
  Compute(e, *r);
  depth_--;
  working_.erase(key);
  return *(f->memo[e] = std::move(r));
}

TyP Binder::TypeOf(ExprId e) {
  const Res& r = Bind(e);
  return r.k == Res::Value && r.ty ? r.ty : unknown_;
}

void Binder::SetTarget(ExprId e, TyP t) {
  if (!e || !t) return;
  FrameOf(e)->target[e] = t;
}

TyP Binder::TargetType(ExprId e) {
  Frame* f = FrameOf(e);
  if (auto it = f->target.find(e); it != f->target.end()) return it->second;
  const uint64_t key = (uint64_t)f->id << 32 | e | 0x8000000080000000ull;
  if (!working_.insert(key).second || depth_ > 80) return unknown_;
  depth_++;
  TyP t = ComputeTarget(e);
  depth_--;
  working_.erase(key);
  if (auto it = f->target.find(e); it != f->target.end()) return it->second;
  return f->target[e] = t ? t : unknown_;
}

// What the place an expression stands in wants to have.
TyP Binder::ComputeTarget(ExprId e) {
  const Unit& u = *cur_->u;
  ExprId p = cur_->parent[e];
  if (!p) {
    if (auto it = cur_->returnOf.find(e); it != cur_->returnOf.end()) {
      const Decl& d = u.decls[it->second];
      TyP t = nullptr;
      bool async = d.flags & F_Async, gen = d.flags & F_Generator;
      if (d.kind == DeclKind::Function && !d.name) {
        ExprId lam = 0;  // the lambda whose declaration this is: around it in the text
        for (ExprId x = 1; x < u.exprs.size() && !lam; x++)
          if (u.exprs[x].kind == ExprKind::Lambda && u.exprs[x].decl == it->second) lam = x;
        if (d.type) t = TypeAt(cur_, d.type, it->second);
        else if (lam) t = SigOfDelegate(TargetType(lam)).ret;
      } else if (d.type) {
        t = TypeAt(cur_, d.type, it->second);
      }
      if (t && async && !gen) {
        TyP a = AwaitType(t);
        t = a;
      }
      if (t && gen) t = ElementType(t);
      return t;
    }
    if (auto it = cur_->initOf.find(e); it != cur_->initOf.end()) {
      const Decl& d = u.decls[it->second];
      return d.type ? TypeAt(cur_, d.type, it->second) : nullptr;
    }
    return nullptr;
  }
  const Expr& x = u.exprs[p];
  auto index = [&] {
    for (uint32_t i = 0; i < x.args.count; i++)
      if (u.lists[x.args.first + i] == e) return i;
    return kNone;
  };
  switch (x.kind) {
    case ExprKind::Call: case ExprKind::New: case ExprKind::Index: case ExprKind::Attribute: {
      if (index() == kNone) return nullptr;
      Bind(p);  // leaves the types for its arguments
      auto& t = FrameOf(e)->target;
      auto it = t.find(e);
      return it == t.end() ? nullptr : it->second;
    }
    case ExprKind::NamedArg: return TargetType(p);
    case ExprKind::Assign: {
      if (x.b != e) return nullptr;
      TyP t = TypeOf(x.a);
      return x.op == Op::Coalesce ? Unwrap(t) : t;
    }
    case ExprKind::Cond: return x.a == e ? SpecialTy(S_Bool) : TargetType(p);
    case ExprKind::Switch: return index() != kNone ? TargetType(p) : nullptr;
    case ExprKind::Cast: return x.type ? TypeAt(cur_, x.type, ScopeAt(x.span.pos)) : nullptr;
    case ExprKind::Binary:
      if (x.op == Op::Coalesce && x.b == e) {
        TyP l = TypeOf(x.a);
        return Known(l) ? Unwrap(l) : TargetType(p);
      }
      if (x.op == Op::Compare) return TypeOf(x.a == e ? x.b : x.a);
      return nullptr;
    case ExprKind::Tuple: {
      uint32_t i = index();
      TyP t = i == kNone ? nullptr : TargetType(p);
      if (t) t = Unwrap(t);
      return t && t->k == TK::Tuple && i < t->args.size() ? t->args[i] : nullptr;
    }
    case ExprKind::Array: {
      if (index() == kNone) return nullptr;
      TyP t = x.type ? TypeAt(cur_, x.type, ScopeAt(x.span.pos)) : TargetType(p);
      if (t && t->k == TK::Array) return t->elem;
      return t ? ElementType(t) : nullptr;
    }
    case ExprKind::Is: case ExprKind::Unary: return nullptr;
    case ExprKind::Other: {
      // an element of a collection initializer: what Add takes
      ExprId q = cur_->parent[p];
      if (!q) return nullptr;
      bool nested = u.exprs[q].kind == ExprKind::Other;  // { key, value }
      uint32_t i = nested ? index() : 0;
      ExprId owner = nested ? cur_->parent[q] : q;
      if (!owner || i == kNone) return nullptr;
      TyP t = nullptr;
      if (u.exprs[owner].kind == ExprKind::New) t = TypeOf(owner);
      else if (u.exprs[owner].kind == ExprKind::Assign && u.exprs[owner].b == (nested ? q : p)) t = TypeOf(u.exprs[owner].a);
      if (!t || !Known(t)) return nullptr;
      Found f;
      FindMembers(t, "Add", ScopeAt(x.span.pos), L_Invoked, f);
      TyP found = nullptr;
      size_t count = nested ? x.args.count : 1;
      for (auto& m : f.all) {
        const Sig& g = SigOf(m.s);
        if (m.s->kind != DeclKind::Method || g.params.size() != count) continue;
        TyP a = Subst(g.params[i].ty, m.in);
        if (found && !Same(found, a)) return nullptr;
        found = a;
      }
      return found;
    }
    default: return nullptr;
  }
}

// The type of a local, a parameter or a member of an anonymous object.
TyP Binder::LocalType(Sym s) {
  const Decl& d = *s;
  if (d.type) return TypeAt(s.s, d.type, s.d);
  if (s.s != cur_) {
    if (s.s->body) return unknown_;
    return unknown_;
  }
  if (d.lambda) {
    for (size_t i = frames_.size(); i--;)
      if (frames_[i]->lam == d.lambda) return d.paramIndex < frames_[i]->params.size() ? frames_[i]->params[d.paramIndex] : unknown_;
    DelegateSig g = SigOfDelegate(TargetType(d.lambda));
    return g.ok && d.paramIndex < g.params.size() ? g.params[d.paramIndex] : unknown_;
  }
  if (!d.init) return unknown_;
  const Expr& x = cur_->u->exprs[d.init];
  if (x.kind == ExprKind::OutArg) {
    TargetType(d.init);
    ExprId named = cur_->parent[d.init];
    if (named && cur_->u->exprs[named].kind == ExprKind::NamedArg) Bind(x.a);
    auto& t = FrameOf(d.init)->target;
    if (auto it = t.find(d.init); it != t.end() && it->second->k != TK::Unknown) return it->second;
    Bind(x.a);
    auto it = t.find(d.init);
    return it == t.end() ? unknown_ : it->second;
  }
  if (x.kind == ExprKind::Lambda) {
    // var f = (int x) => ...: a Func or an Action
    std::vector<TyP> ps;
    for (DeclId c = cur_->First(x.decl); c != kNone; c = cur_->Next(c)) {
      const Decl& p = cur_->u->decls[c];
      if (p.kind != DeclKind::Param || p.flags & F_Implicit) continue;
      if (!p.type || p.flags & (F_Ref | F_Rest | F_Optional)) return unknown_;
      ps.push_back(TypeAt(cur_, p.type, c));
    }
    TyP r = LambdaResult(d.init, ps);
    if (r) ps.push_back(r);
    auto& def = FindTypes(cur_->view, "System", r ? "Func" : "Action", (int)ps.size());
    if (r == unknown_ || def.size() != 1) return unknown_;
    return ps.empty() ? def[0]->self : Named(def[0], ps);
  }
  const Res& r = Bind(d.init);
  if (r.k != Res::Value || !r.ty) return unknown_;
  TyP t = r.ty;
  const char c = d.span.pos < cur_->text->size() ? (*cur_->text)[d.span.pos] : ' ';
  if (d.kind == DeclKind::Local && (c == '{' || c == '(' || c == '[')) return Unwrap(t);  // x is { } y
  if (x.kind != ExprKind::Element && d.flags & F_Readonly && d.nameSpan.pos > 5) {
    // join ... into g: all the joined ones
    sv before = sv(*cur_->text).substr(0, d.nameSpan.pos);
    size_t e = before.find_last_not_of(" \t\r\n");
    if (e != sv::npos && e >= 4 && before.substr(e - 3, 4) == "into") return SpecialOf(S_IEnumerable1, ElementType(t));
  }
  return t;
}

// ---------------------------------------------------------------- names
void Binder::FromHit(const Hit& h, Res& r) {
  if (h.isNs) {
    r.k = Res::Ns, r.ns = h.ns;
    return;
  }
  if (h.types.empty()) return;
  r.k = Res::Type, r.ty = h.types.size() == 1 ? h.types[0] : unknown_;
  if (h.types.size() > 1) r.types = h.types;
}

void Binder::FromMembers(Found& f, std::span<const TyP> targs, Res& r) {
  if (f.placeType) {
    r.k = Res::Value, r.ty = f.placeType, r.places = f.places;
    return;
  }
  if (f.all.empty()) return;
  bool methods = false, types = false;
  for (auto& m : f.all) methods |= m.s->kind == DeclKind::Method, types |= IsTypeKind(m.s->kind);
  if (types && !methods) {
    Hit h;
    for (auto& m : f.all) {
      if (!IsTypeKind(m.s->kind)) continue;
      TypeSym* t = TypeOfDecl(m.s);
      if (t->arity != targs.size() && (t->arity == 0 || !targs.empty())) continue;
      TyP x = Construct(m.in, t, targs);
      if (std::find(h.types.begin(), h.types.end(), x) == h.types.end()) h.types.push_back(x);
    }
    return FromHit(h, r);
  }
  if (methods) {
    std::erase_if(f.all, [](const MemberRef& m) { return m.s->kind != DeclKind::Method; });
    r.k = Res::Methods, r.syms = f.all;
    return;
  }
  r.k = Res::Value, r.syms = f.all;
  r.ty = MemberType(f.all[0]);
  for (auto& m : f.all)
    if (!Same(r.ty, MemberType(m))) r.ty = unknown_;
  const Decl& d = *f.all[0].s;
  if (f.all.size() == 1 && d.flags & F_Const && d.kind == DeclKind::Field) r.constant = true;
}

void Binder::BindName(ExprId e, bool invoked, Res& r) {
  const Expr& x = cur_->u->exprs[e];
  const Unit& u = *cur_->u;
  const uint32_t pos = x.nameSpan.pos;
  DeclId scope = ScopeAt(pos);
  if (x.type) {  // int.Parse
    Hit h;
    h.types = {TypeAt(cur_, x.type, scope)};
    return FromHit(h, r);
  }
  sv name = cur_->Str(x.name);
  if (name == "global" && cur_->text->compare(x.nameSpan.end(), 2, "::") == 0) {
    r.k = Res::Ns;
    return;
  }
  std::vector<TyP> targs;
  for (uint32_t i = 0; i < x.targs.count; i++) targs.push_back(TypeAt(cur_, u.lists[x.targs.first + i], scope));
  const int arity = (int)targs.size();

  // locals and parameters
  DeclId best = kNone;
  std::vector<MemberRef> functions;
  auto range = std::equal_range(cur_->locals.begin(), cur_->locals.end(), std::pair<Atom, DeclId>{x.name, 0}, [](auto& a, auto& b) { return a.first < b.first; });
  auto primary = [&](const Decl& d) { return d.kind == DeclKind::Param && d.parent != kNone && u.decls[d.parent].kind == DeclKind::Constructor && (u.decls[d.parent].flags & F_Implicit); };
  for (auto it = range.first; it != range.second; ++it) {
    const Decl& d = u.decls[it->second];
    if (d.kind == DeclKind::Label || !d.visible.has(pos) || primary(d)) continue;
    if (d.kind != DeclKind::Param && d.kind != DeclKind::Local && d.kind != DeclKind::Function) continue;
    if (best == kNone || d.visible.len <= u.decls[best].visible.len) best = it->second;
  }
  if (best != kNone) {
    const Decl& d = u.decls[best];
    Sym s = Canon({cur_, best});
    if (d.kind == DeclKind::Function) {
      r.k = Res::Methods, r.syms = {{s}};
      // (two with one name are an error, but then both can be meant)
      for (auto it = range.first; it != range.second; ++it)
        if (const Decl& o = u.decls[it->second]; it->second != best && o.kind == DeclKind::Function && o.visible.pos == d.visible.pos && o.visible.len == d.visible.len)
          r.syms.push_back({Canon({cur_, it->second})});
      return;
    }
    TyP t = LocalType({cur_, best});
    if (!invoked || t->k == TK::Unknown || t->k == TK::Missing || t->k == TK::Dynamic || t->k == TK::FnPtr || (t->k == TK::Named && t->def->kind == DeclKind::Delegate)) {
      r.k = Res::Value, r.ty = t, r.syms = {{s}};
      return;
    }
  }
  // the types around, inside out: their type parameters, their members, the parameters of a primary constructor
  bool unsure = false;
  DeclId below = kNone;  // the member of the type that the name is in
  for (DeclId d = scope; d != kNone; below = d, d = u.decls[d].parent) {
    const Decl& t = u.decls[d];
    if (t.kind == DeclKind::Namespace) break;
    if (!arity && !invoked)
      for (DeclId c = cur_->First(d); c != kNone; c = cur_->Next(c))
        if (u.decls[c].kind == DeclKind::TypeParam && u.decls[c].name == x.name) return FromHit(LookupName(cur_, d, name, 0, 0), r);
    if (!IsTypeKind(t.kind) || IsBlock(t)) continue;
    DeclId param = kNone;
    for (auto it = range.first; it != range.second; ++it)
      if (primary(u.decls[it->second]) && u.decls[u.decls[it->second].parent].parent == d) param = it->second;
    auto useParam = [&] {
      r.k = Res::Value, r.syms = {{Canon({cur_, param})}}, r.ty = LocalType({cur_, param});
    };
    if (param != kNone) {
      // in the base clause and in initializers the parameter comes first, elsewhere the members do
      bool first = below == kNone || u.decls[below].kind == DeclKind::Constructor;
      if (below != kNone) {
        const Decl& b = u.decls[below];
        first |= b.kind == DeclKind::Field || (b.kind == DeclKind::Event && b.body.empty()) || (b.kind == DeclKind::Property && (b.body.empty() || pos >= b.body.end()));
      }
      if (first) return useParam();
    }
    // on the type itself (its attributes, its bases) its members are not in scope
    if (below == kNone && !t.body.has(pos)) {
      Found own;
      FindMembers(TypeOfDecl({cur_, d})->self, name, d, invoked ? L_Invoked : 0, own);
      if (own.all.size() == 1 && own.all[0].s->flags & F_Const) return FromMembers(own, targs, r);
      continue;
    }
    Found f;
    FindMembers(TypeOfDecl({cur_, d})->self, name, d, invoked ? L_Invoked : 0, f);
    if (arity) std::erase_if(f.all, [&](const MemberRef& m) { return m.s->kind != DeclKind::Method && !IsTypeKind(m.s->kind); });
    if (!f.all.empty()) {
      FromMembers(f, targs, r);
      r.unseen = f.unknown;
      if (r.k != Res::None) return;
    }
    if (param != kNone) return useParam();
    unsure |= f.unknown;
  }
  // the namespaces around
  DeclId ns = scope;
  while (ns != kNone && u.decls[ns].kind != DeclKind::Namespace) ns = u.decls[ns].parent;
  Hit hit;
  for (DeclId d = ns;; d = u.decls[d].parent) {
    // static members that using static brings in; types of the same name come first
    if (!invoked && LookupInNamespace(cur_, d, name, arity, hit)) break;
    Found f;
    auto& usings = UsingsOf(cur_, d);
    for (size_t i = 0; i < usings.size(); i++) {
      if (usings[i].kind != ImportKind::Static) continue;
      Resolve(usings[i], d);
      TyP t = UsingsOf(cur_, d)[i].type;
      if (!t) continue;
      Found g;
      FindMembers(t, name, scope, invoked ? L_Invoked : 0, g);
      for (auto& m : g.all)
        if ((m.s->flags & F_Static || m.s->kind == DeclKind::EnumMember) && !(m.s->flags & F_Extension)) f.all.push_back(m);
    }
    if (!f.all.empty()) {
      for (auto& m : f.all) m.depth = 0;
      if (unsure) return;  // (a base type that is not known may have the name)
      return FromMembers(f, targs, r);
    }
    if (d == kNone) break;
  }
  if (!hit) return;
  FromHit(hit, r);
  if (arity && r.ty)
    for (TyP* t : {&r.ty})
      if ((*t)->k == TK::Named && (*t)->def->arity == arity) *t = Construct(nullptr, (*t)->def, targs);
}

bool Binder::ViaNull(ExprId e) const {
  const Expr& x = cur_->u->exprs[e];
  if (!x.a) return false;
  uint32_t a = cur_->u->exprs[x.a].span.end();
  const string& t = *cur_->text;
  uint32_t z = x.kind == ExprKind::Member ? x.nameSpan.pos : std::min<uint32_t>(a + 16, x.span.end());
  for (; a < z && a < t.size(); a++) {
    if (t[a] == '?') return true;
    if (t[a] != ' ' && t[a] != '\t' && t[a] != '\r' && t[a] != '\n' && t[a] != ')' && t[a] != '!') return false;
  }
  return false;
}

// Component `index` of `count` of a value that is taken apart: an element of a tuple, or an out parameter of
// Deconstruct.
void Binder::Deconstruct(TyP t, uint32_t index, Res& r) {
  if (!t) return;
  t = Unwrap(t);
  if (t->k == TK::Dynamic) return void((r.k = Res::Value, r.ty = t));
  if (t->k == TK::Tuple) {
    if (index < t->args.size()) r.k = Res::Value, r.ty = t->args[index];
    return;
  }
  Found f;
  FindMembers(t, "Deconstruct", kNone, L_Invoked | L_NoAccess, f);
  std::vector<MemberRef> all = f.all;
  size_t skip = 0;
  TyP found = nullptr;
  auto look = [&] {
    for (auto& m : all) {
      const Sig& g = SigOf(m.s);
      if (m.s->kind != DeclKind::Method || g.params.size() <= index + skip) continue;
      Cand c;
      if (skip) {
        c.m = m;
        std::vector<Arg> args(1);
        args[0].fixed = t;
        c.sig = &g, c.map = {0};
        if (!g.tparams.empty() && !Infer(c, args, {g.params[0].ty})) continue;
        if (ConvStd(t, Subst(g.params[0].ty, nullptr, &g.tparams, &c.targs), 0) == Tri::No) continue;
      }
      TyP p = Subst(g.params[index + skip].ty, m.in, &g.tparams, &c.targs);
      if (found && !Same(found, p)) return false;
      found = p;
    }
    return true;
  };
  if (!look()) return;
  if (!found && t->k == TK::Named && t->def->flags & F_Record) {  // a record has one for its parameters
    for (Sym part : t->def->parts)
      for (DeclId c = part.s->First(part.d); c != kNone; c = part.s->Next(c)) {
        const Decl& d = part.s->u->decls[c];
        if (d.kind != DeclKind::Constructor || !(d.flags & F_Implicit)) continue;
        const Sig& g = SigOf({part.s, c});
        if (index < g.params.size()) found = Subst(g.params[index].ty, t);
      }
  }
  if (!found) {
    skip = 1;
    for (auto& level : ExtLevels(ScopeAt(0))) {
      all.clear();
      ExtensionsIn(level, "Deconstruct", all);
      if (!look() || found) break;
    }
  }
  if (found) r.k = Res::Value, r.ty = found;
}

void Binder::BindMember(ExprId e, bool invoked, Res& r) {
  const Unit& u = *cur_->u;
  const Expr& x = u.exprs[e];
  sv name = cur_->Str(x.name);
  if (!x.a || name.empty()) return;
  if (!Written(x)) {  // a component of a deconstruction
    uint32_t index = (uint32_t)atoi(string(name.substr(std::min<size_t>(4, name.size()))).c_str()) - 1;
    const Expr& from = u.exprs[x.a];
    if (from.kind == ExprKind::Tuple && index < from.args.count) {
      ExprId part = u.lists[from.args.first + index];
      if (u.exprs[part].kind == ExprKind::NamedArg) part = u.exprs[part].a;
      r.k = Res::Value, r.ty = TypeOf(part);
      return;
    }
    return Deconstruct(TypeOf(x.a), index, r);
  }
  DeclId scope = ScopeAt(x.nameSpan.pos);
  std::vector<TyP> targs;
  for (uint32_t i = 0; i < x.targs.count; i++) targs.push_back(TypeAt(cur_, u.lists[x.targs.first + i], scope));
  const int arity = (int)targs.size();
  const Expr& left = u.exprs[x.a];

  if (left.kind == ExprKind::Attribute) {  // [Foo(Name = value)]
    Found f;
    FindMembers(TypeAt(cur_, left.type, scope, N_Attribute), name, scope, 0, f);
    return FromMembers(f, targs, r);
  }
  if (left.kind == ExprKind::Base) {
    Sym d = EnclosingDecl({cur_, scope}, true);
    if (!d) return;
    TypeSym* t = TypeOfDecl(d);
    LoadClosure(t);
    if (t->baseUnknown) return;
    Found f;
    std::vector<TyP> levels;
    if (t->kind == DeclKind::Interface) return;
    TyP b = BaseClass(t->self);
    if (!b) return;
    FindMembers(b, name, scope, invoked ? L_Invoked : 0, f);
    FromMembers(f, targs, r);
    r.recv = b;
    return;
  }
  // A copy: the Res of the left side may move while more is bound.
  Res l = Bind(x.a);
  if (l.k == Res::New) l.k = Res::Value, l.ty = Unwrap(TargetType(x.a));  // new() { Name = ... }
  if (l.k == Res::Ns) {
    Hit h;
    for (TypeSym* t : FindTypes(cur_->view, l.ns, name, arity)) h.types.push_back(arity ? Construct(nullptr, t, targs) : t->self);
    string full = l.ns.empty() ? string(name) : string(l.ns) + "." + string(name);
    if (h.types.empty() && !arity && HasNamespace(cur_->view, full)) h.isNs = true, h.ns = Keep(full);
    return FromHit(h, r);
  }
  auto isStatic = [](const MemberRef& m) { return (m.s->flags & F_Static) || m.s->kind == DeclKind::EnumMember || IsTypeKind(m.s->kind); };
  if (l.k == Res::Type) {
    if (!l.ty || l.ty->k == TK::Unknown) return;
    Found f;
    FindMembers(l.ty, name, scope, invoked ? L_Invoked : 0, f);
    if (arity) std::erase_if(f.all, [&](const MemberRef& m) { return IsTypeKind(m.s->kind) && TypeOfDecl(m.s)->arity != arity; });
    if (std::any_of(f.all.begin(), f.all.end(), isStatic)) std::erase_if(f.all, [&](const MemberRef& m) { return !isStatic(m) && m.s->kind != DeclKind::Method; });
    FromMembers(f, targs, r);
    r.viaType = true, r.recv = l.ty;
    if (r.k == Res::None) {  // static members of extension blocks
      for (auto& level : ExtLevels(scope)) {
        std::vector<MemberRef> all, fit;
        ExtensionsIn(level, name, all);
        for (auto& m : all) {
          const Sig& g = SigOf(m.s);
          if (!g.receiver || !IsBlock(m.s.s->u->decls[m.s->parent]) || !(m.s->flags & F_Static)) continue;
          Cand c;
          c.m = m, c.sig = &g, c.map = {0};
          std::vector<Arg> args(1);
          args[0].fixed = l.ty;
          if (!g.tparams.empty()) Infer(c, args, {g.params[0].ty});
          if (Same(Subst(g.params[0].ty, nullptr, &g.tparams, &c.targs), l.ty)) fit.push_back(m);
        }
        if (fit.empty()) continue;
        Found g;
        g.all = fit;
        FromMembers(g, targs, r);
        break;
      }
    }
    return;
  }
  TyP t = l.k == Res::Value ? l.ty : nullptr;
  if (l.k == Res::Lambda || l.k == Res::Methods || l.k == Res::Null) return;
  if (!t || t->k == TK::Unknown || t->k == TK::Missing) {
    // (Color Color with a type that is known by its name)
    return;
  }
  if (t->k == TK::Dynamic) {
    r.k = Res::Value, r.ty = t;
    return;
  }
  if (t->k == TK::Pointer) t = t->elem;  // p->x
  // (in a property pattern the value is there)
  const bool pattern = x.span.pos == x.nameSpan.pos && left.span.pos < x.span.pos && left.kind != ExprKind::New;
  if (Sp(t) == S_Nullable && (ViaNull(e) || pattern)) t = Unwrap(t);
  Found f;
  FindMembers(t, name, scope, invoked ? L_Invoked : 0, f);
  // "Color Color": the name can also be meant as the type
  bool color = false;
  if (left.kind == ExprKind::Name && !l.syms.empty() && !left.targs.count) {
    TyP c = Unwrap(t);
    if (c->k == TK::Named && c->def->name == cur_->Str(left.name)) {
      Hit h = LookupName(cur_, scope, c->def->name, 0, 0);
      color = h.Type() && h.Type()->k == TK::Named && h.Type()->def == c->def;
      if (color && f.all.empty()) FindMembers(c, name, scope, invoked ? L_Invoked : 0, f);
    }
  }
  if (!color) {
    bool instance = std::any_of(f.all.begin(), f.all.end(), [&](const MemberRef& m) { return !isStatic(m); });
    if (instance) std::erase_if(f.all, isStatic);
    else std::erase_if(f.all, [&](const MemberRef& m) { return IsTypeKind(m.s->kind); });
  }
  if (f.all.empty() && t->k == TK::Named && t->def->kind == DeclKind::Delegate && name == "Invoke" && !t->def->parts.empty()) {
    // what a delegate has without anybody writing it: leads to the delegate
    r.k = Res::Value, r.ty = t, r.syms = {{t->def->parts[0], t}};
    return;
  }
  FromMembers(f, targs, r);
  r.recv = t, r.hidden = f.hidden, r.unseen = f.unknown;
  r.viaBoth = color;
  if (color && r.k != Res::None) {
    if (r.k == Res::Type) r.colorType = true;
    else if (!r.syms.empty()) r.colorType = std::all_of(r.syms.begin(), r.syms.end(), isStatic);
  }
  if (r.k == Res::None && !invoked) {
    // an extension property, or an extension method that is not called here
    std::vector<Arg> none;
    if (!f.unknown || !Known(t)) Extension(e, t, none, targs, r);
  }
}

const Res& Binder::BindInvoked(ExprId callee) {
  // kept beside the plain result: a name can mean something else when it is called
  static const Res none;
  Frame* f = FrameOf(callee);
  const ExprId key = callee | 0x80000000u;
  if (auto it = f->memo.find(key); it != f->memo.end()) return *it->second;
  if (Stop() || depth_ > 80) return none;
  const uint64_t working = ((uint64_t)f->id << 32 | callee) ^ 0x4000000040000000ull;
  if (!working_.insert(working).second) return none;
  depth_++;
  auto r = std::make_unique<Res>();
  if (cur_->u->exprs[callee].kind == ExprKind::Name) BindName(callee, true, *r);
  else BindMember(callee, true, *r);
  depth_--;
  working_.erase(working);
  return *(f->memo[key] = std::move(r));
}

// ---------------------------------------------------------------- calls
std::vector<Arg> Binder::ArgsOf(const Expr& x) {
  std::vector<Arg> out;
  for (uint32_t i = 0; i < x.args.count; i++) {
    Arg a;
    a.outer = a.e = cur_->u->lists[x.args.first + i];
    const Expr* v = &cur_->u->exprs[a.e];
    if (v->kind == ExprKind::NamedArg) {
      a.name = cur_->Str(v->name);
      a.e = v->a;
      v = &cur_->u->exprs[a.e];
    }
    if (a.e && v->kind == ExprKind::OutArg) {
      a.byRef = a.outVar = true;
    } else if (a.e) {
      sv before = sv(*cur_->text).substr(0, v->span.pos);
      while (!before.empty() && (before.back() == '(' || isspace((unsigned char)before.back()))) before.remove_suffix(1);
      if (before.ends_with("ref") || before.ends_with("out")) {
        size_t n = before.size() - 3;
        a.byRef = n == 0 || !(isalnum((unsigned char)before[n - 1]) || before[n - 1] == '_' || before[n - 1] == '@' || (unsigned char)before[n - 1] > 127);
      }
    }
    out.push_back(a);
  }
  return out;
}

// Leaves what was chosen in `r`, and for each argument the type of its parameter.
void Binder::Finish(const std::vector<Cand>& best, const std::vector<Arg>& args, bool fits, Res& r) {
  r.k = Res::Value;
  r.syms.clear();
  r.uncertain = !fits;
  TyP ret = nullptr;
  for (auto& c : best) {
    r.syms.push_back(c.m);
    TyP t = Subst(c.sig->ret, c.m.in, &c.sig->tparams, &c.targs);
    if (ret && !Same(ret, t)) t = unknown_;
    ret = t;
  }
  r.ty = ret;
  if (!fits && best.size() != 1) {
    if (!r.ty || !Known(r.ty)) r.ty = unknown_;
  }
  for (size_t i = 0; i < args.size(); i++) {
    TyP t = nullptr;
    for (auto& c : best) {
      TyP p = i < c.ptys.size() ? c.ptys[i] : nullptr;
      if (!p && best.size() == 1) {  // nothing fitted, but there is only one
        size_t k = i;
        if (!args[i].name.empty())
          for (k = 0; k < c.sig->params.size() && c.sig->params[k].name != args[i].name; k++) {}
        if (k < c.sig->params.size()) p = Subst(c.sig->params[k].ty, c.m.in, &c.sig->tparams, &c.targs);
      }
      if (!p || (t && !Same(t, p))) {
        // two overloads that differ in what the lambda gives, not in what it takes
        if (p && t) {
          DelegateSig x = SigOfDelegate(t), y = SigOfDelegate(p);
          bool alike = x.ok && y.ok && x.params.size() == y.params.size();
          for (size_t k = 0; alike && k < x.params.size(); k++) alike = Same(x.params[k], y.params[k]);
          if (alike) continue;
        }
        t = unknown_;
        break;
      }
      t = p;
    }
    if (!t || !args[i].e) continue;
    SetTarget(args[i].e, t);
    if (args[i].outer != args[i].e) SetTarget(args[i].outer, t);
  }
}

// Extension methods called `callee.name`, from the innermost namespace outwards: the first level where one fits.
bool Binder::Extension(ExprId callee, TyP recv, const std::vector<Arg>& given, std::span<const TyP> targs, Res& r, bool unseen) {
  const Expr& x = cur_->u->exprs[callee];
  sv name = cur_->Str(x.name);
  const bool called = cur_->parent[callee] && cur_->u->exprs[cur_->parent[callee]].kind == ExprKind::Call && cur_->u->exprs[cur_->parent[callee]].a == callee;
  std::vector<Arg> args(1);
  args[0].fixed = recv;
  args.insert(args.end(), given.begin(), given.end());
  std::vector<MemberRef> guess;
  std::vector<Cand> maybe;  // from the levels so far: may be the one, for all that is known
  // (the levels are kept, but looking into them can add others)
  const std::vector<ExtLevel> levels = ExtLevels(ScopeAt(x.nameSpan.pos));
  for (auto& level : levels) {
    std::vector<MemberRef> all;
    ExtensionsIn(level, name, all);
    if (all.empty()) continue;
    if (!called) {
      // a property of an extension block, or a method group
      std::vector<MemberRef> fit;
      for (auto& m : all) {
        const Sig& g = SigOf(m.s);
        if (!g.receiver || g.params.empty()) continue;
        Cand c;
        c.m = m, c.sig = &g;
        std::vector<Arg> one(1);
        one[0].fixed = recv;
        if (!g.tparams.empty()) Infer(c, one, {g.params[0].ty});
        if (ConvStd(recv, Subst(g.params[0].ty, nullptr, &g.tparams, &c.targs), 0) != Tri::No) fit.push_back(m);
      }
      if (fit.empty()) continue;
      Found f;
      f.all = fit;
      FromMembers(f, targs, r);
      r.recv = recv;
      return true;
    }
    std::erase_if(all, [&](const MemberRef& m) { return m.s->kind != DeclKind::Method || !SigOf(m.s).receiver; });
    // type arguments are given for the method's own parameters
    bool fits = false;
    auto best = Overload(all, args, targs, fits);
    if (unseen) {  // what cannot be seen is more likely than one for another kind of value
      if (fits) std::erase_if(best, [&](const Cand& c) { return c.ptys.empty() || ConvStd(recv, c.ptys[0], 0) != Tri::Yes; });
      if (!fits || best.empty()) continue;
    }
    if (fits) {
      const bool sure = std::any_of(best.begin(), best.end(), [](auto& c) { return c.ok == Tri::Yes; });
      maybe.insert(maybe.end(), std::make_move_iterator(best.begin()), std::make_move_iterator(best.end()));
      if (!sure) continue;
      Finish(maybe, args, true, r);
      return true;
    }
    for (auto& m : all) {
      const Sig& g = SigOf(m.s);
      if (g.params.empty()) continue;
      Cand c;
      c.m = m, c.sig = &g;
      std::vector<Arg> one(1);
      one[0].fixed = recv;
      if (!g.tparams.empty()) Infer(c, one, {g.params[0].ty});
      if (ConvStd(recv, Subst(g.params[0].ty, nullptr, &g.tparams, &c.targs), 0) == Tri::Yes) guess.push_back(m);
    }
  }
  if (!maybe.empty()) {
    Finish(maybe, args, true, r);
    return true;
  }
  if (guess.empty()) return false;
  // none can be called like this (half-written code, or something not understood): those for this kind of value
  bool fits = false;
  auto best = Overload(guess, args, targs, fits);
  Finish(best, args, false, r);
  return true;
}

void Binder::BindCall(ExprId e, Res& r) {
  const Expr& x = cur_->u->exprs[e];
  const Expr& c = cur_->u->exprs[x.a];
  std::vector<Arg> args = ArgsOf(x);
  DeclId scope = ScopeAt(x.span.pos);
  std::vector<TyP> targs;
  for (uint32_t i = 0; i < x.targs.count; i++) targs.push_back(TypeAt(cur_, cur_->u->lists[x.targs.first + i], scope));
  if (c.kind == ExprKind::Base || c.kind == ExprKind::This) {
    if (scope == kNone || cur_->u->decls[scope].kind != DeclKind::Constructor) return;
    TypeSym* t = EnclosingType({cur_, scope});
    TyP of = t ? c.kind == ExprKind::This ? t->self : BaseClass(t->self) : nullptr;
    if (!of) return;
    std::vector<MemberRef> ctors;
    ConstructorsOf(of, ctors);
    bool fits = false;
    auto best = Overload(ctors, args, {}, fits);
    Finish(best, args, fits, r);
    r.ty = SpecialTy(S_Void);
    return;
  }
  const bool named = c.kind == ExprKind::Name || (c.kind == ExprKind::Member && Written(c));
  const Res l = named ? BindInvoked(x.a) : Bind(x.a);
  if (l.k == Res::Methods) {
    bool fits = false;
    auto best = Overload(l.syms, args, targs, fits);
    if ((!fits || l.hidden) && c.kind == ExprKind::Member && l.recv && !l.viaType) {
      Res ext;
      if (Extension(x.a, l.recv, args, targs, ext, l.unseen) && !ext.uncertain) {
        r = std::move(ext);
        return;
      }
    }
    if (!fits && !l.unseen && (!cur_->view->lib || cur_->view->lib->Empty()) && c.kind == ExprKind::Member) {
      // more arguments than any takes: an extension method of an assembly that is not there
      size_t most = 0;
      for (auto& m : l.syms) {
        const Sig& g = SigOf(m.s);
        most = std::max(most, !g.params.empty() && g.params.back().flags & F_Rest ? args.size() : g.params.size());
      }
      if (args.size() > most) return;
    }
    if (!fits && l.unseen) return;  // it is one of those that cannot be seen
    // an instance method cannot be called on a type, nor a static one on a value
    if (best.size() > 1 && c.kind == ExprKind::Member && !l.viaBoth && c.a && cur_->u->exprs[c.a].kind != ExprKind::Base) {
      auto wrong = [&](const Cand& k) { return ((k.m.s->flags & F_Static) != 0) != l.viaType; };
      if (std::any_of(best.begin(), best.end(), [&](auto& k) { return !wrong(k); })) std::erase_if(best, wrong);
    }
    Finish(best, args, fits, r);
    if (fits && best.size() && c.kind == ExprKind::Member && l.recv && !l.viaType && std::none_of(best.begin(), best.end(), [](auto& k) { return k.ok == Tri::Yes; })) {
      // none of them for certain: an extension method may be what is meant
      Res ext;
      if (Extension(x.a, l.recv, args, targs, ext, l.unseen) && !ext.uncertain) {
        for (auto& m : ext.syms) r.syms.push_back(m);
        if (!r.ty || !ext.ty || !Same(r.ty, ext.ty)) r.ty = unknown_;
      }
    }
    if (l.viaBoth) r.colorType = !best.empty() && std::all_of(best.begin(), best.end(), [](auto& k) { return (k.m.s->flags & F_Static) != 0; });
    // object.GetType and the like on a value whose own members could not all be seen
    return;
  }
  if (l.k == Res::Value) {
    TyP t = l.ty;
    r.places = l.places;
    if (t && t->k == TK::Dynamic) {
      r.k = Res::Value, r.ty = t;
      return;
    }
    if (t && t->k == TK::FnPtr) {
      r.k = Res::Value, r.ty = t->elem;
      return;
    }
    DelegateSig d = SigOfDelegate(t);
    r.k = Res::Value, r.ty = d.ok ? d.ret : unknown_;
    if (d.ok)
      for (size_t i = 0; i < args.size() && i < d.params.size(); i++)
        if (args[i].name.empty() && args[i].e) {
          SetTarget(args[i].e, d.params[i]);
        }
    return;
  }
  if (l.k == Res::None && c.kind == ExprKind::Member && Written(c)) {
    const Res left = Bind(c.a);
    if (left.k == Res::Value && left.ty && left.ty->k != TK::Unknown && left.ty->k != TK::Dynamic) {
      TyP t = left.ty;
      if (Sp(t) == S_Nullable && ViaNull(x.a)) t = Unwrap(t);
      Found f;
      if (t->k != TK::Missing) FindMembers(t, cur_->Str(c.name), scope, L_Invoked, f);
      if (f.never) return;
      Extension(x.a, t, args, targs, r, f.unknown || t->k == TK::Missing);
      if (f.unknown && r.k != Res::None && t->k != TK::Missing) {
        // an instance method of a base that is not known would come first
        r.uncertain = true;
      }
    }
  }
}

void Binder::ConstructorsOf(TyP t, std::vector<MemberRef>& out) {
  if (!t || t->k != TK::Named) return;
  for (Sym p : t->def->parts)
    for (DeclId c = p.s->First(p.d); c != kNone; c = p.s->Next(c)) {
      const Decl& d = p.s->u->decls[c];
      if (d.kind == DeclKind::Constructor && !(d.flags & F_Static)) out.push_back({{p.s, c}, t});
    }
}

void Binder::BindNew(ExprId e, Res& r) {
  const Expr& x = cur_->u->exprs[e];
  if (x.decl != kNone && !x.type) {
    r.k = Res::Value, r.ty = AnonOf(x.decl);
    return;
  }
  TyP t;
  if (x.type) {
    t = TypeAt(cur_, x.type, ScopeAt(x.span.pos));
  } else {
    t = FrameOf(e)->target.count(e) ? FrameOf(e)->target[e] : nullptr;
    if (!t) {
      // new(...) while the call it is passed to is being decided: only that it is one
      ExprId p = cur_->parent[e];
      if (p && (cur_->u->exprs[p].kind == ExprKind::Call || cur_->u->exprs[p].kind == ExprKind::New || cur_->u->exprs[p].kind == ExprKind::NamedArg ||
                cur_->u->exprs[p].kind == ExprKind::Index || cur_->u->exprs[p].kind == ExprKind::Cond || cur_->u->exprs[p].kind == ExprKind::Switch ||
                cur_->u->exprs[p].kind == ExprKind::Tuple || cur_->u->exprs[p].kind == ExprKind::Array) || [&] {
            // what a lambda gives is decided with the call it is passed to
            auto it = p ? cur_->returnOf.end() : cur_->returnOf.find(e);
            return it != cur_->returnOf.end() && !cur_->u->decls[it->second].name && cur_->u->decls[it->second].kind == DeclKind::Function;
          }()) {
        r.k = Res::New;
        return;
      }
      t = TargetType(e);
    }
    t = Unwrap(t);
    if (t->k == TK::Unknown) {
      r.k = Res::New;
      return;
    }
  }
  r.k = Res::Value;
  std::vector<MemberRef> ctors;
  ConstructorsOf(t, ctors);
  auto args = ArgsOf(x);
  DeclId scope = ScopeAt(x.span.pos);
  if (t->k == TK::Named) {
    bool any = std::any_of(ctors.begin(), ctors.end(), [&](auto& m) { return Accessible(m.s, t->def, scope); });
    if (any) std::erase_if(ctors, [&](auto& m) { return !Accessible(m.s, t->def, scope); });
    if (t->def->kind == DeclKind::Struct && args.empty())
      std::erase_if(ctors, [&](auto& m) { return !SigOf(m.s).params.empty(); });
  }
  if (!ctors.empty()) {
    bool fits = false;
    auto best = Overload(ctors, args, {}, fits);
    Finish(best, args, fits, r);
  } else if (t->k == TK::Named && t->def->kind == DeclKind::Delegate && args.size() == 1) {
    SetTarget(args[0].e, t);
  }
  r.k = Res::Value, r.ty = t;
}

void Binder::BindIndex(ExprId e, Res& r) {
  const Expr& x = cur_->u->exprs[e];
  TyP t = Bind(x.a).k == Res::New ? Unwrap(TargetType(x.a)) : TypeOf(x.a);
  auto args = ArgsOf(x);
  if (t->k == TK::Unknown || t->k == TK::Missing) return;
  r.k = Res::Value;
  if (t->k == TK::Dynamic) return void(r.ty = t);
  auto range = [&] { return args.size() == 1 && Sp(TypeOf(args[0].e)) == S_Range; };
  if (t->k == TK::Array) return void(r.ty = range() ? t : t->elem);
  if (t->k == TK::Pointer) return void(r.ty = t->elem);
  if (Sp(t) == S_Nullable && ViaNull(e)) t = Unwrap(t);
  if (Sp(t) == S_String) {
    r.ty = range() ? t : SpecialTy(S_Char);
    return;
  }
  Found f;
  FindMembers(t, "this", ScopeAt(x.span.pos), L_Indexer, f);
  if (f.all.empty()) {  // (another name for the same thing, in assemblies)
    FindMembers(t, "Item", ScopeAt(x.span.pos), L_Indexer, f);
  }
  if (f.all.empty()) return void(r.ty = unknown_);
  bool fits = false;
  auto best = Overload(f.all, args, {}, fits);
  if (!fits && args.size() == 1) {
    // a[^1], a[1..]: with Length and an int indexer
    if (range()) {
      Found s;
      FindMembers(t, "Slice", ScopeAt(x.span.pos), L_Invoked, s);
      if (!s.all.empty()) return void(r.ty = MemberType(s.all[0]));
    }
    if (Sp(TypeOf(args[0].e)) == S_Index) {
      std::vector<Arg> one(1);
      one[0].fixed = SpecialTy(S_Int);
      best = Overload(f.all, one, {}, fits);
      if (fits) return Finish(best, one, true, r);
    }
  }
  Finish(best, args, fits, r);
}

// ---------------------------------------------------------------- operators
// The operator of a binary or unary expression as it is written.
sv Binder::OperatorText(const Expr& x) const {
  const string& t = *cur_->text;
  uint32_t a = x.span.pos, z = x.span.end();
  if (x.a && x.b) a = cur_->u->exprs[x.a].span.end(), z = cur_->u->exprs[x.b].span.pos;
  else if (x.a && cur_->u->exprs[x.a].span.pos > a) z = cur_->u->exprs[x.a].span.pos;
  else if (x.a) a = cur_->u->exprs[x.a].span.end();
  z = std::min<uint32_t>(z, (uint32_t)t.size());
  while (a < z) {
    if (t[a] == '/' && a + 1 < z && t[a + 1] == '/') {
      while (a < z && t[a] != '\n') a++;
    } else if (t[a] == '/' && a + 1 < z && t[a + 1] == '*') {
      size_t c = t.find("*/", a + 2);
      a = c == string::npos ? z : (uint32_t)c + 2;
    } else if (strchr("+-*/%&|^<>=!~?", t[a])) {
      uint32_t b = a;
      while (b < z && strchr("+-*/%&|^<>=!~?", t[b])) b++;
      return sv(t).substr(a, b - a);
    } else {
      a++;
    }
  }
  return {};
}

bool Binder::UserOperator(sv op, const std::vector<Arg>& args, Res& r) {
  std::vector<MemberRef> group;
  for (auto& a : args) {
    TyP t = Unwrap(a.fixed ? a.fixed : TypeOf(a.e));
    for (int up = 0; t && t->k == TK::Named && up < 30; up++, t = BaseClass(t)) {
      const Special s = t->def->special;
      if (s == S_Object || s == S_ValueType || (s >= S_Bool && s <= S_Double) || s == S_String || t->def->kind == DeclKind::Enum || t->def->kind == DeclKind::Delegate) break;
      size_t before = group.size();
      for (Sym p : t->def->parts)
        for (DeclId c = p.s->First(p.d); c != kNone; c = p.s->Next(c)) {
          const Decl& d = p.s->u->decls[c];
          if (d.kind != DeclKind::Operator || p.s->Str(d.name) != op || SigOf({p.s, c}).params.size() != args.size()) continue;
          MemberRef m{{p.s, c}, t};
          if (std::none_of(group.begin(), group.end(), [&](auto& o) { return o.s == m.s; })) group.push_back(m);
        }
      if (group.size() > before) break;
    }
  }
  if (group.empty()) return false;
  bool fits = false;
  auto best = Overload(group, args, {}, fits);
  if (!fits) {
    // lifted: the operands without their null
    std::vector<Arg> plain = args;
    bool lifted = false;
    for (auto& a : plain) {
      TyP t = a.fixed ? a.fixed : TypeOf(a.e);
      if (Sp(t) == S_Nullable) lifted = true;
      if (Bind(a.e).k != Res::Null) a.fixed = Unwrap(t);
    }
    if (!lifted) return false;
    best = Overload(group, plain, {}, fits);
    if (!fits) return false;
    Finish(best, plain, true, r);
    if (r.ty && Sp(r.ty) != S_Bool) r.ty = NullableOf(r.ty);
    return true;
  }
  Finish(best, args, true, r);
  return true;
}

TyP Binder::LiftedNumeric(TyP a, TyP b, bool shift) {
  bool lifted = Sp(a) == S_Nullable || Sp(b) == S_Nullable;
  const Special p = Sp(Unwrap(a)), q = Sp(Unwrap(b));
  auto up = [](Special s) { return s == S_Char || s == S_SByte || s == S_Byte || s == S_Short || s == S_UShort ? S_Int : s; };
  if (!(p >= S_Char && p <= S_Decimal) || !(q >= S_Char && q <= S_Decimal)) return nullptr;
  Special s;
  if (shift) s = up(p);
  else {
    auto has = [&](Special x) { return p == x || q == x; };
    if (has(S_Decimal)) s = S_Decimal;
    else if (has(S_Double)) s = S_Double;
    else if (has(S_Float)) s = S_Float;
    else if (has(S_ULong)) s = S_ULong;
    else if (has(S_Long)) s = S_Long;
    else if (has(S_NUInt)) s = S_NUInt;
    else if (has(S_NInt)) s = has(S_UInt) ? S_Long : S_NInt;
    else if (has(S_UInt)) s = up(p) == S_UInt && up(q) == S_UInt ? S_UInt : (p == S_Byte || p == S_UShort || p == S_Char || q == S_Byte || q == S_UShort || q == S_Char) ? S_UInt : S_Long;
    else s = S_Int;
  }
  TyP t = SpecialTy(s);
  return lifted ? NullableOf(t) : t;
}

void Binder::BindBinary(ExprId e, Res& r) {
  const Expr& x = cur_->u->exprs[e];
  r.k = Res::Value;
  switch (x.op) {
    case Op::Range: r.ty = SpecialTy(S_Range); return;
    case Op::Logical: {
      TyP a = TypeOf(x.a);
      if (Sp(Unwrap(a)) != S_Bool && a->k == TK::Named) {  // user-defined & and |
        std::vector<Arg> args(2);
        args[0].e = x.a, args[1].e = x.b;
        Res o;
        if (UserOperator(OperatorText(x).substr(0, 1), args, o)) return void(r.ty = o.ty);
      }
      r.ty = SpecialTy(S_Bool);
      return;
    }
    case Op::Coalesce: {
      TyP a = TypeOf(x.a);
      const Res& b = Bind(x.b);
      TyP u = Unwrap(a);
      if (b.k == Res::Value && b.ty && Known(b.ty) && Known(a)) {
        if (ConvE(x.b, u) != Tri::No) return void(r.ty = u);
        if (ConvE(x.b, a) != Tri::No) return void(r.ty = a);
        r.ty = Conv(u, b.ty) == Tri::No ? unknown_ : b.ty;
        return;
      }
      r.ty = Known(a) ? u : b.k == Res::Value && Bind(x.a).k == Res::Null ? b.ty : unknown_;
      return;
    }
    case Op::Compare:
    case Op::Arith: break;
    default: r.ty = unknown_; return;
  }
  const Res &la = Bind(x.a), &lb = Bind(x.b);
  TyP a = la.k == Res::Value && la.ty ? la.ty : unknown_, b = lb.k == Res::Value && lb.ty ? lb.ty : unknown_;
  sv op = OperatorText(x);
  auto plain = [&](TyP t) {
    const Special s = Sp(Unwrap(t));
    return (s >= S_Bool && s <= S_Decimal) || s == S_String || s == S_Object;
  };
  if (!(plain(a) && plain(b)) && (a->k == TK::Named || b->k == TK::Named)) {
    std::vector<Arg> args(2);
    args[0].e = x.a, args[1].e = x.b;
    Res o;
    if (UserOperator(op, args, o)) return void(r.ty = o.ty);
  }
  if (x.op == Op::Compare) return void(r.ty = SpecialTy(S_Bool));
  if (a->k == TK::Dynamic || b->k == TK::Dynamic) return void(r.ty = dynamic_);
  if (op == "+" && (Sp(a) == S_String || Sp(b) == S_String)) return void(r.ty = SpecialTy(S_String));
  if (la.k == Res::Null || lb.k == Res::Null) return void(r.ty = la.k == Res::Null ? b : a);
  const bool shift = op.starts_with("<<") || op.starts_with(">>");
  // an int constant that is not negative takes the unsigned type beside it
  auto unsign = [this](const Res& c, TyP t, TyP other) -> TyP {
    const Special o = Sp(Unwrap(other));
    return c.constant && c.known && c.value >= 0 && Sp(t) == S_Int && (o == S_UInt || o == S_NUInt || o == S_ULong) ? Unwrap(other) : t;
  };
  if (!shift) {
    TyP p = unsign(la, a, b), q = unsign(lb, b, a);
    a = p, b = q;
  }
  if (TyP t = LiftedNumeric(a, b, shift)) {
    r.ty = t;
    if (la.constant && lb.constant && la.known && lb.known && Sp(t) == S_Int) {
      const int64_t p = la.value, q = lb.value;
      int64_t v = 0;
      bool ok = true;
      if (op == "+") v = p + q;
      else if (op == "-") v = p - q;
      else if (op == "*") v = std::abs(p) < (1ll << 31) && std::abs(q) < (1ll << 31) ? p * q : (ok = false, 0);
      else if (op == "/" && q) v = p / q;
      else if (op == "%" && q) v = p % q;
      else if (op == "|") v = p | q;
      else if (op == "&") v = p & q;
      else if (op == "^") v = p ^ q;
      else if (op == "<<" && q >= 0 && q < 32) v = (int32_t)((uint32_t)p << q);
      else ok = false;
      r.constant = true, r.known = ok, r.value = v;
    } else if (la.constant && lb.constant) {
      r.constant = true;
    }
    return;
  }
  const bool ea = Unwrap(a)->k == TK::Named && Unwrap(a)->def->kind == DeclKind::Enum, eb = Unwrap(b)->k == TK::Named && Unwrap(b)->def->kind == DeclKind::Enum;
  if (ea && eb) {
    if (op == "-") {
      TypeSym* t = Unwrap(a)->def;
      TypeId under = t->parts.empty() ? 0 : t->parts[0]->type;
      r.ty = under ? TypeAt(t->parts[0].s, under, t->parts[0].d) : SpecialTy(S_Int);
    } else {
      r.ty = a;
    }
    return;
  }
  if (eb && op == "-" && la.constant && la.known && !la.value) {  // 0 - e: the 0 becomes an e as well
    TypeSym* t = Unwrap(b)->def;
    TypeId under = t->parts.empty() ? 0 : t->parts[0]->type;
    return void(r.ty = under ? TypeAt(t->parts[0].s, under, t->parts[0].d) : SpecialTy(S_Int));
  }
  if (ea || eb) return void(r.ty = ea ? a : b);
  if (Sp(Unwrap(a)) == S_Bool && Sp(Unwrap(b)) == S_Bool) return void(r.ty = Sp(a) == S_Nullable ? a : b);
  if (a->k == TK::Pointer) {
    r.ty = b->k == TK::Pointer ? SpecialTy(S_Long) : a;
    return;
  }
  if (b->k == TK::Pointer) return void(r.ty = b);
  if (a->k == TK::Named && a->def->kind == DeclKind::Delegate) return void(r.ty = a);
  if (b->k == TK::Named && b->def->kind == DeclKind::Delegate) return void(r.ty = b);
  r.ty = unknown_;
}

void Binder::BindUnary(ExprId e, Res& r) {
  const Expr& x = cur_->u->exprs[e];
  r.k = Res::Value;
  const Res& l = Bind(x.a);
  TyP a = l.k == Res::Value && l.ty ? l.ty : unknown_;
  if (x.op == Op::Other) {
    if (x.b) return void(r.ty = a);  // with
    const char c = (*cur_->text)[x.span.pos];
    if (c == '^') return void(r.ty = SpecialTy(S_Index));
    Ty p;
    p.k = TK::Pointer, p.elem = a;
    r.ty = a->k == TK::Unknown ? a : Intern(p);
    return;
  }
  sv op = OperatorText(x);
  const Special s = Sp(Unwrap(a));
  const bool plain = (s >= S_Bool && s <= S_Decimal);
  if (!plain && a->k == TK::Named && a->def->kind != DeclKind::Enum) {
    std::vector<Arg> args(1);
    args[0].e = x.a;
    Res o;
    if (UserOperator(op, args, o)) return void(r.ty = o.ty);
  }
  if (x.op == Op::Not) return void(r.ty = SpecialTy(S_Bool));
  if (op == "++" || op == "--" || !plain) return void(r.ty = a);
  TyP t = LiftedNumeric(a, a, true);
  r.ty = t ? t : a;
  if (op == "-" && s == S_UInt) r.ty = Sp(a) == S_Nullable ? NullableOf(SpecialTy(S_Long)) : SpecialTy(S_Long);
  if (l.constant && (Sp(r.ty) == S_Int || Sp(r.ty) == S_Long)) {
    r.constant = true, r.known = l.known;
    r.value = op == "-" ? -l.value : op == "~" ? ~l.value : l.value;
  }
}

void Binder::BindLiteral(const Expr& x, Res& r) {
  r.k = Res::Value;
  switch (x.lit) {
    case Lit::String: {
      sv t = TextOf(x.span);
      bool u8 = t.size() > 2 && (t.ends_with("u8") || t.ends_with("U8"));
      r.ty = u8 ? SpecialOf(S_ReadOnlySpan, SpecialTy(S_Byte)) : SpecialTy(S_String);
      return;
    }
    case Lit::Char: r.ty = SpecialTy(S_Char); return;
    case Lit::Bool: r.ty = SpecialTy(S_Bool); return;
    case Lit::Null: r.k = Res::Null; return;
    case Lit::Number: break;
    default: r.k = Res::None; return;
  }
  if (x.type) return void((r.ty = SpecialTy(S_Int), r.constant = true));  // sizeof
  string t;
  for (char c : TextOf(x.span))
    if (c != '_') t += (char)tolower((unsigned char)c);
  const bool hex = t.starts_with("0x"), bin = t.starts_with("0b");
  if (!hex && !bin) {
    char last = t.empty() ? '0' : t.back();
    if (last == 'm') return void(r.ty = SpecialTy(S_Decimal));
    if (last == 'f') return void(r.ty = SpecialTy(S_Float));
    if (last == 'd' || t.find_first_of(".e") != string::npos) return void(r.ty = SpecialTy(S_Double));
  }
  bool u = false, l = false;
  while (!t.empty() && (t.back() == 'u' || t.back() == 'l')) (t.back() == 'u' ? u : l) = true, t.pop_back();
  uint64_t v = strtoull(t.c_str() + (hex || bin ? 2 : 0), nullptr, hex ? 16 : bin ? 2 : 10);
  Special s;
  if (u && l) s = S_ULong;
  else if (u) s = v <= 0xFFFFFFFFull ? S_UInt : S_ULong;
  else if (l) s = v <= INT64_MAX ? S_Long : S_ULong;
  else s = v <= INT32_MAX ? S_Int : v <= 0xFFFFFFFFull ? S_UInt : v <= INT64_MAX ? S_Long : S_ULong;
  r.ty = SpecialTy(s);
  if (s == S_Int || s == S_Long) r.constant = r.known = true, r.value = (int64_t)v;
}

// ---------------------------------------------------------------- everything
void Binder::Compute(ExprId e, Res& r) {
  const Unit& u = *cur_->u;
  const Expr& x = u.exprs[e];
  auto value = [&](TyP t) { r.k = Res::Value, r.ty = t ? t : unknown_; };
  auto list = [&](uint32_t i) { return u.lists[x.args.first + i]; };
  switch (x.kind) {
    case ExprKind::Name: BindName(e, false, r); break;
    case ExprKind::Member: BindMember(e, false, r); break;
    case ExprKind::Call: BindCall(e, r); break;
    case ExprKind::New: BindNew(e, r); break;
    case ExprKind::Index: BindIndex(e, r); break;
    case ExprKind::Literal: BindLiteral(x, r); break;
    case ExprKind::Lambda: r.k = Res::Lambda; break;
    case ExprKind::This:
    case ExprKind::Base: {
      DeclId scope = ScopeAt(x.span.pos);
      if (scope == kNone) break;
      Sym d = EnclosingDecl({cur_, scope}, true);
      if (!d) break;
      TyP self = TypeOfDecl(d)->self;
      value(x.kind == ExprKind::This ? self : BaseClass(self));
      break;
    }
    case ExprKind::Cast: value(x.type ? TypeAt(cur_, x.type, ScopeAt(x.span.pos)) : unknown_); break;
    case ExprKind::Is: value(SpecialTy(S_Bool)); break;
    case ExprKind::Await: value(AwaitType(TypeOf(x.a))); break;
    case ExprKind::Unary: BindUnary(e, r); break;
    case ExprKind::Binary: BindBinary(e, r); break;
    case ExprKind::Cond: {
      const Res &a = Bind(x.b), &b = Bind(x.c);
      const bool va = a.k == Res::Value && a.ty, vb = b.k == Res::Value && b.ty;
      if (!va && !vb) {
        if (a.k == Res::Null || b.k == Res::Null || a.k == Res::New || b.k == Res::New || a.k == Res::Default || b.k == Res::Default) break;
        value(unknown_);
        break;
      }
      if (va != vb) {
        TyP t = va ? a.ty : b.ty;
        const Res& o = va ? b : a;
        if (o.k == Res::None) value(unknown_);
        else if (o.k == Res::Null && IsValue(t) && Sp(t) != S_Nullable) r.k = Res::None, r.ty = unknown_;
        else value(t);
        break;
      }
      if (Same(a.ty, b.ty)) {
        value(a.ty);
        break;
      }
      if (!Known(a.ty) || !Known(b.ty)) {
        value(unknown_);
        break;
      }
      Tri ab = ConvE(x.b, b.ty), ba = ConvE(x.c, a.ty);
      if (ab == Tri::Yes && ba != Tri::Yes) value(b.ty);
      else if (ba == Tri::Yes && ab != Tri::Yes) value(a.ty);
      else if (ab == Tri::Yes && ba == Tri::Yes) value(a.constant && !b.constant ? b.ty : a.ty);
      else r.k = Res::Value, r.ty = unknown_;
      break;
    }
    case ExprKind::Assign: {
      const Expr& l = u.exprs[x.a];
      if (l.kind == ExprKind::Tuple) value(TypeOf(x.b));
      else value(x.op == Op::Coalesce ? Unwrap(TypeOf(x.a)) : TypeOf(x.a));
      break;
    }
    case ExprKind::Array: {
      if (x.type) {
        value(TypeAt(cur_, x.type, ScopeAt(x.span.pos)));
        if (sv t = TextOf({x.span.pos, std::min(x.span.len, 10u)}); t == "stackalloc") {
          // a span, unless it goes straight into a pointer
          TyP el = r.ty->k == TK::Array ? r.ty->elem : unknown_;
          auto it = cur_->initOf.find(e);
          bool pointer = it != cur_->initOf.end() && !u.decls[it->second].type && !cur_->parent[e];
          Ty p;
          p.k = TK::Pointer, p.elem = el;
          value(el->k == TK::Unknown ? unknown_ : pointer ? Intern(p) : SpecialOf(S_Span, el));
        }
        break;
      }
      sv t = TextOf({x.span.pos, std::min(x.span.len, 4u)});
      if (t == "from") {  // a query: what Select gives
        TyP el = x.args.count ? TypeOf(list(x.args.count - 1)) : unknown_;
        // the source is the init of the first range variable
        TyP src = nullptr;
        for (auto& [_, d] : cur_->locals) {
          const Decl& v = u.decls[d];
          if (v.span.pos < x.span.pos || v.span.pos > x.span.pos + 200 || !v.init || u.exprs[v.init].kind != ExprKind::Element) continue;
          if (v.visible.end() == x.span.end() || v.nameSpan.pos < x.span.pos + 80)
            if (!src) src = TypeOf(u.exprs[v.init].a);
        }
        const bool query = src && AsBase(src, S_IQueryable1);
        if (x.op == Op::Other)  // orderby ... select what is ordered: no call of Select
          if (auto& o = FindTypes(cur_->view, "System.Linq", query ? "IOrderedQueryable" : "IOrderedEnumerable", 1); o.size() == 1) {
            value(Named(o[0], {&el, 1}));
            break;
          }
        if (query) value(SpecialOf(S_IQueryable1, el));
        else value(el->k == TK::Unknown ? el : SpecialOf(S_IEnumerable1, el));
        break;
      }
      if (t.starts_with("[")) {
        r.k = Res::Collection;
        // where a type is wanted it has that type
        if (auto it = FrameOf(e)->target.find(e); it != FrameOf(e)->target.end() && it->second->k != TK::Unknown) r.ty = it->second;
        break;
      }
      std::vector<TyP> all;
      for (uint32_t i = 0; i < x.args.count; i++) {
        const Res& a = Bind(list(i));
        if (a.k == Res::Value) all.push_back(a.ty ? a.ty : unknown_);
        else if (a.k == Res::None) all.push_back(unknown_);
      }
      if (t.starts_with("{")) {
        TyP want = TargetType(e);
        value(want);
        break;
      }
      TyP el = nullptr;
      if (all.size() > 1) {
        // int constants take the type of what is beside them
        for (uint32_t i = 0; i < x.args.count && !el; i++) {
          const Res& a = Bind(list(i));
          if (a.k != Res::Value || !a.ty || !Known(a.ty)) continue;
          bool ok = true;
          for (uint32_t k = 0; k < x.args.count && ok; k++) ok = ConvE(list(k), a.ty) == Tri::Yes;
          if (ok) el = a.ty;
        }
      }
      if (!el) el = CommonType(all);
      value(el->k == TK::Unknown ? unknown_ : ArrayOf(el));
      break;
    }
    case ExprKind::Tuple: {
      std::vector<TyP> args;
      std::vector<sv> names;
      std::vector<Span> places;
      bool all = true, named = false;
      for (uint32_t i = 0; i < x.args.count; i++) {
        const Expr* a = &u.exprs[list(i)];
        ExprId v = list(i);
        sv n;
        Span at;
        if (a->kind == ExprKind::NamedArg) n = cur_->Str(a->name), at = a->nameSpan, v = a->a;
        else if ((a->kind == ExprKind::Name || a->kind == ExprKind::Member) && Written(*a) && !a->type) n = cur_->Str(a->name), at = a->nameSpan;
        const Res& p = Bind(v);
        if (p.k != Res::Value || !p.ty) all = false;
        args.push_back(p.k == Res::Value && p.ty ? p.ty : unknown_);
        if (std::find(names.begin(), names.end(), n) != names.end() || (n.starts_with("Item") && n.size() > 4)) n = {};
        names.push_back(n), places.push_back(at.len ? at : u.exprs[v].span);
        named |= !n.empty();
      }
      if (!all) {
        TyP want = TargetType(e);
        if (want->k == TK::Tuple) {
          value(want);
          break;
        }
        bool typeless = false;
        for (uint32_t i = 0; i < x.args.count; i++) {
          Res::K k = Bind(list(i)).k;
          typeless |= k == Res::Null || k == Res::Default || k == Res::Lambda || k == Res::New || k == Res::Methods || k == Res::Collection;
        }
        if (typeless) {
          r.k = Res::Default, r.ty = unknown_;
          break;
        }
      }
      Ty t;
      t.k = TK::Tuple, t.args = args;
      if (named) t.names = names;
      t.places = places, t.src = cur_;
      value(Intern(t));
      break;
    }
    case ExprKind::Element: value(ElementType(TypeOf(x.a))); break;
    case ExprKind::Typeof: value(SpecialTy(S_Type)); break;
    case ExprKind::Default:
      if (x.type) value(TypeAt(cur_, x.type, ScopeAt(x.span.pos)));
      else r.k = Res::Default;
      break;
    case ExprKind::Template: value(SpecialTy(S_String)); break;
    case ExprKind::DeclValue: value(LocalType({cur_, x.decl})); break;
    case ExprKind::NamedArg: r = Bind(x.a); break;
    case ExprKind::OutArg: value(LocalType({cur_, x.decl})); break;
    case ExprKind::Switch: {
      std::vector<TyP> all;
      bool none = false;
      for (uint32_t i = 0; i < x.args.count; i++) {
        const Res& a = Bind(list(i));
        if (a.k == Res::Value) all.push_back(a.ty ? a.ty : unknown_);
        else if (a.k == Res::None) none = true;
      }
      TyP t = none ? unknown_ : CommonType(all);
      if (t->k == TK::Unknown && !none && !all.empty())
        for (TyP c : all) {
          bool ok = true;
          for (uint32_t i = 0; i < x.args.count && ok; i++) ok = ConvE(list(i), c) == Tri::Yes;
          if (ok) t = c;
        }
      // null beside a value type: no type of its own
      if (t->k != TK::Unknown && IsValue(t) && Sp(t) != S_Nullable)
        for (uint32_t i = 0; i < x.args.count; i++)
          if (Bind(list(i)).k == Res::Null) t = unknown_;
      value(t);
      break;
    }
    case ExprKind::Attribute: value(TypeAt(cur_, x.type, ScopeAt(x.span.pos), N_Attribute)); {
      TyP t = r.ty;
      std::vector<MemberRef> ctors;
      ConstructorsOf(t, ctors);
      auto args = ArgsOf(x);
      if (!ctors.empty()) {
        bool fits = false;
        auto best = Overload(ctors, args, {}, fits);
        Finish(best, args, fits, r);
        r.ty = t;
      }
      break;
    }
    case ExprKind::Other: {
      sv t = TextOf({x.span.pos, std::min(x.span.len, 5u)});
      if (t == "throw") r.k = Res::Throw;
      else if (t.starts_with("from") && x.args.count == 2) {  // group a by k
        TyP v = TypeOf(list(0)), k = TypeOf(list(1)), g = SpecialTy(S_IGrouping);
        if (Known(v) && Known(k) && g->k == TK::Named) {
          TyP both[] = {k, v};
          value(SpecialOf(S_IEnumerable1, Named(g->def, both)));
        } else {
          value(unknown_);
        }
      }
      break;
    }
    default: break;
  }
  // a?.b.c is null when a is: what the whole chain gives can be null too
  if (r.k == Res::Value && r.ty && (x.kind == ExprKind::Member || x.kind == ExprKind::Call || x.kind == ExprKind::Index) && IsValue(r.ty) && Sp(r.ty) != S_Nullable) {
    ExprId p = cur_->parent[e];
    bool goesOn = false;
    if (p) {
      const Expr& o = u.exprs[p];
      goesOn = o.a == e && (o.kind == ExprKind::Member || o.kind == ExprKind::Call || o.kind == ExprKind::Index) && Written(o) | (o.kind != ExprKind::Member);
    }
    if (!goesOn)
      for (ExprId c = e; c;) {
        const Expr& o = u.exprs[c];
        if (o.kind != ExprKind::Member && o.kind != ExprKind::Call && o.kind != ExprKind::Index) break;
        if (o.kind != ExprKind::Call && ViaNull(c)) {
          if (Sp(r.ty) != S_Void) r.ty = NullableOf(r.ty);
          break;
        }
        c = o.a;
      }
  }
}

}  // namespace lang::cs
