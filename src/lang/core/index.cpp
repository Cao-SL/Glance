// Snapshots: the queries over the segments of a Store and the overlays (see index.h).
#include "index.h"

#include "../../languages.h"
#include "../../symbols.h"
#include "snapshot.h"

#include <iterator>

namespace lang::core {
std::atomic<bool> g_damageSeen{false};
void (*g_onDamage)() = nullptr;
void ReportDamage() {
  if (!g_damageSeen.exchange(true) && g_onDamage) RunOnUI(g_onDamage);
}
}

namespace lang::index {
using namespace core;
namespace {
struct Overlay {
  FileUnit f;
  string rel;                     // relative to the root when under it (then it hides the stored file), else absolute
  std::vector<DeclId> byName;     // the findable declarations by CompareNames, then position
  std::vector<std::string_view> idents;  // sorted
};
using Overlays = std::vector<std::shared_ptr<const Overlay>>;

struct Seg {
  std::shared_ptr<const Segment> s;
  std::shared_ptr<const std::vector<uint8_t>> dead;
  bool anyDead = false;
  size_t files = 0;
  uint64_t decls = 0;
  bool Live(uint32_t f) const { return !anyDead || f / 8 >= dead->size() || !((*dead)[f / 8] >> (f % 8) & 1); }
};

// Paths in the order of the file list: the separator sorts as '/'.
int ComparePaths(std::string_view a, std::string_view b) {
  size_t n = std::min(a.size(), b.size());
  for (size_t i = 0; i < n; i++)
    if (a[i] != b[i]) {
      unsigned char x = a[i] == '\\' ? '/' : a[i], y = b[i] == '\\' ? '/' : b[i];
      return x < y ? -1 : 1;
    }
  return a.size() == b.size() ? 0 : a.size() < b.size() ? -1 : 1;
}

bool StartsWithNoCase(std::string_view s, std::string_view p) {
  if (s.size() < p.size()) return false;
  auto fold = [](char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; };
  for (size_t i = 0; i < p.size(); i++)
    if (s[i] != p[i] && fold(s[i]) != fold(p[i])) return false;
  return true;
}

bool FindIn(const Segment& s, const wstring& rel, uint64_t hash, const std::function<bool(uint32_t)>& live, uint32_t& out) {
  bool found = false;
  s.FindPath(hash, [&](uint32_t f) {
    if (!found && live(f) && IEq(Widen(s.Path(f)), rel)) out = f, found = true;
  });
  return found;
}

int Rank(sym::Kind k) {
  return sym::IsTypeKind(k) ? 4 : (k == sym::Kind::Function || k == sym::Kind::Method) ? 3
                              : (k == sym::Kind::Macro || k == sym::Kind::Constant) ? 2 : 1;
}

class Snap final : public Snapshot {
 public:
  wstring root;
  std::vector<Seg> segs;
  Overlays over;

  // Runs `fn` on a segment; one that turns out damaged is left out, and the indexer told.
  template <class F>
  static void Guard(const Seg& s, F fn) {
    if (s.s->damaged) return;
    try {
      fn();
    } catch (const Damaged&) {
      s.s->damaged = true;
      ReportDamage();
    }
  }

  const wstring& Root() const override { return root; }
  size_t FileCount() const override {
    size_t n = over.size();
    for (auto& s : segs) n += s.files;
    return n;
  }
  uint64_t DeclCount() const override {
    uint64_t n = 0;
    for (auto& s : segs) n += s.decls;
    for (auto& o : over) n += o->byName.size();
    return n;
  }

  static DeclHit FromPosting(const Segment& s, uint32_t seg, std::string_view name, const Posting& p) {
    DeclHit h;
    h.file = {seg, p.file};
    h.decl = p.decl;
    h.name = name;
    if (p.container != kNone) s.Name(p.container, h.container);
    h.kind = p.kind;
    h.flags = p.flags;
    h.pos = p.pos;
    h.at = p.at;
    return h;
  }
  static DeclHit FromUnit(const FileUnit& f, FileRef file, DeclId id) {
    const Unit& u = *f.unit;
    const Decl& d = u.decls[id];
    DeclHit h;
    h.file = file;
    h.decl = id;
    h.name = u.atoms[d.name];
    h.container = u.atoms[ContainerOf(u, id)];
    h.kind = d.kind;
    h.flags = d.flags;
    h.pos = d.nameSpan.pos;
    h.at = f.at[id];
    return h;
  }
  std::string_view RelOf(FileRef f) const {
    return f.seg == FileRef::kOverlay ? std::string_view(over[f.file]->rel) : segs[f.seg].s->Path(f.file);
  }
  // The findable declarations of an overlay called `name`.
  static std::pair<size_t, size_t> OverlayRange(const Overlay& o, std::string_view name) {
    const Unit& u = *o.f.unit;
    auto lo = std::lower_bound(o.byName.begin(), o.byName.end(), name,
                               [&](DeclId d, std::string_view n) { return CompareNames(u.atoms[u.decls[d].name], n) < 0; });
    auto hi = lo;
    while (hi != o.byName.end() && u.atoms[u.decls[*hi].name] == name) ++hi;
    return {lo - o.byName.begin(), hi - o.byName.begin()};
  }

  std::vector<DeclHit> Exact(std::string_view name, int group, size_t limit) const override {
    std::vector<DeclHit> out;
    if (name.empty()) return out;
    for (uint32_t i = 0; i < over.size(); i++) {
      if (group >= 0 && over[i]->f.group != group) continue;
      auto [a, b] = OverlayRange(*over[i], name);
      for (; a < b && out.size() < limit; a++) out.push_back(FromUnit(over[i]->f, {FileRef::kOverlay, i}, over[i]->byName[a]));
    }
    for (uint32_t i = 0; i < segs.size(); i++)
      Guard(segs[i], [&] {
        const Segment& s = *segs[i].s;
        const uint32_t id = s.FindName(name);
        if (id >= s.Declared()) return;
        uint32_t prev = 0;
        for (In in = s.Decls(id); in.more() && out.size() < limit;) {
          Posting p = ReadPosting(in, prev);
          if (!segs[i].Live(p.file) || (group >= 0 && s.File(p.file).group != group)) continue;
          out.push_back(FromPosting(s, i, name, p));
        }
      });
    if (out.size() > 1) SortByPlace(out);
    return out;
  }

  void SortByPlace(std::vector<DeclHit>& v) const {
    try {
      std::vector<std::pair<std::string_view, uint32_t>> key(v.size());
      for (uint32_t i = 0; i < v.size(); i++) key[i] = {RelOf(v[i].file), i};
      std::sort(key.begin(), key.end(), [&](auto& a, auto& b) {
        if (v[a.second].file != v[b.second].file)
          if (int c = ComparePaths(a.first, b.first)) return c < 0;
        if (v[a.second].pos != v[b.second].pos) return v[a.second].pos < v[b.second].pos;
        return v[a.second].decl < v[b.second].decl;
      });
      std::vector<DeclHit> sorted;
      sorted.reserve(v.size());
      for (auto& k : key) sorted.push_back(std::move(v[k.second]));
      v = std::move(sorted);
    } catch (const Damaged&) {
      ReportDamage();
    }
  }

  std::optional<sym::Kind> KnownKind(std::string_view name, int group) const override {
    int best = 0;
    sym::Kind kind{};
    auto take = [&](DeclKind k, uint32_t flags) {
      sym::Kind s = SymKind(k, flags);
      if (int r = Rank(s); r > best) best = r, kind = s;
    };
    for (auto& o : over) {
      if (group >= 0 && o->f.group != group) continue;
      auto [a, b] = OverlayRange(*o, name);
      for (; a < b; a++) take(o->f.unit->decls[o->byName[a]].kind, o->f.unit->decls[o->byName[a]].flags);
    }
    for (auto& g : segs)
      Guard(g, [&] {
        const uint32_t id = g.s->FindName(name);
        if (id >= g.s->Declared()) return;
        uint32_t prev = 0;
        for (In in = g.s->Decls(id); in.more() && best < 4;) {
          Posting p = ReadPosting(in, prev);
          if (g.Live(p.file) && (group < 0 || g.s->File(p.file).group == group)) take(p.kind, p.flags);
        }
      });
    return best ? std::optional(kind) : std::nullopt;
  }

  // What the live files of a segment declare a name as.
  static uint8_t LiveKinds(const Seg& g, uint32_t id) {
    if (!g.anyDead) return g.s->KindsOf(id);
    uint8_t k = 0;
    uint32_t prev = 0;
    for (In in = g.s->Decls(id); in.more();) {
      Posting p = ReadPosting(in, prev);
      if (g.Live(p.file)) k |= KindBit(p.kind, p.flags);
    }
    return k;
  }

  std::vector<NameHit> Prefix(std::string_view prefix, size_t limit) const override {
    std::vector<NameHit> all;
    if (!limit) return all;
    auto exact = [&](std::string_view s) { return s.compare(0, prefix.size(), prefix) == 0; };
    auto better = [&](std::string_view a, std::string_view b) {
      bool ea = exact(a), eb = exact(b);
      if (ea != eb) return ea;
      if (a.size() != b.size()) return a.size() < b.size();
      return a < b;
    };
    auto cmp = [&](const NameHit& a, const NameHit& b) { return better(a.name, b.name); };
    std::vector<NameHit> heap;  // the best of one segment, the worst on top
    auto offer = [&](std::string_view n, auto kinds) {
      if (heap.size() >= limit && !better(n, heap.front().name)) return;
      uint8_t k = kinds();
      if (!k) return;
      if (heap.size() >= limit) std::pop_heap(heap.begin(), heap.end(), cmp), heap.pop_back();
      heap.push_back({string(n), k});
      std::push_heap(heap.begin(), heap.end(), cmp);
    };
    auto done = [&] {
      std::move(heap.begin(), heap.end(), std::back_inserter(all));
      heap.clear();
    };
    for (auto& g : segs) {
      Guard(g, [&] {
        g.s->EachName(g.s->LowerBound(prefix), g.s->Declared(), [&](uint32_t id, std::string_view n) {
          if (!StartsWithNoCase(n, prefix)) return false;
          offer(n, [&] { return LiveKinds(g, id); });
          return true;
        });
      });
      done();
    }
    for (auto& o : over) {
      const Unit& u = *o->f.unit;
      for (size_t i = 0; i < o->byName.size();) {
        const string& n = u.atoms[u.decls[o->byName[i]].name];
        uint8_t k = 0;
        for (; i < o->byName.size() && u.atoms[u.decls[o->byName[i]].name] == n; i++)
          k |= KindBit(u.decls[o->byName[i]].kind, u.decls[o->byName[i]].flags);
        if (StartsWithNoCase(n, prefix)) offer(n, [&] { return k; });
      }
      done();
    }
    std::sort(all.begin(), all.end(), cmp);
    size_t w = 0;
    for (size_t i = 0; i < all.size(); i++) {
      if (w && all[w - 1].name == all[i].name) {
        all[w - 1].kinds |= all[i].kinds;
        continue;
      }
      if (w == limit) break;
      if (w != i) all[w] = std::move(all[i]);
      w++;
    }
    all.resize(w);
    return all;
  }

  std::vector<DeclHit> Fuzzy(std::wstring_view pattern, size_t limit, bool variables, const std::atomic<bool>* cancel) const override {
    struct Cand {
      int score;
      string name;
      std::string_view path;
      FileRef file;
      Posting p;
    };
    // (names first: a name with many places is compared with itself often)
    auto better = [](const Cand& a, const Cand& b) {
      if (a.score != b.score) return a.score > b.score;
      if (a.name.size() != b.name.size()) return a.name.size() < b.name.size();
      if (int c = a.name.compare(b.name)) return c < 0;
      if (a.file != b.file)
        if (int c = ComparePaths(a.path, b.path)) return c < 0;
      return a.p.pos < b.p.pos;
    };
    std::vector<Cand> heap;
    const FuzzyPattern pat(pattern);
    uint32_t mask = 0;
    for (wchar_t c : pattern)
      if (c < 128 && c != L' ') {
        char x = (char)c;
        mask |= NameMask({&x, 1});
      }
    wstring wide;
    auto score = [&](std::string_view n) {
      wide.resize(n.size());
      for (size_t i = 0; i < n.size(); i++) {
        if ((unsigned char)n[i] >= 0x80) {
          wide = Widen(n);
          break;
        }
        wide[i] = (wchar_t)n[i];
      }
      return pat.Score(wide);
    };
    auto bonus = [](uint8_t kinds) { return kinds & N_Type ? 2 : kinds & N_Function ? 1 : 0; };
    auto full = [&](int s, std::string_view n) {  // nothing with this score and name can get in
      if (heap.size() < limit) return false;
      const Cand& w = heap.front();
      return s < w.score || (s == w.score && (n.size() > w.name.size() || (n.size() == w.name.size() && n > w.name)));
    };
    auto offer = [&](Cand&& c) {
      if (heap.size() >= limit) {
        if (!better(c, heap.front())) return;
        std::pop_heap(heap.begin(), heap.end(), better);
        heap.pop_back();
      }
      heap.push_back(std::move(c));
      std::push_heap(heap.begin(), heap.end(), better);
    };
    if (!limit) return {};
    for (uint32_t i = 0; i < over.size(); i++) {
      const Overlay& o = *over[i];
      const Unit& u = *o.f.unit;
      for (DeclId id : o.byName) {
        const Decl& d = u.decls[id];
        const string& n = u.atoms[d.name];
        const uint8_t k = KindBit(d.kind, d.flags);
        if (!variables && k == N_Variable) continue;
        int s = score(n);
        if (s < 0 || full(s + bonus(k), n)) continue;
        offer({s + bonus(k), n, o.rel, {FileRef::kOverlay, i}, {i, id, d.flags, d.nameSpan.pos, o.f.at[id], kNone, d.kind}});
      }
    }
    bool stop = false;
    for (uint32_t i = 0; i < segs.size() && !stop; i++)
      Guard(segs[i], [&] {
        const Segment& s = *segs[i].s;
        const uint32_t n = s.Declared();
        if (!n) return;
        const uint32_t* masks = s.Masks();
        const uint8_t* kinds = s.Kinds();
        auto wanted = [&](uint32_t id) { return (masks[id] & mask) == mask && (variables || kinds[id] != N_Variable); };
        for (uint32_t b = 0; b < n; b += 16) {
          if (b % 65536 == 0 && cancel && *cancel) {
            stop = true;
            return;
          }
          const uint32_t e = std::min(b + 16, n);
          uint32_t first = b;
          while (first < e && !wanted(first)) first++;
          if (first == e) continue;
          uint32_t last = e;
          while (!wanted(last - 1)) last--;
          s.EachName(b, last, [&](uint32_t id, std::string_view name) {
            if (id < first || !wanted(id)) return true;
            int sc = score(name);
            if (sc < 0 || full(sc + bonus(kinds[id]), name)) return true;
            uint32_t prev = 0;
            for (In in = s.Decls(id); in.more();) {
              Posting p = ReadPosting(in, prev);
              if (!segs[i].Live(p.file)) continue;
              const uint8_t k = KindBit(p.kind, p.flags);
              if ((!variables && k == N_Variable) || full(sc + bonus(k), name)) continue;
              offer({sc + bonus(k), string(name), s.Path(p.file), {i, p.file}, p});
            }
            return true;
          });
        }
      });
    TrimSoon();
    if (stop) return {};
    std::sort_heap(heap.begin(), heap.end(), better);
    std::vector<DeclHit> out;
    out.reserve(heap.size());
    for (auto& c : heap) {
      if (c.file.seg == FileRef::kOverlay) out.push_back(FromUnit(over[c.file.file]->f, c.file, c.p.decl));
      else Guard(segs[c.file.seg], [&] { out.push_back(FromPosting(*segs[c.file.seg].s, c.file.seg, c.name, c.p)); });
      if (!out.empty()) out.back().score = c.score;
    }
    return out;
  }

  std::vector<wstring> FilesWith(std::string_view ident, int group) const override {
    std::vector<string> rel;
    for (auto& o : over)
      if ((group < 0 || o->f.group == group) && std::binary_search(o->idents.begin(), o->idents.end(), ident)) rel.push_back(o->rel);
    for (auto& g : segs)
      Guard(g, [&] {
        const uint32_t id = g.s->FindName(ident);
        if (id == kNone) return;
        uint32_t f = 0;
        for (In in = g.s->Idents(id); in.more();) {
          f += in.V();
          if (g.Live(f) && (group < 0 || g.s->File(f).group == group)) rel.emplace_back(g.s->Path(f));
        }
      });
    std::sort(rel.begin(), rel.end(), [](auto& a, auto& b) { return ComparePaths(a, b) < 0; });
    std::vector<wstring> out;
    out.reserve(rel.size());
    for (auto& r : rel) out.push_back(Absolute(r));
    return out;
  }

  wstring Absolute(std::string_view rel) const {
    wstring w = Widen(rel);
    if (root.empty() || (w.size() > 1 && (w[1] == L':' || w[0] == L'\\'))) return w;
    return root.back() == L'\\' ? root + w : root + L'\\' + w;
  }

  FileRef Find(const wstring& path) const override {
    for (uint32_t i = 0; i < over.size(); i++)
      if (IEq(over[i]->f.path, path)) return {FileRef::kOverlay, i};
    if (!PathUnder(path, root)) return {};
    const wstring rel = PathRel(path, root);
    const uint64_t hash = PathHash(rel);
    FileRef r;
    for (uint32_t i = 0; i < segs.size() && !r.ok(); i++)
      Guard(segs[i], [&] {
        uint32_t f;
        if (FindIn(*segs[i].s, rel, hash, [&](uint32_t x) { return segs[i].Live(x) && segs[i].s->File(x).status == FileStatus::Ok; }, f))
          r = {i, f};
      });
    return r;
  }

  std::shared_ptr<const FileUnit> UnitOf(const wstring& path) const override { return UnitAt(Find(path)); }
  std::shared_ptr<const FileUnit> UnitAt(FileRef r) const override {
    if (r.seg == FileRef::kOverlay) return r.file < over.size() ? std::shared_ptr<const FileUnit>(over[r.file], &over[r.file]->f) : nullptr;
    if (r.seg >= segs.size() || r.file >= segs[r.seg].s->Files()) return nullptr;
    std::shared_ptr<FileUnit> out;
    Guard(segs[r.seg], [&] {
      const Segment& s = *segs[r.seg].s;
      const FileRec& rec = s.File(r.file);
      if (rec.status != FileStatus::Ok) return;
      auto f = std::make_shared<FileUnit>();
      auto u = std::make_shared<Unit>();
      s.Decode(r.file, *u, f->at);
      f->path = Absolute(s.Path(r.file));
      f->unit = std::move(u);
      f->group = rec.group;
      f->size = rec.size;
      f->mtime = rec.mtime;
      out = std::move(f);
    });
    return out;
  }

  wstring PathOf(FileRef r) const override {
    if (r.seg == FileRef::kOverlay) return r.file < over.size() ? over[r.file]->f.path : L"";
    wstring p;
    if (r.seg < segs.size() && r.file < segs[r.seg].s->Files()) Guard(segs[r.seg], [&] { p = Absolute(segs[r.seg].s->Path(r.file)); });
    return p;
  }

  void EachFile(const std::function<bool(FileRef)>& fn) const override {
    for (uint32_t i = 0; i < over.size(); i++)
      if (!fn({FileRef::kOverlay, i})) return;
    bool go = true;
    for (uint32_t i = 0; i < segs.size() && go; i++)
      Guard(segs[i], [&] {
        for (uint32_t f = 0; f < segs[i].s->Files() && go; f++)
          if (segs[i].Live(f) && segs[i].s->File(f).status == FileStatus::Ok) go = fn({i, f});
      });
  }

  std::vector<DeclHit> Declarations(FileRef r) const override {
    std::vector<DeclHit> out;
    if (auto f = UnitAt(r))
      for (DeclId i = 0; i < f->unit->decls.size(); i++)
        if (Findable(f->unit->decls[i])) out.push_back(FromUnit(*f, r, i));
    std::stable_sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.pos < b.pos; });
    return out;
  }

  std::vector<DeclHit> Chain(const DeclHit& h) const override {
    std::vector<DeclHit> out;
    auto f = UnitAt(h.file);
    if (!f || h.decl >= f->unit->decls.size()) return out;
    for (DeclId d = f->unit->decls[h.decl].parent; d != kNone; d = f->unit->decls[d].parent) out.push_back(FromUnit(*f, h.file, d));
    std::reverse(out.begin(), out.end());
    return out;
  }

  std::vector<DeclHit> Members(FileRef r, DeclId decl) const override {
    std::vector<DeclHit> out;
    if (auto f = UnitAt(r))
      for (DeclId i = decl == kNone ? 0 : decl + 1; i < f->unit->decls.size(); i++)
        if (f->unit->decls[i].parent == decl) out.push_back(FromUnit(*f, r, i));
    return out;
  }
};

std::mutex g_mu;  // guards g_snap; held for a moment only (the UI thread takes it)
std::shared_ptr<const Snap> g_snap = std::make_shared<Snap>();
std::mutex g_change;  // guards what snapshots are made of
wstring g_root;
Entries g_entries;
Overlays g_over;

std::shared_ptr<const Snap> Make(const Overlays& over) {  // with g_change held
  auto n = std::make_shared<Snap>();
  n->root = g_root;
  n->over = over;
  for (auto& e : g_entries) {
    Seg s{e.seg, e.dead, e.deadCount != 0};
    Snap::Guard(s, [&] {
      std::shared_ptr<std::vector<uint8_t>> own;
      for (auto& o : over) {
        if (!PathUnder(o->f.path, g_root)) continue;
        const wstring rel = PathRel(o->f.path, g_root);
        uint32_t f;
        if (!FindIn(*s.s, rel, PathHash(rel), [&](uint32_t x) { return !e.Dead(x); }, f)) continue;
        if (!own) own = std::make_shared<std::vector<uint8_t>>(*e.dead);
        (*own)[f / 8] |= 1 << (f % 8);
      }
      if (own) s.dead = own, s.anyDead = true;
      s.decls = s.s->Postings();
      for (uint32_t f = 0; f < s.s->Files(); f++) {
        const FileRec& r = s.s->File(f);
        if (!s.Live(f)) s.decls -= r.decls;
        else if (r.status == FileStatus::Ok) s.files++;
      }
    });
    n->segs.push_back(std::move(s));
  }
  return n;
}

void Swap() {
  std::shared_ptr<const Snap> next = Make(g_over);
  {
    std::lock_guard l(g_mu);
    g_snap.swap(next);
  }  // (the old one goes after that)
}
}  // namespace

std::shared_ptr<const Snapshot> Current() {
  std::lock_guard l(g_mu);
  return g_snap;
}

static std::shared_ptr<Overlay> MakeOverlay(const wstring& path, std::shared_ptr<const Unit> unit, std::string_view text) {
  auto o = std::make_shared<Overlay>();
  o->f.path = path;
  o->f.at = Places(*unit, text);
  o->f.group = sym::Group(LangForPath(path));
  o->f.overlay = true;
  const Unit& u = *unit;
  for (DeclId i = 0; i < u.decls.size(); i++)
    if (Findable(u.decls[i])) o->byName.push_back(i);
  std::stable_sort(o->byName.begin(), o->byName.end(), [&](DeclId a, DeclId b) {
    if (int c = u.decls[a].name == u.decls[b].name ? 0 : CompareNames(u.atoms[u.decls[a].name], u.atoms[u.decls[b].name])) return c < 0;
    return u.decls[a].nameSpan.pos < u.decls[b].nameSpan.pos;
  });
  for (Atom a : u.idents) o->idents.push_back(u.atoms[a]);
  std::sort(o->idents.begin(), o->idents.end());
  o->f.unit = std::move(unit);
  return o;
}

static void Put(Overlays& over, std::shared_ptr<Overlay> o) {  // with g_change held
  const wstring& path = o->f.path;
  o->rel = Narrow(PathUnder(path, g_root) ? PathRel(path, g_root) : path);
  std::erase_if(over, [&](auto& x) { return IEq(x->f.path, path); });
  over.push_back(std::move(o));
}

void SetOverlay(const wstring& path, std::shared_ptr<const Unit> unit, std::string_view text) {
  auto o = MakeOverlay(path, std::move(unit), text);
  std::lock_guard l(g_change);
  Put(g_over, std::move(o));
  Swap();
}

std::shared_ptr<const Snapshot> CurrentWith(const wstring& path, std::shared_ptr<const Unit> unit, std::string_view text) {
  auto o = MakeOverlay(path, std::move(unit), text);
  std::lock_guard l(g_change);
  Overlays over = g_over;
  Put(over, std::move(o));
  return Make(over);
}

void RemoveOverlay(const wstring& path) {
  std::lock_guard l(g_change);
  if (std::erase_if(g_over, [&](auto& x) { return IEq(x->f.path, path); })) Swap();
}
}  // namespace lang::index

namespace lang::core {
using namespace index;
void Publish(const wstring& root, const Entries& entries) {
  std::lock_guard l(g_change);
  if (!IEq(root, g_root)) {  // (paths of overlays are shown relative to the root)
    for (auto& o : g_over) {
      auto n = std::make_shared<Overlay>(*o);
      n->rel = Narrow(PathUnder(n->f.path, root) ? PathRel(n->f.path, root) : n->f.path);
      o = std::move(n);
    }
  }
  g_root = root;
  g_entries = entries;
  Swap();
}

void TrimNow() {
  std::shared_ptr<const Snap> s;
  {
    std::lock_guard l(g_mu);
    s = g_snap;
  }
  for (auto& g : s->segs) g.s->Trim();
}

string CheckTables() {
  std::shared_ptr<const Snap> snap;
  {
    std::lock_guard l(g_mu);
    snap = g_snap;
  }
  string bad;
  auto say = [&](size_t seg, const string& what) {
    if (bad.size() < 2000) bad += "segment " + std::to_string(snap->segs[seg].s->Id()) + ": " + what + "\n";
  };
  for (size_t i = 0; i < snap->segs.size(); i++) {
    const Segment& s = *snap->segs[i].s;
    try {
      s.CheckAll();
      // names: in order, each found under its own number, masks and kinds right
      string last;
      std::vector<uint64_t> ident(s.Files()), want(s.Files());
      std::vector<Posting> posts;
      std::vector<uint32_t> postName;
      std::vector<uint32_t> hashes;
      uint64_t identCount = 0;
      s.EachName(0, s.Names(), [&](uint32_t id, std::string_view n) {
        if (id && id != s.Declared() && CompareNames(last, n) >= 0) say(i, "names out of order at " + std::to_string(id));
        last = n;
        hashes.push_back((uint32_t)Hash64(n.data(), n.size()));
        if (s.FindName(n) != id) say(i, "name not found: " + last);
        uint32_t prev = 0;
        if (id < s.Declared()) {
          uint8_t kinds = 0;
          for (In in = s.Decls(id); in.more();) {
            posts.push_back(ReadPosting(in, prev));
            postName.push_back(id);
            kinds |= KindBit(posts.back().kind, posts.back().flags);
          }
          if (!kinds || kinds != s.KindsOf(id) || s.Masks()[id] != NameMask(n)) say(i, "kinds or mask of " + last);
        }
        prev = 0;
        for (In in = s.Idents(id); in.more(); identCount++) ident.at(prev += in.V()) += Hash64(n.data(), n.size());
        return true;
      });
      std::sort(hashes.begin(), hashes.end());
      const size_t distinct = std::unique(hashes.begin(), hashes.end()) - hashes.begin();
      if (distinct + distinct / 100 + 4 < s.Names()) say(i, "names share hashes");
      if (posts.size() != s.Postings() || identCount != s.IdentPostings()) say(i, "list lengths");
      // and what the units say
      std::vector<uint32_t> order(posts.size());
      for (uint32_t k = 0; k < order.size(); k++) order[k] = k;
      std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        return posts[a].file != posts[b].file ? posts[a].file < posts[b].file : posts[a].decl < posts[b].decl;
      });
      size_t at = 0;
      string name, cont;
      for (uint32_t f = 0; f < s.Files(); f++) {
        if (s.File(f).status != FileStatus::Ok) continue;
        Unit u;
        std::vector<LineCol> places;
        s.Decode(f, u, places);
        uint32_t decls = 0;
        for (DeclId d = 0; d < u.decls.size(); d++) {
          if (!Findable(u.decls[d])) continue;
          decls++;
          if (at >= order.size() || posts[order[at]].file != f || posts[order[at]].decl != d) {
            say(i, "postings and unit differ in " + string(s.Path(f)));
            break;
          }
          const Posting& p = posts[order[at]];
          s.Name(postName[order[at++]], name);
          cont.clear();
          if (p.container != kNone) s.Name(p.container, cont);
          if (name != u.atoms[u.decls[d].name] || cont != u.atoms[ContainerOf(u, d)] || p.pos != u.decls[d].nameSpan.pos ||
              p.at != places[d] || p.kind != u.decls[d].kind || p.flags != u.decls[d].flags)
            say(i, "posting of " + name + " in " + string(s.Path(f)));
        }
        if (decls != s.File(f).decls) say(i, "count of " + string(s.Path(f)));
        for (Atom a : u.idents) want[f] += Hash64(u.atoms[a].data(), u.atoms[a].size());
        if (want[f] != ident[f]) say(i, "identifiers of " + string(s.Path(f)));
        bool found = false;
        s.FindPath(PathHash(Widen(s.Path(f))), [&](uint32_t x) { found = found || x == f; });
        if (!found) say(i, "path not found: " + string(s.Path(f)));
      }
    } catch (const Damaged&) {
      say(i, "damaged");
    } catch (const std::out_of_range&) {
      say(i, "file number out of range");
    }
  }
  return bad;
}

void TrimSoon() {
  static std::atomic<uint64_t> last{0};
  static std::atomic<bool> waiting{false};
  last = NowMs();
  if (waiting.exchange(true)) return;
  StartJob([] {
    do Sleep(2000);
    while (NowMs() - last < 8000);
    waiting = false;
    TrimNow();
  }, [] { waiting = false; });
}
}  // namespace lang::core
