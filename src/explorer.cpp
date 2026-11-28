#include "explorer.h"

#include <shlwapi.h>

#include "editor.h"
#include "files.h"
#include "scm.h"
#include "settings.h"
#include "chrome.h"
#include "workbench.h"

ExplorerView::ExplorerView() = default;
ExplorerView::~ExplorerView() = default;

static void FileIcon(const wstring& name, wchar_t& icon, D2D1_COLOR_F& col) {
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
  for (auto& m : map) {
    for (auto& x : Split(m.exts, L' ')) {
      if (x == e) {
        icon = m.icon;
        col = Hex(m.color);
        return;
      }
    }
  }
  wstring ln = Lower(name);
  if (ln == L"cmakelists.txt" || ln == L"makefile" || ln == L"dockerfile" || ln == L".gitignore" || ln == L".gitattributes") {
    icon = ic::Gear;
    col = Hex(0x8B8B8B);
    return;
  }
  icon = ic::File;
  col = g_theme.fgMuted;
}

void ExplorerView::SetRoot(const wstring& root) {
  root_.reset();
  rows_.clear();
  sel_ = hover_ = -1;
  scroll_ = 0;
  if (!root.empty()) {
    root_ = std::make_unique<Node>();
    root_->path = root;
    root_->name = PathName(root);
    root_->dir = true;
    root_->expanded = true;
    Load(root_.get());
  }
  recent_ = settings::GetList(L"recent", L"folder");
  Flatten();
  Invalidate();
}

void ExplorerView::Load(Node* n) {
  n->kids.clear();
  n->loaded = true;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW(PathJoin(n->path, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                              FIND_FIRST_EX_LARGE_FETCH);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
    if (!wcscmp(fd.cFileName, L".git")) continue;
    auto k = std::make_unique<Node>();
    k->name = fd.cFileName;
    k->path = PathJoin(n->path, fd.cFileName);
    k->dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    k->parent = n;
    n->kids.push_back(std::move(k));
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  std::sort(n->kids.begin(), n->kids.end(), [](const auto& a, const auto& b) {
    if (a->dir != b->dir) return a->dir;
    return StrCmpLogicalW(a->name.c_str(), b->name.c_str()) < 0;
  });
}

// Re-reads a directory, keeping the expansion state of children that still exist.
void ExplorerView::Reload(Node* n) {
  std::unordered_map<wstring, std::unique_ptr<Node>> old;
  for (auto& k : n->kids) old[k->name] = std::move(k);
  Load(n);
  for (auto& k : n->kids) {
    auto it = old.find(k->name);
    if (it != old.end() && it->second->dir == k->dir) {
      k = std::move(it->second);
      k->parent = n;
    }
  }
}

void ExplorerView::FlattenInto(Node* n, int depth) {
  for (auto& k : n->kids) {
    rows_.push_back(k.get());
    if (k->dir && k->expanded) {
      if (!k->loaded) Load(k.get());
      FlattenInto(k.get(), depth + 1);
    }
  }
}

void ExplorerView::Flatten() {
  Node* selNode = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_] : nullptr;
  rows_.clear();
  if (root_) FlattenInto(root_.get(), 0);
  sel_ = -1;
  if (selNode)
    for (int i = 0; i < (int)rows_.size(); i++)
      if (rows_[i] == selNode) sel_ = i;
  hover_ = -1;
}

int ExplorerView::DepthOf(Node* n) const {
  int d = 0;
  for (Node* p = n->parent; p && p != root_.get(); p = p->parent) d++;
  return d;
}

void ExplorerView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.sideBg);
  if (!root_) {
    c.Text(L"资源管理器", 20, 0, W() - 40, 35, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
    c.Text(L"尚未打开文件夹。", 20, 44, W() - 40, 22, t.fg, gfx::Fmt(gfx::Role::UI));
    float by = 76;
    c.FillRound(20, by, W() - 40, 28, 2, hover_ == -100 ? t.buttonHover : t.buttonBg);
    c.Text(L"打开文件夹", 20, by, W() - 40, 28, t.buttonFg, gfx::Fmt(gfx::Role::UI), DWRITE_TEXT_ALIGNMENT_CENTER);
    if (!recent_.empty()) {
      c.Text(L"最近", 20, 120, W() - 40, 22, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
      for (int i = 0; i < (int)recent_.size() && i < 10; i++) {
        float y = 144 + i * 40.f;
        if (hoverRecent_ == i) c.Fill(10, y, W() - 20, 38, t.hover);
        c.Text(PathName(recent_[i]), 20, y + 2, W() - 40, 18, t.link, gfx::Fmt(gfx::Role::UI));
        c.Text(recent_[i], 20, y + 19, W() - 40, 16, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
      }
    }
    return;
  }
  // header
  wstring title = root_->name;
  for (auto& ch : title) ch = towupper(ch);
  c.Icon(ic::ChevronDown, 10, 17, t.fg, gfx::Role::IconSmall);
  c.Text(title, 20, 0, W() - 130, 35, t.fg, gfx::Fmt(gfx::Role::UIBold));
  if (hot_ || HasFocus()) {
    const wchar_t acts[4] = {ic::NewFile, ic::NewFolder, ic::Refresh, ic::CollapseAll};
    for (int i = 0; i < 4; i++) {
      float x = W() - 104 + i * 24;
      if (hoverAction_ == i) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
      c.Icon(acts[i], x + 10, 17, t.fg);
    }
  }
  float top = ListTop(), rh = RowH();
  c.PushClip(0, top, W(), H() - top);
  int first = std::max(0, (int)(scroll_ / rh));
  for (int i = first; i < (int)rows_.size(); i++) {
    float y = top + i * rh - scroll_;
    if (y > H()) break;
    Node* n = rows_[i];
    int depth = DepthOf(n);
    bool sel = i == sel_, active = !n->dir && IEq(n->path, active_);
    if (sel) c.Fill(0, y, W(), rh, HasFocus() ? t.selected : t.selectedInactive);
    else if (i == hover_) c.Fill(0, y, W(), rh, t.hover);
    else if (active) c.Fill(0, y, W(), rh, t.selectedInactive);
    if (sel && HasFocus()) c.Stroke(0.5f, y + 0.5f, W() - 1, rh - 1, t.focusBorder);
    float x = 8 + depth * 12.f;
    // indent guides
    for (int d = 0; d < depth; d++) c.Fill(8 + d * 12.f + 7, y, 1, rh, Alpha(t.fgMuted, hot_ ? 0.35f : 0.15f));
    wchar_t letter = git::DecoFor(n->path);
    D2D1_COLOR_F nameCol = letter ? git::DecoColor(letter) : t.fg;
    if (n->dir) {
      c.Icon(n->expanded ? ic::ChevronDown : ic::ChevronRight, x + 7, y + rh / 2, t.fg, gfx::Role::IconSmall);
    } else {
      wchar_t icon;
      D2D1_COLOR_F col;
      FileIcon(n->name, icon, col);
      c.Icon(icon, x + 7, y + rh / 2, col, gfx::Role::IconSmall);
    }
    float nx = x + 18;
    c.Text(n->name, nx, y, W() - nx - 24, rh, nameCol, gfx::Fmt(gfx::Role::UI));
    if (letter) {
      if (n->dir) c.FillRound(W() - 18, y + rh / 2 - 3, 6, 6, 3, Alpha(nameCol, 0.8f));
      else c.Text(wstring(1, letter), W() - 24, y, 16, rh, nameCol, gfx::Fmt(gfx::Role::UISmall), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
  }
  c.PopClip();
  vbar_.total = rows_.size() * rh;
  vbar_.page = H() - top;
  vbar_.pos = scroll_;
  vbar_.SetTrack(W() - 10, top, H() - top);
  vbar_.Paint(c);
}

int ExplorerView::HitRow(float y) const {
  if (y < ListTop()) return -1;
  int i = (int)((y - ListTop() + scroll_) / RowH());
  return i >= 0 && i < (int)rows_.size() ? i : -1;
}

int ExplorerView::HitAction(float x, float y) const {
  if (!root_ || y < 4 || y > 30) return -1;
  for (int i = 0; i < 4; i++) {
    float ax = W() - 104 + i * 24;
    if (x >= ax - 1 && x < ax + 21) return i;
  }
  return -1;
}

void ExplorerView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = (float)vbar_.pos;
      Invalidate();
    }
    return;
  }
  int h = HitRow(y), a = HitAction(x, y), hr = -1;
  if (!root_) {
    h = (y >= 76 && y < 104 && x >= 20 && x < W() - 20) ? -100 : -1;
    if (y >= 144) {
      int i = (int)((y - 144) / 40);
      if (i < (int)recent_.size() && i < 10) hr = i;
    }
  }
  if (h != hover_ || a != hoverAction_ || hr != hoverRecent_ || !hot_) {
    hover_ = h, hoverAction_ = a, hoverRecent_ = hr;
    Invalidate();
    static const wchar_t* tips[4] = {L"新建文件...", L"新建文件夹...", L"刷新资源管理器", L"折叠所有文件夹"};
    if (a >= 0) ShowTip(hwnd, tips[a]);
    else if (h >= 0 && h < (int)rows_.size()) {
      // tooltip only when the name is clipped
      Node* n = rows_[h];
      float nx = 8 + DepthOf(n) * 12.f + 18;
      if (gfx::TextWidth(n->name, gfx::Fmt(gfx::Role::UI)) > W() - nx - 24) ShowTip(hwnd, n->path);
      else HideTip();
    } else HideTip();
  }
}

void ExplorerView::MouseLeave() {
  hover_ = hoverAction_ = hoverRecent_ = -1;
  HideTip();
  Invalidate();
}

void ExplorerView::Wheel(float n, bool, unsigned) {
  float maxS = std::max(0.f, rows_.size() * RowH() - (H() - ListTop()));
  scroll_ = std::clamp(scroll_ - n * RowH() * 3, 0.f, maxS);
  hover_ = -1;
  Invalidate();
}

void ExplorerView::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  HideTip();
  if (vbar_.Down(x, y)) {
    scroll_ = (float)vbar_.pos;
    Capture(true);
    return;
  }
  Focus();
  if (!root_) {
    if (hover_ == -100) g_wb->OpenFolderDialog();
    else if (hoverRecent_ >= 0) {
      wstring dir = recent_[hoverRecent_];
      if (IsDir(dir)) g_wb->OpenFolder(dir);
      else g_wb->Notify(L"文件夹不存在: " + dir, 1);
    }
    return;
  }
  int a = HitAction(x, y);
  if (a == 0) return NewEntry(false);
  if (a == 1) return NewEntry(true);
  if (a == 2) return Refresh();
  if (a == 3) return CollapseAll();
  int r = HitRow(y);
  if (b == 1) {
    if (r >= 0) sel_ = r;
    Invalidate();
    ContextMenu(r);
    return;
  }
  if (r < 0) {
    sel_ = -1;
    Invalidate();
    return;
  }
  sel_ = r;
  Activate(r, dbl);
  Invalidate();
}

void ExplorerView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  Capture(false);
}

void ExplorerView::Toggle(Node* n) {
  if (!n->dir) return;
  n->expanded = !n->expanded;
  if (n->expanded && !n->loaded) Load(n);
  Flatten();
  Invalidate();
}

void ExplorerView::Activate(int row, bool pin) {
  Node* n = rows_[row];
  if (n->dir) {
    Toggle(n);
    return;
  }
  // single click: preview tab, keeps focus here; double click / Enter: pinned tab with focus
  g_wb->OpenFile(n->path, -1, -1, -1, pin);
  if (!pin) Focus();
}

void ExplorerView::EnsureVisible(int row) {
  if (row < 0) return;
  float top = ListTop(), y = row * RowH(), page = H() - top;
  if (y < scroll_) scroll_ = y;
  else if (y + RowH() > scroll_ + page) scroll_ = y + RowH() - page;
  Invalidate();
}

bool ExplorerView::KeyDown(UINT vk, unsigned mods) {
  if (rows_.empty()) return false;
  Node* n = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_] : nullptr;
  int page = std::max(1, (int)((H() - ListTop()) / RowH()) - 1);
  switch (vk) {
    case VK_UP: sel_ = std::max(0, sel_ - 1); break;
    case VK_DOWN: sel_ = std::min((int)rows_.size() - 1, sel_ + 1); break;
    case VK_PRIOR: sel_ = std::max(0, sel_ - page); break;
    case VK_NEXT: sel_ = std::min((int)rows_.size() - 1, sel_ + page); break;
    case VK_HOME: sel_ = 0; break;
    case VK_END: sel_ = (int)rows_.size() - 1; break;
    case VK_LEFT:
      if (n && n->dir && n->expanded) Toggle(n);
      else if (n && n->parent && n->parent != root_.get()) {
        for (int i = 0; i < (int)rows_.size(); i++)
          if (rows_[i] == n->parent) sel_ = i;
      }
      break;
    case VK_RIGHT:
      if (n && n->dir && !n->expanded) Toggle(n);
      else if (n && n->dir && sel_ + 1 < (int)rows_.size()) sel_++;
      break;
    case VK_RETURN:
      if (n) Activate(sel_, true);
      break;
    case VK_SPACE:
      if (n) Activate(sel_, false);
      break;
    case VK_F2:
      if (n) Rename(n);
      break;
    case VK_DELETE:
      if (n) Delete(n);
      break;
    case 'C':
      if (n && (mods & MOD_CTRL_) && (mods & MOD_ALT_)) SetClipboardText(hwnd, n->path);
      else return false;
      break;
    default: return false;
  }
  EnsureVisible(sel_);
  return true;
}

ExplorerView::Node* ExplorerView::Find(const wstring& path, bool load) {
  if (!root_ || !PathUnder(path, root_->path)) return nullptr;
  if (IEq(path, root_->path)) return root_.get();
  wstring rel = PathRel(path, root_->path);
  Node* cur = root_.get();
  for (auto& part : Split(rel, L'\\')) {
    if (part.empty()) continue;
    if (!cur->loaded) {
      if (!load) return nullptr;
      Load(cur);
    }
    Node* next = nullptr;
    for (auto& k : cur->kids)
      if (IEq(k->name, part)) next = k.get();
    if (!next) return nullptr;
    cur = next;
  }
  return cur;
}

void ExplorerView::Reveal(const wstring& path, bool select) {
  Node* n = Find(path, true);
  if (!n) return;
  for (Node* p = n->parent; p && p != root_.get(); p = p->parent) {
    p->expanded = true;
    if (!p->loaded) Load(p);
  }
  Flatten();
  if (select) {
    for (int i = 0; i < (int)rows_.size(); i++)
      if (rows_[i] == n) sel_ = i;
    EnsureVisible(sel_);
  }
  Invalidate();
}

void ExplorerView::SetActiveFile(const wstring& path) {
  active_ = path;
  if (!path.empty() && root_ && PathUnder(path, root_->path) && settings::GetBool(L"explorer", L"autoReveal", true)) {
    Node* n = Find(path, false);
    bool visible = false;
    if (n) {
      visible = true;
      for (Node* p = n->parent; p && p != root_.get(); p = p->parent) visible &= p->expanded;
    }
    if (!visible) Reveal(path, true);
    else {
      for (int i = 0; i < (int)rows_.size(); i++)
        if (rows_[i] == n) {
          sel_ = i;
          EnsureVisible(i);
        }
    }
  }
  Invalidate();
}

void ExplorerView::OnFsChanged(const std::vector<wstring>& paths) {
  if (!root_) return;
  std::vector<Node*> dirs;
  for (auto& p : paths) {
    if (IEq(p, root_->path)) {  // overflow: reload everything loaded
      Refresh();
      return;
    }
    Node* d = Find(PathParent(p), false);
    if (d && d->loaded && std::find(dirs.begin(), dirs.end(), d) == dirs.end()) dirs.push_back(d);
  }
  if (dirs.empty()) return;
  for (Node* d : dirs) Reload(d);
  Flatten();
  Invalidate();
}

void ExplorerView::Refresh() {
  if (!root_) return;
  std::function<void(Node*)> rec = [&](Node* n) {
    if (!n->loaded) return;
    Reload(n);
    for (auto& k : n->kids)
      if (k->dir && k->loaded) rec(k.get());
  };
  rec(root_.get());
  Flatten();
  Invalidate();
}

void ExplorerView::CollapseAll() {
  if (!root_) return;
  std::function<void(Node*)> rec = [&](Node* n) {
    for (auto& k : n->kids) {
      k->expanded = false;
      rec(k.get());
    }
  };
  rec(root_.get());
  scroll_ = 0;
  Flatten();
  Invalidate();
}

ExplorerView::Node* ExplorerView::TargetDir() {
  if (!root_) return nullptr;
  Node* n = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_] : nullptr;
  if (!n) return root_.get();
  return n->dir ? n : n->parent;
}

void ExplorerView::NewEntry(bool folder) {
  Node* dir = TargetDir();
  if (!dir) return;
  wstring name;
  if (!g_wb->Prompt(folder ? L"新建文件夹" : L"新建文件", L"在 " + PathRel(dir->path, root_->path) + L" 中创建:", name)) return;
  name = Trim(name);
  if (name.empty()) return;
  std::replace(name.begin(), name.end(), L'/', L'\\');
  wstring path = PathJoin(dir->path, name);
  if (IsFile(path) || IsDir(path)) {
    g_wb->Notify(L"已存在: " + name, 1);
    return;
  }
  // create intermediate folders ("a\b\c.txt")
  wstring parent = folder ? path : PathParent(path);
  if (!IsDir(parent)) SHCreateDirectoryExW(nullptr, parent.c_str(), nullptr);
  bool ok = true;
  if (folder) ok = IsDir(path);
  else {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    ok = h != INVALID_HANDLE_VALUE;
    if (ok) CloseHandle(h);
  }
  if (!ok) {
    g_wb->Notify(L"无法创建 " + name + L": " + LastErrorText(), 2);
    return;
  }
  dir->expanded = true;
  Reload(dir);
  Reveal(path, true);
  if (!folder) g_wb->OpenFile(path);
}

void ExplorerView::Rename(Node* n) {
  if (!n || n == root_.get()) return;
  wstring name = n->name;
  if (!g_wb->Prompt(L"重命名", L"新名称:", name)) return;
  name = Trim(name);
  if (name.empty() || name == n->name) return;
  wstring target = PathJoin(PathParent(n->path), name);
  if (!MoveFileExW(n->path.c_str(), target.c_str(), 0)) {
    g_wb->Notify(L"重命名失败: " + LastErrorText(), 2);
    return;
  }
  // retarget open documents
  for (auto& d : g_wb->Docs()) {
    if (d->path.empty()) continue;
    if (IEq(d->path, n->path) || PathUnder(d->path, n->path)) {
      d->path = target + d->path.substr(n->path.size());
      d->title = PathName(d->path);
      d->tip = d->path;
      g_wb->DocChanged(d.get());
    }
  }
  Node* parent = n->parent;
  Reload(parent);
  Reveal(target, true);
}

void ExplorerView::Delete(Node* n) {
  if (!n || n == root_.get()) return;
  wstring q = (n->dir ? L"确定要删除文件夹 \"" : L"确定要删除 \"") + n->name + L"\" 吗？\n\n可以从回收站还原。";
  if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;
  // close documents under the path first
  std::vector<Doc*> victims;
  for (auto& d : g_wb->Docs())
    if (!d->path.empty() && (IEq(d->path, n->path) || PathUnder(d->path, n->path))) victims.push_back(d.get());
  for (Doc* d : victims) {
    if (!d->dirty) {
      for (int g = g_wb->GroupCount() - 1; g >= 0; g--)
        if (auto* grp = g_wb->Group(g)) grp->CloseDoc(d, false);
    }
  }
  wstring path = n->path;
  if (!MoveToRecycleBin(path)) {
    g_wb->Notify(L"删除失败: " + path, 2);
    return;
  }
  Node* parent = n->parent;
  Reload(parent);
  Flatten();
  Invalidate();
}

void ExplorerView::ContextMenu(int row) {
  Node* n = row >= 0 ? rows_[row] : nullptr;
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING, 1, L"新建文件...");
  AppendMenuW(m, MF_STRING, 2, L"新建文件夹...");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  if (n && !n->dir) {
    AppendMenuW(m, MF_STRING, 10, L"打开");
    AppendMenuW(m, MF_STRING, 11, L"在右侧打开");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(m, MF_STRING, 3, L"在文件资源管理器中显示\tShift+Alt+R");
  AppendMenuW(m, MF_STRING, 4, L"在集成终端中打开");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (n ? 0 : MF_GRAYED), 5, L"复制路径\tShift+Alt+C");
  AppendMenuW(m, MF_STRING | (n ? 0 : MF_GRAYED), 6, L"复制相对路径");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (n ? 0 : MF_GRAYED), 7, L"重命名...\tF2");
  AppendMenuW(m, MF_STRING | (n ? 0 : MF_GRAYED), 8, L"删除\tDelete");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  wstring path = n ? n->path : root_->path;
  wstring dir = n ? (n->dir ? n->path : PathParent(n->path)) : root_->path;
  switch (cmd) {
    case 1: NewEntry(false); break;
    case 2: NewEntry(true); break;
    case 3: RevealInExplorer(path); break;
    case 4: g_wb->NewTerminal(dir); break;
    case 5: SetClipboardText(hwnd, path); break;
    case 6: SetClipboardText(hwnd, PathRel(path, root_->path)); break;
    case 7: Rename(n); break;
    case 8: Delete(n); break;
    case 10: g_wb->OpenFile(path); break;
    case 11: {
      g_wb->SplitEditor(false);
      g_wb->OpenFile(path, -1, -1, 1);
      break;
    }
  }
}
