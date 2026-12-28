// The languages without a front end: what the older extractor (symbols.cpp) finds, as a Unit with declarations only.
#include "../../languages.h"
#include "../../symbols.h"
#include "../frontend.h"
#include "index.h"

namespace lang::index {

sym::Kind SymKind(DeclKind kind, uint32_t flags) {
  using K = sym::Kind;
  switch (kind) {
    case DeclKind::Namespace: return K::Namespace;
    case DeclKind::Class: return K::Class;
    case DeclKind::Struct: return K::Struct;
    case DeclKind::Interface: return K::Interface;
    case DeclKind::Enum: return K::Enum;
    case DeclKind::EnumMember: return K::Constant;
    case DeclKind::TypeAlias:
    case DeclKind::Delegate:
    case DeclKind::Object:
    case DeclKind::TypeParam: return K::Type;
    case DeclKind::Function: return K::Function;
    case DeclKind::Method:
    case DeclKind::Constructor:
    case DeclKind::Destructor:
    case DeclKind::Operator: return K::Method;
    case DeclKind::Property:
    case DeclKind::Indexer:
    case DeclKind::Event: return K::Field;
    case DeclKind::Field: return flags & F_Const ? K::Constant : K::Field;
    case DeclKind::Variable: return flags & F_Const ? K::Constant : K::Variable;
    case DeclKind::Param: return K::Param;
    case DeclKind::Local: return K::Local;
    case DeclKind::Macro: return K::Macro;
  }
  return K::Variable;
}

sym::Kind NameHit::Best() const {
  return kinds & N_Type ? sym::Kind::Class : kinds & N_Function ? sym::Kind::Function
                                         : kinds & N_Constant ? sym::Kind::Constant : sym::Kind::Variable;
}

namespace {
bool IdStart(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80; }
bool IdChar(unsigned char c) { return IdStart(c) || (c >= '0' && c <= '9'); }

template <class F>
void Words(std::string_view s, F fn) {
  for (size_t i = 0; i < s.size();) {
    if (!IdChar(s[i])) {
      i++;
      continue;
    }
    size_t b = i;
    while (i < s.size() && IdChar(s[i])) i++;
    if (IdStart(s[b])) fn(s.substr(b, i - b));
  }
}

DeclKind KindOf(const sym::Symbol& s, bool inEnum, uint32_t& flags) {
  using K = sym::Kind;
  switch (s.kind) {
    case K::Function: return DeclKind::Function;
    case K::Method: return s.name[0] == '~' ? DeclKind::Destructor : DeclKind::Method;
    case K::Class: return DeclKind::Class;
    case K::Struct: return DeclKind::Struct;
    case K::Interface: return DeclKind::Interface;
    case K::Enum: return DeclKind::Enum;
    case K::Type: return DeclKind::TypeAlias;
    case K::Namespace: return DeclKind::Namespace;
    case K::Constant:
      if (inEnum) return DeclKind::EnumMember;
      flags |= F_Const;
      return s.container.empty() ? DeclKind::Variable : DeclKind::Field;
    case K::Macro: return DeclKind::Macro;
    case K::Field: return DeclKind::Field;
    default: return DeclKind::Variable;
  }
}

// Symbol::container says by name what a symbol belongs to. That is the innermost open body of that name; else a type of
// that name further up in the file (C++ members defined outside their class); else one that is not in the file at all (a Go
// receiver, the class of a .cpp file): an implicit Namespace without a place stands for it, one per name.
void Adapt(const ::Lang* lang, std::string_view text, Unit& u) {
  std::vector<std::string_view> idents;
  std::vector<sym::Symbol> syms = sym::ExtractForIndex(lang, text, idents);
  Builder b(u);
  struct Open {
    DeclId decl;
    uint32_t end;
  };
  std::vector<Open> open;
  std::unordered_map<Atom, DeclId> types, implied;  // by name
  for (const sym::Symbol& s : syms) {
    if (s.local || s.name.empty() || s.pos < 0 || (size_t)s.pos >= text.size()) continue;
    while (!open.empty() && open.back().end <= (uint32_t)s.pos) open.pop_back();
    Decl d;
    d.name = b.Intern(s.name);
    // (~Name: the place is that of the class name)
    size_t len = s.name.size();
    if (text.compare(s.pos, len, s.name) != 0 && s.name[0] == '~') len--;
    d.nameSpan = {(uint32_t)s.pos, (uint32_t)std::min(len, text.size() - s.pos)};
    d.span = d.nameSpan;
    if (s.bodyEnd > (int)d.nameSpan.end()) d.span.len = (uint32_t)std::min<size_t>(s.bodyEnd, text.size()) - s.pos;
    if (!s.container.empty()) {
      Atom c = b.Intern(s.container);
      for (size_t i = open.size(); i-- > 0 && d.parent == kNone;)
        if (u.decls[open[i].decl].name == c) d.parent = open[i].decl;
      if (d.parent == kNone)
        if (auto it = types.find(c); it != types.end()) d.parent = it->second;
      if (d.parent == kNone) {
        auto [it, fresh] = implied.try_emplace(c, (DeclId)u.decls.size());
        if (fresh) {
          Decl p;
          p.kind = DeclKind::Namespace;
          p.flags = F_Implicit;
          p.name = c;
          p.span = d.span;
          u.decls.push_back(p);
        }
        d.parent = it->second;
      }
    }
    if (s.decl) d.flags |= F_NoBody;
    d.kind = KindOf(s, d.parent != kNone && u.decls[d.parent].kind == DeclKind::Enum, d.flags);
    const DeclId id = (DeclId)u.decls.size();
    u.decls.push_back(d);
    if (sym::IsTypeKind(s.kind) && !s.decl) types[d.name] = id;
    if (d.span.len > d.nameSpan.len) open.push_back({id, d.span.end()});
  }
  for (std::string_view w : idents)
    if (Atom a = b.Intern(w)) u.idents.push_back(a);
  for (const Decl& d : u.decls)  // (names made of several tokens: Get-Item)
    if (d.name) u.idents.push_back(d.name);
  const wstring id = lang->id;
  if (id == L"cpp" || id == L"c")  // (the extractor skips directives: names in macros and conditions are uses too)
    for (size_t i = 0; i < text.size();) {
      size_t e = std::min(text.find('\n', i), text.size());
      size_t k = i;
      while (k < e && (text[k] == ' ' || text[k] == '\t')) k++;
      if (k < e && text[k] == '#') {
        for (;;) {  // with the lines it continues on
          size_t last = e;
          while (last > k && (text[last - 1] == '\r')) last--;
          if (e >= text.size() || last == k || text[last - 1] != '\\') break;
          e = std::min(text.find('\n', e + 1), text.size());
        }
        Words(text.substr(k, e - k), [&](std::string_view w) { u.idents.push_back(b.Intern(w)); });
      }
      i = e + 1;
    }
  b.Finish();
}
}  // namespace

bool ParseStub(const ::Lang* lang, const wstring& path, std::string_view text, Unit& out, const std::atomic<bool>* cancel) {
  out.Clear();
  if (const Frontend* fe = FrontendFor(lang)) {
    ParseOptions opt;
    opt.path = path;
    opt.cancel = cancel;
    if (!fe->Parse(text, opt, out)) return false;
    // A front end that finds not even an identifier has not been written yet: the older extractor does it.
    if (!out.decls.empty() || !out.idents.empty() || !out.imports.empty()) return true;
    out.Clear();
  }
  if (sym::Supported(lang)) Adapt(lang, text, out);
  return !(cancel && *cancel);
}
}  // namespace lang::index
