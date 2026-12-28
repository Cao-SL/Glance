// Module resolution (see modules.h).
#include "modules.h"

#include "../../textio.h"

namespace lang::ts {

// ---------------------------------------------------------------- JSON
namespace {
struct JsonReader {
  std::string_view t;
  size_t p = 0;
  int left = 200000;  // values

  void Blank() {
    for (; p < t.size(); p++) {
      if (t[p] == '/' && p + 1 < t.size() && t[p + 1] == '/') {
        while (p < t.size() && t[p] != '\n') p++;
      } else if (t[p] == '/' && p + 1 < t.size() && t[p + 1] == '*') {
        p = std::min(t.find("*/", p + 2), t.size() - 2) + 1;
      } else if ((uint8_t)t[p] > ' ' && (uint8_t)t[p] != 0xEF && (uint8_t)t[p] != 0xBB && (uint8_t)t[p] != 0xBF && t[p] != ',') {
        break;
      }
    }
  }
  string Str() {
    string o;
    for (p++; p < t.size() && t[p] != '"'; p++) {
      if (t[p] == '\\' && p + 1 < t.size()) {
        const char c = t[++p];
        o += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : c;
        if (c == 'u' && p + 4 < t.size()) {
          const unsigned v = (unsigned)strtoul(string(t.substr(p + 1, 4)).c_str(), nullptr, 16);
          o.pop_back(), p += 4;
          if (v < 0x80) o += (char)v;
          else if (v < 0x800) o += (char)(0xC0 | v >> 6), o += (char)(0x80 | (v & 63));
          else o += (char)(0xE0 | v >> 12), o += (char)(0x80 | (v >> 6 & 63)), o += (char)(0x80 | (v & 63));
        }
      } else {
        o += t[p];
      }
    }
    p++;
    return o;
  }
  Json Value(int depth) {
    Json j;
    Blank();
    if (p >= t.size() || depth > 60 || --left < 0) return p = t.size(), j;
    const char c = t[p];
    if (c == '"') {
      j.kind = Json::String, j.s = Str();
    } else if (c == '{' || c == '[') {
      j.kind = c == '{' ? Json::Object : Json::Array;
      const char close = c == '{' ? '}' : ']';
      for (p++;;) {
        Blank();
        if (p >= t.size()) break;
        if (t[p] == '}' || t[p] == ']') {
          p += t[p] == close;
          break;
        }
        string key;
        if (c == '{') {
          if (t[p] != '"') {
            p++;
            continue;
          }
          key = Str();
          Blank();
          if (p < t.size() && t[p] == ':') p++;
        }
        const size_t at = p;
        j.v.emplace_back(std::move(key), Value(depth + 1));
        if (p == at) p++;
      }
    } else {
      const size_t b = p;
      while (p < t.size() && (isalnum((uint8_t)t[p]) || t[p] == '-' || t[p] == '+' || t[p] == '.')) p++;
      const std::string_view w = t.substr(b, p - b);
      if (w == "true" || w == "false") j.kind = Json::Bool, j.b = w == "true";
      else if (!w.empty() && w != "null") j.kind = Json::Number, j.s = w;
    }
    return j;
  }
};

string Low(string s) {
  for (auto& c : s)
    if (c >= 'A' && c <= 'Z') c += 32;
  return s;
}

constexpr uint64_t kMissing = 2000;  // ms

std::mutex g_libMu;
std::function<wstring()> g_libSource;
wstring g_lib;

bool Ends(const wstring& p, const wchar_t* e) {
  const size_t n = wcslen(e);
  return p.size() >= n && !_wcsicmp(p.c_str() + p.size() - n, e);
}
wstring Cut(const wstring& p, size_t n) { return p.substr(0, p.size() - n); }

// The path itself, or where a link leads: packages of a monorepo are linked into node_modules.
wstring Real(const wstring& dir) {
  const DWORD a = GetFileAttributesW(dir.c_str());
  if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_REPARSE_POINT)) return dir;
  HANDLE h = CreateFileW(dir.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) return dir;
  wchar_t buf[2048];
  const DWORD n = GetFinalPathNameByHandleW(h, buf, 2048, 0);
  CloseHandle(h);
  if (!n || n >= 2048) return dir;
  wstring r = buf;
  if (r.starts_with(L"\\\\?\\UNC\\")) return L"\\\\" + r.substr(8);
  return r.starts_with(L"\\\\?\\") ? r.substr(4) : r;
}

bool Condition(const string& k, bool require) {
  return k == "types" || k.starts_with("types@") || k == "default" || k == "node" || k == "module" || k == (require ? "require" : "import");
}

// `s` against a pattern with one '*' (or none): what the star stands for.
bool Match(std::string_view pattern, std::string_view s, std::string_view& star) {
  const size_t at = pattern.find('*');
  if (at == pattern.npos) return star = {}, pattern == s;
  if (s.size() + 1 < pattern.size() || !s.starts_with(pattern.substr(0, at)) || !s.ends_with(pattern.substr(at + 1))) return false;
  star = s.substr(at, s.size() + 1 - pattern.size());
  return true;
}
}  // namespace

wstring LibFolder() {
  std::lock_guard l(g_libMu);
  if (g_lib.empty() && g_libSource) {
    const wstring dir = std::exchange(g_libSource, nullptr)();
    g_lib = dir.empty() ? dir : NormPath(dir);
  }
  return g_lib;
}
void SetLibSource(std::function<wstring()> get) {
  std::lock_guard l(g_libMu);
  g_libSource = std::move(get);
}
void SetLibFolder(const wstring& dir) {
  std::lock_guard l(g_libMu);
  g_lib = dir.empty() ? dir : NormPath(dir);
}

const Json* Json::Get(std::string_view key) const {
  if (kind == Object)
    for (auto& [k, x] : v)
      if (k == key) return &x;
  return nullptr;
}
Json Json::Parse(std::string_view text) { return JsonReader{text}.Value(0); }
Json Json::Load(const wstring& path) {
  string raw, text;
  if (!IsFile(path) || !ReadAll(path, raw, 4 << 20) || !DecodeText(raw, text)) return {};
  return Parse(text);
}

// ---------------------------------------------------------------- tsconfig.json
std::shared_ptr<const Options> Modules::Config(const wstring& path, int depth) {
  auto& slot = configs_[Lower(path)];
  if (slot) return slot;
  auto o = std::make_shared<Options>();
  slot = o;  // two that extend each other end here
  const Json j = Json::Load(path);
  const wstring dir = PathParent(path);
  auto parent = [&](const string& name) {
    wstring p;
    if (name.starts_with(".") || (name.size() > 1 && name[1] == ':') || name.starts_with("/")) {
      p = FullPath(PathJoin(dir, Widen(name)));
      if (!IsFile(p)) p += L".json";
    } else {  // of a package: "@tsconfig/node20/tsconfig.json"
      for (wstring d = dir; !d.empty(); d = PathParent(d)) {
        wstring q = PathJoin(PathJoin(d, L"node_modules"), NormPath(Widen(name)));
        for (const wchar_t* e : {L"", L".json", L"\\tsconfig.json"})
          if (IsFile(q + e)) {
            p = q + e;
            break;
          }
        if (!p.empty() || PathParent(d) == d) break;
      }
    }
    if (p.empty() || depth > 12 || !IsFile(p)) return;
    const Options b = *Config(p, depth + 1);
    const wstring config = o->config;
    *o = b;
    o->config = config;
  };
  if (const Json* e = j.Get("extends")) {
    if (e->kind == Json::String) parent(e->s);
    for (auto& [_, x] : e->v)
      if (x.kind == Json::String) parent(x.s);
  }
  o->config = path;
  const Json* c = j.Get("compilerOptions");
  if (!c) return o;
  auto flag = [&](const char* k, bool& out) {
    if (const Json* x = c->Get(k); x && x->kind == Json::Bool) out = x->b;
  };
  auto strings = [&](const char* k, std::vector<string>& out) {
    if (const Json* x = c->Get(k); x && x->kind == Json::Array) {
      out.clear();
      for (auto& [_, y] : x->v)
        if (y.kind == Json::String) out.push_back(y.s);
      return true;
    }
    return false;
  };
  auto abs = [&](const string& p) { return FullPath(PathJoin(dir, NormPath(Widen(p)))); };
  flag("strict", o->strict);
  if (c->Get("strict")) o->strictNull = o->strict;
  flag("strictNullChecks", o->strictNull);
  flag("esModuleInterop", o->interop);
  flag("noLib", o->noLib);
  if (strings("types", o->types)) o->allTypes = std::find(o->types.begin(), o->types.end(), "*") != o->types.end();
  if (strings("lib", o->lib))
    for (auto& l : o->lib) l = Low(l);
  if (const Json* x = c->Get("target")) o->target = Low(x->s);
  if (const Json* x = c->Get("jsxImportSource")) o->jsxSource = x->s;
  if (const Json* x = c->Get("baseUrl")) o->baseUrl = abs(x->s);
  if (const Json* x = c->Get("paths")) {
    o->paths.clear();
    const wstring base = o->baseUrl.empty() ? dir : o->baseUrl;
    for (auto& [k, l] : x->v) {
      std::vector<wstring> to;
      for (auto& [_, y] : l.v)
        if (y.kind == Json::String) to.push_back(FullPath(PathJoin(base, NormPath(Widen(y.s)))));
      o->paths.push_back({k, std::move(to)});
    }
  }
  std::vector<string> roots;
  if (strings("rootDirs", roots)) {
    o->rootDirs.clear();
    for (auto& r : roots) o->rootDirs.push_back(abs(r));
  }
  return o;
}

std::shared_ptr<const Options> Modules::OptionsOf(const wstring& file) {
  std::lock_guard l(mu_);
  const wstring dir = PathParent(file);
  if (auto it = byDir_.find(dir); it != byDir_.end()) return it->second;
  std::shared_ptr<const Options> r;
  for (wstring d = dir; !d.empty() && !r; d = PathParent(d)) {
    for (const wchar_t* n : {L"tsconfig.json", L"jsconfig.json"}) {
      const wstring p = PathJoin(d, n);
      if (!IsFile(p)) continue;
      r = Config(p, 0);
      const Json j = Json::Load(p);
      const Json* files = j.Get("files");
      const Json* refs = j.Get("references");
      if (files && files->v.empty() && refs) {  // only points at others: the one that covers the file
        std::shared_ptr<const Options> first;
        for (auto& [_, x] : refs->v) {
          const Json* pp = x.Get("path");
          if (!pp) continue;
          wstring q = FullPath(PathJoin(d, NormPath(Widen(pp->s))));
          if (IsDir(q)) q = PathJoin(q, L"tsconfig.json");
          if (!IsFile(q)) continue;
          const Json k = Json::Load(q);
          bool covers = false;
          if (const Json* inc = k.Get("include"))
            for (auto& [_2, i] : inc->v) {
              string s = i.s.substr(0, i.s.find('*'));
              covers = covers || PathUnder(file, FullPath(PathJoin(PathParent(q), NormPath(Widen(s)))));
            }
          if (covers || !first) first = Config(q, 0);
          if (covers) break;
        }
        if (first) r = first;
      }
      break;
    }
    if (PathParent(d) == d) break;
  }
  if (!r) r = std::make_shared<Options>();
  byDir_[dir] = r;
  return r;
}

// ---------------------------------------------------------------- files and packages
bool Modules::IsSource(const wstring& path) {
  for (const wchar_t* e : {L".ts", L".tsx", L".js", L".jsx", L".mts", L".cts", L".mjs", L".cjs"})
    if (Ends(path, e)) return IsFile(path);
  return false;
}

wstring Modules::AsFile(const wstring& path, Want want) {
  static const wchar_t* const ts[] = {L".ts", L".tsx", L".d.ts"};
  auto has = [&](const wstring& p) { return IsSource(p); };
  // "./x.js" is written for x.ts; the file of that name comes last
  static const struct {
    const wchar_t *js, *a, *b, *d;
  } kMap[] = {{L".js", L".ts", L".tsx", L".d.ts"}, {L".jsx", L".tsx", L".ts", L".d.ts"},
              {L".mjs", L".mts", nullptr, L".d.mts"}, {L".cjs", L".cts", nullptr, L".d.cts"}};
  for (auto& m : kMap) {
    if (!Ends(path, m.js)) continue;
    const wstring base = Cut(path, wcslen(m.js));
    for (const wchar_t* e : {m.a, m.b, m.d})
      if (e && has(base + e)) return base + e;
    if (want == Any && has(path)) return path;
  }
  for (const wchar_t* e : {L".ts", L".tsx", L".mts", L".cts"})
    if (Ends(path, e) && has(path)) return path;
  for (const wchar_t* e : ts)
    if (has(path + e)) return path + e;
  if (want == Any && Ends(path, L".d.ts") && has(Cut(path, 5) + L".js")) return Cut(path, 5) + L".js";  // a package without its declarations
  if (want == Any)
    for (const wchar_t* e : {L".js", L".jsx", L".mjs", L".cjs"})
      if (has(path + e)) return path + e;
  return {};
}

std::shared_ptr<const Json> Modules::PackageJson(const wstring& dir) {
  auto [it, fresh] = packages_.try_emplace(dir);
  if (fresh) {
    Json j = Json::Load(PathJoin(dir, L"package.json"));
    if (j.kind == Json::Object) it->second = std::make_shared<Json>(std::move(j));
  }
  return it->second;
}

wstring Modules::AsFolder(const wstring& path, Want want, bool require) {
  if (!IsDir(path)) return {};
  if (auto pkg = PackageJson(path)) {
    for (const char* k : {"typings", "types", "main"}) {
      const Json* x = pkg->Get(k);
      if (!x || x->kind != Json::String || x->s.empty()) continue;
      const wstring p = FullPath(PathJoin(path, NormPath(Widen(x->s))));
      wstring r = AsFile(p, want);
      if (r.empty() && p != path && IsDir(p)) r = AsFile(PathJoin(p, L"index"), want);
      if (!r.empty()) return r;
    }
  }
  return AsFile(PathJoin(path, L"index"), want);
}

wstring Modules::Target(const Json& t, const wstring& dir, std::string_view star, Want want, bool require, int depth) {
  if (depth > 12) return {};
  if (t.kind == Json::String) {
    if (!t.s.starts_with("./")) return {};
    string s = t.s;
    for (size_t at = 0; (at = s.find('*', at)) != s.npos; at += star.size()) s.replace(at, 1, star);
    return AsFile(FullPath(PathJoin(dir, NormPath(Widen(s)))), want);
  }
  for (auto& [k, x] : t.v) {
    if (t.kind == Json::Object && !Condition(k, require)) continue;
    if (wstring r = Target(x, dir, star, want, require, depth + 1); !r.empty()) return r;
  }
  return {};
}

wstring Modules::Exports(const Json& e, const wstring& dir, const string& sub, Want want, bool require) {
  const string key = sub.empty() ? "." : "./" + sub;
  if (e.kind != Json::Object || e.v.empty() || e.v[0].first.empty() || e.v[0].first[0] != '.')
    return sub.empty() ? Target(e, dir, {}, want, require, 0) : wstring();
  const Json* best = nullptr;
  std::string_view star;
  size_t len = 0;
  for (auto& [k, x] : e.v) {
    std::string_view st;
    if (k == key) return Target(x, dir, {}, want, require, 0);
    if (k.find('*') != k.npos && Match(k, key, st) && k.find('*') + 1 > len) best = &x, star = st, len = k.find('*') + 1;
  }
  return best ? Target(*best, dir, star, want, require, 0) : wstring();
}

// The package in the folder `dir`, or a file in it. `source`: one of the workspace, whose output may not be built yet.
wstring Modules::Package(const wstring& at, std::string_view sub, Want want, bool require, bool source) {
  if (!IsDir(at)) return {};
  const wstring dir = Real(at);
  auto pkg = PackageJson(dir);
  wstring r;
  if (pkg) {
    if (const Json* e = pkg->Get("exports"); e && e->kind != Json::Null) {
      r = Exports(*e, dir, string(sub), want, require);
      if (!r.empty() || !source) return r;
    }
    if (const Json* tv = pkg->Get("typesVersions"); tv && want == Types)
      for (auto& [_, m] : tv->v) {
        for (auto& [k, l] : m.v) {
          std::string_view star;
          if (!Match(k, sub.empty() ? std::string_view("index") : sub, star)) continue;
          for (auto& [_2, x] : l.v) {
            string s = x.s;
            if (size_t a = s.find('*'); a != s.npos) s.replace(a, 1, star);
            r = AsFile(FullPath(PathJoin(dir, NormPath(Widen(s)))), want);
            if (!r.empty()) return r;
          }
        }
        break;
      }
  }
  if (!sub.empty()) {
    r = Local(FullPath(PathJoin(dir, NormPath(Widen(sub)))), want, require);
    if (r.empty() && source) r = Local(FullPath(PathJoin(PathJoin(dir, L"src"), NormPath(Widen(sub)))), want, require);
    return r;
  }
  r = AsFolder(dir, want, require);
  if (r.empty() && source)
    for (const wchar_t* s : {L"src\\index", L"src\\main", L"lib\\index"})
      if (r = AsFile(PathJoin(dir, s), want); !r.empty()) break;
  return r;
}

void Modules::Packages() {
  if (listed_) return;
  listed_ = true;
  std::vector<string> globs;
  const wstring& root = root_;
  if (auto pkg = PackageJson(root)) {
    const Json* w = pkg->Get("workspaces");
    if (w && w->kind == Json::Object) w = w->Get("packages");
    if (w)
      for (auto& [_, x] : w->v) globs.push_back(x.s);
  }
  string raw, text;
  if (const wstring y = PathJoin(root, L"pnpm-workspace.yaml"); IsFile(y) && ReadAll(y, raw, 1 << 20) && DecodeText(raw, text)) {
    bool in = false;
    for (size_t p = 0; p < text.size();) {
      size_t e = std::min(text.find('\n', p), text.size());
      string line = text.substr(p, e - p);
      p = e + 1;
      if (line.starts_with("packages:")) in = true;
      else if (size_t d = line.find("- "); in && d != line.npos) {
        string g = line.substr(d + 2);
        g.erase(std::remove_if(g.begin(), g.end(), [](char c) { return c == '\'' || c == '"' || c == '\r' || c == ' '; }), g.end());
        globs.push_back(g);
      } else if (!line.empty() && line[0] != ' ' && line[0] != '#' && line[0] != '\r') {
        in = false;
      }
    }
  }
  int left = 3000;  // folders
  std::function<void(const wstring&, int)> add = [&](const wstring& d, int deep) {
    if (--left < 0) return;
    if (auto pkg = PackageJson(d))
      if (const Json* n = pkg->Get("name"); n && !n->s.empty()) own_.emplace(n->s, d);
    if (deep <= 0) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(PathJoin(d, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
      if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.' && _wcsicmp(fd.cFileName, L"node_modules"))
        add(PathJoin(d, fd.cFileName), deep - 1);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  };
  for (auto& g : globs) {
    if (g.empty() || g[0] == '!') continue;
    const size_t star = g.find('*');
    string base = g.substr(0, star);
    if (base.starts_with("./")) base = base.substr(2);
    while (!base.empty() && base.back() == '/') base.pop_back();
    const wstring d = base.empty() ? root : PathJoin(root, NormPath(Widen(base)));
    if (IsDir(d)) add(d, star == g.npos ? 0 : g.find("**") != g.npos ? 4 : 1);
  }
}

// Is it a CommonJS file for sure: .cjs, .cts, or in a package that says so?
bool Modules::CommonJs(const wstring& file) {
  if (Ends(file, L".cjs") || Ends(file, L".cts")) return true;
  if (Ends(file, L".mjs") || Ends(file, L".mts")) return false;
  for (wstring d = PathParent(file); !d.empty(); d = PathParent(d)) {
    if (auto pkg = PackageJson(d)) {
      const Json* t = pkg->Get("type");
      return t && t->s == "commonjs";
    }
    if (PathParent(d) == d) break;
  }
  return false;
}

wstring Modules::Find(const wstring& from, const string& spec, bool require) {
  const wstring dir = PathParent(from);
  const wstring w = NormPath(Widen(spec));
  if (spec[0] == '.' && (spec.size() == 1 || spec[1] == '/' || spec[1] == '.')) {
    const wstring p = FullPath(PathJoin(dir, w));
    const bool folder = spec.back() == '/' || spec == "." || spec == ".." || spec.ends_with("/..") || spec.ends_with("/.");
    wstring r = folder ? AsFolder(p, Any, require) : Local(p, Any, require);
    if (r.empty())
      for (auto& a : OptionsOf(from)->rootDirs) {
        if (!PathUnder(p, a)) continue;
        for (auto& b : OptionsOf(from)->rootDirs)
          if (r = Local(FullPath(PathJoin(b, PathRel(p, a))), Any, require); !r.empty()) return r;
      }
    return r;
  }
  if (spec[0] == '/' || (spec.size() > 1 && spec[1] == ':')) return Local(FullPath(w), Any, require);
  const auto opt = OptionsOf(from);
  if (!opt->paths.empty()) {
    const std::vector<wstring>* best = nullptr;
    std::string_view star;
    size_t len = 0;
    for (auto& [k, to] : opt->paths) {
      std::string_view s;
      const size_t n = k.find('*') == k.npos ? 1000000 : k.find('*') + 1;
      if (n > len && Match(k, spec, s)) best = &to, star = s, len = n;
    }
    if (best)
      for (wstring p : *best) {
        if (size_t a = p.find(L'*'); a != p.npos) p.replace(a, 1, NormPath(Widen(star)));
        if (wstring r = Local(p, Any, require); !r.empty()) return r;
      }
  }
  if (!opt->baseUrl.empty())
    if (wstring r = Local(PathJoin(opt->baseUrl, w), Any, require); !r.empty()) return r;

  size_t cut = spec.find('/');
  if (spec[0] == '@' && cut != spec.npos) cut = spec.find('/', cut + 1);
  const string name = spec.substr(0, cut), sub = cut == spec.npos ? "" : spec.substr(cut + 1);
  if (spec[0] == '#') {  // "imports" of the package itself
    for (wstring d = dir; !d.empty(); d = PathParent(d)) {
      if (auto pkg = PackageJson(d)) {
        if (const Json* im = pkg->Get("imports"))
          for (auto& [k, x] : im->v) {
            std::string_view s;
            if (Match(k, spec, s))
              if (wstring r = Target(x, d, s, Any, require, 0); !r.empty()) return r;
          }
        break;
      }
      if (PathParent(d) == d) break;
    }
    return {};
  }
  string mangled = name;
  if (name[0] == '@')
    if (size_t s = name.find('/'); s != name.npos) mangled = name.substr(1, s - 1) + "__" + name.substr(s + 1);
  std::vector<wstring> dirs;
  for (wstring d = dir; !d.empty(); d = PathParent(d)) {
    if (_wcsicmp(PathName(d).c_str(), L"node_modules"))
      if (wstring n = PathJoin(d, L"node_modules"); IsDir(n)) dirs.push_back(n);
    if (auto pkg = PackageJson(d))  // a package can name itself
      if (const Json* n = pkg->Get("name"); n && n->s == name && pkg->Get("exports"))
        if (wstring r = Package(d, sub, Any, require, true); !r.empty()) return r;
    if (PathParent(d) == d) break;
  }
  for (Want want : {Types, Any})
    for (auto& n : dirs) {
      if (wstring r = Package(PathJoin(n, NormPath(Widen(name))), sub, want, require); !r.empty()) return r;
      if (want == Types)
        if (wstring r = Package(PathJoin(PathJoin(n, L"@types"), NormPath(Widen(mangled))), sub, want, require); !r.empty()) return r;
    }
  Packages();
  if (auto it = own_.find(name); it != own_.end()) return Package(it->second, sub, Any, require, true);
  return {};
}

wstring Modules::Resolve(const wstring& from, std::string_view spec, bool require) {
  if (spec.empty() || spec.size() > 400) return {};
  std::lock_guard l(mu_);
  if (!require && spec[0] != '.') require = CommonJs(from);
  const wstring key = PathParent(from) + (require ? L"|r|" : L"|i|") + Widen(spec);
  if (auto it = found_.find(key); it != found_.end() && (!it->second.path.empty() || NowMs() - it->second.at < kMissing)) return it->second.path;
  if (found_.size() > 5000) found_.clear();
  wstring r = Find(from, string(spec), require);
  found_[key] = {r, NowMs()};
  return r;
}

wstring Modules::ResolveTypes(const wstring& from, std::string_view name) {
  if (name.empty() || name.size() > 400) return {};
  std::lock_guard l(mu_);
  const wstring key = PathParent(from) + L"|t|" + Widen(name);
  if (auto it = found_.find(key); it != found_.end()) return it->second.path;
  wstring r;
  const wstring w = NormPath(Widen(name));
  for (wstring d = PathParent(from); !d.empty() && r.empty(); d = PathParent(d)) {
    r = AsFolder(PathJoin(d, L"node_modules\\@types\\" + w), Types, false);
    if (PathParent(d) == d) break;
  }
  if (r.empty()) r = Find(from, string(name), false);
  found_[key] = {r, NowMs()};
  return r;
}

wstring Modules::LibDir(const wstring& file) {
  std::lock_guard l(mu_);
  const wstring dir = PathParent(file);
  if (auto it = libs_.find(dir); it != libs_.end()) return it->second;
  wstring r;
  for (wstring d = dir; !d.empty() && r.empty(); d = PathParent(d)) {
    const wstring p = PathJoin(d, L"node_modules\\typescript\\lib");
    if (IsFile(PathJoin(p, L"lib.es5.d.ts"))) r = Real(PathParent(p)) + L"\\lib";
    if (PathParent(d) == d) break;
  }
  if (r.empty()) r = LibFolder();
  return libs_[dir] = r;
}

std::shared_ptr<const std::vector<wstring>> Modules::AllTypes(const wstring& file) {
  std::lock_guard l(mu_);
  const wstring dir = PathParent(file);
  if (auto it = allTypes_.find(dir); it != allTypes_.end()) return it->second;
  auto r = std::make_shared<std::vector<wstring>>();
  std::unordered_set<wstring> seen;
  for (wstring d = dir; !d.empty(); d = PathParent(d)) {
    const wstring types = PathJoin(d, L"node_modules\\@types");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(PathJoin(types, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr, 0);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.' || !seen.insert(fd.cFileName).second) continue;
        if (wstring p = AsFolder(Real(PathJoin(types, fd.cFileName)), Types, false); !p.empty() && r->size() < 400) r->push_back(p);
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
    if (PathParent(d) == d) break;
  }
  return allTypes_[dir] = r;
}

}  // namespace lang::ts
