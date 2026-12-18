#include "reviewview.h"

#include "chrome.h"
#include "explorer.h"
#include "localhistory.h"
#include "review.h"
#include "settings.h"
#include "workbench.h"

namespace {
const wchar_t* LetterTip(wchar_t l) { return l == L'A' ? L"新建" : l == L'D' ? L"已删除" : L"已修改"; }
D2D1_COLOR_F LetterColor(wchar_t l) {
  return l == L'A' ? g_theme.gitAdded : l == L'D' ? g_theme.gitDeleted : g_theme.gitModified;
}
}  // namespace

void ReviewView::Update() {
  int n = (int)review::Entries().size();
  if (sel_ >= n) sel_ = n - 1;
  hover_ = -1, hoverAction_ = -1;
  ClampScroll();
  Invalidate();
}

void ReviewView::ClampScroll() {
  float maxS = std::max(0.f, review::Entries().size() * RowH() - (H() - ListTop()));
  scroll_ = std::clamp(scroll_, 0.f, maxS);
}

int ReviewView::HitRow(float y) const {
  if (y < ListTop()) return -1;
  int i = (int)((y - ListTop() + scroll_) / RowH());
  return i >= 0 && i < (int)review::Entries().size() ? i : -1;
}

int ReviewView::HitAction(float x, float y) const {
  if (HitRow(y) < 0) return -1;
  float x0 = W() - 84;
  if (x < x0 || x >= x0 + 72) return -1;
  return (int)((x - x0) / 24);
}

int ReviewView::HitHead(float x, float y) const {
  if (y < 6 || y >= 28 || review::Entries().empty()) return -1;
  float x0 = W() - 58;
  if (x < x0 || x >= x0 + 48) return -1;
  return (int)((x - x0) / 24);
}

void ReviewView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  auto& list = review::Entries();
  c.Fill(0, 0, W(), H(), t.sideBg);
  c.Text(L"变更审阅", 20, 0, W() - 90, 35, t.fg, gfx::Fmt(gfx::Role::UIBold));
  if (!review::Enabled()) {
    c.Text(L"打开文件夹后，这里会列出被其他程序修改的文件。", 20, 40, W() - 40, 22, t.fgMuted, gfx::Fmt(gfx::Role::UI));
    return;
  }
  if (!list.empty() && (hot_ || HasFocus())) {
    const wchar_t acts[2] = {ic::Check, ic::Discard};
    for (int i = 0; i < 2; i++) {
      float x = W() - 58 + i * 24;
      if (hoverHead_ == i) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
      c.Icon(acts[i], x + 10, 17, t.fg);
    }
  }
  // summary line
  int added = 0, removed = 0;
  for (auto& e : list) added += e.added, removed += e.removed;
  wstring since = L"检查点 " + review::TimeText(review::CheckpointTime());
  if (!list.empty()) since += Format(L" · %d 个文件", (int)list.size());
  float sumW = W() - 40;
  if (!list.empty()) {
    wstring plus = Format(L"+%d", added), minus = Format(L"−%d", removed);
    float wm = gfx::TextWidth(minus, gfx::Fmt(gfx::Role::UISmall)), wp = gfx::TextWidth(plus, gfx::Fmt(gfx::Role::UISmall));
    sumW -= wm + wp + 14;
    c.Text(minus, W() - 14 - wm, 33, wm + 2, 22, t.gitDeleted, gfx::Fmt(gfx::Role::UISmall));
    c.Text(plus, W() - 20 - wm - wp, 33, wp + 2, 22, t.gitAdded, gfx::Fmt(gfx::Role::UISmall));
  }
  if (sumW > 20) c.Text(since, 20, 33, sumW, 22, t.fgMuted, gfx::Fmt(gfx::Role::UISmall));
  c.Fill(0, ListTop() - 3, W(), 1, t.border);
  if (list.empty()) {
    if (!wrap_) wrap_ = gfx::MakeFormat(gfx::UiFont(), 13, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
    c.Text(L"自检查点以来，没有文件被其他程序修改。\n\n"
           L"终端里的命令行工具（例如 Claude Code）、脚本或其他程序改过的文件会出现在这里：逐个查看差异，"
           L"接受或还原，不必先提交。",
           20, ListTop() + 8, W() - 40, H() - ListTop() - 8, t.fgMuted, wrap_.Get());
    return;
  }
  float top = ListTop(), rh = RowH();
  c.PushClip(0, top, W(), H() - top);
  int first = std::max(0, (int)(scroll_ / rh));
  auto sm = gfx::Fmt(gfx::Role::UISmall);
  for (int i = first; i < (int)list.size(); i++) {
    float y = top + i * rh - scroll_;
    if (y > H()) break;
    auto& e = list[i];
    bool sel = i == sel_;
    if (sel) c.Fill(0, y, W(), rh, HasFocus() ? t.selected : t.selectedInactive);
    else if (i == hover_) c.Fill(0, y, W(), rh, t.hover);
    if (sel && HasFocus()) c.Stroke(0.5f, y + 0.5f, W() - 1, rh - 1, t.focusBorder);
    D2D1_COLOR_F col = LetterColor(e.letter);
    c.Icon(e.letter == L'D' ? ic::Remove : e.letter == L'A' ? ic::Add : ic::Edit, 19, y + rh / 2, col, gfx::Role::IconSmall);
    // right side: actions on the hovered row, otherwise the line counts
    float right;
    if (i == hover_) {
      const wchar_t acts[3] = {ic::GoToFile, ic::Discard, ic::Check};
      for (int a = 0; a < 3; a++) {
        float x = W() - 84 + a * 24;
        if (hoverAction_ == a) c.FillRound(x, y, 22, rh, 4, t.hover);
        c.Icon(acts[a], x + 11, y + rh / 2, t.fg);
      }
      right = W() - 88;
    } else {
      right = W() - 14;
      if (!e.hasBase) {
        float w = gfx::TextWidth(L"?", sm);
        c.Text(L"?", right - w, y, w + 2, rh, t.fgMuted, sm);
        right -= w + 6;
      } else {
        if (e.removed) {
          wstring s = Format(L"−%d", e.removed);
          float w = gfx::TextWidth(s, sm);
          c.Text(s, right - w, y, w + 2, rh, t.gitDeleted, sm);
          right -= w + 6;
        }
        if (e.added) {
          wstring s = Format(L"+%d", e.added);
          float w = gfx::TextWidth(s, sm);
          c.Text(s, right - w, y, w + 2, rh, t.gitAdded, sm);
          right -= w + 6;
        }
      }
    }
    wstring name = PathName(e.path), dir = PathRel(PathParent(e.path), g_wb->root);
    float nx = 32, avail = right - nx;
    if (avail <= 0) continue;
    float nw = std::min(avail, gfx::TextWidth(name, gfx::Fmt(gfx::Role::UI)) + 1);
    c.Text(name, nx, y, nw, rh, e.letter == L'D' ? t.fgMuted : col, gfx::Fmt(gfx::Role::UI));
    if (!dir.empty() && avail - nw > 24) c.Text(dir, nx + nw + 8, y, avail - nw - 8, rh, t.fgMuted, sm);
  }
  c.PopClip();
  vbar_.total = list.size() * rh;
  vbar_.page = H() - top;
  vbar_.pos = scroll_;
  vbar_.SetTrack(W() - 10, top, H() - top);
  vbar_.Paint(c);
}

void ReviewView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = (float)vbar_.pos;
      Invalidate();
    }
    return;
  }
  int h = HitRow(y), a = HitAction(x, y), hd = HitHead(x, y);
  if (h == hover_ && a == hoverAction_ && hd == hoverHead_ && hot_) return;
  hover_ = h, hoverAction_ = a, hoverHead_ = hd;
  Invalidate();
  static const wchar_t* rowTips[3] = {L"打开文件", L"还原到检查点", L"接受更改"};
  static const wchar_t* headTips[2] = {L"全部接受（新建检查点）", L"全部还原到检查点"};
  if (hd >= 0) ShowTip(hwnd, headTips[hd]);
  else if (a >= 0) ShowTip(hwnd, rowTips[a]);
  else if (h >= 0) {
    auto& e = review::Entries()[h];
    wstring tip = PathRel(e.path, g_wb->root) + L" — " + LetterTip(e.letter) + L"，" + review::TimeText(e.time);
    if (!e.hasBase) tip += L"（更改前的内容未知）";
    ShowTip(hwnd, tip);
  } else HideTip();
}

void ReviewView::MouseLeave() {
  hover_ = hoverAction_ = hoverHead_ = -1;
  HideTip();
  Invalidate();
}

void ReviewView::Wheel(float n, bool, unsigned) {
  scroll_ -= n * RowH() * 3;
  ClampScroll();
  hover_ = -1;
  Invalidate();
}

void ReviewView::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  HideTip();
  if (vbar_.Down(x, y)) {
    scroll_ = (float)vbar_.pos;
    Capture(true);
    return;
  }
  Focus();
  int hd = HitHead(x, y);
  if (hd == 0) return AcceptAll();
  if (hd == 1) return RevertAll();
  int r = HitRow(y);
  sel_ = r;
  Invalidate();
  if (b == 1) return ContextMenu(r);
  if (r < 0) return;
  switch (HitAction(x, y)) {
    case 0: return OpenFile(r);
    case 1: return Revert(r);
    case 2: return Accept(r);
  }
  if (dbl) OpenFile(r);
  else OpenDiff(r);
}

void ReviewView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  Capture(false);
}

void ReviewView::EnsureVisible(int row) {
  float y = row * RowH(), page = H() - ListTop();
  if (y < scroll_) scroll_ = y;
  else if (y + RowH() > scroll_ + page) scroll_ = y + RowH() - page;
  ClampScroll();
}

bool ReviewView::KeyDown(UINT vk, unsigned) {
  int n = (int)review::Entries().size();
  if (!n) return false;
  switch (vk) {
    case VK_UP:
    case VK_DOWN:
      sel_ = std::clamp(sel_ + (vk == VK_DOWN ? 1 : -1), 0, n - 1);
      EnsureVisible(sel_);
      Invalidate();
      return true;
    case VK_HOME:
    case VK_END:
      sel_ = vk == VK_HOME ? 0 : n - 1;
      EnsureVisible(sel_);
      Invalidate();
      return true;
    case VK_RETURN:
    case VK_SPACE:
      if (sel_ >= 0) OpenDiff(sel_);
      return true;
    case VK_DELETE:
      if (sel_ >= 0) Revert(sel_);
      return true;
  }
  return false;
}

void ReviewView::OpenDiff(int row) {
  if (row < 0 || row >= (int)review::Entries().size()) return;
  wstring path = review::Entries()[row].path;
  g_wb->OpenReviewDiff(path);
}

void ReviewView::OpenFile(int row) {
  if (row < 0 || row >= (int)review::Entries().size()) return;
  wstring path = review::Entries()[row].path;
  // (a network path is not looked at here, the share may be slow: the entry says whether it was deleted, and OpenFile
  // looks on a worker)
  if (IsNetworkPath(path) ? review::Entries()[row].letter != L'D' : IsFile(path)) g_wb->OpenFile(path);
  else g_wb->Notify(L"文件已被删除: " + path, 1);
}

// What happens to the content a revert overwrites (review::Revert: local history keeps it, lhist::Keep "prerevert"; what
// it cannot keep - history off, binary, larger than [history] maxFileKB - goes to the Recycle Bin first).
static wstring RevertKeeps() {
  if (!lhist::Enabled() || g_wb->root.empty()) return L"当前内容会先移到回收站，可以从回收站找回。";
  int kb = std::clamp(settings::GetInt(L"history", L"maxFileKB", 4096), 1, 65536);
  wstring limit = kb % 1024 == 0 ? Format(L"%d MB", kb / 1024) : Format(L"%d KB", kb);
  return L"当前内容会先保存到本地历史 (二进制文件或大于 " + limit + L" 的文件移到回收站)，可以找回。";
}

void ReviewView::Revert(int row) {
  if (row < 0 || row >= (int)review::Entries().size()) return;
  review::Entry e = review::Entries()[row];
  if (!e.hasBase) {
    g_wb->Notify(L"不知道 " + PathName(e.path) + L" 更改前的内容，无法还原。", 1);
    return;
  }
  wstring what = e.letter == L'A' ? L"这个文件是检查点之后新建的，还原会把它移到回收站。"
               : e.letter == L'D' ? L"这个文件已被删除，还原会按检查点时的内容重新创建它。"
                                  : L"文件会恢复为检查点时的内容。" + RevertKeeps();
  if (g_wb->Ask(L"还原 " + PathName(e.path) + L"？\n\n" + what, MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;
  if (IsNetworkPath(e.path)) {  // (kept in local history, moved or written on a worker: the share may be slow)
    auto late = std::make_shared<bool>(false);
    wstring name = PathName(e.path);
    *late = review::RevertSoon({e.path}, [late, name](const std::vector<wstring>& errors) {
      if (!errors.empty()) g_wb->Notify(L"还原失败: " + errors[0], 2);
      else if (*late) g_wb->Notify(L"已还原 " + name);
    });
    if (*late) g_wb->Notify(L"正在还原 " + name + L"（网络位置）…");
    return;
  }
  wstring err;
  if (!review::Revert(e.path, &err)) g_wb->Notify(L"还原失败: " + err, 2);
}

void ReviewView::Accept(int row) {
  if (row < 0 || row >= (int)review::Entries().size()) return;
  wstring path = review::Entries()[row].path;
  review::Accept(path);
}

void ReviewView::AcceptAll() {
  if (review::Entries().empty()) return;
  review::NewCheckpoint();
  g_wb->Notify(L"已接受全部更改，并新建检查点。", 0);
}

void ReviewView::RevertAll() {
  std::vector<review::Entry> list = review::Entries();
  if (list.empty()) return;
  int unknown = 0;
  for (auto& e : list)
    if (!e.hasBase) unknown++;
  wstring msg = Format(L"把 %d 个文件全部还原到检查点时的内容？\n\n检查点之后新建的文件移到回收站，其他文件的", (int)list.size() - unknown) +
                RevertKeeps();
  if (unknown) msg += Format(L"\n\n另有 %d 个文件更改前的内容未知，不会改动。", unknown);
  if (g_wb->Ask(msg, MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;
  std::vector<wstring> net;
  for (auto& e : list)
    if (e.hasBase && IsNetworkPath(e.path)) net.push_back(e.path);
  if (!net.empty()) {  // a folder on a network path: all of them on a worker, one after another
    for (auto& e : list)
      if (e.hasBase && !IsNetworkPath(e.path)) net.push_back(e.path);
    auto late = std::make_shared<bool>(false);
    *late = review::RevertSoon(net, [late, n = (int)net.size()](const std::vector<wstring>& errors) {
      if (!errors.empty()) g_wb->Notify(Format(L"有 %d 个文件还原失败。", (int)errors.size()) + L" " + errors[0], 2);
      else if (*late) g_wb->Notify(Format(L"已还原 %d 个文件。", n));
    });
    if (*late) g_wb->Notify(Format(L"正在还原 %d 个文件（网络位置）…", (int)net.size()));
    return;
  }
  int failed = 0;
  for (auto& e : list) {
    if (!e.hasBase) continue;
    wstring err;
    if (!review::Revert(e.path, &err)) failed++;
  }
  if (failed) g_wb->Notify(Format(L"有 %d 个文件还原失败。", failed), 2);
}

void ReviewView::ContextMenu(int row) {
  auto& list = review::Entries();
  bool has = row >= 0 && row < (int)list.size();
  wstring path = has ? list[row].path : L"";
  if (list.empty()) return;  // nothing to act on: a menu of greyed items only would be noise
  HMENU m = CreatePopupMenu();
  if (has) {  // the file's own actions only when the click was on a file
    AppendMenuW(m, MF_STRING, 1, L"查看差异");
    AppendMenuW(m, MF_STRING, 2, L"打开文件");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 3, L"接受更改");
    AppendMenuW(m, MF_STRING, 4, L"还原到检查点...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 5, L"复制相对路径");
    AppendMenuW(m, MF_STRING, 6, L"在资源管理器视图中显示");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(m, MF_STRING, 7, L"全部接受（新建检查点）");
  AppendMenuW(m, MF_STRING, 8, L"全部还原...");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd >= 1 && cmd <= 6) {
    // the list may have been rebuilt while the menu was open (files keep changing): act on the same file
    auto& now = review::Entries();
    row = -1;
    for (int i = 0; i < (int)now.size(); i++)
      if (IEq(now[i].path, path)) row = i;
    if (row < 0 && cmd != 5 && cmd != 6) return;
  }
  switch (cmd) {
    case 1: OpenDiff(row); break;
    case 2: OpenFile(row); break;
    case 3: Accept(row); break;
    case 4: Revert(row); break;
    case 5: {
      wstring rel = PathRel(path, g_wb->root);
      std::replace(rel.begin(), rel.end(), L'\\', L'/');
      SetClipboardText(hwnd, rel);
      break;
    }
    case 6:
      g_wb->ShowSideView(SideView::Explorer, false, true);
      g_wb->explorer->Reveal(path);
      break;
    case 7: AcceptAll(); break;
    case 8: RevertAll(); break;
  }
}
