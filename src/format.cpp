#include "format.h"

#include <shlwapi.h>

#include "chrome.h"
#include "commands.h"
#include "editor.h"
#include "gfx.h"
#include "languages.h"
#include "linediff.h"
#include "mdedit.h"
#include "netio.h"
#include "proc.h"
#include "settings.h"
#include "textio.h"
#include "workbench.h"

namespace formatter {
namespace {

constexpr size_t kMaxBytes = 16u << 20;  // larger documents are not formatted
constexpr int kMaxParallel = 4;          // formatters running at once (Save All)
constexpr UINT_PTR kTickTimer = 0x464D;  // on the main window, with its own TIMERPROC

// ---------------------------------------------------------------- JSON (package.json, .glance/format.json)
struct JVal {
  enum Kind { Null, Other, Str, Arr, Obj } kind = Null;
  string s;
  std::vector<JVal> arr;
  std::vector<std::pair<string, JVal>> obj;
  const JVal* Get(std::string_view k) const {
    if (kind == Obj)
      for (auto& [key, v] : obj)
        if (key == k) return &v;
    return nullptr;
  }
};

class Json {
 public:
  explicit Json(std::string_view t) : p_(t.data()), e_(t.data() + t.size()) {
    if (e_ - p_ >= 3 && memcmp(p_, "\xEF\xBB\xBF", 3) == 0) p_ += 3;
  }
  bool Parse(JVal& v) { return Value(v, 0); }

 private:
  const char *p_, *e_;
  void Ws() {
    for (;;) {
      while (p_ < e_ && (unsigned char)*p_ <= ' ') p_++;
      if (e_ - p_ >= 2 && p_[0] == '/' && p_[1] == '/') {
        while (p_ < e_ && *p_ != '\n') p_++;
      } else if (e_ - p_ >= 2 && p_[0] == '/' && p_[1] == '*') {
        p_ += 2;
        while (e_ - p_ >= 2 && !(p_[0] == '*' && p_[1] == '/')) p_++;
        p_ = e_ - p_ >= 2 ? p_ + 2 : e_;
      } else return;
    }
  }
  static void Utf8(string& out, uint32_t cp) {
    if (cp < 0x80) out += (char)cp;
    else if (cp < 0x800) out += (char)(0xC0 | (cp >> 6)), out += (char)(0x80 | (cp & 63));
    else if (cp < 0x10000)
      out += (char)(0xE0 | (cp >> 12)), out += (char)(0x80 | ((cp >> 6) & 63)), out += (char)(0x80 | (cp & 63));
    else
      out += (char)(0xF0 | (cp >> 18)), out += (char)(0x80 | ((cp >> 12) & 63)), out += (char)(0x80 | ((cp >> 6) & 63)),
          out += (char)(0x80 | (cp & 63));
  }
  bool Hex4(uint32_t& v) {
    if (e_ - p_ < 4) return false;
    v = 0;
    for (int i = 0; i < 4; i++) {
      char c = *p_++;
      v <<= 4;
      if (c >= '0' && c <= '9') v |= c - '0';
      else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
      else return false;
    }
    return true;
  }
  bool String(string& out) {
    p_++;
    while (p_ < e_) {
      char c = *p_++;
      if (c == '"') return true;
      if (c != '\\') {
        out += c;
        continue;
      }
      if (p_ >= e_) return false;
      switch (char x = *p_++) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u': {
          uint32_t cp;
          if (!Hex4(cp)) return false;
          if (cp >= 0xD800 && cp < 0xDC00 && e_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
            p_ += 2;
            uint32_t lo;
            if (!Hex4(lo)) return false;
            if (lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          }
          Utf8(out, cp);
          break;
        }
        default: out += x;
      }
    }
    return false;
  }
  bool Value(JVal& v, int depth) {
    Ws();
    if (p_ >= e_ || depth > 64) return false;
    char c = *p_;
    if (c == '{' || c == '[') {
      bool isObj = c == '{';
      v.kind = isObj ? JVal::Obj : JVal::Arr;
      p_++;
      for (;;) {
        Ws();
        if (p_ < e_ && *p_ == (isObj ? '}' : ']')) {
          p_++;
          return true;
        }
        string key;
        if (isObj) {
          if (p_ >= e_ || *p_ != '"' || !String(key)) return false;
          Ws();
          if (p_ >= e_ || *p_ != ':') return false;
          p_++;
        }
        JVal child;
        if (!Value(child, depth + 1)) return false;
        if (isObj) v.obj.emplace_back(std::move(key), std::move(child));
        else v.arr.push_back(std::move(child));
        Ws();
        if (p_ < e_ && *p_ == ',') p_++;
        else if (p_ < e_ && *p_ == (isObj ? '}' : ']')) continue;
        else return false;
      }
    }
    if (c == '"') {
      v.kind = JVal::Str;
      return String(v.s);
    }
    v.kind = JVal::Other;  // number, true, false, null
    while (p_ < e_ && *p_ != ',' && *p_ != '}' && *p_ != ']' && (unsigned char)*p_ > ' ') p_++;
    return true;
  }
};

bool ReadJson(const wstring& path, JVal& v) {
  string t;
  return ReadAll(path, t, 4u << 20) && Json(t).Parse(v) && v.kind == JVal::Obj;
}

// ---------------------------------------------------------------- discovery
std::vector<wstring> Ancestors(const wstring& dir) {  // dir, its parent, ... the drive root
  std::vector<wstring> r;
  wstring d = dir;
  for (int i = 0; i < 64 && !d.empty(); i++) {
    r.push_back(d);
    wstring p = PathParent(d);
    if (p.empty() || p == d) break;
    d = p;
  }
  return r;
}

bool HasExt(const wchar_t* list, const wstring& ext) {
  if (ext.empty()) return false;
  wstring l = wstring(L" ") + list + L" ";
  return l.find(L" " + ext + L" ") != wstring::npos;
}

const wchar_t* kWebExts = L"js mjs cjs jsx ts mts cts tsx json jsonc json5 css scss less html htm vue md markdown mdx yaml yml graphql gql hbs handlebars";
const wchar_t* kBiomeExts = L"js mjs cjs jsx ts mts cts tsx json jsonc css graphql gql";
const wchar_t* kClangExts = L"c h cc cpp cxx c++ hpp hh hxx h++ inl ipp ixx cppm tpp m mm cs java proto";
const wchar_t* kClangJsExts = L"js mjs cjs jsx ts mts cts tsx";  // clang-format too, when the project has no prettier / biome
const wchar_t* kPyExts = L"py pyi pyw";

enum class Fam { None, Web, Clang, Python, Go, Rust };

Fam FamilyOf(const wstring& ext, const wstring& langId) {
  if (HasExt(kWebExts, ext)) return Fam::Web;
  if (HasExt(kClangExts, ext)) return Fam::Clang;
  if (HasExt(kPyExts, ext)) return Fam::Python;
  if (ext == L"go") return Fam::Go;
  if (ext == L"rs") return Fam::Rust;
  static const std::pair<const wchar_t*, Fam> byLang[] = {
      {L"javascript", Fam::Web}, {L"typescript", Fam::Web}, {L"json", Fam::Web}, {L"css", Fam::Web},
      {L"markdown", Fam::Web},   {L"yaml", Fam::Web},       {L"cpp", Fam::Clang}, {L"c", Fam::Clang},
      {L"csharp", Fam::Clang},   {L"java", Fam::Clang},     {L"python", Fam::Python}, {L"go", Fam::Go},
      {L"rust", Fam::Rust}};
  for (auto& [id, f] : byLang)
    if (langId == id) return f;
  return Fam::None;
}

wstring ProgramFiles() {
  wchar_t pf[MAX_PATH] = L"C:\\Program Files";
  GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
  return pf;
}

wstring EnvVar(const wchar_t* name) {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetEnvironmentVariableW(name, buf, (DWORD)std::size(buf));
  return n && n < std::size(buf) ? wstring(buf, n) : wstring();
}

wstring FirstFile(std::initializer_list<wstring> paths) {
  for (auto& p : paths)
    if (!p.empty() && IsFile(p)) return p;
  return {};
}

// Visual Studio installations (their C++ tools bring clang-format), from the installer's instance records.
std::vector<wstring> VsInstalls() {
  static std::vector<wstring> list = [] {
    std::vector<wstring> r;
    wchar_t pd[MAX_PATH] = L"C:\\ProgramData";
    GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    wstring base = wstring(pd) + L"\\Microsoft\\VisualStudio\\Packages\\_Instances";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((base + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        JVal v;
        if (ReadJson(base + L"\\" + fd.cFileName + L"\\state.json", v))
          if (const JVal* p = v.Get("installationPath"); p && p->kind == JVal::Str) r.push_back(Widen(p->s));
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
    // the default locations too (installer records missing or unreadable)
    for (const wchar_t* root : {L"%ProgramFiles%", L"%ProgramFiles(x86)%"}) {
      wchar_t exp[MAX_PATH];
      ExpandEnvironmentStringsW((wstring(root) + L"\\Microsoft Visual Studio").c_str(), exp, MAX_PATH);
      HANDLE hv = FindFirstFileW((wstring(exp) + L"\\*").c_str(), &fd);
      if (hv == INVALID_HANDLE_VALUE) continue;
      std::vector<wstring> versions;
      do
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.') versions.push_back(wstring(exp) + L"\\" + fd.cFileName);
      while (FindNextFileW(hv, &fd));
      FindClose(hv);
      for (auto& v : versions) {
        HANDLE he = FindFirstFileW((v + L"\\*").c_str(), &fd);
        if (he == INVALID_HANDLE_VALUE) continue;
        do
          if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.') r.push_back(v + L"\\" + fd.cFileName);
        while (FindNextFileW(he, &fd));
        FindClose(he);
      }
    }
    return r;
  }();
  return list;
}

wstring FindClangFormat() {
  static std::once_flag once;
  static wstring found;
  std::call_once(once, [] {
    found = FindExe(L"clang-format");
    if (found.empty()) found = FirstFile({ProgramFiles() + L"\\LLVM\\bin\\clang-format.exe"});
    if (found.empty())
      for (auto& vs : VsInstalls()) {
        found = FirstFile({vs + L"\\VC\\Tools\\Llvm\\x64\\bin\\clang-format.exe", vs + L"\\VC\\Tools\\Llvm\\bin\\clang-format.exe",
                           vs + L"\\VC\\Tools\\Llvm\\ARM64\\bin\\clang-format.exe"});
        if (!found.empty()) break;
      }
  });
  return found;
}

// node_modules\.bin\<name>.cmd nearest to the file, walking up
wstring NodeBin(const std::vector<wstring>& dirs, const wchar_t* name) {
  for (auto& d : dirs)
    if (wstring p = PathJoin(d, wstring(L"node_modules\\.bin\\") + name + L".cmd"); IsFile(p)) return p;
  return {};
}

// a Python tool: the project's virtual environment first (nearest .venv / venv), then VIRTUAL_ENV, then PATH
wstring PyTool(const std::vector<wstring>& dirs, const wchar_t* name) {
  wstring exe = wstring(name) + L".exe";
  for (auto& d : dirs)
    for (const wchar_t* venv : {L".venv", L"venv", L"env"})
      if (wstring p = PathJoin(d, wstring(venv) + L"\\Scripts\\" + exe); IsFile(p)) return p;
  if (wstring v = EnvVar(L"VIRTUAL_ENV"); !v.empty())
    if (wstring p = PathJoin(v, L"Scripts\\" + exe); IsFile(p)) return p;
  return FindExe(name);
}

bool DepHas(const JVal& pkg, std::string_view name) {
  for (const char* k : {"dependencies", "devDependencies", "peerDependencies", "optionalDependencies"})
    if (const JVal* d = pkg.Get(k); d && d->Get(name)) return true;
  return false;
}

wstring ExpandVars(wstring s, const wstring& file, const wstring& folder) {
  auto rep = [&](const wchar_t* var, const wstring& val) {
    for (size_t i; (i = s.find(var)) != wstring::npos;) s.replace(i, wcslen(var), val);
  };
  wstring ext = PathExt(file);
  rep(L"${file}", file);
  rep(L"${fileBasename}", PathName(file));
  rep(L"${fileDirname}", PathParent(file));
  rep(L"${fileExtname}", ext.empty() ? L"" : L"." + ext);
  rep(L"${workspaceFolder}", folder);
  return s;
}

// the folder open in the window (a resolve on a worker reads the copy taken when it was asked: ResolveSoon)
thread_local const wstring* t_root = nullptr;
wstring WindowRoot() { return t_root ? *t_root : g_wb ? g_wb->root : wstring(); }

// user commands: .glance/format.json (nearest, walking up) and glance.ini [formatters]. Keys: "*.ext" patterns
// (matched on the file name) or language ids; "" turns formatting off for those files.
bool Override(const wstring& path, const wstring& langId, const std::vector<wstring>& dirs, Spec& sp) {
  wstring name = PathName(path);
  auto pick = [&](const std::vector<std::pair<wstring, wstring>>& entries, const wstring& source, const wstring& folder) {
    const std::pair<wstring, wstring>* hit = nullptr;
    for (auto& e : entries)  // patterns first: more specific than a language
      if (e.first.find_first_of(L"*?") != wstring::npos && PathMatchSpecW(name.c_str(), e.first.c_str())) {
        hit = &e;
        break;
      }
    if (!hit)
      for (auto& e : entries)
        if (IEq(e.first, langId)) {
          hit = &e;
          break;
        }
    if (!hit) return false;
    sp.reason = source + L" (" + hit->first + L")";
    sp.cwd = folder;
    if (Trim(hit->second).empty()) {
      sp.found = false;
      sp.configured = false;
      sp.missing = L"格式化已在 " + source + L" 中对这类文件关闭 (" + hit->first + L")。";
      return true;
    }
    sp.found = sp.configured = true;
    sp.name = L"format.json";
    wstring cmd = Trim(hit->second);
    // the program's name, for the messages (past a launcher: "npx prettier", "python -m black", "node x.js")
    sp.name.clear();
    for (size_t i = 0; i < cmd.size() && sp.name.empty();) {
      while (i < cmd.size() && cmd[i] == L' ') i++;
      size_t e = cmd[i] == L'"' ? cmd.find(L'"', i + 1) : cmd.find(L' ', i);
      wstring tok = cmd.substr(i + (cmd[i] == L'"'), (e == wstring::npos ? cmd.size() : e) - i - (cmd[i] == L'"'));
      i = e == wstring::npos ? cmd.size() : e + 1;
      if (tok.empty() || tok[0] == L'-') continue;
      wstring base = PathName(tok);
      if (size_t dot = base.rfind(L'.'); dot != wstring::npos && dot > 0) base.resize(dot);
      static const wchar_t* launchers[] = {L"node", L"npx", L"pnpm", L"yarn", L"npm", L"bun", L"bunx", L"deno", L"python",
                                           L"python3", L"py", L"uv", L"uvx", L"pipx", L"cmd", L"pwsh", L"powershell", L"dotnet", L"run", L"exec", L"dlx"};
      bool launcher = false;
      for (auto* l : launchers) launcher = launcher || IEq(base, l);
      if (!launcher) sp.name = base;
    }
    if (sp.name.empty()) sp.name = L"format.json";
    sp.shell = ExpandVars(cmd, path, folder);
    return true;
  };
  for (auto& d : dirs) {
    wstring f = PathJoin(d, L".glance\\format.json");
    if (!IsFile(f)) continue;
    JVal v;
    if (!ReadJson(f, v)) continue;
    std::vector<std::pair<wstring, wstring>> entries;
    for (auto& [k, val] : v.obj)
      if (val.kind == JVal::Str) entries.emplace_back(Widen(k), Widen(val.s));
    if (pick(entries, PathJoin(d, L".glance\\format.json"), d)) return true;
  }
  // glance.ini [formatters]
  std::vector<wchar_t> buf(16384);
  DWORD n = GetPrivateProfileSectionW(L"formatters", buf.data(), (DWORD)buf.size(), settings::Path().c_str());
  std::vector<std::pair<wstring, wstring>> entries;
  for (const wchar_t* p = buf.data(); p < buf.data() + n && *p; p += wcslen(p) + 1) {
    wstring kv = p;
    size_t eq = kv.find(L'=');
    if (eq != wstring::npos && kv[0] != L';') entries.emplace_back(Trim(kv.substr(0, eq)), Trim(kv.substr(eq + 1)));
  }
  wstring top = WindowRoot(), root = !top.empty() && PathUnder(path, top) ? top : PathParent(path);
  return pick(entries, L"glance.ini [formatters]", root);
}

wstring MissingText(Fam fam, const wstring& langName, const wstring& langId) {
  switch (fam) {
    case Fam::Web:
      return L"没有找到适用于 " + langName + L" 的格式化工具。在项目中配置 prettier（.prettierrc 或 package.json）或 biome（biome.json），或在 .glance/format.json 中指定命令。";
    case Fam::Clang:
      return L"没有找到适用于 " + langName + L" 的格式化工具。在项目中添加 .clang-format（clang-format），或在 .glance/format.json 中指定命令。";
    case Fam::Python:
      return L"没有找到适用于 Python 的格式化工具。在项目中配置 ruff 或 black，或在 .glance/format.json 中指定命令。";
    case Fam::Go: return L"没有找到 gofmt。安装 Go 并把它加入 PATH，或在 .glance/format.json 中指定命令。";
    case Fam::Rust: return L"没有找到 rustfmt。用 rustup component add rustfmt 安装，或在 .glance/format.json 中指定命令。";
    default:
      return L"Glance 不知道用什么格式化 " + langName + L" 文件。可以在 .glance/format.json 中为它指定命令，例如 { \"" +
             (langId.empty() ? wstring(L"*.ext") : langId) + L"\": \"工具 --参数 -\" }（从标准输入读、向标准输出写）。";
  }
}
}  // namespace

wstring Spec::CommandLine() const { return shell.empty() ? QuoteArg(exe) + (args.empty() ? L"" : L" " + args) : shell; }

Spec Resolve(const wstring& path, const wstring& langId, const wstring& langName) {
  Spec sp;
  std::vector<wstring> dirs = Ancestors(PathParent(path));
  if (Override(path, langId, dirs, sp)) return sp;
  wstring ext = PathExt(path);
  Fam fam = FamilyOf(ext, langId);
  wstring qpath = QuoteArg(path);
  sp.missing = MissingText(fam, langName.empty() ? ext : langName, langId);
  auto use = [&](const wstring& name, const wstring& exe, const wstring& args, const wstring& cwd, const wstring& reason, int ranges) {
    sp.name = name;
    sp.exe = exe;
    sp.args = args;
    sp.cwd = cwd;
    sp.reason = reason;
    sp.ranges = ranges;
    sp.configured = true;
    sp.found = !exe.empty();
  };
  if (fam == Fam::Web) {
    static const wchar_t* prettierFiles[] = {
        L".prettierrc", L".prettierrc.json", L".prettierrc.yaml", L".prettierrc.yml", L".prettierrc.json5",
        L".prettierrc.js", L".prettierrc.cjs", L".prettierrc.mjs", L".prettierrc.ts", L".prettierrc.cts",
        L".prettierrc.mts", L".prettierrc.toml", L"prettier.config.js", L"prettier.config.cjs", L"prettier.config.mjs",
        L"prettier.config.ts", L"prettier.config.cts", L"prettier.config.mts"};
    wstring tool, cfgDir, reason;
    bool cfgFile = false;  // a configuration file (else only a dependency in package.json)
    for (auto& d : dirs) {
      for (auto* f : prettierFiles)
        if (IsFile(PathJoin(d, f))) {
          tool = L"prettier", cfgDir = d, reason = PathJoin(d, f), cfgFile = true;
          break;
        }
      if (tool.empty() && HasExt(kBiomeExts, ext))
        for (auto* f : {L"biome.json", L"biome.jsonc"})
          if (IsFile(PathJoin(d, f))) {
            tool = L"biome", cfgDir = d, reason = PathJoin(d, f), cfgFile = true;
            break;
          }
      if (tool.empty()) {
        wstring pj = PathJoin(d, L"package.json");
        JVal pkg;
        if (IsFile(pj) && ReadJson(pj, pkg)) {
          if (pkg.Get("prettier")) tool = L"prettier", cfgDir = d, reason = pj + L" (\"prettier\")", cfgFile = true;
          else if (DepHas(pkg, "prettier")) tool = L"prettier", cfgDir = d, reason = pj + L" (依赖 prettier)";
          else if (HasExt(kBiomeExts, ext) && DepHas(pkg, "@biomejs/biome")) tool = L"biome", cfgDir = d, reason = pj + L" (依赖 @biomejs/biome)";
        }
      }
      if (!tool.empty()) break;
    }
    if (tool == L"prettier") {
      wstring exe = NodeBin(dirs, L"prettier");
      if (exe.empty() && cfgFile) exe = FindExe(L"prettier.cmd");
      if (exe.empty() && cfgFile) exe = FindExe(L"prettier");
      use(L"prettier", exe, L"--stdin-filepath " + qpath, cfgDir, reason, 1);
      if (!sp.found)
        sp.missing = L"项目使用 prettier（" + reason + L"），但没有找到 prettier：在 " + cfgDir + L" 中运行 npm install（或全局安装 prettier）。";
      return sp;
    }
    if (tool == L"biome") {
      wstring exe = NodeBin(dirs, L"biome");
      if (exe.empty()) exe = FindExe(L"biome");
      if (exe.empty()) exe = FindExe(L"biome.cmd");
      use(L"biome", exe, L"format --stdin-file-path=" + qpath, cfgDir, reason, 0);
      if (!sp.found) sp.missing = L"项目使用 biome（" + reason + L"），但没有找到 biome：在 " + cfgDir + L" 中运行 npm install。";
      return sp;
    }
    if (!HasExt(kClangJsExts, ext)) return sp;
    fam = Fam::Clang;  // JavaScript / TypeScript without prettier or biome: clang-format, if the project has it
  }
  if (fam == Fam::Clang) {
    for (auto& d : dirs)
      for (auto* f : {L".clang-format", L"_clang-format"})
        if (IsFile(PathJoin(d, f))) {
          wstring exe = NodeBin(dirs, L"clang-format");
          if (exe.empty()) exe = FindClangFormat();
          use(L"clang-format", exe, L"--assume-filename=" + qpath, d, PathJoin(d, f), 2);
          if (!sp.found)
            sp.missing = L"项目有 " + PathJoin(d, f) + L"，但没有找到 clang-format。安装 LLVM（或 Visual Studio 的 C++ Clang 工具）并把它加入 PATH。";
          return sp;
        }
    return sp;
  }
  if (fam == Fam::Python) {
    for (auto& d : dirs) {
      wstring tool, reason;
      for (auto* f : {L"ruff.toml", L".ruff.toml"})
        if (IsFile(PathJoin(d, f))) {
          tool = L"ruff", reason = PathJoin(d, f);
          break;
        }
      if (tool.empty()) {
        wstring pp = PathJoin(d, L"pyproject.toml");
        string t;
        if (IsFile(pp) && ReadAll(pp, t, 4u << 20)) {
          if (t.find("[tool.ruff.format]") != string::npos) tool = L"ruff", reason = pp + L" [tool.ruff.format]";
          else if (t.find("[tool.black]") != string::npos) tool = L"black", reason = pp + L" [tool.black]";
          else if (t.find("[tool.ruff") != string::npos) tool = L"ruff", reason = pp + L" [tool.ruff]";
        }
      }
      if (tool.empty()) continue;
      if (tool == L"ruff") use(L"ruff", PyTool(dirs, L"ruff"), L"format --stdin-filename " + qpath + L" -", d, reason, 3);
      else use(L"black", PyTool(dirs, L"black"), L"-q --stdin-filename " + qpath + L" -", d, reason, 4);
      if (!sp.found)
        sp.missing = L"项目使用 " + tool + L"（" + reason + L"），但没有找到 " + tool + L"：在虚拟环境 (.venv) 中安装它，或把它加入 PATH。";
      return sp;
    }
    return sp;
  }
  if (fam == Fam::Go) {
    wstring mod;
    for (auto& d : dirs)
      if (IsFile(PathJoin(d, L"go.mod"))) {
        mod = d;
        break;
      }
    wstring exe = FindExe(L"gofmt");
    if (exe.empty()) exe = FirstFile({ProgramFiles() + L"\\Go\\bin\\gofmt.exe", EnvVar(L"GOROOT").empty() ? L"" : EnvVar(L"GOROOT") + L"\\bin\\gofmt.exe"});
    use(L"gofmt", exe, L"", mod.empty() ? PathParent(path) : mod, mod.empty() ? L"Go 的标准格式" : PathJoin(mod, L"go.mod"), 0);
    sp.configured = !mod.empty();
    return sp;
  }
  if (fam == Fam::Rust) {
    wstring cargo, cfg;
    for (auto& d : dirs) {
      if (cfg.empty())
        for (auto* f : {L"rustfmt.toml", L".rustfmt.toml"})
          if (IsFile(PathJoin(d, f))) cfg = PathJoin(d, f);
      if (cargo.empty() && IsFile(PathJoin(d, L"Cargo.toml"))) cargo = d;
    }
    wstring edition = L"2021";
    if (!cargo.empty()) {
      string t;
      if (ReadAll(PathJoin(cargo, L"Cargo.toml"), t, 1u << 20))
        if (size_t i = t.find("edition"); i != string::npos) {
          size_t q = t.find('"', i), q2 = q == string::npos ? q : t.find('"', q + 1);
          if (q2 != string::npos && q2 - q == 5 && t.find('\n', i) > q) edition = Widen(t.substr(q + 1, 4));
        }
    }
    wstring exe = FindExe(L"rustfmt");
    if (exe.empty() && !EnvVar(L"USERPROFILE").empty()) exe = FirstFile({EnvVar(L"USERPROFILE") + L"\\.cargo\\bin\\rustfmt.exe"});
    use(L"rustfmt", exe, L"--edition " + edition, cargo.empty() ? PathParent(path) : cargo,
        !cfg.empty() ? cfg : !cargo.empty() ? PathJoin(cargo, L"Cargo.toml") : L"Rust 的标准格式", 0);
    sp.configured = !cargo.empty() || !cfg.empty();
    return sp;
  }
  return sp;
}

namespace {
std::mutex g_cacheMu;
std::unordered_map<wstring, std::pair<uint64_t, Spec>> g_cache;  // path|lang -> (when, spec)
// path|lang -> who waits for it (ResolveSoon; UI thread)
std::unordered_map<wstring, std::shared_ptr<std::vector<std::function<void(const Spec&)>>>> g_resolving;
// a network path: looked up much less often (each lookup there can take seconds)
uint64_t CacheMs(const wstring& path) { return IsNetworkPath(path) ? 30000 : 3000; }
}  // namespace

Spec ResolveFor(const Doc* d) {
  if (!d || d->path.empty()) {
    Spec sp;
    sp.missing = L"请先保存文件：格式化工具要根据文件的位置和类型找到项目的配置。";
    return sp;
  }
  wstring id = d->lang ? d->lang->id : L"", name = d->lang ? d->lang->name : L"";
  wstring key = Lower(d->path) + L"|" + id;
  uint64_t now = NowMs();
  {
    std::lock_guard lk(g_cacheMu);
    if (auto it = g_cache.find(key); it != g_cache.end() && now - it->second.first < CacheMs(d->path)) return it->second.second;
  }
  Spec sp = Resolve(d->path, id, name);
  std::lock_guard lk(g_cacheMu);
  if (g_cache.size() > 200) g_cache.clear();
  g_cache[key] = {now, sp};
  return sp;
}

// ResolveFor without waiting for a share that is slow to answer: a file on a network path is resolved on a worker
// (each of the many files looked for walking up its folders can take long). True with *out when known within the
// wait (or cached: kept 30 s there); else false and `then` runs on the UI thread with the answer (callers asking
// for the same file meanwhile wait for the same resolve). A local file: ResolveFor, right here.
bool ResolveSoon(const Doc* d, Spec* out, std::function<void(const Spec&)> then) {
  if (!d || d->path.empty() || !IsNetworkPath(d->path)) {
    if (out) *out = ResolveFor(d);
    return true;
  }
  wstring id = d->lang ? d->lang->id : L"", name = d->lang ? d->lang->name : L"", path = d->path;
  wstring key = Lower(path) + L"|" + id;
  {
    std::lock_guard lk(g_cacheMu);
    if (auto it = g_cache.find(key); it != g_cache.end() && NowMs() - it->second.first < CacheMs(path)) {
      if (out) *out = it->second.second;
      return true;
    }
  }
  if (auto it = g_resolving.find(key); it != g_resolving.end()) {
    if (then) it->second->push_back(std::move(then));
    return false;
  }
  auto waiters = std::make_shared<std::vector<std::function<void(const Spec&)>>>();
  if (then) waiters->push_back(std::move(then));
  g_resolving[key] = waiters;
  auto sp = std::make_shared<Spec>();
  auto late = std::make_shared<bool>(false);
  auto known = std::make_shared<bool>(false);
  wstring root = g_wb ? g_wb->root : wstring();
  *late = RunSoon([sp, path, id, name, root, known] {
    netio::TestDelay(path);
    t_root = &root;
    ScopeExit end([] { t_root = nullptr; });
    *sp = Resolve(path, id, name);
    *known = true;
  }, [sp, key, waiters, late, known] {
    if (*known) {
      std::lock_guard lk(g_cacheMu);
      if (g_cache.size() > 200) g_cache.clear();
      g_cache[key] = {NowMs(), *sp};
    }
    g_resolving.erase(key);
    if (*late)
      for (auto& w : *waiters) w(*sp);
  }, kNoMemDone);
  if (!*late && out) *out = *sp;
  return !*late;
}

// ---------------------------------------------------------------- running a formatter
namespace {
struct RunResult {
  int code = -1;
  string out, err;
  bool timedOut = false, cancelled = false;
  wstring launchErr;
  uint64_t ms = 0;
};

std::vector<wchar_t> EnvBlock() {
  static const wchar_t* add[] = {L"NO_COLOR=1", L"FORCE_COLOR=0", L"PYTHONUTF8=1", L"PYTHONIOENCODING=utf-8"};
  std::vector<wchar_t> env;
  wchar_t* cur = GetEnvironmentStringsW();
  for (wchar_t* p = cur; *p; p += wcslen(p) + 1) {
    std::wstring_view kv(p);
    bool skip = false;
    for (auto* a : add) skip = skip || IStarts(kv, std::wstring_view(a).substr(0, wcschr(a, L'=') - a + 1));
    if (skip) continue;
    env.insert(env.end(), kv.begin(), kv.end());
    env.push_back(0);
  }
  FreeEnvironmentStringsW(cur);
  for (auto* a : add) {
    env.insert(env.end(), a, a + wcslen(a));
    env.push_back(0);
  }
  env.push_back(0);
  return env;
}

// (read to the end in any case: what writes into it must not wait for us)
void ReadPipe(HANDLE h, string* out, std::atomic<bool>* lost) {
  char buf[65536];
  DWORD n;
  while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n)
    if (*lost || !job::Try([&] { out->append(buf, n); })) *lost = true;
}

// Runs `cmdline` in a job object (the whole process tree dies with it), `input` on stdin; stops it after
// `timeoutMs` or when `cancel` is signaled.
RunResult Exec(const wstring& cmdline, const wstring& cwd, const string& input, DWORD timeoutMs, HANDLE cancel) {
  RunResult res;
  uint64_t t0 = NowMs();
  // The pipes are created not inheritable, and the child is given exactly its own three ends (a handle list):
  // formatters started at the same time (Save All) must not inherit each other's pipes, or one's output only
  // ends when the slowest of them exits.
  HANDLE outR, outW, errR, errW, inR, inW;
  if (!CreatePipe(&outR, &outW, nullptr, 0)) return res.launchErr = LastErrorText(), res;
  if (!CreatePipe(&errR, &errW, nullptr, 0)) {
    CloseHandle(outR), CloseHandle(outW);
    return res.launchErr = LastErrorText(), res;
  }
  if (!CreatePipe(&inR, &inW, nullptr, 0)) {
    CloseHandle(outR), CloseHandle(outW), CloseHandle(errR), CloseHandle(errW);
    return res.launchErr = LastErrorText(), res;
  }
  HANDLE inherit[3] = {outW, errW, inR};
  for (HANDLE h : inherit) SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(si);
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdOutput = outW;
  si.StartupInfo.hStdError = errW;
  si.StartupInfo.hStdInput = inR;
  SIZE_T attrSize = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
  std::vector<char> attrBuf(attrSize);
  auto attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
  bool haveList = attrSize && InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize);
  if (haveList && !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr)) {
    DeleteProcThreadAttributeList(attrs);
    haveList = false;
  }
  if (haveList) si.lpAttributeList = attrs;
  PROCESS_INFORMATION pi{};
  wstring cmd = cmdline;
  std::vector<wchar_t> env = EnvBlock();
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
  }
  BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED |
                               (haveList ? EXTENDED_STARTUPINFO_PRESENT : 0),
                           env.data(), cwd.empty() || !IsDir(cwd) ? nullptr : cwd.c_str(), &si.StartupInfo, &pi);
  DWORD launchErr = ok ? 0 : GetLastError();
  if (haveList) DeleteProcThreadAttributeList(attrs);
  CloseHandle(outW);
  CloseHandle(errW);
  CloseHandle(inR);
  if (!ok) {
    res.launchErr = LastErrorText(launchErr);
    CloseHandle(outR), CloseHandle(errR), CloseHandle(inW);
    if (job) CloseHandle(job);
    return res;
  }
  if (job && !AssignProcessToJobObject(job, pi.hProcess)) {
    CloseHandle(job);
    job = nullptr;
  }
  std::atomic<bool> lost{false};
  job::Thread outThread([&] { ReadPipe(outR, &res.out, &lost); }), errThread([&] { ReadPipe(errR, &res.err, &lost); });
  job::Thread inThread([inW, &input] {
    DWORD w;
    size_t done = 0;
    while (done < input.size() &&
           WriteFile(inW, input.data() + done, (DWORD)std::min<size_t>(input.size() - done, 1 << 20), &w, nullptr))
      done += w;
    CloseHandle(inW);
  });
  if (!inThread.joinable()) CloseHandle(inW);
  if (!outThread.joinable() || !errThread.joinable() || !inThread.joinable()) {  // (it has not run yet)
    lost = true;
    TerminateProcess(pi.hProcess, 1);
  }
  ResumeThread(pi.hThread);
  HANDLE waits[2] = {pi.hProcess, cancel};
  DWORD w = WaitForMultipleObjects(cancel ? 2 : 1, waits, FALSE, timeoutMs);
  if (w != WAIT_OBJECT_0) {
    res.timedOut = w == WAIT_TIMEOUT;
    res.cancelled = !res.timedOut;
  }
  // the whole tree goes: a hung formatter, and anything it left behind holding the pipes
  if (job) TerminateJobObject(job, 1);
  if (res.timedOut || res.cancelled) TerminateProcess(pi.hProcess, 1);
  WaitForSingleObject(pi.hProcess, 5000);
  auto joinSoon = [](job::Thread& t) {  // a pipe held open by a process outside the job must not hang us
    if (!t.joinable()) return;
    if (WaitForSingleObject((HANDLE)t.native_handle(), 3000) == WAIT_TIMEOUT) CancelSynchronousIo((HANDLE)t.native_handle());
    t.join();
  };
  joinSoon(outThread);
  joinSoon(errThread);
  joinSoon(inThread);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  res.code = (int)code;
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  CloseHandle(outR);
  CloseHandle(errR);
  if (job) CloseHandle(job);
  res.ms = NowMs() - t0;
  if (lost) {  // (a part of the output would be taken for the formatted text)
    res = {};
    res.launchErr = kNoMemText;
  }
  return res;
}

// ---------------------------------------------------------------- text helpers
string ToLf(std::string_view s, int eol) {
  string r;
  r.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') continue;
    if (s[i] == '\r' && eol == SC_EOL_CR) {
      r += '\n';
      continue;
    }
    r += s[i];
  }
  return r;
}

string FromLf(std::string_view s, int eol) {  // (any CRLF from the formatter first becomes LF)
  string lf = ToLf(s, SC_EOL_LF);
  if (eol == SC_EOL_LF) return lf;
  string r;
  r.reserve(lf.size() + lf.size() / 16);
  for (char c : lf) {
    if (c == '\n') r += eol == SC_EOL_CRLF ? "\r\n" : "\r";
    else r += c;
  }
  return r;
}

size_t LfOffset(std::string_view s, size_t pos) {  // a position of the document text in its LF form
  size_t crlf = 0;
  for (size_t i = 0; i + 1 < s.size() && i < pos; i++)
    if (s[i] == '\r' && s[i + 1] == '\n') crlf++;
  return pos - crlf;
}

struct LineCol {
  int line = 1, col = 1;  // 1-based; col in code points
};
LineCol LineColOf(std::string_view lf, size_t off) {
  LineCol r;
  size_t ls = 0;
  for (size_t i = 0; i < off && i < lf.size(); i++)
    if (lf[i] == '\n') r.line++, ls = i + 1;
  for (size_t i = ls; i < off && i < lf.size(); i++)
    if (((unsigned char)lf[i] & 0xC0) != 0x80) r.col++;
  return r;
}

size_t Utf16Offset(std::string_view lf, size_t off) {
  size_t n = 0;
  for (size_t i = 0; i < off && i < lf.size(); i++) {
    unsigned char c = (unsigned char)lf[i];
    if ((c & 0xC0) == 0x80) continue;
    n += c >= 0xF0 ? 2 : 1;
  }
  return n;
}

wstring FirstLines(const string& text, int maxLines, size_t maxChars = 600) {
  // ANSI colors stripped; blank lines dropped
  string clean;
  for (size_t i = 0; i < text.size(); i++) {
    if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '[') {
      size_t j = i + 2;
      while (j < text.size() && !((text[j] >= 'A' && text[j] <= 'Z') || (text[j] >= 'a' && text[j] <= 'z'))) j++;
      i = j;
      continue;
    }
    if (text[i] != '\r') clean += text[i];
  }
  wstring w = IsValidUtf8(clean.data(), clean.size()) ? Widen(clean) : Widen(clean, CP_ACP), r;
  int n = 0;
  for (auto& l : Split(w, L'\n')) {
    wstring t = Trim(l);
    if (t.empty()) continue;
    if (n++ >= maxLines) {
      r += maxLines == 1 ? L" …" : L"\n…";
      break;
    }
    if (!r.empty()) r += L"\n";
    r += l;
    if (r.size() > maxChars) {
      r.resize(maxChars);
      r += L"…";
      break;
    }
  }
  return r;
}

// ---------------------------------------------------------------- jobs
struct Job {
  int id = 0;
  std::weak_ptr<Doc> doc;
  const Doc* raw = nullptr;
  Spec spec;
  string snapshot;  // the document text when the job started (document line ends)
  int eol = SC_EOL_CRLF;
  bool selection = false;
  wstring rangeArgs;
  bool save = false;      // save the document once done
  bool saved = false;     // the save's time budget ran out: saved without formatting already
  bool launched = false;
  bool resolving = false;  // its formatter is still being looked for (a network path: ResolveSoon); not launched yet
  sptr_t selA = 0, selB = 0;  // selection: the range asked for (in the snapshot)
  bool userCancel = false;
  uint64_t started = 0;   // launch time
  uint64_t saveFrom = 0;  // when a save was asked of a job already running (its budget counts from then)
  HANDLE cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ~Job() {
    if (cancel) CloseHandle(cancel);
  }
};
std::vector<std::shared_ptr<Job>> g_jobs;
int g_jobSeq = 0;
wstring g_last = L"idle";  // outcome of the last job (test hook)
int g_lastSecond = -1;
struct Failure {
  std::weak_ptr<Doc> doc;
  uint64_t version = 0;
  wstring name, output;
} g_fail;
std::unordered_set<wstring> g_warnedMissing;  // format on save: "configured but not installed" said once per tool

DWORD HardTimeout() { return (DWORD)std::clamp(settings::GetInt(L"format", L"timeoutMs", 20000), 1000, 600000); }
uint64_t SaveBudget() { return (uint64_t)std::clamp(settings::GetInt(L"format", L"onSaveTimeoutMs", 3000), 200, 60000); }

void Finish(const std::shared_ptr<Job>& job, RunResult r);

void Launch(const std::shared_ptr<Job>& job) {
  job->launched = true;
  job->started = NowMs();
  const Spec& sp = job->spec;
  wstring line;
  if (!sp.shell.empty()) line = sp.shell + (job->rangeArgs.empty() ? L"" : L" " + job->rangeArgs);
  else line = QuoteArg(sp.exe) + (sp.args.empty() ? L"" : L" " + sp.args) + (job->rangeArgs.empty() ? L"" : L" " + job->rangeArgs);
  wstring ext = PathExt(sp.exe);
  if (!sp.shell.empty() || ext == L"cmd" || ext == L"bat") {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    line = QuoteArg(wstring(sys) + L"\\cmd.exe") + L" /d /s /c \"" + line + L"\"";
  }
  string input = ToLf(job->snapshot, job->eol);
  DWORD timeout = HardTimeout();
  StartJob([job, line, cwd = sp.cwd, input = std::move(input), timeout] {
    RunResult r = Exec(line, cwd, input, timeout, job->cancel);
    RunOnUI([job, r = std::move(r)]() mutable { Finish(job, std::move(r)); });
  }, [job] {
    RunResult r;
    r.launchErr = kNoMemText;
    Finish(job, std::move(r));
  });
}

void SaveNow(const DocPtr& d) {
  if (EditorGroup* g = g_wb->ActiveGroup()) g->Save(d.get(), false);
}

void CALLBACK Tick(HWND, UINT, UINT_PTR, DWORD);

void Pump() {
  int running = 0;
  for (auto& j : g_jobs) running += j->launched;
  for (auto& j : g_jobs)
    if (!j->launched && !j->resolving && running < kMaxParallel) Launch(j), running++;
  if (!g_jobs.empty()) SetTimer(g_mainHwnd, kTickTimer, 200, job::UiTimer<Tick>);
  else KillTimer(g_mainHwnd, kTickTimer);
}

// the time budget of a save ran out: the file is saved as it is, the formatter stopped
void SaveUnformatted(const std::shared_ptr<Job>& job) {
  job->saved = true;
  SetEvent(job->cancel);
  DocPtr d = job->doc.lock();
  if (!d) return;
  SaveNow(d);
  g_last = L"saved-unformatted";
  if (job->resolving)  // (a network path: looking for its formatter's configuration took the whole budget)
    return g_wb->Notify(Format(L"在 %.1f 秒内没有找到格式化工具的配置（网络位置）：已保存，未格式化。", SaveBudget() / 1000.0), 1);
  g_wb->Notify(Format(L"%s 在 %.1f 秒内没有完成：已保存，未格式化。可以稍后用 Shift+Alt+F 格式化。", job->spec.name.c_str(),
                      SaveBudget() / 1000.0),
               1);
}

void CALLBACK Tick(HWND, UINT, UINT_PTR, DWORD) {
  uint64_t now = NowMs();
  std::vector<std::shared_ptr<Job>> late;
  for (auto& j : g_jobs)
    if (j->save && !j->saved && (j->launched || j->resolving) && now - std::max(j->started, j->saveFrom) > SaveBudget()) late.push_back(j);
  for (auto& j : late) SaveUnformatted(j);
  int sec = -1;
  for (auto& j : g_jobs)
    if (j->launched || j->resolving) sec = std::max(sec, (int)((now - j->started) / 1000));
  if (sec != g_lastSecond) {
    g_lastSecond = sec;
    g_wb->UpdateStatus();
  }
}

void Finish(const std::shared_ptr<Job>& job, RunResult r) {
  g_jobs.erase(std::remove(g_jobs.begin(), g_jobs.end(), job), g_jobs.end());
  Pump();
  g_lastSecond = -1;
  g_wb->UpdateStatus();
  DocPtr d = job->doc.lock();
  if (!d || !d->sdoc) {
    g_last = L"closed";
    return;
  }
  if (job->saved) return;  // saved without formatting when the budget ran out; the result is too late
  const wstring& name = job->spec.name;
  auto fail = [&](const wstring& msg, const wstring& tag, const string& output) {
    g_last = tag;
    if (!output.empty()) {
      g_fail.doc = d;
      g_fail.version = d->version;
      g_fail.name = name;
      g_fail.output = Widen(output);
    }
    wstring more = output.find('\n') != string::npos && output.find('\n') + 1 < output.size()
                       ? L"  · 点击状态栏的“格式化失败”查看完整输出" : L"";
    if (job->save) {
      SaveNow(d);
      g_wb->Notify(L"已保存，未格式化: " + msg + more, 1);
    } else {
      g_wb->Notify(msg + more, 2);
    }
    g_wb->UpdateStatus();
  };
  if (r.cancelled) {
    g_last = L"cancelled";
    if (job->save) SaveNow(d);
    g_wb->Notify(job->save ? L"已取消格式化，文件已保存。" : L"已取消格式化。");
    return;
  }
  if (!r.launchErr.empty()) return fail(L"无法启动 " + name + L": " + r.launchErr, L"launch-failed", "");
  if (r.timedOut)
    return fail(Format(L"%s 在 %d 秒内没有完成，已终止。", name.c_str(), (int)(HardTimeout() / 1000)), L"timeout", r.err);
  if (r.code != 0) {
    const string& out = Trim(Widen(r.err)).empty() ? r.out : r.err;
    // its first line, short: the file named by its name, without prettier's "[error]" tag
    wstring first = FirstLines(out, 1, 400);
    for (const wstring& p : {d->path, [&] {
           wstring f = d->path;
           std::replace(f.begin(), f.end(), L'\\', L'/');
           return f;
         }()})
      for (size_t i; !p.empty() && (i = first.find(p)) != wstring::npos;) first.replace(i, p.size(), PathName(d->path));
    if (first.rfind(L"[error] ", 0) == 0) first.erase(0, 8);
    if (first.size() > 200) first = first.substr(0, 200) + L"…";
    return fail(name + Format(L" 报错 (退出码 %d)", r.code) + (first.empty() ? L"" : L": " + first),
                Format(L"error code=%d", r.code), out.empty() ? string("(没有输出)") : out);
  }
  string out = std::move(r.out);
  if (out.size() >= 3 && memcmp(out.data(), "\xEF\xBB\xBF", 3) == 0) out.erase(0, 3);
  if (!IsValidUtf8(out.data(), out.size())) return fail(name + L" 的输出不是 UTF-8 文本，未做更改。", L"error not-utf8", r.err);
  bool blankIn = job->snapshot.find_first_not_of(" \t\r\n") == string::npos;
  if (out.empty() && !blankIn) return fail(name + L" 没有输出任何内容，未做更改。", L"error empty", r.err);
  out = FromLf(out, job->eol);
  // where the text is: a view showing it (the active one first), else the helper view
  EditorGroup* view = nullptr;
  if (g_wb->ActiveGroup() && g_wb->ActiveGroup()->Attached() == d.get()) view = g_wb->ActiveGroup();
  for (int i = 0; i < g_wb->GroupCount() && !view; i++)
    if (g_wb->Group(i)->Attached() == d.get()) view = g_wb->Group(i);
  Sci& s = view ? view->sci : HelperSci();
  if (!view) s(SCI_SETDOCPOINTER, 0, d->sdoc);
  std::string_view cur((const char*)s(SCI_GETCHARACTERPOINTER), (size_t)s(SCI_GETLENGTH));
  if (cur != job->snapshot || d->readOnly) {
    if (!view) s(SCI_SETDOCPOINTER, 0, 0);
    g_last = L"discarded";
    if (job->save) {
      SaveNow(d);
      g_wb->Notify(L"格式化期间文档有改动：已保存当前内容，未格式化。", 1);
    } else {
      g_wb->Notify(L"格式化期间文档有改动，结果已丢弃。请再格式化一次 (Shift+Alt+F)。", 1);
    }
    return;
  }
  uint64_t t0 = NowMs();
  int blocks = ApplyMinimal(s, out);
  int applyMs = (int)(NowMs() - t0);
  if (!view) {
    s(SCI_SETDOCPOINTER, 0, 0);
    if (blocks) {
      d->version++;
      d->dirty = true;
      g_wb->DocChanged(d.get());
    }
  }
  if (auto f = g_fail.doc.lock(); f == d) g_fail = {};
  wstring took = r.ms < 100 ? L"不到 0.1 秒" : Format(L"%.1f 秒", r.ms / 1000.0);
  g_last = blocks ? Format(L"applied blocks=%d ms=%d apply=%d", blocks, (int)r.ms, applyMs) : Format(L"nochange ms=%d", (int)r.ms);
  if (job->save) SaveNow(d);
  wstring what = job->selection ? L"选定内容" : L"";
  if (!blocks)
    g_wb->Notify(L"已是格式化后的样子 (" + name + L"，" + took + L")" + (job->save ? L"，已保存" : L""));
  else
    g_wb->Notify(L"已使用 " + name + L" 格式化" + what + (job->save ? L"并保存" : L"") + L" (" + took + L")");
  g_wb->UpdateStatus();
}

std::shared_ptr<Job> JobOf(const Doc* d) {
  for (auto& j : g_jobs)
    if (j->raw == d) return j;
  return nullptr;
}

// the range arguments for the selection of view `g` (its main selection; empty: the caret's line)
void SelectionRange(EditorGroup* g, sptr_t& a, sptr_t& b) {
  a = g->sci(SCI_GETSELECTIONSTART), b = g->sci(SCI_GETSELECTIONEND);
  if (a == b) {  // the caret's line
    sptr_t l = g->sci(SCI_LINEFROMPOSITION, a);
    a = g->sci(SCI_POSITIONFROMLINE, l);
    b = g->sci(SCI_GETLINEENDPOSITION, l);
  }
}
// the range arguments for bytes a..b of the snapshot
wstring RangeArgs(const Spec& sp, sptr_t a, sptr_t b, const string& snap, int eol) {
  string lf = ToLf(snap, eol);
  size_t la = eol == SC_EOL_CRLF ? LfOffset(snap, (size_t)a) : (size_t)a, lb = eol == SC_EOL_CRLF ? LfOffset(snap, (size_t)b) : (size_t)b;
  LineCol ca = LineColOf(lf, la), cb = LineColOf(lf, lb);
  int lastLine = cb.line;
  if (cb.col == 1 && lb > la && cb.line > ca.line) lastLine--;  // up to the start of a line: that line is not in it
  switch (sp.ranges) {
    case 1: return Format(L"--range-start %zu --range-end %zu", Utf16Offset(lf, la), Utf16Offset(lf, lb));
    case 2: return Format(L"--lines=%d:%d", ca.line, lastLine);
    case 3: return Format(L"--range=%d:%d-%d:%d", ca.line, ca.col, cb.line, cb.col);
    case 4: return Format(L"--line-ranges=%d-%d", ca.line, lastLine);
  }
  return {};
}

// starts formatting d (save: then saves it); true when a job was started (or a running one will save)
bool Start(const DocPtr& d, bool selection, bool save) {
  auto say = [&](const wstring& m, int level = 1) {
    if (!save) g_wb->Notify(m, level), g_last = L"refused: " + m;
    return false;
  };
  if (!d || d->kind != DocKind::Text || !d->sdoc || d->binary) return say(L"只能格式化文本文件。");
  if (d->loading) return say(L"文件仍在加载。");
  if (d->readOnly) return say(L"文档是只读的。");
  if (d->path.empty() && !save && !selection && mdedit::FormatTablesInstead(d.get())) return g_last = L"tables", false;
  if (d->path.empty()) return say(L"请先保存文件：格式化工具要根据文件的位置和类型找到项目的配置。");
  if (auto j = JobOf(d.get())) {
    if (save) {
      if (j->saved) return false;  // (its budget ran out: a plain save)
      if (!j->save) j->saveFrom = NowMs();  // (a Format Document running for a while: not already late)
      j->save = true;
      return true;
    }
    return say(L"正在格式化 " + d->title + L"…", 0);
  }
  // what the formatter is (found: the job takes it; else the reason is said, or a save goes on unformatted)
  auto take = [save, selection, wd = std::weak_ptr<Doc>(d)](const Spec& sp, const std::function<bool(const wstring&)>& refuse) {
    if (!sp.found) {
      if (save) {
        if (sp.configured && g_warnedMissing.insert(sp.name).second) g_wb->Notify(L"保存时没有格式化: " + sp.missing, 1);
        return false;
      }
      // Markdown with no formatter set up: its tables are aligned (mdedit.h)
      if (DocPtr md = wd.lock(); md && !selection && mdedit::FormatTablesInstead(md.get())) return g_last = L"tables", false;
      g_last = L"none";
      g_wb->Notify(sp.missing, 1);
      return false;
    }
    if (selection && !sp.ranges) return refuse(sp.name + L" 不支持只格式化选定内容。可以用“格式化文档” (Shift+Alt+F)。");
    return true;
  };
  string snapshot = DocText(d.get());
  if (snapshot.size() > kMaxBytes) return say(L"文件太大 (超过 16 MB)，不做格式化。");
  sptr_t selA = 0, selB = 0;
  if (selection) {
    EditorGroup* g = g_wb->ActiveGroup();
    if (!g || g->Attached() != d.get()) return say(L"格式化选定内容只对当前编辑器有效。");
    SelectionRange(g, selA, selB);
  }
  auto job = std::make_shared<Job>();
  job->id = ++g_jobSeq;
  job->doc = d;
  job->raw = d.get();
  job->snapshot = std::move(snapshot);
  job->eol = d->fmt.eol;
  job->save = save;
  job->selection = selection;
  job->selA = selA;
  job->selB = selB;
  Spec sp;
  // a network path: its formatter is looked for on a worker; the job waits for it (shown as formatting; a save's
  // time budget counts from now; cancelled like a queued one)
  bool known = ResolveSoon(d.get(), &sp, [job, take](const Spec& sp) {
    if (std::find(g_jobs.begin(), g_jobs.end(), job) == g_jobs.end()) return;  // (cancelled meanwhile)
    job->resolving = false;
    DocPtr d = job->doc.lock();
    auto drop = [&] {
      g_jobs.erase(std::remove(g_jobs.begin(), g_jobs.end(), job), g_jobs.end());
      Pump();
      g_lastSecond = -1;
      g_wb->UpdateStatus();
    };
    if (!d || !d->sdoc) return g_last = L"closed", drop();
    if (job->saved) return drop();  // (its budget ran out: saved unformatted already)
    if (!take(sp, [&](const wstring& m) {
          if (!job->save) g_wb->Notify(m, 1), g_last = L"refused: " + m;
          return false;
        })) {
      drop();
      if (job->save) SaveNow(d);  // (the save waited for this job)
      return;
    }
    job->spec = sp;
    if (job->selection) job->rangeArgs = RangeArgs(sp, job->selA, job->selB, job->snapshot, job->eol);
    g_last = L"running";
    Pump();
    g_lastSecond = -1;
    g_wb->UpdateStatus();
  });
  if (known) {
    if (!take(sp, say)) return false;
    job->spec = sp;
    if (selection) job->rangeArgs = RangeArgs(sp, selA, selB, job->snapshot, job->eol);
  } else {
    job->resolving = true;
    job->started = NowMs();
  }
  g_jobs.push_back(job);
  g_last = known ? L"running" : L"resolving";
  Pump();
  g_lastSecond = -1;
  g_wb->UpdateStatus();
  return true;
}

void CancelAll() {
  auto jobs = g_jobs;
  for (auto& j : jobs) {
    j->userCancel = true;
    if (j->launched) SetEvent(j->cancel);
    else Finish(j, RunResult{.cancelled = true});
  }
}
}  // namespace

// ---------------------------------------------------------------- minimal edit
namespace {
struct KeptLines {
  std::vector<std::string_view> v;  // each with its line end
  std::vector<size_t> off;          // start offsets, plus the text's length
};
KeptLines SplitKeep(std::string_view t) {
  KeptLines r;
  size_t s = 0;
  while (s < t.size()) {
    size_t e = t.find('\n', s);
    e = e == std::string_view::npos ? t.size() : e + 1;
    r.v.push_back(t.substr(s, e - s));
    r.off.push_back(s);
    s = e;
  }
  r.off.push_back(t.size());
  return r;
}
// The edit script between two line lists. Myers alone gives up past a few thousand edits (a formatter that
// touches every tenth line of a big file), so lines that occur once on each side anchor it first (patience
// diff) and Myers only fills the gaps between anchors.
std::vector<linediff::Hunk> LineHunks(const std::vector<std::string_view>& a, const std::vector<std::string_view>& b) {
  int na = (int)a.size(), nb = (int)b.size();
  int p = 0, q = 0;
  while (p < na && p < nb && a[p] == b[p]) p++;
  while (q < na - p && q < nb - p && a[na - 1 - q] == b[nb - 1 - q]) q++;
  std::unordered_map<std::string_view, std::pair<int, int>> seen;  // line -> its index in a, in b (-2: repeated)
  seen.reserve((size_t)(na - p - q) * 2);
  for (int i = p; i < na - q; i++)
    if (auto [it, fresh] = seen.try_emplace(a[i], i, -1); !fresh) it->second.first = -2;
  for (int j = p; j < nb - q; j++)
    if (auto it = seen.find(b[j]); it != seen.end()) it->second.second = it->second.second == -1 ? j : -2;
  std::vector<std::pair<int, int>> cand;  // unique pairs, in b's order
  for (int j = p; j < nb - q; j++)
    if (auto it = seen.find(b[j]); it != seen.end() && it->second.first >= 0 && it->second.second == j) cand.push_back(it->second);
  // the longest run of them in a's order too
  std::vector<int> tails, prev(cand.size(), -1);
  for (int k = 0; k < (int)cand.size(); k++) {
    auto at = std::lower_bound(tails.begin(), tails.end(), k, [&](int t, int) { return cand[t].first < cand[k].first; });
    prev[k] = at == tails.begin() ? -1 : *(at - 1);
    if (at == tails.end()) tails.push_back(k);
    else *at = k;
  }
  std::vector<std::pair<int, int>> anchors;
  for (int k = tails.empty() ? -1 : tails.back(); k >= 0; k = prev[k]) anchors.push_back(cand[k]);
  std::reverse(anchors.begin(), anchors.end());
  anchors.push_back({na - q, nb - q});  // the end
  std::vector<linediff::Hunk> out;
  int ai = p, bj = p;
  for (auto [x, y] : anchors) {
    if (x > ai && y > bj) {
      std::vector<std::string_view> sa(a.begin() + ai, a.begin() + x), sb(b.begin() + bj, b.begin() + y);
      for (auto h : linediff::Hunks(sa, sb, 2000)) out.push_back({h.a0 + ai, h.a1 + ai, h.b0 + bj, h.b1 + bj});
    } else if (x > ai || y > bj) {
      out.push_back({ai, x, bj, y});
    }
    ai = x + 1, bj = y + 1;
  }
  return out;
}
}  // namespace

int ApplyMinimal(const Sci& s, std::string_view next) {
  sptr_t len = s(SCI_GETLENGTH);
  string cur((const char*)s(SCI_GETCHARACTERPOINTER), (size_t)len);
  if (cur == next) return 0;
  KeptLines A = SplitKeep(cur), B = SplitKeep(next);
  std::vector<linediff::Hunk> hunks = LineHunks(A.v, B.v);
  int na = (int)A.v.size(), nb = (int)B.v.size();
  if (hunks.empty()) hunks.push_back({0, na, 0, nb});
  if (hunks.size() > 50000) hunks = {linediff::Hunk{hunks.front().a0, hunks.back().a1, hunks.front().b0, hunks.back().b1}};

  // where the carets go: an unchanged line keeps its text, a changed one maps to the matching new line,
  // at the same distance from its indentation
  auto mapLine = [&](int l, bool& changed) {
    int delta = 0;
    changed = false;
    for (auto& h : hunks) {
      if (l < h.a0) break;
      if (l < h.a1) {
        changed = true;
        if (h.b1 == h.b0) return std::min(h.b0, std::max(nb - 1, 0));
        if (l == h.a1 - 1) return h.b1 - 1;
        return std::min(h.b0 + (l - h.a0), h.b1 - 1);
      }
      delta += (h.b1 - h.b0) - (h.a1 - h.a0);
    }
    return l + delta;
  };
  auto mapPos = [&](sptr_t pos) -> sptr_t {
    if (nb == 0) return 0;
    if (na == 0) return 0;
    pos = std::clamp<sptr_t>(pos, 0, (sptr_t)cur.size());
    int l = (int)(std::upper_bound(A.off.begin(), A.off.begin() + na, (size_t)pos) - A.off.begin()) - 1;
    l = std::clamp(l, 0, na - 1);
    size_t col = (size_t)pos - A.off[l];
    bool changed;
    int nl = std::clamp(mapLine(l, changed), 0, nb - 1);
    if (!changed) return (sptr_t)(B.off[nl] + std::min(col, B.v[nl].size()));
    // in a changed block: past as many visible characters as before it (formatters mostly move whitespace),
    // before the next one when it was before one
    auto h = std::find_if(hunks.begin(), hunks.end(), [&](const linediff::Hunk& x) { return l >= x.a0 && l < x.a1; });
    if (h == hunks.end()) return (sptr_t)B.off[nl];
    auto ws = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
    auto lead = [](char ch) { return ((unsigned char)ch & 0xC0) != 0x80; };
    size_t k = 0;
    for (size_t i = A.off[h->a0]; i < (size_t)pos; i++)
      if (!ws(cur[i]) && lead(cur[i])) k++;
    bool beforeChar = (size_t)pos < cur.size() && !ws(cur[pos]);
    size_t i = B.off[h->b0], lim = B.off[h->b1], seen = 0;
    while (lim > i && (next[lim - 1] == '\n' || next[lim - 1] == '\r')) lim--;
    while (i < lim && seen < k) {
      if (!ws(next[i])) seen++;
      for (i++; i < lim && !lead(next[i]); i++) {}
    }
    if (beforeChar)
      while (i < lim && ws(next[i])) i++;
    return (sptr_t)i;
  };
  int sels = (int)s(SCI_GETSELECTIONS), mainSel = (int)s(SCI_GETMAINSELECTION);
  std::vector<std::pair<sptr_t, sptr_t>> carets;  // caret, anchor
  for (int i = 0; i < sels; i++) carets.push_back({mapPos(s(SCI_GETSELECTIONNCARET, i)), mapPos(s(SCI_GETSELECTIONNANCHOR, i))});
  sptr_t firstVis = s(SCI_GETFIRSTVISIBLELINE), xoff = s(SCI_GETXOFFSET);
  sptr_t caretLine = s(SCI_LINEFROMPOSITION, s(SCI_GETCURRENTPOS));
  sptr_t row = s(SCI_VISIBLEFROMDOCLINE, caretLine) - firstVis;
  bool caretShown = row >= 0 && row < s(SCI_LINESONSCREEN);
  bool fchanged;
  int newFirstDoc = mapLine((int)s(SCI_DOCLINEFROMVISIBLE, firstVis), fchanged);

  s(SCI_BEGINUNDOACTION);
  // Undo leaves the caret where its last undone step was: a no-op step at the caret first, so undoing the
  // format puts the caret back where it was (else it would land at the topmost change)
  if (sptr_t c0 = s(SCI_GETCURRENTPOS); c0 >= 0 && c0 <= len) {
    s(SCI_INSERTTEXT, c0, (sptr_t)" ");
    s(SCI_DELETERANGE, c0, 1);
  }
  for (size_t i = hunks.size(); i-- > 0;) {
    auto& h = hunks[i];
    size_t a = A.off[h.a0], b = A.off[h.a1], c = B.off[h.b0], e = B.off[h.b1];
    // only the bytes that differ: a line whose end is kept keeps its markers, folds and squiggles
    // (never splitting a character or a CR LF)
    auto cut = [&](size_t i, size_t j) {
      auto mid = [](std::string_view t, size_t k) {
        return k > 0 && k < t.size() && (((unsigned char)t[k] & 0xC0) == 0x80 || (t[k] == '\n' && t[k - 1] == '\r'));
      };
      return mid(cur, i) || mid(next, j);
    };
    while (a < b && c < e && cur[a] == next[c]) a++, c++;
    while (a > A.off[h.a0] && cut(a, c)) a--, c--;
    while (b > a && e > c && cur[b - 1] == next[e - 1]) b--, e--;
    while (b < A.off[h.a1] && cut(b, e)) b++, e++;
    s(SCI_SETTARGETRANGE, a, b);
    s(SCI_REPLACETARGET, e - c, (sptr_t)(next.data() + c));
  }
  // (a line-hash collision would leave a difference: then everything, still one undo step)
  if (std::string_view((const char*)s(SCI_GETCHARACTERPOINTER), (size_t)s(SCI_GETLENGTH)) != next) {
    s(SCI_SETTARGETRANGE, 0, s(SCI_GETLENGTH));
    s(SCI_REPLACETARGET, next.size(), (sptr_t)next.data());
  }
  s(SCI_ENDUNDOACTION);

  if (!carets.empty()) {
    s(SCI_SETSELECTION, carets[0].first, carets[0].second);
    for (size_t i = 1; i < carets.size(); i++) s(SCI_ADDSELECTION, carets[i].first, carets[i].second);
    s(SCI_SETMAINSELECTION, std::clamp(mainSel, 0, (int)carets.size() - 1));
  }
  if (caretShown) {
    sptr_t nl = s(SCI_LINEFROMPOSITION, s(SCI_GETCURRENTPOS));
    s(SCI_SETFIRSTVISIBLELINE, std::max<sptr_t>(0, s(SCI_VISIBLEFROMDOCLINE, nl) - row));
  } else {
    s(SCI_SETFIRSTVISIBLELINE, s(SCI_VISIBLEFROMDOCLINE, std::max(0, newFirstDoc)));
  }
  s(SCI_SETXOFFSET, xoff);
  return (int)hunks.size();
}

// ---------------------------------------------------------------- commands
bool OnSaveEnabled() { return settings::GetBool(L"format", L"onSave", false); }

void FormatDocument() {
  Doc* d = g_wb->ActiveDoc();
  Start(g_wb->Share(d), false, false);
}

void FormatSelection() {
  Doc* d = g_wb->ActiveDoc();
  Start(g_wb->Share(d), true, false);
}

void ToggleOnSave() {
  bool on = !OnSaveEnabled();
  settings::SetBool(L"format", L"onSave", on);
  if (!on) {
    g_wb->Notify(L"保存时格式化: 关");
    return;
  }
  wstring m = L"保存时格式化: 开";
  if (Doc* d = g_wb->ActiveDoc(); d && !d->path.empty()) {
    Spec sp;
    if (ResolveSoon(d, &sp, nullptr))  // (a network path not answering at once: said without the detail)
      m += sp.found ? L" · 此文件将用 " + sp.name + L" 格式化" : L" · 此文件没有配置格式化工具，保存时不做更改";
  }
  g_wb->Notify(m);
}

bool SelectionSupported(const Doc* d, wstring* why) {
  if (!d || d->path.empty()) {
    if (why) *why = L"文件未保存";
    return false;
  }
  Spec sp;
  // a network path not answering at once (asked on every right-click): offered, and said when it is run
  if (!ResolveSoon(d, &sp, nullptr)) return true;
  if (!sp.found) {
    if (why) *why = L"未找到格式化工具";
    return false;
  }
  if (!sp.ranges) {
    if (why) *why = sp.name + L" 不支持";
    return false;
  }
  return true;
}

bool SaveFormatted(const DocPtr& d) {
  if (!d || !OnSaveEnabled()) return false;
  return Start(d, false, true);
}

void SaveAll() {
  std::vector<DocPtr> list = g_wb->Docs();
  for (auto& d : list)
    if (d->dirty && (d->kind == DocKind::Text || d->kind == DocKind::Huge || d->kind == DocKind::Hex))
      if (!SaveFormatted(d)) SaveNow(d);
}

bool Busy(const Doc* d) { return JobOf(d) != nullptr; }

void AddStatusItems(std::vector<StatusItem>& items) {
  if (!g_jobs.empty()) {
    StatusItem it;
    it.icon = ic::Sync;
    uint64_t now = NowMs();
    int sec = 0;
    wstring tip;
    for (auto& j : g_jobs) {
      if (j->launched || j->resolving) sec = std::max(sec, (int)((now - j->started) / 1000));
      DocPtr d = j->doc.lock();
      tip += (tip.empty() ? L"" : L"\n") + (j->resolving ? wstring(L"查找格式化工具的配置（网络位置）") : j->spec.name) + L" — " +
             (d ? d->title : L"?") + (j->launched || j->resolving ? L"" : L" (排队中)") +
             (j->save ? L"，完成后保存" : L"");
    }
    it.text = g_jobs.size() > 1 ? Format(L"正在格式化 %d 个文件…", (int)g_jobs.size()) : L"正在格式化…";
    if (sec >= 1) it.text += Format(L" %d 秒", sec);
    it.tip = L"正在格式化:\n" + tip + L"\n点击取消";
    it.onClick = [] { CancelAll(); };
    items.push_back(std::move(it));
  }
  if (DocPtr f = g_fail.doc.lock(); f && f.get() == g_wb->ActiveDoc() && f->version == g_fail.version) {
    StatusItem it;
    it.icon = ic::Error;
    it.text = L"格式化失败";
    it.tip = g_fail.name + L" 的输出:\n" + FirstLines(Narrow(g_fail.output), 12) + L"\n\n点击查看完整输出";
    it.onClick = [] {
      if (g_fail.output.empty()) return;
      g_wb->OpenVirtual(g_fail.name + L" 的输出", Narrow(g_fail.output), L"log", g_fail.name + L" 的输出 (格式化失败)");
    };
    items.push_back(std::move(it));
  }
}

// ---------------------------------------------------------------- test hook
wstring Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  EditorGroup* g = g_wb->ActiveGroup();
  Doc* d = g_wb->ActiveDoc();
  if (op == L"which") {
    Spec s;
    if (!rest.empty()) {
      const Lang* l = LangForPath(rest);
      s = Resolve(rest, l ? l->id : L"", l ? l->name : L"");
    } else if (d) {
      s = Resolve(d->path, d->lang ? d->lang->id : L"", d->lang ? d->lang->name : L"");
      if (d->path.empty()) s = ResolveFor(d);
    } else return L"error: no document";
    if (!s.found) return Format(L"none configured=%d | ", s.configured) + s.missing;
    return s.name + L" | cmd: " + s.CommandLine() + L" | cwd: " + s.cwd + L" | reason: " + s.reason + Format(L" | ranges: %d", s.ranges);
  }
  if (op == L"doc") return cmds::Run(L"editor.formatDocument") ? L"ok " + g_last : L"error: command disabled";
  if (op == L"sel") return cmds::Run(L"editor.formatSelection") ? L"ok " + g_last : L"error: command disabled";
  if (op == L"save") return cmds::Run(L"file.save") ? L"ok " + g_last : L"error: command disabled";
  if (op == L"saveall") return cmds::Run(L"file.saveAll") ? L"ok " + g_last : L"error: command disabled";
  if (op == L"cancel") return CancelAll(), L"ok";
  if (op == L"output") {  // what a click on the status bar's 格式化失败 does
    std::vector<StatusItem> items;
    AddStatusItems(items);
    for (auto& it : items)
      if (it.icon == ic::Error && it.onClick) return it.onClick(), L"ok";
    return L"error: no failure shown";
  }
  if (op == L"items") {  // the status bar items of formatting: text | tip
    std::vector<StatusItem> items;
    AddStatusItems(items);
    wstring s;
    for (auto& it : items) s += it.text + L" | " + it.tip + L"\n";
    return s.empty() ? L"none" : s;
  }
  if (op == L"onsave") {
    if (!rest.empty()) settings::SetBool(L"format", L"onSave", rest == L"1" || rest == L"on");
    return Format(L"onSave=%d", OnSaveEnabled());
  }
  if (op == L"state") {
    wstring s = Format(L"busy=%d onSave=%d last=", (int)g_jobs.size(), OnSaveEnabled()) + g_last;
    for (auto& j : g_jobs) s += Format(L" [job %d %s launched=%d save=%d]", j->id, j->spec.name.c_str(), j->launched, j->save);
    if (DocPtr f = g_fail.doc.lock()) s += L" fail=" + g_fail.name;
    wstring why;
    if (d) s += Format(L" selOk=%d", SelectionSupported(d, &why)) + (why.empty() ? L"" : L"(" + why + L")");
    return s;
  }
  if (!g || !d || g->Attached() != d) return L"error: no text editor";
  if (op == L"apply") {  // apply <file>: the file's text (UTF-8) as a minimal edit of the active document
    string t;
    if (!ReadAll(rest, t)) return L"error: cannot read " + rest;
    return Format(L"blocks=%d", ApplyMinimal(g->sci, t));
  }
  if (op == L"mark") {  // mark <line>: a test marker (7) on a line (1-based)
    g->sci(SCI_MARKERADD, _wtoi(rest.c_str()) - 1, 7);
    return L"ok";
  }
  if (op == L"marks") {
    wstring s;
    for (sptr_t l = g->sci(SCI_MARKERNEXT, 0, 1 << 7); l >= 0; l = g->sci(SCI_MARKERNEXT, l + 1, 1 << 7)) s += Format(L"%lld ", (long long)l + 1);
    return s.empty() ? L"none" : Trim(s);
  }
  if (op == L"view") {  // caret line/column (1-based, bytes), anchor, first visible line, undo/dirty state
    sptr_t pos = g->sci(SCI_GETCURRENTPOS), line = g->sci(SCI_LINEFROMPOSITION, pos);
    return Format(L"line=%lld col=%lld anchor=%lld first=%lld canUndo=%d dirty=%d eol=%d enc=%s", (long long)line + 1,
                  (long long)(pos - g->sci(SCI_POSITIONFROMLINE, line) + 1), (long long)g->sci(SCI_GETANCHOR),
                  (long long)g->sci(SCI_GETFIRSTVISIBLELINE) + 1, (int)g->sci(SCI_CANUNDO), d->dirty, d->fmt.eol,
                  EncName(d->fmt).c_str());
  }
  if (op == L"dump") {  // dump <file>: the document text (UTF-8, as in the buffer)
    return WriteAtomic(rest, g->sci.All()) ? L"ok" : L"error: cannot write";
  }
  if (op == L"undo") return g->sci(SCI_UNDO), L"ok";
  if (op == L"select") {  // select <a> <b>: byte positions
    auto p = Split(rest, L' ');
    if (p.size() < 2) return L"error: select <a> <b>";
    g->sci(SCI_SETSEL, _wtoi(p[0].c_str()), _wtoi(p[1].c_str()));
    return L"ok";
  }
  if (op == L"scroll") {  // scroll <line>: first visible line (1-based)
    g->sci(SCI_SETFIRSTVISIBLELINE, _wtoi(rest.c_str()) - 1);
    return L"ok";
  }
  return L"error: format which [path] | doc | sel | save | saveall | cancel | onsave [0|1] | state | apply <file> | "
         L"mark <line> | marks | view | dump <file> | undo | select <a> <b> | scroll <line>";
}
}  // namespace formatter
