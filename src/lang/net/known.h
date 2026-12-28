// The types of the framework that change how C# shows a declaration: the keyword types, the special base classes and
// the attributes compilers write. Each TypeRef and TypeDef row is classified once, when the assembly is opened.
#pragma once
#include "../../base.h"

namespace lang::net {

enum Known : uint8_t {
  N_None,
  // types with a keyword (KeywordOf)
  N_Object, N_String, N_Void, N_Boolean, N_Char, N_SByte, N_Byte, N_Int16, N_UInt16, N_Int32, N_UInt32, N_Int64,
  N_UInt64, N_Single, N_Double, N_Decimal, N_IntPtr, N_UIntPtr,
  N_ValueType, N_Enum, N_Delegate, N_MulticastDelegate, N_Nullable, N_ValueTuple, N_IsExternalInit,
  // attributes
  A_First,
  A_ParamArray = A_First, A_ParamCollection, A_Extension, A_ExtensionMarker, A_TupleNames, A_Dynamic, A_Nullable,
  A_NullableContext, A_IsReadOnly, A_RequiresLocation, A_IsByRefLike, A_Required, A_DefaultMember, A_Obsolete,
  A_DecimalConstant, A_DateTimeConstant, A_FixedBuffer, A_CompilerGenerated, A_PreserveBase, A_IsUnmanaged,
  A_TypeIdentifier,
  A_End,
};

// `name` is the name in metadata ("Nullable`1").
Known Classify(std::string_view ns, std::string_view name);
// "int" for N_Int32, ...; nullptr when it has none.
const char* KeywordOf(Known k);

// A user-defined operator by the name of its method ("op_Addition"): its symbol, nullptr when C# has none.
struct OperatorName {
  const char* symbol = nullptr;
  uint8_t params = 0;    // the number of parameters it must have
  bool instance = false;  // operator += and the like (C# 14)
  bool checked = false;
  bool conversion = false, isExplicit = false;
};
OperatorName OperatorOf(std::string_view method);

}  // namespace lang::net
