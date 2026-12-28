// What a Unit does not say about statements: where a condition is known to hold. The resolver asks for it when the type
// of a variable depends on it ("if (x instanceof A) x.a"); it is found by parsing the text once more, which gives the
// same ExprIds and DeclIds as the Unit with bodies has.
#pragma once
#include "../frontend.h"

namespace lang::ts {

struct Flow {
  struct Guard {
    ExprId cond;
    Span yes, no;  // where it is true / false
  };
  struct Case {
    ExprId on, value;  // switch (on) { case value: ..; } - value 0: default
    Span span;         // up to where the clause ends
  };
  std::vector<Guard> guards;
  std::vector<Case> cases;
  std::vector<Span> loops;
  std::vector<DeclId> endless;  // functions whose end is never reached: every path returns or throws. Sorted.
  std::vector<DeclId> bare;     // functions with a "return" without a value. Sorted.
};

bool ParseFlow(std::string_view text, const ParseOptions& opt, Flow& out);

}  // namespace lang::ts
