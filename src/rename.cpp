// Rename by meaning: what a name stands for and every place that has to change with it (rename.h). All of this runs on
// a worker, on one state of the workspace; the languages' own rules about names are here, the resolvers only say what
// refers to what.
#include "rename.h"

#include "files.h"
#include "lang/core/index.h"
#include "lang/java/lombok.h"
#include "lang/rust/flags.h"
#include "lang/service.h"
#include "symbols.h"
#include "textio.h"

namespace renaming {
namespace {
using namespace lang;
using sv = std::string_view;

enum class Tongue { CS, TS, CPP, PY, GO, JAVA, RS };
Tongue TongueOf(const Frontend* f) {
  if (f == CSharpFrontend()) return Tongue::CS;
  if (f == CppFrontend()) return Tongue::CPP;
  if (f == PythonFrontend()) return Tongue::PY;
  if (f == GoFrontend()) return Tongue::GO;
  if (f == JavaFrontend()) return Tongue::JAVA;
  if (f == RustFrontend()) return Tongue::RS;
  return Tongue::TS;
}

bool WordByte(char c) { return isalnum((unsigned char)c) || c == '_' || c == '$' || (unsigned char)c >= 0x80; }
bool IsType(DeclKind k) { return k == DeclKind::Class || k == DeclKind::Struct || k == DeclKind::Interface || k == DeclKind::Enum || k == DeclKind::TypeAlias || k == DeclKind::Delegate; }
bool IsMaker(DeclKind k) { return k == DeclKind::Constructor || k == DeclKind::Destructor; }
bool IsMember(DeclKind k) { return k == DeclKind::Property || k == DeclKind::Field || k == DeclKind::Method || k == DeclKind::EnumMember || k == DeclKind::Event || k == DeclKind::Indexer; }
bool InFunction(const Decl& d) { return d.flags & F_Local || d.kind == DeclKind::Local || d.kind == DeclKind::Param || d.kind == DeclKind::TypeParam || d.kind == DeclKind::Label; }

// The identifier inside of a token: without quotes, ~ of a destructor, @ of C#, r# of Rust.
Span Bare(sv t, Span s) {
  if (s.end() > t.size()) return {};
  if (s.len >= 2 && (t[s.pos] == '"' || t[s.pos] == '\'' || t[s.pos] == '`') && t[s.end() - 1] == t[s.pos]) s.pos++, s.len -= 2;
  if (s.len > 1 && t[s.pos] == '~') {
    s.pos++, s.len--;
    while (s.len && (unsigned char)t[s.pos] <= ' ') s.pos++, s.len--;
  }
  if (s.len > 1 && t[s.pos] == '@') s.pos++, s.len--;
  if (s.len > 2 && t.substr(s.pos, 2) == "r#") s.pos += 2, s.len -= 2;
  return s;
}

wstring KindText(DeclKind k, uint32_t flags) {
  switch (k) {
    case DeclKind::Param: return L"参数";
    case DeclKind::Local: return L"局部变量";
    case DeclKind::TypeParam: return L"类型参数";
    case DeclKind::Label: return L"标签";
    case DeclKind::Namespace: return L"命名空间";
    default: return sym::KindName(index::SymKind(k, flags));
  }
}

// ---------------------------------------------------------------- comments and strings
struct Zone {
  uint32_t pos, end;
  bool comment;
};
// Close enough to tell a word in code from one in a comment or a string; nothing is changed because of it.
std::vector<Zone> Zones(Tongue l, sv t) {
  std::vector<Zone> v;
  const size_t n = t.size();
  auto starts = [&](size_t i, sv s) { return t.substr(i, s.size()) == s; };
  auto add = [&](size_t a, size_t b, bool comment) { v.push_back({(uint32_t)a, (uint32_t)std::min(b, n), comment}); };
  auto until = [&](size_t from, sv end) {
    const size_t e = t.find(end, from);
    return e == t.npos ? n : e + end.size();
  };
  auto quoted = [&](size_t i, bool lines) {  // from the opening quote; ends at the line's end unless `lines`
    const char q = t[i++];
    for (; i < n && t[i] != q; i++) {
      if (t[i] == '\\') i++;
      else if (t[i] == '\n' && !lines) return i;
    }
    return std::min(n, i + 1);
  };
  for (size_t i = 0; i < n;) {
    const char c = t[i];
    size_t e = i + 1;
    if (l == Tongue::PY) {
      if (c == '#') add(i, e = std::min(t.find('\n', i), n), true);
      else if (starts(i, "\"\"\"") || starts(i, "'''")) add(i, e = until(i + 3, t.substr(i, 3)), false);
      else if (c == '"' || c == '\'') add(i, e = quoted(i, false), false);
      i = e;
      continue;
    }
    const char before = i ? t[i - 1] : 0;
    if (starts(i, "//")) {
      add(i, e = std::min(t.find('\n', i), n), true);
    } else if (starts(i, "/*")) {
      add(i, e = until(i + 2, "*/"), true);
    } else if (c == '"') {
      if ((l == Tongue::CS || l == Tongue::JAVA) && starts(i, "\"\"\"")) {
        size_t q = i;
        while (q < n && t[q] == '"') q++;
        e = until(q, string(q - i, '"'));
      } else if (l == Tongue::CS && (before == '@' || (before == '$' && i > 1 && t[i - 2] == '@'))) {
        for (e = i + 1; e < n; e++)
          if (t[e] == '"') {
            if (e + 1 < n && t[e + 1] == '"') e++;
            else break;
          }
        e++;
      } else if (l == Tongue::CPP && before == 'R') {
        const size_t p = t.find('(', i);
        e = p == t.npos ? n : until(p, ")" + string(t.substr(i + 1, p - i - 1)) + "\"");
      } else if (l == Tongue::RS) {
        size_t h = i;
        while (h && t[h - 1] == '#') h--;
        e = h && t[h - 1] == 'r' ? until(i + 1, "\"" + string(i - h, '#')) : quoted(i, true);
      } else {
        e = quoted(i, false);
      }
      add(i, e, false);
    } else if (c == '`' && (l == Tongue::TS || l == Tongue::GO)) {
      add(i, e = l == Tongue::GO ? until(i + 1, "`") : quoted(i, true), false);
    } else if (c == '\'') {
      const bool lifetime = l == Tongue::RS && !(i + 1 < n && t[i + 1] == '\\') && !(i + 2 < n && (t[i + 2] == '\'' || (unsigned char)t[i + 1] >= 0x80));
      const bool digits = l == Tongue::CPP && isalnum((unsigned char)before);
      if (!lifetime && !digits) add(i, e = quoted(i, false), false);
    }
    i = e;
  }
  return v;
}

// ---------------------------------------------------------------- the engine
struct Src {
  FileId id = kNone;
  wstring path;
  Parsed p;
  std::vector<uint32_t> starts;
  std::unordered_multimap<uint32_t, DeclId> decls;  // by the place of their name
  const Unit& U() const { return *p.unit; }
  sv T() const { return *p.text; }
  sv At(Span s) const { return T().substr(s.pos, s.len); }
  int Line(uint32_t pos) const { return (int)(std::upper_bound(starts.begin(), starts.end(), pos) - starts.begin()); }  // 1-based
  const Ref* RefAt(uint32_t pos) const {  // on it or right behind it
    auto& r = U().refs;
    auto it = std::upper_bound(r.begin(), r.end(), pos, [](uint32_t x, const Ref& y) { return x < y.span.pos; });
    if (it == r.begin()) return nullptr;
    --it;
    return pos <= it->span.end() ? &*it : nullptr;
  }
  const Ref* RefFrom(uint32_t pos) const {  // the one that has this place in it
    const Ref* r = RefAt(pos);
    return r && r->span.has(pos) ? r : nullptr;
  }
};
using SrcP = std::shared_ptr<const Src>;

struct Seed {
  FileId f = kNone;
  uint32_t pos = 0;
  DeclKind kind = DeclKind::Variable;
  uint32_t flags = 0;
  string label;
};

struct Occ {
  Span at;             // the name
  bool decl = false;
  Mark mark = Mark::Sure;
  wstring note;
  bool prop = false;   // Rust, S { a } as a pattern: found as a use of the field
  string to;           // what it becomes, when that is not the new name (Java: getName() of a field)
};

class Engine {
 public:
  Engine(const Semantics& sema, const index::IndexWorkspace& ws, const Query& q)
      : sema_(sema), ws_(ws), q_(q), fe_(ws.FrontendOf(q.file)), l_(TongueOf(fe_)) {}

  Subject s;

  // ---------------------------------------------------------------- what the caret is on
  void Look() {
    SrcP d = Load(q_.file);
    const Ref* r = d ? d->RefAt(q_.pos) : nullptr;
    Ref inside;  // Rust: a name in a macro is no Ref, but the resolver knows what it is where the macro is called
    const auto in = [&](uint32_t p) { return InMacro(*d, p) || Given(*d, q_.file, p); };
    if (!r && d && l_ == Tongue::RS)
      if (const uint32_t p = in(q_.pos) ? q_.pos : q_.pos ? q_.pos - 1 : 0; in(p)) {
        uint32_t a = p, b = p;
        while (a && WordByte(d->T()[a - 1])) a--;
        while (b < d->T().size() && WordByte(d->T()[b])) b++;
        if (a < b && d->T()[a] == '$') return Refuse(L"'" + Widen(d->T().substr(a, b - a)) + L"' 是宏的参数，代表调用时写的名称。请在宏的调用处重命名");
        inside.kind = RefKind::Type, inside.span = {a, b - a}, r = &inside;
      }
    if (!r) return Refuse(L"光标处没有可以重命名的名称");
    const Unit& u = d->U();
    at_ = Bare(d->T(), r->span);
    const sv raw = d->At(r->span);
    if (r->kind == RefKind::Import && !raw.empty() && (raw[0] == '"' || raw[0] == '\'' || raw[0] == '<' || raw.find('/') != raw.npos))
      return Refuse(L"这里是模块或文件的路径，不能作为符号重命名");
    if (const sv t = d->At(at_); t.find('.') != t.npos) {  // using static A.B.C
      const uint32_t p = std::clamp(q_.pos, at_.pos, at_.end());
      uint32_t a = p, b = p;
      while (a > at_.pos && WordByte(d->T()[a - 1])) a--;
      while (b < at_.end() && WordByte(d->T()[b])) b++;
      at_ = {a, b - a};
    }
    word_ = d->At(at_);
    if (word_.empty() || !(WordByte(word_[0]) || word_[0] == '#')) return Refuse(L"光标处没有可以重命名的名称");
    if (word_.size() > 4 && l_ == Tongue::PY && word_.starts_with("__") && word_.ends_with("__")) return Refuse(L"'" + Widen(word_) + L"' 是 Python 规定的名称，不能重命名");

    if (l_ == Tongue::GO && Cgo(*d)) return Refuse(L"'C." + Widen(word_) + L"' 是 C 代码中的名称，请在 C 代码中修改");
    std::vector<Target> all = Defs(q_.file, at_.pos);
    if (Alias(*d, *r, all)) return;
    if (l_ == Tongue::JAVA && !Generated(all)) return;
    wstring lib;
    std::vector<Target> own, places;
    const bool brief = Brief(*d, *r);
    for (Target& t : all) {
      if (t.file == kNone || Foreign(t.file)) lib = Widen(t.label.empty() ? word_ : t.label.substr(0, t.label.find('(')));
      else if (t.name.len == 0) places.push_back(std::move(t));
      else own.push_back(std::move(t));
    }
    if (!lib.empty()) return Refuse(L"'" + Cut(lib) + L"' 在库或工作区之外声明，不能重命名");
    if (l_ == Tongue::GO)
      for (Target& t : own)
        if (InC(t)) return Refuse(L"'" + Widen(word_) + L"' 在 C 代码中声明（" + Rel(t.file) + L"），请在 C 代码中修改");
    if (own.empty() && !places.empty()) {
      const DeclKind k = places[0].kind;
      if (l_ == Tongue::RS && k != DeclKind::Namespace) return Refuse(ByMacro());
      return Refuse(k == DeclKind::Namespace ? L"'" + Widen(word_) + L"' 是一个文件或模块，请在资源管理器中重命名文件" : L"此处不能重命名");
    }
    if (r->kind == RefKind::Decl) {
      const Decl& x = u.decls[r->id];
      if (own.empty() || x.kind == DeclKind::Local || x.kind == DeclKind::Param || brief) {
        // (a name bound by { a } leads to the property it takes: here the variable is meant)
        own.clear();
        Target t;
        t.file = q_.file, t.name = at_, t.kind = x.kind, t.flags = x.flags, t.label = word_;
        own.push_back(std::move(t));
        only_ = brief;
      }
    } else if (brief) {  // { a } as a value: the variable
      std::vector<Target> v;
      for (auto& t : own)
        if (!IsMember(t.kind)) v.push_back(t);
      if (!v.empty()) own = std::move(v);
    }
    if (own.empty()) {
      if (r == &inside) return Refuse(L"宏里的名称，不能从这里确定它指什么。请在使用它的地方重命名");
      if (Predeclared(word_)) return Refuse(L"'" + Widen(word_) + L"' 是语言内置的名称，不能重命名");
      if (r->kind == RefKind::Import) return Refuse(L"找不到 '" + Widen(word_) + L"' 的声明，不能重命名");
      s.unknown = true, s.name = word_, s.what = L"'" + Widen(word_) + L"'";
      return;
    }
    // Constructors go by the name of their type.
    bool ok = false;
    string other;
    for (Target& t : own) {
      SrcP f = Load(t.file);
      if (!f) continue;
      Seed x{t.file, Bare(f->T(), t.name).pos, t.kind, t.flags, t.label};
      if (IsMaker(t.kind) || (l_ == Tongue::PY && word_ != f->At(t.name) && f->At(t.name).starts_with("__"))) {
        const Decl* c = nullptr;
        for (auto [a, b] = f->decls.equal_range(t.name.pos); a != b; ++a) {
          const Decl& y = f->U().decls[a->second];
          if (IsType(y.kind)) c = &y;  // class C(int x)
          else if (y.kind == t.kind && y.parent != kNone && !c) {
            DeclId p = y.parent;
            while (p != kNone && !IsType(f->U().decls[p].kind)) p = f->U().decls[p].parent;
            if (p != kNone) c = &f->U().decls[p];
          }
        }
        if (!c || !c->nameSpan.len) continue;
        x.pos = Bare(f->T(), c->nameSpan).pos, x.kind = c->kind, x.flags = c->flags;
      }
      const string n(NameAt(*f, x.pos));
      const bool same = n == word_ || (l_ == Tongue::CS && n == word_ + "Attribute");
      if (!same) {
        other = n;
        continue;
      }
      ok = true;
      s.name = n;
      if (std::none_of(seeds_.begin(), seeds_.end(), [&](const Seed& y) { return y.f == x.f && y.pos == x.pos; })) seeds_.push_back(x);
    }
    if (!ok) {
      if (l_ == Tongue::RS && !other.empty() && !GivenBy(word_)) return Refuse(ByMacro());
      if (!other.empty() && word_[0] != '#' && (l_ == Tongue::TS || l_ == Tongue::RS || l_ == Tongue::PY) && !Reserved(word_)) {  // the name an export gives it
        s.alias = s.wide = true, s.name = word_, s.what = L"导出的别名 '" + Widen(word_) + L"'";
        for (Target& t : own) seeds_.push_back({t.file, t.name.pos, t.kind, t.flags, t.label});
        return;
      }
      return Refuse(L"'" + Widen(word_) + L"' 不是可以重命名的名称");
    }
    // Go: a type put into a struct is a field of its name; the type is what is renamed
    if (l_ == Tongue::GO && seeds_[0].kind == DeclKind::Field && seeds_[0].flags & F_Implicit) {
      std::vector<Target> t = Defs(seeds_[0].f, seeds_[0].pos);
      if (t.empty() || t[0].file == kNone || Foreign(t[0].file) || t[0].name.len == 0) return Refuse(L"嵌入字段 '" + Widen(word_) + L"' 的名称来自库里的类型，不能重命名");
      seeds_ = {{t[0].file, t[0].name.pos, t[0].kind, t[0].flags, t[0].label}};
    }
    const bool part = l_ == Tongue::JAVA && Component();
    const Seed& a = seeds_[0];
    kind_ = a.kind;
    if (kind_ == DeclKind::Namespace && l_ != Tongue::CPP && l_ != Tongue::CS && l_ != Tongue::TS)
      return Refuse(l_ == Tongue::RS ? L"模块的名称对应文件，不能在这里重命名" : L"包的名称对应文件夹，不能在这里重命名");
    s.local = std::all_of(seeds_.begin(), seeds_.end(), [&](const Seed& x) {
      Decl k;
      k.kind = x.kind, k.flags = x.flags;
      return InFunction(k);
    });
    s.wide = s.local && kind_ == DeclKind::Param && (l_ == Tongue::CS || l_ == Tongue::PY);
    if (s.wide)
      if (SrcP f = Load(a.f))
        if (const Decl* x = DeclAt(*f, a.pos); x && x->parent != kNone) {
          const Decl* y = &f->U().decls[x->parent];
          if (IsMaker(y->kind) || f->U().Str(y->name) == "__init__") y = y->parent == kNone ? y : &f->U().decls[y->parent];
          called_ = f->U().Str(y->name);
          s.wide = !called_.empty() && !(y->flags & F_Local);
        }
    if (l_ == Tongue::JAVA && kind_ == DeclKind::Param)
      if (SrcP f = Load(a.f))
        for (auto& x : f->U().decls) s.built |= IsMade(x) && x.nameSpan.pos == a.pos;
    s.wide |= s.built;
    s.family = !s.local && IsMember(kind_) && kind_ != DeclKind::EnumMember && !(l_ == Tongue::GO && kind_ != DeclKind::Method);
    s.what = (part ? L"记录组件" : KindText(kind_, a.flags)) + L" ";
    if (SrcP f = Load(a.f); f && !s.local)
      if (const Decl* x = DeclAt(*f, a.pos))
        for (DeclId p = x->parent; p != kNone; p = f->U().decls[p].parent)
          if (IsType(f->U().decls[p].kind) && f->U().decls[p].name) {
            s.what += Widen(f->U().Str(f->U().decls[p].name)) + L".";
            break;
          }
    s.what += Widen(s.name);
    if (!s.word.empty()) s.what += L"（" + Widen(s.word) + L" 由 Lombok 从它生成）";
    // An anonymous type's member that has no name of its own: new { order.Id }
    if (l_ == Tongue::CS)
      if (SrcP f = Load(a.f); f && AnonymousAt(*f, a.pos) && r->span.pos != a.pos)
        if (DeclAt(*f, a.pos) == nullptr) return Refuse(L"匿名对象的成员 '" + Widen(word_) + L"' 没有单独写出名称，请先写成 名称 = 值 的形式");
  }

  // ---------------------------------------------------------------- everything that changes with it
  void Find(const string& name, Plan& p) {
    const uint64_t t0 = NowMs();
    deadline_ = t0 + 20000;
    new_ = name;
    Look();
    p.oldName = Widen(s.name), p.newName = Widen(name), p.what = s.what, p.unknown = s.unknown;
    if (!s.unknown && !s.alias && IsType(kind_) && NoType(new_)) Refuse(L"'" + Widen(new_) + L"' 在这种语言中有特殊含义，不能用作类型的名称");
    if (!Refused(p)) {
      if (l_ == Tongue::JAVA && !s.unknown) Lombok();
      if (s.alias) Aliases();
      else if (!s.unknown) Closure();
      if (!Refused(p) && !Stopped()) {
        if (!s.alias) {
          if (!s.unknown) Odd();
          Makers();
          if (l_ == Tongue::RS && kind_ == DeclKind::Field) RustPatterns();
          Ambiguous();
          Scan();
          if (!made_.empty()) Made();
          if (l_ == Tongue::CPP || l_ == Tongue::GO) Across();
          if (l_ == Tongue::RS && !s.local) Joined();
          if (!s.local) Unindexed();
        }
        Conflicts();
        if (Late()) Warn(L"查找用时过长，没有逐处检查新名称是否会与别的名称混淆");
        Build(p);
        Move(p);
        Refused(p);
      }
    }
    if (!warnings_.empty()) p.warnings = warnings_;
    p.simple = p.refuse.empty() && !p.unknown && p.warnings.empty() && p.moveFrom.empty() && p.files.size() == 1 && IEq(p.files[0].path, ws_.PathOf(q_.file)) &&
               p.files[0].blocked.empty() &&
               std::all_of(p.files[0].places.begin(), p.files[0].places.end(), [](const Place& x) { return x.mark == Mark::Text || (x.mark == Mark::Sure && x.note.empty()); });
    p.ms = (int)(NowMs() - t0);
  }

 private:
  const Semantics& sema_;
  const index::IndexWorkspace& ws_;
  Query q_;
  const Frontend* fe_;
  Tongue l_;
  std::vector<std::pair<FileId, SrcP>> cache_;
  Span at_;              // the name under the caret
  string word_, new_;
  std::vector<Seed> seeds_;
  string called_;        // a parameter: what a call that names it calls
  bool only_ = false;    // the seed is a variable bound by { a }: its property is not meant
  DeclKind kind_ = DeclKind::Variable;
  std::map<FileId, std::map<uint32_t, Occ>> occ_;
  std::set<std::pair<FileId, uint32_t>> embedded_;  // Go
  std::vector<wstring> warnings_;
  // Java: what Lombok makes from the field, and what it is called then (empty: not made any more). false: a getter
  // (2: a constant of @FieldNameConstants, not a method)
  std::map<std::pair<string, int>, string> made_;
  using MadeAs = std::map<std::pair<string, int>, string>::const_iterator;
  bool shadow_ = false;            // Java: something Lombok made implements what is renamed
  struct Other {
    FileId f;
    Span at;
    bool decl;
  };
  std::vector<Other> odd_;         // given by the resolver, but written in another way
  int members_ = -1;     // a member is among what is renamed (-1: not looked at)
  uint64_t deadline_ = 0;
  std::unordered_map<FileId, bool> foreign_;

  bool Stopped() const { return q_.cancel && q_.cancel->load(std::memory_order_relaxed); }
  void Refuse(wstring why) {
    if (s.refuse.empty()) s.refuse = std::move(why);
  }
  bool Refused(Plan& p) {
    p.refuse = s.refuse;
    return !p.refuse.empty();
  }
  void Warn(wstring w) {
    if (std::find(warnings_.begin(), warnings_.end(), w) == warnings_.end()) warnings_.push_back(std::move(w));
  }
  static wstring Cut(const wstring& w, size_t n = 80) { return w.size() > n ? w.substr(0, n) + L"…" : w; }
  wstring Rel(FileId f) const {
    const wstring p = ws_.PathOf(f);
    return !ws_.Root().empty() && PathUnder(p, ws_.Root()) ? PathRel(p, ws_.Root()) : PathName(p);
  }

  SrcP Load(FileId f) {
    for (size_t i = 0; i < cache_.size(); i++)
      if (cache_[i].first == f) {
        if (i) std::rotate(cache_.begin(), cache_.begin() + i, cache_.begin() + i + 1);
        return cache_[0].second;
      }
    std::shared_ptr<Src> d;
    if (Parsed p = f == kNone || ws_.PathOf(f).empty() ? Parsed() : ws_.Bodies(f)) {
      d = std::make_shared<Src>();
      d->id = f, d->path = ws_.PathOf(f), d->p = std::move(p);
      d->starts.push_back(0);
      const sv t = d->T();
      for (size_t i = 0; i < t.size(); i++)
        if (t[i] == '\n') d->starts.push_back((uint32_t)i + 1);
      for (DeclId i = 0; i < d->U().decls.size(); i++)
        if (d->U().decls[i].nameSpan.len && !IsMade(d->U().decls[i])) d->decls.emplace(d->U().decls[i].nameSpan.pos, i);
    }
    cache_.insert(cache_.begin(), {f, d});
    if (cache_.size() > 6) cache_.pop_back();
    return d;
  }

  std::vector<Target> Defs(FileId f, uint32_t pos) {
    Query k = q_;
    k.file = f, k.pos = pos;
    std::vector<Target> out;
    sema_.Definition(k, out);
    return out;
  }

  // Java: a component of a record, its accessor and the parameter of its constructor have one name, also when these are
  // written out. The seeds are all of them then.
  bool Component() {
    std::vector<Seed> all;
    if (seeds_.size() == 1) all = Parts(seeds_[0]);
    if (all.empty()) return false;
    seeds_ = std::move(all);
    return joint_ = true;
  }
  std::vector<Seed> Parts(const Seed& x) {
    SrcP f = l_ == Tongue::JAVA && (x.kind == DeclKind::Param || x.kind == DeclKind::Method || x.kind == DeclKind::Field) ? Load(x.f) : nullptr;
    if (!f) return {};
    const auto& v = f->U().decls;
    const auto part = [&](const Decl& d) {  // of the header
      return d.kind == DeclKind::Param && d.parent != kNone && v[d.parent].kind == DeclKind::Constructor && v[d.parent].flags & F_Implicit && v[d.parent].parent != kNone && v[v[d.parent].parent].flags & F_Record;
    };
    const auto params = [&](DeclId of) {
      std::vector<const Decl*> p;
      for (auto& d : v)
        if (d.kind == DeclKind::Param && d.parent == of) p.push_back(&d);
      return p;
    };
    for (DeclId i = 0; i < v.size(); i++) {
      const Decl& d = v[i];
      if (!part(d) || f->U().Str(d.name) != s.name) continue;
      const DeclId type = v[d.parent].parent;
      const std::vector<const Decl*> header = params(d.parent);
      std::vector<Seed> all{{x.f, d.nameSpan.pos, DeclKind::Method, 0, x.label}};
      for (DeclId k = 0; k < v.size(); k++) {
        const Decl& m = v[k];
        if (m.parent != type || m.flags & (F_Implicit | F_Static) || !m.nameSpan.len) continue;
        if (m.kind == DeclKind::Method && m.name == d.name && params(k).empty()) all.push_back({x.f, m.nameSpan.pos, m.kind, m.flags & ~F_Override, x.label});
        if (m.kind != DeclKind::Constructor) continue;
        const std::vector<const Decl*> own = params(k);  // the canonical one has the names of the header
        if (own.size() == header.size() && std::equal(own.begin(), own.end(), header.begin(), [](const Decl* a, const Decl* b) { return a->name == b->name; }))
          for (auto* y : own)
            if (y->name == d.name && y->nameSpan.len && y->nameSpan.pos != d.nameSpan.pos) all.push_back({x.f, y->nameSpan.pos, y->kind, y->flags, x.label});
      }
      if (std::any_of(all.begin(), all.end(), [&](const Seed& y) { return y.pos == x.pos; })) return all;
    }
    return {};
  }
  // What the accessor nobody wrote implements: a call of it knows, else the methods of this name are asked.
  void Accessed(const Seed& x, std::vector<Target>& out) {
    const std::vector<Seed> all = Parts(x);
    if (all.empty() || all[0].pos != x.pos || std::any_of(all.begin(), all.end(), [&](const Seed& y) { return y.pos != x.pos && y.kind == DeclKind::Method; })) return;
    Query k = q_;
    for (auto& [f, m] : occ_)
      for (auto& [pos, o] : m) {
        SrcP d = o.decl ? nullptr : Load(f);
        if (!d) continue;
        size_t e = d->T().find_first_not_of(" \t\r\n", o.at.end());
        if (e == sv::npos || d->T()[e] != '(' || (e = d->T().find_first_not_of(" \t\r\n", e + 1)) == sv::npos || d->T()[e] != ')') continue;
        const std::vector<Target> t = Defs(f, pos);
        if (t.size() != 1 || t[0].file != x.f || t[0].name.pos != x.pos) continue;
        k.file = f, k.pos = pos;
        return sema_.Implementations(k, true, out);
      }
    std::vector<DeclRef> v;
    ws_.DeclsNamed(s.name, fe_, v, 400);
    for (auto& r : v) {
      auto u = ws_.Stub(r.file);
      if (!u || r.decl >= u->decls.size()) continue;
      const Decl& m = u->decls[r.decl];
      if (m.kind != DeclKind::Method || m.flags & (F_Implicit | F_Static)) continue;
      if (Stopped() || Late()) return;
      k.file = r.file, k.pos = m.nameSpan.pos;
      std::vector<Target> t;
      sema_.Implementations(k, false, t);
      if (std::none_of(t.begin(), t.end(), [&](const Target& y) { return y.file == x.f && y.name.pos == x.pos; })) continue;
      Target y;
      y.file = r.file, y.name = m.nameSpan, y.kind = m.kind, y.flags = m.flags;
      y.label = (m.parent == kNone ? string() : string(u->Str(u->decls[m.parent].name)) + ".") + s.name;
      out.push_back(std::move(y));
    }
  }
  bool joint_ = false;

  // ---------------------------------------------------------------- Java: what Lombok makes
  static bool Both(uint32_t flags) { return (flags & (F_Implicit | F_Generator)) == (F_Implicit | F_Generator); }
  bool IsMade(const Decl& d) const { return l_ == Tongue::JAVA && Both(d.flags); }
  // getName() stands for the field it is made from. False: refused.
  bool Generated(std::vector<Target>& all) {
    for (Target& t : all) {
      if (!Both(t.flags) || t.file == kNone || Foreign(t.file)) continue;
      SrcP f = Load(t.file);
      const Decl* x = f ? DeclAt(*f, t.name.pos) : nullptr;
      if (!x || !(x->kind == DeclKind::Field || x->kind == DeclKind::Param)) return Refuse(L"'" + Widen(word_) + L"' 由 Lombok 生成，代码中没有写出它，不能重命名"), false;
      const string name(f->U().Str(x->name));
      if (name != word_) s.word = word_ + (t.kind == DeclKind::Method ? "()" : ""), word_ = name;
      t.kind = x->kind, t.flags = x->flags;
      if (t.label.empty()) t.label = name;
    }
    return true;
  }
  void Lombok() {
    if (seeds_.empty() || !(kind_ == DeclKind::Field || kind_ == DeclKind::Param || kind_ == DeclKind::Method)) return;
    for (const Seed& x : seeds_) {
      SrcP f = Load(x.f);
      if (!f || !java::HasLombok(f->U())) continue;
      const java::LombokRename r = java::LombokIf(*f->p.text, f->path, {x.pos, (uint32_t)NameAt(*f, x.pos).size()}, new_, q_.cancel);
      for (auto& m : r.made)
        made_[{m.name, m.constant ? 2 : !m.getter}] = m.to;
      for (Span t : r.texts) Put(x.f, t, false);
    }
  }
  // What the name at a place stands for when it is one of these: a method, so something is given to it or it is `::name`.
  MadeAs AsMade(const Src& d, Span at) const {
    if (made_.empty()) return made_.end();
    const sv t = d.T();
    size_t e = at.end();
    auto skip = [&] {
      while (e < t.size() && (unsigned char)t[e] <= ' ') e++;
      return e < t.size() ? t[e] : 0;
    };
    const bool call = skip() == '(';
    if (!call) {
      size_t b = at.pos;
      while (b && (unsigned char)t[b - 1] <= ' ') b--;
      if (b < 2 || t.substr(b - 2, 2) != "::") return made_.find({string(d.At(at)), 2});
    }
    const bool given = call && (e++, skip() != ')');
    const string name(d.At(at));
    if (auto i = made_.find({name, given}); i != made_.end()) return i;
    return made_.find({name, !given});
  }
  // The uses of what is made from it that the resolver is not sure about (of a parameter: all of them), what is not
  // made any more, and what these methods implemented.
  void Made() {
    for (auto i = made_.cbegin(); i != made_.cend(); ++i) {
      const string &name = i->first.first, &to = i->second;
      if (name == to) continue;
      const wstring call = Widen(name) + (i->first.second > 1 ? L"" : i->first.second ? L"(…)" : L"()");
      if (name != s.name || s.local)
        for (FileId f : Mentioning(name)) {
          SrcP d = Load(f);
          if (!d || Stopped()) continue;
          for (const Ref& r : d->U().refs) {
            if (r.kind != RefKind::Expr || d->At(r.span) != name || Has(f, r.span.pos) || AsMade(*d, r.span) != i) continue;
            if (Late()) return Warn(L"还有 " + call + L" 的调用没有检查：名称太常见，请自行搜索确认");
            const std::vector<Target> t = Defs(f, r.span.pos);
            bool ours = false;
            for (auto& x : t) ours |= x.file != kNone && Has(x.file, x.name.pos) && Both(x.flags);
            if (ours) Put(f, r.span, false, s.local && t.size() == 1 ? Mark::Sure : Mark::Unsure, s.local && t.size() == 1 ? L"" : L"可能是，不能确定");
            else if (t.empty() && d->U().exprs[r.id].kind == ExprKind::Member) Put(f, r.span, false, Mark::Unsure, L"无法解析");
          }
        }
      if (to.empty()) {
        int n = 0;
        wstring at;
        for (auto& o : odd_)
          if (SrcP d = Load(o.f); d && AsMade(*d, o.at) == i && !n++) at = Format(L"%s 第 %d 行", Rel(o.f).c_str(), d->Line(o.at.pos));
        Warn(n ? Format(L"字段改名后 Lombok 不再生成 %s：%d 处用到它的地方不会修改（%s%s）", call.c_str(), n, at.c_str(), n > 1 ? L" 等" : L"") : L"字段改名后 Lombok 不再生成 " + call);
      }
      if (name != s.name && i->first.second < 2) Implemented(name);
    }
  }
  void Implemented(const string& name) {
    const auto warn = [&](const string& label) { Warn(L"Lombok 生成的 " + Widen(name) + L"() 实现或重写了 " + Cut(Widen(label)) + L"：字段改名后不再是这样"); };
    // a use of it leads to what is in a library
    for (auto& [f, m] : occ_)
      for (auto& [pos, o] : m) {
        SrcP d = o.to.empty() || o.mark != Mark::Sure ? nullptr : Load(f);
        if (!d || d->At(o.at) != name) continue;
        Query k = q_;
        k.file = f, k.pos = pos;
        std::vector<Target> v;
        sema_.Implementations(k, true, v);
        for (auto& t : v)
          if (t.file == kNone || Foreign(t.file) || !Has(t.file, t.name.pos)) return warn(t.label);
        if (!o.decl) goto known;
      }
  known:
    std::vector<DeclRef> v;
    ws_.DeclsNamed(name, fe_, v, 400);
    int n = 0;
    for (auto& r : v) {
      auto u = ws_.Stub(r.file);
      if (!u || r.decl >= u->decls.size() || Foreign(r.file)) continue;
      const Decl& x = u->decls[r.decl];
      if (x.kind != DeclKind::Method || IsMade(x) || Has(r.file, x.nameSpan.pos)) continue;
      if (Stopped() || Late() || ++n > 60) return;
      Query k = q_;
      k.file = r.file, k.pos = x.nameSpan.pos;
      std::vector<Target> t;
      sema_.Implementations(k, false, t);
      for (auto& y : t)
        if (y.file != kNone && Both(y.flags) && Has(y.file, y.name.pos)) return warn(string(x.parent == kNone ? "" : string(u->Str(u->decls[x.parent].name)) + ".") + name);
    }
  }

  // ---------------------------------------------------------------- Go and C
  static bool UsesC(const Unit& u) {
    return std::any_of(u.imports.begin(), u.imports.end(), [&](const Import& m) { return u.Str(m.module) == "C"; });
  }
  bool Cgo(const Src& d) const {  // C.name
    if (!UsesC(d.U())) return false;
    if (word_ == "C") return true;
    const sv t = d.T().substr(0, at_.pos);
    return t.size() > 1 && t.ends_with("C.") && (t.size() == 2 || !(WordByte(t[t.size() - 3]) || t[t.size() - 3] == '.'));
  }
  bool InC(const Target& t) {  // in a header, or in the comment in front of import "C"
    if (ws_.FrontendOf(t.file) != fe_) return true;
    SrcP f = Load(t.file);
    if (!f || !UsesC(f->U()) || f->RefFrom(t.name.pos)) return false;
    for (auto& z : Zones(l_, f->T()))
      if (z.comment && t.name.pos >= z.pos && t.name.pos < z.end) return true;
    return false;
  }
  // What the other language calls by this name is not looked at: only said.
  void Across() {
    if (s.local || s.unknown || s.name.empty()) return;
    std::vector<FileId> v;
    int n = 0;
    wstring at;
    if (l_ == Tongue::CPP) {
      ws_.FilesMentioning(s.name, GoFrontend(), v);
      for (FileId f : v) {
        auto u = ws_.Stub(f);
        SrcP d = u && UsesC(*u) ? Load(f) : nullptr;
        if (!d) continue;
        const sv t = d->T();
        const string use = "C." + s.name;
        for (size_t i = t.find(use); i != t.npos; i = t.find(use, i + 1))
          if (!(i && WordByte(t[i - 1])) && !(i + use.size() < t.size() && WordByte(t[i + use.size()])) && !n++) at = Format(L"%s 第 %d 行", Rel(f).c_str(), d->Line((uint32_t)i));
      }
      if (n) Warn(Format(L"Go 代码通过 cgo 用到它，%d 处 C.%s 不会修改（%s%s）", n, Widen(s.name).c_str(), at.c_str(), n > 1 ? L" 等" : L""));
    } else if (exported_) {
      Warn(L"它用 //export 提供给 C：C 代码中的调用不会修改");
    }
  }
  bool exported_ = false;  // Go: //export name

  wstring ByMacro() const { return L"'" + Widen(word_) + L"' 这个名称由宏拼成，代码中没有写出它，不能重命名。请修改宏的定义或调用"; }
  // Rust: ${concat($name, _len)} makes another name of what is given to a macro. Its uses are only counted.
  void Joined() {
    bool given = false;
    for (auto& [f, m] : occ_)
      for (auto& [pos, o] : m)
        if (SrcP d = given ? nullptr : Load(f)) given = InMacro(*d, pos);
    if (!given) return;
    std::set<string> names;
    for (FileId f : Mentioning("concat")) {
      SrcP d = Load(f);
      if (!d) continue;
      const sv t = d->T(), head = "${concat(";
      for (size_t i = t.find(head); i != t.npos; i = t.find(head, i + 1)) {
        const size_t a = i + head.size(), e = t.find(')', a);
        if (e == t.npos) break;
        std::vector<string> part(1);
        for (char c : t.substr(a, e - a))
          if (c == ',') part.emplace_back();
          else if (WordByte(c) || c == '$') part.back() += c;
        for (size_t k = 0; k < part.size(); k++) {
          string name;
          bool known = part[k].starts_with("$");
          for (size_t j = 0; j < part.size(); j++) known &= j == k || !part[j].starts_with("$"), name += j == k ? s.name : part[j];
          if (known && name != s.name) names.insert(name);
        }
      }
    }
    for (auto& name : names) {
      int n = 0;
      wstring at;
      for (FileId f : Mentioning(name)) {
        SrcP d = Load(f);
        if (!d || Stopped() || Late()) continue;
        for (const Ref& r : d->U().refs) {
          if (r.kind == RefKind::Decl || d->At(r.span) != name) continue;
          bool made = false;
          for (auto& x : Defs(f, r.span.pos)) {
            SrcP g = x.file == kNone || x.kind == DeclKind::Namespace ? nullptr : Load(x.file);
            made |= g && g->At(x.name) != name;  // (it leads to the macro)
          }
          if (made && !n++) at = Format(L"%s 第 %d 行", Rel(f).c_str(), d->Line(r.span.pos));
        }
      }
      if (n) Warn(Format(L"宏还用它拼出了 '%s'：改名后不再有这个名称，%d 处用到它的地方不会修改（%s%s）", Widen(name).c_str(), n, at.c_str(), n > 1 ? L" 等" : L""));
    }
  }

  // Rust: one word in a macro, or in what one is given, can be several things: getters!(Point { x: i32 }) makes a method
  // called x of it, which gives the field x. They cannot have different names then, so all of them are renamed.
  void Coupled(std::deque<Seed>& todo) {
    for (bool more = true; more && !Stopped();) {
      more = false;
      std::set<std::pair<FileId, uint32_t>> at;
      for (auto& [f, m] : occ_)
        for (auto& [pos, o] : m)
          if (!coupled_.count({f, pos}))
            if (SrcP d = Load(f); d && (InMacro(*d, pos) || Given(*d, f, pos))) at.insert({f, pos});
      if (at.empty()) return;
      coupled_.insert(at.begin(), at.end());
      const auto add = [&](const Seed& y) {
        bool fresh = false;
        for (auto& o : Refs(y.f, y.pos))
          if (SrcP d = Load(o.file); d && !Has(o.file, Bare(d->T(), o.span).pos)) fresh |= Put(o.file, o.span, o.isDecl);
        if (!fresh) return;
        more = true;
        todo.push_back(y);
        if (y.label == seeds_[0].label) Warn(L"宏取用了 '" + Widen(s.name) + L"'，又声明了同名的变量：它们会一起改名");
        else Warn(L"宏里的同一个 '" + Widen(s.name) + L"' 既是 " + Cut(Widen(seeds_[0].label)) + L"，也是 " + Cut(Widen(y.label)) + L"：它们会一起改名");
      };
      // what is declared by the word itself; the variable it takes when it also declares one: pin!(x)
      for (auto& [f, pos] : at)
        for (auto& t : Defs(f, pos))
          if (SrcP d = t.file == f ? Load(f) : nullptr; d)
            if (const uint32_t p = Bare(d->T(), t.name).pos; p == pos || ((t.kind == DeclKind::Local || t.kind == DeclKind::Param) && NameAt(*d, p) == s.name && !Has(f, p))) add({f, p, t.kind, t.flags, t.label});
      // what is declared elsewhere and used by it
      std::vector<DeclRef> named;
      ws_.DeclsNamed(s.name, fe_, named, 400);
      for (auto& r : named) {
        auto u = ws_.Stub(r.file);
        if (!u || r.decl >= u->decls.size() || Foreign(r.file)) continue;
        const Decl& x = u->decls[r.decl];
        if (!x.nameSpan.len || x.flags & F_Local || Has(r.file, x.nameSpan.pos)) continue;
        if (Stopped()) return;
        if (Late()) return Warn(L"同名的声明较多，没有逐处检查宏里的名称是否还指别的声明");
        for (auto& o : Refs(r.file, x.nameSpan.pos))
          if (at.count({o.file, o.span.pos})) {
            add({r.file, x.nameSpan.pos, x.kind, x.flags, (x.parent == kNone ? string() : string(u->Str(u->decls[x.parent].name)) + "::") + s.name});
            break;
          }
      }
    }
  }
  std::set<std::pair<FileId, uint32_t>> coupled_;  // looked at

  // Rust: in the brackets of a macro's definition or call, where nothing is a reference
  bool InMacro(const Src& d, uint32_t pos) const {
    if (pos >= d.T().size() || !WordByte(d.T()[pos])) return false;
    const Unit& u = d.U();
    for (auto& x : u.decls)
      if (x.kind == DeclKind::Macro && x.span.has(pos)) return true;
    return std::any_of(u.imports.begin(), u.imports.end(), [&](const Import& m) { return m.span.has(pos) && pos >= m.moduleSpan.end() && m.kind == ImportKind::Side; });
  }
  // In what a macro of ours that is called in a function is given
  bool Given(const Src& d, FileId f, uint32_t pos) {
    const Unit& u = d.U();
    for (const Expr& e : u.exprs) {
      if (e.kind != ExprKind::Call || e.op != rust::kMacro || !e.span.has(pos) || pos < u.exprs[e.a].span.end()) continue;
      for (auto& t : Defs(f, u.exprs[e.a].nameSpan.pos))
        if (t.kind == DeclKind::Macro && t.file != kNone && !Foreign(t.file)) return true;
    }
    return false;
  }
  // Is it a name that an import or an export gives?
  bool GivenBy(const string& word) {
    for (FileId f : Mentioning(word))
      if (auto u = ws_.Stub(f); u && std::any_of(u->imports.begin(), u->imports.end(), [&](const Import& m) { return m.alias && u->Str(m.alias) == word; })) return true;
    return false;
  }

  // What the resolver gave as a use although another name is written there. Known reasons: a name an import gave, a word
  // of the language (this, new, default). Anything else is shown: it could be missed otherwise.
  void Odd() {
    if (odd_.empty()) return;
    std::set<string> given;
    for (auto& o : odd_)
      if (SrcP d = Load(o.f))
        for (auto& m : d->U().imports)
          if (m.alias) given.insert(string(d->U().Str(m.alias)));
    for (auto& o : odd_) {
      SrcP d = Load(o.f);
      if (!d) continue;
      const string t(d->At(o.at));
      if (AsMade(*d, o.at) != made_.end() || given.count(t) || t.empty() || !WordByte(t[0]) || Reserved(t) || t == "base" || t == "cls" || t == "var" || t == "auto" || t == "delete" || t == "operator" || t.starts_with("__")) continue;
      Occ& x = occ_[o.f][o.at.pos];
      if (!x.at.len) x.at = o.at, x.decl = o.decl, x.mark = Mark::Unsure, x.note = L"用另一个名称引用它";
    }
  }

  // Not ours to change: library copies, what is outside of the folder, packages kept inside of it.
  bool Foreign(FileId f) {
    auto [it, fresh] = foreign_.try_emplace(f, false);
    if (!fresh) return it->second;
    const wstring path = ws_.PathOf(f);
    bool yes = lang::service::IsLibraryCopy(path);
    if (!yes && ws_.Root().empty()) yes = f != q_.file;
    else if (!yes && !PathUnder(path, ws_.Root())) yes = !(f == q_.file && Local());
    else if (!yes) {
      const wstring rel = L"\\" + Lower(PathRel(path, ws_.Root()));
      for (const wchar_t* dir : {L"\\node_modules\\", L"\\site-packages\\", L"\\dist-packages\\", L"\\.venv\\", L"\\typeshed\\", L"\\.nuget\\", L"\\.cargo\\"}) yes |= rel.find(dir) != rel.npos;
      if (l_ == Tongue::GO) yes |= rel.find(L"\\vendor\\") != rel.npos;
    }
    return it->second = yes;
  }
  // What the caret is on cannot be seen outside of its function (a file outside of the folder: that much is fine).
  bool Local() {
    SrcP d = Load(q_.file);
    if (!d) return false;
    for (auto& t : Defs(q_.file, at_.pos)) {
      Decl k;
      k.kind = t.kind, k.flags = t.flags;
      if (t.file != q_.file || !InFunction(k)) return false;
    }
    return true;
  }

  sv NameAt(const Src& f, uint32_t pos) const {
    if (const Ref* r = f.RefFrom(pos))
      if (const Span b = Bare(f.T(), r->span); b.pos == pos) return f.At(b);
    uint32_t e = pos;
    if (e < f.T().size() && f.T()[e] == '#') e++;
    while (e < f.T().size() && WordByte(f.T()[e])) e++;
    return f.T().substr(pos, e - pos);
  }
  const Decl* DeclAt(const Src& f, uint32_t pos) const {
    const Decl* best = nullptr;
    for (uint32_t back : {0u, 1u, 2u}) {  // (@name, r#name)
      if (back > pos) break;
      for (auto [a, b] = f.decls.equal_range(pos - back); a != b; ++a) {
        const Decl& x = f.U().decls[a->second];
        if (Bare(f.T(), x.nameSpan).pos != pos) continue;
        if (!best || (IsMaker(best->kind) && !IsMaker(x.kind))) best = &x;
      }
      if (best) break;
    }
    return best;
  }

  // ({ a } = v): the member taken is an expression of its own at the same place.
  static bool Unpacks(const Unit& u, const Ref& r) {
    for (ExprId e = r.id > 40 ? r.id - 40 : 1; e < u.exprs.size() && e < r.id + 40; e++)
      if (u.exprs[e].kind == ExprKind::Member && u.exprs[e].nameSpan.pos == r.span.pos) return true;
    return false;
  }

  // { a }: one token for a member and the variable it is given or taken from.
  bool Brief(const Src& f, const Ref& r) const {
    const Unit& u = f.U();
    if (l_ == Tongue::TS) {
      if (r.kind == RefKind::Expr && u.exprs[r.id].kind == ExprKind::Name) {
        for (auto [a, b] = f.decls.equal_range(r.span.pos); a != b; ++a)
          if (u.decls[a->second].kind == DeclKind::Property) return true;
        return Unpacks(u, r);
      }
      if (r.kind == RefKind::Decl) {
        ExprId e = u.decls[r.id].init;
        for (int n = 0; e && n < 4 && u.exprs[e].kind == ExprKind::Binary && u.exprs[e].op == Op::Coalesce; n++) e = u.exprs[e].a;
        return e && u.exprs[e].kind == ExprKind::Member && u.exprs[e].nameSpan.pos == r.span.pos;
      }
    }
    if (l_ == Tongue::RS) {
      if (r.kind == RefKind::Expr && u.exprs[r.id].kind == ExprKind::NamedArg) {
        const ExprId v = u.exprs[r.id].a;
        return v && u.exprs[v].kind == ExprKind::Name && u.exprs[v].nameSpan.pos == r.span.pos;
      }
      if (r.kind == RefKind::Decl) return Taken(u, u.decls[r.id]) != 0;
    }
    return false;
  }
  // Rust: the part a pattern's name takes when it is written as the name alone (0: not one)
  static ExprId Taken(const Unit& u, const Decl& d) {
    if (d.kind != DeclKind::Local) return 0;
    ExprId e = d.init;
    if (e && u.exprs[e].kind == ExprKind::Unary) e = u.exprs[e].a;
    return e && u.exprs[e].kind == ExprKind::Member && u.exprs[e].nameSpan.len == 0 && u.exprs[e].name == d.name ? e : 0;
  }
  // C#: new { order.Id } makes a member called Id. The start of the value, or kNone.
  uint32_t AnonymousFrom(const Src& f, uint32_t pos) const {
    if (l_ != Tongue::CS) return kNone;
    const Unit& u = f.U();
    for (auto& d : u.decls)
      if (d.kind == DeclKind::Property && !d.nameSpan.len && d.init && d.parent != kNone && u.decls[d.parent].kind == DeclKind::Object && Bare(f.T(), u.exprs[d.init].nameSpan).pos == pos)
        return u.exprs[d.init].span.pos;
    return kNone;
  }
  bool AnonymousAt(const Src& f, uint32_t pos) const { return AnonymousFrom(f, pos) != kNone; }

  bool Predeclared(sv w) const {
    static const std::unordered_set<sv> go{"any", "bool", "byte", "comparable", "complex64", "complex128", "error", "float32", "float64", "int", "int8", "int16", "int32", "int64", "rune", "string", "uint",
                                           "uint8", "uint16", "uint32", "uint64", "uintptr", "true", "false", "iota", "nil", "append", "cap", "clear", "close", "complex", "copy", "delete", "imag", "len",
                                           "make", "max", "min", "new", "panic", "print", "println", "real", "recover"};
    static const std::unordered_set<sv> rs{"i8", "i16", "i32", "i64", "i128", "isize", "u8", "u16", "u32", "u64", "u128", "usize", "f32", "f64", "bool", "char", "str"};
    return l_ == Tongue::GO ? go.count(w) > 0 : l_ == Tongue::RS && rs.count(w) > 0;
  }
  // Words that are names everywhere but not of a type.
  bool NoType(sv w) const {
    static const std::unordered_set<sv> cs{"var", "record", "dynamic", "required", "scoped", "file", "nint", "nuint", "partial", "where", "await"}, java{"var", "record", "yield", "sealed", "permits"},
        ts{"any", "unknown", "never", "number", "bigint", "boolean", "string", "symbol", "object"};
    return l_ == Tongue::CS ? cs.count(w) > 0 : l_ == Tongue::JAVA ? java.count(w) > 0 : l_ == Tongue::TS && ts.count(w) > 0;
  }
  bool Reserved(sv w) const { return w == "constructor" || w == "this" || w == "super" || w == "self" || w == "Self" || w == "default" || w == "new" || w == "require" || w == "exports" || w == "module"; }

  // A name given by an import of this file, other than the one it has there.
  static bool OwnAlias(const Unit& u, const Import& m, sv word) {
    if (!m.alias || !m.aliasSpan.len || u.Str(m.alias) != word || m.alias == m.name) return false;
    return m.kind == ImportKind::Named || m.kind == ImportKind::Default || m.kind == ImportKind::All || m.kind == ImportKind::Alias || m.kind == ImportKind::Namespace;
  }
  bool Alias(const Src& d, const Ref& r, const std::vector<Target>& t) {
    const Unit& u = d.U();
    for (auto& m : u.imports) {
      if (!OwnAlias(u, m, word_)) continue;
      const Span a = Bare(d.T(), m.aliasSpan);
      bool mine = a.pos == at_.pos;
      if (!mine && r.kind != RefKind::Decl) {
        const std::vector<Target> o = Defs(q_.file, a.pos);
        mine = o.empty() ? t.empty() : !t.empty() && std::any_of(o.begin(), o.end(), [&](const Target& x) { return x.file == t[0].file && (x.name.pos == t[0].name.pos || IsMaker(t[0].kind)); });
      }
      if (!mine) continue;
      if (m.kind == ImportKind::Default) {  // import Foo from "./foo" where it is called Foo as well: all of it
        bool same = false;
        for (auto& x : t)
          if (x.file != kNone && !Foreign(x.file) && x.name.len)
            if (SrcP f = Load(x.file)) same |= f->At(x.name) == word_;
        if (same) return false;
      }
      s.alias = true, s.name = word_, s.what = L"导入的别名 '" + Widen(word_) + L"'";
      seeds_.push_back({q_.file, a.pos, DeclKind::Variable, 0, {}});
      kind_ = DeclKind::Variable;
      return true;
    }
    return false;
  }

  // ---------------------------------------------------------------- places
  Occ* Has(FileId f, uint32_t pos) {
    auto i = occ_.find(f);
    if (i == occ_.end()) return nullptr;
    auto j = i->second.find(pos);
    return j == i->second.end() ? nullptr : &j->second;
  }
  // The name inside of what was found; false when something else is written there (an alias, this, a keyword).
  bool Name(const Src& f, Span sp, Span& out) const {
    const Span b = Bare(f.T(), sp);
    const sv t = f.At(b), name = s.name;
    out = b;
    if (t == name) return true;
    if (l_ == Tongue::CS && name == string(t) + "Attribute") return true;
    if (t.size() > name.size() && t.find('.') != t.npos)  // using static A.B.C
      for (size_t i = t.find(name); i != t.npos; i = t.find(name, i + 1))
        if ((!i || !WordByte(t[i - 1])) && (i + name.size() == t.size() || !WordByte(t[i + name.size()]))) return out = {b.pos + (uint32_t)i, (uint32_t)name.size()}, true;
    return false;
  }
  bool Put(FileId f, Span sp, bool decl, Mark mark = Mark::Sure, wstring note = {}) {
    SrcP d = Load(f);
    Span b;
    if (!d) return false;
    string to;
    if (const MadeAs m = AsMade(*d, Bare(d->T(), sp)); m != made_.end()) {
      if (m->second.empty()) return odd_.push_back({f, Bare(d->T(), sp), decl}), false;
      if (m->second == m->first.first) return false;  // (@Singular("tag"): stays as it is)
      b = Bare(d->T(), sp), to = m->second;
    } else if (!Name(*d, sp, b)) {
      return odd_.push_back({f, b, decl}), false;
    }
    auto [it, fresh] = occ_[f].try_emplace(b.pos);
    if (fresh) it->second = {b, decl, mark, std::move(note), false, std::move(to)};
    else it->second.decl |= decl;
    return true;
  }
  std::vector<Occurrence> Refs(FileId f, uint32_t pos) {
    Query k = q_;
    k.file = f, k.pos = pos;
    std::vector<Occurrence> v;
    sema_.References(k, [&](const Occurrence& o) {
      v.push_back(o);
      return !Stopped();
    });
    return v;
  }

  void Aliases() {
    // where the thing itself is called the same, only this file can be told apart
    bool same = false;
    for (auto& t : Defs(q_.file, at_.pos))
      if (SrcP f = t.file == kNone ? nullptr : Load(t.file)) same |= f->At(Bare(f->T(), t.name)) == s.name;
    std::unordered_map<FileId, bool> fits;
    for (auto& o : Refs(q_.file, at_.pos)) {
      auto [it, fresh] = fits.try_emplace(o.file, o.file == q_.file);
      if (fresh && !it->second && !same && !Foreign(o.file))
        if (SrcP d = Load(o.file)) it->second = std::none_of(d->U().imports.begin(), d->U().imports.end(), [&](const Import& m) { return OwnAlias(d->U(), m, s.name); });
      if (it->second) Put(o.file, o.span, o.isDecl);
    }
    Put(q_.file, at_, true);
  }

  // The same declaration under another path: a folder link in the workspace shows its file twice. To the resolvers these
  // are two, and every use of the name could mean either.
  std::vector<Seed> Twins(const Seed& x) {
    std::vector<Seed> v;
    if (s.local) return v;
    if (!named_) ws_.DeclsNamed(s.name, fe_, named_.emplace(), 5000);
    const wstring path = ws_.PathOf(x.f);
    wstring real;
    for (auto& r : *named_) {
      if (r.file == x.f) continue;
      const wstring other = ws_.PathOf(r.file);
      if (!IEq(PathName(other), PathName(path))) continue;
      auto u = ws_.Stub(r.file);
      if (!u || r.decl >= u->decls.size()) continue;
      const uint32_t p = u->decls[r.decl].nameSpan.pos;
      if (x.pos < p || x.pos > p + 2) continue;
      if (real.empty()) real = RealPath(path);
      if (!IEq(RealPath(other), real)) continue;
      v.push_back(x);
      v.back().f = r.file;
    }
    return v;
  }
  std::optional<std::vector<DeclRef>> named_;

  void Closure() {
    std::deque<Seed> todo(seeds_.begin(), seeds_.end());
    std::set<std::pair<FileId, uint32_t>> looked, twins;
    size_t first = seeds_.size(), n = 0;
    while (!todo.empty() && !Stopped()) {
      const Seed x = todo.front();
      todo.pop_front();
      const bool given = n < first && n > 0;
      if (++n > 3000) return Refuse(L"涉及的重写和实现太多，未重命名");
      Occ* had = Has(x.f, x.pos);
      if (given && !had && !joint_ && !(l_ == Tongue::TS && IsMember(x.kind)) && !(l_ == Tongue::RS && s.local))
        return Refuse(L"这里的 '" + Widen(word_) + L"' 可能指 " + Cut(Widen(seeds_[0].label)) + L" 或 " + Cut(Widen(x.label)) + L"，请在要重命名的声明处操作");
      if (!had) {
        for (auto& o : Refs(x.f, x.pos)) Put(o.file, o.span, o.isDecl);
        SrcP d = Load(x.f);
        if (d) Put(x.f, {x.pos, (uint32_t)NameAt(*d, x.pos).size()}, true);
        if (only_) OnlyVariable(x);
        for (auto& y : Twins(x))
          if (twins.insert({x.f, x.pos}); twins.insert({y.f, y.pos}).second) todo.push_back(y);
      }
      if (l_ == Tongue::RS) Coupled(todo);
      if (!s.family || !looked.insert({x.f, x.pos}).second) continue;
      bool up = false, lib = false;
      for (int dir = 0; dir < 2 && !(dir == 1 && up); dir++) {
        Query k = q_;
        k.file = x.f, k.pos = x.pos;
        std::vector<Target> v;
        sema_.Implementations(k, dir == 0, v);
        if (l_ == Tongue::JAVA && !dir && v.empty()) Accessed(x, v);
        for (auto& t : v) {
          if (IsType(t.kind) || IsMaker(t.kind) || t.kind == DeclKind::Object || t.kind == DeclKind::Namespace) continue;
          if (t.file == kNone || Foreign(t.file)) {
            if (dir) continue;
            lib = true;
            const wstring of = Cut(Widen(t.label));
            if (l_ == Tongue::GO) Warn(L"'" + of + L"' 是库中接口的方法：重命名后不再实现该接口");
            else return Refuse(L"'" + Widen(s.name) + L"' 重写或实现了库中的 " + of + L"，不能重命名");
            continue;
          }
          SrcP d = Load(t.file);
          if (!d) continue;
          const Span b = Bare(d->T(), t.name);
          if (l_ == Tongue::JAVA && Both(t.flags)) {
            if (Has(t.file, b.pos)) continue;
            shadow_ = true;
            Warn(Cut(Widen(t.label.substr(0, t.label.find("  (")))) + L" 由 Lombok 从字段 '" + Widen(d->At(b)) + L"' 生成，不会跟着改名：请先重命名这个字段");
            continue;
          }
          if (d->At(b) != s.name) {
            if (!Has(t.file, b.pos)) Warn(Cut(Widen(t.label)) + Format(L"（%s 第 %d 行）实现或重写了它，但名称的写法不同，不会修改", Rel(t.file).c_str(), d->Line(b.pos)));
            continue;
          }
          up |= dir == 0;
          if (looked.count({t.file, b.pos})) continue;
          const Seed y{t.file, b.pos, t.kind, t.flags, t.label};
          const std::vector<Seed> parts = Parts(y);
          if (parts.empty()) todo.push_back(y);
          else todo.insert(todo.end(), parts.begin(), parts.end());
        }
      }
      if (x.flags & F_Override && !up && !lib) return Refuse(L"'" + Widen(s.name) + L"' 重写或实现的成员不在工作区中（可能在库里），不能重命名");
    }
    for (auto& [f, m] : occ_)
      for (auto& [pos, o] : m) {
        if (!o.decl) continue;
        if (Foreign(f)) return Refuse(L"'" + Widen(s.name) + L"' 在库或工作区之外也有声明 (" + ws_.PathOf(f) + L")，不能重命名");
        const DWORD a = GetFileAttributesW(ws_.PathOf(f).c_str());
        if (a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_READONLY) return Refuse(L"声明所在的文件 " + Rel(f) + L" 是只读的，不能重命名");
        if (l_ == Tongue::GO)
          if (SrcP d = Load(f))
            for (auto [a1, b1] = d->decls.equal_range(pos); a1 != b1; ++a1)
              if (d->U().decls[a1->second].kind == DeclKind::Field && d->U().decls[a1->second].flags & F_Implicit) embedded_.insert({f, pos});
      }
    if (l_ == Tongue::GO && IsType(kind_))
      for (auto& [f, m] : occ_)
        if (SrcP d = Load(f))
          for (auto& x : d->U().decls)
            if (x.kind == DeclKind::Field && x.flags & F_Implicit && m.count(x.nameSpan.pos)) embedded_.insert({f, x.nameSpan.pos});
  }

  // const { a } = v: what was found for the place are the uses of the property as well; those of the variable stay.
  void OnlyVariable(const Seed& x) {
    for (auto& [f, m] : occ_)
      for (auto i = m.begin(); i != m.end();) {
        bool keep = f == x.f && i->first == x.pos;
        if (!keep && !Stopped())
          for (auto& t : Defs(f, i->first)) keep |= t.file == x.f && t.name.pos == x.pos;
        i = keep ? std::next(i) : m.erase(i);
      }
    std::erase_if(occ_, [](auto& e) { return e.second.empty(); });
  }

  // Constructors and destructors are called like their type.
  void Makers() {
    if (!IsType(kind_)) return;
    std::vector<std::pair<FileId, Span>> v;
    for (auto& [f, m] : occ_) {
      if (std::none_of(m.begin(), m.end(), [](auto& o) { return o.second.decl; })) continue;
      SrcP d = Load(f);
      if (!d) continue;
      const Unit& u = d->U();
      for (auto& x : u.decls)
        if (IsMaker(x.kind) && x.parent != kNone && x.nameSpan.len && IsType(u.decls[x.parent].kind) && m.count(Bare(d->T(), u.decls[x.parent].nameSpan).pos)) v.push_back({f, x.nameSpan});
    }
    for (auto& [f, at] : v) Put(f, at, true);
  }

  // let S { a, .. } = s takes the field a: the resolver answers for the variable only.
  void RustPatterns() {
    std::set<std::pair<FileId, uint32_t>> types;  // the structs the field is of
    for (auto& [f, m] : occ_)
      for (auto& [pos, o] : m)
        if (SrcP d = o.decl ? Load(f) : nullptr)
          if (const Decl* x = DeclAt(*d, pos); x && x->kind == DeclKind::Field && x->parent != kNone) types.insert({f, Bare(d->T(), d->U().decls[x->parent].nameSpan).pos});
    std::vector<FileId> files = Mentioning(s.name);
    for (FileId f : files) {
      if (Stopped()) return;
      SrcP d = Load(f);
      if (!d) continue;
      const Unit& u = d->U();
      for (auto& x : u.decls) {
        const ExprId part = u.Str(x.name) == s.name ? Taken(u, x) : 0;
        if (!part) continue;
        const ExprId of = u.exprs[part].a;
        if (!of || u.exprs[of].kind != ExprKind::Cast || !u.exprs[of].type) continue;
        const std::vector<Target> t = Defs(f, u.types[u.exprs[of].type].nameSpan.pos);
        bool hit = false, sure = !t.empty();
        for (auto& y : t) {
          if (y.file == kNone) continue;
          hit |= types.count({y.file, y.name.pos}) > 0;
          sure &= y.kind == DeclKind::Struct || y.kind == DeclKind::EnumMember;
        }
        if (!hit && sure) continue;
        if (Put(f, x.nameSpan, false, hit ? Mark::Sure : Mark::Unsure))
          if (Occ* o = Has(f, Bare(d->T(), x.nameSpan).pos)) o->prop = true;
      }
    }
  }

  std::vector<FileId> Mentioning(const string& name) {
    std::vector<FileId> v{q_.file};
    ws_.FilesMentioning(name, fe_, v);
    if (l_ == Tongue::RS) ws_.FilesMentioning("r#" + name, fe_, v);
    for (auto& [f, m] : occ_) v.push_back(f);
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    std::erase_if(v, [&](FileId f) { return Foreign(f); });
    return v;
  }

  // Places the resolver gives although it could be something else of the same name (an overload the arguments do not
  // settle, a union of types that each have such a member). Only when there is something else.
  void Ambiguous() {
    if (s.local || s.unknown) return;
    std::vector<DeclRef> named;
    ws_.DeclsNamed(s.name, fe_, named, 5000);
    bool others = shadow_;
    for (auto& r : named) {
      auto u = ws_.Stub(r.file);
      if (!u || r.decl >= u->decls.size()) continue;
      const Decl& x = u->decls[r.decl];
      const uint32_t p = x.nameSpan.pos;
      others |= !IsMaker(x.kind) && x.kind != DeclKind::Namespace && !Has(r.file, p) && !Has(r.file, p + 1) && !Has(r.file, p + 2);
    }
    if (!others) return;
    for (auto& [f, m] : occ_) {
      SrcP d = Load(f);
      if (!d) continue;
      for (auto& [pos, o] : m) {
        if (o.decl || o.mark != Mark::Sure) continue;
        if (Stopped()) return;
        if (Late()) return Warn(L"同名的声明较多，没有逐处检查是否还可能指别的声明");
        const Ref* r = d->RefFrom(pos);
        if (!r || r->kind == RefKind::Import || Brief(*d, *r)) continue;
        for (auto& t : Defs(f, pos)) {
          if (IsMaker(t.kind) || t.kind == DeclKind::Namespace || !t.name.len || t.file == kNone) continue;
          SrcP g = Load(t.file);
          if (!g) continue;
          const Span b = Bare(g->T(), t.name);
          const bool made = l_ == Tongue::JAVA && Both(t.flags);
          if ((g->At(b) != s.name && !made) || Has(t.file, b.pos)) continue;
          o.mark = Mark::Unsure, o.note = (made ? L"由 Lombok 从字段 '" + Widen(g->At(b)) + L"' 生成" : L"也可能是 " + Cut(Widen(t.label)));
          break;
        }
      }
    }
  }

  // name: value, in a call of what has the parameter (as far as its name says)
  bool NamedFor(const Unit& u, ExprId arg) const {
    if (called_.empty() || u.exprs[arg].kind != ExprKind::NamedArg) return false;
    for (ExprId e = arg + 1, n = 0; e < u.exprs.size() && n < 400; e++, n++) {
      const Expr& x = u.exprs[e];
      if (x.kind != ExprKind::Call && x.kind != ExprKind::New) continue;
      for (uint32_t i = 0; i < x.args.count; i++)
        if (u.lists[x.args.first + i] == arg) {
          const Atom n = x.kind == ExprKind::New ? u.types[x.type].name : u.exprs[x.a].name;
          return u.Str(n) == called_;
        }
    }
    return false;
  }

  bool Late() const { return NowMs() > deadline_; }

  // Where the same word is written and nothing says that it is something else: for the user to decide.
  void Scan() {
    const bool member = IsMember(kind_), strict = l_ == Tongue::TS || l_ == Tongue::PY || l_ == Tongue::GO || l_ == Tongue::RS;
    Span scope;
    if (s.local && !seeds_.empty())
      if (SrcP d = Load(seeds_[0].f))
        if (const Decl* x = DeclAt(*d, seeds_[0].pos)) scope = x->visible.len ? x->visible : x->span;
    const FileId home = seeds_.empty() ? q_.file : seeds_[0].f;
    const bool inOne = occ_.size() == 1;
    size_t listed = 0;
    int late = 0;
    std::vector<FileId> files = s.local && !s.wide ? std::vector<FileId>{q_.file} : Mentioning(s.name);
    // (the current file first: with little time left it is the one that counts)
    std::stable_partition(files.begin(), files.end(), [&](FileId f) { return f == q_.file; });
    for (FileId f : files) {
      if (Stopped()) return;
      SrcP d = Load(f);
      if (!d) continue;
      const Unit& u = d->U();
      const bool part = occ_.count(f) > 0;
      const std::map<uint32_t, Occ> mine = part ? occ_[f] : std::map<uint32_t, Occ>();
      std::vector<std::pair<Span, wstring>> add, sure;
      for (const Ref& r : u.refs) {
        if (r.span.len < s.name.size()) continue;
        const Span b = Bare(d->T(), r.span);
        if (d->At(b) != s.name || mine.count(b.pos)) continue;
        if (s.local && !(r.kind == RefKind::Expr && ((f == home && scope.has(b.pos) && u.exprs[r.id].kind == ExprKind::Name) || NamedFor(u, r.id)))) continue;
        if (r.kind == RefKind::Import && u.imports[r.id].moduleSpan.pos == r.span.pos) continue;
        if (Late() || listed + add.size() >= 3000) {
          late++;
          continue;
        }
        if (Stopped()) return;
        // (a bare name is no member in these languages)
        if (member && strict && !s.unknown && r.kind == RefKind::Expr && u.exprs[r.id].kind == ExprKind::Name && !Brief(*d, r)) continue;
        const std::vector<Target> t = Defs(f, b.pos);
        bool ours = false, kept = false, embedded = false;
        for (auto& x : t) {
          if (x.file == kNone || !x.name.len) continue;
          SrcP g = Load(x.file);
          if (!g) continue;
          const uint32_t p = Bare(g->T(), x.name).pos;
          embedded |= embedded_.count({x.file, p}) > 0;
          if (Has(x.file, p)) ours = true, kept |= AnonymousAt(*g, p);
        }
        if (embedded && !s.unknown) sure.push_back({b, {}});
        else if (ours && !kept) add.push_back({b, L"可能是，不能确定"});
        else if (l_ == Tongue::TS && member && !s.unknown && r.kind == RefKind::Expr && u.exprs[r.id].kind == ExprKind::Name && Unpacks(u, r)) add.push_back({b, L"解构赋值取出的成员，不能确定"});
        else if (t.empty()) {
          if (r.kind == RefKind::Decl && !s.unknown) continue;
          // (x.a of an unknown x: not a variable that only this file has)
          if (l_ == Tongue::TS && !member && !s.unknown && inOne && r.kind == RefKind::Expr && u.exprs[r.id].kind == ExprKind::Member) continue;
          add.push_back({b, L"无法解析"});
        } else if (s.unknown && f == q_.file && b.pos == at_.pos) add.push_back({b, {}});
      }
      // words that are no reference at all: comments, strings, code nobody parsed
      if (!s.local || l_ == Tongue::CPP) {
        std::vector<Zone> zones;
        bool made = false;
        const sv t = d->T();
        for (size_t i = t.find(s.name); i != t.npos; i = t.find(s.name, i + s.name.size())) {
          const uint32_t p = (uint32_t)i;
          if ((i && WordByte(t[i - 1])) || (i + s.name.size() < t.size() && WordByte(t[i + s.name.size()]))) continue;
          if (mine.count(p) || d->RefFrom(p)) continue;
          if (!made) zones = Zones(l_, t), made = true;
          auto z = std::upper_bound(zones.begin(), zones.end(), p, [](uint32_t x, const Zone& y) { return x < y.pos; });
          const Zone* in = z != zones.begin() && p < std::prev(z)->end ? &*std::prev(z) : nullptr;
          if (s.local && (in || f != home || !scope.has(p))) continue;
          if (in && in->comment && l_ == Tongue::GO && part && !s.local && Directive(*d, p)) {
            sure.push_back({{p, (uint32_t)s.name.size()}, {}});
          } else if (in && (part || s.unknown)) {
            if (listed + add.size() < 6000) Put(f, {p, (uint32_t)s.name.size()}, false, Mark::Text, in->comment ? L"注释" : L"字符串");
          } else if (!in && !DeclAt(*d, p)) {
            add.push_back({{p, (uint32_t)s.name.size()}, l_ == Tongue::RS && InMacro(*d, p) ? L"宏里的代码" : L"未解析的代码"});
          }
        }
      }
      for (auto& [b, note] : sure) Put(f, b, false);
      for (auto& [b, note] : add) Put(f, b, false, Mark::Unsure, note);
      listed += add.size();
    }
    if (late) Warn(Format(L"还有 %d 处同名文字没有检查：名称太常见，请自行搜索确认", late));
  }

  // Go: //export name, //go:linkname name ..: they say which function is meant.
  bool Directive(const Src& d, uint32_t pos) {
    const size_t li = d.T().rfind('\n', pos) + 1;  // (npos + 1: 0)
    const sv before = d.T().substr(li, pos - li);
    const bool out = before == "//export ";
    if (!out && before != "//go:linkname ") return false;
    for (auto& [p, o] : occ_[d.id])  // (declared in this file)
      if (o.decl && o.mark == Mark::Sure) return exported_ |= out, true;
    return false;
  }

  // Source files the index leaves out (too large, or not to be read when it was made): nothing in them is changed, so
  // it is said when the name is there.
  void Unindexed() {
    if (ws_.Root().empty() || s.name.empty()) return;
    const auto list = fileindex::Get();
    if (!list) return;
    int n = 0, looked = 0;
    wstring at;
    bool twins = false;
    for (const wstring& rel : *list) {
      if (Stopped() || Late()) return;
      if (FrontendForPath(rel) != fe_) continue;
      const wstring path = PathJoin(ws_.Root(), rel);
      if (const auto known = ws_.Snap().Find(path); known.ok()) {
        // (a folder that tells upper from lower case, as WSL makes them: only one of the two is found)
        if (twins) continue;
        const wstring it = PathName(ws_.Snap().PathOf(known)), name = PathName(path);
        if (it != name && IEq(it, name)) twins = true, Warn(rel + L" 和 " + it + L" 只有大小写不同：只处理了其中一个，请自行检查另一个");
        continue;
      }
      const uint64_t size = FileSize(path);
      if (!size) continue;  // (deleted, or empty)
      if (++looked > 40) break;
      string raw, text;
      wstring why;
      if (size > (64ull << 20)) why = L"过大，" + FormatSize(size);
      else if (!ReadAll(path, raw)) why = L"无法读取";
      else {
        if (LooksBinary(raw.data(), std::min<size_t>(raw.size(), 8000)) || !DecodeText(raw, text)) continue;
        bool has = false;
        for (size_t i = text.find(s.name); i != text.npos && !has; i = text.find(s.name, i + 1))
          has = !(i && WordByte(text[i - 1])) && !(i + s.name.size() < text.size() && WordByte(text[i + s.name.size()]));
        if (!has) continue;
        why = L"过大，" + FormatSize(size);
      }
      if (!n++) at = rel + L"（" + why + L"）";
    }
    if (n) Warn(at + (n > 1 ? Format(L" 等 %d 个文件", n) : wstring()) + L"没有建立索引：其中的 '" + Widen(s.name) + L"' 没有检查，不会修改");
  }

  // ---------------------------------------------------------------- what is in the way
  bool Qualified(const Src& f, uint32_t pos) const {
    const sv t = f.T();
    while (pos && ((unsigned char)t[pos - 1] <= ' ' || t[pos - 1] == '~' || t[pos - 1] == '@')) pos--;
    return pos && (t[pos - 1] == '.' || (pos > 1 && (t.substr(pos - 2, 2) == "->" || t.substr(pos - 2, 2) == "::")));
  }
  // The names around a declaration, for telling whether two are in the same place.
  string Around(const Unit& u, DeclId d) const {
    const Decl& x = u.decls[d];
    if (l_ == Tongue::GO && x.kind == DeclKind::Method && x.bases.count) {
      TypeId t = u.lists[x.bases.first];
      for (int i = 0; i < 5 && u.types[t].kind == TypeKind::Pointer; i++) t = u.types[t].a;
      return string(u.Str(u.types[t].name));
    }
    string s;
    int n = 0;
    for (DeclId p = x.parent; p != kNone && n < 50; p = u.decls[p].parent, n++) {
      const Decl& y = u.decls[p];
      s = string(y.name ? u.Str(y.name) : y.type ? u.Str(u.types[y.type].name) : "?") + "." + s;
    }
    if (!s.empty()) s.pop_back();
    return s;
  }

  void Conflicts() {
    const wstring nw = Widen(new_);
    if (l_ == Tongue::GO && !s.local && !s.alias) {
      auto upper = [](sv n) {
        const wstring w = Widen(n);
        return !w.empty() && IsCharUpperW(w[0]);
      };
      const bool was = upper(s.name), is = upper(new_);
      if (was && !is) {
        std::set<wstring> home;
        for (auto& [f, m] : occ_)
          for (auto& [p, o] : m)
            if (o.decl) home.insert(Lower(PathParent(ws_.PathOf(f))));
        int away = 0;
        for (auto& [f, m] : occ_)
          if (!home.count(Lower(PathParent(ws_.PathOf(f)))))
            for (auto& [p, o] : m) away += o.mark == Mark::Sure;
        Warn(away ? Format(L"首字母变为小写后不再导出：其他包中的 %d 处引用将无法访问它", away) : wstring(L"首字母变为小写后不再导出，其他包将无法访问它"));
      } else if (!was && is) {
        Warn(L"首字母变为大写后会导出，其他包也能访问它");
      }
    }
    if (occ_.empty() || s.unknown) return;
    const size_t had = warnings_.size();
    int hidden = 0, imported = 0;
    wstring importer;
    std::vector<std::pair<FileId, uint32_t>> bare;  // an unqualified use per file
    for (auto& [f, m] : occ_) {
      SrcP d = Load(f);
      if (!d) continue;
      const Unit& u = d->U();
      std::vector<const Decl*> locals;
      for (auto& x : u.decls)
        if (InFunction(x) && x.visible.len && x.name && u.Str(x.name) == new_) locals.push_back(&x);
      if (s.local) {
        Span v;
        if (s.wide && f != seeds_[0].f) continue;
        for (auto& [p, o] : m)
          if (const Decl* x = o.decl ? DeclAt(*d, p) : nullptr) v = x->visible.len ? x->visible : x->span;
        if (!v.len) continue;
        for (const Decl* x : locals)
          if (x->visible.pos < v.end() && v.pos < x->visible.end())
            Warn(Format(L"第 %d 行已有同名的%s '%s'，作用域重叠", d->Line(x->nameSpan.pos), KindText(x->kind, x->flags).c_str(), nw.c_str()));
        if (warnings_.size() == had)
          for (auto& r : u.refs) {
            if (!v.has(r.span.pos) || d->At(Bare(d->T(), r.span)) != new_ || Qualified(*d, r.span.pos)) continue;
            const bool use = (r.kind == RefKind::Expr && u.exprs[r.id].kind == ExprKind::Name) || (r.kind == RefKind::Type && u.types[r.id].kind == TypeKind::Name) || (r.kind == RefKind::Expr && Brief(*d, r));
            if (!use) continue;
            Warn(Format(L"作用域内第 %d 行已经用到另一个 '%s'，重命名后会指向这个%s", d->Line(r.span.pos), nw.c_str(), KindText(kind_, 0).c_str()));
            break;
          }
        continue;
      }
      bool one = false;
      for (auto& [p, o] : m) {
        if (o.mark == Mark::Text || !o.to.empty()) continue;
        const Ref* r = d->RefFrom(p);
        if (Qualified(*d, p) || (r && r->kind == RefKind::Expr && u.exprs[r->id].kind == ExprKind::NamedArg)) continue;
        if (!one && !o.decl && o.mark == Mark::Sure) bare.push_back({f, p}), one = true;
        if (o.decl) continue;
        for (const Decl* x : locals)
          if (x->visible.has(p)) {
            o.note = Format(L"第 %d 行的%s '%s' 会遮住它", d->Line(x->nameSpan.pos), KindText(x->kind, x->flags).c_str(), nw.c_str());
            hidden += o.mark == Mark::Sure;
            break;
          }
      }
      for (auto& i : u.imports)
        if (one && i.alias && i.aliasSpan.len && u.Str(i.alias) == new_) {
          if (!imported++) importer = Rel(f);
          break;
        }
    }
    if (imported) Warn(importer + (imported > 1 ? Format(L" 等 %d 个文件", imported) : wstring(L" ")) + L"已经导入了同名的 '" + nw + L"'");
    if (hidden) Warn(Format(L"%d 处位于同名局部变量的作用域内，重命名后会指向那个变量", hidden));
    if (s.local || s.alias) return;
    // next to the declarations
    std::set<string> around;
    std::set<wstring> dirs;
    bool top = false;
    for (auto& [f, m] : occ_)
      for (auto& [p, o] : m) {
        SrcP d = o.decl && o.mark == Mark::Sure ? Load(f) : nullptr;
        const Decl* x = d ? DeclAt(*d, p) : nullptr;
        if (!x || IsMaker(x->kind)) continue;
        const Unit& u = d->U();
        around.insert(Around(u, (DeclId)(x - u.decls.data())));
        dirs.insert(Lower(PathParent(d->path)));
        top |= x->parent == kNone;
        const DeclId self = (DeclId)(x - u.decls.data());
        for (auto& y : u.decls)
          if ((y.parent == x->parent || (y.parent == self && IsType(x->kind))) && y.name && y.nameSpan.len && u.Str(y.name) == new_ && !IsMaker(y.kind) && !(l_ == Tongue::GO && y.kind != x->kind && (y.kind == DeclKind::Method || x->kind == DeclKind::Method)))
            Warn(Format(L"%s 第 %d 行已有同名的%s '%s'", Rel(f).c_str(), d->Line(y.nameSpan.pos), KindText(y.kind, y.flags).c_str(), nw.c_str()));
      }
    if (warnings_.size() == had && l_ != Tongue::TS && l_ != Tongue::PY) {
      std::vector<DeclRef> v;
      ws_.DeclsNamed(new_, fe_, v, 2000);
      for (auto& r : v) {
        auto u = ws_.Stub(r.file);
        if (!u || r.decl >= u->decls.size() || IsMaker(u->decls[r.decl].kind)) continue;
        const string a = Around(*u, r.decl);
        if (!around.count(a) || (a.empty() && !top)) continue;
        const bool sameDir = dirs.count(Lower(PathParent(ws_.PathOf(r.file)))) > 0;
        if ((l_ == Tongue::GO || l_ == Tongue::RS || (l_ == Tongue::JAVA && a.empty())) && !sameDir) continue;
        if (l_ == Tongue::RS && a.empty()) continue;  // (another module)
        SrcP d = Load(r.file);
        Warn(Format(L"%s 第 %d 行已有同名的%s '%s'", Rel(r.file).c_str(), d ? d->Line(u->decls[r.decl].nameSpan.pos) : 0, KindText(u->decls[r.decl].kind, u->decls[r.decl].flags).c_str(), nw.c_str()));
        if (warnings_.size() > had + 5) break;
      }
    }
    if (warnings_.size() == had) Captured(nw);
    // what else can be seen under the new name where the old one is used: inherited, from an import, built in
    if (warnings_.size() == had && l_ != Tongue::CPP) {
      if (bare.size() > 40) bare.resize(40);
      for (auto& [f, p] : bare) {
        if (Stopped() || Late()) return;
        Query k = q_;
        k.file = f, k.pos = p;
        std::vector<Target> v;
        sema_.Members(k, v, 20000);
        for (auto& t : v) {
          if (t.ident != new_) continue;
          const bool lib = t.file == kNone || Foreign(t.file);
          if (lib && l_ != Tongue::GO && l_ != Tongue::PY) continue;
          Warn(lib ? L"会遮住内置或库中的 '" + nw + L"'" : Rel(f) + L" 中已经能看到另一个 '" + nw + L"' (" + Cut(Widen(t.label)) + L")");
          return;
        }
      }
    }
  }

  // The new name is used already, for something else, where what is renamed can be seen: those places would lead here.
  void Captured(const wstring& nw) {
    if (Predeclared(new_) && !IsMember(kind_)) return Warn(L"会遮住内置的 '" + nw + L"'");
    const bool member = IsMember(kind_);
    if (kind_ == DeclKind::Namespace || (member && (l_ == Tongue::TS || l_ == Tongue::PY || l_ == Tongue::GO || l_ == Tongue::RS))) return;  // (always behind a dot)
    const bool onlyType = l_ == Tongue::TS && (kind_ == DeclKind::Interface || kind_ == DeclKind::TypeAlias);
    const bool type = IsType(kind_);
    for (auto& [f, m] : occ_) {
      SrcP d = Load(f);
      if (!d) continue;
      const Unit& u = d->U();
      std::vector<Span> in;  // a member: the types it is written in without anything in front
      bool seen = false;
      for (auto& [p, o] : m) {
        if (o.mark != Mark::Sure || !o.to.empty() || (!o.decl && Qualified(*d, p))) continue;
        seen = true;
        if (!member) break;
        const Decl* t = nullptr;
        for (auto& x : u.decls)
          if (IsType(x.kind) && x.span.has(p) && (!t || x.span.len < t->span.len)) t = &x;
        if (t && std::none_of(in.begin(), in.end(), [&](Span s) { return s.pos == t->span.pos; })) in.push_back(t->span);
      }
      if (!seen) continue;
      for (const Ref& r : u.refs) {
        const bool value = r.kind == RefKind::Expr && u.exprs[r.id].kind == ExprKind::Name, asType = r.kind == RefKind::Type && u.types[r.id].kind == TypeKind::Name;
        if (!(value && !onlyType) && !(asType && type)) continue;
        const Span b = Bare(d->T(), r.span);
        if (d->At(b) != new_ || Qualified(*d, r.span.pos)) continue;
        if (member && std::none_of(in.begin(), in.end(), [&](Span s) { return s.has(b.pos); })) continue;
        if (Stopped() || Late()) return;
        bool nearer = false;  // (what is declared further in stays what is meant there)
        for (auto& t : Defs(f, b.pos)) {
          Decl k;
          k.kind = t.kind, k.flags = t.flags;
          nearer |= t.file == f && (InFunction(k) || (!member && IsMember(t.kind)));
        }
        if (nearer) continue;
        return Warn(Format(L"%s 第 %d 行已经用到另一个 '%s'，重命名后可能会指向这个%s", Rel(f).c_str(), d->Line(b.pos), nw.c_str(), KindText(kind_, 0).c_str()));
      }
    }
  }

  // ---------------------------------------------------------------- the plan
  static int Len16(sv t) { return t.empty() ? 0 : MultiByteToWideChar(CP_UTF8, 0, t.data(), (int)t.size(), nullptr, 0); }

  // What the place becomes; may take in more than the name.
  string Becomes(const Src& d, Occ& o, Span& span) {
    span = o.at;
    const sv t = d.At(o.at);
    if (!o.to.empty()) return o.to;
    if (l_ == Tongue::CS && t != s.name && t.size() + 9 == s.name.size())  // [Column] for ColumnAttribute
      return new_.size() > 9 && new_.ends_with("Attribute") ? new_.substr(0, new_.size() - 9) : new_;
    if (o.mark == Mark::Text) return new_;
    if (const uint32_t from = AnonymousFrom(d, o.at.pos); from != kNone && from <= o.at.pos) {
      span = {from, o.at.end() - from};
      return s.name + " = " + string(d.T().substr(from, o.at.pos - from)) + new_;
    }
    const Ref* r = d.RefFrom(o.at.pos);
    if (s.unknown || !r || !Brief(d, *r)) return new_;
    // { a }: does the member change, the variable, or both?
    bool member = o.prop, variable = false;
    if (r->kind == RefKind::Decl) variable = o.decl;
    if (members_ < 0) {
      members_ = 0;
      for (auto& [f, m] : occ_)
        for (auto& [p, x] : m) {
          if (!x.decl || members_) continue;
          SrcP g = Load(f);
          const Decl* y = g ? DeclAt(*g, p) : nullptr;
          members_ = y && IsMember(y->kind);
        }
    }
    const bool members = members_ > 0;
    bool said = false;
    for (auto& x : Defs(d.id, o.at.pos)) {
      if (x.file == kNone || !x.name.len) continue;
      SrcP g = Load(x.file);
      const Occ* h = g ? Has(x.file, Bare(g->T(), x.name).pos) : nullptr;
      const bool itself = x.file == d.id && x.name.pos == r->span.pos;
      if (IsMember(x.kind)) said |= !itself, member |= h && !itself && h->decl;
      else variable |= h && h->decl;
    }
    if (!member && !said && members && !variable) member = true;
    if (!member && !variable) {  // a new { a } can stand for a member that is only known through its type
      if (members) member = true;
      else return o.mark = Mark::Unsure, o.note = L"简写的成员，请检查", new_;
    }
    if (variable && Exports(d, o.at.pos)) member = true;
    if (member && variable) return new_;
    if (l_ == Tongue::RS && r->kind == RefKind::Decl) {  // S { ref mut a }
      uint32_t p = o.at.pos;
      if (p > 1 && d.T().substr(p - 2, 2) == "r#") p -= 2;
      for (int n = 0; n < 2; n++) {
        uint32_t e = p;
        while (e && (d.T()[e - 1] == ' ' || d.T()[e - 1] == '\t')) e--;
        uint32_t b = e;
        while (b && WordByte(d.T()[b - 1])) b--;
        const sv w = d.T().substr(b, e - b);
        if (w != "ref" && w != "mut") break;
        p = b;
      }
      span = {p, o.at.end() - p};
    }
    const string left = string(d.T().substr(span.pos, o.at.pos - span.pos));
    return member ? new_ + ": " + left + string(s.name) : string(s.name) + ": " + left + new_;
  }

  // module.exports = { a }: other files get the variable by the member's name, and those places change with it.
  bool Exports(const Src& d, uint32_t pos) const {
    if (l_ != Tongue::TS) return false;
    for (auto [a, b] = d.decls.equal_range(pos); a != b; ++a) {
      const Decl& x = d.U().decls[a->second];
      if (x.kind != DeclKind::Property || x.parent == kNone || d.U().decls[x.parent].kind != DeclKind::Object) continue;
      sv t = d.T().substr(0, d.U().decls[x.parent].span.pos);
      auto trim = [&] {
        while (!t.empty() && (unsigned char)t.back() <= ' ') t.remove_suffix(1);
      };
      trim();
      if (!t.ends_with("=")) return false;
      t.remove_suffix(1);
      trim();
      return t.ends_with("module.exports");
    }
    return false;
  }

  void Build(Plan& p) {
    std::vector<File> files;
    int off = 0;
    for (auto& [f, m] : occ_) {
      if (m.empty()) continue;
      SrcP d = Load(f);
      if (!d) continue;
      File x;
      x.path = d->path, x.hash = Hash(d->T());
      const DWORD a = GetFileAttributesW(d->path.c_str());
      if (Foreign(f)) x.blocked = L"库文件，不会修改";
      else if (a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_READONLY) x.blocked = L"只读文件，不会修改";
      for (auto& [pos, o] : m) {
        Span sp;
        const string with = Becomes(*d, o, sp);
        const int li = d->Line(sp.pos);
        const uint32_t ls = d->starts[li - 1];
        const uint32_t le = (size_t)li < d->starts.size() ? d->starts[li] : (uint32_t)d->T().size();
        Place y;
        y.line = li, y.col = Len16(d->T().substr(ls, sp.pos - ls)), y.pos = sp.pos, y.len8 = sp.len;
        y.text = Widen(d->At(sp)), y.with = Widen(with), y.len = (int)y.text.size();
        y.mark = o.mark, y.decl = o.decl, y.note = o.note;
        y.on = o.mark == Mark::Sure && x.blocked.empty();
        off += o.mark == Mark::Sure && !x.blocked.empty();
        p.texts += o.mark == Mark::Text;
        // the line around it
        wstring line = Widen(d->T().substr(ls, std::min(le - ls, 20000u)));
        while (!line.empty() && (line.back() == L'\n' || line.back() == L'\r')) line.pop_back();
        size_t start = 0, col = std::min<size_t>(y.col, line.size());
        while (start < col && (line[start] == L' ' || line[start] == L'\t')) start++;
        const bool cut = col - start > 40;
        if (cut) start = col - 24;
        y.preview = (cut ? L"…" : L"") + line.substr(start, 250);
        std::replace(y.preview.begin(), y.preview.end(), L'\t', L' ');
        y.pvStart = (int)(col - start) + cut;
        x.places.push_back(std::move(y));
      }
      files.push_back(std::move(x));
    }
    if (off) Warn(Format(L"%d 处在只读或库文件中，不会修改：重命名后那里会找不到它", off));
    const wstring here = ws_.PathOf(q_.file);
    auto rank = [&](const File& f) {
      const bool sure = std::any_of(f.places.begin(), f.places.end(), [](const Place& x) { return x.mark == Mark::Sure; });
      return IEq(f.path, here) ? 0 : sure ? 1 : 2;
    };
    std::sort(files.begin(), files.end(), [&](const File& a, const File& b) {
      const int x = rank(a), y = rank(b);
      return x != y ? x < y : Lower(a.path) < Lower(b.path);
    });
    const size_t all = files.size();
    OnePerFile(files, p.also);
    if (files.size() != all) {
      p.texts = 0;
      for (auto& f : files) p.texts += (int)std::count_if(f.places.begin(), f.places.end(), [](const Place& x) { return x.mark == Mark::Text; });
    }
    if (!s.unknown)
      for (auto& f : files) f.collapsed = rank(f) == 2;
    if (files.empty()) return Refuse(L"没有找到 '" + Widen(s.name) + L"' 的引用");
    p.files = std::move(files);
  }

  // A folder link inside of the workspace shows the same file under two paths: it is changed once.
  static void OnePerFile(std::vector<File>& files, std::vector<wstring>& also) {
    std::map<std::pair<uint64_t, wstring>, std::vector<size_t>> same;
    for (size_t i = 0; i < files.size(); i++) same[{files[i].hash, Lower(PathName(files[i].path))}].push_back(i);
    std::vector<char> drop(files.size());
    for (auto& [key, v] : same) {
      std::set<wstring> seen;
      if (v.size() > 1)
        for (size_t i : v) drop[i] = !seen.insert(Lower(RealPath(files[i].path))).second;
    }
    size_t n = 0;
    for (size_t i = 0; i < files.size(); i++)
      if (!drop[i]) {
        if (n != i) files[n] = std::move(files[i]);
        n++;
      } else {
        also.push_back(files[i].path);
      }
    files.resize(n);
  }
  static wstring RealPath(const wstring& path) {
    wstring real = path;
    const HANDLE h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return real;
    wchar_t buf[2048];
    if (const DWORD n = GetFinalPathNameByHandleW(h, buf, 2048, FILE_NAME_NORMALIZED); n && n < 2048) real.assign(buf, n);
    CloseHandle(h);
    return real;
  }

  // Java: a public class is in the file of its name.
  void Move(Plan& p) {
    if ((l_ != Tongue::JAVA && l_ != Tongue::CS) || !IsType(kind_) || s.unknown || s.alias || s.local) return;
    for (auto& [f, m] : occ_)
      for (auto& [pos, o] : m) {
        SrcP d = o.decl ? Load(f) : nullptr;
        const Decl* x = d ? DeclAt(*d, pos) : nullptr;
        if (!x || !IsType(x->kind) || (x->parent != kNone && d->U().decls[x->parent].kind != DeclKind::Namespace)) continue;
        const wstring name = PathName(d->path), ext = l_ == Tongue::JAVA ? L".java" : L".cs";
        if (!IEq(name, Widen(s.name) + ext)) continue;
        const wstring to = PathJoin(PathParent(d->path), Widen(new_) + ext);
        const bool must = l_ == Tongue::JAVA && !(x->flags & (F_Private | F_Protected | F_Internal));
        if (Exists(to) && !IEq(to, d->path)) {
          if (must) Warn(PathName(to) + L" 已存在：Java 的 public 类要在同名的文件中，需要另行处理");
          return;
        }
        p.moveFrom = d->path, p.moveTo = to, p.move = must;
        return;
      }
  }
  static bool Exists(const wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
};
}  // namespace

uint64_t Hash(sv t) {
  uint64_t h = 14695981039346656037ull ^ t.size();
  size_t i = 0;
  for (; i + 8 <= t.size(); i += 8) {
    uint64_t w;
    memcpy(&w, t.data() + i, 8);
    h = (h ^ w) * 1099511628211ull;
    h ^= h >> 29;
  }
  for (; i < t.size(); i++) h = (h ^ (unsigned char)t[i]) * 1099511628211ull;
  return h ^ (h >> 32);
}

void Look(const Semantics& sema, const index::IndexWorkspace& ws, const Query& q, Subject& out) {
  Engine e(sema, ws, q);
  e.Look();
  out = std::move(e.s);
}

void Find(const Semantics& sema, const index::IndexWorkspace& ws, const Query& q, const string& newName, Plan& out) {
  try {
    Engine e(sema, ws, q);
    e.Find(newName, out);
  } catch (const std::bad_alloc&) {  // (the job tells)
    throw;
  } catch (const std::exception&) {  // (a file that changes while it is read)
    out = {};
    out.refuse = L"查找引用时出错，未重命名";
  }
}

wstring CheckName(const wstring& path, const string& oldName, const string& nw) {
  static const std::unordered_set<sv> cs = {
      "abstract", "as", "base", "bool", "break", "byte", "case", "catch", "char", "checked", "class", "const", "continue", "decimal", "default", "delegate", "do", "double", "else", "enum", "event",
      "explicit", "extern", "false", "finally", "fixed", "float", "for", "foreach", "goto", "if", "implicit", "in", "int", "interface", "internal", "is", "lock", "long", "namespace", "new", "null",
      "object", "operator", "out", "override", "params", "private", "protected", "public", "readonly", "ref", "return", "sbyte", "sealed", "short", "sizeof", "stackalloc", "static", "string", "struct",
      "switch", "this", "throw", "true", "try", "typeof", "uint", "ulong", "unchecked", "unsafe", "ushort", "using", "virtual", "void", "volatile", "while"};
  static const std::unordered_set<sv> ts = {
      "break", "case", "catch", "class", "const", "continue", "debugger", "default", "delete", "do", "else", "enum", "export", "extends", "false", "finally", "for", "function", "if", "import", "in",
      "instanceof", "new", "null", "return", "super", "switch", "this", "throw", "true", "try", "typeof", "var", "void", "while", "with", "yield", "let", "static", "await", "implements", "interface",
      "package", "private", "protected", "public", "undefined", "arguments", "eval"};
  static const std::unordered_set<sv> cpp = {
      "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break", "case", "catch", "char", "char8_t", "char16_t", "char32_t", "class", "compl", "concept", "const",
      "consteval", "constexpr", "constinit", "const_cast", "continue", "co_await", "co_return", "co_yield", "decltype", "default", "delete", "do", "double", "dynamic_cast", "else", "enum", "explicit",
      "export", "extern", "false", "float", "for", "friend", "goto", "if", "inline", "int", "long", "mutable", "namespace", "new", "noexcept", "not", "not_eq", "nullptr", "operator", "or", "or_eq",
      "private", "protected", "public", "register", "reinterpret_cast", "requires", "return", "short", "signed", "sizeof", "static", "static_assert", "static_cast", "struct", "switch", "template",
      "this", "thread_local", "throw", "true", "try", "typedef", "typeid", "typename", "union", "unsigned", "using", "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq", "restrict"};
  static const std::unordered_set<sv> py = {"False", "None", "True", "and", "as", "assert", "async", "await", "break", "class", "continue", "def", "del", "elif", "else", "except", "finally", "for",
                                            "from", "global", "if", "import", "in", "is", "lambda", "nonlocal", "not", "or", "pass", "raise", "return", "try", "while", "with", "yield"};
  static const std::unordered_set<sv> go = {"break", "default", "func", "interface", "select", "case", "defer", "go", "map", "struct", "chan", "else", "goto", "package", "switch", "const",
                                            "fallthrough", "if", "range", "type", "continue", "for", "import", "return", "var", "_"};
  static const std::unordered_set<sv> java = {
      "abstract", "assert", "boolean", "break", "byte", "case", "catch", "char", "class", "const", "continue", "default", "do", "double", "else", "enum", "extends", "final", "finally", "float", "for",
      "goto", "if", "implements", "import", "instanceof", "int", "interface", "long", "native", "new", "package", "private", "protected", "public", "return", "short", "static", "strictfp", "super",
      "switch", "synchronized", "this", "throw", "throws", "transient", "try", "void", "volatile", "while", "true", "false", "null", "_"};
  static const std::unordered_set<sv> rs = {
      "as", "break", "const", "continue", "crate", "else", "enum", "extern", "false", "fn", "for", "if", "impl", "in", "let", "loop", "match", "mod", "move", "mut", "pub", "ref", "return", "self",
      "Self", "static", "struct", "super", "trait", "true", "type", "unsafe", "use", "where", "while", "async", "await", "dyn", "abstract", "become", "box", "do", "final", "macro", "override", "priv",
      "typeof", "unsized", "virtual", "yield", "try", "gen", "_"};
  const Tongue l = TongueOf(FrontendForPath(path));
  const std::unordered_set<sv>& words = l == Tongue::CS ? cs : l == Tongue::CPP ? cpp : l == Tongue::PY ? py : l == Tongue::GO ? go : l == Tongue::JAVA ? java : l == Tongue::RS ? rs : ts;
  const wstring w = Widen(nw), show = L"'" + w + L"'";
  const bool hash = !oldName.empty() && oldName[0] == '#';
  if (hash && !nw.starts_with("#")) return L"私有成员的名称要以 # 开头";
  const wstring body = hash ? w.substr(1) : w;
  bool ok = !body.empty() && !iswdigit(body[0]);
  for (size_t i = 0; i < body.size() && ok; i++) {
    const wchar_t c = body[i];
    WORD type = 0, more = 0;
    GetStringTypeW(CT_CTYPE1, &c, 1, &type);
    GetStringTypeW(CT_CTYPE3, &c, 1, &more);
    if (c < 0x80) ok &= iswalnum(c) || c == L'_' || (c == L'$' && (l == Tongue::TS || l == Tongue::JAVA));
    else if (i + 1 < body.size() && IS_SURROGATE_PAIR(c, body[i + 1])) {  // (letters of old scripts, ideographs; no emoji)
      const uint32_t u = 0x10000 + ((c - 0xD800u) << 10) + (body[++i] - 0xDC00u);
      ok &= u < 0x1F000 || (u >= 0x20000 && u < 0x40000);
    } else {
      ok &= !IS_HIGH_SURROGATE(c) && !IS_LOW_SURROGATE(c) && !(type & (C1_PUNCT | C1_SPACE | C1_CNTRL | C1_BLANK)) && (type & (C1_ALPHA | C1_DIGIT) || !(more & C3_SYMBOL));
      ok &= i || !(more & (C3_NONSPACING | C3_DIACRITIC)) || type & C1_ALPHA;  // (a mark needs a letter in front)
    }
  }
  if (!ok) return show + L" 不是有效的标识符";
  if (words.count(nw)) return show + L" 是关键字，不能用作名称";
  return {};
}

}  // namespace renaming
