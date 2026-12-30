// See refsview.h.
#include "refsview.h"

#include "chrome.h"
#include "editor.h"
#include "files.h"
#include "lang/core/index.h"
#include "lang/place.h"
#include "languages.h"
#include "quickpick.h"
#include "workbench.h"

using lang::DeclKind;
using lang::service::Hier;
using lang::service::HierAnswer;
using lang::service::HierItem;
using lang::service::Lines;

namespace {
enum : UINT_PTR { kTimerSync = 1, kTimerAnim = 2, kTimerIndex = 3 };
enum Menu { kOpen = 1, kDismiss, kCopyPath, kDecl, kSite, kRootCalls, kRootTypes, kFindRefs };
constexpr size_t kLimit = 5000;      // references of one question
constexpr size_t kHistory = 12;      // symbols remembered
constexpr size_t kKeptEntries = 12000;  // references kept for all of them; those of the oldest are asked for again
constexpr DWORD kWait = 40;          // a hierarchy level that comes within this is shown at once

const wchar_t* const kModes[3] = {L"引用", L"调用", L"类型"};
const Hier kLevels[4] = {Hier::Incoming, Hier::Outgoing, Hier::Derived, Hier::Bases};

D2D1_COLOR_F KindColor(sym::Kind k) {  // (as in the outline)
  const bool dk = g_theme.dark;
  switch (k) {
    case sym::Kind::Function:
    case sym::Kind::Method: return Hex(dk ? 0xB180D7 : 0x652D90);
    case sym::Kind::Class:
    case sym::Kind::Enum:
    case sym::Kind::Struct:
    case sym::Kind::Type: return Hex(dk ? 0xEE9D28 : 0xD67E00);
    case sym::Kind::Interface:
    case sym::Kind::Field:
    case sym::Kind::Variable: return Hex(dk ? 0x75BEFF : 0x007ACC);
    default: return g_theme.fgMuted;
  }
}

bool Readable(const Doc* d) { return d && d->kind == DocKind::Text && d->sdoc && !d->loading; }
std::shared_ptr<Lines> LinesOf(Doc* d) { return std::make_shared<Lines>(std::make_shared<const string>(DocText(d))); }
bool SamePlace(const lang::service::Loc& a, const lang::service::Loc& b) {
  return a.line == b.line && a.col16 == b.col16 && a.name == b.name && IEq(a.path, b.path);
}
bool Indexing() { return fileindex::Building() || lang::index::Building(); }
wstring Quoted(const wstring& s) { return L"“" + (s.size() > 60 ? s.substr(0, 60) + L"…" : s) + L"”"; }

// The place of the caret (or of the name it is on) in the active editor.
bool CaretPlace(lang::service::Loc& l) {
  EditorGroup* g = g_wb->ActiveGroup();
  Doc* d = g ? g->Current() : nullptr;
  if (!Readable(d) || d->path.empty() || g->Attached() != d) return false;
  const auto lines = LinesOf(d);
  const string& t = *lines->text;
  auto word = [&](size_t i) { return isalnum((unsigned char)t[i]) || t[i] == '_' || t[i] == '$' || (unsigned char)t[i] >= 0x80; };
  size_t a = std::min((size_t)g->CaretPos(), t.size()), b = a;
  while (a && word(a - 1)) a--;
  while (b < t.size() && word(b)) b++;
  l = {};
  l.path = d->path;
  lines->Fill(l, {(uint32_t)a, (uint32_t)(b - a)});
  return true;
}
}  // namespace

RefsView::RefsView() = default;
RefsView::~RefsView() { *alive_ = false; }

bool RefsView::CreateView(HWND parent) { return Create(parent); }

void RefsView::Resized() {
  LayoutChips();
  ClampScroll();
}

void RefsView::FocusList() {
  if (sel_ < 0 && !rows_.empty()) Select(0);
  Focus();
  Invalidate();
}

LRESULT RefsView::Message(UINT msg, WPARAM wp, LPARAM, bool& handled) {
  handled = false;
  if (msg == WM_SHOWWINDOW) {
    if (wp) {
      SyncDocs();
      Load();
    } else if (busy_ && mode_ != Mode::Refs) {
      Stop();  // nobody looks at it: asked again when the view comes back
    }
  }
  return 0;
}

// ---------------------------------------------------------------- the symbols
void RefsView::SetCurrent(SymbolPtr s) {
  Stop();
  if (!asking_.empty()) lang::service::CancelReferences();  // (what is asked now replaces it)
  asking_.clear();
  cur_ = std::move(s);
  std::erase_if(history_, [&](const SymbolPtr& o) { return o == cur_ || (cur_ && o->word == cur_->word && SamePlace(o->origin, cur_->origin)); });
  if (cur_) history_.insert(history_.begin(), cur_);
  if (history_.size() > kHistory) history_.resize(kHistory);
  size_t kept = 0;
  for (auto& o : history_) {
    kept += o->count;
    if (o == cur_ || kept <= kKeptEntries) continue;
    o->files.clear(), o->refs = State::None;
  }
  seen_.clear();
  landing_.reset();
  sel_ = hover_ = -1, scroll_ = 0;
  SyncDocs();
  Flatten();
}

void RefsView::Clear() {
  Stop();
  lang::service::CancelReferences();
  asking_.clear();
  cur_.reset();
  history_.clear();
  seen_.clear();
  landing_.reset();
  sel_ = hover_ = -1, scroll_ = 0;
  Flatten();
}

void RefsView::SetRefs(Symbol& s, std::vector<Loc> refs, bool more) {
  s.files.clear();
  s.more = more, s.refs = State::Ready, s.stale = false;
  std::unordered_map<wstring, size_t> at;
  const wstring home = Lower(!s.sides[0].empty() ? s.sides[0] : !s.origin.path.empty() ? s.origin.path : refs.empty() ? L"" : refs[0].path);  // (the file it was asked in comes first)
  for (Loc& l : refs) {
    auto [it, fresh] = at.try_emplace(Lower(l.path), s.files.size());
    if (fresh) s.files.push_back({l.path});
    if (l.pvStart < 0) {  // (from somewhere else: the name's first place in the line)
      const size_t p = l.name.empty() ? string::npos : l.preview.find(l.name);
      l.pvStart = p == string::npos ? 0 : (int)Widen(l.preview.substr(0, p)).size();
    }
    s.files[it->second].refs.push_back({std::move(l)});
  }
  std::sort(s.files.begin(), s.files.end(), [&](const File& a, const File& b) {
    const wstring x = Lower(a.path), y = Lower(b.path);
    return (x == home) != (y == home) ? x == home : x < y;
  });
  for (File& f : s.files) {
    std::stable_sort(f.refs.begin(), f.refs.end(), [](const Entry& a, const Entry& b) { return std::pair{a.at.line, a.at.col16} < std::pair{b.at.line, b.at.col16}; });
    f.refs.erase(std::unique(f.refs.begin(), f.refs.end(), [](const Entry& a, const Entry& b) { return a.at.line == b.at.line && a.at.col16 == b.at.col16; }), f.refs.end());
  }
  s.count = 0;
  for (File& f : s.files) s.count += (int)f.refs.size();
}

void RefsView::Asking(const wstring& word) {
  asking_ = word;
  if (!word.empty()) Stop();
  indexing_ = !word.empty() && Indexing();
  Flatten();
}

void RefsView::ShowRefs(const wstring& word, std::vector<Loc> refs, bool more, const DocPtr& from) {
  auto s = std::make_shared<Symbol>();
  s->word = word;
  Loc caret;
  if (from && from.get() == g_wb->ActiveDoc() && CaretPlace(caret) && Widen(caret.name) == word) s->origin = std::move(caret);
  else
    for (const Loc& l : refs)
      if (s->origin.path.empty() || (l.isDecl && !s->origin.isDecl)) s->origin = l;
  if (from && from->kind == DocKind::Diff) s->diff = from, s->sides[0] = NormPath(from->diffPath), s->sides[1] = NormPath(from->diffLeftPath);
  SetRefs(*s, std::move(refs), more);
  mode_ = Mode::Refs;
  filter_ = 0;
  SetCurrent(std::move(s));
  Partial();
  SelectOrigin();
}

bool RefsView::ShowHierarchy(Mode mode, int dir) {
  Doc* d = g_wb->ActiveDoc();
  Loc at;
  if (!d || !lang::service::Handles(d->lang, d->path) || !CaretPlace(at)) {
    g_wb->Notify(mode == Mode::Calls ? L"调用层次结构支持 C/C++、C#、TypeScript/JavaScript、Python、Go、Java、Rust 的已保存文件。"
                                     : L"类型层次结构支持 C/C++、C#、TypeScript/JavaScript、Python、Go、Java、Rust 的已保存文件。", 1);
    return false;
  }
  if (dir >= 0) (mode == Mode::Calls ? calls_ : types_) = dir;
  mode_ = mode;
  auto s = std::make_shared<Symbol>();
  s->word = Widen(at.name), s->origin = std::move(at);
  s->around = true;
  SetCurrent(std::move(s));
  Load();
  return true;
}

void RefsView::ShowHistory() {
  std::vector<PickItem> items;
  for (auto& s : history_) {
    PickItem it;
    it.label = s->word;
    wstring file = !g_wb->root.empty() && PathUnder(s->origin.path, g_wb->root) ? PathRel(s->origin.path, g_wb->root) : s->origin.path;
    it.desc = Format(L"%s:%d", file.c_str(), s->origin.line + 1);
    if (s->refs == State::Ready) it.detail = Format(L"%d%s 处引用", s->count, s->more ? L"+" : L"");
    else if (s->trees[0].state == State::Ready || s->trees[1].state == State::Ready) it.detail = L"调用层次";
    else if (s->trees[2].state == State::Ready || s->trees[3].state == State::Ready) it.detail = L"类型层次";
    it.accept = [this, s] {
      SetCurrent(s);
      g_wb->ShowSideView(SideView::References, false, true);
      if (mode_ == Mode::Refs) SelectOrigin();
      Load();
    };
    items.push_back(std::move(it));
  }
  if (items.empty()) return g_wb->Notify(L"还没有查找过引用。");
  g_wb->quick->OpenList(L"最近查找过的符号", std::move(items), items.size() > 1 ? 1 : 0);
}

// ---------------------------------------------------------------- asking
void RefsView::Stop() {
  gen_++;
  if (!busy_) return;
  busy_ = false;
  lang::service::CancelHierarchy();
  lang::service::CancelReferences();
  if (!cur_) return;
  if (cur_->refs == State::Busy) cur_->refs = cur_->files.empty() ? State::None : State::Ready;
  std::function<void(std::vector<std::unique_ptr<Node>>&)> reset = [&](auto& list) {
    for (auto& n : list) {
      if (n->state == State::Busy) n->state = State::None;
      reset(n->kids);
    }
  };
  for (Tree& t : cur_->trees) {
    if (t.state == State::Busy) t.state = State::None;
    reset(t.roots);
  }
}

void RefsView::LoadRefs() {
  if (!cur_) return;
  busy_ = true;
  const uint64_t gen = ++gen_;
  cur_->refs = State::Busy;
  askedAt_ = NowMs(), indexing_ = Indexing();
  SymbolPtr s = cur_;
  std::weak_ptr<bool> alive = alive_;
  lang::service::ReferencesOf(g_wb->LangDocs(), s->origin, 100, kLimit, [this, alive, gen, s](std::vector<Loc> refs, bool more, bool found) {
    if (!alive.lock() || gen != gen_) return;
    busy_ = false;
    lastMs_ = (double)(NowMs() - askedAt_);
    s->noMemory = lang::service::NoMemory();
    if (s->noMemory) {  // (what was found before stays)
      s->refs = State::Ready;
      return Flatten();
    }
    std::optional<Loc> had;  // (what is selected stays selected)
    if (mode_ == Mode::Refs && sel_ >= 0 && rows_[sel_].ref >= 0) had = s->files[rows_[sel_].file].refs[rows_[sel_].ref].at;
    if (!found) {
      s->refs = State::Ready;
      g_wb->Notify(L"最初查找 " + Quoted(s->word) + L" 的位置已经改动或不存在，无法刷新。请在编辑器中重新查找。", 1);
    } else {
      s->diff.reset(), s->sides[0].clear(), s->sides[1].clear();  // (found in the files of now)
      SetRefs(*s, std::move(refs), more);
      size_t kept = 0;
      for (auto& o : history_) {
        kept += o->count;
        if (o != cur_ && kept > kKeptEntries) o->files.clear(), o->refs = State::None;
      }
    }
    seen_.clear();
    Partial();
    SyncDocs();
    Flatten();
    if (mode_ != Mode::Refs) return;
    for (int i = 0; had && i < (int)rows_.size(); i++)
      if (rows_[i].ref >= 0 && SamePlace(s->files[rows_[i].file].refs[rows_[i].ref].at, *had)) return Select(i);
    SelectOrigin();
  });
  Flatten();
}

void RefsView::Partial() {
  const bool was = std::exchange(indexing_, false);  // (when it was asked: the answer is from the state of then)
  if (!cur_ || !(cur_->partial = was || Indexing())) return;
  quiet_ = 0;
  SetTimer(hwnd, kTimerIndex, 500, nullptr);
}

std::unique_ptr<RefsView::Node> RefsView::MakeNode(HierItem item, Node* parent) {
  auto n = std::make_unique<Node>();
  n->item = std::move(item);
  n->parent = parent;
  if (!n->item.at.path.empty() && !n->item.file)
    for (Node* p = parent; p; p = p->parent) n->recursive |= !p->item.file && SamePlace(p->item.at, n->item.at);
  return n;
}

void RefsView::Load() {
  if (busy_ || !cur_ || !asking_.empty() || !hwnd) return;
  if (mode_ == Mode::Refs) {
    if (cur_->refs == State::None) LoadRefs();
    return;
  }
  Tree& t = *CurTree();
  Node* node = nullptr;
  if (t.state != State::None) {
    std::function<bool(std::vector<std::unique_ptr<Node>>&)> find = [&](auto& list) {
      for (auto& n : list) {
        if (!n->open || n->Leaf()) continue;
        if (n->state == State::None) return node = n.get(), true;
        if (find(n->kids)) return true;
      }
      return false;
    };
    if (!find(t.roots)) return;
  }
  busy_ = true;
  const uint64_t gen = ++gen_;
  (node ? node->state : t.state) = State::Busy;
  askedAt_ = NowMs(), indexing_ = Indexing() || (node && cur_->partial);  // (a later level does not make the first complete)
  SymbolPtr s = cur_;
  std::weak_ptr<bool> alive = alive_;
  const Hier what = node ? kLevels[TreeIndex()] : mode_ == Mode::Calls ? Hier::CallRoot : Hier::TypeRoot;
  // (gen_ changes whenever the node or the tree could go away)
  const bool pending = lang::service::Hierarchy(what, g_wb->LangDocs(), node ? node->item.at : s->origin, !node && s->around, kWait, [this, alive, gen, s, node, tree = &t](HierAnswer a) {
    if (!alive.lock() || gen != gen_) return;
    busy_ = false;
    lastMs_ = (double)(NowMs() - askedAt_);
    std::vector<std::unique_ptr<Node>>& to = node ? node->kids : tree->roots;
    if (!node) tree->gone = !a.found, tree->noMemory = a.noMemory;
    Partial();
    to.clear();
    for (HierItem& i : a.items) to.push_back(MakeNode(std::move(i), node));
    a.items.clear();
    (node ? node->state : tree->state) = State::Ready;
    if (node) node->said = std::move(a);
    else if (to.size() == 1) {
      to[0]->open = true;
      // asked somewhere in a function: that one is meant from now on
      if (s->around && s->refs == State::None && to[0]->item.at.name != s->origin.name && to[0]->item.at.kind != DeclKind::Constructor) {
        s->word = Widen(to[0]->item.at.name), s->origin = to[0]->item.at;
        std::erase_if(history_, [&](const SymbolPtr& o) { return o != s && o->word == s->word && SamePlace(o->origin, s->origin); });
      }
    }
    seen_.clear();
    const bool first = sel_ < 0;
    SyncDocs();
    Flatten();
    if (first && !rows_.empty()) Select(0);
    Load();
  });
  if (pending) Flatten();
}

void RefsView::Refresh() {
  if (!cur_) return;
  Stop();
  if (mode_ == Mode::Refs) return LoadRefs();
  *CurTree() = {};
  cur_->stale = false;
  Flatten();
  Load();
}

// ---------------------------------------------------------------- edits
bool RefsView::Has(const wstring& path) const {
  if (!cur_) return false;
  if (IEq(cur_->origin.path, path) || std::any_of(cur_->files.begin(), cur_->files.end(), [&](const File& f) { return IEq(f.path, path); })) return true;
  bool any = false;
  const_cast<RefsView*>(this)->EachPlace(*cur_, path, [&](Loc&, bool&) { any = true; });
  return any;
}

bool RefsView::Aside(const Symbol& s, const wstring& path) {
  if (s.sides[0].empty() && s.sides[1].empty()) return false;
  const wstring p = NormPath(path);
  return IEq(p, s.sides[0]) || IEq(p, s.sides[1]);
}

// Every place of the hierarchies in a file. (The references are followed in their order: SyncLines.)
void RefsView::EachPlace(Symbol& s, const wstring& path, const std::function<void(Loc&, bool&)>& fn) {
  std::function<void(std::vector<std::unique_ptr<Node>>&)> walk = [&](auto& list) {
    for (auto& n : list) {
      if (IEq(n->item.at.path, path)) fn(n->item.at, n->lost);
      if (!n->item.sites.empty() && IEq(n->item.sites[0].path, path))
        for (Loc& l : n->item.sites) {
          bool lost = false;
          fn(l, lost);
        }
      walk(n->kids);
    }
  };
  for (Tree& t : s.trees) walk(t.roots);
}

namespace {
// Moves a place to where it is in a text. False: it is gone. `moved`: anything of it changed.
bool Follow(const Lines& lines, lang::service::Loc& l, int expected, bool& moved) {
  const int line = l.line, col = l.col16;
  const uint32_t hash = l.hash[1];
  if (!lines.Find(l, expected)) return false;
  if (l.line != line || l.col16 != col || l.hash[1] != hash) {
    moved = true;
    if (!l.preview.empty() || l.hash[1] != hash) lines.Preview(l);
  }
  return true;
}
}  // namespace

bool RefsView::SyncDoc(const Doc* d) {
  if (!cur_ || !Readable(d) || !Has(d->path)) return false;
  SyncLines(d->path, *LinesOf(const_cast<Doc*>(d)));
  return true;
}

void RefsView::SyncLines(const wstring& path, const Lines& lines) {
  bool moved = false;
  const bool aside = Aside(*cur_, path);
  for (File& f : cur_->files) {
    if (aside || !IEq(f.path, path)) continue;
    int shift = 0;
    for (Entry& e : f.refs) {
      const int was = e.at.line;
      const bool lost = e.lost;
      e.lost = !Follow(lines, e.at, std::max(0, was + shift), moved);
      if (e.lost) e.at.line = std::clamp(was + shift, 0, (int)lines.starts.size() - 1);  // (about where it was)
      else shift = e.at.line - was;
      moved |= e.lost != lost;
    }
  }
  EachPlace(*cur_, path, [&](Loc& l, bool& lost) {
    const bool was = lost;
    lost = !Follow(lines, l, -1, moved);
    moved |= was != lost;
  });
  if (!aside && IEq(cur_->origin.path, path)) Follow(lines, cur_->origin, -1, moved);
  if (moved) cur_->stale = true;
}

void RefsView::SyncDocs() {
  KillTimer(hwnd, kTimerSync);
  if (!cur_) return;
  bool any = false;
  std::unordered_map<const Doc*, uint64_t> now;
  for (auto& d : g_wb->Docs()) {
    if (!Readable(d.get())) continue;
    auto it = seen_.find(d.get());
    now[d.get()] = d->version;
    if (it == seen_.end() || it->second != d->version) any |= SyncDoc(d.get());
  }
  seen_ = std::move(now);
  if (any) Invalidate();
  Land();
}

void RefsView::EditorChanged() {
  if (!cur_ || !hwnd) return;
  uint64_t now = 0;  // (called several times a second by some: only a change of a document starts the wait again)
  for (auto& d : g_wb->Docs()) now = (now ^ (uint64_t)(uintptr_t)d.get() ^ (d->version << 1 | (uint64_t)Readable(d.get()))) * 1099511628211ull;
  if (now == docs_) return;
  docs_ = now;
  SetTimer(hwnd, kTimerSync, landing_ ? 30 : 250, nullptr);  // (which document changed is looked at then: SyncDocs)
}

void RefsView::FilesChanged(const std::vector<wstring>& paths) {
  if (!cur_) return;
  auto files = std::make_shared<std::vector<std::pair<wstring, std::shared_ptr<Lines>>>>();
  for (const wstring& p : paths) {
    if (files->size() >= 200) break;
    if (!Has(p)) continue;
    if (g_wb->FindDoc(p)) SetTimer(hwnd, kTimerSync, 300, nullptr);  // (an open one: once it has been read again)
    else files->push_back({p, nullptr});
  }
  if (files->empty()) return;
  std::weak_ptr<bool> alive = alive_;
  std::weak_ptr<Symbol> cur = cur_;
  RunSoon(
      [files] {
        for (auto& [path, lines] : *files) {
          string raw;
          auto text = std::make_shared<string>();
          if (IsFile(path) && ReadAll(path, raw, 64ull << 20)) DecodeText(raw, *text);
          lines = std::make_shared<Lines>(std::move(text));  // (a file that is gone: an empty one, everything in it is lost)
        }
      },
      [this, alive, cur, files] {
        if (!alive.lock() || !cur_ || cur.lock() != cur_) return;
        for (auto& [path, lines] : *files)
          if (!g_wb->FindDoc(path)) SyncLines(path, *lines);
        Invalidate();
      }, kNoMemQuiet,
      0);
}

void RefsView::Renamed(const std::vector<wstring>& paths, const std::function<bool(Loc&)>& now) {
  if (history_.empty()) return;
  Stop();
  auto move = [&](Loc& l) {
    if (!now(l)) return false;
    l.hash[0] = l.hash[1] = l.hash[2] = 0;  // (its line is another one: the next look at the text notes it)
    return true;
  };
  bool shown = false;
  for (auto& s : history_) {
    const string name = s->origin.name;
    bool any = !Aside(*s, s->origin.path) && move(s->origin);
    if (s->origin.name != name) s->word = Widen(s->origin.name);
    for (File& f : s->files)
      for (Entry& e : f.refs)
        if (!Aside(*s, e.at.path) && move(e.at)) any = true, e.lost = false;
    for (auto& p : paths) EachPlace(*s, p, [&](Loc& l, bool&) { any |= move(l); });
    if (!any) continue;
    s->refs = State::None;  // (the entries stay until the new ones are there)
    for (Tree& t : s->trees) t = {};
    if (s == cur_) shown = true;
    else s->files.clear(), s->count = 0;
  }
  if (!shown) return;
  seen_.clear();
  Flatten();
  if (IsWindowVisible(hwnd)) SyncDocs(), Load();
}

void RefsView::Timer(UINT_PTR id) {
  if (id == kTimerAnim) return Invalidate();
  if (id == kTimerIndex) {
    quiet_ = Indexing() ? 0 : quiet_ + 1;
    if (quiet_ < 2 || busy_) return;
    KillTimer(hwnd, id);
    if (cur_ && cur_->partial && asking_.empty()) {
      cur_->partial = false;
      Refresh();
    }
    return;
  }
  KillTimer(hwnd, id);
  SyncDocs();
}

// ---------------------------------------------------------------- rows
void RefsView::Flatten() {
  const Row had = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_] : Row{};
  rows_.clear();
  if (cur_ && asking_.empty()) {
    if (mode_ == Mode::Refs) {
      for (int f = 0; f < (int)cur_->files.size(); f++) {
        const File& file = cur_->files[f];
        if (filter_ && std::none_of(file.refs.begin(), file.refs.end(), [&](auto& e) { return Passes(e); })) continue;
        rows_.push_back({f, -1});
        if (file.collapsed) continue;
        for (int r = 0; r < (int)file.refs.size(); r++)
          if (Passes(file.refs[r])) rows_.push_back({f, r});
      }
    } else {
      auto note = [&](int depth, wstring text) {
        Row r;
        r.depth = depth, r.note = std::move(text);
        rows_.push_back(std::move(r));
      };
      const int dir = TreeIndex();
      std::function<void(std::vector<std::unique_ptr<Node>>&, int)> walk = [&](auto& list, int depth) {
        for (auto& p : list) {
          Node& n = *p;
          Row r;
          r.node = &n, r.depth = depth;
          rows_.push_back(r);
          if (!n.open || n.Leaf()) continue;
          if (n.state != State::Ready) {
            note(depth + 1, L"正在查找…");
            continue;
          }
          walk(n.kids, depth + 1);
          const HierAnswer& a = n.said;
          if (a.noMemory) note(depth + 1, L"内存不足，没有查找完，请刷新");
          else if (!a.found) note(depth + 1, L"代码已改动，请刷新");
          else if (a.noBody) note(depth + 1, L"只有声明，没有函数体");
          else if (n.kids.empty() && !a.unresolved)
            note(depth + 1, dir == 0 ? L"没有找到调用方" : dir == 1 ? L"没有调用其他函数" : dir == 2 ? L"没有派生类型" : L"没有基类型");
          if (a.unresolved) note(depth + 1, Format(L"%d 处调用无法确定目标: %s", a.unresolved, Widen(a.unresolvedNames).c_str()));
          if (a.more) note(depth + 1, L"结果过多，只列出一部分");
        }
      };
      walk(CurTree()->roots, 0);
    }
  }
  sel_ = -1;
  for (int i = 0; i < (int)rows_.size(); i++)
    if (rows_[i].note.empty() && rows_[i].file == had.file && rows_[i].ref == had.ref && rows_[i].node == had.node && (had.node || had.file >= 0)) sel_ = i;
  hover_ = -1;
  LayoutChips();
  ClampScroll();
  Invalidate();
}

void RefsView::SelectOrigin() {
  if (!cur_ || rows_.empty()) return;
  int first = -1;
  for (int i = 0; i < (int)rows_.size(); i++) {
    if (rows_[i].ref < 0) continue;
    if (first < 0) first = i;
    if (SamePlace(cur_->files[rows_[i].file].refs[rows_[i].ref].at, cur_->origin)) return Select(i);
  }
  Select(std::max(0, first));
}

void RefsView::SetMode(Mode m) {
  if (m == mode_) return;
  Stop();
  mode_ = m;
  sel_ = -1, scroll_ = 0;
  if (cur_ && m != Mode::Refs) cur_->around = false;  // (of this symbol, not of what is around it)
  Flatten();
  if (m == Mode::Refs) SelectOrigin();
  else if (!rows_.empty()) Select(0);
  Load();
}

void RefsView::SetChip(int i) {
  if (i == ChipOn()) return;
  if (mode_ != Mode::Refs) Stop();
  (mode_ == Mode::Refs ? filter_ : mode_ == Mode::Calls ? calls_ : types_) = i;
  scroll_ = 0;
  Flatten();
  if (sel_ < 0 && !rows_.empty()) mode_ == Mode::Refs ? SelectOrigin() : Select(0);
  if (sel_ >= 0) EnsureVisible(sel_);
  Load();
}

void RefsView::LayoutChips() {
  chips_.clear();
  if (!cur_ || !asking_.empty()) return;
  if (mode_ == Mode::Refs) {
    int n[3] = {};
    for (const File& f : cur_->files)
      for (const Entry& e : f.refs) n[0]++, n[1] += e.at.write, n[2] += e.at.isDecl;
    const wchar_t* names[3] = {L"全部", L"写入", L"声明"};
    for (int i = 0; i < 3; i++) chips_.push_back({Format(L"%s %d", names[i], n[i])});
  } else if (mode_ == Mode::Calls) {
    chips_ = {{L"传入调用"}, {L"传出调用"}};
  } else {
    chips_ = {{L"派生类型"}, {L"基类型"}};
  }
  auto* f = gfx::Fmt(gfx::Role::UISmall);
  float x = 12;
  for (Chip& c : chips_) {
    c.x = x, c.w = gfx::TextWidth(c.text, f) + 16;
    x += c.w + 4;
  }
}

void RefsView::Select(int row, bool ensure) {
  if (rows_.empty()) {
    sel_ = -1;
    return;
  }
  row = std::clamp(row, 0, (int)rows_.size() - 1);
  const int step = row >= sel_ ? 1 : -1;  // (over the lines of text between the nodes)
  while (row >= 0 && row < (int)rows_.size() && !rows_[row].note.empty()) row += step;
  if (row >= 0 && row < (int)rows_.size()) sel_ = row;
  if (ensure) EnsureVisible(sel_);
  Invalidate();
}

void RefsView::ClampScroll() {
  scroll_ = std::clamp(scroll_, 0.f, std::max(0.f, rows_.size() * RowH() - (H() - ListTop())));
}

void RefsView::EnsureVisible(int row) {
  const float page = H() - ListTop(), y = row * RowH();
  if (row < 0 || page < RowH()) return;
  if (y < scroll_) scroll_ = y;
  else if (y + RowH() > scroll_ + page) scroll_ = y + RowH() - page;
  ClampScroll();
}

void RefsView::Toggle(int row) {
  if (row < 0 || row >= (int)rows_.size()) return;
  const Row r = rows_[row];
  if (r.node) {
    if (r.node->Leaf()) return;
    if (!r.node->open || r.node->state != State::Busy) r.node->open = !r.node->open;
    else {
      Stop();
      r.node->open = false;
    }
  } else if (r.file >= 0) {
    File& f = cur_->files[r.file];
    f.collapsed = !f.collapsed;
  }
  Flatten();
  Load();
}

void RefsView::CollapseAll() {
  if (!cur_) return;
  if (mode_ == Mode::Refs) {
    const int file = sel_ >= 0 ? rows_[sel_].file : -1;
    for (File& f : cur_->files) f.collapsed = true;
    Flatten();
    for (int i = 0; i < (int)rows_.size(); i++)
      if (rows_[i].file == file) Select(i);
  } else {
    Stop();
    std::function<void(std::vector<std::unique_ptr<Node>>&)> close = [&](auto& list) {
      for (auto& n : list) n->open = false, close(n->kids);
    };
    close(CurTree()->roots);
    Flatten();
    if (!rows_.empty()) Select(0);
  }
}

void RefsView::Dismiss(int row) {
  if (row < 0 || row >= (int)rows_.size() || mode_ != Mode::Refs) return;
  const Row r = rows_[row];
  File& f = cur_->files[r.file];
  const size_t had = f.refs.size();
  if (r.ref >= 0) f.refs.erase(f.refs.begin() + r.ref);
  else if (filter_) std::erase_if(f.refs, [&](auto& e) { return Passes(e); });
  else f.refs.clear();
  cur_->count -= (int)(had - f.refs.size());
  if (f.refs.empty()) cur_->files.erase(cur_->files.begin() + r.file);
  sel_ = -1;
  Flatten();
  if (!rows_.empty()) {
    int to = std::min(row, (int)rows_.size() - 1);
    if (r.ref >= 0 && rows_[to].ref < 0 && to > 0 && rows_[to - 1].ref >= 0) to--;  // (the last of its file: the one before it)
    Select(to);
  }
}

// ---------------------------------------------------------------- going there
// A place in the texts of the comparison it was asked in: there while it is open. Else in the file on disk, where the
// same line has to be found first.
bool RefsView::GoToAside(const Loc& at, bool focus) {
  DocPtr diff = cur_->diff.lock();
  if (diff && std::find(g_wb->Docs().begin(), g_wb->Docs().end(), diff) != g_wb->Docs().end()) {
    sym::Location l;
    l.path = at.path;
    l.s.name = at.name, l.s.line = at.line, l.s.col16 = at.col16;
    g_wb->GoToLocation(l, diff);
    if (EditorGroup* g = g_wb->ActiveGroup(); g && g->Current() == diff.get()) {
      landing_.reset();
      last_ = {diff, g->CurrentLine()};
      if (!focus) Focus();
      Invalidate();
      return true;
    }
  }
  Loc now = at;
  bool lost = false;
  return GoTo(now, lost, focus);
}

bool RefsView::GoTo(Loc& at, bool& lost, bool focus) {
  DocPtr d = g_wb->FindDoc(at.path);
  if (Readable(d.get()) && (!seen_.count(d.get()) || seen_[d.get()] != d->version)) {
    SyncDoc(d.get());  // (edited just now)
    seen_[d.get()] = d->version;
  }
  // the place left behind is one to come back to; going through the entries is not
  EditorGroup* g = g_wb->ActiveGroup();
  if (!g) return false;
  if (auto l = last_.doc.lock(); !l || g->Current() != l.get() || g->CurrentLine() != last_.line) g_wb->PushNav();
  const wstring path = at.path;
  if (!g_wb->OpenFile(path, -1, -1, -1, focus)) return false;
  g = g_wb->ActiveGroup();
  const bool fresh = !d;
  d = g_wb->FindDoc(path);
  landing_.reset();
  if (Readable(d.get())) {
    if (fresh) {  // (it may have changed on disk since)
      SyncDoc(d.get());
      seen_[d.get()] = d->version;
    }
    if (Loc now = at; !lost && !(lost = !LinesOf(d.get())->Find(now))) at = std::move(now);  // (a call site: not marked in the list)
  } else {
    landing_ = at, landingFocus_ = focus;
  }
  if (lost) {
    g->GotoLine(at.line + 1, -1, 0, focus);
    g_wb->Notify(L"这一处的代码已经改动，找不到原来的内容: 光标在它原来的位置附近。", 1);
  } else {
    g->GotoLine(at.line + 1, at.name.empty() ? -1 : at.col16 + 1, at.len16, focus);
  }
  last_ = {d, at.line + 1};
  if (!focus) Focus();
  Invalidate();
  return true;
}

// A document that was still loading when an entry was shown in it is there now: the entry may be on another line.
void RefsView::Land() {
  if (!landing_) return;
  DocPtr d = g_wb->FindDoc(landing_->path);
  if (d && !Readable(d.get())) return;
  Loc l = *landing_;
  landing_.reset();
  EditorGroup* g = g_wb->ActiveGroup();
  if (!d || !g || g->Current() != d.get()) return;
  const int line = l.line;
  if (!LinesOf(d.get())->Find(l)) return g_wb->Notify(L"这一处的代码已经改动，找不到原来的内容: 光标在它原来的位置附近。", 1);
  if (l.line != line && g->CurrentLine() == line + 1) g->GotoLine(l.line + 1, l.col16 + 1, l.len16, landingFocus_);
  last_ = {d, l.line + 1};
}

void RefsView::OpenDecl(Node& n, bool focus) {
  if (n.item.at.path.empty()) return g_wb->Notify(Quoted(Widen(n.item.at.name)) + L" 在没有源代码的库中声明。");
  GoTo(n.item.at, n.lost, focus);
}

void RefsView::OpenSite(Node& n, size_t site, bool focus) {
  if (site >= n.item.sites.size()) return OpenDecl(n, focus);
  n.site = site;
  bool lost = false;
  if (!GoTo(n.item.sites[site], lost, focus) || lost) return;
  if (n.item.sites.size() > 1) g_wb->Notify(Format(L"%s 中的第 %d 处，共 %d 处", Quoted(Widen(n.item.at.name)).c_str(), (int)site + 1, (int)n.item.sites.size()));
}

void RefsView::Open(int row, bool focus) {
  if (row < 0 || row >= (int)rows_.size()) return;
  const Row r = rows_[row];
  if (r.node) {
    // who calls: the call; who is called, and types: the declaration
    if (TreeIndex() == 0 && !r.node->item.sites.empty()) OpenSite(*r.node, r.node->site < r.node->item.sites.size() ? r.node->site : 0, focus);
    else OpenDecl(*r.node, focus);
  } else if (r.file >= 0 && r.ref < 0) {
    if (g_wb->OpenFile(cur_->files[r.file].path, -1, -1, -1, focus) && !focus) Focus();
  } else if (r.file >= 0) {
    Entry& e = cur_->files[r.file].refs[r.ref];
    if (Aside(*cur_, e.at.path)) GoToAside(e.at, focus);
    else GoTo(e.at, e.lost, focus);
  }
}

bool RefsView::CanStep() const {
  if (!cur_ || !asking_.empty()) return false;
  return mode_ == Mode::Refs ? cur_->count > 0 : !CurTree()->roots.empty();
}

void RefsView::Step(int dir) {
  if (!CanStep()) return;
  if (mode_ != Mode::Refs) {  // the call sites (or declarations) of the nodes shown, one after the other
    std::vector<std::pair<int, size_t>> all;
    for (int i = 0; i < (int)rows_.size(); i++)
      if (Node* n = rows_[i].node)
        for (size_t s = 0; s < std::max<size_t>(1, n->item.sites.size()); s++) all.push_back({i, s});
    if (all.empty()) return;
    int at = -1;
    for (int k = 0; k < (int)all.size(); k++)
      if (all[k].first == sel_ && all[k].second == (rows_[sel_].node->item.sites.empty() ? 0 : rows_[sel_].node->site)) at = k;
    const int n = (int)all.size(), to = at < 0 ? (dir > 0 ? 0 : n - 1) : (at + dir + n) % n;
    Select(all[to].first);
    Node& node = *rows_[sel_].node;
    if (node.item.sites.empty()) OpenDecl(node, true);
    else OpenSite(node, all[to].second, true);
    return;
  }
  std::vector<std::pair<int, int>> all;
  for (int f = 0; f < (int)cur_->files.size(); f++)
    for (int r = 0; r < (int)cur_->files[f].refs.size(); r++)
      if (Passes(cur_->files[f].refs[r])) all.push_back({f, r});
  if (all.empty()) return;
  const int n = (int)all.size();
  int to = -1;
  auto entry = [&](int k) -> Entry& { return cur_->files[all[k].first].refs[all[k].second]; };
  // from the caret when it is in a file of the list, else from the selected entry
  EditorGroup* g = g_wb->ActiveGroup();
  Doc* d = g ? g->Current() : nullptr;
  int from = -1, to2 = -1;  // the entries of that file
  const bool shown = d && last_.doc.lock().get() == d && last_.line == g->CurrentLine();
  for (int k = 0; d && k < n; k++)
    if (d == cur_->diff.lock().get() ? !shown && Aside(*cur_, entry(k).at.path) : IEq(entry(k).at.path, d->path) && !Aside(*cur_, d->path)) {
      if (from < 0) from = k;
      to2 = k;
    }
  if (from >= 0) {
    if (Readable(d) && (!seen_.count(d) || seen_[d] != d->version)) SyncDocs();
    // (an entry shown is selected in the text, the caret at one end of it: it counts as being on it)
    const auto lines = Readable(d) ? LinesOf(d) : nullptr;
    const int64_t caret = lines ? (int64_t)g->CaretPos() : g->CurrentLine() - 1;
    auto start = [&](int k) { return lines ? (int64_t)lines->PosOf(entry(k).at) : entry(k).at.line; };
    auto end = [&](int k) { return start(k) + (lines ? (int64_t)entry(k).at.name.size() : 0); };
    if (dir > 0) {
      to = to2 + 1;
      for (int k = to2; k >= from; k--)
        if (start(k) > caret) to = k;
    } else {
      to = from - 1;
      for (int k = from; k <= to2; k++)
        if (end(k) < caret) to = k;
    }
    to = (to + n) % n;
  } else {
    int at = -1;
    for (int k = 0; k < n && sel_ >= 0; k++)
      if (rows_[sel_].file == all[k].first && (rows_[sel_].ref < 0 || rows_[sel_].ref == all[k].second)) {
        at = k;
        if (rows_[sel_].ref < 0) at -= dir > 0 ? 1 : 0;
        break;
      }
    to = sel_ < 0 && dir < 0 ? n - 1 : (at + dir + n) % n;
  }
  if (cur_->files[all[to].first].collapsed) {
    cur_->files[all[to].first].collapsed = false;
    Flatten();
  }
  for (int i = 0; i < (int)rows_.size(); i++)
    if (rows_[i].file == all[to].first && rows_[i].ref == all[to].second) Select(i);
  if (Entry& e = entry(to); (Aside(*cur_, e.at.path) ? GoToAside(e.at, true) : GoTo(e.at, e.lost, true)) && !e.lost)
    g_wb->Notify(Format(L"%s 的引用: 第 %d 处，共 %d%s 处", Quoted(cur_->word).c_str(), to + 1, n, cur_->more ? L"+" : L""));
}

void RefsView::Reroot(const Node& n, Mode mode) {
  auto s = std::make_shared<Symbol>();
  s->origin = n.item.at, s->word = Widen(n.item.at.name);
  for (auto& o : history_)
    if (SamePlace(o->origin, s->origin)) s = o;
  mode_ = mode;
  SetCurrent(std::move(s));
  if (mode == Mode::Refs) SelectOrigin();
  else if (!rows_.empty()) Select(0);
  Load();
}

// ---------------------------------------------------------------- texts
wstring RefsView::Summary() const {
  if (!asking_.empty()) return L"正在查找 " + Quoted(asking_) + L" 的引用…";
  if (!cur_) return {};
  if (cur_->word.empty()) return {};  // (no name at the caret: what is around it was not found, or not yet)
  const wstring name = Quoted(cur_->word);
  if (mode_ == Mode::Refs) {
    if (cur_->refs == State::Busy || cur_->refs == State::None) return L"正在查找 " + name + L" 的引用…";
    return (cur_->partial ? L"索引未完成 · " : L"") + Format(L"%s: %d 个文件中有 %d%s 处引用", name.c_str(), (int)cur_->files.size(), cur_->count, cur_->more ? L"+" : L"");
  }
  const wchar_t* part = cur_->partial ? L"索引未完成 · " : L"";
  switch (TreeIndex()) {
    case 0: return part + (L"调用 " + name) + L" 的函数";
    case 1: return part + name + L" 调用的函数";
    case 2: return part + (L"派生自 " + name) + L" 的类型";
    default: return part + name + L" 的基类型";
  }
}

wstring RefsView::EmptyText() const {
  if (!asking_.empty()) return {};
  if (!cur_)
    return L"在编辑器中把光标放在一个名称上，按 Shift+F12 查找它的所有引用，按 Shift+Alt+H 查看函数的调用层次结构；类型层次结构在编辑器的右键菜单中。";
  if (mode_ == Mode::Refs) {
    if (cur_->refs != State::Ready) return {};
    if (cur_->noMemory) return L"内存不足，没有查找完。请刷新。";
    return cur_->count ? (filter_ == 1 ? L"没有写入的地方。" : L"没有声明。") : L"没有找到引用。";
  }
  if (CurTree()->state != State::Ready) return {};
  if (CurTree()->noMemory) return L"内存不足，没有查找完。请刷新。";
  if (CurTree()->gone) return L"最初查找的位置已经改动或不存在。请在编辑器中重新查找。";
  if (mode_ == Mode::Calls) return cur_->around ? L"光标处不是函数，也不在函数中。" : Quoted(cur_->word) + L" 不是函数或方法，没有调用关系。";
  return cur_->around ? L"光标处没有类型，也不在类型中。" : L"无法确定 " + Quoted(cur_->word) + L" 的类型。";
}

wstring RefsView::RowTip(int row) const {
  const Row& r = rows_[row];
  auto rel = [](const wstring& p) { return !g_wb->root.empty() && PathUnder(p, g_wb->root) ? PathRel(p, g_wb->root) : p; };
  if (!r.note.empty()) return r.note;
  if (!r.node) {
    const File& f = cur_->files[r.file];
    if (r.ref < 0) return f.path;
    const Entry& e = f.refs[r.ref];
    return Format(L"%s:%d%s%s\n%s", rel(f.path).c_str(), e.at.line + 1, e.at.isDecl ? L" — 声明" : e.at.write ? L" — 写入" : L"",
                  e.lost ? L" — 代码已改动，找不到原来的内容" : L"", Widen(e.at.preview).c_str());
  }
  const Node& n = *r.node;
  wstring s = n.item.file && n.item.at.kind == DeclKind::Namespace ? L"函数之外的代码" : Widen(!n.item.at.label.empty() ? n.item.at.label : n.item.at.preview);
  if (n.item.at.path.empty()) return s + L"\n在没有源代码的库中声明";
  s += L"\n" + rel(n.item.at.path) + (n.item.file && n.item.at.kind == DeclKind::Namespace ? L"" : Format(L":%d", n.item.at.line + 1));
  if (!n.item.sites.empty()) {
    s += n.item.calls ? L"\n调用: 第 " : L"\n使用: 第 ";
    for (size_t i = 0; i < n.item.sites.size() && i < 12; i++) s += (i ? L", " : L"") + std::to_wstring(n.item.sites[i].line + 1);
    s += n.item.sites.size() > 12 ? L"… 行" : L" 行";
  }
  if (n.lost) s += L"\n代码已改动，找不到原来的内容";
  if (n.item.candidate) s += L"\n候选: 无法确定是几个声明中的哪一个";
  if (n.item.via) s += L"\n经由基类型或另一个重写的调用: 运行时可能到达这里";
  if (!n.item.calls && !n.item.sites.empty()) s += L"\n只引用了名称 (传递或保存)，没有直接调用";
  if (n.recursive) s += L"\n递归: 上层已经列出";
  return s;
}

// ---------------------------------------------------------------- painting
void RefsView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.sideBg);
  auto *fsmall = gfx::Fmt(gfx::Role::UISmall), *fmt = gfx::Fmt(gfx::Role::UI);
  c.Text(L"引用与层次", 20, 0, W() - 104, 35, t.fgMuted, fsmall);
  const wchar_t acts[3] = {ic::History, ic::Refresh, ic::CollapseAll};
  for (int i = 0; i < 3; i++) {
    const float x = W() - 80 + i * 24;
    const bool on = i == 0 ? !history_.empty() : cur_ != nullptr;
    if (hoverAction_ == i && on) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
    c.Icon(acts[i], x + 10, 17, !on ? t.fgDisabled : i == 1 && cur_->stale ? t.accent : t.fg);
  }
  // what is shown of the symbol
  const float mw = std::min(76.f, (W() - 24) / 3);
  for (int i = 0; i < 3; i++) {
    const float x = 12 + i * mw;
    const bool on = (int)mode_ == i;
    if (hoverMode_ == i && !on) c.FillRound(x, 36, mw - 2, 24, 4, t.hover);
    c.Text(kModes[i], x, 36, mw - 2, 24, on ? t.fg : t.fgMuted, fmt, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (on) c.Fill(x + 6, 60, mw - 14, 2, t.accent);
  }
  c.Fill(12, 62, W() - 24, 1, t.border);
  for (int i = 0; i < (int)chips_.size(); i++) {
    const Chip& p = chips_[i];
    if (p.x >= W() - 12) break;
    const float w = std::min(p.w, W() - 8 - p.x);
    if (i == ChipOn()) {
      c.FillRound(p.x, 69, w, 20, 10, Alpha(t.accent, 0.3f));
      c.StrokeRound(p.x + 0.5f, 69.5f, w - 1, 19, 9.5f, t.accent);
    } else if (hoverChip_ == i) c.FillRound(p.x, 69, w, 20, 10, t.hover);
    c.Text(p.text, p.x + 8, 69, w - 10, 20, i == ChipOn() ? t.fg : t.fgMuted, fsmall);
  }
  const wstring sum = Summary();
  if (!sum.empty()) c.Text(sum, 14, 93, W() - 24, 20, t.fgMuted, fsmall);
  const float top = ListTop(), rh = RowH();
  if (busy_ || !asking_.empty()) {
    const float p = (float)((NowMs() / 8) % 200) / 200.f;
    c.Fill(W() * p * 0.8f, top - 2, W() * 0.2f, 2, t.accent);
    SetTimer(hwnd, kTimerAnim, 50, nullptr);
  } else KillTimer(hwnd, kTimerAnim);
  if (rows_.empty()) {
    if (!wrap_) wrap_ = gfx::MakeFormat(gfx::UiFont(), 13, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
    const float y = cur_ ? top + 4 : 72;
    c.Text(EmptyText(), 20, y, W() - 40, std::max(0.f, H() - y), t.fgMuted, wrap_.Get());
    return;
  }
  ClampScroll();
  c.PushClip(0, top, W(), H() - top);
  auto badge = [&](const wstring& s, float right) {
    const float w = std::max(18.f, gfx::TextWidth(s, fsmall) + 10);
    return std::pair{right - w, w};
  };
  for (int i = std::max(0, (int)(scroll_ / rh)); i < (int)rows_.size(); i++) {
    const float y = top + i * rh - scroll_;
    if (y > H()) break;
    const Row& r = rows_[i];
    if (i == sel_) c.Fill(0, y, W(), rh, HasFocus() ? t.selected : t.selectedInactive);
    else if (i == hover_ && r.note.empty()) c.Fill(0, y, W(), rh, t.hover);
    if (i == sel_ && HasFocus()) c.Stroke(0.5f, y + 0.5f, W() - 1, rh - 1, t.focusBorder);
    float right = W() - 14;
    if (!r.note.empty()) {
      c.Text(r.note, 28 + r.depth * 12.f, y, right - 28 - r.depth * 12.f, rh, t.fgMuted, fsmall);
      continue;
    }
    const bool close = !r.node && i == hover_;
    if (close) {
      if (hoverClose_) c.FillRound(W() - 32, y + 1, 20, 20, 3, t.hover);
      c.Icon(ic::Close, W() - 22, y + rh / 2, t.fg, gfx::Role::IconSmall);
      right = W() - 36;
    }
    if (!r.node && r.ref < 0) {
      const File& f = cur_->files[r.file];
      c.Icon(f.collapsed ? ic::ChevronRight : ic::ChevronDown, 12, y + rh / 2, t.fg, gfx::Role::IconSmall);
      if (!close) {
        const int n = (int)std::count_if(f.refs.begin(), f.refs.end(), [&](auto& e) { return Passes(e); });
        const auto [bx, bw] = badge(std::to_wstring(n), right);
        c.FillRound(bx, y + 3, bw, rh - 6, (rh - 6) / 2, t.badgeBg);
        c.Text(std::to_wstring(n), bx, y + 3, bw, rh - 6, t.badgeFg, fsmall, DWRITE_TEXT_ALIGNMENT_CENTER);
        right = bx - 6;
      }
      const wstring name = PathName(f.path), dir = PathRel(PathParent(f.path), g_wb->root);
      c.Text(name, 24, y, right - 24, rh, t.fg, fmt);
      const float dx = 24 + gfx::TextWidth(name, fmt) + 6;
      if (!dir.empty() && dx + 10 < right) c.Text(dir, dx, y, right - dx, rh, t.fgMuted, fsmall);
      continue;
    }
    if (!r.node) {
      const Entry& e = cur_->files[r.file].refs[r.ref];
      const wchar_t* mark = e.lost ? L"已改动" : e.at.isDecl ? L"声明" : e.at.write ? L"写入" : nullptr;
      if (mark && !close) {
        const float w = gfx::TextWidth(mark, fsmall);
        c.Text(mark, right - w - 1, y, w + 2, rh, e.lost ? t.gitDeleted : e.at.isDecl ? t.link : t.gitModified, fsmall);
        right -= w + 8;
      }
      const wstring line = Widen(e.at.preview);
      const size_t a = std::min<size_t>(std::max(0, e.at.pvStart), line.size()), b = std::min<size_t>(a + e.at.len16, line.size());
      float x = 36;
      auto seg = [&](const wstring& s, bool hit) {
        if (s.empty() || x >= right) return;
        const float w = gfx::TextWidth(s, fmt);
        if (hit) c.FillRound(x, y + 3, std::min(w, right - x), rh - 6, 2, Alpha(Hex(g_theme.edFindMatch), 0.55f));
        c.Text(s, x, y, right - x, rh, e.lost ? t.fgMuted : t.fg, fmt);
        x += w;
      };
      // the name has to be seen: what is in front of it is cut when there is no room for both
      wstring before = line.substr(0, a);
      const float room = right - x - gfx::TextWidth(line.substr(a, b - a), fmt);
      if (gfx::TextWidth(before, fmt) > room) {
        const float keep = std::max(0.f, room * 0.4f);
        size_t cut = 0;
        while (cut < before.size() && gfx::TextWidth(before.substr(cut), fmt) > keep) cut += std::max<size_t>(1, (before.size() - cut) / 8);
        before = L"…" + before.substr(std::min(cut, before.size()));
      }
      seg(before, false);
      seg(line.substr(a, b - a), !e.lost);
      seg(line.substr(b), false);
      if (e.lost) c.Line(36, y + rh / 2 + 0.5f, std::min(x, right), y + rh / 2 + 0.5f, t.fgMuted);
      continue;
    }
    const Node& n = *r.node;
    const HierItem& it = n.item;
    float x = 8 + r.depth * 12.f;
    for (int d = 0; d < r.depth; d++) c.Fill(8 + d * 12.f + 7, y, 1, rh, Alpha(t.fgMuted, hot_ ? 0.35f : 0.15f));
    if (!n.Leaf()) c.Icon(n.open ? ic::ChevronDown : ic::ChevronRight, x + 7, y + rh / 2, t.fg, gfx::Role::IconSmall);
    const bool file = it.file && it.at.kind == DeclKind::Namespace;
    const sym::Kind kind = lang::index::SymKind(it.at.kind, it.at.flags);
    c.Icon(file ? ic::FileCode : sym::KindIcon(kind), x + 23, y + rh / 2, file ? t.fgMuted : KindColor(kind), gfx::Role::IconSmall);
    x += 34;
    // marks on the right
    const wchar_t* mark = n.lost ? L"已改动" : n.recursive ? L"递归" : it.candidate ? L"候选" : it.via ? L"经基类型" : !it.calls && !it.sites.empty() ? L"仅引用" : nullptr;
    if (it.sites.size() > 1) {
      const auto [bx, bw] = badge(std::to_wstring(it.sites.size()), right);
      c.FillRound(bx, y + 3, bw, rh - 6, (rh - 6) / 2, t.badgeBg);
      c.Text(std::to_wstring(it.sites.size()), bx, y + 3, bw, rh - 6, t.badgeFg, fsmall, DWRITE_TEXT_ALIGNMENT_CENTER);
      right = bx - 6;
    }
    if (mark) {
      const float w = gfx::TextWidth(mark, fsmall);
      c.Text(mark, right - w - 1, y, w + 2, rh, n.lost ? t.gitDeleted : it.candidate || it.via ? t.gitModified : t.fgMuted, fsmall);
      right -= w + 8;
    }
    const wstring name = file ? PathName(it.at.path) : it.at.name.empty() ? (it.at.label.empty() ? wstring(L"(匿名)") : Widen(it.at.label)) : Widen(it.at.name);
    if (right - x <= 4) continue;
    c.Text(name, x, y, right - x, rh, n.lost || it.at.path.empty() ? t.fgMuted : t.fg, fmt);
    x += gfx::TextWidth(name, fmt) + 6;
    wstring where = Widen(it.container);
    if (!file && !it.at.path.empty()) where += (where.empty() ? L"" : L" · ") + PathName(it.at.path);
    if (it.at.path.empty()) where = L"库";
    if (!where.empty() && x + 10 < right) c.Text(where, x, y, right - x, rh, t.fgMuted, fsmall);
  }
  c.PopClip();
  vbar_.total = rows_.size() * rh;
  vbar_.page = H() - top;
  vbar_.pos = scroll_;
  vbar_.SetTrack(W() - 10, top, H() - top);
  vbar_.Paint(c);
}

// ---------------------------------------------------------------- mouse / keyboard
int RefsView::HitRow(float y) const {
  if (y < ListTop()) return -1;
  const int i = (int)((y - ListTop() + scroll_) / RowH());
  return i >= 0 && i < (int)rows_.size() ? i : -1;
}
int RefsView::HitAction(float x, float y) const {
  if (y < 4 || y > 30) return -1;
  for (int i = 0; i < 3; i++)
    if (const float ax = W() - 80 + i * 24; x >= ax - 1 && x < ax + 21) return i;
  return -1;
}
int RefsView::HitMode(float x, float y) const {
  if (y < 35 || y >= 63 || x < 12) return -1;
  const int i = (int)((x - 12) / std::min(76.f, (W() - 24) / 3));
  return i < 3 ? i : -1;
}
int RefsView::HitChip(float x, float y) const {
  if (y < 67 || y >= 91) return -1;
  for (int i = 0; i < (int)chips_.size(); i++)
    if (x >= chips_[i].x && x < chips_[i].x + chips_[i].w) return i;
  return -1;
}
bool RefsView::HitClose(int row, float x) const { return row >= 0 && !rows_[row].node && rows_[row].note.empty() && x >= W() - 34 && x < W() - 12; }

void RefsView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = (float)vbar_.pos;
      Invalidate();
    }
    return;
  }
  const bool bar = vbar_.Hit(x, y);
  if (bar != vbar_.hot) {
    vbar_.hot = bar;
    Invalidate();
  }
  const int h = bar ? -1 : HitRow(y), a = HitAction(x, y), m = HitMode(x, y), p = HitChip(x, y);
  const bool close = h >= 0 && HitClose(h, x);
  if (h == hover_ && a == hoverAction_ && m == hoverMode_ && p == hoverChip_ && close == hoverClose_) return;
  hover_ = h, hoverAction_ = a, hoverMode_ = m, hoverChip_ = p, hoverClose_ = close;
  Invalidate();
  static const wchar_t* acts[3] = {L"最近查找过的符号 (H)", L"刷新 (F5)", L"全部折叠"};
  static const wchar_t* modes[3] = {L"引用: 用到这个名称的所有位置 (Tab 切换)", L"调用: 谁调用它、它调用谁 (Tab 切换)", L"类型: 派生类型和基类型 (Tab 切换)"};
  static const wchar_t* chips[3][3] = {{L"全部引用 (F 切换)", L"只看写入 (F 切换)", L"只看声明 (F 切换)"},
                                       {L"调用它的函数 (F 切换)", L"它调用的函数 (F 切换)", L""},
                                       {L"派生自它或实现它的类型 (F 切换)", L"它派生自或实现的类型 (F 切换)", L""}};
  if (a >= 0) ShowTip(hwnd, a == 1 && cur_ && cur_->stale ? L"有文件改动过: 刷新以重新查找 (F5)" : acts[a]);
  else if (m >= 0) ShowTip(hwnd, modes[m]);
  else if (p >= 0) ShowTip(hwnd, chips[(int)mode_][p]);
  else if (close) ShowTip(hwnd, L"从列表中移除 (Delete)");
  else if (h >= 0) ShowTip(hwnd, RowTip(h));
  else HideTip();
}

void RefsView::MouseLeave() {
  hover_ = hoverAction_ = hoverMode_ = hoverChip_ = -1;
  hoverClose_ = vbar_.hot = false;
  HideTip();
  Invalidate();
}

void RefsView::Wheel(float n, bool, unsigned) {
  scroll_ -= n * RowH() * 3;
  ClampScroll();
  hover_ = -1;
  HideTip();
  Invalidate();
}

void RefsView::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  HideTip();
  if (vbar_.Down(x, y)) {
    scroll_ = (float)vbar_.pos;
    Capture(true);
    Invalidate();
    return;
  }
  if (b == 0) {
    if (const int a = HitAction(x, y); a >= 0) return a == 0 ? ShowHistory() : a == 1 ? Refresh() : CollapseAll();
    Focus();
    if (const int m = HitMode(x, y); m >= 0) return SetMode((Mode)m);
    if (const int p = HitChip(x, y); p >= 0) return SetChip(p);
  }
  Focus();
  const int r = HitRow(y);
  if (r < 0 || !rows_[r].note.empty()) return;
  if (b == 1) {
    Select(r, false);
    return RowMenu(r);
  }
  if (b != 0) return;
  if (HitClose(r, x)) return Dismiss(r);
  Select(r, false);
  const Row row = rows_[r];
  if (!row.node && row.ref < 0) return Toggle(r);
  if (row.node && !row.node->Leaf() && x >= 6 + row.depth * 12.f && x < 24 + row.depth * 12.f) return Toggle(r);
  // a further click on a caller with several calls: the next of them
  if (row.node && !dbl && TreeIndex() == 0 && row.node->item.sites.size() > 1)
    if (auto d = last_.doc.lock(); d && g_wb->ActiveDoc() == d.get() && row.node->site < row.node->item.sites.size() &&
        IEq(row.node->item.sites[row.node->site].path, d->path) && last_.line == row.node->item.sites[row.node->site].line + 1)
      return OpenSite(*row.node, (row.node->site + 1) % row.node->item.sites.size(), false);
  Open(r, dbl);
}

void RefsView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  Capture(false);
}

bool RefsView::KeyDown(UINT vk, unsigned mods) {
  if (mods & (MOD_CTRL_ | MOD_ALT_)) return false;
  const int n = (int)rows_.size(), page = std::max(1, (int)((H() - ListTop()) / RowH()) - 1);
  const Row r = sel_ >= 0 && sel_ < n ? rows_[sel_] : Row{};
  switch (vk) {
    case VK_UP: if (n) Select(sel_ <= 0 ? 0 : sel_ - 1); return true;
    case VK_DOWN: if (n) Select(sel_ + 1 < n ? sel_ + 1 : sel_); return true;
    case VK_PRIOR: if (n) Select(std::max(0, sel_ - page)); return true;
    case VK_NEXT: if (n) Select(std::min(n - 1, sel_ + page)); return true;
    case VK_HOME: if (n) Select(0); return true;
    case VK_END:
      for (int i = n - 1; i >= 0; i--)
        if (rows_[i].note.empty()) {
          Select(i);
          break;
        }
      return true;
    case VK_LEFT:
      if (r.node) {
        if (r.node->open && !r.node->Leaf()) Toggle(sel_);
        else
          for (int i = sel_; i >= 0; i--)
            if (rows_[i].node == r.node->parent && r.node->parent) {
              Select(i);
              break;
            }
      } else if (r.file >= 0) {
        if (r.ref < 0) {
          if (!cur_->files[r.file].collapsed) Toggle(sel_);
        } else
          for (int i = sel_; i >= 0; i--)
            if (rows_[i].file == r.file && rows_[i].ref < 0) {
              Select(i);
              break;
            }
      }
      return true;
    case VK_RIGHT:
      if (r.node ? !r.node->Leaf() && !r.node->open : r.file >= 0 && r.ref < 0 && cur_->files[r.file].collapsed) Toggle(sel_);
      else if ((r.node && r.node->open) || (r.file >= 0 && r.ref < 0)) Select(sel_ + 1);
      return true;
    case VK_RETURN: Open(sel_, true); return true;
    case VK_SPACE:
      if (!r.node && r.ref < 0) Toggle(sel_);
      else Open(sel_, false);
      return true;
    case VK_DELETE: Dismiss(sel_); return true;
    case VK_F5: Refresh(); return true;
    case VK_TAB: SetMode((Mode)(((int)mode_ + (mods & MOD_SHIFT_ ? 2 : 1)) % 3)); return true;
    case 'F': if (!chips_.empty()) SetChip((ChipOn() + 1) % (int)chips_.size()); return true;
    case 'H': ShowHistory(); return true;
    case VK_ESCAPE:
      if (!asking_.empty()) {
        lang::service::CancelReferences();
        Asking(L"");
        g_wb->Notify(L"");
      }
      g_wb->FocusActiveEditor();
      return true;
  }
  return false;
}

void RefsView::RowMenu(int row) {
  const Row r = rows_[row];
  HMENU m = CreatePopupMenu();
  if (r.node) {
    const HierItem& it = r.node->item;
    const UINT decl = it.at.path.empty() || (it.file && it.at.kind == DeclKind::Namespace) ? MF_GRAYED : 0;
    AppendMenuW(m, MF_STRING | decl, kDecl, L"转到声明");
    AppendMenuW(m, MF_STRING | (it.sites.empty() ? MF_GRAYED : 0), kSite, L"转到调用位置");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | decl, kFindRefs, L"查找所有引用");
    if (mode_ == Mode::Calls) AppendMenuW(m, MF_STRING | (decl || it.file || it.leaf ? MF_GRAYED : 0), kRootCalls, L"以它为起点");
    else AppendMenuW(m, MF_STRING | (decl || it.leaf ? MF_GRAYED : 0), kRootTypes, L"以它为起点");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (it.at.path.empty() ? MF_GRAYED : 0), kCopyPath, L"复制路径");
  } else {
    AppendMenuW(m, MF_STRING, kOpen, L"打开\tEnter");
    AppendMenuW(m, MF_STRING, kCopyPath, L"复制路径");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, kDismiss, r.ref < 0 ? L"从列表中移除此文件\tDelete" : L"从列表中移除\tDelete");
  }
  POINT p;
  GetCursorPos(&p);
  const uint64_t gen = gen_;
  const SymbolPtr cur = cur_;
  const int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  // (the menu runs a message loop: the list may be another one by now)
  if (!cmd || cur != cur_ || gen != gen_ || row >= (int)rows_.size() || rows_[row].node != r.node || rows_[row].file != r.file || rows_[row].ref != r.ref) return;
  RunMenu(cmd, row);
}

void RefsView::RunMenu(int cmd, int row) {
  const Row r = rows_[row];
  switch (cmd) {
    case kOpen: return Open(row, true);
    case kDismiss: return Dismiss(row);
    case kCopyPath: SetClipboardText(hwnd, r.node ? r.node->item.at.path : cur_->files[r.file].path); return;
    case kDecl: if (r.node) OpenDecl(*r.node, true); return;
    case kSite: if (r.node && !r.node->item.sites.empty()) OpenSite(*r.node, std::min(r.node->site, r.node->item.sites.size() - 1), true); return;
    case kFindRefs: if (r.node) Reroot(*r.node, Mode::Refs); return;
    case kRootCalls: if (r.node) Reroot(*r.node, Mode::Calls); return;
    case kRootTypes: if (r.node) Reroot(*r.node, Mode::Types); return;
  }
}

// ---------------------------------------------------------------- test hook
wstring RefsView::StateText() {
  static const wchar_t* modes[3] = {L"refs", L"calls", L"types"};
  static const wchar_t* chips[3][3] = {{L"all", L"write", L"decl"}, {L"in", L"out", L""}, {L"derived", L"base", L""}};
  int files = 0, refs = 0, lost = 0;
  if (cur_)
    for (auto& f : cur_->files) {
      files++;
      for (auto& e : f.refs) refs++, lost += e.lost;
    }
  wstring s = Format(L"mode=%s show=%s word=%s files=%d refs=%d more=%d lost=%d stale=%d busy=%d rows=%d sel=%d history=%d ms=%.0f", modes[(int)mode_],
                     chips[(int)mode_][ChipOn()], asking_.empty() ? cur_ ? cur_->word.c_str() : L"-" : (L"?" + asking_).c_str(), files, refs,
                     cur_ && cur_->more ? 1 : 0, lost, cur_ && cur_->stale ? 1 : 0, busy_ || !asking_.empty() ? 1 : 0, (int)rows_.size(), sel_, (int)history_.size(), lastMs_);
  s += L"\nsummary=" + Summary() + L"\n";
  if (rows_.empty()) s += L"empty=" + EmptyText() + L"\n";
  auto rel = [](const wstring& p) { return !g_wb->root.empty() && PathUnder(p, g_wb->root) ? PathRel(p, g_wb->root) : p; };
  for (int i = 0; i < (int)rows_.size() && i < 3000; i++) {
    const Row& r = rows_[i];
    s += Format(L"%d%s\t%d\t", i, i == sel_ ? L"*" : L"", r.depth);
    if (!r.note.empty()) s += L"note\t" + r.note;
    else if (!r.node && r.ref < 0) s += Format(L"file\t%s\t%d%s", rel(cur_->files[r.file].path).c_str(), (int)cur_->files[r.file].refs.size(), cur_->files[r.file].collapsed ? L"\t+" : L"");
    else if (!r.node) {
      const Entry& e = cur_->files[r.file].refs[r.ref];
      const wstring line = Widen(e.at.preview);
      const size_t a = std::min<size_t>(std::max(0, e.at.pvStart), line.size());
      s += Format(L"ref\t%d:%d\t%s%s%s\t", e.at.line + 1, e.at.col16 + 1, e.at.isDecl ? L"D" : L"", e.at.write ? L"W" : L"", e.lost ? L"L" : L"");
      s += line.substr(0, a) + L"[" + line.substr(a, e.at.len16) + L"]" + (a + e.at.len16 < line.size() ? line.substr(a + e.at.len16) : L"");
    } else {
      const Node& n = *r.node;
      s += Format(L"%s\t%s\t%s:%d\t%s%s%s%s%s%s\t", n.Leaf() ? L"." : n.open ? L"-" : L"+", n.item.at.name.empty() ? L"" : Widen(n.item.at.name).c_str(),
                  rel(n.item.at.path).c_str(), n.item.at.line + 1, n.item.candidate ? L"C" : L"", n.item.via ? L"V" : L"", n.recursive ? L"R" : L"",
                  n.lost ? L"L" : L"", n.item.file ? L"F" : L"", !n.item.calls && !n.item.sites.empty() ? L"N" : L"");
      s += Widen(n.item.container) + L"\t";
      for (auto& l : n.item.sites) s += Format(L"%d ", l.line + 1);
      s += L"\t" + Widen(n.item.at.label);
    }
    s += L"\n";
  }
  return s;
}

wstring RefsView::Remote(const wstring& op, const wstring& arg) {
  const int row = _wtoi(arg.c_str());
  auto rowOk = [&] { return !arg.empty() && row >= 0 && row < (int)rows_.size(); };
  if (op == L"state") return StateText();
  if (op == L"mode") {
    for (int i = 0; i < 3; i++)
      if (const wchar_t* names[3] = {L"refs", L"calls", L"types"}; arg == names[i]) return SetMode((Mode)i), L"ok";
    return L"error: mode refs|calls|types";
  }
  if (op == L"show") {  // show <n>: the n-th of the choices under the modes
    if (row < 0 || row >= (int)chips_.size()) return L"error: no such choice";
    SetChip(row);
  } else if (op == L"open" || op == L"preview" || op == L"toggle" || op == L"select" || op == L"dismiss" || op == L"tip") {
    if (!rowOk()) return L"error: no such row";
    if (op == L"tip") return RowTip(row);
    Select(row);
    if (op == L"toggle") Toggle(row);
    else if (op == L"dismiss") Dismiss(row);
    else if (op != L"select") Open(row, op == L"open");
  } else if (op == L"click" || op == L"dblclick" || op == L"chevron" || op == L"close") {  // through the mouse messages
    if (!rowOk()) return L"error: no such row";
    EnsureVisible(row);
    const float y = ListTop() + row * RowH() - scroll_ + RowH() / 2;
    const float x = op == L"chevron" ? 15 + rows_[row].depth * 12.f : op == L"close" ? W() - 22 : W() / 2;
    const LPARAM lp = MAKELPARAM(Px(x), Px(y));
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    SendMessageW(hwnd, WM_LBUTTONUP, 0, lp);
    if (op == L"dblclick") {
      SendMessageW(hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON, lp);
      SendMessageW(hwnd, WM_LBUTTONUP, 0, lp);
    }
  } else if (op == L"menu") {  // menu <row> decl|site|refs|calls|types: an item of the row's menu
    auto p = Split(arg, L' ');
    static const std::pair<const wchar_t*, int> items[] = {{L"decl", kDecl}, {L"site", kSite}, {L"refs", kFindRefs}, {L"calls", kRootCalls}, {L"types", kRootTypes}};
    if (!rowOk() || p.size() < 2) return L"error: menu <row> decl|site|refs|calls|types";
    for (auto& [name, id] : items)
      if (p[1] == name) return RunMenu(id, row), L"ok";
    return L"error: no such item";
  } else if (op == L"key") {
    static const std::pair<const wchar_t*, UINT> keys[] = {
        {L"up", VK_UP},     {L"down", VK_DOWN},     {L"left", VK_LEFT},  {L"right", VK_RIGHT}, {L"home", VK_HOME},     {L"end", VK_END},
        {L"pgup", VK_PRIOR}, {L"pgdn", VK_NEXT},    {L"enter", VK_RETURN}, {L"space", VK_SPACE}, {L"esc", VK_ESCAPE}, {L"delete", VK_DELETE},
        {L"tab", VK_TAB},   {L"f5", VK_F5},         {L"f", 'F'},         {L"h", 'H'}};
    for (auto& [name, code] : keys)
      if (arg == name) return SendMessageW(hwnd, WM_KEYDOWN, code, 0), SendMessageW(hwnd, WM_KEYUP, code, 0xC0000001), L"ok";
    return L"error: key <name>";
  } else if (op == L"refresh") Refresh();
  else if (op == L"collapse") CollapseAll();
  else if (op == L"next") Step(1);
  else if (op == L"prev") Step(-1);
  else if (op == L"history") ShowHistory();
  else if (op == L"clear") Clear();
  else if (op == L"diff") {  // as if the references had been asked for in the comparison in front
    DocPtr d = g_wb->ActiveGroup() ? g_wb->ActiveGroup()->CurrentPtr() : nullptr;
    if (!cur_ || !d || d->kind != DocKind::Diff) return L"error: no comparison in front, or no references";
    cur_->diff = d, cur_->sides[0] = NormPath(d->diffPath), cur_->sides[1] = NormPath(d->diffLeftPath);
  }
  else if (op == L"focus") FocusList();
  else if (op == L"focused") return HasFocus() ? L"list" : L"other";
  else return L"error: refs state|mode|show|open|preview|toggle|select|dismiss|tip|click|dblclick|chevron|close|menu|key|refresh|collapse|next|prev|history|clear|diff|focus|focused";
  return L"ok";
}
