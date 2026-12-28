// C / C++ resolver: declarations and types as text (see binder.h).
#include "binder.h"

namespace lang::cpp {

string Binder::Slice(uint32_t f, uint32_t a, uint32_t b) {
  const sv t = Text(f);
  b = std::min<uint32_t>(b, (uint32_t)t.size());
  string s;
  bool space = false;
  for (uint32_t i = a; i < b && s.size() < 4000; i++) {
    if (t[i] == '/' && i + 1 < b && t[i + 1] == '/') {
      while (i < b && t[i] != '\n') i++;
      space = true;
      continue;
    }
    if (t[i] == '/' && i + 1 < b && t[i + 1] == '*') {
      const size_t e = t.find("*/", i + 2);
      if (e == t.npos || e >= b) break;
      i = (uint32_t)e + 1, space = true;
      continue;
    }
    if (t[i] == '\\' && i + 1 < b && (t[i + 1] == '\n' || t[i + 1] == '\r')) {
      space = true;
      continue;
    }
    if ((unsigned char)t[i] <= ' ') {
      space = true;
      continue;
    }
    if (space && !s.empty()) s += ' ';
    space = false;
    if (t[i] == '"' || t[i] == '\'') {  // as it is
      const char q2 = t[i];
      const bool digit = q2 == '\'' && i && isalnum((unsigned char)t[i - 1]);
      s += q2;
      if (digit) continue;
      for (i++; i < b && t[i] != q2 && t[i] != '\n'; i++) {
        s += t[i];
        if (t[i] == '\\' && i + 1 < b) s += t[++i];
      }
      if (i < b) s += t[i];
      continue;
    }
    s += t[i];
  }
  return s;
}

string Binder::PathName(DH d) {
  std::vector<string> parts;
  const bool fn = D(d).kind == DeclKind::Function;
  string last(Name(d));
  if (D(d).flags & F_Local && !IsFn(D(d).kind)) return last;
  bool classes = !fn;
  for (DH p = Parent(d); p; p = Parent(p)) {
    const Decl& x = D(p);
    if (IsFn(x.kind)) break;
    if (IsClassKind(x.kind) && !classes) continue;  // a friend
    if (!IsClassKind(x.kind)) classes = true;
    if (x.kind == DeclKind::Enum && !(x.flags & F_Sealed)) {
    }
    if (!x.name || (x.kind == DeclKind::Namespace && x.flags & F_Partial && !(x.flags & F_Implicit))) continue;
    parts.emplace_back(Name(p));
  }
  string s;
  for (size_t i = parts.size(); i--;) s += parts[i] + "::";
  if (last.empty()) last = IsClassKind(D(d).kind) || D(d).kind == DeclKind::Enum ? "(unnamed)" : "";
  return s + last;
}

// "char" and "**p": char** p
static string Joined(string type, sv name) {
  size_t n = 0;
  while (n < name.size() && (name[n] == '*' || name[n] == '&')) n++;
  type += name.substr(0, n);
  if (n < name.size()) type += " ", type += name.substr(n);
  return type;
}

string Binder::Print(T t, int depth) { return PrintDecl(t, {}, depth); }

string Binder::PrintDecl(T t, string name, int depth) {
  const Ty y = Y(t);
  auto with = [&](string s) {
    return Joined((t & 1 ? "const " : "") + s, name);
  };
  if (depth > 8) return with("...");
  auto list = [&](const std::vector<T>& v) {
    string s;
    for (T a : v) {
      if (Y(a).k == K::Pack) {
        for (T b : std::vector<T>(Y(a).args)) s += (s.empty() ? "" : ", ") + Print(b, depth + 1);
        continue;
      }
      s += (s.empty() ? "" : ", ") + Print(a, depth + 1);
    }
    return s;
  };
  switch (y.k) {
    case K::Unknown: return with(y.hint ? "iterator to " + Print(y.hint, depth + 1) : "?");
    case K::Prim: return with(strs[y.name]);
    case K::Null: return with("std::nullptr_t");
    case K::Param: return with(Name(y.d).empty() ? "typename" : string(Name(y.d)));
    case K::Dep: return with(y.a ? "typename " + Print(y.a, depth + 1) + "::" + strs[y.name] : "std::" + strs[y.name] + "<" + list(y.args) + ">");
    case K::Val: return strs[y.name];
    case K::Pack: return list(y.args);
    case K::Init: return with("std::initializer_list<" + (y.args.empty() ? "?" : Print(y.args[0], depth + 1)) + ">");
    case K::Lambda: return with("(lambda)");
    case K::Enum: return with(PathName(y.d));
    case K::Class: {
      string s = PathName(y.d);
      if (InStd(y.d) && !y.args.empty()) {
        const string a = Y(y.args[0]).k == K::Prim ? strs[Y(y.args[0]).name] : "";
        if ((s == "std::basic_string" || s == "std::basic_string_view") && !a.empty()) {
          const char* p = a == "char" ? "" : a == "wchar_t" ? "w" : a == "char8_t" ? "u8" : a == "char16_t" ? "u16" : a == "char32_t" ? "u32" : nullptr;
          if (p) return with(string("std::") + p + s.substr(11));
        }
      }
      if (D(y.d).type) return with(Slice(y.d.f, N(TypeNode(y.d)).span.pos, N(TypeNode(y.d)).span.end()));
      std::vector<T> args = y.args;
      while (!args.empty() && Y(args.back()).k != K::Pack) {  // what the defaults give anyway
        std::vector<T> less(args.begin(), args.end() - 1);
        if (!(D(TypeParams(y.d)[less.size()]).flags & F_Optional) || FillArgs(y.d, less, true, y.env) != args) break;
        args = std::move(less);
        break;
      }
      while (args.size() < y.args.size() && args.size() > 1) {
        std::vector<T> less(args.begin(), args.end() - 1);
        if (FillArgs(y.d, less, true, y.env) != y.args) break;
        args = std::move(less);
      }
      if (!TypeParams(y.d).empty() && std::any_of(args.begin(), args.end(), [](T a) { return a != 0; })) s += "<" + list(args) + ">";
      return with(s);
    }
    case K::Ptr:
    case K::Ref: {
      string s = y.k == K::Ptr ? "*" : "&";
      if (t & 1 && y.k == K::Ptr) s += name.empty() ? "const" : "const ";
      s += name;
      const K k = Y(y.a).k;
      if (k == K::Arr || k == K::Fn) s = "(" + s + ")";
      return PrintDecl(y.a, s, depth + 1);
    }
    case K::MemPtr: {
      const string s = Print(y.args[0], depth + 1) + "::*" + name;
      return PrintDecl(y.a, Y(y.a).k == K::Fn ? "(" + s + ")" : s, depth + 1);
    }
    case K::Arr: return PrintDecl(y.a, name + "[]", depth + 1);
    case K::Fn: return PrintDecl(y.a, name + "(" + list(y.args) + ")", depth + 1);
  }
  return with("?");
}

// The same from what is written, so that typedefs stay what they are called.
string Binder::NodeDecl(NH n, string name, bool constant, int depth) {
  auto with = [&](string s) { return Joined((constant ? "const " : "") + s, name); };
  if (!n || depth > 12) return with("auto");
  const Type t = N(n);
  switch (t.kind) {
    case TypeKind::Pointer:
    case TypeKind::Ref: {
      string s = t.kind == TypeKind::Pointer ? "*" : "&";
      if (t.kind == TypeKind::Ref) {  // && is only told by the text
        const sv x = Text(n.f).substr(0, t.span.end());
        const uint32_t from = t.a ? N(Sub(n, t.a)).span.end() : t.span.pos;
        if (from < x.size() && x.substr(from).find("&&") != sv::npos) s = "&&";
      }
      if (t.b) s = Slice(n.f, N(Sub(n, t.b)).span.pos, N(Sub(n, t.b)).span.end()) + "::" + s;
      if (constant && t.kind == TypeKind::Pointer) s += name.empty() ? "const" : "const ";
      s += name;
      const TypeKind k = t.a ? N(Sub(n, t.a)).kind : TypeKind::None;
      if (k == TypeKind::Array || k == TypeKind::Function) s = "(" + s + ")";
      return NodeDecl(Sub(n, t.a), s, t.name != 0, depth + 1);
    }
    case TypeKind::Array: {
      string size;
      if (t.b) size = Slice(n.f, N(Sub(n, t.b)).span.pos, N(Sub(n, t.b)).span.end());
      return NodeDecl(Sub(n, t.a), name + "[" + size + "]", constant || t.name, depth + 1);
    }
    case TypeKind::Function: {
      string s;
      for (uint32_t i = 0; i < t.args.count; i++) s += (i ? ", " : "") + NodeDecl(Sub(n, I(n).u->lists[t.args.first + i]), "", false, depth + 1);
      return NodeDecl(Sub(n, t.a), name + "(" + s + ")", false, depth + 1);
    }
    case TypeKind::Object: return with(D({n.f, t.decl | (n.id & kBody)}).kind == DeclKind::Enum ? "enum { ... }" : "struct { ... }");
    case TypeKind::Prim: return with(string(Str(n, t.name)));
    default: return with(Slice(n.f, t.span.pos, t.span.end()));
  }
}

// The place behind the ")" of a function's parameters.
static uint32_t PastParams(sv t, uint32_t from, uint32_t to, uint32_t* open) {
  int angle = 0;
  uint32_t i = from;
  for (; i < to && t[i] != '('; i++) {
    if (t[i] == '<') angle++;
    if (t[i] == '{' || t[i] == ';') return from;
  }
  if (open) *open = i;
  int depth = 0;
  for (; i < to; i++) {
    if (t[i] == '"' || t[i] == '\'') {
      const char q = t[i];
      for (i++; i < to && t[i] != q && t[i] != '\n'; i++)
        if (t[i] == '\\') i++;
      continue;
    }
    if (t[i] == '/' && i + 1 < to && t[i + 1] == '/') {
      while (i < to && t[i] != '\n') i++;
      continue;
    }
    if (t[i] == '/' && i + 1 < to && t[i + 1] == '*') {
      const size_t e = t.find("*/", i + 2);
      if (e == sv::npos) return from;
      i = (uint32_t)e + 1;
      continue;
    }
    if (t[i] == '(') depth++;
    else if (t[i] == ')' && !--depth) return i + 1;
  }
  return from;
}

string Binder::Params(DH fn) {
  const Decl x = D(fn);
  const sv t = Text(fn.f);
  uint32_t open = 0;
  const uint32_t from = x.nameSpan.len ? x.nameSpan.end() : x.span.pos, to = std::min<uint32_t>(x.span.end(), (uint32_t)t.size());
  const uint32_t e = PastParams(t, from, to, &open);
  if (e == from) return "()";
  string s = Slice(fn.f, open, e);
  if (s == "(void)") s = "()";
  if (x.flags & F_Readonly && ClassAround(fn)) s += " const";
  return s;
}

static string Shortened(string s, size_t n) {
  if (s.size() <= n) return s;
  while (n && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
  return s.substr(0, n) + " ...";
}

string Binder::Label(Mem m) {
  const Decl x = D(m.d);
  if (IsFn(x.kind)) return Shortened(PathName(m.d) + Params(m.d), 200);
  if (x.kind == DeclKind::Macro) {
    const sv t = Text(m.d.f);
    if (x.nameSpan.end() < t.size() && t[x.nameSpan.end()] == '(') return string(Name(m.d)) + Slice(m.d.f, x.nameSpan.end(), x.body.len ? x.body.pos : x.span.end());
    return string(Name(m.d));
  }
  if (IsClassKind(x.kind) && x.type) return Slice(m.d.f, N(TypeNode(m.d)).span.pos, N(TypeNode(m.d)).span.end());
  return PathName(m.d);
}

// ---------------------------------------------------------------- the value of an enumerator
bool Binder::ValueOf(DH d, long long& v, int depth) {
  if (depth > 3000 || Deep() || Stop()) return false;
  const Decl x = D(d);
  if (x.kind != DeclKind::EnumMember) return false;
  const DH e = Parent(d);
  if (!e) return false;
  const Info& in = I(d);
  const auto kids = in.Kids(e.id & ~kBody);
  // from the last one with a written value on
  std::vector<uint32_t> run;
  for (uint32_t k : kids) {
    const Decl& y = in.u->decls[k];
    if (y.kind != DeclKind::EnumMember) continue;
    if (IsOff(Same(d, k))) continue;
    string s = Slice(d.f, y.nameSpan.end(), y.span.end());
    if (s.find('=') != s.npos) run.clear();
    run.push_back(k);
    if (k == (d.id & ~kBody)) break;
  }
  if (run.empty() || run.back() != (d.id & ~kBody)) return false;
  const Decl first = in.u->decls[run[0]];
  string s = Slice(d.f, first.nameSpan.end(), first.span.end());
  const size_t eq = s.find('=');
  long long base = 0;
  if (eq != s.npos) {
    sv r = sv(s).substr(eq + 1);
    // + - * | & ^ << >> ~ ( ) numbers and other enumerators of it
    std::function<bool(long long&, int)> expr;
    auto skip = [&] {
      while (!r.empty() && r[0] == ' ') r.remove_prefix(1);
    };
    std::function<bool(long long&)> prim = [&](long long& o) {
      skip();
      if (r.empty()) return false;
      if (r[0] == '(') {
        r.remove_prefix(1);
        if (!expr(o, 0)) return false;
        skip();
        if (r.empty() || r[0] != ')') return false;
        r.remove_prefix(1);
        return true;
      }
      if (r[0] == '-' || r[0] == '~' || r[0] == '+') {
        const char c = r[0];
        r.remove_prefix(1);
        if (!prim(o)) return false;
        o = c == '-' ? (long long)(0 - (unsigned long long)o) : c == '~' ? ~o : o;
        return true;
      }
      if (r[0] == '\'' && r.size() > 2 && r[1] != '\\' && r[2] == '\'') {
        o = (unsigned char)r[1];
        r.remove_prefix(3);
        return true;
      }
      size_t n = 0;
      while (n < r.size() && (isalnum((unsigned char)r[n]) || r[n] == '_' || r[n] == '\'')) n++;
      string w(r.substr(0, n));
      if (w.empty()) return false;
      r.remove_prefix(n);
      if (isdigit((unsigned char)w[0])) {
        w.erase(std::remove(w.begin(), w.end(), '\''), w.end());
        while (!w.empty() && strchr("uUlLzZ", w.back())) w.pop_back();
        const bool bin = w.size() > 2 && (w[1] == 'b' || w[1] == 'B');
        char* end = nullptr;
        o = (long long)strtoull(w.c_str() + (bin ? 2 : 0), &end, bin ? 2 : 0);
        return end && !*end;
      }
      auto [b, z] = in.Named(e.id & ~kBody, in.Find(w));
      if (b != z && first.span.pos > in.u->decls[b->d].span.pos) return ValueOf(Same(d, b->d), o, depth + 1);
      return false;
    };
    expr = [&](long long& o, int level) {
      if (level == 6) return prim(o);
      if (!expr(o, level + 1)) return false;
      for (;;) {
        skip();
        static const sv ops[] = {"|", "^", "&", "<<", ">>", "+", "-", "*"};
        static const int at[] = {0, 1, 2, 3, 3, 4, 4, 5};
        int k = -1;
        for (int i = 0; i < 8; i++)
          if (at[i] == level && r.starts_with(ops[i]) && !(r.size() > 1 && r[0] == r[1] && ops[i].size() == 1 && r[0] != '-')) k = i;
        if (k < 0) return true;
        r.remove_prefix(ops[k].size());
        long long b = 0;
        if (!expr(b, level + 1)) return false;
        const unsigned long long x1 = (unsigned long long)o, x2 = (unsigned long long)b;
        o = (long long)(k == 0 ? x1 | x2 : k == 1 ? x1 ^ x2 : k == 2 ? x1 & x2 : k == 3 ? x1 << (x2 & 63) : k == 4 ? (unsigned long long)(o >> (x2 & 63))
                        : k == 5 ? x1 + x2 : k == 6 ? x1 - x2 : x1 * x2);
      }
    };
    if (!expr(base, 0)) return false;
    skip();
    if (!r.empty() && r[0] != ',') return false;
  }
  v = (long long)((unsigned long long)base + run.size() - 1);
  return true;
}

string Binder::Value(DH d) {
  long long v = 0;
  if (ValueOf(d, v)) return std::to_string(v);
  string s = Slice(d.f, D(d).nameSpan.end(), D(d).span.end());
  const size_t eq = s.find('=');
  if (eq == s.npos) return "";
  s = s.substr(eq + 1);
  while (!s.empty() && s[0] == ' ') s.erase(0, 1);
  while (!s.empty() && (s.back() == ',' || s.back() == ' ')) s.pop_back();
  return Shortened(s, 120);
}

// ---------------------------------------------------------------- hover
string Binder::Describe(Mem m, T type) {
  const DH d = m.d;
  const Decl x = D(d);
  const sv t = Text(d.f);
  auto trim = [](string s, const char* what) {
    while (!s.empty() && strchr(what, s.back())) s.pop_back();
    return s;
  };
  switch (x.kind) {
    case DeclKind::Namespace: return "namespace " + PathName(d);
    case DeclKind::Label: return "(label) " + string(Name(d));
    case DeclKind::Macro: {
      string s = "#define " + string(Name(d));
      if (x.nameSpan.end() < t.size() && t[x.nameSpan.end()] == '(')
        s += Slice(d.f, x.nameSpan.end(), x.body.len ? x.body.pos : x.span.end());
      if (x.body.len) {
        sv b = t.substr(std::min<size_t>(x.body.pos, t.size()), x.body.len);
        if (b.find('\n') == b.npos) return Shortened(s + " " + Slice(d.f, x.body.pos, x.body.end()), 600);
        string lines;
        int n = 0;
        for (char c : b) {
          if (c == '\r') continue;
          if (c == '\n' && ++n == 12) {
            lines += "\n...";
            break;
          }
          lines += c;
        }
        s += (lines[0] == '\\' ? " " : " ") + Shortened(lines, 1200);
      }
      return s;
    }
    case DeclKind::EnumMember: {
      const string v = Value(d);
      return PathName(d) + (v.empty() ? "" : " = " + v);
    }
    case DeclKind::TypeParam: {
      if (x.flags & F_Const) return "(template parameter) " + NodeDecl(TypeNode(d), string(Name(d)));
      return "(template parameter) " + trim(Slice(d.f, x.span.pos, x.span.end()), " ,>");
    }
    case DeclKind::Class: case DeclKind::Struct: case DeclKind::Interface: case DeclKind::Object: case DeclKind::Enum: {
      const uint32_t from = x.span.pos, to = x.body.len ? x.body.pos : x.span.end();
      if (!x.nameSpan.len || x.nameSpan.pos < from || x.nameSpan.pos > to) {  // typedef struct { } X;
        const sv w = t.substr(std::min<size_t>(from, t.size()), 60);
        const char* what = x.kind == DeclKind::Enum ? "enum " : w.find("union") < 12 ? "union " : x.kind == DeclKind::Class ? "class " : "struct ";
        return what + PathName(d);
      }
      return Shortened(trim(Slice(d.f, from, x.nameSpan.pos) + " " + PathName(d) + (to > x.nameSpan.end() && t[x.nameSpan.end()] != ' ' ? "" : " ") +
                          Slice(d.f, x.nameSpan.end(), to), " ;{"), 600);
    }
    case DeclKind::TypeAlias: {
      const string s = Slice(d.f, x.span.pos, x.span.end());
      if (s.starts_with("using") || s.starts_with("template")) return Shortened(trim(s, " ;"), 400);
      if (!x.type) return "typedef " + PathName(d);
      return Shortened("typedef " + NodeDecl(TypeNode(d), PathName(d), (x.flags & F_Readonly) != 0), 400);
    }
    default: break;
  }
  if (IsFn(x.kind)) {
    uint32_t name = x.nameSpan.len ? x.nameSpan.pos : x.span.pos;
    if (Outside(d) && x.bases.count) name = std::min(name, N({d.f, I(d).u->lists[x.bases.first] | (d.id & kBody)}).span.pos);
    string s = Slice(d.f, x.span.pos, std::max(name, x.span.pos));
    // _NODISCARD _CONSTEXPR20 size_type size()
    string head;
    if (s.starts_with("template <")) {
      int depth = 0;
      size_t i = 9;
      for (; i < s.size(); i++) {
        if (s[i] == '<') depth++;
        else if (s[i] == '>' && !--depth) break;
      }
      if (i + 2 < s.size() && s[i + 1] == ' ') head = s.substr(0, i + 2), s.erase(0, i + 2);
    }
    for (size_t e; s.starts_with("_") && (e = s.find(' ')) != s.npos && std::all_of(s.begin(), s.begin() + e, [](char c) { return c == '_' || (c >= 'A' && c <= 'Z') || isdigit((unsigned char)c); });)
      s.erase(0, e + 1);
    s = head + s;
    if (!s.empty()) s += (s.back() == '*' || s.back() == '&') && name && (unsigned char)t[name - 1] > ' ' ? "" : " ";
    s += PathName(d);
    uint32_t open = 0;
    const uint32_t limit = std::min<uint32_t>(x.body.len ? x.body.pos : x.span.end(), (uint32_t)t.size());
    const uint32_t from = x.nameSpan.len ? x.nameSpan.end() : x.span.pos, e = PastParams(t, from, limit, &open);
    if (e == from) return Shortened(s + "()", 600);
    s += Slice(d.f, open, e);
    uint32_t z = e;  // const noexcept -> int
    while (z < limit && t[z] != ';' && t[z] != '{') {
      if (t[z] == ':') {
        if (z + 1 < limit && t[z + 1] == ':') {
          z += 2;
          continue;
        }
        break;
      }
      z++;
    }
    const string rest = trim(Slice(d.f, e, z), " ;{");
    if (!rest.empty()) s += " " + rest;
    return Shortened(s, 800);
  }
  // variables
  string s = x.kind == DeclKind::Local ? "(local) " : x.kind == DeclKind::Param ? "(parameter) " : "";
  if (x.flags & F_Static && x.kind != DeclKind::Param) s += "static ";
  if (x.flags & F_Const) s += "constexpr ";
  const string name = PathName(d);
  if (x.kind == DeclKind::Field && m.in && x.type && !Outside(d) && Knows(type) && Depends(TypeOfNode(TypeNode(d)))) {
    s += PrintDecl(type, name);  // "_Ty2 second" of a certain pair
  } else if (x.type) {
    s += NodeDecl(TypeNode(d), name, (x.flags & F_Readonly) && !(x.flags & F_Const));
  } else {
    sv before = t.substr(0, x.nameSpan.pos);
    while (!before.empty() && (unsigned char)before.back() <= ' ') before.remove_suffix(1);
    const bool ref = before.ends_with('&');
    const string n = ref ? "&" + name : name;
    const string it = Knows(type) ? "" : IteratorName(d);
    s += !it.empty() ? (x.flags & F_Readonly ? "const " : "") + it + " " + n : Knows(type) ? PrintDecl(type, n) : (x.flags & F_Readonly && !(x.flags & F_Const) ? "const " : "") + string("auto ") + n;
  }
  if (const size_t k = s.rfind(name); k != s.npos && s.compare(k + name.size(), 2, "[]") == 0) {  // the sizes as written
    size_t e = k + name.size(), a = x.nameSpan.end(), b = a;
    while (s.compare(e, 2, "[]") == 0) e += 2;
    for (int depth = 0; b < std::min<size_t>(x.span.end(), t.size()); b++) {
      if (t[b] == '[') depth++;
      else if (t[b] == ']') depth--;
      else if (!depth && (unsigned char)t[b] > ' ') break;
    }
    const string dims = Slice(d.f, (uint32_t)a, (uint32_t)b);
    if (!dims.empty()) s.replace(k + name.size(), e - k - name.size(), dims);
  }
  if (x.kind == DeclKind::Field && x.nameSpan.len && !Outside(d)) {
    const string r = Slice(d.f, x.nameSpan.end(), x.span.end());
    if (r.starts_with(" :") || (r.starts_with(":") && !r.starts_with("::"))) s += " " + trim(r.substr(r.find(':')), " ;,");
  }
  if (x.flags & (F_Const | F_Readonly | F_Optional) || (x.kind == DeclKind::Field && !Outside(d))) {
    const string r = Slice(d.f, x.nameSpan.end(), x.span.end());
    const size_t eq = r.find('=');
    if (eq != r.npos && r.size() - eq < 80 && r.find('{') == r.npos) s += " " + trim(r.substr(eq), " ;,)");
  }
  return Shortened(s, 600);
}

// auto it = m.find(1): std::map<...>::iterator, which is not followed further than what it leads to
string Binder::IteratorName(DH d) {
  const DH at = ToBody(d);
  if (!at) return "";
  const ExprId init = D(at).init;
  if (!init) return "";
  const EH e{at.f, init};
  if (E(e).kind != ExprKind::Call) return "";
  const Call& c = BindCall(e);
  const EH callee{e.f, E(e).a};
  if (E(callee).kind != ExprKind::Member) return "";
  const T of = Bare(NoRef(BindName(callee).obj));  // (what declares it is often a base the reader never heard of)
  if (Y(of).k != K::Class) return "";
  string s;
  for (auto& m : c.v) {
    const Decl& x = D(m.d);
    if (!m.in || !x.type || !InStd(m.d)) return "";
    const NH n = TypeNode(m.d);
    if (N(n).kind != TypeKind::Name || !Str(n, N(n).name).ends_with("iterator")) return "";
    const string one = Print(of) + "::" + string(Str(n, N(n).name));
    if (s.empty()) s = one;
  }
  return s;
}

string Binder::Doc(DH d) {
  const Decl& x = D(d);
  const sv all = Text(d.f);
  if (!x.doc.len || x.doc.end() > all.size()) return "";
  sv t = Cut(all, x.doc.pos, x.doc.len);
  string out;
  while (!t.empty()) {
    const size_t e = t.find('\n');
    sv l = t.substr(0, e);
    t = e == t.npos ? sv() : t.substr(e + 1);
    auto trim = [&] {
      while (!l.empty() && (unsigned char)l.front() <= ' ') l.remove_prefix(1);
      while (!l.empty() && (unsigned char)l.back() <= ' ') l.remove_suffix(1);
    };
    trim();
    if (l.ends_with("*/")) l.remove_suffix(2), trim();
    if (l.starts_with("/*")) {
      l.remove_prefix(2);
      while (!l.empty() && (l[0] == '*' || l[0] == '!' || l[0] == '<')) l.remove_prefix(1);
    } else if (l.starts_with("//")) {
      l.remove_prefix(2);
      while (!l.empty() && (l[0] == '/' || l[0] == '!' || l[0] == '<')) l.remove_prefix(1);
    } else if (l.starts_with("*")) {
      while (!l.empty() && l[0] == '*') l.remove_prefix(1);
    }
    trim();
    if (!l.empty() && l.find_first_not_of("-=*/#~_ ") == l.npos) continue;  // a ruler
    string s(l);
    for (const char* tag : {"@brief ", "\\brief ", "@details ", "\\details ", "<summary>", "</summary>", "<remarks>", "</remarks>"})
      for (size_t i; (i = s.find(tag)) != s.npos;) s.erase(i, strlen(tag));
    for (const char* tag : {"@param", "\\param", "@return", "\\return", "@note", "\\note", "@see", "\\see", "@tparam", "\\tparam", "@throws", "\\throws"})
      if (s.starts_with(tag)) {
        s.erase(0, 1);
        s[0] = (char)toupper((unsigned char)s[0]);
        break;
      }
    if (s.empty() && (out.empty() || out.ends_with("\n\n"))) continue;
    out += s + "\n";
    if (out.size() > 4000) {
      out += "...";
      break;
    }
  }
  while (!out.empty() && (unsigned char)out.back() <= ' ') out.pop_back();
  return out;
}

}  // namespace lang::cpp
