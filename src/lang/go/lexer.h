// The Go lexer: turns the text into an array of tokens with the automatic semicolons put in, brackets paired and every
// identifier interned. What stands between the braces of a function body or a composite literal is needed with
// ParseOptions::bodies only: without, it is run over for its identifiers and gives no tokens but the two braces.
#pragma once
#include "../model.h"

namespace lang::go {

enum Tk : uint8_t {
  T_End,
  T_Ident,
  T_Int,
  T_Float,
  T_Imag,
  T_Char,
  T_String,
  T_LBrace,
  T_RBrace,
  T_LParen,
  T_RParen,
  T_LBracket,
  T_RBracket,
  T_Semi,  // also the ones nobody wrote (len 0)
  T_Comma,
  T_Dot,
  T_Ellipsis,
  T_Colon,
  T_Assign,    // =
  T_Define,    // :=
  T_OpAssign,  // += ...
  T_Inc,
  T_Dec,
  T_Not,
  T_Tilde,
  T_Arrow,  // <-
  // binary operators
  T_OrOr,
  T_AndAnd,
  T_Eq,
  T_Ne,
  T_Lt,
  T_Le,
  T_Gt,
  T_Ge,
  T_Plus,
  T_Minus,
  T_Bar,
  T_Caret,
  T_Star,
  T_Slash,
  T_Percent,
  T_Shl,
  T_Shr,
  T_Amp,
  T_AndNot,
  // keywords
  K_break,
  K_case,
  K_chan,
  K_const,
  K_continue,
  K_default,
  K_defer,
  K_else,
  K_fallthrough,
  K_for,
  K_func,
  K_go,
  K_goto,
  K_if,
  K_import,
  K_interface,
  K_map,
  K_package,
  K_range,
  K_return,
  K_select,
  K_struct,
  K_switch,
  K_type,
  K_var,
  T_Count
};
inline bool IsKeyword(uint8_t k) { return k >= K_break; }

enum : uint8_t {
  TF_NewLine = 1,    // the first token on its line
  TF_Doc = 2,        // a comment stands right in front of it (T_Semi: behind it, on the same line)
  TF_Unmatched = 4,  // a bracket without its partner
  TF_Closes = 8,     // (lexer) a brace put in for a missing one
};

struct Token {
  uint32_t pos = 0, len = 0;
  // Identifiers: the atom. Brackets: the index of the partner; for an opening one without a partner, the index of the
  // token that ends it (the closer of an outer bracket, or the end).
  uint32_t aux = 0;
  uint8_t kind = T_End, flags = 0;
  uint32_t end() const { return pos + len; }
};

struct Doc {
  uint32_t tokPos;
  Span span;
};

// Interns into Unit::atoms; an open addressing table that compares with the text itself.
class Interner {
 public:
  Interner(Unit& u, size_t expected);
  // The atom of a word, or 0 and its token kind for a keyword.
  Atom Word(const char* p, uint32_t len, uint8_t& keyword) {
    Slot& s = Find(p, len, HashOf(p, len));
    keyword = s.kw;
    return s.atom || s.kw ? s.atom : Add(s, p, len);
  }
  Atom Str(std::string_view s);

 private:
  struct Slot {
    const char* p = nullptr;
    uint32_t len = 0, hash = 0;
    Atom atom = 0;
    uint8_t kw = 0;
  };
  static uint32_t HashOf(const char* p, size_t n);
  Slot& Find(const char* p, uint32_t len, uint32_t hash);
  Atom Add(Slot& s, const char* p, uint32_t len);
  Unit& u_;
  std::vector<Slot> slots_;
  std::deque<string> own_;  // texts that are not in the source as such
  size_t used_ = 0;
  uint32_t hash_ = 0;       // of the last Find
};

struct Lexed {
  std::vector<Token> toks;  // ends with several T_End; `count` real ones
  uint32_t count = 0;
  uint32_t idents = 0;      // number of identifier tokens
  std::vector<Doc> docs;    // by tokPos
  Span constraint;          // the //go:build line (or the first // +build line)
  uint32_t errors = 0;
};

// false: cancelled
bool Lex(std::string_view text, bool bodies, Unit& u, Interner& in, const std::atomic<bool>* cancel, Lexed& out);

}  // namespace lang::go
