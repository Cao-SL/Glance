// Language intelligence as the editor uses it: questions about a position in an open document, answered by the
// language's resolver (sema.h) over the index (core/workspace.h) on a worker thread.
//
// Everything here is called on the UI thread, and every `done` runs on the UI thread: before the call returns when
// the answer came within `waitMs`, later otherwise (the call then returns true: pending). A later question of the same
// kind cancels the one before it, whose `done` is then never called.
#pragma once
#include "classify.h"
#include "model.h"
#include "signature.h"

struct Lang;

namespace lang {
class Semantics;  // sema.h
struct Query;
namespace index {
class IndexWorkspace;  // core/workspace.h
}
}  // namespace lang

namespace lang::service {

// An open text document that has a path.
struct DocState {
  wstring path;
  const ::Lang* lang = nullptr;
  uint64_t version = 0;         // changes with every modification
  bool dirty = false;           // differs from the file on disk
  std::function<string()> text; // its current content (UTF-8); asked for only when the version is new
  // Not the document itself but another version of the file (a side of a comparison): add it to the list to ask about a
  // position in it. Only that question sees it, in place of the file; neither the index nor the document do.
  bool aside = false;
};

// A place an answer points at.
struct Loc {
  wstring path;
  int line = 0, col16 = 0, len16 = 0;  // 0-based line, UTF-16 column and length of the name
  DeclKind kind = DeclKind::Variable;
  uint32_t flags = 0;
  string name;     // the identifier there
  string label;    // Definition: how the declaration reads ("Repo<T>.Find(int id)")
  string preview;  // References: the line it is on, trimmed
  bool isDecl = false, write = false;
  int pvStart = -1;            // where the name is in `preview` (UTF-16), -1: not known
  // what finds the place again after edits (place.h): the line's indent, hashes of the line before, it, the one after
  int indent = 0;
  uint32_t hash[3] = {};
  int nth = 0, times = 0;      // of the occurrences of the name on its line: which one, how many
};

// Whether questions about this document go to a resolver (else the caller uses the name-based sym:: module).
bool Handles(const ::Lang* lang, const wstring& path);
// Whether the file is one of the copies language intelligence keeps for viewing (unpacked library declarations,
// declarations generated from library metadata): made again at any time, so not for editing.
bool IsLibraryCopy(const wstring& path);

// A name that can follow "expr." at the asked position.
struct Member {
  string name;
  DeclKind kind = DeclKind::Variable;
  uint32_t flags = 0;
};

enum class Jump { Definition, TypeDefinition, Implementations };

// `docs`: every open document (DocState), the asked one among them. `pos`: byte offset in the asked document.
// The declaration(s) the name there refers to, of its type, or that implement / override it. Only places in files:
// what is declared in library metadata alone is left out.
bool Targets(Jump what, const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs,
             std::function<void(std::vector<Loc>)> done);
// `pos`: right after the "." of a member access. Each name once, in the resolver's order; empty when the resolver
// has nothing to say there (not a member access, inside a comment, an expression of unknown type).
bool Members(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs,
             std::function<void(std::vector<Member>)> done);
// ok = false: nothing to say. start / len: the token, in bytes.
bool Hover(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs,
           std::function<void(bool ok, uint32_t start, uint32_t len, string text, string doc)> done);
// At most `limit` occurrences, the asked document's first; `more` when there were more.
bool References(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs, size_t limit,
                std::function<void(std::vector<Loc> refs, bool more)> done);

// The same for a place an earlier answer gave, in a file that need not be open: looked for again when the file was
// edited since (place.h). `found` = false: it is not there any more.
bool ReferencesOf(const std::vector<DocState>& docs, const Loc& at, DWORD waitMs, size_t limit,
                  std::function<void(std::vector<Loc> refs, bool more, bool found)> done);

// Call and type hierarchy (hier.cpp), one level per question.
enum class Hier {
  CallRoot,  // the function (method, constructor, class that is made, variable that holds a function) at a place
  Incoming,  // what calls it
  Outgoing,  // what it calls
  TypeRoot,  // the type at a place: named there, of the thing there, or around it
  Bases,     // the types it derives from or implements
  Derived,   // the types that derive from it or implement it
};
struct HierItem {
  Loc at;                  // its declaration; an empty path: only its name is known (declared in a library)
  string container;        // the types and functions it is in ("Repo", "Main::Dog")
  std::vector<Loc> sites;  // Incoming: where it calls the asked one (in at.path); Outgoing: where the asked one calls it
  int calls = 0;           // how many of the sites are calls; the others only name it (passed on, stored)
  bool candidate = false;  // the resolver could not decide between several: this is one of them
  bool via = false;        // Incoming: calls a declaration it overrides / implements, or another override of that one
  bool leaf = false;       // has no callers / calls of its own to ask for (a file, a variable with an unknown value)
  bool file = false;       // code outside of any function: `at` is the file (or type) it is in
};
struct HierAnswer {
  std::vector<HierItem> items;
  bool noMemory = false;   // (nothing else is said then)
  bool found = true;       // false: the asked place is not there any more
  bool more = false;       // there were more than are given
  bool noBody = false;     // Outgoing: only a declaration without a body is known
  int unresolved = 0;      // Outgoing: calls whose target the resolver does not know, and some of their names
  string unresolvedNames;
};
// `around` (the roots only): when the name at the place is no function / type, take the one the place is in.
// A question replaces the one before it (as with the others): ask for the nodes of a tree one after the other.
bool Hierarchy(Hier what, const std::vector<DocState>& docs, const Loc& at, bool around, DWORD waitMs,
               std::function<void(HierAnswer)> done);
void CancelHierarchy();   // the question under way: its `done` is never called
void CancelReferences();

// The open documents at the time of asking: what follows parses on a worker first and looks at them again then.
using DocsFn = std::function<std::vector<DocState>()>;

// ---- colouring by meaning
// What is known by now of the identifiers in [from, to) of this version of the document, in text order. `open` words
// are not known yet; a word that is not open and has no tone could not be told. False when nothing is known of this
// version yet (the first AskTones for it is under way or was not made). Cheap.
bool Tones(const wstring& path, uint64_t version, uint32_t from, uint32_t to, std::vector<classify::Word>& out);
// Works out the identifiers in [from, to) on a worker, those in [seenFrom, seenTo) first: what the file itself says,
// then the declarations the others refer to (not while the index is being built). `news` runs whenever Tones has more
// to say; last = true with the final one, `complete` then says whether nothing was left open. Asking for something
// else ends what is under way (its `news` is not called again); what was found by then is kept.
void AskTones(const void* owner, const DocsFn& docs, const wstring& path, uint32_t from, uint32_t to, uint32_t seenFrom,
              uint32_t seenTo, std::function<void(bool last, bool complete)> news);
void StopTones(const void* owner);  // `owner`: the view that asks; the questions of several take turns
// Test hook: how many documents are kept, questions asked and answered from the cache, the last run's time.
wstring TonesState();

// ---- signature help
// The call around `pos` and what can be called there: null when there is none, it is not known, or (stale) the
// document changed while it was worked out. `manual`: also in strings, comments and the functions passed to the call.
void SignatureHelp(const DocsFn& docs, const wstring& path, uint32_t pos, bool manual,
                   std::function<void(std::shared_ptr<const signature::Help>, bool stale)> done);
void StopSignature();

// A question made of several (rename.cpp): `work` runs on the worker and asks the resolver itself, with `q` at the
// asked position; it looks at q.cancel now and then. All it asks is answered from one state of the workspace. ok =
// false: no resolver takes the document (`work` did not run).
bool Work(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs,
          std::function<void(const Semantics&, const index::IndexWorkspace&, const Query&)> work, std::function<void(bool ok)> done);
void CancelWork();  // the one under way is no longer wanted: its `done` is not called
bool NoMemory();    // within a callback: there is no answer for lack of memory

// Documents were closed or saved: drops what was kept of them. Cheap; call it whenever that may have happened.
void Sync(const std::vector<DocState>& docs);

// Called now and then: when nothing was asked for a while, gives back the memory kept for answering quickly (the
// workspace, the resolvers' caches, library declarations). The next question builds them again.
void Idle();

}  // namespace lang::service
