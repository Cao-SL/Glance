// Huge file engine: memory-mapped, background line index, line-level edit pieces, streaming save.
#pragma once
#include "findbar.h"
#include "textio.h"

class HugeDoc {
 public:
  static std::shared_ptr<HugeDoc> Open(const wstring& path, wstring* err);
  ~HugeDoc();
  // The same file mapped again after it grew by appends (follow mode, logview.h; the caller checked the bytes it
  // had did not change): a new document with this one's encoding whose index resumes from this one's last
  // checkpoint, so only the appended part is scanned. Needs Indexed(); null when the file cannot be mapped.
  std::shared_ptr<HugeDoc> Grown(wstring* err) const;
  // Calls fn(line, bytes) for the lines of the file from `fromLine` on, in order (bytes: the line without its end,
  // in fmt's encoding); stops when fn returns false. The lines are the ones shown while there are no edits. Safe on
  // a worker thread: reads the mapping only (keep a reference to the document meanwhile).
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
  bool Edited() const { return pieces_.size() != 1 || !pieces_[0].orig; }
  // Streams to a temp file then replaces the target; re-indexes afterwards. Runs on a worker thread.
  void SaveAsync(const wstring& target, std::function<void(bool ok, wstring err)> done);
  bool Saving() const { return saving_; }

  struct Hit {
    uint64_t line = 0;
    uint32_t col = 0, len = 0;  // UTF-16 units
  };
  // Searches from (line, col). Returns false if not found or cancelled.
  bool Find(const FindOpts& o, uint64_t line, uint32_t col, bool forward, Hit& out, const std::atomic<bool>& cancel) const;
  // Lines in [first, first+count) with matches, for highlighting visible text.
  void FindInLine(const FindOpts& o, const wstring& text, std::vector<std::pair<uint32_t, uint32_t>>& out) const;

 private:
  HANDLE file_ = INVALID_HANDLE_VALUE, map_ = nullptr;
  const char* data_ = nullptr;
  uint64_t size_ = 0;
  size_t bom_ = 0;
  int unit_ = 1;  // 2 for UTF-16
  // index
  mutable std::mutex mu_;
  std::vector<uint64_t> checkpoints_;  // byte offset of every 64th original line
  std::atomic<uint64_t> origLines_{0}, indexedBytes_{0};
  std::atomic<bool> indexed_{false}, stop_{false}, saving_{false};
  std::thread indexer_;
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
  void StartIndex();
  // indexes from line `fromLine`, which starts at byte `fromPos` (checkpoints_ holds those before it)
  void StartIndexAt(uint64_t fromLine, uint64_t fromPos);
  void IndexProc(int gen, uint64_t line, uint64_t pos);
  uint64_t NextLineStart(uint64_t pos) const;  // start of the following line (soft-breaks long lines)
  uint64_t OrigLineStart(uint64_t line) const;
  void OrigLineRange(uint64_t line, uint64_t& a, uint64_t& b, uint64_t& next) const;  // b excludes EOL
  wstring Decode(const char* p, size_t n) const;
  string Encode(const wstring& s) const;
  bool Locate(uint64_t line, size_t& piece, uint64_t& offset) const;
  uint64_t OrigLineOfOffset(uint64_t pos) const;
  bool FindRaw(const string& needle, bool icase, bool word, uint64_t from, uint64_t to, bool forward, uint64_t& hit,
               const std::atomic<bool>& cancel) const;
};
