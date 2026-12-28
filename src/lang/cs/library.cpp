// See library.h.
#include "library.h"

#include <set>

#include "binder.h"

namespace lang::cs {

constexpr size_t kLibraryUnitBytes = 6 << 20;  // decoded library types kept for the whole process
constexpr size_t kLibraries = 3;

UnitIndex::UnitIndex(std::shared_ptr<const Unit> u) : unit(std::move(u)) {
  const size_t n = unit->decls.size();
  first.assign(n + 1, kNone), next.assign(n, kNone);
  for (size_t i = n; i--;) {
    DeclId p = unit->decls[i].parent;
    DeclId& head = first[p == kNone ? n : p];
    next[i] = head;
    head = (DeclId)i;
  }
}

size_t UnitBytes(const Unit& u) {
  size_t n = sizeof u + u.decls.capacity() * sizeof(Decl) + u.types.capacity() * sizeof(Type) + u.imports.capacity() * sizeof(Import) +
             u.lists.capacity() * 4 + u.idents.capacity() * 4 + u.exprs.capacity() * sizeof(Expr) + u.refs.capacity() * sizeof(Ref) +
             u.atoms.capacity() * sizeof(string);
  for (auto& a : u.atoms)
    if (a.capacity() > 15) n += a.capacity() + 1;
  return n;
}

size_t UnitIndex::Bytes() const { return UnitBytes(*unit) + (first.capacity() + next.capacity()) * 4 + sizeof *this; }

bool Library::Empty() const {
  return std::all_of(packs_.begin(), packs_.end(), [](auto& p) { return !p->TypeCount(); });
}

namespace {
void Add(uint32_t pack, const std::vector<uint32_t>& types, std::vector<Library::Id>& out) {
  for (uint32_t t : types) out.push_back({pack, t});
}
}  // namespace

void Library::Find(std::string_view name, std::vector<Id>& out) const {
  for (uint32_t i = 0; i < packs_.size(); i++) {
    std::vector<uint32_t> found;
    packs_[i]->Named(name, found);
    Add(i, found, out);
  }
}

bool Library::HasNamespace(std::string_view ns) const {
  return std::any_of(packs_.begin(), packs_.end(), [&](auto& p) { return p->HasNamespace(ns); });
}

void Library::Namespaces(std::string_view under, std::vector<string>& out) const {
  const size_t n = out.size();
  for (auto& p : packs_) p->Namespaces(under, out);
  std::sort(out.begin() + (ptrdiff_t)n, out.end());
  out.erase(std::unique(out.begin() + (ptrdiff_t)n, out.end()), out.end());
}

void Library::TypesIn(std::string_view ns, std::vector<Id>& out) const {
  for (uint32_t i = 0; i < packs_.size(); i++) {
    std::vector<uint32_t> found;
    packs_[i]->InNamespace(ns, found);
    Add(i, found, out);
  }
}

void Library::Extensions(std::string_view ns, std::string_view name, std::vector<Id>& out) const {
  for (uint32_t i = 0; i < packs_.size(); i++) {
    std::vector<uint32_t> found;
    if (name.empty()) packs_[i]->ExtensionClasses(ns, found);
    else packs_[i]->Extensions(ns, name, found);
    Add(i, found, out);
  }
}

uint64_t Library::KeyOf(Id id) const {
  const auto t = Name(id);
  return std::hash<wstring>()(PathOf(id)) * 0x9E3779B97F4A7C15ull ^ t.token;
}

std::vector<net::Detail> Library::Details(Id id) const {
  auto a = Assembly(id);
  return a ? a->Details(Name(id).token) : std::vector<net::Detail>();
}

static std::shared_ptr<const Unit> AsInSource(const Unit& from, const std::vector<net::Detail>& details) {
  auto u = std::make_shared<Unit>(from);
  for (size_t i = 0; i < u->decls.size() && i < details.size(); i++) {
    Decl& d = u->decls[i];
    const uint32_t f = details[i].flags;
    auto put = [&](uint32_t if_, uint32_t flag) {
      if (f & if_) d.flags |= flag;
    };
    if (d.kind == DeclKind::Param) put(net::D_Out, F_Setter), put(net::D_In | net::D_RefReadonly, F_Readonly);
    if (d.kind == DeclKind::TypeParam)
      put(net::D_Covariant, F_Getter), put(net::D_Contravariant, F_Setter), put(net::D_Class, F_Ref), put(net::D_Struct | net::D_Unmanaged, F_Sealed);
    if (d.kind == DeclKind::Operator && !(f & net::D_Explicit) && u->Str(d.name) == "operator") d.flags |= F_Optional;
  }
  return u;
}

namespace {
// The types read last, of all libraries.
struct UnitCache {
  using Key = std::pair<uint64_t, uint32_t>;  // Pack::Serial, type
  struct Hash {
    size_t operator()(const Key& k) const { return (size_t)((k.first << 32 ^ k.second) * 0x9E3779B97F4A7C15ull); }
  };
  struct Entry {
    std::shared_ptr<const UnitIndex> unit;
    std::list<Key>::iterator use;
  };
  std::mutex mu;
  std::unordered_map<Key, Entry, Hash> units;
  std::list<Key> recent;  // most recently used first
  size_t bytes = 0;
};
UnitCache g_units;
}  // namespace

std::shared_ptr<const UnitIndex> Library::Read(Id id) const {
  const UnitCache::Key key{packs_[id.pack]->Serial(), id.type};
  auto& c = g_units;
  {
    std::lock_guard l(c.mu);
    if (auto it = c.units.find(key); it != c.units.end()) {
      c.recent.splice(c.recent.begin(), c.recent, it->second.use);
      return it->second.unit;
    }
  }
  auto a = Assembly(id);
  if (!a) return nullptr;
  const uint32_t token = Name(id).token;
  auto u = a->Read(token);
  if (!u || u->decls.empty()) return nullptr;
  auto x = std::make_shared<const UnitIndex>(AsInSource(*u, a->Details(token)));
  std::lock_guard l(c.mu);
  auto [it, fresh] = c.units.try_emplace(key);
  if (!fresh) return it->second.unit;
  c.recent.push_front(key);
  it->second = {x, c.recent.begin()};
  c.bytes += x->Bytes();
  while (c.bytes > kLibraryUnitBytes && c.recent.size() > 1) {
    auto old = c.units.find(c.recent.back());
    c.bytes -= old->second.unit->Bytes();
    c.units.erase(old);
    c.recent.pop_back();
  }
  return x;
}

namespace {
// The .xml files that can describe an assembly, the user's language first.
std::vector<wstring> DocFiles(const wstring& dll) {
  const wstring dir = PathParent(dll), file = PathName(dll).substr(0, PathName(dll).rfind(L'.')) + L".xml";
  std::vector<wstring> places;
  wchar_t lang[LOCALE_NAME_MAX_LENGTH] = {}, parent[LOCALE_NAME_MAX_LENGTH] = {};
  if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SNAME, lang, LOCALE_NAME_MAX_LENGTH) && GetLocaleInfoEx(lang, LOCALE_SPARENT, parent, LOCALE_NAME_MAX_LENGTH))
    for (const wchar_t* l : {lang, parent})
      if (*l) places.push_back(PathJoin(PathJoin(dir, l), file));  // zh-CN, zh-Hans
  places.push_back(PathJoin(dir, file));
  return places;
}

// The content of a file, mapped.
void WithText(const wstring& p, const std::function<void(std::string_view)>& fn) {
  HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  ScopeExit closeFile{[&] { CloseHandle(f); }};
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(f, &size) || !size.QuadPart || size.QuadPart > (256ll << 20)) return;
  HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
  if (!m) return;
  ScopeExit closeMap{[&] { CloseHandle(m); }};
  auto* data = (const char*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
  if (!data) return;
  ScopeExit unmap{[&] { UnmapViewOfFile(data); }};
  fn({data, (size_t)size.QuadPart});
}
}  // namespace

void Library::Summaries(Id id, std::unordered_map<string, string>& docs) const {
  // Everything of the type has its full name behind name="X: (a long pattern is found much faster than a short one)
  const auto type = Name(id);
  const string full = (type.ns.empty() ? "" : string(type.ns) + ".") + string(type.name);
  const std::boyer_moore_horspool_searcher find(full.begin(), full.end());
  size_t left = docs.size();
  for (auto& p : DocFiles(PathOf(id))) {
    if (!left) break;
    WithText(p, [&](std::string_view s) {
      for (const char *at = s.data(), *end = at + s.size(); left && (at = std::search(at, end, find)) != end;) {
        const char* hit = at;
        at += full.size();
        if (hit - s.data() < 8 || memcmp(hit - 8, "name=\"", 6) != 0) continue;
        const char* z = (const char*)memchr(at, '"', (size_t)(end - at));
        if (!z) break;
        auto it = docs.find(string(hit - 2, z));
        if (it == docs.end() || !it->second.empty()) continue;
        std::string_view rest(z, std::min<size_t>((size_t)(end - z), 64 << 10));
        rest = rest.substr(0, rest.find("</member>"));
        size_t a = rest.find("<summary>"), b = rest.find("</summary>");
        if (a == rest.npos || b == rest.npos || b < a) continue;
        bool inherit = false;
        it->second = TidyDoc(rest.substr(a + 9, b - a - 9), inherit);
        if (!it->second.empty()) left--;
      }
    });
  }
}

string Library::Doc(Id id, const string& docId) const {
  if (docId.empty()) return {};
  const string key = "name=\"" + docId + "\"";
  string out;
  for (auto& p : DocFiles(PathOf(id))) {
    if (!out.empty()) break;
    WithText(p, [&](std::string_view s) {
      const char* end = s.data() + s.size();
      const char* at = std::search(s.data(), end, std::boyer_moore_horspool_searcher(key.begin(), key.end()));
      if (at == end) return;
      std::string_view rest(at + key.size(), std::min<size_t>(end - at - key.size(), 64 << 10));
      if (size_t z = rest.find("</member>"); z != rest.npos) rest = rest.substr(0, z);
      if (size_t z = rest.find('>'); z != rest.npos) out = rest.substr(z + 1);
    });
  }
  return out;
}

// ---------------------------------------------------------------- libraries by their files
namespace {
constexpr uint64_t kRecheckMs = 3000;
struct Lib {
  std::shared_ptr<const std::vector<wstring>> files;
  std::shared_ptr<const Library> library;
  uint64_t at = 0;  // when the files were looked at last
};
std::mutex g_mu;
std::list<Lib> g_libs;  // most recently used first

// The assemblies in groups that are likely to be used together by other projects as well: every folder with many of
// them (a reference pack), and the rest.
std::vector<std::vector<AsmFile>> Groups(const std::vector<wstring>& files) {
  std::map<wstring, std::vector<AsmFile>> dirs;
  for (auto& f : files) dirs[Lower(PathParent(f))].push_back({f});
  std::vector<std::vector<AsmFile>> out;
  std::vector<AsmFile> rest;
  for (auto& [dir, list] : dirs) {
    if (list.size() < 8) {
      for (auto& f : list) {
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (!GetFileAttributesExW(f.path.c_str(), GetFileExInfoStandard, &d)) continue;
        f.size = (uint64_t)d.nFileSizeHigh << 32 | d.nFileSizeLow, f.mtime = (uint64_t)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime;
        rest.push_back(std::move(f));
      }
      continue;
    }
    std::unordered_map<wstring, AsmFile> there;  // one look at the folder is much quicker than one at every file
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*.dll").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h != INVALID_HANDLE_VALUE) {
      do there[Lower(fd.cFileName)] = {L"", (uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow, (uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime};
      while (FindNextFileW(h, &fd));
      FindClose(h);
    }
    std::vector<AsmFile> group;
    for (auto& f : list)
      if (auto it = there.find(Lower(PathName(f.path))); it != there.end()) group.push_back({f.path, it->second.size, it->second.mtime});
    out.push_back(std::move(group));
  }
  if (!rest.empty()) out.push_back(std::move(rest));
  return out;
}
}  // namespace

std::shared_ptr<const Library> LibraryFor(const std::shared_ptr<const std::vector<wstring>>& files) {
  const uint64_t now = NowMs();
  std::shared_ptr<const Library> old;
  {
    std::lock_guard l(g_mu);
    for (auto it = g_libs.begin(); it != g_libs.end(); ++it)
      if (it->files == files || *it->files == *files) {
        g_libs.splice(g_libs.begin(), g_libs, it);
        if (now - it->at < kRecheckMs) return it->library;
        old = it->library;
        break;
      }
  }
  std::vector<std::shared_ptr<const Pack>> packs;
  auto groups = Groups(*files);
  if (old && old->Packs().size() == groups.size()) {
    bool same = true;
    for (size_t i = 0; i < groups.size() && same; i++) same = old->Packs()[i]->Key() == Pack::KeyOf(groups[i]);
    if (!same) old = nullptr;
  } else {
    old = nullptr;
  }
  if (!old) {
    for (auto& g : groups) packs.push_back(Pack::For(std::move(g)));
    old = std::make_shared<const Library>(std::move(packs), files);
  }
  std::lock_guard l(g_mu);
  std::erase_if(g_libs, [&](auto& x) { return *x.files == *files; });
  g_libs.push_front({files, old, now});
  if (g_libs.size() > kLibraries) g_libs.pop_back();
  return old;
}

void DropLibraries() {
  std::list<Lib> libs;
  decltype(UnitCache::units) units;
  {
    std::lock_guard l(g_mu);
    libs.swap(g_libs);
  }
  std::lock_guard l(g_units.mu);
  units.swap(g_units.units);
  g_units.recent.clear(), g_units.bytes = 0;
}

string CacheReport() {
  std::lock_guard l(g_mu);
  string s;
  {
    std::lock_guard l2(g_units.mu);
    s = "library types " + std::to_string(g_units.units.size()) + " (" + std::to_string(g_units.bytes / 1024) + " KB)";
  }
  std::set<const Pack*> seen;
  for (auto& lib : g_libs)
    for (auto& p : lib.library->Packs())
      if (seen.insert(p.get()).second) s += ", pack " + std::to_string(p->Bytes() / 1024) + " KB, " + std::to_string(p->OpenCount()) + " open";
  return s;
}

}  // namespace lang::cs
