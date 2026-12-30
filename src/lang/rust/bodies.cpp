// Rust: macros called in functions. A function reads differently with what they give in the place of the calls: names
// that come from there, the type of what a macro makes. So for questions about such a place the function is written out
// once more, as a file of its own like what macros make in modules (macros.cpp), and that one is asked.
//
// It stands where the function stands: its declaration 0 takes the place of the impl or trait around it (OuterOf).
// Macros of the standard library are left as they are, the resolver knows what they give (Check::MacroType).
#pragma optimize("s", on)
#include "check.h"

namespace lang::rust {
using sv = std::string_view;

static bool Usual(sv n) {
  static const std::unordered_set<sv> k{"assert", "assert_eq", "assert_ne", "debug_assert", "debug_assert_eq", "debug_assert_ne", "panic", "unreachable", "todo", "unimplemented", "print", "println",
                                        "eprint", "eprintln", "format", "format_args", "write", "writeln", "vec", "matches", "concat", "stringify", "line", "column", "file", "module_path", "env",
                                        "option_env", "cfg", "include_str", "include_bytes", "dbg", "compile_error", "addr_of", "addr_of_mut", "ready", "pin"};
  return k.count(n) != 0;
}

Item Check::WritesOut(ExprId call) {
  const auto [it, fresh] = writesOut_.try_emplace(call);
  if (!fresh) return it->second;
  const Unit& u = *b_->u;
  const Expr& name = u.exprs[u.exprs[call].a];
  return writesOut_[call] = [&]() -> Item {
    if (name.kind != ExprKind::Name && name.kind != ExprKind::Member) return {};
    const string& n = b_->S(name.name);
    const bool usual = name.kind == ExprKind::Name && Usual(n);
    if (usual)
      if (auto k = usual_.find(n); k != usual_.end() && k->second) return {};
    const uint32_t pos = name.span.pos;
    Item m;
    if (name.kind == ExprKind::Name) {
      m = FindMacro(n, ScopeItem(pos), pos);
    } else {
      Found f;
      if (Resolve(PathOfExpr(u, u.exprs[call].a), ScopeItem(pos), N_Macro, pos, f) && !f.items.empty()) m = f.items[0];
    }
    const bool ok = Is(m, DeclKind::Macro) && !(D(m).flags & F_ByPath) && !IsMade(m.f) && [&] {
      const Crate* c = CrateBy(CrateOf(m.f));
      return c && !c->std;
    }();
    if (usual) usual_[n] = !ok;
    return ok ? m : Item();
  }();
}

void Check::BodyCallsOf(const MacroDef& macro, const std::vector<string>& names, size_t limit, std::vector<Call>& out) {
  if (IsMade(body_)) return;
  const Unit& u = *b_->u;
  for (ExprId e : b_->bodyCalls) {
    if (out.size() >= limit || Stop()) return;
    if (std::find(names.begin(), names.end(), Plain(u.Str(u.exprs[u.exprs[e].a].name))) == names.end()) continue;
    const Item m = WritesOut(e);
    if (!m) continue;
    const Reach& r = ReachOf(m);
    Call k;
    if (std::none_of(r.defs.begin(), r.defs.end(), [&](auto& d) { return d->src.base == macro.src.base && IEq(d->src.path, macro.src.path); }) || !WrittenOf(HolderAt(u.exprs[e].span.pos), k)) continue;
    if (std::none_of(out.begin(), out.end(), [&](auto& o) { return o.f == k.f && o.at == k.at && o.len == k.len; })) out.push_back(k);
  }
}

DeclId Check::HolderAt(uint32_t pos) {
  const auto& ds = b_->u->decls;
  DeclId d = ScopeAt(*b_, pos);
  if (d == kNone) return d;
  auto outer = [&](const Decl& x) { return IsMod(x) || IsImpl(x) || x.kind == DeclKind::Interface; };
  if (outer(ds[d])) return kNone;
  while (ds[d].parent != kNone && !outer(ds[ds[d].parent])) d = ds[d].parent;
  return IsFn(ds[d].kind) || ds[d].kind == DeclKind::Variable ? d : kNone;
}

bool Check::WrittenOf(DeclId holder, Call& out) {
  if (holder == kNone || IsMade(body_)) return false;
  const Unit& u = *b_->u;
  const Span s = u.decls[holder].span;
  if (std::none_of(b_->bodyCalls.begin(), b_->bodyCalls.end(), [&](ExprId e) { return u.exprs[e].span.pos >= s.pos && u.exprs[e].span.end() <= s.end() && WritesOut(e); })) return false;
  const uint32_t from = (uint32_t)SkipAttributes(*b_->text, s.pos, s.end());
  out = {body_, from, s.end() - std::min(from, s.end())};
  return out.len != 0;
}

const std::vector<Span>& Check::LocalMacros() {
  if (!localsRead_) {
    localsRead_ = true;
    for (auto& x : b_->u->decls)
      if (x.kind == DeclKind::Macro && x.flags & F_Local && x.body.len) localMacros_.push_back(x.body);
  }
  return localMacros_;
}

bool Check::Given(uint32_t pos) {
  if (IsMade(body_) || b_->bodyCalls.empty()) return false;
  if (HolderAt(pos) == kNone) return false;  // (what a call in a module or impl is given is Made's)
  const Unit& u = *b_->u;
  return std::any_of(b_->bodyCalls.begin(), b_->bodyCalls.end(), [&](ExprId e) { return u.exprs[e].span.has(pos) && pos > u.exprs[u.exprs[e].a].span.end() && WritesOut(e); }) ||
         std::any_of(LocalMacros().begin(), LocalMacros().end(), [&](const Span& x) { return x.has(pos); });  // (or in one of the function)
}

static bool WordIn(sv s, sv name) {
  auto word = [](char c) { return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; };
  for (size_t p = 0; (p = s.find(name, p)) != sv::npos; p++)
    if ((!p || !word(s[p - 1])) && (p + name.size() >= s.size() || !word(s[p + name.size()]))) return true;
  return false;
}

bool Check::GivenAbove(DeclId holder, uint32_t pos, sv name) {
  if (holder == kNone || IsMade(body_)) return false;
  const Unit& u = *b_->u;
  const Span s = u.decls[holder].span;
  return std::any_of(b_->bodyCalls.begin(), b_->bodyCalls.end(), [&](ExprId e) {
    const Span at = u.exprs[e].span;
    return at.pos >= s.pos && at.end() <= pos && WordIn(Cut(*b_->text, at.pos, at.len), name) && WritesOut(e);
  });
}

void Check::ImagesOf(const wstring& path, uint32_t pos, std::vector<uint32_t>& ats) {
  if (!IsMade(body_)) return;
  const Expansion& x = *MadeBy(body_).x;
  for (size_t k = 0; k < x.runs.size(); k++) {
    const auto& r = x.runs[k];
    if (r.pos > pos || !r.src || r.src >= x.srcs.size()) continue;
    const uint32_t end = k + 1 < x.runs.size() ? x.runs[k + 1].at : (uint32_t)x.text->size();
    if (pos - r.pos < end - r.at && IEq(x.srcs[r.src], path)) ats.push_back(r.at + (pos - r.pos));
  }
}

uint32_t Check::ImageAt(uint32_t pos) {
  const Virtual& v = MadeBy(body_);
  auto text = TextOf(v.f);
  if (!text) return kNone;
  uint32_t b = std::min<uint32_t>(pos, (uint32_t)text->size());
  while (b && (isalnum((unsigned char)(*text)[b - 1]) || (*text)[b - 1] == '_' || (unsigned char)(*text)[b - 1] >= 0x80)) b--;
  const bool dot = b == pos && b && ((*text)[b - 1] == '.' || (*text)[b - 1] == ':');
  if (dot) b--;
  const Expansion::Run* best = nullptr;  // what follows, when it is on nothing
  for (auto& r : v.x->runs) {
    if (r.src != 1 || r.ctx) continue;
    if (r.pos <= b && b - r.pos < 2 && (r.pos == b || dot) && (b < pos || dot)) return r.at + (pos - r.pos);
    if (r.pos >= pos && (!best || r.pos < best->pos)) best = &r;
  }
  return best && !dot && b == pos ? best->at : kNone;
}

void Check::Body(const Call& fn) {
  const std::atomic<bool>* cancel = cancel_;
  const Info* in = File(fn.f);
  auto text = in ? TextOf(fn.f) : nullptr;
  if (!text || fn.at + fn.len > text->size()) return;
  const DeclId d = ScopeAt(*in, fn.at);
  if (d == kNone) return;
  const DeclId around = in->u->decls[d].parent;
  const DeclId outer = around != kNone && !IsMod(in->u->decls[around]) ? around : kNone;
  const Item scope{Item::Decl, fn.f, around};
  const wstring path = PathOf(fn.f), key = path + L"#b" + std::to_wstring(fn.at);
  const bool own = PathUnder(path, ws.Root());
  const auto unit = own ? in->u : nullptr;
  auto now = [&](const wstring& p) -> const Unit* {
    const FileId g = ws.FileAt(p);
    const Info* i = g == kNone ? nullptr : File(g);
    return i ? i->u.get() : nullptr;
  };
  MadeFile made;
  if (!store->FindMade(key, unit, now, made)) {
    std::unordered_map<const MacroDef*, bool> std;
    std::vector<std::shared_ptr<const MacroDef>> asked;  // also those that did not fit: once they do, this is to be done again
    const FindCallFn find = [&](const std::vector<string>& p, const wstring* crateOf, const MacroDef* from, uint32_t pos) -> std::shared_ptr<const MacroDef> {
      std::shared_ptr<const MacroDef> def;
      if (from || crateOf) {
        static const MacroDef none;
        def = CalledIn(p, crateOf, from ? *from : none, scope, fn.at);
      } else if (p.size() == 1) {
        def = DefOf(FindMacro(p[0], scope, pos));
      } else {
        ::lang::rust::Path q;
        for (auto& s : p) q.segs.push_back({s, {}});
        if (Found v; Resolve(q, scope, N_Macro, pos, v) && !v.items.empty()) def = DefOf(v.items[0]);
      }
      if (!def || def->src.path.empty()) return def;
      auto [it, fresh] = std.try_emplace(def.get(), true);
      if (fresh)
        if (const FileId g = ws.FileAt(def->src.path); g != kNone)
          if (const Crate* c = CrateBy(CrateOf(g))) it->second = c->std;
      if (fresh && !it->second) asked.push_back(def);
      return it->second ? nullptr : def;
    };
    MacroSrc src;
    src.base = fn.at, src.path = path, src.text = std::make_shared<const string>(Cut(*text, fn.at, fn.len));
    auto x = src.text->size() > (1u << 20) ? nullptr : ExpandBody(src, outer == kNone ? string() : "impl __outer", find, cancel);
    if (Stop()) return;
    Store::Units more;
    if (own)
      for (auto& m : asked)
        if (PathUnder(m->src.path, ws.Root()) && std::none_of(more.begin(), more.end(), [&](auto& o) { return o.first == m->src.path; }))
          if (now(m->src.path)) more.emplace_back(m->src.path, File(ws.FileAt(m->src.path))->u);
    if (x) {
      x->defs.clear(), x->defs.shrink_to_fit(), x->runs.shrink_to_fit(), x->vias.shrink_to_fit();
      Unit u;
      ParseOptions o;
      o.path = path, o.bodies = true, o.cancel = cancel;
      if (RustFrontend()->Parse(*x->text, o, u)) made.in = std::make_shared<const Info>(std::make_shared<const Unit>(std::move(u)), x->text), made.x = std::move(x);
    }
    if (cancel && *cancel) return;
    store->KeepMade(key, unit, more, made);
  }
  if (!made.x || made.in->u->decls.empty()) return;
  const FileId id = kMadeFiles + (FileId)made_.size();
  made_.push_back({fn.f, kNone, made.x, false, fn.at, outer});
  files_[id] = made.in, texts_[id] = made.x->text;
  const Home h = HomeOf(fn.f);
  homes_[id] = {h.crate, ModuleOf(fn.f, around), kNone, h.dirMod, true, true};
  body_ = id, b_ = made.in.get();
}

}  // namespace lang::rust
