// See project.h. The build files are read tolerantly and only as far as they say something literally: Maven's pom.xml with
// its parents, properties and managed versions; Gradle scripts for the coordinates written in them, version catalogs and
// gradle.properties. The dependencies of dependencies come from the .pom files beside the jars.
#pragma optimize("s", on)
#include "project.h"

namespace lang::java {
namespace {

struct FileList {  // what was read, to see whether it changed
  std::vector<std::pair<wstring, FileStamp>> files;
  void Add(const wstring& p) { files.push_back({p, StampOf(p)}); }
  bool Same() const {
    return std::all_of(files.begin(), files.end(), [](auto& f) { return StampOf(f.first) == f.second; });
  }
};

std::mutex g_placesMu;
wstring g_home;
std::vector<wstring> g_jdks;
bool g_test = false;

wstring Env(const wchar_t* name) {
  wchar_t buf[2048];
  const DWORD n = GetEnvironmentVariableW(name, buf, 2048);
  return n && n < 2048 ? wstring(buf, n) : wstring();
}
wstring UserHome() {
  {
    std::lock_guard l(g_placesMu);
    if (g_test) return g_home;
  }
  return Env(L"USERPROFILE");
}

std::vector<wstring> Children(const wstring& dir, bool dirs, const wchar_t* pattern = L"*") {
  std::vector<wstring> out;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW((dir + L"\\" + pattern).c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
  if (h == INVALID_HANDLE_VALUE) return out;
  do {
    const wstring n = fd.cFileName;
    if (n != L"." && n != L".." && ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == dirs) out.push_back(n);
  } while (out.size() < 5000 && FindNextFileW(h, &fd));
  FindClose(h);
  std::sort(out.begin(), out.end());
  return out;
}

string TrimA(sv s) {
  while (!s.empty() && isspace((unsigned char)s.front())) s.remove_prefix(1);
  while (!s.empty() && isspace((unsigned char)s.back())) s.remove_suffix(1);
  return string(s);
}
wstring Slashes(string s) {
  std::replace(s.begin(), s.end(), '/', '\\');
  return Widen(s);
}

// ---------------------------------------------------------------- XML
struct Node {
  string name, text;
  std::vector<uint32_t> kids;
};
struct Xml {
  std::vector<Node> n;  // n[0] holds the root element
  const Node& operator[](uint32_t i) const { return n[i]; }
  uint32_t Kid(uint32_t of, const char* name) const {  // 0: there is none
    for (uint32_t k : n[of].kids)
      if (n[k].name == name) return k;
    return 0;
  }
  uint32_t Path(uint32_t of, std::initializer_list<const char*> names) const {
    for (const char* s : names)
      if (!(of = Kid(of, s))) return 0;
    return of;
  }
  string Text(uint32_t of, const char* name) const {
    const uint32_t k = Kid(of, name);
    return k ? n[k].text : string();
  }
  std::unordered_map<string, string> attrs;  // "3:path" (only for what asks for them)

  explicit Xml(sv s) {
    n.emplace_back();
    std::vector<uint32_t> open{0};
    for (size_t i = 0; i < s.size() && n.size() < 200000;) {
      if (s[i] != '<') {
        const size_t z = std::min(s.find('<', i), s.size());
        if (n[open.back()].text.empty()) n[open.back()].text = Unescape(TrimA(s.substr(i, z - i)));
        i = z;
        continue;
      }
      if (s.substr(i, 4) == "<!--") {
        const size_t z = s.find("-->", i);
        i = z == sv::npos ? s.size() : z + 3;
        continue;
      }
      const size_t z = s.find('>', i);
      if (z == sv::npos) break;
      const sv tag = s.substr(i + 1, z - i - 1);
      i = z + 1;
      if (tag.empty() || tag[0] == '?' || tag[0] == '!') continue;
      if (tag[0] == '/') {
        if (open.size() > 1) open.pop_back();
        continue;
      }
      size_t k = 0;
      while (k < tag.size() && !isspace((unsigned char)tag[k]) && tag[k] != '/') k++;
      const uint32_t id = (uint32_t)n.size();
      n.emplace_back();
      n[id].name = tag.substr(0, k);
      n[open.back()].kids.push_back(id);
      for (size_t a = k; (a = tag.find('=', a)) != sv::npos;) {
        size_t b = a;
        while (b > k && !isspace((unsigned char)tag[b - 1])) b--;
        const size_t q = tag.find_first_of("\"'", a);
        if (q == sv::npos) break;
        const size_t e = tag.find(tag[q], q + 1);
        if (e == sv::npos) break;
        attrs[std::to_string(id) + ":" + string(tag.substr(b, a - b))] = Unescape(string(tag.substr(q + 1, e - q - 1)));
        a = e + 1;
      }
      if (tag.back() != '/' && open.size() < 200) open.push_back(id);
    }
  }
  static string Unescape(string s) {
    if (s.find('&') == string::npos) return s;
    static constexpr std::pair<const char*, char> k[] = {{"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}, {"&amp;", '&'}};
    for (auto& [from, to] : k)
      for (size_t i = 0; (i = s.find(from, i)) != string::npos; i++) s.replace(i, strlen(from), 1, to);
    return s;
  }
};

// ---------------------------------------------------------------- repositories
struct Coord {
  string g, a, v, classifier;
  string Key() const { return g + ":" + a + (classifier.empty() ? "" : ":" + classifier); }
};

int CompareVersions(sv a, sv b) {  // numbers as numbers; "1.0-rc1" before "1.0"
  auto part = [](sv& s) {
    size_t k = 0;
    const bool num = !s.empty() && isdigit((unsigned char)s[0]);
    while (k < s.size() && isalnum((unsigned char)s[k]) && (isdigit((unsigned char)s[k]) != 0) == num) k++;
    sv r = s.substr(0, k);
    s.remove_prefix(k);
    while (!s.empty() && !isalnum((unsigned char)s[0])) s.remove_prefix(1);
    return r;
  };
  while (!a.empty() || !b.empty()) {
    if (a.empty()) return isdigit((unsigned char)b[0]) ? -1 : 1;
    if (b.empty()) return isdigit((unsigned char)a[0]) ? 1 : -1;
    sv x = part(a), y = part(b);
    if (x.empty() || y.empty()) return 0;
    const bool nx = isdigit((unsigned char)x[0]) != 0, ny = isdigit((unsigned char)y[0]) != 0;
    if (nx != ny) return nx ? 1 : -1;
    if (nx) {
      while (x.size() > 1 && x[0] == '0') x.remove_prefix(1);
      while (y.size() > 1 && y[0] == '0') y.remove_prefix(1);
      if (x.size() != y.size()) return x.size() < y.size() ? -1 : 1;
    }
    if (const int c = x.compare(y)) return c < 0 ? -1 : 1;
  }
  return 0;
}

bool Plain(sv s) {  // can be a part of a path
  return !s.empty() && s.find_first_of("\\/:*?\"<>|$[](), \t\r\n") == sv::npos && s.find("..") == sv::npos;
}

struct Repos {
  wstring m2, gradle;  // empty: not there
  Repos() {
    const wstring home = UserHome();
    if (home.empty()) return;
    m2 = PathJoin(home, L".m2\\repository");
    string t;
    if (ReadWhole(PathJoin(home, L".m2\\settings.xml"), t, 1 << 20)) {
      Xml x(t);
      const string p = x.n.size() > 1 ? x.Text(x[0].kids.empty() ? 0 : x[0].kids[0], "localRepository") : string();
      if (!p.empty() && p.find("${") == string::npos) m2 = NormPath(Slashes(p));
    }
    if (!IsDir(m2)) m2.clear();
    wstring g = g_test ? wstring() : Env(L"GRADLE_USER_HOME");
    if (g.empty()) g = PathJoin(home, L".gradle");
    gradle = PathJoin(g, L"caches\\modules-2\\files-2.1");
    if (!IsDir(gradle)) gradle.clear();
  }
  bool Any() const { return !m2.empty() || !gradle.empty(); }
  static wstring M2Dir(const wstring& m2, const Coord& c) {
    string g = c.g;
    std::replace(g.begin(), g.end(), '.', '\\');
    return m2 + L"\\" + Widen(g) + L"\\" + Widen(c.a) + L"\\" + Widen(c.v);
  }
  // the file "<a>-<v><tail>" of the artifact
  wstring File(const Coord& c, const string& tail) const {
    if (!Plain(c.g) || !Plain(c.a) || !Plain(c.v)) return {};
    const wstring name = Widen(c.a + "-" + c.v + tail);
    if (!m2.empty())
      if (const wstring p = M2Dir(m2, c) + L"\\" + name; IsFile(p)) return p;
    if (!gradle.empty()) {
      const wstring dir = gradle + L"\\" + Widen(c.g) + L"\\" + Widen(c.a) + L"\\" + Widen(c.v);
      for (auto& h : Children(dir, true))
        if (const wstring p = dir + L"\\" + h + L"\\" + name; IsFile(p)) return p;
    }
    return {};
  }
  // the newest version that is there
  string Newest(const Coord& c) const {
    string best;
    if (!Plain(c.g) || !Plain(c.a)) return best;
    auto look = [&](const wstring& dir) {
      for (auto& v : Children(dir, true)) {
        const string s = Narrow(v);
        if (!s.empty() && isdigit((unsigned char)s[0]) && (best.empty() || CompareVersions(best, s) < 0)) best = s;
      }
    };
    if (!m2.empty()) look(PathParent(M2Dir(m2, {c.g, c.a, "x"})));
    if (!gradle.empty()) look(gradle + L"\\" + Widen(c.g) + L"\\" + Widen(c.a));
    return best;
  }
};

// ---------------------------------------------------------------- Maven
struct Dep {
  Coord c;
  string scope, type;
  bool optional = false;
  std::vector<string> exclude;  // "g:a", may have *
};

struct Pom {
  wstring path;
  Coord self, parent;
  string parentPath = "../pom.xml";
  bool hasParent = false;
  std::unordered_map<string, string> props;
  std::vector<Dep> deps, managed;
  std::vector<string> modules;
  string packaging, release;
};

struct Poms {
  const Repos& repos;
  FileList* seen;  // the files of the workspace that were read
  std::unordered_map<wstring, std::shared_ptr<const Pom>> byPath;
  std::unordered_map<string, std::vector<std::shared_ptr<const Pom>>> chains;

  std::shared_ptr<const Pom> Load(const wstring& path, bool own) {
    auto [it, fresh] = byPath.emplace(Lower(path), nullptr);
    if (!fresh) return it->second;
    if (byPath.size() > 5000) return nullptr;
    if (own && seen) seen->Add(path);
    string t;
    if (!ReadWhole(path, t, 8 << 20)) return nullptr;
    const Xml x(t);
    uint32_t p = 0;
    for (uint32_t k : x[0].kids)
      if (x[k].name == "project") p = k;
    if (!p) return nullptr;
    auto pom = std::make_shared<Pom>();
    pom->path = path;
    if (const uint32_t q = x.Kid(p, "parent")) {
      pom->hasParent = true;
      pom->parent = {x.Text(q, "groupId"), x.Text(q, "artifactId"), x.Text(q, "version"), {}};
      if (const uint32_t r = x.Kid(q, "relativePath")) pom->parentPath = x[r].text;
    }
    pom->self = {x.Text(p, "groupId"), x.Text(p, "artifactId"), x.Text(p, "version"), {}};
    if (pom->self.g.empty()) pom->self.g = pom->parent.g;
    if (pom->self.v.empty()) pom->self.v = pom->parent.v;
    pom->packaging = x.Text(p, "packaging");
    if (const uint32_t q = x.Kid(p, "properties"))
      for (uint32_t k : x[q].kids) pom->props[x[k].name] = x[k].text;
    auto deps = [&](uint32_t of, std::vector<Dep>& out) {
      if (!of) return;
      for (uint32_t k : x[of].kids) {
        if (x[k].name != "dependency") continue;
        Dep d;
        d.c = {x.Text(k, "groupId"), x.Text(k, "artifactId"), x.Text(k, "version"), x.Text(k, "classifier")};
        d.scope = x.Text(k, "scope"), d.type = x.Text(k, "type"), d.optional = x.Text(k, "optional") == "true";
        if (const uint32_t e = x.Kid(k, "exclusions"))
          for (uint32_t m : x[e].kids) d.exclude.push_back(x.Text(m, "groupId") + ":" + x.Text(m, "artifactId"));
        out.push_back(std::move(d));
      }
    };
    deps(x.Kid(p, "dependencies"), pom->deps);
    deps(x.Path(p, {"dependencyManagement", "dependencies"}), pom->managed);
    if (own) {
      if (const uint32_t q = x.Kid(p, "modules"))
        for (uint32_t k : x[q].kids) pom->modules.push_back(x[k].text);
      if (const uint32_t q = x.Kid(p, "profiles"))
        for (uint32_t k : x[q].kids)
          if (const uint32_t m = x.Kid(k, "modules"))
            for (uint32_t e : x[m].kids) pom->modules.push_back(x[e].text);
      for (const char* part : {"plugins", "pluginManagement"}) {
        uint32_t q = x.Path(p, {"build", part});
        if (q && !strcmp(part, "pluginManagement")) q = x.Kid(q, "plugins");
        if (!q) continue;
        for (uint32_t k : x[q].kids) {
          if (x.Text(k, "artifactId") != "maven-compiler-plugin") continue;
          const uint32_t c = x.Kid(k, "configuration");
          for (const char* w : {"release", "source"})
            if (c && pom->release.empty()) pom->release = x.Text(c, w);
        }
      }
    }
    return byPath[Lower(path)] = pom;
  }

  // The pom and its parents, nearest first.
  const std::vector<std::shared_ptr<const Pom>>& Chain(const std::shared_ptr<const Pom>& p, bool own) {
    const string key = Narrow(p->path);
    if (auto it = chains.find(key); it != chains.end()) return it->second;
    std::vector<std::shared_ptr<const Pom>> c{p};
    for (auto at = p; at->hasParent && c.size() < 20;) {
      std::shared_ptr<const Pom> up;
      if (own && !at->parentPath.empty()) {
        wstring f = NormPath(PathJoin(PathParent(at->path), Slashes(at->parentPath)));
        if (PathExt(f) != L"xml") f = PathJoin(f, L"pom.xml");
        up = Load(f, true);
        if (up && up->self.a != at->parent.a) up = nullptr;
      }
      if (!up) {
        Coord pc = at->parent;
        pc.v = Expand(pc.v, c);
        if (const wstring f = repos.File(pc, ".pom"); !f.empty()) up = Load(f, false), own = false;
      }
      if (!up) break;
      c.push_back(up);
      at = up;
    }
    return chains[key] = std::move(c);
  }

  static string Expand(string s, const std::vector<std::shared_ptr<const Pom>>& chain, int depth = 0) {
    for (size_t i = 0; depth < 10 && (i = s.find("${", i)) != string::npos;) {
      const size_t z = s.find('}', i);
      if (z == string::npos) break;
      const string name = s.substr(i + 2, z - i - 2);
      string v;
      bool found = false;
      if (name == "project.version" || name == "pom.version" || name == "version") v = chain[0]->self.v, found = true;
      else if (name == "project.groupId" || name == "pom.groupId" || name == "groupId") v = chain[0]->self.g, found = true;
      else if (name == "project.artifactId") v = chain[0]->self.a, found = true;
      else if (name == "project.parent.version" || name == "parent.version") v = chain[0]->parent.v, found = true;
      else if (name == "project.parent.groupId") v = chain[0]->parent.g, found = true;
      for (size_t k = 0; k < chain.size() && !found; k++)
        if (auto it = chain[k]->props.find(name); it != chain[k]->props.end()) v = it->second, found = true;
      if (!found) return i = s.size(), s;
      s.replace(i, z + 1 - i, Expand(v, chain, depth + 1));
    }
    return s;
  }

  using Managed = std::unordered_map<string, Dep>;
  static string MKey(const Dep& d) { return d.c.g + ":" + d.c.a + ":" + d.c.classifier; }
  void Manage(const std::shared_ptr<const Pom>& p, bool own, Managed& out, int depth = 0) {
    const auto chain = Chain(p, own);
    std::vector<Dep> boms;
    for (auto& q : chain)
      for (Dep d : q->managed) {
        d.c.g = Expand(d.c.g, chain), d.c.a = Expand(d.c.a, chain), d.c.v = Expand(d.c.v, chain), d.c.classifier = Expand(d.c.classifier, chain);
        if (d.scope == "import") boms.push_back(d);
        else out.emplace(MKey(d), d);
      }
    if (depth < 8)
      for (auto& d : boms)
        if (const wstring f = repos.File(d.c, ".pom"); !f.empty())
          if (auto b = Load(f, false)) Manage(b, false, out, depth + 1);
  }
  std::vector<Dep> Direct(const std::shared_ptr<const Pom>& p, bool own) {
    const auto chain = Chain(p, own);
    std::vector<Dep> out;
    std::unordered_set<string> have;
    for (auto& q : chain)
      for (Dep d : q->deps) {
        d.c.g = Expand(d.c.g, chain), d.c.a = Expand(d.c.a, chain), d.c.v = Expand(d.c.v, chain), d.c.classifier = Expand(d.c.classifier, chain);
        d.scope = Expand(d.scope, chain);
        if (have.insert(MKey(d) + ":" + d.type).second) out.push_back(std::move(d));
      }
    return out;
  }
};

bool Excluded(const std::vector<string>& list, const Coord& c) {
  for (auto& e : list) {
    const size_t k = e.find(':');
    const sv g = sv(e).substr(0, k), a = sv(e).substr(k + 1);
    if ((g == "*" || g == c.g) && (a == "*" || a == c.a)) return true;
  }
  return false;
}

// The jars of these dependencies and of theirs. The nearest version wins as in Maven, or the highest as in Gradle.
void Resolve(Poms& poms, std::vector<Dep> direct, const Poms::Managed& managed, bool highest, std::vector<LibFile>& out,
             const std::function<bool(const Dep&)>& own) {
  struct Item {
    Dep d;
    std::vector<string> exclude;
    int depth;
  };
  std::vector<Item> all;
  std::unordered_map<string, size_t> at;
  auto add = [&](Dep d, std::vector<string> exclude, int depth) {
    if (auto it = managed.find(Poms::MKey(d)); it != managed.end()) {
      if (d.c.v.empty() || depth) {
        if (!it->second.c.v.empty()) d.c.v = it->second.c.v;
      }
      if (d.scope.empty()) d.scope = it->second.scope;
      exclude.insert(exclude.end(), it->second.exclude.begin(), it->second.exclude.end());
    }
    if (depth && (d.optional || (d.scope != "" && d.scope != "compile" && d.scope != "runtime"))) return;
    if (own(d)) return;
    // a range, or something that was not understood: what is there
    if (d.c.v.empty() || !Plain(d.c.v)) d.c.v = poms.repos.Newest(d.c);
    auto [it, fresh] = at.emplace(d.c.Key(), all.size());
    if (!fresh) {
      Item& old = all[it->second];
      if (highest && CompareVersions(old.d.c.v, d.c.v) < 0) old.d.c.v = d.c.v;
      return;
    }
    exclude.insert(exclude.end(), d.exclude.begin(), d.exclude.end());
    all.push_back({std::move(d), std::move(exclude), depth});
  };
  for (auto& d : direct) add(std::move(d), {}, 0);
  for (size_t i = 0; i < all.size() && all.size() < 3000; i++) {
    if (all[i].depth > 30) continue;
    const Item it = all[i];
    const wstring f = poms.repos.File(it.d.c, ".pom");
    auto p = f.empty() ? nullptr : poms.Load(f, false);
    if (!p) continue;
    Poms::Managed theirs;
    bool ready = false;
    for (Dep d : poms.Direct(p, false)) {
      if (d.optional || Excluded(it.exclude, d.c) || (!d.scope.empty() && d.scope != "compile" && d.scope != "runtime")) continue;
      if (d.c.v.empty()) {
        if (!ready) poms.Manage(p, false, theirs), ready = true;
        if (auto m = theirs.find(Poms::MKey(d)); m != theirs.end()) {
          d.c.v = m->second.c.v;
          if (d.scope.empty()) d.scope = m->second.scope;
        }
      }
      add(std::move(d), it.exclude, it.depth + 1);
    }
  }
  for (auto& i : all) {
    if (i.d.type == "pom") continue;
    const string tail = i.d.c.classifier.empty() ? "" : "-" + i.d.c.classifier;
    LibFile l{poms.repos.File(i.d.c, tail + ".jar"), poms.repos.File(i.d.c, "-sources.jar")};
    if (l.classes.empty()) continue;  // (sources alone would miss what is generated)
    out.push_back(std::move(l));
  }
}

int Release(const string& s) {  // "17", "1.8", "VERSION_17", "JavaVersion.VERSION_1_8"
  const size_t k = s.find_first_of("0123456789");
  if (k == string::npos) return 0;
  const int n = atoi(s.c_str() + k);
  if (n == 1 && k + 2 < s.size() && (s[k + 1] == '.' || s[k + 1] == '_')) return atoi(s.c_str() + k + 2);
  return n;
}

// ---------------------------------------------------------------- builds
struct Build {
  FileList files;
  struct Mod {
    Module m;
    string id;                      // "g:a" / ":lib:core"
    std::vector<string> uses;       // the same of others, directly
    std::vector<string> patterns;
  };
  std::vector<std::shared_ptr<Mod>> mods;
  uint64_t at = 0;
};

void Finish(Build& b) {
  std::unordered_map<string, size_t> byId;
  for (size_t i = 0; i < b.mods.size(); i++) byId.emplace(b.mods[i]->id, i);
  std::vector<std::vector<LibFile>> own;
  for (auto& m : b.mods) own.push_back(m->m.libs);
  for (size_t i = 0; i < b.mods.size(); i++) {
    std::vector<size_t> todo{i};
    std::unordered_set<size_t> seen{i};
    std::unordered_set<wstring> jars;
    for (auto& l : b.mods[i]->m.libs) jars.insert(Lower(l.classes));
    for (size_t k = 0; k < todo.size(); k++)
      for (auto& u : b.mods[todo[k]]->uses)
        if (auto it = byId.find(u); it != byId.end() && seen.insert(it->second).second) {
          todo.push_back(it->second);
          b.mods[i]->m.uses.push_back(b.mods[it->second]->m.dir);
          for (auto& l : own[it->second])
            if (jars.insert(Lower(l.classes)).second) b.mods[i]->m.libs.push_back(l);
        }
  }
}

void LocalJars(const wstring& dir, std::vector<LibFile>& out) {
  std::unordered_set<wstring> have;
  for (auto& l : out) have.insert(Lower(l.classes));
  for (const wchar_t* sub : {L"libs", L"lib"}) {
    const wstring d = PathJoin(dir, sub);
    for (auto& f : Children(d, false, L"*.jar")) {
      const wstring low = Lower(f);
      if (low.ends_with(L"-sources.jar") || low.ends_with(L"-javadoc.jar") || out.size() > 2000) continue;
      const wstring p = PathJoin(d, f);
      if (!have.insert(Lower(p)).second) continue;
      const wstring src = p.substr(0, p.size() - 4) + L"-sources.jar";
      out.push_back({p, IsFile(src) ? src : wstring()});
    }
  }
}

// ---- Maven
std::shared_ptr<Build> MavenBuild(const wstring& root) {
  auto b = std::make_shared<Build>();
  const Repos repos;
  Poms poms{repos, &b->files};
  std::vector<std::pair<wstring, std::shared_ptr<const Pom>>> all;
  std::vector<wstring> todo{PathJoin(root, L"pom.xml")};
  std::unordered_set<wstring> seen{Lower(todo[0])};
  for (size_t i = 0; i < todo.size() && i < 2000; i++) {
    auto p = poms.Load(todo[i], true);
    if (!p) continue;
    const wstring dir = PathParent(todo[i]);
    all.push_back({dir, p});
    for (auto& m : p->modules) {
      wstring f = NormPath(PathJoin(dir, Slashes(m)));
      if (PathExt(f) != L"xml") f = PathJoin(f, L"pom.xml");
      if (seen.insert(Lower(f)).second) todo.push_back(f);
    }
  }
  std::unordered_set<string> ids;
  for (auto& [dir, p] : all) ids.insert(p->self.g + ":" + p->self.a);
  for (auto& [dir, p] : all) {
    auto m = std::make_shared<Build::Mod>();
    m->m.dir = Lower(dir), m->id = p->self.g + ":" + p->self.a;
    const auto chain = poms.Chain(p, true);
    for (auto& q : chain) {
      if (m->m.release) break;
      for (const char* k : {"maven.compiler.release", "maven.compiler.source", "java.version", "maven.compiler.target"})
        if (auto it = q->props.find(k); it != q->props.end() && !m->m.release) m->m.release = Release(Poms::Expand(it->second, chain));
      if (!m->m.release && !q->release.empty()) m->m.release = Release(Poms::Expand(q->release, chain));
    }
    Poms::Managed managed;
    poms.Manage(p, true, managed);
    std::vector<Dep> deps = poms.Direct(p, true), jars;
    for (auto& d : deps) {
      if (d.scope == "system") continue;
      if (ids.count(d.c.g + ":" + d.c.a)) m->uses.push_back(d.c.g + ":" + d.c.a);
      else jars.push_back(d);
    }
    if (repos.Any() && p->packaging != "pom") Resolve(poms, std::move(jars), managed, false, m->m.libs, [&](const Dep& d) { return ids.count(d.c.g + ":" + d.c.a) != 0; });
    LocalJars(dir, m->m.libs);
    b->mods.push_back(std::move(m));
  }
  Finish(*b);
  return b;
}

// ---- Gradle
// The script without its comments; strings stay as they are.
string NoComments(const string& t) {
  string r;
  r.reserve(t.size());
  char quote = 0;
  for (size_t i = 0; i < t.size(); i++) {
    const char c = t[i];
    if (quote) {
      if (c == '\\' && i + 1 < t.size()) r += c, r += t[++i];
      else r += c, quote = c == quote || c == '\n' ? 0 : quote;
    } else if (c == '/' && i + 1 < t.size() && t[i + 1] == '/') {
      while (i < t.size() && t[i] != '\n') i++;
      r += '\n';
    } else if (c == '/' && i + 1 < t.size() && t[i + 1] == '*') {
      i = t.find("*/", i + 2);
      if (i == string::npos) break;
      i++;
      r += ' ';
    } else {
      if (c == '"' || c == '\'') quote = c;
      r += c;
    }
  }
  return r;
}

struct Quoted {
  size_t at, end;  // in the script, with the quotes
  string text;
};
std::vector<Quoted> Strings(const string& t) {
  std::vector<Quoted> out;
  for (size_t i = 0; i < t.size(); i++) {
    if (t[i] != '"' && t[i] != '\'') continue;
    size_t z = i + 1;
    while (z < t.size() && t[z] != t[i] && t[z] != '\n') z += t[z] == '\\' ? 2 : 1;
    if (z >= t.size()) break;
    if (t[z] == t[i]) out.push_back({i, z + 1, t.substr(i + 1, z - i - 1)});
    i = z;
  }
  return out;
}

bool WordChar(char c) { return isalnum((unsigned char)c) || c == '_' || c == '.' || c == '-'; }
// The word in front of `at`, over blanks and '(' (and over "platform(" and the like).
string WordBefore(const string& t, size_t at) {
  while (at && (t[at - 1] == ' ' || t[at - 1] == '(' || t[at - 1] == '\t')) at--;
  size_t s = at;
  while (s && WordChar(t[s - 1])) s--;
  return t.substr(s, at - s);
}
bool IsConfiguration(sv w) {
  if (const size_t d = w.rfind('.'); d != sv::npos) w = w.substr(d + 1);
  for (const char* e : {"mplementation", "ompile", "ompileOnly", "untimeOnly", "ompileOnlyApi", "rovided", "untime"})
    if (w.ends_with(e)) return true;
  return w == "api" || w.ends_with("Api") || w == "shadow" || w == "minecraft" || w == "coreLibraryDesugaring";
}

struct Catalog {  // gradle/libs.versions.toml
  std::unordered_map<string, string> versions;
  std::unordered_map<string, Coord> libs;             // by accessor: "junit.jupiter.api"
  std::unordered_map<string, std::vector<string>> bundles;
  static string Accessor(string s) {
    for (char& c : s)
      if (c == '-' || c == '_') c = '.';
    return s;
  }
  void Load(const string& t) {
    string section;
    for (size_t i = 0; i < t.size();) {
      size_t z = std::min(t.find('\n', i), t.size());
      string line = TrimA(sv(t).substr(i, z - i));
      i = z + 1;
      if (line.empty() || line[0] == '#') continue;
      if (line[0] == '[') {
        section = line.substr(1, line.find(']') - 1);
        continue;
      }
      const size_t eq = line.find('=');
      if (eq == string::npos) continue;
      string key = TrimA(sv(line).substr(0, eq)), value = TrimA(sv(line).substr(eq + 1));
      if (key.size() > 1 && key[0] == '"') key = key.substr(1, key.size() - 2);
      if (section == "bundles") {  // may go over several lines
        while (value.find(']') == string::npos && i < t.size()) {
          z = std::min(t.find('\n', i), t.size());
          value += t.substr(i, z - i), i = z + 1;
        }
        for (auto& q : Strings(value)) bundles[Accessor(key)].push_back(Accessor(q.text));
        continue;
      }
      auto field = [&](const char* name) -> string {
        for (auto& q : Strings(value)) {
          size_t e = q.at;
          while (e && (value[e - 1] == ' ' || value[e - 1] == '=')) e--;
          size_t s = e;
          while (s && WordChar(value[s - 1])) s--;
          if (value.compare(s, e - s, name) == 0) return q.text;
        }
        return {};
      };
      if (section == "versions") {
        string v = value[0] == '{' ? field("strictly") : "";
        if (v.empty() && value[0] == '{') v = field("require");
        if (v.empty() && value[0] == '{') v = field("prefer");
        if (auto q = Strings(value); v.empty() && !q.empty()) v = q[0].text;
        versions[key] = v;
      } else if (section == "libraries") {
        Coord c;
        string m = value[0] == '{' ? field("module") : (Strings(value).empty() ? "" : Strings(value)[0].text);
        if (const size_t k = m.find(':'); k != string::npos) {
          c.g = m.substr(0, k), c.a = m.substr(k + 1);
          if (const size_t k2 = c.a.find(':'); k2 != string::npos) c.v = c.a.substr(k2 + 1), c.a.resize(k2);
        } else if (value[0] == '{') {
          c.g = field("group"), c.a = field("name");
        }
        if (value[0] == '{' && c.v.empty()) {
          c.v = field("version");
          if (const string r = field("version.ref"); !r.empty()) c.v = "@" + r;
          if (c.v.empty()) c.v = field("ref").empty() ? "" : "@" + field("ref");  // version = { ref = "x" }
        }
        if (!c.a.empty()) libs[Accessor(key)] = c;
      }
    }
    for (auto& [k, c] : libs)
      if (c.v.starts_with("@")) c.v = versions[c.v.substr(1)];
  }
};

struct Script {
  string text;
  std::vector<Quoted> strings;
};

std::shared_ptr<Build> GradleBuild(const wstring& root) {
  auto b = std::make_shared<Build>();
  const Repos repos;
  Poms poms{repos, nullptr};
  auto load = [&](const wstring& path, Script& s) {
    b->files.Add(path);
    string t;
    if (!ReadWhole(path, t, 4 << 20)) return false;
    s.text = NoComments(t), s.strings = Strings(s.text);
    return true;
  };
  auto loadAny = [&](const wstring& base, Script& s) { return load(base, s) || load(base + L".kts", s); };

  std::unordered_map<string, string> vars;
  auto properties = [&](const wstring& path) {
    b->files.Add(path);
    string t;
    if (!ReadWhole(path, t, 1 << 20)) return;
    for (size_t i = 0; i < t.size();) {
      const size_t z = std::min(t.find('\n', i), t.size());
      const string line = TrimA(sv(t).substr(i, z - i));
      i = z + 1;
      const size_t eq = line.find('=');
      if (!line.empty() && line[0] != '#' && eq != string::npos) vars[TrimA(sv(line).substr(0, eq))] = TrimA(sv(line).substr(eq + 1));
    }
  };
  properties(PathJoin(root, L"gradle.properties"));
  // name = "1.2", ext.name = '1.2', val name by extra("1.2"), set("name", "1.2")
  auto assignments = [&](const Script& s) {
    for (size_t i = 0; i < s.strings.size(); i++) {
      const Quoted& q = s.strings[i];
      size_t e = q.at;
      while (e && s.text[e - 1] == ' ') e--;
      if (!e) continue;
      if (s.text[e - 1] == '=' || s.text[e - 1] == ':') {
        e--;
        while (e && s.text[e - 1] == ' ') e--;
        size_t k = e;
        while (k && (WordChar(s.text[k - 1]) || s.text[k - 1] == '"' || s.text[k - 1] == '\'')) k--;
        string name = s.text.substr(k, e - k);
        std::erase_if(name, [](char c) { return c == '"' || c == '\''; });
        if (const size_t d = name.rfind('.'); d != string::npos) name = name.substr(d + 1);
        if (!name.empty() && q.text.find_first_of(" /") == string::npos) vars.emplace(name, q.text);
      } else if (i && s.text[e - 1] == ',' && WordBefore(s.text, s.strings[i - 1].at).ends_with("set")) {
        vars.emplace(s.strings[i - 1].text, q.text);
      } else if (s.text[e - 1] == '(' && e > 9 && s.text.compare(e - 6, 6, "extra(") == 0) {
        const size_t by = s.text.rfind(" by ", e);
        if (by != string::npos && e - by < 12) vars.emplace(WordBefore(s.text, by), q.text);
      }
    }
  };
  auto expand = [&](string s) {
    for (size_t i = 0, n = 0; (i = s.find('$', i)) != string::npos && n < 10; n++) {
      size_t z;
      string name;
      if (i + 1 < s.size() && s[i + 1] == '{') {
        z = s.find('}', i);
        if (z == string::npos) break;
        name = s.substr(i + 2, z - i - 2), z++;
      } else {
        z = i + 1;
        while (z < s.size() && (isalnum((unsigned char)s[z]) || s[z] == '_')) z++;
        name = s.substr(i + 1, z - i - 1);
      }
      if (const size_t q = name.find_first_of("\"'"); q != string::npos) name = name.substr(q + 1, name.find_first_of("\"'", q + 1) - q - 1);  // property("x")
      else if (const size_t d = name.rfind('.'); d != string::npos) name = name.substr(d + 1);
      auto it = vars.find(name);
      if (it == vars.end()) break;
      s.replace(i, z - i, it->second);
    }
    return s;
  };

  Catalog cat;
  {
    const wstring p = PathJoin(root, L"gradle\\libs.versions.toml");
    b->files.Add(p);
    string t;
    if (ReadWhole(p, t, 1 << 20)) cat.Load(t);
  }

  // the projects
  struct Proj {
    string id;
    wstring dir;
  };
  std::vector<Proj> projects{{":", root}};
  Script settings;
  if (loadAny(PathJoin(root, L"settings.gradle"), settings)) {
    const string& t = settings.text;
    size_t last = 0;
    bool inInclude = false;
    for (auto& q : settings.strings) {
      const string w = WordBefore(t, q.at);
      if (w == "include") inInclude = true;
      else if (inInclude) {  // a list: only commas, blanks and quotes in between
        for (size_t i = last; i < q.at; i++) inInclude &= t[i] == ',' || isspace((unsigned char)t[i]) || t[i] == '[';
      }
      last = q.end;
      if (!inInclude || q.text.empty() || projects.size() > 2000) continue;
      string id = q.text[0] == ':' ? q.text : ":" + q.text, path = id.substr(1);
      std::replace(path.begin(), path.end(), ':', '\\');
      projects.push_back({id, NormPath(PathJoin(root, Slashes(path)))});
    }
    // project(':x').projectDir = file('y') / new File(settingsDir, 'y')
    for (size_t i = 0; i + 1 < settings.strings.size(); i++) {
      const Quoted &a = settings.strings[i], &c = settings.strings[i + 1];
      if (WordBefore(t, a.at) != "project" || t.compare(a.end, 12, ").projectDir") != 0) continue;
      for (auto& p : projects)
        if (p.id == a.text) p.dir = NormPath(PathJoin(root, Slashes(c.text)));
    }
  }

  // what the scripts of all projects share
  Script rootScript;
  const bool hasRoot = loadAny(PathJoin(root, L"build.gradle"), rootScript);
  std::vector<Script> shared;
  for (const wchar_t* dir : {L"buildSrc\\src\\main\\groovy", L"buildSrc\\src\\main\\kotlin", L"build-logic\\src\\main\\kotlin", L"build-logic\\src\\main\\groovy", L"gradle"}) {
    const wstring d = PathJoin(root, dir);
    for (const wchar_t* pattern : {L"*.gradle", L"*.gradle.kts"})
      for (auto& f : Children(d, false, pattern)) {
        Script s;
        if (shared.size() < 50 && load(PathJoin(d, f), s)) shared.push_back(std::move(s));
      }
  }
  if (hasRoot) assignments(rootScript);
  for (auto& s : shared) assignments(s);

  auto scan = [&](const Script& s, Build::Mod& m, std::vector<Dep>& deps, std::vector<Dep>& platforms, const wstring& dir) {
    const string& t = s.text;
    auto coord = [&](Coord c, bool platform) {
      Dep d;
      c.v = expand(c.v), c.g = expand(c.g), c.a = expand(c.a);
      if (const size_t k = c.v.find('@'); k != string::npos) c.v.resize(k);
      if (const size_t k = c.v.find("!!"); k != string::npos) c.v.resize(k);
      if (c.g.empty() || c.a.empty() || !Plain(c.g) || !Plain(c.a)) return;
      d.c = c;
      (platform ? platforms : deps).push_back(std::move(d));
    };
    auto isPlatform = [](const string& w) { return w.ends_with("latform") || w == "mavenBom"; };
    for (size_t i = 0; i < s.strings.size(); i++) {
      const Quoted& q = s.strings[i];
      const string w = WordBefore(t, q.at);
      if (w == "project" || w == "path:" || (w.ends_with("path") && q.text[0] == ':')) {
        if (!q.text.empty()) m.uses.push_back(q.text[0] == ':' ? q.text : ":" + q.text);
        continue;
      }
      if (w == "files" || w == "file") {
        if (q.text.ends_with(".jar") && q.text.find('$') == string::npos) {
          const wstring p = NormPath(PathJoin(dir, Slashes(q.text)));
          if (IsFile(p)) m.m.libs.push_back({p, {}});
        }
        continue;
      }
      const size_t c1 = q.text.find(':');
      if (c1 != string::npos && c1 && q.text.find("://") == string::npos && q.text.find(' ') == string::npos && q.text[0] != '/') {
        if (!IsConfiguration(w) && !isPlatform(w) && w != "dependency" && w != "exclude") {
          // implementation 'a:b:1', 'c:d:2'
          size_t k = q.at;
          while (k && isspace((unsigned char)t[k - 1])) k--;
          if (!k || t[k - 1] != ',') continue;
        }
        Coord c;
        c.g = q.text.substr(0, c1), c.a = q.text.substr(c1 + 1);
        if (const size_t c2 = c.a.find(':'); c2 != string::npos) c.v = c.a.substr(c2 + 1), c.a.resize(c2);
        if (const size_t c3 = c.v.find(':'); c3 != string::npos) c.classifier = c.v.substr(c3 + 1), c.v.resize(c3);
        coord(c, isPlatform(w));
        continue;
      }
      // group: 'g', name: 'a', version: 'v' (Kotlin: group = "g", ...)
      auto key = [&](size_t j, const char* name) {
        if (j >= s.strings.size()) return false;
        size_t e = s.strings[j].at;
        while (e && (t[e - 1] == ' ' || t[e - 1] == ':' || t[e - 1] == '=')) e--;
        const size_t n = strlen(name);
        return e >= n && t.compare(e - n, n, name) == 0 && (e == n || !WordChar(t[e - n - 1]));
      };
      if (key(i, "group") && key(i + 1, "name")) {
        Coord c{q.text, s.strings[i + 1].text, key(i + 2, "version") ? s.strings[i + 2].text : "", ""};
        size_t e = q.at;
        while (e && t[e - 1] != '(' && t[e - 1] != '\n') e--;
        if (t.compare(q.at > 40 ? q.at - 40 : 0, std::min<size_t>(q.at, 40), "exclude") != 0 && t.substr(q.at > 30 ? q.at - 30 : 0, 30).find("exclude") == string::npos) coord(c, false);
      }
    }
    // libs.junit.jupiter, libs.bundles.x, projects.lib.core
    for (size_t i = 0; (i = t.find("libs.", i)) != string::npos; i++) {
      if (i && WordChar(t[i - 1])) continue;
      size_t z = i + 5;
      while (z < t.size() && WordChar(t[z])) z++;
      string name = t.substr(i + 5, z - i - 5);
      if (name.ends_with(".get")) name.resize(name.size() - 4);
      const string w = WordBefore(t, i);
      if (!IsConfiguration(w) && !isPlatform(w)) continue;
      if (name.starts_with("bundles.")) {
        for (auto& l : cat.bundles[name.substr(8)])
          if (auto it = cat.libs.find(l); it != cat.libs.end()) coord(it->second, false);
      } else if (auto it = cat.libs.find(name); it != cat.libs.end()) {
        coord(it->second, isPlatform(w));
      }
    }
    for (size_t i = 0; (i = t.find("projects.", i)) != string::npos; i++) {
      if (i && WordChar(t[i - 1])) continue;
      size_t z = i + 9;
      while (z < t.size() && WordChar(t[z])) z++;
      string want = t.substr(i + 9, z - i - 9), flat;
      for (auto& p : projects) {
        flat.clear();
        for (size_t k = 1; k < p.id.size(); k++) {  // ":lib:some-core" -> "lib.someCore"
          const char c = p.id[k];
          if (c == ':') flat += '.';
          else if (c == '-' || c == '_') { if (++k < p.id.size()) flat += (char)toupper((unsigned char)p.id[k]); }
          else flat += c;
        }
        if (flat == want) m.uses.push_back(p.id);
      }
    }
    if (!m.m.release)
      for (const char* k : {"JavaLanguageVersion.of(", "options.release", "sourceCompatibility", "jvmToolchain("}) {
        const size_t at = t.find(k);
        if (at == string::npos) continue;
        const string rest = t.substr(at + strlen(k), 60);
        if ((m.m.release = Release(rest.substr(0, rest.find('\n'))))) break;
      }
  };

  const bool all = rootScript.text.find("subprojects") != string::npos || rootScript.text.find("allprojects") != string::npos;
  for (auto& p : projects) {
    auto m = std::make_shared<Build::Mod>();
    m->id = p.id, m->m.dir = Lower(p.dir);
    std::vector<Dep> deps, platforms;
    Script s;
    if (p.id == ":") {
      if (hasRoot) scan(rootScript, *m, deps, platforms, root);
    } else {
      const wstring named = PathJoin(p.dir, PathName(p.dir) + L".gradle");  // (the other usual name)
      if (loadAny(PathJoin(p.dir, L"build.gradle"), s) || (IsFile(named) && load(named, s))) assignments(s), scan(s, *m, deps, platforms, p.dir);
      if (all) scan(rootScript, *m, deps, platforms, root);
    }
    for (auto& x : shared) scan(x, *m, deps, platforms, p.dir);
    Poms::Managed managed;
    for (auto& d : platforms) {
      if (d.c.v.empty()) d.c.v = repos.Newest(d.c);
      if (const wstring f = repos.File(d.c, ".pom"); !f.empty())
        if (auto bom = poms.Load(f, false)) poms.Manage(bom, false, managed);
    }
    if (repos.Any()) Resolve(poms, std::move(deps), managed, true, m->m.libs, [](const Dep&) { return false; });
    LocalJars(p.dir, m->m.libs);
    b->mods.push_back(std::move(m));
  }
  Finish(*b);
  return b;
}

// ---- a folder without a build file Glance knows: .classpath of Eclipse, or the jars beside the sources
std::shared_ptr<Build> PlainBuild(const wstring& dir, const wstring& root) {
  auto b = std::make_shared<Build>();
  auto m = std::make_shared<Build::Mod>();
  const wstring cp = PathJoin(dir, L".classpath");
  b->files.Add(cp);
  string t;
  if (ReadWhole(cp, t, 4 << 20)) {
    m->m.dir = Lower(dir);
    const Xml x(t);
    for (uint32_t i = 1; i < x.n.size(); i++) {
      if (x[i].name != "classpathentry") continue;
      auto get = [&](const char* k) {
        auto it = x.attrs.find(std::to_string(i) + ":" + k);
        return it == x.attrs.end() ? string() : it->second;
      };
      if (get("kind") != "lib") continue;
      const wstring p = NormPath(PathJoin(dir, Slashes(get("path"))));
      if (PathExt(p) != L"jar" || !IsFile(p)) continue;
      const string src = get("sourcepath");
      m->m.libs.push_back({p, src.empty() ? wstring() : NormPath(PathJoin(dir, Slashes(src)))});
    }
  }
  LocalJars(dir, m->m.libs);
  if (!root.empty() && !IEq(root, dir)) LocalJars(root, m->m.libs);
  b->mods.push_back(std::move(m));
  return b;
}

// ---------------------------------------------------------------- which build
struct Known {
  std::shared_ptr<Build> build;
  std::shared_ptr<const Module> module;
  uint64_t at = 0;
};
std::mutex g_mu;
std::unordered_map<wstring, Known> g_dirs;                    // by the folder of a file
std::unordered_map<wstring, std::shared_ptr<Build>> g_builds;  // by the root of the build and its kind

constexpr uint64_t kRecheckMs = 3000;

int IdeaRelease(const wstring& root) {  // .idea\misc.xml: languageLevel="JDK_17"
  string t;
  if (root.empty() || !ReadWhole(PathJoin(root, L".idea\\misc.xml"), t, 1 << 20)) return 0;
  const size_t k = t.find("languageLevel=\"");
  if (k == string::npos) return 0;
  const string v = t.substr(k + 15, 16);
  return Release(v.substr(0, v.find('"')));
}

std::shared_ptr<Build> BuildAt(const wstring& root, wchar_t kind, const wstring& open) {
  const wstring key = Lower(root) + L"|" + kind;
  std::shared_ptr<Build> old;
  {
    std::lock_guard l(g_mu);
    if (auto it = g_builds.find(key); it != g_builds.end()) old = it->second;
  }
  const uint64_t now = NowMs();
  if (old && now - old->at < kRecheckMs) return old;
  if (old && old->files.Same()) {
    std::lock_guard l(g_mu);
    old->at = now;
    return old;
  }
  auto b = kind == L'm' ? MavenBuild(root) : kind == L'g' ? GradleBuild(root) : PlainBuild(root, open);
  b->at = now;
  const int idea = IdeaRelease(root);
  for (auto& m : b->mods) {
    if (!m->m.release) m->m.release = idea;
    const Jdk jdk = FindJdk(m->m.release);
    if (!jdk.home.empty()) m->m.libs.push_back(jdk.file);
  }
  std::lock_guard l(g_mu);
  if (g_builds.size() > 40) g_builds.clear();
  return g_builds[key] = b;
}

// The folder where the build of a module begins, and its kind (0: none)
wchar_t FindBuild(const wstring& dir, const wstring& open, wstring& root) {
  wstring d = dir;
  for (int i = 0; i < 40 && !d.empty(); i++) {
    if (IsFile(PathJoin(d, L"pom.xml"))) {
      root = d;
      // up while the folder above has a pom that names this one
      for (wstring up = PathParent(d); !up.empty() && !IEq(up, d) && i < 60; i++) {
        string t;
        if (ReadWhole(PathJoin(up, L"pom.xml"), t, 8 << 20)) {
          if (t.find("<module") == string::npos) break;
          root = up;
        } else if (!PathUnder(up, open)) {
          break;
        }
        const wstring next = PathParent(up);
        if (IEq(next, up)) break;
        up = next;
      }
      return L'm';
    }
    for (const wchar_t* f : {L"build.gradle", L"build.gradle.kts", L"settings.gradle", L"settings.gradle.kts"})
      if (IsFile(PathJoin(d, f))) {
        root = d;
        for (wstring up = d; !up.empty(); i++) {
          if (IsFile(PathJoin(up, L"settings.gradle")) || IsFile(PathJoin(up, L"settings.gradle.kts"))) return root = up, L'g';
          const wstring next = PathParent(up);
          if (IEq(next, up) || i > 60) break;
          up = next;
        }
        return L'g';
      }
    if (IsFile(PathJoin(d, L".classpath"))) return root = d, L'p';
    const wstring up = PathParent(d);
    if (IEq(up, d)) break;
    if (IEq(d, open)) {  // (above the folder that is open only for a build that goes on there)
      bool any = false;
      for (const wchar_t* f : {L"pom.xml", L"build.gradle", L"build.gradle.kts", L"settings.gradle", L"settings.gradle.kts"}) any |= IsFile(PathJoin(up, f));
      if (!any) break;
    }
    d = up;
  }
  root = !open.empty() && PathUnder(dir, open) ? open : dir;
  return L'p';
}
}  // namespace

std::shared_ptr<const Module> ModuleFor(const wstring& dir, const wstring& open) {
  const wstring key = Lower(dir);
  const uint64_t now = NowMs();
  {
    std::lock_guard l(g_mu);
    if (auto it = g_dirs.find(key); it != g_dirs.end() && now - it->second.at < kRecheckMs) return it->second.module;
  }
  wstring root;
  const wchar_t kind = FindBuild(dir, open, root);
  auto b = BuildAt(root, kind, open);
  std::shared_ptr<const Module> best;
  size_t len = 0;
  for (auto& m : b->mods)
    if (m->m.dir.empty() ? !best : PathUnder(key, m->m.dir) && m->m.dir.size() >= len) best = {m, &m->m}, len = m->m.dir.size();
  if (!best) best = b->mods.empty() ? std::make_shared<const Module>() : std::shared_ptr<const Module>(b->mods[0], &b->mods[0]->m);
  std::lock_guard l(g_mu);
  if (g_dirs.size() > 2000) g_dirs.clear();
  g_dirs[key] = {b, best, now};
  return best;
}

// ---------------------------------------------------------------- JDKs
namespace {
bool LooksAtJdk(const wstring& home, Jdk& j) {
  j = {};
  string t;
  if (home.empty()) return false;
  if (ReadWhole(PathJoin(home, L"release"), t, 1 << 16)) {
    const size_t k = t.find("JAVA_VERSION=\"");
    if (k != string::npos) j.version = Release(t.substr(k + 14, 16));
  }
  for (const wchar_t* p : {L"lib\\src.zip", L"src.zip"})
    if (const wstring f = PathJoin(home, p); IsFile(f)) {
      j.file.sources = f;
      break;
    }
  for (const wchar_t* p : {L"lib\\modules", L"jre\\lib\\rt.jar", L"lib\\rt.jar"})
    if (const wstring f = PathJoin(home, p); IsFile(f)) {
      j.file.classes = f;
      break;
    }
  if (j.file.sources.empty() && j.file.classes.empty()) return false;
  if (!j.version) j.version = j.file.classes.ends_with(L"rt.jar") ? 8 : 9;
  j.home = home;
  return true;
}

struct Jdks {
  std::vector<Jdk> all;  // the preferred ones first
  uint64_t at = 0;
};
Jdks g_found;  // under g_mu

std::vector<Jdk> SearchJdks() {
  std::vector<wstring> homes;
  bool test = false;
  {
    std::lock_guard l(g_placesMu);
    if (g_test) homes = g_jdks, test = true;
  }
  if (!test) {
    homes.push_back(Env(L"JAVA_HOME"));
    for (auto& p : Split(Env(L"PATH"), L';'))
      if (!p.empty() && !IsNetworkPath(p) && IsFile(PathJoin(p, L"java.exe"))) homes.push_back(PathParent(NormPath(p)));
    for (const wchar_t* k : {L"SOFTWARE\\JavaSoft\\JDK", L"SOFTWARE\\JavaSoft\\Java Development Kit"}) {
      HKEY h;
      if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, k, 0, KEY_READ | KEY_WOW64_64KEY, &h) != ERROR_SUCCESS) continue;
      wchar_t name[256];
      for (DWORD i = 0, n = 256; RegEnumKeyExW(h, i, name, &n, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS; i++, n = 256) {
        wchar_t v[1024];
        DWORD size = sizeof v;
        if (RegGetValueW(h, name, L"JavaHome", RRF_RT_REG_SZ, nullptr, v, &size) == ERROR_SUCCESS) homes.push_back(NormPath(v));
      }
      RegCloseKey(h);
    }
    const wstring user = UserHome(), pf = Env(L"ProgramFiles");
    std::vector<wstring> parents;
    for (const wchar_t* d : {L"Java", L"Eclipse Adoptium", L"Eclipse Foundation", L"AdoptOpenJDK", L"Microsoft", L"Amazon Corretto", L"Zulu", L"BellSoft", L"SapMachine\\JDK", L"Semeru"})
      if (!pf.empty()) parents.push_back(PathJoin(pf, d));
    if (!user.empty()) parents.push_back(PathJoin(user, L".jdks")), parents.push_back(PathJoin(user, L".gradle\\jdks")), parents.push_back(PathJoin(user, L"scoop\\apps"));
    for (auto& p : parents)
      for (auto& c : Children(p, true)) {
        const wstring d = PathJoin(p, c);
        homes.push_back(d);
        if (p.ends_with(L"apps") && Lower(c).find(L"jdk") != wstring::npos) homes.push_back(PathJoin(d, L"current"));
      }
    if (!pf.empty()) homes.push_back(PathJoin(pf, L"Android\\Android Studio\\jbr"));
  }
  std::vector<Jdk> out;
  std::unordered_set<wstring> seen;
  for (auto& h : homes) {
    Jdk j;
    if (!h.empty() && seen.insert(Lower(h)).second && LooksAtJdk(h, j)) out.push_back(std::move(j));
  }
  return out;
}
}  // namespace

Jdk FindJdk(int release) {
  std::vector<Jdk> all;
  bool fresh = false;
  {
    std::lock_guard l(g_mu);
    if (g_found.at && NowMs() - g_found.at < 60000) all = g_found.all, fresh = true;
  }
  if (!fresh) {
    all = SearchJdks();
    std::lock_guard l(g_mu);
    g_found = {all, NowMs()};
  }
  auto rank = [&](const Jdk& j) {
    // the version itself, then a later one (the nearer the better), then an earlier one
    const int d = !release ? 0 : j.version >= release ? j.version - release : 100 + release - j.version;
    return std::pair<int, int>(j.file.sources.empty(), d);
  };
  const Jdk* best = nullptr;
  for (auto& j : all)
    if (!best || rank(j) < rank(*best) || (!release && rank(j) == rank(*best) && j.version > best->version)) best = &j;
  return best ? *best : Jdk();
}

void SetPlaces(const wstring& home, const std::vector<wstring>& jdks) {
  {
    std::lock_guard l(g_placesMu);
    g_test = true, g_home = home, g_jdks = jdks;
  }
  DropModules();
}

void DropModules() {
  std::lock_guard l(g_mu);
  g_dirs.clear(), g_builds.clear();
  g_found = {};
}

size_t ModuleCacheBytes() {
  std::lock_guard l(g_mu);
  size_t n = 0;
  for (auto& [k, b] : g_builds) {
    n += 200;
    for (auto& f : b->files.files) n += f.first.size() * 2 + 64;
    for (auto& m : b->mods) {
      n += 300;
      for (auto& l : m->m.libs) n += (l.classes.size() + l.sources.size()) * 2 + sizeof l;
      for (auto& u : m->m.uses) n += u.size() * 2 + 40;
    }
  }
  return n + g_dirs.size() * 300;
}

}  // namespace lang::java
