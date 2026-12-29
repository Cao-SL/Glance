// The Rust front end (stable Rust up to edition 2024): a hand-written lexer (lexer.*) and recursive descent parser
// (parser.h, types.cpp, exprs.cpp; the items are here). One file at a time, no macro is expanded.
//
// How it works. The text becomes one array of tokens; brackets are paired and identifiers interned on the way. A stub (no
// ParseOptions::bodies) reads the items and jumps over function bodies and initializers.
//
// Choices (flags.h has the flags that mean something of their own here):
//  - mod is a Namespace; mod x; has no body (F_NoBody), and its #[path] as a Literal `type`. struct and union are Struct,
//    trait is Interface with the supertraits as `bases`, a variant an EnumMember. Fields of S(A, B) are Fields "0", "1"
//    without a name token (F_Implicit).
//  - impl is a Namespace with F_Implicit | F_Partial, named like the head of the type it is for, without a name token:
//    the path of a method in it reads Type::method. `type` is the type, `bases` the trait (F_TraitImpl) and where-clauses.
//  - Where-clauses about a parameter are among its `bases` with the bounds written at it. The others are Other types
//    (what it is about, bounds...) at the end of the `bases` of the item. The derives of a type are its `bases` too.
//  - const and static are Variables, in a trait or impl Fields. An associated type is a TypeAlias, its bounds are `bases`.
//    A function of a trait or impl is a Method, F_Static without self; self is a Param of that name.
//  - macro_rules! m and macro m are Macros, #[macro_export] makes one F_Exported. #[proc_macro_derive(M)] is a Macro M.
//  - pub: F_Exported; pub(crate) and the like: F_Internal; else F_Private.
//  - A block that has items or use declarations is a Namespace with F_Implicit | F_Local, their parent.
//  - use: an import for each name. `type` is the path as a type expression, `alias` the name it gets; Namespace is a::*,
//    Named a::b, Reexport either of them with pub, Default is extern crate. In a block: I_Dynamic.
//  - cfg_if! { if #[cfg(..)] { items } } and cfg_select! are read as what they hold, and so are the statics in thread_local! and lazy_static!, and name! { .. } when all of it can be read as items. Any other
//    macro that is called where items stand (not in a trait or a block) is an import of the kind Side whose `type` is the
//    path of the macro; moduleSpan is its name, span the whole call. I_Restricted: what it holds was read as items. The
//    resolver works out what such a call makes (expand.h). include!("a.rs") is Side without a type.
//  - Types: a::b<C, Item = D> is Qualified (Named for Item = D); ::a is Qualified over the Prim "::"; <T as Tr>::X is
//    Qualified over Index(T, Tr); Fn(A) -> B is Fn<(A), Output = B>; dyn A + B and impl A + B are Intersections with
//    that name; ?Sized is Nullable; [T; N] is an Array with the length as name, [T] one without; &mut T a Ref named
//    "mut". Lifetimes are in no list; with bodies each is a Name type of its own.
//  - Expressions: a::b is Member (kPath). A method call is a Call of a Member. *a is Element, &a Unary. A block is a
//    Unary without op over its last expression, or a Tuple. S { a: b } is New with NamedArgs. match is a Switch. x!(..)
//    is a Call (kMacro) with what could be read of its arguments; when they are not expressions the names in there are
//    kLoose.
//  - Patterns: every name bound is a Local whose `init` says which part of the value it is: Member (kBind) of a Cast
//    (kBind) for Some(x), Member "0" of a tuple ("-1" counted from the end). A name that starts with a capital letter is
//    a constant or variant, not a binding.
#include "parser.h"

namespace lang::rust {

// The token array of the last file of this thread, kept when it is small.
static constexpr size_t kKeepTokens = 1 << 20;
static thread_local std::vector<Token> t_toks;

Parser::Parser(std::string_view text, const ParseOptions& opt, Unit& u)
    : text_(text), u_(u), bodies_(opt.bodies), cancel_(opt.cancel), in_(u, text.size() / 64) {
  lexed_.toks.swap(t_toks);
}

Parser::~Parser() {
  if (lexed_.toks.capacity() * sizeof(Token) > kKeepTokens || lexed_.toks.capacity() < t_toks.capacity()) return;
  t_toks.swap(lexed_.toks);
}

bool Parser::Run() {
  u_.bodies = bodies_;
  if (!Lex(text_, u_, in_, cancel_, lexed_)) return false;
  u_.errors = lexed_.errors;
#ifdef GL_RUST_STATS
  g_nerr = 0;
#endif
  toks_ = lexed_.toks.data();
  end_ = limit_ = lexed_.count;
  if (bodies_) {
    u_.refs.reserve(lexed_.idents);
    u_.exprs.reserve(end_ / 3 + 16), u_.types.reserve(end_ / 16 + 16), u_.decls.reserve(end_ / 24 + 16);
  } else {
    u_.types.reserve(end_ / 20 + 16), u_.decls.reserve(end_ / 40 + 16);
  }
  InnerAttrs();
  ParseItems(end_, In::Mod);
  if (cancelled_) return false;
  std::sort(u_.idents.begin(), u_.idents.end());
  if (bodies_) {
    auto before = [](const Ref& a, const Ref& b) { return a.span.pos < b.span.pos; };
    if (!std::is_sorted(u_.refs.begin(), u_.refs.end(), before)) std::stable_sort(u_.refs.begin(), u_.refs.end(), before);
    size_t w = 0;
    for (size_t r = 0; r < u_.refs.size(); r++)
      if (!w || u_.refs[r].span.pos >= u_.refs[w - 1].span.end()) u_.refs[w++] = u_.refs[r];
    u_.refs.resize(w);
  }
  return true;
}

DeclId Parser::NewDecl(DeclKind k, uint32_t flags, Atom name, Span nameSpan, uint32_t start) {
  const DeclId id = (DeclId)u_.decls.size();
  Decl& d = u_.decls.emplace_back();
  d.kind = k, d.flags = flags | (local_ ? (uint32_t)F_Local : 0u), d.parent = parent_;
  d.name = name, d.nameSpan = nameSpan;
  d.span.pos = start;
  d.span.len = nameSpan.len ? nameSpan.end() - std::min(start, nameSpan.end()) : 0;
  AddRef(RefKind::Decl, nameSpan, id);
  return id;
}

Span Parser::DocAt(uint32_t tok) const {
  if (tok >= end_ || !(toks_[tok].flags & TF_Doc)) return {};
  const uint32_t pos = toks_[tok].pos;
  auto it = std::lower_bound(lexed_.docs.begin(), lexed_.docs.end(), pos, [](const Doc& d, uint32_t p) { return d.tokPos < p; });
  return it != lexed_.docs.end() && it->tokPos == pos ? it->span : Span{};
}

uint32_t Parser::Find(uint8_t a, uint8_t b, uint8_t c) const {
  for (uint32_t i = i_; i < limit_;) {
    const uint8_t k = toks_[i].kind;
    if (k == a || k == b || k == c) return i;
    i = Opens(k) ? Behind(i) : i + 1;
  }
  return limit_;
}

// ---------------------------------------------------------------- attributes
static Tri Not(Tri t) { return t == Tri::Maybe ? t : t == Tri::Yes ? Tri::No : Tri::Yes; }
static Tri And(Tri a, Tri b) { return std::min(a, b); }

Tri EvalCfg(std::string_view text, const std::vector<Token>& toks, uint32_t& i, uint32_t end, const std::function<Tri(std::string_view)>* feature) {
  auto str = [&](const Token& t) { return text.substr(t.pos, t.len); };
  struct Level {
    uint8_t op;  // 'a', 'o', 'n'
    Tri v;
    uint32_t end;
  };
  std::vector<Level> open;
  Tri last = Tri::Maybe;
  auto put = [&](Tri v) {
    if (open.empty()) last = v;
    else if (open.back().op == 'a') open.back().v = std::min(open.back().v, v);
    else if (open.back().op == 'o') open.back().v = std::max(open.back().v, v);
    else open.back().v = Not(v);
  };
  while (i < end) {
    while (!open.empty() && i >= open.back().end) {
      const Tri v = open.back().v;
      open.pop_back(), i++, put(v);
    }
    if (i >= end) break;
    if (open.empty() && toks[i].kind == T_Comma) break;  // cfg_attr(this, ..)
    if (toks[i].kind != T_Ident) {
      i++;
      continue;
    }
    const std::string_view n = str(toks[i]);
    if (i + 1 < end && toks[i + 1].kind == T_LParen && (n == "all" || n == "any" || n == "not")) {
      open.push_back({(uint8_t)(n == "any" ? 'o' : n[0]), n == "all" ? Tri::Yes : n == "any" ? Tri::No : Tri::Maybe, std::min(end, toks[i + 1].aux)});
      i += 2;
      continue;
    }
    if (i + 2 < end && toks[i + 1].kind == T_Eq && toks[i + 2].kind == T_String) {
      std::string_view v = str(toks[i + 2]);
      v = v.size() > 1 ? v.substr(1, v.size() - 2) : v;
      i += 3;
      Tri r = Tri::Maybe;
      if (n == "feature") r = feature ? (*feature)(v) : Tri::Maybe;
      else if (n == "target_os" || n == "target_family") r = v == "windows" ? Tri::Yes : Tri::No;
      else if (n == "target_arch") r = v == "x86_64" ? Tri::Yes : Tri::No;
      else if (n == "target_env") r = v == "msvc" ? Tri::Yes : Tri::No;
      else if (n == "target_vendor") r = v == "pc" ? Tri::Yes : Tri::No;
      else if (n == "target_pointer_width") r = v == "64" ? Tri::Yes : Tri::No;
      else if (n == "target_endian") r = v == "little" ? Tri::Yes : Tri::No;
      else if (n == "target_abi" || n == "target_thread_local") r = Tri::No;
      else if (n == "target_has_atomic" || n == "target_has_atomic_load_store") r = v == "128" ? Tri::No : Tri::Yes;
      else if (n == "target_feature") r = v == "sse2" || v == "sse" || v == "fxsr" ? Tri::Yes : v == "crt-static" ? Tri::No : Tri::Maybe;
      else if (n == "panic") r = v == "unwind" ? Tri::Yes : Tri::No;
      put(r);
      continue;
    }
    Tri r = Tri::Maybe;
    if (n == "windows" || n == "debug_assertions" || n == "true" || n == "target_thread_local" || n == "target_has_atomic" || n == "overflow_checks") r = Tri::Yes;
    else if (n == "unix" || n == "false" || n == "miri" || n == "loom" || n == "docsrs" || n == "doc" || n == "doctest" || n == "bootstrap" || n == "kani" ||
             n == "fuzzing" || n == "doc_cfg" || n == "clippy" || n == "rustfmt")
      r = Tri::No;
    else if (feature) r = (*feature)("cfg " + string(n));
    i++, put(r);
  }
  while (!open.empty()) {
    const Tri v = open.back().v;
    open.pop_back(), put(v);
  }
  return last;
}

void Parser::ReadAttr(Attrs& a, uint32_t i, uint32_t end) {
  if (i >= end || toks_[i].kind != T_Ident) return;
  if (toks_[i].kw == K_unsafe && i + 1 < end && toks_[i + 1].kind == T_LParen) return ReadAttr(a, i + 2, std::min(end, toks_[i + 1].aux));
  const std::string_view n = Text(toks_[i]);
  const bool args = i + 1 < end && toks_[i + 1].kind == T_LParen;
  const uint32_t from = i + 2, to = args ? std::min(end, toks_[i + 1].aux) : 0;
  if (n == "cfg" && args) {
    uint32_t k = from;
    a.cfg = And(a.cfg, EvalCfg(text_, lexed_.toks, k, to, nullptr));
  } else if (n == "cfg_attr" && args) {
    uint32_t k = from;
    if (EvalCfg(text_, lexed_.toks, k, to, nullptr) == Tri::No) return;
    while (k < to && toks_[k].kind == T_Comma) {
      const uint32_t b = ++k;
      while (k < to && toks_[k].kind != T_Comma) k = Opens(toks_[k].kind) ? std::max(k + 1, toks_[k].aux + 1) : k + 1;
      ReadAttr(a, b, std::min(k, to));
    }
  } else if ((n == "derive" || n == "derive_const") && args) {
    const uint32_t keep = i_, limit = limit_;
    i_ = from, limit_ = to;
    while (i_ < limit_) {
      if (!NameAt(i_) && !Is(T_ColonColon) && !Kw(K_crate) && !Kw(K_self) && !Kw(K_super)) {
        i_++;
        continue;
      }
      if (const TypeId t = ParsePath()) a.derives.push_back(t);
    }
    i_ = keep, limit_ = limit;
  } else if (n == "macro_export") {
    a.macroExport = true;
  } else if (n == "pin" && !args) {
    a.pin = true;
  } else if (n == "macro_use") {
    a.macroUse = true;
  } else if (n == "path" && i + 2 < end && toks_[i + 1].kind == T_Eq && toks_[i + 2].kind == T_String) {
    std::string_view v = Text(toks_[i + 2]);
    const size_t q = v.find('"'), z = v.rfind('"');
    if (q != v.npos && z > q) a.path = in_.Str(v.substr(q + 1, z - q - 1));
  } else if (n == "proc_macro" || n == "proc_macro_attribute") {
    a.procMacro = true;
  } else if (n == "proc_macro_derive" && args && NameAt(from)) {
    const DeclId d = NewDecl(DeclKind::Macro, F_Exported | F_ByPath, NameOf(toks_[from]), SpanOf(toks_[from]), toks_[from].pos);
    D(d).doc = a.doc;
  } else if (bodies_ && !toks_[i].kw) {
    // an attribute that is a macro: #[tokio::main]
    static constexpr std::string_view kOwn[] = {"allow",       "automatically_derived", "cold",     "deny",     "deprecated", "doc",    "expect",
                                                "export_name", "feature",  "forbid",   "global_allocator", "ignore", "inline",   "link",       "link_name",
                                                "link_section", "must_use", "no_mangle", "non_exhaustive", "no_std", "repr", "should_panic", "stable", "target_feature",
                                                "test", "track_caller", "unstable", "used", "warn", "bench", "naked"};
    if (std::find(std::begin(kOwn), std::end(kOwn), n) != std::end(kOwn) || n.starts_with("rustc")) return;
    const uint32_t keep = i_, limit = limit_;
    i_ = i, limit_ = end;
    ParsePath(true);
    i_ = keep, limit_ = limit;
  }
}

void Parser::ParseAttrs(Attrs& a) {
  a.start = Pos(), a.doc = DocAt(i_);
  while (Is(T_Pound) && (IsAt(i_ + 1, T_LBracket) || (IsAt(i_ + 1, T_Bang) && IsAt(i_ + 2, T_LBracket)))) {
    const uint32_t open = i_ + (IsAt(i_ + 1, T_Bang) ? 2 : 1);
    ReadAttr(a, open + 1, Close(open));
    i_ = Behind(open);
    if (!a.doc.len) a.doc = DocAt(i_);
  }
}

void Parser::InnerAttrs() {
  while (Is(T_Pound) && IsAt(i_ + 1, T_Bang) && IsAt(i_ + 2, T_LBracket)) i_ = Behind(i_ + 2);
}

Parser::Vis Parser::ParseVis() {
  Vis v;
  if (!Kw(K_pub)) return v;
  v.flags = F_Exported, i_++;
  if (Is(T_LParen) && (KwAt(i_ + 1, K_crate) || KwAt(i_ + 1, K_self) || KwAt(i_ + 1, K_super) || KwAt(i_ + 1, K_in)) &&
      (KwAt(i_ + 1, K_in) || IsAt(i_ + 2, T_RParen))) {
    v.flags = KwAt(i_ + 1, K_self) ? F_Private : F_Internal, v.restricted = true;
    const uint32_t z = Behind(i_);
    if (KwAt(i_ + 1, K_in)) {
      const uint32_t limit = limit_;
      limit_ = Close(i_), i_ += 2;
      ParsePath();
      limit_ = limit;
    }
    i_ = z;
  }
  return v;
}

// What every item gets at its end.
void Parser::Finish(DeclId d, const Attrs& a, const Vis& v, In in) {
  EndDecl(d);
  Decl& x = D(d);
  if (a.start < x.span.pos) x.span.len += x.span.pos - a.start, x.span.pos = a.start;
  if (a.doc.len) x.doc = a.doc;
  x.flags |= in == In::Trait || in == In::TraitImpl ? (uint32_t)F_Exported : v.flags;
  const Tri cfg = And(region_, a.cfg);
  x.flags |= cfg == Tri::No ? F_Off : cfg == Tri::Maybe ? F_Cfg : 0;
  if (in == In::Block) x.visible = blockSpan_;
}

// ---------------------------------------------------------------- items
void Parser::ParseItems(uint32_t end, In in) {
  const uint32_t limit = limit_;
  limit_ = std::min(end, limit);
  while (i_ < limit_ && !Stop()) {
    if (Accept(T_Semi)) continue;
    const uint32_t at = i_;
    if (!ParseItem(in)) SkipOne();
    if (i_ == at) SkipOne();
  }
  limit_ = limit;
  if (!cancelled_) i_ = std::max(i_, std::min(end, limit));
}

bool Parser::ItemAhead() const {
  uint32_t i = i_;
  if (i >= limit_ || toks_[i].kind != T_Ident) return false;
  auto opener = [&](uint32_t k) { return KwAt(k, K_fn) || KwAt(k, K_unsafe) || KwAt(k, K_extern) || KwAt(k, K_async); };
  switch (toks_[i].kw) {
    case K_fn: case K_struct: case K_enum: case K_trait: case K_mod: case K_use: case K_type: case K_pub: return true;
    case K_impl: return true;
    case K_extern: return true;
    case K_static: return !(IsAt(i + 1, T_Bar) || IsAt(i + 1, T_OrOr) || KwAt(i + 1, K_move) || KwAt(i + 1, K_async));
    case K_const:
      return opener(i + 1) || KwAt(i + 1, K_trait) || KwAt(i + 1, K_impl) || ((NameAt(i + 1) || KwAt(i + 1, K__)) && IsAt(i + 2, T_Colon));
    case K_unsafe: return KwAt(i + 1, K_fn) || KwAt(i + 1, K_impl) || KwAt(i + 1, K_trait) || KwAt(i + 1, K_extern) || KwAt(i + 1, K_auto);
    case K_async: return KwAt(i + 1, K_fn) || (KwAt(i + 1, K_unsafe) && KwAt(i + 2, K_fn));
    case K_union: return NameAt(i + 1) && (IsAt(i + 2, T_LBrace) || IsAt(i + 2, T_Lt));
    case K_auto: return KwAt(i + 1, K_trait);
    case K_macro_rules: return IsAt(i + 1, T_Bang) && NameAt(i + 2);
    case K_macro: return NameAt(i + 1) && (IsAt(i + 2, T_LParen) || IsAt(i + 2, T_LBrace));
    default:
      while (IsAt(i, T_Ident) && IsAt(i + 1, T_ColonColon)) i += 2;
      return IsAt(i, T_Ident) && IsAt(i + 1, T_Bang) && Text(toks_[i]) == "thread_local" && Opens(Kind(i + 2));
  }
}

bool Parser::ParseItem(In in) {
  Deeper deeper(depth_);
  if (depth_ > kDeep) return false;
  Attrs a;
  ParseAttrs(a);
  if (i_ >= limit_) return true;
  const uint32_t start = Pos();
  const Vis v = ParseVis();
  uint32_t flags = 0;
  for (;;) {  // the words in front of fn, impl, trait
    if (Kw(K_default) && toks_[i_ + 1].kind == T_Ident && !IsAt(i_ + 1, T_Bang)) i_++;
    else if ((Kw(K_unsafe) || Kw(K_safe)) && IsAt(i_ + 1, T_Ident)) i_++;
    else if (Kw(K_async) && IsAt(i_ + 1, T_Ident)) flags |= F_Async, i_++;
    else if (Kw(K_const) && (KwAt(i_ + 1, K_fn) || KwAt(i_ + 1, K_unsafe) || KwAt(i_ + 1, K_async) || KwAt(i_ + 1, K_extern) || KwAt(i_ + 1, K_trait) ||
                             KwAt(i_ + 1, K_safe) || KwAt(i_ + 1, K_impl) || KwAt(i_ + 1, K_auto)))
      flags |= F_Const, i_++;
    else if (Kw(K_extern) && IsAt(i_ + 1, T_String) && (KwAt(i_ + 2, K_fn))) i_ += 2;
    else if (Kw(K_extern) && KwAt(i_ + 1, K_fn)) i_++;
    else if (Kw(K_auto) && KwAt(i_ + 1, K_trait)) i_++;
    else if (NameAt(i_) && KwAt(i_ + 1, K_fn) && (Text(toks_[i_]) == "gen" || Text(toks_[i_]) == "final")) i_++;
    else if (Kw(K_impl) && v.flags != F_Private && IsAt(i_ + 1, T_LParen)) i_ = Behind(i_ + 1);  // pub impl(self) trait
    else break;
  }
  if (i_ >= limit_ || (toks_[i_].kind != T_Ident && !Is(T_ColonColon))) return false;
  switch (toks_[i_].kw) {
    case K_use: ParseUse(a, v, start); return true;
    case K_mod: ParseMod(a, v, start, in); return true;
    case K_fn: ParseFn(a, v, start, in, flags); return true;
    case K_struct: ParseStruct(a, v, start, in); return true;
    case K_enum: ParseEnum(a, v, start, in); return true;
    case K_trait: ParseTrait(a, v, start, in); return true;
    case K_impl: ParseImpl(a, start, in); return true;
    case K_type: ParseTypeAlias(a, v, start, in); return true;
    case K_const: case K_static: ParseConst(a, v, start, in); return true;
    case K_union:
      if (!NameAt(i_ + 1)) break;
      ParseStruct(a, v, start, in);
      return true;
    case K_extern: {
      if (KwAt(i_ + 1, K_crate)) return ParseExternCrate(a, v, start), true;
      i_++;
      Accept(T_String);
      if (!Is(T_LBrace)) return false;
      const uint32_t z = Behind(i_), c = Close(i_);
      const Tri region = region_;
      region_ = And(region_, a.cfg);
      i_++;
      InnerAttrs();
      ParseItems(c, In::Extern);
      region_ = region, i_ = z;
      return true;
    }
    case K_macro_rules:
      if (!IsAt(i_ + 1, T_Bang) || !NameAt(i_ + 2)) break;
      ParseMacroRules(a, v, start, in);
      return true;
    case K_macro:
      if (!NameAt(i_ + 1)) break;
      ParseMacroRules(a, v, start, in);
      return true;
    case K_crate: case K_self: case K_super: break;
    default:
      if (toks_[i_].kw && toks_[i_].kw < K_LastReserved) return false;
  }
  // name!(..);
  uint32_t k = i_;
  if (IsAt(k, T_ColonColon)) k++;
  while (IsAt(k, T_Ident) && IsAt(k + 1, T_ColonColon)) k += 2;
  if (!IsAt(k, T_Ident) || !IsAt(k + 1, T_Bang)) return false;
  ItemMacro(a, in);
  return true;
}

void Parser::ItemMacro(const Attrs& a, In in) {
  const uint32_t start = Pos();
  const Tri region = region_;
  region_ = And(region_, a.cfg);
  ExprId e = 0;
  if (bodies_) {
    e = PathExpr(NoStruct | NoMacro);
  } else {
    while (!Is(T_Bang) && i_ < limit_) i_++;
  }
  const uint32_t bang = i_++;
  if (NameAt(i_) && Opens(Kind(i_ + 1))) i_++;  // name! ident { }
  if (Opens(Kind(i_))) {
    const bool brace = Is(T_LBrace);
    const uint32_t z = Behind(i_), call = in == In::Trait || in == In::Block ? kNone : Called(start, bang, z);
    if (in == In::Mod && Text(toks_[bang - 1]) == "include" && Is(T_LParen) && IsAt(i_ + 1, T_String) && Close(i_) <= i_ + 3) Include(a, start, i_ + 1);
    else if (!CfgIf(bang, in, true) && !Statics(bang, in) && brace && Wrapped(in) && call != kNone) u_.imports[call].flags |= I_Restricted;
    i_ = z;
    if (!brace && !Accept(T_Semi) && i_ < limit_) Error();
  } else {
    Error();
  }
  region_ = region;
  if (e) {
    const ExprId c = NewExpr(ExprKind::Call, start);
    E(c).a = e, E(c).op = kMacro;
    EndExpr(c);
  }
}

// The call of a macro where items stand: what it makes is worked out when somebody asks (expand.h).
uint32_t Parser::Called(uint32_t start, uint32_t bang, uint32_t end) {
  const std::string_view n = Text(toks_[bang - 1]);
  if (local_ || n == "include" || n == "cfg_if" || n == "cfg_select" || n.ends_with("thread_local") || n == "lazy_static" || n == "compile_error" || n == "global_asm") return kNone;
  const uint32_t keep = i_, limit = limit_, id = (uint32_t)u_.imports.size();
  const bool bodies = bodies_;
  for (i_ = bang; i_ && toks_[i_ - 1].pos >= start;) i_--;
  bodies_ = false, limit_ = bang;
  Import m;
  m.type = ParsePath(true);
  bodies_ = bodies, limit_ = limit, i_ = keep;
  if (!m.type) return kNone;
  m.kind = ImportKind::Side;
  m.moduleSpan = SpanOf(toks_[bang - 1]);
  m.span = {start, toks_[end - 1].end() - start};
  AddImport({}, {}, m);
  return id;
}

// cfg_if! { if #[cfg(a)] { .. } else { .. } } and cfg_select! { a => { .. } _ => { .. } }: as what they hold.
bool Parser::CfgIf(uint32_t bang, In in, bool items) {
  const std::string_view n = bang ? Text(toks_[bang - 1]) : std::string_view();
  const bool select = n == "cfg_select";
  if (!select && n != "cfg_if") return false;
  const uint32_t limit = limit_, open = i_;
  const Tri region = region_;
  limit_ = Close(open), i_ = open + 1;
  Tri rest = Tri::Yes;
  auto part = [&](Tri c) {
    region_ = And(region, And(rest, c));
    rest = And(rest, Not(c));
    if (!Is(T_LBrace)) return;
    const uint32_t z = Behind(i_), close = Close(i_);
    if (items) i_++, ParseItems(close, in);
    else Block();
    i_ = z;
  };
  while (i_ < limit_ && !Stop()) {
    Tri c = Tri::Yes;
    if (select) {
      const uint32_t arrow = Find(T_FatArrow);
      if (!KwAt(i_, K__)) {
        uint32_t k = i_;
        c = EvalCfg(text_, lexed_.toks, k, arrow, nullptr);
      }
      i_ = arrow + 1;
      if (!Is(T_LBrace)) {
        i_ = Find(T_Comma);
        Accept(T_Comma);
        rest = And(rest, Not(c));
        continue;
      }
      part(c);
      Accept(T_Comma);
      continue;
    }
    AcceptKw(K_else);
    if (AcceptKw(K_if) && Is(T_Pound) && IsAt(i_ + 1, T_LBracket)) {
      uint32_t k = i_ + 4;
      c = EvalCfg(text_, lexed_.toks, k, std::max(k, Close(i_ + 1) - 1), nullptr);
      i_ = Behind(i_ + 1);
    }
    if (!Is(T_LBrace)) {
      i_++;
      continue;
    }
    part(c);
  }
  region_ = region, limit_ = limit, i_ = Behind(open);
  return true;
}

// thread_local! { static A: T = x; } and lazy_static! { static ref A: T = x; }
bool Parser::Statics(uint32_t bang, In in) {
  const std::string_view n = Text(toks_[bang - 1]);
  if (!n.ends_with("thread_local") && n != "lazy_static") return false;
  const uint32_t keyed = keyed_;
  const bool statics = statics_;
  keyed_ = n[0] == 'l' ? 0 : F_Keyed, statics_ = true;
  const uint32_t close = Close(i_);
  i_++;
  ParseItems(close, in);
  keyed_ = keyed, statics_ = statics;
  return true;
}

// include!("more.rs"): what is in the file belongs to this module.
void Parser::Include(const Attrs& a, uint32_t start, uint32_t tok) {
  const std::string_view v = Text(toks_[tok]);
  const size_t q = v.find('"'), z = v.rfind('"');
  if (q == v.npos || z <= q + 1 || local_) return;
  Import m;
  m.kind = ImportKind::Side;
  m.module = in_.Str(v.substr(q + 1, z - q - 1));
  m.moduleSpan = {toks_[tok].pos + (uint32_t)q + 1, (uint32_t)(z - q - 1)};
  m.span = {start, toks_[tok].end() + 1 - start};
  Attrs b = a;
  b.cfg = Tri::Yes;  // (region_ has it)
  AddImport(b, {}, m);
}

// cfg_net! { mod a; }, pin_project! { struct S { .. } }: when all of it are items, they are taken for what comes out.
bool Parser::Wrapped(In in) {
  const uint32_t open = i_, close = Close(open);
  if (close <= open + 1) return false;
  const Sizes was = Now();
  const Tri region = region_;
  const DeclId parent = parent_;
  Deeper deeper(depth_, 3);
  if (depth_ > kDeep) return false;
  i_ = open + 1;
  Attrs a;
  const uint32_t limit = limit_;
  limit_ = close;
  ParseAttrs(a);
  const bool ok = ItemAhead() || (NameAt(i_) && (IsAt(i_ + 1, T_Bang) || IsAt(i_ + 1, T_ColonColon))) || Kw(K_pub);
  limit_ = limit;
  Back(was);
  if (!ok) return false;
  // Whether it is so is decided without the bodies: both modes must have the same declarations.
  const bool bodies = bodies_;
  auto read = [&] {
    i_ = open + 1;
    ParseItems(close, in);
    region_ = region, parent_ = parent;
  };
  bodies_ = false;
  read();
  bodies_ = bodies;
  if (cancelled_) return false;
  if (u_.errors != was.errors) return Back(was), false;
  if (!bodies) return true;
  Back(was);
  read();
  u_.errors = was.errors, lastError_ = was.last;
#ifdef GL_RUST_STATS
  g_nerr = std::min(g_nerr, was.errors);
#endif
  return true;
}

// ---- use
void Parser::AddImport(const Attrs& a, const Vis& v, Import m) {
  const Tri cfg = And(region_, a.cfg);
  m.flags |= cfg == Tri::No ? I_Off : cfg == Tri::Maybe ? I_Cfg : 0;
  if (local_) m.flags |= I_Dynamic;
  if (v.flags != F_Private && m.kind != ImportKind::Default) {
    m.kind = ImportKind::Reexport;
    if (v.restricted) m.flags |= I_Restricted;
  }
  for (DeclId p = parent_; p != kNone; p = D(p).parent)
    if (D(p).kind == DeclKind::Namespace) {
      m.scope = p;
      break;
    }
  const uint32_t id = (uint32_t)u_.imports.size();
  if (m.nameSpan.len) AddRef(RefKind::Import, m.nameSpan, id);
  if (m.aliasSpan.len && m.aliasSpan.pos != m.nameSpan.pos) AddRef(RefKind::Import, m.aliasSpan, id);
  u_.imports.push_back(m);
}

void Parser::ParseUse(const Attrs& a, const Vis& v, uint32_t start) {
  i_++;
  const uint32_t limit = limit_;
  const size_t first = u_.imports.size();
  limit_ = Find(T_Semi);
  UseTree(a, v, start, 0, i_);
  if (i_ < limit_) Error(), i_ = limit_;
  limit_ = limit;
  if (!Accept(T_Semi)) Error();
  for (size_t k = first; k < u_.imports.size(); k++) u_.imports[k].span.len = PrevEnd() - u_.imports[k].span.pos;
}

void Parser::UseTree(const Attrs& a, const Vis& v, uint32_t start, TypeId prefix, uint32_t prefixTok) {
  if (++depth_ > 60) {
    Error(), i_ = Find(T_Comma), depth_--;
    return;
  }
  Import m;
  m.span.pos = start;
  auto module = [&](TypeId t) {  // the path as text
    string s;
    for (int n = 0; t && n < 64; n++, t = Ty(t).a) {
      const Type& x = Ty(t);
      if (x.kind == TypeKind::Prim) s = "::" + s;
      else s = s.empty() ? u_.atoms[x.name] : u_.atoms[x.name] + "::" + s;
    }
    return in_.Str(s);
  };
  if (Is(T_ColonColon)) {
    if (!prefix) prefix = NewType(TypeKind::Prim, Pos(), in_.Str("::"));
    i_++;
  }
  for (;;) {
    if (Is(T_LBrace)) {
      const uint32_t close = Close(i_), z = Behind(i_), limit = limit_;
      limit_ = close, i_++;
      while (i_ < limit_ && !Stop()) {
        const uint32_t at = i_;
        UseTree(a, v, start, prefix, kNone);
        if (i_ < limit_ && !Accept(T_Comma)) {
          if (i_ == at) SkipOne();
          else Error();
        }
      }
      limit_ = limit, i_ = z;
      break;
    }
    if (Is(T_Star)) {
      i_++;
      m.type = prefix, m.kind = ImportKind::Namespace;
      m.module = module(prefix);
      if (prefix && prefixTok != kNone && i_ > prefixTok + 2) m.moduleSpan = {toks_[prefixTok].pos, toks_[i_ - 3].end() - toks_[prefixTok].pos};
      if (!prefix) {
        Error();
        break;
      }
      AddImport(a, v, m);
      break;
    }
    if (!Is(T_Ident)) {
      Error();
      break;
    }
    const uint32_t tok = i_;
    if (IsAt(i_ + 1, T_ColonColon)) {
      prefix = NameType(tok, prefix, prefixTok == kNone ? toks_[tok].pos : toks_[prefixTok].pos);
      i_ += 2;
      continue;
    }
    // the name itself
    i_++;
    m.kind = ImportKind::Named;
    m.name = NameOf(toks_[tok]), m.nameSpan = SpanOf(toks_[tok]);
    m.alias = m.name, m.aliasSpan = m.nameSpan;
    if (toks_[tok].kw == K_self && prefix) {
      m.type = prefix, m.module = module(prefix);
      m.alias = Ty(prefix).kind == TypeKind::Prim ? 0 : Ty(prefix).name, m.aliasSpan = {};
    } else {
      m.module = module(prefix);
      m.type = NewType(prefix ? TypeKind::Qualified : TypeKind::Name, toks_[tok].pos, m.name, m.nameSpan);
      Ty(m.type).a = prefix;
      EndType(m.type);
      if (prefix && prefixTok != kNone && tok > prefixTok + 1) m.moduleSpan = {toks_[prefixTok].pos, toks_[tok - 2].end() - toks_[prefixTok].pos};
    }
    if (AcceptKw(K_as)) {
      if (Is(T_Ident)) m.aliasSpan = SpanOf(toks_[i_]), m.alias = NameOf(toks_[i_]), i_++;
      else Error();
      if (KwAt(i_ - 1, K__)) m.aliasSpan = {};  // (_: nothing gets a name, a trait's methods can be used)
    }
    AddImport(a, v, m);
    break;
  }
  depth_--;
}

void Parser::ParseExternCrate(const Attrs& a, const Vis& v, uint32_t start) {
  i_ += 2;
  Import m;
  m.kind = ImportKind::Default, m.span.pos = start;
  if (!Is(T_Ident)) return Error();
  m.name = m.module = m.alias = NameOf(toks_[i_]), m.nameSpan = m.aliasSpan = SpanOf(toks_[i_]), i_++;
  if (AcceptKw(K_as) && Is(T_Ident)) {
    m.alias = NameOf(toks_[i_]), m.aliasSpan = SpanOf(toks_[i_]), i_++;
    if (KwAt(i_ - 1, K__)) m.aliasSpan = {};
  }
  Expect(T_Semi);
  m.span.len = PrevEnd() - start;
  if (a.macroUse) m.flags |= I_Restricted;
  AddImport(a, v, m);
}

// ---- mod
void Parser::ParseMod(const Attrs& a, const Vis& v, uint32_t start, In in) {
  i_++;
  if (!NameAt(i_)) return Error();
  const DeclId d = NewDecl(DeclKind::Namespace, a.macroUse ? F_MacroUse : 0, NameOf(toks_[i_]), SpanOf(toks_[i_]), start);
  i_++;
  if (a.path) {
    const TypeId t = NewType(TypeKind::Literal, start, a.path);
    D(d).type = t;
  }
  if (Is(T_LBrace)) {
    const uint32_t open = i_, z = Behind(i_), c = Close(i_);
    const uint32_t from = toks_[open].pos;
    D(d).body = GroupSpan(i_);
    i_++;
    const uint32_t pos = Pos();
    auto it = std::lower_bound(lexed_.inner.begin(), lexed_.inner.end(), pos, [](const Doc& x, uint32_t p) { return x.tokPos < p; });
    if (it != lexed_.inner.end() && it->tokPos == pos && it->span.pos > from) D(d).doc = it->span;
    InnerAttrs();
    const DeclId parent = parent_;
    parent_ = d;
    if (++depth_ < 100) ParseItems(c, In::Mod);
    else Error();
    depth_--;
    parent_ = parent, i_ = z;
  } else {
    D(d).flags |= F_NoBody;
    Expect(T_Semi);
  }
  Finish(d, a, v, in);
}

// ---- generics
void Parser::ParseGenerics(DeclId owner, Bounds& b) {
  if (!Is(T_Lt)) return;
  const DeclId parent = parent_;
  parent_ = owner;
  i_++;
  uint16_t types = 0, lifetimes = 0;
  while (i_ < limit_ && !Is(T_Gt)) {
    const uint32_t at = i_, start = Pos();
    while (Is(T_Pound) && IsAt(i_ + 1, T_LBracket)) i_ = Behind(i_ + 1);
    if (Is(T_Lifetime)) {
      const DeclId p = NewDecl(DeclKind::TypeParam, F_Local | F_Lifetime, toks_[i_].aux, SpanOf(toks_[i_]), start);
      D(p).paramIndex = lifetimes++, i_++;
      if (Accept(T_Colon))
        while (Is(T_Lifetime) || Is(T_Plus)) {
          if (Is(T_Lifetime)) Lifetime();
          else i_++;
        }
    } else if (Kw(K_const) && NameAt(i_ + 1)) {
      i_++;
      const DeclId p = NewDecl(DeclKind::TypeParam, F_Local | F_Const, NameOf(toks_[i_]), SpanOf(toks_[i_]), start);
      D(p).paramIndex = types++, i_++;
      if (Expect(T_Colon)) {
        const TypeId t = ParseType();
        D(p).type = t;
      }
      if (Accept(T_Eq)) {
        std::vector<uint32_t> none;
        ConstArg(none);
        D(p).flags |= F_Optional;
      }
      EndDecl(p);
      b.params.push_back({p, {}});
    } else if (NameAt(i_)) {
      const DeclId p = NewDecl(DeclKind::TypeParam, F_Local, NameOf(toks_[i_]), SpanOf(toks_[i_]), start);
      D(p).paramIndex = types++, i_++;
      b.params.push_back({p, {}});
      if (Accept(T_Colon)) ParseBounds(b.params.back().second);
      if (Accept(T_Eq)) {
        const TypeId t = ParseType();
        D(p).type = t, D(p).flags |= F_Optional;
      }
      EndDecl(p);
    }
    if (!Accept(T_Comma) && !Is(T_Gt)) {
      Error();
      if (Is(T_LBrace) || Is(T_Semi) || Is(T_RBrace)) break;
      if (i_ == at) SkipOne();
    }
  }
  Accept(T_Gt);
  parent_ = parent;
}

void Parser::ParseWhere(Bounds& b) {
  if (!AcceptKw(K_where)) return;
  while (i_ < limit_ && !Is(T_LBrace) && !Is(T_Semi) && !Is(T_Eq)) {
    const uint32_t at = i_;
    if (Is(T_Lifetime)) {
      Lifetime();
      Expect(T_Colon);
      while (Is(T_Lifetime) || Is(T_Plus)) {
        if (Is(T_Lifetime)) Lifetime();
        else i_++;
      }
    } else {
      Generic();
      const uint32_t start = Pos();
      const TypeId t = ParseType(false);
      std::vector<TypeId> v;
      if (Expect(T_Colon)) ParseBounds(v);
      if (t && !v.empty()) {
        std::vector<TypeId>* to = nullptr;
        if (Ty(t).kind == TypeKind::Name && !Ty(t).args.count)
          for (auto& [p, list] : b.params)
            if (D(p).name == Ty(t).name) to = &list;
        if (to) {
          to->insert(to->end(), v.begin(), v.end());
        } else {
          v.insert(v.begin(), t);
          const TypeId o = NewType(TypeKind::Other, start);
          const List l = AddList(v);
          Ty(o).args = l, EndType(o);
          b.others.push_back(o);
        }
      }
    }
    if (!Accept(T_Comma) && !Is(T_LBrace) && !Is(T_Semi) && !Is(T_Eq) && i_ < limit_) {
      Error();
      if (i_ == at) SkipOne();
    }
  }
}

void Parser::EndBounds(DeclId owner, Bounds& b, std::vector<TypeId> first) {
  for (auto& [p, v] : b.params)
    if (!v.empty()) {
      const List l = AddList(v);
      D(p).bases = l;
    }
  first.insert(first.end(), b.others.begin(), b.others.end());
  if (!first.empty()) {
    const List l = AddList(first);
    D(owner).bases = l;
  }
  const uint32_t from = D(owner).span.pos, to = std::max(PrevEnd(), from + 1);
  for (DeclId k = owner + 1; k < u_.decls.size(); k++)
    if (D(k).parent == owner && D(k).kind == DeclKind::TypeParam) D(k).visible = {from, to - from};
}

// ---- functions
void Parser::ParseFn(const Attrs& a, const Vis& v, uint32_t start, In in, uint32_t flags) {
  i_++;
  if (!NameAt(i_)) return Error();
  const bool method = in == In::Trait || in == In::Impl || in == In::TraitImpl;
  if (method) flags |= F_Static;
  if (in == In::TraitImpl) flags |= F_TraitImpl;
  if (a.procMacro) flags |= F_ProcMacro;
  const DeclId d = NewDecl(method ? DeclKind::Method : DeclKind::Function, flags, NameOf(toks_[i_]), SpanOf(toks_[i_]), start);
  i_++;
  Bounds b;
  ParseGenerics(d, b);
  std::vector<DeclId> patterns;
  if (Is(T_LParen)) {
    const uint32_t z = Behind(i_), c = Close(i_);
    i_++;
    ParseParams(d, c, patterns);
    i_ = z;
  } else {
    Error();
  }
  if (Accept(T_Arrow)) {
    const TypeId t = ParseType();
    D(d).type = t;
  }
  ParseWhere(b);
  if (Is(T_LBrace)) {
    if (in == In::Trait) D(d).flags |= F_Virtual;
    const uint32_t open = i_, z = Behind(i_);
    D(d).body = GroupSpan(i_);
    if (bodies_) FnBody(d, open, patterns);
    i_ = z;
  } else {
    D(d).flags |= F_NoBody | (in == In::Trait ? (uint32_t)F_Abstract : 0u);
    if (!Accept(T_Semi)) Error();
  }
  EndBounds(d, b);
  Finish(d, a, v, in);
  const Span body = D(d).body.len ? D(d).body : D(d).span;
  for (DeclId k = d + 1; k < u_.decls.size(); k++) {
    if (D(k).kind == DeclKind::Param && D(k).parent == d) D(k).visible = body;
    else if (D(k).kind != DeclKind::TypeParam) break;
  }
}

void Parser::ParseParams(DeclId fn, uint32_t end, std::vector<DeclId>& patterns) {
  const uint32_t limit = limit_;
  const DeclId parent = parent_;
  limit_ = std::min(end, limit), parent_ = fn;
  uint16_t index = 0;
  while (i_ < limit_ && !Stop()) {
    const uint32_t at = i_;
    while (Is(T_Pound) && IsAt(i_ + 1, T_LBracket)) i_ = Behind(i_ + 1);
    const uint32_t start = Pos();
    if (Is(T_DotDotEq)) {  // C's ...
      i_++;
      if (!Accept(T_Comma) && i_ < limit_) Error();
      continue;
    }
    // self, &self, &'a mut self, mut self: T
    uint32_t k = i_;
    const bool ref = IsAt(k, T_Amp);
    if (ref) k++;
    if (ref && IsAt(k, T_Lifetime)) k++;
    const bool mut = KwAt(k, K_mut);
    if (mut) k++;
    if (!index && KwAt(k, K_self) && !IsAt(k + 1, T_ColonColon)) {
      if (ref && IsAt(i_ + 1, T_Lifetime)) i_++, Lifetime();
      i_ = k;
      const DeclId p = NewDecl(DeclKind::Param, F_Local, in_.Str("self"), SpanOf(toks_[k]), start);
      i_++;
      TypeId t = 0;
      if (Accept(T_Colon)) {
        t = ParseType();
      } else {
        t = NewType(TypeKind::Name, start, in_.Str("Self"));
        Ty(t).span = SpanOf(toks_[k]);
        if (ref) {
          const TypeId r = NewType(TypeKind::Ref, start, mut ? in_.Str("mut") : 0);
          Ty(r).a = t, t = EndType(r);
          D(fn).flags |= mut ? F_SelfMut : F_SelfRef;
        }
      }
      D(p).type = t;
      D(fn).flags &= ~(uint32_t)F_Static;
      EndDecl(p);
      index++;
    } else {
      const uint32_t colon = Find(T_Colon, T_Comma);
      if (!IsAt(colon, T_Colon)) {  // the type alone
        const DeclId p = NewDecl(DeclKind::Param, F_Local, 0, {}, start);
        D(p).paramIndex = index++;
        const TypeId t = ParseType();
        D(p).type = t;
        EndDecl(p);
      } else {
        k = i_ + (Kw(K_mut) ? 1 : 0);
        const bool simple = colon == k + 1 && (NameAt(k));
        const DeclId p = simple ? NewDecl(DeclKind::Param, F_Local, NameOf(toks_[k]), SpanOf(toks_[k]), start) : NewDecl(DeclKind::Param, F_Local, 0, {}, start);
        D(p).paramIndex = index++;
        if (!simple && !(colon == i_ + 1 && Kw(K__))) patterns.push_back(p), patterns.push_back(i_);
        i_ = colon + 1;
        if (Is(T_DotDotEq)) {
          i_++;
        } else {
          const TypeId t = ParseType();
          D(p).type = t;
        }
        EndDecl(p);
      }
    }
    if (!Accept(T_Comma) && i_ < limit_) {
      Error();
      i_ = std::max(Find(T_Comma), at + 1);
      Accept(T_Comma);
    }
  }
  limit_ = limit, parent_ = parent;
}

// ---- struct, enum
void Parser::ParseFields(DeclId owner, uint32_t open) {
  const bool tuple = toks_[open].kind == T_LParen;
  const uint32_t limit = limit_, z = Behind(open);
  const DeclId parent = parent_;
  limit_ = Close(open), parent_ = owner, i_ = open + 1;
  uint32_t index = 0;
  while (i_ < limit_ && !Stop()) {
    const uint32_t at = i_;
    Attrs a;
    ParseAttrs(a);
    if (i_ >= limit_) break;
    const uint32_t start = Pos();
    Vis v = ParseVis();
    if (D(owner).kind == DeclKind::EnumMember) v.flags = F_Exported;
    if (tuple) {
      const DeclId f = NewDecl(DeclKind::Field, F_Implicit, in_.Str(std::to_string(index++)), {}, start);
      const TypeId t = ParseType();
      D(f).type = t;
      if (a.pin) D(f).flags |= F_Pin;
      Finish(f, a, v, In::Mod);
    } else if (NameAt(i_) && IsAt(i_ + 1, T_Colon)) {
      const DeclId f = NewDecl(DeclKind::Field, 0, NameOf(toks_[i_]), SpanOf(toks_[i_]), start);
      i_ += 2;
      const TypeId t = ParseType();
      D(f).type = t;
      if (a.pin) D(f).flags |= F_Pin;
      if (Accept(T_Eq)) Initializer(f);  // (default values of fields)
      Finish(f, a, v, In::Mod);
    }
    if (!Accept(T_Comma) && i_ < limit_) {
      Error();
      i_ = std::max(Find(T_Comma), at + 1);
      Accept(T_Comma);
    }
  }
  limit_ = limit, parent_ = parent, i_ = z;
}

void Parser::ParseStruct(const Attrs& a, const Vis& v, uint32_t start, In in) {
  const bool isUnion = Kw(K_union);
  i_++;
  if (!NameAt(i_)) return Error();
  const DeclId d = NewDecl(DeclKind::Struct, isUnion ? F_Union : 0, NameOf(toks_[i_]), SpanOf(toks_[i_]), start);
  i_++;
  Bounds b;
  ParseGenerics(d, b);
  ParseWhere(b);
  auto body = [&] {
    D(d).body = GroupSpan(i_);
    ParseFields(d, i_);
  };
  if (Is(T_LBrace)) {
    body();
  } else {
    D(d).flags |= F_Value;
    if (Is(T_LParen)) body();
    ParseWhere(b);
    Expect(T_Semi);
  }
  EndBounds(d, b, a.derives);
  Finish(d, a, v, in);
}

void Parser::ParseEnum(const Attrs& a, const Vis& v, uint32_t start, In in) {
  i_++;
  if (!NameAt(i_)) return Error();
  const DeclId d = NewDecl(DeclKind::Enum, 0, NameOf(toks_[i_]), SpanOf(toks_[i_]), start);
  i_++;
  Bounds b;
  ParseGenerics(d, b);
  ParseWhere(b);
  if (Is(T_LBrace)) {
    const uint32_t c = Close(i_), z = Behind(i_), limit = limit_;
    D(d).body = GroupSpan(i_);
    const DeclId parent = parent_;
    parent_ = d, limit_ = c, i_++;
    while (i_ < limit_ && !Stop()) {
      const uint32_t at = i_;
      Attrs x;
      ParseAttrs(x);
      if (i_ >= limit_) break;
      const uint32_t s = Pos();
      ParseVis();
      if (NameAt(i_)) {
        const DeclId m = NewDecl(DeclKind::EnumMember, 0, NameOf(toks_[i_]), SpanOf(toks_[i_]), s);
        i_++;
        if (Is(T_LBrace) || Is(T_LParen)) {
          D(m).body = GroupSpan(i_);
        }
        if (!Is(T_LBrace)) D(m).flags |= F_Value;
        if (Is(T_LBrace) || Is(T_LParen)) ParseFields(m, i_);
        if (Accept(T_Eq)) Initializer(m);
        Finish(m, x, {F_Exported}, In::Mod);
      }
      if (!Accept(T_Comma) && i_ < limit_) {
        Error();
        if (i_ == at) SkipOne();
      }
    }
    parent_ = parent, limit_ = limit, i_ = z;
  } else {
    Error();
  }
  EndBounds(d, b, a.derives);
  Finish(d, a, v, in);
}

// ---- trait, impl
void Parser::ParseTrait(const Attrs& a, const Vis& v, uint32_t start, In in) {
  i_++;
  if (!NameAt(i_)) return Error();
  const DeclId d = NewDecl(DeclKind::Interface, 0, NameOf(toks_[i_]), SpanOf(toks_[i_]), start);
  i_++;
  Bounds b;
  ParseGenerics(d, b);
  std::vector<TypeId> supers;
  if (Accept(T_Colon)) ParseBounds(supers);
  if (Accept(T_Eq)) ParseBounds(supers);  // trait A = B + C;
  ParseWhere(b);
  std::erase_if(b.others, [&](TypeId o) {  // where Self: A
    const List l = Ty(o).args;
    const Type& s = Ty(u_.lists[l.first]);
    if (s.kind != TypeKind::Name || u_.atoms[s.name] != "Self") return false;
    supers.insert(supers.end(), u_.lists.begin() + l.first + 1, u_.lists.begin() + l.first + l.count);
    return true;
  });
  if (Is(T_LBrace)) {
    const uint32_t c = Close(i_), z = Behind(i_);
    D(d).body = GroupSpan(i_);
    const DeclId parent = parent_;
    parent_ = d, i_++;
    InnerAttrs();
    ParseItems(c, In::Trait);
    parent_ = parent, i_ = z;
  } else {
    Expect(T_Semi);
  }
  EndBounds(d, b, std::move(supers));
  Finish(d, a, v, in);
}

void Parser::ParseImpl(const Attrs& a, uint32_t start, In in) {
  i_++;
  const DeclId d = NewDecl(DeclKind::Namespace, F_Implicit | F_Partial, 0, {}, start);
  Bounds b;
  if (Is(T_Lt) && (IsAt(i_ + 1, T_Gt) || IsAt(i_ + 1, T_Lifetime) || IsAt(i_ + 1, T_Pound) || KwAt(i_ + 1, K_const) ||
                   (NameAt(i_ + 1) && (IsAt(i_ + 2, T_Gt) || IsAt(i_ + 2, T_Comma) || IsAt(i_ + 2, T_Colon) || IsAt(i_ + 2, T_Eq)))))
    ParseGenerics(d, b);
  AcceptKw(K_const);
  uint32_t flags = 0;
  if (Is(T_Bang) && !IsAt(i_ + 1, T_LBrace)) i_++, flags |= F_Negative;
  TypeId t = ParseType();
  std::vector<TypeId> first;
  if (AcceptKw(K_for)) {
    flags |= F_TraitImpl;
    if (t) first.push_back(t);
    else flags &= ~F_TraitImpl;
    t = ParseType();
  }
  D(d).type = t, D(d).flags |= flags;
  for (int n = 0; t && n < 20; n++) {
    const Type& x = Ty(t);
    if (x.kind == TypeKind::Name || x.kind == TypeKind::Qualified) {
      D(d).name = x.name;
      break;
    }
    if (x.kind != TypeKind::Ref && x.kind != TypeKind::Pointer && x.kind != TypeKind::Array) break;
    t = x.a;
  }
  ParseWhere(b);
  if (Is(T_LBrace)) {
    const uint32_t c = Close(i_), z = Behind(i_);
    D(d).body = GroupSpan(i_);
    const DeclId parent = parent_;
    parent_ = d, i_++;
    InnerAttrs();
    ParseItems(c, flags & F_TraitImpl ? In::TraitImpl : In::Impl);
    parent_ = parent, i_ = z;
  } else if (!Accept(T_Semi)) {
    Error();
  }
  EndBounds(d, b, std::move(first));
  Finish(d, a, {0}, in == In::Block ? In::Block : In::Mod);
}

// ---- type, const, static
void Parser::ParseTypeAlias(const Attrs& a, const Vis& v, uint32_t start, In in) {
  i_++;
  if (!NameAt(i_)) return Error();
  const uint32_t flags = in == In::TraitImpl ? F_TraitImpl : 0;
  const DeclId d = NewDecl(DeclKind::TypeAlias, flags, NameOf(toks_[i_]), SpanOf(toks_[i_]), start);
  i_++;
  Bounds b;
  ParseGenerics(d, b);
  std::vector<TypeId> bounds;
  if (Accept(T_Colon)) ParseBounds(bounds);
  ParseWhere(b);
  if (Accept(T_Eq)) {
    const TypeId t = ParseType();
    D(d).type = t;
    ParseWhere(b);
  } else {
    D(d).flags |= F_NoBody | (in == In::Trait ? (uint32_t)F_Abstract : 0u);
  }
  Expect(T_Semi);
  EndBounds(d, b, std::move(bounds));
  Finish(d, a, v, in);
}

void Parser::Initializer(DeclId d, bool whole) {
  const uint32_t z = whole ? limit_ : Find(T_Semi, T_Comma);
  if (!bodies_) {
    i_ = z;
    return;
  }
  const DeclId fn = fn_;
  const size_t mark = bound_.size();
  fn_ = d;
  std::vector<ExprId> returns;
  returns.swap(returns_);
  const bool local = local_;
  const Span span = blockSpan_;
  local_ = true;
  const ExprId e = Region(z);
  EndVisible(mark, Tok(z).pos);
  local_ = local, blockSpan_ = span;
  returns_.swap(returns);
  fn_ = fn;
  D(d).init = e;
}

void Parser::ParseConst(const Attrs& a, const Vis& v, uint32_t start, In in) {
  const bool isConst = Kw(K_const);
  i_++;
  const bool mut = AcceptKw(K_mut);
  if (statics_ && Kw(K_ref)) i_++;
  if (!NameAt(i_) && !Kw(K__)) return Error();
  const bool member = in == In::Trait || in == In::Impl || in == In::TraitImpl;
  uint32_t flags = member ? F_Static | F_Const | F_Readonly : isConst ? F_Const | F_Readonly : mut ? F_Static : F_Static | F_Readonly;
  if (in == In::TraitImpl) flags |= F_TraitImpl;
  if (!isConst) flags |= keyed_;
  const bool last = statics_;  // (its ; can be missing at the end)
  const uint32_t keyed = keyed_;
  keyed_ = 0, statics_ = false;
  const DeclId d = Kw(K__) ? NewDecl(DeclKind::Variable, flags | F_Implicit, 0, {}, start)
                           : NewDecl(member ? DeclKind::Field : DeclKind::Variable, flags, NameOf(toks_[i_]), SpanOf(toks_[i_]), start);
  i_++;
  Bounds b;
  ParseGenerics(d, b);
  if (Accept(T_Colon)) {
    const TypeId t = ParseType();
    D(d).type = t;
  }
  if (Accept(T_Eq)) {
    const uint32_t limit = limit_;
    limit_ = Find(T_Semi);
    Initializer(d, true);
    limit_ = limit;
  } else if (in == In::Trait) {
    D(d).flags |= F_Abstract | F_NoBody;
  } else {
    D(d).flags |= F_NoBody;
  }
  keyed_ = keyed, statics_ = last;
  if (!last || i_ < limit_) Expect(T_Semi);
  EndBounds(d, b);
  Finish(d, a, v, in);
}

// ---- macros
void Parser::ParseMacroRules(const Attrs& a, const Vis& v, uint32_t start, In in) {
  const bool rules = Kw(K_macro_rules);
  i_ += rules ? 2 : 1;
  const DeclId d = NewDecl(DeclKind::Macro, rules ? 0 : F_ByPath, NameOf(toks_[i_]), SpanOf(toks_[i_]), start);
  i_++;
  if (!rules && Is(T_LParen)) i_ = Behind(i_);  // macro m($a:expr) { .. }
  if (Opens(Kind(i_))) {
        const bool brace = Is(T_LBrace);
    const Span b = D(d).body = GroupSpan(i_);
    if (rules && b.len < 400) {
      const std::string_view s = text_.substr(b.pos, b.len);
      auto has = [&](std::string_view w) { return s.find(w) != std::string_view::npos; };
      if (has("match $") && has("return") && (has("Ok(") || has("Some(")) && !has("Poll::")) D(d).flags |= F_Tries;
    }
    i_ = Behind(i_);
    if (!brace) Expect(T_Semi);
  } else {
    Error();
  }
  Finish(d, a, rules ? Vis{a.macroExport ? F_Exported : F_Private} : v, in);
}

namespace {
class Rust final : public Frontend {
 public:
  const wchar_t* Name() const override { return L"rust"; }
  std::vector<const wchar_t*> LangIds() const override { return {L"rust"}; }
  bool Parse(std::string_view text, const ParseOptions& opt, Unit& out) const override {
    out.Clear();
    return Parser(text, opt, out).Run();
  }
};
}  // namespace
}  // namespace lang::rust

namespace lang {
const Frontend* RustFrontend() {
  static const rust::Rust fe;
  return &fe;
}
}  // namespace lang
