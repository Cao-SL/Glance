// See lombok.h. The rules are those of Lombok 1.18 (its handlers and HandlerUtil), as far as a declaration shows them.
#pragma optimize("s", on)
#include "lombok.h"

#include <list>
#include <map>

#include "../../textio.h"
#include "parser.h"

namespace lang::java {

namespace {
enum LomKind : uint8_t {
  L_None, L_Getter, L_Setter, L_Data, L_Value, L_NoArgs, L_Required, L_AllArgs, L_Builder, L_With, L_ToString, L_Equals, L_NonNull, L_Singular,
  L_SuperBuilder, L_Accessors, L_Defaults, L_NonFinal, L_PackagePrivate, L_Utility, L_Tolerate, L_BuilderDefault,
  L_WithBy, L_Delegate, L_FieldNames, L_FieldInclude, L_FieldExclude, L_StdException, L_Lock,
  L_Log,  // and the kinds behind it: one per row of kLogs
};
struct LomName {
  const char *package, *name;
  uint8_t kind;
};
constexpr LomName kNames[] = {
    {"lombok", "Getter", L_Getter}, {"lombok", "Setter", L_Setter}, {"lombok", "Data", L_Data}, {"lombok", "Value", L_Value},
    {"lombok", "NoArgsConstructor", L_NoArgs}, {"lombok", "RequiredArgsConstructor", L_Required}, {"lombok", "AllArgsConstructor", L_AllArgs},
    {"lombok", "Builder", L_Builder}, {"lombok", "With", L_With}, {"lombok", "ToString", L_ToString}, {"lombok", "EqualsAndHashCode", L_Equals},
    {"lombok", "NonNull", L_NonNull}, {"lombok", "Singular", L_Singular}, {"lombok.Builder", "Default", L_BuilderDefault},
    {"lombok.experimental", "SuperBuilder", L_SuperBuilder}, {"lombok.experimental", "Accessors", L_Accessors}, {"lombok.experimental", "FieldDefaults", L_Defaults},
    {"lombok.experimental", "NonFinal", L_NonFinal}, {"lombok.experimental", "PackagePrivate", L_PackagePrivate}, {"lombok.experimental", "UtilityClass", L_Utility},
    {"lombok.experimental", "Tolerate", L_Tolerate}, {"lombok.experimental", "Wither", L_With}, {"lombok.experimental", "Builder", L_Builder},
    {"lombok.experimental", "Value", L_Value}, {"lombok", "Delegate", L_Delegate}, {"lombok.experimental", "Delegate", L_Delegate},
    {"lombok.experimental", "WithBy", L_WithBy}, {"lombok.experimental", "FieldNameConstants", L_FieldNames}, {"lombok.experimental.FieldNameConstants", "Include", L_FieldInclude},
    {"lombok.experimental.FieldNameConstants", "Exclude", L_FieldExclude}, {"lombok.experimental", "StandardException", L_StdException},
    {"lombok", "Synchronized", L_Lock}, {"lombok", "Locked", L_Lock}, {"lombok.Locked", "Read", L_Lock}, {"lombok.Locked", "Write", L_Lock}};
constexpr LomName kLogs[] = {  // `kind`: into kLogTypes
    {"lombok.extern.slf4j", "Slf4j", 0}, {"lombok.extern.java", "Log", 1}, {"lombok.extern.log4j", "Log4j2", 2}, {"lombok.extern.log4j", "Log4j", 3},
    {"lombok.extern.apachecommons", "CommonsLog", 4}, {"lombok.extern.slf4j", "XSlf4j", 5}, {"lombok.extern.jbosslog", "JBossLog", 6},
    {"lombok.extern.flogger", "Flogger", 7}, {"lombok", "CustomLog", 8}};
constexpr const char* kLogTypes[] = {"org.slf4j.Logger", "java.util.logging.Logger", "org.apache.logging.log4j.Logger", "org.apache.log4j.Logger",
                                     "org.apache.commons.logging.Log", "org.slf4j.ext.XLogger", "org.jboss.logging.Logger", "com.google.common.flogger.FluentLogger"};

using sv = std::string_view;
bool IsUpper(char c) { return c >= 'A' && c <= 'Z'; }
bool IsLowerCh(char c) { return c >= 'a' && c <= 'z'; }
bool SameName(sv a, sv b) {
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return (IsUpper(x) ? x | 32 : x) == (IsUpper(y) ? y | 32 : y); });
}
string LowerFirst(sv s) {
  string r(s);
  if (!r.empty() && IsUpper(r[0])) r[0] |= 32;
  return r;
}
string UpperFirst(sv s) {
  string r(s);
  if (!r.empty() && IsLowerCh(r[0])) r[0] &= ~32;
  return r;
}
// The name of one element of a collection ("" when it is not clear, which Lombok reports as an error or leaves to a list
// of words this one is a part of)
string Singular(const string& s) {
  static constexpr std::pair<const char*, const char*> kWords[] = {
      {"quizzes", "quiz"}, {"matrices", "matrix"}, {"indices", "index"}, {"vertices", "vertex"}, {"statuses", "status"}, {"aliases", "alias"},
      {"movies", "movie"}, {"buses", "bus"}, {"mice", "mouse"}, {"lice", "louse"}, {"news", ""}, {"series", ""}, {"species", ""}, {"people", "person"},
      {"children", "child"}, {"women", "woman"}, {"men", "man"}, {"data", ""}, {"axes", ""}, {"boxes", "box"}, {"heroes", "hero"}, {"potatoes", "potato"}};
  // the last word of a camel-case name
  size_t w = s.size();
  while (w && !IsUpper(s[w - 1])) w--;
  if (w) w--;
  const string head = s.substr(0, w), word = LowerFirst(s.substr(w));
  auto as = [&](string r) { return r.empty() ? r : head + (w < s.size() && IsUpper(s[w]) ? UpperFirst(r) : r); };
  for (auto& [many, one] : kWords)
    if (word == many) return as(one);
  auto ends = [&](const char* e) { return word.size() > strlen(e) + 1 && word.ends_with(e); };
  if (ends("ies")) return as(word.substr(0, word.size() - 3) + "y");
  if (ends("ches") || ends("shes") || ends("sses") || ends("xes")) return as(word.substr(0, word.size() - 2));
  if (ends("ss") || ends("us") || ends("is") || ends("ves") || ends("oes") || ends("ses") || ends("zes")) return {};
  if (ends("s")) return as(word.substr(0, word.size() - 1));
  return {};
}
}  // namespace

// Is the annotation whose name is at the tokens [a, b) one of Lombok's? By the imports: those of single types go first.
uint8_t Parser::LombokKind(uint32_t a, uint32_t b) const {
  string name;
  for (uint32_t i = a; i < b; i++) name += toks_[i].kind == T_Ident ? sv(u_.atoms[toks_[i].aux]) : sv(".");
  auto known = [](sv package, sv n) -> uint8_t {
    for (auto& k : kNames)
      if (n == k.name && package == k.package) return k.kind;
    for (size_t i = 0; i < std::size(kLogs); i++)
      if (n == kLogs[i].name && package == kLogs[i].package) return (uint8_t)(L_Log + i);
    return L_None;
  };
  auto whole = [&](sv n) {
    const size_t dot = n.rfind('.');
    return dot == sv::npos ? (uint8_t)L_None : known(n.substr(0, dot), n.substr(dot + 1));
  };
  if (name.starts_with("lombok.")) return whole(name);
  const size_t dot = name.find('.');
  const sv first = sv(name).substr(0, dot), rest = dot == string::npos ? sv() : sv(name).substr(dot);
  const sv last = sv(name).substr(name.rfind('.') + 1);
  const Import* one = nullptr;
  for (const Import& m : u_.imports)
    if (m.kind == ImportKind::Named && m.name && u_.atoms[m.name] == first) one = &m;
  // (Lombok takes the annotations of others for its own here)
  if (rest.empty() && (last == "NonNull" || last == "Nonnull")) return L_NonNull;
  if (rest.empty() && last == "NotNull") return one && u_.atoms[one->module].find("validation") == string::npos ? (uint8_t)L_NonNull : (uint8_t)L_None;
  if (one) return whole(u_.atoms[one->module] + "." + string(first) + string(rest));
  for (const Import& m : u_.imports)
    if (m.kind == ImportKind::Namespace && u_.atoms[m.module].starts_with("lombok"))
      if (const uint8_t k = whole(u_.atoms[m.module] + "." + name)) {
        // (a type of this file with the name goes before)
        for (const Decl& d : u_.decls)
          if (d.kind == DeclKind::Interface && u_.atoms[d.name] == first) return L_None;
        if (config_ && std::find(config_->own.begin(), config_->own.end(), first) != config_->own.end()) return L_None;
        return k;
      }
  return L_None;
}

void Parser::NoteAnnotation() {  // at '@'
  uint32_t z = i_ + 2;
  while (toks_[z].kind == T_Dot && toks_[z + 1].kind == T_Ident) z += 2;
  if (!lombok_ && u_.atoms[toks_[i_ + 1].aux] != "lombok") return;
  const uint8_t kind = LombokKind(i_ + 1, z);
  if (!kind) return;
  lombok_ = true;
  anns_.push_back({kind, i_, z - 1, toks_[z].kind == T_LParen && BehindPair(z) ? z : 0});
}

// ---------------------------------------------------------------- adding the declarations
class Lombok {
 public:
  Lombok(Parser& p, const LombokConfig& c) : p_(p), u_(p.u_), conf_(c) {}
  void Run();
  std::vector<Span> Texts(uint32_t field) const;

 private:
  using Ann = Parser::LomAnn;
  using Noted = Parser::LomNoted;
  enum Level : uint8_t { Public, Protected, Package, Private, Never };
  struct Var {
    DeclId decl = kNone;
    const Noted* note = nullptr;
    string plain;      // the name without a prefix; empty: it has none of the prefixes
    bool init = false;
    Span name;
    TypeId type = 0;
    uint32_t flags = 0;
  };
  struct Had {
    string name;
    uint32_t min, max;
  };
  struct Cls {  // the type worked on
    DeclId decl = kNone;
    const Noted* note = nullptr;
    std::vector<Var> vars;
    std::vector<Had> methods;
    std::vector<DeclId> params;
    bool constructor = false;  // one is written
  };

  const Decl& D(DeclId d) const { return u_.decls[d]; }
  string Name(DeclId d) const { return u_.atoms[u_.decls[d].name]; }
  const Ann* Of(const Noted* n, uint8_t kind, uint8_t to = 0) const {
    if (n)
      for (uint32_t i = 0; i < n->count; i++)
        if (const Ann& a = p_.anns_[n->first + i]; a.kind == kind || (to && a.kind >= kind && a.kind <= to)) return &a;
    return nullptr;
  }
  const Noted* NoteOf(DeclId d) const {
    auto it = notes_.find(d);
    return it == notes_.end() ? nullptr : &p_.noted_[it->second];
  }

  // ---- the arguments of an annotation
  struct Arg {
    uint32_t a = 0, b = 0;  // tokens
    explicit operator bool() const { return b > a; }
  };
  Arg ArgOf(const Ann& n, sv name) const {
    if (!n.args) return {};
    const auto& t = p_.toks_;
    const uint32_t end = t[n.args].aux;
    for (uint32_t i = n.args + 1; i < end;) {
      const bool named = t[i].kind == T_Ident && t[i + 1].kind == T_Eq;
      const sv key = named ? sv(u_.atoms[t[i].aux]) : sv("value");
      if (named) i += 2;
      const uint32_t from = i;
      while (i < end && t[i].kind != T_Comma) i = t[i].kind == T_LParen || t[i].kind == T_LBrace || t[i].kind == T_LBracket ? std::max(i + 1, std::min(p_.Behind(i), end)) : i + 1;
      if (key == name) return {from, i};
      i++;
    }
    return {};
  }
  Level LevelOf(const Ann& n, sv name = "value") const {
    const Arg a = ArgOf(n, name);
    if (!a || p_.toks_[a.b - 1].kind != T_Ident) return Public;
    const sv s = u_.atoms[p_.toks_[a.b - 1].aux];
    return s == "NONE" ? Never : s == "PRIVATE" ? Private : s == "PROTECTED" ? Protected : s == "PACKAGE" || s == "MODULE" ? Package : Public;
  }
  int8_t Flag(const Ann* n, sv name) const {  // -1: not there
    const Arg a = n ? ArgOf(*n, name) : Arg{};
    if (!a || a.b != a.a + 1) return -1;
    return p_.Reserved(p_.toks_[a.a], K_true) ? 1 : p_.Reserved(p_.toks_[a.a], K_false) ? 0 : -1;
  }
  // false: it is there, but not as a plain string
  bool Text(const Ann& n, sv name, string& out) const {
    const Arg a = ArgOf(n, name);
    if (!a) return true;
    if (a.b != a.a + 1) return false;
    return Literal(a.a, out);
  }
  bool Literal(uint32_t i, string& out) const {
    const Token& t = p_.toks_[i];
    const sv s = p_.text_.substr(t.pos, t.len);
    if (t.kind != T_String || s.size() < 2 || s.starts_with("\"\"\"") || s.find('\\') != sv::npos || s.back() != '"') return false;
    out = s.substr(1, s.size() - 2);
    return true;
  }

  // ---- @Accessors: what the field says, then the types around it, then the configuration
  struct Style {
    bool fluent = false, chain = false;
    std::vector<string> prefix;
  };
  Style StyleOf(DeclId type, const Noted* field) const {
    int8_t fluent = -1, chain = -1;
    bool prefix = false;
    Style s;
    auto look = [&](const Noted* n) {
      const Ann* a = Of(n, L_Accessors);
      if (!a) return;
      if (fluent < 0) fluent = Flag(a, "fluent");
      if (chain < 0) chain = Flag(a, "chain");
      if (const Arg x = ArgOf(*a, "prefix"); x && !prefix) {
        prefix = true;
        string t;
        for (uint32_t i = x.a; i < x.b; i++)
          if (Literal(i, t)) s.prefix.push_back(t);
      }
    };
    look(field);
    for (DeclId d = type; d != kNone; d = D(d).parent) look(NoteOf(d));
    if (fluent < 0) fluent = conf_.fluent;
    if (chain < 0) chain = conf_.chain;
    if (!prefix) s.prefix = conf_.prefix;
    s.fluent = fluent == 1, s.chain = chain < 0 ? s.fluent : chain == 1;
    return s;
  }
  static string WithoutPrefix(const string& name, const std::vector<string>& prefix) {
    if (prefix.empty()) return name;
    for (auto& p : prefix) {
      if (p.empty()) return name;
      if (name.size() <= p.size() || !name.starts_with(p)) continue;
      const char next = name[p.size()], last = p.back();
      if ((IsUpper(last) || IsLowerCh(last)) && IsLowerCh(next)) continue;
      return LowerFirst(sv(name).substr(p.size()));
    }
    return {};
  }
  string Capital(sv s) const {
    if (conf_.beanSpec && s.size() > 1 && IsUpper(s[1])) return string(s);
    return UpperFirst(s);
  }
  bool IsBool(TypeId t) const { return !conf_.noIsPrefix && u_.types[t].kind == TypeKind::Prim && u_.atoms[u_.types[t].name] == "boolean"; }
  static bool HasIs(sv n) { return n.size() > 2 && n.starts_with("is") && !IsLowerCh(n[2]); }
  string Accessor(const string& plain, const char* prefix, const char* ifBool, bool isBool) const {
    if (isBool && HasIs(plain)) return ifBool + plain.substr(2);
    return (isBool ? ifBool : prefix) + Capital(plain);
  }
  // Every name that keeps the accessor from being made
  std::vector<string> Names(const string& plain, const char* prefix, const char* ifBool, bool isBool, bool fluent) const {
    std::vector<string> r;
    std::vector<string> base{plain};
    if (isBool && HasIs(plain)) base.push_back(fluent ? LowerFirst(plain.substr(2)) : plain.substr(2));
    for (auto& b : base)
      if (fluent) r.push_back(b);
      else r.push_back(prefix + Capital(b)), r.push_back(ifBool + Capital(b));
    return r;
  }
  static bool Has(const std::vector<Had>& m, sv name, int count) {
    return std::any_of(m.begin(), m.end(), [&](const Had& h) { return SameName(h.name, name) && (count < 0 || ((uint32_t)count >= h.min && (uint32_t)count <= h.max)); });
  }

  // ---- making types
  TypeId NewType(TypeKind k, const string& name, uint32_t at = 0) {
    const Atom a = p_.in_.Str(name);
    Type& t = u_.types.emplace_back();
    t.kind = k, t.name = a, t.nameSpan.pos = t.span.pos = at;
    return (TypeId)u_.types.size() - 1;
  }
  List Args(const std::vector<uint32_t>& v) {
    List l{(uint32_t)u_.lists.size(), (uint32_t)v.size()};
    u_.lists.insert(u_.lists.end(), v.begin(), v.end());
    return l;
  }
  TypeId Known(const string& name) {  // a primitive type, or one with its package
    TypeId& t = known_[name];
    if (t) return t;
    if (name.find('.') == string::npos) return t = NewType(TypeKind::Prim, name);
    TypeId left = 0;
    for (size_t i = 0; i < name.size();) {
      const size_t z = std::min(name.find('.', i), name.size());
      const TypeId x = NewType(left ? TypeKind::Qualified : TypeKind::Name, name.substr(i, z - i));
      u_.types[x].a = left, left = x, i = z + 1;
    }
    return t = left;
  }
  TypeId Generic(const string& name, const std::vector<uint32_t>& args) {
    const TypeId k = Known(name), t = NewType(TypeKind::Qualified, name.substr(name.rfind('.') + 1));
    const List l = Args(args);
    u_.types[t].a = u_.types[k].a, u_.types[t].args = l;
    return t;
  }
  TypeId NameOf(DeclId d) {  // of a declaration that is written
    TypeId t = NewType(TypeKind::Name, Name(d), D(d).nameSpan.pos);
    u_.types[t].nameSpan = u_.types[t].span = D(d).nameSpan;
    return t;
  }
  TypeId Self(DeclId type, const std::vector<DeclId>& params) {
    std::vector<uint32_t> a;
    for (DeclId x : params) a.push_back(NameOf(x));
    const TypeId t = NameOf(type);
    if (!a.empty()) {
      const List l = Args(a);
      u_.types[t].args = l;
    }
    return t;
  }
  TypeId Wild(TypeId bound, const char* how = "extends") {
    const TypeId t = NewType(TypeKind::Other, bound ? how : "");
    if (bound) {
      const List l = Args({bound});
      u_.types[t].args = l;
    }
    return t;
  }

  // What a with...By takes: the function type for the kind of value
  TypeId Changer(TypeId of) {
    if (u_.types[of].kind != TypeKind::Prim) return Generic("java.util.function.Function", {Wild(of, "super"), Wild(of)});
    const string p = u_.atoms[u_.types[of].name];
    if (p == "boolean") return Generic("java.util.function.UnaryOperator", {Known("java.lang.Boolean")});
    return Known(p == "long" ? "java.util.function.LongUnaryOperator" : p == "float" || p == "double" ? "java.util.function.DoubleUnaryOperator" : "java.util.function.IntUnaryOperator");
  }

  // ---- making declarations
  static uint32_t Access(Level l) { return l == Private ? F_Private : l == Protected ? F_Protected : l == Package ? F_Internal : 0; }
  Span Whole(const Ann& n) const { return {p_.toks_[n.at].pos, (n.args ? p_.toks_[p_.toks_[n.args].aux].end() : p_.toks_[n.name].end()) - p_.toks_[n.at].pos}; }
  Span AnnName(const Ann& n) const { return Parser::SpanOf(p_.toks_[n.name]); }
  DeclId Add(DeclKind k, const string& name, DeclId parent, uint32_t flags, TypeId type, Span at, Span whole, const Ann& from) {
    const Atom a = p_.in_.Str(name);
    const DeclId id = (DeclId)u_.decls.size();
    Decl& d = u_.decls.emplace_back();
    d.kind = k, d.flags = flags | F_Implicit | F_Generator, d.name = a, d.parent = parent, d.type = type, d.nameSpan = at, d.span = whole, d.doc = Whole(from);
    return id;
  }
  struct Par {
    string name;
    TypeId type;
    Span at;
  };
  DeclId Method(std::vector<Had>& had, const string& name, DeclId parent, uint32_t flags, TypeId type, Span at, Span whole, const Ann& from, const std::vector<Par>& params = {},
                const std::vector<DeclId>& typeParams = {}) {
    const DeclId f = Add(DeclKind::Method, name, parent, flags, type, at, whole, from);
    CopyParams(f, typeParams, from);
    AddParams(f, params, from);
    had.push_back({name, (uint32_t)params.size(), (uint32_t)params.size()});
    return f;
  }
  void AddParams(DeclId f, const std::vector<Par>& params, const Ann& from) {
    uint16_t n = 0;
    for (auto& p : params) {
      const DeclId d = Add(DeclKind::Param, p.name, f, F_Local, p.type, p.at, p.at.len ? p.at : AnnName(from), from);
      u_.decls[d].paramIndex = n++;
    }
  }
  void CopyParams(DeclId to, const std::vector<DeclId>& params, const Ann& from) {
    uint16_t n = 0;
    for (DeclId x : params) {
      const Decl o = D(x);
      const DeclId d = Add(DeclKind::TypeParam, Name(x), to, 0, 0, o.nameSpan, o.span, from);
      u_.decls[d].bases = o.bases, u_.decls[d].paramIndex = n++;
    }
  }

  void Class(Cls& c);
  void Delegate(DeclId d, const Ann& a);
  void Constants(Cls& c, const Ann& a);
  void Modifiers(Cls& c);
  void Accessors(Cls& c);
  void Constructors(Cls& c);
  void MakeConstructor(Cls& c, const Ann& from, Level level, const std::vector<const Var*>& vars, const string& factory);
  void Builder(Cls& c, const Ann& from, DeclId fn);
  void SingularSetters(std::vector<Had>& had, DeclId builder, TypeId self, uint32_t access, const Var& v, const Ann& s, const string& prefix, const Ann& from);
  Var VarOf(DeclId d, DeclId type) const {
    Var v;
    v.decl = d, v.note = NoteOf(d), v.name = D(d).nameSpan, v.type = D(d).type, v.flags = D(d).flags;
    v.init = v.note && v.note->init;
    v.plain = WithoutPrefix(Name(d), StyleOf(type, v.note).prefix);
    return v;
  }
  bool Taken(const Var& v) const {  // by a constructor or a builder with all fields
    return !(v.flags & F_Static) && !Name(v.decl).starts_with("$") && !(v.flags & F_Readonly && v.init && !Of(v.note, L_BuilderDefault));
  }

  Parser& p_;
  Unit& u_;
  const LombokConfig& conf_;
  std::unordered_map<DeclId, uint32_t> notes_;
  std::unordered_map<string, TypeId> known_;
};

void Lombok::Run() {
  for (uint32_t i = 0; i < p_.noted_.size(); i++) notes_[p_.noted_[i].decl] = i;
  // the types something is made in: with an annotation themselves, or on a member
  std::vector<Cls> all;
  std::unordered_map<DeclId, size_t> at;
  auto want = [&](DeclId t) {
    if (t == kNone || at.count(t)) return;
    const DeclKind k = D(t).kind;
    if (k != DeclKind::Class && k != DeclKind::Enum) return;
    at[t] = all.size();
    Cls c;
    c.decl = t, c.note = NoteOf(t);
    all.push_back(std::move(c));
  };
  for (auto& n : p_.noted_) {
    const Decl& d = D(n.decl);
    if (d.kind == DeclKind::Class || d.kind == DeclKind::Enum) {
      for (uint32_t i = 0; i < n.count; i++)
        if (const uint8_t k = p_.anns_[n.first + i].kind; k != L_Accessors && k != L_NonFinal && k != L_Lock) {
          want(n.decl);
          break;
        }
    } else if (d.kind == DeclKind::Field ? Of(&n, L_Getter, L_Setter) || Of(&n, L_With) || Of(&n, L_WithBy) || Of(&n, L_Delegate) : d.kind == DeclKind::Method && Of(&n, L_Delegate) ? true : (d.kind == DeclKind::Method || d.kind == DeclKind::Constructor) && Of(&n, L_Builder)) {
      want(d.parent);
    }
  }
  if (all.empty()) return;
  std::unordered_map<DeclId, uint32_t> counts;  // of the parameters
  std::unordered_set<DeclId> rest;
  const size_t n = u_.decls.size();
  for (DeclId i = 0; i < n; i++)
    if (const Decl& d = D(i); d.kind == DeclKind::Param && d.parent != kNone) {
      counts[d.parent]++;
      if (d.flags & F_Rest) rest.insert(d.parent);
    }
  for (DeclId i = 0; i < n; i++) {
    const Decl& d = D(i);
    const auto it = d.parent == kNone ? at.end() : at.find(d.parent);
    if (it == at.end()) continue;
    Cls& c = all[it->second];
    if (d.kind == DeclKind::TypeParam) c.params.push_back(i);
    if (d.kind == DeclKind::Constructor && !(d.flags & F_Implicit) && !Of(NoteOf(i), L_Tolerate)) c.constructor = true;
    if (d.kind == DeclKind::Method && !(d.flags & F_Implicit) && !Of(NoteOf(i), L_Tolerate)) {
      const uint32_t k = counts.count(i) ? counts[i] : 0;
      c.methods.push_back({Name(i), rest.count(i) ? k - 1 : k, rest.count(i) ? 1000 : k});
    }
  }
  for (Cls& c : all) Class(c);
}

// The types named as X.class or { X.class, p.Y.class } go into `bases`.
void Lombok::Delegate(DeclId of, const Ann& a) {
  const Decl m = D(of);
  if (m.flags & F_Static || !m.type) return;
  std::vector<uint32_t> types;
  size_t count = 0;
  for (const char* key : {"types", "excludes"}) {
    const Arg x = ArgOf(a, key);
    for (uint32_t i = x.a; i < x.b; i++) {
      if (p_.toks_[i].kind != T_Ident) continue;
      TypeId t = 0;
      for (const uint32_t start = p_.toks_[i].pos; i < x.b && p_.toks_[i].kind == T_Ident; i += 2) {
        const TypeId n = NewType(t ? TypeKind::Qualified : TypeKind::Name, string(u_.atoms[p_.toks_[i].aux]));
        Type& y = u_.types[n];
        y.a = t, y.nameSpan = Parser::SpanOf(p_.toks_[i]), y.span = {start, y.nameSpan.end() - start};
        t = n;
        if (p_.toks_[i + 1].kind != T_Dot) break;
      }
      types.push_back(t);
    }
    if (key[0] == 't') count = types.size();
  }
  const DeclId d = Add(DeclKind::Event, {}, m.parent, 0, m.type, m.nameSpan, m.span, a);
  const List l = Args(types);
  u_.decls[d].bases = l, u_.decls[d].paramIndex = (uint16_t)count;
}

// @FieldNameConstants: class Fields { public static final String name = "name"; }, or an enum with these names
void Lombok::Constants(Cls& c, const Ann& from) {
  const Level level = LevelOf(from, "level");
  string cls = conf_.constants;
  if (level == Never || !Text(from, "innerTypeName", cls)) return;
  if (cls.empty()) cls = conf_.constants;
  const bool asEnum = Flag(&from, "asEnum") == 1, only = Flag(&from, "onlyExplicitlyIncluded") == 1;
  const size_t n = u_.decls.size();
  DeclId in = kNone;  // (one that is written is filled up)
  for (DeclId i = c.decl + 1; i < n && in == kNone; i++)
    if (D(i).parent == c.decl && (D(i).kind == DeclKind::Class || D(i).kind == DeclKind::Enum) && Name(i) == cls) in = i;
  if (in != kNone && (D(in).kind == DeclKind::Enum) != asEnum) return;
  std::vector<string> had;
  for (DeclId i = in; i < n; i++)
    if (D(i).parent == in && (D(i).kind == DeclKind::Field || D(i).kind == DeclKind::EnumMember)) had.push_back(Name(i));
  if (in == kNone) {
    in = Add(asEnum ? DeclKind::Enum : DeclKind::Class, cls, c.decl, F_Static | F_Readonly | Access(level), 0, AnnName(from), Whole(from), from);
    if (!asEnum) Add(DeclKind::Constructor, cls, in, F_Private, 0, AnnName(from), Whole(from), from);
  }
  for (const Var& v : c.vars) {
    if (Of(v.note, L_FieldExclude) || (!Of(v.note, L_FieldInclude) && (only || v.flags & F_Static || Name(v.decl).starts_with("$")))) continue;
    string name = Name(v.decl);
    if (conf_.upperConstants) {  // userName: USER_NAME
      string up;
      for (char x : name) {
        if (IsUpper(x) && !up.empty() && up.back() != '_') up += '_';
        up += IsLowerCh(x) ? (char)(x & ~32) : x;
      }
      name = up;
    }
    if (std::find(had.begin(), had.end(), name) != had.end()) continue;
    if (asEnum) Add(DeclKind::EnumMember, name, in, F_Static | F_Readonly, 0, v.name, D(v.decl).span, from);
    else Add(DeclKind::Field, name, in, F_Static | F_Readonly | F_Const, Known("java.lang.String"), v.name, D(v.decl).span, from);
  }
}

void Lombok::Class(Cls& c) {
  Modifiers(c);
  const size_t n = u_.decls.size();
  for (DeclId i = c.decl + 1; i < n; i++)
    if (D(i).parent == c.decl && D(i).kind == DeclKind::Field && !(D(i).flags & F_Generator)) c.vars.push_back(VarOf(i, c.decl));
  Accessors(c);
  if (D(c.decl).kind == DeclKind::Class && !(D(c.decl).flags & F_Record)) {
    const Ann *data = Of(c.note, L_Data), *value = Of(c.note, L_Value), *both = data ? data : value;
    const Ann *text = Of(c.note, L_ToString), *equals = Of(c.note, L_Equals);
    if (text || both)
      if (const Ann& a = text ? *text : *both; !Has(c.methods, "toString", 0)) Method(c.methods, "toString", c.decl, 0, Known("java.lang.String"), AnnName(a), Whole(a), a);
    if ((equals || both) && !Has(c.methods, "equals", 1) && !Has(c.methods, "hashCode", 0)) {
      const Ann& a = equals ? *equals : *both;
      Method(c.methods, "equals", c.decl, 0, Known("boolean"), AnnName(a), Whole(a), a, {{"o", Known("java.lang.Object"), {}}});
      if ((!(D(c.decl).flags & F_Readonly) || D(c.decl).type) && !Has(c.methods, "canEqual", 1))
        Method(c.methods, "canEqual", c.decl, F_Protected, Known("boolean"), AnnName(a), Whole(a), a, {{"other", Known("java.lang.Object"), {}}});
      Method(c.methods, "hashCode", c.decl, 0, Known("int"), AnnName(a), Whole(a), a);
    }
  }
  if (c.note)
    for (uint32_t i = 0; i < c.note->count; i++) {
      const Ann& a = p_.anns_[c.note->first + i];
      if (a.kind < L_Log || a.kind >= L_Log + std::size(kLogs)) continue;
      const uint8_t k = kLogs[a.kind - L_Log].kind;
      const Level l = LevelOf(a, "access");
      const bool given = (bool)ArgOf(a, "access");
      if (l == Never || (k == 8 && conf_.customLog.empty())) continue;
      if (std::any_of(c.vars.begin(), c.vars.end(), [&](const Var& v) { return Name(v.decl) == conf_.logField; })) continue;
      Add(DeclKind::Field, conf_.logField, c.decl, (conf_.logStatic ? F_Static : 0) | F_Readonly | Access(given ? l : Private), Known(k == 8 ? conf_.customLog : kLogTypes[k]), AnnName(a), Whole(a), a);
      break;
    }
  Constructors(c);
  if (const Ann* e = Of(c.note, L_StdException); e && D(c.decl).kind == DeclKind::Class && !(D(c.decl).flags & F_Record)) {
    const Level l = LevelOf(*e, "access");
    const Span name = D(c.decl).nameSpan;
    const uint32_t start = p_.toks_[e->at].pos;
    const Par text{"message", Known("java.lang.String"), {}}, cause{"cause", Known("java.lang.Throwable"), {}};
    if (l != Never)
      for (auto& v : std::initializer_list<std::vector<Par>>{{}, {text}, {cause}, {text, cause}})  // (the resolver leaves out what is written)
        AddParams(Add(DeclKind::Constructor, Name(c.decl), c.decl, Access(l), 0, name, {start, name.end() - start}, *e), v, *e);
  }
  for (DeclId i = c.decl + 1; i < n; i++)
    if (D(i).parent == c.decl && (D(i).kind == DeclKind::Method || D(i).kind == DeclKind::Field))
      if (const Ann* a = Of(NoteOf(i), L_Delegate)) Delegate(i, *a);
  if (const Ann* a = Of(c.note, L_FieldNames)) Constants(c, *a);
  if (const Ann* b = Of(c.note, L_Builder)) Builder(c, *b, kNone);
  else if (const Ann* s = Of(c.note, L_SuperBuilder); s && !(D(c.decl).flags & F_Record)) Builder(c, *s, kNone);
  for (DeclId i = c.decl + 1; i < n; i++)
    if (D(i).parent == c.decl && (D(i).kind == DeclKind::Method || D(i).kind == DeclKind::Constructor))
      if (const Ann* b = Of(NoteOf(i), L_Builder)) Builder(c, *b, i);
}

// @Value and @FieldDefaults change what is written.
void Lombok::Modifiers(Cls& c) {
  const Ann *value = Of(c.note, L_Value), *defaults = Of(c.note, L_Defaults), *utility = Of(c.note, L_Utility);
  if ((!value && !defaults && !utility) || D(c.decl).flags & F_Record) return;
  const bool final = value ? Flag(defaults, "makeFinal") != 0 : Flag(defaults, "makeFinal") == 1;
  Level level = value ? Private : Never;
  if (defaults && ArgOf(*defaults, "level")) level = LevelOf(*defaults, "level");
  if ((value && !Of(c.note, L_NonFinal)) || utility) u_.decls[c.decl].flags |= F_Readonly;
  for (DeclId i = c.decl + 1; i < u_.decls.size(); i++) {
    Decl& d = u_.decls[i];
    if (d.parent != c.decl || d.flags & F_Implicit) continue;
    if (utility && (d.kind == DeclKind::Field || d.kind == DeclKind::Method || d.kind == DeclKind::Class)) d.flags |= F_Static;
    if (d.kind != DeclKind::Field || d.flags & F_Static || Name(i).starts_with("$") || (!value && !defaults)) continue;
    const Noted* n = NoteOf(i);
    if (level != Never && level != Package && d.flags & F_Internal && !Of(n, L_PackagePrivate)) d.flags = (d.flags & ~F_Internal) | Access(level);
    if (final && !Of(n, L_NonFinal)) d.flags |= F_Readonly;
  }
}

void Lombok::Accessors(Cls& c) {
  const bool record = D(c.decl).flags & F_Record, isEnum = D(c.decl).kind == DeclKind::Enum;
  const Ann* both = record || isEnum ? nullptr : Of(c.note, L_Data) ? Of(c.note, L_Data) : Of(c.note, L_Value);
  const Ann *getter = record ? nullptr : Of(c.note, L_Getter), *setter = record || isEnum ? nullptr : Of(c.note, L_Setter), *with = Of(c.note, L_With), *by = Of(c.note, L_WithBy);
  if (!getter) getter = both;
  if (!setter && both && both->kind == L_Data) setter = both;
  TypeId self = 0;
  auto me = [&] { return self ? self : self = Self(c.decl, c.params); };
  for (const Var& v : c.vars) {
    const bool isStatic = v.flags & F_Static, skip = isStatic || Name(v.decl).starts_with("$");
    if (v.plain.empty()) continue;
    const Style style = StyleOf(c.decl, v.note);
    const bool isBool = IsBool(v.type);
    auto level = [](const Lombok& l, const Ann& a) { return a.kind == L_Data || a.kind == L_Value ? Public : l.LevelOf(a); };
    auto had = [&](const char* prefix, const char* ifBool, int count, bool fluent) {
      for (auto& n : Names(v.plain, prefix, ifBool, isBool, fluent))
        if (Has(c.methods, n, count)) return true;
      return false;
    };
    const Span whole = D(v.decl).span;
    const bool fixed = v.flags & F_Readonly && v.init && !Of(v.note, L_BuilderDefault);  // (@Builder takes that value out of the field first)
    if (const Ann* own = Of(v.note, L_Getter); own || (getter && !skip)) {
      const Ann& a = own ? *own : *getter;
      const Level l = level(*this, a);
      if (l != Never && !had("get", "is", 0, style.fluent))
        Method(c.methods, style.fluent ? v.plain : Accessor(v.plain, "get", "is", isBool), c.decl, Access(l) | F_Getter | (v.flags & F_Static), v.type, v.name, whole, a);
    }
    if (const Ann* own = Of(v.note, L_Setter); (own || (setter && !skip)) && !(v.flags & F_Readonly)) {
      const Ann& a = own ? *own : *setter;
      const Level l = level(*this, a);
      if (l != Never && !had("set", "set", 1, style.fluent))
        Method(c.methods, style.fluent ? v.plain : Accessor(v.plain, "set", "set", isBool), c.decl, Access(l) | F_Setter | (v.flags & F_Static),
               style.chain && !isStatic ? me() : Known("void"), v.name, whole, a, {{v.plain, v.type, v.name}});
    }
    if (const Ann* own = Of(v.note, L_With); (own || with) && !skip && !fixed) {
      const Ann& a = own ? *own : *with;
      const Level l = level(*this, a);
      if (l != Never && !had("with", "with", 1, false))
        Method(c.methods, Accessor(v.plain, "with", "with", isBool), c.decl, Access(l), me(), v.name, whole, a, {{v.plain, v.type, v.name}});
    }
    if (const Ann* own = Of(v.note, L_WithBy); (own || by) && !skip && !fixed) {
      const Ann& a = own ? *own : *by;
      const Level l = level(*this, a);
      bool there = false;
      for (auto& n : Names(v.plain, "with", "with", isBool, false)) there |= Has(c.methods, n + "By", 1);
      if (l != Never && !there) Method(c.methods, Accessor(v.plain, "with", "with", isBool) + "By", c.decl, Access(l), me(), v.name, whole, a, {{"transformer", Changer(v.type), {}}});
    }
  }
}

// ---------------------------------------------------------------- constructors
void Lombok::MakeConstructor(Cls& c, const Ann& from, Level level, const std::vector<const Var*>& vars, const string& factory) {
  if (level == Never) return;
  std::vector<Par> params;
  for (const Var* v : vars) params.push_back({v->plain.empty() ? Name(v->decl) : v->plain, v->type, v->name});
  const Span name = D(c.decl).nameSpan;
  const uint32_t start = p_.toks_[from.at].pos;
  const bool isEnum = D(c.decl).kind == DeclKind::Enum;
  const DeclId k = Add(DeclKind::Constructor, Name(c.decl), c.decl, isEnum || !factory.empty() ? F_Private : Access(level), 0, name, {start, name.end() - start}, from);
  AddParams(k, params, from);
  if (!factory.empty() && !isEnum) Method(c.methods, factory, c.decl, F_Static | Access(level), Self(c.decl, c.params), AnnName(from), Whole(from), from, params, c.params);
}

void Lombok::Constructors(Cls& c) {
  if (D(c.decl).flags & F_Record || !c.note) return;
  std::vector<const Var*> none, required, all;
  for (const Var& v : c.vars) {
    if (v.flags & F_Static || Name(v.decl).starts_with("$")) continue;
    if (Taken(v)) all.push_back(&v);
    if ((v.flags & F_Readonly || Of(v.note, L_NonNull)) && !v.init) required.push_back(&v);
  }
  bool explicitly = false;
  for (uint8_t k : {L_NoArgs, L_Required, L_AllArgs})
    if (const Ann* a = Of(c.note, k)) {
      explicitly = true;
      string factory;
      if (!Text(*a, "staticName", factory)) factory.clear();
      MakeConstructor(c, *a, LevelOf(*a, "access"), k == L_NoArgs ? none : k == L_Required ? required : all, factory);
    }
  if (explicitly || c.constructor || D(c.decl).kind == DeclKind::Enum) return;
  const Ann *data = Of(c.note, L_Data), *value = Of(c.note, L_Value), *build = Of(c.note, L_Builder);
  if (Of(c.note, L_SuperBuilder)) return;
  if (build) return MakeConstructor(c, *build, Package, all, {});
  if (const Ann* a = data ? data : value) {
    string factory;
    if (!Text(*a, "staticConstructor", factory)) factory.clear();
    MakeConstructor(c, *a, Public, data ? required : all, factory);
  } else if (const Ann* util = Of(c.note, L_Utility)) {
    MakeConstructor(c, *util, Private, none, {});
  }
}

// ---------------------------------------------------------------- builders
void Lombok::Builder(Cls& c, const Ann& from, DeclId fn) {
  const bool super = from.kind == L_SuperBuilder, method = fn != kNone && D(fn).kind == DeclKind::Method;
  if (D(c.decl).kind == DeclKind::Enum && fn == kNone) return;
  const Level level = LevelOf(from, "access");
  if (level == Never) return;
  string cls, start = "builder", end = "build", prefix;
  if (!Text(from, "builderClassName", cls) || !Text(from, "builderMethodName", start) || !Text(from, "buildMethodName", end) || !Text(from, "setterPrefix", prefix)) return;
  // what is built, and the type parameters that takes
  std::vector<DeclId> params;
  if (!method || !(D(fn).flags & F_Static)) params = c.params;
  if (fn != kNone)
    for (DeclId i = fn + 1; i < u_.decls.size() && D(i).parent != D(fn).parent; i++)
      if (D(i).parent == fn && D(i).kind == DeclKind::TypeParam) params.push_back(i);
  const TypeId result = method ? D(fn).type : Self(c.decl, c.params);
  if (cls.empty()) {
    string of = method ? u_.atoms[u_.types[result].name] : Name(c.decl);
    if (method && u_.types[result].kind != TypeKind::Name && u_.types[result].kind != TypeKind::Qualified && u_.types[result].kind != TypeKind::Prim) return;
    cls = super ? "*Builder" : conf_.builder;
    if (const size_t star = cls.find('*'); star != string::npos) cls.replace(star, 1, UpperFirst(of));
  }
  std::vector<Var> vars;
  if (fn == kNone) {
    for (const Var& v : c.vars)
      if (Taken(v)) vars.push_back(v);
    if (D(c.decl).flags & F_Record) {  // (the annotations are on the components)
      vars.clear();
      for (const Var& v : c.vars)
        if (v.flags & F_Implicit) vars.push_back(v);
    }
  } else {
    for (DeclId i = fn + 1; i < u_.decls.size() && (D(i).parent != D(fn).parent); i++)
      if (D(i).parent == fn && D(i).kind == DeclKind::Param) {
        Var v = VarOf(i, c.decl);
        v.plain = Name(i);
        vars.push_back(v);
      }
  }
  // the class: one that is written is filled up
  const Span name = AnnName(from), whole = Whole(from);
  DeclId builder = kNone;
  std::vector<Had> had;
  std::vector<DeclId> own;  // type parameters of a class that is written
  const size_t n = u_.decls.size();
  for (DeclId i = c.decl + 1; i < n && builder == kNone; i++)
    if (D(i).parent == c.decl && D(i).kind == DeclKind::Class && !(D(i).flags & F_Generator) && Name(i) == cls) builder = i;
  const bool written = builder != kNone;
  if (written) {
    for (DeclId i = builder + 1; i < n; i++) {
      if (D(i).parent != builder) continue;
      if (D(i).kind == DeclKind::Method && !Of(NoteOf(i), L_Tolerate)) had.push_back({Name(i), 0, 1000});
      if (D(i).kind == DeclKind::TypeParam) own.push_back(i);
    }
    if (super && own.size() != params.size() + 2) return;
  } else {
    if (std::any_of(u_.decls.begin() + c.decl, u_.decls.end(), [&](const Decl& d) { return d.parent == c.decl && d.kind == DeclKind::Class && u_.atoms[d.name] == cls; })) return;
    builder = Add(DeclKind::Class, cls, c.decl, F_Static | (super ? F_Abstract : 0) | Access(level), 0, name, whole, from);
    CopyParams(builder, params, from);
  }
  const uint32_t at = u_.decls[builder].doc.pos;
  auto named = [&](const string& s) { return NewType(TypeKind::Name, s, at); };  // something generated here
  // The type of the builder with the parameters given
  auto builderType = [&](const std::vector<uint32_t>& more) {
    std::vector<uint32_t> a;
    for (DeclId x : params) a.push_back(NameOf(x));
    a.insert(a.end(), more.begin(), more.end());
    const TypeId t = written ? NameOf(builder) : named(cls);
    if (!a.empty()) {
      const List l = Args(a);
      u_.types[t].args = l;
    }
    return t;
  };
  TypeId self, built = result;
  if (super) {
    if (written) {
      built = NameOf(own[own.size() - 2]), self = NameOf(own.back());
    } else {
      auto free = [&](string s) {
        for (int i = 2; std::any_of(params.begin(), params.end(), [&](DeclId x) { return Name(x) == s; }); i++) s = s.substr(0, 1) + std::to_string(i);
        return s;
      };
      const string cn = free("C"), bn = free("B");
      const DeclId pc = Add(DeclKind::TypeParam, cn, builder, 0, 0, name, name, from), pb = Add(DeclKind::TypeParam, bn, builder, 0, 0, name, name, from);
      built = named(cn), self = named(bn);
      const List lc = Args({result}), lb = Args({builderType({built, self})});
      u_.decls[pc].bases = lc, u_.decls[pc].paramIndex = (uint16_t)params.size();
      u_.decls[pb].bases = lb, u_.decls[pb].paramIndex = (uint16_t)params.size() + 1;
      if (const TypeId up = D(c.decl).type) {  // extends Parent<X>: ParentBuilder<X, C, B>
        std::vector<uint32_t> a(u_.lists.begin() + u_.types[up].args.first, u_.lists.begin() + u_.types[up].args.first + u_.types[up].args.count);
        a.push_back(built), a.push_back(self);
        const string upper = u_.atoms[u_.types[up].name] + "Builder";
        const TypeId t = NewType(TypeKind::Qualified, upper);
        const List l = Args(a);
        u_.types[t].a = up, u_.types[t].args = l;
        const List b = Args({t});
        u_.decls[builder].type = t, u_.decls[builder].bases = b;
      }
    }
  } else {
    self = builderType({});
  }
  auto has = [&](const string& s) { return std::any_of(had.begin(), had.end(), [&](const Had& h) { return h.name == s; }); };
  // (what is made here is not in the way of an overload)
  std::vector<Had> ignored;
  const uint32_t access = 0;
  for (const Var& v : vars) {
    if (v.plain.empty()) continue;
    if (const Ann* s = Of(v.note, L_Singular)) {
      SingularSetters(had, builder, self, access, v, *s, prefix, from);
      continue;
    }
    const string set = prefix.empty() ? v.plain : prefix + Capital(v.plain);
    if (!has(set)) Method(ignored, set, builder, access | F_Setter, self, v.name, D(v.decl).span, from, {{v.plain, v.type, v.name}});
  }
  if (!has(end)) {
    const DeclId b = Method(ignored, end, builder, access | (super ? F_Abstract : 0), built, name, whole, from);
    if (fn != kNone) u_.decls[b].bases = D(fn).bases;  // (what it throws)
  }
  if (super && !has("self")) Method(ignored, "self", builder, F_Protected | F_Abstract, self, name, whole, from);
  if (!has("toString")) Method(ignored, "toString", builder, access, Known("java.lang.String"), name, whole, from);
  auto open = [&] { return super ? builderType({Wild(0), Wild(0)}) : builderType({}); };
  if (!start.empty() && !(super && D(c.decl).flags & F_Abstract) && !Has(c.methods, start, -1)) {
    const bool isStatic = !method || D(fn).flags & F_Static;
    Method(c.methods, start, c.decl, (isStatic ? F_Static : 0) | Access(level), open(), name, whole, from, {}, isStatic ? params : std::vector<DeclId>());
  }
  if (super) {
    const Span to = D(c.decl).nameSpan;
    const uint32_t s = p_.toks_[from.at].pos;
    const DeclId k = Add(DeclKind::Constructor, Name(c.decl), c.decl, F_Protected, 0, to, {s, to.end() - s}, from);
    AddParams(k, {{"b", open(), {}}}, from);
  }
  if (Flag(&from, "toBuilder") == 1 && !(super && D(c.decl).flags & F_Abstract) && !Has(c.methods, "toBuilder", 0)) Method(c.methods, "toBuilder", c.decl, Access(level), open(), name, whole, from);
}

void Lombok::SingularSetters(std::vector<Had>& had, DeclId builder, TypeId self, uint32_t access, const Var& v, const Ann& s, const string& prefix, const Ann& from) {
  const Type t = u_.types[v.type];
  if (t.kind != TypeKind::Name && t.kind != TypeKind::Qualified) return;
  const string name = u_.atoms[t.name];
  const bool map = name.ends_with("Map"), guava = name.starts_with("Immutable");
  auto arg = [&](uint32_t i) {
    if (i >= t.args.count) return Known("java.lang.Object");
    const TypeId x = u_.lists[t.args.first + i];
    if (u_.types[x].kind != TypeKind::Other) return x;
    return u_.types[x].args.count && u_.atoms[u_.types[x].name] == "extends" ? (TypeId)u_.lists[u_.types[x].args.first] : Known("java.lang.Object");
  };
  if (name.ends_with("Table")) return;
  auto has = [&](const string& x) { return std::any_of(had.begin(), had.end(), [&](const Had& h) { return h.name == x; }); };
  const Span whole = D(v.decl).span;
  std::vector<Had> ignored;
  auto put = [&](const string& n, const std::vector<Par>& p) {
    const string full = prefix.empty() ? n : prefix + Capital(n);
    if (!has(full)) Method(ignored, full, builder, access | F_Setter, self, v.name, whole, from, p);
  };
  string one;
  if (!Text(s, "value", one)) one.clear();
  else if (one.empty()) one = Singular(v.plain);
  if (!one.empty()) {
    if (map) put(one, {{"key", arg(0), v.name}, {"value", arg(1), v.name}});
    else put(one, {{one, arg(0), v.name}});
  }
  if (map) put(v.plain, {{v.plain, Generic("java.util.Map", {Wild(arg(0)), Wild(arg(1))}), v.name}});
  else put(v.plain, {{v.plain, Generic(guava ? "java.lang.Iterable" : "java.util.Collection", {Wild(arg(0))}), v.name}});
  if (const string clear = "clear" + Capital(v.plain); !has(clear)) Method(ignored, clear, builder, access, self, v.name, whole, from);
}

void Parser::AddLombok() {
  if (!lombok_ || anns_.empty()) return;
  static const LombokConfig plain;
  Lombok(*this, config_ ? *config_ : plain).Run();
}

bool HasLombok(const Unit& u) {
  return std::any_of(u.decls.rbegin(), u.decls.rend(), [](const Decl& d) { return d.flags & F_Generator; });
}

// ---------------------------------------------------------------- lombok.config
namespace {
constexpr uint64_t kAgainMs = 3000;
constexpr size_t kKeptBytes = 1500 << 10;
struct Known {
  std::shared_ptr<const LombokConfig> config;
  uint64_t at = 0;
};
struct Made {
  std::shared_ptr<const Unit> from, unit;
  std::shared_ptr<const LombokConfig> config;
  size_t bytes = 0;
};
std::mutex g_mu;
std::unordered_map<wstring, Known> g_dirs;
std::list<Made> g_made;  // most recently used first

string Trimmed(sv s) {
  while (!s.empty() && (unsigned char)s.front() <= ' ') s.remove_prefix(1);
  while (!s.empty() && (unsigned char)s.back() <= ' ') s.remove_suffix(1);
  return string(s);
}

// One file, on top of what the ones further up say. false: these do not count.
void Apply(sv text, LombokConfig& c) {
  for (size_t i = 0; i <= text.size();) {
    const size_t z = std::min(text.find('\n', i), text.size());
    string l = Trimmed(text.substr(i, z - i));
    i = z + 1;
    if (const size_t h = l.find('#'); h != string::npos) l = Trimmed(sv(l).substr(0, h));
    if (l.empty()) continue;
    string key, value;
    char op = '=';
    if (const size_t e = l.find('='); e != string::npos) {
      size_t k = e;
      if (k && (l[k - 1] == '+' || l[k - 1] == '-')) op = l[--k];
      key = Trimmed(sv(l).substr(0, k)), value = Trimmed(sv(l).substr(e + 1));
    } else if (l.starts_with("clear ")) {
      op = 'c', key = Trimmed(sv(l).substr(6));
    } else {
      continue;
    }
    for (char& x : key)
      if (IsUpper(x)) x |= 32;
    const LombokConfig plain;
    const bool clear = op == 'c', yes = SameName(value, "true");
    if (key == "lombok.accessors.fluent") c.fluent = clear ? -1 : yes;
    else if (key == "lombok.accessors.chain") c.chain = clear ? -1 : yes;
    else if (key == "lombok.accessors.capitalization") c.beanSpec = !clear && SameName(value, "beanspec");
    else if (key == "lombok.getter.noisprefix") c.noIsPrefix = !clear && yes;
    else if (key == "lombok.log.fieldname") c.logField = clear || value.empty() ? plain.logField : value;
    else if (key == "lombok.log.fieldisstatic") c.logStatic = clear || !SameName(value, "false");
    else if (key == "lombok.log.custom.declaration") c.customLog = clear ? string() : value.substr(0, value.find_first_of(" ("));
    else if (key == "lombok.builder.classname") c.builder = clear || value.empty() ? plain.builder : value;
    else if (key == "lombok.fieldnameconstants.innertypename") c.constants = clear || value.empty() ? plain.constants : value;
    else if (key == "lombok.fieldnameconstants.uppercase") c.upperConstants = !clear && yes;
    else if (key == "lombok.accessors.prefix") {
      if (clear || op == '=') c.prefix.clear();
      if (op == '-') std::erase(c.prefix, value);
      else if (!clear) c.prefix.push_back(value);
    }
  }
}
bool Stops(sv text) {
  for (size_t i = 0; i < text.size();) {
    const size_t z = std::min(text.find('\n', i), text.size());
    string l;
    for (char x : text.substr(i, z - i))
      if ((unsigned char)x > ' ') l += IsUpper(x) ? (char)(x | 32) : x;
    if (l.starts_with("config.stopbubbling=true")) return true;
    i = z + 1;
  }
  return false;
}
}  // namespace

std::shared_ptr<const LombokConfig> LombokConfigFor(const wstring& dir) {
  const wstring key = Lower(dir);
  const uint64_t now = NowMs();
  Known old;
  {
    std::lock_guard l(g_mu);
    if (auto it = g_dirs.find(key); it != g_dirs.end()) old = it->second;
  }
  if (old.at && now - old.at < kAgainMs) return old.config;
  std::vector<string> files;
  wstring d = dir;
  for (int i = 0; i < 40 && !d.empty(); i++) {
    const wstring f = PathJoin(d, L"lombok.config");
    string t;
    if (IsFile(f) && ReadAll(f, t, 1 << 20)) {
      files.push_back(std::move(t));
      if (Stops(files.back())) break;
    }
    const wstring up = PathParent(d);
    if (up.size() >= d.size()) break;
    d = up;
  }
  LombokConfig c;
  for (size_t i = files.size(); i--;) Apply(files[i], c);
  // (a public type is in the file of its name)
  auto own = [&](const LomName& n) {
    const wstring f = PathJoin(dir, Widen(n.name) + L".java");
    string t;
    if (!IsFile(f) || !ReadAll(f, t, 1 << 20)) return;
    for (size_t p = 0; (p = t.find("@interface", p)) != string::npos;) {
      p = t.find_first_not_of(" \t\r\n", p + 10);
      if (p == string::npos) break;
      const size_t e = p + strlen(n.name);
      if (t.compare(p, e - p, n.name) == 0 && (e >= t.size() || !(isalnum((uint8_t)t[e]) || t[e] == '_' || t[e] == '$'))) {
        c.own.push_back(n.name);
        break;
      }
    }
  };
  for (auto& n : kNames) own(n);
  for (auto& n : kLogs) own(n);
  std::shared_ptr<const LombokConfig> r;
  if (!(c == LombokConfig())) r = old.config && *old.config == c ? old.config : std::make_shared<const LombokConfig>(std::move(c));
  std::lock_guard l(g_mu);
  if (g_dirs.size() > 2000) g_dirs.clear();
  g_dirs[key] = {r, now};
  return r;
}

std::shared_ptr<const Unit> WithConfig(const std::shared_ptr<const Unit>& unit, std::string_view text, const wstring& path, const std::shared_ptr<const LombokConfig>& config,
                                       const std::atomic<bool>* cancel) {
  if (!config) return unit;
  {
    std::lock_guard l(g_mu);
    for (auto it = g_made.begin(); it != g_made.end(); ++it)
      if (it->from == unit && (it->config == config || *it->config == *config)) return g_made.splice(g_made.begin(), g_made, it), g_made.front().unit;
  }
  ParseOptions opt;
  opt.bodies = unit->bodies, opt.path = path, opt.cancel = cancel;
  auto u = std::make_shared<Unit>();
  if (!Parser(text, opt, *u, config.get()).Run()) return unit;
  Made m{unit, u, config, u->decls.capacity() * sizeof(Decl) + u->types.capacity() * sizeof(Type) + u->exprs.capacity() * sizeof(Expr) + u->refs.capacity() * sizeof(Ref) + u->atoms.size() * 40};
  m.bytes *= 2;  // (the other one is held, too)
  std::lock_guard l(g_mu);
  g_made.push_front(std::move(m));
  size_t sum = 0, n = 0;
  for (auto it = g_made.begin(); it != g_made.end();) {
    sum += it->bytes;
    if (n++ && sum > kKeptBytes) it = g_made.erase(it);
    else ++it;
  }
  return u;
}

std::vector<Span> Lombok::Texts(uint32_t field) const {
  std::vector<Span> v;
  DeclId f = kNone;
  for (DeclId d = 0; d < u_.decls.size() && f == kNone; d++)
    if (D(d).kind == DeclKind::Field && !(D(d).flags & F_Generator) && D(d).nameSpan.pos == field) f = d;
  if (f == kNone) return v;
  for (auto& n : p_.noted_) {
    const bool method = D(n.decl).kind == DeclKind::Method && D(n.decl).parent == D(f).parent;
    if (n.decl != D(f).parent && !method) continue;
    for (uint32_t i = 0; i < n.count; i++) {
      const Ann& a = p_.anns_[n.first + i];
      if (method ? a.kind != L_Lock : a.kind != L_ToString && a.kind != L_Equals) continue;
      for (const char* key : {method ? "value" : "of", "exclude"}) {
        const Arg x = ArgOf(a, key);
        string s;
        for (uint32_t k = x.a; k < x.b; k++)
          if (Literal(k, s) && s == Name(f)) v.push_back({p_.toks_[k].pos + 1, (uint32_t)s.size()});
      }
    }
  }
  return v;
}

LombokRename LombokIf(const string& text, const wstring& path, Span field, sv newName, const std::atomic<bool>* cancel) {
  LombokRename r;
  if (field.end() > text.size()) return r;
  const auto config = LombokConfigFor(PathParent(path));
  ParseOptions opt;
  opt.bodies = true, opt.path = path, opt.cancel = cancel;
  // what is made from it, by the type it is in and its kind; the names in their order
  std::map<std::pair<string, uint32_t>, std::vector<string>> was, is;
  auto look = [&](sv t, auto& to, bool texts) {
    Unit u;
    Parser p(t, opt, u, config.get());
    if (!p.Run()) return false;
    for (auto& d : u.decls) {
      const bool constant = d.kind == DeclKind::Field || d.kind == DeclKind::EnumMember;
      if (!(d.flags & F_Generator) || (d.kind != DeclKind::Method && !constant) || d.nameSpan.pos != field.pos) continue;
      string in;
      for (DeclId k = d.parent; k != kNone; k = u.decls[k].parent) in += string(u.Str(u.decls[k].name)) + "/";
      to[{in, constant ? F_Const : d.flags & (F_Getter | F_Setter)}].push_back(string(u.Str(d.name)));
    }
    static const LombokConfig plain;
    if (texts) r.texts = Lombok(p, config ? *config : plain).Texts(field.pos);
    return true;
  };
  const string then = text.substr(0, field.pos) + string(newName) + text.substr(field.end());
  if (!look(text, was, true) || !look(then, is, false)) return {};
  for (auto& [key, names] : was) {
    const std::vector<string>& now = is[key];
    const bool getter = key.second & F_Getter, constant = key.second & F_Const;
    // (from the end: the method for one element of a @Singular comes first, and is not there when its name is not clear)
    for (size_t i = 0; i < names.size(); i++) {
      const size_t back = names.size() - i;
      const string to = back <= now.size() ? now[now.size() - back] : string();
      auto it = std::find_if(r.made.begin(), r.made.end(), [&](auto& m) { return m.name == names[i] && m.getter == getter && m.constant == constant; });
      if (it == r.made.end()) r.made.push_back({names[i], to, getter, constant});
      else if (it->to != to) it->to.clear();
    }
  }
  return r;
}

void DropLombok() {
  std::lock_guard l(g_mu);
  g_dirs.clear(), g_made.clear();
}

}  // namespace lang::java
