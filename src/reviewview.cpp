#include "reviewview.h"

#include "chrome.h"
#include "explorer.h"
#include "imagecmp.h"
#include "localhistory.h"
#include "popuplist.h"
#include "quickpick.h"
#include "settings.h"
#include "workbench.h"

namespace {
const wchar_t* LetterTip(wchar_t l) { return l == L'A' ? L"新建" : l == L'D' ? L"已删除" : L"已修改"; }
D2D1_COLOR_F LetterColor(wchar_t l) {
  return l == L'A' ? g_theme.gitAdded : l == L'D' ? g_theme.gitDeleted : g_theme.gitModified;
}
// In place of the line counts of a file without a text diff.
wstring Mark(const review::Entry& e) {
  if (e.binary) return L"二进制";
  int64_t n = e.letter == L'D' ? e.oldSize : e.newSize;
  return n < 0 ? wstring(L"大文件") : FormatSize((uint64_t)n);
}
wstring Sizes(const review::Entry& e) {
  auto size = [](int64_t n) { return n < 0 ? wstring(L"大小未知") : FormatSize((uint64_t)n); };
  if (e.letter == L'A') return size(e.newSize);
  if (e.letter == L'D') return size(e.oldSize);
  return size(e.oldSize) + L" → " + size(e.newSize);
}
const wchar_t* const kNoCopy = L"更改前的内容没有保存（二进制和大文件只在 Git 里有，或不超过 32 MB 且空间够时才能找回）";
wstring Quoted(uint64_t id) { return id ? review::Label(id) : wstring(L"基线"); }
}  // namespace

void ReviewView::Update() {
  int n = (int)review::Entries().size();
  if (sel_ >= n) sel_ = n - 1;
  hover_ = -1, hoverAction_ = -1;
  pending_.clear();
  if (review::Compared())
    for (auto& e : review::Pending()) pending_.insert(Lower(e.path));
  if (wstring s = review::TakeNotice(); !s.empty()) g_wb->Notify(s, 1);
  ClampScroll();
  Invalidate();
}

bool ReviewView::Accepted(const review::Entry& e) const { return review::Compared() && !e.beyond && !pending_.count(Lower(e.path)); }

int ReviewView::Rows() const { return (int)review::Entries().size() + (review::Unlisted() ? 1 : 0); }

void ReviewView::ClampScroll() {
  float maxS = std::max(0.f, Rows() * RowH() - (H() - ListTop()));
  scroll_ = std::clamp(scroll_, 0.f, maxS);
}

int ReviewView::HitRow(float y) const {
  if (y < ListTop()) return -1;
  int i = (int)((y - ListTop() + scroll_) / RowH());
  return i >= 0 && i < (int)review::Entries().size() ? i : -1;
}

bool ReviewView::HitMore(float y) const {
  return review::Unlisted() && y >= ListTop() && (int)((y - ListTop() + scroll_) / RowH()) == (int)review::Entries().size();
}

int ReviewView::HitAction(float x, float y) const {
  if (HitRow(y) < 0) return -1;
  float x0 = W() - 84;
  if (x < x0 || x >= x0 + 72) return -1;
  return (int)((x - x0) / 24);
}

int ReviewView::HitHead(float x, float y) const {
  if (!review::Enabled()) return kNone;
  if (y >= 6 && y < 28) {
    float x0 = W() - 82;
    if (x < x0 || x >= x0 + 72) return kNone;
    int i = (int)((x - x0) / 24);
    return i > 0 && review::Entries().empty() && review::Pending().empty() ? kNone : i;
  }
  if (y >= 33 && y < 56 && x >= 12 && x < W() - 8) return kPick;
  if (Banner() && y >= 58 && y < 80 && x >= W() - 72) return kBack;
  return kNone;
}

HCURSOR ReviewView::CursorAt(float x, float y) {
  int h = HitHead(x, y);
  return LoadCursor(nullptr, h == kPick || h == kBack ? IDC_HAND : IDC_ARROW);
}

void ReviewView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  auto& list = review::Entries();
  auto sm = gfx::Fmt(gfx::Role::UISmall);
  c.Fill(0, 0, W(), H(), t.sideBg);
  c.Text(L"变更审阅", 20, 0, W() - 106, 35, t.fg, gfx::Fmt(gfx::Role::UIBold));
  if (!review::Enabled()) {
    c.Text(L"打开文件夹后，这里会列出被其他程序修改的文件。", 20, 40, W() - 40, 22, t.fgMuted, gfx::Fmt(gfx::Role::UI));
    return;
  }
  if (hot_ || HasFocus() || !Rows()) {  // (the text of the empty list tells about the first one)
    const wchar_t acts[3] = {ic::Add, ic::Check, ic::Discard};
    for (int i = 0; i < (list.empty() && review::Pending().empty() ? 1 : 3); i++) {
      float x = W() - 82 + i * 24;
      if (hoverHead_ == i) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
      c.Icon(acts[i], x + 10, 17, t.fg);
    }
  }
  // summary line: what the list is compared with (a click lets choose another one), and the line counts
  int added = 0, removed = 0;
  for (auto& e : list) added += e.added, removed += e.removed;
  wstring since = review::Label();
  if (review::Loading()) since += L" · 正在比较…";
  else if (!list.empty()) since += Format(L" · %d 个文件", (int)list.size() + review::Unlisted());
  if (hoverHead_ == kPick) c.FillRound(14, 34, W() - 24, 20, 4, t.hover);
  float sumW = W() - 40;
  if (added || removed) {
    wstring plus = Format(L"+%d", added), minus = Format(L"−%d", removed);
    float wm = gfx::TextWidth(minus, sm), wp = gfx::TextWidth(plus, sm);
    if (W() - wm - wp - 54 > 90) {  // (a narrow side bar: rather the name of the checkpoint)
      sumW -= wm + wp + 14;
      c.Text(minus, W() - 14 - wm, 33, wm + 2, 22, t.gitDeleted, sm);
      c.Text(plus, W() - 20 - wm - wp, 33, wp + 2, 22, t.gitAdded, sm);
    }
  }
  if (sumW > 36) {
    float w = std::min(gfx::TextWidth(since, sm) + 2, sumW - 16);
    c.Text(since, 20, 33, w, 22, Banner() ? t.fg : t.fgMuted, sm);
    c.Icon(ic::ChevronDown, 20 + w + 9, 45, t.fgMuted, gfx::Role::IconSmall);
  }
  if (Banner()) {
    const wchar_t* back = L"返回基线";
    float w = gfx::TextWidth(back, sm);
    c.Text(L"“接受”只更新基线", 20, 57, W() - 40 - w - 6, 22, t.fgMuted, sm);
    c.Text(back, W() - 14 - w, 57, w + 2, 22, t.link, sm);
    if (hoverHead_ == kBack) c.Fill(W() - 14 - w, 76, w, 1, t.link);
  }
  c.Fill(0, ListTop() - 3, W(), 1, t.border);
  if (!Rows()) {
    if (review::Loading()) return;
    if (!wrap_) wrap_ = gfx::MakeFormat(gfx::UiFont(), 13, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
    c.Text(L"自" + wstring(Banner() ? L"这个检查点" : L"基线") + L"以来，没有文件被其他程序修改。\n\n"
           L"终端里的命令行工具（例如 Claude Code）、脚本或其他程序改过的文件会出现在这里：逐个查看差异，"
           L"接受或还原，不必先提交。\n\n"
           L"每轮工作开始前可以新建一个检查点（右上角的 +），之后随时能与它比较，或还原到那时的内容。",
           20, ListTop() + 8, W() - 40, H() - ListTop() - 8, t.fgMuted, wrap_.Get());
    return;
  }
  float top = ListTop(), rh = RowH();
  c.PushClip(0, top, W(), H() - top);
  int first = std::max(0, (int)(scroll_ / rh));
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
        bool off = a == 1 ? !e.hasBase : a == 2 && Accepted(e);
        if (hoverAction_ == a && !off) c.FillRound(x, y, 22, rh, 4, t.hover);
        c.Icon(acts[a], x + 11, y + rh / 2, off ? t.fgDisabled : t.fg);
      }
      right = W() - 88;
    } else {
      right = W() - 14;
      auto put = [&](const wstring& s, D2D1_COLOR_F color) {
        float w = gfx::TextWidth(s, sm);
        c.Text(s, right - w, y, w + 2, rh, color, sm);
        right -= w + 6;
      };
      if (Accepted(e)) {  // (compared with a checkpoint: it stays in the list)
        c.Icon(ic::Check, right - 5, y + rh / 2, t.fgMuted, gfx::Role::IconSmall);
        right -= 18;
      }
      if (!e.hasBase) put(L"?", t.fgMuted);
      if (e.noText) put(Mark(e), t.fgMuted);
      if (e.removed) put(Format(L"−%d", e.removed), t.gitDeleted);
      if (e.added) put(Format(L"+%d", e.added), t.gitAdded);
    }
    wstring name = PathName(e.path), dir = PathRel(PathParent(e.path), g_wb->root);
    float nx = 32, avail = right - nx;
    if (avail <= 0) continue;
    float nw = std::min(avail, gfx::TextWidth(name, gfx::Fmt(gfx::Role::UI)) + 1);
    c.Text(name, nx, y, nw, rh, e.letter == L'D' ? t.fgMuted : col, gfx::Fmt(gfx::Role::UI));
    if (!dir.empty() && avail - nw > 24) c.Text(dir, nx + nw + 8, y, avail - nw - 8, rh, t.fgMuted, sm);
  }
  if (int more = review::Unlisted()) {
    float y = top + list.size() * rh - scroll_;
    c.Icon(ic::Warning, 19, y + rh / 2, t.fgMuted, gfx::Role::IconSmall);
    c.Text(Format(L"另有 %d 个文件未列出", more), 32, y, W() - 46, rh, t.fgMuted, sm);
  }
  c.PopClip();
  vbar_.total = Rows() * rh;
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
  bool more = HitMore(y);
  if (h == hover_ && a == hoverAction_ && hd == hoverHead_ && more == hoverMore_ && hot_) return;
  hover_ = h, hoverAction_ = a, hoverHead_ = hd, hoverMore_ = more;
  Invalidate();
  const wstring to = Quoted(review::Compared());
  if (hd == kNew) ShowTip(hwnd, L"新建检查点：记下现在的状态，不接受任何更改");
  else if (hd == kAcceptAll) ShowTip(hwnd, L"全部接受（新建检查点）");
  else if (hd == kRevertAll) ShowTip(hwnd, L"全部还原到" + to);
  else if (hd == kBack) ShowTip(hwnd, L"与基线比较：只列出还没有接受的更改");
  else if (hd == kPick) {
    ShowTip(hwnd, review::Compared()
                      ? L"正在与" + to + L"比较：列表、差异和还原都以它为准。\n“接受”只更新基线，不改动检查点，所以接受过的文件仍然列在这里。\n点击选择其他检查点"
                      : L"正在与基线比较：列出还没有接受的更改，接受后就不再列出。\n点击选择检查点");
  } else if (more) {
    ShowTip(hwnd, L"最多列出和跟踪 [review] maxFiles 个文件（默认 5000），这些文件也被修改过，但不在列表里，不能在这里还原。\n可以在源代码管理中查看，或全部接受后重新开始");
  } else if (h >= 0) {
    auto& e = review::Entries()[h];
    if (a == 0) return ShowTip(hwnd, L"打开文件");
    if (a == 1) return ShowTip(hwnd, e.hasBase ? L"还原到" + to : wstring(L"无法还原：") + (e.noText ? kNoCopy : L"更改前的内容未知"));
    if (a == 2) return ShowTip(hwnd, Accepted(e) ? L"已经接受" : review::Compared() ? L"接受更改（更新基线，检查点不变）" : L"接受更改");
    wstring tip = PathRel(e.path, g_wb->root) + L" — " + LetterTip(e.letter) + L"，" + review::TimeText(e.time);
    if (Accepted(e)) tip += L"，已接受";
    if (e.noText) {
      tip += L"\n" + Sizes(e) + (e.binary ? wstring(L"，二进制文件，没有文本差异") : L"，超过 " +
             FormatSize((uint64_t)std::clamp(settings::GetInt(L"review", L"maxFileKB", 2048), 16, 65536) * 1024) + L"，不比较文本");
      if (e.unsure) tip += L"\n大小没有变，之前的内容没有读取过，可能只是被重新写入";
      if (!e.hasBase) tip += wstring(L"\n") + kNoCopy;
    } else if (!e.hasBase) {
      tip += L"（更改前的内容未知）";
    }
    ShowTip(hwnd, tip);
  } else HideTip();
}

void ReviewView::MouseLeave() {
  hover_ = hoverAction_ = hoverHead_ = -1;
  hoverMore_ = false;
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
  if (hd != kNone && b == 0) {
    switch (hd) {
      case kNew: return NewCheckpoint();
      case kAcceptAll: return AcceptAll();
      case kRevertAll: return RevertAll();
      case kPick: return PickCheckpoint();
      case kBack: return review::Compare(0);
    }
  }
  int r = HitRow(y);
  sel_ = r;
  Invalidate();
  if (b == 1) return ContextMenu(r);
  if (r < 0) return;
  if (b == 0) switch (HitAction(x, y)) {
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

bool ReviewView::KeyDown(UINT vk, unsigned mods) {
  int n = (int)review::Entries().size();
  if (vk == VK_APPS || (vk == VK_F10 && (mods & MOD_SHIFT_))) {
    if (review::Enabled()) ContextMenu(sel_ < n ? sel_ : -1, true);
    return true;
  }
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

// An image: both versions as pictures. Read again when the file changes, then with what is known of it by that time.
static void OpenImages(const review::Entry& e) {
  const wstring path = e.path;
  wstring name = !g_wb->root.empty() && PathUnder(path, g_wb->root) ? PathRel(path, g_wb->root) : path;
  std::replace(name.begin(), name.end(), L'\\', L'/');
  const uint64_t cp = review::Compared();
  auto before = [path, cp]() -> imgcmp::Reader {
    auto* now = review::Find(path);
    if (now && now->letter == L'A') return imgcmp::NoReader();
    return [read = review::BaseBytesReader(path, 64ull << 20, cp)] {
      imgcmp::Side s;
      s.state = read && read(s.bytes) ? imgcmp::Side::Data : imgcmp::Side::Failed;
      if (s.state == imgcmp::Side::Failed) s.note = L"更改前的内容没有保存，或已不再列为更改";
      return s;
    };
  };
  imgcmp::Spec s;
  s.title = PathName(path) + L" (审阅)";
  s.leftLabel = name + L" (" + review::Label() + L")", s.rightLabel = name + L" (当前)";
  s.key = L"img:review:" + (cp ? std::to_wstring(cp) + L":" : L"") + Lower(path);
  s.watch.assign(1, path);
  s.left = before(), s.right = imgcmp::FileReader(path);
  s.renew = [before](imgcmp::Spec& t) { return t.left = before(), true; };
  imgcmp::Open(std::move(s));
}

bool ReviewView::OpenWithoutDiff(const wstring& path) {
  auto* e = review::Find(path);
  if (!e || !e->noText) return false;
  if (imgcmp::Comparable(path) && (e->hasBase || e->letter == L'A')) return OpenImages(*e), true;
  if (e->letter != L'D') {
    g_wb->OpenFile(path, -1, -1, -1, false);
    return true;
  }
  g_wb->Notify(PathName(path) + L"（" + Mark(*e) + L"）已被删除。" +
               (e->hasBase ? L"可以还原。" : L"更改前的内容没有保存，无法还原。"), 1);
  return true;
}

void ReviewView::Revert(int row) {
  if (row < 0 || row >= (int)review::Entries().size()) return;
  review::Entry e = review::Entries()[row];
  if (!e.hasBase) {
    g_wb->Notify(e.noText ? L"无法还原 " + PathName(e.path) + L"：" + kNoCopy + L"。"
                          : L"不知道 " + PathName(e.path) + L" 更改前的内容，无法还原。", 1);
    return;
  }
  const uint64_t against = review::Compared();
  const wstring at = Quoted(against);
  wstring what = e.letter == L'A' ? L"这个文件是" + at + L"之后新建的，还原会把它移到回收站。"
               : e.letter == L'D' ? L"这个文件已被删除，还原会按" + at + L"时的内容重新创建它。"
                                  : L"文件会恢复为" + at + L"时的内容（之后在 Glance 里保存过的，恢复为最后一次保存的内容）。" + RevertKeeps();
  if (g_wb->Ask(L"还原 " + PathName(e.path) + L"？\n\n" + what, MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;
  RevertFiles({e.path}, against);
}

// On a worker: a file may be large, or come from git (kept in local history, moved or written there too).
void ReviewView::RevertFiles(const std::vector<wstring>& paths, uint64_t against) {
  if (reverting_) return g_wb->Notify(L"正在还原，请稍候…", 1);
  reverting_ = true;
  auto late = std::make_shared<bool>(false);
  wstring what = paths.size() == 1 ? PathName(paths[0]) : Format(L"%d 个文件", (int)paths.size());
  *late = review::RevertSoon(paths, [this, late, what, one = paths.size() == 1](const std::vector<wstring>& errors) {
    reverting_ = false;
    if (!errors.empty())
      g_wb->Notify((one ? wstring(L"还原失败: ") : Format(L"有 %d 个文件还原失败。 ", (int)errors.size())) + errors[0], 2);
    else if (*late) g_wb->Notify(L"已还原 " + what + L"。");
  }, against);
  if (*late) g_wb->Notify(L"正在还原 " + what + L"…");
}

void ReviewView::Accept(int row) {
  if (row < 0 || row >= (int)review::Entries().size()) return;
  review::Entry e = review::Entries()[row];
  if (Accepted(e)) return;
  review::Accept(e.path);
  if (review::Compared())
    g_wb->Notify(L"已接受 " + PathName(e.path) + L"：基线已更新。" + review::Label() + L"不变，所以这里仍然列出它。");
}

void ReviewView::AcceptAll() {
  if (review::Pending().empty() && !review::Compared()) return;
  review::NewCheckpoint();
  g_wb->Notify(L"已接受全部更改，并新建检查点。", 0);
}

void ReviewView::RevertAll() {
  std::vector<review::Entry> list = review::Entries();
  if (list.empty()) return;
  std::vector<wstring> paths;
  for (auto& e : list)
    if (e.hasBase) paths.push_back(e.path);
  int unknown = (int)(list.size() - paths.size());
  const uint64_t against = review::Compared();
  const wstring at = Quoted(against);
  if (paths.empty()) return g_wb->Notify(L"这些文件更改前的内容未知或没有保存，无法还原。", 1);
  wstring msg = Format(L"把 %d 个文件全部还原到", (int)paths.size()) + at + L"时的内容？\n\n之后在 Glance 里保存过的文件，恢复为最后一次保存的内容。" + at +
                L"之后新建的文件移到回收站，其他文件的" + RevertKeeps();
  if (unknown) msg += Format(L"\n\n另有 %d 个文件更改前的内容未知或没有保存，不会改动。", unknown);
  if (int n = review::Unlisted()) msg += Format(L"\n\n另有 %d 个未列出的文件也被修改过，不会改动。", n);
  if (g_wb->Ask(msg, MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;
  RevertFiles(paths, against);
}

// ---------------------------------------------------------------- checkpoints
void ReviewView::NewCheckpoint() {
  if (!review::Enabled()) return;
  g_wb->quick->OpenInput(L"检查点名称 (可以留空)", L"", [](const wstring& text) {
    if (!review::Enabled()) return;
    bool full = (int)review::Checkpoints().size() >= review::kMaxCheckpoints;
    review::AddCheckpoint(text);
    g_wb->Notify(L"已新建检查点" + (Trim(text).empty() ? wstring() : L"“" + Trim(text).substr(0, 60) + L"”") +
                 L"，没有接受任何更改。" + (full ? Format(L"最多保留 %d 个，最旧的一个已删除。", review::kMaxCheckpoints) : wstring()) +
                 (review::Temporary() ? L"这个文件夹已在另一个窗口打开，这里的检查点在关闭窗口后不保留。" : L""));
  });
}

void ReviewView::DeleteCheckpoint(uint64_t id) {
  if (id == review::kCompared) id = review::Compared();
  if (!id) return;
  wstring name = review::Label(id);
  if (g_wb->Ask(L"删除" + name + L"？\n\n删除后不能再与它比较，也不能还原到那时的内容。工作区里的文件不会改动。",
                MB_OKCANCEL | MB_ICONWARNING) == IDOK)
    review::DeleteCheckpoint(id);
}

void ReviewView::PickCheckpoint() {
  if (!review::Enabled()) return;
  g_wb->ShowSideView(SideView::Review, false, true);
  std::vector<PopupItem> items;
  int sel = 0;
  auto choose = [this](uint64_t id) {
    review::Compare(id);
    Focus();
  };
  PopupItem base;
  base.label = L"基线";
  base.desc = review::TimeText(review::BaselineTime()) + L"，只列出没有接受的更改";
  base.detail = Format(L"%d 个文件", (int)review::Pending().size());
  base.icon = ic::Check;
  base.current = !review::Compared();
  base.accept = [choose] { choose(0); };
  items.push_back(std::move(base));
  for (auto& p : review::Checkpoints()) {
    PopupItem it;
    it.label = p.name.empty() ? p.accepted ? L"全部接受时" : L"检查点" : p.name;
    it.desc = review::TimeText(p.time);
    it.detail = Format(L"%d 个文件", p.changed);
    it.icon = ic::History;
    it.current = p.id == review::Compared();
    if (it.current) sel = (int)items.size();
    it.accept = [choose, id = p.id] { choose(id); };
    // (asked once this list is closed: the question takes the focus from it)
    it.remove = [this, id = p.id] {
      RunOnUI([this, id] {
        PopupList::Get().Close(false);
        Focus();
        DeleteCheckpoint(id);
      });
      return false;
    };
    items.push_back(std::move(it));
  }
  PopupItem add;
  add.label = L"新建检查点...";
  add.icon = ic::Add;
  add.accept = [this] { NewCheckpoint(); };
  items.push_back(std::move(add));
  POINT p{Px(14), Px(55)};
  MapWindowPoints(hwnd, g_mainHwnd, &p, 1);
  PopupList::Get().Open(std::move(items), sel, L"输入以筛选，Delete 删除", p.x, p.y, std::max(W() - 24, 300.f), this);
}

void ReviewView::ContextMenu(int row, bool keyboard) {
  auto& list = review::Entries();
  if (!review::Enabled()) return;
  bool has = row >= 0 && row < (int)list.size(), any = !list.empty();
  wstring path = has ? list[row].path : L"";
  const wstring to = Quoted(review::Compared());
  HMENU m = CreatePopupMenu();
  if (has) {  // the file's own actions only when the click was on a file
    auto& e = list[row];
    AppendMenuW(m, MF_STRING | (e.noText ? MF_GRAYED : 0), 1, L"查看差异");
    AppendMenuW(m, MF_STRING, 2, L"打开文件");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (Accepted(e) ? MF_GRAYED : 0), 3, Banner() ? L"接受更改（更新基线）" : L"接受更改");
    AppendMenuW(m, MF_STRING | (e.hasBase ? 0 : MF_GRAYED), 4, (L"还原到" + to + L"...").c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 5, L"复制相对路径");
    AppendMenuW(m, MF_STRING, 6, L"在资源管理器视图中显示");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  if (any) {
    AppendMenuW(m, MF_STRING, 7, L"全部接受（新建检查点）");
    AppendMenuW(m, MF_STRING, 8, (L"全部还原到" + to + L"...").c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(m, MF_STRING, 9, L"新建检查点...");
  AppendMenuW(m, MF_STRING, 10, L"选择对比的检查点...");
  if (Banner()) AppendMenuW(m, MF_STRING, 11, (L"删除" + to + L"...").c_str());
  POINT p;
  GetCursorPos(&p);
  if (keyboard) {
    p = {Px(32), Px(has ? std::clamp(ListTop() + (row + 1) * RowH() - scroll_, ListTop(), H()) : ListTop())};
    ClientToScreen(hwnd, &p);
  }
  const uint64_t compared = review::Compared();
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  // the list may be another one by now (a checkpoint deleted for its disk space, a click by a test)
  if (compared != review::Compared() && cmd <= 8) return;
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
    case 9: NewCheckpoint(); break;
    case 10: PickCheckpoint(); break;
    case 11: DeleteCheckpoint(); break;
  }
}

// ---------------------------------------------------------------- remote commands (tests)
wstring ReviewView::Line(const review::Entry& e) {
  wstring s = Format(L"%c %s", e.letter, PathRel(e.path, g_wb->root).c_str());
  if (e.noText) s += Format(L" %s %lld->%lld", e.binary ? L"binary" : L"large", e.oldSize, e.newSize);
  else s += Format(L" +%d -%d", e.added, e.removed);
  if (e.unsure) s += L" unsure";
  return s + (e.hasBase ? L"" : L" nobase");
}

wstring ReviewView::Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1)), err;
  wstring path = rest.empty() ? L"" : NormPath(PathJoin(g_wb->root, rest));
  auto nth = [&](uint64_t& id) {  // a row of `list`
    int n = _wtoi(rest.c_str());
    auto& cps = review::Checkpoints();
    if (n < 0 || n > (int)cps.size()) return false;
    id = n ? cps[n - 1].id : 0;
    return true;
  };
  uint64_t id = 0;
  if (op == L"diff") g_wb->OpenReviewDiff(path);
  else if (op == L"accept") review::Accept(path);
  else if (op == L"checkpoint") review::NewCheckpoint();
  else if (op == L"revert") {  // (as the view does; what fails is in the status bar, or the answer)
    auto late = std::make_shared<bool>(false);
    auto why = std::make_shared<wstring>();
    *late = review::RevertSoon({path}, [late, why](const std::vector<wstring>& e) {
      if (!e.empty()) *why = e[0];
      if (*late) g_wb->Notify(e.empty() ? L"reverted" : L"还原失败: " + e[0], e.empty() ? 0 : 2);
    });
    return *late ? L"ok pending" : why->empty() ? L"ok" : L"error: " + *why;
  } else if (op == L"base") {  // the content before the change, as BaseBytesReader gives it
    auto read = review::BaseBytesReader(path, 64 << 20);
    string bytes;
    if (!read || !read(bytes)) return L"not known";
    HANDLE h = CreateFileW((path + L".base").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD w = 0;
    if (h == INVALID_HANDLE_VALUE) return L"error: cannot write";
    WriteFile(h, bytes.data(), (DWORD)bytes.size(), &w, nullptr);
    CloseHandle(h);
  } else if (op == L"new") review::AddCheckpoint(rest);
  else if (op == L"use" && nth(id)) review::Compare(id);
  else if (op == L"drop" && nth(id) && id) review::DeleteCheckpoint(id);
  else if (op == L"pick") PickCheckpoint();
  else if (op == L"popup") return PopupList::Get().State();
  else if (op == L"popuppick") PopupList::Get().AcceptRow(_wtoi(rest.c_str()));
  else if (op == L"popupremove") PopupList::Get().RemoveRow(_wtoi(rest.c_str()));
  else if (op == L"askrevert" || op == L"askaccept") {  // through the view, with its question
    for (int i = 0; i < (int)review::Entries().size(); i++)
      if (IEq(review::Entries()[i].path, path)) {
        op == L"askrevert" ? Revert(i) : Accept(i);
        return L"ok";
      }
    return L"error: not listed";
  } else if (op == L"list") {
    wstring s = Format(L"%s0 baseline changed=%d", review::Compared() ? L"" : L"*", (int)review::Pending().size());
    int n = 0;
    for (auto& p : review::Checkpoints())
      s += Format(L"\n%s%d %s changed=%d", p.id == review::Compared() ? L"*" : L"", ++n,
                  p.name.empty() ? p.accepted ? L"(accepted)" : L"(no name)" : p.name.c_str(), p.changed);
    return s;
  } else if (op == L"state") {
    wstring s = Format(L"busy=%d seeded=%d loading=%d listed=%d pending=%d unlisted=%d", (int)review::Busy(), (int)review::Seeded(), (int)review::Loading(),
                       (int)review::Entries().size(), (int)review::Pending().size(), review::Unlisted());
    for (auto& e : review::Entries()) s += L"\n" + Line(e) + (Accepted(e) ? L" accepted" : L"");
    return s;
  } else {
    return L"error: review diff|revert|accept|base <file> | checkpoint | new [name] | list | use <n> | drop <n> | pick | state";
  }
  return L"ok";
}
