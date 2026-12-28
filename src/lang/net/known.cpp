// See known.h.
#include "known.h"

namespace lang::net {

namespace {
struct Entry {
  std::string_view name;
  Known k;
};
constexpr Entry kSystem[] = {
    {"Boolean", N_Boolean}, {"Byte", N_Byte}, {"Char", N_Char}, {"Decimal", N_Decimal}, {"Delegate", N_Delegate},
    {"Double", N_Double}, {"Enum", N_Enum}, {"Int16", N_Int16}, {"Int32", N_Int32}, {"Int64", N_Int64},
    {"IntPtr", N_IntPtr}, {"MulticastDelegate", N_MulticastDelegate}, {"Nullable`1", N_Nullable}, {"Object", N_Object},
    {"ObsoleteAttribute", A_Obsolete}, {"ParamArrayAttribute", A_ParamArray}, {"SByte", N_SByte}, {"Single", N_Single},
    {"String", N_String}, {"UInt16", N_UInt16}, {"UInt32", N_UInt32}, {"UInt64", N_UInt64}, {"UIntPtr", N_UIntPtr},
    {"ValueType", N_ValueType}, {"Void", N_Void},
};
constexpr Entry kCompiler[] = {
    {"CompilerGeneratedAttribute", A_CompilerGenerated}, {"DateTimeConstantAttribute", A_DateTimeConstant},
    {"DecimalConstantAttribute", A_DecimalConstant}, {"DynamicAttribute", A_Dynamic},
    {"ExtensionAttribute", A_Extension}, {"ExtensionMarkerAttribute", A_ExtensionMarker},
    {"FixedBufferAttribute", A_FixedBuffer}, {"IsByRefLikeAttribute", A_IsByRefLike},
    {"IsExternalInit", N_IsExternalInit}, {"IsReadOnlyAttribute", A_IsReadOnly}, {"IsUnmanagedAttribute", A_IsUnmanaged},
    {"NullableAttribute", A_Nullable}, {"NullableContextAttribute", A_NullableContext},
    {"ParamCollectionAttribute", A_ParamCollection}, {"PreserveBaseOverridesAttribute", A_PreserveBase},
    {"RequiredMemberAttribute", A_Required}, {"RequiresLocationAttribute", A_RequiresLocation},
    {"TupleElementNamesAttribute", A_TupleNames},
};

template <size_t N>
Known Search(const Entry (&t)[N], std::string_view name) {
  auto it = std::lower_bound(std::begin(t), std::end(t), name, [](const Entry& e, std::string_view n) { return e.name < n; });
  return it != std::end(t) && it->name == name ? it->k : N_None;
}
}  // namespace

Known Classify(std::string_view ns, std::string_view name) {
  if (ns == "System") {
    if (name.size() == 12 && name.starts_with("ValueTuple`") && name[11] >= '1' && name[11] <= '8') return N_ValueTuple;
    return Search(kSystem, name);
  }
  if (ns == "System.Runtime.CompilerServices") return Search(kCompiler, name);
  if (ns == "System.Runtime.InteropServices" && name == "TypeIdentifierAttribute") return A_TypeIdentifier;
  if (ns == "System.Reflection" && name == "DefaultMemberAttribute") return A_DefaultMember;
  return N_None;
}

const char* KeywordOf(Known k) {
  static const char* const words[] = {nullptr, "object", "string", "void", "bool", "char", "sbyte", "byte", "short",
                                      "ushort", "int", "uint", "long", "ulong", "float", "double", "decimal", "nint",
                                      "nuint"};
  return k <= N_UIntPtr ? words[k] : nullptr;
}

OperatorName OperatorOf(std::string_view m) {
  if (!m.starts_with("op_")) return {};
  m.remove_prefix(3);
  if (m == "Implicit") return {"operator", 1, false, false, true, false};
  if (m == "Explicit") return {"operator", 1, false, false, true, true};
  if (m == "CheckedExplicit") return {"operator", 1, false, true, true, true};
  OperatorName r;
  if (m.starts_with("Checked")) r.checked = true, m.remove_prefix(7);
  static constexpr struct {
    std::string_view name;
    const char* symbol;
    uint8_t params;
    const char* assign;  // the symbol of name + "Assignment"
  } ops[] = {
      {"Addition", "+", 2, "+="}, {"Subtraction", "-", 2, "-="}, {"Multiply", "*", 2, nullptr},
      {"Multiplication", nullptr, 0, "*="}, {"Division", "/", 2, "/="}, {"Modulus", "%", 2, "%="},
      {"BitwiseAnd", "&", 2, "&="}, {"BitwiseOr", "|", 2, "|="}, {"ExclusiveOr", "^", 2, "^="},
      {"LeftShift", "<<", 2, "<<="}, {"RightShift", ">>", 2, ">>="}, {"UnsignedRightShift", ">>>", 2, ">>>="},
      {"Equality", "==", 2, nullptr}, {"Inequality", "!=", 2, nullptr}, {"LessThan", "<", 2, nullptr},
      {"GreaterThan", ">", 2, nullptr}, {"LessThanOrEqual", "<=", 2, nullptr}, {"GreaterThanOrEqual", ">=", 2, nullptr},
      {"UnaryPlus", "+", 1, nullptr}, {"UnaryNegation", "-", 1, nullptr}, {"LogicalNot", "!", 1, nullptr},
      {"OnesComplement", "~", 1, nullptr}, {"Increment", "++", 1, "++"}, {"Decrement", "--", 1, "--"},
      {"True", "true", 1, nullptr}, {"False", "false", 1, nullptr},
  };
  constexpr std::string_view kAssign = "Assignment";
  bool assign = m.ends_with(kAssign);
  if (assign) m.remove_suffix(kAssign.size());
  for (auto& o : ops) {
    if (o.name != m) continue;
    r.symbol = assign ? o.assign : o.symbol;
    r.params = assign ? (o.params == 1 ? 0 : 1) : o.params;
    r.instance = assign;
    return r;
  }
  return {};
}

}  // namespace lang::net
