// See classfile.h.
#pragma optimize("s", on)
#include "classfile.h"

#include <cmath>
#include <set>

#include "lexer.h"

namespace lang::java {
namespace {

using sv = std::string_view;

struct Reader {
  const uint8_t *p, *e;
  bool bad = false;
  explicit Reader(sv s) : p((const uint8_t*)s.data()), e(p + s.size()) {}
  size_t Left() const { return (size_t)(e - p); }
  uint32_t U(int n) {
    if (Left() < (size_t)n) return bad = true, p = e, 0;
    uint32_t v = 0;
    while (n--) v = v << 8 | *p++;
    return v;
  }
  uint8_t U1() { return (uint8_t)U(1); }
  uint16_t U2() { return (uint16_t)U(2); }
  uint32_t U4() { return U(4); }
  sv Bytes(size_t n) {
    if (Left() < n) return bad = true, p = e, sv();
    sv s((const char*)p, n);
    p += n;
    return s;
  }
};

enum : uint16_t {
  A_Public = 1, A_Private = 2, A_Protected = 4, A_Static = 8, A_Final = 16, A_Bridge = 64, A_Varargs = 128, A_Interface = 0x200,
  A_Abstract = 0x400, A_Synthetic = 0x1000, A_Annotation = 0x2000, A_Enum = 0x4000, A_Module = 0x8000
};

struct Attr {
  sv name, data;
};
struct Member {
  uint16_t access = 0;
  sv name, desc;
  std::vector<Attr> attrs;
  sv Find(const char* n) const {
    for (auto& a : attrs)
      if (a.name == n) return a.data;
    return {};
  }
  bool Has(const char* n) const {
    return std::any_of(attrs.begin(), attrs.end(), [&](auto& a) { return a.name == n; });
  }
};
struct Inner {
  sv name, outer, simple;
  uint16_t access;
};

struct ClassFile {
  string bytes;
  std::vector<uint32_t> pool;  // offsets of the entries (of their tag)
  Member self;                 // access and attributes
  sv name, super;
  std::vector<sv> interfaces;
  std::vector<Member> fields, methods;
  std::vector<Inner> inner;

  sv Const(uint32_t i, uint8_t tag) const {  // the data of the entry, behind the tag
    if (i >= pool.size() || !pool[i] || (uint8_t)bytes[pool[i]] != tag) return {};
    return sv(bytes).substr(pool[i] + 1);
  }
  sv Utf8(uint32_t i) const {
    Reader r(Const(i, 1));
    if (!r.Left()) return {};
    const uint16_t n = r.U2();
    return r.Bytes(n);
  }
  sv ClassName(uint32_t i) const {
    Reader r(Const(i, 7));
    return r.Left() ? Utf8(r.U2()) : sv();
  }

  bool Parse() {
    Reader r(bytes);
    if (r.U4() != 0xCAFEBABE) return false;
    r.U4();
    const uint32_t n = r.U2();
    pool.assign(std::max(n, 1u), 0);
    for (uint32_t i = 1; i < n && !r.bad; i++) {
      pool[i] = (uint32_t)((const char*)r.p - bytes.data());
      const uint8_t tag = r.U1();
      switch (tag) {
        case 1: r.Bytes(r.U2()); break;
        case 3: case 4: case 9: case 10: case 11: case 12: case 17: case 18: r.Bytes(4); break;
        case 5: case 6: r.Bytes(8), i++; break;
        case 7: case 8: case 16: case 19: case 20: r.Bytes(2); break;
        case 15: r.Bytes(3); break;
        default: return false;
      }
    }
    if (r.bad) return false;
    self.access = r.U2(), name = ClassName(r.U2()), super = ClassName(r.U2());
    for (uint32_t k = r.U2(); k-- && !r.bad;) interfaces.push_back(ClassName(r.U2()));
    Members(r, fields), Members(r, methods);
    Attributes(r, self.attrs);
    Reader in(self.Find("InnerClasses"));
    if (in.Left())
      for (uint32_t k = in.U2(); k--;) {
        const uint32_t a = in.U2(), b = in.U2(), c = in.U2(), f = in.U2();
        if (in.bad) break;
        inner.push_back({ClassName(a), ClassName(b), Utf8(c), (uint16_t)f});
      }
    return !name.empty();
  }
  void Members(Reader& r, std::vector<Member>& out) {
    for (uint32_t k = r.U2(); k-- && !r.bad;) {
      Member m;
      m.access = r.U2(), m.name = Utf8(r.U2()), m.desc = Utf8(r.U2());
      Attributes(r, m.attrs);
      if (!r.bad) out.push_back(std::move(m));
    }
  }
  void Attributes(Reader& r, std::vector<Attr>& out) {
    for (uint32_t k = r.U2(); k-- && !r.bad;) {
      const sv n = Utf8(r.U2());
      const sv d = r.Bytes(r.U4());
      if (!r.bad) out.push_back({n, d});
    }
  }
};

bool Identifier(sv s) {
  if (s.empty() || isdigit((unsigned char)s[0])) return false;
  for (unsigned char c : s)
    if (!(isalnum(c) || c == '_' || c == '$' || c >= 0x80)) return false;
  if (s.size() > 12) return true;
  for (uint8_t k = 1; k < K_LastReserved; k++)
    if (s == KwText(k)) return false;
  return true;
}

struct Writer {
  const ClassSource& from;
  sv package;
  string out;
  std::unordered_map<string, string> shorts;  // simple name -> the full name it stands for here
  std::set<string> imports;
  int depth = 0;

  explicit Writer(const ClassSource& f) : from(f) {}

  // ---- names
  // The name of a top-level class as it is written here.
  string TopLevel(sv name) {
    const size_t slash = name.rfind('/');
    const sv pkg = slash == sv::npos ? sv() : name.substr(0, slash), simple = name.substr(slash + 1);
    string full(name);
    std::replace(full.begin(), full.end(), '/', '.');
    auto [it, fresh] = shorts.emplace(string(simple), full);
    if (!fresh) return it->second == full ? string(simple) : full;
    if (pkg == package) return string(simple);
    if (pkg.empty()) return full;
    // (a class of the own package has the simple name otherwise)
    if (pkg != "java/lang" || from.Has((package.empty() ? "" : string(package) + "/") + string(simple))) imports.insert(full);
    return string(simple);
  }
  string ClassName(sv name, const ClassFile& c, int level = 0) {
    if (level < 20) {
      for (auto& i : c.inner)
        if (i.name == name && !i.simple.empty()) {
          if (i.outer.empty()) return string(i.simple);  // a local class
          return ClassName(i.outer, c, level + 1) + "." + string(i.simple);
        }
      const size_t d = name.rfind('$'), s = name.rfind('/');
      if (d != sv::npos && d > (s == sv::npos ? 0 : s + 1) && d + 1 < name.size() && !isdigit((unsigned char)name[d + 1]))
        if (from.Has(name.substr(0, d)) || !from.Has(name)) return ClassName(name.substr(0, d), c, level + 1) + "." + string(name.substr(d + 1));
    }
    return TopLevel(name);
  }

  // ---- signatures. Every function takes what it reads from the front of `s`.
  string TypeOf(sv& s, const ClassFile& c, int level = 0) {
    if (s.empty() || level > 60) return s = {}, "Object";
    const char k = s[0];
    s.remove_prefix(1);
    switch (k) {
      case 'B': return "byte";
      case 'C': return "char";
      case 'D': return "double";
      case 'F': return "float";
      case 'I': return "int";
      case 'J': return "long";
      case 'S': return "short";
      case 'Z': return "boolean";
      case 'V': return "void";
      case '[': return TypeOf(s, c, level + 1) + "[]";
      case 'T': {
        const size_t z = s.find(';');
        const string n(s.substr(0, z));
        s = z == sv::npos ? sv() : s.substr(z + 1);
        return n;
      }
      case 'L': {
        size_t z = s.find_first_of(";<.");
        if (z == sv::npos) return s = {}, "Object";
        string n = ClassName(s.substr(0, z), c);
        s.remove_prefix(z);
        for (;;) {
          if (s.empty()) return n;
          if (s[0] == '<') n += Args(s, c, level);
          if (s.empty()) return n;
          if (s[0] == '.') {
            z = s.find_first_of(";<.", 1);
            if (z == sv::npos) return s = {}, n;
            n += "." + string(s.substr(1, z - 1));
            s.remove_prefix(z);
            continue;
          }
          s.remove_prefix(1);  // ;
          return n;
        }
      }
    }
    s = {};
    return "Object";
  }
  string Args(sv& s, const ClassFile& c, int level) {  // at '<'
    string r = "<";
    s.remove_prefix(1);
    while (!s.empty() && s[0] != '>') {
      if (r.size() > 1) r += ", ";
      if (s[0] == '*') {
        r += "?", s.remove_prefix(1);
      } else if (s[0] == '+' || s[0] == '-') {
        r += s[0] == '+' ? "? extends " : "? super ";
        s.remove_prefix(1);
        r += TypeOf(s, c, level + 1);
      } else {
        r += TypeOf(s, c, level + 1);
      }
    }
    if (!s.empty()) s.remove_prefix(1);
    return r + ">";
  }
  string TypeParams(sv& s, const ClassFile& c) {
    if (s.empty() || s[0] != '<') return {};
    string r = "<";
    s.remove_prefix(1);
    while (!s.empty() && s[0] != '>') {
      if (r.size() > 1) r += ", ";
      const size_t z = s.find(':');
      if (z == sv::npos) return s = {}, string();
      r += s.substr(0, z);
      s.remove_prefix(z);
      bool any = false;
      while (!s.empty() && s[0] == ':') {
        s.remove_prefix(1);
        if (s.empty() || s[0] == ':') continue;  // no class, only interfaces
        const string b = TypeOf(s, c);
        if (b == "Object") continue;
        r += (any ? " & " : " extends ") + b, any = true;
      }
    }
    if (!s.empty()) s.remove_prefix(1);
    return r + ">";
  }

  // ---- declarations
  void Line(const string& s) { out.append((size_t)depth * 4, ' ') += s + "\n"; }
  static string Access(uint16_t a) { return a & A_Public ? "public " : a & A_Protected ? "protected " : a & A_Private ? "private " : ""; }

  string Constant(const ClassFile& c, const Member& f) {
    Reader r(f.Find("ConstantValue"));
    if (r.Left() < 2 || f.desc.empty()) return {};
    const uint16_t i = r.U2();
    const char k = f.desc[0];
    if (k == 'J') {
      Reader v(c.Const(i, 5));
      const uint64_t hi = v.U4(), lo = v.U4();
      return v.bad ? "" : std::to_string((int64_t)(hi << 32 | lo)) + "L";
    }
    if (k == 'D') {
      Reader v(c.Const(i, 6));
      const uint64_t b = (uint64_t)v.U4() << 32, w = b | v.U4();
      double d;
      memcpy(&d, &w, 8);
      char t[40];
      snprintf(t, sizeof t, "%.17g", d);
      return v.bad || !isfinite(d) ? "" : string(t) + (strpbrk(t, ".e") ? "" : ".0");
    }
    if (k == 'F') {
      Reader v(c.Const(i, 4));
      const uint32_t w = v.U4();
      float d;
      memcpy(&d, &w, 4);
      char t[40];
      snprintf(t, sizeof t, "%.9g", d);
      return v.bad || !isfinite(d) ? "" : string(t) + "f";
    }
    if (k == 'L') {
      Reader v(c.Const(i, 8));
      if (!v.Left()) return {};
      const sv s = c.Utf8(v.U2());
      if (s.size() > 200) return {};
      string t = "\"";
      for (unsigned char ch : s) {
        if (ch == '"' || ch == '\\') t += '\\', t += (char)ch;
        else if (ch == '\n') t += "\\n";
        else if (ch == '\r') t += "\\r";
        else if (ch == '\t') t += "\\t";
        else if (ch < 32 || ch == 0xED) return {};
        else t += (char)ch;
      }
      return t + "\"";
    }
    Reader v(c.Const(i, 3));
    const int32_t n = (int32_t)v.U4();
    if (v.bad) return {};
    if (k == 'Z') return n ? "true" : "false";
    if (k == 'C') {
      if (n >= 32 && n < 127 && n != '\'' && n != '\\') return string("'") + (char)n + "'";
      char t[16];
      snprintf(t, sizeof t, "'\\u%04X'", (unsigned)n & 0xFFFF);
      return t;
    }
    return std::to_string(n);
  }

  // The names of the parameters by their place in the descriptor.
  std::vector<string> Names(const ClassFile& c, const Member& m, const std::vector<int>& slots) {
    std::vector<string> r(slots.size());
    Reader p(m.Find("MethodParameters"));
    if (p.Left()) {
      const size_t n = p.U1();
      if (n == slots.size())
        for (auto& s : r) {
          const sv name = c.Utf8(p.U2());
          if (Identifier(name)) s = name;
          p.U2();
        }
      return r;
    }
    Reader code(m.Find("Code"));
    if (!code.Left()) return r;
    code.U4();
    code.Bytes(code.U4());
    code.Bytes((size_t)code.U2() * 8);
    std::vector<Attr> attrs;
    const_cast<ClassFile&>(c).Attributes(code, attrs);
    for (auto& a : attrs) {
      if (a.name != "LocalVariableTable") continue;
      Reader t(a.data);
      for (uint32_t k = t.U2(); k-- && !t.bad;) {
        const uint16_t start = t.U2();
        t.U2();
        const sv name = c.Utf8(t.U2());
        t.U2();
        const int slot = t.U2();
        if (start || t.bad || !Identifier(name)) continue;
        for (size_t i = 0; i < slots.size(); i++)
          if (slots[i] == slot && r[i].empty()) r[i] = name;
      }
    }
    return r;
  }

  void Method(const ClassFile& c, const Member& m, sv simple, bool inner) {
    const bool ctor = m.name == "<init>", iface = (c.self.access & A_Interface) != 0;
    if (m.access & (A_Synthetic | A_Bridge | A_Private) || m.name == "<clinit>" || (!ctor && !Identifier(m.name)) || m.desc.empty() || m.desc[0] != '(') return;
    // the parameters, by the descriptor
    std::vector<string> types;
    std::vector<int> slots;
    sv d = m.desc.substr(1);
    int slot = m.access & A_Static ? 0 : 1;
    while (!d.empty() && d[0] != ')') {
      slots.push_back(slot);
      slot += d[0] == 'J' || d[0] == 'D' ? 2 : 1;
      sv one = d;  // (not to name the classes twice: the signature may do it)
      size_t k = 0;
      while (k < d.size() && d[k] == '[') k++;
      if (k < d.size() && d[k] == 'L') k = d.find(';', k);
      if (k == sv::npos || k >= d.size()) return;
      d.remove_prefix(k + 1);
      types.push_back(string(one.substr(0, k + 1)));
    }
    if (d.empty()) return;
    std::vector<string> names = Names(c, m, slots);
    const size_t all = types.size();
    string head, ret;
    std::vector<string> thrown;
    size_t skip = 0;
    Reader sig(m.Find("Signature"));
    sv s = sig.Left() ? c.Utf8(sig.U2()) : sv();
    if (!s.empty()) {
      head = TypeParams(s, c);
      if (s.empty() || s[0] != '(') return;
      s.remove_prefix(1);
      types.clear();
      while (!s.empty() && s[0] != ')') types.push_back(TypeOf(s, c));
      if (!s.empty()) s.remove_prefix(1);
      ret = TypeOf(s, c);
      while (!s.empty() && s[0] == '^') s.remove_prefix(1), thrown.push_back(TypeOf(s, c));
      skip = all > types.size() ? all - types.size() : 0;
    } else {
      if (ctor) skip = std::min<size_t>(all, c.self.access & A_Enum ? 2 : inner ? 1 : 0);
      types.erase(types.begin(), types.begin() + (ptrdiff_t)skip);
      for (auto& t : types) {
        sv x = t;
        t = TypeOf(x, c);
      }
      d.remove_prefix(1);
      ret = TypeOf(d, c);
    }
    if (thrown.empty()) {
      Reader ex(m.Find("Exceptions"));
      if (ex.Left())
        for (uint32_t k = ex.U2(); k-- && !ex.bad;)
          if (const sv n = c.ClassName(ex.U2()); !n.empty()) thrown.push_back(ClassName(n, c));
    }
    string t = iface ? "" : Access(m.access);
    if (m.access & A_Static) t += "static ";
    else if (iface && !(m.access & A_Abstract)) t += "default ";
    if (m.access & A_Abstract && !iface) t += "abstract ";
    if (m.access & A_Final) t += "final ";
    if (!head.empty()) t += head + " ";
    t += ctor ? string(simple) : ret + " " + string(m.name);
    t += "(";
    for (size_t i = 0; i < types.size(); i++) {
      string& ty = types[i];
      if (i + 1 == types.size() && m.access & A_Varargs && ty.ends_with("[]")) ty.resize(ty.size() - 2), ty += "...";
      const string n = i + skip < names.size() ? names[i + skip] : string();
      t += (i ? ", " : "") + ty + " " + (n.empty() ? "arg" + std::to_string(i) : n);
    }
    t += ")";
    for (size_t i = 0; i < thrown.size(); i++) t += (i ? ", " : " throws ") + thrown[i];
    Line(t + ";");
  }

  void Class(const ClassFile& c, sv simple, uint16_t access, bool inner, std::unordered_set<string>& seen) {
    if (depth > 20 || out.size() > (8u << 20)) return;
    const bool iface = (access & A_Interface) != 0, anno = (access & A_Annotation) != 0, en = (access & A_Enum) != 0;
    const bool record = c.super == "java/lang/Record";
    string t = Access(access);
    if (depth && access & A_Static && !iface && !en && !record) t += "static ";
    if (access & A_Abstract && !iface && !en) t += "abstract ";
    if (access & A_Final && !en && !record) t += "final ";
    Reader permits(c.self.Find("PermittedSubclasses"));
    if (permits.Left() && !en) t += "sealed ";
    t += anno ? "@interface " : iface ? "interface " : en ? "enum " : record ? "record " : "class ";
    t += simple;
    string super;
    std::vector<string> ifaces;
    Reader sig(c.self.Find("Signature"));
    sv s = sig.Left() ? c.Utf8(sig.U2()) : sv();
    if (!s.empty()) {
      t += TypeParams(s, c);
      super = TypeOf(s, c);
      while (!s.empty()) ifaces.push_back(TypeOf(s, c));
    } else {
      if (!c.super.empty()) super = ClassName(c.super, c);
      for (sv i : c.interfaces)
        if (!i.empty()) ifaces.push_back(ClassName(i, c));
    }
    std::unordered_set<sv> components;
    if (record) {
      t += "(";
      Reader r(c.self.Find("Record"));
      if (r.Left())
        for (uint32_t k = r.U2(); k-- && !r.bad;) {
          Member m;
          m.name = c.Utf8(r.U2()), m.desc = c.Utf8(r.U2());
          const_cast<ClassFile&>(c).Attributes(r, m.attrs);
          if (r.bad || !Identifier(m.name)) break;
          Reader g(m.Find("Signature"));
          sv x = g.Left() ? c.Utf8(g.U2()) : m.desc;
          t += (components.empty() ? "" : ", ") + TypeOf(x, c) + " " + string(m.name);
          components.insert(m.name);
        }
      t += ")";
    }
    if (!iface && !en && !record && super != "Object" && !super.empty()) t += " extends " + super;
    if (anno) ifaces.clear();
    for (size_t i = 0; i < ifaces.size(); i++) t += (i ? ", " : iface ? " extends " : " implements ") + ifaces[i];
    if (permits.Left() && !en) {
      const uint32_t n = permits.U2();
      for (uint32_t k = 0; k < n && !permits.bad; k++)
        if (const sv p = c.ClassName(permits.U2()); !p.empty()) t += (k ? ", " : " permits ") + ClassName(p, c);
    }
    Line(t + " {");
    depth++;
    size_t at = out.size();
    auto gap = [&] {
      if (out.size() > at) out += "\n";
      at = out.size();
    };
    if (en) {
      string list;
      for (auto& f : c.fields)
        if (f.access & A_Enum && Identifier(f.name)) list += (list.empty() ? "" : ",\n" + string((size_t)depth * 4, ' ')) + string(f.name);
      Line(list + ";");
      gap();
    }
    for (auto& f : c.fields) {
      if (f.access & (A_Synthetic | A_Enum | A_Private) || !Identifier(f.name)) continue;
      Reader g(f.Find("Signature"));
      sv x = g.Left() ? c.Utf8(g.U2()) : f.desc;
      string l = iface ? "" : Access(f.access);
      if (f.access & A_Static && !iface) l += "static ";
      if (f.access & A_Final && !iface) l += "final ";
      l += TypeOf(x, c) + " " + string(f.name);
      if (const string v = Constant(c, f); !v.empty()) l += " = " + v;
      Line(l + ";");
    }
    gap();
    for (auto& m : c.methods) {
      if (en && ((m.name == "values" && m.desc.starts_with("()")) || (m.name == "valueOf" && m.desc.starts_with("(Ljava/lang/String;)")))) continue;
      if (record && components.count(m.name) && m.desc.starts_with("()")) continue;
      Method(c, m, simple, inner);
    }
    for (auto& i : c.inner) {
      if (i.outer != c.name || i.access & (A_Synthetic | A_Private) || !Identifier(i.simple) || !seen.insert(string(i.name)).second) continue;
      ClassFile n;
      if (!from.Class(i.name, n.bytes) || !n.Parse()) continue;
      gap();
      Class(n, i.simple, i.access, !(i.access & (A_Static | A_Interface)), seen);
    }
    depth--;
    Line("}");
  }
};

}  // namespace

string ClassText(const ClassSource& from, sv name, sv origin) {
  ClassFile c;
  if (!from.Class(name, c.bytes) || !c.Parse() || c.self.access & A_Module) return {};
  const size_t slash = name.rfind('/');
  const sv simple = name.substr(slash + 1);
  if (!Identifier(simple)) return {};
  Writer w(from);
  w.package = slash == sv::npos ? sv() : name.substr(0, slash);
  string full(name);
  std::replace(full.begin(), full.end(), '/', '.');
  w.shorts[string(simple)] = full;
  for (auto& i : c.inner)  // the names of nested types are taken
    if (i.name.starts_with(name) && !i.simple.empty()) w.shorts.emplace(string(i.simple), "");
  std::unordered_set<string> seen{string(name)};
  w.Class(c, simple, c.self.access, false, seen);
  string head = "// " + string(origin) + ": declarations only, made by Glance from the class file\n\n";
  if (slash != sv::npos) {
    string p(w.package);
    std::replace(p.begin(), p.end(), '/', '.');
    head += "package " + p + ";\n\n";
  }
  for (auto& i : w.imports) head += "import " + i + ";\n";
  if (!w.imports.empty()) head += "\n";
  return head + w.out;
}

}  // namespace lang::java
