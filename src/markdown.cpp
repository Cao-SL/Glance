#include "markdown.h"

#include <md4c.h>

#include <regex>

#include "chrome.h"
#include "commands.h"
#include "editor.h"
#include "mermaid.h"
#include "explorer.h"
#include "languages.h"
#include "lexstyle.h"
#include "mdhtml.h"
#include "imageview.h"
#include "mdimage.h"
#include "mdnet.h"
#include "mdzoom.h"
#include "outline.h"
#include "texmath.h"
#include "textio.h"
#include "workbench.h"

enum : uint8_t { R_BOLD = 1, R_ITALIC = 2, R_CODE = 4, R_LINK = 8, R_STRIKE = 16 };
enum { TIMER_AUTOSCROLL = 1, TIMER_COPIED = 2, TIMER_IMAGES = 3, TIMER_ZOOMHINT = 4 };

struct MdRun {
  uint32_t start = 0, len = 0;
  uint8_t style = 0;
  wstring href;
};

// An image in a text, laid out as an inline object at its U+FFFC character.
struct MdImg {
  uint32_t pos = 0;
  wstring src, alt;
  wstring path;                // the local file, or the cache file of a network / data: image (mdnet.h); "" when
                               // network images are off or the source cannot be resolved
  float attrW = 0, attrH = 0;  // <img width / height> (CSS px; attrW < 0: minus a fraction of the text's width)
  float attrZoom = 1;          // <img style="zoom:50%"> (as Typora writes it)
  enum Kind : uint8_t { Ready, Loading, Missing, Error, Remote } kind = Loading;
  int natW = 0, natH = 0;  // natural size the layout used
  float w = 0, h = 0;      // laid out (DIPs)
  wstring label;           // placeholder text
};

// A TeX formula in a text ($…$, $$…$$, \(…\), \[…\], ```math), laid out as an inline object at its U+FFFC
// character; a display formula on lines of its own is a block (MdBlock::Math) whose one object spans the column.
struct MdMath {
  uint32_t pos = 0;
  wstring src;
  bool display = false;  // display style
  bool block = false;    // the object of a math block
  uint8_t delim = 0;     // written as: 0 $…$ (or \(…\)), 1 $$…$$ in a line, 2 on lines of its own (copied as such)
  std::shared_ptr<const texmath::Formula> f;  // (UI thread, laid out)
  float scale = 1, w = 0, h = 0, asc = 0, ox = 0;  // the object's box, its baseline below its top, the formula's x in it
};

// Per hard line of a text: its narrow and wide (CJK) characters, for height estimates.
struct MdLineChars {
  uint32_t narrow = 0, wide = 0;
};

struct MdText {
  wstring text;
  std::vector<MdRun> runs;
  std::vector<MdImg> imgs;
  std::vector<MdMath> maths;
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
  enum Type { Para, Heading, Code, Html, Hr, Table, Math } type = Para;  // Math: a display formula (body.maths[0])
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

constexpr wchar_t kSizeMark[] = L"#glance-size=";  // (ImageSyntax: a size given with the image)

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
  // math: the span being read, a fence of TeX (1 ```math, 2 a $$ / \[ block the pre-pass made a fence of)
  int mathSpan = 0, mathLine = -1, mathFence = 0;
  string mathSrc, mathInfo;
  bool contPara = false;  // cur: the rest of a paragraph after a display formula (leading space dropped)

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
    if (!pendingBullet.empty() && (t == MdBlock::Para || t == MdBlock::Heading || t == MdBlock::Code || t == MdBlock::Math)) {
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
  // An image: a U+FFFC in the text (a remote image that is not loaded links to its URL, outside a link)
  void AddImage(const wstring& src, const wstring& alt, float w = 0, float h = 0, float zoom = 1) {
    Append(L"");
    MdImg im;
    im.src = Trim(src);
    im.alt = alt;
    if (size_t at = im.src.rfind(kSizeMark); at != wstring::npos) {  // ![](file =100x40)
      swscanf_s(im.src.c_str() + at + wcslen(kSizeMark), L"%fx%f", &w, &h);
      im.src.resize(at);
    }
    im.attrW = w, im.attrH = h;
    im.attrZoom = zoom;
    if (IsRemoteSrc(im.src)) {
      im.path = mdnet::PathFor(im.src);
      if (im.path.empty()) im.kind = MdImg::Remote;
    } else im.path = LocalTarget(im.src, dir, root);
    im.pos = (uint32_t)curText->text.size();
    bool link = im.kind == MdImg::Remote && hrefs.empty() && !IStarts(im.src, L"data:");
    if (link) hrefs.push_back(IStarts(im.src, L"//") ? L"https:" + im.src : im.src);
    Append(L"\xFFFC");
    if (link) hrefs.pop_back();
    curText->imgs.push_back(std::move(im));
  }
  // ---- math
  // A formula: a U+FFFC in the text
  void AddMath(const wstring& src, bool display, uint8_t delim) {
    Append(L"");
    MdMath m;
    m.src = src;
    m.display = display;
    m.delim = delim;
    m.pos = (uint32_t)curText->text.size();
    Append(L"\xFFFC");
    curText->maths.push_back(std::move(m));
  }
  // b becomes a math block of src
  static void MakeMathBlock(MdBlock& b, const wstring& src, uint8_t delim) {
    b.type = MdBlock::Math;
    b.body = MdText{};
    b.body.text = L"\xFFFC";
    MdMath m;
    m.src = src;
    m.display = m.block = true;
    m.delim = delim;
    b.body.maths.push_back(std::move(m));
    b.lang.clear();
    b.mermaid = false;
  }
  // $$…$$ in a paragraph: a block of its own; the text before it stays, the text after it is a new paragraph
  void DisplayInParagraph(const wstring& src, int line) {
    MdBlock* para = cur;
    MdText& t = para->body;
    while (!t.text.empty() && (t.text.back() == L' ' || t.text.back() == L'\n' || t.text.back() == L'\t')) t.text.pop_back();
    for (auto& r : t.runs) r.len = (uint32_t)std::min<size_t>(r.len, t.text.size() > r.start ? t.text.size() - r.start : 0);
    std::erase_if(t.runs, [](const MdRun& r) { return r.len == 0; });
    if (t.text.empty() && t.imgs.empty() && t.maths.empty()) {  // (nothing before it: the paragraph is the formula)
      MakeMathBlock(*para, src, 1);
      if (line >= 0) para->srcLine = line;
    } else {
      MdBlock* m = NewBlock(MdBlock::Math);
      MakeMathBlock(*m, src, 1);
      m->srcLine = line >= 0 ? line : para->srcLine;
    }
    cur = NewBlock(MdBlock::Para);
    cur->srcLine = -1;
    curText = &cur->body;
    contPara = true;
  }
  // A math fence's text becomes the block's formula (a pre-pass fence: with the TeX that shared the delimiters' lines,
  // hex-coded in its info string: "glance-math <opener line rest> <closer line head>", "-" for none)
  void FinishMathFence() {
    wstring src = cur->body.text;
    if (mathFence == 2) {
      auto unhex = [](std::string_view h) {
        string o;
        if (h == "-") return wstring();
        for (size_t i = 0; i + 1 < h.size(); i += 2) {
          auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0; };
          o += (char)(v(h[i]) * 16 + v(h[i + 1]));
        }
        return Widen(o);
      };
      std::vector<std::string_view> parts;
      std::string_view info(mathInfo);
      for (size_t a = 0; a < info.size();) {
        size_t e = info.find(' ', a);
        if (e == string::npos) e = info.size();
        if (e > a) parts.push_back(info.substr(a, e - a));
        a = e + 1;
      }
      wstring head = parts.size() > 1 ? unhex(parts[1]) : L"", tail = parts.size() > 2 ? unhex(parts[2]) : L"";
      if (!head.empty()) src = head + (src.empty() ? L"" : L"\n" + src);
      if (!tail.empty()) src = (src.empty() ? L"" : src + L"\n") + tail;
    }
    MakeMathBlock(*cur, src, 2);
  }
  void EndContPara() {  // (nothing after a display formula: no paragraph)
    if (contPara && cur && cur->body.text.empty() && cur->body.imgs.empty() && !out->empty() && out->back().get() == cur)
      out->pop_back(), cur = nullptr, curText = nullptr;
    contPara = false;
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
          wstring aw = attr(L"width"), ah = attr(L"height");
          float zoom = 1;
          wstring css = Lower(attr(L"style"));
          for (size_t a = 0; a < css.size();) {  // style="width:300px; zoom:50%": before the attributes
            size_t e = std::min(css.find(L';', a), css.size()), c = css.find(L':', a);
            if (c < e) {
              wstring k = Trim(css.substr(a, c - a)), v = Trim(css.substr(c + 1, e - c - 1));
              bool num = !v.empty() && (iswdigit(v[0]) || v[0] == L'.') && v.find(L"em") == wstring::npos && v.find(L'v') == wstring::npos;
              if (k == L"width" && num) aw = v;
              else if (k == L"height" && num) ah = v;
              else if (k == L"zoom" && num) zoom = (float)_wtof(v.c_str()) / (v.back() == L'%' ? 100.f : 1.f);
            }
            a = e + 1;
          }
          float w = (float)_wtof(aw.c_str()), h = (float)_wtof(ah.c_str());
          if (aw.find(L'%') != wstring::npos) w = -std::clamp(w, 0.f, 100.f) / 100;
          if (ah.find(L'%') != wstring::npos) h = 0;
          if (!(zoom >= 0.01f && zoom <= 20)) zoom = 1;
          if (space && lastChar() != L'\n' && lastChar() != L' ') Append(L" ");
          space = false;
          AddImage(attr(L"src"), attr(L"alt"), w, h, zoom);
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
  p->EndContPara();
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
      p->mathFence = 0;
      if (d && d->fence_char && d->lang.text) {  // ```math (as GitHub), and the pre-pass's display blocks
        std::string_view lang(d->lang.text, d->lang.size);
        if (lang == "math") p->mathFence = 1;
        else if (lang == "glance-math") {
          p->mathFence = 2;
          p->mathInfo = d->info.text ? string(d->info.text, d->info.size) : string();
        }
      }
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
      p->EndContPara();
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
      if (p->cur && t == MD_BLOCK_CODE && p->mathFence) p->FinishMathFence();
      p->EndContPara();
      p->mathFence = 0;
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
    case MD_SPAN_LATEXMATH:
    case MD_SPAN_LATEXMATH_DISPLAY:
      p->mathSpan++;
      p->mathSrc.clear();
      p->mathLine = -1;
      break;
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
    case MD_SPAN_LATEXMATH:
    case MD_SPAN_LATEXMATH_DISPLAY:
      if (p->mathSpan > 0) p->mathSpan--;
      if (!p->styleImg) {  // (in an image's alt text: its text was taken as such)
        wstring src = Widen(p->mathSrc);
        if (t == MD_SPAN_LATEXMATH_DISPLAY && p->cur && p->cur->type == MdBlock::Para && p->curText == &p->cur->body)
          p->DisplayInParagraph(src, p->mathLine);
        else p->AddMath(src, t == MD_SPAN_LATEXMATH_DISPLAY, t == MD_SPAN_LATEXMATH_DISPLAY ? 1 : 0);
      }
      p->mathSrc.clear();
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
  if (p->mathSpan) {  // a formula's TeX (as written: md4c resolves nothing in it)
    if (p->mathLine < 0) p->mathLine = p->LineOf(text);
    if (p->mathSrc.size() < 64 * 1024) p->mathSrc.append(text, size);
    return 0;
  }
  if (p->contPara && p->curText && p->curText->text.empty() && p->curText->imgs.empty()) {  // after a display formula
    if (t == MD_TEXT_SOFTBR || t == MD_TEXT_BR) return 0;
    while (size && (*text == ' ' || *text == '\t')) text++, size--;
    if (!size) return 0;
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
  // a formula counts as the narrow characters of its estimated width (U+FFFC counted one already)
  if (!t.maths.empty()) {
    size_t line = 0, at = 0;
    for (auto& m : t.maths) {
      for (; at < m.pos && at < t.text.size(); at++)
        if (t.text[at] == L'\n') line++;
      float w, h;
      if (m.block) continue;  // (its own line: estimated as a whole)
      texmath::Estimate(m.src, m.display, 1.f, w, h);
      if (line < t.lines.size()) t.lines[line].narrow += (uint32_t)std::min(w * 2.2f, 100000.f);  // (1 em: about 2 narrow)
    }
  }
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
      Val(im.pos), Val(im.attrW), Val(im.attrH), Val(im.attrZoom), Val((uint8_t)(im.kind == MdImg::Remote));
      Str(im.src), Str(im.alt), Str(im.path);
    }
    Val((uint32_t)t.maths.size());
    for (auto& m : t.maths) {
      Val(m.pos), Val(m.display), Val(m.block), Val(m.delim);
      Str(m.src);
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

// ---- math pre-pass
// What md4c cannot do itself: LaTeX's own delimiters \(…\) and \[…\] (as ChatGPT writes them) become $…$ / $$…$$,
// and a display formula on lines of its own ($$ or \[ alone on the opening line) becomes a fence of TeX (md4c would
// read its lines as Markdown: "- x" a list item, "\\" a line break). Code (fences, inline code) is left alone, and
// no line is added or removed (source line numbers stay right). false: nothing to do.
namespace mathpre {
bool Blank(std::string_view l) { return l.find_first_not_of(" \t\r") == string::npos; }
// the line's container prefix ([ \t>]*), its '>' count and leading whitespace (of the part after the last '>')
size_t Prefix(std::string_view l, int& quotes, int& ws) {
  size_t i = 0;
  quotes = 0, ws = 0;
  while (i < l.size() && i < 400 && (l[i] == ' ' || l[i] == '\t' || l[i] == '>')) {
    if (l[i] == '>') quotes++, ws = 0;
    else ws += l[i] == '\t' ? 4 : 1;
    i++;
  }
  return i;
}
std::string_view RTrim(std::string_view s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}
bool IsFence(std::string_view rest) { return rest.substr(0, 3) == "```" || rest.substr(0, 3) == "~~~"; }
bool ListItem(std::string_view r) {  // starts with a list marker ("- ", "* ", "+ ", "1. ", "1) ")
  if (!r.empty() && (r[0] == '-' || r[0] == '*' || r[0] == '+')) return r.size() == 1 || r[1] == ' ' || r[1] == '\t';
  size_t k = 0;
  while (k < r.size() && k < 9 && r[k] >= '0' && r[k] <= '9') k++;
  return k && k < r.size() && (r[k] == '.' || r[k] == ')') && (k + 1 == r.size() || r[k + 1] == ' ' || r[k + 1] == '\t');
}
bool Escaped(std::string_view s, size_t i) {  // s[i] preceded by an odd number of backslashes
  size_t k = 0;
  while (i > k && s[i - k - 1] == '\\') k++;
  return k % 2 == 1;
}
string Hex(std::string_view s) {
  if (s.empty()) return "-";
  static const char* d = "0123456789abcdef";
  string o;
  for (unsigned char c : s) o += d[c >> 4], o += d[c & 15];
  return o;
}
bool Mathy(std::string_view s) { return s.find_first_of("\\^_=+<>{}|") != string::npos; }
bool SpaceOrPunct(char c) { return c == ' ' || c == '\t' || (c > 0 && c < 0x7F && ispunct((unsigned char)c)); }

// The last character of the inline code at l[i] (to the matching run of backticks; without one, of the run)
size_t SkipCode(const string& l, size_t i) {
  size_t n = 0;
  while (i + n < l.size() && l[i + n] == '`') n++;
  for (size_t j = i + n; (j = l.find('`', j)) != string::npos;) {
    size_t m = 0;
    while (j + m < l.size() && l[j + m] == '`') m++;
    if (m == n) return j + m - 1;
    j += m;
  }
  return i + n - 1;
}

// \( … \) and \[ … \] within a line (outside inline code); false: unchanged
bool InlineDelims(string& l) {
  if (l.find("\\(") == string::npos && l.find("\\[") == string::npos) return false;
  bool changed = false;
  for (size_t i = 0; i < l.size(); i++) {
    if (l[i] == '`') {
      i = SkipCode(l, i);
      continue;
    }
    if (l[i] != '\\' || i + 1 >= l.size() || (l[i + 1] != '(' && l[i + 1] != '[') || Escaped(l, i)) continue;
    bool disp = l[i + 1] == '[';
    const char* close = disp ? "\\]" : "\\)";
    size_t e = i + 2;
    while ((e = l.find(close, e)) != string::npos && Escaped(l, e)) e += 2;
    if (e == string::npos) continue;
    std::string_view in = std::string_view(l).substr(i + 2, e - i - 2);
    size_t a = in.find_first_not_of(" \t"), b = in.find_last_not_of(" \t\r");
    if (a == string::npos || in.find('$') != string::npos || in.find('`') != string::npos) continue;
    if (disp && !Mathy(in)) continue;  // (\[1\]: an escaped bracket)
    string tex(in.substr(a, b - a + 1));
    string rep;
    if (disp) {
      bool before = i > 0 && !SpaceOrPunct(l[i - 1]), after = e + 2 < l.size() && !SpaceOrPunct(l[e + 2]);
      rep = (before ? " $$" : "$$") + tex + (after ? "$$ " : "$$");
    } else rep = "$" + tex + "$";
    l.replace(i, e + 2 - i, rep);
    i += rep.size() - 1;
    changed = true;
  }
  return changed;
}

// Image syntax CommonMark leaves as text but other editors read (outside inline code):
//   ![x](my photo (1).png)   white space in the path          -> ![x](<my photo (1).png>)
//   ![x](a.png =300x200)     a size (either may be left out)  -> ![x](<a.png#glance-size=300x200>)
//   ![[a.png|300]]           an embedded file (Obsidian)      -> ![a.png](<a.png#glance-size=300x0>)
// l unchanged: false.
bool ImageSyntax(string& l) {
  if (l.find("![") == string::npos) return false;
  bool changed = false;
  auto num = [](std::string_view s) { return s.size() <= 5 && s.find_first_not_of("0123456789") == string::npos; };
  // "300x200", "300x", "x200" (and "300" when plain), as "#glance-size=300x200"
  auto size = [&](std::string_view s, bool plain, string& mark) {
    size_t x = s.find_first_of("xX");
    if (x == string::npos && !plain) return false;
    std::string_view a = s.substr(0, x), b = x == string::npos ? std::string_view() : s.substr(x + 1);
    if ((a.empty() && b.empty()) || !num(a) || !num(b)) return false;
    mark = "#glance-size=" + (a.empty() ? "0" : string(a)) + "x" + (b.empty() ? "0" : string(b));
    return true;
  };
  for (size_t i = 0; i < l.size(); i++) {
    if (l[i] == '`') {
      i = SkipCode(l, i);
      continue;
    }
    if (l[i] != '!' || i + 1 >= l.size() || l[i + 1] != '[' || Escaped(l, i)) continue;
    string rep;
    size_t end = 0;
    if (i + 2 < l.size() && l[i + 2] == '[') {
      size_t e = l.find("]]", i + 3);
      if (e == string::npos) continue;
      std::string_view in = std::string_view(l).substr(i + 3, e - i - 3);
      size_t bar = in.find('|');
      std::string_view file = in.substr(0, bar), opt = bar == string::npos ? std::string_view() : in.substr(bar + 1);
      if (!file.empty() && file.back() == '\\') file.remove_suffix(1);  // (in a table: \|)
      while (!file.empty() && file[0] == ' ') file.remove_prefix(1);
      file = RTrim(file);
      wstring w = Widen(file);
      if (file.empty() || file.find_first_of("<>") != string::npos || (!IsImagePath(w) && PathExt(w) != L"svg")) continue;
      string mark, alt(file);
      if (!opt.empty() && !size(opt, true, mark)) alt = string(opt);
      for (size_t k = 0; (k = alt.find_first_of("[]", k)) != string::npos; k += 2) alt.insert(k, 1, '\\');
      rep = "![" + alt + "](<" + string(file) + mark + ">)";
      end = e + 2;
    } else {
      size_t p = i + 2;
      int depth = 1;
      for (; p < l.size(); p++) {
        if (l[p] == '\\') p++;
        else if (l[p] == '[') depth++;
        else if (l[p] == ']' && !--depth) break;
      }
      if (p + 1 >= l.size() || l[p + 1] != '(') continue;
      size_t a = p + 2, e = a;
      for (depth = 1; e < l.size(); e++) {
        if (l[e] == '(') depth++;
        else if (l[e] == ')' && !--depth) break;
      }
      if (e >= l.size()) continue;
      std::string_view in = RTrim(std::string_view(l).substr(a, e - a));
      while (!in.empty() && in[0] == ' ') in.remove_prefix(1);
      if (in.empty() || in.find_first_of("<>") != string::npos) continue;
      string title, mark;
      if (char q = in.back(); q == '"' || q == '\'')
        if (size_t o = in.find(string(" ") + q); o != string::npos && o + 2 < in.size()) {
          title = string(in.substr(o));
          in = RTrim(in.substr(0, o));
        }
      if (size_t o = in.rfind(" ="); o != string::npos && size(in.substr(o + 2), false, mark)) in = RTrim(in.substr(0, o));
      if (in.empty() || (mark.empty() && in.find_first_of(" \t") == string::npos)) continue;  // (well-formed as it is)
      rep = l.substr(i, a - i) + "<" + string(in) + mark + ">" + title + ")";
      end = e + 1;
    }
    l.replace(i, end - i, rep);
    i += rep.size() - 1;
    changed = true;
  }
  return changed;
}

// Is there an image for ImageSyntax anywhere? (Without: the text is not split into lines for it.)
bool OddImages(const string& in) {
  for (size_t i = 0; (i = in.find("![", i)) != string::npos;) {
    size_t e = std::min(in.find('\n', i), in.size());
    if (i + 2 < in.size() && in[i + 2] == '[') return true;
    size_t p = in.find("](", i);
    if (p < e) {
      size_t c = in.find_first_not_of(' ', p + 2);
      if (c < e && in[c] != '<' && in.find_first_of(" \t", c) < std::min(in.find(')', c), e)) return true;
    }
    i += 2;
  }
  return false;
}
}  // namespace mathpre

bool MathPrepass(const string& in, string& out) {
  using namespace mathpre;
  if (in.find("\\(") == string::npos && in.find("\\[") == string::npos && in.find("$$") == string::npos && !OddImages(in)) return false;
  std::vector<string> lines;
  for (size_t a = 0;;) {
    size_t e = in.find('\n', a);
    lines.emplace_back(in, a, e == string::npos ? string::npos : e - a);
    if (e == string::npos) break;
    a = e + 1;
  }
  bool changed = false, fence = false;
  char fenceCh = 0;
  size_t fenceLen = 0;
  // indented code (4+ spaces after a blank line, to the next less indented line; not in a list, where such lines are
  // the item's paragraphs): left alone like fences
  bool indCode = false, listCtx = false, prevBlank = true;
  for (size_t i = 0; i < lines.size(); i++) {
    string& l = lines[i];
    int q, ws;
    size_t pre = Prefix(l, q, ws);
    std::string_view rest = RTrim(std::string_view(l).substr(pre));
    bool blank = rest.empty();
    if (!fence) {
      bool code = !blank && ws >= 4 && q == 0 && pre == (size_t)ws && !listCtx && (indCode || prevBlank);
      if (!blank) indCode = code;
      if (!code) {
        if (ListItem(rest)) listCtx = true;
        else if (!blank && ws < 2 && (prevBlank || rest[0] == '#')) listCtx = false;
      }
    }
    prevBlank = blank;
    if (IsFence(rest) && !indCode) {  // code fences: toggled (the closing fence: the same character, at least as long, alone)
      size_t n = 0;
      while (n < rest.size() && rest[n] == rest[0]) n++;
      if (!fence) fence = true, fenceCh = rest[0], fenceLen = n;
      else if (rest[0] == fenceCh && n >= fenceLen && n == rest.size()) fence = false;
      continue;
    }
    if (fence || indCode || blank) continue;
    // a display block: $$ / \[ opening a line, its closer at the end of a later line
    bool dollars = rest.substr(0, 2) == "$$", bracket = rest.substr(0, 2) == "\\[";
    if (dollars || bracket) {
      std::string_view head = rest.substr(2);
      const char* closer = dollars ? "$$" : "\\]";
      size_t inLine = head.find(closer);
      while (bracket && inLine != string::npos && Escaped(head, inLine)) inLine = head.find(closer, inLine + 2);
      if (inLine == string::npos && (dollars || head.empty() || Mathy(head))) {
        size_t j = i + 1, found = 0;
        for (; j < lines.size() && j <= i + 300; j++) {
          int q2, ws2;
          size_t pre2 = Prefix(lines[j], q2, ws2);
          std::string_view r2 = RTrim(std::string_view(lines[j]).substr(pre2));
          if (r2.empty() || q2 != q || ws2 < std::min(ws, 3) || IsFence(r2)) break;  // (the block would end there)
          if (r2.size() >= 2 && r2.substr(r2.size() - 2) == closer && !(bracket && Escaped(r2, r2.size() - 2))) {
            if (r2.substr(0, r2.size() - 2).find(dollars ? "$$" : "\\[") != string::npos) break;
            found = j;
            break;
          }
          if (r2.find(dollars ? "$$" : "\\[") != string::npos) break;
        }
        if (found) {
          std::string_view cl = RTrim(std::string_view(lines[found]).substr(Prefix(lines[found], q, ws)));
          string tail(RTrim(cl.substr(0, cl.size() - 2)));
          string headS(RTrim(head));
          while (!headS.empty() && (headS[0] == ' ' || headS[0] == '\t')) headS.erase(0, 1);
          bool cr = !l.empty() && l.back() == '\r';
          string prefix = l.substr(0, pre);
          l = prefix + "~~~glance-math";
          if (!headS.empty() || !tail.empty()) l += " " + Hex(headS) + " " + Hex(tail);
          if (cr) l += '\r';
          string& c = lines[found];
          bool cr2 = !c.empty() && c.back() == '\r';
          c = prefix + "~~~" + (cr2 ? "\r" : "");
          changed = true;
          i = found;
          continue;
        }
      }
    }
    // inline \( … \) and \[ … \]
    changed |= InlineDelims(l);
    changed |= ImageSyntax(l);
  }
  if (!changed) return false;
  out.clear();
  out.reserve(in.size() + 64);
  for (size_t i = 0; i < lines.size(); i++) {
    if (i) out += '\n';
    out += lines[i];
  }
  return true;
}

// md4c over the text into blocks, with what the view needs of them (slugs, languages, estimate counts, hashes).
// Any thread. dir: the document's folder ("" when unsaved), root: the workspace folder.
std::unique_ptr<MdParsed> ParseMarkdown(const string& source, const wstring& dir, const wstring& root) {
  auto out = std::make_unique<MdParsed>();
  auto& blocks = out->blocks;
  string pre;
  const string& text = MathPrepass(source, pre) ? pre : source;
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
  parser.flags = MD_DIALECT_GITHUB | MD_FLAG_LATEXMATHSPANS;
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
  if (rest.size() > 2000) StartJob([r = std::make_shared<decltype(rest)>(std::move(rest))] { r->clear(); }, kNoMemQuiet);
}
}  // namespace

MarkdownView::MarkdownView() : alive_(std::make_shared<int>(0)) {
  mdnet::Init();
  imgListen_ = mdimg::Listen([this](const wstring& p) { ImageChanged(p); });
}
MarkdownView::~MarkdownView() {
  if ((zv_ && zv_->hoverBtn >= 0) || !hoverLink_.empty()) HideTip();  // (its tooltip is up: the group closed under the mouse)
  mdimg::Unlisten(imgListen_);
  TargetGone(Target());
}

void MarkdownView::SetDoc(DocPtr preview) {
  if (!preview) TargetGone(Target());  // (the preview closed: its images and brushes are not kept on the GPU for it)
  doc_ = std::move(preview);
  text_.reset();
  parseSeq_++;  // (a parse for another document is dropped)
  parsing_ = reparse_ = false;
  pendingLine_ = -1;
  pendingHeading_ = false;
  scroll_ = 0;
  ZoomClose();  // (the zoom viewer shows a diagram / image of the old document; its tooltip and mouse capture go too)
  hoverImg_ = jumpLine_ = -1;
  outlineScroll_ = -1;
  DisposeBlocks(blocks_);
  units_.clear();
  imgRefs_.clear();
  mmdBlocks_.clear();
  liveCount_ = 0;
  selA_ = selB_ = {};
  partial_ = false;
  findOn_ = false;  // (another document: the group closes its find bar)
  FindReset();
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
  if (text_ && *text_ == t && (!blocks_.empty() || parsing_) && parsedAll_) return;
  parsedAll_ = true;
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

void MarkdownView::Reparse() {
  text_.reset();
  Refresh();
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
  StartJob([this, seq, dir, root, text, alive] {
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
  }, [this, seq, alive] {
    if (alive.expired() || seq != parseSeq_) return;
    parsing_ = reparse_ = false;
    parsedAll_ = false;  // (what is shown is of an earlier text, or its start: made anew at the next look)
    TellNoMemory(L"预览没有完成");
  });
}

// Puts a parse result in place of the blocks. Blocks whose content did not change are kept (with their measured
// heights and layouts); the scroll position stays.
void MarkdownView::Install(MdParsed& p, bool partial) {
  // find: the current match's block, the text in it and the offset (searched again from there below)
  MdBlock* findB = nullptr;
  int findSub = 0, findLine = 0, findNew = -1;
  uint32_t findOff = 0;
  bool findWasPartial = partial_;  // (searched only the start: the first match found in the rest is shown)
  if (findOn_ && curHit_ >= 0 && curHit_ < (int)hits_.size()) {
    const Unit& u = units_[hits_[curHit_].unit];
    findB = u.b, findLine = u.b->srcLine, findOff = hits_[curHit_].a;
    int first = u.b->body.unit;
    if (u.b->type == MdBlock::Table)
      for (auto& r : u.b->cells)
        if (!r.empty()) {
          first = r[0].unit;
          break;
        }
    findSub = std::max(0, hits_[curHit_].unit - first);
  }
  std::unordered_multimap<uint64_t, size_t> old;
  old.reserve(blocks_.size());
  for (size_t i = 0; i < blocks_.size(); i++) old.emplace(blocks_[i]->hash, i);
  int jumpNew = -1;  // the outline's heading (ScrollToHeadingLine) at its new line when it was kept, else forgotten
  for (auto& nb : p.blocks) {
    auto it = old.find(nb->hash);
    if (it == old.end()) continue;
    std::unique_ptr<MdBlock>& ob = blocks_[it->second];
    old.erase(it);
    if (ob.get() == findB) findNew = nb->index;  // (kept: the same text)
    if (jumpLine_ >= 0 && ob->type == MdBlock::Heading && ob->srcLine == jumpLine_) jumpNew = nb->srcLine;
    ob->index = nb->index;
    ob->srcLine = nb->srcLine;
    ob->slug = nb->slug;
    std::swap(nb, ob);  // (the new copy goes with the old blocks)
  }
  jumpLine_ = jumpNew;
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
  hoverCode_ = copiedCode_ = copiedImage_ = hoverHeading_ = hoverImg_ = -1;
  outlineScroll_ = -1;  // (the outline looks at the headings again)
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
    bool heading = pendingHeading_;
    pendingLine_ = -1;
    pendingHeading_ = false;
    if (heading) ScrollToHeadingLine(line);
    else ScrollToSourceLine(line);
  }
  if (zv_) ZoomFollow();  // the zoom viewer's diagram / image: followed, or closed when it is gone
  // find: the old matches point into the old texts; searched again, the current match near the one before (the same
  // block when it was kept, else the block at its source line), without scrolling (but for the first match found
  // when only the start of the text had been searched)
  FindReset();
  if (findOn_) {
    TextPos o = FindOrigin();
    if (findB) {
      int bi = findNew;
      if (bi < 0)
        bi = (int)(std::partition_point(blocks_.begin(), blocks_.end(), [&](const std::unique_ptr<MdBlock>& b) { return b->srcLine < findLine; }) -
                   blocks_.begin());
      int u = (int)(std::partition_point(units_.begin(), units_.end(), [&](const Unit& x) { return x.b->index < bi; }) - units_.begin());
      if (u < (int)units_.size()) {
        o = {u, 0};
        if (findNew >= 0 && u + findSub < (int)units_.size() && units_[u + findSub].b == units_[u].b)
          o = {u + findSub, std::min<uint32_t>(findOff, (uint32_t)units_[u + findSub].t->text.size())};
      } else if (!units_.empty())
        o = {(int)units_.size() - 1, 0};
    }
    FindStart(o, findWasPartial && !findB);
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
  InlineBox(float w, float h, float baseline = -1) : w_(w), h_(h), b_(baseline < 0 ? h : baseline) {}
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
    m->baseline = b_;  // (an image sits on the line's baseline; a formula on its own)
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
  float w_, h_, b_;
};

// The size of a loaded image, never wider than the text
void FitImage(const MdImg& im, const mdimg::Info& info, float avail, float s, float& w, float& h) {
  avail = std::max(avail, 24.f);
  float full = avail < 50000 ? avail : 300 * s;  // (a table measuring its columns' natural width: CSS's default object size)
  w = std::max(1, info.w) * s, h = std::max(1, info.h) * s;
  float aw = im.attrW < 0 ? full * -im.attrW : im.attrW * s, ah = im.attrH * s;
  if (aw > 0 && ah > 0) w = aw, h = ah;
  else if (aw > 0) h = h * aw / w, w = aw;
  else if (ah > 0) w = w * ah / h, h = ah;
  else if (info.ratioOnly) h = h * full / w, w = full;  // an SVG of no size of its own fills the width, as in a browser
  w *= im.attrZoom, h *= im.attrZoom;
  if (w > avail) h = h * avail / w, w = avail;
  w = std::max(1.f, w), h = std::max(1.f, h);
}

// What a placeholder calls an image: the start of a data: URI only
wstring SrcName(const MdImg& im) {
  if (IStarts(im.src, L"data:")) return L"内嵌图片 (data:)";
  return im.src.size() > 300 ? im.src.substr(0, 300) + L"…" : im.src;
}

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
    placeholder(!Trim(im.alt).empty() ? Trim(im.alt) : SrcName(im));
    return;
  }
  if (im.path.empty()) {
    im.kind = MdImg::Missing;
    placeholder(L"无法定位图片: " + SrcName(im));
    return;
  }
  mdimg::Info info = mdimg::Query(im.path);
  im.natW = info.w, im.natH = info.h;
  switch (info.st) {
    case mdimg::St::Loading:
      im.kind = MdImg::Loading;
      placeholder(!Trim(im.alt).empty() ? Trim(im.alt) : mdnet::IsCachePath(im.path) ? SrcName(im) : PathName(im.path));
      return;
    case mdimg::St::Missing:
      im.kind = MdImg::Missing;
      placeholder(L"图片不存在: " + im.src);
      return;
    case mdimg::St::Error:
      im.kind = MdImg::Error;
      placeholder(L"无法显示图片: " + SrcName(im) + (info.err.empty() ? L"" : L" (" + info.err + L")"));
      return;
    default: break;
  }
  im.kind = MdImg::Ready;
  im.label.clear();
  FitImage(im, info, avail, s, im.w, im.h);
}
}  // namespace

static float XHeight();
static void UiAscDesc(float& ascent, float& descent);
static void LayoutMaths(MdText& t, float fontSize, float width);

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
  if (!t.maths.empty()) LayoutMaths(t, fmt->GetFontSize(), width);
  DWRITE_TEXT_METRICS m{};
  t.layout->GetMetrics(&m);
  t.w = m.widthIncludingTrailingWhitespace;
  t.h = m.height;
}

// ---- math: formulas as inline objects
// Formulas are made at the text's size times the ratio of x-heights (so that letters match the text's), and scaled
// down when wider than the column: a display formula is shown whole (as diagrams are), its TeX is what a copy gives.
constexpr float kMathPad = 0.3f;  // above and below a display block (em)

static void LayoutMaths(MdText& t, float fontSize, float width) {
  DWRITE_LINE_SPACING_METHOD method = DWRITE_LINE_SPACING_METHOD_DEFAULT;
  FLOAT spacing = 0, baseF = 0;
  t.layout->GetLineSpacing(&method, &spacing, &baseF);
  bool block = std::any_of(t.maths.begin(), t.maths.end(), [](const MdMath& m) { return m.block; });
  if (block) {  // (its one line takes the formula's height)
    t.layout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_DEFAULT, 0, 0);
    method = DWRITE_LINE_SPACING_METHOD_DEFAULT;
  }
  float ms = texmath::MathSize(fontSize, XHeight());
  float avail = std::max(20.f, width);
  for (auto& m : t.maths) {
    if (m.pos >= t.text.size()) continue;
    m.f = texmath::Get(m.src, ms, m.display);
    texmath::Metrics mm = texmath::Measure(*m.f);
    float fh = mm.ascent + mm.descent;
    float objBase, objH;
    if (m.block) {
      float pad = kMathPad * ms, gap = mm.tagW > 0 ? mm.tagW + ms : 0;
      float need = mm.w + 2 * gap;  // (centred, clear of the tag at the right)
      m.scale = need > avail && need > 0 ? avail / need : 1.f;
      m.w = avail;
      m.h = fh * m.scale + 2 * pad;
      m.asc = pad + mm.ascent * m.scale;
      m.ox = std::max(0.f, (avail - mm.w * m.scale) / 2);
      objBase = m.asc, objH = m.h;
    } else {
      m.scale = mm.w > avail && avail < 50000 && mm.w > 0 ? avail / mm.w : 1.f;
      m.w = mm.w * m.scale;
      m.h = fh * m.scale;
      m.asc = mm.ascent * m.scale;
      m.ox = 0;
      objBase = m.asc, objH = m.h;
      // proportional line spacing scales the line's baseline too (0.8): a tall formula reports room above it so
      // that it stays clear of the line above
      if (method == DWRITE_LINE_SPACING_METHOD_PROPORTIONAL && baseF > 0.3f && baseF < 1) objBase = m.asc / baseF;
      // at least the text's own ascent and descent: a line (a table cell) holding only a formula keeps the text's baseline
      float ta = 0, td = 0;
      UiAscDesc(ta, td);
      objBase = std::max(objBase, ta * fontSize);
      objH = objBase + std::max(m.h - m.asc, td * fontSize);
    }
    ComPtr<IDWriteInlineObject> box;
    box.Attach(new InlineBox(m.w, objH, objBase));
    DWRITE_TEXT_RANGE rg{m.pos, 1};
    t.layout->SetInlineObject(box.Get(), rg);
    t.layout->SetUnderline(FALSE, rg);
    t.layout->SetStrikethrough(FALSE, rg);
  }
}

// The UI font's x-height, as a fraction of its size (list bullets centre on it); its ascent and descent (formulas).
static float g_uiAscent = 1.0f, g_uiDescent = 0.25f;
static void UiAscDesc(float& ascent, float& descent) {
  XHeight();
  ascent = g_uiAscent, descent = g_uiDescent;
}
static float XHeight() {
  static wstring family;
  static float ratio = 0.5f;
  if (family == gfx::UiFont()) return ratio;
  family = gfx::UiFont();
  ratio = 0.5f;
  g_uiAscent = 1.0f, g_uiDescent = 0.25f;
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
    if (m.designUnitsPerEm) {
      g_uiAscent = std::clamp((float)m.ascent / m.designUnitsPerEm, 0.5f, 1.5f);
      g_uiDescent = std::clamp((float)m.descent / m.designUnitsPerEm, 0.1f, 0.6f);
    }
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
  float w, h;
  FitImage(im, info, avail, s, w, h);
  return h;
}

float TextWithImages(const MdText& t, const MdFontMet& m, float avail, float s) {
  float h = TextHeight(t, m, avail);
  for (auto& im : t.imgs) h += std::max(0.f, ImageHeight(im, avail, s) - m.line);
  if (!t.maths.empty()) {  // tall formulas (fractions, matrices) make their lines taller: the tallest counts
    float fs = m.line / 1.73f, extra = 0;  // (the text's size, from its line height)
    for (auto& mt : t.maths) {
      float w, h2;
      texmath::Estimate(mt.src, mt.display, texmath::MathSize(fs, XHeight()), w, h2);
      if (mt.block) {
        if (w > avail && w > 0) h2 *= avail / w;
        extra = std::max(extra, h2 + 2 * kMathPad * fs - m.first);
      } else extra = std::max(extra, h2 * 1.3f - m.line);
    }
    h += extra;
  }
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
  float W0 = LayW();
  if (W0 < 50 || !ctx_) return;
  float pad = 26 * s;
  float contentW = std::min(W0 - pad * 2 - 12, 900.f * s);
  float left = std::max(pad, (W0 - 12 - contentW) / 2);
  double y = pad * 0.6f;
  if (printW_ > 0) contentW = printW_, left = 0, y = 0;  // (a print job: the page's column)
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
      if ((b.type == MdBlock::Math || prev->type == MdBlock::Math) && listy) gap = 8 * s;  // (formulas pad themselves)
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
  for (auto& m : b.body.maths) m.f.reset();
  for (auto& r : b.cells)
    for (auto& c : r) {
      c.layout.Reset();
      for (auto& m : c.maths) m.f.reset();
    }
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
  if (printW_ > 0) return;  // (a print job's view is laid out by PrintStep, in slices)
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

// A render target of this view is let go (or the view itself, ~MarkdownView): the brushes and images made for it are
// not kept alive until another view draws.
void MarkdownView::TargetGone(ID2D1RenderTarget* rt) {
  if (!rt) return;
  if (g_brushRT.Get() == rt) {
    g_brushes.clear();
    g_brushRT.Reset();
    g_synStamp++;  // (layouts hold brushes of it: they take their colours again)
  }
  if (zv_ && zv_->bmpRt == rt) {  // (the zoom viewer's full-resolution bitmap)
    zv_->bmp.Reset();
    zv_->bmpRt = nullptr;
  }
  mdimg::ReleaseTarget(rt);
}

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

// ---------------------------------------------------------------- Mermaid diagrams as images
static bool Inside(const D2D1_RECT_F& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

bool MarkdownView::DiagramButtons(const MdBlock& b, D2D1_RECT_F& image, D2D1_RECT_F& more) {
  float x, y, w, h;
  if (!b.mmd || !b.mmd->Drawn() || !CopyButtonRect(b, x, y, w, h)) return false;
  float s = Scale();
  IDWriteTextFormat* f = SmallFormat(s);
  float mw = h, iw = std::max(gfx::TextWidth(L"复制图片", f), gfx::TextWidth(L"已复制", f)) + 32 * s;
  more = {x - 4 * s - mw, y, x - 4 * s, y + h};
  image = {more.left - 4 * s - iw, y, more.left - 4 * s, y + h};
  return image.left >= b.x;  // (a narrow diagram: the copy button only; the context menu has the rest)
}

static bool ImageBox(IDWriteTextLayout* l, uint32_t pos, float h, float& ox, float& oy);

// "放大" left of "复制图片" (when it fits; a double click and the context menu open the viewer too)
bool MarkdownView::ZoomButtonRect(const MdBlock& b, D2D1_RECT_F& r) {
  D2D1_RECT_F ir, mr;
  if (!DiagramButtons(b, ir, mr)) return false;
  float s = Scale();
  float zw = gfx::TextWidth(L"放大", SmallFormat(s)) + 32 * s;
  r = {ir.left - 4 * s - zw, ir.top, ir.left - 4 * s, ir.bottom};
  return r.left >= b.x;
}

// A hovered image's "放大" button: at its top right corner, when the image is loaded and large enough to hold it
bool MarkdownView::ImageZoomButton(int ref, D2D1_RECT_F& r) {
  if (ref < 0 || ref >= (int)imgRefs_.size()) return false;
  const ImgRef& ir = imgRefs_[ref];
  const MdImg& im = ir.t->imgs[ir.i];
  float s = Scale();
  if (im.kind != MdImg::Ready || im.w < 64 * s || im.h < 40 * s || ir.t->unit < 0 || !ir.b->live || ir.b->measGen != gen_ ||
      !ir.t->layout)
    return false;
  float ox, oy;
  if (im.pos >= ir.t->text.size() || !ImageBox(ir.t->layout.Get(), im.pos, im.h, ox, oy)) return false;
  UnitGeo g = Geo(units_[ir.t->unit]);
  float x = g.x + ox, y = (float)(g.y - scroll_) + oy, bs = 26 * s;
  r = {x + im.w - 6 * s - bs, y + 6 * s, x + im.w - 6 * s, y + 6 * s + bs};
  return true;
}

int MarkdownView::ImageAt(float x, float y, D2D1_RECT_F* box) {
  double yy = y + scroll_;
  for (int i = UnitAt(yy); i < (int)units_.size(); i++) {
    const Unit& u = units_[i];
    UnitGeo g = Geo(u);
    if (g.top > yy) break;
    MdText& t = *u.t;
    if (t.imgs.empty() || !u.b->live || u.b->measGen != gen_ || !t.layout) continue;
    for (size_t k = 0; k < t.imgs.size(); k++) {
      const MdImg& im = t.imgs[k];
      float ox, oy;
      if (im.pos >= t.text.size() || !ImageBox(t.layout.Get(), im.pos, im.h, ox, oy)) continue;
      float ix = g.x + ox, iy = (float)(g.y - scroll_) + oy;
      if (x < ix || x >= ix + im.w || y < iy || y >= iy + im.h) continue;
      for (int r = 0; r < (int)imgRefs_.size(); r++)
        if (imgRefs_[r].t == &t && imgRefs_[r].i == (int)k) {
          if (box) *box = {ix, iy, ix + im.w, iy + im.h};
          return r;
        }
    }
  }
  return -1;
}

// ---------------------------------------------------------------- the zoom viewer: opening it, following the document
bool MarkdownView::ZoomBlock(int block) {
  if (block < 0 || block >= (int)blocks_.size() || !blocks_[block]->mmd || !blocks_[block]->mmd->Drawn()) return false;
  MdBlock& b = *blocks_[block];
  auto z = std::make_unique<MdZoom>();
  z->kind = MdZoom::Diagram;
  z->key = &b;
  z->block = block;
  z->srcLine = b.srcLine;
  z->count = (int)mmdBlocks_.size();
  z->ordinal = (int)(std::find(mmdBlocks_.begin(), mmdBlocks_.end(), block) - mmdBlocks_.begin());
  z->code = b.body.text;
  float s = Scale();
  z->bodyFs = ctx_ ? ctx_->body : 14.5f * s;  // (the sizes the preview built it at: its build is shared)
  z->codeFs = ctx_ ? ctx_->code : 13 * s;
  z->s = s;
  z->d = b.mmd->Shown();
  z->title = z->count > 1 ? Format(L"Mermaid 图表 %d / %d", z->ordinal + 1, z->count) : wstring(L"Mermaid 图表");
  selecting_ = false;
  Capture(false);
  HideTip();
  hoverLink_.clear();
  zv_ = std::move(z);
  SetTimer(hwnd, TIMER_ZOOMHINT, 6000, nullptr);
  ZoomUpdate();
  Focus();
  Invalidate();
  return true;
}

// The URL of a network image ("" for others)
static wstring ImageUrl(const MdImg& im) {
  if (!IsRemoteSrc(im.src) || IStarts(im.src, L"data:")) return {};
  return IStarts(im.src, L"//") ? L"https:" + im.src : im.src;
}

bool MarkdownView::ZoomImage(int ref) {
  if (ref < 0 || ref >= (int)imgRefs_.size()) return false;
  const ImgRef& r = imgRefs_[ref];
  const MdImg& im = r.t->imgs[r.i];
  if (im.kind != MdImg::Ready || im.path.empty()) return false;
  auto z = std::make_unique<MdZoom>();
  z->kind = MdZoom::Image;
  z->key = r.b;
  z->block = r.b->index;
  z->srcLine = r.b->srcLine;
  z->path = im.path;
  if (mdnet::IsCachePath(im.path)) z->url = IStarts(im.src, L"data:") ? L"data:" : ImageUrl(im);
  z->imgIndex = r.i;
  z->title = PathName(im.path);
  if (!z->url.empty()) {  // (the name in the URL)
    wstring u = z->url.substr(0, z->url.find_first_of(L"?#"));
    z->title = z->url == L"data:" ? L"内嵌图片" : PercentDecode(u.substr(u.rfind(L'/') + 1));
    if (z->title.empty()) z->title = z->url;
  }
  selecting_ = false;
  Capture(false);
  HideTip();
  hoverLink_.clear();
  zv_ = std::move(z);
  SetTimer(hwnd, TIMER_ZOOMHINT, 6000, nullptr);
  ZoomDecode();
  Focus();
  Invalidate();
  return true;
}

void MarkdownView::ZoomFollow() {
  MdZoom& z = *zv_;
  if (z.kind == MdZoom::Image) {  // the same file: in the same block if it is still there, else the first
    int found = -1;
    for (int r = 0; r < (int)imgRefs_.size(); r++) {
      const ImgRef& ir = imgRefs_[r];
      if (!IEq(ir.t->imgs[ir.i].path, z.path)) continue;
      if (found < 0 || (ir.b == z.key && imgRefs_[found].b != z.key)) found = r;
    }
    if (found < 0) {
      ZoomClose();
      if (g_wb) g_wb->Notify(L"放大查看的图片已不在文档中");
      return;
    }
    z.key = imgRefs_[found].b;
    z.block = imgRefs_[found].b->index;
    z.srcLine = imgRefs_[found].b->srcLine;
    return;
  }
  // a diagram: its block when it was kept (unchanged), else the one in its place (edited: as many diagrams as before)
  MdBlock* nb = nullptr;
  for (int i : mmdBlocks_)
    if (blocks_[i].get() == z.key && blocks_[i]->body.text == z.code) nb = blocks_[i].get();
  if (!nb && (int)mmdBlocks_.size() == z.count && z.ordinal < z.count) nb = blocks_[mmdBlocks_[z.ordinal]].get();
  if (!nb) {
    ZoomClose();
    if (g_wb) g_wb->Notify(L"放大查看的图表已不在文档中");
    return;
  }
  z.key = nb;
  z.block = nb->index;
  z.srcLine = nb->srcLine;
  z.count = (int)mmdBlocks_.size();
  z.ordinal = (int)(std::find(mmdBlocks_.begin(), mmdBlocks_.end(), nb->index) - mmdBlocks_.begin());
  z.title = z.count > 1 ? Format(L"Mermaid 图表 %d / %d", z.ordinal + 1, z.count) : wstring(L"Mermaid 图表");
  if (nb->body.text != z.code) {  // edited: drawn again (the last good drawing stays while it builds / on errors)
    z.code = nb->body.text;
    z.laid = false;
    ZoomUpdate();
  }
  Invalidate();
}

wstring MarkdownView::DiagramAction(int block, int action, const wstring& path, float scale) {
  if (block < 0 || block >= (int)blocks_.size() || !blocks_[block]->mmd) return L"error: not a diagram";
  const MdBlock& b = *blocks_[block];
  if (action == mermaid::ExCopySource) {
    Copy(b.body.text);
    if (g_wb) g_wb->Notify(L"已复制 Mermaid 源码");
    return L"ok";
  }
  // the file name when the diagram has no title: the .mmd's name, else "diagram-N" (N: the Nth diagram here)
  DocPtr src = doc_ ? doc_->source.lock() : nullptr;
  wstring hint, dir;
  if (src && !src->path.empty()) {
    dir = PathParent(src->path);
    if (mermaid::IsMermaidPath(src->path)) {
      hint = PathName(src->path);
      if (size_t dot = hint.rfind(L'.'); dot != wstring::npos && dot > 0) hint.resize(dot);
    }
  }
  if (hint.empty()) {
    int n = 0;
    for (int i = 0; i <= block; i++) n += blocks_[i]->mmd != nullptr;
    hint = Format(L"diagram-%d", n);
  }
  bool ok = false;
  wstring msg = mermaid::Export(action, b.body.text, hint, dir, hwnd, path, scale > 0 ? scale : mermaid::kExportScale, &ok);
  if (ok && action == mermaid::ExCopyImage) {
    copiedImage_ = block;
    if (hwnd) SetTimer(hwnd, TIMER_COPIED, 1500, nullptr);
    Invalidate();
  }
  if (!msg.empty() && g_wb) g_wb->Notify(msg, ok ? 0 : 2);
  return (ok ? L"ok " : msg.empty() ? L"cancelled" : L"error ") + msg;
}

// tests (`view markdown menu x y`): the menu's items ("id text", "-" for separators) instead of opening it (destroyed)
bool MarkdownView::ProbeMenu(HMENU m) {
  if (!menuProbe_) return false;
  for (int i = 0, n = GetMenuItemCount(m); i < n; i++) {
    wchar_t t[128] = {};
    MENUITEMINFOW mi{sizeof(mi)};
    mi.fMask = MIIM_ID | MIIM_FTYPE | MIIM_STATE | MIIM_STRING;
    mi.dwTypeData = t;
    mi.cch = 127;
    GetMenuItemInfoW(m, i, TRUE, &mi);
    if (mi.fType & MFT_SEPARATOR) *menuProbe_ += L"-\n";
    else *menuProbe_ += Format(L"%u %s%s\n", mi.wID, t, (mi.fState & MFS_GRAYED) ? L" (disabled)" : L"");
  }
  DestroyMenu(m);
  return true;
}

void MarkdownView::DiagramMenu(int block, float x, float y) {
  HMENU m = CreatePopupMenu();
  mermaid::AppendExportItems(m, 10);
  if (ProbeMenu(m)) return;
  POINT p{Px(x), Px(y)};
  ClientToScreen(hwnd, &p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd >= 10 && cmd <= 13) DiagramAction(block, cmd - 9);
}

// ---------------------------------------------------------------- painting
// Find matches in a text (find in the preview): drawn over the selection and inline code, under the glyphs.
struct MdHitSpan {
  const MdFindHit* p = nullptr;
  int n = 0, cur = -1;  // cur: the current match's index in p (-1: not in this text)
  D2D1_COLOR_F col{}, curCol{}, curLine{};
};

static void DrawHits(Canvas& c, MdText& t, float x, float y, const MdHitSpan& hs) {
  std::vector<DWRITE_HIT_TEST_METRICS> hm;
  for (int k = 0; k < hs.n; k++) {
    const MdFindHit& h = hs.p[k];
    if (h.a >= t.text.size() || h.b <= h.a) continue;
    UINT32 n = 0;
    t.layout->HitTestTextRange(h.a, h.b - h.a, x, y, nullptr, 0, &n);
    hm.resize(n);
    if (!n || FAILED(t.layout->HitTestTextRange(h.a, h.b - h.a, x, y, hm.data(), n, &n))) continue;
    for (UINT32 j = 0; j < n; j++) {
      const auto& m = hm[j];
      float w = std::max(m.width, 2.f);
      if (k == hs.cur) {
        c.Fill(m.left, m.top, w, m.height, hs.curCol);
        c.Stroke(m.left + 0.5f, m.top + 0.5f, w - 1, m.height - 1, hs.curLine);
      } else c.Fill(m.left, m.top, w, m.height, hs.col);
    }
  }
}

static void DrawText(Canvas& c, MdText& t, float x, float y, D2D1_COLOR_F fg, D2D1_COLOR_F link, D2D1_COLOR_F codeBg,
                     uint32_t selA = 0, uint32_t selB = 0, D2D1_COLOR_F selCol = {}, const MdHitSpan* hits = nullptr) {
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
  if (hits && hits->n) DrawHits(c, t, x, y, *hits);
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
    if (iy > paintH_ || iy + im.h < 0) continue;
    bool drawn = im.kind == MdImg::Ready && mdimg::Draw(c.rt, im.path, D2D1::RectF(ix, iy, ix + im.w, iy + im.h));
    if (im.kind == MdImg::Ready && !drawn) {  // (being decoded again)
      c.Fill(ix, iy, im.w, im.h, Alpha(fg, 0.05f));
      printMissed_ = true;
    }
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
    // hovered: the zoom viewer's button at the top right corner
    if (D2D1_RECT_F zr; drawn && hoverImg_ >= 0 && hoverImg_ < (int)imgRefs_.size() && imgRefs_[hoverImg_].t == &t &&
                        &t.imgs[imgRefs_[hoverImg_].i] == &im && ImageZoomButton(hoverImg_, zr)) {
      float bs = zr.right - zr.left;
      c.FillRound(zr.left, zr.top, bs, bs, 4 * s, th.dark ? Hex(0x2D2D30, 0.92f) : Hex(0xFFFFFF, 0.92f));
      c.StrokeRound(zr.left + 0.5f, zr.top + 0.5f, bs - 1, bs - 1, 4 * s, Alpha(fg, 0.25f));
      c.Icon(kIconZoomIn, zr.left + bs / 2, zr.top + bs / 2, Alpha(fg, 0.8f), gfx::Role::IconSmall);
    }
  }
}

// The formulas of a text laid out at x / y (view DIPs; viewH: the view's height), on their lines' baselines.
static void DrawMaths(Canvas& c, MdText& t, float x, float y, D2D1_COLOR_F fg, float viewH) {
  if (t.maths.empty() || !t.layout) return;
  D2D1_COLOR_F err = g_theme.dark ? Hex(0xF48771) : Hex(0xCD3131);
  for (auto& m : t.maths) {
    float ox, base;
    if (!m.f || m.pos >= t.text.size() || !ImageBox(t.layout.Get(), m.pos, 0, ox, base)) continue;
    float by = y + base;
    if (by - m.asc > viewH || by - m.asc + m.h < 0) continue;
    texmath::Draw(*m.f, c, x + ox + m.ox, by, m.scale, fg, err, m.block ? x + ox + m.w : 0);
  }
}

void MarkdownView::DrawCodeBlock(Canvas& c, MdBlock& b, float y) {
  const Theme& t = g_theme;
  float s = Scale();
  D2D1_COLOR_F fg = Hex(t.edFg), muted = Alpha(fg, 0.7f);
  if (b.mmd) {  // a diagram: the copy button (its source) while the mouse is over it, as on code
    b.mmd->Paint(c, b.x, y, b.w);
    if (hoverCode_ != b.index && copiedCode_ != b.index && copiedImage_ != b.index) return;
  } else {
    c.FillRound(b.x, y, b.w, b.h, 4 * s, t.codeBg);
    ApplySyntax(c, b);
    uint32_t sa, sb;
    SelRange(b.body, sa, sb);
    c.PushClip(b.x, y, b.w, b.h);
    MdHitSpan hs;
    HitsFor(b.body, hs);
    DrawText(c, b.body, b.x + 16 * s, y + 16 * s, b.type == MdBlock::Html ? muted : fg, t.link, t.codeBg, sa, sb,
             Hex(HasFocus() ? t.edSelection : t.edSelectionInactive), &hs);
    c.PopClip();
  }
  if (b.type != MdBlock::Code) return;
  // the language at the top right; while the mouse is over the block, a copy button there instead
  IDWriteTextFormat* f = SmallFormat(s);
  if (hoverCode_ == b.index || copiedCode_ == b.index || copiedImage_ == b.index) {
    float bx, by, bw, bh;
    CopyButtonRect(b, bx, by, bw, bh);
    bool done = copiedCode_ == b.index;
    c.FillRound(bx, by, bw, bh, 4 * s, t.dark ? Hex(0x2D2D30) : Hex(0xFFFFFF));
    c.StrokeRound(bx + 0.5f, by + 0.5f, bw - 1, bh - 1, 4 * s, Alpha(fg, 0.22f));
    c.Icon(done ? ic::Check : ic::Copy, bx + 13 * s, by + bh / 2, done ? t.gitAdded : muted, gfx::Role::IconSmall);
    c.Text(done ? L"已复制" : L"复制", bx + 24 * s, by, bw - 26 * s, bh, muted, f);
    if (D2D1_RECT_F ir, mr; DiagramButtons(b, ir, mr)) {  // a diagram: copy it as an image, the export menu
      bool img = copiedImage_ == b.index;
      for (const D2D1_RECT_F& r : {ir, mr}) {
        c.FillRound(r.left, r.top, r.right - r.left, r.bottom - r.top, 4 * s, t.dark ? Hex(0x2D2D30) : Hex(0xFFFFFF));
        c.StrokeRound(r.left + 0.5f, r.top + 0.5f, r.right - r.left - 1, r.bottom - r.top - 1, 4 * s, Alpha(fg, 0.22f));
      }
      c.Icon(img ? ic::Check : ic::FileMedia, ir.left + 13 * s, ir.top + bh / 2, img ? t.gitAdded : muted, gfx::Role::IconSmall);
      c.Text(img ? L"已复制" : L"复制图片", ir.left + 24 * s, ir.top, ir.right - ir.left - 26 * s, bh, muted, f);
      c.Icon(ic::Ellipsis, (mr.left + mr.right) / 2, mr.top + bh / 2, muted, gfx::Role::IconSmall);
      if (D2D1_RECT_F zr; ZoomButtonRect(b, zr)) {  // the zoom viewer
        c.FillRound(zr.left, zr.top, zr.right - zr.left, bh, 4 * s, t.dark ? Hex(0x2D2D30) : Hex(0xFFFFFF));
        c.StrokeRound(zr.left + 0.5f, zr.top + 0.5f, zr.right - zr.left - 1, bh - 1, 4 * s, Alpha(fg, 0.22f));
        c.Icon(kIconZoomIn, zr.left + 13 * s, zr.top + bh / 2, muted, gfx::Role::IconSmall);
        c.Text(L"放大", zr.left + 24 * s, zr.top, zr.right - zr.left - 26 * s, bh, muted, f);
      }
    }
  } else if (!b.lang.empty()) {
    c.Text(b.lang, b.x + 8 * s, y + 2 * s, b.w - 18 * s, 14 * s, Alpha(fg, 0.45f), f, DWRITE_TEXT_ALIGNMENT_TRAILING);
  }
}

// The blocks in [scroll, scroll + viewH) of the document, at y - scroll (the view, or a printed page).
void MarkdownView::PaintBlocks(Canvas& c, double scroll, float viewH) {
  const Theme& t = g_theme;
  D2D1_COLOR_F fg = Hex(t.edFg);
  float s = Scale();
  D2D1_COLOR_F muted = Alpha(fg, 0.7f);
  D2D1_COLOR_F selCol = Hex(HasFocus() ? t.edSelection : t.edSelectionInactive);
  uint32_t sa, sb;
  MdHitSpan hs;  // find matches of the text being drawn
  paintH_ = viewH;
  for (int bi = FirstBlockAt(scroll - 40 * s); bi < (int)blocks_.size(); bi++) {
    MdBlock& b = *blocks_[bi];
    float y = (float)(b.y - scroll);
    if (y > viewH) break;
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
        HitsFor(b.body, hs);
        DrawText(c, b.body, b.x, y, fg, t.link, t.codeBg, sa, sb, selCol, &hs);
        DrawImages(c, b.body, b.x, y);
        DrawMaths(c, b.body, b.x, y, fg, viewH);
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
              HitsFor(cell, hs);
              DrawText(c, cell, rx + 13 * s, ry + 6 * s, fg, t.link, t.codeBg, sa, sb, selCol, &hs);
              DrawImages(c, cell, rx + 13 * s, ry + 6 * s);
              DrawMaths(c, cell, rx + 13 * s, ry + 6 * s, fg, viewH);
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
        HitsFor(b.body, hs);
        DrawText(c, b.body, tx, y, textCol, t.link, t.codeBg, sa, sb, selCol, &hs);
        DrawImages(c, b.body, tx, y);
        DrawMaths(c, b.body, tx, y, textCol, viewH);
        break;
      }
    }
  }
}

void MarkdownView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  D2D1_COLOR_F bg = Hex(t.edBg), fg = Hex(t.edFg);
  if (zv_) return ZoomPaint(c);  // the zoom viewer covers the document
  c.Fill(0, 0, W(), H(), bg);
  Settle();
  float s = Scale();
  D2D1_COLOR_F muted = Alpha(fg, 0.7f);
  PaintBlocks(c, scroll_, H());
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
  if (scroll_ != outlineScroll_ && g_wb && g_wb->outline) {  // the outline highlights the heading at the top
    outlineScroll_ = scroll_;
    g_wb->outline->PreviewScrolled(this);
  }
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
  if (zv_) ZoomImageChanged(path);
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
    while (a < b) {  // (images: U+FFFC, left out; formulas: their TeX)
      size_t k = t.find(L'\xFFFC', a);
      if (k == wstring::npos || k > b) k = b;
      out.append(t, a, k - a);
      if (k < b)
        for (auto& m : U.t->maths)
          if (m.pos == k) {
            out += m.delim == 0 ? L"$" + m.src + L"$" : m.delim == 1 ? L"$$" + m.src + L"$$" : L"$$\n" + m.src + L"\n$$";
            break;
          }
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
  if (onOpenFind) AppendMenuW(m, MF_STRING, 30, L"查找…\tCtrl+F");  // (find in the preview: ids 30-39)
  if (!link.empty()) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 3, L"复制链接地址");
  }
  int code = CodeBlockAt(x, y);
  int img = ImageAt(x, y);  // (the zoom viewer: ids 40-49)
  wstring imgUrl, imgReload;
  if (img >= 0) {
    const MdImg& im = imgRefs_[img].t->imgs[imgRefs_[img].i];
    imgUrl = ImageUrl(im);
    if (im.kind == MdImg::Error && !imgUrl.empty()) imgReload = im.path;
    if (im.kind != MdImg::Ready) img = -1;
  }
  if (code >= 0 && blocks_[code]->mmd && blocks_[code]->mmd->Drawn()) {  // a diagram: export it
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 40, L"放大查看\t双击");
    mermaid::AppendExportItems(m, 10);
  } else if (code >= 0)
    AppendMenuW(m, MF_STRING, 4, L"复制代码块");
  else if (img >= 0) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 40, L"放大查看\t双击");
  }
  if (!imgUrl.empty()) {
    if (img < 0) AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (!imgReload.empty()) AppendMenuW(m, MF_STRING, 5, L"重新加载图片");
    AppendMenuW(m, MF_STRING, 6, L"在浏览器中打开图片");
    AppendMenuW(m, MF_STRING, 7, L"复制图片地址");
  }
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);  // Markdown -> HTML (mdhtml.h)
  AppendMenuW(m, MF_STRING | (text_ ? 0 : MF_GRAYED), 20, HasSelection() ? L"复制为富文本 (选中内容)" : L"复制为富文本 (全文)");
  AppendMenuW(m, MF_STRING | (text_ ? 0 : MF_GRAYED), 21, L"导出为 HTML…");
  AppendMenuW(m, MF_STRING | (text_ && !blocks_.empty() ? 0 : MF_GRAYED), 22, L"打印…");  // (print.h)
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);  // the outline: the document's headings, following this view
  AppendMenuW(m, MF_STRING, 41, L"大纲 (目录)\tShift+Alt+O");
  if (ProbeMenu(m)) return;
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd == 40) {
    if (code >= 0) ZoomBlock(code);
    else ZoomImage(img);
  } else if (cmd == 41 && g_wb) g_wb->ShowSideView(SideView::Outline, false, false);
  else if (cmd == 1) CopySelection();
  else if (cmd == 2) SelectAll();
  else if (cmd == 3) Copy(link);
  else if (cmd == 4) CopyCode(code);
  else if (cmd == 5) mdimg::Reload(imgReload);
  else if (cmd == 6) OpenUrl(imgUrl);
  else if (cmd == 7) Copy(imgUrl);
  else if (cmd >= 10 && cmd <= 13) DiagramAction(code, cmd - 9);
  else if (cmd == 30 && onOpenFind) onOpenFind(FindSeed());
  else if (cmd == 20) CopyRich();
  else if (cmd == 21) ExportHtml();
  else if (cmd == 22) cmds::Run(L"file.print");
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
    pendingHeading_ = false;
    if (doc_) doc_->previewScrollLine = line;
    return;
  }
  if (blocks_.empty()) return;
  if (doc_) doc_->previewScrollLine = line;
  pendingLine_ = -1;
  pendingHeading_ = false;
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

MarkdownView::Spot MarkdownView::GetSpot() const {
  Spot p;
  p.scroll = scroll_, p.height = contentH_;
  int i = blocks_.empty() ? -1 : FirstBlockAt(scroll_);
  if (i < 0 || i >= (int)blocks_.size()) return p;
  const MdBlock& b = *blocks_[i];
  double y = b.y - b.marginTop, y2 = b.y + b.h;
  int next = b.srcLine;
  if (i + 1 < (int)blocks_.size()) next = blocks_[i + 1]->srcLine, y2 = blocks_[i + 1]->y - blocks_[i + 1]->marginTop;
  p.line = b.srcLine;
  if (y2 > y && next > b.srcLine) p.line += (int)((next - b.srcLine) * std::clamp((scroll_ - y) / (y2 - y), 0.0, 1.0));
  return p;
}

void MarkdownView::SetSpot(const Spot& p) {
  ScrollToSourceLine(p.line);
  if (parsing_ || std::abs(contentH_ - p.height) > 0.5) return;  // (laid out differently: the line is close enough)
  scroll_ = std::clamp(p.scroll, 0.0, std::max(0.0, contentH_ - H()));
  Settle();
  Invalidate();
}

void MarkdownView::Wheel(float n, bool horizontal, unsigned mods) {
  if (zv_) return ZoomWheel(n, horizontal, mods);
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

// The outline's click: the heading at that source line to the top of the view, as an #anchor link puts it there (the
// blocks around it laid out first, so that it lands exactly, in a large document too). Beyond the start of a large
// document that is still being parsed: done when the whole text is in.
bool MarkdownView::ScrollToHeadingLine(int line) {
  if (zv_) ZoomClose();
  if (parsing_ && (blocks_.empty() || (partial_ && line >= partialLines_ - 2))) {
    pendingLine_ = line;
    pendingHeading_ = true;
    if (doc_) doc_->previewScrollLine = line;
    return true;
  }
  MdBlock* h = nullptr;  // the heading at the line (else the nearest one, a line or two away)
  int best = INT_MAX;
  for (auto& bp : blocks_) {
    if (bp->type != MdBlock::Heading) continue;
    int d = std::abs(bp->srcLine - line);
    if (d < best) best = d, h = bp.get();
    if (bp->srcLine > line) break;
  }
  if (!h || best > 2) {
    ScrollToSourceLine(line);
    return false;
  }
  double off = 12 * Scale();
  scroll_ = std::clamp(h->y - off, 0.0, std::max(0.0, (double)contentH_ - H()));
  Settle(h, -off);
  jumpLine_ = h->srcLine;
  jumpScroll_ = scroll_;
  if (doc_) doc_->previewScrollLine = h->srcLine;
  Invalidate();
  return true;
}

// The heading whose section is at the top of the view: the last one starting above the view's top (give or take the
// gap ScrollToHeadingLine leaves above a heading). Right after ScrollToHeadingLine, the heading it scrolled to (near
// the end of the document it cannot reach the top).
int MarkdownView::TopHeadingLine() {
  if (blocks_.empty()) return -1;
  if (jumpLine_ >= 0 && std::abs(scroll_ - jumpScroll_) < 1) return jumpLine_;
  jumpLine_ = -1;
  double y = scroll_ + 16 * Scale();
  int i = std::min(FirstBlockAt(y), (int)blocks_.size() - 1);
  for (int k = i; k >= 0; k--) {
    const MdBlock& b = *blocks_[k];
    if (b.type == MdBlock::Heading && b.y <= y) return b.srcLine;
  }
  return -1;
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
  if (zv_) return ZoomCursor(x, y);
  if (selecting_ && Captured()) return LoadCursor(nullptr, IDC_IBEAM);
  if (vbar_.Hit(x, y)) return LoadCursor(nullptr, IDC_ARROW);
  if (D2D1_RECT_F zr; hoverImg_ >= 0 && ImageZoomButton(hoverImg_, zr) && Inside(zr, x, y)) return LoadCursor(nullptr, IDC_HAND);
  if (!LinkAt(x, y).empty() || HeadingAt(x, y) >= 0) return LoadCursor(nullptr, IDC_HAND);
  int code = CodeBlockAt(x, y);
  if (code >= 0) {
    float bx, by, bw, bh;
    if (CopyButtonRect(*blocks_[code], bx, by, bw, bh) && x >= bx && x < bx + bw && y >= by && y < by + bh)
      return LoadCursor(nullptr, IDC_HAND);
    if (D2D1_RECT_F ir, mr; DiagramButtons(*blocks_[code], ir, mr) && (Inside(ir, x, y) || Inside(mr, x, y)))
      return LoadCursor(nullptr, IDC_HAND);
    if (D2D1_RECT_F zr; ZoomButtonRect(*blocks_[code], zr) && Inside(zr, x, y)) return LoadCursor(nullptr, IDC_HAND);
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
  if (zv_) return ZoomMouseMove(x, y);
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
  int img = code >= 0 ? -1 : ImageAt(x, y);
  if (code != hoverCode_ || head != hoverHeading_ || img != hoverImg_) {
    hoverCode_ = code;
    hoverHeading_ = head;
    hoverImg_ = img;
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
  if (zv_ && zv_->hoverBtn >= 0) {
    zv_->hoverBtn = -1;
    Invalidate();
  }
  if (hoverCode_ >= 0 || hoverHeading_ >= 0 || hoverImg_ >= 0) {
    hoverCode_ = hoverHeading_ = hoverImg_ = -1;
    Invalidate();
  }
}

void MarkdownView::MouseDown(float x, float y, int b, unsigned mods, bool dbl) {
  Focus();
  if (zv_) return ZoomMouseDown(x, y, b, dbl);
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
  if (D2D1_RECT_F zr; hoverImg_ >= 0 && ImageZoomButton(hoverImg_, zr) && Inside(zr, x, y)) {  // an image's "放大"
    ZoomImage(hoverImg_);
    return;
  }
  int code = CodeBlockAt(x, y);
  if (code >= 0) {
    float bx, by, bw, bh;
    if (CopyButtonRect(*blocks_[code], bx, by, bw, bh) && x >= bx && x < bx + bw && y >= by && y < by + bh) {
      CopyCode(code);
      return;
    }
    if (D2D1_RECT_F zr; ZoomButtonRect(*blocks_[code], zr) && Inside(zr, x, y)) {  // a diagram's "放大"
      ZoomBlock(code);
      return;
    }
    if (D2D1_RECT_F ir, mr; DiagramButtons(*blocks_[code], ir, mr)) {
      if (Inside(ir, x, y)) {
        DiagramAction(code, mermaid::ExCopyImage);
        return;
      }
      if (Inside(mr, x, y)) {
        DiagramMenu(code, mr.left, mr.bottom);
        return;
      }
    }
    if (dbl && ZoomBlock(code)) return;  // a double click on a diagram: the zoom viewer
  }
  int head = HeadingAt(x, y);
  if (head >= 0) {
    Copy(L"#" + blocks_[head]->slug);
    g_wb->Notify(L"已复制标题链接: #" + blocks_[head]->slug);
    return;
  }
  if (dbl && code < 0) {  // a double click on a loaded image: the zoom viewer
    int img = ImageAt(x, y);
    if (img >= 0 && ZoomImage(img)) return;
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
  if (zv_) return ZoomMouseUp();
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

void MarkdownView::FocusChanged(bool focused) {
  if (focused && onFocus) onFocus();
  Invalidate();
}

void MarkdownView::Timer(UINT_PTR id) {
  if (id == TIMER_AUTOSCROLL) AutoScroll();
  else if (id == TIMER_COPIED) {
    KillTimer(hwnd, TIMER_COPIED);
    copiedCode_ = copiedImage_ = -1;
    Invalidate();
  } else if (id == TIMER_IMAGES) {
    if (Visible()) mdimg::Revalidate(LocalImages());
  } else if (id == TIMER_ZOOMHINT) {  // the zoom viewer's help line: for a few seconds
    KillTimer(hwnd, TIMER_ZOOMHINT);
    if (zv_ && zv_->hint) {
      zv_->hint = false;
      Invalidate();
    }
  }
}

bool MarkdownView::KeyDown(UINT vk, unsigned mods) {
  if (zv_) return ZoomKeyDown(vk, mods);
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
  if (vk == VK_ESCAPE && findOn_ && findBar && findBar->IsOpen()) {  // (as in a browser: closes find)
    findBar->Close();
    return true;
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

// ---------------------------------------------------------------- find in the preview
// What is searched is what is shown: the text of every unit (paragraphs, headings, list items, table cells, code,
// quotes, link text) and each formula's TeX (a formula is one match however often its TeX has the query). Images and
// Mermaid diagrams are left out (a diagram shows labels laid out from its source, not the source).
constexpr wchar_t kFindSep = 0x0001;     // after each unit's text in the corpus: no query matches across texts
constexpr size_t kMaxHits = 1000000;     // more are not kept (the count shows "+")
constexpr size_t kFindSyncChars = 150000;  // smaller documents are searched on the UI thread (a regex never is)

struct MdFindCorpus {
  wstring all;                  // the units' texts, each followed by kFindSep
  std::vector<uint32_t> start;  // per unit: where its text starts in all (units + 1 entries)
  struct Math {
    int unit;
    uint32_t pos;
    wstring src;
  };
  std::vector<Math> maths;
  // lower-cased on first need (by whichever thread searches first)
  const wstring& Low() const {
    std::call_once(lowOnce_, [this] {
      low_ = all;
      if (!low_.empty()) CharLowerBuffW(low_.data(), (DWORD)low_.size());
    });
    return low_;
  }

 private:
  mutable std::once_flag lowOnce_;
  mutable wstring low_;
};

namespace {
double FindNowMs() {
  static LARGE_INTEGER f = [] {
    LARGE_INTEGER x;
    QueryPerformanceFrequency(&x);
    return x;
  }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return c.QuadPart * 1000.0 / f.QuadPart;
}

// Character classes for whole-word matching (as the editor's find): space, word, punctuation.
int FindCls(wchar_t c) {
  if (c == L' ' || c == L'\t' || c == L'\n' || c == L'\r' || c == 0xA0 || c == 0x3000) return 0;
  if (c == kFindSep || c == 0xFFFC) return 2;  // (between texts; an image or a formula)
  if ((c >= 0x3001 && c <= 0x303F) || (c >= 0xFF01 && c <= 0xFF0F) || (c >= 0xFF1A && c <= 0xFF20) || (c >= 0xFF3B && c <= 0xFF40) ||
      (c >= 0xFF5B && c <= 0xFF65) || (c >= 0x2000 && c <= 0x206F))
    return 2;  // CJK, full-width and general punctuation
  if (c == L'_' || (c < 128 && iswalnum(c)) || (c >= 128 && IsCharAlphaNumericW(c))) return 1;
  if (c >= 0x2E80) return 1;  // CJK and beyond: word characters
  return 2;
}

bool WordOk(const wchar_t* s, size_t n, size_t a, size_t e) {
  bool startOk = FindCls(s[a]) != 0 && (a == 0 || FindCls(s[a - 1]) != FindCls(s[a]));
  bool endOk = FindCls(s[e - 1]) != 0 && (e == n || FindCls(s[e]) != FindCls(s[e - 1]));
  return startOk && endOk;
}

bool HitLess(const MdFindHit& x, const MdFindHit& y) { return x.unit != y.unit ? x.unit < y.unit : x.a < y.a; }

// Searches a corpus (any thread): the matches in reading order. False: cancelled (a later search started).
bool SearchCorpus(const MdFindCorpus& c, const FindOpts& o, const std::atomic<uint64_t>* latest, uint64_t seq,
                  std::vector<MdFindHit>& out, bool& capped, bool& bad) {
  out.clear();
  capped = bad = false;
  if (o.text.empty() || c.start.empty()) return true;
  auto cancelled = [&] { return latest && latest->load(std::memory_order_relaxed) != seq; };
  size_t units = c.start.size() - 1;
  std::vector<MdFindHit> mh;  // formulas: one match each
  if (o.regex) {
    // like the editor (Scintilla's C++11 regex): ECMAScript, line by line; whole word applies to plain text only
    std::optional<std::wregex> re;
    try {
      auto f = std::regex_constants::ECMAScript;
      if (!o.matchCase) f |= std::regex_constants::icase;
      re.emplace(o.text, f);
    } catch (const std::exception&) {
      bad = true;
      return true;
    }
    // the matches in s[0, n), line by line; hit(a, b) returns false to stop (then false). A line too complex for
    // std::regex (it gives up with an exception after millions of steps) is skipped; when such lines have taken a
    // second in all, the search stops there (shown as incomplete: "+"), else a pattern like (\w+\s?)+! would keep a
    // core busy for minutes on a long document.
    double failMs = 0;
    bool gaveUp = false, stopped = false;
    auto each = [&](const wchar_t* s, size_t n, auto&& hit) -> bool {
      for (size_t ls = 0, lines = 0; ls <= n; lines++) {
        if ((lines & 63) == 63 && cancelled()) return !(stopped = true);
        size_t le = ls;
        while (le < n && s[le] != L'\n') le++;
        double t0 = FindNowMs();
        if (le - ls <= 200000) {  // (std::regex recursion on huge lines)
          try {
            const wchar_t *b = s + ls, *e = s + le, *p = b;
            std::wcmatch m;
            while (p <= e) {
              auto flags = p > b ? std::regex_constants::match_prev_avail : std::regex_constants::match_default;
              if (!std::regex_search(p, e, m, *re, flags)) break;
              size_t a = (size_t)(p - s) + m.position(0), z = a + m.length(0);
              if (z > a) {
                if (!hit(a, z)) return false;
                p = s + z;
              } else p = s + a + 1;  // (empty matches are not shown)
            }
          } catch (const std::exception&) {  // too complex for this line
            if ((failMs += FindNowMs() - t0) > 1000) return !(gaveUp = true);
          }
        }
        ls = le + 1;
      }
      return true;
    };
    for (size_t u = 0; u < units; u++) {
      if ((u & 15) == 0 && cancelled()) return false;
      size_t n = c.start[u + 1] - c.start[u] - 1;
      if (!n) continue;
      bool more = each(c.all.data() + c.start[u], n, [&](size_t a, size_t z) {
        out.push_back({(int)u, (uint32_t)a, (uint32_t)z});
        return out.size() < kMaxHits;
      });
      if (stopped) return false;
      if (!more) {
        capped = true;
        break;
      }
    }
    for (auto& m : c.maths) {
      if (capped && (out.empty() || m.unit > out.back().unit)) break;
      bool found = false;
      each(m.src.data(), m.src.size(), [&](size_t, size_t) { return !(found = true); });
      if (stopped) return false;
      if (gaveUp) {
        capped = true;
        break;
      }
      if (found) mh.push_back({m.unit, m.pos, m.pos + 1});
    }
  } else {
    wstring needle = o.text;
    if (!o.matchCase) CharLowerBuffW(needle.data(), (DWORD)needle.size());
    const wstring& hay = o.matchCase ? c.all : c.Low();
    size_t u = 0;
    for (size_t pos = 0; (pos = hay.find(needle, pos)) != wstring::npos;) {
      size_t e = pos + needle.size();
      if (o.word && !WordOk(hay.data(), hay.size(), pos, e)) {
        pos++;
        continue;
      }
      while (c.start[u + 1] <= pos) u++;
      out.push_back({(int)u, (uint32_t)(pos - c.start[u]), (uint32_t)(e - c.start[u])});
      if (out.size() >= kMaxHits) {
        capped = true;
        break;
      }
      if ((out.size() & 4095) == 0 && cancelled()) return false;
      pos = e;
    }
    wstring s;
    for (auto& m : c.maths) {
      if (capped && m.unit > out.back().unit) break;
      s = m.src;
      if (!o.matchCase) CharLowerBuffW(s.data(), (DWORD)s.size());
      for (size_t pos = 0; (pos = s.find(needle, pos)) != wstring::npos; pos++)
        if (!o.word || WordOk(s.data(), s.size(), pos, pos + needle.size())) {
          mh.push_back({m.unit, m.pos, m.pos + 1});
          break;
        }
    }
  }
  if (!mh.empty()) {
    std::vector<MdFindHit> all;
    all.reserve(out.size() + mh.size());
    std::merge(out.begin(), out.end(), mh.begin(), mh.end(), std::back_inserter(all), HitLess);
    if (all.size() > kMaxHits) all.resize(kMaxHits), capped = true;
    out.swap(all);
  }
  return true;
}
}  // namespace

std::shared_ptr<const MdFindCorpus> MarkdownView::Corpus() {
  if (corpus_) return corpus_;
  auto c = std::make_shared<MdFindCorpus>();
  c->all.reserve(chars_ + units_.size() + 1);
  c->start.reserve(units_.size() + 1);
  for (size_t i = 0; i < units_.size(); i++) {
    const Unit& u = units_[i];
    c->start.push_back((uint32_t)c->all.size());
    if (!u.b->mermaid) {
      c->all += u.t->text;
      for (auto& m : u.t->maths) c->maths.push_back({(int)i, m.pos, m.src});
    }
    c->all += kFindSep;
  }
  c->start.push_back((uint32_t)c->all.size());
  corpus_ = std::move(c);
  return corpus_;
}

void MarkdownView::FindReset() {
  findSeq_++;
  if (findLatest_) findLatest_->store(findSeq_);  // (a running worker stops)
  hits_.clear();
  curHit_ = -1;
  findBusy_ = findCapped_ = findBad_ = false;
  findPending_ = 0;
  corpus_.reset();
}

void MarkdownView::FindStart(TextPos origin, bool scroll, int pending) {
  uint64_t seq = ++findSeq_;
  if (!findLatest_) findLatest_ = std::make_shared<std::atomic<uint64_t>>(0);
  findLatest_->store(seq);
  findPending_ = pending;
  findT0_ = (uint64_t)(FindNowMs() * 1000);
  std::shared_ptr<const MdFindCorpus> corpus = Corpus();
  FindOpts o = findOpts_;
  if (corpus->all.size() <= kFindSyncChars && !o.regex) {
    std::vector<MdFindHit> h;
    bool capped, bad;
    double t0 = FindNowMs();
    SearchCorpus(*corpus, o, nullptr, 0, h, capped, bad);
    findMs_ = (int)(FindNowMs() - t0 + 0.5);
    FindDone(std::move(h), capped, bad, origin, scroll);
    return;
  }
  // a large document: on a worker (the matches drawn meanwhile are the previous query's)
  findBusy_ = true;
  std::weak_ptr<int> alive = alive_;
  std::shared_ptr<std::atomic<uint64_t>> latest = findLatest_;
  StartJob([this, seq, corpus, o, latest, alive, origin, scroll] {
    double t0 = FindNowMs();
    auto h = std::make_shared<std::vector<MdFindHit>>();
    bool capped = false, bad = false;
    if (!SearchCorpus(*corpus, o, latest.get(), seq, *h, capped, bad)) return;
    int ms = (int)(FindNowMs() - t0 + 0.5);
    RunOnUI([this, seq, h, capped, bad, alive, origin, scroll, ms] {
      if (alive.expired() || seq != findSeq_) return;  // (the view is gone, or another search / text since)
      findMs_ = ms;
      FindDone(std::move(*h), capped, bad, origin, scroll);
    });
  }, [this, seq, alive, origin] {
    if (alive.expired() || seq != findSeq_) return;
    FindDone({}, false, false, origin, false);
    TellNoMemory(L"查找没有完成");
  });
}

void MarkdownView::FindDone(std::vector<MdFindHit>&& hits, bool capped, bool bad, TextPos origin, bool scroll) {
  findBusy_ = false;
  findWallMs_ = (int)(FindNowMs() - findT0_ / 1000.0 + 0.5);
  int pending = std::exchange(findPending_, 0);
  if (!findOn_) return;
  hits_ = std::move(hits);
  findCapped_ = capped, findBad_ = bad;
  curHit_ = -1;
  int n = (int)hits_.size();
  if (!n) {
    ReportFind();
    Invalidate();
    return;
  }
  int i = HitAtOrAfter(origin);
  if (i >= n) i = 0;  // (wraps)
  if (pending) i = ((i + pending) % n + n) % n;
  GoToHit(i, scroll || pending);
}

int MarkdownView::HitAtOrAfter(TextPos p) const {
  MdFindHit k{p.unit, p.off, p.off};
  return (int)(std::lower_bound(hits_.begin(), hits_.end(), k, HitLess) - hits_.begin());
}

bool MarkdownView::HitRect(int i, double& top, double& bottom) {
  if (i < 0 || i >= (int)hits_.size() || hits_[i].unit >= (int)units_.size()) return false;
  const MdFindHit& h = hits_[i];
  const Unit& u = units_[h.unit];
  if (!Live(*u.b) || !u.t->layout || h.b > u.t->text.size()) return false;
  UINT32 n = 0;
  u.t->layout->HitTestTextRange(h.a, h.b - h.a, 0, 0, nullptr, 0, &n);
  std::vector<DWRITE_HIT_TEST_METRICS> hm(n);
  if (!n || FAILED(u.t->layout->HitTestTextRange(h.a, h.b - h.a, 0, 0, hm.data(), n, &n))) return false;
  float t = 1e30f, b = -1e30f;
  for (UINT32 j = 0; j < n; j++) t = std::min(t, hm[j].top), b = std::max(b, hm[j].top + hm[j].height);
  UnitGeo g = Geo(u);
  top = g.y + t, bottom = g.y + b;
  return true;
}

// Whether the match is wholly in the view (not under the find bar, which covers the top of the view at its right).
bool MarkdownView::HitShown(int i) {
  double top, bottom;
  if (i < 0 || i >= (int)hits_.size() || units_[hits_[i].unit].b->measGen != gen_ || !HitRect(i, top, bottom)) return false;
  float inset = findBar && findBar->IsOpen() ? findBar->Height() + 4 : 0;
  return top >= scroll_ + inset && bottom <= scroll_ + H() - 4;
}

void MarkdownView::GoToHit(int i, bool scroll) {
  if (i < 0 || i >= (int)hits_.size()) return;
  curHit_ = i;
  selAtGo_ = selB_;
  if (scroll && !HitShown(i)) {  // centred: its block is laid out there first (exact even where heights were estimates)
    MdBlock& b = *units_[hits_[i].unit].b;
    if (b.measGen != gen_ || !b.live) Settle(&b, 0);
    double top, bottom;
    if (HitRect(i, top, bottom)) Settle(&b, (top + bottom) / 2 - b.y - H() / 2);
  }
  Invalidate();
  ReportFind();
}

void MarkdownView::ReportFind() {
  if (onFindCount) onFindCount(hits_.empty() ? 0 : std::max(1, curHit_ + 1), (int)hits_.size(), findCapped_);
}

MarkdownView::TextPos MarkdownView::FindOrigin() {
  if (curHit_ >= 0 && HitShown(curHit_)) return {hits_[curHit_].unit, hits_[curHit_].a};
  if (HasSelection()) {  // (shown: e.g. the text the bar was opened with)
    TextPos s = std::min(selA_, selB_);
    UnitGeo g = Geo(units_[s.unit]);
    if (g.bottom > scroll_ && g.top < scroll_ + H()) return s;
  }
  if (units_.empty()) return {0, 0};
  TextPos p = PosAt(0, 0);  // the start of the first line at the top of the view
  return p.unit < 0 ? TextPos{0, 0} : p;
}

void MarkdownView::Step(int dir) {
  int n = (int)hits_.size();
  if (!n) return ReportFind();
  int i;
  if (selB_.unit >= 0 && !(selB_ == selAtGo_)) {  // clicked or selected since: from there (as a browser)
    TextPos p = dir > 0 ? std::max(selA_, selB_) : std::min(selA_, selB_);
    i = HitAtOrAfter(p) - (dir < 0 ? 1 : 0);
  } else if (curHit_ >= 0) i = curHit_ + dir;
  else i = HitAtOrAfter(FindOrigin()) - (dir < 0 ? 1 : 0);
  GoToHit((i % n + n) % n, true);
}

void MarkdownView::Find(const FindOpts& o, int dir) {
  if (zv_) ZoomClose();  // (the matches are in the document under the zoom viewer)
  bool same = findOn_ && o.text == findOpts_.text && o.matchCase == findOpts_.matchCase && o.word == findOpts_.word &&
              o.regex == findOpts_.regex;
  TextPos origin = !same && !o.text.empty() ? FindOrigin() : TextPos{};  // (from the previous query's current match)
  findOpts_ = o;
  findOn_ = !o.text.empty();
  if (!findOn_) {
    FindReset();
    if (onFindCount) onFindCount(0, 0, false);
    Invalidate();
    return;
  }
  if (!same) return FindStart(origin, true, dir);
  if (findBusy_) {  // (applied when the matches are in)
    if (dir) findPending_ = dir;
    return;
  }
  if (dir == 0) {  // the same query again (the bar reopened): the current match shown
    if (curHit_ >= 0) GoToHit(curHit_, true);
    else ReportFind();
    return;
  }
  Step(dir);
}

void MarkdownView::FindClose() {
  if (findOn_ && curHit_ >= 0 && curHit_ < (int)hits_.size()) {  // the current match becomes the selection
    selA_ = {hits_[curHit_].unit, hits_[curHit_].a};
    selB_ = {hits_[curHit_].unit, hits_[curHit_].b};
  }
  findOn_ = false;
  findOpts_ = {};
  FindReset();
  Invalidate();
}

wstring MarkdownView::FindSeed() const {
  if (findOn_) return {};  // (Ctrl+F again while finding: the bar keeps its query, selected)
  wstring s = SelectedText();
  if (s.empty() || s.size() > 200 || s.find_first_of(L"\r\n\t") != wstring::npos) return {};
  return s;
}

void MarkdownView::HitsFor(const MdText& t, MdHitSpan& hs) const {
  hs.n = 0, hs.cur = -1;
  if (hits_.empty() || t.unit < 0) return;
  auto lo = std::lower_bound(hits_.begin(), hits_.end(), t.unit, [](const MdFindHit& h, int u) { return h.unit < u; });
  auto hi = lo;
  while (hi != hits_.end() && hi->unit == t.unit) hi++;
  if (lo == hi) return;
  hs.p = &*lo;
  hs.n = (int)(hi - lo);
  int first = (int)(lo - hits_.begin());
  if (curHit_ >= first && curHit_ < first + hs.n) hs.cur = curHit_ - first;
  // like the editor's find indicator; the current match opaque with an outline (as in the diff view)
  const Theme& th = g_theme;
  hs.col = Hex(th.edFindMatch, th.dark ? 0.55f : 0.6f);
  hs.curCol = Hex(th.edFindMatch);
  hs.curLine = th.dark ? Hex(0xF5B041) : Hex(0xC2621B);
}

// Test hooks: find <text> [case] [word] [regex] (opens the bar; trailing option words set its toggles), findnext,
// findprev, findclose, findopts [case] [word] [regex], findstate, findhits [from] [n].
wstring MarkdownView::FindRemote(const wstring& op, const wstring& arg) {
  auto state = [&] {
    wstring s = Format(L"open=%d on=%d query=[%s] case=%d word=%d regex=%d bad=%d busy=%d total=%d cur=%d capped=%d ms=%d wall=%d "
                       L"scroll=%.0f",
                       findBar && findBar->IsOpen(), findOn_, findOpts_.text.c_str(), findOpts_.matchCase, findOpts_.word,
                       findOpts_.regex, findBad_, findBusy_, (int)hits_.size(), curHit_ + 1, findCapped_, findMs_, findWallMs_,
                       scroll_);
    if (curHit_ >= 0 && curHit_ < (int)hits_.size()) {
      const MdFindHit& h = hits_[curHit_];
      const Unit& u = units_[h.unit];
      double top = 0, bottom = 0;
      bool rect = HitRect(curHit_, top, bottom);
      wstring t = h.b <= u.t->text.size() ? u.t->text.substr(h.a, h.b - h.a) : L"";
      for (auto& m : u.t->maths)
        if (m.pos == h.a && h.b == h.a + 1) t = L"$" + m.src + L"$";
      s += Format(L" unit=%d block=%d line=%d a=%u b=%u y=%.1f h=%.1f shown=%d text=[%s]", h.unit, u.b->index, u.b->srcLine + 1, h.a,
                  h.b, rect ? top - scroll_ : -1.0, rect ? bottom - top : 0.0, (int)HitShown(curHit_), t.c_str());
    }
    return s;
  };
  if (op == L"find") {
    auto p = Split(arg, L' ');
    bool mc = false, w = false, re = false;
    while (p.size() > 1 && (p.back() == L"case" || p.back() == L"word" || p.back() == L"regex")) {
      (p.back() == L"case" ? mc : p.back() == L"word" ? w : re) = true;
      p.pop_back();
    }
    wstring text;
    for (auto& x : p) text += (text.empty() ? L"" : L" ") + x;
    if (text.empty()) return L"error: find <text> [case] [word] [regex]";
    if (!findBar || !onOpenFind) return L"error: no find bar";
    onOpenFind(text);
    findBar->SetOptions(mc, w, re);
    return state();
  }
  if (op == L"findnext" || op == L"findprev") {  // as Enter / Shift+Enter in the bar
    int dir = op == L"findnext" ? 1 : -1;
    if (findBar && findBar->IsOpen() && findBar->onFind) findBar->onFind(dir);
    else Find(findOpts_, dir);
    return state();
  }
  if (op == L"findopts") {
    if (!findBar) return L"error: no find bar";
    findBar->SetOptions(arg.find(L"case") != wstring::npos, arg.find(L"word") != wstring::npos, arg.find(L"regex") != wstring::npos);
    return state();
  }
  if (op == L"findclose") {
    if (findBar) findBar->Close();
    return state() + L" sel=[" + SelectedText() + L"]";
  }
  if (op == L"findstate") return state();
  if (op == L"findhits") {  // findhits [from] [n]: unit:a-b of each match
    auto p = Split(arg, L' ');
    int from = p.size() > 0 ? _wtoi(p[0].c_str()) : 0, cnt = p.size() > 1 ? _wtoi(p[1].c_str()) : 50;
    wstring s = Format(L"total=%d", (int)hits_.size());
    for (int j = std::max(0, from); j < (int)hits_.size() && j < from + cnt; j++)
      s += Format(L" %d:%u-%u", hits_[j].unit, hits_[j].a, hits_[j].b);
    return s;
  }
  return L"error: find text [case] [word] [regex]|findnext|findprev|findstate|findclose|findopts [case] [word] [regex]|findhits [from] [n]";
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
    mermaid::SetTestClipboard(g_testClip);  // (diagram images too: read with `mermaid clip`)
    mdhtml::SetTestClipboard(g_testClip);   // (rich text too: read with `richclip`)
    return L"ok";
  }
  if (op == L"copyrich") {  // copyrich: 复制为富文本 of the selection (else everything) to the test clipboard
    if (!g_testClip) return L"error: testclip 1 first";
    return CopyRich();
  }
  if (op == L"richclip") {  // richclip [path]: the last rich copy's plain text (the CF_HTML payload written to path)
    if (!arg.empty() && !WriteAtomic(arg, mdhtml::TestHtml())) return L"error: cannot write " + arg;
    return Format(L"html %u bytes\n", (unsigned)mdhtml::TestHtml().size()) + mdhtml::TestText();
  }
  if (op == L"selmd") return Widen(SelectionMarkdown());  // selmd: the Markdown the selection stands for
  if (op == L"exporthtml") {  // exporthtml <path>: 导出为 HTML without the dialog
    if (arg.empty()) return L"error: exporthtml <path>";
    return ExportHtml(arg);
  }
  if (op == L"clip") return g_testClipText;
  if (op.rfind(L"find", 0) == 0) return FindRemote(op, arg);  // find in the preview (see FindRemote)
  if (op == L"zoom" && !arg.empty() && iswdigit(arg[0])) {  // zoom <block>: its diagram, else its first loaded image
    int b = _wtoi(arg.c_str());
    bool ok = ZoomBlock(b);
    for (int r = 0; !ok && r < (int)imgRefs_.size(); r++)
      if (imgRefs_[r].b->index == b && imgRefs_[r].t->imgs[imgRefs_[r].i].kind == MdImg::Ready) ok = ZoomImage(r);
    return ok ? L"ok " + ZoomRemote(L"zoomstate", L"") : L"error: not a drawn diagram or a block with a loaded image";
  }
  if (op.rfind(L"zoom", 0) == 0) return ZoomRemote(op, arg);  // the zoom viewer (see ZoomRemote)
  if (op == L"topheading") return Format(L"%d", TopHeadingLine());  // topheading: the outline's heading (source line)
  if (op == L"toheading") {  // toheading <line>: as the outline's click (source line, 0-based)
    bool ok = ScrollToHeadingLine(_wtoi(arg.c_str()));
    return Format(L"%s scroll=%.0f", ok ? L"ok" : L"nearest", scroll_);
  }
  if (op == L"menu") {  // menu x y: the items of the menu a right click there (or a click on a diagram's ⋯) opens
    float v[2];
    if (!nums(2, v)) return L"error: menu x y";
    wstring items;
    menuProbe_ = &items;
    int code = CodeBlockAt(v[0], v[1]);
    if (zv_) ZoomMenu(v[0], v[1], false);  // (the zoom viewer's own menu)
    else if (D2D1_RECT_F ir, mr; code >= 0 && DiagramButtons(*blocks_[code], ir, mr) && Inside(mr, v[0], v[1]))
      DiagramMenu(code, v[0], v[1]);
    else
      ContextMenu(v[0], v[1]);
    menuProbe_ = nullptr;
    return items;
  }
  if (op == L"mmdbtn") {  // mmdbtn <block>: a drawn diagram's "复制图片" and "⋯" buttons (view DIPs, when hovered)
    int i = _wtoi(arg.c_str());
    D2D1_RECT_F ir, mr;
    if (i < 0 || i >= (int)blocks_.size() || !DiagramButtons(*blocks_[i], ir, mr)) return L"error: not a drawn diagram";
    return Format(L"image %.0f %.0f %.0f %.0f more %.0f %.0f %.0f %.0f", ir.left, ir.top, ir.right - ir.left, ir.bottom - ir.top,
                  mr.left, mr.top, mr.right - mr.left, mr.bottom - mr.top);
  }
  if (op == L"mmd") {  // mmd <block> copyimage|copysrc [scale] | savepng|savesvg <path> [scale]: the export actions
    auto p = Split(arg, L' ');
    if (p.size() < 2) return L"error: mmd <block> copyimage|copysrc|savepng|savesvg [path] [scale]";
    int i = _wtoi(p[0].c_str());
    int act = p[1] == L"copyimage" ? mermaid::ExCopyImage : p[1] == L"copysrc" ? mermaid::ExCopySource
            : p[1] == L"savepng" ? mermaid::ExSavePng : p[1] == L"savesvg" ? mermaid::ExSaveSvg : 0;
    if (!act) return L"error: unknown action " + p[1];
    if ((act == mermaid::ExCopyImage || act == mermaid::ExCopySource) && !g_testClip) return L"error: testclip 1 first";
    wstring path;
    float scale = 0;
    size_t at = 2;
    if (act == mermaid::ExSavePng || act == mermaid::ExSaveSvg) {  // (the path is the rest but a trailing number)
      size_t n = p.size();
      if (n > 3 && p[n - 1].find_first_not_of(L"0123456789.") == wstring::npos) scale = (float)_wtof(p[n - 1].c_str()), n--;
      for (size_t q = 2; q < n; q++) path += (path.empty() ? L"" : L" ") + p[q];
      if (path.empty()) return L"error: a path";
    } else if (p.size() > at)
      scale = (float)_wtof(p[at].c_str());
    wstring r = DiagramAction(i, act, path, scale);
    if (act == mermaid::ExCopyImage && r.rfind(L"ok", 0) == 0) r += L"\n" + mermaid::TestClipboard();
    if (act == mermaid::ExCopySource) r += L"\n" + g_testClipText;
    return r;
  }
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
    static const wchar_t* types[] = {L"para", L"heading", L"code", L"html", L"hr", L"table", L"math"};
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
  if (op == L"math") {  // math: the formulas (block.pos kind status size scale | TeX); math fuzz|build|bench|font|cache …
    if (!arg.empty()) return texmath::Remote(arg);
    wstring s;
    int count = 0, errors = 0;
    for (auto& bp : blocks_) {
      MdBlock& b = *bp;
      auto list = [&](MdText& t) {
        for (auto& m : t.maths) {
          count++;
          s += Format(L"%d.%u %s", b.index, m.pos, m.block ? L"block" : m.display ? L"display" : L"inline");
          if (!m.f) s += L" (not laid out)";
          else {
            int e = texmath::Errors(*m.f);
            errors += e > 0;
            s += Format(L" %s %.1fx%.1f asc=%.1f scale=%.2f", e ? L"error" : L"ok", m.w, m.h, m.asc, m.scale);
            if (e) s += L" (" + texmath::FirstError(*m.f) + L")";
          }
          s += L" | " + quote(m.src.substr(0, 80)) + L"\n";
        }
      };
      list(b.body);
      for (auto& r : b.cells)
        for (auto& c : r) list(c);
    }
    return Format(L"formulas=%d errors=%d\n", count, errors) + s;
  }
  return L"error: markdown state|top|estimate [i n]|blocks|copybtn i|copy i|mmdbtn i|mmd i action [path] [scale]|menu x y|images|imgcache|testclip 1|clip|down|move|up|click|dbl x y|"
         L"select x1 y1 x2 y2|key ctrl+c|ctrl+a|esc|pgdn|end|home|selectall|seltext|selrange|at x y|link x y|follow href|scrollto y|"
         L"math [fuzz n seed|build tex|bench n|font|cache]|find text [case] [word] [regex]|findnext|findprev|findstate|findclose|"
         L"findopts [case] [word] [regex]|findhits [from] [n]|"
         L"copyrich|richclip [path]|selmd|exporthtml path|"
         L"zoom <block>|zoom img <i>|zoomstate|zoomop in|out|fit|actual|pan dx dy|wheel n x y|drag x1 y1 x2 y2|dbl x y|key k|"
         L"btn name|close|zoombuttons|zoombtn <block>|zoomimgbtn <i>|topheading|toheading <line>";
}

// ---------------------------------------------------------------- Markdown -> HTML (mdhtml.h)
// The preview's own pieces for the converter, so the copied / exported HTML reads the text as the preview does.
bool mdhtml::MathPrepass(const string& in, string& out) { return ::MathPrepass(in, out); }
wstring mdhtml::Slug(const wstring& heading) { return ::Slug(heading); }
wstring mdhtml::LocalTarget(const wstring& target, const wstring& dir, const wstring& root) {
  return ::LocalTarget(target, dir, root);
}

// The editor's colours of the language in the light theme (what documents and mail are), whatever the app's theme.
std::vector<mdhtml::SynSpan> mdhtml::CodeColors(const wstring& info, const wstring& code) {
  std::vector<SynSpan> out;
  wstring first = Trim(info);
  if (size_t sp = first.find_first_of(L" \t{"); sp != wstring::npos && sp > 0) first.resize(sp);
  const Lang* lang = CodeLang(first);
  if (!lang || code.empty()) return out;
  static std::unordered_map<const Lang*, std::unique_ptr<SynPal>> pals;
  static Sci sci;
  auto& pal = pals[lang];
  if (!pal) {
    pal = std::make_unique<SynPal>();
    if (sci.hwnd || sci.Create(g_mainHwnd, WS_CHILD)) {  // never shown
      Theme saved = g_theme;
      if (saved.dark) LoadTheme(false);
      ApplyLang(sci, lang, false, 0);
      g_theme = saved;
      sptr_t baseFore = sci(SCI_STYLEGETFORE, STYLE_DEFAULT);
      for (int st = 0; st < 256; st++) {
        if (st >= STYLE_DEFAULT && st <= STYLE_LASTPREDEFINED) continue;
        sptr_t fore = sci(SCI_STYLEGETFORE, st);
        bool bold = sci(SCI_STYLEGETBOLD, st) != 0, italic = sci(SCI_STYLEGETITALIC, st) != 0;
        if (fore == baseFore && !bold && !italic) continue;
        pal->c[st] = D2D1::ColorF(GetRValue(fore) / 255.f, GetGValue(fore) / 255.f, GetBValue(fore) / 255.f);
        pal->on[st] = true;
        pal->bold[st] = bold;
        pal->italic[st] = italic;
      }
    }
  }
  std::shared_ptr<const CodeSyn> syn = Lex(lang, code);
  for (auto& r : syn->runs) {
    if (!pal->on[r.style] || r.b <= r.a || r.b > code.size()) continue;
    D2D1_COLOR_F c = pal->c[r.style];
    uint32_t rgb = (uint32_t)std::lround(c.r * 255) << 16 | (uint32_t)std::lround(c.g * 255) << 8 | (uint32_t)std::lround(c.b * 255);
    out.push_back({r.a, r.b, rgb, pal->bold[r.style], pal->italic[r.style]});
  }
  return out;
}

namespace {
// text as Markdown that reads back as the same text (ASCII punctuation that could mean something: escaped)
wstring MdEscapeText(std::wstring_view s, bool lineStart) {
  wstring o;
  for (size_t i = 0; i < s.size(); i++) {
    wchar_t c = s[i];
    if (c == L'\n') {
      o += L"\\\n";
      lineStart = true;
      continue;
    }
    if (c < 0x80 && c && wcschr(L"\\`*_[]<>$~|!&", c)) o += L'\\';
    else if (lineStart && (c == L'#' || c == L'-' || c == L'+' || c == L'=')) o += L'\\';
    o += c;
    lineStart = false;
  }
  return o;
}
wstring CodeSpan(const wstring& s) {
  size_t run = 0, longest = 0;
  for (wchar_t c : s) run = c == L'`' ? run + 1 : 0, longest = std::max(longest, run);
  wstring tick(longest + 1, L'`');
  bool pad = !s.empty() && (s.front() == L'`' || s.back() == L'`');
  return tick + (pad ? L" " : L"") + s + (pad ? L" " : L"") + tick;
}
// The selected part [a, b) of a text as inline Markdown: styles, links, images and formulas as written.
wstring InlineMarkdown(const MdText& t, uint32_t a, uint32_t b) {
  wstring o;
  b = std::min<uint32_t>(b, (uint32_t)t.text.size());
  for (uint32_t i = a; i < b;) {
    const MdRun* r = nullptr;
    for (auto& x : t.runs)
      if (i >= x.start && i < x.start + x.len) {
        r = &x;
        break;
      }
    uint32_t e = b;
    if (r) e = std::min(e, r->start + r->len);
    else
      for (auto& x : t.runs)
        if (x.start > i && x.start < e) e = x.start;
    uint8_t st = r ? r->style : 0;
    wstring seg, plain;
    for (uint32_t k = i; k < e; k++) {
      wchar_t c = t.text[k];
      if (c == 0xFFFC) {
        bool done = false;
        for (auto& im : t.imgs)
          if (im.pos == k) {
            seg += L"![" + MdEscapeText(im.alt, false) + L"](" + (im.src.find_first_of(L" ()") != wstring::npos ? L"<" + im.src + L">" : im.src) + L")";
            done = true;
            break;
          }
        if (!done)
          for (auto& m : t.maths)
            if (m.pos == k) {
              seg += m.delim == 0 ? L"$" + m.src + L"$" : m.delim == 1 ? L"$$" + m.src + L"$$" : L"\n$$\n" + m.src + L"\n$$\n";
              break;
            }
      } else if (st & R_CODE) plain += c == L'\n' ? L' ' : c;
      else seg += MdEscapeText(std::wstring_view(&c, 1), o.empty() && seg.empty());
    }
    if (st & R_CODE) seg = CodeSpan(plain);
    // emphasis around the text, its outer spaces left outside (as Markdown needs)
    size_t l = seg.find_first_not_of(L' '), rr = seg.find_last_not_of(L' ');
    wstring lead = l == wstring::npos ? seg : seg.substr(0, l), trail = l == wstring::npos ? L"" : seg.substr(rr + 1);
    wstring core = l == wstring::npos ? L"" : seg.substr(l, rr - l + 1);
    if (!core.empty()) {
      if (st & R_STRIKE) core = L"~~" + core + L"~~";
      if (st & R_ITALIC) core = L"*" + core + L"*";
      if (st & R_BOLD) core = L"**" + core + L"**";
      if ((st & R_LINK) && r && !r->href.empty())
        core = L"[" + core + L"](" + (r->href.find_first_of(L" ()") != wstring::npos ? L"<" + r->href + L">" : r->href) + L")";
    }
    o += lead + core + trail;
    i = e;
  }
  return o;
}
}  // namespace

string MarkdownView::SelectionMarkdown() const {
  if (!HasSelection() || !text_) return {};
  TextPos s = std::min(selA_, selB_), e = std::max(selA_, selB_);
  if (s.unit < 0 || e.unit >= (int)units_.size()) return {};
  if (e.unit > s.unit && e.off == 0) e = {e.unit - 1, (uint32_t)units_[e.unit - 1].t->text.size()};
  const Unit& U = units_[s.unit];
  // within one text, not all of it: that part (inline), or the selected lines of a code block
  if (s.unit == e.unit && !(s.off == 0 && e.off >= U.t->text.size())) {
    const MdBlock& b = *U.b;
    if (b.type == MdBlock::Math && !b.body.maths.empty()) return Narrow(L"$$\n" + b.body.maths[0].src + L"\n$$\n");
    if (b.type == MdBlock::Code && b.mermaid) return Narrow(L"```mermaid\n" + b.body.text + L"\n```\n");
    if (b.type == MdBlock::Code) {
      wstring code = U.t->text.substr(s.off, e.off - s.off);
      size_t run = 0, longest = 0;
      for (wchar_t c : code) run = c == L'`' ? run + 1 : 0, longest = std::max(longest, run);
      wstring fence(std::max<size_t>(3, longest + 1), L'`');
      return Narrow(fence + b.lang + L"\n" + code + L"\n" + fence + L"\n");
    }
    return Narrow(InlineMarkdown(*U.t, s.off, e.off));
  }
  // across texts: the source lines of the blocks the selection touches
  const string& src = *text_;
  std::vector<size_t> ls{0};
  for (size_t i = 0; i < src.size(); i++)
    if (src[i] == '\n') ls.push_back(i + 1);
  int n = (int)ls.size();
  auto line = [&](int l) {
    size_t a = ls[l], z = l + 1 < n ? ls[l + 1] : src.size();
    return std::string_view(src).substr(a, z - a);
  };
  // where a block starts: a code fence's or a display formula's opening line is above its first text line
  auto start = [&](const MdBlock& b) {
    int l = std::clamp(b.srcLine, 0, n - 1);
    if ((b.type == MdBlock::Code || b.type == MdBlock::Math) && l > 0) {
      std::string_view p = line(l - 1);
      size_t i = 0;
      while (i < p.size() && (p[i] == ' ' || p[i] == '\t' || p[i] == '>')) i++;
      p.remove_prefix(i);
      if (p.substr(0, 3) == "```" || p.substr(0, 3) == "~~~" || p.substr(0, 2) == "$$" || p.substr(0, 2) == "\\[") l--;
    }
    return l;
  };
  const MdBlock* first = U.b;
  const MdBlock* last = units_[e.unit].b;
  int a = start(*first), lastStart = start(*last), z = n;
  for (size_t j = (size_t)last->index + 1; j < blocks_.size(); j++) {
    int sj = start(*blocks_[j]);
    if (sj > lastStart) {
      z = sj;
      break;
    }
  }
  return mdhtml::SourceSlice(src, a, z);
}

wstring MarkdownView::CopyRich() {
  if (!text_) return L"error: nothing to copy";
  string md = HasSelection() ? SelectionMarkdown() : *text_;
  DocPtr src = doc_ ? doc_->source.lock() : nullptr;
  wstring dir = src && !src->path.empty() ? PathParent(src->path) : L"";
  bool ok = false, pending = false;
  wstring msg = mdhtml::CopyRich(md, dir, hwnd, HasSelection() ? SelectedText() : L"", &ok, &pending);
  if (pending) return L"pending";  // (in the background: the status bar reports)
  if (g_wb && !msg.empty()) g_wb->Notify(msg, ok ? 0 : 2);
  return (ok ? L"ok " : L"error ") + msg;
}

wstring MarkdownView::ExportHtml(const wstring& path) {
  if (!text_) return L"error: nothing to export";
  DocPtr src = doc_ ? doc_->source.lock() : nullptr;
  bool ok = false, pending = false;
  wstring msg = mdhtml::ExportHtml(*text_, src ? src->path : L"", hwnd, path, &ok, &pending);
  if (pending) return L"pending";  // (in the background: the status bar reports)
  if (msg.empty()) return L"cancelled";
  if (g_wb) g_wb->Notify(msg, ok ? 0 : 2);
  return (ok ? L"ok " : L"error ") + msg;
}

// ---------------------------------------------------------------- printing (print.h)
void MarkdownView::PrintSetup(float width, float scale) {
  printW_ = std::max(100.f, width);
  printS_ = std::clamp(scale, 0.3f, 3.f);
}

int MarkdownView::PrintStep(uint64_t deadlineMs) {
  if (printW_ <= 0 || parsing_ || partial_) return 1;  // (the rest of a large document is being parsed)
  if (EnsureCtx() || std::abs(printW_ - layoutW_) > 0.5f) {
    gen_++;
    layoutW_ = printW_;
    placed_ = false;
  }
  for (int i : mmdBlocks_) {  // a diagram finished building: measured again
    MdBlock& b = *blocks_[i];
    if (b.mmd && b.mmd->Stale()) b.measGen = b.estGen = 0;
  }
  if (!placed_) {
    Place();
    placed_ = true;
  }
  bool any = false;
  int n = 0;
  for (auto& bp : blocks_) {  // every block, in slices (an image that loaded meanwhile: its block again)
    MdBlock& b = *bp;
    if (b.measGen == gen_ && b.live) continue;
    Measure(b);
    any = true;
    if ((++n & 7) == 0 && NowMs() >= deadlineMs) break;
  }
  if (any) {
    Place();
    return 0;
  }
  for (int i : mmdBlocks_)
    if (blocks_[i]->mmd && blocks_[i]->mmd->Pending()) return 1;
  for (auto& r : imgRefs_)
    if (r.t->imgs[r.i].kind == MdImg::Loading) return 1;
  return 2;
}

// Pages between whole lines: every line of a text, row of a table, diagram, formula block or rule is one piece that
// is not cut (unless it is taller than a page); a page ends after the last piece that fits, and a heading at the end
// of a page goes to the next one with what follows it (when the page stays more than 40% full).
std::vector<std::pair<double, double>> MarkdownView::PrintPages(float pageH) {
  struct Atom {
    double top, bottom;
    int block;
    bool last;  // the block's last piece
  };
  std::vector<Atom> atoms;
  auto lines = [&](MdBlock& b, MdText& t, double y0) {
    if (!t.layout) return;
    UINT32 n = 0;
    t.layout->GetLineMetrics(nullptr, 0, &n);
    std::vector<DWRITE_LINE_METRICS> lm(n);
    if (!n || FAILED(t.layout->GetLineMetrics(lm.data(), n, &n))) return;
    double y = y0;
    for (UINT32 i = 0; i < n; i++) {
      atoms.push_back({y, y + lm[i].height, b.index, false});
      y += lm[i].height;
    }
  };
  for (auto& bp : blocks_) {
    MdBlock& b = *bp;
    size_t first = atoms.size();
    switch (b.type) {
      case MdBlock::Table: {
        double ry = b.y;
        for (float h : b.rowH) {
          atoms.push_back({ry, ry + h, b.index, false});
          ry += h;
        }
        break;
      }
      case MdBlock::Hr:
      case MdBlock::Math: break;
      case MdBlock::Code:
      case MdBlock::Html:
        if (!b.mmd) lines(b, b.body, b.y + b.body.oy);
        break;
      default: lines(b, b.body, b.y + b.body.oy); break;
    }
    if (atoms.size() == first) atoms.push_back({b.y, b.y + b.h, b.index, false});
    atoms[first].top = std::min(atoms[first].top, b.y);  // (a code block's padding, a heading's rule)
    atoms.back().bottom = std::max(atoms.back().bottom, b.y + b.h);
    atoms.back().last = true;
  }
  std::vector<std::pair<double, double>> pages;
  pageH = std::max(pageH, 50.f);
  size_t i = 0, n = atoms.size();
  double cut = -1;  // a piece taller than a page goes on from here
  while (i < n) {
    double top = cut >= 0 ? cut : atoms[i].top;
    cut = -1;
    double limit = top + pageH;
    size_t j = i;
    while (j < n && atoms[j].bottom <= limit + 0.01) j++;
    if (j == i) {
      pages.push_back({top, limit});
      cut = limit;
      continue;
    }
    if (j < n && atoms[j - 1].last && blocks_[atoms[j - 1].block]->type == MdBlock::Heading) {
      size_t h0 = j - 1;
      while (h0 > i && atoms[h0 - 1].block == atoms[j - 1].block) h0--;
      if (h0 > i && atoms[h0].top - top > pageH * 0.4) j = h0;
    }
    pages.push_back({top, atoms[j - 1].bottom});
    i = j;
  }
  return pages;
}

bool MarkdownView::PrintPaint(Canvas& c, double top, double bottom) {
  printMissed_ = false;
  PaintBlocks(c, top, (float)(bottom - top));
  return !printMissed_;
}
