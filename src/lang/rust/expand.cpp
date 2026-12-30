// Rust: matching the rules of macro_rules! and writing out what they give (see expand.h).
#pragma optimize("s", on)
#include "expand.h"

namespace lang::rust {
using sv = std::string_view;
namespace {

constexpr size_t kMaxTokens = 1500000;  // written in one expansion, all steps together
constexpr size_t kMaxText = 4u << 20;
constexpr size_t kBodyTokens = 60000, kBodiesTokens = 400000;  // for one call in a function, for all of them
constexpr uint32_t kBodyCalls = 1500;
constexpr uint32_t kMaxCalls = 6000, kMaxDepth = 128, kMaxNest = 100;

bool Opens(uint8_t k) { return k == T_LBrace || k == T_LParen || k == T_LBracket || k == X_Open; }
bool Closes(uint8_t k) { return k == T_RBrace || k == T_RParen || k == T_RBracket || k == X_Close; }

// A list of tokens whose brackets are paired as it grows.
struct List {
  std::vector<MTok> t;
  std::vector<uint32_t> open;
  void Put(MTok x) {
    const uint32_t at = (uint32_t)t.size();
    x.mate = at;
    if (Opens(x.kind)) {
      open.push_back(at);
    } else if (Closes(x.kind) && !open.empty()) {
      x.mate = open.back(), t[x.mate].mate = at;
      open.pop_back();
    }
    t.push_back(x);
  }
  bool Whole() const {
    if (!open.empty()) return false;
    for (uint32_t i = 0; i < t.size(); i++)
      if (Closes(t[i].kind) && t[i].mate == i) return false;
    return true;
  }
};

// The tokens of a source, with `src` as theirs.
bool Tokens(const MacroSrc& s, uint16_t src, List& out, const std::atomic<bool>* cancel) {
  Unit u;
  Interner in(u, 64);
  Lexed l;
  if (!Lex(*s.text, u, in, cancel, l)) return false;
  out.t.reserve(l.count);
  uint32_t end = 0;
  for (uint32_t i = 0; i < l.count; i++) {
    const Token& k = l.toks[i];
    if (k.flags & TF_Unmatched) return false;
    MTok t;
    t.pos = k.pos + s.base, t.len = k.len, t.src = src, t.kind = k.kind, t.kw = k.kind == T_Ident ? k.kw : 0, t.space = i && k.pos != end;
    end = k.end();
    out.Put(t);
  }
  return out.Whole();
}

MacroPat::Frag FragOf(sv n) {
  static constexpr struct {
    sv n;
    MacroPat::Frag f;
  } k[] = {{"ident", MacroPat::Ident}, {"lifetime", MacroPat::Lifetime}, {"literal", MacroPat::Literal}, {"tt", MacroPat::Tt}, {"block", MacroPat::Block}, {"vis", MacroPat::Vis},
           {"meta", MacroPat::Meta}, {"path", MacroPat::Path}, {"ty", MacroPat::Type}, {"pat", MacroPat::Pat}, {"pat_param", MacroPat::PatParam}, {"expr", MacroPat::Expr},
           {"expr_2021", MacroPat::Expr}, {"stmt", MacroPat::Stmt}, {"item", MacroPat::Item}};
  for (auto& x : k)
    if (x.n == n) return x.f;
  return MacroPat::None;
}

using TextFn = std::function<sv(const MTok&)>;

void VarsOf(const std::vector<MacroPat>& v, std::vector<string>& out) {
  for (auto& p : v) {
    if (p.k == MacroPat::Var) out.push_back(p.name);
    VarsOf(p.sub, out);
  }
}

bool ReadPattern(const std::vector<MTok>& t, uint32_t i, uint32_t e, const TextFn& text, std::vector<MacroPat>& out, int depth) {
  if (depth > (int)kMaxNest) return false;
  while (i < e) {
    MacroPat p;
    p.tok = t[i];
    if (t[i].kind == T_Dollar && i + 1 < e && t[i + 1].kind == T_LParen) {
      p.k = MacroPat::Rep;
      const uint32_t c = t[i + 1].mate;
      if (!ReadPattern(t, i + 2, c, text, p.sub, depth + 1)) return false;
      i = c + 1;
      auto op = [&](uint32_t k) -> char { return k >= e ? 0 : t[k].kind == T_Star ? '*' : t[k].kind == T_Plus ? '+' : t[k].kind == T_Question ? '?' : 0; };
      if (op(i) && !(op(i + 1) && !t[i + 1].space && t[i].kind != T_Question)) {
        p.op = op(i), i++;
      } else if (op(i + 1)) {
        p.sep = true, p.tok = t[i], p.name = text(t[i]), p.op = op(i + 1), i += 2;
      } else {
        return false;
      }
      VarsOf(p.sub, p.vars);
    } else if (t[i].kind == T_Dollar && i + 1 < e && t[i + 1].kind == T_Ident && i + 3 < e + 0u && t[i + 2].kind == T_Colon && t[i + 3].kind == T_Ident) {
      p.k = MacroPat::Var, p.name = text(t[i + 1]), p.frag = FragOf(text(t[i + 3]));
      if (p.frag == MacroPat::None) return false;
      i += 4;
    } else if (t[i].kind == T_Dollar && i + 1 < e && t[i + 1].kind == T_Ident && t[i + 1].kw != K_crate) {
      return false;  // (without a fragment)
    } else if (Opens(t[i].kind)) {
      p.k = MacroPat::Group;
      if (!ReadPattern(t, i + 1, t[i].mate, text, p.sub, depth + 1)) return false;
      i = t[i].mate + 1;
    } else {
      p.name = text(t[i]), i++;
    }
    out.push_back(std::move(p));
  }
  return true;
}

// The rules in d.toks: a pair of brackets.
bool ReadRules(MacroDef& d, const TextFn& text) {
  const auto& t = d.toks;
  if (t.empty() || !Opens(t[0].kind)) return false;
  const uint32_t e = t[0].mate;
  for (uint32_t i = 1; i < e;) {
    if (t[i].kind == T_Semi) {
      i++;
      continue;
    }
    MacroRule r;
    if (!Opens(t[i].kind)) return false;
    const bool ok = ReadPattern(t, i + 1, t[i].mate, text, r.pat, 0);
    i = t[i].mate + 1;
    if (i + 1 >= e || t[i].kind != T_FatArrow || !Opens(t[i + 1].kind)) return false;
    r.b = i + 2, r.e = t[i + 1].mate, i = r.e + 1;
    for (uint32_t k = r.b; k < r.e; k++) {
      if (t[k].kind != T_Ident) continue;
      switch (t[k].kw) {
        case K_fn: d.gives |= MacroDef::Fn; break;
        case K_struct: case K_enum: case K_union: case K_type: d.gives |= MacroDef::Types; break;
        case K_impl: d.gives |= MacroDef::Impl; break;
        case K_trait: d.gives |= MacroDef::Trait; break;
        case K_mod: case K_extern: d.gives |= MacroDef::Mod; break;
        case K_const: case K_static: d.gives |= MacroDef::Const; break;
        case K_use: d.gives |= MacroDef::Use; break;
        default: break;
      }
      const sv n = text(t[k]);
      if (n == "concat" && k > r.b + 1 && t[k - 1].kind == T_LBrace && t[k - 2].kind == T_Dollar) d.gives |= MacroDef::MakesNames;
      if (t[k].kw && t[k].kw < K_LastReserved) continue;
      if (k > r.b && t[k - 1].kind == T_Dollar) {
        if (k + 2 < r.e && t[k + 1].kind == T_Bang && Opens(t[k + 2].kind)) d.gives |= MacroDef::MakesNames;  // $callback! { .. }
        continue;
      }
      d.idents.push_back(Hash(Plain(n)));
      if (k + 2 >= r.e || t[k + 1].kind != T_Bang || !Opens(t[k + 2].kind) || n == d.name) continue;
      static constexpr sv kKnown[] = {"assert", "assert_eq", "assert_ne", "concat", "stringify", "debug_assert", "debug_assert_eq", "debug_assert_ne", "panic", "write", "writeln", "format", "format_args",
                                      "unreachable", "matches", "vec", "todo", "unimplemented", "compile_error", "include_str", "include_bytes", "line", "file", "column", "module_path", "env",
                                      "option_env", "cfg", "print", "println", "eprint", "eprintln", "dbg", "try", "assert_unsafe_precondition", "addr_of", "addr_of_mut", "ready"};
      if (std::find(std::begin(kKnown), std::end(kKnown), n) == std::end(kKnown) && std::find(d.calls.begin(), d.calls.end(), n) == d.calls.end()) d.calls.emplace_back(n);
    }
    if (ok) d.rules.push_back(std::move(r));
    else d.rules.push_back({{}, 1, 0});  // (it is there, but fits nothing)
  }
  std::sort(d.idents.begin(), d.idents.end());
  d.idents.erase(std::unique(d.idents.begin(), d.idents.end()), d.idents.end());
  d.idents.shrink_to_fit(), d.toks.shrink_to_fit(), d.rules.shrink_to_fit();
  return true;
}

// ---------------------------------------------------------------- where fragments end
// All of them give the index behind the fragment that starts at i, or kNone.
class Reader {
 public:
  Reader(const std::vector<MTok>& t, uint32_t e) : t_(t), e_(e) {}
  uint8_t K(uint32_t i) const { return i < e_ ? t_[i].kind : (uint8_t)T_End; }
  uint8_t W(uint32_t i) const { return i < e_ && t_[i].kind == T_Ident ? t_[i].kw : (uint8_t)0; }
  bool Name(uint32_t i) const { return K(i) == T_Ident && (!t_[i].kw || t_[i].kw > K_LastReserved) && t_[i].kw != K__; }
  uint32_t Behind(uint32_t i) const { return t_[i].mate + 1; }

  uint32_t Tt(uint32_t i) const {
    if (i >= e_ || Closes(t_[i].kind)) return kNone;
    if (Opens(t_[i].kind)) return Behind(i);
    if (t_[i].kind == T_Lt || t_[i].kind == T_Gt) {  // << <= <<= <- are one
      uint32_t k = i + 1;
      auto joint = [&](uint32_t j) { return j < e_ && !t_[j].space && t_[j].src == t_[j - 1].src && t_[j].pos == t_[j - 1].pos + t_[j - 1].len; };
      if (joint(k) && t_[k].kind == t_[i].kind) k++;
      if (joint(k) && t_[k].kind == T_Eq) k++;
      return k;
    }
    return i + 1;
  }

  uint32_t Angle(uint32_t i) const {  // <...>
    int depth = 0;
    while (i < e_) {
      const uint8_t k = t_[i].kind;
      if (Opens(k)) {
        i = Behind(i);
        continue;
      }
      if (k == T_Semi || k == T_FatArrow || Closes(k)) return kNone;
      if (k == T_Lt) depth++;
      i++;
      if (k == T_Gt && !--depth) return i;
    }
    return kNone;
  }

  uint32_t PathOf(uint32_t i, bool expr = false) const {
    if (K(i) == T_Lt) {
      i = Angle(i);
      if (i == kNone || K(i) != T_ColonColon) return kNone;
    }
    if (K(i) == T_ColonColon) i++;
    for (;;) {
      if (K(i) == X_Open && (t_[i].kw == MacroPat::Path || t_[i].kw == MacroPat::Type)) i = Behind(i);
      else if (Name(i) || W(i) == K_self || W(i) == K_Self || W(i) == K_super || W(i) == K_crate) i++;
      else return kNone;
      if (K(i) == T_ColonColon && (K(i + 1) == T_Lt || (!expr && K(i + 1) == T_LParen))) i++;
      else if (expr) goto next;
      if (K(i) == T_Lt) {
        i = Angle(i);
        if (i == kNone) return i;
      } else if (K(i) == T_LParen && !expr) {
        i = Behind(i);
        if (K(i) == T_Arrow) {
          i = Type(i + 1, false);
          if (i == kNone) return i;
        }
      }
    next:
      if (K(i) != T_ColonColon) return i;
      i++;
    }
  }

  uint32_t Bounds(uint32_t i) const {
    for (;;) {
      if (K(i) == T_Lifetime) {
        i++;
      } else if (K(i) == T_LParen) {
        i = Behind(i);
      } else if (W(i) == K_use && K(i + 1) == T_Lt) {
        i = Angle(i + 1);
      } else {
        if (W(i) == K_for && K(i + 1) == T_Lt) i = Angle(i + 1);
        if (i == kNone) return i;
        if (K(i) == T_Tilde) i++;
        if (K(i) == T_LBracket) i = Behind(i);
        if (W(i) == K_const || W(i) == K_async) i++;
        if (K(i) == T_Question) i++;
        i = PathOf(i);
      }
      if (i == kNone || K(i) != T_Plus) return i;
      i++;
    }
  }

  uint32_t Type(uint32_t i, bool plus = true) const {
    for (;;) {  // & * in front
      if (K(i) == T_Amp || K(i) == T_AndAnd) {
        i++, plus = false;
        if (K(i) == T_Lifetime) i++;
        if (W(i) == K_mut) i++;
      } else if (K(i) == T_Star && (W(i + 1) == K_const || W(i + 1) == K_mut)) {
        i += 2, plus = false;
      } else {
        break;
      }
    }
    switch (K(i)) {
      case T_LParen: case T_LBracket: return Behind(i);
      case T_Bang: return i + 1;
      case T_Lt: case T_ColonColon: break;
      case X_Open:
        if (t_[i].kw != MacroPat::Type && t_[i].kw != MacroPat::Path) return kNone;
        break;
      case T_Ident:
        switch (W(i)) {
          case K__: return i + 1;
          case K_impl: return Bounds(i + 1);
          case K_for: {
            const uint32_t z = K(i + 1) == T_Lt ? Angle(i + 1) : kNone;
            return z == kNone ? z : Type(z, plus);
          }
          case K_dyn:
            if (K(i + 1) == T_Ident || K(i + 1) == T_LParen || K(i + 1) == T_Lifetime || K(i + 1) == X_Open || K(i + 1) == T_Question || (K(i + 1) == T_ColonColon && t_[i + 1].space)) return Bounds(i + 1);
            break;
          case K_unsafe: case K_extern: case K_fn: {
            while (W(i) == K_unsafe || W(i) == K_extern || K(i) == T_String) i++;
            if (W(i) != K_fn || K(i + 1) != T_LParen) return kNone;
            i = Behind(i + 1);
            return K(i) == T_Arrow ? Type(i + 1, false) : i;
          }
          default: break;
        }
        break;
      default: return kNone;
    }
    i = PathOf(i);
    if (i == kNone) return i;
    if (K(i) == T_Bang && i + 1 < e_ && Opens(t_[i + 1].kind)) return Behind(i + 1);
    if (plus && K(i) == T_Plus) {
      const uint32_t z = Bounds(i + 1);
      return z == kNone ? i : z;
    }
    return i;
  }

  uint32_t Literal(uint32_t i) const {
    if (K(i) == X_Open) return t_[i].kw == MacroPat::Literal || t_[i].kw == MacroPat::Expr ? Behind(i) : kNone;
    if (K(i) == T_Minus) return K(i + 1) == T_Number ? i + 2 : kNone;
    if (K(i) == T_Number || K(i) == T_String || K(i) == T_Char || W(i) == K_true || W(i) == K_false) return i + 1;
    return kNone;
  }

  uint32_t Visibility(uint32_t i) const {
    if (K(i) == X_Open && t_[i].kw == MacroPat::Vis) return Behind(i);
    if (W(i) != K_pub) return i;
    i++;
    if (K(i) == T_LParen && (W(i + 1) == K_in || ((W(i + 1) == K_crate || W(i + 1) == K_self || W(i + 1) == K_super) && K(i + 2) == T_RParen))) return Behind(i);
    return i;
  }

  uint32_t Meta(uint32_t i) const {
    if (K(i) == X_Open) return t_[i].kw == MacroPat::Meta ? Behind(i) : kNone;
    if (W(i) == K_unsafe && K(i + 1) == T_LParen) return Behind(i + 1);
    i = PathOf(i, true);
    if (i == kNone) return i;
    if (i < e_ && Opens(t_[i].kind) && t_[i].kind != X_Open) return Behind(i);
    if (K(i) == T_Eq) return Expr(i + 1);
    return i;
  }

  uint32_t Expr(uint32_t i) const {
    const uint32_t b = i;
    switch (K(i)) {
      case T_Ident:
        switch (W(i)) {
          case K_as: case K_else: case K_enum: case K_extern: case K_fn: case K_impl: case K_in: case K_mod: case K_mut: case K_pub: case K_ref: case K_struct: case K_trait: case K_type:
          case K_use: case K_where: case K__: return kNone;
          default: break;
        }
        break;
      case X_Open:
        if (t_[i].kw == MacroPat::Vis || t_[i].kw == MacroPat::Meta || t_[i].kw == MacroPat::Type || t_[i].kw == MacroPat::Item || t_[i].kw == MacroPat::Pat || t_[i].kw == MacroPat::PatParam) return kNone;
        break;
      case T_Lifetime: case T_Number: case T_String: case T_Char: case T_LBrace: case T_LParen: case T_LBracket: case T_DotDot: case T_DotDotEq: case T_ColonColon: case T_Bang: case T_Lt: case T_Minus:
      case T_Star: case T_Amp: case T_AndAnd: case T_Bar: case T_OrOr: case T_Pound: break;
      default: return kNone;
    }
    bool prefix = true;  // a value comes next
    while (i < e_) {
      const uint8_t k = t_[i].kind;
      if (k == T_Comma || k == T_Semi || k == T_FatArrow || Closes(k)) break;
      if (Opens(k)) {
        i = Behind(i), prefix = false;
      } else if (prefix && k == T_Bar) {  // |a, b| x
        for (i++; i < e_ && t_[i].kind != T_Bar; i = Opens(t_[i].kind) ? Behind(i) : i + 1) {}
        i++;
      } else if (prefix && k == T_Lt) {
        i = Angle(i), prefix = false;
        if (i == kNone) return i;
      } else if (k == T_ColonColon && K(i + 1) == T_Lt) {
        i = Angle(i + 1);
        if (i == kNone) return i;
      } else if (k == T_Ident) {
        const uint8_t w = t_[i].kw;
        if (w == K_as) {
          i = Type(i + 1, false), prefix = false;
          if (i == kNone) return i;
          continue;
        }
        prefix = w == K_return || w == K_break || w == K_move || w == K_in || w == K_match || w == K_if || w == K_while || w == K_else || w == K_mut || w == K_unsafe || w == K_async || w == K_let || w == K_const;
        i++;
      } else {
        prefix = !(k == T_Number || k == T_String || k == T_Char || k == T_Lifetime || k == T_Question || k == T_Dot || k == T_ColonColon);
        i++;
      }
    }
    return i > b ? std::min(i, e_) : kNone;
  }

  uint32_t Pattern(uint32_t i, bool top) const {
    const uint32_t b = i;
    if (K(i) == T_Bar && top) i++;
    while (i < e_) {
      const uint8_t k = t_[i].kind;
      if (k == T_Comma || k == T_Semi || k == T_FatArrow || k == T_Eq || Closes(k) || (k == T_Bar && !top) || W(i) == K_if || W(i) == K_in) break;
      if (Opens(k)) i = Behind(i);
      else if (k == T_ColonColon && K(i + 1) == T_Lt) i = Angle(i + 1);
      else if (k == T_Lt) i = Angle(i);
      else i++;
      if (i == kNone) return i;
    }
    return i > b ? i : kNone;
  }

  // An item: where its first word is, the brace of its body (kNone: it has none) and its end.
  struct Item {
    uint32_t word = kNone, body = kNone, end = kNone;
    uint8_t kw = 0;  // K_macro: a call of a macro, its name ends at `bang`
    uint32_t bang = 0;
  };
  uint32_t Attrs(uint32_t i) const {
    while (K(i) == T_Pound) {
      const uint32_t k = K(i + 1) == T_Bang ? i + 2 : i + 1;
      if (K(k) != T_LBracket) break;
      i = Behind(k);
    }
    return i;
  }
  bool ItemAt(uint32_t i, Item& out) const {
    i = Visibility(Attrs(i));
    if (K(i) == X_Open && t_[i].kw == MacroPat::Item) {
      Item in;
      if (!Reader(t_, t_[i].mate).ItemAt(i + 1, in)) return false;
      out = in, out.end = Behind(i);
      return true;
    }
    out.word = i;
    uint8_t w = 0;
    for (;; i++) {
      w = W(i);
      if (w == K_unsafe || w == K_async || w == K_auto || w == K_safe || (w == K_default && K(i + 1) == T_Ident) || (K(i) == T_String && i > out.word)) continue;
      if (w == K_const && (W(i + 1) == K_fn || W(i + 1) == K_unsafe || W(i + 1) == K_async || W(i + 1) == K_extern || W(i + 1) == K_impl || W(i + 1) == K_trait || W(i + 1) == K_auto || W(i + 1) == K_safe)) continue;
      if (w == K_extern && W(i + 1) != K_crate && K(i + 1) != T_LBrace && !(K(i + 1) == T_String && K(i + 2) == T_LBrace)) continue;
      break;
    }
    out.kw = w;
    switch (w) {
      case K_fn: case K_struct: case K_enum: case K_union: case K_trait: case K_impl: case K_mod: case K_extern: {
        if (w == K_union && !Name(i + 1)) break;
        for (i++; i < e_; i++) {
          const uint8_t k = t_[i].kind;
          if (k == T_Semi) return out.end = i + 1, true;
          if (Closes(k)) return false;
          if (w == K_fn && k == X_Open && t_[i].kw == MacroPat::Block && K(i + 1) == T_LBrace) return out.body = i + 1, out.end = Behind(i), true;  // fn f() $body
          if (k == T_LBrace) {
            const uint8_t before = t_[i - 1].kind;
            if (before != T_Lt && before != T_Comma && before != T_Eq) return out.body = i, out.end = Behind(i), true;  // (else the value of a const parameter)
            if (before == T_Comma && (w == K_impl || w == K_trait || w == K_fn || w == K_struct || w == K_enum)) {  // where A: B, { }
              int depth = 0;
              for (uint32_t j = out.word; j < i; j = Opens(t_[j].kind) ? Behind(j) : j + 1) depth += t_[j].kind == T_Lt ? 1 : t_[j].kind == T_Gt ? -1 : 0;
              if (depth <= 0) return out.body = i, out.end = Behind(i), true;
            }
          }
          if (Opens(k)) i = t_[i].mate;
        }
        return w != K_fn && out.end != kNone;
      }
      case K_use: case K_type: case K_const: case K_static:
        for (i++; i < e_; i = Opens(t_[i].kind) ? Behind(i) : i + 1)
          if (t_[i].kind == T_Semi) return out.end = i + 1, true;
        return false;
      case K_macro_rules:
        if (K(i + 1) != T_Bang || K(i + 2) != T_Ident || i + 3 >= e_ || !Opens(t_[i + 3].kind)) break;
        out.body = i + 3, out.end = Behind(i + 3);
        if (K(out.end) == T_Semi) out.end++;
        return true;
      case K_macro:
        return false;
      default: break;
    }
    // name!(..);
    uint32_t k = i;
    if (K(k) == T_ColonColon) k++;
    while (K(k) == T_Ident && K(k + 1) == T_ColonColon) k += 2;
    if (K(k) != T_Ident || K(k + 1) != T_Bang) return false;
    out.kw = K_macro, out.word = i, out.bang = k + 1, k += 2;
    if (Name(k)) k++;
    if (k >= e_ || !Opens(t_[k].kind) || t_[k].kind == X_Open) return false;
    out.body = k, out.end = Behind(k);
    if (K(out.end) == T_Semi && t_[k].kind != T_LBrace) out.end++;
    return true;
  }

  uint32_t Fragment(MacroPat::Frag f, uint32_t i) const {
    if (f == MacroPat::Vis) return Visibility(i);
    if (i >= e_ || Closes(t_[i].kind)) return kNone;
    const uint8_t was = t_[i].kind == X_Open ? t_[i].kw : (uint8_t)MacroPat::None;
    if (was == f && f != MacroPat::Expr && f != MacroPat::Type && f != MacroPat::Path) return Behind(i);
    switch (f) {
      case MacroPat::Ident: return t_[i].kind == T_Ident && t_[i].kw != K__ && !t_[i].crate ? i + 1 : kNone;
      case MacroPat::Lifetime: return t_[i].kind == T_Lifetime ? i + 1 : kNone;
      case MacroPat::Literal: return Literal(i);
      case MacroPat::Tt: return Tt(i);
      case MacroPat::Block: return t_[i].kind == T_LBrace ? Behind(i) : kNone;
      case MacroPat::Meta: return Meta(i);
      case MacroPat::Path: return PathOf(i);
      case MacroPat::Type: return Type(i);
      case MacroPat::Expr: return Expr(i);
      case MacroPat::Pat: return Pattern(i, true);
      case MacroPat::PatParam: return Pattern(i, false);
      case MacroPat::Item: {
        Item x;
        return ItemAt(i, x) ? x.end : kNone;
      }
      case MacroPat::Stmt: {
        Item x;
        if (ItemAt(i, x) && x.kw != K_macro) return K(x.end - 1) == T_Semi ? x.end - 1 : x.end;
        if (W(i) != K_let) return Expr(i);
        while (i < e_ && t_[i].kind != T_Semi) i = Opens(t_[i].kind) ? Behind(i) : i + 1;
        return i;
      }
      default: return kNone;
    }
  }

 private:
  const std::vector<MTok>& t_;
  const uint32_t e_;
};

// What the variables of a pattern stand for.
struct Frame {
  struct Leaf {
    const string* name;
    uint32_t b, e;
    MacroPat::Frag frag;
  };
  std::vector<Leaf> leaves;
  std::vector<std::pair<const MacroPat*, std::vector<Frame>>> reps;
};

class Engine {
 public:
  Engine(const FindMacroFn& find, const std::atomic<bool>* cancel) : find_(find), cancel_(cancel) { srcs_.emplace_back(); }

  std::shared_ptr<Expansion> Run(const MacroCall& call, const std::shared_ptr<const MacroDef>& def) {
    full_ = call.full;
    srcs_.push_back(call.src);
    List in;
    if (!Tokens(call.src, 1, in, cancel_)) return nullptr;
    uint32_t open = 0;
    while (open < in.t.size() && !Opens(in.t[open].kind)) open++;
    if (open == in.t.size() || !Call(def, in.t, open, 0) || failed_) return nullptr;
    return Write(call);
  }

  std::shared_ptr<Expansion> RunBody(const MacroSrc& body, const string& head, const FindCallFn& find) {
    full_ = true, inBody_ = &find;
    srcs_.push_back(body);
    List in;
    if (!Tokens(body, 1, in, cancel_)) return nullptr;
    Body(in.t, 0, (uint32_t)in.t.size(), 0, nullptr);
    if (failed_ || !written_) return nullptr;
    MacroCall c;
    c.head = head;
    auto x = Write(c);
    if (x) x->calls = written_;
    return x;
  }

 private:
  bool Stop() { return failed_ || (cancel_ && *cancel_ && (failed_ = true)); }
  bool Take(size_t n) {
    used_ += n;
    if (used_ > limit_) failed_ = true;
    return !Stop();
  }

  sv Text(const MTok& t) const {
    if (!t.src) return sv(made_).substr(t.pos, t.len);
    const MacroSrc& s = srcs_[t.src];
    return sv(*s.text).substr(t.pos - s.base, t.len);
  }

  uint16_t SrcOf(const MacroDef& d) {
    for (size_t k = 1; k < srcs_.size(); k++)
      if (srcs_[k].text == d.src.text && srcs_[k].base == d.src.base) return (uint16_t)k;
    if (!d.src.text || srcs_.size() > 60000) return 0;
    srcs_.push_back(d.src);
    return (uint16_t)(srcs_.size() - 1);
  }

  bool Call(const std::shared_ptr<const MacroDef>& def, const std::vector<MTok>& v, uint32_t open, uint32_t depth) {
    if (depth > kMaxDepth || ++calls_ > (inBody_ ? kBodyCalls : kMaxCalls)) failed_ = true;
    if (Stop()) return false;
    if (std::find(defs_.begin(), defs_.end(), def) == defs_.end()) defs_.push_back(def);
    const uint32_t end = v[open].mate;
    for (const MacroRule& r : def->rules) {
      if (r.b > r.e) continue;
      Frame f;
      uint32_t i = open + 1;
      if (!Match(r.pat, v, i, end, f, 0) || i != end) {
        if (Stop()) return false;
        continue;
      }
      List out;
      std::vector<const Frame*> env{&f};
      std::vector<std::pair<size_t, size_t>> at;
      ctx_ = (uint8_t)(1 + times_++ % 255);
      if (!Give(*def, SrcOf(*def), r.b, r.e, v, env, at, out, 0) || !out.Whole()) return false;
      if (inBody_) Body(out.t, 0, (uint32_t)out.t.size(), depth + 1, def.get());
      else Items(out.t, 0, (uint32_t)out.t.size(), depth + 1, *def);
      return !failed_;
    }
    return false;
  }

  bool Match(const std::vector<MacroPat>& pats, const std::vector<MTok>& v, uint32_t& i, uint32_t e, Frame& f, int depth) {
    if (depth > (int)kMaxNest || Stop()) return false;
    const Reader r(v, e);
    for (const MacroPat& p : pats) {
      if (!Take(1)) return false;
      switch (p.k) {
        case MacroPat::Tok:
          if (i >= e || v[i].kind != p.tok.kind || Text(v[i]) != p.name) return false;
          i++;
          break;
        case MacroPat::Group: {
          if (i >= e || v[i].kind != p.tok.kind) return false;
          uint32_t k = i + 1;
          if (!Match(p.sub, v, k, v[i].mate, f, depth + 1) || k != v[i].mate) return false;
          i = v[i].mate + 1;
          break;
        }
        case MacroPat::Var: {
          const uint32_t z = r.Fragment(p.frag, i);
          if (z == kNone || z > e) return false;
          f.leaves.push_back({&p.name, i, z, p.frag});
          i = z;
          break;
        }
        case MacroPat::Rep: {
          std::vector<Frame> all;
          while (i < e && !(p.op == '?' && !all.empty())) {
            uint32_t k = i;
            if (p.sep && !all.empty()) {
              if (v[k].kind != p.tok.kind || Text(v[k]) != p.name) break;
              k++;
            }
            const uint32_t from = k;
            Frame one;
            if (!Match(p.sub, v, k, e, one, depth + 1) || k == from) break;
            all.push_back(std::move(one));
            i = k;
          }
          if (Stop() || (p.op == '+' && all.empty())) return false;
          f.reps.emplace_back(&p, std::move(all));
          break;
        }
      }
    }
    return true;
  }

  static const Frame::Leaf* LeafOf(const std::vector<const Frame*>& env, sv name) {
    for (size_t k = env.size(); k--;)
      for (auto& l : env[k]->leaves)
        if (*l.name == name) return &l;
    return nullptr;
  }
  static const std::vector<Frame>* RepOf(const std::vector<const Frame*>& env, sv name) {
    for (size_t k = env.size(); k--;)
      for (auto& [p, v] : env[k]->reps)
        if (std::find(p->vars.begin(), p->vars.end(), name) != p->vars.end()) return &v;
    return nullptr;
  }

  sv DefText(const MacroDef& d, const MTok& t) const { return t.src == MacroDef::kOwn ? sv(*d.src.text).substr(t.pos - d.src.base, t.len) : Text(t); }

  MTok Made(sv text, uint8_t kind) {
    MTok t;
    t.pos = (uint32_t)made_.size(), t.len = (uint32_t)text.size(), t.kind = kind, t.space = true;
    made_ += text;
    return t;
  }

  // The $x at `pos`, for a token that came through `next` before.
  uint16_t Via(uint16_t src, uint32_t pos, uint16_t next) {
    const uint64_t key = (uint64_t)pos << 32 | (uint32_t)src << 16 | next;
    if (key == viaKey_) return via_;
    auto [it, fresh] = viaAt_.try_emplace(key, (uint16_t)vias_.size());
    if (fresh) {
      if (vias_.size() >= 65000) return it->second = 0;
      vias_.push_back({pos, src, next});
    }
    viaKey_ = key;
    return via_ = it->second;
  }

  // What the tokens [b, e) of the definition give.
  bool Give(const MacroDef& d, uint16_t src, uint32_t b, uint32_t e, const std::vector<MTok>& v, std::vector<const Frame*>& env, std::vector<std::pair<size_t, size_t>>& at, List& out, int depth) {
    if (depth > (int)kMaxNest) return false;
    const auto& t = d.toks;
    auto own = [&](const MTok& x) {
      MTok y = x;
      if (y.src == MacroDef::kOwn) y.src = src;
      y.ctx = ctx_;
      return y;
    };
    for (uint32_t i = b; i < e;) {
      if (!Take(1)) return false;
      if (t[i].kind != T_Dollar || i + 1 >= e) {
        out.Put(own(t[i++]));
        continue;
      }
      const MTok& n = t[i + 1];
      if (n.kind == T_Dollar) {  // $$
        out.Put(own(n)), i += 2;
        continue;
      }
      if (n.kind == T_Ident) {
        if (n.kw == K_crate) {
          MTok c = own(n);
          c.crate = true, c.space = t[i].space;
          out.Put(c), i += 2;
          continue;
        }
        const Frame::Leaf* l = LeafOf(env, DefText(d, n));
        if (!l) {  // (of a macro that is defined here)
          out.Put(own(t[i])), out.Put(own(n)), i += 2;
          continue;
        }
        if (!Take(l->e - l->b)) return false;
        const uint16_t site = own(n).src;
        const bool wrap = l->e > l->b && l->frag != MacroPat::Ident && l->frag != MacroPat::Lifetime && l->frag != MacroPat::Tt && !(v[l->b].kind == X_Open && v[l->b].mate + 1 == l->e);
        MTok x;
        x.kind = X_Open, x.kw = l->frag;
        if (wrap) out.Put(x);
        for (uint32_t k = l->b; k < l->e; k++) {
          MTok y = v[k];
          if (k == l->b) y.space = t[i].space;
          y.via = Via(site, n.pos, y.via);
          out.Put(y);
        }
        x.kind = X_Close;
        if (wrap) out.Put(x);
        i += 2;
        continue;
      }
      if (n.kind == T_LBrace) {  // ${index()}
        const uint32_t z = n.mate;
        if (i + 3 >= z || t[i + 2].kind != T_Ident || t[i + 3].kind != T_LParen) return false;
        const sv f = DefText(d, t[i + 2]);
        const uint32_t a = i + 4, c = t[i + 3].mate;
        size_t up = 0;
        sv arg;
        for (uint32_t k = a; k < c; k++) {
          if (t[k].kind == T_Ident && arg.empty()) arg = DefText(d, t[k]);
          if (t[k].kind == T_Number) up = strtoul(string(DefText(d, t[k])).c_str(), nullptr, 10);
        }
        if (f == "index" || f == "len" || f == "length") {
          if (up >= at.size()) return false;
          const auto& [index, count] = at[at.size() - 1 - up];
          out.Put(Made(std::to_string(f == "index" ? index : count), T_Number));
        } else if (f == "count") {
          const std::vector<Frame>* r = RepOf(env, arg);
          if (!r) return false;
          out.Put(Made(std::to_string(r->size()), T_Number));
        } else if (f == "concat") {
          string s;
          for (uint32_t k = a; k < c; k++) {
            if (t[k].kind == T_Dollar || t[k].kind == T_Comma) continue;
            const Frame::Leaf* l = k > a && t[k - 1].kind == T_Dollar ? LeafOf(env, DefText(d, t[k])) : nullptr;
            sv part = l && l->e > l->b ? Text(v[v[l->b].kind == X_Open ? l->b + 1 : l->b]) : DefText(d, t[k]);
            if (part.size() > 1 && part.front() == '"') part = part.substr(1, part.size() - 2);
            s += Plain(part);
          }
          MTok m = Made(s, T_Ident);
          names_.push_back({m.pos, own(n).src, n.pos});
          out.Put(m);
        } else if (f != "ignore") {
          return false;
        }
        i = z + 1;
        continue;
      }
      if (n.kind != T_LParen) {
        out.Put(own(t[i++]));
        continue;
      }
      // $( .. ) sep op
      const uint32_t c = n.mate;
      uint32_t z = c + 1;
      auto op = [&](uint32_t k) { return k < e && (t[k].kind == T_Star || t[k].kind == T_Plus || t[k].kind == T_Question); };
      const MTok* sep = nullptr;
      if (op(z) && !(op(z + 1) && !t[z + 1].space)) z++;
      else if (op(z + 1)) sep = &t[z], z += 2;
      else return false;
      std::vector<const std::vector<Frame>*> lists;
      for (uint32_t k = i + 2; k < c; k++) {
        if (t[k].kind != T_Ident || t[k - 1].kind == T_Dot) continue;
        const bool var = t[k - 1].kind == T_Dollar || (t[k - 1].kind == T_LParen && k > i + 4 && t[k - 3].kind == T_LBrace && t[k - 4].kind == T_Dollar);  // $a, ${ignore(a)}
        if (!var || LeafOf(env, DefText(d, t[k]))) continue;
        if (const std::vector<Frame>* r = RepOf(env, DefText(d, t[k])); r && std::find(lists.begin(), lists.end(), r) == lists.end()) lists.push_back(r);
      }
      if (lists.empty()) {  // (of a macro that is defined here)
        for (; i < z; i++) out.Put(own(t[i]));
        continue;
      }
      const size_t count = lists[0]->size();
      for (auto* l : lists)
        if (l->size() != count) return false;
      for (size_t k = 0; k < count; k++) {
        if (k && sep) out.Put(own(*sep));
        for (auto* l : lists) env.push_back(&(*l)[k]);
        at.push_back({k, count});
        const bool ok = Give(d, src, i + 2, c, v, env, at, out, depth + 1);
        at.pop_back();
        env.resize(env.size() - lists.size());
        if (!ok) return false;
      }
      i = z;
    }
    return true;
  }

  // ---- items
  static bool KeepAttr(sv n) {
    return n == "cfg" || n == "cfg_attr" || n == "derive" || n == "derive_const" || n == "path" || n == "macro_use" || n == "macro_export" || n == "pin" || n.starts_with("proc_macro");
  }
  void Copy(const std::vector<MTok>& v, uint32_t b, uint32_t e) {
    for (uint32_t i = b; i < e;) {
      if (v[i].kind == T_Pound && i + 1 < e) {
        const uint32_t open = v[i + 1].kind == T_Bang && i + 2 < e ? i + 2 : i + 1;
        if (v[open].kind == T_LBracket && v[open].mate < e) {
          uint32_t k = open + 1;
          while (v[k].kind == X_Open) k++;
          if (open != i + 1 || !KeepAttr(Text(v[k]))) {
            i = v[open].mate + 1;
            continue;
          }
        }
      }
      out_.push_back(v[i++]);
    }
  }
  void Punct(sv s, uint8_t kind) {
    MTok t = Made(s, kind);
    out_.push_back(t);
  }

  // Writes out the items in [b, e) of what a call of `from` gave; the macros called there are expanded on the way.
  void Items(const std::vector<MTok>& v, uint32_t b, uint32_t e, uint32_t depth, const MacroDef& from) {
    if (depth > kMaxDepth + 40) failed_ = true;
    const Reader r(v, e);
    for (uint32_t i = b; i < e && !Stop();) {
      if (v[i].kind == T_Semi || v[i].kind == X_Close) {
        i++;
        continue;
      }
      if (v[i].kind == X_Open && v[i].kw != MacroPat::Vis) {
        i++;
        continue;
      }
      Reader::Item x;
      if (!r.ItemAt(i, x) || x.end > e || x.end <= i) {
        i = Opens(v[i].kind) ? v[i].mate + 1 : i + 1;  // (no item)
        continue;
      }
      if (!Take(x.end - i)) return;
      switch (x.kw) {
        case K_fn:
          if (x.body == kNone || full_) {
            Copy(v, i, x.end);
          } else {
            Copy(v, i, x.body + 1);
            Punct("}", T_RBrace);
          }
          break;
        case K_impl: case K_trait: case K_mod: case K_extern:
          if (x.body == kNone) {
            Copy(v, i, x.end);
          } else {
            Copy(v, i, x.body + 1);
            Items(v, x.body + 1, v[x.body].mate, depth + 1, from);
            out_.push_back(v[v[x.body].mate]);
          }
          break;
        case K_const: case K_static: {
          uint32_t eq = x.word;
          while (eq < x.end && v[eq].kind != T_Eq) eq = Opens(v[eq].kind) ? v[eq].mate + 1 : v[eq].kind == T_Lt ? AngleOr(r, eq) : eq + 1;
          if (eq + 1 < x.end && Text(v[x.word + 1]) == "_" && v[eq + 1].kind == T_LBrace) {  // const _: () = { impl ..; }: the names in it stay there
            Copy(v, i, x.word);
            Punct("mod", T_Ident), Punct("__const_" + std::to_string(out_.size()), T_Ident), Punct("{", T_LBrace);
            for (const char* s : {"use", "super"}) Punct(s, T_Ident);
            Punct("::*", T_ColonColon), Punct(";", T_Semi);
            Items(v, eq + 2, v[eq + 1].mate, depth + 1, from);
            Punct("}", T_RBrace);
            break;
          }
          if (eq < x.end && x.end - eq > 24 && !full_) {
            Copy(v, i, eq);
            Punct(";", T_Semi);
          } else {
            Copy(v, i, x.end);
          }
          break;
        }
        case K_macro_rules: {
          LocalMacro(v, x.body);
          break;
        }
        case K_macro: Nested(v, i, x, depth, from); break;
        default: Copy(v, i, x.end);
      }
      i = x.end;
    }
  }
  static uint32_t AngleOr(const Reader& r, uint32_t i) {
    const uint32_t z = r.Angle(i);
    return z == kNone ? i + 1 : z;
  }

  void Nested(const std::vector<MTok>& v, uint32_t i, const Reader::Item& x, uint32_t depth, const MacroDef& from) {
    std::vector<string> path;
    const wstring* crate = nullptr;
    for (uint32_t k = x.word; k < x.bang; k++) {
      if (v[k].kind != T_Ident) continue;
      if (v[k].crate && path.empty() && !crate) crate = &srcs_[v[k].src].path;
      else path.emplace_back(Text(v[k]));
    }
    const string name = path.empty() ? string() : path.back();
    const bool own = name == "cfg_if" || name == "cfg_select" || name == "include" || name == "lazy_static" || name.ends_with("thread_local");  // (the parser reads these)
    std::shared_ptr<const MacroDef> d;
    if (!own && !path.empty()) {
      if (auto it = local_.find(name); it != local_.end() && path.size() == 1) d = it->second;
      else if (from.name == name && path.size() == 1) d = Again(from);
      if (!d) d = find_(path, crate, from);
    }
    if (d) {
      // #[cfg(..)] in front of the call is about all of it
      uint32_t cfg = kNone;
      for (uint32_t k = i; k < x.word && v[k].kind == T_Pound; k = v[k + 1].mate + 1) {
        uint32_t w = k + 2;
        while (v[w].kind == X_Open) w++;
        if (v[k + 1].kind != T_LBracket) break;
        if (Text(v[w]) == "cfg") cfg = k;
      }
      const size_t mark = out_.size();
      if (cfg != kNone) {
        Punct("cfg_if", T_Ident), Punct("!", T_Bang), Punct("{", T_LBrace), Punct("if", T_Ident);
        for (uint32_t k = cfg; k <= v[cfg + 1].mate; k++) out_.push_back(v[k]);
        Punct("{", T_LBrace);
      }
      if (Call(d, v, x.body, depth + 1)) {
        if (cfg != kNone) Punct("}", T_RBrace), Punct("}", T_RBrace);
        return;
      }
      if (failed_) return;
      out_.resize(mark);
    }
    if (x.end - i < 5000) Copy(v, i, x.end);
  }
  std::shared_ptr<const MacroDef> LocalMacro(const std::vector<MTok>& v, uint32_t body) {
    auto d = std::make_shared<MacroDef>();
    List l;
    for (uint32_t k = body; k <= v[body].mate; k++) l.Put(v[k]);
    d->toks = std::move(l.t), d->name = Text(v[body - 1]);
    return ReadRules(*d, [this](const MTok& t) { return Text(t); }) ? local_[d->name] = d : nullptr;
  }

  // ---- the bodies of functions
  // The ! of a call whose name starts at i; kNone: there is none
  static uint32_t BangOf(const Reader& r, uint32_t i) {
    if (r.K(i) == T_ColonColon) i++;
    while (r.K(i) == T_Ident && r.K(i + 1) == T_ColonColon && r.K(i + 2) == T_Ident) i += 2;
    const uint8_t open = r.K(i + 2);
    return r.Name(i) && r.K(i + 1) == T_Bang && Opens(open) && open != X_Open ? i + 1 : kNone;
  }

  // Copies [b, e), with what the calls of macros in it give in their place: as they are where a statement stands, in parentheses elsewhere.
  void Body(const std::vector<MTok>& v, uint32_t b, uint32_t e, uint32_t depth, const MacroDef* from) {
    if (depth > kMaxDepth + 40) failed_ = true;
    const Reader r(v, e);
    bool start = true;  // a statement can start here
    auto copy = [&](uint32_t to) { out_.insert(out_.end(), v.begin() + b, v.begin() + to), b = to; };
    while (b < e && !Stop()) {
      const MTok& t = v[b];
      if (t.kind == T_Pound) {
        const uint32_t open = r.K(b + 1) == T_Bang ? b + 2 : b + 1;
        if (r.K(open) == T_LBracket) {
          copy(v[open].mate + 1);
          continue;
        }
      }
      if (t.kind == T_Ident && t.kw == K_macro_rules && r.K(b + 1) == T_Bang && r.K(b + 2) == T_Ident && b + 3 < e && Opens(v[b + 3].kind)) {
        LocalMacro(v, b + 3);
        copy(v[b + 3].mate + 1);
        start = true;
        continue;
      }
      if (t.kind == T_Ident || t.kind == T_ColonColon)
        if (const uint32_t bang = BangOf(r, b); bang != kNone) {
          if (WriteCall(v, b, bang, e, start, depth, from)) b = v[bang + 1].mate + 1, start = v[b - 1].kind == T_RBrace;
          else copy(bang + 1), start = false;
          continue;
        }
      out_.push_back(t), b++;
      if (t.kind == X_Open) start = start && (t.kw == MacroPat::Stmt || t.kw == MacroPat::Item || t.kw == MacroPat::Block);
      else if (t.kind != X_Close) start = t.kind == T_Semi || t.kind == T_LBrace || t.kind == T_RBrace;
    }
  }

  bool WriteCall(const std::vector<MTok>& v, uint32_t i, uint32_t bang, uint32_t e, bool start, uint32_t depth, const MacroDef* from) {
    if (used_ > kBodiesTokens && !depth) return false;
    std::vector<string> path;
    const wstring* crate = nullptr;
    for (uint32_t k = i; k < bang; k++) {
      if (v[k].kind != T_Ident) continue;
      if (v[k].crate && path.empty() && !crate) crate = &srcs_[v[k].src].path;
      else path.emplace_back(Text(v[k]));
    }
    if (path.empty()) return false;
    const string& name = path.back();
    if (name == "cfg_if" || name == "cfg_select" || name == "include" || name == "lazy_static" || name == "thread_local") return false;  // (the parser reads these)
    std::shared_ptr<const MacroDef> d;
    if (path.size() == 1 && !crate) {
      if (auto it = local_.find(name); it != local_.end()) d = it->second;
      else if (from && from->name == name) d = Again(*from);
    }
    if (!d) d = (*inBody_)(path, crate, from, v[bang - 1].pos);
    if (!d) return false;
    const uint32_t open = bang + 1;
    uint32_t n = v[open].mate + 1;
    while (n < e && v[n].kind == X_Close) n++;
    const uint8_t next = n < e ? v[n].kind : (uint8_t)T_End;
    const bool brace = v[open].kind == T_LBrace, end = next == T_Semi || next == T_RBrace || next == T_End;
    const bool stmt = start && (end || (brace && next != T_Dot && next != T_Question));
    const size_t mark = out_.size();
    if (!depth) limit_ = used_ + kBodyTokens, calls_ = 0;
    if (!stmt) Punct("(", T_LParen);
    const size_t first = out_.size();
    const bool ok = Call(d, v, open, depth + 1);
    if (!depth) limit_ = kMaxTokens;
    if (!ok) {
      if (cancel_ && *cancel_) return false;
      out_.resize(mark);
      if (!depth) failed_ = false;  // (too much of it: this one is left as it is)
      return false;
    }
    if (!stmt) {
      while (out_.size() > first && out_.back().kind == T_Semi) out_.pop_back();
      Punct(")", T_RParen);
    } else if (!end && out_.size() > first && out_.back().kind != T_Semi && out_.back().kind != T_RBrace) {
      Punct(";", T_Semi);
    }
    written_++;
    return true;
  }

  std::shared_ptr<const MacroDef> Again(const MacroDef& d) const {
    for (auto& x : defs_)
      if (x.get() == &d) return x;
    return nullptr;
  }

  // ---- the text
  std::shared_ptr<Expansion> Write(const MacroCall& call) {
    auto x = std::make_shared<Expansion>();
    string s;
    s.reserve(out_.size() * 5 + call.head.size() + 8);
    if (!call.head.empty()) {
      if (!inBody_) x->runs.push_back({0, call.headPos, 1});
      s += call.head, s += " {\n";
    }
    auto word = [](uint8_t k) { return k == T_Ident || k == T_Number || k == T_Lifetime || k == T_String || k == T_Char; };
    const MTok* last = nullptr;
    int depth = 0;
    auto sign = [](char c) { return c && strchr("+-*/%^&|=<>!.:?", c); };
    for (auto& t : out_) {
      if (t.kind == X_Open || t.kind == X_Close) {
        if (full_ && t.kw == MacroPat::Expr) s += t.kind == X_Open ? '(' : ')', last = nullptr;  // $a * 2 with a + b
        continue;
      }
      const bool joined = last && last->src == t.src && last->pos + last->len == t.pos;
      const bool words = last && word(last->kind) && word(t.kind);
      const bool gap = last && (words || (!joined && (t.space || (word(last->kind) == word(t.kind) && last->kind != T_LParen && t.kind != T_RParen && t.kind != T_Comma && t.kind != T_Semi))) || (full_ && !joined && !s.empty() && sign(s.back()) && sign(Text(t).empty() ? 0 : Text(t)[0])));
      if (gap) s += ' ';
      const uint32_t at = (uint32_t)s.size();
      if (t.crate) {
        s += kCratePrefix, s += std::to_string(t.src);
      } else {
        s += Text(t);
      }
      if (t.src) {
        x->runs.push_back({at, t.pos, t.src, t.ctx});
      } else {
        for (auto& n : names_)
          if (n.at == t.pos) x->runs.push_back({at, n.pos, n.src});
      }
      for (uint16_t k = t.via; k; k = vias_[k].next) x->vias.push_back({at, vias_[k].pos, vias_[k].src});
      if (t.kind == T_LBrace) depth++;
      if (t.kind == T_RBrace) depth--;
      if (t.kind == T_Semi || (t.kind == T_RBrace && depth <= 1)) s += '\n';
      last = &t;
      if (s.size() > kMaxText) return nullptr;
    }
    if (!call.head.empty()) s += "}\n";
    s.shrink_to_fit();
    x->text = std::make_shared<const string>(std::move(s));
    for (auto& k : srcs_) x->srcs.push_back(k.path);
    x->defs = std::move(defs_);
    return x;
  }

  struct MadeName {  // a name put together, and where that is done
    uint32_t at;
    uint16_t src;
    uint32_t pos;
  };
  struct ViaSite {
    uint32_t pos;
    uint16_t src, next;  // next: 0: no other
  };
  std::vector<ViaSite> vias_{{}};
  std::unordered_map<uint64_t, uint16_t> viaAt_;
  uint64_t viaKey_ = 0;
  uint16_t via_ = 0;
  bool full_ = false;
  const FindMacroFn& find_;
  const std::atomic<bool>* cancel_;
  std::vector<MacroSrc> srcs_;
  string made_;
  std::vector<MadeName> names_;
  std::vector<MTok> out_;
  std::vector<std::shared_ptr<const MacroDef>> defs_;
  std::unordered_map<string, std::shared_ptr<const MacroDef>> local_;
  size_t used_ = 0, limit_ = kMaxTokens;
  uint32_t calls_ = 0, times_ = 0, written_ = 0;
  uint8_t ctx_ = 0;
  const FindCallFn* inBody_ = nullptr;  // see ExpandBody
  bool failed_ = false;
};

}  // namespace

std::shared_ptr<const MacroDef> ReadMacro(MacroSrc src, sv name) {
  auto d = std::make_shared<MacroDef>();
  d->name = name, d->src = std::move(src);
  List l;
  if (!Tokens(d->src, MacroDef::kOwn, l, nullptr)) return nullptr;
  d->toks = std::move(l.t);
  const MacroDef& c = *d;
  if (!ReadRules(*d, [&c](const MTok& t) { return sv(*c.src.text).substr(t.pos - c.src.base, t.len); })) return nullptr;
  return d;
}

static size_t BytesOf(const std::vector<MacroPat>& v) {
  size_t n = v.capacity() * sizeof(MacroPat);
  for (auto& p : v) n += BytesOf(p.sub) + p.vars.capacity() * sizeof(string);
  return n;
}
size_t MacroDef::Bytes() const {
  size_t n = 300 + toks.capacity() * sizeof(MTok) + idents.capacity() * 4 + rules.capacity() * sizeof(MacroRule) + calls.capacity() * sizeof(string) + (src.text ? src.text->capacity() : 0);
  for (auto& r : rules) n += BytesOf(r.pat);
  return n;
}

const Expansion::Run* Expansion::At(uint32_t at) const {
  auto it = std::lower_bound(runs.begin(), runs.end(), at, [](const Run& r, uint32_t p) { return r.at < p; });
  return it != runs.end() && it->at == at ? &*it : nullptr;
}

const Expansion::Run* Expansion::Around(uint32_t at) const {
  auto it = std::upper_bound(runs.begin(), runs.end(), at, [](uint32_t p, const Run& r) { return p < r.at; });
  return it == runs.begin() ? nullptr : &*--it;
}

void Expansion::Find(const wstring& path, uint32_t pos, std::vector<uint32_t>& ats) const {
  std::vector<bool> in(srcs.size());
  for (size_t k = 1; k < srcs.size(); k++) in[k] = IEq(srcs[k], path);
  for (auto* v : {&runs, &vias})
    for (auto& r : *v)
      if (r.pos == pos && r.src < in.size() && in[r.src]) ats.push_back(r.at);
  std::sort(ats.begin(), ats.end());
  ats.erase(std::unique(ats.begin(), ats.end()), ats.end());
}

void Expansion::Keep(const Unit& u) {
  std::vector<Run> v;
  auto put = [&](uint32_t at) {
    if (const Run* r = At(at)) v.push_back(*r);
  };
  for (auto& d : u.decls) {
    if (d.kind == DeclKind::Param || d.kind == DeclKind::TypeParam) continue;
    put(d.span.pos);
    if (d.nameSpan.len) put(d.nameSpan.pos);
    else if (IsImpl(d) && d.type) put(u.types[d.type].nameSpan.len ? u.types[d.type].nameSpan.pos : u.types[d.type].span.pos);
  }
  std::sort(v.begin(), v.end(), [](const Run& a, const Run& b) { return a.at < b.at; });
  v.erase(std::unique(v.begin(), v.end(), [](const Run& a, const Run& b) { return a.at == b.at; }), v.end());
  v.shrink_to_fit();
  runs = std::move(v);
  std::erase_if(vias, [&](const Run& r) { return !At(r.at); });
  vias.shrink_to_fit();
}

size_t Expansion::Bytes() const {
  size_t n = 300 + (text ? text->capacity() : 0) + (runs.capacity() + vias.capacity()) * sizeof(Run) + srcs.capacity() * sizeof(wstring) + defs.capacity() * 16;
  for (auto& s : srcs) n += s.capacity() * 2;
  return n;
}

std::shared_ptr<Expansion> Expand(const MacroCall& call, const std::shared_ptr<const MacroDef>& def, const FindMacroFn& find, const std::atomic<bool>* cancel) {
  if (!def || !call.src.text) return nullptr;
  Engine e(find, cancel);
  return e.Run(call, def);
}

std::shared_ptr<Expansion> ExpandBody(const MacroSrc& body, const string& head, const FindCallFn& find, const std::atomic<bool>* cancel) {
  static const FindMacroFn none;
  Engine e(none, cancel);
  return e.RunBody(body, head, find);
}

}  // namespace lang::rust
