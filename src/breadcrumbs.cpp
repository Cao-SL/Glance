#include "breadcrumbs.h"

#include <thread>

#include "doc.h"
#include "editor.h"
#include "outline.h"
#include "popuplist.h"
#include "settings.h"
#include "workbench.h"

namespace {
enum { TIMER_CARET = 1, TIMER_TEXT = 2 };
constexpr float kPad = 8, kChevron = 16, kIconW = 20, kMaxSeg = 280;

bool g_enabled = true, g_enabledRead = false;

// as the explorer shows files
void FileIcon(const wstring& name, wchar_t& icon, D2D1_COLOR_F& col) {
  wstring e = PathExt(name);
  struct M {
    const wchar_t* exts;
    wchar_t icon;
    uint32_t color;
  };
  static const M map[] = {
      {L"c h cc cpp cxx hpp hh hxx inl ipp", ic::FileCode, 0x519ABA},
      {L"cs", ic::FileCode, 0x68217A},
      {L"js mjs cjs jsx", ic::FileCode, 0xCBCB41},
      {L"ts tsx mts", ic::FileCode, 0x3178C6},
      {L"py pyw pyi", ic::FileCode, 0x3572A5},
      {L"rs", ic::FileCode, 0xDEA584},
      {L"go", ic::FileCode, 0x00ADD8},
      {L"java kt kts scala", ic::FileCode, 0xB07219},
      {L"rb php lua pl swift dart r", ic::FileCode, 0xA074C4},
      {L"html htm xml xaml svg vue", ic::Code, 0xE37933},
      {L"css scss less sass", ic::Color, 0x519ABA},
      {L"json jsonc json5", ic::Json, 0xCBCB41},
      {L"md markdown mdx rst", ic::Markdown, 0x519ABA},
      {L"txt log", ic::Text, 0x8B8B8B},
      {L"sh bash zsh ps1 psm1 bat cmd", ic::Terminal, 0x89E051},
      {L"yml yaml toml ini cfg conf properties env editorconfig", ic::Gear, 0x8B8B8B},
      {L"png jpg jpeg gif bmp ico webp tif tiff", ic::FileMedia, 0xA074C4},
      {L"zip 7z rar gz tgz xz bz2 tar", ic::FileZip, 0xAFB42B},
      {L"pdf", ic::FilePdf, 0xE34C26},
      {L"exe dll lib obj o so a pdb bin dat", ic::FileBinary, 0x8B8B8B},
      {L"sql db sqlite", ic::Database, 0xDAD8D8},
  };
  for (auto& m : map)
    for (auto& x : Split(m.exts, L' '))
      if (x == e) {
        icon = m.icon;
        col = Hex(m.color);
        return;
      }
  wstring ln = Lower(name);
  if (ln == L"cmakelists.txt" || ln == L"makefile" || ln == L"dockerfile" || ln == L".gitignore" ||
      ln == L".gitattributes") {
    icon = ic::Gear;
    col = Hex(0x8B8B8B);
    return;
  }
  icon = ic::File;
  col = Hex(0x8B8B8B);
}

wstring DirName(const wstring& p) {
  wstring n = PathName(p);
  if (n.empty()) n = p;
  while (n.size() > 1 && (n.back() == L'\\' || n.back() == L'/')) n.pop_back();
  return n;
}
}  // namespace

bool Breadcrumbs::Enabled() {
  if (!g_enabledRead) {
    g_enabled = settings::GetBool(L"editor", L"breadcrumbs", true);
    g_enabledRead = true;
  }
  return g_enabled;
}

void Breadcrumbs::SetEnabled(bool on) {
  g_enabled = on;
  g_enabledRead = true;
  settings::SetBool(L"editor", L"breadcrumbs", on);
  if (!on) PopupList::Get().Close(false);
  if (g_wb)
    for (int i = 0; i < g_wb->GroupCount(); i++) g_wb->Group(i)->UpdateCrumbs();
}

Breadcrumbs::~Breadcrumbs() {
  *alive_ = false;
  if (PopupList::Get().OpenedBy(this)) PopupList::Get().Close(false);
}

bool Breadcrumbs::Wanted() const {
  Doc* d = g_->Current();
  return Enabled() && d && d->kind != DocKind::Diff && d->kind != DocKind::Preview;
}

int Breadcrumbs::CaretLine() const {
  return (int)g_->sci(SCI_LINEFROMPOSITION, g_->sci(SCI_GETCURRENTPOS));
}

void Breadcrumbs::DocShown() {
  KillTimer(hwnd, TIMER_CARET);
  KillTimer(hwnd, TIMER_TEXT);
  Rebuild(true, false);
}

void Breadcrumbs::CaretMoved() {
  if (IsWindowVisible(hwnd) && tree_) SetTimer(hwnd, TIMER_CARET, 100, nullptr);
}

void Breadcrumbs::TextChanged() {
  if (IsWindowVisible(hwnd) && treeDoc_.lock()) SetTimer(hwnd, TIMER_TEXT, 350, nullptr);
}

void Breadcrumbs::Timer(UINT_PTR id) {
  KillTimer(hwnd, id);
  if (id == TIMER_CARET) {
    if (CaretLine() != caretLine_) Rebuild(false, false);
  } else if (id == TIMER_TEXT) Rebuild(true, false);
}

void Breadcrumbs::PathSegs(Doc* d, std::vector<Seg>& out) {
  if (d->path.empty()) {  // untitled
    Seg s{Kind::File, d->title, L""};
    FileIcon(d->title, s.icon, s.color);
    out.push_back(std::move(s));
    return;
  }
  wstring root = g_wb ? g_wb->root : L"";
  bool inRoot = !root.empty() && PathUnder(d->path, root);
  std::vector<wstring> dirs;  // the folders from the workspace (else the drive) down
  for (wstring p = PathParent(d->path); !p.empty() && dirs.size() < 64;) {
    if (inRoot && IEq(p, root)) break;
    dirs.push_back(p);
    wstring up = PathParent(p);
    if (up.empty() || IEq(up, p)) break;
    p = up;
  }
  std::reverse(dirs.begin(), dirs.end());
  for (auto& p : dirs) out.push_back(Seg{Kind::Folder, DirName(p), p});
  Seg f{Kind::File, PathName(d->path), d->path};
  FileIcon(f.text, f.icon, f.color);
  out.push_back(std::move(f));
}

void Breadcrumbs::EnsureTree(bool sync) {
  DocPtr d = treeDoc_.lock();
  if (!d || g_->Attached() != d.get()) return;
  if (tree_ && treeVersion_ == d->version) return;
  size_t len = (size_t)g_->sci(SCI_GETLENGTH);
  if (len > outline::kMaxBytes) {
    tree_.reset();
    return;
  }
  if (auto t = outline::Cached(d.get(), len)) {  // (the outline view built it)
    tree_ = t;
    treeVersion_ = d->version;
    return;
  }
  if (building_ && !sync) return;  // the one being built comes
  const char* p = (const char*)g_->sci(SCI_GETCHARACTERPOINTER);
  string text = p ? string(p, len) : string();
  std::shared_ptr<const sym::DocSymbols> cached;
  if (d->syms && d->symsVersion == d->version && d->symsLang == d->lang && d->symsLen == (int64_t)len)
    cached = d->syms;
  uint64_t version = d->version;
  const Lang* lang = d->lang;
  if (sync || len <= outline::kAsyncBytes) {
    auto t = outline::Build(lang, text, cached);
    outline::Store(d.get(), t, version, lang, len);
    tree_ = t;
    treeVersion_ = version;
    building_ = false;
    gen_++;
    return;
  }
  uint64_t gen = ++gen_;
  building_ = true;
  std::weak_ptr<bool> alive = alive_;
  std::weak_ptr<Doc> wd = d;
  StartJob([this, alive, gen, wd, lang, version, len, cached, text = std::move(text)]() {
    auto t = outline::Build(lang, text, cached);
    RunOnUI([this, alive, gen, wd, t, version, lang, len] {
      auto a = alive.lock();
      if (!a || !*a || gen != gen_) return;
      building_ = false;
      DocPtr d = wd.lock();
      if (!d) return;
      outline::Store(d.get(), t, version, lang, len);
      if (treeDoc_.lock() != d) return;
      tree_ = t;
      treeVersion_ = version;
      Rebuild(false, false);
      if (d->version != version) SetTimer(hwnd, TIMER_TEXT, 350, nullptr);  // edited meanwhile
    });
  }, [this, alive, gen] {
    if (auto a = alive.lock(); a && *a && gen == gen_) building_ = false;
  });
}

void Breadcrumbs::Rebuild(bool buildTree, bool sync) {
  DocPtr d = g_->CurrentPtr();
  std::vector<Seg> segs;
  if (d && Wanted()) {
    PathSegs(d.get(), segs);
    pathKey_ = d->path + L"|" + d->title + L"|" + (g_wb ? g_wb->root : L"");
    bool symbols = d->kind == DocKind::Text && !d->loading && !d->binary && d->sdoc && g_->Attached() == d.get() &&
                   outline::Supported(d->lang);
    if (symbols) {
      if (treeDoc_.lock() != d) {
        tree_.reset();
        treeDoc_ = d;
        treeVersion_ = 0;
        building_ = false;
        gen_++;
      }
      if (buildTree || !tree_) EnsureTree(sync);
      else if (treeVersion_ != d->version)
        if (auto t = outline::Cached(d.get(), (size_t)g_->sci(SCI_GETLENGTH))) {
          tree_ = t;
          treeVersion_ = d->version;
        }
      caretLine_ = CaretLine();
      if (tree_)
        for (int n : outline::Chain(*tree_, caretLine_)) {
          auto it = outline::Get(*tree_, n);
          Seg s{Kind::Symbol, it.name, L"", n, it.glyph, it.color};
          segs.push_back(std::move(s));
        }
    } else {
      tree_.reset();
      treeDoc_.reset();
      building_ = false;
      gen_++;
    }
  } else {
    pathKey_.clear();
    tree_.reset();
    treeDoc_.reset();
  }
  bool same = segs.size() == segs_.size();
  for (size_t i = 0; same && i < segs.size(); i++)
    same = segs[i].kind == segs_[i].kind && segs[i].text == segs_[i].text && segs[i].path == segs_[i].path &&
           segs[i].node == segs_[i].node;
  if (same) return;
  // a dropdown of a segment that changed goes
  auto& pop = PopupList::Get();
  if (pop.OpenedBy(this)) {
    bool keep = false;
    for (size_t i = 0; i < segs.size() && i < segs_.size(); i++)
      if (pop.OpenedBy(this, (int)i)) keep = segs[i].kind == segs_[i].kind && segs[i].text == segs_[i].text;
    if (!keep) pop.Close(false);
  }
  segs_ = std::move(segs);
  laidW_ = -1;
  if (hover_ >= (int)segs_.size()) hover_ = -1;
  Invalidate();
}

void Breadcrumbs::Layout() {
  laidW_ = W();
  auto* f = gfx::Fmt(gfx::Role::UI);
  int n = (int)segs_.size();
  for (auto& s : segs_) s.w = std::min(kMaxSeg, (s.icon ? kIconW : 0) + gfx::TextWidth(s.text, f) + 2);
  float ellW = gfx::TextWidth(L"…", f) + 6;
  auto width = [&](int first) {
    float w = kPad * 2 + (first > 0 ? ellW + kChevron : 0);
    for (int i = first; i < n; i++) w += segs_[i].w + (i + 1 < n ? kChevron : 0);
    return w;
  };
  first_ = 0;
  while (first_ < n - 1 && width(first_) > W()) first_++;
  float x = kPad + (first_ > 0 ? ellW + kChevron : 0);
  for (int i = 0; i < n; i++) {
    if (i < first_) {
      segs_[i].x = 0;
      continue;
    }
    segs_[i].x = x;
    if (i == n - 1) segs_[i].w = std::max(std::min(segs_[i].w, W() - kPad - x), std::min(segs_[i].w, 24.f));
    x += segs_[i].w + kChevron;
  }
}

int Breadcrumbs::HitSeg(float x) const {
  for (int i = first_; i < (int)segs_.size(); i++)
    if (x >= segs_[i].x - 4 && x < segs_[i].x + segs_[i].w + 4) return i;
  return -1;
}

void Breadcrumbs::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.editorBg);
  if (Doc* d = g_->Current(); d && d->path + L"|" + d->title + L"|" + (g_wb ? g_wb->root : L"") != pathKey_)
    Rebuild(false, false);  // renamed (saved as)
  if (laidW_ != W()) Layout();
  auto* f = gfx::Fmt(gfx::Role::UI);
  auto& pop = PopupList::Get();
  float cy = H() / 2;
  D2D1_COLOR_F normal = Alpha(t.fg, 0.8f);
  if (first_ > 0) c.Text(L"…", kPad, 0, 30, H(), t.fgMuted, f);
  for (int i = first_; i < (int)segs_.size(); i++) {
    const Seg& s = segs_[i];
    bool open = pop.OpenedBy(this, i), hot = i == hover_;
    if (open) c.FillRound(s.x - 4, 1, s.w + 8, H() - 2, 3, t.selected);
    else if (hot) c.FillRound(s.x - 4, 1, s.w + 8, H() - 2, 3, t.hover);
    float tx = s.x;
    if (s.icon) {
      c.Icon(s.icon, s.x + 8, cy, s.color, gfx::Role::IconSmall);
      tx += kIconW;
    }
    if (s.x + s.w > tx) {
      c.PushClip(tx, 0, s.x + s.w - tx, H());
      c.Text(s.text, tx, 0, std::max(s.x + s.w - tx, gfx::TextWidth(s.text, f) + 4), H(), open || hot ? t.fg : normal, f);
      c.PopClip();
    }
    if (i == first_ && first_ > 0)
      c.Icon(ic::ChevronRight, s.x - kChevron / 2, cy, t.fgMuted, gfx::Role::IconSmall);
    if (i + 1 < (int)segs_.size()) c.Icon(ic::ChevronRight, s.x + s.w + kChevron / 2, cy, t.fgMuted, gfx::Role::IconSmall);
  }
}

void Breadcrumbs::MouseMove(float x, float, unsigned) {
  int h = HitSeg(x);
  if (h != hover_) {
    hover_ = h;
    Invalidate();
  }
}

void Breadcrumbs::MouseLeave() {
  if (hover_ >= 0) {
    hover_ = -1;
    Invalidate();
  }
}

void Breadcrumbs::MouseDown(float x, float, int b, unsigned, bool) {
  if (b != 0) return;
  int i = HitSeg(x);
  if (i < 0) return;
  g_wb->SetActiveGroup(g_);
  auto& pop = PopupList::Get();
  if (pop.OpenedBy(this, i)) {  // a second click closes it
    pop.Close(true);
    return;
  }
  OpenSeg(i);
}

void Breadcrumbs::OpenFolder(const wstring& dir, const wstring& current, float x, int tag) {
  struct E {
    wstring name;
    bool dir;
  };
  std::vector<E> es;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW(PathJoin(dir, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                              FIND_FIRST_EX_LARGE_FETCH);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") || !wcscmp(fd.cFileName, L".git")) continue;
      es.push_back({fd.cFileName, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
    } while (es.size() < 5000 && FindNextFileW(h, &fd));
    FindClose(h);
  }
  std::sort(es.begin(), es.end(), [](const E& a, const E& b) {
    if (a.dir != b.dir) return a.dir;
    return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
  });
  std::vector<PopupItem> items;
  int sel = 0;
  std::weak_ptr<bool> alive = alive_;
  for (auto& e : es) {
    PopupItem it;
    wstring path = PathJoin(dir, e.name);
    it.label = e.name;
    if (e.dir) {
      it.icon = ic::Folder;
      it.accept = [this, alive, path, x, tag] {
        if (auto a = alive.lock(); a && *a) OpenFolder(path, L"", x, tag);  // its entries
      };
    } else {
      FileIcon(e.name, it.icon, it.iconColor);
      it.colored = true;
      it.accept = [path] {
        g_wb->PushNav();
        g_wb->OpenFile(path);
      };
    }
    if (!current.empty() && IEq(path, current)) {
      it.current = true;
      sel = (int)items.size();
    }
    items.push_back(std::move(it));
  }
  POINT p{Px(x - 6), Px(H())};
  MapWindowPoints(hwnd, g_mainHwnd, &p, 1);
  auto& pop = PopupList::Get();
  wstring root = g_wb ? g_wb->root : L"";
  wstring shown = !root.empty() && PathUnder(dir, root) && !IEq(dir, root) ? PathRel(dir, root) : DirName(dir);
  pop.Open(std::move(items), sel, shown + L" — 输入以筛选", p.x, p.y, 0, this, tag);
  pop.onClose = [this, alive] {
    if (auto a = alive.lock(); a && *a) Invalidate();
  };
  Invalidate();
}

void Breadcrumbs::OpenSeg(int i) {
  if (i < 0 || i >= (int)segs_.size()) return;
  const Seg& s = segs_[i];
  if (s.kind == Kind::Folder) {
    wstring child = i + 1 < (int)segs_.size() ? segs_[i + 1].path : L"";
    OpenFolder(s.path, child, s.x, i);
    return;
  }
  if (s.kind == Kind::File) {
    if (s.path.empty()) return;  // untitled
    OpenFolder(PathParent(s.path), s.path, s.x, i);
    return;
  }
  if (!tree_) return;
  auto self = outline::Get(*tree_, s.node);
  std::vector<PopupItem> items;
  int sel = 0;
  std::weak_ptr<bool> alive = alive_;
  std::shared_ptr<const OutlineTree> tree = tree_;
  for (int k : outline::Children(*tree_, self.parent)) {
    auto it = outline::Get(*tree_, k);
    PopupItem p;
    p.label = it.name;
    p.icon = it.glyph;
    p.iconColor = it.color;
    p.colored = true;
    p.detail = Format(L"%d", it.line + 1);
    if (k == s.node) {
      p.current = true;
      sel = (int)items.size();
    }
    EditorGroup* g = g_;
    int line = it.line, col = it.col16, len = it.len16;
    p.accept = [alive, g, line, col, len] {
      if (auto a = alive.lock(); !a || !*a) return;
      g_wb->PushNav();
      g->GotoLine(line + 1, col + 1, len);
    };
    items.push_back(std::move(p));
  }
  POINT p{Px(s.x + (s.icon ? 0 : 0) - 6), Px(H())};
  MapWindowPoints(hwnd, g_mainHwnd, &p, 1);
  auto& pop = PopupList::Get();
  pop.Open(std::move(items), sel, L"符号 — 输入以筛选", p.x, p.y, 0, this, i);
  pop.onClose = [this, alive] {
    if (auto a = alive.lock(); a && *a) Invalidate();
  };
  Invalidate();
}

wstring Breadcrumbs::Remote(const wstring& op, const wstring& arg) {
  auto& pop = PopupList::Get();
  auto flush = [&] {
    KillTimer(hwnd, TIMER_CARET);
    KillTimer(hwnd, TIMER_TEXT);
    Rebuild(true, true);
    Layout();
  };
  auto click = [&](int i) -> bool {
    if (i < first_ || i >= (int)segs_.size() || !IsWindowVisible(hwnd)) return false;
    LPARAM lp = MAKELPARAM(Px(segs_[i].x + segs_[i].w / 2), Px(H() / 2));
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, lp);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    SendMessageW(hwnd, WM_LBUTTONUP, 0, lp);
    return true;
  };
  if (op == L"crumbs") {
    if (!Wanted()) return L"shown=0";
    flush();
    static const wchar_t* kinds[] = {L"folder", L"file", L"symbol"};
    wstring s = Format(L"shown=%d first=%d n=%d w=%.0f h=%.0f\n", IsWindowVisible(hwnd) ? 1 : 0, first_,
                       (int)segs_.size(), W(), H());
    for (int i = 0; i < (int)segs_.size(); i++)
      s += Format(L"%d\t%s\t%s\t%s\n", i, kinds[(int)segs_[i].kind], segs_[i].text.c_str(),
                  i < first_ ? L"hidden" : L"shown");
    return s;
  }
  if (op == L"crumbclick") {
    flush();
    if (!click(_wtoi(arg.c_str()))) return L"error: no such segment shown";
    return pop.State();
  }
  if (op == L"crumbpick") {
    int i = -1, row = -1;
    if (swscanf_s(arg.c_str(), L"%d %d", &i, &row) != 2) return L"error: crumbpick <segment> <row>";
    if (!pop.OpenedBy(this, i)) {
      flush();
      if (!click(i)) return L"error: no such segment shown";
    }
    if (!pop.AcceptRow(row)) return L"error: no such row";
    return L"ok";
  }
  if (op == L"crumbpopup") return pop.State();
  if (op == L"crumbfilter") {
    pop.SetFilter(arg);
    return pop.State();
  }
  if (op == L"crumbclose") {
    pop.Close(true);
    return L"ok";
  }
  return L"error: crumbs|crumbclick <i>|crumbpick <i> <row>|crumbpopup|crumbfilter <text>|crumbclose";
}
