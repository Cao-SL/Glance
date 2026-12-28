// Reading over code without parsing it: the function bodies of a stub, and the bounded look ahead that tells arrow
// functions, type arguments and the like from what else could start the same way.
#include "parser.h"

namespace lang::ts {

namespace {
enum : uint8_t { fBrace, fParen, fBrack, fHole /* ${ } of a template, { } in JSX */, fTag, fKids };
enum : uint8_t { xCtl = 1, xObj = 2, xNoThis = 4, xClosing = 8, xTpl = 16 };
}  // namespace

// The current token is an opening bracket: reads to behind the bracket that closes it. False when the text (or the
// budget) ends first. `mark`: the code read over belongs to the unit, so its identifiers, modules and this.x fields are
// noted. Otherwise only the ends of the parentheses are, so that no part of the text is looked over more than once.
//
// Without a parser, '/' and '<' are told apart by the token before them: behind an operand they are operators.
bool Parser::Skip(bool mark, uint32_t budget) {
  const size_t base = frames.size();
  Tk pt = tEof;     // the token before
  Kw pk = kNo;
  bool pdot = false;
  uint8_t pf = 0;   // the flags of the bracket it closed
  uint32_t braces = 0, noThis = 0;
  bool pendFn = false, pendCls = false, ok = false;

  auto operand = [&] {
    switch (pt) {
      case tIdent:
        if (pdot || pk == kNo) return true;
        if (pk == kThis || pk == kSuper || pk == kNull || pk == kTrue || pk == kFalse) return true;
        return pk > kLastReserved && pk != kYield && pk != kAwait;
      case tPrivate: case tNum: case tStr: case tTpl: case tRegex: case tRBrack: case tInc: case tDec: return true;
      case tRParen: return !(pf & xCtl);
      case tRBrace: return (pf & xObj) != 0;
      default: return false;
    }
  };
  auto push = [&](uint8_t kind, uint8_t flags) {
    uint32_t slot = kNone;
    if (kind == fParen && !mark && (parens.empty() || parens.back().pos < t.pos)) {
      slot = (uint32_t)parens.size();
      parens.push_back({t.pos, 0});
    }
    if (kind == fBrace || kind == fHole) braces++;
    if (flags & xNoThis) noThis++;
    frames.push_back({kind, flags, slot});
  };
  auto pop = [&] {
    Frame f = frames.back();
    frames.pop_back();
    if (f.kind == fBrace || f.kind == fHole) braces--;
    if (f.flags & xNoThis) noThis--;
    return f;
  };
  auto step = [&] { pt = t.t, pk = t.kw, Next(); };
  auto inJsx = [&] { return frames.size() > base && (frames.back().kind == fKids || frames.back().kind == fTag); };
  // behind the '>' that ends an element
  auto afterElement = [&] {
    if (frames.size() > base && frames.back().kind == fKids) JsxText(t.end);
    else step(), pt = tStr;
  };

  while (budget--) {
    if (!(budget & 4095) && cancel && cancel->load(std::memory_order_relaxed)) p = n, Next();  // see Statement
    if (t.t == tEof) break;
    const uint8_t top = frames.size() > base ? frames.back().kind : (uint8_t)fBrace;
    if (top == fTag) {
      switch (t.t) {
        case tIdent:
          JsxName();
          if (mark) SkipName(t, false);
          step();
          break;
        case tEq:
          step();
          if (t.t == tStr) JsxString(), step();
          break;
        case tLBrace: push(fHole, 0), pdot = false, step(); break;
        case tLt:
          if (pt == tEq) {
            push(fTag, 0), step();
            frames.back().slot = t.pos;
          } else {
            State sv = Save();
            uint32_t end = AngleSkip(500) ? t.pos : 0;
            Restore(sv);
            step();
            while (end && t.t != tEof && t.pos < end) {
              if (mark && t.t == tIdent && !t.reserved()) SkipName(t, false);
              step();
            }
          }
          break;
        case tSlash:
          step();
          if (t.t == tGt) pop(), afterElement();
          break;
        case tSemi: case tRBrace: case tRParen: case tRBrack:  // not finished
          pop();
          if (frames.size() > base && frames.back().kind == fKids) JsxText(t.pos);
          break;
        case tGt:
          if (frames.back().flags & xClosing) {
            for (uint32_t up = frames.back().slot; up; up--) frames.pop_back();
            pop();
            if (frames.size() > base && frames.back().kind == fKids) pop();
            afterElement();
          } else {
            frames.back().kind = fKids;
            JsxText(t.end);
          }
          break;
        default: step(); break;
      }
      continue;
    }
    if (top == fKids) {
      if (t.t == tLBrace) {
        push(fHole, 0), pdot = false, step();
      } else if (t.t == tLt) {
        step();
        bool closing = t.t == tSlash;
        uint32_t up = 0;
        if (closing) {  // </div> behind <div><span>: it closes both
          step();
          for (uint32_t i = 0; i < 50 && i < frames.size() - base; i++) {
            const Frame& f = frames[frames.size() - 1 - i];
            if (f.kind != fKids) break;
            if (SameTag(f.slot, t.pos)) {
              up = i;
              break;
            }
          }
        }
        push(fTag, closing ? xClosing : 0);
        frames.back().slot = closing ? up : t.pos;
      } else {  // code again: the elements are not closed
        while (inJsx()) pop();
        pt = tSemi, pk = kNo, pdot = false;
        if (frames.size() == base) break;
      }
      continue;
    }

    if (mark && js && !bodies && t.docEnd) DocIdents(DocOf(t));
    bool dot = pt == tDot || pt == tQDot;
    switch (t.t) {
      case tLBrace: {
        uint8_t in = frames.size() > base ? frames.back().flags : 0;
        bool inObj = top == fBrace && (in & xObj);
        uint8_t fl = 0;
        if (pendCls) fl = xObj, pendCls = false;
        else if (pt == tRParen) fl = pendFn || inObj ? xNoThis : 0, pendFn = false;
        else if (pt == tColon) fl = top == fBrace && !inObj ? 0 : xObj;
        else if (pt != tEof && pt != tArrow && pt != tSemi && pt != tLBrace && pt != tRBrace && !operand() &&
                 !(pt == tIdent && (pk == kElse || pk == kDo || pk == kTry || pk == kFinally))) fl = xObj;
        push(fBrace, fl);
        break;
      }
      case tLParen:
        push(fParen, pt == tIdent && !pdot && (pk == kIf || pk == kWhile || pk == kFor || pk == kWith) ? xCtl : 0);
        break;
      case tLBrack: push(fBrack, 0); break;
      case tTplHead: push(fHole, xTpl); break;
      case tRBrace: {
        if (!braces) goto done;
        while (frames.back().kind != fBrace && frames.back().kind != fHole) pop();
        Frame f = pop();
        pf = f.flags;
        if (f.kind == fHole) {
          if (f.flags & xTpl) {
            TemplateNext();
            if (t.t == tTplHead) push(fHole, xTpl);
          } else if (frames.back().kind == fKids) {
            JsxText(t.end);
            continue;
          }
        }
        break;
      }
      case tRParen: case tRBrack: {
        uint8_t want = t.t == tRParen ? fParen : fBrack;
        if (frames.empty() || frames.size() <= base) break;
        if (frames.back().kind != want) {
          // a missing bracket inside: only taken for one when the one before matches
          if (frames.size() < base + 2 || frames.back().kind == fBrace || frames.back().kind == fHole ||
              frames[frames.size() - 2].kind != want)
            break;
          pop();
        }
        Frame f = pop();
        pf = f.flags;
        if (f.slot != kNone) parens[f.slot].end = t.end;
        break;
      }
      case tOpEq:
        if (s[t.pos] != '/') break;
        [[fallthrough]];
      case tSlash:
        if (!operand()) Regex();
        break;
      case tLt:
        if (jsx && At(t.end) == '/') {  // {a.</i>: the { } is not finished
          size_t i = frames.size();
          while (i > base + 1 && frames.size() - i < 50 && frames[i - 1].kind != fHole) i--;
          if (i > base + 1 && frames[i - 1].kind == fHole && frames[i - 2].kind == fKids && SameTag(frames[i - 2].slot, t.end + 1)) {
            while (!inJsx()) pop();
            continue;
          }
        }
        if (jsx && !operand() && (IdChar(At(Blank(t.end))) || At(Blank(t.end)) == '>')) {
          bool generic = false;
          if (!js && At(Blank(t.end)) != '>') {  // .tsx: <T>(x: T) => .., <T,>, <T extends U> are types or arrow functions
            State sv = Save();
            Next();
            if (Is(kConst)) Next();
            Next();
            if (t.t == tComma || Is(kExtends)) generic = true;
            else if (t.t == tGt && At(t.end) == '(') Next(), generic = ParenArrow();
            Restore(sv);
          }
          if (!generic) {
            push(fTag, 0), step();
            frames.back().slot = t.pos;
            continue;
          }
        }
        break;
      case tStr:
        if (mark && (pt == tLBrack || ((pt == tLBrace || pt == tComma) && frames.back().kind == fBrace))) {  // { "name": .. }, ["name"]
          if (Peek().t == (pt == tLBrack ? tRBrack : tColon)) Mark(StrAtom(t));
        }
        break;
      case tPrivate:
        if (mark) SkipName(t, true);
        break;
      case tIdent: {
        if (t.kw == kFunction && !dot) pendFn = true;
        else if (t.kw == kClass && !dot) pendCls = true;
        if (!mark && !noteThis) break;
        if (t.kw == kThis) {
          if (st.thisFields && !noThis && !dot) ThisTarget();
          break;
        }
        if (!mark) break;
        if ((t.kw == kRequire || t.kw == kImport) && !dot && !bodies) {
          uint32_t start = t.pos;
          State sv = Save();
          Next();
          if (Eat(tLParen) && t.t == tStr) ReqModule(start, true);
          Restore(sv);
        }
        bool key = (pt == tLBrace || pt == tComma) && frames.size() > base && (frames.back().flags & xObj);
        if (dot || t.kw == kNo) {
          SkipName(t, dot);
        } else if (t.reserved()) {
          if (key && (At(t.end) == ':' || At(t.end) == '(')) SkipName(t, true);
        } else {
          // words that are names only where the grammar does not expect them
          uint32_t q = t.end;
          while (At(q) == ' ') q++;
          char c = At(q);
          bool word = t.kw == kUndefined;
          if (t.kw >= kAny) word = word || (!js && (pt == tColon || pt == tLt || pt == tBitOr || pk == kAs));
          else word = t.kw == kAwait || (q > t.end && IdChar(c)) || c == '{' || c == '"' || c == '\'' || c == '*' || (c == '[' && t.kw == kLet);
          if (!word || (word && c == ':' && key)) SkipName(t, false);
        }
        break;
      }
      default: break;
    }
    pdot = dot;
    step();
    if (frames.size() == base) {
      ok = true;
      break;
    }
  }
done:
  frames.resize(base);
  if (mark && !ok) Err();
  return ok;
}

// The tag names at a and b are the same.
bool Parser::SameTag(uint32_t a, uint32_t b) const {
  auto in = [&](uint32_t q) { return IdChar(At(q)) || At(q) == '.' || At(q) == '-' || At(q) == ':'; };
  while (in(a) && At(a) == At(b)) a++, b++;
  return !in(a) && !in(b);
}

// How many elements further out the one is that the closing tag with its name at q belongs to; 0 when it is that one, -1 when
// there is none.
int Parser::TagCloses(uint32_t q) const {
  q = Blank(q);
  for (size_t i = 0; i < 50 && i < tagsOpen.size(); i++) {
    uint32_t a = tagsOpen[tagsOpen.size() - 1 - i];
    if (a == kNone) break;
    if (SameTag(a, q)) return (int)i;
  }
  return -1;
}

// this.x = this.x.bind(this) declares nothing: is the value behind `from` the field itself?
bool Parser::SelfAssign(uint32_t from, Span name) const {
  while (At(from) == ' ') from++;
  std::string_view r(s + from, n - from), nm(s + name.pos, name.len);
  return r.starts_with("this.") && r.substr(5).starts_with(nm) && !IdChar(At(from + 5 + name.len));
}

// An identifier in code that is not parsed. With bodies it still gets a reference.
void Parser::SkipName(const Tok& k, bool member) {
  Atom a = IdentAtom(k);
  if (!bodies) return;
  ExprId e = NewExpr(member ? ExprKind::Other : ExprKind::Name, k.pos);
  E(e).name = a;
  E(e).span = E(e).nameSpan = k.span();
  Ref(k.span(), RefKind::Expr, e);
}

// Too deep to go on: reads over the current bracket, or the current token.
void Parser::DeepSkip() {
  Err();
  if (t.t == tLParen || t.t == tLBrack || t.t == tLBrace) {
    if (!Skip(true) && t.t == tRBrace) return;
    return;
  }
  if (t.t == tIdent && !t.reserved()) SkipName(t, false);
  if (t.t != tEof) Next();
}

uint32_t Parser::ParenEnd() {
  auto it = std::lower_bound(parens.begin(), parens.end(), t.pos, [](const Paren& a, uint32_t b) { return a.pos < b; });
  if (it != parens.end() && it->pos == t.pos) return it->end;
  State sv = Save();
  uint32_t end = Skip(false) ? prevEnd : 0;
  Restore(sv);
  return end;
}

// '(' starts an arrow function when "=>" follows its ')', or in TypeScript ": Type =>". What can not be a parameter
// ends the look ahead at once, so that nearly all parentheses are told by a token or two.
bool Parser::ParenArrow() {
  State sv = Save();
  bool maybe = false;
  uint32_t end = 0;
  for (;;) {
    Next();
    if (t.t == tRParen) {
      maybe = true, end = t.end;
      break;
    }
    if (t.t == tDots || t.t == tLBrace || t.t == tLBrack || (!js && t.t == tAt)) {
      maybe = true;
      break;
    }
    if (t.t != tIdent || (t.reserved() && t.kw != kThis)) break;
    Next();
    if (t.t == tComma) continue;
    if (t.t == tRParen) {
      maybe = true, end = t.end;
    } else if (t.t == tEq || (!js && t.t == tColon)) {
      maybe = true;
    } else if (!js && t.t == tQuestion) {
      Next();
      maybe = t.t == tColon || t.t == tComma || t.t == tRParen;
    }
    break;
  }
  bool res = false;
  if (maybe) {
    if (!end) {
      Restore(sv);
      end = ParenEnd();
    }
    if (end) {
      p = end;
      Lex();
      if (t.t == tArrow) res = true;  // also on the next line, as TypeScript has it
      else if (t.t == tColon && !js) res = TypeThenArrow();
    }
  }
  Restore(sv);
  return res;
}

static bool TypeWord(const Tok& k) {
  return !k.reserved() || k.kw == kVoid || k.kw == kNull || k.kw == kThis || k.kw == kTypeof || k.kw == kTrue || k.kw == kFalse ||
         k.kw == kNew || k.kw == kExtends || k.kw == kImport || k.kw == kConst || k.kw == kIn;
}

// At the ':' behind ")". Between the '?' and ':' of a conditional expression, "(a) : b => c" is an arrow function only
// when the ':' of the conditional still follows, as in TypeScript.
bool Parser::TypeThenArrow() {
  Next();
  int angle = 0;
  bool cond = false, found = false;
  for (int left = 400; left > 0 && !found; left--) {
    SplitLt();
    switch (t.t) {
      case tIdent:
        if (!TypeWord(t)) return false;
        if (t.kw == kExtends) cond = true;
        Next();
        break;
      case tStr: case tNum: case tTpl: case tDot: case tBitOr: case tBitAnd: case tMinus: Next(); break;
      case tLBrace: case tLParen: case tLBrack:
        if (t.t == tLParen ? !ParenEnd() : false) return false;
        if (!Skip(false, 4000)) return false;
        break;
      case tLt: angle++, Next(); break;
      case tGt:
        if (--angle < 0) return false;
        Next();
        break;
      case tComma:
        if (!angle) return false;
        Next();
        break;
      case tQuestion: case tColon:
        if (!cond) return false;
        Next();
        break;
      case tArrow:
        if (!angle) found = true;
        Next();
        break;
      default: return false;
    }
  }
  if (!found || !st.inCond) return found;
  for (int left = 2000, open = 0; left > 0; left--) {
    switch (t.t) {
      case tQuestion: open++, Next(); break;
      case tColon:
        if (!open--) return true;
        Next();
        break;
      case tLBrace: case tLParen: case tLBrack:
        if (!Skip(false, 4000)) return false;
        break;
      case tComma: case tSemi: case tRParen: case tRBrack: case tRBrace: case tEof: case tTplHead: return false;
      default: Next(); break;
    }
  }
  return false;
}

bool Parser::AngleSkip(uint32_t budget) {
  int depth = 0;
  bool cond = false, flat = true;
  while (budget--) {
    SplitLt();
    switch (t.t) {
      case tLt: depth++, Next(); break;
      case tGt:
        Next();
        if (!--depth) return true;
        break;
      case tIdent:
        if (!TypeWord(t)) goto no;
        if (t.kw == kExtends) cond = true;
        Next();
        break;
      case tStr: case tNum: case tTpl: case tDot: case tBitOr: case tBitAnd: case tMinus: case tComma: case tArrow: case tEq:
      case tDots:
        Next();
        break;
      case tQuestion: case tColon:
        if (!cond) goto no;
        Next();
        break;
      case tLBrace: case tLParen: case tLBrack:
        flat = false;
        if (!Skip(false, budget)) return false;
        break;
      case tTplHead:  // `a${T}b`
        while (t.t == tTplHead) {
          Next();
          for (int left = 50; t.t != tRBrace && t.t != tEof && left--;) Next();
          if (t.t != tRBrace) return false;
          TemplateNext();
        }
        Next();
        break;
      default: goto no;
    }
  }
no:
  if (flat) angleFail = std::max(angleFail, t.pos);
  return false;
}

bool Parser::GenericArrow() {
  State sv = Save();
  bool res = false;
  if (jsx) {  // <T,>(x) => .., <T extends U>(x) => ..; <T>( is an element
    Next();
    if (Is(kConst)) Next();
    if (t.t == tIdent) {
      Next();
      if (t.t == tComma) res = true;
      else if (Is(kExtends)) Next(), res = t.t != tEq && t.t != tGt && t.t != tSlash;
    }
    Restore(sv);
    if (!res) return false;
  }
  uint32_t keep = angleFail;
  res = AngleSkip(1000) && t.t == tLParen && ParenArrow();
  angleFail = keep;
  Restore(sv);
  return res;
}

// f<T>(x), f<T>`x`, new C<T>, f<T>; : TypeScript's rule. Arguments follow, or something that can not go on an
// expression after a '>'.
bool Parser::CallTypeArgs() {
  if (js || t.pos < angleFail) return false;
  State sv = Save();
  bool res = false;
  if (AngleSkip(500)) switch (t.t) {
      case tLParen: case tTpl: case tTplHead: case tEof: res = true; break;
      case tLt: case tGt: case tPlus: case tMinus: res = false; break;
      case tIdent:
        res = t.nl || t.kw == kIn || t.kw == kInstanceof || t.kw == kAs || t.kw == kSatisfies;
        break;
      case tNum: case tStr: case tPrivate: case tLBrack: case tLBrace: case tBang: case tTilde: case tInc: case tDec: case tAt: case tSlash:
        res = t.nl;
        break;
      default: res = true; break;
    }
  Restore(sv);
  return res;
}

}  // namespace lang::ts
