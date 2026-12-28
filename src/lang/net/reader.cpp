// One type of an assembly as a Unit (the contract is in metadata.h), and optionally the Details.
//
// How C# things that metadata has no word for are recognised:
//  - What compilers encode in attributes (string?, dynamic, tuple names) is a list of marks, one per node of the type
//    in the order the signature has them; Marks walks along while the signature is decoded.
//  - virtual / override / sealed are worked out from the virtual, newslot and final bits as the C# compiler does.
//  - Members that C# cannot name (a '<' or a '.' in the name: compiler-generated ones, explicit interface
//    implementations of other compilers) are left out. The members a compiler gives a record (Deconstruct, Equals, ...)
//    can be called, so they are there, with F_Implicit.
//  - A property with parameters that is not the default member of its type (Visual Basic, COM) has no syntax in C#;
//    its accessors are given as the methods C# has to call; also when an accessor does not have the parameters of the
//    property (the static IsNone of an F# option).
//  - extension(T x) { ... } (C# 14) is an anonymous Class as in the C# front end. The static methods that implement
//    the extension methods in it are there too: they are ordinary extension methods. Those that implement the
//    extension properties are not.
//  - Type nodes are shared: a type that occurs a hundred times in a Unit is one node.
//
// Limits: a signature is followed 100 levels deep, nested types 32, and the whole work of one Read is bounded by the
// size of the metadata, so that rows of a damaged file that all point at the same data cannot multiply it.
#include "assembly.h"

namespace lang::net {

namespace {
constexpr int kMaxDepth = 100;
constexpr uint32_t kAlways = F_Ambient | F_NoBody;

uint32_t HashStr(std::string_view s) {
  uint32_t h = 2166136261u;
  for (unsigned char c : s) h = (h ^ c) * 16777619u;
  return h ^ h >> 15;
}

// Open addressing over ids kept elsewhere; 0 is a free slot.
class IdTable {
 public:
  template <class Eq, class HashOf>
  uint32_t* Find(uint32_t hash, Eq eq, HashOf hashOf) {
    if ((used_ + 1) * 4 > slots_.size() * 3) {
      std::vector<uint32_t> old(slots_.empty() ? 64 : slots_.size() * 2);
      old.swap(slots_);
      for (uint32_t id : old)
        if (id) *Free(hashOf(id)) = id;
    }
    size_t mask = slots_.size() - 1;
    for (size_t i = hash & mask;; i = (i + 1) & mask) {
      if (!slots_[i]) return used_++, &slots_[i];  // the caller fills it
      if (eq(slots_[i])) return &slots_[i];
    }
  }

 private:
  uint32_t* Free(uint32_t hash) {
    size_t mask = slots_.size() - 1, i = hash & mask;
    while (slots_[i]) i = (i + 1) & mask;
    return &slots_[i];
  }
  std::vector<uint32_t> slots_;
  size_t used_ = 0;
};

// The marks that go with one type: see the comment at the top.
struct Marks {
  uint8_t every = 0;               // nullability when there is one for all nodes: 0 unknown, 1 not null, 2 "?"
  bool hasDyn = false, dynRoot = false;
  Cursor nul{Blob{}}, dyn{Blob{}}, names{Blob{}};
  bool hasNul = false, hasNames = false;

  uint8_t Nullable() { return hasNul ? nul.p < nul.end ? nul.U1() : 0 : every; }
  bool Dynamic() {
    if (!hasDyn) return false;
    if (dynRoot) return dynRoot = hasDyn = false, true;
    return dyn.p < dyn.end && dyn.U1();
  }
  void SkipNames(uint32_t n) {
    std::string_view s;
    while (hasNames && n-- && names.Left()) names.SerString(s);
  }
};

struct Reader {
  const AssemblyImpl& a;
  const Tables& t;
  Unit& u;
  std::vector<Detail>* det;
  uint64_t steps = 0, limit;
  IdTable atoms, types;
  std::unordered_map<uint32_t, TypeId> named;     // TypeRef / TypeDef row (not generic) -> its node
  std::vector<uint32_t> stack;                    // type ids being collected
  std::vector<Atom> tvars, mvars;                 // names of the generic parameters in scope
  std::vector<uint32_t> paramRows;                // of the method being read, by sequence number

  Reader(const AssemblyImpl& as, Unit& unit, std::vector<Detail>* d)
      : a(as), t(as.t), u(unit), det(d), limit(200000 + (uint64_t)as.t.MetaSize()) {}

  bool Step() { return ++steps <= limit; }
  bool Over() const { return steps > limit; }

  // ---- building
  Atom Str(std::string_view s) {
    if (s.empty()) return 0;
    uint32_t* slot = atoms.Find(HashStr(s), [&](uint32_t i) { return u.atoms[i] == s; },
                                [&](uint32_t i) { return HashStr(u.atoms[i]); });
    if (!*slot) *slot = (uint32_t)u.atoms.size(), u.atoms.emplace_back(s);
    return *slot;
  }
  static uint32_t HashType(TypeKind k, Atom name, TypeId left, const uint32_t* args, uint32_t n) {
    uint32_t h = (uint32_t)k * 0x9E3779B1u ^ name * 0x85EBCA77u ^ left * 0xC2B2AE3Du ^ n;
    for (uint32_t i = 0; i < n; i++) h = (h ^ args[i]) * 0x01000193u;
    return h ^ h >> 13;
  }
  // `args` must not point into u.lists.
  TypeId Make(TypeKind k, Atom name, TypeId left, const uint32_t* args = nullptr, uint32_t n = 0) {
    uint32_t* slot = types.Find(
        HashType(k, name, left, args, n),
        [&](uint32_t i) {
          const Type& x = u.types[i];
          return x.kind == k && x.name == name && x.a == left && x.args.count == n &&
                 (!n || !memcmp(&u.lists[x.args.first], args, n * 4));
        },
        [&](uint32_t i) {
          const Type& x = u.types[i];
          return HashType(x.kind, x.name, x.a, u.lists.data() + x.args.first, x.args.count);
        });
    if (*slot) return *slot;
    *slot = (uint32_t)u.types.size();
    Type& x = u.types.emplace_back();
    x.kind = k, x.name = name, x.a = left;
    if (n) {
      x.args = {(uint32_t)u.lists.size(), n};
      u.lists.insert(u.lists.end(), args, args + n);
    }
    return *slot;
  }
  TypeId Prim(const char* word) { return Make(TypeKind::Prim, Str(word), 0); }
  List TakeList(size_t base) {
    List l;
    if (stack.size() > base) {
      l = {(uint32_t)u.lists.size(), (uint32_t)(stack.size() - base)};
      u.lists.insert(u.lists.end(), stack.begin() + (ptrdiff_t)base, stack.end());
    }
    stack.resize(base);
    return l;
  }
  DeclId Add(DeclKind k, uint32_t flags, Atom name, DeclId parent, uint32_t token) {
    Step();
    DeclId id = (DeclId)u.decls.size();
    Decl& d = u.decls.emplace_back();
    d.kind = k, d.flags = flags | kAlways, d.name = name, d.parent = parent;
    if (det) det->emplace_back().token = token;
    return id;
  }

  // ---- types
  Marks MarksOf(const Attrs& at, uint8_t context) const {
    Marks m;
    m.every = context;
    auto array = [&](Known k) {  // the elements of an array argument
      Cursor c(t.BlobAt(at.blob[k - A_First]));
      c.Fixed<uint16_t>();
      uint32_t n = c.Fixed<uint32_t>();
      if (n == 0xFFFFFFFF || n > c.Left()) c.Fail();
      return c;
    };
    if (at.Has(A_Nullable)) {
      Blob b = t.BlobAt(at.blob[A_Nullable - A_First]);
      if (b.n == 5) m.every = b.p[2];
      else m.nul = array(A_Nullable), m.hasNul = true;
    }
    if (at.Has(A_Dynamic)) {
      m.hasDyn = true;
      if (t.BlobAt(at.blob[A_Dynamic - A_First]).n <= 4) m.dynRoot = true;
      else m.dyn = array(A_Dynamic);
    }
    if (at.Has(A_TupleNames)) m.names = array(A_TupleNames), m.hasNames = true;
    return m;
  }

  TypeId Namespace(std::string_view ns) {
    TypeId left = 0;
    while (!ns.empty()) {
      size_t dot = ns.find('.');
      std::string_view part = ns.substr(0, dot);
      ns = dot == ns.npos ? std::string_view() : ns.substr(dot + 1);
      if (!part.empty()) left = Make(left ? TypeKind::Qualified : TypeKind::Name, Str(part), left);
    }
    return left;
  }

  // The type and those around it, innermost first.
  int Chain(Row r, uint32_t (&chain)[kMaxNesting]) const {
    int n = 0;
    for (uint32_t rid = r.rid; rid && n < kMaxNesting;) {
      chain[n++] = rid;
      if (r.tab == T_TypeRef) {
        Row s = t.Decode(C_ResolutionScope, t.Get(T_TypeRef, rid, 0));
        rid = s.tab == T_TypeRef ? s.rid : 0;
      } else {
        rid = a.Enclosing(rid);
      }
    }
    return n;
  }

  // A TypeRef or TypeDef with its type arguments, which are handed out to the outer types first.
  TypeId Named(Row r, const uint32_t* args = nullptr, uint32_t n = 0) {
    if (!r.rid) return 0;
    if (!n) {
      if (const char* w = KeywordOf(a.KnownOf(r))) return Prim(w);
      auto it = named.find((uint32_t)r.tab << 24 | r.rid);
      if (it != named.end()) return it->second;
    }
    uint32_t chain[kMaxNesting], used = 0;
    int len = Chain(r, chain);
    Tab tab = (Tab)r.tab;
    const int nameCol = 1, nsCol = 2;  // the same in both tables
    TypeId left = Namespace(t.Str(tab, chain[len - 1], nsCol));
    for (int i = len - 1; i >= 0; i--) {
      uint32_t arity;
      std::string_view s = StripArity(t.Str(tab, chain[i], nameCol), arity);
      uint32_t take = i ? std::min(arity, n - used) : n - used;
      left = Make(left ? TypeKind::Qualified : TypeKind::Name, Str(s.empty() ? "?" : s), left, args + used, take);
      used += take;
    }
    if (!n) named.emplace((uint32_t)r.tab << 24 | r.rid, left);
    return left;
  }

  TypeId Wrap(TypeId x, uint8_t nullable) { return x && nullable == 2 ? Make(TypeKind::Nullable, 0, x) : x; }

  TypeId Variable(const std::vector<Atom>& names, uint32_t i, const char* prefix) {
    Atom n = i < names.size() ? names[i] : 0;
    return Make(TypeKind::Name, n ? n : Str(prefix + std::to_string(i)), 0);
  }

  // Steps over a type without making anything.
  void Skip(Cursor& c, int depth) {
    for (;;) {
      if (!Step() || depth > kMaxDepth) return c.Fail();
      switch (c.U1()) {
        case 0x0F: case 0x10: case 0x1D: case 0x45: case 0x41: continue;  // of the type that follows
        case 0x1F: case 0x20: c.Compressed(); continue;
        case 0x11: case 0x12: case 0x13: case 0x1E: c.Compressed(); return;
        case 0x14: Skip(c, depth + 1); SkipShape(c); return;
        case 0x15: {
          c.U1(), c.Compressed();
          for (uint32_t n = c.Compressed(); n && !c.bad; n--) Skip(c, depth + 1);
          return;
        }
        case 0x1B: {
          if (c.U1() & 0x10) c.Compressed();
          for (uint64_t n = 1ull + c.Compressed(); n && !c.bad; n--) Skip(c, depth + 1);
          return;
        }
        default: return;
      }
    }
  }
  uint32_t SkipShape(Cursor& c, string* bounds = nullptr) {
    uint32_t rank = c.Compressed();
    for (uint32_t n = c.Compressed(); n && !c.bad; n--) c.Compressed();
    for (uint32_t n = c.Compressed(); n && !c.bad; n--) c.Compressed();
    if (rank > 32) c.Fail(), rank = 0;
    for (uint32_t i = 0; bounds && i < rank; i++) *bounds += i ? ",0:" : "0:";
    return rank;
  }

  // At the arguments of a ValueTuple<> with `n` of them: the number of elements of the tuple, 0 when it is none.
  uint32_t TupleSize(Cursor c, uint32_t n) {
    for (uint32_t total = 0;; total += 7) {
      if (n < 8) return n ? total + n : 0;
      if (n > 8) return 0;
      for (int i = 0; i < 7; i++) Skip(c, 0);
      while ((c.Peek() == 0x1F || c.Peek() == 0x20) && Step()) c.U1(), c.Compressed();
      if (c.U1() != 0x15 || c.U1() != 0x11) return 0;
      if (a.KnownOf(t.Decode(C_TypeDefOrRef, c.Compressed())) != N_ValueTuple) return 0;
      n = c.Compressed();
      if (c.bad || Over()) return 0;
    }
  }

  TypeId Tuple(Cursor& c, Marks& m, uint32_t n, uint32_t size, int depth) {
    size_t base = stack.size();
    Cursor names = m.names;
    m.SkipNames(size);
    for (;;) {
      for (uint32_t i = 0; i < n && i < 7; i++) {
        TypeId x = TypeOf(c, m, depth + 1);
        std::string_view s;
        if (m.hasNames && names.SerString(s) && !s.empty()) x = Make(TypeKind::Named, Str(s), x);
        stack.push_back(x);
      }
      if (n < 8 || c.bad) break;
      while (c.Peek() == 0x1F || c.Peek() == 0x20) c.U1(), c.Compressed(), m.Dynamic();
      c.U1(), c.U1(), c.Compressed();
      n = c.Compressed();
      m.Dynamic(), m.Nullable();
      m.SkipNames(size -= 7);
    }
    TypeId r = Make(TypeKind::Tuple, 0, 0, stack.data() + base, (uint32_t)(stack.size() - base));
    stack.resize(base);
    return r;
  }

  // The next type of a signature (II.23.2.12). 0 when it cannot be read; the cursor is at its end then.
  TypeId TypeOf(Cursor& c, Marks& m, int depth = 0) {
    uint8_t e;
    for (;;) {
      if (!Step() || depth > kMaxDepth) return c.Fail(), 0;
      e = c.U1();
      if (e == 0x1F || e == 0x20) c.Compressed(), m.Dynamic();  // a custom modifier
      else if (e != 0x45 && e != 0x41) break;
    }
    if (c.bad) return 0;
    const bool dyn = m.Dynamic();
    static const char* const prims[] = {nullptr, "void", "bool", "char", "sbyte", "byte", "short", "ushort",
                                        "int", "uint", "long", "ulong", "float", "double", "string"};
    if (e >= 0x01 && e <= 0x0D) return Prim(prims[e]);
    switch (e) {
      case 0x0E: {
        uint8_t q = m.Nullable();
        return Wrap(Prim("string"), q);
      }
      case 0x1C: {
        uint8_t q = m.Nullable();
        return Wrap(Prim(dyn ? "dynamic" : "object"), q);
      }
      case 0x18: return Prim("nint");
      case 0x19: return Prim("nuint");
      case 0x16: return Make(TypeKind::Qualified, Str("TypedReference"), Namespace("System"));
      case 0x0F: {
        m.Nullable();
        TypeId x = TypeOf(c, m, depth + 1);
        return Make(TypeKind::Pointer, 0, x);
      }
      case 0x10: {
        TypeId x = TypeOf(c, m, depth + 1);
        return Make(TypeKind::Ref, 0, x);
      }
      case 0x1D:
      case 0x14: {
        uint8_t q = m.Nullable();
        TypeId x = TypeOf(c, m, depth + 1);
        if (e == 0x14) SkipShape(c);
        return Wrap(Make(TypeKind::Array, 0, x), q);
      }
      case 0x11:
      case 0x12: {
        Row r = t.Decode(C_TypeDefOrRef, c.Compressed());
        uint8_t q = e == 0x12 ? m.Nullable() : 0;
        if (r.tab == T_TypeSpec) {
          Cursor s(t.BlobAt(T_TypeSpec, r.rid, 0));
          return TypeOf(s, m, depth + 1);
        }
        return Wrap(Named(r), q);
      }
      case 0x13:
      case 0x1E: {
        uint32_t i = c.Compressed();
        uint8_t q = m.Nullable();
        return Wrap(e == 0x13 ? Variable(tvars, i, "!") : Variable(mvars, i, "!!"), q);
      }
      case 0x15: {
        const bool value = c.U1() == 0x11;
        Row r = t.Decode(C_TypeDefOrRef, c.Compressed());
        const uint32_t n = c.Compressed();
        if (c.bad || n > c.Left() || r.tab == T_TypeSpec) return c.Fail(), 0;
        const Known k = value ? a.KnownOf(r) : N_None;
        if (k == N_Nullable && n == 1) {  // (has no mark of its own)
          TypeId x = TypeOf(c, m, depth + 1);
          return Make(TypeKind::Nullable, 0, x);
        }
        uint8_t q = m.Nullable();
        if (k == N_ValueTuple) {
          uint32_t size = TupleSize(c, n);
          if (size > 1) return Tuple(c, m, n, size, depth);
          if (size) m.SkipNames(1);
        }
        size_t base = stack.size();
        for (uint32_t i = 0; i < n && !c.bad; i++) {
          TypeId x = TypeOf(c, m, depth + 1);
          stack.push_back(x);
        }
        TypeId x = Named(r, stack.data() + base, (uint32_t)(stack.size() - base));
        stack.resize(base);
        return Wrap(x, value ? 0 : q);
      }
      case 0x1B: {  // a function pointer
        m.Nullable();
        if (c.U1() & 0x10) c.Compressed();
        const uint32_t n = c.Compressed();
        if (n > c.Left()) return c.Fail(), 0;
        size_t base = stack.size();
        TypeId ret = TypeOf(c, m, depth + 1);
        for (uint32_t i = 0; i < n && !c.bad; i++) {
          TypeId x = TypeOf(c, m, depth + 1);
          stack.push_back(x);
        }
        TypeId x = Make(TypeKind::Function, 0, ret, stack.data() + base, (uint32_t)(stack.size() - base));
        stack.resize(base);
        return x;
      }
    }
    c.Fail();
    return 0;
  }

  TypeId Bare(TypeId x) const { return u.types[x].kind == TypeKind::Nullable ? u.types[x].a : x; }

  // A base class, an interface, a constraint or the type of an event.
  TypeId TypeOf(Row r, Marks m) {
    if (r.tab == T_TypeSpec) {
      Cursor c(t.BlobAt(T_TypeSpec, r.rid, 0));
      return TypeOf(c, m);
    }
    if (m.Dynamic()) return Prim("dynamic");
    return Wrap(Named(r), m.Nullable());
  }

  // ---- details: documentation ids and values
  Detail& De(DeclId d) { return (*det)[d]; }

  void DocName(Row r, string& out) const {  // "N.Outer`1.Inner"
    uint32_t chain[kMaxNesting];
    int len = Chain(r, chain);
    if (!len) return;
    std::string_view ns = t.Str((Tab)r.tab, chain[len - 1], 2);
    if (!ns.empty()) out.append(ns) += '.';
    for (int i = len - 1; i >= 0; i--) out.append(t.Str((Tab)r.tab, chain[i], 1)) += i ? "." : "";
  }
  void DocType(Cursor& c, string& out, int depth = 0) {
    static const char* const prims[] = {"", "Void", "Boolean", "Char", "SByte", "Byte", "Int16", "UInt16", "Int32",
                                        "UInt32", "Int64", "UInt64", "Single", "Double", "String"};
    if (!Step() || depth > kMaxDepth) return c.Fail();
    uint8_t e = c.U1();
    if (e >= 0x01 && e <= 0x0E) {
      (out += "System.") += prims[e];
      return;
    }
    switch (e) {
      case 0x1F: case 0x20: c.Compressed(); return DocType(c, out, depth + 1);
      case 0x45: case 0x41: return DocType(c, out, depth + 1);
      case 0x1C: out += "System.Object"; return;
      case 0x18: out += "System.IntPtr"; return;
      case 0x19: out += "System.UIntPtr"; return;
      case 0x16: out += "System.TypedReference"; return;
      case 0x0F: DocType(c, out, depth + 1); out += '*'; return;
      case 0x10: DocType(c, out, depth + 1); out += '@'; return;
      case 0x1D: DocType(c, out, depth + 1); out += "[]"; return;
      case 0x14: {
        DocType(c, out, depth + 1);
        string b;
        SkipShape(c, &b);
        ((out += '[') += b) += ']';
        return;
      }
      case 0x11: case 0x12: return DocName(t.Decode(C_TypeDefOrRef, c.Compressed()), out);
      case 0x13: (out += '`') += std::to_string(c.Compressed()); return;
      case 0x1E: (out += "``") += std::to_string(c.Compressed()); return;
      case 0x15: {
        c.U1();
        Row r = t.Decode(C_TypeDefOrRef, c.Compressed());
        uint32_t n = c.Compressed(), chain[kMaxNesting];
        int len = r.tab == T_TypeSpec ? 0 : Chain(r, chain);
        if (!len || n > c.Left()) return c.Fail();
        std::string_view ns = t.Str((Tab)r.tab, chain[len - 1], 2);
        if (!ns.empty()) out.append(ns) += '.';
        for (int i = len - 1; i >= 0; i--) {
          uint32_t arity;
          out.append(StripArity(t.Str((Tab)r.tab, chain[i], 1), arity));
          uint32_t take = i ? std::min(arity, n) : n;
          for (uint32_t k = 0; k < take && !c.bad; k++) {
            out += k ? ',' : '{';
            DocType(c, out, depth + 1);
          }
          if (take) out += '}';
          if (i) out += '.';
          n -= take;
        }
        return;
      }
      case 0x1B: c.p--, Skip(c, depth); return;  // (has no form in documentation ids)
    }
    c.Fail();
  }

  // "M:N.T.Name(System.Int32)": the cursor is behind the parameter count of the signature.
  string DocMember(char kind, uint32_t type, std::string_view name, Cursor c, uint32_t params, uint32_t generic,
                   bool conversion, bool varargs = false) {
    string s{kind, ':'};
    DocName({T_TypeDef, type}, s);
    s += '.';
    for (char ch : name) s += ch == '.' ? '#' : ch;
    if (generic) (s += "``") += std::to_string(generic);
    string ret;
    DocType(c, ret);
    for (uint32_t i = 0; i < params && !c.bad; i++) {
      s += i ? ',' : '(';
      DocType(c, s);
    }
    if (varargs) s += params ? "," : "(";
    if (params || varargs) s += ')';
    if (conversion) (s += '~') += ret;
    return s;
  }

  static string Quote(const uint8_t* p, uint32_t chars, char q) {
    string s(1, q);
    for (uint32_t i = 0; i < chars; i++) {
      if (i == 4096) {
        s += "...";
        break;
      }
      uint32_t c = p[2 * i] | p[2 * i + 1] << 8;
      if (c >= 0xD800 && c < 0xDC00 && i + 1 < chars) {
        uint32_t d = p[2 * i + 2] | p[2 * i + 3] << 8;
        if (d >= 0xDC00 && d < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00), i++;
      }
      if (c == (uint32_t)q || c == '\\') (s += '\\') += (char)c;
      else if (c == '\n') s += "\\n";
      else if (c == '\r') s += "\\r";
      else if (c == '\t') s += "\\t";
      else if (!c) s += "\\0";
      else if (c < 0x20 || (c >= 0x7F && c < 0xA0) || (c >= 0xD800 && c < 0xE000) || c == 0x2028 || c == 0x2029 || c == 0xFEFF || c >= 0xFFFE && c < 0x10000) {
        char b[8];
        snprintf(b, sizeof b, "\\u%04x", c);
        s += b;
      } else if (c < 0x80) s += (char)c;
      else if (c < 0x800) (s += (char)(0xC0 | c >> 6)) += (char)(0x80 | (c & 63));
      else if (c < 0x10000) ((s += (char)(0xE0 | c >> 12)) += (char)(0x80 | (c >> 6 & 63))) += (char)(0x80 | (c & 63));
      else (((s += (char)(0xF0 | c >> 18)) += (char)(0x80 | (c >> 12 & 63))) += (char)(0x80 | (c >> 6 & 63))) += (char)(0x80 | (c & 63));
    }
    return s += q;
  }
  template <class T>
  static string Float(T v, const char* type) {
    if (v != v) return string(type) + ".NaN";
    if (v - v != 0) return string(type) + (v > 0 ? ".PositiveInfinity" : ".NegativeInfinity");
    char b[40];  // the shortest that reads back as the same value (std::to_chars would bring 100 KB of tables)
    for (int digits = 1; digits <= 17; digits++) {
      snprintf(b, sizeof b, "%.*g", digits, (double)v);
      if ((T)strtod(b, nullptr) == v) break;
    }
    return b;
  }
  // The value of a field, parameter or property in the Constant table; "" when it has none.
  string Constant(Tab tab, uint32_t rid) const {
    Tables::Range r = t.Find(Tables::K_Constant, Tables::Encode(C_HasConstant, tab, rid));
    if (r.first >= r.end) return {};
    const uint32_t row = t.KeyRow(Tables::K_Constant, r.first);
    Blob b = t.BlobAt(T_Constant, row, 2);
    Cursor c(b);
    switch (t.Get(T_Constant, row, 0) & 0xFF) {
      case 0x02: return c.U1() ? "true" : "false";
      case 0x03: return b.n >= 2 ? Quote(b.p, 1, '\'') : string();
      case 0x04: return std::to_string((int8_t)c.U1());
      case 0x05: return std::to_string(c.U1());
      case 0x06: return std::to_string(c.Fixed<int16_t>());
      case 0x07: return std::to_string(c.Fixed<uint16_t>());
      case 0x08: return std::to_string(c.Fixed<int32_t>());
      case 0x09: return std::to_string(c.Fixed<uint32_t>());
      case 0x0A: return std::to_string(c.Fixed<int64_t>());
      case 0x0B: return std::to_string(c.Fixed<uint64_t>());
      case 0x0C: return Float(c.Fixed<float>(), "float");
      case 0x0D: return Float(c.Fixed<double>(), "double");
      case 0x0E: return Quote(b.p, b.n / 2, '"');
      case 0x12: return "null";
    }
    return {};
  }
  string Decimal(const Attrs& at) const {  // (byte scale, byte sign, uint hi, uint mid, uint low)
    Cursor c(t.BlobAt(at.blob[A_DecimalConstant - A_First]));
    c.Fixed<uint16_t>();
    uint32_t scale = c.U1(), sign = c.U1(), w[3];
    for (uint32_t& x : w) x = c.Fixed<uint32_t>();
    if (c.bad || scale > 28) return {};
    string s;
    while (w[0] | w[1] | w[2]) {
      uint64_t rem = 0;
      for (uint32_t& x : w) rem = rem << 32 | x, x = (uint32_t)(rem / 10), rem %= 10;
      s += (char)('0' + rem);
    }
    while (s.size() <= scale) s += '0';
    if (scale) s.insert(scale, 1, '.');
    if (sign) s += '-';
    std::reverse(s.begin(), s.end());
    return s;
  }
  void Common(DeclId d, const Attrs& at) {
    if (!det) return;
    if (at.Has(A_Obsolete)) {
      Cursor c(t.BlobAt(at.blob[A_Obsolete - A_First]));
      c.Fixed<uint16_t>();
      std::string_view s;
      if (at.obsoleteArgs) c.SerString(s);
      // (what compilers add to keep older compilers away is no message to the user)
      if (s.starts_with("Types with embedded references are not supported") ||
          s.starts_with("Constructors of types with required members are not supported"))
        return;
      De(d).flags |= D_Obsolete | (at.obsoleteArgs > 1 && c.U1() ? D_ObsoleteError : 0);
      De(d).obsolete = s;
    }
    if (at.Has(A_Required)) De(d).flags |= D_Required;
  }

  // ---- generic parameters
  // Makes TypeParams for those from number `skip` on (the others belong to the enclosing type) and leaves the names of
  // all in `names`.
  void TypeParams(Tab ownerTab, uint32_t owner, uint32_t skip, DeclId parent, uint8_t context, std::vector<Atom>& names) {
    names.clear();
    Tables::Range r = t.Find(Tables::K_GenericParam, Tables::Encode(C_TypeOrMethodDef, ownerTab, owner));
    for (uint32_t i = r.first; i < r.end && names.size() < 0xFFFF; i++) {
      std::string_view s = t.Str(T_GenericParam, t.KeyRow(Tables::K_GenericParam, i), 3);
      if (s.starts_with("$T")) s.remove_prefix(1);  // (of a group of extension blocks)
      names.push_back(Str(s));
    }
    for (uint32_t i = skip; i < names.size() && !Over(); i++) {
      const uint32_t row = t.KeyRow(Tables::K_GenericParam, r.first + i), flags = t.Get(T_GenericParam, row, 1);
      DeclId d = Add(DeclKind::TypeParam, 0, names[i], parent, (uint32_t)T_GenericParam << 24 | row);
      u.decls[d].paramIndex = (uint16_t)(i - skip);
      if (!names[i]) u.decls[d].name = Str("T" + std::to_string(i));
      size_t base = stack.size();
      bool unmanaged = false;
      Tables::Range k = t.Find(Tables::K_Constraint, row);
      for (uint32_t j = k.first; j < k.end && Step(); j++) {
        const uint32_t cr = t.KeyRow(Tables::K_Constraint, j);
        Row to = t.Decode(C_TypeDefOrRef, t.Get(T_GenericParamConstraint, cr, 1));
        if (to.tab == T_TypeSpec) {  // unmanaged: a modifier on ValueType
          Cursor c(t.BlobAt(T_TypeSpec, to.rid, 0));
          bool mod = false;
          while (c.Peek() == 0x1F || c.Peek() == 0x20) c.U1(), c.Compressed(), mod = true;
          uint8_t e = c.U1();
          if (mod && (e == 0x11 || e == 0x12) && a.KnownOf(t.Decode(C_TypeDefOrRef, c.Compressed())) == N_ValueType) {
            unmanaged = true;
            continue;
          }
        }
        Known known = a.KnownOf(to);
        if (known == N_Object || (known == N_ValueType && (flags & 0x08))) continue;
        TypeId x = TypeOf(to, MarksOf(a.AttrsOf(T_GenericParamConstraint, cr), context));
        if (x) stack.push_back(x);
      }
      u.decls[d].bases = TakeList(base);
      if (!det) continue;
      Attrs at = a.AttrsOf(T_GenericParam, row);
      uint8_t nul = MarksOf(at, context).Nullable();
      uint32_t f = 0;
      if ((flags & 3) == 1) f |= D_Covariant;
      if ((flags & 3) == 2) f |= D_Contravariant;
      if (flags & 0x04) f |= D_Class | (nul == 2 ? D_ClassNullable : 0);
      else if (unmanaged || at.Has(A_IsUnmanaged)) f |= D_Unmanaged;
      else if (flags & 0x08) f |= D_Struct;
      else if (nul == 1) f |= D_NotNull;
      if ((flags & 0x18) == 0x10) f |= D_New;
      if (flags & 0x20) f |= D_AllowsRefStruct;
      De(d).flags |= f;
    }
  }

  // ---- parameters
  void FindParamRows(uint32_t method, uint32_t count) {
    paramRows.assign((size_t)count + 1, 0);
    if (!method) return;
    Tables::Range r = t.ListOf(T_Method, method, 5, T_Param);
    for (uint32_t i = r.first; i < r.end && Step(); i++) {
      uint32_t p = t.Via(T_Param, i), seq = t.Get(T_Param, p, 1);
      if (seq <= count && !paramRows[seq]) paramRows[seq] = p;
    }
  }
  // The parameters of `d`: the cursor is behind the return type, FindParamRows was called.
  void Params(DeclId d, Cursor& c, uint32_t count, uint8_t context) {
    for (uint32_t i = 0; i < count && !c.bad && !Over(); i++) {
      if (c.Peek() == 0x41) c.U1();
      const uint32_t row = paramRows[i + 1], flags = t.Get(T_Param, row, 0);
      Attrs at = a.AttrsOf(T_Param, row);
      Marks m = MarksOf(at, context);
      TypeId x = TypeOf(c, m);
      if (c.bad) return;
      uint32_t f = F_Local;
      const bool ref = u.types[x].kind == TypeKind::Ref;
      if (ref) f |= F_Ref, x = u.types[x].a;
      if (at.Has(A_ParamArray) || at.Has(A_ParamCollection)) f |= F_Rest;
      if (flags & 0x10) f |= F_Optional;
      std::string_view name = t.Str(T_Param, row, 2);
      if (name.empty() && u.decls[d].kind != DeclKind::Class) name = "value";  // (as the C# compiler calls it)
      DeclId p = Add(DeclKind::Param, f, Str(name), d, row ? (uint32_t)T_Param << 24 | row : 0);
      u.decls[p].type = x;
      u.decls[p].paramIndex = (uint16_t)std::min(i, 0xFFFFu);
      if (!det) continue;
      if (ref) {
        if ((flags & 3) == 2) De(p).flags |= D_Out;
        else if (at.Has(A_IsReadOnly)) De(p).flags |= D_In;
        else if (at.Has(A_RequiresLocation)) De(p).flags |= D_RefReadonly;
      }
      if (flags & 0x10) {
        De(p).value = at.Has(A_DecimalConstant) ? Decimal(at) : Constant(T_Param, row);
        if (De(p).value.empty()) De(p).value = "default";
      }
    }
  }

  // ---- members
  struct TypeInfo {
    uint32_t rid = 0;
    DeclId decl = 0;
    DeclKind kind = DeclKind::Class;
    Atom name = 0;
    bool hasBase = false;          // a base class other than object
    uint8_t context = 0;           // nullability where nothing is said
    std::string_view defaultMember;
    std::string_view marker;       // an extension block: only the members with this mark
    bool extension = false;
    std::vector<string> hidden;    // methods that implement what is given as a member of an extension block
  };

  static bool Nameable(std::string_view s) {
    for (char c : s)
      if (c == '<' || c == '>' || c == '.') return false;
    return !s.empty();
  }
  // Access bits of a member -> flags; false: cannot be seen from outside.
  static bool Access(uint32_t bits, uint32_t& flags) {
    switch (bits & 7) {
      case 6: return true;
      case 4: flags |= F_Protected; return true;
      case 5: flags |= F_Protected | F_Internal; return true;
    }
    return false;
  }
  bool ObjectMethods(const TypeInfo& ti) const { return a.KnownOf({T_TypeDef, ti.rid}) == N_Object; }

  uint32_t VirtualFlags(const TypeInfo& ti, uint32_t f, const Attrs& at) const {
    const bool isStatic = f & 0x10, isFinal = f & 0x20, isVirtual = f & 0x40, newSlot = f & 0x100, isAbstract = f & 0x400;
    const bool iface = ti.kind == DeclKind::Interface;
    uint32_t r = (isStatic ? F_Static : 0) | (isAbstract ? F_Abstract : 0);
    if (!iface && isVirtual && (newSlot ? at.Has(A_PreserveBase) : !ObjectMethods(ti)))
      r |= F_Override | (isFinal && !isAbstract ? F_Sealed : 0);
    else if (isVirtual && !isFinal && !isAbstract && (!iface || isStatic || newSlot))
      r |= F_Virtual;
    return r;
  }
  bool Marked(const TypeInfo& ti, const Attrs& at) const {
    if (ti.marker.empty()) return true;
    return at.Has(A_ExtensionMarker) && StringArg(at, A_ExtensionMarker) == ti.marker;
  }
  std::string_view StringArg(const Attrs& at, Known k) const {
    Cursor c(t.BlobAt(at.blob[k - A_First]));
    c.Fixed<uint16_t>();
    std::string_view s;
    c.SerString(s);
    return s;
  }

  void Method(const TypeInfo& ti, uint32_t row) {
    const uint32_t f = t.Get(T_Method, row, 2);
    uint32_t flags = ti.extension ? F_Extension : 0;
    if (!Access(f, flags)) return;
    const std::string_view name = t.Str(T_Method, row, 3);
    const bool ctor = name == ".ctor";
    if (!ctor && !Nameable(name)) return;
    if (!ti.hidden.empty() && std::find(ti.hidden.begin(), ti.hidden.end(), name) != ti.hidden.end()) return;
    Cursor c(t.BlobAt(T_Method, row, 4));
    const uint8_t conv = c.U1();
    if ((conv & 0x0F) > 5) return;
    const uint32_t generic = conv & 0x10 ? c.Compressed() : 0, params = c.Compressed();
    if (c.bad || params > c.Left()) return;
    const Cursor sig = c;
    Attrs at = a.AttrsOf(T_Method, row);
    if (!Marked(ti, at)) return;

    DeclKind kind = DeclKind::Method;
    flags |= VirtualFlags(ti, f, at);
    Atom n = 0;
    OperatorName op;
    if (ctor) {
      kind = DeclKind::Constructor, n = ti.name;
    } else if (name == "Finalize" && !params && !generic && ti.kind == DeclKind::Class &&
               ((flags & F_Override) || ObjectMethods(ti)) && c.Peek() == 0x01) {
      kind = DeclKind::Destructor, n = ti.name, flags = 0;
    } else if ((f & 0x800) && !generic) {
      op = OperatorOf(name);
      if (op.symbol && op.params == params && op.instance != !!(f & 0x10) && (c.Peek() == 0x01) == op.instance)
        kind = DeclKind::Operator, n = Str(op.symbol);
    }
    if (kind == DeclKind::Method) {
      n = Str(name);
      if ((f & 0x10) && at.Has(A_Extension)) flags |= F_Extension;
      if (at.Has(A_IsReadOnly)) flags |= F_Readonly;
    }
    if (at.Has(A_CompilerGenerated)) flags |= F_Implicit;
    const uint32_t token = (uint32_t)T_Method << 24 | row;
    DeclId d = Add(kind, flags, n, ti.decl, token);
    const uint8_t context = at.Has(A_NullableContext) ? ContextOf(at) : ti.context;
    if (generic || t.Rows(T_GenericParam)) TypeParams(T_Method, row, 0, d, context, mvars);
    FindParamRows(row, params);
    Attrs ret = a.AttrsOf(T_Param, paramRows[0]);
    Marks m = MarksOf(ret, context);
    TypeId type = TypeOf(c, m);
    if (kind != DeclKind::Constructor && kind != DeclKind::Destructor) u.decls[d].type = type;
    Params(d, c, params, context);
    if (det) {
      Common(d, at);
      Detail& x = De(d);
      if (ret.Has(A_IsReadOnly) && u.types[type].kind == TypeKind::Ref) x.flags |= D_RefReadonly;
      if (kind == DeclKind::Operator) x.flags |= (op.isExplicit ? D_Explicit : 0) | (op.checked ? D_Checked : 0);
      x.docId = DocMember('M', ti.rid, name, sig, params, generic, op.conversion && kind == DeclKind::Operator,
                          (conv & 0x0F) == 5);
    }
  }

  uint8_t ContextOf(const Attrs& at) const {
    Blob b = t.BlobAt(at.blob[A_NullableContext - A_First]);
    return b.n >= 3 ? b.p[2] : 0;
  }

  void Field(const TypeInfo& ti, uint32_t row) {
    const uint32_t f = t.Get(T_Field, row, 0);
    uint32_t flags = 0;
    if (!Access(f, flags) || (f & 0x400)) return;  // (value__ of an enum has the special name bit)
    const std::string_view name = t.Str(T_Field, row, 1);
    if (!Nameable(name)) return;
    Attrs at = a.AttrsOf(T_Field, row);
    const bool isStatic = f & 0x10, literal = f & 0x40, decimal = isStatic && at.Has(A_DecimalConstant);
    if (isStatic) flags |= F_Static;
    if (literal || decimal) flags |= F_Const | F_Readonly | F_Static;
    else if (f & 0x20) flags |= F_Readonly;
    const bool member = ti.kind == DeclKind::Enum && literal;
    DeclId d = Add(member ? DeclKind::EnumMember : DeclKind::Field, flags, Str(name), ti.decl, (uint32_t)T_Field << 24 | row);
    if (!member) {
      Cursor c(t.BlobAt(T_Field, row, 2));
      TypeId type = 0;
      if (at.Has(A_FixedBuffer)) type = FixedBuffer(at);
      Marks m = MarksOf(at, ti.context);
      if (!type && (c.U1() & 0x0F) == 6) type = TypeOf(c, m);
      u.decls[d].type = type;
    }
    if (!det) return;
    Common(d, at);
    De(d).value = decimal ? Decimal(at) : literal ? Constant(T_Field, row) : string();
    De(d).docId = "F:";
    DocName({T_TypeDef, ti.rid}, De(d).docId);
    (De(d).docId += '.').append(name);
  }
  // fixed int buffer[16]: the element type is an argument of the attribute, by its full name
  TypeId FixedBuffer(const Attrs& at) {
    std::string_view s = StringArg(at, A_FixedBuffer);
    s = s.substr(0, s.find(','));
    if (!s.starts_with("System.")) return 0;
    const char* w = KeywordOf(Classify("System", s.substr(7)));
    return w ? Make(TypeKind::Pointer, 0, Prim(w)) : 0;
  }

  struct Accessors {
    uint32_t get = 0, set = 0;  // MethodDef rows; add and remove for an event
  };
  Accessors AccessorsOf(Tab tab, uint32_t row) const {
    Accessors r;
    Tables::Range s = t.Find(Tables::K_Semantics, Tables::Encode(C_HasSemantics, tab, row));
    for (uint32_t i = s.first; i < s.end; i++) {
      const uint32_t k = t.KeyRow(Tables::K_Semantics, i), what = t.Get(T_MethodSemantics, k, 0);
      const uint32_t m = t.Get(T_MethodSemantics, k, 1);
      if (m - 1 >= t.Rows(T_Method)) continue;
      if (what & (0x02 | 0x08)) r.get = m;
      else if (what & (0x01 | 0x10)) r.set = m;
    }
    return r;
  }
  // The flags of a property or event from its accessors. False: none of them can be seen from outside.
  bool AccessorFlags(const TypeInfo& ti, Accessors x, uint32_t& flags, bool& get, bool& set) const {
    uint32_t access = 0, all = ~0u, any = 0;
    int best = 0;
    bool readonly = true;
    get = set = false;
    for (uint32_t m : {x.get, x.set}) {
      if (!m) continue;
      const uint32_t f = t.Get(T_Method, m, 2);
      Attrs at = a.AttrsOf(T_Method, m);
      const uint32_t v = VirtualFlags(ti, f, at);
      any |= v, all &= v;
      uint32_t acc = 0;
      if (!Access(f, acc)) continue;
      readonly &= at.Has(A_IsReadOnly);
      (m == x.get ? get : set) = true;
      int rank = acc == 0 ? 3 : acc == F_Protected ? 1 : 2;
      if (rank > best) best = rank, access = acc;
    }
    if (!best) return false;
    flags = access | (any & (F_Static | F_Abstract | F_Override)) | (all & F_Sealed);
    if (!(flags & (F_Override | F_Abstract))) flags |= any & F_Virtual;
    if (readonly) flags |= F_Readonly;
    return true;
  }
  bool IsIndexer(const TypeInfo& ti, std::string_view name, Accessors x) const {
    if (ti.defaultMember.empty()) return false;
    return name == ti.defaultMember || (x.get && t.Str(T_Method, x.get, 3) == ti.defaultMember) ||
           (x.set && t.Str(T_Method, x.set, 3) == ti.defaultMember);
  }
  // The number of parameters of a property; the cursor is left at its type.
  uint32_t PropertySig(uint32_t row, Cursor& c) const {
    c = Cursor(t.BlobAt(T_Property, row, 2));
    if ((c.U1() & 0x0F) != 8) c.Fail();
    uint32_t n = c.Compressed();
    if (n > c.Left()) c.Fail(), n = 0;
    return n;
  }

  void Property(const TypeInfo& ti, uint32_t row) {
    const std::string_view name = t.Str(T_Property, row, 1);
    Accessors x = AccessorsOf(T_Property, row);
    uint32_t flags;
    bool get, set;
    if (!Nameable(name) || !AccessorFlags(ti, x, flags, get, set)) return;
    Cursor c{Blob{}};
    const uint32_t params = PropertySig(row, c);
    const Cursor sig = c;
    if (c.bad || (params && !IsIndexer(ti, name, x))) return;
    Attrs at = a.AttrsOf(T_Property, row);
    if (!Marked(ti, at)) return;
    if (ti.extension) flags |= F_Extension;
    if (at.Has(A_CompilerGenerated)) flags |= F_Implicit;
    flags |= (get ? F_Getter : 0) | (set ? F_Setter : 0);
    DeclId d = Add(params ? DeclKind::Indexer : DeclKind::Property, flags, Str(params ? "this" : name), ti.decl,
                   (uint32_t)T_Property << 24 | row);
    Marks m = MarksOf(at, ti.context);
    TypeId type = TypeOf(c, m);
    u.decls[d].type = type;
    if (params) {
      const uint32_t acc = x.get ? x.get : x.set;
      Attrs aa = a.AttrsOf(T_Method, acc);
      FindParamRows(acc, params);
      Params(d, c, params, aa.Has(A_NullableContext) ? ContextOf(aa) : ti.context);
    }
    if (!det) return;
    Common(d, at);
    if (at.Has(A_IsReadOnly) && u.types[type].kind == TypeKind::Ref) De(d).flags |= D_RefReadonly;
    if (set) {  // init: a modifier on the "void" of the setter
      Cursor s(t.BlobAt(T_Method, x.set, 4));
      s.U1(), s.Compressed();
      while (s.Peek() == 0x1F || s.Peek() == 0x20) {
        s.U1();
        if (a.KnownOf(t.Decode(C_TypeDefOrRef, s.Compressed())) == N_IsExternalInit) De(d).flags |= D_InitOnly;
      }
    }
    De(d).docId = DocMember('P', ti.rid, name, sig, params, 0, false);
  }

  void Event(const TypeInfo& ti, uint32_t row) {
    const std::string_view name = t.Str(T_Event, row, 1);
    uint32_t flags;
    bool add, remove;
    if (!Nameable(name) || !AccessorFlags(ti, AccessorsOf(T_Event, row), flags, add, remove)) return;
    Attrs at = a.AttrsOf(T_Event, row);
    DeclId d = Add(DeclKind::Event, flags, Str(name), ti.decl, (uint32_t)T_Event << 24 | row);
    TypeId type = TypeOf(t.Decode(C_TypeDefOrRef, t.Get(T_Event, row, 2)), MarksOf(at, ti.context));
    u.decls[d].type = type;
    if (!det) return;
    Common(d, at);
    De(d).docId = "E:";
    DocName({T_TypeDef, ti.rid}, De(d).docId);
    (De(d).docId += '.').append(name);
  }

  // The accessor has to be called by its own name (see at the top).
  bool Unfit(uint32_t method, uint32_t params) const {
    if (!method) return false;
    Cursor c(t.BlobAt(T_Method, method, 4));
    if (c.U1() & 0x10) c.Compressed();
    return c.Compressed() != params;
  }

  Tables::Range MapOf(Tables::Key k, Tab map, uint32_t type, Tab list) const {
    Tables::Range r = t.Find(k, type);
    return r.first < r.end ? t.ListOf(map, t.KeyRow(k, r.first), 1, list) : Tables::Range{};
  }

  void Members(const TypeInfo& ti) {
    Tables::Range r = t.ListOf(T_TypeDef, ti.rid, 4, T_Field);
    if (!ti.extension)
      for (uint32_t i = r.first; i < r.end && Step(); i++) Field(ti, t.Via(T_Field, i));
    const Tables::Range props = MapOf(Tables::K_PropertyMap, T_PropertyMap, ti.rid, T_Property);
    const Tables::Range events = MapOf(Tables::K_EventMap, T_EventMap, ti.rid, T_Event);
    std::vector<uint32_t> accessors;
    auto note = [&](Accessors x) {
      if (x.get) accessors.push_back(x.get);
      if (x.set) accessors.push_back(x.set);
    };
    for (uint32_t i = props.first; i < props.end && Step(); i++) {
      const uint32_t p = t.Via(T_Property, i);
      Accessors x = AccessorsOf(T_Property, p);
      Cursor c{Blob{}};
      const uint32_t n = PropertySig(p, c);
      if (n && !IsIndexer(ti, t.Str(T_Property, p, 1), x)) continue;
      if (Unfit(x.get, n)) x.get = 0;
      if (Unfit(x.set, n + 1)) x.set = 0;
      note(x);
    }
    for (uint32_t i = events.first; i < events.end && Step(); i++) note(AccessorsOf(T_Event, t.Via(T_Event, i)));
    std::sort(accessors.begin(), accessors.end());
    r = t.ListOf(T_TypeDef, ti.rid, 5, T_Method);
    for (uint32_t i = r.first; i < r.end && Step(); i++) {
      const uint32_t m = t.Via(T_Method, i);
      if (!std::binary_search(accessors.begin(), accessors.end(), m)) Method(ti, m);
    }
    for (uint32_t i = props.first; i < props.end && Step(); i++) Property(ti, t.Via(T_Property, i));
    for (uint32_t i = events.first; i < events.end && Step(); i++) Event(ti, t.Via(T_Event, i));
  }

  // ---- types
  void Delegate(uint32_t rid, DeclId d, uint8_t context) {
    Tables::Range r = t.ListOf(T_TypeDef, rid, 5, T_Method);
    for (uint32_t i = r.first; i < r.end && Step(); i++) {
      const uint32_t row = t.Via(T_Method, i);
      if (t.Str(T_Method, row, 3) != "Invoke") continue;
      Cursor c(t.BlobAt(T_Method, row, 4));
      if (c.U1() & 0x10) return;
      const uint32_t params = c.Compressed();
      if (c.bad || params > c.Left()) return;
      Attrs at = a.AttrsOf(T_Method, row);
      if (at.Has(A_NullableContext)) context = ContextOf(at);
      FindParamRows(row, params);
      Attrs ret = a.AttrsOf(T_Param, paramRows[0]);
      Marks m = MarksOf(ret, context);
      TypeId type = TypeOf(c, m);
      u.decls[d].type = type;
      Params(d, c, params, context);
      if (det && ret.Has(A_IsReadOnly) && u.types[type].kind == TypeKind::Ref) De(d).flags |= D_RefReadonly;
      return;
    }
  }

  // The accessors and operators in a group: static methods of the same names stand in the class around it.
  void HiddenBy(uint32_t group, std::vector<string>& names) {
    const Tables::Range p = MapOf(Tables::K_PropertyMap, T_PropertyMap, group, T_Property);
    for (uint32_t i = p.first; i < p.end && Step(); i++)
      for (const char* s : {"get_", "set_"}) names.emplace_back(s).append(t.Str(T_Property, t.Via(T_Property, i), 1));
    const Tables::Range r = t.ListOf(T_TypeDef, group, 5, T_Method);
    for (uint32_t i = r.first; i < r.end && Step(); i++) {
      std::string_view n = t.Str(T_Method, t.Via(T_Method, i), 3);
      if (n.starts_with("op_")) names.emplace_back(n);
    }
  }

  // extension(T x) { ... }: `group` holds the members of all blocks with an equal receiver, each marked with the name
  // of a type nested in it, which has the receiver as the parameter of its only method.
  void ExtensionBlocks(uint32_t group, DeclId parent, uint8_t context) {
    auto it = std::lower_bound(a.nested.begin(), a.nested.end(), std::pair<uint32_t, uint32_t>(group, 0));
    for (; it != a.nested.end() && it->first == group && Step(); ++it) {
      const uint32_t marker = it->second;
      const std::string_view name = t.Str(T_TypeDef, marker, 1);
      if (!name.starts_with("<M>$")) continue;
      Tables::Range r = t.ListOf(T_TypeDef, marker, 5, T_Method);
      const uint32_t row = r.first < r.end ? t.Via(T_Method, r.first) : 0;
      Cursor c(t.BlobAt(T_Method, row, 4));
      if (c.U1() & 0x10 || c.Compressed() != 1) continue;
      TypeInfo ti;
      ti.rid = group, ti.extension = true, ti.marker = name;
      ti.decl = Add(DeclKind::Class, F_Extension | F_Static, 0, parent, (uint32_t)T_TypeDef << 24 | group);
      ti.context = context;
      TypeParams(T_TypeDef, marker, 0, ti.decl, context, tvars);
      Attrs at = a.AttrsOf(T_Method, row);
      if (at.Has(A_NullableContext)) context = ContextOf(at);
      FindParamRows(row, 1);
      Marks m;
      TypeOf(c, m);
      Params(ti.decl, c, 1, context);
      if (det) {
        De(ti.decl).docId = "T:";
        DocName({T_TypeDef, marker}, De(ti.decl).docId);
      }
      Members(ti);
    }
  }

  void Declare(uint32_t rid, DeclId parent, uint32_t outerGenerics, uint8_t context, int depth) {
    if (!Step() || depth > kMaxNesting) return;
    const uint32_t f = t.Get(T_TypeDef, rid, 0);
    uint32_t flags = 0;
    switch (f & 7) {
      case 0: flags = F_Internal | F_Exported; break;
      case 1: flags = F_Exported; break;
      case 4: flags = F_Protected; break;
      case 7: flags = F_Protected | F_Internal; break;
    }
    Attrs at = a.AttrsOf(T_TypeDef, rid);
    TypeInfo ti;
    ti.rid = rid;
    ti.kind = a.KindOf(rid);
    if (at.Has(A_NullableContext)) context = ContextOf(at);
    ti.context = context;
    const uint32_t generics = a.GenericCount(T_TypeDef, rid);
    uint32_t arity;
    const std::string_view full = t.Str(T_TypeDef, rid, 1), bare = StripArity(full, arity);
    ti.name = Str(arity == generics - std::min(generics, outerGenerics) ? bare : full);
    DeclId d = ti.decl = Add(ti.kind, flags | a.TypeFlags(rid, ti.kind, at), ti.name, parent, (uint32_t)T_TypeDef << 24 | rid);
    std::vector<Atom> outer = tvars;
    TypeParams(T_TypeDef, rid, outerGenerics, d, context, tvars);
    if (det) {
      Common(d, at);
      if (at.Has(A_IsByRefLike)) De(d).flags |= D_RefStruct;
      De(d).flags &= ~(uint32_t)D_Required;  // (says that members are)
      De(d).docId = "T:";
      DocName({T_TypeDef, rid}, De(d).docId);
    }

    const Row base = t.Decode(C_TypeDefOrRef, t.Get(T_TypeDef, rid, 3));
    if (ti.kind == DeclKind::Delegate) {
      Delegate(rid, d, context);
      tvars = std::move(outer);
      return;
    }
    if (ti.kind == DeclKind::Enum) {
      Tables::Range r = t.ListOf(T_TypeDef, rid, 4, T_Field);
      for (uint32_t i = r.first; i < r.end && Step(); i++) {
        const uint32_t row = t.Via(T_Field, i);
        if (t.Get(T_Field, row, 0) & 0x10) continue;
        Cursor c(t.BlobAt(T_Field, row, 2));
        Marks m;
        TypeId type = (c.U1() & 0x0F) == 6 ? TypeOf(c, m) : 0;
        u.decls[d].type = type;
        break;
      }
    } else {
      size_t at0 = stack.size();
      const Known k = a.KnownOf(base);
      ti.hasBase = ti.kind == DeclKind::Class && base.rid && k != N_Object;
      if (ti.hasBase)
        if (TypeId x = Bare(TypeOf(base, MarksOf(at, context)))) stack.push_back(x);
      Tables::Range r = t.Find(Tables::K_InterfaceImpl, rid);
      for (uint32_t i = r.first; i < r.end && Step(); i++) {
        const uint32_t row = t.KeyRow(Tables::K_InterfaceImpl, i);
        TypeId x = Bare(TypeOf(t.Decode(C_TypeDefOrRef, t.Get(T_InterfaceImpl, row, 1)),
                               MarksOf(a.AttrsOf(T_InterfaceImpl, row), context)));
        if (x) stack.push_back(x);
      }
      u.decls[d].bases = TakeList(at0);
    }
    if (at.Has(A_DefaultMember)) ti.defaultMember = StringArg(at, A_DefaultMember);
    const auto nested = std::lower_bound(a.nested.begin(), a.nested.end(), std::pair<uint32_t, uint32_t>(rid, 0));
    const bool blocks = u.decls[d].flags & F_Static;
    for (auto it = nested; blocks && it != a.nested.end() && it->first == rid && Step(); ++it)
      if (t.Str(T_TypeDef, it->second, 1).starts_with("<G>$")) HiddenBy(it->second, ti.hidden);
    Members(ti);
    for (auto it = nested; it != a.nested.end() && it->first == rid && !Over(); ++it) {
      const std::string_view n = t.Str(T_TypeDef, it->second, 1);
      if (n[0] != '<') Declare(it->second, d, generics, context, depth + 1);
      else if (blocks && n.starts_with("<G>$")) ExtensionBlocks(it->second, d, context);
    }
    tvars = std::move(outer);
  }
};
}  // namespace

bool ReadType(const AssemblyImpl& a, uint32_t rid, Unit& u, std::vector<Detail>* details) {
  if (rid - 1 >= a.t.Rows(T_TypeDef) || a.Enclosing(rid)) return false;
  Reader r(a, u, details);
  const Tables::Range m = a.t.ListOf(T_TypeDef, rid, 5, T_Method), f = a.t.ListOf(T_TypeDef, rid, 4, T_Field);
  u.decls.reserve(std::min<size_t>(1 + (m.end - m.first) * 2 + (f.end - f.first), 4096));
  r.Declare(rid, kNone, 0, 0, 0);
  if (u.decls.empty() || !u.decls[0].name) return false;
  if (r.Over()) u.errors = 1;
  u.atoms.shrink_to_fit();
  u.decls.shrink_to_fit();
  u.types.shrink_to_fit();
  u.lists.shrink_to_fit();
  return true;
}

}  // namespace lang::net
