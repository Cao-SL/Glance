// The Go lexer (see lexer.h).
#include "lexer.h"

namespace lang::go {

static const char* const kKw[] = {"break", "case", "chan", "const", "continue", "default", "defer", "else", "fallthrough",
                                  "for", "func", "go", "goto", "if", "import", "interface", "map", "package", "range",
                                  "return", "select", "struct", "switch", "type", "var"};

// ---------------------------------------------------------------- interning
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
uint32_t Interner::HashOf(const char* p, size_t n) {  // reads whole words, never beyond p + n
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
  for (uint8_t k = 0; k < std::size(kKw); k++) {
    const uint32_t len = (uint32_t)strlen(kKw[k]), hash = HashOf(kKw[k], len);
    Slot& s = Find(kKw[k], len, hash);
    s.p = kKw[k], s.len = len, s.hash = hash, s.kw = (uint8_t)(K_break + k);
    used_++;
  }
}

inline Interner::Slot& Interner::Find(const char* p, uint32_t len, uint32_t hash) {
  hash_ = hash;
  const size_t mask = slots_.size() - 1;
  for (size_t i = hash & mask;; i = (i + 1) & mask) {
    Slot& s = slots_[i];
    if (!s.p || (s.hash == hash && s.len == len && SameText(s.p, p, len))) return s;
  }
}

Atom Interner::Add(Slot& s, const char* p, uint32_t len) {
  const Atom a = (Atom)u_.atoms.size();
  u_.atoms.emplace_back(p, len);
  s.p = p, s.len = len, s.hash = hash_, s.atom = a;
  if (++used_ * 2 > slots_.size()) {
    std::vector<Slot> old(slots_.size() * 2);
    old.swap(slots_);
    for (const Slot& o : old)
      if (o.p) Find(o.p, o.len, o.hash) = o;
  }
  return a;
}

Atom Interner::Str(std::string_view t) {
  if (t.empty()) return 0;
  Slot& s = Find(t.data(), (uint32_t)t.size(), HashOf(t.data(), t.size()));
  if (s.atom) return s.atom;
  if (s.kw) {  // (its slot is taken)
    for (Atom a = 1; a < u_.atoms.size(); a++)
      if (u_.atoms[a] == t) return a;
    u_.atoms.emplace_back(t);
    return (Atom)u_.atoms.size() - 1;
  }
  return Add(s, own_.emplace_back(t).data(), (uint32_t)t.size());
}

// ---------------------------------------------------------------- characters
namespace {
enum : uint8_t { C_Start = 1, C_Part = 2, C_Digit = 4, C_Space = 8 };
struct CharTable {
  uint8_t c[256] = {};
  constexpr CharTable() {
    for (int i = 'a'; i <= 'z'; i++) c[i] = c[i - 32] = C_Start | C_Part;
    for (int i = '0'; i <= '9'; i++) c[i] = C_Digit | C_Part;
    for (int i = 0x80; i < 256; i++) c[i] = C_Start | C_Part;
    c['_'] = C_Start | C_Part;
    c[' '] = c['\t'] = c['\r'] = C_Space;
  }
};
constexpr CharTable kChars;
inline uint8_t Cls(char c) { return kChars.c[(unsigned char)c]; }

// Beyond ASCII every character is taken for a letter but these: punctuation, spaces, symbols.
bool WideLetter(const char* p, const char* end, uint32_t& len) {
  const unsigned char c = (unsigned char)*p;
  const int n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
  if (n == 1 || end - p < n) return len = 1, false;
  uint32_t v = c & (0xFF >> (n + 1));
  for (int i = 1; i < n; i++) {
    if (((unsigned char)p[i] & 0xC0) != 0x80) return len = (uint32_t)i, false;
    v = v << 6 | ((unsigned char)p[i] & 0x3F);
  }
  len = (uint32_t)n;
  if ((v < 0xC0 && v != 0xAA && v != 0xB5 && v != 0xBA) || v == 0xD7 || v == 0xF7) return false;
  if ((v >= 0x2000 && v <= 0x2070) || (v >= 0x20A0 && v <= 0x20CF) || (v >= 0x2190 && v <= 0x2BFF) || (v >= 0x3000 && v <= 0x3004) ||
      (v >= 0x3008 && v <= 0x3020) || v == 0xFEFF || v == 0xFFFD || (v >= 0xFF01 && v <= 0xFF0F) || (v >= 0xFF1A && v <= 0xFF20) ||
      (v >= 0x1F000 && v <= 0x1FAFF))
    return false;
  return true;
}

class Lexer {
 public:
  Lexer(std::string_view t, bool bodies, Interner& in, const std::atomic<bool>* cancel, Lexed& o)
      : b_(t.data()), p_(t.data()), e_(t.data() + t.size()), bodies_(bodies), in_(in), cancel_(cancel), o_(o) {}

  bool Run() {
    o_.toks.reserve((size_t)(e_ - b_) / (bodies_ ? 4 : 12) + 32);
    if (e_ - p_ >= 3 && !memcmp(p_, "\xEF\xBB\xBF", 3)) p_ += 3;
    while (p_ < e_) {
      if (*p_ == '{' && last_ != K_struct && last_ != K_interface) {
        if (!(bodies_ ? Body<true>() : Body<false>())) return false;
        continue;
      }
      One<true>();
      if (++steps_ % 32768 == 0 && Stop()) return false;
    }
    if (semi_) Semi(e_);
    Finalize();
    return !cancelled_;
  }

 private:
  bool Stop() { return cancelled_ || (cancel_ && (cancelled_ = cancel_->load(std::memory_order_relaxed))); }
  uint32_t At(const char* p) const { return (uint32_t)(p - b_); }
  char Peek(size_t n = 1) const { return (size_t)(e_ - p_) > n ? p_[n] : '\0'; }

  void Add(uint8_t kind, const char* from, uint32_t len, uint32_t aux = 0) {
    Token& t = o_.toks.emplace_back(Token{At(from), len, aux, kind, newLine_ ? (uint8_t)TF_NewLine : (uint8_t)0});
    newLine_ = false, last_ = kind;
    if (doc_.len) {
      // it belongs to what stands on the line below its last one, or behind it on the same line
      if (docLines_ <= 1) t.flags |= TF_Doc, o_.docs.push_back({t.pos, doc_});
      doc_.len = 0;
    }
  }
  void Semi(const char* at) {
    semi_ = false;
    doc_.len = 0;
    Add(T_Semi, at, 0);
  }
  template <bool Emit>
  void Op(uint8_t kind, uint32_t len) {
    if constexpr (Emit) Add(kind, p_, len), semi_ = kind == T_RParen || kind == T_RBracket || kind == T_RBrace || kind == T_Inc || kind == T_Dec;
    p_ += len;
  }
  template <bool Emit>
  void NewLine() {
    if constexpr (Emit) {
      if (semi_) Semi(p_);
      newLine_ = true, docLines_++;
    }
    p_++;
  }

  // From a '{' to its '}', both given as tokens. Emit: with what is between them. Everything here is decided the same
  // way in both cases, so that the declarations behind are the same ones.
  template <bool Emit>
  bool Body() {
    Add(T_LBrace, p_, 1);
    const uint32_t open = (uint32_t)o_.toks.size() - 1, errors = o_.errors;
    const char* start = p_;
    semi_ = false;
    p_++;
    int depth = 1;
    // where the declarations of the file may go on when the closing brace is missing: the first line that begins with a
    // keyword for them. Decided when a method or named function begins, which cannot be inside another.
    const char* resume = nullptr;
    size_t resumeTok = 0, resumeDocs = 0;
    uint32_t resumeIdents = 0;
    while (p_ < e_) {
      const char c = *p_;
      if (c == '\n') {
        NewLine<Emit>();
        if (p_ >= e_) break;
        const char d = *p_;
        if (d == 'f' || d == 't' || d == 'v' || d == 'c' || d == 'i') {
          const std::string_view rest(p_, (size_t)(e_ - p_));
          const bool fn = d == 'f' && FuncDecl(rest);
          if (fn || (!resume && (Starts(rest, "type") || Starts(rest, "var") || Starts(rest, "const") || Starts(rest, "import")))) {
            if (!resume) resume = p_, resumeTok = o_.toks.size(), resumeDocs = o_.docs.size(), resumeIdents = o_.idents;
            if (fn) break;
          }
        }
        continue;
      }
      if (c == '{') depth++;
      if (c == '}' && !--depth) {
        if constexpr (!Emit) semi_ = false, doc_.len = 0;
        Add(T_RBrace, p_, 1);
        semi_ = true, p_++;
        if constexpr (!Emit) {
          o_.errors = errors;
          o_.toks[open].aux = (uint32_t)o_.toks.size() - 1;
        }
        return true;
      }
      One<Emit>();
      if (++steps_ % 32768 == 0 && Stop()) return false;
    }
    // broken: no closing brace
    o_.errors = errors + 1;
    again_ += (size_t)(p_ - start);
    if (resume && again_ < 2 * (size_t)(e_ - b_) + 65536) {  // (a file of nothing but open braces must not take forever)
      p_ = resume;
      if constexpr (Emit) {
        o_.toks.resize(resumeTok), o_.docs.resize(resumeDocs), o_.idents = resumeIdents;
        while (!o_.docs.empty() && o_.docs.back().tokPos >= At(resume)) o_.docs.pop_back();
      }
    }
    semi_ = false, doc_.len = 0, newLine_ = true;
    Add(T_RBrace, p_, 0, open);
    o_.toks.back().flags |= TF_Closes;
    Semi(p_);
    newLine_ = true;
    return true;
  }
  static bool Starts(std::string_view s, std::string_view word) {
    return s.starts_with(word) && s.size() > word.size() && (s[word.size()] == ' ' || s[word.size()] == '\t' || s[word.size()] == '(');
  }
  // "func Name(", "func Name[", "func (r T) Name(": never written inside a function
  static bool FuncDecl(std::string_view s) {
    if (!s.starts_with("func")) return false;
    size_t i = 4;
    auto space = [&] { while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++; };
    auto word = [&] {
      const size_t a = i;
      while (i < s.size() && (Cls(s[i]) & C_Part)) i++;
      return i > a;
    };
    space();
    if (i < s.size() && s[i] == '(') {
      const size_t limit = std::min(s.size(), i + 400);
      int depth = 0;
      for (; i < limit && s[i] != '\n' && s[i] != '{'; i++) {
        if (s[i] == '(') depth++;
        if (s[i] == ')' && !--depth) break;
      }
      if (i >= limit || s[i] != ')') return false;
      i++;
      space();
    } else if (i == 4) {
      return false;
    }
    return word() && i < s.size() && (s[i] == '(' || s[i] == '[');
  }

  template <bool Emit>
  void One() {
    const char c = *p_;
    const uint8_t cls = Cls(c);
    if (cls & C_Space) {
      p_++;
      return;
    }
    if (cls & C_Start) return Word<Emit>();
    if (cls & C_Digit) return Number<Emit>();
    switch (c) {
      case '\n': return NewLine<Emit>();
      case '/':
        if (Peek() == '/') return LineComment<Emit>();
        if (Peek() == '*') return BlockComment<Emit>();
        return Bin<Emit>(T_Slash);
      case '"':
      case '\'': return Quoted<Emit>(c);
      case '`': return Raw<Emit>();
      case '{': return Op<Emit>(T_LBrace, 1);
      case '}': return Op<Emit>(T_RBrace, 1);
      case '(': return Op<Emit>(T_LParen, 1);
      case ')': return Op<Emit>(T_RParen, 1);
      case '[': return Op<Emit>(T_LBracket, 1);
      case ']': return Op<Emit>(T_RBracket, 1);
      case ';': return Op<Emit>(T_Semi, 1);
      case ',': return Op<Emit>(T_Comma, 1);
      case '.':
        if (Cls(Peek()) & C_Digit) return Number<Emit>();
        if (Peek() == '.' && Peek(2) == '.') return Op<Emit>(T_Ellipsis, 3);
        return Op<Emit>(T_Dot, 1);
      case ':': return Peek() == '=' ? Op<Emit>(T_Define, 2) : Op<Emit>(T_Colon, 1);
      case '=': return Peek() == '=' ? Op<Emit>(T_Eq, 2) : Op<Emit>(T_Assign, 1);
      case '!': return Peek() == '=' ? Op<Emit>(T_Ne, 2) : Op<Emit>(T_Not, 1);
      case '~': return Op<Emit>(T_Tilde, 1);
      case '<':
        if (Peek() == '-') return Op<Emit>(T_Arrow, 2);
        if (Peek() == '<') return Peek(2) == '=' ? Op<Emit>(T_OpAssign, 3) : Op<Emit>(T_Shl, 2);
        return Peek() == '=' ? Op<Emit>(T_Le, 2) : Op<Emit>(T_Lt, 1);
      case '>':
        if (Peek() == '>') return Peek(2) == '=' ? Op<Emit>(T_OpAssign, 3) : Op<Emit>(T_Shr, 2);
        return Peek() == '=' ? Op<Emit>(T_Ge, 2) : Op<Emit>(T_Gt, 1);
      case '+': return Peek() == '+' ? Op<Emit>(T_Inc, 2) : Bin<Emit>(T_Plus);
      case '-': return Peek() == '-' ? Op<Emit>(T_Dec, 2) : Bin<Emit>(T_Minus);
      case '*': return Bin<Emit>(T_Star);
      case '%': return Bin<Emit>(T_Percent);
      case '^': return Bin<Emit>(T_Caret);
      case '&':
        if (Peek() == '&') return Op<Emit>(T_AndAnd, 2);
        if (Peek() == '^') return Peek(2) == '=' ? Op<Emit>(T_OpAssign, 3) : Op<Emit>(T_AndNot, 2);
        return Bin<Emit>(T_Amp);
      case '|': return Peek() == '|' ? Op<Emit>(T_OrOr, 2) : Bin<Emit>(T_Bar);
    }
    if (c && c != 0x1A) o_.errors++;
    p_++;
  }
  template <bool Emit>
  void Bin(uint8_t kind) {
    return Peek() == '=' ? Op<Emit>(T_OpAssign, 2) : Op<Emit>(kind, 1);
  }

  template <bool Emit>
  void Word() {
    const char *q = p_, *e = e_;
    while (q < e && (Cls(*q) & C_Part)) {
      if ((unsigned char)*q >= 0x80) {
        uint32_t n;
        if (!WideLetter(q, e, n)) {
          if (q == p_) {
            o_.errors++, p_ += n;
            return;
          }
          break;
        }
        q += n;
        continue;
      }
      q++;
    }
    uint8_t kw;
    const uint32_t len = (uint32_t)(q - p_);
    const Atom a = in_.Word(p_, len, kw);
    if constexpr (Emit) {
      Add(kw ? kw : (uint8_t)T_Ident, p_, len, a);
      o_.idents += !kw;
      semi_ = !kw || kw == K_break || kw == K_continue || kw == K_fallthrough || kw == K_return;
    }
    p_ = q;
  }

  template <bool Emit>
  void Number() {
    const char* q = p_;
    uint8_t kind = T_Int;
    if (*q == '0' && q + 1 < e_ && ((q[1] | 32) == 'x' || (q[1] | 32) == 'b' || (q[1] | 32) == 'o')) {
      const bool hex = (q[1] | 32) == 'x';
      q += 2;
      while (q < e_ && ((Cls(*q) & C_Part && (unsigned char)*q < 0x80) || (hex && *q == '.'))) {
        if (hex && *q == '.') kind = T_Float;
        if (hex && (*q | 32) == 'p') {
          kind = T_Float;
          if (q + 1 < e_ && (q[1] == '+' || q[1] == '-')) q++;
        }
        q++;
      }
    } else {
      auto digits = [&] {
        while (q < e_ && ((Cls(*q) & C_Digit) || *q == '_')) q++;
      };
      digits();
      if (q < e_ && *q == '.') q++, kind = T_Float, digits();
      if (q < e_ && (*q | 32) == 'e') {
        q++, kind = T_Float;
        if (q < e_ && (*q == '+' || *q == '-')) q++;
        digits();
      }
    }
    if (q[-1] == 'i') kind = T_Imag;  // (0x1i)
    else if (q < e_ && *q == 'i') q++, kind = T_Imag;
    if constexpr (Emit) Add(kind, p_, (uint32_t)(q - p_)), semi_ = true;
    p_ = q;
  }

  // ------------------------------------------------------------ comments
  template <bool Emit>
  void LineComment() {
    const char* q = (const char*)memchr(p_, '\n', (size_t)(e_ - p_));
    if (!q) q = e_;
    if constexpr (Emit) {
      const char* z = q;
      if (z > p_ && z[-1] == '\r') z--;
      if (o_.toks.empty() && newLine_) {
        const std::string_view s(p_, (size_t)(z - p_));
        if (s.starts_with("//go:build ")) {
          o_.constraint = {At(p_), (uint32_t)s.size()};
        } else if (!o_.constraint.len || text(o_.constraint)[2] != 'g') {
          size_t k = 2;
          while (k < s.size() && (s[k] == ' ' || s[k] == '\t')) k++;
          if (s.substr(k).starts_with("+build ")) {  // several of them in a row are taken as one
            if (!o_.constraint.len) o_.constraint = {At(p_), (uint32_t)s.size()};
            else o_.constraint.len = At(z) - o_.constraint.pos;
          }
        }
      }
      Comment(p_, z);
    }
    p_ = q;
  }
  template <bool Emit>
  void BlockComment() {
    const char* q = p_ + 2;
    for (;;) {
      q = q < e_ ? (const char*)memchr(q, '*', (size_t)(e_ - q)) : nullptr;
      if (!q || q + 1 >= e_) {
        o_.errors++;
        p_ = e_;
        return;
      }
      if (q[1] == '/') break;
      q++;
    }
    q += 2;
    if constexpr (Emit) {
      const bool lines = memchr(p_, '\n', (size_t)(q - p_)) != nullptr;
      if (lines && semi_) Semi(p_);
      Comment(p_, q);
      if (lines) newLine_ = true;
    }
    p_ = q;
  }
  std::string_view text(Span s) const { return {b_ + s.pos, s.len}; }
  void Comment(const char* a, const char* z) {
    if (!newLine_) {  // behind something on the same line
      const Span trail{At(a), (uint32_t)(z - a)};
      doc_.len = 0;
      if (semi_ && *a == '/' && a[1] == '/') {
        // the semicolon that comes at the end of the line gets it
        semi_ = false;
        Add(T_Semi, a, 0);
        o_.toks.back().flags |= TF_Doc;
        o_.docs.push_back({At(a), trail});
      } else if (last_ == T_Semi && !o_.toks.empty() && !(o_.toks.back().flags & TF_Doc)) {
        o_.toks.back().flags |= TF_Doc;
        o_.docs.push_back({o_.toks.back().pos, trail});
      }
      return;
    }
    if (doc_.len && docLines_ <= 1) {  // the next line of the same comment
      doc_.len = At(z) - doc_.pos;
    } else {
      doc_ = {At(a), (uint32_t)(z - a)};
    }
    docLines_ = 0;
  }

  // ------------------------------------------------------------ literals
  template <bool Emit>
  void Quoted(char quote) {
    const char* q = p_ + 1;
    while (q < e_ && *q != quote && *q != '\n') q += *q == '\\' && q + 1 < e_ && q[1] != '\n' ? 2 : 1;
    if (q > e_) q = e_;
    if (q < e_ && *q == quote) q++;
    else o_.errors++;
    if constexpr (Emit) Add(quote == '"' ? T_String : T_Char, p_, (uint32_t)(q - p_)), semi_ = true;
    p_ = q;
  }
  template <bool Emit>
  void Raw() {
    const char* q = (const char*)memchr(p_ + 1, '`', (size_t)(e_ - p_ - 1));
    if (q) q++;
    else q = e_, o_.errors++;
    if constexpr (Emit) Add(T_String, p_, (uint32_t)(q - p_)), semi_ = true;
    p_ = q;
  }

  // ------------------------------------------------------------ pairs of brackets
  void Finalize() {
    std::vector<Token>& t = o_.toks;
    o_.count = (uint32_t)t.size();
    Token end;
    end.pos = At(e_), end.flags = TF_NewLine;
    t.insert(t.end(), 8, end);
    std::vector<uint32_t> st, braces;  // open tokens; positions in st of the '{'
    auto popTo = [&](size_t n, uint32_t at) {
      while (st.size() > n) t[st.back()].aux = at, t[st.back()].flags |= TF_Unmatched, st.pop_back();
    };
    for (uint32_t i = 0; i < o_.count; i++) {
      Token& k = t[i];
      if (k.kind < T_LBrace || k.kind > T_RBracket) continue;
      switch (k.kind) {
        case T_LBrace: braces.push_back((uint32_t)st.size()); [[fallthrough]];
        case T_LParen:
        case T_LBracket: st.push_back(i); break;
        case T_RBrace:
          if (braces.empty()) {
            k.aux = i, k.flags |= TF_Unmatched;
            break;
          }
          if (k.flags & TF_Closes)  // braces that were open inside have no partner
            while (braces.size() > 1 && st[braces.back()] > k.aux) braces.pop_back();
          popTo(braces.back() + 1, i);
          t[st.back()].aux = i, k.aux = st.back();
          st.pop_back(), braces.pop_back();
          break;
        default: {
          const uint8_t want = k.kind == T_RParen ? T_LParen : T_LBracket;
          size_t n = st.size();
          const size_t low = std::max(braces.empty() ? 0 : (size_t)braces.back() + 1, n > 8 ? n - 8 : 0);
          while (n > low && t[st[n - 1]].kind != want) n--;
          if (n <= low) {
            k.aux = i, k.flags |= TF_Unmatched;
            break;
          }
          popTo(n, i);
          t[st.back()].aux = i, k.aux = st.back();
          st.pop_back();
        }
      }
    }
    popTo(0, o_.count);
  }

  const char *b_, *p_, *e_;
  const bool bodies_;
  Interner& in_;
  const std::atomic<bool>* cancel_;
  Lexed& o_;
  uint32_t steps_ = 0;
  bool cancelled_ = false;
  bool newLine_ = true;
  bool semi_ = false;        // a line end here is a semicolon
  uint8_t last_ = T_End;     // the kind of the last token
  Span doc_;
  size_t again_ = 0;         // how much of the text was read in vain
  int docLines_ = 0;         // line ends since the end of doc_
};
}  // namespace

bool Lex(std::string_view text, bool bodies, Unit& u, Interner& in, const std::atomic<bool>* cancel, Lexed& out) {
  if (!Lexer(text, bodies, in, cancel, out).Run()) return false;
  // Everything interned so far is an identifier of the code, and the atoms came in ascending order.
  u.idents.reserve(u.atoms.size());
  for (Atom a = 1; a < u.atoms.size(); a++) u.idents.push_back(a);
  return true;
}

}  // namespace lang::go
