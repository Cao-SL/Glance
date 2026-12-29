// The workspace index: the declaration part of the Unit (model.h) of every source file of the open folder, kept on disk
// and read through memory mapping, and the questions that can be asked of it.
//
// How it is used:
//   auto snap = lang::index::Current();         // any thread, takes nanoseconds, never null
//   for (auto& hit : snap->Exact("Widget")) ... // everything asked of one Snapshot sees one state of the workspace
//
// A Snapshot never changes. The indexer (indexer.cpp) replaces the current one when files were parsed, removed or
// compacted; whoever holds an older one keeps reading that one. Do not keep one for long (ask for Current() per user
// action): it keeps the replaced segment files on disk from being deleted.
//
// What costs what (measured with 24,000 files and 1.46 million declarations): Exact, KnownKind, FilesWith and UnitOf touch a
// few pages per segment (microseconds; a few milliseconds when those have to come from the disk) and may be called on the
// UI thread; so may Prefix (about a millisecond, 3 for a single letter). Fuzzy looks at every declared name (5 to 50 ms at
// that size, 100 at worst): call it on a worker for a large workspace (see quickpick.cpp).
//
// Which declarations are found by name: those with a name and a name token (Decl::nameSpan not empty) that can be
// named from outside their function. Parameters, type parameters, locals, anonymous objects and everything with
// F_Local are only in the Unit.
//
// Paths: given and returned as absolute paths; compared without regard to case.
#pragma once
#include "../model.h"

struct Lang;
namespace sym {
enum class Kind : uint8_t;
}

namespace lang::index {

struct LineCol {
  uint32_t line = 0;   // 0-based
  uint32_t col16 = 0;  // UTF-16 column in the line, 0-based
  bool operator==(const LineCol&) const = default;
};

// Where a file is in one Snapshot; means nothing in another one.
struct FileRef {
  uint32_t seg = kNone, file = kNone;  // an overlay: seg = kOverlay, file = its number
  static constexpr uint32_t kOverlay = 0xFFFFFFFE;
  bool ok() const { return seg != kNone; }
  bool operator==(const FileRef&) const = default;
};

// One declaration found by name.
struct DeclHit {
  FileRef file;
  DeclId decl = kNone;  // in that file's Unit (see UnitAt)
  string name;
  string container;     // the name of the nearest enclosing declaration that has one; "" at file level
  DeclKind kind = DeclKind::Variable;
  uint32_t flags = 0;   // DeclFlag
  uint32_t pos = 0;     // Decl::nameSpan.pos: byte offset in the UTF-8 text (as DecodeText gives it, no BOM)
  LineCol at;           // the same place as line and column. (Of a destructor ~Name written by the older extractor
                        // this is the class name behind the '~'.)
  int score = 0;        // Fuzzy only
};

// A name some file declares (Prefix).
struct NameHit {
  string name;
  uint8_t kinds = 0;     // NameKind bits: what it is declared as, anywhere
  sym::Kind Best() const;  // types first, then functions, constants, others
};
enum NameKind : uint8_t { N_Type = 1, N_Function = 2, N_Constant = 4, N_Variable = 8 /* also fields, properties */ };

// The declaration part of a file.
struct FileUnit {
  wstring path;
  std::shared_ptr<const Unit> unit;  // never null
  std::vector<LineCol> at;  // per decl: the place of its nameSpan (0:0 when that is empty)
  int group = 0;            // sym::Group of its language
  uint64_t size = 0, mtime = 0;  // of the file when it was parsed (0 for an overlay)
  bool overlay = false;
};

class Snapshot {
 public:
  virtual ~Snapshot() = default;
  virtual const wstring& Root() const = 0;
  virtual size_t FileCount() const = 0;    // files with a Unit
  virtual uint64_t DeclCount() const = 0;  // declarations that can be found by name

  // Every declaration called exactly `name` (case matters), in the order of the file list, within a file in text
  // order. `group`: only files of that language group (sym::Group), -1 = all. At most `limit`, the first ones found (then
  // which files they are from is not specified).
  virtual std::vector<DeclHit> Exact(std::string_view name, int group = -1, size_t limit = SIZE_MAX) const = 0;
  // The best kind something called `name` is declared as in the group (NameHit::Best's order), without making a list.
  virtual std::optional<sym::Kind> KnownKind(std::string_view name, int group = -1) const = 0;

  // Distinct declared names that start with `prefix` (ASCII letters in either case), the `limit` best: those that
  // match its case first, then shorter ones, then in byte order.
  virtual std::vector<NameHit> Prefix(std::string_view prefix, size_t limit) const = 0;

  // The `limit` declarations whose names match best as FuzzyPattern scores them (+2 for types, +1 for functions, as
  // the symbol picker always did), best first; equal scores: shorter names, then name, path and position. With
  // !variables, names only declared as variables or fields are left out. Stops and returns {} once *cancel is true.
  virtual std::vector<DeclHit> Fuzzy(std::wstring_view pattern, size_t limit, bool variables = true,
                                     const std::atomic<bool>* cancel = nullptr) const = 0;

  // The files whose code contains the identifier (Unit::idents), sorted. A file not listed cannot mention it, except one
  // that is not indexed (see the skipped files in State()).
  virtual std::vector<wstring> FilesWith(std::string_view ident, int group = -1) const = 0;

  // The stored Unit of a file; null when it is not indexed. Decoded on every call (20 to 50 us for a usual
  // file): keep it while working with it. `Unit::bodies` is false, except for an overlay registered with bodies.
  virtual std::shared_ptr<const FileUnit> UnitOf(const wstring& path) const = 0;
  virtual std::shared_ptr<const FileUnit> UnitAt(FileRef file) const = 0;
  virtual FileRef Find(const wstring& path) const = 0;
  virtual wstring PathOf(FileRef file) const = 0;
  // The declarations of a file that can be found by name, in text order.
  virtual std::vector<DeclHit> Declarations(FileRef file) const = 0;
  // Every file with a Unit; return false to stop.
  virtual void EachFile(const std::function<bool(FileRef)>& fn) const = 0;

  // The declarations enclosing a hit, outermost first, without the hit itself.
  virtual std::vector<DeclHit> Chain(const DeclHit& hit) const = 0;
  // The direct children of a declaration in its own file (members, parameters, type parameters), in text order.
  // decl = kNone: the declarations at file level. (The other parts of a partial type are separate hits of Exact.)
  virtual std::vector<DeclHit> Members(FileRef file, DeclId decl) const = 0;
};

// The present state. Before a folder is open: an empty one.
std::shared_ptr<const Snapshot> Current();

// ---------------------------------------------------------------- overlays
// The Unit of an open document with unsaved changes takes the place of the stored one in every query of the snapshots
// made from now on, until it is removed or replaced. `text` is what it was parsed from (positions become lines with
// it; not kept). The path need not be in the folder. Any thread. The cost is that of sorting the unit's names.
void SetOverlay(const wstring& path, std::shared_ptr<const Unit> unit, std::string_view text);
void RemoveOverlay(const wstring& path);
// The present state with such a Unit in it for the caller alone: nobody else sees it (an older version of a file).
std::shared_ptr<const Snapshot> CurrentWith(const wstring& path, std::shared_ptr<const Unit> unit, std::string_view text);

// ---------------------------------------------------------------- the indexer
// The folder was opened ("" = closed): what was stored of it is there shortly after (milliseconds; half a second
// for a million declarations from a busy disk); what an earlier
// folder's indexer still does is cancelled.
void Open(const wstring& root);
// These paths (absolute; files or folders) were reported as changed. Only noted: the next Rebuild looks at them.
void Changed(const std::vector<wstring>& paths);
// The file list (fileindex::Get) is ready or changed, or listed files did: brings the index up to date in the
// background. UI thread. Opens the folder first when it is another one.
void Rebuild(const wstring& root);
// There is work under way or waiting (what is not found yet may still turn up).
bool Building();
// UI thread: the snapshot was replaced and is complete.
extern std::function<void()> onReady;

// Parses a file's text as the indexer does: with the language's front end, or where there is none with the older
// extractor (declarations only). False when cancelled.
bool ParseStub(const ::Lang* lang, const wstring& path, std::string_view text, Unit& out,
               const std::atomic<bool>* cancel = nullptr);
// What a declaration is in the terms of the older module.
sym::Kind SymKind(DeclKind kind, uint32_t flags);

// Test hooks, "lang index ...": see indexer.cpp.
wstring Remote(const wstring& arg);

}  // namespace lang::index
