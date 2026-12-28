// The C / C++ lexer: turns the whole text into an array of tokens, with the directives taken out, #if branches chosen,
// brackets paired and every identifier interned. The parser then works on the array only, so that looking ahead costs
// nothing. How #if is handled is described in cpp.cpp.
#pragma once
#include "../model.h"

namespace lang::cpp {

enum Tk : uint8_t {
  T_End,
  T_Ident,    // also every contextual keyword and well-known macro (Token::kw says which)
  T_Keyword,  // a reserved word
  T_Number,
  T_String,
  T_Char,
  T_LBrace,
  T_RBrace,
  T_LParen,
  T_RParen,
  T_LBracket,
  T_RBracket,
  T_Semi,
  T_Comma,
  T_Dot,
  T_DotStar,
  T_Arrow,
  T_ArrowStar,
  T_Ellipsis,
  T_Colon,
  T_ColonColon,
  T_Question,
  T_Eq,
  T_OpAssign,  // += and the like, but not >>=
  T_Bang,
  T_Tilde,
  T_PlusPlus,
  T_MinusMinus,
  T_Hash,  // # and ## in a macro; a stray character elsewhere
  // binary operators
  T_Lt,
  T_Gt,  // always one '>': the parser puts >> and >>= together
  T_Le,
  T_Ge,
  T_Spaceship,
  T_EqEq,
  T_NotEq,
  T_Plus,
  T_Minus,
  T_Star,
  T_Slash,
  T_Percent,
  T_Amp,
  T_Bar,
  T_Caret,
  T_AndAnd,
  T_OrOr,
  T_Shl,
};

// Reserved in C and C++ (with the words of the compilers).
#define CPP_RESERVED(X)                                                                                               \
  X(alignas) X(alignof) X(asm) X(auto) X(bool) X(break) X(case) X(char) X(char8_t) X(char16_t) X(char32_t) X(const)   \
  X(continue) X(default) X(do) X(double) X(else) X(enum) X(extern) X(false) X(float) X(for) X(goto) X(if) X(inline)   \
  X(int) X(long) X(nullptr) X(register) X(return) X(short) X(signed) X(sizeof) X(static) X(static_assert) X(struct)   \
  X(switch) X(thread_local) X(true) X(typedef) X(union) X(unsigned) X(void) X(volatile) X(wchar_t) X(while)           \
  X(__declspec) X(__attribute__) X(__int8) X(__int16) X(__int32) X(__int64) X(__int128) X(__cdecl) X(__stdcall)       \
  X(__fastcall) X(__thiscall) X(__vectorcall) X(__clrcall) X(__forceinline) X(__inline) X(__inline__) X(__restrict)   \
  X(__restrict__) X(__unaligned) X(__ptr64) X(__ptr32) X(__sptr) X(__uptr) X(__w64) X(__extension__) X(__asm)         \
  X(__asm__) X(__try) X(__except) X(__finally) X(__leave) X(__typeof__) X(typeof) X(__alignof) X(__alignof__)         \
  X(__const) X(__volatile__) X(__signed__) X(_Bool) X(_Complex) X(_Static_assert) X(_Noreturn) X(_Thread_local)       \
  X(_Alignas) X(_Alignof) X(_Atomic) X(_Generic) X(__thread) X(__pragma) X(_Pragma)
// Reserved in C++ only: identifiers in a C file.
#define CPP_ONLY(X)                                                                                                   \
  X(catch) X(class) X(concept) X(consteval) X(constexpr) X(constinit) X(const_cast) X(co_await) X(co_return)          \
  X(co_yield) X(decltype) X(delete) X(dynamic_cast) X(explicit) X(export) X(friend) X(mutable) X(namespace) X(new)    \
  X(noexcept) X(operator) X(private) X(protected) X(public) X(reinterpret_cast) X(requires) X(static_cast)            \
  X(template) X(this) X(throw) X(try) X(typeid) X(typename) X(using) X(virtual)                                       \
  X(and) X(and_eq) X(bitand) X(bitor) X(compl) X(not) X(not_eq) X(or) X(or_eq) X(xor) X(xor_eq)
// Macros that say nothing about a declaration: calling conventions and the like.
#define CPP_NOISE(X)                                                                                                  \
  X(WINAPI) X(WINAPIV) X(CALLBACK) X(APIENTRY) X(APIPRIVATE) X(PASCAL) X(NTAPI) X(STDAPICALLTYPE) X(STDAPIVCALLTYPE)  \
  X(STDMETHODCALLTYPE) X(STDMETHODVCALLTYPE) X(WSAAPI) X(RPC_ENTRY) X(CDECL) X(_cdecl) X(_stdcall)        \
  X(_fastcall) X(FAR) X(NEAR) X(PURE) X(THIS_) X(THIS) X(EXTERN_C) X(FORCEINLINE) X(CFORCEINLINE) X(INLINE)           \
  X(NOTHROW) X(UNALIGNED) X(restrict) X(IN) X(OUT) X(OPTIONAL) X(DECLSPEC_NORETURN) X(DECLSPEC_NOTHROW)               \
  X(DECLSPEC_DEPRECATED) X(DECLSPEC_SELECTANY) X(DECLSPEC_IMPORT) X(DECLSPEC_UUID) X(DECLSPEC_NOVTABLE)               \
  X(DECLSPEC_XFGVIRT) X(CONST_VTBL) X(CONST) X(VOLATILE) X(__in) X(__out) X(__inout) X(__in_opt) X(__out_opt)         \
  X(__inout_opt) X(__nullable) X(_Nonnull) X(_Nullable) X(__cxa_noexcept) X(noreturn) X(_Inline) X(_declspec)
// Identifiers that mean something in some places.
#define CPP_CONTEXTUAL(X)                                                                                             \
  X(override) X(final) X(sealed) X(abstract) X(interface) X(__interface) X(import) X(module) X(defined)               \
  X(__cplusplus) X(__has_include) X(__if_exists) X(__if_not_exists) X(STDMETHOD) X(STDMETHOD_) X(STDMETHODV)          \
  X(STDMETHODV_) X(DECLARE_INTERFACE) X(DECLARE_INTERFACE_) X(DECLARE_INTERFACE_IID) X(DECLARE_INTERFACE_IID_)        \
  X(DECLARE_HANDLE) X(DEFINE_GUID) X(DEFINE_PROPERTYKEY) X(__except_) X(typeof_unqual)                    \
  X(__midl) X(RC_INVOKED)                                                                                              \
  X(_STD) X(_CSTD) X(_RANGES) X(_CHRONO) X(_FSPFX) X(_STDEXT) /* stand for "::std::" and the like */

enum Kw : uint8_t {
  K_None,
#define X(n) K_##n,
  CPP_RESERVED(X) K_LastCommon,
  CPP_ONLY(X) K_LastReserved,
  CPP_NOISE(X) K_LastNoise,
  CPP_CONTEXTUAL(X)
#undef X
  K_Count
};

enum : uint8_t {
  TF_NewLine = 1,    // the first token on its line
  TF_Doc = 2,        // a comment is in front of it
  TF_Unmatched = 4,  // a bracket without its partner
  TF_Generic = 8,    // '<' that opens template arguments: aux is the closing '>'
  TF_NotGeneric = 16,
  TF_Trail = 32,  // a comment stands behind it on the same line
};

inline bool IsPrefix(uint8_t kw) { return kw >= K__STD && kw <= K__STDEXT; }

struct Token {
  uint32_t pos = 0, len = 0;
  // Identifiers: the atom. Brackets: the index of the partner; for an opening one without a partner, the index of the
  // token that ends it (the closer of an outer bracket, or the end).
  uint32_t aux = 0;
  uint8_t kind = T_End, kw = 0, flags = 0;
  uint32_t end() const { return pos + len; }
};

struct Doc {
  uint32_t tokPos;  // the token it belongs to
  Span span;
};

// Interns into Unit::atoms; an open addressing table that compares with the text itself.
class Interner {
 public:
  Interner(Unit& u, size_t expected, bool c);
  Atom Ident(const char* p, uint32_t len, uint8_t& kw);  // a reserved word gets no atom
  Atom Str(std::string_view s);

 private:
  struct Slot {
    const char* p = nullptr;
    uint32_t len = 0, hash = 0;
    Atom atom = 0;
    uint8_t kw = 0;
  };
  Slot& Find(const char* p, uint32_t len, uint32_t hash);
  void Grow();
  Unit& u_;
  std::vector<Slot> slots_;
  std::deque<string> own_;  // texts that are not in the source as such
  size_t used_ = 0;
};

// #define: `params` and `body` are ranges of Lexed::extra (the body only with bodies).
struct Define {
  Token name;
  Span span, doc, text;  // text: what it stands for
  uint32_t params = 0, nparams = 0, body = 0, nbody = 0;
  bool function = false, rest = false;
};

struct Include {
  Span span, spec;  // spec: with its quotes or brackets
  bool system = false;
  Token macro;  // #include NAME
};

struct Lexed {
  std::vector<Token> toks;  // ends with several T_End; `count` real ones
  uint32_t count = 0;
  uint32_t idents = 0;          // number of identifier tokens
  std::vector<Doc> docs;        // comments in front of a token, by tokPos
  std::vector<Doc> trails;      // comments behind a token on its line, by tokPos
  std::vector<Define> defines;  // in text order
  std::vector<Include> includes;
  std::vector<Token> extra;  // the tokens of the macros
  std::vector<Token> loose;  // identifiers in conditions and in branches that are not parsed (bodies only)
  uint32_t errors = 0;
  uint32_t groups = 0, fallbacks = 0;  // #if groups with several branches; those of which only one is parsed
  bool c = false;                      // it is C: the words of CPP_ONLY are identifiers
};

inline bool IsReserved(uint8_t kw) { return kw && kw < K_LastReserved; }
bool IsPrimKw(uint8_t kw);
const char* KwText(uint8_t kw);

enum class Dialect : uint8_t { C, Cpp, Header };  // Header: C++, unless it reads as C that would not be C++

// false: cancelled
bool Lex(std::string_view text, Unit& u, Interner& in, const std::atomic<bool>* cancel, bool bodies, Dialect d, Lexed& out);

}  // namespace lang::cpp
