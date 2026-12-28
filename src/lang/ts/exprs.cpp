// Expressions.
#include "parser.h"

namespace lang::ts {

namespace {
// Inside brackets, what the outside says about "in" and ':' does not count.
template <class C>
struct Inner {
  C& c;
  bool noIn, inCond;
  explicit Inner(C& ctx) : c(ctx), noIn(ctx.noIn), inCond(ctx.inCond) { c.noIn = c.inCond = false; }
  ~Inner() { c.noIn = noIn, c.inCond = inCond; }
};
}  // namespace

ExprId Parser::Expression() {
  uint32_t pos = t.pos;
  ExprId a = Assign();
  while (t.t == tComma) {
    Next();
    compound = true;
    ExprId b = Assign();
    a = Bin(Op::Comma, pos, a, b);
  }
  return a;
}

// An arrow function or a yield starts here.
bool Parser::ArrowStart(ExprId& out) {
  uint32_t pos = t.pos;
  if (t.t == tIdent) {
    if (t.kw == kYield && st.gen) {
      direct = false;
      Next();
      bool all = !t.nl && Eat(tStar);
      ExprId v = 0;
      if (!t.nl && t.t != tRParen && t.t != tRBrack && t.t != tRBrace && t.t != tComma && t.t != tSemi && t.t != tColon &&
          t.t != tEof && !Is(kIn) && !Is(kOf))
        v = Assign();
      if (all) v = Un(ExprKind::Element, Op::None, pos, v);
      if (v) rets.push_back(v);
      size_t m = tmp.size();
      if (v) tmp.push_back(v);
      List l = TakeE(m);
      out = NewExpr(ExprKind::Other, pos);
      E(out).args = l;
      EndE(out);
      return true;
    }
    if (t.kw == kAsync) {
      State sv = Save();
      Next();
      bool is = false;
      if (!t.nl) {
        if (IsName()) is = ArrowAhead();
        else if (t.t == tLParen) is = ParenArrow();
        else if (t.t == tLt && !js) is = GenericArrow();
      }
      if (is) return out = Arrow(pos, true), true;
      Restore(sv);
    }
    if (!t.reserved() && ArrowAhead()) return out = Arrow(pos, false), true;
    return false;
  }
  if ((t.t == tLParen && ParenArrow()) || (t.t == tLt && !js && GenericArrow())) return out = Arrow(pos, false), true;
  return false;
}

ExprId Parser::Arrow(uint32_t pos, bool async) {
  bool dir = direct;
  direct = false;
  Hide h(*this, !dir);
  ExprId e = NewExpr(ExprKind::Lambda, pos);
  DeclId fn = NewDecl(DeclKind::Function, F_Local | (async ? F_Async : 0), pos);
  E(e).decl = fn;
  FnOpt o;
  o.lambda = e, o.arrow = true, o.async = async;
  if (dir) o.doc = fnDoc, fnDoc = {};
  FnRest(fn, pos, o);
  if (dir) direct1 = fn;
  return EndE(e);
}

ExprId Parser::Assign() {
  if (Deep()) return DeepSkip(), 0;
  uint32_t pos = t.pos;
  const size_t tf = thisF.size();
  ExprId a;
  if (ArrowStart(a)) return a;
  a = Conditional();
  if (t.t == tGt) JoinGt();
  if (t.t != tEq && t.t != tOpEq) return a;
  compound = true;
  const uint32_t field = ThisField(tf, pos, a);
  Next();
  ExprId b = Assign();
  if (field != kNone) thisF[field].init = b;
  ExprId r = NewExpr(ExprKind::Assign, pos);
  E(r).a = a, E(r).b = b;
  return EndE(r);
}

ExprId Parser::Conditional() {
  uint32_t pos = t.pos;
  ExprId a = Binary(0);
  if (t.t != tQuestion) return a;
  // a ? b : c ? d : e ...: a loop, since such chains can be long
  compound = true;
  size_t m = tmp.size();
  ExprId last = 0;
  while (t.t == tQuestion) {
    Next();
    tmp.push_back(pos), tmp.push_back(a);
    bool noIn = st.noIn, inCond = st.inCond;
    st.noIn = false, st.inCond = true;
    ExprId b = Assign();
    st.noIn = noIn, st.inCond = inCond;
    tmp.push_back(b);
    if (!Expect(tColon)) {
      last = 0;
      break;
    }
    pos = t.pos;
    const size_t tf = thisF.size();
    if (ArrowStart(last)) break;
    last = a = Binary(0);
    if (t.t == tEq || t.t == tOpEq) {
      const uint32_t field = ThisField(tf, pos, a);
      Next();
      ExprId v = Assign();
      if (field != kNone) thisF[field].init = v;
      ExprId r = NewExpr(ExprKind::Assign, pos);
      E(r).a = a, E(r).b = v;
      last = EndE(r);
      break;
    }
  }
  while (tmp.size() > m) {
    ExprId r = NewExpr(ExprKind::Cond, tmp[tmp.size() - 3]);
    E(r).a = tmp[tmp.size() - 2], E(r).b = tmp.back(), E(r).c = last;
    tmp.resize(tmp.size() - 3);
    last = EndE(r);
  }
  return last;
}

int Parser::Prec(const Tok& k) {
  switch (k.t) {
    case tQQ: return 1;
    case tLogOr: return 2;
    case tLogAnd: return 3;
    case tBitOr: return 4;
    case tXor: return 5;
    case tBitAnd: return 6;
    case tEquals: return 7;
    case tLt: case tGt: case tRel: return 8;
    case tShift: return 9;
    case tPlus: case tMinus: return 10;
    case tStar: case tSlash: case tPercent: return 11;
    case tPow: return 12;
    case tIdent: return k.kw == kIn || k.kw == kInstanceof || k.kw == kAs || k.kw == kSatisfies ? 8 : 0;
    default: return 0;
  }
}

ExprId Parser::Binary(int min) {
  if (Deep()) return DeepSkip(), 0;
  uint32_t pos = t.pos;
  ExprId a = Unary();
  for (;;) {
    if (t.t == tGt) JoinGt();
    int pr = Prec(t);
    if (!pr || pr <= min) return a;
    if (jsx && t.t == tLt && At(t.end) == '/' && TagCloses(t.end + 1) >= 0) return a;  // {a.</i>: the { } is not finished
    Op op = Op::Arith;
    if (t.t == tIdent) {
      if (t.kw == kIn) {
        if (st.noIn) return a;
        op = Op::Compare;
      } else if (t.kw == kInstanceof) {
        compound = true;
        Next();
        ExprId b = Binary(pr), r = NewExpr(ExprKind::Is, pos);
        TypeId ty = TypeOfExpr(b, {});
        E(r).a = a, E(r).b = b, E(r).type = ty;
        a = EndE(r);
        continue;
      } else {  // as, satisfies
        if (js || t.nl) return a;
        const bool value = !quiet && !hide && pos == initPos && t.kw == kAs;
        Next();
        if (Is(kConst)) {
          a = AsConst(a, pos);
          continue;
        }
        if (value && compound) {  // f() as T: only T tells what it is
          DropValue();
          direct1 = kNone;
          compound = false;
        }
        bool dir = !compound;
        TypeId ty;
        {
          Hide h(*this, !dir);
          ty = ParseType();
        }
        if (value) castType = ty, castEnd = prevEnd;
        ExprId r = NewExpr(ExprKind::Cast, pos);
        E(r).a = a, E(r).type = ty;
        a = EndE(r);
        continue;
      }
    } else if (t.t == tQQ) {
      op = Op::Coalesce;
    } else if (t.t == tLogOr || t.t == tLogAnd) {
      op = Op::Logical;
    } else if (pr == 7 || pr == 8) {
      op = Op::Compare;
    }
    compound = true;
    bool pow = t.t == tPow;
    Next();
    ExprId b = Binary(pow ? pr - 1 : pr);
    a = Bin(op, pos, a, b);
  }
}

// "as const", at the const: a Cast to a Prim of that name.
ExprId Parser::AsConst(ExprId a, uint32_t pos) {
  const TypeId ty = bodies ? NewType(TypeKind::Prim, t.pos) : 0;
  Next();
  if (!bodies) return a;
  const Atom w = Intern("const");
  T(ty).name = w, EndT(ty);
  const ExprId r = NewExpr(ExprKind::Cast, pos);
  E(r).a = a, E(r).type = ty;
  return EndE(r);
}

ExprId Parser::Unary() {
  if (Deep()) return DeepSkip(), 0;
  uint32_t pos = t.pos;
  Op op = Op::Arith;
  switch (t.t) {
    case tBang: op = Op::Not; break;
    case tTilde: case tPlus: case tMinus: case tInc: case tDec: break;
    case tLt:
      if (js || jsx) return Postfix(Primary(), pos, true);
      {  // <T>x
        bool dir = direct;
        Next();
        if (Is(kConst)) {
          const uint32_t at = t.pos;
          Next();
          Expect(tGt);
          const ExprId a = Unary(), r = NewExpr(ExprKind::Cast, pos);
          const TypeId ty = bodies ? NewType(TypeKind::Prim, at) : 0;
          if (ty) {
            const Atom w = Intern("const");
            T(ty).name = w, T(ty).span.len = 5;
          }
          E(r).a = a, E(r).type = ty;
          return EndE(r);
        }
        TypeId ty;
        {
          Hide h(*this, !dir);
          direct = false;
          ty = ParseType();
        }
        Expect(tGt);
        direct = dir;
        const size_t nd = u.decls.size(), nt = u.types.size(), nl = u.lists.size();
        const bool value = !quiet && !hide && pos == initPos;
        const ExprId a = Unary();
        if (value) {
          if (compound) {
            const size_t d0 = initDecls, t0 = initTypes, l0 = initLists;
            initDecls = nd, initTypes = nt, initLists = nl;
            DropValue();
            initDecls = d0, initTypes = t0, initLists = l0;
            direct1 = kNone, compound = false;
          }
          castType = ty, castEnd = prevEnd;
        }
        const ExprId r = NewExpr(ExprKind::Cast, pos);
        E(r).a = a, E(r).type = ty;
        return EndE(r);
      }
    case tIdent:
      switch (t.kw) {
        case kTypeof: op = Op::Other; break;
        case kDelete: op = Op::Not; break;  // a boolean, like "!"
        case kVoid: {
          direct = false, compound = true;
          Next();
          bool lit = t.t == tNum;
          ExprId a = Unary();
          if (lit && a && u.exprs[a].kind == ExprKind::Literal) {
            E(a).lit = Lit::Undefined, E(a).name = 0, E(a).span.pos = pos;
            return EndE(a);
          }
          size_t m = tmp.size();
          if (a) tmp.push_back(a);
          List l = TakeE(m);
          ExprId r = NewExpr(ExprKind::Other, pos);
          E(r).args = l;
          return EndE(r);
        }
        case kAwait: {
          // "await" is only a name in scripts, outside async functions
          if (!st.async) {
            Tok k = Peek();
            bool operand = k.t == tIdent ? !(k.kw == kIn || k.kw == kOf || k.kw == kInstanceof || k.kw == kAs) && !k.nl
                                         : k.t == tNum || k.t == tStr || k.t == tTpl || k.t == tTplHead || k.t == tLBrace ||
                                               (k.t == tLParen && !st.fn) || (k.t == tLBrack && !st.fn);
            if (!operand) return Postfix(Primary(), pos, true);
          }
          direct = false, compound = true;
          Next();
          ExprId a = Unary();
          return Un(ExprKind::Await, Op::None, pos, a);
        }
        default: return Postfix(Primary(), pos, true);
      }
      break;
    default: return Postfix(Primary(), pos, true);
  }
  direct = false, compound = true;
  Next();
  ExprId a = Unary();
  return Un(ExprKind::Unary, op, pos, a);
}

List Parser::Args(bool req, uint32_t pos) {  // at '('
  Inner in(st);
  size_t m = tmp.size();
  Next();
  if (req && t.t == tStr) ReqModule(pos, st.fn > 0);
  while (t.t != tRParen && t.t != tEof) {
    uint32_t at = t.pos;
    if (t.t == tDots) {
      Next();
      ExprId a = Assign();
      tmp.push_back(Un(ExprKind::Spread, Op::None, at, a));
    } else {
      tmp.push_back(Assign());
    }
    if (!Eat(tComma) && t.t != tRParen) {
      Err();
      if (t.t == tSemi || t.t == tRBrace || t.t == tRBrack || (t.nl && t.reserved())) break;
      if (t.pos == at) Next();
    }
  }
  Expect(tRParen);
  return TakeE(m);
}

// The word on the line after a '.' that ended one: a member, or the next statement of code not finished yet? The latter
// when another word follows (TypeScript's rule), or when it is one of these.
bool Parser::NewStatement() {
  if (t.kw == kIf || t.kw == kFor || t.kw == kWhile || t.kw == kSwitch || t.kw == kTry) return true;
  const Tok k = Peek();
  return k.t == tIdent && !k.nl;
}

ExprId Parser::Postfix(ExprId a, uint32_t pos, bool calls) {
  if (failAt == t.pos) return 0;
  if (bodies && !a) a = Missing();
  List targs{};
  auto call = [&](List args) {
    ExprId r = NewExpr(ExprKind::Call, pos);
    E(r).a = a, E(r).args = args, E(r).targs = targs;
    targs = {};
    a = EndE(r);
  };
  for (;;) {
    switch (t.t) {
      case tDot: case tQDot: {
        if (t.t == tQDot && !calls) return a;
        bool q = t.t == tQDot;
        compound = true;
        Next();
        if (q && t.t == tLParen) {
          call(Args(false, pos));
          continue;
        }
        if (q && t.t == tLBrack) goto index;
        if ((t.t == tIdent && !(t.nl && NewStatement())) || t.t == tPrivate) {
          Name nm = TokName(t);
          Next();
          a = Member(a, nm, pos);
          continue;
        }
        Err();
        return a;
      }
      case tLBrack:
      index: {
        compound = true;
        Next();
        size_t m = tmp.size();
        {
          Inner in(st);
          tmp.push_back(Expression());
        }
        Expect(tRBrack);
        List l = TakeE(m);
        ExprId r = NewExpr(ExprKind::Index, pos);
        E(r).a = a, E(r).args = l;
        a = EndE(r);
        continue;
      }
      case tLParen: {
        if (!calls) return a;
        compound = true;
        bool req = reqEnd && prevEnd == reqEnd;
        reqEnd = 0;
        call(Args(req, pos));
        continue;
      }
      case tTpl: case tTplHead: {
        compound = true;
        size_t m = tmp.size();
        tmp.push_back(Template());
        call(TakeE(m));
        continue;
      }
      case tShift: case tLt: {
        if (t.t == tShift) {
          if (js || s[t.pos] != '<') return a;
          State sv = Save();
          SplitLt();
          if (!CallTypeArgs()) return Restore(sv), a;
        } else if (!CallTypeArgs()) {
          return a;
        }
        {
          Hide h(*this, true);
          targs = TypeArgs();
        }
        if ((t.t != tLParen || !calls) && t.t != tTpl && t.t != tTplHead) {
          E(a).targs = targs, targs = {};
          if (!calls) return a;
        }
        continue;
      }
      case tBang:
        if (js || t.nl) return a;
        Next();
        continue;
      case tInc: case tDec:
        if (t.nl || !calls) return a;
        compound = true;
        Next();
        return Un(ExprKind::Unary, Op::Arith, pos, a);
      default: return a;
    }
  }
}

ExprId Parser::LitExpr(Lit k) {
  ExprId e = NewExpr(ExprKind::Literal, t.pos);
  if (e) {
    Atom a = 0;
    if (k == Lit::Number && t.end - t.pos <= 64) a = TextAtom(t.span());
    else if (k == Lit::String && t.end - t.pos <= 66) a = StrAtom(t);
    E(e).lit = k, E(e).name = a;
  }
  Next();
  return EndE(e);
}

ExprId Parser::Primary() {
  uint32_t pos = t.pos;
  bool dir = direct;
  direct = false;
  switch (t.t) {
    case tNum: return LitExpr(Lit::Number);
    case tStr: return LitExpr(Lit::String);
    case tTpl: case tTplHead: return Template();
    case tOpEq: case tSlash:
      if (s[pos] == '/' && Regex()) return LitExpr(Lit::Regex);
      break;
    case tPrivate: {  // #x in obj
      Name nm = TokName(t);
      Next();
      return Name1(nm);
    }
    case tLBrace: return Object(dir);
    case tLBrack:
      if (pos == stmtPos) {
        State sv = Save();
        bool is = Skip(false, 5000) && t.t == tEq;
        Restore(sv);
        if (is) return DestructAssign();
      }
      return Array();
    case tLt:
      if (jsx) return Jsx(false);
      break;
    case tAt:
      Decorators();
      if (Is(kClass)) return ClassExpr(pos, dir);
      break;
    case tLParen: {
      bool stmt = pos == stmtPos;
      Next();
      Inner in(st);
      if (stmt && (t.t == tLBrace || t.t == tLBrack)) {
        State sv = Save();
        bool is = Skip(false, 5000) && t.t == tEq;
        Restore(sv);
        if (is) {
          ExprId e = DestructAssign();
          Expect(tRParen);
          return e;
        }
      }
      direct = dir;
      ExprId e = Expression();
      direct = false;
      if (!Expect(tRParen) && t.t == tRBrack) Next();
      if (bodies && !e) e = Missing();
      return e;
    }
    case tIdent:
      switch (t.kw) {
        case kThis: case kSuper: {
          if (st.thisFields && t.kw == kThis) ThisTarget();
          ExprId e = NewExpr(t.kw == kThis ? ExprKind::This : ExprKind::Base, pos);
          Next();
          return EndE(e);
        }
        case kNull: return LitExpr(Lit::Null);
        case kTrue: case kFalse: return LitExpr(Lit::Bool);
        case kUndefined: return LitExpr(Lit::Undefined);
        case kFunction: return FunctionExpr(pos, false, dir);
        case kClass: return ClassExpr(pos, dir);
        case kNew: return New();
        case kImport: return ImportExpr();
        case kAsync: {
          Tok k = Peek();
          if (k.kw == kFunction && !k.nl) {
            Next();
            return FunctionExpr(pos, true, dir);
          }
          break;
        }
        case kRequire: reqEnd = t.end; break;
        default: break;
      }
      if (!t.reserved()) {
        Name nm = TokName(t);
        Next();
        return Name1(nm);
      }
      break;
    default: break;
  }
  Err();
  failAt = t.pos;
  return 0;
}

ExprId Parser::New() {
  uint32_t pos = t.pos;
  Next();
  compound = true;
  if (t.t == tDot) {  // new.target
    ExprId a = NewExpr(ExprKind::Name, pos);
    if (a) {
      Atom w = Intern("new");
      E(a).name = w, E(a).nameSpan = {pos, 3};
      EndE(a);
    }
    return Postfix(a, pos, true);
  }
  if (Deep()) return DeepSkip(), 0;
  uint32_t at = t.pos;
  ExprId c = Is(kNew) ? New() : Primary();
  c = Postfix(c, at, false);
  reqEnd = 0;
  List targs = E(c).targs, args{};
  if (t.t == tLParen) args = Args(false, pos);
  TypeId ty = TypeOfExpr(c, targs);
  ExprId r = NewExpr(ExprKind::New, pos);
  E(r).a = c, E(r).type = ty, E(r).args = args, E(r).targs = targs;
  return EndE(r);
}

// The type an expression names: a.B as the class behind "new a.B". Its names have their references as expressions.
TypeId Parser::TypeOfExpr(ExprId e, List args, int depth) {
  if (!e || depth > 40) return 0;
  Expr x = u.exprs[e];
  if ((x.kind != ExprKind::Name && x.kind != ExprKind::Member) || !x.name) return 0;
  TypeId a = 0;
  if (x.kind == ExprKind::Member && !(a = TypeOfExpr(x.a, {}, depth + 1))) return 0;
  TypeId r = NewType(a ? TypeKind::Qualified : TypeKind::Name, x.span.pos);
  T(r).a = a, T(r).name = x.name, T(r).nameSpan = x.nameSpan, T(r).args = args, T(r).span = x.span;
  return r;
}

// import("m"), import.meta: "import" stands for itself as a Name (no other Name can be called that).
ExprId Parser::ImportExpr() {
  uint32_t pos = t.pos;
  ExprId a = NewExpr(ExprKind::Name, pos);
  if (a) {
    Atom w = Intern("import");
    E(a).name = w, E(a).nameSpan = t.span();
  }
  Next();
  EndE(a);
  if (t.t != tLParen) {
    if (t.t != tDot) Err();
    return a;
  }
  List l;
  {
    Inner in(st);
    size_t m = tmp.size();
    Next();
    if (t.t == tStr) ReqModule(pos, true);
    while (t.t != tRParen && t.t != tEof) {
      uint32_t at = t.pos;
      tmp.push_back(Assign());
      if (!Eat(tComma) && t.pos == at) break;
    }
    Expect(tRParen);
    l = TakeE(m);
  }
  ExprId r = NewExpr(ExprKind::Call, pos);
  E(r).a = a, E(r).args = l;
  return EndE(r);
}

ExprId Parser::FunctionExpr(uint32_t pos, bool async, bool dir) {
  Hide h(*this, !dir);
  ExprId e = NewExpr(ExprKind::Lambda, pos);
  Next();
  bool gen = Eat(tStar);
  DeclId fn = NewDecl(DeclKind::Function, F_Local | (async ? F_Async : 0) | (gen ? F_Generator : 0), pos);
  E(e).decl = fn;
  bool named = IsName();
  if (named) {
    SetName(fn, TokName(t));
    Next();
  }
  FnOpt o;
  o.lambda = e, o.gen = gen, o.async = async;
  if (dir) o.doc = fnDoc, fnDoc = {};
  FnRest(fn, pos, o);
  if (named && fn != kNone) D(fn).visible = {pos, prevEnd - pos};
  if (dir) direct1 = fn;
  return EndE(e);
}

ExprId Parser::ClassExpr(uint32_t pos, bool dir) {
  Hide h(*this, !dir);
  ExprId e = NewExpr(ExprKind::Object, pos);
  DeclId d = NewDecl(DeclKind::Class, 0, pos);
  E(e).decl = d;
  Mods m;
  m.start = pos;
  ClassDecl(m, d, true);
  if (dir) direct1 = d;
  return EndE(e);
}

ExprId Parser::Array() {
  uint32_t pos = t.pos;
  Inner in(st);
  size_t m = tmp.size();
  Next();
  while (t.t != tRBrack && t.t != tEof) {
    uint32_t at = t.pos;
    if (t.t == tComma) {  // a hole
      Next();
      tmp.push_back(0);
      continue;
    }
    if (t.t == tDots) {
      Next();
      ExprId a = Assign();
      tmp.push_back(Un(ExprKind::Spread, Op::None, at, a));
    } else {
      tmp.push_back(Assign());
    }
    if (!Eat(tComma) && t.t != tRBrack) {
      Err();
      if (t.t == tSemi || t.t == tRBrace || t.t == tRParen) break;
      if (t.pos == at) Next();
    }
  }
  Expect(tRBrack);
  List l = TakeE(m);
  ExprId r = NewExpr(ExprKind::Array, pos);
  E(r).args = l;
  return EndE(r);
}

ExprId Parser::Template() {
  uint32_t pos = t.pos;
  if (t.t == tTpl) return LitExpr(Lit::String);
  size_t m = tmp.size();
  Inner in(st);
  while (t.t == tTplHead) {
    Next();
    tmp.push_back(Expression());
    while (t.t != tRBrace && t.t != tEof) {
      Err();
      if (t.t == tLParen || t.t == tLBrack || t.t == tLBrace) {
        if (!Skip(true) && t.t != tRBrace) break;
      } else {
        Next();
      }
    }
    if (t.t != tRBrace) break;
    TemplateNext();
  }
  if (t.t == tTpl) Next();
  List l = TakeE(m);
  ExprId r = NewExpr(ExprKind::Template, pos);
  E(r).args = l;
  return EndE(r);
}

ExprId Parser::Object(bool dir) {
  uint32_t pos = t.pos;
  Hide h(*this, !dir);
  bool exp = exportsObj;
  exportsObj = false;
  ExprId e = NewExpr(ExprKind::Object, pos);
  DeclId o = NewDecl(DeclKind::Object, 0, pos);
  E(e).decl = o;
  const Ctx sv = st;
  const bool part = compound;
  if (o != kNone) st.owner = o;
  st.noIn = st.inCond = st.allExported = st.thisFields = false;
  size_t m = tmp.size();
  Next();
  while (t.t != tRBrace && t.t != tEof) {
    uint32_t at = t.pos;
    if (t.t == tComma) {
      Err();
      Next();
      continue;
    }
    if (t.t == tDots) {
      Next();
      ExprId a = Assign();
      tmp.push_back(Un(ExprKind::Spread, Op::None, at, a));
    } else {
      Span doc{t.docPos, t.docEnd ? t.docEnd - t.docPos : 0};
      uint32_t fl = 0;
      FnOpt fo;
      while (t.t == tIdent && (t.kw == kAsync || t.kw == kGet || t.kw == kSet) && ModifierHere()) {
        fl |= t.kw == kAsync ? F_Async : t.kw == kGet ? F_Getter : F_Setter;
        Next();
      }
      if (Eat(tStar)) fl |= F_Generator;
      if (t.t != tIdent && t.t != tStr && t.t != tNum && t.t != tLBrack && t.t != tPrivate) {
        Err();
        if (t.t == tSemi || t.t == tRParen || t.t == tRBrack) break;
        Next();
        continue;
      }
      bool plain = IsName() && !fl;
      DeclId d = NewDecl(DeclKind::Property, fl, at);
      D(d).doc = doc;
      Name nm = MemberName();
      if (t.t == tQuestion || t.t == tBang) {  // { a?: 1 }: not valid, but clear
        Tok k = Peek();
        if (k.t == tColon || k.t == tLParen || k.t == tComma || k.t == tRBrace) Next();
      }
      if (t.t == tLParen || t.t == tLt) {
        SetName(d, nm);
        if (!(fl & (F_Getter | F_Setter))) D(d).kind = DeclKind::Method;
        fo.gen = fl & F_Generator, fo.async = fl & F_Async, fo.doc = doc;
        FnRest(d, at, fo);
      } else if (t.t == tColon) {
        SetName(d, nm);
        Next();
        if (exp && nm.a && st.fn == 0) {  // module.exports = { a: b, a: require("m") }
          Tok k = t;
          if (IsName()) {
            Tok nx = Peek();
            if (nx.t == tComma || nx.t == tRBrace) {
              Import& im = NewImport(ImportKind::ExportName, 0, at);
              Atom a = IdentAtom(k);
              im.name = a, im.nameSpan = k.span(), im.alias = nm.a, im.aliasSpan = nm.sp;
              To(im.span, k.end);
            } else if (k.kw == kRequire && nx.t == tLParen) {
              State s2 = Save();
              Next(), Next();
              bool str = t.t == tStr;
              Next();
              str = str && t.t == tRParen;
              uint32_t end = t.end;
              Next();
              str = str && (t.t == tComma || t.t == tRBrace);
              Restore(s2);
              if (str) {
                Import& im = NewImport(ImportKind::Reexport, I_Global, at);
                im.alias = nm.a, im.aliasSpan = nm.sp;
                To(im.span, end);
                pendingImport = (uint32_t)u.imports.size() - 1;
              }
            }
          }
        }
        ExprId v = Init(d, doc);
        D(d).init = v;
        EndD(d);
      } else {  // shorthand: the token is a use of the variable first, and the name of the property second
        ExprId v = 0;
        if (plain) {
          SetName(d, nm, false);
          v = Name1(nm);
          if (exp && st.fn == 0) {
            Import& im = NewImport(ImportKind::ExportName, 0, at);
            im.name = im.alias = nm.a, im.nameSpan = im.aliasSpan = nm.sp;
            To(im.span, nm.sp.end());
          }
        } else {
          SetName(d, nm);
          Err();
        }
        if (t.t == tEq) {  // { a = 1 }: a pattern after all
          Next();
          ExprId b = Assign();
          v = Bin(Op::Coalesce, at, v, b);
        }
        D(d).init = v;
        EndD(d);
      }
    }
    if (!Eat(tComma) && t.t != tRBrace) {
      Err();
      if (t.t == tSemi || t.t == tRParen || t.t == tRBrack) break;
      if (t.pos == at) Next();
    }
  }
  st = sv, compound = part;
  Expect(tRBrace);
  if (o != kNone) D(o).body = {pos, prevEnd - pos}, EndD(o);
  List l = TakeE(m);
  E(e).args = l;
  if (dir) direct1 = o;
  return EndE(e);
}

ExprId Parser::JsxTagName() {
  if (t.t != tIdent) return Err(), 0;
  uint32_t pos = t.pos;
  JsxName();
  ExprId a;
  if (Is(kThis)) {
    a = NewExpr(ExprKind::This, pos);
    Next();
    EndE(a);
  } else {
    Name nm = TokName(t);
    Next();
    a = Name1(nm);
  }
  while (t.t == tDot) {
    Next();
    if (t.t != tIdent) return Err(), a;
    JsxName();
    Name nm = TokName(t);
    Next();
    a = Member(a, nm, pos);
  }
  return a;
}

// At '<'. A child leaves its last '>' as the current token: what follows is text.
ExprId Parser::Jsx(bool child) {
  uint32_t pos = t.pos;
  if (Deep()) {
    Err();
    if (child) JsxText(t.end);
    else Next();
    return 0;
  }
  Inner in(st);
  size_t m = tmp.size();
  const size_t open = tagsOpen.size();
  if (!child) tagsOpen.push_back(kNone);  // names of elements outside of { } do not count
  bool back = false;
  ExprId tag = 0;
  List targs{};
  bool closed = false;
  Next();
  tagsOpen.push_back(t.pos);
  if (t.t != tGt) {
    tag = JsxTagName();
    if (t.t == tLt && !js) {
      Hide h(*this, true);
      targs = TypeArgs();
    }
    while (t.t != tGt && t.t != tEof) {
      uint32_t at = t.pos;
      if (t.t == tIdent) {
        JsxName();
        Name nm = TokName(t);
        Next();
        ExprId a = Name1(nm), v = 0;
        if (t.t == tEq) {
          Next();
          if (t.t == tStr) {
            JsxString();
            v = LitExpr(Lit::String);
          } else if (t.t == tLBrace) {
            Next();
            if (t.t != tRBrace) v = Expression();
            Expect(tRBrace);
          } else if (t.t == tLt) {
            v = Jsx(false);
          } else {
            Err();
          }
        }
        ExprId r = NewExpr(ExprKind::Assign, at);
        E(r).a = a, E(r).b = v;
        tmp.push_back(EndE(r));
      } else if (t.t == tLBrace) {
        Next();
        if (t.t != tRBrace) {  // {/* a comment */} is let through
          Expect(tDots);
          ExprId a = Assign();
          tmp.push_back(Un(ExprKind::Spread, Op::None, at, a));
        }
        Expect(tRBrace);
      } else if (t.t == tSlash) {
        Next();
        if (t.t == tGt) {
          closed = true;
          break;
        }
        Err();
      } else {
        Err();
        if (t.t == tSemi || t.t == tRBrace || t.t == tRParen) break;  // not finished yet
        Next();
      }
    }
  }
  if (!closed && t.t == tGt) {
    JsxText(t.end);
    for (;;) {
      if (t.t == tLBrace) {
        uint32_t at = t.pos;
        Next();
        if (t.t != tRBrace) {
          bool spread = Eat(tDots);
          ExprId a = Expression();
          tmp.push_back(spread ? Un(ExprKind::Spread, Op::None, at, a) : a);
          if (t.t == tSemi || (t.t == tIdent && t.reserved())) {  // statements: the block of some unfinished code
            Err();
            while (t.t != tRBrace && t.t != tEof) {
              if (t.t == tLBrace || t.t == tLParen || t.t == tLBrack) {
                if (!Skip(true)) break;
              } else {
                if (t.t == tIdent && !t.reserved()) SkipName(t, false);
                Next();
              }
            }
          }
        }
        if (t.t == tRBrace) JsxText(t.end);
        else Err(), JsxText(prevEnd);
      } else if (t.t == tLt) {
        const uint32_t q = Blank(t.end);
        if (At(q) == '/') {
          if (int up = TagCloses(q + 1); up > 0) {  // </div> behind <div><span>: the span is not closed
            Err();
            back = true;
            break;
          }
          if (TagCloses(q + 1) < 0) Err();
          Next(), Next();
          if (t.t != tGt) JsxTagName();
          if (t.t != tGt) Err();
          break;
        }
        ExprId c = Jsx(true);
        tmp.push_back(c);
        if (t.t == tGt) JsxText(t.end);
        else if (t.t != tLt) JsxText(t.pos);
      } else {  // the end, or code again: see JsxText
        Err();
        back = true;
        break;
      }
    }
  }
  tagsOpen.resize(open);
  List l = TakeE(m);
  ExprId r = NewExpr(ExprKind::Tag, pos);
  E(r).a = tag, E(r).args = l, E(r).targs = targs;
  To(E(r).span, t.t == tGt && !back ? t.end : prevEnd);
  if (!child && t.t == tGt && !back) Next();
  return r;
}

// [a, b] = v, ({ a, b: c } = v): nothing is declared, but { b: c } mentions a member of v.
ExprId Parser::DestructAssign() {
  uint32_t pos = t.pos;
  size_t m = tmp.size(), pm = patches.size();
  Bind b;
  b.target = true;
  Pattern(b, 0);
  ExprId a = NewExpr(ExprKind::Other, pos);
  List l = TakeE(m);
  E(a).args = l;
  EndE(a);
  Expect(tEq);
  ExprId v = Assign();
  Patch(pm, v);
  ExprId r = NewExpr(ExprKind::Assign, pos);
  E(r).a = a, E(r).b = v;
  return EndE(r);
}

// ---------------------------------------------------------------- patterns
ExprId Parser::From(ExprKind k, uint32_t pos, ExprId src) {
  ExprId e = NewExpr(k, pos);
  E(e).a = src;
  if (e && !src) patches.push_back(e);
  return e;
}

void Parser::Patch(size_t mark, ExprId src) {
  if (patches.size() > mark && !src) src = Missing();
  for (size_t i = mark; i < patches.size(); i++)
    if (patches[i] < u.exprs.size()) u.exprs[patches[i]].a = src;
  patches.resize(mark);
}

// { a, b: c, [k]: d, ...r } or [a, , b, ...r], taking apart the value of `src` (0: not known yet, see Patch).
void Parser::Pattern(const Bind& b, ExprId src) {
  if (Deep()) return DeepSkip();
  Inner in(st);
  bool obj = t.t == tLBrace;
  Tk close = obj ? tRBrace : tRBrack;
  Next();
  for (int i = 0; t.t != close && t.t != tEof; i++) {
    uint32_t at = t.pos;
    if (t.t == tComma) {
      Next();
      continue;
    }
    if (t.t == tDots) {  // the rest: like the value itself
      Next();
      ExprId e = From(ExprKind::Spread, at, src);
      PatternTarget(b, e, at);
      if (e) To(E(e).span, prevEnd);
    } else if (!obj) {
      ExprId e = From(ExprKind::Index, at, src);
      if (e) {
        ExprId k = NewExpr(ExprKind::Literal, at);
        Atom a = Intern(std::to_string(i));
        E(k).lit = Lit::Number, E(k).name = a;
        size_t m = tmp.size();
        tmp.push_back(k);
        List l = TakeE(m);
        E(e).args = l;
      }
      PatternTarget(b, e, at);
      if (e) To(E(e).span, prevEnd);
    } else {
      if (t.t != tIdent && t.t != tStr && t.t != tNum && t.t != tLBrack && t.t != tPrivate) {
        Err();
        if (t.t == tSemi || t.t == tRParen || t.t == tRBrack || t.t == tEq) break;
        Next();
        continue;
      }
      bool plain = IsName();
      Name nm = MemberName();
      ExprId e = From(nm.computed ? ExprKind::Index : ExprKind::Member, at, src);
      if (e) {
        if (nm.computed) {
          size_t m = tmp.size();
          tmp.push_back(nm.key);
          List l = TakeE(m);
          E(e).args = l;
        } else {
          E(e).name = nm.a, E(e).nameSpan = nm.sp;
        }
        EndE(e);
      }
      if (t.t == tColon) {
        if (!nm.computed && e) Ref(nm.sp, RefKind::Expr, e);
        Next();
        PatternTarget(b, e, at);
      } else if (plain) {
        PatternLeaf(b, nm, e, at);
      } else {
        Err();
      }
    }
    if (!Eat(tComma) && t.t != close) {
      Err();
      if (t.t == tSemi || t.t == tRParen || t.t == tRBrack || t.t == tRBrace || t.t == tEq) break;
      if (t.pos == at) Next();
    }
  }
  Expect(close);
}

void Parser::PatternTarget(const Bind& b, ExprId src, uint32_t pos) {
  if (t.t == tLBrace || t.t == tLBrack) {
    bool nested = !b.target;
    if (b.target) {  // [a, { b }.c] = v: an expression after all
      State sv = Save();
      Skip(false, 2000);
      nested = t.t == tComma || t.t == tRBrack || t.t == tRBrace || t.t == tEq;
      Restore(sv);
    }
    if (nested) {
      Pattern(b, src);
      if (Eat(tEq)) Assign();
      return;
    }
  }
  if (b.target) {
    uint32_t at = t.pos;
    ExprId e = Postfix(Primary(), at, true);
    if (e) tmp.push_back(e);
    if (Eat(tEq)) Assign();
    return;
  }
  if (!IsName()) return Err();
  Name nm = TokName(t);
  Next();
  PatternLeaf(b, nm, src, pos);
}

void Parser::PatternLeaf(const Bind& b, const Name& nm, ExprId src, uint32_t pos) {
  DeclId d = kNone;
  if (b.target) {
    ExprId e = Name1(nm);
    if (e) tmp.push_back(e);
  } else if (b.make) {
    d = NewDecl(b.kind, b.flags, pos);
    SetName(d, nm);
    D(d).doc = b.doc;
    if (b.kind == DeclKind::Local) AddScoped(d, b.isVar);
  }
  if (Eat(tEq)) {
    ExprId v = Assign();
    if (d != kNone) src = Bin(Op::Coalesce, pos, src, v);
  }
  D(d).init = src;
  EndD(d);
}

}  // namespace lang::ts
