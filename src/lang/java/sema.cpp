// The questions of sema.h for Java, answered with a Binder (binder.h). No state of its own: every question makes a
// Binder and drops it. What is kept between questions are the types read from libraries, the lists of what is in the
// jars, what the build files say, and the indexes of a few files.
//
// What counts as a reference: the declaration; for a type also "new T(...)" (which leads to a constructor) and the
// names of its constructors; for a method also those it overrides or implements and everything else that overrides or
// implements these; for a record component its accessor.
#pragma optimize("s", on)
#include "binder.h"

#include "../frontend.h"
#include "lombok.h"

namespace lang {
const Frontend* JavaFrontend();
}

namespace lang::java {
namespace {

struct Found : Meaning {
  bool viaNew = false;  // the name of the type in new T(...): `syms` holds the constructors, `cls` the type
  Sym cls;
  string made;  // "values" or "valueOf" of the enum in `syms`: it is written nowhere
  explicit operator bool() const { return kind == Package || !syms.empty(); }
};

const Ref* RefAt(const Unit& u, uint32_t pos) {
  auto it = std::upper_bound(u.refs.begin(), u.refs.end(), pos, [](uint32_t p, const Ref& r) { return p < r.span.pos; });
  if (it == u.refs.begin()) return nullptr;
  --it;
  if (it->span.has(pos)) return &*it;
  return it->span.end() == pos ? &*it : nullptr;  // the caret behind the last character
}

string Slashed(sv s) {
  string r(s);
  std::replace(r.begin(), r.end(), '.', '/');
  return r;
}

// The part of a dotted name in an import that `pos` is in
Span SegmentAt(Binder& b, Span whole, uint32_t pos) {
  const string& t = *b.Cur()->text;
  uint32_t from = whole.pos, to = std::min<uint32_t>(whole.end(), (uint32_t)t.size());
  for (uint32_t i = whole.pos; i < to; i++) {
    if (t[i] != '.') continue;
    if (i >= pos) {
      to = i;
      break;
    }
    from = i + 1;
  }
  while (from < to && isspace((unsigned char)t[from])) from++;
  while (to > from && isspace((unsigned char)t[to - 1])) to--;
  return {from, to - from};
}

void OfImport(Binder& b, const Ref& ref, uint32_t pos, Found& f) {
  const Unit& u = b.U();
  const Import& i = u.imports[ref.id];
  string module = Slashed(u.Str(i.module));
  auto type = [&](const string& path) {
    const Sym t = b.TypeByPath(path);
    if (!t) return false;
    f.kind = Meaning::Type, f.syms = {{t, nullptr}}, f.type = b.Raw(t);
    return true;
  };
  if (i.kind == ImportKind::Side) return;
  if (ref.span.pos == i.moduleSpan.pos && i.moduleSpan.len) {
    const sv text = sv(*b.Cur()->text).substr(i.moduleSpan.pos, i.moduleSpan.len);
    const Span s = SegmentAt(b, i.moduleSpan, pos);
    if (size_t n = (size_t)std::count(text.begin() + (s.end() - i.moduleSpan.pos), text.end(), '.'))
      while (n-- && module.find('/') != string::npos) module.resize(module.rfind('/'));
    if (i.kind == ImportKind::Static || std::any_of(module.begin(), module.end(), [](char c) { return c >= 'A' && c <= 'Z'; }))
      if (type(module)) return;
    f.kind = Meaning::Package, f.package = module;
    return;
  }
  const sv name = u.Str(i.name);
  if (i.kind == ImportKind::Named) return void(type(module.empty() ? string(name) : module + "/" + string(name)));
  // everything static with this name
  const Sym t = b.TypeByPath(module);
  if (!t) return;
  const Ty self = b.Self(t);
  if (const Member m = b.Field(self, name); m.sym) f.kind = Meaning::Value, f.syms.push_back(m), f.type = b.FieldType(m);
  std::vector<Member> v;
  b.Methods(self, name, v);
  for (auto& m : v)
    if (m.sym && b.D(m.sym).flags & F_Static) f.syms.push_back(m), f.kind = f.kind == Meaning::None ? Meaning::Method : f.kind;
  if (const Ty x = b.MemberType(self, name)) f.syms.push_back({x->sym, nullptr}), f.kind = f.kind == Meaning::None ? Meaning::Type : f.kind;
  if (!f.type && f.syms.size() == 1) f.type = b.DeclType(f.syms[0].sym);
}

Found At(Binder& b, const Ref& ref, uint32_t pos) {
  Found f;
  const Unit& u = b.U();
  const uint32_t cur = b.Cur()->id;
  b.Settle(ref.span.pos);
  switch (ref.kind) {
    case RefKind::Decl: {
      const Sym s{cur, ref.id};
      const Decl& d = u.decls[ref.id];
      if (d.kind == DeclKind::Namespace) {
        if (d.flags & F_Ambient) return f;
        f.kind = Meaning::Package, f.package = Slashed(u.Str(d.name));
        return f;
      }
      const Sym cls = b.Enclosing(s);
      f.kind = b.IsType(s) && d.kind != DeclKind::EnumMember ? Meaning::Type : d.kind == DeclKind::Method || d.kind == DeclKind::Constructor ? Meaning::Method : d.kind == DeclKind::Label ? Meaning::Label : Meaning::Value;
      if (d.kind == DeclKind::TypeParam) f.kind = Meaning::Type;
      f.syms = {{s, cls && !(d.flags & F_Local) && f.kind != Meaning::Type ? b.Self(cls) : nullptr}};
      f.type = b.DeclType(s);
      return f;
    }
    case RefKind::Expr: {
      const Expr& x = u.exprs[ref.id];
      static_cast<Meaning&>(f) = b.NameMeaning(ref.id);
      if (f.kind == Meaning::Method && x.kind == ExprKind::Member && x.op == Op::Other && u.Str(x.name) == "new") f.viaNew = true;
      if (f.viaNew && f.syms[0].sym) f.cls = b.D(f.syms[0].sym).kind == DeclKind::Constructor ? b.Parent(f.syms[0].sym) : f.syms[0].sym;
      break;
    }
    case RefKind::Type: {
      Binder::Named n = b.TypeOrPackage(*b.Cur(), ref.id);
      const auto& news = b.Body().news;
      if (const auto it = news.find(ref.id); it != news.end() && u.exprs[it->second].a) {  // outer.new Inner()
        const Ty t = b.MemberType(b.TypeOf(u.exprs[it->second].a), u.Str(u.types[ref.id].name));
        n = {t ? Meaning::Type : Meaning::None, t, {}};
      }
      if (n.kind == Meaning::Package) {
        f.kind = n.kind, f.package = n.package;
        if (u.types[ref.id].kind == TypeKind::Name) {  // nothing with this name is a type, and it does not begin a longer one
          bool used = false;
          for (auto& t : u.types) used |= t.kind == TypeKind::Qualified && t.a == ref.id;
          if (!used) return Found{};
        }
        return f;
      }
      if (n.kind != Meaning::Type || !n.type || (n.type->kind != TyKind::Class && n.type->kind != TyKind::Var)) return f;
      f.kind = Meaning::Type, f.type = n.type, f.syms = {{n.type->sym, nullptr}};
      if (const auto it = news.find(ref.id); it != news.end()) {
        const CallInfo& c = b.Call(it->second);
        f.viaNew = true, f.cls = n.type->sym;
        if (c.found) f.syms = c.all;
        if (c.type && c.type->kind == TyKind::Class && u.exprs[it->second].decl == kNone) f.type = c.type;
      }
      return f;
    }
    case RefKind::Import: OfImport(b, ref, pos, f); break;
  }
  // what has no declaration of its own: the enum it belongs to
  for (auto& m : f.syms)
    if (!m.sym && m.site && b.Cur()->text->compare(ref.span.pos, 5, "clone") != 0) {
      const Ty t = m.site->kind == TyKind::Array ? m.site->args[0] : m.site;
      if (t->kind == TyKind::Class && b.D(t->sym).kind == DeclKind::Enum && f.type) {
        m.sym = t->sym, m.site = nullptr;
        if (f.syms.size() == 1) f.made = f.type->kind == TyKind::Array ? "values" : "valueOf";
      }
    }
  std::erase_if(f.syms, [](const Member& m) { return !m.sym; });
  if (f.syms.empty() && f.kind == Meaning::Method) f.kind = Meaning::None;
  return f;
}

string Generated(Binder& b, Sym s) { return "\xE7\x94\xB1 Lombok " + b.MadeBy(s) + " \xE7\x94\x9F\xE6\x88\x90"; }  // 由 Lombok @Getter 生成

// 由 Lombok @Delegate 委托给 engine
string Delegated(Binder& b, const Member& m) { return "\xE7\x94\xB1 Lombok @Delegate \xE5\xA7\x94\xE6\x89\x98\xE7\xBB\x99 " + string(b.NameOf(b.SourceOf(m.via))); }

Target TargetOf(Binder& b, const Member& m) {
  const Decl& d = b.D(m.sym);
  Target t;
  t.file = b.FileOf(m.sym), t.name = d.nameSpan, t.whole = d.span, t.kind = d.kind, t.flags = d.flags, t.label = b.Label(m);
  if (d.flags & F_Generator) t.label += "  (" + Generated(b, m.sym) + ")";
  if (m.via && b.SourceOf(m.via)) t.label += "  (" + Delegated(b, m) + ")";
  return t;
}

void AddTargets(Binder& b, const std::vector<Member>& syms, std::vector<Target>& out) {
  auto add = [&](const Member& m) {
    Target t = TargetOf(b, m);
    if (t.file == kNone) return;
    if (std::none_of(out.begin(), out.end(), [&](const Target& o) { return o.file == t.file && o.name.pos == t.name.pos; })) out.push_back(std::move(t));
  };
  for (auto& m : syms) {
    add(m);
    const Decl& d = b.D(m.sym);
    // the same type in another source root that is as near
    if (!b.IsType(m.sym) || d.flags & F_Local || (d.parent != kNone && b.D(b.Parent(m.sym)).kind != DeclKind::Namespace)) continue;
    std::vector<Sym> all;
    b.TopTypes(b.SrcOf(m.sym).package, b.NameOf(m.sym), all);
    if (std::find(all.begin(), all.end(), m.sym) != all.end())
      for (Sym s : all) add({s, nullptr});
  }
}

// ---------------------------------------------------------------- overriding
struct KeyHash {
  size_t operator()(const Key& k) const { return (k.file * 0x9E3779B97F4A7C15ull ^ k.pos) * 31 + (size_t)k.kind + k.made; }
};
using Keys = std::unordered_set<Key, KeyHash>;

// A record component, its field, its accessor and the parameter are one thing.
Key NormalKey(Binder& b, Sym s) {
  Key k = KeyOf(b, s);
  const Decl& d = b.D(s);
  const Sym p = b.Parent(s);
  if (d.flags & F_Generator || (p && b.D(p).flags & F_Generator)) return k;
  if ((d.flags & F_Implicit && (d.kind == DeclKind::Field || d.kind == DeclKind::Method)) ||
      (d.kind == DeclKind::Param && p && b.D(p).kind == DeclKind::Constructor && b.D(p).flags & F_Implicit))
    k.kind = DeclKind::Field;
  return k;
}

// The methods above that this one overrides, the direct ones only (or all)
void Overridden(Binder& b, const Member& m, bool all, std::vector<Member>& out) {
  const Decl& d = b.D(m.sym);
  if (d.kind != DeclKind::Method || d.flags & (F_Static | F_Private)) return;
  const Sym cls = b.Parent(m.sym);
  if (!cls || !b.IsType(cls)) return;
  const Ty self = b.Self(cls);
  const std::vector<Ty> up = b.Closure(self);
  std::vector<Member> v;
  for (size_t i = 1; i < up.size(); i++) {
    if (up[i]->kind != TyKind::Class) continue;
    // (one behind a direct one is only reached through that)
    if (!all && std::any_of(out.begin(), out.end(), [&](const Member& o) { return b.AsSuper(o.site, up[i]->sym) != nullptr; })) continue;
    v.clear();
    const Src& s = b.SrcOf(up[i]->sym);
    s.x->Named(b.NameOf(m.sym), [&](DeclId x) {
      if (s.u->decls[x].parent == up[i]->sym.decl && s.u->decls[x].kind == DeclKind::Method) v.push_back({{s.id, x}, up[i]});
    });
    for (auto& o : v)
      if (b.Overrides(m.sym, self, o.sym, o.site)) out.push_back(o);
  }
}

// Where the family of a method begins: what it overrides that overrides nothing itself, or the method.
void Roots(Binder& b, const Member& m, Keys& out) {
  std::vector<Member> up;
  Overridden(b, m, true, up);
  if (up.empty()) {
    out.insert(NormalKey(b, m.sym));
    return;
  }
  for (auto& o : up) {
    std::vector<Member> further;
    Overridden(b, o, true, further);
    if (further.empty()) out.insert(NormalKey(b, o.sym));
  }
}

bool Writes(const Unit& u, const BodyIndex& x, ExprId e) {
  const ExprId p = x.parent[e];
  if (!p) return false;
  const Expr& q = u.exprs[p];
  return (q.kind == ExprKind::Assign && q.a == e) || (q.kind == ExprKind::Unary && q.lit == Lit::Number);
}

bool Cancelled(const Query& q) { return q.cancel && *q.cancel; }

// What @Delegate ties together: a class has the method of one type (`from`) for that of another one it implements
// (`to`), and what `types` and `excludes` list goes by the name and parameters of what the field has. Of `m`: the other
// ends, on the side of `to` with `up`.
void ByDelegate(Binder& b, const Query& q, const Member& m, bool up, std::vector<Member>& out) {
  if (b.D(m.sym).flags & (F_Static | F_Private)) return;
  const string name(b.NameOf(m.sym));
  const Key key = KeyOf(b, m.sym);
  std::vector<FileId> files;
  b.ws.FilesMentioning("Delegate", JavaFrontend(), files);
  size_t n = 0;
  auto pair = [&](const Member& from, const Member& to) {
    if (!from.sym || !to.sym || from.sym == to.sym || !(KeyOf(b, (up ? from : to).sym) == key)) return;
    const Member& o = up ? to : from;
    if (std::find(out.begin(), out.end(), o) == out.end()) out.push_back(o);
  };
  for (FileId f : files) {
    if (Cancelled(q) || ++n > 400) return;
    const Src* s = b.LoadFile(f);
    if (!s) continue;
    for (DeclId d = (DeclId)s->u->decls.size(); d-- && s->u->decls[d].flags & F_Generator;) {
      const Decl note = s->u->decls[d];
      if (note.kind != DeclKind::Event) continue;
      const Sym cls{s->id, note.parent};
      const Ty self = b.Self(cls);
      for (const Member& has : b.Delegates(self)) {
        if (b.NameOf(has.sym) != name || has.via.decl != d) continue;
        const std::vector<Ty> above = b.Closure(self);
        for (size_t i = 1; i < above.size(); i++)
          if (above[i]->kind == TyKind::Class) {
            const Src& x = b.SrcOf(above[i]->sym);
            x.x->Named(name, [&](DeclId o) {
              if (const Sym to{x.id, o}; x.u->decls[o].parent == above[i]->sym.decl && x.u->decls[o].kind == DeclKind::Method && b.Overrides(has.sym, has.site, to, above[i])) pair(has, {to, above[i]});
            });
          }
      }
      const Ty of = b.TypeIn(*s, note.type);
      std::vector<Member> field, listed;
      if (note.bases.count) b.Methods(of, name, field);
      for (uint32_t k = 0; k < note.bases.count && !field.empty(); k++) {
        listed.clear();
        b.Methods(b.TypeIn(*s, s->u->lists[note.bases.first + k]), name, listed);
        for (auto& x : field)
          for (auto& y : listed)
            if (x.sym && y.sym && b.Overrides(x.sym, x.site, y.sym, y.site)) pair(x, y);
      }
    }
  }
}

// ---------------------------------------------------------------- what is derived from a type
// Declared types in the stubs of the files that mention it, and what is derived from those; with `bodies` also local and
// anonymous classes, in the files that mention one of them.
struct Derived {
  Binder& b;
  const Query& q;
  size_t limit;
  std::vector<Sym> out;

  void Of(Sym top) {
    std::vector<Sym> todo{top};
    std::unordered_set<uint64_t> seen{Id(top)};
    size_t files = 0;
    if (b.SrcOf(top).jar && !b.Is(b.Raw(top), "java/lang/Object")) {
      // Of a type in a library the way down can lead through other types there, which no file has to mention: the
      // types that are written after extends and implements are looked at, each once.
      std::vector<FileId> in;
      b.ws.Files(JavaFrontend(), in);
      for (FileId f : in) {
        if (Cancelled(q) || ++files > 20000 || out.size() >= limit) return;
        const auto stub = b.ws.Stub(f);
        // (an enum, a record and an annotation have one that is not written)
        auto below = [](const Decl& d) {
          return !(d.flags & F_Local) && (d.kind == DeclKind::Enum || d.flags & F_Record || ((d.kind == DeclKind::Class || d.kind == DeclKind::Interface) && (d.bases.count || (d.kind == DeclKind::Interface && d.flags & F_Const))));
        };
        if (!stub || std::none_of(stub->decls.begin(), stub->decls.end(), below)) continue;
        Src* s = b.LoadFile(f);
        if (!s) continue;
        for (DeclId d = 0; d < s->u->decls.size(); d++) {
          const Sym c{s->id, d};
          if (!below(s->u->decls[d]) || !b.IsType(c)) continue;
          for (Ty t : b.Supers(c))
            if (t->sym == top || (b.SrcOf(t->sym).jar && b.AsSuper(b.Raw(t->sym), top))) {
              if (seen.insert(Id(c)).second) todo.push_back(c), out.push_back(c);
              break;
            }
        }
      }
      todo.erase(todo.begin());
      files = 0;
    }
    for (size_t i = 0; i < todo.size() && out.size() < limit; i++) {
      const string name(b.NameOf(todo[i]));
      std::vector<FileId> in;
      b.ws.FilesMentioning(name, JavaFrontend(), in);
      for (FileId f : in) {
        if (Cancelled(q) || ++files > 20000) return;
        const auto stub = b.ws.Stub(f);
        if (!stub || !Mentions(*stub, name)) continue;
        Src* s = b.LoadFile(f);
        if (!s) continue;
        for (DeclId d = 0; d < s->u->decls.size() && out.size() < limit; d++) {
          const Sym c{s->id, d};
          if (!b.IsType(c) || s->u->decls[d].flags & F_Local || seen.count(Id(c))) continue;
          if (!Names(*s->u, s->u->decls[d], name) && s->u->decls[d].kind != DeclKind::EnumMember) continue;
          for (Ty t : b.Supers(c))
            if (t->sym == todo[i] || KeyOf(b, t->sym) == KeyOf(b, todo[i])) {
              seen.insert(Id(c));
              todo.push_back(c), out.push_back(c);
              break;
            }
        }
      }
    }
  }
  static uint64_t Id(Sym s) { return (uint64_t)s.src << 32 | s.decl; }
  static bool Names(const Unit& u, const Decl& d, sv name) {
    for (uint32_t k = 0; k < d.bases.count; k++)
      if (u.Str(u.types[u.lists[d.bases.first + k]].name) == name) return true;
    return false;
  }
  static bool Mentions(const Unit& u, sv name) {
    for (auto& d : u.decls)
      if ((d.kind == DeclKind::Class || d.kind == DeclKind::Interface || d.kind == DeclKind::Enum) && d.bases.count && Names(u, d, name)) return true;
    return std::any_of(u.decls.begin(), u.decls.end(), [&](const Decl& d) { return d.kind == DeclKind::EnumMember && !d.body.empty() && d.parent != kNone && u.Str(u.decls[d.parent].name) == name; });
  }
};

class Java final : public Semantics {
 public:
  void Definition(const Query& q, std::vector<Target>& out) const override {
    Binder b(q);
    if (!b.Open(q.file)) return;
    const Ref* r = RefAt(b.U(), q.pos);
    if (r) AddTargets(b, At(b, *r, q.pos).syms, out);
    if (Cancelled(q)) out.clear();
  }

  void TypeDefinition(const Query& q, std::vector<Target>& out) const override {
    Binder b(q);
    if (!b.Open(q.file)) return;
    const Ref* r = RefAt(b.U(), q.pos);
    if (!r) return;
    const Found f = At(b, *r, q.pos);
    if (!f.type) return;
    std::vector<Member> v;
    std::function<void(Ty, int)> add = [&](Ty t, int depth) {
      if (depth > 10) return;
      switch (t->kind) {
        case TyKind::Class:
        case TyKind::Var: v.push_back({t->sym, nullptr}); break;
        case TyKind::Prim:
        case TyKind::Unknown: break;
        default:
          for (Ty a : t->args) add(a, depth + 1);
      }
    };
    add(f.type, 0);
    AddTargets(b, v, out);
    if (Cancelled(q)) out.clear();
  }

  bool Hover(const Query& q, HoverInfo& out) const override {
    Binder b(q);
    if (!b.Open(q.file)) return false;
    const Ref* r = RefAt(b.U(), q.pos);
    if (!r) return false;
    Found f = At(b, *r, q.pos);
    out.token = r->kind == RefKind::Import ? SegmentAt(b, r->span, q.pos) : r->span;
    if (f.kind == Meaning::Package) {
      out.text = "package " + f.package;
      std::replace(out.text.begin(), out.text.end(), '/', '.');
      return true;
    }
    if (f.syms.empty()) {
      if (r->kind == RefKind::Expr && f.kind == Meaning::Value && f.type) return out.text = b.Show(f.type) + " " + string(b.U().Str(b.U().exprs[r->id].name)), true;
      return false;
    }
    size_t n = 0;
    for (auto& m : f.syms) {
      if (n++ == 8) {
        out.text += "\n...";
        break;
      }
      out.text += (n > 1 ? "\n" : "") + b.Describe(m);
    }
    if (!f.made.empty()) {
      const string e = b.TypeName(f.syms[0].sym);
      out.text = "public static " + (f.made == "values" ? e + "[] " + e + ".values()" : e + " " + e + ".valueOf(String name)");
    } else if (f.syms.size() == 1) {
      Sym s = f.syms[0].sym;
      out.doc = b.DocOf(s);
      if (out.doc.empty() && f.viaNew && f.cls) out.doc = b.DocOf(f.cls);
      if (b.D(s).flags & F_Generator) out.doc = Generated(b, s) + (out.doc.empty() ? "" : "\n" + out.doc);
      if (const Member& m = f.syms[0]; m.via && b.SourceOf(m.via)) out.doc = Delegated(b, m) + (out.doc.empty() ? "" : "\n" + out.doc);
    }
    return !Cancelled(q);
  }

  void Implementations(const Query& q, bool up, std::vector<Target>& out) const override {
    Binder b(q);
    if (!b.Open(q.file)) return;
    const Ref* r = RefAt(b.U(), q.pos);
    if (!r) return;
    const Found f = At(b, *r, q.pos);
    std::vector<Member> v;
    constexpr size_t kLimit = 2000;
    for (auto& m : f.syms) {
      if (b.IsType(m.sym) || f.viaNew) {
        const Sym t = f.viaNew && f.cls ? f.cls : m.sym;
        if (up) {
          for (Ty s : b.Supers(t)) v.push_back({s->sym, nullptr});
        } else {
          Derived d{b, q, kLimit, {}};
          d.Of(t);
          for (Sym s : d.out) v.push_back({s, nullptr});
          Bodies(b, q, t, d.out, nullptr, out);
        }
        break;
      }
      const Decl& d = b.D(m.sym);
      if (d.kind != DeclKind::Method || d.flags & (F_Static | F_Private)) continue;
      if (up) {
        Overridden(b, m, false, v);
        ByDelegate(b, q, m, true, v);
      } else {
        const Sym cls = b.Parent(m.sym);
        std::vector<DeclRef> named;
        bool first = true;
        b.ws.DeclsNamed(b.NameOf(m.sym), JavaFrontend(), named, 50000);
        for (auto& r : named) {
          if (Cancelled(q) || v.size() >= kLimit) break;
          Src* s = b.LoadFile(r.file);
          const bool own = s == b.Cur();  // (which has other numbers, and local classes)
          if (!s || (!own && r.decl >= s->u->decls.size()) || (own && !std::exchange(first, false))) continue;
          auto one = [&](DeclId d) {
            const Decl& x = s->u->decls[d];
            const Sym o{s->id, d}, in = b.Parent(o);
            if (b.NameOf(o) != b.NameOf(m.sym)) return;  // (what is generated can be another one than the index has: lombok.h)
            if (x.kind != DeclKind::Method || o == m.sym || !in || !b.IsType(in)) return;
            const Ty self = b.Self(in), site = in == cls ? nullptr : b.AsSuper(self, cls);
            if (site && b.Overrides(o, self, m.sym, site)) v.push_back({o, self});
          };
          if (own) s->x->Named(b.NameOf(m.sym), one);
          else one(r.decl);
        }
        ByDelegate(b, q, m, false, v);
        Bodies(b, q, cls, {}, &m, out);
      }
    }
    std::vector<Target> first;
    AddTargets(b, v, first);
    for (auto& t : out)
      if (std::none_of(first.begin(), first.end(), [&](const Target& o) { return o.file == t.file && o.name.pos == t.name.pos && o.whole.pos == t.whole.pos; })) first.push_back(std::move(t));
    out = std::move(first);
    if (Cancelled(q)) out.clear();
  }

  void References(const Query& q, const std::function<bool(const Occurrence&)>& found) const override {
    auto b = std::make_unique<Binder>(q);
    if (!b->Open(q.file)) return;
    const Ref* at = RefAt(b->U(), q.pos);
    if (!at) return;
    const Found m = At(*b, *at, q.pos);
    if (m.syms.empty()) return;
    Keys keys;
    std::unordered_set<string> names;
    bool local = true, ctor = false, type = false;
    auto want = [&](Sym s) {
      keys.insert(NormalKey(*b, s));
      const Decl& d = b->D(s);
      const Sym p = b->Parent(s);
      const bool component = d.kind == DeclKind::Param && p && b->D(p).kind == DeclKind::Constructor && b->D(p).flags & F_Implicit;
      if (!(d.flags & F_Local || d.kind == DeclKind::TypeParam) || component) local = false;
      if (d.kind == DeclKind::Constructor) ctor = true;
      if (b->IsType(s) && d.kind != DeclKind::EnumMember) type = true;
      names.insert(string(b->NameOf(s)));
    };
    for (auto& s : m.syms) {
      want(s.sym);
      if (b->D(s.sym).kind == DeclKind::Method) Roots(*b, s, keys);
    }
    if (!m.made.empty()) {  // of an enum: only this method
      names = {m.made};
      type = false;
    }
    // what Lombok makes from a field goes with it; asked about one of these, only that one counts
    std::vector<std::pair<FileId, Span>> sources;
    if (m.made.empty())
      for (auto& s : m.syms) {
        const Decl d = b->D(s.sym);
        const Src& x = b->SrcOf(s.sym);
        if (d.flags & F_Generator) {
          if (x.file != kNone && std::find_if(sources.begin(), sources.end(), [&](auto& o) { return o.first == x.file && o.second.pos == d.nameSpan.pos; }) == sources.end()) sources.push_back({x.file, d.nameSpan});
          continue;
        }
        const Sym p = b->Parent(s.sym);
        if (d.kind != DeclKind::Field && !(d.kind == DeclKind::Method && d.flags & F_Implicit) && !(d.kind == DeclKind::Param && p && b->D(p).kind == DeclKind::Constructor && b->D(p).flags & F_Implicit)) continue;
        for (DeclId g = (DeclId)x.u->decls.size(); g-- && x.u->decls[g].flags & F_Generator;)
          if (const DeclKind k = x.u->decls[g].kind; (k == DeclKind::Method || k == DeclKind::Field || k == DeclKind::EnumMember) && x.u->decls[g].nameSpan.pos == d.nameSpan.pos) want({s.sym.src, g});
      }
    for (auto& [f, span] : sources) {
      Occurrence o;
      o.file = f, o.span = span, o.isDecl = true;
      if (!found(o)) return;
    }
    if (type)  // the same type in other source roots
      for (auto& s : m.syms)
        if (const DeclId p = b->D(s.sym).parent; !(b->D(s.sym).flags & F_Local) && (p == kNone || b->D(b->Parent(s.sym)).kind == DeclKind::Namespace)) {
          std::vector<Sym> all;
          b->TopTypes(b->SrcOf(s.sym).package, b->NameOf(s.sym), all);
          if (std::find(all.begin(), all.end(), s.sym) != all.end())
            for (Sym x : all) keys.insert(NormalKey(*b, x));
        }
    std::vector<FileId> files{q.file};
    if (!local) {
      std::vector<FileId> all;
      for (auto& n : names) b->ws.FilesMentioning(n, JavaFrontend(), all);
      std::sort(all.begin(), all.end());
      all.erase(std::unique(all.begin(), all.end()), all.end());
      for (FileId f : all)
        if (f != q.file) files.push_back(f);
    }
    std::unordered_map<Key, bool, KeyHash> known;
    size_t used = 0;
    for (FileId f : files) {
      if (Cancelled(q)) return;
      if (f != q.file && (used > 60 || b->Held() > (8u << 20) || !b->Reopen(f))) {
        b = std::make_unique<Binder>(q), used = 0;
        if (!b->Open(f)) continue;
      }
      used++;
      const Unit& u = b->U();
      for (const Ref& ref : u.refs) {
        sv name;
        switch (ref.kind) {
          case RefKind::Decl: name = u.Str(u.decls[ref.id].name); break;
          case RefKind::Expr: name = u.Str(u.exprs[ref.id].name); break;
          case RefKind::Type: name = u.Str(u.types[ref.id].name); break;
          case RefKind::Import: name = u.Str(u.imports[ref.id].name); break;
        }
        const bool ctorCall = ref.kind == RefKind::Expr && (u.exprs[ref.id].kind == ExprKind::This || u.exprs[ref.id].kind == ExprKind::Base || name == "new");
        Span span = ref.span;
        if (ref.kind == RefKind::Import && u.imports[ref.id].moduleSpan.pos == ref.span.pos) {
          if (!type) continue;
          // a type in the path: the part with the name
          bool any = false;
          for (uint32_t p = ref.span.pos; p < ref.span.end() && !any; p = span.end() + 1) {
            span = SegmentAt(*b, ref.span, p);
            any = names.count(b->Cur()->text->substr(span.pos, span.len)) > 0;
            if (span.end() < p) break;
          }
          if (!any) continue;
        } else if (ctorCall ? !ctor : !names.count(string(name))) {
          continue;
        }
        if (Cancelled(q)) return;
        const Found x = At(*b, ref, span.pos);
        bool hit = false;
        auto one = [&](const Member& y) {
          const Key k = NormalKey(*b, y.sym);
          if (keys.count(k)) return true;
          if (b->D(y.sym).kind != DeclKind::Method || k.kind == DeclKind::Field) return false;
          auto [it, fresh] = known.try_emplace(k, false);
          if (fresh) {
            Keys up;
            Roots(*b, y, up);
            bool any = false;
            for (auto& z : up) any |= keys.count(z) > 0;
            it->second = any;
          }
          return it->second;
        };
        if (!m.made.empty() || !x.made.empty()) hit = x.made == m.made && keys.count(NormalKey(*b, x.syms[0].sym));
        else for (auto& y : x.syms) hit |= one(y);
        if (type && x.viaNew && x.cls && !ctorCall) hit |= one({x.cls, nullptr});
        if (type && ref.kind == RefKind::Decl && u.decls[ref.id].kind == DeclKind::Constructor) hit |= one({{b->Cur()->id, u.decls[ref.id].parent}, nullptr});
        if (!hit) continue;
        Occurrence o;
        o.file = f, o.span = span, o.isDecl = ref.kind == RefKind::Decl;
        if (ref.kind == RefKind::Expr) o.write = Writes(u, b->Body(), ref.id);
        else if (o.isDecl) o.write = u.decls[ref.id].init != 0;
        if (!found(o)) return;
      }
    }
  }

  void Members(const Query& q, std::vector<Target>& out, size_t limit) const override;

  void DropCaches() const override {
    DropLibraries();
    DropModules();
    DropIndexes();
    DropLombok();
  }

 private:
  // Local and anonymous classes derived from `top` or from one of `derived`: they are in the bodies of the files that
  // mention one of these names. With `m`: their methods that override it.
  static void Bodies(Binder& b, const Query& q, Sym top, const std::vector<Sym>& derived, const Member* m, std::vector<Target>& out) {
    const size_t kFiles = m ? 2000 : 400;
    std::vector<FileId> files;
    std::unordered_set<string> names{string(b.NameOf(m ? m->sym : top))};
    for (Sym s : derived)
      if (names.size() < 50 && !(b.D(s).flags & F_Readonly)) names.insert(string(b.NameOf(s)));
    for (auto& n : names)
      if (!n.empty()) b.ws.FilesMentioning(n, JavaFrontend(), files);
    std::sort(files.begin(), files.end());
    files.erase(std::unique(files.begin(), files.end()), files.end());
    const Key want = KeyOf(b, top), method = m ? KeyOf(b, m->sym) : Key{};
    const string name(m ? b.NameOf(m->sym) : sv());
    size_t n = 0;
    for (FileId f : files) {
      if (Cancelled(q) || ++n > kFiles || out.size() > 2000) return;
      const Parsed p = b.ws.Bodies(f);
      if (!p) continue;
      auto maybe = [&](TypeId t) { return t && names.count(string(p.unit->Str(p.unit->types[t].name))) > 0; };
      // (a class that is a member of a local class is not declared in the index either)
      auto inBody = [](const Unit& u, DeclId d) {
        for (int depth = 0; d != kNone && depth < 200; d = u.decls[d].parent, depth++)
          if (u.decls[d].flags & F_Local) return true;
        return false;
      };
      bool any = false;
      if (m) {
        for (auto& d : p.unit->decls) any |= d.kind == DeclKind::Method && d.parent != kNone && p.unit->Str(d.name) == name && inBody(*p.unit, d.parent);
      } else {
        for (auto& e : p.unit->exprs) any |= e.kind == ExprKind::New && e.decl != kNone && maybe(e.type);
      }
      for (DeclId i = 0; !m && i < p.unit->decls.size(); i++) {
        const Decl& d = p.unit->decls[i];
        if ((d.kind == DeclKind::Class || d.kind == DeclKind::Interface || d.kind == DeclKind::Enum) && d.bases.count && inBody(*p.unit, i))
          for (uint32_t k = 0; k < d.bases.count; k++) any |= maybe(p.unit->lists[d.bases.first + k]);
      }
      if (!any) continue;
      Binder c(q);
      if (!c.Open(f)) continue;
      const Unit& u = c.U();
      std::vector<Member> v;
      for (DeclId d = 0; d < u.decls.size(); d++) {
        const Sym s{c.Cur()->id, d};
        if (!c.IsType(s) || !inBody(u, d)) continue;
        const Ty self = c.Self(s);
        for (Ty t : c.Closure(self)) {
          if (t->kind != TyKind::Class || t->sym == s || !(KeyOf(c, t->sym) == want)) continue;
          if (!m) {
            v.push_back({s, nullptr});
            break;
          }
          const Src& src = c.SrcOf(t->sym);
          Sym base;
          src.x->Named(name, [&](DeclId o) {
            if (src.u->decls[o].parent == t->sym.decl && KeyOf(c, {src.id, o}) == method) base = {src.id, o};
          });
          if (base)
            c.Cur()->x->Named(name, [&](DeclId o) {
              if (u.decls[o].parent == d && u.decls[o].kind == DeclKind::Method && c.Overrides({s.src, o}, self, base, t)) v.push_back({{s.src, o}, self});
            });
          break;
        }
      }
      for (auto& x : v) {
        Target t = TargetOf(c, x);
        if (t.name.empty()) t.name = {t.whole.pos, 0};
        if (t.label == "(anonymous)" || c.D(x.sym).kind == DeclKind::Object) t.label = "new " + c.Show(c.Self(x.sym)) + "() { }";
        out.push_back(std::move(t));
      }
    }
  }
};

// ---------------------------------------------------------------- members and visible names
void Java::Members(const Query& q, std::vector<Target>& out, size_t limit) const {
  Binder b(q);
  if (!b.Open(q.file)) return;
  const string& text = *b.Cur()->text;
  const Unit& u = b.U();
  if (q.pos > text.size()) return;
  b.Settle(q.pos);
  std::unordered_set<string> seen;
  auto add = [&](const Member& m) {
    if (out.size() >= limit) return;
    const Decl& d = b.D(m.sym);
    if (!d.name) return;
    // (by name and parameters: an overridden one is not shown again)
    string key(b.NameOf(m.sym));
    if (d.kind == DeclKind::Method) {
      key += '(';
      for (Ty p : b.SigOf(m.sym).params) key += b.Show(b.Erase(m.site ? b.SubstSite(p, m.site) : p)) + ",";
    } else if (d.kind == DeclKind::TypeParam || b.IsType(m.sym)) {
      key += '#';
    }
    if (!seen.insert(key).second) return;
    Target t;
    t.label = b.Label(m), t.kind = d.kind, t.flags = d.flags, t.ident = b.NameOf(m.sym);
    if (b.SrcOf(m.sym).file != kNone) t.file = b.SrcOf(m.sym).file, t.name = d.nameSpan, t.whole = d.span;
    out.push_back(std::move(t));
  };
  auto made = [&](const char* ident, const string& label, DeclKind kind) {
    if (out.size() >= limit || !seen.insert(ident).second) return;
    Target t;
    t.kind = kind, t.ident = ident, t.label = label;
    out.push_back(std::move(t));
  };
  // what a value or a type has. ref: behind "::"
  auto members = [&](Ty t, bool type, bool ref, bool self) {
    if (t->kind == TyKind::Array) {
      if (!ref && !type) made("length", "int length", DeclKind::Field);
      if (!type || ref) made("clone", b.Show(t) + " clone()", DeclKind::Method);
      if (ref && type) made("new", "new " + b.Show(t), DeclKind::Constructor);
    }
    const std::vector<Ty> all = b.Closure(t);
    const bool value = !type && !ref;  // the static members come last then, and those of an interface not at all
    for (size_t k = 0; k < all.size() * (value ? 2 : 1); k++) {
      const size_t i = k % all.size();
      const Ty c = all[i];
      if (c->kind != TyKind::Class || Cancelled(q)) continue;
      b.Children(c->sym, [&](Sym s) {
        const Decl& d = b.D(s);
        const Member m{s, c};
        const bool isType = b.IsType(s) && d.kind != DeclKind::EnumMember, isStatic = d.flags & F_Static || d.kind == DeclKind::EnumMember || isType;
        if (d.kind != DeclKind::Method && d.kind != DeclKind::Field && d.kind != DeclKind::EnumMember && !isType) return;
        if (d.kind == DeclKind::Field && d.flags & F_Implicit && !(d.flags & F_Generator) && !self) return;  // the field of a record: the accessor is there
        if (ref ? d.kind != DeclKind::Method || (!type && isStatic) : type ? !isStatic : isType) return;
        if (value && isStatic != (k >= all.size())) return;
        if ((i || value) && isStatic && d.kind == DeclKind::Method && b.IsInterface(c->sym)) return;
        if (i && d.flags & F_Private && !self) return;
        if (!b.Accessible(m)) return;
        add(m);
      });
      if ((!type || ref) && k < all.size())
        for (const Member& m : b.Delegates(c)) add(m);
      if (type && b.D(c->sym).kind == DeclKind::Enum) {
        made("values", b.Show(c) + "[] values()", DeclKind::Method);
        made("valueOf", b.Show(c) + " valueOf(String name)", DeclKind::Method);
      }
    }
    if (ref && type && t->kind == TyKind::Class && !b.IsInterface(t->sym)) made("new", "new " + b.Show(t), DeclKind::Constructor);
  };
  auto outside = [&](const string& name, const string& package, DeclKind kind) {
    if (out.size() >= limit || !seen.insert(name + "#").second) return;
    Target t;
    t.kind = kind, t.ident = name, t.label = package.empty() ? name : package + "." + name;
    std::replace(t.label.begin(), t.label.end(), '/', '.');
    out.push_back(std::move(t));
  };
  auto typesOf = [&](const string& package) {
    string dotted = package;
    std::replace(dotted.begin(), dotted.end(), '/', '.');
    if (!package.empty()) {
      std::vector<DeclRef> files;
      b.ws.DeclsNamed(dotted, JavaFrontend(), files, 1000);
      for (auto& r : files) {
        if (Cancelled(q) || out.size() >= limit) return;
        const Src* s = r.file == q.file ? b.Cur() : b.LoadFile(r.file);
        if (!s) continue;
        for (DeclId d = 0; d < s->u->decls.size(); d++)
          if (const Sym y{s->id, d}; b.IsType(y) && !(s->u->decls[d].flags & F_Local) && s->u->decls[d].parent != kNone && s->u->decls[s->u->decls[d].parent].kind == DeclKind::Namespace) add({y, nullptr});
      }
    }
    std::vector<string> names;
    for (auto& j : b.Lib().Jars()) j->Types(package, names);
    for (auto& n : names) outside(n, package, DeclKind::Class);
  };
  auto packagesOf = [&](const string& package) {
    std::vector<string> names;
    for (auto& j : b.Lib().Jars()) j->Packages(package, names);
    // of the workspace: from the packages the files here are in
    const string dotted = package.empty() ? "" : [&] {
      string d = package + "/";
      std::replace(d.begin(), d.end(), '/', '.');
      return d;
    }();
    std::vector<FileId> files;
    if (!package.empty()) b.ws.FilesMentioning(sv(package).substr(package.rfind('/') + 1), JavaFrontend(), files);
    size_t n = 0;
    for (FileId f : files) {
      if (Cancelled(q) || ++n > 2000) break;
      const auto s = b.ws.Stub(f);
      if (!s || s->decls.empty() || s->decls[0].kind != DeclKind::Namespace) continue;
      const sv p = s->Str(s->decls[0].name);
      if (p.starts_with(dotted) && p.size() > dotted.size()) names.push_back(string(p.substr(dotted.size(), p.find('.', dotted.size()) - dotted.size())));
    }
    for (auto& x : names) outside(x, package, DeclKind::Namespace);
  };

  // is it behind a dot? (what is already typed of the name is skipped)
  uint32_t p = q.pos;
  auto space = [&](uint32_t i) {
    while (i && isspace((unsigned char)text[i - 1])) i--;
    return i;
  };
  auto word = [&](uint32_t i) {
    while (i && (isalnum((unsigned char)text[i - 1]) || text[i - 1] == '_' || text[i - 1] == '$' || (unsigned char)text[i - 1] >= 0x80)) i--;
    return i;
  };
  uint32_t dot = space(word(p));
  if (dot && text[dot - 1] == '>') {  // a.<T>name
    uint32_t i = dot - 1, deep = 1;
    while (i && deep && dot - i < 400 && text[i - 1] != ';') i--, deep += text[i] == '>' ? 1 : text[i] == '<' ? -1 : 0;
    if (!deep && space(i) && (text[space(i) - 1] == '.' || text[space(i) - 1] == ':')) dot = space(i);
  }
  if (dot && text[dot - 1] == '.') {  // the end of a sentence in the comment above
    size_t k = text.rfind('\n', dot - 1);
    bool quoted = false;
    for (k = k == string::npos ? 0 : k + 1; k + 1 < dot; k++) {
      if (text[k] == '\\') k++;
      else if (text[k] == '"') quoted = !quoted;
      else if (!quoted && text[k] == '/' && text[k + 1] == '/') {
        dot = 0;
        break;
      }
    }
  }
  const bool ref = dot > 1 && text[dot - 1] == ':' && text[dot - 2] == ':';
  if (ref || (dot && text[dot - 1] == '.' && !(dot > 1 && (text[dot - 2] == '.' || isdigit((unsigned char)text[dot - 2])) && word(dot - 1) == dot - 1))) {
    uint32_t end = space(dot - (ref ? 2 : 1));
    ExprId e = 0;
    for (uint32_t stop = end; !e;) {
      for (ExprId i = 1; i < u.exprs.size(); i++) {
        const Expr& x = u.exprs[i];
        if (x.span.end() == stop && x.kind != ExprKind::None && (!e || x.span.pos < u.exprs[e].span.pos)) e = i;
      }
      if (e || !stop || text[stop - 1] != ')') break;
      stop = space(stop - 1);  // (a parenthesis is not an expression of its own)
    }
    if (e) {
      const Expr& x = u.exprs[e];
      if (x.kind == ExprKind::Name || (x.kind == ExprKind::Member && x.op != Op::Other)) {
        const Meaning m = b.NameMeaning(e);
        if (m.kind == Meaning::Value || m.kind == Meaning::Type) return members(m.type, m.kind == Meaning::Type, ref, false);
        if (m.kind == Meaning::Package && !ref) return packagesOf(m.package), typesOf(m.package);
        // (a name alone in front of the dot does not say that it could be a package)
        if (m.kind == Meaning::None && x.kind == ExprKind::Name && !ref) return packagesOf(string(u.Str(x.name))), typesOf(string(u.Str(x.name)));
        return;
      }
      const bool self = x.kind == ExprKind::This || x.kind == ExprKind::Base;
      const Ty t = b.TypeOf(e);
      if (t->kind != TyKind::Unknown) members(t, false, ref, self);
      return;
    }
    // in an import or a type: the names in front of the dot
    std::vector<string> names;
    while (end) {
      const uint32_t w = word(end);
      if (w == end) break;
      names.insert(names.begin(), text.substr(w, end - w));
      end = space(w);
      if (!end || text[end - 1] != '.') break;
      end = space(end - 1);
    }
    if (names.empty()) return;
    const uint32_t line = (uint32_t)text.rfind('\n', dot ? dot - 1 : 0) + 1;
    const bool import = text.compare(line, 7, "import ") == 0 || text.compare(line, 8, "package ") == 0;
    Ty t = import ? nullptr : b.LookupType(*b.Cur(), names[0], dot);
    string package = names[0];
    for (size_t i = 1; i < names.size(); i++) {
      if (t) {
        t = b.MemberType(t, names[i]);
        if (!t) return;
      } else if (const Sym c = b.TopType(package, names[i])) {
        t = b.Raw(c);
      } else {
        package += "/" + names[i];
      }
    }
    if (t) return members(t, true, false, false);
    packagesOf(package), typesOf(package);
    return;
  }

  // ---- the names that can be used here
  const uint32_t at = word(p);
  const DeclId in = b.DeclAt(*b.Cur(), at);
  const uint32_t cur = b.Cur()->id;
  for (DeclId d = in; d != kNone; d = u.decls[d].parent) {
    b.Children({cur, d}, [&](Sym s) {
      const Decl& x = b.D(s);
      if (x.kind == DeclKind::TypeParam || (x.flags & F_Local && x.kind != DeclKind::Label && x.visible.has(at))) add({s, nullptr});
    });
    if (b.IsType({cur, d}) && !(d == in && at < u.decls[d].body.pos)) {
      const std::vector<Ty> all = b.Closure(b.Self({cur, d}));
      for (size_t i = 0; i < all.size(); i++) {
        if (all[i]->kind != TyKind::Class || Cancelled(q)) continue;
        b.Children(all[i]->sym, [&](Sym s) {
          const Decl& x = b.D(s);
          if (x.kind != DeclKind::Method && x.kind != DeclKind::Field && x.kind != DeclKind::EnumMember && !b.IsType(s)) return;
          if (i && (x.flags & F_Private || (x.flags & F_Static && x.kind == DeclKind::Method && b.IsInterface(all[i]->sym)))) return;
          if (b.Accessible({s, all[i]})) add({s, all[i]});
        });
        for (const Member& m : b.Delegates(all[i])) add(m);
        if (b.D(all[i]->sym).kind == DeclKind::Enum) {
          made("values", b.Show(all[i]) + "[] values()", DeclKind::Method);
          made("valueOf", b.Show(all[i]) + " valueOf(String name)", DeclKind::Method);
        }
      }
    }
  }
  for (DeclId d = 0; d < u.decls.size(); d++)
    if (b.IsType({cur, d}) && !(u.decls[d].flags & F_Local) && (u.decls[d].parent == kNone || u.decls[u.decls[d].parent].kind == DeclKind::Namespace)) add({{cur, d}, nullptr});
  for (const Import& i : u.imports) {
    if (Cancelled(q)) return;
    const string module = Slashed(u.Str(i.module));
    if (i.kind == ImportKind::Named) {
      if (const Sym t = b.TypeByPath(module.empty() ? string(u.Str(i.name)) : module + "/" + string(u.Str(i.name)))) add({t, nullptr});
    } else if (i.kind == ImportKind::Static) {
      const Sym t = b.TypeByPath(module);
      if (!t) continue;
      const std::vector<Ty> all = b.Closure(b.Self(t));
      for (Ty c : all)
        if (c->kind == TyKind::Class)
          b.Children(c->sym, [&](Sym s) {
            const Decl& x = b.D(s);
            if ((x.flags & F_Static || x.kind == DeclKind::EnumMember || b.IsType(s)) && (!i.name || b.NameOf(s) == u.Str(i.name)) && x.kind != DeclKind::Constructor && b.Accessible({s, c})) add({s, c});
          });
    }
  }
  typesOf(b.Cur()->package);
  for (const Import& i : u.imports)
    if (i.kind == ImportKind::Namespace) typesOf(Slashed(u.Str(i.module)));
  typesOf("java/lang");
  packagesOf("");
  if (Cancelled(q)) out.clear();
}

}  // namespace
}  // namespace lang::java

namespace lang {
const Semantics* JavaSemantics() {
  static const java::Java sema;
  return &sema;
}
}  // namespace lang
