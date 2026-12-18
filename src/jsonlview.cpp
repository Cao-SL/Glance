// The JSONL record detail (csvview.h: JsonDetail): the record under the table's caret as a tree.
#include <cmath>

#include "chrome.h"
#include "csv.h"
#include "csvview.h"
#include "workbench.h"

namespace {
constexpr size_t kShowBytes = 300000;  // bytes of a string shown (复制值 copies all of it)
constexpr size_t kMaxRows = 20000;     // rows of a tree shown (展开全部 of a huge record)
constexpr size_t kAutoRows = 400;      // rows opened by default (beyond: containers start collapsed)
constexpr float kIndent = 14;

// the offsets of a tree parsed from a part of the record: from the record's start
void Shift(jsonl::Node& n, uint32_t by) {
  n.off += by;
  for (auto& k : n.kids) Shift(k, by);
}

bool IsContainer(const jsonl::Node* n) { return n && (n->kind == jsonl::Kind::Object || n->kind == jsonl::Kind::Array); }

jsonl::Seg SegOf(const jsonl::Node& n) {
  jsonl::Seg s;
  if (n.index >= 0) s.index = n.index;
  else s.key = n.key;
  return s;
}

wstring OneLine(wstring s, size_t max) {
  if (s.size() > max) s = s.substr(0, max) + L"…";
  for (auto& c : s)
    if (c == L'\n') c = 0x21B5;
    else if (c == L'\r' || c == L'\t') c = L' ';
  return s;
}
}  // namespace

void JsonDetail::Reset() {
  rec_ = gen_ = UINT64_MAX;
  rows_.clear();
  root_ = jsonl::Node{};
  text_.clear();
  bad_ = false;
  sel_ = hover_ = -1;
  scroll_ = 0;
  measuredW_ = -1;
  Invalidate();
}

void JsonDetail::ApplyZoom(float scale) {
  scale_ = scale;
  fontSize_ = 13.f * scale;
  lineH_ = std::round(fontSize_ * 1.7f);
  mono_ = gfx::MakeFormat(gfx::MonoFont(), fontSize_);
  wrap_ = gfx::MakeFormat(gfx::MonoFont(), fontSize_, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
  if (wrap_) {
    float sp = std::round(fontSize_ * 1.45f);
    wrap_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, sp, std::round(sp * 0.78f));
    wrap_->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
  }
  head_ = gfx::MakeFormat(gfx::UiFont(), fontSize_, DWRITE_FONT_WEIGHT_SEMI_BOLD);
  measuredW_ = -1;
  Invalidate();
}

void JsonDetail::Sync() {
  csv::Table* t = owner_->t_;
  uint64_t rec = UINT64_MAX;
  if (t && t->Ready() && t->Jsonl() && t->ViewRows())
    rec = t->RecordOf(t->RowAt(std::min<uint64_t>(t->caretRow, t->ViewRows() - 1)));
  uint64_t gen = t ? t->Generation() : UINT64_MAX;
  if (rec == rec_ && gen == gen_) return;
  Load(rec);
}

void JsonDetail::Load(uint64_t rec) {
  csv::Table* t = owner_->t_;
  wstring keep = sel_ >= 0 && sel_ < (int)rows_.size() ? jsonl::PathText(rows_[sel_].path, true) : L"";
  bool keepSel = sel_ >= 0;
  bool same = rec == rec_;
  float oldScroll = scroll_;
  rec_ = rec;
  gen_ = t ? t->Generation() : UINT64_MAX;
  rows_.clear();
  root_ = jsonl::Node{};
  text_.clear();
  bad_ = false;
  why_.clear();
  title_.clear();
  sub_.clear();
  badLay_.Reset();
  errLine_ = errCol_ = 0;
  hover_ = -1;
  if (!t || rec == UINT64_MAX) {
    sel_ = -1;
    scroll_ = 0;
    measuredW_ = -1;
    Invalidate();
    return;
  }
  t->ReadRecord(rec, text_);
  title_ = L"记录 " + FormatCount(rec + 1);
  int64_t line = 0, col = 0, len = 0;
  if (t->SourcePos(rec, UINT32_MAX, line, col, len)) sub_ = L"第 " + FormatCount((uint64_t)line) + L" 行";
  sub_ += (sub_.empty() ? L"" : L" · ") + FormatSize(text_.size());
  if (t->BadFields(rec) >= 0) {
    bad_ = true;
    t->RecordError(rec, why_, &errLine_, &errCol_);
  } else {
    size_t pos = 0;
    if (!jsonl::ParseTree(text_, root_, &pos, &why_)) bad_ = true;  // (changed since it was read)
  }
  Build();
  sel_ = -1;
  if (keepSel)
    for (size_t i = 0; i < rows_.size(); i++)
      if (jsonl::PathText(rows_[i].path, true) == keep) {
        sel_ = (int)i;
        break;
      }
  if (keepSel && sel_ < 0 && !rows_.empty()) sel_ = 0;
  measuredW_ = -1;
  scroll_ = same ? oldScroll : 0;
  Measure();
  if (!same && sel_ > 0) Reveal(sel_);
  ClampScroll();
  Invalidate();
}

bool JsonDetail::DefaultOpen(const jsonl::Node& n, int depth) const {
  return !n.lazy && n.count > 0 && depth < 4 && n.count <= 40 && rows_.size() < kAutoRows;
}

void JsonDetail::Build() {
  rows_.clear();
  if (bad_) return;
  jsonl::Path path;
  auto note = [&](int depth, int parent, int64_t more) {
    Row r;
    r.depth = depth;
    r.parent = parent;
    r.path = path;
    r.val = L"… 还有 " + FormatCount((uint64_t)more) + L" 项未显示 (复制值可得全部)";
    rows_.push_back(std::move(r));
  };
  auto add = [&](auto& self, jsonl::Node& n, int depth, int parent, const wstring& label) -> void {
    if (rows_.size() >= kMaxRows) return;
    int me = (int)rows_.size();
    rows_.push_back({});
    rows_[me].n = &n;
    rows_[me].depth = depth;
    rows_[me].parent = parent;
    rows_[me].path = path;
    rows_[me].key = label;
    if (IsContainer(&n)) {
      auto it = open_.find(jsonl::PathText(path, true));
      bool open = it != open_.end() ? it->second : DefaultOpen(n, depth);
      if (open && n.lazy) {  // (over the first reading's budget: read now)
        jsonl::Node sub;
        if (jsonl::ParseTree(std::string_view(text_).substr(n.off, n.len), sub)) {
          Shift(sub, n.off);
          sub.key = std::move(n.key);
          sub.index = n.index;
          n = std::move(sub);
        }
      }
      bool obj = n.kind == jsonl::Kind::Object;
      rows_[me].open = open && !n.lazy && n.count > 0;
      rows_[me].val = n.count == 0 ? (obj ? L"{}" : L"[]")
                                   : obj ? L"{" + FormatCount((uint64_t)n.count) + L" 个键}"
                                         : L"[" + FormatCount((uint64_t)n.count) + L" 项]";
      if (!rows_[me].open && n.count > 0) {
        string c;
        jsonl::Compact(std::string_view(text_).substr(n.off, std::min<size_t>(n.len, 4000)), c, 400);
        rows_[me].preview = OneLine(Widen(c), 200);
      }
      if (rows_[me].open) {
        for (auto& k : n.kids) {
          path.push_back(SegOf(k));
          self(self, k, depth + 1, me, k.index >= 0 ? L"[" + std::to_wstring(k.index) + L"]" : Widen(k.key));
          path.pop_back();
        }
        if (n.count > (int64_t)n.kids.size() && rows_.size() < kMaxRows) note(depth + 1, me, n.count - (int64_t)n.kids.size());
      }
      return;
    }
    switch (n.kind) {
      case jsonl::Kind::String: {
        if (n.text.empty()) {
          rows_[me].val = L"\"\"";
          break;
        }
        bool cut = n.text.size() > kShowBytes;
        rows_[me].val = Widen(cut ? std::string_view(n.text).substr(0, kShowBytes) : std::string_view(n.text));
        if (cut) rows_[me].val += L"…\n(共 " + FormatSize(n.text.size()) + L"，复制值可得全文)";
        break;
      }
      default: rows_[me].val = Widen(n.text);
    }
  };
  if (IsContainer(&root_)) {
    for (auto& k : root_.kids) {
      path.push_back(SegOf(k));
      add(add, k, 0, -1, k.index >= 0 ? L"[" + std::to_wstring(k.index) + L"]" : Widen(k.key));
      path.pop_back();
    }
    if (root_.count > (int64_t)root_.kids.size()) note(0, -1, root_.count - (int64_t)root_.kids.size());
  } else add(add, root_, 0, -1, L"值");
}

float JsonDetail::ValueX(const Row& r) const {
  float x = 8 + r.depth * kIndent * scale_ + 16 * scale_;
  if (!r.n) return x;
  return x + r.keyW + std::round(fontSize_ * 0.9f);
}

void JsonDetail::Measure() {
  measuredW_ = W();
  float y = 0;
  float spacing = std::round(fontSize_ * 1.45f);
  for (auto& r : rows_) {
    r.y = y;
    r.h = lineH_;
    r.lay.Reset();
    float x = 8 + r.depth * kIndent * scale_ + 16 * scale_;
    r.keyW = r.key.empty() ? 0 : std::min(gfx::TextWidth(r.key, mono_.Get()) + 1, std::max(60.f, (W() - x) * 0.42f));
    float vx = ValueX(r), avail = std::max(40.f, W() - 14 - vx);
    bool str = r.n && r.n->kind == jsonl::Kind::String && !r.n->text.empty();
    bool multi = str && (r.val.find(L'\n') != wstring::npos || r.val.size() > 160 ||
                         gfx::TextWidth(r.val, mono_.Get()) > avail);
    if (!r.n && r.val.size() * fontSize_ * 0.6f > avail) multi = true;  // (a long note)
    if (multi) {
      ComPtr<IDWriteTextLayout> lay;
      gfx::DW()->CreateTextLayout(r.val.data(), (UINT32)r.val.size(), wrap_.Get(), avail, 1e7f, &lay);
      if (lay) {
        DWRITE_TEXT_METRICS m{};
        lay->GetMetrics(&m);
        r.lay = lay;
        r.h = std::max(lineH_, std::ceil(m.height) + (lineH_ - spacing));
      }
    }
    y += r.h;
  }
  contentH_ = y + 6;
  ClampScroll();
}

void JsonDetail::ClampScroll() { scroll_ = std::clamp(scroll_, 0.f, std::max(0.f, contentH_ - ViewH())); }

void JsonDetail::Resized() {
  measuredW_ = -1;
  Invalidate();
}

int JsonDetail::RowAt(float y) const {
  float ty = y - HeadH() + scroll_;
  if (y < HeadH() || ty < 0 || rows_.empty()) return -1;
  size_t lo = 0, hi = rows_.size();
  while (hi - lo > 1) {
    size_t mid = (lo + hi) / 2;
    if (rows_[mid].y <= ty) lo = mid;
    else hi = mid;
  }
  return ty < rows_[lo].y + rows_[lo].h ? (int)lo : -1;
}

int JsonDetail::ButtonAt(float x, float y) const {
  if (y < 3 || y > HeadH() - 3) return 0;
  float bw = std::round(fontSize_ * 1.85f);
  if (x >= W() - 6 - bw && x < W() - 6) return 2;
  if (x >= W() - 6 - 2 * bw - 2 && x < W() - 6 - bw - 2) return 1;
  return 0;
}

void JsonDetail::Reveal(int i) {
  if (i < 0 || i >= (int)rows_.size()) return;
  const Row& r = rows_[i];
  float vh = ViewH();
  if (r.y < scroll_ || r.h > vh) scroll_ = r.y;
  else if (r.y + r.h > scroll_ + vh) scroll_ = r.y + r.h - vh;
  ClampScroll();
}

void JsonDetail::Select(int i, bool reveal) {
  if (rows_.empty()) return;
  sel_ = std::clamp(i, 0, (int)rows_.size() - 1);
  if (measuredW_ != W()) Measure();
  if (reveal) Reveal(sel_);
  Invalidate();
}

void JsonDetail::Toggle(int i, int open) {
  if (i < 0 || i >= (int)rows_.size() || !IsContainer(rows_[i].n) || rows_[i].n->count == 0) return;
  bool want = open < 0 ? !rows_[i].open : open > 0;
  if (want == rows_[i].open) return;
  wstring keep = sel_ >= 0 && sel_ < (int)rows_.size() ? jsonl::PathText(rows_[sel_].path, true) : L"";
  wstring me = jsonl::PathText(rows_[i].path, true);
  open_[me] = want;
  Build();
  if (sel_ >= 0) {
    sel_ = -1;
    for (size_t k = 0; k < rows_.size() && sel_ < 0; k++)
      if (jsonl::PathText(rows_[k].path, true) == keep) sel_ = (int)k;
    if (sel_ < 0)  // (inside what was closed: the container)
      for (size_t k = 0; k < rows_.size() && sel_ < 0; k++)
        if (jsonl::PathText(rows_[k].path, true) == me) sel_ = (int)k;
  }
  Measure();
  Invalidate();
}

void JsonDetail::SetAll(int i, bool open) {
  // the containers' paths below row i (or the whole record)
  jsonl::Path path;
  auto walk = [&](auto& self, const jsonl::Node& n) -> void {
    if (!IsContainer(&n) || open_.size() > 200000) return;
    open_[jsonl::PathText(path, true)] = open;
    for (auto& k : n.kids) {
      path.push_back(SegOf(k));
      self(self, k);
      path.pop_back();
    }
  };
  if (i >= 0 && i < (int)rows_.size() && rows_[i].n) {
    path = rows_[i].path;
    walk(walk, *rows_[i].n);
  } else {
    for (auto& k : root_.kids) {
      path.assign(1, SegOf(k));
      walk(walk, k);
    }
  }
  wstring keep = sel_ >= 0 && sel_ < (int)rows_.size() ? jsonl::PathText(rows_[sel_].path, true) : L"";
  Build();
  if (sel_ >= 0) {
    sel_ = 0;
    for (size_t k = 0; k < rows_.size(); k++)
      if (jsonl::PathText(rows_[k].path, true) == keep) sel_ = (int)k;
  }
  Measure();
  if (sel_ >= 0) Reveal(sel_);
  Invalidate();
}

string JsonDetail::ValueOf(int i) const {
  if (bad_) return text_;
  if (i < 0 || i >= (int)rows_.size() || !rows_[i].n) return "";
  const jsonl::Node* n = rows_[i].n;
  if (IsContainer(n)) return jsonl::Pretty(std::string_view(text_).substr(n->off, n->len));
  return n->text;
}

wstring JsonDetail::PathOf(int i) const {
  if (i < 0 || i >= (int)rows_.size()) return L"";
  wstring p = jsonl::PathText(rows_[i].path, true);
  return p.empty() ? L"." : p;
}

wstring JsonDetail::SelectedPath() const {
  return sel_ >= 0 && sel_ < (int)rows_.size() && rows_[sel_].n ? jsonl::PathText(rows_[sel_].path, true) : L"";
}

void JsonDetail::CopyValue(int i) {
  if (!bad_ && (i < 0 || i >= (int)rows_.size() || !rows_[i].n)) return;
  SetClipboardText(hwnd, Widen(ValueOf(i)));
}

void JsonDetail::CopyPath(int i) {
  if (i < 0 || i >= (int)rows_.size() || !rows_[i].n) return;
  SetClipboardText(hwnd, PathOf(i));
}

void JsonDetail::AddColumn(int i) {
  if (i < 0 || i >= (int)rows_.size() || !rows_[i].n || rows_[i].path.empty()) return;
  wstring err;
  if (!owner_->AddPathColumn(jsonl::PathText(rows_[i].path, false), &err)) g_wb->Notify(L"无法添加列: " + err, 1);
}

void JsonDetail::Jump(int i) {
  csv::Table* t = owner_->t_;
  if (!t || rec_ == UINT64_MAX) return;
  int64_t line = 0, col = 0, len = 0;
  bool ok = bad_ ? t->SourcePos(rec_, 0, line, col, len)
                 : i >= 0 && i < (int)rows_.size() && rows_[i].n && t->SourceAt(rec_, rows_[i].n->off, rows_[i].n->len, line, col, len);
  if (!ok) return;
  owner_->JumpToSource(line, col, len);
}

void JsonDetail::ShowMenu(int i) {
  bool row = i >= 0 && i < (int)rows_.size() && rows_[i].n;
  UINT g = row ? 0 : MF_GRAYED;
  bool col = row && !rows_[i].path.empty();
  if (col)  // already a column: checked
    for (auto& c : owner_->t_->Columns())
      if (c.path == rows_[i].path) col = false;
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | (row || bad_ ? 0 : MF_GRAYED), 1, L"复制值\tCtrl+C");
  AppendMenuW(m, MF_STRING | g, 2, L"复制路径\tCtrl+Shift+C");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (col ? 0 : MF_GRAYED), 3, L"添加为列");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  bool cont = row && IsContainer(rows_[i].n) && rows_[i].n->count > 0;
  AppendMenuW(m, MF_STRING | (cont ? 0 : MF_GRAYED), 4, L"展开全部子项");
  AppendMenuW(m, MF_STRING | (bad_ ? MF_GRAYED : 0), 5, L"全部展开");
  AppendMenuW(m, MF_STRING | (bad_ ? MF_GRAYED : 0), 6, L"全部折叠");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (row || bad_ ? 0 : MF_GRAYED), 7, L"在源文本中定位");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 8, owner_->DetailRight() ? L"详情显示在底部" : L"详情显示在右侧");
  AppendMenuW(m, MF_STRING, 9, L"隐藏详情");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  switch (cmd) {
    case 1: CopyValue(i); break;
    case 2: CopyPath(i); break;
    case 3: AddColumn(i); break;
    case 4: SetAll(i, true); break;
    case 5: SetAll(-1, true); break;
    case 6: SetAll(-1, false); break;
    case 7: Jump(i); break;
    case 8: owner_->SetDetailRight(!owner_->DetailRight()); break;
    case 9: owner_->SetDetail(0); break;
  }
}

// ---------------------------------------------------------------- painting
void JsonDetail::Paint(Canvas& c) {
  const Theme& th = g_theme;
  D2D1_COLOR_F bg = Hex(th.edBg), fg = Hex(th.edFg);
  c.Fill(0, 0, W(), H(), bg);
  if (measuredW_ != W()) Measure();
  bool focus = HasFocus();
  auto* ui = gfx::Fmt(gfx::Role::UI);
  // ---- header: 记录 N · 第 L 行 · size, the side and close buttons
  float hh = HeadH(), bw = std::round(fontSize_ * 1.85f);
  c.Fill(0, 0, W(), hh, Alpha(th.fg, th.dark ? 0.045f : 0.035f));
  c.Line(0, hh - 0.5f, W(), hh - 0.5f, th.border);
  float tx = 10, right = W() - 6 - 2 * bw - 8;
  if (!title_.empty()) {
    float tw = std::min(gfx::TextWidth(title_, head_.Get()) + 2, std::max(0.f, right - tx));
    c.Text(title_, tx, 0, tw, hh, th.fg, head_.Get());
    tx += tw + 10;
    if (bad_) {
      c.Icon(ic::Error, tx + 7, hh / 2, Hex(0xF14C4C), gfx::Role::IconSmall);
      tx += 18;
    }
    if (right - tx > 30) c.Text(sub_, tx, 0, right - tx, hh, th.fgMuted, ui);
  } else c.Text(L"记录详情", tx, 0, std::max(0.f, right - tx), hh, th.fgMuted, head_.Get());
  for (int b = 1; b <= 2; b++) {
    float bx = b == 2 ? W() - 6 - bw : W() - 6 - 2 * bw - 2;
    if (hoverBtn_ == b) c.FillRound(bx, (hh - bw) / 2, bw, bw, 4, th.hover);
    wchar_t glyph = b == 2 ? ic::Close : owner_->DetailRight() ? (wchar_t)0xEB57 : ic::Split;
    c.Icon(glyph, bx + bw / 2, hh / 2, th.fgMuted, gfx::Role::IconSmall);
  }
  float vh = ViewH();
  c.PushClip(0, hh, W(), vh);
  if (title_.empty()) {
    c.Text(L"没有选中的记录", 12, hh + 10, W() - 24, lineH_, th.fgMuted, ui);
  } else if (bad_) {
    // why it is not JSON, then the line as it is
    wstring msg = L"不是有效的 JSON: " + why_ + (errLine_ > 0 ? Format(L" (第 %lld 行，第 %lld 列)", errLine_, errCol_) : L"");
    float y = hh + 8 - scroll_, w = std::max(40.f, W() - 28);
    ComPtr<IDWriteTextLayout> lay;
    auto prose = gfx::MakeFormat(gfx::UiFont(), fontSize_, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
    if (prose) prose->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
    gfx::DW()->CreateTextLayout(msg.data(), (UINT32)msg.size(), prose ? prose.Get() : wrap_.Get(), w, 1e7f, &lay);
    DWRITE_TEXT_METRICS m{};
    if (lay) {
      lay->GetMetrics(&m);
      c.rt->DrawTextLayout({12, y}, lay.Get(), c.B(Hex(0xF14C4C)));
    }
    y += m.height + 10;
    if (!badLay_) {
      wstring raw = Widen(std::string_view(text_).substr(0, 100000));
      while (!raw.empty() && (raw[0] == L'\r' || raw[0] == L'\n')) raw.erase(0, 1);
      if (text_.size() > 100000) raw += L"…";
      gfx::DW()->CreateTextLayout(raw.data(), (UINT32)raw.size(), wrap_.Get(), w, 1e7f, &badLay_);
    }
    if (badLay_) {
      DWRITE_TEXT_METRICS bm{};
      badLay_->GetMetrics(&bm);
      c.Fill(8, y - 4, W() - 20, bm.height + 8, Alpha(th.fg, 0.04f));
      c.rt->DrawTextLayout({12, y}, badLay_.Get(), c.B(fg));
      contentH_ = y - (hh + 8 - scroll_) + bm.height + 20;
    }
  } else {
    // rows on screen
    size_t first = 0;
    {
      size_t lo = 0, hi = rows_.size();
      while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if (rows_[mid].y <= scroll_) lo = mid;
        else hi = mid;
      }
      first = lo;
    }
    D2D1_COLOR_F selCol = focus ? th.selected : th.selectedInactive;
    D2D1_COLOR_F guide = Alpha(th.fgMuted, 0.18f);
    float spacing = std::round(fontSize_ * 1.45f);
    for (size_t i = first; i < rows_.size(); i++) {
      const Row& r = rows_[i];
      float y = hh + r.y - scroll_;
      if (y > hh + vh) break;
      if (y + r.h < hh) continue;
      if ((int)i == sel_) c.Fill(0, y, W(), r.h, selCol);
      else if ((int)i == hover_) c.Fill(0, y, W(), r.h, th.hover);
      for (int d = 0; d < r.depth; d++) {  // indent guides
        float gx = std::round(8 + d * kIndent * scale_ + 7 * scale_) + 0.5f;
        c.Line(gx, y, gx, y + r.h, guide);
      }
      float x = 8 + r.depth * kIndent * scale_;
      if (!r.n) {  // a note
        c.Text(r.val, x + 16 * scale_, y, W() - x - 30, lineH_, th.fgMuted, mono_.Get());
        continue;
      }
      bool cont = IsContainer(r.n);
      if (cont && r.n->count > 0)
        c.Icon(r.open ? ic::ChevronDown : ic::ChevronRight, x + 7 * scale_, y + lineH_ / 2, th.fgMuted, gfx::Role::IconSmall);
      float kx = x + 16 * scale_;
      bool item = r.n->index >= 0;
      c.Text(r.key, kx, y, r.keyW, lineH_, item ? th.fgMuted : Hex(th.synProperty), mono_.Get());
      c.Text(L":", kx + r.keyW, y, fontSize_, lineH_, th.fgMuted, mono_.Get());
      float vx = ValueX(r), avail = std::max(0.f, W() - 14 - vx);
      D2D1_COLOR_F vc = fg;
      switch (r.n->kind) {
        case jsonl::Kind::String: vc = r.n->text.empty() ? th.fgMuted : Hex(th.synString); break;
        case jsonl::Kind::Number: vc = Hex(th.synNumber); break;
        case jsonl::Kind::True:
        case jsonl::Kind::False: vc = Hex(th.synKeyword); break;
        case jsonl::Kind::Null: vc = th.fgMuted; break;
        default: vc = th.fgMuted;
      }
      if (r.lay) {
        c.PushClip(vx, y, avail + 8, r.h);
        c.rt->DrawTextLayout({vx, y + (lineH_ - spacing) / 2}, r.lay.Get(), c.B(vc));
        c.PopClip();
      } else {
        float w = cont ? std::min(gfx::TextWidth(r.val, mono_.Get()) + 2, avail) : avail;
        c.Text(r.val, vx, y, w, lineH_, vc, mono_.Get());
        if (cont && !r.preview.empty() && avail - w > 40)
          c.Text(r.preview, vx + w + 8, y, avail - w - 8, lineH_, Alpha(th.fgMuted, 0.75f), mono_.Get());
      }
    }
  }
  c.PopClip();
  // scroll bar
  vbar_.total = contentH_;
  vbar_.page = vh;
  vbar_.pos = scroll_;
  vbar_.w = 10;
  vbar_.SetTrack(W() - 10, hh, vh);
  vbar_.Paint(c);
  if (focus) c.Stroke(0.5f, 0.5f, W() - 1, H() - 1, Alpha(th.focusBorder, 0.6f));
}

// ---------------------------------------------------------------- input
HCURSOR JsonDetail::CursorAt(float x, float y) {
  if (ButtonAt(x, y)) return LoadCursor(nullptr, IDC_HAND);
  return LoadCursor(nullptr, IDC_ARROW);
}

void JsonDetail::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  HideTip();
  Focus();
  if (int btn = ButtonAt(x, y); btn && b == 0) {
    if (btn == 1) owner_->SetDetailRight(!owner_->DetailRight());
    else owner_->SetDetail(0);
    return;
  }
  if (y < HeadH()) return;
  if (b == 0 && vbar_.Down(x, y)) {
    if (vbar_.dragging) Capture(true);
    else scroll_ = (float)vbar_.pos;
    ClampScroll();
    Invalidate();
    return;
  }
  int i = RowAt(y);
  if (i < 0) {
    if (b == 1) ShowMenu(-1);
    return;
  }
  Select(i, false);
  const Row& r = rows_[i];
  if (b == 1) return ShowMenu(i);
  if (b != 0 || !r.n) return;
  float x0 = 8 + r.depth * kIndent * scale_;
  bool cont = IsContainer(r.n);
  if (cont && (dbl || (x >= x0 - 2 && x < x0 + 16 * scale_ + 2))) return Toggle(i);
  if (dbl) Jump(i);
}

void JsonDetail::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = (float)vbar_.pos;
      ClampScroll();
      Invalidate();
    }
    return;
  }
  int btn = ButtonAt(x, y), row = btn || vbar_.Hit(x, y) ? -1 : RowAt(y);
  bool vh = vbar_.Hit(x, y);
  if (btn != hoverBtn_ || row != hover_ || vh != vbar_.hot) {
    if (btn != hoverBtn_) {
      wstring tip = btn == 1 ? (owner_->DetailRight() ? L"详情显示在底部" : L"详情显示在右侧") : btn == 2 ? L"隐藏详情" : L"";
      tip_ = tip;
      if (tip.empty()) HideTip();
      else ShowTip(hwnd, tip);
    }
    hoverBtn_ = btn;
    hover_ = row;
    vbar_.hot = vh;
    Invalidate();
  }
}

void JsonDetail::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  if (Captured()) Capture(false);
}

void JsonDetail::MouseLeave() {
  hover_ = -1;
  hoverBtn_ = 0;
  vbar_.hot = false;
  tip_.clear();
  HideTip();
  Invalidate();
}

void JsonDetail::Wheel(float n, bool horizontal, unsigned mods) {
  if (mods & MOD_CTRL_) return g_wb->ApplyZoom(n > 0 ? 1 : -1);
  if (horizontal) return;
  scroll_ -= n * lineH_ * 3;
  ClampScroll();
  Invalidate();
}

void JsonDetail::FocusChanged(bool f) {
  if (f && owner_->onFocus) owner_->onFocus();
  if (f && sel_ < 0 && !rows_.empty()) sel_ = 0;
  Invalidate();
  owner_->Invalidate();  // (the grid's caret: inactive)
}

bool JsonDetail::KeyDown(UINT vk, unsigned mods) {
  bool ctrl = mods & MOD_CTRL_, shift = mods & MOD_SHIFT_;
  if (mods & MOD_ALT_) return false;
  if (vk == VK_ESCAPE || (vk == VK_F6 && !ctrl)) return owner_->Focus(), true;
  if (ctrl && vk == 'C') return (shift ? CopyPath(sel_) : CopyValue(sel_)), true;
  if (ctrl && !shift && (vk == 'F' || vk == 'G')) {  // (the table's filter / 转到行)
    owner_->Focus();
    return vk == 'F' ? owner_->FocusFilter() : owner_->PromptGoto(), true;
  }
  if (ctrl && (vk == VK_UP || vk == VK_DOWN)) {  // the previous / next record, the focus stays here
    csv::Table* t = owner_->t_;
    if (t && t->ViewRows()) owner_->MoveCaret((int64_t)t->caretRow + (vk == VK_UP ? -1 : 1), t->caretCol, false);
    return true;
  }
  if (rows_.empty()) {
    if (vk == VK_PRIOR || vk == VK_NEXT) {
      scroll_ += (vk == VK_NEXT ? 1 : -1) * ViewH() * 0.9f;
      ClampScroll();
      Invalidate();
      return true;
    }
    return false;
  }
  int n = (int)rows_.size(), s = sel_ < 0 ? 0 : sel_;
  switch (vk) {
    case VK_UP: return Select(sel_ < 0 ? 0 : s - 1), true;
    case VK_DOWN: return Select(sel_ < 0 ? 0 : s + 1), true;
    case VK_HOME: return Select(0), true;
    case VK_END: return Select(n - 1), true;
    case VK_PRIOR:
    case VK_NEXT: {
      if (measuredW_ != W()) Measure();
      float target = rows_[s].y + (vk == VK_NEXT ? 1 : -1) * ViewH() * 0.9f;
      int i = s;
      if (vk == VK_NEXT)
        while (i + 1 < n && rows_[i + 1].y <= target) i++;
      else
        while (i > 0 && rows_[i].y > target) i--;
      scroll_ += (vk == VK_NEXT ? 1 : -1) * ViewH() * 0.9f;
      ClampScroll();
      return Select(i), true;
    }
    case VK_LEFT:
      if (IsContainer(rows_[s].n) && rows_[s].open) return Toggle(s, 0), true;
      if (rows_[s].parent >= 0) return Select(rows_[s].parent), true;
      return true;
    case VK_RIGHT:
      if (IsContainer(rows_[s].n) && rows_[s].n->count > 0) {
        if (!rows_[s].open) return Toggle(s, 1), true;
        return Select(s + 1), true;
      }
      return true;
    case VK_RETURN:
    case VK_SPACE:
      if (IsContainer(rows_[s].n)) Toggle(s);
      else if (vk == VK_RETURN) Jump(s);
      return true;
    case VK_MULTIPLY: return SetAll(s, true), true;
  }
  return false;
}

// ---------------------------------------------------------------- test hook
wstring JsonDetail::Remote(const wstring& op, const wstring& arg) {
  Sync();
  if (measuredW_ != W()) Measure();
  int i = _wtoi(arg.c_str());
  auto bad = [&] { return i < 0 || i >= (int)rows_.size(); };
  if (op == L"detail") {
    wstring s = Format(L"record=%lld rows=%zu sel=%d scroll=%.0f contentH=%.0f viewH=%.0f w=%.0f bad=%d focus=%d title=%s sub=%s",
                       rec_ == UINT64_MAX ? -1LL : (long long)rec_, rows_.size(), sel_, scroll_, contentH_, ViewH(), W(),
                       (int)bad_, (int)HasFocus(), title_.c_str(), sub_.c_str());
    if (bad_) s += L"\nwhy=" + why_ + Format(L" at %lld:%lld", errLine_, errCol_);
    size_t limit = arg.empty() ? 400 : (size_t)_wtoi(arg.c_str());
    for (size_t k = 0; k < rows_.size() && k < limit; k++) {
      const Row& r = rows_[k];
      s += Format(L"\n%zu:%s%s ", k, wstring((size_t)r.depth * 2, L' ').c_str(),
                  !r.n ? L"~" : IsContainer(r.n) && r.n->count > 0 ? (r.open ? L"v" : L">") : L"-");
      if (r.n) s += r.key + L" = ";
      s += OneLine(r.val, 120);
      if (!r.preview.empty()) s += L"  " + OneLine(r.preview, 80);
      if (r.lay) s += Format(L"  [h=%.0f]", r.h);
    }
    return s;
  }
  if (op == L"dsel") return bad() ? L"error: no such row" : (Select(i), L"ok");
  if (op == L"dtoggle") return bad() ? L"error: no such row" : (Toggle(i), L"ok");
  if (op == L"dexpand") return SetAll(arg.empty() ? -1 : i, true), L"ok";
  if (op == L"dcollapse") return SetAll(arg.empty() ? -1 : i, false), L"ok";
  if (op == L"dcopy") {  // the text 复制值 / 复制路径 would put on the clipboard (the clipboard is left alone)
    if (!bad_ && bad()) return L"error: no such row";
    return arg.find(L"path") != wstring::npos ? PathOf(i) : Widen(ValueOf(i));
  }
  if (op == L"dcol") return bad() ? L"error: no such row" : (AddColumn(i), L"ok");
  if (op == L"djump") return Jump(i), L"ok";
  if (op == L"dfocus") return Focus(), L"ok";
  if (op == L"dkey") {
    unsigned mods = 0;
    wstring k = Lower(arg);
    for (;;) {
      if (k.rfind(L"shift+", 0) == 0) mods |= MOD_SHIFT_, k = k.substr(6);
      else if (k.rfind(L"ctrl+", 0) == 0) mods |= MOD_CTRL_, k = k.substr(5);
      else break;
    }
    static const struct {
      const wchar_t* name;
      UINT vk;
    } keys[] = {{L"left", VK_LEFT},   {L"right", VK_RIGHT},   {L"up", VK_UP},         {L"down", VK_DOWN},
                {L"pageup", VK_PRIOR}, {L"pagedown", VK_NEXT}, {L"home", VK_HOME},     {L"end", VK_END},
                {L"escape", VK_ESCAPE}, {L"enter", VK_RETURN}, {L"space", VK_SPACE},   {L"f6", VK_F6},
                {L"multiply", VK_MULTIPLY}};
    for (auto& e : keys)
      if (k == e.name) return KeyDown(e.vk, mods) ? L"ok" : L"ok (not handled)";
    return L"error: unknown key";
  }
  if (op == L"dclick" || op == L"ddbl") {
    float x = 0, y = 0;
    swscanf_s(arg.c_str(), L"%f %f", &x, &y);
    MouseDown(x, y, 0, 0, op == L"ddbl");
    MouseUp(x, y, 0, 0);
    return L"ok";
  }
  if (op == L"dhover") {
    float x = 0, y = 0;
    swscanf_s(arg.c_str(), L"%f %f", &x, &y);
    MouseMove(x, y, 0);
    return Format(L"hover=%d btn=%d tip=", hover_, hoverBtn_) + tip_;
  }
  if (op == L"dscroll") {
    Wheel(-(float)_wtof(arg.c_str()) / 3, false, 0);
    return Format(L"scroll=%.0f", scroll_);
  }
  return L"error: unknown detail op " + op;
}
