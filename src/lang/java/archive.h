// The files Java libraries come in, read only: .jar / .zip / .jmod, and the "modules" file of a JDK. Every number read from
// one is checked: a damaged file gives fewer entries or no data, never more than that. No file is kept open.
#pragma once
#include "../../base.h"

namespace lang::java {

using sv = std::string_view;

class Archive {
 public:
  struct Entry {
    uint64_t at = 0;         // zip: of the local header; jimage: of the data
    uint32_t packed = 0, size = 0;
    uint32_t name = 0;       // in names_
    uint16_t len = 0;
    uint8_t method = 0;      // of a zip: 0 stored, 8 deflated; 255: not readable
  };
  // nullptr when it is no such file. `keep`: how much to cut off the front of a name, or -1: it is not wanted.
  using Keep = int (*)(sv name);
  static std::shared_ptr<const Archive> Open(const wstring& path, Keep keep);
  const wstring& Path() const { return path_; }
  size_t Count() const { return entries_.size(); }
  sv Name(size_t i) const { return sv(names_).substr(entries_[i].name, entries_[i].len); }
  // The index of the entry with this name, or -1. (The entries are sorted by name.)
  int Find(sv name) const;
  size_t LowerBound(sv name) const;  // the first one that is not less
  bool Read(size_t i, string& out) const;
  size_t Bytes() const { return sizeof *this + entries_.capacity() * sizeof(Entry) + names_.capacity(); }

 private:
  bool OpenZip(HANDLE f, uint64_t size, Keep keep);
  bool OpenImage(HANDLE f, uint64_t size, Keep keep);
  void Add(const Entry& e, sv name);
  wstring path_;
  std::vector<Entry> entries_;
  string names_;
  bool image_ = false;
};

// Raw deflate data; `out` has the expected size already. False when the data is damaged or does not fill it exactly.
bool Inflate(sv in, char* out, size_t size);

struct FileStamp {
  uint64_t size = 0, time = 0;
  bool operator==(const FileStamp&) const = default;
};
FileStamp StampOf(const wstring& path);  // zeros: not there
bool ReadWhole(const wstring& path, string& out, size_t max = 16 << 20);

}  // namespace lang::java
