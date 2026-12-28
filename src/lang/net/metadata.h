// Reads the declarations of a .NET assembly (ECMA-335 metadata in a PE file) without loading it: what C# source can
// name through a reference. No runtime and no reflection: the file is mapped and its metadata tables, heaps and
// signature blobs are read directly. Only what is asked for is decoded.
#pragma once
#include "../model.h"

namespace lang::net {

struct TypeName {
  string ns;           // "System.Collections.Generic"; "" for the global namespace
  string name;         // "Dictionary": without the `2 suffix
  uint16_t arity = 0;  // number of generic parameters of the type itself
  DeclKind kind = DeclKind::Class;  // Class, Struct, Interface, Enum or Delegate
  uint32_t flags = 0;  // DeclFlag: F_Static, F_Abstract, F_Sealed, ...
  uint32_t token = 0;  // for Assembly::Read
};

struct Forward {
  string ns, name;
  uint16_t arity = 0;
  string assembly;  // simple name of the assembly that has the type ("System.Runtime" forwards to others, and so on)
};

// What a Unit has no place for: one Detail per Decl of Read(token), in the same order (Assembly::Details).
enum DetailFlag : uint32_t {
  // parameters (F_Ref says that it is one of the four; none of these: ref); D_RefReadonly also for a member that
  // returns "ref readonly"
  D_Out = 1 << 0,
  D_In = 1 << 1,
  D_RefReadonly = 1 << 2,
  // types and members
  D_RefStruct = 1 << 3,
  D_Required = 1 << 4,       // required property or field
  D_InitOnly = 1 << 5,       // the setter is "init"
  D_Explicit = 1 << 6,       // a conversion operator: explicit (else implicit)
  D_Checked = 1 << 7,        // operator checked +
  D_Obsolete = 1 << 8,       // [Obsolete]
  D_ObsoleteError = 1 << 9,  // using it is an error
  // type parameters
  D_Covariant = 1 << 10,        // out T
  D_Contravariant = 1 << 11,    // in T
  D_Class = 1 << 12,            // where T : class
  D_ClassNullable = 1 << 13,    // where T : class?   (with D_Class)
  D_Struct = 1 << 14,           // where T : struct
  D_Unmanaged = 1 << 15,        // where T : unmanaged
  D_NotNull = 1 << 16,          // where T : notnull
  D_New = 1 << 17,              // where T : new()
  D_AllowsRefStruct = 1 << 18,  // where T : allows ref struct
};

struct Detail {
  uint32_t token = 0;  // the row it comes from (0x02 type, 0x04 field, 0x06 method, 0x08 parameter, 0x14 event,
                       // 0x17 property, 0x2A type parameter); 0 for a parameter that has none
  uint32_t flags = 0;  // DetailFlag
  string docId;        // types and members: the name in the XML documentation file, "M:System.String.Trim(System.Char)"
  string value;        // constants, enum members and default values of parameters, as a C# literal. The value of an
                       // enum type is its number. "default" when only the type's default value is recorded.
  string obsolete;     // the message of [Obsolete]
};

class Assembly {
 public:
  // nullptr (and `err`) when the file is not a managed assembly or is damaged. Never throws; a damaged file must
  // not crash or hang, whatever its bytes. Opening is cheap: it maps the file and reads the type name table only.
  static std::shared_ptr<const Assembly> Open(const wstring& path, string* err = nullptr);
  virtual ~Assembly() = default;

  virtual const string& Name() const = 0;                      // simple name: "System.Collections"
  virtual const std::vector<string>& References() const = 0;   // simple names of the assemblies it refers to
  // The top-level types visible from outside (public), sorted by (ns, name, arity).
  virtual const std::vector<TypeName>& Types() const = 0;
  // Types that live in another assembly but can be named through this one (type forwarders), sorted the same way.
  virtual const std::vector<Forward>& Forwards() const = 0;

  // One top-level type as a Unit, as if it had been parsed from a C# declaration file without bodies:
  //  - decls[0] is the type (parent kNone; its namespace is TypeName::ns, there is no Namespace Decl), followed by
  //    its type parameters, its members visible from outside the assembly (public, protected, protected internal)
  //    with their parameters, and its nested types the same way, parents before children.
  //  - Kinds and flags as the C# front end gives them for the same declaration in source: Method, Constructor,
  //    Property (F_Getter / F_Setter), Indexer, Event, Field (constants: F_Const), EnumMember, Operator (conversions
  //    included), Delegate (its type is the return type and its children the parameters of Invoke), F_Static,
  //    F_Abstract, F_Virtual, F_Override, F_Sealed, F_Readonly, F_Protected, F_Extension, F_Optional, F_Rest (params),
  //    F_Ref (ref / out / in). Accessor methods (get_X, add_X, ...) and other compiler-generated members are left
  //    out. Every Decl also has F_Ambient | F_NoBody.
  //  - Types as C# writes them: Prim for the keywords (int, string, object, bool, void, ...), Name for a type
  //    parameter, Qualified chains for everything else with the full namespace ("System.Collections.Generic" then
  //    "List" with `args`), a nested type Qualified over its outer type, Array, Pointer, Ref, Nullable for
  //    System.Nullable<T>, Tuple (with Named elements when the names are recorded) for System.ValueTuple<...>.
  //    `bases`: the base class (left out when it is System.Object, System.ValueType, System.Enum or a delegate
  //    base) and the interfaces; for a TypeParam its constraints.
  //  - There is no text: every Span is empty, `idents` is empty, and Validate(unit, "") must pass.
  // nullptr when the token is not a type of this assembly.
  virtual std::shared_ptr<const Unit> Read(uint32_t token) const = 0;

  // The details of the declarations of Read(token): entry i belongs to decls[i]. Costs about as much as Read and is
  // not kept, so ask when something is shown. Empty when Read gives nullptr.
  virtual std::vector<Detail> Details(uint32_t token) const = 0;

  // Where the description above leaves it open, this is what comes out:
  //  - A namespace is one Name / Qualified node per identifier, as in source: System . Collections . Generic . List.
  //  - Type nodes are shared: equal types are the same TypeId.
  //  - TypeName::flags are the flags of the type's Decl, and F_Extension for a static class with extension methods.
  //  - F_Getter / F_Setter: that accessor can be used from outside ("get; private set;" is F_Getter only).
  //  - F_Ref on a Struct: a ref struct. An Enum always has its underlying type. Params are F_Local, as in source.
  //  - Compiler-generated members that can be named (Deconstruct, Equals, ... of a record) are there with F_Implicit.
  //  - A Destructor has no access flags; an Operator is named by its symbol, a conversion "operator"; an Indexer "this".
  //  - A base class or interface is never Nullable. The rank of an array is only in Detail::docId.
  //  - extension(T x) { } of C# 14 is a nameless Class (F_Extension | F_Static) in its static class, as in source.
};

}  // namespace lang::net
