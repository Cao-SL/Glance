// The C# lexer (see lexer.h; how #if is handled is described in csharp.cpp).
#include "lexer.h"

namespace lang::cs {

// ---------------------------------------------------------------- keywords
static const char* const kKw[] = {"",
#define X(n) #n,
                                  CS_RESERVED(X) "",
                                  CS_CONTEXTUAL(X)
#undef X
};

const char* KwText(uint8_t kw) { return kw < K_Count ? kKw[kw] : ""; }

bool IsBoundaryKw(uint8_t kw) {
  switch (kw) {
    case K_public: case K_private: case K_protected: case K_internal: case K_namespace: case K_class: case K_struct:
    case K_interface: case K_enum: case K_override: case K_virtual: case K_abstract: case K_sealed: case K_event:
    case K_implicit: case K_explicit: case K_operator:
      return true;
  }
  return false;
}

bool IsPrimKw(uint8_t kw) {
  switch (kw) {
    case K_bool: case K_byte: case K_char: case K_decimal: case K_double: case K_float: case K_int: case K_long:
    case K_object: case K_sbyte: case K_short: case K_string: case K_uint: case K_ulong: case K_ushort: case K_void:
      return true;
  }
  return false;
}

// Reads whole words, never beyond p + n.
static uint64_t Load8(const char* p) {
  uint64_t v;
  memcpy(&v, p, 8);
  return v;
}
static uint32_t Load4(const char* p) {
  uint32_t v;
  memcpy(&v, p, 4);
  return v;
}
static uint32_t HashOf(const char* p, size_t n) {
  constexpr uint64_t k = 0x9E3779B97F4A7C15ull;
  uint64_t h = n * k;
  if (n >= 8) {
    for (size_t i = 0; i + 8 < n; i += 8) h = (h ^ Load8(p + i)) * k, h ^= h >> 29;
    h = (h ^ Load8(p + n - 8)) * k;
  } else if (n >= 4) {
    h = (h ^ (Load4(p) | (uint64_t)Load4(p + n - 4) << 32)) * k;
  } else if (n) {
    h = (h ^ ((unsigned char)p[0] | (unsigned char)p[n / 2] << 8 | (unsigned char)p[n - 1] << 16)) * k;
  }
  return (uint32_t)(h >> 32);
}
static bool SameText(const char* a, const char* b, size_t n) {
  if (n >= 8) return Load8(a) == Load8(b) && Load8(a + n - 8) == Load8(b + n - 8) && (n <= 16 || !memcmp(a, b, n));
  if (n >= 4) return Load4(a) == Load4(b) && Load4(a + n - 4) == Load4(b + n - 4);
  for (size_t i = 0; i < n; i++)
    if (a[i] != b[i]) return false;
  return true;
}

Interner::Interner(Unit& u, size_t expected) : u_(u) {
  size_t n = 512;
  while (n < expected * 2) n *= 2;
  slots_.resize(n);
  for (uint8_t k = 1; k < K_Count; k++) {
    if (!kKw[k][0]) continue;
    uint32_t len = (uint32_t)strlen(kKw[k]), hash = HashOf(kKw[k], len);
    Slot& s = Find(kKw[k], len, hash);
    s.p = kKw[k], s.len = len, s.hash = hash, s.kw = k;
    used_++;
  }
}

inline Interner::Slot& Interner::Find(const char* p, uint32_t len, uint32_t hash) {
  size_t mask = slots_.size() - 1, i = hash & mask;
  for (;; i = (i + 1) & mask) {
    Slot& s = slots_[i];
    if (!s.p || (s.hash == hash && s.len == len && SameText(s.p, p, len))) return s;
  }
}

void Interner::Grow() {
  std::vector<Slot> old(slots_.size() * 2);
  old.swap(slots_);
  for (const Slot& s : old)
    if (s.p) Find(s.p, s.len, s.hash) = s;
}

Atom Interner::Ident(const char* p, uint32_t len, uint8_t& kw, bool& reserved) {
  uint32_t hash = HashOf(p, len);
  Slot* s = &Find(p, len, hash);
  kw = s->kw;
  reserved = kw && kw < K_LastReserved;
  if (reserved || s->atom) return s->atom;
  Atom a = (Atom)u_.atoms.size();
  u_.atoms.emplace_back(p, len);
  s->atom = a;
  if (!s->p) {
    s->p = p, s->len = len, s->hash = hash;
    if (++used_ * 2 > slots_.size()) Grow();
  }
  return a;
}

Atom Interner::Str(std::string_view t) {
  if (t.empty()) return 0;
  uint32_t len = (uint32_t)t.size(), hash = HashOf(t.data(), len);
  Slot* s = &Find(t.data(), len, hash);
  if (s->atom) return s->atom;
  Atom a = (Atom)u_.atoms.size();
  u_.atoms.emplace_back(t);
  s->atom = a;
  if (!s->p) {
    s->p = own_.emplace_back(t).data(), s->len = len, s->hash = hash;
    if (++used_ * 2 > slots_.size()) Grow();
  }
  return a;
}

// ---------------------------------------------------------------- characters
enum : uint8_t { C_Start = 1, C_Part = 2, C_Digit = 4, C_Space = 8 };
struct CharTable {
  uint8_t c[256] = {};
  constexpr CharTable() {
    for (int i = 'a'; i <= 'z'; i++) c[i] = c[i - 32] = C_Start | C_Part;
    for (int i = '0'; i <= '9'; i++) c[i] = C_Digit | C_Part;
    c['_'] = C_Start | C_Part;
    c[' '] = c['\t'] = c['\v'] = c['\f'] = c['\r'] = C_Space;
  }
};
static constexpr CharTable kChars;

static uint32_t Decode(const char* p, const char* end, uint32_t& len) {
  unsigned char c = (unsigned char)*p;
  int n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
  if (n == 1 || end - p < n) return len = 1, 0xFFFD;
  uint32_t v = c & (0xFF >> (n + 1));
  for (int i = 1; i < n; i++) {
    if (((unsigned char)p[i] & 0xC0) != 0x80) return len = (uint32_t)i, 0xFFFD;
    v = v << 6 | ((unsigned char)p[i] & 0x3F);
  }
  return len = (uint32_t)n, v;
}

// What a character beyond ASCII is: 0 a stray symbol, 1 part of an identifier, 2 white space, 3 a line end
static int WideClass(uint32_t c) {
  if (c == 0x2028 || c == 0x2029 || c == 0x85) return 3;
  if (c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x205F || c == 0x3000 || c == 0xFEFF)
    return 2;
  if (c == 0xFFFD || (c < 0xC0 && c != 0xAA && c != 0xB5 && c != 0xBA) || c == 0xD7 || c == 0xF7) return 0;
  if ((c >= 0x2010 && c <= 0x203E) || (c >= 0x2041 && c <= 0x2053) || (c >= 0x2190 && c <= 0x2BFF) || (c >= 0x3001 && c <= 0x3004) ||
      (c >= 0x3008 && c <= 0x3020) || (c >= 0xFF01 && c <= 0xFF0F) || (c >= 0xFF1A && c <= 0xFF20) || (c >= 0x1F000 && c <= 0x1FAFF))
    return 0;
  return 1;
}

// ---------------------------------------------------------------- the lexer
namespace {

struct Interp {
  uint32_t start;    // token index of its T_InterpStart
  uint32_t dollars;  // how many braces open a hole
  uint32_t quotes;   // raw strings: the length of the delimiter; 0 otherwise
  bool verbatim, multi;
  int depth = 0;   // brackets open inside the current hole
  int braces = 0;  // the { among them
};

struct Group {  // an open #if
  uint32_t branch;     // first token of the current branch
  uint32_t branches;   // base in branches_
  int brace, paren;    // open brackets where the group begins
  int minBrace, minParen;
  uint8_t cond;        // the current branch: 0 false, 1 unknown, 2 true
  bool taken = false;  // a branch that is certainly true was seen
  bool prevStmt, prevComma, together = true, picked = false;
  uint32_t pickB = 0, pickE = 0;
  int pickBrace = 0, pickParen = 0, pickMinBrace = 0, pickMinParen = 0;
};

class Lexer {
 public:
  Lexer(std::string_view t, Interner& in, const std::atomic<bool>* cancel, Lexed& o)
      : b_(t.data()), p_(t.data()), e_(t.data() + t.size()), in_(in), cancel_(cancel), o_(o) {}

  bool Run() {
    o_.toks.reserve((size_t)(e_ - b_) / 5 + 16);
    if (e_ - p_ >= 3 && !memcmp(p_, "\xEF\xBB\xBF", 3)) p_ += 3;
    while (p_ < e_) {
      if (kChars.c[(unsigned char)*p_] & C_Space) {
        p_++;
        continue;
      }
      if (++steps_ % 65536 == 0 && cancel_ && cancel_->load(std::memory_order_relaxed)) return false;
      One();
    }
    while (!interp_.empty()) CloseInterp(true);
    while (!groups_.empty()) EndIf();
    Finalize();
    return true;
  }

 private:
  uint32_t At(const char* p) const { return (uint32_t)(p - b_); }
  char Peek(size_t n = 1) const { return (size_t)(e_ - p_) > n ? p_[n] : '\0'; }

  void Add(uint8_t kind, const char* from, uint32_t len, uint32_t aux = 0, uint8_t kw = 0) {
    Token& t = o_.toks.emplace_back(Token{At(from), len, aux, kind, kw, newLine_ ? (uint8_t)TF_NewLine : (uint8_t)0});
    newLine_ = false;
    if (docPending_) {
      docPending_ = false;
      t.flags |= TF_Doc;
      o_.docs.push_back({t.pos, doc_});
    }
  }
  void Op(uint8_t kind, uint32_t len) {
    Add(kind, p_, len);
    p_ += len;
  }

  void One() {
    unsigned char c = (unsigned char)*p_;
    uint8_t cls = kChars.c[c];
    if (cls & C_Start) return Word();
    if (cls & C_Digit) return Number();
    switch (c) {
      case '\n': newLine_ = true, p_++; return;
      case '/':
        if (Peek() == '/') return LineComment();
        if (Peek() == '*') return BlockComment();
        return Peek() == '=' ? Op(T_OpAssign, 2) : Op(T_Slash, 1);
      case '"': return String(p_, 0, false);
      case '\'': return Char();
      case '@': return At();
      case '$': return Dollar();
      case '\\': return Word();
      case '#':
        if (interp_.empty() && (newLine_ || o_.toks.empty())) return Directive();
        o_.errors++, p_++;
        return;
      case '{':
        Open();
        if (!interp_.empty()) interp_.back().braces++;
        brace_++;
        return Op(T_LBrace, 1);
      case '}':
        if (!interp_.empty()) {
          Interp& f = interp_.back();
          if (f.depth == 0) return HoleClose();
          f.depth--;
          if (f.braces) f.braces--;
        }
        if (--brace_ < minBrace_) minBrace_ = brace_;
        return Op(T_RBrace, 1);
      case '(':
        Open();
        paren_++;
        return Op(T_LParen, 1);
      case '[':
        Open();
        paren_++;
        return Op(T_LBracket, 1);
      case ')':
      case ']':
        if (!interp_.empty() && interp_.back().depth) interp_.back().depth--;
        if (--paren_ < minParen_) minParen_ = paren_;
        return Op(c == ')' ? T_RParen : T_RBracket, 1);
      case ';':
        // a hole cannot hold a statement: the string was never closed
        if (!interp_.empty() && interp_.back().braces == 0) {
          o_.errors++;
          return CloseInterp(true);
        }
        return Op(T_Semi, 1);
      case ',': return Op(T_Comma, 1);
      case '.':
        if (Peek() == '.') return Op(T_DotDot, 2);
        if (kChars.c[(unsigned char)Peek()] & C_Digit) return Number();
        return Op(T_Dot, 1);
      case ':':
        if (Peek() == ':') return Op(T_ColonColon, 2);
        if (!interp_.empty() && interp_.back().depth == 0) return FormatSpec();
        return Op(T_Colon, 1);
      case '?':
        if (Peek() == '?') return Peek(2) == '=' ? Op(T_CoalesceEq, 3) : Op(T_Coalesce, 2);
        if (Peek() == '.' && !(kChars.c[(unsigned char)Peek(2)] & C_Digit) && Peek(2) != '.') return Op(T_QDot, 2);
        return Op(T_Question, 1);
      case '=':
        if (Peek() == '>') return Op(T_FatArrow, 2);
        return Peek() == '=' ? Op(T_EqEq, 2) : Op(T_Eq, 1);
      case '!': return Peek() == '=' ? Op(T_NotEq, 2) : Op(T_Bang, 1);
      case '~': return Op(T_Tilde, 1);
      case '<':
        if (Peek() == '<') return Peek(2) == '=' ? Op(T_OpAssign, 3) : Op(T_Shl, 2);
        return Peek() == '=' ? Op(T_Le, 2) : Op(T_Lt, 1);
      case '>': return Peek() == '=' ? Op(T_Ge, 2) : Op(T_Gt, 1);
      case '+':
        if (Peek() == '+') return Op(T_PlusPlus, 2);
        return Peek() == '=' ? Op(T_OpAssign, 2) : Op(T_Plus, 1);
      case '-':
        if (Peek() == '-') return Op(T_MinusMinus, 2);
        if (Peek() == '>') return Op(T_Arrow, 2);
        return Peek() == '=' ? Op(T_OpAssign, 2) : Op(T_Minus, 1);
      case '*': return Peek() == '=' ? Op(T_OpAssign, 2) : Op(T_Star, 1);
      case '%': return Peek() == '=' ? Op(T_OpAssign, 2) : Op(T_Percent, 1);
      case '^': return Peek() == '=' ? Op(T_OpAssign, 2) : Op(T_Caret, 1);
      case '&':
        if (Peek() == '&') return Op(T_AndAnd, 2);
        return Peek() == '=' ? Op(T_OpAssign, 2) : Op(T_Amp, 1);
      case '|':
        if (Peek() == '|') return Op(T_OrOr, 2);
        return Peek() == '=' ? Op(T_OpAssign, 2) : Op(T_Bar, 1);
    }
    if (c >= 0x80) {
      uint32_t n;
      int w = WideClass(Decode(p_, e_, n));
      if (w == 1) return Word();
      if (w == 3) newLine_ = true;
      if (w == 0) o_.errors++;
      p_ += n;
      return;
    }
    if (c && c != 0x1A) o_.errors++;
    p_++;
  }

  void Open() {
    if (!interp_.empty()) interp_.back().depth++;
  }

  // ------------------------------------------------------------ words and numbers
  void Word() { Word(p_); }
  void Word(const char* from) {  // from: the '@' of a verbatim identifier, or p_
    const char *q = p_, *name = p_, *e = e_;
    while (q < e && (kChars.c[(unsigned char)*q] & C_Part)) q++;
    if (q < e_ && ((unsigned char)*q >= 0x80 || *q == '\\')) return WideWord(from, name);
    p_ = q;
    AddWord(from, name, (uint32_t)(q - name));
  }
  void AddWord(const char* from, const char* name, uint32_t len) {
    uint8_t kw;
    bool reserved;
    Atom a = in_.Ident(name, len, kw, reserved);
    if (from != name) {  // @class is an identifier, never a keyword
      if (reserved) a = in_.Str({name, len});
      kw = 0, reserved = false;
    }
    if (reserved && !interp_.empty() && IsBoundaryKw(kw)) {  // no such thing in a hole: the string was never closed
      const char* at = p_;
      p_ = from;
      while (!interp_.empty()) CloseInterp(true);
      p_ = at;
      o_.errors++;
    }
    if (!reserved) o_.idents++;
    Add(reserved ? T_Keyword : T_Ident, from, (uint32_t)(p_ - from), a, kw);
  }
  // an identifier with characters beyond ASCII or \u escapes
  void WideWord(const char* from, const char* name) {
    string s;
    bool escaped = false;
    const char* q = name;
    while (q < e_) {
      unsigned char c = (unsigned char)*q;
      if (kChars.c[c] & C_Part) {
        s += (char)c, q++;
      } else if (c >= 0x80) {
        uint32_t n;
        if (WideClass(Decode(q, e_, n)) != 1) break;
        s.append(q, n), q += n;
      } else if (c == '\\' && q + 1 < e_ && (q[1] == 'u' || q[1] == 'U')) {
        int n = q[1] == 'u' ? 4 : 8;
        uint32_t v = 0;
        int i = 0;
        for (; i < n && q + 2 + i < e_ && isxdigit((unsigned char)q[2 + i]); i++) {
          char x = q[2 + i];
          v = v << 4 | (uint32_t)(x <= '9' ? x - '0' : (x | 32) - 'a' + 10);
        }
        if (i < n || v > 0x10FFFF || (v >= 0xD800 && v < 0xE000) || !v) break;
        if (v < 0x80) s += (char)v;
        else if (v < 0x800) s += (char)(0xC0 | v >> 6), s += (char)(0x80 | (v & 63));
        else if (v < 0x10000) s += (char)(0xE0 | v >> 12), s += (char)(0x80 | (v >> 6 & 63)), s += (char)(0x80 | (v & 63));
        else s += (char)(0xF0 | v >> 18), s += (char)(0x80 | (v >> 12 & 63)), s += (char)(0x80 | (v >> 6 & 63)), s += (char)(0x80 | (v & 63));
        escaped = true, q += 2 + n;
      } else {
        break;
      }
    }
    if (s.empty()) {  // a stray backslash
      o_.errors++;
      p_ = std::max(p_, name) + 1;
      return;
    }
    p_ = q;
    if (!escaped) return AddWord(from, name, (uint32_t)(q - name));
    o_.idents++;
    Add(T_Ident, from, (uint32_t)(q - from), in_.Str(s));
  }

  void Number() {
    const char* q = p_;
    if (*q == '0' && q + 1 < e_ && ((q[1] | 32) == 'x' || (q[1] | 32) == 'b')) {
      q += 2;
      while (q < e_ && (kChars.c[(unsigned char)*q] & C_Part)) q++;
    } else {
      auto digits = [&] {
        while (q < e_ && ((kChars.c[(unsigned char)*q] & C_Digit) || *q == '_')) q++;
      };
      digits();
      if (q + 1 < e_ && *q == '.' && (kChars.c[(unsigned char)q[1]] & C_Digit)) q++, digits();
      if (q < e_ && (*q | 32) == 'e') {
        const char* r = q + 1;
        if (r < e_ && (*r == '+' || *r == '-')) r++;
        if (r < e_ && (kChars.c[(unsigned char)*r] & C_Digit)) q = r, digits();
      }
      while (q < e_ && (kChars.c[(unsigned char)*q] & C_Part)) q++;  // suffix
    }
    Add(T_Number, p_, (uint32_t)(q - p_));
    p_ = q;
  }

  // ------------------------------------------------------------ comments
  void LineComment() {
    const char* q = (const char*)memchr(p_, '\n', (size_t)(e_ - p_));
    if (!q) q = e_;
    if (Peek(2) == '/' && Peek(3) != '/') {
      const char* z = q;
      if (z > p_ && z[-1] == '\r') z--;
      SetDoc(p_, z, true);
    }
    p_ = q;
  }
  void BlockComment() {
    const char* q = p_ + 2;
    bool doc = Peek(2) == '*' && Peek(3) != '/' && Peek(3) != '*';
    for (;;) {
      q = (const char*)memchr(q, '*', (size_t)(e_ - q));
      if (!q || q + 1 >= e_) {
        o_.errors++;
        p_ = e_;
        return;
      }
      if (q[1] == '/') break;
      q++;
    }
    q += 2;
    if (memchr(p_, '\n', (size_t)(q - p_))) newLine_ = true;
    if (doc) SetDoc(p_, q, false);
    p_ = q;
  }
  void SetDoc(const char* a, const char* z, bool line) {
    if (line && docPending_ && docLine_) {  // the next line of the same comment?
      const char* s = b_ + doc_.end();
      int nl = 0;
      while (s < a && (*s == '\n' || (kChars.c[(unsigned char)*s] & C_Space))) nl += *s++ == '\n';
      if (s == a && nl <= 1) {
        doc_.len = At(z) - doc_.pos;
        return;
      }
    }
    docPending_ = true, docLine_ = line;
    doc_ = {At(a), (uint32_t)(z - a)};
  }

  // ------------------------------------------------------------ literals
  void Char() {
    const char* q = p_ + 1;
    while (q < e_ && *q != '\'' && *q != '\n') q += *q == '\\' && q + 1 < e_ && q[1] != '\n' ? 2 : 1;
    if (q < e_ && *q == '\'') q++;
    else o_.errors++;
    if (q > e_) q = e_;
    Add(T_Char, p_, (uint32_t)(q - p_));
    p_ = q;
  }
  void At() {
    if (Peek() == '"') return String(p_, 0, true);
    if (Peek() == '$' && Peek(2) == '"') return String(p_, 1, true);
    const char* from = p_;
    unsigned char c = (unsigned char)Peek();
    if ((kChars.c[c] & C_Start) || c >= 0x80 || c == '\\') {
      if (c >= 0x80) {
        uint32_t n;
        if (WideClass(Decode(p_ + 1, e_, n)) != 1) {
          o_.errors++, p_++;
          return;
        }
      }
      p_++;
      return Word(from);
    }
    o_.errors++, p_++;
  }
  void Dollar() {
    uint32_t n = 1;
    while (Peek(n) == '$') n++;
    if (Peek(n) == '"') return String(p_, n, false);
    if (n == 1 && Peek(1) == '@' && Peek(2) == '"') return String(p_, 1, true);
    o_.errors++;
    p_ += n;
  }
  uint32_t Quotes(const char* q) const {
    uint32_t n = 0;
    while (q + n < e_ && q[n] == '"') n++;
    return n;
  }
  // `from`: the first character ($ and @ included)
  void String(const char* from, uint32_t dollars, bool verbatim) {
    const char* q = from;
    while (*q != '"') q++;
    uint32_t quotes = verbatim ? 0 : Quotes(q);
    if (quotes < 3) quotes = 0;
    bool multi = false;
    if (quotes) {
      const char* r = q + quotes;
      while (r < e_ && (kChars.c[(unsigned char)*r] & C_Space)) r++;
      multi = r < e_ && *r == '\n';
    }
    if (dollars) {
      interp_.push_back({(uint32_t)o_.toks.size(), quotes ? dollars : 1, quotes, verbatim, multi});
      Add(T_InterpStart, from, (uint32_t)(q - from) + (quotes ? quotes : 1));
      p_ = b_ + o_.toks.back().end();
      return InterpText();
    }
    q += quotes ? quotes : 1;
    bool closed = false;
    if (quotes) {
      while (q < e_ && (multi || *q != '\n')) {
        if (*q != '"') {
          q++;
          continue;
        }
        uint32_t n = Quotes(q);
        q += n;
        if (n >= quotes) {
          closed = true;
          break;
        }
      }
    } else if (verbatim) {
      while ((q = (const char*)memchr(q, '"', (size_t)(e_ - q)))) {
        if (q + 1 < e_ && q[1] == '"') {
          q += 2;
          continue;
        }
        q++, closed = true;
        break;
      }
      if (!q) q = e_;
    } else {
      while (q < e_ && *q != '\n') {
        if (*q == '"') {
          q++, closed = true;
          break;
        }
        q += *q == '\\' && q + 1 < e_ && q[1] != '\n' ? 2 : 1;
      }
    }
    if (!closed) o_.errors++;
    if (closed && q + 1 < e_ && (*q | 32) == 'u' && q[1] == '8') q += 2;
    Add(T_String, from, (uint32_t)(q - from));
    if (memchr(from, '\n', (size_t)(q - from))) newLine_ = false;
    p_ = q;
  }

  // The text of an interpolated string from p_ to its next hole or its end.
  void InterpText() {
    Interp& f = interp_.back();
    const char* q = p_;
    while (q < e_) {
      char c = *q;
      if (c == '"') {
        if (f.quotes) {
          uint32_t n = Quotes(q);
          if (n >= f.quotes) {
            p_ = q + n - f.quotes;
            return CloseInterp(false);
          }
          q += n;
          continue;
        }
        if (f.verbatim && q + 1 < e_ && q[1] == '"') {
          q += 2;
          continue;
        }
        p_ = q;
        return CloseInterp(false);
      }
      if (c == '\n' && !f.verbatim && !f.multi) break;
      if (c == '\\' && !f.verbatim && !f.quotes) {
        q += q + 1 < e_ && q[1] != '\n' ? 2 : 1;
        continue;
      }
      if (c == '{') {
        uint32_t n = 0;
        while (q + n < e_ && q[n] == '{') n++;
        if (f.quotes ? n >= f.dollars : n % 2) {
          q += n - f.dollars;
          p_ = q;
          f.depth = f.braces = 0;
          Add(T_HoleOpen, q, f.dollars);
          p_ += f.dollars;
          return;
        }
        q += n;
        continue;
      }
      q++;
    }
    p_ = std::min(q, e_);
    o_.errors++;
    CloseInterp(true);
  }
  void HoleClose() {
    Interp& f = interp_.back();
    uint32_t n = 1;
    while (n < f.dollars && Peek(n) == '}') n++;
    Add(T_HoleClose, p_, n);
    p_ += n;
    InterpText();
  }
  // broken: the end is missing; closes the hole that may be open as well
  void CloseInterp(bool broken) {
    Interp f = interp_.back();
    interp_.pop_back();
    const Token& last = o_.toks.back();
    // is a hole open? Its T_HoleOpen has no T_HoleClose yet: the text was not being read
    if (broken && !(last.kind == T_HoleClose || o_.toks.size() - 1 == f.start)) Add(T_HoleClose, p_, 0);
    uint32_t n = broken ? 0 : f.quotes ? f.quotes : 1;
    const char* from = p_;
    p_ += n;
    if (!broken && e_ - p_ >= 2 && (*p_ | 32) == 'u' && p_[1] == '8') n += 2, p_ += 2;
    Add(T_InterpEnd, from, n);
  }
  void FormatSpec() {
    const Interp& f = interp_.back();
    const char* q = p_ + 1;
    while (q < e_ && *q != '}' && *q != '"' && (*q != '\n' || f.verbatim || f.multi)) {
      if (*q == '\\' && !f.verbatim && !f.quotes && q + 1 < e_) q++;
      q++;
    }
    if (q > e_) q = e_;
    Add(T_Format, p_, (uint32_t)(q - p_));
    p_ = q;
    if (q < e_ && *q == '}') return;
    o_.errors++;
    bool quote = q < e_ && *q == '"' && !f.verbatim && !f.quotes;
    CloseInterp(true);
    if (quote) p_++;
  }

  // ------------------------------------------------------------ directives
  const char* LineEnd(const char* q) const {
    const char* n = (const char*)memchr(q, '\n', (size_t)(e_ - q));
    return n ? n : e_;
  }
  static std::string_view DirectiveWord(const char*& q, const char* z) {
    while (q < z && (kChars.c[(unsigned char)*q] & C_Space)) q++;
    const char* s = q;
    while (q < z && ((kChars.c[(unsigned char)*q] & C_Part) || (unsigned char)*q >= 0x80)) q++;
    return {s, (size_t)(q - s)};
  }
  static void CutComment(const char* q, const char*& z) {
    for (; q + 1 < z; q++)
      if (*q == '/' && q[1] == '/') {
        z = q;
        return;
      }
  }

  void Directive() {
    const char *z = LineEnd(p_), *q = p_ + 1;
    std::string_view w = DirectiveWord(q, z);
    CutComment(q, z);
    p_ = LineEnd(p_);
    if (w == "if") {
      Group g;
      g.branch = (uint32_t)o_.toks.size();
      g.branches = (uint32_t)branches_.size();
      g.brace = brace_, g.paren = paren_;
      g.minBrace = minBrace_, g.minParen = minParen_;  // of the outer branch, until the end
      minBrace_ = brace_, minParen_ = paren_;
      uint8_t k = o_.toks.empty() ? (uint8_t)T_Semi : o_.toks.back().kind;
      g.prevStmt = k == T_Semi || k == T_LBrace || k == T_RBrace || k == T_Colon || k == T_RBracket ||
                   (k == T_Keyword && o_.toks.back().kw == K_else);
      g.prevComma = k == T_Comma || k == T_LBrace || k == T_LParen || k == T_LBracket;
      g.cond = Eval(q, z);
      if (g.cond == 2) g.taken = true;
      groups_.push_back(g);
      if (!g.cond) SkipBranch();
    } else if (w == "elif" || w == "else") {
      if (groups_.empty()) {
        o_.errors++;
        return;
      }
      EndBranch();
      Group& g = groups_.back();
      g.cond = g.taken ? 0 : w == "else" ? 2 : Eval(q, z);
      if (g.cond == 2) g.taken = true;
      if (!g.cond) SkipBranch();
    } else if (w == "endif") {
      if (groups_.empty()) o_.errors++;
      else EndIf();
    } else if (w == "define" || w == "undef") {
      std::string_view s = DirectiveWord(q, z);
      if (!s.empty()) symbols_[s] = w == "define" ? 2 : 0;
    }
  }

  // The text of a branch that is certainly not compiled (#if false) is no code: jump to the directive that ends it.
  void SkipBranch() {
    int depth = 0;
    const char* q = p_;
    while (q < e_) {
      if (*q == '\n') q++;
      const char *line = q, *z = LineEnd(q);
      while (q < z && (kChars.c[(unsigned char)*q] & C_Space)) q++;
      if (q < z && *q == '#') {
        const char* r = q + 1;
        std::string_view w = DirectiveWord(r, z);
        if (w == "if") depth++;
        else if (w == "endif" && depth) depth--;
        else if (!depth && (w == "endif" || w == "else" || w == "elif")) {
          p_ = line;
          newLine_ = true;
          return;
        }
      }
      q = z;
    }
    p_ = e_;
  }

  void EndBranch() {
    Group& g = groups_.back();
    uint32_t a = g.branch, z = (uint32_t)o_.toks.size();
    if (g.cond) {
      bool ok = brace_ == g.brace && paren_ == g.paren && minBrace_ >= g.brace && minParen_ >= g.paren;
      if (ok && a < z) {
        const Token &f = o_.toks[a], &l = o_.toks[z - 1];
        bool starts = f.kind <= T_InterpStart || f.kind == T_LBrace || f.kind == T_LParen || f.kind == T_LBracket ||
                      f.kind == T_Tilde || f.kind == T_Star || f.kind == T_PlusPlus || f.kind == T_MinusMinus;
        if (f.kind == T_Keyword && (f.kw == K_is || f.kw == K_as || f.kw == K_switch)) starts = f.kw == K_switch;
        bool ends = ((l.kind == T_Semi || l.kind == T_RBrace) && g.prevStmt) || (l.kind == T_Comma && g.prevComma) ||
                    (l.kind == T_RBracket && f.kind == T_LBracket && g.prevStmt) || (l.kind == T_Colon && g.prevStmt);
        ok = starts && ends;
      }
      if (!ok) g.together = false;
      if (!g.picked) {
        g.picked = true, g.pickB = a, g.pickE = z;
        g.pickBrace = brace_, g.pickParen = paren_, g.pickMinBrace = minBrace_, g.pickMinParen = minParen_;
      }
      branches_.push_back({a, z});
    }
    brace_ = minBrace_ = g.brace, paren_ = minParen_ = g.paren;
    g.branch = z;
  }

  void EndIf() {
    EndBranch();
    Group g = groups_.back();
    groups_.pop_back();
    minBrace_ = g.minBrace, minParen_ = g.minParen;
    if (!g.together) {
      for (size_t i = g.branches; i < branches_.size(); i++)
        if (branches_[i].first != g.pickB || branches_[i].second != g.pickE)
          if (branches_[i].first < branches_[i].second) drops_.push_back(branches_[i]);
      brace_ = g.pickBrace, paren_ = g.pickParen;
      minBrace_ = std::min(minBrace_, g.pickMinBrace), minParen_ = std::min(minParen_, g.pickMinParen);
    }
    branches_.resize(g.branches);
  }

  // #if conditions: 0 false, 1 unknown (it depends on a symbol the file does not define), 2 true
  uint8_t Eval(const char* q, const char* z) {
    int depth = 0;
    return EvalOr(q, z, depth);
  }
  static void Ws(const char*& q, const char* z) {
    while (q < z && (kChars.c[(unsigned char)*q] & C_Space)) q++;
  }
  uint8_t EvalOr(const char*& q, const char* z, int& depth) {
    uint8_t v = EvalAnd(q, z, depth);
    for (;;) {
      Ws(q, z);
      if (z - q < 2 || q[0] != '|' || q[1] != '|') return v;
      q += 2;
      v = std::max(v, EvalAnd(q, z, depth));
    }
  }
  uint8_t EvalAnd(const char*& q, const char* z, int& depth) {
    uint8_t v = EvalEq(q, z, depth);
    for (;;) {
      Ws(q, z);
      if (z - q < 2 || q[0] != '&' || q[1] != '&') return v;
      q += 2;
      v = std::min(v, EvalEq(q, z, depth));
    }
  }
  uint8_t EvalEq(const char*& q, const char* z, int& depth) {
    uint8_t v = EvalUnary(q, z, depth);
    for (;;) {
      Ws(q, z);
      if (z - q < 2 || q[1] != '=' || (q[0] != '=' && q[0] != '!')) return v;
      bool eq = q[0] == '=';
      q += 2;
      uint8_t r = EvalUnary(q, z, depth);
      v = v == 1 || r == 1 ? 1 : (v == r) == eq ? 2 : 0;
    }
  }
  uint8_t EvalUnary(const char*& q, const char* z, int& depth) {
    bool neg = false;
    for (Ws(q, z); q < z && *q == '!' && (q + 1 >= z || q[1] != '='); Ws(q, z)) neg = !neg, q++;
    uint8_t v = 1;
    if (q < z && *q == '(') {
      if (++depth > 64) return q = z, 1;
      q++;
      v = EvalOr(q, z, depth);
      Ws(q, z);
      if (q < z && *q == ')') q++;
      depth--;
    } else {
      std::string_view w = DirectiveWord(q, z);
      if (w.empty()) return q = z, 1;
      if (w == "true") v = 2;
      else if (w == "false") v = 0;
      else if (auto it = symbols_.find(w); it != symbols_.end()) v = it->second;
    }
    return neg ? (uint8_t)(2 - v) : v;
  }

  // ------------------------------------------------------------ the end: drop the branches not taken, pair brackets
  void Finalize() {
    std::vector<Token>& t = o_.toks;
    if (!drops_.empty()) {
      std::sort(drops_.begin(), drops_.end());
      size_t w = drops_[0].first, r = w;
      for (auto& [a, z] : drops_) {
        if (z <= r) continue;
        while (r < a) t[w++] = t[r++];
        r = z;
      }
      while (r < t.size()) t[w++] = t[r++];
      t.resize(w);
    }
    o_.count = (uint32_t)t.size();
    Token end;
    end.pos = At(e_);
    end.flags = TF_NewLine;
    t.insert(t.end(), 8, end);

    struct Open {
      uint32_t tok;
      uint8_t kind;
    };
    std::vector<Open> st;
    std::vector<uint32_t> braces;  // positions in st of the '{' and the holes
    auto popTo = [&](size_t n, uint32_t at) {  // everything above entry n has no partner
      while (st.size() > n) {
        t[st.back().tok].aux = at;
        t[st.back().tok].flags |= TF_Unmatched;
        st.pop_back();
      }
    };
    for (uint32_t i = 0; i < o_.count; i++) {
      Token& k = t[i];
      switch (k.kind) {
        case T_Keyword:
          if (IsBoundaryKw(k.kw)) {
            // "where T : class, struct", "allows ref struct"
            bool constraint = (k.kw == K_class || k.kw == K_struct) && i &&
                              (t[i - 1].kind == T_Colon || t[i - 1].kind == T_Comma || (t[i - 1].kind == T_Keyword && t[i - 1].kw == K_ref));
            if (!constraint) o_.boundaries.push_back(i);
          }
          break;
        case T_InterpStart:
        case T_HoleOpen:
        case T_LBrace:
          braces.push_back((uint32_t)st.size());
          [[fallthrough]];
        case T_LParen:
        case T_LBracket: st.push_back({i, k.kind}); break;
        case T_InterpEnd:
        case T_HoleClose:
        case T_RBrace: {
          uint8_t want = k.kind == T_RBrace ? T_LBrace : k.kind == T_HoleClose ? T_HoleOpen : T_InterpStart;
          // holes and strings always nest; a '{' left open inside a hole ends with it
          while (want != T_LBrace && !braces.empty() && st[braces.back()].kind != want) popTo(braces.back(), i), braces.pop_back();
          if (braces.empty() || st[braces.back()].kind != want) {
            k.aux = i, k.flags |= TF_Unmatched;
            break;
          }
          popTo(braces.back() + 1, i);
          t[st.back().tok].aux = i, k.aux = st.back().tok;
          st.pop_back(), braces.pop_back();
          break;
        }
        case T_RParen:
        case T_RBracket: {
          uint8_t want = k.kind == T_RParen ? T_LParen : T_LBracket;
          size_t n = st.size(), low = n > 8 ? n - 8 : 0;
          while (n > low && st[n - 1].kind != want && (st[n - 1].kind == T_LParen || st[n - 1].kind == T_LBracket)) n--;
          if (n <= low || st[n - 1].kind != want) {
            k.aux = i, k.flags |= TF_Unmatched;
            break;
          }
          popTo(n, i);
          t[st.back().tok].aux = i, k.aux = st.back().tok;
          st.pop_back();
          break;
        }
      }
    }
    popTo(0, o_.count);
  }

  const char *b_, *p_, *e_;
  Interner& in_;
  const std::atomic<bool>* cancel_;
  Lexed& o_;
  uint32_t steps_ = 0;
  bool newLine_ = true;
  bool docPending_ = false, docLine_ = false;
  Span doc_;
  std::vector<Interp> interp_;
  int brace_ = 0, paren_ = 0, minBrace_ = 0, minParen_ = 0;
  std::vector<Group> groups_;
  std::vector<std::pair<uint32_t, uint32_t>> branches_, drops_;
  std::unordered_map<std::string_view, uint8_t> symbols_;
};

}  // namespace

bool Lex(std::string_view text, Unit& u, Interner& in, const std::atomic<bool>* cancel, Lexed& out) {
  Lexer lx(text, in, cancel, out);
  if (!lx.Run()) return false;
  // Everything interned so far is an identifier of the code, and the atoms came in ascending order.
  u.idents.reserve(u.atoms.size());
  for (Atom a = 1; a < u.atoms.size(); a++) u.idents.push_back(a);
  return true;
}

}  // namespace lang::cs
