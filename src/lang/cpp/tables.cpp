// See tables.h.
#include "tables.h"

#include "../../textio.h"
#include "../core/workspace.h"

#include <condition_variable>
#include <thread>

namespace lang::cpp {

bool IsClassKind(DeclKind k) { return k == DeclKind::Class || k == DeclKind::Struct || k == DeclKind::Interface || k == DeclKind::Object; }

// Of an inline or unnamed namespace, whose names are those of the one around it.
static bool Clear(const Decl& d) { return !d.name || (d.flags & F_Partial); }
// Written as such, or by a macro like _STD_BEGIN; not the A of "void A::f()".
static bool IsSpace(const Decl& d) { return d.kind == DeclKind::Namespace && (d.flags & (F_Implicit | F_Exported)) != F_Implicit; }

uint32_t ScopeOf(const Unit& u, DeclId d) {
  const Decl& x = u.decls[d];
  DeclId p = x.parent;
  if (x.kind == DeclKind::Function)  // a friend, defined or declared in a class
    while (p != kNone && IsClassKind(u.decls[p].kind)) p = u.decls[p].parent;
  while (p != kNone) {
    const Decl& e = u.decls[p];
    const bool through = (e.kind == DeclKind::Struct && !e.name) || (e.kind == DeclKind::Enum && !(e.flags & F_Sealed) && x.kind == DeclKind::EnumMember);
    if (!through) break;
    p = e.parent;
  }
  return p == kNone ? Info::kFile : p;
}

// ---------------------------------------------------------------- Info
Info::Info(std::shared_ptr<const Unit> unit, std::shared_ptr<const string> t) : u(std::move(unit)), text(std::move(t)) {
  const Unit& x = *u;
  const size_t n = x.decls.size();
  size_t size = 16;
  while (size < x.atoms.size() * 3 / 2) size *= 2;
  slots.assign(size, 0);
  for (Atom a = 1; a < x.atoms.size(); a++) {
    size_t i = HashOn(kGlobal, x.atoms[a]) & (size - 1);
    while (slots[i]) i = (i + 1) & (size - 1);
    slots[i] = a;
  }
  kidAt.assign(n + 2, 0);
  auto up = [&](DeclId p) { return p == kNone ? n : p; };
  for (auto& d : x.decls) kidAt[up(d.parent) + 1]++;
  for (size_t i = 1; i < kidAt.size(); i++) kidAt[i] += kidAt[i - 1];
  kids.resize(n);
  std::vector<uint32_t> at(kidAt.begin(), kidAt.end() - 1);
  std::vector<uint32_t> path(n, 0);
  named.reserve(n);
  spaces.push_back({kGlobal, kFile});
  byPos.resize(n);
  bool sorted = true;
  for (DeclId d = 0; d < n; d++) {
    const Decl& e = x.decls[d];
    kids[at[up(e.parent)]++] = d;
    byPos[d] = d;
    sorted = sorted && (!d || x.decls[d - 1].span.pos <= e.span.pos);
    if (e.kind == DeclKind::Namespace) {
      const uint32_t outer = e.parent == kNone ? kGlobal : path[e.parent];
      path[d] = Clear(e) && IsSpace(e) ? outer : Inside(outer, x.atoms[e.name]);
      (IsSpace(e) ? spaces : implied).push_back({path[d], d});
    }
    if (!e.name || e.kind == DeclKind::Label) continue;
    if (e.flags & F_Local || e.kind == DeclKind::TypeParam || e.kind == DeclKind::Param || e.kind == DeclKind::Local) locals.push_back(d);
    if (e.kind == DeclKind::Local || e.kind == DeclKind::Param) continue;
    const uint32_t s = ScopeOf(x, d), p = e.parent == kNone ? kFile : e.parent;
    named.push_back({s, e.name, d});
    if (s != p && x.decls[p].kind == DeclKind::Enum) named.push_back({p, e.name, d});
  }
  std::sort(named.begin(), named.end(), [](const Entry& a, const Entry& b) {
    return a.scope != b.scope ? a.scope < b.scope : a.name != b.name ? a.name < b.name : a.d < b.d;
  });
  std::sort(locals.begin(), locals.end(), [&](DeclId a, DeclId b) {
    const Atom p = x.decls[a].name, q = x.decls[b].name;
    return p != q ? p < q : a < b;
  });
  std::sort(spaces.begin(), spaces.end());
  std::sort(implied.begin(), implied.end());
  if (!sorted) std::stable_sort(byPos.begin(), byPos.end(), [&](DeclId a, DeclId b) { return x.decls[a].span.pos < x.decls[b].span.pos; });
  if (!x.bodies) return;
  owner.assign(x.exprs.size(), 0);
  typeOwner.assign(x.types.size(), 0);
  auto own = [&](ExprId e, uint32_t v) {
    if (e && e < owner.size() && !owner[e]) owner[e] = v;
  };
  for (ExprId e = 1; e < x.exprs.size(); e++) {
    const Expr& y = x.exprs[e];
    // (the parts of an expression are made before it; a structured binding names the same value many times)
    if (!(y.kind == ExprKind::Member && y.nameSpan.empty())) own(y.a, Child | e);
    own(y.b, Child | e), own(y.c, Child | e);
    for (uint32_t i = 0; i < y.args.count; i++) own(x.lists[y.args.first + i], Child | e);
    if (y.type) typeOwner[y.type] = e;
  }
  for (DeclId d = 0; d < n; d++) {
    own(x.decls[d].init, Init | d);
    for (uint32_t i = 0; i < x.decls[d].returns.count; i++) own(x.lists[x.decls[d].returns.first + i], Return | d);
  }
}

Atom Info::Find(std::string_view name) const {
  if (name.empty()) return 0;
  for (size_t i = HashOn(kGlobal, name) & (slots.size() - 1); slots[i]; i = (i + 1) & (slots.size() - 1))
    if (u->atoms[slots[i]] == name) return slots[i];
  return 0;
}

std::pair<const Info::Entry*, const Info::Entry*> Info::Named(uint32_t scope, Atom name) const {
  if (!name) return {nullptr, nullptr};
  auto r = std::equal_range(named.begin(), named.end(), Entry{scope, name, 0}, [](const Entry& a, const Entry& b) {
    return a.scope != b.scope ? a.scope < b.scope : a.name < b.name;
  });
  return {named.data() + (r.first - named.begin()), named.data() + (r.second - named.begin())};
}

std::pair<const DeclId*, const DeclId*> Info::Locals(Atom name) const {
  if (!name) return {nullptr, nullptr};
  auto a = std::lower_bound(locals.begin(), locals.end(), name, [&](DeclId d, Atom n) { return u->decls[d].name < n; });
  auto b = std::upper_bound(a, locals.end(), name, [&](Atom n, DeclId d) { return n < u->decls[d].name; });
  return {locals.data() + (a - locals.begin()), locals.data() + (b - locals.begin())};
}

uint32_t Info::PathOf(DeclId scope) const {
  DeclId chain[64];
  int n = 0;
  for (DeclId d = scope; d < u->decls.size() && n < 64; d = u->decls[d].parent) chain[n++] = d;
  uint32_t h = kGlobal;
  while (n--) {
    const Decl& d = u->decls[chain[n]];
    if (!(d.kind == DeclKind::Namespace && IsSpace(d) && Clear(d)) && d.name) h = Inside(h, u->atoms[d.name]);
  }
  return h;
}

string PathTextOf(const Unit& u, DeclId scope) {
  string s;
  int n = 0;
  for (DeclId d = scope; d < u.decls.size() && n < 64; d = u.decls[d].parent, n++) {
    const Decl& x = u.decls[d];
    if (!(x.kind == DeclKind::Namespace && IsSpace(x) && Clear(x)) && x.name) s = s.empty() ? string(u.atoms[x.name]) : string(u.atoms[x.name]) + "::" + s;
  }
  return s;
}
string Info::PathText(DeclId scope) const { return PathTextOf(*u, scope); }

DeclId Info::ScopeAt(uint32_t pos) const {
  const auto& ds = u->decls;
  auto it = std::upper_bound(byPos.begin(), byPos.end(), pos, [&](uint32_t p, DeclId d) { return p < ds[d].span.pos; });
  DeclId best = kNone;
  auto scope = [&](const Decl& d) {
    switch (d.kind) {
      case DeclKind::Local: case DeclKind::Label: case DeclKind::EnumMember: return false;
      case DeclKind::Namespace: return IsSpace(d);
      default: return true;
    }
  };
  for (int back = 0; it != byPos.begin() && back < 8; back++) {
    DeclId c = *--it;
    while (c != kNone && !(ds[c].span.has(pos) && scope(ds[c]))) c = ds[c].parent;
    if (c != kNone && (best == kNone || ds[c].span.len < ds[best].span.len)) best = c;
  }
  return best;
}

static size_t UnitSize(const Unit& u) {
  size_t n = sizeof(Unit) + u.decls.capacity() * sizeof(Decl) + u.types.capacity() * sizeof(Type) + u.imports.capacity() * sizeof(Import) +
             (u.lists.capacity() + u.idents.capacity()) * 4 + u.exprs.capacity() * sizeof(Expr) + u.refs.capacity() * sizeof(Ref) +
             u.atoms.capacity() * sizeof(string);
  for (auto& a : u.atoms)
    if (a.capacity() > 15) n += a.capacity() + 17;
  return n;
}

size_t Info::Bytes() const {
  return sizeof(Info) + UnitSize(*u) + (text ? text->capacity() : 0) + named.capacity() * sizeof(Entry) +
         (kidAt.capacity() + kids.capacity() + locals.capacity() + slots.capacity() + byPos.capacity() + owner.capacity() + typeOwner.capacity()) * 4 +
         (spaces.capacity() + implied.capacity()) * 8;
}

// ---------------------------------------------------------------- #if
Defs::Defs(const Config& cfg) {
  const int std = cfg.standard ? cfg.standard : cfg.c ? 17 : 20;
  auto num = [&](const char* n, long long v) { known[n] = std::to_string(v); };
  int msc = 1944;  // ...\VC\Tools\MSVC\14.44.35207\include
  for (auto& d : cfg.systemDirs)
    if (const size_t i = d.find(L"\\MSVC\\14."); i != d.npos && i + 11 < d.size() && iswdigit(d[i + 9]) && iswdigit(d[i + 10])) {
      msc = 1900 + _wtoi(d.substr(i + 9, 2).c_str());
      break;
    }
  num("_WIN32", 1), num("_WIN64", 1), num("_MSC_VER", msc), num("_MSC_FULL_VER", msc * 100000ll + 30000), num("_M_X64", 100), num("_M_AMD64", 100);
  num("_MSC_EXTENSIONS", 1), num("_INTEGRAL_MAX_BITS", 64), num("_MT", 1), num("_STDCALL_SUPPORTED", 1), num("WIN32", 1);
  if (!cfg.c) {
    const long long v = std >= 23 ? 202302 : std >= 20 ? 202002 : std >= 17 ? 201703 : std >= 14 ? 201402 : 199711;
    num("__cplusplus", v), num("_MSVC_LANG", v), num("_CPPUNWIND", 1), num("_CPPRTTI", 1), num("_NATIVE_WCHAR_T_DEFINED", 1), num("_WCHAR_T_DEFINED", 1);
    num("_HAS_CXX17", std >= 17), num("_HAS_CXX20", std >= 20), num("_HAS_CXX23", std >= 23), num("_HAS_CXX26", std >= 26);
    num("_HAS_EXCEPTIONS", 1), num("_HAS_STATIC_RTTI", 1), num("_HAS_NODISCARD", 1), num("_ITERATOR_DEBUG_LEVEL", 0), num("_HAS_STD_BYTE", 1);
    num("_USE_STD_VECTOR_ALGORITHMS", 1);
  } else {
    num("__STDC_VERSION__", std >= 23 ? 202311 : std >= 17 ? 201710 : std >= 11 ? 201112 : std == 9 ? 199901 : 199409);
    never.insert("__cplusplus");
  }
  for (const char* n : {"__GNUC__", "__GNUG__", "__clang__", "__MINGW32__", "__MINGW64__", "__CYGWIN__", "__linux__", "__linux", "linux", "__unix__", "__unix",
                        "unix", "__APPLE__", "__MACH__", "__ANDROID__", "__FreeBSD__", "__OpenBSD__", "__NetBSD__", "__sun", "__EMSCRIPTEN__", "__wasm__", "_M_IX86",
                        "_M_ARM", "_M_ARM64", "_M_ARM64EC", "_M_ARMT", "_M_IA64", "_M_PPC", "_M_CEE", "_M_CEE_PURE", "_M_CEE_SAFE", "_M_HYBRID", "_M_HYBRID_X86_ARM64",
                        "_M_CORECLR", "__i386__", "__x86_64__", "__arm__", "__aarch64__", "_X86_", "_ARM_", "_ARM64_", "_IA64_", "_MANAGED", "__INTEL_COMPILER",
                        "__CUDACC__", "__EDG__", "__BORLANDC__", "__WATCOMC__", "MIDL_PASS", "__midl", "RC_INVOKED", "Q_MOC_RUN", "_MAC", "_WINCE", "UNDER_CE",
                        "_KERNEL_MODE", "__STDC__", "_LIBCPP_VERSION", "__GLIBCXX__"})
    never.insert(n);
  for (auto& [n, v] : cfg.defines) known[n.substr(0, n.find('('))] = v;
  for (auto& [n, v] : known) never.erase(n);
}

namespace {

// The value of a condition, or that it can not be told.
struct Value {
  bool known = false;
  long long v = 0;
};

struct Local {  // what a #define or #undef of the file itself says
  enum { Unknown, Defined, Undefined } is = Unknown;
  std::string_view value;
  bool function = false;
};
using Locals = std::unordered_map<std::string_view, Local>;

struct Evaluator {
  const Defs& defs;
  const Locals& locals;
  std::string_view s;
  size_t i = 0;
  int depth = 0;

  void Space() {
    for (;;) {
      while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\\' || s[i] == '\r' || s[i] == '\n')) i++;
      if (s.substr(i, 2) == "//") i = s.size();
      if (s.substr(i, 2) != "/*") return;
      const size_t z = s.find("*/", i + 2);
      i = z == s.npos ? s.size() : z + 2;
    }
  }
  static bool Word(char c) { return isalnum((unsigned char)c) || c == '_' || c == '$'; }
  std::string_view Ident() {
    Space();
    const size_t a = i;
    while (i < s.size() && Word(s[i])) i++;
    return s.substr(a, i - a);
  }
  bool Eat(std::string_view w) {
    Space();
    if (s.substr(i, w.size()) != w) return false;
    i += w.size();
    return true;
  }
  Value IsDefined(std::string_view n) const {
    if (auto it = locals.find(n); it != locals.end()) return {it->second.is != Local::Unknown, it->second.is == Local::Defined};
    if (defs.known.count(string(n))) return {true, 1};
    return {defs.never.count(string(n)) > 0, 0};
  }
  Value Name(std::string_view n) {
    if (n == "true") return {true, 1};
    if (n == "false") return {true, 0};
    std::string_view text;
    if (auto it = locals.find(n); it != locals.end()) {
      if (it->second.is == Local::Undefined) return {true, 0};
      if (it->second.is == Local::Unknown || it->second.function) return {};
      text = it->second.value;
    } else if (auto k = defs.known.find(string(n)); k != defs.known.end()) {
      text = k->second;
    } else {
      return {defs.never.count(string(n)) > 0, 0};
    }
    if (depth > 8) return {};
    Evaluator e{defs, locals, text, 0, depth + 1};
    const Value v = e.Whole();
    return v;
  }
  Value Unary() {
    if (++depth > 60) return i = s.size(), Value();
    Space();
    Value v;
    if (i >= s.size()) {
    } else if (s[i] == '(') {
      i++, v = Cond();
      if (!Eat(")")) v.known = false;
    } else if (s[i] == '!') {
      i++, v = Unary(), v.v = !v.v;
    } else if (s[i] == '-') {
      i++, v = Unary(), v.v = (long long)(0 - (unsigned long long)v.v);
    } else if (s[i] == '+') {
      i++, v = Unary();
    } else if (s[i] == '~') {
      i++, v = Unary(), v.v = ~v.v;
    } else if (isdigit((unsigned char)s[i])) {
      string t(Ident());
      t.erase(std::remove(t.begin(), t.end(), '\''), t.end());
      char* end = nullptr;
      const bool bin = t.starts_with("0b") || t.starts_with("0B");
      v.v = (long long)strtoull(t.c_str() + (bin ? 2 : 0), &end, bin ? 2 : 0), v.known = end && end != t.c_str();
    } else if (Word(s[i])) {
      const std::string_view n = Ident();
      if (n == "defined") {
        const bool paren = Eat("(");
        v = IsDefined(Ident());
        if (paren) Eat(")");
      } else {
        Space();
        if (i < s.size() && s[i] == '(') {  // a macro with arguments, __has_include(...)
          int open = 0;
          for (; i < s.size(); i++) {
            open += s[i] == '(' ? 1 : s[i] == ')' ? -1 : 0;
            if (!open) break;
          }
          if (i < s.size()) i++;
        } else {
          v = Name(n);
        }
      }
    } else {
      i = s.size();
    }
    depth--;
    return v;
  }
  Value Binary(int min) {
    Value l = Unary();
    static constexpr struct {
      std::string_view op;
      int prec;
    } kOps[] = {{"||", 1}, {"&&", 2}, {"==", 6}, {"!=", 6}, {"<=", 7}, {">=", 7}, {"<<", 8}, {">>", 8}, {"|", 3}, {"^", 4}, {"&", 5},
                {"<", 7},  {">", 7},  {"+", 9},  {"-", 9},  {"*", 10}, {"/", 10}, {"%", 10}};
    for (;;) {
      Space();
      size_t k = 0;
      while (k < std::size(kOps) && s.substr(i, kOps[k].op.size()) != kOps[k].op) k++;
      if (k == std::size(kOps) || kOps[k].prec < min) return l;
      i += kOps[k].op.size();
      const Value r = Binary(kOps[k].prec + 1);
      const bool both = l.known && r.known;
      const unsigned long long a = (unsigned long long)l.v, b = (unsigned long long)r.v;
      Value v{both, 0};
      switch (k) {
        case 0:
          v.known = both || (l.known && l.v) || (r.known && r.v);
          v.v = (l.known && l.v) || (r.known && r.v);
          break;
        case 1:
          v.known = both || (l.known && !l.v) || (r.known && !r.v);
          v.v = both && l.v && r.v;
          break;
        case 2: v.v = l.v == r.v; break;
        case 3: v.v = l.v != r.v; break;
        case 4: v.v = l.v <= r.v; break;
        case 5: v.v = l.v >= r.v; break;
        case 6: v.v = (long long)(b < 64 ? a << b : 0); break;
        case 7: v.v = b < 64 ? l.v >> b : 0; break;
        case 8: v.v = l.v | r.v; break;
        case 9: v.v = l.v ^ r.v; break;
        case 10: v.v = l.v & r.v; break;
        case 11: v.v = l.v < r.v; break;
        case 12: v.v = l.v > r.v; break;
        case 13: v.v = (long long)(a + b); break;
        case 14: v.v = (long long)(a - b); break;
        case 15: v.v = (long long)(a * b); break;
        default:
          if (!r.v || r.v == -1) v.known = false;
          else v.v = k == 16 ? l.v / r.v : l.v % r.v;
      }
      l = v;
    }
  }
  Value Cond() {
    const Value c = Binary(1);
    if (!Eat("?")) return c;
    const Value a = Cond();
    Eat(":");
    const Value b = Cond();
    return !c.known ? Value() : c.v ? a : b;
  }
  Value Whole() {
    Value v = Cond();
    Space();
    if (i < s.size()) v.known = false;
    return v;
  }
};

// Calls fn(position of the '#', the directive with its continued lines, the start of the line behind it). `careful`: also
// looks out for comments and strings around it.
template <class F>
void Directives(std::string_view t, bool careful, F&& fn) {
  size_t i = 0;
  auto line = [&](size_t p) {  // a '#' is there, first on its line
    size_t e = p;
    for (;;) {
      size_t n = t.find('\n', e);
      if (n == t.npos) return t.size();
      size_t b = n;
      if (b > p && t[b - 1] == '\r') b--;
      if (b > p && t[b - 1] == '\\') {
        e = n + 1;
        continue;
      }
      return n + 1;
    }
  };
  if (!careful) {
    while (i < t.size()) {
      const void* q = memchr(t.data() + i, '#', t.size() - i);
      if (!q) return;
      const size_t p = (const char*)q - t.data();
      size_t b = p;
      while (b > 0 && (t[b - 1] == ' ' || t[b - 1] == '\t')) b--;
      if (b && t[b - 1] != '\n') {
        i = p + 1;
        continue;
      }
      i = line(p);
      fn(p, t.substr(p, i - p), i);
    }
    return;
  }
  bool first = true;
  while (i < t.size()) {
    const char c = t[i];
    if (c == '\n') first = true, i++;
    else if (c == ' ' || c == '\t' || c == '\r') i++;
    else if (c == '#' && first) {
      const size_t p = i;
      i = line(p);
      fn(p, t.substr(p, i - p), i);
    } else if (c == '/' && i + 1 < t.size() && t[i + 1] == '*') {
      const size_t z = t.find("*/", i + 2);
      i = z == t.npos ? t.size() : z + 2;
    } else if (c == '/' && i + 1 < t.size() && t[i + 1] == '/') {
      i = std::min(t.find('\n', i), t.size());
    } else if (c == '"' && i && t[i - 1] == 'R') {
      const size_t o = t.find('(', i);
      const string end = o == t.npos || o - i > 20 ? "\"" : ")" + string(t.substr(i + 1, o - i - 1)) + "\"";
      const size_t z = t.find(end, i + 1);
      i = z == t.npos ? t.size() : z + end.size(), first = false;
    } else if (c == '"' || c == '\'') {
      size_t k = i + 1;
      while (k < t.size() && t[k] != c && t[k] != '\n') k += t[k] == '\\' ? 2 : 1;
      i = std::min(k < t.size() && t[k] == c ? k + 1 : k, t.size()), first = false;
    } else {
      first = false, i++;
    }
  }
}

bool Walk(std::string_view text, const Defs& defs, std::vector<Span>& out, bool careful) {
  struct Group {
    enum { Off, On, Maybe } now;  // the branch being read
    bool taken = false;           // one before it was certainly the one
    bool maybe = false;           // ... or may have been
    int outer;                    // of what is around it
    bool guard = false;
  };
  std::vector<Group> open;
  Locals locals;
  size_t off = SIZE_MAX;  // where what is taken away began
  bool ok = true;
  auto state = [&] { return open.empty() ? (int)Group::On : (int)open.back().now; };
  auto enter = [&](Group& g, Value v) {
    if (g.outer == Group::Off || g.taken || (v.known && !v.v)) g.now = Group::Off;
    else if (v.known && !g.maybe) g.now = g.outer == Group::On ? Group::On : Group::Maybe, g.taken = true;
    else g.now = Group::Maybe, g.maybe = true, g.taken = v.known;
  };
  auto mark = [&](size_t end, size_t next) {  // the state has changed at a directive [end, next)
    if (off != SIZE_MAX && end > off) out.push_back({(uint32_t)off, (uint32_t)(end - off)});
    off = state() == Group::Off ? next : SIZE_MAX;
  };
  Directives(text, careful, [&](size_t at, std::string_view d, size_t next) {
    if (!ok) return;
    size_t i = 1;
    while (i < d.size() && (d[i] == ' ' || d[i] == '\t')) i++;
    size_t a = i;
    while (i < d.size() && Evaluator::Word(d[i])) i++;
    const std::string_view w = d.substr(a, i - a), rest = d.substr(i);
    if (w == "if" || w == "ifdef" || w == "ifndef") {
      Evaluator e{defs, locals, rest};
      Value v;
      if (state() != Group::Off) {
        if (w == "if") {
          v = e.Whole();
        } else {
          v = e.IsDefined(e.Ident());
          if (w == "ifndef") v.v = !v.v;
        }
      }
      if (open.size() > 200) {
        ok = false;
        return;
      }
      Group g{};
      g.outer = state();
      enter(g, v);
      open.push_back(g);
      mark(at, next);
    } else if (w == "elif" || w == "else" || w == "elifdef" || w == "elifndef") {
      if (open.empty()) {
        ok = false;
        return;
      }
      Group& g = open.back();
      Value v{true, 1};
      if (w != "else" && g.outer != Group::Off && !g.taken) {
        Evaluator e{defs, locals, rest};
        v = w == "elif" ? e.Whole() : e.IsDefined(e.Ident());
        if (w == "elifndef") v.v = !v.v;
      }
      enter(g, v);
      mark(at, next);
    } else if (w == "endif") {
      if (open.empty()) {
        ok = false;
        return;
      }
      open.pop_back();
      mark(at, next);
    } else if ((w == "define" || w == "undef") && state() != Group::Off) {
      Evaluator e{defs, locals, rest};
      const std::string_view n = e.Ident();
      if (n.empty()) return;
      Local& l = locals[n];
      if (state() == Group::Maybe) {
        // "#ifndef X / #define X 1": defined in any case, but to what?
        l.is = Local::Unknown;
        return;
      }
      l.is = w == "define" ? Local::Defined : Local::Undefined;
      l.function = e.i < rest.size() && rest[e.i] == '(';
      l.value = rest.substr(e.i);
    }
  });
  ok = ok && open.empty();
  if (!ok) out.clear();
  return ok;
}
}  // namespace

bool Conditions(std::string_view text, const Defs& defs, std::vector<Span>& out) {
  out.clear();
  if (Walk(text, defs, out, false)) return true;
  return Walk(text, defs, out, true);
}

// ---------------------------------------------------------------- Store
namespace {
constexpr size_t kInfoBytes = 6 << 20, kBodyBytes = 3 << 20, kTableBytes = 8 << 20, kTextBytes = 1 << 20;  // the newest entry stays in any case
constexpr size_t kSets = 3;
constexpr uint64_t kFresh = 30000;  // ms: for so long a library file is taken to be as it was

std::mutex g_mu;
std::shared_ptr<Store> g_store;

uint64_t StampOf(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
  return ((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime) ^ (uint64_t)d.nFileSizeLow << 40;
}

std::shared_ptr<const string> TextOf(const Workspace& ws, FileId file) {
  if (auto* w = dynamic_cast<const index::IndexWorkspace*>(&ws)) return w->TextOf(file);
  return ws.Bodies(file).text;
}

bool ReadText(const wstring& path, string& text) {
  string raw;
  return ReadAll(path, raw, 32ull << 20) && DecodeText(raw, text);
}

bool SameUnit(const Unit& a, const Unit& b) {
  if (&a == &b) return true;
  auto sp = [](Span x, Span y) { return x.pos == y.pos && x.len == y.len; };
  auto li = [](List x, List y) { return x.first == y.first && x.count == y.count; };
  auto eq = [](auto& x, auto& y, auto&& f) { return x.size() == y.size() && std::equal(x.begin(), x.end(), y.begin(), f); };
  return a.atoms.size() == b.atoms.size() && a.lists == b.lists &&
         eq(a.decls, b.decls, [&](const Decl& x, const Decl& y) {
           return x.kind == y.kind && x.flags == y.flags && x.name == y.name && x.parent == y.parent && sp(x.nameSpan, y.nameSpan) && sp(x.span, y.span) &&
                  sp(x.body, y.body) && sp(x.doc, y.doc) && x.type == y.type && li(x.bases, y.bases);
         }) &&
         eq(a.types, b.types, [&](const Type& x, const Type& y) {
           return x.kind == y.kind && x.name == y.name && x.a == y.a && x.b == y.b && li(x.args, y.args) && x.decl == y.decl && sp(x.span, y.span);
         }) &&
         eq(a.imports, b.imports, [&](const Import& x, const Import& y) {
           return x.kind == y.kind && x.flags == y.flags && x.module == y.module && x.alias == y.alias && x.scope == y.scope && x.type == y.type && sp(x.span, y.span);
         }) &&
         a.atoms == b.atoms;
}

uint64_t HashUnit(const Unit& u) {
  uint64_t h = u.decls.size();
  auto mix = [&](uint64_t v) { h = (h ^ v) * 0x9E3779B97F4A7C15ull, h ^= h >> 29; };
  for (auto& d : u.decls) mix((uint64_t)d.name << 32 | d.parent), mix((uint64_t)d.span.pos << 32 | d.span.len), mix((uint64_t)d.kind << 32 | d.flags);
  for (auto& m : u.imports) mix((uint64_t)m.module << 32 | m.span.pos), mix((uint64_t)m.kind << 32 | m.flags);
  for (auto& a : u.atoms) mix(std::hash<string>()(a));
  return h;
}

bool SameConfig(const Config& a, const Config& b) {
  return a.quoteDirs == b.quoteDirs && a.dirs == b.dirs && a.systemDirs == b.systemDirs && a.forced == b.forced && a.defines == b.defines &&
         a.standard == b.standard && a.c == b.c;
}
}  // namespace

std::shared_ptr<Store> Store::Get() {
  std::lock_guard l(g_mu);
  if (!g_store) g_store = std::make_shared<Store>();
  return g_store;
}

void Store::Drop() {
  std::shared_ptr<Store> old;
  std::lock_guard l(g_mu);
  old.swap(g_store);
}

// The heap keeps the many small pieces of what was freed for later. This gives them back; it takes about half a
// millisecond and concerns the whole process.
void Store::GiveBack() {
  HEAP_OPTIMIZE_RESOURCES_INFORMATION info{HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION, 0};
  HeapSetInformation(nullptr, HeapOptimizeResources, &info, sizeof info);
}

void Store::Churn(size_t bytes) {
  churn_ += bytes;
  if (churn_ > 6u << 20) churn_ = 0, GiveBack();
}

std::shared_ptr<Store::Set> Store::SetFor(const wstring& root, const wstring& file) {
  std::shared_ptr<const Config> cfg = ConfigFor(root, file);
  if (!cfg) cfg = std::make_shared<Config>();
  std::lock_guard l(mu_);
  for (auto& s : sets_)
    if (s->cfg == cfg) return s->used = ++tick_, s;
  for (auto& s : sets_)
    if (SameConfig(*s->cfg, *cfg)) return s->used = ++tick_, s;
  if (sets_.size() >= kSets) sets_.erase(std::min_element(sets_.begin(), sets_.end(), [](auto& a, auto& b) { return a->used < b->used; }));
  sets_.push_back(std::make_shared<Set>(std::move(cfg)));
  sets_.back()->used = ++tick_;
  return sets_.back();
}

uint32_t Store::PathId(const wstring& path) {
  wstring key = Lower(path);
  std::lock_guard l(mu_);
  auto [it, fresh] = ids_.try_emplace(std::move(key), (uint32_t)paths_.size());
  if (fresh) paths_.push_back(path);
  return it->second;
}

wstring Store::Path(uint32_t id) {
  std::lock_guard l(mu_);
  return id < paths_.size() ? paths_[id] : wstring();
}

std::shared_ptr<const Table> Store::TableFrom(const Unit& u, std::string_view text, Set& set, const wstring& path, bool own) {
  auto t = std::make_shared<Table>();
  t->path = path, t->own = own;
  Conditions(text, set.defs, t->off);
  std::vector<uint32_t> hash(u.decls.size(), 0);  // of the namespaces, and of A in "void A::f()"
  auto space = [&](DeclId p) { return p == kNone ? kGlobal : hash[p]; };
  t->names.reserve(u.decls.size() / 3 + 8);
  for (DeclId d = 0; d < u.decls.size(); d++) {
    const Decl& e = u.decls[d];
    if (e.kind == DeclKind::Macro) {
      if (!t->Off(e.nameSpan.pos)) t->names.push_back(MacroHash(u.atoms[e.name]));
      continue;
    }
    if (e.kind == DeclKind::Namespace) {
      const uint32_t outer = space(e.parent);
      hash[d] = Clear(e) && IsSpace(e) ? outer : Inside(outer, u.atoms[e.name]);
      if (!IsSpace(e) || t->Off(e.span.pos)) continue;
      t->spaces.push_back(hash[d]);
      if (e.name && (e.flags & F_Partial)) t->names.push_back(Inside(outer, u.atoms[e.name]));  // (it can be named)
      continue;
    }
    if (!e.name || e.kind == DeclKind::Param || e.kind == DeclKind::TypeParam || (e.flags & F_Local)) continue;
    if (set.cfg->c && e.parent != kNone && (e.kind == DeclKind::EnumMember || e.kind == DeclKind::Enum || IsClassKind(e.kind)) && !t->Off(e.span.pos))
      t->names.push_back(Inside(kGlobal, u.atoms[e.name]));  // C has no scopes of classes for these
    if (e.parent != kNone && u.decls[e.parent].kind != DeclKind::Namespace && e.kind != DeclKind::EnumMember && e.kind != DeclKind::Field && e.kind != DeclKind::Function)
      continue;
    const uint32_t s = ScopeOf(u, d);
    if (s != Info::kFile && u.decls[s].kind != DeclKind::Namespace) continue;
    if (t->Off(e.span.pos)) continue;
    t->names.push_back(Inside(space(s == Info::kFile ? kNone : s), u.atoms[e.name]));
  }
  for (auto& m : u.imports) {
    if (t->Off(m.span.pos)) continue;
    if (m.kind == ImportKind::Alias && !(m.flags & I_Dynamic) && m.alias) t->names.push_back(Inside(space(m.scope), u.atoms[m.alias]));
    if (m.kind == ImportKind::Namespace && !(m.flags & I_Dynamic)) t->usings.push_back({space(m.scope), string(u.atoms[m.module]) + "|" + PathTextOf(u, m.scope)});
    if (m.kind != ImportKind::Include) continue;
    const wstring at = FindInclude(*set.cfg, path, u.atoms[m.module], (m.flags & I_System) != 0);
    if (!at.empty()) t->includes.push_back(PathId(at));
  }
  for (auto* v : {&t->names, &t->spaces}) {
    std::sort(v->begin(), v->end());
    v->erase(std::unique(v->begin(), v->end()), v->end());
    v->shrink_to_fit();
  }
  t->includes.shrink_to_fit(), t->off.shrink_to_fit();
  return t;
}

std::shared_ptr<const Table> Store::TableOf(const Workspace& ws, Set& set, uint32_t id, const std::atomic<bool>* cancel) {
  const uint64_t now = NowMs();
  Set::Item old;
  wstring path;
  {
    std::lock_guard l(mu_);
    if (auto it = set.tables.find(id); it != set.tables.end()) {
      if (!it->second.t->own && now - it->second.checked < kFresh) return it->second.t;
      old = it->second;
    }
    path = paths_[id];
  }
  auto keep = [&](std::shared_ptr<const Table> t, uint64_t stamp, std::weak_ptr<const Unit> of) {
    std::lock_guard l(mu_);
    auto& i = set.tables[id];
    if (i.t != t) {
      set.bytes += t->Bytes() - (i.t ? i.t->Bytes() : 0);
      if (set.bytes > kTableBytes) {  // (never seen; a build with thousands of headers)
        set.tables.clear();
        set.bytes = t->Bytes();
      }
    }
    set.tables[id] = {t, stamp, now, std::move(of)};
    return t;
  };
  if (PathUnder(path, ws.Root())) {
    const FileId file = ws.FileAt(path);
    auto u = file == kNone ? nullptr : ws.Stub(file);
    if (!u) return nullptr;
    if (old.t && old.of.lock() == u) return old.t;
    const uint64_t h = HashUnit(*u);
    if (old.t && old.stamp == h) return keep(old.t, h, u);
    auto text = TextOf(ws, file);
    if (!text || (cancel && *cancel)) return nullptr;
    return keep(TableFrom(*u, *text, set, path, true), h, u);
  }
  const uint64_t stamp = StampOf(path);
  if (!stamp) return nullptr;
  if (old.t && old.stamp == stamp) return keep(old.t, stamp, {});
  string text;
  if (!ReadText(path, text)) return nullptr;
  Unit u;
  ParseOptions o;
  o.path = path, o.cancel = cancel;
  if (!CppFrontend()->Parse(text, o, u)) return nullptr;
  return keep(TableFrom(u, text, set, path, false), stamp, {});
}

void Store::Warm(const Workspace& ws, Set& set, std::vector<uint32_t> todo, const std::atomic<bool>* cancel) {
  {
    std::lock_guard l(mu_);
    if (set.tables.size() >= 24) return;
  }
  std::mutex mu;
  std::condition_variable cv;
  std::unordered_set<uint32_t> seen(todo.begin(), todo.end());
  int busy = 0;
  auto work = [&] {
    std::unique_lock l(mu);
    for (;;) {
      cv.wait(l, [&] { return !todo.empty() || !busy; });
      if (todo.empty()) return;
      const uint32_t p = todo.back();
      todo.pop_back();
      busy++;
      l.unlock();
      std::shared_ptr<const Table> t;
      try {
        if (!cancel || !*cancel) t = TableOf(ws, set, p, cancel);
      } catch (...) {  // (no memory: whoever needs the table meets it again)
      }
      l.lock();
      busy--;
      if (t && (!cancel || !*cancel))
        for (uint32_t i : t->includes)
          if (seen.insert(i).second) todo.push_back(i);
      cv.notify_all();
    }
  };
  std::vector<std::thread> more;
  const unsigned n = std::min(3u, std::max(1u, std::thread::hardware_concurrency() / 2));
  try {
    for (unsigned i = 0; i < n; i++) more.emplace_back(work);
  } catch (const std::system_error&) {
  }
  work();
  for (auto& t : more) t.join();
}

std::shared_ptr<const Info> Store::InfoOf(const Workspace& ws, uint32_t id, const std::atomic<bool>* cancel) {
  const uint64_t now = NowMs();
  std::shared_ptr<const Info> old;
  uint64_t was = 0;
  wstring path;
  {
    std::lock_guard l(mu_);
    path = paths_[id];
    if (auto* i = infos_.Get(id)) old = i->v, was = i->stamp;
    if (old && was && now - infos_.items.front().checked < kFresh) return old;
  }
  uint64_t stamp = 0;
  std::shared_ptr<const Unit> u;
  if (PathUnder(path, ws.Root())) {
    const FileId file = ws.FileAt(path);
    u = file == kNone ? nullptr : ws.Stub(file);
    if (!u) return nullptr;
    if (old && SameUnit(*old->u, *u)) return old;
  } else {
    stamp = StampOf(path);
    if (!stamp) return nullptr;
    if (!old || was != stamp) {
      old = nullptr;
      string text;
      if (!ReadText(path, text)) return nullptr;
      auto n = std::make_shared<Unit>();
      ParseOptions o;
      o.path = path, o.cancel = cancel;
      if (!CppFrontend()->Parse(text, o, *n)) return nullptr;
      u = std::move(n);
    }
  }
  if (u) old = std::make_shared<const Info>(std::move(u), nullptr);
  std::lock_guard l(mu_);
  auto* i = infos_.Get(id);
  if (!i || i->v != old) i = infos_.Put(id, old, old->Bytes(), kInfoBytes), Churn(old->Bytes());
  i->stamp = stamp, i->checked = now;
  return old;
}

std::shared_ptr<const Info> Store::BodyOf(const Workspace& ws, uint32_t id, const std::atomic<bool>* cancel) {
  std::shared_ptr<const Info> old;
  wstring path;
  {
    std::lock_guard l(mu_);
    path = paths_[id];
    if (auto* i = bodies_.Get(id)) old = i->v;
  }
  const FileId file = ws.FileAt(path);
  if (file == kNone) return nullptr;
  auto text = TextOf(ws, file);
  if (!text) return nullptr;
  if (old && (old->text == text || *old->text == *text)) return old;
  auto u = std::make_shared<Unit>();
  ParseOptions o;
  o.bodies = true, o.path = path, o.cancel = cancel;
  if (!CppFrontend()->Parse(*text, o, *u)) return nullptr;
  old = std::make_shared<const Info>(std::move(u), std::move(text));
  std::lock_guard l(mu_);
  bodies_.Put(id, old, old->Bytes(), kBodyBytes), Churn(old->Bytes());
  return old;
}

std::shared_ptr<const Table> Store::HomeTable(Set& set, uint32_t id, const wstring& name, const std::shared_ptr<const Info>& body) {
  {
    std::lock_guard l(mu_);
    if (auto it = set.homes.find(id); it != set.homes.end() && it->second.of.lock() == body->u) return it->second.t;
  }
  auto t = TableFrom(*body->u, *body->text, set, name, true);
  std::lock_guard l(mu_);
  if (set.homes.size() > 8) set.homes.clear();
  set.homes[id] = {t, 0, 0, body->u};
  return t;
}

uint32_t Store::SourceOf(const Workspace& ws, Set& set, uint32_t id, const Info& header, const std::atomic<bool>* cancel) {
  const uint64_t now = NowMs();
  {
    std::lock_guard l(mu_);
    if (auto it = set.through.find(id); it != set.through.end() && now - it->second.second < kFresh) return it->second.first;
  }
  const wstring path = Path(id), name = path.substr(path.find_last_of(L'\\') + 1), stem = Lower(name.substr(0, name.find_last_of(L'.')));
  const string tail = Narrow(Lower(name));
  auto includes = [&](FileId f) {
    auto u = ws.Stub(f);
    if (!u) return false;
    for (auto& m : u->imports) {
      if (m.kind != ImportKind::Include) continue;
      const string& s = u->atoms[m.module];
      if (s.size() >= tail.size() && !_stricmp(s.c_str() + s.size() - tail.size(), tail.c_str()) && (s.size() == tail.size() || strchr("/\\", s[s.size() - tail.size() - 1])))
        return true;
    }
    return false;
  };
  // Files that mention a class or a function of it, the one of the same name first.
  std::vector<FileId> files;
  int asked = 0;
  for (auto& d : header.u->decls) {
    if (!d.name || !d.nameSpan.len || !(IsClassKind(d.kind) || d.kind == DeclKind::Enum || d.kind == DeclKind::Function || d.kind == DeclKind::TypeAlias) || d.flags & F_Local) continue;
    ws.FilesMentioning(header.u->atoms[d.name], CppFrontend(), files);
    if (++asked == 3 || files.size() > 400) break;
  }
  std::vector<std::pair<int, FileId>> order;
  for (FileId f : files) {
    const wstring p = Lower(ws.PathOf(f));
    const size_t dot = p.find_last_of(L'.'), slash = p.find_last_of(L'\\');
    if (dot == p.npos || p[dot + 1] != L'c') continue;  // .c .cc .cpp .cxx
    order.push_back({p.substr(slash + 1, dot - slash - 1) == stem ? 0 : 1, f});
  }
  std::sort(order.begin(), order.end());
  order.erase(std::unique(order.begin(), order.end()), order.end());
  uint32_t found = kNone;
  int looked = 0;
  for (auto& [rank, f] : order) {
    if (looked++ == 60 || (cancel && *cancel)) break;
    if (includes(f)) {
      found = PathId(ws.PathOf(f));
      break;
    }
  }
  if (cancel && *cancel) return kNone;
  std::lock_guard l(mu_);
  if (set.through.size() > 1000) set.through.clear();
  set.through[id] = {found, now};
  return found;
}

std::shared_ptr<const string> Store::TextFor(const Workspace& ws, uint32_t id) {
  const wstring path = Path(id);
  if (PathUnder(path, ws.Root())) {
    const FileId file = ws.FileAt(path);
    return file == kNone ? nullptr : TextOf(ws, file);
  }
  const uint64_t stamp = StampOf(path);
  {
    std::lock_guard l(mu_);
    if (auto* i = texts_.Get(id); i && i->stamp == stamp) return i->v;
  }
  auto t = std::make_shared<string>();
  if (!ReadText(path, *t)) return nullptr;
  std::lock_guard l(mu_);
  texts_.Put(id, t, t->capacity(), kTextBytes)->stamp = stamp;
  return t;
}

string Store::Report() {
  std::lock_guard l(mu_);
  size_t t = 0, n = 0;
  for (auto& s : sets_) t += s->bytes, n += s->tables.size();
  return "infos " + std::to_string(infos_.items.size()) + " files " + std::to_string(infos_.bytes) + " bytes; bodies " + std::to_string(bodies_.items.size()) +
         " files " + std::to_string(bodies_.bytes) + " bytes; " + std::to_string(sets_.size()) + " sets with tables of " + std::to_string(n) + " files " +
         std::to_string(t) + " bytes; paths " + std::to_string(paths_.size());
}

}  // namespace lang::cpp
