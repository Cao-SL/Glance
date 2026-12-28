// Visual Studio's project files (.vcxproj with what it imports, .sln) and VS Code's c_cpp_properties.json. MSBuild is
// not evaluated in full: properties, conditions on them and item definitions in the order of the file, for one
// configuration (Debug|x64 when there is one, else the first). Imports from Visual Studio's own folders are left out.
#pragma optimize("s", on)
#include "project_table.h"

#include "../ts/modules.h"

namespace lang::cpp::proj {
namespace {
constexpr char kUnknown = '\x01';  // stands for a macro nobody defined; what holds one is not used

std::string_view Trimmed(std::string_view v) {
  while (!v.empty() && (uint8_t)v.front() <= ' ' && v.front() != kUnknown) v.remove_prefix(1);
  while (!v.empty() && (uint8_t)v.back() <= ' ' && v.back() != kUnknown) v.remove_suffix(1);
  return v;
}

template <class F>
void EachOf(std::string_view list, F f) {  // "a;b;c"
  for (size_t i = 0; i <= list.size();) {
    const size_t z = std::min(list.find(';', i), list.size());
    if (const auto v = Trimmed(list.substr(i, z - i)); !v.empty()) f(v);
    i = z + 1;
  }
}

string Unescape(std::string_view v) {
  string o;
  if (v.find('&') == v.npos) return string(v);
  for (size_t i = 0; i < v.size(); i++) {
    const size_t z = v[i] == '&' ? v.substr(i, 12).find(';') : v.npos;
    if (z == v.npos) {
      o += v[i];
      continue;
    }
    const std::string_view e = v.substr(i + 1, z - 1);
    if (e == "lt") o += '<';
    else if (e == "gt") o += '>';
    else if (e == "quot") o += '"';
    else if (e == "apos") o += '\'';
    else if (e == "amp") o += '&';
    else if (e.size() > 1 && e[0] == '#') {
      const bool hex = e[1] == 'x';
      const unsigned long c = strtoul(string(e.substr(hex ? 2 : 1)).c_str(), nullptr, hex ? 16 : 10);
      if (c && c < 0x10000) o += Narrow(wstring(1, (wchar_t)c));
    } else o.append(v.substr(i, z + 1));
    i += z;
  }
  return o;
}

// One tag after the other; `text` is what stands before the next one.
struct Xml {
  std::string_view s;
  size_t i = 0;
  std::string_view name, attrs, text;
  bool end = false, closed = false;  // </x>, <x/>

  static bool NameChar(char c) { return isalnum((uint8_t)c) || c == '_' || c == '.' || c == ':' || c == '-'; }
  bool Next() {
    while ((i = s.find('<', i)) != s.npos) {
      if (s.compare(i, 4, "<!--") == 0) {
        if ((i = s.find("-->", i)) == s.npos) return false;
        continue;
      }
      end = i + 1 < s.size() && s[i + 1] == '/';
      const size_t a = i + 1 + end;
      size_t b = a;
      while (b < s.size() && NameChar(s[b])) b++;
      if (b == a) {
        i++;
        continue;
      }
      char quote = 0;
      size_t e = b;
      for (; e < s.size() && (quote || s[e] != '>'); e++)
        if (quote ? s[e] == quote : s[e] == '"' || s[e] == '\'') quote = quote ? 0 : s[e];
      if (e >= s.size()) return false;
      name = s.substr(a, b - a), attrs = s.substr(b, e - b);
      closed = !end && attrs.ends_with('/');
      i = e + 1;
      text = s.substr(i, std::min(s.find('<', i), s.size()) - i);
      return true;
    }
    return false;
  }
  string Attr(std::string_view key) const {
    for (size_t k = 0; (k = attrs.find(key, k)) != attrs.npos; k += key.size()) {
      if (k && NameChar(attrs[k - 1])) continue;
      size_t v = k + key.size();
      while (v < attrs.size() && (uint8_t)attrs[v] <= ' ') v++;
      if (v >= attrs.size() || attrs[v] != '=') continue;
      for (v++; v < attrs.size() && (uint8_t)attrs[v] <= ' ';) v++;
      if (v >= attrs.size() || (attrs[v] != '"' && attrs[v] != '\'')) continue;
      const size_t z = attrs.find(attrs[v], v + 1);
      return z == attrs.npos ? string() : Unescape(attrs.substr(v + 1, z - v - 1));
    }
    return {};
  }
};

enum { Inc, Def, Undef, Forced, StdCxx, StdC, As, Options, External, kMeta };
struct Meta {
  string v[kMeta];
  static int Of(std::string_view n) {
    static const char* const names[] = {"AdditionalIncludeDirectories", "PreprocessorDefinitions", "UndefinePreprocessorDefinitions",
                                        "ForcedIncludeFiles", "LanguageStandard", "LanguageStandard_C", "CompileAs", "AdditionalOptions",
                                        "ExternalIncludeDirectories"};
    for (int i = 0; i < kMeta; i++)
      if (n == names[i]) return i;
    return -1;
  }
};

struct Vcx {
  Table& t;
  wstring project;
  std::unordered_map<string, string> props{};  // lower case names
  Meta def{};
  struct Item {
    string path;
    Meta own;
    bool any = false;
  };
  std::vector<Item> items{};
  std::vector<string> open{};  // files being read
  int files = 0;

  void Set(const char* n, const string& v) { props[n] = v; }

  string Expand(std::string_view s, int depth = 0) {
    string o;
    for (size_t i = 0; i < s.size(); i++) {
      if (s[i] != '$' || i + 1 >= s.size() || s[i + 1] != '(') {
        if (s[i] != kUnknown) o += s[i];
        else o += ' ';
        continue;
      }
      size_t z = i + 2;
      for (int p = 1; z < s.size(); z++)
        if (s[z] == '(') p++;
        else if (s[z] == ')' && !--p) break;
      const string n = LowerKey(Trimmed(s.substr(i + 2, std::min(z, s.size()) - i - 2)));
      if (auto it = props.find(n); it != props.end()) {
        o += it->second;
      } else {
        wchar_t buf[2048];
        const DWORD k = n.empty() || n.find_first_of("[]:=.\\") != n.npos ? 0 : GetEnvironmentVariableW(Widen(n).c_str(), buf, 2048);
        if (k && k < 2048) o += Narrow(buf);
        else o += kUnknown;
      }
      if (o.size() > 1 << 20) return {};
      i = z;
    }
    return o;
  }

  // ---- conditions: '$(A)'=='b' And (Exists('x') Or !..)
  struct Cond {
    Vcx& x;
    string s;
    const string& dir;
    size_t i = 0;
    int depth = 0;
    void Blank() {
      while (i < s.size() && (uint8_t)s[i] <= ' ') i++;
    }
    bool Word(const char* w) {
      Blank();
      const size_t n = strlen(w);
      if (_strnicmp(s.c_str() + i, w, n) || (i + n < s.size() && isalnum((uint8_t)s[i + n]))) return false;
      i += n;
      return true;
    }
    string Atom() {
      Blank();
      if (i < s.size() && s[i] == '\'') {
        const size_t z = std::min(s.find('\'', i + 1), s.size());
        string v = s.substr(i + 1, z - i - 1);
        i = z + 1;
        return v;
      }
      const size_t a = i;
      while (i < s.size() && (uint8_t)s[i] > ' ' && !strchr("=!<>()'", s[i])) i++;
      if (i == a) i++;
      return i <= s.size() ? s.substr(a, i - a) : string();
    }
    bool Or() {
      bool v = And();
      while (Word("or")) v = And() || v;
      return v;
    }
    bool And() {
      bool v = One();
      while (Word("and")) v = One() && v;
      return v;
    }
    bool One() {
      if (++depth > 100) return i = s.size(), false;
      ScopeExit up{[&] { depth--; }};
      Blank();
      if (i >= s.size()) return true;
      if (s[i] == '!' && s.compare(i, 2, "!=")) return i++, !One();
      if (s[i] == '(') {
        i++;
        const bool v = Or();
        Blank();
        if (i < s.size() && s[i] == ')') i++;
        return v;
      }
      if (Word("exists") || Word("hastrailingslash")) {
        const bool exists = (s[i - 1] | 32) == 's';
        Blank();
        if (i < s.size() && s[i] == '(') i++;
        const string p = Atom();
        Blank();
        if (i < s.size() && s[i] == ')') i++;
        if (!exists) return p.ends_with('\\') || p.ends_with('/');
        const string a = p.empty() ? p : AbsPath(dir, p);
        return !a.empty() && StampOf(Widen(a)) != 0;
      }
      const string a = Atom();
      Blank();
      const std::string_view rest = std::string_view(s).substr(std::min(i, s.size()));
      if (rest.starts_with("==")) return i += 2, IEq(Widen(a), Widen(Atom()));
      if (rest.starts_with("!=")) return i += 2, !IEq(Widen(a), Widen(Atom()));
      if (rest.starts_with(">") || rest.starts_with("<")) {
        const bool more = rest[0] == '>', eq = rest.size() > 1 && rest[1] == '=';
        i += 1 + eq;
        const double x1 = atof(a.c_str()), x2 = atof(Atom().c_str());
        return (more ? x1 > x2 : x1 < x2) || (eq && x1 == x2);
      }
      return _stricmp(a.c_str(), "true") == 0;
    }
  };
  bool True(const string& cond, const string& dir) {
    if (cond.empty()) return true;
    string s = Expand(cond);
    std::erase(s, kUnknown);
    return Cond{*this, std::move(s), dir}.Or();
  }

  static string Merge(string v, const string& name, const string& before) {  // %(Name)
    const string ref = "%(" + name + ")";
    for (size_t p = 0; (p = LowerKey(v).find(LowerKey(ref), p)) != v.npos; p += before.size()) {
      v.replace(p, ref.size(), before);
      if (v.size() > 1 << 20) return {};
    }
    return v;
  }

  void Load(const wstring& path) {
    const string self = LowerKey(Narrow(path));
    if (open.size() > 16 || files > 200 || std::find(open.begin(), open.end(), self) != open.end()) return;
    string data;
    files++;
    if (!ReadText(path, data, &t.files)) return;
    open.push_back(self);
    const string dir = Narrow(PathParent(path));
    static const char* const kThis[] = {"msbuildthisfiledirectory", "msbuildthisfile", "msbuildthisfilefullpath"};
    string saved[3];
    for (int i = 0; i < 3; i++) saved[i] = props[kThis[i]];
    auto here = [&] {
      props[kThis[0]] = dir.ends_with('\\') ? dir : dir + "\\";
      props[kThis[1]] = Narrow(PathName(path)), props[kThis[2]] = Narrow(path);
    };
    here();

    std::vector<std::string_view> up;  // the elements around
    size_t skip = 0;                   // inside one whose condition does not hold: its depth
    bool item = false;
    for (Xml x{data}; x.Next();) {
      if (x.end) {
        // (a missing end tag: up to the one that this closes)
        size_t k = up.size();
        while (k && up[k - 1] != x.name) k--;
        if (!k) continue;
        up.resize(k - 1);
        if (up.size() < skip) skip = 0;
        if (x.name == "ClCompile") item = false;
        continue;
      }
      const std::string_view in = up.empty() ? std::string_view() : up.back();
      const std::string_view in2 = up.size() < 2 ? std::string_view() : up[up.size() - 2];
      if (!skip) {
        if (const string c = x.Attr("Condition"); !c.empty() && !True(c, dir)) {
          if (!x.closed) up.push_back(x.name), skip = up.size();
          continue;
        }
        const int m = in == "ClCompile" ? Meta::Of(x.name) : -1;
        if (in == "PropertyGroup") {
          props[LowerKey(x.name)] = x.closed ? string() : Expand(Unescape(Trimmed(x.text)));
        } else if (m >= 0 && in2 == "ItemDefinitionGroup") {
          def.v[m] = Merge(Expand(Unescape(Trimmed(x.text))), string(x.name), def.v[m]);
        } else if (m >= 0 && item) {
          items.back().own.v[m] = Expand(Unescape(Trimmed(x.text))), items.back().any = true;
        } else if (in == "ItemGroup" && (x.name == "ClCompile" || x.name == "ClInclude")) {
          const string list = Expand(x.Attr("Include"));
          EachOf(list, [&](std::string_view v) {
            if (v.find(kUnknown) != v.npos || items.size() > 100000) return;
            const string p = AbsPath(Narrow(PathParent(project)), v);
            if (p.empty()) return;
            if (x.name == "ClCompile") items.push_back({p, {}, false}), item = !x.closed;
            else t.headers.push_back(LowerKey(p));
          });
        } else if (x.name == "Import") {
          const string p = Expand(x.Attr("Project"));
          const string a = p.find(kUnknown) != p.npos || p.find('*') != p.npos ? string() : AbsPath(dir, p);
          if (!a.empty()) Load(Widen(a)), here();
        }
      }
      if (!x.closed) up.push_back(x.name);
      if (up.size() > 200) break;
    }
    for (int i = 0; i < 3; i++) props[kThis[i]] = saved[i];
    open.pop_back();
  }

  string Prop(const char* n) {
    auto it = props.find(n);
    return it == props.end() ? string() : it->second;
  }

  void Fill(Builder& b, Draft& d, const Meta& m) {
    const string dir = Narrow(PathParent(project));
    auto each = [&](const string& list, auto f) {
      EachOf(list, [&](std::string_view v) {
        if (v.find(kUnknown) == v.npos && v.find("%(") == v.npos) f(v);
      });
    };
    each(m.v[Inc], [&](std::string_view v) { b.Path(d, 'i', dir, v); });
    each(Prop("nmakeincludesearchpath"), [&](std::string_view v) { b.Path(d, 'i', dir, v); });
    each(m.v[External], [&](std::string_view v) { b.Path(d, 's', dir, v); });
    for (auto* p : {"includepath", "externalincludepath"}) each(Prop(p), [&](std::string_view v) { b.Path(d, 's', dir, v); });
    each(m.v[Forced], [&](std::string_view v) { b.Path(d, 'f', dir, v); });
    each(Prop("nmakeforcedincludes"), [&](std::string_view v) { b.Path(d, 'f', dir, v); });
    if (const string cs = Prop("characterset"); !_stricmp(cs.c_str(), "Unicode")) b.Define(d, "_UNICODE"), b.Define(d, "UNICODE");
    else if (!_stricmp(cs.c_str(), "MultiByte")) b.Define(d, "_MBCS");
    each(m.v[Def], [&](std::string_view v) { b.Define(d, v); });
    each(Prop("nmakepreprocessordefinitions"), [&](std::string_view v) { b.Define(d, v); });
    each(m.v[Undef], [&](std::string_view v) { b.Define(d, v, true); });
    bool cxx;
    auto std = [&](const string& v) {  // stdcpp17, stdc11
      if (!v.starts_with("stdc")) return 0;
      const bool plus = v.starts_with("stdcpp");
      return StandardOf((plus ? "c++" : "c") + v.substr(plus ? 6 : 4), &cxx);
    };
    d.stdCxx = (uint8_t)std(m.v[StdCxx]), d.stdC = (uint8_t)std(m.v[StdC]);
    if (m.v[As] == "CompileAsC") d.lang = 1;
    else if (m.v[As] == "CompileAsCpp") d.lang = 2;
    if (!m.v[Options].empty()) {
      string store;
      std::vector<std::string_view> args;
      SplitArgs(m.v[Options], false, store, args);
      std::erase_if(args, [](std::string_view a) { return a.find(kUnknown) != a.npos; });
      b.Args(d, dir, args, 0, true);
    }
    string sdk = Prop("windowstargetplatformversion");
    b.Compiler(d, "vc:" + Prop("platformtoolset") + ":" + sdk);
  }
};
}  // namespace

std::shared_ptr<Table> ReadVcxproj(const wstring& path, const wstring& solutionDir) {
  auto t = std::make_shared<Table>();
  t->source = Config::Source::Vcxproj, t->from = path;
  Vcx x{*t, path};
  auto dirOf = [](const wstring& d) { return Narrow(d.ends_with(L'\\') ? d : d + L"\\"); };
  const wstring dir = PathParent(path);
  const string name = Narrow(PathName(path)), stem = name.substr(0, name.rfind('.'));
  for (auto* n : {"projectdir", "msbuildprojectdirectory"}) x.Set(n, dirOf(dir));
  x.props["msbuildprojectdirectory"].pop_back();
  x.Set("solutiondir", dirOf(solutionDir.empty() ? dir : solutionDir));
  x.Set("projectname", stem), x.Set("msbuildprojectname", stem), x.Set("targetname", stem);
  x.Set("projectfilename", name), x.Set("projectpath", Narrow(path)), x.Set("projectext", ".vcxproj");
  for (auto* n : {"includepath", "externalincludepath", "vc_includepath", "windowssdk_includepath", "vcinstalldir", "windowssdkdir"}) x.Set(n, "");
  {  // the project's configuration, before Directory.Build.props asks for it
    string data;
    if (!ReadText(path, data, nullptr)) return nullptr;
    string pick;
    for (Xml e{data}; e.Next();)
      if (!e.end && e.name == "ProjectConfiguration")
        if (const string c = e.Attr("Include"); pick.empty() || !_stricmp(c.c_str(), "Debug|x64")) pick = c;
    if (pick.empty()) pick = "Debug|x64";
    const size_t bar = std::min(pick.find('|'), pick.size());
    x.Set("configuration", pick.substr(0, bar)), x.Set("platform", bar < pick.size() ? pick.substr(bar + 1) : "x64");
    x.Set("configurationname", x.props["configuration"]), x.Set("platformname", x.props["platform"]);
    x.Set("outdir", x.props["solutiondir"] + x.props["platform"] + "\\" + x.props["configuration"] + "\\");
    x.Set("intdir", x.props["projectdir"] + x.props["platform"] + "\\" + x.props["configuration"] + "\\");
  }
  auto around = [&](const wchar_t* file) {  // the nearest one upwards
    for (wstring d = dir; !d.empty();) {
      const wstring f = PathJoin(d, file);
      if (StampOf(f)) return x.Load(f);
      const wstring up = PathParent(d);
      if (up.size() >= d.size()) break;
      d = up;
    }
  };
  around(L"Directory.Build.props");
  x.Load(path);
  around(L"Directory.Build.targets");

  Builder b(*t);
  Draft d;
  x.Fill(b, d, x.def);
  size_t c = 0, cxx = 0;
  for (auto& i : x.items) {
    const Kind k = KindOf(i.path);
    c += k == Kind::C, cxx += k == Kind::Cxx;
  }
  const uint32_t common = b.Commit(d, c > cxx);
  for (auto& i : x.items) {
    uint32_t r = common;
    if (i.any) {
      static const char* const names[] = {"AdditionalIncludeDirectories", "PreprocessorDefinitions", "UndefinePreprocessorDefinitions",
                                          "ForcedIncludeFiles", "", "", "", "AdditionalOptions", "ExternalIncludeDirectories"};
      for (int k = 0; k < kMeta; k++) i.own.v[k] = i.own.v[k].empty() ? x.def.v[k] : Vcx::Merge(i.own.v[k], names[k], x.def.v[k]);
      Draft own;
      x.Fill(b, own, i.own);
      r = b.Commit(own, KindOf(i.path) == Kind::C);
    } else if ((KindOf(i.path) == Kind::C) != (c > cxx)) {
      r = b.Commit(d, KindOf(i.path) == Kind::C);
    }
    b.File(i.path, r);
  }
  if (x.items.empty() && t->headers.empty() && d.inc.empty() && d.def.empty()) return nullptr;
  b.Seal();
  return t;
}

std::vector<wstring> ProjectsOfSolution(const wstring& sln, std::vector<Watch>* watch) {
  std::vector<wstring> out;
  string s;
  if (!ReadText(sln, s, watch)) return out;
  const string dir = Narrow(PathParent(sln));
  for (size_t i = 0; (i = s.find(".vcxproj\"", i)) != s.npos && out.size() < 1000; i++) {
    const size_t a = s.rfind('"', i);
    if (a == s.npos || i - a > 1000) continue;
    if (const string p = AbsPath(dir, Unescape(std::string_view(s).substr(a + 1, i + 8 - a - 1))); !p.empty()) out.push_back(Widen(p));
  }
  return out;
}

// ---------------------------------------------------------------- c_cpp_properties.json
std::shared_ptr<Table> ReadCppProperties(const wstring& path, const wstring& root, bool walk) {
  using ts::Json;
  auto t = std::make_shared<Table>();
  t->from = path;
  string text;
  if (!ReadText(path, text, &t->files)) return nullptr;
  const Json j = Json::Parse(text);
  const Json* list = j.Get("configurations");
  if (!list || list->v.empty()) return nullptr;
  const Json* c = &list->v[0].second;
  for (auto& [_, x] : list->v)
    if (const Json* n = x.Get("name"); n && n->s == "Win32") c = &x;
  const Json* env = j.Get("env");
  const string base = Narrow(root);
  std::function<std::vector<string>(const string&, int)> expand = [&](const string& s, int depth) -> std::vector<string> {
    const size_t a = s.find("${"), z = a == s.npos ? a : s.find('}', a);
    if (z == s.npos) return {s};
    if (depth > 8) return {};
    const string n = s.substr(a + 2, z - a - 2), head = s.substr(0, a), tail = s.substr(z + 1);
    std::vector<string> to;
    if (n == "workspaceFolder" || n == "workspaceRoot") {
      to.push_back(base);
    } else if (n == "workspaceFolderBasename") {
      to.push_back(Narrow(PathName(root)));
    } else if (const Json* v = env ? env->Get(n) : nullptr) {
      if (v->kind == Json::String) to.push_back(v->s);
      for (auto& [_, x] : v->v) to.push_back(x.s);
    } else {
      wchar_t buf[4096];
      const DWORD k = GetEnvironmentVariableW(Widen(n.starts_with("env:") ? n.substr(4) : n).c_str(), buf, 4096);
      if (!k || k >= 4096) return {};
      to.push_back(Narrow(buf));
    }
    std::vector<string> out;
    for (auto& x : to)
      for (auto& y : expand(head + x + tail, depth + 1))
        if (out.size() < 256) out.push_back(std::move(y));
    return out;
  };
  auto each = [&](const char* key, auto f) {
    if (const Json* l = c->Get(key))
      for (auto& [_, x] : l->v)
        if (x.kind == Json::String)
          for (auto& s : expand(x.s, 0)) f(s);
  };
  Builder b(*t);
  Draft d;
  t->plain = true;
  each("includePath", [&](string s) {
    std::replace(s.begin(), s.end(), '/', '\\');
    const bool deep = s.ends_with("\\**");
    if (deep) s.resize(s.size() - 3);
    else if (s.ends_with("\\*")) s.resize(s.size() - 2);
    const string top = AbsPath(base, s);
    if (top.empty()) return;
    if (LowerKey(top) != LowerKey(base)) t->plain = false;
    b.Path(d, 'i', base, top);
    if (!deep || !walk) return;
    std::deque<wstring> todo{Widen(top)};  // the folders below that hold headers, the near ones first
    for (int seen = 0; !todo.empty() && seen < 2000 && d.inc.size() < 256; seen++) {
      const wstring dir = todo.front();
      todo.pop_front();
      bool header = false;
      ListDir(dir, [&](const WIN32_FIND_DATAW& f) {
        if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
          if (f.cFileName[0] != L'.' && !(f.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && !IEq(f.cFileName, L"node_modules"))
            todo.push_back(PathJoin(dir, f.cFileName));
        } else if (!header) {
          const Kind k = KindOf(Narrow(f.cFileName));
          header = k == Kind::Header || k == Kind::CxxHeader;
        }
        return true;
      });
      if (header && seen) b.Path(d, 'i', base, Narrow(dir));
    }
  });
  each("defines", [&](const string& s) {
    if (s != "_DEBUG" && s != "UNICODE" && s != "_UNICODE") t->plain = false;
    b.Define(d, s);
  });
  each("forcedInclude", [&](const string& s) { b.Path(d, 'f', base, s), t->plain = false; });
  bool cxx = false;
  for (auto* k : {"cStandard", "cppStandard"})
    if (const Json* s = c->Get(k))
      if (const int n = StandardOf(s->s, &cxx)) (cxx ? d.stdCxx : d.stdC) = (uint8_t)n;
  if (const Json* s = c->Get("compilerPath"); s && !s->s.empty())
    for (auto& v : expand(s->s, 0)) b.Compiler(d, v);
  std::vector<string> args;
  each("compilerArgs", [&](const string& s) { args.push_back(s); });
  b.Args(d, base, {args.begin(), args.end()}, 0, false);
  if (d.inc.empty() && d.def.empty()) return nullptr;
  b.Commit(d, false);
  b.Seal();
  return t;
}

}  // namespace lang::cpp::proj
