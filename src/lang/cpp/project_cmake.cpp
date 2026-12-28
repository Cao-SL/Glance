// CMakeLists.txt, best effort: the commands are walked in order with the plain variables, lists, functions and loops
// they use, and what they say about targets is collected. Nothing CMake would find out by running something is known;
// a value nobody set marks what is built from it, and that is left out. Conditions: the ones that ask for the system
// are answered (Windows), of the ones that can not be told both sides are taken. The result of file(GLOB) stays a
// pattern, so no folder is listed and a new file belongs to its target at once.
#pragma optimize("s", on)
#include "project_table.h"

namespace lang::cpp::proj {
namespace {
constexpr char kUnknown = '\x01';
constexpr char kLine = '\x02';  // in front of options: a command line, not one argument

using List = std::vector<string>;

struct Arg {
  std::string_view text;
  char kind;  // 'u' unquoted, 'q' quoted, 'b' in brackets, '(' ')' in conditions
};
struct Command {
  string name;  // lower case
  std::vector<Arg> args;
  uint32_t next = 0;  // if, elseif, else: the next branch or endif; foreach, function, ..: the end
};
struct Script {
  string text;
  std::vector<Command> cmds;

  void Parse() {
    const std::string_view s = text;
    size_t i = 0;
    auto bracket = [&](size_t at) -> size_t {  // [==[ at `at`: its length, else 0
      size_t k = at + 1;
      while (k < s.size() && s[k] == '=') k++;
      return s[at] == '[' && k < s.size() && s[k] == '[' ? k + 1 - at : 0;
    };
    auto past = [&](size_t at, size_t n, std::string_view* body) {  // behind the closing bracket
      const string close = "]" + string(n - 2, '=') + "]";
      const size_t z = s.find(close, at + n);
      if (body) *body = s.substr(at + n, (z == s.npos ? s.size() : z) - at - n);
      return z == s.npos ? s.size() : z + close.size();
    };
    auto comment = [&] {
      if (i + 1 < s.size() && s[i + 1] == '[')
        if (const size_t n = bracket(i + 1)) return void(i = past(i + 1, n, nullptr));
      i = std::min(s.find('\n', i), s.size());
    };
    auto word = [](char c) { return isalnum((uint8_t)c) || c == '_'; };
    while (i < s.size() && cmds.size() < 200000) {
      if (s[i] == '#') {
        comment();
        continue;
      }
      if (!word(s[i])) {
        i++;
        continue;
      }
      const size_t a = i;
      while (i < s.size() && word(s[i])) i++;
      const std::string_view name = s.substr(a, i - a);
      while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
      if (i >= s.size() || s[i] != '(') continue;
      i++;
      Command c{LowerKey(name)};
      for (int depth = 1; i < s.size();) {
        const char ch = s[i];
        if ((uint8_t)ch <= ' ') {
          i++;
        } else if (ch == '#') {
          comment();
        } else if (ch == '(' || ch == ')') {
          depth += ch == '(' ? 1 : -1;
          i++;
          if (!depth) break;
          c.args.push_back({s.substr(i - 1, 1), ch});
        } else if (ch == '"') {
          const size_t b = ++i;
          while (i < s.size() && s[i] != '"') i += s[i] == '\\' ? 2 : 1;
          c.args.push_back({s.substr(b, std::min(i, s.size()) - b), 'q'});
          i++;
        } else if (const size_t n = ch == '[' ? bracket(i) : 0) {
          std::string_view body;
          i = past(i, n, &body);
          c.args.push_back({body, 'b'});
        } else {
          const size_t b = i;
          while (i < s.size() && (uint8_t)s[i] > ' ' && !strchr("()#\"", s[i])) {
            if (s[i] == '$' && i + 1 < s.size() && s[i + 1] == '<') {  // (a generator expression may hold quotes and blanks no further)
              i += 2;
            } else {
              i += s[i] == '\\' ? 2 : 1;
            }
          }
          i = std::min(i, s.size());
          if (i < s.size() && s[i] == '"' && i > b) {  // -DX="a b"
            i++;
            while (i < s.size() && s[i] != '"') i += s[i] == '\\' ? 2 : 1;
            i = std::min(i + 1, s.size());
          }
          c.args.push_back({s.substr(b, i - b), 'u'});
        }
      }
      cmds.push_back(std::move(c));
    }
    // blocks
    std::vector<uint32_t> open;
    for (uint32_t k = 0; k < cmds.size(); k++) {
      const string& n = cmds[k].name;
      cmds[k].next = (uint32_t)cmds.size();
      if (n == "if" || n == "foreach" || n == "while" || n == "function" || n == "macro") {
        open.push_back(k);
      } else if ((n == "elseif" || n == "else") && !open.empty()) {
        cmds[open.back()].next = k, open.back() = k;
      } else if ((n == "endif" || n == "endforeach" || n == "endwhile" || n == "endfunction" || n == "endmacro") && !open.empty()) {
        cmds[open.back()].next = k, open.pop_back();
      }
    }
  }
};

struct Folder {  // what a CMakeLists.txt says for its folder and the ones it adds
  string src, bin;
  List inc, def, opt;  // inc: the kind in front ('i', 's')
};
struct Target {
  Folder* folder = nullptr;
  List src, inc, def, opt, links;  // for itself
  List outInc, outDef, outOpt;     // for the ones that link it
  string std, stdC;
  bool walked = false;
  bool built = false;  // has files to compile
};
struct Scope {
  std::unordered_map<string, string> v;
  Scope* up = nullptr;
};

struct Reader {
  Table& t;
  int maxFiles;
  bool gnu = false;  // built with something else than cl
  std::unordered_map<string, string> cache{};
  std::map<string, Target> targets{};
  std::vector<string> order{};
  std::unordered_map<string, string> alias{};
  std::deque<Folder> folders{};
  std::unordered_set<string> added{};  // their paths, lower case
  std::deque<std::shared_ptr<Script>> scripts{};
  struct Function {
    const Script* script;
    uint32_t from, to;
    bool macro;
  };
  std::unordered_map<string, Function> functions{};
  string root{};
  int budget = 300000;  // commands
  size_t work = 64 << 20;  // bytes of values made
  int depth = 0;

  // ---------------- values
  static string Slashes(string s) {
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
  }
  const string* Get(const Scope* s, const string& n) const {
    for (; s; s = s->up)
      if (auto it = s->v.find(n); it != s->v.end()) return &it->second;
    auto it = cache.find(n);
    return it == cache.end() ? nullptr : &it->second;
  }
  string Expand(std::string_view s, const Scope* sc, int level = 0) {
    string o;
    if (level > 20) return o;
    for (size_t i = 0; i < s.size(); i++) {
      if (s[i] == '\\' && i + 1 < s.size()) {
        const char c = s[++i];
        if (c == ';') o += "\\;";
        else o += c == 'n' ? '\n' : c == 't' ? '\t' : c;
        continue;
      }
      const bool env = s[i] == '$' && s.substr(i + 1, 4) == "ENV{";
      if (s[i] != '$' || !(env || (i + 1 < s.size() && s[i + 1] == '{'))) {
        o += s[i];
        continue;
      }
      const size_t b = i + (env ? 5 : 2);
      size_t z = b;
      for (int p = 1; z < s.size(); z++)
        if (s[z] == '{') p++;
        else if (s[z] == '}' && !--p) break;
      const string n = Expand(s.substr(b, z - b), sc, level + 1);
      if (env) {
        wchar_t buf[4096];
        const DWORD k = n.empty() ? 0 : GetEnvironmentVariableW(Widen(n).c_str(), buf, 4096);
        if (k && k < 4096) o += Slashes(Narrow(buf));
        else o += kUnknown;
      } else if (const string* v = Get(sc, n)) {
        o += *v;
      } else {
        o += kUnknown;
      }
      i = z;
    }
    if (o.size() > work) return work = 0, budget = 0, string();
    work -= o.size();
    return o;
  }
  // "a;b", not inside $<..>
  template <class F>
  static void Items(std::string_view v, F f) {
    size_t a = 0;
    int in = 0;
    for (size_t i = 0; i <= v.size(); i++) {
      if (i < v.size() && v[i] == '$' && i + 1 < v.size() && v[i + 1] == '<') in++;
      else if (i < v.size() && v[i] == '>' && in) in--;
      if (i < v.size() && (v[i] != ';' || in || (i && v[i - 1] == '\\'))) continue;
      if (i > a) f(v.substr(a, i - a));
      a = i + 1;
    }
  }
  List Values(const Command& c, const Scope* sc) {
    List out;
    for (auto& a : c.args) {
      if (a.kind == '(' || a.kind == ')') continue;
      if (a.kind == 'b') {
        out.push_back(string(a.text));
        continue;
      }
      string v = Expand(a.text, sc);
      if (a.kind == 'q') out.push_back(std::move(v));
      else Items(v, [&](std::string_view x) { out.push_back(string(x)); });
      if (out.size() > 200000) break;
    }
    return out;
  }

  // $<...>: for Debug, this compiler, this system
  string Gen(std::string_view s, int level = 0) {
    string o;
    for (size_t i = 0; i < s.size(); i++) {
      if (s[i] != '$' || i + 1 >= s.size() || s[i + 1] != '<') {
        o += s[i];
        continue;
      }
      size_t z = i + 2, colon = 0;
      int p = 1;
      for (; z < s.size(); z++) {
        if (s[z] == '$' && z + 1 < s.size() && s[z + 1] == '<') p++, z++;
        else if (s[z] == '>' && !--p) break;
        else if (s[z] == ':' && p == 1 && !colon) colon = z;
      }
      z = std::min(z, s.size());
      if (level > 20) return {};
      const string key = Gen(s.substr(i + 2, (colon ? colon : z) - i - 2), level + 1);
      const std::string_view rest = colon ? s.substr(colon + 1, z - colon - 1) : std::string_view();
      i = z;
      if (key == "0" || key == "INSTALL_INTERFACE") continue;
      const string v = Gen(rest, level + 1);
      List l;
      for (size_t a = 0; a <= v.size();) {
        const size_t e = std::min(v.find(',', a), v.size());
        l.push_back(v.substr(a, e - a)), a = e + 1;
      }
      auto any = [&](std::initializer_list<const char*> names) {
        for (auto& x : l)
          for (auto* n : names)
            if (!_stricmp(x.c_str(), n)) return "1";
        return "0";
      };
      if (key == "1" || key == "BUILD_INTERFACE" || key == "BUILD_LOCAL_INTERFACE") o += v;
      else if (key == "CONFIG") o += any({"Debug"});
      else if (key == "PLATFORM_ID") o += any({"Windows"});
      else if (key == "CXX_COMPILER_ID" || key == "C_COMPILER_ID") o += gnu ? any({"GNU"}) : any({"MSVC"});
      else if (key == "COMPILE_LANGUAGE") o += any({"C", "CXX"});
      else if (key == "COMPILE_LANG_AND_ID") o += gnu ? any({"GNU"}) : any({"MSVC"});
      else if (key == "NOT") o += v == "0" ? '1' : '0';
      else if (key == "BOOL") o += v.empty() || Truth(v) == 0 ? '0' : '1';
      else if (key == "AND") o += std::find(l.begin(), l.end(), "0") == l.end() ? '1' : '0';
      else if (key == "OR") o += std::find(l.begin(), l.end(), "1") != l.end() ? '1' : '0';
      else if (key == "STREQUAL") o += l.size() == 2 && l[0] == l[1] ? '1' : '0';
      else if (key == "IF" && l.size() == 3) o += l[0] == "1" ? l[1] : l[2];
      else if (key == "SEMICOLON") o += ';';
      else if (key == "COMMA") o += ',';
      // the rest (TARGET_PROPERTY, TARGET_OBJECTS, ...) is nothing here
      if (o.size() > 1 << 20) return {};
    }
    return o;
  }

  // ---------------- conditions: 1, 0, -1 not known
  static int Truth(const string& v) {
    if (v.find(kUnknown) != v.npos) return -1;
    for (auto* x : {"0", "OFF", "NO", "FALSE", "N", "IGNORE", "NOTFOUND", ""})
      if (!_stricmp(v.c_str(), x)) return 0;
    return v.ends_with("-NOTFOUND") ? 0 : 1;
  }
  struct Cond {
    Reader& r;
    const Scope* sc;
    std::vector<std::pair<string, char>> a;
    size_t i = 0;
    int level = 0;
    bool Is(const char* w) const { return i < a.size() && a[i].second == 'u' && a[i].first == w; }
    int Or() {
      int v = And();
      while (Is("OR")) {
        i++;
        const int w = And();
        v = v == 1 || w == 1 ? 1 : v == 0 && w == 0 ? 0 : -1;
      }
      return v;
    }
    int And() {
      int v = One();
      while (Is("AND")) {
        i++;
        const int w = One();
        v = v == 0 || w == 0 ? 0 : v == 1 && w == 1 ? 1 : -1;
      }
      return v;
    }
    static string Upper(string s) {
      for (auto& c : s) c = (char)toupper((uint8_t)c);
      return s;
    }
    string Value(const std::pair<string, char>& x) const {  // a variable's name stands for it
      if (x.second == 'u')
        if (const string* v = r.Get(sc, x.first)) return *v;
      return x.first;
    }
    int One() {
      if (++level > 100) return i = a.size(), -1;
      ScopeExit up{[&] { level--; }};
      if (i >= a.size()) return -1;
      if (a[i].second == '(') {
        i++;
        const int v = Or();
        if (i < a.size() && a[i].second == ')') i++;
        return v;
      }
      if (Is("NOT")) {
        i++;
        const int v = One();
        return v < 0 ? v : !v;
      }
      if (i + 1 < a.size() && a[i + 1].second != ')') {
        if (Is("DEFINED")) return i += 2, r.Get(sc, a[i - 1].first) ? 1 : -1;
        if (Is("TARGET")) return i += 2, r.targets.count(a[i - 1].first) || r.alias.count(a[i - 1].first) ? 1 : -1;
        if (Is("EXISTS")) {
          const string p = a[i + 1].first;
          i += 2;
          const string f = p.find(kUnknown) != p.npos ? string() : AbsPath({}, p);
          return f.empty() ? -1 : StampOf(Widen(f)) != 0;
        }
        for (auto* w : {"COMMAND", "POLICY", "TEST", "IS_DIRECTORY", "IS_ABSOLUTE", "IS_SYMLINK"})
          if (Is(w)) return i += 2, -1;
      }
      const auto x = a[i++];
      if (i + 1 < a.size() && a[i].second == 'u') {
        const string op = a[i].first;
        if (op == "STREQUAL" || op == "EQUAL") {
          i += 2;
          const string l = Value(x), v = Value(a[i - 1]);
          if (l == v) return 1;
          // (a name in capitals that nobody set: a variable we did not see)
          const bool lost = x.second == 'u' && !r.Get(sc, x.first) && x.first.find('_') != x.first.npos && x.first == Upper(x.first);
          return lost || l.find(kUnknown) != l.npos || v.find(kUnknown) != v.npos ? -1 : 0;
        }
        if (op == "IN_LIST" || op == "MATCHES" || op == "LESS" || op == "GREATER" || op == "LESS_EQUAL" || op == "GREATER_EQUAL" ||
            op.starts_with("VERSION_") || op.starts_with("STR") || op == "IS_NEWER_THAN" || op.starts_with("PATH_"))
          return i += 2, -1;
      }
      if (x.second == 'q') return Truth(x.first);
      if (const string* v = r.Get(sc, x.first)) return Truth(*v);
      for (auto* w : {"ON", "YES", "TRUE", "Y"})
        if (!_stricmp(x.first.c_str(), w)) return 1;
      if (!x.first.empty() && isdigit((uint8_t)x.first[0])) return Truth(x.first);
      return Truth(x.first) == 0 && !x.first.empty() ? 0 : -1;
    }
  };
  int Test(const Command& c, const Scope* sc) {
    Cond k{*this, sc};
    for (auto& a : c.args) {
      if (a.kind == '(' || a.kind == ')') k.a.push_back({string(a.text), a.kind});
      else if (a.kind == 'b') k.a.push_back({string(a.text), 'q'});
      else k.a.push_back({Expand(a.text, sc), a.kind});
    }
    return k.Or();
  }

  // ---------------- running
  Target* Find(const string& n) {
    auto a = alias.find(n);
    auto it = targets.find(a == alias.end() ? n : a->second);
    return it == targets.end() ? nullptr : &it->second;
  }
  static bool Good(const string& v) { return !v.empty() && v.find(kUnknown) == v.npos; }

  void Sources(Target& to, const Folder& at, const List& v, size_t from) {
    static const std::unordered_set<string> skip{"STATIC", "SHARED", "MODULE", "OBJECT", "INTERFACE", "IMPORTED", "EXCLUDE_FROM_ALL", "WIN32",
                                                 "MACOSX_BUNDLE", "GLOBAL", "UNKNOWN", "PUBLIC", "PRIVATE", "SYSTEM"};
    bool set = false;
    for (size_t i = from; i < v.size(); i++) {
      if (v[i] == "FILE_SET" || v[i] == "TYPE" || v[i] == "BASE_DIRS") {  // of C++ modules and header sets
        set = true, i++;
        continue;
      }
      if (v[i] == "FILES") {
        set = false;
        continue;
      }
      if (skip.count(v[i])) {
        set = false;
        continue;
      }
      if (set) continue;
      Items(v[i], [&](std::string_view x) {
        const string s = Gen(x);
        if (!Good(s) || to.src.size() > 200000) return;
        const Kind k = KindOf(s);
        if (k == Kind::Other) return;
        if (string p = AbsPath(at.src, s); !p.empty()) to.src.push_back(std::move(p));
      });
    }
  }

  void Call(const Function& f, const Command& c, Scope* sc, Folder* at) {
    if (depth > 12) return;
    depth++;
    const List v = Values(c, sc);
    Scope own;
    own.up = sc;
    Scope* in = f.macro ? sc : &own;
    const Command& head = f.script->cmds[f.from];
    string all, rest;
    const size_t named = head.args.empty() ? 0 : head.args.size() - 1;
    for (size_t i = 0; i < v.size(); i++) {
      if (i) all += ';';
      all += v[i];
      if (i >= named) rest += (rest.empty() ? "" : ";") + v[i];
      if (i < named) in->v[string(head.args[i + 1].text)] = v[i];
      if (i < 10) in->v["ARGV" + std::to_string(i)] = v[i];
    }
    in->v["ARGV"] = all, in->v["ARGN"] = rest, in->v["ARGC"] = std::to_string(v.size());
    Run(*f.script, f.from + 1, f.to, in, at);
    depth--;
  }

  const Script* Open(const string& path) {
    if ((int)scripts.size() >= maxFiles) return nullptr;
    auto s = std::make_shared<Script>();
    if (!ReadText(Widen(path), s->text, &t.files)) {
      if (!t.files.back().stamp && scripts.size()) t.files.pop_back();  // (not there: not watched)
      return nullptr;
    }
    s->Parse();
    scripts.push_back(s);
    return s.get();
  }

  void Add(const string& src, const string& bin, Scope* sc, const Folder* parent) {
    if (depth > 40) return;
    if (!added.insert(LowerKey(src)).second) return;
    const Script* s = Open(src + (src.ends_with('\\') ? "" : "\\") + "CMakeLists.txt");
    if (!s) return;
    folders.push_back(parent ? *parent : Folder());
    Folder* f = &folders.back();
    f->src = src, f->bin = bin;
    Scope own;
    own.up = sc;
    own.v["CMAKE_CURRENT_SOURCE_DIR"] = own.v["CMAKE_CURRENT_LIST_DIR"] = Slashes(src);
    own.v["CMAKE_CURRENT_BINARY_DIR"] = Slashes(bin);
    own.v["CMAKE_CURRENT_LIST_FILE"] = Slashes(src) + "/CMakeLists.txt";
    depth++;
    Run(*s, 0, (uint32_t)s->cmds.size(), &own, f);
    depth--;
    if (const string* v = Get(&own, "CMAKE_INCLUDE_CURRENT_DIR"); v && Truth(*v) == 1) f->inc.push_back("i" + src), f->inc.push_back("i" + bin);
    for (auto* flags : {"CMAKE_CXX_FLAGS", "CMAKE_C_FLAGS"})
      if (auto it = own.v.find(flags); it != own.v.end() && Good(it->second)) f->opt.push_back(kLine + it->second);
  }

  void Run(const Script& s, uint32_t from, uint32_t to, Scope* sc, Folder* at) {
    for (uint32_t i = from; i < to && i < s.cmds.size(); i++) {
      if (--budget < 0) return;
      const Command& c = s.cmds[i];
      if (c.name == "if") {
        bool taken = false;
        uint32_t k = i;
        for (; k < to && s.cmds[k].name != "endif"; k = s.cmds[k].next) {
          const Command& b = s.cmds[k];
          if (b.name != "if" && b.name != "elseif" && b.name != "else") break;
          const int r = taken ? 0 : b.name == "else" ? 1 : Test(b, sc);
          if (r) Run(s, k + 1, std::min(b.next, to), sc, at);
          if (r == 1) taken = true;
        }
        i = k;
      } else if (c.name == "foreach") {
        const List v = Values(c, sc);
        const uint32_t end = std::min(c.next, to);
        List over;
        if (v.size() > 1 && v[1] == "RANGE") {
          over.push_back("0");
        } else if (v.size() > 1 && v[1] == "IN") {
          bool lists = false;
          for (size_t k = 2; k < v.size(); k++) {
            if (v[k] == "LISTS" || v[k] == "ITEMS") lists = v[k] == "LISTS";
            else if (!lists) over.push_back(v[k]);
            else if (const string* x = Get(sc, v[k])) Items(*x, [&](std::string_view y) { over.push_back(string(y)); });
          }
        } else if (!v.empty()) {
          over.assign(v.begin() + 1, v.end());
        }
        if (depth < 40 && !v.empty()) {
          depth++;
          for (size_t k = 0; k < over.size() && k < 1000 && budget > 0; k++) {
            sc->v[v[0]] = over[k];
            Run(s, i + 1, end, sc, at);
          }
          depth--;
          sc->v.erase(v[0]);
        }
        i = end;
      } else if (c.name == "while") {
        i = std::min(c.next, to);
      } else if (c.name == "function" || c.name == "macro") {
        if (!c.args.empty()) functions[LowerKey(c.args[0].text)] = {&s, i, std::min(c.next, to), c.name == "macro"};
        i = std::min(c.next, to);
      } else if (auto f = functions.find(c.name); f != functions.end()) {
        const Function fn = f->second;
        Call(fn, c, sc, at);
      } else {
        One(c, sc, at);
      }
    }
  }

  static string Join(const List& v, size_t from, size_t to) {
    string s;
    for (size_t i = from; i < to && i < v.size(); i++) s += (s.empty() ? "" : ";") + v[i];
    return s;
  }

  void One(const Command& c, Scope* sc, Folder* at) {
    const string& n = c.name;
    auto starts = [&](const char* p) { return n.starts_with(p); };
    if (!(n == "set" || starts("target_") || starts("add_") || starts("include") || n == "list" || n == "file" || n == "project" || n == "option" ||
          starts("set_") || n == "get_filename_component" || n == "unset" || n == "link_libraries" || n == "aux_source_directory"))
      return;
    const List v = Values(c, sc);
    if (v.empty()) return;
    auto paths = [&](List& to, size_t from, List* out) {  // PUBLIC|PRIVATE|INTERFACE|SYSTEM|BEFORE|AFTER folders
      char kind = 'i';
      int who = out ? 2 : 0;
      for (size_t i = from; i < v.size(); i++) {
        if (v[i] == "SYSTEM") kind = 's';
        else if (v[i] == "BEFORE" || v[i] == "AFTER") continue;
        else if (v[i] == "PUBLIC") who = 2;
        else if (v[i] == "PRIVATE") who = 0;
        else if (v[i] == "INTERFACE") who = 1;
        else
          Items(v[i], [&](std::string_view x) {
            Items(Gen(x), [&](std::string_view y) {
              const string p = y.find(kUnknown) != y.npos ? string() : AbsPath(at->src, y);
              if (p.empty() || to.size() > 20000) return;
              if (who != 1) to.push_back(kind + p);
              if (who && out) out->push_back(kind + p);
            });
          });
      }
    };
    auto values = [&](List& to, size_t from, List* out) {
      int who = out ? 2 : 0;
      for (size_t i = from; i < v.size(); i++) {
        if (v[i] == "BEFORE") continue;
        else if (v[i] == "PUBLIC") who = 2;
        else if (v[i] == "PRIVATE") who = 0;
        else if (v[i] == "INTERFACE") who = 1;
        else
          Items(v[i], [&](std::string_view x) {
            Items(Gen(x), [&](std::string_view y) {
              if (y.find(kUnknown) != y.npos || to.size() > 20000) return;
              if (who != 1) to.push_back(string(y));
              if (who && out) out->push_back(string(y));
            });
          });
      }
    };
    if (n == "set") {
      if (!Good(v[0])) return;
      size_t end = v.size();
      if (end > 1 && v.back() == "PARENT_SCOPE") {
        if (sc->up) sc->up->v[v[0]] = Join(v, 1, end - 1);
        return;
      }
      for (size_t i = 1; i + 1 < v.size(); i++)
        if (v[i] == "CACHE") {
          if (!Get(sc, v[0])) cache[v[0]] = Join(v, 1, i);
          return;
        }
      if (end == 1) sc->v[v[0]] = "";
      else sc->v[v[0]] = Join(v, 1, end);
    } else if (n == "unset") {
      sc->v.erase(v[0]);
    } else if (n == "option") {
      if (!Get(sc, v[0])) cache[v[0]] = v.size() > 2 ? v[2] : "OFF";
    } else if (n == "project") {
      for (const string& p : {string("PROJECT"), v[0]}) {
        sc->v[p + "_SOURCE_DIR"] = Slashes(at->src);
        sc->v[p + "_BINARY_DIR"] = Slashes(at->bin);
      }
      sc->v["PROJECT_NAME"] = v[0];
      if (depth == 1) cache["CMAKE_PROJECT_NAME"] = v[0];
    } else if (n == "list") {
      if (v.size() < 3 || !(v[0] == "APPEND" || v[0] == "PREPEND")) return;
      const string* old = Get(sc, v[1]);
      string more = Join(v, 2, v.size()), was = old ? *old : string();
      if (was.size() + more.size() > work) return void(budget = 0);
      work -= was.size() + more.size();
      sc->v[v[1]] = was.empty() ? more : v[0] == "APPEND" ? was + ";" + more : more + ";" + was;
    } else if (n == "file") {
      if (v.size() < 3 || !v[0].starts_with("GLOB")) return;
      const bool deep = v[0] == "GLOB_RECURSE";
      string all;
      for (size_t i = 2; i < v.size(); i++) {
        if (v[i] == "RELATIVE" || v[i] == "LIST_DIRECTORIES") {
          i++;
          continue;
        }
        if (v[i] == "CONFIGURE_DEPENDS" || v[i] == "FOLLOW_SYMLINKS") continue;
        Items(v[i], [&](std::string_view x) {
          string p = x.find(kUnknown) != x.npos ? string() : AbsPath(at->src, x);
          if (p.empty()) return;
          if (deep) p = string(DirOf(p)) + "\\**\\" + string(NameOf(p));
          all += (all.empty() ? "" : ";") + Slashes(p);
        });
      }
      sc->v[v[1]] = all;
    } else if (n == "aux_source_directory") {
      if (v.size() < 2) return;
      string all;
      for (auto* e : {"c", "cc", "cpp", "cxx"})
        if (const string p = Good(v[0]) ? AbsPath(at->src, v[0]) : string(); !p.empty()) all += (all.empty() ? "" : ";") + Slashes(p) + "/*." + e;
      const string* old = Get(sc, v[1]);
      sc->v[v[1]] = old && !old->empty() ? *old + ";" + all : all;
    } else if (n == "get_filename_component") {
      if (v.size() < 3) return;
      string p = Slashes(v[1]);
      if (Good(p) && (v[2] == "DIRECTORY" || v[2] == "PATH")) p = p.substr(0, p.rfind('/') == p.npos ? 0 : p.rfind('/'));
      else if (Good(p) && (v[2] == "ABSOLUTE" || v[2] == "REALPATH")) p = Slashes(AbsPath(at->src, p));
      else if (Good(p) && v[2] == "NAME") p = p.substr(p.rfind('/') + 1);
      else p = kUnknown;
      sc->v[v[0]] = p;
    } else if (n == "include") {
      if (!Good(v[0]) || depth > 12) return;
      const string* list = Get(sc, "CMAKE_CURRENT_LIST_DIR");
      const string here = list ? *list : at->src;
      string p = AbsPath(at->src, v[0]);
      if (v[0].find_first_of("/\\.") == v[0].npos) {  // a module
        p.clear();
        if (const string* m = Get(sc, "CMAKE_MODULE_PATH"))
          Items(*m, [&](std::string_view x) {
            if (!p.empty() || x.find(kUnknown) != x.npos) return;
            const string f = AbsPath(at->src, string(x) + "/" + v[0] + ".cmake");
            if (!f.empty() && StampOf(Widen(f))) p = f;
          });
      }
      if (p.empty()) return;
      for (auto& w : t.files)
        if (LowerKey(Narrow(w.path)) == LowerKey(p)) return;
      const Script* s = Open(p);
      if (!s) return;
      sc->v["CMAKE_CURRENT_LIST_DIR"] = Slashes(string(DirOf(p)));
      depth++;
      Run(*s, 0, (uint32_t)s->cmds.size(), sc, at);
      depth--;
      sc->v["CMAKE_CURRENT_LIST_DIR"] = here;
    } else if (n == "add_subdirectory") {
      if (!Good(v[0])) return;
      const string src = AbsPath(at->src, v[0]);
      if (src.empty()) return;
      const string bin = v.size() > 1 && v[1] != "EXCLUDE_FROM_ALL" && v[1] != "SYSTEM" && Good(v[1]) ? AbsPath(at->bin, v[1]) : AbsPath(at->bin, v[0]);
      Add(src, bin, sc, at);
    } else if (n == "include_directories") {
      paths(at->inc, 0, nullptr);
    } else if (n == "add_definitions" || n == "add_compile_options") {
      values(at->opt, 0, nullptr);
    } else if (n == "add_compile_definitions") {
      values(at->def, 0, nullptr);
    } else if (n == "add_executable" || n == "add_library") {
      if (!Good(v[0])) return;
      if (v.size() > 2 && v[1] == "ALIAS") {
        alias[v[0]] = v[2];
        return;
      }
      if (targets.size() > 20000) return;
      auto [it, fresh] = targets.try_emplace(v[0]);
      if (fresh) order.push_back(v[0]);
      Target& g = it->second;
      if (!g.folder) g.folder = at;
      if (const string* x = Get(sc, "CMAKE_CXX_STANDARD")) g.std = *x;
      if (const string* x = Get(sc, "CMAKE_C_STANDARD")) g.stdC = *x;
      Sources(g, *at, v, 1);
    } else if (starts("target_")) {
      Target* g = Find(v[0]);
      if (!g) return;
      if (n == "target_include_directories") paths(g->inc, 1, &g->outInc);
      else if (n == "target_compile_definitions") values(g->def, 1, &g->outDef);
      else if (n == "target_compile_options") values(g->opt, 1, &g->outOpt);
      else if (n == "target_link_libraries") values(g->links, 1, nullptr);
      else if (n == "target_sources") Sources(*g, *at, v, 1);
      else if (n == "target_compile_features")
        for (auto& x : v)
          if (x.starts_with("cxx_std_")) g->std = x.substr(8);
          else if (x.starts_with("c_std_")) g->stdC = x.substr(6);
    } else if (n == "set_target_properties" || n == "set_property") {
      const size_t p = std::find(v.begin(), v.end(), n == "set_property" ? "PROPERTY" : "PROPERTIES") - v.begin();
      if (n == "set_property" && v[0] != "TARGET") return;
      for (size_t i = n == "set_property"; i < p && i < v.size(); i++) {
        Target* g = Find(v[i]);
        if (!g) continue;
        for (size_t k = p + 1; k + 1 < v.size(); k += 2) {
          if (v[k] == "CXX_STANDARD") g->std = v[k + 1];
          else if (v[k] == "C_STANDARD") g->stdC = v[k + 1];
          else if (v[k] == "COMPILE_DEFINITIONS") Items(v[k + 1], [&](std::string_view x) { if (x.find(kUnknown) == x.npos) g->def.push_back(Gen(x)); });
          else if (v[k] == "COMPILE_FLAGS" && Good(v[k + 1])) g->opt.push_back(Gen(v[k + 1]));
          else if (v[k] == "INCLUDE_DIRECTORIES" || v[k] == "INTERFACE_INCLUDE_DIRECTORIES")
            Items(v[k + 1], [&](std::string_view x) {
              const string f = x.find(kUnknown) != x.npos ? string() : AbsPath(at->src, Gen(x));
              if (!f.empty()) (v[k][0] == 'I' && v[k][2] == 'T' ? g->outInc : g->inc).push_back("i" + f);
            });
        }
      }
    }
  }

  // ---------------- result
  // What the targets it links hand on, each once.
  void Linked(Target& g, List& inc, List& def, List& opt, std::vector<Target*>& seen, bool own) {
    if (g.walked || seen.size() > 2000) return;
    g.walked = true, seen.push_back(&g);
    if (!own) {
      inc.insert(inc.end(), g.outInc.begin(), g.outInc.end());
      def.insert(def.end(), g.outDef.begin(), g.outDef.end());
      opt.insert(opt.end(), g.outOpt.begin(), g.outOpt.end());
    }
    for (auto& l : g.links)
      if (Target* o = Find(l)) Linked(*o, inc, def, opt, seen, false);
  }

  uint32_t Commit(Builder& b, uint32_t compiler, const Folder& f, Target* g, bool c) {
    List inc = f.inc, def = f.def, opt = f.opt;
    if (g) {
      inc.insert(inc.end(), g->inc.begin(), g->inc.end());
      def.insert(def.end(), g->def.begin(), g->def.end());
      opt.insert(opt.end(), g->opt.begin(), g->opt.end());
      std::vector<Target*> seen;
      Linked(*g, inc, def, opt, seen, g->built);
      for (auto* s : seen) s->walked = false;
    }
    Draft d;
    d.compiler = compiler;
    std::vector<std::string_view> one;
    string store;
    for (size_t i = 0; i < opt.size(); i++) {
      const std::string_view o = opt[i];
      if (o.empty()) continue;
      if (o[0] == kLine) SplitArgs(o.substr(1), false, store, one);
      else if (o.find(" -") != o.npos) SplitArgs(o, false, store, one);  // (add_definitions("-DA -DB"))
      else one = {o};
      if (one.size() == 1 && one[0].size() < 12 && i + 1 < opt.size() && opt[i + 1][0] != '-') one.push_back(opt[i + 1]);  // -include;x.h
      if (!one.empty()) b.Args(d, f.src, one, 0, !gnu || o[0] == '/');
    }
    for (auto& x : inc) b.Path(d, x[0], {}, std::string_view(x).substr(1));  // (absolute)
    for (auto& x : def) b.Define(d, x.starts_with("-D") ? std::string_view(x).substr(2) : std::string_view(x));
    bool cxx;
    if (g) {
      if (const int n = StandardOf("c++" + g->std, &cxx)) d.stdCxx = (uint8_t)n;
      if (const int n = StandardOf("c" + g->stdC, &cxx)) d.stdC = (uint8_t)n;
    }
    return b.Commit(d, c);
  }

  void Finish(string compiler) {
    Builder b(t);
    Draft d;
    if (!compiler.empty()) b.Compiler(d, compiler);
    std::unordered_set<string> used;
    std::vector<uint32_t> common;
    for (auto& n : order) {
      Target& g = targets[n];
      uint32_t r[2] = {Table::kNone, Table::kNone};
      size_t c = 0, cxx = 0;
      for (auto& s : g.src) {
        const Kind k = KindOf(s);
        c += k == Kind::C, cxx += k == Kind::Cxx;
      }
      g.built = c + cxx;  // (a library of headers only: seen as the ones that use it)
      auto recipe = [&](bool asC) {
        if (r[asC] == Table::kNone) r[asC] = Commit(b, d.compiler, *g.folder, &g, asC);
        return r[asC];
      };
      for (auto& s : g.src) {
        const Kind k = KindOf(s);
        if (k == Kind::Header || k == Kind::CxxHeader) {
          if (s.find_first_of("*?") == s.npos) t.headers.push_back(LowerKey(s));
          if (c + cxx) continue;
        }
        b.File(s, recipe(k == Kind::C || (k == Kind::Header && c > cxx)));
      }
      common.push_back(recipe(c > cxx));
    }
    // a header below a folder a target hands on, or has for itself, belongs to it
    const string top = LowerKey(root);
    for (bool own : {false, true})
      for (size_t i = 0; i < order.size(); i++) {
        const Target& g = targets[order[i]];
        for (auto& x : own ? g.inc : g.outInc) {
          string p = LowerKey(std::string_view(x).substr(1));
          if (x[0] != 'i' || !p.starts_with(top) || t.patterns.size() > 4000 || !used.insert(p).second) continue;
          t.patterns.push_back({std::move(p), {}, true, Table::Pattern::Includes, common[i]});
        }
      }
    for (auto& f : folders)
      if (t.patterns.size() < 6000) t.patterns.push_back({LowerKey(f.src), {}, true, Table::Pattern::Scope, Commit(b, d.compiler, f, nullptr, false)});
    b.Seal();
  }
};
}  // namespace

std::shared_ptr<Table> ReadCMake(const wstring& lists, const std::vector<wstring>& buildDirs, int maxFiles) {
  auto t = std::make_shared<Table>();
  t->source = Config::Source::CMake, t->from = lists;
  Reader r{*t, maxFiles};
  const string src = Narrow(PathParent(lists));
  r.root = src;
  string bin = src + (src.ends_with('\\') ? "" : "\\") + "build";
  // the newest build folder of this project: its compiler, and what find_package() and the user set
  uint64_t best = 0;
  for (auto& d : buildDirs) {
    const wstring f = PathJoin(d, L"CMakeCache.txt");
    WIN32_FILE_ATTRIBUTE_DATA a;
    t->files.push_back({f, StampOf(f)});  // (one that is not there may come)
    if (!GetFileAttributesExW(SysPath(f).c_str(), GetFileExInfoStandard, &a)) continue;
    const uint64_t time = (uint64_t)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime;
    if (time <= best) continue;
    string text;
    if (!ReadText(f, text, nullptr)) continue;
    std::unordered_map<string, string> vars;
    for (size_t i = 0; i < text.size();) {
      const size_t z = std::min(text.find('\n', i), text.size());
      std::string_view l = std::string_view(text).substr(i, z - i);
      i = z + 1;
      if (l.ends_with('\r')) l.remove_suffix(1);
      const size_t colon = l.find(':'), eq = l.find('=', colon == l.npos ? 0 : colon);
      if (l.empty() || l[0] == '#' || l[0] == '/' || colon == l.npos || eq == l.npos || l.substr(0, colon).ends_with("-ADVANCED")) continue;
      vars[string(l.substr(0, colon))] = l.substr(eq + 1);
    }
    if (LowerKey(AbsPath({}, vars["CMAKE_HOME_DIRECTORY"])) != LowerKey(src)) continue;
    best = time, bin = Narrow(d);
    r.cache = std::move(vars);
  }
  string compiler;
  for (auto* v : {"CMAKE_CXX_COMPILER", "CMAKE_C_COMPILER"})
    if (compiler.empty()) compiler = r.cache[v];
  const string name = LowerKey(compiler.substr(compiler.find_last_of("/\\") + 1));
  r.gnu = !name.empty() && !name.starts_with("cl.") && name != "cl" && !name.starts_with("clang-cl");
  // (the flags CMake puts there itself say nothing; the build type is Debug here whatever was built last)
  for (auto* v : {"CMAKE_CXX_FLAGS", "CMAKE_C_FLAGS", "CMAKE_BUILD_TYPE"}) r.cache.erase(v);
  for (auto* v : {"WIN32", "CMAKE_HOST_WIN32"}) r.cache[v] = "1";
  for (auto* v : {"UNIX", "APPLE", "LINUX", "ANDROID", "IOS", "CYGWIN", "EMSCRIPTEN", "BSD", "HAIKU", "MSYS"}) r.cache[v] = "";
  r.cache["MSVC"] = r.gnu ? "" : "1", r.cache["MINGW"] = r.gnu ? "1" : "";
  r.cache["CMAKE_SYSTEM_NAME"] = r.cache["CMAKE_HOST_SYSTEM_NAME"] = "Windows";
  r.cache["CMAKE_CXX_COMPILER_ID"] = r.cache["CMAKE_C_COMPILER_ID"] = r.gnu ? name.find("clang") != name.npos ? "Clang" : "GNU" : "MSVC";
  r.cache["CMAKE_SOURCE_DIR"] = r.cache["CMAKE_HOME_DIRECTORY"] = Reader::Slashes(src);
  r.cache["CMAKE_BINARY_DIR"] = Reader::Slashes(bin);
  Scope top;
  r.Add(src, bin, &top, nullptr);
  if (r.folders.empty()) return nullptr;
  r.Finish(compiler);
  return t;
}

}  // namespace lang::cpp::proj
