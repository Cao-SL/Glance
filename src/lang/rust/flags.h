// What the flags of the model (model.h) stand for in a Unit of Rust, where that is not what their names say. The parser
// (rust.cpp describes its choices) writes them, the resolver reads them.
#pragma once
#include "../model.h"

namespace lang::rust {

inline uint32_t Hash(std::string_view s) {
  uint32_t h = 2166136261u;
  for (unsigned char c : s) h = (h ^ c) * 16777619u;
  return h < 16 ? h + 16 : h;  // (0..15: see Check::HeadOf)
}
// A name without r#
inline std::string_view Plain(std::string_view s) { return s.starts_with("r#") ? s.substr(2) : s; }

// ---- declarations
constexpr uint32_t F_Cfg = F_Optional;       // behind #[cfg(..)] that only the build knows (a feature)
constexpr uint32_t F_Off = F_Ambient;        // behind #[cfg(..)] that is false on 64-bit Windows
constexpr uint32_t F_Value = F_Record;       // struct, variant: S(..) or S; its name is also a value
constexpr uint32_t F_Union = F_Sealed;       // struct: a union
constexpr uint32_t F_TraitImpl = F_Override; // impl: of a trait, bases[0]; member: in such an impl
constexpr uint32_t F_Negative = F_Abstract;  // impl: !Trait
constexpr uint32_t F_MacroUse = F_Static;    // mod: #[macro_use]
constexpr uint32_t F_ByPath = F_Static;      // macro: found by path like an item (pub macro, a derive)
constexpr uint32_t F_Tries = F_Getter;       // macro: what is in an Ok or Some it is given, or return
constexpr uint32_t F_ProcMacro = F_Generator;// fn: #[proc_macro] or #[proc_macro_attribute], a macro of its name
constexpr uint32_t F_Keyed = F_Async;        // static: in thread_local!, a LocalKey of its type
constexpr uint32_t F_Pin = F_Generator;      // field: #[pin], of pin_project
constexpr uint32_t F_Lifetime = F_Ref;       // type parameter: 'a
constexpr uint32_t F_SelfRef = F_Getter;     // method: &self
constexpr uint32_t F_SelfMut = F_Setter;     // method: &mut self

inline bool IsImpl(const Decl& d) { return d.kind == DeclKind::Namespace && (d.flags & (F_Implicit | F_Partial)) == (F_Implicit | F_Partial); }
inline bool IsBlock(const Decl& d) { return d.kind == DeclKind::Namespace && (d.flags & (F_Implicit | F_Partial)) == F_Implicit; }
inline bool IsMod(const Decl& d) { return d.kind == DeclKind::Namespace && !(d.flags & F_Implicit); }
inline bool IsFn(DeclKind k) { return k == DeclKind::Function || k == DeclKind::Method; }

// ---- imports
constexpr uint32_t I_Cfg = I_Global, I_Off = I_System;
constexpr uint32_t I_Restricted = I_TypeOnly;  // Reexport: pub(crate) and the like; Default (extern crate): #[macro_use]; Side with a
                                               // type (the call of a macro): what it holds is in the Unit already
inline bool IsMacroCall(const Import& m) { return m.kind == ImportKind::Side && m.type; }

// ---- expressions: Expr::op
constexpr Op kPath = Op::Range;       // Member: a::b, not a.b
constexpr Op kGlobalPath = Op::Coalesce;  // Name: ::a
constexpr Op kLoose = Op::Other;      // Name: in the arguments of a macro that can not be read as expressions
constexpr Op kBind = Op::Compare;     // Member: the part of a value a pattern takes; Cast: the value, known to be the variant `type`; Name: again a
                                      // name of the pattern, in another alternative
constexpr Op kLet = Op::Other;        // Cast: let _: type = value;
constexpr Op kMacro = Op::Other;      // Call: name!(..)
constexpr Op kTry = Op::Coalesce;     // Unary: a?
constexpr Op kAddr = Op::Other;       // Unary: &a (name "mut")
constexpr Op kDeref = Op::Other;      // Element: *a
constexpr Op kNever = Op::Not;        // Tuple, Other: does not come back (return, break, continue)
constexpr Op kAsync = Op::Coalesce;   // Other: async { args[0] }
constexpr Op kBytes = Op::Other, kCStr = Op::Range;  // Literal: b"..", c".."

}  // namespace lang::rust
