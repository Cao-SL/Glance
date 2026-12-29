// Python: statements and declarations (see parser.h).
#include "parser.h"

namespace lang::py {

// Before a statement: a stub keeps no expressions, and no types of what it leaves out.
void Parser::Reset() {
  if (bodies) return;
  u.exprs.resize(1), elists_.clear();
  if (!sc->hidden) return;
  if (u.types.size() > keepTypes_) u.types.resize(keepTypes_);
  if (u.lists.size() > keepLists_) u.lists.resize(keepLists_);
}

void Parser::Statement() {
  Reset();
  left_ = false;
  if (!Is(Tk::Str)) docFor_ = kNone;
  const uint32_t start = t.pos;
  switch (t.k) {
    case Tk::If: return If();
    case Tk::While: return While();
    case Tk::For: return For();
    case Tk::Try: return Try();
    case Tk::With: return With(false);
    case Tk::Def: return Function({}, start, false);
    case Tk::Class: return Class({}, start);
    case Tk::At: return Decorated();
    case Tk::Async:
      Next();
      if (Is(Tk::Def)) return Function({}, start, true);
      if (Is(Tk::With)) return With(true);
      if (Is(Tk::For)) return For(true);
      Error();
      return SimpleLine();
    case Tk::Name:
      if (IsWord("match") && MatchAhead()) return Match();
      break;
    default: break;
  }
  SimpleLine();
}

void Parser::SimpleLine() {
  do {
    if (Is(Tk::Semi)) Error();
    else Simple();
  } while (Eat(Tk::Semi) && !LineEnd());
  if (!LineEnd()) Error(), SkipLine();
  Eat(Tk::Newline);
}

// What does not belong there is still read for its names.
void Parser::SkipLine() {
  while (!LineEnd()) {
    if (Starts()) Tests();
    else Next();
  }
}

void Parser::Simple() {
  const uint32_t start = t.pos;
  switch (t.k) {
    case Tk::Pass: return Next();
    case Tk::Break: case Tk::Continue:
      Next();
      left_ = true;
      return;
    case Tk::Return: {
      Next();
      const ExprId v = Starts() ? Tests() : 0;
      if (sc->kind == In::Function && bodies && !dead_) rets_.push_back(v);
      left_ = true;
      return;
    }
    case Tk::Raise:
      Next();
      if (Starts()) {
        Test();
        if (Eat(Tk::From)) Test();
        else if (Is(Tk::Comma)) Error(), Next(), Tests();
      }
      left_ = true;
      return;
    case Tk::Assert: {
      Next();
      const ExprId c = Test();
      if (Eat(Tk::Comma)) Test();
      Rest(c, Lit::Bool);
      return;
    }
    case Tk::Global: case Tk::Nonlocal: {
      const bool global = Is(Tk::Global);
      Next();
      const size_t mark = tmp.size();
      while (Is(Tk::Name)) {
        if (sc->kind == In::Function) outer_.push_back({t.a, global});
        tmp.push_back(Name1());
        if (!Eat(Tk::Comma)) break;
      }
      if (tmp.size() == mark) Error();
      const ExprId e = NewExpr(ExprKind::Other, start);
      const List l = TakeE(mark);
      const Atom name = bodies ? Intern(global ? "global" : "nonlocal") : 0;
      E(e).args = l, E(e).name = name;
      EndE(e);
      return;
    }
    case Tk::Del: {
      Next();
      const ExprId v = Starts() ? Tests() : 0;
      if (!v) Error();
      const size_t mark = tmp.size();
      if (v) tmp.push_back(v);
      const ExprId e = NewExpr(ExprKind::Other, start);
      const List l = TakeE(mark);
      const Atom name = bodies ? Intern("del") : 0;
      E(e).args = l, E(e).name = name;
      EndE(e);
      return;
    }
    case Tk::Import: return Import();
    case Tk::From: return From();
    case Tk::Name:
      if (IsWord("type") && TypeAliasNext()) return TypeAlias();
      break;
    default: break;
  }
  if (!Starts() && !Is(Tk::Bad)) return Error(), Next();
  ExprStatement();
}

void Parser::ExprStatement() {
  const uint32_t from = t.pos;
  const Tok first = t;
  const DeclId doc = docFor_;
  docFor_ = kNone;
  const ExprId e = Tests();
  const bool all = sc->kind == In::Module && first.k == Tk::Name && u.atoms[first.a] == "__all__";
  if (Is(Tk::Colon) && e) {
    Next();
    const TypeId type = Annotation();
    ExprId v = 0;
    if (Eat(Tk::Set)) v = Tests();
    if (v) Expr1(ExprKind::Assign, from, e, v);
    if (E(e).kind == ExprKind::Name || E(e).kind == ExprKind::Member) Bind(e, v, from, prevEnd, type);
    else if (E(e).kind != ExprKind::Index) Error();
    if (all) All(v, false);
  } else if (Is(Tk::Set)) {
    const size_t mark = tmp.size();
    tmp.push_back(e);
    while (Eat(Tk::Set)) tmp.push_back(Tests());
    const ExprId v = tmp.back();
    tmp.pop_back();
    ExprId as = v;
    for (size_t i = tmp.size(); i-- > mark;) as = Expr1(ExprKind::Assign, from, tmp[i], as);
    const size_t count = tmp.size();
    for (size_t i = mark; i < count; i++) Bind(tmp[i], v, from, prevEnd);
    tmp.resize(mark);
    if (all) All(v, false);
  } else if (Is(Tk::Aug)) {
    const Atom op = bodies ? Intern({s + t.pos, t.end - t.pos - 1}) : 0;
    Next();
    const ExprId v = Tests();
    Expr1(ExprKind::Assign, from, e, v, Op::Arith, op);
    if (e && (E(e).kind == ExprKind::Name || E(e).kind == ExprKind::Member)) {
      const ExprId sum = Made(ExprKind::Binary, e);
      if (sum) E(sum).b = v, E(sum).op = Op::Arith, E(sum).name = op;
      Bind(e, sum, from, prevEnd);
    }
    if (all) All(v, true);
  } else if (first.k == Tk::Str) {
    if (e && E(e).kind == ExprKind::Literal && (LineEnd() || Is(Tk::Semi))) {
      doc_ = {from, prevEnd - from};
      if (doc != kNone && (D(doc).kind == DeclKind::Variable || D(doc).kind == DeclKind::Field)) D(doc).doc = doc_;
    }
  } else if (e && E(e).kind == ExprKind::Call) {
    const Expr c = E(E(e).a);
    if (c.kind == ExprKind::Member && c.name && c.a) {
      if (u.atoms[c.name] == "exit" && E(c.a).kind == ExprKind::Name && u.atoms[E(c.a).name] == "sys") left_ = true;
      if (all && (u.atoms[c.name] == "extend" || u.atoms[c.name] == "append") && E(e).args.count) All(EL(E(e).args, 0), true);
    }
  }
}

// ---------------------------------------------------------------- blocks
void Parser::Block() {
  const size_t rests = rests_.size();
  int extra = 0;
  if (Deep()) {
    Error();
    while (!Is(Tk::End)) {
      const Tk k = t.k;
      Next();
      if (k == Tk::Indent) extra++;
      if (k == Tk::Dedent && !extra--) break;
    }
    return;
  }
  while (!Is(Tk::End)) {
    if (Is(Tk::Dedent)) {
      Next();
      if (!extra--) break;
    } else if (Is(Tk::Indent)) {
      Error(), extra++, Next();
    } else if (Is(Tk::Newline)) {
      Next();
    } else {
      Statement();
    }
  }
  CloseRests(rests);
}

Span Parser::Suite() {
  if (!Eat(Tk::Colon)) {
    Error(), SkipLine();
  }
  left_ = false;
  uint32_t from = t.pos;
  if (Eat(Tk::Newline)) {
    if (!Is(Tk::Indent)) return Error(), Span{prevEnd, 0};
    Next();
    from = t.pos;
    Block();
  } else if (LineEnd()) {
    return Span{prevEnd, 0};
  } else {
    const size_t rests = rests_.size();
    Reset();
    SimpleLine();
    CloseRests(rests);
  }
  return {from, prevEnd > from ? prevEnd - from : 0};
}

ExprId Parser::Guard(const char* name, ExprId cond, Lit truth, uint32_t from) {
  if (!bodies) return 0;
  const Atom a = Intern(name);
  const ExprId e = NewExpr(ExprKind::Other, from);
  E(e).name = a, E(e).a = cond, E(e).lit = truth;
  return e;
}

void Parser::EndGuard(ExprId g) {
  if (!g) return;
  EndE(g);
  if (left_) E(g).op = Op::Other;
}

void Parser::Rest(ExprId cond, Lit truth) {
  if (!bodies || !cond) return;
  rests_.push_back(Guard("rest", cond, truth, prevEnd));
}

void Parser::CloseRests(size_t mark) {
  for (size_t i = mark; i < rests_.size(); i++) EndE(rests_[i]);
  if (rests_.size() > mark) rests_.resize(mark);
}

void Parser::If() {
  struct Part {
    ExprId cond, other;
    bool left;
  };
  std::vector<Part> parts;
  bool all = true, otherwise = false, otherLeft = false;
  int dead = 0;
  do {
    Next();
    const ExprId c = NamedTest();
    const int known = Static(c);
    const ExprId g = known > 0 ? 0 : Guard("if", c, Lit::Bool, t.end);
    dead_ += known < 0;
    Suite();
    dead_ -= known < 0;
    EndGuard(g);
    if (known >= 0) all = all && left_;
    parts.push_back({c, 0, left_ && !known});
    if (known > 0) dead_++, dead++;  // the other branches
    if ((Is(Tk::Elif) || Is(Tk::Else)) && known >= 0) parts.back().other = Guard("if", c, Lit::Null, t.pos);
  } while (Is(Tk::Elif));
  if (Is(Tk::Else)) {
    Next();
    Suite();
    otherwise = true, otherLeft = left_, all = all && left_;
  } else {
    all = false;
  }
  dead_ -= dead;
  for (Part& x : parts) {
    left_ = all;
    EndGuard(x.other);
  }
  for (Part& x : parts)
    if (x.left) Rest(x.cond, Lit::Null);
  if (otherwise && otherLeft && parts.size() == 1 && !parts[0].left) Rest(parts[0].cond, Lit::Bool);
  left_ = all;
}

void Parser::While() {
  Next();
  const ExprId c = NamedTest();
  const ExprId g = Guard("loop", c, Lit::Bool, t.end);
  Suite();
  EndGuard(g);
  if (Is(Tk::Else)) Next(), Suite();
  left_ = false;
}

void Parser::For(bool async) {
  Next();
  const uint32_t from = t.pos;
  const ExprId target = Targets();
  if (!Eat(Tk::In)) Error();
  const ExprId it = Starts() ? Tests() : 0;
  if (!it) Error();
  const ExprId el = Made(ExprKind::Element, it);
  if (el && async) E(el).op = Op::Other;
  Bind(target, el, from, prevEnd);
  const ExprId g = Guard("loop", 0, Lit::None, t.end);
  Suite();
  EndGuard(g);
  if (Is(Tk::Else)) Next(), Suite();
  left_ = false;
}

void Parser::Try() {
  Next();
  auto part = [&] {
    const ExprId g = Guard("try", 0, Lit::None, t.end);
    Suite();
    EndGuard(g);
  };
  part();
  bool all = left_;
  if (!Is(Tk::Except) && !Is(Tk::Finally)) Error();
  while (Is(Tk::Except)) {
    Next();
    const bool group = Eat(Tk::Star);
    if (Starts()) {
      const uint32_t at = t.pos;
      ExprId type = Test();
      auto bind = [&] {
        if (!Is(Tk::Name)) return Error();
        const Tok k = t;
        const ExprId e = Name1();
        BindAt(k.a, k.span(), e, group ? 0 : CallOf(type, nullptr), at, k.end, 0);
      };
      if (Is(Tk::Comma)) {
        const size_t mark = tmp.size();
        tmp.push_back(type);
        while (Eat(Tk::Comma)) {
          const Lex was = Save();
          bool old = false;  // Python 2: except E, e:
          if (Is(Tk::Name) && s[t.pos] >= 'a' && s[t.pos] <= 'z') Next(), old = Is(Tk::Colon);
          Restore(was);
          if (old) {
            Error(), bind();
            break;
          }
          tmp.push_back(Test());
        }
        type = NewExpr(ExprKind::Tuple, at);
        const List l = TakeE(mark);
        E(type).args = l;
        EndE(type);
      }
      if (Eat(Tk::As)) bind();
    }
    part();
    all = all && left_;
  }
  if (Is(Tk::Else)) Next(), part();
  if (Is(Tk::Finally)) {
    Next();
    Suite();
    all = all || left_;
  }
  left_ = all;
}

void Parser::With(bool async) {
  Next();
  do {
    const uint32_t at = t.pos;
    withParen_ = Is(Tk::LPar), withAsync_ = async;
    const ExprId v = Test();
    withParen_ = false;
    if (Is(Tk::As)) WithItem(at, v, async);
  } while (Eat(Tk::Comma) && Starts());
  Suite();
}

void Parser::WithItem(uint32_t from, ExprId value, bool async) {
  Next();
  if (!Starts()) return Error();
  const ExprId target = Postfix();
  const ExprId v = async ? Made(ExprKind::Await, CallOf(value, "__aenter__")) : CallOf(value, "__enter__");
  Bind(target, v, from, prevEnd);
}

// ---------------------------------------------------------------- match
bool Parser::MatchAhead() {
  const Lex was = Save();
  Next();
  bool yes = false;
  if ((Starts() || Is(Tk::Star)) && t.k != Tk::DStar) {
    Tk last = Tk::End;
    while (!LineEnd()) last = t.k, Next();
    yes = last == Tk::Colon;
  }
  const uint32_t errors = u.errors;
  Restore(was);
  u.errors = errors;
  return yes;
}

void Parser::Match() {
  Next();
  const ExprId subject = Tests();
  if (!Eat(Tk::Colon)) Error(), SkipLine();
  Eat(Tk::Newline);
  if (!Is(Tk::Indent)) return Error();
  Next();
  bool all = false;
  while (!Is(Tk::End)) {
    if (Is(Tk::Dedent)) {
      Next();
      break;
    }
    if (Is(Tk::Newline)) {
      Next();
      continue;
    }
    if (!IsWord("case")) {
      if (Is(Tk::Indent)) {
        Error(), Next(), Block();
        continue;
      }
      Error(), Statement();
      continue;
    }
    Reset();
    Next();
    const bool any = IsWord("_");
    const uint32_t at = t.pos;
    ExprId cls = Pattern(subject);
    if (Is(Tk::Comma)) {  // an open sequence: case a, b:
      while (Eat(Tk::Comma))
        if (!Is(Tk::Colon) && !Is(Tk::If)) Pattern(0);
      cls = 0;
    }
    ExprId cond = 0;
    if (bodies && cls && subject) cond = Expr1(ExprKind::Binary, at, subject, cls, Op::Compare, Intern("isa"));
    if (Eat(Tk::If)) NamedTest();
    const ExprId g = Guard("case", cond, cond ? Lit::Bool : Lit::None, t.end);
    Suite();
    EndGuard(g);
    all = left_ && any;  // (only the last one tells; good enough)
  }
  left_ = all;
}

// The names a pattern binds. The result: the class (or a Tuple of them) every match is an instance of; 0: not known.
ExprId Parser::Pattern(ExprId subject) {
  const uint32_t at = t.pos;
  ExprId cls = Pattern1(subject);
  if (Is(Tk::Pipe)) {
    const size_t mark = tmp.size();
    tmp.push_back(cls);
    while (Eat(Tk::Pipe)) tmp.push_back(Pattern1(subject));
    bool every = true;
    for (size_t i = mark; i < tmp.size(); i++) every = every && tmp[i];
    if (every) {
      cls = NewExpr(ExprKind::Tuple, at);
      const List l = TakeE(mark);
      E(cls).args = l;
      E(cls).span = {at, 0};
    } else {
      cls = 0;
    }
    tmp.resize(mark);
  }
  while (Eat(Tk::As)) {
    if (!Is(Tk::Name)) {
      Error();
      break;
    }
    const ExprId e = Name1();
    BindName(e, cls ? CallOf(cls, nullptr) : subject, at, prevEnd, 0);
  }
  return cls;
}

ExprId Parser::Pattern1(ExprId subject) {
  if (Deep()) return SkipDeep(), 0;
  const uint32_t at = t.pos;
  switch (t.k) {
    case Tk::Name: {
      if (IsWord("_")) {
        const Lex was = Save();
        Next();
        if (!Is(Tk::Dot) && !Is(Tk::LPar)) return 0;
        Restore(was);
      }
      ExprId e = Name1();
      if (!Is(Tk::Dot) && !Is(Tk::LPar)) {
        BindName(e, subject, at, prevEnd, 0);
        return 0;
      }
      while (Eat(Tk::Dot)) {
        if (!Is(Tk::Name)) return Error(), 0;
        const ExprId m = NewExpr(ExprKind::Member, at);
        E(m).a = e, E(m).name = t.a, E(m).nameSpan = t.span();
        AddRef(t.span(), RefKind::Expr, m);
        Next();
        e = EndE(m);
      }
      if (!Is(Tk::LPar)) return 0;
      Next();
      const ExprId inst = CallOf(e, nullptr);
      const size_t mark = tmp.size();
      tmp.push_back(e);
      const bool whole = [&] {
        static const char* const one[] = {"bool", "bytearray", "bytes", "dict", "float", "frozenset", "int", "list", "set", "str", "tuple"};
        if (!e || E(e).kind != ExprKind::Name) return false;
        for (const char* x : one)
          if (u.atoms[E(e).name] == x) return true;
        return false;
      }();
      if (!Is(Tk::RPar)) {
        do {
          if (Is(Tk::Name) && NamedArgNext()) {
            const Tok k = t;
            Next(), Next();
            const ExprId v = NewExpr(ExprKind::NamedArg, k.pos);
            E(v).name = k.a, E(v).nameSpan = k.span();
            AddRef(k.span(), RefKind::Expr, v);
            tmp.push_back(v);
            ExprId part = 0;
            if (inst) part = Made(ExprKind::Member, inst), E(part).name = k.a;
            Pattern(part);
            EndE(v);
          } else {
            Pattern(whole ? inst : 0);
          }
        } while (More(Tk::RPar));
      }
      if (!Eat(Tk::RPar)) Error();
      const ExprId o = NewExpr(ExprKind::Other, at);
      const List l = TakeE(mark);
      const Atom name = bodies ? Intern("pattern") : 0;
      E(o).args = l, E(o).name = name;
      EndE(o);
      return e;
    }
    case Tk::LPar: case Tk::LBra: {
      const Tk close = Is(Tk::LPar) ? Tk::RPar : Tk::RBra;
      Next();
      ExprId only = 0;
      int i = 0;
      bool star = false, seq = close == Tk::RBra;
      if (!Is(close)) {
        do {
          if (Eat(Tk::Star)) {
            star = seq = true;
            if (IsWord("_")) Next();
            else if (Is(Tk::Name)) { const uint32_t from = t.pos; const ExprId e = Name1(); BindName(e, 0, from, prevEnd, 0); }
            else Error();
          } else {
            // (x): the thing itself; which it is shows only behind it
            const bool first = !seq && !i;
            const Lex was = Save();
            bool group = false;
            if (first) {
              int d = depth;
              const uint32_t errors = u.errors;
              for (int k = 0; k < 1000 && !LineEnd() && depth >= d && !(depth == d && Is(Tk::Comma)); k++) Next();
              group = Is(Tk::RPar);
              Restore(was);
              u.errors = errors;
            }
            only = Pattern(group ? subject : star ? 0 : Item(subject, std::to_string(i)));
            if (!group) seq = true;
          }
          i++;
        } while (More(close));
      }
      if (!Eat(close)) Error();
      return seq ? 0 : only;
    }
    case Tk::LCur: {
      Next();
      if (!Is(Tk::RCur)) {
        do {
          if (Eat(Tk::DStar)) {
            if (!Is(Tk::Name)) { Error(); continue; }
            const uint32_t from = t.pos;
            const ExprId e = Name1();
            BindName(e, 0, from, prevEnd, 0);
            continue;
          }
          const ExprId k = Binary(5);
          if (!Eat(Tk::Colon)) { Error(); continue; }
          ExprId v = 0;
          if (bodies && subject && k) {
            v = Made(ExprKind::Index, subject);
            tmp.push_back(k);
            const List l = TakeE(tmp.size() - 1);
            E(v).args = l;
          }
          Pattern(v);
        } while (More(Tk::RCur));
      }
      if (!Eat(Tk::RCur)) Error();
      return 0;
    }
    case Tk::Star:
      Next();
      if (IsWord("_")) Next();
      else if (Is(Tk::Name)) { const uint32_t from = t.pos; const ExprId e = Name1(); BindName(e, 0, from, prevEnd, 0); }
      else Error();
      return 0;
    default:
      if (!Starts()) return Error(), 0;
      Binary(9);  // -1, 1 + 2j, "text"
      return 0;
  }
}

// ---------------------------------------------------------------- functions and classes
void Parser::Decorated() {
  Deco d;
  d.start = t.pos, d.first = tmp.size();
  while (Eat(Tk::At)) {
    const uint32_t at = t.pos;
    const ExprId e = NamedTest();
    const ExprId a = Expr1(ExprKind::Attribute, at, e);
    tmp.push_back(a);
    if (e) {
      const ExprId c = E(e).kind == ExprKind::Call ? E(e).a : e;
      const Atom name = c && (E(c).kind == ExprKind::Name || E(c).kind == ExprKind::Member) ? E(c).name : 0;
      const string& x = u.atoms[name];
      if (x == "staticmethod") d.flags |= F_Static, d.isStatic = true;
      else if (x == "classmethod") d.flags |= F_Static | F_Ref;
      else if (x == "property" || x == "cached_property" || x == "abstractproperty") d.property = true, d.flags |= x[0] == 'a' ? F_Getter | F_Abstract : F_Getter;
      else if ((x == "setter" || x == "deleter" || x == "getter") && E(c).kind == ExprKind::Member) d.property = true, d.flags |= x[0] == 'g' ? F_Getter : F_Setter;
      else if (x == "abstractmethod") d.flags |= F_Abstract;
      else if (x == "overload") d.flags |= F_Partial | F_NoBody;
      else if (x == "override" || x == "final" || x == "abstractclassmethod") d.flags |= x[0] == 'f' ? F_Sealed : F_Override;
      else if (x == "dataclass") d.dataclass = true, d.other = true;
      else d.other = true;
    }
    if (!LineEnd()) Error(), SkipLine();
    while (Is(Tk::Newline)) Next();
    if (Is(Tk::Indent)) Error(), Next();
  }
  const uint32_t start = t.pos;
  const bool async = Is(Tk::Async);
  if (async) Next();
  if (Is(Tk::Def)) Function(d, start, async);
  else if (Is(Tk::Class)) Class(d, start);
  else Error();
  tmp.resize(d.first);
}

void Parser::Attach(const Deco& d, DeclId to) {
  if (d.start == kNone || !bodies) return;
  for (size_t i = d.first; i < tmp.size(); i++) E(tmp[i]).decl = to;
}

void Parser::Function(const Deco& deco, uint32_t start, bool async) {
  const uint32_t from = std::min(deco.start, start);
  const bool method = sc->kind == In::Class, local = sc->kind == In::Function;
  Next();
  DeclId d = kNone;
  uint32_t flags = deco.flags | (async ? F_Async : 0) | (local ? F_Local : 0) | (deco.other ? F_Record : 0);
  if (!sc->hidden) {
    if (!method && !local && Is(Tk::Name) && s[t.pos] != '_') flags |= F_Exported;
    d = NewDecl(!method ? DeclKind::Function : deco.property ? DeclKind::Property : DeclKind::Method, flags, from, sc->decl);
    Attach(deco, d);
    if (local) locals_.push_back(d);
  }
  if (Is(Tk::Name)) SetName(d, t.a, t.span()), Next();
  else Error();
  if (Is(Tk::LBra)) TypeParams(d);
  Scope f;
  f.kind = In::Function, f.decl = d, f.serial = ++serial_, f.names = outer_.size(), f.locals = locals_.size(), f.up = sc;
  f.hidden = !bodies;
  if (local) f.self = sc->self, f.cls = sc->cls, f.clsSerial = sc->clsSerial;
  const size_t mark = tmp.size();
  first_ = 0;
  if (Eat(Tk::LPar)) {
    Params(d, Tk::RPar, f);
    if (!Eat(Tk::RPar)) Error();
  } else {
    Error();
  }
  if (method) {
    f.self = deco.isStatic ? 0 : first_, f.cls = sc->decl, f.clsSerial = sc->hidden ? 0 : sc->serial;
    if (!f.self) f.clsSerial = 0;
  }
  if (Eat(Tk::Arrow)) {
    const TypeId r = Annotation();
    if (d != kNone) D(d).type = r;
  }
  if (!sc->hidden) keepTypes_ = u.types.size(), keepLists_ = u.lists.size();
  const size_t rets = rets_.size(), yields = yields_.size();
  sc = &f;
  const Span body = Suite();
  sc = f.up;
  if (d != kNone) {
    Decl& x = D(d);
    x.span.len = std::max(prevEnd, x.span.pos) - x.span.pos;
    if (body.len) x.body = body;
    if (doc_.len && doc_.pos == body.pos) x.doc = doc_;
    if (f.generator) x.flags |= F_Generator;
    const Span whole = x.span;
    for (size_t i = mark; i < tmp.size(); i++) D(tmp[i]).visible = whole;
    for (DeclId i = d + 1; i < u.decls.size() && u.decls[i].kind == DeclKind::TypeParam; i++) u.decls[i].visible = whole;
    tmp.resize(mark);
    if (bodies) {
      const auto& v = f.generator ? yields_ : rets_;
      tmp.insert(tmp.end(), v.begin() + (f.generator ? yields : rets), v.end());
      const List l = TakeE(mark);
      D(d).returns = l;
    }
  }
  tmp.resize(mark);
  rets_.resize(rets), yields_.resize(yields);
  CloseLocals(f, body);
  outer_.resize(f.names);
  left_ = false;
}

// Up to the closing bracket, or the ':' of a lambda. The declarations go onto tmp.
void Parser::Params(DeclId fn, Tk close, Scope& f) {
  uint16_t index = 0;
  while (!Is(close) && !LineEnd()) {
    const uint32_t at = t.pos;
    uint32_t flags = F_Local;
    if (Is(Tk::Slash)) {
      Next();
    } else {
      if (Is(Tk::Star)) flags |= F_Rest, Next();
      else if (Is(Tk::DStar)) flags |= F_Rest | F_Ref, Next();
      if (Is(Tk::Name)) {
        const Tok k = t;
        Next();
        if (k.a == f.self) f.self = 0;
        if (!index && !(flags & F_Rest)) first_ = k.a;
        const DeclId d = fn == kNone ? kNone : NewDecl(DeclKind::Param, flags, at, fn);
        if (d != kNone) {
          SetName(d, k.a, k.span());
          D(d).paramIndex = index;
          Know(f.serial, k.a, d);
          tmp.push_back(d);
        }
        index++;
        const size_t mark = tmp.size();
        if (close == Tk::RPar && Eat(Tk::Colon)) {
          const TypeId x = Annotation();
          if (d != kNone) D(d).type = x;
        }
        if (Eat(Tk::Set)) {
          const ExprId v = Test();
          if (d != kNone) {
            D(d).flags |= F_Optional;
            if (bodies) D(d).init = v;
          }
        }
        tmp.resize(mark);
        if (d != kNone) D(d).span.len = std::max(prevEnd, at) - at;
      } else if (Is(Tk::LPar)) {  // Python 2: def f((a, b))
        Error();
        Paren();
      } else if (!(flags & F_Rest) || !Is(Tk::Comma)) {
        Error();
      }
    }
    if (!More(close)) break;
  }
}

void Parser::TypeParams(DeclId d) {
  Next();
  uint16_t index = 0;
  if (Is(Tk::RBra)) Error();
  while (!Is(Tk::RBra) && !LineEnd()) {
    const uint32_t at = t.pos;
    uint32_t flags = F_Local;
    if (Is(Tk::Star)) flags |= F_Rest, Next();
    else if (Is(Tk::DStar)) flags |= F_Rest | F_Ref, Next();
    if (Is(Tk::Name)) {
      const DeclId x = d == kNone ? kNone : NewDecl(DeclKind::TypeParam, flags, at, d);
      SetName(x, t.a, t.span());
      Next();
      if (x != kNone) D(x).paramIndex = index++;
      if (Eat(Tk::Colon)) {
        const size_t mark = tmp.size();
        if (const TypeId b = Annotation()) tmp.push_back(b);
        const List l = Take(mark);
        if (x != kNone) D(x).bases = l;
      }
      if (Eat(Tk::Set)) {
        const TypeId v = Annotation();
        if (x != kNone) D(x).type = v;
      }
      if (x != kNone) D(x).span.len = std::max(prevEnd, at) - at, D(x).visible = D(x).span;
    } else {
      Error();
    }
    if (!More(Tk::RBra)) break;
  }
  if (!Eat(Tk::RBra)) Error();
}

void Parser::Class(const Deco& deco, uint32_t start) {
  const uint32_t from = std::min(deco.start, start);
  const bool local = sc->kind == In::Function;
  Next();
  DeclId d = kNone;
  if (!sc->hidden) {
    uint32_t flags = (deco.dataclass ? F_Record : 0) | (deco.flags & F_Sealed) | (local ? F_Local : 0);
    if (sc->kind == In::Module && Is(Tk::Name) && s[t.pos] != '_') flags |= F_Exported;
    d = NewDecl(DeclKind::Class, flags, from, sc->decl);
    Attach(deco, d);
    if (local) locals_.push_back(d);
  }
  if (Is(Tk::Name)) SetName(d, t.a, t.span()), Next();
  else Error();
  if (Is(Tk::LBra)) TypeParams(d);
  const size_t mark = tmp.size();
  if (Eat(Tk::LPar)) {
    if (!Is(Tk::RPar)) {
      do {
        const uint32_t at = t.pos;
        if (Is(Tk::Name) && NamedArgNext()) {
          const Tok k = t;
          Next(), Next();
          const ExprId v = Test();
          const ExprId e = Expr1(ExprKind::NamedArg, at, v, 0, Op::None, k.a);
          E(e).nameSpan = k.span();
          AddRef(k.span(), RefKind::Expr, e);
          continue;
        }
        const Lex was = Save();
        while (Is(Tk::Name)) {
          Next();
          if (!Is(Tk::Dot)) break;
          Next();
        }
        const bool type = t.pos != at && (Is(Tk::Comma) || Is(Tk::RPar) || Is(Tk::LBra) || Is(Tk::Colon) || LineEnd());
        const uint32_t errors = u.errors;
        Restore(was);
        u.errors = errors;
        TypeId b;
        if (type) {
          b = Annotation();
        } else {
          const ExprId e = StarTest();
          b = e ? EndT(NewType(TypeKind::Other, at)) : 0;
          if (d != kNone && bodies && e && !D(d).init) D(d).init = e;
        }
        if (b) tmp.push_back(b);
      } while (More(Tk::RPar));
    }
    if (!Eat(Tk::RPar)) Error();
  }
  const List bases = Take(mark);
  if (d != kNone) D(d).bases = bases;
  if (!sc->hidden) keepTypes_ = u.types.size(), keepLists_ = u.lists.size();
  Scope c;
  c.kind = In::Class, c.hidden = sc->hidden, c.decl = d, c.serial = ++serial_, c.names = outer_.size(), c.locals = locals_.size(), c.up = sc;
  sc = &c;
  const Span body = Suite();
  sc = c.up;
  if (d != kNone) {
    Decl& x = D(d);
    x.span.len = std::max(prevEnd, x.span.pos) - x.span.pos;
    if (body.len) x.body = body;
    if (doc_.len && doc_.pos == body.pos) x.doc = doc_;
    const Span whole = x.span;
    for (DeclId i = d + 1; i < u.decls.size() && u.decls[i].kind == DeclKind::TypeParam; i++) u.decls[i].visible = whole;
  }
  CloseLocals(c, body);
  left_ = false;
}

bool Parser::TypeAliasNext() {
  const Lex was = Save();
  Next();
  bool yes = false;
  if (Is(Tk::Name)) Next(), yes = Is(Tk::Set) || Is(Tk::LBra);
  Restore(was);
  return yes;
}

void Parser::TypeAlias() {
  const uint32_t start = t.pos;
  Next();
  const bool local = sc->kind == In::Function;
  const DeclId d = sc->hidden ? kNone : NewDecl(DeclKind::TypeAlias, local ? F_Local : sc->kind == In::Module && s[t.pos] != '_' ? F_Exported : 0, start, sc->decl);
  if (d != kNone && local) locals_.push_back(d);
  SetName(d, t.a, t.span());
  Next();
  if (Is(Tk::LBra)) TypeParams(d);
  if (!Eat(Tk::Set)) Error();
  const TypeId x = Annotation();
  if (d == kNone) return;
  D(d).type = x;
  D(d).span.len = std::max(prevEnd, start) - start;
  for (DeclId i = d + 1; i < u.decls.size() && u.decls[i].kind == DeclKind::TypeParam; i++) u.decls[i].visible = D(d).span;
}

// ---------------------------------------------------------------- imports
lang::Import* Parser::NewImport(ImportKind k, uint32_t start, Atom module, Span at) {
  if (sc->hidden) return nullptr;
  lang::Import& m = u.imports.emplace_back();
  m.kind = k, m.module = module, m.moduleSpan = at, m.span = {start, std::max(prevEnd, start) - start};
  if (FnScope()->kind == In::Function) m.flags |= I_Dynamic;
  if (dead_) m.flags |= I_Global;
  return &m;
}

void Parser::Import() {
  const uint32_t start = t.pos;
  Next();
  do {
    if (!Is(Tk::Name)) return Error();
    const size_t first = u.imports.size();
    string mod;
    for (;;) {
      mod += TextOf(t.span());
      const Tok k = t;
      Next();
      if (auto* m = NewImport(ImportKind::All, start, Intern(mod), k.span())) {
        AddRef(k.span(), RefKind::Import, (uint32_t)u.imports.size() - 1);
        if (u.imports.size() == first + 1) m->alias = k.a, m->aliasSpan = k.span();
      }
      if (!Eat(Tk::Dot)) break;
      if (!Is(Tk::Name)) {
        Error();
        break;
      }
      mod += '.';
    }
    if (Eat(Tk::As)) {
      if (Is(Tk::Name)) {
        const Tok k = t;
        Next();
        if (u.imports.size() > first) {
          u.imports[first].alias = 0, u.imports[first].aliasSpan = {};
          auto& m = u.imports.back();
          m.alias = k.a, m.aliasSpan = k.span();
          AddRef(k.span(), RefKind::Import, (uint32_t)u.imports.size() - 1);
        }
      } else {
        Error();
      }
    }
    for (size_t i = first; i < u.imports.size(); i++) u.imports[i].span.len = prevEnd - start;
  } while (Eat(Tk::Comma));
}

void Parser::From() {
  const uint32_t start = t.pos;
  Next();
  string mod;
  Span at{t.pos, 0};
  while (Is(Tk::Dot) || Is(Tk::Dots)) mod += TextOf(t.span()), at.len = t.end - at.pos, Next();
  const size_t first = u.imports.size();
  while (Is(Tk::Name)) {
    const Tok k = t;
    mod += TextOf(k.span());
    Next();
    at = k.span();
    if (NewImport(ImportKind::Side, start, Intern(mod), at)) AddRef(at, RefKind::Import, (uint32_t)u.imports.size() - 1);
    if (!Eat(Tk::Dot)) break;
    if (!Is(Tk::Name)) {
      Error();
      break;
    }
    mod += '.';
  }
  if (mod.empty()) Error();
  const Atom module = Intern(mod);
  if (!Eat(Tk::Import)) return Error();
  if (Is(Tk::Star)) {
    Next();
    NewImport(ImportKind::Namespace, start, module, at);
  } else {
    const bool paren = Eat(Tk::LPar);
    if (!Is(Tk::Name)) Error();
    while (Is(Tk::Name)) {
      const Tok k = t;
      Tok as = t;
      Next();
      if (Eat(Tk::As)) {
        if (Is(Tk::Name)) as = t, Next();
        else Error();
      }
      if (auto* m = NewImport(ImportKind::Named, start, module, at)) {
        m->name = k.a, m->nameSpan = k.span(), m->alias = as.a, m->aliasSpan = as.span();
        AddRef(k.span(), RefKind::Import, (uint32_t)u.imports.size() - 1);
        if (as.pos != k.pos) AddRef(as.span(), RefKind::Import, (uint32_t)u.imports.size() - 1);
      }
      if (paren ? !More(Tk::RPar) : !Eat(Tk::Comma)) break;
    }
    if (paren && !Eat(Tk::RPar)) Error();
  }
  for (size_t i = first; i < u.imports.size(); i++) u.imports[i].span.len = prevEnd - start;
}

// What is put into __all__.
void Parser::All(ExprId value, bool add) {
  if (!value || Deep()) return;
  const Expr x = E(value);
  auto unknown = [&](Atom module) {
    if (auto* m = NewImport(ImportKind::ExportName, x.span.pos, module, {})) m->flags |= I_Dynamic;
  };
  auto name = [&](ExprId e) {
    if (!e) return;
    const Expr l = E(e);
    if (l.kind != ExprKind::Literal || l.lit != Lit::String || l.span.len < 3) return unknown(0);
    const char q = s[l.span.pos];
    const std::string_view in = TextOf({l.span.pos + 1, l.span.len - 2});
    if ((q != '"' && q != '\'') || in.find(q) != in.npos || in.find('\\') != in.npos) return unknown(0);
    const Atom a = Intern(in);
    if (auto* m = NewImport(ImportKind::ExportName, l.span.pos, 0, {})) {
      m->span = m->nameSpan = m->aliasSpan = l.span;
      m->name = m->alias = a;
      AddRef(l.span, RefKind::Import, (uint32_t)u.imports.size() - 1);
    }
  };
  if ((x.kind == ExprKind::Array && !x.b) || x.kind == ExprKind::Tuple) {
    for (uint32_t i = 0; i < x.args.count; i++) name(EL(x.args, i));
  } else if (x.kind == ExprKind::Binary) {
    All(x.a, add), All(x.b, add);
  } else if (x.kind == ExprKind::Literal && add) {
    name(value);
  } else if (x.kind == ExprKind::Member && x.name && u.atoms[x.name] == "__all__") {
    unknown(Intern(TextOf(E(x.a).span)));
  } else if (x.kind == ExprKind::Call && x.args.count == 1 && E(x.a).kind == ExprKind::Name) {  // list(..), sorted(..)
    All(EL(x.args, 0), add);
  } else {
    unknown(0);
  }
}

}  // namespace lang::py
