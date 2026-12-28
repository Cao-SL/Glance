// The TypeScript / JavaScript tokenizer (see lexer.h).
#include "lexer.h"

namespace lang::ts {
namespace {

enum Cls : uint8_t { cBad, cSpace, cNl, cId, cHigh, cDigit, cQuote, cPunct };

struct Tables {
  uint8_t cls[256] = {};
  uint8_t id[256] = {};  // part of a name: 1 yes, 2 not ASCII (look closer), 3 a backslash
  constexpr Tables() {
    for (int c = 0; c < 256; c++) {
      bool al = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
      bool dg = c >= '0' && c <= '9';
      cls[c] = al || c == '\\' ? cId : dg ? cDigit : c >= 0x80 ? cHigh : c > ' ' && c < 0x7f ? cPunct : cBad;
      id[c] = al || dg ? 1 : c >= 0x80 ? 2 : c == '\\' ? 3 : 0;
    }
    cls[' '] = cls['\t'] = cls['\v'] = cls['\f'] = cSpace;
    cls['\n'] = cls['\r'] = cNl;
    cls['"'] = cls['\''] = cQuote;
  }
};
constexpr Tables kT;

struct Word {
  const char* s;
  Kw kw;
};
// sorted by first letter
constexpr Word kWords[] = {
    {"abstract", kAbstract}, {"accessor", kAccessor}, {"any", kAny}, {"as", kAs}, {"asserts", kAsserts}, {"async", kAsync},
    {"await", kAwait}, {"bigint", kBigint}, {"boolean", kBoolean}, {"break", kBreak}, {"case", kCase}, {"catch", kCatch},
    {"class", kClass}, {"const", kConst}, {"constructor", kConstructor}, {"continue", kContinue}, {"debugger", kDebugger},
    {"declare", kDeclare}, {"default", kDefault}, {"defer", kDefer}, {"delete", kDelete}, {"do", kDo}, {"else", kElse},
    {"enum", kEnum}, {"export", kExport}, {"exports", kExports}, {"extends", kExtends}, {"false", kFalse},
    {"finally", kFinally}, {"for", kFor}, {"from", kFrom}, {"function", kFunction}, {"get", kGet}, {"global", kGlobal},
    {"if", kIf}, {"implements", kImplements}, {"import", kImport}, {"in", kIn}, {"infer", kInfer},
    {"instanceof", kInstanceof}, {"interface", kInterface}, {"is", kIs}, {"keyof", kKeyof}, {"let", kLet},
    {"module", kModule}, {"namespace", kNamespace}, {"never", kNever}, {"new", kNew}, {"null", kNull},
    {"number", kNumber}, {"object", kObject}, {"of", kOf}, {"out", kOut}, {"override", kOverride}, {"private", kPrivate},
    {"protected", kProtected}, {"prototype", kPrototype}, {"public", kPublic}, {"readonly", kReadonly},
    {"require", kRequire}, {"return", kReturn}, {"satisfies", kSatisfies}, {"set", kSet}, {"static", kStatic},
    {"string", kString}, {"super", kSuper}, {"switch", kSwitch}, {"symbol", kSymbol}, {"this", kThis}, {"throw", kThrow},
    {"true", kTrue}, {"try", kTry}, {"type", kType}, {"typeof", kTypeof}, {"undefined", kUndefined}, {"unique", kUnique},
    {"unknown", kUnknown}, {"using", kUsing}, {"var", kVar}, {"void", kVoid}, {"while", kWhile}, {"with", kWith},
    {"yield", kYield},
};

struct WordIndex {
  uint8_t first[27] = {};     // where the words with a letter start
  uint16_t lens[26] = {};     // the lengths that occur
  uint8_t len[std::size(kWords)] = {};
  constexpr WordIndex() {
    int w = 0;
    for (int c = 0; c < 26; c++) {
      first[c] = (uint8_t)w;
      for (; w < (int)std::size(kWords) && kWords[w].s[0] == 'a' + c; w++) {
        int l = 0;
        while (kWords[w].s[l]) l++;
        len[w] = (uint8_t)l;
        lens[c] |= 1 << l;
      }
    }
    first[26] = (uint8_t)w;
  }
};
constexpr WordIndex kW;
static_assert(kW.first[26] == std::size(kWords), "kWords is not sorted by first letter");

Kw Keyword(const char* s, uint32_t len) {
  unsigned c = (unsigned char)s[0] - 'a';
  if (c >= 26 || len > 11 || !(kW.lens[c] >> len & 1)) return kNo;
  for (int i = kW.first[c]; i < kW.first[c + 1]; i++)
    if (kW.len[i] == len && !memcmp(kWords[i].s, s, len)) return kWords[i].kw;
  return kNo;
}

}  // namespace

bool Lexer::IdChar(char c) { return kT.id[(uint8_t)c] != 0; }

uint32_t Lexer::UniSpace(uint32_t q) const {
  uint8_t a = s[q], b = At(q + 1), c = At(q + 2);
  if (a == 0xC2 && b == 0xA0) return 2;
  if (a == 0xE2 && ((b == 0x80 && ((c >= 0x80 && c <= 0x8A) || c == 0xA8 || c == 0xA9 || c == 0xAF)) || (b == 0x81 && c == 0x9F))) return 3;
  if ((a == 0xE3 && b == 0x80 && c == 0x80) || (a == 0xEF && b == 0xBB && c == 0xBF) || (a == 0xE1 && b == 0x9A && c == 0x80)) return 3;
  return 0;
}

void Lexer::Ident(uint32_t q) {
  for (;; q++) {
    while (q < n && kT.id[(uint8_t)s[q]] == 1) q++;
    if (q >= n) break;
    uint8_t k = kT.id[(uint8_t)s[q]];
    if (k == 0 || (k == 2 && UniSpace(q))) break;
    if (k == 3) {
      if (At(q + 1) != 'u') break;
      t.esc = true;
      if (At(q + 2) == '{') {
        uint32_t e = q + 3;
        while (e < n && e < q + 12 && isxdigit((uint8_t)s[e])) e++;
        if (At(e) == '}') q = e;
      }
    }
  }
  p = q;
}

// p is at the comment. Remembers a /** */.
void Lexer::Comment() {
  uint32_t b = p;
  if (s[p + 1] == '/') {
    const char* e = (const char*)memchr(s + p, '\n', n - p);
    uint32_t q = e ? (uint32_t)(e - s) : n;
    if (const char* r = (const char*)memchr(s + p, '\r', q - p)) q = (uint32_t)(r - s);
    p = q;
    return;
  }
  for (p += 2;;) {
    const char* e = p < n ? (const char*)memchr(s + p, '*', n - p) : nullptr;
    if (!e) {
      p = n;
      break;
    }
    p = (uint32_t)(e - s) + 1;
    if (At(p) == '/') {
      p++;
      break;
    }
  }
  if (!t.nl && memchr(s + b, '\n', p - b)) t.nl = true;
  if (p - b > 4 && s[b + 2] == '*' && s[b + 3] != '/') {
    t.docPos = b, t.docEnd = p;
    if (js && b >= docSeen) {
      docSeen = p;
      std::string_view c(s + b, p - b);
      for (size_t at = 0; (at = c.find('@', at)) != std::string_view::npos; at++) {
        std::string_view r = c.substr(at + 1, 8);
        if (r.starts_with("typedef") || r.starts_with("callback") || r.starts_with("import")) {
          docQueue.push_back({b, p - b});
          break;
        }
      }
    }
  }
}

void Lexer::Lex() {
  t.nl = t.esc = false;
  t.kw = kNo;
  t.docEnd = 0;
  for (;;) {
    if (p >= n) {
      t.t = tEof, t.pos = t.end = p = n;
      return;
    }
    char c = s[p], d;
    switch (kT.cls[(uint8_t)c]) {
      case cSpace: p++; continue;
      case cNl:
        p++;
        t.nl = true;
        if (docMode) {
          while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
          if (At(p) == '*' && At(p + 1) != '/') p++;
        }
        continue;
      case cHigh:
        if (uint32_t l = UniSpace(p)) {
          p += l;
          continue;
        }
        [[fallthrough]];
      case cId: {
        uint32_t b = p;
        Ident(p);
        if (p == b) {  // a lone backslash
          Set(tBad, 1);
          return;
        }
        t.t = tIdent, t.pos = b, t.end = p;
        if (!t.esc) t.kw = Keyword(s + b, p - b);
        return;
      }
      case cDigit: {
      number:
        uint32_t q = p + 1;
        char r = At(q) | 32;
        bool hex = c == '0' && (r == 'x' || r == 'b' || r == 'o');
        for (; q < n; q++) {
          char x = s[q];
          if (kT.id[(uint8_t)x] == 1) continue;
          if (x == '.' && !hex) continue;
          if ((x == '+' || x == '-') && !hex && (s[q - 1] | 32) == 'e') continue;
          break;
        }
        // "1..toString()", "1.5.toFixed()": the second dot is a member access
        uint32_t dots = 0;
        for (uint32_t i = p; i < q; i++)
          if (s[i] == '.' && ++dots == 2) {
            q = i;
            break;
          }
        t.t = tNum, t.pos = p, t.end = p = q;
        return;
      }
      case cQuote: {
        uint32_t q = p + 1;
        for (; q < n; q++) {
          char x = s[q];
          if (x == c) break;
          if (x == '\\') {
            t.esc = true;
            if (At(q + 1) == '\r' && At(q + 2) == '\n') q++;
            q++;
          } else if (x == '\n' || x == '\r') {
            break;
          }
        }
        if (q > n) q = n;
        if (q < n && s[q] == c) q++;
        t.t = tStr, t.pos = p, t.end = p = q;
        return;
      }
      case cBad: Set(tBad, 1); return;
    }
    d = At(p + 1);
    switch (c) {
      case '{': Set(tLBrace, 1); return;
      case '}': Set(tRBrace, 1); return;
      case '(': Set(tLParen, 1); return;
      case ')': Set(tRParen, 1); return;
      case '[': Set(tLBrack, 1); return;
      case ']': Set(tRBrack, 1); return;
      case ';': Set(tSemi, 1); return;
      case ',': Set(tComma, 1); return;
      case ':': Set(tColon, 1); return;
      case '@': Set(tAt, 1); return;
      case '~': Set(tTilde, 1); return;
      case '>': Set(tGt, 1); return;
      case '.':
        if (d >= '0' && d <= '9') goto number;
        if (d == '.' && At(p + 2) == '.') Set(tDots, 3);
        else Set(tDot, 1);
        return;
      case '?':
        if (d == '.' && !(At(p + 2) >= '0' && At(p + 2) <= '9')) Set(tQDot, 2);
        else if (d == '?') At(p + 2) == '=' ? Set(tOpEq, 3) : Set(tQQ, 2);
        else Set(tQuestion, 1);
        return;
      case '=':
        if (d == '>') Set(tArrow, 2);
        else if (d == '=') Set(tEquals, At(p + 2) == '=' ? 3 : 2);
        else Set(tEq, 1);
        return;
      case '!':
        if (d == '=') Set(tEquals, At(p + 2) == '=' ? 3 : 2);
        else Set(tBang, 1);
        return;
      case '<':
        if (d == '=') Set(tRel, 2);
        else if (d == '<') At(p + 2) == '=' ? Set(tOpEq, 3) : Set(tShift, 2);
        else if (d == '!' && At(p + 2) == '-' && At(p + 3) == '-' && js) {  // an HTML comment (sloppy scripts)
          while (p < n && s[p] != '\n') p++;
          continue;
        } else Set(tLt, 1);
        return;
      case '+': d == '+' ? Set(tInc, 2) : d == '=' ? Set(tOpEq, 2) : Set(tPlus, 1); return;
      case '-': d == '-' ? Set(tDec, 2) : d == '=' ? Set(tOpEq, 2) : Set(tMinus, 1); return;
      case '*':
        if (d == '*') At(p + 2) == '=' ? Set(tOpEq, 3) : Set(tPow, 2);
        else d == '=' ? Set(tOpEq, 2) : Set(tStar, 1);
        return;
      case '%': d == '=' ? Set(tOpEq, 2) : Set(tPercent, 1); return;
      case '^': d == '=' ? Set(tOpEq, 2) : Set(tXor, 1); return;
      case '&':
        if (d == '&') At(p + 2) == '=' ? Set(tOpEq, 3) : Set(tLogAnd, 2);
        else d == '=' ? Set(tOpEq, 2) : Set(tBitAnd, 1);
        return;
      case '|':
        if (d == '|') At(p + 2) == '=' ? Set(tOpEq, 3) : Set(tLogOr, 2);
        else d == '=' ? Set(tOpEq, 2) : Set(tBitOr, 1);
        return;
      case '/':
        if (d == '/' || d == '*') {
          Comment();
          continue;
        }
        d == '=' ? Set(tOpEq, 2) : Set(tSlash, 1);
        return;
      case '`':
        t.pos = p;
        Template(p + 1);
        return;
      case '#': {
        uint32_t b = p;
        if (d && kT.cls[(uint8_t)d] != cDigit && kT.id[(uint8_t)d]) {
          Ident(p + 1);
          if (p > b + 1) {
            t.t = tPrivate, t.pos = b, t.end = p;
            return;
          }
          p = b;
        }
        Set(tBad, 1);
        return;
      }
      default: Set(tBad, 1); return;
    }
  }
}

void Lexer::Template(uint32_t q) {
  for (; q < n; q++) {
    char c = s[q];
    if (c == '`') {
      t.t = tTpl, t.end = p = q + 1;
      return;
    }
    if (c == '\\') t.esc = true, q++;
    else if (c == '$' && At(q + 1) == '{') {
      t.t = tTplHead, t.end = p = q + 2;
      return;
    }
  }
  t.t = tTpl, t.end = p = n;
}

void Lexer::TemplateNext() { Template(t.pos + 1); }

bool Lexer::Regex() {
  bool cls = false;
  for (uint32_t q = t.pos + 1; q < n; q++) {
    char c = s[q];
    if (c == '\n' || c == '\r') return false;
    if (c == '\\') q++;
    else if (c == '[') cls = true;
    else if (c == ']') cls = false;
    else if (c == '/' && !cls) {
      q++;
      while (q < n && kT.id[(uint8_t)s[q]] == 1) q++;
      t.t = tRegex, t.end = p = q;
      return true;
    }
  }
  return false;
}

void Lexer::JsxName() {
  while (p < n && (s[p] == '-' || kT.id[(uint8_t)s[p]] == 1 ||
                   (s[p] == ':' && p + 1 < n && kT.cls[(uint8_t)s[p + 1]] == cId)))
    p++;
  if (p != t.end) t.end = p, t.kw = kNo;
}

void Lexer::JsxString() {
  const char* e = t.pos + 1 < n ? (const char*)memchr(s + t.pos + 1, s[t.pos], n - t.pos - 1) : nullptr;
  if (e) t.end = p = (uint32_t)(e - s) + 1;
}

void Lexer::JoinGt() {
  if (t.t != tGt) return;
  uint32_t q = t.pos + 1;
  while (q < t.pos + 3 && At(q) == '>') q++;
  bool eq = At(q) == '=';
  t.t = q == t.pos + 1 ? (eq ? tRel : tGt) : eq ? tOpEq : tShift;
  t.end = p = q + eq;
}

void Lexer::SplitLt() {
  if (t.t == tShift && s[t.pos] == '<') t.t = tLt, t.end = p = t.pos + 1;
}

// The line at q, in the first column, starts a declaration: "export ..", "function f(", "const x =", "import .. from".
bool Lexer::CodeLine(uint32_t q) const {
  uint32_t e = q;
  while (e < n && e < q + 300 && s[e] != '\n') e++;
  std::string_view l(s + q, e - q);
  auto word = [&] {  // takes a word off the line
    size_t i = 0;
    while (i < l.size() && IdChar(l[i])) i++;
    std::string_view w = l.substr(0, i);
    while (i < l.size() && l[i] == ' ') i++;
    l.remove_prefix(i);
    return w;
  };
  auto is = [](std::string_view w, std::initializer_list<const char*> of) {
    for (auto o : of)
      if (w == o) return true;
    return false;
  };
  std::string_view w = word();
  bool exp = w == "export";
  if (exp) {
    if (l.starts_with("{") || l.starts_with("* from")) return true;
    w = word();
    if (w == "default") return true;
  }
  if (w == "import") return l.starts_with("{") || l.starts_with("\"") || l.starts_with("'") || l.starts_with("* as ") || l.find(" from \"") != l.npos || l.find(" from '") != l.npos;
  while (is(w, {"declare", "abstract", "async"})) w = word();
  if (!is(w, {"function", "class", "const", "let", "var", "interface", "type", "enum", "namespace"})) return false;
  if (w == "const" && l.starts_with("enum ")) word();
  bool star = l.starts_with("*");
  if (star) l.remove_prefix(1);
  std::string_view name = word();
  if (exp) return !name.empty() || star || l.starts_with("{") || l.starts_with("[");
  if (w == "function") return !name.empty() && (l.starts_with("(") || l.starts_with("<"));
  if (w == "const" || w == "let" || w == "var" || w == "type")
    return (!name.empty() && (l.starts_with("=") || l.starts_with(":") || l.starts_with("<"))) || ((l.starts_with("{") || l.starts_with("[")) && (l.find("} = ") != l.npos || l.find("] = ") != l.npos));
  return !name.empty() && l.find('{') != l.npos;
}

void Lexer::JsxText(uint32_t from) {
  prevEnd = t.end;
  p = from;
  for (; p < n && s[p] != '<' && s[p] != '{'; p++)
    if (s[p] == '}' || ((!p || s[p - 1] == '\n') && (uint8_t)(s[p] - 'a') < 26 && CodeLine(p))) return Lex();
  t.nl = t.esc = false, t.kw = kNo, t.docEnd = 0;
  if (p >= n) t.t = tEof, t.pos = t.end = p;
  else Set(s[p] == '<' ? tLt : tLBrace, 1);
}

bool Lexer::ArrowAhead() const {
  uint32_t q = p;
  for (;;) {
    while (q < n && (s[q] == ' ' || s[q] == '\t')) q++;
    if (At(q) != '/' || At(q + 1) != '*') break;
    std::string_view r(s + q, std::min<uint32_t>(n - q, 200));
    size_t e = r.find("*/", 2);
    if (e == std::string_view::npos) return false;
    q += (uint32_t)e + 2;
  }
  return At(q) == '=' && At(q + 1) == '>';
}

}  // namespace lang::ts
