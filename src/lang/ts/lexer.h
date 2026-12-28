// The TypeScript / JavaScript tokenizer. It is driven by the parser: a token is made only when it is asked for, and
// where the grammar decides what a character means ('/', '}' of a template, everything in JSX) the parser asks for the
// current token to be read again in that sense.
#pragma once
#include "../model.h"

namespace lang::ts {

enum Tk : uint8_t {
  tEof, tIdent, tPrivate, tNum, tStr, tTpl, tTplHead, tRegex,
  tLBrace, tRBrace, tLParen, tRParen, tLBrack, tRBrack,
  tSemi, tComma, tDot, tDots, tQDot, tQuestion, tColon, tAt, tArrow,
  tEq, tOpEq,  // = and the compound assignments
  // binary operators; '>' always comes alone (type argument lists), Lexer::JoinGt() puts >>, >= ... together
  tLt, tGt, tQQ, tLogOr, tLogAnd, tBitOr, tXor, tBitAnd, tEquals, tRel, tShift, tPlus, tMinus, tStar, tSlash, tPercent, tPow,
  tInc, tDec, tBang, tTilde, tBad,
};

// Keywords. The reserved words come first; the others are names except where the grammar expects them.
enum Kw : uint8_t {
  kNo,
  kBreak, kCase, kCatch, kClass, kConst, kContinue, kDebugger, kDefault, kDelete, kDo, kElse, kEnum, kExport, kExtends,
  kFalse, kFinally, kFor, kFunction, kIf, kImport, kIn, kInstanceof, kNew, kNull, kReturn, kSuper, kSwitch, kThis,
  kThrow, kTrue, kTry, kTypeof, kVar, kVoid, kWhile, kWith,
  kLastReserved = kWith,
  kAbstract, kAccessor, kAs, kAsserts, kAsync, kAwait, kConstructor, kDeclare, kDefer, kExports, kFrom, kGet, kGlobal,
  kImplements, kInfer, kInterface, kIs, kKeyof, kLet, kModule, kNamespace, kOf, kOut, kOverride, kPrivate, kProtected,
  kPrototype, kPublic, kReadonly, kRequire, kSatisfies, kSet, kStatic, kType, kUnique, kUsing, kYield,
  // the names of built-in types
  kAny, kBigint, kBoolean, kNever, kNumber, kObject, kString, kSymbol, kUndefined, kUnknown,
};

struct Tok {
  Tk t = tEof;
  Kw kw = kNo;
  bool nl = false;   // a line break before it
  bool esc = false;  // holds a backslash
  uint32_t pos = 0, end = 0;
  uint32_t docPos = 0, docEnd = 0;  // the /** */ comment right before it (docEnd 0: none)
  Span span() const { return {pos, end - pos}; }
  bool reserved() const { return kw != kNo && kw <= kLastReserved; }
};

class Lexer {
 public:
  void Next() {
    prevEnd = t.end;
    Lex();
  }

 protected:
  struct State {
    Tok t;
    uint32_t p, prevEnd;
  };
  State Save() const { return {t, p, prevEnd}; }
  void Restore(const State& s) { t = s.t, p = s.p, prevEnd = s.prevEnd; }
  void Lex();
  // the character at q, 0 behind the end
  char At(uint32_t q) const { return q < n ? s[q] : 0; }
  uint32_t Blank(uint32_t q) const {  // behind white space
    while (q < n && (s[q] == ' ' || s[q] == '\t' || s[q] == '\r' || s[q] == '\n')) q++;
    return q;
  }
  // Reads the current token again: '/' as a regular expression (false: it is none), '}' as the next piece of a
  // template, a name / string as JSX wants it, '>' with the operator characters behind it.
  bool Regex();
  void TemplateNext();
  void JsxName();
  void JsxString();
  void JoinGt();
  void SplitLt();  // "<<" as '<' (and another '<' behind it): Array<<T>(x: T) => void>
  // Reads JSX text from `from` on: the current token is then the '<' or '{' that ends it (or the end). Text has no '}',
  // and no line of it looks like the start of a declaration: an element is not closed then, and the token is one of code.
  void JsxText(uint32_t from);
  // "=>" follows the current token on the same line
  bool ArrowAhead() const;
  bool CodeLine(uint32_t q) const;
  static bool IdChar(char c);

  const char* s = nullptr;
  uint32_t n = 0;       // the end of what is read
  uint32_t p = 0;       // behind the current token
  uint32_t prevEnd = 0; // the end of the token before the current one
  Tok t;
  bool docMode = false;  // inside a JSDoc comment: a '*' at the start of a line is not a token
  bool js = false;
  // JavaScript: JSDoc comments that declare something on their own (@typedef, @callback, @import), not handled yet
  std::vector<Span> docQueue;
  uint32_t docSeen = 0;

 private:
  uint32_t UniSpace(uint32_t q) const;  // the length of a non-ASCII white space character at q, 0 if it is none
  void Ident(uint32_t q);
  void Template(uint32_t q);
  void Comment();
  void Set(Tk k, uint32_t len) { t.t = k, t.pos = p, p += len, t.end = p; }
};

}  // namespace lang::ts
