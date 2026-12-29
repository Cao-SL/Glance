// The index as a Workspace (../workspace.h) for the resolvers.
#pragma once
#include "../workspace.h"
#include "index.h"

namespace lang::index {

// An open document: its path and its current text (UTF-8). When the text differs from what is indexed, register it
// with SetOverlay first, so that the names found through the snapshot are those of this text.
struct OpenDoc {
  wstring path;
  std::shared_ptr<const string> text;
  std::shared_ptr<const Unit> bodies;  // of this text, when it was parsed already (else Bodies() does it)
};

class IndexWorkspace : public Workspace {
 public:
  // The current text of a file: the open document's, else the file's on disk (decoded). nullptr when unreadable.
  virtual std::shared_ptr<const string> TextOf(FileId file) const = 0;
  virtual const Snapshot& Snap() const = 0;
};

// Declarations that DeclsNamed finds: those the index knows by name (index.h): named, with a name token, not local.
// Files the older extractor indexed (languages without a front end) are left out.
std::shared_ptr<IndexWorkspace> MakeWorkspace(std::shared_ptr<const Snapshot> snap, std::vector<OpenDoc> docs);

// Gives back the declarations kept of library files (they are read again when asked for).
void DropLibraryStubs();

}  // namespace lang::index
