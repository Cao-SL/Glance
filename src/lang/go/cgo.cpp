// import "C": the declarations of C that a Go file can use, seen as declarations of Go.
//
// The comment in front of the import is C. It is read with the C front end, its bytes where they are in the Go file, and
// becomes the file of a question to the C resolver (../cpp/binder.h): that knows what is #included, and in which of all
// these headers a name is. A declaration that is found is written down as Go would have it (func add(a C.int) C.int), a
// Unit of its own with the places of the C one; from there on it is a declaration like any other. No compiler is run.
#pragma optimize("s", on)
#include "../cpp/binder.h"
#include "binder.h"
#include "pkgconfig.h"

namespace lang {
const Frontend* CppFrontend();
}

namespace lang::go {

struct Given {  // -DNAME=value
  string name, value;
  FileId file = kNone;  // where it is written: a line #cgo; kNone: in a .pc file
  Span at;
};

// What one Go file sees.
struct CSide {
  std::unique_ptr<cpp::Binder> b;
  Src* go = nullptr;
  std::unordered_map<string, Val> seen;
  std::vector<Given> given;
  int depth = 0;
};
void CSideFree::operator()(CSide* c) const { delete c; }

namespace {
bool Wordy(char c) { return isalnum((unsigned char)c) || c == '_'; }

// What is there without any header. (%L: long, %S: size_t's)
constexpr sv kBuiltin = R"(package C
import "unsafe"
type char int8
type schar int8
type uchar uint8
type short int16
type ushort uint16
type int int32
type uint uint32
type long %L
type ulong u%L
type longlong int64
type ulonglong uint64
type float float32
type double float64
type complexfloat complex64
type complexdouble complex128
type bool = bool
type _Bool = bool
type void [0]byte
// 复制到用 malloc 分配的内存里，用完要 C.free
func CString(string) *C.char
// 复制到用 malloc 分配的内存里，用完要 C.free
func CBytes([]byte) unsafe.Pointer
// 复制以 0 结尾的 C 字符串
func GoString(*C.char) string
// 复制指定长度的 C 字符串
func GoStringN(*C.char, C.int) string
// 复制一段 C 内存
func GoBytes(unsafe.Pointer, C.int) []byte
type size_t = C.%S
type ssize_t = C.%D
type ptrdiff_t = C.%D
type intptr_t = C.%D
type uintptr_t = C.%S
type wchar_t = C.%W
type _GoString_ = string
type int8_t = int8
type int16_t = int16
type int32_t = int32
type int64_t = int64
type uint8_t = uint8
type uint16_t = uint16
type uint32_t = uint32
type uint64_t = uint64
func malloc(C.size_t) unsafe.Pointer
func free(unsafe.Pointer)
)";
constexpr sv kKeywords[] = {"break", "case", "chan", "const", "continue", "default", "defer", "else", "fallthrough", "for", "func", "go", "goto", "if", "import",
                            "interface", "map", "package", "range", "return", "select", "struct", "switch", "type", "var"};

// The comments directly in front of an import "C".
std::vector<Span> Preamble(sv t, const Unit& u) {
  std::vector<Span> out, group;
  uint32_t last = 0;  // the end of the group
  size_t i = 0, end = 0;
  for (auto& im : u.imports)
    if (u.Str(im.module) == "C") end = std::max<size_t>(end, im.moduleSpan.pos);
  auto adjacent = [&](size_t a, size_t b) { return std::count(t.begin() + (ptrdiff_t)a, t.begin() + (ptrdiff_t)b, '\n') < 2; };
  std::vector<Span> outer;  // in front of "import ("
  while (i < end && i < t.size()) {
    const char c = t[i];
    if ((unsigned char)c <= ' ') {
      i++;
    } else if (c == '/' && i + 1 < t.size() && (t[i + 1] == '/' || t[i + 1] == '*')) {
      const size_t z = t[i + 1] == '/' ? t.find('\n', i) : t.find("*/", i + 2);
      const uint32_t e = (uint32_t)(z == sv::npos ? t.size() : t[i + 1] == '/' ? z : z + 2);
      if (!group.empty() && !adjacent(last, i)) group.clear();
      group.push_back({(uint32_t)i, e - (uint32_t)i});
      last = e, i = e;
    } else if (c == '"' || c == '`') {
      const size_t z = t.find(c, i + 1);
      i = z == sv::npos ? t.size() : z + 1, group.clear();
    } else if (Wordy(c)) {
      const size_t a = i;
      while (i < t.size() && Wordy(t[i])) i++;
      if (t.substr(a, i - a) == "import") {
        if (!group.empty() && !adjacent(last, a)) group.clear();
        outer.swap(group), group.clear();
        size_t k = i;
        while (k < t.size() && (unsigned char)t[k] <= ' ') k++;
        if (t.substr(k, 3) == "\"C\"") out.insert(out.end(), outer.begin(), outer.end());
        if (k < t.size() && t[k] == '(') i = k + 1;
      }
    } else {
      i++, group.clear();
    }
    // a "C" in brackets has its own
    size_t k = i;
    while (k < t.size() && (unsigned char)t[k] <= ' ') k++;
    if (!group.empty() && t.substr(k, 3) == "\"C\"" && adjacent(last, k)) out.insert(out.end(), group.begin(), group.end()), group.clear();
  }
  return out;
}

struct Flags {
  std::vector<wstring> dirs, quote, system;
  std::vector<string> forced;  // -include, as written
  std::vector<Given> defines;
};

std::vector<string> SrcDir(std::vector<string> words, const wstring& dir) {
  for (string& p : words)
    for (size_t k; (k = p.find("${SRCDIR}")) != string::npos;) p.replace(k, 9, Narrow(dir));
  return words;
}

// `line`: where the words are written, at `pos` in `file`
void Take(std::vector<string> words, const wstring& dir, Flags& f, FileId file = kNone, sv line = {}, uint32_t pos = 0) {
  words = SrcDir(std::move(words), dir);
  for (size_t i = 0; i < words.size(); i++) {
    const string& w = words[i];
    auto arg = [&](sv o) { return w.size() > o.size() ? w.substr(o.size()) : i + 1 < words.size() ? words[++i] : string(); };
    auto path = [&](const string& p) {
      const wstring q = Widen(p);
      if (q.empty() || (q.size() > 1 && q[1] == L':')) return q.empty() ? q : FullPath(q);
      return q[0] == L'/' || q[0] == L'\\' ? NormPath(q) : FullPath(PathJoin(dir, q));
    };
    auto put = [&](std::vector<wstring>& to, sv o) {
      if (wstring p = path(arg(o)); !p.empty()) to.push_back(std::move(p));
    };
    if (w.starts_with("-iquote")) put(f.quote, "-iquote");
    else if (w.starts_with("-isystem")) put(f.system, "-isystem");
    else if (w.starts_with("-idirafter")) put(f.system, "-idirafter");
    else if (w == "-include" || w == "-imacros") f.forced.push_back(arg(w));
    else if (w.starts_with("-I")) put(f.dirs, "-I");
    else if (w.starts_with("-U")) {
      const string n = arg("-U");
      std::erase_if(f.defines, [&](const Given& d) { return d.name == n; });
    } else if (w.starts_with("-D")) {
      const string d = arg("-D");
      const size_t eq = d.find('=');
      Given g{d.substr(0, eq), eq == string::npos ? "1" : d.substr(eq + 1)};
      if (g.name.empty()) continue;
      for (size_t k = 0; g.at.empty() && (k = line.find(g.name, k)) != sv::npos; k++)
        if ((!k || !Wordy(line[k - 1]) || (k > 1 && line[k - 1] == 'D' && line[k - 2] == '-')) && (k + g.name.size() == line.size() || !Wordy(line[k + g.name.size()])))
          g.file = file, g.at = {pos + (uint32_t)k, (uint32_t)g.name.size()};
      std::erase_if(f.defines, [&](const Given& o) { return o.name == g.name; });
      f.defines.push_back(std::move(g));
    }
  }
}

// The lines #cgo of a comment: read when they are for this system, and taken out of the text.
void Directives(string& c, const Context& ctx, const wstring& dir, const wstring& root, FileId file, Flags& f) {
  for (size_t at = 0; at < c.size();) {
    size_t e = c.find('\n', at);
    if (e == string::npos) e = c.size();
    size_t a = at;
    while (a < e && (c[a] == ' ' || c[a] == '\t' || c[a] == '\r')) a++;
    if (sv(c).substr(a, 4) == "#cgo" && a + 4 < e && (unsigned char)c[a + 4] <= ' ') {
      const string line = c.substr(a + 4, e - a - 4);
      std::fill(c.begin() + (ptrdiff_t)a, c.begin() + (ptrdiff_t)e, ' ');
      const size_t colon = line.find(':');
      string head = line.substr(0, colon);
      while (!head.empty() && (unsigned char)head.back() <= ' ') head.pop_back();
      const size_t w = head.find_last_of(" \t") + 1;
      const string what = head.substr(w), cond = head.substr(0, w);
      const bool fits = cond.find_first_not_of(" \t") == string::npos || ConstraintFits(ctx, "// +build" + cond);
      if (colon != string::npos && fits) {
        const std::vector<string> words = FlagWords(sv(line).substr(colon + 1));
        if (what == "CFLAGS" || what == "CPPFLAGS") Take(words, dir, f, file, line, (uint32_t)a + 4);
        else if (what == "pkg-config") Take(PkgConfigFlags(SrcDir(words, dir), root), dir, f);
      }
    }
    at = e + 1;
  }
}

// The text of a Go file with nothing in it but the C.
string CText(sv t, const std::vector<Span>& parts) {
  string c(t.substr(0, parts.empty() ? 0 : parts.back().end()));
  size_t at = 0;
  auto blank = [&](size_t a, size_t b) {
    for (size_t i = a; i < b && i < c.size(); i++)
      if (c[i] != '\n') c[i] = ' ';
  };
  for (Span s : parts) {
    blank(at, s.pos + 2);
    at = s.end();
    if (t[s.pos + 1] == '*' && s.len >= 4) at -= 2;
  }
  blank(at, c.size());
  return c;
}

// What the headers look like for a build. Tables of headers are expensive, so the last few of these stay.
struct Kept {
  std::weak_ptr<cpp::Store> store;
  std::shared_ptr<const cpp::Config> base;
  string key;
  std::shared_ptr<cpp::Store::Set> set;
};
std::mutex g_mu;
std::vector<Kept> g_kept;

std::shared_ptr<cpp::Store::Set> SetFor(const std::shared_ptr<cpp::Store>& store, const wstring& root, const wstring& dir, const Context& ctx, const Flags& f) {
  auto base = cpp::ConfigFor(root, PathJoin(dir, L"cgo.c"));
  if (!base) base = std::make_shared<cpp::Config>();
  string key = ctx.os + "|" + Narrow(dir);
  for (auto* v : {&f.dirs, &f.quote, &f.system}) {
    key += '|';
    for (auto& d : *v) key += Narrow(d) + ";";
  }
  key += '|';
  for (auto& n : f.forced) key += n + ";";
  key += '|';
  for (auto& d : f.defines) key += d.name + "=" + d.value + ";";
  std::lock_guard l(g_mu);
  for (size_t i = 0; i < g_kept.size(); i++)
    if (g_kept[i].key == key && g_kept[i].base == base && g_kept[i].store.lock() == store) {
      std::rotate(g_kept.begin(), g_kept.begin() + (ptrdiff_t)i, g_kept.begin() + (ptrdiff_t)i + 1);
      return g_kept[0].set;
    }
  auto cfg = std::make_shared<cpp::Config>(*base);
  cfg->c = true;
  cfg->dirs.insert(cfg->dirs.begin(), dir);
  cfg->dirs.insert(cfg->dirs.begin(), f.dirs.begin(), f.dirs.end());
  cfg->quoteDirs.insert(cfg->quoteDirs.begin(), f.quote.begin(), f.quote.end());
  cfg->systemDirs.insert(cfg->systemDirs.begin(), f.system.begin(), f.system.end());
  for (auto& d : f.defines) cfg->defines.push_back({d.name, d.value});
  // -include: from the folder of the package (where the compiler runs), then as "name" would be
  for (auto& n : f.forced) {
    const wstring w = Widen(n);
    wstring p = w.size() > 1 && w[1] == L':' ? FullPath(w) : FullPath(PathJoin(dir, w));
    if (!IsFile(p)) p = cpp::FindInclude(*cfg, PathJoin(dir, L"cgo.c"), n, false);
    if (!p.empty()) cfg->forced.push_back(std::move(p));
  }
  auto set = std::make_shared<cpp::Store::Set>(cfg);
  // The headers of this machine are those of Visual C++, the compiler of cgo is another one: both can be.
  auto& defs = set->defs;
  for (const char* n : {"__GNUC__", "__clang__", "__STDC__", "__x86_64__", "__aarch64__", "__i386__", "__arm__", "__MINGW32__", "__MINGW64__"}) defs.never.erase(n);
  if (ctx.os != "windows") {
    for (const char* n : {"_WIN32", "_WIN64", "__MINGW32__", "__MINGW64__"}) defs.known.erase(n), defs.never.insert(n);
    defs.known.erase("_MSC_VER"), defs.known.erase("_MSC_FULL_VER");
    auto is = [&](const char* n) { defs.never.erase(n), defs.known[n] = "1"; };
    if (ctx.os == "linux" || ctx.os == "android") is("__linux__"), is("__linux"), is("linux");
    if (ctx.os == "android") is("__ANDROID__");
    if (ctx.os == "darwin" || ctx.os == "ios") is("__APPLE__"), is("__MACH__");
    else is("__unix__"), is("__unix"), is("unix");
    if (ctx.os == "freebsd") is("__FreeBSD__");
    if (ctx.os == "openbsd") is("__OpenBSD__");
    if (ctx.os == "netbsd") is("__NetBSD__");
  }
  for (auto& d : f.defines) defs.never.erase(d.name);
  g_kept.insert(g_kept.begin(), Kept{store, base, std::move(key), set});
  if (g_kept.size() > 3) g_kept.pop_back();
  return set;
}

// ---------------------------------------------------------------- C to Go
struct Made {
  std::unique_ptr<CDecl> c = std::make_unique<CDecl>();
  std::shared_ptr<Unit> u = std::make_shared<Unit>();
};

class Convert {
 public:
  explicit Convert(CSide& s) : b_(*s.b), made_(std::make_shared<Made>()), u_(*made_->u) {
    Decl p;
    p.kind = DeclKind::Namespace, p.name = A("C"), p.flags = F_Implicit;
    u_.decls.push_back(p);
  }

  std::shared_ptr<Made> Run(cpp::DH d, sv name) {
    const Decl x = b_.D(d);
    f_ = d.f, info_ = &b_.I(d), text_ = b_.Text(d.f);
    made_->c->doc = Cut(x.doc.pos, x.doc.end());
    if (x.kind == DeclKind::Struct && Union(x)) {
      const DeclId a = New(DeclKind::TypeAlias, x, name);
      const TypeId t = Bytes(d);
      u_.decls[a].type = t;
    } else if (cpp::IsClassKind(x.kind)) {
      Fields(New(DeclKind::Struct, x, name), d);
    } else if (x.kind == DeclKind::Enum) {
      const DeclId a = New(DeclKind::TypeAlias, x, name);
      bool negative = false;
      long long v;
      for (uint32_t k : info_->Kids(d.id))
        if (info_->u->decls[k].kind == DeclKind::EnumMember) negative |= b_.ValueOf({d.f, k}, v) && v < 0;
      u_.decls[a].type = Simple(negative ? "int32" : "uint32");
      if (!name.starts_with("enum_")) u_.decls[a].flags |= F_Sealed;
    } else if (x.kind == DeclKind::TypeAlias) {
      const DeclId a = New(DeclKind::TypeAlias, x, name);
      const TypeId t = !fixed.empty() ? Simple(fixed) : Declared(b_.TypeNode(d), x);
      u_.decls[a].type = t;
      if (fixed.empty() && !(u_.types[t].kind == TypeKind::Name && u_.Str(u_.types[t].name).starts_with("C."))) u_.decls[a].flags |= F_Sealed;  // (as cgo writes it)
    } else if (x.kind == DeclKind::EnumMember) {
      const DeclId a = New(DeclKind::Variable, x, name, F_Const | F_Readonly);
      u_.decls[a].type = Simple("untyped int");
      long long v;
      if (b_.ValueOf(d, v)) made_->c->value = v;
      else made_->c->text = b_.Value(d);
    } else if (x.kind == DeclKind::Function) {
      const DeclId a = New(DeclKind::Function, x, name);
      for (uint32_t k : info_->Kids(d.id)) {
        const Decl p = info_->u->decls[k];
        if (p.kind != DeclKind::Param) continue;
        const DeclId q = New(DeclKind::Param, p, info_->u->atoms[p.name], F_Local, a);
        const TypeId t = p.flags & F_Rest ? Literal("...") : Declared({d.f, p.type}, p, true);
        u_.decls[q].type = t;
      }
      if (!Void({d.f, x.type})) {
        const TypeId t = Type({d.f, x.type});
        u_.decls[a].type = t;
      }
    } else {
      const DeclId a = New(DeclKind::Variable, x, name);
      const TypeId t = Declared({d.f, x.type}, x);
      u_.decls[a].type = t;
    }
    return made_;
  }

  // A macro: `is` is what the name stands for, when that is known.
  std::shared_ptr<Made> Macro(cpp::DH d, sv name) {
    const Decl x = b_.D(d);
    f_ = d.f, info_ = &b_.I(d), text_ = b_.Text(d.f);
    made_->c->doc = Cut(x.doc.pos, x.doc.end());
    const DeclId a = New(DeclKind::Variable, x, name, F_Const | F_Readonly);
    Constant(a, b_.Slice(d.f, x.body.pos, x.body.end()), x.nameSpan.end() < text_.size() && text_[x.nameSpan.end()] == '(');
    return made_;
  }
  std::shared_ptr<Made> Macro(const Given& g) {
    Decl x;
    x.nameSpan = x.span = g.at;
    f_ = b_.home, text_ = b_.Text(f_);
    Constant(New(DeclKind::Variable, x, g.name, F_Const | F_Readonly), g.value, false);
    return made_;
  }

 private:
  void Constant(DeclId a, const string& body, bool function) {
    made_->c->text = body;
    sv t = body;
    while (t.size() > 1 && t[0] == '(' && t.back() == ')' && t.find_first_of("()", 1) == t.size() - 1) t = t.substr(1, t.size() - 2);
    int64_t v;
    if (function) {
    } else if (t.size() > 1 && t[0] == '"' && t.back() == '"') {
      u_.decls[a].type = Simple("untyped string");
    } else if (Number(t, v)) {
      made_->c->value = v;
      u_.decls[a].type = Simple("untyped int");
    } else if (!t.empty() && (isdigit((unsigned char)t[0]) || t[0] == '.' || t[0] == '-') && t.find_first_not_of("0123456789.eE+-fFlL") == sv::npos) {
      u_.decls[a].type = Simple("untyped float");
    }
  }
  Atom A(sv s) {
    if (s.empty()) return 0;
    u_.atoms.emplace_back(s);
    return (Atom)u_.atoms.size() - 1;
  }
  sv Cut(size_t a, size_t b) const { return a >= text_.size() || b <= a ? sv() : text_.substr(a, b - a); }
  DeclId New(DeclKind k, const Decl& from, sv name, uint32_t flags = 0, DeclId parent = 0) {
    Decl d;
    d.kind = k, d.flags = flags | F_Exported, d.name = A(name), d.parent = parent;
    d.nameSpan = from.nameSpan, d.span = from.span, d.paramIndex = from.paramIndex;
    u_.decls.push_back(d);
    return (DeclId)u_.decls.size() - 1;
  }
  TypeId Node(TypeKind k, sv name, TypeId a = 0) {
    lang::Type t;
    t.kind = k, t.name = A(name), t.a = a;
    u_.types.push_back(t);
    return (TypeId)u_.types.size() - 1;
  }
  TypeId Simple(sv name) { return Node(TypeKind::Name, name); }
  TypeId Literal(sv name) { return Node(TypeKind::Literal, name); }
  TypeId Array(TypeId of, sv len) {
    const TypeId l = Literal(len), t = Node(TypeKind::Array, {}, of);
    u_.types[t].b = l;
    return t;
  }
  bool Union(const Decl& x) const {
    const sv head = Cut(x.span.pos, x.body.len ? x.body.pos : x.span.end());
    for (size_t i = 0; (i = head.find("union", i)) != sv::npos; i += 5)
      if ((!i || !Wordy(head[i - 1])) && (i + 5 >= head.size() || !Wordy(head[i + 5]))) return true;
    return false;
  }

  void Fields(DeclId to, cpp::DH d, int depth = 0) {
    const cpp::Info& in = b_.I(d);
    const auto kids = in.Kids(d.id);
    int unnamed = 0;
    for (size_t i = 0; i < kids.size(); i++) {
      const uint32_t k = kids.begin()[i];
      const Decl x = in.u->decls[k];
      if (b_.IsOff({d.f, k})) continue;
      if (x.kind == DeclKind::Object || (x.kind == DeclKind::Struct && !x.name)) {  // struct { ... }; without a name for it
        bool used = false;
        for (uint32_t o : kids) used |= in.u->decls[o].type && NamesObject(*in.u, in.u->decls[o].type, k);
        if (used) continue;
        const DeclId f = New(DeclKind::Field, x, "anon" + std::to_string(unnamed++), 0, to);
        const TypeId t = Inline({d.f, k}, f, depth);
        u_.decls[f].type = t;
        continue;
      }
      if (x.kind != DeclKind::Field) continue;
      const sv behind = Cut(x.nameSpan.end(), x.span.end());
      if (const size_t c = behind.find_first_not_of(" \t\r\n"); c != sv::npos && behind[c] == ':') continue;  // (cgo leaves out bit fields)
      string name(in.u->atoms[x.name]);
      if (std::find(std::begin(kKeywords), std::end(kKeywords), sv(name)) != std::end(kKeywords)) name = "_" + name;
      const DeclId f = New(DeclKind::Field, x, name, 0, to);
      in_ = f, depth_ = depth;
      const TypeId t = Declared({d.f, x.type}, x);
      u_.decls[f].type = t;
    }
  }
  static bool NamesObject(const Unit& u, TypeId t, DeclId d) {
    for (int i = 0; t && i < 20; i++, t = u.types[t].a)
      if (u.types[t].kind == TypeKind::Object && u.types[t].decl == d) return true;
    return false;
  }
  // struct { ... } where a type is written
  TypeId Inline(cpp::DH d, DeclId parent, int depth) {
    const Decl x = b_.D(d);
    if (x.kind == DeclKind::Enum) return Simple("uint32");
    if (depth > 12) return 0;
    if (Union(x)) return Bytes(d);
    const DeclId o = New(DeclKind::Struct, x, {}, 0, parent);
    const TypeId t = Node(TypeKind::Object, {});
    u_.types[t].decl = o;
    Fields(o, d, depth + 1);
    return t;
  }

  // The type of what is declared as `x`: the sizes of arrays are only in the text.
  TypeId Declared(cpp::NH n, const Decl& x, bool param = false) {
    dims_.clear();
    size_t i = x.nameSpan.end();
    const size_t end = std::min<size_t>(x.span.end(), text_.size());
    while (x.nameSpan.len) {
      while (i < end && (unsigned char)text_[i] <= ' ') i++;
      if (i >= end || text_[i] != '[') break;
      const size_t z = text_.find(']', i);
      if (z == sv::npos || z >= end) break;
      dims_.push_back(b_.Slice(f_, (uint32_t)i + 1, (uint32_t)z));
      i = z + 1;
    }
    dim_ = 0;
    return Type(n, param);
  }

  bool Void(cpp::NH n, int depth = 0) {
    if (!n || depth > 20) return false;
    const lang::Type t = b_.N(n);
    if (t.kind == TypeKind::Prim) return Plain(n) == "void";
    if (t.kind != TypeKind::Name) return false;
    const cpp::DH d = Typedef(n);
    return d && Void(b_.TypeNode(d), depth + 1);
  }
  bool Function(cpp::NH n) { return n && b_.N(n).kind == TypeKind::Function; }
  // The typedef a name stands for.
  cpp::DH Typedef(cpp::NH n) {
    if (!Tag(n).empty()) return {};
    for (auto& m : b_.InSpace(b_.home, cpp::kGlobal, b_.Str(n, b_.N(n).name), false).v)
      if (b_.D(m.d).kind == DeclKind::TypeAlias && !b_.IsOff(m.d)) return m.d;
    return {};
  }
  sv Tag(cpp::NH n) {
    const lang::Type t = b_.N(n);
    const sv w = b_.WordBefore(n.f, t.nameSpan.pos);
    return w == "struct" || w == "union" || w == "enum" ? w : sv();
  }

  // "unsigned long int" as cgo calls it; empty when it has no name for it.
  string Plain(cpp::NH n) {
    int longs = 0;
    bool uns = false, sig = false, shorts = false, complex = false;
    string base;
    const string text(b_.Str(n, b_.N(n).name));
    for (size_t i = 0; i < text.size();) {
      while (i < text.size() && !Wordy(text[i])) i++;
      const size_t a = i;
      while (i < text.size() && Wordy(text[i])) i++;
      const string w = text.substr(a, i - a);
      if (w == "long") longs++;
      else if (w == "unsigned" || w == "__unsigned") uns = true;
      else if (w == "signed" || w == "__signed" || w == "__signed__") sig = true;
      else if (w == "short") shorts = true;
      else if (w == "_Complex" || w == "__complex__") complex = true;
      else if (w == "const" || w == "volatile" || w.empty()) continue;
      else if (w == "__int64") longs = 2;
      else if (w == "__int32") base = "int";
      else if (w == "__int16") shorts = true;
      else if (w == "__int8") base = "char";
      else base = w;
    }
    if (base == "double" && longs) return {};
    if (base == "float" || base == "double") return complex ? "complex" + base : base;
    if (base == "void") return base;
    if (base == "_Bool" || base == "bool") return "bool";
    if (base == "char") return uns ? "uchar" : sig ? "schar" : "char";
    if (!base.empty() && base != "int") return {};
    return (uns ? "u" : "") + string(shorts ? "short" : longs > 1 ? "longlong" : longs ? "long" : "int");
  }

  TypeId Type(cpp::NH n, bool param = false, int depth = 0) {
    if (!n || depth > 40) return 0;
    const lang::Type t = b_.N(n);
    switch (t.kind) {
      case TypeKind::Prim: {
        const string p = Plain(n);
        return p.empty() ? Literal("?") : Simple("C." + p);
      }
      case TypeKind::Name: {
        const sv tag = Tag(n), name = b_.Str(n, t.name);
        return Simple("C." + (tag.empty() ? string(name) : string(tag) + "_" + string(name)));
      }
      case TypeKind::Array: {
        const string len = dim_ < dims_.size() ? dims_[dim_] : string();
        dim_++;
        const TypeId e = Type(b_.Sub(n, t.a), false, depth + 1);
        if (param) return Void(b_.Sub(n, t.a)) ? Simple("unsafe.Pointer") : Node(TypeKind::Pointer, {}, e);
        int64_t v;
        if (len.empty()) return Array(e, "0");  // (int a[]: at the end of a struct)
        return Array(e, Number(len, v) ? std::to_string(v) : "?");
      }
      case TypeKind::Pointer: {
        const cpp::NH to = b_.Sub(n, t.a);
        if (Void(to)) return Simple("unsafe.Pointer");
        const TypeId e = Function(to) ? Array(Simple("byte"), "0") : Type(to, false, depth + 1);
        return Node(TypeKind::Pointer, {}, e);
      }
      case TypeKind::Function: {
        const TypeId z = Array(Simple("byte"), "0");
        return param ? Node(TypeKind::Pointer, {}, z) : z;
      }
      case TypeKind::Object:
        if (t.decl == kNone) return 0;
        return Inline(b_.Same({n.f, n.id}, t.decl), in_, depth_);
      default: return Literal("?");
    }
  }

  // ---- sizes, for unions
  TypeId Bytes(cpp::DH d) {
    int64_t size, align;
    return Array(Simple("byte"), Size(d, size, align) ? std::to_string(size) : "?");
  }
  bool Size(cpp::DH d, int64_t& size, int64_t& align, int depth = 0) {
    const Decl x = b_.D(d);
    size = 0, align = 1;
    if (x.kind == DeclKind::Enum) return size = align = 4, true;
    if (depth > 12 || !x.body.len) return false;
    const sv was = text_;
    const uint32_t f = f_;
    text_ = b_.Text(d.f), f_ = d.f;
    const bool u = Union(x);
    bool ok = true;
    const cpp::Info& in = b_.I(d);
    const auto kids = in.Kids(d.id);
    auto put = [&](int64_t s, int64_t a) {
      if (u) size = std::max(size, s);
      else size = (size + a - 1) / a * a + s;
      align = std::max(align, a);
    };
    for (uint32_t k : kids) {
      const Decl y = in.u->decls[k];
      if (!ok || b_.IsOff({d.f, k})) continue;
      int64_t s = 0, a = 1;
      if (y.kind == DeclKind::Object || (y.kind == DeclKind::Struct && !y.name)) {
        bool used = false;
        for (uint32_t o : kids) used |= in.u->decls[o].type && NamesObject(*in.u, in.u->decls[o].type, k);
        if (used) continue;
        ok = Size(cpp::DH{d.f, k}, s, a, depth + 1);
        if (ok) put(s, a);
        continue;
      }
      if (y.kind != DeclKind::Field) continue;
      const sv behind = Cut(y.nameSpan.end(), y.span.end());
      const size_t c = behind.find_first_not_of(" \t\r\n");
      if (c != sv::npos && behind[c] == ':') {
        ok = false;
        break;
      }
      int64_t n = 1;
      for (size_t i = y.nameSpan.end(); ok && i < text_.size() && text_[i] == '[';) {
        const size_t z = text_.find(']', i);
        int64_t v = 0;
        ok = z != sv::npos && Number(b_.Slice(f_, (uint32_t)i + 1, (uint32_t)z), v);
        n *= v, i = z + 1;
      }
      ok = ok && Size(cpp::NH{d.f, y.type}, s, a, depth + 1);
      if (ok) put(s * n, a);
    }
    size = (size + align - 1) / align * align;
    text_ = was, f_ = f;
    return ok && size < (1ll << 40);
  }
  bool Size(cpp::NH n, int64_t& size, int64_t& align, int depth) {
    if (!n || depth > 12) return false;
    const lang::Type t = b_.N(n);
    switch (t.kind) {
      case TypeKind::Pointer: return size = align = pointer, true;
      case TypeKind::Array: return Size(b_.Sub(n, t.a), size, align, depth + 1);  // (how many: by the text)
      case TypeKind::Prim: {
        const string p = Plain(n);
        size = p == "char" || p == "uchar" || p == "schar" || p == "bool" ? 1 : p == "short" || p == "ushort" ? 2 : p == "int" || p == "uint" || p == "float" ? 4
             : p == "long" || p == "ulong" ? (windows ? 4 : pointer) : p == "longlong" || p == "ulonglong" || p == "double" ? 8 : 0;
        return align = size, size != 0;
      }
      case TypeKind::Object: return t.decl != kNone && Size(cpp::DH{n.f, t.decl}, size, align, depth + 1);
      case TypeKind::Name: {
        const sv name = b_.Str(n, t.name);
        const bool tag = !Tag(n).empty();
        const std::pair<sv, int> known[] = {{"size_t", pointer}, {"uintptr_t", pointer}, {"intptr_t", pointer}, {"int8_t", 1}, {"uint8_t", 1}, {"int16_t", 2},
                             {"uint16_t", 2}, {"int32_t", 4}, {"uint32_t", 4}, {"int64_t", 8}, {"uint64_t", 8}, {"bool", 1}};
        for (auto& [w, s] : known)
          if (!tag && name == w) return size = align = s, true;
        for (auto& m : b_.InSpace(b_.home, cpp::kGlobal, name, false).v) {
          const Decl x = b_.D(m.d);
          if (b_.IsOff(m.d)) continue;
          if (!tag && x.kind == DeclKind::TypeAlias) {
            const lang::Type to = b_.TypeNode(m.d) ? b_.N(b_.TypeNode(m.d)) : lang::Type();
            return to.kind != TypeKind::Array && Size(b_.TypeNode(m.d), size, align, depth + 1);
          }
          if ((cpp::IsClassKind(x.kind) || x.kind == DeclKind::Enum) && x.body.len) return Size(m.d, size, align, depth + 1);
        }
        return false;
      }
      default: return false;
    }
  }

  // ---- whole numbers: 1 << 4, (N + 1) * 2, 'a'
  bool Number(sv t, int64_t& v, int depth = 0) {
    if (depth > 12) return false;
    size_t i = 0;
    auto skip = [&] {
      while (i < t.size() && (unsigned char)t[i] <= ' ') i++;
    };
    std::function<bool(int64_t&, int)> binary;
    auto unary = [&](auto& self, int64_t& o) -> bool {
      skip();
      if (i >= t.size()) return false;
      const char c = t[i];
      if (c == '-' || c == '+' || c == '~' || c == '!') {
        i++;
        if (!self(self, o)) return false;
        o = c == '-' ? (int64_t)(0 - (uint64_t)o) : c == '~' ? ~o : c == '!' ? !o : o;
        return true;
      }
      if (c == '(') {
        i++;
        if (!binary(o, 1)) return false;
        skip();
        return i < t.size() && t[i++] == ')';
      }
      if (c == '\'') {
        if (i + 2 >= t.size() || t[i + 1] == '\\' || t[i + 2] != '\'') return false;
        o = t[i + 1], i += 3;
        return true;
      }
      const size_t a = i;
      while (i < t.size() && (Wordy(t[i]) || t[i] == '.')) i++;
      const string w(t.substr(a, i - a));
      if (w.empty()) return false;
      if (isdigit((unsigned char)w[0])) {
        char* end = nullptr;
        o = (int64_t)strtoull(w.c_str(), &end, 0);
        while (*end == 'u' || *end == 'U' || *end == 'l' || *end == 'L') end++;
        return !*end;
      }
      const std::vector<cpp::Mem> ms = b_.Macro(b_.home, w).v;
      if (!ms.empty()) {
        if (ms.size() > 1) return false;
        const Decl m = b_.D(ms[0].d);
        const sv mt = b_.Text(ms[0].d.f);
        if (m.nameSpan.end() < mt.size() && mt[m.nameSpan.end()] == '(') return false;
        return Number(b_.Slice(ms[0].d.f, m.body.pos, m.body.end()), o, depth + 1);
      }
      for (auto& m : b_.InSpace(b_.home, cpp::kGlobal, w, false).v)
        if (long long x; b_.D(m.d).kind == DeclKind::EnumMember && b_.ValueOf(m.d, x)) return o = x, true;
      return false;
    };
    binary = [&](int64_t& l, int min) {
      if (!unary(unary, l)) return false;
      static constexpr struct {
        sv op;
        int prec;
      } kOps[] = {{"<<", 5}, {">>", 5}, {"|", 1}, {"^", 2}, {"&", 3}, {"+", 6}, {"-", 6}, {"*", 7}, {"/", 7}, {"%", 7}};
      for (;;) {
        skip();
        size_t k = 0;
        while (k < std::size(kOps) && t.substr(i, kOps[k].op.size()) != kOps[k].op) k++;
        if (k == std::size(kOps) || kOps[k].prec < min || t.substr(i, 2) == "||" || t.substr(i, 2) == "&&") return true;
        i += kOps[k].op.size();
        int64_t r;
        if (!binary(r, kOps[k].prec + 1)) return false;
        const uint64_t x = (uint64_t)l, y = (uint64_t)r;
        switch (k) {
          case 0: l = y < 64 ? (int64_t)(x << y) : 0; break;
          case 1: l = y < 64 ? l >> y : 0; break;
          case 2: l |= r; break;
          case 3: l ^= r; break;
          case 4: l &= r; break;
          case 5: l = (int64_t)(x + y); break;
          case 6: l = (int64_t)(x - y); break;
          case 7: l = (int64_t)(x * y); break;
          default:
            if (!r || r == -1) return false;
            l = k == 8 ? l / r : l % r;
        }
      }
    };
    if (!binary(v, 1)) return false;
    skip();
    return i == t.size();
  }

  cpp::Binder& b_;
  std::shared_ptr<Made> made_;
  Unit& u_;
  uint32_t f_ = 0;
  const cpp::Info* info_ = nullptr;
  sv text_;
  std::vector<string> dims_;
  size_t dim_ = 0;
  DeclId in_ = 0;  // what a struct written in place stands in
  int depth_ = 0;

 public:
  string fixed;  // the type of size_t and the like: that of the headers here is for this machine
  int pointer = 8;
  bool windows = true;
};

// Two declarations of a name that say the same. (A header has some a second time for the case that the other one was not
// included: windef.h and wtypes.h. That is not two possible answers.)
bool Alike(const Unit& a, const Unit& b) {
  if (a.decls.size() != b.decls.size() || a.types.size() != b.types.size()) return false;
  for (size_t i = 1; i < a.decls.size(); i++) {
    const Decl &x = a.decls[i], &y = b.decls[i];
    if (x.kind != y.kind || x.flags != y.flags || x.type != y.type || x.parent != y.parent || a.Str(x.name) != b.Str(y.name)) return false;
  }
  for (size_t i = 1; i < a.types.size(); i++) {
    const Type &x = a.types[i], &y = b.types[i];
    if (x.kind != y.kind || x.a != y.a || x.b != y.b || x.args.count != y.args.count || a.Str(x.name) != b.Str(y.name)) return false;
  }
  return true;
}
}  // namespace

// ---------------------------------------------------------------- the Binder's part
CSide* Binder::CSideOf(Src* s) {
  if (s->c) return s->c->side;
  auto [it, fresh] = c_.try_emplace(s);
  if (!fresh) return it->second.get();
  if (s->id == kNone) return nullptr;
  Full(s);
  if (!s->parsed) return nullptr;
  auto c = std::unique_ptr<CSide, CSideFree>(new CSide);
  Query q;
  q.ws = &ws_, q.file = s->id, q.cancel = cancel_;
  c->go = s, c->b = std::make_unique<cpp::Binder>(q);
  cpp::Binder& b = *c->b;
  auto text = std::make_shared<string>(CText(*s->parsed.text, Preamble(*s->parsed.text, *s->stub.u)));
  // The flags of all files of the package count.
  Flags flags;
  Directives(*text, ctx_, s->dir, ws_.Root(), s->id, flags);
  if (Pkg& p = *PkgOf(s); p.table)
    for (uint32_t i = 0; i < p.table->files.size() && i < 500 && !Stop(); i++) {
      if (!p.table->files[i].fits) continue;
      Src* o = SrcAt(p, i);
      if (!o || o == s || std::none_of(o->stub.u->imports.begin(), o->stub.u->imports.end(), [&](auto& im) { return o->stub.u->Str(im.module) == "C"; })) continue;
      if (const auto t = b.store->TextFor(ws_, b.store->PathId(o->path))) {
        string more = CText(*t, Preamble(*t, *o->stub.u));
        Directives(more, ctx_, o->dir, ws_.Root(), o->id, flags);
      }
    }
  b.set = SetFor(b.store, ws_.Root(), s->dir, ctx_, flags);
  c->given = std::move(flags.defines);
  auto u = std::make_shared<Unit>();
  ParseOptions o;
  o.path = L"cgo.c", o.cancel = cancel_;
  if (!CppFrontend()->Parse(*text, o, *u)) return nullptr;
  b.home = b.FileOf(b.store->PathId(s->path));
  auto& f = b.files[b.home];
  f.id = s->id, f.own = true, f.text = text, f.stub = f.body = std::make_shared<const cpp::Info>(u, text);
  f.table = b.store->TableFrom(*u, *text, *b.set, s->path, true);
  f.triedStub = f.triedBody = f.triedText = f.triedTable = f.same = true;
  return (c_[s] = std::move(c)).get();
}

Src* Binder::CBuiltin() {
  if (cBuiltin_) return cBuiltin_;
  const bool narrow = ctx_.arch == "386" || ctx_.arch == "arm" || ctx_.arch == "mips" || ctx_.arch == "mipsle", windows = ctx_.os == "windows";
  string t(kBuiltin);
  auto put = [&](sv what, sv with) {
    for (size_t i; (i = t.find(what)) != string::npos;) t.replace(i, what.size(), with);
  };
  put("%L", windows || narrow ? "int32" : "int64");
  put("%S", narrow ? "uint" : windows ? "ulonglong" : "ulong"), put("%D", narrow ? "int" : windows ? "longlong" : "long");
  put("%W", windows ? "ushort" : "int");
  auto u = std::make_shared<Unit>();
  GoFrontend()->Parse(t, {}, *u);
  cBuiltin_ = New(kNone, L"cgo", std::move(u));
  cText_ = std::move(t);
  for (DeclId d = 1; d < cBuiltin_->stub.u->decls.size(); d++)
    if (cBuiltin_->stub.u->decls[d].parent == 0) cBuiltinAt_[string(cBuiltin_->stub.u->Str(cBuiltin_->stub.u->decls[d].name))] = {&cBuiltin_->stub, d};
  return cBuiltin_;
}

// A name in one of the Units made here: "C.int", "uint8", "unsafe.Pointer", "untyped int".
Val Binder::CType(const View* v, sv name) {
  if (name.starts_with("C.")) return CName(v, name.substr(2));
  Val r;
  r.k = VK::Type;
  if (name == "unsafe.Pointer") return r.t = BasicTy(B_Pointer), r;
  if (name == "untyped int") return r.t = BasicTy(B_UInt), r;
  if (name == "untyped float") return r.t = BasicTy(B_UFloat), r;
  if (name == "untyped string") return r.t = BasicTy(B_UString), r;
  return NameAt(&universe_->stub, name, 0, 0);
}

Val Binder::CName(const View* v, sv name) {
  CBuiltin();
  const auto known = cBuiltinAt_.find(string(name));
  const auto builtin = [&] { return known == cBuiltinAt_.end() ? Val{} : ValOf(known->second); };
  static constexpr sv kHeaders = "size_t";  // from here on a header can have it too
  if (known != cBuiltinAt_.end() && known->second.d < cBuiltinAt_[string(kHeaders)].d) return builtin();
  if (v->src == cBuiltin_) return builtin();
  if (name.starts_with("sizeof_")) {
    Val r = CName(v, name.substr(7)), size = CName(v, "size_t");
    if (r.k != VK::Type) return {};
    r.k = VK::Value, r.t = size.t ? size.t : unknown_, r.constant = true, r.sym = {};
    return r;
  }
  CSide* c = CSideOf(v->src);
  if (!c || c->depth > 40 || Stop()) return {};
  if (auto it = c->seen.find(string(name)); it != c->seen.end()) return it->second;
  Level level(c->depth);
  cpp::Binder& b = *c->b;
  if (b.stopped && !b.Cancelled()) b.stopped = false;
  b.steps = 0;

  std::vector<cpp::DH> found;
  auto add = [&](cpp::DH d) {
    if (!b.IsOff(d) && std::find(found.begin(), found.end(), d) == found.end()) found.push_back(d);
  };
  auto starts = [&](cpp::DH d, sv word) { return cpp::Cut(b.Text(d.f), b.D(d).span.pos).starts_with(word); };
  auto isTagged = [&](const Decl& x) { return !x.body.len || x.nameSpan.pos < x.body.pos; };  // not typedef struct { } X
  // struct X, union X, enum X
  for (sv tag : {"struct_", "union_", "enum_"}) {
    if (!name.starts_with(tag)) continue;
    std::vector<cpp::DH> only;  // struct X;
    for (auto& m : b.InSpace(b.home, cpp::kGlobal, name.substr(tag.size()), false).v) {
      const Decl& x = b.D(m.d);
      if ((tag == "enum_") != (x.kind == DeclKind::Enum) || !(cpp::IsClassKind(x.kind) || x.kind == DeclKind::Enum) || !isTagged(x)) continue;
      if (const sv w = b.WordBefore(m.d.f, x.nameSpan.pos); w == "struct" || w == "union" || w == "enum")
        if (w != tag.substr(0, tag.size() - 1)) continue;
      if (x.body.len) add(m.d);
      else only.push_back(m.d);
    }
    if (found.empty() && !only.empty()) add(only[0]);
  }
  bool macro = false;
  if (found.empty()) {
    std::vector<cpp::DH> bodies, tags;
    for (auto& m : b.InSpace(b.home, cpp::kGlobal, name, false).v) {
      const Decl& x = b.D(m.d);
      if (cpp::IsClassKind(x.kind) || x.kind == DeclKind::Enum) {
        if (!x.body.len) continue;
        if (!isTagged(x)) add(m.d);
        else if (starts(m.d, "typedef")) tags.push_back(m.d);  // typedef struct X { } X
        continue;
      }
      if (x.kind != DeclKind::Function && x.kind != DeclKind::Variable && x.kind != DeclKind::TypeAlias && x.kind != DeclKind::EnumMember) continue;
      if ((x.kind == DeclKind::Function && x.body.len) || (x.kind == DeclKind::Variable && !(x.flags & F_NoBody))) bodies.push_back(m.d);
      add(m.d);
    }
    if (bodies.size() == 1) found = bodies;  // what is declared in front of it is the same thing
    if (found.empty())
      for (auto d : tags) add(d);
    if (found.empty()) {
      const std::vector<cpp::Mem> ms = b.Macro(b.home, name).v;
      for (auto& m : ms) add(m.d);
      macro = !found.empty();
    }
  }
  if (b.stopped) return {};
  auto own = [&](Src* s, Made& made) {
    s->noFull = true, s->c = std::move(made.c), s->c->side = c;
    if (!cPkg_) cPkg_ = &pkg_.emplace_back(), cPkg_->table = std::make_shared<Table>();
    s->pkg = cPkg_;
  };
  if (found.empty()) {
    for (const Given& g : c->given)
      if (g.name == name) {
        Src*& s = cSrc_["-D" + std::to_string(g.file) + ":" + std::to_string(g.at.pos) + ":" + g.name + "=" + g.value];
        if (!s) {
          auto made = Convert(*c).Macro(g);
          s = New(g.file, g.file == kNone ? wstring(L"cgo") : ws_.PathOf(g.file), made->u);
          own(s, *made);
        }
        return c->seen[string(name)] = ValOf({&s->stub, 1});
      }
    return c->seen[string(name)] = builtin();
  }

  std::vector<Sym> syms;
  Val alias;
  for (cpp::DH d : found) {
    if (syms.size() == 20) break;
    const Decl x = b.D(d);
    const FileId file = b.IdOf(d.f);
    string key = std::to_string(file) + ":" + std::to_string(x.nameSpan.pos) + ":" + string(name);
    if (macro) key += "#";
    Src*& s = cSrc_[key];
    if (!s) {
      Convert v2(*c);
      v2.pointer = ctx_.arch == "386" || ctx_.arch == "arm" || ctx_.arch == "mips" || ctx_.arch == "mipsle" ? 4 : 8, v2.windows = ctx_.os == "windows";
      if (known != cBuiltinAt_.end() && known->second.D().kind == DeclKind::TypeAlias) v2.fixed = ShowWritten(known->second.v, known->second.D().type, cBuiltin_);
      auto made = macro ? v2.Macro(d, name) : v2.Run(d, name);
      s = New(file, b.files[d.f].name, made->u);
      own(s, *made);
    }
    syms.push_back({&s->stub, 1});
    if (macro && found.size() == 1 && !syms[0].D().type) {  // #define X Y, #define X struct Y
      string to = s->c->text;
      for (sv tag : {"struct ", "union ", "enum "})
        if (to.starts_with(tag)) to[tag.size() - 1] = '_';
      if (!to.empty() && to != name && std::all_of(to.begin(), to.end(), Wordy)) alias = CName(v, to);
    }
  }
  Val r;
  if (alias.k != VK::None) {
    r = alias, r.sym = syms[0], r.many.clear();
  } else if (syms.size() > 1) {
    // Declared more than once: one thing, unless it is not the same everywhere.
    r = ValOf(syms[0]);
    bool same = true;
    if (!macro && r.k == VK::Type && r.t && r.t->k != TK::Unknown) c->seen[string(name)] = r;  // (typedef ULONG DWORD; typedef DWORD ULONG;)
    for (size_t i = 1; i < syms.size() && same; i++) {
      if (Alike(*syms[0].v->u, *syms[i].v->u) && syms[0].v->src->c->text == syms[i].v->src->c->text) continue;
      if (macro) same = false;
      if (!same) break;
      const Val o = ValOf(syms[i]);
      same = o.k == r.k && o.sym.D().kind == r.sym.D().kind && o.sym.D().kind != DeclKind::Struct && o.t && r.t && o.t->k != TK::Unknown && Identical(o.t, r.t);
    }
    if (!same) r = Many(std::move(syms));
  } else {
    r = ValOf(syms[0]);
  }
  return c->seen[string(name)] = r;
}

void Binder::CMembers(const View* v, const std::function<bool(Sym)>& put) {
  CBuiltin();
  CSide* c = CSideOf(v->src);
  std::unordered_set<string> had;
  auto add = [&](const string& name) {
    if (name.empty() || !had.insert(name).second) return true;
    const Val r = CName(v, name);
    return !r.sym || put(r.sym);
  };
  if (c) {
    cpp::Binder& b = *c->b;
    // the comment itself, then the headers that belong to the project
    std::vector<uint32_t> files{b.home};
    for (auto& [path, t] : b.ReachOf(b.home).files)
      if (t->own || IEq(PathParent(t->path), c->go->dir)) files.push_back(b.FileOf(path));
    for (uint32_t f : files) {
      const cpp::Info* i = b.Stub(f);
      if (!i) continue;
      for (DeclId d = 0; d < i->u->decls.size() && !Stop(); d++) {
        const Decl& x = i->u->decls[d];
        if (!x.name || cpp::ScopeOf(*i->u, d) != cpp::Info::kFile || x.flags & F_Local || b.IsOff({f, d})) continue;
        string n(i->u->atoms[x.name]);
        if (cpp::IsClassKind(x.kind) || x.kind == DeclKind::Enum) {
          const sv w = b.WordBefore(f, x.nameSpan.pos);
          if (w == "struct" || w == "union" || w == "enum") {
            if (cpp::Cut(b.Text(f), x.span.pos).starts_with("typedef") && !add(n)) return;
            n = string(w) + "_" + n;
          }
        } else if (x.kind == DeclKind::Macro) {
          if (x.nameSpan.end() < b.Text(f).size() && b.Text(f)[x.nameSpan.end()] == '(') continue;
          if (!x.body.len) continue;  // (a guard)
        } else if (x.kind != DeclKind::Function && x.kind != DeclKind::Variable && x.kind != DeclKind::TypeAlias && x.kind != DeclKind::EnumMember) {
          continue;
        }
        if (!add(n)) return;
      }
    }
    for (auto& g : c->given)
      if (!add(g.name)) return;
  }
  for (DeclId d = 1; d < cBuiltin_->stub.u->decls.size(); d++)
    if (cBuiltin_->stub.u->decls[d].parent == 0 && !add(string(cBuiltin_->stub.u->Str(cBuiltin_->stub.u->decls[d].name)))) return;
}

void DropCgo() {
  std::vector<Kept> old;
  std::lock_guard l(g_mu);
  old.swap(g_kept);
  DropPkgConfig();
}

}  // namespace lang::go
