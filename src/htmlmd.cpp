// HTML -> Markdown for 粘贴为 Markdown, see htmlmd.h.
#include "htmlmd.h"

#include "textio.h"

namespace htmlmd {
namespace {
constexpr size_t kMaxInput = 64u << 20;   // bytes of HTML read (the rest is ignored)
constexpr size_t kMaxNodes = 2u << 20;    // tree nodes (the rest of the input is ignored)
constexpr int kMaxDepth = 160;            // open elements: deeper ones are flattened into their ancestor
constexpr size_t kMaxDataUri = 128 * 1024;  // embedded images larger than this are left out of the Markdown

// ---------------------------------------------------------------- entities
void Utf8(string& o, uint32_t c) {
  if (c == 0 || (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF) c = 0xFFFD;
  if (c < 0x80) o += (char)c;
  else if (c < 0x800) o += (char)(0xC0 | c >> 6), o += (char)(0x80 | (c & 63));
  else if (c < 0x10000) o += (char)(0xE0 | c >> 12), o += (char)(0x80 | ((c >> 6) & 63)), o += (char)(0x80 | (c & 63));
  else
    o += (char)(0xF0 | c >> 18), o += (char)(0x80 | ((c >> 12) & 63)), o += (char)(0x80 | ((c >> 6) & 63)),
        o += (char)(0x80 | (c & 63));
}

struct Ent {
  const char* name;
  uint32_t cp;
};
const Ent kEnts[] = {
    {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}, {"nbsp", 0xA0}, {"ensp", 0x2002},
    {"emsp", 0x2003}, {"thinsp", 0x2009}, {"zwnj", 0x200C}, {"zwj", 0x200D}, {"shy", 0xAD}, {"copy", 0xA9},
    {"reg", 0xAE}, {"trade", 0x2122}, {"hellip", 0x2026}, {"mdash", 0x2014}, {"ndash", 0x2013}, {"lsquo", 0x2018},
    {"rsquo", 0x2019}, {"sbquo", 0x201A}, {"ldquo", 0x201C}, {"rdquo", 0x201D}, {"bdquo", 0x201E}, {"bull", 0x2022},
    {"middot", 0xB7}, {"times", 0xD7}, {"divide", 0xF7}, {"laquo", 0xAB}, {"raquo", 0xBB}, {"lsaquo", 0x2039},
    {"rsaquo", 0x203A}, {"deg", 0xB0}, {"plusmn", 0xB1}, {"para", 0xB6}, {"sect", 0xA7}, {"cent", 0xA2},
    {"pound", 0xA3}, {"yen", 0xA5}, {"euro", 0x20AC}, {"curren", 0xA4}, {"iexcl", 0xA1}, {"iquest", 0xBF},
    {"larr", 0x2190}, {"uarr", 0x2191}, {"rarr", 0x2192}, {"darr", 0x2193}, {"harr", 0x2194}, {"lArr", 0x21D0},
    {"rArr", 0x21D2}, {"hArr", 0x21D4}, {"le", 0x2264}, {"ge", 0x2265}, {"ne", 0x2260}, {"asymp", 0x2248},
    {"equiv", 0x2261}, {"infin", 0x221E}, {"sum", 0x2211}, {"prod", 0x220F}, {"minus", 0x2212}, {"radic", 0x221A},
    {"part", 0x2202}, {"nabla", 0x2207}, {"isin", 0x2208}, {"notin", 0x2209}, {"cap", 0x2229}, {"cup", 0x222A},
    {"int", 0x222B}, {"forall", 0x2200}, {"exist", 0x2203}, {"empty", 0x2205}, {"and", 0x2227}, {"or", 0x2228},
    {"not", 0xAC}, {"sub", 0x2282}, {"sup", 0x2283}, {"sube", 0x2286}, {"supe", 0x2287}, {"prop", 0x221D},
    {"ang", 0x2220}, {"there4", 0x2234}, {"sim", 0x223C}, {"oplus", 0x2295}, {"otimes", 0x2297}, {"perp", 0x22A5},
    {"sdot", 0x22C5}, {"lceil", 0x2308}, {"rceil", 0x2309}, {"lfloor", 0x230A}, {"rfloor", 0x230B},
    {"lang", 0x27E8}, {"rang", 0x27E9}, {"loz", 0x25CA}, {"spades", 0x2660}, {"clubs", 0x2663}, {"hearts", 0x2665},
    {"diams", 0x2666}, {"micro", 0xB5}, {"frac12", 0xBD}, {"frac14", 0xBC}, {"frac34", 0xBE}, {"sup1", 0xB9},
    {"sup2", 0xB2}, {"sup3", 0xB3}, {"ordf", 0xAA}, {"ordm", 0xBA}, {"acute", 0xB4}, {"cedil", 0xB8},
    {"uml", 0xA8}, {"macr", 0xAF}, {"brvbar", 0xA6}, {"dagger", 0x2020}, {"Dagger", 0x2021}, {"permil", 0x2030},
    {"prime", 0x2032}, {"Prime", 0x2033}, {"oline", 0x203E}, {"frasl", 0x2044}, {"check", 0x2713},
    {"Alpha", 0x391}, {"Beta", 0x392}, {"Gamma", 0x393}, {"Delta", 0x394}, {"Epsilon", 0x395}, {"Zeta", 0x396},
    {"Eta", 0x397}, {"Theta", 0x398}, {"Iota", 0x399}, {"Kappa", 0x39A}, {"Lambda", 0x39B}, {"Mu", 0x39C},
    {"Nu", 0x39D}, {"Xi", 0x39E}, {"Omicron", 0x39F}, {"Pi", 0x3A0}, {"Rho", 0x3A1}, {"Sigma", 0x3A3},
    {"Tau", 0x3A4}, {"Upsilon", 0x3A5}, {"Phi", 0x3A6}, {"Chi", 0x3A7}, {"Psi", 0x3A8}, {"Omega", 0x3A9},
    {"alpha", 0x3B1}, {"beta", 0x3B2}, {"gamma", 0x3B3}, {"delta", 0x3B4}, {"epsilon", 0x3B5}, {"zeta", 0x3B6},
    {"eta", 0x3B7}, {"theta", 0x3B8}, {"iota", 0x3B9}, {"kappa", 0x3BA}, {"lambda", 0x3BB}, {"mu", 0x3BC},
    {"nu", 0x3BD}, {"xi", 0x3BE}, {"omicron", 0x3BF}, {"pi", 0x3C0}, {"rho", 0x3C1}, {"sigmaf", 0x3C2},
    {"sigma", 0x3C3}, {"tau", 0x3C4}, {"upsilon", 0x3C5}, {"phi", 0x3C6}, {"chi", 0x3C7}, {"psi", 0x3C8},
    {"omega", 0x3C9}, {"thetasym", 0x3D1}, {"piv", 0x3D6}, {"Agrave", 0xC0}, {"Aacute", 0xC1}, {"Auml", 0xC4},
    {"Eacute", 0xC9}, {"Ouml", 0xD6}, {"Uuml", 0xDC}, {"szlig", 0xDF}, {"agrave", 0xE0}, {"aacute", 0xE1},
    {"acirc", 0xE2}, {"atilde", 0xE3}, {"auml", 0xE4}, {"aring", 0xE5}, {"aelig", 0xE6}, {"ccedil", 0xE7},
    {"egrave", 0xE8}, {"eacute", 0xE9}, {"ecirc", 0xEA}, {"euml", 0xEB}, {"igrave", 0xEC}, {"iacute", 0xED},
    {"icirc", 0xEE}, {"iuml", 0xEF}, {"ntilde", 0xF1}, {"ograve", 0xF2}, {"oacute", 0xF3}, {"ocirc", 0xF4},
    {"otilde", 0xF5}, {"ouml", 0xF6}, {"oslash", 0xF8}, {"ugrave", 0xF9}, {"uacute", 0xFA}, {"ucirc", 0xFB},
    {"uuml", 0xFC}, {"yacute", 0xFD}, {"yuml", 0xFF},
};

// a character reference at s[i] ('&'): its length (0: not one) and code point
size_t EntityAt(std::string_view s, size_t i, uint32_t& cp) {
  if (i + 2 >= s.size() + 0 && i + 1 >= s.size()) return 0;
  if (i + 1 < s.size() && s[i + 1] == '#') {
    size_t k = i + 2;
    bool hex = k < s.size() && (s[k] == 'x' || s[k] == 'X');
    if (hex) k++;
    size_t d = k;
    uint64_t v = 0;
    while (k < s.size() && k - d < 64 && (hex ? isxdigit((unsigned char)s[k]) : isdigit((unsigned char)s[k]))) {
      char c = s[k];
      v = std::min<uint64_t>(v * (hex ? 16 : 10) + (isdigit((unsigned char)c) ? c - '0' : (tolower(c) - 'a' + 10)), 0x7FFFFFFF);
      k++;
    }
    if (k == d) return 0;
    if (k < s.size() && s[k] == ';') k++;
    // (Windows-1252 code points as browsers read them)
    static const uint16_t w1252[32] = {0x20AC, 0x81, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021, 0x2C6, 0x2030, 0x160,
                                       0x2039, 0x152, 0x8D, 0x17D, 0x8F, 0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
                                       0x2013, 0x2014, 0x2DC, 0x2122, 0x161, 0x203A, 0x153, 0x9D, 0x17E, 0x178};
    cp = v >= 0x80 && v < 0xA0 ? w1252[v - 0x80] : v > 0x10FFFF ? 0xFFFD : (uint32_t)v;
    return k - i;
  }
  size_t k = i + 1;
  while (k < s.size() && k - i <= 10 && isalnum((unsigned char)s[k])) k++;
  if (k == i + 1) return 0;
  std::string_view name = s.substr(i + 1, k - i - 1);
  bool semi = k < s.size() && s[k] == ';';
  for (const Ent& e : kEnts)
    if (name == e.name) {
      // without ';' only the few that browsers take so (in text): &amp &lt &gt &quot &nbsp &copy &reg
      if (!semi && !(name == "amp" || name == "lt" || name == "gt" || name == "quot" || name == "nbsp" || name == "copy" || name == "reg"))
        return 0;
      cp = e.cp;
      return k - i + (semi ? 1 : 0);
    }
  return 0;
}

// ---------------------------------------------------------------- the tree
struct Node {
  int parent = -1;
  bool text = false;
  bool frag = true;   // starts inside the copied fragment (attribute-driven output only from these)
  bool block = false;  // has block-level descendants (or is one)
  string tag;          // lower case; "#root", "#marker" (Word's list marker)
  string value;        // text nodes: the text (entities decoded)
  std::vector<std::pair<string, string>> attrs;
  std::vector<int> kids;
};

bool In(std::string_view t, std::initializer_list<const char*> l) {
  for (const char* s : l)
    if (t == s) return true;
  return false;
}
bool IsVoid(std::string_view t) {
  return In(t, {"area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "param", "source", "track", "wbr",
                "basefont", "frame", "keygen"});
}
bool IsBlockTag(std::string_view t) {
  return In(t, {"address", "article", "aside", "blockquote", "center", "details", "dialog", "dd", "div", "dl", "dt",
                "fieldset", "figcaption", "figure", "footer", "form", "h1", "h2", "h3", "h4", "h5", "h6", "header", "hgroup",
                "hr", "li", "main", "nav", "ol", "p", "pre", "section", "table", "tbody", "thead", "tfoot", "tr", "td", "th",
                "ul", "summary", "caption", "menu", "body", "html", "listing", "xmp"});
}
bool ClosesP(std::string_view t) {
  return In(t, {"address", "article", "aside", "blockquote", "center", "details", "dialog", "div", "dl", "fieldset",
                "figcaption", "figure", "footer", "form", "h1", "h2", "h3", "h4", "h5", "h6", "header", "hgroup", "hr",
                "main", "menu", "nav", "ol", "p", "pre", "section", "table", "ul", "li", "dd", "dt", "listing", "xmp"});
}

struct Builder {
  std::vector<Node> n;
  std::vector<int> stack;
  size_t fragA = 0, fragB = string::npos;
  bool truncated = false;

  Builder() {
    n.emplace_back();
    n[0].tag = "#root";
    stack.push_back(0);
  }
  bool InFrag(size_t pos) const { return pos >= fragA && pos < fragB; }
  int Top() const { return stack.back(); }
  int Add(Node&& x) {
    if (n.size() >= kMaxNodes) return truncated = true, -1;
    x.parent = Top();
    int i = (int)n.size();
    n.push_back(std::move(x));
    n[n[i].parent].kids.push_back(i);
    return i;
  }
  void Text(string t, size_t pos) {
    if (t.empty() || !InFrag(pos)) return;
    int top = Top();
    if (!n[top].kids.empty() && n[n[top].kids.back()].text) {  // (joined with the text before)
      n[n[top].kids.back()].value += t;
      return;
    }
    Node x;
    x.text = true;
    x.value = std::move(t);
    Add(std::move(x));
  }
  // pops to (and including) the innermost open `tag`, searching no further than a `stop` element; false: none open
  bool PopTo(std::initializer_list<const char*> tags, std::initializer_list<const char*> stops) {
    for (size_t k = stack.size(); k-- > 1;) {
      const string& t = n[stack[k]].tag;
      if (In(t, tags)) {
        stack.resize(k);
        return true;
      }
      if (In(t, stops)) return false;
    }
    return false;
  }
  void Open(string tag, std::vector<std::pair<string, string>>&& attrs, bool selfClose, size_t pos) {
    bool isVoid = IsVoid(tag) || selfClose;
    if (isVoid && !InFrag(pos)) return;
    // implied end tags
    if (ClosesP(tag)) PopTo({"p"}, {"td", "th", "table", "li", "blockquote", "div", "button", "#root"});
    if (tag == "li") PopTo({"li"}, {"ul", "ol", "table", "#root"});
    else if (tag == "dt" || tag == "dd") PopTo({"dt", "dd"}, {"dl", "table", "#root"});
    else if (tag == "tr") PopTo({"tr"}, {"table", "tbody", "thead", "tfoot", "#root"});
    else if (tag == "td" || tag == "th") PopTo({"td", "th"}, {"tr", "table", "#root"});
    else if (tag == "thead" || tag == "tbody" || tag == "tfoot") PopTo({"thead", "tbody", "tfoot"}, {"table", "#root"});
    else if (tag == "option") PopTo({"option"}, {"select", "#root"});
    Node x;
    x.tag = std::move(tag);
    x.attrs = std::move(attrs);
    x.frag = InFrag(pos);
    int i = Add(std::move(x));
    if (i < 0 || isVoid) return;
    if ((int)stack.size() >= kMaxDepth) return;  // (too deep: its content goes to the ancestor)
    stack.push_back(i);
  }
  void Close(const string& tag) {
    if (tag == "br" || tag == "p") {  // </br> is a <br>, </p> without <p> an empty paragraph: nothing to add
      if (tag == "br") Open("br", {}, false, fragA);
      else PopTo({"p"}, {"#root"});
      return;
    }
    if (tag == "li") return void(PopTo({"li"}, {"ul", "ol", "#root"}));
    if (tag == "td" || tag == "th") return void(PopTo({"td", "th"}, {"table", "#root"}));
    if (tag == "tr") return void(PopTo({"tr"}, {"table", "#root"}));
    for (size_t k = stack.size(); k-- > 1;)
      if (n[stack[k]].tag == tag) {
        stack.resize(k);
        return;
      }
  }
};

string LowerA(std::string_view s) {
  string o(s);
  for (char& c : o) c = (char)tolower((unsigned char)c);
  return o;
}
bool IStartsA(std::string_view s, std::string_view p) { return s.size() >= p.size() && _strnicmp(s.data(), p.data(), p.size()) == 0; }

// html -> tree; fragA / fragB: the copied part (positions in html)
void Parse(const string& html, Builder& b) {
  size_t n = std::min(html.size(), kMaxInput), i = 0;
  std::string_view s(html.data(), n);
  string textBuf;
  size_t textPos = 0;
  auto flush = [&] {
    if (!textBuf.empty()) b.Text(DecodeEntities(textBuf), textPos);
    textBuf.clear();
  };
  while (i < n && !b.truncated) {
    if (s[i] != '<') {
      size_t e = s.find('<', i);
      if (e == string::npos) e = n;
      // (text split at the fragment's edges)
      size_t cut = e;
      if (i < b.fragA && e > b.fragA) cut = b.fragA;
      else if (b.fragB != string::npos && i < b.fragB && e > b.fragB) cut = b.fragB;
      if (textBuf.empty()) textPos = i;
      if (b.InFrag(i) != b.InFrag(textPos)) flush(), textPos = i;
      textBuf.append(s.substr(i, cut - i));
      i = cut;
      continue;
    }
    // '<'
    if (s.substr(i, 4) == "<!--") {
      flush();
      size_t e = s.find("-->", i + 4);
      std::string_view body = s.substr(i + 4, (e == string::npos ? n : e) - i - 4);
      if (body.find("StartFragment") != string::npos && body.size() < 40) b.fragA = e == string::npos ? n : e + 3;
      else if (body.find("EndFragment") != string::npos && body.size() < 40) b.fragB = i;
      i = e == string::npos ? n : e + 3;
      continue;
    }
    if (i + 1 < n && (s[i + 1] == '!' || s[i + 1] == '?')) {  // doctype, Word's <![if …]> / <![endif]>, CDATA, <?xml?>
      flush();
      size_t e = s.find('>', i);
      std::string_view d = s.substr(i, (e == string::npos ? n : e + 1) - i);
      if (IStartsA(d, "<![if !supportLists]")) {  // Word's list marker ("1." / "·" and spaces) up to <![endif]>
        Node x;
        x.tag = "#marker";
        x.frag = b.InFrag(i);
        int k = b.Add(std::move(x));
        if (k >= 0 && (int)b.stack.size() < kMaxDepth) b.stack.push_back(k);
      } else if (IStartsA(d, "<![endif]")) {  // (closes the marker with whatever was left open in it)
        for (size_t m = b.stack.size(); m-- > 1;)
          if (b.n[b.stack[m]].tag == "#marker") {
            b.stack.resize(m);
            break;
          }
      } else if (IStartsA(d, "<![CDATA[")) {
        size_t ce = s.find("]]>", i);
        if (textBuf.empty()) textPos = i;
        textBuf += string(s.substr(i + 9, (ce == string::npos ? n : ce) - i - 9));
        flush();
        e = ce == string::npos ? n : ce + 2;
      }
      i = e == string::npos ? n : e + 1;
      continue;
    }
    bool close = i + 1 < n && s[i + 1] == '/';
    size_t k = i + (close ? 2 : 1);
    size_t ns = k;
    while (k < n && (isalnum((unsigned char)s[k]) || s[k] == ':' || s[k] == '-' || s[k] == '_' || s[k] == '.')) k++;
    if (k == ns) {  // not a tag: a literal '<'
      if (textBuf.empty()) textPos = i;
      textBuf += '<';
      i++;
      continue;
    }
    flush();
    string tag = LowerA(s.substr(ns, k - ns));
    // attributes
    std::vector<std::pair<string, string>> attrs;
    bool selfClose = false;
    while (k < n && s[k] != '>') {
      if (isspace((unsigned char)s[k])) {
        k++;
        continue;
      }
      if (s[k] == '/') {
        selfClose = k + 1 < n && s[k + 1] == '>';
        k++;
        continue;
      }
      size_t as = k;
      while (k < n && !isspace((unsigned char)s[k]) && s[k] != '=' && s[k] != '>' && !(s[k] == '/' && k + 1 < n && s[k + 1] == '>')) k++;
      string name = LowerA(s.substr(as, k - as));
      while (k < n && isspace((unsigned char)s[k])) k++;
      string val;
      if (k < n && s[k] == '=') {
        k++;
        while (k < n && isspace((unsigned char)s[k])) k++;
        if (k < n && (s[k] == '"' || s[k] == '\'')) {
          char q = s[k++];
          size_t ve = s.find(q, k);
          if (ve == string::npos) ve = n;
          val = string(s.substr(k, ve - k));
          k = ve < n ? ve + 1 : n;
        } else {
          size_t vs = k;
          while (k < n && !isspace((unsigned char)s[k]) && s[k] != '>') k++;
          val = string(s.substr(vs, k - vs));
        }
      }
      if (!name.empty() && attrs.size() < 64) attrs.emplace_back(std::move(name), DecodeEntities(val));
      if (k == as) k++;  // (no progress: skip the character)
    }
    size_t tagEnd = k < n ? k + 1 : n;
    if (close) {
      b.Close(tag);
      i = tagEnd;
      continue;
    }
    bool raw = In(tag, {"script", "style", "textarea", "title", "xmp", "noembed", "noframes", "noscript", "plaintext"});
    b.Open(tag, std::move(attrs), selfClose && !raw, i);
    i = tagEnd;
    if (raw && !selfClose) {  // raw text to </tag>
      string endTag = "</" + tag;
      size_t e = i;
      while ((e = s.find("</", e)) != string::npos && !IStartsA(s.substr(e), endTag)) e += 2;
      if (e == string::npos) e = n;
      std::string_view body = s.substr(i, e - i);
      bool decode = tag == "textarea" || tag == "title";
      if (b.Top() >= 0 && b.n[b.Top()].tag == tag) {
        b.Text(decode ? DecodeEntities(body) : string(body), i);
        b.stack.pop_back();
      }
      size_t ge = e < n ? s.find('>', e) : string::npos;
      i = ge == string::npos ? n : ge + 1;
    }
  }
  flush();
  // block-level flags (a parent is always before its children)
  for (size_t k2 = b.n.size(); k2-- > 1;) {
    Node& x = b.n[k2];
    if (!x.text && (IsBlockTag(x.tag) || x.block)) b.n[x.parent].block = true;
  }
}

// ---------------------------------------------------------------- inline pieces
// A paragraph is built as pieces: text (Markdown already), emphasis opening / closing marks and hard breaks; the marks
// become ** / * / ~~ where Markdown reads them as such (else <strong> / <em> / <del>, e.g. "**注意：**后文").
struct Piece {
  enum K : uint8_t { Text, Open, Close, Break } k = Text;
  char kind = 0;  // 'B' 'I' 'S'
  string s;
};
using Pieces = std::vector<Piece>;

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

// the code point at s[i] (UTF-8)
uint32_t CpAt(std::string_view s, size_t i, size_t* len = nullptr) {
  unsigned char c = (unsigned char)s[i];
  int nb = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
  if (i + nb > s.size()) nb = 1;
  uint32_t v = nb == 1 ? c : nb == 2 ? c & 31 : nb == 3 ? c & 15 : c & 7;
  for (int k = 1; k < nb; k++) v = v << 6 | ((unsigned char)s[i + k] & 63);
  if (len) *len = nb;
  return v;
}
// the code point that ends at s[i - 1]
uint32_t CpBefore(std::string_view s, size_t i) {
  if (!i) return 0;
  size_t k = i - 1;
  while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
  return CpAt(s, k);
}
bool PunctCp(uint32_t c) {
  if (c < 0x80) return c && ispunct((int)c);
  return (c >= 0x2000 && c <= 0x206F) || (c >= 0x3000 && c <= 0x303F) || (c >= 0xFF00 && c <= 0xFF0F) ||
         (c >= 0xFF1A && c <= 0xFF20) || (c >= 0xFF3B && c <= 0xFF40) || (c >= 0xFF5B && c <= 0xFF65) || c == 0xA1 ||
         c == 0xA7 || c == 0xAB || c == 0xB6 || c == 0xB7 || c == 0xBB || c == 0xBF;
}
bool SpaceCp(uint32_t c) { return c == 0 || c == ' ' || c == '\t' || c == '\n' || c == 0xA0 || c == 0x3000; }

// the last character of the pieces' text (0: none, or a hard break)
char LastChar(const Pieces& p) {
  for (size_t i = p.size(); i-- > 0;) {
    if (p[i].k == Piece::Break) return '\n';
    if (p[i].k == Piece::Text && !p[i].s.empty()) return p[i].s.back();
  }
  return 0;
}
void PushText(Pieces& p, const string& s) {
  if (s.empty()) return;
  if (!p.empty() && p.back().k == Piece::Text) p.back().s += s;
  else p.push_back({Piece::Text, 0, s});
}

const char* Mark(char kind) { return kind == 'B' ? "**" : kind == 'I' ? "*" : "~~"; }
const char* HtmlOpen(char kind) { return kind == 'B' ? "<strong>" : kind == 'I' ? "<em>" : "<del>"; }
const char* HtmlClose(char kind) { return kind == 'B' ? "</strong>" : kind == 'I' ? "</em>" : "</del>"; }

// pieces -> Markdown. breakAs: how a hard break is written ("\\\n", or "<br>" in table cells)
string Flatten(Pieces p, const char* breakAs) {
  // (an empty text piece before, between and after marks and breaks: the passes below then edit text pieces and never
  // insert, which on a paragraph of many marks was quadratic)
  {
    Pieces q;
    q.reserve(p.size() * 2 + 1);
    for (Piece& x : p) {
      if (x.k != Piece::Text && (q.empty() || q.back().k != Piece::Text)) q.push_back({Piece::Text, 0, {}});
      q.push_back(std::move(x));
    }
    if (q.empty() || q.back().k != Piece::Text) q.push_back({Piece::Text, 0, {}});
    p = std::move(q);
  }
  // spaces at the inner edges of a mark moved outside it (Markdown wants "**bold** text", not "**bold **text")
  for (int round = 0; round < 64; round++) {
    bool changed = false;
    for (size_t i = 0; i < p.size(); i++) {
      if (p[i].k == Piece::Open && i + 1 < p.size() && p[i + 1].k == Piece::Text && !p[i + 1].s.empty() && p[i + 1].s[0] == ' ') {
        size_t k = p[i + 1].s.find_first_not_of(' ');
        p[i + 1].s.erase(0, k == string::npos ? p[i + 1].s.size() : k);
        if (!(i > 0 && p[i - 1].k == Piece::Text && !p[i - 1].s.empty() && p[i - 1].s.back() == ' ')) {
          if (i > 0 && p[i - 1].k == Piece::Text) p[i - 1].s += ' ';
          else p.insert(p.begin() + i, Piece{Piece::Text, 0, " "}), i++;
        }
        changed = true;
      }
      if (p[i].k == Piece::Close && i > 0 && p[i - 1].k == Piece::Text && !p[i - 1].s.empty() && p[i - 1].s.back() == ' ') {
        while (!p[i - 1].s.empty() && p[i - 1].s.back() == ' ') p[i - 1].s.pop_back();
        if (!(i + 1 < p.size() && p[i + 1].k == Piece::Text && !p[i + 1].s.empty() && p[i + 1].s[0] == ' ')) {
          if (i + 1 < p.size() && p[i + 1].k == Piece::Text) p[i + 1].s.insert(0, " ");
          else p.insert(p.begin() + i + 1, Piece{Piece::Text, 0, " "});
        }
        changed = true;
      }
    }
    if (!changed) break;
  }
  // "<b>注意：</b>后文": a closing mark after punctuation and before a letter does not close in Markdown; a colon,
  // comma or full stop moved outside it does ("**注意**：后文"). (Quotes and brackets stay: <strong> then.)
  for (size_t i = 1; i < p.size(); i++) {
    if (p[i].k != Piece::Close || p[i - 1].k != Piece::Text || p[i - 1].s.empty()) continue;
    string& t = p[i - 1].s;
    uint32_t after = 0;
    if (i + 1 < p.size()) after = p[i + 1].k == Piece::Text ? (p[i + 1].s.empty() ? 0 : CpAt(p[i + 1].s, 0)) : p[i + 1].k == Piece::Break ? ' ' : '*';
    if (!after || SpaceCp(after) || PunctCp(after)) continue;
    size_t cut = t.size();
    for (;;) {
      if (!cut) break;
      size_t k = cut - 1;
      while (k > 0 && ((unsigned char)t[k] & 0xC0) == 0x80) k--;
      uint32_t c = CpAt(t, k);
      static const uint32_t movable[] = {':', ',', '.', ';', '!', '?', 0xFF1A, 0xFF0C, 0x3002, 0xFF1B, 0xFF01, 0xFF1F, 0x3001};
      if (std::find(std::begin(movable), std::end(movable), c) == std::end(movable)) break;
      cut = k;
    }
    if (cut == t.size() || cut == 0 || SpaceCp(CpBefore(t, cut)) || PunctCp(CpBefore(t, cut))) continue;
    string moved = t.substr(cut);
    t.resize(cut);
    if (i + 1 < p.size() && p[i + 1].k == Piece::Text) p[i + 1].s.insert(0, moved);
    else p.insert(p.begin() + i + 1, Piece{Piece::Text, 0, moved});
  }
  // pairs (the marks nest: they come from elements)
  std::vector<int> match(p.size(), -1), st;
  for (size_t i = 0; i < p.size(); i++) {
    if (p[i].k == Piece::Open) st.push_back((int)i);
    else if (p[i].k == Piece::Close && !st.empty()) match[st.back()] = (int)i, match[i] = st.back(), st.pop_back();
  }
  // the character next to a piece, looking left / right through marks (a mark counts as punctuation)
  auto left = [&](size_t i) -> uint32_t {
    for (size_t k = i; k-- > 0;) {
      if (p[k].k == Piece::Text) {
        if (!p[k].s.empty()) return CpBefore(p[k].s, p[k].s.size());
        continue;
      }
      return p[k].k == Piece::Break ? ' ' : '*';
    }
    return 0;
  };
  auto right = [&](size_t i) -> uint32_t {
    for (size_t k = i + 1; k < p.size(); k++) {
      if (p[k].k == Piece::Text) {
        if (!p[k].s.empty()) return CpAt(p[k].s, 0);
        continue;
      }
      return p[k].k == Piece::Break ? ' ' : '*';
    }
    return 0;
  };
  std::vector<uint8_t> mode(p.size(), 0);  // per mark: 0 Markdown, 1 HTML, 2 dropped (nothing inside)
  for (size_t i = 0; i < p.size(); i++) {
    if (p[i].k != Piece::Open) continue;
    int j = match[i];
    if (j < 0) {
      mode[i] = 2;
      continue;
    }
    bool empty = true;
    for (int k = (int)i + 1; k < j && empty; k++)
      if ((p[k].k == Piece::Text && p[k].s.find_first_not_of(' ') != string::npos) || p[k].k == Piece::Break) empty = false;
    if (empty) {
      mode[i] = mode[j] = 2;
      continue;
    }
    uint32_t before = left(i), first = right(i), last = left(j), after = right(j);
    bool openOk = !SpaceCp(first) && (!PunctCp(first) || SpaceCp(before) || PunctCp(before));
    bool closeOk = !SpaceCp(last) && (!PunctCp(last) || SpaceCp(after) || PunctCp(after));
    mode[i] = mode[j] = openOk && closeOk ? 0 : 1;
  }
  for (size_t i = 0; i < p.size(); i++)
    if ((p[i].k == Piece::Open || p[i].k == Piece::Close) && match[i] < 0) mode[i] = 2;
  string o;
  for (size_t i = 0; i < p.size(); i++) {
    const Piece& x = p[i];
    switch (x.k) {
      case Piece::Text: o += x.s; break;
      case Piece::Break: o += breakAs; break;
      case Piece::Open: o += mode[i] == 0 ? Mark(x.kind) : mode[i] == 1 ? HtmlOpen(x.kind) : ""; break;
      case Piece::Close: o += mode[i] == 0 ? Mark(x.kind) : mode[i] == 1 ? HtmlClose(x.kind) : ""; break;
    }
  }
  return o;
}

// ---------------------------------------------------------------- the converter
struct Ctx {
  int bold = 0, italic = 0, strike = 0;
  bool code = false;     // inside inline code: text only
  bool table = false;    // in a table cell: '|' escaped, breaks as <br>
  bool preWrap = false;  // white-space: pre-wrap / pre-line: line breaks kept
  bool heading = false;  // breaks as spaces
};

struct Conv {
  const std::vector<Node>& n;
  string base;  // the URL relative links resolve against ("" none)
  int omitted = 0;

  explicit Conv(const std::vector<Node>& nodes) : n(nodes) {}

  // ---- attributes, classes, styles
  const string* Attr(int i, const char* name) const {
    for (auto& a : n[i].attrs)
      if (a.first == name) return &a.second;
    return nullptr;
  }
  string AttrS(int i, const char* name) const {
    const string* a = Attr(i, name);
    return a ? *a : string();
  }
  bool HasClass(int i, std::string_view c) const {
    const string* a = Attr(i, "class");
    if (!a) return false;
    std::string_view s(*a);
    for (size_t p = 0; p < s.size();) {
      while (p < s.size() && IsSpace(s[p])) p++;
      size_t e = p;
      while (e < s.size() && !IsSpace(s[e])) e++;
      if (s.substr(p, e - p) == c) return true;
      p = e;
    }
    return false;
  }
  bool ClassHas(int i, std::string_view sub) const {
    const string* a = Attr(i, "class");
    return a && LowerA(*a).find(sub) != string::npos;
  }
  // a CSS property of the style attribute (lower case, trimmed; "" when not set)
  string Style(int i, std::string_view prop) const {
    const string* a = Attr(i, "style");
    if (!a) return {};
    string s = LowerA(*a);
    for (size_t p = 0; p < s.size();) {
      size_t e = s.find(';', p);
      if (e == string::npos) e = s.size();
      std::string_view d(s.data() + p, e - p);
      size_t c = d.find(':');
      if (c != string::npos) {
        std::string_view k = d.substr(0, c), v = d.substr(c + 1);
        while (!k.empty() && IsSpace(k.front())) k.remove_prefix(1);
        while (!k.empty() && IsSpace(k.back())) k.remove_suffix(1);
        while (!v.empty() && IsSpace(v.front())) v.remove_prefix(1);
        while (!v.empty() && IsSpace(v.back())) v.remove_suffix(1);
        if (k == prop) return string(v);
      }
      p = e + 1;
    }
    return {};
  }
  bool Mono(int i) const {
    string f = Style(i, "font-family");
    if (f.empty()) return false;
    size_t c = f.find(',');
    string first = f.substr(0, c);
    return first.find("mono") != string::npos || first.find("consolas") != string::npos || first.find("courier") != string::npos ||
           first.find("menlo") != string::npos || first.find("monaco") != string::npos || first.find("source code") != string::npos;
  }
  bool PreStyle(int i) const {
    string w = Style(i, "white-space");
    return w == "pre" || w == "pre-wrap" || w.rfind("pre ", 0) == 0;
  }
  bool Hidden(int i) const {
    if (n[i].text) return false;
    string d = Style(i, "display"), v = Style(i, "visibility"), m = Style(i, "mso-hide");
    if (d.rfind("none", 0) == 0 || v.rfind("hidden", 0) == 0 || m.rfind("all", 0) == 0) return true;
    if (Attr(i, "hidden")) return true;
    const string* ah = Attr(i, "aria-hidden");
    return ah && *ah == "true";
  }
  bool Dropped(int i) const {
    const string& t = n[i].tag;
    if (In(t, {"script", "style", "head", "title", "meta", "link", "noscript", "template", "svg", "button", "select", "option",
               "textarea", "input", "iframe", "object", "embed", "canvas", "video", "audio", "source", "track", "map",
               "area", "#marker", "clipboard-copy", "tool-tip", "base", "colgroup", "col", "frame", "frameset", "datalist",
               "progress", "meter", "slot"}))
      return true;
    // MathJax 2's rendering (its TeX is in the <script type="math/tex"> next to it)
    if (HasClass(i, "MathJax_Preview") || HasClass(i, "MathJax") || HasClass(i, "MathJax_Display") || HasClass(i, "MathJax_SVG") ||
        HasClass(i, "MathJax_CHTML") || HasClass(i, "MJX_Assistive_MathML"))
      return true;
    return false;
  }

  // ---- text content
  void TextOf(int i, string& o, int depth = 0) const {
    if (n[i].text) return void(o += n[i].value);
    if (depth > kMaxDepth + 4 || (depth && (n[i].tag == "script" || n[i].tag == "style"))) return;
    for (int k : n[i].kids) TextOf(k, o, depth + 1);
  }
  int Find(int i, const std::function<bool(int)>& pred, int depth = 0) const {
    for (int k : n[i].kids) {
      if (n[k].text) continue;
      if (pred(k)) return k;
      if (depth < kMaxDepth + 4)
        if (int f = Find(k, pred, depth + 1); f >= 0) return f;
    }
    return -1;
  }

  // ---- URLs
  string Resolve(string u) const {
    size_t a = u.find_first_not_of(" \t\r\n"), z = u.find_last_not_of(" \t\r\n");
    if (a == string::npos) return {};
    u = u.substr(a, z - a + 1);
    if (u[0] == '#' || base.empty()) return u;
    size_t c = u.find(':');
    if (c != string::npos && c > 0 && isalpha((unsigned char)u[0])) {
      bool scheme = true;
      for (size_t k = 0; k < c; k++)
        if (!isalnum((unsigned char)u[k]) && u[k] != '+' && u[k] != '-' && u[k] != '.') scheme = false;
      if (scheme) return u;
    }
    size_t se = base.find("://");
    if (se == string::npos) return u;
    string scheme = base.substr(0, se);
    size_t hostEnd = base.find_first_of("/?#", se + 3);
    string origin = base.substr(0, hostEnd);
    string path = hostEnd == string::npos ? "/" : base.substr(hostEnd);
    path = path.substr(0, path.find_first_of("?#"));
    if (path.empty()) path = "/";
    if (u.rfind("//", 0) == 0) return scheme + ":" + u;
    if (u[0] == '?') return origin + path + u;
    string joined = u[0] == '/' ? u : path.substr(0, path.rfind('/') + 1) + u;
    // ./ and ../ segments
    size_t q = joined.find_first_of("?#");
    string p = joined.substr(0, q), rest = q == string::npos ? "" : joined.substr(q);
    std::vector<string> segs;
    size_t s0 = 1;
    for (;;) {
      size_t e = p.find('/', s0);
      string seg = p.substr(s0, e == string::npos ? string::npos : e - s0);
      if (seg == "..") {
        if (!segs.empty()) segs.pop_back();
      } else if (seg != ".") segs.push_back(seg);
      if (e == string::npos) break;
      s0 = e + 1;
    }
    string out;
    for (auto& sg : segs) out += "/" + sg;
    if (out.empty()) out = "/";
    return origin + out + rest;
  }
  static string Dest(string u) {  // a link destination as Markdown writes it
    string o;
    for (char c : u) o += c == ' ' ? "%20" : c == '\n' || c == '\r' ? "" : string(1, c);
    int depth = 0;
    bool balanced = true;
    for (char c : o) {
      if (c == '(') depth++;
      else if (c == ')' && --depth < 0) balanced = false;
    }
    if (!balanced || depth || o.find_first_of("<>") != string::npos) {
      if (o.find_first_of("<>") == string::npos) return "<" + o + ">";
      string e;
      for (char c : o) e += c == '<' ? "%3C" : c == '>' ? "%3E" : string(1, c);
      return balanced && !depth ? e : "<" + e + ">";
    }
    return o;
  }

  // ---- escaping text for Markdown
  static string Escape(std::string_view s, const Ctx& c) {
    string o;
    int dollars = 0;
    for (char ch : s) dollars += ch == '$';
    for (size_t i = 0; i < s.size(); i++) {
      char ch = s[i];
      char next = i + 1 < s.size() ? s[i + 1] : 0, prev = i ? s[i - 1] : 0;
      switch (ch) {
        case '\\':  // (at the end too: what follows may be a hard break or a mark)
          o += !next || ispunct((unsigned char)next) ? "\\\\" : "\\";
          break;
        case '`':
        case '*':
        case '[':
        case ']':
        case '~':
          o += '\\', o += ch;
          break;
        case '_': {
          bool inWord = (isalnum((unsigned char)prev) || (unsigned char)prev >= 0x80) &&
                        (isalnum((unsigned char)next) || (unsigned char)next >= 0x80);
          if (!inWord) o += '\\';
          o += ch;
          break;
        }
        case '<':
          if (isalpha((unsigned char)next) || next == '/' || next == '!' || next == '?') o += '\\';
          o += ch;
          break;
        case '$':
          if (dollars >= 2) o += '\\';
          o += ch;
          break;
        case '&': {  // (any "&name;" too: Markdown reads all of HTML's named references, not only the ones known here)
          uint32_t cp;
          size_t k = i + 1;
          while (k < s.size() && k - i <= 32 && isalnum((unsigned char)s[k])) k++;
          bool named = k > i + 1 && isalpha((unsigned char)s[i + 1]) && k < s.size() && s[k] == ';';
          o += named || EntityAt(s, i, cp) ? "&amp;" : "&";
          break;
        }
        case '|':
          if (c.table) o += '\\';
          o += ch;
          break;
        default: o += ch;
      }
    }
    return o;
  }

  // text appended with HTML's white space rules (runs collapse; none at a line start)
  void AddText(Pieces& p, std::string_view t, const Ctx& c) {
    string norm;
    char last = LastChar(p);
    bool space = last == 0 || last == ' ' || last == '\n';
    for (size_t i = 0; i < t.size(); i++) {
      char ch = t[i];
      if (c.preWrap && ch == '\n') {
        if (!norm.empty()) PushText(p, c.code ? norm : Escape(norm, c));
        norm.clear();
        if (c.heading) {
          if (!space) PushText(p, " ");
        } else p.push_back({Piece::Break});
        space = true;
        continue;
      }
      if (IsSpace(ch) || (ch == '\xC2' && i + 1 < t.size() && t[i + 1] == '\xA0')) {  // (nbsp: a space)
        if (ch == '\xC2') i++;
        if (!space) norm += ' ';
        space = true;
        continue;
      }
      norm += ch;
      space = false;
    }
    if (!norm.empty()) PushText(p, c.code ? norm : Escape(norm, c));
  }

  // ---- math
  // TeX of a math element (KaTeX, MathJax 3, MathML, Wikipedia, Glance's own images); false: not math
  bool MathOf(int i, string& tex, bool& display) const {
    const Node& x = n[i];
    if (x.text) return false;
    auto annotation = [&](int r) {
      int a = Find(r, [&](int k) {
        if (n[k].tag != "annotation") return false;
        string e = LowerA(AttrS(k, "encoding"));
        return e.find("tex") != string::npos;
      });
      if (a < 0) return false;
      tex.clear();
      TextOf(a, tex);
      return true;
    };
    auto clean = [&] {
      size_t a = tex.find_first_not_of(" \t\r\n"), z = tex.find_last_not_of(" \t\r\n");
      tex = a == string::npos ? "" : tex.substr(a, z - a + 1);
      if (tex.rfind("{\\displaystyle", 0) == 0 && tex.back() == '}') {
        tex = tex.substr(14, tex.size() - 15);
        size_t b = tex.find_first_not_of(" ");
        tex = b == string::npos ? "" : tex.substr(b);
        display = display || false;
      } else if (tex.rfind("{\\textstyle", 0) == 0 && tex.back() == '}') tex = tex.substr(11, tex.size() - 12);
      size_t b = tex.find_first_not_of(" "), e = tex.find_last_not_of(" ");
      tex = b == string::npos ? "" : tex.substr(b, e - b + 1);
    };
    if (x.tag == "img" && x.frag && Attr(i, "data-tex")) {
      tex = AttrS(i, "data-tex");
      display = AttrS(i, "data-display") == "1";
      clean();
      return true;
    }
    if (HasClass(i, "katex-display") || HasClass(i, "katex")) {
      display = HasClass(i, "katex-display");
      if (!annotation(i)) {
        int ml = Find(i, [&](int k) { return HasClass(k, "katex-mathml"); });
        tex.clear();
        if (ml >= 0) TextOf(ml, tex);
        else return false;
      }
      clean();
      return true;
    }
    if (x.tag == "mjx-container") {
      display = AttrS(i, "display") == "true" || AttrS(i, "display") == "block";
      if (!annotation(i)) {
        int m = Find(i, [&](int k) { return n[k].tag == "math"; });
        if (m >= 0 && Attr(m, "alttext")) tex = AttrS(m, "alttext");
        else if (Attr(i, "data-latex")) tex = AttrS(i, "data-latex");
        else return false;
      }
      clean();
      return true;
    }
    if (HasClass(i, "mwe-math-element")) {  // Wikipedia: <math alttext> (hidden) and a fallback image
      int m = Find(i, [&](int k) { return n[k].tag == "math"; });
      if (m < 0) return false;
      display = AttrS(m, "display") == "block" || ClassHas(i, "display");
      if (!annotation(m)) tex = AttrS(m, "alttext");
      clean();
      return !tex.empty();
    }
    if (x.tag == "math") {
      display = AttrS(i, "display") == "block";
      if (!annotation(i)) {
        if (Attr(i, "alttext")) tex = AttrS(i, "alttext");
        else {
          tex.clear();
          TextOf(i, tex);
        }
      }
      clean();
      return true;
    }
    if (x.tag == "script") {
      string type = LowerA(AttrS(i, "type"));
      if (type.rfind("math/tex", 0) != 0) return false;
      display = type.find("mode=display") != string::npos;
      tex.clear();
      TextOf(i, tex);
      clean();
      return true;
    }
    return false;
  }
  static string InlineMath(const string& tex, bool display) {
    string t;
    for (char c : tex) t += c == '\n' || c == '\r' ? ' ' : c;
    return display ? "$$" + t + "$$" : "$" + t + "$";
  }

  // ---- inline content
  void Inline(int i, Pieces& p, Ctx c, int depth = 0) {
    const Node& x = n[i];
    if (x.text) {
      AddText(p, x.value, c);
      return;
    }
    if (depth > kMaxDepth + 8) return;
    string tex;
    bool display = false;
    if (!c.code && MathOf(i, tex, display)) {
      if (!tex.empty()) {
        char last = LastChar(p);
        if (display && last && last != ' ' && last != '\n') PushText(p, " ");
        PushText(p, InlineMath(tex, display));
      }
      return;
    }
    if (Dropped(i) || Hidden(i)) return;
    const string& t = x.tag;
    if (t == "br") {
      if (c.code || c.heading) {
        if (LastChar(p) != ' ') PushText(p, " ");
      } else p.push_back({Piece::Break});
      return;
    }
    if (t == "img") return Image(i, p);
    if (c.code) {  // (inline code: the text only)
      for (int k : x.kids) Inline(k, p, c, depth + 1);
      return;
    }
    if (t == "code" || t == "kbd" || t == "samp" || t == "tt" || (t == "span" && Mono(i))) {
      Pieces q;
      Ctx cc = c;
      cc.code = true;
      for (int k : x.kids) Inline(k, q, cc, depth + 1);
      string s;
      for (auto& pc : q) s += pc.k == Piece::Text ? pc.s : " ";
      size_t a = s.find_first_not_of(' '), z = s.find_last_not_of(' ');
      if (a == string::npos) {
        if (!s.empty() && LastChar(p) != ' ') PushText(p, " ");
        return;
      }
      string lead = a ? " " : "", trail = z + 1 < s.size() ? " " : "";
      s = s.substr(a, z - a + 1);
      size_t run = 0, longest = 0;
      for (char ch : s) run = ch == '`' ? run + 1 : 0, longest = std::max(longest, run);
      string tick(longest + 1, '`');
      bool pad = s.front() == '`' || s.back() == '`';
      string span = tick + (pad ? " " : "") + s + (pad ? " " : "") + tick;
      if (c.table) {  // ('|' in a table cell must be escaped even in code)
        string e;
        for (char ch : span) e += ch == '|' ? "\\|" : string(1, ch);
        span = e;
      }
      char last = LastChar(p);
      PushText(p, (lead.empty() || last == ' ' || last == '\n' || !last ? "" : lead) + span + trail);
      return;
    }
    if (t == "a") {
      string href = AttrS(i, "href");
      string low = LowerA(href);
      Pieces q;
      for (int k : x.kids) Inline(k, q, c, depth + 1);
      bool hasText = false;
      for (auto& pc : q)
        if ((pc.k == Piece::Text && pc.s.find_first_not_of(' ') != string::npos)) hasText = true;
      if (!hasText) {  // (an anchor without text: the permalink icons of headings)
        if (!q.empty() && LastChar(p) != ' ') PushText(p, " ");
        return;
      }
      if (href.empty() || low.rfind("javascript:", 0) == 0 || !x.frag) {
        for (auto& pc : q) pc.k == Piece::Text ? PushText(p, pc.s) : p.push_back(pc);
        return;
      }
      // (leading / trailing spaces outside the brackets)
      bool lead = !q.empty() && q.front().k == Piece::Text && !q.front().s.empty() && q.front().s[0] == ' ';
      bool trail = !q.empty() && q.back().k == Piece::Text && !q.back().s.empty() && q.back().s.back() == ' ';
      if (lead) q.front().s.erase(0, q.front().s.find_first_not_of(' '));
      if (trail) q.back().s.erase(q.back().s.find_last_not_of(' ') + 1);
      string inner = Flatten(q, c.table ? "<br>" : " ");
      string url = Resolve(href);
      if (lead && LastChar(p) != ' ' && LastChar(p) != '\n' && LastChar(p)) PushText(p, " ");
      string plainInner;
      for (auto& pc : q)
        if (pc.k == Piece::Text) plainInner += pc.s;
      if ((plainInner == url || plainInner == Escape(url, c)) && (IStartsA(url, "http://") || IStartsA(url, "https://")) &&
          url.find_first_of(" <>") == string::npos)
        PushText(p, "<" + url + ">");
      else PushText(p, "[" + inner + "](" + Dest(url) + ")");
      if (trail) PushText(p, " ");
      return;
    }
    // emphasis
    char kind = 0;
    string fw = Style(i, "font-weight"), fs = Style(i, "font-style"), td = Style(i, "text-decoration");
    if (td.empty()) td = Style(i, "text-decoration-line");
    bool normalWeight = fw == "normal" || fw == "400" || fw == "300" || fw == "lighter";
    if (((t == "b" || t == "strong") && !normalWeight) || fw == "bold" || fw == "bolder" || fw == "600" || fw == "700" || fw == "800" || fw == "900")
      kind = 'B';
    bool ital = ((t == "i" || t == "em" || t == "cite" || t == "var" || t == "dfn") && fs != "normal") || fs == "italic" || fs == "oblique";
    bool strike = t == "s" || t == "del" || t == "strike" || td.find("line-through") != string::npos;
    if (t == "sub" || t == "sup") {  // (Markdown has none: kept as HTML, which the preview shows)
      Pieces q;
      for (int k : x.kids) Inline(k, q, c, depth + 1);
      string inner = Flatten(q, " ");
      if (inner.find_first_not_of(' ') != string::npos) PushText(p, "<" + t + ">" + inner + "</" + t + ">");
      return;
    }
    Ctx cc = c;
    std::vector<char> marks;
    if (kind == 'B' && !c.bold) marks.push_back('B'), cc.bold++;
    if (ital && !c.italic && !c.heading) marks.push_back('I'), cc.italic++;
    if (strike && !c.strike) marks.push_back('S'), cc.strike++;
    if (PreStyle(i) || ClassHas(i, "whitespace-pre")) cc.preWrap = true;
    size_t at = p.size();
    for (char m : marks) p.push_back({Piece::Open, m, {}});
    for (int k : x.kids) Inline(k, p, cc, depth + 1);
    if (!marks.empty() && p.size() == at + marks.size()) return void(p.resize(at));  // (nothing inside: no marks)
    for (size_t m = marks.size(); m-- > 0;) p.push_back({Piece::Close, marks[m], {}});
  }

  void Image(int i, Pieces& p) {
    string tex;
    bool display = false;
    if (MathOf(i, tex, display)) {
      if (!tex.empty()) PushText(p, InlineMath(tex, display));
      return;
    }
    string src = n[i].frag ? AttrS(i, "data-md-src") : "";
    if (src.empty()) src = AttrS(i, "src");
    if (src.empty() || IStartsA(src, "data:image/gif;base64,R0lGOD")) src = AttrS(i, "data-src");  // (lazy loading)
    if (src.empty()) {
      string set = AttrS(i, "srcset");
      src = set.substr(0, set.find_first_of(" ,"));
    }
    string alt = AttrS(i, "alt");
    Ctx c;
    string altMd;
    for (char ch : alt) altMd += ch == '\n' || ch == '\r' ? ' ' : ch;
    altMd = Escape(altMd, c);
    if (src.empty()) return;
    if (IStartsA(src, "data:")) {
      if (src.size() > kMaxDataUri) {
        omitted++;
        PushText(p, "![" + altMd + "]()");
        return;
      }
      PushText(p, "![" + altMd + "](" + Dest(src) + ")");  // (utf8 SVG ones have spaces, quotes, '<')
      return;
    }
    if (!Attr(i, "data-md-src")) src = Resolve(src);
    PushText(p, "![" + altMd + "](" + Dest(src) + ")");
  }

  // ---- blocks
  static void Push(std::vector<string>& out, string b) {
    size_t a = b.find_first_not_of(" \n"), z = b.find_last_not_of(" \n");
    if (a == string::npos) return;
    b = b.substr(a, z - a + 1);
    // a code block's language label written just before it (Claude.ai, some blogs): dropped
    if (b.rfind("```", 0) == 0 && !out.empty()) {
      size_t le = b.find('\n');
      string lang = LowerA(b.substr(b.find_first_not_of('`'), le == string::npos ? string::npos : le - b.find_first_not_of('`')));
      string prev = LowerA(out.back());
      if (!lang.empty() && prev.rfind(lang, 0) == 0) {
        string rest = prev.substr(lang.size());
        size_t ra = rest.find_first_not_of(' ');
        rest = ra == string::npos ? "" : rest.substr(ra);
        if (rest.empty() || rest == "copy" || rest == "copy code" || rest == "\xE5\xA4\x8D\xE5\x88\xB6" ||
            rest == "\xE5\xA4\x8D\xE5\x88\xB6\xE4\xBB\xA3\xE7\xA0\x81")  // 复制 / 复制代码
          out.pop_back();
      }
    }
    out.push_back(std::move(b));
  }

  // a finished paragraph: marks resolved, lines trimmed, what would read as a block marker at a line start escaped
  static string Para(const Pieces& p, const Ctx& c) {
    // (hard breaks at the ends dropped)
    size_t a = 0, z = p.size();
    while (a < z && (p[a].k == Piece::Break || (p[a].k == Piece::Text && p[a].s.find_first_not_of(' ') == string::npos))) a++;
    while (z > a && (p[z - 1].k == Piece::Break || (p[z - 1].k == Piece::Text && p[z - 1].s.find_first_not_of(' ') == string::npos))) z--;
    if (a >= z) return {};
    Pieces q(p.begin() + a, p.begin() + z);
    string s = Flatten(q, c.table ? "<br>" : c.heading ? " " : "\\\n");
    if (c.table) {
      size_t f = s.find_first_not_of(' '), l = s.find_last_not_of(' ');
      return f == string::npos ? "" : s.substr(f, l - f + 1);
    }
    string o;
    for (size_t pos = 0; pos <= s.size();) {
      size_t e = s.find('\n', pos);
      string line = s.substr(pos, e == string::npos ? string::npos : e - pos);
      size_t f = line.find_first_not_of(' ');
      line = f == string::npos ? "" : line.substr(f);
      bool hb = line.size() >= 1 && line.back() == '\\' && e != string::npos;
      while (!hb && !line.empty() && line.back() == ' ') line.pop_back();
      if (!line.empty() && !c.heading) {  // (after "## " nothing reads as a block marker)
        char c0 = line[0];
        char c1 = line.size() > 1 ? line[1] : 0;
        // ("--" / "---": a setext underline after a line, or a rule)
        bool dashes = c0 == '-' && line.find_first_not_of("- ") == string::npos;
        if (c0 == '#' || c0 == '>' || c0 == '=' || dashes || ((c0 == '-' || c0 == '+') && (c1 == ' ' || c1 == 0))) line.insert(0, "\\");
        else if (isdigit((unsigned char)c0)) {
          size_t d = 0;
          while (d < line.size() && d < 9 && isdigit((unsigned char)line[d])) d++;
          if (d < line.size() && (line[d] == '.' || line[d] == ')') && (d + 1 == line.size() || line[d + 1] == ' ')) line.insert(d, "\\");
        }
      }
      if (!o.empty()) o += '\n';
      o += line;
      if (e == string::npos) break;
      pos = e + 1;
    }
    return o;
  }

  void Flush(Pieces& para, std::vector<string>& out, const Ctx& c) {
    if (para.empty()) return;
    Push(out, Para(para, c));
    para.clear();
  }

  string LangOf(int pre) const {
    auto fromClass = [&](int i, string& lang) {
      const string* cl = Attr(i, "class");
      for (const char* a : {"data-lang", "data-language", "data-code-language"})
        if (const string* v = Attr(i, a); v && !v->empty()) return lang = LowerA(*v), true;
      if (!cl) return false;
      string s = *cl;
      for (size_t p = 0; p < s.size();) {
        while (p < s.size() && IsSpace(s[p])) p++;
        size_t e = p;
        while (e < s.size() && !IsSpace(s[e])) e++;
        string tok = s.substr(p, e - p);
        for (const char* pre2 : {"language-", "lang-", "highlight-source-", "highlight-text-", "brush:"}) {
          if (tok.rfind(pre2, 0) == 0 && tok.size() > strlen(pre2)) {
            lang = LowerA(tok.substr(strlen(pre2)));
            while (!lang.empty() && (lang.back() == ';' || lang.back() == ',')) lang.pop_back();
            return !lang.empty();
          }
        }
        p = e;
      }
      return false;
    };
    string lang;
    if (fromClass(pre, lang)) return lang;
    int code = Find(pre, [&](int k) { return n[k].tag == "code"; });
    if (code >= 0 && fromClass(code, lang)) return lang;
    for (int a = n[pre].parent, up = 0; a > 0 && up < 3; a = n[a].parent, up++)
      if (fromClass(a, lang)) return lang;
    return {};
  }

  // a <pre>'s text: white space kept, <br> and block boundaries as line breaks, line numbers and buttons left out
  void PreText(int i, string& o, int depth = 0) const {
    if (n[i].text) {
      for (size_t k = 0; k < n[i].value.size(); k++) {
        char ch = n[i].value[k];
        if (ch == '\xC2' && k + 1 < n[i].value.size() && n[i].value[k + 1] == '\xA0') o += ' ', k++;
        else if (ch != '\r') o += ch;
      }
      return;
    }
    if (depth > kMaxDepth + 8) return;
    const string& t = n[i].tag;
    if (t == "br") return void(o += '\n');
    if (Dropped(i) || Hidden(i) || ClassHas(i, "line-number") || ClassHas(i, "linenumber") || ClassHas(i, "lineno") ||
        ClassHas(i, "line-numbers-rows") || Style(i, "user-select") == "none")
      return;
    bool blk = In(t, {"div", "p", "li", "tr", "h1", "h2", "h3", "h4", "h5", "h6"});
    if (blk && !o.empty() && o.back() != '\n') o += '\n';
    for (int k : n[i].kids) PreText(k, o, depth + 1);
    if (blk && !o.empty() && o.back() != '\n') o += '\n';
  }

  string CodeBlock(int pre, const string& langIn) {
    string lang = langIn;
    string text;
    // the <code> inside (ChatGPT puts its header and copy button in the <pre> too)
    std::vector<int> codes;
    std::function<void(int, int)> collect = [&](int i, int d) {
      for (int k : n[i].kids) {
        if (n[k].text) continue;
        if (n[k].tag == "code") codes.push_back(k);
        else if (d < kMaxDepth) collect(k, d + 1);
      }
    };
    if (n[pre].tag == "code") codes.push_back(pre);
    else collect(pre, 0);
    if (!codes.empty()) {
      for (size_t k = 0; k < codes.size(); k++) {
        if (k && !text.empty() && text.back() != '\n') text += '\n';
        PreText(codes[k], text);
      }
    } else PreText(pre, text);
    if (!text.empty() && text[0] == '\n') text.erase(0, 1);
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ' || text.back() == '\t')) text.pop_back();
    size_t run = 0, longest = 0;
    for (char ch : text) run = ch == '`' ? run + 1 : 0, longest = std::max(longest, run);
    string fence(std::max<size_t>(3, longest + 1), '`');
    for (char& ch : lang)
      if (IsSpace(ch) || ch == '`') ch = '-';
    return fence + lang + "\n" + text + "\n" + fence;
  }

  static string Indent(const string& s, size_t w, bool firstToo = false) {
    string o, pad(w, ' ');
    bool first = true;
    for (size_t p = 0; p <= s.size();) {
      size_t e = s.find('\n', p);
      string line = s.substr(p, e == string::npos ? string::npos : e - p);
      if (!first) o += '\n';
      if ((!first || firstToo) && !line.empty()) o += pad;
      o += line;
      first = false;
      if (e == string::npos) break;
      p = e + 1;
    }
    return o;
  }

  // a list item's Markdown (blocks joined; nested lists tight under their paragraph)
  string Item(const std::vector<string>& blocks) {
    string o;
    for (size_t k = 0; k < blocks.size(); k++) {
      if (k) {
        const string& b = blocks[k];
        size_t d = b.find_first_not_of("0123456789");  // ("1. " is a list; "3.14 …" a paragraph, kept apart)
        bool list = b.rfind("- ", 0) == 0 || b == "-" || b.rfind("-\n", 0) == 0 ||
                    (d > 0 && d <= 9 && d < b.size() && (b[d] == '.' || b[d] == ')') && (d + 1 == b.size() || b[d + 1] == ' ' || b[d + 1] == '\n'));
        o += list ? "\n" : "\n\n";
      }
      o += blocks[k];
    }
    return o;
  }

  string List(int el, int depth) {
    bool ordered = n[el].tag == "ol";
    long start = 1;
    if (ordered && Attr(el, "start")) start = std::clamp(atol(AttrS(el, "start").c_str()), 0L, 999999999L);
    std::vector<std::vector<int>> items;
    for (int k : n[el].kids) {
      if (n[k].text) {
        if (n[k].value.find_first_not_of(" \t\r\n") == string::npos) continue;
        if (items.empty()) items.emplace_back();
        items.back().push_back(k);
        continue;
      }
      if (n[k].tag == "li") items.push_back({k});
      else {
        if (Dropped(k) || Hidden(k)) continue;
        if (items.empty()) items.emplace_back();
        items.back().push_back(k);
      }
    }
    // (Markdown's numbers have at most 9 digits)
    start = std::max(0L, std::min(start, 999999999L - (long)std::min<size_t>(items.size(), 999999999) + 1));
    string o;
    long num = start;
    for (auto& it : items) {
      std::vector<string> blocks;
      Pieces para;
      Ctx c;
      bool task = false, checked = false;
      if (it.size() == 1 && n[it[0]].tag == "li") {
        int li = it[0];
        // a task item: a checkbox before any text
        int cb = Find(li, [&](int k) { return n[k].tag == "input" && LowerA(AttrS(k, "type")) == "checkbox"; });
        if (cb >= 0) {
          string before;
          // (only when no text precedes it)
          std::function<bool(int)> walk = [&](int i) {
            for (int k : n[i].kids) {
              if (k == cb) return true;
              if (n[k].text) before += n[k].value;
              else if (walk(k)) return true;
            }
            return false;
          };
          walk(li);
          if (before.find_first_not_of(" \t\r\n\xC2\xA0") == string::npos) task = true, checked = Attr(cb, "checked") != nullptr;
        }
        Blocks(n[li].kids, blocks, para, c, depth + 1);
      } else
        Blocks(it, blocks, para, c, depth + 1);
      Flush(para, blocks, c);
      string body = Item(blocks);
      // ☐ / ☑ written as text (Glance's own rich text, Word): a task item
      for (const char* box : {"\xE2\x98\x90", "\xE2\x98\x91", "\xE2\x98\x92"}) {  // ☐ ☑ ☒
        if (body.rfind(box, 0) == 0) {
          task = true;
          checked = strcmp(box, "\xE2\x98\x90") != 0;
          body.erase(0, 3);
          if (!body.empty() && body[0] == ' ') body.erase(0, 1);
          break;
        }
      }
      string marker = ordered ? std::to_string(num++) + "." : "-";
      if (task) body = string(checked ? "[x] " : "[ ] ") + body;
      if (!o.empty()) o += '\n';
      o += marker + (body.empty() ? "" : " " + Indent(body, marker.size() + 1));
    }
    return o;
  }

  // Word's list paragraphs (style mso-list: lN levelM; the marker in a <![if !supportLists]> section)
  bool MsoItem(int i) const {
    if (n[i].text || (n[i].tag != "p" && n[i].tag != "h1" && n[i].tag != "h2" && n[i].tag != "h3")) return false;
    string m = Style(i, "mso-list");
    return !m.empty() && m.find("level") != string::npos && m != "none";
  }
  string MsoList(const std::vector<int>& paras, int depth) {
    std::vector<size_t> widths;
    std::vector<long> counters;
    string o;
    for (int pi : paras) {
      string m = Style(pi, "mso-list");
      size_t lv = m.find("level");
      int level = std::clamp(lv == string::npos ? 1 : atoi(m.c_str() + lv + 5), 1, 9);
      int mk = Find(pi, [&](int k) { return n[k].tag == "#marker"; });
      string marker;
      if (mk >= 0) TextOf(mk, marker);
      string mt;
      for (size_t k = 0; k < marker.size(); k++) {
        if (marker[k] == '\xC2' && k + 1 < marker.size() && marker[k + 1] == '\xA0') {
          k++;
          continue;
        }
        if (!IsSpace(marker[k])) mt += marker[k];
      }
      bool digit = mt.find_first_of("0123456789") != string::npos;
      bool letters = mt.size() >= 2 && mt.size() <= 6 && (mt.back() == '.' || mt.back() == ')') && isalpha((unsigned char)mt[0]);
      bool cjk = mt.find("\xE3\x80\x81") != string::npos;  // "一、"
      bool ordered = digit || letters || cjk;
      widths.resize(level, 2);
      counters.resize(level, 0);
      if ((size_t)level < counters.size()) counters.resize(level);
      long num = ++counters[level - 1];
      string mark = ordered ? std::to_string(num) + "." : "-";
      widths[level - 1] = mark.size() + 1;
      size_t indent = 0;
      for (int l = 0; l < level - 1; l++) indent += widths[l];
      Pieces para;
      Ctx c;
      for (int k : n[pi].kids)
        if (k != mk) Inline(k, para, c, depth + 1);
      string body = Para(para, c);
      if (!o.empty()) o += '\n';
      o += string(indent, ' ') + mark + (body.empty() ? "" : " " + Indent(body, indent + mark.size() + 1));
    }
    return o;
  }

  void Table(int el, std::vector<string>& out, int depth) {
    std::vector<int> rows;
    bool nested = false;
    std::function<void(int, int)> walk = [&](int i, int d) {
      for (int k : n[i].kids) {
        if (n[k].text) continue;
        if (n[k].tag == "tr") {
          rows.push_back(k);
          if (Find(k, [&](int q) { return n[q].tag == "table"; }) >= 0) nested = true;
        } else if (n[k].tag == "table") nested = true;
        else if (d < 4 && In(n[k].tag, {"thead", "tbody", "tfoot"})) walk(k, d + 1);
      }
    };
    walk(el, 0);
    std::vector<std::vector<int>> cells;
    size_t cols = 0;
    for (int r : rows) {
      std::vector<int> row;
      for (int k : n[r].kids)
        if (!n[k].text && (n[k].tag == "td" || n[k].tag == "th")) {
          row.push_back(k);
          int span = std::clamp(atoi(AttrS(k, "colspan").c_str()), 1, 64);
          for (int s2 = 1; s2 < span; s2++) row.push_back(-1);
        }
      if (row.empty()) continue;
      cols = std::max(cols, row.size());
      cells.push_back(std::move(row));
    }
    // a layout table (one cell, or tables in it): its content as blocks
    if (cells.empty() || nested || (cells.size() == 1 && cols == 1)) {
      Pieces para;
      Ctx c;
      Blocks(n[el].kids, out, para, c, depth + 1);
      Flush(para, out, c);
      return;
    }
    auto cellMd = [&](int k) -> string {
      if (k < 0) return {};
      std::vector<string> blocks;
      Pieces para;
      Ctx c;
      c.table = true;
      Blocks(n[k].kids, blocks, para, c, depth + 1);
      Flush(para, blocks, c);
      string s;
      for (auto& b : blocks) {
        if (!s.empty()) s += "<br>";
        for (char ch : b) {
          if (ch == '\n') s += "<br>";
          else s += ch;
        }
      }
      // '|' outside what Escape already took care of (code blocks, lists in cells)
      string e;
      for (size_t q = 0; q < s.size(); q++) {
        if (s[q] == '|' && (q == 0 || s[q - 1] != '\\')) e += "\\|";
        else e += s[q];
      }
      return e;
    };
    auto align = [&](int k) -> int {
      if (k < 0) return 0;
      string a = LowerA(AttrS(k, "align"));
      if (a.empty()) a = Style(k, "text-align");
      return a == "center" ? 1 : a == "right" ? 2 : a == "left" ? 3 : 0;
    };
    string o;
    for (size_t r = 0; r < cells.size(); r++) {
      string line = "|";
      for (size_t col = 0; col < cols; col++) {
        string md = col < cells[r].size() ? cellMd(cells[r][col]) : "";
        line += " " + md + (md.empty() ? "" : " ") + "|";
      }
      o += line + "\n";
      if (r == 0) {
        string sep = "|";
        for (size_t col = 0; col < cols; col++) {
          int a = col < cells[0].size() ? align(cells[0][col]) : 0;
          sep += a == 1 ? " :---: |" : a == 2 ? " ---: |" : a == 3 ? " :--- |" : " --- |";
        }
        o += sep + "\n";
      }
    }
    o.pop_back();
    Push(out, o);
  }

  // children as blocks: text and inline elements gather into para (flushed at the next block)
  void Blocks(const std::vector<int>& kids, std::vector<string>& out, Pieces& para, const Ctx& c, int depth) {
    if (depth > kMaxDepth + 8) return;
    for (size_t idx = 0; idx < kids.size(); idx++) {
      int k = kids[idx];
      const Node& x = n[k];
      if (x.text) {
        AddText(para, x.value, c);
        continue;
      }
      const string& t = x.tag;
      string tex;
      bool display = false;
      if (MathOf(k, tex, display)) {
        if (tex.empty()) continue;
        if (display && !c.table) {
          Flush(para, out, c);
          Push(out, "$$\n" + tex + "\n$$");
        } else {
          if (display && LastChar(para) && LastChar(para) != ' ') PushText(para, " ");
          PushText(para, InlineMath(tex, display));
        }
        continue;
      }
      if (Dropped(k) || Hidden(k)) continue;
      if (x.frag && Attr(k, "data-mermaid") && t != "img") {  // Glance's own diagrams: their source back
        Flush(para, out, c);
        string src = AttrS(k, "data-mermaid");
        size_t run = 0, longest = 0;
        for (char ch : src) run = ch == '`' ? run + 1 : 0, longest = std::max(longest, run);
        string fence(std::max<size_t>(3, longest + 1), '`');
        Push(out, fence + "mermaid\n" + src + "\n" + fence);
        continue;
      }
      if (c.table && In(t, {"pre", "ul", "ol", "table", "blockquote", "h1", "h2", "h3", "h4", "h5", "h6", "hr"})) {
        // (in a cell: one paragraph per block, as text)
        if (t == "hr") continue;
        Flush(para, out, c);
        if (t == "pre") {
          string s;
          PreText(k, s);
          Pieces q;
          Ctx cc = c;
          cc.code = true;
          for (char& ch : s)
            if (ch == '\n') ch = ' ';
          AddText(q, s, cc);
          string code;
          for (auto& pc : q) code += pc.s;
          if (!code.empty()) Push(out, "`" + code + "`");
          continue;
        }
        if (t == "ul" || t == "ol") {
          string l = List(k, depth);
          Push(out, l);
          continue;
        }
        Blocks(x.kids, out, para, c, depth + 1);
        Flush(para, out, c);
        continue;
      }
      if (t.size() == 2 && t[0] == 'h' && t[1] >= '1' && t[1] <= '6') {
        Flush(para, out, c);
        Pieces q;
        Ctx cc = c;
        cc.heading = true;
        for (int kk : x.kids) Inline(kk, q, cc, depth + 1);
        string s = Para(q, cc);
        // ("C #": '#'s at the end after a space would be read as the heading's closing sequence)
        size_t hs = s.find_last_not_of('#');
        if (!s.empty() && s.back() == '#' && (hs == string::npos || s[hs] == ' ')) s.insert(hs + 1, "\\");
        if (!s.empty()) Push(out, string(t[1] - '0', '#') + " " + s);
        continue;
      }
      if (t == "pre" || t == "xmp" || t == "listing" || (In(t, {"div", "code"}) && PreStyle(k) && Mono(k)) ||
          (t == "code" && (ClassHas(k, "language-") || ClassHas(k, "hljs")) && [&] {
            string s;
            TextOf(k, s);
            return s.find('\n') != string::npos;
          }())) {
        Flush(para, out, c);
        Push(out, CodeBlock(k, LangOf(k)));
        continue;
      }
      bool alert = t == "div" && HasClass(k, "markdown-alert");  // GitHub's alerts: "> [!NOTE]"
      if (t == "blockquote" || alert) {
        Flush(para, out, c);
        std::vector<string> sub;
        Pieces q;
        Ctx cc;
        std::vector<int> kids2;
        string kind;
        for (int kk : x.kids)
          if (!alert || !HasClass(kk, "markdown-alert-title")) kids2.push_back(kk);
        if (alert)
          for (const char* a : {"note", "tip", "important", "warning", "caution"})
            if (HasClass(k, string("markdown-alert-") + a)) kind = a;
        Blocks(kids2, sub, q, cc, depth + 1);
        Flush(q, sub, cc);
        if (!kind.empty()) {
          for (char& ch : kind) ch = (char)toupper((unsigned char)ch);
          sub.insert(sub.begin(), "[!" + kind + "]");
        }
        string body;
        for (size_t bi = 0; bi < sub.size(); bi++) body += (bi == 0 ? "" : bi == 1 && !kind.empty() ? "\n" : "\n\n") + sub[bi];
        string o;
        for (size_t p = 0; p <= body.size();) {
          size_t e = body.find('\n', p);
          string line = body.substr(p, e == string::npos ? string::npos : e - p);
          if (!o.empty()) o += '\n';
          o += line.empty() ? ">" : "> " + line;
          if (e == string::npos) break;
          p = e + 1;
        }
        if (!body.empty()) Push(out, o);
        continue;
      }
      if (t == "ul" || t == "ol" || t == "menu" || t == "dir") {
        Flush(para, out, c);
        Push(out, List(k, depth));
        continue;
      }
      if (t == "li") {  // (an item outside a list)
        Flush(para, out, c);
        std::vector<string> sub;
        Pieces q;
        Ctx cc;
        Blocks(x.kids, sub, q, cc, depth + 1);
        Flush(q, sub, cc);
        string body = Item(sub);
        Push(out, "-" + (body.empty() ? string() : " " + Indent(body, 2)));
        continue;
      }
      if (t == "table") {
        Flush(para, out, c);
        Table(k, out, depth);
        continue;
      }
      if (t == "hr") {
        Flush(para, out, c);
        Push(out, "---");
        continue;
      }
      if (MsoItem(k)) {  // Word's lists: a run of list paragraphs
        Flush(para, out, c);
        std::vector<int> run;
        size_t j = idx;
        for (; j < kids.size(); j++) {
          int q = kids[j];
          if (n[q].text) {
            if (n[q].value.find_first_not_of(" \t\r\n") != string::npos) break;
            continue;
          }
          if (!MsoItem(q)) break;
          run.push_back(q);
        }
        Push(out, MsoList(run, depth));
        idx = j - 1;
        continue;
      }
      if (t == "dt" || t == "summary") {  // a term / a summary: a bold paragraph
        Flush(para, out, c);
        Ctx cc = c;
        para.push_back({Piece::Open, 'B', {}});
        cc.bold++;
        for (int kk : x.kids) Inline(kk, para, cc, depth + 1);
        para.push_back({Piece::Close, 'B', {}});
        Flush(para, out, c);
        continue;
      }
      if (IsBlockTag(t) || t == "#root" || x.block) {  // a container (or an inline element holding blocks)
        bool real = IsBlockTag(t);
        if (real) Flush(para, out, c);
        Ctx cc = c;
        if (PreStyle(k) || ClassHas(k, "whitespace-pre")) cc.preWrap = true;
        Blocks(x.kids, out, para, cc, depth + 1);
        if (real) Flush(para, out, cc);
        continue;
      }
      if (t == "br") {
        para.push_back({Piece::Break});
        continue;
      }
      Inline(k, para, c, depth + 1);
    }
  }
};

// CF_HTML header: the HTML, the fragment's place in it and the source URL
void ParseHeader(const string& payload, string& html, size_t& fragA, size_t& fragB, string& url) {
  fragA = 0, fragB = string::npos;
  if (payload.rfind("Version:", 0) != 0) {
    html = payload;
    return;
  }
  long long sh = -1, eh = -1, sf = -1, ef = -1;
  size_t p = 0, hdrEnd = 0;  // (offsets into the header itself are not taken)
  while (p < payload.size() && payload[p] != '<') {
    size_t e = payload.find('\n', p);
    if (e == string::npos) e = payload.size();
    string line = payload.substr(p, e - p);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t c = line.find(':');
    if (c != string::npos) {
      string k = line.substr(0, c), v = line.substr(c + 1);
      if (k == "StartHTML") sh = atoll(v.c_str());
      else if (k == "EndHTML") eh = atoll(v.c_str());
      else if (k == "StartFragment") sf = atoll(v.c_str());
      else if (k == "EndFragment") ef = atoll(v.c_str());
      else if (k == "SourceURL") url = v;
      hdrEnd = std::min(e + 1, payload.size());
    }
    p = e + 1;
  }
  long long size = (long long)payload.size(), hdr = (long long)hdrEnd;
  if (sh >= hdr && sh < size) {
    long long end = eh > sh && eh <= size ? eh : size;
    html = payload.substr((size_t)sh, (size_t)(end - sh));
    if (sf >= sh && ef >= sf && ef <= end) fragA = (size_t)(sf - sh), fragB = (size_t)(ef - sh);
  } else if (sf >= hdr && ef > sf && ef <= size) {
    html = payload.substr((size_t)sf, (size_t)(ef - sf));
  } else
    html = payload.substr(std::min(p, payload.size()));
}

struct TestHtml {
  bool on = false;
  string payload;
};
TestHtml& Th() {
  static TestHtml t;
  return t;
}
}  // namespace

// ================================================================ API
string DecodeEntities(std::string_view s) {
  if (s.find('&') == string::npos) return string(s);
  string o;
  o.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    uint32_t cp;
    size_t len = s[i] == '&' ? EntityAt(s, i, cp) : 0;
    if (!len) {
      o += s[i];
      continue;
    }
    Utf8(o, cp);
    i += len - 1;
  }
  return o;
}

Result Convert(const string& payload, const string& sourceUrl) {
  Result res;
  string html, url = sourceUrl;
  size_t fa, fb;
  ParseHeader(payload, html, fa, fb, url);
  if (html.size() >= 3 && html.compare(0, 3, "\xEF\xBB\xBF") == 0) html.erase(0, 3), fa = fa >= 3 ? fa - 3 : 0, fb = fb == string::npos ? fb : fb >= 3 ? fb - 3 : 0;
  Builder b;
  // the fragment markers, when present, are exact (the header's offsets are used when they are missing)
  bool markers = html.find("<!--StartFragment") != string::npos;
  if (!markers) b.fragA = fa, b.fragB = fb;
  Parse(html, b);
  Conv cv(b.n);
  // <base href> before the source URL
  for (size_t i = 1; i < b.n.size(); i++)
    if (!b.n[i].text && b.n[i].tag == "base") {
      for (auto& a : b.n[i].attrs)
        if (a.first == "href") url = a.second;
      break;
    }
  if (url.find("://") == string::npos) url.clear();
  cv.base = url;
  std::vector<string> out;
  Pieces para;
  Ctx c;
  cv.Blocks(b.n[0].kids, out, para, c, 0);
  cv.Flush(para, out, c);
  string md;
  for (auto& blk : out) md += (md.empty() ? "" : "\n\n") + blk;
  // "\n" line ends (CR LF from attribute values and TeX), valid UTF-8 without NULs: what the editor's text may hold
  string clean;
  clean.reserve(md.size());
  for (size_t i = 0; i < md.size();) {
    unsigned char c = (unsigned char)md[i];
    if (c == '\r') {
      clean += '\n';
      i += i + 1 < md.size() && md[i + 1] == '\n' ? 2 : 1;
      continue;
    }
    if (c < 0x80) {
      if (c) clean += (char)c;
      i++;
      continue;
    }
    size_t nb = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
    bool ok = nb && i + nb <= md.size();
    for (size_t k = 1; ok && k < nb; k++) ok = ((unsigned char)md[i + k] & 0xC0) == 0x80;
    if (ok && nb >= 3) {
      unsigned char c1 = (unsigned char)md[i + 1];
      ok = !(c == 0xE0 && c1 < 0xA0) && !(c == 0xED && c1 > 0x9F) && !(c == 0xF0 && c1 < 0x90) && !(c == 0xF4 && c1 > 0x8F);
    }
    if (!ok) {
      clean += "\xEF\xBF\xBD";
      i++;
      continue;
    }
    clean.append(md, i, nb);
    i += nb;
  }
  res.markdown = std::move(clean);
  res.omittedImages = cv.omitted;
  return res;
}

bool ClipboardHtml(HWND owner, string& payload) {
  payload.clear();
  if (Th().on) {
    payload = Th().payload;
    return !payload.empty();
  }
  static UINT cf = RegisterClipboardFormatW(L"HTML Format");
  if (!IsClipboardFormatAvailable(cf)) return false;
  bool open = false;  // (a clipboard manager may hold it for a moment right after a copy)
  for (int k = 0; k < 8 && !(open = OpenClipboard(owner) != 0); k++) Sleep(25);
  if (!open) return false;
  if (HANDLE h = GetClipboardData(cf)) {
    size_t n = GlobalSize(h);
    if (const char* p = (const char*)GlobalLock(h)) {
      size_t len = strnlen(p, std::min(n, kMaxInput + 4096));
      payload.assign(p, len);
      GlobalUnlock(h);
    }
  }
  CloseClipboard();
  return !payload.empty();
}

bool ClipboardHasHtml() {
  if (Th().on) return !Th().payload.empty();
  static UINT cf = RegisterClipboardFormatW(L"HTML Format");
  return IsClipboardFormatAvailable(cf) != 0;
}

void SetTestHtml(bool on, const string& payload) {
  Th().on = on;
  Th().payload = payload;
}
bool TestMode() { return Th().on; }

wstring Remote(const wstring& arg) {
  std::vector<wstring> a;
  for (auto& p : Split(arg, L'|'))
    if (!Trim(p).empty()) a.push_back(Trim(p));
  if (a.size() == 1) {
    a.clear();
    for (auto& p : Split(arg, L' '))
      if (!Trim(p).empty()) a.push_back(Trim(p));
  }
  if (!a.empty() && a[0] == L"fuzz") {  // fuzz [iterations] [seed]: random tag soup; time and the largest output
    int iters = a.size() > 1 ? _wtoi(a[1].c_str()) : 200;
    uint32_t seed = a.size() > 2 ? (uint32_t)_wtoi(a[2].c_str()) : 1;
    auto rnd = [&] { return seed = seed * 1664525u + 1013904223u, seed >> 8; };
    static const char* parts[] = {"<p>", "</p>", "<div>", "</div>", "<ul>", "<li>", "</ul>", "<ol start=3>", "</li>", "<b>", "</b>",
                                  "<i>", "</em>", "<table>", "<tr>", "<td>", "<th align=center>", "</table>", "<pre><code class=\"language-js\">",
                                  "</code></pre>", "<blockquote>", "</blockquote>", "<a href=\"/x y\">", "</a>", "<img src=a.png alt=\"x\">",
                                  "<br>", "<hr>", "text ", "*_`[]|$ ", "&amp;", "&#x4E2D;", "&bogus;", "<!-- c -->", "<!--", "<script>",
                                  "</script>", "<span class=\"katex\"><annotation encoding=\"application/x-tex\">x^2</annotation></span>",
                                  "<h2>", "</h2>", "<![if !supportLists]>", "<![endif]>", "<p style='mso-list:l0 level2 lfo1'>",
                                  "<input type=checkbox checked>", "<", ">", "\"", "'", "<x-y z=1/>", "\xE4\xB8\xAD\xE6\x96\x87",
                                  "<code>", "</code>", "<sup>", "</sup>", "<s>", "</s>", "\n", "  "};
    size_t biggest = 0;
    uint64_t t0 = NowMs();
    for (int it = 0; it < iters; it++) {
      string h;
      int len = 1 + rnd() % 400;
      for (int k = 0; k < len; k++) h += parts[rnd() % (sizeof parts / sizeof *parts)];
      if (it % 50 == 0) {  // deep nesting and long runs
        for (int k = 0; k < 5000; k++) h += k % 2 ? "<div>" : "<span><b>";
        for (int k = 0; k < 3000; k++) h += "<li>";
        h += string(100000, 'x');
      }
      biggest = std::max(biggest, Convert(h).markdown.size());
    }
    return Format(L"ok %d iterations in %llu ms; largest output %llu bytes", iters, (unsigned long long)(NowMs() - t0),
                  (unsigned long long)biggest);
  }
  if (a.size() < 2 || a.size() > 3) return L"error: htmlmd <in.html> | <out.md> [| sourceURL] | fuzz [n] [seed]";
  string in;
  if (!ReadAll(a[0], in)) return L"error: cannot read " + a[0];
  uint64_t t0 = NowMs();
  Result r = Convert(in, a.size() > 2 ? Narrow(a[2]) : "");
  uint64_t ms = NowMs() - t0;
  if (!WriteAtomic(a[1], r.markdown + "\n")) return L"error: cannot write " + a[1];
  return Format(L"ok %llu bytes in %llu ms; omitted images %d", (unsigned long long)r.markdown.size(), (unsigned long long)ms,
                r.omittedImages);
}
}  // namespace htmlmd
