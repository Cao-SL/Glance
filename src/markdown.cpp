#include "markdown.h"

#include <md4c.h>

#include "editor.h"
#include "workbench.h"

enum : uint8_t { R_BOLD = 1, R_ITALIC = 2, R_CODE = 4, R_LINK = 8, R_STRIKE = 16 };

struct MdRun {
  uint32_t start = 0, len = 0;
  uint8_t style = 0;
  wstring href;
};

struct MdText {
  wstring text;
  std::vector<MdRun> runs;
  ComPtr<IDWriteTextLayout> layout;
  float w = 0, h = 0;
};

struct MdBlock {
  enum Type { Para, Heading, Code, Html, Hr, Table } type = Para;
  int level = 0;   // heading level
  int quote = 0;   // blockquote depth
  int indent = 0;  // list depth
  wstring bullet;  // list marker, "" if none: "•" / "◦" / "▪" (list depth 1 / 2 / 3+), or an ordered item's "N." / "N)"
  bool task = false, checked = false;
  int srcLine = 0;
  std::vector<uint8_t> quoteLists;  // per enclosing blockquote (outermost first): the list depth it starts at
  MdText body;
  MdText num;  // an ordered item's number, laid out in the body font
  // list marker placement (relative to y): the first line's baseline and the marker's centre, and the font size
  float markBase = 0, markCy = 0, markFs = 0, numBase = 0;
  // tables
  std::vector<std::vector<MdText>> cells;  // rows x cols
  std::vector<int> align;                  // per column: 0 default/left, 1 center, 2 right
  int headRows = 0;
  std::vector<float> colW, rowH;
  // layout
  float y = 0, h = 0, x = 0, w = 0, marginTop = 0;
};

// ---------------------------------------------------------------- parsing
namespace {
struct ListCtx {
  bool ordered = false;
  unsigned next = 1;
  char delim = '.';
};

struct Parser {
  const char* base = nullptr;
  size_t size = 0;
  std::vector<size_t> lineStarts;
  std::vector<std::unique_ptr<MdBlock>>* out = nullptr;
  int quote = 0;
  std::vector<uint8_t> quoteLists;  // per open blockquote: the list depth when it opened
  std::vector<ListCtx> lists;
  wstring pendingBullet;
  bool pendingTask = false, pendingChecked = false;
  int pendingLine = -1;
  MdBlock* cur = nullptr;     // block receiving text
  MdText* curText = nullptr;  // where text goes (block body or table cell)
  MdBlock* table = nullptr;
  int styleBold = 0, styleItalic = 0, styleCode = 0, styleStrike = 0, styleImg = 0;
  std::vector<wstring> hrefs;

  int LineOf(const char* p) const {
    if (p < base || p > base + size) return -1;
    size_t off = (size_t)(p - base);
    auto it = std::upper_bound(lineStarts.begin(), lineStarts.end(), off);
    return (int)(it - lineStarts.begin()) - 1;
  }
  MdBlock* NewBlock(MdBlock::Type t) {
    auto b = std::make_unique<MdBlock>();
    b->type = t;
    b->quote = quote;
    b->quoteLists = quoteLists;
    b->indent = (int)lists.size();
    b->srcLine = pendingLine;
    if (!pendingBullet.empty() && (t == MdBlock::Para || t == MdBlock::Heading || t == MdBlock::Code)) {
      b->bullet = pendingBullet;
      b->task = pendingTask;
      b->checked = pendingChecked;
      pendingBullet.clear();
      pendingTask = false;
    }
    out->push_back(std::move(b));
    return out->back().get();
  }
  uint8_t Style() const {
    uint8_t s = 0;
    if (styleBold) s |= R_BOLD;
    if (styleItalic) s |= R_ITALIC;
    if (styleCode) s |= R_CODE;
    if (styleStrike) s |= R_STRIKE;
    if (!hrefs.empty()) s |= R_LINK;
    return s;
  }
  void Append(const wstring& t) {
    if (!curText) {
      // text directly inside a tight list item
      cur = NewBlock(MdBlock::Para);
      curText = &cur->body;
    }
    if (t.empty()) return;
    uint8_t st = Style();
    uint32_t start = (uint32_t)curText->text.size();
    curText->text += t;
    if (st) {
      auto& runs = curText->runs;
      wstring href = hrefs.empty() ? L"" : hrefs.back();
      if (!runs.empty() && runs.back().style == st && runs.back().start + runs.back().len == start && runs.back().href == href)
        runs.back().len += (uint32_t)t.size();
      else runs.push_back({start, (uint32_t)t.size(), st, href});
    }
  }
};

wstring Attr(const MD_ATTRIBUTE& a) { return Widen(std::string_view(a.text, a.size)); }

wstring Entity(std::string_view e) {
  static const struct {
    const char* n;
    wchar_t c;
  } named[] = {{"&amp;", L'&'},    {"&lt;", L'<'},     {"&gt;", L'>'},     {"&quot;", L'"'},  {"&apos;", L'\''},
               {"&nbsp;", 0xA0},   {"&copy;", 0xA9},   {"&reg;", 0xAE},    {"&trade;", 0x2122}, {"&hellip;", 0x2026},
               {"&mdash;", 0x2014}, {"&ndash;", 0x2013}, {"&laquo;", 0xAB}, {"&raquo;", 0xBB}, {"&times;", 0xD7},
               {"&rarr;", 0x2192}, {"&larr;", 0x2190}, {"&middot;", 0xB7}};
  for (auto& n : named)
    if (e == n.n) return wstring(1, n.c);
  if (e.size() > 3 && e[1] == '#') {
    uint32_t cp = (e[2] == 'x' || e[2] == 'X') ? strtoul(string(e.substr(3)).c_str(), nullptr, 16)
                                                : strtoul(string(e.substr(2)).c_str(), nullptr, 10);
    if (cp == 0 || cp > 0x10FFFF) cp = 0xFFFD;
    if (cp > 0xFFFF) {
      wstring s;
      s += (wchar_t)(0xD800 + ((cp - 0x10000) >> 10));
      s += (wchar_t)(0xDC00 + ((cp - 0x10000) & 0x3FF));
      return s;
    }
    return wstring(1, (wchar_t)cp);
  }
  return Widen(e);
}

int EnterBlock(MD_BLOCKTYPE t, void* detail, void* u) {
  auto* p = (Parser*)u;
  switch (t) {
    case MD_BLOCK_QUOTE:
      p->quote++;
      p->quoteLists.push_back((uint8_t)std::min<size_t>(p->lists.size(), 255));
      break;
    case MD_BLOCK_UL: p->lists.push_back({false, 1, '.'}); break;
    case MD_BLOCK_OL: {
      auto* d = (MD_BLOCK_OL_DETAIL*)detail;
      p->lists.push_back({true, d->start, (char)d->mark_delimiter});
      break;
    }
    case MD_BLOCK_LI: {
      auto* d = (MD_BLOCK_LI_DETAIL*)detail;
      ListCtx& l = p->lists.back();
      if (l.ordered) p->pendingBullet = std::to_wstring(l.next++) + (wchar_t)l.delim;
      else p->pendingBullet = p->lists.size() <= 1 ? L"•" : p->lists.size() == 2 ? L"◦" : L"▪";  // (as browsers do)
      p->pendingTask = d->is_task != 0;
      p->pendingChecked = d->is_task && (d->task_mark == 'x' || d->task_mark == 'X');
      if (d->is_task) p->pendingLine = p->LineOf(p->base + d->task_mark_offset);
      p->cur = nullptr;
      p->curText = nullptr;
      break;
    }
    case MD_BLOCK_HR: p->NewBlock(MdBlock::Hr); break;
    case MD_BLOCK_H:
      p->cur = p->NewBlock(MdBlock::Heading);
      p->cur->level = (int)((MD_BLOCK_H_DETAIL*)detail)->level;
      p->curText = &p->cur->body;
      break;
    case MD_BLOCK_CODE:
      p->cur = p->NewBlock(MdBlock::Code);
      p->curText = &p->cur->body;
      break;
    case MD_BLOCK_HTML:
      p->cur = p->NewBlock(MdBlock::Html);
      p->curText = &p->cur->body;
      break;
    case MD_BLOCK_P:
      p->cur = p->NewBlock(MdBlock::Para);
      p->curText = &p->cur->body;
      break;
    case MD_BLOCK_TABLE:
      p->table = p->NewBlock(MdBlock::Table);
      p->table->align.assign(((MD_BLOCK_TABLE_DETAIL*)detail)->col_count, 0);
      p->table->headRows = (int)((MD_BLOCK_TABLE_DETAIL*)detail)->head_row_count;
      break;
    case MD_BLOCK_TR:
      if (p->table) p->table->cells.emplace_back();
      break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD:
      if (p->table && !p->table->cells.empty()) {
        auto& row = p->table->cells.back();
        auto* d = (MD_BLOCK_TD_DETAIL*)detail;
        size_t col = row.size();
        if (col < p->table->align.size())
          p->table->align[col] = d->align == MD_ALIGN_CENTER ? 1 : d->align == MD_ALIGN_RIGHT ? 2 : 0;
        row.emplace_back();
        p->curText = &row.back();
        p->cur = p->table;
        if (t == MD_BLOCK_TH) p->styleBold++;
      }
      break;
    default: break;
  }
  return 0;
}

int LeaveBlock(MD_BLOCKTYPE t, void*, void* u) {
  auto* p = (Parser*)u;
  switch (t) {
    case MD_BLOCK_QUOTE:
      p->quote--;
      if (!p->quoteLists.empty()) p->quoteLists.pop_back();
      break;
    case MD_BLOCK_UL:
    case MD_BLOCK_OL: p->lists.pop_back(); break;
    case MD_BLOCK_LI:
      if (!p->pendingBullet.empty()) {  // empty item
        p->NewBlock(MdBlock::Para);
      }
      p->cur = nullptr;
      p->curText = nullptr;
      break;
    case MD_BLOCK_TH: p->styleBold--; [[fallthrough]];
    case MD_BLOCK_TD: p->curText = nullptr; break;
    case MD_BLOCK_TABLE: p->table = nullptr; p->cur = nullptr; break;
    case MD_BLOCK_H:
    case MD_BLOCK_P:
    case MD_BLOCK_CODE:
    case MD_BLOCK_HTML:
      if (p->cur && (t == MD_BLOCK_CODE || t == MD_BLOCK_HTML)) {
        while (!p->cur->body.text.empty() && p->cur->body.text.back() == L'\n') p->cur->body.text.pop_back();
      }
      p->cur = nullptr;
      p->curText = nullptr;
      break;
    default: break;
  }
  p->pendingLine = -1;
  return 0;
}

int EnterSpan(MD_SPANTYPE t, void* detail, void* u) {
  auto* p = (Parser*)u;
  switch (t) {
    case MD_SPAN_EM: p->styleItalic++; break;
    case MD_SPAN_STRONG: p->styleBold++; break;
    case MD_SPAN_CODE: p->styleCode++; break;
    case MD_SPAN_DEL: p->styleStrike++; break;
    case MD_SPAN_U: p->styleItalic++; break;
    case MD_SPAN_A: p->hrefs.push_back(Attr(((MD_SPAN_A_DETAIL*)detail)->href)); break;
    case MD_SPAN_IMG:
      p->hrefs.push_back(Attr(((MD_SPAN_IMG_DETAIL*)detail)->src));
      p->styleImg++;
      p->Append(L"🖼 ");
      break;
    case MD_SPAN_WIKILINK: p->hrefs.push_back(Attr(((MD_SPAN_WIKILINK_DETAIL*)detail)->target)); break;
    default: break;
  }
  return 0;
}

int LeaveSpan(MD_SPANTYPE t, void*, void* u) {
  auto* p = (Parser*)u;
  switch (t) {
    case MD_SPAN_EM: p->styleItalic--; break;
    case MD_SPAN_STRONG: p->styleBold--; break;
    case MD_SPAN_CODE: p->styleCode--; break;
    case MD_SPAN_DEL: p->styleStrike--; break;
    case MD_SPAN_U: p->styleItalic--; break;
    case MD_SPAN_A:
    case MD_SPAN_WIKILINK:
      if (!p->hrefs.empty()) p->hrefs.pop_back();
      break;
    case MD_SPAN_IMG:
      if (!p->hrefs.empty()) p->hrefs.pop_back();
      p->styleImg--;
      break;
    default: break;
  }
  return 0;
}

int Text(MD_TEXTTYPE t, const MD_CHAR* text, MD_SIZE size, void* u) {
  auto* p = (Parser*)u;
  if (p->cur && p->cur->srcLine < 0) p->cur->srcLine = p->LineOf(text);
  if (!p->curText) {
    if (p->pendingLine < 0) p->pendingLine = p->LineOf(text);
  }
  switch (t) {
    case MD_TEXT_NULLCHAR: p->Append(L"\xFFFD"); break;
    case MD_TEXT_BR: p->Append(L"\n"); break;
    case MD_TEXT_SOFTBR: p->Append(L" "); break;
    case MD_TEXT_ENTITY: p->Append(Entity(std::string_view(text, size))); break;
    default: p->Append(Widen(std::string_view(text, size))); break;
  }
  if (p->cur && p->cur->srcLine < 0) p->cur->srcLine = p->LineOf(text);
  return 0;
}
}  // namespace

MarkdownView::MarkdownView() = default;
MarkdownView::~MarkdownView() = default;

void MarkdownView::SetDoc(DocPtr preview) {
  doc_ = std::move(preview);
  text_.clear();
  scroll_ = 0;
  Refresh();
  if (doc_ && doc_->previewScrollLine >= 0) ScrollToSourceLine(doc_->previewScrollLine);
}

void MarkdownView::ApplyZoom(int zoom) {
  if (zoom == zoom_) return;
  zoom_ = zoom;
  layoutW_ = 0;
  LayoutBlocks();
  Invalidate();
}

void MarkdownView::Refresh() {
  if (!doc_) return;
  DocPtr src = doc_->source.lock();
  if (!src) return;
  string t = DocText(src.get());
  if (t == text_ && !blocks_.empty()) return;
  text_ = std::move(t);
  doc_->title = L"预览 " + src->title;
  Parse();
  layoutW_ = 0;
  LayoutBlocks();
  Invalidate();
}

void MarkdownView::Parse() {
  blocks_.clear();
  Parser p;
  p.base = text_.data();
  p.size = text_.size();
  p.out = &blocks_;
  p.lineStarts.push_back(0);
  for (size_t i = 0; i < text_.size(); i++)
    if (text_[i] == '\n') p.lineStarts.push_back(i + 1);
  MD_PARSER parser{};
  parser.abi_version = 0;
  parser.flags = MD_DIALECT_GITHUB | MD_FLAG_NOHTMLSPANS;
  parser.enter_block = EnterBlock;
  parser.leave_block = LeaveBlock;
  parser.enter_span = EnterSpan;
  parser.leave_span = LeaveSpan;
  parser.text = Text;
  md_parse(text_.data(), (MD_SIZE)text_.size(), &parser, &p);
  // blocks without text (hr, empty) inherit the previous line
  int last = 0;
  for (auto& b : blocks_) {
    if (b->srcLine < 0) b->srcLine = last;
    last = b->srcLine;
  }
}

// ---------------------------------------------------------------- layout
static ComPtr<IDWriteTextFormat> BodyFormat(float size, DWRITE_FONT_WEIGHT w, bool mono, float spacing = 0) {
  auto f = gfx::MakeFormat(mono ? gfx::MonoFont() : gfx::UiFont(), size, w, DWRITE_FONT_STYLE_NORMAL, true);
  f->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  // proportional to the font's own line gap (CJK UI fonts already include generous leading)
  if (!spacing) spacing = mono ? 1.2f : 1.3f;
  f->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, spacing, 0.8f);
  return f;
}

static void MakeLayout(MdText& t, IDWriteTextFormat* fmt, float width, float codeSize) {
  t.layout.Reset();
  wstring s = t.text.empty() ? L" " : t.text;
  gfx::DW()->CreateTextLayout(s.c_str(), (UINT32)s.size(), fmt, std::max(20.f, width), 100000.f, &t.layout);
  if (!t.layout) return;
  for (auto& r : t.runs) {
    DWRITE_TEXT_RANGE rg{r.start, r.len};
    if (r.style & R_BOLD) t.layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, rg);
    if (r.style & R_ITALIC) t.layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, rg);
    if (r.style & R_STRIKE) t.layout->SetStrikethrough(TRUE, rg);
    if (r.style & R_CODE) {
      t.layout->SetFontFamilyName(gfx::MonoFont().c_str(), rg);
      t.layout->SetFontSize(codeSize, rg);
    }
    if (r.style & R_LINK) t.layout->SetUnderline(TRUE, rg);
  }
  DWRITE_TEXT_METRICS m{};
  t.layout->GetMetrics(&m);
  t.w = m.widthIncludingTrailingWhitespace;
  t.h = m.height;
}

// The UI font's x-height, as a fraction of its size (list bullets centre on it).
static float XHeight() {
  static wstring family;
  static float ratio = 0.5f;
  if (family == gfx::UiFont()) return ratio;
  family = gfx::UiFont();
  ratio = 0.5f;
  ComPtr<IDWriteFontCollection> coll;
  ComPtr<IDWriteFontFamily> fam;
  ComPtr<IDWriteFont> font;
  UINT32 i = 0;
  BOOL exists = FALSE;
  if (SUCCEEDED(gfx::DW()->GetSystemFontCollection(&coll)) && SUCCEEDED(coll->FindFamilyName(family.c_str(), &i, &exists)) &&
      exists && SUCCEEDED(coll->GetFontFamily(i, &fam)) &&
      SUCCEEDED(fam->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font))) {
    DWRITE_FONT_METRICS m{};
    font->GetMetrics(&m);
    if (m.designUnitsPerEm && m.xHeight) ratio = std::clamp((float)m.xHeight / m.designUnitsPerEm, 0.3f, 0.7f);
  }
  return ratio;
}

void MarkdownView::LayoutBlocks() {
  float s = Scale();
  float W0 = W();
  if (W0 < 50) return;
  float pad = 26 * s;
  float contentW = std::min(W0 - pad * 2 - 12, 900.f * s);
  float left = std::max(pad, (W0 - 12 - contentW) / 2);
  layoutW_ = W0;
  float body = 14.5f * s, code = 13.f * s;
  auto fBody = BodyFormat(body, DWRITE_FONT_WEIGHT_NORMAL, false);
  auto fCode = BodyFormat(code, DWRITE_FONT_WEIGHT_NORMAL, true);
  static const float hScale[7] = {1, 2.0f, 1.5f, 1.25f, 1.0f, 0.875f, 0.85f};
  ComPtr<IDWriteTextFormat> fH[7];
  for (int i = 1; i <= 6; i++) fH[i] = BodyFormat(body * hScale[i], DWRITE_FONT_WEIGHT_SEMI_BOLD, false, 1.08f);
  float y = pad * 0.6f;
  MdBlock* prev = nullptr;
  for (auto& bp : blocks_) {
    MdBlock& b = *bp;
    float indent = b.indent * 26.f * s + b.quote * 18.f * s;
    b.x = left + indent;
    b.w = contentW - indent;
    float gap = 16 * s;
    if (prev) {
      bool listy = !b.bullet.empty() || (b.indent > 0 && prev->indent > 0);
      if (listy && prev->indent > 0 && b.type == MdBlock::Para) gap = 4 * s;
      if (b.type == MdBlock::Heading) gap = (b.level <= 2 ? 26 : 20) * s;
    } else gap = 0;
    b.marginTop = gap;
    y += gap;
    b.y = y;
    switch (b.type) {
      case MdBlock::Heading: {
        MakeLayout(b.body, fH[std::clamp(b.level, 1, 6)].Get(), b.w, code * hScale[std::clamp(b.level, 1, 6)]);
        b.h = b.body.h + (b.level <= 2 ? 10 * s : 0);
        break;
      }
      case MdBlock::Code:
      case MdBlock::Html: {
        // no wrapping inside code: horizontal overflow is clipped
        MakeLayout(b.body, fCode.Get(), b.w - 32 * s, code);
        if (b.body.layout) b.body.layout->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
        DWRITE_TEXT_METRICS m{};
        if (b.body.layout) b.body.layout->GetMetrics(&m), b.body.h = m.height;
        b.h = b.body.h + 32 * s;
        break;
      }
      case MdBlock::Hr: b.h = 2 * s; break;
      case MdBlock::Table: {
        size_t cols = b.align.size();
        for (auto& r : b.cells) cols = std::max(cols, r.size());
        b.colW.assign(cols, 0);
        float cellPad = 13 * s * 2;
        // natural widths
        for (auto& r : b.cells)
          for (size_t c = 0; c < r.size(); c++) {
            MakeLayout(r[c], fBody.Get(), 100000.f, code);
            b.colW[c] = std::max(b.colW[c], r[c].w + cellPad);
          }
        float total = 0;
        for (float w : b.colW) total += w;
        if (total > b.w && total > 0)
          for (auto& w : b.colW) w = std::max(60 * s, w * b.w / total);
        b.rowH.assign(b.cells.size(), 0);
        for (size_t ri = 0; ri < b.cells.size(); ri++) {
          auto& r = b.cells[ri];
          for (size_t c = 0; c < r.size(); c++) {
            MakeLayout(r[c], fBody.Get(), b.colW[c] - cellPad, code);
            if (r[c].layout && c < b.align.size())
              r[c].layout->SetTextAlignment(b.align[c] == 1   ? DWRITE_TEXT_ALIGNMENT_CENTER
                                            : b.align[c] == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                                              : DWRITE_TEXT_ALIGNMENT_LEADING);
            b.rowH[ri] = std::max(b.rowH[ri], r[c].h + 12 * s);
          }
        }
        b.h = 0;
        for (float h : b.rowH) b.h += h;
        break;
      }
      default: {
        MakeLayout(b.body, fBody.Get(), b.w - (b.task ? 22 * s : 0), code);
        b.h = b.body.h;
        break;
      }
    }
    if (!b.bullet.empty() && b.type != MdBlock::Table && b.type != MdBlock::Hr) {
      // the marker sits on the item's first line: centred on its x-height (a bullet), or on its baseline (a number)
      bool isCode = b.type == MdBlock::Code || b.type == MdBlock::Html;
      float top = isCode ? 16 * s : 0;
      float fs = b.type == MdBlock::Heading ? body * hScale[std::clamp(b.level, 1, 6)] : isCode ? code : body;
      float base = top + fs * 0.8f;
      if (b.body.layout) {
        UINT32 n = 0;
        b.body.layout->GetLineMetrics(nullptr, 0, &n);
        std::vector<DWRITE_LINE_METRICS> lm(std::max(1u, n));
        if (n && SUCCEEDED(b.body.layout->GetLineMetrics(lm.data(), n, &n))) base = top + lm[0].baseline;
      }
      b.markFs = fs;
      b.markBase = base;
      b.markCy = base - XHeight() * fs / 2;
      b.num.layout.Reset();
      if (iswdigit(b.bullet[0])) {
        b.num.text = b.bullet;
        MakeLayout(b.num, fBody.Get(), 60 * s, code);
        if (b.num.layout) {
          b.num.layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
          b.num.layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
          UINT32 n = 0;
          DWRITE_LINE_METRICS lm{};
          b.num.layout->GetLineMetrics(&lm, 1, &n);
          b.numBase = lm.baseline;
        }
      }
    }
    y += b.h;
    prev = &b;
  }
  contentH_ = y + pad * 2;
  double maxS = std::max(0.0, (double)contentH_ - H());
  scroll_ = std::clamp(scroll_, 0.0, maxS);
}

void MarkdownView::Resized() {
  if (std::abs(W() - layoutW_) > 0.5f) LayoutBlocks();
  Invalidate();
}

// ---------------------------------------------------------------- painting
static void DrawText(Canvas& c, MdText& t, float x, float y, D2D1_COLOR_F fg, D2D1_COLOR_F link, D2D1_COLOR_F codeBg) {
  if (!t.layout) return;
  ComPtr<ID2D1SolidColorBrush> lb;
  for (auto& r : t.runs) {
    if (r.style & R_CODE) {  // inline code background
      UINT32 n = 0;
      t.layout->HitTestTextRange(r.start, r.len, x, y, nullptr, 0, &n);
      std::vector<DWRITE_HIT_TEST_METRICS> hm(n);
      if (n) t.layout->HitTestTextRange(r.start, r.len, x, y, hm.data(), n, &n);
      for (auto& m : hm) c.FillRound(m.left - 2, m.top + 1, m.width + 4, m.height - 2, 3, codeBg);
    }
    if (r.style & R_LINK) {
      if (!lb) c.rt->CreateSolidColorBrush(link, &lb);
      t.layout->SetDrawingEffect(lb.Get(), {r.start, r.len});
    }
  }
  c.rt->DrawTextLayout({x, y}, t.layout.Get(), c.B(fg), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
  if (lb)
    for (auto& r : t.runs)
      if (r.style & R_LINK) t.layout->SetDrawingEffect(nullptr, {r.start, r.len});
}

void MarkdownView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  D2D1_COLOR_F bg = Hex(t.edBg), fg = Hex(t.edFg);
  c.Fill(0, 0, W(), H(), bg);
  if (std::abs(W() - layoutW_) > 0.5f) LayoutBlocks();
  float s = Scale();
  float off = -(float)scroll_;
  D2D1_COLOR_F muted = Alpha(fg, 0.7f);
  for (auto& bp : blocks_) {
    MdBlock& b = *bp;
    float y = b.y + off;
    if (y > H()) break;
    if (y + b.h < -40 * s) continue;
    // blockquote bars
    // (each bar stays where its quote starts: a list inside the quote indents the text, not the bar)
    float base = b.x - (b.indent * 26.f + b.quote * 18.f) * s;
    for (int q = 0; q < b.quote; q++) {
      int lists = q < (int)b.quoteLists.size() ? b.quoteLists[q] : 0;
      float qx = base + (lists * 26.f + q * 18.f) * s;
      c.Fill(qx, y - b.marginTop, 4 * s, b.h + b.marginTop, t.quoteBar);
    }
    D2D1_COLOR_F textCol = b.quote ? muted : fg;
    // list marker
    if (!b.bullet.empty() && b.type != MdBlock::Table && b.type != MdBlock::Hr) {
      float fs = b.markFs;
      if (b.task) {
        float bs = 13 * s, by = y + b.markBase - 0.35f * fs - bs / 2;  // (centred on the line's capitals / CJK)
        float tx = b.x;
        c.StrokeRound(tx + 0.5f, by + 0.5f, bs, bs, 3, Alpha(fg, 0.6f));
        if (b.checked) {
          c.FillRound(tx, by, bs + 1, bs + 1, 3, t.accent);
          c.Icon(ic::Check, tx + bs / 2 + 0.5f, by + bs / 2 + 0.5f, Hex(0xFFFFFF), gfx::Role::IconSmall);
        }
      } else if (b.num.layout) {  // ordered: the number right-aligned before the text, on the first line's baseline
        c.rt->DrawTextLayout({b.x - 6 * s - 60 * s, y + b.markBase - b.numBase}, b.num.layout.Get(), c.B(textCol));
      } else {  // like browsers: a filled disc, a hollow circle (level 2), a filled square (level 3+)
        float bodyFs = 14.5f * s;
        float cx = b.x - 13 * s, cy = y + b.markCy;
        float r = 0.17f * bodyFs;
        if (b.bullet == L"◦") {
          float sw = std::max(1.f, 0.075f * bodyFs);
          c.rt->DrawEllipse(D2D1::Ellipse({cx, cy}, r - sw / 2, r - sw / 2), c.B(textCol), sw);
        } else if (b.bullet == L"▪") {
          float h = r * 0.9f;
          c.rt->FillRectangle({cx - h, cy - h, cx + h, cy + h}, c.B(textCol));
        } else c.rt->FillEllipse(D2D1::Ellipse({cx, cy}, r, r), c.B(textCol));
      }
    }
    switch (b.type) {
      case MdBlock::Heading:
        DrawText(c, b.body, b.x, y, fg, t.link, t.codeBg);
        if (b.level <= 2) c.Fill(b.x, y + b.h - 2 * s, b.w, 1, Alpha(fg, 0.18f));
        break;
      case MdBlock::Code:
      case MdBlock::Html:
        c.FillRound(b.x, y, b.w, b.h, 4 * s, t.codeBg);
        c.PushClip(b.x, y, b.w, b.h);
        DrawText(c, b.body, b.x + 16 * s, y + 16 * s, b.type == MdBlock::Html ? muted : fg, t.link, t.codeBg);
        c.PopClip();
        break;
      case MdBlock::Hr: c.Fill(b.x, y, b.w, 2 * s, Alpha(fg, 0.2f)); break;
      case MdBlock::Table: {
        float ry = y;
        float tw = 0;
        for (float w : b.colW) tw += w;
        for (size_t ri = 0; ri < b.cells.size(); ri++) {
          float rx = b.x;
          if ((int)ri < b.headRows) c.Fill(rx, ry, tw, b.rowH[ri], Alpha(fg, 0.06f));
          else if ((ri - b.headRows) % 2 == 1) c.Fill(rx, ry, tw, b.rowH[ri], Alpha(fg, 0.03f));
          for (size_t ci = 0; ci < b.colW.size(); ci++) {
            c.Stroke(rx + 0.5f, ry + 0.5f, b.colW[ci], b.rowH[ri], Alpha(fg, 0.2f));
            if (ci < b.cells[ri].size()) DrawText(c, b.cells[ri][ci], rx + 13 * s, ry + 6 * s, fg, t.link, t.codeBg);
            rx += b.colW[ci];
          }
          ry += b.rowH[ri];
        }
        break;
      }
      default:
        DrawText(c, b.body, b.x + (b.task ? 22 * s : 0), y, textCol, t.link, t.codeBg);
        break;
    }
  }
  if (blocks_.empty()) {
    c.Text(doc_ && doc_->source.expired() ? L"源文档已关闭" : L"(空文档)", 30, 20, W() - 60, 24, muted, gfx::Fmt(gfx::Role::UI));
  }
  vbar_.total = contentH_;
  vbar_.page = H();
  vbar_.pos = scroll_;
  vbar_.w = 12;
  vbar_.SetTrack(W() - 12, 0, H());
  vbar_.Paint(c);
}

// ---------------------------------------------------------------- interaction
void MarkdownView::ScrollToSourceLine(int line) {
  if (blocks_.empty()) return;
  if (doc_) doc_->previewScrollLine = line;
  // interpolate between the blocks surrounding the line
  MdBlock* a = nullptr;
  MdBlock* b = nullptr;
  for (auto& bp : blocks_) {
    if (bp->srcLine <= line) a = bp.get();
    else {
      b = bp.get();
      break;
    }
  }
  double target = 0;
  if (!a) target = 0;
  else if (!b || b->srcLine == a->srcLine) target = a->y - a->marginTop;
  else {
    double f = (double)(line - a->srcLine) / (b->srcLine - a->srcLine);
    target = (a->y - a->marginTop) + f * ((b->y - b->marginTop) - (a->y - a->marginTop));
  }
  if (line == 0) target = 0;
  scroll_ = std::clamp(target, 0.0, std::max(0.0, (double)contentH_ - H()));
  Invalidate();
}

void MarkdownView::Wheel(float n, bool, unsigned mods) {
  if (mods & MOD_CTRL_) {
    g_wb->ApplyZoom(n > 0 ? 1 : -1);
    return;
  }
  scroll_ = std::clamp(scroll_ - n * 60.0 * Scale(), 0.0, std::max(0.0, (double)contentH_ - H()));
  Invalidate();
}

static bool LinkInText(MdText& t, float x, float y, float px, float py, wstring& href) {
  if (!t.layout || px < x || py < y || py > y + t.h) return false;
  BOOL trailing, inside;
  DWRITE_HIT_TEST_METRICS m{};
  t.layout->HitTestPoint(px - x, py - y, &trailing, &inside, &m);
  if (!inside) return false;
  for (auto& r : t.runs)
    if ((r.style & R_LINK) && m.textPosition >= r.start && m.textPosition < r.start + r.len) {
      href = r.href;
      return true;
    }
  return false;
}

wstring MarkdownView::LinkAt(float px, float py) {
  float s = Scale();
  float yy = py + (float)scroll_;
  for (auto& bp : blocks_) {
    MdBlock& b = *bp;
    if (yy < b.y || yy > b.y + b.h) continue;
    wstring href;
    if (b.type == MdBlock::Table) {
      float ry = b.y;
      for (size_t ri = 0; ri < b.cells.size(); ri++) {
        float rx = b.x;
        for (size_t ci = 0; ci < b.colW.size() && ci < b.cells[ri].size(); ci++) {
          if (LinkInText(b.cells[ri][ci], rx + 13 * s, ry + 6 * s, px, yy, href)) return href;
          rx += b.colW[ci];
        }
        ry += b.rowH[ri];
      }
      return {};
    }
    float x = b.x + (b.type == MdBlock::Code ? 16 * s : 0) + (b.task ? 22 * s : 0);
    float y = b.y + (b.type == MdBlock::Code ? 16 * s : 0);
    if (LinkInText(b.body, x, y, px, yy, href)) return href;
    return {};
  }
  return {};
}

HCURSOR MarkdownView::CursorAt(float x, float y) {
  return LoadCursor(nullptr, !LinkAt(x, y).empty() ? IDC_HAND : IDC_ARROW);
}

void MarkdownView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = vbar_.pos;
      Invalidate();
    }
    return;
  }
  wstring l = LinkAt(x, y);
  if (l != hoverLink_) {
    hoverLink_ = l;
    if (!l.empty()) g_wb->Notify(l);
  }
}

void MarkdownView::MouseDown(float x, float y, int b, unsigned, bool) {
  Focus();
  if (vbar_.Down(x, y)) {
    scroll_ = vbar_.pos;
    Capture(true);
    Invalidate();
    return;
  }
  if (b != 0) return;
  wstring href = LinkAt(x, y);
  if (href.empty()) return;
  if (href[0] == L'#') return;
  wstring l = Lower(href);
  if (IStarts(l, L"http://") || IStarts(l, L"https://") || IStarts(l, L"mailto:")) {
    OpenUrl(href);
    return;
  }
  // relative file link
  DocPtr src = doc_ ? doc_->source.lock() : nullptr;
  if (!src || src->path.empty()) return;
  wstring rel = href.substr(0, href.find(L'#'));
  std::replace(rel.begin(), rel.end(), L'/', L'\\');
  // percent-decoding of spaces is the common case
  for (size_t i; (i = rel.find(L"%20")) != wstring::npos;) rel.replace(i, 3, L" ");
  wstring path = FullPath(PathJoin(PathParent(src->path), rel));
  if (IsFile(path)) g_wb->OpenFile(path);
  else g_wb->Notify(L"找不到文件: " + path, 1);
}

void MarkdownView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  Capture(false);
}

bool MarkdownView::KeyDown(UINT vk, unsigned mods) {
  double page = H() * 0.9, maxS = std::max(0.0, (double)contentH_ - H());
  switch (vk) {
    case VK_UP: scroll_ -= 40 * Scale(); break;
    case VK_DOWN: scroll_ += 40 * Scale(); break;
    case VK_PRIOR: scroll_ -= page; break;
    case VK_NEXT:
    case VK_SPACE: scroll_ += (mods & MOD_SHIFT_) ? -page : page; break;
    case VK_HOME: scroll_ = 0; break;
    case VK_END: scroll_ = maxS; break;
    default: return false;
  }
  scroll_ = std::clamp(scroll_, 0.0, maxS);
  Invalidate();
  return true;
}
