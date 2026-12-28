// See pack.h.
#include "pack.h"

#include "diskcache.h"

namespace lang::cs {
namespace {
constexpr char kMagic[9] = "GlcsPk01";  // changes with the layout and with what net::Assembly gives

uint64_t Sum(std::string_view s) {
  uint64_t h = 0xCBF29CE484222325ull;
  size_t i = 0;
  for (; i + 8 <= s.size(); i += 8) {
    uint64_t x;
    memcpy(&x, s.data() + i, 8);
    h = (h ^ x) * 0x100000001B3ull, h ^= h >> 29;
  }
  for (; i < s.size(); i++) h = (h ^ (unsigned char)s[i]) * 0x100000001B3ull;
  return h;
}
}  // namespace

uint32_t Pack::Hash(sv s) {
  uint32_t h = 2166136261u;
  for (unsigned char c : s) h = (h ^ c) * 16777619u;
  return h ? h : 1;
}

string Pack::KeyOf(const std::vector<AsmFile>& files) {
  string all = kMagic;
  for (auto& f : files) {
    all += Narrow(Lower(f.path)) + '\n';
    all.append((const char*)&f.size, 8).append((const char*)&f.mtime, 8);
  }
  char out[40];
  sprintf_s(out, "%016llx%016llx", (unsigned long long)Sum(all), (unsigned long long)Sum(all + "x" + std::to_string(all.size())));
  return out;
}

string Pack::Make(const std::vector<AsmFile>& files) {
  // A few at a time: when they are not in the system's file cache yet, it is the disk that takes the time.
  struct Found {
    std::vector<net::TypeName> types;
    std::vector<std::vector<uint32_t>> exts;  // per type
  };
  std::vector<Found> all(files.size());
  std::atomic<size_t> next{0};
  auto work = [&] {
    for (size_t i; (i = next++) < all.size();) {
      auto a = net::Assembly::Open(files[i].path);
      if (!a) continue;
      Found& f = all[i];
      f.types = a->Types();
      f.exts.resize(f.types.size());
      for (size_t t = 0; t < f.types.size(); t++) {
        if (!(f.types[t].flags & F_Extension)) continue;
        auto& names = f.exts[t];
        if (auto u = a->Read(f.types[t].token))
          for (auto& d : u->decls)
            if (d.flags & F_Extension && d.name) names.push_back(Hash(u->Str(d.name)));
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
      }
    }
  };
  {
    std::vector<std::jthread> more;
    for (size_t i = 0; i < 3 && all.size() > 8; i++) more.emplace_back(work);
    work();
  }
  std::vector<std::pair<uint32_t, uint32_t>> order;  // assembly, type
  std::map<sv, uint32_t> spaces;
  for (uint32_t i = 0; i < all.size() && i < 0xFFFF; i++)
    for (uint32_t t = 0; t < all[i].types.size(); t++) {
      auto& x = all[i].types[t];
      if (x.name.size() > 0xFFFF) continue;
      order.push_back({i, t});
      for (sv ns = x.ns; spaces.try_emplace(ns, 0).second && !ns.empty();) {
        size_t dot = ns.rfind('.');
        if (dot == ns.npos) break;
        ns = ns.substr(0, dot);
      }
    }
  auto type = [&](const std::pair<uint32_t, uint32_t>& p) -> const net::TypeName& { return all[p.first].types[p.second]; };
  std::sort(order.begin(), order.end(), [&](auto& a, auto& b) {
    auto &x = type(a), &y = type(b);
    if (int c = x.ns.compare(y.ns)) return c < 0;
    if (int c = x.name.compare(y.name)) return c < 0;
    return x.arity != y.arity ? x.arity < y.arity : a < b;
  });
  string strings;
  std::vector<SpaceRow> spaceRows;
  std::vector<TypeRow> typeRows;
  std::vector<NameRow> names;
  std::vector<ExtRow> exts;
  std::vector<uint32_t> hashes;
  for (auto& [ns, n] : spaces) {
    n = (uint32_t)spaceRows.size();
    spaceRows.push_back({(uint32_t)strings.size(), (uint32_t)ns.size(), 0, 0});
    strings += ns;
  }
  for (auto& p : order) {
    auto& x = type(p);
    const uint32_t id = (uint32_t)typeRows.size(), space = spaces[x.ns];
    if (space > 0xFFFF) continue;
    if (!spaceRows[space].count++) spaceRows[space].first = id;
    typeRows.push_back({(uint32_t)strings.size(), x.flags, x.token, (uint16_t)x.name.size(), x.arity, (uint16_t)p.first, (uint16_t)space, (uint32_t)x.kind});
    strings += x.name;
    names.push_back({Hash(x.name), id});
    if (auto& e = all[p.first].exts[p.second]; !e.empty()) {
      exts.push_back({id, (uint32_t)hashes.size(), (uint32_t)e.size()});
      hashes.insert(hashes.end(), e.begin(), e.end());
    }
  }
  std::stable_sort(names.begin(), names.end(), [](auto& a, auto& b) { return a.hash < b.hash; });

  string out(sizeof(Head), '\0');
  Head h{};
  memcpy(h.magic, kMagic, 8);
  auto put = [&](const void* p, size_t n) {
    uint32_t at = (uint32_t)out.size();
    out.append((const char*)p, n);
    return at;
  };
  h.assemblies = (uint32_t)files.size(), h.spaces = (uint32_t)spaceRows.size(), h.types = (uint32_t)typeRows.size();
  h.exts = (uint32_t)exts.size(), h.hashes = (uint32_t)hashes.size(), h.strings = (uint32_t)strings.size();
  h.atSpaces = put(spaceRows.data(), spaceRows.size() * sizeof(SpaceRow));
  h.atTypes = put(typeRows.data(), typeRows.size() * sizeof(TypeRow));
  h.atNames = put(names.data(), names.size() * sizeof(NameRow));
  h.atExts = put(exts.data(), exts.size() * sizeof(ExtRow));
  h.atHashes = put(hashes.data(), hashes.size() * 4);
  h.atStrings = put(strings.data(), strings.size());
  h.size = (uint32_t)out.size();
  h.sum = Sum(sv(out).substr(sizeof(Head)));
  memcpy(out.data(), &h, sizeof h);
  return out;
}

bool Pack::Use(sv data) {
  if (data.size() < sizeof(Head)) return false;
  auto* h = reinterpret_cast<const Head*>(data.data());
  if (memcmp(h->magic, kMagic, 8) != 0 || h->size != data.size() || h->assemblies != files_.size() || h->sum != Sum(data.substr(sizeof(Head)))) return false;
  auto fits = [&](uint32_t at, uint64_t n, uint64_t each) { return at >= sizeof(Head) && at + n * each <= data.size(); };
  if (!fits(h->atSpaces, h->spaces, sizeof(SpaceRow)) || !fits(h->atTypes, h->types, sizeof(TypeRow)) || !fits(h->atNames, h->types, sizeof(NameRow)) ||
      !fits(h->atExts, h->exts, sizeof(ExtRow)) || !fits(h->atHashes, h->hashes, 4) || !fits(h->atStrings, h->strings, 1))
    return false;
  data_ = data, head_ = h;
  return true;
}

namespace {
std::mutex g_mu;
std::vector<std::weak_ptr<const Pack>> g_packs;
}  // namespace

std::shared_ptr<const Pack> Pack::For(std::vector<AsmFile> files) {
  const string key = KeyOf(files);
  static std::mutex making;  // two threads that need the same one: the second waits
  std::lock_guard one(making);
  {
    std::lock_guard l(g_mu);
    std::erase_if(g_packs, [](auto& w) { return w.expired(); });
    for (auto& w : g_packs)
      if (auto p = w.lock(); p && p->key_ == key) return p;
  }
  static std::atomic<uint64_t> serial{0};
  std::shared_ptr<Pack> p(new Pack);
  p->key_ = key, p->files_ = std::move(files), p->serial_ = ++serial;
  p->open_.resize(p->files_.size());
  auto map = [&](const wstring& path) {
    p->file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    LARGE_INTEGER size{};
    if (p->file_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(p->file_, &size) || size.QuadPart < (LONGLONG)sizeof(Head) || size.QuadPart > (64 << 20)) return false;
    p->map_ = CreateFileMappingW(p->file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (p->map_) p->view_ = (const char*)MapViewOfFile(p->map_, FILE_MAP_READ, 0, 0, 0);
    return p->view_ && p->Use(sv(p->view_, (size_t)size.QuadPart));
  };
  auto unmap = [&] {
    if (p->view_) UnmapViewOfFile(p->view_);
    if (p->map_) CloseHandle(p->map_);
    if (p->file_ != INVALID_HANDLE_VALUE) CloseHandle(p->file_);
    p->view_ = nullptr, p->map_ = nullptr, p->file_ = INVALID_HANDLE_VALUE;
  };
  const wstring path = CachePath(L"names\\" + Widen(key) + L".bin");
  if (path.empty() || !map(path)) {
    unmap();
    string made = Make(p->files_);
    const bool stored = !path.empty() && StoreFile(path, made, false) && map(path);
    if (!stored) {
      unmap();
      p->own_ = std::move(made);
      p->Use(p->own_);
    }
  } else {
    TouchFile(path);
  }
  std::lock_guard l(g_mu);
  g_packs.push_back(p);
  return p;
}

Pack::~Pack() {
  if (view_) UnmapViewOfFile(view_);
  if (map_) CloseHandle(map_);
  if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
}

Pack::TypeInfo Pack::Type(uint32_t i) const {
  const TypeRow& t = At<TypeRow>(head_->atTypes)[i];
  const SpaceRow& s = At<SpaceRow>(head_->atSpaces)[t.space];
  return {Text(s.name, s.len), Text(t.name, t.len), t.arity, (DeclKind)t.kind, t.flags, t.token, t.assembly};
}

string Pack::Stamp(uint32_t assembly) const {
  const AsmFile& f = files_[assembly];
  char out[20];
  sprintf_s(out, "%08x", (uint32_t)(Sum(Narrow(Lower(f.path)) + ' ' + std::to_string(f.size) + ' ' + std::to_string(f.mtime)) >> 20));
  return out;
}

void Pack::Named(sv name, std::vector<uint32_t>& out) const {
  const uint32_t h = Hash(name);
  auto *a = At<NameRow>(head_->atNames), *e = a + head_->types;
  for (auto* it = std::lower_bound(a, e, h, [](const NameRow& r, uint32_t v) { return r.hash < v; }); it != e && it->hash == h; ++it) {
    const TypeRow& t = At<TypeRow>(head_->atTypes)[it->type];
    if (Text(t.name, t.len) == name) out.push_back(it->type);
  }
}

const Pack::SpaceRow* Pack::Space(sv ns) const {
  auto *a = At<SpaceRow>(head_->atSpaces), *e = a + head_->spaces;
  auto* it = std::lower_bound(a, e, ns, [&](const SpaceRow& r, sv v) { return Text(r.name, r.len) < v; });
  return it != e && Text(it->name, it->len) == ns ? it : nullptr;
}

bool Pack::HasNamespace(sv ns) const { return Space(ns) != nullptr; }

void Pack::InNamespace(sv ns, std::vector<uint32_t>& out) const {
  if (auto* s = Space(ns))
    for (uint32_t i = 0; i < s->count; i++) out.push_back(s->first + i);
}

void Pack::Namespaces(sv under, std::vector<string>& out) const {
  string prefix(under);
  if (!prefix.empty()) prefix += '.';
  auto *a = At<SpaceRow>(head_->atSpaces), *e = a + head_->spaces;
  for (auto* it = std::lower_bound(a, e, sv(prefix), [&](const SpaceRow& r, sv v) { return Text(r.name, r.len) < v; }); it != e; ++it) {
    sv n = Text(it->name, it->len);
    if (!n.starts_with(prefix)) break;
    if (n.size() > prefix.size() && n.find('.', prefix.size()) == n.npos) out.push_back(string(n.substr(prefix.size())));
  }
}

void Pack::ExtensionClasses(sv ns, std::vector<uint32_t>& out) const {
  auto* s = Space(ns);
  if (!s || !s->count) return;
  auto *a = At<ExtRow>(head_->atExts), *e = a + head_->exts;
  for (auto* it = std::lower_bound(a, e, s->first, [](const ExtRow& r, uint32_t v) { return r.type < v; }); it != e && it->type < s->first + s->count; ++it) out.push_back(it->type);
}

void Pack::Extensions(sv ns, sv name, std::vector<uint32_t>& out) const {
  auto* s = Space(ns);
  if (!s || !s->count) return;
  const uint32_t h = Hash(name);
  auto *a = At<ExtRow>(head_->atExts), *e = a + head_->exts;
  for (auto* it = std::lower_bound(a, e, s->first, [](const ExtRow& r, uint32_t v) { return r.type < v; }); it != e && it->type < s->first + s->count; ++it) {
    auto* names = At<uint32_t>(head_->atHashes) + it->first;
    if (std::binary_search(names, names + it->count, h)) out.push_back(it->type);
  }
}

std::shared_ptr<const net::Assembly> Pack::Open(uint32_t i) const {
  std::lock_guard l(mu_);  // (opening is quick; two threads that want the same one must not both do it)
  if (open_[i]) return open_[i];
  auto a = net::Assembly::Open(files_[i].path);
  const wstring low = Lower(files_[i].path);
  const bool fixed = low.find(L"\\packs\\") != wstring::npos || low.find(L"\\.nuget\\packages\\") != wstring::npos || low.find(L"\\reference assemblies\\") != wstring::npos;
  if (fixed) open_[i] = a;
  return a;
}

size_t Pack::OpenCount() const {
  std::lock_guard l(mu_);
  return (size_t)std::count_if(open_.begin(), open_.end(), [](auto& a) { return a != nullptr; });
}

size_t Pack::Bytes() const {
  size_t n = own_.capacity() + sizeof *this + open_.capacity() * sizeof open_[0];
  for (auto& f : files_) n += sizeof f + f.path.capacity() * 2;
  std::lock_guard l(mu_);
  for (auto& a : open_)
    if (a) n += a->Types().capacity() * sizeof(net::TypeName) + a->Forwards().capacity() * sizeof(net::Forward);
  return n;
}

}  // namespace lang::cs
