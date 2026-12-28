// C / C++ resolver: tables over Units, and what is kept between questions (see sema.cpp for how it all hangs together).
//
// A file is known in two ways. Its Table says which names it declares outside of classes, as hashes, what it includes
// and which parts of it #if takes away: some bytes for each name, so that a program's whole windows.h and standard
// library (hundreds of files, a hundred thousand names) can be held and asked. Only when a name is in a Table is the
// file's Unit made, with an Info beside it; of those only the last few are kept.
#pragma once
#include "../workspace.h"
#include "project.h"

namespace lang::cpp {

// A namespace is known by the hash of its path, "" for the global one. Inline and unnamed namespaces are left out of it:
// what they hold is found in the one around them.
constexpr uint32_t kGlobal = 2166136261u;
inline uint32_t HashOn(uint32_t h, std::string_view s) {
  for (unsigned char c : s) h = (h ^ c) * 16777619u;
  return h;
}
inline uint32_t Inside(uint32_t space, std::string_view name) { return HashOn(HashOn(space, "::"), name); }
inline uint32_t MacroHash(std::string_view name) { return HashOn(HashOn(kGlobal, "#"), name); }

struct Table {
  wstring path;
  bool own = false;                // a file of the workspace's folder
  std::vector<uint32_t> names;     // sorted: Inside(space, name) of what is declared there, MacroHash of macros
  std::vector<uint32_t> spaces;    // sorted: the namespaces that are opened
  std::vector<uint32_t> includes;  // ids of paths (Store::Path), in text order; forced ones and those #if removes left out
  // using namespace, outside of functions: where, and "name as written|A::B", the namespaces around it.
  std::vector<std::pair<uint32_t, string>> usings;
  std::vector<Span> off;           // what #if takes away for certain, in text order

  bool Has(uint32_t name) const { return std::binary_search(names.begin(), names.end(), name); }
  bool Opens(uint32_t space) const { return std::binary_search(spaces.begin(), spaces.end(), space); }
  bool Off(uint32_t pos) const {
    auto it = std::upper_bound(off.begin(), off.end(), pos, [](uint32_t p, const Span& s) { return p < s.pos; });
    return it != off.begin() && (it - 1)->has(pos);
  }
  size_t Bytes() const {
    return sizeof(Table) + path.capacity() * 2 + (names.capacity() + spaces.capacity() + includes.capacity()) * 4 + usings.capacity() * 48 +
           off.capacity() * sizeof(Span);
  }
};

// Beside a Unit: its declarations by scope and name.
struct Info {
  static constexpr uint32_t kFile = 0xFFFFFFFE;  // the scope of the file level
  std::shared_ptr<const Unit> u;
  std::shared_ptr<const string> text;  // with bodies
  struct Entry {
    uint32_t scope;
    Atom name;
    DeclId d;
  };
  // By (scope, name, d). What belongs to the scope around an unscoped enum or a struct without a name is there under both.
  std::vector<Entry> named;
  std::vector<uint32_t> kidAt, kids;  // children of d: kids[kidAt[d] .. kidAt[d + 1]); the last one is the file level
  std::vector<DeclId> locals;         // what has a `visible`, and template parameters, by (name, d)
  std::vector<std::pair<uint32_t, DeclId>> spaces;   // namespaces with their paths' hashes; the file level is (kGlobal, kFile)
  std::vector<std::pair<uint32_t, DeclId>> implied;  // the same for A of "void A::f() { }"
  std::vector<uint32_t> slots;                       // atoms by hash
  std::vector<DeclId> byPos;                         // declarations in text order
  // bodies
  enum Role : uint32_t { None = 0, Child = 1u << 30, Init = 2u << 30, Return = 3u << 30, Mask = 3u << 30 };
  std::vector<uint32_t> owner;  // per expression: what it is a part of, Role | id
  std::vector<uint32_t> typeOwner;  // per type: the expression it is written in, 0: none

  Info(std::shared_ptr<const Unit> unit, std::shared_ptr<const string> text);
  Atom Find(std::string_view name) const;  // 0: the file does not have it
  struct Range {
    const uint32_t *b, *e;
    const uint32_t* begin() const { return b; }
    const uint32_t* end() const { return e; }
    size_t size() const { return (size_t)(e - b); }
  };
  Range Kids(uint32_t d) const {
    const size_t i = d >= u->decls.size() ? u->decls.size() : d;
    return {kids.data() + kidAt[i], kids.data() + kidAt[i + 1]};
  }
  std::pair<const Entry*, const Entry*> Named(uint32_t scope, Atom name) const;
  std::pair<const DeclId*, const DeclId*> Locals(Atom name) const;
  uint32_t PathOf(DeclId scope) const;  // the hash of the namespace (or class) that a declaration is or stands in
  string PathText(DeclId scope) const;  // that path itself
  DeclId ScopeAt(uint32_t pos) const;   // the innermost type, function or namespace whose span has the place; kNone
  size_t Bytes() const;
};

// Where a member of an unnamed struct, an enumerator, ... is found: the scope around it.
uint32_t ScopeOf(const Unit& u, DeclId d);
bool IsClassKind(DeclKind k);

// What is known of a macro without looking: the build's own and the compiler's.
struct Defs {
  std::unordered_map<string, string> known;
  std::unordered_set<string> never;  // certain not to be defined
  explicit Defs(const Config& cfg);
};
// What #if takes away for certain. false: the directives do not fit together (out is empty then).
bool Conditions(std::string_view text, const Defs& defs, std::vector<Span>& out);

// A part of a text; nothing when the text is shorter than it was (a header can change on the disk at any time).
inline std::string_view Cut(std::string_view t, size_t pos, size_t n = std::string_view::npos) { return pos >= t.size() ? std::string_view() : t.substr(pos, n); }

class Store {
 public:
  // The files as one configuration sees them.
  struct Set {
    std::shared_ptr<const Config> cfg;
    Defs defs;
    struct Item {
      std::shared_ptr<const Table> t;
      uint64_t stamp = 0, checked = 0;   // library files: time and size, and when they were looked at
      std::weak_ptr<const Unit> of;      // the workspace's: what it was made from
    };
    std::unordered_map<uint32_t, Item> tables, homes;  // homes: of the files asked about, made from Units with bodies
    std::unordered_map<uint32_t, std::pair<uint32_t, uint64_t>> through;  // header -> a source that includes it, and when
    size_t bytes = 0;
    uint64_t used = 0;
    explicit Set(std::shared_ptr<const Config> c) : cfg(std::move(c)), defs(*cfg) {}
  };

  static std::shared_ptr<Store> Get();  // the present one; Drop puts an empty one in its place
  static void Drop();

  std::shared_ptr<Set> SetFor(const wstring& root, const wstring& file);
  uint32_t PathId(const wstring& path);
  wstring Path(uint32_t id);
  // null: can not be read, or cancelled.
  std::shared_ptr<const Table> TableOf(const Workspace& ws, Set& set, uint32_t path, const std::atomic<bool>* cancel);
  // Makes the tables of files and of all they include, on a few threads: the first question about windows.h and the
  // standard library is some hundred files.
  void Warm(const Workspace& ws, Set& set, std::vector<uint32_t> paths, const std::atomic<bool>* cancel);
  std::shared_ptr<const Info> InfoOf(const Workspace& ws, uint32_t path, const std::atomic<bool>* cancel);
  std::shared_ptr<const Info> BodyOf(const Workspace& ws, uint32_t path, const std::atomic<bool>* cancel);
  std::shared_ptr<const Table> HomeTable(Set& set, uint32_t path, const wstring& name, const std::shared_ptr<const Info>& body);
  // A source file of the workspace that includes the header `path`; kNone.
  uint32_t SourceOf(const Workspace& ws, Set& set, uint32_t path, const Info& header, const std::atomic<bool>* cancel);
  std::shared_ptr<const string> TextFor(const Workspace& ws, uint32_t path);
  std::shared_ptr<const Table> TableFrom(const Unit& u, std::string_view text, Set& set, const wstring& path, bool own);
  string Report();

 private:
  template <class V>
  struct Lru {
    struct Item {
      uint32_t key;
      std::shared_ptr<const V> v;
      size_t bytes;
      uint64_t stamp = 0, checked = 0;
    };
    std::list<Item> items;
    std::unordered_map<uint32_t, typename std::list<Item>::iterator> by;
    size_t bytes = 0;
    Item* Get(uint32_t k) {
      auto it = by.find(k);
      if (it == by.end()) return nullptr;
      items.splice(items.begin(), items, it->second);
      return &items.front();
    }
    Item* Put(uint32_t k, std::shared_ptr<const V> v, size_t size, size_t limit) {
      if (auto it = by.find(k); it != by.end()) bytes -= it->second->bytes, items.erase(it->second), by.erase(it);
      items.push_front({k, std::move(v), size});
      by[k] = items.begin(), bytes += size;
      while (bytes > limit && items.size() > 1) bytes -= items.back().bytes, by.erase(items.back().key), items.pop_back();
      return &items.front();
    }
  };

public:
  static void GiveBack();

private:
  std::mutex mu_;
  std::deque<wstring> paths_;
  std::unordered_map<wstring, uint32_t> ids_;  // by lower-case path
  std::vector<std::shared_ptr<Set>> sets_;
  Lru<Info> infos_, bodies_;
  Lru<string> texts_;  // of library files
  uint64_t tick_ = 0;
  void Churn(size_t bytes);
  size_t churn_ = 0;  // put into the caches since memory was given back
};

}  // namespace lang::cpp
