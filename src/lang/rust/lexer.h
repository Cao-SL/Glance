// The Rust lexer: turns the whole text into an array of tokens with the brackets paired and every identifier interned.
// The parser then works on the array only, so that looking ahead and passing over a body cost nothing.
#pragma once
#include "../model.h"

namespace lang::rust {

enum Tk : uint8_t {
  T_End,
  T_Ident,     // a name or a word (Token::kw says which); raw identifiers (r#type) keep their r#
  T_Lifetime,  // 'a, also a label
  T_Number,    // TF_Float when it is one
  T_String,    // also byte and C strings: Token::kw is 'b' or 'c' then, TF_Raw for r"..."
  T_Char,      // kw 'b' for b'x'
  T_LBrace,
  T_RBrace,
  T_LParen,
  T_RParen,
  T_LBracket,
  T_RBracket,
  T_Semi,
  T_Comma,
  T_Dot,
  T_DotDot,    // ..
  T_DotDotEq,  // ..= and ...
  T_Colon,
  T_ColonColon,
  T_Arrow,     // ->
  T_FatArrow,  // =>
  T_Question,
  T_Pound,
  T_Dollar,
  T_At,
  T_Tilde,
  T_Bang,
  T_Eq,
  T_OpAssign,  // += and the like, but not >>= and <<=
  // binary operators. '<' and '>' always come alone: the parser puts <<, >>, <=, >= together (TF_Joint)
  T_Lt,
  T_Gt,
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
  T_Bad,
};

#define RUST_RESERVED(X)                                                                                             \
  X(as) X(async) X(await) X(break) X(const) X(continue) X(crate) X(else) X(enum) X(extern) X(false) X(fn) X(for)      \
  X(if) X(impl) X(in) X(let) X(loop) X(match) X(mod) X(move) X(mut) X(pub) X(ref) X(return) X(self) X(Self) X(static) \
  X(struct) X(super) X(trait) X(true) X(type) X(unsafe) X(use) X(where) X(while)
// Names that mean something in some places.
#define RUST_WEAK(X) X(dyn) X(union) X(auto) X(macro_rules) X(raw) X(safe) X(macro) X(box) X(yield) X(_) X(default)

enum Kw : uint8_t {
  K_None,
#define X(n) K_##n,
  RUST_RESERVED(X) K_LastReserved,
  RUST_WEAK(X)
#undef X
  K_Count
};

enum : uint8_t {
  TF_Joint = 1,      // nothing between it and the next token
  TF_Doc = 2,        // a doc comment is in front of it
  TF_Unmatched = 4,  // a bracket without its partner
  TF_Float = 8,
  TF_Raw = 16,
  TF_NewLine = 32,   // the first token on its line
};

struct Token {
  uint32_t pos = 0, len = 0;
  // Identifiers and lifetimes: the atom. Brackets: the index of the partner; for an opening one without a partner, the
  // index of the token that ends it (the closer of an outer bracket, or the end).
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
  Interner(Unit& u, size_t expected);
  Atom Ident(const char* p, uint32_t len, uint8_t& kw);  // a reserved word gets no atom
  Atom Str(std::string_view s);

 private:
  struct Slot {
    const char* p = nullptr;
    uint32_t len = 0, hash = 0;
    Atom atom = 0;
    uint8_t kw = 0;
    bool ident = false;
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
  uint32_t idents = 0;      // number of identifier tokens
  std::vector<Doc> docs;    // outer doc comments in front of a token, by tokPos
  std::vector<Doc> inner;   // inner ones (//! and /*! */), with the token behind them
  uint32_t errors = 0;
};

// false: cancelled
bool Lex(std::string_view text, Unit& u, Interner& in, const std::atomic<bool>* cancel, Lexed& out);

}  // namespace lang::rust
