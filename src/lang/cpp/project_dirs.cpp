// Finding the file an #include names, from memory: the names in every folder looked into are kept.
//
// A folder is listed once and answers from then on. A question that comes more than kFresh after the last look at the
// folder first compares its time stamp (one call; NTFS changes it when a name is added, removed or changed) and lists
// it again only when that differs: a new header is seen after at most three seconds, and a question that walks
// thousands of includes looks at each folder once. The compiler's and SDK's folders are trusted for longer.
#pragma optimize("s", on)
#include "project_table.h"

#include <shared_mutex>

namespace lang::cpp {
namespace proj {
namespace {
constexpr uint64_t kFresh = 3000, kFreshSystem = 20000, kFreshNetwork = 30000;  // ms
constexpr size_t kMaxFolders = 8192, kMaxBytes = 12 << 20;  // more than that: all are dropped, the ones in use come back
constexpr size_t kMaxNames = 60000;                         // in one folder; above that it is asked for each name

bool Slash(char c) { return c == '/' || c == '\\'; }
char Low(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

uint32_t NameHash(std::string_view s) {
  uint64_t h = 0xCBF29CE484222325ull;
  for (char c : s) {
    if (c & 0x80) {  // (rare: letters outside ASCII are compared in lower case)
      const string l = LowerKey(s);
      h = 1;
      for (char d : l) h = (h ^ (uint8_t)Low(d)) * 0x100000001B3ull;
      break;
    }
    h = (h ^ (uint8_t)Low(c)) * 0x100000001B3ull;
  }
  return (uint32_t)(h ^ h >> 32);
}
bool SameName(std::string_view a, std::string_view b) {
  if (a.size() == b.size()) {
    size_t i = 0;
    while (i < a.size() && !(a[i] & 0x80) && Low(a[i]) == Low(b[i])) i++;
    if (i == a.size()) return true;
    if (!(a[i] & 0x80)) return false;
  }
  return IEq(Widen(a), Widen(b));
}

struct WideHash {
  using is_transparent = void;
  size_t operator()(std::wstring_view s) const {
    uint64_t h = s.size() * 0x9E3779B97F4A7C15ull;
    const char* p = (const char*)s.data();
    size_t n = s.size() * 2;
    for (; n >= 8; n -= 8, p += 8) {
      uint64_t v;
      memcpy(&v, p, 8);
      h = (h ^ v) * 0xFF51AFD7ED558CCDull;
      h ^= h >> 32;
    }
    uint64_t v = 0;
    if (n) memcpy(&v, p, n);
    h = (h ^ v) * 0xC4CEB9FE1A85EC53ull;
    return (size_t)(h ^ h >> 29);
  }
};

struct Folder {
  uint64_t stamp = 0;                // 0: there is none
  uint64_t fresh = kFresh;
  std::atomic<uint64_t> checked{0};  // when it was last looked at
  bool big = false;
  struct Name {
    uint32_t hash, at;  // at: offset in `text`, the top bit: a folder
  };
  std::vector<Name> names;  // by hash
  string text;              // each ends with '\0'; as they are on disk

  const Name* Find(std::string_view n, uint32_t hash, bool folder) const {
    // hashes are spread evenly: start where it should be
    size_t a = 0, z = names.size();
    if (!z) return nullptr;
    const size_t guess = (size_t)((uint64_t)hash * z >> 32), step = 24;
    if (guess > step && names[guess - step].hash < hash) a = guess - step;
    if (guess + step < z && names[guess + step].hash > hash) z = guess + step;
    auto it = std::lower_bound(names.begin() + a, names.begin() + z, hash, [](const Name& x, uint32_t v) { return x.hash < v; });
    for (; it != names.end() && it->hash == hash; ++it)
      if ((it->at >> 31 != 0) == folder && SameName(n, Text(*it))) return &*it;
    return nullptr;
  }
  std::string_view Text(const Name& n) const { return text.c_str() + (n.at & 0x7FFFFFFF); }
  size_t Bytes() const { return sizeof *this + names.capacity() * sizeof(Name) + text.capacity(); }
};

std::shared_mutex g_mu;
std::unordered_map<wstring, std::shared_ptr<Folder>, WideHash, std::equal_to<>> g_folders;
size_t g_bytes = 0;

std::shared_ptr<Folder> List(const wstring& dir, uint64_t fresh) {
  auto f = std::make_shared<Folder>();
  f->stamp = StampOf(dir);
  f->fresh = IsNetworkPath(dir) ? kFreshNetwork : fresh;
  if (f->stamp) {
    string text;
    std::vector<Folder::Name> names;
    ListDir(dir, [&](const WIN32_FIND_DATAW& d) {
      if (names.size() >= kMaxNames) return !(f->big = true);
      const string n = Narrow(d.cFileName);
      names.push_back({NameHash(n), (uint32_t)text.size() | (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? 0x80000000u : 0)});
      text.append(n).append(1, '\0');
      return true;
    });
    if (!f->big) {
      std::sort(names.begin(), names.end(), [](auto& a, auto& b) { return a.hash < b.hash; });
      f->names = {names.begin(), names.end()};
      f->text = string(text.data(), text.size());
    }
  }
  f->checked = NowMs();
  return f;
}

// The folder as it is now. `lock` (shared) is held again on return; what was found before is not valid any more.
std::shared_ptr<Folder> Look(std::shared_lock<std::shared_mutex>& lock, const wstring& dir, uint64_t fresh) {
  std::shared_ptr<Folder> old;
  if (auto it = g_folders.find(dir); it != g_folders.end()) old = it->second;
  lock.unlock();
  std::shared_ptr<Folder> f;
  if (old && StampOf(dir) == old->stamp) f = old, f->checked = NowMs();
  else f = List(dir, fresh);
  if (f != old) {
    std::unique_lock w(g_mu);
    if (g_folders.size() >= kMaxFolders || g_bytes > kMaxBytes) g_folders.clear(), g_bytes = 0;
    auto& slot = g_folders[dir];
    if (slot) g_bytes -= std::min(g_bytes, slot->Bytes());
    else g_bytes += dir.size() * 2 + 80;
    slot = f, g_bytes += f->Bytes();
  }
  lock.lock();
  return f;
}

struct Finder {
  std::shared_lock<std::shared_mutex> lock{g_mu};
  uint64_t now = NowMs();
  std::shared_ptr<Folder> held;  // (another thread may have dropped it from the map already)
  wstring path;                  // a folder put together from parts

  const Folder* At(std::wstring_view dir, uint64_t fresh) {
    if (auto it = g_folders.find(dir); it != g_folders.end() && now - it->second->checked.load(std::memory_order_relaxed) < it->second->fresh)
      return it->second.get();
    held = Look(lock, wstring(dir), fresh);
    return held.get();
  }
  static void Join(wstring& to, std::string_view name) {
    if (to.empty() || to.back() != L'\\') to += L'\\';
    bool ascii = true;
    for (char c : name) ascii = ascii && !(c & 0x80);
    if (ascii) to.append(name.begin(), name.end());
    else to += Widen(name);
  }

  // `rest`: "sys/types.h" without "." and ".."; `hash`: of its first part
  bool In(std::wstring_view dir, std::string_view rest, uint32_t hash, uint64_t fresh, wstring& out) {
    bool own = false;
    while (true) {
      size_t cut = 0;
      while (cut < rest.size() && !Slash(rest[cut])) cut++;
      const bool last = cut == rest.size();
      const std::string_view part = rest.substr(0, cut);
      const Folder* f = At(own ? std::wstring_view(path) : dir, fresh);
      if (!f->stamp) return false;
      string name;
      if (f->big) {
        wstring p(own ? std::wstring_view(path) : dir);
        Join(p, part);
        const DWORD a = GetFileAttributesW(SysPath(p).c_str());
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) != last) return false;
        name = part;
      } else {
        const Folder::Name* n = f->Find(part, hash, !last);
        if (!n) return false;
        name = f->Text(*n);
      }
      if (!own) path = dir, own = true;
      Join(path, name);
      if (last) return out = path, true;
      while (cut < rest.size() && Slash(rest[cut])) cut++;
      rest.remove_prefix(cut);
      hash = NameHash(rest.substr(0, rest.find_first_of("/\\")));
    }
  }
};
}  // namespace

bool HasFile(const wstring& dir, std::string_view name) {
  Finder f;
  wstring out;
  return f.In(dir, name, NameHash(name.substr(0, name.find_first_of("/\\"))), kFresh, out);
}
void DropDirNames() {
  std::unique_lock l(g_mu);
  decltype(g_folders)().swap(g_folders);
  g_bytes = 0;
}
}  // namespace proj

wstring FindInclude(const Config& cfg, const wstring& fromFile, std::string_view name, bool angled) {
  using namespace proj;
  while (!name.empty() && (uint8_t)name.front() <= ' ') name.remove_prefix(1);
  while (!name.empty() && ((uint8_t)name.back() <= ' ' || Slash(name.back()))) name.remove_suffix(1);
  if (name.empty() || name.size() > 4096 || name.find('\0') != name.npos) return {};
  Finder f;
  wstring out;
  if (Slash(name[0]) || (name.size() > 2 && name[1] == ':')) {  // absolute
    const string p = AbsPath(Narrow(fromFile.substr(0, 2)), name);
    if (p.empty() || p.size() < 4) return {};
    const std::string_view n = NameOf(p);
    f.In(Widen(DirOf(p)), n, NameHash(n), kFresh, out);
    return out;
  }
  while (name.size() > 2 && name[0] == '.' && Slash(name[1]))
    for (name.remove_prefix(2); !name.empty() && Slash(name[0]);) name.remove_prefix(1);
  bool dots = false;  // a part that is "." or ".."
  for (size_t i = 0; i < name.size() && !dots; i++)
    dots = name[i] == '.' && (!i || Slash(name[i - 1])) &&
           (i + 1 >= name.size() || Slash(name[i + 1]) || (name[i + 1] == '.' && (i + 2 >= name.size() || Slash(name[i + 2]))));
  const uint32_t hash = dots ? 0 : NameHash(name.substr(0, name.find_first_of("/\\")));
  auto in = [&](std::wstring_view dir, uint64_t fresh) {
    if (dir.empty()) return false;
    if (!dots) return f.In(dir, name, hash, fresh, out);
    const string p = AbsPath(Narrow(dir), name);
    if (p.size() < 4) return false;
    const std::string_view n = NameOf(p);
    return f.In(Widen(DirOf(p)), n, NameHash(n), fresh, out);
  };
  if (!angled) {
    const size_t cut = fromFile.find_last_of(L"\\/");
    if (cut != wstring::npos && in(std::wstring_view(fromFile).substr(0, cut == 2 ? 3 : cut), kFresh)) return out;
    for (auto& d : cfg.quoteDirs)
      if (in(d, kFresh)) return out;
  }
  for (auto& d : cfg.dirs)
    if (in(d, kFresh)) return out;
  for (auto& d : cfg.systemDirs)
    if (in(d, kFreshSystem)) return out;
  return {};
}

}  // namespace lang::cpp
