// The Go front end: Go 1.0 to 1.27, a hand-written lexer (lexer.*) and recursive descent parser (parser.h, decls.cpp,
// body.cpp).
//
// How it works. The text becomes one array of 16-byte tokens with the automatic semicolons in it. Without
// ParseOptions::bodies the lexer does not give tokens for what is inside the braces of a function body or a composite
// literal, but it sees every identifier there, so that Unit::idents is complete; the parser jumps over initializers. With
// bodies everything is parsed. Both modes find the same declarations in every text, broken or not: where a body or an
// initializer ends is decided before it is parsed, and what is inside cannot reach beyond it.
//
// Choices:
//  - A missing } : "func Name(" at the beginning of a line cannot be inside a function, so it ends an open body; what is
//    behind the first type, var, const, import or func at the beginning of a line in that body is read again as
//    declarations of the file.
//  - "T{": a composite literal behind a name everywhere but in the header of if, for and switch (as in the
//    specification). "a[b]": always an Index, also when it is an instantiation; types in brackets and arguments that
//    can not be expressions ([]int, map[K]V, func(int), ...) are Typeof expressions.
//  - "type T[P any]": type parameters when the token behind the name in brackets can begin a constraint; "type T[P *C]" is
//    an array, as for the Go compiler.
//  - Recursion is limited to 256 levels; what is nested deeper is not structured, but its names become references.
//  - Build constraints are kept, not applied: the resolver decides which files belong together.
//
// How Go things are put into the model (where model.h leaves it open):
//  - The package clause is a Namespace that holds the declarations of the file, from the keyword to the end of the file.
//    Its `type` is a Literal with the //go:build line (or the // +build lines), if there is one.
//  - Methods stand in the declaration of their type when that is further up in the file, else in an implicit Namespace
//    with the name of the type and no place. `bases` holds the receiver type; the receiver is the first Param (with or
//    without a name), F_Extension; the names in the brackets of a generic receiver are TypeParams with F_Extension.
//  - Results are Params with F_Setter when they have names. `type`: the result, a Tuple when there are several.
//  - type T struct / interface: Struct / Interface. Every other type declaration is a TypeAlias with the type; F_Sealed
//    says that it is a new type, not an alias.
//  - Embedded fields: F_Implicit, named and placed by the last name of the type; there is no reference of the Decl kind,
//    the name is one of the type. Interfaces: embedded elements in `bases`; ~T is Other(T).
//  - Constants without a value of their own have the `type` and `init` of the one they repeat.
//  - Exported names have F_Exported, others in packages, structs and interfaces F_Internal.
//  - map[K]V: Prim "map" with two args, chan: Prim "chan", "<-chan" or "chan<-". []T: Array; [N]T: Array with `b` a
//    Literal holding the length as written. ...T is an Array over the whole. An interface type written in place is an
//    Object, its Decl has F_Abstract.
//  - Everything written inside a function body or an initializer has F_Local.
//  - Name::decl: the local (variable, constant, parameter, type) it means, found while parsing.
//  - a, b := f(): the init of a is a Member "0" of the call, without a place, that of b Member "1". The same for
//    v, ok := m[k] and the like: "1" is the bool. range: Key and Element of what is behind it.
//  - switch x := v.(type): x is a Local with v as its init. Each clause has one more with F_Implicit at the same place, of
//    the type of the clause.
//  - T{...}: New; the elements are its args: NamedArg for "Name: value" (a field, or a key that is a variable or
//    constant: the type tells), Assign with Op::Other for other keys. {...} without a type inside another one: New
//    without a type. []byte(x), and x.(T): Cast; x.(type): Cast without a type. T(x), where T is a name: Call.
//  - Unary and Binary: `name` is the operator (Unary: + - ! ^ * & <-). a[i:j]: Index with Op::Range. x++: Assign.
//  - Float and imaginary Number literals have Op::Arith and Op::Other.
//  - The comment behind a field, constant or variable is its `doc` when there is none in front of it.
#include "parser.h"

namespace lang::go {

Parser::Parser(std::string_view text, const ParseOptions& opt, Unit& u)
    : text_(text), u_(u), bodies_(opt.bodies), cancel_(opt.cancel), in_(u, text.size() / 80) {}

bool Parser::Run() {
  u_.bodies = bodies_;
  if (!Lex(text_, bodies_, u_, in_, cancel_, lexed_)) return false;
  u_.errors = lexed_.errors;
  n_ = limit_ = lexed_.count;
  if (bodies_) {
    u_.refs.reserve(lexed_.idents);
    u_.exprs.reserve(n_ / 2 + 16);
    now_.resize(u_.atoms.size());
  }
  ParseFile();
  if (cancelled_) return false;
  auto before = [](const Ref& a, const Ref& b) { return a.span.pos < b.span.pos; };
  if (!std::is_sorted(u_.refs.begin(), u_.refs.end(), before)) std::stable_sort(u_.refs.begin(), u_.refs.end(), before);
  return true;
}

uint32_t Parser::Access(uint32_t tok) const {
  const Token& t = toks_[tok];
  if (t.kind != T_Ident) return 0;
  const unsigned char c = (unsigned char)text_[t.pos];
  if (c < 0x80) return c >= 'A' && c <= 'Z' ? F_Exported : F_Internal;
  wchar_t w[4];
  const int n = MultiByteToWideChar(CP_UTF8, 0, text_.data() + t.pos, (int)std::min<size_t>(t.len, c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2), w, 4);
  return n == 1 && IsCharUpperW(w[0]) ? F_Exported : F_Internal;
}

DeclId Parser::NewDecl(DeclKind k, uint32_t flags, uint32_t tok, uint32_t start) {
  const DeclId id = (DeclId)u_.decls.size();
  Decl& d = u_.decls.emplace_back();
  d.kind = k, d.flags = flags | (inside_ ? F_Local : 0), d.parent = parent_;
  d.span.pos = start;
  if (tok != kNone && toks_[tok].kind == T_Ident) {
    d.name = toks_[tok].aux, d.nameSpan = SpanOf(toks_[tok]);
    d.span.len = d.nameSpan.end() - start;
    AddRef(RefKind::Decl, tok, id);
  }
  return id;
}

TypeId Parser::NewType(TypeKind k, uint32_t start) {
  Type& t = u_.types.emplace_back();
  t.kind = k, t.span.pos = start;
  return (TypeId)u_.types.size() - 1;
}

Span Parser::DocAt(uint32_t tok) const {
  if (!(toks_[tok].flags & TF_Doc)) return {};
  const uint32_t pos = toks_[tok].pos;
  auto it = std::lower_bound(lexed_.docs.begin(), lexed_.docs.end(), pos, [](const Doc& d, uint32_t p) { return d.tokPos < p; });
  return it != lexed_.docs.end() && it->tokPos == pos ? it->span : Span{};
}

Span Parser::TrailingDoc() const { return toks_[i_].kind == T_Semi ? DocAt(i_) : Span{}; }

void Parser::Flatten(uint32_t a, uint32_t b) {
  if (!bodies_) return;
  for (uint32_t i = a; i < b; i++)
    if (toks_[i].kind == T_Ident) Name(i);
}

void Parser::SkipOne() {
  Error();
  if (AtEnd()) return;
  const uint32_t k = i_, z = std::min(Opens(Kind()) ? Behind(i_) : k + 1, std::max(limit_, k + 1));
  Flatten(k, std::min(z, n_));
  i_ = std::min(z, n_);
}

namespace {
class Go final : public Frontend {
 public:
  const wchar_t* Name() const override { return L"Go"; }
  std::vector<const wchar_t*> LangIds() const override { return {L"go"}; }
  bool Parse(std::string_view text, const ParseOptions& opt, Unit& out) const override {
    out.Clear();
    return Parser(text, opt, out).Run();
  }
};
}  // namespace
}  // namespace lang::go

namespace lang {
const Frontend* GoFrontend() {
  static const go::Go fe;
  return &fe;
}
}  // namespace lang
