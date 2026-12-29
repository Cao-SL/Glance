// The Python resolver: the questions of sema.h.
//
// One question makes one Ctx (ctx.h) that holds everything it works out and is thrown away with it. What outlives a
// question (info.cpp): tables beside the Units of the files looked at, and the answers of the file system (modules.cpp);
// both bounded, neither tied to a Workspace object.
//
//  - A declaration is named by the stub of its file where that has it (DH), so that the same thing found from its own file
//    and from another one is equal. What a name leads to is an Ent: a declaration, a module, a field of a namedtuple(..).
//  - names.cpp: scopes as Python has them. Order counts where code runs in order: a class or module variable that is only
//    assigned further down is not what a name means.
//  - types.cpp / infer.cpp / members.cpp: types are hash-consed nodes. Unk is "not known", unlike Any. A look-up in it says
//    Maybe, and that is how a missing package leads to no answer, not to a wrong one. The type of a variable is that of the
//    values that get to the place: a later one in the same block replaces the earlier ones, branches add up; isinstance, "is
//    None" and truth around the place narrow it.
//  - What is found while something is still being worked out is not kept (Once, ctx.h).
//  - The built-in names and the standard library have their types from typeshed's stubs (modules.h); a jump goes to the .py
//    the stub describes when there is one (Ctx::Source). Without the stubs nothing is said about built-in types.
//  - A member of a value of unknown type: the members of that name in the workspace's classes, if what else is asked of the
//    value fits (Ctx::Guess), as a list to pick from.
#include "ctx.h"

namespace lang::py {
namespace {

constexpr uint64_t kSteps = 400000, kStepsEach = 40000;

struct What {
  std::vector<Ent> e;
  bool decl = false;     // the place is a declaration itself
  bool guessed = false;  // by name only
  Span token;
  uint32_t f = kNone;
  Ref ref;
};

const Ref* RefAt(const Unit& u, uint32_t pos) {
  auto it = std::upper_bound(u.refs.begin(), u.refs.end(), pos, [](uint32_t p, const Ref& r) { return p < r.span.pos; });
  if (it == u.refs.begin()) return nullptr;
  --it;
  return it->span.has(pos) || it->span.end() == pos ? &*it : nullptr;
}

// Where something is that only its place names: an import that leads nowhere.
Ent PlaceIn(uint32_t f, Span s) { return Ent{{}, 0, {f, 1}, s}; }

// Its overloads, the other accessors; all: whatever has the name there (def in both branches of an if).
void Siblings(Ctx& c, DH d, std::vector<Ent>& out, bool all) {
  Add(out, Ent{d});
  if (!c.IsFn(d)) return;
  for (DeclId k : c.I(d).Named(c.D(d).parent, c.D(d).name)) {
    const DH s{d.f, k | (d.id & kBody)};
    if (c.IsFn(s) && (all || (c.D(s).flags & F_Partial) || (c.D(d).flags & F_Partial) || c.D(d).kind == DeclKind::Property)) Add(out, Ent{s});
  }
}

void ByName(Ctx& c, EH arg, std::vector<Ent>& out) {
  const Body& b = *c.files[arg.f].body;
  const uint32_t o = b.owner[arg.id];
  if ((o & Body::Mask) != Body::Child) return;
  const EH call{arg.f, o & ~Body::Mask};
  const Expr& x = c.E(call);
  const string name(c.Name(arg));
  auto field = [&](DH cls) {
    std::vector<Found> v;
    c.Member(c.Inst(cls), name, v);
    for (const Found& f : v) Add(out, f.e);
  };
  if (x.kind == ExprKind::Other) {  // case P(x=..)
    const EH cls = x.args.count ? c.Arg(call, 0) : EH();
    if (const DH d = c.ClassOf(c.TypeOfExpr(cls)); d && d.f != kNone) field(d);
    return;
  }
  if (x.kind != ExprKind::Call || !x.a) return;
  const T callee = c.TypeOfExpr(c.Sub(call, x.a));
  bool own = false;
  auto fns = c.CallOf(call).fns;
  std::vector<Argu> args;
  if (fns.empty()) args = c.Args(call), fns = c.CallWith(callee, args).fns;
  if (c.Y(callee).k == K::Cls && c.Y(callee).a != kNone && c.Name(c.ClassOf(callee)) == "partial" && x.args.count) {  // partial(f, x=..)
    args = c.Args(call);
    args.erase(args.begin());
    fns = c.CallWith(c.TypeOfExpr(c.Arg(call, 0)), args).fns;
  }
  for (T f : fns) {
    const Ty y = c.Y(f);
    if (y.k != K::Func) continue;
    if (c.Name(DH{y.a, y.b}) == "__init__" || c.Name(DH{y.a, y.b}) == "__new__") own = true;
    for (const Param& p : c.Params({y.a, y.b}))
      if (p.name == name && !p.args && !p.kwargs) Add(out, Ent{p.d});
  }
  if (!out.empty()) return;
  c.Each(callee, [&](T t) {
    const Ty y = c.Y(t);
    if (y.k != K::Cls || y.a == kNone) return;
    const ClassInfo& ci = c.Class(c.ClassOf(t));
    bool data = ci.data || ci.tuple || ci.typedDict;
    for (T m : ci.mro)
      if (c.Y(m).k == K::Inst && c.D(c.ClassOf(m)).flags & F_Record) data = true;
    if (data || !own) {
      std::vector<Found> v;
      if (data) c.Member(c.Inst(c.ClassOf(t)), name, v);
      for (const Found& f : v)
        if (!f.e.d || c.IsVar(f.e.d)) Add(out, f.e);
    }
  });
}

void Resolve(Ctx& c, uint32_t f, const Ref& r, What& w, bool guess) {
  const Unit& u = *c.files[f].body->u;
  w.token = r.span, w.f = f, w.ref = r;
  switch (r.kind) {
    case RefKind::Decl: {
      w.decl = true;
      const DH d = c.FromBody(f, r.id);
      if (c.D(d).kind == DeclKind::Field && (c.D(d).flags & F_Implicit)) {  // self.x = ..: declared by a base class?
        std::vector<Found> v;
        c.Member(c.Inst(c.Parent(d)), c.Name(d), v);
        for (const Found& k : v) Add(w.e, k.e);
        if (!w.e.empty()) return;
      }
      Siblings(c, d, w.e, false);
      return;
    }
    case RefKind::Type: c.TypeEnts({f, r.id | kBody}, w.e); break;
    case RefKind::Import: {
      const Import& m = u.imports[r.id];
      if (m.kind == ImportKind::ExportName) {
        if (m.alias || m.name) c.In(f, true, kNone, m.alias ? m.alias : m.name, kNone, false, w.e, nullptr);
      } else if (r.span.pos == m.moduleSpan.pos || m.kind == ImportKind::All || m.kind == ImportKind::Side || m.kind == ImportKind::Namespace) {
        if (const uint32_t mod = c.Resolve(f, u.atoms[m.module])) w.e.push_back(Ent{{}, mod});
      } else {
        c.Follow(f, true, r.id, w.e);
      }
      break;
    }
    case RefKind::Expr: {
      const EH e{f, r.id};
      const Expr& x = c.E(e);
      if (x.kind == ExprKind::Name) {
        std::vector<uint32_t> im;
        c.Lookup(f, true, c.Name(e), x.nameSpan.pos, w.e, nullptr, &im);
        if (w.e.empty() && !im.empty())
          for (uint32_t i : im) Add(w.e, PlaceIn(f, u.imports[i].aliasSpan.len ? u.imports[i].aliasSpan : u.imports[i].span));
      } else if (x.kind == ExprKind::Member && x.a) {
        std::vector<Found> v;
        c.Member(c.TypeOfExpr(c.Sub(e, x.a)), c.Name(e), v);
        for (const Found& k : v) Add(w.e, k.e);
        if (w.e.empty() && guess && !c.stopped) c.Guess(e, w.e), w.guessed = true;
      } else if (x.kind == ExprKind::NamedArg) {
        ByName(c, e, w.e);
      }
      break;
    }
  }
  c.Tidy(w.e);
}

// What a use leads to, of the several declarations one thing has: the function behind its overloads, the getter.
void Best(Ctx& c, std::vector<Ent>& v) {
  auto drop = [&](auto&& f) {
    size_t n = 0;
    for (const Ent& e : v) n += e.d && f(e.d);
    if (n && n < v.size()) v.erase(std::remove_if(v.begin(), v.end(), [&](const Ent& e) { return e.d && f(e.d); }), v.end());
  };
  bool getter = false;
  for (const Ent& e : v)
    if (e.d) getter = getter || (c.D(e.d).flags & F_Getter);
  // class C, and then C = decorate(C)
  auto wraps = [&](auto&& self, EH e, std::string_view name, int depth) -> bool {
    if (!e || depth > 6) return false;
    if (c.E(e).kind == ExprKind::Name) return depth && c.Name(e) == name;
    if (c.E(e).kind == ExprKind::Call)
      for (uint32_t i = 0; i < c.E(e).args.count; i++)
        if (self(self, c.Arg(e, i), name, depth + 1)) return true;
    return false;
  };
  if (std::any_of(v.begin(), v.end(), [&](const Ent& e) { return e.d && (c.IsFn(e.d) || c.D(e.d).kind == DeclKind::Class); }))
    drop([&](DH d) {
      const DH b = c.IsVar(d) && !c.D(d).type ? c.ToBody(d) : DH();
      return b && wraps(wraps, {b.f, c.D(b).init}, c.Name(d), 0);
    });
  if (getter) drop([&](DH d) { return (c.D(d).flags & (F_Setter | F_Getter)) == F_Setter; });
  // overloads, where what they are of is there too
  const std::vector<Ent> all = v;
  drop([&](DH d) {
    if (!(c.D(d).flags & F_Partial)) return false;
    return std::any_of(all.begin(), all.end(), [&](const Ent& e) { return e.d && e.d.f == d.f && c.D(e.d).parent == c.D(d).parent && c.IsFn(e.d) && !(c.D(e.d).flags & (F_Partial | F_Setter)); });
  });
}

bool ToTarget(Ctx& c, const Ent& e, Target& t, bool label = true) {
  if (e.mod) {
    const uint32_t f = c.mods[e.mod].f;
    if (f == kNone) return false;
    t.file = c.files[f].id, t.kind = DeclKind::Namespace;
  } else if (e.at) {
    t.file = c.files[e.at.f].id, t.name = t.whole = e.place, t.kind = DeclKind::Field;
  } else if (e.d) {
    const Decl& d = c.D(e.d);
    t.file = c.files[e.d.f].id, t.name = d.nameSpan, t.whole = d.span, t.kind = d.kind, t.flags = d.flags;
  } else {
    return false;
  }
  if (label) t.label = c.Label(e);
  return true;
}

void Put(Ctx& c, const std::vector<Ent>& v, std::vector<Target>& out, bool asIs = false) {
  std::vector<Ent> s;
  for (const Ent& e : v) asIs ? Add(s, e) : c.Source(e, s);
  for (const Ent& e : s) {
    Target t;
    if (!ToTarget(c, e, t)) continue;
    if (std::none_of(out.begin(), out.end(), [&](const Target& o) { return o.file == t.file && o.name.pos == t.name.pos && o.kind == t.kind; })) out.push_back(std::move(t));
  }
}

struct Question {
  Ctx c;
  uint32_t f = kNone;
  const Ref* r = nullptr;
  Question(const Query& q) : c(*q.ws, q.cancel) {
    c.maxSteps = kSteps;
    f = c.FileOf(q.file);
    if (f == kNone || !c.BodyOf(f)) {
      f = kNone;
      return;
    }
    c.SetHome(f);
    r = RefAt(*c.files[f].body->u, q.pos);
  }
  explicit operator bool() const { return f != kNone && r; }
};

bool Cancelled(const Query& q) { return q.cancel && q.cancel->load(std::memory_order_relaxed); }

// The text of a docstring: without its quotes and its indentation.
string Docstring(std::string_view s) {
  size_t i = 0;
  bool raw = false;
  while (i < s.size() && s[i] != '"' && s[i] != '\'') raw = raw || (s[i] | 32) == 'r', i++;
  const size_t q = s.size() - i >= 6 && s[i + 1] == s[i] && s[i + 2] == s[i] ? 3 : 1;
  if (s.size() < i + 2 * q) return {};
  s = s.substr(i + q, s.size() - i - 2 * q);
  string t;
  for (size_t k = 0; k < s.size() && t.size() < 20000; k++) {
    if (s[k] == '\r') continue;
    if (s[k] == '\\' && !raw && k + 1 < s.size()) {
      const char n = s[++k];
      if (n == 'n') t += '\n';
      else if (n == 't') t += '\t';
      else if (n == '\n') continue;
      else if (n == '\\' || n == '"' || n == '\'') t += n;
      else t += '\\', t += n;
      continue;
    }
    t += s[k];
  }
  std::vector<string> lines;
  for (size_t at = 0; at <= t.size();) {
    size_t e = t.find('\n', at);
    if (e == string::npos) e = t.size();
    lines.push_back(t.substr(at, e - at));
    at = e + 1;
  }
  size_t cut = string::npos;
  for (size_t k = 1; k < lines.size(); k++)
    if (const size_t w = lines[k].find_first_not_of(" \t"); w != string::npos) cut = std::min(cut, w);
  string out;
  for (size_t k = 0; k < lines.size(); k++) {
    string l = lines[k];
    if (!k) l.erase(0, std::min(l.find_first_not_of(" \t"), l.size()));
    else if (cut != string::npos) l.erase(0, std::min(cut, l.size()));
    while (!l.empty() && (l.back() == ' ' || l.back() == '\t')) l.pop_back();
    if (k) out += '\n';
    out += l;
  }
  while (!out.empty() && out.back() == '\n') out.pop_back();
  while (!out.empty() && out[0] == '\n') out.erase(0, 1);
  return out;
}

string ModuleDoc(const string& s) {
  size_t i = s.starts_with("\xEF\xBB\xBF") ? 3 : 0;
  while (i < s.size()) {
    if (s[i] == '#') i = std::min(s.find('\n', i), s.size());
    else if (isspace((uint8_t)s[i])) i++;
    else break;
  }
  size_t q = i;
  while (q < s.size() && q < i + 2 && isalpha((uint8_t)s[q])) q++;
  if (q >= s.size() || (s[q] != '"' && s[q] != '\'')) return {};
  const bool three = s.compare(q, 3, string(3, s[q])) == 0;
  size_t e = q + (three ? 3 : 1);
  for (; e < s.size(); e++) {
    if (s[e] == '\\') e++;
    else if (three ? s.compare(e, 3, string(3, s[q])) == 0 : s[e] == s[q]) return Docstring(std::string_view(s).substr(i, e + (three ? 3 : 1) - i));
    else if (!three && s[e] == '\n') return {};
  }
  return {};
}

string DocFor(Ctx& c, const Ent& e) {
  std::vector<Ent> v{e};
  c.Source(e, v);
  for (const Ent& x : v) {
    if (x.mod) {
      const uint32_t f = c.mods[x.mod].f;
      if (f == kNone) continue;
      const Body* b = c.BodyOf(f);
      if (string d = b ? ModuleDoc(*b->text) : string(); !d.empty()) return d;
      continue;
    }
    if (!x.d) continue;
    string d = c.DocOf(x.d);
    if (d.empty() && c.D(x.d).kind == DeclKind::Class) {
      std::vector<Ent> in;
      c.Own(x.d, "__init__", in, false);
      for (const Ent& i : in)
        if (i.d && d.empty()) d = c.DocOf(i.d);
    }
    if (d.empty() && c.IsFn(x.d) && c.Parent(x.d)) {  // of what it overrides
      const DH cls = c.OuterClass(x.d);
      if (cls) {
        const auto mro = c.Class(cls).mro;
        for (size_t i = 1; i < mro.size() && d.empty(); i++) {
          if (c.Y(mro[i]).k != K::Inst || c.IsBuiltin(mro[i], "object")) continue;
          std::vector<Ent> in;
          c.Own(c.ClassOf(mro[i]), c.Name(x.d), in, false);
          for (const Ent& k : in)
            if (k.d && c.IsFn(k.d) && d.empty()) d = c.DocOf(k.d);
        }
      }
    }
    if (!d.empty()) return Docstring(d);
  }
  return {};
}

// A declaration as something to compare between questions.
using Key = std::pair<FileId, uint32_t>;
void Keys(Ctx& c, const std::vector<Ent>& v, std::vector<Key>& out) {
  std::vector<Ent> s;
  for (const Ent& e : v) Add(s, e), c.Source(e, s);
  for (const Ent& e : s) {
    Target t;
    if (ToTarget(c, e, t, false)) out.push_back({t.file, t.kind == DeclKind::Namespace ? kNone : t.name.pos});
  }
}

class Python : public Semantics {
 public:
  void Definition(const Query& q, std::vector<Target>& out) const override {
    Question k(q);
    if (!k) return;
    What w;
    Resolve(k.c, k.f, *k.r, w, true);
    if (Cancelled(q)) return;
    if (!w.decl) Best(k.c, w.e);
    Put(k.c, w.e, out, w.decl);
  }

  void TypeDefinition(const Query& q, std::vector<Target>& out) const override {
    Question k(q);
    if (!k) return;
    Ctx& c = k.c;
    What w;
    Resolve(c, k.f, *k.r, w, false);
    T t = tUnkOf();
    if (k.r->kind == RefKind::Expr && c.E({k.f, k.r->id}).kind != ExprKind::NamedArg) t = c.TypeOfExpr({k.f, k.r->id});
    else if (k.r->kind == RefKind::Type) t = c.Annotation({k.f, k.r->id | kBody});
    else if (!w.e.empty()) t = c.EntValue(w.e[0]);
    std::vector<Ent> v;
    std::function<void(T, int)> add = [&](T x, int depth) {
      const Ty y = c.Y(x);
      if (depth > 4) return;
      if (y.k == K::Union) {
        for (T p : y.args)
          if (p != Ctx::tNone) add(p, depth + 1);
      } else if (y.k == K::Cls && y.a != kNone) {
        Add(v, Ent{{y.a, y.b}});
      } else if (y.k == K::Mod) {
        Add(v, Ent{{}, y.a});
      } else if (y.k == K::Func && c.IsFn({y.a, y.b})) {
        Add(v, Ent{{y.a, y.b}});
      } else if (const T b = c.AsClass(x); b && b != x) {
        add(b, depth + 1);
      } else if (y.k == K::Inst) {
        Add(v, Ent{{y.a, y.b}});
      }
    };
    add(t, 0);
    if (Cancelled(q)) return;
    Put(c, v, out);
  }

  bool Hover(const Query& q, HoverInfo& out) const override {
    Question k(q);
    if (!k) return false;
    Ctx& c = k.c;
    What w;
    Resolve(c, k.f, *k.r, w, true);
    if (w.e.empty() || Cancelled(q)) return false;
    out.token = w.token;
    if (!w.decl) Best(c, w.e);
    T t = Ctx::tUnk;
    const EH at = k.r->kind == RefKind::Expr ? EH{k.f, k.r->id} : EH();
    if (at && !w.guessed && c.E(at).kind != ExprKind::NamedArg) t = c.TypeOfExpr(at);
    size_t n = 0;
    for (const Ent& e : w.e) {
      if (++n > 8) break;
      string s = e.at && e.at.id == 1 ? "(import) " + c.Label(e) : c.HoverText(e, w.e.size() == 1 ? t : Ctx::tUnk, at);
      if (s.empty() || ("\n" + out.text + "\n").find("\n" + s + "\n") != string::npos) continue;
      out.text += (out.text.empty() ? "" : "\n") + s;
    }
    for (const Ent& e : w.e)
      if (out.doc.empty() && !w.guessed) out.doc = DocFor(c, e);
    return !out.text.empty() && !Cancelled(q);
  }

  void References(const Query& q, const std::function<bool(const Occurrence&)>& found) const override {
    std::vector<Key> keys;
    string name, also;
    bool local = false, param = false;
    {
      Question k(q);
      if (!k) return;
      Ctx& c = k.c;
      What w;
      Resolve(c, k.f, *k.r, w, false);
      if (w.e.empty() || Cancelled(q)) return;
      // all of one thing, whichever of its declarations was found
      std::vector<Ent> all;
      for (const Ent& e : w.e)
        if (e.d) Siblings(c, e.d, all, true);
        else Add(all, e);
      Keys(c, all, keys);
      const Ent& e = w.e[0];
      if (e.mod) {
        name = c.ModName(e.mod);
        name = name.substr(name.rfind('.') + 1);
      } else if (e.at) {
        name = std::string_view(*c.files[e.at.f].body->text).substr(e.place.pos, e.place.len);
        local = e.at.id == 1;
      } else {
        name = c.Name(e.d);
        const Decl& d = c.D(e.d);
        local = (d.flags & F_Local) && d.kind != DeclKind::Param;
        for (DH p = c.Parent(e.d); p && !local; p = c.Parent(p)) local = (c.D(p).flags & F_Local) || (c.D(p).kind == DeclKind::Function && !c.D(p).name);
        if (d.kind == DeclKind::Param && !local) {
          param = true;
          const DH fn = c.Parent(e.d);
          also = c.Name(fn);
          if (also == "__init__" || also == "__new__" || also == "__call__")
            if (const DH cls = c.OuterClass(fn)) also = c.Name(cls);
        }
      }
    }
    if (keys.empty() || name.empty()) return;
    std::vector<FileId> files{q.file};
    if (!local) {
      const Frontend* fe = q.ws->FrontendOf(q.file);
      std::vector<FileId> m;
      q.ws->FilesMentioning(name, fe, m);
      if (param) {
        std::vector<FileId> n, both;
        q.ws->FilesMentioning(also, fe, n);
        std::sort(n.begin(), n.end());
        for (FileId f : m)
          if (std::binary_search(n.begin(), n.end(), f)) both.push_back(f);
        m = std::move(both);
      }
      for (const Key& k : keys)
        if (std::find(files.begin(), files.end(), k.first) == files.end()) files.push_back(k.first);
      std::vector<FileId> seen = files;
      std::sort(seen.begin(), seen.end());
      for (FileId f : m)
        if (!std::binary_search(seen.begin(), seen.end(), f)) files.push_back(f);
    }
    for (FileId file : files) {
      if (Cancelled(q)) return;
      Ctx c(*q.ws, q.cancel);
      const uint32_t f = c.FileOf(file);
      if (f == kNone) continue;
      if (!c.files[f].stub->Find(name) && !local && file != q.file) continue;
      if (!c.BodyOf(f)) continue;
      c.SetHome(f);
      const Body& b = *c.files[f].body;
      const Unit& u = *b.u;
      std::vector<Atom> names;
      if (const Atom a = b.Find(name)) names.push_back(a);
      for (const Import& m : u.imports)
        if (m.alias && m.alias != m.name && ((m.name && u.atoms[m.name] == name) || (m.kind == ImportKind::All && string_view_ends(u.atoms[m.module], name)))) names.push_back(m.alias);
      std::unordered_set<ExprId> writes;
      for (auto& [_, w] : b.writes) writes.insert(w.target);
      for (const Ref& r : u.refs) {
        Atom a = 0, a2 = 0;
        switch (r.kind) {
          case RefKind::Decl: a = u.decls[r.id].name; break;
          case RefKind::Expr: a = u.exprs[r.id].name; break;
          case RefKind::Type: a = u.types[r.id].name; break;
          case RefKind::Import: a = u.imports[r.id].alias, a2 = u.imports[r.id].name; break;
        }
        bool may = std::find(names.begin(), names.end(), a) != names.end() || (a2 && std::find(names.begin(), names.end(), a2) != names.end());
        if (!may && r.kind == RefKind::Import) may = std::string_view(*b.text).substr(r.span.pos, r.span.len) == name;
        if (!may) continue;
        if (param && file != keys[0].first && !(r.kind == RefKind::Expr && u.exprs[r.id].kind == ExprKind::NamedArg)) continue;
        if (c.stopped && !Cancelled(q)) c.stopped = false;
        c.steps = 0, c.maxSteps = kStepsEach;
        What w;
        Resolve(c, f, r, w, false);
        std::vector<Key> mine;
        Keys(c, w.e, mine);
        if (std::none_of(mine.begin(), mine.end(), [&](const Key& k) { return std::find(keys.begin(), keys.end(), k) != keys.end(); })) continue;
        Occurrence o;
        o.file = file, o.span = r.span;
        const char first = (*b.text)[r.span.pos];
        if (first == '"' || first == '\'') o.span.pos++, o.span.len = o.span.len > 2 ? o.span.len - 2 : 1;
        if (r.kind == RefKind::Decl) {
          // the place asked about may be one of several declarations; a write is one that stores
          o.isDecl = true;
          const Decl& d = u.decls[r.id];
          o.write = d.init != 0 && d.kind != DeclKind::Param && d.kind != DeclKind::Class;
        } else {
          o.write = r.kind == RefKind::Expr && writes.count(r.id);
        }
        if (Cancelled(q) || !found(o)) return;
      }
    }
  }

  void Members(const Query& q, std::vector<Target>& out, size_t limit) const override {
    Question k(q);
    if (k.f == kNone) return;
    Ctx& c = k.c;
    const Body& b = *c.files[k.f].body;
    const Unit& u = *b.u;
    const string& s = *b.text;
    const uint32_t pos = std::min<uint32_t>(q.pos, (uint32_t)s.size());
    std::unordered_set<string> seen;
    auto put = [&](const string& name, const Ent& e) {
      if (out.size() >= limit || name.empty() || !seen.insert(name).second) return;
      Target t;
      t.ident = name;
      if (e) ToTarget(c, e, t, false);
      if (e.mod || !e) t.kind = DeclKind::Namespace;
      if (e.d && c.IsFn(e.d)) t.label = name + (t.kind == DeclKind::Property ? "" : c.Signature(e.d, false, t.kind == DeclKind::Method && !(t.flags & F_Static && !(t.flags & F_Ref))));
      else t.label = name;
      out.push_back(std::move(t));
    };
    std::vector<std::pair<string, Ent>> all;
    // import a.|   from a.|   from a import |
    uint32_t line = pos;
    while (line && s[line - 1] != '\n') line--;
    std::string_view l = std::string_view(s).substr(line, pos - line);
    while (!l.empty() && isspace((uint8_t)l[0])) l.remove_prefix(1);
    const bool from = l.starts_with("from "), import = l.starts_with("import ");
    if (from || import) {
      l.remove_prefix(from ? 5 : 7);
      while (!l.empty() && l[0] == ' ') l.remove_prefix(1);
      const size_t names = from ? l.find(" import") : l.npos;
      if (names != l.npos) {
        std::string_view m = l.substr(0, names);
        while (!m.empty() && m.back() == ' ') m.remove_suffix(1);
        c.Exports(c.Resolve(k.f, m), all, false, 0, true);
      } else {
        if (import && l.rfind(',') != l.npos) l = l.substr(l.rfind(',') + 1);
        while (!l.empty() && l[0] == ' ') l.remove_prefix(1);
        const size_t dot = l.rfind('.');
        if (dot == l.npos) {
          for (string& n : c.mods_->Top(c.files[k.f].path)) all.push_back({std::move(n), Ent()});
        } else {
          const std::string_view m = l.find_first_not_of('.') == l.npos ? l : l.substr(0, dot);
          const uint32_t mod = c.Resolve(k.f, m);
          if (mod && !c.mods[mod].dir.empty())
            for (string& n : c.mods_->List(c.mods[mod].dir)) all.push_back({std::move(n), Ent()});
        }
      }
      for (auto& [n, e] : all) put(n, e);
      return;
    }
    uint32_t dot = pos;
    while (dot && (isalnum((uint8_t)s[dot - 1]) || s[dot - 1] == '_' || (uint8_t)s[dot - 1] >= 0x80)) dot--;
    if (dot && s[dot - 1] == '.' && dot == pos) {
      ExprId obj = 0;
      for (ExprId e = 1; e < u.exprs.size() && !obj; e++)
        if (u.exprs[e].kind == ExprKind::Member && u.exprs[e].nameSpan.pos == dot && !u.exprs[e].span.empty()) obj = u.exprs[e].a;
      if (!obj) {
        for (TypeId t = 1; t < u.types.size(); t++)
          if (u.types[t].kind == TypeKind::Qualified && u.types[t].nameSpan.pos == dot) {
            std::vector<Ent> e;
            c.TypeEnts({k.f, u.types[t].a | kBody}, e);
            for (const Ent& x : e) {
              std::vector<std::pair<string, Found>> v;
              c.Members(x.mod ? c.New({K::Mod, x.mod}) : c.EntValue(x), v);
              for (auto& [n, m] : v) put(n, m.e);
            }
            return;
          }
        uint32_t end = dot - 1;
        while (end && isspace((uint8_t)s[end - 1])) end--;
        auto it = std::upper_bound(b.byEnd.begin(), b.byEnd.end(), end, [&](uint32_t p, ExprId e) { return p < u.exprs[e].span.end(); });
        // the longest that ends there
        while (it != b.byEnd.begin() && u.exprs[*--it].span.end() == end) {
          const Expr& x = u.exprs[*it];
          if (x.kind != ExprKind::Other && x.kind != ExprKind::NamedArg && x.kind != ExprKind::Assign && x.kind != ExprKind::Binary && x.kind != ExprKind::Unary && x.kind != ExprKind::Cond &&
              x.kind != ExprKind::Lambda && x.kind != ExprKind::Await && x.kind != ExprKind::Attribute && x.kind != ExprKind::Spread && (!obj || x.span.pos < u.exprs[obj].span.pos))
            obj = *it;
        }
      }
      if (!obj) return;
      std::vector<std::pair<string, Found>> v;
      c.Members(c.TypeOfExpr({k.f, obj}), v);
      for (int pass = 0; pass < 3; pass++)  // names with underscores last
        for (auto& [n, m] : v)
          if ((n.starts_with("__") ? 2 : n.starts_with("_") ? 1 : 0) == pass) put(n, m.e);
      if (Cancelled(q)) out.clear();
      return;
    }
    c.Names(k.f, pos, all);
    for (auto& [n, e] : all) put(n, e);
    if (Cancelled(q)) out.clear();
  }

  void Implementations(const Query& q, bool up, std::vector<Target>& out) const override {
    Question k(q);
    if (!k) return;
    Ctx& c = k.c;
    c.maxSteps = kSteps * 4;
    What w;
    Resolve(c, k.f, *k.r, w, false);
    Best(c, w.e);
    std::vector<Ent> v;
    for (const Ent& e : std::vector<Ent>(w.e)) {
      if (!e.d) continue;
      const bool cls = c.D(e.d).kind == DeclKind::Class;
      const DH owner = cls ? e.d : c.OuterClass(e.d);
      if (!owner) continue;
      const string name(c.Name(e.d));
      if (up) {
        if (cls) {
          for (T b : std::vector<T>(c.Class(owner).bases))
            if (c.Y(b).k == K::Inst) Add(v, Ent{c.ClassOf(b)});
        } else {
          const auto mro = c.Class(owner).mro;
          for (size_t i = 1; i < mro.size(); i++) {
            std::vector<Ent> in;
            if (c.Y(mro[i]).k == K::Inst && c.Own(c.ClassOf(mro[i]), name, in, true)) {
              Best(c, in);
              for (const Ent& x : in) Add(v, x);
              break;
            }
          }
        }
        continue;
      }
      // the classes that are made from it: they name it, or one that is made from it
      std::vector<DH> subs{owner};
      std::vector<Ent> same;
      c.Source(Ent{owner}, same);
      for (const Ent& x : same)
        if (x.d && std::find(subs.begin(), subs.end(), x.d) == subs.end()) subs.push_back(x.d);
      const size_t roots = subs.size();
      std::unordered_set<uint32_t> looked;
      std::unordered_set<string> asked;
      for (size_t i = 0; i < subs.size() && subs.size() < 5000 && !c.Stop(); i++) {
        const string n(c.Name(subs[i]));
        if (n.empty() || !asked.insert(n).second) continue;
        std::vector<FileId> files;
        q.ws->FilesMentioning(n, q.ws->FrontendOf(q.file), files);
        files.push_back(c.files[subs[i].f].id);
        for (FileId id : files) {
          if (Cancelled(q)) return;
          const uint32_t f = c.FileOf(id);
          if (f == kNone || !looked.insert(f).second) continue;
          // every class of the file that has a base of the family; those of a name that comes later are found then
          const auto info = c.files[f].stub;
          for (DeclId d = 0; d < info->u->decls.size(); d++) {
            const Decl& x = info->u->decls[d];
            if (x.kind != DeclKind::Class || !x.bases.count) continue;
            const DH h{f, d};
            for (T b : c.Class(h).bases)
              if (c.Y(b).k == K::Inst && std::find(subs.begin(), subs.end(), c.ClassOf(b)) != subs.end() && std::find(subs.begin(), subs.end(), h) == subs.end()) {
                subs.push_back(h);
                if (asked.count(string(c.Name(h)))) asked.erase(string(c.Name(h)));
              }
          }
          looked.erase(f);
        }
      }
      for (size_t i = roots; i < subs.size(); i++) {
        if (cls) {
          Add(v, Ent{subs[i]});
          continue;
        }
        std::vector<Ent> in;
        if (c.Own(subs[i], name, in, true)) {
          Best(c, in);
          for (const Ent& x : in) Add(v, x);
        }
      }
    }
    if (Cancelled(q)) return;
    Put(c, v, out);
  }

  void DropCaches() const override { store::Clear(); }

 private:
  static constexpr T tUnkOf() { return Ctx::tUnk; }
  static bool string_view_ends(std::string_view s, std::string_view w) { return s == w || (s.size() > w.size() && s.ends_with(w) && s[s.size() - w.size() - 1] == '.'); }
};

}  // namespace
}  // namespace lang::py

namespace lang {
const Semantics* PythonSemantics() {
  static const py::Python s;
  return &s;
}
}  // namespace lang
