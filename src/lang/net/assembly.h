// An opened assembly: its tables and what is worked out once when it is opened. Immutable from then on, which is
// what makes reading from several threads at once safe.
#pragma once
#include "known.h"
#include "metadata.h"
#include "tables.h"

namespace lang::net {

constexpr int kMaxNesting = 32;  // types in types; also what cuts cycles

// "Dictionary`2" -> "Dictionary" and 2.
std::string_view StripArity(std::string_view name, uint32_t& arity);

// The attributes of one row: which of the known ones it has, and where their arguments are.
struct Attrs {
  uint32_t bits = 0;
  uint32_t blob[A_End - A_First] = {};  // offsets into #Blob
  uint8_t obsoleteArgs = 0;               // how many arguments [Obsolete] was given
  bool Has(Known k) const { return bits >> (k - A_First) & 1; }
};

struct AssemblyImpl final : Assembly {
  Tables t;
  string name;
  std::vector<string> refs;
  std::vector<TypeName> types;
  std::vector<Forward> forwards;
  std::vector<uint8_t> knownDef, knownRef;                 // Known, by row - 1
  std::vector<std::pair<uint32_t, uint32_t>> nested;       // (enclosing, nested) for the visible nested types, sorted

  bool Load(string& err);  // `t` is open

  const string& Name() const override { return name; }
  const std::vector<string>& References() const override { return refs; }
  const std::vector<TypeName>& Types() const override { return types; }
  const std::vector<Forward>& Forwards() const override { return forwards; }
  std::shared_ptr<const Unit> Read(uint32_t token) const override;
  std::vector<Detail> Details(uint32_t token) const override;

  Known KnownOf(Row r) const {
    if (r.tab == T_TypeRef && r.rid - 1 < knownRef.size()) return (Known)knownRef[r.rid - 1];
    if (r.tab == T_TypeDef && r.rid - 1 < knownDef.size()) return (Known)knownDef[r.rid - 1];
    return N_None;
  }
  Attrs AttrsOf(Tab tab, uint32_t rid) const;
  uint32_t Enclosing(uint32_t typeDef) const;     // 0: a top-level type
  uint32_t GenericCount(Tab owner, uint32_t rid) const;
  DeclKind KindOf(uint32_t typeDef) const;
  // F_Static / F_Abstract / F_Sealed / F_Readonly / F_Ref / F_Record / F_Implicit; not the access.
  uint32_t TypeFlags(uint32_t typeDef, DeclKind kind, const Attrs& a) const;
  bool IsRecord(uint32_t typeDef, DeclKind kind) const;
};

// reader.cpp: the type as decls[0] and all that belongs to it. False when it is no top-level type.
bool ReadType(const AssemblyImpl& a, uint32_t rid, Unit& u, std::vector<Detail>* details);

}  // namespace lang::net
