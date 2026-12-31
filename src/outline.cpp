#include "outline.h"

#include "chrome.h"
#include "editor.h"
#include "languages.h"
#include "markdown.h"
#include "pdfview.h"
#include "settings.h"
#include "symbols.h"
#include "workbench.h"

namespace {
enum : UINT_PTR { kTimerSwitch = 1, kTimerText = 2, kTimerCaret = 3, kTimerLoad = 4 };
using outline::kMaxBytes;    // above: no outline (the editor stops extracting symbols there too)
using outline::kAsyncBytes;  // above: computed on a worker thread
constexpr int kMaxNodes = 20000;

const wchar_t* const kNoEditor = L"没有打开的编辑器。";
const wchar_t* const kTooBig = L"文件太大，无法显示大纲。";
const wchar_t* const kUnsupported = L"不支持此文件类型的大纲。";
const wchar_t* const kNotText = L"活动编辑器不是文本文件，没有大纲。";
const wchar_t* const kLoading = L"正在加载文件...";
const wchar_t* const kNoSource = L"预览的文档已关闭，没有大纲。";
constexpr size_t kMarkdownMaxBytes = 32u << 20;  // (headings are cheap to find: large Markdown documents have them too)

// The document whose outline a group shows: its current one; for a Markdown preview, the document it previews (the
// outline then follows the preview's scrolling and moves the preview). `preview` says which.
DocPtr OutlineDoc(EditorGroup* g, bool& preview) {
  preview = false;
  DocPtr d = g ? g->CurrentPtr() : nullptr;
  if (d && d->kind == DocKind::Preview && !d->svgPreview && !d->csvTable && g->md) {
    preview = true;
    return d->source.lock();
  }
  return d;
}

// What a node is (code symbols map onto the first kinds; the rest are Markdown / JSON / YAML).
enum class OK : uint8_t {
  Function, Method, Class, Struct, Interface, Enum, Type, Namespace, Variable, Constant, Macro, Field, EnumMember,
  Heading, Object, Array, String, Number, Boolean, Null,
};
enum class Mode { Code, Markdown, Json, Yaml };

OK KindOf(sym::Kind k) {
  switch (k) {
    case sym::Kind::Function: return OK::Function;
    case sym::Kind::Method: return OK::Method;
    case sym::Kind::Class: return OK::Class;
    case sym::Kind::Struct: return OK::Struct;
    case sym::Kind::Interface: return OK::Interface;
    case sym::Kind::Enum: return OK::Enum;
    case sym::Kind::Type: return OK::Type;
    case sym::Kind::Namespace: return OK::Namespace;
    case sym::Kind::Constant: return OK::Constant;
    case sym::Kind::Macro: return OK::Macro;
    case sym::Kind::Field: return OK::Field;
    default: return OK::Variable;
  }
}
bool IsTypeOK(OK k) {
  return k == OK::Class || k == OK::Struct || k == OK::Interface || k == OK::Enum || k == OK::Type || k == OK::Namespace;
}
bool IsFuncOK(OK k) { return k == OK::Function || k == OK::Method; }

const wchar_t* KindLabel(OK k) {
  switch (k) {
    case OK::Function: return L"函数";
    case OK::Method: return L"方法";
    case OK::Class: return L"类";
    case OK::Struct: return L"结构";
    case OK::Interface: return L"接口";
    case OK::Enum: return L"枚举";
    case OK::Type: return L"类型";
    case OK::Namespace: return L"命名空间";
    case OK::Variable: return L"变量";
    case OK::Constant: return L"常量";
    case OK::Macro: return L"宏";
    case OK::Field: return L"字段";
    case OK::EnumMember: return L"枚举成员";
    case OK::Heading: return L"标题";
    case OK::Object: return L"对象";
    case OK::Array: return L"数组";
    case OK::String: return L"字符串";
    case OK::Number: return L"数字";
    case OK::Boolean: return L"布尔值";
    case OK::Null: return L"null";
  }
  return L"";
}

// codicon symbol-* glyphs; code kinds use the symbol pickers' icons (sym::KindIcon)
wchar_t KindGlyph(OK k) {
  switch (k) {
    case OK::Function: return sym::KindIcon(sym::Kind::Function);
    case OK::Method: return sym::KindIcon(sym::Kind::Method);
    case OK::Class: return sym::KindIcon(sym::Kind::Class);
    case OK::Struct: return sym::KindIcon(sym::Kind::Struct);
    case OK::Interface: return sym::KindIcon(sym::Kind::Interface);
    case OK::Enum: return sym::KindIcon(sym::Kind::Enum);
    case OK::Type: return sym::KindIcon(sym::Kind::Type);
    case OK::Namespace: return sym::KindIcon(sym::Kind::Namespace);
    case OK::Variable: return sym::KindIcon(sym::Kind::Variable);
    case OK::Constant: return sym::KindIcon(sym::Kind::Constant);
    case OK::Macro: return sym::KindIcon(sym::Kind::Macro);
    case OK::Field: return sym::KindIcon(sym::Kind::Field);
    case OK::EnumMember: return 0xEB5E;  // symbol-enum-member
    case OK::Heading: return 0xEA93;     // symbol-string (as VS Code's Markdown outline)
    case OK::Object: return 0xEA8B;      // symbol-namespace ({})
    case OK::Array: return 0xEA8A;       // symbol-array
    case OK::String: return 0xEA93;      // symbol-string
    case OK::Number: return 0xEA90;      // symbol-numeric
    case OK::Boolean: return 0xEA8F;     // symbol-boolean
    case OK::Null: return 0xEB63;        // symbol-misc
  }
  return ic::Variable;
}

// VS Code's symbol icon colors
D2D1_COLOR_F KindColor(OK k) {
  bool dk = g_theme.dark;
  switch (k) {
    case OK::Function:
    case OK::Method: return Hex(dk ? 0xB180D7 : 0x652D90);
    case OK::Class:
    case OK::Enum:
    case OK::Struct:
    case OK::Type: return Hex(dk ? 0xEE9D28 : 0xD67E00);
    case OK::Interface:
    case OK::Field:
    case OK::Variable:
    case OK::EnumMember: return Hex(dk ? 0x75BEFF : 0x007ACC);
    default: return g_theme.fgMuted;
  }
}

// order of the kinds when sorting by kind
int KindRank(OK k) {
  switch (k) {
    case OK::Namespace: return 0;
    case OK::Class: case OK::Struct: case OK::Interface: case OK::Type: return 1;
    case OK::Enum: return 2;
    case OK::Method: case OK::Function: return 3;
    case OK::Field: return 4;
    case OK::Variable: return 5;
    case OK::Constant: return 6;
    case OK::EnumMember: return 7;
    case OK::Macro: return 8;
    case OK::Heading: return 9;
    case OK::Object: return 10;
    case OK::Array: return 11;
    default: return 12;
  }
}

// UTF-16 code units of UTF-8 bytes [a, b)
int Col16(std::string_view s, size_t a, size_t b) {
  int n = 0;
  for (size_t i = a; i < b && i < s.size(); i++) {
    unsigned char c = (unsigned char)s[i];
    if ((c & 0xC0) == 0x80) continue;
    n += c >= 0xF0 ? 2 : 1;
  }
  return n;
}

struct LineIndex {
  std::vector<int> nl;  // offsets of '\n'
  explicit LineIndex(std::string_view s) {
    const char* p = s.data();
    const char* e = p + s.size();
    while (p < e) {
      const char* q = (const char*)memchr(p, '\n', e - p);
      if (!q) break;
      nl.push_back((int)(q - s.data()));
      p = q + 1;
    }
  }
  int Of(int pos) const { return (int)(std::lower_bound(nl.begin(), nl.end(), pos) - nl.begin()); }
};

bool IdByte(char c) { return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; }

// "namespace a::b" / "namespace Demo.App": the extractor names it by its last part; shown whole
wstring QualifiedName(std::string_view text, int pos, const wstring& name) {
  int a = pos;
  for (int guard = 0; guard < 16; guard++) {
    int k = a;
    if (k >= 1 && text[k - 1] == '.') k -= 1;
    else if (k >= 2 && text[k - 1] == ':' && text[k - 2] == ':') k -= 2;
    else break;
    int e = k;
    while (k > 0 && IdByte(text[k - 1])) k--;
    if (k == e) break;
    a = k;
  }
  if (a == pos) return name;
  return Widen(text.substr(a, pos - a)) + name;
}

string LastSeg(const string& c) {
  size_t a = c.rfind("::");
  size_t b = c.rfind('.');
  size_t cut = string::npos;
  if (a != string::npos) cut = a + 2;
  if (b != string::npos && (cut == string::npos || b + 1 > cut)) cut = b + 1;
  return cut == string::npos ? c : c.substr(cut);
}
}  // namespace

struct OutlineView::Node {
  wstring name;
  string u8;         // name as extracted (code: grouping by container)
  string container;  // code: enclosing type / namespace as extracted
  OK kind = OK::Variable;
  bool decl = false;       // a declaration only (prototype)
  bool synthetic = false;  // a group made for out-of-line members (A::f) whose type is not defined in this text
  bool dropped = false;
  int line = 0, col16 = 0, len16 = 0;  // where the name is (0-based line, UTF-16 column / length)
  int endLine = 0;                     // last line of what it covers (follow the caret)
  int pos = 0;                         // byte offset (order)
  int parent = -1, depth = 0;
  std::vector<int> kids;
  wstring key;  // identifies the node across recomputations (expansion state, selection)
};

struct OutlineTree {
  std::vector<OutlineView::Node> nodes;
  std::vector<int> roots;
  std::shared_ptr<sym::DocSymbols> syms;  // extracted here (offered to the editor's cache), null when reused
  wstring empty;                          // message when there are no nodes
};

namespace {
using Node = OutlineView::Node;
using Built = OutlineView::Built;

// ---------------------------------------------------------------- code (symbols.h)
void BuildCode(const std::vector<sym::Symbol>& syms, std::string_view text, Built& b) {
  LineIndex li(text);
  auto& N = b.nodes;
  std::vector<int> stack, stackEnd;  // open bodies (node, end offset)
  for (auto& s : syms) {
    if (s.local || s.kind == sym::Kind::Param || s.kind == sym::Kind::Local || s.name.empty()) continue;
    if (s.decl && sym::IsTypeKind(s.kind) && s.bodyEnd < 0) continue;  // forward declaration: class Foo;
    if ((int)N.size() >= kMaxNodes) break;
    while (!stack.empty() && stackEnd.back() <= s.pos) {
      stack.pop_back();
      stackEnd.pop_back();
    }
    Node n;
    n.u8 = s.name;
    n.name = Widen(s.name);
    if (s.kind == sym::Kind::Namespace) n.name = QualifiedName(text, s.pos, n.name);
    n.container = s.container;
    n.kind = KindOf(s.kind);
    n.decl = s.decl;
    n.line = s.line;
    n.col16 = s.col16;
    n.len16 = (int)Widen(s.name).size() - (s.name[0] == '~' ? 1 : 0);  // a destructor's column is its class name's
    n.pos = s.pos;
    n.endLine = s.bodyEnd > s.pos ? std::max(s.line, li.Of(s.bodyEnd - 1)) : s.line;
    n.parent = stack.empty() ? -1 : stack.back();
    if (n.kind == OK::Constant && n.parent >= 0 && N[n.parent].kind == OK::Enum) n.kind = OK::EnumMember;
    int idx = (int)N.size();
    N.push_back(std::move(n));
    if (s.bodyEnd > s.pos) {
      stack.push_back(idx);
      stackEnd.push_back(s.bodyEnd);
    }
  }
  // Members whose container is not the enclosing range: under the ancestor of that name (Python's self.x in a
  // method), under the type of that name defined elsewhere in the text (Go methods, Rust impl blocks, C++ A::f
  // after class A), or else under a group named after the container (C++ A::f with A declared in a header).
  std::unordered_map<string, int> typeByName;
  for (int i = 0; i < (int)N.size(); i++)
    if (IsTypeOK(N[i].kind)) typeByName.emplace(N[i].u8, i);
  auto within = [&](int node, int anc) {  // node == anc or below it
    for (int k = node, guard = 0; k >= 0 && guard < 4096; k = N[k].parent, guard++)
      if (k == anc) return true;
    return false;
  };
  std::map<std::pair<int, string>, int> groups;
  int n0 = (int)N.size();
  for (int i = 0; i < n0; i++) {
    if (N[i].container.empty()) continue;
    string last = LastSeg(N[i].container);
    int a = N[i].parent;
    while (a >= 0 && N[a].u8 != last) a = N[a].parent;
    if (a >= 0) {
      N[i].parent = a;
      continue;
    }
    auto it = typeByName.find(last);
    if (it != typeByName.end() && !within(it->second, i)) {
      N[i].parent = it->second;
      continue;
    }
    auto key = std::make_pair(N[i].parent, N[i].container);
    auto g = groups.find(key);
    if (g == groups.end()) {
      Node gn;
      gn.u8 = N[i].container;
      gn.name = Widen(N[i].container);
      gn.kind = OK::Class;
      gn.synthetic = true;
      gn.line = N[i].line;
      gn.col16 = N[i].col16;
      gn.pos = N[i].pos;
      gn.endLine = N[i].endLine;
      gn.parent = N[i].parent;
      N.push_back(std::move(gn));
      g = groups.emplace(key, (int)N.size() - 1).first;
    }
    N[g->second].endLine = std::max(N[g->second].endLine, N[i].endLine);
    N[i].parent = g->second;
  }
}

// ---------------------------------------------------------------- Markdown headings
wstring CleanHeading(std::string_view raw) {
  string out;
  for (size_t i = 0; i < raw.size(); i++) {
    char c = raw[i];
    if (c == '`') continue;
    if ((c == '*' || c == '_') && i + 1 < raw.size() && raw[i + 1] == c) {
      i++;
      continue;
    }
    if (c == '!' && i + 1 < raw.size() && raw[i + 1] == '[') continue;
    if (c == '[') {  // [text](url) -> text
      size_t close = raw.find(']', i + 1);
      if (close != string::npos && close + 1 < raw.size() && raw[close + 1] == '(') {
        size_t end = raw.find(')', close + 2);
        if (end != string::npos) {
          out.append(raw.substr(i + 1, close - i - 1));
          i = end;
          continue;
        }
      }
    }
    out += c;
  }
  return Trim(Widen(out));
}

void BuildMarkdown(std::string_view s, Built& b) {
  auto& N = b.nodes;
  struct Open {
    int level, node;
  };
  std::vector<Open> st;
  bool fence = false;
  char fch = 0;
  size_t flen = 0;
  bool prevPara = false;
  std::string_view prevText;
  size_t prevIndent = 0;
  int prevLine = -1, line = 0, lastLine = 0;
  bool front = false;
  auto add = [&](int level, int ln, std::string_view raw, int col16) {
    if ((int)N.size() >= kMaxNodes) return;
    while (!st.empty() && st.back().level >= level) {
      N[st.back().node].endLine = std::max(N[st.back().node].line, ln - 1);
      st.pop_back();
    }
    Node n;
    n.kind = OK::Heading;
    n.name = CleanHeading(raw);
    if (n.name.empty()) n.name = L"(空标题)";
    n.line = ln;
    n.col16 = col16;
    n.len16 = (int)Widen(raw).size();
    n.pos = (int)(raw.data() - s.data());
    n.endLine = ln;
    n.parent = st.empty() ? -1 : st.back().node;
    N.push_back(std::move(n));
    st.push_back({level, (int)N.size() - 1});
  };
  size_t i = 0;
  while (i <= s.size()) {
    size_t e = s.find('\n', i);
    if (e == string::npos) e = s.size();
    std::string_view L = s.substr(i, e - i);
    if (!L.empty() && L.back() == '\r') L.remove_suffix(1);
    size_t ind = 0;
    while (ind < L.size() && L[ind] == ' ') ind++;
    std::string_view t = L.substr(ind);
    bool blank = t.find_first_not_of(" \t") == string::npos;
    if (!blank) lastLine = line;
    if (line == 0 && (L == "---" || L == "+++")) {
      front = true;  // front matter
    } else if (front) {
      if (L == "---" || L == "+++" || L == "...") front = false;
    } else if (fence) {
      size_t k = 0;
      while (k < t.size() && t[k] == fch) k++;
      if (k >= flen && t.substr(k).find_first_not_of(" \t") == string::npos) fence = false;
      prevPara = false;
    } else if (ind <= 3 && t.size() >= 3 && (t.starts_with("```") || t.starts_with("~~~"))) {
      fence = true;
      fch = t[0];
      flen = 0;
      while (flen < t.size() && t[flen] == fch) flen++;
      prevPara = false;
    } else if (ind <= 3 && !t.empty() && t[0] == '#') {
      size_t n = 0;
      while (n < t.size() && t[n] == '#') n++;
      if (n <= 6 && (n == t.size() || t[n] == ' ' || t[n] == '\t')) {
        size_t a = n;
        while (a < t.size() && (t[a] == ' ' || t[a] == '\t')) a++;
        size_t z = t.size();
        while (z > a && (t[z - 1] == ' ' || t[z - 1] == '\t')) z--;
        size_t h = z;  // closing #s preceded by a space
        while (h > a && t[h - 1] == '#') h--;
        if (h < z && (h == a || t[h - 1] == ' ' || t[h - 1] == '\t')) {
          z = h;
          while (z > a && (t[z - 1] == ' ' || t[z - 1] == '\t')) z--;
        }
        add((int)n, line, t.substr(a, z - a), (int)(ind + a));
        prevPara = false;
      } else prevPara = true;
    } else if (ind <= 3 && prevPara && !t.empty() && (t[0] == '=' || t[0] == '-') &&
               t.find_first_not_of(t[0]) >= t.find_last_not_of(" \t") + 1) {
      // setext heading: the previous paragraph line underlined with === or ---
      std::string_view pt = prevText;
      while (!pt.empty() && (pt.back() == ' ' || pt.back() == '\t')) pt.remove_suffix(1);
      add(t[0] == '=' ? 1 : 2, prevLine, pt, (int)prevIndent);
      prevPara = false;
    } else {
      bool listy = t.starts_with("- ") || t.starts_with("* ") || t.starts_with("+ ") || t.starts_with(">") ||
                   t.starts_with("|") || t.starts_with("<") || (!t.empty() && isdigit((unsigned char)t[0]) && t.find(". ") < 4);
      prevPara = !blank && ind <= 3 && !listy;
      if (prevPara) {
        prevText = t;
        prevIndent = ind;
        prevLine = line;
      }
    }
    if (e == s.size()) break;
    i = e + 1;
    line++;
  }
  for (auto& o : st) N[o.node].endLine = std::max(N[o.node].line, lastLine);
}

// ---------------------------------------------------------------- JSON keys (objects, not inside arrays)
OK ScalarKind(std::string_view v) {
  if (v.empty()) return OK::String;
  if (v[0] == '"' || v[0] == '\'') return OK::String;
  if (v[0] == '{') return OK::Object;
  if (v[0] == '[') return OK::Array;
  if (v == "true" || v == "false" || v == "yes" || v == "no" || v == "True" || v == "False") return OK::Boolean;
  if (v == "null" || v == "~" || v == "Null" || v == "NULL") return OK::Null;
  if (isdigit((unsigned char)v[0]) || ((v[0] == '-' || v[0] == '+' || v[0] == '.') && v.size() > 1 && isdigit((unsigned char)v[1])))
    return OK::Number;
  return OK::String;
}

void BuildJson(std::string_view s, Built& b) {
  auto& N = b.nodes;
  struct Ctx {
    char type;
    int owner;  // key node whose value this is; -2 the top-level value; -1 not shown (inside an array)
  };
  std::vector<Ctx> st;
  int line = 0;
  size_t lineStart = 0, n = s.size(), i = 0;
  int pendingKey = -1;  // a shown key waiting for its value
  auto skipWs = [&]() {
    while (i < n) {
      char c = s[i];
      if (c == '\n') {
        line++;
        lineStart = ++i;
      } else if (c == ' ' || c == '\t' || c == '\r') i++;
      else if (c == '/' && i + 1 < n && s[i + 1] == '/') {
        while (i < n && s[i] != '\n') i++;
      } else if (c == '/' && i + 1 < n && s[i + 1] == '*') {
        i += 2;
        while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) {
          if (s[i] == '\n') line++, lineStart = i + 1;
          i++;
        }
        i = std::min(n, i + 2);
      } else break;
    }
  };
  while (true) {
    skipWs();
    if (i >= n) break;
    char c = s[i];
    if (c == '{' || c == '[') {
      int owner = pendingKey >= 0 ? pendingKey : st.empty() ? -2 : -1;
      if (pendingKey >= 0) N[pendingKey].kind = c == '{' ? OK::Object : OK::Array;
      pendingKey = -1;
      if (st.size() < 64) st.push_back({c, owner});
      else return;  // nested too deep: keep what was found
      i++;
    } else if (c == '}' || c == ']') {
      if (!st.empty()) {
        if (st.back().owner >= 0) N[st.back().owner].endLine = line;
        st.pop_back();
      }
      pendingKey = -1;
      i++;
    } else if (c == '"') {
      size_t a = ++i;
      int kLine = line;
      size_t kLineStart = lineStart;
      while (i < n && s[i] != '"' && s[i] != '\n') i += s[i] == '\\' ? 2 : 1;
      size_t z = std::min(i, n);
      if (i < n && s[i] == '"') i++;
      size_t save = i;
      int saveLine = line;
      size_t saveLs = lineStart;
      skipWs();
      bool isKey = i < n && s[i] == ':' && !st.empty() && st.back().type == '{';
      if (isKey) {
        i++;
        pendingKey = -1;
        if ((st.back().owner >= 0 || st.back().owner == -2) && (int)N.size() < kMaxNodes) {
          Node nd;
          nd.name = Widen(s.substr(a, z - a));
          nd.kind = OK::String;
          nd.line = kLine;
          nd.col16 = Col16(s, kLineStart, a);
          nd.len16 = (int)nd.name.size();
          nd.pos = (int)a;
          nd.endLine = kLine;
          nd.parent = st.back().owner >= 0 ? st.back().owner : -1;
          N.push_back(std::move(nd));
          pendingKey = (int)N.size() - 1;
          // scalar values: classify now
          skipWs();
          if (i < n && s[i] != '{' && s[i] != '[') {
            size_t v = i;
            if (s[i] == '"') {
              N[pendingKey].kind = OK::String;
            } else {
              while (v < n && s[v] != ',' && s[v] != '}' && s[v] != ']' && s[v] != '\n' && s[v] != ' ' && s[v] != '\r') v++;
              N[pendingKey].kind = ScalarKind(s.substr(i, v - i));
            }
            pendingKey = -1;
          }
        }
      } else {
        i = save, line = saveLine, lineStart = saveLs;
        pendingKey = -1;
      }
    } else {
      i++;
    }
  }
  for (auto& c : st)
    if (c.owner >= 0) N[c.owner].endLine = line;
}

// ---------------------------------------------------------------- YAML mapping keys (not inside sequences)
void BuildYaml(std::string_view s, Built& b) {
  auto& N = b.nodes;
  struct Open {
    int indent, node;
  };
  std::vector<Open> st;
  int line = 0, lastContent = 0;
  int skipDeeper = -1;  // skip lines indented more than this (block scalars, sequence items)
  size_t i = 0;
  auto close = [&](int indent) {
    while (!st.empty() && st.back().indent >= indent) {
      N[st.back().node].endLine = std::max(N[st.back().node].line, lastContent);
      st.pop_back();
    }
  };
  while (i <= s.size()) {
    size_t e = s.find('\n', i);
    if (e == string::npos) e = s.size();
    std::string_view L = s.substr(i, e - i);
    if (!L.empty() && L.back() == '\r') L.remove_suffix(1);
    int ind = 0;
    while (ind < (int)L.size() && L[ind] == ' ') ind++;
    std::string_view t = L.substr(ind);
    bool blank = t.empty() || t[0] == '#';
    if (!blank) {
      if (skipDeeper >= 0 && ind > skipDeeper) {
        lastContent = line;  // inside a block scalar / sequence item
      } else {
        skipDeeper = -1;
        if (ind == 0 && (t.starts_with("---") || t.starts_with("..."))) {
          close(0);
        } else if (t == "-" || t.starts_with("- ")) {
          close(ind + 1);
          // "key:" whose first entry is "- item": a sequence
          if (!st.empty() && st.back().node == (int)N.size() - 1 && N[st.back().node].kind == OK::Object)
            N[st.back().node].kind = OK::Array;
          skipDeeper = ind;
          lastContent = line;
        } else {
          // key: value
          size_t kEnd = string::npos, kA = 0, kZ = 0;
          if (t[0] == '"' || t[0] == '\'') {
            size_t q = t.find(t[0], 1);
            if (q != string::npos && t.substr(q + 1).starts_with(":")) {
              kA = 1, kZ = q, kEnd = q + 1;
            }
          } else if (!strchr("{[&*!|>%@`?", t[0])) {
            for (size_t k = 0; k < t.size(); k++) {
              if (t[k] == '#' && k > 0 && t[k - 1] == ' ') break;
              if (t[k] == ':' && (k + 1 == t.size() || t[k + 1] == ' ' || t[k + 1] == '\t')) {
                kA = 0, kZ = k, kEnd = k;
                break;
              }
            }
            while (kEnd != string::npos && kZ > kA && t[kZ - 1] == ' ') kZ--;
          }
          if (kEnd != string::npos && kZ > kA && (int)N.size() < kMaxNodes) {
            close(ind);
            std::string_view v = t.substr(std::min(t.size(), kEnd + 1));
            size_t h = v.find(" #");
            if (h != string::npos) v = v.substr(0, h);
            while (!v.empty() && (v[0] == ' ' || v[0] == '\t')) v.remove_prefix(1);
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.remove_suffix(1);
            if (!v.empty() && v[0] == '&') {  // anchor: &name value
              size_t sp = v.find(' ');
              v = sp == string::npos ? std::string_view() : v.substr(sp + 1);
            }
            Node n;
            n.name = Widen(t.substr(kA, kZ - kA));
            n.line = line;
            n.col16 = Col16(L, 0, ind + kA);
            n.len16 = (int)n.name.size();
            n.pos = (int)(i + ind + kA);
            n.endLine = line;
            n.parent = st.empty() ? -1 : st.back().node;
            bool block = !v.empty() && (v[0] == '|' || v[0] == '>');
            n.kind = v.empty() ? OK::Object : block ? OK::String : ScalarKind(v);
            N.push_back(std::move(n));
            if (v.empty()) st.push_back({ind, (int)N.size() - 1});
            if (block) skipDeeper = ind;
            else if (v.empty()) skipDeeper = -1;
          }
          lastContent = line;
        }
      }
    }
    if (e == s.size()) break;
    i = e + 1;
    line++;
  }
  close(0);
}

// ---------------------------------------------------------------- tree finishing
void Finish(Built& b, Mode m) {
  auto& N = b.nodes;
  // a parent chain that loops (should not happen): cut it
  for (int i = 0; i < (int)N.size(); i++) {
    int k = N[i].parent, guard = 0;
    while (k >= 0 && guard++ < 512) k = N[k].parent;
    if (k >= 0) N[i].parent = -1;
  }
  for (int i = 0; i < (int)N.size(); i++) (N[i].parent >= 0 ? N[N[i].parent].kids : b.roots).push_back(i);
  auto byPos = [&](int a, int c) { return N[a].pos != N[c].pos ? N[a].pos < N[c].pos : a < c; };
  std::sort(b.roots.begin(), b.roots.end(), byPos);
  for (auto& n : N) std::sort(n.kids.begin(), n.kids.end(), byPos);
  if (m == Mode::Code) {
    // a prototype next to its definition (in the class and out of it, or forward-declared): only the definition
    auto dedupe = [&](std::vector<int>& list) {
      std::unordered_set<string> defs;
      for (int k : list)
        if (IsFuncOK(N[k].kind) && !N[k].decl) defs.insert(N[k].u8);
      if (defs.empty()) return;
      std::erase_if(list, [&](int k) {
        bool drop = IsFuncOK(N[k].kind) && N[k].decl && defs.count(N[k].u8) && N[k].kids.empty();
        if (drop) N[k].dropped = true;
        return drop;
      });
    };
    dedupe(b.roots);
    for (auto& n : N) dedupe(n.kids);
  }
  // keys and depths, top-down
  std::function<void(std::vector<int>&, const wstring&, int)> walk = [&](std::vector<int>& list, const wstring& pk, int depth) {
    std::unordered_map<wstring, int> seen;
    for (int k : list) {
      wstring key = pk + L"/" + wchar_t(L'a' + (int)N[k].kind) + N[k].name;
      int dup = seen[key]++;
      if (dup) key += Format(L"#%d", dup);
      N[k].key = key;
      N[k].depth = depth;
      if (depth < 200) walk(N[k].kids, key, depth + 1);
    }
  };
  walk(b.roots, L"", 0);
}

// A PDF's own outline. A line here is a place in the document (PdfView::OutlinePos).
std::shared_ptr<Built> FromPdf(const pdf::File& f) {
  auto b = std::make_shared<Built>();
  auto& N = b->nodes;
  std::vector<int> open;  // the entry of each depth
  int last = 0;
  for (auto& m : f.marks) {
    if ((int)N.size() >= kMaxNodes) break;
    Node n;
    n.name = m.title;
    n.kind = OK::Heading;
    n.line = PdfView::OutlinePos(m, f);
    n.synthetic = n.line < 0;  // (leads nowhere: never the current one)
    if (n.line < 0) n.line = last;
    last = n.line;
    n.pos = (int)N.size();
    n.endLine = INT_MAX;
    open.resize(std::min(open.size(), (size_t)m.depth));
    n.parent = open.empty() ? -1 : open.back();
    open.push_back(n.pos);
    N.push_back(std::move(n));
  }
  Finish(*b, Mode::Markdown);
  // each reaches to the next one that is not below it
  std::vector<int> up;
  for (int i = 0; i < (int)N.size(); i++) {
    while (!up.empty() && N[up.back()].depth >= N[i].depth) {
      N[up.back()].endLine = std::max(N[up.back()].line, N[i].line - 1);
      up.pop_back();
    }
    up.push_back(i);
  }
  return b;
}

std::shared_ptr<Built> Compute(Mode m, const Lang* lang, const string& text, std::shared_ptr<const sym::DocSymbols> syms) {
  if (FindLoneCr(text) != text.npos) {  // (the lines are the editor's)
    string lf = text;
    LoneCrToLf(lf);
    return Compute(m, lang, lf, std::move(syms));
  }
  auto b = std::make_shared<Built>();
  switch (m) {
    case Mode::Code:
      if (!syms) {
        auto ds = std::make_shared<sym::DocSymbols>();
        ds->Build(lang, text);
        b->syms = ds;
        syms = ds;
      }
      BuildCode(syms->syms, text, *b);
      b->empty = L"此文件中没有找到符号。";
      break;
    case Mode::Markdown:
      BuildMarkdown(text, *b);
      b->empty = L"此文件中没有标题。";
      break;
    case Mode::Json:
      BuildJson(text, *b);
      b->empty = L"此文件中没有找到键。";
      break;
    case Mode::Yaml:
      BuildYaml(text, *b);
      b->empty = L"此文件中没有找到键。";
      break;
  }
  Finish(*b, m);
  return b;
}

std::optional<Mode> ModeFor(const Lang* lang) {
  if (!lang || !lang->id) return std::nullopt;
  if (sym::Supported(lang)) return Mode::Code;
  if (!wcscmp(lang->id, L"markdown")) return Mode::Markdown;
  if (!wcscmp(lang->id, L"json")) return Mode::Json;
  if (!wcscmp(lang->id, L"yaml")) return Mode::Yaml;
  return std::nullopt;
}

double MsSince(LARGE_INTEGER t0) {
  LARGE_INTEGER t1, f;
  QueryPerformanceCounter(&t1);
  QueryPerformanceFrequency(&f);
  return (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
}
}  // namespace

// ---------------------------------------------------------------- the tree for other views
namespace outline {
bool Supported(const Lang* lang) { return ModeFor(lang).has_value(); }

std::shared_ptr<const OutlineTree> Build(const Lang* lang, const string& text,
                                         std::shared_ptr<const sym::DocSymbols> cached) {
  auto m = ModeFor(lang);
  if (!m || text.size() > kMaxBytes) return nullptr;
  return Compute(*m, lang, text, std::move(cached));
}

std::shared_ptr<const OutlineTree> Cached(const Doc* d, size_t len) {
  if (!d || !d->outline || d->outlineVersion != d->version || d->outlineLang != d->lang ||
      d->outlineLen != (int64_t)len)
    return nullptr;
  return d->outline;
}

void Store(Doc* d, const std::shared_ptr<const OutlineTree>& t, uint64_t version, const Lang* lang, size_t len) {
  if (!d || !t || d->version != version || d->lang != lang) return;
  d->outline = t;
  d->outlineVersion = version;
  d->outlineLang = lang;
  d->outlineLen = (int64_t)len;
  // the symbols it extracted serve the editor too (semantic colors, go to definition) while they are current
  if (t->syms && !(d->syms && d->symsVersion == d->version)) {
    d->syms = t->syms;
    d->symsVersion = version;
    d->symsLen = (int64_t)len;
    d->symsLang = lang;
  }
}

int Size(const OutlineTree& t) { return (int)t.nodes.size(); }

Item Get(const OutlineTree& t, int node) {
  Item it;
  if (node < 0 || node >= (int)t.nodes.size()) return it;
  const Node& n = t.nodes[node];
  it.name = n.name;
  it.glyph = KindGlyph(n.kind);
  it.color = KindColor(n.kind);
  it.kind = KindLabel(n.kind);
  it.line = n.line;
  it.col16 = n.col16;
  it.len16 = n.len16;
  it.endLine = n.endLine;
  it.parent = n.parent;
  it.synthetic = n.synthetic;
  return it;
}

std::vector<int> Chain(const OutlineTree& t, int line) {
  auto& N = t.nodes;
  int best = -1;  // as OutlineView::FollowCaret picks the active node
  for (int i = 0; i < (int)N.size(); i++) {
    const Node& n = N[i];
    if (n.synthetic || n.dropped || n.line > line || line > n.endLine) continue;
    if (best < 0 || n.depth > N[best].depth || (n.depth == N[best].depth && n.line > N[best].line)) best = i;
  }
  std::vector<int> chain;
  for (int k = best, guard = 0; k >= 0 && guard < 512; k = N[k].parent, guard++) chain.push_back(k);
  std::reverse(chain.begin(), chain.end());
  return chain;
}

std::vector<int> Children(const OutlineTree& t, int node) {
  if (node < 0) return t.roots;
  if (node >= (int)t.nodes.size()) return {};
  return t.nodes[node].kids;
}
}  // namespace outline

// ---------------------------------------------------------------- view
OutlineView::OutlineView() = default;
OutlineView::~OutlineView() { *alive_ = false; }

bool OutlineView::CreateView(HWND parent) {
  if (!Create(parent)) return false;
  sort_ = std::clamp(settings::GetInt(L"outline", L"sort", 0), 0, 2);
  follow_ = settings::GetBool(L"outline", L"followCursor", true);
  filter_ = std::make_unique<TextInput>();
  filter_->Create(hwnd, false, L"筛选");
  filter_->onChange = [this] {
    wstring t = Trim(filter_->Text());
    if (t == filterText_) return;
    bool relayout = t.empty() != filterText_.empty();  // the clear button comes or goes
    filterText_ = t;
    if (relayout) Resized();
    ApplyFilter();
    // the first match gets the selection
    sel_ = -1;
    for (int r = 0; r < (int)rows_.size(); r++)
      if (filterText_.empty() ? rows_[r] == active_ : (bool)match_[rows_[r]]) {
        sel_ = r;
        break;
      }
    if (filterText_.empty()) {
      FollowCaret(true);
      if (sel_ >= 0) EnsureVisible(sel_);
    } else {
      scroll_ = 0;
      if (sel_ >= 0) EnsureVisible(sel_);
    }
    Invalidate();
  };
  filter_->onKey = [this](UINT vk, unsigned mods) -> bool {
    if (mods & (MOD_CTRL_ | MOD_ALT_)) return false;
    switch (vk) {
      case VK_DOWN:
      case VK_TAB:
        if (!rows_.empty()) {
          Focus();
          Select(std::max(0, sel_));
        }
        return true;
      case VK_RETURN:
        if (sel_ >= 0) Open(sel_, true);
        return true;
      case VK_ESCAPE:
        if (!filter_->Text().empty()) filter_->SetText(L"");
        else g_wb->FocusActiveEditor();
        return true;
    }
    return false;
  };
  filter_->onFocus = [this](bool) { Invalidate(); };
  return true;
}

void OutlineView::Resized() {
  if (!filter_) return;
  filter_->ApplyFont(dpi);
  float right = filterText_.empty() ? 12.f : 32.f;
  filter_->Move(Px(18), Px(39), Px(W() - 18 - right - 4), Px(22));
  ClampScroll();
}

void OutlineView::FocusTree() {
  if (sel_ < 0 && !rows_.empty()) sel_ = 0;
  Focus();
  Invalidate();
}

LRESULT OutlineView::Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) {
  handled = false;
  if (msg == WM_SHOWWINDOW && wp) Refresh(false);  // whatever changed while hidden
  return 0;
}

void OutlineView::EditorChanged() {
  if (!hwnd || !IsWindowVisible(hwnd)) return;  // computed when shown
  EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr;
  bool preview;
  DocPtr dp = OutlineDoc(g, preview);
  Doc* d = dp.get();
  auto cur = doc_.lock();
  if (d != cur.get() || preview != preview_ || (d && (const void*)d->lang != lang_) ||
      (!d && (tree_ || status_ != (preview ? kNoSource : kNoEditor)))) {
    SetTimer(hwnd, kTimerSwitch, 10, nullptr);  // another document: soon (coalesces bursts, e.g. session restore)
    return;
  }
  if (!d) return;
  if (d->version != version_) {
    SetTimer(hwnd, kTimerText, 300, nullptr);  // edits: after a pause
    return;
  }
  if (follow_) SetTimer(hwnd, kTimerCaret, 150, nullptr);
}

void OutlineView::PreviewScrolled(MarkdownView* v) {
  if (!hwnd || !IsWindowVisible(hwnd) || !follow_ || !preview_) return;
  EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr;
  if (!g || g->md.get() != v) return;
  SetTimer(hwnd, kTimerCaret, 60, nullptr);  // (coalesces a smooth scroll's frames)
}

void OutlineView::Timer(UINT_PTR id) {
  KillTimer(hwnd, id);
  if (id == kTimerCaret) {
    auto d = doc_.lock();
    if (d && tree_ && d->version == version_) FollowCaret(false);
    else Refresh(false);
    return;
  }
  Refresh(false);
}

void OutlineView::Refresh(bool sync) {
  if (!hwnd) return;
  KillTimer(hwnd, kTimerSwitch);
  KillTimer(hwnd, kTimerText);
  KillTimer(hwnd, kTimerLoad);
  EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr;
  bool preview;
  DocPtr d = OutlineDoc(g, preview);
  preview_ = preview;
  auto empty = [&](const wchar_t* msg) {
    gen_++;  // drops a computation still running
    computing_ = false;
    version_ = d ? d->version : 0;
    Install(nullptr, msg, d);
  };
  if (!d) return empty(preview ? kNoSource : kNoEditor);
  if (d->kind == DocKind::Huge) return empty(kTooBig);
  if (d->kind == DocKind::Pdf) {  // (its version changes when it was read)
    if (!d->pdf) return empty(L"");
    if (d->pdf->marks.empty()) return empty(L"此 PDF 没有目录。");
    gen_++;
    computing_ = false;
    version_ = d->version;
    return Install(FromPdf(*d->pdf), L"", d);
  }
  if (d->kind != DocKind::Text || d->binary) return empty(kNotText);
  auto mode = ModeFor(d->lang);
  if (!mode) return empty(kUnsupported);
  if (d->loading || !d->sdoc) {
    empty(kLoading);
    SetTimer(hwnd, kTimerLoad, 300, nullptr);
    return;
  }
  size_t maxBytes = *mode == Mode::Markdown ? kMarkdownMaxBytes : kMaxBytes;
  // the text: straight from the view that shows it, else through the helper view
  string text;
  if (g->Attached() == d.get()) {
    size_t len = (size_t)g->sci(SCI_GETLENGTH);
    if (len > maxBytes) return empty(kTooBig);
    const char* p = (const char*)g->sci(SCI_GETCHARACTERPOINTER);
    if (p) text.assign(p, len);
  } else {
    text = DocText(d.get());
    if (text.size() > maxBytes) return empty(kTooBig);
  }
  uint64_t version = d->version;
  const Lang* lang = d->lang;
  if (auto t = outline::Cached(d.get(), text.size())) {  // built already (the breadcrumbs of an editor)
    gen_++;
    computing_ = false;
    version_ = version;
    Install(t, t->nodes.empty() ? t->empty : L"", d);
    return;
  }
  std::shared_ptr<const sym::DocSymbols> cached;  // the editor's symbols of this very text, if it has them
  if (*mode == Mode::Code && d->syms && d->symsVersion == version && d->symsLang == lang && d->symsLen == (int64_t)text.size())
    cached = d->syms;
  uint64_t gen = ++gen_;
  std::weak_ptr<Doc> wd = d;
  auto deliver = [this, wd, version, lang, len = text.size()](std::shared_ptr<Built> b) {
    auto d = wd.lock();
    if (!d) return Refresh(false);
    // cached on the document (the breadcrumbs use it), its symbols offered to the editor (semantic colors, go to
    // definition) when they are still current
    outline::Store(d.get(), b, version, lang, len);
    wstring msg = b->nodes.empty() ? b->empty : L"";
    version_ = version;
    Install(std::move(b), msg, d);
    // edited meanwhile: once more
    if (d->version != version) SetTimer(hwnd, kTimerText, 300, nullptr);
  };
  if (sync || text.size() <= kAsyncBytes) {
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    auto b = Compute(*mode, lang, text, cached);
    lastMs_ = MsSince(t0);
    computing_ = false;
    deliver(std::move(b));
    return;
  }
  computing_ = true;
  if (doc_.lock() != d) Install(nullptr, L"", d);  // another document: nothing of the old one meanwhile
  std::weak_ptr<bool> alive = alive_;
  Mode m = *mode;
  StartJob([this, alive, gen, m, lang, text = std::move(text), cached, deliver]() mutable {
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    auto b = Compute(m, lang, text, cached);
    double ms = MsSince(t0);
    RunOnUI([this, alive, gen, b = std::move(b), ms, deliver]() mutable {
      if (!alive.lock() || !*alive.lock() || gen != gen_) return;
      computing_ = false;
      lastMs_ = ms;
      deliver(std::move(b));
    });
  }, [this, alive, gen, wd, version] {
    auto d = wd.lock();
    if (!alive.lock() || !*alive.lock() || gen != gen_ || !d) return;
    computing_ = false;
    version_ = version;
    Install(nullptr, L"内存不足，没有生成大纲。", d);
  });
}

void OutlineView::Install(std::shared_ptr<const Built> b, const wstring& status, const DocPtr& d) {
  wstring key = !d ? L"" : d->path.empty() ? Format(L"untitled:%p", (void*)d.get()) : Lower(d->path);
  bool sameDoc = key == docKey_ && doc_.lock() == d;
  // what was selected, to select it again in the new tree
  wstring selKey = sameDoc && tree_ && sel_ >= 0 && sel_ < (int)rows_.size() ? tree_->nodes[rows_[sel_]].key : L"";
  if (key != docKey_) {
    if (!docKey_.empty()) {
      if (collapsedByDoc_.size() > 64) collapsedByDoc_.clear();
      collapsedByDoc_[docKey_] = std::move(collapsed_);
    }
    collapsed_.clear();
    if (auto it = collapsedByDoc_.find(key); it != collapsedByDoc_.end()) collapsed_ = std::move(it->second);
    docKey_ = key;
  }
  if (!sameDoc) {
    scroll_ = 0;
    sel_ = -1;
    active_ = -1;
  }
  tree_ = std::move(b);
  status_ = status;
  doc_ = d;
  lang_ = d ? (const void*)d->lang : nullptr;
  if (!d) version_ = 0;
  hover_ = -1;
  active_ = -1;
  ApplyFilter();
  sel_ = -1;
  if (!selKey.empty())
    for (int r = 0; r < (int)rows_.size(); r++)
      if (tree_->nodes[rows_[r]].key == selKey) sel_ = r;
  ClampScroll();
  FollowCaret(!sameDoc);
  Invalidate();
}

void OutlineView::ApplyFilter() {
  size_t n = tree_ ? tree_->nodes.size() : 0;
  match_.assign(n, 0);
  hasMatch_.assign(n, 0);
  hl_.assign(n, {});
  if (!filterText_.empty() && tree_) {
    auto& N = tree_->nodes;
    for (size_t i = 0; i < n; i++) {
      if (N[i].dropped) continue;
      if (FuzzyScore(filterText_, N[i].name, &hl_[i]) >= 0) {
        match_[i] = 1;
        for (int k = (int)i; k >= 0 && !hasMatch_[k]; k = N[k].parent) hasMatch_[k] = 1;
      } else hl_[i].clear();
    }
  }
  Flatten();
}

bool OutlineView::HasKids(int node) const { return tree_ && !tree_->nodes[node].kids.empty(); }
bool OutlineView::Expanded(int node) const { return !collapsed_.count(tree_->nodes[node].key); }

void OutlineView::SetExpanded(int node, bool on) {
  const wstring& k = tree_->nodes[node].key;
  if (on) collapsed_.erase(k);
  else collapsed_.insert(k);
}

void OutlineView::Flatten() {
  rows_.clear();
  depth_.clear();
  if (!tree_) return;
  auto& N = tree_->nodes;
  bool filtering = !filterText_.empty();
  auto less = [&](int a, int b) {
    const Node &x = N[a], &y = N[b];
    if (sort_ == 2 && KindRank(x.kind) != KindRank(y.kind)) return KindRank(x.kind) < KindRank(y.kind);
    if (sort_ >= 1) {
      int c = _wcsicmp(x.name.c_str(), y.name.c_str());
      if (c) return c < 0;
    }
    return x.pos != y.pos ? x.pos < y.pos : a < b;
  };
  std::function<void(const std::vector<int>&, int)> walk = [&](const std::vector<int>& list, int depth) {
    std::vector<int> order = list;
    if (sort_) std::sort(order.begin(), order.end(), less);
    for (int i : order) {
      if (filtering && !hasMatch_[i]) continue;
      rows_.push_back(i);
      depth_.push_back(depth);
      if (!N[i].kids.empty() && (filtering || Expanded(i))) walk(N[i].kids, depth + 1);
    }
  };
  walk(tree_->roots, 0);
  if (sel_ >= (int)rows_.size()) sel_ = (int)rows_.size() - 1;
}

int OutlineView::RowOfNode(int node) const {
  for (int r = 0; r < (int)rows_.size(); r++)
    if (rows_[r] == node) return r;
  return -1;
}

// The deepest symbol whose lines hold the caret becomes the active one; with follow on it is selected and revealed
// (its ancestors expanded) when it changed, or always with `reveal`.
void OutlineView::FollowCaret(bool reveal) {
  int prev = active_;
  active_ = -1;
  if (!follow_ || !tree_) return;
  EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr;
  auto d = doc_.lock();
  int line;
  if (preview_) {  // the heading at the top of the preview
    bool preview;
    if (!g || !d || OutlineDoc(g, preview) != d || !preview || d->version != version_) return;
    line = g->md->TopHeadingLine();
    if (line < 0) {
      if (prev != -1) Invalidate();
      return;
    }
  } else if (d && d->kind == DocKind::Pdf) {
    if (!g || g->Current() != d.get() || !g->PdfActive() || d->version != version_) return;
    line = g->pdf->OutlinePos();
  } else {
    if (!g || !d || g->Current() != d.get() || g->Attached() != d.get() || d->version != version_) return;
    line = (int)g->sci(SCI_LINEFROMPOSITION, g->sci(SCI_GETCURRENTPOS));
  }
  auto& N = tree_->nodes;
  int best = -1;
  for (int i = 0; i < (int)N.size(); i++) {
    const Node& n = N[i];
    if (n.synthetic || n.dropped || n.line > line || line > n.endLine) continue;
    if (best < 0 || n.depth > N[best].depth || (n.depth == N[best].depth && n.line > N[best].line)) best = i;
  }
  active_ = best;
  if (best < 0) {
    if (prev != -1) Invalidate();
    return;
  }
  if (best == prev && !reveal) return;
  if (filterText_.empty()) {
    bool changed = false;
    for (int k = N[best].parent; k >= 0; k = N[k].parent)
      if (collapsed_.erase(N[k].key)) changed = true;
    if (changed) Flatten();
  }
  int r = RowOfNode(best);
  if (r >= 0) Select(r);
  Invalidate();
}

void OutlineView::Select(int row, bool ensure) {
  if (rows_.empty()) {
    sel_ = -1;
    return;
  }
  sel_ = std::clamp(row, 0, (int)rows_.size() - 1);
  if (ensure) EnsureVisible(sel_);
  Invalidate();
}

void OutlineView::ClampScroll() {
  float maxS = std::max(0.f, rows_.size() * RowH() - (H() - ListTop()));
  scroll_ = std::clamp(scroll_, 0.f, maxS);
}

void OutlineView::EnsureVisible(int row) {
  if (row < 0) return;
  float page = H() - ListTop();
  if (page < RowH()) return;
  float y = row * RowH();
  if (y < scroll_) scroll_ = y;
  else if (y + RowH() > scroll_ + page) scroll_ = y + RowH() - page;
  ClampScroll();
}

void OutlineView::Toggle(int row) {
  if (row < 0 || row >= (int)rows_.size() || !filterText_.empty()) return;
  int node = rows_[row];
  if (!HasKids(node)) return;
  SetExpanded(node, !Expanded(node));
  Flatten();
  sel_ = RowOfNode(node);
  ClampScroll();
  Invalidate();
}

void OutlineView::CollapseAll() {
  if (!tree_) return;
  for (auto& n : tree_->nodes)
    if (!n.kids.empty()) collapsed_.insert(n.key);
  int node = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_] : -1;
  while (node >= 0 && tree_->nodes[node].parent >= 0) node = tree_->nodes[node].parent;  // its top-level ancestor
  Flatten();
  sel_ = node >= 0 ? RowOfNode(node) : -1;
  ClampScroll();
  if (sel_ >= 0) EnsureVisible(sel_);
  Invalidate();
}

void OutlineView::SetSort(int mode) {
  mode = std::clamp(mode, 0, 2);
  if (mode == sort_) return;
  int node = sel_ >= 0 && sel_ < (int)rows_.size() ? rows_[sel_] : -1;
  sort_ = mode;
  settings::SetInt(L"outline", L"sort", sort_);
  Flatten();
  sel_ = node >= 0 ? RowOfNode(node) : -1;
  if (sel_ >= 0) EnsureVisible(sel_);
  Invalidate();
}

void OutlineView::SetFollow(bool on) {
  if (on == follow_) return;
  follow_ = on;
  settings::SetBool(L"outline", L"followCursor", on);
  if (on) FollowCaret(true);
  else active_ = -1;
  Invalidate();
}

void OutlineView::Open(int row, bool focusEditor) {
  if (!tree_ || row < 0 || row >= (int)rows_.size()) return;
  DocPtr d = doc_.lock();
  EditorGroup* g = g_wb->ActiveGroup();
  if (!d || !g) return;
  Node n = tree_->nodes[rows_[row]];
  if (d->version != version_ && !computing_) {
    // edited since: the lines moved; recompute, then find the same symbol
    Refresh(true);
    if (!tree_) return;
    bool found = false;
    for (int r = 0; r < (int)rows_.size(); r++)
      if (tree_->nodes[rows_[r]].key == n.key) {
        n = tree_->nodes[rows_[r]];
        sel_ = r;
        found = true;
        break;
      }
    if (!found) return;
  }
  sel_ = row < (int)rows_.size() && tree_->nodes[rows_[row]].key == n.key ? row : sel_;
  if (bool preview; OutlineDoc(g, preview) == d && preview) {  // the preview scrolls to the heading
    g->md->ScrollToHeadingLine(n.line);
    if (focusEditor) g->md->Focus();
    active_ = rows_[sel_ >= 0 ? sel_ : row];
    Invalidate();
    return;
  }
  if (d->kind == DocKind::Pdf && n.synthetic) return;
  g_wb->PushNav();
  if (g->Current() != d.get()) g->ShowDoc(d, focusEditor);
  if (d->kind == DocKind::Pdf) {
    if (g->PdfActive() && d->pdf && n.pos < (int)d->pdf->marks.size()) g->pdf->GoToPage(d->pdf->marks[n.pos].page, d->pdf->marks[n.pos].y);
    if (focusEditor) g->FocusEditor();
    active_ = rows_[sel_ >= 0 ? sel_ : row];
    return Invalidate();
  }
  if (n.synthetic) g->GotoLine(n.line + 1, -1, 0, focusEditor);
  else g->GotoLine(n.line + 1, n.col16 + 1, n.len16, focusEditor);
  Invalidate();
}

// ---------------------------------------------------------------- painting
void OutlineView::Paint(Canvas& c) {
  const Theme& t = g_theme;
  c.Fill(0, 0, W(), H(), t.sideBg);
  bool focusIn = HasFocus() || (filter_ && GetFocus() == filter_->hwnd);
  // header: title, the document's name, actions
  auto* fsmall = gfx::Fmt(gfx::Role::UISmall);
  float tw = gfx::TextWidth(L"大纲", fsmall);
  bool acts = hot_ || focusIn;
  float nameRight = acts ? W() - 84 : W() - 12;
  c.Text(L"大纲", 20, 0, std::max(0.f, std::min(tw + 4, nameRight - 20)), 35, t.fgMuted, fsmall);
  if (auto d = doc_.lock(); d && nameRight - (20 + tw + 12) > 24)  // the document's name, dimmer
    c.Text(preview_ ? d->title + L" (预览)" : d->title, 20 + tw + 12, 0, nameRight - (20 + tw + 12), 35,
           Alpha(t.fgMuted, 0.75f), fsmall);
  if (acts) {
    const wchar_t icons[3] = {ic::CollapseAll, (wchar_t)0xEBF8 /* target */, ic::Ellipsis};
    for (int i = 0; i < 3; i++) {
      float x = W() - 80 + i * 24;
      if (i == 1 && follow_) {
        c.FillRound(x - 1, 6, 22, 22, 3, Alpha(t.accent, 0.3f));
        c.StrokeRound(x - 0.5f, 6.5f, 21, 21, 3, t.accent);
      } else if (hoverAction_ == i) c.FillRound(x - 1, 6, 22, 22, 4, t.hover);
      c.Icon(icons[i], x + 10, 17, t.fg);
    }
  }
  // filter box
  float bx = 12, by = 35, bw = W() - 24, bh = 30;
  c.Fill(bx, by, bw, bh, t.inputBg);
  c.Stroke(bx + 0.5f, by + 0.5f, bw - 1, bh - 1, filter_ && GetFocus() == filter_->hwnd ? t.focusBorder : t.inputBorder);
  if (!filterText_.empty()) {
    if (hoverClear_) c.FillRound(bx + bw - 24, by + 5, 20, 20, 3, t.hover);
    c.Icon(ic::Close, bx + bw - 14, by + bh / 2, t.fg, gfx::Role::IconSmall);
  }
  float top = ListTop(), rh = RowH();
  if (rows_.empty()) {
    wstring msg = !status_.empty()                         ? status_
                  : computing_                             ? L"正在分析大纲..."
                  : !filterText_.empty() && tree_          ? L"没有与筛选条件匹配的符号。"
                  : tree_ && !tree_->empty.empty()         ? tree_->empty
                                                           : L"";
    if (!wrap_) wrap_ = gfx::MakeFormat(gfx::UiFont(), 13, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, true);
    c.Text(msg, 20, top + 4, W() - 40, std::max(0.f, H() - top - 4), t.fgMuted, wrap_.Get());
    return;
  }
  ClampScroll();
  auto& N = tree_->nodes;
  auto* f = gfx::Fmt(gfx::Role::UI);
  c.PushClip(0, top, W(), H() - top);
  int first = std::max(0, (int)(scroll_ / rh));
  for (int i = first; i < (int)rows_.size(); i++) {
    float y = top + i * rh - scroll_;
    if (y > H()) break;
    const Node& n = N[rows_[i]];
    int depth = depth_[i];
    bool sel = i == sel_;
    if (sel) c.Fill(0, y, W(), rh, HasFocus() ? t.selected : t.selectedInactive);
    else if (i == hover_) c.Fill(0, y, W(), rh, t.hover);
    if (sel && HasFocus()) c.Stroke(0.5f, y + 0.5f, W() - 1, rh - 1, t.focusBorder);
    float x = 8 + depth * 12.f;
    for (int dd = 0; dd < depth; dd++) c.Fill(8 + dd * 12.f + 7, y, 1, rh, Alpha(t.fgMuted, hot_ ? 0.35f : 0.15f));
    if (!n.kids.empty()) {
      bool open = !filterText_.empty() || Expanded(rows_[i]);
      bool anyShown = filterText_.empty();
      if (!anyShown)
        for (int k : n.kids)
          if (hasMatch_[k]) anyShown = true;
      if (anyShown) c.Icon(open ? ic::ChevronDown : ic::ChevronRight, x + 7, y + rh / 2, t.fg, gfx::Role::IconSmall);
    }
    c.Icon(KindGlyph(n.kind), x + 23, y + rh / 2, KindColor(n.kind), gfx::Role::IconSmall);
    float nx = x + 34, nw = W() - nx - 12;
    if (nw <= 4) continue;
    D2D1_COLOR_F col = n.synthetic ? t.fgMuted : t.fg;
    if (!filterText_.empty() && match_[rows_[i]] && !hl_[rows_[i]].empty())
      c.TextHighlighted(n.name, hl_[rows_[i]], nx, y, nw, rh, col, t.matchFg, f);
    else c.Text(n.name, nx, y, nw, rh, col, f);
  }
  c.PopClip();
  vbar_.total = rows_.size() * rh;
  vbar_.page = H() - top;
  vbar_.pos = scroll_;
  vbar_.SetTrack(W() - 10, top, H() - top);
  vbar_.Paint(c);
}

// ---------------------------------------------------------------- mouse / keyboard
int OutlineView::HitRow(float y) const {
  if (y < ListTop()) return -1;
  int i = (int)((y - ListTop() + scroll_) / RowH());
  return i >= 0 && i < (int)rows_.size() ? i : -1;
}

int OutlineView::HitAction(float x, float y) const {
  if (y < 4 || y > 30) return -1;
  for (int i = 0; i < 3; i++) {
    float ax = W() - 80 + i * 24;
    if (x >= ax - 1 && x < ax + 21) return i;
  }
  return -1;
}

bool OutlineView::HitChevron(int row, float x) const {
  if (row < 0 || row >= (int)rows_.size() || !HasKids(rows_[row])) return false;
  float cx = 8 + depth_[row] * 12.f;
  return x >= cx - 2 && x < cx + 16;
}

void OutlineView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      scroll_ = (float)vbar_.pos;
      Invalidate();
    }
    return;
  }
  bool overBar = vbar_.Hit(x, y);
  if (overBar != vbar_.hot) {
    vbar_.hot = overBar;
    Invalidate();
  }
  int h = overBar ? -1 : HitRow(y), a = HitAction(x, y);
  bool clr = !filterText_.empty() && y >= 35 && y < 65 && x >= W() - 36 && x < W() - 12;
  if (h == hover_ && a == hoverAction_ && clr == hoverClear_) return;
  hover_ = h, hoverAction_ = a, hoverClear_ = clr;
  Invalidate();
  static const wchar_t* tips[3] = {L"全部折叠", L"跟随光标", L"更多操作 (排序...)"};
  if (a >= 0) ShowTip(hwnd, a == 1 ? (follow_ ? L"跟随光标: 开" : L"跟随光标: 关") : tips[a]);
  else if (clr) ShowTip(hwnd, L"清除筛选");
  else if (h >= 0 && tree_) {
    const Node& n = tree_->nodes[rows_[h]];
    wstring tip = n.synthetic ? Format(L"%s (定义在其他文件中的类型)", n.name.c_str())
                              : Format(L"%s %s — 第 %d 行", KindLabel(n.kind),
                                       (n.container.empty() || n.parent >= 0 ? n.name : Widen(n.container) + L"::" + n.name).c_str(),
                                       n.line + 1);
    if (n.decl) tip += L" (声明)";
    ShowTip(hwnd, tip);
  } else HideTip();
}

void OutlineView::MouseLeave() {
  hover_ = hoverAction_ = -1;
  hoverClear_ = false;
  vbar_.hot = false;
  HideTip();
  Invalidate();
}

void OutlineView::Wheel(float n, bool, unsigned) {
  scroll_ -= n * RowH() * 3;
  ClampScroll();
  hover_ = -1;
  Invalidate();
}

void OutlineView::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  HideTip();
  if (vbar_.Down(x, y)) {
    scroll_ = (float)vbar_.pos;
    Capture(true);
    Invalidate();
    return;
  }
  int a = HitAction(x, y);
  if (a >= 0 && b == 0 && (hot_ || HasFocus() || GetFocus() == filter_->hwnd)) {
    if (a == 0) CollapseAll();
    else if (a == 1) SetFollow(!follow_);
    else ShowMenu();
    return;
  }
  if (y >= 35 && y < 65) {  // the filter box around the edit control
    if (!filterText_.empty() && x >= W() - 36 && x < W() - 12) filter_->SetText(L"");
    filter_->Focus();
    return;
  }
  Focus();
  int r = HitRow(y);
  if (b == 1) {
    if (r >= 0) Select(r, false);
    ShowMenu();
    return;
  }
  if (b != 0 || r < 0) return;
  if (HitChevron(r, x)) {
    Select(r, false);
    Toggle(r);
    return;
  }
  Select(r, false);
  if (dbl) Toggle(r);
  Open(r, true);
}

void OutlineView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  Capture(false);
}

bool OutlineView::KeyDown(UINT vk, unsigned mods) {
  if (mods & (MOD_CTRL_ | MOD_ALT_)) return false;
  int n = (int)rows_.size();
  int page = std::max(1, (int)((H() - ListTop()) / RowH()) - 1);
  switch (vk) {
    case VK_UP: if (n) Select(sel_ < 0 ? 0 : sel_ - 1); return true;
    case VK_DOWN: if (n) Select(sel_ < 0 ? 0 : sel_ + 1); return true;
    case VK_PRIOR: if (n) Select(std::max(0, sel_) - page); return true;
    case VK_NEXT: if (n) Select(std::max(0, sel_) + page); return true;
    case VK_HOME: if (n) Select(0); return true;
    case VK_END: if (n) Select(n - 1); return true;
    case VK_LEFT:
      if (sel_ >= 0 && sel_ < n) {
        int node = rows_[sel_];
        if (HasKids(node) && Expanded(node) && filterText_.empty()) Toggle(sel_);
        else if (int p = tree_->nodes[node].parent; p >= 0) {
          int r = RowOfNode(p);
          if (r >= 0) Select(r);
        }
      }
      return true;
    case VK_RIGHT:
      if (sel_ >= 0 && sel_ < n) {
        int node = rows_[sel_];
        if (HasKids(node)) {
          if (!Expanded(node) && filterText_.empty()) Toggle(sel_);
          else if (sel_ + 1 < n && depth_[sel_ + 1] > depth_[sel_]) Select(sel_ + 1);
        }
      }
      return true;
    case VK_RETURN: if (sel_ >= 0) Open(sel_, true); return true;
    case VK_SPACE: if (sel_ >= 0) Open(sel_, false); return true;
    case VK_ESCAPE:
      if (!filterText_.empty()) filter_->SetText(L"");
      else g_wb->FocusActiveEditor();
      return true;
  }
  return false;
}

void OutlineView::Char(wchar_t ch) {
  // typing in the tree goes to the filter
  if (ch == 8) {
    wstring t = filter_->Text();
    if (!t.empty()) {
      t.pop_back();
      filter_->SetText(t);
    }
    filter_->Focus();
    return;
  }
  if (ch < 32 || ch == 127) return;
  filter_->SetText(filter_->Text() + ch);
  filter_->Focus();
}

void OutlineView::ShowMenu() {
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | (sort_ == 0 ? MF_CHECKED : 0), 1, L"排序依据: 位置");
  AppendMenuW(m, MF_STRING | (sort_ == 1 ? MF_CHECKED : 0), 2, L"排序依据: 名称");
  AppendMenuW(m, MF_STRING | (sort_ == 2 ? MF_CHECKED : 0), 3, L"排序依据: 类型");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (follow_ ? MF_CHECKED : 0), 4, L"跟随光标");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  bool any = tree_ && !tree_->nodes.empty();
  AppendMenuW(m, MF_STRING | (any ? 0 : MF_GRAYED), 5, L"全部折叠");
  AppendMenuW(m, MF_STRING | (any ? 0 : MF_GRAYED), 6, L"全部展开");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  switch (cmd) {
    case 1: case 2: case 3: SetSort(cmd - 1); break;
    case 4: SetFollow(!follow_); break;
    case 5: CollapseAll(); break;
    case 6:
      collapsed_.clear();
      Flatten();
      if (sel_ >= 0) EnsureVisible(sel_);
      Invalidate();
      break;
  }
}

// ---------------------------------------------------------------- test hook
wstring OutlineView::StateText() {
  auto d = doc_.lock();
  static const wchar_t* sorts[3] = {L"pos", L"name", L"kind"};
  wstring s = Format(L"doc=%s status=%s rows=%d nodes=%d sort=%s follow=%d filter=%s sel=%d active=%d computing=%d ms=%.2f",
                     d ? d->title.c_str() : L"-", status_.empty() ? L"ok" : status_.c_str(), (int)rows_.size(),
                     tree_ ? (int)tree_->nodes.size() : 0, sorts[sort_], follow_ ? 1 : 0, filterText_.c_str(), sel_,
                     active_ >= 0 ? RowOfNode(active_) : -1, computing_ ? 1 : 0, lastMs_);
  s += preview_ ? L" source=preview" : L" source=editor";
  if (EditorGroup* g = preview_ && g_wb ? g_wb->ActiveGroup() : nullptr; g && g->md)  // the heading at the preview's top
    s += Format(L" top=%d", g->md->TopHeadingLine() + 1);
  s += L"\n";
  for (int r = 0; r < (int)rows_.size(); r++) {
    const Node& n = tree_->nodes[rows_[r]];
    wchar_t ex = n.kids.empty() ? L'.' : (!filterText_.empty() || Expanded(rows_[r])) ? L'-' : L'+';
    s += Format(L"%d\t%d\t%s\t%s\t%d\t%c\t%s%s%s\n", r, depth_[r], KindLabel(n.kind), n.name.c_str(), n.line + 1, ex,
                rows_[r] == active_ ? L"A" : L"", r == sel_ ? L"S" : L"", n.synthetic ? L"G" : n.decl ? L"D" : L"");
  }
  return s;
}

wstring OutlineView::Remote(const wstring& op, const wstring& arg) {
  int row = _wtoi(arg.c_str());
  auto rowOk = [&] { return !arg.empty() && row >= 0 && row < (int)rows_.size(); };
  if (op == L"state") {
    if (!IsWindowVisible(hwnd)) Refresh(true);
    return StateText();
  }
  if (op == L"refresh") Refresh(true);
  else if (op == L"open" || op == L"preview") {
    if (!rowOk()) return L"error: no such row";
    Select(row);
    Open(row, op == L"open");
  } else if (op == L"click" || op == L"dblclick" || op == L"chevron" || op == L"rclick") {
    // a click at the middle of a row (on its chevron for "chevron"), through the window's mouse messages
    if (!rowOk()) return L"error: no such row";
    EnsureVisible(row);
    float y = ListTop() + row * RowH() - scroll_ + RowH() / 2;
    float x = op == L"chevron" ? 8 + depth_[row] * 12.f + 7 : W() / 2;
    LPARAM lp = MAKELPARAM(Px(x), Px(y));
    if (op == L"rclick") return L"error: rclick opens a menu";
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    SendMessageW(hwnd, WM_LBUTTONUP, 0, lp);
    if (op == L"dblclick") {
      SendMessageW(hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON, lp);
      SendMessageW(hwnd, WM_LBUTTONUP, 0, lp);
    }
  } else if (op == L"action") {  // action 0|1: collapse all / follow toggle, as clicked
    int a = std::clamp(row, 0, 1);
    float x = W() - 80 + a * 24 + 10;
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(Px(x), Px(17)));
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(Px(x), Px(17)));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(Px(x), Px(17)));
  } else if (op == L"select") {
    if (!rowOk()) return L"error: no such row";
    Select(row);
  } else if (op == L"toggle") {
    if (!rowOk()) return L"error: no such row";
    Toggle(row);
  } else if (op == L"sort") {
    if (arg == L"pos") SetSort(0);
    else if (arg == L"name") SetSort(1);
    else if (arg == L"kind") SetSort(2);
    else return L"error: sort pos|name|kind";
  } else if (op == L"collapse") CollapseAll();
  else if (op == L"expand") {
    collapsed_.clear();
    Flatten();
    Invalidate();
  } else if (op == L"filter") {
    filter_->SetText(arg);
  } else if (op == L"follow") SetFollow(arg != L"off" && arg != L"0");
  else if (op == L"focus") FocusTree();
  else if (op == L"focused") {
    HWND f = GetFocus();
    return f == hwnd ? L"tree" : f == filter_->hwnd ? L"filter" : L"other";
  } else if (op == L"key") {  // key up|down|left|right|home|end|pgup|pgdn|enter|space|esc|back|<char>: to the tree
    static const std::pair<const wchar_t*, UINT> keys[] = {
        {L"up", VK_UP},     {L"down", VK_DOWN},   {L"left", VK_LEFT},    {L"right", VK_RIGHT},
        {L"home", VK_HOME}, {L"end", VK_END},     {L"pgup", VK_PRIOR},   {L"pgdn", VK_NEXT},
        {L"enter", VK_RETURN}, {L"space", VK_SPACE}, {L"esc", VK_ESCAPE}};
    UINT vk = 0;
    for (auto& [name, code] : keys)
      if (arg == name) vk = code;
    if (vk) {
      SendMessageW(hwnd, WM_KEYDOWN, vk, 0);
      if (vk == VK_SPACE) SendMessageW(hwnd, WM_CHAR, L' ', 0);
      SendMessageW(hwnd, WM_KEYUP, vk, 0xC0000001);
    } else if (arg == L"back") SendMessageW(hwnd, WM_CHAR, 8, 0);
    else if (arg.size() == 1) SendMessageW(hwnd, WM_CHAR, arg[0], 0);
    else return L"error: key <name>";
  } else if (op == L"timing") return Format(L"%.2f ms", lastMs_);
  else return L"error: outline state|refresh|open|preview|click|dblclick|chevron|action|select|toggle|sort|collapse|expand|filter|follow|focus|focused|key|timing";
  return L"ok";
}
