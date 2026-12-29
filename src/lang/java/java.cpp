// The Java front end: Java 1 to 25, a hand-written lexer (lexer.*) and recursive descent parser (parser.h, types.cpp,
// decls.cpp, stmts.cpp, exprs.cpp).
//
// How it works. The text becomes one array of 16-byte tokens; brackets are paired and identifiers interned on the
// way. Without ParseOptions::bodies the parser reads declarations only and jumps over function bodies, initializers
// and annotations by the bracket pairs; the identifiers in there are in Unit::idents all the same, since the lexer
// has seen them. With bodies everything is parsed. Both modes find the same declarations in every text, broken or
// not: where such a part ends is decided by one function for both (Parser::Within).
//
// Choices:
//  - When the braces of a file do not balance, the indentation of the lines tells which one is missing or too many
//    (Lexer::Finalize), so that a method that is being written does not swallow the ones behind it.
//  - "(a) b": a cast when `a` reads as a type and `b` begins an operand that cannot continue an expression.
//  - "a < b > ..." in an expression is a type only in front of :: and .class.
//  - Contextual keywords are identifiers for the lexer; the parser asks for them only where they can have their
//    meaning and looks at the next tokens.
//  - Recursion is limited to 256 levels; what is nested deeper is not structured.
//
// How Java things are put into the model (where model.h leaves it open):
//  - package a.b.c; is one Namespace decl with the whole dotted name, from the package statement to the end of the
//    file; it is the parent of everything in the file. A module declaration is one with F_Ambient; what it exports,
//    opens, uses and provides are types that belong to nothing, "requires" is an Import of kind Side.
//  - import a.B; is Named (module "a", name B); a.*: Namespace; static a.B.c / a.B.*: Static (module "a.B", name c or 0);
//    import module m: Side.
//  - Flags: final is F_Readonly everywhere, sealed F_Sealed, package-private F_Internal, a default method F_Virtual,
//    @Override F_Override, varargs F_Rest (the type is the array). A static final field is also F_Const. A record is
//    a Class with F_Record, an annotation type an Interface with F_Const.
//  - Decl::type of a Class: what it extends (also the first of its bases). Decl::bases of a method: its throws clause.
//  - A record's header is an implicit Constructor with the components as its Params, and for each of them an implicit
//    private Field and an implicit Method (F_Getter) with the same name span. A compact constructor has F_Partial.
//  - An enum constant with a body is the parent of what is in it. With arguments its init is a New without a type.
//  - "var" is TypeId 0. Wildcards are Other: no name for "?", "extends" / "super" with the bound in args.
//  - catch (A | B e): Union; (A & B) x: Intersection.
//  - The type of a varargs parameter and of int x[] is the array type.
//  - a::b is a Member with Op::Other (b may be "new"); int[]::new and Foo<X>::f have a Name with only a `type` on the
//    left. X.class is Typeof with either `type` or, for a plain name, `a`.
//  - Outer.this / Outer.super: This / Base with `a`. A constructor call this(...) / super(...) is a Call of This / Base,
//    and only then these are references.
//  - new T<>(): New with Op::Other. outer.new T(): `a`. new T[n]: Array with `type` and the sizes in `b`; { a, b }
//    alone: Array without a type.
//  - A lambda whose body is an expression has Op::Other.
//  - x instanceof P: Is; a record pattern has those of its components in `args`. A pattern variable without a type:
//    init is what is matched, or for a component of a record pattern an Element with the record's type, whose
//    component Decl::paramIndex says. It is visible where the language has it in scope (Parser::Flow).
//  - case X: Binary with Op::Compare, `b` the constant, `c` what is switched on (not a child).
//  - A switch statement is a Switch with Op::Other and without results.
//  - || is Op::Logical with Lit::Bool, ++ and -- are Unary with Lit::Number. Binary: name is the operator for Op::Arith.
//  - Initializer blocks are nameless local methods, with bodies only.
//  - What Lombok generates has F_Generator with F_Implicit, and comes behind everything else (lombok.h).
//  - Methods outside of a class (compact source files): an implicit final class named after the file.
#pragma optimize("s", on)
#include "parser.h"

namespace lang::java {

Parser::Parser(std::string_view text, const ParseOptions& opt, Unit& u, const LombokConfig* config)
    : text_(text), path_(opt.path), u_(u), bodies_(opt.bodies), cancel_(opt.cancel), in_(u, text.size() / 64), config_(config) {}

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
  AddLombok();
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
    case T_LBrace: case T_LParen: case T_LBracket: z = std::min(Behind(i_), std::max(limit_, k + 1)); break;
  }
  Flatten(k, std::min(z, n_));
  scratch_.resize(base);
  i_ = std::min(z, n_);
}

namespace {
class Java final : public Frontend {
 public:
  const wchar_t* Name() const override { return L"Java"; }
  std::vector<const wchar_t*> LangIds() const override { return {L"java"}; }
  bool Parse(std::string_view text, const ParseOptions& opt, Unit& out) const override {
    out.Clear();
    return Parser(text, opt, out).Run();
  }
};
}  // namespace
}  // namespace lang::java

namespace lang {
const Frontend* JavaFrontend() {
  static const java::Java fe;
  return &fe;
}
}  // namespace lang
