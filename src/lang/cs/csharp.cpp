// The C# front end: C# 1 to 14, a hand-written lexer (lexer.*) and recursive descent parser (parser.h, types.cpp,
// decls.cpp, stmts.cpp, exprs.cpp).
//
// How it works. The text becomes one array of 16-byte tokens; brackets are paired and identifiers interned on the
// way. Without ParseOptions::bodies the parser reads declarations only and jumps over function bodies, initializers
// and attributes by the bracket pairs; the identifiers in there are in Unit::idents all the same, since the lexer
// has seen them. With bodies everything is parsed. Both modes find the same declarations in every text, broken or
// not: where a body, an initializer or an attribute ends is decided by one function for both (Parser::Within), and
// what is inside cannot reach beyond it.
//
// Choices:
//  - Preprocessor. Which symbols a build defines is not known here. A condition is false, true or unknown (#define,
//    #undef, true and false are understood; everything else is unknown). Branches that are certainly false (#if false)
//    are skipped as text. Of the others all are parsed when each of them is complete by itself: brackets balanced,
//    beginning where a statement, member or list item can begin and ending with ; } or the comma of a list. That is
//    the usual #if DEBUG / #if NET8_0_OR_GREATER around members and statements, and lets both versions be found.
//    When a branch is not complete ("#if A / class X : Y / #else / class X : Z / #endif / {") only the first branch
//    is parsed; the identifiers of the others stay in `idents`. Other directives are skipped.
//  - "a < b > (c)": the rule of the C# specification: type arguments when what stands between < and > reads as a list
//    of types and the token behind the > is one of ( ) ] } : ; , . ? == != and a few more. Decided once per '<'.
//  - "(a) b": a cast when `a` reads as a type and `b` begins an operand that cannot continue an expression; after a
//    keyword type or T[] / T? also "(int)-1".
//  - "a b" at the start of a statement is a declaration, also "a * b;" and "a ? b = c;" as in the specification.
//  - Contextual keywords are identifiers for the lexer; the parser asks for them only where they can have their
//    meaning and looks at the next token. "await x" is always an await, "record X" always a record. In a query the
//    query keywords, in a pattern and / or / when end an expression.
//  - "var" is TypeId 0. dynamic, nint and nuint are Prim.
//  - Attributes are parsed with bodies only: each becomes an Attribute expression with the attribute's type (written without
//    "Attribute", as in the source), its arguments, and the "Name = value" ones as initializers.
//  - A missing ; behind an initializer: the next line begins a new member when it reads as one.
//  - A missing } : public, private, class, namespace, override ... cannot occur in a function, so they end all open
//    blocks, and the following members are found where they belong. Interpolated strings that are never closed end
//    at a ; or at such a word.
//  - Recursion is limited to 256 levels; what is nested deeper is not structured, but its names become references.
//
// How C# things are put into the model (where model.h leaves it open):
//  - namespace A.B.C { } is three nested Namespace decls with the same span and body.
//  - using A.B; is one Import reference over the whole name. For an alias the target is always given as `type`, its
//    names are Type references, and `module` holds it as text when it is a plain dotted name.
//  - An explicit interface implementation (void IFoo.Bar()) is private and has IFoo as its only entry in `bases`.
//  - A primary constructor is an implicit Constructor whose Params are visible in the whole type; the positional
//    parameters of a record also give implicit Properties.
//  - The ways of passing a parameter: F_Ref; for `out` with F_Setter, for `in` and `ref readonly` with F_Readonly.
//  - TypeParam flags: F_Getter `out`, F_Setter `in` (variance), F_Ref constraint `class`, F_Sealed `struct` / `unmanaged`.
//  - An implicit conversion operator has F_Optional (the cast need not be written), an explicit one does not.
//  - extension(T x) { ... } (C# 14) is an anonymous Class with F_Extension and F_Static holding the Param and members.
//  - Accessors have no decls. With bodies, the setter's `value` is an implicit Param of the property, and
//    the `field` keyword is a Name.
//  - The elements of a tuple with names, (a: 1, b: 2), are NamedArg too.
//  - e with { A = 1 } is a Unary with Op::Other: `a` is e, `b` the Other node with the entries (as for New).
//  - OutArg: `a` can also be an Index. "name: out var x" is a NamedArg that holds the OutArg.
//  - var (a, b) = e: the init of a is a Member "Item1" of e that has no nameSpan, and so on for nested ones and
//    for positional patterns (the resolver maps it onto Deconstruct). In foreach, of the Element.
//  - A pattern variable without a type: init is what it is matched against (the operand, Members of it for property
//    patterns, an Element of it in list patterns).
//  - x is T y: Is with `type`; other patterns are in `b` (nested ones in Other nodes).
//  - A query is an Array of its select expression, so that an Element of it is that expression's value; a query that
//    ends with group is an Other. op is Op::Other when nothing but an orderby comes before "select x" (no Select call).
//  - *p is Element of p; p->x is Member. new T[n] is Array with `type` = T[] and the sizes in `b`. nameof(x) is a
//    Template, sizeof(T) a number Literal with `type`. A type keyword used as a value (int.Parse) is a Name with
//    `type`.
#include "parser.h"

namespace lang::cs {

Parser::Parser(std::string_view text, const ParseOptions& opt, Unit& u)
    : text_(text), u_(u), bodies_(opt.bodies), cancel_(opt.cancel), in_(u, text.size() / 64) {}

bool Parser::Run() {
  u_.bodies = bodies_;
  if (!Lex(text_, u_, in_, cancel_, lexed_)) return false;
  u_.errors = lexed_.errors;
  n_ = limit_ = lexed_.count;
  if (bodies_) {
    u_.refs.reserve(lexed_.idents);
    u_.exprs.reserve(n_ / 3 + 16);
  }
  ParseUnit();
  if (cancelled_) return false;
  auto before = [](const Ref& a, const Ref& b) { return a.span.pos < b.span.pos; };
  if (!std::is_sorted(u_.refs.begin(), u_.refs.end(), before)) std::stable_sort(u_.refs.begin(), u_.refs.end(), before);
  return true;
}

DeclId Parser::NewDecl(DeclKind k, uint32_t flags, uint32_t tok, uint32_t start) {
  DeclId id = (DeclId)u_.decls.size();
  Decl& d = u_.decls.emplace_back();
  d.kind = k, d.flags = flags, d.parent = parent_;
  d.span.pos = start;
  if (tok != kNone && toks_[tok].kind == T_Ident) {  // (broken code can put anything where a name was expected)
    d.name = toks_[tok].aux, d.nameSpan = SpanOf(toks_[tok]);
    d.span.len = d.nameSpan.end() - start;
    AddRef(RefKind::Decl, tok, id);
  }
  return id;
}

Span Parser::DocAt(uint32_t tok) const {
  if (!(toks_[tok].flags & TF_Doc)) return {};
  uint32_t pos = toks_[tok].pos;
  auto it = std::lower_bound(lexed_.docs.begin(), lexed_.docs.end(), pos, [](const Doc& d, uint32_t p) { return d.tokPos < p; });
  return it != lexed_.docs.end() && it->tokPos == pos ? it->span : Span{};
}

uint32_t Parser::FirstBoundary(uint32_t a, uint32_t b) const {
  auto it = std::lower_bound(lexed_.boundaries.begin(), lexed_.boundaries.end(), a);
  return it != lexed_.boundaries.end() && *it < b ? *it : b;
}

void Parser::Flatten(uint32_t a, uint32_t b) {
  if (!bodies_) return;
  for (uint32_t i = a; i < b; i++)
    if (toks_[i].kind == T_Ident) scratch_.push_back(Name(i));
}

void Parser::SkipOne() {
  Error();
  if (AtEnd()) return;
  size_t base = scratch_.size();
  uint32_t k = i_, z = k + 1;
  switch (Kind()) {
    case T_LBrace: case T_LParen: case T_LBracket: case T_InterpStart: case T_HoleOpen: z = std::min(Behind(i_), std::max(limit_, k + 1)); break;
  }
  Flatten(k, std::min(z, n_));
  scratch_.resize(base);
  i_ = std::min(z, n_);
}

namespace {
class CSharp final : public Frontend {
 public:
  const wchar_t* Name() const override { return L"C#"; }
  std::vector<const wchar_t*> LangIds() const override { return {L"csharp"}; }
  bool Parse(std::string_view text, const ParseOptions& opt, Unit& out) const override {
    out.Clear();
    return Parser(text, opt, out).Run();
  }
};
}  // namespace
}  // namespace lang::cs

namespace lang {
const Frontend* CSharpFrontend() {
  static const cs::CSharp fe;
  return &fe;
}
}  // namespace lang
