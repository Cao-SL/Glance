// Names and the types of expressions in the file asked about (see binder.h).
#pragma optimize("s", on)
#include "binder.h"

namespace lang::java {

constexpr int kMaxNesting = 60;

namespace {
string Slashed(sv s) {
  string r(s);
  std::replace(r.begin(), r.end(), '.', '/');
  return r;
}
}  // namespace

// ---------------------------------------------------------------- variables
bool Binder::FindVariable(const Src& s, sv name, uint32_t pos, Member& out) {
  const Unit& u = *s.u;
  std::vector<DeclId> own;
  s.x->Named(name, [&](DeclId d) {
    const DeclKind k = u.decls[d].kind;
    if ((k == DeclKind::Local || k == DeclKind::Param) && u.decls[d].visible.has(pos)) own.push_back(d);
  });
  const DeclId at = DeclAt(s, pos);
  for (DeclId d = at; d != kNone; d = u.decls[d].parent) {
    // (the innermost: the one that is declared last)
    for (size_t i = own.size(); i--;)
      if (u.decls[own[i]].parent == d) {
        DeclId best = own[i];
        for (DeclId o : own)
          if (u.decls[o].parent == d && u.decls[o].nameSpan.pos > u.decls[best].nameSpan.pos) best = o;
        out = {{s.id, best}, nullptr};
        return true;
      }
    if (!IsType({s.id, d}) || (d == at && pos < u.decls[d].body.pos)) continue;
    if (const Member m = Field(Self({s.id, d}), name, &s); m.sym) return out = m, true;
  }
  std::vector<Member> v;
  StaticImports(s, name, false, v);
  if (v.empty()) return false;
  out = v[0];
  return true;
}

void Binder::StaticImports(const Src& s, sv name, bool method, std::vector<Member>& out) {
  const Unit& u = *s.u;
  for (int all = 0; all < 2 && out.empty(); all++)
    for (const Import& i : u.imports) {
      if (i.kind != ImportKind::Static || (i.name == 0) != (all == 1) || (i.name && u.Str(i.name) != name)) continue;
      const Sym t = TypeByPath(Slashed(u.Str(i.module)));
      if (!t) continue;
      if (method) {
        std::vector<Member> v;
        Methods(Self(t), name, v);
        for (auto& m : v)
          if ((!m.sym || D(m.sym).flags & F_Static) && std::find(out.begin(), out.end(), m) == out.end()) out.push_back(m);
      } else if (const Member m = Field(Self(t), name); m.sym) {
        out.push_back(m);
      }
    }
}

Ty Binder::ThisType(uint32_t pos) {
  const DeclId at = DeclAt(*cur_, pos);
  for (DeclId d = at; d != kNone; d = U().decls[d].parent)
    if (IsType({cur_->id, d}) && !(d == at && pos < U().decls[d].body.pos)) return Self({cur_->id, d});
  return unknown_;
}

Ty Binder::MatchedType(ExprId e) {
  const Expr& x = U().exprs[e];
  if (x.a) return TypeOf(x.a);
  const ExprId p = body_->parent[e];
  if (!p || U().exprs[p].kind != ExprKind::Is || depth_ > kMaxNesting) return unknown_;
  const List l = U().exprs[p].args;
  for (uint32_t k = 0; k < l.count; k++) {
    if (U().lists[l.first + k] != e) continue;
    const Ty r = TypeIn(*cur_, U().exprs[p].type);
    if (r->kind != TyKind::Class) return unknown_;
    Member f;
    uint32_t n = 0;
    Children(r->sym, [&](Sym c) {
      if (D(c).kind == DeclKind::Field && D(c).flags & F_Implicit && !(D(c).flags & F_Generator) && n++ == k) f = {c, r};
    });
    if (!f.sym) return unknown_;
    const auto& params = Params(r->sym);
    if (r->args.empty() && !params.empty()) {  // Box(var x): the type arguments come from what is matched
      depth_++;
      const Ty m = MatchedType(p);
      depth_--;
      std::vector<Ty> args(params.size(), unknown_);
      const Ty up = m->kind == TyKind::Class ? AsSuper(Self(r->sym), m->sym) : nullptr;
      if (up)
        for (size_t i = 0; i < up->args.size() && i < m->args.size(); i++)
          for (size_t q = 0; q < params.size(); q++)
            if (params[q] == up->args[i]) args[q] = m->args[i];
      f.site = ClassOf(r->sym, args);
    }
    return FieldType(f);
  }
  return unknown_;
}

Ty Binder::InitType(Sym s) {
  if (s.src != cur_->id) return unknown_;  // (elsewhere everything has its type written)
  if (auto it = inits_.find(s); it != inits_.end()) return it->second;
  const uint64_t busy = 3ull << 40 | s.decl;
  if (depth_ > kMaxNesting || !busy_.insert(busy).second) return unknown_;
  depth_++;
  const Decl& d = D(s);
  Ty t = unknown_;
  if (d.lambda) {
    const Fn& f = LambdaFn(d.lambda);
    if (d.paramIndex < f.params.size()) t = Upper(f.params[d.paramIndex]);
  } else if (d.init) {
    const Expr& x = U().exprs[d.init];
    if (x.kind == ExprKind::Element && x.type) {  // a component of a record pattern
      if (auto it = body_->records.find(x.type); it != body_->records.end()) {
        const List l = U().exprs[it->second].args;
        if (d.paramIndex < l.count) t = MatchedType(U().lists[l.first + d.paramIndex]);
      }
    } else {
      t = Upper(TypeOf(d.init));
    }
    if (t->kind == TyKind::Null) t = Object();
  }
  depth_--;
  busy_.erase(busy);
  if (!Stopped()) inits_[s] = t, Note(3, s.decl);
  return t;
}

// ---------------------------------------------------------------- names
Member Binder::EnumCaseName(ExprId e) {
  const ExprId p = body_->parent[e];
  if (!p) return {};
  const Expr& x = U().exprs[p];
  if (x.kind != ExprKind::Binary || !x.c || x.b != e || U().exprs[e].kind != ExprKind::Name) return {};
  const Ty t = TypeOf(x.c);
  if (t->kind != TyKind::Class || D(t->sym).kind != DeclKind::Enum) return {};
  const Member m = Field(t, U().Str(U().exprs[e].name));
  return m.sym && D(m.sym).kind == DeclKind::EnumMember ? m : Member{};
}

void Binder::ComputeMember(const Expr& x, ExprId e, Meaning& m) {
  (void)e;
  const Expr& l = U().exprs[x.a];
  const sv name = U().Str(x.name);
  Ty t = nullptr;
  if ((l.kind == ExprKind::Name && !l.type) || (l.kind == ExprKind::Member && l.op != Op::Other)) {
    const Meaning q = NameMeaning(x.a);
    if (q.kind == Meaning::Package) {
      if (const Sym c = TopType(q.package, name)) {
        m.kind = Meaning::Type, m.syms = {{c, nullptr}}, m.type = Raw(c);
      } else {
        m.kind = Meaning::Package, m.package = q.package + "/" + string(name);
      }
      return;
    }
    if (q.kind == Meaning::Type || q.kind == Meaning::Value) t = q.type;
    if (q.kind == Meaning::Type && t) {
      if (const Member f = Field(t, name); f.sym) {
        m.kind = Meaning::Value, m.syms = {f}, m.type = FieldType(f);
      } else if (const Ty c = MemberType(t, name)) {
        m.kind = Meaning::Type, m.syms = {{c->sym, nullptr}}, m.type = Raw(c->sym);
      }
      return;
    }
  } else {
    t = TypeOf(x.a);
  }
  if (!t) return;
  if (t->kind == TyKind::Array && name == "length") {
    m.kind = Meaning::Value, m.type = prims_[P_Int];
    return;
  }
  if (const Member f = Field(t, name); f.sym) m.kind = Meaning::Value, m.syms = {f}, m.type = FieldType(f);
}

Meaning Binder::NameMeaning(ExprId e) {
  Meaning m;
  if (!e || depth_ > kMaxNesting || Stopped()) return m;
  depth_++;
  m = ComputeName(e);
  depth_--;
  return m;
}

Meaning Binder::ComputeName(ExprId e) {
  Meaning m;
  const Unit& u = U();
  const Expr& x = u.exprs[e];
  const ExprId p = body_->parent[e];
  if (p && u.exprs[p].kind == ExprKind::Call && u.exprs[p].a == e) {
    const CallInfo& c = Call(p);
    if (c.found) m.kind = Meaning::Method, m.syms = c.all, m.type = c.type;
    return m;
  }
  const sv name = u.Str(x.name);
  switch (x.kind) {
    case ExprKind::Label: {
      cur_->x->Named(name, [&](DeclId d) {
        if (u.decls[d].kind == DeclKind::Label && u.decls[d].visible.has(x.nameSpan.pos)) m.kind = Meaning::Label, m.syms = {{{cur_->id, d}, nullptr}};
      });
      return m;
    }
    case ExprKind::NamedArg:
      if (p && u.exprs[p].kind == ExprKind::Attribute) {
        const Ty t = TypeIn(*cur_, u.exprs[p].type);
        if (t->kind == TyKind::Class) Methods(t, name, m.syms);
        std::erase_if(m.syms, [&](const Member& o) { return !SigOf(o.sym).params.empty(); });
        if (!m.syms.empty()) m.kind = Meaning::Method, m.type = SigOf(m.syms[0].sym).ret;
      }
      return m;
    case ExprKind::Member:
      if (x.op == Op::Other) {
        MethodRef(e, m.syms);
        std::erase_if(m.syms, [](const Member& o) { return !o.sym; });
        if (!m.syms.empty()) m.kind = Meaning::Method, m.type = SigOf(m.syms[0].sym).ret;
      } else {
        ComputeMember(x, e, m);
      }
      return m;
    case ExprKind::Name: break;
    default: return m;
  }
  if (x.type) {
    m.kind = Meaning::Type, m.type = TypeIn(*cur_, x.type);
    if (m.type->kind == TyKind::Class) m.syms = {{m.type->sym, nullptr}};
    return m;
  }
  if (const Member c = EnumCaseName(e); c.sym) {
    m.kind = Meaning::Value, m.syms = {c}, m.type = FieldType(c);
    return m;
  }
  const uint32_t pos = x.nameSpan.pos;
  // (what stands in front of .class, .this and .super is a type)
  const bool typeOnly = p && u.exprs[p].a == e && (u.exprs[p].kind == ExprKind::Typeof || u.exprs[p].kind == ExprKind::This);
  Member v;
  if (!typeOnly && FindVariable(*cur_, name, pos, v)) {
    m.kind = Meaning::Value, m.syms = {v}, m.type = FieldType(v);
    return m;
  }
  if (const Ty t = LookupType(*cur_, name, pos)) {
    m.kind = Meaning::Type, m.type = t;
    if (t->kind == TyKind::Class) m.type = Raw(t->sym), m.syms = {{t->sym, nullptr}};
    if (t->kind == TyKind::Var) m.syms = {{t->sym, nullptr}};
    return m;
  }
  if (p && u.exprs[p].kind == ExprKind::Member && u.exprs[p].op != Op::Other) m.kind = Meaning::Package, m.package = name;
  return m;
}

// ---------------------------------------------------------------- expressions
Ty Binder::TypeOf(ExprId e) {
  if (!e || depth_ > kMaxNesting || Stopped()) return unknown_;
  if (auto it = exprs_.find(e); it != exprs_.end()) return it->second;
  const uint64_t busy = 4ull << 40 | e;
  if (!busy_.insert(busy).second) return unknown_;
  depth_++;
  const Ty t = Compute(e);
  depth_--;
  busy_.erase(busy);
  if (depth_ < kMaxNesting / 2 || t->kind != TyKind::Unknown) exprs_[e] = t, Note(0, e);
  return t;
}

Ty Binder::Compute(ExprId e) {
  const Unit& u = U();
  const Expr& x = u.exprs[e];
  auto promote = [&](Ty a, Ty b) -> Ty {
    const Ty p = Unbox(a), q = Unbox(b);
    if (!p || !q) return unknown_;
    return prims_[std::max({p->sub, q->sub, (uint8_t)P_Int})];
  };
  switch (x.kind) {
    case ExprKind::Name:
    case ExprKind::Member: {
      if (x.kind == ExprKind::Member && x.op == Op::Other) return unknown_;
      const Meaning m = NameMeaning(e);
      return m.type && (m.kind == Meaning::Value || m.kind == Meaning::Type || m.kind == Meaning::Method) ? m.type : unknown_;
    }
    case ExprKind::Call:
    case ExprKind::New: {
      const Ty t = Call(e).type;
      if (t && t->kind != TyKind::Unknown) return t;
      if (x.kind == ExprKind::New && x.type && x.decl == kNone) return TypeIn(*cur_, x.type);
      if (x.kind == ExprKind::New && x.decl != kNone) return Raw({cur_->id, x.decl});
      return unknown_;
    }
    case ExprKind::Literal:
      switch (x.lit) {
        case Lit::String: return Known("java/lang/String");
        case Lit::Char: return prims_[P_Char];
        case Lit::Bool: return prims_[P_Boolean];
        case Lit::Null: return null_;
        case Lit::Number: {
          const sv s = u.Str(x.name);
          if (s.empty()) return prims_[P_Int];
          const bool hex = s.size() > 1 && s[0] == '0' && (s[1] | 32) == 'x';
          const char z = s.back() | 32;
          if (z == 'l') return prims_[P_Long];
          if (hex) return prims_[s.find_first_of("pP") == sv::npos ? P_Int : z == 'f' ? P_Float : P_Double];
          if (z == 'f') return prims_[P_Float];
          return prims_[z == 'd' || s.find_first_of(".eE") != sv::npos ? P_Double : P_Int];
        }
        default: return unknown_;
      }
    case ExprKind::This:
    case ExprKind::Base: {
      const Ty self = ThisType(x.nameSpan.pos);
      Ty of = self;
      if (x.a) {
        const Meaning m = NameMeaning(x.a);
        if (m.kind != Meaning::Type || m.type->kind != TyKind::Class) return unknown_;
        of = m.type;
      }
      if (x.kind == ExprKind::This) return x.a ? Self(of->sym) : of;
      if (self->kind != TyKind::Class) return unknown_;
      if (x.a && IsInterface(of->sym) && of->sym != self->sym) {
        const Ty s = AsSuper(self, of->sym);
        return s ? s : of;
      }
      for (Ty s : SupersOf(x.a ? Self(of->sym) : of))
        if (!IsInterface(s->sym)) return s;
      return Object();
    }
    case ExprKind::Cast: return TypeIn(*cur_, x.type);
    case ExprKind::Is: return prims_[P_Boolean];
    case ExprKind::Unary: {
      if (x.op == Op::Not) return prims_[P_Boolean];
      const Ty t = TypeOf(x.a);
      return x.lit == Lit::Number ? t : promote(t, t);
    }
    case ExprKind::Binary: {
      if (x.op != Op::Arith) return prims_[P_Boolean];
      const sv op = u.Str(x.name);
      const Ty a = TypeOf(x.a);
      if (op == "<<") return promote(a, a);
      const Ty b = TypeOf(x.b);
      if (op == "+" && (Is(a, "java/lang/String") || Is(b, "java/lang/String"))) return Known("java/lang/String");
      const Ty p = Unbox(a);
      if (p == prims_[P_Boolean]) return p;
      return promote(a, b);
    }
    case ExprKind::Cond:
    case ExprKind::Switch: {
      std::vector<ExprId> l;
      Leaves(e, l);
      if (l.size() == 1 && l[0] == e) return unknown_;
      std::vector<Ty> t;
      bool same = true, prim = true;
      for (ExprId y : l) {
        const Leaf k = LeafOf(y);
        if (k == L_Lambda || k == L_Ref) {
          const Ty to = Target(e);
          return to ? to : unknown_;
        }
        t.push_back(TypeOf(y));
        same &= t.back() == t[0];
        prim &= Unbox(t.back()) != nullptr;
      }
      if (same) return t[0];
      if (!prim) return Lub(t);
      // numbers: a constant takes the narrower type of the other side
      Ty r = nullptr;
      bool narrow = false;
      for (size_t i = 0; i < t.size(); i++) {
        const Ty p = Unbox(t[i]);
        if (p->sub == P_Int && u.exprs[l[i]].kind == ExprKind::Literal) {
          narrow = true;
          continue;
        }
        r = !r || r == p ? p : r == prims_[P_Boolean] || p == prims_[P_Boolean] ? unknown_ : prims_[std::max({r->sub, p->sub, (uint8_t)(r->sub + p->sub == P_Byte + P_Short ? P_Short : P_Int)})];
      }
      return r ? r : narrow ? prims_[P_Int] : unknown_;
    }
    case ExprKind::Assign: return TypeOf(x.a);
    case ExprKind::Array: {
      if (x.type) return TypeIn(*cur_, x.type);
      const Ty t = Target(e);
      return t ? t : unknown_;
    }
    case ExprKind::Index: {
      const Ty t = TypeOf(x.a);
      return t->kind == TyKind::Array ? t->args[0] : unknown_;
    }
    case ExprKind::Element: {
      if (!x.a) return unknown_;
      const Ty t = TypeOf(x.a);
      if (t->kind == TyKind::Array) return t->args[0];
      const Ty it = Known("java/lang/Iterable");
      const Ty s = it->kind == TyKind::Class ? AsSuper(t, it->sym) : nullptr;
      if (!s) return unknown_;
      return s->args.empty() ? Object() : Upper(s->args[0]);
    }
    case ExprKind::Typeof: {
      Ty t = x.type ? TypeIn(*cur_, x.type) : unknown_;
      if (!x.type && x.a) {
        const Meaning m = NameMeaning(x.a);
        if (m.kind == Meaning::Type) t = m.type;
      }
      const Ty c = Known("java/lang/Class");
      return c->kind == TyKind::Class ? ClassOf(c->sym, {Box(t)}) : c;
    }
    default: return unknown_;
  }
}

Ty Binder::Target(ExprId e) {
  if (depth_ > kMaxNesting) return nullptr;
  const Unit& u = U();
  const ExprId p = body_->parent[e];
  struct Deeper {
    int& d;
    explicit Deeper(int& x) : d(x) { d++; }
    ~Deeper() { d--; }
  } deeper(depth_);
  if (!p) {
    if (const DeclId d = body_->initOf[e]; d != kNone) {
      const Decl& x = u.decls[d];
      return x.type && x.kind != DeclKind::EnumMember && !(x.kind == DeclKind::Local && IsVal(*cur_, x.type)) ? TypeIn(*cur_, x.type) : nullptr;
    }
    if (const DeclId d = body_->returnOf[e]; d != kNone) {
      const Decl& f = u.decls[d];
      if (f.kind != DeclKind::Function) return f.type ? TypeIn(*cur_, f.type) : nullptr;
      if (auto it = body_->owner.find(d); it != body_->owner.end()) {
        const Fn& fn = LambdaFn(it->second);
        return fn.ok && fn.ret && fn.ret != prims_[P_Void] ? fn.ret : nullptr;
      }
    }
    return nullptr;
  }
  const Expr& x = u.exprs[p];
  auto element = [](Ty t) { return t && t->kind == TyKind::Array ? t->args[0] : nullptr; };
  switch (x.kind) {
    case ExprKind::Cond: return e == x.a ? prims_[P_Boolean] : Target(p);
    case ExprKind::Switch: return e == x.a ? nullptr : Target(p);
    case ExprKind::Assign: return e == x.b ? TypeOf(x.a) : nullptr;
    case ExprKind::Cast: return TypeIn(*cur_, x.type);
    case ExprKind::Array: return e == x.b ? nullptr : element(x.type ? TypeIn(*cur_, x.type) : Target(p));
    case ExprKind::NamedArg: {
      const Meaning m = NameMeaning(p);
      return m.kind == Meaning::Method ? m.type : nullptr;
    }
    case ExprKind::Call:
    case ExprKind::New: {
      if (e == x.a) return nullptr;
      const CallInfo& c = Call(p);
      for (uint32_t k = 0; k < x.args.count && k < c.params.size(); k++)
        if (u.lists[x.args.first + k] == e) return c.params[k];
      return nullptr;
    }
    default: return nullptr;
  }
}

}  // namespace lang::java
