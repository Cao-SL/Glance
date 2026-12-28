// The files of one workspace's index: a folder with immutable segments, a small manifest that says which of them count
// and which of their files are superseded, and a lock (see store.cpp).
#pragma once
#include "segment.h"

namespace lang::core {

struct Entry {
  std::shared_ptr<const Segment> seg;
  std::shared_ptr<const std::vector<uint8_t>> dead;  // a bit per file: superseded or removed
  uint32_t deadCount = 0;
  bool Dead(uint32_t f) const { return f / 8 < dead->size() && ((*dead)[f / 8] >> (f % 8) & 1); }
};
using Entries = std::vector<Entry>;
Entry MakeEntry(std::shared_ptr<const Segment> seg);
// `e` with more files dead.
void Kill(Entry& e, const std::vector<uint32_t>& files);

struct Limits {
  uint64_t segment = 64ull << 20;    // compaction makes none larger than this
  uint64_t workspace = 1ull << 30;   // an index larger than this takes no more files
  uint64_t total = 2ull << 30;       // of all workspaces
  uint64_t fileBytes = 4ull << 20;   // source files larger than this are skipped
  uint64_t maxAgeDays = 60;          // an index not opened for this long is deleted
  size_t batch = 12u << 20;          // memory that parsed files may take before a segment is written
};
extern Limits g_limits;

// Used by one thread at a time (the indexer's worker).
class Store {
 public:
  explicit Store(const wstring& root);
  ~Store();
  // Reads the manifest if it changed since: true when Get() is another list now.
  bool Load();
  const Entries& Get() const { return entries_; }
  enum class Lock { Held, Busy };
  // Only the holder writes. Without a place to write to it is always Held (nothing is shared then). Follow with Load().
  Lock TryLock();
  void Unlock();
  bool MayWrite() const { return !persistent_ || lock_ != INVALID_HANDLE_VALUE; }  // (Load can lose the lock: see there)
  // Writes a batch to where segments can be written: the folder; else a temporary one; else memory.
  std::shared_ptr<const Segment> Write(Batch& b);
  // Makes this the list; saved when the index is persistent.
  void Commit(Entries next);
  // One round of merging, if there is anything worth it.
  bool Compact(const std::atomic<bool>& cancel, bool all = false);
  void RemoveGarbage();        // segment files that belong to nothing
  void PruneOthers();          // other workspaces' indexes: too old, too much
  bool Persistent() const { return persistent_; }
  const wstring& Dir() const { return dir_; }
  const wstring& Problem() const { return problem_; }  // why it is not persistent; "" when it is
  uint64_t Bytes() const;
  // Counted for the state output.
  int lost = 0, merges = 0;

 private:
  enum class Read { Ok, Missing, Bad, Other };
  Read ReadManifest(const wstring& dir, struct Manifest& m) const;
  bool WriteManifest(const Entries& e);
  void ChooseDir();
  void GiveUp(const wstring& what, DWORD code);
  Target NextTarget();
  wstring SegPath(uint32_t id) const;

  wstring root_, dir_, temp_, problem_;
  bool persistent_ = true, tempFailed_ = false, noMerge_ = false;
  HANDLE lock_ = INVALID_HANDLE_VALUE, open_ = INVALID_HANDLE_VALUE, tempOpen_ = INVALID_HANDLE_VALUE;
  uint64_t generation_ = 0;
  uint32_t nextId_ = 1;
  int lockErrors_ = 0;
  Entries entries_;
};

wstring IndexRoot();  // the folder with the indexes of all workspaces
}  // namespace lang::core
