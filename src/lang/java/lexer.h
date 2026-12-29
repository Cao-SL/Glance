// The Java lexer: turns the whole text into an array of tokens, with brackets paired and every identifier interned. The
// parser then works on the array only, so that looking ahead costs nothing.
#pragma once
#include "../model.h"

namespace lang::java {

enum Tk : uint8_t {
  T_End,
  T_Ident,    // also every contextual keyword (Token::kw says which)
  T_Keyword,  // a reserved word
  T_Number,
  T_String,  // also text blocks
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
  T_Ellipsis,
  T_At,
  T_Colon,
  T_ColonColon,
  T_Question,
  T_Arrow,
  T_Eq,
  T_OpAssign,  // += and the like, but not >>= and >>>=
  T_Bang,
  T_Tilde,
  T_PlusPlus,
  T_MinusMinus,
  // binary operators
  T_Lt,
  T_Gt,  // always one '>': the parser puts >>, >>>, >= and >>= together
  T_Le,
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
  T_Count
};

#define JAVA_RESERVED(X)                                                                                              \
  X(abstract) X(assert) X(boolean) X(break) X(byte) X(case) X(catch) X(char) X(class) X(const) X(continue) X(default) \
  X(do) X(double) X(else) X(enum) X(extends) X(false) X(final) X(finally) X(float) X(for) X(goto) X(if)               \
  X(implements) X(import) X(instanceof) X(int) X(interface) X(long) X(native) X(new) X(null) X(package) X(private)    \
  X(protected) X(public) X(return) X(short) X(static) X(strictfp) X(super) X(switch) X(synchronized) X(this) X(throw) \
  X(throws) X(transient) X(true) X(try) X(void) X(volatile) X(while)
#define JAVA_CONTEXTUAL(X)                                                                                  \
  X(Override) X(exports) X(module) X(non) X(open) X(opens) X(permits) X(provides) X(record) X(requires) X(sealed) \
  X(to) X(transitive) X(uses) X(var) X(when) X(with) X(yield)

enum Kw : uint8_t {
  K_None,
#define X(n) K_##n,
  JAVA_RESERVED(X) K_LastReserved,
  JAVA_CONTEXTUAL(X)
#undef X
  K_Count
};

enum : uint8_t {
  TF_NewLine = 1,     // the first token on its line
  TF_Doc = 2,         // a documentation comment is in front of it
  TF_Unmatched = 4,   // a bracket without its partner
  TF_Generic = 8,     // '<' that opens type arguments: aux is the closing '>'
  TF_NotGeneric = 16,
};

struct Token {
  uint32_t pos = 0, len = 0;
  // Identifiers: the atom. Brackets: the index of the partner; for an opening one without a partner, the index of the
  // token that ends it.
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
  uint32_t idents = 0;    // number of identifier tokens
  std::vector<Doc> docs;  // by tokPos
  uint32_t errors = 0;
  bool extraClosers = false;  // there is a '}' too many somewhere
};

bool IsPrimKw(uint8_t kw);  // the primitive types and void
const char* KwText(uint8_t kw);

// false: cancelled
bool Lex(std::string_view text, Unit& u, Interner& in, const std::atomic<bool>* cancel, Lexed& out);

}  // namespace lang::java
