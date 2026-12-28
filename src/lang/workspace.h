// Language intelligence: what the resolvers (sema.h) see of a workspace. The index implements it over its on-disk
// store; OpenMemoryWorkspace gives a plain in-memory one for tests and as a reference to check the index against.
// Every method may be called from any thread.
#pragma once
#include "frontend.h"

namespace lang {

using FileId = uint32_t;  // kNone = no file. Stable for the lifetime of the Workspace object.

struct DeclRef {
  FileId file = kNone;
  DeclId decl = kNone;  // in the file's Stub()
  bool operator==(const DeclRef&) const = default;
};

// A Unit with the text it was parsed from (positions in the Unit are byte offsets into this text).
struct Parsed {
  std::shared_ptr<const Unit> unit;
  std::shared_ptr<const string> text;
  explicit operator bool() const { return unit && text; }
};

class Workspace {
 public:
  virtual ~Workspace() = default;
  virtual const wstring& Root() const = 0;

  // ---- files
  // The file at an absolute path; kNone when there is none. A file that is not in the workspace's file list (a
  // library: node_modules, an SDK folder) is admitted when it exists on disk and a front end handles it: it gets an
  // id and can be read like any other, but takes no part in DeclsNamed / FilesMentioning.
  virtual FileId FileAt(const wstring& absPath) const = 0;
  virtual wstring PathOf(FileId file) const = 0;
  virtual const Frontend* FrontendOf(FileId file) const = 0;
  // The declarations of the file (a Unit without bodies), nullptr when it cannot be read. For an open document with
  // unsaved changes: of its current text.
  virtual std::shared_ptr<const Unit> Stub(FileId file) const = 0;
  // The file parsed with bodies, and its text: of the open document when there is one, else of the file on disk.
  // Parsed on demand; only a few are kept, so hold on to the result while working with it and do not ask for the
  // bodies of many files when the stubs would do. Empty when the file cannot be read. The Stub() of the same file
  // has the same non-local declarations in the same order (but not the same DeclIds: map by name span).
  virtual Parsed Bodies(FileId file) const = 0;

  // ---- names (files of the workspace's list only)
  // Every declaration without F_Local whose name is exactly `name`, at any nesting depth, in files that `family`
  // parses (nullptr: any). Appends to `out`, at most `limit`.
  virtual void DeclsNamed(std::string_view name, const Frontend* family, std::vector<DeclRef>& out,
                          size_t limit = 100000) const = 0;
  // The files whose Unit::idents contain `ident`: the only files that can mention it in code.
  virtual void FilesMentioning(std::string_view ident, const Frontend* family, std::vector<FileId>& out) const = 0;
  // Every file of the list that `family` parses (nullptr: any). For what has no name to look up (C# global usings,
  // TS global augmentations); cheap to call, but reading the Stub of each is not: use it sparingly and cache.
  virtual void Files(const Frontend* family, std::vector<FileId>& out) const = 0;
};

// Parses every file under `root` that a front end handles and keeps all stubs in memory. Slow and large: for tests.
std::shared_ptr<Workspace> OpenMemoryWorkspace(const wstring& root, const std::atomic<bool>* cancel = nullptr);

}  // namespace lang
