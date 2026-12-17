#include "popuplist.h"

#include "workbench.h"

PopupList& PopupList::Get() {
  static PopupList* s = nullptr;
  if (!s) {
    s = new PopupList();
    s->Create(g_mainHwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
    s->input_ = std::make_unique<TextInput>();
    s->input_->Create(s->hwnd, false, L"");
    PopupList* self = s;
    self->input_->onChange = [self] { self->Filter(); };
    self->input_->onKey = [self](UINT vk, unsigned mods) -> bool {
      int n = (int)self->rows_.size();
      switch (vk) {
        case VK_ESCAPE: self->Close(true); return true;
        case VK_RETURN: self->Accept(self->sel_); return true;
        case VK_DOWN: if (n) self->sel_ = (self->sel_ + 1) % n; break;
        case VK_UP: if (n) self->sel_ = (self->sel_ + n - 1) % n; break;
        case VK_NEXT: self->sel_ = std::max(0, std::min(n - 1, self->sel_ + self->VisibleRows())); break;
        case VK_PRIOR: self->sel_ = std::max(0, self->sel_ - self->VisibleRows()); break;
        case VK_TAB: return true;
        case VK_HOME:
        case VK_END:
          if (!(mods & MOD_CTRL_)) return false;  // (in the filter text)
          self->sel_ = vk == VK_HOME ? 0 : std::max(0, n - 1);
          break;
        case VK_DELETE: {  // removes the selected item, unless there is filter text after the caret to delete
          if (mods || self->sel_ < 0 || self->sel_ >= n || !self->source_[self->rows_[self->sel_]].remove) return false;
          DWORD a = 0, b = 0;
          SendMessageW(self->input_->hwnd, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
          if (a != b || b < (DWORD)GetWindowTextLengthW(self->input_->hwnd)) return false;
          self->Remove(self->sel_);
          return true;
        }
        default: return false;
      }
      self->EnsureVisible();
      self->Invalidate();
      return true;
    };
    self->input_->onFocus = [self](bool f) {
      if (!f)
        RunOnUI([self] {
          HWND fh = GetFocus();
          if (self->open_ && fh != self->hwnd && fh != self->input_->hwnd) self->Close(false);
        });
    };
  }
  return *s;
}

void PopupList::Open(std::vector<PopupItem> items, int selected, const wstring& placeholder, int x, int y, float width,
                     const void* owner, int tag) {
  if (open_ && onClose) {  // replaced: the old list's opener is told
    auto f = std::move(onClose);
    onClose = nullptr;
    f();
  }
  source_ = std::move(items);
  owner_ = owner;
  tag_ = tag;
  ax_ = x, ay_ = y;
  width_ = width;
  open_ = true;
  hover_ = -1;
  hoverX_ = false;
  input_->ApplyFont(dpi);
  input_->SetCue(placeholder);
  input_->SetText(L"");  // (filters: all rows)
  Filter();
  sel_ = std::clamp(selected, 0, std::max(0, (int)rows_.size() - 1));
  top_ = 0;
  Place();
  EnsureVisible();
  input_->Focus();
  Invalidate();
}

void PopupList::Close(bool refocus) {
  if (!open_) return;
  open_ = false;
  owner_ = nullptr;
  ShowWindow(hwnd, SW_HIDE);
  source_.clear();
  rows_.clear();
  hl_.clear();
  if (auto f = std::move(onClose)) {
    onClose = nullptr;
    f();
  }
  if (refocus) g_wb->FocusActiveEditor();
}

float PopupList::FitWidth() const {
  auto* f = gfx::Fmt(gfx::Role::UI);
  auto* fs = gfx::Fmt(gfx::Role::UISmall);
  float w = 200;
  size_t n = std::min<size_t>(source_.size(), 400);  // (enough to size it)
  for (size_t i = 0; i < n; i++) {
    auto& it = source_[i];
    float iw = 12 + (it.icon ? 22 : 0) + gfx::TextWidth(it.label, f) + 4;
    if (!it.desc.empty()) iw += 8 + std::min(200.f, gfx::TextWidth(it.desc, fs));
    if (!it.detail.empty()) iw += 12 + gfx::TextWidth(it.detail, fs);
    w = std::max(w, iw + 16);
  }
  return std::min(w, 520.f);
}

int PopupList::VisibleRows() const { return std::max(1, (int)((H() - ListTop() - 4) / RowH())); }

void PopupList::EnsureVisible() {
  int vr = VisibleRows();
  if (sel_ < top_) top_ = sel_;
  if (sel_ >= top_ + vr) top_ = sel_ - vr + 1;
  top_ = std::max(0, std::min(top_, (int)rows_.size() - vr));
}

void PopupList::Place() {
  if (!open_) return;
  RECT rc;
  GetClientRect(GetParent(hwnd), &rc);
  int w = std::min(Px(width_ > 0 ? width_ : FitWidth()), (int)rc.right - Px(8));
  int rows = std::clamp((int)rows_.size(), 1, 14);
  int h = Px(ListTop() + rows * RowH() + 6);
  int y = ay_;
  int room = (int)rc.bottom - y - Px(4);
  int minH = Px(ListTop() + std::min(rows, 3) * RowH() + 6);
  if (h > room) h = std::max(minH, room - (room - Px(ListTop() + 6)) % Px(RowH()));
  if (y + h > rc.bottom) y = std::max(0, (int)rc.bottom - h);
  int x = std::clamp(ax_, Px(4), std::max(Px(4), (int)rc.right - w - Px(4)));
  SetWindowPos(hwnd, HWND_TOP, x, y, w, h, SWP_SHOWWINDOW | SWP_NOACTIVATE);
  input_->Move(Px(7), Px(6), w - Px(14), Px(24));
}

void PopupList::Filter(int keepSource) {
  wstring q = Trim(input_ ? input_->Text() : L"");
  int prevSource = keepSource;
  if (prevSource < 0 && sel_ >= 0 && sel_ < (int)rows_.size() && !q.empty()) prevSource = -1;
  rows_.clear();
  hl_.clear();
  struct Hit {
    int score, src;
    std::vector<int> hl;
  };
  std::vector<Hit> hits;
  for (int i = 0; i < (int)source_.size(); i++) {
    auto& it = source_[i];
    if (q.empty()) {
      hits.push_back({0, i, {}});
      continue;
    }
    std::vector<int> pos;
    int s = FuzzyScore(q, it.label, &pos);
    if (s < 0) {  // the description (a bookmark's file) matches too, below label matches
      if (it.desc.empty() || FuzzyScore(q, it.desc) < 0) continue;
      s = -1000;
      pos.clear();
    }
    hits.push_back({s, i, std::move(pos)});
  }
  if (!q.empty()) std::stable_sort(hits.begin(), hits.end(), [](auto& a, auto& b) { return a.score > b.score; });
  for (auto& h : hits) {
    rows_.push_back(h.src);
    hl_.push_back(std::move(h.hl));
  }
  sel_ = 0;
  if (prevSource >= 0)
    for (int r = 0; r < (int)rows_.size(); r++)
      if (rows_[r] == prevSource) sel_ = r;
  top_ = 0;
  hover_ = -1;
  Place();
  EnsureVisible();
  Invalidate();
}

void PopupList::Accept(int row) {
  if (row < 0 || row >= (int)rows_.size()) return;
  auto fn = source_[rows_[row]].accept;
  Close(!fn);
  if (fn) fn();
}

bool PopupList::Remove(int row) {
  if (row < 0 || row >= (int)rows_.size()) return false;
  int src = rows_[row];
  auto fn = source_[src].remove;
  if (!fn || !fn()) return false;
  source_.erase(source_.begin() + src);
  if (source_.empty()) {
    Close(true);
    return true;
  }
  // the row below takes its place
  int next = row + 1 < (int)rows_.size() ? rows_[row + 1] : row > 0 ? rows_[row - 1] : -1;
  if (next > src) next--;
  Filter(next);
  return true;
}

wstring PopupList::State() const {
  if (!open_) return L"closed";
  wstring s = Format(L"open rows=%d sel=%d filter=%s\n", (int)rows_.size(), sel_, input_->Text().c_str());
  for (int r = 0; r < (int)rows_.size(); r++) {
    auto& it = source_[rows_[r]];
    s += Format(L"%s%d\t%s", r == sel_ ? L"*" : L"", r, it.label.c_str());
    if (!it.desc.empty()) s += L" | " + it.desc;
    if (!it.detail.empty()) s += L" | " + it.detail;
    if (it.current) s += L" (current)";
    s += L"\n";
  }
  return s;
}

bool PopupList::AcceptRow(int i) {
  if (!open_ || i < 0 || i >= (int)rows_.size()) return false;
  Accept(i);
  return true;
}

bool PopupList::RemoveRow(int i) { return open_ && Remove(i); }

void PopupList::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.menuBg);
  c.Stroke(0.5f, 0.5f, W() - 1, H() - 1, t.border);
  c.Stroke(6.5f, 5.5f, W() - 13, 25, t.focusBorder);
  c.Fill(7, 6, W() - 14, 24, t.inputBg);
  auto* f = gfx::Fmt(gfx::Role::UI);
  auto* fb = gfx::Fmt(gfx::Role::UIBold);
  auto* fs = gfx::Fmt(gfx::Role::UISmall);
  float rh = RowH(), lt = ListTop();
  if (rows_.empty()) {
    c.Text(source_.empty() ? L"(空)" : L"没有匹配的结果", 14, lt, W() - 28, rh, t.fgMuted, f);
    return;
  }
  int vr = VisibleRows();
  c.PushClip(0, lt, W(), H() - lt - 2);
  for (int r = 0; r < vr + 1 && top_ + r < (int)rows_.size(); r++) {
    int i = top_ + r;
    auto& it = source_[rows_[i]];
    float y = lt + r * rh;
    if (i == sel_) c.FillRound(4, y, W() - 8, rh, 3, t.selected);
    else if (i == hover_) c.FillRound(4, y, W() - 8, rh, 3, t.hover);
    float x = 10;
    if (it.icon) {
      c.Icon(it.icon, x + 8, y + rh / 2, it.colored ? it.iconColor : t.fgMuted, gfx::Role::IconSmall);
      x += 22;
    }
    float right = W() - 10;
    if (it.remove && i == hover_) {  // the × of a removable row
      if (hoverX_) c.FillRound(right - 20, y + 2, 18, rh - 4, 3, t.hover);
      c.Icon(ic::Close, right - 11, y + rh / 2, t.fg, gfx::Role::IconSmall);
      right -= 24;
    }
    if (!it.detail.empty()) {
      float dw = gfx::TextWidth(it.detail, fs) + 6;
      c.Text(it.detail, right - dw, y, dw, rh, t.fgMuted, fs, DWRITE_TEXT_ALIGNMENT_TRAILING);
      right -= dw + 6;
    }
    IDWriteTextFormat* lf = it.current ? fb : f;
    float lw = std::min(gfx::TextWidth(it.label, lf) + 2 + hl_[i].size() * 1.5f, right - x);
    if (lw > 0) c.TextHighlighted(it.label, hl_[i], x, y, lw, rh, t.fg, t.matchFg, lf);
    if (!it.desc.empty() && right - (x + lw + 8) > 20) c.Text(it.desc, x + lw + 8, y, right - (x + lw + 8), rh, t.fgMuted, fs);
  }
  c.PopClip();
  if ((int)rows_.size() > vr) {  // where the visible rows are
    float trackH = H() - lt - 4;
    float th = std::max(16.f, trackH * vr / rows_.size());
    float ty = lt + (trackH - th) * top_ / std::max(1, (int)rows_.size() - vr);
    c.Fill(W() - 6, ty, 4, th, t.scrollThumb);
  }
}

void PopupList::MouseMove(float x, float y, unsigned) {
  int h = y >= ListTop() ? top_ + (int)((y - ListTop()) / RowH()) : -1;
  if (h >= (int)rows_.size() || h >= top_ + VisibleRows() + 1) h = -1;
  bool onX = h >= 0 && source_[rows_[h]].remove && x >= W() - 32;
  if (h != hover_ || onX != hoverX_) {
    hover_ = h;
    hoverX_ = onX;
    Invalidate();
  }
}

void PopupList::MouseLeave() {
  if (hover_ >= 0) {
    hover_ = -1;
    hoverX_ = false;
    Invalidate();
  }
}

void PopupList::MouseDown(float x, float y, int b, unsigned, bool) {
  if (b != 0 || y < ListTop()) return;
  int i = top_ + (int)((y - ListTop()) / RowH());
  if (i < 0 || i >= (int)rows_.size()) return;
  if (source_[rows_[i]].remove && x >= W() - 32) {
    Remove(i);
    input_->Focus();
    return;
  }
  Accept(i);
}

void PopupList::Wheel(float n, bool, unsigned) {
  top_ = std::clamp(top_ - (int)std::round(n * 3), 0, std::max(0, (int)rows_.size() - VisibleRows()));
  Invalidate();
}

void PopupList::SetFilter(const wstring& s) {
  if (!open_) return;
  input_->SetText(s);
  Filter();
}
