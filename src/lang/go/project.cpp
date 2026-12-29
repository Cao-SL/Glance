// See project.h.
#pragma optimize("s", on)
#include "project.h"

#include "../../textio.h"

namespace lang::go {
using sv = std::string_view;
namespace {

bool OneOf(sv word, sv list) {  // list: " a b c "
  if (word.empty()) return false;
  for (size_t i = list.find(word); i != sv::npos; i = list.find(word, i + 1))
    if (list[i - 1] == ' ' && list[i + word.size()] == ' ') return true;
  return false;
}
constexpr sv kOs = " aix android darwin dragonfly freebsd hurd illumos ios js linux nacl netbsd openbsd plan9 solaris wasip1 windows zos ";
constexpr sv kUnix = " aix android darwin dragonfly freebsd hurd illumos ios linux netbsd openbsd solaris ";
constexpr sv kArch =
    " 386 amd64 amd64p32 arm armbe arm64 arm64be loong64 mips mipsle mips64 mips64le mips64p32 mips64p32le ppc ppc64 ppc64le riscv riscv64 "
    "s390 s390x sparc sparc64 wasm ";

bool SetOs(const Context& c, sv tag) {
  return tag == c.os || (c.os == "android" && tag == "linux") || (c.os == "illumos" && tag == "solaris") || (c.os == "ios" && tag == "darwin");
}

// About the Go installation: its version (1.x), and the experiments that are on without being asked for, which
// internal/buildcfg/exp.go lists.
constexpr int kNewest = 27;  // when there is none
int g_version = kNewest;
string g_experiments;
wstring g_experimentsOf;
std::mutex g_expMu;
void LookAtRoot(const Context& c) {  // (g_expMu is held)
  if (g_experimentsOf != c.root || g_experiments.empty()) {
    g_experimentsOf = c.root, g_experiments = " ", g_version = kNewest;
    string text;
    if (!c.root.empty() && ReadAll(PathJoin(c.root, L"VERSION"), text, 1 << 16) && text.starts_with("go1.")) g_version = atoi(text.c_str() + 4);
    text.clear();
    if (!c.root.empty() && ReadAll(PathJoin(c.root, L"src\\internal\\buildcfg\\exp.go"), text, 1 << 20)) {
      size_t i = text.find("baseline := goexperiment.Flags{");
      const size_t end = i == string::npos ? 0 : text.find("\n\t}", i);
      if (i != string::npos && end != string::npos)
        while ((i = text.find('\n', i)) < end) {
          const sv line = sv(text).substr(i + 1, text.find('\n', i + 1) - i - 1);
          const size_t a = line.find_first_not_of(" \t"), colon = line.find(':');
          if (a != sv::npos && colon != sv::npos && colon > a && line.find("false") == sv::npos && line[a] != '/') {
            for (char ch : line.substr(a, colon - a)) g_experiments += ch >= 'A' && ch <= 'Z' ? (char)(ch + 32) : ch;
            g_experiments += ' ';
          }
          i++;
        }
    }
  }
}
bool Experiment(const Context& c, sv name) {
  std::lock_guard l(g_expMu);
  LookAtRoot(c);
  return OneOf(name, g_experiments);
}
int Version(const Context& c) {
  std::lock_guard l(g_expMu);
  LookAtRoot(c);
  return g_version;
}

bool Tag(const Context& c, sv t) {
  if (SetOs(c, t) || t == c.arch || t == "gc") return true;
  if (t == "unix") return OneOf(c.os, kUnix);
  if (t == "cgo") return c.cgo;
  if (t.starts_with("go1.")) return atoi(string(t.substr(4)).c_str()) <= (c.go ? c.go : Version(c));
  if (t.starts_with("goexperiment.")) return Experiment(c, t.substr(13));
  return !c.tag.empty() && t == c.tag;
}

struct Eval {  // || && ! ( ) tag
  const Context& c;
  sv s;
  size_t i = 0;
  int depth = 0;
  void Space() {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
  }
  bool Op(sv op) {
    Space();
    if (s.substr(i, 2) != op) return false;
    i += 2;
    return true;
  }
  bool Or() {
    bool v = And();
    while (Op("||")) v |= And();
    return v;
  }
  bool And() {
    bool v = Not();
    while (Op("&&")) v &= Not();
    return v;
  }
  bool Not() {
    Space();
    if (i >= s.size() || depth > 60) return false;
    if (s[i] == '!') {
      depth++, i++;
      const bool v = !Not();
      depth--;
      return v;
    }
    if (s[i] == '(') {
      depth++, i++;
      const bool v = Or();
      Space();
      if (i < s.size() && s[i] == ')') i++;
      depth--;
      return v;
    }
    const size_t a = i;
    while (i < s.size() && !strchr(" \t()!&|", s[i])) i++;
    if (i == a) return i = s.size(), false;
    return Tag(c, s.substr(a, i - a));
  }
};

// "# // +build a,!b c": the lines are and, the words or, the commas and
bool PlusBuild(const Context& c, sv text) {
  bool all = true;
  while (!text.empty()) {
    const size_t nl = text.find('\n');
    sv line = text.substr(0, nl);
    text = nl == sv::npos ? sv() : text.substr(nl + 1);
    size_t i = line.find("+build");
    if (i == sv::npos) continue;
    i += 6;
    bool any = false;
    while (i < line.size()) {
      while (i < line.size() && (unsigned char)line[i] <= ' ') i++;
      if (i >= line.size()) break;
      bool one = true;
      while (i < line.size() && (unsigned char)line[i] > ' ') {
        const bool no = line[i] == '!';
        const size_t a = i + no;
        i = a;
        while (i < line.size() && (unsigned char)line[i] > ' ' && line[i] != ',') i++;
        if (i == a && i < line.size() && line[i] != ',') i++;
        one &= Tag(c, line.substr(a, i - a)) != no;
        if (i < line.size() && line[i] == ',') i++;
      }
      any |= one;
    }
    all &= any;
  }
  return all;
}
}  // namespace

bool NameFits(const Context& c, std::wstring_view wide) {
  const string n = Narrow(wide.substr(0, wide.rfind(L'.')));
  sv name = n;
  const size_t first = name.find('_');
  if (first == sv::npos) return true;
  name.remove_prefix(first + 1);
  if (name.ends_with("_test")) name.remove_suffix(5);
  else if (name == "test") return true;
  const size_t cut = name.rfind('_');
  const sv last = cut == sv::npos ? name : name.substr(cut + 1);
  if (OneOf(last, kArch)) {
    if (last != c.arch) return false;
    if (cut == sv::npos) return true;
    const sv rest = name.substr(0, cut), os = rest.substr(rest.rfind('_') + 1);
    return !OneOf(os, kOs) || SetOs(c, os);
  }
  return !OneOf(last, kOs) || SetOs(c, last);
}

bool ConstraintFits(const Context& c, sv constraint) {
  if (constraint.empty()) return true;
  if (!constraint.starts_with("//go:build")) return PlusBuild(c, constraint);
  Eval e{c, constraint.substr(10)};
  return e.Or();
}

Context ContextFor(const wstring& name, sv constraint, const wstring& root) {
  Context base;
  base.root = root;
  auto fits = [&](const Context& c) { return NameFits(c, name) && ConstraintFits(c, constraint); };
  if (fits(base)) return base;
  Context c = base;
  c.cgo = true;
  if (fits(c)) return c;
  for (const char* os : {"windows", "linux", "darwin", "freebsd", "js", "wasip1", "android", "openbsd", "netbsd", "dragonfly", "solaris", "aix", "plan9", "illumos", "ios", "zos"})
    for (const char* arch : {"amd64", "arm64", "386", "arm", "wasm", "riscv64", "ppc64le", "ppc64", "loong64", "s390x", "mips64le", "mips64", "mipsle", "mips", "sparc64"})
      for (bool cgo : {false, true}) {
        c.os = os, c.arch = arch, c.cgo = cgo;
        if (fits(c)) return c;
      }
  // for a newer or an older version of Go
  c = base;
  for (c.go = 1; c.go <= 60; c.go++)
    if (fits(c)) return c;
  // it asks for a tag
  for (size_t i = 0; i < constraint.size();) {
    if (!isalpha((unsigned char)constraint[i])) {
      i++;
      continue;
    }
    size_t e = i;
    while (e < constraint.size() && (isalnum((unsigned char)constraint[e]) || constraint[e] == '_' || constraint[e] == '.' || constraint[e] == '-')) e++;
    c = base, c.tag = constraint.substr(i, e - i);
    if (c.tag != "go" && c.tag != "build" && fits(c)) return c.alone = c.tag == "ignore", c;
    c.os = "linux";
    if (c.tag != "go" && c.tag != "build" && fits(c)) return c;
    i = e;
  }
  base.alone = true;
  return base;
}

// ---------------------------------------------------------------- folders
namespace {
struct Dir {
  std::shared_ptr<const std::vector<Listed>> files;
  uint64_t at = 0;
};
std::mutex g_mu;
std::unordered_map<wstring, Dir> g_dirs;  // by lower-case path
struct Named {
  string name;
  uint64_t at = 0;
};
std::unordered_map<wstring, Named> g_names;

template <class M>
void Bound(M& m, size_t limit) {  // (nothing here is worth more than that)
  if (m.size() > limit) m.clear();
}

string ClauseOf(const wstring& path, bool& own) {
  string raw;
  {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    raw.resize(32768);
    DWORD n = 0;
    if (!ReadFile(f, raw.data(), (DWORD)raw.size(), &n, nullptr)) n = 0;
    CloseHandle(f);
    raw.resize(n);
  }
  own = false;
  for (size_t i = raw.starts_with("\xEF\xBB\xBF") ? 3 : 0; i < raw.size();) {
    if ((unsigned char)raw[i] <= ' ' || raw[i] == ';') {
      i++;
    } else if (raw.compare(i, 2, "//") == 0) {
      const size_t e = std::min(raw.find('\n', i), raw.size());
      if (raw.compare(i, 17, "//go:build ignore") == 0 || raw.compare(i, 16, "// +build ignore") == 0) own = true;
      i = e;
    } else if (raw.compare(i, 2, "/*") == 0) {
      const size_t e = raw.find("*/", i + 2);
      i = e == string::npos ? raw.size() : e + 2;
    } else {
      if (raw.compare(i, 7, "package") != 0) return {};
      i = raw.find_first_not_of(" \t\r\n", i + 7);
      if (i == string::npos) return {};
      size_t e = i;
      while (e < raw.size() && ((unsigned char)raw[e] >= 0x80 || isalnum((unsigned char)raw[e]) || raw[e] == '_')) e++;
      return raw.substr(i, e - i);
    }
  }
  return {};
}
}  // namespace

std::shared_ptr<const std::vector<Listed>> GoFiles(const wstring& dir, bool stable) {
  const wstring key = Lower(dir);
  const uint64_t now = GetTickCount64();
  {
    std::lock_guard l(g_mu);
    auto it = g_dirs.find(key);
    if (it != g_dirs.end() && now - it->second.at < (stable ? 60000u : 2000u)) return it->second.files;
  }
  auto v = std::make_shared<std::vector<Listed>>();
  WIN32_FIND_DATAW d;
  HANDLE h = FindFirstFileExW(PathJoin(dir, L"*.go").c_str(), FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      const size_t n = wcslen(d.cFileName);
      if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY || d.cFileName[0] == L'_' || d.cFileName[0] == L'.' || n < 4 || wcscmp(d.cFileName + n - 3, L".go")) continue;
      v->push_back({d.cFileName, (uint64_t)d.nFileSizeHigh << 32 | d.nFileSizeLow, (uint64_t)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime});
    } while (FindNextFileW(h, &d) && v->size() < 20000);
    FindClose(h);
  }
  std::sort(v->begin(), v->end(), [](auto& a, auto& b) { return a.name < b.name; });
  std::lock_guard l(g_mu);
  Bound(g_dirs, 600);
  g_dirs[key] = {v, now};
  return v;
}

string PackageName(const wstring& dir, bool stable) {
  const wstring key = Lower(dir);
  const uint64_t now = GetTickCount64();
  {
    std::lock_guard l(g_mu);
    auto it = g_names.find(key);
    if (it != g_names.end() && now - it->second.at < (stable ? 600000u : 5000u)) return it->second.name;
  }
  string name, second;
  int tries = 0;
  const auto listed = GoFiles(dir, stable);  // (held: another thread can drop the list from the cache meanwhile)
  for (auto& f : *listed) {
    if (f.name.ends_with(L"_test.go")) continue;
    if (++tries > 12) break;
    bool own = false;
    const string n = ClauseOf(PathJoin(dir, f.name), own);
    if (n.empty()) continue;
    if (own || n == "documentation") {
      if (second.empty()) second = n;
      continue;
    }
    name = n;
    break;
  }
  if (name.empty()) name = second;
  std::lock_guard l(g_mu);
  Bound(g_names, 4000);
  g_names[key] = {name, now};
  return name;
}

// ---------------------------------------------------------------- go.mod, go.work
struct ModFile {
  string module;
  int go = 16;  // the minor version; what no "go" line means
  struct Mod {
    string path, version;
  };
  std::vector<Mod> require;
  std::vector<std::pair<Mod, Mod>> replace;
  std::vector<string> use;
  string toolchain;
};

namespace {
ModFile ParseMod(sv text) {
  ModFile m;
  string block;
  while (!text.empty()) {
    const size_t nl = text.find('\n');
    sv line = text.substr(0, nl);
    text = nl == sv::npos ? sv() : text.substr(nl + 1);
    std::vector<string> w;
    for (size_t i = 0; i < line.size();) {
      const char c = line[i];
      if ((unsigned char)c <= ' ') {
        i++;
      } else if (line.substr(i, 2) == "//") {
        break;
      } else if (c == '"' || c == '`') {
        const size_t e = std::min(line.find(c, i + 1), line.size());
        w.emplace_back(line.substr(i + 1, e - i - 1)), i = e + 1;
      } else if (c == '(' || c == ')') {
        w.emplace_back(1, c), i++;
      } else {
        size_t e = i;
        while (e < line.size() && (unsigned char)line[e] > ' ' && line[e] != '(' && line[e] != ')' && line.substr(e, 2) != "//") e++;
        w.emplace_back(line.substr(i, e - i)), i = e;
      }
    }
    if (w.empty()) continue;
    if (w[0] == ")") {
      block.clear();
      continue;
    }
    if (w.size() >= 2 && w[1] == "(" && block.empty()) {
      block = w[0];
      continue;
    }
    if (!block.empty()) w.insert(w.begin(), block);
    if (w.size() < 2) continue;
    if (w[0] == "module") m.module = w[1];
    else if (w[0] == "go") m.go = w[1].starts_with("1.") ? atoi(w[1].c_str() + 2) : 16;
    else if (w[0] == "toolchain") m.toolchain = w[1];
    else if (w[0] == "require" && w.size() >= 3) m.require.push_back({w[1], w[2]});
    else if (w[0] == "use") m.use.push_back(w[1]);
    else if (w[0] == "replace") {
      const auto arrow = std::find(w.begin(), w.end(), "=>");
      const size_t a = arrow - w.begin();
      if (a >= 2 && a + 1 < w.size()) m.replace.push_back({{w[1], a > 2 ? w[2] : ""}, {w[a + 1], a + 2 < w.size() ? w[a + 2] : ""}});
    }
  }
  return m;
}

bool ReadMod(const wstring& path, ModFile& m) {
  string raw, text;
  if (!ReadAll(path, raw, 8 << 20)) return false;
  m = ParseMod(raw);
  return true;
}

// v1.2.3-pre: < 0, 0, > 0
int CompareVersions(sv a, sv b) {
  auto part = [](sv& s) {
    long long n = 0;
    size_t i = 0;
    while (i < s.size() && !isdigit((unsigned char)s[i]) && s[i] != '-' && s[i] != '+') i++;
    while (i < s.size() && isdigit((unsigned char)s[i])) n = std::min(n, 100000000000000000ll) * 10 + (s[i++] - '0');
    s.remove_prefix(i);
    return n;
  };
  for (int k = 0; k < 3; k++) {
    const long long x = part(a), y = part(b);
    if (x != y) return x < y ? -1 : 1;
  }
  a = a.substr(0, a.find('+')), b = b.substr(0, b.find('+'));
  if (a.empty() != b.empty()) return a.empty() ? 1 : -1;  // (a pre-release comes before the release)
  while (!a.empty() && !b.empty()) {
    a.remove_prefix(1), b.remove_prefix(1);
    const sv x = a.substr(0, a.find('.')), y = b.substr(0, b.find('.'));
    const bool nx = x.find_first_not_of("0123456789") == sv::npos, ny = y.find_first_not_of("0123456789") == sv::npos;
    if (x != y) {
      if (nx && ny) return x.size() != y.size() ? (x.size() < y.size() ? -1 : 1) : x < y ? -1 : 1;
      if (nx != ny) return nx ? -1 : 1;
      return x < y ? -1 : 1;
    }
    a.remove_prefix(x.size()), b.remove_prefix(y.size());
  }
  return a.empty() == b.empty() ? 0 : a.empty() ? -1 : 1;
}

wstring Escaped(sv path) {  // BurntSushi -> !burnt!sushi, with backslashes
  string s;
  for (char c : path) {
    if (c >= 'A' && c <= 'Z') s += '!', s += (char)(c + 32);
    else s += c == '/' ? '\\' : c;
  }
  return Widen(s);
}

wstring Env(const wchar_t* name) {
  wstring s(32767, 0);
  s.resize(GetEnvironmentVariableW(name, s.data(), (DWORD)s.size()));
  return s;
}

bool IsRoot(const wstring& dir) { return dir.size() > 2 && IsFile(PathJoin(dir, L"src\\builtin\\builtin.go")); }

struct Machine {
  wstring goroot, cache;
  std::vector<wstring> gopath;
};

Machine Search() {
  Machine m;
  // what "go env -w" wrote
  std::unordered_map<string, wstring> set;
  wstring file = Env(L"GOENV");
  if (file.empty()) file = PathJoin(Env(L"AppData"), L"go\\env");
  string text;
  if (file != L"off" && ReadAll(file, text, 1 << 20))
    for (sv rest = text; !rest.empty();) {
      const size_t nl = rest.find('\n');
      sv line = rest.substr(0, nl);
      rest = nl == sv::npos ? sv() : rest.substr(nl + 1);
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
      if (const size_t eq = line.find('='); eq != sv::npos) set[string(line.substr(0, eq))] = Widen(line.substr(eq + 1));
    }
  auto get = [&](const wchar_t* name) {
    const wstring e = Env(name);
    return e.empty() ? set[Narrow(name)] : e;
  };
  const wstring home = Env(L"USERPROFILE");
  auto root = [&](const wstring& dir) {
    if (m.goroot.empty() && !dir.empty() && IsRoot(dir)) m.goroot = NormPath(dir);
  };
  root(get(L"GOROOT"));
  for (const wstring path = Env(L"PATH"); m.goroot.empty();) {
    for (size_t i = 0; i < path.size() && m.goroot.empty();) {
      const size_t e = std::min(path.find(L';', i), path.size());
      wstring d = path.substr(i, e - i);
      i = e + 1;
      if (d.size() > 2 && d.front() == L'"') d = d.substr(1, d.size() - 2);
      if (d.size() < 3 || IsNetworkPath(d) || !IsFile(PathJoin(d, L"go.exe"))) continue;
      root(PathParent(NormPath(d)));
      if (m.goroot.empty()) root(PathJoin(PathParent(PathParent(NormPath(d))), L"apps\\go\\current"));  // (scoop's shims)
    }
    break;
  }
  const wstring programs = Env(L"ProgramFiles"), system = Env(L"SystemDrive");
  for (const wstring& d : {PathJoin(programs, L"Go"), system + L"\\Go", PathJoin(Env(L"LOCALAPPDATA"), L"Programs\\Go"), PathJoin(home, L"scoop\\apps\\go\\current"),
                           PathJoin(home, L"go\\current")})
    root(d);
  if (m.goroot.empty())  // golang.org/dl keeps versions here
    for (const wstring& in : {PathJoin(home, L"sdk")}) {
      WIN32_FIND_DATAW f;
      string best;
      HANDLE h = FindFirstFileW(PathJoin(in, L"go1*").c_str(), &f);
      if (h == INVALID_HANDLE_VALUE) continue;
      do {
        const string n = Narrow(f.cFileName);
        if (IsRoot(PathJoin(in, f.cFileName)) && (best.empty() || CompareVersions(n.substr(2), best.substr(2)) > 0)) best = n;
      } while (FindNextFileW(h, &f));
      FindClose(h);
      if (!best.empty()) root(PathJoin(in, Widen(best)));
    }
  wstring gopath = get(L"GOPATH");
  if (gopath.empty()) gopath = PathJoin(home, L"go");
  for (size_t i = 0; i < gopath.size();) {
    const size_t e = std::min(gopath.find(L';', i), gopath.size());
    if (e > i) m.gopath.push_back(NormPath(gopath.substr(i, e - i)));
    i = e + 1;
  }
  m.cache = get(L"GOMODCACHE");
  if (m.cache.empty() && !m.gopath.empty()) m.cache = PathJoin(m.gopath[0], L"pkg\\mod");
  m.cache = NormPath(m.cache);
  return m;
}
}  // namespace

// ---------------------------------------------------------------- builds
struct Builds {
  std::mutex mu;
  std::shared_ptr<const Machine> machine;
  uint64_t machineAt = 0;
  struct Entry {
    std::shared_ptr<const Build> build;
    uint64_t at = 0;
  };
  std::unordered_map<wstring, Entry> byDir, byFile;  // folder of a file / go.mod or go.work, lower case

  static uint64_t Stamp(const wstring& f) { return FileTime(f) ^ FileSize(f) << 40; }

  // The build list of the modules at `mods`.
  static std::shared_ptr<Build> Make(const Machine& m, const std::vector<wstring>& mods, const wstring& work) {
    auto b = std::make_shared<Build>();
    b->goroot = m.goroot, b->gopath_ = m.gopath, b->cache_ = m.cache;
    std::vector<ModFile> files;
    std::vector<std::pair<ModFile::Mod, Build::Root>> replaced;
    auto replaces = [&](const ModFile& f, const wstring& dir) {
      for (auto& [from, to] : f.replace) {
        Build::Root r{from.path, {}, to.version};
        const bool local = to.path.starts_with("./") || to.path.starts_with("../") || to.path.starts_with(".\\") || to.path.starts_with("..\\") || to.path == "." ||
                           to.path == ".." || (to.path.size() > 1 && to.path[1] == ':') || to.path.starts_with("/");
        if (local) {
          wstring p = Widen(to.path);
          std::replace(p.begin(), p.end(), L'/', L'\\');
          r.dir = p.size() > 1 && p[1] == L':' ? NormPath(p) : FullPath(PathJoin(dir, p)), r.version.clear();
        } else {
          r.dir = PathJoin(m.cache, Escaped(to.path) + L"@" + Escaped(to.version));
        }
        replaced.push_back({from, std::move(r)});
      }
    };
    string toolchain;
    if (!work.empty()) {
      ModFile w;
      b->stamps_.push_back({work, Stamp(work)});
      if (ReadMod(work, w)) replaces(w, PathParent(work)), toolchain = w.toolchain;
    }
    int oldest = 1000;
    for (const wstring& path : mods) {
      ModFile f;
      b->stamps_.push_back({path, Stamp(path)});
      if (!ReadMod(path, f)) continue;
      b->mains_.push_back({f.module, PathParent(path), {}});
      replaces(f, PathParent(path));
      oldest = std::min(oldest, f.go);
      if (toolchain.empty()) toolchain = f.toolchain;
      files.push_back(std::move(f));
    }
    const wstring vendor = PathJoin(PathParent(work.empty() ? mods.empty() ? wstring() : mods[0] : work), L"vendor");
    if (IsFile(PathJoin(vendor, L"modules.txt"))) b->vendor_ = vendor;

    std::unordered_map<string, string> versions;  // module -> the highest that is asked for
    std::vector<ModFile::Mod> todo;
    auto want = [&](const ModFile::Mod& r) {
      auto [it, fresh] = versions.try_emplace(r.path, r.version);
      if (!fresh && CompareVersions(it->second, r.version) >= 0) return;
      it->second = r.version;
      todo.push_back(r);
    };
    auto place = [&](const string& path, const string& version) {
      for (auto& [from, to] : replaced)
        if (from.path == path && (from.version.empty() || from.version == version)) return to;
      return Build::Root{path, PathJoin(m.cache, Escaped(path) + L"@" + Escaped(version)), version};
    };
    for (auto& f : files)
      for (auto& r : f.require) want(r);
    // Since 1.17 a go.mod names every module that is needed; before, only the direct ones: then their own say the rest.
    if (oldest < 17)
      for (size_t i = 0; i < todo.size() && i < 4000; i++) {
        const ModFile::Mod r = todo[i];
        if (versions[r.path] != r.version) continue;
        const Build::Root at = place(r.path, r.version);
        ModFile f;
        const wstring kept = PathJoin(m.cache, L"cache\\download\\" + Escaped(r.path) + L"\\@v\\" + Escaped(r.version) + L".mod");
        if ((!at.version.empty() && at.path == r.path && ReadMod(kept, f)) || ReadMod(PathJoin(at.dir, L"go.mod"), f))
          for (auto& x : f.require) want(x);
      }
    for (auto& [path, version] : versions) b->deps_.push_back(place(path, version));
    for (auto& [from, to] : replaced)  // (one that nobody asks for by version)
      if (!versions.count(from.path)) b->deps_.push_back(to);
    std::sort(b->deps_.begin(), b->deps_.end(), [](auto& x, auto& y) { return x.path < y.path; });
    std::sort(b->mains_.begin(), b->mains_.end(), [](auto& x, auto& y) { return x.path.size() > y.path.size(); });
    if (b->goroot.empty() && toolchain.starts_with("go")) {  // a toolchain that was downloaded as a module
      const wstring d = PathJoin(m.cache, L"golang.org\\toolchain@v0.0.1-" + Widen(toolchain) + L".windows-amd64");
      if (IsRoot(d)) b->goroot = d;
    }
    return b;
  }

  std::shared_ptr<const Machine> TheMachine() {
    const uint64_t now = GetTickCount64();
    if (!machine || now - machineAt > 60000) machine = std::make_shared<Machine>(Search()), machineAt = now;
    return machine;
  }

  std::shared_ptr<const Build> Get(const wstring& file, const std::function<std::shared_ptr<Build>()>& make) {
    Entry& e = byFile[Lower(file)];
    if (e.build && std::all_of(e.build->stamps_.begin(), e.build->stamps_.end(), [](auto& s) { return Stamp(s.first) == s.second; })) return e.build;
    e.build = make();
    return e.build;
  }

  std::shared_ptr<const Build> Find(const wstring& dir, const wstring& root) {
    const uint64_t now = GetTickCount64();
    Bound(byDir, 2000), Bound(byFile, 40);
    const wstring key = Lower(dir) + L"|" + Lower(root);
    if (auto it = byDir.find(key); it != byDir.end() && now - it->second.at < 3000) return it->second.build;
    auto m = TheMachine();
    std::shared_ptr<const Build> b;
    // inside a GOROOT?
    wstring mod, work;
    for (wstring d = dir; !d.empty(); d = PathParent(d)) {
      if (mod.empty() && IsFile(PathJoin(d, L"go.mod"))) mod = PathJoin(d, L"go.mod");
      if (work.empty() && IsFile(PathJoin(d, L"go.work"))) work = PathJoin(d, L"go.work");
      if (IEq(PathName(d), L"src") && IsRoot(PathParent(d))) {
        const wstring r = PathParent(d);
        // (a module in there, testdata mostly, is not a part of it)
        if (!mod.empty() && !IEq(PathParent(mod), d) && !IEq(PathParent(mod), PathJoin(d, L"cmd"))) break;
        b = Get(r, [&] {
          auto n = std::make_shared<Build>();
          n->goroot = r, n->std = true;
          return n;
        });
        break;
      }
      if (PathParent(d) == d) break;
    }
    if (!b && !m->cache.empty() && PathUnder(dir, m->cache) && !root.empty() && !PathUnder(root, m->cache)) {
      // a library: the module that is worked on says which versions there are
      if (auto r = Find(root, {}); r && !r->std && !r->mains_.empty()) b = r;
      work.clear();
    }
    if (!b && Env(L"GOWORK") != L"off" && !work.empty()) {
      ModFile w;
      std::vector<wstring> mods;
      bool in = mod.empty();
      if (ReadMod(work, w))
        for (auto& u : w.use) {
          wstring p = Widen(u);
          std::replace(p.begin(), p.end(), L'/', L'\\');
          mods.push_back(PathJoin(p.size() > 1 && p[1] == L':' ? NormPath(p) : FullPath(PathJoin(PathParent(work), p)), L"go.mod"));
          in |= IEq(mods.back(), mod);
        }
      if (in && !mods.empty()) b = Get(work, [&] { return Make(*m, mods, work); });
    }
    if (!b && !mod.empty()) b = Get(mod, [&] { return Make(*m, {mod}, {}); });
    if (!b) b = Get(L"|", [&] { return Make(*m, {}, {}); });
    byDir[key] = {b, now};
    return b;
  }
};

namespace {
Builds& All() {
  static Builds b;
  return b;
}
bool HasGo(const wstring& dir) { return IsDir(dir) && !GoFiles(dir, true)->empty(); }
wstring Sub(const wstring& dir, sv path) {
  if (path.empty()) return dir;
  wstring w = Widen(path);
  std::replace(w.begin(), w.end(), L'/', L'\\');
  return PathJoin(dir, w);
}
// The part of `import` behind the module path; false: not in it.
bool In(sv import, sv module, sv& rest) {
  if (module.empty() || !import.starts_with(module) || (import.size() > module.size() && import[module.size()] != '/')) return false;
  rest = import.size() > module.size() ? import.substr(module.size() + 1) : sv();
  return true;
}
}  // namespace

std::shared_ptr<const Build> BuildFor(const wstring& dir, const wstring& root) {
  Builds& b = All();
  std::lock_guard l(b.mu);
  return b.Find(dir, root);
}

wstring Build::Resolve(sv import, const wstring& dir) const {
  string key(import);
  if (import.starts_with(".") || std) key += "|" + Narrow(dir);
  const uint64_t now = GetTickCount64();
  {
    std::lock_guard l(mu_);
    auto it = seen_.find(key);
    if (it != seen_.end() && now - it->second.at < (it->second.dir.empty() ? 5000u : 60000u)) return it->second.dir;
  }
  wstring r = Look(import, dir);
  std::lock_guard l(mu_);
  Bound(seen_, 3000);
  seen_[key] = {r, now};
  return r;
}

wstring Build::Look(sv import, const wstring& dir) const {
  if (import.empty() || import == "C" || import.find_first_of(":*?\"<>|\\") != sv::npos) return {};
  if (import.starts_with("./") || import.starts_with("../")) {
    const wstring d = FullPath(Sub(dir, import));
    return HasGo(d) ? d : wstring();
  }
  const wstring src = goroot.empty() ? wstring() : PathJoin(goroot, L"src");
  auto standard = [&]() -> wstring {
    if (src.empty()) return {};
    if (std) {  // the libraries it carries
      if (PathUnder(dir, PathJoin(src, L"cmd")))
        if (const wstring d = Sub(PathJoin(src, L"cmd\\vendor"), import); HasGo(d)) return d;
      if (const wstring d = Sub(PathJoin(src, L"vendor"), import); HasGo(d)) return d;
    }
    const wstring d = Sub(src, import);
    return HasGo(d) ? d : wstring();
  };
  if (std) return standard();
  sv rest;
  for (auto& m : mains_)
    if (In(import, m.path, rest))
      if (const wstring d = Sub(m.dir, rest); HasGo(d)) return d;
  if (import.substr(0, import.find('/')).find('.') == sv::npos)
    if (const wstring d = standard(); !d.empty()) return d;
  if (!vendor_.empty())
    if (const wstring d = Sub(vendor_, import); HasGo(d)) return d;
  // the module with the longest path that has the package
  std::vector<const Root*> in;
  for (auto& m : deps_)
    if (In(import, m.path, rest)) in.push_back(&m);
  std::sort(in.begin(), in.end(), [](auto* a, auto* b) { return a->path.size() > b->path.size(); });
  for (auto* m : in) {
    In(import, m->path, rest);
    if (const wstring d = Sub(m->dir, rest); HasGo(d)) return d;
  }
  // without modules: vendor folders on the way up, then GOPATH
  if (mains_.empty())
    for (wstring d = dir; !d.empty(); d = PathParent(d)) {
      if (const wstring v = Sub(PathJoin(d, L"vendor"), import); HasGo(v)) return v;
      if (IEq(PathName(d), L"src"))
        if (const wstring v = Sub(d, import); HasGo(v)) return v;
      if (PathParent(d) == d) break;
    }
  for (auto& g : gopath_)
    if (mains_.empty())
      if (const wstring d = Sub(PathJoin(g, L"src"), import); HasGo(d)) return d;
  // a module nobody asks for (a go.mod that was not brought up to date, none at all): the newest there is
  if (!cache_.empty() && in.empty() && import.substr(0, import.find('/')).find('.') != sv::npos)
    for (sv module = import; module.find('/') != sv::npos; module = module.substr(0, module.rfind('/'))) {
      const wstring at = PathJoin(cache_, Escaped(module));
      WIN32_FIND_DATAW f;
      HANDLE h = FindFirstFileW((at + L"@*").c_str(), &f);
      if (h == INVALID_HANDLE_VALUE) continue;
      string best;
      do {
        const string n = Narrow(f.cFileName), v = n.substr(n.rfind('@') + 1);
        if (best.empty() || CompareVersions(v, best) > 0) best = v;
      } while (FindNextFileW(h, &f));
      FindClose(h);
      In(import, module, rest);
      if (const wstring d = Sub(at + L"@" + Widen(best), rest); HasGo(d)) return d;
    }
  return {};
}

string Build::PathOf(const wstring& dir) const {
  auto path = [&](const wstring& root, const string& module) {
    string r = IEq(dir, root) ? string() : Narrow(PathRel(dir, root));
    std::replace(r.begin(), r.end(), '\\', '/');
    return module.empty() ? r : r.empty() ? module : module + "/" + r;
  };
  for (auto& m : mains_)
    if (PathUnder(dir, m.dir)) return path(m.dir, m.path);
  if (!goroot.empty()) {
    const wstring src = PathJoin(goroot, L"src");
    for (const wchar_t* v : {L"cmd\\vendor", L"vendor", L""})
      if (const wstring d = *v ? PathJoin(src, v) : src; PathUnder(dir, d)) return path(d, {});
  }
  if (!vendor_.empty() && PathUnder(dir, vendor_)) return path(vendor_, {});
  for (auto& m : deps_)
    if (PathUnder(dir, m.dir)) return path(m.dir, m.path);
  return {};
}

void DropProjects() {
  {
    Builds& b = All();
    std::lock_guard l(b.mu);
    b.machine = nullptr;
    std::unordered_map<wstring, Builds::Entry>().swap(b.byDir);
    std::unordered_map<wstring, Builds::Entry>().swap(b.byFile);
  }
  std::lock_guard l(g_mu);
  std::unordered_map<wstring, Dir>().swap(g_dirs);
  std::unordered_map<wstring, Named>().swap(g_names);
}

}  // namespace lang::go
