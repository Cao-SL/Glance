// Python: finding modules (see modules.h).
#include "modules.h"

#include "../../textio.h"

namespace lang::py {
namespace {
std::mutex g_mu;
wstring g_stubs, g_home;
std::function<wstring()> g_source;

string ReadSmall(const wstring& path) {
  string t;
  return ReadAll(path, t, 1 << 20) ? t : string();
}

// "home = C:\Python312"
wstring CfgValue(const string& text, std::string_view key) {
  for (size_t at = 0; at < text.size();) {
    size_t e = text.find('\n', at);
    if (e == string::npos) e = text.size();
    const std::string_view line(text.data() + at, e - at);
    const size_t eq = line.find('=');
    if (eq != line.npos) {
      const wstring k = Trim(Widen(line.substr(0, eq)));
      if (Lower(k) == Widen(key)) return Trim(Widen(line.substr(eq + 1)));
    }
    at = e + 1;
  }
  return {};
}

bool HasLib(const wstring& home) { return !home.empty() && IsFile(PathJoin(home, L"Lib\\os.py")); }

// "3.12" as a number to compare
int Version(const wstring& s) {
  int v[2] = {}, n = 0;
  for (size_t i = 0; i < s.size() && n < 2; i++) {
    if (!iswdigit(s[i])) continue;
    while (i < s.size() && iswdigit(s[i])) v[n] = v[n] * 10 + s[i++] - '0';
    n++;
  }
  return v[0] * 1000 + v[1];
}

void EachDir(const wstring& dir, const std::function<void(const wstring&)>& f) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr, 0);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.') f(fd.cFileName);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}

// The interpreter for what has no environment of its own: the newest one that is registered, on the PATH, or where
// installers put it. Looked for once.
wstring Installed() {
  static std::once_flag once;
  static wstring found;
  std::call_once(once, [] {
    if (GetEnvironmentVariableW(L"GLANCE_TEST_NO_PYTHON", nullptr, 0)) return;  // (the regression tests: the same everywhere)
    int best = 0;
    auto take = [&](const wstring& home, int version) {
      if (version > best && version >= 3000 && HasLib(home)) best = version, found = NormPath(home);
    };
    for (HKEY hive : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
      HKEY core;
      if (RegOpenKeyExW(hive, L"Software\\Python\\PythonCore", 0, KEY_READ | KEY_WOW64_64KEY, &core)) continue;
      wchar_t name[128];
      for (DWORD i = 0, n = 128; !RegEnumKeyExW(core, i, name, &n, nullptr, nullptr, nullptr, nullptr); i++, n = 128) {
        wchar_t path[MAX_PATH * 2];
        DWORD size = sizeof path;
        if (!RegGetValueW(core, (wstring(name) + L"\\InstallPath").c_str(), nullptr, RRF_RT_REG_SZ, nullptr, path, &size))
          take(path, Version(name));
      }
      RegCloseKey(core);
    }
    if (best) return;
    auto env = [](const wchar_t* n) {
      wstring v(32767, 0);
      v.resize(GetEnvironmentVariableW(n, v.data(), (DWORD)v.size()));
      return v;
    };
    for (const wstring& p : Split(env(L"PATH"), L';')) {
      const wstring dir = NormPath(Trim(p));
      if (dir.size() < 3 || IsNetworkPath(dir) || Lower(dir).find(L"windowsapps") != wstring::npos) continue;
      if (IsFile(PathJoin(dir, L"python.exe")) && HasLib(dir)) {  // the first one is the one that runs
        found = dir, best = 1;
        return;
      }
    }
    for (const wstring& base : {env(L"LOCALAPPDATA") + L"\\Programs\\Python", env(L"ProgramFiles"), env(L"SystemDrive") + L"\\"})
      EachDir(base, [&](const wstring& n) {
        if (IStarts(n, L"python3")) {
          const wstring v = n.substr(7);  // Python312
          take(PathJoin(base, n), 3000 + _wtoi(v.c_str()));
        }
      });
  });
  return found;
}

// The folder of the standard library's stubs in what was given, or empty.
wstring Stdlib(const wstring& dir) {
  if (dir.empty()) return {};
  if (IsFile(PathJoin(dir, L"builtins.pyi"))) return dir;
  const wstring in = PathJoin(dir, L"stdlib");
  return IsFile(PathJoin(in, L"builtins.pyi")) ? in : wstring();
}
}  // namespace

void SetStubFolder(const wstring& dir) {
  std::lock_guard l(g_mu);
  g_stubs = dir;
}
void SetStubSource(std::function<wstring()> get) {
  std::lock_guard l(g_mu);
  g_source = std::move(get);
}
wstring StubFolder() {
  std::lock_guard l(g_mu);
  if (g_stubs.empty() && g_source) {
    g_stubs = g_source();
    g_source = nullptr;
  }
  return g_stubs;
}
void SetInterpreter(const wstring& home) {
  std::lock_guard l(g_mu);
  g_home = home;
}

Modules::Modules(const wstring& root) : root_(root) {}

int Modules::Kind(const wstring& path) {
  const size_t cut = path.find_last_of(L'\\');
  if (cut == wstring::npos) return 0;
  const wstring dir = path.substr(0, cut);
  auto& l = dirs_[dir];
  if (!l) {
    auto made = std::make_shared<Listing>();
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        const wstring name = fd.cFileName;
        const bool folder = fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        if (folder || name.ends_with(L".py") || name.ends_with(L".pyi") || name.ends_with(L".cfg") || name.ends_with(L".pyw")) made->names[name] = folder ? 2 : 1;
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
    l = std::move(made);
  }
  auto it = l->names.find(path.substr(cut + 1));
  return it == l->names.end() ? 0 : it->second;
}

// name.sub.x below a folder.
Module Modules::In(const wstring& dir, std::string_view name) {
  if (dir.empty() || name.empty()) return {};
  wstring at = dir;
  for (;;) {
    const size_t dot = name.find('.');
    const std::string_view part = name.substr(0, dot);
    if (part.empty()) return {};
    at += L'\\' + Widen(part);
    if (dot == name.npos) break;
    if (Kind(at) != 2) return {};
    name = name.substr(dot + 1);
  }
  Module m;
  const bool folder = Kind(at) == 2;
  if (folder) {
    if (Kind(at + L"\\__init__.pyi") == 1) m.stub = at + L"\\__init__.pyi";
    if (Kind(at + L"\\__init__.py") == 1) m.source = at + L"\\__init__.py";
    if (m) return m;
  }
  if (Kind(at + L".pyi") == 1) m.stub = at + L".pyi";
  if (Kind(at + L".py") == 1) m.source = at + L".py";
  if (!m && folder) m.dir = at;
  return m;
}

const std::vector<wstring>& Modules::RootsOf(const wstring& dir) {
  auto [it, fresh] = roots_.try_emplace(dir);
  if (!fresh) return it->second;
  std::vector<wstring> v;
  auto add = [&](const wstring& d) {
    if (std::find(v.begin(), v.end(), d) == v.end()) v.push_back(d);
  };
  // what the package of the file lies in
  wstring top = dir;
  while (top.size() > 3 && (Kind(top + L"\\__init__.py") || Kind(top + L"\\__init__.pyi"))) top = PathParent(top);
  add(top);
  if (PathUnder(dir, root_)) {
    for (wstring d = dir;; d = PathParent(d)) {
      if (Kind(d + L"\\src") == 2 && !Kind(d + L"\\src\\__init__.py")) add(d + L"\\src");
      if (d.size() <= root_.size() || !PathUnder(d, root_)) break;
      const bool package = Kind(d + L"\\__init__.py") || Kind(d + L"\\__init__.pyi");
      if (!package) add(d);
      // folders the project names: package-dir, where, pythonpath, from, extraPaths
      for (const wchar_t* file : {L"\\pyproject.toml", L"\\setup.cfg", L"\\pyrightconfig.json"}) {
        const string text = IsFile(d + file) ? ReadSmall(d + file) : string();
        for (size_t at = 0; at < text.size();) {
          size_t e = text.find('\n', at);
          if (e == string::npos) e = text.size();
          const std::string_view line(text.data() + at, e - at);
          at = e + 1;
          size_t k = std::string_view::npos;
          for (const char* key : {"package-dir", "package_dir", "where", "pythonpath", "from =", "from=", "extraPaths", "source ="})
            if (k = line.find(key); k != line.npos) break;
          if (k == line.npos) continue;
          string word;
          for (size_t i = line.find_first_of("=:", k); i <= line.size(); i++) {
            const char c = i < line.size() ? line[i] : ' ';
            if (isalnum((uint8_t)c) || c == '_' || c == '-' || c == '.' || c == '/') {
              word += c;
              continue;
            }
            if (word.size() > 1 || (word.size() == 1 && word != ".")) {
              const wstring sub = NormPath(d + L"\\" + Widen(word));
              if (PathUnder(sub, root_) && IsDir(sub)) add(sub);
            }
            word.clear();
          }
        }
      }
    }
    add(root_);
  }
  return roots_[dir] = std::move(v);
}

std::shared_ptr<const Modules::Env> Modules::MakeEnv(const wstring& venv) {
  auto& slot = envs_[venv];
  if (slot) return slot;
  auto e = std::make_shared<Env>();
  wstring home;
  if (!venv.empty()) {
    const wstring site = PathJoin(venv, L"Lib\\site-packages");
    if (IsDir(site)) e->sites.push_back(site);
    const string cfg = ReadSmall(PathJoin(venv, L"pyvenv.cfg"));
    home = CfgValue(cfg, "home");
    if (!home.empty()) home = NormPath(home);
    if (!HasLib(home) && HasLib(venv)) home = venv;  // conda
    if (Lower(CfgValue(cfg, "include-system-site-packages")) == L"true" && HasLib(home)) e->sites.push_back(PathJoin(home, L"Lib\\site-packages"));
  } else {
    {
      std::lock_guard l(g_mu);
      home = g_home;
    }
    if (home.empty()) home = Installed();
    if (HasLib(home)) e->sites.push_back(PathJoin(home, L"Lib\\site-packages"));
  }
  if (!HasLib(home)) home = Installed();
  if (HasLib(home)) e->lib = PathJoin(home, L"Lib");
  std::vector<wstring> sheds{StubFolder()};
  for (const wstring& s : e->sites)
    for (const wchar_t* tool : {L"basedpyright\\dist\\typeshed-fallback", L"mypy\\typeshed", L"jedi\\third_party\\typeshed"}) sheds.push_back(PathJoin(s, tool));
  for (const wstring& s : sheds) {
    e->typeshed = Stdlib(s);
    if (e->typeshed.empty()) continue;
    const wstring extra = PathJoin(PathParent(e->typeshed), L"stubs");
    if (IsDir(extra)) e->extra = extra;
    break;
  }
  return slot = e;
}

std::shared_ptr<const Modules::Env> Modules::EnvOf(const wstring& file) {
  const wstring dir = PathParent(file);
  auto it = venvs_.find(dir);
  if (it != venvs_.end()) return MakeEnv(it->second);
  wstring venv;
  auto is = [&](const wstring& d) { return IsFile(PathJoin(d, L"pyvenv.cfg")) || (IsDir(PathJoin(d, L"conda-meta")) && HasLib(d)); };
  // a file inside of an environment belongs to that
  for (wstring d = dir; venv.empty() && d.size() > 3; d = PathParent(d)) {
    if (d.ends_with(L"\\site-packages") && is(PathParent(PathParent(d)))) venv = PathParent(PathParent(d));
  }
  const bool under = PathUnder(dir, root_);
  for (wstring d = under ? dir : root_; venv.empty(); d = PathParent(d)) {
    for (const wchar_t* n : {L".venv", L"venv", L"env", L".env"})
      if (is(PathJoin(d, n))) {
        venv = PathJoin(d, n);
        break;
      }
    if (d.size() <= root_.size() || !PathUnder(d, root_)) {
      if (venv.empty())
        EachDir(root_, [&](const wstring& n) {
          if (venv.empty() && is(PathJoin(root_, n))) venv = PathJoin(root_, n);
        });
      break;
    }
  }
  venvs_[dir] = venv;
  return MakeEnv(venv);
}

Module Modules::Resolve(const wstring& from, std::string_view name) {
  std::lock_guard l(mu_);
  const wstring dir = PathParent(from);
  const wstring key = dir + L'|' + Widen(name);
  if (auto it = found_.find(key); it != found_.end()) return it->second;
  Module m;
  size_t dots = 0;
  while (dots < name.size() && name[dots] == '.') dots++;
  if (dots) {
    wstring d = dir;
    for (size_t i = 1; i < dots; i++) d = PathParent(d);
    if (dots == name.size()) {
      if (Kind(d + L"\\__init__.pyi")) m.stub = d + L"\\__init__.pyi";
      if (Kind(d + L"\\__init__.py")) m.source = d + L"\\__init__.py";
      if (!m) m.dir = d;
    } else {
      m = In(d, name.substr(dots));
    }
    return found_[key] = m;
  }
  const auto env = EnvOf(from);
  const std::vector<wstring> roots = RootsOf(dir);
  Module spaces;  // a folder without __init__ counts only when nothing else has the name
  auto look = [&](const wstring& where) {
    Module r = In(where, name);
    if (r && r.dir.empty()) return m = r, true;
    if (r && !spaces) spaces = r;
    return false;
  };
  bool done = false;
  const string top(name.substr(0, name.find('.')));
  // typeshed looks up its own things
  if (IsTypeshed(from)) {
    done = look(env->typeshed);
    if (!done) m = In(env->lib, name), done = m && m.dir.empty();
  }
  if (!done) {
    const wstring local = PathJoin(root_, L"typings");
    if (Kind(local) == 2) done = look(local);
  }
  for (size_t i = 0; !done && i < roots.size(); i++) {
    if (roots[i] == env->lib) continue;
    done = look(roots[i]);
  }
  if (!done && (!env->typeshed.empty() || !env->lib.empty())) {
    // (os.path is a module that os puts there)
    const string file(name == "os.path" ? "ntpath" : name);
    Module a = env->typeshed.empty() ? Module() : In(env->typeshed, file), b = env->lib.empty() ? Module() : In(env->lib, file);
    if (a.stub.empty() && !b.source.empty()) done = true, m = b;
    else if (!a.stub.empty()) done = true, m = a, m.source = b.source;
  }
  for (size_t i = 0; !done && i < env->sites.size(); i++) {
    const wstring& s = env->sites[i];
    done = look(s);
    const wstring stubs = s + L'\\' + Widen(top) + L"-stubs";
    if ((!done || m.stub.empty()) && Kind(stubs) == 2) {
      const Module r = name.size() == top.size() ? Module{Kind(stubs + L"\\__init__.pyi") ? stubs + L"\\__init__.pyi" : wstring(), {}, {}}
                                                 : In(stubs, name.substr(top.size() + 1));
      if (!r.stub.empty()) m.stub = r.stub, m.dir.clear(), done = true;
    }
  }
  if ((!done || m.stub.empty()) && !env->extra.empty() && (m.source.empty() || IsLibrary(m.source))) {
    if (!listedDists_) {
      listedDists_ = true;
      EachDir(env->extra, [&](const wstring& d) {
        const wstring in = PathJoin(env->extra, d);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((in + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
          wstring n = fd.cFileName;
          if (n[0] == L'.' || n[0] == L'@') continue;
          if (n.ends_with(L".pyi")) n.resize(n.size() - 4);
          distOf_[Narrow(n)].push_back(in);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
      });
    }
    // only for packages that are not there, or have no types: py.typed says that the source has them
    bool typed = false;
    if (done)
      for (const wstring& s : env->sites) typed = typed || Kind(s + L'\\' + Widen(top)) != 2 || IsFile(s + L'\\' + Widen(top) + L"\\py.typed");
    if (!typed)
      if (auto it = distOf_.find(top); it != distOf_.end())
        for (const wstring& d : it->second)
          if (const Module r = In(d, name); !r.stub.empty()) {
            m.stub = r.stub, m.dir.clear(), done = true;
            break;
          }
  }
  if (!done) done = look(dir);  // beside the file, as for scripts and Python 2
  if (!done) m = spaces;
  return found_[key] = m;
}

Module Modules::Sub(const wstring& dir, std::string_view name) {
  std::lock_guard l(mu_);
  return In(dir, name);
}

std::vector<string> Modules::List(const wstring& dir) {
  std::lock_guard l(mu_);
  std::vector<string> v;
  Kind(dir + L"\\x");
  for (auto& [name, kind] : dirs_[dir]->names) {
    wstring n = name;
    if (n.starts_with(L"__") || n.find(L'-') != n.npos) continue;
    if (kind == 1) {
      if (n.ends_with(L".py")) n.resize(n.size() - 3);
      else if (n.ends_with(L".pyi")) n.resize(n.size() - 4);
      else continue;
    }
    if (n.find(L'.') == n.npos) v.push_back(Narrow(n));
  }
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
  return v;
}

std::vector<string> Modules::Top(const wstring& from) {
  std::lock_guard l(mu_);
  std::vector<string> v;
  const auto env = EnvOf(from);
  std::vector<wstring> dirs = RootsOf(PathParent(from));
  dirs.push_back(env->typeshed.empty() ? env->lib : env->typeshed);
  dirs.insert(dirs.end(), env->sites.begin(), env->sites.end());
  for (const wstring& d : dirs)
    if (!d.empty())
      for (string& n : List(d))
        if (n != "site-packages") v.push_back(std::move(n));
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
  return v;
}

wstring Modules::SourceOf(const wstring& stub) {
  if (!stub.ends_with(L".pyi")) return {};
  std::lock_guard l(mu_);
  const wstring beside = stub.substr(0, stub.size() - 1);
  if (Kind(beside) == 1) return beside;
  const auto env = EnvOf(root_ + L"\\x");
  auto as = [&](const wstring& base, const wstring& below) -> wstring {
    const wstring rel = below.substr(0, below.size() - 4);  // without .pyi
    const wstring at = PathJoin(base, rel);
    if (Kind(at + L".py") == 1) return at + L".py";
    if (Kind(at) == 2 && Kind(at + L"\\__init__.py") == 1) return at + L"\\__init__.py";
    if (rel.ends_with(L"\\__init__") && Kind(at.substr(0, at.size() - 9) + L".py") == 1) return at.substr(0, at.size() - 9) + L".py";
    return {};
  };
  for (auto& [_, e] : envs_) {
    if (!e->typeshed.empty() && PathUnder(stub, e->typeshed)) {
      if (e->lib.empty()) continue;
      return as(e->lib, PathRel(stub, e->typeshed));
    }
    if (!e->extra.empty() && PathUnder(stub, e->extra)) {
      wstring rel = PathRel(stub, e->extra);
      rel = rel.substr(rel.find(L'\\') + 1);
      for (const wstring& s : e->sites)
        if (wstring r = as(s, rel); !r.empty()) return r;
      continue;
    }
    for (const wstring& s : e->sites)
      if (PathUnder(stub, s)) {
        wstring rel = PathRel(stub, s);
        const size_t cut = rel.find(L"-stubs\\");
        if (cut == wstring::npos) return {};
        return as(s, rel.erase(cut, 6));
      }
  }
  return {};
}

bool Modules::IsTypeshed(const wstring& path) const {
  std::lock_guard l(mu_);
  for (auto& [_, e] : envs_)
    if (e && !e->typeshed.empty() && PathUnder(path, e->typeshed)) return true;
  return false;
}

bool Modules::IsLibrary(const wstring& path) const {
  std::lock_guard l(mu_);
  if (path.find(L"\\site-packages\\") != wstring::npos) return true;
  for (auto& [_, e] : envs_) {
    if (!e) continue;
    if ((!e->typeshed.empty() && PathUnder(path, e->typeshed)) || (!e->extra.empty() && PathUnder(path, e->extra)) || (!e->lib.empty() && PathUnder(path, e->lib)))
      return true;
  }
  return false;
}

wstring Modules::Builtins(const wstring& from) {
  std::lock_guard l(mu_);
  const auto env = EnvOf(from);
  return env->typeshed.empty() ? wstring() : env->typeshed + L"\\builtins.pyi";
}

}  // namespace lang::py
