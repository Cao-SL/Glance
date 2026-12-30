// Huge file engine: read at offsets through a small block cache (never mapped), background line index, line-level
// edit pieces, streaming save.
#pragma once
#include "findbar.h"
#include "textio.h"

class HugeDoc : public std::enable_shared_from_this<HugeDoc> {
 public:
  // Any thread (a file on a network path is opened on a worker: OpenNetFile).
  static std::shared_ptr<HugeDoc> Open(const wstring& path, wstring* err);
  // Lets go of a document (the caller's reference). On a network path, when nothing else holds it, its indexer is
  // stopped and its file closed on a worker (a read may be waiting for a share that does not answer), and the last
  // reference is dropped on the UI thread after that. Any thread.
  static void Discard(std::shared_ptr<HugeDoc> d);
  ~HugeDoc();
  // The same file opened again after it grew by appends (follow mode, logview.h; the caller checked the bytes it
  // had did not change): a new document with this one's encoding whose index resumes from this one's last
  // checkpoint, so only the appended part is scanned. Needs Indexed(); null when the file cannot be opened.
  std::shared_ptr<HugeDoc> Grown(wstring* err) const;
  // Calls fn(line, bytes) for the lines of the file from `fromLine` on, in order (bytes: the line without its end,
  // in fmt's encoding); stops when fn returns false. The lines are the ones shown while there are no edits. Safe on
  // a worker thread: reads the file only (keep a reference to the document meanwhile). `bytes` is valid during the
  // call only: copy what must outlive it.
  void ForEachLine(uint64_t fromLine, const std::function<bool(uint64_t line, std::string_view bytes)>& fn) const;

  wstring path;
  TextFormat fmt;
  uint64_t Size() const { return size_; }
  bool Indexed() const { return indexed_; }
  double Progress() const { return size_ ? (double)indexedBytes_ / size_ : 1.0; }
  uint64_t LineCount() const;  // grows while indexing
  std::function<void()> onProgress;  // UI thread, throttled
  std::function<void()> onIndexed;   // UI thread

  // Line text decoded to UTF-16 (no EOL).
  bool GetLine(uint64_t line, wstring& out) const;
  bool LineHasEol(uint64_t line) const;

  // Editing (only once indexed). All edits are "replace `count` lines starting at `first` with `lines`".
  bool CanEdit() const { return indexed_ && !saving_; }
  void Replace(uint64_t first, uint64_t count, std::vector<wstring> lines, bool mergeUndo = false);
  bool Undo(uint64_t* caretLine = nullptr);
  bool Redo(uint64_t* caretLine = nullptr);
  bool Dirty() const { return dirty_; }
  // (nothing can be edited before it is indexed; while it is indexed, again after a save, there are no pieces yet)
  bool Edited() const { return indexed_ && (pieces_.size() != 1 || !pieces_[0].orig); }
  // Streams to a temp file then replaces the target; re-indexes afterwards. Runs on a worker thread.
  void SaveAsync(const wstring& target, std::function<void(bool ok, wstring err)> done);
  bool Saving() const { return saving_; }
  // The file's time stamp right after the last save ended (taken where the file was reopened: on a worker for a
  // network path), 0 before any.
  uint64_t SavedTime() const { return savedTime_; }

  struct Hit {
    uint64_t line = 0;
    uint32_t col = 0, len = 0;  // UTF-16 units
  };
  // Searches from (line, col). Returns false if not found or cancelled.
  bool Find(const FindOpts& o, uint64_t line, uint32_t col, bool forward, Hit& out, const std::atomic<bool>& cancel) const;
  // Lines in [first, first+count) with matches, for highlighting visible text.
  void FindInLine(const FindOpts& o, const wstring& text, std::vector<std::pair<uint32_t, uint32_t>>& out) const;

 private:
  // The file is read with ReadFile at offsets, never mapped: a file with a mapped view cannot be truncated, so a
  // logger rotating with copytruncate (or any writer's SetEndOfFile) would fail while it is shown, and a mapping of a
  // file on a share that drops faults. The handle shares read, write and delete: the file can be appended to,
  // truncated, renamed or deleted meanwhile (bytes that are gone read as zeros until it is opened again).
  HANDLE file_ = INVALID_HANDLE_VALUE;
  uint64_t size_ = 0;
  struct Block {
    uint64_t start = 0;
    string bytes;
  };
  // Reads for one thread / one walk: the pointer At() returns holds n bytes (zeros past the end of the file) and
  // stays valid until the next At(). Sequential readers (the indexer, whole-file walks) read 1 MB blocks of their
  // own; the others share the document's block cache.
  class Reader {
   public:
    explicit Reader(const HugeDoc& d, bool sequential = false) : d_(d), seq_(sequential) {}
    const char* At(uint64_t pos, size_t n);
    // the bytes from pos on that the block holding it has (avail: how many; at least one before the end of the file)
    const char* Peek(uint64_t pos, size_t& avail);
    unsigned char Byte(uint64_t pos) { return (unsigned char)*At(pos, 1); }

   private:
    void Load(uint64_t pos, size_t n);
    const HugeDoc& d_;
    bool seq_;
    std::shared_ptr<const Block> cur_;
    string scratch_;
  };
  // [pos, pos+n) into out (zeros past the end); false when the file could not give all of them (truncated, read error)
  bool ReadRange(uint64_t pos, size_t n, string& out) const;
  std::shared_ptr<const Block> CachedBlock(uint64_t start) const;
  mutable std::mutex cacheMu_;
  mutable std::vector<std::pair<uint64_t, std::shared_ptr<const Block>>> cache_;  // (last use, block)
  mutable uint64_t cacheTick_ = 0;
  size_t bom_ = 0;
  int unit_ = 1;  // 2 for UTF-16
  // index
  mutable std::mutex mu_;
  std::vector<uint64_t> checkpoints_;  // byte offset of every 64th original line
  std::atomic<uint64_t> origLines_{0}, indexedBytes_{0};
  std::atomic<bool> indexed_{false}, stop_{false}, saving_{false};
  job::Thread indexer_;
  int gen_ = 0;
  // pieces
  struct Line {
    wstring text;
    bool eol = true;
  };
  struct Piece {
    bool orig = true;
    uint64_t first = 0, count = 0;               // original line range
    std::shared_ptr<const std::vector<Line>> added;  // when !orig
    uint64_t Count() const { return orig ? count : added->size(); }
  };
  std::vector<Piece> pieces_;
  std::vector<std::vector<Piece>> undo_, redo_;
  std::vector<uint64_t> undoLine_, redoLine_;
  uint64_t lastEditLine_ = UINT64_MAX, lastEditTime_ = 0;
  bool dirty_ = false;

  bool Map(const wstring& p, wstring* err, bool detect = true);  // detect: the encoding from the first bytes
  void Unmap();
  // Map in two halves: opening the file and reading its head (any thread), taking it over (the document's thread)
  struct Opened {
    HANDLE h = INVALID_HANDLE_VALUE;
    uint64_t size = 0;
    string head;  // the first 64 KB (detect)
    wstring err;
    ~Opened() {
      if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
  };
  static bool OpenAt(const wstring& p, Opened& o, bool detect);
  void Install(Opened& o, bool detect);
  // the end of a save to a network path: the temp file moved over the target and opened again on a worker
  void FinishSaveNet(std::shared_ptr<HugeDoc> self, wstring tmp, wstring target, std::function<void(bool, wstring)> done);
  uint64_t savedTime_ = 0;
  void StartIndex();
  // indexes from line `fromLine`, which starts at byte `fromPos` (checkpoints_ holds those before it)
  void StartIndexAt(uint64_t fromLine, uint64_t fromPos);
  void IndexProc(int gen, uint64_t line, uint64_t pos);
  uint64_t NextLineStart(Reader& r, uint64_t pos) const;  // start of the following line (soft-breaks long lines)
  uint64_t OrigLineStart(Reader& r, uint64_t line) const;
  uint64_t OrigLineStart(uint64_t line) const {
    Reader r(*this);
    return OrigLineStart(r, line);
  }
  void OrigLineRange(Reader& r, uint64_t line, uint64_t& a, uint64_t& b, uint64_t& next) const;  // b excludes EOL
  wstring Decode(const char* p, size_t n) const;
  string Encode(const wstring& s) const;
  bool Locate(uint64_t line, size_t& piece, uint64_t& offset) const;
  uint64_t OrigLineOfOffset(uint64_t pos) const;
  bool FindRaw(const string& needle, bool icase, bool word, uint64_t from, uint64_t to, bool forward, uint64_t& hit,
               const std::atomic<bool>& cancel) const;
};
