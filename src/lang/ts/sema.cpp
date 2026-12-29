// The TypeScript / JavaScript resolver: the questions of sema.h.
//
// One question makes one Ctx (check.h), which holds everything it works out and is thrown away with it. What outlives
// a question (info.cpp): tables beside the Units of the files looked at, the table of global names, answers of the
// file system (modules.cpp); all bounded, none tied to a Ctx.
//
//  - Declarations are named by the stub of their file where that has them (DH), so that the same thing found from the
//    bodies of its own file and from the stub, from another file, is equal. Merged declarations (interfaces, a function
//    and a namespace, overloads) are one symbol: a list of declarations (symbols.cpp).
//  - Types (eval.cpp) are hash-consed nodes. A written type is read with an environment, what the type parameters around
//    it stand for, and object types keep that instead of being copied: a member's type is worked out when it is asked
//    for. That keeps lib.dom.d.ts and generic libraries cheap: only what a chain touches is ever looked at.
//  - Err is "not known", unlike any. It goes through everything made from it, and a look-up in it says Maybe: that is
//    how a missing package leads to no answer, not to a wrong one.
//  - Calls (calls.cpp): the signatures that take that many arguments, then those whose parameters the arguments can be
//    given to; the first that certainly fits is the one, as in TypeScript, as long as none before it was uncertain.
//    Functions among the arguments are only compared by their form, never by what they return: looking into them for
//    each overload multiplies with every nested call.
//  - What is inferred while a signature is being tried is forgotten with it (Memo, infer.cpp).
#include "check.h"
#include "keys.h"

namespace lang::ts {

namespace {

struct What {
  std::vector<DH> d;                       // where a click leads
  std::vector<DH> also;                    // for "find references": other declarations it stands for as well
  std::vector<Target> made;                // targets that are no declarations: files, import bindings
  S sym = 0;
  EH e;                                    // it is a use in an expression
  Prop prop;                               // it is a member, found in `owner`
  T owner = 0;
  bool isProp = false;
  Call call;                               // it is called: the signatures that fit
  uint32_t imp = kNone;                    // it is (or goes through) that import of the file
  bool value = true;                       // used as a value
};

class Ask : public Ctx {
 public:
  Ask(const Query& q, uint64_t steps) : Ctx(*q.ws, q.cancel) {
    maxSteps = steps;
    home = FileOf(q.file);
    if (home != kNone) strictNull = Opt(home).strictNull || files[home].stub->js;
  }
  bool Ok() { return home != kNone && BodyOf(home); }
  const Unit& Un() { return *files[home].body->u; }

  int RefAt(uint32_t pos) {
    const auto& r = Un().refs;
    auto it = std::upper_bound(r.begin(), r.end(), pos, [](uint32_t p, const lang::Ref& x) { return p < x.span.pos; });
    if (it == r.begin()) return -1;
    --it;
    return pos <= it->span.end() ? (int)(it - r.begin()) : -1;
  }

  void Put(std::vector<DH>& v, DH d) {
    d = Canon(d);
    if (std::find(v.begin(), v.end(), d) == v.end()) v.push_back(d);
  }
  void PutSym(std::vector<DH>& v, S s) {
    for (DH d : std::vector<DH>(syms[s].d)) Put(v, d);
  }
  static Target FileTarget(FileId f) {
    Target t;
    t.file = f, t.kind = DeclKind::Namespace;
    return t;
  }
  Target MadeAt(const Prop& q) {
    Target t;
    const Expr& x = E(q.at);
    t.file = files[q.at.f].id, t.name = x.nameSpan, t.whole = x.span, t.kind = DeclKind::Field, t.label = q.name;
    return t;
  }
  // A symbol as what a name leads to.
  void Lead(What& w, S s) {
    w.sym = s;
    if (!s) return;
    if (syms[s].mod != kNone) {
      Target t = FileTarget(syms[s].mod);
      t.label = PathNameOf(syms[s].mod);
      w.made.push_back(t);
    } else if (syms[s].at) {
      w.isProp = true, w.prop.at = syms[s].at, w.prop.type = syms[s].type, w.prop.hasType = true, w.prop.name = U(w.prop.at).atoms[E(w.prop.at).name];
      w.sym = 0;
      w.made.push_back(MadeAt(w.prop));
    } else {
      PutSym(w.d, s);
      Follow(w);
    }
  }
  // exports.a = b, exports.a = m.b: what stands on the right, and not the assignment
  void Follow(What& w) {
    for (int i = 0; i < 5 && w.d.size() == 1; i++) {
      const Decl& x = D(w.d[0]);
      if (x.kind != DeclKind::Variable || !(x.flags & F_Exported) || !(x.flags & F_Implicit) || !files[w.d[0].f].stub->js) return;
      const EH v = ValueOf(w.d[0]);
      if (!v) return;
      const Expr& e = E(v);
      std::vector<DH> to;
      const string name(U(v).atoms[e.name]);
      if (e.kind == ExprKind::Name) {
        if (const S s = Lookup(v.f, true, name, e.span.pos, mValue).sym) PutSym(to, s);
      } else if (e.kind == ExprKind::Member && e.a) {
        std::vector<Prop> p;
        if (GetProp(NonNull(TypeOfExpr({v.f, e.a})), name, p) == Tri::Yes)
          for (auto& q : p)
            if (q.sym) PutSym(to, q.sym);
      }
      if (to.empty() || to == w.d) return;
      Put(w.also, w.d[0]);
      w.d = std::move(to);
    }
  }
  string PathNameOf(FileId f) { return "\"" + ::Narrow(PathName(ws.PathOf(f))) + "\""; }

  // The declarations behind the signatures a call can mean, in place of all of them.
  void Called(What& w, EH call, const std::vector<DH>& all) {
    w.call = Resolve(call);
    std::vector<DH> v;
    const bool make = E(call).kind == ExprKind::New || E({call.f, E(call).a}).kind == ExprKind::Base;
    bool lost = w.call.sigs.empty();
    for (auto& s : w.call.open.empty() ? w.call.sigs : w.call.open) {
      if (s.d) Put(v, s.d);
      else if (!s.cls && !s.n) lost = true;
    }
    if (lost) {
      w.d = all;
      return;
    }
    bool in = true;  // the signatures are among the declarations of the name
    for (DH d : v) in = in && std::find(all.begin(), all.end(), d) != all.end();
    if (in && !v.empty() && !make) {
      w.d = v;
      return;
    }
    w.d = all;
    if (E(call).kind == ExprKind::Tag) return;
    for (DH d : v)
      if (D(d).kind == DeclKind::Constructor || (D(d).kind == DeclKind::Method && !D(d).name)) Put(w.d, d);
  }

  // The property of the type an object literal is expected to have.
  void Expected(What& w, DeclId prop) {
    const DeclId o = Un().decls[prop].parent;
    if (o == kNone) return;
    const ExprId x = files[home].body->ExprOf(o);
    if (!x) return;
    const string n = NameOf({home, prop | kBody});
    std::vector<DH> v;
    for (bool open : {true, false}) {
      if (!v.empty()) break;
      open_ = open;
      T c = NonNull(Contextual({home, x}));
      open_ = false;
      if (Y(c).k == K::Param) c = Apparent(c);
      if (Bad(c) || n.empty()) continue;
      c = Discriminate(c, {home, x});
    for (T a : Y(c).k == K::Union ? std::vector<T>(Y(c).args) : std::vector<T>{c}) {
      if (Y(a).k >= K::Any && Y(a).k <= K::EnumLit) continue;
      std::vector<Prop> p;
      if (GetProp(a, n, p) == Tri::No) continue;
      for (auto& q : p)
        if (q.sym && !OfObject(q.sym)) PutSym(v, q.sym);
    }
    }
    w.also.insert(w.also.end(), v.begin(), v.end());
  }
  bool OfObject(S s) {
    const DH p = Parent(First(s));
    return p && IsLib(p) && Name(p) == "Object";
  }

  void Member(What& w, T l, std::string_view name) {
    std::vector<Prop> p;
    l = NonNull(l);
    w.owner = l;
    const Tri r = GetProp(l, name, p);
    w.isProp = true;
    for (auto& q : p)
      if (q.sym) {
        if (!w.sym) w.prop = q, w.sym = q.sym;
        if (syms[q.sym].mod != kNone) Lead(w, q.sym);
        else PutSym(w.d, q.sym);
      } else if (q.at) {
        w.made.push_back(MadeAt(q));
        if (!w.prop.hasType) w.prop = q;
      }
    if (r == Tri::No && p.empty()) {
      DH ix;
      if (IndexSig(l, false, &ix) != tErr && ix) w.d.push_back(ix);
    }
  }

  // const x = require("y"), const { x } = require("y") below the file level (there it is an Import): what x is.
  S Required(DH d) {
    const DH b = files[home].stub->js && d.f == home ? ToBody(d) : DH();
    if (!b || (D(b).kind != DeclKind::Local && D(b).kind != DeclKind::Variable) || !D(b).init) return 0;
    EH i{home, D(b).init};
    string spec, name;
    bool dyn = false;
    if (E(i).kind == ExprKind::Member && E(i).a) name = U(i).atoms[E(i).name], i.id = E(i).a;
    if (!RequireArg(i, spec, dyn) || dyn) return 0;
    const S m = Module(home, spec, true);
    return !m ? 0 : name.empty() ? Whole(m) : Export(m, name, mValue);
  }
  // module, module.exports: what this file exports, when that is one thing with a name
  void OwnExport(What& w) {
    if (!files[home].stub->js) return;
    const S mod = ModSym(files[home].id), s = Whole(mod);
    if (!s || s == mod || syms[s].d.empty()) return;
    const DH d = First(s);  // something without a name: this very assignment, not another one of the file
    if (Name(d) == "export=" && (D(d).nameSpan.end() < E(w.e).span.pos || D(d).nameSpan.pos > E(w.e).span.end())) return;
    PutSym(w.d, s);
  }
  // module.exports = { a }: a, not the entry in there
  void Through(What& w) {
    if (w.d.size() != 1 || D(w.d[0]).kind != DeclKind::Property || !files[w.d[0].f].stub->js) return;
    const DH o = Parent(w.d[0]), v = o ? Parent(o) : DH();
    if (!v || Name(v) != "export=") return;
    const DH b = ToBody(w.d[0]);
    if (!b || !D(b).init || E({b.f, D(b).init}).kind != ExprKind::Name || E({b.f, D(b).init}).span.pos != D(b).nameSpan.pos) return;
    const S s = Lookup(b.f, true, Name(b), D(b).nameSpan.pos, mValue).sym;
    if (!s || syms[s].d.empty()) return;
    for (DH d : w.d) Put(w.also, d);
    w.d.clear();
    PutSym(w.d, s);
  }

  // User["name"]: the member. Such a name is no reference of the Unit. at: it, without the quotes.
  bool Indexed(TypeId i, Span& at, std::string_view* name = nullptr, What* w = nullptr) {
    const Unit& u = Un();
    const Type& t = u.types[i];
    if (t.kind != TypeKind::Index || !t.a || !t.b || u.types[t.b].kind != TypeKind::Literal) return false;
    const string& n = u.atoms[u.types[t.b].name];
    const Span q = u.types[t.b].span;
    if (n.size() < 3 || (n[0] != '"' && n[0] != '\'') || q.len != n.size() || n.find('\\') != n.npos) return false;
    at = {q.pos + 1, q.len - 2};
    if (name) *name = std::string_view(n).substr(1, n.size() - 2);
    if (w) {
      T l = TypeOfNode({home, t.a | kBody}, 0);
      if (Y(l).k == K::Param) l = Apparent(l);
      Member(*w, l, std::string_view(n).substr(1, n.size() - 2));
    }
    return true;
  }
  bool IndexedAt(uint32_t pos, Span& at, What& w) {
    for (TypeId i = 1; i < Un().types.size(); i++)
      if (Un().types[i].kind == TypeKind::Index && Un().types[i].span.has(pos) && Indexed(i, at) && pos >= at.pos && pos <= at.end()) return Indexed(i, at, nullptr, &w);
    return false;
  }

  // `use`: what one identifier refers to.
  What Refer(const lang::Ref& r) {
    What w;
    const Unit& u = Un();
    switch (r.kind) {
      case RefKind::Decl: {
        const Decl& x = u.decls[r.id];
        const DH d = FromBody(home, r.id);
        w.sym = SymOf(d);
        PutSym(w.d, w.sym);
        if (x.kind == DeclKind::Variable && (x.flags & F_Exported) && (x.flags & F_Implicit)) Follow(w);  // exports.a = m.a
        if (const S q = Required(d)) {
          w.also = w.d, w.d.clear();
          Lead(w, q);
          return w;
        }
        if (x.kind == DeclKind::Property || x.kind == DeclKind::Method) {
          if (x.parent != kNone && u.decls[x.parent].kind == DeclKind::Object && files[home].body->ExprOf(x.parent)) {
            Expected(w, r.id);
            if (!w.also.empty()) std::swap(w.d, w.also);
          }
        }
        if ((x.kind == DeclKind::Local || x.kind == DeclKind::Variable) && x.init) {  // const { a } = b
          EH i{home, x.init};
          if (E(i).kind == ExprKind::Binary && E(i).op == Op::Coalesce && E(i).a) i.id = E(i).a;
          if (E(i).kind == ExprKind::Member && E(i).nameSpan.pos == x.nameSpan.pos && E(i).nameSpan.len) {
            What m;
            Member(m, TypeOfExpr({home, E(i).a}), u.atoms[E(i).name]);
            if (!m.d.empty()) w.also = w.d, w.d = m.d;
          }
        }
        return w;
      }
      case RefKind::Expr: Expression(w, {home, r.id}); return w;
      case RefKind::Type: TypeRef(w, {home, r.id | kBody}); return w;
      case RefKind::Import: ImportRef(w, r.id, r.span); return w;
    }
    return w;
  }

  void Expression(What& w, EH e) {
    const Expr x = E(e);
    const Unit& u = Un();
    w.e = e;
    if (x.kind == ExprKind::Label) {
      for (DeclId d = 0; d < u.decls.size(); d++)
        if (u.decls[d].kind == DeclKind::Label && u.decls[d].name == x.name && u.decls[d].span.pos < x.span.pos && (u.decls[d].visible.empty() || u.decls[d].visible.has(x.span.pos))) w.d = {DH{home, d | kBody}};
      return;
    }
    const uint32_t o = OwnerOf(e);
    const EH up = (o & Body::Mask) == Body::Child ? EH{home, o & ~Body::Mask} : EH();
    const string name(u.atoms[x.name]);
    if (x.kind == ExprKind::Member) {
      if (!x.a) return;
      Member(w, TypeOfExpr({home, x.a}), name);
      if (w.d.empty() && w.made.empty() && name == "exports" && E({home, x.a}).kind == ExprKind::Name && u.atoms[E({home, x.a}).name] == "module" && up && E(up).kind == ExprKind::Assign && E(up).a == e.id) OwnExport(w);
      Through(w);
      Follow(w);
      if (up && Calls(up, e) && !w.d.empty()) Called(w, up, std::vector<DH>(w.d));
      return;
    }
    if (x.kind != ExprKind::Name) return;
    if (up && E(up).kind == ExprKind::Assign && E(up).a == e.id) {  // an attribute
      const uint32_t t = OwnerOf(up);
      if ((t & Body::Mask) == Body::Child && E({home, t & ~Body::Mask}).kind == ExprKind::Tag && IsAttribute({home, t & ~Body::Mask}, up)) {
        const EH tag{home, t & ~Body::Mask};
        const T c = JsxProps(tag);
        if (!Bad(c)) Member(w, c, name);
        if (w.d.empty() && w.made.empty()) {  // the attribute itself
          Target t;
          t.file = files[home].id, t.name = x.nameSpan, t.whole = E(up).span, t.kind = DeclKind::Property, t.label = name;
          w.made.push_back(std::move(t));
          w.prop.at = e, w.prop.name = name, w.prop.hasType = true, w.prop.type = E(up).b ? TypeOfExpr({home, E(up).b}) : tTrue;
        }
        return;
      }
    }
    if (((up && E(up).kind == ExprKind::Tag) || !up) && Tag(up, e) && !name.empty() && ((name[0] >= 'a' && name[0] <= 'z') || name.find('-') != name.npos)) {
      if (const S s = JsxIntrinsic(home, name)) Lead(w, s), w.isProp = true, w.prop.sym = s;
      return;
    }
    Found r = Lookup(home, true, name, x.span.pos, mValue);
    if (!r.sym && !r.imp) r = Lookup(home, true, name, x.span.pos, mAll);
    if (!r.sym && !r.imp && name == "module") {
      const uint32_t o2 = up ? OwnerOf(up) : 0;
      if (up && E(up).kind == ExprKind::Member && (o2 & Body::Mask) == Body::Child && E({home, o2 & ~Body::Mask}).kind == ExprKind::Assign && E({home, o2 & ~Body::Mask}).a == up.id) OwnExport(w);
      return;
    }
    if (!r.sym && r.imp) {
      const S any = Import1(home, true, r.imp - 1, mAll);
      if (any) r.sym = any;
    }
    if (r.imp) w.imp = r.imp - 1;
    if (!r.sym) {
      if (r.imp) Binding(w, r.imp - 1);
      return;
    }
    if (!syms[r.sym].d.empty())
      if (const S q = Required(First(r.sym))) {
        for (DH d : std::vector<DH>(syms[r.sym].d)) Put(w.also, d);
        r.sym = q;
      }
    Lead(w, r.sym);
    if (up && Calls(up, e) && !w.d.empty()) Called(w, up, std::vector<DH>(w.d));
    if ((o & Body::Mask) == Body::Init) {  // { a }
      const Decl& p = u.decls[o & ~Body::Mask];
      if (p.kind == DeclKind::Property && p.nameSpan.pos == x.nameSpan.pos) {
        What v;
        Expected(v, o & ~Body::Mask);
        for (DH d : v.also) Put(w.d, d);
        Put(w.also, FromBody(home, o & ~Body::Mask));
      }
    }
  }
  bool Calls(EH up, EH e) {
    const ExprKind k = E(up).kind;
    return E(up).a == e.id && (k == ExprKind::Call || k == ExprKind::New || (k == ExprKind::Tag));
  }
  // the name of the element, of its end tag too
  bool Tag(EH up, EH e) {
    if (up && E(up).a == e.id) return true;
    const std::string_view s = *files[home].body->text;
    const uint32_t p = E(e).span.pos;
    return p >= 2 && s[p - 1] == '/' && s[p - 2] == '<';
  }

  void Binding(What& w, uint32_t i) {
    const Import& m = Un().imports[i];
    Target t;
    t.file = files[home].id, t.name = m.aliasSpan, t.whole = m.span, t.kind = DeclKind::Variable;
    t.label = "import " + string(Un().atoms[m.alias]);
    w.made.push_back(std::move(t));
  }

  // Below "typeof": a value.
  bool UnderTypeof(TypeId t) {
    const auto& ts = Un().types;
    for (auto& x : ts)
      if (x.kind == TypeKind::TypeOf)
        for (TypeId a = x.a; a; a = ts[a].kind == TypeKind::Qualified ? ts[a].a : 0)
          if (a == t) return true;
    return false;
  }
  T ValueOfPath(NH n) {
    if (!n) return tErr;
    const Type& t = N(n);
    const std::string_view name = U(n).atoms[t.name];
    if (t.kind == TypeKind::Import) {
      const S m = Module(home, name, false);
      return m ? TypeOfSym(Whole(m)) : tErr;
    }
    if (t.kind == TypeKind::Qualified) return PropType(ValueOfPath(Sub(n, t.a)), name);
    const S s = Lookup(home, true, name, t.nameSpan.pos, mValue).sym;
    return s ? TypeOfSym(s) : tErr;
  }

  void TypeRef(What& w, NH n) {
    const Type t = N(n);
    const Unit& u = Un();
    const string name(u.atoms[t.name]);
    w.value = false;
    switch (t.kind) {
      case TypeKind::Import: {
        if (const S m = Module(home, name, false)) Lead(w, m);
        return;
      }
      case TypeKind::Predicate: {
        const S s = Lookup(home, true, name, t.nameSpan.pos, mValue).sym;
        if (s) Lead(w, s), w.value = true;
        return;
      }
      case TypeKind::Named: {
        Target x;
        x.file = files[home].id, x.name = t.nameSpan, x.whole = t.span, x.kind = DeclKind::Property, x.label = name;
        w.made.push_back(std::move(x));
        return;
      }
      case TypeKind::Qualified: {
        if (UnderTypeof(n.id & ~kBody)) {
          w.value = true;
          Member(w, ValueOfPath(Sub(n, t.a)), name);
          return;
        }
        const S l = TypeName(Sub(n, t.a), mNamespace);
        if (!l) {  // class A extends obj.B
          const T v = ValuePath1(Sub(n, t.a));
          if (!Bad(v)) Member(w, v, name);
          return;
        }
        S s = InNamespace(l, name, IsLeft(n.id & ~kBody) ? mNamespace : mType);
        if (!s) s = InNamespace(l, name, mAll);
        Lead(w, s);
        return;
      }
      case TypeKind::Name: {
        uint8_t m = UnderTypeof(n.id & ~kBody) ? mValue : IsLeft(n.id & ~kBody) ? mNamespace : mType;
        w.value = m == mValue;
        Found r = Lookup(home, true, name, t.nameSpan.pos, m);
        if (!r.sym && !(r.imp && !Import1(home, true, r.imp - 1, mAll))) {
          const Found v = Lookup(home, true, name, t.nameSpan.pos, mAll);
          if (v.sym || v.imp) r = v;
        }
        if (r.imp) w.imp = r.imp - 1;
        if (r.sym) Lead(w, r.sym);
        else if (r.imp) Binding(w, r.imp - 1);
        return;
      }
      default: return;
    }
  }
  bool IsLeft(TypeId t) {
    for (auto& x : Un().types)
      if (x.kind == TypeKind::Qualified && x.a == t) return true;
    return false;
  }
  T ValuePath1(NH n) {
    if (!n) return tErr;
    const string name(U(n).atoms[N(n).name]);
    if (N(n).kind == TypeKind::Name) {
      const S s = Lookup(home, true, name, N(n).nameSpan.pos, mValue).sym;
      return s ? TypeOfSym(s) : tErr;
    }
    return N(n).kind == TypeKind::Qualified ? PropType(ValuePath1(Sub(n, N(n).a)), name) : tErr;
  }

  // "./data.json", "./style.css": the file, when the workspace knows it
  void OtherFile(What& w, const string& spec) {
    if (spec.empty() || spec[0] != '.') return;
    const FileId f = ws.FileAt(FullPath(PathJoin(PathParent(files[home].path), NormPath(::Widen(spec)))));
    if (f != kNone) w.made.push_back(FileTarget(f));
  }

  void ImportRef(What& w, uint32_t i, Span at) {
    const Import m = Un().imports[i];
    w.imp = i, w.value = false;
    if (at.pos == m.moduleSpan.pos && m.moduleSpan.len) {
      const string spec(Un().atoms[m.module]);
      S s = 0;
      if (m.kind == ImportKind::Include) {
        wstring p = m.flags & I_System ? m.flags & I_Global ? PathJoin(mods->LibDir(files[home].path), L"lib." + Lower(::Widen(spec)) + L".d.ts") : mods->ResolveTypes(files[home].path, spec)
                                       : FullPath(PathJoin(PathParent(files[home].path), NormPath(::Widen(spec))));
        const FileId f = p.empty() ? kNone : ws.FileAt(p);
        if (f != kNone) w.made.push_back(FileTarget(f));
        return;
      }
      s = Module(home, spec, m.flags & I_Global);
      Lead(w, s);
      if (!s) OtherFile(w, spec);
      return;
    }
    S s = Import1(home, true, i, mAll);
    if (m.kind == ImportKind::All && s && !w.made.size()) {
      Lead(w, s);
      return;
    }
    if (s) {
      Lead(w, s);
      return;
    }
    Binding(w, i);
  }

  // ---- answers
  string Label(DH d) {
    const Decl& x = D(d);
    string n(Name(d));
    if (x.kind == DeclKind::Constructor) n = "constructor";
    if (x.kind == DeclKind::Indexer) n = "[index]";
    if (n.empty() && x.kind == DeclKind::Method) n = "(call)";
    if (n.empty() && (x.flags & F_DefaultExport)) n = "default";
    for (DH p = Parent(d); p; p = Parent(p)) {
      const DeclKind k = D(p).kind;
      if (k != DeclKind::Class && k != DeclKind::Interface && k != DeclKind::Namespace && k != DeclKind::Enum && !(k == DeclKind::Function && x.kind == DeclKind::Field)) break;
      if (!Name(p).empty() && Name(p) != "global") n = string(Name(p)) + "." + n;
    }
    const char* word = x.kind == DeclKind::Function ? "function " : x.kind == DeclKind::Class ? "class " : x.kind == DeclKind::Interface ? "interface "
                       : x.kind == DeclKind::TypeAlias ? "type " : x.kind == DeclKind::Enum ? "enum " : x.kind == DeclKind::Namespace ? "namespace " : "";
    n = word + n;
    if (x.kind == DeclKind::Function || x.kind == DeclKind::Method || x.kind == DeclKind::Constructor) {
      n += "(";
      bool first = true;
      for (DeclId k : Kids(d)) {
        const DH p{d.f, k | (d.id & kBody)};
        if (D(p).kind != DeclKind::Param || (D(p).flags & F_Implicit)) continue;
        if (!first) n += ", ";
        first = false;
        if (D(p).flags & F_Rest) n += "...";
        n += Name(p).empty() ? std::string_view("{..}") : Name(p);
        if (D(p).flags & F_Optional) n += "?";
        if (D(p).type) {
          const string t = NodeText({p.f, D(p).type | (p.id & kBody)}, 0);
          if (!t.empty()) n += ": " + t;
        }
      }
      n += ")";
    }
    return n;
  }
  // A written type, short: for lists.
  string NodeText(NH n, int depth) {
    if (!n || depth > 4) return "..";
    const Type& t = N(n);
    const string name(U(n).atoms[t.name]);
    auto list = [&](const char* sep) {
      string s;
      for (uint32_t i = 0; i < t.args.count && s.size() < 80; i++) s += (i ? sep : "") + NodeText(Sub(n, U(n).lists[t.args.first + i]), depth + 1);
      return s;
    };
    switch (t.kind) {
      case TypeKind::Prim: case TypeKind::Literal: return name;
      case TypeKind::Name: return name + (t.args.count ? "<" + list(", ") + ">" : "");
      case TypeKind::Qualified: return NodeText(Sub(n, t.a), depth) + "." + name + (t.args.count ? "<" + list(", ") + ">" : "");
      case TypeKind::Array: return NodeText(Sub(n, t.a), depth + 1) + "[]";
      case TypeKind::Union: return list(" | ");
      case TypeKind::Intersection: return list(" & ");
      case TypeKind::Tuple: return "[" + list(", ") + "]";
      case TypeKind::Function: return "(..) => " + NodeText(Sub(n, t.a), depth + 1);
      case TypeKind::Nullable: return NodeText(Sub(n, t.a), depth + 1) + "?";
      case TypeKind::KeyOf: return "keyof " + NodeText(Sub(n, t.a), depth + 1);
      case TypeKind::Object: return "{..}";
      default: return "..";
    }
  }
  Target ToTarget(DH d) {
    const Decl& x = D(d);
    Target t;
    t.file = files[d.f].id, t.name = x.nameSpan, t.whole = x.span, t.kind = x.kind, t.flags = x.flags, t.label = Label(d);
    if (!t.name.len) t.name = {x.span.pos, 0};  // nameless: its start
    return t;
  }
  void Out(const std::vector<DH>& v, std::vector<Target>& out) {
    for (DH d : v) out.push_back(ToTarget(d));
  }

  string HoverText(const What& w, const lang::Ref& r, DH& doc);
  bool Declared(DH d, string& out, const What& w, const lang::Ref* r);
  string PrintVar(T t) { return Y(t).k == K::Param ? PrintParam({Y(t).a, Y(t).b}, 0) : Print(t); }
  string Doc(DH d);
  void Closure(std::vector<DH>& v, bool up);
  void Derived(S s, bool all, std::vector<S>& out);
  void Siblings(std::vector<DH>& v, DH d);
  bool Accessible(const Prop& m, T recv, uint32_t pos, bool super);
  void Visible(uint32_t pos, std::vector<DH>& out, std::vector<Target>& made, size_t limit);
};

// ---------------------------------------------------------------- hover
// One line for a declaration.
bool Ask::Declared(DH d, string& out, const What& w, const lang::Ref* r) {
  const Decl x = D(d);
  const S s = SymOf(d);
  const string name(Name(d));
  Env env = 0;
  if (w.isProp && w.prop.sym == s) env = w.prop.env;
  auto type = [&]() -> T {
    if (w.e && r && r->kind == RefKind::Expr && E(w.e).kind != ExprKind::Label) {
      const uint32_t o = OwnerOf(w.e);
      const bool set = (o & Body::Mask) == Body::Child && E({home, o & ~Body::Mask}).kind == ExprKind::Assign && E({home, o & ~Body::Mask}).a == w.e.id;
      const bool attr = set && E(w.e).kind == ExprKind::Name && !Lookup(home, true, U(w.e).atoms[E(w.e).name], E(w.e).span.pos, mValue).sym;
      if (!attr && !(w.isProp && E(w.e).kind == ExprKind::Name)) {
        const T t = TypeOfExpr(w.e);
        if (!Bad(t)) return Regular(t);
      }
    }
    if (w.isProp && w.prop.sym == s) return Regular(TypeOfProp(w.prop));
    T t = TypeOfSym(s, env);
    if ((x.kind == DeclKind::Property || x.kind == DeclKind::Field) && (x.flags & F_Optional) && !Bad(t) && strictNull) t = Union({t, tUndefined});
    return Regular(t);
  };
  auto owner = [&]() -> string {
    const DH p = Parent(d);
    if (!p) return {};
    const DeclKind k = D(p).kind;
    if (k != DeclKind::Class && k != DeclKind::Interface && k != DeclKind::Function && k != DeclKind::Enum) return {};
    string o = FullName(SymOf(p));
    if (k == DeclKind::Function && o.empty()) return {};
    const std::vector<DH> tp = TypeParams(SymOf(p));
    if (!tp.empty() && k != DeclKind::Enum) {
      o += "<";
      for (size_t i = 0; i < tp.size(); i++) {
        const T a = EnvGet(env, tp[i].key());
        o += (i ? ", " : "") + (a == kNone ? string(Name(tp[i])) : Print(a));
      }
      o += ">";
    }
    return o + ".";
  };
  auto calls = [&](const string& head) {
    std::vector<Sig> g;
    if (!w.call.sigs.empty()) {
      g = w.call.sigs;
    } else {
      Sigs(TypeOfSym(s, env), false, g);
      for (auto& q : g)
        if (q.d == d) {
          g = {q};
          break;
        }
    }
    if (g.empty()) return false;
    std::vector<Sig> all;
    Sigs(TypeOfSym(s, env), false, all);
    for (size_t i = 0; i < g.size() && i < 8; i++) {
      if (!out.empty()) out += "\n";
      out += head + PrintSig(g[i], ": ");
      if (g.size() == 1 && all.size() > 1) out += " (+" + std::to_string(all.size() - 1) + (all.size() == 2 ? " overload)" : " overloads)");
    }
    return true;
  };
  string line;
  switch (x.kind) {
    case DeclKind::Class: {
      if (!w.call.sigs.empty()) {
        for (size_t i = 0; i < w.call.sigs.size() && i < 8; i++) {
          if (!out.empty()) out += "\n";
          Sig g = w.call.sigs[i];
          string targs;
          if (g.inferred && !g.args.empty()) {
            for (T a : g.args) targs += (targs.empty() ? "<" : ", ") + Print(Subst(a, g.inferred));
            targs += ">";
          }
          out += "constructor " + FullName(s) + targs + PrintSig(g, ": ");
        }
        return true;
      }
      line = string(x.flags & F_Abstract ? "abstract " : "") + "class " + FullName(s) + PrintTypeParams(s);
      break;
    }
    case DeclKind::Interface: line = "interface " + FullName(s) + PrintTypeParams(s); break;
    case DeclKind::Enum: line = string(x.flags & F_Const ? "const " : "") + "enum " + FullName(s); break;
    case DeclKind::Namespace: line = x.nameSpan.len == name.size() + 2 ? "module \"" + name + "\"" : "namespace " + FullName(s); break;
    case DeclKind::TypeAlias: {
      const DH dd = d;
      line = "type " + FullName(s) + PrintTypeParams(s) + " = ";
      const T t = TypeOfNode({dd.f, x.type | (dd.id & kBody)}, 0);
      line += Print(t);
      break;
    }
    case DeclKind::TypeParam: {
      const DH p = Parent(d);
      line = "(type parameter) " + PrintParam(d, 0);
      if (p && !Name(p).empty()) line += " in " + FullName(SymOf(p)) + (D(p).kind == DeclKind::Function || D(p).kind == DeclKind::Method ? "(..)" : PrintTypeParams(SymOf(p)));
      break;
    }
    case DeclKind::EnumMember: {
      const T v = EnumValue(d);
      line = "(enum member) " + owner() + name + (Bad(v) ? "" : " = " + Print(v));
      break;
    }
    case DeclKind::Function:
      if (calls(string(x.flags & F_Local ? "(local function) " : "function ") + (name.empty() ? "default" : FullName(s)))) return true;
      line = "function " + name;
      break;
    case DeclKind::Method: {
      if (!name.empty() && calls("(method) " + owner() + name + (x.flags & F_Optional ? "?" : ""))) return true;
      if (name.empty()) return false;
      line = "(method) " + owner() + name;
      break;
    }
    case DeclKind::Constructor: {
      Sig g;
      g.d = d, g.cls = SymOf(Canon2(Parent(d)));
      const string c = FullName(g.cls);
      line = "constructor " + c + PrintSig(g, ": ");
      break;
    }
    case DeclKind::Property: case DeclKind::Field: {
      const bool acc = x.flags & (F_Getter | F_Setter);
      line = string(acc ? x.flags & F_Getter ? "(getter) " : "(setter) " : "(property) ") + owner() + name + (x.flags & F_Optional ? "?" : "") + ": " + Print(type());
      break;
    }
    case DeclKind::Param: {
      const bool opt = (x.flags & F_Optional) && !(ToBody(d) && D(ToBody(d)).init);
      line = "(parameter) " + (name.empty() ? PatternText(d) : name) + (opt ? "?" : "") + ": " + PrintVar(type());
      break;
    }
    case DeclKind::Indexer: {
      line = "(index) " + owner() + "[key]: " + Print(TypeOfNode({d.f, x.type | (d.id & kBody)}, env));
      break;
    }
    case DeclKind::Label: line = "(label) " + name; break;
    case DeclKind::Object: return false;
    default: {
      const T t = type();
      string word = x.flags & F_Readonly ? "const " : "let ";
      if (!(x.flags & F_Readonly)) {
        const DH b = ToBody(d);
        if (b) {  // var?
          const std::string_view src = Src(b.f);
          size_t i = D(b).nameSpan.pos, n = 0;
          for (int depth = 0; i > 0 && n < 4000; n++) {
            const char c = src[--i];
            if (strchr(")]}", c)) depth++;
            else if (strchr("([{", c)) depth--;
            if (c == ';' || (depth < -4)) break;
            if (i >= 3 && depth <= 0 && src.substr(i - 3 + 1, 3) == "var" && i + 1 < src.size() && (uint8_t)src[i + 1] <= ' ' && (i < 3 || !isalnum((uint8_t)src[i - 3]))) {
              word = "var ";
              break;
            }
            if (i >= 3 && depth <= 0 && src.substr(i - 3 + 1, 3) == "let" && i + 1 < src.size() && (uint8_t)src[i + 1] <= ' ' && (i < 3 || !isalnum((uint8_t)src[i - 3]))) break;
          }
        } else if (files[d.f].stub->dts) {
          word = "var ";
        }
        if (word == "var " && x.kind == DeclKind::Local) word = "(local var) ";
      }
      line = word + (name.empty() || name == "export=" ? "default" : FullName(s)) + ": " + PrintVar(t);
    }
  }
  if (line.empty()) return false;
  if (!out.empty()) out += "\n";
  out += line;
  return true;
}

// The comment in front of a declaration, without its stars and with its tags in words.
string Ask::Doc(DH d) {
  Span sp = D(d).doc;
  if (sp.empty()) return {};
  const DH b = ToBody(d);
  if (!b) return {};
  sp = D(b).doc;
  const std::string_view text = Src(d.f);
  if (sp.end() > text.size()) return {};
  std::string_view s = text.substr(sp.pos, sp.len);
  if (s.starts_with("/**")) s.remove_prefix(3);
  else if (s.starts_with("/*")) s.remove_prefix(2);
  if (s.ends_with("*/")) s.remove_suffix(2);
  string r;
  bool blank = false;
  for (size_t i = 0; i <= s.size();) {
    size_t e = s.find('\n', i);
    if (e == s.npos) e = s.size();
    std::string_view l = s.substr(i, e - i);
    i = e + 1;
    while (!l.empty() && (uint8_t)l.back() <= ' ') l.remove_suffix(1);
    size_t k = 0;
    while (k < l.size() && (l[k] == ' ' || l[k] == '\t')) k++;
    if (k < l.size() && l[k] == '*') k++, k += k < l.size() && l[k] == ' ';
    else if (l.starts_with("///")) k = 3;
    else if (l.starts_with("//")) k = 2;
    l.remove_prefix(std::min(k, l.size()));
    if (l.empty()) {
      blank = !r.empty();
      continue;
    }
    if (!r.empty()) r += blank || l[0] == '@' ? (blank ? "\n\n" : "\n") : "\n";
    blank = false;
    string o(l);
    if (o[0] == '@') {
      const size_t w = o.find(' ');
      const string tag = o.substr(1, w == o.npos ? o.npos : w - 1);
      string rest = w == o.npos ? "" : o.substr(w + 1);
      if (!rest.empty() && rest[0] == '{') {  // the type is in the line above
        int depth = 0;
        size_t j = 0;
        for (; j < rest.size(); j++) {
          if (rest[j] == '{') depth++;
          if (rest[j] == '}' && --depth == 0) break;
        }
        if (j < rest.size()) rest = rest.substr(j + 1 + (j + 1 < rest.size() && rest[j + 1] == ' '));
      }
      if (tag == "param" || tag == "arg" || tag == "argument" || tag == "template" || tag == "typeParam" || tag == "property" || tag == "prop") {
        const size_t sp2 = rest.find(' ');
        string nm = rest.substr(0, sp2), more = sp2 == rest.npos ? "" : rest.substr(sp2 + 1);
        if (more.starts_with("- ")) more = more.substr(2);
        o = nm + (more.empty() ? "" : ": " + more);
        if (o.empty()) continue;
      } else if (tag == "returns" || tag == "return") {
        if (rest.empty()) continue;
        o = "Returns: " + rest;
      } else if (tag == "example") {
        o = "Example:" + (rest.empty() ? "" : " " + rest);
      } else if (tag == "deprecated") {
        o = "Deprecated" + (rest.empty() ? "." : ": " + rest);
      } else if (tag == "throws" || tag == "since" || tag == "default" || tag == "see" || tag == "remarks" || tag == "author" || tag == "version") {
        string t = tag;
        t[0] = (char)toupper((uint8_t)t[0]);
        o = t + ": " + rest;
      } else if (tag == "type" || tag == "typedef" || tag == "callback" || tag == "private" || tag == "public" || tag == "internal" || tag == "async" || tag == "function") {
        continue;
      } else {
        o = tag + (rest.empty() ? "" : ": " + rest);
      }
    }
    // {@link A|text}
    for (size_t p; (p = o.find("{@link")) != o.npos;) {
      const size_t q = o.find('}', p);
      if (q == o.npos) break;
      string in = o.substr(p, q - p);
      in = in.substr(std::min(in.size(), in.find_first_of(" \t") == in.npos ? in.size() : in.find_first_of(" \t") + 1));
      if (const size_t bar = in.find('|'); bar != in.npos) in = in.substr(bar + 1);
      o = o.substr(0, p) + in + o.substr(q + 1);
    }
    r += o;
  }
  return r;
}

string Ask::HoverText(const What& w, const lang::Ref& r, DH& doc) {
  string s;
  std::vector<DH> v = w.d;
  if (r.kind == RefKind::Decl) {  // the thing itself, also where a click would lead on
    const DH d = FromBody(home, r.id);
    v = {d};
    for (DH o : syms[SymOf(d)].d)
      if (!(o == d) && D(o).kind != D(d).kind && D(d).kind != DeclKind::Property) v.push_back(o);
  }
  if (r.kind == RefKind::Expr && w.sym && !w.isProp && !syms[w.sym].d.empty()) {
    // of { a }: the variable
    v.erase(std::remove_if(v.begin(), v.end(), [&](DH d) { return SymOf(d) != w.sym && D(d).kind != DeclKind::Constructor && D(d).kind != DeclKind::Method; }), v.end());
  }
  std::unordered_set<S> seen;
  std::unordered_set<int> kinds;
  int n = 0;
  if (!w.call.sigs.empty() && !v.empty() && D(v[0]).kind != DeclKind::Function && D(v[0]).kind != DeclKind::Method && D(v[0]).kind != DeclKind::Class && !w.call.sigs[0].cls && w.sym) {
    // a variable or property that is called: its type is what it says
  }
  for (DH d : v) {
    const S y = SymOf(d);
    if (D(d).kind == DeclKind::Constructor && v.size() > 1) continue;
    if (D(d).kind == DeclKind::Method && !D(d).name) continue;
    const int k = (int)D(d).kind * 2;
    if (!seen.insert(y).second && kinds.count(k)) continue;
    kinds.insert(k);
    if (r.kind == RefKind::Type && !w.value && seen.size() == 1 && kinds.size() > 1 && !(KindMeaning(D(d).kind) & mType)) continue;
    string line;
    if (!Declared(d, line, w, &r)) continue;
    if (n && s.find(line) != s.npos) continue;
    s += (n ? "\n" : "") + line;
    if (!doc) doc = d;
    if (++n >= 8 || Stop()) break;
  }
  // the comment of the overload that is called
  if (!w.call.sigs.empty() && w.call.sigs[0].d && !D(w.call.sigs[0].d).doc.empty()) doc = w.call.sigs[0].d;
  if (doc && D(doc).doc.empty())
    for (DH o : syms[SymOf(doc)].d)
      if (!D(o).doc.empty()) {
        doc = o;
        break;
      }
  if (s.empty() && w.isProp && w.prop.at) s = "(property) " + w.prop.name + ": " + Print(Regular(w.prop.type));
  if (s.empty() && !w.made.empty()) {
    if (w.sym && syms[w.sym].mod != kNone) s = "module " + FullName(w.sym);
    else if (w.made[0].label.starts_with("import ")) s = "(alias) " + w.made[0].label.substr(7) + ": any";
    else s = w.made[0].label;
  }
  if (r.kind == RefKind::Expr && w.sym && syms[w.sym].mod != kNone && w.e && E(w.e).kind == ExprKind::Name) s = "(alias) namespace " + string(U(w.e).atoms[E(w.e).name]) + "\n" + s;
  return s;
}

// ---------------------------------------------------------------- related members
// Members of the types above that a member stands for (`up`), added to v.
void Ask::Closure(std::vector<DH>& v, bool up) {
  if (!up) return;
  for (size_t i = 0; i < v.size() && v.size() < 200; i++) {
    const DH d = v[i];
    const DeclKind k = D(d).kind;
    if ((k != DeclKind::Method && k != DeclKind::Field && k != DeclKind::Property) || !D(d).name || (D(d).flags & (F_Static | F_Private))) continue;
    const DH p = Parent(d);
    if (!p || (D(p).kind != DeclKind::Class && D(p).kind != DeclKind::Interface)) continue;
    const string name(Name(d));
    const S s = SymOf(p);
    std::vector<T> bs = HeritageOf(s);
    for (T b : bs) {
      std::vector<Prop> ps;
      if (GetProp(b, name, ps) != Tri::Yes) continue;
      for (auto& q : ps)
        if (q.sym && !OfObject(q.sym))
          for (DH o : std::vector<DH>(syms[q.sym].d)) Put(v, o);
    }
  }
}

// { kind: "a" } | { kind: "b" }: the property of the one is that of the other too.
void Ask::Siblings(std::vector<DH>& v, DH d) {
  if ((D(d).kind != DeclKind::Property && D(d).kind != DeclKind::Field && D(d).kind != DeclKind::Method) || !D(d).name) return;
  const DH o = Parent(d);
  if (!o || D(o).kind != DeclKind::Object || !(D(o).flags & F_NoBody || D(o).name == 0)) return;
  const Unit& u = U(d);
  const Atom name = D(d).name;
  const DeclId own = o.id & ~kBody;
  for (const Type& t : u.types) {
    if (t.kind != TypeKind::Union || own >= u.decls.size() || !t.span.has(u.decls[own].span.pos)) continue;
    std::vector<DeclId> arms;
    for (uint32_t i = 0; i < t.args.count; i++)
      if (const TypeId n = u.lists[t.args.first + i]; n && u.types[n].kind == TypeKind::Object) arms.push_back(u.types[n].decl);
    if (std::find(arms.begin(), arms.end(), own) == arms.end()) continue;
    for (DeclId a : arms)
      if (a != own && a < u.decls.size())
        for (DeclId k : Kids({d.f, a | (d.id & kBody)}))
          if (u.decls[k].name == name) Put(v, Canon2({d.f, k | (d.id & kBody)}));
  }
}

// The types that name s among their bases.
void Ask::Derived(S s, bool all, std::vector<S>& out) {
  std::unordered_set<S> seen{s};
  std::vector<S> todo{s};
  int files_ = 0;
  while (!todo.empty() && !Stop()) {
    const S b = todo.back();
    todo.pop_back();
    if (syms[b].d.empty()) continue;
    const string name(Name(First(b)));
    std::vector<FileId> fs;
    const DH own = First(b);
    if (own.id & kBody || (D(own).flags & F_Local)) fs = {files[own.f].id};
    else if (name.empty()) fs = {files[own.f].id};
    else ws.FilesMentioning(name, TypeScriptFrontend(), fs);
    if (std::find(fs.begin(), fs.end(), files[home].id) == fs.end()) fs.push_back(files[home].id);
    for (FileId id : fs) {
      if (Stop() || ++files_ > 4000) return;
      const uint32_t f = FileOf(id);
      if (f == kNone) continue;
      const bool body = f == home && BodyOf(home);
      const Unit& u = body ? *files[f].body->u : *files[f].stub->u;
      for (DeclId d = 0; d < u.decls.size(); d++) {
        const Decl& x = u.decls[d];
        if ((x.kind != DeclKind::Class && x.kind != DeclKind::Interface) || !x.bases.count) continue;
        for (uint32_t i = 0; i < x.bases.count; i++) {
          const NH n{f, u.lists[x.bases.first + i] | (body ? kBody : 0)};
          if (!n || (N(n).kind != TypeKind::Name && N(n).kind != TypeKind::Qualified)) continue;
          S t = TypeName(n, mType);
          if (!t) t = TypeName(n, mValue);
          if (t != b) continue;
          const S me = SymOf({f, d | (body ? kBody : 0)});
          if (seen.insert(me).second) {
            out.push_back(me);
            if (all) todo.push_back(me);
          }
          break;
        }
      }
    }
  }
}

// ---------------------------------------------------------------- names at a place
void Ask::Visible(uint32_t pos, std::vector<DH>& out, std::vector<Target>& made, size_t limit) {
  const Info& in = *files[home].body;
  const Unit& u = *in.u;
  std::unordered_set<string> seen;
  struct Scope {
    uint32_t len;
    DeclId d;
  };
  std::vector<Scope> sc;
  for (DeclId d : in.locals)
    if (u.decls[d].visible.has(pos) && u.decls[d].kind != DeclKind::Label) sc.push_back({u.decls[d].visible.len, d});
    else if (u.decls[d].kind == DeclKind::TypeParam && u.decls[d].visible.empty() && u.decls[d].parent != kNone && u.decls[u.decls[d].parent].span.has(pos)) sc.push_back({u.decls[u.decls[d].parent].span.len, d});
  std::sort(sc.begin(), sc.end(), [](const Scope& a, const Scope& b) { return a.len != b.len ? a.len < b.len : a.d < b.d; });
  auto add = [&](DH d) {
    if (out.size() + made.size() < limit && !Name(d).empty() && Name(d) != "export=" && seen.insert(string(Name(d))).second) out.push_back(d);
  };
  for (auto& s : sc) add(FromBody(home, s.d));
  std::vector<DeclId> spaces;
  for (DeclId d : in.spaces)
    if (u.decls[d].body.has(pos)) spaces.push_back(d);
  spaces.push_back(kNone);
  std::sort(spaces.begin(), spaces.end(), [&](DeclId a, DeclId b) { return a != kNone && (b == kNone || u.decls[a].body.len < u.decls[b].body.len); });
  for (DeclId s : spaces) {
    for (DeclId d : in.Kids(s))
      if (u.decls[d].visible.empty()) add(FromBody(home, d));
    for (uint32_t i = 0; i < u.imports.size(); i++) {
      const Import& m = u.imports[i];
      if (m.scope != s || !m.alias || (m.kind != ImportKind::Named && m.kind != ImportKind::Default && m.kind != ImportKind::All && m.kind != ImportKind::Alias)) continue;
      if (out.size() + made.size() >= limit || !seen.insert(u.atoms[m.alias]).second) continue;
      Target t;
      t.file = files[home].id, t.name = m.aliasSpan, t.whole = m.span, t.kind = DeclKind::Variable;
      if (const S q = Import1(home, true, i, mAll); q && !syms[q].d.empty()) t = ToTarget(First(q));
      t.label = t.ident = u.atoms[m.alias];
      made.push_back(std::move(t));
    }
  }
  for (auto& [name, at] : G(home).names) {
    if (out.size() + made.size() >= limit) break;
    if (at.empty() || seen.count(string(name))) continue;
    const uint32_t f = FileAt(G(home).files[at[0].file]->path);
    if (f != kNone) add({f, at[0].decl});
  }
}

// ----------------------------------------------------------------
constexpr uint64_t kSteps = 400000;

class TsSemantics : public Semantics {
 public:
  void Definition(const Query& q, std::vector<Target>& out) const override {
    if (!q.ws) return;
    Ask a(q, kSteps);
    if (!a.Ok()) return;
    const int r = a.RefAt(q.pos);
    What w;
    Span at;
    if (r < 0 && !a.IndexedAt(q.pos, at, w)) return;
    if (r >= 0) w = a.Refer(a.Un().refs[r]);
    if (a.stopped) return;
    a.Out(w.d, out);
    out.insert(out.end(), w.made.begin(), w.made.end());
  }

  void TypeDefinition(const Query& q, std::vector<Target>& out) const override {
    if (!q.ws) return;
    Ask a(q, kSteps);
    if (!a.Ok()) return;
    const int r = a.RefAt(q.pos);
    if (r < 0) return;
    const lang::Ref ref = a.Un().refs[r];
    const What w = a.Refer(ref);
    std::vector<DH> v;
    std::unordered_set<T> seen;
    std::function<void(T, int)> go = [&](T t, int depth) {
      t = a.Res(t);
      if (depth > 6 || !seen.insert(t).second) return;
      const Ty y = a.Y(t);
      if (y.alias && y.k != K::Ref) return a.PutSym(v, y.alias);
      switch (y.k) {
        case K::Union: case K::Inter:
          for (T p : y.args) go(p, depth + 1);
          return;
        case K::Arr: return go(y.a, depth + 1);
        case K::Ref:
          if ((a.IsLibName(t, "Promise") || a.IsLibName(t, "PromiseLike")) && !y.args.empty()) {
            go(y.args[0], depth + 1);
            if (!v.empty()) return;
          }
          return a.PutSym(v, y.a);
        case K::Enum: return a.PutSym(v, y.a);
        case K::EnumLit: return a.PutSym(v, y.b);
        case K::Val: case K::This:
          if (!a.syms[y.a].d.empty() && (a.D(a.First(y.a)).kind == DeclKind::Function || a.D(a.First(y.a)).kind == DeclKind::Method)) {
            std::vector<Sig> g;
            a.Sigs(t, false, g);
            if (g.size() == 1) go(a.RetType(g[0]), depth + 1);
            return;
          }
          return a.PutSym(v, y.a);
        case K::Param: a.Put(v, {y.a, y.b}); return;
        case K::Obj: a.Put(v, {y.a, y.b}); return;
        default: return;
      }
    };
    if (ref.kind == RefKind::Type && !w.value) {
      for (DH d : w.d)
        if (Ctx::KindMeaning(a.D(d).kind) & mType) a.Put(v, d);
      if (w.sym && !w.d.empty() && a.D(w.d[0]).kind == DeclKind::TypeAlias && v.size() == 1) {
        std::vector<DH> alias;
        std::swap(alias, v);
        go(a.TypeOfNode({alias[0].f, a.D(alias[0]).type | (alias[0].id & kBody)}, 0), 0);
        if (v.empty()) v = alias;
      }
    } else if (w.e && a.E(w.e).kind != ExprKind::Label && !(w.isProp && a.E(w.e).kind == ExprKind::Name)) {
      go(a.TypeOfExpr(w.e), 0);
    } else if (w.isProp && w.prop.sym) {
      go(a.TypeOfProp(w.prop), 0);
    } else if (w.sym) {
      if (a.MeaningOf(w.sym) & mValue) go(a.TypeOfSym(w.sym), 0);
      else a.PutSym(v, w.sym);
    }
    if (!a.stopped) a.Out(v, out);
  }

  bool Hover(const Query& q, HoverInfo& out) const override {
    if (!q.ws) return false;
    Ask a(q, kSteps);
    if (!a.Ok()) return false;
    const int r = a.RefAt(q.pos);
    if (r < 0) return false;
    const lang::Ref ref = a.Un().refs[r];
    const What w = a.Refer(ref);
    out.token = ref.span;
    DH doc;
    out.text = a.HoverText(w, ref, doc);
    if (q.cancel && q.cancel->load()) return false;
    if (doc) out.doc = a.Doc(doc);
    return !out.text.empty();
  }

  void References(const Query& q, const std::function<bool(const Occurrence&)>& found) const override;
  void Members(const Query& q, std::vector<Target>& out, size_t limit) const override;
  void Implementations(const Query& q, bool up, std::vector<Target>& out) const override;
  void DropCaches() const override { store::Clear(); }
};

// ---------------------------------------------------------------- find references
// What two uses are compared by: a declaration, by its place in its file.
uint64_t KeyOf(Ask& a, DH d) { return (uint64_t)a.files[d.f].id << 32 | (a.D(d).nameSpan.len ? a.D(d).nameSpan.pos : a.D(d).span.pos | kBody); }

void TsSemantics::References(const Query& q, const std::function<bool(const Occurrence&)>& found) const {
  if (!q.ws) return;
  std::unordered_set<uint64_t> want;
  std::unordered_set<FileId> modules;  // or: a file as a whole
  std::unordered_set<string> names;
  std::vector<std::pair<FileId, uint32_t>> decls;  // where the declarations are
  bool local = true, byDefault = false, prop = false, ctor = false;
  std::vector<string> stems;
  {
    Ask a(q, kSteps);
    if (!a.Ok()) return;
    const int r = a.RefAt(q.pos);
    What w;
    lang::Ref ref;
    if (r >= 0) ref = a.Un().refs[r], w = a.Refer(ref);
    else if (Span at; a.IndexedAt(q.pos, at, w)) ref.span = at, ref.kind = RefKind::Type;
    else return;
    std::vector<DH> v = w.sym && !w.isProp && !a.syms[w.sym].d.empty() ? a.syms[w.sym].d : w.d;
    if (w.isProp || (ref.kind == RefKind::Decl && !w.also.empty())) {
      v = w.d;
      for (DH d : w.also) a.Put(v, d);
      for (DH d : std::vector<DH>(v))
        if (a.D(d).name) a.PutSym(v, a.SymOf(d));
    }
    if (ref.kind == RefKind::Expr && !w.isProp && !w.also.empty())  // { a }: the variable and the property
      for (DH d : w.d) a.Put(v, d);
    for (size_t i = 0; i < v.size() && v.size() < 200; i++) a.Siblings(v, v[i]);
    ctor = ref.kind == RefKind::Decl && a.Un().decls[ref.id].kind == DeclKind::Constructor;
    if (ctor && !v.empty() && a.Parent(v[0])) names.insert(string(a.Name(a.Parent(v[0])))), names.insert("super");
    // not the call signatures and constructors a click would lead to as well
    if (!ctor) v.erase(std::remove_if(v.begin(), v.end(), [&](DH d) { return !a.D(d).name && v.size() > 1; }), v.end());
    a.Closure(v, true);
    for (DH d : v) {
      want.insert(KeyOf(a, d));
      const Decl& x = a.D(d);
      if (!a.Name(d).empty() && a.Name(d) != "export=") names.insert(string(a.Name(d)));
      const DeclKind k = x.kind;
      const bool member = k == DeclKind::Property || k == DeclKind::Field || k == DeclKind::Method || k == DeclKind::EnumMember;
      prop = prop || member;
      if (!(d.id & kBody) || member || ctor) local = false;
      if (d.id & kBody && !member && !(x.flags & F_Local) && x.visible.empty() && !a.files[d.f].stub->module) local = false;
      if (x.flags & F_DefaultExport) byDefault = true;
      if (d.f != a.home) local = false;
      if (d.f != kNone && !(d.id & kBody) && x.parent == kNone) {
        for (auto& m : a.files[d.f].stub->u->imports)
          if (m.kind == ImportKind::ExportName && m.alias && a.files[d.f].stub->u->atoms[m.alias] == "default" && a.files[d.f].stub->u->atoms[m.name] == a.Name(d)) byDefault = true;
        const string p = ::Narrow(PathName(a.files[d.f].path));
        stems.push_back(p.substr(0, p.find('.')));
      }
    }
    for (auto& m : w.made)
      if (m.name.empty()) modules.insert(m.file);
      else if (w.prop.at) want.insert((uint64_t)m.file << 32 | m.name.pos), local = false, names.insert(w.prop.name);
    if (want.empty() && modules.empty()) {
      if (w.made.empty()) return;
      // an import that leads nowhere: this file only
      const Span at = w.made[0].name;
      const string n = a.Un().atoms[a.Un().imports[w.imp == kNone ? 0 : w.imp].alias];
      for (size_t i = 0; i < a.Un().refs.size(); i++) {
        const lang::Ref& x = a.Un().refs[i];
        if (x.span.len != n.size() || a.files[a.home].body->text->compare(x.span.pos, x.span.len, n)) continue;
        const What y = a.Refer(x);
        bool same = false;
        for (auto& t : y.made) same = same || t.name.pos == at.pos;
        if (same && !found({q.file, x.span, x.span.pos == at.pos, false})) return;
      }
      return;
    }
    if (!modules.empty() && v.empty()) local = false;
    if (ref.kind == RefKind::Import && w.imp != kNone) {
      const Import& m = a.Un().imports[w.imp];
      if (m.alias) names.insert(a.Un().atoms[m.alias]);
    } else {
      names.insert(a.files[a.home].body->text->substr(ref.span.pos, ref.span.len));
    }
    if (!modules.empty() && v.empty() && w.imp != kNone) {
      string m = a.Un().atoms[a.Un().imports[w.imp].module];
      m = m.substr(m.rfind('/') + 1);
      stems.push_back(m.substr(0, m.find('.')));
      for (FileId f : modules) {
        const string p = ::Narrow(PathName(q.ws->PathOf(f)));
        stems.push_back(p.substr(0, p.find('.')));
      }
      stems.erase(std::remove_if(stems.begin(), stems.end(), [](const string& t) { return t.empty(); }), stems.end());
    }
  }
  names.erase("default");
  std::unordered_set<FileId> done;
  std::vector<FileId> todo{q.file};
  std::unordered_set<string> asked;
  auto more = [&] {  // files that mention a name not asked for yet
    if (local) return;
    for (auto& n : std::vector<string>(names.begin(), names.end())) {
      if (!asked.insert(n).second) continue;
      std::vector<FileId> f;
      q.ws->FilesMentioning(n, TypeScriptFrontend(), f);
      todo.insert(todo.end(), f.begin(), f.end());
    }
  };
  more();
  if ((byDefault || !modules.empty()) && !stems.empty()) {  // import Anything from "./x": such a file need not mention the name
    std::vector<FileId> all;
    q.ws->Files(TypeScriptFrontend(), all);
    for (FileId f : all) {
      if (q.cancel && q.cancel->load()) return;
      auto u = q.ws->Stub(f);
      if (!u) continue;
      for (auto& m : u->imports) {
        if (modules.empty() && m.kind != ImportKind::Default && m.kind != ImportKind::Reexport && m.kind != ImportKind::All && !(m.kind == ImportKind::Named && u->atoms[m.name] == "default")) continue;
        const string& s = u->atoms[m.module];
        bool hit = false;
        for (auto& st : stems) hit = hit || st == "index" || s.find(st) != s.npos;
        if (hit) {
          todo.push_back(f);
          break;
        }
      }
    }
  }
  for (size_t i = 0; i < todo.size(); i++) {
    if (q.cancel && q.cancel->load()) return;
    const FileId f = todo[i];
    if (!done.insert(f).second) continue;
    Query fq = q;
    fq.file = f;
    auto a = std::make_unique<Ask>(fq, 4000000);
    if (!a->Ok()) continue;
    const std::string_view text = *a->files[a->home].body->text;
    // names it gets here
    const Unit& u = a->Un();
    bool grew = false;
    int retried = 0;
    bool used = false;  // the Ask has answered something
    for (uint32_t k = 0; k < u.imports.size() && !local; k++) {
      const Import& m = u.imports[k];
      if (!m.alias || m.alias == m.name || m.kind == ImportKind::Include) continue;
      if (names.count(u.atoms[m.alias]) || (m.name && !names.count(u.atoms[m.name]) && u.atoms[m.name] != "default")) continue;
      if (m.name == 0 && m.kind != ImportKind::Default && m.kind != ImportKind::All) continue;
      const S s = a->Import1(a->home, true, k, mAll);
      if (!s) continue;
      bool same = a->syms[s].mod != kNone && modules.count(a->syms[s].mod);
      for (DH d : std::vector<DH>(a->syms[s].d)) same = same || want.count(KeyOf(*a, d));
      if (!same) continue;
      if (u.atoms[m.alias] == "default") continue;
      names.insert(u.atoms[m.alias]);
      grew = grew || m.kind == ImportKind::ExportName || m.kind == ImportKind::Reexport;
    }
    for (size_t k = 0; k < u.refs.size(); k++) {
      const lang::Ref x = u.refs[k];
      if (q.cancel && (k & 63) == 0 && q.cancel->load()) return;
      string n(text.substr(x.span.pos, x.span.len));
      if (n.size() > 2 && (n[0] == '"' || n[0] == '\'' || n[0] == '`')) n = n.substr(1, n.size() - 2);
      const bool module = x.kind == RefKind::Import && !modules.empty();
      if (!names.count(n) && !module && !(n == "default" && byDefault)) continue;
      if (a->stopped || a->steps > 3000000) {  // start afresh
        a = std::make_unique<Ask>(fq, 4000000);
        if (!a->Ok()) break;
      }
      What w = a->Refer(x);
      if (w.d.empty() && w.made.empty() && used && retried < 200) {  // asked first it may know more than in the middle of others
        retried++;
        a = std::make_unique<Ask>(fq, 4000000);
        if (!a->Ok()) break;
        w = a->Refer(x);
      }
      used = true;
      bool hit = false, isDecl = false;
      for (auto& t : w.made) hit = hit || (t.name.empty() ? modules.count(t.file) : want.count((uint64_t)t.file << 32 | t.name.pos));
      std::vector<DH> v = w.d;
      if (w.sym && !w.isProp)
        for (DH d : std::vector<DH>(a->syms[w.sym].d)) a->Put(v, d);
      for (DH d : w.also) a->Put(v, d);
      if (prop) a->Closure(v, true);
      if (v.size() > 1 && !ctor) v.erase(std::remove_if(v.begin(), v.end(), [&](DH d) { return !a->D(d).name; }), v.end());
      for (DH d : v) hit = hit || want.count(KeyOf(*a, d));
      if (!hit) continue;
      if (x.kind == RefKind::Decl) isDecl = want.count(KeyOf(*a, a->FromBody(a->home, x.id)));
      bool write = false;
      if (x.kind == RefKind::Expr) {
        const uint32_t o = a->OwnerOf({a->home, x.id});
        if ((o & Body::Mask) == Body::Child) {
          const Expr& p = u.exprs[o & ~Body::Mask];
          write = p.kind == ExprKind::Assign && p.a == x.id;
        }
      }
      if (!found({f, x.span, isDecl, write})) return;
    }
    for (TypeId k = 1; k < u.types.size() && prop; k++) {
      Span at;
      std::string_view n;
      if (u.types[k].kind != TypeKind::Index || !a->Indexed(k, at, &n) || !names.count(string(n))) continue;
      What w;
      a->Indexed(k, at, nullptr, &w);
      if (std::any_of(w.d.begin(), w.d.end(), [&](DH d) { return want.count(KeyOf(*a, d)) != 0; }) && !found({f, at, false, false})) return;
    }
    if (grew) more();
  }
}

// ---------------------------------------------------------------- members
// Whether TypeScript lets a member be used behind "left." at a place: private and #private ones inside of their class,
// protected ones also in classes derived from it, there only of objects of that class.
bool Ask::Accessible(const Prop& m, T recv, uint32_t pos, bool super) {
  const DH d = First(m.sym);
  if (!d) return true;
  const Decl& x = D(d);
  if (super && ((x.flags & F_Abstract) || (!(x.flags & F_Static) && x.kind == DeclKind::Field))) return false;
  const bool hash = !m.name.empty() && m.name[0] == '#';
  if (!hash && !(x.flags & (F_Private | F_Protected))) return true;
  DH c = Parent(d);
  if (c && D(c).kind == DeclKind::Constructor) c = Parent(c);  // constructor(private x)
  const S owner = c ? SymOf(c) : 0;
  if (!owner) return true;
  auto derives = [&](S s, S base) {
    std::vector<S> todo{s};
    std::unordered_set<S> seen;
    while (!todo.empty() && seen.size() < 200) {
      const S t = todo.back();
      todo.pop_back();
      if (t == base) return true;
      if (!seen.insert(t).second) continue;
      std::vector<T> up;
      Bases(t, {}, up);
      for (T b : up)
        if (Y(b).k == K::Ref) todo.push_back(Y(b).a);
    }
    return false;
  };
  const Body& body = *files[home].body;
  for (DeclId i = body.Around(pos, [](const Decl& k) { return k.kind == DeclKind::Class; }); i != kNone; i = body.u->decls[i].parent) {
    if (body.u->decls[i].kind != DeclKind::Class) continue;
    const S in = SymOf(FromBody(home, i));
    if (in == owner) return true;
    if (hash || (x.flags & F_Private) || !derives(in, owner)) continue;
    if (super || (x.flags & F_Static)) return true;
    const T t = Apparent(Eval(recv));
    const K k = Y(recv).k;
    if (k == K::This || (Y(t).k == K::Ref && derives(Y(t).a, in))) return true;
  }
  return false;
}

void TsSemantics::Members(const Query& q, std::vector<Target>& out, size_t limit) const {
  if (!q.ws) return;
  Ask a(q, kSteps * 3);
  if (!a.Ok()) return;
  const std::string_view s = *a.files[a.home].body->text;
  const Unit& u = a.Un();
  size_t p = std::min<size_t>(q.pos, s.size());
  auto word = [](char c) { return isalnum((uint8_t)c) || c == '_' || c == '$' || c == '#' || (uint8_t)c >= 0x80; };
  while (p > 0 && word(s[p - 1])) p--;
  size_t d = p;
  while (d > 0 && (uint8_t)s[d - 1] <= ' ') d--;
  if (!d || s[d - 1] != '.' || (d > 1 && s[d - 2] == '.')) {
    std::vector<DH> v;
    std::vector<Target> made;
    a.Visible((uint32_t)p, v, made, limit);
    a.Out(v, out);
    for (size_t i = 0; i < v.size(); i++) out[out.size() - v.size() + i].ident = a.Name(v[i]);
    out.insert(out.end(), made.begin(), made.end());
    return;
  }
  size_t e = d - 1;
  if (e > 0 && s[e - 1] == '?') e--;
  while (e > 0 && ((uint8_t)s[e - 1] <= ' ' || s[e - 1] == '!')) e--;
  // the longest expression that ends there; brackets around it are not part of its span
  EH left;
  uint32_t best = 0;
  for (size_t back = e; back > 0 && !left; back--) {
    for (ExprId i = 1; i < u.exprs.size(); i++) {
      const Expr& x = u.exprs[i];
      if (x.span.end() == back && x.span.len > best && x.kind != ExprKind::Element && x.kind != ExprKind::Key && x.kind != ExprKind::DeclValue) {
        // "a + b.": the right side only, unless there were brackets
        if (back == e && (x.kind == ExprKind::Binary || x.kind == ExprKind::Unary || x.kind == ExprKind::Cond || x.kind == ExprKind::Assign || x.kind == ExprKind::Await || x.kind == ExprKind::Spread || x.kind == ExprKind::Cast || x.kind == ExprKind::Is || x.kind == ExprKind::Lambda || (x.kind == ExprKind::Other))) continue;
        if (x.kind == ExprKind::New && back == e && s[back - 1] != ')') continue;
        best = x.span.len, left = {a.home, i};
      }
    }
    if (left || (s[back - 1] != ')' && (uint8_t)s[back - 1] > ' ')) break;
  }
  std::vector<Prop> ps;
  T recv = 0;
  if (left) {
    recv = a.NonNull(a.TypeOfExpr(left));
    a.Props(recv, ps);
    if (!a.Bad(recv) && recv != Ctx::tAny) {  // what can be called has the members of Function too
      std::vector<Sig> g;
      a.Sigs(recv, false, g);
      if (g.empty()) a.Sigs(recv, true, g);
      if (!g.empty()) a.Props(a.GlobalRef(a.home, "Function"), ps);
    }
  }
  if (ps.empty()) {  // a namespace, in a type
    for (TypeId i = 1; i < u.types.size(); i++) {
      const Type& t = u.types[i];
      if (t.span.end() != e || (t.kind != TypeKind::Name && t.kind != TypeKind::Qualified)) continue;
      const S n = a.TypeName({a.home, i | kBody}, mNamespace);
      if (!n) continue;
      std::vector<std::pair<string, S>> ex;
      if (a.syms[n].mod != kNone || !a.syms[n].amb.empty()) a.Exports(n, ex);
      else
        for (DH k : std::vector<DH>(a.syms[n].d))
          for (DeclId c : a.Kids(k))
            if (a.U(k).decls[c].name && a.D(k).kind == DeclKind::Namespace) ex.push_back({a.U(k).atoms[a.U(k).decls[c].name], a.SymOf({k.f, c | (k.id & kBody)})});
      std::unordered_set<S> seen;
      uint8_t fits = mType | mNamespace;
      for (auto& c : u.decls)  // class A extends ns.: a value
        if (c.kind == DeclKind::Class && c.bases.count && c.span.has(t.span.pos) && u.types[u.lists[c.bases.first]].span.has(t.span.pos)) fits = mValue;
      for (auto& [name, sym] : ex)
        if ((a.MeaningOf(sym) & fits) && seen.insert(sym).second && !a.syms[sym].d.empty() && out.size() < limit) out.push_back(a.ToTarget(a.First(sym))), out.back().ident = name;
      if (!out.empty()) return;
    }
  }
  std::unordered_set<string> seen;
  for (auto& m : ps) {
    if (out.size() >= limit) return;
    // only what can be written behind a dot
    if (m.name.empty() || isdigit((uint8_t)m.name[0]) || !std::all_of(m.name.begin() + (m.name[0] == '#'), m.name.end(), [&](char c) { return c != '#' && word(c); })) continue;
    if (m.sym && m.at.id == 0 && !a.IsValue(m.sym)) continue;
    if (!seen.insert(m.name).second || !a.Accessible(m, recv, (uint32_t)p, a.E(left).kind == ExprKind::Base)) continue;
    if (!m.sym || a.syms[m.sym].d.empty()) {
      Target t;
      if (m.at) t = a.MadeAt(m);
      else if (m.sym && a.syms[m.sym].mod != kNone) t = a.FileTarget(a.syms[m.sym].mod);
      t.kind = DeclKind::Property, t.label = t.ident = m.name;
      out.push_back(std::move(t));
      continue;
    }
    out.push_back(a.ToTarget(a.First(m.sym)));
    out.back().ident = m.name;
  }
}

void TsSemantics::Implementations(const Query& q, bool up, std::vector<Target>& out) const {
  if (!q.ws) return;
  Ask a(q, kSteps * 10);
  if (!a.Ok()) return;
  const int r = a.RefAt(q.pos);
  if (r < 0) return;
  const What w = a.Refer(a.Un().refs[r]);
  std::vector<DH> v;
  const std::vector<DH> ds = w.sym && !a.syms[w.sym].d.empty() ? a.syms[w.sym].d : w.d;
  for (DH d : ds) {
    const DeclKind k = a.D(d).kind;
    if (k == DeclKind::Class || k == DeclKind::Interface) {
      const S s = a.SymOf(d);
      if (up) {
        for (T b : a.HeritageOf(s))
          if (a.Y(b).k == K::Ref || a.Y(b).k == K::Val) a.PutSym(v, a.Y(b).a);
      } else {
        std::vector<S> sub;
        a.Derived(s, true, sub);
        for (S x : sub) a.PutSym(v, x);
      }
      break;
    }
    if ((k == DeclKind::Method || k == DeclKind::Field || k == DeclKind::Property) && a.Parent(d)) {
      const DH p = a.Canon2(a.Parent(d));
      if (a.D(p).kind != DeclKind::Class && a.D(p).kind != DeclKind::Interface) continue;
      const string name(a.Name(d));
      if (up) {
        std::vector<DH> c{d};
        a.Closure(c, true);
        for (DH x : c)
          if (!(x == d) && std::find(ds.begin(), ds.end(), x) == ds.end()) a.Put(v, x);
      } else {
        std::vector<S> sub;
        a.Derived(a.SymOf(p), true, sub);
        for (S x : sub)
          for (DH t : std::vector<DH>(a.syms[x].d)) {
            std::vector<S> m;
            if ((a.D(t).kind == DeclKind::Class || a.D(t).kind == DeclKind::Interface) && a.Own(t, name, m))
              for (S o : m) a.PutSym(v, o);
          }
      }
      break;
    }
  }
  a.Out(v, out);
}

}  // namespace
}  // namespace lang::ts

namespace lang {
const Semantics* TypeScriptSemantics() {
  static const ts::TsSemantics s;
  return &s;
}
}  // namespace lang
