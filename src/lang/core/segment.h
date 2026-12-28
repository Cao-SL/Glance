// A segment: an immutable file with the Units of some source files and the tables that find things in them (the format
// is described in segment.cpp). Read through memory mapping, written once from a batch of parsed files or by merging
// segments.
#pragma once
#include "index.h"

namespace lang::core {
using index::LineCol;

constexpr uint32_t kFormat = 1;  // of segments and manifest; another one: the index is built anew. Raise it whenever the
                                 // layout, or the meaning or numbering of any enum in model.h that is stored, changes.

uint64_t Hash64(const void* p, size_t n, uint64_t seed = 0);
// The order of names: ASCII letters without case first, then byte order. Names with a common prefix (in any case) are
// contiguous.
int CompareNames(std::string_view a, std::string_view b);
uint64_t PathHash(const wstring& rel);
// Whether a declaration is found by name, and as what (index::NameKind).
bool Findable(const Decl& d);
uint8_t KindBit(DeclKind k, uint32_t flags);
uint32_t NameMask(std::string_view name);  // which characters occur, for the fuzzy search
std::vector<LineCol> Places(const Unit& u, std::string_view text);
Atom ContainerOf(const Unit& u, DeclId d);

// What is read does not match its checksum, or makes no sense. Thrown by every reading function of Segment.
struct Damaged {};

enum class FileStatus : uint8_t { Ok, TooLarge, Binary };

struct FileRec {
  uint64_t mtime = 0, size = 0;
  uint32_t unitOff = 0, unitLen = 0;
  uint32_t pathOff = 0, pathLen = 0;
  uint32_t decls = 0;     // findable ones
  uint32_t producer = 0;  // which build of the parsers made it (see indexer.cpp)
  uint8_t group = 0;
  FileStatus status = FileStatus::Ok;
  uint16_t reserved = 0;
  uint32_t reserved2 = 0;
};
static_assert(sizeof(FileRec) == 48);

struct Posting {
  uint32_t file = 0, decl = 0, flags = 0, pos = 0;
  LineCol at;
  uint32_t container = kNone;  // name id
  DeclKind kind = DeclKind::Variable;
};

// Reads variable-length numbers; throws Damaged at the end.
struct In {
  const uint8_t *p = nullptr, *e = nullptr;
  bool more() const { return p < e; }
  uint8_t B() {
    if (p >= e) throw Damaged{};
    return *p++;
  }
  uint32_t V() {
    if (p < e && *p < 0x80) return *p++;
    uint32_t v = 0;
    for (int s = 0; s < 35; s += 7) {
      uint8_t b = B();
      v |= (uint32_t)(b & 0x7F) << s;
      if (b < 0x80) return v;
    }
    throw Damaged{};
  }
  int32_t Z() {
    uint32_t v = V();
    return (int32_t)(v >> 1) ^ -(int32_t)(v & 1);
  }
};
// Reads one posting of a name; `prev` carries the file of the one before (start with 0).
Posting ReadPosting(In& in, uint32_t& prev);

enum Section { S_Names, S_NameBlocks, S_Masks, S_Kinds, S_HashDir, S_HashFp, S_HashId, S_Decls, S_DeclOff, S_Idents,
               S_IdentOff, S_Units, S_Files, S_Paths, S_PathHash, S_Count };

struct Header {
  char magic[8];
  uint32_t format, id;
  uint64_t tag;       // random; the manifest has it too
  uint64_t fileSize;
  uint32_t files, names, declared, hashBits;
  uint64_t postings, identPostings;
  uint64_t sumsOff;
  uint32_t sums, reserved;
  uint64_t sumsHash;
  struct { uint64_t off, len; } sec[S_Count];
  uint64_t hash;      // of everything before it
};

class Segment {
 public:
  ~Segment();
  // Null when it is missing, cut short, of another format or not the one meant. (Checks the header only; the rest is
  // checked block by block when first read.)
  static std::shared_ptr<const Segment> Open(const wstring& path, uint32_t id, uint64_t tag, bool deleteOnClose);
  static std::shared_ptr<const Segment> FromMemory(std::vector<uint8_t>&& bytes);

  uint32_t Files() const { return h_.files; }
  uint32_t Names() const { return h_.names; }
  uint32_t Declared() const { return h_.declared; }  // names 0 .. Declared()-1 have postings
  uint64_t Postings() const { return h_.postings; }
  uint64_t IdentPostings() const { return h_.identPostings; }
  uint64_t Bytes() const { return h_.fileSize; }
  uint32_t Id() const { return h_.id; }
  uint64_t Tag() const { return h_.tag; }
  bool InMemory() const { return !view_; }

  const FileRec& File(uint32_t f) const;
  std::string_view Path(uint32_t f) const;
  void FindPath(uint64_t hash, const std::function<void(uint32_t)>& fn) const;

  void Name(uint32_t id, string& out) const;
  uint32_t FindName(std::string_view name) const;  // kNone: not there
  // The first declared name not before `prefix` in the order without case.
  uint32_t LowerBound(std::string_view prefix) const;
  // The names from <= id < to one after the other.
  class NameIter {
   public:
    NameIter(const Segment& s, uint32_t from, uint32_t to);
    bool Next();  // false at the end
    uint32_t id = 0;
    string name;

   private:
    const Segment* s_;
    uint32_t next_, to_, window_;  // window_: names below it are in in_
    In in_;
  };
  // fn(id, name) for from <= id < to; return false to stop.
  template <class F>
  void EachName(uint32_t from, uint32_t to, F fn) const {
    for (NameIter it(*this, from, to); it.Next();)
      if (!fn(it.id, std::string_view(it.name))) return;
  }
  const uint32_t* Masks() const { return (const uint32_t*)All(S_Masks); }
  const uint8_t* Kinds() const { return All(S_Kinds); }
  uint8_t KindsOf(uint32_t id) const { return *At(S_Kinds, id, 1); }
  In Decls(uint32_t id) const { return Range(S_Decls, S_DeclOff, id); }
  In Idents(uint32_t id) const { return Range(S_Idents, S_IdentOff, id); }

  void Decode(uint32_t file, Unit& u, std::vector<LineCol>& at) const;
  // The stored form: the name ids of its atoms (without atom 0), and the rest.
  void Raw(uint32_t file, std::vector<uint32_t>& atoms, std::string_view& rest) const;

  void CheckAll() const;       // reads everything against the checksums
  void Trim() const;           // gives the pages back to the system (they stay in its cache)
  void WarmHash() const;       // reads what looking up a name that is not there needs
  mutable std::atomic<bool> damaged{false};

 private:
  Segment() = default;
  bool Init();
  const uint8_t* At(int s, uint64_t off, uint64_t len) const;
  const uint8_t* All(int s) const { return At(s, 0, h_.sec[s].len); }
  In NameBlocks(uint32_t from, uint32_t to) const;
  In Range(int data, int offsets, uint32_t id) const;

  Header h_{};
  const uint8_t* base_ = nullptr;
  void* view_ = nullptr;
  HANDLE file_ = INVALID_HANDLE_VALUE;  // only while the file goes with it (deleteOnClose)
  std::vector<uint8_t> mem_;
  mutable std::vector<std::atomic<uint32_t>> checked_;
};

// Where a segment is written: a file, or memory (path empty).
struct Target {
  wstring path;
  uint32_t id = 0;
  bool deleteOnClose = false;
};

// The files parsed since the last segment was written.
class Batch {
 public:
  Batch();
  ~Batch();
  void Add(const string& rel, FileRec rec, const Unit* u, const std::vector<LineCol>* at);
  uint32_t Files() const;
  size_t Memory() const;  // about how much it holds
  // Writes and opens the segment. Null when it could not be written (`err` = the Win32 error).
  std::shared_ptr<const Segment> Write(const Target& t, DWORD& err);

 private:
  struct Impl;
  std::unique_ptr<Impl> i_;
};

// One segment with the live files of several, in the same order. `dead`: a bit per file of each. Null when it could
// not be written, or cancelled (err = 0). Throws Damaged (marks which one).
struct MergeInput {
  std::shared_ptr<const Segment> seg;
  std::vector<uint8_t> dead;
  bool Dead(uint32_t f) const { return f / 8 < dead.size() && (dead[f / 8] >> (f % 8) & 1); }
};
std::shared_ptr<const Segment> Merge(const std::vector<MergeInput>& in, const Target& t, const std::atomic<bool>& cancel,
                                     DWORD& err);

// ---- test hooks
// Ends the process at a point of writing: 1 in the middle of a segment, 2 segment written, manifest not, 3 new manifest
// written but not in place, 4 manifest in place, replaced segments still there, 5 in the middle of a merge.
extern std::atomic<int> g_crashAt;
extern std::atomic<int> g_crashSkip;  // passes this many times first
void CrashPoint(int n);
extern std::atomic<uint64_t> g_writeLimit;  // bytes that can still be written before the "disk" is full
}  // namespace lang::core
