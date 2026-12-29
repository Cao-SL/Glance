// Python: the tokenizer (see parser.h).
#include "parser.h"

namespace lang::py {
namespace {

enum : uint8_t { cIdent = 1, cDigit = 2, cSpace = 4 };
struct Classes {
  uint8_t of[256] = {};
  constexpr Classes() {
    for (int c = 0; c < 256; c++) {
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80) of[c] = cIdent;
      if (c >= '0' && c <= '9') of[c] = cIdent | cDigit;
      if (c == ' ' || c == '\t' || c == '\f') of[c] = cSpace;
    }
  }
};
constexpr Classes kClass;
inline bool IdentChar(char c) { return kClass.of[(uint8_t)c] & cIdent; }
inline bool Digit(char c) { return c >= '0' && c <= '9'; }

struct Kw {
  char text[9];
  uint8_t len;
  Tk k;
};
constexpr Kw kKeywords[] = {
    {"False", 5, Tk::False}, {"None", 4, Tk::None}, {"True", 4, Tk::True}, {"and", 3, Tk::And}, {"as", 2, Tk::As},
    {"assert", 6, Tk::Assert}, {"async", 5, Tk::Async}, {"await", 5, Tk::Await}, {"break", 5, Tk::Break}, {"class", 5, Tk::Class},
    {"continue", 8, Tk::Continue}, {"def", 3, Tk::Def}, {"del", 3, Tk::Del}, {"elif", 4, Tk::Elif}, {"else", 4, Tk::Else},
    {"except", 6, Tk::Except}, {"finally", 7, Tk::Finally}, {"for", 3, Tk::For}, {"from", 4, Tk::From}, {"global", 6, Tk::Global},
    {"if", 2, Tk::If}, {"import", 6, Tk::Import}, {"in", 2, Tk::In}, {"is", 2, Tk::Is}, {"lambda", 6, Tk::Lambda},
    {"nonlocal", 8, Tk::Nonlocal}, {"not", 3, Tk::Not}, {"or", 2, Tk::Or}, {"pass", 4, Tk::Pass}, {"raise", 5, Tk::Raise},
    {"return", 6, Tk::Return}, {"try", 3, Tk::Try}, {"while", 5, Tk::While}, {"with", 4, Tk::With}, {"yield", 5, Tk::Yield}};
struct KwIndex {
  uint8_t first[128] = {}, count[128] = {};  // by the first letter: the table above is sorted
  constexpr KwIndex() {
    for (uint8_t i = 0; i < std::size(kKeywords); i++) {
      const char c = kKeywords[i].text[0];
      if (!count[(int)c]) first[(int)c] = i;
      count[(int)c]++;
    }
  }
};
constexpr KwIndex kKwIndex;

Tk Keyword(const char* s, uint32_t len) {
  if (len < 2 || len > 8 || (uint8_t)s[0] >= 128) return Tk::Name;
  const uint8_t i = kKwIndex.first[(int)s[0]];
  for (uint8_t k = i; k < i + kKwIndex.count[(int)s[0]]; k++)
    if (kKeywords[k].len == len && !memcmp(kKeywords[k].text, s, len)) return kKeywords[k].k;
  return Tk::Name;
}

// Keywords that no bracket can hold: at the start of a line they say that one was left open.
bool OnlyStatement(Tk k) {
  switch (k) {
    case Tk::Assert: case Tk::Break: case Tk::Class: case Tk::Continue: case Tk::Def: case Tk::Del: case Tk::Except: case Tk::Finally:
    case Tk::Global: case Tk::Import: case Tk::Nonlocal: case Tk::Pass: case Tk::Raise: case Tk::Return: case Tk::Try: case Tk::While:
    case Tk::With: return true;
    default: return false;
  }
}

// The prefix of a string: letters in front of a quote. false: it is none.
bool Prefix(const char* a, uint32_t len, uint8_t& flags) {
  if (len > 2) return false;
  flags = 0;
  for (uint32_t i = 0; i < len; i++) switch (a[i] | 32) {
      case 'r': flags |= kRaw; break;
      case 'f': case 't': flags |= kFormat; break;
      case 'b': flags |= kBytes; break;
      case 'u': flags |= kUnicode; break;
      default: return false;
    }
  return true;
}
}  // namespace

bool Parser::LineStart() {
  bol = false;
  uint32_t q = p, col = 0, joined = 0;
  for (;; q++) {
    const char c = At(q);
    if (c == ' ') {
      col++;
    } else if (c == '\t') {
      col = (col | 7) + 1;
    } else if (c == '\f') {
      col = 0;
    } else if (c == '#') {
      const void* e = memchr(s + q, '\n', n - q);
      q = e ? (uint32_t)((const char*)e - s) - 1 : n - 1;
    } else if (c == '\n' || c == '\r') {
      col = joined = 0;
    } else if (c == '\\' && (At(q + 1) == '\n' || At(q + 1) == '\r')) {
      q += At(q + 1) == '\r' && At(q + 2) == '\n' ? 2 : 1;  // the first line with a column gives it
      if (!joined) joined = col;
      col = 0;
    } else {
      break;
    }
  }
  p = std::min(q, n);
  if (p >= n) return false;
  if (joined) col = joined;
  if (col > indents_.back()) {
    indents_.push_back(col);
    t.k = Tk::Indent, t.pos = t.end = p;
    return true;
  }
  while (col < indents_.back()) indents_.pop_back(), dedents++;
  if (col != indents_.back()) Error(), indents_.push_back(col), dedents--;  // between two levels: it belongs to the inner one
  if (dedents <= 0) return dedents = 0, false;
  dedents--;
  t.k = Tk::Dedent, t.pos = t.end = p;
  return true;
}

void Parser::Next() {
  if (t.k > Tk::Dedent) prevEnd = t.end;
  if (!(++ticks_ & 2047) && cancel && cancel->load(std::memory_order_relaxed)) stopped = true;
  if (stopped) {
    n = 0, p = 0, dedents = 0, t = Tok();
    return;
  }
  if (dedents) {
    dedents--;
    t.k = Tk::Dedent;
    return;
  }
  if (bol && LineStart()) return;
  bool crossed = false;
  uint32_t lineAt = p;
again:
  while (p < n && (kClass.of[(uint8_t)s[p]] & cSpace)) p++;
  if (p >= n) {
    t.pos = t.end = p;
    if (sub) t.k = Tk::End;
    else if (open) t.k = Tk::Newline, open = false, bol = true, depth = 0;
    else if (indents_.size() > 1) indents_.pop_back(), t.k = Tk::Dedent;
    else t.k = Tk::End;
    return;
  }
  const char c = s[p];
  if (c == '\n' || c == '\r') {
    if (depth || sub) {
      p++, crossed = true, lineAt = p;
      goto again;
    }
    t.pos = p, p += c == '\r' && At(p + 1) == '\n' ? 2 : 1, t.end = p;
    t.k = Tk::Newline, open = false, bol = true;
    return;
  }
  if (c == '#') {
    const void* e = memchr(s + p, '\n', n - p);
    p = e ? (uint32_t)((const char*)e - s) : n;
    goto again;
  }
  if (c == '\\' && (At(p + 1) == '\n' || At(p + 1) == '\r')) {
    p += At(p + 1) == '\r' && At(p + 2) == '\n' ? 3 : 2;
    goto again;
  }
  open = true;
  const uint32_t a = p;
  t.pos = a, t.str = 0;
  auto op = [&](Tk k, uint32_t len) { t.k = k, p += len, t.end = p; };
  if (IdentChar(c) && !Digit(c)) {
    uint32_t q = p + 1;
    while (q < n && IdentChar(s[q])) q++;
    const char d = At(q);
    if ((d == '"' || d == '\'') && Prefix(s + a, q - a, t.str)) {
      t.quote = (uint8_t)(q - a), p = q;
      return Str(a);
    }
    t.k = Keyword(s + a, q - a);
    if (t.k == Tk::Name) {
      t.a = Intern({s + a, q - a});
      info_[t.a].ident = true;
    } else if (crossed && !sub && OnlyStatement(t.k)) {
      Error();
      p = lineAt, depth = 0, open = false, bol = true;
      t.k = Tk::Newline, t.pos = t.end = lineAt;
      return;
    }
    p = t.end = q;
    return;
  }
  if (Digit(c) || (c == '.' && Digit(At(p + 1)))) return Number();
  const char d = At(p + 1), e = At(p + 2);
  auto two = [&](Tk one, char second, Tk both) { d == second ? op(both, 2) : op(one, 1); };
  switch (c) {
    case '"': case '\'': t.quote = 0; return Str(a);
    case '(': depth++; return op(Tk::LPar, 1);
    case '[': depth++; return op(Tk::LBra, 1);
    case '{': depth++; return op(Tk::LCur, 1);
    case ')': depth -= depth > 0; return op(Tk::RPar, 1);
    case ']': depth -= depth > 0; return op(Tk::RBra, 1);
    case '}': depth -= depth > 0; return op(Tk::RCur, 1);
    case ',': return op(Tk::Comma, 1);
    case ':': return two(Tk::Colon, '=', Tk::Walrus);
    case ';': return op(Tk::Semi, 1);
    case '.': return d == '.' && e == '.' ? op(Tk::Dots, 3) : op(Tk::Dot, 1);
    case '=': return two(Tk::Set, '=', Tk::EqEq);
    case '!': return two(Tk::Bang, '=', Tk::Ne);
    case '~': return op(Tk::Tilde, 1);
    case '-': return d == '>' ? op(Tk::Arrow, 2) : two(Tk::Minus, '=', Tk::Aug);
    case '+': return two(Tk::Plus, '=', Tk::Aug);
    case '%': return two(Tk::Percent, '=', Tk::Aug);
    case '@': return two(Tk::At, '=', Tk::Aug);
    case '&': return two(Tk::Amp, '=', Tk::Aug);
    case '|': return two(Tk::Pipe, '=', Tk::Aug);
    case '^': return two(Tk::Caret, '=', Tk::Aug);
    case '*': return d == '*' ? (e == '=' ? op(Tk::Aug, 3) : op(Tk::DStar, 2)) : two(Tk::Star, '=', Tk::Aug);
    case '/': return d == '/' ? (e == '=' ? op(Tk::Aug, 3) : op(Tk::DSlash, 2)) : two(Tk::Slash, '=', Tk::Aug);
    case '<': return d == '<' ? (e == '=' ? op(Tk::Aug, 3) : op(Tk::Shl, 2)) : d == '>' ? op(Tk::Ne, 2) : two(Tk::Lt, '=', Tk::Le);
    case '>': return d == '>' ? (e == '=' ? op(Tk::Aug, 3) : op(Tk::Shr, 2)) : two(Tk::Gt, '=', Tk::Ge);
  }
  op(Tk::Bad, 1);
}

void Parser::Number() {
  uint32_t q = p;
  const char x = (char)(At(q + 1) | 32);
  t.k = Tk::Num;
  if (s[q] == '0' && (x == 'x' || x == 'o' || x == 'b')) {
    q += 2;
    while (q < n && (isxdigit((uint8_t)s[q]) || s[q] == '_')) q++;
  } else {
    auto digits = [&] {
      while (q < n && (Digit(s[q]) || (s[q] == '_' && Digit(At(q + 1))))) q++;
    };
    digits();
    if (At(q) == '.') q++, digits();
    if ((At(q) | 32) == 'e') {
      const uint32_t r = q + 1 + (At(q + 1) == '+' || At(q + 1) == '-');
      if (Digit(At(r))) q = r, digits();
    }
    if ((At(q) | 32) == 'j') q++;
  }
  p = t.end = q;
}

uint32_t Parser::PlainEnd(uint32_t q, char quote, bool triple, bool& closed) const {
  closed = true;
  if (triple) {
    while (q < n) {
      const void* e = memchr(s + q, quote, n - q);
      if (!e) break;
      const uint32_t at = (uint32_t)((const char*)e - s);
      uint32_t back = at;
      while (back > q && s[back - 1] == '\\') back--;
      if ((at - back) & 1) {
        q = at + 1;
      } else if (At(at + 1) == quote && At(at + 2) == quote) {
        return at + 3;
      } else {
        q = at + 1;
      }
    }
    closed = false;
    return n;
  }
  for (; q < n; q++) {
    const char c = s[q];
    if (c == quote) return q + 1;
    if (c == '\n' || c == '\r') break;
    if (c == '\\' && q + 1 < n) q += s[q + 1] == '\r' && At(q + 2) == '\n' ? 2 : 1;
  }
  closed = false;
  return std::min(q, n);
}

uint32_t Parser::FormatEnd(uint32_t q, char quote, bool triple, bool raw, int level) {
  if (level > 10) return Failed(q);
  while (q < n) {
    const char c = s[q];
    if (c == quote) {
      if (!triple) return q + 1;
      if (At(q + 1) == quote && At(q + 2) == quote) return q + 3;
      q++;
    } else if (c == '\\') {
      if (!raw && At(q + 1) == 'N' && At(q + 2) == '{') {
        while (q < n && s[q] != '}' && s[q] != quote && s[q] != '\n') q++;
      } else {
        q += At(q + 1) == '{' || At(q + 1) == '}' ? 1 : At(q + 1) == '\r' && At(q + 2) == '\n' ? 3 : 2;
      }
    } else if (c == '{') {
      if (At(q + 1) == '{') {
        q += 2;
      } else if (const uint32_t h = HoleEnd(q + 1, triple, level); h) {
        q = h;
      } else {
        return 0;
      }
    } else if (c == '\n' && !triple) {
      return Failed(q);
    } else {
      q++;
    }
  }
  return Failed(q);
}

uint32_t Parser::HoleEnd(uint32_t q, bool triple, int level) {
  int nest = 0;
  bool spec = false;
  while (q < n) {
    const char c = s[q];
    if (spec) {
      if (c == '}') return q + 1;
      if (c == '{') {
        if (level > 10) return Failed(q);
        const uint32_t h = HoleEnd(q + 1, triple, level + 1);
        if (!h) return 0;
        q = h;
        continue;
      }
      if (c == '\n' && !triple) return Failed(q);
      q++;
      continue;
    }
    switch (c) {
      case '(': case '[': case '{': nest++; break;
      case ')': case ']': nest--; break;
      case '}':
        if (nest <= 0) return q + 1;
        nest--;
        break;
      case ':': spec = nest <= 0; break;
      case '#': {
        const void* e = memchr(s + q, '\n', n - q);
        if (!e) return Failed(q);
        q = (uint32_t)((const char*)e - s);
        [[fallthrough]];
      }
      case '\n':
        if (!triple && waste_ > 65536) return Failed(q);
        break;
      case '"': case '\'': {
        uint32_t a = q;
        while (a > 0 && IdentChar(s[a - 1]) && q - a < 3) a--;
        uint8_t flags = 0;
        if (q - a > 2 || !Prefix(s + a, q - a, flags)) flags = 0;
        const bool three = At(q + 1) == c && At(q + 2) == c;
        const uint32_t in = q + (three ? 3 : 1);
        uint32_t e = 0;
        if (flags & kFormat) {
          e = FormatEnd(in, c, three, flags & kRaw, level + 1);
        } else {
          bool closed;
          e = PlainEnd(in, c, three, closed);
          if (!closed) e = 0;
        }
        if (!e) return Failed(q);
        q = e;
        continue;
      }
    }
    q++;
  }
  return Failed(q);
}

void Parser::Str(uint32_t start) {
  const char quote = s[p];
  const bool triple = At(p + 1) == quote && At(p + 2) == quote;
  const uint32_t in = p + (triple ? 3 : 1);
  t.k = Tk::Str, t.pos = start;
  if (triple) t.str |= kTriple;
  uint32_t e = 0;
  if ((t.str & kFormat) && !(triple && waste_ > 65536)) {
    failed_ = 0;
    e = FormatEnd(in, quote, triple, t.str & kRaw, 0);
    if (!e) waste_ += failed_ > in ? failed_ - in : 1;
  }
  if (!e) {
    bool closed;
    e = PlainEnd(in, quote, triple, closed);
    if (!closed) t.str |= kOpen, Error();
  }
  p = t.end = e;
}

bool Parser::NamedArgNext() const {
  uint32_t q = p;
  while (q < n && (kClass.of[(uint8_t)s[q]] & cSpace || s[q] == '\n' || s[q] == '\r')) q++;
  return At(q) == '=' && At(q + 1) != '=';
}

}  // namespace lang::py
