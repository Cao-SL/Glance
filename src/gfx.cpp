#include "gfx.h"
#include "uia.h"

Theme g_theme;

void LoadTheme(bool dark) {
  Theme& t = g_theme;
  t.dark = dark;
  if (dark) {  // VSCode "Dark Modern"
    t.editorBg = Hex(0x1F1F1F); t.sideBg = Hex(0x181818); t.actBg = Hex(0x181818); t.panelBg = Hex(0x181818);
    t.tabBg = Hex(0x181818); t.tabActiveBg = Hex(0x1F1F1F); t.statusBg = Hex(0x181818); t.statusFg = Hex(0xCCCCCC);
    t.statusItemHover = Hex(0xFFFFFF, 0.12f);
    t.fg = Hex(0xCCCCCC); t.fgMuted = Hex(0x9D9D9D); t.fgDisabled = Hex(0x6E7681); t.border = Hex(0x2B2B2B);
    t.accent = Hex(0x0078D4); t.focusBorder = Hex(0x0078D4); t.hover = Hex(0x2A2D2E); t.selected = Hex(0x04395E);
    t.selectedInactive = Hex(0x37373D); t.inputBg = Hex(0x313131); t.inputBorder = Hex(0x3C3C3C);
    t.buttonBg = Hex(0x0078D4); t.buttonHover = Hex(0x026EC1); t.buttonFg = Hex(0xFFFFFF);
    t.badgeBg = Hex(0x0078D4); t.badgeFg = Hex(0xFFFFFF); t.scrollThumb = Hex(0x797979, 0.4f);
    t.scrollThumbHover = Hex(0x646464, 0.7f); t.shadow = Hex(0x000000, 0.36f); t.menuBg = Hex(0x1F1F1F);
    t.link = Hex(0x4DAAFC); t.codeBg = Hex(0x2B2B2B); t.quoteBar = Hex(0x585858); t.matchFg = Hex(0x2AAAFF);
    t.gitModified = Hex(0xE2C08D); t.gitAdded = Hex(0x81B88B); t.gitDeleted = Hex(0xC74E39);
    t.gitUntracked = Hex(0x73C991); t.gitConflict = Hex(0xE4676B); t.gitIgnored = Hex(0x8C8C8C); t.gitRenamed = Hex(0x73C991);
    t.synFg = 0xCCCCCC; t.synComment = 0x6A9955; t.synKeyword = 0x569CD6; t.synControl = 0xC586C0; t.synType = 0x4EC9B0;
    t.synString = 0xCE9178; t.synNumber = 0xB5CEA8; t.synPreproc = 0xC586C0; t.synOperator = 0xD4D4D4;
    t.synFunction = 0xDCDCAA; t.synVariable = 0x9CDCFE; t.synRegex = 0xD16969; t.synEscape = 0xD7BA7D;
    t.synTag = 0x569CD6; t.synAttr = 0x9CDCFE; t.synHeading = 0x569CD6; t.synLink = 0x4DAAFC; t.synError = 0xF44747;
    t.synConstant = 0x4FC1FF;
    t.synProperty = 0x9CDCFE; t.synDiffAdd = 0x81B88B; t.synDiffDel = 0xE06C6C; t.synDiffHeader = 0x569CD6;
    t.edBg = 0x1F1F1F; t.edFg = 0xCCCCCC; t.edLineNo = 0x6E7681; t.edLineNoActive = 0xCCCCCC; t.edCaretLine = 0x282828;
    t.edSelection = 0x264F78; t.edSelectionInactive = 0x3A3D41; t.edWhitespace = 0x3B3B3B; t.edIndentGuide = 0x404040;
    t.edFindMatch = 0x9E6A03; t.edWordHighlight = 0x575757; t.edCaret = 0xAEAFAD; t.edAddedBg = 0x2A3D2A; t.edDeletedBg = 0x4B1818;
    const uint32_t a[16] = {0x000000, 0xCD3131, 0x0DBC79, 0xE5E510, 0x2472C8, 0xBC3FBC, 0x11A8CD, 0xE5E5E5,
                            0x666666, 0xF14C4C, 0x23D18B, 0xF5F543, 0x3B8EEA, 0xD670D6, 0x29B8DB, 0xE5E5E5};
    std::copy(a, a + 16, t.ansi);
    t.termBg = 0x181818; t.termFg = 0xCCCCCC;
  } else {  // "Light Modern"
    t.editorBg = Hex(0xFFFFFF); t.sideBg = Hex(0xF8F8F8); t.actBg = Hex(0xF8F8F8); t.panelBg = Hex(0xF8F8F8);
    t.tabBg = Hex(0xF8F8F8); t.tabActiveBg = Hex(0xFFFFFF); t.statusBg = Hex(0xF8F8F8); t.statusFg = Hex(0x3B3B3B);
    t.statusItemHover = Hex(0x000000, 0.08f);
    t.fg = Hex(0x3B3B3B); t.fgMuted = Hex(0x616161); t.fgDisabled = Hex(0x8E8E90); t.border = Hex(0xE5E5E5);
    t.accent = Hex(0x005FB8); t.focusBorder = Hex(0x005FB8); t.hover = Hex(0xF2F2F2); t.selected = Hex(0xD6E7F8);
    t.selectedInactive = Hex(0xE4E6F1); t.inputBg = Hex(0xFFFFFF); t.inputBorder = Hex(0xCECECE);
    t.buttonBg = Hex(0x005FB8); t.buttonHover = Hex(0x0258A8); t.buttonFg = Hex(0xFFFFFF);
    t.badgeBg = Hex(0x005FB8); t.badgeFg = Hex(0xFFFFFF); t.scrollThumb = Hex(0x646464, 0.4f);
    t.scrollThumbHover = Hex(0x646464, 0.7f); t.shadow = Hex(0x000000, 0.16f); t.menuBg = Hex(0xFFFFFF);
    t.link = Hex(0x005FB8); t.codeBg = Hex(0xF2F2F2); t.quoteBar = Hex(0xD0D0D0); t.matchFg = Hex(0x0066BF);
    t.gitModified = Hex(0x895503); t.gitAdded = Hex(0x587C0C); t.gitDeleted = Hex(0xAD0707);
    t.gitUntracked = Hex(0x007100); t.gitConflict = Hex(0xAD0707); t.gitIgnored = Hex(0x8E8E90); t.gitRenamed = Hex(0x007100);
    t.synFg = 0x3B3B3B; t.synComment = 0x008000; t.synKeyword = 0x0000FF; t.synControl = 0xAF00DB; t.synType = 0x267F99;
    t.synString = 0xA31515; t.synNumber = 0x098658; t.synPreproc = 0xAF00DB; t.synOperator = 0x3B3B3B;
    t.synFunction = 0x795E26; t.synVariable = 0x001080; t.synRegex = 0x811F3F; t.synEscape = 0xEE0000;
    t.synTag = 0x800000; t.synAttr = 0xE50000; t.synHeading = 0x800000; t.synLink = 0x0451A5; t.synError = 0xCD3131;
    t.synConstant = 0x0070C1;
    t.synProperty = 0x0451A5; t.synDiffAdd = 0x587C0C; t.synDiffDel = 0xAD0707; t.synDiffHeader = 0x0000FF;
    t.edBg = 0xFFFFFF; t.edFg = 0x3B3B3B; t.edLineNo = 0x6E7681; t.edLineNoActive = 0x171184; t.edCaretLine = 0xF3F3F3;
    t.edSelection = 0xADD6FF; t.edSelectionInactive = 0xE5EBF1; t.edWhitespace = 0xD3D3D3; t.edIndentGuide = 0xD3D3D3;
    t.edFindMatch = 0xF8C9A5; t.edWordHighlight = 0xD8D8D8; t.edCaret = 0x000000; t.edAddedBg = 0xDDF2D0; t.edDeletedBg = 0xF9D7D7;
    const uint32_t a[16] = {0x000000, 0xCD3131, 0x00BC00, 0x949800, 0x0451A5, 0xBC05BC, 0x0598BC, 0x555555,
                            0x666666, 0xCD3131, 0x14CE14, 0xB5BA00, 0x0451A5, 0xBC05BC, 0x0598BC, 0xA5A5A5};
    std::copy(a, a + 16, t.ansi);
    t.termBg = 0xF8F8F8; t.termFg = 0x3B3B3B;
  }
}

// ---------------------------------------------------------------- factories
namespace gfx {
static ComPtr<ID2D1Factory1> s_d2d;
static ComPtr<IDWriteFactory5> s_dw;
static ComPtr<IDWriteFontCollection1> s_icons;
static ComPtr<IDWriteInMemoryFontFileLoader> s_loader;
static ComPtr<IDWriteTextFormat> s_fmt[(int)Role::Count];
static wstring s_ui = L"Segoe UI", s_mono = L"Consolas";

static bool HasFamily(const wchar_t* name) {
  ComPtr<IDWriteFontCollection> sys;
  s_dw->GetSystemFontCollection(&sys);
  UINT32 idx;
  BOOL exists = FALSE;
  sys->FindFamilyName(name, &idx, &exists);
  return exists;
}

void Init() {
  D2D1_FACTORY_OPTIONS opts{};
  D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &opts, &s_d2d);
  DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory5), (IUnknown**)s_dw.GetAddressOf());
  if (HasFamily(L"Cascadia Mono")) s_mono = L"Cascadia Mono";

  // Codicon font from resources -> in-memory font collection.
  HRSRC res = FindResourceW(g_hInst, MAKEINTRESOURCEW(200), RT_RCDATA);
  if (res && s_dw) {
    void* data = LockResource(LoadResource(g_hInst, res));
    DWORD size = SizeofResource(g_hInst, res);
    s_dw->CreateInMemoryFontFileLoader(&s_loader);
    s_dw->RegisterFontFileLoader(s_loader.Get());
    ComPtr<IDWriteFontFile> file;
    s_loader->CreateInMemoryFontFileReference(s_dw.Get(), data, size, nullptr, &file);
    ComPtr<IDWriteFontSetBuilder1> builder;
    s_dw->CreateFontSetBuilder(&builder);
    builder->AddFontFile(file.Get());
    ComPtr<IDWriteFontSet> set;
    builder->CreateFontSet(&set);
    s_dw->CreateFontCollectionFromFontSet(set.Get(), &s_icons);
  }
}

ID2D1Factory1* D2D() { return s_d2d.Get(); }
IDWriteFactory5* DW() { return s_dw.Get(); }
IDWriteFontCollection1* IconCollection() { return s_icons.Get(); }
const wstring& UiFont() { return s_ui; }
const wstring& MonoFont() { return s_mono; }

ComPtr<IDWriteTextFormat> MakeFormat(const wstring& family, float size, DWRITE_FONT_WEIGHT w, DWRITE_FONT_STYLE s,
                                     bool wrap, IDWriteFontCollection* coll) {
  ComPtr<IDWriteTextFormat> f;
  s_dw->CreateTextFormat(family.c_str(), coll, w, s, DWRITE_FONT_STRETCH_NORMAL, size, L"zh-cn", &f);
  if (!f) return f;
  if (!wrap) {
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    ComPtr<IDWriteInlineObject> sign;
    s_dw->CreateEllipsisTrimmingSign(f.Get(), &sign);
    f->SetTrimming(&trim, sign.Get());
  }
  return f;
}

IDWriteTextFormat* Fmt(Role r) {
  auto& f = s_fmt[(int)r];
  if (!f) {
    switch (r) {
      case Role::UI: f = MakeFormat(s_ui, 13); break;
      case Role::UISmall: f = MakeFormat(s_ui, 11.5f); break;
      case Role::UIBold: f = MakeFormat(s_ui, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD); break;
      case Role::Header: f = MakeFormat(s_ui, 11, DWRITE_FONT_WEIGHT_SEMI_BOLD); break;
      case Role::Icon: f = MakeFormat(L"codicon", 16, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, false, s_icons.Get()); break;
      case Role::IconSmall: f = MakeFormat(L"codicon", 14, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, false, s_icons.Get()); break;
      case Role::IconLarge: f = MakeFormat(L"codicon", 24, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, false, s_icons.Get()); break;
      case Role::Mono: f = MakeFormat(s_mono, 13); break;
      default: break;
    }
    if (f && (r == Role::Icon || r == Role::IconSmall || r == Role::IconLarge)) f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
  }
  return f.Get();
}

float TextWidth(std::wstring_view s, IDWriteTextFormat* f) {
  ComPtr<IDWriteTextLayout> l;
  s_dw->CreateTextLayout(s.data(), (UINT32)s.size(), f, 100000.f, 100.f, &l);
  DWRITE_TEXT_METRICS m{};
  if (l) l->GetMetrics(&m);
  return m.widthIncludingTrailingWhitespace;
}
}  // namespace gfx

// ---------------------------------------------------------------- Canvas
Canvas::Canvas(ID2D1RenderTarget* t) : rt(t) {
  rt->CreateSolidColorBrush(D2D1::ColorF(0), &brush_);
  FLOAT dx = 96, dy = 96;
  rt->GetDpi(&dx, &dy);
  s_ = dx > 0 ? dx / 96.f : 1.f;
}

// Pixel snapping. Geometry is in DIPs; at 150% a 1-DIP border at a whole DIP falls on half a device pixel and
// Direct2D smears it over two pixels at half strength (a blurry, washed-out line). So the edges of fills and
// strokes are rounded to device pixels, and a thin line (under 2 px) is drawn exactly 1 px thick: crisp borders
// at every scale, and neighbouring fills that share an edge still meet without a gap.
void Canvas::SnapSpan(float a, float len, float& o0, float& o1) const {
  float p0 = std::round(a * s_);
  float p1 = len * s_ < 2.f ? p0 + 1.f : std::round((a + len) * s_);
  o0 = p0 / s_, o1 = p1 / s_;
}

float Canvas::SnapWidth(float width) const { return (width * s_ < 2.f ? 1.f : std::round(width * s_)) / s_; }

CanvasRec* Canvas::rec = nullptr;
void Canvas::Said(std::wstring_view s, float x, float y, float w, float h) {
  if (rec) rec->Text(s, x, y, w, h);
}

void Canvas::Fill(float x, float y, float w, float h, D2D1_COLOR_F c) {
  if (rec) rec->Fill(x, y, w, h, c);
  if (w <= 0 || h <= 0) {  // (as before: not snapped)
    if (w && h) rt->FillRectangle(D2D1::RectF(x, y, x + w, y + h), B(c));
    return;
  }
  D2D1_RECT_F r;
  SnapSpan(x, w, r.left, r.right);
  SnapSpan(y, h, r.top, r.bottom);
  rt->FillRectangle(r, B(c));
}
void Canvas::FillRound(float x, float y, float w, float h, float r, D2D1_COLOR_F c) {
  if (rec) rec->Fill(x, y, w, h, c);
  rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r), B(c));
}
// (x, y, w, h) is the rectangle the stroke is centered on, as with Direct2D: callers pass x + 0.5 etc. for a
// 1-DIP border inside the box x..x+w; the outline is snapped so it covers whole device pixels.
D2D1_RECT_F Canvas::StrokeRect(float x, float y, float w, float h, float width, float& sw) const {
  sw = SnapWidth(width);
  float o = width / 2, so = sw / 2;
  float l = std::round((x - o) * s_) / s_, t = std::round((y - o) * s_) / s_;
  float r = std::round((x + w + o) * s_) / s_, b = std::round((y + h + o) * s_) / s_;
  return D2D1::RectF(l + so, t + so, std::max(l + so, r - so), std::max(t + so, b - so));
}
void Canvas::Stroke(float x, float y, float w, float h, D2D1_COLOR_F c, float width) {
  float sw;
  D2D1_RECT_F r = StrokeRect(x, y, w, h, width, sw);
  rt->DrawRectangle(r, B(c), sw);
}
void Canvas::StrokeRound(float x, float y, float w, float h, float r, D2D1_COLOR_F c, float width) {
  float sw;
  D2D1_RECT_F rc = StrokeRect(x, y, w, h, width, sw);
  rt->DrawRoundedRectangle(D2D1::RoundedRect(rc, r, r), B(c), sw);
}
void Canvas::Line(float x1, float y1, float x2, float y2, D2D1_COLOR_F c, float width) {
  // horizontal and vertical lines are thin fills (snapped); others are drawn as given
  if (y1 == y2) return Fill(std::min(x1, x2), y1 - width / 2, std::abs(x2 - x1), width, c);
  if (x1 == x2) return Fill(x1 - width / 2, std::min(y1, y2), width, std::abs(y2 - y1), c);
  rt->DrawLine({x1, y1}, {x2, y2}, B(c), width);
}
void Canvas::Text(std::wstring_view s, float x, float y, float w, float h, D2D1_COLOR_F c, IDWriteTextFormat* f,
                  DWRITE_TEXT_ALIGNMENT align) {
  if (s.empty() || w <= 0) return;
  Said(s, x, y, w, h);
  if (!f) f = gfx::Fmt(gfx::Role::UI);
  if (align != DWRITE_TEXT_ALIGNMENT_LEADING) f->SetTextAlignment(align);
  rt->DrawText(s.data(), (UINT32)s.size(), f, D2D1::RectF(x, y, x + w, y + h), B(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
  if (align != DWRITE_TEXT_ALIGNMENT_LEADING) f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
}
void Canvas::TextHighlighted(std::wstring_view s, const std::vector<int>& hl, float x, float y, float w, float h,
                             D2D1_COLOR_F c, D2D1_COLOR_F hc, IDWriteTextFormat* f) {
  if (s.empty() || w <= 0) return;
  Said(s, x, y, w, h);
  if (!f) f = gfx::Fmt(gfx::Role::UI);
  ComPtr<IDWriteTextLayout> l;
  gfx::DW()->CreateTextLayout(s.data(), (UINT32)s.size(), f, w, h, &l);
  if (!l) return;
  ComPtr<ID2D1SolidColorBrush> hb;
  rt->CreateSolidColorBrush(hc, &hb);
  for (int p : hl) {
    if (p < 0 || p >= (int)s.size()) continue;
    l->SetDrawingEffect(hb.Get(), {(UINT32)p, 1});
    l->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, {(UINT32)p, 1});
  }
  rt->DrawTextLayout({x, y}, l.Get(), B(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}
void Canvas::Icon(wchar_t glyph, float cx, float cy, D2D1_COLOR_F c, gfx::Role role) {
  if (rec) rec->Icon(glyph, cx, cy);
  float s = role == gfx::Role::IconLarge ? 28.f : 20.f;
  rt->DrawText(&glyph, 1, gfx::Fmt(role), D2D1::RectF(cx - s, cy - s / 2, cx + s, cy + s / 2), B(c));
}
void Canvas::PushClip(float x, float y, float w, float h) {
  if (rec) rec->clips.push_back({x, y, x + w, y + h});
  rt->PushAxisAlignedClip(D2D1::RectF(x, y, x + w, y + h), D2D1_ANTIALIAS_MODE_ALIASED);
}
void Canvas::PopClip() {
  if (rec && !rec->clips.empty()) rec->clips.pop_back();
  rt->PopAxisAlignedClip();
}
