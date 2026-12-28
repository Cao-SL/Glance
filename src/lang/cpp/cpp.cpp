// The C and C++ front end (C up to C23, C++ up to C++23): a hand-written lexer (lexer.*) and recursive descent parser
// (parser.h, types.cpp, decls.cpp, stmts.cpp, exprs.cpp). One file at a time: nothing is included and no macro is
// expanded.
//
// How it works. The text becomes one array of tokens without the directives; brackets are paired and identifiers interned
// on the way. A stub (no ParseOptions::bodies) reads declarations only and jumps over function bodies and initializers.
// Both modes find the same declarations in every text, broken or not: where a part ends that a stub does not look into is
// decided by one function for both (Parser::Within).
//
// Choices:
//  - .c is C, .h either (C++ unless its only words of C++ are used as names: int class;), everything else C++.
//  - #if. A condition is false, true or unknown: only constants, __cplusplus and defined(__cplusplus) are known, and
//    that __midl and RC_INVOKED are not defined. A branch that is certainly false (#if 0) is skipped as text;
//    only the #defines in one for the other of the two languages are kept. Of the
//    others all are parsed when each is complete by itself: brackets balanced, beginning where a declaration, statement
//    or list item can and ending with ; } : or a comma. Otherwise one branch is parsed: the one that agrees with what
//    the same condition was before, or the first that is not empty, or a later one of more than four times its size.
//    The identifiers of the others stay in `idents`, and with bodies they are Name references. When the braces of a
//    file do not come out even after that, they are paired once more by how the lines are indented.
//  - Macros. Annotations and calling conventions (WINAPI, _In_reads_(n), FOO_API) are known by name or by how they
//    look, others by where they stand: a word that has a type and a name behind it is not the type itself. NAME(args)
//    at the level of declarations is a declaration when more follows on it (STDMETHOD(f)(int), TEST(a, b) { }), else it
//    is passed over; a ; may be missing behind it. NAME(int f(int)) is the declaration in it, DEFINE_GUID(X, ...),
//    DEFINE_KNOWN_FOLDER and the like a Variable, DECLARE_HANDLE(X) a TypeAlias. BEGIN_X / END_X without braces do
//    nothing.
//  - #define is a Macro (no parent, F_Exported) with Params; `body` is what it stands for. #include is an Include
//    import: `module` without the quotes, I_System for <x>, the name of the macro for #include NAME.
//  - Imports: using namespace -> Namespace; using a::b and namespace x = a::b -> Alias; using enum -> Static; import a;
//    -> Side; import <x>; -> Include; export module a; -> ExportName. The ones in a function are I_Dynamic and come
//    last. A using of a member in a class is a TypeAlias (F_Implicit) whose type is what it names.
//  - A definition outside of its class or namespace, R A::B<T>::f(): its parent is a chain of Namespace decls without a
//    place (F_Implicit, one for each name of the qualifier, the same for all definitions that name it) under what it
//    stands in, so its path is the one the declaration in the class has. `bases` holds the qualifier as a type. Method,
//    Constructor (A::A), Destructor or Operator; a variable is a Field.
//  - Specializations: Decl::type is the name with the arguments. Concepts are Interfaces with the constraint as `init`.
//    enum class: F_Sealed; inline namespace: F_Partial; a template parameter that is a value: F_Const with its type,
//    its default is `init`; the default of a type parameter is `type` (F_Optional); its concept is in `bases`.
//    Conversion operators that are not explicit: F_Optional. const methods: F_Readonly. = 0: F_Abstract. The explicit
//    object parameter: F_Extension on the method. A friend function is a Function in the class; friend class X is
//    nothing, nor are the mention of a tag ("typedef struct X Y;"), explicit instantiations and deduction guides. The
//    parameters of a K&R definition get no types.
//  - typedef struct { } X; is a struct X. A struct without a name that declares something is an Object; without one the
//    members belong to the scope around it, which is for the resolver to see (its Struct has no name).
//  - A Pointer or Ref type has the name "const" when what it leads to is const.
//  - _STD_BEGIN, FMT_BEGIN_NAMESPACE and a few more known by name open a Namespace (F_Implicit, F_Exported, no place).
//  - auto is TypeId 0, also auto& and auto*. The words of unsigned long long are one Prim. A template argument that is
//    not a type is a Literal with its text. A function type has a Decl only when it names a parameter.
//  - "a < b": template arguments when what stands up to the > can be some, and the token behind it does not say
//    otherwise; a name that is a variable here is not a template. "a * b;", "a & b = c;" at the start of a statement
//    are declarations unless `a` is a variable here. "T x(a);" in a function is a variable unless `a` reads as a
//    parameter. "(a) - b" is a cast when `a` is seen to be a type elsewhere in the file. "T(x);" is a call. Names are
//    known by where they stand in this file only (Parser::Learn).
//  - Expressions: *p is Element (Op::Other), & is Unary (Op::Other), p->x is Member (Op::Other), a::b is Member
//    (Op::Range), ::x a Name (Op::Range), T{} and T() a Call, or a Cast for a keyword type. .a = b in braces is a
//    NamedArg. A structured binding is a Local whose init is Member "0", "1", ... of the value. T x(1, 2) has an Other
//    with the arguments as init.
//  - Doc comments are /// /** //! and plain ones directly in front of a declaration. A field, enumerator, variable or
//    prototype without one has the comment behind it on the same line: `doc` then lies behind the declaration.
#include "parser.h"

namespace lang::cpp {

#ifdef GL_CPP_STATS
thread_local Stats g_stats;
#endif

// The token array of the last file of this thread, kept when it is small: getting the memory for it anew each time costs
// as much as filling it.
static constexpr size_t kKeepTokens = 1 << 20;
static thread_local std::vector<Token> t_toks;

Parser::Parser(std::string_view text, const ParseOptions& opt, Unit& u, Dialect d)
    : text_(text), u_(u), bodies_(opt.bodies), cancel_(opt.cancel), dialect_(d), in_(u, text.size() / 64, d == Dialect::C) {
  lexed_.toks.swap(t_toks);
}

Parser::~Parser() {
  if (lexed_.toks.capacity() * sizeof(Token) > kKeepTokens || lexed_.toks.capacity() < t_toks.capacity()) return;
  lexed_.toks.clear();
  t_toks.swap(lexed_.toks);
}

bool Parser::Run() {
  u_.bodies = bodies_;
#ifdef GL_CPP_STATS
  g_stats = {};
#endif
  if (!Lex(text_, u_, in_, cancel_, bodies_, dialect_, lexed_)) return false;
  u_.errors = lexed_.errors;
  n_ = limit_ = lexed_.count;
  CPP_STAT(groups = lexed_.groups);
  CPP_STAT(fallbacks = lexed_.fallbacks);
  if (bodies_) {
    u_.refs.reserve(lexed_.idents);
    if (dialect_ != Dialect::Header) u_.decls.reserve(n_ / 24 + 16), u_.types.reserve(n_ / 20 + 16);
    u_.exprs.reserve(n_ / (dialect_ == Dialect::Header ? 5 : 2) + 16);  // (measured: one for two tokens of code, far fewer in headers)
    Learn();
  }
  Ctx c;
  ParseItems(c, true);
  if (cancelled_) return false;
  while (!opened_.empty()) CloseNamespace(nullptr);
  Macros(kNone);
  for (DeclId d : locals_)  // (types written where there is no scope)
    if (!D(d).visible.len) D(d).visible = D(d).span;

  // #include and the other imports, in text order
  std::vector<uint32_t> at(later_.size());
  {
    size_t k = 0;
    auto include = [&](const Include& inc) {
      Import m;
      m.kind = ImportKind::Include;
      m.flags = inc.system ? I_System : 0;
      m.span = inc.span, m.moduleSpan = inc.spec;
      m.module = inc.macro.len ? inc.macro.aux : in_.Str(Text({inc.spec.pos + 1, inc.spec.len - 2}));
      AddRef(RefKind::Import, inc.spec, (uint32_t)u_.imports.size());
      u_.imports.push_back(m);
    };
    for (size_t i = 0; i < later_.size(); i++) {
      while (k < lexed_.includes.size() && lexed_.includes[k].span.pos < later_[i].span.pos) include(lexed_.includes[k++]);
      at[i] = (uint32_t)u_.imports.size();
      u_.imports.push_back(later_[i]);
    }
    while (k < lexed_.includes.size()) include(lexed_.includes[k++]);
  }
  uint32_t inner = (uint32_t)u_.imports.size();
  u_.imports.insert(u_.imports.end(), inner_.begin(), inner_.end());
  for (auto& [i, span] : importRefs_) AddRef(RefKind::Import, span, i & 0x80000000u ? inner + (i & 0x7FFFFFFFu) : at[i]);

  if (bodies_) {
    for (const Token& t : lexed_.loose) Name(t);
    auto before = [](const Ref& a, const Ref& b) { return a.span.pos < b.span.pos; };
    if (!std::is_sorted(u_.refs.begin(), u_.refs.end(), before)) std::stable_sort(u_.refs.begin(), u_.refs.end(), before);
    // (a place that is read twice, like the shared type of "T a, b" is not: but broken code can do it)
    size_t w = 0;
    for (size_t r = 0; r < u_.refs.size(); r++)
      if (!w || u_.refs[r].span.pos >= u_.refs[w - 1].span.end()) u_.refs[w++] = u_.refs[r];
    u_.refs.resize(w);
  }
  return !cancelled_;
}

DeclId Parser::NewDecl(DeclKind k, uint32_t flags, Atom name, Span nameSpan, uint32_t start) {
  if (!region_) Macros(start);  // (the ones in a body come behind it, as in a stub)
  DeclId id = (DeclId)u_.decls.size();
  Decl& d = u_.decls.emplace_back();
  d.kind = k, d.flags = flags, d.parent = parent_;
  d.name = name, d.nameSpan = nameSpan;
  d.span.pos = start;
  d.span.len = nameSpan.len ? nameSpan.end() - std::min(start, nameSpan.end()) : 0;
  AddRef(RefKind::Decl, nameSpan, id);
  if (!region_ && learned_ && name < hint_.size() && (k == DeclKind::Variable || k == DeclKind::Field)) hint_[name] |= N_Var;
  return id;
}

// A #define is a Macro with its parameters. What it stands for is its `body`; with bodies, the names in there are
// references.
void Parser::Macros(uint32_t before) {
  while (macro_ < lexed_.defines.size() && lexed_.defines[macro_].span.pos < before) {
    const Define& m = lexed_.defines[macro_++];
    DeclId id = (DeclId)u_.decls.size();
    {
      Decl& d = u_.decls.emplace_back();
      d.kind = DeclKind::Macro, d.flags = F_Exported;
      d.name = m.name.aux, d.nameSpan = SpanOf(m.name);
      d.span = m.span, d.doc = m.doc, d.body = m.text;
      AddRef(RefKind::Decl, d.nameSpan, id);
    }
    uint32_t n = m.nparams + (m.rest ? 1 : 0);
    for (uint32_t i = 0; i < n; i++) {
      Decl& d = u_.decls.emplace_back();
      d.kind = DeclKind::Param, d.flags = F_Local, d.parent = id;
      d.paramIndex = (uint16_t)std::min(i, 0xFFFFu);
      d.visible = m.span;
      if (i < m.nparams) {
        const Token& t = lexed_.extra[m.params + i];
        d.name = t.aux, d.nameSpan = d.span = SpanOf(t);
        AddRef(RefKind::Decl, d.nameSpan, id + 1 + i);
      } else {
        Atom a = in_.Str("__VA_ARGS__");
        u_.decls.back().name = a;
        u_.decls.back().flags |= F_Rest | F_Implicit;
        u_.decls.back().span = {m.name.end(), 0};
      }
    }
    if (bodies_)
      for (uint32_t i = 0; i < m.nbody; i++)
        if (lexed_.extra[m.body + i].kind == T_Ident) Name(lexed_.extra[m.body + i]);
  }
}

Span Parser::DocAt(uint32_t tok) const {
  if (!(toks_[tok].flags & TF_Doc)) return {};
  uint32_t pos = toks_[tok].pos;
  auto it = std::lower_bound(lexed_.docs.begin(), lexed_.docs.end(), pos, [](const Doc& d, uint32_t p) { return d.tokPos < p; });
  return it != lexed_.docs.end() && it->tokPos == pos ? it->span : Span{};
}

void Parser::TrailDoc(DeclId d) {
  if (d == kNone || !i_ || !(toks_[i_ - 1].flags & TF_Trail) || D(d).doc.len) return;
  DeclKind k = D(d).kind;
  if (k != DeclKind::Field && k != DeclKind::EnumMember && k != DeclKind::Variable && k != DeclKind::TypeAlias && k != DeclKind::Method &&
      k != DeclKind::Function)
    return;
  if (!D(d).body.empty()) return;
  uint32_t pos = toks_[i_ - 1].pos;
  auto it = std::lower_bound(lexed_.trails.begin(), lexed_.trails.end(), pos, [](const Doc& x, uint32_t p) { return x.tokPos < p; });
  if (it != lexed_.trails.end() && it->tokPos == pos) D(d).doc = it->span;
}

void Parser::Flatten(uint32_t a, uint32_t b) {
  if (!bodies_) return;
  for (uint32_t i = a; i < b; i++)
    if (toks_[i].kind == T_Ident) {
      ExprId e = NameAt(i);
      scratch_.push_back(e);
    }
}

void Parser::SkipOne() {
  Error();
  if (AtEnd()) return;
  uint32_t k = i_, z = k + 1;
  if (Is(T_LBrace) || Is(T_LParen) || Is(T_LBracket)) z = std::min(Behind(i_), std::max(limit_, k + 1));
  z = std::min(z, limit_);
  Names(k, z);
  i_ = z;
}

namespace {
class Cpp final : public Frontend {
 public:
  const wchar_t* Name() const override { return L"cpp"; }
  std::vector<const wchar_t*> LangIds() const override { return {L"c", L"cpp"}; }
  bool Parse(std::string_view text, const ParseOptions& opt, Unit& out) const override {
    out.Clear();
    auto ends = [&](std::wstring_view s) {
      if (opt.path.size() < s.size()) return false;
      std::wstring_view p = opt.path.substr(opt.path.size() - s.size());
      for (size_t i = 0; i < s.size(); i++)
        if ((p[i] | (p[i] >= 'A' && p[i] <= 'Z' ? 32 : 0)) != s[i]) return false;
      return true;
    };
    Dialect d = ends(L".c") ? Dialect::C : ends(L".h") ? Dialect::Header : Dialect::Cpp;
    return Parser(text, opt, out, d).Run();
  }
};
}  // namespace
}  // namespace lang::cpp

namespace lang {
const Frontend* CppFrontend() {
  static const cpp::Cpp fe;
  return &fe;
}
}  // namespace lang
