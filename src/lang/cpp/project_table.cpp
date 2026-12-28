// Tables of a project's files, command lines, and compile_commands.json (see project_table.h).
#pragma optimize("s", on)
#include "project_table.h"

#include "../../textio.h"

namespace lang::cpp::proj {

// ---------------------------------------------------------------- paths
namespace {
bool Slash(char c) { return c == '/' || c == '\\'; }
bool Letter(char c) { return (c | 32) >= 'a' && (c | 32) <= 'z'; }
char Low(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

bool Ascii(std::string_view s) {
  for (char c : s)
    if (c & 0x80) return false;
  return true;
}

uint64_t Hash(std::string_view s) {
  uint64_t h = s.size() * 0x9E3779B97F4A7C15ull;
  while (s.size() >= 8) {
    uint64_t v;
    memcpy(&v, s.data(), 8);
    h = (h ^ v) * 0xFF51AFD7ED558CCDull;
    h ^= h >> 32;
    s.remove_prefix(8);
  }
  uint64_t v = 0;
  if (!s.empty()) memcpy(&v, s.data(), s.size());
  h = (h ^ v) * 0xC4CEB9FE1A85EC53ull;
  return h ^ h >> 29;
}
uint32_t Hash32(std::string_view s) { return (uint32_t)Hash(s); }

std::string_view StemOf(std::string_view name) {
  const size_t dot = name.rfind('.');
  return dot == name.npos || !dot ? name : name.substr(0, dot);
}
}  // namespace

string AbsPath(std::string_view dir, std::string_view p) {
  while (!p.empty() && (p.front() == ' ' || p.front() == '"')) p.remove_prefix(1);
  while (!p.empty() && (p.back() == ' ' || p.back() == '"')) p.remove_suffix(1);
  if (p.size() > 32000 || dir.size() > 32000) return {};
  string s;
  if (p.size() >= 4 && Slash(p[0]) && Slash(p[1]) && (p[2] == '?' || p[2] == '.') && Slash(p[3])) p.remove_prefix(4);  // \\?\C:\.
  if (p.size() >= 2 && p[1] == ':' && Letter(p[0])) {
    s = p;
  } else if (p.size() >= 2 && Slash(p[0]) && Slash(p[1])) {
    s = p;
  } else if (!p.empty() && Slash(p[0])) {
    std::string_view q = p;
    for (std::string_view m : {"/mnt", "/cygdrive"})
      if (q.starts_with(m) && q.size() > m.size() + 1 && q[m.size()] == '/' && Letter(q[m.size() + 1]) &&
          (q.size() == m.size() + 2 || q[m.size() + 2] == '/'))
        q.remove_prefix(m.size());
    if (p[0] == '/' && Letter(q.size() > 1 ? q[1] : 0) && (q.size() == 2 || q[2] == '/'))
      s = string(1, (char)(q[1] & ~32)) + ":" + string(q.substr(2)) + "\\";
    else if (p[0] == '\\' && dir.size() >= 2 && dir[1] == ':')
      s = string(dir.substr(0, 2)) + string(p);
    else
      return {};  // of another system
  } else {
    if (dir.size() < 2 || !(dir[1] == ':' || (Slash(dir[0]) && Slash(dir[1])))) {
      const string d = dir.empty() || !Slash(dir[0]) ? string() : AbsPath({}, dir);
      if (d.empty()) return {};
      return AbsPath(d, p);
    }
    s = string(dir) + "\\" + string(p);
  }
  const bool unc = Slash(s[0]);
  string o;
  o.reserve(s.size() + 1);
  o = unc ? "\\\\" : s.substr(0, 2);
  std::vector<uint32_t> at;             // where the parts start in `o`
  const size_t keep = unc ? 2 : 0;      // \\server\share stays
  for (size_t i = 2; i < s.size();) {
    while (i < s.size() && Slash(s[i])) i++;
    size_t e = i;
    while (e < s.size() && !Slash(s[e])) e++;
    if (e == i) break;
    const std::string_view part = std::string_view(s).substr(i, e - i);
    if (part == "..") {
      if (at.size() > keep) o.resize(at.back()), at.pop_back();
    } else if (part != ".") {
      at.push_back((uint32_t)o.size());
      if (o.size() > 2 || !unc) o += '\\';
      o += part;
    }
    i = e;
  }
  if (o.size() == 2) {
    if (unc) return {};
    o += '\\';
  }
  return o;
}

string LowerKey(std::string_view s) {
  if (!Ascii(s)) return Narrow(Lower(Widen(s)));
  string r(s);
  for (auto& c : r) c = Low(c);
  return r;
}
std::string_view DirOf(std::string_view p) {
  const size_t i = p.find_last_of('\\');
  if (i == p.npos) return {};
  return p.substr(0, i == 2 && p[1] == ':' ? 3 : i);
}
std::string_view NameOf(std::string_view p) {
  const size_t i = p.find_last_of('\\');
  return i == p.npos ? p : p.substr(i + 1);
}

Kind KindOf(std::string_view n) {
  const size_t dot = n.rfind('.');
  if (dot == n.npos || n.size() - dot > 5) return Kind::Other;
  char e[6] = {};
  for (size_t i = dot + 1, k = 0; i < n.size(); i++) e[k++] = Low(n[i]);
  auto in = [&](std::initializer_list<const char*> l) {
    for (auto* x : l)
      if (!strcmp(x, e)) return true;
    return false;
  };
  if (in({"c", "m"})) return Kind::C;
  if (in({"cpp", "cc", "cxx", "c++", "cppm", "ixx", "mm", "cu", "cp"})) return Kind::Cxx;
  if (in({"h", "inc"})) return Kind::Header;
  if (in({"hpp", "hh", "hxx", "h++", "inl", "ipp", "tpp", "txx", "tcc", "cuh"})) return Kind::CxxHeader;
  return Kind::Other;
}

wstring SysPath(const wstring& p) {
  if (p.size() < 240 || p.starts_with(L"\\\\?\\")) return p;
  return p.starts_with(L"\\\\") ? L"\\\\?\\UNC" + p.substr(1) : L"\\\\?\\" + p;
}

namespace {
bool GlobRun(const char* p, const char* s, int depth, int& budget) {
  for (; *p; p++, s++) {
    if (*p == '*') {
      const bool deep = p[1] == '*';
      while (*p == '*') p++;
      if (deep && *p == '\\') p++;
      if (depth > 8) return false;
      for (;; s++) {
        if (--budget < 0) return false;
        if ((!deep || *s != '\\') && GlobRun(p, s, depth + 1, budget)) return true;
        if (!*s || (!deep && *s == '\\')) return false;
      }
    }
    if (!*s || (*p != *s && (*p != '?' || *s == '\\'))) return false;
  }
  return !*s;
}
}  // namespace
bool Glob(const char* p, const char* s, int depth) {
  int budget = 20000;
  return GlobRun(p, s, depth, budget);
}

uint64_t StampOf(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (!GetFileAttributesExW(SysPath(path).c_str(), GetFileExInfoStandard, &d)) return 0;
  const uint64_t t = (uint64_t)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime;
  if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return t | 1;
  return (t * 31 + ((uint64_t)d.nFileSizeHigh << 32 | d.nFileSizeLow)) | 1;
}
bool Changed(const std::vector<Watch>& w) {
  for (auto& f : w)
    if (StampOf(f.path) != f.stamp) return true;
  return false;
}
bool ReadText(const wstring& path, string& out, std::vector<Watch>* watch) {
  const uint64_t stamp = StampOf(path);
  if (watch) watch->push_back({path, stamp});
  out.clear();
  string raw;
  if (!stamp || !ReadAll(SysPath(path), raw, 32 << 20)) return false;
  return DecodeText(raw, out);
}

bool ListDir(const wstring& dir, const std::function<bool(const WIN32_FIND_DATAW&)>& each) {
  WIN32_FIND_DATAW fd;
  const wstring q = SysPath(dir);
  HANDLE h = FindFirstFileExW((q + (q.back() == L'\\' ? L"*" : L"\\*")).c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                              FIND_FIRST_EX_LARGE_FETCH);
  if (h == INVALID_HANDLE_VALUE) return false;
  do {
    if (fd.cFileName[0] == L'.' && (!fd.cFileName[1] || (fd.cFileName[1] == L'.' && !fd.cFileName[2]))) continue;
    if (!each(fd)) break;
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return true;
}

// ---------------------------------------------------------------- table
uint32_t Interner::Add(std::string_view s, bool* fresh) {
  const uint32_t n = Size();
  if (slots_.size() < (size_t)(n + 1) * 2) {
    slots_.assign(std::max<size_t>(64, slots_.size() * 2), 0);
    for (uint32_t i = 0; i < n; i++) {
      size_t k = Hash(Get(i)) & (slots_.size() - 1);
      while (slots_[k]) k = (k + 1) & (slots_.size() - 1);
      slots_[k] = i + 1;
    }
  }
  size_t k = Hash(s) & (slots_.size() - 1);
  for (; slots_[k]; k = (k + 1) & (slots_.size() - 1))
    if (Get(slots_[k] - 1) == s) {
      if (fresh) *fresh = false;
      return slots_[k] - 1;
    }
  slots_[k] = n + 1;
  text += s;
  off.push_back((uint32_t)text.size());
  if (fresh) *fresh = true;
  return n;
}

Table::Hit Table::Find(const string& path) const {
  Hit hit;
  if (recipes.empty()) return hit;
  const std::string_view folder = DirOf(path), name = NameOf(path);
  const uint32_t stem = Hash32(StemOf(name)), whole = Hash32(name);
  const Kind kind = KindOf(name);
  auto fits = [&](uint32_t r) { return kind != Kind::CxxHeader || !recipes[r].c; };
  auto under = [](std::string_view p, std::string_view dir) {
    return p.starts_with(dir) && (p.size() == dir.size() || p[dir.size()] == '\\' || dir.ends_with('\\'));
  };
  // folders are sorted: the ones in [first, last) are `dir` and what is below it ("dir\..."; both ends by search)
  auto lower = [&](std::string_view s) {
    uint32_t a = 0, n = folders.Size();
    while (n) {
      const uint32_t h = n / 2;
      if (folders.Get(a + h) < s) a += h + 1, n -= h + 1;
      else n = h;
    }
    return a;
  };
  auto entry = [&](uint32_t f) {
    return std::lower_bound(entries.begin(), entries.end(), f, [](const Entry& e, uint32_t v) { return e.folder < v; });
  };
  struct Count {
    std::vector<uint32_t> n;
    uint32_t best = kNone;
    void Add(uint32_t r, uint32_t k) {
      n[r] += k;
      if (best == kNone || n[r] > n[best]) best = r;
    }
  };

  const uint32_t own = lower(folder);
  if (own < folders.Size() && folders.Get(own) == folder) {
    Count count{std::vector<uint32_t>(recipes.size())};
    for (auto e = entry(own); e != entries.end() && e->folder == own; ++e) {
      if (e->name == whole) return {0, e->recipe};
      if (!fits(e->recipe)) continue;
      if (e->stem == stem && hit.level > 1) hit = {1, e->recipe};
      count.Add(e->recipe, 1);
    }
    if (hit.level > 2 && count.best != kNone) hit = {2, count.best};
  }
  const Pattern *inFolder = nullptr, *include = nullptr, *scope = nullptr;
  auto longer = [](const Pattern*& best, const Pattern& p) {
    if (!best || p.folder.size() > best->folder.size()) best = &p;
  };
  for (auto& p : patterns) {
    if (p.rank == Pattern::Sources) {
      if (!(p.deep ? under(folder, p.folder) : folder == p.folder)) continue;
      if (Glob(p.glob.c_str(), path.c_str()) && kind != Kind::Header && kind != Kind::CxxHeader) return {0, p.recipe};
      if (fits(p.recipe)) longer(inFolder, p);
    } else if (under(folder, p.folder) && fits(p.recipe)) {
      longer(p.rank == Pattern::Includes ? include : scope, p);
    }
  }
  if (hit.level <= 2) return hit;
  if (inFolder) return {2, inFolder->recipe};
  if (include) return {2, include->recipe};

  for (std::string_view up = folder; !up.empty();) {
    const string below = string(up) + (up.ends_with('\\') ? "" : "\\");
    string after = below;
    after.back()++;
    uint32_t a = lower(below), b = lower(after);
    Count count{std::vector<uint32_t>(recipes.size())};
    for (auto e = entry(a), z = entry(b); e != z; ++e) {
      if (!fits(e->recipe)) continue;
      if (e->stem == stem) return {3, e->recipe};
      count.Add(e->recipe, 1);
    }
    if (const uint32_t s = lower(up); s < folders.Size() && folders.Get(s) == up)
      for (auto e = entry(s); e != entries.end() && e->folder == s; ++e)
        if (fits(e->recipe)) count.Add(e->recipe, 1);
    for (auto& p : patterns)
      if (p.rank == Pattern::Sources && under(p.folder, up) && fits(p.recipe)) count.Add(p.recipe, 8);
    if (scope && scope->folder.size() >= up.size() && count.best == kNone) return {3, scope->recipe};
    if (count.best != kNone) return {up.size() <= 3 ? 4 : 3, count.best};
    const std::string_view next = DirOf(up);
    if (next.size() >= up.size()) break;
    up = next;
  }
  uint32_t best = 0;
  for (uint32_t i = 1; i < recipes.size(); i++)
    if (recipes[i].files > recipes[best].files) best = i;
  return {4, best};
}

std::shared_ptr<Config> Table::Make(uint32_t recipe, Kind kind) const {
  const Recipe& r = recipes[recipe];
  auto c = std::make_shared<Config>();
  c->source = source, c->from = from;
  c->c = r.said || kind == Kind::Header || kind == Kind::Other ? r.c : kind == Kind::C;
  c->standard = c->c ? r.stdC : r.stdCxx;
  std::vector<uint32_t> taken;
  for (uint32_t i = 0; i < lists[r.inc].second; i++) {
    const uint32_t id = items[lists[r.inc].first + i];
    const std::string_view t = tokens.Get(id);
    if (t[0] == 'a' || std::find(taken.begin(), taken.end(), id) != taken.end()) continue;
    taken.push_back(id);
    (t[0] == 'q' ? c->quoteDirs : t[0] == 'i' ? c->dirs : t[0] == 's' ? c->systemDirs : c->forced).push_back(Widen(t.substr(1)));
  }
  std::vector<std::pair<string, string>> defs;
  std::vector<std::string_view> names;  // of `defs`, without parameters; "" when undefined again
  for (uint32_t i = 0; i < lists[r.def].second; i++) {
    const std::string_view t = tokens.Get(items[lists[r.def].first + i]);
    std::string_view s = t.substr(1);
    size_t eq = 0;  // the first '=' outside the parameters
    int paren = 0;
    while (eq < s.size() && (paren || s[eq] != '=')) paren += s[eq] == '(' ? 1 : s[eq] == ')' ? -1 : 0, eq++;
    const std::string_view name = s.substr(0, eq);
    const std::string_view key = name.substr(0, name.find('('));
    if (auto it = std::find(names.begin(), names.end(), key); it != names.end()) *it = {}, defs[it - names.begin()].first.clear();
    if (t[0] == 'U' || key.empty()) continue;
    defs.push_back({string(name), eq < s.size() ? string(s.substr(eq + 1)) : "1"});
    names.push_back(key);
  }
  std::erase_if(defs, [](auto& d) { return d.first.empty(); });
  c->defines = std::move(defs);
  c->defines.shrink_to_fit();
  return c;
}

// ---------------------------------------------------------------- builder
namespace {
constexpr size_t kMaxText = 16 << 20;      // bytes of folders and defines kept of one project
constexpr size_t kMaxItems = 2 << 20;      // members of lists
constexpr size_t kMaxEntries = 400000;     // files
constexpr size_t kMaxPatterns = 4096;
}  // namespace

void Builder::Path(Draft& d, char kind, std::string_view dir, std::string_view raw) {
  if (raw.empty()) return;
  key_.assign(1, kind).append(dir).append(1, '\0').append(raw);
  if (memo_.text.size() > kMaxText * 2) return;
  bool fresh;
  const uint32_t m = memo_.Add(key_, &fresh);
  if (fresh) {
    const string p = AbsPath(dir, raw);
    memoTo_.push_back(p.empty() || t_.tokens.text.size() > kMaxText ? Table::kNone : t_.tokens.Add(kind + p));
  }
  if (memoTo_[m] != Table::kNone) d.inc.push_back(memoTo_[m]);
}
void Builder::Define(Draft& d, std::string_view def, bool undef) {
  if (def.empty() || def[0] == '=' || t_.tokens.text.size() > kMaxText || def.size() > 65536) return;
  key_.assign(1, undef ? 'U' : 'D').append(def);
  d.def.push_back(t_.tokens.Add(key_));
}
void Builder::Compiler(Draft& d, std::string_view text) {
  if (t_.tokens.text.size() > kMaxText) return;
  key_.assign(1, 'c').append(text);
  d.compiler = t_.tokens.Add(key_);
}

int StandardOf(std::string_view v, bool* cxx) {
  const size_t c = v.find('c');
  if (v.starts_with("gnu")) v.remove_prefix(3);
  else if (c == 0) v.remove_prefix(1);
  else if (v.starts_with("iso9899:")) v.remove_prefix(8), v = v.substr(v.size() > 2 ? v.size() - 2 : 0);
  else return 0;
  *cxx = v.starts_with("++");
  if (*cxx) v.remove_prefix(2);
  static const struct {
    const char* s;
    int cxx, c;
  } k[] = {{"98", 3, 0}, {"03", 3, 0}, {"0x", 11, 0}, {"11", 11, 11}, {"1x", 0, 11}, {"1y", 14, 0}, {"14", 14, 0}, {"1z", 17, 0},
           {"17", 17, 17}, {"18", 0, 17}, {"2a", 20, 0}, {"20", 20, 0}, {"2b", 23, 0}, {"23", 23, 23}, {"2x", 0, 23}, {"2c", 26, 0},
           {"26", 26, 0}, {"2y", 0, 26}, {"latest", 23, 23}, {"89", 0, 1}, {"90", 0, 1}, {"9x", 0, 9}, {"99", 0, 9}};
  for (auto& x : k)
    if (v == x.s || (v.size() > 2 && v.starts_with(x.s) && v[2] == 'p')) return *cxx ? x.cxx : x.c;  // (c++23preview)
  return 0;
}
void Builder::Std(Draft& d, std::string_view v) {
  bool cxx = false;
  if (const int n = StandardOf(v, &cxx)) (cxx ? d.stdCxx : d.stdC) = (uint8_t)n;
}

void Builder::Args(Draft& d, std::string_view dir, const std::vector<std::string_view>& a, size_t first, bool cl, int depth,
                   std::vector<Step>* steps) {
  for (size_t i = first; i < a.size(); i++) {
    if (steps) steps->push_back({(uint32_t)i, (uint32_t)d.inc.size(), (uint32_t)d.def.size(), d.stdC, d.stdCxx, (uint8_t)d.lang, d.nostdinc});
    std::string_view o = a[i];
    if (o.size() < 2) continue;
    if (o[0] == '@') {
      if (depth > 3 || rsp_.Size() > 4096) continue;
      const string p = AbsPath(dir, o.substr(1));
      if (p.empty()) continue;
      bool fresh;
      const uint32_t at = rsp_.Add(LowerKey(p), &fresh);
      if (fresh) {
        rspTo_.push_back(std::make_shared<Response>());
        string text;
        if (ReadText(Widen(p), text, nullptr)) SplitArgs(text, !cl && text.find(":\\") == text.npos, rspTo_[at]->text, rspTo_[at]->args);
      }
      const auto held = rspTo_[at];  // (more may be added below)
      Args(d, dir, held->args, 0, cl, depth + 1);
      continue;
    }
    if (o[0] != '-' && !(cl && o[0] == '/')) continue;
    o.remove_prefix(1);
    // `o` starts with `flag`: its value, joined or the next argument
    std::string_view v;
    auto value = [&](std::string_view flag) {
      if (!o.starts_with(flag)) return false;
      v = o.substr(flag.size());
      if (v.empty() && i + 1 < a.size()) v = a[++i];
      return true;
    };
    if (cl) {
      switch (o[0]) {
        case 'I':
          value("I"), Path(d, 'i', dir, v);
          break;
        case 'D': {
          value("D");
          const size_t eq = v.find_first_of("=#");
          if (eq != v.npos && v[eq] == '#') {  // cl takes # for =
            string s(v);
            s[eq] = '=';
            Define(d, s);
          } else {
            Define(d, v);
          }
          break;
        }
        case 'U': value("U"), Define(d, v, true); break;
        case 'F':
          if (value("FI")) Path(d, 'f', dir, v);
          break;
        case 'e':
          if (value("external:I")) Path(d, 's', dir, v);
          break;
        case 'i':
          if (value("imsvc") || value("isystem")) Path(d, 's', dir, v);
          else if (value("iquote")) Path(d, 'q', dir, v);
          break;
        case 's':
          if (o.starts_with("std:")) Std(d, o.substr(4));
          break;
        case 'T':
          if (o == "TC") d.lang = 1;
          else if (o == "TP") d.lang = 2;
          else if (o.starts_with("Tc")) value("Tc"), d.lang = 1;
          else if (o.starts_with("Tp")) value("Tp"), d.lang = 2;
          break;
        case 'X':
          if (o == "X") d.nostdinc = true;
          else if (o == "Xclang") i++;
          break;
        case 'c':
          if (o.starts_with("clang:") && o.size() > 7) Args(d, dir, {o.substr(6)}, 0, false, depth + 1);
          break;
        case 'l':
          if (o == "link") return;
          break;
      }
      continue;
    }
    switch (o[0]) {
      case 'I': value("I"), Path(d, 'i', dir, v); break;
      case 'D': value("D"), Define(d, v); break;
      case 'U': value("U"), Define(d, v, true); break;
      case 'i':
        if (o == "isysroot" || o == "include-pch" || o == "iprefix" || o == "ivfsoverlay" || o == "install_name") i++;
        else if (value("isystem")) Path(d, 's', dir, v);
        else if (value("iquote")) Path(d, 'q', dir, v);
        else if (value("idirafter")) Path(d, 'a', dir, v);
        else if (value("include") || value("imacros")) Path(d, 'f', dir, v);
        else if (value("imsvc")) Path(d, 's', dir, v);
        break;
      case 's':
        if (o.starts_with("std=")) Std(d, o.substr(4));
        break;
      case '-':
        if (o.starts_with("-std=")) Std(d, o.substr(5));
        else if (o == "-param") i++;
        break;
      case 'x':
        if (value("x")) d.lang = v == "c" || v == "c-header" ? 1 : v.starts_with("c++") ? 2 : d.lang;
        break;
      case 'n':
        if (o == "nostdinc") d.nostdinc = true;
        break;
      case 'o':
        if (o == "o") i++;
        break;
      case 'M':
        if (o == "MF" || o == "MT" || o == "MQ") i++;
        break;
      case 'X':
        if (o == "Xclang" || o == "Xpreprocessor" || o == "Xlinker" || o == "Xassembler") i++;
        break;
      case 'a':
      case 't':
        if (o == "arch" || o == "target") i++;
        break;
    }
  }
}

uint32_t Builder::List(const std::vector<uint32_t>& v) {
  const std::string_view bytes((const char*)v.data(), v.size() * 4);
  if (t_.items.size() + v.size() > kMaxItems) return lists_.Add({});  // (too much: without them)
  bool fresh;
  const uint32_t id = lists_.Add(bytes, &fresh);
  if (fresh) {
    t_.lists.push_back({(uint32_t)t_.items.size(), (uint32_t)v.size()});
    t_.items.insert(t_.items.end(), v.begin(), v.end());
  }
  return id;
}
uint32_t Builder::Commit(const Draft& d, bool c) {
  if (t_.lists.empty()) List({});
  Table::Recipe r;
  r.said = d.lang != 0;
  r.c = r.said ? d.lang == 1 : c;
  r.inc = List(d.inc), r.def = List(d.def), r.compiler = d.compiler;
  r.stdC = d.stdC, r.stdCxx = d.stdCxx, r.nostdinc = d.nostdinc;
  char key[17];
  memcpy(key, &r.inc, 4), memcpy(key + 4, &r.def, 4), memcpy(key + 8, &r.compiler, 4);
  key[12] = r.stdC, key[13] = r.stdCxx, key[14] = r.c, key[15] = r.said, key[16] = r.nostdinc;
  bool fresh;
  const uint32_t id = recipes_.Add({key, 17}, &fresh);
  if (fresh) t_.recipes.push_back(r);
  return id;
}

void Builder::File(std::string_view path, uint32_t recipe) {
  const size_t cut = path.find_last_of("/\\");
  if (cut == path.npos) return;
  if (path.find_first_of("*?") != path.npos) {
    if (t_.patterns.size() >= kMaxPatterns) return;
    Table::Pattern p{{}, LowerKey(path), path.find("**") != path.npos, Table::Pattern::Sources, recipe};
    p.folder = DirOf(std::string_view(p.glob).substr(0, p.glob.find_first_of("*?")));
    if (p.folder.empty()) return;
    p.deep = p.deep || DirOf(p.glob) != p.folder;
    t_.recipes[recipe].files += 8;
    t_.patterns.push_back(std::move(p));
    return;
  }
  if (t_.entries.size() >= kMaxEntries) return;
  // the folder: the same few again and again
  bool fresh;
  const uint32_t m = dirMemo_.Add(path.substr(0, cut), &fresh);
  if (fresh) dirTo_.push_back(dirs_.Add(LowerKey(cut == 2 ? path.substr(0, 3) : path.substr(0, cut))));
  const string name = LowerKey(path.substr(cut + 1));
  t_.recipes[recipe].files++;
  t_.entries.push_back({dirTo_[m], Hash32(StemOf(name)), Hash32(name), recipe});
}

void Builder::Seal() {
  std::vector<uint32_t> order(dirs_.Size()), to(dirs_.Size());
  for (uint32_t i = 0; i < order.size(); i++) order[i] = i;
  std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return dirs_.Get(a) < dirs_.Get(b); });
  for (uint32_t i = 0; i < order.size(); i++) to[order[i]] = i, t_.folders.Add(dirs_.Get(order[i]));
  for (auto& e : t_.entries) e.folder = to[e.folder];
  auto key = [](const Table::Entry& e) { return std::tuple(e.folder, e.stem, e.name); };
  std::stable_sort(t_.entries.begin(), t_.entries.end(), [&](auto& a, auto& b) { return key(a) < key(b); });  // (of two for a file the first counts)
  t_.entries.erase(std::unique(t_.entries.begin(), t_.entries.end(), [&](auto& a, auto& b) { return key(a) == key(b); }), t_.entries.end());
  t_.entries.shrink_to_fit(), t_.items.shrink_to_fit(), t_.lists.shrink_to_fit(), t_.recipes.shrink_to_fit(), t_.patterns.shrink_to_fit();
  t_.tokens.Seal(), t_.folders.Seal();
  std::sort(t_.headers.begin(), t_.headers.end());
  t_.headers.shrink_to_fit();
}

void SplitArgs(std::string_view s, bool posix, string& store, std::vector<std::string_view>& out, std::vector<uint32_t>* starts) {
  store.clear(), out.clear();
  if (starts) starts->clear();
  store.reserve(s.size() + 1);  // never grows: the views stay valid
  size_t i = 0;
  auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (true) {
    while (i < s.size() && blank(s[i])) i++;
    if (i >= s.size()) break;
    const size_t at = store.size();
    if (starts) starts->push_back((uint32_t)i);
    char quote = 0;
    while (i < s.size() && (quote || !blank(s[i]))) {
      size_t run = i;  // characters that mean themselves
      while (run < s.size() && (uint8_t)s[run] > ' ' && s[run] != '"' && s[run] != '\'' && s[run] != '\\') run++;
      if (run > i) {
        store.append(s.data() + i, run - i), i = run;
        continue;
      }
      const char c = s[i];
      if (posix) {
        if (c == '\\' && quote != '\'' && i + 1 < s.size()) {
          if (quote && s[i + 1] != '"' && s[i + 1] != '\\' && s[i + 1] != '$' && s[i + 1] != '`') store += c;
          store += s[i + 1], i += 2;
          continue;
        }
        if (quote ? c == quote : c == '"' || c == '\'') {
          quote = quote ? 0 : c, i++;
          continue;
        }
      } else if (c == '\\') {
        size_t n = 0;
        while (i < s.size() && s[i] == '\\') n++, i++;
        if (i < s.size() && s[i] == '"') {
          store.append(n / 2, '\\');
          if (n & 1) store += '"', i++;
        } else {
          store.append(n, '\\');
        }
        continue;
      } else if (c == '"') {
        if (quote && i + 1 < s.size() && s[i + 1] == '"') store += '"', i++;
        else quote = quote ? 0 : '"';
        i++;
        continue;
      }
      store += c, i++;
    }
    out.push_back(std::string_view(store).substr(at));
  }
}

// ---------------------------------------------------------------- compile_commands.json
namespace {
class JsonStream {  // reads the file piece by piece, as UTF-8
 public:
  explicit JsonStream(const wstring& path) {
    h_ = CreateFileW(SysPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                     FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    raw_.resize(kChunk);
    if (h_ == INVALID_HANDLE_VALUE) return;
    Fill();
    if (End()) return;
    if (z_ - p_ >= 2 && (uint8_t)p_[0] == 0xFF && (uint8_t)p_[1] == 0xFE) {
      utf16_ = true, held_.assign(p_ + 2, z_), p_ = z_;
      Convert();
    } else if (z_ - p_ >= 3 && !memcmp(p_, "\xEF\xBB\xBF", 3)) {
      p_ += 3;
    }
  }
  ~JsonStream() {
    if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
  }
  bool End() { return p_ == z_ && !Fill(); }
  int Peek() { return End() ? -1 : (uint8_t)*p_; }
  void Skip() { p_++; }
  int Blank() {  // skips white space and commas; the next character
    int c;
    while ((c = Peek()) >= 0 && (c <= ' ' || c == ',')) p_++;
    return c;
  }
  // At the opening quote. `out` may be null.
  void String(string* out) {
    if (out) out->clear();
    for (p_++; !End();) {
      const char* a = p_;
      while (p_ < z_ && *p_ != '"' && *p_ != '\\') p_++;
      if (out && out->size() < kMaxString) out->append(a, p_);
      if (p_ == z_) continue;
      if (*p_++ == '"') return;
      const int c = Peek();
      if (c < 0) return;
      p_++;
      if (c == 'u') {
        uint32_t v = Hex();
        if (v >= 0xD800 && v < 0xDC00 && Peek() == '\\') {
          p_++;
          if (Peek() == 'u') p_++, v = 0x10000 + ((v - 0xD800) << 10) + ((Hex() - 0xDC00) & 0x3FF);
        }
        if (out) Put(*out, v);
      } else if (out) {
        *out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : (char)c;
      }
    }
  }
  void Value() {  // skips one
    int depth = 0;
    do {
      const int c = Blank();
      if (c < 0) return;
      if (c == '"') {
        String(nullptr);
      } else if (c == '{' || c == '[') {
        depth++, p_++;
      } else if (c == '}' || c == ']') {
        if (!depth) return;
        depth--, p_++;
      } else if (c == ':') {
        p_++;
      } else {
        while (!End() && (uint8_t)*p_ > ' ' && !strchr(",:{}[]\"", *p_)) p_++;
      }
    } while (depth);
  }

 private:
  static constexpr size_t kChunk = 256 << 10, kMaxString = 8 << 20;
  uint32_t Hex() {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
      const int c = Peek();
      if (!(c >= '0' && c <= '9') && !((c | 32) >= 'a' && (c | 32) <= 'f')) break;
      v = v * 16 + (c <= '9' ? c - '0' : (c | 32) - 'a' + 10), p_++;
    }
    return v;
  }
  static void Put(string& o, uint32_t v) {
    if (v < 0x80) o += (char)v;
    else if (v < 0x800) o += (char)(0xC0 | v >> 6), o += (char)(0x80 | (v & 63));
    else if (v < 0x10000) o += (char)(0xE0 | v >> 12), o += (char)(0x80 | (v >> 6 & 63)), o += (char)(0x80 | (v & 63));
    else o += (char)(0xF0 | (v >> 18 & 7)), o += (char)(0x80 | (v >> 12 & 63)), o += (char)(0x80 | (v >> 6 & 63)), o += (char)(0x80 | (v & 63));
  }
  bool Fill() {
    if (h_ == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    if (!ReadFile(h_, raw_.data(), (DWORD)raw_.size(), &n, nullptr) || !n) return false;
    p_ = raw_.data(), z_ = p_ + n;
    if (utf16_) held_.append(p_, z_), Convert();
    return p_ != z_ || Fill();
  }
  void Convert() {
    size_t n = held_.size() / 2;
    wstring w(n, 0);
    memcpy(w.data(), held_.data(), n * 2);
    if (n && w.back() >= 0xD800 && w.back() < 0xDC00) w.pop_back(), n--;
    held_.erase(0, n * 2);
    text_ = Narrow(w);
    p_ = text_.data(), z_ = p_ + text_.size();
  }
  HANDLE h_;
  std::vector<char> raw_;
  string held_, text_;
  bool utf16_ = false;
  const char *p_ = nullptr, *z_ = nullptr;
};

string CompilerName(std::string_view path) {
  const size_t i = path.find_last_of("/\\");
  string n = LowerKey(i == path.npos ? path : path.substr(i + 1));
  if (n.ends_with(".exe")) n.resize(n.size() - 4);
  return n;
}
}  // namespace

std::shared_ptr<Table> ReadCompileCommands(const wstring& path) {
  auto t = std::make_shared<Table>();
  t->source = Config::Source::CompileCommands, t->from = path;
  t->files.push_back({path, StampOf(path)});
  if (!t->files[0].stamp) return nullptr;
  Builder b(*t);
  JsonStream in(path);
  const string base = Narrow(PathParent(path));
  string key, dir, file, command, store, absDir, lastDir, abs;
  std::vector<string> list, lastList;
  std::vector<std::string_view> args;
  Draft d;
  // Neighbours are built alike: what the command starts with is taken over from the one before.
  std::vector<Step> steps, tail;
  std::vector<uint32_t> starts, tailStarts;  // of the arguments in `command`
  string lastCommand, stepDir;
  size_t lastN = 0;
  bool cl = false, posix = false;
  while (in.Blank() >= 0 && in.Peek() != '[' && in.Peek() != '{') in.Skip();
  if (in.Peek() == '[') in.Skip();
  for (int c; (c = in.Blank()) >= 0;) {
    if (c != '{') {
      if (c == ']') break;
      in.Skip();
      continue;
    }
    in.Skip();
    dir.clear(), file.clear(), command.clear();
    size_t n = 0;  // arguments
    bool done = false;
    while ((c = in.Blank()) >= 0) {
      if (c == '}') {
        in.Skip(), done = true;
        break;
      }
      if (c != '"') {
        in.Skip();
        continue;
      }
      in.String(&key);
      if (in.Blank() == ':') in.Skip();
      c = in.Blank();
      string* to = key == "directory" ? &dir : key == "file" ? &file : key == "command" ? &command : nullptr;
      if (c == '"' && to) {
        in.String(to);
      } else if (c == '[' && key == "arguments") {
        in.Skip();
        while ((c = in.Blank()) >= 0 && c != ']') {
          if (c == '"') {
            if (n == list.size()) list.emplace_back();
            in.String(&list[n++]);
          } else {
            in.Skip();
          }
        }
        if (c == ']') in.Skip();
      } else {
        in.Value();
      }
    }
    if (!done || file.empty()) continue;
    if (dir != lastDir || absDir.empty()) absDir = dir.empty() ? base : AbsPath(base, dir), lastDir = dir;
    if (absDir.empty()) continue;  // of another machine
    // the last step whose arguments (all before it) are the same
    size_t keep = 0;
    const bool quoting = posix;
    if (!n) posix = (!dir.empty() && dir[0] == '/') || (command.find('\'') != command.npos && command.find(":\\") == command.npos);
    if (!steps.empty() && posix == quoting && absDir == stepDir && (n != 0) == (lastN != 0)) {
      size_t same = 0;  // arguments
      if (n) {
        while (same < n && same < lastN && list[same] == lastList[same]) same++;
      } else {
        const size_t common = std::mismatch(command.begin(), command.begin() + std::min(command.size(), lastCommand.size()), lastCommand.begin()).first - command.begin();
        same = std::upper_bound(starts.begin(), starts.end(), (uint32_t)common) - starts.begin();
        if (same) same--;  // (it begins the same, but may end differently)
      }
      while (keep < steps.size() && steps[keep].arg <= same) keep++;
    }
    if (keep) {
      const Step s = steps[keep - 1];
      steps.resize(keep - 1);
      d.inc.resize(s.inc), d.def.resize(s.def);
      d.stdC = s.stdC, d.stdCxx = s.stdCxx, d.lang = s.lang, d.nostdinc = s.nostdinc;
      if (n) {
        args.assign(list.begin(), list.begin() + n);
        b.Args(d, absDir, args, s.arg, cl, 0, &steps);
      } else {
        const uint32_t from = starts[s.arg];
        SplitArgs(std::string_view(command).substr(from), posix, store, args, &tailStarts);
        starts.resize(s.arg);
        for (uint32_t x : tailStarts) starts.push_back(from + x);
        tail.clear();
        b.Args(d, absDir, args, 0, cl, 0, &tail);
        for (auto& x : tail) x.arg += s.arg, steps.push_back(x);
      }
    } else {
      if (n) args.assign(list.begin(), list.begin() + n);
      else SplitArgs(command, posix, store, args, &starts);
      d.inc.clear(), d.def.clear(), steps.clear();
      d.compiler = Table::kNone, d.stdC = d.stdCxx = 0, d.lang = 0, d.nostdinc = false;
      size_t first = 0;
      cl = false;
      if (!args.empty()) {
        string name = CompilerName(args[0]);
        for (auto* w : {"ccache", "sccache", "distcc", "icecc", "buildcache", "clcache", "gomacc"})
          if (args.size() > 1 && name == w) {
            first = 1, name = CompilerName(args[1]);
            break;
          }
        cl = name == "cl" || name.starts_with("clang-cl") || name == "icl" || name == "icx-cl" ||
             std::find(args.begin(), args.end(), "--driver-mode=cl") != args.end();
        b.Compiler(d, args[first]);
        first++;
      }
      b.Args(d, absDir, args, first, cl, 0, &steps);
    }
    lastCommand.swap(command), lastList.swap(list), lastN = n, stepDir = absDir;
    const Kind k = KindOf(file);
    const uint32_t r = b.Commit(d, k == Kind::C);
    bool full = file.size() > 2 && file[1] == ':' && file[2] == '\\';  // and nothing to resolve
    for (size_t i = 3; full && i < file.size(); i++) full = file[i] != '/' && !(file[i - 1] == '\\' && (file[i] == '\\' || file[i] == '.'));
    if (full) {
      b.File(file, r);
    } else {
      abs = AbsPath(absDir, file);
      if (!abs.empty()) b.File(abs, r);
    }
  }
  b.Seal();
  return t->entries.empty() ? nullptr : t;
}

}  // namespace lang::cpp::proj
