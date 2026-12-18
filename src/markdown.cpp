#include "markdown.h"

#include <md4c.h>

#include "chrome.h"
#include "editor.h"
#include "mermaid.h"
#include "explorer.h"
#include "languages.h"
#include "lexstyle.h"
#include "mdimage.h"
#include "textio.h"
#include "workbench.h"

enum : uint8_t { R_BOLD = 1, R_ITALIC = 2, R_CODE = 4, R_LINK = 8, R_STRIKE = 16 };
enum { TIMER_AUTOSCROLL = 1, TIMER_COPIED = 2, TIMER_IMAGES = 3 };

struct MdRun {
  uint32_t start = 0, len = 0;
  uint8_t style = 0;
  wstring href;
};

// An image in a text, laid out as an inline object at its U+FFFC character.
struct MdImg {
  uint32_t pos = 0;
  wstring src, alt;
  wstring path;                // the local file ("" for remote images and unresolvable sources)
  float attrW = 0, attrH = 0;  // <img width / height> (CSS px)
  enum Kind : uint8_t { Ready, Loading, Missing, Error, Remote } kind = Loading;
  int natW = 0, natH = 0;  // natural size the layout used
  float w = 0, h = 0;      // laid out (DIPs)
  wstring label;           // placeholder text
};

// Per hard line of a text: its narrow and wide (CJK) characters, for height estimates.
struct MdLineChars {
  uint32_t narrow = 0, wide = 0;
};

struct MdText {
  wstring text;
  std::vector<MdRun> runs;
  std::vector<MdImg> imgs;
  std::vector<MdLineChars> lines;  // (made with the text)
  ComPtr<IDWriteTextLayout> layout;
  float w = 0, h = 0;
  int unit = -1;  // index in the view's selection units
  // measured placement, relative to the block's x / y: the layout's origin, the band it answers for (top: rows after
  // the first of a table) and the column (table cells; else unbounded)
  float ox = 0, oy = 0, top = 0, bot = 0, left = -1e30f, right = 1e30f;
};

struct SynRun {
  uint32_t a, b;  // UTF-16 offsets
  uint8_t style;
};
struct CodeSyn {
  std::vector<SynRun> runs;
};

struct MdBlock {
  enum Type { Para, Heading, Code, Html, Hr, Table } type = Para;
  int level = 0;   // heading level
  int quote = 0;   // blockquote depth
  int indent = 0;  // list depth
  wstring bullet;  // list marker, "" if none: "•" / "◦" / "▪" (list depth 1 / 2 / 3+), or an ordered item's "N." / "N)"
  bool task = false, checked = false;
  int srcLine = 0;
  int index = 0;  // in the view's blocks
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
  // code: the info string's first word ("cpp", "mermaid", ...) and the language it names (nullptr: plain)
  wstring lang;
  const Lang* synLang = nullptr;
  std::shared_ptr<const CodeSyn> syn;  // lexed when first drawn
  uint64_t synStamp = 0;               // palette / brushes the layout's colours were set with (0: none yet)
  // headings: the GitHub-style anchor
  wstring slug;
  bool center = false;  // an HTML block with align="center"
  // layout
  double y = 0;  // (a large document is millions of DIPs tall)
  float h = 0, x = 0, w = 0, marginTop = 0;
  uint32_t measGen = 0, estGen = 0;  // the layout generation h was measured / estimated at (0: none)
  bool live = false;                 // holds DirectWrite layouts
  bool mermaid = false;              // a ```mermaid fence (mmd is made on the UI thread)
  uint64_t hash = 0;                 // of the content (a refresh keeps the blocks whose content is unchanged)
  std::unique_ptr<mermaid::Block> mmd;  // a ```mermaid fence: drawn as a diagram
};

// A parse result (made on any thread).
struct MdParsed {
  std::vector<std::unique_ptr<MdBlock>> blocks;
  size_t chars = 0;  // UTF-16 units of all texts
  int lines = 0;     // source lines parsed
};

// ---------------------------------------------------------------- helpers
namespace {
// %XX escapes decoded (as UTF-8)
wstring PercentDecode(const wstring& s) {
  if (s.find(L'%') == wstring::npos) return s;
  string u = Narrow(s), o;
  auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
  for (size_t i = 0; i < u.size(); i++) {
    if (u[i] == '%' && i + 2 < u.size() && hex(u[i + 1]) >= 0 && hex(u[i + 2]) >= 0) {
      o += (char)(hex(u[i + 1]) * 16 + hex(u[i + 2]));
      i += 2;
    } else o += u[i];
  }
  return Widen(o);
}

// GitHub's heading anchors: lower case, spaces to '-', punctuation dropped (letters and digits of any script stay)
wstring Slug(const wstring& text) {
  wstring s;
  for (wchar_t ch : Trim(text)) {
    if (ch == L' ') {
      s += L'-';
      continue;
    }
    if (ch == L'-' || ch == L'_') {
      s += ch;
      continue;
    }
    if (ch < 0x80) {
      if (iswalnum(ch)) s += (wchar_t)towlower(ch);
      continue;
    }
    if (ch >= 0xD800 && ch <= 0xDFFF) continue;  // (emoji and other astral characters)
    WORD t = 0;
    if (GetStringTypeW(CT_CTYPE1, &ch, 1, &t) && (t & (C1_ALPHA | C1_DIGIT))) s += (wchar_t)towlower(ch);
  }
  return s;
}

bool IsRemoteSrc(const wstring& s) {
  return IStarts(s, L"http://") || IStarts(s, L"https://") || IStarts(s, L"//") || IStarts(s, L"data:");
}

// A link or image target as a local path: relative to dir, "/x" to the workspace root (or dir's drive).
// The #fragment and ?query are cut off (frag receives the fragment). root: the workspace folder (any thread).
wstring LocalTarget(const wstring& target, const wstring& dir, const wstring& wsRoot, wstring* frag = nullptr) {
  wstring h = Trim(target);
  size_t hash = h.find(L'#');
  if (frag) *frag = hash == wstring::npos ? L"" : h.substr(hash + 1);
  h = h.substr(0, hash);
  size_t q = h.find(L'?');
  if (q != wstring::npos) h = h.substr(0, q);
  if (h.size() >= 2 && h.front() == L'<' && h.back() == L'>') h = h.substr(1, h.size() - 2);
  if (IStarts(h, L"file:///")) h = h.substr(8);
  else if (IStarts(h, L"file://")) h = L"//" + h.substr(7);
  h = PercentDecode(h);
  std::replace(h.begin(), h.end(), L'/', L'\\');
  if (h.empty()) return {};
  if ((h.size() > 1 && h[1] == L':') || IStarts(h, L"\\\\")) return FullPath(h);
  if (h[0] == L'\\') {
    wstring root = !wsRoot.empty() && PathUnder(dir, wsRoot) ? wsRoot : dir.substr(0, std::min<size_t>(2, dir.size()));
    if (root.empty()) return {};
    return FullPath(root + h);
  }
  if (dir.empty()) return {};
  return FullPath(PathJoin(dir, h));
}
}  // namespace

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
  wstring dir;   // folder of the document (relative images), "" when unsaved
  wstring root;  // the workspace folder
  int skip = 0;  // inside <script> / <style> (HTML)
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
  MdText* imgText = nullptr;  // the image being read (its alt text)
  size_t imgIndex = 0;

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
  // An image: a U+FFFC in the text (a remote image outside a link links to its URL)
  void AddImage(const wstring& src, const wstring& alt, float w = 0, float h = 0) {
    Append(L"");
    MdImg im;
    im.src = Trim(src);
    im.alt = alt;
    im.attrW = w, im.attrH = h;
    if (IsRemoteSrc(im.src)) im.kind = MdImg::Remote;
    else im.path = LocalTarget(im.src, dir, root);
    im.pos = (uint32_t)curText->text.size();
    bool link = im.kind == MdImg::Remote && hrefs.empty() && !IStarts(im.src, L"data:");
    if (link) hrefs.push_back(IStarts(im.src, L"//") ? L"https:" + im.src : im.src);
    Append(L"\xFFFC");
    if (link) hrefs.pop_back();
    curText->imgs.push_back(std::move(im));
  }
  void HtmlFragment(const wstring& raw, bool inlineMode);
  void FinishHtmlBlock();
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

wstring DecodeEntities(const wstring& s) {
  if (s.find(L'&') == wstring::npos) return s;
  wstring o;
  for (size_t i = 0; i < s.size(); i++) {
    size_t e = s[i] == L'&' ? s.find(L';', i) : wstring::npos;
    if (e != wstring::npos && e - i <= 10 && e > i + 1) {
      o += Entity(Narrow(s.substr(i, e - i + 1)));
      i = e;
    } else o += s[i];
  }
  return o;
}

// The HTML tags the preview understands (others are shown as text: "Vec<String>" in prose is not a tag).
bool KnownTag(const wstring& n) {
  static const wchar_t* tags[] = {
      L"a",      L"abbr",  L"b",       L"big",     L"blockquote", L"br",   L"center", L"cite",   L"code",  L"dd",
      L"del",    L"details", L"dfn",   L"div",     L"dl",         L"dt",   L"em",     L"font",   L"h1",    L"h2",
      L"h3",     L"h4",    L"h5",      L"h6",      L"hr",         L"i",    L"img",    L"ins",    L"kbd",   L"li",
      L"mark",   L"ol",    L"p",       L"picture", L"pre",        L"q",    L"s",      L"samp",   L"section", L"small",
      L"source", L"span",  L"strike",  L"strong",  L"sub",        L"summary", L"sup", L"table",  L"tbody", L"td",
      L"tfoot",  L"th",    L"thead",   L"time",    L"tr",         L"tt",   L"u",      L"ul",     L"var",   L"script",
      L"style",  L"article", L"header", L"footer", L"nav",        L"main", L"figure", L"figcaption", L"caption", L"video"};
  for (auto t : tags)
    if (n == t) return true;
  return false;
}

// Raw HTML (a block, or one inline tag) into the current text: tags give breaks, styles, links and images;
// comments, scripts and styles are dropped; whitespace collapses as in HTML.
void Parser::HtmlFragment(const wstring& raw, bool inlineMode) {
  if (!inlineMode) skip = 0;
  bool space = false;
  auto lastChar = [&]() -> wchar_t { return curText && !curText->text.empty() ? curText->text.back() : L'\n'; };
  auto brk = [&] {
    if (!curText || curText->text.empty()) return;
    while (!curText->text.empty() && curText->text.back() == L' ' && curText->runs.empty()) curText->text.pop_back();
    if (lastChar() != L'\n') Append(L"\n");
    space = false;
  };
  auto emit = [&](const wstring& s) {
    if (skip || s.empty()) return;
    if (space && lastChar() != L'\n' && lastChar() != L' ' && lastChar() != L'\t') Append(L" ");
    space = false;
    Append(s);
  };
  size_t i = 0, n = raw.size();
  while (i < n) {
    wchar_t ch = raw[i];
    if (ch == L'<') {
      if (raw.compare(i, 4, L"<!--") == 0) {
        size_t e = raw.find(L"-->", i + 4);
        i = e == wstring::npos ? n : e + 3;
        continue;
      }
      size_t j = i + 1;
      bool close = j < n && raw[j] == L'/';
      if (close) j++;
      if (j < n && iswalpha(raw[j])) {
        size_t ns = j;
        while (j < n && (iswalnum(raw[j]) || raw[j] == L'-')) j++;
        wstring name = Lower(raw.substr(ns, j - ns));
        std::vector<std::pair<wstring, wstring>> attrs;
        while (j < n && raw[j] != L'>') {
          if (iswspace(raw[j]) || raw[j] == L'/') {
            j++;
            continue;
          }
          size_t as = j;
          while (j < n && !iswspace(raw[j]) && raw[j] != L'=' && raw[j] != L'>' && raw[j] != L'/') j++;
          wstring an = Lower(raw.substr(as, j - as)), av;
          size_t k = j;
          while (k < n && iswspace(raw[k])) k++;
          if (k < n && raw[k] == L'=') {
            j = k + 1;
            while (j < n && iswspace(raw[j])) j++;
            if (j < n && (raw[j] == L'"' || raw[j] == L'\'')) {
              wchar_t q = raw[j++];
              size_t vs = j;
              while (j < n && raw[j] != q) j++;
              av = raw.substr(vs, j - vs);
              if (j < n) j++;
            } else {
              size_t vs = j;
              while (j < n && !iswspace(raw[j]) && raw[j] != L'>') j++;
              av = raw.substr(vs, j - vs);
            }
          }
          if (an.empty()) j++;
          else attrs.push_back({an, DecodeEntities(av)});
        }
        size_t end = j < n ? j + 1 : n;
        if (!KnownTag(name)) {  // not a tag we know: text
          emit(raw.substr(i, end - i));
          i = end;
          continue;
        }
        i = end;
        auto attr = [&](const wchar_t* a) -> wstring {
          for (auto& [k, v] : attrs)
            if (k == a) return v;
          return {};
        };
        auto counter = [&](int& c) { c = close ? std::max(0, c - 1) : c + 1; };
        if (name == L"script" || name == L"style") {
          skip = close ? std::max(0, skip - 1) : skip + 1;
          continue;
        }
        if (skip) continue;
        if (name == L"br") {
          if (curText && !curText->text.empty()) Append(L"\n");
          space = false;
        } else if (name == L"img") {
          float w = (float)_wtof(attr(L"width").c_str()), h = (float)_wtof(attr(L"height").c_str());
          if (attr(L"width").find(L'%') != wstring::npos) w = 0;
          if (attr(L"height").find(L'%') != wstring::npos) h = 0;
          if (space && lastChar() != L'\n' && lastChar() != L' ') Append(L" ");
          space = false;
          AddImage(attr(L"src"), attr(L"alt"), w, h);
        } else if (name == L"a") {
          if (!close) hrefs.push_back(attr(L"href"));
          else if (!hrefs.empty()) hrefs.pop_back();
        } else if (name == L"b" || name == L"strong") counter(styleBold);
        else if (name == L"i" || name == L"em" || name == L"cite" || name == L"var" || name == L"dfn") counter(styleItalic);
        else if (name == L"code" || name == L"kbd" || name == L"tt" || name == L"samp") counter(styleCode);
        else if (name == L"s" || name == L"del" || name == L"strike") counter(styleStrike);
        else if (inlineMode) continue;  // (block tags inside a paragraph change nothing)
        else if (name.size() == 2 && name[0] == L'h' && name[1] >= L'1' && name[1] <= L'6') {
          brk();
          counter(styleBold);
        } else if (name == L"summary") {
          brk();
          counter(styleBold);
          if (!close) Append(L"▸ ");
        } else if (name == L"li") {
          brk();
          if (!close) Append(L"• ");
        } else if (name == L"td" || name == L"th") {
          if (close) Append(L"\t");
          if (name == L"th") counter(styleBold);
        } else {
          if (!close && (IEq(attr(L"align"), L"center") || name == L"center") && (!curText || curText->text.empty()))
            if (cur) cur->center = true;
          if (name != L"span" && name != L"picture" && name != L"source" && name != L"font" && name != L"small" &&
              name != L"big" && name != L"sup" && name != L"sub" && name != L"mark" && name != L"u" && name != L"ins" &&
              name != L"abbr" && name != L"q" && name != L"time")
            brk();
        }
        continue;
      }
    }
    if (skip) {
      i++;
      continue;
    }
    if (ch == L'&') {
      size_t e = raw.find(L';', i);
      if (e != wstring::npos && e - i <= 10 && e > i + 1) {
        emit(Entity(Narrow(raw.substr(i, e - i + 1))));
        i = e + 1;
        continue;
      }
    }
    if (iswspace(ch) && !inlineMode) {
      space = true;
      i++;
      continue;
    }
    size_t s0 = i++;
    while (i < n && raw[i] != L'<' && raw[i] != L'&' && (inlineMode || !iswspace(raw[i]))) i++;
    emit(raw.substr(s0, i - s0));
  }
}

// An HTML block becomes a paragraph of its text and images; dropped when nothing visible remains.
void Parser::FinishHtmlBlock() {
  MdBlock* b = cur;
  if (!b) return;
  wstring raw = std::move(b->body.text);
  b->body = MdText{};
  b->type = MdBlock::Para;
  curText = &b->body;
  int sb = styleBold, si = styleItalic, sc = styleCode, ss = styleStrike;
  size_t links = hrefs.size();
  HtmlFragment(raw, false);
  styleBold = sb, styleItalic = si, styleCode = sc, styleStrike = ss;
  hrefs.resize(links);
  wstring& t = b->body.text;
  while (!t.empty() && (t.back() == L'\n' || t.back() == L' ' || t.back() == L'\t')) t.pop_back();
  for (auto& r : b->body.runs) r.len = (uint32_t)std::min<size_t>(r.len, t.size() > r.start ? t.size() - r.start : 0);
  bool visible = !b->body.imgs.empty() || std::any_of(t.begin(), t.end(), [](wchar_t c) { return !iswspace(c); });
  if (!visible && !out->empty() && out->back().get() == b) out->pop_back();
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
    case MD_BLOCK_CODE: {
      p->cur = p->NewBlock(MdBlock::Code);
      p->curText = &p->cur->body;
      auto* d = (MD_BLOCK_CODE_DETAIL*)detail;
      if (d && d->lang.size) p->cur->lang = Attr(d->lang);
      if (d && d->lang.text && mermaid::IsMermaidInfo(std::string_view(d->lang.text, d->lang.size))) p->cur->mermaid = true;
      break;
    }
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
      if (p->cur && t == MD_BLOCK_HTML) p->FinishHtmlBlock();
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
      if (p->styleImg++ == 0) {  // (an image in an image's alt text is just alt text)
        p->AddImage(Attr(((MD_SPAN_IMG_DETAIL*)detail)->src), L"");
        p->imgText = p->curText;
        p->imgIndex = p->curText->imgs.size() - 1;
      }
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
      if (--p->styleImg == 0) p->imgText = nullptr;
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
  if (p->styleImg && p->imgText && p->imgIndex < p->imgText->imgs.size()) {  // an image's alt text
    wstring& alt = p->imgText->imgs[p->imgIndex].alt;
    alt += t == MD_TEXT_ENTITY ? Entity(std::string_view(text, size)) : t == MD_TEXT_BR || t == MD_TEXT_SOFTBR ? L" " : Widen(std::string_view(text, size));
    return 0;
  }
  switch (t) {
    case MD_TEXT_NULLCHAR: p->Append(L"\xFFFD"); break;
    case MD_TEXT_BR: p->Append(L"\n"); break;
    case MD_TEXT_SOFTBR: p->Append(L" "); break;
    case MD_TEXT_ENTITY: p->Append(Entity(std::string_view(text, size))); break;
    case MD_TEXT_HTML:
      if (p->cur && p->cur->type == MdBlock::Html) p->Append(Widen(std::string_view(text, size)));  // (converted at the end)
      else p->HtmlFragment(Widen(std::string_view(text, size)), true);
      break;
    default: p->Append(Widen(std::string_view(text, size))); break;
  }
  if (p->cur && p->cur->srcLine < 0) p->cur->srcLine = p->LineOf(text);
  return 0;
}

// The language a fenced block's info string names (nullptr: none / plain text).
const Lang* CodeLang(const wstring& info) {
  wstring l = Lower(Trim(info));
  while (!l.empty() && (l[0] == L'{' || l[0] == L'.')) l.erase(0, 1);
  while (!l.empty() && (l.back() == L'}' || l.back() == L',')) l.pop_back();
  if (l.empty() || l == L"text" || l == L"txt" || l == L"plain" || l == L"plaintext" || l == L"mermaid") return nullptr;
  static const std::pair<const wchar_t*, const wchar_t*> alias[] = {
      {L"c#", L"csharp"},        {L"cs", L"csharp"},        {L"js", L"javascript"},  {L"jsx", L"javascript"},
      {L"node", L"javascript"},  {L"ts", L"typescript"},    {L"tsx", L"typescript"}, {L"sh", L"shellscript"},
      {L"bash", L"shellscript"}, {L"zsh", L"shellscript"},  {L"shell", L"shellscript"}, {L"console", L"shellscript"},
      {L"shellsession", L"shellscript"}, {L"ps1", L"powershell"}, {L"ps", L"powershell"}, {L"pwsh", L"powershell"},
      {L"yml", L"yaml"},         {L"py", L"python"},        {L"python3", L"python"}, {L"py3", L"python"},
      {L"rs", L"rust"},          {L"golang", L"go"},        {L"c++", L"cpp"},        {L"cxx", L"cpp"},
      {L"hpp", L"cpp"},          {L"objc", L"cpp"},         {L"objective-c", L"cpp"}, {L"jsonc", L"json"},
      {L"json5", L"json"},       {L"cmd", L"bat"},          {L"batch", L"bat"},      {L"dos", L"bat"},
      {L"patch", L"diff"},       {L"md", L"markdown"},      {L"svg", L"xml"},        {L"xaml", L"xml"},
      {L"vue", L"html"},         {L"htm", L"html"},         {L"kt", L"kotlin"},      {L"rb", L"ruby"},
      {L"make", L"makefile"},    {L"mk", L"makefile"},      {L"docker", L"shellscript"}, {L"dockerfile", L"shellscript"},
      {L"cfg", L"ini"},          {L"conf", L"ini"},         {L"properties", L"ini"}, {L"vb.net", L"vb"},
      {L"vbnet", L"vb"},         {L"scss", L"css"},         {L"less", L"css"},       {L"postgres", L"sql"},
      {L"postgresql", L"sql"},   {L"mysql", L"sql"},        {L"sqlite", L"sql"},     {L"tsql", L"sql"},
  };
  for (auto& [a, id] : alias)
    if (l == a) return LangById(id);
  const Lang* lang = LangById(l);
  if (!lang) {
    lang = LangForPath(L"x." + l);
    if (lang == PlainLang()) lang = LangForPath(l);  // (Makefile, CMakeLists.txt, ...)
  }
  return lang && lang->lexer ? lang : nullptr;
}
}  // namespace

namespace {
// Narrow and wide (CJK, fullwidth, emoji) characters of each hard line of a text, for height estimates.
void CountLines(MdText& t) {
  t.lines.clear();
  MdLineChars cur;
  for (wchar_t ch : t.text) {
    if (ch == L'\n') {
      t.lines.push_back(cur);
      cur = {};
    } else if (ch < 0x1100) cur.narrow++;
    else if (ch >= 0xDC00 && ch <= 0xDFFF) continue;  // (a surrogate pair counts once)
    else if (ch <= 0x115F || (ch >= 0x2E80 && ch <= 0xA4CF) || (ch >= 0xAC00 && ch <= 0xD7A3) || (ch >= 0xD800 && ch <= 0xDBFF) ||
             (ch >= 0xF900 && ch <= 0xFAFF) || (ch >= 0xFE30 && ch <= 0xFE4F) || (ch >= 0xFF00 && ch <= 0xFF60) ||
             (ch >= 0xFFE0 && ch <= 0xFFE6))
      cur.wide++;
    else cur.narrow++;
  }
  t.lines.push_back(cur);
  t.lines.shrink_to_fit();
}

struct Fnv {
  uint64_t h = 1469598103934665603ull;
  void Add(const void* p, size_t n) {
    auto* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
  }
  template <class T>
  void Val(T v) {
    Add(&v, sizeof v);
  }
  void Str(const wstring& s) {
    Val((uint64_t)s.size());
    Add(s.data(), s.size() * sizeof(wchar_t));
  }
  void Text(const MdText& t) {
    Str(t.text);
    Val((uint32_t)t.runs.size());
    for (auto& r : t.runs) {
      Val(r.start), Val(r.len), Val(r.style);
      Str(r.href);
    }
    Val((uint32_t)t.imgs.size());
    for (auto& im : t.imgs) {
      Val(im.pos), Val(im.attrW), Val(im.attrH), Val((uint8_t)(im.kind == MdImg::Remote));
      Str(im.src), Str(im.alt), Str(im.path);
    }
  }
};

// Everything a block's layout depends on (its position in the document aside).
uint64_t HashBlock(const MdBlock& b) {
  Fnv f;
  f.Val((int)b.type), f.Val(b.level), f.Val(b.quote), f.Val(b.indent), f.Val(b.task), f.Val(b.checked), f.Val(b.center);
  f.Val(b.mermaid), f.Val(b.headRows);
  f.Str(b.bullet), f.Str(b.lang);
  f.Val((uint32_t)b.quoteLists.size());
  f.Add(b.quoteLists.data(), b.quoteLists.size());
  f.Text(b.body);
  f.Val((uint32_t)b.cells.size());
  for (auto& r : b.cells) {
    f.Val((uint32_t)r.size());
    for (auto& c : r) f.Text(c);
  }
  f.Val((uint32_t)b.align.size());
  for (int a : b.align) f.Val(a);
  return f.h;
}

// md4c over the text into blocks, with what the view needs of them (slugs, languages, estimate counts, hashes).
// Any thread. dir: the document's folder ("" when unsaved), root: the workspace folder.
std::unique_ptr<MdParsed> ParseMarkdown(const string& text, const wstring& dir, const wstring& root) {
  auto out = std::make_unique<MdParsed>();
  auto& blocks = out->blocks;
  Parser p;
  p.base = text.data();
  p.size = text.size();
  p.out = &blocks;
  p.dir = dir;
  p.root = root;
  p.lineStarts.push_back(0);
  for (size_t i = 0; i < text.size(); i++)
    if (text[i] == '\n') p.lineStarts.push_back(i + 1);
  MD_PARSER parser{};
  parser.abi_version = 0;
  parser.flags = MD_DIALECT_GITHUB;
  parser.enter_block = EnterBlock;
  parser.leave_block = LeaveBlock;
  parser.enter_span = EnterSpan;
  parser.leave_span = LeaveSpan;
  parser.text = Text;
  md_parse(text.data(), (MD_SIZE)text.size(), &parser, &p);
  // blocks without text (hr, empty) inherit the previous line
  int last = 0;
  std::map<wstring, int> slugs;
  std::map<wstring, const Lang*> langs;
  for (size_t i = 0; i < blocks.size(); i++) {
    MdBlock& b = *blocks[i];
    b.index = (int)i;
    if (b.srcLine < 0) b.srcLine = last;
    last = b.srcLine;
    if (b.type == MdBlock::Code) {
      auto it = langs.find(b.lang);
      b.synLang = it != langs.end() ? it->second : (langs[b.lang] = CodeLang(b.lang));
    }
    if (b.type == MdBlock::Heading) {  // anchors: "name", then "name-1", "name-2", ... (as GitHub)
      wstring plain;
      for (wchar_t ch : b.body.text)
        if (ch != 0xFFFC) plain += ch;
      wstring s = Slug(plain);
      int n = slugs[s]++;
      b.slug = n ? s + L"-" + std::to_wstring(n) : s;
    }
    CountLines(b.body);
    out->chars += b.body.text.size();
    for (auto& r : b.cells)
      for (auto& c : r) {
        CountLines(c);
        out->chars += c.text.size();
      }
    b.hash = HashBlock(b);
  }
  out->lines = (int)p.lineStarts.size();
  return out;
}

// Where the quick parse of a large text's start ends: a blank line (outside a code fence) after about n bytes.
size_t PrefixCut(const string& t, size_t n) {
  bool fence = false;
  for (size_t a = 0; a < t.size();) {
    size_t e = t.find('\n', a);
    if (e == string::npos) return t.size();
    std::string_view l(t.data() + a, e - a);
    if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
    size_t sp = l.find_first_not_of(' ');
    if (sp != string::npos && sp < 4 && (l.substr(sp, 3) == "```" || l.substr(sp, 3) == "~~~")) fence = !fence;
    if (a >= n && !fence && sp == string::npos) return e + 1;
    if (a >= n * 8) return a;  // (no blank line for long: cut at a line anyway)
    a = e + 1;
  }
  return t.size();
}

constexpr size_t kSyncParseBytes = 256 * 1024;  // larger texts are parsed on a worker thread ...
constexpr size_t kPrefixBytes = 32 * 1024;      // ... after a quick parse of their start (the first screen)
constexpr size_t kSmallChars = 60000;           // documents up to this much text (and kSmallBlocks blocks) are
constexpr size_t kSmallBlocks = 1500;           // laid out whole; larger ones only around the viewport
constexpr int kLiveMax = 400, kLiveKeep = 250;  // blocks holding layouts: beyond kLiveMax the farthest are dropped
constexpr double kAhead = 1.0;                  // screens laid out above and below the viewport

// Frees blocks: those with layouts or a diagram now (UI thread objects), the rest (plain data: most of a large
// document) on a worker.
void DisposeBlocks(std::vector<std::unique_ptr<MdBlock>>& v) {
  std::vector<std::unique_ptr<MdBlock>> rest;
  for (auto& b : v)
    if (b && (b->live || b->mmd)) b.reset();
    else if (b) rest.push_back(std::move(b));
  v.clear();
  if (rest.size() > 2000) std::thread([r = std::move(rest)]() mutable { r.clear(); }).detach();
}
}  // namespace

MarkdownView::MarkdownView() : alive_(std::make_shared<int>(0)) {
  imgListen_ = mdimg::Listen([this](const wstring& p) { ImageChanged(p); });
}
MarkdownView::~MarkdownView() { mdimg::Unlisten(imgListen_); }

void MarkdownView::SetDoc(DocPtr preview) {
  doc_ = std::move(preview);
  text_.reset();
  parseSeq_++;  // (a parse for another document is dropped)
  parsing_ = reparse_ = false;
  pendingLine_ = -1;
  scroll_ = 0;
  DisposeBlocks(blocks_);
  units_.clear();
  imgRefs_.clear();
  mmdBlocks_.clear();
  liveCount_ = 0;
  selA_ = selB_ = {};
  partial_ = false;
  Refresh();
  if (doc_ && doc_->previewScrollLine >= 0) ScrollToSourceLine(doc_->previewScrollLine);
}

void MarkdownView::ApplyZoom(int zoom) {
  if (zoom == zoom_) return;
  zoom_ = zoom;
  Settle();
  Invalidate();
}

void MarkdownView::Refresh() {
  if (!doc_) return;
  DocPtr src = doc_->source.lock();
  if (!src) return;
  string t = DocText(src.get());
  if (mermaid::IsMermaidPath(src->path)) t = mermaid::AsMarkdown(t);  // .mmd: one diagram
  if (text_ && *text_ == t && (!blocks_.empty() || parsing_)) return;
  text_ = std::make_shared<const string>(std::move(t));
  doc_->title = L"预览 " + src->title;
  if (text_->size() <= kSyncParseBytes) {
    parseSeq_++;  // (a parse still running for an earlier text is dropped)
    parsing_ = reparse_ = false;
    Install(*ParseMarkdown(*text_, src->path.empty() ? L"" : PathParent(src->path), g_wb ? g_wb->root : L""), false);
    return;
  }
  if (blocks_.empty() && !parsing_) {  // the first screen now, the rest from the worker
    size_t cut = PrefixCut(*text_, kPrefixBytes);
    if (cut < text_->size())
      Install(*ParseMarkdown(text_->substr(0, cut), src->path.empty() ? L"" : PathParent(src->path), g_wb ? g_wb->root : L""),
              true);
  }
  StartParse();
  Invalidate();
}

void MarkdownView::StartParse() {
  if (parsing_) {  // one parse at a time: the latest text is parsed when this one is in
    reparse_ = true;
    return;
  }
  parsing_ = true;
  uint64_t seq = ++parseSeq_;
  DocPtr src = doc_ ? doc_->source.lock() : nullptr;
  wstring dir = src && !src->path.empty() ? PathParent(src->path) : L"";
  wstring root = g_wb ? g_wb->root : L"";
  std::shared_ptr<const string> text = text_;
  std::weak_ptr<int> alive = alive_;
  std::thread([this, seq, dir, root, text, alive] {
    std::shared_ptr<MdParsed> parsed = ParseMarkdown(*text, dir, root);
    RunOnUI([this, seq, parsed, alive] {
      if (alive.expired() || seq != parseSeq_) return;  // (the view is gone, or another document / text since)
      parsing_ = false;
      Install(*parsed, false);
      if (reparse_) {
        reparse_ = false;
        StartParse();
      }
    });
  }).detach();
}

// Puts a parse result in place of the blocks. Blocks whose content did not change are kept (with their measured
// heights and layouts); the scroll position stays.
void MarkdownView::Install(MdParsed& p, bool partial) {
  std::unordered_multimap<uint64_t, size_t> old;
  old.reserve(blocks_.size());
  for (size_t i = 0; i < blocks_.size(); i++) old.emplace(blocks_[i]->hash, i);
  for (auto& nb : p.blocks) {
    auto it = old.find(nb->hash);
    if (it == old.end()) continue;
    std::unique_ptr<MdBlock>& ob = blocks_[it->second];
    old.erase(it);
    ob->index = nb->index;
    ob->srcLine = nb->srcLine;
    ob->slug = nb->slug;
    std::swap(nb, ob);  // (the new copy goes with the old blocks)
  }
  DisposeBlocks(blocks_);
  blocks_ = std::move(p.blocks);
  placed_ = false;
  partial_ = partial;
  partialLines_ = p.lines;
  chars_ = p.chars;
  small_ = !partial && chars_ <= kSmallChars && blocks_.size() <= kSmallBlocks;
  units_.clear();
  imgRefs_.clear();
  mmdBlocks_.clear();
  liveCount_ = 0;
  selA_ = selB_ = {};
  selecting_ = false;
  hoverCode_ = copiedCode_ = hoverHeading_ = -1;
  for (auto& bp : blocks_) {
    MdBlock& b = *bp;
    if (b.mermaid) {
      if (!b.mmd) b.mmd = std::make_unique<mermaid::Block>();
      mmdBlocks_.push_back(b.index);
    }
    if (b.live) liveCount_++;
    // selection units, in reading order
    if (b.type == MdBlock::Table) {
      for (size_t ri = 0; ri < b.cells.size(); ri++)
        for (size_t ci = 0; ci < b.cells[ri].size(); ci++) {
          b.cells[ri][ci].unit = (int)units_.size();
          units_.push_back({&b, &b.cells[ri][ci], (int)ri, (int)ci});
        }
    } else if (b.type != MdBlock::Hr) {
      b.body.unit = (int)units_.size();
      units_.push_back({&b, &b.body, -1, -1});
    }
    for (size_t k = 0; k < b.body.imgs.size(); k++) imgRefs_.push_back({&b, &b.body, (int)k});
    for (auto& r : b.cells)
      for (auto& c : r)
        for (size_t k = 0; k < c.imgs.size(); k++) imgRefs_.push_back({&b, &c, (int)k});
  }
  Settle();
  Invalidate();
  auto imgs = LocalImages();
  mdimg::Revalidate(imgs);
  if (hwnd) {
    if (imgs.empty()) KillTimer(hwnd, TIMER_IMAGES);
    else SetTimer(hwnd, TIMER_IMAGES, 2000, nullptr);
  }
  if (!partial && pendingLine_ >= 0) {
    int line = pendingLine_;
    pendingLine_ = -1;
    ScrollToSourceLine(line);
  }
}

// ---------------------------------------------------------------- layout
// A font's metrics for height estimates: advance of an average narrow / a wide (CJK) character, the height of a
// paragraph's first line and of each further line (Latin only; with CJK, whose fallback fonts are taller).
struct MdFontMet {
  float narrow = 7, wide = 14, first = 20, line = 20, firstW = 20, lineW = 20;
};

struct MdLayCtx {
  float s = 0, body = 0, code = 0;
  wstring ui, mono;  // the fonts the formats were made with
  ComPtr<IDWriteTextFormat> fBody, fCode, fH[7];
  MdFontMet mBody, mCode, mH[7];
};
static const float kHeadScale[7] = {1, 2.0f, 1.5f, 1.25f, 1.0f, 0.875f, 0.85f};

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

// Small UI text of the preview (code block labels, image placeholders), scaled with the zoom.
static IDWriteTextFormat* SmallFormat(float s) {
  static ComPtr<IDWriteTextFormat> f;
  static float size = 0;
  static wstring family;
  float want = 11.5f * s;
  if (!f || size != want || family != gfx::UiFont()) {
    f = gfx::MakeFormat(gfx::UiFont(), want);
    size = want;
    family = gfx::UiFont();
  }
  return f.Get();
}

namespace {
// A box in a text layout that an image (or its placeholder) is drawn over.
class InlineBox final : public IDWriteInlineObject {
 public:
  InlineBox(float w, float h) : w_(w), h_(h) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** p) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteInlineObject)) {
      *p = static_cast<IDWriteInlineObject*>(this);
      AddRef();
      return S_OK;
    }
    *p = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG r = InterlockedDecrement(&ref_);
    if (!r) delete this;
    return (ULONG)r;
  }
  HRESULT STDMETHODCALLTYPE Draw(void*, IDWriteTextRenderer*, FLOAT, FLOAT, BOOL, BOOL, IUnknown*) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* m) override {
    m->width = w_;
    m->height = h_;
    m->baseline = h_;  // (sits on the line's baseline)
    m->supportsSideways = FALSE;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* o) override {
    *o = {};
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetBreakConditions(DWRITE_BREAK_CONDITION* before, DWRITE_BREAK_CONDITION* after) override {
    *before = *after = DWRITE_BREAK_CONDITION_NEUTRAL;
    return S_OK;
  }

 private:
  LONG ref_ = 1;
  float w_, h_;
};

// The size an image takes: its natural size (CSS px or image pixels = DIPs, times the zoom, as browsers do), or
// <img width/height>, never wider than the text; a placeholder box while it loads, or when it cannot be shown.
void SizeImage(MdImg& im, float avail, float s) {
  avail = std::max(avail, 24.f);
  auto placeholder = [&](const wstring& label) {
    im.label = label;
    im.w = std::min(avail, gfx::TextWidth(label, SmallFormat(s)) + 34 * s);
    im.h = 26 * s;
  };
  if (im.kind == MdImg::Remote) {
    im.natW = im.natH = 0;
    placeholder(!Trim(im.alt).empty() ? Trim(im.alt) : IStarts(im.src, L"data:") ? L"内嵌图片 (data:)" : im.src);
    return;
  }
  if (im.path.empty()) {
    im.kind = MdImg::Missing;
    placeholder(L"无法定位图片: " + im.src);
    return;
  }
  mdimg::Info info = mdimg::Query(im.path);
  im.natW = info.w, im.natH = info.h;
  switch (info.st) {
    case mdimg::St::Loading:
      im.kind = MdImg::Loading;
      placeholder(!Trim(im.alt).empty() ? Trim(im.alt) : PathName(im.path));
      return;
    case mdimg::St::Missing:
      im.kind = MdImg::Missing;
      placeholder(L"图片不存在: " + im.src);
      return;
    case mdimg::St::Error:
      im.kind = MdImg::Error;
      placeholder(L"无法显示图片: " + im.src + (info.err.empty() ? L"" : L" (" + info.err + L")"));
      return;
    default: break;
  }
  im.kind = MdImg::Ready;
  im.label.clear();
  float w = std::max(1, info.w) * s, h = std::max(1, info.h) * s;
  if (im.attrW > 0 && im.attrH > 0) w = im.attrW * s, h = im.attrH * s;
  else if (im.attrW > 0) h = h * im.attrW * s / w, w = im.attrW * s;
  else if (im.attrH > 0) w = w * im.attrH * s / h, h = im.attrH * s;
  if (w > avail) h = h * avail / w, w = avail;
  im.w = std::max(1.f, w), im.h = std::max(1.f, h);
}
}  // namespace

static void MakeLayout(MdText& t, IDWriteTextFormat* fmt, float width, float codeSize, float s = 1) {
  t.layout.Reset();
  wstring str = t.text.empty() ? L" " : t.text;
  gfx::DW()->CreateTextLayout(str.c_str(), (UINT32)str.size(), fmt, std::max(20.f, width), 100000.f, &t.layout);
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
  if (!t.imgs.empty()) {
    // images: inline boxes; lines then take their height from their content (proportional spacing would stretch
    // the line of a tall image)
    t.layout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_DEFAULT, 0, 0);
    for (auto& im : t.imgs) {
      if (im.pos >= t.text.size()) continue;
      SizeImage(im, width, s);
      ComPtr<IDWriteInlineObject> box;
      box.Attach(new InlineBox(im.w, im.h));
      DWRITE_TEXT_RANGE rg{im.pos, 1};
      t.layout->SetInlineObject(box.Get(), rg);
      t.layout->SetUnderline(FALSE, rg);
      t.layout->SetStrikethrough(FALSE, rg);
    }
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

static MdFontMet Calibrate(IDWriteTextFormat* f) {
  MdFontMet m;
  auto measure = [&](const wchar_t* s, float& w, float& h) {
    w = h = 0;
    ComPtr<IDWriteTextLayout> l;
    gfx::DW()->CreateTextLayout(s, (UINT32)wcslen(s), f, 100000.f, 100000.f, &l);
    DWRITE_TEXT_METRICS tm{};
    if (l && SUCCEEDED(l->GetMetrics(&tm))) w = tm.widthIncludingTrailingWhitespace, h = tm.height;
  };
  static const wchar_t* latin = L"The quick brown fox jumps over the lazy dog, then 1234 times again (ok). ";
  float w, h, h3;
  measure(latin, w, h);
  if (w > 0) m.narrow = w / wcslen(latin);
  measure(L"Ag\nAg\nAg", w, h3);
  if (h > 0) m.first = h, m.line = std::max(1.f, (h3 - h) / 2);
  measure(L"中文排版测试", w, h);
  if (w > 0) m.wide = w / 6;
  measure(L"Ag中\nAg中\nAg中", w, h3);
  measure(L"Ag中", w, h);
  if (h > 0) m.firstW = std::max(h, m.first), m.lineW = std::max(m.line, (h3 - h) / 2);
  return m;
}

// The formats of the scale and fonts (and their estimate metrics); true when they changed.
bool MarkdownView::EnsureCtx() {
  float s = Scale();
  if (ctx_ && ctx_->s == s && ctx_->ui == gfx::UiFont() && ctx_->mono == gfx::MonoFont()) return false;
  auto k = std::make_unique<MdLayCtx>();
  k->s = s;
  k->ui = gfx::UiFont();
  k->mono = gfx::MonoFont();
  k->body = 14.5f * s, k->code = 13.f * s;
  k->fBody = BodyFormat(k->body, DWRITE_FONT_WEIGHT_NORMAL, false);
  k->fCode = BodyFormat(k->code, DWRITE_FONT_WEIGHT_NORMAL, true);
  k->mBody = Calibrate(k->fBody.Get());
  k->mCode = Calibrate(k->fCode.Get());
  for (int i = 1; i <= 6; i++) {
    k->fH[i] = BodyFormat(k->body * kHeadScale[i], DWRITE_FONT_WEIGHT_SEMI_BOLD, false, 1.08f);
    k->mH[i] = Calibrate(k->fH[i].Get());
  }
  ctx_ = std::move(k);
  return true;
}

namespace {
// The lines a text wraps to in a column (estimated from its characters); wide: it has CJK characters.
int WrapLines(const MdText& t, const MdFontMet& m, float avail, bool& wide, float fill = 0.97f) {
  avail = std::max(avail, 20.f) * fill;
  int n = 0;
  for (auto& l : t.lines) {
    if (l.wide) wide = true;
    float w = l.narrow * m.narrow + l.wide * m.wide;
    n += std::max(1, (int)std::ceil(w / avail));
  }
  return std::max(1, n);
}

float TextHeight(const MdText& t, const MdFontMet& m, float avail, float fill = 0.97f) {
  bool wide = false;
  int n = WrapLines(t, m, avail, wide, fill);
  return (wide ? m.firstW : m.first) + (n - 1) * (wide ? m.lineW : m.line);
}

// An image's height (as SizeImage would make it) when its size is known already; else the placeholder's.
float ImageHeight(const MdImg& im, float avail, float s) {
  mdimg::Info info;
  if (im.kind == MdImg::Remote || im.path.empty() || !mdimg::Peek(im.path, info) || info.st != mdimg::St::Ready) return 26 * s;
  float w = std::max(1, info.w) * s, h = std::max(1, info.h) * s;
  if (im.attrW > 0 && im.attrH > 0) w = im.attrW * s, h = im.attrH * s;
  else if (im.attrW > 0) h = h * im.attrW * s / w, w = im.attrW * s;
  else if (im.attrH > 0) w = w * im.attrH * s / h, h = im.attrH * s;
  avail = std::max(avail, 24.f);
  if (w > avail) h = h * avail / w;
  return std::max(1.f, h);
}

float TextWithImages(const MdText& t, const MdFontMet& m, float avail, float s) {
  float h = TextHeight(t, m, avail);
  for (auto& im : t.imgs) h += std::max(0.f, ImageHeight(im, avail, s) - m.line);
  return h;
}
}  // namespace

// A block's height from its text, without laying it out.
float MarkdownView::Estimate(MdBlock& b) {
  const MdLayCtx& k = *ctx_;
  float s = k.s;
  switch (b.type) {
    case MdBlock::Heading: {
      int l = std::clamp(b.level, 1, 6);
      return TextWithImages(b.body, k.mH[l], b.w, s) + (b.level <= 2 ? 10 * s : 0);
    }
    case MdBlock::Code:
    case MdBlock::Html: return TextHeight(b.body, k.mCode, b.w - 32 * s, 1.f) + 32 * s;
    case MdBlock::Hr: return 2 * s;
    case MdBlock::Table: {
      size_t cols = b.align.size();
      for (auto& r : b.cells) cols = std::max(cols, r.size());
      std::vector<float> colW(cols, 0);
      float cellPad = 13 * s * 2;
      for (auto& r : b.cells)
        for (size_t c = 0; c < r.size(); c++) {
          float nat = 0;
          for (auto& l : r[c].lines) nat = std::max(nat, l.narrow * k.mBody.narrow + l.wide * k.mBody.wide);
          colW[c] = std::max(colW[c], nat + cellPad);
        }
      float total = 0;
      for (float w : colW) total += w;
      if (total > b.w && total > 0)
        for (auto& w : colW) w = std::max(60 * s, w * b.w / total);
      float h = 0;
      for (auto& r : b.cells) {
        float rh = 0;
        for (size_t c = 0; c < r.size(); c++) rh = std::max(rh, TextWithImages(r[c], k.mBody, colW[c] - cellPad, s) + 12 * s);
        h += rh;
      }
      return h;
    }
    default: return TextWithImages(b.body, k.mBody, b.w - (b.task ? 22 * s : 0), s);
  }
}

// Positions of the blocks top to bottom: measured heights, else estimates (made once per layout generation).
void MarkdownView::Place() {
  float s = Scale();
  float W0 = W();
  if (W0 < 50 || !ctx_) return;
  float pad = 26 * s;
  float contentW = std::min(W0 - pad * 2 - 12, 900.f * s);
  float left = std::max(pad, (W0 - 12 - contentW) / 2);
  double y = pad * 0.6f;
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
    if (b.measGen != gen_ && b.estGen != gen_) {
      b.h = Estimate(b);
      b.estGen = gen_;
    }
    y += b.h;
    prev = &b;
  }
  contentH_ = (float)(y + pad * 2);
}

// Lays a block out with DirectWrite (at its placed x / width): its height, list marker and text placements.
bool MarkdownView::Measure(MdBlock& b) {
  const MdLayCtx& k = *ctx_;
  float s = k.s, body = k.body, code = k.code;
  IDWriteTextFormat* fBody = k.fBody.Get();
  float oldH = b.h;
  switch (b.type) {
    case MdBlock::Heading: {
      MakeLayout(b.body, k.fH[std::clamp(b.level, 1, 6)].Get(), b.w, code * kHeadScale[std::clamp(b.level, 1, 6)], s);
      b.h = b.body.h + (b.level <= 2 ? 10 * s : 0);
      break;
    }
    case MdBlock::Code:
    case MdBlock::Html: LayoutCodeBlock(b, k); break;
    case MdBlock::Hr: b.h = 2 * s; break;
    case MdBlock::Table: {
      size_t cols = b.align.size();
      for (auto& r : b.cells) cols = std::max(cols, r.size());
      b.colW.assign(cols, 0);
      float cellPad = 13 * s * 2;
      // natural widths
      for (auto& r : b.cells)
        for (size_t c = 0; c < r.size(); c++) {
          MakeLayout(r[c], fBody, 100000.f, code, s);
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
          MakeLayout(r[c], fBody, b.colW[c] - cellPad, code, s);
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
      MakeLayout(b.body, fBody, b.w - (b.task ? 22 * s : 0), code, s);
      if (b.center && b.body.layout) b.body.layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
      b.h = b.body.h;
      break;
    }
  }
  if (!b.bullet.empty() && b.type != MdBlock::Table && b.type != MdBlock::Hr) {
    // the marker sits on the item's first line: centred on its x-height (a bullet), or on its baseline (a number)
    bool isCode = b.type == MdBlock::Code || b.type == MdBlock::Html;
    float top = isCode ? 16 * s : 0;
    float fs = b.type == MdBlock::Heading ? body * kHeadScale[std::clamp(b.level, 1, 6)] : isCode ? code : body;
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
      MakeLayout(b.num, fBody, 60 * s, code);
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
  // where the texts are (selection units), relative to the block
  constexpr float inf = 1e30f;
  if (b.type == MdBlock::Table) {
    float ry = 0;
    for (size_t ri = 0; ri < b.cells.size(); ri++) {
      float rx = 0;
      for (size_t ci = 0; ci < b.colW.size() && ci < b.cells[ri].size(); ci++) {
        MdText& t = b.cells[ri][ci];
        t.ox = rx + 13 * s, t.oy = ry + 6 * s;
        t.top = ry, t.bot = ry + b.rowH[ri];
        t.left = ci ? rx : -inf;
        t.right = ci + 1 < b.colW.size() && ci + 1 < b.cells[ri].size() ? rx + b.colW[ci] : inf;
        rx += b.colW[ci];
      }
      ry += b.rowH[ri];
    }
  } else if (b.type != MdBlock::Hr) {
    bool isCode = b.type == MdBlock::Code || b.type == MdBlock::Html;
    b.body.ox = (isCode ? 16 * s : 0) + (b.task ? 22 * s : 0);
    b.body.oy = isCode ? 16 * s : 0;
    b.body.top = 0, b.body.bot = b.h;
    b.body.left = -inf, b.body.right = inf;
  }
  if (!b.live) liveCount_++;
  b.live = true;
  b.measGen = b.estGen = gen_;
  return std::abs(b.h - oldH) > 0.01f;
}

void MarkdownView::Drop(MdBlock& b) {
  if (!b.live) return;
  b.body.layout.Reset();
  b.num.layout.Reset();
  for (auto& r : b.cells)
    for (auto& c : r) c.layout.Reset();
  b.syn.reset();
  b.synStamp = 0;
  b.live = false;
  liveCount_--;
}

bool MarkdownView::Live(MdBlock& b) {
  if (b.measGen != gen_ || !ctx_) return false;  // (not measured: unknown geometry)
  if (!b.live) Measure(b);                       // (laid out again: the same height)
  return true;
}

// Drops the layouts of the blocks farthest from the viewport when too many are held (never those within two screens).
void MarkdownView::Evict() {
  if (small_ || liveCount_ <= kLiveMax) return;
  double top = scroll_ - H() * 2, bottom = scroll_ + H() * 3;
  std::vector<std::pair<double, MdBlock*>> v;
  for (auto& bp : blocks_)
    if (bp->live) {
      double d = std::max(bp->y - bottom, top - (bp->y + bp->h));
      if (d > 0) v.push_back({d, bp.get()});
    }
  std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
  for (auto& [d, b] : v) {
    if (liveCount_ <= kLiveKeep) break;
    Drop(*b);
  }
}

int MarkdownView::FirstBlockAt(double y) const {
  return (int)(std::partition_point(blocks_.begin(), blocks_.end(), [&](const std::unique_ptr<MdBlock>& b) { return b->y + b->h <= y; }) -
               blocks_.begin());
}

void MarkdownView::Settle(MdBlock* anchor, double within) {
  if (W() < 50 || blocks_.empty()) return;
  if (EnsureCtx() || std::abs(W() - layoutW_) > 0.5f) {
    gen_++;
    layoutW_ = W();
  }
  for (int i : mmdBlocks_) {  // a diagram finished building: measured again
    MdBlock& b = *blocks_[i];
    if (b.mmd && b.mmd->Stale() && b.measGen == gen_) b.measGen = b.estGen = 0;
  }
  if (!placed_) {  // new blocks: placed at the scroll position as it is
    Place();
    placed_ = true;
  }
  // what stays where it is on the screen: the anchor given, else the first visible block (large documents, or an
  // image changed size), or the end when scrolled to the end
  bool keep = anchor || !small_ || anchorReq_;
  anchorReq_ = false;
  bool atEnd = !anchor && !small_ && scroll_ > 0 && scroll_ >= contentH_ - H() - 1;
  if (!anchor && keep) {
    int i = FirstBlockAt(scroll_);
    if (i < (int)blocks_.size()) {
      anchor = blocks_[i].get();
      within = scroll_ - anchor->y;
    }
  }
  auto place = [&] {
    Place();
    double maxS = std::max(0.0, (double)contentH_ - H());
    if (atEnd) scroll_ = maxS;
    else if (anchor) scroll_ = std::clamp(anchor->y + std::min(within, (double)anchor->h), 0.0, maxS);
    else scroll_ = std::clamp(scroll_, 0.0, maxS);
  };
  place();
  // measure what is in (or near) the viewport; positions below and the anchor move: again until all is measured
  for (int pass = 0; pass < 64; pass++) {
    double top = scroll_ - H() * kAhead, bottom = scroll_ + H() * (1 + kAhead);
    int i = small_ ? 0 : FirstBlockAt(top);
    bool any = false;
    for (; i < (int)blocks_.size() && (small_ || blocks_[i]->y - blocks_[i]->marginTop < bottom); i++) {
      MdBlock& b = *blocks_[i];
      if (b.measGen == gen_ && b.live) continue;
      Measure(b);
      any = true;
    }
    if (!any) break;
    place();
  }
  Evict();
}

void MarkdownView::Resized() {
  if (std::abs(W() - layoutW_) > 0.5f) Settle();
  Invalidate();
}

// ---------------------------------------------------------------- code blocks
namespace {
// The editor's colours for a language's styles (as DiffView::EnsurePalette): ApplyLang on a hidden Scintilla,
// read back per style; per language, until the theme changes.
struct SynPal {
  D2D1_COLOR_F c[256]{};
  bool on[256]{}, bold[256]{}, italic[256]{};
};
std::unordered_map<const Lang*, std::unique_ptr<SynPal>> g_pals;
uint64_t g_palTheme = 0;
uint64_t g_synStamp = 1;  // bumped when palettes or brushes are made again: layouts take their colours again
Sci g_palSci;
ComPtr<ID2D1RenderTarget> g_brushRT;
std::unordered_map<uint32_t, ComPtr<ID2D1SolidColorBrush>> g_brushes;
std::unordered_map<uint64_t, std::shared_ptr<const CodeSyn>> g_synCache;  // by language and text
constexpr int kSynMaxLines = 2000;  // longer blocks: the rest stays plain
constexpr size_t kSynMaxUnits = 256 * 1024;

const SynPal* PaletteFor(const Lang* lang) {
  const Theme& t = g_theme;
  uint64_t key = 1469598103934665603ull;
  for (uint32_t v : {t.edFg, t.synComment, t.synKeyword, t.synControl, t.synType, t.synString, t.synNumber, t.synPreproc,
                     t.synOperator, t.synFunction, t.synEscape, t.synTag, t.synAttr, t.synRegex, t.synDiffAdd, t.synDiffDel})
    key = (key ^ v) * 1099511628211ull;
  key = key * 31 + (t.dark ? 1 : 2);
  if (key != g_palTheme) {
    g_pals.clear();
    g_palTheme = key;
    g_synStamp++;
  }
  auto it = g_pals.find(lang);
  if (it != g_pals.end()) return it->second.get();
  auto pal = std::make_unique<SynPal>();
  if (lang && (g_palSci.hwnd || g_palSci.Create(g_mainHwnd, WS_CHILD))) {  // never shown: no WS_VISIBLE
    ApplyLang(g_palSci, lang, false, 0);
    auto rgb = [](sptr_t cr) { return D2D1::ColorF(GetRValue(cr) / 255.f, GetGValue(cr) / 255.f, GetBValue(cr) / 255.f); };
    sptr_t baseFore = g_palSci(SCI_STYLEGETFORE, STYLE_DEFAULT);
    for (int st = 0; st < 256; st++) {
      if (st >= STYLE_DEFAULT && st <= STYLE_LASTPREDEFINED) continue;  // margins, braces, ...: not lexer styles
      sptr_t fore = g_palSci(SCI_STYLEGETFORE, st);
      bool bold = g_palSci(SCI_STYLEGETBOLD, st) != 0, italic = g_palSci(SCI_STYLEGETITALIC, st) != 0;
      if (fore == baseFore && !bold && !italic) continue;
      pal->c[st] = rgb(fore);
      pal->on[st] = true;
      pal->bold[st] = bold;
      pal->italic[st] = italic;
    }
  }
  return (g_pals[lang] = std::move(pal)).get();
}

ID2D1SolidColorBrush* BrushFor(ID2D1RenderTarget* rt, D2D1_COLOR_F c) {
  if (g_brushRT.Get() != rt) {
    g_brushes.clear();
    g_brushRT = rt;
    g_synStamp++;
  }
  uint32_t k = (uint32_t)(c.r * 255 + 0.5f) << 16 | (uint32_t)(c.g * 255 + 0.5f) << 8 | (uint32_t)(c.b * 255 + 0.5f);
  auto& b = g_brushes[k];
  if (!b) rt->CreateSolidColorBrush(c, &b);
  return b.Get();
}

// Lexilla styles of a code block's text, as UTF-16 runs (the first kSynMaxLines lines).
std::shared_ptr<const CodeSyn> Lex(const Lang* lang, const wstring& text) {
  uint64_t key = 1469598103934665603ull ^ (uint64_t)(uintptr_t)lang;
  for (wchar_t ch : text) key = (key ^ ch) * 1099511628211ull;
  key ^= text.size();
  auto it = g_synCache.find(key);
  if (it != g_synCache.end()) return it->second;
  size_t end = 0;
  int lines = 0;
  while (end < text.size() && end < kSynMaxUnits) {
    if (text[end] == L'\n' && ++lines >= kSynMaxLines) break;
    end++;
  }
  string u8 = Narrow(std::wstring_view(text).substr(0, end));
  std::vector<uint8_t> st;
  auto syn = std::make_shared<CodeSyn>();
  if (lexstyle::Run(lexstyle::MakeLexer(lang), u8, st) && st.size() == u8.size()) {
    uint32_t u = 0, runA = 0;
    int curSt = -1;
    for (size_t i = 0; i < u8.size();) {
      unsigned char c = (unsigned char)u8[i];
      int nb = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4, nu = nb == 4 ? 2 : 1;
      if (st[i] != curSt) {
        if (curSt >= 0 && u > runA) syn->runs.push_back({runA, u, (uint8_t)curSt});
        curSt = st[i], runA = u;
      }
      i += nb, u += nu;
    }
    if (curSt >= 0 && u > runA) syn->runs.push_back({runA, u, (uint8_t)curSt});
  }
  if (g_synCache.size() > 500) g_synCache.clear();
  g_synCache[key] = syn;
  return syn;
}

// The editor's colours on a code block's layout (bold / italic too: monospace advances stay the same).
void ApplySyntax(Canvas& c, MdBlock& b) {
  if (!b.synLang || !b.body.layout) return;
  const SynPal* pal = PaletteFor(b.synLang);
  BrushFor(c.rt, Hex(0));  // (the brushes are the render target's)
  if (b.synStamp == g_synStamp) return;
  if (!b.syn) b.syn = Lex(b.synLang, b.body.text);
  IDWriteTextLayout* l = b.body.layout.Get();
  UINT32 n = (UINT32)b.body.text.size();
  if (b.synStamp) {
    l->SetDrawingEffect(nullptr, {0, n});
    l->SetFontWeight(DWRITE_FONT_WEIGHT_NORMAL, {0, n});
    l->SetFontStyle(DWRITE_FONT_STYLE_NORMAL, {0, n});
  }
  for (auto& r : b.syn->runs) {
    if (!pal->on[r.style] || r.b <= r.a || r.b > n) continue;
    DWRITE_TEXT_RANGE tr{r.a, r.b - r.a};
    l->SetDrawingEffect(BrushFor(c.rt, pal->c[r.style]), tr);
    if (pal->bold[r.style]) l->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, tr);
    if (pal->italic[r.style]) l->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, tr);
  }
  b.synStamp = g_synStamp;
}

bool g_testClip = false;  // tests: copies go to g_testClipText, never to the clipboard
wstring g_testClipText;
}  // namespace

void MarkdownView::LayoutCodeBlock(MdBlock& b, const MdLayCtx& k) {
  float s = k.s;
  if (b.mmd) {
    b.h = b.mmd->Layout(b.body.text, b.w, k.body, k.code, s, hwnd);
    return;
  }
  // long lines wrap (at any character when a word does not fit)
  MakeLayout(b.body, k.fCode.Get(), b.w - 32 * s, k.code, s);
  if (b.body.layout) b.body.layout->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
  DWRITE_TEXT_METRICS m{};
  if (b.body.layout) b.body.layout->GetMetrics(&m), b.body.h = m.height;
  b.h = b.body.h + 32 * s;
  b.synStamp = 0;  // a new layout: the colours are set when it is drawn
}

bool MarkdownView::CopyButtonRect(const MdBlock& b, float& x, float& y, float& w, float& h) {
  if (b.type != MdBlock::Code) return false;
  float s = Scale();
  IDWriteTextFormat* f = SmallFormat(s);
  h = 22 * s;
  w = std::max(gfx::TextWidth(L"复制", f), gfx::TextWidth(L"已复制", f)) + 32 * s;
  x = b.x + b.w - 6 * s - w;
  y = (float)(b.y - scroll_) + 6 * s;
  return true;
}

int MarkdownView::CodeBlockAt(float x, float y) const {
  double yy = y + scroll_;
  auto it = std::upper_bound(blocks_.begin(), blocks_.end(), yy, [](double v, const std::unique_ptr<MdBlock>& b) { return v < b->y; });
  if (it == blocks_.begin()) return -1;
  const MdBlock& b = **(it - 1);
  if (b.type != MdBlock::Code || yy > b.y + b.h || x < b.x || x > b.x + b.w) return -1;
  return b.index;
}

void MarkdownView::CopyCode(int block) {
  if (block < 0 || block >= (int)blocks_.size() || blocks_[block]->type != MdBlock::Code) return;
  Copy(blocks_[block]->body.text);
  copiedCode_ = block;
  if (hwnd) SetTimer(hwnd, TIMER_COPIED, 1500, nullptr);
  Invalidate();
}

void MarkdownView::Copy(const wstring& text) {
  if (g_testClip) g_testClipText = text;
  else SetClipboardText(hwnd, text);
}

// ---------------------------------------------------------------- painting
static void DrawText(Canvas& c, MdText& t, float x, float y, D2D1_COLOR_F fg, D2D1_COLOR_F link, D2D1_COLOR_F codeBg,
                     uint32_t selA = 0, uint32_t selB = 0, D2D1_COLOR_F selCol = {}) {
  if (!t.layout) return;
  if (selB > selA) {  // the selection, behind the text
    UINT32 n = 0;
    t.layout->HitTestTextRange(selA, selB - selA, x, y, nullptr, 0, &n);
    std::vector<DWRITE_HIT_TEST_METRICS> hm(n);
    if (n && SUCCEEDED(t.layout->HitTestTextRange(selA, selB - selA, x, y, hm.data(), n, &n)))
      for (auto& m : hm) c.rt->FillRectangle({m.left, m.top, m.left + std::max(m.width, 3.f), m.top + m.height}, c.B(selCol));
  }
  ComPtr<ID2D1SolidColorBrush> lb;
  std::vector<std::pair<float, float>> lines;  // (top, baseline) of each line, relative to y
  for (auto& r : t.runs) {
    if (r.style & R_CODE) {  // inline code background: around the code font's glyphs, on the line's baseline
      if (lines.empty()) {
        UINT32 ln = 0;
        t.layout->GetLineMetrics(nullptr, 0, &ln);
        std::vector<DWRITE_LINE_METRICS> lm(ln);
        if (ln && SUCCEEDED(t.layout->GetLineMetrics(lm.data(), ln, &ln))) {
          float top = 0;
          for (auto& l : lm) lines.push_back({top, top + l.baseline}), top += l.height;
        }
      }
      FLOAT fs = 13;
      t.layout->GetFontSize(r.start, &fs);
      UINT32 n = 0;
      t.layout->HitTestTextRange(r.start, r.len, x, y, nullptr, 0, &n);
      std::vector<DWRITE_HIT_TEST_METRICS> hm(n);
      if (n) t.layout->HitTestTextRange(r.start, r.len, x, y, hm.data(), n, &n);
      for (auto& m : hm) {
        float base = m.top + m.height * 0.8f;
        for (auto& [lt, lb2] : lines)
          if (std::abs(y + lt - m.top) < 0.5f) base = y + lb2;
        float top = std::max(m.top, base - fs * 1.02f), bottom = std::min(m.top + m.height, base + fs * 0.36f);
        c.FillRound(m.left - 2, top, m.width + 4, bottom - top, 3, codeBg);
      }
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

// Where an inline image box is: its left and top (relative to the layout's origin).
static bool ImageBox(IDWriteTextLayout* l, uint32_t pos, float h, float& ox, float& oy) {
  FLOAT px, py;
  DWRITE_HIT_TEST_METRICS m{};
  if (FAILED(l->HitTestTextPosition(pos, FALSE, &px, &py, &m))) return false;
  UINT32 n = 0;
  l->GetLineMetrics(nullptr, 0, &n);
  std::vector<DWRITE_LINE_METRICS> lm(n);
  if (!n || FAILED(l->GetLineMetrics(lm.data(), n, &n))) return false;
  float top = 0;
  uint32_t start = 0;
  for (UINT32 i = 0; i < n; i++) {
    if (pos < start + lm[i].length || i + 1 == n) {
      ox = m.left;
      oy = top + lm[i].baseline - h;
      return true;
    }
    start += lm[i].length;
    top += lm[i].height;
  }
  return false;
}

void MarkdownView::DrawImages(Canvas& c, MdText& t, float x, float y) {
  if (t.imgs.empty() || !t.layout) return;
  const Theme& th = g_theme;
  float s = Scale();
  D2D1_COLOR_F fg = Hex(th.edFg);
  uint32_t sa, sb;
  SelRange(t, sa, sb);
  for (auto& im : t.imgs) {
    float ox, oy;
    if (im.pos >= t.text.size() || !ImageBox(t.layout.Get(), im.pos, im.h, ox, oy)) continue;
    float ix = x + ox, iy = y + oy;
    if (iy > H() || iy + im.h < 0) continue;
    bool drawn = im.kind == MdImg::Ready && mdimg::Draw(c.rt, im.path, D2D1::RectF(ix, iy, ix + im.w, iy + im.h));
    if (im.kind == MdImg::Ready && !drawn) c.Fill(ix, iy, im.w, im.h, Alpha(fg, 0.05f));  // (being decoded again)
    if (im.kind != MdImg::Ready) {
      bool bad = im.kind == MdImg::Missing || im.kind == MdImg::Error;
      c.FillRound(ix, iy, im.w, im.h, 4 * s, th.codeBg);
      c.StrokeRound(ix + 0.5f, iy + 0.5f, im.w - 1, im.h - 1, 4 * s, Alpha(fg, bad ? 0.35f : 0.2f));
      wchar_t icon = im.kind == MdImg::Remote ? ic::LinkExternal : bad ? ic::Warning : ic::FileMedia;
      D2D1_COLOR_F ic = bad ? th.gitDeleted : Alpha(fg, 0.6f);
      c.PushClip(ix, iy, im.w, im.h);
      c.Icon(icon, ix + 14 * s, iy + im.h / 2, ic, gfx::Role::IconSmall);
      c.Text(im.label, ix + 26 * s, iy, im.w - 30 * s, im.h, Alpha(fg, 0.75f), SmallFormat(s));
      c.PopClip();
    }
    if (im.pos >= sa && im.pos < sb) c.Fill(ix, iy, im.w, im.h, Alpha(Hex(th.edSelection), 0.45f));
  }
}

void MarkdownView::DrawCodeBlock(Canvas& c, MdBlock& b, float y) {
  const Theme& t = g_theme;
  float s = Scale();
  D2D1_COLOR_F fg = Hex(t.edFg), muted = Alpha(fg, 0.7f);
  if (b.mmd) {  // a diagram: the copy button (its source) while the mouse is over it, as on code
    b.mmd->Paint(c, b.x, y, b.w);
    if (hoverCode_ != b.index && copiedCode_ != b.index) return;
  } else {
    c.FillRound(b.x, y, b.w, b.h, 4 * s, t.codeBg);
    ApplySyntax(c, b);
    uint32_t sa, sb;
    SelRange(b.body, sa, sb);
    c.PushClip(b.x, y, b.w, b.h);
    DrawText(c, b.body, b.x + 16 * s, y + 16 * s, b.type == MdBlock::Html ? muted : fg, t.link, t.codeBg, sa, sb,
             Hex(HasFocus() ? t.edSelection : t.edSelectionInactive));
    c.PopClip();
  }
  if (b.type != MdBlock::Code) return;
  // the language at the top right; while the mouse is over the block, a copy button there instead
  IDWriteTextFormat* f = SmallFormat(s);
  if (hoverCode_ == b.index || copiedCode_ == b.index) {
    float bx, by, bw, bh;
    CopyButtonRect(b, bx, by, bw, bh);
    bool done = copiedCode_ == b.index;
    c.FillRound(bx, by, bw, bh, 4 * s, t.dark ? Hex(0x2D2D30) : Hex(0xFFFFFF));
    c.StrokeRound(bx + 0.5f, by + 0.5f, bw - 1, bh - 1, 4 * s, Alpha(fg, 0.22f));
    c.Icon(done ? ic::Check : ic::Copy, bx + 13 * s, by + bh / 2, done ? t.gitAdded : muted, gfx::Role::IconSmall);
    c.Text(done ? L"已复制" : L"复制", bx + 24 * s, by, bw - 26 * s, bh, muted, f);
  } else if (!b.lang.empty()) {
    c.Text(b.lang, b.x + 8 * s, y + 2 * s, b.w - 18 * s, 14 * s, Alpha(fg, 0.45f), f, DWRITE_TEXT_ALIGNMENT_TRAILING);
  }
}

void MarkdownView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  D2D1_COLOR_F bg = Hex(t.edBg), fg = Hex(t.edFg);
  c.Fill(0, 0, W(), H(), bg);
  Settle();
  float s = Scale();
  D2D1_COLOR_F muted = Alpha(fg, 0.7f);
  D2D1_COLOR_F selCol = Hex(HasFocus() ? t.edSelection : t.edSelectionInactive);
  uint32_t sa, sb;
  for (int bi = FirstBlockAt(scroll_ - 40 * s); bi < (int)blocks_.size(); bi++) {
    MdBlock& b = *blocks_[bi];
    float y = (float)(b.y - scroll_);
    if (y > H()) break;
    if (y + b.h < -40 * s) continue;
    if (b.measGen != gen_ || !b.live) continue;  // (Settle measured everything in view)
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
        SelRange(b.body, sa, sb);
        DrawText(c, b.body, b.x, y, fg, t.link, t.codeBg, sa, sb, selCol);
        DrawImages(c, b.body, b.x, y);
        if (b.level <= 2) c.Fill(b.x, y + b.h - 2 * s, b.w, 1, Alpha(fg, 0.18f));
        if (hoverHeading_ == b.index && !b.slug.empty()) {  // anchor: copies "#slug"
          DWRITE_LINE_METRICS lm{};
          UINT32 n = 0;
          if (b.body.layout) b.body.layout->GetLineMetrics(&lm, 1, &n);
          float lh = n ? lm.height : 20 * s;
          c.Icon((wchar_t)0xEB15 /* codicon "link" */, b.x - 13 * s, y + lh / 2, Alpha(fg, 0.75f), gfx::Role::IconSmall);
        }
        break;
      case MdBlock::Code:
      case MdBlock::Html: DrawCodeBlock(c, b, y); break;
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
            if (ci < b.cells[ri].size()) {
              MdText& cell = b.cells[ri][ci];
              SelRange(cell, sa, sb);
              DrawText(c, cell, rx + 13 * s, ry + 6 * s, fg, t.link, t.codeBg, sa, sb, selCol);
              DrawImages(c, cell, rx + 13 * s, ry + 6 * s);
            }
            rx += b.colW[ci];
          }
          ry += b.rowH[ri];
        }
        break;
      }
      default: {
        float tx = b.x + (b.task ? 22 * s : 0);
        SelRange(b.body, sa, sb);
        DrawText(c, b.body, tx, y, textCol, t.link, t.codeBg, sa, sb, selCol);
        DrawImages(c, b.body, tx, y);
        break;
      }
    }
  }
  if (blocks_.empty()) {
    c.Text(doc_ && doc_->source.expired() ? L"源文档已关闭" : parsing_ ? L"正在排版…" : L"(空文档)", 30, 20, W() - 60, 24, muted,
           gfx::Fmt(gfx::Role::UI));
  } else if (partial_ && parsing_) {  // the start of a large document is shown; the rest is being parsed
    IDWriteTextFormat* f = SmallFormat(s);
    float tw = gfx::TextWidth(L"正在排版…", f) + 20 * s, th = 22 * s;
    float tx = W() - 12 - 8 * s - tw, ty = H() - 8 * s - th;
    c.FillRound(tx, ty, tw, th, 4 * s, t.codeBg);
    c.Text(L"正在排版…", tx, ty, tw, th, muted, f, DWRITE_TEXT_ALIGNMENT_CENTER);
  }
  vbar_.total = contentH_;
  vbar_.page = H();
  vbar_.pos = scroll_;
  vbar_.w = 12;
  vbar_.SetTrack(W() - 12, 0, H());
  vbar_.Paint(c);
}

// ---------------------------------------------------------------- images
std::vector<wstring> MarkdownView::LocalImages() const {
  std::vector<wstring> v;
  std::unordered_set<wstring> seen;
  for (auto& r : imgRefs_) {
    const MdImg& im = r.t->imgs[r.i];
    if (!im.path.empty() && seen.insert(Lower(im.path)).second) v.push_back(im.path);
  }
  return v;
}

void MarkdownView::ImageChanged(const wstring& path) {
  bool hit = false;
  for (auto& r : imgRefs_) {
    MdImg& im = r.t->imgs[r.i];
    if (im.path.empty() || !IEq(im.path, path)) continue;
    hit = true;
    mdimg::Info info = mdimg::Query(im.path);
    MdImg::Kind k = info.st == mdimg::St::Ready     ? MdImg::Ready
                    : info.st == mdimg::St::Missing ? MdImg::Missing
                    : info.st == mdimg::St::Error   ? MdImg::Error
                                                    : MdImg::Loading;
    if (k != im.kind || info.w != im.natW || info.h != im.natH) {  // its block is measured (or estimated) again
      r.b->measGen = r.b->estGen = 0;
      anchorReq_ = true;
    }
  }
  if (hit) Invalidate();
}

// ---------------------------------------------------------------- selection
MarkdownView::UnitGeo MarkdownView::Geo(const Unit& u) const {
  const MdBlock& b = *u.b;
  const MdText& t = *u.t;
  UnitGeo g;
  if (b.measGen != gen_) {  // (not measured: the block as a whole)
    g.x = b.x, g.y = b.y, g.top = b.y - b.marginTop, g.bottom = b.y + b.h, g.left = -1e30f, g.right = 1e30f;
    return g;
  }
  g.x = b.x + t.ox, g.y = b.y + t.oy;
  g.top = u.row <= 0 ? b.y - b.marginTop : b.y + t.top;
  g.bottom = b.y + t.bot;
  g.left = t.left > -1e29f ? b.x + t.left : t.left;
  g.right = t.right < 1e29f ? b.x + t.right : t.right;
  return g;
}

int MarkdownView::UnitAt(double y) const {
  return (int)(std::partition_point(units_.begin(), units_.end(), [&](const Unit& u) { return Geo(u).bottom <= y; }) - units_.begin());
}

MarkdownView::TextPos MarkdownView::PosAt(float px, float py) {
  if (units_.empty()) return {};
  double yy = py + scroll_;
  // the first unit whose band ends below the point
  int i = UnitAt(yy);
  if (i == (int)units_.size()) return {(int)units_.size() - 1, (uint32_t)units_.back().t->text.size()};
  UnitGeo g = Geo(units_[i]);
  if (yy < g.top) return {i, 0};  // (in a gap: a rule)
  // table cells of a row share the band: the column at x
  while (i + 1 < (int)units_.size() && units_[i + 1].b == units_[i].b && Geo(units_[i + 1]).top == g.top && px >= g.right)
    g = Geo(units_[++i]);
  const Unit& u = units_[i];
  if (!Live(*u.b) || !u.t->layout) return {i, 0};
  BOOL trailing = FALSE, inside = FALSE;
  DWRITE_HIT_TEST_METRICS m{};
  u.t->layout->HitTestPoint(px - g.x, (float)(yy - g.y), &trailing, &inside, &m);
  uint32_t off = m.textPosition + (trailing ? m.length : 0);
  return {i, std::min(off, (uint32_t)u.t->text.size())};
}

void MarkdownView::SelRange(const MdText& t, uint32_t& a, uint32_t& b) const {
  a = b = 0;
  if (!HasSelection() || t.unit < 0) return;
  TextPos s = std::min(selA_, selB_), e = std::max(selA_, selB_);
  if (t.unit < s.unit || t.unit > e.unit) return;
  a = t.unit == s.unit ? s.off : 0;
  b = t.unit == e.unit ? e.off : (uint32_t)t.text.size();
}

wstring MarkdownView::SelectedText() const {
  if (!HasSelection()) return {};
  TextPos s = std::min(selA_, selB_), e = std::max(selA_, selB_);
  wstring out;
  for (int u = s.unit; u <= e.unit && u < (int)units_.size(); u++) {
    const Unit& U = units_[u];
    if (u > s.unit) {
      const Unit& P = units_[u - 1];
      if (P.b == U.b) out += P.row == U.row ? L"\t" : L"\n";
      else {
        bool list = (P.b->indent > 0 || !P.b->bullet.empty()) && (U.b->indent > 0 || !U.b->bullet.empty()) &&
                    P.b->type != MdBlock::Code && U.b->type != MdBlock::Code;
        out += list ? L"\n" : L"\n\n";
      }
    }
    const wstring& t = U.t->text;
    size_t a = u == s.unit ? s.off : 0, b = std::min<size_t>(u == e.unit ? e.off : t.size(), t.size());
    while (a < b) {  // (images: U+FFFC, left out)
      size_t k = t.find(L'\xFFFC', a);
      if (k == wstring::npos || k > b) k = b;
      out.append(t, a, k - a);
      a = k + 1;
    }
  }
  return out;
}

void MarkdownView::SelectWord(TextPos p) {
  if (p.unit < 0 || p.unit >= (int)units_.size()) return;
  const wstring& t = units_[p.unit].t->text;
  auto cls = [](wchar_t c) {
    if (iswspace(c)) return 0;
    if ((c >= 0x3400 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0x3040 && c <= 0x30FF) || (c >= 0xAC00 && c <= 0xD7AF))
      return 2;  // CJK: a run of ideographs / kana / hangul
    if (iswalnum(c) || c == L'_' || (c >= 0xD800 && c <= 0xDFFF) || (c >= 0x80 && iswalpha(c))) return 1;
    return 3;
  };
  uint32_t a = std::min<uint32_t>(p.off, (uint32_t)t.size()), b = a;
  if (t.empty()) return;
  if (a == t.size() || (a > 0 && cls(t[a]) == 0 && cls(t[a - 1]) != 0)) a--, b--;  // (at the end of a word: that word)
  int k = cls(t[a]);
  if (k == 3) {  // one punctuation character
    selA_ = {p.unit, a};
    selB_ = {p.unit, a + 1};
    return;
  }
  while (a > 0 && cls(t[a - 1]) == k) a--;
  while (b < t.size() && cls(t[b]) == k) b++;
  selA_ = {p.unit, a};
  selB_ = {p.unit, b};
}

void MarkdownView::SelectAll() {
  if (units_.empty()) return;
  selA_ = {0, 0};
  selB_ = {(int)units_.size() - 1, (uint32_t)units_.back().t->text.size()};
  Invalidate();
}

void MarkdownView::ClearSelection() {
  if (selA_.unit < 0 && selB_.unit < 0) return;
  selA_ = selB_ = {};
  Invalidate();
}

void MarkdownView::CopySelection() {
  wstring t = SelectedText();
  if (t.empty()) return;
  Copy(t);
}

void MarkdownView::ContextMenu(float x, float y) {
  wstring link = LinkAt(x, y);
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | (HasSelection() ? 0 : MF_GRAYED), 1, L"复制\tCtrl+C");
  AppendMenuW(m, MF_STRING, 2, L"全选\tCtrl+A");
  if (!link.empty()) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 3, L"复制链接地址");
  }
  int code = CodeBlockAt(x, y);
  if (code >= 0) AppendMenuW(m, MF_STRING, 4, L"复制代码块");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd == 1) CopySelection();
  else if (cmd == 2) SelectAll();
  else if (cmd == 3) Copy(link);
  else if (cmd == 4) CopyCode(code);
}

void MarkdownView::AutoScroll() {
  if (!selecting_ || !Captured()) {
    KillTimer(hwnd, TIMER_AUTOSCROLL);
    return;
  }
  POINT pt;
  GetCursorPos(&pt);
  ScreenToClient(hwnd, &pt);
  float x = Dip(pt.x), y = Dip(pt.y);
  float d = y < 0 ? y : y > H() ? y - H() : 0;
  if (d == 0) return;
  double maxS = std::max(0.0, (double)contentH_ - H());
  scroll_ = std::clamp(scroll_ + std::clamp(d * 0.6f, -80.f, 80.f), 0.0, maxS);
  Settle();
  selB_ = PosAt(x, std::clamp(y, 0.f, H()));
  Invalidate();
}

// ---------------------------------------------------------------- interaction
void MarkdownView::ScrollToSourceLine(int line) {
  if (parsing_ && (blocks_.empty() || (partial_ && line >= partialLines_ - 2))) {  // (beyond what is parsed yet)
    pendingLine_ = line;
    if (doc_) doc_->previewScrollLine = line;
    return;
  }
  if (blocks_.empty()) return;
  if (doc_) doc_->previewScrollLine = line;
  pendingLine_ = -1;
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
  Settle();  // (measures the blocks there, keeping the first of them where it is)
  Invalidate();
}

void MarkdownView::Wheel(float n, bool, unsigned mods) {
  if (mods & MOD_CTRL_) {
    g_wb->ApplyZoom(n > 0 ? 1 : -1);
    return;
  }
  scroll_ = std::clamp(scroll_ - n * 60.0 * Scale(), 0.0, std::max(0.0, (double)contentH_ - H()));
  if (selecting_ && Captured()) {
    Settle();
    POINT pt;
    GetCursorPos(&pt);
    ScreenToClient(hwnd, &pt);
    selB_ = PosAt(Dip(pt.x), Dip(pt.y));
  }
  Invalidate();
}

wstring MarkdownView::LinkAt(float px, float py) {
  double yy = py + scroll_;
  for (int i = UnitAt(yy); i < (int)units_.size(); i++) {
    UnitGeo g = Geo(units_[i]);
    if (g.top > yy) break;
    MdText& t = *units_[i].t;
    if (!Live(*units_[i].b) || !t.layout || px < g.x || yy < g.y || yy > g.y + t.h) continue;
    BOOL trailing, inside;
    DWRITE_HIT_TEST_METRICS m{};
    t.layout->HitTestPoint(px - g.x, (float)(yy - g.y), &trailing, &inside, &m);
    if (!inside) continue;
    for (auto& r : t.runs)
      if ((r.style & R_LINK) && m.textPosition >= r.start && m.textPosition < r.start + r.len) return r.href;
  }
  return {};
}

int MarkdownView::HeadingAt(float x, float y) const {
  double yy = y + scroll_;
  float s = Scale();
  for (int i = std::max(0, FirstBlockAt(yy) - 1); i < (int)blocks_.size(); i++) {
    const MdBlock& b = *blocks_[i];
    if (b.y > yy) break;
    if (b.type != MdBlock::Heading || yy > b.y + b.h || b.slug.empty()) continue;
    DWRITE_LINE_METRICS lm{};
    UINT32 n = 0;
    if (b.body.layout) b.body.layout->GetLineMetrics(&lm, 1, &n);
    float lh = n ? lm.height : 20 * s;
    if (x >= b.x - 24 * s && x < b.x - 2 * s && yy < b.y + lh) return b.index;
  }
  return -1;
}

bool MarkdownView::ScrollToAnchor(const wstring& rawFrag) {
  wstring f = Lower(PercentDecode(rawFrag));
  if (IStarts(f, L"user-content-")) f = f.substr(13);
  for (auto& bp : blocks_) {
    MdBlock& b = *bp;
    if (b.type != MdBlock::Heading || b.slug != f) continue;
    scroll_ = std::clamp((double)b.y - 12 * Scale(), 0.0, std::max(0.0, (double)contentH_ - H()));
    Settle(&b, -12 * Scale());  // (the heading's neighbourhood measured: it stays at the top)
    if (doc_) doc_->previewScrollLine = b.srcLine;
    Invalidate();
    return true;
  }
  return false;
}

void MarkdownView::ResolveFileLink(const wstring& href, wstring& path, int& line, wstring& frag) const {
  line = -1;
  DocPtr src = doc_ ? doc_->source.lock() : nullptr;
  wstring dir = src && !src->path.empty() ? PathParent(src->path) : L"";
  path = LocalTarget(href, dir, g_wb ? g_wb->root : L"", &frag);
  frag = PercentDecode(frag);
  // #L10, #L10-L20, #L10C5
  if (frag.size() > 1 && (frag[0] == L'L' || frag[0] == L'l') && iswdigit(frag[1])) {
    line = _wtoi(frag.c_str() + 1);
    frag.clear();
  }
  // path:10 or path:10:5 (not a drive letter's colon)
  if (line < 0 && !path.empty()) {
    for (int k = 0; k < 2; k++) {
      size_t c = path.rfind(L':');
      if (c == wstring::npos || c <= 2 || c + 1 >= path.size()) break;
      if (!std::all_of(path.begin() + c + 1, path.end(), [](wchar_t ch) { return iswdigit(ch); })) break;
      line = _wtoi(path.c_str() + c + 1);  // (the last number seen is the line when there are two)
      path = path.substr(0, c);
    }
  }
}

// The 1-based line of the heading with this anchor in a Markdown file, -1.
static int HeadingLineInFile(const wstring& path, const wstring& frag) {
  string text;
  if (!ReadAll(path, text, 16u << 20)) return -1;
  wstring want = Lower(frag);
  std::map<wstring, int> seen;
  bool fence = false;
  int line = 0;
  for (size_t a = 0; a <= text.size();) {
    size_t e = text.find('\n', a);
    if (e == string::npos) e = text.size();
    std::string_view l(text.data() + a, e - a);
    line++;
    a = e + 1;
    if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
    size_t sp = l.find_first_not_of(' ');
    if (sp != string::npos && sp < 4 && (l.substr(sp, 3) == "```" || l.substr(sp, 3) == "~~~")) fence = !fence;
    if (fence || sp == string::npos || sp >= 4 || l[sp] != '#') continue;
    size_t h = sp;
    while (h < l.size() && l[h] == '#') h++;
    if (h - sp > 6 || (h < l.size() && l[h] != ' ' && l[h] != '\t')) continue;
    wstring t = Trim(Widen(l.substr(h)));
    while (!t.empty() && t.back() == L'#') t.pop_back();
    // inline markup: [text](url) -> text, emphasis and code marks dropped
    wstring plain;
    for (size_t i = 0; i < t.size(); i++) {
      if (t[i] == L']' && i + 1 < t.size() && t[i + 1] == L'(') {
        size_t c = t.find(L')', i);
        i = c == wstring::npos ? t.size() : c;
        continue;
      }
      if (t[i] == L'[' || t[i] == L'*' || t[i] == L'`' || (t[i] == L'_' && (i == 0 || i + 1 == t.size()))) continue;
      plain += t[i];
    }
    wstring s = Slug(plain);
    int n = seen[s]++;
    if ((n ? s + L"-" + std::to_wstring(n) : s) == want) return line;
  }
  return -1;
}

void MarkdownView::FollowLink(const wstring& href) {
  if (href.empty()) return;
  if (href[0] == L'#') {
    if (!ScrollToAnchor(href.substr(1))) g_wb->Notify(L"找不到标题: " + href, 1);
    return;
  }
  wstring l = Lower(href);
  if (IStarts(l, L"http://") || IStarts(l, L"https://") || IStarts(l, L"mailto:")) {
    OpenUrl(href);
    return;
  }
  wstring path, frag;
  int line = -1;
  ResolveFileLink(href, path, line, frag);
  if (path.empty()) {
    g_wb->Notify(L"无法解析链接: " + href, 1);
    return;
  }
  DocPtr src = doc_ ? doc_->source.lock() : nullptr;
  if (src && IEq(NormPath(path), NormPath(src->path)) && line < 0) {  // this document
    if (!frag.empty() && !ScrollToAnchor(frag)) g_wb->Notify(L"找不到标题: #" + frag, 1);
    return;
  }
  if (!IsNetworkPath(path)) {
    if (IsDir(path)) {
      if (!g_wb->root.empty() && PathUnder(path, g_wb->root)) {
        g_wb->ShowSideView(SideView::Explorer, false, false);
        g_wb->explorer->Reveal(path);
      } else RevealInExplorer(path);
      return;
    }
    if (!IsFile(path)) {
      g_wb->Notify(L"找不到文件: " + path, 1);
      return;
    }
    wstring ext = PathExt(path);
    if (line < 0 && !frag.empty() && (ext == L"md" || ext == L"markdown" || ext == L"mdx")) {
      line = HeadingLineInFile(path, frag);
      if (line < 0) g_wb->Notify(L"找不到标题: #" + frag, 1);
    }
  }
  g_wb->OpenFile(path, line > 0 ? line : -1);
}

wstring MarkdownView::LinkTip(const wstring& href) {
  if (href.empty()) return {};
  if (href[0] == L'#') {
    wstring f = Lower(PercentDecode(href.substr(1)));
    for (auto& bp : blocks_)
      if (bp->type == MdBlock::Heading && bp->slug == f) return L"跳转到标题: " + Trim(bp->body.text);
    return L"找不到标题: " + href;
  }
  wstring l = Lower(href);
  if (IStarts(l, L"http://") || IStarts(l, L"https://") || IStarts(l, L"mailto:")) return href;
  wstring path, frag;
  int line = -1;
  ResolveFileLink(href, path, line, frag);
  if (path.empty()) return L"无法解析链接: " + href;
  wstring t = path + (line > 0 ? Format(L":%d", line) : L"") + (frag.empty() ? L"" : L"#" + frag);
  if (!IsNetworkPath(path) && !IsFile(path) && !IsDir(path)) t += L" (不存在)";
  return t;
}

HCURSOR MarkdownView::CursorAt(float x, float y) {
  if (selecting_ && Captured()) return LoadCursor(nullptr, IDC_IBEAM);
  if (vbar_.Hit(x, y)) return LoadCursor(nullptr, IDC_ARROW);
  if (!LinkAt(x, y).empty() || HeadingAt(x, y) >= 0) return LoadCursor(nullptr, IDC_HAND);
  int code = CodeBlockAt(x, y);
  if (code >= 0) {
    float bx, by, bw, bh;
    if (CopyButtonRect(*blocks_[code], bx, by, bw, bh) && x >= bx && x < bx + bw && y >= by && y < by + bh)
      return LoadCursor(nullptr, IDC_HAND);
  }
  // over text: the I-beam
  double yy = y + scroll_;
  for (int i = UnitAt(yy); i < (int)units_.size(); i++) {
    UnitGeo g = Geo(units_[i]);
    if (g.top > yy) break;
    MdText& t = *units_[i].t;
    if (Live(*units_[i].b) && t.layout && x >= g.x && x <= g.x + std::max(t.w, 8.f) && yy >= g.y && yy <= g.y + t.h)
      return LoadCursor(nullptr, IDC_IBEAM);
  }
  return LoadCursor(nullptr, IDC_ARROW);
}

void MarkdownView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = vbar_.pos;
      Invalidate();
    }
    return;
  }
  if (selecting_ && Captured()) {
    if (!dragged_ && std::abs(x - downX_) + std::abs(y - downY_) > 3) {
      dragged_ = true;
      pendingLink_.clear();
    }
    if (dragged_) {
      selB_ = PosAt(x, std::clamp(y, 0.f, H()));
      if (y < 0 || y > H()) SetTimer(hwnd, TIMER_AUTOSCROLL, 30, nullptr);
      Invalidate();
    }
    return;
  }
  int code = CodeBlockAt(x, y), head = -1;
  {
    double yy = y + scroll_;
    for (int i = std::max(0, FirstBlockAt(yy) - 1); i < (int)blocks_.size(); i++) {
      auto& bp = blocks_[i];
      if (bp->y > yy) break;
      if (bp->type == MdBlock::Heading && yy <= bp->y + bp->h && x >= bp->x - 24 * Scale() && x <= bp->x + bp->w) head = bp->index;
    }
  }
  if (code != hoverCode_ || head != hoverHeading_) {
    hoverCode_ = code;
    hoverHeading_ = head;
    Invalidate();
  }
  wstring l = LinkAt(x, y);
  if (l != hoverLink_) {
    hoverLink_ = l;
    if (!l.empty()) ShowTip(hwnd, LinkTip(l));
    else HideTip();
  }
}

void MarkdownView::MouseLeave() {
  HideTip();
  hoverLink_.clear();
  if (hoverCode_ >= 0 || hoverHeading_ >= 0) {
    hoverCode_ = hoverHeading_ = -1;
    Invalidate();
  }
}

void MarkdownView::MouseDown(float x, float y, int b, unsigned mods, bool dbl) {
  Focus();
  if (vbar_.Down(x, y)) {
    scroll_ = vbar_.pos;
    Capture(true);
    Invalidate();
    return;
  }
  if (b == 1) {
    // keep a selection the click is in; else the click moves the caret (as browsers)
    TextPos p = PosAt(x, y);
    if (!HasSelection() || p < std::min(selA_, selB_) || std::max(selA_, selB_) < p) ClearSelection();
    ContextMenu(x, y);
    return;
  }
  if (b != 0) return;
  int code = CodeBlockAt(x, y);
  if (code >= 0) {
    float bx, by, bw, bh;
    if (CopyButtonRect(*blocks_[code], bx, by, bw, bh) && x >= bx && x < bx + bw && y >= by && y < by + bh) {
      CopyCode(code);
      return;
    }
  }
  int head = HeadingAt(x, y);
  if (head >= 0) {
    Copy(L"#" + blocks_[head]->slug);
    g_wb->Notify(L"已复制标题链接: #" + blocks_[head]->slug);
    return;
  }
  TextPos p = PosAt(x, y);
  uint64_t now = NowMs();
  if (dbl) {
    SelectWord(p);
    lastDblMs_ = now, lastDblX_ = x, lastDblY_ = y;
    pendingLink_.clear();
    Invalidate();
    return;
  }
  if (lastDblMs_ && now - lastDblMs_ < GetDoubleClickTime() && std::abs(x - lastDblX_) + std::abs(y - lastDblY_) < 6) {
    // triple click: the whole paragraph (cell, code block)
    lastDblMs_ = 0;
    if (p.unit >= 0) {
      selA_ = {p.unit, 0};
      selB_ = {p.unit, (uint32_t)units_[p.unit].t->text.size()};
    }
    Invalidate();
    return;
  }
  lastDblMs_ = 0;
  if ((mods & MOD_SHIFT_) && selA_.unit >= 0) selB_ = p;
  else {
    selA_ = selB_ = p;
    pendingLink_ = LinkAt(x, y);
  }
  selecting_ = true;
  dragged_ = (mods & MOD_SHIFT_) != 0;
  downX_ = x, downY_ = y;
  Capture(true);
  Invalidate();
}

void MarkdownView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  bool wasSel = selecting_;
  selecting_ = false;
  if (hwnd) KillTimer(hwnd, TIMER_AUTOSCROLL);
  Capture(false);
  if (wasSel && !dragged_ && !pendingLink_.empty()) {
    wstring href = std::move(pendingLink_);
    pendingLink_.clear();
    ClearSelection();
    FollowLink(href);
  }
  pendingLink_.clear();
}

void MarkdownView::FocusChanged(bool) { Invalidate(); }

void MarkdownView::Timer(UINT_PTR id) {
  if (id == TIMER_AUTOSCROLL) AutoScroll();
  else if (id == TIMER_COPIED) {
    KillTimer(hwnd, TIMER_COPIED);
    copiedCode_ = -1;
    Invalidate();
  } else if (id == TIMER_IMAGES) {
    if (Visible()) mdimg::Revalidate(LocalImages());
  }
}

bool MarkdownView::KeyDown(UINT vk, unsigned mods) {
  if (mods & MOD_CTRL_) {
    if (vk == 'C' || vk == VK_INSERT) {
      CopySelection();
      return true;
    }
    if (vk == 'A') {
      SelectAll();
      return true;
    }
  }
  if (vk == VK_ESCAPE && HasSelection()) {
    ClearSelection();
    return true;
  }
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
  Settle();
  Invalidate();
  return true;
}

// ---------------------------------------------------------------- test hooks
static wstring ColorHex(D2D1_COLOR_F c) {
  return Format(L"#%02X%02X%02X", (int)(c.r * 255 + 0.5f), (int)(c.g * 255 + 0.5f), (int)(c.b * 255 + 0.5f));
}

wstring MarkdownView::Remote(const wstring& op, const wstring& arg) {
  auto nums = [&](int n, float* v) {
    auto p = Split(arg, L' ');
    if ((int)p.size() < n) return false;
    for (int i = 0; i < n; i++) v[i] = (float)_wtof(p[i].c_str());
    return true;
  };
  auto quote = [](wstring s) {
    for (size_t i; (i = s.find(L'\n')) != wstring::npos;) s.replace(i, 1, L"\\n");
    for (size_t i; (i = s.find(L'\t')) != wstring::npos;) s.replace(i, 1, L"\\t");
    return s;
  };
  if (op == L"testclip") {  // testclip 1|0: copies go to a test buffer (read with `clip`) instead of the clipboard
    g_testClip = arg != L"0";
    g_testClipText.clear();
    return L"ok";
  }
  if (op == L"clip") return g_testClipText;
  if (op == L"imgcache") return mdimg::Remote(arg, L"");
  if (op == L"state") {
    int measured = 0;
    for (auto& bp : blocks_) measured += bp->measGen == gen_;
    return Format(L"blocks=%d units=%d scroll=%.0f content=%.0f w=%.0f h=%.0f zoom=%d live=%d measured=%d parsing=%d partial=%d "
                  L"small=%d chars=%llu",
                  (int)blocks_.size(), (int)units_.size(), scroll_, contentH_, W(), H(), zoom_, liveCount_, measured, (int)parsing_,
                  (int)partial_, (int)small_, (unsigned long long)chars_);
  }
  if (op == L"top") {  // the first visible block: index type srcLine, and how far the view's top is into it
    int i = FirstBlockAt(scroll_);
    if (i >= (int)blocks_.size()) return L"none";
    MdBlock& b = *blocks_[i];
    return Format(L"%d line=%d within=%.0f y=%.0f | ", i, b.srcLine, scroll_ - b.y, b.y) + quote(b.body.text.substr(0, 40));
  }
  if (op == L"estimate") {  // estimate [first] [count]: estimated vs measured heights of these blocks (lays them out)
    auto p = Split(arg, L' ');
    int a = p.size() > 0 ? _wtoi(p[0].c_str()) : 0, n = p.size() > 1 ? _wtoi(p[1].c_str()) : (int)blocks_.size();
    if (!ctx_) return L"error: not laid out";
    double est = 0, real = 0, worst = 0;
    int worstI = -1, cnt = 0;
    for (int i = std::max(0, a); i < (int)blocks_.size() && i < a + n; i++) {
      MdBlock& b = *blocks_[i];
      float e = Estimate(b);
      bool was = b.live;
      if (b.measGen != gen_ || !b.live) Measure(b);
      est += e, real += b.h, cnt++;
      double d = std::abs(e - b.h);
      if (d > worst) worst = d, worstI = i;
      if (!was) Drop(b);
    }
    Settle();
    return Format(L"blocks=%d estimated=%.0f measured=%.0f ratio=%.3f worst=%.0f at %d", cnt, est, real, real ? est / real : 0, worst,
                  worstI);
  }
  if (op == L"blocks") {  // i type y h [lang] [slug] | first tokens of code (text=colour) | text
    wstring s;
    static const wchar_t* types[] = {L"para", L"heading", L"code", L"html", L"hr", L"table"};
    for (auto& bp : blocks_) {
      MdBlock& b = *bp;
      s += Format(L"%d %s y=%.0f h=%.0f", b.index, types[b.type], b.y, b.h);
      if (b.measGen != gen_) s += L" est";
      if (b.type == MdBlock::Code) {
        s += L" lang=" + (b.lang.empty() ? L"-" : b.lang) + L" lexer=" + (b.synLang ? b.synLang->id : L"-");
        if (b.synLang) {
          const SynPal* pal = PaletteFor(b.synLang);
          if (!b.syn) b.syn = Lex(b.synLang, b.body.text);
          int shown = 0;
          s += L" tokens:";
          for (auto& r : b.syn->runs) {
            wstring tok = Trim(b.body.text.substr(r.a, r.b - r.a));
            if (tok.empty()) continue;
            s += L" " + quote(tok.substr(0, 24)) + L"=" + (pal->on[r.style] ? ColorHex(pal->c[r.style]) : L"fg") +
                 (pal->bold[r.style] ? L"b" : L"") + (pal->italic[r.style] ? L"i" : L"");
            if (++shown >= 8) break;
          }
          s += Format(L" runs=%d", (int)b.syn->runs.size());
        }
      }
      if (b.type == MdBlock::Heading) s += L" slug=" + b.slug;
      if (b.center) s += L" center";
      if (b.type == MdBlock::Table) {
        s += L" align=";
        for (int a : b.align) s += a == 1 ? L"c" : a == 2 ? L"r" : L"l";
      }
      s += L" | " + quote(b.body.text.substr(0, 60)) + L"\n";
    }
    return s;
  }
  if (op == L"copybtn") {  // copybtn <block>: the copy button's rectangle (view DIPs), when the block is a code block
    int i = _wtoi(arg.c_str());
    float x, y, w, h;
    if (i < 0 || i >= (int)blocks_.size() || !CopyButtonRect(*blocks_[i], x, y, w, h)) return L"error: not a code block";
    return Format(L"%.0f %.0f %.0f %.0f", x, y, w, h);
  }
  if (op == L"copy") {  // copy <block>: what the copy button copies (to the test buffer, or the clipboard)
    int i = _wtoi(arg.c_str());
    if (i < 0 || i >= (int)blocks_.size() || blocks_[i]->type != MdBlock::Code) return L"error: not a code block";
    if (!g_testClip) return L"error: testclip 1 first";
    CopyCode(i);
    return g_testClipText;
  }
  if (op == L"images") {  // src kind size (DIPs) rect
    wstring s;
    static const wchar_t* kinds[] = {L"ready", L"loading", L"missing", L"error", L"remote"};
    for (auto& r : imgRefs_) {
      MdText* t = r.t;
      MdImg& im = t->imgs[r.i];
      float x = 0, y = 0;
      if (t->unit >= 0 && r.b->live && r.b->measGen == gen_ && t->layout && ImageBox(t->layout.Get(), im.pos, im.h, x, y)) {
        UnitGeo g = Geo(units_[t->unit]);
        x += g.x;
        y += (float)(g.y - scroll_);
      }
      s += Format(L"%s %s %.0fx%.0f at %.0f,%.0f nat=%dx%d", im.src.c_str(), kinds[im.kind], im.w, im.h, x, y, im.natW, im.natH);
      if (!im.label.empty()) s += L" label=" + im.label;
      if (r.b->measGen != gen_) s += L" (not laid out)";
      s += L"\n";
    }
    return s;
  }
  if (op == L"down" || op == L"move" || op == L"up" || op == L"dbl" || op == L"click") {  // mouse at x y (view DIPs)
    float v[2];
    if (!nums(2, v)) return L"error: " + op + L" x y";
    if (op == L"down") MouseDown(v[0], v[1], 0, CurrentMods(), false);
    else if (op == L"move") MouseMove(v[0], v[1], 0);
    else if (op == L"up") MouseUp(v[0], v[1], 0, 0);
    else if (op == L"dbl") MouseDown(v[0], v[1], 0, 0, true), MouseUp(v[0], v[1], 0, 0);
    else MouseDown(v[0], v[1], 0, 0, false), MouseUp(v[0], v[1], 0, 0);
    return L"ok";
  }
  if (op == L"select") {  // select x1 y1 x2 y2: a drag; returns the selected text
    float v[4];
    if (!nums(4, v)) return L"error: select x1 y1 x2 y2";
    MouseDown(v[0], v[1], 0, 0, false);
    MouseMove((v[0] + v[2]) / 2, (v[1] + v[3]) / 2, 0);
    MouseMove(v[2], v[3], 0);
    MouseUp(v[2], v[3], 0, 0);
    return SelectedText();
  }
  if (op == L"key") {  // key ctrl+c|ctrl+a|esc|pgdn: as the pane's key handler gets it
    if (arg == L"ctrl+c") return KeyDown('C', MOD_CTRL_) ? L"ok" : L"unhandled";
    if (arg == L"ctrl+a") return KeyDown('A', MOD_CTRL_) ? L"ok" : L"unhandled";
    if (arg == L"esc") return KeyDown(VK_ESCAPE, 0) ? L"ok" : L"unhandled";
    if (arg == L"pgdn") return KeyDown(VK_NEXT, 0) ? L"ok" : L"unhandled";
    if (arg == L"end") return KeyDown(VK_END, 0) ? L"ok" : L"unhandled";
    if (arg == L"home") return KeyDown(VK_HOME, 0) ? L"ok" : L"unhandled";
    return L"error: key ctrl+c|ctrl+a|esc|pgdn|end|home";
  }
  if (op == L"selectall") return SelectAll(), Format(L"%d chars", (int)SelectedText().size());
  if (op == L"seltext") return SelectedText();
  if (op == L"selrange") return Format(L"%d:%u - %d:%u", selA_.unit, selA_.off, selB_.unit, selB_.off);
  if (op == L"at") {
    float v[2];
    if (!nums(2, v)) return L"error: at x y";
    TextPos p = PosAt(v[0], v[1]);
    return Format(L"unit=%d off=%u", p.unit, p.off);
  }
  if (op == L"link") {  // link x y: the link at the point, and its tooltip (what a click does)
    float v[2];
    if (!nums(2, v)) return L"error: link x y";
    wstring h = LinkAt(v[0], v[1]);
    return h.empty() ? L"none" : h + L" -> " + LinkTip(h);
  }
  if (op == L"follow") {  // follow <href>: what a click on such a link does (web links are not opened)
    wstring l = Lower(arg);
    if (IStarts(l, L"http://") || IStarts(l, L"https://") || IStarts(l, L"mailto:")) return L"url " + arg;
    FollowLink(arg);
    return Format(L"ok scroll=%.0f", scroll_);
  }
  if (op == L"scrollto") {  // scrollto <y>
    scroll_ = std::clamp((double)_wtof(arg.c_str()), 0.0, std::max(0.0, (double)contentH_ - H()));
    Settle();
    Invalidate();
    return L"ok";
  }
  return L"error: markdown state|top|estimate [i n]|blocks|copybtn i|copy i|images|imgcache|testclip 1|clip|down|move|up|click|dbl x y|"
         L"select x1 y1 x2 y2|key ctrl+c|ctrl+a|esc|pgdn|end|home|selectall|seltext|selrange|at x y|link x y|follow href|scrollto y";
}
