// The C / C++ lexer (see lexer.h; how #if is handled is described in cpp.cpp).
#include "lexer.h"

#include <emmintrin.h>
#include <intrin.h>

namespace lang::cpp {

// ---------------------------------------------------------------- keywords
static const char* const kKw[] = {"",
#define X(n) #n,
                                  CPP_RESERVED(X) "",
                                  CPP_ONLY(X) "",
                                  CPP_NOISE(X) "",
                                  CPP_CONTEXTUAL(X)
#undef X
};
static_assert(K_Count < 256);

const char* KwText(uint8_t kw) { return kw < K_Count ? kKw[kw] : ""; }

bool IsPrimKw(uint8_t kw) {
  switch (kw) {
    case K_bool: case K_char: case K_char8_t: case K_char16_t: case K_char32_t: case K_double: case K_float: case K_int:
    case K_long: case K_short: case K_signed: case K_unsigned: case K_void: case K_wchar_t: case K___int8: case K___int16:
    case K___int32: case K___int64: case K___int128: case K___signed__: case K__Bool: case K__Complex: case K___w64:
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

Interner::Interner(Unit& u, size_t expected, bool c) : u_(u) {
  struct Word {
    uint32_t len, hash;
  };
  static const std::vector<Word> words = [] {
    std::vector<Word> w(K_Count);
    for (int k = 1; k < K_Count; k++) w[k].len = (uint32_t)strlen(kKw[k]), w[k].hash = HashOf(kKw[k], w[k].len);
    return w;
  }();
  size_t n = 1024;
  while (n < expected * 2) n *= 2;
  slots_.resize(n);
  for (int k = 1; k < K_Count; k++) {
    if (!words[k].len || (c && k > K_LastCommon && k < K_LastReserved)) continue;
    Slot& s = Find(kKw[k], words[k].len, words[k].hash);
    s.p = kKw[k], s.len = words[k].len, s.hash = words[k].hash, s.kw = (uint8_t)k;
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

Atom Interner::Ident(const char* p, uint32_t len, uint8_t& kw) {
  uint32_t hash = HashOf(p, len);
  Slot* s = &Find(p, len, hash);
  kw = s->kw;
  if (s->atom || IsReserved(kw)) return s->atom;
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
    for (int i = 0x80; i < 0x100; i++) c[i] = C_Start | C_Part;  // (UTF-8: any character beyond ASCII)
    c[' '] = c['\t'] = c['\v'] = c['\f'] = c['\r'] = C_Space;
  }
};
static constexpr CharTable kChars;

// ---------------------------------------------------------------- the lexer
namespace {

struct Group {  // an open #if
  uint32_t branch;    // first token of the current branch
  uint32_t branches;  // base in branches_
  int brace, paren;   // open brackets where the group begins
  int minBrace, minParen;
  uint8_t cond;        // the current branch: 0 false, 1 unknown, 2 true
  bool taken = false;  // a branch that is certainly true was seen
  bool cxx = false;    // it asks for __cplusplus
  bool prevStmt = false, prevComma = false, prevMacro = false, together = true, first = true, picked = false;
  uint32_t key = 0;  // the condition of the first branch, 0 when it is not simple
  bool keyValue = true;
};
struct Branch {
  uint32_t a, z;
  int brace, paren, minBrace, minParen;
  bool isFirst;  // the one behind the #if itself
};

class Lexer {
 public:
  Lexer(std::string_view t, Interner& in, const std::atomic<bool>* cancel, bool bodies, Dialect d, Lexed& o)
      : b_(t.data()), p_(t.data()), e_(t.data() + t.size()), in_(in), cancel_(cancel), bodies_(bodies), dialect_(d), o_(o) {}

  bool Run() {
    o_.toks.reserve((size_t)(e_ - b_) / 6 + 64);
    if (e_ - p_ >= 3 && !memcmp(p_, "\xEF\xBB\xBF", 3)) p_ += 3;
    while (p_ < e_) {
      if (kChars.c[(unsigned char)*p_] & C_Space) {
        p_++;
        continue;
      }
      if (Poll()) return false;
      One();
    }
    if (stop_) return false;
    while (!groups_.empty()) EndIf();
    if (dialect_ == Dialect::Header && signs_ == 0) AsC();
    o_.c |= dialect_ == Dialect::C;
    return Finalize();
  }

 private:
  bool Cancelled() const { return cancel_ && cancel_->load(std::memory_order_relaxed); }
  bool Poll() {
    if (++steps_ < 32768) return false;
    steps_ = 0;
    if (Cancelled()) stop_ = true, p_ = e_;
    return stop_;
  }
  uint32_t At(const char* p) const { return (uint32_t)(p - b_); }
  char Peek(size_t n = 1) const { return (size_t)(e_ - p_) > n ? p_[n] : '\0'; }

  void Add(uint8_t kind, const char* from, uint32_t len, uint32_t aux = 0, uint8_t kw = 0) {
    Token& t = sink_->emplace_back(Token{At(from), len, aux, kind, kw, newLine_ ? (uint8_t)TF_NewLine : (uint8_t)0});
    newLine_ = false;
    if (docPending_) {
      docPending_ = false;
      if (sink_ == &o_.toks && (docReal_ || nl_ <= 1)) {
        t.flags |= TF_Doc;
        o_.docs.push_back({t.pos, doc_});
      }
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
      case '\n': newLine_ = true, nl_++, p_++; return;
      case '/':
        if (Peek() == '/') return LineComment();
        if (Peek() == '*') return BlockComment();
        return Peek() == '=' ? Op(T_OpAssign, 2) : Op(T_Slash, 1);
      case '"': return String(p_);
      case '\'': return Char(p_);
      case '\\': {  // the line goes on
        const char* q = p_ + 1;
        while (q < e_ && (kChars.c[(unsigned char)*q] & C_Space)) q++;
        if (q < e_ && *q == '\n') {
          p_ = q + 1;
          return;
        }
        o_.errors++, p_++;
        return;
      }
      case '#':
        if (newLine_ && sink_ == &o_.toks) return Directive();
        return Op(T_Hash, Peek() == '#' ? 2 : 1);
      case '{': brace_++; return Op(T_LBrace, 1);
      case '}':
        if (--brace_ < minBrace_) minBrace_ = brace_;
        return Op(T_RBrace, 1);
      case '(': paren_++; return Op(T_LParen, 1);
      case '[': paren_++; return Op(T_LBracket, 1);
      case ')':
      case ']':
        if (--paren_ < minParen_) minParen_ = paren_;
        return Op(c == ')' ? T_RParen : T_RBracket, 1);
      case ';': return Op(T_Semi, 1);
      case ',': return Op(T_Comma, 1);
      case '.':
        if (Peek() == '.' && Peek(2) == '.') return Op(T_Ellipsis, 3);
        if (Peek() == '*') return Op(T_DotStar, 2);
        if (kChars.c[(unsigned char)Peek()] & C_Digit) return Number();
        return Op(T_Dot, 1);
      case ':':
        if (Peek() == ':') {
          signs_++;
          return Op(T_ColonColon, 2);
        }
        return Op(T_Colon, 1);
      case '?': return Op(T_Question, 1);
      case '=': return Peek() == '=' ? Op(T_EqEq, 2) : Op(T_Eq, 1);
      case '!': return Peek() == '=' ? Op(T_NotEq, 2) : Op(T_Bang, 1);
      case '~': return Op(T_Tilde, 1);
      case '<':
        if (Peek() == '<') return Peek(2) == '=' ? Op(T_OpAssign, 3) : Op(T_Shl, 2);
        if (Peek() == '=' && Peek(2) == '>') return Op(T_Spaceship, 3);
        return Peek() == '=' ? Op(T_Le, 2) : Op(T_Lt, 1);
      case '>': return Peek() == '=' ? Op(T_Ge, 2) : Op(T_Gt, 1);
      case '+':
        if (Peek() == '+') return Op(T_PlusPlus, 2);
        return Peek() == '=' ? Op(T_OpAssign, 2) : Op(T_Plus, 1);
      case '-':
        if (Peek() == '-') return Op(T_MinusMinus, 2);
        if (Peek() == '>') return Peek(2) == '*' ? Op(T_ArrowStar, 3) : Op(T_Arrow, 2);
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
    if (c && c != 0x1A) o_.errors++;
    p_++;
  }

  // ------------------------------------------------------------ words and numbers
  void Word() {
    const char *q = p_ + 1, *e = e_;
    while (q < e && (kChars.c[(unsigned char)*q] & C_Part)) q++;
    uint32_t len = (uint32_t)(q - p_);
    if (q < e && (*q == '"' || *q == '\'') && len <= 3) {  // u8"...", R"(...)", L'x'
      const char* f = p_;
      bool raw = f[len - 1] == 'R' && *q == '"';
      uint32_t n = len - (raw ? 1 : 0);
      if (n == 0 || (n == 1 && (*f == 'L' || *f == 'u' || *f == 'U')) || (n == 2 && f[0] == 'u' && f[1] == '8')) {
        if (raw) return RawString(q);
        if (n) return *q == '"' ? String(q) : Char(q);
      }
    }
    uint8_t kw;
    Atom a = in_.Ident(p_, len, kw);
    const char* from = p_;
    p_ = q;
    if (!IsReserved(kw)) {
      o_.idents++;
      return Add(T_Ident, from, len, a, kw);
    }
    if (kw > K_LastCommon) {
      uint8_t op = 0;
      switch (kw) {
        case K_and: op = T_AndAnd; break;
        case K_or: op = T_OrOr; break;
        case K_not: op = T_Bang; break;
        case K_not_eq: op = T_NotEq; break;
        case K_bitand: op = T_Amp; break;
        case K_bitor: op = T_Bar; break;
        case K_xor: op = T_Caret; break;
        case K_compl: op = T_Tilde; break;
        case K_and_eq: case K_or_eq: case K_xor_eq: op = T_OpAssign; break;
        case K_namespace: case K_template: case K_using: case K_virtual: case K_operator: case K_constexpr: case K_noexcept:
        case K_typename: case K_static_cast: case K_reinterpret_cast: case K_friend:
          signs_++;
          break;
        case K_class: case K_public: case K_private: case K_protected: cppWords_++; break;
      }
      if (op) return Add(op, from, len, 0, kw);
    }
    Add(T_Keyword, from, len, 0, kw);
  }

  void Number() {
    const char* q = p_;
    bool hex = *q == '0' && q + 1 < e_ && (q[1] | 32) == 'x';
    q++;
    while (q < e_) {
      char c = *q;
      if (kChars.c[(unsigned char)c] & C_Part) {
        q++;
        if (((c | 32) == (hex ? 'p' : 'e')) && q < e_ && (*q == '+' || *q == '-')) q++;
      } else if (c == '.') {
        if (q + 1 < e_ && q[1] == '.') break;  // (1...n)
        q++;
      } else if (c == '\'' && q + 1 < e_ && (kChars.c[(unsigned char)q[1]] & C_Part)) {
        q += 2;
      } else {
        break;
      }
    }
    Add(T_Number, p_, (uint32_t)(q - p_));
    p_ = q;
  }

  // ------------------------------------------------------------ comments
  static const char* EndOfComment(const char* q, const char* e) {  // behind the */, or nullptr
    const __m128i slash = _mm_set1_epi8('/'), star = _mm_set1_epi8('*');
    for (; e - q >= 17; q += 16) {
      __m128i a = _mm_loadu_si128((const __m128i*)q), b = _mm_loadu_si128((const __m128i*)(q + 1));
      int m = _mm_movemask_epi8(_mm_and_si128(_mm_cmpeq_epi8(a, star), _mm_cmpeq_epi8(b, slash)));
      if (m) {
        unsigned long at;
        _BitScanForward(&at, (unsigned long)m);
        return q + at + 2;
      }
    }
    for (; q + 1 < e; q++)
      if (*q == '*' && q[1] == '/') return q + 2;
    return nullptr;
  }
  const char* LineEnd(const char* q) const {
    const char* n = (const char*)memchr(q, '\n', (size_t)(e_ - q));
    return n ? n : e_;
  }
  // The end of the line at q, together with the lines it continues on.
  const char* LogicalEnd(const char* q) const {
    for (;;) {
      const char *z = LineEnd(q), *r = z;
      if (z == e_) return z;
      if (r > q && r[-1] == '\r') r--;
      if (r == q || r[-1] != '\\') return z;
      q = z + 1;
    }
  }
  void LineComment() {
    const char *q = LogicalEnd(p_), *z = q;
    if (z > p_ && z[-1] == '\r') z--;
    Comment(p_, z, (Peek(2) == '/' && Peek(3) != '/') || Peek(2) == '!', true, true);
    p_ = q;
  }
  void BlockComment() {
    const char* q = EndOfComment(p_ + 2, e_);
    if (!q) {
      o_.errors++;
      p_ = e_;
      return;
    }
    bool lines = memchr(p_, '\n', (size_t)(q - p_)) != nullptr;
    const char* r = q;
    while (r < e_ && (kChars.c[(unsigned char)*r] & C_Space)) r++;
    Comment(p_, q, (Peek(2) == '*' && Peek(3) != '/' && Peek(3) != '*') || Peek(2) == '!', false, r >= e_ || *r == '\n');
    if (lines && sink_ == &o_.toks) newLine_ = true;
    p_ = q;
  }
  // real: written as documentation (///, /**, //!, /*!). lastOnLine: nothing follows on its line.
  void Comment(const char* a, const char* z, bool real, bool line, bool lastOnLine) {
    Span s{At(a), (uint32_t)(z - a)};
    if (sink_ != &o_.toks) {
      if (!macroTrail_.len) macroTrail_ = s;
      return;
    }
    bool back = real && a + 3 < z && a[3] == '<';  // ///< documents what stands in front of it
    if ((!newLine_ && lastOnLine) || back) {
      if (o_.toks.empty()) return;
      Token& t = o_.toks.back();
      if (t.flags & TF_Trail) {
        Span& d = o_.trails.back().span;
        if (back) d.len = s.end() - d.pos;
      } else {
        t.flags |= TF_Trail;
        o_.trails.push_back({t.pos, s});
      }
      return;
    }
    if (docPending_) {
      if (docReal_ && !real) {  // keep the documentation
        nl_ = 0;
        return;
      }
      if (line && docLine_ && nl_ <= 1 && docReal_ == real) {  // the next line of the same comment
        doc_.len = s.end() - doc_.pos;
        nl_ = 0;
        return;
      }
    }
    docPending_ = true, docLine_ = line, docReal_ = real;
    doc_ = s;
    nl_ = 0;
  }

  // ------------------------------------------------------------ literals (from p_; q: at the quote)
  void Quoted(const char* q, char quote, uint8_t kind) {
    q++;
    bool closed = false;
    while (q < e_) {
      char c = *q;
      if (c == quote) {
        q++, closed = true;
        break;
      }
      if (c == '\n' || (c == '\r' && (q + 1 >= e_ || q[1] == '\n'))) break;
      if (c == '\\' && q + 1 < e_) {
        q++;
        if (*q == '\r' && q + 1 < e_ && q[1] == '\n') q++;
      }
      q++;
    }
    if (q > e_) q = e_;
    if (!closed) o_.errors++;
    else
      while (q < e_ && (kChars.c[(unsigned char)*q] & C_Part)) {  // "abc"s; but "a"MACRO"b" is common in C
        const char* r = q;
        while (r < e_ && (kChars.c[(unsigned char)*r] & C_Part)) r++;
        if (*q == '_' || r - q <= 3) q = r;
        break;
      }
    Add(kind, p_, (uint32_t)(q - p_));
    p_ = q;
  }
  void String(const char* q) { Quoted(q, '"', T_String); }
  void Char(const char* q) { Quoted(q, '\'', T_Char); }
  void RawString(const char* q) {  // R"delim( ... )delim"
    const char* d = ++q;
    while (q < e_ && *q != '(' && *q != '\n' && *q != '"' && q - d <= 16) q++;
    size_t n = (size_t)(q - d);
    bool closed = false;
    if (q < e_ && *q == '(') {
      const char* r = q;
      while ((r = (const char*)memchr(r, ')', (size_t)(e_ - r)))) {
        if ((size_t)(e_ - r) >= n + 2 && r[n + 1] == '"' && !memcmp(r + 1, d, n)) {
          q = r + n + 2, closed = true;
          break;
        }
        r++;
      }
      if (!closed) q = e_;
    }
    if (!closed) o_.errors++;
    else
      while (q < e_ && (kChars.c[(unsigned char)*q] & C_Part)) q++;
    Add(T_String, p_, (uint32_t)(q - p_));
    p_ = q;
  }

  // ------------------------------------------------------------ directives
  static std::string_view DirectiveWord(const char*& q, const char* z) {
    while (q < z && (kChars.c[(unsigned char)*q] & C_Space)) q++;
    const char* s = q;
    while (q < z && (kChars.c[(unsigned char)*q] & C_Part)) q++;
    return {s, (size_t)(q - s)};
  }
  // The tokens from p_ to the end of the directive go to `extra`.
  void LexLine() {
    auto* sink = sink_;
    int brace = brace_, paren = paren_, minB = minBrace_, minP = minParen_;
    uint32_t errors = o_.errors, signs = signs_, words = cppWords_;
    bool doc = docPending_;
    docPending_ = false;
    sink_ = &o_.extra;
    macroTrail_ = {};
    newLine_ = false;
    while (p_ < e_ && *p_ != '\n') {
      if (kChars.c[(unsigned char)*p_] & C_Space) p_++;
      else One();
      if (Poll()) break;
    }
    sink_ = sink;
    brace_ = brace, paren_ = paren, minBrace_ = minB, minParen_ = minP;
    o_.errors = errors, signs_ = signs, cppWords_ = words;
    docPending_ = doc;
    newLine_ = true;
  }
  // The identifiers behind `base` in `extra` are uses; the tokens go away.
  void Loose(size_t base) {
    if (bodies_)
      for (size_t i = base; i < o_.extra.size(); i++)
        if (o_.extra[i].kind == T_Ident && o_.extra[i].kw != K_defined && o_.extra[i].kw != K___has_include) o_.loose.push_back(o_.extra[i]);
    o_.extra.resize(base);
  }

  // Set by the resource and the interface compiler only.
  static bool OtherCompiler(const Token& t) { return t.kw == K___midl || t.kw == K_RC_INVOKED; }

  void Directive() {
    const char *start = p_, *z = LineEnd(p_), *q = p_ + 1;
    std::string_view w = DirectiveWord(q, z);
    if (w == "define") return DefineMacro(start, q);
    p_ = q;
    if (w == "include" || w == "import" || w == "include_next") return IncludeFile(start);
    if (w == "if" || w == "ifdef" || w == "ifndef") {
      Group g;
      g.branch = (uint32_t)o_.toks.size();
      g.branches = (uint32_t)branches_.size();
      g.brace = brace_, g.paren = paren_;
      g.minBrace = minBrace_, g.minParen = minParen_;  // of the outer branch, until the end
      minBrace_ = brace_, minParen_ = paren_;
      const Token last = o_.toks.empty() ? Token() : o_.toks.back();
      uint8_t k = last.kind;
      g.prevStmt = k == T_End || k == T_Semi || k == T_LBrace || k == T_RBrace || k == T_Colon ||
                   (k == T_Keyword && (last.kw == K_else || last.kw == K_do));
      g.prevMacro = k == T_RParen || k == T_Ident || k == T_Gt || k == T_RBracket;
      g.prevComma = k == T_Comma || k == T_LBrace || k == T_LParen || k == T_LBracket;
      size_t base = o_.extra.size();
      LexLine();
      for (size_t i = base; i < o_.extra.size(); i++) g.cxx |= o_.extra[i].kw == K___cplusplus;
      Key(g, base, w);
      if (w == "if") g.cond = Eval(base);
      else {
        bool cxx = base < o_.extra.size() && o_.extra[base].kw == K___cplusplus;
        bool other = base < o_.extra.size() && OtherCompiler(o_.extra[base]);
        g.cond = !cxx && !other ? 1 : (cxx && dialect_ != Dialect::C) == (w == "ifdef") ? 2 : 0;
      }
      Loose(base);
      if (g.cond == 2) g.taken = true;
      groups_.push_back(g);
      if (!g.cond) SkipBranch(g.cxx);
      return;
    }
    if (w == "elif" || w == "else" || w == "elifdef" || w == "elifndef") {
      size_t base = o_.extra.size();
      LexLine();
      if (groups_.empty()) {
        o_.errors++;
        return Loose(base);
      }
      EndBranch();
      Group& g = groups_.back();
      g.cond = g.taken ? 0 : w == "else" ? 2 : w == "elif" ? Eval(base) : 1;
      Loose(base);
      if (g.cond == 2) g.taken = true;
      if (!g.cond) SkipBranch(g.cxx);
      return;
    }
    if (w == "endif") {
      if (groups_.empty()) o_.errors++;
      else EndIf();
      p_ = LogicalEnd(p_);
      return;
    }
    if (w == "undef" || w == "pragma" || w == "ident") {
      size_t base = o_.extra.size();
      LexLine();
      if (w == "undef") Loose(base);
      else o_.extra.resize(base);
      return;
    }
    // #error, #line, # alone: text; a comment that begins there can go on for lines
    for (;;) {
      z = LogicalEnd(p_);
      const char* c = p_;
      while (c + 1 < z && !(*c == '/' && (c[1] == '*' || c[1] == '/'))) c++;
      if (c + 1 >= z || c[1] == '/') break;
      c = EndOfComment(c + 2, e_);
      if (!c) {
        z = e_;
        break;
      }
      p_ = c;
    }
    p_ = z;
  }

  void DefineMacro(const char* start, const char* q) {
    const char* z = LineEnd(q);
    std::string_view w = DirectiveWord(q, z);
    Define d;
    if (docPending_ && (docReal_ || nl_ <= 1)) d.doc = doc_;
    docPending_ = false;
    size_t base = o_.extra.size();
    p_ = q;
    bool ok = !w.empty() && !(kChars.c[(unsigned char)w[0]] & C_Digit);
    if (ok) {
      uint8_t kw;
      d.name.pos = At(w.data()), d.name.len = (uint32_t)w.size(), d.name.kind = T_Ident;
      d.name.aux = in_.Ident(w.data(), (uint32_t)w.size(), kw);
      if (!d.name.aux) d.name.aux = in_.Str(w);
      o_.idents++;
    } else {
      o_.errors++;
    }
    d.function = p_ < e_ && *p_ == '(';
    LexLine();
    std::vector<Token>& x = o_.extra;
    uint32_t n = (uint32_t)x.size(), k = (uint32_t)base;
    const char* end = p_;
    while (end > start && (kChars.c[(unsigned char)end[-1]] & C_Space)) end--;
    if (d.function) {
      uint32_t w2 = k;
      k++;
      while (k < n && x[k].kind != T_RParen) {
        if (x[k].kind == T_Ident) x[w2++] = x[k];
        if (x[k].kind == T_Ellipsis) d.rest = true;
        k++;
      }
      if (k < n) k++;
      d.params = (uint32_t)base, d.nparams = w2 - (uint32_t)base;
    }
    d.body = k, d.nbody = n - k;
    if (k < n) d.text = {x[k].pos, std::max(std::min(x[n - 1].end(), At(end)), x[k].pos) - x[k].pos};
    if (!bodies_) d.nbody = 0, x.resize(base + d.nparams);
    d.span = {At(start), (uint32_t)(std::max(end, w.data() + w.size()) - start)};
    if (d.doc.empty()) d.doc = macroTrail_;
    if (ok) o_.defines.push_back(d);
    else x.resize(base);
  }

  void IncludeFile(const char* start) {
    const char* z = LineEnd(p_);
    while (p_ < z && (kChars.c[(unsigned char)*p_] & C_Space)) p_++;
    Include inc;
    const char* q = p_;
    if (p_ < z && (*p_ == '<' || *p_ == '"')) {
      char close = *p_ == '<' ? '>' : '"';
      inc.system = *p_ == '<';
      q = (const char*)memchr(p_ + 1, close, (size_t)(z - p_ - 1));
      if (!q) {
        o_.errors++;
        q = z;
        while (q > p_ + 1 && (kChars.c[(unsigned char)q[-1]] & C_Space)) q--;
      } else {
        q++;
      }
      inc.spec = {At(p_), (uint32_t)(q - p_)};
    } else {
      size_t base = o_.extra.size();
      LexLine();
      for (size_t i = base; i < o_.extra.size() && !inc.macro.len; i++)
        if (o_.extra[i].kind == T_Ident) inc.macro = o_.extra[i], inc.spec = {inc.macro.pos, inc.macro.len};
      o_.extra.resize(base);
      if (!inc.spec.len) {
        o_.errors++;
        return;
      }
      q = b_ + inc.spec.end();
    }
    inc.span = {At(start), (uint32_t)(q - start)};
    if (inc.spec.len > 2 || inc.macro.len) o_.includes.push_back(inc);
    docPending_ = false;
    if (inc.macro.len) return;
    p_ = q;
    size_t base = o_.extra.size();
    LexLine();  // (a comment behind it)
    o_.extra.resize(base);
  }

  // The text of a branch that is certainly not compiled (#if 0) is no code: jump to the directive that ends it.
  // `macros`: it is the one of the other language of the two, for which a header may be read as well. Its #defines count.
  void SkipBranch(bool macros) {
    int depth = 0;
    const char* q = p_;
    docPending_ = false;
    while (q < e_) {
      if (Poll()) return;
      if (*q == '\n') q++;
      const char* line = q;
      while (q < e_ && (kChars.c[(unsigned char)*q] & C_Space)) q++;
      if (q < e_ && *q == '#') {
        const char *r = q + 1, *z = LineEnd(q);
        std::string_view w = DirectiveWord(r, z);
        if (macros && w == "define") {
          p_ = q;
          DefineMacro(q, r);
          q = p_;
          continue;
        }
        if (w == "if" || w == "ifdef" || w == "ifndef") depth++;
        else if (w == "endif" && depth) depth--;
        else if (!depth && (w == "endif" || w == "else" || w.substr(0, 4) == "elif")) {
          p_ = line;
          newLine_ = true;
          return;
        }
      }
      q = LineEnd(q);
    }
    p_ = e_;
  }

  // A condition that asks for one thing: the same one written elsewhere has the same answer.
  void Key(Group& g, size_t base, std::string_view w) {
    size_t n = o_.extra.size();
    bool v = w != "ifndef";
    while (base < n && o_.extra[base].kind == T_Bang) base++, v = !v;
    if (base < n && o_.extra[base].kw == K_defined) base++;
    uint32_t h = 2166136261u;
    bool logic = false;
    for (size_t i = base; i < n; i++) {
      const Token& t = o_.extra[i];
      if (t.kind == T_LParen || t.kind == T_RParen) continue;
      logic |= t.kind == T_AndAnd || t.kind == T_OrOr;
      h = (h ^ t.kind) * 16777619u;
      for (uint32_t k = 0; k < t.len && k < 64; k++) h = (h ^ (unsigned char)b_[t.pos + k]) * 16777619u;
    }
    if (logic && !v) return;  // (!a && b)
    g.key = h | 1, g.keyValue = v;
  }
  // What was chosen for this condition before: 1 its first branch, 0 another one, -1 nothing yet.
  int Known(const Group& g) const {
    if (!g.key) return -1;
    auto it = chosen_.find(g.key);
    return it == chosen_.end() ? -1 : it->second == g.keyValue;
  }

  bool Capitals(const Token& t) const {
    for (uint32_t i = 0; i < t.len; i++)
      if (b_[t.pos + i] >= 'a' && b_[t.pos + i] <= 'z') return false;
    return true;
  }

  void EndBranch() {
    Group& g = groups_.back();
    uint32_t a = g.branch, z = (uint32_t)o_.toks.size();
    if (g.cond && a < z) {
      bool ok = brace_ == g.brace && paren_ == g.paren && minBrace_ >= g.brace && minParen_ >= g.paren;
      if (ok) {
        const Token &f = o_.toks[a], &l = o_.toks[z - 1];
        bool starts = false;
        switch (f.kind) {
          case T_Ident: case T_LBrace: case T_LParen: case T_LBracket: case T_Tilde: case T_Star: case T_PlusPlus:
          case T_MinusMinus: case T_ColonColon: case T_Number: case T_String: case T_Char: case T_Dot: case T_Semi: case T_Amp:
          case T_Minus:
            starts = true;
            break;
          case T_Keyword: starts = f.kw != K_noexcept && f.kw != K_else && f.kw != K_catch && f.kw != K___except && f.kw != K___finally; break;
        }
        bool stmt = g.prevStmt || (g.prevMacro && z - a >= 3 && (f.kind == T_Ident || f.kind == T_Keyword));
        size_t last = z - 1;  // _STD_END and the like, on lines of their own at the end
        while (last > a && o_.toks[last].kind == T_Ident && (o_.toks[last].flags & TF_NewLine) && Capitals(o_.toks[last])) last--;
        const uint8_t e = o_.toks[last].kind;
        bool ends = ((e == T_Semi || e == T_RBrace) && stmt) || (l.kind == T_Comma && g.prevComma) || (l.kind == T_Colon && g.prevStmt);
        ok = starts && ends;
      }
      if (!ok) g.together = false;
      branches_.push_back({a, z, brace_, paren_, minBrace_, minParen_, g.first});
    }
    g.first = false;
    brace_ = minBrace_ = g.brace, paren_ = minParen_ = g.paren;
    g.branch = z;
  }

  void EndIf() {
    EndBranch();
    Group g = groups_.back();
    groups_.pop_back();
    minBrace_ = g.minBrace, minParen_ = g.minParen;
    size_t n = branches_.size() - g.branches;
    auto keep = [&](size_t pick) {
      for (size_t i = g.branches; i < branches_.size(); i++) {
        const Branch& b = branches_[i];
        if (i != pick) {
          drops_.push_back({b.a, b.z});
          continue;
        }
        brace_ = b.brace, paren_ = b.paren;
        minBrace_ = std::min(minBrace_, b.minBrace), minParen_ = std::min(minParen_, b.minParen);
      }
    };
    if (n == 1) {
      const Branch& b = branches_[g.branches];
      bool balanced = b.brace == g.brace && b.minBrace >= g.brace && b.paren == g.paren && b.minParen >= g.paren;
      if (balanced || g.taken) {
        keep(g.branches);
      } else {
        // "#ifdef A / namespace a { / #endif ... #ifndef A / } / #endif": go by what the same condition was before
        int known = Known(g);
        if (known < 0 && g.key) chosen_[g.key] = b.isFirst ? g.keyValue : !g.keyValue;
        keep(known >= 0 && (known == 1) != b.isFirst ? (size_t)-1 : g.branches);
      }
    } else if (n > 1) {
      o_.groups++;
      if (!g.together) {
        o_.fallbacks++;
        size_t pick = g.branches;
        int known = Known(g);
        if (known == 0 && branches_[pick].isFirst) pick++;
        else if (known < 0) {  // the first, unless another is all of the code: #if !HAS_X / one line that says so / #else ...
          for (size_t i = pick + 1; i < branches_.size(); i++) {
            uint32_t len = branches_[i].z - branches_[i].a;
            if (len >= 64 && len / 4 > branches_[pick].z - branches_[pick].a) pick = i;
          }
        }
        if (known < 0 && g.key) chosen_[g.key] = branches_[pick].isFirst ? g.keyValue : !g.keyValue;
        keep(pick);
      }
    }
    branches_.resize(g.branches);
  }

  // ------------------------------------------------------------ #if conditions, on the tokens in `extra`
  struct Val {
    bool known = false;
    int64_t v = 0;
  };
  uint8_t Eval(size_t base) {
    size_t i = base;
    Val v = EvalBin(i, 0, 0);
    return !v.known ? 1 : v.v ? 2 : 0;
  }
  static int EvalPrec(uint8_t k) {
    switch (k) {
      case T_OrOr: return 1;
      case T_AndAnd: return 2;
      case T_Bar: case T_Caret: case T_Amp: return 3;
      case T_EqEq: case T_NotEq: return 4;
      case T_Lt: case T_Gt: case T_Le: case T_Ge: return 5;
      case T_Plus: case T_Minus: return 6;
      case T_Star: case T_Slash: case T_Percent: return 7;
    }
    return 0;
  }
  Val EvalBin(size_t& i, int min, int depth) {
    const std::vector<Token>& x = o_.extra;
    Val l = EvalUnary(i, depth);
    while (i < x.size()) {
      uint8_t k = x[i].kind;
      int p = EvalPrec(k);
      if (!p || p <= min) return l;
      i++;
      Val r = EvalBin(i, p, depth + 1);
      if (k == T_OrOr) {
        if ((l.known && l.v) || (r.known && r.v)) l = {true, 1};
        else l = {l.known && r.known, 0};
      } else if (k == T_AndAnd) {
        if ((l.known && !l.v) || (r.known && !r.v)) l = {true, 0};
        else l = {l.known && r.known, 1};
      } else if (!l.known || !r.known) {
        l = {};
      } else {
        switch (k) {
          case T_EqEq: l.v = l.v == r.v; break;
          case T_NotEq: l.v = l.v != r.v; break;
          case T_Lt: l.v = l.v < r.v; break;
          case T_Gt: l.v = l.v > r.v; break;
          case T_Le: l.v = l.v <= r.v; break;
          case T_Ge: l.v = l.v >= r.v; break;
          default: l = {};
        }
      }
    }
    return l;
  }
  Val EvalUnary(size_t& i, int depth) {
    const std::vector<Token>& x = o_.extra;
    bool neg = false, bang = false;
    while (i < x.size() && x[i].kind == T_Bang) neg = !neg, bang = true, i++;
    if (i >= x.size()) return {};
    const Token& t = x[i++];
    Val v;
    if (depth > 64) return i = x.size(), v;
    if (t.kind == T_LParen) {
      v = EvalBin(i, 0, depth + 1);
      while (i < x.size() && x[i].kind != T_RParen) i++, v = {};
      i++;
    } else if (t.kind == T_Number) {
      int64_t n = 0;
      bool dec = t.len < 12;
      for (uint32_t k = 0; k < t.len && dec; k++) {
        char c = b_[t.pos + k];
        if (c >= '0' && c <= '9') n = n * 10 + (c - '0');
        else if (k && ((c | 32) == 'l' || (c | 32) == 'u')) continue;
        else dec = false;
      }
      if (dec && !(t.len > 1 && b_[t.pos] == '0')) v = {true, n};
    } else if (t.kind == T_Keyword && (t.kw == K_true || t.kw == K_false)) {
      v = {true, t.kw == K_true};
    } else if (t.kw == K_defined) {
      bool paren = i < x.size() && x[i].kind == T_LParen;
      if (paren) i++;
      if (i < x.size() && x[i].kw == K___cplusplus) v = {true, dialect_ != Dialect::C};
      if (i < x.size() && OtherCompiler(x[i])) v = {true, 0};
      if (i < x.size()) i++;
      if (paren && i < x.size() && x[i].kind == T_RParen) i++;
    } else if (t.kw == K___cplusplus) {
      v = {true, dialect_ == Dialect::C ? 0 : 202302};
    } else if (t.kind == T_Ident || t.kind == T_Keyword) {  // a macro, perhaps with arguments
      if (i < x.size() && x[i].kind == T_LParen) {
        int n = 0;
        do {
          if (x[i].kind == T_LParen) n++;
          if (x[i].kind == T_RParen) n--;
          i++;
        } while (i < x.size() && n);
      }
    }
    if (bang && v.known) v.v = (v.v != 0) != neg;
    return v;
  }

  // ------------------------------------------------------------ the end
  // A header without a word of C++ in it, but with some that C uses as names ("int class;", "void* this").
  void AsC() {
    o_.c = true;
    if (cppWords_) {  // "class X" / "public:" is C++ after all
      for (size_t i = 0; i + 1 < o_.toks.size(); i++) {
        const Token &t = o_.toks[i], &n = o_.toks[i + 1];
        if ((t.kw == K_class && n.kind == T_Ident) || ((t.kw == K_public || t.kw == K_private || t.kw == K_protected) && n.kind == T_Colon)) {
          o_.c = false;
          return;
        }
      }
    }
    for (Token& t : o_.toks)
      if (t.kw > K_LastCommon && t.kw < K_LastReserved) {
        t.kind = T_Ident, t.kw = 0;
        t.aux = in_.Str({b_ + t.pos, t.len});
        o_.idents++;
      }
  }

  bool Finalize() {
    std::vector<Token>& t = o_.toks;
    if (!drops_.empty()) {
      std::sort(drops_.begin(), drops_.end());
      size_t w = drops_[0].first, r = w;
      for (auto& [a, z] : drops_) {
        if (z <= r) continue;
        while (r < a) t[w++] = t[r++];
        if (bodies_)
          for (size_t i = r; i < z; i++)
            if (t[i].kind == T_Ident) o_.loose.push_back(t[i]);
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
    if (!Pair(false)) {
      if (Cancelled()) return false;
      for (uint32_t i = 0; i < o_.count; i++)
        if (t[i].kind >= T_LBrace && t[i].kind <= T_RBracket) t[i].aux = 0, t[i].flags &= ~TF_Unmatched;
      Pair(true);
    }
    return !Cancelled();
  }

  // The column of the first character on the line of token i.
  uint32_t Indent(uint32_t i) const {
    const char *q = b_ + o_.toks[i].pos, *s = q;
    while (s > b_ && s[-1] != '\n' && q - s < 400) s--;
    uint32_t col = 0;
    for (; s < q; s++) {
      if (*s == '\t') col += 4;
      else if (*s == ' ') col++;
      else break;
    }
    return col;
  }

  // Pairs the brackets. False: the braces do not come out even. Then again with `indent`, which goes by how the code is
  // indented: a brace that is missing (or one too many) in a function does not take the rest of the file with it.
  bool Pair(bool indent) {
    std::vector<Token>& t = o_.toks;
    struct Open {
      uint32_t tok, col;
      uint8_t kind;
      bool fn;
    };
    std::vector<Open> st;
    std::vector<uint32_t> braces;  // positions in st of the '{'
    std::vector<uint32_t> fns;     // which of them (positions in braces) open the body of a function
    bool even = true;
    auto popTo = [&](size_t n, uint32_t at) {  // everything above entry n has no partner
      while (st.size() > n) {
        t[st.back().tok].aux = at;
        t[st.back().tok].flags |= TF_Unmatched;
        if (st.back().kind == T_LBrace) even = false;
        st.pop_back();
      }
    };
    for (uint32_t i = 0; i < o_.count; i++) {
      Token& k = t[i];
      switch (k.kind) {
        case T_LBrace: {
          Open o{i, 0, T_LBrace, false};
          if (indent) {
            o.col = Indent(i);
            const Token& p = i ? t[i - 1] : k;
            o.fn = p.kind == T_RParen || (p.kind == T_Keyword && (p.kw == K_const || p.kw == K_noexcept || p.kw == K_try)) ||
                   (p.kind == T_Ident && (p.kw == K_override || p.kw == K_final));
            // a function that begins at the column of an open one: the end of that one is missing
            while (!fns.empty() && (fns.back() >= braces.size() || !st[braces[fns.back()]].fn)) fns.pop_back();
            size_t f = fns.empty() ? braces.size() : fns[0];
            if (o.fn && f < braces.size() && st[braces[f]].col >= o.col && !(t[st[braces[f]].tok].pos > k.pos)) {
              uint32_t s = i;
              while (i - s < 400 && s > st[braces[f]].tok + 1 && t[s - 1].kind != T_Semi && t[s - 1].kind != T_RBrace && t[s - 1].kind != T_LBrace) s--;
              if (s < i && Indent(s) <= o.col && t[s].kind != T_LParen && t[s].kind != T_LBracket) {
                uint32_t keep = braces[f];
                popTo(keep, s);
                braces.resize(f);
                fns.clear();
              }
            }
            if (o.fn) fns.push_back((uint32_t)braces.size());
          }
          braces.push_back((uint32_t)st.size());
          st.push_back(o);
          break;
        }
        case T_LParen:
        case T_LBracket: st.push_back({i, 0, k.kind, false}); break;
        case T_RBrace: {
          if (braces.empty()) {
            k.aux = i, k.flags |= TF_Unmatched;
            even = false;
            break;
          }
          if (indent && (k.flags & TF_NewLine)) {
            uint32_t col = Indent(i);
            size_t f = braces.size() - 1;
            if (st[braces[f]].col > col) {
              for (int n = 0; f && n < 64 && st[braces[f]].col > col; n++) f--;
              if (st[braces[f]].col == col) {
                popTo(braces[f] + 1, i);
                braces.resize(f + 1);
              }
            } else if (st[braces[f]].col < col && !st[braces[f]].fn) {
              k.aux = i, k.flags |= TF_Unmatched;
              break;
            }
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
        default:
          if (!(i & 0xFFFF) && Cancelled()) return true;
      }
    }
    popTo(0, o_.count);
    return even;
  }

  const char *b_, *p_, *e_;
  Interner& in_;
  const std::atomic<bool>* cancel_;
  bool bodies_;
  Dialect dialect_;
  Lexed& o_;
  std::vector<Token>* sink_ = &o_.toks;
  uint32_t steps_ = 0, signs_ = 0, cppWords_ = 0;
  bool newLine_ = true, stop_ = false;
  bool docPending_ = false, docLine_ = false, docReal_ = false;
  uint32_t nl_ = 0;  // line ends since the comment
  Span doc_, macroTrail_;
  int brace_ = 0, paren_ = 0, minBrace_ = 0, minParen_ = 0;
  std::vector<Group> groups_;
  std::vector<Branch> branches_;
  std::vector<std::pair<uint32_t, uint32_t>> drops_;
  std::unordered_map<uint32_t, bool> chosen_;
};

}  // namespace

bool Lex(std::string_view text, Unit& u, Interner& in, const std::atomic<bool>* cancel, bool bodies, Dialect d, Lexed& out) {
  Lexer lx(text, in, cancel, bodies, d, out);
  if (!lx.Run()) return false;
  // Everything interned so far is an identifier of the code, and the atoms came in ascending order.
  u.idents.reserve(u.atoms.size());
  for (Atom a = 1; a < u.atoms.size(); a++) u.idents.push_back(a);
  return true;
}

}  // namespace lang::cpp
