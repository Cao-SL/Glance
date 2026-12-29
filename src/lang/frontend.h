// Language front ends: one per language family, each a parser that turns a file's text into a Unit (model.h).
// A front end holds no state and may be called from any thread, several at a time.
#pragma once
#include "model.h"

struct Lang;

namespace lang {

struct ParseOptions {
  // false: only the declarations are needed (indexing a workspace: be as fast as possible). Function bodies may be
  // skipped, but Unit::idents must still list every identifier of the file, and every declaration that can be named
  // from outside its function must be there with its type. true: also the bodies (exprs, refs, locals).
  bool bodies = false;
  // The file's path, may be empty: for what depends on the file name (.tsx / .jsx allow JSX, .d.ts is ambient,
  // .mjs / .cjs, .csx).
  std::wstring_view path;
  // Checked now and then when set: a cancelled parse returns false and leaves the Unit in any state.
  const std::atomic<bool>* cancel = nullptr;
};

class Frontend {
 public:
  virtual ~Frontend() = default;
  virtual const wchar_t* Name() const = 0;
  // The ids of the languages (Lang::id in languages.cpp) it parses.
  virtual std::vector<const wchar_t*> LangIds() const = 0;
  // Never throws and never fails on bad input: what cannot be understood is skipped and counted in Unit::errors, and
  // the rest of the file is still parsed. Must stay linear in the size of the text (no backtracking that can blow up)
  // and must not recurse without a depth limit. Returns false only when cancelled.
  virtual bool Parse(std::string_view text, const ParseOptions& opt, Unit& out) const = 0;
};

// The front end for a language; nullptr when the language is not handled here (the older, name-based sym:: module in
// symbols.cpp still serves those).
const Frontend* FrontendFor(const Lang* lang);
// The front end for a file a resolver asks for by its path: as FrontendFor(LangForPath(path)), and the headers of the
// C++ library, which have no extension (<vector>).
const Frontend* FrontendForPath(const wstring& path);

// One function per front end, defined in its own folder (src/lang/<name>/).
const Frontend* CSharpFrontend();
const Frontend* TypeScriptFrontend();
const Frontend* CppFrontend();  // C and C++
const Frontend* PythonFrontend();
const Frontend* GoFrontend();
const Frontend* JavaFrontend();
const Frontend* RustFrontend();

// Test hooks (remote command "lang ..."):
//   frontends                      the front ends and their languages
//   check <file>                   parses the file both ways, validates the Units; one line of counts and timings
//   dump <file> > <out> [bodies]   writes Dump() of the file's Unit to <out> (UTF-8); " > " separates the paths
//   bench <dir> [bodies]           parses every handled file under <dir> on a worker thread; returns at once
//   benchresult                    "running ..." or the outcome of the last bench: files, bytes, MB/s, errors, and
//                                  the files whose Unit did not validate
//   ws open <dir> | close          an in-memory workspace (workspace.h) for the resolver hooks below
//   ws def|typedef|hover|refs|members|impl|base <file>:<line>:<col>
//                                  the resolvers (sema.h) at a position: line and column 1-based, the column in bytes
//   ws defs <file> > <out>         Definition() for every reference of the file, one line each, written to <out>
wstring Remote(const wstring& arg);

}  // namespace lang
