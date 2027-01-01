#include "diffseq.h"

#include "commands.h"
#include "diffview.h"
#include "doc.h"
#include "editor.h"
#include "foldercmp.h"
#include "imagecmp.h"
#include "review.h"
#include "scm.h"
#include "workbench.h"

namespace diffseq {
namespace {
struct Armed {  // the first press at an end
  const Doc* doc = nullptr;
  uint64_t version = 0;
  int dir = 0;
} g_armed;
wstring g_landKey;  // the comparison being opened, and the end to start at
int g_landDir = 0;
wstring g_lastKey, g_lastPath;  // the file last gone to
std::vector<wstring> g_missed;  // those gone to that never came up (too large, deleted meanwhile)

bool InReview(const Doc* d) { return d->diffReview || (d->kind == DocKind::ImageCmp && imgcmp::Key(d).starts_with(L"img:review:")); }
// The file a review's tab is about
wstring PathOf(const Doc* d) {
  if (d->kind != DocKind::ImageCmp) return d->diffPath;
  wstring k = imgcmp::Key(d).substr(11);
  if (size_t n = k.find_first_not_of(L"0123456789"); n && n != wstring::npos && k[n] == L':') k = k.substr(n + 1);
  for (auto& e : review::Entries())
    if (IEq(e.path, k)) return e.path;
  return k;
}

bool NearReview(const wstring& key, int dir, Step& out) {
  // review:[<checkpoint>:]<path>: the list is about the one compared with now
  wstring cur = key.substr(7), tag;
  if (size_t n = cur.find_first_not_of(L"0123456789"); n && n != wstring::npos && cur[n] == L':') tag = cur.substr(0, n + 1), cur = cur.substr(n + 1);
  if (const uint64_t cp = review::Compared(); tag != (cp ? std::to_wstring(cp) + L":" : L"")) return false;
  std::vector<wstring> items;
  std::vector<const review::Entry*> es;
  for (auto& e : review::Entries())
    if (e.hasBase && (!e.noText || (imgcmp::Comparable(e.path) && e.binary))) items.push_back(Lower(e.path)), es.push_back(&e);
  int i = Near(items, cur, dir, ByPath);
  if (i < 0) return false;
  wstring path = es[i]->path;
  out.name = PathName(path), out.path = path, out.key = L"review:" + tag + Lower(path);
  out.index = i + 1, out.total = (int)items.size();
  out.open = [path] { g_wb->OpenReviewDiff(path); };
  return true;
}

// Two versions of an image are walked to as well: the key of that tab is "img:" and the key a text diff would have
wstring KeyOf(const Doc* d) {
  if (!d) return {};
  if (d->kind != DocKind::ImageCmp) return d->diffKey;
  wstring k = imgcmp::Key(d);
  return k.starts_with(L"img:") ? k.substr(4) : k;
}

bool Find(const wstring& key, int dir, Step& out) {
  if (key.empty() || !g_wb) return false;
  if (key.starts_with(L"review:")) return NearReview(key, dir, out);
  if (key.starts_with(L"foldercmp:")) return g_wb->folderCmp->NearDiff(key, dir, out);
  return g_wb->scm->NearDiff(key, dir, out);
}

// The same, past the files that could not be opened a moment ago: going to them again would never lead on
bool Next(const wstring& key, int dir, Step& out) {
  if (!Find(key, dir, out)) return false;
  auto missed = [](const wstring& k) { return k == g_landKey || std::find(g_missed.begin(), g_missed.end(), k) != g_missed.end(); };
  for (int n = out.total; missed(out.key); n--)
    if (!n || !Find(wstring(out.key), dir, out)) return false;
  return true;
}

void Open(const Step& s, int dir) {
  g_armed = {};
  if (!g_landKey.empty()) g_missed.push_back(g_landKey);
  g_landKey = s.key, g_landDir = dir;
  g_lastKey = s.key, g_lastPath = s.path;
  // (posted: opening replaces the tab whose view is running this)
  RunOnUI([open = s.open] { open(); });
}

wstring KeyText(int dir) { return dir > 0 ? L"F7" : L"Shift+F7"; }
}  // namespace

bool AtEnd(Doc* d, uint64_t version, int dir, bool now) {
  if (!d) return false;
  Step s;
  if (!Next(KeyOf(d), dir, s)) {
    Step other;
    if (Find(KeyOf(d), -dir, other))  // (one of several files: say why it starts over)
      g_wb->Notify(dir > 0 ? L"已是最后一个文件，回到此文件的第一处更改。" : L"已是第一个文件，回到此文件的最后一处更改。");
    g_armed = {};
    return false;
  }
  if (now || (g_armed.doc == d && g_armed.version == version && g_armed.dir == dir)) return Open(s, dir), true;
  g_armed = {d, version, dir};
  g_wb->Notify((dir > 0 ? L"已是最后一处更改，再按 " : L"已是第一处更改，再按 ") + KeyText(dir) + (dir > 0 ? L" 转到下一个文件: " : L" 转到上一个文件: ") +
               s.name + Format(L" (%d/%d)", s.index, s.total));
  return true;
}

bool Go(Doc* d, int dir) {
  Step s;
  if (!d || !Find(KeyOf(d), dir, s)) return false;
  Open(s, dir);
  return true;
}

// (git's own text of a binary file has no path, only its title)
static bool OfLast(const Doc* d) {
  return !g_lastPath.empty() && (IEq(d->path, g_lastPath) || IEq(d->diffPath, g_lastPath) || (d->path.empty() && d->diffPath.empty() && IStarts(d->title, PathName(g_lastPath))));
}

void Shown(const Doc* d) {
  if (!d || g_landKey.empty() || (d->kind == DocKind::Diff && d->sideBySide)) return;  // (Landing)
  if (d->kind == DocKind::ImageCmp ? KeyOf(d) == g_landKey : OfLast(d)) g_landKey.clear(), g_missed.clear();
}

bool Reached(const Doc* d) {
  if (d && d->kind == DocKind::ImageCmp) {
    Step s;
    const wstring key = KeyOf(d);
    return Find(key, 1, s) || Find(key, -1, s);
  }
  if (!d || g_lastKey.empty() || (d->kind == DocKind::Text && !d->path.empty())) return false;
  return OfLast(d);
}

void GoOn(Doc* d, int dir) {
  if (!Reached(d)) return;
  Step s;
  if (Next(d->kind == DocKind::ImageCmp ? KeyOf(d) : g_lastKey, dir, s)) Open(s, dir);
  else g_wb->Notify(dir > 0 ? L"已是最后一个文件。" : L"已是第一个文件。");
}

int Landing(const Doc* d) {
  if (!d || g_landKey.empty() || d->diffLoading || d->diffKey != g_landKey) return 0;
  g_landKey.clear(), g_missed.clear();
  return g_landDir;
}

int Near(const std::vector<wstring>& items, const wstring& cur, int dir, const std::function<bool(const wstring&, const wstring&)>& less) {
  int n = (int)items.size();
  auto it = std::find(items.begin(), items.end(), cur);
  int i;
  if (it != items.end()) i = (int)(it - items.begin()) + dir;
  else {
    int after = 0;
    while (after < n && less(items[after], cur)) after++;
    i = dir > 0 ? after : after - 1;
  }
  return i >= 0 && i < n ? i : -1;
}

bool ByPath(const wstring& a, const wstring& b) {
  auto c = [](wchar_t x) { return x == L'\\' ? L'/' : x; };
  return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [&](wchar_t x, wchar_t y) { return c(x) < c(y); });
}

bool ByTree(const wstring& a, const wstring& b) {
  auto pa = Split(a, L'\\'), pb = Split(b, L'\\');
  for (size_t i = 0; i < pa.size() && i < pb.size(); i++) {
    bool fa = i + 1 == pa.size(), fb = i + 1 == pb.size();
    if (fa != fb) return fb;
    if (pa[i] != pb[i]) return pa[i] < pb[i];
  }
  return pa.size() < pb.size();
}

void Install() {
  g_diffExtraActions = [before = g_diffExtraActions](const Doc* d) {
    std::vector<DiffExtraAction> out = before ? before(d) : std::vector<DiffExtraAction>{};
    if (!out.empty() || !d || !g_wb) return out;
    const wstring key = d->diffKey;
    if (int v = g_wb->scm->ViewedState(key); v >= 0) {
      if (v != 1)
        out.push_back({L"已看过", L"标记为已看过，并转到下一个没看过的文件 (Ctrl+Alt+Y)", [] { cmds::Run(L"diff.markViewed"); }});
      else out.push_back({L"取消已看过", L"把这个文件重新标为没看过", [key] { g_wb->scm->SetViewed(key, false, nullptr); }});
    } else if (d->diffReview) {
      out.push_back({L"接受", L"接受此文件的更改，并转到下一个文件 (Ctrl+Alt+Y)", [] { cmds::Run(L"diff.markViewed"); }});
    }
    return out;
  };
  auto in = [] {
    EditorGroup* g = g_wb->ActiveGroup();
    Doc* d = g ? g->Current() : nullptr;
    return d && (g->DiffActive() || d->kind == DocKind::ImageCmp) && (InReview(d) || g_wb->scm->ViewedState(KeyOf(d)) >= 0);
  };
  cmds::Add(L"diff.markViewed", L"差异: 标记为已看过 / 接受，并转到下一个文件", L"Ctrl+Alt+Y", [] {
    EditorGroup* g = g_wb->ActiveGroup();
    Doc* d = g ? g->Current() : nullptr;
    if (!d || !(g->DiffActive() || d->kind == DocKind::ImageCmp)) return;
    Step s;
    const wstring key = KeyOf(d);
    bool more = Next(key, 1, s);  // (before it leaves the list)
    auto next = [more, s, key] {
      EditorGroup* g = g_wb->ActiveGroup();
      if (!g || KeyOf(g->Current()) != key) return;  // (another tab was gone to while git was asked)
      if (more) Open(s, 1);
      else g_wb->Notify(L"这是列表中的最后一个文件。");
    };
    if (InReview(d)) {
      review::Accept(PathOf(d));
      return next();
    }
    g_wb->scm->SetViewed(key, true, next);
  }, in);
}
}  // namespace diffseq
