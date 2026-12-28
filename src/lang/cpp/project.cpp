// Which configuration a file has (see project.h).
//
// The folders from the root down to the file's own are looked at for project files (Place); each project file is read
// once into a Table and asked for the file. The first of these that has an answer gives it:
//   1. compile_commands.json that names the file, or a file in its folder (the newest first);
//   2. .vscode\c_cpp_properties.json, unless it says only what VS Code writes into a new one;
//   3. a .vcxproj in one of the folders or their build folders, or named by a solution there, as in 1;
//   4. CMakeLists.txt, the outermost first, as in 1 (or: below an include folder of a target);
//   5. a .vcxproj below a folder with a CMakeLists.txt, as in 1, or found elsewhere below the root (a few folders deep)
//      if it names the file: they come after CMake, since projects carry the .vcxproj of the libraries they build in
//      their own way;
//   6. the same files again for something near (below), then the guess: the folders around the file.
//
// A header has no entry of its own (a list of headers in a .vcxproj only chooses the project). It gets the
// configuration of, in this order: a source file with its name in its folder; the most common one of the source files
// in its folder; in the nearest folder upwards that has source files somewhere below, the one with the header's name,
// else the most common; the most common of the project. A .hpp never takes that of a C file. A source file that is
// not named (a new one) is treated the same way.
//
// Changes: the time stamps of the files and folders an answer came from are compared when the last look is more than
// kRecheck ago, and only what changed is read again. (Response files of compile_commands.json are not looked at: they
// are written together with it.)
#pragma optimize("s", on)
#include "project.h"

#include "../ts/modules.h"
#include "project_table.h"
#include "toolchain.h"

namespace lang::cpp {
using namespace proj;
namespace {
constexpr uint64_t kRecheck = 2000;  // ms, of project files and folders
constexpr uint64_t kAnswer = 1000;   // ms, of the answer for one file: together a change is seen after 3 s at most
constexpr size_t kMaxFiles = 4096, kMaxPlaces = 512, kMaxTables = 128, kMaxRoots = 8;

struct Place {  // what there is in one folder
  std::vector<wstring> commands;                      // compile_commands.json, the newest first
  std::vector<std::pair<wstring, wstring>> projects;  // .vcxproj, the folder of its solution
  std::vector<wstring> builds;                        // build folders
  wstring properties, cmake;
  std::vector<Watch> watch;
  uint64_t checked = 0;
};

wstring FileTimeKey(const FILETIME& t) { return Format(L"%08x%08x", t.dwHighDateTime, t.dwLowDateTime); }

// Paths of CMakePresets.json (binaryDir) and CMakeSettings.json (buildRoot).
void PresetDirs(const wstring& dir, Place& p, std::vector<wstring>& out) {
  using ts::Json;
  auto load = [&](const wchar_t* n) {
    string text;
    const wstring f = PathJoin(dir, n);
    if (!StampOf(f)) return Json();
    return ReadText(f, text, &p.watch) ? Json::Parse(text) : Json();
  };
  auto fill = [&](string s, const string& name) {
    for (auto& [from, to] : {std::pair<string, string>{"${sourceDir}", Narrow(dir)}, {"${projectDir}", Narrow(dir)}, {"${workspaceRoot}", Narrow(dir)},
                             {"${thisFileDir}", Narrow(dir)}, {"${sourceParentDir}", Narrow(PathParent(dir))},
                             {"${sourceDirName}", Narrow(PathName(dir))}, {"${presetName}", name}, {"${name}", name}})
      for (size_t i = 0; (i = s.find(from, i)) != s.npos; i += to.size()) s.replace(i, from.size(), to);
    const string a = s.empty() || s.find('$') != s.npos ? string() : AbsPath(Narrow(dir), s);
    if (!a.empty() && out.size() < 64) out.push_back(Widen(a));
  };
  const Json presets[] = {load(L"CMakePresets.json"), load(L"CMakeUserPresets.json")};
  auto find = [&](const string& name) -> const Json* {
    for (auto& j : presets)
      if (const Json* l = j.Get("configurePresets"))
        for (auto& [_, x] : l->v)
          if (const Json* n = x.Get("name"); n && n->s == name) return &x;
    return nullptr;
  };
  std::function<string(const Json&, int)> binary = [&](const Json& x, int depth) -> string {
    if (const Json* b = x.Get("binaryDir")) return b->s;
    const Json* up = x.Get("inherits");
    if (!up || depth > 8) return {};
    std::vector<string> names;
    if (up->kind == Json::String) names.push_back(up->s);
    for (auto& [_, y] : up->v) names.push_back(y.s);
    for (auto& n : names)
      if (const Json* y = find(n))
        if (string b = binary(*y, depth + 1); !b.empty()) return b;
    return {};
  };
  for (auto& j : presets)
    if (const Json* l = j.Get("configurePresets"))
      for (auto& [_, x] : l->v)
        if (const Json* n = x.Get("name")) fill(binary(x, 0), n->s);
  const Json settings = load(L"CMakeSettings.json");
  if (const Json* l = settings.Get("configurations"))
    for (auto& [_, x] : l->v)
      if (const Json *b = x.Get("buildRoot"), *n = x.Get("name"); b && n) fill(b->s, n->s);
}

Place Look(const wstring& dir, bool isRoot, bool network) {
  Place p;
  std::vector<std::pair<wstring, wstring>> commands;  // time, path
  std::unordered_set<wstring> seen;
  std::vector<wstring> solutions;
  auto file = [&](const wstring& in, const WIN32_FIND_DATAW& d) {
    const wstring n = Lower(d.cFileName);
    if (n == L"compile_commands.json") {
      const wstring f = PathJoin(in, d.cFileName);
      if (seen.insert(Lower(f)).second) commands.push_back({FileTimeKey(d.ftLastWriteTime), f});
    } else if (n.ends_with(L".vcxproj")) {
      if (p.projects.size() < 1000) p.projects.push_back({PathJoin(in, d.cFileName), {}});
    } else if (n.ends_with(L".sln") || n.ends_with(L".slnx")) {
      if (solutions.size() < 8) solutions.push_back(PathJoin(in, d.cFileName));
    }
  };
  int left = 200;  // folders listed
  std::function<void(const wstring&, int)> build = [&](const wstring& at, int below) {  // a folder things are built into
    if (--left < 0 || !seen.insert(Lower(at)).second) return;
    const uint64_t stamp = StampOf(at);
    p.watch.push_back({at, stamp});
    if (!stamp) return;
    p.builds.push_back(at);
    std::vector<wstring> subs;
    ListDir(at, [&](const WIN32_FIND_DATAW& d) {
      if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) file(at, d);
      else if (below && subs.size() < 100 && !IEq(d.cFileName, L"CMakeFiles") && !IEq(d.cFileName, L"_deps") && !IEq(d.cFileName, L".git"))
        subs.push_back(PathJoin(at, d.cFileName));
      return true;
    });
    for (auto& s : subs) build(s, below - 1);
  };

  p.watch.push_back({dir, StampOf(dir)});
  std::vector<std::pair<wstring, int>> into;
  bool vscode = false, presets = false;
  ListDir(dir, [&](const WIN32_FIND_DATAW& d) {
    const wstring n = Lower(d.cFileName);
    if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (n == L".vscode") vscode = true;
      else if (n.starts_with(L"build") || n.starts_with(L"cmake-build-") || n == L"_build") into.push_back({PathJoin(dir, d.cFileName), network ? 0 : 1});
      else if (n == L"out") into.push_back({PathJoin(dir, d.cFileName), network ? 0 : 4});
    } else {
      if (n == L"cmakelists.txt") p.cmake = PathJoin(dir, d.cFileName);
      else if (n == L"cmakepresets.json" || n == L"cmakeuserpresets.json" || n == L"cmakesettings.json") presets = true;
      file(dir, d);
    }
    return true;
  });
  if (vscode) {
    const wstring v = PathJoin(dir, L".vscode"), f = PathJoin(v, L"c_cpp_properties.json");
    into.push_back({v, 0});
    if (const uint64_t stamp = StampOf(f)) {
      p.properties = f;
      string text;
      if (ReadText(f, text, &p.watch)) {
        const ts::Json j = ts::Json::Parse(text);
        auto add = [&](string s) {
          for (auto* w : {"${workspaceFolder}", "${workspaceRoot}"})
            if (const size_t i = s.find(w); i != s.npos) s.replace(i, strlen(w), Narrow(dir));
          const string a = s.find('$') != s.npos ? string() : AbsPath(Narrow(dir), s);
          if (a.empty()) return;
          const wstring c = Widen(a);
          p.watch.push_back({c, StampOf(c)});
          WIN32_FILE_ATTRIBUTE_DATA d;
          if (GetFileAttributesExW(SysPath(c).c_str(), GetFileExInfoStandard, &d) && !(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
              seen.insert(Lower(c)).second)
            commands.push_back({FileTimeKey(d.ftLastWriteTime), c});
        };
        if (const ts::Json* l = j.Get("configurations"))
          for (auto& [_, x] : l->v)
            if (const ts::Json* c = x.Get("compileCommands")) {
              if (c->kind == ts::Json::String) add(c->s);
              for (auto& [_2, y] : c->v) add(y.s);
            }
      }
    }
  }
  if (presets) {
    std::vector<wstring> dirs;
    PresetDirs(dir, p, dirs);
    for (auto& d : dirs) into.push_back({d, 0});
  }
  for (auto& [d, below] : into) build(d, below);
  std::sort(commands.begin(), commands.end(), [](auto& a, auto& b) { return a.first > b.first; });
  for (auto& c : commands) p.commands.push_back(c.second);
  // what a solution names, with the folder of the solution
  for (auto& s : solutions)
    for (auto& v : ProjectsOfSolution(s, &p.watch)) {
      auto it = std::find_if(p.projects.begin(), p.projects.end(), [&](auto& x) { return IEq(x.first, v); });
      if (it == p.projects.end()) p.projects.push_back({v, PathParent(s)});
      else if (it->second.empty()) it->second = PathParent(s);
    }
  if (isRoot || p.watch.size() < 400) p.watch.shrink_to_fit();
  p.checked = NowMs();
  return p;
}

bool HasSources(const wstring& dir, bool cxx) {
  bool found = false;
  ListDir(dir, [&](const WIN32_FIND_DATAW& d) {
    const Kind k = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? Kind::Other : KindOf(Narrow(d.cFileName));
    found = k == (cxx ? Kind::Cxx : Kind::C);
    return !found;
  });
  return found;
}

class Workspace {
 public:
  explicit Workspace(const wstring& root) : root_(root), key_(Lower(root)), network_(IsNetworkPath(root)) {}
  std::atomic<uint64_t> used{0};

  std::shared_ptr<const Config> For(const wstring& file) {
    std::lock_guard l(mu_);
    const wstring key = Lower(file);
    const uint64_t now = NowMs();
    if (auto it = files_.find(key); it != files_.end() && now - it->second.second < kAnswer) return it->second.first;
    auto c = Find(file);
    if (files_.size() >= kMaxFiles) files_.clear();
    files_[key] = {c, NowMs()};
    return c;
  }

 private:
  struct Loaded {
    std::shared_ptr<Table> table;  // null: nothing in it
    std::vector<Watch> files;      // of a null one
    uint64_t checked = 0, every = kRecheck;
    std::vector<std::pair<uint64_t, std::shared_ptr<const Config>>> made;  // by recipe and kind of file
  };
  struct Best {
    std::shared_ptr<Loaded> from;
    Table::Hit hit;
    void Take(const std::shared_ptr<Loaded>& l, Table::Hit h) {
      if (h.level < hit.level) from = l, hit = h;
    }
  };

  const Place& PlaceOf(const wstring& dir) {
    const wstring k = Lower(dir);
    auto it = places_.find(k);
    if (it == places_.end()) {
      if (places_.size() >= kMaxPlaces) places_.clear();
      return places_[k] = Look(dir, k == key_, network_);
    }
    const uint64_t now = NowMs();
    if (now - it->second.checked >= kRecheck) {
      if (Changed(it->second.watch)) it->second = Look(dir, k == key_, network_);
      else it->second.checked = NowMs();
    }
    return it->second;
  }

  // null: nothing in it that helps. `with`: what else its meaning depends on
  std::shared_ptr<Loaded> Load(const wstring& path, const std::function<std::shared_ptr<Table>()>& read, const wstring& with = {}) {
    const wstring key = Lower(path) + with;
    auto it = tables_.find(key);
    const uint64_t now = NowMs();
    if (it != tables_.end()) {
      Loaded& l = *it->second;
      if (now - l.checked < l.every) return l.table ? it->second : nullptr;
      LARGE_INTEGER a, b, f;
      QueryPerformanceCounter(&a);
      const bool changed = Changed(l.table ? l.table->files : l.files);
      QueryPerformanceCounter(&b), QueryPerformanceFrequency(&f);
      // (a project of hundreds of files is looked at less often, so that it takes 1% of the time at most)
      l.every = std::max<uint64_t>(kRecheck, (uint64_t)((b.QuadPart - a.QuadPart) * 100000 / f.QuadPart));
      l.checked = NowMs();
      if (!changed) return l.table ? it->second : nullptr;
    }
    auto l = std::make_shared<Loaded>();
    const uint64_t stamp = StampOf(path);
    l->table = read();
    if (l->table && l->table->Empty()) l->table = nullptr;
    if (!l->table) l->files.push_back({path, stamp});
    l->checked = NowMs();
    tables_[key] = l;
    return l->table ? l : nullptr;
  }

  std::shared_ptr<const Config> Intern(std::shared_ptr<Config> c) {
    size_t h = std::hash<wstring>()(c->from) * 31 + c->standard * 2 + c->c;
    auto mix = [&](size_t v) { h = (h ^ v) * 0x100000001B3ull + (h >> 47); };
    for (auto* l : {&c->quoteDirs, &c->dirs, &c->systemDirs, &c->forced}) {
      mix(l->size());
      for (auto& d : *l) mix(std::hash<wstring>()(d));
    }
    for (auto& [n, v] : c->defines) mix(std::hash<string>()(n)), mix(std::hash<string>()(v));
    if (made_.size() > 1024) std::erase_if(made_, [](auto& x) { return x.second.expired(); });
    for (auto& m : made_)
      if (auto o = m.first == h ? m.second.lock() : nullptr; o && o->source == c->source && o->from == c->from && o->quoteDirs == c->quoteDirs && o->dirs == c->dirs &&
                                     o->systemDirs == c->systemDirs && o->forced == c->forced && o->defines == c->defines &&
                                     o->standard == c->standard && o->c == c->c)
        return o;
    made_.push_back({h, c});
    return c;
  }

  std::shared_ptr<const Config> Make(const Best& b, const wstring& file) {
    const Table& t = *b.from->table;
    const Kind kind = KindOf(Narrow(PathName(file)));
    const uint64_t key = (uint64_t)b.hit.recipe << 8 | (uint64_t)kind;
    for (auto& m : b.from->made)
      if (m.first == key) return m.second;
    auto c = t.Make(b.hit.recipe, kind);
    if (kind == Kind::CxxHeader && c->c) c->c = false, c->standard = t.recipes[b.hit.recipe].stdCxx;
    const Table::Recipe& r = t.recipes[b.hit.recipe];
    // The compiler's own folders, unless the project names a C library itself.
    bool own = r.nostdinc;
    for (auto& d : c->systemDirs) own = own || HasFile(d, "stdio.h");
    if (!own) {
      const string compiler = r.compiler == Table::kNone ? string() : string(t.tokens.Get(r.compiler).substr(1));
      for (auto& d : SystemDirs(compiler, !c->c))
        if (std::none_of(c->systemDirs.begin(), c->systemDirs.end(), [&](auto& x) { return IEq(x, d); })) c->systemDirs.push_back(d);
    }
    for (uint32_t i = 0; i < t.lists[r.inc].second; i++)  // -idirafter
      if (const auto s = t.tokens.Get(t.items[t.lists[r.inc].first + i]); s[0] == 'a') c->systemDirs.push_back(Widen(s.substr(1)));
    for (auto* l : {&c->quoteDirs, &c->dirs, &c->systemDirs, &c->forced}) l->shrink_to_fit();
    auto made = Intern(std::move(c));
    if (b.from->made.size() >= 256) b.from->made.clear();
    b.from->made.push_back({key, made});
    return made;
  }

  std::shared_ptr<const Config> Guess(const wstring& file, const std::vector<wstring>& chain) {
    auto c = std::make_shared<Config>();
    const wstring own = PathParent(file);
    auto add = [&](const wstring& d) {
      if (c->dirs.size() < 200 && std::none_of(c->dirs.begin(), c->dirs.end(), [&](auto& x) { return IEq(x, d); })) c->dirs.push_back(d);
    };
    add(own);
    for (size_t i = chain.size(); i-- > 0;) {
      std::vector<wstring> there;
      if (!network_ || i == 0 || i + 1 == chain.size())
        ListDir(chain[i], [&](const WIN32_FIND_DATAW& d) {
          if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) there.push_back(d.cFileName);
          return true;
        });
      for (const wchar_t* n : {L"include", L"inc", L"headers", L"public", L"src", L"source"})
        for (auto& t : there)
          if (IEq(t, n)) add(PathJoin(chain[i], t));
      add(chain[i]);
    }
    const Kind k = KindOf(Narrow(PathName(file)));
    c->systemDirs = SystemDirs({}, true);
    const bool system = std::any_of(c->systemDirs.begin(), c->systemDirs.end(), [&](auto& d) { return PathUnder(own, d); });
    c->c = k == Kind::C || (k == Kind::Header && !system && HasSources(own, false) && !HasSources(own, true));
    if (c->c) c->systemDirs = SystemDirs({}, false);
    c->dirs.shrink_to_fit(), c->systemDirs.shrink_to_fit();
    return Intern(std::move(c));
  }

  // .vcxproj files a few folders below the root, listed again after a while
  const std::vector<wstring>& Below() {
    const uint64_t now = NowMs();
    if (belowAt_ && now - belowAt_ < 30000) return below_;
    below_.clear();
    std::deque<std::pair<wstring, int>> todo{{root_, 0}};
    for (int n = 0; !todo.empty() && n < 200; n++) {
      auto [dir, depth] = todo.front();
      todo.pop_front();
      ListDir(dir, [&](const WIN32_FIND_DATAW& d) {
        const wstring name = Lower(d.cFileName);
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
          if (name.ends_with(L".vcxproj") && below_.size() < 500) below_.push_back(PathJoin(dir, d.cFileName));
        } else if (depth < 4 && name[0] != L'.' && !(d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && name != L"node_modules" && name != L"bin" &&
                   name != L"obj" && name != L"out" && name != L"target" && !name.starts_with(L"build")) {
          todo.push_back({PathJoin(dir, d.cFileName), depth + 1});
        }
        return true;
      });
    }
    belowAt_ = NowMs();
    return below_;
  }

  std::shared_ptr<const Config> Find(const wstring& file) {
    if (tables_.size() > kMaxTables) tables_.clear();
    const string path = LowerKey(Narrow(file));
    const Kind kind = KindOf(path);
    const bool header = kind == Kind::Header || kind == Kind::CxxHeader;
    // the folders from the root down
    std::vector<wstring> chain;
    if (PathUnder(file, root_))
      for (wstring d = PathParent(file); d.size() >= root_.size() && PathUnder(d, root_) && chain.size() < 64; d = PathParent(d)) {
        chain.insert(chain.begin(), d);
        if (PathParent(d) == d) break;
      }
    if (chain.empty()) chain.push_back(root_);
    std::vector<const wstring*> where;
    for (auto& d : chain)
      if (!network_ || IEq(d, root_)) where.push_back(&d);
    std::vector<wstring> commands, builds, cmakes, properties;
    std::vector<std::pair<wstring, wstring>> projects, inner;  // inner: below a folder with a CMakeLists.txt
    for (auto* d : where) {
      const Place& p = PlaceOf(*d);
      commands.insert(commands.end(), p.commands.begin(), p.commands.end());
      builds.insert(builds.end(), p.builds.begin(), p.builds.end());
      auto& to = cmakes.empty() ? projects : inner;
      to.insert(to.end(), p.projects.begin(), p.projects.end());
      if (!p.cmake.empty()) cmakes.push_back(p.cmake);
      if (!p.properties.empty()) properties.push_back(p.properties);
    }

    // 1. compile_commands.json
    Best json;
    for (size_t i = 0; i < commands.size() && i < 8; i++) {
      auto l = Load(commands[i], [&] { return ReadCompileCommands(commands[i]); });
      if (l) json.Take(l, l->table->Find(path));
      if (json.hit.level == 0 || (header && json.hit.level <= 2)) break;
    }
    if (json.hit.level <= 2) return Make(json, file);

    // 2. c_cpp_properties.json, the nearest
    Best plain;
    for (size_t i = properties.size(); i-- > 0;)
      if (auto l = Load(properties[i], [&] { return ReadCppProperties(properties[i], PathParent(PathParent(properties[i])), !network_); })) {
        Best b;
        b.Take(l, {4, 0});
        if (!l->table->plain) return Make(b, file);
        plain.Take(l, {4, 0});
      }

    // 3. .vcxproj: the ones close to the file first
    auto common = [&](const wstring& p) {
      const string q = LowerKey(Narrow(p));
      size_t n = 0, cut = 0;
      for (; n < q.size() && n < path.size() && q[n] == path[n]; n++)
        if (q[n] == '\\') cut = n;
      return cut;
    };
    auto closest = [&](std::vector<std::pair<wstring, wstring>>& l) {
      std::vector<std::pair<size_t, size_t>> order(l.size());
      for (size_t i = 0; i < l.size(); i++) order[i] = {common(l[i].first), i};
      std::sort(order.begin(), order.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
      std::vector<std::pair<wstring, wstring>> r;
      for (auto& o : order) r.push_back(std::move(l[o.second]));
      l = std::move(r);
    };
    auto ask = [&](std::vector<std::pair<wstring, wstring>>& l, Best& best) {
      closest(l);
      for (size_t i = 0; i < l.size() && i < (network_ ? 8u : 64u) && best.hit.level > 0; i++) {
        wstring solution = l[i].second;
        if (solution.empty())  // (its solution, if there is one in the folders above)
          for (size_t k = 0; k < l.size() && solution.empty(); k++)
            if (!l[k].second.empty() && PathUnder(l[i].first, l[k].second)) solution = l[k].second;
        auto v = Load(l[i].first, [&] { return ReadVcxproj(l[i].first, solution); });
        if (!v) continue;
        Table::Hit h = v->table->Find(path);
        if (header && std::binary_search(v->table->headers.begin(), v->table->headers.end(), path)) h.level = 0;
        best.Take(v, h);
      }
    };
    Best vcx;
    ask(projects, vcx);
    if (vcx.hit.level <= 2) return Make(vcx, file);

    // 4. CMakeLists.txt
    Best cmake;
    std::vector<const Table*> asked;
    wstring with;
    for (auto& d : builds) with += L'|' + d;
    for (auto& c : cmakes) {
      const bool part = std::any_of(asked.begin(), asked.end(), [&](const Table* t) {
        return std::any_of(t->files.begin(), t->files.end(), [&](const Watch& w) { return IEq(w.path, c); });
      });
      if (part) continue;
      auto l = Load(c, [&] { return ReadCMake(c, builds, network_ ? 32 : 500); }, with);
      if (!l) continue;
      asked.push_back(l->table.get());
      cmake.Take(l, l->table->Find(path));
      if (cmake.hit.level <= 2) return Make(cmake, file);
    }

    // 5. the others
    ask(inner, vcx);
    if (vcx.hit.level <= 2) return Make(vcx, file);
    if (json.hit.level > 4 && !network_ && PathUnder(file, root_)) {
      std::vector<std::pair<wstring, wstring>> others;
      for (auto& p : Below()) others.push_back({p, {}});
      Best other;
      ask(others, other);
      if (other.hit.level == 0) return Make(other, file);
      if (!vcx.from && !cmake.from) vcx = other;
    }

    // 6. something near, or at least of this project
    for (Best* b : {&json, &vcx, &cmake})
      if (b->hit.level <= 3) return Make(*b, file);
    for (Best* b : {&json, &vcx, &cmake, &plain})
      if (b->from) return Make(*b, file);
    return Guess(file, chain);
  }

  const wstring root_, key_;
  const bool network_;
  std::mutex mu_;
  std::unordered_map<wstring, std::pair<std::shared_ptr<const Config>, uint64_t>> files_;  // file -> its answer, when
  std::unordered_map<wstring, Place> places_;
  std::unordered_map<wstring, std::shared_ptr<Loaded>> tables_;  // by path
  std::vector<std::pair<size_t, std::weak_ptr<const Config>>> made_;  // by hash: files built alike share one
  std::vector<wstring> below_;
  uint64_t belowAt_ = 0;
};

std::mutex g_mu;
std::unordered_map<wstring, std::shared_ptr<Workspace>> g_roots;
struct {
  wstring folder, root;
  uint64_t at = 0;
} g_rootOf;  // the last answer of RootOf

// The folder of the project a file belongs to when no folder is open: the outermost of the few above it that has a
// project file, up to where a repository begins.
wstring RootOf(const wstring& file) {
  const wstring own = PathParent(file);
  if (own.empty() || IsNetworkPath(own)) return own;
  wstring best = own, d = own;
  for (int i = 0; i < 10 && d.size() > 3; i++, d = PathParent(d)) {
    bool project = false, repo = false;
    ListDir(d, [&](const WIN32_FIND_DATAW& f) {
      const wstring n = Lower(f.cFileName);
      repo = repo || n == L".git";
      project = project || n == L"compile_commands.json" || n == L"cmakelists.txt" || n.ends_with(L".sln") || n.ends_with(L".slnx") || n.ends_with(L".vcxproj");
      return true;
    });
    if (project || repo) best = d;
    if (repo) break;
  }
  return best;
}
}  // namespace

std::shared_ptr<const Config> ConfigFor(const wstring& root, const wstring& file) {
  wstring r = NormPath(root);
  if (root.empty()) {
    const wstring own = PathParent(file);
    const uint64_t now = NowMs();
    std::unique_lock l(g_mu);
    if (g_rootOf.folder == own && now - g_rootOf.at < 10000) {
      r = g_rootOf.root;
    } else {
      l.unlock();
      r = RootOf(file);
      l.lock();
      g_rootOf = {own, r, now};
    }
  }
  std::shared_ptr<Workspace> w;
  {
    std::lock_guard l(g_mu);
    auto& slot = g_roots[Lower(r)];
    if (!slot) slot = std::make_shared<Workspace>(r);
    w = slot;
    w->used = NowMs();
    while (g_roots.size() > kMaxRoots) {
      auto old = g_roots.end();
      for (auto it = g_roots.begin(); it != g_roots.end(); ++it)
        if (it->second != w && (old == g_roots.end() || it->second->used < old->second->used)) old = it;
      g_roots.erase(old);
    }
  }
  return w->For(NormPath(file));
}

void DropProjectCaches() {
  {
    std::lock_guard l(g_mu);
    std::unordered_map<wstring, std::shared_ptr<Workspace>>().swap(g_roots);
    g_rootOf = {};
  }
  DropDirNames();
  DropToolchains();
}

}  // namespace lang::cpp
