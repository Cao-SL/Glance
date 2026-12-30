// Reading .NET assemblies: opening them and the list of their types. The declarations of a type are read by
// reader.cpp; tables.* is the physical format, known.* the framework types with a meaning to C#.
//
// What an open Assembly costs: the metadata itself is either a view of the file (clean pages, shared with everyone
// who has it open) or, where the file may be overwritten, a private copy (see Settled in tables.cpp). Beside it there
// are the public type names, the forwarders, two bytes-per-row tables and the list of visible nested types.
//
// Choices:
//  - Assemblies with native code in them (C++/CLI) are read like any other. A satellite assembly (a culture and
//    nothing but resources) and a module without a manifest are refused.
//  - Types embedded from a COM interop assembly ("embed interop types") are left out: the compiler ignores them too.
//  - A record is a class with a clone method, or a struct with a compiler-generated operator ==.
//  - TypeName::flags are those of the type's Decl, and F_Extension for a static class that has extension methods
//    (it carries the attribute itself), so that they can be looked for without reading every type.
#include "assembly.h"

namespace lang::net {

std::string_view StripArity(std::string_view name, uint32_t& arity) {
  arity = 0;
  size_t q = name.rfind('`');
  if (q == std::string_view::npos || q + 1 >= name.size() || name.size() - q > 6 || name[q + 1] == '0') return name;
  uint32_t n = 0;
  for (size_t i = q + 1; i < name.size(); i++) {
    if (name[i] < '0' || name[i] > '9') return name;
    n = n * 10 + (name[i] - '0');
  }
  if (n > 0xFFFF || !q) return name;
  arity = n;
  return name.substr(0, q);
}

// ---------------------------------------------------------------- facts about rows
Attrs AssemblyImpl::AttrsOf(Tab tab, uint32_t rid) const {
  Attrs a;
  if (!rid) return a;
  Tables::Range r = t.Find(Tables::K_Attribute, Tables::Encode(C_HasCustomAttribute, tab, rid));
  for (uint32_t i = r.first; i < r.end; i++) {
    uint32_t row = t.KeyRow(Tables::K_Attribute, i);
    Row ctor = t.Decode(C_CustomAttributeType, t.Get(T_CustomAttribute, row, 1)), type;
    if (ctor.tab == T_MemberRef) {
      type = t.Decode(C_MemberRefParent, t.Get(T_MemberRef, ctor.rid, 0));
    } else if (ctor.tab == T_Method) {  // defined here: the last type whose methods begin at or before it
      uint32_t lo = 1, hi = t.Rows(T_TypeDef) + 1;
      while (lo < hi) {
        uint32_t m = lo + (hi - lo) / 2;
        if (t.Get(T_TypeDef, m, 5) <= ctor.rid) lo = m + 1;
        else hi = m;
      }
      type = {T_TypeDef, lo - 1};
    }
    Known k = KnownOf(type);
    if (k < A_First || a.Has(k)) continue;
    a.bits |= 1u << (k - A_First);
    a.blob[k - A_First] = t.Get(T_CustomAttribute, row, 2);
    if (k == A_Obsolete) {
      Cursor c(ctor.tab == T_MemberRef ? t.BlobAt(T_MemberRef, ctor.rid, 2) : t.BlobAt(T_Method, ctor.rid, 4));
      c.U1();
      a.obsoleteArgs = (uint8_t)std::min(c.Compressed(), 2u);
    }
  }
  return a;
}

uint32_t AssemblyImpl::Enclosing(uint32_t typeDef) const {
  Tables::Range r = t.Find(Tables::K_Nested, typeDef);
  return r.first < r.end ? t.Get(T_NestedClass, t.KeyRow(Tables::K_Nested, r.first), 1) : 0;
}

uint32_t AssemblyImpl::GenericCount(Tab owner, uint32_t rid) const {
  Tables::Range r = t.Find(Tables::K_GenericParam, Tables::Encode(C_TypeOrMethodDef, owner, rid));
  return r.end - r.first;
}

DeclKind AssemblyImpl::KindOf(uint32_t rid) const {
  if (t.Get(T_TypeDef, rid, 0) & 0x20) return DeclKind::Interface;
  Known self = KnownOf({T_TypeDef, rid});
  switch (KnownOf(t.Decode(C_TypeDefOrRef, t.Get(T_TypeDef, rid, 3)))) {
    case N_Enum: return DeclKind::Enum;
    case N_ValueType: return self == N_Enum ? DeclKind::Class : DeclKind::Struct;
    case N_MulticastDelegate: return DeclKind::Delegate;
    default: return DeclKind::Class;
  }
}

bool AssemblyImpl::IsRecord(uint32_t rid, DeclKind kind) const {
  if (kind != DeclKind::Class && kind != DeclKind::Struct) return false;
  Tables::Range r = t.ListOf(T_TypeDef, rid, 5, T_Method);
  for (uint32_t i = r.first; i < r.end; i++) {
    uint32_t m = t.Via(T_Method, i);
    std::string_view n = t.Str(T_Method, m, 3);
    if (kind == DeclKind::Class ? n == "<Clone>$" : n == "op_Equality" && AttrsOf(T_Method, m).Has(A_CompilerGenerated))
      return true;
  }
  return false;
}

uint32_t AssemblyImpl::TypeFlags(uint32_t rid, DeclKind kind, const Attrs& a) const {
  const uint32_t f = t.Get(T_TypeDef, rid, 0);
  uint32_t r = 0;
  if (kind == DeclKind::Class) {
    const bool abstract = f & 0x80, sealed = f & 0x100;
    r = abstract && sealed ? F_Static : (abstract ? F_Abstract : 0) | (sealed ? F_Sealed : 0);
  } else if (kind == DeclKind::Struct) {
    r = (a.Has(A_IsReadOnly) ? F_Readonly : 0) | (a.Has(A_IsByRefLike) ? F_Ref : 0);
  }
  if (!(r & F_Static) && IsRecord(rid, kind)) r |= F_Record;
  if (a.Has(A_CompilerGenerated)) r |= F_Implicit;
  return r;
}

// ---------------------------------------------------------------- opening
bool AssemblyImpl::Load(string& err) {
  if (!t.Rows(T_Assembly)) return err = "a module without an assembly manifest", false;
  name = t.Str(T_Assembly, 1, 7);
  if (!t.Str(T_Assembly, 1, 8).empty() && t.Rows(T_TypeDef) <= 1) return err = "a satellite assembly: resources only", false;
  if (name.empty()) return err = "damaged: no assembly name", false;

  const uint32_t nRefs = t.Rows(T_AssemblyRef), nDefs = t.Rows(T_TypeDef), nTypeRefs = t.Rows(T_TypeRef);
  refs.reserve(nRefs);
  for (uint32_t i = 1; i <= nRefs; i++) refs.emplace_back(t.Str(T_AssemblyRef, i, 6));

  knownRef.resize(nTypeRefs);
  for (uint32_t i = 1; i <= nTypeRefs; i++) knownRef[i - 1] = Classify(t.Str(T_TypeRef, i, 2), t.Str(T_TypeRef, i, 1));
  knownDef.resize(nDefs);
  struct Item {
    std::string_view ns, name;
    uint32_t rid, arity;
  };
  std::vector<Item> items;
  for (uint32_t i = 1; i <= nDefs; i++) {
    const uint32_t vis = t.Get(T_TypeDef, i, 0) & 7;
    if (vis >= 2) continue;
    std::string_view ns = t.Str(T_TypeDef, i, 2), n = t.Str(T_TypeDef, i, 1);
    knownDef[i - 1] = Classify(ns, n);
    if (vis != 1 || n.empty() || n.find('<') != n.npos) continue;
    uint32_t arity, own = n.find('`') == n.npos ? 0 : GenericCount(T_TypeDef, i);
    std::string_view s = StripArity(n, arity);
    items.push_back({ns, arity == own ? s : n, i, own});
  }
  auto less = [](const auto& a, const auto& b) {
    if (int c = a.ns.compare(b.ns)) return c < 0;
    if (int c = a.name.compare(b.name)) return c < 0;
    return a.arity < b.arity;
  };
  std::sort(items.begin(), items.end(), less);
  types.reserve(items.size());
  for (const Item& x : items) {
    const Attrs a = AttrsOf(T_TypeDef, x.rid);
    if (a.Has(A_TypeIdentifier)) continue;
    TypeName& o = types.emplace_back();
    o.ns = x.ns, o.name = x.name, o.arity = (uint16_t)x.arity, o.token = 0x02000000 | x.rid;
    o.kind = KindOf(x.rid);
    o.flags = F_Exported | F_Ambient | F_NoBody | TypeFlags(x.rid, o.kind, a);
    if ((o.flags & F_Static) && a.Has(A_Extension)) o.flags |= F_Extension;
  }

  // Nested types that can be named from outside, and the groups the compiler makes of extension blocks.
  for (uint32_t i = 1; i <= t.Rows(T_NestedClass); i++) {
    const uint32_t in = t.Get(T_NestedClass, i, 0), out = t.Get(T_NestedClass, i, 1), vis = t.Get(T_TypeDef, in, 0) & 7;
    if (vis != 2 && vis != 4 && vis != 7) continue;
    std::string_view n = t.Str(T_TypeDef, in, 1);
    if (n.empty() || (n[0] == '<' ? !n.starts_with("<G>$") && !n.starts_with("<M>$") : n.find('<') != n.npos)) continue;
    nested.emplace_back(out, in);
  }
  std::sort(nested.begin(), nested.end());
  nested.shrink_to_fit();

  std::vector<std::pair<Item, uint32_t>> fwd;
  for (uint32_t i = 1; i <= t.Rows(T_ExportedType); i++) {
    Row to = t.Decode(C_Implementation, t.Get(T_ExportedType, i, 4));
    if (to.tab != T_AssemblyRef) continue;  // (a type nested in another one, or in another module of this assembly)
    uint32_t arity;
    std::string_view n = StripArity(t.Str(T_ExportedType, i, 2), arity);
    if (n.empty() || n.find('<') != n.npos) continue;
    fwd.push_back({{t.Str(T_ExportedType, i, 3), n, 0, arity}, to.rid});
  }
  std::sort(fwd.begin(), fwd.end(), [&](auto& a, auto& b) { return less(a.first, b.first); });
  forwards.reserve(fwd.size());
  for (auto& [x, to] : fwd) forwards.push_back({string(x.ns), string(x.name), (uint16_t)x.arity, refs[to - 1]});
  return true;
}

// A view of a file on a disk that fails raises an exception instead of returning an error; nothing else does here.
// (No object with a destructor may live in the function that has the __try.)
template <class F>
static bool Guarded(F& f) {
  __try {
    f();
    return true;
  } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
    return false;
  }
}

std::shared_ptr<const Assembly> Assembly::Open(const wstring& path, string* err) {
  string why = "cannot read the file";
  std::shared_ptr<AssemblyImpl> a;
  auto run = [&] {
    try {
      a = std::make_shared<AssemblyImpl>();
      if (!a->t.Open(path, why) || !a->Load(why)) a = nullptr;
    } catch (const std::bad_alloc&) {  // (never "no such assembly": that would be remembered)
      throw;
    } catch (const std::exception&) {
      a = nullptr, why = "damaged";
    }
  };
  if (!Guarded(run)) a = nullptr;
  if (!a && err) *err = why;
  return a;
}

static bool ReadGuarded(const AssemblyImpl& a, uint32_t token, Unit& u, std::vector<Detail>* details) {
  bool ok = false;
  auto run = [&] {
    try {
      ok = token >> 24 == T_TypeDef && ReadType(a, token & 0xFFFFFF, u, details);
    } catch (const std::bad_alloc&) {
      throw;
    } catch (const std::exception&) {
      ok = false;
    }
  };
  return Guarded(run) && ok;
}

std::shared_ptr<const Unit> AssemblyImpl::Read(uint32_t token) const {
  auto u = std::make_shared<Unit>();
  return ReadGuarded(*this, token, *u, nullptr) ? u : nullptr;
}

std::vector<Detail> AssemblyImpl::Details(uint32_t token) const {
  Unit u;
  std::vector<Detail> d;
  if (!ReadGuarded(*this, token, u, &d)) d.clear();
  return d;
}

}  // namespace lang::net
