// See classify.h.
#include "classify.h"

namespace lang::classify {
namespace {

bool IsTypeKind(DeclKind k) {
  switch (k) {
    case DeclKind::Class: case DeclKind::Struct: case DeclKind::Interface: case DeclKind::Enum: case DeclKind::TypeAlias:
    case DeclKind::Delegate: case DeclKind::TypeParam: return true;
    default: return false;
  }
}

bool AllCaps(std::string_view w) {
  bool letter = false;
  for (char c : w) {
    if (c >= 'a' && c <= 'z') return false;
    if ((unsigned char)c >= 0x80) return false;
    letter |= c >= 'A' && c <= 'Z';
  }
  return letter && w.size() > 1;
}

// What a declaration of this kind is. `called`: at a place that calls it.
Tone ToneOf(DeclKind k, uint32_t flags, std::string_view name, bool called) {
  switch (k) {
    case DeclKind::Namespace:  // (as the name-based colours have it)
    case DeclKind::Class: case DeclKind::Struct: case DeclKind::Interface: case DeclKind::Enum: case DeclKind::TypeAlias:
    case DeclKind::Delegate: case DeclKind::TypeParam: return Tone::Type;
    case DeclKind::Function: case DeclKind::Method: case DeclKind::Constructor: case DeclKind::Destructor:
    case DeclKind::Operator: return Tone::Function;
    case DeclKind::EnumMember: return Tone::Constant;
    case DeclKind::Macro: return called ? Tone::Function : Tone::Constant;
    case DeclKind::Property: case DeclKind::Indexer: case DeclKind::Event: case DeclKind::Field:
      if (called) return Tone::Function;
      return flags & F_Const || (flags & F_Static && flags & F_Readonly) || AllCaps(name) ? Tone::Constant : Tone::Property;
    case DeclKind::Variable: case DeclKind::Local:
      if (called) return Tone::Function;
      return flags & F_Const || AllCaps(name) ? Tone::Constant : Tone::Variable;
    case DeclKind::Param: return called ? Tone::Function : Tone::Variable;
    case DeclKind::Object: case DeclKind::Label: return Tone::None;
  }
  return Tone::None;
}

}  // namespace

View::View(Parsed p, const Frontend* fe) : p_(std::move(p)), fe_(fe) {
  const Unit& u = *p_.unit;
  use_.assign(u.exprs.size(), 0);
  for (const Expr& e : u.exprs) {
    if (!e.a) continue;
    if (e.kind == ExprKind::Call) use_[e.a] |= kCalled;
    else if (e.kind == ExprKind::New) use_[e.a] |= kMade;
    else if (e.kind == ExprKind::Tag) use_[e.a] |= kTag;
  }
  value_.assign(u.types.size(), 0);
  for (const Type& t : u.types)
    if (t.kind == TypeKind::TypeOf)
      for (TypeId a = t.a; a && !value_[a]; a = u.types[a].a) value_[a] = 1;
  for (DeclId d = 0; d < u.decls.size(); d++) {
    const Decl& x = u.decls[d];
    if (IsTypeKind(x.kind) || x.kind == DeclKind::Namespace || x.kind == DeclKind::Function || x.kind == DeclKind::Method ||
        x.kind == DeclKind::Constructor)
      if (x.kind != DeclKind::TypeParam) scopes_.push_back(d);
    if (!x.name || x.kind == DeclKind::Label || x.kind == DeclKind::Object) continue;
    (!x.visible.empty() ? locals_ : others_).push_back({x.name, d});
  }
  std::sort(locals_.begin(), locals_.end());
  std::sort(others_.begin(), others_.end());
  std::stable_sort(scopes_.begin(), scopes_.end(), [&](DeclId a, DeclId b) { return u.decls[a].span.pos < u.decls[b].span.pos; });
}

bool View::Closures() const { return fe_ == TypeScriptFrontend() || fe_ == PythonFrontend(); }

const Ref* View::RefAt(uint32_t pos) const {
  const auto& refs = p_.unit->refs;
  auto it = std::upper_bound(refs.begin(), refs.end(), pos, [](uint32_t p, const Ref& r) { return p < r.span.pos; });
  if (it == refs.begin()) return nullptr;
  --it;
  return it->span.has(pos) ? &*it : nullptr;
}

Tone View::OfDecl(DeclId d, bool called) const {
  const Unit& u = *p_.unit;
  const Decl& x = u.decls[d];
  if (x.kind == DeclKind::Macro && !called)  // a macro with parameters
    called = d + 1 < u.decls.size() && u.decls[d + 1].parent == d && u.decls[d + 1].kind == DeclKind::Param;
  if (x.init && u.exprs[x.init].kind == ExprKind::Lambda && x.kind != DeclKind::Param && Closures()) return Tone::Function;
  return ToneOf(x.kind, x.flags, u.Str(x.name), called);
}

// The innermost of the names a function gives, or its parameters, that is in sight at `pos`.
bool View::Local(Atom name, uint32_t pos, bool called, Tone& t) const {
  const Unit& u = *p_.unit;
  auto it = std::lower_bound(locals_.begin(), locals_.end(), std::pair<Atom, DeclId>{name, 0});
  DeclId best = kNone;
  size_t n = 0;
  for (; it != locals_.end() && it->first == name && n < 4000; ++it, ++n) {
    const Decl& x = u.decls[it->second];
    if (!x.visible.has(pos)) continue;
    if (best == kNone || x.visible.len <= u.decls[best].visible.len) best = it->second;
  }
  if (best == kNone) return false;
  t = OfDecl(best, called);
  return true;
}

// The innermost type, or type, namespace or function, around `pos`.
DeclId View::ScopeAt(uint32_t pos, bool typesOnly) const {
  const Unit& u = *p_.unit;
  auto it = std::upper_bound(scopes_.begin(), scopes_.end(), pos, [&](uint32_t p, DeclId d) { return p < u.decls[d].span.pos; });
  DeclId d = it == scopes_.begin() ? kNone : *--it;
  while (d != kNone && (!u.decls[d].span.has(pos) || (typesOnly && (!IsTypeKind(u.decls[d].kind) || u.decls[d].kind == DeclKind::TypeParam))))
    d = u.decls[d].parent;
  return d;
}

// A name written alone that this file declares at file level, or in a type or namespace around the place.
bool View::Here(Atom name, uint32_t pos, bool called, Tone& t) const {
  const Unit& u = *p_.unit;
  const bool members = fe_ == CSharpFrontend() || fe_ == JavaFrontend() || fe_ == CppFrontend();  // seen without this.
  auto it = std::lower_bound(others_.begin(), others_.end(), std::pair<Atom, DeclId>{name, 0});
  uint32_t inner = 0;
  bool any = false, agree = true;
  size_t n = 0;
  for (; it != others_.end() && it->first == name && n < 2000; ++it, ++n) {
    const Decl& x = u.decls[it->second];
    uint32_t from = 0;
    if (x.kind == DeclKind::TypeParam) continue;
    if (x.parent != kNone) {
      const Decl& p = u.decls[x.parent];
      const bool space = p.kind == DeclKind::Namespace && !(p.flags & F_Implicit);
      const bool root = space && p.parent == kNone && p.span.end() + 64 >= p_.text->size();  // (package x; module)
      if (!p.span.has(pos) && !root) continue;
      if (!space && !(members && (IsTypeKind(p.kind) || p.kind == DeclKind::Namespace))) continue;
      from = p.span.pos + 1;
    }
    const Tone o = OfDecl(it->second, called);
    if (!any || from > inner) t = o, inner = from, any = agree = true;
    else if (from == inner && o != t) agree = false;
  }
  return any && agree && t != Tone::None;
}

// this.name, self.name: a member the class around the place declares itself.
bool View::OwnMember(Atom name, uint32_t pos, bool called, Tone& t) const {
  const Unit& u = *p_.unit;
  const DeclId cls = ScopeAt(pos, true);
  if (cls == kNone) return false;
  bool any = false;
  auto it = std::lower_bound(others_.begin(), others_.end(), std::pair<Atom, DeclId>{name, 0});
  size_t n = 0;
  for (; it != others_.end() && it->first == name && n < 2000; ++it, ++n) {
    if (u.decls[it->second].parent != cls) continue;
    const Tone o = OfDecl(it->second, called);
    if (any && o != t) return false;
    t = o, any = true;
  }
  return any && t != Tone::None;
}

void View::Words(uint32_t from, uint32_t to, std::vector<Word>& out) const {
  const Unit& u = *p_.unit;
  const std::string_view text = *p_.text;
  auto it = std::lower_bound(u.refs.begin(), u.refs.end(), from, [](const Ref& r, uint32_t p) { return r.span.end() <= p; });
  for (; it != u.refs.end() && it->span.pos < to; ++it) {
    const Ref& r = *it;
    if (!r.span.len || r.span.len > 250 || r.span.end() > text.size()) continue;
    const std::string_view word = text.substr(r.span.pos, r.span.len);
    if (word[0] == '"' || word[0] == '\'' || word[0] == '`' || word[0] == '<' || word.find_first_of(". \t\n:/") != word.npos) continue;
    Word w{r.span.pos, (uint16_t)r.span.len, Tone::None, false};
    switch (r.kind) {
      case RefKind::Decl: w.tone = OfDecl(r.id, false); break;
      case RefKind::Type: {
        const Type& t = u.types[r.id];
        if (value_[r.id]) w.open = !Local(t.name, r.span.pos, false, w.tone) && !Here(t.name, r.span.pos, false, w.tone);
        else if (t.kind == TypeKind::Name || t.kind == TypeKind::Qualified) w.tone = Tone::Type;
        else if (t.kind == TypeKind::Named) w.tone = Tone::Property;
        else if (t.kind == TypeKind::Predicate) w.tone = Tone::Variable;
        break;
      }
      case RefKind::Import: {
        const Import& m = u.imports[r.id];
        const bool alias = r.span.pos == m.aliasSpan.pos && m.alias;
        if (r.span.pos == m.moduleSpan.pos && !alias) break;  // (a module's name)
        if (m.kind == ImportKind::Alias && fe_ == CSharpFrontend()) w.tone = Tone::Type;
        else if (m.kind == ImportKind::All && alias) w.tone = Tone::Type;  // a module, as a namespace
        else w.open = true;
        break;
      }
      case RefKind::Expr: {
        const Expr& e = u.exprs[r.id];
        const uint8_t use = use_[r.id];
        const bool called = use & kCalled;
        if (e.kind == ExprKind::NamedArg) {  // f(name: 1); Circle{R: 2}
          w.tone = fe_ == CSharpFrontend() || fe_ == PythonFrontend() ? Tone::Variable : Tone::Property;
        } else if (e.kind == ExprKind::Name) {
          if (use & kTag && word[0] >= 'a' && word[0] <= 'z') break;  // <div>
          if (use & kMade) w.tone = Tone::Type;
          else w.open = !Local(e.name, r.span.pos, called, w.tone) && !Here(e.name, r.span.pos, called, w.tone);
        } else if (e.kind == ExprKind::Member) {
          const Expr& left = u.exprs[e.a];
          const bool self = left.kind == ExprKind::This || (left.kind == ExprKind::Name && fe_ == PythonFrontend() && u.Str(left.name) == "self") ||
                            (left.kind == ExprKind::Name && fe_ == RustFrontend() && u.Str(left.name) == "self");
          const bool dot = r.span.pos && text[r.span.pos - 1] != ':';
          const bool upper = word[0] >= 'A' && word[0] <= 'Z';
          if (use & kMade) w.tone = Tone::Type;
          else if (self && OwnMember(e.name, r.span.pos, called, w.tone)) break;
          // what is called behind a dot is a function, but for the languages where that also makes a value of a type
          else if (called && dot && !(upper && (fe_ == PythonFrontend() || fe_ == GoFrontend()))) w.tone = Tone::Function;
          else w.open = true;
        }
        break;
      }
    }
    if (w.tone != Tone::None || w.open) {
      if (w.open) w.tone = Tone::None;
      out.push_back(w);
    }
  }
}

Tone View::Of(uint32_t pos, const std::vector<Target>& targets, FileId home) const {
  const Unit& u = *p_.unit;
  const Ref* r = RefAt(pos);
  if (!r || targets.empty()) return Tone::None;
  const bool called = r->kind == RefKind::Expr && use_[r->id] & kCalled;
  const std::string_view word = std::string_view(*p_.text).substr(r->span.pos, r->span.len);
  Tone all = Tone::None;
  bool agree = true, type = false, function = false;
  for (const Target& t : targets) {
    Tone o = Tone::None;
    if (t.kind == DeclKind::Constructor) {
      o = Tone::Type;  // a class that is called: the name is that of the type
    } else if (t.file == home && t.name.len) {
      const Ref* d = RefAt(t.name.pos);
      o = d && d->kind == RefKind::Decl ? OfDecl(d->id, called) : ToneOf(t.kind, t.flags, word, called);
    } else if (t.file != kNone && t.name.empty() && t.kind == DeclKind::Variable) {
      o = Tone::Type;  // a file as a whole: a module
    } else {
      o = ToneOf(t.kind, t.flags, word, called);
    }
    if (o == Tone::None) return o;
    type |= o == Tone::Type, function |= o == Tone::Function;
    if (all == Tone::None) all = o;
    agree &= o == all;
  }
  if (agree) return all;
  if (type && word[0] >= 'A' && word[0] <= 'Z') return Tone::Type;  // (an interface and the variable with its name)
  return function ? Tone::Function : Tone::None;
}

string View::KeyOf(uint32_t pos) const {
  const Unit& u = *p_.unit;
  const Ref* r = RefAt(pos);
  if (!r) return {};
  const std::string_view text = *p_.text;
  string key(text.substr(r->span.pos, r->span.len));
  key += (char)('0' + (int)r->kind);
  if (r->kind != RefKind::Expr) return key;
  const Expr& e = u.exprs[r->id];
  key += (char)('0' + (use_[r->id] & 7));
  if (e.kind == ExprKind::Member && e.a) {
    const Span left = u.exprs[e.a].span;
    if (left.len > 120 || left.end() > text.size()) return key + "@" + std::to_string(pos);
    key += "|" + string(text.substr(left.pos, left.len)) + "|" + std::to_string(ScopeAt(pos, false));
  } else {
    key += "|" + std::to_string(ScopeAt(pos, true));
  }
  return key;
}

}  // namespace lang::classify
