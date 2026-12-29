// The Java lexer (see lexer.h).
#include "lexer.h"

namespace lang::java {

// ---------------------------------------------------------------- keywords
static const char* const kKw[] = {"",
#define X(n) #n,
                                  JAVA_RESERVED(X) "",
                                  JAVA_CONTEXTUAL(X)
#undef X
};

const char* KwText(uint8_t kw) { return kw < K_Count ? kKw[kw] : ""; }

bool IsPrimKw(uint8_t kw) {
  switch (kw) {
    case K_boolean: case K_byte: case K_char: case K_double: case K_float: case K_int: case K_long: case K_short: case K_void:
      return true;
  }
  return false;
}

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
// Reads whole words, never beyond p + n.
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
  size_t n = 256;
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
    c['_'] = c['$'] = C_Start | C_Part;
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

// What a character beyond ASCII is: 0 a stray symbol, 1 part of an identifier, 2 white space
static int WideClass(uint32_t c) {
  if (c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x205F || c == 0x3000 || c == 0xFEFF)
    return 2;
  if (c == 0xFFFD || (c < 0xC0 && !(c >= 0xA2 && c <= 0xA5) && c != 0xAA && c != 0xB5 && c != 0xBA) || c == 0xD7 || c == 0xF7) return 0;
  if ((c >= 0x2010 && c <= 0x203E) || (c >= 0x2041 && c <= 0x2053) || (c >= 0x2190 && c <= 0x2BFF) || (c >= 0x3001 && c <= 0x3004) ||
      (c >= 0x3008 && c <= 0x3020) || (c >= 0xFF01 && c <= 0xFF0F && c != 0xFF04) || (c >= 0xFF1A && c <= 0xFF20) || (c >= 0x1F000 && c <= 0x1FAFF))
    return 0;
  return 1;
}

static void PutUtf8(string& s, uint32_t v) {
  if (v < 0x80) s += (char)v;
  else if (v < 0x800) s += (char)(0xC0 | v >> 6), s += (char)(0x80 | (v & 63));
  else if (v < 0x10000) s += (char)(0xE0 | v >> 12), s += (char)(0x80 | (v >> 6 & 63)), s += (char)(0x80 | (v & 63));
  else s += (char)(0xF0 | v >> 18), s += (char)(0x80 | (v >> 12 & 63)), s += (char)(0x80 | (v >> 6 & 63)), s += (char)(0x80 | (v & 63));
}

// ---------------------------------------------------------------- the lexer
namespace {

class Lexer {
 public:
  Lexer(std::string_view t, Interner& in, const std::atomic<bool>* cancel, Lexed& o)
      : b_(t.data()), p_(t.data()), e_(t.data() + t.size()), in_(in), cancel_(cancel), o_(o) {}

  bool Run() {
    o_.toks.reserve((size_t)(e_ - b_) / 7 + 16);
    if (e_ - p_ >= 3 && !memcmp(p_, "\xEF\xBB\xBF", 3)) p_ += 3;
    while (p_ < e_) {
      if (kChars.c[(unsigned char)*p_] & C_Space) {
        p_++;
        continue;
      }
      if (++steps_ % 65536 == 0 && cancel_ && cancel_->load(std::memory_order_relaxed)) return false;
      One();
    }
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
      case '"': return String();
      case '\'': return Char();
      case '\\': return WideWord();
      case '@': return Op(T_At, 1);
      case '{': brace_++; return Op(T_LBrace, 1);
      case '}': brace_--; low_ = std::min(low_, brace_); return Op(T_RBrace, 1);
      case '(': return Op(T_LParen, 1);
      case ')': return Op(T_RParen, 1);
      case '[': return Op(T_LBracket, 1);
      case ']': return Op(T_RBracket, 1);
      case ';': return Op(T_Semi, 1);
      case ',': return Op(T_Comma, 1);
      case '.':
        if (kChars.c[(unsigned char)Peek()] & C_Digit) return Number();
        if (Peek() == '.' && Peek(2) == '.') return Op(T_Ellipsis, 3);
        return Op(T_Dot, 1);
      case ':': return Peek() == ':' ? Op(T_ColonColon, 2) : Op(T_Colon, 1);
      case '?': return Op(T_Question, 1);
      case '=': return Peek() == '=' ? Op(T_EqEq, 2) : Op(T_Eq, 1);
      case '!': return Peek() == '=' ? Op(T_NotEq, 2) : Op(T_Bang, 1);
      case '~': return Op(T_Tilde, 1);
      case '<':
        if (Peek() == '<') return Peek(2) == '=' ? Op(T_OpAssign, 3) : Op(T_Shl, 2);
        return Peek() == '=' ? Op(T_Le, 2) : Op(T_Lt, 1);
      case '>': return Op(T_Gt, 1);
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
      if (w == 1) return WideWord();
      if (w == 0) o_.errors++;
      p_ += n;
      return;
    }
    if (c && c != 0x1A) o_.errors++;
    p_++;
  }

  // ------------------------------------------------------------ words and numbers
  void Word() {
    const char *q = p_, *e = e_;
    while (q < e && (kChars.c[(unsigned char)*q] & C_Part)) q++;
    if (q < e && ((unsigned char)*q >= 0x80 || *q == '\\')) return WideWord();
    uint8_t kw;
    bool reserved;
    const uint32_t len = (uint32_t)(q - p_);
    Atom a = in_.Ident(p_, len, kw, reserved);
    if (!reserved) o_.idents++;
    Add(reserved ? T_Keyword : T_Ident, p_, len, a, kw);
    p_ = q;
  }
  // \ u... X X X X: the character, and how long that is (0: it is none)
  uint32_t Escape(const char* q, uint32_t& v) const {
    const char* s = q + 1;
    while (s < e_ && *s == 'u') s++;
    if (s == q + 1 || e_ - s < 4) return 0;
    v = 0;
    for (int i = 0; i < 4; i++) {
      if (!isxdigit((unsigned char)s[i])) return 0;
      v = v << 4 | (uint32_t)(s[i] <= '9' ? s[i] - '0' : (s[i] | 32) - 'a' + 10);
    }
    return (uint32_t)(s + 4 - q);
  }
  // an identifier with characters beyond ASCII or Unicode escapes
  void WideWord() {
    string s;
    bool escaped = false;
    const char *from = p_, *q = p_;
    while (q < e_) {
      unsigned char c = (unsigned char)*q;
      if (kChars.c[c] & C_Part) {
        s += (char)c, q++;
      } else if (c >= 0x80) {
        uint32_t n;
        if (WideClass(Decode(q, e_, n)) != 1) break;
        s.append(q, n), q += n;
      } else if (c == '\\') {
        uint32_t v, w, n = Escape(q, v), m = 0;
        if (!n) break;
        if (v >= 0xD800 && v < 0xDC00 && q + n < e_ && q[n] == '\\' && (m = Escape(q + n, w)) != 0 && w >= 0xDC00 && w < 0xE000)
          v = 0x10000 + ((v - 0xD800) << 10) + (w - 0xDC00), n += m;
        if ((v >= 0xD800 && v < 0xE000) || (v < 0x80 ? !(kChars.c[v] & (s.empty() ? C_Start : C_Part)) : WideClass(v) != 1)) break;
        PutUtf8(s, v);
        escaped = true, q += n;
      } else {
        break;
      }
    }
    if (s.empty()) {  // a stray backslash, or another character written as an escape
      o_.errors++;
      uint32_t v, n = *p_ == '\\' ? Escape(p_, v) : 0;
      p_ += n ? n : 1;
      return;
    }
    p_ = q;
    uint8_t kw = 0;
    bool reserved = false;
    // (a keyword written with escapes is still one, but nobody does that)
    const Atom a = escaped ? in_.Str(s) : in_.Ident(from, (uint32_t)(q - from), kw, reserved);
    if (!reserved) o_.idents++;
    Add(reserved ? T_Keyword : T_Ident, from, (uint32_t)(q - from), a, kw);
  }

  void Number() {
    const char* q = p_;
    auto digits = [&] {
      while (q < e_ && ((kChars.c[(unsigned char)*q] & C_Digit) || *q == '_')) q++;
    };
    if (*q == '0' && q + 1 < e_ && ((q[1] | 32) == 'x' || (q[1] | 32) == 'b')) {
      q += 2;
      auto part = [&] {
        while (q < e_ && (kChars.c[(unsigned char)*q] & C_Part)) {
          if ((*q | 32) == 'p' && q + 1 < e_ && (q[1] == '+' || q[1] == '-')) q++;
          q++;
        }
      };
      part();
      if (q + 1 < e_ && *q == '.' && (isxdigit((unsigned char)q[1]) || (q[1] | 32) == 'p')) q++, part();
    } else {
      digits();
      if (q < e_ && *q == '.' && !(q + 1 < e_ && (q[1] == '.' || ((kChars.c[(unsigned char)q[1]] & C_Start) && !strchr("eEfFdD", q[1]))))) q++, digits();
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
    if (Peek(2) == '/' && Peek(3) != '/' && newLine_) {  // JEP 467: Markdown documentation comments
      const char* z = q;
      if (z > p_ && z[-1] == '\r') z--;
      SetDoc(p_, z, true);
    }
    p_ = q;
  }
  void BlockComment() {
    const char* q = p_ + 2;
    bool doc = Peek(2) == '*' && Peek(3) != '/';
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
    if (!newLine_ && memchr(p_, '\n', (size_t)(q - p_))) newLine_ = true;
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
  void String() {
    const char* q = p_;
    bool closed = false;
    if (Peek() == '"' && Peek(2) == '"') {
      const char* r = q + 3;
      while (r < e_ && (kChars.c[(unsigned char)*r] & C_Space)) r++;
      if (r < e_ && *r == '\n') {  // a text block
        for (q = r; q < e_; q++) {
          if (*q == '\\' && q + 1 < e_) {
            q++;
          } else if (*q == '"' && q + 2 < e_ && q[1] == '"' && q[2] == '"') {
            q += 3, closed = true;
            break;
          }
        }
        if (q > e_) q = e_;
        if (!closed) o_.errors++;
        Add(T_String, p_, (uint32_t)(q - p_));
        p_ = q;
        return;
      }
    }
    q++;
    while (q < e_ && *q != '\n') {
      if (*q == '"') {
        q++, closed = true;
        break;
      }
      q += *q == '\\' && q + 1 < e_ && q[1] != '\n' ? 2 : 1;
    }
    if (!closed) o_.errors++;
    Add(T_String, p_, (uint32_t)(q - p_));
    p_ = q;
  }

  // ------------------------------------------------------------ the end: pair brackets
  int Indent(uint32_t pos) const {  // of the line whose first token is there
    const char *z = b_ + pos, *s = z;
    while (s > b_ && (s[-1] == ' ' || s[-1] == '\t')) s--;
    return (int)(z - s);
  }
  void Finalize() {
    std::vector<Token>& t = o_.toks;
    o_.count = (uint32_t)t.size();
    Token end;
    end.pos = At(e_);
    end.flags = TF_NewLine;
    t.insert(t.end(), 8, end);

    struct Open {
      uint32_t tok;
      uint8_t kind;
      int indent;
    };
    std::vector<Open> st;
    std::vector<uint32_t> braces;  // positions in st of the '{'
    auto popTo = [&](size_t n, uint32_t at) {  // everything above entry n has no partner
      while (st.size() > n) {
        t[st.back().tok].aux = at;
        t[st.back().tok].flags |= TF_Unmatched;
        st.pop_back();
      }
    };
    // When the braces do not balance, the indentation of the lines tells where one is missing or too many.
    const bool broken = brace_ != 0 || low_ < 0;
    int missing = std::max(brace_ - low_, 0), extra = std::max(-low_, 0);  // '}' that are not there / have no '{'
    int at = 0;  // the indentation of the line
    for (uint32_t i = 0; i < o_.count; i++) {
      Token& k = t[i];
      if (broken && k.flags & TF_NewLine) at = Indent(k.pos);
      switch (k.kind) {
        case T_Keyword:
          // these begin a member: a block that began on a line as far to the left is over
          if (missing > 0 && (k.flags & TF_NewLine) && (k.kw == K_public || k.kw == K_private || k.kw == K_protected))
            while (missing > 0 && !braces.empty() && st[braces.back()].indent >= at) popTo(braces.back(), i), braces.pop_back(), missing--;
          break;
        case T_LBrace:
          braces.push_back((uint32_t)st.size());
          st.push_back({i, k.kind, at});
          break;
        case T_LParen:
        case T_LBracket: st.push_back({i, k.kind, 0}); break;
        case T_RBrace: {
          if (broken && (k.flags & TF_NewLine) && !braces.empty()) {
            const int top = st[braces.back()].indent;
            if (extra > 0 && top < at) {
              extra--;
              k.aux = i, k.flags |= TF_Unmatched;
              break;
            }
            if (missing > 0 && top > at) {
              size_t n = braces.size();
              while (n && st[braces[n - 1]].indent > at) n--;
              if (n && st[braces[n - 1]].indent == at)
                while (braces.size() > n && missing > 0) popTo(braces.back(), i), braces.pop_back(), missing--;
            }
          }
          if (braces.empty()) {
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
          while (n > low && st[n - 1].kind != want && st[n - 1].kind != T_LBrace) n--;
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
      if (k.kind == T_RBrace && k.flags & TF_Unmatched) o_.extraClosers = true;
    }
    popTo(0, o_.count);
  }

  const char *b_, *p_, *e_;
  Interner& in_;
  const std::atomic<bool>* cancel_;
  Lexed& o_;
  uint32_t steps_ = 0;
  int brace_ = 0, low_ = 0;
  bool newLine_ = true;
  bool docPending_ = false, docLine_ = false;
  Span doc_;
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

}  // namespace lang::java
