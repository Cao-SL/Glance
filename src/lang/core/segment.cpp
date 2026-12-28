// The segment file.
//
//   header (4096 bytes) | sections, each at a multiple of 8 | checksums of the blocks
//
// Everything after the header is covered by 32-bit checksums of 16 KB blocks, and those, like the header, by one of
// their own. Opening checks the header and the checksum table; a block is checked when it is first read. Nothing is
// ever taken from a file that is not exactly what was written.
//
// Names (every string the units use) are numbered: first the declared ones, then the others, each in the order of
// CompareNames; stored front-coded in groups of 16. Numbers are LEB128 varints ("V"), signed ones zigzag ("Z").
//   Names       per name: V bytes shared with the one before (not for the first of a group), V length of the rest, rest
//   NameBlocks  u32 per group: where it starts, and the end
//   Masks       u32 per declared name: NameMask
//   Kinds       u8 per declared name: index::NameKind bits
//   HashDir/Fp/Id  all names by hash: bucket starts; per entry 16 more bits of the hash; the name
//   Decls       per declared name its postings, by file and decl: V file (difference), V decl, u8 kind, V flags, V pos, V line,
//               V col16, V name of the container + 1 (0: none);  DeclOff: u32 where each name's start, and the end
//   Idents      per name the files whose idents have it: V differences;  IdentOff: likewise
//   Units       per file: V atoms, V name of each but the first; then the rest of the Unit, which holds no names (WriteRest)
//   Files       FileRec each;  Paths: UTF-8, relative to the root;  PathHash: (u64 hash, u64 file) sorted
#include "segment.h"

#include "../../symbols.h"

namespace lang::core {
namespace {
constexpr char kMagic[8] = {'G', 'L', 'S', 'E', 'G', 'M', 'N', 'T'};
constexpr uint32_t kHeaderSize = 4096, kBlock = 16384;
static_assert(sizeof(Header) <= kHeaderSize);

inline unsigned char Fold(unsigned char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

inline uint64_t Mix(uint64_t a, uint64_t b) {
  uint64_t hi, lo = _umul128(a, b, &hi);
  return lo ^ hi;
}
inline uint64_t R8(const uint8_t* p) {
  uint64_t v;
  memcpy(&v, p, 8);
  return v;
}
constexpr uint64_t K0 = 0xa0761d6478bd642full, K1 = 0xe7037ed1a0b428dbull, K2 = 0x8ebc6af09c88c6e3ull;

// Reading a mapped page can fail (the disk is gone, a bad sector): that is damage too.
bool SafeHash(const void* p, size_t n, uint64_t* out) {
  __try {
    *out = Hash64(p, n);
    return true;
  } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
    return false;
  }
}
}  // namespace

std::atomic<int> g_crashAt{0};
std::atomic<int> g_crashSkip{0};
std::atomic<uint64_t> g_writeLimit{UINT64_MAX};

void CrashPoint(int n) {
  if (g_crashAt == n && g_crashSkip-- <= 0) TerminateProcess(GetCurrentProcess(), 99);
}

uint64_t Hash64(const void* data, size_t n, uint64_t seed) {
  const uint8_t* p = (const uint8_t*)data;
  uint64_t a = seed ^ K0, b = seed ^ K1;
  size_t left = n;
  for (; left >= 32; left -= 32, p += 32) {
    a = Mix(R8(p) ^ K1, R8(p + 8) ^ a);
    b = Mix(R8(p + 16) ^ K2, R8(p + 24) ^ b);
  }
  if (left >= 16) {
    a = Mix(R8(p) ^ K1, R8(p + 8) ^ a);
    left -= 16, p += 16;
  }
  uint8_t tail[16] = {};
  if (left) memcpy(tail, p, left);
  // (b is seed ^ K1 for short input: another constant here, or the product would be 0)
  return Mix(Mix(R8(tail) ^ K2, R8(tail + 8) ^ a) ^ K0 ^ n, b ^ K2);
}

int CompareNames(std::string_view a, std::string_view b) {
  size_t n = std::min(a.size(), b.size());
  for (size_t i = 0; i < n; i++)
    if (a[i] != b[i]) {
      unsigned char x = Fold(a[i]), y = Fold(b[i]);
      if (x != y) return x < y ? -1 : 1;
    }
  if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
  int c = memcmp(a.data(), b.data(), n);
  return c < 0 ? -1 : c > 0;
}

uint64_t PathHash(const wstring& rel) {
  wstring l = Lower(rel);
  return Hash64(l.data(), l.size() * sizeof(wchar_t));
}

bool Findable(const Decl& d) {
  return d.name && d.nameSpan.len && !(d.flags & F_Local) && d.kind != DeclKind::Param && d.kind != DeclKind::TypeParam &&
         d.kind != DeclKind::Local && d.kind != DeclKind::Object;
}

uint8_t KindBit(DeclKind k, uint32_t flags) {
  sym::Kind s = index::SymKind(k, flags);
  if (sym::IsTypeKind(s)) return index::N_Type;
  if (s == sym::Kind::Function || s == sym::Kind::Method) return index::N_Function;
  if (s == sym::Kind::Macro || s == sym::Kind::Constant) return index::N_Constant;
  return index::N_Variable;
}

// a-z: 0-25; '_': 26; digits: 27-29; other ASCII: 30. A name with anything else matches every mask (a letter outside
// ASCII can be the other case of one inside).
uint32_t NameMask(std::string_view s) {
  uint32_t m = 0;
  for (unsigned char c : s) {
    unsigned char f = Fold(c);
    if (c >= 0x80) return 0xFFFFFFFF;
    if (f >= 'a' && f <= 'z') m |= 1u << (f - 'a');
    else if (c == '_') m |= 1u << 26;
    else if (c >= '0' && c <= '9') m |= 1u << (27 + (c - '0') % 3);
    else m |= 1u << 30;
  }
  return m;
}

std::vector<LineCol> Places(const Unit& u, std::string_view text) {
  std::vector<std::pair<uint32_t, uint32_t>> order;
  std::vector<LineCol> at(u.decls.size());
  for (uint32_t i = 0; i < u.decls.size(); i++)
    if (u.decls[i].nameSpan.len) order.push_back({u.decls[i].nameSpan.pos, i});
  if (!std::is_sorted(order.begin(), order.end())) std::sort(order.begin(), order.end());
  uint32_t line = 0, col = 0;
  size_t p = 0;
  for (auto [pos, i] : order) {
    size_t to = std::min<size_t>(pos, text.size());
    const char* last = nullptr;
    for (const char* q = text.data() + p; (q = (const char*)memchr(q, '\n', text.data() + to - q)) != nullptr;) {
      line++;
      last = ++q;
    }
    if (last) p = last - text.data(), col = 0;
    for (; p < to; p++) {
      unsigned char b = (unsigned char)text[p];
      if ((b & 0xC0) != 0x80) col++;
      if (b >= 0xF0) col++;
    }
    at[i] = {line, col};
  }
  return at;
}

Atom ContainerOf(const Unit& u, DeclId d) {
  for (DeclId p = u.decls[d].parent; p != kNone; p = u.decls[p].parent)
    if (u.decls[p].name) return u.decls[p].name;
  return 0;
}

// ---------------------------------------------------------------- encoding
namespace {
struct Out {
  string s;
  void B(uint8_t b) { s += (char)b; }
  void V(uint32_t v) {
    for (; v >= 0x80; v >>= 7) s += (char)(v | 0x80);
    s += (char)v;
  }
  void Z(uint32_t d) { V((d << 1) ^ (uint32_t)((int32_t)d >> 31)); }
};
bool Any(Span s) { return s.pos || s.len; }
bool Any(List l) { return l.first || l.count; }

void WritePosting(Out& o, const Posting& p, uint32_t& prev) {
  o.V(p.file - prev);
  prev = p.file;
  o.V(p.decl);
  o.B((uint8_t)p.kind);
  o.V(p.flags);
  o.V(p.pos);
  o.V(p.at.line);
  o.V(p.at.col16);
  o.V(p.container + 1);
}

// The Unit without its atoms.
void WriteRest(Out& o, const Unit& u, const std::vector<LineCol>& at) {
  o.V((uint32_t)u.decls.size());
  o.V((uint32_t)u.types.size());
  o.V((uint32_t)u.imports.size());
  o.V((uint32_t)u.lists.size());
  o.V(u.errors);
  size_t bits = o.s.size();
  o.s.append((u.atoms.size() + 7) / 8, '\0');
  for (Atom a : u.idents) o.s[bits + a / 8] |= (char)(1 << (a % 8));
  uint32_t pos = 0, line = 0;
  for (uint32_t i = 0; i < u.decls.size(); i++) {
    const Decl& d = u.decls[i];
    o.B((uint8_t)d.kind);
    uint8_t has = (Any(d.nameSpan) ? 1 : 0) | (Any(d.body) ? 2 : 0) | (Any(d.doc) ? 4 : 0) | (Any(d.visible) ? 8 : 0) |
                  (d.type ? 16 : 0) | (Any(d.bases) ? 32 : 0) | (d.paramIndex ? 64 : 0) |
                  (d.init || Any(d.returns) || d.lambda ? 128 : 0);
    o.B(has);
    o.V(d.flags);
    o.V(d.name);
    o.V(d.parent == kNone ? 0 : i - d.parent);
    o.Z(d.span.pos - pos);
    pos = d.span.pos;
    o.V(d.span.len);
    if (has & 1) {
      o.Z(d.nameSpan.pos - pos);
      o.V(d.nameSpan.len);
      if (d.nameSpan.len) {
        o.Z(at[i].line - line);
        line = at[i].line;
        o.V(at[i].col16);
      }
    }
    if (has & 2) o.Z(d.body.pos - pos), o.Z(d.span.end() - d.body.end());
    if (has & 4) o.Z(d.doc.pos - pos), o.V(d.doc.len);
    if (has & 8) o.Z(d.visible.pos - pos), o.V(d.visible.len);
    if (has & 16) o.V(d.type);
    if (has & 32) o.V(d.bases.first), o.V(d.bases.count);
    if (has & 64) o.V(d.paramIndex);
    if (has & 128) o.V(d.init), o.V(d.returns.first), o.V(d.returns.count), o.V(d.lambda);
  }
  pos = 0;
  for (uint32_t i = 1; i < u.types.size(); i++) {
    const Type& t = u.types[i];
    o.B((uint8_t)t.kind);
    uint8_t has = (t.name ? 1 : 0) | (t.a ? 2 : 0) | (t.b ? 4 : 0) | (Any(t.args) ? 8 : 0) | (t.decl != kNone ? 16 : 0) |
                  (Any(t.nameSpan) ? 32 : 0);
    o.B(has);
    o.Z(t.span.pos - pos);
    pos = t.span.pos;
    o.V(t.span.len);
    if (has & 1) o.V(t.name);
    if (has & 2) o.V(t.a);
    if (has & 4) o.V(t.b);
    if (has & 8) o.V(t.args.first), o.V(t.args.count);
    if (has & 16) o.V(t.decl);
    if (has & 32) o.Z(t.nameSpan.pos - pos), o.V(t.nameSpan.len);
  }
  for (const Import& m : u.imports) {
    o.B((uint8_t)m.kind);
    for (uint32_t v : {m.flags, m.module, m.name, m.alias, m.scope + 1, m.type, m.span.pos, m.span.len, m.moduleSpan.pos,
                       m.moduleSpan.len, m.nameSpan.pos, m.nameSpan.len, m.aliasSpan.pos, m.aliasSpan.len})
      o.V(v);
  }
  for (uint32_t v : u.lists) o.V(v);
}

void ReadRest(In in, Unit& u, std::vector<LineCol>& at) {
  uint32_t nd = in.V(), nt = in.V(), ni = in.V(), nl = in.V();
  u.errors = in.V();
  const size_t left = in.e - in.p;
  if (!nt || nd > left || nt - 1 > left || ni > left || nl > left) throw Damaged{};
  for (Atom a = 0; a < u.atoms.size(); a += 8) {
    uint8_t b = in.B();
    for (int k = 0; k < 8; k++)
      if (b >> k & 1) {
        if (a + k >= u.atoms.size()) throw Damaged{};
        u.idents.push_back(a + k);
      }
  }
  u.decls.resize(nd);
  at.assign(nd, {});
  uint32_t pos = 0, line = 0;
  for (uint32_t i = 0; i < nd; i++) {
    Decl& d = u.decls[i];
    d.kind = (DeclKind)in.B();
    uint8_t has = in.B();
    d.flags = in.V();
    d.name = in.V();
    uint32_t up = in.V();
    if (up > i || d.name >= u.atoms.size()) throw Damaged{};
    d.parent = up ? i - up : kNone;
    d.span.pos = pos += in.Z();
    d.span.len = in.V();
    if (has & 1) {
      d.nameSpan.pos = pos + in.Z();
      d.nameSpan.len = in.V();
      if (d.nameSpan.len) {
        line += in.Z();
        at[i] = {line, 0};
        at[i].col16 = in.V();
      }
    }
    if (has & 2) {
      d.body.pos = pos + in.Z();
      d.body.len = d.span.end() - in.Z() - d.body.pos;
    }
    if (has & 4) d.doc.pos = pos + in.Z(), d.doc.len = in.V();
    if (has & 8) d.visible.pos = pos + in.Z(), d.visible.len = in.V();
    if (has & 16) d.type = in.V();
    if (has & 32) d.bases.first = in.V(), d.bases.count = in.V();
    if (has & 64) d.paramIndex = (uint16_t)in.V();
    if (has & 128) d.init = in.V(), d.returns.first = in.V(), d.returns.count = in.V(), d.lambda = in.V();
  }
  u.types.resize(nt);
  pos = 0;
  for (uint32_t i = 1; i < nt; i++) {
    Type& t = u.types[i];
    t.kind = (TypeKind)in.B();
    uint8_t has = in.B();
    t.span.pos = pos += in.Z();
    t.span.len = in.V();
    if (has & 1) t.name = in.V();
    if (has & 2) t.a = in.V();
    if (has & 4) t.b = in.V();
    if (has & 8) t.args.first = in.V(), t.args.count = in.V();
    if (has & 16) t.decl = in.V();
    if (has & 32) t.nameSpan.pos = pos + in.Z(), t.nameSpan.len = in.V();
  }
  u.imports.resize(ni);
  for (Import& m : u.imports) {
    m.kind = (ImportKind)in.B();
    uint32_t scope = 0;
    for (uint32_t* v : {&m.flags, &m.module, &m.name, &m.alias, &scope, &m.type, &m.span.pos, &m.span.len, &m.moduleSpan.pos,
                        &m.moduleSpan.len, &m.nameSpan.pos, &m.nameSpan.len, &m.aliasSpan.pos, &m.aliasSpan.len})
      *v = in.V();
    m.scope = scope - 1;
  }
  u.lists.resize(nl);
  for (uint32_t& v : u.lists) v = in.V();
  if (in.more()) throw Damaged{};
}
}  // namespace

Posting ReadPosting(In& in, uint32_t& prev) {
  Posting p;
  p.file = prev += in.V();
  p.decl = in.V();
  p.kind = (DeclKind)in.B();
  p.flags = in.V();
  p.pos = in.V();
  p.at.line = in.V();
  p.at.col16 = in.V();
  p.container = in.V() - 1;
  return p;
}

// ---------------------------------------------------------------- reading
Segment::~Segment() {
  if (view_) UnmapViewOfFile(view_);
  if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
}

std::shared_ptr<const Segment> Segment::Open(const wstring& path, uint32_t id, uint64_t tag, bool deleteOnClose) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | (deleteOnClose ? DELETE : 0),
                         FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                         FILE_FLAG_RANDOM_ACCESS | (deleteOnClose ? FILE_FLAG_DELETE_ON_CLOSE : 0), nullptr);
  if (f == INVALID_HANDLE_VALUE) return nullptr;
  std::shared_ptr<Segment> s(new Segment);
  LARGE_INTEGER size{};
  GetFileSizeEx(f, &size);
  if (size.QuadPart >= kHeaderSize)
    if (HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
      s->view_ = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
      CloseHandle(m);
    }
  if (deleteOnClose) s->file_ = f;
  else CloseHandle(f);
  if (!s->view_) return nullptr;
  s->base_ = (const uint8_t*)s->view_;
  uint64_t dummy;
  if (!SafeHash(s->base_, kHeaderSize, &dummy)) return nullptr;
  memcpy(&s->h_, s->base_, sizeof(Header));
  if (s->h_.fileSize != (uint64_t)size.QuadPart || s->h_.id != id || s->h_.tag != tag || !s->Init()) return nullptr;
  return s;
}

std::shared_ptr<const Segment> Segment::FromMemory(std::vector<uint8_t>&& bytes) {
  std::shared_ptr<Segment> s(new Segment);
  s->mem_ = std::move(bytes);
  if (s->mem_.size() < kHeaderSize) return nullptr;
  s->base_ = s->mem_.data();
  memcpy(&s->h_, s->base_, sizeof(Header));
  return s->h_.fileSize == s->mem_.size() && s->Init() ? s : nullptr;
}

bool Segment::Init() {
  if (memcmp(h_.magic, kMagic, 8) || h_.format != kFormat || h_.hash != Hash64(&h_, offsetof(Header, hash))) return false;
  if (h_.sumsOff > h_.fileSize || h_.fileSize - h_.sumsOff != h_.sums * 4ull || h_.sumsOff < kHeaderSize ||
      h_.sums != (h_.sumsOff - kHeaderSize + kBlock - 1) / kBlock)
    return false;
  for (auto& s : h_.sec)
    if (s.off < kHeaderSize || s.off > h_.sumsOff || s.len > h_.sumsOff - s.off || s.off % 8) return false;
  const uint64_t blocks = (h_.names + 15ull) / 16;
  if (h_.declared > h_.names || h_.hashBits > 28 || h_.sec[S_NameBlocks].len != (blocks + 1) * 4 ||
      h_.sec[S_Masks].len != h_.declared * 4ull || h_.sec[S_Kinds].len != h_.declared ||
      h_.sec[S_HashDir].len != ((1ull << h_.hashBits) + 1) * 4 || h_.sec[S_HashFp].len != h_.names * 2ull ||
      h_.sec[S_HashId].len != h_.names * 4ull || h_.sec[S_DeclOff].len != (h_.declared + 1ull) * 4 ||
      h_.sec[S_IdentOff].len != (h_.names + 1ull) * 4 || h_.sec[S_Files].len != h_.files * sizeof(FileRec) ||
      h_.sec[S_PathHash].len != h_.files * 16ull)
    return false;
  uint64_t sum;
  if (!SafeHash(base_ + h_.sumsOff, h_.sums * 4ull, &sum) || sum != h_.sumsHash) return false;
  checked_ = std::vector<std::atomic<uint32_t>>(h_.sums / 32 + 1);
  return true;
}

const uint8_t* Segment::At(int s, uint64_t off, uint64_t len) const {
  const auto& sec = h_.sec[s];
  if (off > sec.len || len > sec.len - off) throw Damaged{};
  const uint64_t at = sec.off + off;
  if (len) {
    const uint32_t last = (uint32_t)((at + len - 1 - kHeaderSize) / kBlock);
    for (uint32_t b = (uint32_t)((at - kHeaderSize) / kBlock); b <= last; b++) {
      if (checked_[b / 32].load(std::memory_order_acquire) >> (b % 32) & 1) continue;
      const uint64_t from = kHeaderSize + (uint64_t)b * kBlock;
      uint64_t sum;
      uint32_t want;
      memcpy(&want, base_ + h_.sumsOff + b * 4ull, 4);
      if (!SafeHash(base_ + from, (size_t)std::min<uint64_t>(kBlock, h_.sumsOff - from), &sum) || (uint32_t)sum != want)
        throw Damaged{};
      checked_[b / 32].fetch_or(1u << (b % 32), std::memory_order_release);
    }
  }
  return base_ + at;
}

const FileRec& Segment::File(uint32_t f) const { return *(const FileRec*)At(S_Files, f * (uint64_t)sizeof(FileRec), sizeof(FileRec)); }

std::string_view Segment::Path(uint32_t f) const {
  const FileRec& r = File(f);
  return {(const char*)At(S_Paths, r.pathOff, r.pathLen), r.pathLen};
}

void Segment::FindPath(uint64_t hash, const std::function<void(uint32_t)>& fn) const {
  struct E {
    uint64_t hash, file;
  };
  uint32_t lo = 0, hi = h_.files;
  auto at = [&](uint32_t i) { return (const E*)At(S_PathHash, i * 16ull, 16); };
  while (lo < hi) {
    uint32_t m = lo + (hi - lo) / 2;
    if (at(m)->hash < hash) lo = m + 1;
    else hi = m;
  }
  for (; lo < h_.files && at(lo)->hash == hash; lo++) fn((uint32_t)at(lo)->file);
}

In Segment::NameBlocks(uint32_t from, uint32_t to) const {
  uint32_t a = *(const uint32_t*)At(S_NameBlocks, from * 4ull, 4), b = *(const uint32_t*)At(S_NameBlocks, to * 4ull, 4);
  if (b < a) throw Damaged{};
  const uint8_t* p = At(S_Names, a, b - a);
  return {p, p + (b - a)};
}

Segment::NameIter::NameIter(const Segment& s, uint32_t from, uint32_t to)
    : s_(&s), next_(from / 16 * 16), to_(std::min(to, s.h_.names)), window_(next_) {
  while (next_ < from && next_ < to_) {
    uint32_t keep = to_;
    to_ = from;
    Next();
    to_ = keep;
  }
}

bool Segment::NameIter::Next() {
  if (next_ >= to_) return false;
  if (next_ == window_) {  // (a stretch at a time, so that no more is read than is asked for)
    uint32_t b = next_ / 16, e = std::min(b + 128, (to_ + 15) / 16);
    in_ = s_->NameBlocks(b, e);
    window_ = e * 16;
  }
  uint32_t keep = next_ % 16 ? in_.V() : 0, add = in_.V();
  if (keep > name.size() || add > (size_t)(in_.e - in_.p)) throw Damaged{};
  name.resize(keep);
  name.append((const char*)in_.p, add);
  in_.p += add;
  id = next_++;
  return true;
}

void Segment::Name(uint32_t id, string& out) const {
  if (id >= h_.names) throw Damaged{};
  In in = NameBlocks(id / 16, id / 16 + 1);
  out.clear();
  for (uint32_t k = 0; k <= id % 16; k++) {
    uint32_t keep = k ? in.V() : 0, add = in.V();
    if (keep > out.size() || add > (size_t)(in.e - in.p)) throw Damaged{};
    out.resize(keep);
    out.append((const char*)in.p, add);
    in.p += add;
  }
}

uint32_t Segment::FindName(std::string_view name) const {
  if (!h_.names) return kNone;
  const uint64_t h = Hash64(name.data(), name.size());
  const uint32_t bucket = h_.hashBits ? (uint32_t)(h >> (64 - h_.hashBits)) : 0;
  const uint32_t* dir = (const uint32_t*)At(S_HashDir, bucket * 4ull, 8);
  if (dir[1] < dir[0]) throw Damaged{};
  const uint16_t* fp = (const uint16_t*)At(S_HashFp, dir[0] * 2ull, (dir[1] - dir[0]) * 2ull);
  string s;
  for (uint32_t i = dir[0]; i < dir[1]; i++) {
    if (fp[i - dir[0]] != (uint16_t)h) continue;
    uint32_t id = *(const uint32_t*)At(S_HashId, i * 4ull, 4);
    Name(id, s);
    if (s == name) return id;
  }
  return kNone;
}

uint32_t Segment::LowerBound(std::string_view prefix) const {
  auto before = [&](std::string_view n) {  // n < prefix without case
    size_t k = std::min(n.size(), prefix.size());
    for (size_t i = 0; i < k; i++) {
      unsigned char x = Fold(n[i]), y = Fold(prefix[i]);
      if (x != y) return x < y;
    }
    return n.size() < prefix.size();
  };
  uint32_t lo = 0, hi = (h_.declared + 15) / 16;  // the first group whose first name is not before it
  string s;
  while (lo < hi) {
    uint32_t m = (lo + hi) / 2;
    Name(m * 16, s);
    if (before(s)) lo = m + 1;
    else hi = m;
  }
  if (!lo) return 0;
  uint32_t r = std::min(lo * 16, h_.declared);
  EachName((lo - 1) * 16, r, [&](uint32_t id, std::string_view n) {
    if (before(n)) return true;
    r = id;
    return false;
  });
  return r;
}

In Segment::Range(int data, int offsets, uint32_t id) const {
  const uint32_t* o = (const uint32_t*)At(offsets, id * 4ull, 8);
  if (o[1] < o[0]) throw Damaged{};
  const uint8_t* p = At(data, o[0], o[1] - o[0]);
  return {p, p + (o[1] - o[0])};
}

void Segment::Raw(uint32_t file, std::vector<uint32_t>& atoms, std::string_view& rest) const {
  const FileRec& r = File(file);
  const uint8_t* p = At(S_Units, r.unitOff, r.unitLen);
  In in{p, p + r.unitLen};
  uint32_t n = in.V();
  if (n > r.unitLen) throw Damaged{};
  atoms.resize(n);
  for (uint32_t& a : atoms)
    if ((a = in.V()) >= h_.names) throw Damaged{};
  rest = {(const char*)in.p, (size_t)(in.e - in.p)};
}

void Segment::Decode(uint32_t file, Unit& u, std::vector<LineCol>& at) const {
  std::vector<uint32_t> ids;
  std::string_view rest;
  Raw(file, ids, rest);
  u.Clear();
  u.atoms.resize(ids.size() + 1);
  // (names of one file are often neighbours: each group is read once)
  std::vector<std::pair<uint32_t, uint32_t>> order(ids.size());
  for (uint32_t i = 0; i < ids.size(); i++) order[i] = {ids[i], i + 1};
  std::sort(order.begin(), order.end());
  string s;
  uint32_t have = kNone;  // the name `s` is; `in` stands behind it
  In in;
  for (auto [id, a] : order) {
    if (have == kNone || id / 16 != have / 16) in = NameBlocks(id / 16, id / 16 + 1), have = id / 16 * 16 - 1, s.clear();
    while (have != id) {
      have++;
      uint32_t keep = have % 16 ? in.V() : 0, add = in.V();
      if (keep > s.size() || add > (size_t)(in.e - in.p)) throw Damaged{};
      s.resize(keep);
      s.append((const char*)in.p, add);
      in.p += add;
    }
    u.atoms[a] = s;
  }
  ReadRest({(const uint8_t*)rest.data(), (const uint8_t*)rest.data() + rest.size()}, u, at);
}

void Segment::CheckAll() const {
  for (int s = 0; s < S_Count; s++) All(s);
}

void Segment::WarmHash() const {
  All(S_HashDir);
  All(S_HashFp);
}

void Segment::Trim() const {
  // unlocking pages that are not locked takes them out of the working set
  if (view_) VirtualUnlock(view_, (SIZE_T)h_.fileSize);
}

// ---------------------------------------------------------------- writing
namespace {
class Writer {
 public:
  explicit Writer(const Target& t) : t_(t) {
    memcpy(h.magic, kMagic, 8);
    h.format = kFormat;
    h.id = t.id;
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t seed[4] = {(uint64_t)c.QuadPart, (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime, GetCurrentProcessId(), t.id};
    h.tag = Hash64(seed, sizeof seed);
    if (t_.path.empty()) mem_.resize(kHeaderSize);
    else {
      f_ = CreateFileW(t_.path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (f_ == INVALID_HANDLE_VALUE) err = GetLastError();
      else {
        static const char zero[kHeaderSize] = {};
        Raw(zero, kHeaderSize);
      }
    }
    buf_.reserve(kBuf);
  }
  ~Writer() {
    if (f_ == INVALID_HANDLE_VALUE) return;
    CloseHandle(f_);
    DeleteFileW(t_.path.c_str());  // (not finished)
  }

  void Begin(int s) {
    static const char zero[8] = {};
    Put(zero, (8 - pos_ % 8) % 8);
    sec_ = s;
    h.sec[s].off = pos_;
  }
  void End() { h.sec[sec_].len = pos_ - h.sec[sec_].off; }
  void Put(const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    pos_ += n;
    while (n) {
      size_t k = std::min(n, kBuf - buf_.size());
      buf_.insert(buf_.end(), b, b + k);
      b += k, n -= k;
      if (buf_.size() == kBuf) Flush();
    }
  }
  void Put(Out& o) {
    Put(o.s.data(), o.s.size());
    o.s.clear();
  }
  template <class T>
  void Whole(int s, const std::vector<T>& v) {
    Begin(s);
    Put(v.data(), v.size() * sizeof(T));
    End();
  }
  uint32_t InSection() const { return (uint32_t)(pos_ - h.sec[sec_].off); }

  // ---- names, in their final order, the declared ones first
  void AddName(std::string_view s, uint8_t kinds) {
    if (!h.names) Begin(S_Names);
    if (h.names % 16 == 0) blocks_.push_back(InSection()), last_.clear();
    size_t keep = 0, most = std::min(s.size(), last_.size());
    while (keep < most && s[keep] == last_[keep]) keep++;
    if (h.names % 16) o_.V((uint32_t)keep);
    o_.V((uint32_t)(s.size() - keep));
    o_.s.append(s.substr(keep));
    Put(o_);
    last_.assign(s);
    if (kinds) {
      h.declared++;
      masks_.push_back(NameMask(s));
      kinds_.push_back(kinds);
    }
    h.names++;
    hashes_.push_back(Hash64(s.data(), s.size()));
  }
  void EndNames() {
    if (!h.names) Begin(S_Names);
    blocks_.push_back(InSection());
    End();
    Whole(S_NameBlocks, blocks_);
    Whole(S_Masks, masks_);
    Whole(S_Kinds, kinds_);
    while (h.hashBits < 28 && (4ull << h.hashBits) < h.names) h.hashBits++;
    std::vector<uint32_t> dir((1ull << h.hashBits) + 1), id(h.names);
    std::vector<uint16_t> fp(h.names);
    auto bucket = [&](uint64_t x) { return h.hashBits ? (size_t)(x >> (64 - h.hashBits)) : 0; };
    for (uint64_t x : hashes_) dir[bucket(x) + 1]++;
    for (size_t i = 1; i < dir.size(); i++) dir[i] += dir[i - 1];
    for (uint32_t i = h.names; i-- > 0;) {  // (from the back: dir[b + 1] counts down to the start of b)
      uint32_t at = --dir[bucket(hashes_[i]) + 1];
      id[at] = i;
      fp[at] = (uint16_t)hashes_[i];
    }
    dir.erase(dir.begin());
    dir.push_back(h.names);
    Whole(S_HashDir, dir);
    Whole(S_HashFp, fp);
    Whole(S_HashId, id);
    std::vector<uint64_t>().swap(hashes_);
    std::vector<uint32_t>().swap(masks_);
    std::vector<uint32_t>().swap(blocks_);
    off_.reserve(h.names + 1);
    Begin(S_Decls);
  }
  // ---- postings: for each declared name in turn Decl()s, then NextName(); then EndDecls()
  void AddDecl(const Posting& p) {
    WritePosting(o_, p, prev_);
    h.postings++;
    if (o_.s.size() > 4096) Put(o_);
  }
  void EndDecls() { EndLists(S_DeclOff); Begin(S_Idents); }
  // ---- likewise for every name the files that contain it, then EndIdents()
  void AddIdent(uint32_t file) {
    o_.V(file - prev_);
    prev_ = file;
    h.identPostings++;
    if (o_.s.size() > 4096) Put(o_);
  }
  void NextName() {
    off_.push_back(start_);
    Put(o_);
    start_ = InSection();
    prev_ = 0;
  }
  void EndIdents() { EndLists(S_IdentOff); Begin(S_Units); }
  // ---- files
  void AddFile(FileRec r, std::string_view path, const std::vector<uint32_t>& atoms, std::string_view rest) {
    r.unitOff = InSection();
    if (r.status == FileStatus::Ok) {
      o_.V((uint32_t)atoms.size());
      for (uint32_t a : atoms) o_.V(a);
      Put(o_);
      Put(rest.data(), rest.size());
    }
    r.unitLen = InSection() - r.unitOff;
    r.pathOff = (uint32_t)paths_.size();
    r.pathLen = (uint32_t)path.size();
    paths_ += path;
    files_.push_back(r);
  }
  std::shared_ptr<const Segment> Finish() {
    End();
    h.files = (uint32_t)files_.size();
    Whole(S_Files, files_);
    Begin(S_Paths);
    Put(paths_.data(), paths_.size());
    End();
    std::vector<std::pair<uint64_t, uint64_t>> ph;
    for (uint32_t i = 0; i < files_.size(); i++)
      ph.push_back({PathHash(Widen(std::string_view(paths_).substr(files_[i].pathOff, files_[i].pathLen))), i});
    std::sort(ph.begin(), ph.end());
    Whole(S_PathHash, ph);
    Flush();
    h.sumsOff = pos_;
    h.sums = (uint32_t)sums_.size();
    h.sumsHash = Hash64(sums_.data(), sums_.size() * 4);
    h.fileSize = pos_ + sums_.size() * 4;
    h.hash = Hash64(&h, offsetof(Header, hash));
    Raw(sums_.data(), sums_.size() * 4);
    if (err) return nullptr;
    if (t_.path.empty()) {
      memcpy(mem_.data(), &h, sizeof h);
      return Segment::FromMemory(std::move(mem_));
    }
    LARGE_INTEGER zero{};
    DWORD w = 0;
    if (!SetFilePointerEx(f_, zero, nullptr, FILE_BEGIN) || !WriteFile(f_, &h, sizeof h, &w, nullptr) || w != sizeof h ||
        (!t_.deleteOnClose && !FlushFileBuffers(f_))) {
      err = GetLastError();
      return nullptr;
    }
    CloseHandle(f_);
    f_ = INVALID_HANDLE_VALUE;
    auto s = Segment::Open(t_.path, h.id, h.tag, t_.deleteOnClose);
    if (!s) {
      err = ERROR_FILE_CORRUPT;
      DeleteFileW(t_.path.c_str());
    }
    return s;
  }

  Header h{};
  DWORD err = 0;
  int crash = 1;  // the crash point in the middle of it

 private:
  static constexpr size_t kBuf = 16 * kBlock;

  void EndLists(int offsets) {
    off_.push_back(start_);
    End();
    Whole(offsets, off_);
    off_.clear();
    start_ = 0;
  }
  void Flush() {
    for (size_t i = 0; i < buf_.size(); i += kBlock)
      sums_.push_back((uint32_t)Hash64(buf_.data() + i, std::min<size_t>(kBlock, buf_.size() - i)));
    Raw(buf_.data(), buf_.size());
    buf_.clear();
    CrashPoint(crash);
  }
  void Raw(const void* p, size_t n) {
    if (err || !n) return;
    if (t_.path.empty()) {
      mem_.insert(mem_.end(), (const uint8_t*)p, (const uint8_t*)p + n);
      return;
    }
    if (g_writeLimit != UINT64_MAX) {
      if (g_writeLimit < n) {
        err = ERROR_DISK_FULL;
        return;
      }
      g_writeLimit -= n;
    }
    DWORD w = 0;
    if (!WriteFile(f_, p, (DWORD)n, &w, nullptr) || w != n) err = GetLastError() ? GetLastError() : ERROR_DISK_FULL;
  }

  Target t_;
  HANDLE f_ = INVALID_HANDLE_VALUE;
  std::vector<uint8_t> mem_, buf_;
  uint64_t pos_ = kHeaderSize;
  std::vector<uint32_t> sums_;
  int sec_ = 0;
  Out o_;
  string last_, paths_;
  std::vector<uint32_t> blocks_, masks_, off_;
  std::vector<uint8_t> kinds_;
  std::vector<uint64_t> hashes_;
  uint32_t start_ = 0, prev_ = 0;
  std::vector<FileRec> files_;
};
}  // namespace

// ---------------------------------------------------------------- a batch of parsed files
struct Batch::Impl {
  struct Name {
    uint32_t off, len;
    uint32_t hash;
    uint8_t kinds;
  };
  struct File {
    FileRec rec;
    string path;
    uint32_t atoms, atomCount, idents, identCount;
    size_t rest, restLen;
  };
  struct Post {
    uint32_t name;
    Posting p;
  };
  string chars;
  std::vector<Name> names;
  std::vector<uint32_t> table;  // name + 1, open addressing
  std::vector<File> files;
  std::vector<uint32_t> atoms, idents;
  Out rest;
  std::vector<Post> posts;

  uint32_t Intern(std::string_view s) {
    if (names.size() * 2 >= table.size()) {
      table.assign(std::max<size_t>(1024, table.size() * 2), 0);
      for (uint32_t i = 0; i < names.size(); i++) {
        size_t k = names[i].hash & (table.size() - 1);
        while (table[k]) k = (k + 1) & (table.size() - 1);
        table[k] = i + 1;
      }
    }
    uint32_t h = (uint32_t)Hash64(s.data(), s.size());
    size_t k = h & (table.size() - 1);
    for (; table[k]; k = (k + 1) & (table.size() - 1)) {
      const Name& n = names[table[k] - 1];
      if (n.hash == h && n.len == s.size() && !memcmp(chars.data() + n.off, s.data(), s.size())) return table[k] - 1;
    }
    names.push_back({(uint32_t)chars.size(), (uint32_t)s.size(), h, 0});
    chars += s;
    table[k] = (uint32_t)names.size();
    return table[k] - 1;
  }
  std::string_view Str(uint32_t n) const { return std::string_view(chars).substr(names[n].off, names[n].len); }
};

Batch::Batch() : i_(std::make_unique<Impl>()) {}
Batch::~Batch() = default;
uint32_t Batch::Files() const { return (uint32_t)i_->files.size(); }

size_t Batch::Memory() const {
  const Impl& i = *i_;
  return i.chars.size() + i.names.size() * sizeof(Impl::Name) + i.table.size() * 4 + i.files.size() * (sizeof(Impl::File) + 80) +
         (i.atoms.size() + i.idents.size()) * 4 + i.rest.s.size() + i.posts.size() * sizeof(Impl::Post);
}

void Batch::Add(const string& rel, FileRec rec, const Unit* u, const std::vector<LineCol>* at) {
  Impl& b = *i_;
  Impl::File f{rec, rel, (uint32_t)b.atoms.size(), 0, (uint32_t)b.idents.size(), 0, b.rest.s.size(), 0};
  const uint32_t file = (uint32_t)b.files.size();
  if (u) {
    const uint32_t first = f.atoms;
    for (size_t a = 1; a < u->atoms.size(); a++) b.atoms.push_back(b.Intern(u->atoms[a]));
    f.atomCount = (uint32_t)b.atoms.size() - first;
    auto name = [&](Atom a) { return b.atoms[first + a - 1]; };
    for (Atom a : u->idents) b.idents.push_back(name(a));
    f.identCount = (uint32_t)u->idents.size();
    WriteRest(b.rest, *u, *at);
    f.restLen = b.rest.s.size() - f.rest;
    f.rec.decls = 0;
    for (DeclId i = 0; i < u->decls.size(); i++) {
      const Decl& d = u->decls[i];
      if (!Findable(d)) continue;
      Atom c = ContainerOf(*u, i);
      b.posts.push_back({name(d.name), {file, i, d.flags, d.nameSpan.pos, (*at)[i], c ? name(c) : kNone, d.kind}});
      b.names[name(d.name)].kinds |= KindBit(d.kind, d.flags);
      f.rec.decls++;
    }
  }
  b.files.push_back(std::move(f));
}

std::shared_ptr<const Segment> Batch::Write(const Target& t, DWORD& err) {
  Impl& b = *i_;
  const uint32_t n = (uint32_t)b.names.size();
  Writer w(t);
  std::vector<uint32_t> order(n), id(n);
  for (uint32_t i = 0; i < n; i++) order[i] = i;
  std::sort(order.begin(), order.end(), [&](uint32_t x, uint32_t y) {
    bool dx = b.names[x].kinds, dy = b.names[y].kinds;
    return dx != dy ? dx : CompareNames(b.Str(x), b.Str(y)) < 0;
  });
  for (uint32_t i = 0; i < n; i++) {
    id[order[i]] = i;
    w.AddName(b.Str(order[i]), b.names[order[i]].kinds);
  }
  w.EndNames();
  // both kinds of lists: sorted by name with everything else kept in order
  std::vector<uint32_t> start(n + 1);
  for (auto& p : b.posts) start[id[p.name] + 1]++;
  for (uint32_t i = 0; i < n; i++) start[i + 1] += start[i];
  std::vector<uint32_t> list(b.posts.size());
  {
    auto at = start;
    for (uint32_t i = 0; i < b.posts.size(); i++) list[at[id[b.posts[i].name]]++] = i;
  }
  for (uint32_t i = 0; i < w.h.declared; i++) {
    for (uint32_t k = start[i]; k < start[i + 1]; k++) {
      Posting p = b.posts[list[k]].p;
      if (p.container != kNone) p.container = id[p.container];
      w.AddDecl(p);
    }
    w.NextName();
  }
  w.EndDecls();
  start.assign(n + 1, 0);
  for (uint32_t x : b.idents) start[id[x] + 1]++;
  for (uint32_t i = 0; i < n; i++) start[i + 1] += start[i];
  list.resize(b.idents.size());
  {
    auto at = start;
    for (uint32_t f = 0; f < b.files.size(); f++)
      for (uint32_t k = 0; k < b.files[f].identCount; k++) list[at[id[b.idents[b.files[f].idents + k]]]++] = f;
  }
  for (uint32_t i = 0; i < n; i++) {
    for (uint32_t k = start[i]; k < start[i + 1]; k++) w.AddIdent(list[k]);
    w.NextName();
  }
  w.EndIdents();
  std::vector<uint32_t> atoms;
  for (auto& f : b.files) {
    atoms.clear();
    for (uint32_t k = 0; k < f.atomCount; k++) atoms.push_back(id[b.atoms[f.atoms + k]]);
    w.AddFile(f.rec, f.path, atoms, std::string_view(b.rest.s).substr(f.rest, f.restLen));
  }
  auto s = w.Finish();
  err = w.err;
  return s;
}

// ---------------------------------------------------------------- merging
std::shared_ptr<const Segment> Merge(const std::vector<MergeInput>& in, const Target& t, const std::atomic<bool>& cancel,
                                     DWORD& err) {
  err = 0;
  struct Source {
    const Segment* s;
    const MergeInput* in;
    std::vector<uint32_t> file;  // old -> new
    std::vector<uint32_t> name;  // old -> new; at first: 1 = a live file uses it
    std::vector<uint8_t> kinds;  // per declared name, of the live files only
  };
  std::vector<Source> src(in.size());
  uint32_t files = 0;
  size_t at = 0;
  try {
    std::vector<uint32_t> atoms;
    std::string_view rest;
    for (; at < in.size(); at++) {
      Source& s = src[at];
      s.s = in[at].seg.get();
      s.in = &in[at];
      s.file.assign(s.s->Files(), kNone);
      s.name.assign(s.s->Names(), 0);
      s.kinds.assign(s.s->Declared(), 0);
      for (uint32_t f = 0; f < s.s->Files(); f++) {
        if (in[at].Dead(f)) continue;
        s.file[f] = files++;
        if (s.s->File(f).status != FileStatus::Ok) continue;
        s.s->Raw(f, atoms, rest);
        for (uint32_t a : atoms) s.name[a] = 1;
      }
      for (uint32_t i = 0; i < s.s->Declared(); i++) {
        uint32_t prev = 0;
        for (In d = s.s->Decls(i); d.more();) {
          Posting p = ReadPosting(d, prev);
          if (p.file >= s.file.size()) throw Damaged{};
          if (s.file[p.file] != kNone) s.kinds[i] |= KindBit(p.kind, p.flags);
        }
      }
      if (cancel) return nullptr;
    }

    Writer w(t);
    w.crash = 5;
    // The names twice: the declared ones first. In every segment both parts are in order.
    auto names = [&](bool declared) {
      struct Cur {
        size_t src;
        Segment::NameIter it;
      };
      std::vector<Cur> cur;
      for (size_t i = 0; i < src.size(); i++) {
        const Segment& s = *src[i].s;
        at = i;
        cur.push_back({i, {s, 0, s.Declared()}});
        cur.push_back({i, {s, s.Declared(), s.Names()}});
      }
      std::erase_if(cur, [&](Cur& c) { at = c.src; return !c.it.Next(); });
      string name;
      std::vector<std::pair<size_t, uint32_t>> same;
      while (!cur.empty()) {
        size_t best = 0;
        for (size_t i = 1; i < cur.size(); i++)
          if (CompareNames(cur[i].it.name, cur[best].it.name) < 0) best = i;
        name = cur[best].it.name;
        same.clear();
        uint8_t kinds = 0;
        bool used = false;
        for (size_t i = best; i < cur.size();) {
          Cur& c = cur[i];
          if (c.it.name != name) {
            i++;
            continue;
          }
          const Source& s = src[c.src];
          same.push_back({c.src, c.it.id});
          if (c.it.id < s.kinds.size()) kinds |= s.kinds[c.it.id];
          used = used || s.name[c.it.id];
          at = c.src;
          if (c.it.Next()) i++;
          else cur.erase(cur.begin() + i);
        }
        if (!used || (kinds != 0) != declared) continue;
        // (marks and numbers share the array: in the first round numbers are kept apart by the top bit)
        for (auto [k, id] : same) src[k].name[id] = w.h.names | 0x80000000;
        w.AddName(name, kinds);
      }
      return !cancel;
    };
    if (!names(true)) return nullptr;
    if (!names(false)) return nullptr;
    w.EndNames();
    for (auto& s : src)
      for (uint32_t& n : s.name) n = n & 0x80000000 ? n & 0x7FFFFFFF : kNone;
    // The lists of each new name: those of the old ones, one after the other. The declared names of a segment that
    // still are declared by it come in the new order.
    std::vector<uint32_t> next(src.size());
    for (uint32_t id = 0; id < w.h.declared; id++) {
      for (size_t i = 0; i < src.size(); i++) {
        at = i;
        const Source& s = src[i];
        uint32_t& k = next[i];
        while (k < s.kinds.size() && (!s.kinds[k] || s.name[k] < id)) k++;
        if (k >= s.kinds.size() || s.name[k] != id) continue;
        uint32_t prev = 0;
        for (In d = s.s->Decls(k++); d.more();) {
          Posting p = ReadPosting(d, prev);
          if ((p.file = s.file[p.file]) == kNone) continue;
          if (p.container != kNone) {
            if (p.container >= s.name.size() || s.name[p.container] == kNone) throw Damaged{};
            p.container = s.name[p.container];
          }
          w.AddDecl(p);
        }
      }
      w.NextName();
    }
    if (cancel) return nullptr;
    w.EndDecls();
    // For the others that does not hold (a name can be declared in one segment and only mentioned in another): they are
    // sorted by the new number first.
    {
      struct Old {
        uint32_t id, name;
      };
      std::vector<std::vector<Old>> old(src.size());
      for (size_t i = 0; i < src.size(); i++) {
        auto& v = old[i];
        size_t n = 0;
        for (uint32_t x : src[i].name) n += x != kNone;
        v.reserve(n);
        for (uint32_t k = 0; k < src[i].name.size(); k++)
          if (src[i].name[k] != kNone) v.push_back({src[i].name[k], k});
        std::sort(v.begin(), v.end(), [](const Old& a, const Old& b) { return a.id < b.id; });
      }
      std::vector<size_t> pos(src.size());
      for (uint32_t id = 0; id < w.h.names; id++) {
        for (size_t i = 0; i < src.size(); i++) {
          if (pos[i] >= old[i].size() || old[i][pos[i]].id != id) continue;
          at = i;
          const Source& s = src[i];
          uint32_t prev = 0;
          for (In d = s.s->Idents(old[i][pos[i]++].name); d.more();) {
            prev += d.V();
            if (prev >= s.file.size()) throw Damaged{};
            if (s.file[prev] != kNone) w.AddIdent(s.file[prev]);
          }
        }
        w.NextName();
      }
    }
    if (cancel) return nullptr;
    w.EndIdents();
    for (at = 0; at < src.size(); at++) {
      const Source& s = src[at];
      for (uint32_t f = 0; f < s.file.size(); f++) {
        if (s.file[f] == kNone) continue;
        const FileRec& r = s.s->File(f);
        rest = {};
        atoms.clear();
        if (r.status == FileStatus::Ok) s.s->Raw(f, atoms, rest);
        for (uint32_t& a : atoms) a = s.name[a];
        w.AddFile(r, s.s->Path(f), atoms, rest);
      }
      if (cancel) return nullptr;
    }
    auto r = w.Finish();
    err = w.err;
    return r;
  } catch (const Damaged&) {
    if (at < in.size()) in[at].seg->damaged = true;
    throw;
  }
}
}  // namespace lang::core
