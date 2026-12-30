// Rust: packages, crates and where their sources are (see project.h).
#pragma optimize("s", on)
#include "project.h"

#include "../../textio.h"

namespace lang::rust {
using sv = std::string_view;

// ---------------------------------------------------------------- TOML
const Toml* Toml::Get(sv key) const {
  if (kind == Table)
    for (auto& [k, x] : v)
      if (k == key) return &x;
  return nullptr;
}

const Toml* Toml::At(std::initializer_list<const char*> path) const {
  const Toml* t = this;
  for (const char* k : path)
    if (!t || !(t = t->Get(k))) return nullptr;
  return t;
}

namespace {
struct Reader {
  sv s;
  size_t p = 0;
  int depth = 0;
  char C(size_t k = 0) const { return p + k < s.size() ? s[p + k] : 0; }
  void Space(bool lines) {
    for (; p < s.size(); p++) {
      if (s[p] == '#') {
        while (p < s.size() && s[p] != '\n') p++;
        if (p >= s.size() || !lines) return;
      }
      if (s[p] != ' ' && s[p] != '\t' && s[p] != '\r' && !(lines && s[p] == '\n')) return;
    }
  }
  string Quoted() {
    const char q = C();
    string r;
    if (C(1) == q && C(2) == q) {
      p += 3;
      if (C() == '\r') p++;
      if (C() == '\n') p++;
      const size_t z = s.find(string(3, q), p);
      r = string(s.substr(p, z == s.npos ? z : z - p));
      p = z == s.npos ? s.size() : z + 3;
      return r;
    }
    for (p++; p < s.size() && s[p] != q && s[p] != '\n'; p++) {
      if (s[p] == '\\' && q == '"' && p + 1 < s.size()) {
        const char c = s[++p];
        r += c == 'n' ? '\n' : c == 't' ? '\t' : c;
      } else {
        r += s[p];
      }
    }
    if (C() == q) p++;
    return r;
  }
  string Key() {
    Space(false);
    if (C() == '"' || C() == '\'') return Quoted();
    const size_t b = p;
    while (isalnum((unsigned char)C()) || C() == '_' || C() == '-') p++;
    return string(s.substr(b, p - b));
  }
  std::vector<string> Path() {
    std::vector<string> v;
    for (;;) {
      v.push_back(Key());
      Space(false);
      if (C() != '.') return v;
      p++;
    }
  }
  static Toml& Child(Toml& t, const string& key) {
    if (t.kind == Toml::Array && !t.v.empty()) return Child(t.v.back().second, key);
    if (t.kind == Toml::None) t.kind = Toml::Table;
    for (auto& [k, x] : t.v)
      if (k == key) return x;
    return t.v.emplace_back(key, Toml()).second;
  }
  Toml Value() {
    Toml t;
    Space(false);
    if (C() == '"' || C() == '\'') {
      t.kind = Toml::String, t.s = Quoted();
    } else if (C() == '[' && depth < 20) {
      depth++, p++;
      t.kind = Toml::Array;
      for (;;) {
        Space(true);
        if (p >= s.size() || C() == ']') break;
        const size_t at = p;
        t.v.emplace_back(string(), Value());
        Space(true);
        if (C() == ',') p++;
        if (p == at) p++;
      }
      p++, depth--;
    } else if (C() == '{' && depth < 20) {
      depth++, p++;
      t.kind = Toml::Table;
      for (;;) {
        Space(true);
        if (p >= s.size() || C() == '}') break;
        const size_t at = p;
        Pair(t);
        Space(true);
        if (C() == ',') p++;
        if (p == at) p++;
      }
      p++, depth--;
    } else {
      const size_t b = p;
      while (p < s.size() && !strchr(",]}#\r\n", s[p])) p++;
      const sv w = s.substr(b, p - b);
      t.kind = w.starts_with("true") || w.starts_with("false") ? Toml::Bool : Toml::Other;
      t.b = w.starts_with("true"), t.s = string(w);
    }
    return t;
  }
  void Pair(Toml& to) {
    Toml* t = &to;
    for (auto& k : Path()) t = &Child(*t, k);
    Space(false);
    if (C() != '=') return;
    p++;
    *t = Value();
  }
};
}  // namespace

Toml Toml::Parse(sv text) {
  Toml root;
  root.kind = Table;
  Reader r{text};
  Toml* at = &root;
  for (;;) {
    r.Space(true);
    if (r.p >= text.size()) break;
    const size_t b = r.p;
    if (r.C() == '[') {
      const bool list = r.C(1) == '[';
      r.p += list ? 2 : 1;
      at = &root;
      const auto path = r.Path();
      for (auto& k : path) at = &Reader::Child(*at, k);
      if (list) {
        at->kind = Array;
        at = &at->v.emplace_back(string(), Toml()).second;
        at->kind = Table;
      } else if (at->kind == None) {
        at->kind = Table;
      }
      while (r.C() == ']') r.p++;
    } else {
      r.Pair(*at);
    }
    while (r.p < text.size() && text[r.p] != '\n') r.p++;
    if (r.p == b) r.p++;
  }
  return root;
}

// ---------------------------------------------------------------- helpers
namespace {
constexpr uint64_t kFresh = 4000;  // ms

void ListDir(const wstring& dir, const std::function<void(const WIN32_FIND_DATAW&)>& each) {
  WIN32_FIND_DATAW d;
  HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (wcscmp(d.cFileName, L".") && wcscmp(d.cFileName, L"..")) each(d);
  } while (FindNextFileW(h, &d));
  FindClose(h);
}

wstring Env(const wchar_t* name) {
  wchar_t buf[2048];
  const DWORD n = GetEnvironmentVariableW(name, buf, 2048);
  return n && n < 2048 ? NormPath(wstring(buf, n)) : wstring();
}

wstring Home(const wchar_t* env, const wchar_t* folder) {
  wstring h = Env(env);
  if (h.empty()) {
    h = Env(L"USERPROFILE");
    if (!h.empty()) h = PathJoin(h, folder);
  }
  return h;
}

string Under(sv s) {
  string r(s);
  std::replace(r.begin(), r.end(), '-', '_');
  return r;
}

wstring Slashes(sv s) {
  wstring w = Widen(s);
  std::replace(w.begin(), w.end(), L'/', L'\\');
  return w;
}

struct Version {
  int n[3] = {};
  int parts = 0;
  bool pre = false;
  explicit Version(sv s) {
    for (size_t i = 0; i < s.size() && parts < 3;) {
      if (!isdigit((unsigned char)s[i])) break;
      int x = 0;
      while (i < s.size() && isdigit((unsigned char)s[i])) x = std::min(x, 100000000) * 10 + (s[i++] - '0');
      n[parts++] = x;
      if (i < s.size() && s[i] == '-') pre = true;
      if (i >= s.size() || s[i] != '.') break;
      i++;
    }
  }
  bool operator<(const Version& o) const {
    const int c = std::lexicographical_compare(n, n + 3, o.n, o.n + 3) ? 1 : std::equal(n, n + 3, o.n) ? 0 : -1;
    return c ? c > 0 : pre && !o.pre;
  }
};

// Does `version` fit a requirement? "1.2", "^1", "~1.2", "=1.2.3", ">=1, <3"
bool Fits(sv want, sv version) {
  const Version v(version);
  while (!want.empty()) {
    const size_t c = want.find(',');
    sv w = want.substr(0, c);
    want = c == want.npos ? sv() : want.substr(c + 1);
    while (!w.empty() && w[0] == ' ') w.remove_prefix(1);
    char op = '^';
    bool eq = false;
    if (!w.empty() && strchr("^~=<>", w[0])) op = w[0], w.remove_prefix(1);
    if (!w.empty() && w[0] == '=') eq = true, w.remove_prefix(1);
    while (!w.empty() && w[0] == ' ') w.remove_prefix(1);
    const Version r(w);
    if (!r.parts) continue;
    if (op == '<') {
      if (!(v < r) && !(eq && !(r < v))) return false;
      continue;
    }
    if (op == '>') {
      if (v < r || (!eq && !(r < v))) return false;
      continue;
    }
    if (v < r) return false;
    int same = r.parts;
    if (op == '~') same = std::min(r.parts, 2);
    if (op == '^') {
      same = 1;
      while (same < r.parts && !r.n[same - 1]) same++;
    }
    if (!std::equal(v.n, v.n + same, r.n)) return false;
  }
  return true;
}
}  // namespace

const Lock::Pkg* Lock::Find(sv name, sv version) const {
  auto it = std::lower_bound(pkgs.begin(), pkgs.end(), name, [](const Pkg& p, sv n) { return p.name < n; });
  const Pkg* only = nullptr;
  for (; it != pkgs.end() && it->name == name; ++it) {
    if (it->version == version) return &*it;
    if (version.empty()) only = only ? only : &*it;
  }
  return only;
}

// ---------------------------------------------------------------- packages
bool Project::ExistsNow(const wstring& path) {
  const DWORD a = GetFileAttributesW(path.c_str());
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool Project::Exists(const wstring& path) {
  const uint64_t now = NowMs();
  std::lock_guard l(mu_);
  auto [it, fresh] = exists_.try_emplace(path);
  if (fresh || now - it->second.second > (it->second.first ? 30000 : kFresh)) it->second = {ExistsNow(path), now};
  return it->second.first;
}

std::shared_ptr<const Toml> Project::TomlAt(const wstring& path) {
  auto [it, fresh] = tomls_.try_emplace(path);
  if (!fresh) return it->second;
  string raw;
  if (!ExistsNow(path) || !ReadAll(path, raw, 16u << 20)) return nullptr;
  return it->second = std::make_shared<const Toml>(Toml::Parse(raw.starts_with("\xEF\xBB\xBF") ? sv(raw).substr(3) : sv(raw)));
}

std::shared_ptr<const Package> Project::Load(const wstring& dir) {
  auto [it, fresh] = packages_.try_emplace(dir);
  if (!fresh) return it->second;
  auto toml = TomlAt(PathJoin(dir, L"Cargo.toml"));
  const Toml* p = toml ? toml->Get("package") : nullptr;
  if (!p) p = toml ? toml->Get("project") : nullptr;
  if (!p) return nullptr;
  auto pkg = std::make_shared<Package>();
  pkg->dir = dir, pkg->name = p->Str("name");
  // what is said once for the workspace
  std::shared_ptr<const Toml> top;
  wstring topDir;
  auto workspace = [&]() -> const Toml* {
    if (!top) {
      wstring d = dir;
      if (const sv at = p->Str("workspace"); !at.empty()) {
        d = FullPath(PathJoin(dir, Slashes(at)));
        top = TomlAt(PathJoin(d, L"Cargo.toml")), topDir = d;
      }
      for (int n = 0; !top && n < 12 && !d.empty(); n++) {
        auto t = TomlAt(PathJoin(d, L"Cargo.toml"));
        if (t && t->Get("workspace")) top = t, topDir = d;
        const wstring up = PathParent(d);
        if (up == d) break;
        d = up;
      }
      if (!top) top = std::make_shared<const Toml>();
    }
    return top->Get("workspace");
  };
  auto inherited = [&](const char* key) -> string {
    const Toml* t = p->Get(key);
    if (t && t->kind == Toml::Table && t->Get("workspace")) {
      const Toml* w = workspace();
      t = w ? w->At({"package", key}) : nullptr;
    }
    return t ? t->s : string();
  };
  pkg->version = inherited("version");
  if (const string e = inherited("edition"); !e.empty()) pkg->edition = atoi(e.c_str());

  auto deps = [&](const Toml* t) {
    if (!t) return;
    for (auto& [key, x] : t->v) {
      Dep d;
      d.name = Under(key), d.package = key;
      auto read = [&](const Toml& y, const wstring& base) {
        if (y.kind == Toml::String) d.version = y.s;
        if (y.kind != Toml::Table) return;
        if (const sv v = y.Str("version"); !v.empty()) d.version = v;
        if (const sv v = y.Str("package"); !v.empty()) d.package = v;
        if (const sv v = y.Str("git"); !v.empty()) d.git = v;
        if (const sv v = y.Str("path"); !v.empty()) d.path = FullPath(PathJoin(base, Slashes(v)));
        if (const Toml* o = y.Get("optional")) d.optional = o->b;
        const Toml* def = y.Get("default-features");
        if (!def) def = y.Get("default_features");
        if (def) d.defaults = def->b;
        if (const Toml* f = y.Get("features"))
          for (auto& [k, z] : f->v) d.features.push_back(z.s);
      };
      if (x.kind == Toml::Table && x.Get("workspace"))
        if (const Toml* w = workspace())
          if (const Toml* y = w->At({"dependencies", key.c_str()})) read(*y, topDir);
      read(x, dir);
      pkg->deps.push_back(std::move(d));
    }
  };
  auto all = [&](const Toml& t) {
    for (const char* k : {"dependencies", "dev-dependencies", "build-dependencies", "dev_dependencies", "build_dependencies"}) deps(t.Get(k));
  };
  all(*toml);
  if (const Toml* t = toml->Get("target"))
    for (auto& [k, x] : t->v) all(x);
  if (const Toml* f = toml->Get("features"))
    for (auto& [k, x] : f->v) {
      auto& to = pkg->features.emplace_back(k, std::vector<string>()).second;
      for (auto& [n, y] : x.v) to.push_back(y.s);
    }

  // targets
  auto add = [&](CrateTarget::Kind kind, sv name, const wstring& path) {
    const wstring full = FullPath(path);
    for (auto& t : pkg->targets)
      if (IEq(t.path, full)) return;
    if (ExistsNow(full)) pkg->targets.push_back({kind, Under(name), full});
  };
  const Toml* lib = toml->Get("lib");
  if (lib) {
    const Toml* m = lib->Get("proc-macro");
    if (!m) m = lib->Get("proc_macro");
    pkg->procMacro = m && m->b;
  }
  const sv libPath = lib ? lib->Str("path") : sv(), libName = lib ? lib->Str("name") : sv();
  add(CrateTarget::Lib, libName.empty() ? sv(pkg->name) : libName, PathJoin(dir, libPath.empty() ? wstring(L"src\\lib.rs") : Slashes(libPath)));
  struct Kinds {
    const char* key;
    CrateTarget::Kind kind;
    const wchar_t* folder;
  };
  for (auto& k : {Kinds{"bin", CrateTarget::Bin, L"src\\bin"}, Kinds{"example", CrateTarget::Example, L"examples"}, Kinds{"test", CrateTarget::Test, L"tests"},
                  Kinds{"bench", CrateTarget::Bench, L"benches"}}) {
    if (const Toml* t = toml->Get(k.key))
      for (auto& [n, x] : t->v)
        if (const sv path = x.Str("path"); !path.empty()) add(k.kind, x.Str("name"), PathJoin(dir, Slashes(path)));
    if (k.kind == CrateTarget::Bin) add(CrateTarget::Bin, pkg->name, PathJoin(dir, L"src\\main.rs"));
    const wstring folder = PathJoin(dir, k.folder);
    ListDir(folder, [&](const WIN32_FIND_DATAW& d) {
      const wstring name = d.cFileName, path = PathJoin(folder, name);
      if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) add(k.kind, Narrow(name), PathJoin(path, L"main.rs"));
      else if (name.size() > 3 && IEq(name.substr(name.size() - 3), L".rs")) add(k.kind, Narrow(name.substr(0, name.size() - 3)), path);
    });
  }
  const sv build = p->Str("build");
  add(CrateTarget::Build, "build_script_build", PathJoin(dir, build.empty() ? wstring(L"build.rs") : Slashes(build)));
  return packages_[dir] = pkg;
}

std::shared_ptr<const Package> Project::PackageOf(const wstring& file) {
  std::lock_guard l(mu_);
  const wstring dir = PathParent(file);
  auto [it, fresh] = byDir_.try_emplace(dir);
  if (!fresh) return it->second;
  std::shared_ptr<const Package> p;
  wstring d = dir;
  for (int n = 0; n < 24 && !d.empty() && !p; n++) {
    p = Load(d);
    const wstring up = PathParent(d);
    if (up == d) break;
    d = up;
  }
  return byDir_[dir] = p;
}

std::shared_ptr<const Lock> Project::LockFor(const wstring& dir) {
  wstring d = dir;
  for (int n = 0; n < 16 && !d.empty(); n++) {
    auto [it, fresh] = locks_.try_emplace(d);
    if (fresh) {
      const wstring path = PathJoin(d, L"Cargo.lock");
      string raw;
      if (ExistsNow(path) && ReadAll(path, raw, 16u << 20)) {
        auto lock = std::make_shared<Lock>();
        lock->dir = d;
        const Toml t = Toml::Parse(raw);
        if (const Toml* p = t.Get("package"))
          for (auto& [k, x] : p->v) {
            Lock::Pkg& y = lock->pkgs.emplace_back();
            y.name = x.Str("name"), y.version = x.Str("version"), y.source = x.Str("source");
            if (const Toml* ds = x.Get("dependencies"))
              for (auto& [n2, z] : ds->v) y.deps.push_back(z.s);
          }
        std::stable_sort(lock->pkgs.begin(), lock->pkgs.end(), [](auto& a, auto& b) { return a.name < b.name; });
        it->second = lock;
      }
    }
    if (it->second) return it->second;
    const wstring up = PathParent(d);
    if (up == d) break;
    d = up;
  }
  return nullptr;
}

// ---------------------------------------------------------------- crates
uint32_t Project::MakeCrate(const wstring& file, const std::shared_ptr<const Package>& pkg, const CrateTarget* t, const std::shared_ptr<const Lock>& lock, bool std) {
  const wstring key = Lower(file);
  if (auto it = byRoot_.find(key); it != byRoot_.end()) return it->second;
  auto c = std::make_shared<Crate>();
  c->id = (uint32_t)crates_.size(), c->root = file, c->pkg = pkg, c->lock = lock, c->std = std;
  c->name = t ? t->name : Under(Narrow(PathName(file).substr(0, PathName(file).find_last_of(L'.'))));
  c->lib = t && t->kind == CrateTarget::Lib;
  c->edition = pkg ? pkg->edition : 2021;
  crates_.push_back(c);
  byRoot_[key] = c->id;
  return c->id;
}

std::shared_ptr<const Crate> Project::Get(uint32_t id) {
  std::lock_guard l(mu_);
  return id < crates_.size() ? crates_[id] : nullptr;
}

uint32_t Project::CrateAt(const wstring& file) {
  std::lock_guard l(mu_);
  if (auto it = byRoot_.find(Lower(file)); it != byRoot_.end()) return it->second;
  auto pkg = PackageOf(file);
  const CrateTarget* t = nullptr;
  if (pkg)
    for (auto& x : pkg->targets)
      if (IEq(x.path, file)) t = &x;
  const wstring sys = SysRoot();
  const bool std = !sys.empty() && PathUnder(file, sys);
  auto lock = LockFor(pkg ? pkg->dir : PathParent(file));
  if (!lock) lock = LockFor(root_);
  return MakeCrate(file, pkg, t, lock, std);
}

std::vector<uint32_t> Project::CratesOf(const wstring& file) {
  std::lock_guard l(mu_);
  if (auto it = cratesOf_.find(file); it != cratesOf_.end()) return it->second;
  std::vector<uint32_t> v;
  auto pkg = PackageOf(file);
  if (!pkg) return v;
  for (auto& t : pkg->targets) v.push_back(CrateAt(t.path));
  // (the ones around the file first: tests\it\main.rs for tests\it\a.rs)
  std::stable_sort(v.begin(), v.end(), [&](uint32_t a, uint32_t b) {
    auto in = [&](uint32_t c) { return PathUnder(file, PathParent(crates_[c]->root)) ? PathParent(crates_[c]->root).size() : 0; };
    return in(a) > in(b);
  });
  if (cratesOf_.size() > 4000) cratesOf_.clear();
  cratesOf_[file] = v;
  return v;
}

wstring Project::Registry(sv name, sv version, sv want) {
  if (!listed_) {
    listed_ = true;
    auto list = [&](const wstring& dir) {
      ListDir(dir, [&](const WIN32_FIND_DATAW& d) {
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return;
        const string n = Narrow(d.cFileName);
        for (size_t i = n.find('-'); i != n.npos; i = n.find('-', i + 1))
          if (i + 1 < n.size() && isdigit((unsigned char)n[i + 1]) && n.find('.', i) != n.npos) {
            registry_[n.substr(0, i)].push_back({n.substr(i + 1), PathJoin(dir, d.cFileName)});
            return;
          }
        registry_[n].push_back({"", PathJoin(dir, d.cFileName)});  // cargo vendor
      });
    };
    list(PathJoin(root_, L"vendor"));
    if (const wstring sys = SysRoot(); !sys.empty()) list(PathJoin(sys, L"vendor"));
    const wstring src = PathJoin(Home(L"CARGO_HOME", L".cargo"), L"registry\\src");
    ListDir(src, [&](const WIN32_FIND_DATAW& d) { list(PathJoin(src, d.cFileName)); });
  }
  auto it = registry_.find(string(name));
  if (it == registry_.end()) return {};
  const std::pair<string, wstring>* best = nullptr;
  for (auto& x : it->second) {
    if (!version.empty() && x.first == version) return x.second;
    if (x.first.empty()) {
      auto p = Load(x.second);
      if (p && (version.empty() || p->version == version)) return x.second;
      continue;
    }
    if (version.empty() && Fits(want, x.first) && (!best || Version(best->first) < Version(x.first))) best = &x;
  }
  return best ? best->second : wstring();
}

// "git+https://github.com/a/b?branch=x#0123abc"
wstring Project::GitFolder(sv source, sv name) {
  const size_t hash = source.find('#');
  const string rev(hash == source.npos ? sv() : source.substr(hash + 1));
  sv url = source.substr(0, source.find_first_of("?#"));
  while (!url.empty() && url.back() == '/') url.remove_suffix(1);
  string repo(url.substr(url.find_last_of('/') + 1));
  if (repo.ends_with(".git")) repo.resize(repo.size() - 4);
  const wstring all = PathJoin(Home(L"CARGO_HOME", L".cargo"), L"git\\checkouts");
  wstring found;
  auto look = [&](auto&& self, const wstring& dir, int depth) -> void {
    if (!found.empty()) return;
    if (auto p = Load(dir); p && p->name == name) {
      found = dir;
      return;
    }
    if (depth == 3) return;
    std::vector<wstring> subs;
    ListDir(dir, [&](const WIN32_FIND_DATAW& d) {
      if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY && d.cFileName[0] != L'.' && subs.size() < 400) subs.push_back(PathJoin(dir, d.cFileName));
    });
    for (auto& s : subs) self(self, s, depth + 1);
  };
  ListDir(all, [&](const WIN32_FIND_DATAW& d) {
    const wstring n = d.cFileName;
    if (!found.empty() || !IStarts(n, Widen(repo) + L"-")) return;
    ListDir(PathJoin(all, n), [&](const WIN32_FIND_DATAW& r) {
      const string short1 = Narrow(r.cFileName);
      if (found.empty() && !rev.empty() && short1.size() > 5 && rev.starts_with(short1)) look(look, PathJoin(PathJoin(all, n), r.cFileName), 0);
    });
  });
  return found;
}

wstring Project::Folder(const Crate& from, const Dep& d) {
  if (!d.path.empty() && ExistsNow(PathJoin(d.path, L"Cargo.toml"))) return d.path;
  string version, source;
  if (from.lock && from.pkg) {
    const Lock::Pkg* p = from.lock->Find(from.pkg->name, from.pkg->version);
    if (!p) p = from.lock->Find(from.pkg->name, "");
    const Lock::Pkg* q = nullptr;
    if (p)
      for (auto& x : p->deps) {
        const size_t a = x.find(' ');
        if (sv(x).substr(0, a) != d.package) continue;
        const size_t b = a == x.npos ? a : x.find(' ', a + 1);
        const Lock::Pkg* r = from.lock->Find(d.package, a == x.npos ? sv() : sv(x).substr(a + 1, b == x.npos ? b : b - a - 1));
        if (r && (!q || Fits(d.version, r->version))) q = r;
      }
    if (!q && (q = from.lock->Find(d.package, "")) && !Fits(d.version, q->version)) {
      const Lock::Pkg* r = nullptr;
      for (auto& x : from.lock->pkgs)
        if (x.name == d.package && Fits(d.version, x.version)) r = &x;
      q = r;
    }
    if (q) version = q->version, source = q->source;
  }
  if (source.starts_with("git+"))
    if (const wstring g = GitFolder(source, d.package); !g.empty()) return g;
  if (const wstring r = Registry(d.package, version, d.version); !r.empty()) return r;
  if (!version.empty()) return Registry(d.package, "", d.version);  // (another version than the one used is better than none)
  return {};
}

uint32_t Project::Extern(uint32_t crate, sv name) {
  std::lock_guard l(mu_);
  if (crate >= crates_.size()) return kNone;
  const string key = std::to_string(crate) + "|" + string(name);
  if (auto it = externs_.find(key); it != externs_.end()) return it->second;
  const std::shared_ptr<const Crate> c = crates_[crate];
  uint32_t r = kNone;
  if (c->pkg) {
    if (!c->lib)
      if (const CrateTarget* lib = c->pkg->Lib(); lib && lib->name == name) r = CrateAt(lib->path);
    for (auto& d : c->pkg->deps) {
      if (r != kNone) break;
      if (d.name != name) {
        // (the library of a package can have another name than the package)
        if (d.package.find(name.substr(0, 3)) == string::npos && Under(d.package).find(name.substr(0, 3)) == string::npos) continue;
      }
      const wstring dir = Folder(*c, d);
      if (dir.empty()) continue;
      auto p = Load(dir);
      const CrateTarget* lib = p ? p->Lib() : nullptr;
      if (!lib) continue;
      if (d.name != name && (d.name != Under(d.package) || lib->name != name)) continue;
      const wstring sys = SysRoot();
      r = MakeCrate(lib->path, p, lib, PathUnder(dir, root_) ? LockFor(dir) : c->lock, !sys.empty() && PathUnder(dir, sys));
    }
  }
  if (r == kNone && (name == "std" || name == "core" || name == "alloc" || name == "proc_macro" || name == "test")) r = Std(name);
  return externs_[key] = r;
}

void Project::Externs(uint32_t crate, std::vector<std::pair<string, uint32_t>>& out) {
  std::lock_guard l(mu_);
  if (crate >= crates_.size()) return;
  std::vector<string> names{"std", "core", "alloc"};
  if (auto& p = crates_[crate]->pkg) {
    for (auto& d : p->deps) names.push_back(d.name);
    if (!crates_[crate]->lib)
      if (const CrateTarget* lib = p->Lib()) names.push_back(lib->name);
  }
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  for (auto& n : names)
    if (const uint32_t c = Extern(crate, n); c != kNone) out.push_back({n, c});
}

// ---------------------------------------------------------------- the toolchain
wstring Project::SysRoot() {
  if (sysKnown_) return sys_;
  sysKnown_ = true;
  // the toolchain's own library is open
  for (wstring d = root_; !d.empty();) {
    for (const wstring& l : {d, PathJoin(d, L"library")})
      if (ExistsNow(PathJoin(l, L"core\\src\\lib.rs")) && ExistsNow(PathJoin(l, L"std\\src\\lib.rs"))) return sys_ = l;
    const wstring up = PathParent(d);
    if (up == d) break;
    d = up;
  }
  const wstring home = Home(L"RUSTUP_HOME", L".rustup"), all = PathJoin(home, L"toolchains");
  string want;
  for (wstring d = root_; want.empty() && !d.empty();) {
    if (auto t = TomlAt(PathJoin(d, L"rust-toolchain.toml")))
      if (const Toml* c = t->At({"toolchain", "channel"})) want = c->s;
    if (want.empty()) {
      string raw;
      const wstring f = PathJoin(d, L"rust-toolchain");
      if (ExistsNow(f) && ReadAll(f, raw, 65536)) {
        const Toml t = Toml::Parse(raw);
        if (const Toml* c = t.At({"toolchain", "channel"})) want = c->s;
        else want = Narrow(Trim(Widen(raw)));
      }
    }
    const wstring up = PathParent(d);
    if (up == d) break;
    d = up;
  }
  string standard;
  if (auto t = TomlAt(PathJoin(home, L"settings.toml"))) standard = t->Str("default_toolchain");
  std::vector<string> names;
  ListDir(all, [&](const WIN32_FIND_DATAW& d) { names.push_back(Narrow(d.cFileName)); });
  auto take = [&](sv n) {
    if (n.empty() || !sys_.empty()) return;
    for (int exact = 1; exact >= 0; exact--)
      for (auto& x : names) {
        if (exact ? x != n : !x.starts_with(string(n) + "-")) continue;
        const wstring l = PathJoin(PathJoin(all, Widen(x)), L"lib\\rustlib\\src\\rust\\library");
        if (sys_.empty() && ExistsNow(PathJoin(l, L"core\\src\\lib.rs"))) sys_ = l;
      }
  };
  take(want), take(standard);
  for (auto& x : names) take(x);
  if (sys_.empty()) {  // (an installation without rustup, found by its compiler)
    wchar_t buf[1024];
    const DWORD n = SearchPathW(nullptr, L"rustc.exe", nullptr, 1024, buf, nullptr);
    if (n && n < 1024)
      if (const wstring l = PathJoin(PathParent(PathParent(wstring(buf, n))), L"lib\\rustlib\\src\\rust\\library"); ExistsNow(PathJoin(l, L"core\\src\\lib.rs"))) sys_ = l;
  }
  return sys_;
}

uint32_t Project::Std(sv name) {
  std::lock_guard l(mu_);
  const wstring sys = SysRoot();
  if (sys.empty()) return kNone;
  const wstring dir = PathJoin(sys, Widen(name));
  auto p = Load(dir);
  const CrateTarget* lib = p ? p->Lib() : nullptr;
  if (!lib) return kNone;
  return MakeCrate(lib->path, p, lib, LockFor(sys), true);
}

// ---------------------------------------------------------------- features
// For a package of the workspace: what its default features turn on is on, the others may be. For a dependency: what
// some package asks for is on, what nobody mentions is off.
const std::unordered_map<string, Tri>& Project::Features(const Crate& c) {
  auto [it, fresh] = features_.try_emplace(c.id);
  auto& on = it->second;
  if (!fresh || !c.pkg) return on;
  std::vector<std::pair<string, Tri>> todo;
  const bool own = PathUnder(c.pkg->dir, root_) || c.std;
  if (own) {
    for (auto& [n, v] : c.pkg->features) on[n] = Tri::Maybe;
    for (auto& d : c.pkg->deps)
      if (d.optional) on[d.package] = Tri::Maybe;
    todo.push_back({"default", Tri::Yes});
  } else if (c.lock) {
    const string& name = c.pkg->name;
    for (auto& p : c.lock->pkgs) {
      bool uses = false;
      for (auto& d : p.deps) uses |= d == name || (d.starts_with(name) && d[name.size()] == ' ' && sv(d).substr(name.size() + 1).starts_with(c.pkg->version));
      if (!uses) continue;
      wstring dir;
      if (!p.source.empty()) dir = Registry(p.name, p.version, "");
      std::vector<std::shared_ptr<const Package>> from;
      if (!dir.empty()) from.push_back(Load(dir));
      else
        for (auto& [d, q] : std::unordered_map<wstring, std::shared_ptr<const Package>>(packages_))
          if (q && q->name == p.name) from.push_back(q);
      for (auto& q : from) {
        if (!q) continue;
        for (auto& d : q->deps) {
          if (d.package != name) continue;
          if (d.defaults) todo.push_back({"default", Tri::Yes});
          for (auto& f : d.features) todo.push_back({f, Tri::Yes});
          for (auto& [k, v] : q->features)
            for (auto& f : v)
              for (sv sep : {"/", "?/"})
                if (f.starts_with(d.package + string(sep))) todo.push_back({f.substr(d.package.size() + sep.size()), Tri::Maybe});
        }
      }
    }
  } else {
    for (auto& [n, v] : c.pkg->features) on[n] = Tri::Maybe;
    todo.push_back({"default", Tri::Yes});
  }
  for (size_t i = 0; i < todo.size() && i < 100000; i++) {
    const auto [f, t] = todo[i];
    auto [x, first] = on.try_emplace(f, t);
    if (!first) {
      if (x->second >= t) continue;
      x->second = t;
    }
    for (auto& [k, v] : c.pkg->features)
      if (k == f)
        for (auto& g : v) {
          const sv n = sv(g).starts_with("dep:") ? sv(g).substr(4) : sv(g).substr(0, g.find_first_of("/?"));
          todo.push_back({string(n), t});
        }
  }
  return on;
}

Tri Project::Feature(uint32_t crate, sv name) {
  std::lock_guard l(mu_);
  if (crate >= crates_.size()) return Tri::Maybe;
  const Crate& c = *crates_[crate];
  if (!c.pkg) return Tri::Maybe;
  auto& on = Features(c);
  auto it = on.find(string(name));
  return it == on.end() ? Tri::No : it->second;
}

size_t Project::Bytes() {
  std::lock_guard l(mu_);
  size_t n = exists_.size() * 200 + crates_.size() * 400 + externs_.size() * 80;
  for (auto& [k, p] : packages_)
    if (p) n += 600 + p->deps.size() * 200 + p->targets.size() * 120 + p->features.size() * 80;
  for (auto& [k, t] : tomls_)
    if (t) n += 4000;
  for (auto& [k, l] : locks_)
    if (l) n += l->pkgs.size() * 220;
  for (auto& [k, r] : registry_) n += 150 + r.size() * 200;
  return n;
}

// ---------------------------------------------------------------- the ones that are kept
namespace {
std::mutex g_mu;
std::vector<std::shared_ptr<Project>> g_projects;
}  // namespace

std::shared_ptr<Project> Project::For(const wstring& root) {
  std::lock_guard l(g_mu);
  for (size_t i = 0; i < g_projects.size(); i++) {
    if (!IEq(g_projects[i]->root_, root)) continue;
    if (NowMs() - g_projects[i]->born_ > 60000) {
      g_projects.erase(g_projects.begin() + i);
      break;
    }
    return g_projects[i];
  }
  if (g_projects.size() >= 4) g_projects.erase(g_projects.begin());
  g_projects.push_back(std::make_shared<Project>(root));
  return g_projects.back();
}

void Project::Drop() {
  std::lock_guard l(g_mu);
  decltype(g_projects)().swap(g_projects);
}

}  // namespace lang::rust
