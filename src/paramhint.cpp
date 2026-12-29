#include "paramhint.h"

#include "workbench.h"

namespace {
constexpr float kPadX = 9, kPadY = 5, kGap = 5;
constexpr float kMaxW = 620;

float HeightOf(IDWriteTextLayout* l) {
  DWRITE_TEXT_METRICS m{};
  if (l) l->GetMetrics(&m);
  return m.height;
}
float WidthOf(IDWriteTextLayout* l) {
  DWRITE_TEXT_METRICS m{};
  if (l) l->GetMetrics(&m);
  return m.widthIncludingTrailingWhitespace;
}
ComPtr<IDWriteTextLayout> LayOut(const wstring& s, IDWriteTextFormat* f, float w, int maxLines) {
  ComPtr<IDWriteTextLayout> l;
  gfx::DW()->CreateTextLayout(s.data(), (UINT32)s.size(), f, w, 10000, &l);
  if (!l) return l;
  l->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  l->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  // no more than so many lines, the last one with an ellipsis
  UINT32 n = 0;
  l->GetLineMetrics(nullptr, 0, &n);
  if ((int)n > maxLines) {
    std::vector<DWRITE_LINE_METRICS> m(n);
    l->GetLineMetrics(m.data(), n, &n);
    size_t keep = 0;
    for (int i = 0; i < maxLines; i++) keep += m[i].length;
    wstring cut = s.substr(0, keep > 2 ? keep - 2 : keep);
    while (!cut.empty() && iswspace(cut.back())) cut.pop_back();
    return LayOut(cut + L"…", f, w, maxLines + 1);
  }
  return l;
}
}  // namespace

ParamHint& ParamHint::Get() {
  static ParamHint* s = nullptr;
  if (!s) {
    s = new ParamHint();
    s->Create(g_mainHwnd, WS_CHILD | WS_CLIPSIBLINGS);
  }
  return *s;
}

void ParamHint::Open(const void* owner, View v, int x, int top, int bottom, const RECT& area) {
  owner_ = owner;
  v_ = std::move(v);
  x_ = x, top_ = top, bottom_ = bottom, area_ = area;
  Place();
  Invalidate();
}

void ParamHint::MoveTo(int x, int top, int bottom, const RECT& area) {
  if (!owner_) return;
  if (x == x_ && top == top_ && bottom == bottom_ && EqualRect(&area, &area_)) return;
  x_ = x, top_ = top, bottom_ = bottom, area_ = area;
  Place();
}

void ParamHint::Close() {
  if (!owner_) return;
  owner_ = nullptr;
  onSwitch = nullptr;
  ShowWindow(hwnd, SW_HIDE);
  label_.Reset(), param_.Reset(), doc_.Reset();
}

void ParamHint::Build(float maxW) {
  auto* mono = gfx::Fmt(gfx::Role::Mono);
  auto* ui = gfx::Fmt(gfx::Role::UI);
  lead_ = v_.count > 1 ? 44 + gfx::TextWidth(Format(L"%d/%d", v_.count, v_.count), gfx::Fmt(gfx::Role::UISmall)) : 0;
  const float w = std::max(80.f, maxW - 2 * kPadX - lead_);
  label_ = LayOut(v_.label, mono, w, 6);
  if (label_ && v_.from >= 0) label_->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, {(UINT32)v_.from, (UINT32)v_.len});
  const float full = std::max(80.f, maxW - 2 * kPadX);
  param_ = v_.paramDoc.empty() ? nullptr : LayOut(v_.param + L": " + v_.paramDoc, ui, full, 3);
  if (param_) param_->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, {0, (UINT32)v_.param.size() + 1});
  doc_ = v_.doc.empty() ? nullptr : LayOut(v_.doc, ui, full, 3);
}

void ParamHint::Place() {
  dpi = WindowDpi(hwnd);
  const int gap = Px(3), edge = Px(4);
  const int roomAbove = top_ - gap - area_.top, roomBelow = area_.bottom - bottom_ - gap;
  const float maxW = std::min(kMaxW, Dip((int)(area_.right - area_.left) - 2 * edge));
  Build(maxW);
  // above the line, with as much of the documentation as fits there
  auto height = [&](int blocks) {
    float h = 2 * kPadY + std::max(18.f, HeightOf(label_.Get()));
    if (blocks > 0 && param_) h += kGap * 2 + HeightOf(param_.Get());
    if (blocks > 1 && doc_) h += (param_ ? kGap : kGap * 2) + HeightOf(doc_.Get());
    return h;
  };
  lines_ = 2;
  while (lines_ && Px(height(lines_)) > roomAbove) lines_--;
  bool below = false;
  if (Px(height(lines_)) > roomAbove && roomBelow > roomAbove) {
    below = true, lines_ = 2;
    while (lines_ && Px(height(lines_)) > roomBelow) lines_--;
  }
  float w = lead_ + WidthOf(label_.Get());
  if (lines_ > 0 && param_) w = std::max(w, WidthOf(param_.Get()));
  if (lines_ > 1 && doc_) w = std::max(w, WidthOf(doc_.Get()));
  wdip_ = std::min(maxW, w + 2 * kPadX + 1), hdip_ = height(lines_);
  const int pw = Px(wdip_), ph = Px(hdip_);
  const int x = std::clamp(x_ - Px(kPadX) - Px(lead_), (int)area_.left + edge, std::max((int)area_.left + edge, (int)area_.right - pw - edge));
  const int y = below ? bottom_ + gap : top_ - gap - ph;
  SetWindowPos(hwnd, HWND_TOP, x, y, pw, ph, SWP_SHOWWINDOW | SWP_NOACTIVATE);
  Invalidate();
}

void ParamHint::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.menuBg);
  c.Stroke(0.5f, 0.5f, W() - 1, H() - 1, t.inputBorder);  // (it lies on text: the menus' border is too faint there)
  if (!label_) return;
  const float top = kPadY, lh = std::max(18.f, HeightOf(label_.Get()));
  if (v_.count > 1) {
    const float cy = top + std::min(9.f, lh / 2);
    if (arrow_) c.FillRound(arrow_ < 0 ? 4.f : lead_ - 15, cy - 9, 18, 18, 3, t.hover);
    c.Icon(ic::ChevronUp, 13, cy, arrow_ < 0 ? t.fg : t.fgMuted, gfx::Role::IconSmall);
    c.Text(Format(L"%d/%d", v_.index + 1, v_.count), 22, cy - 9, lead_ - 37, 18, t.fgMuted, gfx::Fmt(gfx::Role::UISmall), DWRITE_TEXT_ALIGNMENT_CENTER);
    c.Icon(ic::ChevronDown, lead_ - 6, cy, arrow_ > 0 ? t.fg : t.fgMuted, gfx::Role::IconSmall);
  }
  if (v_.from >= 0) {
    ComPtr<ID2D1SolidColorBrush> b;
    c.rt->CreateSolidColorBrush(t.link, &b);
    label_->SetDrawingEffect(b.Get(), {(UINT32)v_.from, (UINT32)v_.len});
  }
  c.rt->DrawTextLayout({kPadX + lead_, top + (lh > HeightOf(label_.Get()) ? (lh - HeightOf(label_.Get())) / 2 : 0)}, label_.Get(), c.B(t.fg), D2D1_DRAW_TEXT_OPTIONS_CLIP);
  if (v_.from >= 0) label_->SetDrawingEffect(nullptr, {(UINT32)v_.from, (UINT32)v_.len});
  float y = top + lh;
  const bool p = lines_ > 0 && param_, d = lines_ > 1 && doc_;
  if (p || d) {
    y += kGap;
    c.Line(1, y, W() - 1, y, t.border);
    y += kGap;
  }
  if (p) {
    c.rt->DrawTextLayout({kPadX, y}, param_.Get(), c.B(t.fg), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    y += HeightOf(param_.Get()) + kGap;
  }
  if (d) c.rt->DrawTextLayout({kPadX, y}, doc_.Get(), c.B(t.fgMuted), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

int ParamHint::ArrowAt(float x, float y) const {
  if (v_.count < 2 || y > kPadY + 20) return 0;
  return x < 22 ? -1 : x >= lead_ - 15 && x < lead_ + 5 ? 1 : 0;
}
void ParamHint::MouseMove(float x, float y, unsigned) {
  const int a = ArrowAt(x, y);
  if (a != arrow_) arrow_ = a, Invalidate();
}
void ParamHint::MouseLeave() {
  if (arrow_) arrow_ = 0, Invalidate();
}
void ParamHint::MouseDown(float x, float y, int b, unsigned, bool) {
  if (const int a = ArrowAt(x, y); a && !b && onSwitch) onSwitch(a);
}
LRESULT ParamHint::Message(UINT msg, WPARAM, LPARAM, bool& handled) {
  if (msg == WM_MOUSEACTIVATE) return handled = true, MA_NOACTIVATE;
  handled = false;
  return 0;
}

wstring ParamHint::State() const {
  if (!owner_) return L"closed";
  RECT rc;
  GetWindowRect(hwnd, &rc);
  MapWindowPoints(nullptr, g_mainHwnd, (POINT*)&rc, 2);
  wstring s = Format(L"open %d/%d ", v_.index + 1, v_.count) + v_.label;
  s += L" | active=" + (v_.from < 0 ? wstring(L"none") : v_.label.substr(v_.from, v_.len));
  if (!v_.paramDoc.empty()) s += L" | param=" + v_.param + L": " + v_.paramDoc;
  if (!v_.doc.empty()) s += L" | doc=" + v_.doc;
  s += Format(L" | at=%d,%d %dx%d %s blocks=%d", (int)rc.left, (int)rc.top, (int)(rc.right - rc.left), (int)(rc.bottom - rc.top), rc.bottom <= top_ ? L"above" : L"below", lines_);
  return s;
}
