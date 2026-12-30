// Rust: the questions of the editor (sema.h). Every one makes a Check (check.h), finds the identifier it is about and
// follows it.
#pragma optimize("s", on)
#include "check.h"

namespace lang::rust {
using sv = std::string_view;
namespace {

struct Answer {
  Items items;
  T type = nullptr;
  bool sure = true;
};

const Ref* RefAt(const Unit& u, uint32_t pos) {
  auto it = std::upper_bound(u.refs.begin(), u.refs.end(), pos, [](uint32_t p, const Ref& r) { return p < r.span.pos; });
  if (it == u.refs.begin()) return nullptr;
  --it;
  return pos <= it->span.end() ? &*it : nullptr;
}

void Add(Items& v, const Item& i) {
  if (i && i.k != Item::Use && i.k != Item::Made && std::find(v.begin(), v.end(), i) == v.end()) v.push_back(i);
}

class Asker {
 public:
  Asker(const Workspace& ws, FileId f, const std::atomic<bool>* cancel) : c(ws, f, cancel), ok(ws.FrontendOf(f) == RustFrontend() && c.Ready()) {}
  Asker(const Workspace& ws, const Check::Call& call, const std::atomic<bool>* cancel) : c(ws, call, cancel), ok(c.Ready()) {}
  Check c;
  const bool ok;
  std::vector<TypeId> holder;  // of a Named type: the type it is an argument of

  // On the name of a lifetime
  Item Lifetime(sv name, uint32_t pos) {
    const DeclId at = c.ScopeAt(c.B(), pos);
    for (Item i = at == kNone ? Item() : Item{Item::Decl, c.body(), at}; i; i = c.Up(i)) {
      const Info& in = *c.File(i.f);
      const auto [b, e] = in.Kids(i.d);
      for (auto k = b; k != e; ++k)
        if (const Decl& x = in.u->decls[*k]; x.kind == DeclKind::TypeParam && x.flags & F_Lifetime && in.S(x.name) == name) return {Item::Decl, i.f, *k};
    }
    return {};
  }

  void OfType(TypeId id, Answer& a) {
    const Info& in = c.B();
    const Unit& u = *in.u;
    const Type& t = u.types[id];
    const sv name = in.S(t.name);
    if (name.starts_with("'")) return Add(a.items, Lifetime(name, t.span.pos));
    const Item scope = ScopeOf(t.span.pos);
    if (t.kind == TypeKind::Named) {
      if (holder.empty()) {
        holder.assign(u.types.size(), 0);
        for (TypeId k = 1; k < u.types.size(); k++)
          if (u.types[k].kind == TypeKind::Name || u.types[k].kind == TypeKind::Qualified)
            for (uint32_t j = 0; j < u.types[k].args.count; j++) holder[u.lists[u.types[k].args.first + j]] = k;
      }
      Bound b;
      if (!holder[id] || !c.LowerBound(c.body(), holder[id], scope, b)) return;
      std::vector<Bound> all{b};
      c.Supers(all, nullptr);
      for (auto& x : all)
        if (const Item m = c.Child(x.trait, name, N_Type)) return Add(a.items, m);
      return;
    }
    Found f;
    Path p = c.PathOfType(u, id);
    p.prefix = Follows(t.nameSpan.end());
    if (c.Resolve(p, scope, N_Type, t.span.pos, f)) {
      for (auto& i : f.items) Add(a.items, i.k == Item::Made ? HeadItem(c.TypeOfItem(i, nullptr)) : i);
      a.type = f.type;
      if (f.type && a.items.empty()) Add(a.items, name == "Self" ? SelfItem(f.type, scope) : HeadItem(f.type));
    }
    const bool derive = InBases(id);
    if (a.items.empty() || derive) {
      Found m;
      if (c.Resolve(p, scope, N_Macro, t.span.pos, m))
        for (auto& i : m.items) Add(a.items, i);
    }
    if (a.items.empty()) {
      Found v;
      if (c.Resolve(p, scope, N_Value, t.span.pos, v))
        for (auto& i : v.items) Add(a.items, i);
    }
  }

  // A derive of a struct or enum
  bool InBases(TypeId id) {
    const Unit& u = *c.B().u;
    auto it = std::upper_bound(u.decls.begin(), u.decls.end(), u.types[id].span.pos, [](uint32_t p, const Decl& d) { return p < d.span.pos; });
    for (int n = 0; it != u.decls.begin() && n < 3; n++) {
      const Decl& d = *--it;
      if (d.kind != DeclKind::Struct && d.kind != DeclKind::Enum) continue;
      for (uint32_t k = 0; k < d.bases.count; k++)
        if (u.lists[d.bases.first + k] == id) return true;
      return false;
    }
    return false;
  }

  bool Follows(uint32_t pos) const { return sv(*c.B().text).substr(pos, 2) == "::"; }

  // Self that is no struct or enum: the impl
  Item SelfItem(T t, const Item& scope) {
    t = c.Shallow(t);
    if (t && (t->k == TK::Adt || t->k == TK::Param)) return t->def;
    for (Item i = scope.d == kNone ? Item() : scope; i; i = c.Up(i))
      if (IsImpl(c.D(i))) return i;
    return {};
  }

  Item HeadItem(T t) {
    t = c.Shallow(t);
    for (int n = 0; t && (t->k == TK::Ref || t->k == TK::Ptr || t->k == TK::Slice || t->k == TK::Array) && n < 8; n++) t = c.Shallow(t->a);
    if (!t) return {};
    if (t->k == TK::Adt || t->k == TK::Param) return t->def;
    if ((t->k == TK::Dyn || t->k == TK::Opaque) && !t->bounds.empty()) return t->bounds[0].trait;
    if (t->k == TK::Proj) return c.Child(t->def, t->s, N_Type);
    if (t->k == TK::FnDef) return t->def;
    return {};
  }

  Item ScopeOf(uint32_t pos) {
    const Item s = c.ScopeItem(pos);
    c.env_ = s;
    return s;
  }

  void OfExpr(ExprId id, Answer& a, bool types) {
    const Info& in = c.B();
    const Unit& u = *in.u;
    const Expr& x = u.exprs[id];
    const Item scope = ScopeOf(x.nameSpan.pos);
    const ExprId up = in.parent[id];
    if (x.kind == ExprKind::Label) {
      Add(a.items, c.LocalAt(in.S(x.name), x.nameSpan.pos));
      return;
    }
    if (x.kind == ExprKind::Name && x.op == kBind) {
      for (DeclId d = (DeclId)(std::upper_bound(u.decls.begin(), u.decls.end(), x.span.pos, [](uint32_t p, const Decl& y) { return p < y.span.pos; }) - u.decls.begin()), n = 0; d-- && n < 200; n++)
        if (u.decls[d].kind == DeclKind::Local && u.decls[d].name == x.name) return Add(a.items, {Item::Decl, c.body(), d});
      return;
    }
    if (x.kind == ExprKind::NamedArg) {
      const Item f = c.FieldNamed(id);
      Add(a.items, f);
      const Expr& v = u.exprs[x.a];
      if (v.kind == ExprKind::Name && v.nameSpan.pos == x.nameSpan.pos) {
        Found r;
        if (c.PathValue(x.a, r, nullptr))
          for (auto& i : r.items) Add(a.items, i);
      }
      if (types && x.a) a.type = c.Closed(x.a);
      return;
    }
    if (x.kind == ExprKind::Member && x.op == Op::None) {
      if (up && u.exprs[up].kind == ExprKind::Call && u.exprs[up].op != kMacro && u.exprs[up].a == id) {
        Callee m;
        if (c.MethodOf(up, m)) {
          if (const DeclId tr = c.D(m.fn).parent; tr != kNone && c.Is({Item::Decl, m.fn.f, tr}, DeclKind::Interface)) {
            std::vector<DeclId> ps;
            if (c.TypeChildren({Item::Decl, m.fn.f, tr}, ps)) c.Closed(up);  // (the arguments say which impl)
          }
          if (m.others.empty()) Add(a.items, c.InImpl(m.fn, c.Deep(m.self), &m.sub));
          for (auto& i : m.others) Add(a.items, i);
          a.sure = m.sure;
          if (types) a.type = c.Closed(up);
          if (!a.items.empty()) return;
        }
      }
      T t = c.TypeOf(x.a);
      c.TypeOf(id);
      t = c.Shallow(c.TypeOf(x.a));
      const string name = in.S(x.name);
      Add(a.items, c.FieldOf(t, name.substr(0, name.find('.')), nullptr));
      if (types) a.type = c.Closed(id);
      return;
    }
    if (x.kind == ExprKind::Member && x.op == kBind) {
      const Expr& v = u.exprs[x.a];
      if (v.kind == ExprKind::Cast) Add(a.items, c.Part(c.Shape(v.type, nullptr), in.S(x.name)));
      if (types) a.type = c.Closed(id);
      return;
    }
    Path p = c.PathOfExpr(u, id);
    p.prefix = Follows(x.nameSpan.end());
    const bool prefix = up && u.exprs[up].kind == ExprKind::Member && u.exprs[up].op == kPath && u.exprs[up].a == id;
    const bool macro = up && u.exprs[up].kind == ExprKind::Call && u.exprs[up].op == kMacro && u.exprs[up].a == id;
    Found f;
    if (macro || prefix) {
      if (c.Resolve(p, scope, macro ? N_Macro : N_Type, x.nameSpan.pos, f))
        for (auto& i : f.items) Add(a.items, i.k == Item::Made ? HeadItem(c.TypeOfItem(i, nullptr)) : i);
      a.type = f.type;
      if (f.type && a.items.empty()) Add(a.items, in.S(x.name) == "Self" ? SelfItem(f.type, scope) : HeadItem(f.type));
      return;
    }
    if (c.PathValue(id, f, nullptr)) {
      if (f.items.size() == 1 && f.self) {
        const Item m = f.items[0];
        const DeclId parent = m.k == Item::Decl && m.d != kNone ? c.D(m).parent : kNone;
        if (parent != kNone && c.Is({Item::Decl, m.f, parent}, DeclKind::Interface)) {
          // T::f of a trait: the impl, when what it is for is known
          const T t = c.Closed(up && u.exprs[up].kind == ExprKind::Call && u.exprs[up].a == id ? up : id);
          (void)t;
          const T fn = c.Shallow(c.TypeOf(id));
          if (fn && fn->k == TK::FnDef) {
            Subst s = fn->sub;
            Add(a.items, c.InImpl(m, c.Deep(s.Get({Item::Decl, m.f, parent})), &s));
          }
        }
      }
      if (a.items.empty())
        for (auto& i : f.items) Add(a.items, i);
      if (types) a.type = c.Closed(id);
      return;
    }
    if (p.segs.size() > 1) {
      for (uint8_t ns : {N_Type, N_Macro}) {
        Found g;
        if (c.Resolve(p, scope, ns, x.nameSpan.pos, g))
          for (auto& i : g.items) Add(a.items, i);
        if (!a.items.empty()) return;
      }
    } else if (p.loose) {
      Items v;
      c.Visible(scope, in.S(x.name), N_Type, x.nameSpan.pos, v);
      for (auto& i : v)
        if (i.k == Item::Decl && i.d != kNone && c.D(i).kind == DeclKind::TypeParam) Add(a.items, i);
    }
  }

  Answer Look(const Ref& r, bool types) {
    Answer a;
    const Info& in = c.B();
    const Unit& u = *in.u;
    switch (r.kind) {
      case RefKind::Decl: {
        const Decl& d = u.decls[r.id];
        ScopeOf(r.span.pos);
        const Item i{Item::Decl, c.body(), r.id};
        Add(a.items, IsMod(d) ? c.ModuleFile(i) : i);
        if (types && (d.kind == DeclKind::Local || d.kind == DeclKind::Param)) {
          a.type = c.TypeOfLocal(r.id);
          c.Work();
          if (!c.Shallow(a.type) || c.Vague(a.type)) {
            c.Settle(r.span.pos);
            if (!a.type) a.type = c.TypeOfLocal(r.id);
          }
          a.type = c.Deep(a.type);
        } else if (types && d.type && (d.kind == DeclKind::Field || d.kind == DeclKind::Variable)) {
          a.type = c.Lower(c.body(), d.type, {Item::Decl, c.body(), d.kind == DeclKind::Field && d.parent != kNone ? d.parent : r.id});
        }
        break;
      }
      case RefKind::Import: {
        const Import& m = u.imports[r.id];
        const Item scope{Item::Decl, c.body(), m.scope};
        for (uint8_t ns : {N_Type, N_Value, N_Macro}) {
          Items v;
          c.UseTarget(c.body(), r.id, ns, v);
          for (auto& i : v) Add(a.items, i);
        }
        break;
      }
      case RefKind::Type: OfType(r.id, a); break;
      case RefKind::Expr: OfExpr(r.id, a, types); break;
    }
    return a;
  }

  // ---- operators, ? and .await: they have no Ref
  struct Oper {
    ExprId e = 0;
    Span at;
  };
  Oper OperAt(uint32_t pos) const {
    const Unit& u = *c.B().u;
    const sv text = *c.B().text;
    Oper r;
    if (pos > text.size()) return r;
    auto is = [](char ch) { return strchr("+-*/%^&|=<>!?", ch) != nullptr && ch; };
    const bool here = pos < text.size() && (is(text[pos]) || text[pos] == '['), before = pos && (is(text[pos - 1]) || text[pos - 1] == '[');
    auto word = [&](uint32_t p) { return p < text.size() && (isalnum((unsigned char)text[p]) || text[p] == '_'); };
    if (!here && !before && !word(pos) && !(pos && word(pos - 1))) return r;
    auto take = [&](ExprId e, uint32_t p, uint32_t n) {
      if (pos < p || pos > p + n || (r.e && (r.at.pos == pos || p != pos))) return;  // (between two: the one that starts here)
      r.e = e, r.at = {p, n};
    };
    for (ExprId e = 1; e < u.exprs.size(); e++) {
      const Expr& x = u.exprs[e];
      if (!x.span.len || pos < x.span.pos || pos > x.span.end()) continue;
      switch (x.kind) {
        case ExprKind::Binary: case ExprKind::Assign: {
          if (x.op == Op::Range || x.op == Op::None || !x.a || !x.b) break;
          uint32_t p = u.exprs[x.a].span.end();
          const uint32_t z = u.exprs[x.b].span.pos;
          while (p < z) {  // (parentheses belong to no expression)
            if (text[p] == '/' && p + 1 < z && text[p + 1] == '/') {
              while (p < z && text[p] != '\n') p++;
            } else if (text[p] == '/' && p + 1 < z && text[p + 1] == '*') {
              const size_t q = text.find("*/", p + 2);
              p = q == sv::npos ? z : (uint32_t)q + 2;
            } else if (is(text[p])) {
              break;
            } else {
              p++;
            }
          }
          uint32_t n = 0;
          static constexpr sv kOps[] = {"<<=", ">>=", "&&", "||", "==", "!=", "<=", ">=", "<<", ">>", "+=", "-=", "*=", "/=", "%=", "^=", "&=", "|=", "+", "-", "*", "/", "%", "^", "&", "|", "<", ">"};
          for (sv o : kOps)
            if (!n && p < z && text.substr(p, o.size()) == o) n = (uint32_t)o.size();
          if (n) take(e, p, n);
          break;
        }
        case ExprKind::Unary:
          if (x.op == kTry) take(e, x.span.end() - 1, 1);
          else if (x.op == Op::Arith || x.op == Op::Not) take(e, x.span.pos, 1);
          break;
        case ExprKind::Element:
          if (x.op == kDeref) take(e, x.span.pos, 1);
          break;
        case ExprKind::Await:
          if (x.span.len > 5 && text.substr(x.span.end() - 5, 5) == "await") take(e, x.span.end() - 5, 5);
          break;
        case ExprKind::Index: {
          uint32_t p = u.exprs[x.a].span.end();
          while (p < x.span.end() && text[p] != '[') p++;
          if (p < x.span.end()) take(e, p, 1);
          break;
        }
        default: break;
      }
    }
    return r;
  }

  Answer OfOper(const Oper& o, bool types) {
    Answer a;
    const Unit& u = *c.B().u;
    const Expr x = u.exprs[o.e];
    const sv op = sv(*c.B().text).substr(o.at.pos, o.at.len);
    ScopeOf(o.at.pos);
    if (types && x.kind != ExprKind::Assign) a.type = c.Closed(o.e);
    T l = x.a ? c.Closed(x.a) : nullptr, r = x.b ? c.Closed(x.b) : nullptr;
    auto both = [&] {  // &a == &b compares a and b
      while (l && r && l->k == TK::Ref && r->k == TK::Ref) l = c.Shallow(l->a), r = c.Shallow(r->a);
    };
    auto number = [](T t) { return t && ((t->k == TK::Prim && t->n >= P_i8) || (t->k == TK::Var && t->lit)); };
    auto plain = [&](T t) {
      const T v = t && t->k == TK::Ref ? c.Shallow(t->a) : t;
      return number(v) ? v : t;
    };
    struct Of {
      sv op;
      const char *trait, *method;
      sv instead;
    };
    static constexpr Of kBinary[] = {{"+", "core::ops::Add", "add"}, {"-", "core::ops::Sub", "sub"}, {"*", "core::ops::Mul", "mul"}, {"/", "core::ops::Div", "div"}, {"%", "core::ops::Rem", "rem"},
                                     {"&", "core::ops::BitAnd", "bitand"}, {"|", "core::ops::BitOr", "bitor"}, {"^", "core::ops::BitXor", "bitxor"}, {"<<", "core::ops::Shl", "shl"},
                                     {">>", "core::ops::Shr", "shr"}, {"==", "core::cmp::PartialEq", "eq"}, {"!=", "core::cmp::PartialEq", "ne", "eq"},
                                     {"<", "core::cmp::PartialOrd", "lt", "partial_cmp"}, {">", "core::cmp::PartialOrd", "gt", "partial_cmp"}, {"<=", "core::cmp::PartialOrd", "le", "partial_cmp"},
                                     {">=", "core::cmp::PartialOrd", "ge", "partial_cmp"}, {"+=", "core::ops::AddAssign", "add_assign"}, {"-=", "core::ops::SubAssign", "sub_assign"},
                                     {"*=", "core::ops::MulAssign", "mul_assign"}, {"/=", "core::ops::DivAssign", "div_assign"}, {"%=", "core::ops::RemAssign", "rem_assign"},
                                     {"&=", "core::ops::BitAndAssign", "bitand_assign"}, {"|=", "core::ops::BitOrAssign", "bitor_assign"}, {"^=", "core::ops::BitXorAssign", "bitxor_assign"},
                                     {"<<=", "core::ops::ShlAssign", "shl_assign"}, {">>=", "core::ops::ShrAssign", "shr_assign"}};
    switch (x.kind) {
      case ExprKind::Binary: case ExprKind::Assign:
        if (x.kind == ExprKind::Binary && (op == "==" || op == "!=" || op[0] == '<' || op[0] == '>') && op != "<<" && op != ">>") both();
        if (r && r->k == TK::Var && r->lit) {  // n + 1
          if (op.starts_with("<<") || op.starts_with(">>")) r = c.MakePrim(P_i32);
          else if (const T v = plain(l); number(v) && v->k == TK::Prim) r = v;
        }
        for (auto& k : kBinary)
          if (k.op == op) Add(a.items, c.Operator(k.trait, k.method, l, r ? r : c.Fresh(), k.instead));
        break;
      case ExprKind::Unary:
        if (x.op == kTry) Add(a.items, c.Operator("core::ops::Try", "branch", l, nullptr));
        else Add(a.items, x.op == Op::Not ? c.Operator("core::ops::Not", "not", plain(l), nullptr) : c.Operator("core::ops::Neg", "neg", plain(l), nullptr));
        break;
      case ExprKind::Element:
        if (l && l->k != TK::Ref && l->k != TK::Ptr) Add(a.items, c.Operator("core::ops::Deref", "deref", l, nullptr));
        break;
      case ExprKind::Await: {
        const Item f = c.Known("core::future::Future");
        Bound b;
        b.trait = f;
        if (l && f && c.Implements(l, b) == Tri::Yes) Add(a.items, c.Operator("core::future::Future", "poll", l, nullptr));
        else if (l) Add(a.items, c.Operator("core::future::IntoFuture", "into_future", l, nullptr));
        break;
      }
      case ExprKind::Index: {
        std::vector<T> steps;
        const T i = x.args.count ? c.Closed(u.lists[x.args.first]) : nullptr;
        c.Steps(l, steps);
        const Item tr = c.Known("core::ops::Index");
        for (T s : steps) {
          if (!tr || s->k == TK::Ref || s->k == TK::Var) continue;
          Bound b;
          b.trait = tr, b.args = {i ? i : c.Fresh()};
          Tri is = Tri::No;
          c.Trial([&] {
            is = c.Implements(s, b);
            return false;
          });
          if (is == Tri::No) continue;
          Add(a.items, c.Operator("core::ops::Index", "index", s, i ? i : c.Fresh()));
          break;
        }
        break;
      }
      default: break;
    }
    return a;
  }

  // ---- answers
  Target At(const Item& i, bool members = false) {
    Target t;
    if (i.k == Item::Prim) {
      t.label = t.ident = kPrims[i.d], t.kind = DeclKind::Struct;
      return t;
    }
    const Check::Spot at = c.SpotOf(i);
    t.file = at.f;
    if (i.d == kNone) {
      t.kind = DeclKind::Namespace;
    } else {
      const Info& in = *c.File(i.f);
      const Decl& d = in.u->decls[i.d];
      t.name = at.name, t.whole = at.whole, t.kind = d.kind, t.flags = d.flags;
    }
    t.label = members ? string() : c.Label(i);
    if (members) t.ident = string(c.NameOf(i));
    return t;
  }
  void Out(const Items& v, std::vector<Target>& out) {
    for (auto& i : v)
      if (i.k == Item::Decl) out.push_back(At(i));
  }

  // What an item is one of: a member of an impl of a trait stands for the trait's.
  Item Canon(const Item& i) {
    if (i.k != Item::Decl || i.d == kNone) return i;
    const Info& in = *c.File(i.f);
    const Decl& d = in.u->decls[i.d];
    if (!(d.flags & F_TraitImpl) || IsImpl(d) || d.parent == kNone) return i;
    const Decl& p = in.u->decls[d.parent];
    Bound b;
    if (!IsImpl(p) || !p.bases.count || !c.LowerBound(i.f, in.u->lists[p.bases.first], {Item::Decl, i.f, d.parent}, b)) return i;
    const Item m = c.Child(b.trait, in.S(d.name), d.kind == DeclKind::TypeAlias ? N_Type : N_Value);
    return m ? m : i;
  }
};

struct Place {
  FileId f;
  uint32_t pos;
  bool module;
  bool operator==(const Place&) const = default;
};
Place PlaceOf(Check& c, const Item& i) {
  if (i.d == kNone) return {i.f, 0, true};
  if (IsMade(i.f)) {
    const Check::Spot s = c.SpotOf(i);
    return {s.f, s.name.pos, false};
  }
  const Decl& d = c.D(i);
  return {i.f, d.nameSpan.len ? d.nameSpan.pos : d.span.pos, false};
}

// ---------------------------------------------------------------- names in what macros give
// A name in the definition of a macro, or in what a call in a module or impl is given, has no Ref: it means what it is
// in the places the macro is called from. A declaration there is one of each call, and they are looked at in the
// Check of the question. For any other name each call is a body of its own, with an Asker of its own.
constexpr size_t kMaxMade = 300, kMaxBodies = 60;  // calls that are looked at; those with their bodies

struct InMacro {
  Span token;
  wstring path;
  std::vector<Check::Call> calls;
  bool all = true;    // no call was left out
  Items decls;        // the declarations with this name, none of them local
};

bool WordChar(char ch) { return isalnum((unsigned char)ch) || ch == '_' || (unsigned char)ch >= 0x80; }

Span WordAt(const string& t, uint32_t pos) {
  if (pos < t.size() && t[pos] == '$') pos++;
  uint32_t b = std::min<uint32_t>(pos, (uint32_t)t.size()), e = b;
  while (b && WordChar(t[b - 1])) b--;
  while (e < t.size() && WordChar(t[e])) e++;
  if (b >= 2 && t[b - 1] == '#' && t[b - 2] == 'r' && (b == 2 || !WordChar(t[b - 3]))) b -= 2;
  return b == e || isdigit((unsigned char)t[b]) ? Span{} : Span{b, e - b};
}

// The functions a macro is called in, itself or through others. false: there may be more.
constexpr size_t kMaxFns = 12, kMaxFnFiles = 24;
bool InFunctions(const Workspace& ws, Asker& a, const Item& macro, const std::vector<string>& names, const std::atomic<bool>* cancel, std::vector<Check::Call>& out) {
  const auto def = a.c.DefOf(macro);
  if (!def || names.empty()) return true;
  std::vector<FileId> files{a.c.body()};
  for (auto& n : names) ws.FilesMentioning(n, RustFrontend(), files);
  std::vector<Check::Call> v;
  size_t n = 0;
  for (size_t k = 0; k < files.size(); k++) {
    if (std::find(files.begin(), files.begin() + k, files[k]) != files.begin() + k) continue;
    if (cancel && *cancel) return false;
    if (v.size() >= kMaxFns || n++ >= kMaxFnFiles) break;
    if (files[k] == a.c.body()) {
      a.c.BodyCallsOf(*def, names, kMaxFns, v);
    } else if (Asker b(ws, files[k], cancel); b.ok) {
      b.c.BodyCallsOf(*def, names, kMaxFns, v);
    }
  }
  out.insert(out.end(), v.begin(), v.end());
  return v.size() < kMaxFns && n <= kMaxFnFiles;
}

bool FindMacroPlace(const Query& q, Asker& a, uint32_t pos, InMacro& m) {
  Check& c = a.c;
  const Info& in = c.B();
  Item macro;
  uint32_t call = kNone;
  for (DeclId d : in.macros)
    if (const Decl& x = in.u->decls[d]; x.body.len && x.body.has(pos) && !(x.flags & F_ByPath)) macro = {Item::Decl, c.body(), d};
  if (!macro)
    for (uint32_t k : in.calls)
      if (const Import& x = in.u->imports[k]; x.span.has(pos) && pos >= x.moduleSpan.end()) call = x.moduleSpan.pos;
  if (!macro && call == kNone) return false;
  m.token = WordAt(*in.text, pos);
  if (!m.token.len) return false;
  m.path = c.PathOf(c.body());
  if (const Item called = c.MacroNamed(c.body(), m.token)) return m.decls.push_back(called), true;
  if (std::vector<string> names; macro) m.all = c.CallsOf(macro, kMaxMade, m.calls, &names), m.all &= InFunctions(*q.ws, a, macro, names, q.cancel, m.calls);
  else m.calls.push_back({c.body(), call});
  return !m.calls.empty();
}

// The Refs of an expansion that came from there.
std::vector<const Ref*> RefsFrom(Asker& b, const InMacro& m) {
  std::vector<uint32_t> ats;
  b.c.MadeBy(b.c.body()).x->Find(m.path, m.token.pos, ats);
  std::vector<const Ref*> v;
  for (uint32_t at : ats)
    if (const Ref* r = RefAt(*b.c.B().u, at); r && r->span.pos == at && v.size() < 16) v.push_back(r);
  return v;
}

bool IsLocal(Asker& b, const Ref& r) { return r.kind == RefKind::Decl && b.c.B().u->decls[r.id].flags & F_Local; }

void FindDecls(Asker& a, InMacro& m) {
  Check& c = a.c;
  for (auto& k : m.calls) {
    c.MoreSteps();
    if (c.Stop()) return;
    const uint32_t import = k.len ? kNone : c.ImportAt(k.f, k.at);
    const FileId f = import == kNone ? kNone : c.Made(k.f, import);
    if (f == kNone) continue;
    std::vector<uint32_t> ats;
    c.MadeBy(f).x->Find(m.path, m.token.pos, ats);
    const Unit& u = *c.File(f)->u;
    for (DeclId d = 0; d < u.decls.size() && !ats.empty(); d++)
      if (const Decl& x = u.decls[d]; x.name && x.nameSpan.len && !(x.flags & F_Local) && std::binary_search(ats.begin(), ats.end(), x.nameSpan.pos)) Add(m.decls, IsMod(x) ? c.ModuleFile({Item::Decl, f, d}) : Item{Item::Decl, f, d});
  }
}

// `each` gets what the name is in every place it has in every call, until it says false. When it is a declaration (and `decls`), m.decls has
// them all instead.
void InCalls(const Query& q, Asker& a, InMacro& m, bool decls, bool types, const std::function<bool(Asker&, const Ref&, const Answer&)>& each) {
  size_t n = 0;
  for (auto& k : m.calls) {
    if (q.cancel && *q.cancel) return;
    if (n++ >= kMaxBodies) return void(m.all = false);
    Asker b(*q.ws, k, q.cancel);
    if (!b.ok) continue;
    const auto refs = RefsFrom(b, m);
    if (refs.empty()) continue;
    const Ref* best = refs[0];
    for (const Ref* r : refs)  // (what is given to a macro can be a name and uses of it)
      if (r->kind == RefKind::Decl) best = best->kind == RefKind::Decl ? best : r;
    if (decls && !k.len && best->kind == RefKind::Decl && !IsLocal(b, *best)) return FindDecls(a, m);
    for (const Ref* r : refs) {
      if (best->kind == RefKind::Decl && r->kind != RefKind::Decl) continue;
      b.c.MoreSteps();
      if (!each(b, *r, b.Look(*r, types))) return;
    }
  }
}

// ---------------------------------------------------------------- macros called in functions
// What is written out more than once is looked at in the first places only.
class InBody {
 public:
  InBody(const Query& q, Asker& a) : q_(q), a_(a) {}

  // The function around the place, written out. null: there is nothing to write out in it.
  Asker* At(uint32_t pos) {
    Check& c = a_.c;
    if (c.B().bodyCalls.empty()) return nullptr;
    const DeclId d = c.HolderAt(pos);
    if (d == kNone) return nullptr;
    if (auto it = of_.find(d); it != of_.end()) return it->second.get();
    if (of_.size() > 8) of_.clear();
    auto& to = of_[d];
    c.MoreSteps();
    Check::Call k;
    if (!c.WrittenOf(d, k)) return nullptr;
    auto b = std::make_unique<Asker>(*q_.ws, k, q_.cancel);
    if (b->ok) to = std::move(b);
    return to.get();
  }

  // Whether the first answer may not be all there is to it.
  bool Needed(const Ref& r, const Answer& x, bool types) {
    Check& c = a_.c;
    if (c.B().bodyCalls.empty()) return false;
    if (x.items.empty() || !x.sure || c.Given(r.span.pos)) return true;
    const Unit& u = *c.B().u;
    if (r.kind == RefKind::Expr) {
      const Expr& e = u.exprs[r.id];
      if ((e.kind == ExprKind::Name || e.kind == ExprKind::NamedArg) && e.op != kBind && c.GivenAbove(c.HolderAt(r.span.pos), r.span.pos, u.Str(e.name))) return true;
    }
    if (!types || !(r.kind == RefKind::Expr || (r.kind == RefKind::Decl && u.decls[r.id].flags & F_Local))) return false;
    const T t = c.Shallow(x.type);
    return !t || c.Open(t);
  }

  // What the name is where it stands in the function that is written out. When a declaration is made of it, that is what it is, unless it is
  // asked for `all`. false: nothing is known there either.
  bool Each(uint32_t pos, bool types, const std::function<bool(Asker&, const Ref&, const Answer&)>& each, bool all = false) {
    Asker* b = At(pos);
    if (!b) return false;
    std::vector<uint32_t> ats;
    b->c.ImagesOf(a_.c.PathOf(a_.c.body()), pos, ats);
    std::vector<const Ref*> refs;
    bool decl = false;
    for (uint32_t at : ats)
      if (const Ref* r = RefAt(*b->c.B().u, at); r && r->span.has(at) && refs.size() < 16 && std::find(refs.begin(), refs.end(), r) == refs.end()) refs.push_back(r), decl |= r->kind == RefKind::Decl;
    bool any = false;
    for (const Ref* r : refs) {
      if (decl && !all && r->kind != RefKind::Decl) continue;
      b->c.MoreSteps();
      const Answer x = b->Look(*r, types);
      if (x.items.empty() && !x.type) continue;
      any = true;
      if (!each(*b, *r, x)) break;
    }
    return any;
  }

  // The first of these.
  Asker* First(uint32_t pos, bool types, Answer& out, Span* token = nullptr) {
    Asker* to = nullptr;
    Each(pos, types, [&](Asker& b, const Ref& r, const Answer& x) {
      if (to && (x.items.empty() || !out.items.empty())) return true;
      to = &b, out = x;
      if (token) token->len = r.span.len;
      return out.items.empty() || (types && !out.type);
    });
    return to;
  }

  // The same for an operator.
  bool Oper(uint32_t pos, bool types, const std::function<void(Asker&, const Answer&, const Asker::Oper&)>& each) {
    Asker* b = At(pos);
    if (!b) return false;
    std::vector<uint32_t> ats;
    b->c.ImagesOf(a_.c.PathOf(a_.c.body()), pos, ats);
    for (uint32_t at : ats) {
      b->c.MoreSteps();
      const Asker::Oper o = b->OperAt(at);
      if (!o.e) continue;
      const Answer x = b->OfOper(o, types);
      if (x.items.empty() && !x.type) continue;
      each(*b, x, o);
      return true;
    }
    return false;
  }

 private:
  const Query& q_;
  Asker& a_;
  std::unordered_map<DeclId, std::unique_ptr<Asker>> of_;
};

// One target for each place.
void Merge(std::vector<Target>& out, std::vector<Target> v) {
  for (auto& t : v)
    if (std::none_of(out.begin(), out.end(), [&](auto& o) { return o.file == t.file && (t.file == kNone ? o.label == t.label : o.name.pos == t.name.pos && o.name.len == t.name.len); })) out.push_back(std::move(t));
}

class RustSema final : public Semantics {
 public:
  void Definition(const Query& q, std::vector<Target>& out) const override {
    Asker a(*q.ws, q.file, q.cancel);
    if (!a.ok) return;
    const Ref* r = RefAt(*a.c.B().u, q.pos);
    InBody w(q, a);
    if (r || a.c.Given(q.pos)) {
      const Answer x = r ? a.Look(*r, false) : Answer();
      if (!r || w.Needed(*r, x, false)) {
        w.Each(r ? r->span.pos : q.pos, false, [&](Asker& b, const Ref&, const Answer& y) {
          std::vector<Target> v;
          b.Out(y.items, v);
          Merge(out, std::move(v));
          return true;
        }, true);  // (all: pin!(x) takes x and declares another one)
        if (!out.empty()) return;
      }
      if (r) return a.Out(x.items, out);
    }
    if (const Asker::Oper o = a.OperAt(q.pos); o.e) {
      a.Out(a.OfOper(o, false).items, out);
      if (out.empty() || a.c.Given(q.pos)) w.Oper(o.at.pos, false, [&](Asker& b, const Answer& y, const Asker::Oper&) { out.clear(), b.Out(y.items, out); });
      return;
    }
    InMacro m;
    if (!FindMacroPlace(q, a, q.pos, m)) return;
    std::vector<Target> v;
    InCalls(q, a, m, true, false, [&](Asker& b, const Ref&, const Answer& x) {
      b.Out(x.items, v);
      Merge(out, std::move(v)), v.clear();
      return out.size() < 200;
    });
    for (auto& i : m.decls) {
      std::vector<Target> one;
      a.Out({i}, one);
      Merge(out, std::move(one));
    }
  }

  void TypeDefinition(const Query& q, std::vector<Target>& out) const override {
    Asker a(*q.ws, q.file, q.cancel);
    const Ref* r = a.ok ? RefAt(*a.c.B().u, q.pos) : nullptr;
    const Asker::Oper o = a.ok && !r ? a.OperAt(q.pos) : Asker::Oper();
    if (a.ok && (r || o.e || a.c.Given(q.pos))) {
      InBody w(q, a);
      const Answer x = r ? a.Look(*r, true) : o.e ? a.OfOper(o, true) : Answer();
      Answer y;
      if (o.e && !x.type) w.Oper(o.at.pos, true, [&](Asker& b, const Answer& z, const Asker::Oper&) { TypeOf(b, z, false, out); });
      else if (!o.e && (!r || w.Needed(*r, x, true)))
        if (Asker* b = w.First(r ? r->span.pos : q.pos, true, y)) TypeOf(*b, y, true, out);
      if (out.empty()) TypeOf(a, x, r != nullptr, out);
      return;
    }
    InMacro m;
    if (!a.ok || !FindMacroPlace(q, a, q.pos, m)) return;
    InCalls(q, a, m, false, true, [&](Asker& b, const Ref&, const Answer& x) {
      std::vector<Target> v;
      TypeOf(b, x, true, v);
      Merge(out, std::move(v));
      return true;
    });
  }

  static void TypeOf(Asker& a, const Answer& x, bool r, std::vector<Target>& out) {
    T type = a.c.Shallow(x.type);
    if (type && (type->k == TK::FnDef || type->k == TK::Closure || type->k == TK::Fn)) {  // of a function: of its result
      std::vector<T> ps;
      T ret = nullptr;
      type = a.c.FnParts(type, ps, ret) ? ret : nullptr;
    }
    Item i = a.HeadItem(type);
    if (!i && r && x.items.size() == 1 && x.items[0].k == Item::Decl && x.items[0].d != kNone) {
      const DeclKind k = a.c.D(x.items[0]).kind;
      if (k == DeclKind::Struct || k == DeclKind::Enum || k == DeclKind::Interface || k == DeclKind::TypeParam) i = x.items[0];
      if (k == DeclKind::EnumMember) i = {Item::Decl, x.items[0].f, a.c.D(x.items[0]).parent};
      if (k == DeclKind::TypeAlias) i = a.HeadItem(a.c.TypeOfItem(x.items[0], nullptr));
    }
    if (i.k == Item::Decl) out.push_back(a.At(i));
  }

  bool Hover(const Query& q, HoverInfo& out) const override {
    Asker a(*q.ws, q.file, q.cancel);
    const Ref* r = a.ok ? RefAt(*a.c.B().u, q.pos) : nullptr;
    if (a.ok && (!r || q.pos == r->span.end()))
      if (const Asker::Oper o = a.OperAt(q.pos); o.e && (!r || o.at.pos == q.pos)) {
        const string op(sv(*a.c.B().text).substr(o.at.pos, o.at.len));
        auto tell = [&](Asker& a, const Answer& x) {
          const string t = a.c.Print(x.type);
          if ((!x.type || t == "_") && x.items.empty()) return false;
          out.token = o.at;
          out.text = "(" + string(op == "await" ? "" : "operator ") + (op == "[" ? "[]" : op) + ")" + (x.type && t != "_" ? " " + t : string());
          for (auto& i : x.items) out.text += "\n" + a.c.HoverText(i, nullptr);
          if (!x.items.empty()) out.doc = a.c.DocOf(x.items[0]);
          return !a.c.Stop();
        };
        const Answer x = a.OfOper(o, true);
        bool told = false;
        if (!x.type || a.c.Open(x.type)) InBody(q, a).Oper(o.at.pos, true, [&](Asker& b, const Answer& y, const Asker::Oper&) { told = tell(b, y); });
        return told || tell(a, x);
      }
    if (!a.ok || (!r && !a.c.Given(q.pos))) return a.ok && HoverInMacro(q, a, out);
    const Answer x = r ? a.Look(*r, true) : Answer();
    out.token = r ? r->span : WordAt(*a.c.B().text, q.pos);
    InBody w(q, a);
    if (out.token.len && (!r || w.Needed(*r, x, true))) {
      Answer y;
      Asker* b = w.First(r ? r->span.pos : q.pos, true, y);
      if (b && !y.items.empty() && HoverOf(*b, y, b->c.body(), out)) return true;
      out.text.clear(), out.doc.clear();
    }
    return r && HoverOf(a, x, q.file, out);
  }

  // Several declarations: the first few and how many there are.
  static bool HoverInMacro(const Query& q, Asker& a, HoverInfo& out) {
    InMacro m;
    if (!FindMacroPlace(q, a, q.pos, m)) return false;
    std::vector<string> texts;
    auto add = [&](Asker& b, const Answer& x) {
      HoverInfo h;
      if (!HoverOf(b, x, b.c.body(), h)) return;
      if (out.doc.empty()) out.doc = h.doc;
      if (std::find(texts.begin(), texts.end(), h.text) == texts.end()) texts.push_back(h.text);
    };
    InCalls(q, a, m, true, true, [&](Asker& b, const Ref&, const Answer& x) {
      add(b, x);
      return true;
    });
    const size_t decls = m.decls.size();
    for (size_t k = 0; k < decls && k < 3; k++) {
      Answer x;
      x.items.push_back(m.decls[k]);
      a.c.MoreSteps();
      add(a, x);
    }
    if (texts.empty()) return false;
    out.token = m.token;
    for (size_t k = 0; k < texts.size() && k < 3; k++) out.text += (k ? "\n" : "") + texts[k];
    if (decls > 1) out.text += "\n(macro) " + std::to_string(decls) + (m.all ? "" : "+") + " declarations";
    else if (texts.size() > 3) out.text += "\n(macro) " + std::to_string(texts.size()) + (m.all ? "" : "+") + " different ones";
    return !(q.cancel && *q.cancel);
  }

  static bool HoverOf(Asker& a, const Answer& x, FileId file, HoverInfo& out) {
    size_t n = 0;
    for (auto& i : x.items) {
      const string s = a.c.HoverText(i, x.items.size() == 1 || i.f == file ? x.type : nullptr);
      if (s.empty()) continue;
      if (!out.text.empty()) out.text += "\n";
      out.text += s;
      if (out.doc.empty()) out.doc = a.c.DocOf(i);
      if (++n == 10) break;
    }
    if (out.text.empty() && x.type) out.text = a.c.Print(x.type);  // (a field of a tuple)
    if (out.text == "_") out.text.clear();
    return !out.text.empty() && !a.c.Stop();
  }

  void References(const Query& q, const std::function<bool(const Occurrence&)>& found) const override {
    std::vector<Place> places;
    std::vector<Occurrence> made;  // declarations whose name is in a macro: no Ref is there
    std::vector<string> names;
    bool local = true;
    std::vector<Check::Call> within;  // for what is local to what a macro makes: only there
    {
      Asker a(*q.ws, q.file, q.cancel);
      if (!a.ok) return;
      auto take = [&](Asker& a, const Items& items) {
        for (auto& c : items) {
          if (c.k != Item::Decl) continue;
          places.push_back(PlaceOf(a.c, c));
          if (IsMade(c.f)) {
            const Check::Spot s = a.c.SpotOf(c);
            Occurrence o;
            o.file = s.f, o.span = s.name, o.isDecl = true;
            if (s.name.len && std::none_of(made.begin(), made.end(), [&](auto& m) { return m.file == o.file && m.span.pos == o.span.pos; })) made.push_back(o);
          }
          const string n(Plain(a.c.NameOf(c)));
          if (!n.empty() && std::find(names.begin(), names.end(), n) == names.end()) names.push_back(n);
          local &= c.f == a.c.body() && c.d != kNone && a.c.D(c).flags & F_Local && !IsBlock(a.c.D(c));
        }
      };
      if (const Ref* r = RefAt(*a.c.B().u, q.pos)) {
        const Answer x = a.Look(*r, false);
        InBody w(q, a);
        Answer y;
        Asker* b = w.Needed(*r, x, false) ? w.First(r->span.pos, false, y) : nullptr;
        if (b && y.items.empty()) b = nullptr;
        if (!(b ? y : x).sure) return;
        b ? take(*b, y.items) : take(a, x.items);
      } else if (Answer y; a.c.Given(q.pos)) {
        InBody w(q, a);
        Asker* b = w.First(q.pos, false, y);
        if (!b || !y.sure) return;
        take(*b, y.items);
      } else {
        InMacro m;
        if (!FindMacroPlace(q, a, q.pos, m)) return;
        std::vector<std::vector<Place>> of;
        InCalls(q, a, m, true, false, [&](Asker& b, const Ref& r, const Answer& x) {
          if (r.kind == RefKind::Decl) return take(b, x.items), true;
          auto& v = of.emplace_back();
          for (auto& i : x.items)
            if (i.k == Item::Decl)
              if (const Place p = PlaceOf(b.c, i); std::find(v.begin(), v.end(), p) == v.end()) v.push_back(p);
          if (!x.sure) v.clear();
          if (of.size() == 1) take(b, x.items);
          return true;
        });
        // a use that means something else from call to call is none of them
        for (auto& v : of)
          if (v.empty() || v.size() != of[0].size() || std::any_of(v.begin(), v.end(), [&](auto& p) { return std::find(of[0].begin(), of[0].end(), p) == of[0].end(); })) return;
        take(a, m.decls);
        if (local) within = m.calls;
      }
      if (places.empty()) return;
      std::sort(places.begin(), places.end(), [](auto& a, auto& b) { return a.f != b.f ? a.f < b.f : a.pos < b.pos; });
      places.erase(std::unique(places.begin(), places.end()), places.end());
    }
    std::unordered_set<uint64_t> told;  // of what is written in macros and their calls: each place once
    auto first = [&](FileId f, uint32_t pos) { return told.insert((uint64_t)f << 32 | pos).second; };
    std::vector<FileId> done;
    bool more = true;
    auto matches = [&](Asker& a, const Items& v) {
      for (auto& i : v)
        if (i.k == Item::Decl && (std::find(places.begin(), places.end(), PlaceOf(a.c, i)) != places.end() ||
                                  std::find(places.begin(), places.end(), PlaceOf(a.c, a.Canon(i))) != places.end())) return true;  // (what implements the member of a trait counts for that one)
      return false;
    };
    auto writes = [](Asker& a, const Ref& r) {
      const Unit& u = *a.c.B().u;
      const ExprId p = r.kind == RefKind::Expr ? a.c.B().parent[r.id] : 0;
      return p && u.exprs[p].kind == ExprKind::Assign && u.exprs[p].a == r.id;
    };
    // The names in what a call makes: they are written in the macro or in the call.
    std::unordered_set<uint64_t> expanded;
    size_t bytes = 0, fns = 0;
    auto expand = [&](const Check::Call& k) {
      if (!more || (q.cancel && *q.cancel) || expanded.size() >= kMaxMade || bytes > (24u << 20) || !expanded.insert((uint64_t)k.f << 32 | k.at).second) return;
      Asker b(*q.ws, k, q.cancel);
      if (!b.ok) return;
      const Check::Virtual by = b.c.MadeBy(b.c.body());
      const string& text = *b.c.B().text;
      bytes += text.size();
      std::vector<FileId> files(by.x->srcs.size(), kNone);
      for (auto& r : b.c.B().u->refs) {
        if (q.cancel && *q.cancel) return;
        const sv n = Plain(Cut(text, r.span.pos, r.span.len));
        if (std::find(names.begin(), names.end(), n) == names.end()) continue;
        const auto* run = by.x->At(r.span.pos);
        if (!run || !run->src || run->src >= files.size() || (run->src == 1 && (by.wrapped || by.import == kNone))) continue;
        FileId& f = files[run->src];
        if (f == kNone) f = run->src == 1 ? k.f : q.ws->FileAt(by.x->srcs[run->src]);
        if (f == kNone || told.count((uint64_t)f << 32 | run->pos)) continue;
        b.c.MoreSteps();
        if (!matches(b, b.Look(r, false).items)) continue;
        first(f, run->pos);
        Occurrence o;
        o.file = f, o.span = {run->pos, r.span.len}, o.write = writes(b, r);
        o.isDecl = r.kind == RefKind::Decl || std::find(places.begin(), places.end(), Place{f, run->pos, false}) != places.end();
        if (!found(o)) return void(more = false);
      }
    };
    auto file = [&](FileId f) {
      if (!more || (q.cancel && *q.cancel) || std::find(done.begin(), done.end(), f) != done.end()) return;
      done.push_back(f);
      Asker a(*q.ws, f, q.cancel);
      if (!a.ok) return;
      const Unit& u = *a.c.B().u;
      std::vector<sv> here(names.begin(), names.end());
      auto wanted = [&](sv s) { return std::find(here.begin(), here.end(), Plain(s)) != here.end(); };
      for (uint32_t k = 0; k < u.imports.size(); k++) {  // use a as b
        const Import& m = u.imports[k];
        if (!m.name || m.alias == m.name || !m.aliasSpan.len || !wanted(u.Str(m.name))) continue;
        Items v;
        for (uint8_t ns : {N_Type, N_Value, N_Macro}) a.c.UseTarget(f, k, ns, v);
        if (!matches(a, v)) continue;
        const sv n = Plain(u.Str(m.alias));
        here.push_back(n);
        if (m.kind == ImportKind::Reexport && std::find(names.begin(), names.end(), n) == names.end()) later_.push_back(string(n));
      }
      const sv text = *a.c.B().text;
      InBody w(q, a);
      for (auto& o : made)
        if (o.file == f && !a.c.Given(o.span.pos) && std::none_of(u.refs.begin(), u.refs.end(), [&](auto& r) { return r.span.pos == o.span.pos; }) && first(f, o.span.pos) && !found(o)) return void(more = false);
      for (auto& r : u.refs) {
        if (q.cancel && *q.cancel) return;
        if (!wanted(text.substr(r.span.pos, r.span.len))) continue;
        a.c.MoreSteps();
        const Answer x = a.Look(r, false);
        Occurrence o;
        o.file = f, o.span = r.span, o.isDecl = r.kind == RefKind::Decl, o.write = writes(a, r);
        bool is = matches(a, x.items);
        if (w.Needed(r, x, false)) {
          bool also = false;
          if (w.Each(r.span.pos, false, [&](Asker& b, const Ref& s, const Answer& y) {
                if (y.items.empty()) return true;
                if (const bool m = matches(b, y.items); m && !also) also = true, o.isDecl |= s.kind == RefKind::Decl, o.write |= writes(b, s);
                return !also;
              }, true)) is = also || (is && x.items.empty());
        }
        if (is && !found(o)) return void(more = false);
      }
      std::vector<Span> given;  // names in what a macro is given that are nothing the parser knows, and in the macros of functions
      for (ExprId e : a.c.B().bodyCalls) given.push_back(u.exprs[e].span);
      if (!given.empty()) given.insert(given.end(), a.c.LocalMacros().begin(), a.c.LocalMacros().end());
      for (const Span s : given) {
        for (sv n : here)
          for (size_t p = s.pos; (p = text.find(n, p)) != sv::npos && p < s.end(); p += n.size()) {
            const Span v = WordAt(*a.c.B().text, (uint32_t)p);
            if (v.end() != p + n.size() || (q.cancel && *q.cancel)) continue;
            if (const Ref* r = RefAt(u, v.pos); (r && r->span.has(v.pos)) || told.count((uint64_t)f << 32 | v.pos) || !a.c.Given(v.pos)) continue;
            Occurrence o;
            o.file = f, o.span = v;
            bool is = false;
            w.Each(v.pos, false, [&](Asker& b, const Ref& s, const Answer& y) {
              if (matches(b, y.items)) is = true, o.isDecl = s.kind == RefKind::Decl, o.write = writes(b, s);
              return !is;
            }, true);
            if (is && first(f, v.pos) && !found(o)) return void(more = false);
          }
      }
      if ((a.c.B().macros.empty() && a.c.B().calls.empty()) || !PathUnder(a.c.PathOf(f), q.ws->Root())) return;
      std::vector<Check::Call> calls;
      for (uint32_t k : a.c.B().calls)
        if (std::any_of(here.begin(), here.end(), [&](sv n) { return a.c.Mentions(f, k, n); })) calls.push_back({f, a.c.B().u->imports[k].moduleSpan.pos});
      for (DeclId d : a.c.B().macros)
        if (const auto m = a.c.DefOf({Item::Decl, f, d}); m && std::any_of(here.begin(), here.end(), [&](sv n) { return m->Has(Hash(n)); })) {
          a.c.MoreSteps();
          std::vector<string> through;
          a.c.CallsOf({Item::Decl, f, d}, kMaxMade, calls, &through);
          if (fns < 60) {
            const size_t before = calls.size();
            InFunctions(*q.ws, a, {Item::Decl, f, d}, through, q.cancel, calls), fns += calls.size() - before;
          }
          const Span body = u.decls[d].body;  // the macros it calls
          for (sv n : here)
            for (size_t p = body.pos; (p = a.c.B().text->find(n, p)) != string::npos && p < body.end(); p += n.size()) {
              const Span w = WordAt(*a.c.B().text, (uint32_t)p);
              if (w.end() != p + n.size() || told.count((uint64_t)f << 32 | w.pos)) continue;
              const Item called = a.c.MacroNamed(f, w);
              if (!called || !matches(a, {called}) || !first(f, w.pos)) continue;
              Occurrence o;
              o.file = f, o.span = w;
              if (!found(o)) return void(more = false);
            }
        }
      for (auto& k : calls) expand(k);
    };
    std::vector<string>& later = later_;
    later.clear();
    if (!within.empty()) {
      for (auto& k : within) expand(k);
      return;
    }
    file(q.file);
    if (local) return;
    for (auto& p : places) file(p.f);
    for (size_t k = 0; k < names.size() && k < 8 && more; k++) {
      std::vector<FileId> v;
      q.ws->FilesMentioning(names[k], RustFrontend(), v);
      q.ws->FilesMentioning("r#" + names[k], RustFrontend(), v);
      for (FileId f : v) file(f);
      for (auto& n : later)
        if (std::find(names.begin(), names.end(), n) == names.end()) names.push_back(n);
      later.clear();
    }
  }

  void Implementations(const Query& q, bool up, std::vector<Target>& out) const override {
    Asker a(*q.ws, q.file, q.cancel);
    if (!a.ok) return;
    const Ref* r = RefAt(*a.c.B().u, q.pos);
    if (r || a.c.Given(q.pos)) {
      const Answer x = r ? a.Look(*r, false) : Answer();
      InBody w(q, a);
      Answer y;
      Asker* b = !r || w.Needed(*r, x, false) ? w.First(r ? r->span.pos : q.pos, false, y) : nullptr;
      return b && !y.items.empty() ? ImplementationsOf(q, *b, y, up, out) : ImplementationsOf(q, a, x, up, out);
    }
    InMacro m;
    if (!FindMacroPlace(q, a, q.pos, m)) return;
    auto add = [&](Asker& b, const Answer& x) {
      std::vector<Target> v;
      ImplementationsOf(q, b, x, up, v);
      Merge(out, std::move(v));
      return out.size() < 5000;
    };
    InCalls(q, a, m, true, false, [&](Asker& b, const Ref&, const Answer& x) { return add(b, x); });
    for (auto& i : m.decls) {
      Answer x;
      x.items.push_back(i);
      a.c.MoreSteps();
      if ((q.cancel && *q.cancel) || !add(a, x)) return;
    }
  }

  static void ImplementationsOf(const Query& q, Asker& a, const Answer& x, bool up, std::vector<Target>& out) {
    Check& c = a.c;
    if (x.items.empty() || x.items[0].k != Item::Decl || x.items[0].d == kNone) return;
    const Item i = x.items[0];
    const Decl d = c.D(i);
    Items v;
    auto each = [&](uint32_t hash, uint32_t head, const Item& def, const std::function<void(const Item&)>& f) {
      // (all of them: also those of the crates the item is from)
      std::vector<FileId> files;
      q.ws->FilesMentioning(c.NameOf(def), RustFrontend(), files);
      const FileId home = IsMade(def.f) ? c.MadeBy(def.f).f : def.f;
      if (std::find(files.begin(), files.end(), home) == files.end()) files.push_back(home);
      for (size_t k = 0, n = files.size(); k < n && k < 2000; k++)  // and those that call a macro which says impl Trait for $t
        if (const Info* in = c.File(files[k]); in && !in->macros.empty())
          for (DeclId m : in->macros)
            if (const auto x = c.DefOf({Item::Decl, files[k], m}); x && x->gives & MacroDef::Impl && x->Has(hash ? hash : head)) {
              std::vector<FileId> more;
              q.ws->FilesMentioning(x->name, RustFrontend(), more);
              for (FileId g : more)
                if (std::find(files.begin(), files.end(), g) == files.end()) files.push_back(g);
            }
      if (auto k = c.project->Get(c.CrateOf(def.f)); k && !PathUnder(k->root, q.ws->Root()))
        if (auto ix = c.store->IndexOf(*k, q.cancel))
          for (auto& m : ix->impls)
            if (hash ? m.trait == hash : m.head == head) {
              const FileId g = q.ws->FileAt(ix->files[m.file].path);
              if (std::find(files.begin(), files.end(), g) == files.end()) files.push_back(g);
            }
      for (FileId g : files) {
        c.MoreSteps();
        const Info* in = c.File(g);
        if (!in || c.Stop() || out.size() > 5000) continue;
        for (auto& m : in->impls)
          if (hash ? m.trait == hash : m.head == head) f({Item::Decl, g, m.d});
        for (uint32_t k : in->calls) {
          if (in->u->imports[k].scope != kNone && IsImpl(in->u->decls[in->u->imports[k].scope])) continue;
          if (!c.MayGive(g, k, hash ? hash : head, MacroDef::Impl) || !c.LiveImport(g, k)) continue;
          const FileId v = c.Made(g, k);
          const Info* o = v == kNone ? nullptr : c.File(v);
          for (size_t j = 0; o && j < o->impls.size(); j++) {
            const Item it{Item::Decl, v, o->impls[j].d};
            if ((hash ? o->impls[j].trait != hash : o->impls[j].head != head)) continue;
            if (c.MadeBy(v).wrapped)
              if (const auto* r = c.MadeBy(v).x->At(o->u->decls[it.d].span.pos); !r || r->src == 1) continue;
            f(it);
          }
        }
      }
    };
    if (d.kind == DeclKind::Interface || (d.parent != kNone && c.Is({Item::Decl, i.f, d.parent}, DeclKind::Interface))) {
      const Item trait = d.kind == DeclKind::Interface ? i : Item{Item::Decl, i.f, d.parent};
      if (up) {
        std::vector<Bound> all{{trait, {}, {}}};
        c.Supers(all, nullptr);
        for (size_t k = 1; k < all.size() && d.kind == DeclKind::Interface; k++) Add(v, all[k].trait);
      } else {
        each(Hash(Plain(c.NameOf(trait))), 0, trait, [&](const Item& m) {
          Bound b;
          const Info& in = *c.File(m.f);
          if (!c.LowerBound(m.f, in.u->lists[in.u->decls[m.d].bases.first], m, b) || b.trait != trait) return;
          if (d.kind == DeclKind::Interface) Add(v, m);
          else Add(v, c.Child(m, c.NameOf(i), N_All));
        });
      }
    } else if (d.kind == DeclKind::Struct || d.kind == DeclKind::Enum) {
      if (up) {
        for (uint32_t k = 0; k < d.bases.count; k++) {
          Bound b;
          if (c.LowerBound(i.f, c.File(i.f)->u->lists[d.bases.first + k], i, b)) Add(v, b.trait);
        }
      }
      each(0, Hash(Plain(c.NameOf(i))), i, [&](const Item& m) {
        const Info& in = *c.File(m.f);
        const Decl& p = in.u->decls[m.d];
        const T t = c.Shallow(c.Lower(m.f, p.type, m));
        if (!t || t->k != TK::Adt || t->def != i) return;
        if (!up) return Add(v, m);
        Bound b;
        if (p.flags & F_TraitImpl && c.LowerBound(m.f, in.u->lists[p.bases.first], m, b)) Add(v, b.trait);
      });
    } else if (d.flags & F_TraitImpl) {
      const Item m = a.Canon(i);
      if (up && m != i) Add(v, m);
    }
    a.Out(v, out);
  }

  void Members(const Query& q, std::vector<Target>& out, size_t limit) const override {
    Asker a(*q.ws, q.file, q.cancel);
    if (!a.ok) return;
    // Names: also those that macros declare. Members: what one gives may tell more about what is in front of the dot.
    InBody w(q, a);
    if (Asker* b = w.At(q.pos))
      if (const uint32_t at = b->c.ImageAt(q.pos); at != kNone) MembersAt(q, *b, at, out, limit);
    if (out.empty()) MembersAt(q, a, q.pos, out, limit);
  }

  static void MembersAt(const Query& q, Asker& a, uint32_t pos, std::vector<Target>& out, size_t limit) {
    Check& c = a.c;
    const Info& in = c.B();
    const Unit& u = *in.u;
    const string& text = *in.text;
    uint32_t p = std::min<uint32_t>(pos, (uint32_t)text.size());
    auto word = [&](char ch) { return isalnum((unsigned char)ch) || ch == '_' || (unsigned char)ch >= 0x80; };
    uint32_t k = p;
    while (k && word(text[k - 1])) k--;  // (a name that is begun)
    if (k && (text[k - 1] == '.' || (text[k - 1] == ':' && k > 1 && text[k - 2] == ':')) && !(k > 1 && text[k - 1] == '.' && text[k - 2] == '.')) p = k;
    const bool dot = p && text[p - 1] == '.' && !(p > 1 && text[p - 2] == '.'), path = p > 1 && text[p - 1] == ':' && text[p - 2] == ':';
    std::unordered_set<string> have;
    const Item scope = a.ScopeOf(p ? p - 1 : 0), module = c.ModuleOf(scope.f, scope.d);
    const uint32_t crate = c.CrateOf(c.body());
    auto put = [&](sv name, const Item& i, bool shadow = true) {
      if (out.size() >= limit || i.k != Item::Decl || name.empty() || name == "_" || (IsMade(i.f) && name.starts_with("__const_")) || (shadow && !have.insert(string(name)).second)) return;
      Target t = a.At(i, true);
      t.ident = name, t.label = c.Label(i);
      out.push_back(std::move(t));
    };
    auto seen = [&](const Item& m) {
      const Decl& d = c.D(m);
      if (d.flags & F_Off) return false;
      if (d.flags & F_Private) {
        const Item home = c.ModuleOf(m.f, d.parent);
        Item x = module;
        for (int n = 0; x && n < 30; n++, x = c.ParentModule(x))
          if (x == home) return true;
        return false;
      }
      return !(d.flags & F_Internal) || c.CrateOf(m.f) == crate;
    };
    auto ofType = [&](T t, bool methods) {  // methods: only those
      std::vector<T> steps;
      if (methods) c.Steps(t, steps);
      else if (c.Shallow(t)) steps.push_back(c.Shallow(t));
      Items traits;
      c.InScope(scope, {}, traits);
      auto seenStd = [&](const Item& tr) {
        auto k = c.project->Get(c.CrateOf(tr.f));
        return k && k->std;
      };
      // What the way to a step allows: its value can be taken, it can be changed, or only looked at.
      enum Way { Own, Change, Look } way = Own;
      T last = nullptr;
      const Item mut = methods ? c.Known("core::ops::DerefMut") : Item();
      for (T s : steps) {
        if (c.Stop()) break;
        const bool holderOwn = way == Own;
        if (last) {
          if (last->k == TK::Ref) {
            way = last->lit && way != Look ? Change : Look;
          } else if (last->k == TK::Adt || last->k == TK::Param || last->k == TK::Opaque || last->k == TK::Proj) {
            if (way == Own && !(last->k == TK::Adt && c.NameOf(last->def) == "Box")) way = Change;
            Bound b;
            b.trait = mut;
            if (way == Change && mut && c.Implements(last, b) == Tri::No) way = Look;
          }
        }
        const T holder = last;
        last = s;
        bool copy = way == Own;
        if (methods && !copy) {
          Bound b;
          b.trait = c.Known("core::marker::Copy");
          copy = b.trait && c.Implements(s, b) == Tri::Yes;
        }
        auto allowed = [&](const Item& m) {
          const Info& o = *c.File(m.f);
          switch (KindOfSelf(o, m.d)) {
            case S_Value: return copy;
            case S_Ref: return true;
            case S_Mut: return way != Look;
            case S_Other: {  // self: Box<Self>, Pin<&mut Self>, &mut &Self: only on such a one
              const auto [b, e] = o.Kids(m.d);
              for (auto k = b; k != e; ++k) {
                const Decl& p = o.u->decls[*k];
                if (p.kind != DeclKind::Param) continue;
                TypeId t = p.type;
                int refs = 0;
                bool mut = false;  // (the inner one)
                for (; t && o.u->types[t].kind == TypeKind::Ref; t = o.u->types[t].a) refs++, mut = o.u->types[t].name != 0;
                const sv n = o.S(o.u->types[t].name);
                if (n == "Self") return refs < 2 || (holder && holder->k == TK::Ref && (holder->lit != 0) == mut);
                return (refs || holderOwn) && holder && holder->k == TK::Adt && c.NameOf(holder->def) == n;
              }
              return false;
            }
            default: return false;
          }
        };
        if (methods && s->k == TK::Adt && c.Is(s->def, DeclKind::Struct)) {
          const Info& o = *c.File(s->def.f);
          const auto [b, e] = o.Kids(s->def.d);
          for (auto f = b; f != e; ++f)
            if (o.u->decls[*f].kind == DeclKind::Field && seen({Item::Decl, s->def.f, *f})) put(o.S(o.u->decls[*f].name), {Item::Decl, s->def.f, *f});
        }
        // Its own bounds: Option<T>::as_deref needs T: Deref, Iterator::rev needs Self: DoubleEndedIterator.
        auto holds = [&](const Item& m, Subst sub) {
          std::vector<Pred> ps;
          c.PredsOf(m, ps);
          if (ps.empty()) return true;
          std::vector<DeclId> own;
          c.TypeChildren(m, own);
          for (DeclId d : own) sub.v.push_back({{Item::Decl, m.f, d}, c.Fresh()});
          bool ok = true;
          c.Trial([&] {
            for (auto& p : ps) {
              const T t = c.Shallow(c.Apply(p.t, sub));
              if (!t || c.Vague(t)) continue;
              Bound q = p.b;
              for (T& a : q.args) a = c.Apply(a, sub);
              for (auto& [n, a] : q.assoc) a = c.Apply(a, sub);
              if (c.Implements(t, q, nullptr, 1) == Tri::No) return ok = false;
            }
            return false;
          });
          return ok;
        };
        auto from = [&](const Item& of, bool all, const Subst& sub = {}) {
          c.EachMember(of, [&](const Item& m) {
            const Decl& d = c.D(m);
            if (d.kind != DeclKind::Method && !(!methods && (d.kind == DeclKind::Field || d.kind == DeclKind::TypeAlias))) return;
            if (methods && (!allowed(m) || c.NameOf(m).starts_with("__") || (c.NameOf(m) == "drop" && c.NameOf(of) == "Drop"))) return;
            if (!all && !seen(m)) return;
            if (methods && !have.count(string(c.NameOf(m))) && !sub.v.empty()) {
              Subst s2 = sub;
              c.Also(m, of, s2);
              if (!holds(m, std::move(s2))) return;
            }
            put(c.NameOf(m), m);
          });
        };
        std::vector<Bound> bs;
        c.BoundsOf(s, bs);
        for (auto& b : bs) from(b.trait, true);
        if (s->k != TK::Param && s->k != TK::Opaque && s->k != TK::Proj && s->k != TK::Ref && s->k != TK::Var && s->k != TK::Tuple)
          c.ImplsFor(0, c.HeadOf(s), {}, s, [&](const Item& i) {
            Subst sub;
            Tri sure = Tri::Yes;
            if (c.Trial([&] { return c.FitImpl(i, s, nullptr, sub, sure, 1); }, true)) from(i, false, sub);
            return !c.Stop();
          });
        for (auto& tr : traits) {
          Bound b;
          b.trait = tr;
          std::vector<DeclId> ps;
          for (size_t n = c.TypeChildren(tr, ps); n--;) b.args.push_back(c.Fresh());
          Tri is = Tri::No;
          c.Trial([&] {
            is = c.Implements(s, b);
            return false;
          });
          T of = s;
          while (of && of->k == TK::Ref) of = c.Shallow(of->a);
          if (is == Tri::Maybe && of && of->k == TK::Prim && (c.NameOf(tr) == "IntoIterator" || c.NameOf(tr) == "Extend")) continue;
          if (is != Tri::No) {
            Subst sub;
            sub.v.push_back({tr, s});
            for (size_t n = 0; n < ps.size() && n < b.args.size(); n++) sub.v.push_back({{Item::Decl, tr.f, ps[n]}, b.args[n]});
            from(tr, true, sub);
          } else if (methods && s->k != TK::Ref && (c.NameOf(tr) == "IntoIterator" || !seenStd(tr))) {  // impl Trait for &Type
            const T by = c.MakeRef(s, false);
            c.Trial([&] {
              is = c.Implements(by, b);
              return false;
            });
            if (is == Tri::Yes)
              c.EachMember(tr, [&](const Item& m) {
                if (c.D(m).kind == DeclKind::Method && KindOfSelf(*c.File(m.f), m.d) == S_Value) put(c.NameOf(m), m);
              });
          }
        }
      }
    };
    if (dot) {
      uint32_t end = p - 1;
      while (end && isspace((unsigned char)text[end - 1])) end--;
      ExprId best = 0;
      for (ExprId e = 1; e < u.exprs.size(); e++) {
        const Expr& x = u.exprs[e];
        if (x.span.end() != end || !x.span.len || x.op == kBind) continue;
        const bool post = x.kind == ExprKind::Name || x.kind == ExprKind::Member || x.kind == ExprKind::Call || x.kind == ExprKind::Index || x.kind == ExprKind::Literal ||
                          x.kind == ExprKind::Array || x.kind == ExprKind::Await || x.kind == ExprKind::New || x.kind == ExprKind::Tuple || x.kind == ExprKind::Switch || x.kind == ExprKind::Cond ||
                          (x.kind == ExprKind::Unary && (x.op == kTry || x.op == Op::None));
        if (post && (!best || x.span.pos < u.exprs[best].span.pos)) best = e;
      }
      if (!best) return;
      const T t = c.Closed(best);
      if (t && t->k != TK::Var) ofType(t, true);
      return;
    }
    if (path) {
      uint32_t end = p - 2;
      if (end && text[end - 1] == '>') {  // Vec::<u8>::, <T as Tr>::
        for (TypeId t = 1; t < u.types.size(); t++)
          if (u.types[t].kind == TypeKind::Index && u.types[t].span.end() == end) {
            Bound b;
            if (c.LowerBound(c.body(), u.types[t].b, scope, b)) ofTrait(a, b.trait, put);
            return;
          }
      }
      const Ref* r = nullptr;
      for (auto& x : u.refs)
        if (x.span.end() == end) r = &x;
      if (!r) return;
      Answer x;
      if (r->kind == RefKind::Type) {
        a.OfType(r->id, x);
      } else if (r->kind == RefKind::Expr) {
        Found f;
        const Item s2 = a.ScopeOf(r->span.pos);
        if (c.Resolve(c.PathOfExpr(u, r->id), s2, N_Type, r->span.pos, f)) x.items = f.items, x.type = f.type;
      }
      if (x.items.empty() && !x.type) return;
      const Item i = x.items.empty() ? Item() : x.items[0];
      if (i && c.IsModule(i)) {
        c.Everything(i, module, [&](sv name, const Item& m) {
          if (m.k != Item::Use) return put(name, m);
          for (uint8_t ns : {N_Type, N_Value, N_Macro}) {
            Items v;
            c.UseTarget(m.f, m.d, ns, v);
            if (!v.empty()) return put(name, v[0]);
          }
        });
        return;
      }
      if (c.Is(i, DeclKind::Interface)) return ofTrait(a, i, put);
      T t = x.type ? x.type : c.TypeOfItem(i, nullptr);
      t = c.Shallow(t);
      if (t && t->k == TK::Adt && c.Is(t->def, DeclKind::Enum)) {
        const Info& o = *c.File(t->def.f);
        const auto [b, e] = o.Kids(t->def.d);
        for (auto f = b; f != e; ++f)
          if (o.u->decls[*f].kind == DeclKind::EnumMember) put(o.S(o.u->decls[*f].name), {Item::Decl, t->def.f, *f});
      }
      ofType(t, false);
      return;
    }
    // names that can be used here
    {  // Type { | }: its fields come first
      ExprId lit = 0;
      for (ExprId e = 1; e < u.exprs.size(); e++) {
        const Expr& x = u.exprs[e];
        if ((x.kind == ExprKind::New || (x.kind == ExprKind::Cast && x.op == kBind)) && x.type && x.span.pos < p && p < x.span.end() && u.types[x.type].span.end() < p && (!lit || x.span.len <= u.exprs[lit].span.len)) lit = e;
      }
      uint32_t z = p;
      while (z && word(text[z - 1])) z--;
      while (z && isspace((unsigned char)text[z - 1])) z--;
      if (lit && z && (text[z - 1] == '{' || text[z - 1] == ',')) {
        // (nothing else with braces, parentheses or a value of its own between)
        int depth = 0;
        for (uint32_t i = u.types[u.exprs[lit].type].span.end(); i < z; i++) depth += strchr("({[", text[i]) ? 1 : strchr(")}]", text[i]) ? -1 : 0;
        const Item shape = depth == 1 ? c.Shape(u.exprs[lit].type, nullptr) : Item();
        if (shape) {
          const Info& o = *c.File(shape.f);
          const auto [b, e] = o.Kids(shape.d);
          for (auto f = b; f != e; ++f)
            if (o.u->decls[*f].kind == DeclKind::Field && o.u->decls[*f].nameSpan.len && seen({Item::Decl, shape.f, *f})) put(o.S(o.u->decls[*f].name), {Item::Decl, shape.f, *f});
        }
      }
    }
    DeclId fn = kNone;
    for (DeclId d = scope.d; d != kNone && fn == kNone; d = u.decls[d].parent)
      if (IsFn(u.decls[d].kind) && u.decls[d].name) fn = d;
    std::vector<DeclId> locals;
    for (auto& [h, d] : in.locals)
      if (u.decls[d].kind != DeclKind::Label && u.decls[d].visible.has(pos) && c.SameHand(u.decls[d].nameSpan.pos, k) && (fn == kNone || u.decls[d].span.pos >= u.decls[fn].span.pos)) locals.push_back(d);
    std::sort(locals.begin(), locals.end(), std::greater<>());
    for (DeclId d : locals) put(in.S(u.decls[d].name), {Item::Decl, c.body(), d});
    for (Item i = scope; i && i.d != kNone && i != module; i = c.Up(i)) {
      const Info& o = *c.File(i.f);
      const auto [b, e] = o.Kids(i.d);
      for (auto f = b; f != e; ++f) {
        const Decl& x = o.u->decls[*f];
        if ((x.kind == DeclKind::TypeParam && !(x.flags & F_Lifetime)) || (IsBlock(o.u->decls[i.d]) && x.name && x.kind != DeclKind::Local)) put(o.S(x.name), {Item::Decl, i.f, *f});
      }
    }
    auto all = [&](sv name, const Item& m) {
      if (m.k != Item::Use) return put(name, m);
      if (have.count(string(name))) return;
      for (uint8_t ns : {N_Type, N_Value, N_Macro}) {
        Items v;
        c.UseTarget(m.f, m.d, ns, v);
        if (!v.empty()) return put(name, v[0]);
      }
    };
    for (DeclId d = scope.d; d != kNone && d != module.d; d = u.decls[d].parent)
      if (IsBlock(u.decls[d])) c.Everything({Item::Decl, c.body(), d}, {Item::Decl, c.body(), d}, all);
    c.Everything(module, module, all);
    auto macros = [&](FileId f, auto&& self, int n) -> void {  // #[macro_use] mod macros;
      const Info* o = c.File(f);
      if (!o || n > 2) return;
      for (DeclId d = 0; d < o->u->decls.size(); d++) {
        const Decl& x = o->u->decls[d];
        if (x.flags & F_Off) continue;
        if (x.kind == DeclKind::Macro && x.name && !(x.flags & F_ByPath)) put(o->S(x.name), {Item::Decl, f, d});
        if (x.kind == DeclKind::Namespace && x.flags & F_MacroUse && x.flags & F_NoBody)
          if (const Item m = c.ModuleFile({Item::Decl, f, d}); m.d == kNone) self(m.f, self, n + 1);
      }
    };
    if (const Item root = c.RootOf(crate)) macros(root.f, macros, 0);
    std::vector<std::pair<string, uint32_t>> ex;
    c.project->Externs(crate, ex);
    for (auto& [n, id] : ex) put(n, c.RootOf(id));
    if (const Item pre = c.Known("std::prelude::rust_2021")) c.Everything(pre, module, all);
  }

  void DropCaches() const override { Store::Drop(), Project::Drop(); }

 private:
  static void ofTrait(Asker& a, const Item& trait, const std::function<void(sv, const Item&, bool)>& put) {
    std::vector<Bound> all{{trait, {}, {}}};
    a.c.Supers(all, nullptr);
    for (auto& b : all) {
      const Info& o = *a.c.File(b.trait.f);
      const auto [x, e] = o.Kids(b.trait.d);
      for (auto f = x; f != e; ++f)
        if (o.u->decls[*f].kind != DeclKind::TypeParam) put(o.S(o.u->decls[*f].name), {Item::Decl, b.trait.f, *f}, true);
    }
  }
  static thread_local std::vector<string> later_;
};
thread_local std::vector<string> RustSema::later_;

}  // namespace
}  // namespace lang::rust

namespace lang {
const Semantics* RustSemantics() {
  static const rust::RustSema s;
  return &s;
}
}  // namespace lang
