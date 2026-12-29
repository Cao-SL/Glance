// See pkgs.h.
#pragma optimize("s", on)
#include "pkgs.h"

namespace lang::go {
using sv = std::string_view;
namespace {

struct Kept {
  std::shared_ptr<const Table> table;
  // The stubs last seen to be those the rows are from. (Comparing the owners is safe also when one is long gone.)
  std::vector<std::weak_ptr<const Unit>> units;
  uint64_t used = 0;
};
std::mutex g_mu;
std::unordered_map<string, Kept> g_kept;
uint64_t g_clock = 0;
size_t g_bytes = 0;

uint64_t HashOf(const Unit& u) {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull, h ^= h >> 29; };
  mix(u.decls.size()), mix(u.types.size()), mix(u.imports.size());
  std::hash<sv> str;
  for (auto& d : u.decls)
    if (!(d.flags & F_Local)) mix(str(u.Str(d.name)) + ((uint64_t)d.parent << 32) + (uint64_t)d.kind);
  if (!u.decls.empty() && u.decls[0].type) mix(str(u.Str(u.types[u.decls[0].type].name)));
  return h;
}

// The name of the type a method belongs to.
sv ReceiverName(const Unit& u, const Decl& d) {
  if (!d.bases.count) return {};
  TypeId t = u.lists[d.bases.first];
  for (int i = 0; i < 8 && u.types[t].kind == TypeKind::Pointer; i++) t = u.types[t].a;
  return u.types[t].kind == TypeKind::Name ? u.Str(u.types[t].name) : sv();
}

struct Maker {
  Table& t;
  std::unordered_map<string, uint32_t> at;
  uint32_t Add(sv s) {
    if (s.empty()) return 0;
    auto [it, fresh] = at.try_emplace(string(s), (uint32_t)t.pool.size());
    if (fresh) t.pool.append(s), t.pool += '\0';
    return it->second;
  }
  void File(const Unit& u, uint16_t file) {
    for (DeclId i = 1; i < u.decls.size(); i++) {
      const Decl& d = u.decls[i];
      if (!d.name || d.flags & (F_Local | F_Implicit)) continue;
      if (d.kind == DeclKind::Method) {
        if (const sv r = ReceiverName(u, d); !r.empty()) t.rows.push_back({Add(r), Add(u.Str(d.name)), i, file, d.kind});
      } else if (d.parent == 0 && u.Str(d.name) != "_") {
        t.rows.push_back({0, Add(u.Str(d.name)), i, file, d.kind, d.kind == DeclKind::TypeAlias && !(d.flags & F_Sealed)});
      }
    }
  }
};
}  // namespace

std::pair<const Row*, const Row*> Table::Find(sv recv, sv name) const {
  auto cmp = [&](const Row& r) {  // -1: before what is looked for
    int c = r.recv || !recv.empty() ? Str(r.recv).compare(recv) : 0;
    if (!c && !name.empty()) c = Str(r.name).compare(name);
    return c;
  };
  auto a = std::partition_point(rows.begin(), rows.end(), [&](const Row& r) { return cmp(r) < 0; });
  auto b = std::partition_point(a, rows.end(), [&](const Row& r) { return cmp(r) == 0; });
  return {rows.data() + (a - rows.begin()), rows.data() + (b - rows.begin())};
}

std::shared_ptr<const Table> TableFor(const TableAsk& ask) {
  const Workspace& ws = *ask.ws;
  const bool own = PathUnder(ask.dir, ws.Root());
  const auto listed = GoFiles(ask.dir, !own);
  const string key = Narrow(Lower(ask.dir)) + (ask.tests ? "|t|" : "|") + (ask.any ? "*" : ask.ctx->Key());
  Kept old;
  {
    std::lock_guard l(g_mu);
    if (auto it = g_kept.find(key); it != g_kept.end()) it->second.used = ++g_clock, old = it->second;
  }
  std::vector<const Listed*> files;
  for (auto& f : *listed)
    if ((ask.tests || !f.name.ends_with(L"_test.go")) && (ask.any || NameFits(*ask.ctx, f.name)) && files.size() < 65000) files.push_back(&f);

  // Which files are as they were?
  const Table* o = old.table.get();
  std::vector<uint32_t> from(files.size(), kNone);  // index in the old table
  bool same = o && o->files.size() == files.size();
  if (o)
    for (size_t i = 0, j = 0; i < files.size(); i++) {
      while (j < o->files.size() && o->files[j].at.name < files[i]->name) j++;
      if (j < o->files.size() && o->files[j].at.name == files[i]->name && o->files[j].at.size == files[i]->size && o->files[j].at.time == files[i]->time) from[i] = (uint32_t)j;
      else same = false;
    }
  auto stub = [&](size_t i) {
    const FileId f = ws.FileAt(PathJoin(ask.dir, files[i]->name));
    return f == kNone ? nullptr : ws.Stub(f);
  };
  // Documents with changes that are not saved: what is in the workspace is compared itself. In folders with very many
  // files the caller asks again (`force`) when it does not find something.
  std::vector<std::shared_ptr<const Unit>> units(files.size());
  bool touched = false;
  if (o && own && (files.size() <= 64 || ask.force))
    for (size_t i = 0; i < files.size(); i++) {
      if (from[i] == kNone) continue;
      if (ask.cancel && ask.cancel->load(std::memory_order_relaxed)) return nullptr;
      units[i] = stub(i);
      auto& w = old.units[from[i]];
      if (!w.owner_before(units[i]) && !units[i].owner_before(w)) continue;
      if (units[i] && HashOf(*units[i]) == o->files[from[i]].hash) old.units[from[i]] = units[i], touched = true;
      else from[i] = kNone, same = false;
    }
  if (same) {
    if (touched) {
      std::lock_guard l(g_mu);
      if (auto it = g_kept.find(key); it != g_kept.end() && it->second.table == old.table) it->second.units = std::move(old.units);
    }
    return old.table;
  }

  auto t = std::make_shared<Table>();
  t->dir = ask.dir;
  t->files.resize(files.size());
  std::vector<std::weak_ptr<const Unit>> seen(files.size());
  Maker m{*t, {}};
  std::vector<uint32_t> to(o ? o->files.size() : 0, kNone);
  for (size_t i = 0; i < files.size(); i++) {
    if (from[i] != kNone) {
      t->files[i] = o->files[from[i]], seen[i] = old.units[from[i]], to[from[i]] = (uint32_t)i;
      continue;
    }
    if (ask.cancel && ask.cancel->load(std::memory_order_relaxed)) return nullptr;
    Table::File& f = t->files[i];
    f.at = *files[i];
    if (!units[i]) units[i] = stub(i);
    if (!units[i]) continue;
    const Unit& u = *units[i];
    seen[i] = units[i];
    f.hash = HashOf(u);
    if (!u.decls.empty() && u.decls[0].kind == DeclKind::Namespace) {
      f.package = u.Str(u.decls[0].name);
      f.fits = ask.any || ConstraintFits(*ask.ctx, u.decls[0].type ? u.Str(u.types[u.decls[0].type].name) : sv());
    }
    for (auto& im : u.imports)
      if (u.Str(im.module) == "C") f.fits &= ask.any || ask.ctx->cgo;
    if (f.fits) m.File(u, (uint16_t)i);
    units[i].reset();
  }
  if (o)
    for (const Row& r : o->rows)
      if (to[r.file] != kNone) t->rows.push_back({m.Add(o->Str(r.recv)), m.Add(o->Str(r.name)), r.decl, (uint16_t)to[r.file], r.kind, r.alias});
  std::sort(t->rows.begin(), t->rows.end(), [&](const Row& a, const Row& b) {
    if (a.recv != b.recv) return t->Str(a.recv) < t->Str(b.recv);
    if (a.name != b.name) return t->Str(a.name) < t->Str(b.name);
    return a.file != b.file ? a.file < b.file : a.decl < b.decl;
  });
  t->rows.shrink_to_fit(), t->pool.shrink_to_fit();
  t->bytes = sizeof(Table) + t->rows.size() * sizeof(Row) + t->pool.size() + t->files.size() * (sizeof(Table::File) + 64) + 512;

  std::lock_guard l(g_mu);
  Kept& k = g_kept[key];
  if (k.table) g_bytes -= k.table->bytes;
  k = {t, std::move(seen), ++g_clock};
  g_bytes += t->bytes;
  while (g_bytes > kTableBytes && g_kept.size() > 1) {
    auto last = g_kept.end();
    for (auto it = g_kept.begin(); it != g_kept.end(); ++it)
      if (it->second.table != t && (last == g_kept.end() || it->second.used < last->second.used)) last = it;
    if (last == g_kept.end()) break;
    g_bytes -= last->second.table->bytes;
    g_kept.erase(last);
  }
  return t;
}

size_t TableBytes() {
  std::lock_guard l(g_mu);
  return g_bytes;
}

void DropTables() {
  std::unordered_map<string, Kept> gone;
  std::lock_guard l(g_mu);
  gone.swap(g_kept);
  g_bytes = 0;
}

}  // namespace lang::go
