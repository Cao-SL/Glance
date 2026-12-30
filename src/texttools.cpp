#include "texttools.h"

#include <bcrypt.h>
#include <shlwapi.h>

#include "autosave.h"
#include "chrome.h"
#include "commands.h"
#include "editor.h"
#include "format.h"
#include "gfx.h"
#include "macro.h"
#include "mdedit.h"
#include "quickpick.h"
#include "textio.h"
#include "workbench.h"

#pragma comment(lib, "bcrypt.lib")

namespace texttools {

// ================================================================ JSON engine
namespace json {
namespace {
bool IsDelim(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',' || c == ']' || c == '}' || c == ':' || c == '/';
}
bool IsDigit(char c) { return c >= '0' && c <= '9'; }
bool IsHex(char c) { return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
bool IsWordChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || IsDigit(c) || c == '_' || c == '$' || (unsigned char)c >= 0x80;
}
size_t Utf8Len(unsigned char c) { return c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1; }

// what is at p, for a message: 'x', 换行, 文本结尾
wstring What(std::string_view s, size_t p) {
  if (p >= s.size()) return L"文本结尾";
  unsigned char c = s[p];
  if (c == '\n' || c == '\r') return L"换行";
  if (c == '\t') return L"制表符";
  if (c < 0x20 || c == 0x7F) return Format(L"控制字符 0x%02X", c);
  if (c == '"') {  // a string: shown (shortened) as it is
    size_t q = p + 1;
    while (q < s.size() && s[q] != '"' && s[q] != '\n' && s[q] != '\r' && q - p < 24) q += s[q] == '\\' ? 2 : Utf8Len(s[q]);
    if (q < s.size() && s[q] == '"') return L"字符串 " + Widen(s.substr(p, q + 1 - p));
    return L"字符串 " + Widen(s.substr(p, std::min(q, s.size()) - p)) + L"…";
  }
  return L"'" + Widen(s.substr(p, std::min(Utf8Len(c), s.size() - p))) + L"'";
}
// the word at p (up to a delimiter), shortened, for a message
wstring Snippet(std::string_view s, size_t p) {
  size_t q = p;
  while (q < s.size() && !IsDelim(s[q]) && s[q] != '[' && s[q] != '{' && s[q] != '"' && q - p < 24) q += Utf8Len(s[q]);
  q = std::min(q, s.size());
  return L"'" + Widen(s.substr(p, q - p)) + (q < s.size() && !IsDelim(s[q]) ? L"…'" : L"'");
}
}  // namespace

bool Process(std::string_view s, const Options& o, Result& r) {
  const char* b = s.data();
  const size_t n = s.size();
  const bool fmt = o.mode == Mode::Format, emit = o.mode != Mode::Validate;
  string& out = r.out;
  out.clear();
  if (emit) out.reserve(fmt ? n + n / 4 + 64 : n + 16);
  struct Frame {
    char ch;
    size_t pos;
  };
  std::vector<Frame> st;  // open brackets: the nesting is a loop over this stack, never a recursion
  enum St { Start, Value, ValueOrClose, Key, KeyOrClose, Colon, CommaOrClose, TopEnd } state = Start;
  // formatting: what goes before the next token
  enum Due { None, Space, Nl } due = None;
  bool opened = false;       // right after { or [ (a close then makes {} / [])
  bool any = false;          // a token was written
  bool afterBlock = false;   // right after a block comment that was not followed by a due line break
  bool afterLine = false;    // right after a line comment: the next token goes to a new line
  bool afterComma = false;   // right after a comma (a close then is a trailing comma)
  size_t lastComma = 0, reported = 0, nextCheck = 1 << 16;
  size_t p = 0, wsFrom = 0;
  int lines = 0;  // line breaks in the white space before the current token

  auto fail = [&](size_t pos, wstring m) {
    r.errPos = pos;
    r.err = std::move(m);
    if (o.progress) o.progress->fetch_add(n - reported);
    return false;
  };
  auto expected = [&]() -> wstring {
    switch (state) {
      case Start:
      case Value: return L"值 (对象、数组、字符串、数字、true、false 或 null)";
      case ValueOrClose: return L"值或 ']'";
      case Key: return L"属性名 (双引号字符串)";
      case KeyOrClose: return L"属性名 (双引号字符串) 或 '}'";
      case Colon: return L"':'";
      case CommaOrClose: return st.back().ch == '{' ? L"',' 或 '}'" : L"',' 或 ']'";
      case TopEnd: return L"文本结尾或下一个 JSON 值";
    }
    return L"";
  };
  auto expectedText = [&] {  // "应为 ',' 或 '}'" / "应为值 (...)"
    wstring e = expected();
    return (e[0] == L'\'' ? L"应为 " : L"应为") + e;
  };
  auto failExpect = [&](size_t pos) { return fail(pos, expectedText() + L"，但遇到 " + What(s, pos)); };
  auto skip = [&] {
    wsFrom = p;
    lines = 0;
    while (p < n) {
      char c = b[p];
      if (c == ' ' || c == '\t') p++;
      else if (c == '\n') lines++, p++;
      else if (c == '\r') {
        lines++, p++;
        if (p < n && b[p] == '\n') p++;
      } else break;
    }
  };
  auto newline = [&](size_t lvl) {
    out += o.eol;
    out += o.base;
    for (size_t i = 0; i < lvl; i++) out += o.unit;
  };
  auto valuePos = [&] { return state == Start || state == Value || state == ValueOrClose || state == TopEnd; };
  // before a value or a key
  auto sepValue = [&] {
    if (fmt) {
      if (afterBlock && lines > 0) due = Nl;
      if (any) {
        if (due == Nl) {
          if (lines >= 2 && !opened) out += o.eol;  // one blank line between members stays
          newline(st.size());
        } else if (due == Space) {
          out += ' ';
        }
      }
    } else if (emit && state == TopEnd) {
      out += o.eol;  // minified JSON Lines: one value per line
    }
  };
  auto valueDone = [&] {
    if (st.empty()) {
      state = TopEnd;
      r.topValues++;
      due = Nl;
    } else {
      state = CommaOrClose;
      due = None;
    }
  };
  auto tokenDone = [&] {
    any = true;
    opened = afterComma = afterBlock = afterLine = false;
  };

  // white space outside the values stays (its line ends written as the document's)
  auto keepWs = [&](size_t from, size_t to) {
    for (size_t i = from; i < to; i++) {
      if (b[i] == '\r') {
        if (i + 1 < to && b[i + 1] == '\n') i++;
        out += o.eol;
      } else if (b[i] == '\n') {
        out += o.eol;
      } else {
        out += b[i];
      }
    }
  };
  // a byte order mark and the white space before the first token stay
  if (n >= 3 && memcmp(b, "\xEF\xBB\xBF", 3) == 0) p = 3;
  skip();
  if (p >= n) return fail(0, L"没有 JSON 内容");
  if (emit) out.append(b, wsFrom), keepWs(wsFrom, p);

  for (;;) {
    if (p >= nextCheck) {
      if (o.progress) o.progress->fetch_add(p - reported);
      reported = p;
      nextCheck = p + (1 << 16);
      if (o.cancel && o.cancel->load(std::memory_order_relaxed)) {
        r.cancelled = true;
        return false;
      }
    }
    if (out.size() > o.maxOut) {
      r.tooBig = true;
      return false;
    }
    if (p >= n) break;
    const char c = b[p];

    // comments (JSONC)
    if (c == '/' && p + 1 < n && (b[p + 1] == '/' || b[p + 1] == '*')) {
      const bool isLine = b[p + 1] == '/';
      size_t e;
      if (isLine) {
        e = p + 2;
        while (e < n && b[e] != '\n' && b[e] != '\r') e++;
      } else {
        size_t k = s.find("*/", p + 2);
        if (k == std::string_view::npos) return fail(p, L"块注释没有结束 (缺少 */)");
        e = k + 2;
      }
      r.comments = true;
      if (o.strict) return fail(p, L"JSON 不允许注释 (.jsonc 等文件才允许)");
      if (o.mode == Mode::Minify) {
        r.commentRefused = true;
        return fail(p, L"文本中有注释：压缩会删除注释，未做更改");
      }
      if (fmt) {
        if (any && lines == 0) out += ' ';  // a comment at the end of a line stays there
        else if (any) {
          if (lines >= 2 && !opened && due == Nl) out += o.eol;
          newline(st.size());
        }
        for (size_t i = p; i < e; i++) {  // (line ends inside a block comment: the document's)
          if (b[i] == '\r') {
            if (i + 1 < e && b[i + 1] == '\n') i++;
            out += o.eol;
          } else if (b[i] == '\n') {
            out += o.eol;
          } else {
            out += b[i];
          }
        }
        any = true;
        opened = false;
        if (isLine) {
          due = Nl;
          afterLine = true;
          afterBlock = false;
        } else {
          afterBlock = due != Nl;
          if (due != Nl) due = Space;
        }
      }
      p = e;
      skip();
      continue;
    }
    if (state == TopEnd && o.strict)
      return fail(p, L"JSON 只能有一个顶层值，这里还有内容: " + What(s, p) + L" (JSON Lines 文件请用 .jsonl 扩展名)");

    if (c == '{' || c == '[') {
      if (!valuePos()) return failExpect(p);
      sepValue();
      if (emit) out += c;
      st.push_back({c, p});
      r.maxDepth = std::max(r.maxDepth, st.size());
      r.values++;
      state = c == '{' ? KeyOrClose : ValueOrClose;
      tokenDone();
      opened = true;
      due = Nl;
      p++;
      skip();
      continue;
    }

    if (c == '}' || c == ']') {
      const char open = c == '}' ? '{' : '[';
      bool ok = false;
      if (!st.empty() && st.back().ch == open) {
        if (state == CommaOrClose || (c == '}' && state == KeyOrClose) || (c == ']' && state == ValueOrClose)) ok = true;
        else if (afterComma && (state == Key || state == Value)) {
          if (o.strict) return fail(lastComma, L"多余的逗号：JSON 不允许在最后一项之后加逗号 (.jsonc 等文件才允许)");
          r.trailingCommas = true;
          ok = true;
        }
      }
      if (!ok) {
        if (st.empty()) return fail(p, Format(L"多余的 '%c' (前面没有对应的 '%c')", c, open));
        return failExpect(p);
      }
      st.pop_back();
      if (fmt) {
        if (!opened) newline(st.size());
        out += c;
      } else if (emit) {
        out += c;
      }
      tokenDone();
      valueDone();
      p++;
      skip();
      continue;
    }

    if (c == ',') {
      if (state != CommaOrClose) {
        if (state == TopEnd) return fail(p, L"顶层的多个值之间不能用 ',' 分隔 (如果是数组，请用 [ ] 括起来)");
        return failExpect(p);
      }
      if (fmt && afterLine) newline(st.size());
      if (emit) out += ',';
      tokenDone();
      state = st.back().ch == '{' ? Key : Value;
      afterComma = true;
      lastComma = p;
      due = Nl;
      p++;
      skip();
      continue;
    }

    if (c == ':') {
      if (state != Colon) return failExpect(p);
      if (fmt && afterLine) newline(st.size());
      if (emit) out += ':';
      tokenDone();
      state = Value;
      due = Space;
      p++;
      skip();
      continue;
    }

    if (c == '"') {
      const bool key = state == Key || state == KeyOrClose;
      if (!key && !valuePos()) return failExpect(p);
      size_t q = p + 1;
      for (;;) {
        if (q >= n) return fail(p, L"字符串没有结束 (缺少右引号 \")");
        const unsigned char ch = b[q];
        if (ch == '"') break;
        if (ch == '\\') {
          if (q + 1 >= n) return fail(p, L"字符串没有结束 (缺少右引号 \")");
          const char e = b[q + 1];
          if (e == 'u') {
            if (q + 6 > n || !IsHex(b[q + 2]) || !IsHex(b[q + 3]) || !IsHex(b[q + 4]) || !IsHex(b[q + 5]))
              return fail(q, L"无效的 \\u 转义 (需要 4 位十六进制数字)");
            q += 6;
          } else if (e && strchr("\"\\/bfnrt", e)) {
            q += 2;
          } else {
            return fail(q, L"无效的转义序列 \\" + (q + 1 < n ? What(s, q + 1) : L"") + L" (可用: \\\" \\\\ \\/ \\b \\f \\n \\r \\t \\uXXXX)");
          }
          continue;
        }
        if (ch < 0x20) {
          if (ch == '\n' || ch == '\r') return fail(q, L"字符串没有结束：行尾缺少右引号 \"");
          return fail(q, Format(L"字符串中有未转义的控制字符 0x%02X (应写成 \\u%04X)", ch, ch));
        }
        q++;
      }
      sepValue();
      if (emit) out.append(b + p, q + 1 - p);
      tokenDone();
      if (key) {
        state = Colon;
        due = None;
      } else {
        r.values++;
        valueDone();
      }
      p = q + 1;
      skip();
      continue;
    }

    if (c == '-' || IsDigit(c)) {
      if (!valuePos()) {
        if (state == Key || state == KeyOrClose) return fail(p, L"属性名必须是双引号字符串，但遇到 " + Snippet(s, p));
        return failExpect(p);
      }
      size_t q = p;
      bool ok = true;
      if (b[q] == '-') q++;
      if (q < n && b[q] == '0') q++;
      else if (q < n && IsDigit(b[q]))
        while (q < n && IsDigit(b[q])) q++;
      else ok = false;
      if (ok && q < n && b[q] == '.') {
        q++;
        if (q < n && IsDigit(b[q]))
          while (q < n && IsDigit(b[q])) q++;
        else ok = false;
      }
      if (ok && q < n && (b[q] == 'e' || b[q] == 'E')) {
        q++;
        if (q < n && (b[q] == '+' || b[q] == '-')) q++;
        if (q < n && IsDigit(b[q]))
          while (q < n && IsDigit(b[q])) q++;
        else ok = false;
      }
      if (ok && q < n && !IsDelim(b[q])) ok = false;
      if (!ok) return fail(p, L"无效的数字 " + Snippet(s, p));
      sepValue();
      if (emit) out.append(b + p, q - p);
      tokenDone();
      r.values++;
      valueDone();
      p = q;
      skip();
      continue;
    }

    if (IsWordChar(c)) {
      size_t q = p;
      while (q < n && IsWordChar(b[q])) q++;
      std::string_view w(b + p, q - p);
      if (state == Key || state == KeyOrClose) return fail(p, L"属性名必须用双引号括起来，但遇到 " + Snippet(s, p));
      if (!valuePos()) return failExpect(p);
      if (w != "true" && w != "false" && w != "null")
        return fail(p, L"无效的值 " + Snippet(s, p) + L" (只能是 true、false、null、数字、字符串、对象或数组)");
      if (q < n && !IsDelim(b[q])) return fail(p, L"无效的值 " + Snippet(s, p));
      sepValue();
      if (emit) out.append(b + p, q - p);
      tokenDone();
      r.values++;
      valueDone();
      p = q;
      skip();
      continue;
    }

    if (c == '\'') return fail(p, L"JSON 字符串必须用双引号 \"，不能用单引号");
    return failExpect(p);
  }

  if (!st.empty()) {
    r.openPos = st.back().pos;
    r.openCh = st.back().ch;
    return fail(wsFrom, L"文本意外结束：" + expectedText());
  }
  if (emit) keepWs(wsFrom, n);  // the white space after the last token
  if (o.progress) o.progress->fetch_add(n - reported);
  r.ok = true;
  return true;
}
}  // namespace json

namespace {
// ================================================================ shared helpers
wstring g_last = L"idle";  // tag of the last outcome (test hook)
wstring g_msg;             // its message

void Say(const wstring& tag, const wstring& msg, int level = 0) {
  g_last = tag;
  g_msg = msg;
  if (!msg.empty()) g_wb->Notify(msg, level);
}

string EolOf(const Sci& s) {
  int m = (int)s(SCI_GETEOLMODE);
  return m == SC_EOL_CRLF ? "\r\n" : m == SC_EOL_CR ? "\r" : "\n";
}

// every line end (CR LF, LF, CR) as `eol`
string NormalizeEol(std::string_view t, const string& eol) {
  string r;
  r.reserve(t.size() + t.size() / 16);
  for (size_t i = 0; i < t.size(); i++) {
    if (t[i] == '\r') {
      if (i + 1 < t.size() && t[i + 1] == '\n') i++;
      r += eol;
    } else if (t[i] == '\n') {
      r += eol;
    } else {
      r += t[i];
    }
  }
  return r;
}

size_t CharIndex(std::string_view s, size_t pos) {  // characters before byte pos (1-based index of the one at pos)
  size_t k = 1;
  for (size_t i = 0; i < pos && i < s.size(); i++)
    if (((unsigned char)s[i] & 0xC0) != 0x80) k++;
  return k;
}

EditorGroup* ViewOf(const Doc* d) {
  if (EditorGroup* g = g_wb->ActiveGroup(); g && g->Attached() == d) return g;
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (g_wb->Group(i)->Attached() == d) return g_wb->Group(i);
  return nullptr;
}

struct Target {
  EditorGroup* g = nullptr;
  Doc* d = nullptr;
};
// the active text editor, or a message why not
bool GetTarget(Target& t, bool write) {
  t.d = g_wb->ActiveDoc();
  t.g = g_wb->ActiveGroup();
  auto no = [](const wstring& m) {
    Say(L"refused", m, 1);
    return false;
  };
  if (!t.d || !t.g) return no(L"没有打开的文本编辑器。");
  if (t.d->kind == DocKind::Huge) return no(L"此文件很大，以只读的大文件模式打开，不支持文本工具。");
  if (t.d->kind != DocKind::Text || !t.d->sdoc || t.d->binary) return no(L"文本工具只能用于文本编辑器。");
  if (t.d->loading) return no(L"文件仍在加载。");
  if (t.g->Attached() != t.d) return no(L"文本工具只能用于文本编辑器。");
  if (write && (t.d->readOnly || t.g->sci(SCI_GETREADONLY))) return no(L"文档是只读的。");
  return true;
}

struct Range {
  sptr_t a = 0, b = 0;
  int idx = 0;  // selection number
};
// the selections, in document order
std::vector<Range> Selections(const Sci& s, bool nonEmpty) {
  std::vector<Range> r;
  int n = (int)s(SCI_GETSELECTIONS);
  for (int i = 0; i < n; i++) {
    sptr_t a = s(SCI_GETSELECTIONNSTART, i), b = s(SCI_GETSELECTIONNEND, i);
    if (!nonEmpty || b > a) r.push_back({a, b, i});
  }
  std::sort(r.begin(), r.end(), [](const Range& x, const Range& y) { return x.a < y.a; });
  return r;
}

// Replaces each range (document order, not overlapping) with its text as one undo step. Then each new text is
// selected (select) or a caret is put after it; the main selection stays the one it was.
void ReplaceRanges(const Sci& s, const std::vector<Range>& rs, const std::vector<string>& texts, bool select) {
  int mainSel = (int)s(SCI_GETMAINSELECTION);
  s(SCI_BEGINUNDOACTION);
  for (size_t i = rs.size(); i-- > 0;) {
    if (s.Text(rs[i].a, rs[i].b) == texts[i]) continue;
    s(SCI_SETTARGETRANGE, rs[i].a, rs[i].b);
    s(SCI_REPLACETARGET, texts[i].size(), (sptr_t)texts[i].data());
  }
  s(SCI_ENDUNDOACTION);
  s(SCI_CHANGESELECTIONMODE, SC_SEL_STREAM);  // (a rectangular selection becomes one selection per new text)
  sptr_t delta = 0;
  int mainNew = 0;
  for (size_t i = 0; i < rs.size(); i++) {
    sptr_t a = rs[i].a + delta, e = a + (sptr_t)texts[i].size();
    delta += (sptr_t)texts[i].size() - (rs[i].b - rs[i].a);
    sptr_t anchor = select ? a : e;
    if (i == 0) s(SCI_SETSELECTION, e, anchor);
    else s(SCI_ADDSELECTION, e, anchor);
    if (rs[i].idx == mainSel) mainNew = (int)i;
  }
  if (!rs.empty()) s(SCI_SETMAINSELECTION, mainNew);
  s(SCI_SCROLLCARET);
}

// ================================================================ JSON commands
using json::Mode;
constexpr UINT_PTR kTickTimer = 0x5458;    // on the main window, with its own TIMERPROC
constexpr size_t kSyncBytes = 256u << 10;  // up to this much is done at once on the UI thread
constexpr size_t kMinimalBytes = 16u << 20;  // up to this the result is applied as a minimal (line) edit
constexpr size_t kLongLine = 4u << 20;       // 压缩 making a line longer than this asks first

struct Piece {
  Range r;
  string text, base;
  json::Result res;
};
struct Job {
  Mode mode = Mode::Format;
  std::weak_ptr<Doc> doc;
  const Doc* raw = nullptr;
  wstring title;
  uint64_t version = 0;
  sptr_t docLen = 0;
  bool whole = false, strict = false;
  std::vector<Piece> pieces;
  string eol, unit;
  size_t total = 0;
  std::atomic<size_t> progress{0};
  std::atomic<bool> cancel{false};
  bool userCancel = false, changed = false, noMemory = false;
  uint64_t started = 0;
};
std::shared_ptr<Job> g_job;

const wchar_t* Verb(Mode m) { return m == Mode::Format ? L"格式化" : m == Mode::Minify ? L"压缩" : L"检查"; }

// files that are JSON with comments although named .json (VS Code's list, mostly)
bool IsJsonc(const Doc* d) {
  if (d->path.empty()) return true;  // untitled: no reason to be strict
  wstring ext = PathExt(d->path), name = Lower(PathName(d->path));
  if (ext != L"json") return true;  // .jsonc, .json5, .jsonl, .code-workspace, a log...: lenient
  static const wchar_t* names[] = {L"tsconfig.json", L"jsconfig.json", L"settings.json", L"launch.json", L"tasks.json",
                                   L"keybindings.json", L"extensions.json", L"devcontainer.json", L".devcontainer.json",
                                   L"argv.json", L".eslintrc.json", L".babelrc.json", L"api-extractor.json"};
  for (auto* x : names)
    if (name == x) return true;
  return name.rfind(L"tsconfig.", 0) == 0 || name.rfind(L"jsconfig.", 0) == 0;
}

void Work(Job& j) {
  for (auto& pc : j.pieces) {
    json::Options o;
    o.mode = j.mode;
    o.strict = j.strict;
    o.eol = j.eol;
    o.unit = j.unit;
    o.base = pc.base;
    o.progress = &j.progress;
    o.cancel = &j.cancel;
    try {
      json::Process(pc.text, o, pc.res);
    } catch (const std::bad_alloc&) {
      pc.res = {};
      j.noMemory = true;
    }
    if (!pc.res.ok) break;
  }
}

void CALLBACK Tick(HWND, UINT, UINT_PTR, DWORD) {
  auto j = g_job;
  if (!j) {
    KillTimer(g_mainHwnd, kTickTimer);
    return;
  }
  DocPtr d = j->doc.lock();
  // the document changed (or went): the result could not be applied, so stop now
  if (!j->cancel && (!d || d->version != j->version || (j->mode != Mode::Validate && d->readOnly))) {
    j->changed = true;
    j->cancel = true;
  }
  if (NowMs() - j->started >= 200) g_wb->UpdateStatus();
}

// the line and column (as the status bar shows them) of a position of d
void LineCol(Doc* d, sptr_t pos, sptr_t& line, sptr_t& col) {
  EditorGroup* v = ViewOf(d);
  Sci& s = v ? v->sci : HelperSci();
  if (!v) s(SCI_SETDOCPOINTER, 0, d->sdoc);
  pos = std::clamp<sptr_t>(pos, 0, s(SCI_GETLENGTH));
  line = s(SCI_LINEFROMPOSITION, pos) + 1;
  col = s(SCI_GETCOLUMN, pos) + 1;
  if (!v) s(SCI_SETDOCPOINTER, 0, 0);
}

void ReportError(Doc* d, const Job& j, const Piece& pc, size_t index) {
  const json::Result& r = pc.res;
  sptr_t pos = pc.r.a + (sptr_t)r.errPos, line, col;
  LineCol(d, pos, line, col);
  wstring where = Format(L"行 %lld，列 %lld", (long long)line, (long long)col);
  wstring sel = j.pieces.size() > 1 ? Format(L" (第 %zu 个选区)", index + 1) : L"";
  wstring msg;
  if (r.commentRefused) {
    msg = L"JSON: " + r.err + L" (第一个注释在" + where + L")" + sel;
  } else {
    msg = L"JSON 语法错误 (" + where + L"): " + r.err + sel;
    if (r.openPos != SIZE_MAX) {
      sptr_t ol, oc;
      LineCol(d, pc.r.a + (sptr_t)r.openPos, ol, oc);
      msg += Format(L" · 行 %lld 列 %lld 的 '%c' 没有闭合", (long long)ol, (long long)oc, r.openCh);
    }
  }
  // the caret to the error (in the view showing the document)
  if (EditorGroup* v = ViewOf(d)) {
    sptr_t p = std::clamp<sptr_t>(pos, 0, v->sci(SCI_GETLENGTH));
    sptr_t l = v->sci(SCI_LINEFROMPOSITION, p);
    sptr_t cu = v->sci(SCI_COUNTCODEUNITS, v->sci(SCI_POSITIONFROMLINE, l), p);
    v->GotoLine((int)l + 1, (int)cu + 1, 0, v == g_wb->ActiveGroup());
  }
  Say(r.commentRefused ? L"refused-comments" : Format(L"error line=%lld col=%lld", (long long)line, (long long)col), msg,
      r.commentRefused ? 1 : 2);
}

wstring Took(uint64_t ms) { return ms < 100 ? L"" : Format(L" (%.1f 秒)", ms / 1000.0); }

void Finish(const std::shared_ptr<Job>& j) {
  if (g_job == j) {
    g_job.reset();
    KillTimer(g_mainHwnd, kTickTimer);
    g_wb->UpdateStatus();
  }
  uint64_t ms = NowMs() - j->started;
  DocPtr d = j->doc.lock();
  if (!d || !d->sdoc) return Say(L"closed", L"");
  if (j->userCancel) return Say(L"cancelled", wstring(L"已取消 JSON ") + Verb(j->mode) + L"。");
  if (j->changed || d->version != j->version || (j->mode != Mode::Validate && d->readOnly))
    return Say(L"discarded", wstring(L"JSON ") + Verb(j->mode) + L"期间文档有改动，未做更改。请再试一次。", 1);
  if (j->noMemory) return Say(L"no-memory", L"内存不足，JSON 没有" + wstring(Verb(j->mode)) + (j->mode == Mode::Validate ? L"。" : L"，未做更改。"), 2);
  for (size_t i = 0; i < j->pieces.size(); i++) {
    const json::Result& r = j->pieces[i].res;
    if (r.ok) continue;
    if (r.tooBig)
      return Say(L"too-big", L"JSON 格式化的结果太大 (超过 256 MB，可能是嵌套太深)，未做更改。可以改用“JSON: 压缩”。", 2);
    if (r.cancelled) return Say(L"cancelled", wstring(L"已取消 JSON ") + Verb(j->mode) + L"。");
    return ReportError(d.get(), *j, j->pieces[i], i);
  }
  size_t values = 0, top = 0, depth = 0;
  bool comments = false, commas = false;
  for (auto& pc : j->pieces) {
    values += pc.res.values, top += pc.res.topValues, depth = std::max(depth, pc.res.maxDepth);
    comments |= pc.res.comments, commas |= pc.res.trailingCommas;
  }
  wstring extra = comments || commas ? wstring(L"；含") + (comments ? L"注释" : L"") + (comments && commas ? L"和" : L"") +
                                           (commas ? L"尾随逗号" : L"") + L" (按 JSONC 处理)"
                                     : L"";
  if (j->mode == Mode::Validate) {
    wstring m = L"JSON 语法正确：";
    if (top > 1) m += Format(L"%zu 个顶层值 (JSON Lines)，", top);
    m += Format(L"共 %s 个值，最多嵌套 %zu 层", FormatCount(values).c_str(), depth) + extra + Took(ms);
    if (j->pieces.size() > 1) m += Format(L" · %zu 个选区", j->pieces.size());
    return Say(Format(L"valid values=%zu top=%zu depth=%zu", values, top, depth), m);
  }
  bool same = true;
  for (auto& pc : j->pieces) same = same && pc.res.out == pc.text;
  if (same)
    return Say(L"nochange", j->mode == Mode::Format ? L"JSON 已是格式化后的样子。" : L"JSON 已是压缩后的样子。");

  if (j->mode == Mode::Minify) {
    // a very long line is slow to show and to edit (every layout measures it whole): asked first
    auto longest = [](std::string_view t) {
      size_t m = 0;
      for (size_t s0 = 0;;) {
        size_t e = t.find('\n', s0);
        m = std::max(m, (e == std::string_view::npos ? t.size() : e) - s0);
        if (e == std::string_view::npos) return m;
        s0 = e + 1;
      }
    };
    size_t lo = 0, li = 0;
    for (auto& pc : j->pieces) lo = std::max(lo, longest(pc.res.out)), li = std::max(li, longest(pc.text));
    if (lo > kLongLine && lo > li) {
      wstring q = L"压缩后会有一行长达 " + FormatSize(lo) +
                  L" 的文本。\n\n编辑器显示和编辑这么长的一行会很慢，每次可能卡住几秒到几十秒。\n\n仍然压缩吗？";
      g_last = L"asking";
      if (g_wb->Ask(q, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return Say(L"declined", L"已取消压缩。");
      // (the dialog ran a message loop)
      if (!d->sdoc || d->version != j->version || d->readOnly)
        return Say(L"discarded", L"JSON 压缩期间文档有改动，未做更改。请再试一次。", 1);
    }
  }
  EditorGroup* view = ViewOf(d.get());
  Sci& s = view ? view->sci : HelperSci();
  if (!view) s(SCI_SETDOCPOINTER, 0, d->sdoc);
  if (s(SCI_GETLENGTH) != j->docLen) {  // (cannot happen: every change bumps the version)
    if (!view) s(SCI_SETDOCPOINTER, 0, 0);
    return Say(L"discarded", L"JSON 处理期间文档有改动，未做更改。请再试一次。", 1);
  }
  uint64_t t0 = NowMs();
  size_t inBytes = 0, outBytes = 0;
  for (auto& pc : j->pieces) inBytes += pc.text.size(), outBytes += pc.res.out.size();
  if (j->whole) {
    const string& out = j->pieces[0].res.out;
    if (inBytes <= kMinimalBytes && outBytes <= kMinimalBytes) {
      formatter::ApplyMinimal(s, out);  // (unchanged lines keep their bookmarks; the caret follows the text)
    } else {
      s(SCI_BEGINUNDOACTION);
      s(SCI_SETTARGETRANGE, 0, s(SCI_GETLENGTH));
      s(SCI_REPLACETARGET, out.size(), (sptr_t)out.data());
      s(SCI_ENDUNDOACTION);
      s(SCI_GOTOPOS, 0);
    }
  } else {
    std::vector<Range> rs;
    std::vector<string> texts;
    for (auto& pc : j->pieces) rs.push_back(pc.r), texts.push_back(std::move(pc.res.out));
    ReplaceRanges(s, rs, texts, true);
  }
  uint64_t applyMs = NowMs() - t0;
  if (!view) {
    s(SCI_SETDOCPOINTER, 0, 0);
    d->version++;
    d->dirty = true;
    autosave::Edited(d.get());  // (no view reports this change: auto-save after a delay is started here)
    g_wb->DocChanged(d.get());
  }
  wstring m = j->whole ? L"JSON 已" : L"选定的 JSON 已";
  if (j->mode == Mode::Format) {
    m += L"格式化";
    if (top > 1) m += Format(L" (%zu 个值，JSON Lines)", top);
  } else {
    m += L"压缩: " + FormatSize(inBytes) + L" → " + FormatSize(outBytes);
    if (top > 1) m += Format(L" (%zu 个值，每行一个)", top);
  }
  Say(Format(L"applied ms=%d apply=%d", (int)ms, (int)applyMs), m + extra + Took(ms + applyMs));
}

void RunJson(Mode mode) {
  Target t;
  if (!GetTarget(t, mode != Mode::Validate)) return;
  if (g_job) {
    Say(L"busy", g_job->raw == t.d ? L"正在处理此文件的 JSON，请稍候 (点击状态栏可以取消)。" : L"正在处理另一个文件的 JSON，请稍候。", 1);
    return;
  }
  Sci& s = t.g->sci;
  auto j = std::make_shared<Job>();
  j->mode = mode;
  j->doc = g_wb->Share(t.d);
  j->raw = t.d;
  j->title = t.d->title;
  j->version = t.d->version;
  j->docLen = s(SCI_GETLENGTH);
  j->eol = EolOf(s);
  int width = (int)s(SCI_GETINDENT);
  if (width <= 0) width = (int)s(SCI_GETTABWIDTH);
  if (width <= 0) width = 4;
  j->unit = s(SCI_GETUSETABS) ? string("\t") : string((size_t)std::clamp(width, 1, 16), ' ');
  j->strict = mode == Mode::Validate && !IsJsonc(t.d);
  std::vector<Range> rs = Selections(s, true);
  j->whole = rs.empty();
  if (j->whole) {
    Piece pc;
    pc.r = {0, j->docLen, 0};
    pc.text.assign((const char*)s(SCI_GETCHARACTERPOINTER), (size_t)j->docLen);
    j->pieces.push_back(std::move(pc));
  } else {
    for (auto& r : rs) {
      Piece pc;
      pc.r = r;
      pc.text = s.Text(r.a, r.b);
      // the indentation of the line the selection starts on: the lines after the first get it too
      sptr_t ls = s(SCI_POSITIONFROMLINE, s(SCI_LINEFROMPOSITION, r.a));
      string head = s.Text(ls, std::min(r.a, (sptr_t)s(SCI_GETLINEINDENTPOSITION, s(SCI_LINEFROMPOSITION, r.a))));
      pc.base = head;
      j->pieces.push_back(std::move(pc));
    }
  }
  for (auto& pc : j->pieces) j->total += pc.text.size();
  j->started = NowMs();
  if (j->total <= kSyncBytes) {
    Work(*j);
    Finish(j);
    return;
  }
  g_job = j;
  g_last = L"running";
  g_msg.clear();
  SetTimer(g_mainHwnd, kTickTimer, 150, job::UiTimer<Tick>);
  StartJob([j] { Work(*j); }, [j] { Finish(j); }, [j] {
    j->noMemory = true;
    Finish(j);
  });
}

// ================================================================ line tools
enum class LineOp { Unique, Reverse, RemoveEmpty, Natural };

bool BlankLine(std::string_view l) {
  for (size_t i = 0; i < l.size();) {
    unsigned char c = l[i];
    if (c == ' ' || c == '\t' || c == '\f' || c == '\v') i++;
    else if (l.substr(i, 3) == "\xE3\x80\x80") i += 3;  // U+3000 ideographic space
    else if (l.substr(i, 2) == "\xC2\xA0") i += 2;      // U+00A0 no-break space
    else return false;
  }
  return true;
}

void RunLines(LineOp op) {
  Target t;
  if (!GetTarget(t, true)) return;
  Sci& s = t.g->sci;
  // the lines of the selections (a selection ending at the start of a line leaves that line out), else every line
  sptr_t l1 = -1, l2 = -1;
  for (auto& r : Selections(s, true)) {
    sptr_t la = s(SCI_LINEFROMPOSITION, r.a), lb = s(SCI_LINEFROMPOSITION, r.b);
    if (lb > la && s(SCI_POSITIONFROMLINE, lb) == r.b) lb--;
    l1 = l1 < 0 ? la : std::min(l1, la);
    l2 = std::max(l2, lb);
  }
  bool whole = l1 < 0 || l1 == l2;
  if (whole) {
    l1 = 0;
    l2 = s(SCI_GETLINECOUNT) - 1;
    if (l2 > 0 && s(SCI_POSITIONFROMLINE, l2) == s(SCI_GETLENGTH)) l2--;  // the empty line after the final line end
  }
  std::vector<string> lines;
  lines.reserve((size_t)(l2 - l1 + 1));
  for (sptr_t l = l1; l <= l2; l++) lines.push_back(s.LineText(l));
  std::vector<string> res;
  size_t n = lines.size();
  wstring scope = whole ? L"" : Format(L" (选定的 %zu 行)", n);
  switch (op) {
    case LineOp::Unique: {
      std::unordered_set<std::string_view> seen;
      seen.reserve(n * 2);
      std::vector<bool> keep(n);
      for (size_t i = 0; i < n; i++) keep[i] = seen.insert(lines[i]).second;
      for (size_t i = 0; i < n; i++)
        if (keep[i]) res.push_back(lines[i]);
      break;
    }
    case LineOp::Reverse: res.assign(lines.rbegin(), lines.rend()); break;
    case LineOp::RemoveEmpty:
      for (auto& l : lines)
        if (!BlankLine(l)) res.push_back(l);
      break;
    case LineOp::Natural: {
      std::vector<std::pair<wstring, size_t>> keys;
      keys.reserve(n);
      for (size_t i = 0; i < n; i++) keys.push_back({Widen(lines[i]), i});
      std::stable_sort(keys.begin(), keys.end(), [&](const auto& x, const auto& y) {
        int c = StrCmpLogicalW(x.first.c_str(), y.first.c_str());
        if (c == 0) c = lines[x.second].compare(lines[y.second]);
        return c < 0;
      });
      for (auto& k : keys) res.push_back(lines[k.second]);
      break;
    }
  }
  if (res == lines) {
    switch (op) {
      case LineOp::Unique: return Say(L"nochange", L"没有重复行" + scope + L"。");
      case LineOp::Reverse: return Say(L"nochange", n < 2 ? L"只有一行，无需反转。" : L"反转后顺序不变。");
      case LineOp::RemoveEmpty: return Say(L"nochange", L"没有空行" + scope + L"。");
      case LineOp::Natural: return Say(L"nochange", L"已经是自然顺序" + scope + L"。");
    }
  }
  string eol = EolOf(s), mid;
  for (size_t i = 0; i < res.size(); i++) {
    if (i) mid += eol;
    mid += res[i];
  }
  sptr_t a = s(SCI_POSITIONFROMLINE, l1), b = s(SCI_GETLINEENDPOSITION, l2);
  if (res.empty()) {  // every line goes, with its line end
    if (l2 + 1 < s(SCI_GETLINECOUNT)) b = s(SCI_POSITIONFROMLINE, l2 + 1);
    else if (l1 > 0) a = s(SCI_GETLINEENDPOSITION, l1 - 1);
  }
  if (whole) {
    sptr_t len = s(SCI_GETLENGTH);
    string full = res.empty() && b == len ? string() : s.Text(0, a) + mid + s.Text(b, len);
    formatter::ApplyMinimal(s, full);
  } else {
    s(SCI_BEGINUNDOACTION);
    s(SCI_SETTARGETRANGE, a, b);
    s(SCI_REPLACETARGET, mid.size(), (sptr_t)mid.data());
    s(SCI_ENDUNDOACTION);
    s(SCI_SETSEL, a, a + (sptr_t)mid.size());
  }
  size_t removed = n - res.size();
  switch (op) {
    case LineOp::Unique: return Say(Format(L"removed=%zu", removed), Format(L"已删除 %zu 个重复行", removed) + scope + L"，保留每行第一次出现的位置。");
    case LineOp::Reverse: return Say(Format(L"reversed=%zu", n), Format(L"已反转 %zu 行的顺序。", n));
    case LineOp::RemoveEmpty: return Say(Format(L"removed=%zu", removed), Format(L"已删除 %zu 个空行", removed) + scope + L"。");
    case LineOp::Natural: return Say(Format(L"sorted=%zu", n), Format(L"已按自然顺序排序 %zu 行。", n));
  }
}

// ================================================================ encode / decode
// A transform of one selection's UTF-8 text; false with a message (nothing is changed then).
using Xform = bool (*)(std::string_view in, string& out, wstring& err, const string& eol);

const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

bool CheckText(const string& out, wstring& err) {
  if (!IsValidUtf8(out.data(), out.size()) || out.find('\0') != string::npos) {
    err = L"解码结果不是 UTF-8 文本 (可能是二进制数据)，未做更改";
    return false;
  }
  return true;
}

bool B64Encode(std::string_view in, string& out, wstring&, const string&) {
  out.reserve((in.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    uint32_t v = ((unsigned char)in[i] << 16) | ((unsigned char)in[i + 1] << 8) | (unsigned char)in[i + 2];
    out += kB64[v >> 18], out += kB64[(v >> 12) & 63], out += kB64[(v >> 6) & 63], out += kB64[v & 63];
  }
  if (i + 1 == in.size()) {
    uint32_t v = (unsigned char)in[i] << 16;
    out += kB64[v >> 18], out += kB64[(v >> 12) & 63], out += "==";
  } else if (i + 2 == in.size()) {
    uint32_t v = ((unsigned char)in[i] << 16) | ((unsigned char)in[i + 1] << 8);
    out += kB64[v >> 18], out += kB64[(v >> 12) & 63], out += kB64[(v >> 6) & 63], out += '=';
  }
  return true;
}

bool B64Decode(std::string_view in, string& out, wstring& err, const string& eol) {
  uint32_t acc = 0;
  int bits = 0;
  size_t chars = 0, pad = 0;
  string raw;
  raw.reserve(in.size() * 3 / 4);
  for (size_t i = 0; i < in.size(); i++) {
    unsigned char c = in[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    if (c == '=') {
      pad++;
      continue;
    }
    int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
          : c == '+' || c == '-' ? 62 : c == '/' || c == '_' ? 63 : -1;
    if (v < 0 || pad) {
      err = (pad ? L"'=' 之后还有内容 " : L"不是 Base64 字符: ") + json::What(in, i) + Format(L" (第 %zu 个字符)", CharIndex(in, i));
      return false;
    }
    acc = (acc << 6) | (uint32_t)v;
    bits += 6;
    chars++;
    if (bits >= 8) {
      bits -= 8;
      raw += (char)((acc >> bits) & 0xFF);
    }
  }
  if (!chars) {
    err = L"没有 Base64 内容";
    return false;
  }
  if (chars % 4 == 1 || pad > 2 || (pad && (chars + pad) % 4)) {
    err = L"长度不对，不是完整的 Base64 (可能被截断了)";
    return false;
  }
  if (!CheckText(raw, err)) return false;
  out = NormalizeEol(raw, eol);
  return true;
}

bool UrlEncode(std::string_view in, string& out, wstring&, const string&) {
  static const char hex[] = "0123456789ABCDEF";
  for (unsigned char c : in) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
      out += (char)c;
    else
      out += '%', out += hex[c >> 4], out += hex[c & 15];
  }
  return true;
}

int HexVal(char c) {
  return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

bool UrlDecode(std::string_view in, string& out, wstring& err, const string& eol) {
  string raw;
  for (size_t i = 0; i < in.size(); i++) {
    if (in[i] != '%') {
      raw += in[i];
      continue;
    }
    int h = i + 2 < in.size() ? HexVal(in[i + 1]) : -1, l = h >= 0 ? HexVal(in[i + 2]) : -1;
    if (h < 0 || l < 0) {
      err = L"无效的百分号编码 '" + Widen(in.substr(i, std::min<size_t>(3, in.size() - i))) +
            Format(L"' (第 %zu 个字符；%% 后面应是两位十六进制数字)", CharIndex(in, i));
      return false;
    }
    raw += (char)(h * 16 + l);
    i += 2;
  }
  if (!CheckText(raw, err)) return false;
  out = NormalizeEol(raw, eol);
  return true;
}

void AppendUtf8(string& out, uint32_t cp) {
  if (cp < 0x80) out += (char)cp;
  else if (cp < 0x800) out += (char)(0xC0 | (cp >> 6)), out += (char)(0x80 | (cp & 63));
  else if (cp < 0x10000)
    out += (char)(0xE0 | (cp >> 12)), out += (char)(0x80 | ((cp >> 6) & 63)), out += (char)(0x80 | (cp & 63));
  else
    out += (char)(0xF0 | (cp >> 18)), out += (char)(0x80 | ((cp >> 12) & 63)), out += (char)(0x80 | ((cp >> 6) & 63)),
        out += (char)(0x80 | (cp & 63));
}

// the content of a JSON string: line ends become \n (the text's logical line break, whatever the file uses)
bool JsonEscape(std::string_view in, string& out, wstring&, const string&) {
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < in.size(); i++) {
    unsigned char c = in[i];
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r':
        if (i + 1 < in.size() && in[i + 1] == '\n') i++, out += "\\n";
        else out += "\\r";
        break;
      case '\t': out += "\\t"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      default:
        if (c < 0x20) out += "\\u00", out += hex[c >> 4], out += hex[c & 15];
        else out += (char)c;
    }
  }
  return true;
}

bool JsonUnescape(std::string_view in, string& out, wstring& err, const string& eol) {
  // a whole string literal selected, quotes included: its content
  if (in.size() >= 2 && in.front() == '"' && in.back() == '"') {
    size_t bs = 0;
    for (size_t k = in.size() - 1; k > 1 && in[k - 1] == '\\'; k--) bs++;
    if (bs % 2 == 0) in = in.substr(1, in.size() - 2);
  }
  string raw;
  raw.reserve(in.size());
  auto hex4 = [&](size_t at, uint32_t& v) {
    if (at + 4 > in.size()) return false;
    v = 0;
    for (size_t k = at; k < at + 4; k++) {
      int h = HexVal(in[k]);
      if (h < 0) return false;
      v = v * 16 + (uint32_t)h;
    }
    return true;
  };
  for (size_t i = 0; i < in.size(); i++) {
    if (in[i] != '\\') {
      raw += in[i];
      continue;
    }
    if (i + 1 >= in.size()) {
      err = L"末尾有单独的 '\\'";
      return false;
    }
    char e = in[++i];
    switch (e) {
      case '"': raw += '"'; break;
      case '\\': raw += '\\'; break;
      case '/': raw += '/'; break;
      case 'b': raw += '\b'; break;
      case 'f': raw += '\f'; break;
      case 'n': raw += '\n'; break;
      case 'r': raw += '\r'; break;
      case 't': raw += '\t'; break;
      case 'u': {
        uint32_t cp;
        if (!hex4(i + 1, cp)) {
          err = Format(L"无效的 \\u 转义 (第 %zu 个字符；需要 4 位十六进制数字)", CharIndex(in, i - 1));
          return false;
        }
        i += 4;
        if (cp >= 0xD800 && cp < 0xDC00) {  // a surrogate pair: 😀
          uint32_t lo;
          if (i + 2 < in.size() && in[i + 1] == '\\' && in[i + 2] == 'u' && hex4(i + 3, lo) && lo >= 0xDC00 && lo < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            i += 6;
          } else {
            err = Format(L"孤立的代理项 \\u%04X (第 %zu 个字符；高代理项后面应紧跟低代理项 \\uDC00-\\uDFFF)", cp, CharIndex(in, i - 5));
            return false;
          }
        } else if (cp >= 0xDC00 && cp < 0xE000) {
          err = Format(L"孤立的代理项 \\u%04X (第 %zu 个字符)", cp, CharIndex(in, i - 5));
          return false;
        }
        if (cp == 0) {
          err = L"结果中会有 NUL 字符 (\\u0000)，未做更改";
          return false;
        }
        AppendUtf8(raw, cp);
        break;
      }
      default:
        err = L"无效的转义序列 \\" + json::What(in, i).substr(0) + Format(L" (第 %zu 个字符)", CharIndex(in, i - 1));
        return false;
    }
  }
  out = NormalizeEol(raw, eol);
  return true;
}

bool HtmlEscape(std::string_view in, string& out, wstring&, const string&) {
  for (char c : in) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += c;
    }
  }
  return true;
}

bool HtmlUnescape(std::string_view in, string& out, wstring&, const string& eol) {
  static const std::pair<const char*, uint32_t> named[] = {
      {"amp", '&'},      {"lt", '<'},       {"gt", '>'},       {"quot", '"'},     {"apos", '\''},    {"nbsp", 0xA0},
      {"copy", 0xA9},    {"reg", 0xAE},     {"trade", 0x2122}, {"hellip", 0x2026}, {"mdash", 0x2014}, {"ndash", 0x2013},
      {"lsquo", 0x2018}, {"rsquo", 0x2019}, {"ldquo", 0x201C}, {"rdquo", 0x201D}, {"laquo", 0xAB},   {"raquo", 0xBB},
      {"middot", 0xB7},  {"bull", 0x2022},  {"deg", 0xB0},     {"plusmn", 0xB1},  {"times", 0xD7},   {"divide", 0xF7},
      {"euro", 0x20AC},  {"pound", 0xA3},   {"yen", 0xA5},     {"cent", 0xA2},    {"sect", 0xA7},    {"para", 0xB6},
      {"larr", 0x2190},  {"rarr", 0x2192},  {"uarr", 0x2191},  {"darr", 0x2193},  {"shy", 0xAD},     {"emsp", 0x2003},
      {"ensp", 0x2002},  {"thinsp", 0x2009}};
  string raw;
  raw.reserve(in.size());
  for (size_t i = 0; i < in.size(); i++) {
    if (in[i] != '&') {
      raw += in[i];
      continue;
    }
    size_t semi = in.find(';', i + 1);
    if (semi == std::string_view::npos || semi - i > 12) {
      raw += '&';
      continue;
    }
    std::string_view name = in.substr(i + 1, semi - i - 1);
    uint32_t cp = 0;
    if (name.size() >= 2 && name[0] == '#') {
      bool hex = name[1] == 'x' || name[1] == 'X';
      std::string_view digits = name.substr(hex ? 2 : 1);
      bool ok = !digits.empty();
      for (char c : digits) {
        int v = hex ? HexVal(c) : (c >= '0' && c <= '9' ? c - '0' : -1);
        if (v < 0 || cp > 0x10FFFF) {
          ok = false;
          break;
        }
        cp = cp * (hex ? 16 : 10) + (uint32_t)v;
      }
      if (!ok || cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) cp = 0;
    } else {
      for (auto& [nm, v] : named)
        if (name == nm) cp = v;
    }
    if (!cp) {  // not an entity we know: left as it is
      raw += '&';
      continue;
    }
    AppendUtf8(raw, cp);
    i = semi;
  }
  out = NormalizeEol(raw, eol);
  return true;
}

void RunXform(const wchar_t* name, Xform f, bool decode) {
  Target t;
  if (!GetTarget(t, true)) return;
  Sci& s = t.g->sci;
  std::vector<Range> rs = Selections(s, true);
  if (rs.empty()) return Say(L"refused", wstring(L"请先选中要") + (decode ? L"解码" : L"转换") + L"的文本 (" + name + L")。", 1);
  string eol = EolOf(s);
  std::vector<string> outs(rs.size());
  bool changed = false;
  for (size_t i = 0; i < rs.size(); i++) {
    string in = s.Text(rs[i].a, rs[i].b);
    wstring err;
    if (!f(in, outs[i], err, eol)) {
      wstring which = rs.size() > 1 ? Format(L" (第 %zu 个选区)", i + 1) : L"";
      return Say(L"error: " + err, wstring(name) + L": " + err + which, 2);
    }
    changed = changed || outs[i] != in;
  }
  if (!changed) return Say(L"nochange", wstring(name) + L": 没有需要转换的内容。");
  ReplaceRanges(s, rs, outs, true);
  Say(Format(L"applied sels=%zu", rs.size()), wstring(name) + L"完成" + (rs.size() > 1 ? Format(L" (%zu 个选区)", rs.size()) : L"") + L"。");
}

// ================================================================ insert
string NewUuid() {
  unsigned char u[16];
  if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, u, sizeof u, BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
    // (practically never): the time and a counter, still well formed
    static uint64_t k = 0;
    uint64_t a = NowMs() ^ (GetCurrentProcessId() * 0x9E3779B97F4A7C15ull), b2 = ++k * 0xBF58476D1CE4E5B9ull ^ GetTickCount64();
    memcpy(u, &a, 8), memcpy(u + 8, &b2, 8);
  }
  u[6] = (unsigned char)((u[6] & 0x0F) | 0x40);  // version 4
  u[8] = (unsigned char)((u[8] & 0x3F) | 0x80);  // variant 10
  static const char hex[] = "0123456789abcdef";
  string r;
  for (int i = 0; i < 16; i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10) r += '-';
    r += hex[u[i] >> 4], r += hex[u[i] & 15];
  }
  return r;
}

string NowText(bool iso) {
  SYSTEMTIME utc, loc;
  GetSystemTime(&utc);
  if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &loc)) GetLocalTime(&loc);
  char buf[64];
  if (!iso) {
    snprintf(buf, sizeof buf, "%04d-%02d-%02d %02d:%02d:%02d", loc.wYear, loc.wMonth, loc.wDay, loc.wHour, loc.wMinute, loc.wSecond);
    return buf;
  }
  FILETIME fu, fl;
  SystemTimeToFileTime(&utc, &fu);
  SystemTimeToFileTime(&loc, &fl);
  int64_t diff = (int64_t)((((uint64_t)fl.dwHighDateTime << 32) | fl.dwLowDateTime) - (((uint64_t)fu.dwHighDateTime << 32) | fu.dwLowDateTime));
  int mins = (int)((diff + (diff >= 0 ? 300000000 : -300000000)) / 600000000);  // rounded to the minute
  int am = mins < 0 ? -mins : mins;
  snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d%c%02d:%02d", loc.wYear, loc.wMonth, loc.wDay, loc.wHour, loc.wMinute,
           loc.wSecond, mins < 0 ? '-' : '+', am / 60, am % 60);
  return buf;
}

void RunInsert(const std::function<string()>& gen, const wchar_t* what) {
  Target t;
  if (!GetTarget(t, true)) return;
  Sci& s = t.g->sci;
  std::vector<Range> rs = Selections(s, false);
  std::vector<string> texts;
  for (size_t i = 0; i < rs.size(); i++) texts.push_back(gen());
  ReplaceRanges(s, rs, texts, false);
  Say(Format(L"inserted carets=%zu", rs.size()), rs.size() > 1 ? Format(L"已在 %zu 处插入", rs.size()) + what + L"。" : L"");
}

// ================================================================ column tools
// The lines of the selections (a selection ending at the start of a line leaves that line out), in order.
std::vector<sptr_t> SelectedLines(const Sci& s) {
  std::vector<sptr_t> r;
  for (auto& x : Selections(s, false)) {
    sptr_t la = s(SCI_LINEFROMPOSITION, x.a), lb = s(SCI_LINEFROMPOSITION, x.b);
    if (lb > la && s(SCI_POSITIONFROMLINE, lb) == x.b) lb--;
    for (sptr_t l = la; l <= lb; l++) r.push_back(l);
  }
  std::sort(r.begin(), r.end());
  r.erase(std::unique(r.begin(), r.end()), r.end());
  return r;
}

// 插入序号: "起始 [步长] [位数] [x|X]" (spaces or commas). The start sets the kind: a decimal number (leading zeros
// set the width: 001), a hexadecimal one written 0x1F (the 0x is kept, its digits' case too), or letters (a, A,
// aa: a..z, aa, ab, ...).
struct SeqSpec {
  long long start = 1, step = 1;
  int width = 0, base = 10;  // base 26: letters
  bool upper = false, prefix = false;
};
bool ParseSeq(const wstring& arg, SeqSpec& sp, wstring& why) {
  wstring t = arg;
  for (auto& c : t)
    if (c == L',' || c == L'，' || c == L'\t') c = L' ';
  std::vector<wstring> p;
  for (auto& w : Split(Trim(t), L' '))
    if (!w.empty()) p.push_back(w);
  why = L"格式: 起始 [步长] [位数] [x]，例如「1」「0 10」「001」「1 1 3」「0x0A」「a」。";
  if (p.empty() || p.size() > 4) return false;
  auto num = [](const wstring& w, int base, long long& v) {
    if (w.empty() || w.size() > 18) return false;
    wchar_t* end = nullptr;
    v = wcstoll(w.c_str(), &end, base);
    return end && !*end;
  };
  wstring a = p[0];
  bool minus = a[0] == L'-';
  wstring body = minus ? a.substr(1) : a;
  if (body.size() > 2 && body[0] == L'0' && (body[1] == L'x' || body[1] == L'X')) {
    if (!num(body.substr(2), 16, sp.start)) return false;
    sp.base = 16;
    sp.prefix = true;
    sp.upper = std::any_of(body.begin() + 2, body.end(), [](wchar_t c) { return c >= L'A' && c <= L'F'; });
    sp.width = (int)body.size() - 2;
  } else if (!body.empty() && std::all_of(body.begin(), body.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; })) {
    if (!num(body, 10, sp.start)) return false;
    if (body.size() > 1 && body[0] == L'0') sp.width = (int)body.size();
  } else if (!minus && body.size() <= 4 &&
             (std::all_of(body.begin(), body.end(), [](wchar_t c) { return c >= L'a' && c <= L'z'; }) ||
              std::all_of(body.begin(), body.end(), [](wchar_t c) { return c >= L'A' && c <= L'Z'; }))) {
    sp.base = 26;
    sp.upper = body[0] <= L'Z';
    sp.start = 0;
    for (wchar_t c : body) sp.start = sp.start * 26 + (towlower(c) - L'a' + 1);
  } else {
    return false;
  }
  if (minus) sp.start = -sp.start;
  if (p.size() > 1 && !num(p[1], 10, sp.step)) return false;
  if (p.size() > 2) {
    long long w = 0;
    if (!num(p[2], 10, w) || w < 0 || w > 32) return why = L"位数应为 0 到 32。", false;
    sp.width = (int)w;
  }
  if (p.size() > 3) {
    if (p[3] != L"x" && p[3] != L"X" && p[3] != L"d") return false;
    if (sp.base == 26) return why = L"字母序列不能用 x。", false;
    sp.base = p[3] == L"d" ? 10 : 16;
    sp.upper = p[3] == L"X";
  }
  if (sp.step == 0) return why = L"步长不能为 0。", false;
  return true;
}
// the n-th value (false: below a / outside the range)
bool SeqText(const SeqSpec& sp, long long i, string& out) {
  out.clear();
  unsigned long long as = sp.start < 0 ? 0ull - (unsigned long long)sp.start : (unsigned long long)sp.start;
  unsigned long long st = sp.step < 0 ? 0ull - (unsigned long long)sp.step : (unsigned long long)sp.step;
  if (i > 0 && st > ((unsigned long long)LLONG_MAX - as) / (unsigned long long)i) return false;  // (would overflow)
  long long v = sp.start + sp.step * i;
  if (sp.base == 26) {
    if (v < 1) return false;
    for (; v > 0; v = (v - 1) / 26) out.insert(out.begin(), (char)((sp.upper ? 'A' : 'a') + (v - 1) % 26));
    return true;
  }
  bool neg = v < 0;
  unsigned long long u = neg ? 0ull - (unsigned long long)v : (unsigned long long)v;
  char buf[32];
  snprintf(buf, sizeof buf, sp.base == 16 ? (sp.upper ? "%llX" : "%llx") : "%llu", u);
  string digits = buf;
  if ((int)digits.size() < sp.width) digits.insert(0, (size_t)sp.width - digits.size(), '0');
  out = string(neg ? "-" : "") + (sp.prefix && sp.base == 16 ? "0x" : "") + digits;
  return true;
}

bool InsertSequence(const wstring& arg) {
  SeqSpec sp;
  wstring why;
  if (!ParseSeq(arg, sp, why)) return Say(L"refused", why, 1), false;
  Target t;
  if (!GetTarget(t, true)) return false;
  Sci& s = t.g->sci;
  std::vector<Range> rs;
  std::vector<sptr_t> pad;  // spaces before the number: a caret in virtual space (rectangular selections)
  int n = (int)s(SCI_GETSELECTIONS);
  sptr_t la = s(SCI_LINEFROMPOSITION, s(SCI_GETSELECTIONSTART)), lb = s(SCI_LINEFROMPOSITION, s(SCI_GETSELECTIONEND));
  if (n == 1 && lb > la) {  // one selection over several lines: at the start of each of them
    for (sptr_t l : SelectedLines(s)) {
      sptr_t p = s(SCI_POSITIONFROMLINE, l);
      rs.push_back({p, p, 0});
      pad.push_back(0);
    }
  } else {
    rs = Selections(s, false);
    for (auto& r : rs)
      pad.push_back(std::min(s(SCI_GETSELECTIONNANCHORVIRTUALSPACE, r.idx), s(SCI_GETSELECTIONNCARETVIRTUALSPACE, r.idx)));
  }
  std::vector<string> texts;
  for (size_t i = 0; i < rs.size(); i++) {
    string v;
    if (!SeqText(sp, (long long)i, v))
      return Say(L"refused", Format(L"序列在第 %zu 项超出范围", i + 1) + (sp.base == 26 ? L" (字母序列从 a 开始)。" : L"。"), 1), false;
    texts.push_back(string((size_t)std::max<sptr_t>(0, pad[i]), ' ') + v);
  }
  ReplaceRanges(s, rs, texts, false);
  string first, last;
  SeqText(sp, 0, first);
  SeqText(sp, (long long)rs.size() - 1, last);
  Say(Format(L"sequence n=%zu", rs.size()),
      rs.size() > 1 ? Format(L"已插入 %zu 个序号 (", rs.size()) + Widen(first) + L" … " + Widen(last) + L")。"
                    : L"已插入序号 " + Widen(first) + L"。提示: 先用多个光标、矩形选择 (Alt+拖动) 或选择多行。");
  return true;
}

// 按字符对齐: the first occurrence of `sep` in each selected line is moved to the same column (spaces before it;
// tabs and East Asian wide characters counted as they are shown). Lines without it are left alone.
bool AlignBy(const wstring& arg) {
  wstring sepW = Trim(arg);
  if (sepW.empty()) return Say(L"refused", L"请输入要对齐的字符，例如 = 或 : 或 //。", 1), false;
  Target t;
  if (!GetTarget(t, true)) return false;
  Sci& s = t.g->sci;
  std::vector<sptr_t> lines = SelectedLines(s);
  if (lines.size() < 2) return Say(L"refused", L"请先选择要对齐的多行 (或在多行放置光标)。", 1), false;
  string sep = Narrow(sepW);
  int tab = std::max(1, (int)s(SCI_GETTABWIDTH));
  struct Row {
    sptr_t line, from, to;  // bytes in the line: the white space before the separator [from, to)
    size_t width;           // columns before it, that white space left out
    size_t col;             // the separator's column now
  };
  std::vector<Row> ls;
  size_t target = 0, missing = 0;
  bool spaced = false;
  for (sptr_t l : lines) {
    string text = s.LineText(l);
    size_t p = text.find(sep);
    if (p == string::npos) {
      missing++;
      continue;
    }
    size_t indent = 0;
    while (indent < p && (text[indent] == ' ' || text[indent] == '\t')) indent++;
    size_t e = p;
    while (e > indent && (text[e - 1] == ' ' || text[e - 1] == '\t')) e--;
    if (e < p) spaced = true;
    size_t w = 0;
    for (size_t i = 0; i < e;) {
      if (text[i] == '\t') {
        w = (w / tab + 1) * tab;
        i++;
        continue;
      }
      unsigned char c = (unsigned char)text[i];
      int len = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
      uint32_t cp = c < 0x80 ? c : c >= 0xF0 ? c & 7 : c >= 0xE0 ? c & 15 : c & 31;
      for (int k = 1; k < len; k++) cp = i + k < e ? (cp << 6) | ((unsigned char)text[i + k] & 0x3F) : 0xFFFD;
      w += c < 0x80 ? 1 : (size_t)mdedit::CharCols(cp);
      i += len;
    }
    size_t col = w;
    for (size_t i = e; i < p; i++) col = text[i] == '\t' ? (col / tab + 1) * tab : col + 1;
    ls.push_back({l, (sptr_t)e, (sptr_t)p, w, col});
    target = std::max(target, w);
  }
  wstring shown = L"「" + sepW + L"」";
  if (ls.size() < 2)
    return Say(L"refused", ls.empty() ? L"选定的行中没有" + shown + L"。" : L"选定的行中只有一行含有" + shown + L"，无需对齐。", 1), false;
  // One space more when a line had white space before its separator, unless they all line up right after the
  // longest text already (aligning again then changes nothing: padding given to lines that had none, or to lines
  // with only indentation before the separator, would otherwise count as such white space the next time).
  bool atLongest = std::all_of(ls.begin(), ls.end(), [&](const Row& x) { return x.col == target; });
  if (spaced && !atLongest) target++;
  // the white space before each separator becomes the padding (bottom up: positions above stay valid)
  size_t changed = 0;
  s(SCI_BEGINUNDOACTION);
  for (size_t i = ls.size(); i-- > 0;) {
    const Row& x = ls[i];
    if (x.col == target) continue;  // (in its column already, with spaces or a tab)
    string padding(target - x.width, ' ');
    sptr_t ls0 = s(SCI_POSITIONFROMLINE, x.line);
    s(SCI_SETTARGETRANGE, ls0 + x.from, ls0 + x.to);
    s(SCI_REPLACETARGET, padding.size(), (sptr_t)padding.data());
    changed++;
  }
  s(SCI_ENDUNDOACTION);
  if (changed) s(SCI_SETSEL, s(SCI_POSITIONFROMLINE, lines.front()), s(SCI_GETLINEENDPOSITION, lines.back()));
  wstring skipped = missing ? Format(L"；%zu 行不含", missing) + shown + L"，未改动" : L"";
  if (!changed) return Say(L"nochange", L"已经按" + shown + L"对齐" + skipped + L"。"), true;
  Say(Format(L"aligned=%zu missing=%zu", changed, missing), L"已按" + shown + Format(L"对齐 %zu 行", changed) + skipped + L"。");
  return true;
}

wstring s_seqArg = L"1", s_alignArg = L"=";
// asked in the quick input; the value given is recorded in a keyboard macro
void AskThen(const wchar_t* id, const wstring& prompt, wstring& last, bool (*run)(const wstring&)) {
  Target t;
  if (!GetTarget(t, true)) return;
  wstring cmd = id;
  g_wb->quick->OpenInput(prompt, last, [cmd, &last, run](const wstring& v) {
    last = v;
    if (run(v)) macro::RecordCmd(cmd, v);
  });
}
}  // namespace

// ================================================================ public
bool Busy() { return g_job != nullptr; }

void RegisterCommands() {
  auto textLike = [] {
    Doc* d = g_wb->ActiveDoc();
    return d && (d->kind == DocKind::Text || d->kind == DocKind::Huge) && !d->binary;
  };
  cmds::Add(L"text.jsonFormat", L"JSON: 格式化 (选定内容或整个文档)", L"", [] { RunJson(Mode::Format); }, textLike);
  cmds::Add(L"text.jsonMinify", L"JSON: 压缩 (删除空白)", L"", [] { RunJson(Mode::Minify); }, textLike);
  cmds::Add(L"text.jsonValidate", L"JSON: 检查语法", L"", [] { RunJson(Mode::Validate); }, textLike);
  cmds::Add(L"text.uniqueLines", L"文本: 删除重复行", L"", [] { RunLines(LineOp::Unique); }, textLike);
  cmds::Add(L"text.removeEmptyLines", L"文本: 删除空行", L"", [] { RunLines(LineOp::RemoveEmpty); }, textLike);
  cmds::Add(L"text.reverseLines", L"文本: 反转行顺序", L"", [] { RunLines(LineOp::Reverse); }, textLike);
  cmds::Add(L"text.sortNatural", L"文本: 按自然顺序排列行 (file2 < file10)", L"", [] { RunLines(LineOp::Natural); }, textLike);
  cmds::Add(L"text.base64Encode", L"文本: Base64 编码", L"", [] { RunXform(L"Base64 编码", B64Encode, false); }, textLike);
  cmds::Add(L"text.base64Decode", L"文本: Base64 解码", L"", [] { RunXform(L"Base64 解码", B64Decode, true); }, textLike);
  cmds::Add(L"text.urlEncode", L"文本: URL 编码 (百分号编码)", L"", [] { RunXform(L"URL 编码", UrlEncode, false); }, textLike);
  cmds::Add(L"text.urlDecode", L"文本: URL 解码", L"", [] { RunXform(L"URL 解码", UrlDecode, true); }, textLike);
  cmds::Add(L"text.jsonEscape", L"文本: JSON 字符串转义", L"", [] { RunXform(L"JSON 字符串转义", JsonEscape, false); }, textLike);
  cmds::Add(L"text.jsonUnescape", L"文本: JSON 字符串反转义", L"", [] { RunXform(L"JSON 字符串反转义", JsonUnescape, true); }, textLike);
  cmds::Add(L"text.htmlEscape", L"文本: HTML 实体转义", L"", [] { RunXform(L"HTML 实体转义", HtmlEscape, false); }, textLike);
  cmds::Add(L"text.htmlUnescape", L"文本: HTML 实体反转义", L"", [] { RunXform(L"HTML 实体反转义", HtmlUnescape, true); }, textLike);
  cmds::Add(L"text.insertUuid", L"文本: 插入 UUID", L"", [] { RunInsert(NewUuid, L" UUID"); }, textLike);
  cmds::Add(L"text.insertDateTime", L"文本: 插入当前日期时间", L"", [] {
    string now = NowText(false);
    RunInsert([&] { return now; }, L"日期时间");
  }, textLike);
  cmds::Add(L"text.insertIsoDateTime", L"文本: 插入当前日期时间 (ISO 8601，带时区)", L"", [] {
    string now = NowText(true);
    RunInsert([&] { return now; }, L"日期时间");
  }, textLike);
  cmds::Add(L"text.insertSequence", L"文本: 插入序号 (每个光标 / 每个选定行)...", L"", [] {
    AskThen(L"text.insertSequence", L"插入序号: 起始 [步长] [位数] [x]  (如 1、0 10、001、1 1 3、0x0A、a)", s_seqArg, InsertSequence);
  }, textLike);
  cmds::Add(L"text.alignBy", L"文本: 按字符对齐选定行 (如 = : , //)...", L"", [] {
    AskThen(L"text.alignBy", L"按字符对齐: 每行第一次出现的这个字符或字符串对齐到同一列", s_alignArg, AlignBy);
  }, textLike);
  macro::RegisterArgCommand(L"text.insertSequence", InsertSequence);
  macro::RegisterArgCommand(L"text.alignBy", AlignBy);
}

HMENU BuildMenu(int first, bool readOnly, bool hasSel, std::vector<wstring>& ids) {
  struct Item {
    const wchar_t* id;
    const wchar_t* label;
    bool needSel, writes;
  };
  static const Item items[] = {
      {L"text.jsonFormat", L"JSON: 格式化", false, true},
      {L"text.jsonMinify", L"JSON: 压缩", false, true},
      {L"text.jsonValidate", L"JSON: 检查语法", false, false},
      {nullptr, nullptr, false, false},
      {L"text.base64Encode", L"Base64 编码", true, true},
      {L"text.base64Decode", L"Base64 解码", true, true},
      {L"text.urlEncode", L"URL 编码", true, true},
      {L"text.urlDecode", L"URL 解码", true, true},
      {L"text.jsonEscape", L"JSON 字符串转义", true, true},
      {L"text.jsonUnescape", L"JSON 字符串反转义", true, true},
      {nullptr, nullptr, false, false},
      {L"text.uniqueLines", L"删除重复行", false, true},
      {L"text.removeEmptyLines", L"删除空行", false, true},
      {L"text.reverseLines", L"反转行顺序", false, true},
      {L"text.sortNatural", L"按自然顺序排列行", false, true},
      {nullptr, nullptr, false, false},
      {L"text.insertUuid", L"插入 UUID", false, true},
      {L"text.insertDateTime", L"插入当前日期时间", false, true},
      {nullptr, nullptr, false, false},
      {L"text.insertSequence", L"插入序号...", false, true},
      {L"text.alignBy", L"按字符对齐...", false, true},
  };
  HMENU m = CreatePopupMenu();
  for (auto& it : items) {
    if (!it.id) {
      AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
      continue;
    }
    wstring label = it.label;
    if (Command* c = cmds::Find(it.id); c && !c->keys.empty()) label += L"\t" + c->keys;
    bool gray = (it.writes && readOnly) || (it.needSel && !hasSel);
    AppendMenuW(m, MF_STRING | (gray ? MF_GRAYED : 0), (UINT_PTR)(first + (int)ids.size()), label.c_str());
    ids.push_back(it.id);
  }
  return m;
}

void AddStatusItems(std::vector<StatusItem>& items) {
  auto j = g_job;
  if (!j || NowMs() - j->started < 200) return;
  StatusItem it;
  it.icon = ic::Sync;
  int pct = j->total ? (int)std::min<uint64_t>(99, j->progress.load() * 100 / j->total) : 0;
  it.text = Format(L"JSON %s… %d%%", Verb(j->mode), pct);
  it.tip = Format(L"正在%s %s 的 JSON (%s)\n点击取消", Verb(j->mode), j->title.c_str(), FormatSize(j->total).c_str());
  it.onClick = [] {
    if (auto k = g_job) k->userCancel = true, k->cancel = true;
  };
  items.push_back(std::move(it));
}

wstring Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  if (op == L"state") {
    wstring s = Format(L"busy=%d", g_job ? 1 : 0);
    if (auto j = g_job) s += Format(L" progress=%zu/%zu", j->progress.load(), j->total);
    return s + L" last=" + g_last + L" | " + g_msg;
  }
  if (op == L"cancel") {
    if (auto j = g_job) j->userCancel = true, j->cancel = true;
    return L"ok";
  }
  if (op == L"items") {
    std::vector<StatusItem> items;
    AddStatusItems(items);
    wstring s;
    for (auto& it : items) s += it.text + L" | " + it.tip + L"\n";
    return s.empty() ? L"none" : s;
  }
  EditorGroup* g = g_wb->ActiveGroup();
  Doc* d = g_wb->ActiveDoc();
  bool text = g && d && g->Attached() == d;
  if (op == L"menu") {  // the 转换 submenu as the editor would show it now: "id label [grayed]" per line
    std::vector<wstring> ids;
    bool ro = !text || g->sci(SCI_GETREADONLY);
    HMENU m = BuildMenu(100, ro, text && !g->sci(SCI_GETSELECTIONEMPTY), ids);
    wstring s;
    for (int i = 0; i < GetMenuItemCount(m); i++) {
      wchar_t buf[256] = {};
      GetMenuStringW(m, i, buf, 256, MF_BYPOSITION);
      UINT st = GetMenuState(m, i, MF_BYPOSITION);
      int id = (int)GetMenuItemID(m, i);
      if (st & MF_SEPARATOR) s += L"--------\n";
      else s += (id >= 100 ? ids[id - 100] : L"?") + L" " + buf + ((st & MF_GRAYED) ? L" [grayed]" : L"") + L"\n";
    }
    DestroyMenu(m);
    return s;
  }
  auto two = [&](sptr_t& a, sptr_t& b) {
    auto p = Split(rest, L' ');
    if (p.size() < 2) return false;
    a = _wtoi64(p[0].c_str()), b = _wtoi64(p[1].c_str());
    return true;
  };
  sptr_t a = 0, b = 0;
  if (op == L"select" || op == L"addsel" || op == L"rect" || op == L"sels" || op == L"view" || op == L"dump" || op == L"undo" ||
      op == L"redo" || op == L"readonly") {
    if (!text) return L"error: no text editor";
    Sci& s = g->sci;
    if (op == L"select") return two(a, b) ? (s(SCI_SETSEL, a, b), L"ok") : L"error: select <anchor> <caret>";
    if (op == L"addsel") return two(a, b) ? (s(SCI_ADDSELECTION, b, a), L"ok") : L"error: addsel <anchor> <caret>";
    if (op == L"rect") {
      if (!two(a, b)) return L"error: rect <anchor> <caret>";
      s(SCI_SETRECTANGULARSELECTIONANCHOR, a);
      s(SCI_SETRECTANGULARSELECTIONCARET, b);
      return Format(L"ok sels=%d rect=%d", (int)s(SCI_GETSELECTIONS), (int)s(SCI_SELECTIONISRECTANGLE));
    }
    if (op == L"sels") {
      wstring r = Format(L"main=%d", (int)s(SCI_GETMAINSELECTION));
      for (int i = 0; i < (int)s(SCI_GETSELECTIONS); i++)
        r += Format(L" %lld-%lld", (long long)s(SCI_GETSELECTIONNANCHOR, i), (long long)s(SCI_GETSELECTIONNCARET, i));
      return r;
    }
    if (op == L"view") {
      auto c = g->GetCursor();
      return Format(L"line=%lld col=%lld sel=%lld selLines=%lld carets=%lld len=%lld version=%llu canUndo=%d dirty=%d eol=%d ro=%d",
                    (long long)c.line, (long long)c.col, (long long)c.sel, (long long)c.selLines, (long long)c.carets,
                    (long long)s(SCI_GETLENGTH), (unsigned long long)d->version, (int)s(SCI_CANUNDO), d->dirty,
                    (int)s(SCI_GETEOLMODE), d->readOnly);
    }
    if (op == L"dump") return WriteAtomic(rest, s.All()) ? L"ok" : L"error: cannot write";
    if (op == L"readonly") {  // test only: marks the active text document read-only (1) or writable (0)
      d->readOnly = rest == L"1";
      s(SCI_SETREADONLY, d->readOnly);
      return L"ok";
    }
    if (op == L"undo") return s(SCI_UNDO), L"ok";
    if (op == L"redo") return s(SCI_REDO), L"ok";
  }
  if (op == L"seq" || op == L"align") {  // seq <arg> / align <arg>: 插入序号 / 按字符对齐 as accepted in the prompt
    g_last = L"(none)";
    g_msg.clear();
    bool ok = op == L"seq" ? InsertSequence(rest) : AlignBy(rest);
    if (ok) macro::RecordCmd(op == L"seq" ? L"text.insertSequence" : L"text.alignBy", rest);
    return (ok ? L"ok " : L"error: ") + g_last + L" | " + g_msg;
  }
  if (op.empty()) return L"error: text <name> | state | cancel | items | menu | select | addsel | rect | sels | view | dump | undo | redo | readonly 0|1 | seq <arg> | align <arg>";
  if (!cmds::Find(L"text." + op)) return L"error: unknown command text." + op;
  g_last = L"(none)";
  g_msg.clear();
  if (!cmds::Run(L"text." + op)) return L"error: command disabled text." + op;
  return L"ok " + g_last + L" | " + g_msg;
}
}  // namespace texttools
