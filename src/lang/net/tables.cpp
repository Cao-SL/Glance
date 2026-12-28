// See tables.h. ECMA-335 6th edition, partition II: 22 (tables), 23.2 (blobs), 24 (physical layout), 25 (PE).
#include "tables.h"

namespace lang::net {

// ---------------------------------------------------------------- blobs
uint32_t Cursor::Compressed() {
  uint8_t a = U1();
  if (!(a & 0x80)) return a;
  if (!(a & 0x40)) return (uint32_t)(a & 0x3F) << 8 | U1();
  if (a & 0x20) return Fail(), 0;
  uint32_t v = (uint32_t)(a & 0x1F) << 24;
  v |= (uint32_t)U1() << 16;
  v |= (uint32_t)U1() << 8;
  return v | U1();
}

bool Cursor::SerString(std::string_view& s) {
  s = {};
  if (Peek() == 0xFF) return U1(), false;
  uint32_t n = Compressed();
  if (bad || n > Left()) return Fail(), false;
  s = {(const char*)p, n};
  p += n;
  return true;
}

// ---------------------------------------------------------------- the schema
namespace {
// A column: a width in bytes, a heap, a table (kTab + Tab) or a coded index (kCoded + Coded).
constexpr uint8_t U2 = 2, U4 = 4, S = 5, G = 6, B = 7, kTab = 0x10, kCoded = 0x80, End = 0;
constexpr uint8_t X(Tab t) { return kTab + t; }
constexpr uint8_t X(Coded c) { return kCoded + c; }

constexpr uint8_t kSchema[T_Count][10] = {
    {U2, S, G, G, G},                                             // Module
    {X(C_ResolutionScope), S, S},                                 // TypeRef
    {U4, S, S, X(C_TypeDefOrRef), X(T_Field), X(T_Method)},       // TypeDef
    {X(T_Field)},                                                 // FieldPtr
    {U2, S, B},                                                   // Field
    {X(T_Method)},                                                // MethodPtr
    {U4, U2, U2, S, B, X(T_Param)},                               // MethodDef
    {X(T_Param)},                                                 // ParamPtr
    {U2, U2, S},                                                  // Param
    {X(T_TypeDef), X(C_TypeDefOrRef)},                            // InterfaceImpl
    {X(C_MemberRefParent), S, B},                                 // MemberRef
    {U2, X(C_HasConstant), B},                                    // Constant (a byte and a padding byte)
    {X(C_HasCustomAttribute), X(C_CustomAttributeType), B},       // CustomAttribute
    {X(C_HasFieldMarshal), B},                                    // FieldMarshal
    {U2, X(C_HasDeclSecurity), B},                                // DeclSecurity
    {U2, U4, X(T_TypeDef)},                                       // ClassLayout
    {U4, X(T_Field)},                                             // FieldLayout
    {B},                                                          // StandAloneSig
    {X(T_TypeDef), X(T_Event)},                                   // EventMap
    {X(T_Event)},                                                 // EventPtr
    {U2, S, X(C_TypeDefOrRef)},                                   // Event
    {X(T_TypeDef), X(T_Property)},                                // PropertyMap
    {X(T_Property)},                                              // PropertyPtr
    {U2, S, B},                                                   // Property
    {U2, X(T_Method), X(C_HasSemantics)},                         // MethodSemantics
    {X(T_TypeDef), X(C_MethodDefOrRef), X(C_MethodDefOrRef)},     // MethodImpl
    {S},                                                          // ModuleRef
    {B},                                                          // TypeSpec
    {U2, X(C_MemberForwarded), S, X(T_ModuleRef)},                // ImplMap
    {U4, X(T_Field)},                                             // FieldRVA
    {U4, U4},                                                     // EncLog
    {U4},                                                         // EncMap
    {U4, U2, U2, U2, U2, U4, B, S, S},                            // Assembly
    {U4},                                                         // AssemblyProcessor
    {U4, U4, U4},                                                 // AssemblyOS
    {U2, U2, U2, U2, U4, B, S, S, B},                             // AssemblyRef
    {U4, X(T_AssemblyRef)},                                       // AssemblyRefProcessor
    {U4, U4, U4, X(T_AssemblyRef)},                               // AssemblyRefOS
    {U4, S, B},                                                   // File
    {U4, U4, S, S, X(C_Implementation)},                          // ExportedType
    {U4, U4, S, X(C_Implementation)},                             // ManifestResource
    {X(T_TypeDef), X(T_TypeDef)},                                 // NestedClass
    {U2, U2, X(C_TypeOrMethodDef), S},                            // GenericParam
    {X(C_MethodDefOrRef), B},                                     // MethodSpec
    {X(T_GenericParam), X(C_TypeDefOrRef)},                       // GenericParamConstraint
};

constexpr uint8_t kNoTab = T_Count;
struct CodedKind {
  uint8_t bits, count;
  uint8_t tabs[22];
};
constexpr CodedKind kCodedKinds[C_Count] = {
    {2, 3, {T_TypeDef, T_TypeRef, T_TypeSpec}},
    {2, 3, {T_Field, T_Param, T_Property}},
    {5, 22, {T_Method, T_Field, T_TypeRef, T_TypeDef, T_Param, T_InterfaceImpl, T_MemberRef, T_Module, T_DeclSecurity,
             T_Property, T_Event, T_StandAloneSig, T_ModuleRef, T_TypeSpec, T_Assembly, T_AssemblyRef, T_File,
             T_ExportedType, T_ManifestResource, T_GenericParam, T_GenericParamConstraint, T_MethodSpec}},
    {1, 2, {T_Field, T_Param}},
    {2, 3, {T_TypeDef, T_Method, T_Assembly}},
    {3, 5, {T_TypeDef, T_TypeRef, T_ModuleRef, T_Method, T_TypeSpec}},
    {1, 2, {T_Event, T_Property}},
    {1, 2, {T_Method, T_MemberRef}},
    {1, 2, {T_Field, T_Method}},
    {2, 3, {T_File, T_AssemblyRef, T_ExportedType}},
    {3, 5, {kNoTab, kNoTab, T_Method, T_MemberRef, kNoTab}},
    {2, 4, {T_Module, T_ModuleRef, T_AssemblyRef, T_TypeRef}},
    {1, 2, {T_TypeDef, T_Method}},
};

struct KeyColumn {
  Tab tab;
  uint8_t col;
  bool required;  // the format requires the table to be sorted by it (and says in its header whether it is)
};
constexpr KeyColumn kKeys[Tables::K_Count] = {
    {T_InterfaceImpl, 0, true}, {T_Constant, 1, true},     {T_CustomAttribute, 0, true},
    {T_MethodSemantics, 2, true}, {T_NestedClass, 0, true}, {T_GenericParam, 2, true},
    {T_GenericParamConstraint, 0, true}, {T_EventMap, 0, false}, {T_PropertyMap, 0, false},
};

uint16_t Get2(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }
uint32_t Get4(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

struct Handle {
  HANDLE h;
  ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};

bool ReadFrom(HANDLE f, uint64_t pos, void* buf, uint32_t n) {
  OVERLAPPED o{};
  o.Offset = (DWORD)pos, o.OffsetHigh = (DWORD)(pos >> 32);
  DWORD got = 0;
  return ReadFile(f, buf, n, &got, &o) && got == n;
}

// Files that nothing writes to in place once they are there: installed SDKs and frameworks, the package cache.
// While a view of a file exists it can be renamed and deleted, but Windows refuses to truncate it or write it anew
// (ERROR_USER_MAPPED_FILE), which is how a build copies assemblies into its output folder. So only these are mapped.
bool Settled(const wstring& path) {
  wchar_t full[1024];
  DWORD n = GetFullPathNameW(path.c_str(), 1024, full, nullptr);
  if (n < 3 || n >= 1024 || full[1] != L':') return false;
  const wchar_t root[] = {full[0], L':', L'\\', 0};
  if (GetDriveTypeW(root) != DRIVE_FIXED) return false;  // a view of a remote file faults when the connection drops
  for (const wchar_t* var : {L"ProgramFiles", L"ProgramFiles(x86)", L"SystemRoot", L"NUGET_PACKAGES"}) {
    wchar_t dir[512];
    DWORD k = GetEnvironmentVariableW(var, dir, 512);
    while (k && k < 512 && (dir[k - 1] == L'\\' || dir[k - 1] == L'/')) k--;
    if (k > 3 && k < 512 && k < n && !_wcsnicmp(dir, full, k) && full[k] == L'\\') return true;
  }
  CharLowerBuffW(full, n);
  for (const wchar_t* part : {L"\\.nuget\\packages\\", L"\\dotnet\\packs\\", L"\\dotnet\\shared\\", L"\\dotnet\\sdk\\"})
    if (wcsstr(full, part)) return true;
  return false;
}
}  // namespace

// ---------------------------------------------------------------- the file
Tables::~Tables() {
  if (view_) UnmapViewOfFile(view_);
}

// Where the metadata is in the file, and its size; 0 when there is none.
uint64_t Tables::Locate(const ReadAt& read, uint64_t size, uint32_t& metaSize, string& err) {
  auto fail = [&](const char* why) { return err = why, 0; };
  uint8_t head[4096];
  uint32_t have = (uint32_t)std::min<uint64_t>(size, sizeof head);
  if (have < 128 || !read(0, head, have) || head[0] != 'M' || head[1] != 'Z') return fail("not a PE file");
  // Header fields; those behind the first page are read one by one.
  auto field = [&](uint64_t pos, void* out, uint32_t n) {
    if (pos + n <= have) return memcpy(out, head + pos, n), true;
    return pos + n <= size && read(pos, out, n);
  };
  const uint64_t pe = Get4(head + 60);
  uint8_t coff[26];
  if (!field(pe, coff, sizeof coff) || Get4(coff) != 0x00004550) return fail("not a PE file");
  const uint32_t sections = Get2(coff + 6), optSize = Get2(coff + 20), magic = Get2(coff + 24);
  if (magic != 0x10B && magic != 0x20B) return fail("not a PE file");
  const uint32_t dirs = magic == 0x20B ? 112 : 96;
  uint8_t dir[8], cnt[4];
  if (optSize < dirs + 15 * 8 || !field(pe + 24 + dirs - 4, cnt, 4) || Get4(cnt) < 15 ||
      !field(pe + 24 + dirs + 14 * 8, dir, 8) || !Get4(dir))
    return fail("not a managed assembly");
  // RVA -> position in the file, with `n` bytes there
  auto locate = [&](uint32_t rva, uint32_t n) -> uint64_t {
    for (uint32_t i = 0; i < sections && i < 96; i++) {
      uint8_t s[40];
      if (!field(pe + 24 + optSize + i * 40ull, s, 40)) break;
      uint32_t va = Get4(s + 12), raw = Get4(s + 16), ptr = Get4(s + 20);
      if (rva < va || rva - va >= raw) continue;
      uint64_t pos = (uint64_t)ptr + (rva - va);
      return (uint64_t)(rva - va) + n <= raw && pos + n <= size ? pos : 0;
    }
    return 0;
  };
  uint8_t cli[16];
  uint64_t at = locate(Get4(dir), 72);
  if (!at || !field(at, cli, sizeof cli)) return fail("damaged: no CLI header");
  metaSize = Get4(cli + 12);
  at = metaSize >= 32 ? locate(Get4(cli + 8), metaSize) : 0;
  if (!at) return fail("damaged: metadata outside the file");
  return at;
}

bool Tables::Open(Blob file, string& err) {
  uint64_t at = Locate([&](uint64_t pos, void* out, uint32_t n) { return pos + n <= file.n && memcpy(out, file.p + pos, n); },
                       file.n, size_, err);
  if (!at) return false;
  copy_.reset(new uint8_t[size_]);
  memcpy(copy_.get(), file.p + at, size_);
  meta_ = copy_.get();
  return Parse(err);
}

bool Tables::Open(const wstring& path, string& err) {
  Handle f{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr)};
  LARGE_INTEGER li{};
  if (f.h == INVALID_HANDLE_VALUE || !GetFileSizeEx(f.h, &li)) return err = "cannot open the file", false;
  uint64_t at = Locate([&](uint64_t pos, void* out, uint32_t n) { return ReadFrom(f.h, pos, out, n); },
                       (uint64_t)li.QuadPart, size_, err);
  if (!at) return false;
  if (Settled(path)) {
    Handle m{CreateFileMappingW(f.h, nullptr, PAGE_READONLY, 0, 0, nullptr)};
    const uint32_t skip = (uint32_t)(at & 0xFFFF);  // views begin at multiples of 64 KB
    const uint64_t from = at - skip;
    if (m.h) view_ = MapViewOfFile(m.h, FILE_MAP_READ, (DWORD)(from >> 32), (DWORD)from, (size_t)skip + size_);
    if (view_) meta_ = (const uint8_t*)view_ + skip;
  }
  if (!meta_) {
    copy_.reset(new uint8_t[size_]);
    if (!ReadFrom(f.h, at, copy_.get(), size_)) return err = "cannot read the file", false;
    meta_ = copy_.get();
  }
  return Parse(err);
}

bool Tables::Parse(string& err) {
  auto fail = [&](const char* why) { return err = string("damaged: ") + why, false; };
  if (Get4(meta_) != 0x424A5342) return fail("no metadata signature");
  const uint32_t verLen = Get4(meta_ + 12);
  if (verLen > 256 || 16 + verLen + 4 > size_) return fail("metadata header");
  uint32_t at = 16 + verLen;
  const uint32_t streams = Get2(meta_ + at + 2);
  at += 4;
  Blob tables;
  bool uncompressed = false;
  for (uint32_t i = 0; i < streams; i++) {
    if (at + 12 > size_) return fail("stream headers");
    const uint32_t off = Get4(meta_ + at), n = Get4(meta_ + at + 4);
    char name[33] = {};
    uint32_t k = 0;
    at += 8;
    while (k < 32 && at + k < size_ && meta_[at + k]) name[k] = (char)meta_[at + k], k++;
    if (k == 32 || at + k >= size_) return fail("stream headers");
    at += (k + 4) & ~3u;
    if (off > size_ || n > size_ - off) return fail("a stream outside the metadata");
    Blob b{meta_ + off, n};
    if (!strcmp(name, "#~") || !strcmp(name, "#-")) {
      if (!tables.p) tables = b, uncompressed = name[1] == '-';
    } else if (!strcmp(name, "#Strings")) {
      if (!strings_.p) strings_ = b;
    } else if (!strcmp(name, "#Blob")) {
      if (!blobs_.p) blobs_ = b;
    }
  }
  if (!tables.p) return fail("no tables");
  return ParseTables(tables, uncompressed, err);
}

bool Tables::ParseTables(Blob s, bool uncompressed, string& err) {
  auto fail = [&](const char* why) { return err = string("damaged: ") + why, false; };
  if (s.n < 24) return fail("table header");
  const uint8_t heaps = s.p[6];
  uint64_t valid, sorted;
  memcpy(&valid, s.p + 8, 8);
  memcpy(&sorted, s.p + 16, 8);
  uint64_t at = 24;
  for (int t = 0; t < 64; t++) {
    if (!(valid >> t & 1)) continue;
    if (at + 4 > s.n) return fail("table header");
    uint32_t rows = Get4(s.p + at);
    at += 4;
    if (rows > 0xFFFFFF) return fail("row count");
    if (t < T_Count) tabs_[t].rows = rows;
  }
  if (heaps & 0x40) at += 4;  // a field of the uncompressed format

  auto wide = [&](uint8_t c) -> bool {
    switch (c) {
      case U2: return false;
      case U4: return true;
      case S: return heaps & 1;
      case G: return heaps & 2;
      case B: return heaps & 4;
    }
    if (c < kCoded) {
      Tab t = (Tab)(c - kTab), ptr = t == T_Field || t == T_Method || t == T_Param || t == T_Event || t == T_Property
                                         ? (Tab)(t - 1) : t;
      return std::max(tabs_[t].rows, tabs_[ptr].rows) > 0xFFFF;
    }
    const CodedKind& k = kCodedKinds[c - kCoded];
    for (int i = 0; i < k.count; i++)
      if (k.tabs[i] != kNoTab && tabs_[k.tabs[i]].rows >= 1u << (16 - k.bits)) return true;
    return false;
  };
  for (int t = 0; t < T_Count; t++) {
    Table& x = tabs_[t];
    if (!x.rows) continue;
    for (int c = 0; kSchema[t][c] != End; c++) {
      x.off[c] = (uint8_t)x.rowSize;
      bool w = wide(kSchema[t][c]);
      if (w) x.wide |= 1u << c;
      x.rowSize += w ? 4 : 2;
    }
    if (at > s.n || (uint64_t)x.rows * x.rowSize > s.n - at) return fail("a table outside its stream");
    x.base = s.p + at;
    at += (uint64_t)x.rows * x.rowSize;
  }
  for (int k = 0; k < K_Count; k++) {
    const KeyColumn& c = kKeys[k];
    const uint32_t rows = Rows(c.tab);
    auto key = [&](uint32_t r) { return Get(c.tab, r, c.col); };
    bool ok = c.required && !uncompressed && (sorted >> c.tab & 1);
    if (!ok) {
      ok = true;
      for (uint32_t r = 2; r <= rows && ok; r++) ok = key(r - 1) <= key(r);
    }
    if (ok) continue;
    order_[k].resize(rows);
    for (uint32_t r = 0; r < rows; r++) order_[k][r] = r + 1;
    std::stable_sort(order_[k].begin(), order_[k].end(), [&](uint32_t a, uint32_t b) { return key(a) < key(b); });
  }
  return true;
}

// ---------------------------------------------------------------- access
Row Tables::Decode(Coded c, uint32_t v) const {
  const CodedKind& k = kCodedKinds[c];
  uint32_t tag = v & ((1u << k.bits) - 1), rid = v >> k.bits;
  if (tag >= k.count || k.tabs[tag] == kNoTab || rid - 1 >= tabs_[k.tabs[tag]].rows) return {};
  return {k.tabs[tag], rid};
}

uint32_t Tables::Encode(Coded c, Tab t, uint32_t rid) {
  const CodedKind& k = kCodedKinds[c];
  for (uint32_t i = 0; i < k.count; i++)
    if (k.tabs[i] == t) return rid << k.bits | i;
  return 0;
}

std::string_view Tables::Str(uint32_t off) const {
  if (off >= strings_.n) return {};
  const char* p = (const char*)strings_.p + off;
  size_t max = std::min<size_t>(strings_.n - off, 4096);  // (longer names are cut: the limit of the format is 1023)
  const void* z = memchr(p, 0, max);
  return {p, z ? (size_t)((const char*)z - p) : max};
}

Blob Tables::BlobAt(uint32_t off) const {
  if (!off || off >= blobs_.n) return {};
  Cursor c({blobs_.p + off, blobs_.n - off});
  uint32_t n = c.Compressed();
  if (c.bad || n > c.Left()) return {};
  return {c.p, n};
}

Tables::Range Tables::ListOf(Tab owner, uint32_t rid, int col, Tab list) const {
  uint32_t rows = Rows((Tab)(list - 1)) ? Rows((Tab)(list - 1)) : Rows(list);
  if (rid - 1 >= Rows(owner)) return {};
  Range r{Get(owner, rid, col), rid < Rows(owner) ? Get(owner, rid + 1, col) : rows + 1};
  r.end = std::min(r.end, rows + 1);
  if (!r.first || r.first >= r.end) return {};
  return r;
}

uint32_t Tables::Via(Tab list, uint32_t i) const { return Rows((Tab)(list - 1)) ? Get((Tab)(list - 1), i, 0) : i; }

Tables::Range Tables::Find(Key k, uint32_t key) const {
  const KeyColumn& c = kKeys[k];
  auto at = [&](uint32_t pos) { return Get(c.tab, KeyRow(k, pos), c.col); };
  uint32_t lo = 1, hi = Rows(c.tab) + 1;
  while (lo < hi) {
    uint32_t m = lo + (hi - lo) / 2;
    if (at(m) < key) lo = m + 1;
    else hi = m;
  }
  Range r{lo, lo};
  while (r.end <= Rows(c.tab) && at(r.end) == key) r.end++;
  return r;
}

}  // namespace lang::net
