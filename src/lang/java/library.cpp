// See library.h.
#pragma optimize("s", on)
#include "library.h"

#include "../cs/diskcache.h"
#include "../frontend.h"
#include "classfile.h"

namespace lang {
const Frontend* JavaFrontend();
}

namespace lang::java {

constexpr size_t kUnitBytes = 7 << 20;  // the types read, kept for the whole process
constexpr size_t kJarBytes = 5 << 20;   // the lists of jars that are kept without being in use
constexpr size_t kLibraries = 3;

uint32_t HashName(sv s) {
  uint32_t h = 2166136261u;
  for (unsigned char c : s) h = (h ^ c) * 16777619u;
  return h;
}

UnitIndex::UnitIndex(std::shared_ptr<const Unit> u) : unit(std::move(u)) {
  const auto& d = unit->decls;
  const size_t n = d.size();
  first.assign(n + 1, kNone), next.assign(n, kNone);
  std::vector<uint32_t> hash(unit->atoms.size(), 0);
  names.reserve(n);
  for (size_t i = n; i--;) {
    const DeclId p = d[i].parent;
    DeclId& head = first[p == kNone ? n : p];
    next[i] = head;
    head = (DeclId)i;
    if (!d[i].name || (d[i].kind == DeclKind::Param && !unit->bodies)) continue;
    uint32_t& h = hash[d[i].name];
    if (!h) h = HashName(unit->Str(d[i].name));
    names.push_back({h, (DeclId)i});
  }
  std::sort(names.begin(), names.end());
  names.shrink_to_fit();
  // (what is generated is nowhere in the text; it comes behind everything else)
  size_t m = n;
  while (m && d[m - 1].flags & F_Generator) m--;
  auto before = [](const Decl& a, const Decl& b) { return a.span.pos < b.span.pos; };
  if (m == n && std::is_sorted(d.begin(), d.end(), before)) return;
  order.resize(m);
  for (size_t i = 0; i < m; i++) order[i] = (DeclId)i;
  std::sort(order.begin(), order.end(), [&](DeclId a, DeclId b) { return d[a].span.pos != d[b].span.pos ? d[a].span.pos < d[b].span.pos : a < b; });
}

size_t UnitBytes(const Unit& u) {
  size_t n = sizeof u + u.decls.capacity() * sizeof(Decl) + u.types.capacity() * sizeof(Type) + u.imports.capacity() * sizeof(Import) +
             u.lists.capacity() * 4 + u.idents.capacity() * 4 + u.exprs.capacity() * sizeof(Expr) + u.refs.capacity() * sizeof(Ref) +
             u.atoms.capacity() * sizeof(string);
  for (auto& a : u.atoms)
    if (a.capacity() > 15) n += a.capacity() + 1;
  return n;
}

size_t UnitIndex::Bytes() const { return UnitBytes(*unit) + (first.capacity() + next.capacity() + order.capacity()) * 4 + names.capacity() * 8 + sizeof *this; }

// ---------------------------------------------------------------- caches
namespace {
using UnitKey = std::pair<uint64_t, string>;  // the jar, the type
struct UnitKeyHash {
  size_t operator()(const UnitKey& k) const { return std::hash<string>()(k.second) ^ (size_t)(k.first * 0x9E3779B97F4A7C15ull); }
};
struct UnitCache {
  struct Entry {
    std::shared_ptr<const UnitIndex> unit;
    std::list<UnitKey>::iterator use;
  };
  std::mutex mu;
  std::unordered_map<UnitKey, Entry, UnitKeyHash> units;
  std::list<UnitKey> recent;  // most recently used first
  size_t bytes = 0;
};
UnitCache g_units;

struct Lib {
  std::vector<LibFile> files;
  std::shared_ptr<const Library> library;
  uint64_t at = 0;  // when the files were looked at last
};
std::mutex g_mu;
std::list<Lib> g_libs;                          // most recently used first
std::list<std::shared_ptr<const Jar>> g_jars;   // the same; the ones of the libraries are here, too

uint64_t Mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x9E3779B97F4A7C15ull ^ (h >> 31); }
uint64_t StampFor(const LibFile& f) {
  uint64_t h = 1;
  for (const wstring* p : {&f.classes, &f.sources}) {
    if (p->empty()) continue;
    const FileStamp s = StampOf(*p);
    h = Mix(Mix(Mix(h, std::hash<wstring>()(Lower(*p))), s.size), s.time);
  }
  return h;
}

int KeepClass(sv n) { return n.ends_with(".class") && !n.starts_with("META-INF/") && !n.ends_with("-info.class") ? 0 : -1; }
int KeepSource(sv n) { return n.ends_with(".java") && !n.starts_with("META-INF/") && !n.ends_with("-info.java") ? 0 : -1; }
// With the name of the module in front: "java.base/java/util/List". (Folders of packages have no dot in their names.)
int CutModule(sv n) {
  const size_t s = n.find('/'), d = n.find('.');
  return s != sv::npos && (d < s || n.starts_with("java.")) ? (int)s + 1 : 0;
}
int KeepImage(sv n) { return KeepClass(n) < 0 ? -1 : (int)n.find('/') + 1; }
int KeepJdkSource(sv n) { return KeepSource(n) < 0 ? -1 : CutModule(n); }
int KeepJmod(sv n) { return n.starts_with("classes/") ? (KeepClass(n) < 0 ? -1 : 8) : KeepClass(n); }

constexpr char kOrigin[] = "origin.txt";
const wstring& Root() {
  static const wstring root = [] {
    wstring p = cs::CachePath(L"java\\");
    while (!p.empty() && p.back() == L'\\') p.pop_back();
    return p;
  }();
  return root;
}
}  // namespace

// ---------------------------------------------------------------- a jar
Jar::Jar(LibFile f, std::shared_ptr<const Archive> classes, std::shared_ptr<const Archive> sources, uint64_t stamp)
    : file_(std::move(f)), classes_(std::move(classes)), sources_(std::move(sources)), stamp_(stamp) {
  static std::atomic<uint64_t> serial{0};
  serial_ = ++serial;
}

std::shared_ptr<const Jar> Jar::For(const LibFile& f) {
  const uint64_t stamp = StampFor(f);
  {
    std::lock_guard l(g_mu);
    for (auto it = g_jars.begin(); it != g_jars.end(); ++it)
      if ((*it)->stamp_ == stamp && (*it)->file_ == f) {
        g_jars.splice(g_jars.begin(), g_jars, it);
        return g_jars.front();
      }
  }
  // (the sources of a JDK are complete: with them nothing else of it is needed)
  const bool jdk = IEq(PathName(f.sources), L"src.zip");
  std::shared_ptr<const Archive> src, cls;
  if (!f.sources.empty()) src = Archive::Open(f.sources, jdk ? KeepJdkSource : KeepSource);
  if (!f.classes.empty() && !(jdk && src && src->Count())) {
    const bool image = PathExt(f.classes).empty();
    cls = Archive::Open(f.classes, image ? KeepImage : PathExt(f.classes) == L"jmod" ? KeepJmod : KeepClass);
  }
  if (!src && !cls) return nullptr;
  auto jar = std::make_shared<const Jar>(f, std::move(cls), std::move(src), stamp);
  std::lock_guard l(g_mu);
  g_jars.push_front(jar);
  size_t bytes = 0;
  for (auto it = g_jars.begin(); it != g_jars.end();) {
    bytes += (*it)->Bytes();
    if (bytes > kJarBytes && it != g_jars.begin() && it->use_count() == 1) it = g_jars.erase(it);
    else ++it;
  }
  return jar;
}

bool Jar::Has(sv path) const {
  if (path.empty()) return false;
  if (classes_) return classes_->Find(string(path) + ".class") >= 0;
  return sources_->Find(string(path) + ".java") >= 0;
}

bool Jar::HasPackage(sv path) const {
  const Archive& a = classes_ ? *classes_ : *sources_;
  const string p = string(path) + "/";
  const size_t i = a.LowerBound(p);
  return i < a.Count() && a.Name(i).starts_with(p);
}

void Jar::Types(sv package, std::vector<string>& out) const {
  const Archive& a = classes_ ? *classes_ : *sources_;
  const string p = package.empty() ? "" : string(package) + "/";
  const size_t ext = classes_ ? 6 : 5;
  string next;
  for (size_t i = a.LowerBound(p); i < a.Count() && a.Name(i).starts_with(p);) {
    const sv n = a.Name(i).substr(p.size());
    if (const size_t s = n.find('/'); s != sv::npos) {  // a package inside: jump over it
      next = p + string(n.substr(0, s)) + "0";          // ('0' follows '/')
      i = std::max(a.LowerBound(next), i + 1);
      continue;
    }
    if (n.find('$') == sv::npos && n.size() > ext) out.push_back(string(n.substr(0, n.size() - ext)));
    i++;
  }
}

void Jar::Packages(sv package, std::vector<string>& out) const {
  const Archive& a = classes_ ? *classes_ : *sources_;
  const string p = package.empty() ? "" : string(package) + "/";
  for (size_t i = a.LowerBound(p); i < a.Count() && a.Name(i).starts_with(p);) {
    const sv n = a.Name(i).substr(p.size());
    const size_t s = n.find('/');
    if (s == sv::npos) {
      i++;
      continue;
    }
    out.push_back(string(n.substr(0, s)));
    i = std::max(a.LowerBound(p + out.back() + "0"), i + 1);
  }
}

namespace {
struct FromArchive final : ClassSource {
  const Archive& a;
  explicit FromArchive(const Archive& x) : a(x) {}
  bool Class(sv name, string& bytes) const override {
    const int i = a.Find(string(name) + ".class");
    return i >= 0 && a.Read((size_t)i, bytes);
  }
  bool Has(sv name) const override { return a.Find(string(name) + ".class") >= 0; }
};
}  // namespace

bool Jar::Text(sv path, string& out) const {
  if (sources_) {
    const int i = sources_->Find(string(path) + ".java");
    if (i >= 0 && sources_->Read((size_t)i, out)) {
      // (what Lombok adds is in the class only)
      if (out.starts_with("\xEF\xBB\xBF")) out.erase(0, 3);
      if (!classes_ || out.find("lombok.") == string::npos) {
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, out.data(), (int)out.size(), nullptr, 0) || out.empty()) return true;
        out = Narrow(Widen(out, 1252));
        return true;
      }
    }
  }
  if (!classes_) return false;
  out = ClassText(FromArchive(*classes_), path, Narrow(PathName(file_.classes)));
  return !out.empty();
}

std::shared_ptr<const UnitIndex> Jar::Read(sv path) const {
  UnitKey key{serial_, string(path)};
  auto& c = g_units;
  {
    std::lock_guard l(c.mu);
    if (auto it = c.units.find(key); it != c.units.end()) {
      c.recent.splice(c.recent.begin(), c.recent, it->second.use);
      return it->second.unit;
    }
  }
  string text;
  if (!Text(path, text)) return nullptr;
  auto u = std::make_shared<Unit>();
  ParseOptions opt;
  const wstring file = Widen(path.substr(path.rfind('/') + 1)) + L".java";
  opt.path = file;
  JavaFrontend()->Parse(text, opt, *u);
  u->idents = {};
  u->decls.shrink_to_fit(), u->types.shrink_to_fit(), u->lists.shrink_to_fit(), u->imports.shrink_to_fit(), u->atoms.shrink_to_fit();
  u->exprs.shrink_to_fit(), u->refs.shrink_to_fit();
  auto x = std::make_shared<const UnitIndex>(std::move(u));
  std::lock_guard l(c.mu);
  auto [it, fresh] = c.units.try_emplace(key);
  if (!fresh) return it->second.unit;
  c.recent.push_front(std::move(key));
  it->second = {x, c.recent.begin()};
  c.bytes += x->Bytes();
  while (c.bytes > kUnitBytes && c.recent.size() > 1) {
    auto old = c.units.find(c.recent.back());
    c.bytes -= old->second.unit->Bytes();
    c.units.erase(old);
    c.recent.pop_back();
  }
  return x;
}

// <cache>\java\<jar>-<stamp>\java.util\List.java, and beside the packages a file that tells where the jar is
wstring Jar::FileFor(sv path) const {
  if (Root().empty()) return {};
  const wstring& of = file_.classes.empty() ? file_.sources : file_.classes;
  wstring name = PathName(of);
  if (PathExt(of).empty() || IEq(name, L"rt.jar") || IEq(name, L"src.zip")) {  // a JDK: the name of its folder
    wstring home = PathParent(of);
    while (IEq(PathName(home), L"lib") || IEq(PathName(home), L"jre")) home = PathParent(home);
    name = PathName(home);
  } else {
    name = name.substr(0, name.rfind(L'.'));
  }
  const wstring dir = L"java\\" + name + Format(L"-%08x", (uint32_t)(stamp_ >> 32 ^ stamp_));
  const size_t slash = path.rfind('/');
  string pkg(slash == sv::npos ? sv("default") : path.substr(0, slash));
  std::replace(pkg.begin(), pkg.end(), '/', '.');
  const wstring file = cs::CachePath(dir + L"\\" + Widen(pkg) + L"\\" + Widen(path.substr(slash + 1)) + L".java");
  const wstring origin = cs::CachePath(dir + L"\\" + Widen(kOrigin));
  if (file.empty()) return {};
  if (IsFile(origin)) cs::TouchFile(origin);
  else if (!cs::StoreFile(origin, Narrow(file_.classes) + "\n" + Narrow(file_.sources) + "\n", true)) return {};
  if (IsFile(file)) return cs::TouchFile(file), file;
  string text;
  if (!Text(path, text) || !cs::StoreFile(file, text, true)) return {};
  return file;
}

bool IsLibraryFile(const wstring& path) {
  if (path.find(L"\\java\\") == wstring::npos) return false;  // (before asking for the folder: that creates it)
  const wstring& root = Root();
  return !root.empty() && path.size() > root.size() && path[root.size()] == L'\\' && _wcsnicmp(path.c_str(), root.c_str(), root.size()) == 0;
}

bool OriginOf(const wstring& path, LibFile& jar, string& type) {
  if (!IsLibraryFile(path)) return false;
  const wstring pkg = PathParent(path);
  string text;
  if (!ReadWhole(PathJoin(PathParent(pkg), Widen(kOrigin)), text, 1 << 16)) return false;
  const size_t nl = text.find('\n'), nl2 = text.find('\n', nl + 1);
  if (nl == string::npos || nl2 == string::npos) return false;
  jar.classes = Widen(sv(text).substr(0, nl)), jar.sources = Widen(sv(text).substr(nl + 1, nl2 - nl - 1));
  string p = Narrow(PathName(pkg));
  std::replace(p.begin(), p.end(), '.', '/');
  const string file = Narrow(PathName(path));
  type = (p == "default" ? "" : p + "/") + file.substr(0, file.rfind('.'));
  return true;
}

// ---------------------------------------------------------------- libraries
int Library::Find(sv path) const {
  for (size_t i = 0; i < jars_.size(); i++)
    if (jars_[i]->Has(path)) return (int)i;
  return -1;
}
bool Library::HasPackage(sv path) const {
  return std::any_of(jars_.begin(), jars_.end(), [&](auto& j) { return j->HasPackage(path); });
}

std::shared_ptr<const Library> LibraryFor(const std::vector<LibFile>& files) {
  constexpr uint64_t kRecheckMs = 3000;
  const uint64_t now = NowMs();
  {
    std::lock_guard l(g_mu);
    for (auto it = g_libs.begin(); it != g_libs.end(); ++it)
      if (it->files == files && now - it->at < kRecheckMs) {
        g_libs.splice(g_libs.begin(), g_libs, it);
        return it->library;
      }
  }
  std::vector<std::shared_ptr<const Jar>> jars;
  for (auto& f : files)
    if (auto j = Jar::For(f)) jars.push_back(std::move(j));
  std::lock_guard l(g_mu);
  for (auto it = g_libs.begin(); it != g_libs.end(); ++it)
    if (it->files == files) {
      it->at = now;
      if (it->library->Jars() != jars) it->library = std::make_shared<const Library>(std::move(jars));
      g_libs.splice(g_libs.begin(), g_libs, it);
      return it->library;
    }
  g_libs.push_front({files, std::make_shared<const Library>(std::move(jars)), now});
  if (g_libs.size() > kLibraries) g_libs.pop_back();
  return g_libs.front().library;
}

void DropLibraries() {
  std::list<Lib> libs;
  std::list<std::shared_ptr<const Jar>> jars;
  decltype(UnitCache::units) units;
  {
    std::lock_guard l(g_mu);
    libs.swap(g_libs), jars.swap(g_jars);
  }
  std::lock_guard l(g_units.mu);
  units.swap(g_units.units);
  g_units.recent.clear(), g_units.bytes = 0;
}

size_t LibraryCacheBytes() {
  size_t n = 0;
  {
    std::lock_guard l(g_mu);
    for (auto& j : g_jars) n += j->Bytes();
  }
  std::lock_guard l(g_units.mu);
  return n + g_units.bytes;
}

string LibraryReport() {
  size_t jars = 0, jarBytes = 0;
  {
    std::lock_guard l(g_mu);
    for (auto& j : g_jars) jars++, jarBytes += j->Bytes();
  }
  std::lock_guard l(g_units.mu);
  return "library types " + std::to_string(g_units.units.size()) + " (" + std::to_string(g_units.bytes / 1024) + " KB), jars " + std::to_string(jars) +
         " (" + std::to_string(jarBytes / 1024) + " KB)";
}

}  // namespace lang::java
