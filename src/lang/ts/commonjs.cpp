// What JavaScript declares by calls and assignments: CommonJS modules, members of functions and prototypes, and the
// fields a constructor makes. Only where the shape of a statement leaves no doubt; everything else stays an expression.
#include "parser.h"

namespace lang::ts {

bool Parser::ValueEnds() const {
  return t.t == tSemi || t.t == tComma || t.t == tEof || t.t == tRBrace ||
         (t.nl && t.t != tLParen && t.t != tLBrack && t.t != tDot && t.t != tTpl && t.t != tTplHead && !Prec(t));
}

bool Parser::Require(ReqShape& r) {
  State sv = Save();
  bool ok = false, wrap = false;
  if (IsName() && t.kw != kRequire) {  // __importDefault(require("m")), tslib_1.__importStar(require("m"))
    Tok k = t;
    Next();
    if (t.t == tDot) Next(), k = t, Next();
    std::string_view w(s + k.pos, k.end - k.pos);
    if (k.t == tIdent && t.t == tLParen && (w.starts_with("__import") || w.starts_with("_interopRequire"))) wrap = true, Next();
  }
  if (Is(kRequire)) {
    Next();
    if (Eat(tLParen) && t.t == tStr) {
      r.module = t;
      Next();
      ok = Eat(tRParen) && (!wrap || Eat(tRParen));
      r.end = prevEnd;
      r.member.t = tEof;
      if (ok && t.t == tDot) {
        Next();
        r.member = t;
        ok = t.t == tIdent;
        Next();
        r.end = prevEnd;
      }
      ok = ok && ValueEnds();
    }
  }
  Restore(sv);
  return ok;
}

// const x = require("m"), const x = require("m").y, const { a, b: c } = require("m"): imports, no variables.
bool Parser::RequireDecl(Mods m) {
  State sv = Save();
  ReqShape r;
  auto import = [&](ImportKind k, const Name& name, const Name& alias) {
    Import& im = NewImport(k, I_Global, m.start);
    Atom mod = StrAtom(r.module);
    im.module = mod, im.moduleSpan = r.module.span();
    im.name = name.a, im.nameSpan = name.sp, im.alias = alias.a, im.aliasSpan = alias.sp;
    im.span = {m.start, r.end - m.start};
    uint32_t i = (uint32_t)u.imports.size() - 1;
    if (k == ImportKind::Named && name.sp.pos != alias.sp.pos && name.sp.pos < r.module.pos) Ref(name.sp, RefKind::Import, i);
    Ref(alias.sp, RefKind::Import, i);
  };
  if (IsName()) {
    Tok nm = t;
    Next();
    bool ok = Eat(tEq) && Require(r);
    Restore(sv);
    if (!ok) return false;
    pendingImport = (uint32_t)u.imports.size();
    if (r.member.t == tIdent) import(ImportKind::Named, TokName(r.member), TokName(nm));
    else import(ImportKind::All, {}, TokName(nm));
    Next(), Next();
    Assign();
    pendingImport = kNone;
    return true;
  }
  if (t.t != tLBrace) return false;
  Next();
  bool ok = true;
  while (ok && t.t != tRBrace) {
    ok = t.t == tIdent || t.t == tStr;
    Next();
    if (t.t == tColon) Next(), ok = ok && IsName(), Next();
    if (t.t != tRBrace && !Eat(tComma)) ok = false;
  }
  if (ok) Next(), ok = Eat(tEq) && Require(r) && r.member.t == tEof;
  Restore(sv);
  if (!ok) return false;
  pendingImport = (uint32_t)u.imports.size();
  Next();
  while (t.t != tRBrace) {
    Name a = MemberName(), b = a;
    if (Eat(tColon)) b = TokName(t), Next();
    if (a.a) import(ImportKind::Named, a, b);
    Eat(tComma);
  }
  if (pendingImport == u.imports.size()) pendingImport = kNone;
  Next(), Next();
  Assign();
  pendingImport = kNone;
  return true;
}

// Object.defineProperty(exports, "x", ..), and the "export *" helpers of compilers. Only notes what they declare: the
// statement itself is read as any other.
void Parser::ExportCall() {
  if (t.t != tIdent || t.reserved()) return;
  const char c = s[t.pos];
  if (c != 'O' && c != '_' && c != 't') return;
  State sv = Save();
  const uint32_t start = t.pos;
  Span doc = DocOf(t);
  auto word = [&](const Tok& k) { return std::string_view(s + k.pos, k.end - k.pos); };
  Tok a = t, b;
  Next();
  if (t.t == tDot) Next(), b = t, Next();
  if (t.t == tLParen) {
    Next();
    if (word(a) == "Object" && b.t == tIdent && word(b) == "defineProperty") {
      if (Is(kModule)) Next(), Next();
      if (IsExports(t)) {
        Next();
        if (Eat(tComma) && t.t == tStr) {
          Atom nm = StrAtom(t);
          if (nm && u.atoms[nm] != "__esModule" && assigned.insert((uint64_t)kNone << 32 | nm).second) {
            DeclId d = NewDecl(DeclKind::Variable, F_Exported | F_Implicit, start);
            SetName(d, StrName(t));
            D(d).doc = doc;
            To(D(d).span, t.end);
          }
        }
      }
    } else if (word(b.t == tIdent ? b : a) == "__exportStar" || word(a) == "__export") {
      ReqShape r;
      if (Is(kRequire)) {
        Next();
        if (Eat(tLParen) && t.t == tStr) {
          Import& im = NewImport(ImportKind::Reexport, I_Global, start);
          To(im.span, t.end);
          Restore(sv);
          pendingImport = (uint32_t)u.imports.size() - 1;
          return;
        }
      }
    }
  }
  Restore(sv);
}

// The current name is the whole value.
bool Parser::NameOnly() {
  State sv = Save();
  Next();
  bool ok = ValueEnds();
  Restore(sv);
  return ok;
}

// ---------------------------------------------------------------- the function around a module
// At the start of a statement: is it a call of a function that is there to hold a module?
//   (function () { .. exports.x = .. })()          and with "!", an arrow function, ".call(this)"
//   (function (exports) { .. })(exports)           or (typeof exports .. ? exports : ..)
//   (function (root, factory) { .. factory(exports) .. module.exports = factory() .. })(this, function (exports) { .. })
// Its body is then read as the module itself (WrapperBody): what it declares is at the top of the file.
// Only one such function is looked for at a time, and its text looked over once.
void Parser::FindWrapper() {
  if (wrapped || (t.t != tLParen && t.t != tBang && t.t != tPlus && t.t != tMinus && t.t != tTilde && !Is(kVoid)) || Deep()) return;
  if (hasExports < 0) hasExports = std::string_view(s, n).find("exports") != std::string_view::npos;
  if (!hasExports) return;
  struct Fn {
    uint32_t pos = kNone, body = 0, end = 0;
    std::vector<Span> params;
  };
  const State sv = Save();
  auto text = [&](Span x) { return std::string_view(s + x.pos, x.len); };
  auto read = [&](Fn& f) {  // a function with plain parameters and a block
    f.pos = t.pos;
    const bool arrow = !Is(kFunction);
    if (arrow && !(t.t == tLParen ? ParenArrow() : IsName() && ArrowAhead())) return false;
    if (!arrow) {
      Next();
      if (IsName()) Next();
    }
    if (t.t == tLParen) {
      Next();
      while (IsName()) {
        f.params.push_back(t.span());
        Next();
        if (!Eat(tComma)) break;
      }
      if (!Eat(tRParen)) return false;
    } else if (arrow) {
      f.params.push_back(t.span());
      Next();
    }
    if (arrow && !Eat(tArrow)) return false;
    f.body = t.pos;
    if (t.t != tLBrace || !Skip(false)) return false;
    f.end = prevEnd;
    return true;
  };
  auto find = [&]() -> bool {
    while (t.t == tBang || t.t == tPlus || t.t == tMinus || t.t == tTilde || Is(kVoid)) Next();
    const bool paren = Eat(tLParen);
    Fn f, g;
    if ((!paren && !Is(kFunction)) || !read(f)) return false;
    if (paren) Eat(tRParen);
    size_t first = 0;  // the argument for the first parameter
    if (Eat(tDot)) {
      if (std::string_view(s + t.pos, t.end - t.pos) != "call") return false;
      Next();
      first = 1;
    }
    if (!Eat(tLParen)) return false;
    Span exports;
    size_t gi = 0;
    for (size_t i = 0; t.t != tRParen && t.t != tEof; i++) {
      State a = Save();
      const bool own = t.t == tLParen && !ParenArrow() && (Peek().kw == kFunction || Peek().t == tLParen);  // in its own ( )
      if (own) Next();
      if (g.pos == kNone && i >= first && read(g) && (!own || Eat(tRParen)) && (t.t == tComma || t.t == tRParen)) {
        gi = i - first;
      } else {
        g = g.end && g.pos < a.t.pos ? g : Fn();
        Restore(a);
        uint32_t from = t.pos;
        bool type = false;
        while (t.t != tComma && t.t != tRParen && t.t != tEof) {
          if (t.t == tLParen || t.t == tLBrace || t.t == tLBrack) {
            if (!Skip(false)) return false;
          } else {
            bool ty = Is(kTypeof);
            Next();
            if (ty && Is(kExports)) type = true;
          }
        }
        std::string_view v = text({from, prevEnd > from ? prevEnd - from : 0});
        if ((type || v == "exports" || v == "module.exports") && i >= first && i - first < f.params.size()) exports = f.params[i - first];
      }
      if (!Eat(tComma)) break;
    }
    if (t.t != tRParen) return false;
    if (g.pos != kNone) {  // what does the first function do with the second one?
      if (gi >= f.params.size()) return false;
      const std::string_view name = text(f.params[gi]);
      p = f.body, Lex();
      Tok k1, k2;
      Span param;
      bool returns = false;
      for (int left = 1000; left-- && t.t != tEof && t.pos < f.end;) {
        if (t.t == tIdent && k1.t != tDot && std::string_view(s + t.pos, t.end - t.pos) == name) {
          const bool set = k1.t == tEq && k2.kw == kExports;
          Next();
          k2 = k1, k1 = t;
          if (!Eat(tLParen)) continue;
          returns = returns || set;
          for (size_t i = 0; t.t != tRParen && t.t != tEof && left--; ) {
            if (t.t == tComma) i++;
            else if (t.t == tLParen || t.t == tLBrace || t.t == tLBrack) {
              if (!Skip(false, 500)) return false;
              continue;
            } else if (Is(kExports) && !param.len && i < g.params.size() && (Peek().t == tComma || Peek().t == tRParen)) {
              param = g.params[i];
            }
            Next();
          }
          continue;
        }
        k2 = k1, k1 = t;
        Next();
      }
      if (!param.len && !returns) return false;
      wrapFn = g.pos, nextExports = param, nextReturns = returns;
      return true;
    }
    if (!exports.len) {  // does it assign to the module's exports, and not to those of modules inside of it?
      std::string_view b(s + f.body, f.end - f.body);
      bool sets = false;
      for (size_t q = 0; (q = b.find("exports", q)) != b.npos;) {
        size_t e = q + 7, a = q;
        const bool whole = q >= 7 && b.substr(q - 7, 7) == "module.";
        if (whole) a -= 7;
        q = e;
        if ((a && (IdChar(b[a - 1]) || b[a - 1] == '.' || b[a - 1] == '"' || b[a - 1] == '\'')) || (e < b.size() && IdChar(b[e]))) continue;
        if (a > 4 && b.substr(a - 4, 4) == "var ") return false;
        auto blank = [&] { while (e < b.size() && (b[e] == ' ' || b[e] == '\n' || b[e] == '\r')) e++; };
        blank();
        if (e < b.size() && b[e] == ')') {
          e++, blank();
          if (e < b.size() && b[e] == '{' && !whole) {  // function (require, module, exports) {
            const size_t from = a > 300 ? a - 300 : 0;
            const std::string_view l = b.substr(from, a - from);
            const size_t o = l.rfind('(');
            if (o != l.npos && l.substr(o > 40 ? o - 40 : 0, std::min<size_t>(o, 40)).find("function") != l.npos) return false;
          }
          continue;
        }
        if (e < b.size() && b[e] == '.') {
          e++;
          while (e < b.size() && IdChar(b[e])) e++;
          blank();
        } else if (!whole) {
          continue;
        }
        if (e + 1 < b.size() && b[e] == '=' && b[e + 1] != '=') sets = true;
      }
      if (!sets) return false;
    }
    wrapFn = f.pos, nextExports = exports, nextReturns = false;
    return true;
  };
  if (!find()) wrapFn = kNone;
  Restore(sv);
}

// At the '{' of the function FindWrapper found.
void Parser::WrapperBody() {
  const int q = quiet, h = hide;
  quiet = hide = 0;
  wrapFn = kNone, wrapped = true, wrapExports = nextExports, wrapReturns = nextReturns;
  st.fn = st.block = 0, st.owner = kNone, st.thisFields = false;
  Next();
  Statements();
  Expect(tRBrace);
  wrapped = wrapReturns = false, wrapExports = {};
  quiet = q, hide = h;
}

// module.exports = v, exports.x = v, Foo.prototype.x = v, Foo.x = v at module level.
bool Parser::AssignDecl(ExprId& out) {
  if (t.reserved() || Deep()) return false;
  enum { fWhole, fExport, fProto, fStatic, fPlain } form;
  State sv = Save();
  const uint32_t pos = t.pos;
  Span doc = DocOf(t);
  Tok nm[4];
  int c = 0;
  while (t.t == tIdent && c < 4) {
    nm[c++] = t;
    Next();
    if (t.t != tDot || c == 4) break;
    Next();
  }
  bool ok = t.t == tEq;
  Restore(sv);
  if (!ok) return false;
  Tok name = nm[c - 1];
  if (nm[0].kw == kModule && c >= 2 && nm[1].kw == kExports && c <= 3) form = c == 2 ? fWhole : fExport;
  else if (c == 2 && exportsName && IdentAtom(nm[0]) == exportsName) form = fExport;
  else if (IsExports(nm[0]) && c <= 2) form = c == 1 ? fPlain : fExport;
  else if (c == 3 && nm[1].kw == kPrototype) form = fProto;
  else if (c == 2) form = fStatic;
  else return false;

  DeclId target = kNone;
  if (form == fProto || form == fStatic) {
    DeclId d = NewTopLevel(IdentAtom(nm[0]));
    if (d == kNone) return false;
    DeclKind k = u.decls[d].kind;
    if (k == DeclKind::Function || k == DeclKind::Class) target = d;
    else if (auto v = values.find(d); v != values.end())
      target = u.decls[v->second].kind == DeclKind::Function ? d : v->second;
    if (target == kNone) return false;
  }

  ExprId l = Postfix(Primary(), pos, true);
  const size_t ref = u.refs.size();  // the last one is the name's
  Next();                            // =
  bool declare = form != fPlain;
  if (form == fExport) {
    // exports.a = exports.b = void 0: only makes room for the names
    State s2 = Save();
    for (int left = 2000; left-- && (t.t == tIdent || t.t == tDot || t.t == tEq) && !Is(kVoid);) Next();
    if (Is(kVoid)) declare = false;
    Restore(s2);
    if (s[name.pos] == '_' && std::string_view(s + name.pos, name.end - name.pos) == "__esModule") declare = false;
  }
  if (form == fWhole && IsExports(t) && Peek().t == tEq) {  // module.exports = exports = v
    State s2 = Save();
    Next(), Next();
    const bool plain = IsName() && t.kw != kUndefined && NameOnly();
    const Tok k = t;
    Restore(s2);
    if (plain && assigned.insert((uint64_t)kNone << 32).second) {
      const Atom a = IdentAtom(k), b = Intern("export=");
      Import& im = NewImport(ImportKind::ExportName, 0, pos);
      im.name = a, im.nameSpan = k.span(), im.alias = b;
      To(im.span, k.end);
    }
  }
  Name nn = form == fWhole ? Name() : TokName(name);
  if (declare && !assigned.insert((uint64_t)target << 32 | (form == fWhole ? 0 : nn.a)).second) declare = false;
  if (!declare) {
    ExprId v = 0;
    if (!(t.t == tIdent && AssignDecl(v))) v = Assign();
    out = NewExpr(ExprKind::Assign, pos);
    E(out).a = l, E(out).b = v;
    EndE(out);
    return true;
  }
  const uint32_t exp = form == fWhole || u.atoms[nn.a] == "default" ? F_Exported | F_DefaultExport : F_Exported;
  ExprId v = 0;
  auto own = [&](uint32_t id, RefKind k) {  // the name belongs to the declaration, not to the expression
    if (bodies && ref && form != fWhole && u.refs[ref - 1].span.pos == name.pos) u.refs[ref - 1].kind = k, u.refs[ref - 1].id = id;
  };
  ReqShape r;
  if ((form == fWhole || form == fExport) && Require(r)) {
    const uint32_t i = (uint32_t)u.imports.size();
    Import& im = NewImport(ImportKind::Reexport, I_Global, pos);
    To(im.span, r.end);
    if (r.member.t == tIdent) {
      Atom a = IdentAtom(r.member);
      u.imports[i].name = a, u.imports[i].nameSpan = r.member.span();
    }
    if (form == fExport) {
      u.imports[i].alias = nn.a, u.imports[i].aliasSpan = nn.sp;
      own(i, RefKind::Import);
    }
    pendingImport = i;
    if (form == fExport) {
      v = Assign();
      declare = false;
    } else if (r.member.t == tIdent) {
      Atom a = Intern("export=");
      u.imports[i].alias = a;
    }
  } else if (form == fExport && IsName() && t.kw != kUndefined && NameOnly()) {  // exports.x = y: as "export { y as x }"
    const uint32_t i = (uint32_t)u.imports.size();
    Import& im = NewImport(ImportKind::ExportName, 0, pos);
    Atom a = IdentAtom(t);
    im.name = a, im.nameSpan = t.span(), im.alias = nn.a, im.aliasSpan = nn.sp;
    To(im.span, t.end);
    own(i, RefKind::Import);
    v = Assign();
    declare = false;
  } else if ((form == fWhole || form == fExport) && Is(kClass)) {
    const uint32_t cls = t.pos;
    uint32_t block = st.block;
    st.block = 0;
    DeclId d = ClassDecl({pos, exp, doc}, kNone, false);
    st.block = block;
    if (form == fExport && d != kNone) {
      if (!u.decls[d].name) {
        SetName(d, nn, false);
        own(d, RefKind::Decl);
      } else if (u.decls[d].name != nn.a) {
        Import& im = NewImport(ImportKind::ExportName, 0, pos);
        im.name = u.decls[d].name, im.nameSpan = u.decls[d].nameSpan, im.alias = nn.a, im.aliasSpan = nn.sp;
        To(im.span, prevEnd);
      }
    } else if (d != kNone) {
      const Atom w = Intern("export=");
      if (!u.decls[d].name) {
        D(d).name = w, D(d).nameSpan = {pos, 0};
      } else {
        Import& im = NewImport(ImportKind::ExportName, 0, pos);
        im.name = u.decls[d].name, im.nameSpan = u.decls[d].nameSpan, im.alias = w;
        To(im.span, prevEnd);
      }
    }
    const ExprId c = NewExpr(ExprKind::Object, cls);
    E(c).decl = d;
    EndE(c);
    out = NewExpr(ExprKind::Assign, pos);
    E(out).a = l, E(out).b = c;
    EndE(out);
    return true;
  }
  if (declare) {
    DeclId own0 = st.owner;
    st.owner = target;
    bool obj = target != kNone && u.decls[target].kind == DeclKind::Object;
    DeclId d = target == kNone ? NewDecl(DeclKind::Variable, exp | F_Implicit, pos)
                               : NewDecl(obj ? DeclKind::Property : DeclKind::Field, form == fStatic && !obj ? F_Static : 0, pos);
    if (form != fWhole) {
      SetName(d, nn, false), own(d, RefKind::Decl);
    } else if (d != kNone) {
      const Atom w = Intern("export=");
      D(d).name = w, D(d).nameSpan = {pos, 0};
    }
    D(d).doc = doc;
    st.owner = d == kNone ? own0 : d;
    if (doc.len) {
      TypeId ty = DocTypeOf(doc);
      D(d).type = ty;
    }
    if (form == fWhole && IsName()) {
      Tok k = t;
      State s2 = Save();
      Next();
      if (ValueEnds()) {
        Import& im = NewImport(ImportKind::ExportName, 0, pos);
        Atom a = IdentAtom(k), b = Intern("export=");
        im.name = a, im.nameSpan = k.span(), im.alias = b;
        To(im.span, k.end);
      }
      Restore(s2);
    }
    st.owner = own0;
    if (!(t.t == tIdent && AssignDecl(v))) {
      exportsObj = form == fWhole && t.t == tLBrace;
      v = Init(d, doc);
      exportsObj = false;
    }
    D(d).init = v;
    EndD(d);
  }
  pendingImport = kNone;
  out = NewExpr(ExprKind::Assign, pos);
  E(out).a = l, E(out).b = v;
  EndE(out);
  return true;
}

// ---------------------------------------------------------------- this.x = v
// At "this": when "this.x =" stands here, that is noted as a field. Skip does the same.
bool Parser::ThisTarget() {
  const State sv = Save();
  ThisF f{0, {}, {t.pos, 0}, DocOf(t), 0, kNone};
  bool ok = false;
  Next();
  if (t.t == tDot) {
    Next();
    const Tok nm = t;
    Next();
    if (t.t == tEq && (nm.t == tIdent || nm.t == tPrivate) && !SelfAssign(t.end, nm.span())) {
      f.a = IdentAtom(nm), f.name = nm.span(), f.all.len = nm.end - f.all.pos;
      thisF.push_back(f);
      ok = true;
    }
  }
  Restore(sv);
  return ok;
}

// At the '=' behind `left`, which starts at pos: the place in thisF of the field it makes (kNone: it makes none).
uint32_t Parser::ThisField(size_t mark, uint32_t pos, ExprId left) {
  if (mark >= thisF.size() || t.t != tEq || thisF[mark].all.pos != pos || prevEnd != thisF[mark].name.end()) return kNone;
  if (bodies && left && !u.refs.empty() && u.refs.back().span.pos == thisF[mark].name.pos) thisF[mark].ref = (uint32_t)u.refs.size() - 1;
  return (uint32_t)mark;
}

// The fields assigned in the methods of a class, for the names it does not declare itself.
void Parser::AddThisFields(size_t mark, DeclId owner) {
  if (thisF.size() == mark) return;
  if (owner != kNone && !quiet) {
    std::unordered_set<Atom> have;
    for (size_t i = owner + 1; i < u.decls.size(); i++)
      if (u.decls[i].parent == owner && !(u.decls[i].flags & F_Static) && (u.decls[i].kind == DeclKind::Field || u.decls[i].kind == DeclKind::Property || u.decls[i].kind == DeclKind::Method)) have.insert(u.decls[i].name);
    DeclId own = st.owner;
    st.owner = owner;
    for (size_t i = mark; i < thisF.size(); i++) {
      const ThisF f = thisF[i];
      if (!have.insert(f.a).second) continue;
      DeclId d = NewDecl(DeclKind::Field, F_Implicit | (s[f.name.pos] == '#' ? F_Private : 0), f.all.pos);
      SetName(d, {f.a, f.name}, false);
      D(d).span = f.all, D(d).doc = f.doc, D(d).init = f.init;
      if (bodies && f.ref < u.refs.size() && u.refs[f.ref].span.pos == f.name.pos) u.refs[f.ref].kind = RefKind::Decl, u.refs[f.ref].id = d;
      if (f.doc.len) {
        st.owner = d;
        TypeId ty = DocTypeOf(f.doc);
        D(d).type = ty;
        st.owner = owner;
      }
    }
    st.owner = own;
  }
  thisF.resize(mark);
}

}  // namespace lang::ts
