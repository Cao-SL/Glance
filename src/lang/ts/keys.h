// Small things the parts of the resolver share.
#pragma once
#include <string>
#include <string_view>

namespace lang::ts {
// Beside type parameters an Env can hold: what "this" is, and "as const" (in the values of an object literal).
constexpr uint64_t kThisKey = ~0ull, kConstKey = ~1ull;
constexpr uint32_t kSpread = 1u << 29;  // of a tuple element: ...P with a type parameter P (see TupFlag)

std::string Unescape(std::string_view s);  // the text of a string literal, without its quotes
std::string NumText(std::string_view s);   // a number as JavaScript writes it: 0x10 -> 16, 1_000 -> 1000
}  // namespace lang::ts
