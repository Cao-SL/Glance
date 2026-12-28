// Statements and declarations.
#include "parser.h"

namespace lang::ts {

// ---------------------------------------------------------------- functions
bool Parser::FnRest(DeclId fn, uint32_t start, const FnOpt& o) {
  const Ctx sv = st;
  const size_t vm = vars.size(), rm = rets.size(), tm = tags.size();
  const bool part = compound, wrap = start == wrapFn, jumped = jump, broken = broke;
  if (fn != kNone) st.owner = fn;
  st.fn++, st.block = 0;
  st.gen = o.gen, st.async = o.async;
  st.noIn = st.inCond = st.noCond = st.allExported = false;
  if (!o.arrow && !o.keepThis) st.thisFields = false;
  if (js && o.doc.len && !quiet) DocTags(o.doc), DocTemplates(tm);
  if (t.t == tLt) TypeParams();
  if (t.t == tLParen || (o.arrow && t.t == tIdent)) Params(fn, o, tm, false);
  else Err();
  if (t.t == tColon) {
    Next();
    TypeId r = ReturnType();
    D(fn).type = r;
  } else if (tags.size() > tm) {
    TypeId r = DocFind(tm, DocTag::Returns, {});
    D(fn).type = r;
  }
  tags.resize(tm);
  bool body = true;
  if (o.arrow && !Expect(tArrow)) {
    // half typed: no body
  } else if (t.t == tLBrace && !o.sig) {
    uint32_t b = t.pos;
    jump = broke = false;
    if (wrap) WrapperBody();
    else Body();
    if (flow && jump && fn != kNone) flow->endless.push_back(fn);
    D(fn).body = {b, prevEnd - b};
  } else if (o.arrow) {
    uint32_t b = t.pos;
    Hide h(*this, true);
    st.noIn = sv.noIn, st.inCond = sv.inCond;
    ExprId e = Assign();
    if (e) rets.push_back(e);
    D(fn).body = {b, prevEnd > b ? prevEnd - b : 0};
  } else {
    D(fn).flags |= F_NoBody;
    body = false;
  }
  if (bodies) {
    List l{(uint32_t)u.lists.size(), (uint32_t)(rets.size() - rm)};
    u.lists.insert(u.lists.end(), rets.begin() + rm, rets.end());
    if (l.count) D(fn).returns = l;
  }
  rets.resize(rm);
  SetVisible(vars, vm, start, prevEnd);
  st = sv, compound = part, jump = jumped, broke = broken;
  EndD(fn);
  return body;
}

// The parameters, at '(' or at the only name of an arrow function. `types`: pushes their types on `tmp`.
void Parser::Params(DeclId fn, const FnOpt& o, size_t tm, bool types) {
  const bool mk = fn != kNone, list = t.t == tLParen;
  if (list) Next();
  for (uint16_t i = 0; list ? t.t != tRParen && t.t != tEof : i < 1; i++) {
    const uint32_t at = t.pos;
    Span doc = DocOf(t);
    uint32_t fl = F_Local, prop = 0;
    if (t.t == tAt) Decorators();
    while (t.t == tIdent && t.kw != kNo && ModifierHere()) {
      if (t.kw == kStatic || t.kw == kDeclare || t.kw == kAbstract || t.kw == kAccessor || t.kw == kAsync || t.kw == kExport) {  // of no meaning here
        Next();
        continue;
      }
      if (t.kw != kPublic && t.kw != kPrivate && t.kw != kProtected && t.kw != kReadonly && t.kw != kOverride) break;
      prop |= t.kw == kPrivate ? F_Private : t.kw == kProtected ? F_Protected : t.kw == kReadonly ? F_Readonly : t.kw == kOverride ? F_Override : 0;
      prop |= F_Implicit;
      Next();
    }
    if (Eat(tDots)) fl |= F_Rest;
    DeclId d = kNone, field = kNone;
    TypeId ty = 0;
    const bool self = Is(kThis), pattern = t.t == tLBrace || t.t == tLBrack;
    std::string_view name;
    if (self) {  // "this: T" is no parameter to the caller: it does not count
      if (mk) d = NewDecl(DeclKind::Param, fl | F_Implicit, at), SetName(d, {TextAtom(t.span()), t.span()}, false);
      Next();
    } else if (IsName()) {
      Name nm = TokName(t);
      name = {s + t.pos, t.end - t.pos};
      if (mk) d = NewDecl(DeclKind::Param, fl, at);
      if (prop && mk) {
        DeclId own = st.owner;
        st.owner = D(fn).parent;
        field = NewDecl(DeclKind::Field, prop, at);
        st.owner = own;
        SetName(field, nm);
        D(field).doc = doc;
      }
      SetName(d, nm, !prop);
      Next();
    } else if (pattern) {
      if (mk) d = NewDecl(DeclKind::Param, fl, at);
      ExprId src = bodies ? NewExpr(ExprKind::DeclValue, at) : 0;  // the value of the nameless parameter
      if (src) E(src).decl = d;
      Bind b;
      b.flags = F_Local, b.isVar = true, b.make = bodies && mk;
      DeclId own = st.owner;
      Pattern(b, src);
      st.owner = own;
      EndE(src);
    } else {
      Err();
      if (t.t == tComma) {
        Next();
        continue;
      }
      if (t.t == tLBrace || t.t == tSemi || t.t == tRBrace || t.t == tArrow || !list) break;
      Next();
      continue;
    }
    if (Eat(tQuestion)) fl |= F_Optional;
    DeclId own = st.owner;
    if (d != kNone) st.owner = d;
    if (t.t == tColon) {
      Next();
      ty = ParseType();
    } else if (tags.size() > tm) {
      bool opt = false;
      ty = pattern ? DocFind(tm, DocTag::Param, "#" + std::to_string(i), &opt) : DocFind(tm, DocTag::Param, name, &opt);
      if (opt) fl |= F_Optional;
    }
    if (js && !ty && list && doc.len) ty = DocTypeOf(doc);  // (/** @type {string} */ s)
    if (t.t == tEq) {
      Next();
      fl |= F_Optional;
      Hide h(*this, true);
      ExprId v = Assign();
      D(d).init = v;
    }
    st.owner = own;
    if (types && !self) tmp.push_back(ty);
    if (d != kNone) {
      Decl& p1 = u.decls[d];
      p1.type = ty, p1.flags |= fl, p1.doc = doc, p1.paramIndex = i;
      if (o.lambda && !ty) p1.lambda = o.lambda;
      EndD(d);
      AddScoped(d, true);
      if (field != kNone) u.decls[field].type = ty, u.decls[field].init = u.decls[d].init, EndD(field);
    }
    if (self) i--;
    if (!list) return;
    if (!Eat(tComma) && t.t != tRParen) {
      Err();
      if (t.t == tLBrace || t.t == tSemi || t.t == tRBrace || t.t == tArrow) break;
      if (t.pos == at) Next();
    }
  }
  if (list) Expect(tRParen);
}

void Parser::AddScoped(DeclId d, bool isVar) {
  if (d != kNone) (isVar ? vars : lets).push_back(d);
}

void Parser::SetVisible(std::vector<DeclId>& v, size_t mark, uint32_t from, uint32_t to) {
  if (from >= n) from = n ? n - 1 : 0;  // half typed: never empty
  for (size_t i = mark; i < v.size(); i++)
    if (v[i] < u.decls.size()) u.decls[v[i]].visible = {from, std::max(to, from + 1) - from};
  v.resize(std::min(mark, v.size()));
}

// What was read of a value so far turns out to be only a part of it: a stub does not have it.
void Parser::DropValue() {
  if (!bodies && !quiet) u.decls.resize(initDecls), u.types.resize(initTypes), u.lists.resize(initLists);
  if (bodies && !hide)
    for (size_t i = initDecls; i < u.decls.size(); i++)
      if (u.decls[i].parent == kNone || u.decls[i].parent < initDecls) u.decls[i].flags |= F_Local;
}

ExprId Parser::Init(DeclId d, Span doc) {
  const DeclId own = st.owner;
  if (d != kNone) st.owner = d;
  const bool c = compound;
  const size_t nd = u.decls.size(), nt = u.types.size(), nl = u.lists.size();
  const uint32_t pos = initPos;
  const size_t id = initDecls, it = initTypes, il = initLists;
  const DeclId value = direct1;
  direct1 = kNone;
  direct = true, compound = false, fnDoc = doc;
  initPos = t.pos, initDecls = nd, initTypes = nt, initLists = nl, castType = 0;
  ExprId e = Assign();
  if (compound) {  // { .. }.x, (function () {})(): not the value itself
    DropValue();
    direct1 = kNone;
  }
  if (direct1 != kNone && d != kNone && !st.fn) values[d] = direct1;
  direct1 = value;
  if (!bodies && castType && castEnd == prevEnd && d != kNone && !u.decls[d].type) u.decls[d].type = castType;
  direct = false, compound = c, fnDoc = {}, castType = 0;
  initPos = pos, initDecls = id, initTypes = it, initLists = il;
  st.owner = own;
  return e;
}

bool Parser::ModifierHere() {
  Tok k = Peek();
  if (k.nl && t.kw != kStatic && t.kw != kGet && t.kw != kSet) return false;
  switch (k.t) {
    case tIdent: case tStr: case tNum: case tLBrack: case tPrivate: case tStar: case tLBrace: case tDots: case tAt: return true;
    default: return false;
  }
}

Name Parser::MemberName() {
  Name nm;
  const uint32_t at = t.pos;
  if (t.t == tIdent || t.t == tPrivate) {
    nm = TokName(t);
    Next();
  } else if (t.t == tStr) {
    nm = StrName(t);
    Next();
  } else if (t.t == tNum) {
    nm = {TextAtom(t.span()), t.span()};
    nm.str = true;
    Next();
  } else if (t.t == tLBrack) {
    Next();
    nm.computed = true;
    if (t.t == tStr) {  // ["name"]
      Tok k = t;
      Next();
      if (t.t == tRBrack) {
        Next();
        return StrName(k);
      }
    }
    bool noIn = st.noIn;
    st.noIn = false;
    {
      Hide h(*this, true);
      nm.key = Assign();
    }
    st.noIn = noIn;
    const uint32_t to = t.end;
    if (Expect(tRBrack) && !quiet) {  // "[Symbol.iterator]", and no place: there is no name to click on
      nm.a = to - at <= 80 ? TextAtom({at, to - at}) : Intern("[..]");
      nm.sp = {at, 0};
    }
  } else {
    Err();
  }
  return nm;
}

void Parser::Decorators() {
  while (t.t == tAt) {
    Next();
    Hide h(*this, true);
    const uint32_t pos = t.pos;
    if (t.t != tIdent && t.t != tLParen) {
      Err();
      continue;
    }
    const bool name = t.t == tIdent;
    const ExprId e = Postfix(Primary(), pos, true);
    if (!name || !e) continue;
    const Expr x = E(e);  // a name, or a call of one
    const bool call = x.kind == ExprKind::Call;
    if (TypeId ty = TypeOfExpr(call ? x.a : e, x.targs)) {
      const ExprId r = NewExpr(ExprKind::Attribute, pos - 1);
      E(r).type = ty;
      if (call) E(r).args = x.args;
      EndE(r);
    }
  }
}

// ---------------------------------------------------------------- classes
void Parser::Heritage(DeclId d) {
  size_t m = tmp.size();
  while (Is(kExtends) || Is(kImplements)) {
    bool ext = Is(kExtends);
    Next();
    for (;;) {
      if (t.t == tLBrace || t.t == tEof) {
        Err();
        break;
      }
      bool type = !ext;
      if (ext && IsName()) {  // a.b.C<T>, or an expression: mixin(A)
        State sv = Save();
        Next();
        while (t.t == tDot) Next(), Next();
        type = t.t == tLBrace || t.t == tComma || t.t == tEof || Is(kImplements) || (t.t == tLt && !js);
        Restore(sv);
      }
      if (type) {
        tmp.push_back(ParseType());
      } else {
        uint32_t pos = t.pos;
        Hide h(*this, true);
        ExprId e = Postfix(Primary(), pos, true);
        if (e) D(d).init = e;
        if (bodies) tmp.push_back(EndT(NewType(TypeKind::Other, pos)));
      }
      if (ext) D(d).paramIndex = 1;
      if (!Eat(tComma)) break;
    }
  }
  List l = TakeT(m);
  D(d).bases = l;
}

DeclId Parser::ClassDecl(Mods m, DeclId id, bool isExpr) {
  if (!isExpr) {
    id = NewDecl(DeclKind::Class, m.flags | LocalFlag() | (st.block && !st.fn ? F_Local : 0), m.start);
    D(id).doc = m.doc;
  }
  Next();
  if (IsName() && t.kw != kImplements) {
    SetName(id, TokName(t));
    Next();
  }
  if (!isExpr && (st.fn || st.block)) AddScoped(id, false);
  const Ctx sv = st;
  const bool part = compound;
  if (id != kNone) st.owner = id;
  st.thisFields = js, st.allExported = false, st.noIn = st.inCond = false;
  if (js && m.doc.len && !quiet) {
    size_t tm = DocTags(m.doc);
    DocTemplates(tm);
    tags.resize(tm);
  }
  if (t.t == tLt) TypeParams();
  Heritage(id);
  const size_t tf = thisF.size();
  uint32_t b = t.pos;
  if (Expect(tLBrace)) {
    while (t.t != tRBrace && t.t != tEof) {
      uint32_t at = t.pos;
      ClassMember(id);
      if (t.pos == at) {
        Err();
        if (t.t == tRBrace || t.t == tEof) break;
        Next();
      }
    }
    Expect(tRBrace);
    D(id).body = {b, prevEnd - b};
  }
  st = sv, compound = part;
  AddThisFields(tf, id);
  if (isExpr && id != kNone && D(id).name) D(id).visible = {m.start, prevEnd - m.start}, D(id).flags |= F_Local;
  return EndD(id);
}

void Parser::ClassMember(DeclId cls) {
  if (Eat(tSemi)) return;
  const uint32_t at = t.pos;
  Span doc = DocOf(t);
  Decorators();
  if (!doc.len) doc = DocOf(t);
  if (Is(kStatic) && Peek().t == tLBrace) {
    Next();
    const Ctx sv = st;
    const size_t vm = vars.size(), rm = rets.size();
    uint32_t b = t.pos;
    st.fn++, st.block = 0, st.thisFields = false, st.async = st.gen = false;
    Body();
    st = sv;
    rets.resize(rm);
    SetVisible(vars, vm, b, prevEnd);
    return;
  }
  uint32_t fl = 0;
  for (bool more = true; more && t.t == tIdent && t.kw && ModifierHere();) {
    switch (t.kw) {
      case kPublic: case kAccessor: case kExport: case kConst: break;
      case kPrivate: fl |= F_Private; break;
      case kProtected: fl |= F_Protected; break;
      case kStatic: fl |= F_Static; break;
      case kAbstract: fl |= F_Abstract; break;
      case kOverride: fl |= F_Override; break;
      case kReadonly: fl |= F_Readonly; break;
      case kDeclare: fl |= F_NoBody; break;
      case kAsync: fl |= F_Async; break;
      case kGet: fl |= F_Getter; break;
      case kSet: fl |= F_Setter; break;
      default: more = false; continue;
    }
    Next();
  }
  if (st.ambient) fl |= F_NoBody;
  if (Eat(tStar)) fl |= F_Generator;
  if (t.t == tLBrack && !js) {  // an index signature
    State sv = Save();
    Next();
    bool index = false;
    if (t.t == tIdent) Next(), index = t.t == tColon;
    Restore(sv);
    if (index) {
      DeclId d = NewDecl(DeclKind::Indexer, fl | F_NoBody, at);
      D(d).doc = doc;
      DeclId own = st.owner;
      if (d != kNone) st.owner = d;
      Next();
      DeclId q = NewDecl(DeclKind::Param, F_Local, t.pos);
      SetName(q, TokName(t));
      Next(), Next();
      TypeId k = ParseType();
      D(q).type = k;
      EndD(q);
      Expect(tRBrack);
      if (Eat(tColon)) {
        TypeId v = ParseType();
        D(d).type = v;
      }
      st.owner = own;
      EndD(d);
      D(q).visible = {at, prevEnd - at};
      Semi();
      return;
    }
  }
  if (t.t != tIdent && t.t != tStr && t.t != tNum && t.t != tPrivate && t.t != tLBrack) {
    Err();
    if (t.t != tRBrace && t.t != tEof) {
      if (t.t == tLBrace) Skip(true);
      else Next();
    }
    return;
  }
  bool ctor = (Is(kConstructor) || (t.t == tStr && s[t.pos + 1] == 'c' && StrAtom(t) == Intern("constructor"))) && !(fl & F_Static);
  if (t.t == tPrivate) fl |= F_Private;
  DeclId d = NewDecl(fl & (F_Getter | F_Setter) ? DeclKind::Property : DeclKind::Field, fl, at);
  D(d).doc = doc;
  Name nm = MemberName();
  SetName(d, nm);
  if (t.t == tQuestion) Next(), D(d).flags |= F_Optional;
  else if (t.t == tBang) Next();
  if (t.t == tLParen || t.t == tLt) {
    if (!(fl & (F_Getter | F_Setter))) D(d).kind = ctor ? DeclKind::Constructor : DeclKind::Method;
    FnOpt o;
    o.gen = fl & F_Generator, o.async = fl & F_Async, o.keepThis = true, o.doc = doc;
    if (js && o.doc.len && !quiet) {
      size_t tm = DocTags(doc);
      D(d).flags |= DocFlags(tm);
      tags.resize(tm);
    }
    bool tf = st.thisFields;
    if (fl & F_Static) st.thisFields = false;
    bool body = FnRest(d, at, o);
    st.thisFields = tf;
    if (!body) Semi();
    return;
  }
  DeclId own = st.owner;
  if (d != kNone) st.owner = d;
  if (Eat(tColon)) {
    TypeId v = ParseType();
    D(d).type = v;
  } else if (js && doc.len) {
    size_t tm = DocTags(doc);
    TypeId v = DocFind(tm, DocTag::Type, {});
    D(d).type = v;
    D(d).flags |= DocFlags(tm);
    tags.resize(tm);
  }
  st.owner = own;
  if (Eat(tEq)) {
    const Ctx sv = st;
    st.fn++, st.async = st.gen = false;  // evaluated in the constructor
    ExprId v = Init(d, doc);
    st = sv;
    D(d).init = v;
  }
  EndD(d);
  Semi();
}

void Parser::InterfaceDecl(Mods m) {
  DeclId d = NewDecl(DeclKind::Interface, m.flags | LocalFlag(), m.start);
  D(d).doc = m.doc;
  Next();
  if (t.t == tIdent) SetName(d, TokName(t)), Next();
  if (st.fn) AddScoped(d, false);
  DeclId own = st.owner;
  if (d != kNone) st.owner = d;
  if (t.t == tLt) TypeParams();
  size_t bm = tmp.size();
  if (Is(kExtends)) {
    do {
      Next();
      tmp.push_back(ParseType());
    } while (t.t == tComma);
  }
  List l = TakeT(bm);
  D(d).bases = l;
  uint32_t b = t.pos;
  if (t.t == tLBrace) ObjectMembers(d), D(d).body = {b, prevEnd - b};
  else Err();
  st.owner = own;
  EndD(d);
}

void Parser::AliasDecl(Mods m) {
  DeclId d = NewDecl(DeclKind::TypeAlias, m.flags | LocalFlag(), m.start);
  D(d).doc = m.doc;
  Next();
  SetName(d, TokName(t));
  Next();
  if (st.fn) AddScoped(d, false);
  DeclId own = st.owner;
  if (d != kNone) st.owner = d;
  if (t.t == tLt) TypeParams();
  if (Expect(tEq)) {
    TypeId v = ParseType();
    D(d).type = v;
  }
  st.owner = own;
  EndD(d);
  Semi();
}

void Parser::EnumDecl(Mods m) {
  DeclId d = NewDecl(DeclKind::Enum, m.flags | LocalFlag(), m.start);
  D(d).doc = m.doc;
  Next();
  if (IsName()) SetName(d, TokName(t)), Next();
  else Err();
  if (st.fn) AddScoped(d, false);
  uint32_t b = t.pos;
  if (!Expect(tLBrace)) {
    EndD(d);
    return;
  }
  DeclId own = st.owner;
  if (d != kNone) st.owner = d;
  while (t.t != tRBrace && t.t != tEof) {
    uint32_t at = t.pos;
    Span doc = DocOf(t);
    if (t.t != tIdent && t.t != tStr && t.t != tNum && t.t != tLBrack) {
      Err();
      if (t.t == tSemi || t.t == tRParen) break;
      Next();
      continue;
    }
    DeclId e = NewDecl(DeclKind::EnumMember, 0, at);
    D(e).doc = doc;
    SetName(e, MemberName());
    if (Eat(tEq)) {
      Hide h(*this, true);
      ExprId v = Assign();
      D(e).init = v;
    }
    EndD(e);
    if (!Eat(tComma) && t.t != tRBrace) {
      Err();
      if (t.pos == at) Next();
    }
  }
  st.owner = own;
  Expect(tRBrace);
  D(d).body = {b, prevEnd - b};
  EndD(d);
}

void Parser::NamespaceDecl(Mods m) {
  const Ctx sv = st;
  m.flags |= LocalFlag();
  bool global = Is(kGlobal);
  if (!global) Next();
  DeclId first = kNone, d = kNone;
  size_t im = tmp.size();
  if (t.t == tStr) {
    first = d = NewDecl(DeclKind::Namespace, m.flags, m.start);
    SetName(d, StrName(t));
    tmp.push_back(d);
    Next();
  } else {
    for (uint32_t fl = m.flags;; fl |= F_Exported) {
      if (t.t != tIdent) {
        Err();
        break;
      }
      d = NewDecl(DeclKind::Namespace, fl, m.start);
      if (first == kNone) first = d;
      SetName(d, TokName(t));
      tmp.push_back(d);
      Next();
      if (d != kNone) st.owner = d;
      if (global || !Eat(tDot)) break;
    }
  }
  D(first).doc = m.doc;
  uint32_t b = t.pos;
  if (t.t == tLBrace) {
    if (d != kNone) st.owner = st.scope = d;
    st.block = 0, st.fn = 0;
    st.allExported = st.ambient;
    Next();
    size_t lm = lets.size();
    Statements();
    SetVisible(lets, lm, b, t.end);
    Expect(tRBrace);
    b = prevEnd - b;
  } else {
    D(d).flags |= F_NoBody;
    Semi();
    b = 0;
  }
  while (tmp.size() > im) {
    DeclId x = tmp.back();
    tmp.pop_back();
    if (b) D(x).body = {prevEnd - b, b};
    EndD(x);
  }
  st = sv;
}

void Parser::FunctionDecl(Mods m) {  // at "function"
  bool async = (m.flags & F_Async) != 0;
  Next();
  bool gen = Eat(tStar);
  DeclId d = NewDecl(DeclKind::Function, m.flags | LocalFlag() | (gen ? F_Generator : 0), m.start);
  D(d).doc = m.doc;
  FnOpt o;
  o.gen = gen, o.async = async, o.doc = m.doc;
  if (IsName()) {
    SetName(d, TokName(t));
    // function Foo() { this.x = 1 }: a class of the old style
    o.keepThis = js && s[t.pos] >= 'A' && s[t.pos] <= 'Z';
    Next();
  }
  if (st.fn) AddScoped(d, true);
  const bool tf = st.thisFields;
  const size_t tm = thisF.size();
  st.thisFields = o.keepThis;
  bool body = FnRest(d, m.start, o);
  st.thisFields = tf;
  if (o.keepThis) AddThisFields(tm, d);
  if (!body) Semi();
}

// ---------------------------------------------------------------- variables
void Parser::VarDecl(Mods m, bool isVar, bool inFor) {  // at var / let / const / using
  if (Is(kConst) || Is(kUsing)) m.flags |= F_Readonly;
  Next();
  const bool module = st.fn == 0 && (isVar || st.block == 0) && (!inFor || isVar);
  Hide h(*this, !module);
  bool first = true;
  do {
    uint32_t at = first ? m.start : t.pos;
    Span doc = first ? m.doc : DocOf(t);
    if (!inFor && js && module && RequireDecl({at, m.flags, doc})) {
      first = false;
      continue;
    }
    Bind b;
    b.kind = module ? DeclKind::Variable : DeclKind::Local;
    b.flags = m.flags | (module ? 0 : F_Local) | (st.ambient ? F_NoBody : 0);
    b.isVar = isVar, b.start = at, b.doc = doc;
    DeclId d = kNone;
    const size_t pm = patches.size();
    TypeId ty = 0;
    if (t.t == tLBrace || t.t == tLBrack) {
      Pattern(b, 0);
      if (Eat(tColon)) ty = ParseType();
    } else if (IsName()) {
      d = NewDecl(b.kind, b.flags, at);
      SetName(d, TokName(t));
      D(d).doc = doc;
      Next();
      if (!module) AddScoped(d, isVar);
      DeclId own = st.owner;
      if (d != kNone) st.owner = d;
      if (t.t == tBang) Next();
      if (Eat(tColon)) ty = ParseType();
      else if (js && doc.len) ty = DocTypeOf(doc);
      st.owner = own;
      D(d).type = ty;
    } else {
      Err();
      break;
    }
    first = false;
    ExprId v = 0;
    if (inFor && (Is(kOf) || Is(kIn))) {
      bool of = Is(kOf);
      uint32_t pos = t.pos;
      Next();
      st.noIn = false;
      ExprId x = of ? Assign() : Expression();
      v = Un(of ? ExprKind::Element : ExprKind::Key, Op::None, pos, x);
      if (v) E(v).span = E(x).span;
      D(d).init = v;
      EndD(d);
      Patch(pm, v);
      return;
    }
    if (Eat(tEq)) {
      if (js && module && !inFor && d != kNone && !exportsName && (t.kw == kModule || IsExports(t))) {  // const x = module.exports
        const State sv = Save();
        const bool dot = t.kw == kModule;
        Next();
        if (dot && t.t == tDot) Next();
        if ((!dot || t.kw == kExports) && (dot ? NameOnly() : ValueEnds())) exportsName = u.decls[d].name;
        Restore(sv);
      }
      const DeclId made = (DeclId)u.decls.size();
      if (js && module && !inFor && (t.kw == kModule || IsExports(t)) && AssignDecl(v)) {  // const x = module.exports = {}
        if (auto o = values.find(made); d != kNone && o != values.end()) values[d] = DeclId(o->second);
      } else {
        v = Init(d, doc);
      }
      D(d).init = v;
    }
    if (patches.size() > pm && ty) {  // const { a }: T = v
      ExprId c = NewExpr(ExprKind::Cast, at);
      E(c).a = v, E(c).type = ty;
      v = EndE(c);
    }
    Patch(pm, v);
    EndD(d);
  } while (Eat(tComma));
  if (!inFor) Semi();
}

// ---------------------------------------------------------------- imports and exports
Import& Parser::NewImport(ImportKind k, uint32_t flags, uint32_t start) {
  Import im;
  im.kind = k, im.flags = flags, im.scope = st.scope;
  im.span = {start, std::max(t.end, start) - start};
  u.imports.push_back(im);
  return u.imports.back();
}

// At the string of a require() / import(): gives it an Import, or completes the one it was looked up for.
uint32_t Parser::ReqModule(uint32_t at, bool dyn, bool ref) {
  uint32_t i = pendingImport;
  if (i == kNone || i >= u.imports.size()) {
    NewImport(ImportKind::All, dyn ? I_Dynamic : 0, at);
    i = (uint32_t)u.imports.size() - 1;
  }
  pendingImport = kNone;
  Atom a = StrAtom(t);
  Import& im = u.imports[i];
  im.module = a, im.moduleSpan = t.span();
  if (ref) Ref(t.span(), RefKind::Import, i);
  return i;
}

void Parser::ModuleSpec(size_t first, uint32_t start, uint32_t flags) {
  if (t.t != tStr) {
    Err();
  } else {
    if (u.imports.size() == first) NewImport(ImportKind::Side, flags, start);
    Atom a = StrAtom(t);
    for (size_t i = first; i < u.imports.size(); i++) u.imports[i].module = a, u.imports[i].moduleSpan = t.span();
    Ref(t.span(), RefKind::Import, (uint32_t)first);
    Next();
    if (Is(kWith) || (t.kw == kNo && t.t == tIdent && !t.nl && Peek().t == tLBrace)) {  // with { type: "json" }
      Next();
      if (t.t == tLBrace) {
        Hide h(*this, true);
        Object(false);
      }
    }
  }
  for (size_t i = first; i < u.imports.size(); i++) u.imports[i].span = {start, prevEnd - start};
}

Name Parser::ImportName() {
  Name nm;
  if (t.t == tStr) {
    nm = StrName(t);
  } else if (t.t == tIdent) {
    nm = TokName(t);
  } else {
    Err();
    return nm;
  }
  Next();
  return nm;
}

// { a, b as c, type d } of an import or export goes on.
static bool Names(Tk k) { return k != tRBrace && k != tEof && k != tSemi; }

void Parser::ImportClause(uint32_t start, uint32_t flags) {
  const size_t first = u.imports.size();
  if (Is(kType) || Is(kDefer)) {
    Tok k = Peek();
    bool mod = k.t == tLBrace || k.t == tStar || (k.t == tIdent && k.kw != kFrom && !k.reserved());
    if (k.kw == kFrom) {
      State sv = Save();
      Next(), Next();
      mod = Is(kFrom) || t.t == tEq;
      Restore(sv);
    }
    if (mod) {
      if (t.kw == kType) flags |= I_TypeOnly;
      Next();
    }
  }
  auto add = [&](ImportKind k, uint32_t fl, const Name& name, const Name& alias) {
    Import& im = NewImport(k, fl, start);
    im.name = name.a, im.nameSpan = name.sp, im.alias = alias.a, im.aliasSpan = alias.sp;
    uint32_t i = (uint32_t)u.imports.size() - 1;
    Ref(name.sp, RefKind::Import, i);
    if (alias.sp.pos != name.sp.pos || !name.sp.len) Ref(alias.sp, RefKind::Import, i);
  };
  if (t.t == tStr) return ModuleSpec(first, start, flags);
  if (t.t == tIdent && !t.reserved()) {
    Name nm = TokName(t);
    Next();
    if (t.t == tEq) {  // import x = require("m"), import x = A.B
      Next();
      if (Is(kRequire) && Peek().t == tLParen) {
        add(ImportKind::All, flags, {}, nm);
        ExprId e = 0;
        if (bodies) e = NewExpr(ExprKind::Name, t.pos), E(e).name = IdentAtom(t), E(e).span = E(e).nameSpan = t.span(), Ref(t.span(), RefKind::Expr, e);
        else IdentAtom(t);
        Next(), Next();
        ModuleSpec(first, start, flags);
        Expect(tRParen);
      } else if (t.t == tIdent && !t.reserved()) {
        add(ImportKind::Alias, flags, {}, nm);
        uint32_t pos = t.pos;
        TypeId ty = TypeName();
        Atom a = TextAtom({pos, prevEnd - pos});
        u.imports[first].type = ty, u.imports[first].module = a, u.imports[first].moduleSpan = {pos, prevEnd - pos};
      } else {
        add(ImportKind::Alias, flags, {}, nm);
        Err();
      }
      for (size_t i = first; i < u.imports.size(); i++) u.imports[i].span = {start, prevEnd - start};
      return;
    }
    add(ImportKind::Default, flags, {}, nm);
    if (!Eat(tComma) && !Is(kFrom)) Err();
  }
  if (t.t == tStar) {
    Next();
    if (Is(kAs)) Next();
    else Err();
    Name nm = ImportName();
    add(ImportKind::All, flags, {}, nm);
  } else if (t.t == tLBrace) {
    Next();
    while (Names(t.t)) {
      uint32_t at = t.pos, fl = flags;
      if (Is(kType)) {
        Tok k = Peek();
        if (k.t == tStr || (k.t == tIdent && k.kw != kAs)) fl |= I_TypeOnly, Next();
      }
      Name a = ImportName(), b = a;
      if (Is(kAs)) Next(), b = ImportName();
      if (a.a) add(ImportKind::Named, fl, a, b);
      if (!Eat(tComma) && t.t != tRBrace) {
        Err();
        if (Is(kFrom) || (t.nl && t.reserved())) break;
        if (t.pos == at) Next();
      }
    }
    Expect(tRBrace);
  }
  if (Is(kFrom)) Next(), ModuleSpec(first, start, flags);
  else Err();
  for (size_t i = first; i < u.imports.size(); i++) u.imports[i].span = {start, prevEnd - start};
}

void Parser::ImportDecl(Mods m) {
  Next();
  ImportClause(m.start, 0);
  Semi();
}

// `whole`: the value is the module, not its default export. Such a declaration is called "export=", at no place.
ExprId Parser::ExportValue(uint32_t start, Span doc, bool whole) {
  DeclId d = NewDecl(DeclKind::Variable, F_Exported | F_DefaultExport | F_Implicit, start);
  D(d).doc = doc;
  const Atom w = whole ? Intern("export=") : 0;
  if (whole && d != kNone) D(d).name = w, D(d).nameSpan = {start, 0};
  if (IsName()) {  // export default foo: also "foo as default", so that a stub says what it is
    Tok k = Peek();
    if (k.t == tSemi || k.t == tEof || k.t == tRBrace || (k.nl && k.t == tIdent)) {
      Import& im = NewImport(ImportKind::ExportName, 0, start);
      Atom a = IdentAtom(t), b = whole ? w : Intern("default");
      im.name = a, im.nameSpan = t.span(), im.alias = b;
    }
  }
  if (js && doc.len) {
    TypeId ty = DocTypeOf(doc);
    D(d).type = ty;
  }
  ExprId v = Init(d, doc);
  D(d).init = v;
  EndD(d);
  Semi();
  return v;
}

void Parser::ExportDecl(Mods m) {
  const uint32_t start = m.start;
  Next();
  uint32_t fl = 0;
  if (Is(kType)) {
    Tok k = Peek();
    if (k.t == tLBrace || k.t == tStar) fl = I_TypeOnly, Next();
  }
  const size_t first = u.imports.size();
  switch (t.t) {
    case tEq: Next(), ExportValue(start, m.doc, true); return;
    case tStar: {
      Next();
      Name nm;
      if (Is(kAs)) Next(), nm = ImportName();
      Import& im = NewImport(ImportKind::Reexport, fl, start);
      im.alias = nm.a, im.aliasSpan = nm.sp;
      Ref(nm.sp, RefKind::Import, (uint32_t)first);
      if (Is(kFrom)) Next(), ModuleSpec(first, start, fl);
      else Err();
      u.imports[first].span = {start, prevEnd - start};
      return Semi();
    }
    case tLBrace: {
      Next();
      while (Names(t.t)) {
        uint32_t at = t.pos, f1 = fl;
        if (Is(kType)) {
          Tok k = Peek();
          if (k.t == tStr || (k.t == tIdent && k.kw != kAs)) f1 |= I_TypeOnly, Next();
        }
        Name a = ImportName(), b = a;
        if (Is(kAs)) Next(), b = ImportName();
        if (a.a) {
          Import& im = NewImport(ImportKind::ExportName, f1, start);
          im.name = a.a, im.nameSpan = a.sp, im.alias = b.a, im.aliasSpan = b.sp;
          uint32_t i = (uint32_t)u.imports.size() - 1;
          Ref(a.sp, RefKind::Import, i);
          if (b.sp.pos != a.sp.pos) Ref(b.sp, RefKind::Import, i);
        }
        if (!Eat(tComma) && t.t != tRBrace) {
          Err();
          if (t.pos == at) Next();
        }
      }
      Expect(tRBrace);
      if (Is(kFrom)) {
        for (size_t i = first; i < u.imports.size(); i++) u.imports[i].kind = ImportKind::Reexport;
        Next();
        ModuleSpec(first, start, fl);
      } else {
        if (u.imports.size() == first) NewImport(ImportKind::ExportName, fl, start);  // export {}: this is a module
        for (size_t i = first; i < u.imports.size(); i++) u.imports[i].span = {start, prevEnd - start};
      }
      return Semi();
    }
    case tAt: Decorators(); break;
    default: break;
  }
  if (Is(kAs) && Peek().kw == kNamespace) {  // export as namespace Foo
    Next(), Next();
    Name nm = ImportName();
    Import& im = NewImport(ImportKind::ExportName, 0, start);
    im.alias = nm.a, im.aliasSpan = nm.sp, im.span = {start, prevEnd - start};
    Ref(nm.sp, RefKind::Import, (uint32_t)first);
    return Semi();
  }
  if (Is(kImport)) {  // export import x = A.B
    Next();
    ImportClause(start, 0);
    if (u.imports.size() > first && u.imports[first].alias) {
      Import a = u.imports[first];
      Import& im = NewImport(ImportKind::ExportName, 0, start);
      im.name = im.alias = a.alias, im.nameSpan = im.aliasSpan = a.aliasSpan, im.span = a.span;
    }
    return Semi();
  }
  m.flags |= F_Exported;
  if (Is(kDefault)) {
    Next();
    m.flags |= F_DefaultExport;
    if (t.t == tAt) Decorators();
    bool decl = Is(kFunction) || Is(kClass);
    if (!decl && t.t == tIdent && (t.kw == kAsync || t.kw == kAbstract || t.kw == kInterface)) {
      Tok k = Peek();
      decl = !k.nl && (t.kw == kAsync ? k.kw == kFunction : t.kw == kAbstract ? k.kw == kClass : k.t == tIdent && !js);
    }
    if (!decl) return (void)ExportValue(start, m.doc);
  }
  if (!Declaration(m)) Err();
}

// ---------------------------------------------------------------- statements
// A declaration that starts with a (contextual) keyword. False, and nothing read, when this is something else.
bool Parser::Declaration(Mods m) {
  if (t.t != tIdent) return false;
  switch (t.kw) {
    case kVar: VarDecl(m, true, false); return true;
    case kConst:
      if (Peek().kw == kEnum) {
        Next();
        m.flags |= F_Const;
        EnumDecl(m);
        return true;
      }
      VarDecl(m, false, false);
      return true;
    case kLet: {
      Tok k = Peek();
      if (!(k.t == tLBrack || k.t == tLBrace || (k.t == tIdent && k.kw != kIn && k.kw != kInstanceof))) return false;
      VarDecl(m, false, false);
      return true;
    }
    case kUsing: {
      Tok k = Peek();
      if (k.t != tIdent || k.nl || k.reserved()) return false;
      VarDecl(m, false, false);
      return true;
    }
    case kAwait: {
      if (Peek().kw != kUsing) return false;
      State sv = Save();
      Next();
      Tok k = Peek();
      if (k.t == tIdent && !k.nl && !k.reserved()) return VarDecl(m, false, false), true;
      Restore(sv);
      return false;
    }
    case kFunction: FunctionDecl(m); return true;
    case kAsync: {
      Tok k = Peek();
      if (k.kw != kFunction || k.nl) return false;
      Next();
      m.flags |= F_Async;
      FunctionDecl(m);
      return true;
    }
    case kClass: ClassDecl(m, kNone, false); return true;
    case kEnum: EnumDecl(m); return true;
    default: break;
  }
  if (js) return false;
  switch (t.kw) {
    case kAbstract:
      if (Tok k = Peek(); k.kw != kClass || k.nl) return false;
      Next();
      m.flags |= F_Abstract;
      ClassDecl(m, kNone, false);
      return true;
    case kInterface: {
      Tok k = Peek();
      if (k.t != tIdent || k.nl) return false;
      InterfaceDecl(m);
      return true;
    }
    case kType: {
      Tok k = Peek();
      if (k.t != tIdent || k.nl || k.kw == kIn || k.kw == kInstanceof) return false;
      AliasDecl(m);
      return true;
    }
    case kNamespace: case kModule: {
      Tok k = Peek();
      if ((k.t != tIdent && k.t != tStr) || k.nl || k.reserved()) return false;
      NamespaceDecl(m);
      return true;
    }
    case kGlobal:
      if (Peek().t != tLBrace) return false;
      NamespaceDecl(m);
      return true;
    case kDeclare: {
      Tok k = Peek();
      if (k.t != tIdent || k.nl || k.kw == kIn || k.kw == kInstanceof) return false;
      bool a = st.ambient;
      Next();
      st.ambient = true;
      bool ok = Declaration(m);
      st.ambient = a;
      if (!ok) Err();
      return true;
    }
    default: return false;
  }
}

void Parser::Statements() {
  bool j = false;
  while (t.t != tRBrace && t.t != tEof) {
    uint32_t at = t.pos;
    Statement();
    j = j || jump;
    if (t.pos == at && t.t != tEof) {
      Err();
      if (t.t == tRBrace) break;
      Next();
    }
  }
  jump = j;
}

void Parser::Module() {
  while (t.t != tEof) {
    if (js && !docQueue.empty()) DocDecls();
    uint32_t at = t.pos;
    Statement();
    if (t.pos == at && t.t != tEof) Err(), Next();
  }
  if (js) DocDecls();
  Settle(0, n);
  SetVisible(lets, 0, 0, n);
  SetVisible(vars, 0, 0, n);
}

// The body of a function, at its '{'. A stub only counts brackets to find its end. The parser can come to another end
// when there are errors: then it is made to read just that much, so that both make the same of what follows.
void Parser::Body() {
  if (!bodies) return (void)Skip(true);
  if (inBody) return Block();
  inBody = true;
  hide++;
  const State from = Save();
  const Ctx ctx = st;
  const size_t decls = u.decls.size(), types = u.types.size(), exprs = u.exprs.size(), refs = u.refs.size(), lists = u.lists.size(),
               imports = u.imports.size(), nt = tmp.size(), nr = rets.size(), nv = vars.size(), nl = lets.size(),
               np = patches.size(), ng = tags.size(), nf = thisF.size(), no = tagsOpen.size(), pe = pending.size(),
               ne = flow ? flow->endless.size() : 0, nb = flow ? flow->bare.size() : 0, nc = flow ? flow->cases.size() : 0,
               nu = flow ? flow->guards.size() : 0;
  std::vector<ThisF> found;  // the this.x = .. that Skip sees
  State after;
  uint32_t end = 0;
  auto scan = [&] {
    Restore(from);
    const size_t f = thisF.size();
    noteThis = true;
    end = Skip(false) ? prevEnd : n;
    noteThis = false;
    after = Save();
    found.assign(thisF.begin() + f, thisF.end());
    thisF.resize(f);
  };
  bool again = strict;
  if (!strict) {
    const uint32_t errors = u.errors;
    errAt = kNone;
    Block();
    if (u.errors != errors) {
      const State here = Save();
      scan();
      bool same = t.pos == here.t.pos && t.t == here.t.t && prevEnd == here.prevEnd && found.size() == thisF.size() - nf;
      for (size_t i = 0; same && i < found.size(); i++) same = found[i].name.pos == thisF[nf + i].name.pos;
      if (same) {
        Restore(here);
      } else {
        again = strict = true;
        u.decls.resize(decls), u.types.resize(types), u.exprs.resize(exprs), u.refs.resize(refs), u.lists.resize(lists);
        u.imports.resize(imports), tmp.resize(nt), rets.resize(nr), vars.resize(nv), lets.resize(nl), patches.resize(np);
        tags.resize(ng), thisF.resize(nf), tagsOpen.resize(no), pending.resize(pe);
        if (flow) flow->endless.resize(ne), flow->bare.resize(nb), flow->cases.resize(nc), flow->guards.resize(nu);
        st = ctx;
      }
    }
  } else {
    scan();
  }
  if (again) {
    const uint32_t all = n;
    n = end;
    Restore(from);
    direct = exportsObj = false, stmtPos = pendingImport = kNone, reqEnd = 0;
    Block();
    while (t.t != tEof) {
      const uint32_t at = t.pos;
      Statement();
      if (t.pos == at && t.t != tEof) Next();
    }
    n = all;
    st = ctx;
    Restore(after);
    std::unordered_map<uint32_t, ThisF> had;
    for (size_t i = nf; i < thisF.size(); i++) had.emplace(thisF[i].name.pos, thisF[i]);
    thisF.resize(nf);
    for (auto& f : found) {
      auto it = had.find(f.name.pos);
      thisF.push_back(it == had.end() ? f : it->second);
    }
  }
  hide--;
  inBody = false;
}

// The guards since `mark` hold up to here.
void Parser::Settle(size_t mark, uint32_t end) {
  for (size_t i = mark; i < pending.size(); i++) {
    Flow::Guard& g = flow->guards[pending[i] >> 1];
    To(pending[i] & 1 ? g.no : g.yes, end);
  }
  pending.resize(std::min(mark, pending.size()));
}

void Parser::Block() {
  uint32_t pos = t.pos;
  const size_t lm = lets.size(), pm = pending.size();
  Next();
  st.block++;
  Statements();
  st.block--;
  Expect(tRBrace);
  Settle(pm, prevEnd);
  SetVisible(lets, lm, pos, prevEnd);
}

void Parser::Semi() {
  if (t.t == tSemi) return Next();
  if (t.nl || t.t == tRBrace || t.t == tEof) return;
  Err();
}

void Parser::Statement() {
  jump = false;
  if (Deep()) return DeepSkip();
  if (cancel && cancel->load(std::memory_order_relaxed)) {  // the rest is not read any more
    p = n;
    Next();
    return;
  }
  Mods m{t.pos, st.allExported ? (uint32_t)F_Exported : 0, DocOf(t)};
  switch (t.t) {
    case tSemi: return Next();
    case tLBrace: return Block();
    case tAt:
      Decorators();
      if (Is(kExport)) return ExportDecl(m);
      if (!Declaration(m)) Err();
      return;
    case tIdent: break;
    default: return ExpressionStatement();
  }
  if (t.kw == kNo) return ExpressionStatement();
  auto paren = [&] {
    if (Expect(tLParen)) Expression(), Expect(tRParen);
  };
  switch (t.kw) {
    case kIf: return If();
    case kFor: return For();
    case kWhile: return While();
    case kWith:
      Next();
      paren();
      return Sub();
    case kDo: {
      const uint32_t at = t.pos;
      Next();
      const bool b = broke;
      broke = false;
      Sub();
      jump = jump && !broke;
      broke = b;
      if (Is(kWhile)) Next(), paren();
      else Err();
      if (flow) flow->loops.push_back({at, prevEnd - at});
      Eat(tSemi);
      return;
    }
    case kReturn: return Return();
    case kThrow:
      Next();
      if (t.t != tSemi && !t.nl) Expression();
      jump = true;
      return Semi();
    case kBreak: case kContinue:
      if (t.kw == kBreak || Peek().t == tIdent) broke = true;
      jump = true;
      Next();
      if (IsName() && !t.nl) {
        Name nm = TokName(t);
        ExprId e = NewExpr(ExprKind::Label, t.pos);
        E(e).name = nm.a, E(e).nameSpan = nm.sp;
        if (e) Ref(nm.sp, RefKind::Expr, e);
        Next();
        EndE(e);
      }
      return Semi();
    case kTry: return Try();
    case kSwitch: return Switch();
    case kDebugger: Next(); return Semi();
    case kImport: {
      Tk k = Peek().t;
      if (k == tLParen || k == tDot) return ExpressionStatement();
      return ImportDecl(m);
    }
    case kExport: return ExportDecl(m);
    default: break;
  }
  if (!Declaration(m)) ExpressionStatement();
}

void Parser::Return() {
  const uint32_t pos = t.pos;
  Span doc = DocOf(t);
  Next();
  jump = true;
  if (t.t == tSemi || t.t == tRBrace || t.t == tEof || t.nl) {
    if (flow && st.owner != kNone) flow->bare.push_back(st.owner);
    if (t.t == tSemi) Next();
    return;
  }
  if (wrapReturns && !st.fn && !st.block) {  // of the function that makes the module: module.exports = ..
    exportsObj = t.t == tLBrace;
    ExprId v = ExportValue(pos, doc, true);
    exportsObj = false;
    if (v) rets.push_back(v);
    return;
  }
  ExprId e = Expression();
  if (e && !st.gen) rets.push_back(e);
  jump = true;
  Semi();
}

void Parser::If() {
  const size_t first = flow ? flow->guards.size() : 0;
  std::vector<uint32_t> chain;  // the guards of "if .. else if ..": index << 1 | its branch jumps
  bool all = true;
  for (;;) {  // "else if" chains can be long
    Next();
    ExprId c = 0;
    if (Expect(tLParen)) c = Expression(), Expect(tRParen);
    const uint32_t yes = prevEnd;
    if (t.t == tRBrace) return;
    Sub();
    const bool j = jump;
    all = all && j;
    if (flow) {
      chain.push_back((uint32_t)flow->guards.size() << 1 | (uint32_t)j);
      flow->guards.push_back({c, {yes, prevEnd - yes}, {prevEnd, 0}});
    }
    if (!Is(kElse)) {
      all = false;
      break;
    }
    Next();
    if (Is(kIf)) continue;
    Sub();
    if (flow && jump && !all && chain.size() == 1 && !j) pending.push_back((uint32_t)first << 1);
    all = all && jump;
    break;
  }
  for (size_t i = 0; i < chain.size(); i++) {
    Flow::Guard& g = flow->guards[chain[i] >> 1];
    To(g.no, prevEnd);
    bool holds = true;  // behind it all: when this branch and those before it jump
    for (size_t k = 0; k <= i && holds; k++) holds = chain[k] & 1;
    if (holds) pending.push_back((chain[i] >> 1) << 1 | 1);
    else if (i > 16) break;
  }
  jump = all;
}

void Parser::While() {
  const uint32_t at = t.pos;
  Next();
  ExprId c = 0;
  if (Expect(tLParen)) c = Expression(), Expect(tRParen);
  Loop(c, prevEnd);
  if (flow) flow->loops.push_back({at, prevEnd - at});
}

// The body of a loop that goes on as long as c.
void Parser::Loop(ExprId c, uint32_t from) {
  const bool b = broke;
  broke = false;
  if (t.t != tRBrace && t.t != tEof) Sub();
  if (flow && c) {
    if (!broke) pending.push_back((uint32_t)flow->guards.size() << 1 | 1);
    flow->guards.push_back({c, {from, prevEnd - from}, {prevEnd, 0}});
  }
  jump = !broke && c && u.exprs[c].kind == ExprKind::Literal && u.exprs[c].lit == Lit::Bool && s[u.exprs[c].span.pos] == 't';
  broke = b;
}

void Parser::For() {
  const uint32_t pos = t.pos;
  const size_t lm = lets.size();
  Next();
  if (Is(kAwait)) Next();
  if (!Expect(tLParen)) return;
  bool noIn = st.noIn, decl = false;
  st.noIn = true;
  if (Is(kVar) || Is(kConst)) decl = true;
  else if (Is(kLet)) decl = Peek().t == tIdent || Peek().t == tLBrack || Peek().t == tLBrace;
  else if (Is(kUsing)) decl = Peek().t == tIdent && Peek().kw != kOf && Peek().kw != kIn;
  else if (Is(kAwait) && Peek().kw == kUsing) Next(), decl = true;
  if (decl) {
    Mods m{t.pos, 0, {}};
    VarDecl(m, Is(kVar), true);
  } else if (t.t != tSemi) {
    bool pat = false;
    if (t.t == tLBrack || t.t == tLBrace) {
      State sv = Save();
      pat = Skip(false, 2000) && (Is(kOf) || Is(kIn));
      Restore(sv);
    }
    size_t pm = patches.size(), m = tmp.size();
    if (pat) {
      Bind b;
      b.target = true;
      Pattern(b, 0);
      tmp.resize(m);
    } else {
      Expression();
    }
    if (Is(kOf) || Is(kIn)) {
      bool of = Is(kOf);
      Next();
      st.noIn = false;
      uint32_t at = t.pos;
      ExprId x = Expression();
      Patch(pm, pat ? Un(of ? ExprKind::Element : ExprKind::Key, Op::None, at, x) : 0);
    }
  }
  st.noIn = false;
  ExprId c = 0;
  uint32_t from = prevEnd;
  if (t.t == tSemi) {
    Next();
    if (t.t != tSemi) c = Expression();
    from = prevEnd;
    if (Expect(tSemi) && t.t != tRParen) Expression();
  }
  st.noIn = noIn;
  Expect(tRParen);
  Loop(c, from);
  if (flow) flow->loops.push_back({pos, prevEnd - pos});
  SetVisible(lets, lm, pos, prevEnd);
}

void Parser::Switch() {
  Next();
  ExprId on = 0;
  if (Expect(tLParen)) on = Expression(), Expect(tRParen);
  uint32_t pos = t.pos;
  if (!Expect(tLBrace)) return;
  const size_t lm = lets.size(), pm = pending.size();
  size_t open = flow ? flow->cases.size() : 0;  // the clauses that are still being read
  const bool b = broke;
  bool all = false, j = false;
  broke = false;
  auto close = [&](uint32_t to) {
    for (; flow && open < flow->cases.size(); open++) To(flow->cases[open].span, to);
  };
  st.block++;
  while (t.t != tRBrace && t.t != tEof) {
    uint32_t at = t.pos;
    if (Is(kCase) || Is(kDefault)) {
      ExprId v = 0;
      if (j) close(at);
      Settle(pm, at);
      j = false;
      if (Is(kCase)) Next(), v = Expression();
      else Next(), all = true;
      Expect(tColon);
      if (flow) flow->cases.push_back({on, v, {prevEnd, 0}});
    } else {
      Statement();
      j = j || jump;
    }
    if (t.pos == at) {
      Err();
      Next();
    }
  }
  close(t.pos);
  st.block--;
  Settle(pm, t.pos);
  Expect(tRBrace);
  SetVisible(lets, lm, pos, prevEnd);
  jump = all && j && !broke;
  broke = b;
}

void Parser::Try() {
  Next();
  if (t.t == tLBrace) Block();
  else Err();
  bool all = jump;
  if (Is(kCatch)) {
    const uint32_t pos = t.pos;
    const size_t lm = lets.size();
    Next();
    if (Eat(tLParen)) {
      Hide h(*this, true);
      Bind b;
      b.flags = F_Local, b.make = bodies;
      size_t pm = patches.size();
      if (IsName()) {
        DeclId d = NewDecl(DeclKind::Local, F_Local, t.pos);
        SetName(d, TokName(t));
        AddScoped(d, false);
        Next();
        if (Eat(tColon)) {
          TypeId ty = ParseType();
          D(d).type = ty;
        }
        EndD(d);
      } else if (t.t == tLBrace || t.t == tLBrack) {
        Pattern(b, 0);
        if (Eat(tColon)) ParseType();
        Patch(pm, 0);
      } else {
        Err();
      }
      Expect(tRParen);
    }
    if (t.t == tLBrace) Block();
    else Err();
    all = all && jump;
    SetVisible(lets, lm, pos, prevEnd);
  }
  if (Is(kFinally)) {
    Next();
    if (t.t == tLBrace) Block();
    else Err();
    all = all || jump;
  }
  jump = all;
}

void Parser::ExpressionStatement() {
  if (IsName()) {
    uint32_t q = t.end;
    while (At(q) == ' ') q++;
    if (At(q) == ':') {  // a label
      DeclId d = bodies ? NewDecl(DeclKind::Label, F_Local, t.pos) : kNone;
      SetName(d, TokName(t));
      if (d != kNone) vars.push_back(d);
      Next();
      EndD(d);
      Next();
      if (t.t != tRBrace && t.t != tEof) Sub();
      if (broke) jump = false;
      return;
    }
  }
  const uint32_t pos = t.pos;
  const bool module = js && st.fn == 0;
  if (module) FindWrapper(), ExportCall();
  ExprId a = 0;
  for (bool first = true;; first = false) {
    stmtPos = t.pos;
    ExprId e = 0;
    if (module && t.t == tIdent && AssignDecl(e)) {
    } else {
      e = Assign();
    }
    stmtPos = kNone;
    a = first ? e : Bin(Op::Comma, pos, a, e);
    if (!Eat(tComma)) break;
  }
  Semi();
}

}  // namespace lang::ts
