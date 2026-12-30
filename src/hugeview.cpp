#include "hugeview.h"

#include "commands.h"
#include "workbench.h"

enum { TIMER_BLINK = 1 };

static std::vector<HugeView*> s_views;

static void InvalidateViewsOf(HugeDoc* d) {
  for (auto* v : s_views)
    if (v->GetDoc().get() == d) v->Invalidate();
}

HugeView::~HugeView() { std::erase(s_views, this); }

void HugeView::SetDoc(std::shared_ptr<HugeDoc> d) {
  if (std::find(s_views.begin(), s_views.end(), this) == s_views.end()) s_views.push_back(this);
  cancel_ = true;
  doc_ = std::move(d);
  top_ = 0;
  left_ = 0;
  caretLine_ = anchorLine_ = 0;
  caretCol_ = anchorCol_ = 0;
  if (doc_) {
    HugeDoc* raw = doc_.get();
    doc_->onProgress = [raw] {
      InvalidateViewsOf(raw);
      g_wb->UpdateStatus();
    };
    doc_->onIndexed = [raw] {
      InvalidateViewsOf(raw);
      g_wb->UpdateStatus();
    };
  }
  if (!fmt_) ApplyZoom(g_wb->editorZoom);
  UpdateGutter();
  Invalidate();
}

void HugeView::ApplyZoom(int zoom) {
  fontSize_ = 14.f * std::clamp(10.5f + zoom, 6.f, 40.f) / 10.5f;
  fmt_ = gfx::MakeFormat(gfx::MonoFont(), fontSize_, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
  fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  fmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  lineH_ = std::round(fontSize_ * 1.36f);
  fmt_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineH_, lineH_ * 0.8f);
  ComPtr<IDWriteTextLayout> l;
  gfx::DW()->CreateTextLayout(L"0000000000", 10, fmt_.Get(), 1000, 100, &l);
  DWRITE_TEXT_METRICS m{};
  if (l) l->GetMetrics(&m);
  charW_ = m.widthIncludingTrailingWhitespace / 10;
  if (charW_ <= 0) charW_ = fontSize_ * 0.6f;
  fmt_->SetIncrementalTabStop(charW_ * 4);
  UpdateGutter();
  Invalidate();
}

void HugeView::UpdateGutter() {
  uint64_t n = doc_ ? doc_->LineCount() : 1;
  int digits = std::max(5, (int)std::to_string(n).size());
  gutterW_ = digits * charW_ + 28;
}

ComPtr<IDWriteTextLayout> HugeView::Layout(const wstring& text) {
  ComPtr<IDWriteTextLayout> l;
  gfx::DW()->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt_.Get(), 100000.f, lineH_, &l);
  return l;
}

float HugeView::ColToX(const wstring& text, uint32_t col) {
  if (col == 0 || text.empty()) return 0;
  col = std::min<uint32_t>(col, (uint32_t)text.size());
  auto l = Layout(text.substr(0, col));
  if (!l) return col * charW_;
  DWRITE_TEXT_METRICS m{};
  l->GetMetrics(&m);
  return m.widthIncludingTrailingWhitespace;
}

void HugeView::Normalize(uint64_t& l1, uint32_t& c1, uint64_t& l2, uint32_t& c2) const {
  l1 = anchorLine_, c1 = anchorCol_, l2 = caretLine_, c2 = caretCol_;
  if (l1 > l2 || (l1 == l2 && c1 > c2)) {
    std::swap(l1, l2);
    std::swap(c1, c2);
  }
}

uint64_t HugeView::SelectedLines() const {
  uint64_t l1, l2;
  uint32_t c1, c2;
  Normalize(l1, c1, l2, c2);
  return l2 - l1 + 1;
}

static D2D1_COLOR_F LevelColor(const wstring& t, size_t& pos, size_t& len) {
  static const struct {
    const wchar_t* word;
    uint32_t dark, light;
  } levels[] = {{L"FATAL", 0xF14C4C, 0xCD3131}, {L"ERROR", 0xF14C4C, 0xCD3131}, {L"WARNING", 0xCCA700, 0x9A7B00},
                {L"WARN", 0xCCA700, 0x9A7B00},  {L"INFO", 0x3794FF, 0x005FB8},  {L"DEBUG", 0x8B8B8B, 0x7A7A7A},
                {L"TRACE", 0x8B8B8B, 0x7A7A7A}};
  size_t lim = std::min<size_t>(t.size(), 160);
  for (auto& lv : levels) {
    size_t n = wcslen(lv.word);
    for (size_t i = 0; i + n <= lim; i++) {
      if (wcsncmp(t.c_str() + i, lv.word, n) == 0) {
        bool before = i == 0 || !iswalpha(t[i - 1]);
        bool after = i + n >= t.size() || !iswalpha(t[i + n]);
        if (before && after) {
          pos = i, len = n;
          return Hex(g_theme.dark ? lv.dark : lv.light);
        }
      }
    }
  }
  len = 0;
  return {};
}

void HugeView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), Hex(t.edBg));
  if (!doc_ || !fmt_) return;
  UpdateGutter();
  int vis = VisibleLines() + 1;
  uint64_t total = doc_->LineCount();
  uint64_t l1, l2;
  uint32_t c1, c2;
  Normalize(l1, c1, l2, c2);
  bool hasSel = HasSelection();
  float textX = gutterW_ - (float)left_;
  size_t maxChars = (size_t)((left_ + W()) / std::max(1.f, charW_ * 0.5f)) + 64;
  wstring text;
  std::vector<std::pair<uint32_t, uint32_t>> hits;
  ComPtr<ID2D1SolidColorBrush> fg, lvl;
  c.rt->CreateSolidColorBrush(Hex(t.edFg), &fg);
  for (int r = 0; r < vis; r++) {
    uint64_t line = top_ + r;
    if (line >= total) break;
    float y = r * lineH_;
    if (!doc_->GetLine(line, text)) continue;
    bool truncated = text.size() > maxChars;
    wstring shown = truncated ? text.substr(0, maxChars) : text;
    if (line == caretLine_ && !hasSel) c.Fill(gutterW_, y, W() - gutterW_, lineH_, Hex(t.edCaretLine));
    c.PushClip(gutterW_, y, W() - gutterW_, lineH_);
    // selection
    if (hasSel && line >= l1 && line <= l2) {
      uint32_t sa = line == l1 ? c1 : 0;
      uint32_t sb = line == l2 ? c2 : (uint32_t)text.size();
      float xa = textX + ColToX(shown, std::min<uint32_t>(sa, (uint32_t)shown.size()));
      float xb = textX + ColToX(shown, std::min<uint32_t>(sb, (uint32_t)shown.size())) + (line != l2 ? charW_ * 0.6f : 0);
      c.Fill(xa, y, std::max(0.f, xb - xa), lineH_, Hex(HasFocus() ? t.edSelection : t.edSelectionInactive));
    }
    // find highlights
    if (!hl_.text.empty()) {
      doc_->FindInLine(hl_, shown, hits);
      for (auto& h : hits) {
        float xa = textX + ColToX(shown, h.first), xb = textX + ColToX(shown, h.first + h.second);
        c.Fill(xa, y, xb - xa, lineH_, Alpha(Hex(t.edFindMatch), 0.45f));
      }
    }
    auto layout = Layout(shown);
    if (layout) {
      size_t lp, ll;
      D2D1_COLOR_F lc = LevelColor(shown, lp, ll);
      if (ll) {
        c.rt->CreateSolidColorBrush(lc, &lvl);
        layout->SetDrawingEffect(lvl.Get(), {(UINT32)lp, (UINT32)ll});
        layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, {(UINT32)lp, (UINT32)ll});
      }
      c.rt->DrawTextLayout({textX, y}, layout.Get(), fg.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    }
    // caret
    if (line == caretLine_ && HasFocus() && caretOn_) {
      float cx = textX + ColToX(shown, std::min<uint32_t>(caretCol_, (uint32_t)shown.size()));
      c.Fill(cx, y, 2, lineH_, Hex(t.edCaret));
    }
    c.PopClip();
    // line number
    wstring num = std::to_wstring(line + 1);
    c.Text(num, 0, y, gutterW_ - 18, lineH_, Hex(line == caretLine_ ? t.edLineNoActive : t.edLineNo), fmt_.Get(),
           DWRITE_TEXT_ALIGNMENT_TRAILING);
  }
  // indexing progress
  if (!doc_->Indexed()) {
    float p = (float)doc_->Progress();
    c.Fill(0, 0, W() * p, 2, t.accent);
  }
  // scrollbar
  vbar_.total = (double)total + VisibleLines() - 1;
  vbar_.page = VisibleLines();
  vbar_.pos = (double)top_;
  vbar_.w = 14;
  vbar_.SetTrack(W() - 14, 0, H());
  vbar_.Paint(c);
}

void HugeView::Resized() {
  ScrollTo(top_);
}

void HugeView::ScrollTo(uint64_t top) {
  uint64_t total = doc_ ? doc_->LineCount() : 0;
  top_ = std::min(top, total > 0 ? total - 1 : 0);
  Invalidate();
}

void HugeView::EnsureCaretVisible() {
  int vis = VisibleLines();
  if (caretLine_ < top_) top_ = caretLine_;
  else if (caretLine_ >= top_ + vis) top_ = caretLine_ - vis + 1;
  wstring text;
  if (doc_ && doc_->GetLine(caretLine_, text)) {
    float x = ColToX(text, std::min<uint32_t>(caretCol_, (uint32_t)text.size()));
    float view = W() - gutterW_ - 20;
    if (x < left_) left_ = std::max(0.f, x - 40);
    else if (x > left_ + view) left_ = x - view + 40;
  }
  Invalidate();
}

bool HugeView::AtEnd() const {
  if (!doc_) return false;
  uint64_t total = std::max<uint64_t>(doc_->LineCount(), 1);
  return !HasSelection() && caretLine_ + 1 >= total && top_ + VisibleLines() >= total;
}

void HugeView::ShowEnd() {
  if (!doc_) return;
  uint64_t total = std::max<uint64_t>(doc_->LineCount(), 1);
  caretLine_ = anchorLine_ = total - 1;
  wstring text;
  caretCol_ = anchorCol_ = doc_->GetLine(caretLine_, text) ? (uint32_t)text.size() : 0;
  uint64_t vis = (uint64_t)VisibleLines();
  top_ = total > vis ? total - vis : 0;
  left_ = 0;
  EnsureCaretVisible();
  if (onState) onState();
}

void HugeView::SetView(uint64_t top, uint64_t line, uint32_t col) {
  if (!doc_) return;
  uint64_t total = std::max<uint64_t>(doc_->LineCount(), 1);
  caretLine_ = anchorLine_ = std::min(line, total - 1);
  caretCol_ = anchorCol_ = col;
  top_ = std::min(top, total - 1);
  Invalidate();
  if (onState) onState();
}

void HugeView::GotoLine(uint64_t line, uint32_t col) {
  if (!doc_) return;
  uint64_t total = doc_->LineCount();
  caretLine_ = anchorLine_ = std::min(line, total ? total - 1 : 0);
  caretCol_ = anchorCol_ = col;
  int vis = VisibleLines();
  top_ = caretLine_ > (uint64_t)vis / 2 ? caretLine_ - vis / 2 : 0;
  left_ = 0;
  EnsureCaretVisible();
  if (onState) onState();
}

bool HugeView::HitTest(float x, float y, uint64_t& line, uint32_t& col) {
  if (!doc_) return false;
  uint64_t total = doc_->LineCount();
  line = top_ + (uint64_t)std::max(0.f, y / lineH_);
  if (line >= total) line = total ? total - 1 : 0;
  wstring text;
  doc_->GetLine(line, text);
  auto l = Layout(text);
  col = 0;
  if (!l) return true;
  BOOL trailing = FALSE, inside = FALSE;
  DWRITE_HIT_TEST_METRICS m{};
  l->HitTestPoint(x - gutterW_ + (float)left_, lineH_ / 2, &trailing, &inside, &m);
  col = m.textPosition + (trailing ? m.length : 0);
  col = std::min<uint32_t>(col, (uint32_t)text.size());
  return true;
}

void HugeView::MoveCaret(uint64_t line, uint32_t col, bool extend) {
  caretLine_ = line;
  caretCol_ = col;
  if (!extend) anchorLine_ = line, anchorCol_ = col;
  BlinkReset();
  EnsureCaretVisible();
  if (onState) onState();
}

void HugeView::BlinkReset() {
  caretOn_ = true;
  if (HasFocus()) SetTimer(hwnd, TIMER_BLINK, 530, nullptr);
}

void HugeView::Timer(UINT_PTR id) {
  if (id == TIMER_BLINK) {
    caretOn_ = !caretOn_;
    Invalidate();
  }
}

void HugeView::FocusChanged(bool f) {
  if (f) {
    BlinkReset();
    if (onFocus) onFocus();
  } else KillTimer(hwnd, TIMER_BLINK);
  Invalidate();
}

HCURSOR HugeView::CursorAt(float x, float y) {
  if (vbar_.Hit(x, y)) return LoadCursor(nullptr, IDC_ARROW);
  return LoadCursor(nullptr, x >= gutterW_ ? IDC_IBEAM : IDC_ARROW);
}

void HugeView::MouseDown(float x, float y, int b, unsigned mods, bool dbl) {
  Focus();
  if (b != 0) {
    if (b == 1) {
      HMENU m = CreatePopupMenu();
      bool canEdit = doc_ && doc_->CanEdit();
      AppendMenuW(m, MF_STRING | (canEdit && HasSelection() ? 0 : MF_GRAYED), 1, L"剪切\tCtrl+X");
      AppendMenuW(m, MF_STRING | (HasSelection() ? 0 : MF_GRAYED), 2, L"复制\tCtrl+C");
      AppendMenuW(m, MF_STRING | (canEdit ? 0 : MF_GRAYED), 3, L"粘贴\tCtrl+V");
      AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
      AppendMenuW(m, MF_STRING, 4, L"转到行...\tCtrl+G");
      POINT p;
      GetCursorPos(&p);
      int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
      DestroyMenu(m);
      if (cmd == 1) Cut();
      else if (cmd == 2) Copy();
      else if (cmd == 3) Paste();
      else if (cmd == 4) cmds::Run(L"workbench.gotoLine");
    }
    return;
  }
  if (vbar_.Down(x, y)) {
    top_ = (uint64_t)vbar_.pos;
    Capture(true);
    Invalidate();
    return;
  }
  uint64_t line;
  uint32_t col;
  if (!HitTest(x, y, line, col)) return;
  if (x < gutterW_) {  // select whole line
    anchorLine_ = line, anchorCol_ = 0;
    caretLine_ = line + 1 < doc_->LineCount() ? line + 1 : line;
    wstring t;
    if (caretLine_ == line) doc_->GetLine(line, t);
    caretCol_ = caretLine_ == line ? (uint32_t)t.size() : 0;
    selecting_ = true;
    Capture(true);
    Invalidate();
    if (onState) onState();
    return;
  }
  if (dbl) {
    wstring t;
    doc_->GetLine(line, t);
    uint32_t a = col, e = col;
    auto isW = [](wchar_t ch) { return iswalnum(ch) || ch == L'_' || ch > 0x2E80; };
    while (a > 0 && isW(t[a - 1])) a--;
    while (e < t.size() && isW(t[e])) e++;
    anchorLine_ = caretLine_ = line;
    anchorCol_ = a, caretCol_ = e;
    Invalidate();
    if (onState) onState();
    return;
  }
  MoveCaret(line, col, (mods & MOD_SHIFT_) != 0);
  wantX_ = -1;
  selecting_ = true;
  Capture(true);
}

void HugeView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      top_ = (uint64_t)vbar_.pos;
      Invalidate();
    }
    return;
  }
  bool h = vbar_.Hit(x, y);
  if (h != vbar_.hot) {
    vbar_.hot = h;
    Invalidate();
  }
  if (selecting_ && Captured()) {
    if (y < 0 && top_ > 0) top_--;
    if (y > H()) top_++;
    uint64_t line;
    uint32_t col;
    if (HitTest(std::max(x, gutterW_), std::clamp(y, 0.f, H() - 1), line, col)) {
      caretLine_ = line, caretCol_ = col;
      Invalidate();
      if (onState) onState();
    }
  }
}

void HugeView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  selecting_ = false;
  Capture(false);
  Invalidate();
}

void HugeView::Wheel(float n, bool horizontal, unsigned mods) {
  if (!doc_) return;
  if (mods & MOD_CTRL_) {
    g_wb->ApplyZoom(n > 0 ? 1 : -1);
    return;
  }
  if (horizontal) {
    left_ = std::max(0.0, left_ - n * charW_ * 8);
  } else {
    int64_t d = (int64_t)std::round(-n * 3);
    int64_t nt = (int64_t)top_ + d;
    ScrollTo((uint64_t)std::max<int64_t>(0, nt));
  }
  Invalidate();
}

wstring HugeView::SelectedText() const {
  if (!doc_ || !HasSelection()) return {};
  uint64_t l1, l2;
  uint32_t c1, c2;
  Normalize(l1, c1, l2, c2);
  wstring out, t;
  const wchar_t* eol = doc_->fmt.eol == 0 ? L"\r\n" : doc_->fmt.eol == 1 ? L"\r" : L"\n";
  for (uint64_t l = l1; l <= l2; l++) {
    doc_->GetLine(l, t);
    uint32_t a = l == l1 ? std::min<uint32_t>(c1, (uint32_t)t.size()) : 0;
    uint32_t b = l == l2 ? std::min<uint32_t>(c2, (uint32_t)t.size()) : (uint32_t)t.size();
    out.append(t, a, b - a);
    if (l != l2) out += eol;
    if (out.size() > (64u << 20)) break;
  }
  return out;
}

void HugeView::Copy() {
  if (HasSelection()) SetClipboardText(hwnd, SelectedText());
  else if (doc_) {  // copy the current line
    wstring t;
    doc_->GetLine(caretLine_, t);
    SetClipboardText(hwnd, t + L"\r\n");
  }
}

void HugeView::Cut() {
  if (!doc_ || !doc_->CanEdit() || !HasSelection()) return;
  Copy();
  DeleteSelection();
}

void HugeView::Paste() { InsertText(GetClipboardText(hwnd)); }

void HugeView::SelectAll() {
  if (!doc_) return;
  anchorLine_ = 0, anchorCol_ = 0;
  caretLine_ = doc_->LineCount() - 1;
  wstring t;
  doc_->GetLine(caretLine_, t);
  caretCol_ = (uint32_t)t.size();
  Invalidate();
  if (onState) onState();
}

void HugeView::DeleteSelection() {
  if (!HasSelection()) return;
  uint64_t l1, l2;
  uint32_t c1, c2;
  Normalize(l1, c1, l2, c2);
  wstring a, b;
  doc_->GetLine(l1, a);
  doc_->GetLine(l2, b);
  wstring merged = a.substr(0, std::min<size_t>(c1, a.size())) + b.substr(std::min<size_t>(c2, b.size()));
  doc_->Replace(l1, l2 - l1 + 1, {merged});
  caretLine_ = anchorLine_ = l1;
  caretCol_ = anchorCol_ = c1;
}

void HugeView::InsertText(const wstring& s) {
  if (!doc_) return;
  if (!doc_->CanEdit()) {
    g_wb->Notify(doc_->Saving() ? L"正在保存..." : L"正在建立行索引，完成后即可编辑。", 1);
    return;
  }
  if (searching_) return;
  bool hadSel = HasSelection();
  DeleteSelection();
  wstring line;
  doc_->GetLine(caretLine_, line);
  uint32_t col = std::min<uint32_t>(caretCol_, (uint32_t)line.size());
  wstring left = line.substr(0, col), right = line.substr(col);
  std::vector<wstring> parts;
  wstring cur = left;
  for (size_t i = 0; i < s.size(); i++) {
    wchar_t ch = s[i];
    if (ch == L'\r') {
      if (i + 1 < s.size() && s[i + 1] == L'\n') continue;
      ch = L'\n';
    }
    if (ch == L'\n') {
      parts.push_back(std::move(cur));
      cur.clear();
    } else cur += ch;
  }
  uint64_t endLine = caretLine_ + parts.size();
  uint32_t endCol = (uint32_t)cur.size();
  cur += right;
  parts.push_back(std::move(cur));
  bool merge = !hadSel && s.size() == 1 && s[0] != L'\n' && s[0] != L'\r';
  doc_->Replace(caretLine_, 1, std::move(parts), merge);
  MoveCaret(endLine, endCol, false);
}

bool HugeView::KeyDown(UINT vk, unsigned mods) {
  if (!doc_) return false;
  bool shift = mods & MOD_SHIFT_, ctrl = mods & MOD_CTRL_;
  uint64_t total = doc_->LineCount();
  wstring t;
  doc_->GetLine(caretLine_, t);
  auto lineLen = [&](uint64_t l) {
    wstring s;
    doc_->GetLine(l, s);
    return (uint32_t)s.size();
  };
  switch (vk) {
    case VK_LEFT:
      if (!shift && HasSelection()) {
        uint64_t l1, l2;
        uint32_t c1, c2;
        Normalize(l1, c1, l2, c2);
        MoveCaret(l1, c1, false);
      } else if (caretCol_ > 0) {
        uint32_t c = std::min<uint32_t>(caretCol_, (uint32_t)t.size()) - 1;
        if (ctrl) {
          while (c > 0 && iswspace(t[c])) c--;
          while (c > 0 && (iswalnum(t[c - 1]) || t[c - 1] == L'_')) c--;
        }
        MoveCaret(caretLine_, c, shift);
      } else if (caretLine_ > 0) MoveCaret(caretLine_ - 1, lineLen(caretLine_ - 1), shift);
      return true;
    case VK_RIGHT:
      if (!shift && HasSelection()) {
        uint64_t l1, l2;
        uint32_t c1, c2;
        Normalize(l1, c1, l2, c2);
        MoveCaret(l2, c2, false);
      } else if (caretCol_ < t.size()) {
        uint32_t c = caretCol_ + 1;
        if (ctrl) {
          while (c < t.size() && (iswalnum(t[c]) || t[c] == L'_')) c++;
          while (c < t.size() && iswspace(t[c])) c++;
        }
        MoveCaret(caretLine_, c, shift);
      } else if (caretLine_ + 1 < total) MoveCaret(caretLine_ + 1, 0, shift);
      return true;
    case VK_UP:
    case VK_DOWN: {
      if (ctrl) {
        Wheel(vk == VK_UP ? 1.f / 3 : -1.f / 3, false, 0);
        return true;
      }
      uint64_t nl = vk == VK_UP ? (caretLine_ ? caretLine_ - 1 : 0) : std::min(caretLine_ + 1, total - 1);
      if (wantX_ < 0) wantX_ = ColToX(t, std::min<uint32_t>(caretCol_, (uint32_t)t.size()));
      wstring n2;
      doc_->GetLine(nl, n2);
      uint32_t col = 0;
      auto l = Layout(n2);
      if (l) {
        BOOL tr, in;
        DWRITE_HIT_TEST_METRICS m{};
        l->HitTestPoint(wantX_, lineH_ / 2, &tr, &in, &m);
        col = std::min<uint32_t>(m.textPosition + (tr ? m.length : 0), (uint32_t)n2.size());
      }
      float keep = wantX_;
      MoveCaret(nl, col, shift);
      wantX_ = keep;
      return true;
    }
    case VK_PRIOR:
    case VK_NEXT: {
      int vis = VisibleLines();
      uint64_t nl = vk == VK_PRIOR ? (caretLine_ > (uint64_t)vis ? caretLine_ - vis : 0) : std::min(caretLine_ + vis, total - 1);
      top_ = vk == VK_PRIOR ? (top_ > (uint64_t)vis ? top_ - vis : 0) : std::min(top_ + vis, total - 1);
      MoveCaret(nl, std::min<uint32_t>(caretCol_, lineLen(nl)), shift);
      return true;
    }
    case VK_HOME:
      if (ctrl) MoveCaret(0, 0, shift);
      else {
        uint32_t ind = 0;
        while (ind < t.size() && (t[ind] == L' ' || t[ind] == L'\t')) ind++;
        MoveCaret(caretLine_, caretCol_ == ind ? 0 : ind, shift);
      }
      wantX_ = -1;
      return true;
    case VK_END:
      if (ctrl) {
        if (!doc_->Indexed()) g_wb->Notify(L"正在建立行索引，已显示到第 " + FormatCount(total) + L" 行", 1);
        MoveCaret(total - 1, lineLen(total - 1), shift);
      } else MoveCaret(caretLine_, (uint32_t)t.size(), shift);
      wantX_ = -1;
      return true;
    case VK_BACK:
      if (!doc_->CanEdit()) return InsertText(L""), true;
      if (HasSelection()) DeleteSelection();
      else if (caretCol_ > 0) {
        uint32_t c = std::min<uint32_t>(caretCol_, (uint32_t)t.size());
        uint32_t n = ctrl ? 0 : 1;
        if (ctrl) {
          uint32_t p = c;
          while (p > 0 && iswspace(t[p - 1])) p--;
          while (p > 0 && !iswspace(t[p - 1])) p--;
          n = c - p;
        }
        if (n == 0) n = 1;
        wstring nt = t.substr(0, c - n) + t.substr(c);
        doc_->Replace(caretLine_, 1, {nt}, true);
        caretCol_ = anchorCol_ = c - n;
      } else if (caretLine_ > 0) {
        wstring prev;
        doc_->GetLine(caretLine_ - 1, prev);
        doc_->Replace(caretLine_ - 1, 2, {prev + t});
        caretLine_ = anchorLine_ = caretLine_ - 1;
        caretCol_ = anchorCol_ = (uint32_t)prev.size();
      }
      MoveCaret(caretLine_, caretCol_, false);
      return true;
    case VK_DELETE:
      if (!doc_->CanEdit()) return InsertText(L""), true;
      if (HasSelection()) DeleteSelection();
      else if (caretCol_ < t.size()) {
        wstring nt = t.substr(0, caretCol_) + t.substr(caretCol_ + 1);
        doc_->Replace(caretLine_, 1, {nt}, true);
      } else if (caretLine_ + 1 < total) {
        wstring next;
        doc_->GetLine(caretLine_ + 1, next);
        doc_->Replace(caretLine_, 2, {t + next});
      }
      MoveCaret(caretLine_, caretCol_, false);
      return true;
    case VK_RETURN: InsertText(L"\n"); return true;
    case VK_TAB: InsertText(L"\t"); return true;
    case 'A': if (ctrl) return SelectAll(), true; break;
    case 'C': case VK_INSERT: if (ctrl) return Copy(), true; break;
    case 'X': if (ctrl) return Cut(), true; break;
    case 'V': if (ctrl) return Paste(), true; break;
    case 'Z':
    case 'Y':
      if (ctrl) {
        uint64_t line = caretLine_;
        bool redo = vk == 'Y' || shift;
        if (redo ? doc_->Redo(&line) : doc_->Undo(&line)) {
          wstring l2;
          doc_->GetLine(std::min(line, doc_->LineCount() - 1), l2);
          MoveCaret(std::min(line, doc_->LineCount() - 1), std::min<uint32_t>(caretCol_, (uint32_t)l2.size()), false);
        }
        return true;
      }
      break;
  }
  return false;
}

void HugeView::Char(wchar_t ch) {
  if (ch < 32 || ch == 127) return;
  if (CurrentMods() & MOD_CTRL_ && !(CurrentMods() & MOD_ALT_)) return;
  InsertText(wstring(1, ch));
}

void HugeView::Find(const FindOpts& o, int dir, std::function<void(bool)> done) {
  if (!doc_ || o.text.empty()) return done(false);
  uint64_t l1, l2;
  uint32_t c1, c2;
  Normalize(l1, c1, l2, c2);
  uint64_t line = dir > 0 ? l2 : l1;
  uint32_t col = dir > 0 ? c2 : c1;
  if (dir > 0 && !HasSelection()) col = caretCol_;
  cancel_ = true;
  auto doc = doc_;
  auto token = std::make_shared<std::atomic<bool>>(false);
  static std::shared_ptr<std::atomic<bool>> s_last;
  if (s_last) *s_last = true;
  s_last = token;
  searching_ = true;
  bool forward = dir >= 0;
  HugeView* self = this;
  g_wb->Notify(L"正在搜索...");
  StartJob([doc, o, line, col, forward, token, done, self] {
    HugeDoc::Hit hit;
    bool found = doc->Find(o, line, col, forward, hit, *token);
    if (*token) return;
    RunOnUI([doc, found, hit, done, self, token, o] {
      if (*token) return;
      bool still = false;
      for (auto* v : s_views) still |= v == self;
      if (!still || self->doc_ != doc) return;
      self->searching_ = false;
      if (found) {
        self->anchorLine_ = hit.line;
        self->anchorCol_ = hit.col;
        self->caretLine_ = hit.line;
        self->caretCol_ = hit.col + hit.len;
        int vis = self->VisibleLines();
        if (hit.line < self->top_ || hit.line >= self->top_ + vis) self->top_ = hit.line > (uint64_t)vis / 2 ? hit.line - vis / 2 : 0;
        self->EnsureCaretVisible();
        if (self->onState) self->onState();
        g_wb->Notify(Format(L"找到: 第 %s 行", FormatCount(hit.line + 1).c_str()));
      } else {
        g_wb->Notify(L"未找到 \"" + o.text + L"\"", 1);
      }
      done(found);
    });
  }, [doc, done, self, token] {
    if (*token) return;
    for (auto* v : s_views)
      if (v == self && v->doc_ == doc) {
        v->searching_ = false;
        TellNoMemory(L"搜索没有完成");
        return done(false);
      }
  });
}
