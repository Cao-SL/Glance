// Signature help: which call the caret is in, what can be called there, and which parameter is being written.
//
// The text around the caret is looked at with a small scanner that knows the strings, comments and brackets of every
// language family, so that it also works in code that is not finished. What the callee is comes from the resolver
// (Semantics::Definition); how it reads comes from the text of its declaration.
#pragma once
#include "sema.h"

namespace lang::index {
class IndexWorkspace;
}

namespace lang::signature {

struct Param {
  uint32_t pos = 0, len = 0;  // in the label, bytes
  string name;
  string doc;
  bool rest = false;     // takes any number of arguments
  bool marker = false;   // Python's bare * and /: shown, but no parameter
};

struct Signature {
  string label;  // "load<T>(name: string, opts: Options): Promise<T>"
  std::vector<Param> params;
  string doc;    // what the function does, in a sentence or two
};

struct Help {
  uint32_t callee = 0, open = 0;  // byte positions: where the callee's name starts, its "("
  string before;                  // the text from `callee` up to and with the "(": the answer holds while it is there
  std::vector<Signature> all;
  int best = 0;                   // what the resolver took it for, as far as the arguments say
};

enum class Fam : uint8_t { Cpp, CSharp, Ts, Python, Go, Java, Rust };
Fam FamOf(const Frontend* fe);

// The call around `pos` whose arguments are being written; false when there is none. `text`: up to `pos` at least.
struct Call {
  Span name;          // the callee's identifier
  uint32_t open = 0;  // its "("
  bool quoted = false;  // the caret is in a string or a comment
};
bool CallAt(Fam fam, std::string_view text, uint32_t pos, bool manual, Call& out);

// The text behind the "(" up to the caret: whether that is still in the arguments of this call, and where.
struct Place {
  bool inside = false;  // false: the caret left it, or is in the arguments of another call in there
  int arg = 0;          // how many arguments are in front of the one at the caret
  string name;          // the argument is written with its parameter's name
  bool any = false;     // something is written there
};
Place PlaceIn(Fam fam, std::string_view args);
// The parameter an argument goes to; -1 when the signature takes no such argument.
int ParamFor(const Signature& s, const Place& p);
// The signature to show: `keep` when that still takes the arguments (kept on purpose or not), else the best other one.
int Choose(const Help& h, const Place& p, int keep, bool chosen);

// Worker: what can be called at `call`; false when that is not known.
bool Find(const index::IndexWorkspace& ws, const Semantics& sema, FileId file, const Call& call,
          const std::atomic<bool>* cancel, Help& out);

}  // namespace lang::signature
