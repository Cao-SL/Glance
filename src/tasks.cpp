#include "tasks.h"

#include <unordered_map>

#include "chrome.h"
#include "editor.h"
#include "files.h"
#include "problems.h"
#include "proc.h"
#include "quickpick.h"
#include "settings.h"
#include "terminal.h"
#include "textio.h"
#include "workbench.h"

namespace tasks {
namespace {

// ---------------------------------------------------------------- JSON (tasks.json files have comments, trailing commas)
struct JVal {
  enum Kind { JNull, JBool, JNum, JStr, JArr, JObj } kind = JNull;
  bool b = false;
  double n = 0;
  wstring s;
  std::vector<JVal> arr;
  std::vector<std::pair<wstring, JVal>> obj;
  const JVal* Get(const wchar_t* k) const {
    if (kind == JObj)
      for (auto& [key, v] : obj)
        if (key == k) return &v;
    return nullptr;
  }
  wstring Str(const wchar_t* k) const {
    const JVal* v = Get(k);
    return v && v->kind == JStr ? v->s : wstring();
  }
  bool True(const wchar_t* k) const {
    const JVal* v = Get(k);
    return v && v->kind == JBool && v->b;
  }
};

class JsonReader {
 public:
  explicit JsonReader(std::string_view t) : p_(t.data()), e_(t.data() + t.size()) {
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
  bool Lit(const char* w) {
    size_t n = strlen(w);
    if ((size_t)(e_ - p_) < n || memcmp(p_, w, n) != 0) return false;
    p_ += n;
    return true;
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
  static void Utf8(string& out, uint32_t cp) {
    if (cp < 0x80) out += (char)cp;
    else if (cp < 0x800) out += (char)(0xC0 | (cp >> 6)), out += (char)(0x80 | (cp & 63));
    else if (cp < 0x10000)
      out += (char)(0xE0 | (cp >> 12)), out += (char)(0x80 | ((cp >> 6) & 63)), out += (char)(0x80 | (cp & 63));
    else
      out += (char)(0xF0 | (cp >> 18)), out += (char)(0x80 | ((cp >> 12) & 63)), out += (char)(0x80 | ((cp >> 6) & 63)),
          out += (char)(0x80 | (cp & 63));
  }
  bool String(string& out) {
    p_++;  // "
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
        default: out += x;  // \" \\ \/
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
      v.kind = isObj ? JVal::JObj : JVal::JArr;
      p_++;
      for (;;) {
        Ws();
        if (p_ < e_ && *p_ == (isObj ? '}' : ']')) {  // (also after a trailing comma)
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
        JVal item;
        if (!Value(item, depth + 1)) return false;
        if (isObj) v.obj.emplace_back(Widen(key), std::move(item));
        else v.arr.push_back(std::move(item));
        Ws();
        if (p_ < e_ && *p_ == ',') {
          p_++;
          continue;
        }
        if (p_ < e_ && *p_ == (isObj ? '}' : ']')) {
          p_++;
          return true;
        }
        return false;
      }
    }
    if (c == '"') {
      string s;
      if (!String(s)) return false;
      v.kind = JVal::JStr;
      v.s = Widen(s);
      return true;
    }
    if (Lit("true") || Lit("false")) {
      v.kind = JVal::JBool;
      v.b = p_[-1] == 'e' && p_[-2] == 'u';
      return true;
    }
    if (Lit("null")) return true;
    const char* st = p_;
    while (p_ < e_ && strchr("+-0123456789.eE", *p_)) p_++;
    if (p_ == st) return false;
    v.kind = JVal::JNum;
    v.n = atof(string(st, p_).c_str());
    return true;
  }
};

// ---------------------------------------------------------------- detection
bool ReadText(const wstring& path, string& utf8) {
  string raw;
  utf8.clear();
  return ReadAll(path, raw, 4u << 20) && DecodeText(raw, utf8);
}

std::vector<string> Lines(const string& text) {
  std::vector<string> v;
  size_t a = 0;
  while (a <= text.size()) {
    size_t e = text.find('\n', a);
    if (e == string::npos) e = text.size();
    string l = text.substr(a, e - a);
    if (!l.empty() && l.back() == '\r') l.pop_back();
    v.push_back(std::move(l));
    a = e + 1;
  }
  return v;
}

bool NameChars(const string& s, const char* extra) {
  if (s.empty()) return false;
  for (char c : s)
    if (!isalnum((unsigned char)c) && !strchr(extra, c)) return false;
  return true;
}

wstring GroupOf(const wstring& name) {
  wstring l = Lower(name);
  if (l == L"build" || IStarts(l, L"build:") || IStarts(l, L"build.") || l == L"all") return L"build";
  if (l == L"test" || IStarts(l, L"test:") || IStarts(l, L"test.") || l == L"tests" || l == L"check") return L"test";
  return L"";
}

void AddTask(std::vector<Task>& out, const wstring& label, const wstring& source, const wstring& command,
             const wstring& group = L"", const wstring& cwd = L"") {
  Task t;
  t.label = label, t.source = source, t.command = command, t.group = group, t.cwd = cwd;
  out.push_back(std::move(t));
}

// Makefile targets: plain "name:" rules (no variables, pattern rules, special or file-like targets)
std::vector<wstring> MakeTargets(const string& text) {
  std::vector<wstring> v;
  std::unordered_set<wstring> seen;
  bool inDefine = false;
  for (auto& line : Lines(text)) {
    if (inDefine) {
      if (line.rfind("endef", 0) == 0) inDefine = false;
      continue;
    }
    if (line.rfind("define", 0) == 0 && (line.size() == 6 || isspace((unsigned char)line[6]))) {
      inDefine = true;
      continue;
    }
    if (line.empty() || line[0] == '\t' || line[0] == ' ' || line[0] == '#' || line[0] == '.') continue;
    size_t colon = line.find(':');
    if (colon == string::npos || (colon + 1 < line.size() && line[colon + 1] == '=') || line.compare(colon, 3, "::=") == 0)
      continue;
    string names = line.substr(0, colon);
    if (names.find_first_of("=$%(){}") != string::npos) continue;
    size_t i = 0;
    while (i < names.size()) {
      while (i < names.size() && isspace((unsigned char)names[i])) i++;
      size_t j = i;
      while (j < names.size() && !isspace((unsigned char)names[j])) j++;
      string n = names.substr(i, j - i);
      i = j;
      if (!NameChars(n, "_-") || n[0] == '-') continue;
      wstring w = Widen(n);
      if (seen.insert(w).second) v.push_back(w);
    }
    if (v.size() >= 60) break;
  }
  return v;
}

std::vector<wstring> JustRecipes(const string& text) {
  std::vector<wstring> v;
  bool priv = false;
  for (auto& line : Lines(text)) {
    if (line.empty() || line[0] == ' ' || line[0] == '\t' || line[0] == '#') continue;
    if (line[0] == '[') {
      if (line.find("private") != string::npos) priv = true;
      continue;
    }
    bool hidden = priv;
    priv = false;
    static const char* kw[] = {"set ", "alias ", "export ", "import ", "mod ", "if ", "unexport "};
    bool skip = false;
    for (auto* k : kw) skip |= line.rfind(k, 0) == 0;
    if (skip) continue;
    size_t i = line[0] == '@' ? 1 : 0, j = i;
    while (j < line.size() && (isalnum((unsigned char)line[j]) || line[j] == '_' || line[j] == '-')) j++;
    if (j == i) continue;
    string name = line.substr(i, j - i);
    size_t k = j;
    while (k < line.size() && line[k] == ' ') k++;
    if (k + 1 < line.size() && line[k] == ':' && line[k + 1] == '=') continue;  // name := value
    // the recipe's colon (parameters may come first)
    bool inQ = false;
    char q = 0;
    size_t colon = string::npos;
    for (size_t m = j; m < line.size(); m++) {
      char c = line[m];
      if (inQ) {
        if (c == q) inQ = false;
      } else if (c == '"' || c == '\'') inQ = true, q = c;
      else if (c == ':') {
        colon = m;
        break;
      }
    }
    if (colon == string::npos || (colon + 1 < line.size() && line[colon + 1] == '=')) continue;
    if (hidden || name[0] == '_') continue;
    v.push_back(Widen(name));
  }
  return v;
}

std::vector<wstring> TaskfileTasks(const string& text) {
  std::vector<wstring> v;
  bool in = false;
  int indent = -1;
  for (auto& line : Lines(text)) {
    if (line.empty() || line[0] == '#') continue;
    if (line[0] != ' ') {
      string t = line;
      while (!t.empty() && isspace((unsigned char)t.back())) t.pop_back();
      in = t == "tasks:";
      indent = -1;
      continue;
    }
    if (!in) continue;
    int n = 0;
    while (n < (int)line.size() && line[n] == ' ') n++;
    if (n >= (int)line.size() || line[n] == '#' || line[n] == '-') continue;
    if (indent < 0) indent = n;
    if (n != indent) continue;
    size_t colon = line.find(':', n);
    if (colon == string::npos) continue;
    string name = line.substr(n, colon - n);
    if (name.size() >= 2 && (name[0] == '"' || name[0] == '\'') && name.back() == name[0]) name = name.substr(1, name.size() - 2);
    if (NameChars(name, "_-:.")) v.push_back(Widen(name));
  }
  return v;
}

wstring ArgText(const JVal& a) {
  if (a.kind == JVal::JStr) return a.s;
  if (a.kind == JVal::JObj) return a.Str(L"value");
  if (a.kind == JVal::JNum) return Format(L"%g", a.n);
  return L"";
}

// tasks.json entries (.vscode and .glance): shell / process commands and npm scripts
void JsonTasks(const JVal& rootVal, const wstring& source, const wstring& pm, std::vector<Task>& out) {
  const JVal* list = rootVal.kind == JVal::JArr ? &rootVal : rootVal.Get(L"tasks");
  if (!list || list->kind != JVal::JArr) return;
  wstring defCwd;
  if (const JVal* o = rootVal.Get(L"options")) defCwd = o->Str(L"cwd");
  for (const JVal& t0 : list->arr) {
    if (t0.kind != JVal::JObj || t0.True(L"hide")) continue;
    JVal t = t0;  // with the Windows-specific settings applied
    if (const JVal* w = t0.Get(L"windows"); w && w->kind == JVal::JObj)
      for (auto& [k, v] : w->obj) {
        bool found = false;
        for (auto& [k2, v2] : t.obj)
          if (k2 == k) v2 = v, found = true;
        if (!found) t.obj.emplace_back(k, v);
      }
    Task task;
    task.source = source;
    wstring type = t.Str(L"type");
    task.cwd = defCwd;
    if (const JVal* o = t.Get(L"options"); o && o->Get(L"cwd")) task.cwd = o->Str(L"cwd");
    if (t.Get(L"cwd")) task.cwd = t.Str(L"cwd");  // (.glance/tasks.json: at the top of the task)
    if (type == L"npm") {
      wstring script = t.Str(L"script");
      if (script.empty()) continue;
      task.command = pm + L" run " + QuoteArg(script);
      if (wstring p = t.Str(L"path"); !p.empty()) task.cwd = L"${workspaceFolder}\\" + p;
      task.label = t.Str(L"label").empty() ? L"npm: " + script : t.Str(L"label");
    } else if (type.empty() || type == L"shell" || type == L"process") {
      const JVal* c = t.Get(L"command");
      wstring cmd;
      if (c && c->kind == JVal::JStr) cmd = c->s;
      else if (c && c->kind == JVal::JObj) cmd = c->Str(L"value");
      else if (c && c->kind == JVal::JArr)
        for (auto& part : c->arr) cmd += (cmd.empty() ? L"" : L" ") + ArgText(part);
      cmd = Trim(cmd);
      if (cmd.empty()) continue;  // (e.g. only "dependsOn")
      if (type == L"process" && cmd.find(L' ') != wstring::npos && cmd[0] != L'"') cmd = QuoteArg(cmd);
      if (const JVal* a = t.Get(L"args"); a && a->kind == JVal::JArr)
        for (auto& arg : a->arr) {
          wstring s = ArgText(arg);
          cmd += L" " + (s.empty() ? L"\"\"" : QuoteArg(s));  // (quoted when it holds blanks, quotes or & | < > ^)
        }
      task.command = cmd;
      task.label = t.Str(L"label");
      if (task.label.empty()) task.label = t.Str(L"taskName");
      if (task.label.empty()) task.label = cmd;
    } else continue;  // types of extensions (typescript, cargo, ...) can't be mapped
    if (const JVal* g = t.Get(L"group")) {
      if (g->kind == JVal::JStr) task.group = g->s;
      else if (g->kind == JVal::JObj) {
        task.group = g->Str(L"kind");
        const JVal* d = g->Get(L"isDefault");
        task.isDefault = d && ((d->kind == JVal::JBool && d->b) || d->kind == JVal::JStr);
      }
      if (task.group != L"build" && task.group != L"test") task.group.clear(), task.isDefault = false;
    }
    out.push_back(std::move(task));
  }
}

wstring GitBash() {
  wstring git = GitExe();
  for (wstring dir = PathParent(git); dir.size() > 3; dir = PathParent(dir)) {
    wstring b = PathJoin(dir, L"bin\\bash.exe");
    if (IsFile(b)) return b;
    if (IEq(PathName(dir), L"Git")) break;
  }
  return L"";
}

wstring QuoteIfNeeded(const wstring& s) {
  return s.find_first_of(L" \t\"&|<>^()%!") == wstring::npos ? s : L"\"" + s + L"\"";
}

}  // namespace

std::vector<Task> Detect(const wstring& root) {
  std::vector<Task> out;
  if (root.empty() || !IsDir(root)) return out;
  // the files at the top of the folder
  std::vector<wstring> files;
  {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(PathJoin(root, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) files.push_back(fd.cFileName);
      } while (FindNextFileW(h, &fd) && files.size() < 5000);
      FindClose(h);
    }
    std::sort(files.begin(), files.end(), [](const wstring& a, const wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
  }
  std::unordered_set<wstring> lower;
  for (auto& f : files) lower.insert(Lower(f));
  auto has = [&](const wchar_t* n) { return lower.count(n) > 0; };
  string text;

  // the package manager the folder uses
  wstring pm = has(L"pnpm-lock.yaml") ? L"pnpm" : has(L"yarn.lock") ? L"yarn" : has(L"bun.lockb") || has(L"bun.lock") ? L"bun" : L"";
  JVal pkg;
  bool hasPkg = has(L"package.json") && ReadText(PathJoin(root, L"package.json"), text) && JsonReader(text).Parse(pkg);
  if (pm.empty() && hasPkg) {
    wstring m = pkg.Str(L"packageManager");
    for (const wchar_t* n : {L"pnpm", L"yarn", L"bun"})
      if (IStarts(m, wstring(n) + L"@")) pm = n;
  }
  if (pm.empty()) pm = L"npm";

  // user-defined tasks, then the editor's tasks.json
  JVal j;
  if (ReadText(PathJoin(root, L".glance\\tasks.json"), text) && JsonReader(text).Parse(j)) JsonTasks(j, L".glance/tasks.json", pm, out);
  j = JVal{};
  if (ReadText(PathJoin(root, L".vscode\\tasks.json"), text) && JsonReader(text).Parse(j)) JsonTasks(j, L".vscode/tasks.json", pm, out);

  // package.json scripts
  if (hasPkg)
    if (const JVal* s = pkg.Get(L"scripts"); s && s->kind == JVal::JObj)
      for (auto& [name, body] : s->obj)
        if (body.kind == JVal::JStr && !name.empty()) AddTask(out, name, L"package.json", pm + L" run " + QuoteIfNeeded(name), GroupOf(name));

  // the name a file of the folder really has (case as on disk), "" if none
  auto real = [&](const wchar_t* n) {
    for (auto& f : files)
      if (IEq(f, n)) return f;
    return wstring();
  };
  // Makefile targets
  for (const wchar_t* mf : {L"GNUmakefile", L"Makefile"}) {  // (case-insensitive: "makefile" too)
    wstring name = real(mf);
    if (name.empty() || !ReadText(PathJoin(root, name), text)) continue;
    auto targets = MakeTargets(text);
    if (targets.empty()) break;
    // make, else MinGW's mingw32-make; neither on PATH: make (the terminal then says it is missing)
    wstring make = !FindExe(L"make").empty() ? L"make" : !FindExe(L"mingw32-make").empty() ? L"mingw32-make" : L"make";
    for (auto& t : targets) AddTask(out, t, name, make + L" " + t, GroupOf(t));
    break;
  }
  // justfile recipes
  for (const wchar_t* jf : {L"justfile", L".justfile"}) {
    wstring name = real(jf);
    if (name.empty() || !ReadText(PathJoin(root, name), text)) continue;
    for (auto& r : JustRecipes(text)) AddTask(out, r, name, L"just " + r, GroupOf(r));
    break;
  }
  // Taskfile
  for (const wchar_t* tf : {L"Taskfile.yml", L"Taskfile.yaml"}) {
    wstring name = real(tf);
    if (name.empty() || !ReadText(PathJoin(root, name), text)) continue;
    for (auto& t : TaskfileTasks(text)) AddTask(out, t, name, L"task " + t, GroupOf(t));
    break;
  }
  // scripts in the folder itself
  {
    wstring bash;
    bool bashLooked = false;
    int n = 0;
    for (auto& f : files) {
      wstring ext = PathExt(f), stem = f.substr(0, f.size() - std::min(f.size(), ext.size() + 1));
      wstring cmd, src;
      // (.\: cmd doesn't look in the current directory when NoDefaultCurrentDirectoryInExePath is set)
      if (ext == L"cmd" || ext == L"bat") cmd = QuoteIfNeeded(L".\\" + f), src = L"cmd 脚本";
      else if (ext == L"ps1") cmd = L"powershell -NoProfile -ExecutionPolicy Bypass -File " + QuoteIfNeeded(f), src = L"PowerShell 脚本";
      else if (ext == L"sh") {
        if (!bashLooked) bash = GitBash(), bashLooked = true;
        if (bash.empty()) continue;
        cmd = QuoteIfNeeded(bash) + L" " + QuoteIfNeeded(f), src = L"Shell 脚本";
      } else continue;
      AddTask(out, f, src, cmd, GroupOf(stem));
      if (++n >= 30) break;
    }
  }
  // toolchains
  if (has(L"cargo.toml")) {
    AddTask(out, L"cargo build", L"Cargo.toml", L"cargo build", L"build");
    AddTask(out, L"cargo test", L"Cargo.toml", L"cargo test", L"test");
    AddTask(out, L"cargo run", L"Cargo.toml", L"cargo run");
    AddTask(out, L"cargo check", L"Cargo.toml", L"cargo check");
    AddTask(out, L"cargo clippy", L"Cargo.toml", L"cargo clippy");
  }
  if (has(L"go.mod")) {
    AddTask(out, L"go build", L"go.mod", L"go build ./...", L"build");
    AddTask(out, L"go test", L"go.mod", L"go test ./...", L"test");
    AddTask(out, L"go run", L"go.mod", L"go run .");
  }
  for (const wchar_t* py : {L"pyproject.toml", L"pytest.ini", L"setup.py", L"setup.cfg", L"tox.ini"}) {
    if (!has(py)) continue;
    wstring run = has(L"uv.lock") ? L"uv run pytest" : has(L"poetry.lock") ? L"poetry run pytest" : L"python -m pytest";
    AddTask(out, L"pytest", real(py), run, L"test");
    break;
  }
  {
    wstring target;  // a solution first, else a project file
    for (auto& f : files) {
      wstring e = PathExt(f);
      if ((e == L"sln" || e == L"slnx") && target.empty()) target = f;
    }
    for (auto& f : files) {
      wstring e = PathExt(f);
      if ((e == L"csproj" || e == L"fsproj" || e == L"vbproj") && target.empty()) target = f;
    }
    if (!target.empty()) {
      AddTask(out, L"dotnet build", target, L"dotnet build " + QuoteIfNeeded(target), L"build");
      AddTask(out, L"dotnet test", target, L"dotnet test " + QuoteIfNeeded(target), L"test");
    }
  }
  if (has(L"cmakelists.txt")) {
    AddTask(out, L"cmake 配置", L"CMakeLists.txt", L"cmake -S . -B build");
    AddTask(out, L"cmake 生成", L"CMakeLists.txt", L"cmake --build build", L"build");
  }
  // the same label twice from one source: keep the first
  std::unordered_set<wstring> keys;
  std::vector<Task> uniq;
  for (auto& t : out)
    if (keys.insert(t.Key()).second) uniq.push_back(std::move(t));
  return uniq;
}

// ---------------------------------------------------------------- running
namespace {
using problems::Problem;

// The output of a run on its way to the problem parser: split into lines on the UI thread as it arrives, parsed
// in batches on a worker thread (one batch at a time; the parser keeps its state between them).
struct Collect {
  problems::LineSplitter split;
  std::vector<string> pending;  // complete lines not yet handed to the parser
  std::shared_ptr<problems::Parser> parser;
  bool busy = false;       // a batch is being parsed
  bool finishing = false;  // the program ended: parse the rest, then finish
  bool done = false;
  bool report = false;  // print the task's result once the output is parsed
};

struct Run {
  int serial = 0;
  Task task;
  wstring root, cmd, cwd;  // as run (variables expanded)
  int term = 0;            // terminal session (0: its tab was closed)
  DWORD pid = 0;
  bool running = false, killed = false;
  uint64_t start = 0, ms = 0;
  uint64_t startWall = 0;  // FILETIME of the start (the problems are about the files as they were then)
  DWORD code = 0;
  // problems found in the output (live while it runs)
  std::shared_ptr<Collect> col;
  std::vector<Problem> probs;  // grouped by file (in order of appearance), then by position
  int counts[3] = {};          // errors, warnings, infos (also those past the cap)
  size_t dropped = 0;          // past the cap
  int version = 0;             // changes with `probs`
  uint64_t stamp = 0;          // when the problems last changed or the run finished
};
std::vector<Run> g_runs;  // the latest run of each task
int g_serial = 0;
std::optional<Task> g_lastTask;  // the task started last, in g_lastRoot
wstring g_lastRoot;
int g_detectGen = 0;
constexpr size_t kMaxProblems = 2000;

Run* FindRun(const wstring& root, const wstring& key) {
  for (auto& r : g_runs)
    if (IEq(r.root, root) && r.task.Key() == key) return &r;
  return nullptr;
}
Run* FindSerial(int serial) {
  for (auto& r : g_runs)
    if (r.serial == serial) return &r;
  return nullptr;
}

wstring Duration(uint64_t ms) {
  if (ms < 60000) return Format(L"%.1f 秒", ms / 1000.0);
  uint64_t s = ms / 1000;
  if (s < 3600) return Format(L"%d 分 %02d 秒", (int)(s / 60), (int)(s % 60));
  return Format(L"%d 小时 %02d 分", (int)(s / 3600), (int)(s / 60 % 60));
}
wstring CodeText(DWORD c) { return c > 0xFFFF ? Format(L"0x%08X", c) : Format(L"%d", (int)c); }

// recently run tasks of a folder, most recent first (kept in the settings)
wstring RecentPrefix(const wstring& root) {
  uint32_t h = 2166136261u;
  for (wchar_t c : Lower(root)) h = (h ^ c) * 16777619u;
  return Format(L"recent.%08x.", h);
}
std::vector<wstring> Recent(const wstring& root) { return settings::GetList(L"tasks", RecentPrefix(root).c_str()); }
void PushRecent(const wstring& root, const wstring& key) {
  auto v = Recent(root);
  v.erase(std::remove(v.begin(), v.end(), key), v.end());
  v.insert(v.begin(), key);
  if (v.size() > 20) v.resize(20);
  settings::SetList(L"tasks", RecentPrefix(root).c_str(), v);
}

bool Expand(const wstring& in, const wstring& root, wstring& out, wstring& err) {
  out.clear();
  for (size_t i = 0; i < in.size();) {
    size_t end = in.compare(i, 2, L"${") == 0 ? in.find(L'}', i) : wstring::npos;
    if (end == wstring::npos) {
      out += in[i++];
      continue;
    }
    wstring name = in.substr(i + 2, end - i - 2), v;
    Doc* d = g_wb->ActiveDoc();
    wstring file = d ? d->path : L"";
    bool ok = true;
    if (name == L"workspaceFolder" || name == L"workspaceRoot" || name == L"cwd") v = root;
    else if (name == L"workspaceFolderBasename") v = PathName(root);
    else if (name == L"pathSeparator" || name == L"/") v = L"\\";
    else if (IStarts(name, L"env:")) {
      wchar_t buf[32768];
      DWORD n = GetEnvironmentVariableW(name.c_str() + 4, buf, 32768);
      v = n && n < 32768 ? wstring(buf, n) : L"";
    } else if (IStarts(name, L"file") || IStarts(name, L"relativeFile")) {
      if (file.empty()) {
        err = L"用到了 ${" + name + L"}，但没有打开的文件";
        return false;
      }
      wstring base = PathName(file);
      size_t dot = base.rfind(L'.');
      if (name == L"file") v = file;
      else if (name == L"fileDirname") v = PathParent(file);
      else if (name == L"fileBasename") v = base;
      else if (name == L"fileBasenameNoExtension") v = dot != wstring::npos && dot > 0 ? base.substr(0, dot) : base;
      else if (name == L"fileExtname") v = dot != wstring::npos ? base.substr(dot) : L"";
      else if (name == L"relativeFile") v = PathUnder(file, root) ? PathRel(file, root) : file;
      else if (name == L"relativeFileDirname") v = PathUnder(file, root) ? PathRel(PathParent(file), root) : PathParent(file);
      else ok = false;
    } else ok = false;
    if (!ok) {
      err = L"不支持的变量 ${" + name + L"}";
      return false;
    }
    out += v;
    i = end + 1;
  }
  return true;
}

// "Task x is still running. Terminate and run again?" with the buttons 重新运行 / 取消 (IDOK / IDCANCEL)
HHOOK g_cbt = nullptr;
LRESULT CALLBACK CbtProc(int code, WPARAM wp, LPARAM lp) {
  if (code == HCBT_ACTIVATE) {
    wchar_t cls[16] = {};
    GetClassNameW((HWND)wp, cls, 16);
    if (!wcscmp(cls, L"#32770")) {
      SetDlgItemTextW((HWND)wp, IDOK, L"重新运行");
      SetDlgItemTextW((HWND)wp, IDCANCEL, L"取消");
      UnhookWindowsHookEx(g_cbt);
      g_cbt = nullptr;
    }
  }
  return CallNextHookEx(nullptr, code, wp, lp);
}
bool AskRerun(const wstring& label) {
  g_cbt = SetWindowsHookExW(WH_CBT, job::UiHook<CbtProc>, nullptr, GetCurrentThreadId());
  int r = MessageBoxW(g_wb->hwnd, (L"任务“" + label + L"”仍在运行。要终止并重新运行吗？").c_str(), L"Glance",
                      MB_OKCANCEL | MB_ICONQUESTION);
  if (g_cbt) UnhookWindowsHookEx(g_cbt), g_cbt = nullptr;
  return r == IDOK;
}

// "3 个错误，2 个警告" ("" for none)
wstring CountText(const int c[3]) {
  wstring s;
  if (c[0]) s += Format(L"%d 个错误", c[0]);
  if (c[1]) s += (s.empty() ? L"" : L"，") + Format(L"%d 个警告", c[1]);
  if (c[2] && s.empty()) s += Format(L"%d 条信息", c[2]);
  return s;
}

// The task's result, in its terminal and the status bar (once its output is parsed: with the problems found)
void Report(Run* r) {
  wstring q = L"任务“" + r->task.label + L"”";
  wstring msg, counts = CountText(r->counts);
  string line;
  int state;
  if (r->killed) {
    msg = q + L"已终止";
    if (!counts.empty()) msg += L" · " + counts;
    line = "\x1b[33m■\x1b[0m " + Narrow(msg);
    state = 3;
  } else if (r->code == 0) {
    msg = q + L"完成 (" + Duration(r->ms) + L")";
    if (!counts.empty()) msg += L" · " + counts;
    line = "\x1b[32m✓\x1b[0m " + Narrow(msg);
    msg = L"✓ " + msg;
    state = 2;
  } else {
    msg = q + L"失败，退出代码 " + CodeText(r->code) + L" (" + Duration(r->ms) + L")";
    if (!counts.empty()) msg += L" · " + counts;
    line = "\x1b[31m✗\x1b[0m " + Narrow(msg);
    msg = L"✗ " + msg;
    state = 3;
  }
  if (!r->probs.empty()) line += "\x1b[90m (F8 转到下一个问题)\x1b[0m";
  g_wb->terminal->PrintTo(r->term, "\r\n" + line + "\r\n\x1b[90m按任意键关闭此终端。\x1b[0m");
  g_wb->terminal->SetTaskState(r->term, state);
  const int level = r->killed || r->code == 0 ? 0 : 2;
  g_wb->Notify(msg, level);
  if (!r->killed) g_wb->terminal->TaskEnded(r->term, msg, level);  // (who ended it knows)
}

// Problems in display order: grouped by file in order of first appearance, then by position
std::vector<Problem> Grouped(const std::vector<Problem>& in) {
  std::vector<wstring> order;
  std::unordered_map<wstring, size_t> rank;
  std::vector<std::pair<size_t, size_t>> keyed;  // (group, index)
  keyed.reserve(in.size());
  for (size_t i = 0; i < in.size(); i++) {
    wstring k = Lower(in[i].file.empty() ? L"?" + in[i].printed : in[i].file);
    auto it = rank.find(k);
    size_t g = it != rank.end() ? it->second : rank.emplace(k, rank.size()).first->second;
    keyed.push_back({g, i});
  }
  std::stable_sort(keyed.begin(), keyed.end(), [&](auto& a, auto& b) {
    if (a.first != b.first) return a.first < b.first;
    const Problem &x = in[a.second], &y = in[b.second];
    return x.line != y.line ? x.line < y.line : x.col < y.col;
  });
  std::vector<Problem> out;
  out.reserve(in.size());
  for (auto& [g, i] : keyed) out.push_back(in[i]);
  return out;
}

void Pump(int serial);
UINT_PTR g_pumpTimer = 0;
void CALLBACK PumpTimer(HWND, UINT, UINT_PTR id, DWORD) {
  KillTimer(nullptr, id);
  g_pumpTimer = 0;
  std::vector<int> serials;
  for (auto& r : g_runs)
    if (r.col && !r.col->pending.empty()) serials.push_back(r.serial);
  for (int s : serials) Pump(s);
}
// Output arrives in many small pieces: it is parsed a few times a second
void SchedulePump() {
  if (!g_pumpTimer) g_pumpTimer = SetTimer(nullptr, 0, 250, job::UiTimer<PumpTimer>);
}

struct Snapshot {
  bool changed = false;
  std::vector<Problem> probs;
  int counts[3] = {};
  size_t dropped = 0;
};

// The run's problems shown in the text of the files they name (diag::), replacing its previous ones
wstring DiagOwnerOf(const Run& r) { return r.root + L"|" + r.task.Key(); }
Diagnostic ToDiag(const Problem& p) {
  Diagnostic d;
  d.line = p.line, d.col = std::max(0, p.col), d.endLine = p.endLine, d.endCol = p.endCol;
  d.sev = (int)p.sev;
  d.code = p.code, d.message = p.text;
  return d;
}
void PublishProblems(const Run& r) {
  std::unordered_map<wstring, std::vector<Diagnostic>> files;
  for (auto& p : r.probs)
    if (!p.file.empty() && p.line > 0) files[p.file].push_back(ToDiag(p));
  diag::Publish(DiagOwnerOf(r), r.root, r.task.label, r.startWall, std::move(files));
}

void Delivered(int serial, const std::shared_ptr<Collect>& col, const Snapshot& snap, bool fin) {
  col->busy = false;
  Run* r = FindSerial(serial);
  if (!r || r->col != col) return;  // run again meanwhile
  if (snap.changed) {
    r->probs = Grouped(snap.probs);
    memcpy(r->counts, snap.counts, sizeof r->counts);
    r->dropped = snap.dropped;
    r->version++;
    r->stamp = NowMs();
    PublishProblems(*r);
  }
  if (fin) {
    col->done = true;
    col->parser.reset();  // (its job is over: the problems are in the run)
    r->stamp = NowMs();
    if (col->report) Report(r);
    g_wb->UpdateStatus();
    return;
  }
  if (snap.changed) g_wb->UpdateStatus();
  if (col->finishing || !col->pending.empty()) Pump(serial);
}

void Pump(int serial) {
  Run* r = FindSerial(serial);
  if (!r || !r->col) return;
  std::shared_ptr<Collect> col = r->col;
  if (col->busy || col->done) return;
  bool fin = col->finishing;
  if (col->pending.empty() && !fin) return;
  col->busy = true;
  auto lines = std::make_shared<std::vector<string>>(std::move(col->pending));
  col->pending.clear();
  StartJob([serial, col, lines, fin] {
    auto& p = *col->parser;
    size_t before = p.problems.size(), droppedBefore = p.dropped;
    for (auto& l : *lines) p.Feed(l);
    if (fin) p.Finish();
    auto snap = std::make_shared<Snapshot>();
    snap->changed = p.problems.size() != before || p.dropped != droppedBefore;
    if (snap->changed) {
      snap->probs = p.problems;
      memcpy(snap->counts, p.counts, sizeof snap->counts);
      snap->dropped = p.dropped;
    }
    RunOnUI([serial, col, snap, fin] { Delivered(serial, col, *snap, fin); });
  }, [serial, col, fin] {  // (some of its problems are missing from the list; the terminal shows them all)
    TellNoMemory(L"任务输出中的问题没有全部列出");
    Delivered(serial, col, Snapshot(), fin);
  });
}

// The program ended (or its tab went away): parse what is left; `report` prints the result after that
void FinishOutput(Run* r, bool report) {
  if (!r->col || r->col->finishing) {
    if (report) Report(r);
    return;
  }
  r->col->split.Flush(r->col->pending);
  r->col->finishing = true;
  r->col->report = report;
  Pump(r->serial);
}

void Finished(int serial, DWORD code) {
  Run* r = FindSerial(serial);
  if (!r) return;
  r->running = false;
  r->code = code;
  r->ms = NowMs() - r->start;
  r->stamp = NowMs();
  FinishOutput(r, true);
  g_wb->UpdateStatus();
}

void OnSessionClosed(int id) {
  for (auto& r : g_runs) {
    if (!id || r.term != id) continue;
    r.term = 0;
    if (r.running) {  // the tab went away with the task's processes
      r.running = false, r.killed = true;
      r.ms = NowMs() - r.start;
      r.code = 1;
      r.stamp = NowMs();
      FinishOutput(&r, false);
    }
  }
  g_wb->UpdateStatus();
}

void ShowTerminal(int term) {
  if (!term || !g_wb->terminal->HasSession(term)) return;
  g_wb->ShowPanel(true, false, false);
  g_wb->terminal->ShowSession(term);
}

void StartTask(const Task& t, const wstring& root) {
  wstring cmd, cwd, err;
  if (!Expand(t.command, root, cmd, err) || !Expand(t.cwd, root, cwd, err)) {
    g_wb->Notify(L"无法运行任务“" + t.label + L"”: " + err, 2);
    return;
  }
  cmd = Trim(cmd);
  if (cmd.empty()) {
    g_wb->Notify(L"任务“" + t.label + L"”没有命令。", 2);
    return;
  }
  if (cwd.empty()) cwd = root;
  else if (!(cwd.size() > 1 && cwd[1] == L':') && !IStarts(cwd, L"\\\\")) cwd = PathJoin(root, cwd);
  cwd = FullPath(cwd);
  if (!IsDir(cwd)) {
    g_wb->Notify(L"任务“" + t.label + L"”的工作目录不存在: " + cwd, 2);
    return;
  }
  if (Run* r = FindRun(root, t.Key()); r && r->running) {
    if (!AskRerun(t.label)) return;
    if ((r = FindRun(root, t.Key())) && r->running) r->killed = true;  // its tab (and process tree) is replaced below
  }
  Run* r = FindRun(root, t.Key());
  int replace = r && g_wb->terminal->HasSession(r->term) ? r->term : 0;  // the task's previous tab is reused
  g_lastTask = t;
  g_lastRoot = root;
  PushRecent(root, t.Key());
  int serial = ++g_serial;
  string header = "\x1b[90m> 执行任务: " + Narrow(cmd);
  if (!IEq(cwd, root)) header += "  (" + Narrow(PathUnder(cwd, root) ? PathRel(cwd, root) : cwd) + ")";
  header += "\x1b[0m\r\n\r\n";
  g_wb->ShowPanel(true, false, false);
  int term = g_wb->terminal->RunTask(cmd, cwd, t.label, header, [serial](DWORD code) { Finished(serial, code); }, replace);
  if (!term) {
    if (!g_wb->terminal->HasSessions()) g_wb->ShowPanel(false);
    return;
  }
  r = FindRun(root, t.Key());  // (closing the replaced tab may have touched the list)
  if (!r) {
    g_runs.emplace_back();
    r = &g_runs.back();
  }
  r->serial = serial;
  r->task = t;
  r->root = root, r->cmd = cmd, r->cwd = cwd;
  r->term = term;
  r->pid = g_wb->terminal->SessionPid(term);
  r->running = true, r->killed = false;
  r->start = NowMs(), r->ms = 0, r->code = 0;
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  r->startWall = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
  // the problems of the previous run go; the new ones are collected from the output
  r->probs.clear();
  r->counts[0] = r->counts[1] = r->counts[2] = 0;
  r->dropped = 0;
  r->version++;
  r->stamp = 0;
  PublishProblems(*r);  // (its marks in the text go)
  r->col = std::make_shared<Collect>();
  problems::Context ctx;
  ctx.bases = OutputPathBases(cwd);
  ctx.index = fileindex::Get();
  ctx.root = root;
  r->col->parser = std::make_shared<problems::Parser>(std::move(ctx), kMaxProblems);
  g_wb->terminal->SetOutputTap(term, [serial](std::string_view d) {
    Run* run = FindSerial(serial);
    if (!run || !run->col || run->col->finishing) return;
    size_t before = run->col->pending.size();
    run->col->split.Feed(d, run->col->pending);
    if (run->col->pending.size() != before) SchedulePump();
  });
  g_wb->UpdateStatus();
}

void Kill(int serial) {
  Run* r = FindSerial(serial);
  if (!r || !r->running) return;
  r->killed = true;
  if (!g_wb->terminal->KillTask(r->term)) r->killed = false;
}

bool NeedFolder() {
  if (!g_wb->root.empty()) return true;
  g_wb->Notify(L"请先打开一个文件夹，再运行任务。", 1);
  return false;
}

// Detects the folder's tasks on a worker thread, then calls `fn` on the UI thread (unless asked again meanwhile).
void WithTasks(std::function<void(const std::vector<Task>&)> fn) {
  wstring root = g_wb->root;
  int gen = ++g_detectGen;
  StartJob([root, gen, fn = std::move(fn)] {
    auto list = std::make_shared<std::vector<Task>>(Detect(root));
    RunOnUI([root, gen, fn, list] {
      if (gen == g_detectGen && IEq(g_wb->root, root)) fn(*list);
    });
  }, [] { TellNoMemory(L"无法读取任务"); });
}

PickItem ConfigureItem(bool none) {
  PickItem it;
  it.icon = ic::Gear;
  it.label = L"配置任务...";
  it.desc = none ? L"在 .glance/tasks.json 中定义此文件夹的任务" : L".glance/tasks.json";
  it.accept = [] { Configure(); };
  return it;
}

void ShowPick(const std::vector<Task>& list, const wstring& root, const wstring& placeholder) {
  std::vector<PickItem> items;
  if (list.empty()) {
    items.push_back(ConfigureItem(true));
    g_wb->quick->OpenList(L"此文件夹中没有检测到任务", std::move(items));
    return;
  }
  // most recently run first
  std::vector<const Task*> order;
  std::vector<bool> taken(list.size());
  int recentCount = 0;
  for (auto& k : Recent(root))
    for (size_t i = 0; i < list.size(); i++)
      if (!taken[i] && list[i].Key() == k) {
        order.push_back(&list[i]);
        taken[i] = true;
        recentCount++;
      }
  for (size_t i = 0; i < list.size(); i++)
    if (!taken[i]) order.push_back(&list[i]);
  for (int i = 0; i < (int)order.size(); i++) {
    const Task& t = *order[i];
    PickItem it;
    Run* r = FindRun(root, t.Key());
    bool running = r && r->running;
    it.icon = running ? ic::Sync : i < recentCount ? ic::History : ic::Terminal;
    it.label = t.label;
    it.desc = t.command;
    it.detail = running ? L"运行中 · " + t.source : i < recentCount ? L"最近使用 · " + t.source : t.source;
    it.separatorAbove = i == recentCount && recentCount > 0;
    Task copy = t;
    it.accept = [copy, root] {
      if (IEq(g_wb->root, root)) StartTask(copy, root);
    };
    items.push_back(std::move(it));
  }
  PickItem cfg = ConfigureItem(false);
  cfg.separatorAbove = true;
  items.push_back(std::move(cfg));
  g_wb->quick->OpenList(placeholder, std::move(items));
}

void RunGroupIn(const std::vector<Task>& all, const wstring& root, const wstring& group) {
  std::vector<Task> g;
  for (auto& t : all)
    if (t.group == group) g.push_back(t);
  for (auto& t : g)
    if (t.isDefault) return StartTask(t, root);
  if (g.size() == 1) return StartTask(g[0], root);
  bool build = group == L"build";
  if (!g.empty()) return ShowPick(g, root, build ? L"选择要运行的生成任务" : L"选择要运行的测试任务");
  ShowPick(all, root, build ? L"没有生成任务。选择要运行的任务" : L"没有测试任务。选择要运行的任务");
}

const Task* FindTask(const std::vector<Task>& all, const wstring& label) {
  for (auto& t : all)
    if (t.label == label || t.Key() == label) return &t;
  for (auto& t : all)
    if (IEq(t.label, label)) return &t;
  return nullptr;
}
Run* FindRunByLabel(const wstring& label) {
  Run* best = nullptr;
  for (auto& r : g_runs)
    if ((r.task.label == label || r.task.Key() == label) && (!best || r.serial > best->serial)) best = &r;
  return best;
}

// ---------------------------------------------------------------- problems
// The runs of this folder with problems, most recent first
std::vector<Run*> RunsWithProblems() {
  std::vector<Run*> v;
  for (auto& r : g_runs)
    if (IEq(r.root, g_wb->root) && !r.probs.empty()) v.push_back(&r);
  std::sort(v.begin(), v.end(), [](Run* a, Run* b) { return a->stamp != b->stamp ? a->stamp > b->stamp : a->serial > b->serial; });
  return v;
}

// Whose problems F8 walks and the list shows: the task whose terminal is in front, else the one with problems that
// finished (or found some) last
Run* CurrentRun() {
  if (g_wb->PanelVisible())
    if (int id = g_wb->terminal->ActiveId())
      for (auto& r : g_runs)
        if (r.term == id && IEq(r.root, g_wb->root) && !r.probs.empty()) return &r;
  auto v = RunsWithProblems();
  return v.empty() ? nullptr : v[0];
}

wchar_t SevIcon(problems::Severity s) { return s == problems::Error ? ic::Error : s == problems::Warning ? ic::Warning : ic::Info; }

wstring PosText(const Problem& p) {
  if (p.line <= 0) return L"";
  return p.col > 0 ? Format(L"行 %d，列 %d", p.line, p.col) : Format(L"行 %d", p.line);
}

// the last problem opened (F8 continues from it)
int g_navSerial = 0, g_navVersion = -1, g_navIndex = -1;
wstring g_navKey, g_navLast;

void OpenProblem(Run& r, int i) {
  int n = (int)r.probs.size();
  if (i < 0 || i >= n) return;
  const Problem& p = r.probs[i];
  g_navSerial = r.serial, g_navVersion = r.version, g_navIndex = i, g_navKey = p.Key();
  wstring head = Format(L"第 %d/%d 个问题: ", i + 1, n), tail;
  int level = p.sev == problems::Error ? 2 : p.sev == problems::Warning ? 1 : 0;
  if (!p.file.empty() && IsFile(p.file)) {
    // where the edits moved it since the task ran (its squiggle), else where the task said
    int line = p.line > 0 ? p.line : -1, col = p.col > 0 ? p.col : -1;
    if (p.line > 0) diag::Locate(p.file, DiagOwnerOf(r), ToDiag(p), line, col);
    g_wb->OpenFile(p.file, line, col, -1, true);
    // just opened: its squiggle is placed now (from the token at the column, the line's text without one)
    int l2 = line, c2 = col;
    if (p.line > 0 && diag::Locate(p.file, DiagOwnerOf(r), ToDiag(p), l2, c2) && (l2 != line || c2 != col))
      g_wb->OpenFile(p.file, l2, c2, -1, true);
  } else if (!p.file.empty()) {
    tail = L" (文件已不存在: " + p.file + L")";
  } else if (p.line > 0) {
    tail = L" (找不到文件 " + p.printed + L")";
  } else if (!p.printed.empty()) {
    tail = L" (" + p.printed + L")";
  }
  g_navLast = Format(L"%d/%d | %s | %d:%d | ", i + 1, n, (p.file.empty() ? L"?" + p.printed : p.file).c_str(), p.line, p.col) +
              p.Describe() + tail;
  g_wb->Notify(head + p.Describe() + tail, level);
}

// Accepting a list item later: the run's problems may have changed meanwhile (it was still running, or ran again)
void OpenProblemLater(int serial, int version, int index, const wstring& key) {
  Run* r = FindSerial(serial);
  if (!r) return;
  if (r->version != version) {
    index = -1;
    for (int i = 0; i < (int)r->probs.size(); i++)
      if (r->probs[i].Key() == key) index = i;
  }
  if (index < 0) g_wb->Notify(L"此问题已不在最新的结果中。", 1);
  else OpenProblem(*r, index);
}

void ShowProblemList(bool all) {
  Run* cur = CurrentRun();
  std::vector<Run*> runs;
  if (all) runs = RunsWithProblems();
  else if (cur) runs.push_back(cur);
  std::vector<PickItem> items;
  if (runs.empty()) {
    bool ran = false;
    for (auto& r : g_runs) ran = ran || IEq(r.root, g_wb->root);
    PickItem it;
    it.icon = ic::Check;
    it.label = L"没有发现问题";
    it.desc = ran ? L"最近运行的任务输出中没有可识别的错误或警告" : L"运行任务后，这里会列出其输出中的错误和警告";
    it.accept = [] {};
    items.push_back(std::move(it));
    g_wb->quick->OpenList(L"问题", std::move(items));
    return;
  }
  int sel = -1, total[3] = {};
  size_t dropped = 0;
  for (Run* r : runs) {
    for (int k = 0; k < 3; k++) total[k] += r->counts[k];
    dropped += r->dropped;
    auto& v = r->probs;
    for (size_t i = 0; i < v.size();) {
      // a file and its problems
      size_t e = i + 1;
      auto same = [](const Problem& a, const Problem& b) {
        return a.file.empty() && b.file.empty() ? IEq(a.printed, b.printed) : IEq(a.file, b.file);
      };
      while (e < v.size() && same(v[e], v[i])) e++;
      const Problem& first = v[i];
      PickItem f;
      bool tool = first.file.empty() && first.line <= 0;
      f.icon = tool ? ic::Terminal : ic::File;
      f.label = PathName(first.file.empty() ? first.printed : first.file);
      if (!first.file.empty()) {
        wstring dir = PathParent(first.file);
        f.desc = PathUnder(dir, g_wb->root) ? (IEq(dir, g_wb->root) ? L"" : PathRel(dir, g_wb->root)) : dir;
      } else if (!tool) {
        f.desc = L"未找到文件";
      }
      f.detail = Format(L"%d 个问题", (int)(e - i));
      if (all) f.detail += L" · " + r->task.label;
      f.separatorAbove = !items.empty();
      int serial = r->serial, version = r->version;
      {
        int idx = (int)i;
        wstring key = first.Key();
        f.accept = [serial, version, idx, key] { OpenProblemLater(serial, version, idx, key); };
      }
      items.push_back(std::move(f));
      for (size_t k = i; k < e; k++) {
        const Problem& p = v[k];
        PickItem it;
        it.icon = SevIcon(p.sev);
        it.label = p.text;
        it.desc = p.code;
        it.detail = PosText(p);
        int idx = (int)k;
        wstring key = p.Key();
        it.accept = [serial, version, idx, key] { OpenProblemLater(serial, version, idx, key); };
        if (sel < 0 && serial == g_navSerial && version == g_navVersion && idx == g_navIndex) sel = (int)items.size();
        items.push_back(std::move(it));
      }
      i = e;
    }
  }
  if (sel < 0) sel = 1;  // the first problem (after its file)
  wstring ph = CountText(total);
  if (all) ph += L" · 所有任务";
  else ph += L" · 来自任务“" + runs[0]->task.label + L"”" + (runs[0]->running ? L" (运行中)" : L"");
  if (dropped) ph += Format(L" · 只列出了前 %d 个", (int)kMaxProblems);
  if (!all) {
    int others = 0;
    for (Run* r : RunsWithProblems())
      if (r != cur) others += r->counts[0] + r->counts[1] + r->counts[2];
    if (others) {
      PickItem it;
      it.icon = ic::ListFlat;
      it.label = L"显示所有任务的问题";
      it.detail = Format(L"其他任务还有 %d 个问题", others);
      it.separatorAbove = true;
      it.accept = [] { RunOnUI([] { ShowProblemList(true); }); };
      items.push_back(std::move(it));
    }
  }
  g_wb->quick->OpenList(ph, std::move(items), sel);
}
}  // namespace

void ShowProblems() { ShowProblemList(false); }

bool HasProblems() { return CurrentRun() != nullptr; }

void GoToProblem(int dir) {
  Run* r = CurrentRun();
  if (!r) {
    bool ran = false;
    for (auto& run : g_runs) ran = ran || IEq(run.root, g_wb->root);
    g_wb->Notify(ran ? L"没有问题: 最近运行的任务输出中没有可识别的错误或警告。" : L"没有问题: 运行任务后，可以在其输出中的错误和警告间跳转。");
    return;
  }
  int n = (int)r->probs.size(), i = -1;
  if (g_navSerial == r->serial) {
    if (g_navVersion == r->version && g_navIndex >= 0 && g_navIndex < n) i = g_navIndex;
    else
      for (int k = 0; k < n && i < 0; k++)
        if (r->probs[k].Key() == g_navKey) i = k;
  }
  i = i < 0 ? (dir > 0 ? 0 : n - 1) : (i + dir + n) % n;
  OpenProblem(*r, i);
}

// ---------------------------------------------------------------- commands
void Init() { g_wb->terminal->onSessionClosed = [](int id) { OnSessionClosed(id); }; }

void PickAndRun() {
  if (!NeedFolder()) return;
  WithTasks([](const std::vector<Task>& all) { ShowPick(all, g_wb->root, L"选择要运行的任务"); });
}

void RunGroup(const wstring& group) {
  if (!NeedFolder()) return;
  WithTasks([group](const std::vector<Task>& all) { RunGroupIn(all, g_wb->root, group); });
}

void Rerun() {
  if (!NeedFolder()) return;
  WithTasks([](const std::vector<Task>& all) {
    wstring root = g_wb->root;
    // this session's last task, else the one run last in this folder before (with its current definition)
    std::vector<wstring> keys;
    if (g_lastTask && IEq(g_lastRoot, root)) keys.push_back(g_lastTask->Key());
    for (auto& k : Recent(root)) keys.push_back(k);
    for (auto& k : keys)
      for (auto& t : all)
        if (t.Key() == k) return StartTask(t, root);
    RunGroupIn(all, root, L"build");
  });
}

void PickAndKill() {
  std::vector<Run*> running;
  for (auto& r : g_runs)
    if (r.running) running.push_back(&r);
  if (running.empty()) {
    g_wb->Notify(L"没有正在运行的任务。");
    return;
  }
  if (running.size() == 1) return Kill(running[0]->serial);
  std::vector<PickItem> items;
  for (Run* r : running) {
    PickItem it;
    it.icon = ic::Sync;
    it.label = r->task.label;
    it.desc = r->cmd;
    it.detail = Duration(NowMs() - r->start);
    int serial = r->serial;
    it.accept = [serial] { Kill(serial); };
    items.push_back(std::move(it));
  }
  g_wb->quick->OpenList(L"选择要终止的任务", std::move(items));
}

void Configure() {
  if (!NeedFolder()) return;
  wstring dir = PathJoin(g_wb->root, L".glance"), path = PathJoin(dir, L"tasks.json");
  if (!IsFile(path)) {
    CreateDirectoryW(dir.c_str(), nullptr);
    static const char* kTemplate =
        "// Glance 任务: 任务: 运行任务... (重新运行上一个任务: Ctrl+Shift+B)\n"
        "// 每个任务:\n"
        "//   \"label\"    名称\n"
        "//   \"command\"  命令行，由 cmd.exe 运行\n"
        "//   \"args\"     (可选) 追加到命令后的参数\n"
        "//   \"cwd\"      (可选) 工作目录，相对于此文件夹\n"
        "//   \"group\"    (可选) \"build\" 或 \"test\": 任务: 运行生成任务 / 运行测试任务\n"
        "// 命令和工作目录中可以用 ${workspaceFolder}、${file}、${fileDirname}、${relativeFile}、${env:NAME}。\n"
        "// .vscode/tasks.json 中的 shell / process 任务也会列出。\n"
        "{\n"
        "  \"tasks\": [\n"
        "    // { \"label\": \"构建\", \"command\": \"npm run build\", \"group\": \"build\" },\n"
        "    // { \"label\": \"测试\", \"command\": \"npm test\", \"group\": \"test\" },\n"
        "    // { \"label\": \"开发服务器\", \"command\": \"npm run dev\", \"cwd\": \"web\" }\n"
        "  ]\n"
        "}\n";
    wstring err;
    if (!WriteAtomic(path, kTemplate, &err)) {
      g_wb->Notify(L"无法创建 " + path + L": " + err, 2);
      return;
    }
  }
  g_wb->OpenFile(path);
}

bool AnyRunning() {
  for (auto& r : g_runs)
    if (r.running) return true;
  return false;
}

namespace {
void AddRunningItem(std::vector<StatusItem>& items);
}

void AddStatusItems(std::vector<StatusItem>& items) {
  AddRunningItem(items);
  // the problems found in the output of this folder's tasks (the latest run of each)
  int c[3] = {};
  wstring tip;
  for (Run* r : RunsWithProblems()) {
    for (int k = 0; k < 3; k++) c[k] += r->counts[k];
    tip += L"\n任务“" + r->task.label + L"”: " + CountText(r->counts) + (r->running ? L" (运行中)" : L"");
  }
  if (!c[0] && !c[1] && !c[2]) return;
  tip = L"问题" + tip + L"\n点击显示问题列表 · F8 转到下一个问题";
  auto add = [&](wchar_t icon, int n) {
    StatusItem it;
    it.icon = icon;
    it.text = Format(L"%d", n);
    it.tip = tip;
    it.onClick = [] { ShowProblems(); };
    items.push_back(std::move(it));
  };
  if (c[0] || c[1]) {
    add(ic::Error, c[0]);
    add(ic::Warning, c[1]);
  } else {
    add(ic::Info, c[2]);
  }
}

namespace {
void AddRunningItem(std::vector<StatusItem>& items) {
  std::vector<Run*> running;
  for (auto& r : g_runs)
    if (r.running) running.push_back(&r);
  if (running.empty()) return;
  StatusItem it;
  it.icon = ic::Sync;
  if (running.size() == 1) {
    Run* r = running[0];
    it.text = r->task.label;
    it.tip = L"任务“" + r->task.label + L"”正在运行 — " + r->cmd + L"\n点击显示它的终端";
    int term = r->term;
    it.onClick = [term] { ShowTerminal(term); };
  } else {
    it.text = Format(L"%d 个任务", (int)running.size());
    it.tip = L"正在运行:";
    for (Run* r : running) it.tip += L"\n" + r->task.label;
    it.onClick = [] {
      std::vector<PickItem> list;
      for (auto& r : g_runs) {
        if (!r.running) continue;
        PickItem p;
        p.icon = ic::Sync;
        p.label = r.task.label;
        p.desc = r.cmd;
        p.detail = Duration(NowMs() - r.start);
        int term = r.term;
        p.accept = [term] { ShowTerminal(term); };
        list.push_back(std::move(p));
      }
      g_wb->quick->OpenList(L"显示任务的终端", std::move(list));
    };
  }
  items.push_back(std::move(it));
}
}  // namespace

wstring Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  wstring root = g_wb->root;
  if (op == L"list") {  // label | source | command | cwd | group
    wstring out;
    for (auto& t : Detect(root))
      out += t.label + L" | " + t.source + L" | " + t.command + L" | " + (t.cwd.empty() ? L"." : t.cwd) + L" | " +
             (t.group.empty() ? L"-" : t.group + (t.isDefault ? L"*" : L"")) + L"\n";
    return out.empty() ? L"(none)" : out;
  }
  if (op == L"run") {
    auto all = Detect(root);
    const Task* t = FindTask(all, rest);
    if (!t) return L"error: no task " + rest;
    StartTask(*t, root);
    return L"ok";
  }
  if (op == L"rerun") {
    Rerun();
    return L"ok";
  }
  if (op == L"build" || op == L"test") {
    RunGroup(op);
    return L"ok";
  }
  if (op == L"state") {
    wstring out;
    for (auto& r : g_runs) {
      if (r.running)
        out += Format(L"running %s | %.1fs | pid=%u term=%d\n", r.task.label.c_str(), (NowMs() - r.start) / 1000.0, r.pid, r.term);
      else
        out += Format(L"done %s | exit=%s%s | %.1fs | pid=%u term=%d\n", r.task.label.c_str(), CodeText(r.code).c_str(),
                      r.killed ? L" killed" : L"", r.ms / 1000.0, r.pid, r.term);
    }
    out += L"last=" + (g_lastTask ? g_lastTask->label : L"-") + L"\n";
    return out;
  }
  if (op == L"kill") {
    Run* r = FindRunByLabel(rest);
    if (!r || !r->running) return L"error: not running " + rest;
    Kill(r->serial);
    return L"ok";
  }
  if (op == L"text") {  // the terminal text of a task
    Run* r = FindRunByLabel(rest);
    if (!r || !r->term) return L"error: no terminal for " + rest;
    return g_wb->terminal->SessionText(r->term);
  }
  // problems [label]: severity | path ("?" + as printed when not found) | line:col | message, then a summary
  auto listProblems = [](const std::vector<Problem>& v, const int c[3], size_t dropped, const wstring& what) {
    wstring out;
    for (auto& p : v)
      out += Format(L"%s | %s | %d:%d | ", problems::SeverityName(p.sev),
                    (p.file.empty() ? L"?" + p.printed : p.file).c_str(), p.line, p.col) +
             (p.code.empty() ? L"" : p.code + L": ") + p.text + L"\n";
    out += Format(L"# %s errors=%d warnings=%d infos=%d listed=%d dropped=%d", what.c_str(), c[0], c[1], c[2], (int)v.size(),
                  (int)dropped);
    return out;
  };
  if (op == L"problems") {
    Run* r = rest.empty() ? CurrentRun() : FindRunByLabel(rest);
    if (!r) return L"# none";
    return listProblems(r->probs, r->counts, r->dropped,
                        L"task=" + r->task.label + (r->running ? L" running" : L"") +
                            (r->col && !r->col->done ? L" parsing" : L"") + Format(L" version=%d", r->version));
  }
  if (op == L"nextproblem" || op == L"prevproblem") {
    g_navLast.clear();
    GoToProblem(op == L"nextproblem" ? 1 : -1);
    return g_navLast.empty() ? L"none" : g_navLast;
  }
  if (op == L"showproblems") {
    if (rest == L"all") ShowProblemList(true);
    else ShowProblems();
    return L"ok";
  }
  if (op == L"parse") {  // parse <file>: the parser alone, on a text file (paths resolved from the file's folder)
    string text;
    if (!ReadAll(rest, text, 64u << 20)) return L"error: cannot read " + rest;
    problems::Context ctx;
    ctx.bases = OutputPathBases(PathParent(FullPath(rest)));
    ctx.index = fileindex::Get();
    ctx.root = root;
    uint64_t t0 = NowMs();
    auto p = problems::ParseText(text, std::move(ctx), kMaxProblems);
    return listProblems(p.problems, p.counts, p.dropped, Format(L"lines=%d ms=%d", (int)p.lines, (int)(NowMs() - t0)));
  }
  if (op == L"link") {  // link <label>|<text>: Ctrl+click on <text> in the task's terminal
    size_t bar = rest.find(L'|');
    if (bar == wstring::npos) return L"error: link <label>|<text>";
    Run* r = FindRunByLabel(Trim(rest.substr(0, bar)));
    if (!r || !r->term) return L"error: no terminal";
    ShowTerminal(r->term);
    UpdateWindow(g_wb->terminal->hwnd);
    float x, y;
    if (!g_wb->terminal->FindVisible(r->term, rest.substr(bar + 1), x, y)) return L"error: text not visible";
    return g_wb->terminal->OpenLinkAt(x, y) ? L"ok" : L"error: no link there";
  }
  return L"error: task list | run <label> | rerun | build | test | state | kill <label> | text <label> | link <label>|<text> | problems [label] | nextproblem | prevproblem | showproblems [all] | parse <file>";
}
}  // namespace tasks
