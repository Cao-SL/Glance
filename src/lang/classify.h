// Colouring by meaning: what each identifier of a file is (function, type, variable, property, constant), taken from
// the file's own Unit where that says it, else from the declaration its resolver finds (service.h drives both).
#pragma once
#include "sema.h"

namespace lang::classify {

enum class Tone : uint8_t { None, Function, Type, Variable, Property, Constant };  // (as sym::Sem)

// An identifier token. `open`: the file alone does not say what it is; `tone` is then None.
struct Word {
  uint32_t pos = 0;
  uint16_t len = 0;
  Tone tone = Tone::None;
  bool open = false;
};

// A parsed file (with bodies), prepared for asking what its identifiers are.
class View {
 public:
  View(Parsed p, const Frontend* fe);
  // The identifiers in [from, to), in text order: declarations, type positions, what is local to a function, the
  // members and file-level names this file declares, members that are called. Without following anything into
  // other files. Words inside module names and strings are left out.
  void Words(uint32_t from, uint32_t to, std::vector<Word>& out) const;
  // What the open word at `pos` is, given the declarations it refers to; None when they do not agree.
  Tone Of(uint32_t pos, const std::vector<Target>& targets, FileId home) const;
  // Two open words with the same key mean the same thing (the same name, seen from the same place).
  string KeyOf(uint32_t pos) const;

  const Parsed& File() const { return p_; }

 private:
  Parsed p_;
  const Frontend* fe_;
  enum : uint8_t { kCalled = 1, kMade = 2, kTag = 4 };  // f(...), new T(...), <T ...>
  std::vector<uint8_t> use_;                 // per expression
  std::vector<uint8_t> value_;               // per type node: names a value (typeof x)
  std::vector<std::pair<Atom, DeclId>> locals_, others_;  // sorted by name: only visible in a function; the others
  std::vector<DeclId> scopes_;               // types, namespaces and functions, in text order

  const Ref* RefAt(uint32_t pos) const;
  Tone OfDecl(DeclId d, bool called) const;
  bool Local(Atom name, uint32_t pos, bool called, Tone& t) const;
  bool Here(Atom name, uint32_t pos, bool called, Tone& t) const;
  bool OwnMember(Atom name, uint32_t pos, bool called, Tone& t) const;
  DeclId ScopeAt(uint32_t pos, bool typesOnly) const;
  bool Closures() const;  // a variable that holds a function is coloured as one
};

}  // namespace lang::classify
