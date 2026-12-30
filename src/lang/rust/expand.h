// Rust: macro_rules!: what the call of a macro in the place of items stands for.
//
// The rules are matched on tokens and written out as a small file of its own: the Rust front end reads it like any
// other, so nothing else has to know about macros. Only items are wanted: the bodies of functions, long values and the
// attributes that say nothing about names and types are left out. For each declaration in the text it is known where its
// name was copied from: the definition of the macro or the call.
//
// A pure function of texts: it knows no files and no names. Finding the macro a call means is the caller's work
// (Check::MacroAt in macros.cpp; Store::IndexOf for the crates of libraries).
#pragma once
#include <functional>
#include <memory>
#include <unordered_map>

#include "flags.h"
#include "lexer.h"

namespace lang::rust {

// A part of a file.
struct MacroSrc {
  std::shared_ptr<const string> text;
  uint32_t base = 0;  // where it starts in the file
  wstring path;
};

// A token of one of the sources. A fragment that counts as one token when it is passed on ($t:ty) stands between X_Open
// and X_Close, whose `kw` is its MacroPat::Frag.
struct MTok {
  uint32_t pos = 0, len = 0;  // in the file
  uint32_t mate = 0;          // brackets: the index of the partner in the same list
  uint16_t src = 0;
  uint16_t via = 0;           // the $x it came through (Engine)
  uint8_t kind = T_End, kw = 0;
  bool space : 1 = false;  // something is between it and the token in front
  bool crate : 1 = false;  // $crate: the crate of its source
  uint8_t ctx = 0;         // whose name it is: 0 the call's, else one for each time a macro is written out (locals are not seen from another one)
};
enum : uint8_t { X_Open = 200, X_Close = 201 };

struct MacroPat {
  enum Kind : uint8_t { Tok, Var, Rep, Group } k = Tok;
  enum Frag : uint8_t { None, Ident, Lifetime, Literal, Tt, Block, Vis, Meta, Path, Type, Pat, PatParam, Expr, Stmt, Item } frag = None;
  char op = 0;       // Rep: * + ?
  bool sep = false;  // Rep: `tok` stands between them
  MTok tok;          // Group: the opening bracket
  string name;       // Var; Tok: its text
  std::vector<string> vars;  // Rep: the names in it
  std::vector<MacroPat> sub;
};

struct MacroRule {
  std::vector<MacroPat> pat;
  uint32_t b = 0, e = 0;  // what it gives: tokens of the MacroDef
};

// A macro_rules!, taken apart.
struct MacroDef {
  enum : uint32_t { Fn = 1, Types = 2, Impl = 4, Trait = 8, Mod = 16, Const = 32, Use = 64, Any = 127, MakesNames = 128 /* ${concat(..)}, $macro!(..) */ };
  static constexpr uint16_t kOwn = 0xFFFF;
  string name;
  MacroSrc src;                  // of the tokens with kOwn as their source
  std::vector<MTok> toks;
  std::vector<MacroRule> rules;
  std::vector<uint32_t> idents;  // hashes of the names in what it gives, sorted
  std::vector<string> calls;     // the names of other macros that are called there
  uint32_t gives = 0;            // which words that start an item are there
  bool Has(uint32_t hash) const { return std::binary_search(idents.begin(), idents.end(), hash); }
  size_t Bytes() const;
};
// src: the { rules } of the macro. null: they make no sense.
std::shared_ptr<const MacroDef> ReadMacro(MacroSrc src, std::string_view name);

struct Expansion {
  std::shared_ptr<const string> text;
  struct Run {
    uint32_t at, pos;  // the token at `at` in the text is that at `pos` of the source
    uint16_t src;
    uint8_t ctx = 0;  // (see MTok)
  };
  std::vector<Run> runs;
  std::vector<Run> vias;  // the same for each $x of a macro a token came through
  std::vector<wstring> srcs;  // paths; [0] what was made up, [1] the file of the call
  std::vector<std::shared_ptr<const MacroDef>> defs;  // the macros it took
  uint32_t calls = 0;  // ExpandBody: how many were written out
  const Run* At(uint32_t at) const;
  const Run* Around(uint32_t at) const;  // of the token this is in
  void Find(const wstring& path, uint32_t pos, std::vector<uint32_t>& ats) const;  // the other way: all that came from there
  void Keep(const Unit& u);  // only the runs its declarations need
  size_t Bytes() const;
};

struct MacroCall {
  MacroSrc src;   // from behind the ! to the end of the brackets
  string head;    // what stands around the items: "impl i32"; they get braces then
  uint32_t headPos = 0;
  bool full = false;  // with the bodies of functions
};
// The macro that is called by this path in what `in` gives. crateOf: the path starts at the crate of this file ($crate).
using FindMacroFn = std::function<std::shared_ptr<const MacroDef>(const std::vector<string>& path, const wstring* crateOf, const MacroDef& in)>;

// null: no rule fits, or it became too large.
std::shared_ptr<Expansion> Expand(const MacroCall& call, const std::shared_ptr<const MacroDef>& def, const FindMacroFn& find, const std::atomic<bool>* cancel);

// A function (or anything else with expressions) as it reads with the macros written out that are called in it. head: what stands around it,
// as above. find: null: the call is left as it is; `in`: the macro it is written in, null: the function itself, at `pos`.
// null: none was written out.
using FindCallFn = std::function<std::shared_ptr<const MacroDef>(const std::vector<string>& path, const wstring* crateOf, const MacroDef* in, uint32_t pos)>;
std::shared_ptr<Expansion> ExpandBody(const MacroSrc& body, const string& head, const FindCallFn& find, const std::atomic<bool>* cancel);

// $crate in the text is this and the number of the source.
constexpr std::string_view kCratePrefix = "__crate_of_";

}  // namespace lang::rust
