// JSDoc: the types written in the comments of JavaScript.
#include "parser.h"

namespace lang::ts {

namespace {
bool IsBlank(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
struct TagName {
  const char* s;
  DocTag::Kind k;
};
constexpr TagName kTags[] = {
    {"type", DocTag::Type}, {"param", DocTag::Param}, {"arg", DocTag::Param}, {"argument", DocTag::Param},
    {"returns", DocTag::Returns}, {"return", DocTag::Returns}, {"typedef", DocTag::Typedef}, {"callback", DocTag::Callback},
    {"property", DocTag::Property}, {"prop", DocTag::Property}, {"template", DocTag::Template}, {"import", DocTag::Import},
    {"private", DocTag::Private}, {"protected", DocTag::Protected}, {"readonly", DocTag::Readonly},
};
}  // namespace

size_t Parser::DocTags(Span doc) {
  const size_t mark = tags.size();
  if (!doc.len) return mark;
  const uint32_t end = doc.end() >= doc.pos + 5 ? doc.end() - 2 : doc.end();
  auto blank = [&](uint32_t q) {  // over spaces, line breaks and the '*' in front of a line
    for (bool nl = false; q < end; q++) {
      if (s[q] == '\n') nl = true;
      else if (s[q] == '*' && nl) nl = false;
      else if (!IsBlank(s[q])) break;
    }
    return q;
  };
  for (uint32_t q = doc.pos + 3; q < end;) {
    const char* at = (const char*)memchr(s + q, '@', end - q);
    if (!at) break;
    q = (uint32_t)(at - s) + 1;
    char before = s[q - 2];
    if (!IsBlank(before) && before != '*') continue;  // {@link x}, a@b
    uint32_t w = q;
    while (w < end && s[w] >= 'a' && s[w] <= 'z') w++;
    std::string_view word(s + q, w - q);
    const TagName* tag = nullptr;
    for (auto& k : kTags)
      if (word == k.s) tag = &k;
    q = w;
    if (!tag) continue;
    DocTag d{};
    d.kind = tag->k;
    if (d.kind == DocTag::Import) {
      uint32_t e = q;
      while (e < end && s[e] != '@' && s[e] != ';') {
        if (s[e] == '"' || s[e] == '\'') {
          const char* c = (const char*)memchr(s + e + 1, s[e], end - e - 1);
          e = c ? (uint32_t)(c - s) + 1 : end;
          break;
        }
        e++;
      }
      d.name = {q, e - q};
      tags.push_back(d);
      q = e;
      continue;
    }
    q = blank(q);
    if (q < end && s[q] == '{') {
      uint32_t b = q + 1;
      int depth = 0;
      for (; q < end; q++) {
        if (s[q] == '{') depth++;
        else if (s[q] == '}' && !--depth) break;
      }
      if (q >= end) break;
      d.type = {b, q - b};
      q = blank(q + 1);
    }
    bool more = d.kind == DocTag::Template;
    do {
      if (q < end && s[q] == '[') d.optional = true, q = blank(q + 1);
      uint32_t b = q;
      while (q < end && (IdChar(s[q]) || s[q] == '.' || (s[q] == '[' && q + 1 < end && s[q + 1] == ']') || (s[q] == ']' && s[q - 1] == '['))) q++;
      while (q > b && s[q - 1] == '.') q--;
      d.name = {b, q - b};
      if (d.kind != DocTag::Template || d.name.len) tags.push_back(d);
      if (!more) break;
      if (d.optional)
        while (q < end && s[q] != ']' && s[q] != '\n') q++;
      if (q < end && s[q] == ']') q++;
      while (q < end && s[q] == ' ') q++;
      more = d.name.len && q < end && s[q] == ',';
      if (more) q = blank(q + 1);
      d.optional = false;
    } while (more);
  }
  return mark;
}

// The type in a part of a comment.
TypeId Parser::DocType(Span sp) {
  if (!sp.len || Deep()) return 0;
  State sv = Save();
  uint32_t end = n;
  bool dm = docMode;
  n = sp.end(), p = sp.pos, docMode = true;
  const uint32_t errors = u.errors, at = errAt;
  Ctx c = st;
  st.noCond = st.noIn = st.inCond = false;
  Lex();
  TypeId r = ParseType();
  st = c;
  u.errors = errors, errAt = at;  // what a comment says wrong is no error of the code
  n = end, docMode = dm;
  Restore(sv);
  return r;
}

// The names in the types of a comment, in code that is not parsed.
void Parser::DocIdents(Span doc) {
  size_t tm = DocTags(doc);
  for (size_t i = tm; i < tags.size(); i++) {
    if (!tags[i].type.len) continue;
    State sv = Save();
    uint32_t end = n;
    n = tags[i].type.end(), p = tags[i].type.pos;
    for (Lex(); t.t != tEof; Lex())
      if (t.t == tIdent && !t.reserved() && t.kw < kAny) IdentAtom(t);
    n = end;
    Restore(sv);
  }
  tags.resize(tm);
}

TypeId Parser::DocTypeOf(Span doc) {
  size_t tm = DocTags(doc);
  TypeId r = DocFind(tm, DocTag::Type, {});
  tags.resize(tm);
  return r;
}

// { a: A, b: B } from the tags "prefix.a", "prefix.b" that follow tag `from`.
TypeId Parser::DocObject(size_t from, DocTag::Kind k, std::string_view prefix, Span at) {
  TypeId r = NewType(TypeKind::Object, at.pos);
  DeclId o = NewDecl(DeclKind::Object, F_NoBody, at.pos), own = st.owner;
  T(r).decl = o, T(r).span = at;
  if (o == kNone) return r;
  D(o).span = at;
  st.owner = o;
  for (size_t i = from; i < tags.size(); i++) {
    const DocTag g = tags[i];
    if (k == DocTag::Property && (g.kind == DocTag::Typedef || g.kind == DocTag::Callback)) break;
    if (g.kind != k || g.used || !g.name.len) continue;
    std::string_view nm(s + g.name.pos, g.name.len);
    if (nm.size() <= prefix.size() || !nm.starts_with(prefix)) continue;
    nm.remove_prefix(prefix.size());
    if (nm.find_first_of(".[") != std::string_view::npos) continue;  // deeper: not kept
    tags[i].used = true;
    DeclId d = NewDecl(DeclKind::Field, F_NoBody | (g.optional ? F_Optional : 0), g.name.pos);
    Span sp{g.name.pos + (uint32_t)prefix.size(), (uint32_t)nm.size()};
    SetName(d, {Mark(TextAtom(sp)), sp});
    D(d).span = g.name;
    st.owner = d;
    TypeId ty = DocType(g.type);
    D(d).type = ty;
    st.owner = o;
  }
  st.owner = own;
  return r;
}

// The type a tag gives. For parameters `name` is the name, or "#2" for the third one. A type is only read once.
TypeId Parser::DocFind(size_t mark, DocTag::Kind k, std::string_view name, bool* optional) {
  int nth = name.starts_with("#") ? atoi(string(name.substr(1)).c_str()) : -1;
  for (size_t i = mark; i < tags.size(); i++) {
    DocTag& g = tags[i];
    if (g.kind != k) continue;
    std::string_view nm(s + g.name.pos, g.name.len);
    if (k == DocTag::Param) {
      if (nm.find('.') != std::string_view::npos) continue;
      if (nth >= 0 ? nth-- != 0 : nm != name) continue;
    }
    if (g.used) return 0;
    g.used = true;
    if (optional) *optional = g.optional || (g.type.len && s[g.type.end() - 1] == '=');
    const Span ty = g.type, nsp = g.name;
    if (k == DocTag::Param) {
      std::string_view w(s + ty.pos, ty.len);
      if (w.empty() || w == "Object" || w == "object") {
        string prefix = string(nm) + ".";
        for (size_t j = i + 1; j < tags.size(); j++)
          if (tags[j].kind == k && std::string_view(s + tags[j].name.pos, tags[j].name.len).starts_with(prefix))
            return DocObject(i + 1, k, prefix, ty.len ? ty : nsp);
      }
    }
    return DocType(ty);
  }
  return 0;
}

void Parser::DocTemplates(size_t mark) {
  uint16_t idx = 0;
  for (size_t i = mark; i < tags.size(); i++) {
    if (tags[i].kind != DocTag::Template || tags[i].used) continue;
    tags[i].used = true;
    const Span nm = tags[i].name, ty = tags[i].type;
    DeclId d = NewDecl(DeclKind::TypeParam, 0, nm.pos);
    SetName(d, {Mark(TextAtom(nm)), nm});
    D(d).span = nm, D(d).paramIndex = idx++;
    if (TypeId c = DocType(ty)) {
      size_t m = tmp.size();
      tmp.push_back(c);
      List l = TakeT(m);
      D(d).bases = l;
    }
  }
}

uint32_t Parser::DocFlags(size_t mark) {
  uint32_t fl = 0;
  for (size_t i = mark; i < tags.size(); i++)
    fl |= tags[i].kind == DocTag::Private ? F_Private : tags[i].kind == DocTag::Protected ? F_Protected
          : tags[i].kind == DocTag::Readonly ? F_Readonly : 0;
  return fl;
}

void Parser::DocDecls() {
  std::vector<Span> docs;
  docs.swap(docQueue);
  for (Span doc : docs) {
    const size_t tm = DocTags(doc);
    for (size_t i = tm; i < tags.size(); i++) {
      const DocTag g = tags[i];
      if (g.kind == DocTag::Import) {
        State sv = Save();
        uint32_t end = n, errors = u.errors;
        n = g.name.end(), p = g.name.pos, docMode = true;
        Lex();
        ImportClause(g.name.pos, I_TypeOnly);
        n = end, docMode = false, u.errors = errors;
        Restore(sv);
        continue;
      }
      if ((g.kind != DocTag::Typedef && g.kind != DocTag::Callback) || !g.name.len) continue;
      std::string_view nm(s + g.name.pos, g.name.len);
      if (nm.find_first_of(".[") != std::string_view::npos) continue;
      DeclId d = NewDecl(DeclKind::TypeAlias, F_Exported, doc.pos);
      SetName(d, {Mark(TextAtom(g.name)), g.name});
      D(d).span = D(d).doc = doc;
      DeclId own = st.owner;
      st.owner = d;
      DocTemplates(tm);
      TypeId ty = 0;
      if (g.kind == DocTag::Typedef) {
        std::string_view w(s + g.type.pos, g.type.len);
        bool props = false;
        for (size_t j = i + 1; j < tags.size() && tags[j].kind != DocTag::Typedef && tags[j].kind != DocTag::Callback; j++)
          props = props || tags[j].kind == DocTag::Property;
        ty = props && (w.empty() || w == "Object" || w == "object") ? DocObject(i + 1, DocTag::Property, {}, g.type.len ? g.type : g.name)
                                                                     : DocType(g.type);
      } else {
        ty = NewType(TypeKind::Function, g.name.pos);
        T(ty).span = g.name;
        const DeclId fn = NewDecl(DeclKind::Function, F_NoBody | F_Local | F_Implicit, g.name.pos);
        T(ty).decl = fn;
        if (fn != kNone) D(fn).span = g.name;
        size_t m = tmp.size();
        TypeId res = 0;
        uint16_t idx = 0;
        for (size_t j = i + 1; j < tags.size() && tags[j].kind != DocTag::Typedef && tags[j].kind != DocTag::Callback; j++) {
          const DocTag h = tags[j];
          if (h.kind == DocTag::Returns && !res) res = DocType(h.type);
          if (h.kind != DocTag::Param || !h.name.len || std::string_view(s + h.name.pos, h.name.len).find_first_of(".[") != std::string_view::npos) continue;
          TypeId pt = DocType(h.type);
          tmp.push_back(pt);
          Mark(TextAtom(h.name));
          if (fn != kNone) {
            st.owner = fn;
            DeclId q = NewDecl(DeclKind::Param, F_Local | (h.optional ? F_Optional : 0), h.name.pos);
            SetName(q, {Mark(TextAtom(h.name)), h.name});
            D(q).span = h.name, D(q).type = pt, D(q).paramIndex = idx++, D(q).visible = doc;
            st.owner = d;
          }
        }
        List l = TakeT(m);
        T(ty).args = l, T(ty).a = res;
        if (fn != kNone) D(fn).type = res;
      }
      D(d).type = ty;
      st.owner = own;
    }
    tags.resize(tm);
  }
}

}  // namespace lang::ts
