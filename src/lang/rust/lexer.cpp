// The Rust lexer (see lexer.h).
#include "lexer.h"

namespace lang::rust {
namespace {

enum Cls : uint8_t { cBad, cSpace, cNl, cId, cDigit, cPunct };

struct Tables {
  uint8_t cls[256] = {};
  bool id[256] = {};
  uint8_t punct[128] = {};
  constexpr Tables() {
    for (int c = 0; c < 256; c++) {
      const bool al = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80, dg = c >= '0' && c <= '9';
      cls[c] = al ? cId : dg ? cDigit : c > ' ' && c < 0x7f ? cPunct : cBad;
      id[c] = al || dg;
    }
    cls[' '] = cls['\t'] = cls['\r'] = cls['\v'] = cls['\f'] = cSpace;
    cls['\n'] = cNl;
    for (auto& p : punct) p = T_Bad;
    punct['{'] = T_LBrace, punct['}'] = T_RBrace, punct['('] = T_LParen, punct[')'] = T_RParen, punct['['] = T_LBracket, punct[']'] = T_RBracket;
    punct[';'] = T_Semi, punct[','] = T_Comma, punct['.'] = T_Dot, punct[':'] = T_Colon, punct['?'] = T_Question, punct['#'] = T_Pound;
    punct['$'] = T_Dollar, punct['@'] = T_At, punct['~'] = T_Tilde, punct['!'] = T_Bang, punct['='] = T_Eq, punct['<'] = T_Lt, punct['>'] = T_Gt;
    punct['+'] = T_Plus, punct['-'] = T_Minus, punct['*'] = T_Star, punct['/'] = T_Slash, punct['%'] = T_Percent, punct['&'] = T_Amp;
    punct['|'] = T_Bar, punct['^'] = T_Caret;
  }
};
constexpr Tables kT;

constexpr const char* kWords[] = {"",
#define X(n) #n,
                                  RUST_RESERVED(X) "", RUST_WEAK(X)
#undef X
};

inline uint32_t HashOf(const char* p, uint32_t len) {
  uint32_t h = len * 0x9E3779B1u;
  while (len >= 4) {
    uint32_t v;
    memcpy(&v, p, 4);
    h = (h ^ v) * 0x85EBCA6Bu, h ^= h >> 15;
    p += 4, len -= 4;
  }
  uint32_t v = 0;
  for (uint32_t i = 0; i < len; i++) v = v << 8 | (uint8_t)p[i];
  h = (h ^ v) * 0xC2B2AE35u;
  return h ^ h >> 13;
}

}  // namespace

Interner::Interner(Unit& u, size_t expected) : u_(u) {
  size_t n = 512;
  while (n < expected * 2) n *= 2;
  slots_.resize(n);
  u_.atoms.reserve(expected / 2 + 16), u_.idents.reserve(expected / 2 + 16);
  for (uint8_t k = 1; k < K_Count; k++) {
    if (k == K_LastReserved) continue;
    const uint32_t len = (uint32_t)strlen(kWords[k]), h = HashOf(kWords[k], len);
    Slot& s = Find(kWords[k], len, h);
    s.p = kWords[k], s.len = len, s.hash = h, s.kw = k, used_++;
  }
}

Interner::Slot& Interner::Find(const char* p, uint32_t len, uint32_t hash) {
  for (size_t i = hash & (slots_.size() - 1);; i = (i + 1) & (slots_.size() - 1)) {
    Slot& s = slots_[i];
    if (!s.p || (s.hash == hash && s.len == len && !memcmp(s.p, p, len))) return s;
  }
}

void Interner::Grow() {
  std::vector<Slot> old(slots_.size() * 2);
  old.swap(slots_);
  for (auto& s : old)
    if (s.p) Find(s.p, s.len, s.hash) = s;
}

Atom Interner::Ident(const char* p, uint32_t len, uint8_t& kw) {
  const uint32_t h = HashOf(p, len);
  Slot* s = &Find(p, len, h);
  if (!s->p) {
    if ((used_ + 1) * 2 > slots_.size()) Grow(), s = &Find(p, len, h);
    s->p = p, s->len = len, s->hash = h, used_++;
  }
  kw = s->kw;
  if (kw && kw < K_LastReserved) return 0;
  if (!s->atom) s->atom = (Atom)u_.atoms.size(), u_.atoms.emplace_back(p, len);
  if (!s->ident && kw != K__) s->ident = true, u_.idents.push_back(s->atom);
  return s->atom;
}

Atom Interner::Str(std::string_view v) {
  if (v.empty()) return 0;
  const uint32_t h = HashOf(v.data(), (uint32_t)v.size());
  Slot* s = &Find(v.data(), (uint32_t)v.size(), h);
  if (!s->p) {
    if ((used_ + 1) * 2 > slots_.size()) Grow(), s = &Find(v.data(), (uint32_t)v.size(), h);
    own_.emplace_back(v);
    s->p = own_.back().data(), s->len = (uint32_t)v.size(), s->hash = h, used_++;
  }
  if (!s->atom) s->atom = (Atom)u_.atoms.size(), u_.atoms.emplace_back(v);
  return s->atom;
}

bool Lex(std::string_view text, Unit& u, Interner& in, const std::atomic<bool>* cancel, Lexed& out) {
  (void)u;
  const char* const s = text.data();
  const uint32_t n = (uint32_t)std::min<size_t>(text.size(), 0xFFFFFF00u);
  auto& toks = out.toks;
  if (toks.size() < n / 6 + 64) toks.resize(n / 6 + 64);
  Token* t = toks.data();
  Token* last = t + toks.size() - 8;
  uint32_t p = 0, line = 0;
  uint8_t flags = 0;  // of the next token
  Span doc, inner;
  std::vector<uint32_t> open;
  uint32_t have[3] = {};  // open brackets of each kind
  auto at = [&](uint32_t q) -> uint8_t { return q < n ? (uint8_t)s[q] : 0; };

  if (at(0) == 0xEF && at(1) == 0xBB && at(2) == 0xBF) p = 3;
  if (at(p) == '#' && at(p + 1) == '!') {  // #!/usr/bin/env run-cargo-script
    uint32_t q = p + 2;
    while (q < n && (s[q] == ' ' || s[q] == '\t' || s[q] == '\n' || s[q] == '\r')) q++;
    if (at(q) != '[') {
      const char* e = (const char*)memchr(s + p, '\n', n - p);
      p = e ? (uint32_t)(e - s) : n;
    }
  }
  // the end of a string whose text starts at q
  auto quoted = [&](uint32_t q) {
    for (; q < n; q++) {
      if (s[q] == '"') return q + 1;
      if (s[q] == '\\') q++;
    }
    out.errors++;
    return n;
  };
  // r"...", r#"..."#: q at the first # or "; 0 when it is none
  auto raw = [&](uint32_t q) -> uint32_t {
    uint32_t h = 0;
    while (at(q) == '#') h++, q++;
    if (at(q) != '"') return 0;
    for (q++; q < n; q++) {
      const char* e = (const char*)memchr(s + q, '"', n - q);
      if (!e) break;
      q = (uint32_t)(e - s);
      uint32_t k = 0;
      while (k < h && at(q + 1 + k) == '#') k++;
      if (k == h) return q + 1 + h;
    }
    out.errors++;
    return n;
  };
  // 'x' or '\n' with q behind the opening quote; 0: it is none
  auto character = [&](uint32_t q) -> uint32_t {
    if (at(q) == '\\') {
      for (q += 2; q < n && s[q] != '\'' && s[q] != '\n'; q++) {}
      return at(q) == '\'' ? q + 1 : 0;
    }
    if (q >= n || s[q] == '\'') return 0;
    const uint8_t c = s[q];
    q += c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if (at(q) == '\'') return q + 1;
    return 0;
  };

  uint32_t tick = 0;
  for (;;) {
    if (t >= last) {
      const size_t i = t - toks.data();
      toks.resize(toks.size() + toks.size() / 2);
      t = toks.data() + i, last = toks.data() + toks.size() - 8;
    }
    if (!(++tick & 0xFFF) && cancel && *cancel) return false;
    // white space and comments
    for (;;) {
      if (p >= n) goto end;
      const uint8_t c = kT.cls[(uint8_t)s[p]];
      if (c == cSpace) p++;
      else if (c == cNl) p++, flags |= TF_NewLine, line++;
      else if (s[p] == '/' && at(p + 1) == '/') {
        const char* e = (const char*)memchr(s + p, '\n', n - p);
        uint32_t q = e ? (uint32_t)(e - s) : n;
        const uint32_t b = p;
        p = q;
        if (at(b + 2) == '/' && at(b + 3) != '/') {
          while (q > b && s[q - 1] == '\r') q--;
          if (!(flags & TF_Doc)) doc = {b, 0}, flags |= TF_Doc;
          doc.len = q - doc.pos;
        } else if (at(b + 2) == '!') {
          while (q > b && s[q - 1] == '\r') q--;
          if (!inner.len) inner.pos = b;
          inner.len = q - inner.pos;
        }
      } else if (s[p] == '/' && at(p + 1) == '*') {
        const uint32_t b = p;
        const bool outer = at(p + 2) == '*' && at(p + 3) != '*' && at(p + 3) != '/', in1 = at(p + 2) == '!';
        int depth = 1;
        for (p += 2; p < n && depth;) {
          if (s[p] == '*' && at(p + 1) == '/') depth--, p += 2;
          else if (s[p] == '/' && at(p + 1) == '*') depth++, p += 2;
          else p++;
        }
        if (depth) out.errors++;
        if (outer) {
          if (!(flags & TF_Doc)) doc = {b, 0}, flags |= TF_Doc;
          doc.len = p - doc.pos;
        } else if (in1) {
          if (!inner.len) inner.pos = b;
          inner.len = p - inner.pos;
        }
      } else break;
    }
    const uint32_t b = p;
    if (inner.len) out.inner.push_back({b, inner}), inner = {};
    if (flags & TF_Doc) out.docs.push_back({b, doc});
    t->pos = b, t->flags = flags, t->aux = 0, t->kw = 0;
    flags = 0;
    const char c = s[p];
    switch (kT.cls[(uint8_t)c]) {
      case cId: {
        if (c == 'r' || c == 'b' || c == 'c') {
          const uint8_t d = at(p + 1);
          uint32_t e = 0;
          if (d == '"' && c != 'r') {
            e = quoted(p + 2);
          } else if (c == 'r' && (d == '"' || d == '#')) {
            e = raw(p + 1), t->flags |= e ? TF_Raw : 0;
            if (!e && kT.cls[at(p + 2)] == cId) {  // r#type
              uint32_t q = p + 3;
              while (q < n && kT.id[(uint8_t)s[q]]) q++;
              uint8_t kw = 0;
              t->aux = in.Ident(s + p, q - p, kw), t->kind = T_Ident, p = q, out.idents++;
              break;
            }
          } else if (d == 'r' && (at(p + 2) == '"' || at(p + 2) == '#')) {
            e = c == 'r' ? 0 : raw(p + 2), t->flags |= e ? TF_Raw : 0;
          } else if (c == 'b' && d == '\'') {
            if (const uint32_t q = character(p + 2)) {
              t->kind = T_Char, t->kw = 'b', p = q;
              break;
            }
          }
          if (e) {
            t->kind = T_String, t->kw = c == 'r' ? 0 : c, p = e;
            break;
          }
        }
        uint32_t q = p + 1;
        while (q < n && kT.id[(uint8_t)s[q]]) q++;
        t->aux = in.Ident(s + p, q - p, t->kw);
        t->kind = T_Ident, p = q, out.idents++;
        break;
      }
      case cDigit: {
        t->kind = T_Number;
        const bool field = t > toks.data() && t[-1].kind == T_Dot;  // x.0.1
        uint32_t q = p + 1;
        if (field) {
          while (q < n && kT.id[(uint8_t)s[q]]) q++;
        } else if (c == '0' && (at(q) == 'x' || at(q) == 'b' || at(q) == 'o')) {
          while (q < n && kT.id[(uint8_t)s[q]]) q++;
        } else {
          auto digits = [&] {
            while (q < n && (kT.cls[(uint8_t)s[q]] == cDigit || s[q] == '_')) q++;
          };
          digits();
          if (at(q) == '.' && at(q + 1) != '.' && kT.cls[at(q + 1)] != cId) q++, t->flags |= TF_Float, digits();
          if (at(q) == 'e' || at(q) == 'E') {
            uint32_t r = q + 1;
            if (at(r) == '+' || at(r) == '-') r++;
            while (at(r) == '_') r++;
            if (kT.cls[at(r)] == cDigit) q = r, t->flags |= TF_Float, digits();
          }
          if (at(q) == 'f') t->flags |= TF_Float;
          while (q < n && kT.id[(uint8_t)s[q]]) q++;  // the suffix
        }
        p = q;
        break;
      }
      case cPunct: {
        const uint8_t d = at(p + 1), e = at(p + 2);
        if (c == '"') {
          t->kind = T_String, p = quoted(p + 1);
          break;
        }
        if (c == '\'') {
          if (const uint32_t q = character(p + 1)) {
            t->kind = T_Char, p = q;
            break;
          }
          if (kT.cls[d] == cId) {
            uint32_t q = p + 2;
            while (q < n && kT.id[(uint8_t)s[q]]) q++;
            if (at(q) == '#' && q == p + 2 && d == 'r')
              for (q++; q < n && kT.id[(uint8_t)s[q]];) q++;
            t->kind = T_Lifetime, t->aux = in.Str({s + p, q - p}), p = q;
            break;
          }
          t->kind = T_Bad, p++, out.errors++;
          break;
        }
        uint8_t k = (uint8_t)c < 128 ? kT.punct[(uint8_t)c] : (uint8_t)T_Bad;
        uint32_t len = 1;
        switch (c) {
          case '.':
            if (d == '.') k = e == '=' || e == '.' ? T_DotDotEq : T_DotDot, len = e == '=' || e == '.' ? 3 : 2;
            break;
          case ':':
            if (d == ':') k = T_ColonColon, len = 2;
            break;
          case '-':
            if (d == '>') k = T_Arrow, len = 2;
            else if (d == '=') k = T_OpAssign, len = 2;
            break;
          case '=':
            if (d == '>') k = T_FatArrow, len = 2;
            else if (d == '=') k = T_EqEq, len = 2;
            break;
          case '!':
            if (d == '=') k = T_NotEq, len = 2;
            break;
          case '&':
            if (d == '&') k = T_AndAnd, len = 2;
            else if (d == '=') k = T_OpAssign, len = 2;
            break;
          case '|':
            if (d == '|') k = T_OrOr, len = 2;
            else if (d == '=') k = T_OpAssign, len = 2;
            break;
          case '+': case '*': case '/': case '%': case '^':
            if (d == '=') k = T_OpAssign, len = 2;
            break;
          case '{': case '(': case '[':
            open.push_back((uint32_t)(t - toks.data()));
            have[(k - T_LBrace) / 2]++;
            break;
          case '}': case ')': case ']': {
            const uint32_t i = (uint32_t)(t - toks.data());
            const int kind = (k - T_LBrace) / 2;
            if (!have[kind]) {
              t->flags |= TF_Unmatched, t->aux = i, out.errors++;
              break;
            }
            for (;;) {
              Token& o = toks[open.back()];
              const int ok = (o.kind - T_LBrace) / 2;
              o.aux = i, have[ok]--;
              if (ok == kind) {
                t->aux = open.back(), open.pop_back();
                break;
              }
              o.flags |= TF_Unmatched, out.errors++;
              open.pop_back();
            }
            break;
          }
          default: break;
        }
        if (k == T_Bad) out.errors++;
        t->kind = k, p += len;
        break;
      }
      default:
        p++, out.errors++;
        t->kind = T_Bad;
        break;
    }
    if (p > n) p = n;
    t->len = p - b;
    if (p < n && kT.cls[(uint8_t)s[p]] > cNl && !(s[p] == '/' && (at(p + 1) == '/' || at(p + 1) == '*'))) t->flags |= TF_Joint;
    t++;
  }
end:
  out.count = (uint32_t)(t - toks.data());
  for (uint32_t i : open) toks[i].aux = out.count, toks[i].flags |= TF_Unmatched, out.errors++;
  if (inner.len) out.inner.push_back({n, inner});
  for (int i = 0; i < 6; i++) *t = Token(), t->pos = n, t->aux = out.count, t++;
  return true;
}

}  // namespace lang::rust
