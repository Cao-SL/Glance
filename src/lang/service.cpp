// See service.h.
#include "service.h"

#include "../languages.h"
#include "cache.h"
#include "core/workspace.h"
#include "sema.h"

namespace lang::service {
namespace {

struct Kept {
  uint64_t version = UINT64_MAX;
  std::shared_ptr<const string> text;
  bool overlay = false;
  uint64_t asked = 0;  // when it was last the asked document
};

// UI thread only.
std::unordered_map<wstring, Kept> g_docs;  // by lower-case path
std::shared_ptr<index::IndexWorkspace> g_ws;
std::shared_ptr<const index::Snapshot> g_snap;
uint64_t g_tick = 0;
uint64_t g_lastAsk = 0;  // GetTickCount64 of the last question; 0: nothing is held
std::shared_ptr<std::atomic<bool>> g_cancel[4];  // per kind of question: the one under way

const Semantics* SemaOf(const ::Lang* lang) { return SemanticsFor(FrontendFor(lang)); }

// Brings what is kept of the open documents up to date and returns the workspace to ask. The text of a document is
// kept when it is dirty (the index gets its declarations as an overlay) or the one asked about last; a clean one is
// read from disk like any other file.
std::shared_ptr<index::IndexWorkspace> Prepare(const std::vector<DocState>& docs, const wstring& asked) {
  bool changed = false;
  std::unordered_set<wstring> open;
  const wstring askedKey = Lower(NormPath(asked));
  for (const DocState& d : docs) {
    if (d.path.empty() || !SemaOf(d.lang)) continue;
    wstring key = Lower(NormPath(d.path));
    open.insert(key);
    const bool isAsked = key == askedKey;
    auto it = g_docs.find(key);
    if (!d.dirty && !isAsked) {
      if (it != g_docs.end() && (it->second.overlay || it->second.version != d.version)) {  // saved, or reloaded
        if (it->second.overlay) index::RemoveOverlay(d.path);
        g_docs.erase(it);
        changed = true;
      }
      continue;
    }
    Kept& k = it != g_docs.end() ? it->second : g_docs[key];
    if (isAsked) k.asked = ++g_tick;
    if (k.version != d.version || !k.text) {
      k.text = std::make_shared<const string>(d.text());
      k.version = d.version;
      changed = true;
      if (d.dirty) {
        auto unit = std::make_shared<Unit>();
        ParseOptions opt;
        opt.path = d.path;
        FrontendFor(d.lang)->Parse(*k.text, opt, *unit);
        index::SetOverlay(d.path, std::move(unit), *k.text);
        k.overlay = true;
      }
    }
    if (!d.dirty && k.overlay) {
      index::RemoveOverlay(d.path);
      k.overlay = false;
      changed = true;
    }
  }
  for (auto it = g_docs.begin(); it != g_docs.end();) {
    // closed, or a clean one that was asked about a while ago
    const bool gone = !open.count(it->first), old = !it->second.overlay && it->second.asked + 2 <= g_tick;
    if (gone || old) {
      if (it->second.overlay) index::RemoveOverlay(it->first);
      it = g_docs.erase(it);
      changed = true;
    } else
      ++it;
  }
  auto snap = index::Current();
  if (!g_ws || snap != g_snap || changed) {
    std::vector<index::OpenDoc> texts;
    for (auto& [key, k] : g_docs) texts.push_back({key, k.text});
    g_snap = snap;
    g_ws = index::MakeWorkspace(std::move(snap), std::move(texts));
  }
  return g_ws;
}

struct LineMap {
  std::shared_ptr<const string> text;
  std::vector<uint32_t> starts;
  explicit LineMap(std::shared_ptr<const string> t) : text(std::move(t)) {
    starts.push_back(0);
    if (text)
      for (size_t i = 0; i < text->size(); i++)
        if ((*text)[i] == '\n') starts.push_back((uint32_t)i + 1);
  }
  static int Len16(const char* p, size_t n) { return n ? MultiByteToWideChar(CP_UTF8, 0, p, (int)n, nullptr, 0) : 0; }
  void Fill(Loc& l, Span s) const {
    if (!text) return;
    uint32_t pos = std::min<uint32_t>(s.pos, (uint32_t)text->size()), len = std::min<uint32_t>(s.len, (uint32_t)text->size() - pos);
    size_t li = std::upper_bound(starts.begin(), starts.end(), pos) - starts.begin() - 1;
    l.line = (int)li;
    l.col16 = Len16(text->data() + starts[li], pos - starts[li]);
    l.len16 = Len16(text->data() + pos, len);
    l.name.assign(*text, pos, len);
  }
  string Line(int line) const {
    if (!text || line < 0 || (size_t)line >= starts.size()) return {};
    size_t a = starts[line], b = (size_t)line + 1 < starts.size() ? starts[line + 1] : text->size();
    while (b > a && ((*text)[b - 1] == '\n' || (*text)[b - 1] == '\r' || (*text)[b - 1] == ' ' || (*text)[b - 1] == '\t')) b--;
    while (a < b && ((*text)[a] == ' ' || (*text)[a] == '\t')) a++;
    if (b - a > 200) {  // cut on a character boundary
      b = a + 200;
      while (b > a && ((unsigned char)(*text)[b] & 0xC0) == 0x80) b--;
    }
    return text->substr(a, b - a);
  }
};

// The maps of the files one answer touches.
struct Maps {
  const index::IndexWorkspace& ws;
  std::unordered_map<FileId, std::unique_ptr<LineMap>> maps;
  const LineMap& Of(FileId f) {
    auto& m = maps[f];
    if (!m) m = std::make_unique<LineMap>(ws.TextOf(f));
    return *m;
  }
};

struct Ask {
  std::shared_ptr<index::IndexWorkspace> ws;
  const Semantics* sema = nullptr;
  Query q;
  std::shared_ptr<std::atomic<bool>> cancel;
};

// UI thread: what a question needs; false when no resolver takes it.
bool Begin(int kind, const std::vector<DocState>& docs, const wstring& path, uint32_t pos, Ask& a) {
  const ::Lang* lang = nullptr;
  for (const DocState& d : docs)
    if (IEq(d.path, path)) lang = d.lang;
  a.sema = SemaOf(lang);
  if (!a.sema) return false;
  a.ws = Prepare(docs, path);
  a.q.ws = a.ws.get();
  a.q.file = a.ws->FileAt(path);
  a.q.pos = pos;
  if (a.q.file == kNone) return false;
  if (g_cancel[kind]) *g_cancel[kind] = true;
  a.cancel = g_cancel[kind] = std::make_shared<std::atomic<bool>>(false);
  a.q.cancel = a.cancel.get();
  g_lastAsk = GetTickCount64();
  return true;
}

}  // namespace

bool Handles(const ::Lang* lang, const wstring& path) { return !path.empty() && SemaOf(lang); }

bool IsLibraryCopy(const wstring& path) {
  const wstring low = Lower(path);
  for (const wchar_t* name : {L"tslib", L"metadata"}) {
    if (low.find(wstring(L"\\") + name + L"\\") == wstring::npos) continue;  // (before asking: that creates the folder)
    const wstring dir = Lower(CacheFolder(name));
    if (!dir.empty() && low.size() > dir.size() + 1 && low.compare(0, dir.size(), dir) == 0 && low[dir.size()] == L'\\') return true;
  }
  return false;
}

void Idle() {
  if (!g_lastAsk || GetTickCount64() - g_lastAsk < 90000) return;
  g_lastAsk = 0;
  g_ws.reset(), g_snap.reset();
  for (auto& [key, k] : g_docs) k.text.reset();  // (read again, and the overlay set again, with the next question)
  index::DropLibraryStubs();
  for (const Semantics* s : {CSharpSemantics(), TypeScriptSemantics(), CppSemantics(), PythonSemantics(), GoSemantics(), JavaSemantics(), RustSemantics()})
    if (s) s->DropCaches();
  // The heap keeps the many small pieces of what was just freed for later use; this gives them back to the system
  // (well under a millisecond, for the whole process).
  HEAP_OPTIMIZE_RESOURCES_INFORMATION info{HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION, 0};
  HeapSetInformation(nullptr, HeapOptimizeResources, &info, sizeof info);
}

void Sync(const std::vector<DocState>& docs) {
  if (!g_docs.empty()) Prepare(docs, L"");
}

bool Targets(Jump what, const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs,
             std::function<void(std::vector<Loc>)> done) {
  Ask a;
  if (!Begin(0, docs, path, pos, a)) return done({}), false;
  auto out = std::make_shared<std::vector<Loc>>();
  return RunSoon(
      [a, out, what] {
        std::vector<Target> targets;
        if (what == Jump::Definition) a.sema->Definition(a.q, targets);
        else if (what == Jump::TypeDefinition) a.sema->TypeDefinition(a.q, targets);
        else a.sema->Implementations(a.q, false, targets);
        Maps maps{*a.ws};
        for (const Target& t : targets) {
          if (t.file == kNone) continue;
          Loc l;
          l.path = a.ws->PathOf(t.file);
          l.kind = t.kind, l.flags = t.flags, l.label = t.label, l.isDecl = true;
          maps.Of(t.file).Fill(l, t.name);
          out->push_back(std::move(l));
        }
      },
      [a, out, done] {
        if (!*a.cancel) done(std::move(*out));
      },
      waitMs);
}

bool Members(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs,
             std::function<void(std::vector<Member>)> done) {
  Ask a;
  if (!Begin(3, docs, path, pos, a)) return done({}), false;
  auto out = std::make_shared<std::vector<Member>>();
  return RunSoon(
      [a, out] {
        std::vector<Target> targets;
        a.sema->Members(a.q, targets);
        std::unordered_set<string> seen;
        for (Target& t : targets) {
          Member m;
          m.kind = t.kind, m.flags = t.flags;
          m.name = std::move(t.ident);
          if (m.name.empty() && t.file != kNone && t.name.len)  // (a resolver that does not give the name: it is in the file)
            if (auto text = a.ws->TextOf(t.file); text && (size_t)t.name.pos + t.name.len <= text->size())
              m.name.assign(*text, t.name.pos, t.name.len);
          if (!m.name.empty() && seen.insert(m.name).second) out->push_back(std::move(m));
        }
      },
      [a, out, done] {
        if (!*a.cancel) done(std::move(*out));
      },
      waitMs);
}

bool Hover(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs,
           std::function<void(bool, uint32_t, uint32_t, string, string)> done) {
  Ask a;
  if (!Begin(1, docs, path, pos, a)) return done(false, 0, 0, {}, {}), false;
  auto info = std::make_shared<HoverInfo>();
  auto ok = std::make_shared<bool>(false);
  return RunSoon([a, info, ok] { *ok = a.sema->Hover(a.q, *info); },
                 [a, info, ok, done] {
                   if (!*a.cancel) done(*ok, info->token.pos, info->token.len, std::move(info->text), std::move(info->doc));
                 },
                 waitMs);
}

bool References(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs, size_t limit,
                std::function<void(std::vector<Loc>, bool)> done) {
  Ask a;
  if (!Begin(2, docs, path, pos, a)) return done({}, false), false;
  auto out = std::make_shared<std::vector<Loc>>();
  auto more = std::make_shared<bool>(false);
  return RunSoon(
      [a, out, more, limit] {
        Maps maps{*a.ws};
        a.sema->References(a.q, [&](const Occurrence& o) {
          if (out->size() >= limit) return *more = true, false;
          Loc l;
          l.path = a.ws->PathOf(o.file);
          l.isDecl = o.isDecl, l.write = o.write;
          const LineMap& m = maps.Of(o.file);
          m.Fill(l, o.span);
          l.preview = m.Line(l.line);
          out->push_back(std::move(l));
          return !*a.cancel;
        });
      },
      [a, out, more, done] {
        if (!*a.cancel) done(std::move(*out), *more);
      },
      waitMs);
}

}  // namespace lang::service
