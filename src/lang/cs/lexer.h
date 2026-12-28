// The C# lexer: turns the whole text into an array of tokens, with #if branches chosen, brackets paired and every
// identifier interned. The parser then works on the array only, so that looking ahead costs nothing.
#pragma once
#include "../model.h"

namespace lang::cs {

enum Tk : uint8_t {
  T_End,
  T_Ident,    // also every contextual keyword (Token::kw says which) and @ident
  T_Keyword,  // a reserved word
  T_Number,
  T_String,
  T_Char,
  T_InterpStart,  // $" ... up to the first hole; aux: the T_InterpEnd
  T_InterpEnd,
  T_HoleOpen,  // the { of a hole; aux: its T_HoleClose
  T_HoleClose,
  T_Format,  // ":N2" in a hole
  T_LBrace,
  T_RBrace,
  T_LParen,
  T_RParen,
  T_LBracket,
  T_RBracket,
  T_Semi,
  T_Comma,
  T_Dot,
  T_Colon,
  T_ColonColon,
  T_Question,
  T_QDot,      // ?.
  T_Arrow,     // ->
  T_FatArrow,  // =>
  T_Eq,        // =
  T_OpAssign,  // += and the like, but not ??= and >>=
  T_CoalesceEq,
  T_Bang,
  T_Tilde,
  T_PlusPlus,
  T_MinusMinus,
  // binary operators
  T_Lt,
  T_Gt,  // always one '>': the parser puts >> and >>= together
  T_Le,
  T_Ge,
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
  T_Coalesce,
  T_Shl,
  T_DotDot,
};

#define CS_RESERVED(X)                                                                                               \
  X(abstract) X(as) X(base) X(bool) X(break) X(byte) X(case) X(catch) X(char) X(checked) X(class) X(const)           \
  X(continue) X(decimal) X(default) X(delegate) X(do) X(double) X(else) X(enum) X(event) X(explicit) X(extern)       \
  X(false) X(finally) X(fixed) X(float) X(for) X(foreach) X(goto) X(if) X(implicit) X(in) X(int) X(interface)        \
  X(internal) X(is) X(lock) X(long) X(namespace) X(new) X(null) X(object) X(operator) X(out) X(override) X(params)   \
  X(private) X(protected) X(public) X(readonly) X(ref) X(return) X(sbyte) X(sealed) X(short) X(sizeof)               \
  X(stackalloc) X(static) X(string) X(struct) X(switch) X(this) X(throw) X(true) X(try) X(typeof) X(uint) X(ulong)   \
  X(unchecked) X(unsafe) X(ushort) X(using) X(virtual) X(void) X(volatile) X(while) X(__arglist) X(__makeref)        \
  X(__reftype) X(__refvalue)
#define CS_CONTEXTUAL(X)                                                                                             \
  X(add) X(alias) X(allows) X(and) X(ascending) X(async) X(await) X(by) X(descending) X(dynamic) X(equals)           \
  X(extension) X(file) X(from) X(get) X(global) X(group) X(init) X(into) X(join) X(let) X(managed) X(nameof) X(nint) \
  X(not) X(notnull) X(nuint) X(on) X(or) X(orderby) X(partial) X(record) X(remove) X(required) X(scoped) X(select)   \
  X(set) X(unmanaged) X(value) X(var) X(when) X(where) X(with) X(yield)

enum Kw : uint8_t {
  K_None,
#define X(n) K_##n,
  CS_RESERVED(X) K_LastReserved,
  CS_CONTEXTUAL(X)
#undef X
  K_Count
};

enum : uint8_t {
  TF_NewLine = 1,     // the first token on its line
  TF_Doc = 2,         // a documentation comment is in front of it
  TF_Unmatched = 4,   // a bracket without its partner
  TF_Generic = 8,     // '<' that opens type arguments: aux is the closing '>'
  TF_NotGeneric = 16,
  TF_Tuple = 32,      // '(' of a tuple type
  TF_NotTuple = 64,
};

struct Token {
  uint32_t pos = 0, len = 0;
  // Identifiers: the atom. Brackets: the index of the partner; for an opening one without a partner, the index of the
  // token that ends it (the closer of an outer bracket, or the end).
  uint32_t aux = 0;
  uint8_t kind = T_End, kw = 0, flags = 0;
  uint32_t end() const { return pos + len; }
};

struct Doc {
  uint32_t tokPos;  // the token it stands in front of
  Span span;
};

// Interns into Unit::atoms; an open addressing table that compares with the text itself.
class Interner {
 public:
  Interner(Unit& u, size_t expected);
  // An identifier: returns the atom and sets kw / reserved (a reserved word gets no atom).
  Atom Ident(const char* p, uint32_t len, uint8_t& kw, bool& reserved);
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

struct Lexed {
  std::vector<Token> toks;  // ends with several T_End; `count` real ones
  uint32_t count = 0;
  uint32_t idents = 0;               // number of identifier tokens
  std::vector<Doc> docs;             // by tokPos
  std::vector<uint32_t> boundaries;  // tokens that cannot occur inside a function body (public, namespace, ...)
  uint32_t errors = 0;
};

// Only written between functions and types, never inside a function: where a body with a missing brace ends.
bool IsBoundaryKw(uint8_t kw);
bool IsPrimKw(uint8_t kw);  // reserved ones only
const char* KwText(uint8_t kw);

// false: cancelled
bool Lex(std::string_view text, Unit& u, Interner& in, const std::atomic<bool>* cancel, Lexed& out);

}  // namespace lang::cs
