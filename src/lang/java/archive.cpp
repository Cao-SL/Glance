// See archive.h.
#include "archive.h"

namespace lang::java {
namespace {

uint16_t U16(const char* p) {
  uint16_t v;
  memcpy(&v, p, 2);
  return v;
}
uint32_t U32(const char* p) {
  uint32_t v;
  memcpy(&v, p, 4);
  return v;
}
uint64_t U64(const char* p) {
  uint64_t v;
  memcpy(&v, p, 8);
  return v;
}

bool ReadAt(HANDLE f, uint64_t at, char* to, size_t n) {
  while (n) {
    OVERLAPPED o{};
    o.Offset = (DWORD)at, o.OffsetHigh = (DWORD)(at >> 32);
    DWORD got = 0;
    const DWORD want = (DWORD)std::min<size_t>(n, 64 << 20);
    if (!ReadFile(f, to, want, &got, &o) || !got) return false;
    at += got, to += got, n -= got;
  }
  return true;
}
bool ReadAt(HANDLE f, uint64_t at, string& to, size_t n) {
  to.resize(n);
  return ReadAt(f, at, to.data(), n);
}
HANDLE OpenRead(const wstring& path) {
  return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
}

constexpr size_t kMaxEntry = 64 << 20;       // a class or a source file
constexpr size_t kMaxDirectory = 256 << 20;  // the list of the entries

// ---------------------------------------------------------------- inflate
// Codes up to kFast bits are looked up at once; longer ones bit by bit from there (canonical codes).
struct Huffman {
  static constexpr int kFast = 9;
  uint16_t fast[1 << kFast];  // length << 9 | symbol; 0: longer, or no such code
  uint16_t count[16], symbol[288];
  bool Build(const uint8_t* len, int n) {
    memset(count, 0, sizeof count), memset(fast, 0, sizeof fast);
    for (int i = 0; i < n; i++) count[len[i]]++;
    count[0] = 0;
    int left = 1;
    uint16_t offs[16], code[16];
    offs[1] = 0, code[0] = 0;
    for (int i = 1; i < 16; i++) {
      left = left * 2 - count[i];
      if (left < 0) return false;  // more codes than there can be
      if (i < 15) offs[i + 1] = offs[i] + count[i];
    }
    uint16_t c = 0;
    for (int i = 1; i < 16; i++) c = (uint16_t)((c + count[i - 1]) << 1), code[i] = c;
    for (int i = 0; i < n; i++) {
      const int l = len[i];
      if (!l) continue;
      symbol[offs[l]++] = (uint16_t)i;
      uint32_t v = code[l]++, r = 0;
      if (l > kFast) continue;
      for (int b = 0; b < l; b++) r |= (v >> b & 1) << (l - 1 - b);
      for (; r < 1u << kFast; r += 1u << l) fast[r] = (uint16_t)(l << 9 | i);
    }
    return true;
  }
};

struct Bits {
  const uint8_t *p, *e;
  uint64_t v = 0;
  int n = 0;
  bool bad = false;
  void Fill() {
    while (n <= 56) {
      if (p >= e) {  // (what is asked for beyond the end shows in `n`)
        if (n < 0) bad = true;
        return;
      }
      v |= (uint64_t)*p++ << n, n += 8;
    }
  }
  uint32_t Get(int k) {
    if (n < k) Fill();
    if (n < k) return bad = true, 0;
    const uint32_t r = (uint32_t)(v & ((1ull << k) - 1));
    v >>= k, n -= k;
    return r;
  }
  int Symbol(const Huffman& h) {
    if (n < 15) Fill();
    const uint16_t f = h.fast[v & ((1 << Huffman::kFast) - 1)];
    if (f) {
      const int l = f >> 9;
      if (l > n) return bad = true, -1;
      v >>= l, n -= l;
      return f & 511;
    }
    int code = 0, first = 0, index = 0;
    for (int l = 1; l < 16; l++) {
      if (l > n) break;
      code |= (int)(v >> (l - 1) & 1);
      const int c = h.count[l];
      if (code - c < first) {
        v >>= l, n -= l;
        return h.symbol[index + (code - first)];
      }
      index += c, first = (first + c) << 1, code <<= 1;
    }
    return bad = true, -1;
  }
};

constexpr uint16_t kLenBase[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr uint8_t kLenBits[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr uint16_t kDistBase[] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr uint8_t kDistBits[] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

}  // namespace

bool Inflate(sv in, char* out, size_t size) {
  Bits b{(const uint8_t*)in.data(), (const uint8_t*)in.data() + in.size()};
  size_t at = 0;
  auto tables = std::make_unique<Huffman[]>(2);
  Huffman &lit = tables[0], &dist = tables[1];
  for (bool last = false; !last;) {
    last = b.Get(1) != 0;
    const uint32_t type = b.Get(2);
    if (b.bad || type == 3) return false;
    if (type == 0) {
      b.Get(b.n & 7);
      const uint32_t n = b.Get(16), c = b.Get(16);
      if (b.bad || (n ^ c) != 0xFFFF || n > size - at) return false;
      uint32_t k = 0;
      for (; k < n && b.n >= 8; k++) out[at++] = (char)b.Get(8);
      if ((size_t)(b.e - b.p) < n - k) return false;
      memcpy(out + at, b.p, n - k);
      at += n - k, b.p += n - k;
      if (k < n) b.v = 0, b.n = 0;
      continue;
    }
    uint8_t len[320] = {};
    if (type == 1) {
      int i = 0;
      while (i < 144) len[i++] = 8;
      while (i < 256) len[i++] = 9;
      while (i < 280) len[i++] = 7;
      while (i < 288) len[i++] = 8;
      lit.Build(len, 288);
      memset(len, 5, 30);
      dist.Build(len, 30);
    } else {
      const int nl = (int)b.Get(5) + 257, nd = (int)b.Get(5) + 1, nc = (int)b.Get(4) + 4;
      if (nl > 286 || nd > 30) return false;
      static constexpr uint8_t kOrder[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
      for (int i = 0; i < nc; i++) len[kOrder[i]] = (uint8_t)b.Get(3);
      if (b.bad || !lit.Build(len, 19)) return false;
      memset(len, 0, sizeof len);
      for (int i = 0; i < nl + nd;) {
        const int s = b.Symbol(lit);
        if (s < 0) return false;
        if (s < 16) {
          len[i++] = (uint8_t)s;
          continue;
        }
        uint8_t v = 0;
        int n = 0;
        if (s == 16) {
          if (!i) return false;
          v = len[i - 1], n = 3 + (int)b.Get(2);
        } else {
          n = s == 17 ? 3 + (int)b.Get(3) : 11 + (int)b.Get(7);
        }
        if (b.bad || i + n > nl + nd) return false;
        while (n--) len[i++] = v;
      }
      uint8_t dl[30] = {};
      memcpy(dl, len + nl, (size_t)nd);
      if (!lit.Build(len, nl) || !dist.Build(dl, nd)) return false;
    }
    for (;;) {
      const int s = b.Symbol(lit);
      if (s < 0) return false;
      if (s < 256) {
        if (at >= size) return false;
        out[at++] = (char)s;
        continue;
      }
      if (s == 256) break;
      if (s > 285) return false;
      size_t n = kLenBase[s - 257] + b.Get(kLenBits[s - 257]);
      const int d = b.Symbol(dist);
      if (d < 0 || d > 29) return false;
      const size_t back = kDistBase[d] + b.Get(kDistBits[d]);
      if (b.bad || back > at || n > size - at) return false;
      const char* from = out + at - back;
      if (back >= n) memcpy(out + at, from, n), at += n;
      else
        while (n--) out[at++] = *from++;
    }
  }
  return !b.bad && at == size;
}

// ---------------------------------------------------------------- the list of the entries
void Archive::Add(const Entry& e, sv name) {
  if (name.size() > 0xFFFF || names_.size() + name.size() > 0xFFFFFFF0ull) return;
  Entry x = e;
  x.name = (uint32_t)names_.size(), x.len = (uint16_t)name.size();
  names_ += name;
  entries_.push_back(x);
}

std::shared_ptr<const Archive> Archive::Open(const wstring& path, Keep keep) {
  HANDLE f = OpenRead(path);
  if (f == INVALID_HANDLE_VALUE) return nullptr;
  ScopeExit close{[&] { CloseHandle(f); }};
  LARGE_INTEGER size{};
  char head[4];
  if (!GetFileSizeEx(f, &size) || size.QuadPart < 22 || !ReadAt(f, 0, head, 4)) return nullptr;
  auto a = std::make_shared<Archive>();
  a->path_ = path;
  a->image_ = U32(head) == 0xCAFEDADA;
  if (!(a->image_ ? a->OpenImage(f, (uint64_t)size.QuadPart, keep) : a->OpenZip(f, (uint64_t)size.QuadPart, keep))) return nullptr;
  auto& e = a->entries_;
  std::sort(e.begin(), e.end(), [&](const Entry& x, const Entry& y) { return sv(a->names_).substr(x.name, x.len) < sv(a->names_).substr(y.name, y.len); });
  e.shrink_to_fit(), a->names_.shrink_to_fit();
  return a;
}

bool Archive::OpenZip(HANDLE f, uint64_t size, Keep keep) {
  // the end record: the last 22 bytes, or in front of a comment
  string tail;
  const size_t look = (size_t)std::min<uint64_t>(size, 22 + 65535 + 20);
  size_t end = string::npos;
  for (size_t n : {std::min<size_t>(look, 1024), look}) {
    if (!ReadAt(f, size - n, tail, n)) return false;
    for (size_t i = n - 22 + 1; i-- > 0;)
      if (U32(&tail[i]) == 0x06054B50) {
        end = i;
        break;
      }
    if (end != string::npos) break;
  }
  if (end == string::npos) return false;
  const uint64_t endAt = size - tail.size() + end;
  uint64_t bytes = U32(&tail[end + 12]), offset = U32(&tail[end + 16]);
  uint64_t dirEnd = endAt;
  if (offset == 0xFFFFFFFF || bytes == 0xFFFFFFFF || U16(&tail[end + 10]) == 0xFFFF) {  // zip64
    if (endAt >= 20) {
      char loc[20], rec[56];
      if (ReadAt(f, endAt - 20, loc, 20) && U32(loc) == 0x07064B50) {
        const uint64_t at = U64(loc + 8);
        if (at > size || size - at < 56 || !ReadAt(f, at, rec, 56) || U32(rec) != 0x06064B50) return false;
        bytes = U64(rec + 40), offset = U64(rec + 48), dirEnd = at;
      }
    }
  }
  if (bytes > dirEnd || bytes > kMaxDirectory) return false;
  // (something may stand in front of the archive: the four bytes of a .jmod, a script)
  const uint64_t start = dirEnd - bytes;
  if (offset > start) return false;
  const uint64_t shift = start - offset;
  string dir;
  if (!ReadAt(f, start, dir, (size_t)bytes)) return false;
  for (size_t p = 0; p + 46 <= dir.size() && U32(&dir[p]) == 0x02014B50;) {
    const char* h = &dir[p];
    const size_t n = U16(h + 28), x = U16(h + 30), c = U16(h + 32);
    if (dir.size() - p < 46 + n + x + c) break;
    const sv name(h + 46, n);
    p += 46 + n + x + c;
    const int cut = name.empty() || name.back() == '/' ? -1 : keep(name);
    if (cut < 0) continue;
    Entry e;
    e.method = U16(h + 8) & 1 ? 255 : (uint8_t)U16(h + 10);  // (encrypted)
    e.packed = U32(h + 20), e.size = U32(h + 24);
    e.at = U32(h + 42);
    if (e.at == 0xFFFFFFFF) {  // zip64: sizes that do not fit come first
      const char* q = h + 46 + n;
      for (size_t k = 0; k + 4 <= x;) {
        const size_t len = U16(q + k + 2);
        if (k + 4 + len > x) break;
        if (U16(q + k) == 1) {
          const size_t skip = (e.size == 0xFFFFFFFF ? 8 : 0) + (e.packed == 0xFFFFFFFF ? 8 : 0);
          if (skip + 8 <= len) e.at = U64(q + k + 4 + skip);
        }
        k += 4 + len;
      }
    }
    e.at += shift;
    if (e.at < size) Add(e, name.substr((size_t)cut));
  }
  return true;
}

// jdk.internal.jimage: a header, a hash table (redirect and offsets of the locations), the locations, the strings, the data.
bool Archive::OpenImage(HANDLE f, uint64_t size, Keep keep) {
  char h[28];
  if (size < 28 || !ReadAt(f, 0, h, 28) || U32(h + 4) >> 16 != 1) return false;
  const uint64_t length = U32(h + 16), locSize = U32(h + 20), strSize = U32(h + 24);
  const uint64_t index = 28 + length * 8 + locSize + strSize;
  if (index > size || index > kMaxDirectory) return false;
  string t;
  if (!ReadAt(f, 28, t, (size_t)(index - 28))) return false;
  const char *offsets = t.data() + length * 4, *loc = offsets + length * 4, *str = loc + locSize;
  const auto text = [&](uint64_t at) -> sv {
    if (at >= strSize) return {};
    return {str + at, strnlen(str + at, (size_t)(strSize - at))};
  };
  string name;
  for (uint64_t i = 0; i < length; i++) {
    uint64_t v[8] = {};
    for (uint64_t p = U32(offsets + i * 4); p < locSize;) {
      const uint8_t b = (uint8_t)loc[p++];
      const int kind = b >> 3, n = (b & 7) + 1;
      if (!kind || kind > 7 || p + n > locSize) break;
      uint64_t x = 0;
      for (int k = 0; k < n; k++) x = x << 8 | (uint8_t)loc[p + k];
      v[kind] = x, p += n;
    }
    // 1 module, 2 parent, 3 base, 4 extension, 5 offset, 6 compressed size (0: it is not), 7 size
    const sv mod = text(v[1]), parent = text(v[2]), base = text(v[3]), ext = text(v[4]);
    if (mod.empty() || base.empty()) continue;
    name = mod;
    name += '/';
    if (!parent.empty()) name += parent, name += '/';
    name += base;
    if (!ext.empty()) name += '.', name += ext;
    const int cut = keep(name);
    if (cut < 0) continue;
    Entry e;
    e.at = index + v[5], e.size = (uint32_t)std::min<uint64_t>(v[7], 0xFFFFFFFF), e.packed = e.size;
    e.method = v[6] ? 255 : 0;  // (made with "jlink --compress": rare, and the way it is packed differs by version)
    if (e.at < size) Add(e, sv(name).substr((size_t)cut));
  }
  return true;
}

size_t Archive::LowerBound(sv name) const {
  size_t a = 0, b = entries_.size();
  while (a < b) {
    const size_t m = (a + b) / 2;
    if (Name(m) < name) a = m + 1;
    else b = m;
  }
  return a;
}

int Archive::Find(sv name) const {
  const size_t a = LowerBound(name);
  return a < entries_.size() && Name(a) == name ? (int)a : -1;
}

bool Archive::Read(size_t i, string& out) const {
  if (i >= entries_.size()) return false;
  const Entry& e = entries_[i];
  if (e.size > kMaxEntry || e.packed > kMaxEntry || (e.method != 0 && e.method != 8)) return false;
  HANDLE f = OpenRead(path_);
  if (f == INVALID_HANDLE_VALUE) return false;
  ScopeExit close{[&] { CloseHandle(f); }};
  if (image_) return ReadAt(f, e.at, out, e.size);
  // the name and the extra field are read with the data in most cases
  string buf;
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(f, &size) || e.at >= (uint64_t)size.QuadPart) return false;
  const uint64_t left = (uint64_t)size.QuadPart - e.at;
  size_t want = (size_t)std::min<uint64_t>(left, 30ull + e.len + 64 + e.packed);
  if (want < 30 || !ReadAt(f, e.at, buf, want) || U32(buf.data()) != 0x04034B50) return false;
  const size_t skip = 30 + (size_t)U16(&buf[26]) + U16(&buf[28]);
  if (skip + e.packed > left) return false;
  if (skip + e.packed > want && !ReadAt(f, e.at, buf, want = skip + e.packed)) return false;
  const sv data(buf.data() + skip, e.packed);
  if (e.method == 0) return e.packed == e.size ? (out = data, true) : false;
  out.resize(e.size);
  return Inflate(data, out.data(), e.size);
}

// ----------------------------------------------------------------
FileStamp StampOf(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d) || d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return {};
  return {(uint64_t)d.nFileSizeHigh << 32 | d.nFileSizeLow, (uint64_t)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime};
}

bool ReadWhole(const wstring& path, string& out, size_t max) {
  HANDLE f = OpenRead(path);
  if (f == INVALID_HANDLE_VALUE) return false;
  ScopeExit close{[&] { CloseHandle(f); }};
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(f, &size) || (uint64_t)size.QuadPart > max) return false;
  return ReadAt(f, 0, out, (size_t)size.QuadPart);
}

}  // namespace lang::java
