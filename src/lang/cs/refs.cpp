// Finds the assemblies a C# project is compiled against (see project.h).
#include "project.h"

#include "../../textio.h"

namespace lang::cs {
namespace {

// ---------------------------------------------------------------- just enough JSON for project.assets.json
struct Json {
  enum Kind : uint8_t { Null, Text, Array, Object } kind = Null;
  string text;                                 // strings; numbers and literals as written
  std::vector<std::pair<string, Json>> items;  // members of an object; an array's elements without a name

  const Json* Get(std::string_view name) const {
    for (auto& [k, v] : items)
      if (k == name) return &v;
    return nullptr;
  }
};

struct JsonReader {
  std::string_view s;
  size_t i = 0;

  void Space() {
    while (i < s.size() && (unsigned char)s[i] <= ' ') i++;
  }
  string Str() {  // at the opening quote
    string out;
    for (i++; i < s.size() && s[i] != '"'; i++) {
      if (s[i] == '\\' && i + 1 < s.size()) {
        char c = s[++i];
        if (c == 'u' && i + 4 < s.size()) {
          wchar_t w = (wchar_t)strtoul(string(s.substr(i + 1, 4)).c_str(), nullptr, 16);
          out += Narrow(std::wstring_view(&w, 1));
          i += 4;
        } else {
          out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
        }
      } else {
        out += s[i];
      }
    }
    i++;
    return out;
  }
  Json Value(int depth) {
    Json v;
    Space();
    if (i >= s.size() || depth > 64) return i = s.size(), v;
    char c = s[i];
    if (c == '"') return v.kind = Json::Text, v.text = Str(), v;
    if (c == '{' || c == '[') {
      char close = c == '{' ? '}' : ']';
      v.kind = c == '{' ? Json::Object : Json::Array;
      i++;
      for (;;) {
        Space();
        if (i >= s.size()) return v;
        if (s[i] == close) return i++, v;
        if (s[i] == ',') {
          i++;
          continue;
        }
        string name;
        if (c == '{') {
          if (s[i] != '"') return i = s.size(), v;
          name = Str();
          Space();
          if (i >= s.size() || s[i] != ':') return i = s.size(), v;
          i++;
        }
        size_t at = i;
        Json x = Value(depth + 1);
        if (i == at) return i = s.size(), v;
        v.items.emplace_back(std::move(name), std::move(x));
      }
    }
    size_t a = i;
    while (i < s.size() && !strchr(",]}", s[i]) && (unsigned char)s[i] > ' ') i++;
    return v.kind = Json::Text, v.text = string(s.substr(a, i - a)), v;
  }
};

// ---------------------------------------------------------------- the dotnet folder
std::vector<wstring> Entries(const wstring& pattern, bool dirs) {
  std::vector<wstring> out;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
  if (h == INVALID_HANDLE_VALUE) return out;
  do {
    if (((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == dirs && fd.cFileName[0] != L'.') out.push_back(fd.cFileName);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return out;
}

const wstring& DotnetRoot() {
  static const wstring root = [] {
    wchar_t buf[MAX_PATH];
    for (const wchar_t* v : {L"DOTNET_ROOT", L"ProgramW6432", L"ProgramFiles"}) {
      DWORD n = GetEnvironmentVariableW(v, buf, MAX_PATH);
      if (!n || n >= MAX_PATH) continue;
      wstring d = v[0] == L'D' ? wstring(buf) : wstring(buf) + L"\\dotnet";
      if (IsDir(d + L"\\packs")) return NormPath(d);
    }
    return wstring();
  }();
  return root;
}

std::vector<int> Version(const wstring& v) {  // 10.0.15 / net8.0: the numbers in it (a preview is smaller)
  std::vector<int> out;
  for (size_t i = 0; i < v.size() && v[i] != L'-';) {
    if (!iswdigit(v[i])) {
      i++;
      continue;
    }
    out.push_back(_wtoi(v.c_str() + i));
    while (i < v.size() && iswdigit(v[i])) i++;
  }
  if (v.find(L'-') != wstring::npos) out.push_back(-1);
  return out;
}

// packs\<name>.Ref\<version>\ref\<tfm>\*.dll: the newest version that has the target framework, else the newest at all
void AddPack(const string& framework, const string& tfm, std::vector<wstring>& out) {
  if (DotnetRoot().empty()) return;
  wstring base = DotnetRoot() + L"\\packs\\" + Widen(framework) + L".Ref";
  auto versions = Entries(base + L"\\*", true);
  std::sort(versions.begin(), versions.end(), [](auto& a, auto& b) { return Version(a) > Version(b); });
  wstring want = Widen(tfm.substr(0, tfm.find('-'))), dir;
  for (auto& v : versions)
    if (!want.empty() && IsDir(base + L"\\" + v + L"\\ref\\" + want)) {
      dir = base + L"\\" + v + L"\\ref\\" + want;
      break;
    }
  if (dir.empty())
    for (auto& v : versions) {
      auto tfms = Entries(base + L"\\" + v + L"\\ref\\*", true);
      if (tfms.empty()) continue;
      dir = base + L"\\" + v + L"\\ref\\" + *std::max_element(tfms.begin(), tfms.end(), [](auto& a, auto& b) { return Version(a) < Version(b); });
      break;
    }
  if (dir.empty()) return;
  for (auto& f : Entries(dir + L"\\*.dll", false)) out.push_back(dir + L"\\" + f);
}

// ---------------------------------------------------------------- project.assets.json
bool AddAssets(const wstring& path, std::vector<wstring>& out, string& tfm, std::vector<string>& frameworks) {
  string raw;
  if (!ReadAll(path, raw, 64ull << 20)) return false;
  JsonReader r{raw};
  if (raw.starts_with("\xEF\xBB\xBF")) r.i = 3;
  Json root = r.Value(0);
  const Json *targets = root.Get("targets"), *libs = root.Get("libraries"), *folders = root.Get("packageFolders");
  if (!targets || targets->items.empty()) return false;
  // one target per framework, and more of them with a runtime behind a slash
  const std::pair<string, Json>* target = nullptr;
  for (auto& t : targets->items)
    if (t.first.find('/') == string::npos && (!target || t.first == tfm)) target = &t;
  if (!target) target = &targets->items[0];
  tfm = target->first;
  for (auto& [id, lib] : target->second.items) {
    const Json *type = lib.Get("type"), *compile = lib.Get("compile"), *info = libs ? libs->Get(id) : nullptr;
    if (const Json* f = lib.Get("frameworkReferences"))
      for (auto& [_, v] : f->items) frameworks.push_back(v.text);
    if (!type || type->text != "package" || !compile || !info || !folders) continue;
    const Json* rel = info->Get("path");
    if (!rel) continue;
    for (auto& [file, _] : compile->items) {
      if (!file.ends_with(".dll")) continue;
      for (auto& [folder, __] : folders->items) {
        wstring p = NormPath(Widen(folder) + L"\\" + Widen(rel->text) + L"\\" + Widen(file));
        if (!IsFile(p)) continue;
        out.push_back(p);
        break;
      }
    }
  }
  if (const Json* pr = root.Get("project"))
    if (const Json* fw = pr->Get("frameworks"))
      for (auto& [name, v] : fw->items)
        if (name == tfm || fw->items.size() == 1)
          if (const Json* f = v.Get("frameworkReferences"))
            for (auto& [n, _] : f->items) frameworks.push_back(n);
  return true;
}

uint64_t WriteTime(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
  return (uint64_t)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime;
}
}  // namespace

std::vector<wstring> FindAssemblies(const Project* p) {
  std::vector<wstring> found;
  std::vector<string> frameworks;
  string tfm = p && !p->frameworks.empty() ? p->frameworks[0] : "";
  if (p) {
    AddAssets(p->dir + L"\\obj\\project.assets.json", found, tfm, frameworks);
    for (auto& h : p->hintPaths)
      if (IsFile(h)) found.push_back(h);
    frameworks.insert(frameworks.end(), p->frameworkRefs.begin(), p->frameworkRefs.end());
  }
  frameworks.push_back("Microsoft.NETCore.App");
  std::sort(frameworks.begin(), frameworks.end());
  frameworks.erase(std::unique(frameworks.begin(), frameworks.end()), frameworks.end());
  for (auto& f : frameworks) AddPack(f, tfm, found);
  // a package can bring an assembly the framework also has: the first one wins
  std::unordered_set<wstring> seen;
  std::vector<wstring> out;
  for (auto& f : found)
    if (seen.insert(Lower(PathName(f))).second) out.push_back(std::move(f));
  return out;
}

namespace {
struct Entry {
  std::shared_ptr<const std::vector<wstring>> files;
  uint64_t project = 0, assets = 0, at = 0;  // the stamps it was made from, and when they were looked at last
};
std::mutex mu;
std::unordered_map<wstring, Entry> cache;
}  // namespace

void DropAssemblyLists() {
  std::lock_guard l(mu);
  cache.clear();
}

std::shared_ptr<const std::vector<wstring>> AssembliesOf(const Project* p) {
  const wstring key = p ? Lower(p->path) : wstring();
  const uint64_t now = NowMs(), project = p ? p->stamp : 0;
  {
    std::lock_guard l(mu);
    auto it = cache.find(key);
    if (it != cache.end() && it->second.project == project && now - it->second.at < 3000) return it->second.files;
  }
  const uint64_t assets = p ? WriteTime(p->dir + L"\\obj\\project.assets.json") : 0;
  {
    std::lock_guard l(mu);
    auto it = cache.find(key);
    if (it != cache.end() && it->second.project == project && it->second.assets == assets) return it->second.at = now, it->second.files;
  }
  auto files = std::make_shared<const std::vector<wstring>>(FindAssemblies(p));
  std::lock_guard l(mu);
  if (cache.size() > 256) cache.clear();
  cache[key] = {files, project, assets, now};
  return files;
}

}  // namespace lang::cs
