// Rename by meaning, the part on the UI thread: F2 and its input box, the preview over the search view, and the
// changing of the files (rename.h says how the parts go together).
#include "autosave.h"
#include "chrome.h"
#include "editor.h"
#include "explorer.h"
#include "lang/core/index.h"
#include "lang/service.h"
#include "netio.h"
#include "quickpick.h"
#include "refsview.h"
#include "rename.h"
#include "search.h"
#include "workbench.h"

namespace renaming {
namespace index = lang::index;

namespace {
constexpr UINT_PTR kAnim = 1, kIndex = 2;
constexpr float kRow = 22, kFoot = 44;

// The rename under way: from the input box to the last file written. A new F2 takes its place.
struct Run {
  std::weak_ptr<Doc> doc;
  wstring path;
  uint32_t pos = 0;
  uint64_t version = 0;
  Subject s;
  string to;
  string word;  // what is written at `pos`
};
std::shared_ptr<Run> g_run;
wstring g_last;  // how the last one went, as text (test hook)
SideView g_before = SideView::Search;  // what the preview took the place of
bool g_sidebar = true;

void Say(const wstring& last, const wstring& msg, int level = 0) {
  g_last = last + L": " + msg;
  g_wb->Notify(msg, level);
}

View* Preview(bool make) { return g_wb->search->RenamePreview(make); }

View* OpenPreview() {
  if (!Preview(false)) g_before = g_wb->CurrentSideView(), g_sidebar = g_wb->SidebarVisible();
  g_wb->ShowSideView(SideView::Search, false, false);
  return Preview(true);
}

// The preview goes, and the side bar shows what it did before. (Never from inside of the view: it is gone after this.)
void ClosePreview() {
  RunOnUI([] {
    View* v = Preview(false);
    if (!v || v->Writing()) return;
    const bool shown = g_wb->SidebarVisible() && g_wb->CurrentSideView() == SideView::Search, focus = v->HasFocus();
    g_wb->search->CloseRename();
    if (shown && g_before != SideView::Search) g_wb->ShowSideView(g_before, false, false);
    if (shown && !g_sidebar) g_wb->ToggleSidebar();
    if (focus)
      if (EditorGroup* g = g_wb->ActiveGroup()) g->FocusEditor();
  });
}

wstring Rel(const wstring& p) { return !g_wb->root.empty() && PathUnder(p, g_wb->root) ? PathRel(p, g_wb->root) : p; }

EditorGroup* Showing(const Doc* d) {
  if (g_wb->ActiveGroup() && g_wb->ActiveGroup()->Attached() == d) return g_wb->ActiveGroup();
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (g_wb->Group(i)->Attached() == d) return g_wb->Group(i);
  return nullptr;
}

// An open document: one undo step. "" or why not.
wstring Edit(const DocPtr& d, const File& f, const std::vector<const Place*>& places) {
  if (d->kind != DocKind::Text || !d->sdoc || d->loading) return L"文件不是以文本方式打开的，未修改";
  if (d->readOnly) return L"文件以只读方式打开，未修改";
  EditorGroup* view = Showing(d.get());
  Sci& s = view ? view->sci : HelperSci();
  if (!view) s(SCI_SETDOCPOINTER, 0, d->sdoc);
  const std::string_view cur((const char*)s(SCI_GETCHARACTERPOINTER), (size_t)s(SCI_GETLENGTH));
  bool same = Hash(cur) == f.hash;
  for (const Place* p : places) same = same && (size_t)p->pos + p->len8 <= cur.size() && cur.substr(p->pos, p->len8) == Narrow(p->text);
  if (same) {
    s(SCI_BEGINUNDOACTION);
    for (auto i = places.rbegin(); i != places.rend(); ++i) {
      const string with = Narrow((*i)->with);
      s(SCI_SETTARGETRANGE, (*i)->pos, (*i)->pos + (*i)->len8);
      s(SCI_REPLACETARGET, with.size(), (sptr_t)with.data());
    }
    s(SCI_ENDUNDOACTION);
  }
  if (!view) {
    s(SCI_SETDOCPOINTER, 0, 0);
    if (same) {
      d->version++;
      d->dirty = true;
      autosave::Edited(d.get());
      g_wb->DocChanged(d.get());
    }
  }
  return same ? L"" : L"文件在查找之后有改动，未修改";
}

wstring Done(const Plan& p, const Outcome& o) {
  wstring m = Format(L"已将 %d 处 '%s' 重命名为 '%s'", o.places, p.oldName.c_str(), p.newName.c_str());
  if (o.files > 1) m += Format(L"（%d 个文件", o.files) + (o.unsaved ? Format(L"，其中 %d 个已打开，尚未保存）", o.unsaved) : wstring(L"）"));
  if (o.moved) m += L"，文件已改名为 " + PathName(p.moveTo);
  if (!o.failed.empty()) m += Format(L"。%d 个文件未修改", (int)o.failed.size());
  return m;
}

void Found(std::shared_ptr<Run> run, std::shared_ptr<Plan> plan) {
  if (g_run != run) return;
  View* waiting = Preview(false);
  if (waiting) waiting->Stop();
  if (!plan->refuse.empty()) {
    if (waiting) ClosePreview();
    return Say(L"refused", plan->refuse, 1);
  }
  if (plan->simple) {
    if (waiting) ClosePreview();
    DocPtr d = run->doc.lock();
    if (!d || d->version != run->version) return Say(L"stale", L"查找期间文档有改动，未重命名。请再试一次。", 1);
    Carry(plan, false, nullptr, [plan](Outcome o) {
      if (o.failed.empty()) Say(L"done", Done(*plan, o));
      else Say(L"failed", o.failed[0].second, 1);
    });
    return;
  }
  g_wb->Notify(L"");
  g_last = L"preview";
  View* v = OpenPreview();
  v->Show(std::move(*plan));
  v->Focus();
}

void Begin(std::shared_ptr<Run> run) {
  if (g_run != run) return;
  const wstring what = L"'" + Widen(run->s.name) + L"' → '" + Widen(run->to) + L"'";
  if ((!run->s.local || run->s.wide) && index::Building()) {  // (half an index: half of the places)
    View* v = OpenPreview();
    v->Searching(L"正在等待工作区索引完成…");
    v->Focus();
    return;  // View::Timer goes on
  }
  auto plan = std::make_shared<Plan>();
  const bool later = lang::service::Work(
      g_wb->LangDocs(), run->path, run->pos, 400,
      [plan, to = run->to](const lang::Semantics& sema, const lang::index::IndexWorkspace& ws, const lang::Query& q) { Find(sema, ws, q, to, *plan); },
      [run, plan](bool ok) {
        if (!ok) plan->refuse = L"文件已关闭，未重命名";
        Found(run, plan);
      });
  if (!later) return;
  if (run->s.local && !run->s.wide) return;
  View* v = OpenPreview();
  v->Searching(L"正在查找 " + what);
  v->Focus();
}

void AskName(std::shared_ptr<Run> run, const wstring& initial);

// The references view: what it has found of these lines is somewhere else now, and called something else.
void TellReferences(const Plan& p, const std::vector<int>& files, bool texts) {
  std::map<wstring, const File*> done;
  std::vector<wstring> paths;
  for (int i : files) done[Lower(p.files[i].path)] = &p.files[i], paths.push_back(p.files[i].path);
  g_wb->refs->Renamed(paths, [&](lang::service::Loc& l) {
    const auto it = done.find(Lower(l.path));
    if (it == done.end()) return false;
    int col = l.col16;
    bool any = false;
    for (auto& x : it->second->places) {
      if (x.line != l.line + 1 || !x.on || (x.mark == Mark::Text && !texts)) continue;
      any = true;
      if (l.col16 >= x.col && l.col16 < x.col + x.len) {  // (the name itself; it may be a part of the place)
        const size_t at = x.with.find(p.newName);
        if (Widen(l.name) == p.oldName) l.name = Narrow(p.newName), col += (at == wstring::npos ? 0 : (int)at) - (l.col16 - x.col);
        else if (Widen(l.name) == x.text) l.name = Narrow(x.with);
        l.len16 = (int)Widen(l.name).size();
      } else if (x.col < l.col16) {
        col += (int)x.with.size() - x.len;
      }
    }
    if (any) l.col16 = std::max(0, col);
    return any;
  });
}

void Named(std::shared_ptr<Run> run, const wstring& input) {
  if (g_run != run) return;
  DocPtr d = run->doc.lock();
  if (!d || !d->sdoc) return;
  if (d->version != run->version) return Say(L"stale", L"文档已更改，请重新按 F2。", 1);
  const wstring name = Trim(input);
  const string to = Narrow(name);
  if (to.empty() || to == run->s.name) {
    g_last = L"unchanged";
    return;
  }
  if (const wstring bad = CheckName(run->path, run->s.name, to); !bad.empty()) {
    Say(L"invalid", bad, 1);
    return RunOnUI([run, name] {  // (the box closes now: open it again with what was typed)
      if (g_run == run) AskName(run, name);
    });
  }
  run->to = to;
  Begin(run);
}

void AskName(std::shared_ptr<Run> run, const wstring& initial) {
  const Subject& s = run->s;
  wstring scope = s.unknown  ? L"无法确定声明，列出工作区中的同名标识符供选择，按 Enter 预览"
                  : s.local  ? (s.built ? L"当前作用域和生成的 builder 方法，按 Enter 确认" : s.wide ? L"当前作用域和按名称传参的调用，按 Enter 确认" : L"当前作用域，按 Enter 确认")
                  : s.alias  ? (s.wide ? L"当前文件和使用它的文件，按 Enter 确认" : L"当前文件，按 Enter 确认")
                  : g_wb->root.empty() ? L"当前文件，按 Enter 确认"
                             : L"整个工作区，按 Enter 预览";
  g_wb->quick->OpenInput(L"重命名 " + s.what + L" — " + scope, initial, [run](const wstring& in) { Named(run, in); });
}

// What the name is, then the input box (or `preset`). While the index is being made or brought up to date it can point
// at what files were before: an answer that ends it there is asked for again once the index is done.
void LookAt(std::shared_ptr<Run> run, const wstring& preset) {
  auto told = std::make_shared<bool>(false);
  auto s = std::make_shared<Subject>();
  const bool building = index::Building();
  *told = lang::service::Work(
      g_wb->LangDocs(), run->path, run->pos, 400,
      [s](const lang::Semantics& sema, const lang::index::IndexWorkspace& ws, const lang::Query& q) { Look(sema, ws, q, *s); },
      [run, s, told, preset, building](bool ok) {
        if (*told) g_wb->Notify(L"");
        DocPtr d = run->doc.lock();
        if (g_run != run || !d) return;
        if (!ok) return Say(L"refused", L"此文件不能按语义重命名", 1);
        if (d->version != run->version) return Say(L"stale", L"文档已更改，请重新按 F2。", 1);
        if ((!s->refuse.empty() || s->unknown) && building) {
          g_wb->Notify(L"正在等待工作区索引完成…");
          RunSoon([] {
            for (int i = 0; i < 1200 && index::Building(); i++) Sleep(50);
          }, [run, preset] {
            if (g_run != run) return;
            g_wb->Notify(L"");
            if (index::Building()) return Say(L"refused", L"工作区索引还没有完成，请稍后再重命名。", 1);
            LookAt(run, preset);
          }, 0);
          return;
        }
        if (!s->refuse.empty()) return Say(L"refused", s->refuse, 1);
        EditorGroup* a = g_wb->ActiveGroup();
        if (!a || a->Attached() != d.get()) return;  // (looking at something else by now)
        run->s = std::move(*s);
        g_last = L"asking";
        if (preset.empty()) AskName(run, Widen(run->s.name));
        else Named(run, preset);
      });
  if (*told) g_wb->Notify(L"正在分析符号…");
}
}  // namespace

void Start(EditorGroup* g, intptr_t pos, const wstring& preset) {
  Doc* d = g ? g->Attached() : nullptr;
  if (!d) return;
  if (View* v = Preview(false); v && v->Writing()) return Say(L"busy", L"上一次重命名还在写入文件，请稍候。", 1);
  auto run = std::make_shared<Run>();
  run->doc = g_wb->Share(d), run->path = d->path, run->pos = (uint32_t)pos, run->version = d->version;
  const string text = DocText(d);
  for (size_t i = run->pos; i < text.size() && (isalnum((unsigned char)text[i]) || strchr("_$@#", text[i]) || (unsigned char)text[i] >= 0x80) && text[i]; i++) run->word += text[i];
  g_run = run;
  g_last = L"looking";
  LookAt(run, preset);
}

void Carry(std::shared_ptr<Plan> plan, bool texts, std::shared_ptr<std::atomic<int>> progress, std::function<void(Outcome)> done) {
  auto out = std::make_shared<Outcome>();
  struct Job {
    int file;
    wstring path;
    uint64_t hash;
    std::vector<filereplace::Edit> edits;
    filereplace::Result res;
  };
  auto jobs = std::make_shared<std::vector<Job>>();
  for (int i = 0; i < (int)plan->files.size(); i++) {
    File& f = plan->files[i];
    std::vector<const Place*> on;
    for (auto& p : f.places)
      if (p.on && (p.mark != Mark::Text || texts)) on.push_back(&p);
    if (on.empty() || !f.blocked.empty()) continue;
    if (DocPtr d = g_wb->FindDoc(f.path)) {
      const wstring why = Edit(d, f, on);
      if (why.empty()) out->files++, out->unsaved += d->dirty, out->places += (int)on.size();
      else out->failed.push_back({i, why});
      if (progress) ++*progress;
      continue;
    }
    Job j{i, f.path, f.hash, {}, {}};
    for (const Place* p : on) j.edits.push_back({p->line, p->col, p->len, p->text, p->with});
    jobs->push_back(std::move(j));
  }
  auto finish = [plan, out, jobs, done, texts] {
    for (auto& j : *jobs) {
      if (!j.res.error.empty()) {
        out->failed.push_back({j.file, j.res.error});
        continue;
      }
      out->files++, out->places += j.res.replaced;
      if (DocPtr d = g_wb->FindDoc(j.path); d && !d->dirty) g_wb->ReloadIfChanged(d.get());  // (opened meanwhile)
    }
    if (plan->move && !plan->moveFrom.empty() && out->places) {
      bool changed = true;  // the file itself: only with its new content
      for (auto& [i, why] : out->failed) changed &= !IEq(plan->files[i].path, plan->moveFrom);
      if (changed) out->moved = g_wb->explorer->RenameFile(plan->moveFrom, PathName(plan->moveTo));
    }
    std::sort(out->failed.begin(), out->failed.end());
    std::vector<int> changed;
    std::vector<wstring> written;
    for (int i = 0; i < (int)plan->files.size(); i++) {
      auto& f = plan->files[i];
      if (std::none_of(f.places.begin(), f.places.end(), [&](const Place& p) { return p.on && (p.mark != Mark::Text || texts); }) || !f.blocked.empty()) continue;
      if (std::any_of(out->failed.begin(), out->failed.end(), [&](auto& x) { return x.first == i; })) continue;
      changed.push_back(i);
    }
    for (auto& j : *jobs)
      if (j.res.error.empty()) written.push_back(j.path);
    if (!written.empty() && !g_wb->root.empty()) index::Changed(written), index::Rebuild(g_wb->root);  // (sooner than the folder's watcher says so)
    TellReferences(*plan, changed, texts);
    done(std::move(*out));
  };
  if (jobs->empty()) return finish();
  std::thread([jobs, progress, finish] {
    for (auto& j : *jobs) {
      j.res = filereplace::Write(j.path, j.edits, [&](const string& now) { return Hash(now) == j.hash; });
      if (progress) ++*progress;
    }
    RunOnUI(finish);
  }).detach();
}

// ---------------------------------------------------------------- the preview
void View::Searching(const wstring& what) {
  searching_ = true, applied_ = false;
  busy_ = what;
  plan_ = {};
  rows_.clear();
  sel_ = hoverRow_ = -1, scroll_ = 0;
  layoutW_ = -1;
  SetTimer(hwnd, kAnim, 50, nullptr);
  if (index::Building()) SetTimer(hwnd, kIndex, 200, nullptr);
  Invalidate();
}

void View::Show(Plan p) {
  searching_ = applied_ = false;
  plan_ = std::move(p);
  status_.clear();
  layoutW_ = -1, scroll_ = 0, hoverRow_ = -1;
  Flatten();
  sel_ = rows_.empty() ? -1 : 0;
  Invalidate();
}

void View::Stop() {
  searching_ = false;
  Invalidate();
}

void View::Closing() {
  *life_ = 1;
  if (!searching_) return;
  lang::service::CancelWork();
  g_run.reset();
  g_last = L"cancelled";
}

void View::Resized() {
  layoutW_ = -1;
  Invalidate();
}

int View::Picked(const File& f, int* of) const {
  int n = 0, all = 0;
  for (auto& p : f.places)
    if (Shown(p)) all++, n += p.on && f.blocked.empty();
  if (of) *of = all;
  return n;
}
int View::Picked(int* files, int* of) const {
  int n = 0, fs = 0, all = 0;
  for (auto& f : plan_.files) {
    int a;
    const int k = Picked(f, &a);
    n += k, fs += k > 0, all += a;
  }
  if (files) *files = fs;
  if (of) *of = all;
  return n;
}

void View::Flatten() {
  const Row was = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_] : Row{-1, -1};
  rows_.clear();
  sel_ = -1;
  for (int i = 0; i < (int)plan_.files.size(); i++) {
    const File& f = plan_.files[i];
    int of;
    Picked(f, &of);
    if (!of) continue;
    rows_.push_back({i, -1});
    if (was.file == i) sel_ = (int)rows_.size() - 1;
    if (f.collapsed) continue;
    for (int k = 0; k < (int)f.places.size(); k++) {
      if (!Shown(f.places[k])) continue;
      rows_.push_back({i, k});
      if (was.file == i && was.place == k) sel_ = (int)rows_.size() - 1;
    }
  }
  hoverRow_ = -1;
  layoutW_ = -1;
}

// Lines of at most w: broken after a CJK character or at a space, inside of a word only when it is alone on a line.
static std::vector<wstring> Wrap(const wstring& s, float w, IDWriteTextFormat* f, size_t most) {
  std::vector<wstring> out;
  size_t at = 0;
  while (at < s.size()) {
    size_t n = s.size() - at;
    if (gfx::TextWidth(std::wstring_view(s).substr(at), f) > w) {
      size_t lo = 1, hi = n;
      while (lo < hi) {
        const size_t mid = (lo + hi + 1) / 2;
        if (gfx::TextWidth(std::wstring_view(s).substr(at, mid), f) <= w) lo = mid;
        else hi = mid - 1;
      }
      n = lo;
      size_t b = n;
      while (b > 1 && !(s[at + b] == L' ' || s[at + b - 1] == L' ' || s[at + b - 1] >= 0x2E80 || s[at + b - 1] == L'\\' || s[at + b] >= 0x4E00)) b--;
      if (b > 1) n = b;
      while (n > 1 && at + n < s.size() && wcschr(L"，。：；）、", s[at + n])) n--;
    }
    if (out.size() + 1 == most && at + n < s.size()) {  // (the rest does not fit: an ellipsis is put there)
      out.push_back(s.substr(at));
      break;
    }
    out.push_back(s.substr(at, n));
    at += n;
    while (at < s.size() && s[at] == L' ') at++;
  }
  return out;
}

void View::Lay() {
  if (layoutW_ == W()) return;
  layoutW_ = W();
  float y = 35 + kRow * 2 + 2;
  summaryY_ = y;
  y += 22;
  warnLines_.clear();
  warnY_ = y;
  auto* fs = gfx::Fmt(gfx::Role::UISmall);
  const size_t most = 5;
  for (size_t i = 0; i < plan_.warnings.size() && i < most; i++) {
    const bool rest = i + 1 == most && plan_.warnings.size() > most;
    const wstring w = rest ? Format(L"另有 %d 条警告", (int)(plan_.warnings.size() - i)) : plan_.warnings[i];
    for (auto& l : Wrap(w, std::max(40.f, W() - 48), fs, 3)) warnLines_.push_back({(int)i, l});
  }
  y += warnLines_.size() * 18.f + (warnLines_.empty() ? 0 : 6);
  optY_ = y;
  if (!applied_) {
    if (!plan_.moveFrom.empty()) y += kRow;
    if (plan_.texts) y += kRow;
  }
  listY_ = y + 4;
  scroll_ = std::clamp(scroll_, 0.f, std::max(0.f, rows_.size() * kRow - (H() - kFoot - listY_)));
}

static void CheckBox(Canvas& c, float x, float y, int state, bool enabled) {  // state: 0 off, 1 on, 2 some
  const Theme& t = g_theme;
  if (state && enabled) c.FillRound(x, y, 14, 14, 3, t.accent);
  else c.StrokeRound(x + 0.5f, y + 0.5f, 13, 13, 3, enabled ? Alpha(t.fg, 0.6f) : t.fgDisabled);
  if (state == 1) c.Icon(ic::Check, x + 7, y + 7, enabled ? Hex(0xFFFFFF) : t.fgDisabled, gfx::Role::IconSmall);
  else if (state == 2) c.Fill(x + 3, y + 6, 8, 2, enabled ? Hex(0xFFFFFF) : t.fgDisabled);
}

void View::Paint(Canvas& c) {
  const Theme& t = g_theme;
  auto *f = gfx::Fmt(gfx::Role::UI), *fs = gfx::Fmt(gfx::Role::UISmall);
  Lay();
  c.Fill(0, 0, W(), H(), t.sideBg);
  c.Text(L"重命名预览", 20, 0, W() - 100, 35, t.fgMuted, fs);
  const wchar_t acts[3] = {ic::Refresh, ic::CollapseAll, ic::Close};
  for (int i = 0; i < 3; i++) {
    const float x = W() - 80 + i * 24;
    const bool off = i < 2 && (searching_ || writing_ || applied_);
    if (hover_ == H_Refresh + i && !off) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
    c.Icon(acts[i], x + 10, 17, off || (i == 2 && writing_) ? t.fgDisabled : t.fg);
  }
  if (searching_ || writing_) {
    if (writing_ && total_ > 0) c.Fill(0, 33, W() * std::min(1.f, done_->load() / (float)total_), 2, t.accent);
    else c.Fill(W() * (float)((NowMs() / 8) % 200) / 200.f * 0.8f, 33, W() * 0.2f, 2, t.accent);
  }
  if (searching_) {
    float y = 42;
    for (auto& l : Wrap(busy_, W() - 32, f, 4)) c.Text(l, 20, y, W() - 28, 20, t.fg, f), y += 20;
    c.Text(L"按 Esc 取消", 20, y + 2, W() - 28, 20, t.fgMuted, fs);
    return;
  }
  // what becomes what
  c.Text(plan_.what, 20, 35, W() - 28, kRow, t.fgMuted, f);
  {
    float x = 20;
    const float y = 35 + kRow, right = W() - 8;
    auto seg = [&](const wstring& s, D2D1_COLOR_F bg, bool has, bool strike) {
      const float w = gfx::TextWidth(s, f), vis = std::min(w, right - x);
      if (vis <= 0) return;
      if (has) c.Fill(x, y + 3, vis, kRow - 6, bg);
      c.Text(s, x, y, right - x, kRow, t.fg, f);
      if (strike) c.Line(x, y + kRow / 2 + 0.5f, x + vis, y + kRow / 2 + 0.5f, t.fg);
      x += w;
    };
    seg(plan_.oldName, Alpha(t.gitDeleted, t.dark ? 0.35f : 0.25f), true, true);
    seg(L"  →  ", {}, false, false);
    seg(plan_.newName, Alpha(t.gitAdded, t.dark ? 0.35f : 0.25f), true, false);
  }
  int files, of;
  const int picked = Picked(&files, &of);
  const wstring sum = !status_.empty() ? status_ : Format(L"%d 个文件，已选 %d / %d 处", (int)plan_.files.size(), picked, of);
  c.Text(sum, 20, summaryY_, W() - 28, 20, applied_ ? t.gitModified : t.fgMuted, fs);
  for (size_t i = 0; i < warnLines_.size(); i++) {
    const float y = warnY_ + i * 18;
    if (!i || warnLines_[i - 1].first != warnLines_[i].first) c.Icon(ic::Warning, 28, y + 9, t.gitModified, gfx::Role::IconSmall);
    c.Text(warnLines_[i].second, 40, y, W() - 44, 18, t.fg, fs);
  }
  float y = optY_;
  auto option = [&](int hit, bool on, const wstring& s) {
    if (hover_ == hit) c.Fill(0, y, W(), kRow, t.hover);
    CheckBox(c, 20, y + 4, on, !writing_);
    c.Text(s, 41, y, W() - 47, kRow, t.fg, fs);
    y += kRow;
  };
  if (!applied_) {
    if (!plan_.moveFrom.empty()) option(H_Move, plan_.move, L"文件 " + PathName(plan_.moveFrom) + L" 改名为 " + PathName(plan_.moveTo));
    if (plan_.texts) option(H_Texts, showTexts_, Format(L"列出注释和字符串中的 %d 处", plan_.texts));
  }
  // the places
  const float top = listY_, bottom = H() - kFoot;
  c.PushClip(0, top, W(), std::max(0.f, bottom - top));
  for (int i = std::max(0, (int)(scroll_ / kRow)); i < (int)rows_.size(); i++) {
    y = top + i * kRow - scroll_;
    if (y > bottom) break;
    const Row& r = rows_[i];
    const File& x = plan_.files[r.file];
    if (i == sel_) c.Fill(0, y, W(), kRow, HasFocus() ? t.selected : t.selectedInactive);
    else if (i == hoverRow_) c.Fill(0, y, W(), kRow, t.hover);
    float right = W() - 14;
    auto tag = [&](const wstring& s, D2D1_COLOR_F col) {
      const float w = gfx::TextWidth(s, fs);
      c.Text(s, right - w, y, w + 2, kRow, col, fs);
      right -= w + 8;
    };
    const bool can = x.blocked.empty() && !writing_ && !applied_;
    if (r.place < 0) {
      int all;
      const int n = Picked(x, &all);
      c.Icon(x.collapsed ? ic::ChevronRight : ic::ChevronDown, 12, y + kRow / 2, t.fg, gfx::Role::IconSmall);
      CheckBox(c, 22, y + 4, n == 0 ? 0 : n == all ? 1 : 2, can);
      if (!x.blocked.empty()) tag(L"未修改", t.gitModified);
      else tag(Format(L"%d/%d", n, all), t.fgMuted);
      const wstring name = PathName(x.path);
      c.Text(name, 42, y, right - 42, kRow, x.blocked.empty() ? t.fg : t.fgMuted, f);
      const float dx = 42 + gfx::TextWidth(name, f) + 6;
      const wstring dir = PathParent(Rel(x.path));
      if (!dir.empty() && dx + 10 < right) c.Text(dir, dx, y, right - dx, kRow, t.fgMuted, fs);
      continue;
    }
    const Place& p = x.places[r.place];
    CheckBox(c, 38, y + 4, p.on && x.blocked.empty(), can);
    if (p.mark == Mark::Unsure) tag(L"未确认", t.gitModified);
    else if (p.mark == Mark::Text) tag(p.note, t.fgMuted);
    else if (!p.note.empty()) c.Icon(ic::Warning, right - 6, y + kRow / 2, t.gitModified, gfx::Role::IconSmall), right -= 18;
    const size_t ps = std::min<size_t>(p.pvStart, p.preview.size());
    float tx = 58;
    auto seg = [&](const wstring& s, D2D1_COLOR_F bg, bool has, bool strike) {
      if (s.empty() || tx >= right) return;
      const float w = gfx::TextWidth(s, f), vis = std::min(w, right - tx);
      if (has) c.Fill(tx, y + 3, vis, kRow - 6, bg);
      c.Text(s, tx, y, right - tx, kRow, t.fg, f);
      if (strike) c.Line(tx, y + kRow / 2 + 0.5f, tx + vis, y + kRow / 2 + 0.5f, t.fg);
      tx += w;
    };
    const bool on = p.on && x.blocked.empty();
    wstring before = p.preview.substr(0, ps);
    if (const float most = std::max(20.f, (right - tx) * 0.4f); gfx::TextWidth(before, f) > most &&
        gfx::TextWidth(before + p.preview.substr(ps, p.len) + (p.on ? p.with : L""), f) > right - tx) {  // (the place itself is to be seen)
      size_t lo = 0, hi = before.size();
      while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (gfx::TextWidth(L"…" + before.substr(mid), f) > most) lo = mid + 1;
        else hi = mid;
      }
      if (lo < before.size() && IS_LOW_SURROGATE(before[lo])) lo++;
      before = L"…" + before.substr(lo);
    }
    seg(before, {}, false, false);
    seg(p.preview.substr(ps, p.len), on ? Alpha(t.gitDeleted, t.dark ? 0.35f : 0.25f) : Alpha(Hex(t.edFindMatch), 0.4f), true, on);
    if (on) seg(p.with, Alpha(t.gitAdded, t.dark ? 0.35f : 0.25f), true, false);
    if (ps + p.len < p.preview.size()) seg(p.preview.substr(ps + p.len), {}, false, false);
  }
  c.PopClip();
  vbar_.total = rows_.size() * kRow, vbar_.page = std::max(0.f, bottom - top), vbar_.pos = scroll_;
  vbar_.SetTrack(W() - 10, top, std::max(0.f, bottom - top));
  vbar_.Paint(c);
  // the buttons
  c.Line(0, bottom + 0.5f, W(), bottom + 0.5f, t.border);
  const float by = bottom + 8, half = (W() - 28) / 2;
  const bool can = !writing_ && picked > 0;
  if (!applied_) {
    c.FillRound(10, by, half, 28, 2, can ? hover_ == H_Apply ? t.buttonHover : t.buttonBg : Alpha(t.buttonBg, 0.4f));
    c.Text(writing_ ? L"正在写入…" : L"应用", 10, by, half, 28, can ? t.buttonFg : Alpha(t.buttonFg, 0.6f), f, DWRITE_TEXT_ALIGNMENT_CENTER);
  }
  const float cx = applied_ ? 10 : 18 + half, cw = applied_ ? W() - 20 : half;
  if (hover_ == H_Cancel && !writing_) c.FillRound(cx, by, cw, 28, 2, t.hover);
  c.StrokeRound(cx + 0.5f, by + 0.5f, cw - 1, 27, 2, t.inputBorder);
  c.Text(applied_ ? L"关闭" : L"取消", cx, by, cw, 28, writing_ ? t.fgDisabled : t.fg, f, DWRITE_TEXT_ALIGNMENT_CENTER);
}

int View::HitAt(float x, float y, int* row) const {
  *row = -1;
  if (y >= 4 && y < 30)
    for (int i = 0; i < 3; i++)
      if (const float ax = W() - 80 + i * 24; x >= ax - 1 && x < ax + 21) return H_Refresh + i;
  if (searching_) return H_None;
  if (y >= warnY_ && y < warnY_ + warnLines_.size() * 18.f) {
    *row = warnLines_[(int)((y - warnY_) / 18)].first;
    return H_Warn;
  }
  if (!applied_ && y >= optY_) {
    float o = optY_;
    if (!plan_.moveFrom.empty()) {
      if (y < o + kRow) return H_Move;
      o += kRow;
    }
    if (plan_.texts && y >= o && y < o + kRow) return H_Texts;
  }
  const float bottom = H() - kFoot;
  if (y >= bottom) {
    if (y < bottom + 8 || y >= bottom + 36 || x < 10 || x >= W() - 10) return H_None;
    return applied_ || x >= W() / 2 ? H_Cancel : H_Apply;
  }
  if (y >= listY_) {
    const int i = (int)((y - listY_ + scroll_) / kRow);
    if (i >= 0 && i < (int)rows_.size()) return *row = i, H_Row;
  }
  return H_None;
}

bool View::OnCheck(int row, float x) const {
  const float a = rows_[row].place < 0 ? 22.f : 38.f;
  return x >= a - 3 && x < a + 18;
}

void View::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) scroll_ = (float)vbar_.pos, Invalidate();
    return;
  }
  int row;
  const int h = HitAt(x, y, &row), r = h == H_Row || h == H_Warn ? row : -1;
  if (h == hover_ && r == hoverAt_) return;
  hover_ = h, hoverAt_ = r, hoverRow_ = h == H_Row ? r : -1;
  if (h == H_Warn) ShowTip(hwnd, [&] {
    wstring all = plan_.warnings[row];
    if (row == 4)
      for (size_t i = 5; i < plan_.warnings.size() && i < 20; i++) all += L"\n" + plan_.warnings[i];
    return all;
  }());
  else if (h == H_Refresh) ShowTip(hwnd, L"重新查找");
  else if (h == H_Collapse) ShowTip(hwnd, L"全部折叠");
  else if (h == H_Close) ShowTip(hwnd, L"关闭 (Esc)");
  else if (h == H_Apply) ShowTip(hwnd, L"应用 (Ctrl+Enter)");
  else if (h == H_Move) ShowTip(hwnd, plan_.moveFrom + L"\n→ " + plan_.moveTo);
  else if (h == H_Row) {
    const File& f = plan_.files[rows_[row].file];
    if (rows_[row].place < 0) ShowTip(hwnd, f.path + (f.blocked.empty() ? L"" : L"\n" + f.blocked));
    else {
      const Place& p = f.places[rows_[row].place];
      ShowTip(hwnd, Format(L"第 %d 行，第 %d 列", p.line, p.col + 1) + (p.note.empty() ? L"" : L"：" + p.note) + L"\n" + p.preview);
    }
  } else HideTip();
  Invalidate();
}

void View::MouseLeave() {
  hover_ = H_None, hoverRow_ = -1;
  HideTip();
  Invalidate();
}

void View::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  if (b != 0) return;
  SetFocus(hwnd);
  HideTip();
  if (!searching_ && vbar_.Down(x, y)) {
    if (vbar_.dragging) Capture(true);
    scroll_ = (float)vbar_.pos;
    return Invalidate();
  }
  int row;
  const int h = HitAt(x, y, &row);
  if (h != H_Row) return Click(h);
  sel_ = row;
  if (OnCheck(row, x)) Toggle(row);
  else if (rows_[row].place < 0) {
    plan_.files[rows_[row].file].collapsed ^= true;
    Flatten();
  } else Open(row, dbl);
  Invalidate();
}

void View::MouseUp(float, float, int, unsigned) {
  if (!vbar_.dragging) return;
  vbar_.Up();
  Capture(false);
  Invalidate();
}

void View::Wheel(float n, bool horizontal, unsigned) {
  if (horizontal || searching_) return;
  Lay();
  scroll_ = std::clamp(scroll_ - n * 66, 0.f, std::max(0.f, rows_.size() * kRow - (H() - kFoot - listY_)));
  Invalidate();
}

void View::Click(int h) {
  if (h == H_Close || h == H_Cancel) {
    if (!writing_) {
      if (!searching_ && !applied_) g_last = L"cancelled";
      ClosePreview();
    }
    return;
  }
  if (writing_ || searching_) return;
  if (h == H_Collapse) {
    for (auto& f : plan_.files) f.collapsed = true;
    Flatten();
  } else if (applied_) {
    return;
  } else if (h == H_Refresh) {
    DocPtr d = g_run ? g_run->doc.lock() : nullptr;
    const string old = g_run ? g_run->s.name : string(), word = g_run && !g_run->word.empty() ? g_run->word : old;  // (what is written there)
    // (another F2 since, given up at its input box: this preview is not of that one)
    if (!d || Widen(g_run->to) != plan_.newName || Widen(old) != plan_.oldName || DocText(d.get()).compare(g_run->pos, word.size(), word) != 0) return Say(L"stale", L"光标所在的文件已更改或关闭，请重新按 F2。", 1);
    g_run->version = d->version;
    return Begin(g_run);
  } else if (h == H_Texts) {
    showTexts_ ^= true;
    if (!showTexts_)
      for (auto& f : plan_.files)
        for (auto& p : f.places)
          if (p.mark == Mark::Text) p.on = false;
    Flatten();
  } else if (h == H_Move) {
    plan_.move ^= true;
  } else if (h == H_Apply) {
    return Apply();
  }
  Invalidate();
}

void View::Toggle(int row) {
  if (writing_ || applied_ || row < 0 || row >= (int)rows_.size()) return;
  File& f = plan_.files[rows_[row].file];
  if (!f.blocked.empty()) return;
  if (rows_[row].place >= 0) {
    f.places[rows_[row].place].on ^= true;
  } else {  // first the certain ones, then all, then none
    int all;
    const int n = Picked(f, &all);
    bool sure = false;
    for (auto& p : f.places) sure |= p.mark == Mark::Sure && !p.on;
    for (auto& p : f.places)
      if (Shown(p)) p.on = n == all ? false : sure ? p.on || p.mark == Mark::Sure : true;
  }
  Invalidate();
}

void View::Open(int row, bool focus) {
  const File& f = plan_.files[rows_[row].file];
  const Place* p = rows_[row].place < 0 ? nullptr : &f.places[rows_[row].place];
  const int line = p ? p->line : -1, col = p ? p->col + 1 : -1, len = p ? p->len : 0;
  if (!g_wb->OpenFile(f.path, -1, -1, -1, focus)) return;
  if (EditorGroup* g = g_wb->ActiveGroup(); g && p) g->GotoLine(line, col, len, focus);
  if (!focus) Focus();
}

void View::Next(int dir) {
  const int n = (int)rows_.size();
  if (searching_ || writing_) return;
  for (int i = 1, at = sel_ < 0 && dir < 0 ? 0 : sel_; i <= n; i++) {
    at = (at + dir + n) % n;
    if (rows_[at].place < 0) {
      if (!plan_.files[rows_[at].file].collapsed) continue;
      const int file = rows_[at].file;  // (its places are not listed: they are now)
      plan_.files[file].collapsed = false;
      Flatten();
      for (at = 0; rows_[at].file != file;) at++;
      if (dir > 0) at++;
      else
        while (at + 1 < (int)rows_.size() && rows_[at + 1].file == file) at++;
    }
    sel_ = at;
    EnsureVisible(at);
    Open(at, !HasFocus());
    return;
  }
}

void View::EnsureVisible(int row) {
  if (row < 0) return;
  Lay();
  const float page = H() - kFoot - listY_, y = row * kRow;
  if (y < scroll_) scroll_ = y;
  else if (y + kRow > scroll_ + page) scroll_ = std::max(0.f, y + kRow - page);
  Invalidate();
}

bool View::KeyDown(UINT vk, unsigned mods) {
  if (vk == VK_ESCAPE) return Click(H_Close), true;
  if (searching_) return false;
  if (vk == VK_RETURN && mods & MOD_CTRL_) return Click(H_Apply), true;
  if (mods & (MOD_CTRL_ | MOD_ALT_) || rows_.empty()) return false;
  const int last = (int)rows_.size() - 1, page = std::max(1, (int)((H() - kFoot - listY_) / kRow) - 1);
  switch (vk) {
    case VK_UP: sel_ = std::max(0, sel_ - 1); break;
    case VK_DOWN: sel_ = std::min(last, sel_ + 1); break;
    case VK_PRIOR: sel_ = std::max(0, sel_ - page); break;
    case VK_NEXT: sel_ = std::min(last, sel_ + page); break;
    case VK_HOME: sel_ = 0; break;
    case VK_END: sel_ = last; break;
    case VK_SPACE: Toggle(sel_); break;
    case VK_RETURN:
      if (sel_ >= 0) Open(sel_, true);
      return true;
    case VK_LEFT:
      if (sel_ < 0) break;
      if (rows_[sel_].place >= 0) {
        while (sel_ > 0 && rows_[sel_].place >= 0) sel_--;
      } else {
        plan_.files[rows_[sel_].file].collapsed = true;
        Flatten();
      }
      break;
    case VK_RIGHT:
      if (sel_ >= 0 && rows_[sel_].place < 0) {
        plan_.files[rows_[sel_].file].collapsed = false;
        Flatten();
      }
      break;
    default: return false;
  }
  EnsureVisible(sel_);
  return true;
}

void View::Timer(UINT_PTR id) {
  if (id == kAnim) {
    if (!searching_ && !writing_) KillTimer(hwnd, kAnim);
    Invalidate();
  } else if (id == kIndex) {
    if (index::Building()) return;
    KillTimer(hwnd, kIndex);
    if (searching_ && g_run) Begin(g_run);
  }
}

void View::Apply() {
  if (writing_ || applied_ || searching_) return;
  int files;
  if (!Picked(&files)) return Say(L"nothing", L"没有选中要重命名的位置。", 1);
  writing_ = true;
  total_ = files;
  *done_ = 0;
  hover_ = H_None;
  SetTimer(hwnd, kAnim, 50, nullptr);
  Invalidate();
  g_last = L"writing";
  auto plan = std::make_shared<Plan>(plan_);
  Carry(plan, showTexts_, done_, [this, life = life_, plan](Outcome o) {
    const wstring msg = Done(*plan, o);
    Say(o.failed.empty() ? L"done" : L"partly", msg, o.failed.empty() ? 0 : 1);
    if (*life) return;
    writing_ = false;
    if (o.failed.empty()) return ClosePreview();
    // what was not changed stays listed, with why
    applied_ = true;
    std::vector<File> left;
    for (auto& [i, why] : o.failed) {
      plan_.files[i].blocked = why;
      left.push_back(std::move(plan_.files[i]));
    }
    plan_.files = std::move(left);
    plan_.warnings.clear();
    for (auto& f : plan_.files) plan_.warnings.push_back(Rel(f.path) + L"：" + f.blocked);
    status_ = Format(L"已重命名 %d 处，以下 %d 个文件未修改", o.places, (int)plan_.files.size());
    scroll_ = 0;
    Flatten();
    Invalidate();
  });
}

// ---------------------------------------------------------------- test hooks
wstring View::State() const {
  int files, of;
  const int n = Picked(&files, &of);
  wstring s = Format(L"%s files=%d/%d picked=%d/%d texts=%d%s ms=%d", searching_ ? L"searching" : writing_ ? L"writing" : applied_ ? L"applied" : L"ready", files,
                     (int)plan_.files.size(), n, of, plan_.texts, showTexts_ ? L" (shown)" : L"", plan_.ms);
  if (searching_) return s + L" " + busy_;
  s += L" | " + plan_.what + L" | " + plan_.oldName + L" -> " + plan_.newName;
  if (!status_.empty()) s += L"\nstatus: " + status_;
  for (auto& w : plan_.warnings) s += L"\nwarn: " + w;
  if (!plan_.moveFrom.empty()) s += Format(L"\nmove[%c] %s -> %s", plan_.move ? L'x' : L' ', Rel(plan_.moveFrom).c_str(), Rel(plan_.moveTo).c_str());
  for (int i = 0; i < (int)plan_.files.size(); i++) {
    const File& f = plan_.files[i];
    int all;
    const int k = Picked(f, &all);
    if (!all) continue;
    s += Format(L"\nfile %d [%c] %s%s", i, k == 0 ? L' ' : k == all ? L'x' : L'-', Rel(f.path).c_str(), f.collapsed ? L" (collapsed)" : L"");
    if (!f.blocked.empty()) s += L" blocked: " + f.blocked;
    for (int j = 0; j < (int)f.places.size(); j++) {
      const Place& p = f.places[j];
      if (!Shown(p)) continue;
      s += Format(L"\n  %d.%d [%c] %d:%d %s%s %s => %s", i, j, p.on && f.blocked.empty() ? L'x' : L' ', p.line, p.col + 1, p.mark == Mark::Sure ? L"sure" : p.mark == Mark::Unsure ? L"unsure" : L"text",
                  p.decl ? L" decl" : L"", p.text.c_str(), p.with.c_str());
      if (!p.note.empty()) s += L" ; " + p.note;
    }
  }
  return s;
}

wstring View::Do(const wstring& op, const wstring& arg) {
  if (op == L"toggle") {  // <file>[.<place>]
    const size_t dot = arg.find(L'.');
    const Row want{_wtoi(arg.c_str()), dot == wstring::npos ? -1 : _wtoi(arg.c_str() + dot + 1)};
    if (want.file < 0 || want.file >= (int)plan_.files.size() || want.place >= (int)plan_.files[want.file].places.size()) return L"no such row";
    plan_.files[want.file].collapsed = false;
    Flatten();
    for (int i = 0; i < (int)rows_.size(); i++)
      if (rows_[i].file == want.file && rows_[i].place == want.place) return Toggle(i), L"ok";
    return L"not listed";
  }
  if (op == L"texts" || op == L"move") {
    if ((op == L"texts" ? showTexts_ : plan_.move) != (arg == L"1")) Click(op == L"texts" ? H_Texts : H_Move);
    return L"ok";
  }
  if (op == L"apply") return Click(H_Apply), L"ok";
  if (op == L"cancel") return Click(H_Close), L"ok";
  if (op == L"refresh") return Click(H_Refresh), L"ok";
  if (op == L"collapse") return Click(H_Collapse), L"ok";
  if (op == L"key") {  // <vk> [mods: 1 ctrl, 2 shift, 4 alt]
    int vk = 0, mods = 0;
    swscanf_s(arg.c_str(), L"%d %d", &vk, &mods);
    const bool took = KeyDown((UINT)vk, (unsigned)mods);
    return Format(L"%s sel=%d", took ? L"ok" : L"not taken", sel_);
  }
  if (op == L"click" || op == L"dblclick") {
    float x = 0, y = 0;
    swscanf_s(arg.c_str(), L"%f %f", &x, &y);
    MouseDown(x, y, 0, 0, op == L"dblclick");
    MouseUp(x, y, 0, 0);
    return L"ok";
  }
  if (op == L"rows") {
    Lay();
    return Format(L"rows=%d sel=%d top=%.0f scroll=%.0f size=%.0fx%.0f opt=%.0f focus=%d", (int)rows_.size(), sel_, listY_, scroll_, W(), H(), optY_, (int)HasFocus());
  }
  return L"unknown rename op";
}

bool Step(int dir) {
  View* v = Preview(false);
  if (!v || !g_wb->SidebarVisible() || g_wb->CurrentSideView() != SideView::Search) return false;
  v->Next(dir);
  return true;
}

wstring Remote(const wstring& op, const wstring& arg) {
  if (op == L"last") return g_last;
  if (op == L"start") {  // the name at the caret of the active editor, without the input box
    EditorGroup* g = g_wb->ActiveGroup();
    if (!g || !g->Current()) return L"no document";
    if (Doc* d = g->Current(); d != g->Attached() || d->kind != DocKind::Text || d->readOnly) {
      g_last = L"not here";
      g->RenameSymbol();  // (says why)
      return g_last;
    }
    Start(g, g->CaretPos(), arg);
    return g_last;
  }
  View* v = Preview(false);
  if (op == L"state") return v ? v->State() : L"none; last " + g_last;
  return v ? v->Do(op, arg) : L"no preview";
}
}  // namespace renaming
