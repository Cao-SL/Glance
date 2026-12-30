// See pkgconfig.h. The rules are those of pkg-config 0.29 and pkgconf: "name = value" is a variable, "Name: value" a
// field, ${name} is replaced, and the flags of a package are followed by those of what it requires (also privately: its
// headers may include theirs).
//
// The .pc files of MSYS2 name folders of its own file system (prefix=/ucrt64). A prefix without a drive that is not one
// of Windows is taken from where the file is, as pkg-config does it on Windows (--define-prefix).
#pragma optimize("s", on)
#include "pkgconfig.h"

#include "../../textio.h"

namespace lang::go {
using sv = std::string_view;
namespace {

constexpr uint64_t kAgainMs = 3000;
constexpr size_t kMaxPackages = 300, kMaxValue = 64 << 10;

wstring Env(const wchar_t* name) {
  wstring s(32767, 0);
  s.resize(GetEnvironmentVariableW(name, s.data(), (DWORD)s.size()));
  return s;
}
string Trimmed(sv s) {
  while (!s.empty() && (unsigned char)s.front() <= ' ') s.remove_prefix(1);
  while (!s.empty() && (unsigned char)s.back() <= ' ') s.remove_suffix(1);
  return string(s);
}
bool HasDrive(sv s) { return s.size() > 1 && (s[1] == ':' || (s[0] == '\\' && s[1] == '\\') || (s[0] == '/' && s[1] == '/')); }
string Slashed(const wstring& p) {  // for a value: a space in it does not end the word
  string r;
  for (char c : Narrow(p)) {
    if (c == ' ') r += '\\';
    r += c == '\\' ? '/' : c;
  }
  return r;
}

void Split(const wstring& list, std::vector<wstring>& out) {
  for (size_t i = 0; i < list.size();) {
    const size_t z = std::min(list.find(L';', i), list.size());
    wstring p = list.substr(i, z - i);
    if (p.size() > 1 && p.front() == L'"' && p.back() == L'"') p = p.substr(1, p.size() - 2);
    if (p.size() > 2 && p[1] == L':') out.push_back(NormPath(p));
    i = z + 1;
  }
}

std::vector<wstring> Folders(const wstring& root) {
  std::vector<wstring> out;
  Split(Env(L"PKG_CONFIG_PATH"), out);
  const size_t given = out.size();
  Split(Env(L"PKG_CONFIG_LIBDIR"), out);
  if (out.size() > given) return out;
  auto add = [&](const wstring& prefix) {
    for (const wchar_t* sub : {L"lib\\pkgconfig", L"share\\pkgconfig"})
      if (const wstring p = PathJoin(prefix, sub); std::find(out.begin(), out.end(), p) == out.end() && IsDir(p)) out.push_back(p);
  };
  std::vector<wstring> path;
  Split(Env(L"PATH"), path);
  for (wstring& p : path) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    if (IEq(PathName(p), L"bin")) add(PathParent(p));
  }
  for (const wchar_t* at : {L"C:\\msys64", L"D:\\msys64"})
    if (IsDir(at))
      for (const wchar_t* e : {L"ucrt64", L"mingw64", L"clang64", L"clangarm64", L"mingw32"}) add(PathJoin(at, e));
  std::vector<wstring> vcpkg{PathJoin(root, L"vcpkg_installed")};
  for (const wchar_t* v : {L"VCPKG_ROOT", L"VCPKG_INSTALLATION_ROOT"})
    if (const wstring p = Env(v); !p.empty()) vcpkg.push_back(PathJoin(p, L"installed"));
  vcpkg.push_back(L"C:\\vcpkg\\installed");
  for (auto& v : vcpkg)
    if (IsDir(v))
      for (const wchar_t* t : {L"x64-mingw-dynamic", L"x64-mingw-static", L"x64-windows", L"x64-windows-static", L"x64-windows-static-md", L"x86-windows", L"arm64-windows"}) add(PathJoin(v, t));
  return out;
}

struct Package {
  std::unordered_map<string, string> vars, fields;  // as written
  string prefix, instead;  // the prefix in the file, and the one that takes its place
};

struct Reader {
  std::vector<wstring> dirs;
  std::unordered_map<string, string> given;  // --define-variable
  bool isStatic = false;
  std::unordered_set<string> seen;
  std::vector<string> out;

  string Expand(const Package& p, sv s, int depth = 0) const {
    string r;
    for (size_t i = 0; i < s.size() && r.size() < kMaxValue; i++) {
      if (s[i] != '$' || i + 1 >= s.size() || (s[i + 1] != '{' && s[i + 1] != '$')) {
        r += s[i];
        continue;
      }
      if (s[++i] == '$') {
        r += '$';
        continue;
      }
      const size_t z = s.find('}', i);
      if (z == sv::npos) break;
      const string name = Trimmed(s.substr(i + 1, z - i - 1));
      i = z;
      if (auto g = given.find(name); g != given.end()) {
        r += g->second;
      } else if (name == "prefix" && !p.instead.empty()) {
        r += p.instead;
      } else if (auto v = p.vars.find(name); v != p.vars.end() && depth < 20) {
        string x = Expand(p, v->second, depth + 1);
        if (!p.instead.empty() && x.starts_with(p.prefix) && x.size() > p.prefix.size() && x[p.prefix.size()] == '/') x = p.instead + x.substr(p.prefix.size());
        r += x;
      }
    }
    return r;
  }

  bool Read(const wstring& file, Package& p) const {
    string t;
    if (!ReadAll(file, t, 1 << 20)) return false;
    const wstring dir = PathParent(file);
    p.vars["pcfiledir"] = Slashed(dir), p.vars["pc_sysrootdir"] = "/";
    for (size_t i = 0; i < t.size();) {
      string line;
      for (bool more = true; more && i < t.size();) {  // a '\' at the end goes on with the next line
        const size_t z = std::min(t.find('\n', i), t.size());
        sv part = sv(t).substr(i, z - i);
        if (part.ends_with('\r')) part.remove_suffix(1);
        more = part.ends_with('\\');
        if (more) part.remove_suffix(1);
        line += part;
        i = z + 1;
      }
      for (size_t k = 0; k < line.size(); k++)
        if (line[k] == '#') {
          if (k && line[k - 1] == '\\') line.erase(--k, 1);
          else line.resize(k);
        }
      size_t a = line.find_first_not_of(" \t"), z = a;
      if (a == string::npos) continue;
      while (z < line.size() && (isalnum((unsigned char)line[z]) || line[z] == '_' || line[z] == '.')) z++;
      const size_t op = line.find_first_not_of(" \t", z);
      if (z == a || op == string::npos || (line[op] != '=' && line[op] != ':')) continue;
      (line[op] == '=' ? p.vars : p.fields).try_emplace(line.substr(a, z - a), Trimmed(sv(line).substr(op + 1)));
    }
    if (auto v = p.vars.find("prefix"); v != p.vars.end() && IEq(PathName(dir), L"pkgconfig"))
      if (const string x = Expand(p, v->second); x.starts_with('/') && !HasDrive(x)) p.prefix = x, p.instead = Slashed(PathParent(PathParent(dir)));
    while (p.prefix.size() > 1 && p.prefix.back() == '/') p.prefix.pop_back();
    return true;
  }

  void Add(const string& name) {
    if (name.empty() || seen.size() > kMaxPackages || !seen.insert(name).second) return;
    Package p;
    bool found = false;
    if (name.ends_with(".pc")) found = Read(NormPath(Widen(name)), p);  // (the file itself)
    else if (name.find_first_of("/\\:*?") != string::npos) return;
    for (size_t i = 0; i < dirs.size() && !found; i++) found = Read(PathJoin(dirs[i], Widen(name) + L".pc"), p);
    if (!found) return;
    auto field = [&](const char* n) {
      const auto f = p.fields.find(n);
      return f == p.fields.end() ? string() : Expand(p, f->second);
    };
    auto flags = [&](const string& v) {
      for (auto& w : FlagWords(v)) out.push_back(std::move(w));
    };
    flags(field(p.fields.count("Cflags") ? "Cflags" : "CFlags"));
    if (isStatic) flags(field("Cflags.private"));
    // glib-2.0 >= 2.40, zlib
    for (const char* k : {"Requires", "Requires.private"}) {
      string word;
      bool version = false;
      for (char c : field(k) + ",") {
        if (c != ',' && (unsigned char)c > ' ') {
          word += c;
          continue;
        }
        if (word.find_first_of("<>=!") != string::npos) version = true;
        else if (!word.empty() && !std::exchange(version, false)) Add(word);
        if (c == ',') version = false;
        word.clear();
      }
    }
  }
};

struct Kept {
  string key;
  uint64_t at;
  std::vector<string> flags;
};
std::mutex g_mu;
std::vector<Kept> g_kept;
}  // namespace

std::vector<string> FlagWords(sv line) {
  std::vector<string> words;
  string word;
  char quote = 0;
  bool any = false;
  for (size_t i = 0; i <= line.size(); i++) {
    const char x = i < line.size() ? line[i] : ' ';
    if (x == '\\' && i + 1 < line.size() && strchr("\\\"' ", line[i + 1])) {
      word += line[++i];
    } else if (quote && i < line.size()) {
      if (x == quote) quote = 0;
      else word += x;
    } else if (x == '"' || x == '\'') {
      quote = x, any = true;
    } else if ((unsigned char)x <= ' ') {
      if (any || !word.empty()) words.push_back(word);
      word.clear(), any = false;
    } else {
      word += x;
    }
  }
  return words;
}

std::vector<string> PkgConfigFlags(const std::vector<string>& args, const wstring& root) {
  string key = Narrow(root);
  for (auto& a : args) key += "|" + a;
  const uint64_t now = NowMs();
  {
    std::lock_guard l(g_mu);
    for (auto& k : g_kept)
      if (k.key == key && now - k.at < kAgainMs) return k.flags;
  }
  Reader r;
  std::vector<string> names;
  for (auto& a : args) {
    if (a == "--static") r.isStatic = true;
    if (a.starts_with("--define-variable=")) {
      const size_t e = a.find('=', 18);
      if (e != string::npos) r.given[a.substr(18, e - 18)] = a.substr(e + 1);
    }
    if (!a.starts_with("-")) names.push_back(a);
  }
  if (!names.empty()) r.dirs = Folders(root);
  // ("name >= 1.2" can be written as separate words)
  for (size_t i = 0; i < names.size(); i++) {
    if (names[i].find_first_of("<>=!") != string::npos) i++;
    else r.Add(names[i]);
  }
  std::lock_guard l(g_mu);
  std::erase_if(g_kept, [&](const Kept& k) { return k.key == key || now - k.at >= kAgainMs; });
  g_kept.push_back({std::move(key), now, r.out});
  return r.out;
}

void DropPkgConfig() {
  std::lock_guard l(g_mu);
  g_kept.clear();
}

}  // namespace lang::go
