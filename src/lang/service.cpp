// See service.h.
#include "service.h"

#include "../languages.h"
#include "../textio.h"
#include "cache.h"
#include "core/workspace.h"
#include "hier.h"
#include "place.h"
#include "sema.h"

namespace lang::service {
namespace {

struct Kept {
  uint64_t version = UINT64_MAX;
  std::shared_ptr<const string> text;
  bool overlay = false;
  uint64_t asked = 0;  // when it was last the asked document
  std::shared_ptr<const Unit> bodies;  // of `text`, when a worker parsed it (Fresh)
};

// UI thread only.
std::unordered_map<wstring, Kept> g_docs;  // by lower-case path
std::shared_ptr<index::IndexWorkspace> g_ws;
std::shared_ptr<const index::Snapshot> g_snap;
uint64_t g_tick = 0;
uint64_t g_lastAsk = 0;  // GetTickCount64 of the last question; 0: nothing is held
std::shared_ptr<std::atomic<bool>> g_signature;  // the signature help asked for last
std::shared_ptr<std::atomic<bool>> g_cancel[8];  // per kind of question: the one under way
uint64_t g_made = 0;  // counts the workspaces made (g_ws)

// Another version of a file (DocState::aside) over the present state. Parsed by the first question that needs it, on
// its worker; the last one is kept for the next question about the same text.
struct Aside {
  wstring path;
  const Frontend* fe = nullptr;
  uint64_t version = 0, over = 0;  // over: g_made when it was set up
  std::shared_ptr<const string> text;
  std::vector<index::OpenDoc> docs;  // the open documents' texts, then this one
  std::mutex mu;
  std::shared_ptr<index::IndexWorkspace> ws;

  std::shared_ptr<index::IndexWorkspace> Ws() {
    std::lock_guard l(mu);
    if (!ws) {
      auto unit = std::make_shared<Unit>();
      ParseOptions opt;
      opt.path = path;
      fe->Parse(*text, opt, *unit);
      ws = index::MakeWorkspace(index::CurrentWith(path, std::move(unit), *text), std::move(docs));
    }
    return ws;
  }
};
std::shared_ptr<Aside> g_aside;

const Semantics* SemaOf(const ::Lang* lang) { return SemanticsFor(FrontendFor(lang)); }

// Brings what is kept of the open documents up to date and returns the workspace to ask. The text of a document is
// kept when it is dirty (the index gets its declarations as an overlay) or the one asked about last; a clean one is
// read from disk like any other file.
std::shared_ptr<index::IndexWorkspace> Prepare(const std::vector<DocState>& docs, const wstring& asked) {
  bool changed = false;
  std::unordered_set<wstring> open;
  const wstring askedKey = Lower(NormPath(asked));
  for (const DocState& d : docs) {
    if (d.path.empty() || d.aside || !SemaOf(d.lang)) continue;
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
      string text = d.text();
      LoneCrToLf(text);  // (lines are counted by \n here; the editor also ends one at a lone \r)
      k.text = std::make_shared<const string>(std::move(text));
      k.version = d.version;
      k.bodies.reset();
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
    for (auto& [key, k] : g_docs) texts.push_back({key, k.text, k.bodies});
    g_snap = snap;
    g_ws = index::MakeWorkspace(std::move(snap), std::move(texts));
    g_made++;
  }
  return g_ws;
}

std::shared_ptr<Aside> AsideFor(const DocState& d) {  // (after Prepare)
  if (g_aside && g_aside->over == g_made && g_aside->version == d.version && IEq(g_aside->path, d.path)) return g_aside;
  auto a = std::make_shared<Aside>();
  a->path = NormPath(d.path), a->fe = FrontendFor(d.lang);
  a->version = d.version, a->over = g_made;
  a->text = std::make_shared<const string>(d.text());
  for (auto& [key, k] : g_docs)
    if (k.text) a->docs.push_back({key, k.text});
  a->docs.push_back({a->path, a->text});
  return g_aside = a;
}

// The maps of the files one answer touches.
struct Maps {
  const index::IndexWorkspace& ws;
  std::unordered_map<FileId, std::unique_ptr<Lines>> maps;
  const Lines& Of(FileId f) {
    auto& m = maps[f];
    if (!m) m = std::make_unique<Lines>(ws.TextOf(f));
    return *m;
  }
};

struct Ask {
  std::shared_ptr<index::IndexWorkspace> ws;
  const Semantics* sema = nullptr;
  Query q;
  std::shared_ptr<std::atomic<bool>> cancel;
  std::shared_ptr<Aside> aside;
  // On the worker, first: another version of a file is parsed here.
  bool Open() {
    if (!aside) return true;
    ws = aside->Ws();
    q.ws = ws.get();
    q.file = ws->FileAt(aside->path);
    return q.file != kNone;
  }
};

// A question that got no memory: `empty` gives the answer there is then (never a part of one), `what` tells the user.
bool g_noMemory = false;
NoMem Failed(const Ask& a, std::function<void()> empty, const wchar_t* what = nullptr) {
  return [cancel = a.cancel, empty = std::move(empty), what] {
    if (*cancel) return;
    g_noMemory = true;
    ScopeExit end([] { g_noMemory = false; });
    empty();
    if (what) TellNoMemory(what);
  };
}

// UI thread: what a question needs; false when no resolver takes it.
bool Begin(int kind, const std::vector<DocState>& docs, const wstring& path, uint32_t pos, Ask& a) {
  const DocState* of = nullptr;
  for (const DocState& d : docs)
    if (IEq(d.path, path) && (!of || !of->aside)) of = &d;
  // (a file that is not open: a place of an earlier answer)
  a.sema = SemaOf(of ? of->lang : LangForPath(path));
  if (!a.sema) return false;
  a.ws = Prepare(docs, of && of->aside ? wstring() : path);
  a.q.pos = pos;
  if (of && of->aside) {
    a.aside = AsideFor(*of);
  } else {
    a.q.ws = a.ws.get();
    a.q.file = a.ws->FileAt(path);
    if (a.q.file == kNone) return false;
  }
  if (g_cancel[kind]) *g_cancel[kind] = true;
  a.cancel = g_cancel[kind] = std::make_shared<std::atomic<bool>>(false);
  a.q.cancel = a.cancel.get();
  g_lastAsk = GetTickCount64();
  return true;
}

// Has the present text of the document parsed on a worker, so that asking about it does not parse on the UI thread;
// then `then` (true), on the UI thread. false: it changed or was closed meanwhile.
void Fresh(const DocsFn& docs, const wstring& path, std::function<void(bool)> then) {
  const std::vector<DocState> all = docs();
  auto d = std::find_if(all.begin(), all.end(), [&](const DocState& x) { return IEq(x.path, path); });
  if (d == all.end() || !SemaOf(d->lang)) return then(false);
  const wstring key = Lower(NormPath(path));
  if (auto it = g_docs.find(key); it != g_docs.end() && it->second.version == d->version && it->second.text && it->second.overlay == d->dirty) return then(true);
  struct Work {
    std::shared_ptr<const string> text;
    std::shared_ptr<Unit> stub, bodies;
  };
  auto w = std::make_shared<Work>();
  w->text = std::make_shared<const string>(d->text());
  const uint64_t version = d->version;
  const bool dirty = d->dirty;
  const Frontend* fe = FrontendFor(d->lang);
  RunSoon(
      [w, fe, path, dirty] {
        ParseOptions opt;
        opt.path = path;
        if (dirty) {
          w->stub = std::make_shared<Unit>();
          fe->Parse(*w->text, opt, *w->stub);
        }
        opt.bodies = true;
        w->bodies = std::make_shared<Unit>();
        fe->Parse(*w->text, opt, *w->bodies);
      },
      [w, docs, path, key, version, dirty, then] {
        const std::vector<DocState> now = docs();
        auto d = std::find_if(now.begin(), now.end(), [&](const DocState& x) { return IEq(x.path, path); });
        if (d == now.end() || d->version != version || d->dirty != dirty) return then(false);
        Kept& k = g_docs[key];
        k.asked = ++g_tick;
        if (k.version != version || !k.text || k.overlay != dirty) {  // (else a question asked meanwhile did it)
          k.text = w->text, k.version = version, k.bodies = w->bodies;
          if (dirty) index::SetOverlay(path, w->stub, *w->text);
          else if (k.overlay) index::RemoveOverlay(path);
          k.overlay = dirty;
          g_ws.reset();
        }
        if (!g_lastAsk) g_lastAsk = GetTickCount64();  // (so that Idle gives it back)
        then(true);
      }, [then] { then(false); },
      0);
}

// ---------------------------------------------------------------- colouring by meaning
// What was found out of one version of a document. UI thread only, but for `known`.
struct ToneDoc {
  uint64_t version = UINT64_MAX;
  uint64_t used = 0;
  std::shared_ptr<const classify::View> view;
  std::unordered_map<uint32_t, classify::Tone> found;  // the open words that were asked about, by position
  struct Known {                                       // by View::KeyOf: names that mean the same are asked once
    std::mutex mu;
    std::unordered_map<string, classify::Tone> map;
  };
  std::shared_ptr<Known> known;
  const void* snap = nullptr;  // the state of the index the answers came from
};
std::unordered_map<wstring, ToneDoc> g_tones;  // by lower-case path

struct ToneJob {
  const void* owner = nullptr;
  DocsFn docs;
  wstring path;
  uint32_t from = 0, to = 0, seenFrom = 0, seenTo = 0;
  std::function<void(bool, bool)> news;
  uint64_t version = 0;
  bool over = false;  // ended, or replaced: says nothing any more
  std::shared_ptr<std::atomic<bool>> cancel;
};
std::shared_ptr<ToneJob> g_toneJob;               // under way
std::vector<std::shared_ptr<ToneJob>> g_toneNext;  // of other views, waiting

struct {
  int runs = 0, asked = 0, known = 0;
  double ms = 0;
} g_toneStats;

void DropTones() { g_tones.clear(); }

void TonesClosed(const std::vector<DocState>& docs) {
  std::erase_if(g_tones, [&](auto& t) { return std::none_of(docs.begin(), docs.end(), [&](const DocState& d) { return Lower(NormPath(d.path)) == t.first; }); });
}

void NextToneJob();
void EndToneJob(const std::shared_ptr<ToneJob>& job, bool complete) {
  if (job->over) return;
  job->over = true;
  if (g_toneJob == job) g_toneJob = nullptr;
  if (job->news) job->news(true, complete);
  if (!g_toneJob) NextToneJob();
}

// The words of the job's range that are still open, the visible ones first.
std::vector<uint32_t> OpenWords(const ToneDoc& t, const ToneJob& job) {
  std::vector<classify::Word> words;
  t.view->Words(job.from, job.to, words);
  std::vector<uint32_t> seen, rest;
  for (auto& w : words)
    if (w.open && !t.found.count(w.pos)) (w.pos >= job.seenFrom && w.pos < job.seenTo ? seen : rest).push_back(w.pos);
  seen.insert(seen.end(), rest.begin(), rest.end());
  return seen;
}

// The second step: the declarations the open words refer to.
void ResolveTones(const std::shared_ptr<ToneJob>& job) {
  const wstring key = Lower(NormPath(job->path));
  auto it = g_tones.find(key);
  if (it == g_tones.end() || it->second.version != job->version) return EndToneJob(job, false);
  ToneDoc& t = it->second;
  auto words = std::make_shared<std::vector<uint32_t>>(OpenWords(t, *job));
  if (words->empty()) return EndToneJob(job, true);
  if (index::Building()) return EndToneJob(job, false);  // (asked again when it is ready)
  Ask a;
  const std::vector<DocState> docs = job->docs();
  auto d = std::find_if(docs.begin(), docs.end(), [&](const DocState& x) { return IEq(x.path, job->path); });
  if (d == docs.end() || d->version != job->version || !Begin(4, docs, job->path, 0, a)) return EndToneJob(job, false);
  job->cancel = a.cancel;
  t.snap = g_snap.get();
  auto view = t.view;
  auto known = t.known;
  using Found = std::vector<std::pair<uint32_t, classify::Tone>>;
  auto post = [job, key](std::shared_ptr<Found> part, bool last, bool complete, int asked, int fromKnown, double ms) {
    RunOnUI([job, key, part, last, complete, asked, fromKnown, ms] {
      g_toneStats.asked += asked, g_toneStats.known += fromKnown;
      if (last) g_toneStats.ms = ms, g_toneStats.runs++;
      if (auto it = g_tones.find(key); it != g_tones.end() && it->second.version == job->version)
        for (auto& x : *part) it->second.found[x.first] = x.second;
      if (job->over) return;
      if (last) EndToneJob(job, complete);
      else if (job->news) job->news(false, false);
    });
  };
  StartJob([a, words, view, known, post]() mutable {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    LARGE_INTEGER f, t0, posted, now;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    posted = t0;
    auto ms = [&](const LARGE_INTEGER& x, const LARGE_INTEGER& y) { return (y.QuadPart - x.QuadPart) * 1000.0 / f.QuadPart; };
    auto part = std::make_shared<Found>();
    double spent = 0;
    int asked = 0, fromKnown = 0;
    bool complete = true;
    for (uint32_t pos : *words) {
      if (*a.cancel) {
        complete = false;
        break;
      }
      const string k = view->KeyOf(pos);
      classify::Tone tone = classify::Tone::None;
      bool have = false;
      {
        std::lock_guard l(known->mu);
        if (auto it = known->map.find(k); it != known->map.end()) tone = it->second, have = true;
      }
      if (have) {
        fromKnown++;
      } else {
        // At most a second and a half of answers; the wait for a library that is read for the first one does not count
        // as such, but has its own end.
        if (spent > 1500 || (QueryPerformanceCounter(&now), ms(t0, now) > 15000)) {
          complete = false;
          break;
        }
        LARGE_INTEGER b;
        QueryPerformanceCounter(&b);
        std::vector<Target> targets;
        a.q.pos = pos;
        a.sema->Definition(a.q, targets);
        QueryPerformanceCounter(&now);
        spent += std::min(60.0, ms(b, now));
        asked++;
        if (*a.cancel) {
          complete = false;
          break;
        }
        tone = view->Of(pos, targets, a.q.file);
        std::lock_guard l(known->mu);
        known->map[k] = tone;
      }
      part->push_back({pos, tone});
      QueryPerformanceCounter(&now);
      if (ms(posted, now) > 80) {
        post(part, false, false, asked, fromKnown, 0);
        part = std::make_shared<Found>(), posted = now, asked = fromKnown = 0;
      }
    }
    QueryPerformanceCounter(&now);
    post(part, true, complete, asked, fromKnown, ms(t0, now));
    a.ws.reset();
  }, [job] { EndToneJob(job, false); });
}

void StartToneJob(const std::shared_ptr<ToneJob>& job) {
  g_toneJob = job;
  const wstring key = Lower(NormPath(job->path));
  const std::vector<DocState> docs = job->docs();
  auto d = std::find_if(docs.begin(), docs.end(), [&](const DocState& x) { return IEq(x.path, job->path); });
  if (d == docs.end()) return EndToneJob(job, false);
  job->version = d->version;
  if (auto it = g_tones.find(key); it != g_tones.end() && it->second.version == job->version && it->second.view) {
    it->second.used = ++g_tick;
    if (it->second.snap && it->second.snap != index::Current().get()) {  // what could not be told may be known now
      std::erase_if(it->second.found, [](auto& x) { return x.second == classify::Tone::None; });
      std::lock_guard l(it->second.known->mu);
      std::erase_if(it->second.known->map, [](auto& x) { return x.second == classify::Tone::None; });
    }
    return ResolveTones(job);
  }
  Fresh(job->docs, job->path, [job, key](bool ok) {
    if (job->over) return;
    Ask a;
    if (!ok || !Begin(4, job->docs(), job->path, 0, a)) return EndToneJob(job, false);
    job->cancel = a.cancel;
    auto view = std::make_shared<std::shared_ptr<const classify::View>>();
    RunSoon(
        [a, view] {
          Parsed p = a.ws->Bodies(a.q.file);
          if (p) *view = std::make_shared<const classify::View>(std::move(p), a.ws->FrontendOf(a.q.file));
        },
        [job, key, view] {
          if (job->over) return;
          const auto docs = job->docs();
          auto d = std::find_if(docs.begin(), docs.end(), [&](const DocState& x) { return IEq(x.path, job->path); });
          if (!*view || d == docs.end() || d->version != job->version) return EndToneJob(job, false);
          ToneDoc& t = g_tones[key];
          t = {};
          t.version = job->version, t.view = *view, t.used = ++g_tick, t.known = std::make_shared<ToneDoc::Known>();
          while (g_tones.size() > 2) {  // (those that are looked at)
            auto old = std::min_element(g_tones.begin(), g_tones.end(), [](auto& x, auto& y) { return x.second.used < y.second.used; });
            g_tones.erase(old);
          }
          if (job->news) job->news(false, false);
          if (!job->over) ResolveTones(job);
        }, [job] { EndToneJob(job, false); },
        0);
  });
}

void NextToneJob() {
  if (g_toneNext.empty()) return;
  auto job = g_toneNext.front();
  g_toneNext.erase(g_toneNext.begin());
  StartToneJob(job);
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
  g_ws.reset(), g_snap.reset(), g_aside.reset();
  DropTones();
  for (auto& [key, k] : g_docs) k.text.reset(), k.bodies.reset();  // (read again, and the overlay set again, with the next question)
  index::DropLibraryStubs();
  for (const Semantics* s : {CSharpSemantics(), TypeScriptSemantics(), CppSemantics(), PythonSemantics(), GoSemantics(), JavaSemantics(), RustSemantics()})
    if (s) s->DropCaches();
  // The heap keeps the many small pieces of what was just freed for later use; this gives them back to the system
  // (well under a millisecond, for the whole process).
  HEAP_OPTIMIZE_RESOURCES_INFORMATION info{HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION, 0};
  HeapSetInformation(nullptr, HeapOptimizeResources, &info, sizeof info);
}

void Sync(const std::vector<DocState>& docs) {
  g_aside.reset();
  TonesClosed(docs);
  if (!g_docs.empty()) Prepare(docs, L"");
}

bool Tones(const wstring& path, uint64_t version, uint32_t from, uint32_t to, std::vector<classify::Word>& out) {
  auto it = g_tones.find(Lower(NormPath(path)));
  if (it == g_tones.end() || it->second.version != version || !it->second.view) return false;
  it->second.view->Words(from, to, out);
  for (auto& w : out)
    if (w.open)
      if (auto f = it->second.found.find(w.pos); f != it->second.found.end()) w.open = false, w.tone = f->second;
  return true;
}

void StopTones(const void* owner) {
  std::erase_if(g_toneNext, [&](auto& j) { return j->owner == owner; });
  if (!g_toneJob || g_toneJob->owner != owner) return;
  auto job = std::move(g_toneJob);
  g_toneJob = nullptr;
  job->over = true, job->news = nullptr;
  if (job->cancel) *job->cancel = true;
  NextToneJob();
}

void AskTones(const void* owner, const DocsFn& docs, const wstring& path, uint32_t from, uint32_t to, uint32_t seenFrom,
              uint32_t seenTo, std::function<void(bool, bool)> news) {
  auto job = std::make_shared<ToneJob>();
  job->owner = owner, job->docs = docs, job->path = path, job->news = std::move(news);
  job->from = from, job->to = to, job->seenFrom = seenFrom, job->seenTo = seenTo;
  StopTones(owner);
  if (g_toneJob) g_toneNext.push_back(job);
  else StartToneJob(job);
}

wstring TonesState() {
  return Format(L"docs=%d runs=%d asked=%d known=%d ms=%.0f busy=%d", (int)g_tones.size(), g_toneStats.runs, g_toneStats.asked, g_toneStats.known, g_toneStats.ms, g_toneJob ? 1 : 0);
}

void SignatureHelp(const DocsFn& docs, const wstring& path, uint32_t pos, bool manual,
                   std::function<void(std::shared_ptr<const signature::Help>, bool)> done) {
  StopSignature();
  const auto mine = g_signature = std::make_shared<std::atomic<bool>>(false);
  Fresh(docs, path, [docs, path, pos, manual, done, mine](bool ok) {
    if (*mine) return;
    Ask a;
    if (!ok) return done(nullptr, true);
    if (!Begin(5, docs(), path, pos, a)) return done(nullptr, false);
    auto help = std::make_shared<signature::Help>();
    auto found = std::make_shared<bool>(false);
    RunSoon(
        [a, manual, help, found] {
          const Parsed p = a.ws->Bodies(a.q.file);
          signature::Call call;
          if (!p || !signature::CallAt(signature::FamOf(a.ws->FrontendOf(a.q.file)), *p.text, a.q.pos, manual, call) || (call.quoted && !manual)) return;
          *found = signature::Find(*a.ws, *a.sema, a.q.file, call, a.cancel.get(), *help);
        },
        [a, help, found, done, mine] {
          if (!*mine && !*a.cancel) done(*found ? help : nullptr, false);
        }, Failed(a, [done, mine] {
          if (!*mine) done(nullptr, false);
        }),
        0);
  });
}

void StopSignature() {
  if (g_signature) *g_signature = true;
  if (g_cancel[5]) *g_cancel[5] = true;
}

bool Targets(Jump what, const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs,
             std::function<void(std::vector<Loc>)> done) {
  Ask a;
  if (!Begin(0, docs, path, pos, a)) return done({}), false;
  auto out = std::make_shared<std::vector<Loc>>();
  return RunSoon(
      [a, out, what]() mutable {
        if (!a.Open()) return;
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
      }, Failed(a, [done] { done({}); }, L"跳转没有完成"),
      waitMs);
}

bool Members(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs,
             std::function<void(std::vector<Member>)> done) {
  Ask a;
  if (!Begin(3, docs, path, pos, a)) return done({}), false;
  auto out = std::make_shared<std::vector<Member>>();
  return RunSoon(
      [a, out]() mutable {
        if (!a.Open()) return;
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
      }, Failed(a, [done] { done({}); }),
      waitMs);
}

bool Hover(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs,
           std::function<void(bool, uint32_t, uint32_t, string, string)> done) {
  Ask a;
  if (!Begin(1, docs, path, pos, a)) return done(false, 0, 0, {}, {}), false;
  auto info = std::make_shared<HoverInfo>();
  auto ok = std::make_shared<bool>(false);
  return RunSoon([a, info, ok]() mutable { *ok = a.Open() && a.sema->Hover(a.q, *info); },
                 [a, info, ok, done] {
                   if (!*a.cancel) done(*ok, info->token.pos, info->token.len, std::move(info->text), std::move(info->doc));
                 }, Failed(a, [done] { done(false, 0, 0, {}, {}); }),
                 waitMs);
}

namespace {
// at: the place to ask about when it is not known by its position (else null)
bool AskReferences(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, const Loc* at, DWORD waitMs, size_t limit,
                   std::function<void(std::vector<Loc>, bool, bool)> done) {
  Ask a;
  if (!Begin(2, docs, path, pos, a)) return done({}, false, false), false;
  auto out = std::make_shared<std::vector<Loc>>();
  auto more = std::make_shared<bool>(false), found = std::make_shared<bool>(true);
  std::optional<Loc> place;
  if (at) place = *at;
  return RunSoon(
      [a, out, more, found, limit, place]() mutable {
        if (!a.Open()) return;
        Maps maps{*a.ws};
        if (place) {
          const Lines& m = maps.Of(a.q.file);
          if (!m.Find(*place)) return void(*found = false);
          a.q.pos = m.PosOf(*place);
        }
        a.sema->References(a.q, [&](const Occurrence& o) {
          if (out->size() >= limit) return *more = true, false;
          Loc l;
          l.path = a.ws->PathOf(o.file);
          l.isDecl = o.isDecl, l.write = o.write;
          const Lines& m = maps.Of(o.file);
          m.Fill(l, o.span);
          m.Preview(l);
          out->push_back(std::move(l));
          return !*a.cancel;
        });
      },
      [a, out, more, found, done] {
        if (!*a.cancel) done(std::move(*out), *more, *found);
      }, Failed(a, [done] { done({}, true, true); }, L"查找引用没有完成"),
      waitMs);
}
}  // namespace

bool References(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs, size_t limit,
                std::function<void(std::vector<Loc>, bool)> done) {
  return AskReferences(docs, path, pos, nullptr, waitMs, limit,
                       [done](std::vector<Loc> refs, bool more, bool) { done(std::move(refs), more); });
}

bool ReferencesOf(const std::vector<DocState>& docs, const Loc& at, DWORD waitMs, size_t limit,
                  std::function<void(std::vector<Loc>, bool, bool)> done) {
  return AskReferences(docs, at.path, 0, &at, waitMs, limit, std::move(done));
}

void CancelReferences() {
  if (g_cancel[2]) *g_cancel[2] = true;
}

bool Hierarchy(Hier what, const std::vector<DocState>& docs, const Loc& at, bool around, DWORD waitMs,
               std::function<void(HierAnswer)> done) {
  Ask a;
  if (!Begin(6, docs, at.path, 0, a)) return done({}), false;
  auto out = std::make_shared<HierAnswer>();
  return RunSoon(
      [a, out, what, around, place = at]() mutable {
        if (!a.Open()) return void(out->found = false);
        Maps maps{*a.ws};
        const Lines& home = maps.Of(a.q.file);
        if (!home.Find(place)) return void(out->found = false);
        a.q.pos = home.PosOf(place);
        const hier::Answer r = hier::Ask(what, *a.ws, *a.sema, a.q, around);
        out->more = r.more, out->noBody = r.noBody, out->unresolved = r.unresolved, out->unresolvedNames = r.unresolvedNames;
        for (const hier::Node& n : r.nodes) {
          HierItem i;
          i.candidate = n.candidate, i.via = n.via, i.leaf = n.leaf, i.file = n.file;
          i.at.kind = n.kind, i.at.flags = n.flags, i.at.isDecl = true;
          if (n.in != kNone) {
            i.at.path = a.ws->PathOf(n.in);
            maps.Of(n.in).Fill(i.at, n.name);
            maps.Of(n.in).Preview(i.at);
          }
          i.at.label = n.label, i.container = n.container;
          if (n.in == kNone) i.at.name = n.ident.empty() ? n.label : n.ident;
          i.calls = n.calls;
          for (const Occurrence& s : n.sites) {
            Loc l;
            l.path = a.ws->PathOf(s.file), l.write = s.write;
            const Lines& m = maps.Of(s.file);
            m.Fill(l, s.span);
            m.Preview(l);
            i.sites.push_back(std::move(l));
          }
          out->items.push_back(std::move(i));
        }
      },
      [a, out, done] {
        if (!*a.cancel) done(std::move(*out));
      }, Failed(a, [done] {
        HierAnswer none;
        none.noMemory = true;
        done(std::move(none));
      }, L"查找没有完成"),
      waitMs);
}

void CancelHierarchy() {
  if (g_cancel[6]) *g_cancel[6] = true;
}

bool Work(const std::vector<DocState>& docs, const wstring& path, uint32_t pos, DWORD waitMs,
          std::function<void(const Semantics&, const index::IndexWorkspace&, const Query&)> work, std::function<void(bool)> done) {
  Ask a;
  if (!Begin(7, docs, path, pos, a)) return done(false), false;
  auto ran = std::make_shared<bool>(false);
  return RunSoon([a, ran, work]() mutable { if ((*ran = a.Open())) work(*a.sema, *a.ws, a.q); },
                 [a, ran, done] {
                   g_lastAsk = GetTickCount64();  // (it may have taken a while)
                   if (!*a.cancel) done(*ran);
                 }, Failed(a, [done] { done(false); }),
                 waitMs);
}

void CancelWork() {
  if (g_cancel[7]) *g_cancel[7] = true;
}

bool NoMemory() { return g_noMemory; }

}  // namespace lang::service
