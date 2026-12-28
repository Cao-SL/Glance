// Language intelligence as the editor uses it: questions about a position in an open document, answered by the
// language's resolver (sema.h) over the index (core/workspace.h) on a worker thread.
//
// Everything here is called on the UI thread, and every `done` runs on the UI thread: before the call returns when
// the answer came within `waitMs`, later otherwise (the call then returns true: pending). A later question of the same
// kind cancels the one before it, whose `done` is then never called.
#pragma once
#include "model.h"

struct Lang;

namespace lang::service {

// An open text document that has a path.
struct DocState {
  wstring path;
  const ::Lang* lang = nullptr;
  uint64_t version = 0;         // changes with every modification
  bool dirty = false;           // differs from the file on disk
  std::function<string()> text; // its current content (UTF-8); asked for only when the version is new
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

// Documents were closed or saved: drops what was kept of them. Cheap; call it whenever that may have happened.
void Sync(const std::vector<DocState>& docs);

// Called now and then: when nothing was asked for a while, gives back the memory kept for answering quickly (the
// workspace, the resolvers' caches, library declarations). The next question builds them again.
void Idle();

}  // namespace lang::service
