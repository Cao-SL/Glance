// Types: looking ahead for them, telling template arguments from less-than, and making the type nodes.
#include "parser.h"

namespace lang::cpp {

// ---------------------------------------------------------------- names
bool Parser::AllCaps(std::string_view s) {
  bool up = false;
  for (char c : s) {
    if (c >= 'a' && c <= 'z') return false;
    up |= c >= 'A' && c <= 'Z';
  }
  return up && s.size() > 1;
}

// Goes over the tokens once and notes the names that stand where only a type can.
void Parser::Learn() {
  learned_ = true;
  hint_.assign(u_.atoms.size() + 1, 0);
  auto mark = [&](uint32_t i, uint8_t bit) {
    if (toks_[i].kind == T_Ident) hint_[toks_[i].aux] |= bit;
  };
  for (uint32_t i = 0; i < n_; i++) {
    const Token &t = toks_[i], &n = toks_[i + 1];
    if (t.kind == T_Keyword) {
      switch (t.kw) {
        case K_struct: case K_class: case K_union: case K_enum: case K_typename: case K_concept: {
          uint32_t k = i + 1;
          if (t.kw == K_concept) mark(k, N_Concept);
          while (toks_[k].kind == T_Ident && toks_[k + 1].kind == T_Ident && k < i + 4) k++;
          mark(k, N_Type);
          if (k > i + 1 && toks_[k + 1].kind != T_LBrace && toks_[k + 1].kind != T_Colon) mark(i + 1, N_Type);  // struct a b;
          break;
        }
        case K_using:
          if (toks_[i + 2].kind == T_Eq) mark(i + 1, N_Type);
          break;
        case K_new:
          mark(i + 1, N_Used);
          break;
        case K_const:
          if (n.kind == T_Ident && (toks_[i + 2].kind == T_Ident || toks_[i + 2].kind == T_Star || toks_[i + 2].kind == T_Amp)) mark(i + 1, N_Used);
          break;
        case K_template: {
          if (n.kind != T_Lt) break;
          uint32_t k = i + 2, z = std::min(i + 300, n_);
          for (int depth = 1; k < z && depth; k++) depth += toks_[k].kind == T_Lt ? 1 : toks_[k].kind == T_Gt ? -1 : 0;
          for (z = std::min(k + 48, n_); k < z; k++) {
            uint8_t d = toks_[k].kind;
            if (d == T_LParen || d == T_LBrace || d == T_Semi || d == T_Eq || (d == T_Colon && toks_[k - 1].kind == T_Ident)) break;
          }
          if (k < z && k > i + 2) mark(k - 1, N_Template);
          break;
        }
        case K_typedef: {
          uint32_t k = i + 1, z = std::min(i + 512, n_);
          for (; k < z && toks_[k].kind != T_Semi; k++) {
            uint8_t d = toks_[k].kind;
            if (d == T_LParen && toks_[k + 1].kind == T_Star && toks_[k + 2].kind == T_Ident) mark(k + 2, N_Type);
            if (d == T_LBrace || d == T_LParen || d == T_LBracket) {
              if (toks_[k].flags & TF_Unmatched) break;
              k = toks_[k].aux;
              continue;
            }
            uint8_t e = toks_[k + 1].kind;
            if (d == T_Ident && (e == T_Semi || e == T_Comma || e == T_LBracket)) mark(k, N_Type);
          }
          break;
        }
      }
      continue;
    }
    if (t.kind != T_Ident) continue;
    switch (n.kind) {
      case T_Ident:
        if (!(n.flags & TF_NewLine) && !(n.kw > K_LastReserved) && !Caps(i)) hint_[t.aux] |= N_Used;
        break;
      case T_Keyword:
        if (n.kw == K_const) hint_[t.aux] |= N_Used;
        break;
      case T_Star:
      case T_Amp: {
        uint8_t e = toks_[i + 2].kind;
        if (e == T_RParen || e == T_Gt || e == T_Star) hint_[t.aux] |= N_Used;
        break;
      }
      case T_Gt:
        if (i && toks_[i - 1].kind == T_Lt) hint_[t.aux] |= N_Used;
        break;
    }
  }
}

// ---------------------------------------------------------------- what can stand anywhere in a declaration
static int AttrKw(uint8_t kw) {  // 1: a word, 2: with ( ... ) behind it
  switch (kw) {
    case K___cdecl: case K___stdcall: case K___fastcall: case K___thiscall: case K___vectorcall: case K___clrcall:
    case K___restrict: case K___restrict__: case K___unaligned: case K___ptr64: case K___ptr32: case K___sptr: case K___uptr:
    case K___extension__:
      return 1;
    case K___declspec: case K___attribute__: case K_alignas: case K__Alignas: case K___pragma: case K__Pragma: return 2;
  }
  return 0;
}

// Annotations (_In_, _Out_writes_(n), __in_ecount(n)), calling conventions, export macros.
bool Parser::IsNoise(uint32_t i) const {
  const Token& t = toks_[i];
  if (t.kind != T_Ident) return false;
  const uint8_t next = toks_[i + 1].kind;
  if (next == T_Semi || next == T_Eq) return false;  // a name
  if (t.kw) return t.kw > K_LastReserved && t.kw < K_LastNoise;
  std::string_view s = Text(i);
  const bool word = next == T_Ident || next == T_Keyword || next == T_LParen || next == T_ColonColon;
  if (!word && (next != T_Star || !s.starts_with("__"))) return false;
  if (s[0] == '_') {
    if (s.size() < 4) return false;
    if (s[1] >= 'A' && s[1] <= 'Z' && s.back() == '_') {
      if (toks_[i + 1].kind != T_LParen) return true;
      const Token& n = toks_[Behind(i + 1)];  // void _Internal_acquires_lock_(void*);
      return n.kind != T_Semi && n.kind != T_LBrace && n.kind != T_Comma && n.kind != T_Colon && n.kind != T_Eq && !Res(n, K_noexcept);
    }
    return s[1] == '_' && (s.starts_with("__in_") || s.starts_with("__out_") || s.starts_with("__inout_") || s.starts_with("__deref_") ||
                           s.starts_with("__drv_") || s.starts_with("__RPC_") || (next == T_LParen && s.starts_with("__success")));
  }
  if (s.size() < 5 || next == T_LParen || !(s.ends_with("API") || s.ends_with("EXPORT") || s.ends_with("INLINE")) || !AllCaps(s)) return false;
  return true;
}

bool Parser::NoiseArgs(uint32_t i) const {  // the ( ... ) behind such a word belongs to it
  uint8_t kw = toks_[i].kw;
  return kw ? kw == K_DECLSPEC_UUID || kw == K_DECLSPEC_XFGVIRT || kw == K_DECLSPEC_DEPRECATED || kw == K__declspec || kw == K___cxa_noexcept : Text(i)[0] == '_';
}

uint32_t Parser::SkipNoise(uint32_t i) const {
  for (;;) {
    const Token& t = toks_[i];
    if (t.kind == T_LBracket && toks_[i + 1].kind == T_LBracket) {
      uint32_t z = BehindPair(i);
      if (!z) return i;
      i = z;
    } else if (t.kind == T_Keyword && AttrKw(t.kw)) {
      i++;
      if (AttrKw(t.kw) == 2 && toks_[i].kind == T_LParen) i = Behind(i);
    } else if (t.kind == T_Ident && IsNoise(i)) {
      i++;
      if (toks_[i].kind == T_LParen && NoiseArgs(i - 1)) i = Behind(i);
    } else {
      return i;
    }
  }
}

void Parser::ParseAttributes() {
  for (;;) {
    const Token& t = Cur();
    if (t.kind == T_LBracket && T(1).kind == T_LBracket) {
      uint32_t z = BehindPair(i_);
      if (!z) return;
      i_ = z;
    } else if (t.kind == T_Keyword && AttrKw(t.kw)) {
      Next();
      if (AttrKw(t.kw) == 2 && Is(T_LParen)) {
        if (t.kw == K_alignas || t.kw == K__Alignas) ParseMacroArgs();
        else i_ = Behind(i_);
      }
    } else if (t.kind == T_Ident && IsNoise(i_)) {
      if (bodies_) NameAt(i_);
      Next();
      if (Is(T_LParen) && NoiseArgs(i_ - 1)) ParseMacroArgs();
    } else {
      return;
    }
  }
}

// ( ... ) behind a macro: anything can be in it.
void Parser::ParseMacroArgs() {
  quiet_++;
  Upto(Behind(i_), [&] {
    Next();
    size_t base = scratch_.size();
    ParseArgs(T_RParen);
    scratch_.resize(base);
  });
  quiet_--;
}

// ---------------------------------------------------------------- looking ahead
Parser::Scan Parser::ScanName(uint32_t i, int depth) {
  Scan s;
  uint32_t k = i;
  if (IsPrefix(toks_[k].kw) && toks_[k + 1].kind == T_Ident) k++, s.dotted = true;
  if (toks_[k].kind == T_ColonColon) k++, s.dotted = true;
  for (;;) {
    if (Res(toks_[k], K_template)) k++;
    if (toks_[k].kind != T_Ident) {
      if (s.name) s.end = k - 1;  // at the "::" of ::*, ::~, ::operator
      return s;
    }
    s.name = k++;
    s.generic = false;
    if (toks_[k].kind == T_Lt && IsArgs(k, depth)) k = toks_[k].aux + 1, s.generic = true;
    if (toks_[k].kind != T_ColonColon) break;
    s.dotted = true;
    k++;
  }
  s.end = k;
  return s;
}

Parser::Scan Parser::ScanType(uint32_t i, bool abstract, int depth) {
  Scan s;
  if (depth > 12) return s;
  uint32_t k = i;
  bool base = false, prim = false;
  auto name = [&](uint32_t at) {
    Scan n = ScanName(at, depth);
    if (!n.end) return false;
    k = n.end, s.name = n.name, s.generic = n.generic, s.dotted |= n.dotted;
    return base = true;
  };
  for (;;) {
    const Token& t = toks_[k];
    if (t.kind == T_Keyword) {
      switch (t.kw) {
        case K_const: case K_volatile: case K___const: case K___volatile__: case K_register:
          s.certain = true, k++;
          continue;
        case K_typename:
          if (base) break;
          s.certain = true;
          if (Res(toks_[k + 1], K_decltype)) {
            k++;
            continue;
          }
          if (!name(k + 1)) return {};
          continue;
        case K_struct: case K_class: case K_union: case K_enum: {
          if (base) break;
          s.certain = true;
          uint32_t e = SkipNoise(k + 1);
          if (t.kw == K_enum && (Res(toks_[e], K_class) || Res(toks_[e], K_struct))) e++;
          if (toks_[e].kind == T_Ident || toks_[e].kind == T_ColonColon) {
            if (!name(e)) return {};
          } else if (toks_[e].kind != T_LBrace) {
            return {};
          }
          if (!base) k = e;
          if (toks_[k].kind == T_LBrace && abstract) {
            if (!BehindPair(k)) return {};
            k = BehindPair(k);
          }
          base = true;
          continue;
        }
        case K_auto:
          if (base) break;
          base = s.certain = true, k++;
          continue;
        case K_decltype: case K_typeof: case K___typeof__: case K__Atomic: {
          if (base) break;
          s.certain = true;
          if (toks_[k + 1].kind != T_LParen) {
            if (t.kw != K__Atomic) return {};
            k++;
            continue;
          }
          uint32_t z = BehindPair(k + 1);
          if (!z) return {};
          k = z, base = true;
          if (toks_[k].kind == T_ColonColon && !name(k)) return {};
          continue;
        }
        default:
          if (IsPrimKw(t.kw)) {
            if (base && !prim) break;
            base = prim = s.certain = true, k++;
            continue;
          }
          if (AttrKw(t.kw)) {
            k = SkipNoise(k);
            continue;
          }
      }
      break;
    }
    if (t.kind == T_LBracket && toks_[k + 1].kind == T_LBracket) {
      uint32_t e = SkipNoise(k);
      if (e == k) break;
      k = e;
      continue;
    }
    if (base || (t.kind != T_Ident && t.kind != T_ColonColon)) break;
    if (IsNoise(k)) {
      uint32_t e = SkipNoise(k);
      if (toks_[e].kind == T_Ident || toks_[e].kind == T_Keyword || toks_[e].kind == T_ColonColon) {
        k = e;
        continue;
      }
    }
    if (!name(k)) return {};
  }
  if (!base) return {};
  for (;;) {
    const Token& t = toks_[k];
    switch (t.kind) {
      case T_Star: case T_Amp: case T_AndAnd:
        if (t.kw) break;  // "and"
        s.pointer = true, k++;
        continue;
      case T_Keyword:
        if (t.kw == K_const || t.kw == K_volatile || t.kw == K___const) s.certain = true, k++;
        else if (AttrKw(t.kw) == 1) k++;
        else break;
        continue;
      case T_ColonColon:
        if (toks_[k + 1].kind != T_Star) break;
        s.pointer = true, k += 2;
        continue;
      case T_Ident:
        if (IsNoise(k) && (Res(toks_[k + 1], K_const) || toks_[k + 1].kind == T_Star || toks_[k + 1].kind == T_Amp || toks_[k + 1].kind == T_Ident)) {
          k++;
          continue;
        }
        if (s.certain && toks_[k - 1].kind == T_Star && toks_[k + 1].kind == T_RParen && Caps(k)) {  // void * POINTER_32
          k++;
          continue;
        }
        if (s.certain && toks_[k + 1].kind == T_Star && Caps(k)) {  // char _CONST_RETURN*
          k++;
          continue;
        }
        if (toks_[k + 1].kind == T_ColonColon || toks_[k + 1].kind == T_Lt) {  // C::*
          Scan n = ScanName(k, depth);
          if (n.end && toks_[n.end].kind == T_ColonColon && toks_[n.end + 1].kind == T_Star) {
            s.pointer = true, k = n.end + 2;
            continue;
          }
        }
        break;
      case T_LBracket:
        if (!abstract || !BehindPair(k)) break;
        if (toks_[k + 1].kind == T_RBracket) s.certain = true;
        k = BehindPair(k);
        continue;
      case T_LParen: {
        uint32_t z = abstract ? BehindPair(k) : 0;
        if (!z) break;
        uint32_t u = SkipNoise(k + 1);
        uint8_t c = toks_[u].kind;
        bool ptr = c == T_Star || c == T_Amp || c == T_AndAnd || c == T_Caret;
        if (!ptr && c == T_Ident && toks_[u + 1].kind == T_ColonColon) {
          Scan n = ScanName(u, depth + 1);
          ptr = n.end && toks_[n.end].kind == T_ColonColon && toks_[n.end + 1].kind == T_Star;
        }
        if (ptr) {
          if (toks_[z].kind != T_LParen && toks_[z].kind != T_LBracket) break;
        } else if (!IsParams(k, region_, depth + 1)) {
          break;
        }
        if (!s.certain && !s.pointer && !ptr && !(Hint(toks_[s.name].aux) & (N_Type | N_Used))) s.weak = true;
        else s.certain = true;
        k = z;
        for (;; k++) {  // R(A) const& noexcept
          const Token& q = toks_[k];
          if (Res(q, K_const) || Res(q, K_noexcept) || Res(q, K_volatile)) continue;
          if ((q.kind == T_Amp || q.kind == T_AndAnd) && Res(toks_[k - 1], K_const)) continue;
          break;
        }
        continue;
      }
    }
    break;
  }
  s.end = k;
  return s;
}

// The '<' behind a name: does it open template arguments? Decided once, by what is between it and its '>', and by the
// token behind that one.
bool Parser::IsArgs(uint32_t lt, int depth) {
  Token& t = toks_[lt];
  if (t.flags & TF_Generic) return t.aux < limit_;
  if (t.flags & TF_NotGeneric) return false;
  if (depth > 32) return false;
  const Token& name = toks_[lt - 1];
  bool known = name.kind == T_Ident && (Hint(name.aux) & N_Template);
  uint32_t close = 0;
  if (region_ && !known && name.kind == T_Ident && IsLocalVar(name.aux) && !(lt >= 2 && toks_[lt - 2].kind == T_ColonColon)) {
    t.flags |= TF_NotGeneric;
    return false;
  }
  bool typey = true, logic = false;
  const uint8_t before = lt >= 2 ? toks_[lt - 2].kind : (uint8_t)T_End;
  close = ScanArgs(lt, depth + 1, typey, logic);
  if (region_) CPP_STAT(angles++);
  if (close && Strict() && !known) {
    CPP_STAT(angleGuesses++);
    const Token& n = toks_[close + 1];
    bool several = false;
    if (logic) close = n.kind == T_ColonColon || n.kind == T_LBrace ? close : 0;
    if ((before == T_Dot || (before == T_Arrow && !typey)) && n.kind != T_LParen) close = 0;  // a.b < c, d > e
    const bool starts = before == T_Semi || before == T_LBrace || before == T_RBrace || before == T_Keyword;  // buffer<char, size> b(1);
    if (close && !typey && before != T_ColonColon && !(starts && (n.kind == T_Ident || n.kind == T_LBrace)))
      for (uint32_t k = lt + 1; k < close && !several; k++) several = toks_[k].kind == T_Comma;
    switch (n.kind) {
      case T_Number: case T_String: case T_Char: case T_Minus: case T_Plus: case T_Bang: case T_Tilde: close = 0; break;
      case T_Ident: if (several) close = 0; break;  // f(a < b, c > d)
      case T_Star: case T_Amp: if (!typey) close = 0; break;
      case T_LParen: if (several) close = 0; break;
      case T_Keyword:
        if (n.kw == K_this || n.kw == K_sizeof || n.kw == K_nullptr || n.kw == K_true || n.kw == K_false) close = 0;
        break;
    }
  }
  if (!close) {
    t.flags |= TF_NotGeneric;
    return false;
  }
  t.aux = close;
  t.flags |= TF_Generic;
  return true;
}

// typey: every argument reads as a type; logic: there is a && or || outside of parentheses.
uint32_t Parser::ScanArgs(uint32_t lt, int depth, bool& typey, bool& logic) {
  uint32_t k = lt + 1, last = std::min(limit_, lt + (Strict() ? 512u : 8192u));
  if (toks_[k].kind == T_Gt) return k;
  for (;;) {
    if (k >= last) return 0;
    Scan s = ScanType(k, true, depth);
    uint32_t e = s.end;
    if (e && toks_[e].kind == T_Ellipsis) e++;
    if (e && (toks_[e].kind == T_Comma || toks_[e].kind == T_Gt)) {
      if (s.weak) typey = false;
      else if (!s.certain && !s.pointer && !s.generic && !s.dotted) {
        std::string_view n = Text(s.name);
        if (!(Hint(toks_[s.name].aux) & (N_Type | N_Used)) && !(n[0] >= 'A' && n[0] <= 'Z') && !n.ends_with("_t")) typey = false;
      }
    } else {  // an expression
      const uint8_t n1 = toks_[k + 1].kind;
      if (!(toks_[k].kind == T_Number || Res(toks_[k], K_true) || Res(toks_[k], K_false)) || (n1 != T_Comma && n1 != T_Gt)) typey = false;
      uint32_t from = k;
      for (;; k++) {
        if (k >= last) return 0;
        const Token& t = toks_[k];
        if (t.kind == T_Comma || t.kind == T_Gt) break;
        switch (t.kind) {
          case T_LParen: case T_LBracket: case T_LBrace: {
            uint32_t z = BehindPair(k);
            if (!z) return 0;
            k = z - 1;
            continue;
          }
          case T_Lt:
            if (k > from && (toks_[k - 1].kind == T_Ident || Res(toks_[k - 1], K_static_cast) || Res(toks_[k - 1], K_const_cast) ||
                                                                     Res(toks_[k - 1], K_reinterpret_cast) || Res(toks_[k - 1], K_dynamic_cast))) {
              if (!IsArgs(k, depth + 1)) return 0;
              k = toks_[k].aux;
            } else if (Strict()) {
              return 0;
            }
            continue;
          case T_AndAnd: case T_OrOr: logic = true; continue;
          case T_Question:
            if (Strict()) return 0;
            continue;
          case T_Semi: case T_RParen: case T_RBracket: case T_RBrace: case T_Eq: case T_OpAssign: case T_PlusPlus: case T_MinusMinus:
          case T_End: case T_Hash:
            return 0;
          case T_Keyword:
            switch (t.kw) {
              case K_return: case K_if: case K_while: case K_for: case K_do: case K_else: case K_case: case K_goto: case K_break:
              case K_using: case K_typedef: case K_namespace: case K_template: case K_static: case K_extern: case K_public:
              case K_private: case K_protected:
                return 0;
            }
        }
      }
      if (k == from) return 0;
      e = k;
    }
    if (toks_[e].kind == T_Gt) return e;
    k = e + 1;
  }
}

bool Parser::IsParams(uint32_t open, bool local, int depth) {
  uint32_t k = open + 1, z = BehindPair(open);
  if (toks_[k].kind == T_RParen) return true;
  if (z) {
    const Token& n = toks_[z];
    if (n.kind == T_Arrow) return true;
    if (n.kind == T_Keyword && (n.kw == K_const || n.kw == K_noexcept || n.kw == K_volatile || n.kw == K_try || n.kw == K_throw)) return true;
    if (n.kind == T_Ident && (n.kw == K_override || n.kw == K_final)) return true;
    if (!local && (n.kind == T_LBrace || n.kind == T_Colon)) return true;
    if (n.kind == T_Eq && (Res(toks_[z + 1], K_default) || Res(toks_[z + 1], K_delete))) return true;
  }
  uint32_t name = 0;
  for (int p = 0; p < 4; p++) {
    uint32_t e = SkipNoise(k);
    if (e != k && toks_[k].kind == T_Ident) return true;
    k = e;
    const Token& t = toks_[k];
    if (t.kind == T_Ellipsis || t.kind == T_RParen) return true;
    if (t.kind != T_Ident && t.kind != T_Keyword && t.kind != T_ColonColon) return false;
    if (Res(t, K_this)) return toks_[k + 1].kind == T_Ident;
    Scan s = ScanType(k, true, depth + 1);
    if (!s.end) return false;
    const Token& n = toks_[s.end];
    const Token& a = toks_[s.name];
    const uint8_t hint = Hint(a.aux);
    const bool cap = Text(s.name)[0] >= 'A' && Text(s.name)[0] <= 'Z';
    if (n.kind == T_Ellipsis) return true;
    if (n.kind == T_Ident) {
      if (s.certain || !s.pointer) return true;
      const Token& m = toks_[s.end + 1];  // a * b
      if (m.kind != T_Comma && m.kind != T_RParen && m.kind != T_Eq && m.kind != T_LBracket && m.kind != T_Ident) return false;
      if (!s.dotted && region_ && IsLocalVar(a.aux)) return false;
      return !local || s.generic || (hint & (N_Type | N_Used)) || (cap && !(hint & N_Var)) || Text(s.name).ends_with("_t");
    }
    if (n.kind == T_Eq) return s.certain || !local;
    if (n.kind != T_Comma && n.kind != T_RParen) return s.certain && n.kind == T_LBracket;
    if (s.certain || s.pointer) return true;
    if (s.weak && local) return false;
    if (!s.dotted && region_ && (IsLocalVar(a.aux) || (hint & N_Var))) return false;
    if (s.generic || (hint & (N_Type | N_Used))) return true;
    name = s.name;
    if (n.kind == T_RParen) break;
    k = s.end + 1;
  }
  if (local || !name) return !local;
  std::string_view s = Text(name);
  if (!region_ && s[0] >= 'A' && s[0] <= 'Z' && s.find('_') == s.npos) return true;  // BOOL f(HWND);
  return (s[0] >= 'A' && s[0] <= 'Z' && (s.size() == 1 || !AllCaps(s))) || s.ends_with("_t") || s.ends_with("_type");
}

// ---------------------------------------------------------------- type nodes
TypeId Parser::NewType(TypeKind k, uint32_t start) {
  Type& t = u_.types.emplace_back();
  t.kind = k;
  t.span.pos = start;
  return (TypeId)u_.types.size() - 1;
}

TypeId Parser::Wrap(TypeKind k, TypeId a, uint32_t start) {
  TypeId t = NewType(k, start);
  Ty(t).a = a;
  Ty(t).span = Between(start, PrevEnd());
  return t;
}

// At a name (or the "::" in front of one). Stops in front of token `stop`, and at a "::" that no name follows.
TypeId Parser::ParseTypeName(uint32_t stop) {
  uint32_t start = Cur().pos;
  TypeId cur = 0;
  if (IsPrefix(Cur().kw) && T(1).kind == T_Ident) {
    if (bodies_) NameAt(i_);
    Next();
  }
  Eat(T_ColonColon);
  for (;;) {
    if (Res(Cur(), K_template)) Next();
    if (!Is(T_Ident) || i_ >= stop) break;
    TypeId t = NewType(cur ? TypeKind::Qualified : TypeKind::Name, start);
    Type& x = Ty(t);
    x.a = cur, x.name = Cur().aux, x.nameSpan = SpanOf(Cur());
    AddRef(RefKind::Type, x.nameSpan, t);
    Next();
    if (Is(T_Lt) && i_ < stop && IsArgs(i_)) {
      List l = ParseArgList();
      Ty(t).args = l;
    }
    Ty(t).span = Between(start, PrevEnd());
    cur = t;
    if (!Is(T_ColonColon) || i_ >= stop) break;
    const Token& n = T(1);
    if (n.kind != T_Ident && !Res(n, K_template)) break;
    if (i_ + 1 >= stop) break;
    Next();
  }
  return cur;
}

void Parser::SkipArg(uint32_t close) {
  while (i_ < close && !Is(T_Comma)) {
    if (Is(T_LParen) || Is(T_LBracket) || Is(T_LBrace)) i_ = std::min(Behind(i_), close);
    else if (Is(T_Lt) && (Cur().flags & TF_Generic)) i_ = std::min(Cur().aux + 1, close);
    else i_++;
  }
}

TypeId Parser::LiteralType(uint32_t from, uint32_t to) {
  TypeId t = NewType(TypeKind::Literal, toks_[from].pos);
  if (to > from) Ty(t).span = Between(toks_[from].pos, toks_[to - 1].end());
  if (Ty(t).span.len && Ty(t).span.len <= 64) {
    Atom a = in_.Str(Text(Ty(t).span));
    Ty(t).name = a;
  }
  i_ = from;
  Upto(to, [&] {
    ParseExpr(P_Assign);
    Eat(T_Ellipsis);
  });
  return t;
}

List Parser::ParseArgList() {
  const uint32_t close = std::min(Cur().aux, limit_);
  Deep deep(*this);
  if (deep.over) {
    Names(i_, close);
    i_ = close;
    Next();
    return {};
  }
  size_t base = scratch_.size();
  Next();
  while (i_ < close) {
    uint32_t at = i_;
    Scan s = ScanType(i_, true);
    uint32_t e = s.end;
    if (e && toks_[e].kind == T_Ellipsis) e++;
    TypeId t = 0;
    if (e && (e == close || toks_[e].kind == T_Comma)) {
      t = ParseType();
      i_ = e;
    } else {
      SkipArg(close);
      uint32_t z = i_;
      t = LiteralType(at, z);
      i_ = z;
    }
    scratch_.push_back(t);
    if (i_ < close && !Eat(T_Comma)) i_ = close;
  }
  i_ = close;
  Next();
  return Take(base);
}

TypeId Parser::ParseType(bool abstract) {
  uint32_t start = Cur().pos;
  Specs s;
  Ctx c;
  c.scope = S_Local;
  ParseSpecs(s, SpecAt::Type, c, start, Span(), heads_.size());
  if (!s.has) return 0;
  if (!abstract) return s.type;
  Dtor d;
  d.baseConst = s.isConst;
  return BuildDtor(s.type, d, kNone, start);
}

}  // namespace lang::cpp
