// The table of a package folder: every name declared at package level and every method by its receiver, for the files
// built together in one configuration. Made from the stubs of the files, kept process-wide between questions (at most
// kTableBytes, the ones used longest ago go first), brought up to date when a file of the folder changed.
#pragma once
#include "../workspace.h"
#include "project.h"

namespace lang::go {

constexpr size_t kTableBytes = 10 << 20;

struct Row {
  uint32_t recv = 0, name = 0;  // offsets into Table::pool; recv 0 (empty): not a method
  DeclId decl = kNone;          // in the Stub() of the file
  uint16_t file = 0;            // index into Table::files
  DeclKind kind = DeclKind::Variable;
  bool alias = false;           // type A = B
};

struct Table {
  struct File {
    Listed at;
    bool fits = false;  // built in the configuration; only these have rows
    string package;
    uint64_t hash = 0;  // of the stub the rows are from
  };
  wstring dir;
  std::vector<File> files;
  std::vector<Row> rows;  // sorted by receiver, name, file
  string pool = string(1, '\0');
  size_t bytes = 0;

  std::string_view Str(uint32_t at) const { return pool.c_str() + at; }
  // The rows of a name; with an empty name: of all methods of the receiver.
  std::pair<const Row*, const Row*> Find(std::string_view recv, std::string_view name) const;
};

struct TableAsk {
  const Workspace* ws = nullptr;
  wstring dir;
  const Context* ctx = nullptr;
  bool any = false;    // every file, whatever its constraints
  bool tests = false;  // the _test.go files too
  bool force = false;  // look at every stub again
  const std::atomic<bool>* cancel = nullptr;
};
// nullptr when cancelled.
std::shared_ptr<const Table> TableFor(const TableAsk& ask);
size_t TableBytes();
void DropTables();

}  // namespace lang::go
