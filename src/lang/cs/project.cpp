// Reads .csproj files (see project.h). No XML library: a tolerant scan for elements and attributes is enough.
#include "project.h"

#include "../../textio.h"

namespace lang::cs {
namespace {

struct Xml {  // the elements of a file in order: name, attributes, and the text directly behind the start tag
  struct Element {
    std::string_view name, attrs, text;
  };
  string data;
  std::vector<Element> all;

  static bool NameChar(char c) { return isalnum((unsigned char)c) || c == '_' || c == '.' || c == ':' || c == '-'; }

  bool Load(const wstring& path) {
    string raw;
    if (!ReadAll(path, raw, 4 << 20) || !DecodeText(raw, data)) return false;
    std::string_view s = data;
    size_t i = 0;
    while ((i = s.find('<', i)) != s.npos) {
      if (s.compare(i, 4, "<!--") == 0) {
        i = s.find("-->", i);
        if (i == s.npos) break;
        continue;
      }
      size_t a = i + 1, b = a;
      while (b < s.size() && NameChar(s[b])) b++;
      if (b == a) {
        i = a;
        continue;
      }
      size_t e = b;
      char quote = 0;
      for (; e < s.size() && (quote || s[e] != '>'); e++)
        if (quote ? s[e] == quote : s[e] == '"' || s[e] == '\'') quote = quote ? 0 : s[e];
      if (e >= s.size()) break;
      size_t t = std::min(s.find('<', e), s.size());
      all.push_back({s.substr(a, b - a), s.substr(b, e - b), s.substr(e + 1, t - e - 1)});
      i = e + 1;
    }
    return true;
  }

  static string Clean(std::string_view v) {
    while (!v.empty() && isspace((unsigned char)v.front())) v.remove_prefix(1);
    while (!v.empty() && isspace((unsigned char)v.back())) v.remove_suffix(1);
    string out(v);
    static const std::pair<const char*, const char*> kEntities[] = {
        {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&amp;", "&"}};
    for (auto& [from, to] : kEntities)
      for (size_t p = 0; (p = out.find(from, p)) != string::npos; p++) out.replace(p, strlen(from), to);
    return out;
  }

  static string Attr(const Element& e, std::string_view name) {
    std::string_view s = e.attrs;
    for (size_t i = 0; (i = s.find(name, i)) != s.npos; i += name.size()) {
      if (i && NameChar(s[i - 1])) continue;
      size_t k = i + name.size();
      while (k < s.size() && isspace((unsigned char)s[k])) k++;
      if (k >= s.size() || s[k] != '=') continue;
      k++;
      while (k < s.size() && isspace((unsigned char)s[k])) k++;
      if (k >= s.size() || (s[k] != '"' && s[k] != '\'')) continue;
      size_t z = s.find(s[k], k + 1);
      if (z == s.npos) return {};
      return Clean(s.substr(k + 1, z - k - 1));
    }
    return {};
  }
};

uint64_t FileStamp(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
  return ((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime) * 31 + d.nFileSizeLow + 1;
}

bool True(const string& v) { return v.size() == 6 ? _stricmp(v.c_str(), "enable") == 0 : _stricmp(v.c_str(), "true") == 0; }

std::vector<string> SplitList(const string& v) {
  std::vector<string> out;
  for (size_t i = 0; i <= v.size();) {
    size_t z = std::min(v.find(';', i), v.size());
    string s = Xml::Clean(std::string_view(v).substr(i, z - i));
    if (!s.empty()) out.push_back(std::move(s));
    i = z + 1;
  }
  return out;
}

struct Reader {
  Project& p;
  bool implicitUsings = false, wpf = false, forms = false;

  // "..\Lib\Lib.csproj" as written, relative to the project
  wstring Abs(string v) {
    static const std::pair<const char*, bool> kDirs[] = {{"$(MSBuildThisFileDirectory)", true}, {"$(MSBuildProjectDirectory)", true}, {"$(ProjectDir)", true}};
    for (auto& [m, _] : kDirs)
      if (size_t i = v.find(m); i != string::npos) v = v.substr(i + strlen(m));
    if (v.find("$(") != string::npos) return {};
    std::replace(v.begin(), v.end(), '/', '\\');
    while (!v.empty() && v[0] == '\\' && (v.size() < 2 || v[1] != '\\')) v.erase(0, 1);
    wstring w = Widen(v);
    if (w.empty()) return {};
    return NormPath(FullPath(w.size() > 1 && (w[1] == L':' || w[0] == L'\\') ? w : p.dir + L"\\" + w));  // (resolves ..)
  }

  void Apply(const Xml& x) {
    for (auto& e : x.all) {
      auto is = [&](const char* n) { return e.name == n; };
      if (is("Project")) {
        if (string s = Xml::Attr(e, "Sdk"); !s.empty()) p.sdk = s.substr(0, s.find('/'));
      } else if (is("Sdk")) {
        if (string s = Xml::Attr(e, "Name"); !s.empty()) p.sdk = s;
      } else if (is("TargetFramework") || is("TargetFrameworks")) {
        auto v = SplitList(Xml::Clean(e.text));
        std::erase_if(v, [](const string& s) { return s.find("$(") != string::npos; });
        if (!v.empty()) p.frameworks = v;
      } else if (is("LangVersion")) {
        p.langVersion = Xml::Clean(e.text);
      } else if (is("ImplicitUsings")) {
        implicitUsings = True(Xml::Clean(e.text));
      } else if (is("UseWPF")) {
        wpf = True(Xml::Clean(e.text));
      } else if (is("UseWindowsForms")) {
        forms = True(Xml::Clean(e.text));
      } else if (is("ProjectReference")) {
        for (auto& v : SplitList(Xml::Attr(e, "Include")))
          if (wstring a = Abs(v); !a.empty()) p.projectRefs.push_back(a);
      } else if (is("HintPath")) {
        if (wstring a = Abs(Xml::Clean(e.text)); !a.empty()) p.hintPaths.push_back(a);
      } else if (is("FrameworkReference")) {
        if (string s = Xml::Attr(e, "Include"); !s.empty()) p.frameworkRefs.push_back(s);
      } else if (is("InternalsVisibleTo")) {
        p.friends = true;
      } else if (is("Using")) {
        for (auto& v : SplitList(Xml::Attr(e, "Include"))) p.usings.push_back({v, Xml::Attr(e, "Alias"), True(Xml::Attr(e, "Static"))});
        for (auto& v : SplitList(Xml::Attr(e, "Remove"))) removed.push_back(v);
      } else if (is("Compile")) {
        for (auto& v : SplitList(Xml::Attr(e, "Include")))
          if (wstring a = Abs(v); !a.empty()) p.include.push_back(Lower(a));
        for (auto& v : SplitList(Xml::Attr(e, "Remove")))
          if (wstring a = Abs(v); !a.empty()) p.exclude.push_back(Lower(a));
      }
    }
  }
  std::vector<string> removed;

  void Finish() {
    bool web = p.sdk == "Microsoft.NET.Sdk.Web" || p.sdk == "Microsoft.NET.Sdk.Razor" || p.sdk == "Microsoft.NET.Sdk.BlazorWebAssembly";
    bool worker = p.sdk == "Microsoft.NET.Sdk.Worker";
    if (p.sdk == "Microsoft.NET.Sdk.Web") p.frameworkRefs.push_back("Microsoft.AspNetCore.App");
    if (wpf || forms || p.sdk == "Microsoft.NET.Sdk.WindowsDesktop") p.frameworkRefs.push_back("Microsoft.WindowsDesktop.App");
    if (implicitUsings) {
      std::vector<const char*> add{"System", "System.Collections.Generic", "System.Linq", "System.Threading", "System.Threading.Tasks"};
      if (!wpf) add.insert(add.end(), {"System.IO", "System.Net.Http"});
      if (forms) add.insert(add.end(), {"System.Drawing", "System.Windows.Forms"});
      if (web && p.sdk != "Microsoft.NET.Sdk.Razor")
        add.insert(add.end(), {"System.Net.Http.Json", "Microsoft.AspNetCore.Builder", "Microsoft.AspNetCore.Hosting", "Microsoft.AspNetCore.Http",
                               "Microsoft.AspNetCore.Routing"});
      if ((web && p.sdk == "Microsoft.NET.Sdk.Web") || worker)
        add.insert(add.end(), {"Microsoft.Extensions.Configuration", "Microsoft.Extensions.DependencyInjection", "Microsoft.Extensions.Hosting",
                               "Microsoft.Extensions.Logging"});
      for (auto* a : add)
        if (std::find(removed.begin(), removed.end(), a) == removed.end()) p.usings.push_back({a, "", false});
    }
  }
};

// "*" within a name, "**" across folders; both lower case
bool Glob(const wchar_t* p, const wchar_t* s, int depth = 0) {
  for (; *p; p++, s++) {
    if (*p == L'*') {
      bool deep = p[1] == L'*';
      while (*p == L'*') p++;
      if (deep && *p == L'\\') p++;
      if (depth > 8) return false;
      for (;; s++) {
        if (Glob(p, s, depth + 1)) return true;
        if (!*s || (!deep && *s == L'\\')) return false;
      }
    }
    if (*p != *s && *p != L'?') return false;
    if (!*s) return false;
  }
  return !*s;
}

constexpr uint64_t kRecheckMs = 3000;
constexpr size_t kMaxEntries = 512;

struct DirEntry {
  std::shared_ptr<const Project> project;
  uint64_t at = 0;
};
std::mutex g_mu;
std::unordered_map<wstring, DirEntry> g_dirs;                             // folder -> its project
std::unordered_map<wstring, std::shared_ptr<const Project>> g_projects;  // path -> the project as last read

uint64_t PropsStamp(const wstring& dir, std::vector<wstring>* files) {
  uint64_t stamp = 0;
  for (wstring d = dir; !d.empty();) {
    wstring f = PathJoin(d, L"Directory.Build.props");
    if (uint64_t s = FileStamp(f)) {
      stamp = s;
      if (files) files->push_back(f);
      break;  // (MSBuild takes the nearest one only)
    }
    wstring up = PathParent(d);
    if (up == d || up.size() >= d.size()) break;
    d = up;
  }
  return stamp;
}
}  // namespace

int LangVersion(const Project* p) {
  if (!p) return 140;
  if (const string& v = p->langVersion; !v.empty()) {
    if (isdigit((unsigned char)v[0])) return (int)(atof(v.c_str()) * 10 + 0.5);
    if (_strnicmp(v.c_str(), "preview", 7) == 0 || _strnicmp(v.c_str(), "latest", 6) == 0) return 140;
  }
  int best = 0;
  for (auto& f : p->frameworks) {
    int n = f.starts_with("net") && isdigit((unsigned char)f.c_str()[3]) ? atoi(f.c_str() + 3) : 0;
    const bool core = n && f.find('.') != string::npos;  // net8.0, and not net48
    int v = core ? 90 + (n - 5) * 10 : f.starts_with("netcoreapp3") || f == "netstandard2.1" ? 80 : 73;
    best = std::max(best, v);
  }
  return best ? best : p->sdk.empty() ? 73 : 140;
}

std::shared_ptr<const Project> ProjectAt(const wstring& path) {
  wstring key = Lower(path), dir = PathParent(path);
  std::vector<wstring> props;
  uint64_t own = FileStamp(path);
  if (!own) return nullptr;
  uint64_t stamp = own * 1000003 + PropsStamp(dir, &props);
  {
    std::lock_guard l(g_mu);
    if (auto it = g_projects.find(key); it != g_projects.end() && it->second->stamp == stamp) return it->second;
  }
  auto p = std::make_shared<Project>();
  p->path = path, p->dir = dir, p->stamp = stamp;
  Reader r{*p};
  Xml x;
  for (auto& f : props)
    if (Xml y; y.Load(f)) r.Apply(y);
  if (!x.Load(path)) return nullptr;
  r.Apply(x);
  r.Finish();
  std::lock_guard l(g_mu);
  if (g_projects.size() >= kMaxEntries) g_projects.clear();
  g_projects[key] = p;
  return p;
}

std::shared_ptr<const Project> ProjectFor(const wstring& dir) {
  if (dir.empty()) return nullptr;
  wstring key = Lower(dir);
  uint64_t now = NowMs();
  {
    std::lock_guard l(g_mu);
    if (auto it = g_dirs.find(key); it != g_dirs.end() && now - it->second.at < kRecheckMs) return it->second.project;
  }
  std::shared_ptr<const Project> p;
  WIN32_FIND_DATAW fd;
  wstring best;
  HANDLE h = FindFirstFileExW((dir + L"\\*.csproj").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      wstring n = fd.cFileName;
      if (PathExt(n) == L"csproj" && (best.empty() || Lower(n) < Lower(best))) best = n;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  if (!best.empty()) p = ProjectAt(PathJoin(dir, best));
  if (!p) {
    wstring up = PathParent(dir);
    if (up != dir && up.size() < dir.size()) p = ProjectFor(up);
  }
  std::lock_guard l(g_mu);
  if (g_dirs.size() >= kMaxEntries * 8) g_dirs.clear();
  g_dirs[key] = {p, now};
  return p;
}

void DropProjects() {
  std::lock_guard l(g_mu);
  g_dirs.clear(), g_projects.clear();
}

int CompileItem(const Project& p, const wstring& file) {
  if (p.include.empty() && p.exclude.empty()) return 0;
  wstring f = Lower(file);
  int r = 0;
  for (auto& g : p.exclude)
    if (Glob(g.c_str(), f.c_str())) r = -1;
  for (auto& g : p.include)
    if (Glob(g.c_str(), f.c_str())) r = 1;
  return r;
}

}  // namespace lang::cs
