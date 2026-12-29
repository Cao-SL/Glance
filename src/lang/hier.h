// Call and type hierarchy for every language, from what its resolver (sema.h) and front end (model.h) already say. One
// level per question; runs on a worker thread. The editor asks through service.h (Hierarchy).
//
// What belongs to what:
//  - The function a piece of code is in: the innermost one that has a name, or the variable / field that holds a lambda
//    (const run = () => ...). A lambda without a name belongs to the function around it. Code outside of any function
//    belongs to the variable it initializes, else to its type, else to the file.
//  - A call is a name in front of an argument list, or behind "new". Other uses of a function's name (passed on, stored)
//    are given too, but not counted as calls; those of a type's name are left out unless they make an object.
//  - Which declaration a call means is the resolver's word. Several it can not decide between are all given, each marked
//    as a candidate; when it knows nothing, the call is only counted (unresolved).
//  - A method that overrides or implements another: calls of that other one can reach it. They are given, marked `via`.
#pragma once
#include "core/workspace.h"
#include "sema.h"
#include "service.h"

namespace lang::hier {

struct Node {
  FileId in = kNone;  // kNone: only a name (of a library that is not here)
  Span name;          // empty: the start of a file, an anonymous class
  DeclKind kind = DeclKind::Function;
  uint32_t flags = 0;
  string label;       // how the resolver writes it; may be empty
  string ident;
  string container;   // the types and functions it is in
  std::vector<Occurrence> sites;
  int calls = 0;      // of the sites
  bool candidate = false, via = false, leaf = false, file = false;
};

struct Answer {
  std::vector<Node> nodes;
  bool more = false, noBody = false;
  int unresolved = 0;
  string unresolvedNames;
};

Answer Ask(service::Hier what, const Workspace& ws, const Semantics& sema, const Query& q, bool around);

}  // namespace lang::hier
