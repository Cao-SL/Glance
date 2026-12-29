// Which method a call means, and the types its type parameters get (see binder.h).
#pragma optimize("s", on)
#include "binder.h"
#include "lexer.h"

namespace lang::java {

constexpr uint32_t kMaxWork = 20000;  // steps of inference in one question
constexpr int kMaxNesting = 60;

namespace {
struct NoneGiven {
  using List = const std::vector<Ty>*;
  List& at;
  List old;
  explicit NoneGiven(List& l) : at(l), old(std::exchange(l, nullptr)) {}
  ~NoneGiven() { at = old; }
};
}  // namespace

// ---------------------------------------------------------------- arguments
void Binder::Leaves(ExprId e, std::vector<ExprId>& out) {
  const Expr& x = U().exprs[e];
  if (x.kind == ExprKind::Cond && x.b && x.c && depth_ < kMaxNesting) {
    depth_++;
    Leaves(x.b, out), Leaves(x.c, out);
    depth_--;
  } else if (x.kind == ExprKind::Switch && x.args.count && depth_ < kMaxNesting) {
    depth_++;
    for (uint32_t k = 0; k < x.args.count; k++) Leaves(U().lists[x.args.first + k], out);
    depth_--;
  } else {
    out.push_back(e);
  }
}

Binder::Leaf Binder::LeafOf(ExprId e) {
  const Expr& x = U().exprs[e];
  if (x.kind == ExprKind::Lambda) return L_Lambda;
  if (x.kind == ExprKind::Member && x.op == Op::Other) return L_Ref;
  if (x.kind == ExprKind::Call || x.kind == ExprKind::New) return Selected(e).poly ? L_Call : L_Plain;
  return L_Plain;
}

Binder::Arg Binder::ArgOf(ExprId e) {
  Arg a;
  a.e = e;
  std::vector<ExprId> l;
  Leaves(e, l);
  // a conditional with only plain results has a type of its own
  if (l.size() == 1 || std::any_of(l.begin(), l.end(), [&](ExprId x) { return LeafOf(x) != L_Plain; })) a.leaves = std::move(l);
  else a.leaves = {e};
  return a;
}

std::vector<Binder::Arg> Binder::ArgsOf(ExprId e) {
  std::vector<Arg> r;
  const Expr& x = U().exprs[e];
  for (uint32_t k = 0; k < x.args.count; k++) r.push_back(ArgOf(U().lists[x.args.first + k]));
  return r;
}

void Binder::LambdaResults(ExprId e, std::vector<ExprId>& out) {
  const Decl& f = U().decls[U().exprs[e].decl];
  for (uint32_t k = 0; k < f.returns.count; k++) Leaves(U().lists[f.returns.first + k], out);
}

// ---------------------------------------------------------------- candidates
void Binder::Candidates(ExprId e, std::vector<Member>& out) {
  const Unit& u = U();
  const Expr& x = u.exprs[e];
  if (x.kind == ExprKind::New) {
    Ty t = nullptr;
    if (x.type) {
      t = TypeIn(*cur_, x.type);
      if (x.a && u.types[x.type].kind == TypeKind::Name) {  // outer.new Inner()
        const Ty o = TypeOf(x.a);
        if (Ty m = MemberType(o, u.Str(u.types[x.type].name))) t = WithArgs(*cur_, m, u.types[x.type]);
      }
    } else if (body_->initOf[e] != kNone) {  // the arguments of an enum constant
      const Sym c{cur_->id, body_->initOf[e]};
      if (D(c).kind == DeclKind::EnumMember) t = Self(Parent(c));
    }
    if (t) Constructors(t, out);
    return;
  }
  const Expr& f = u.exprs[x.a];
  const sv name = u.Str(f.name);
  switch (f.kind) {
    case ExprKind::Name:
      FindMethods(*cur_, name, f.nameSpan.pos, out);
      return;
    case ExprKind::This: Constructors(ThisType(f.nameSpan.pos), out); return;
    case ExprKind::Base: {
      const Ty t = ThisType(f.nameSpan.pos);
      if (t->kind != TyKind::Class) return;
      for (Ty s : SupersOf(t))
        if (!IsInterface(s->sym)) return Constructors(s, out);
      return;
    }
    case ExprKind::Member: {
      Ty t = nullptr;
      const ExprKind k = u.exprs[f.a].kind;
      if (k == ExprKind::Name || (k == ExprKind::Member && u.exprs[f.a].op != Op::Other)) {
        const Meaning m = NameMeaning(f.a);
        if (m.kind == Meaning::Type || m.kind == Meaning::Value) t = m.type;
      } else {
        t = TypeOf(f.a);
      }
      if (t) Methods(t, name, out);
      return;
    }
    default: return;
  }
}

void Binder::FindMethods(const Src& s, sv name, uint32_t pos, std::vector<Member>& out) {
  const DeclId at = DeclAt(s, pos);
  for (DeclId d = at; d != kNone; d = s.u->decls[d].parent) {
    if (!IsType({s.id, d}) || (d == at && pos < s.u->decls[d].body.pos)) continue;
    Methods(Self({s.id, d}), name, out);
    if (!out.empty()) return;
  }
  StaticImports(s, name, true, out);
}

// ---------------------------------------------------------------- does it fit
Ty Binder::ParamAt(const Member& m, const Sig& g, size_t i, bool spread) {
  const size_t n = g.params.size();
  if (!n || (i >= n && !spread)) return unknown_;
  Ty t = g.params[std::min(i, n - 1)];
  if (spread && i + 1 >= n && t->kind == TyKind::Array) t = t->args[0];
  if (given_ && given_->size() == g.tparams.size()) t = Subst(t, g.tparams, *given_);
  return m.sym && D(m.sym).flags & F_Static ? t : SubstSite(t, m.site);
}

bool Binder::Compat(Ty a, Ty b, bool boxing) {
  if (a->kind == TyKind::Unknown || b->kind == TyKind::Unknown) {
    // what is not settled yet is not a primitive in the first round
    return boxing || !(a == open_ && b->kind == TyKind::Prim);
  }
  auto widens = [](uint8_t x, uint8_t y) {
    if (x == y) return true;
    if (x < P_Byte || y < P_Byte) return false;
    return y == P_Char ? false : x == P_Char ? y >= P_Int : x < y;
  };
  if (a == prims_[P_Void]) return false;
  if (a->kind == TyKind::Prim && b->kind == TyKind::Prim) return widens(a->sub, b->sub);
  if (a->kind == TyKind::Prim) return boxing && IsSub(Box(a), b);
  if (b->kind == TyKind::Prim) {
    const Ty p = boxing ? Unbox(a) : nullptr;
    return p && widens(p->sub, b->sub);
  }
  return IsSub(a, b);
}

namespace {
// Whether the end of a block cannot be reached, from its last statement. (A Unit has no statements.)
struct Flow {
  const std::vector<Token>& t;
  uint32_t n;
  int depth = 0;
  uint32_t Match(uint32_t i) const { return i < n && t[i].aux > i ? std::min(t[i].aux, n) : n; }
  bool Kw(uint32_t i, uint8_t k) const { return i < n && t[i].kind == T_Keyword && t[i].kw == k; }
  // The statement at `i`: where it ends, and whether what comes after it is reached
  uint32_t One(uint32_t i, bool& goes) {
    goes = true;
    if (i >= n || ++depth > 200) return n;
    struct Up {
      int& d;
      ~Up() { d--; }
    } up{depth};
    if (t[i].kind == T_LBrace) {
      goes = !Block(i);
      return Match(i) + 1;
    }
    if (t[i].kind == T_Ident && t[i + 1].kind == T_Colon) return One(i + 2, goes);
    if (Kw(i, K_if)) {
      bool a = true, b = true;
      i = One(Match(i + 1) + 1, a);
      if (Kw(i, K_else)) i = One(i + 1, b);
      goes = a || b;
      return i;
    }
    if (Kw(i, K_while) || Kw(i, K_for)) {
      const uint32_t z = Match(i + 1);
      const bool always = Kw(i, K_while) ? z == i + 3 && Kw(i + 2, K_true) : z > i + 3 && t[i + 2].kind == T_Semi && t[i + 3].kind == T_Semi;
      bool in;
      const uint32_t e = One(z + 1, in);
      bool left = false;
      for (uint32_t k = z + 1; k < e; k++) left |= Kw(k, K_break);
      goes = !always || left;
      return e;
    }
    if (Kw(i, K_do)) {
      bool in;
      const uint32_t e = One(i + 1, in);
      goes = in;
      return std::min(Match(e + 1) + 2, n);
    }
    if (Kw(i, K_synchronized) && t[i + 1].kind == T_LParen) return One(Match(i + 1) + 1, goes);
    if (Kw(i, K_try)) {
      if (t[++i].kind == T_LParen) i = Match(i) + 1;
      i = One(i, goes);
      while (Kw(i, K_catch)) {
        bool c;
        i = One(Match(i + 1) + 1, c);
        goes |= c;
      }
      if (Kw(i, K_finally)) {
        bool f;
        i = One(i + 1, f);
        goes &= f;
      }
      return i;
    }
    if (Kw(i, K_throw)) goes = false;
    if (Kw(i, K_switch) && t[i + 1].kind == T_LParen && t[Match(i + 1) + 1].kind == T_LBrace) return Match(Match(i + 1) + 1) + 1;
    const bool type = Kw(i, K_class) || Kw(i, K_final) || Kw(i, K_abstract) || Kw(i, K_interface) || Kw(i, K_enum) || (t[i].kw == K_record && t[i + 1].kind == T_Ident);
    for (; i < n && t[i].kind != T_Semi; i++) {
      if (t[i].kind != T_LBrace && t[i].kind != T_LParen && t[i].kind != T_LBracket) continue;
      const bool body = t[i].kind == T_LBrace;
      i = Match(i);
      if (type && body && t[i + 1].kind != T_Semi) return i + 1;
    }
    return std::min(i + 1, n);
  }
  bool Block(uint32_t i) {
    const uint32_t end = Match(i);
    bool goes = true;
    for (i++; i < end;) {
      const uint32_t k = One(i, goes);
      i = std::max(k, i + 1);
    }
    return !goes;
  }
};
bool NeverEnds(sv body) {
  if (body.find("throw") == sv::npos && body.find("while") == sv::npos && body.find("for") == sv::npos) return false;
  Unit u;
  Interner in(u, 64);
  Lexed l;
  if (body[0] != '{' || !Lex(body, u, in, nullptr, l) || !l.count) return false;
  Flow f{l.toks, l.count};
  return f.Block(0);
}

bool IsStatement(const Expr& x) {
  return x.kind == ExprKind::Call || x.kind == ExprKind::New || x.kind == ExprKind::Assign || (x.kind == ExprKind::Unary && x.lit == Lit::Number);
}
}  // namespace

bool Binder::LambdaShape(ExprId e, Ty to, const Sig& of) {
  if (to->kind == TyKind::Unknown || to->kind == TyKind::Infer) return true;
  if (to->kind == TyKind::Var) return std::find(of.tparams.begin(), of.tparams.end(), to) != of.tparams.end();
  const Fn f = FunctionOf(to);
  if (!f.ok) return to->kind == TyKind::Class && !Complete(to);
  const Expr& x = U().exprs[e];
  if (x.kind == ExprKind::Member) {  // a method reference: one with as many parameters
    std::vector<Member> c;
    Ty left = nullptr;
    bool type = false;
    RefCandidates(e, c, left, type);
    if (c.empty()) return true;
    const size_t n = f.params.size();
    return std::any_of(c.begin(), c.end(), [&](const Member& m) {
      if (!m.sym) return true;
      const Sig& g = SigOf(m.sym);
      const size_t p = g.params.size();
      return p == n || (type && p + 1 == n) || (g.varargs && n + 1 >= p);
    });
  }
  size_t n = 0;
  Children({cur_->id, x.decl}, [&](Sym c) { n += D(c).kind == DeclKind::Param; });
  if (n != f.params.size()) return false;
  const Decl& fn = U().decls[x.decl];
  const bool isVoid = f.ret == prims_[P_Void];
  if (x.op == Op::Other) return !isVoid || !fn.returns.count || IsStatement(U().exprs[U().lists[fn.returns.first]]);
  if (isVoid) return !fn.returns.count;
  if (fn.returns.count) return true;
  // without a result: only when it cannot come to its end
  return NeverEnds(sv(*cur_->text).substr(fn.body.pos, fn.body.len));
}

bool Binder::ShapeFits(const Member& m, const std::vector<Arg>& args, bool spread) {
  static const Sig none;
  const Sig& g = m.sym ? SigOf(m.sym) : none;
  for (size_t i = 0; i < args.size(); i++)
    for (ExprId l : args[i].leaves) {
      const Leaf k = LeafOf(l);
      if ((k == L_Lambda || k == L_Ref) && !LambdaShape(l, ParamAt(m, g, i, spread), g)) return false;
    }
  return true;
}

// 0: no, 1: yes, 2: it depends on a type that is not known
int Binder::TypesFit(const Member& m, const std::vector<Arg>& args, int phase) {
  static const Sig none;
  const Sig& g = m.sym ? SigOf(m.sym) : none;
  const size_t n = g.params.size();
  if (phase == 3 ? !g.varargs || args.size() + 1 < n : args.size() != n) return 0;
  const auto* old = std::exchange(loose_, &g.tparams);
  int r = 1;
  for (size_t i = 0; i < args.size() && r; i++) {
    const Ty to = ParamAt(m, g, i, phase == 3);
    if (args[i].fixed) {
      if (!Compat(args[i].fixed, to, phase > 1)) r = 0;
      continue;
    }
    for (ExprId l : args[i].leaves) {
      const Leaf k = LeafOf(l);
      if (k == L_Lambda || k == L_Ref) continue;
      if (k == L_Plain) {
        loose_ = old;
        const Ty t = TypeOf(l);
        loose_ = &g.tparams;
        if (t->kind == TyKind::Unknown) r = 2;
        if (!Compat(t, to, phase > 1)) r = 0;
      } else {
        loose_ = old;
        const Ty t = Infer(l, nullptr, false);
        loose_ = &g.tparams;
        // (its type arguments can still turn out as they are needed)
        const Ty a = t->kind == TyKind::Class ? Erase(t) : t;
        if (t == unknown_) r = 2;
        if (!Compat(a, to, phase > 1)) r = 0;
      }
      if (!r) break;
    }
  }
  loose_ = old;
  return r;
}

Ty Binder::ResultType(ExprId l) { return LeafOf(l) == L_Call ? Infer(l, nullptr, false) : TypeOf(l); }

// What a lambda with known parameters returns, and an exact method reference, must go with the interface.
bool Binder::BodiesFit(const Member& m, const std::vector<Arg>& args, bool spread) {
  if (!m.sym) return true;
  const Sig& g = SigOf(m.sym);
  for (size_t i = 0; i < args.size(); i++) {
    const Ty to = ParamAt(m, g, i, spread);
    if (to->kind != TyKind::Class) continue;
    for (ExprId l : args[i].leaves) {
      const Leaf k = LeafOf(l);
      if (k != L_Lambda && k != L_Ref) continue;
      const Fn f = FunctionOf(to);
      if (!f.ok || f.ret == prims_[P_Void]) continue;
      if (k == L_Ref) {
        std::vector<Member> c;
        Ty left = nullptr;
        bool type = false;
        RefCandidates(l, c, left, type);
        if (c.size() == 1 && c[0].sym && D(c[0].sym).kind == DeclKind::Method && SigOf(c[0].sym).ret == prims_[P_Void]) return false;
        continue;
      }
      const Expr& x = U().exprs[l];
      Fn known = f;
      size_t p = 0;
      bool all = true;
      Children({cur_->id, x.decl}, [&](Sym c) {
        if (D(c).kind != DeclKind::Param) return;
        if (!D(c).type) all = false;
        else if (p < known.params.size()) known.params[p] = TypeIn(*cur_, D(c).type);
        p++;
      });
      if (!all) continue;
      const size_t mark = log_.size();
      known.ret = unknown_;
      fns_[l] = known, Note(2, l);
      std::vector<ExprId> res;
      LambdaResults(l, res);
      bool fits = true;
      for (ExprId r : res) {
        const Leaf rk = LeafOf(r);
        if (rk == L_Lambda || rk == L_Ref) continue;
        const Ty t = ResultType(r);
        const auto* old = std::exchange(loose_, &g.tparams);
        fits = fits && Compat(t->kind == TyKind::Class && rk == L_Call ? Erase(t) : t, f.ret, true);
        loose_ = old;
      }
      Undo(mark);
      if (!fits) return false;
    }
  }
  return true;
}

bool Binder::MoreSpecific(const Member& a, const Member& b, const std::vector<Arg>& args, bool spread) {

  const Sig &g = SigOf(a.sym), &h = SigOf(b.sym);
  const size_t n = spread ? std::max({args.size(), g.params.size(), h.params.size()}) : args.size();
  for (size_t i = 0; i < n; i++) {
    const Ty x = ParamAt(a, g, i, spread), y = ParamAt(b, h, i, spread);
    if (x == y) continue;
    const auto* old = std::exchange(loose_, &h.tparams);
    const bool sub = x->kind == TyKind::Prim || y->kind == TyKind::Prim ? x->kind == y->kind && Compat(x, y, false) : IsSub(x, y);
    loose_ = old;
    if (sub) continue;
    if (i >= args.size() || args[i].fixed) return false;
    for (ExprId l : args[i].leaves) {
      const Leaf k = LeafOf(l);
      if (k != L_Lambda && k != L_Ref) return false;
      const Fn f = FunctionOf(x), q = FunctionOf(y);
      if (!f.ok || !q.ok) return false;
      if (q.ret == prims_[P_Void]) continue;
      if (f.ret == prims_[P_Void]) return false;
      const bool fp = f.ret->kind == TyKind::Prim, qp = q.ret->kind == TyKind::Prim;
      if (fp == qp) {
        old = std::exchange(loose_, &h.tparams);
        const bool ok = fp ? Compat(f.ret, q.ret, false) : IsSub(f.ret, q.ret);
        loose_ = old;
        if (!ok) return false;
        continue;
      }
      // the one whose result needs no boxing
      bool prim = true, ref = true;
      auto see = [&](Ty t) { (t->kind == TyKind::Prim ? ref : prim) = false; };
      const size_t mark = log_.size();
      if (k == L_Lambda) {
        Fn known = f;
        known.ret = unknown_;
        fns_[l] = known, Note(2, l);
        std::vector<ExprId> res;
        LambdaResults(l, res);
        for (ExprId r : res) {
          const Leaf rk = LeafOf(r);
          if (rk == L_Lambda || rk == L_Ref) prim = false;
          else see(ResultType(r));
        }
      } else {
        see(RefResult(l, f.params, nullptr, nullptr));
      }
      Undo(mark);
      if (fp ? !prim : !ref) return false;
    }
  }
  return true;
}

void Binder::Choose(std::vector<Member>& c, const std::vector<Arg>& args, bool& spread) {
  spread = false;
  auto may = [&](const Member& m, bool varargs) {
    if (!m.sym) return args.size() == (m.site->kind == TyKind::Class ? 1u : 0u);  // valueOf(name); values(), clone()
    const Sig& g = SigOf(m.sym);
    return args.size() == g.params.size() || (varargs && g.varargs && args.size() + 1 >= g.params.size());
  };
  if (std::any_of(c.begin(), c.end(), [&](auto& m) { return Accessible(m) && may(m, true); })) std::erase_if(c, [&](auto& m) { return !Accessible(m); });
  if (c.size() > 1 && !c[0].sym) {  // values() and valueOf() of an enum that has others with these names
    const Member made = c[0];
    c.erase(c.begin());
    if (may(made, false) && std::none_of(c.begin(), c.end(), [&](auto& m) { return TypesFit(m, args, 1) == 1; })) c = {made};
  }
  std::vector<Member> v;
  for (auto& m : c)
    if (may(m, true) && ((may(m, false) && ShapeFits(m, args, false)) || (m.sym && SigOf(m.sym).varargs && ShapeFits(m, args, true)))) v.push_back(m);
  if (v.empty()) {
    for (auto& m : c)
      if (may(m, true)) v.push_back(m);
    if (v.empty()) return;
  }
  c = v;
  auto lone = [&](const Member& m) {
    if (!m.sym || !SigOf(m.sym).varargs) return false;
    return !may(m, false) || !(TypesFit(m, args, 1) || TypesFit(m, args, 2));
  };
  if (c.size() == 1) return void(spread = lone(c[0]));
  for (int phase = 1; phase <= 3; phase++) {
    std::vector<Member> fit;
    bool unsure = false;
    for (auto& m : c)
      if (const int k = TypesFit(m, args, phase)) {
        if (!ShapeFits(m, args, phase == 3)) continue;
        fit.push_back(m);
        unsure |= k == 2;
      }
    if (fit.size() > 1) {
      std::vector<Member> w;
      for (auto& m : fit)
        if (BodiesFit(m, args, phase == 3)) w.push_back(m);
      if (!w.empty()) fit = std::move(w);
    }
    if (fit.empty()) continue;
    spread = phase == 3;
    if (fit.size() > 1) {
      std::vector<Member> best;
      for (auto& m : fit)
        if (std::all_of(fit.begin(), fit.end(), [&](const Member& o) { return o == m || MoreSpecific(m, o, args, spread); })) best.push_back(m);
      if (best.size() > 1) {
        // the same parameters: one with a body, or the one with the narrowest result
        std::vector<Member> w;
        for (auto& m : best)
          if (!(D(m.sym).flags & F_Abstract) && !D(m.sym).body.empty()) w.push_back(m);
        if (!w.empty()) best = w;
        for (auto& m : best)
          if (std::all_of(best.begin(), best.end(), [&](const Member& o) {
                return o == m || IsSub(Erase(SubstSite(SigOf(m.sym).ret, m.site)), Erase(SubstSite(SigOf(o.sym).ret, o.site)));
              })) {
            best = {Member(m)};
            break;
          }
      }
      // (and so does a parameter of unknown type)
      const bool vague = std::any_of(fit.begin(), fit.end(), [&](const Member& m) {
        for (size_t i = 0; i < args.size(); i++)
          if (ParamAt(m, SigOf(m.sym), i, spread)->unknown) return true;
        return false;
      });
      if (unsure || vague) {
        // an argument of unknown type decides nothing: only when all want the same of it
        auto same = [&](size_t i) {
          const Ty t = Erase(ParamAt(fit[0], SigOf(fit[0].sym), i, spread));
          return std::all_of(fit.begin(), fit.end(), [&](const Member& m) { return Erase(ParamAt(m, SigOf(m.sym), i, spread)) == t; });
        };
        unsure = false;
        for (size_t i = 0; vague && i < args.size(); i++) unsure |= !same(i);
        for (size_t i = 0; i < args.size(); i++)
          for (ExprId l : args[i].leaves) {
            const Leaf k = LeafOf(l);
            if (k == L_Lambda || k == L_Ref) continue;
            if ((k == L_Plain ? TypeOf(l) : Infer(l, nullptr, false)) == unknown_ && !same(i)) unsure = true;
          }
      }
      if (!best.empty()) {
        std::stable_partition(fit.begin(), fit.end(), [&](const Member& m) { return m == best[0]; });
        if (!unsure && best.size() == 1) fit.resize(1);
      }
    }
    c = std::move(fit);
    return;
  }
}

CallInfo& Binder::Selected(ExprId e) {
  auto& slot = calls_[e];
  if (slot) return *slot;
  slot = std::make_unique<CallInfo>();
  Note(1, e);
  CallInfo* c = slot.get();
  if (depth_ > kMaxNesting || Stopped()) return *c;
  depth_++;
  const Expr& x = U().exprs[e];
  std::vector<Member> v;
  Candidates(e, v);
  if (!v.empty()) {
    bool spread = false;
    if (v.size() > 1 || (v[0].sym && SigOf(v[0].sym).varargs)) {
      std::vector<Ty> given;
      for (uint32_t k = 0; k < x.targs.count; k++) given.push_back(TypeIn(*cur_, U().lists[x.targs.first + k]));
      const std::vector<Arg> args = ArgsOf(e);
      const auto* old = std::exchange(given_, given.empty() ? nullptr : &given);
      Choose(v, args, spread);
      given_ = old;
    }
    c->all = std::move(v), c->m = c->all[0], c->found = true, c->spread = spread;
    if (c->m.sym) {
      const Sig& g = SigOf(c->m.sym);
      const bool diamond = x.kind == ExprKind::New && x.op == Op::Other;
      if (diamond) {
        c->poly = true;
      } else if (!x.targs.count && x.kind == ExprKind::Call && !g.tparams.empty()) {
        std::function<bool(Ty)> mentions = [&](Ty t) {
          return std::find(g.tparams.begin(), g.tparams.end(), t) != g.tparams.end() || (t->var && std::any_of(t->args.begin(), t->args.end(), mentions));
        };
        c->poly = mentions(g.ret);
      }
    }
  }
  depth_--;
  return *c;
}

// ---------------------------------------------------------------- inference
class Inference {
 public:
  struct Var {
    Ty param = nullptr, inst = nullptr;
    std::vector<Ty> eq, lo, up;
    bool poisoned = false, busy = false;
  };
  Inference(Binder& binder, const std::vector<Ty>& params, bool final) : b(binder), final_(final), base_(binder.infers_) {
    b.infers_ += (uint32_t)params.size();
    for (size_t i = 0; i < params.size(); i++) {
      TyNode n;
      n.kind = TyKind::Infer, n.index = base_ + (uint32_t)i, n.infer = true;
      open.push_back(b.Intern(std::move(n)));
      v.push_back({params[i]});
    }
    for (size_t i = 0; i < params.size(); i++) {
      if (!b.D(params[i]->sym).bases.count) continue;
      const Ty bound = b.Subst(b.BoundOf(params[i]->sym), params, open);
      if (bound->kind == TyKind::Inter) v[i].up = bound->args;
      else v[i].up = {bound};
    }
  }
  Binder& b;
  std::vector<Var> v;
  std::vector<Ty> open;

  Var* Of(Ty t) { return t->kind == TyKind::Infer && t->index >= base_ && t->index - base_ < v.size() ? &v[t->index - base_] : nullptr; }
  static bool Push(std::vector<Ty>& to, Ty t) {
    if (to.size() > 40 || std::find(to.begin(), to.end(), t) != to.end()) return false;
    to.push_back(t);
    return true;
  }
  void Poison(Ty t) {
    if (Var* x = Of(t)) x->poisoned = true;
    if (t->infer)
      for (Ty a : t->args) Poison(a);
  }

  void Sub(Ty s, Ty t, int d = 0) {  // a value of `s` goes to `t`
    if (s == t || d > 12 || t->kind == TyKind::Unknown || (!s->infer && !t->infer)) return;
    if (s->kind == TyKind::Unknown) {
      if (s != b.open_) Poison(t);
      return;
    }
    if (s->kind == TyKind::Wild) return Sub(b.Upper(s), t, d + 1);
    if (Var* x = Of(t)) {
      if (s == b.PrimOf(P_Void)) return;
      s = b.Box(s);
      if (!Push(x->lo, s)) return;
      if (Var* y = Of(s)) return void(Push(y->up, t));
      for (size_t i = 0; i < x->eq.size(); i++) Sub(s, x->eq[i], d + 1);
      for (size_t i = 0; i < x->up.size(); i++) Sub(s, x->up[i], d + 1);
      return;
    }
    if (Var* x = Of(s)) {
      if (t->kind == TyKind::Wild) t = b.Upper(t);
      if (t->kind == TyKind::Prim) {
        if (!x->eq.empty() || !x->lo.empty()) return;
        t = b.Box(t);
      }
      if (t->kind == TyKind::Unknown || !Push(x->up, t)) return;
      for (size_t i = 0; i < x->eq.size(); i++) Sub(x->eq[i], t, d + 1);
      for (size_t i = 0; i < x->lo.size(); i++) Sub(x->lo[i], t, d + 1);
      return;
    }
    switch (t->kind) {
      case TyKind::Wild:
        if (t->sub == B_Extends) Sub(s, t->args[0], d + 1);
        return;
      case TyKind::Inter:
        for (Ty x : t->args) Sub(s, x, d + 1);
        return;
      case TyKind::Array:
        if (s->kind == TyKind::Array && s->args[0]->kind != TyKind::Prim) Sub(s->args[0], t->args[0], d + 1);
        return;
      case TyKind::Class: {
        s = b.Box(s);
        const Ty p = b.AsSuper(s, t->sym);
        if (!p) return;
        if (p->args.empty()) return Poison(t);
        for (size_t i = 0; i < p->args.size() && i < t->args.size(); i++) Arg(p->args[i], t->args[i], d + 1);
        return;
      }
      default: return;
    }
  }
  void Arg(Ty s, Ty t, int d) {  // the type argument `s` where `t` is wanted
    if (t->kind != TyKind::Wild) return Eq(s, t, d);
    if (t->sub == B_Extends) {
      if (s->kind != TyKind::Wild || s->sub == B_Extends) Sub(b.Upper(s), t->args[0], d);
    } else if (t->sub == B_Super) {
      if (s->kind != TyKind::Wild) Sub(t->args[0], s, d);
      else if (s->sub == B_Super) Sub(t->args[0], s->args[0], d);
    }
  }
  void Eq(Ty s, Ty t, int d) {
    if (s == t || d > 12 || (!s->infer && !t->infer)) return;
    if (s->kind == TyKind::Unknown || t->kind == TyKind::Unknown) {
      if (s == b.Unknown() || t == b.Unknown()) Poison(s), Poison(t);
      return;
    }
    for (int k = 0; k < 2; k++, std::swap(s, t)) {
      Var* x = Of(s);
      if (!x) continue;
      if (t->kind == TyKind::Prim) return;
      if (!Push(x->eq, t)) return;
      if (Var* y = Of(t)) Push(y->eq, s);
      for (size_t i = 0; i + 1 < x->eq.size(); i++) Eq(x->eq[i], t, d + 1);
      for (size_t i = 0; i < x->lo.size(); i++) Sub(x->lo[i], t, d + 1);
      for (size_t i = 0; i < x->up.size(); i++) Sub(t, x->up[i], d + 1);
      return;
    }
    if (s->kind != t->kind || s->args.size() != t->args.size() || (s->kind == TyKind::Class && s->sym != t->sym) || s->sub != t->sub) return;
    for (size_t i = 0; i < s->args.size(); i++) Eq(s->args[i], t->args[i], d + 1);
  }

  bool Known(Ty t) {  // all in it have something to go by
    if (Var* x = Of(t)) return x->inst || !x->eq.empty() || !x->lo.empty();
    return !t->infer || std::all_of(t->args.begin(), t->args.end(), [&](Ty a) { return Known(a); });
  }
  bool Shares(Ty a, Ty c) {  // the same one in both
    if (!a->infer || !c->infer) return false;
    if (Of(a)) return a == c || std::any_of(c->args.begin(), c->args.end(), [&](Ty x) { return Shares(a, x); });
    return std::any_of(a->args.begin(), a->args.end(), [&](Ty x) { return Shares(x, c); });
  }

  Ty Resolve(Var& x) {
    if (x.inst) return x.inst;
    if (x.busy) return b.open_;
    x.busy = true;
    Ty r = nullptr, partial = nullptr;
    for (size_t i = 0; i < x.eq.size() && !r; i++) {
      const Ty t = Fill(x.eq[i], true);
      if (!t->unknown) r = t;
      else if (t->kind != TyKind::Unknown && !partial) partial = t;
    }
    if (!r && !partial && !x.poisoned) {
      std::vector<Ty> l;
      for (size_t i = 0; i < x.lo.size(); i++) {
        const Ty t = Fill(x.lo[i], true);
        if (t->kind != TyKind::Unknown && t->kind != TyKind::Null) l.push_back(t);
      }
      if (!l.empty()) {
        r = b.Lub(l);
        if (r->kind == TyKind::Unknown) r = nullptr;
      }
    }
    if (!r) r = partial;
    if (!r && !x.poisoned) {
      std::vector<Ty> u;
      for (size_t i = 0; i < x.up.size(); i++) {
        const Ty t = Fill(x.up[i], true);
        if (t->kind == TyKind::Unknown) continue;
        const Ty c = t->unknown ? b.Erase(t) : t;
        if (std::any_of(u.begin(), u.end(), [&](Ty o) { return b.IsSub(o, c); })) continue;
        std::erase_if(u, [&](Ty o) { return b.IsSub(c, o); });
        u.push_back(c);
      }
      // (only its own bound: nothing is known about it yet)
      const bool own = x.up.size() <= (size_t)b.D(x.param->sym).bases.count;
      if (!u.empty() && (final_ || !own)) r = b.InterOf(u);
      else if (final_ && x.lo.empty()) r = b.Object();
      else if (final_ && !x.lo.empty()) r = b.Object();
    }
    if (!r) r = x.poisoned ? b.Unknown() : b.open_;
    x.busy = false;
    if (r != b.open_) x.inst = r;
    return r;
  }
  Ty Fill(Ty t, bool resolve) {
    if (!t->infer) return t;
    if (Var* x = Of(t)) {
      if (x->inst) return x->inst;
      if (resolve) return Resolve(*x);
      for (Ty e : x->eq)
        if (!e->infer && !e->unknown) return e;
      return b.open_;
    }
    if (t->kind == TyKind::Infer) return b.open_;
    std::vector<Ty> a = t->args;
    for (Ty& y : a) y = Fill(y, resolve);
    if (t->kind == TyKind::Array) return b.ArrayOf(a[0]);
    if (t->kind == TyKind::Wild) return a[0]->kind == TyKind::Unknown ? a[0] : b.WildOf(t->sub, a[0]);
    if (t->kind == TyKind::Inter) return b.InterOf(std::move(a));
    return b.ClassOf(t->sym, std::move(a));
  }

  // What is known already of the type something must have; of one that is to be found out, its bound.
  Ty Want(Ty t) {
    if (Var* x = Of(t); x && !x->inst && x->eq.empty() && x->lo.empty())
      for (Ty u : x->up)
        if (Known(u) && u->kind == TyKind::Class) return Fill(u, u->infer && std::none_of(u->args.begin(), u->args.end(), [&](Ty a) { return a == t; }));
    return Fill(t, false);
  }

  // A leaf of an argument against the type it goes to
  void Reduce(ExprId l, Ty to, int depth = 0) {
    if (depth > 20) return;
    const Binder::Leaf k = b.LeafOf(l);
    if (k == Binder::L_Plain) return Sub(b.TypeOf(l), to);
    if (k == Binder::L_Call) return Sub(b.Infer(l, Want(to), false), to);
    if (to->kind != TyKind::Class) return;
    Fn f = b.FunctionOf(to);
    if (!f.ok) return;
    const Ty isVoid = b.PrimOf(P_Void);
    if (k == Binder::L_Ref) {
      std::vector<Member> c;
      Ty left = nullptr;
      bool type = false;
      b.RefCandidates(l, c, left, type);
      if (c.size() == 1 && c[0].sym) {  // exact: its parameters say something
        const Binder::Sig& g = b.SigOf(c[0].sym);
        const size_t n = f.params.size(), shift = type && g.params.size() + 1 == n ? 1 : 0;
        if (shift && left) Sub(f.params[0], left->args.empty() ? b.Erase(left) : left);
        if (g.params.size() + shift == n && !g.varargs)
          for (size_t i = shift; i < n; i++) {
            const Ty p = b.ParamAt(c[0], g, i - shift, false);
            if (!p->var) Sub(f.params[i], p);
          }
      }
      for (Ty& p : f.params) p = b.Upper(Fill(p, true));
      if (f.ret == isVoid || !f.ret->infer) return;
      Sub(b.RefResult(l, f.params, Want(f.ret), nullptr), f.ret);
      return;
    }
    const DeclId fn = b.U().exprs[l].decl;
    size_t i = 0;
    b.Children({b.cur_->id, fn}, [&](Sym c) {
      const Decl& d = b.D(c);
      if (d.kind != DeclKind::Param || i >= f.params.size()) return;
      if (d.type) {
        const Ty t = b.TypeIn(*b.cur_, d.type);
        Eq(t, f.params[i], 0);
        f.params[i] = t;
      }
      i++;
    });
    bool sure = true;
    for (Ty& p : f.params) {
      p = b.Upper(Fill(p, true));
      sure &= !p->unknown;
    }
    if (f.ret == isVoid || !f.ret->infer) return;
    const Ty ret = f.ret;
    const size_t mark = b.log_.size();
    f.ret = Fill(ret, false);
    b.fns_[l] = f, b.Note(2, l);
    std::vector<ExprId> res;
    b.LambdaResults(l, res);
    for (ExprId r : res) {
      sure &= b.LeafOf(r) == Binder::L_Plain;
      Reduce(r, ret, depth + 1);
    }
    if (!sure) b.Undo(mark);
  }

 private:
  bool final_;
  uint32_t base_;
};

Binder::Result Binder::Solve(const Member& m, const std::vector<Arg>& args, const std::vector<Ty>& given, bool diamond, bool spread, Ty target, bool commit) {
  Result r{unknown_, {}, {}};
  if (!m.sym) return r;
  const NoneGiven none(given_);
  const Sig& g = SigOf(m.sym);
  const bool isStatic = (D(m.sym).flags & F_Static) != 0;
  const bool ctor = D(m.sym).kind != DeclKind::Method;
  const Ty site = m.site;
  std::vector<Ty> P = g.tparams;
  Member seen = m;
  if (diamond) {
    const Sym cls = ctor && D(m.sym).kind == DeclKind::Constructor ? Parent(m.sym) : m.sym;
    const auto& all = Params(cls);
    P.insert(P.begin(), all.begin(), all.end());
    seen.site = Self(cls);
  }
  Ty ret = ctor ? seen.site : isStatic ? g.ret : SubstSite(g.ret, seen.site);
  for (size_t i = 0; i < args.size(); i++) r.params.push_back(ParamAt(seen, g, i, spread));
  if (P.empty() || (!site->args.size() && !diamond && !isStatic && !ctor && !Params(site->sym).empty())) {  // nothing to find out (or a raw type)
    r.type = ret;
    if (commit)
      for (size_t i = 0; i < args.size(); i++)
        for (ExprId l : args[i].leaves) Commit(l, r.params[i]);
    return r;
  }
  if (++work_ > kMaxWork || depth_ > kMaxNesting || Stopped()) return r;
  depth_++;
  Inference q(*this, P, commit);
  std::vector<Ty> to;
  for (Ty t : r.params) to.push_back(Subst(t, P, q.open));
  const Ty openRet = Subst(ret, P, q.open);
  if (!given.empty() && given.size() == P.size()) {
    for (size_t i = 0; i < P.size(); i++) q.v[i].inst = given[i];
  } else {
    struct Later {
      ExprId leaf;
      Ty to, in, out;  // what a function takes and gives
    };
    std::vector<Later> later;
    for (size_t i = 0; i < args.size(); i++) {
      if (args[i].fixed) {
        q.Sub(args[i].fixed, to[i]);
        continue;
      }
      if (!to[i]->infer) continue;
      for (ExprId l : args[i].leaves) {
        const Leaf k = LeafOf(l);
        if (k == L_Plain) {
          q.Reduce(l, to[i]);
          continue;
        }
        Later x{l, to[i], nullptr, nullptr};
        if (k != L_Call) {
          const Fn f = FunctionOf(to[i]);
          if (!f.ok) continue;
          TyNode n;  // (only to hold them together)
          n.kind = TyKind::Inter, n.args = f.params;
          x.in = f.params.empty() ? prims_[P_Void] : Intern(std::move(n));
          x.out = f.ret;
          if (k == L_Lambda) {  // parameters with types say something from the start
            size_t p = 0;
            Children({cur_->id, U().exprs[l].decl}, [&](Sym c) {
              if (D(c).kind != DeclKind::Param) return;
              if (D(c).type && p < f.params.size()) q.Eq(TypeIn(*cur_, D(c).type), f.params[p], 0);
              p++;
            });
          }
        }
        later.push_back(x);
      }
    }
    if (target && target->kind != TyKind::Unknown && openRet->infer && target != prims_[P_Void]) q.Sub(openRet, target);
    while (!later.empty()) {
      size_t best = 0;
      for (size_t i = 0; i < later.size(); i++) {
        const Ty in = later[i].in;
        if (!in || q.Known(in) ||
            std::none_of(later.begin(), later.end(), [&](const Later& o) { return &o != &later[i] && q.Shares(in, o.out ? o.out : o.to); })) {
          best = i;
          break;
        }
      }
      const Later x = later[best];
      later.erase(later.begin() + (ptrdiff_t)best);
      q.Reduce(x.leaf, x.to);
    }
  }
  for (auto& x : q.v) r.sol.push_back(q.Resolve(x));
  for (size_t i = 0; i < args.size(); i++) r.params[i] = q.Fill(to[i], true);
  r.type = q.Fill(openRet, true);
  depth_--;
  if (commit)
    for (size_t i = 0; i < args.size(); i++)
      for (ExprId l : args[i].leaves) Commit(l, r.params[i]);
  return r;
}

void Binder::Commit(ExprId l, Ty target) {
  switch (LeafOf(l)) {
    case L_Plain: return;
    case L_Call: Infer(l, target, true); return;
    default: {
      Fn f = FunctionOf(target);
      if (U().exprs[l].kind == ExprKind::Lambda) {
        size_t i = 0;
        Children({cur_->id, U().exprs[l].decl}, [&](Sym c) {
          if (D(c).kind != DeclKind::Param) return;
          if (i >= f.params.size()) f.params.push_back(unknown_);
          if (D(c).type) f.params[i] = TypeIn(*cur_, D(c).type);
          i++;
        });
      }
      for (Ty& p : f.params) p = Upper(p);
      fns_[l] = f, Note(2, l);
    }
  }
}

Ty Binder::Infer(ExprId e, Ty target, bool commit) {
  CallInfo& c = Selected(e);
  if (!c.found || depth_ > kMaxNesting) {
    if (commit) c.done = true, c.type = unknown_;
    return unknown_;
  }
  const Unit& u = U();
  const Expr& x = u.exprs[e];
  if (!c.m.sym) {  // values(), valueOf(), an array's clone()
    if (commit) c.done = true;
    return c.type = c.m.site;
  }
  std::vector<Ty> given;
  for (uint32_t k = 0; k < x.targs.count; k++) given.push_back(TypeIn(*cur_, u.lists[x.targs.first + k]));
  const bool isNew = x.kind == ExprKind::New;
  Result r = Solve(c.m, ArgsOf(e), given, isNew && x.op == Op::Other, c.spread, target, commit);
  if (!isNew && NameOf(c.m.sym) == "getClass" && !x.args.count && Is(c.m.site, "java/lang/Object")) {
    const Expr& f = u.exprs[x.a];
    const Ty of = f.kind == ExprKind::Member ? TypeOf(f.a) : ThisType(f.nameSpan.pos), cls = Known("java/lang/Class");
    if (cls->kind == TyKind::Class && of->kind != TyKind::Unknown) r.type = ClassOf(cls->sym, {WildOf(B_Extends, Erase(of))});
  }
  if (isNew && x.decl != kNone) {  // the class itself; what it extends is in `sol`
    if (r.type->kind == TyKind::Class && x.op == Op::Other) r.sol = r.type->args;
    r.type = Raw({cur_->id, x.decl});
  }
  r.type = Upper(r.type);
  if (commit) c.params = std::move(r.params), c.sol = std::move(r.sol), c.type = r.type, c.done = true;
  return r.type;
}

const CallInfo& Binder::Call(ExprId e) {
  CallInfo& c = Selected(e);
  if (c.done || depth_ > kMaxNesting) return c;
  const uint64_t busy = 1ull << 40 | e;
  if (!busy_.insert(busy).second) return c;
  depth_++;
  Ty target = nullptr;
  if (c.poly) {
    // an argument gets its types from the call it is in
    ExprId k = e, p = body_->parent[e];
    while (p && ((U().exprs[p].kind == ExprKind::Cond && U().exprs[p].a != k) || (U().exprs[p].kind == ExprKind::Switch && U().exprs[p].a != k))) k = p, p = body_->parent[p];
    const Expr* q = p ? &U().exprs[p] : nullptr;
    if (q && (q->kind == ExprKind::Call || q->kind == ExprKind::New) && q->a != k) Call(p);
    if (!c.done) target = Target(e);
  }
  if (!c.done) Infer(e, target, true);
  depth_--;
  busy_.erase(busy);
  return c;
}

void Binder::Settle(uint32_t pos) {
  std::vector<ExprId> l;
  for (DeclId d = DeclAt(*cur_, pos); d != kNone; d = U().decls[d].parent)
    if (U().decls[d].kind == DeclKind::Function)
      if (auto it = body_->owner.find(d); it != body_->owner.end()) l.push_back(it->second);
  for (size_t i = l.size(); i--;) LambdaFn(l[i]);
}

const Fn& Binder::LambdaFn(ExprId e) {
  static const Fn none;
  if (auto it = fns_.find(e); it != fns_.end()) return it->second;
  const uint64_t busy = 2ull << 40 | e;
  if (depth_ > kMaxNesting || !busy_.insert(busy).second) return none;
  depth_++;
  const Ty t = Target(e);
  depth_--;
  busy_.erase(busy);
  if (auto it = fns_.find(e); it != fns_.end()) return it->second;
  Commit(e, t ? t : unknown_);
  return fns_[e];
}

// ---------------------------------------------------------------- method references
void Binder::RefCandidates(ExprId e, std::vector<Member>& out, Ty& left, bool& type) {
  const Unit& u = U();
  const Expr& x = u.exprs[e];
  const Expr& l = u.exprs[x.a];
  const sv name = u.Str(x.name);
  type = false;
  if (l.type && l.kind == ExprKind::Name) {
    left = TypeIn(*cur_, l.type), type = true;
  } else if (l.kind == ExprKind::Name || (l.kind == ExprKind::Member && l.op != Op::Other)) {
    const Meaning m = NameMeaning(x.a);
    if (m.kind == Meaning::Type) type = true;
    if (m.kind == Meaning::Type || m.kind == Meaning::Value) left = m.type;
  } else {
    left = TypeOf(x.a);
  }
  if (!left) return;
  if (name == "new") {
    if (left->kind == TyKind::Array) out.push_back({{}, left});
    else Constructors(left, out);
    return;
  }
  Methods(left, name, out);
}

Ty Binder::RefResult(ExprId e, const std::vector<Ty>& params, Ty target, std::vector<Member>* chosen) {
  const NoneGiven none(given_);
  std::vector<Member> c;
  Ty left = nullptr;
  bool type = false;
  RefCandidates(e, c, left, type);
  if (c.empty()) return unknown_;
  const bool isNew = U().Str(U().exprs[e].name) == "new";
  if (!c[0].sym) {
    if (chosen) *chosen = c;
    return c[0].site;
  }
  std::vector<Arg> args(params.size()), rest;
  for (size_t i = 0; i < params.size(); i++) args[i].fixed = params[i];
  std::vector<Member> best;
  bool spread = false;
  const std::vector<Arg>* used = &args;
  auto fits = [&](std::vector<Member> v, const std::vector<Arg>& a, bool isStatic, bool& sp) {
    Choose(v, a, sp);
    // (what is left without fitting at all does not count when there is another way to read it)
    std::erase_if(v, [&](const Member& m) { return !isNew && type && ((D(m.sym).flags & F_Static) != 0) != isStatic; });
    std::erase_if(v, [&](const Member& m) { return !TypesFit(m, a, 1) && !TypesFit(m, a, 2) && !TypesFit(m, a, 3); });
    return v;
  };
  if (type && !isNew && !params.empty()) {  // String::length: the first is what it is called on
    rest.assign(args.begin() + 1, args.end());
    bool s2 = false;
    std::vector<Member> stat = fits(c, args, true, spread);
    std::vector<Member> v = c;
    if (left->args.empty() && left->kind == TyKind::Class && !Params(left->sym).empty())
      if (const Ty as = AsSuper(params[0], left->sym)) {
        v.clear();
        Methods(as, U().Str(U().exprs[e].name), v);
      }
    std::vector<Member> inst = fits(v, rest, false, s2);
    if (!inst.empty() && (stat.empty() || (spread && !s2))) best = inst, used = &rest, spread = s2;
    else best = stat;
    if (!inst.empty() && !stat.empty() && inst.size() + stat.size() > 2) best.insert(best.end(), inst.begin(), inst.end());
  } else {
    best = fits(c, args, true, spread);
  }
  if (best.empty()) {
    if (chosen) *chosen = c;
    if (c.size() > 1) return unknown_;
    return Upper(isNew ? c[0].site : SubstSite(SigOf(c[0].sym).ret, c[0].site));
  }
  if (chosen) *chosen = best;
  const Member m = best[0];
  std::vector<Ty> given;
  const List targs = U().exprs[e].targs;
  for (uint32_t k = 0; k < targs.count; k++) given.push_back(TypeIn(*cur_, U().lists[targs.first + k]));
  const bool diamond = isNew && left->kind == TyKind::Class && left->args.empty() && !Params(left->sym).empty();
  return Upper(Solve(m, *used, given, diamond, spread, target, false).type);
}

void Binder::MethodRef(ExprId e, std::vector<Member>& out) {
  const Fn f = LambdaFn(e);
  if (f.ok) {
    RefResult(e, f.params, nullptr, &out);
    return;
  }
  Ty left = nullptr;
  bool type = false;
  RefCandidates(e, out, left, type);
}

void Binder::Undo(size_t mark) {
  while (log_.size() > mark) {
    const auto [t, k] = log_.back();
    log_.pop_back();
    if (t == 0) exprs_.erase(k);
    if (t == 1) calls_.erase(k);  // (nobody works on it any more: it was begun and finished since the mark)
    if (t == 2) fns_.erase(k);
    if (t == 3) inits_.erase({cur_->id, k});
  }
}

}  // namespace lang::java
