#include "problems.h"

#include <deque>
#include <unordered_map>
#include <unordered_set>

#include "terminal.h"  // ResolveOutputPath
#include "textio.h"

namespace problems {

const wchar_t* SeverityName(Severity s) { return s == Error ? L"error" : s == Warning ? L"warning" : L"info"; }

wstring Problem::Key() const {
  return Format(L"%d|%s|%d|%d|%s|", (int)sev, Lower(file.empty() ? printed : file).c_str(), line, col, code.c_str()) + text;
}

wstring Problem::Describe() const {
  return wstring(SeverityName(sev)) + (code.empty() ? L"" : L" " + code) + L": " + text;
}

// ---------------------------------------------------------------- terminal output -> lines
void LineSplitter::Emit(std::vector<string>& out) {
  out.push_back(std::move(line_));
  line_.clear();
  cr_ = false;
}

void LineSplitter::Feed(std::string_view data, std::vector<string>& out) {
  constexpr size_t kMaxLine = 16384;  // (the parser looks at far less)
  for (char ch : data) {
    unsigned char c = (unsigned char)ch;
    switch (st_) {
      case Text:
        if (c == 0x1b) st_ = Esc;
        else if (c == '\n') Emit(out);
        else if (c == '\r') cr_ = true;
        else if (c == '\b') {
          if (!line_.empty()) {  // one whole UTF-8 character
            size_t n = line_.size();
            do n--;
            while (n > 0 && ((unsigned char)line_[n] & 0xC0) == 0x80);
            line_.resize(n);
          }
        } else if (c >= 0x20 || c == '\t') {
          if (c == 0x7f) break;
          if (cr_) {  // a line drawn over (progress output): what follows replaces it
            line_.clear();
            cr_ = false;
          }
          if (line_.size() < kMaxLine) line_ += ch;
        }
        break;
      case Esc:
        if (c == '[') {
          st_ = Csi;
          params_.clear();
        } else if (c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_') st_ = Str;  // OSC, DCS, SOS, PM, APC
        else if (c >= 0x20 && c <= 0x2f) st_ = EscInter;                                // ESC ( B ...
        else st_ = Text;
        break;
      case EscInter:
        if (c < 0x20 || c > 0x2f) st_ = Text;
        break;
      case Csi:
        if (c >= 0x40 && c <= 0x7e) {
          st_ = Text;
          int n = params_.empty() || params_[0] == '?' ? 0 : atoi(params_.c_str());
          if (c == 'C') {  // cursor forward: blanks
            if (cr_) line_.clear(), cr_ = false;
            if (line_.size() < kMaxLine) line_.append((size_t)std::clamp(n, 1, 256), ' ');
          } else if (c == 'H' || c == 'f') {  // cursor position: a repaint elsewhere starts a new line
            if (!line_.empty() && !cr_) Emit(out);
            else line_.clear(), cr_ = false;
          } else if (c == 'G' && n <= 1) cr_ = true;  // cursor to column 1
        } else if (c >= 0x20 && c <= 0x3f) {
          if (params_.size() < 32) params_ += ch;
        } else st_ = Text;
        break;
      case Str:
        if (c == 0x07) st_ = Text;
        else if (c == 0x1b) st_ = StrEsc;
        break;
      case StrEsc:
        st_ = Text;  // ESC \ (or anything else: the string is over)
        break;
    }
  }
}

void LineSplitter::Flush(std::vector<string>& out) {
  if (!line_.empty() && !cr_) Emit(out);
  line_.clear();
  cr_ = false;
  st_ = Text;
}

// ---------------------------------------------------------------- helpers
namespace {
bool Num(const wstring& w, size_t& j, int& v) {
  size_t k = j;
  long long x = 0;
  while (k < w.size() && w[k] >= L'0' && w[k] <= L'9' && k - j < 9) x = x * 10 + (w[k++] - L'0');
  if (k == j || (k < w.size() && w[k] >= L'0' && w[k] <= L'9')) return false;
  v = (int)x;
  j = k;
  return true;
}

bool Ws(wchar_t c) { return c == L' ' || c == L'\t'; }

wstring TrimW(const wstring& s) {
  size_t a = 0, b = s.size();
  while (a < b && (Ws(s[a]) || s[a] == L'\r')) a++;
  while (b > a && (Ws(s[b - 1]) || s[b - 1] == L'\r')) b--;
  return s.substr(a, b - a);
}

bool EndsWith(const wstring& s, const wchar_t* suf) {
  size_t n = wcslen(suf);
  return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

bool Letter(wchar_t c) { return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || c > 0x7f; }

// Characters a printed path may have (spaces only where the format delimits the path)
bool PathChars(const wstring& p) {
  if (p.empty() || p.size() > 400 || Ws(p[0]) || Ws(p.back())) return false;
  if (p[0] == L'[' || p[0] == L'(' || p[0] == L'-' || p[0] == L'#' || p[0] == L'@' || p[0] == L'\'') return false;
  bool letter = false;
  for (size_t i = 0; i < p.size(); i++) {
    wchar_t c = p[i];
    if (c < 0x20 || c == L'<' || c == L'>' || c == L'|' || c == L'"' || c == L'?' || c == L'*') return false;
    if (c == L':' && i != 1) return false;  // only a drive's colon
    if (Letter(c)) letter = true;
  }
  return letter;
}

// Looks like a file even when it can't be found: no spaces, and a directory or an extension.
bool Clean(const wstring& p) {
  if (p.find_first_of(L" \t") != wstring::npos) return false;
  if (p.find_first_of(L"/\\") != wstring::npos) return true;
  size_t dot = p.rfind(L'.');
  return dot != wstring::npos && dot > 0 && dot + 1 < p.size() && Letter(p[dot + 1]);
}

// A token like C2065, TS2304, E0425, no-undef (with at least one digit, or within brackets)
bool CodeToken(const wstring& t) {
  if (t.empty() || t.size() > 24) return false;
  bool digit = false;
  for (wchar_t c : t) {
    if (!(iswalnum(c) || c == L'-' || c == L'_')) return false;
    if (iswdigit(c)) digit = true;
  }
  return digit;
}

// "error: x", "fatal error C1083: x", "warning C4996: x", "error[E0425]: x", "error TS2304: x", "error : x"
bool SevPrefix(const wstring& rest, Severity& sev, wstring& code, wstring& text, bool rustOnly = false) {
  static const struct {
    const wchar_t* w;
    Severity s;
  } kw[] = {{L"fatal error", Error}, {L"error", Error},       {L"warning", Warning}, {L"note", Info},
            {L"information", Info},  {L"info", Info},        {L"remark", Info},     {L"hint", Info}};
  for (auto& k : kw) {
    if (rustOnly && k.s == Info) break;
    size_t n = wcslen(k.w);
    if (!IStarts(rest, k.w)) continue;
    size_t j = n;
    if (j < rest.size() && !(Ws(rest[j]) || rest[j] == L':' || rest[j] == L'[')) continue;
    wstring c;
    if (j < rest.size() && rest[j] == L'[') {
      size_t e = rest.find(L']', j);
      if (e == wstring::npos) continue;
      c = rest.substr(j + 1, e - j - 1);
      j = e + 1;
    } else if (!rustOnly) {
      while (j < rest.size() && Ws(rest[j])) j++;
      size_t e = j;
      while (e < rest.size() && !Ws(rest[e]) && rest[e] != L':') e++;
      if (e > j && CodeToken(rest.substr(j, e - j))) {
        c = rest.substr(j, e - j);
        j = e;
      }
    }
    while (j < rest.size() && Ws(rest[j]) && !rustOnly) j++;
    if (j >= rest.size() || rest[j] != L':') continue;
    wstring t = TrimW(rest.substr(j + 1));
    if (t.empty()) continue;
    sev = k.s;
    code = c;
    text = t;
    return true;
  }
  return false;
}

// MSBuild appends the project: "... [C:\src\app.vcxproj]"
void StripProject(wstring& t) {
  if (t.empty() || t.back() != L']') return;
  size_t b = t.rfind(L" [");
  if (b == wstring::npos) return;
  wstring in = Lower(t.substr(b + 2, t.size() - b - 3));
  if (EndsWith(in, L"proj") || EndsWith(in, L".sln") || EndsWith(in, L".targets") || EndsWith(in, L".props")) {
    t.resize(b);
    t = TrimW(t);
  }
}

// path(line[,col]): rest  (MSVC, MSBuild, C#, tsc)
bool ParenLoc(const wstring& w, size_t s0, wstring& path, int& line, int& col, size_t& restAt, int* endLine = nullptr,
              int* endCol = nullptr) {
  for (size_t p = w.find(L'(', s0 + 1); p != wstring::npos; p = w.find(L'(', p + 1)) {
    size_t j = p + 1;
    int a = 0, b = 0, x = 0, y = 0;
    if (!Num(w, j, a)) continue;
    if (j < w.size() && w[j] == L',') {
      j++;
      if (!Num(w, j, b)) continue;
      if (j < w.size() && w[j] == L',') {  // (line,col,endLine,endCol)
        j++;
        if (!Num(w, j, x) || j >= w.size() || w[j] != L',') continue;
        j++;
        if (!Num(w, j, y)) continue;
      }
    }
    if (j >= w.size() || w[j] != L')') continue;
    j++;
    while (j < w.size() && w[j] == L' ') j++;
    if (j >= w.size() || w[j] != L':') continue;
    path = w.substr(s0, p - s0);
    line = a, col = b;
    if (endLine && endCol) {  // a sensible range only
      bool ok = b > 0 && (x > a || (x == a && y > b));
      *endLine = ok ? x : 0, *endCol = ok ? y : 0;
    }
    restAt = j + 1;
    return true;
  }
  return false;
}

// path:line[:col]: rest  or  path:line:col - rest  (GCC, Clang, Go, Python tools, tsc --pretty, ESLint unix)
bool ColonLoc(const wstring& w, size_t s0, wstring& path, int& line, int& col, size_t& restAt) {
  size_t i = s0;
  if (w.size() > s0 + 2 && Letter(w[s0]) && w[s0 + 1] == L':' && (w[s0 + 2] == L'\\' || w[s0 + 2] == L'/')) i = s0 + 2;
  size_t c = w.find(L':', i);
  if (c == wstring::npos || c == s0) return false;
  size_t j = c + 1;
  if (!Num(w, j, line)) return false;
  col = 0;
  if (j + 1 < w.size() && w[j] == L':' && iswdigit(w[j + 1])) {
    j++;
    if (!Num(w, j, col)) return false;
  }
  if (j < w.size() && w[j] == L':') j++;
  else if (w.compare(j, 3, L" - ") == 0) j += 3;
  else return false;
  path = w.substr(s0, c - s0);
  restAt = j;
  return true;
}

// "path:line:col" (whole string; col optional when `colOptional`)
bool TailLoc(const wstring& t, wstring& path, int& line, int& col, bool colOptional) {
  size_t c2 = t.rfind(L':');
  if (c2 == wstring::npos || c2 == 0) return false;
  size_t j = c2 + 1;
  int b = 0;
  if (!Num(t, j, b) || j != t.size()) return false;
  size_t c1 = t.rfind(L':', c2 - 1);
  int a = 0;
  if (c1 != wstring::npos && c1 > 1) {
    j = c1 + 1;
    if (Num(t, j, a) && j == c2) {
      path = t.substr(0, c1);
      line = a, col = b;
      return true;
    }
  }
  if (!colOptional) return false;
  path = t.substr(0, c2);
  line = b, col = 0;
  return true;
}

bool IsExceptionName(const wstring& n) {
  if (n.empty() || !(Letter(n[0]) || n[0] == L'_')) return false;
  for (wchar_t c : n)
    if (!(iswalnum(c) || c == L'_' || c == L'.')) return false;
  size_t dot = n.rfind(L'.');
  wstring last = dot == wstring::npos ? n : n.substr(dot + 1);
  return EndsWith(last, L"Error") || EndsWith(last, L"Exception") || EndsWith(last, L"Warning") ||
         last == L"KeyboardInterrupt" || last == L"SystemExit" || last == L"StopIteration" || last == L"GeneratorExit" ||
         last == L"Failed" || EndsWith(last, L"Exit");
}

bool StartsWord(const wstring& s, const wchar_t* w) {
  size_t n = wcslen(w);
  return s.compare(0, n, w) == 0 && (s.size() == n || Ws(s[n]));
}
}  // namespace

// ---------------------------------------------------------------- the parser
struct Parser::Impl {
  Parser* self;
  Context ctx;
  size_t cap;
  std::unordered_map<wstring, wstring> resolved;  // printed path -> full path ("" not found)
  int indexLookups = 0;
  std::unordered_set<wstring> seen;
  std::deque<wstring> recent;  // the lines before this one
  struct Pending {
    bool on = false;
    Severity sev = Error;
    wstring code, text;
    int age = 0;
  } rust;
  struct Frame {
    wstring path;
    int line;
  };
  bool tbOn = false;
  int tbAge = 0;
  std::vector<Frame> frames;
  bool jsOn = false;
  int jsAge = 0;
  wstring jsTitle, jsMsg;
  wstring eslintFile, eslintPrinted;

  wstring Resolve(const wstring& printed) {
    auto it = resolved.find(printed);
    if (it != resolved.end()) return it->second;
    wstring out;
    bool ok = ResolveOutputPath(printed, ctx.bases, nullptr, ctx.root, out);
    // the file index (the single workspace file ending with the path) costs a walk over it: only for a few paths
    if (!ok && ctx.index && indexLookups < 64 && Clean(printed)) {
      indexLookups++;
      ok = ResolveOutputPath(printed, ctx.bases, ctx.index.get(), ctx.root, out);
    }
    wstring full = ok ? FullPath(out) : L"";
    if (resolved.size() < 20000) resolved.emplace(printed, full);
    return full;
  }

  void Push(Problem p) {
    if (p.text.size() > 600) p.text = p.text.substr(0, 600) + L"…";
    if (seen.size() < 200000 && !seen.insert(p.Key()).second) return;
    self->counts[p.sev]++;
    if (self->problems.size() < cap) self->problems.push_back(std::move(p));
    else self->dropped++;
  }

  // A problem at a printed location. `bare`: no severity was given, so only a file that exists makes it one.
  bool Add(const wstring& printed, int line, int col, Severity sev, const wstring& code, const wstring& text, bool bare,
           int endLine = 0, int endCol = 0) {
    if (!PathChars(printed) || text.empty()) return false;
    wstring file = Resolve(printed);
    if (file.empty() && (bare || !Clean(printed))) return false;
    Problem p;
    p.sev = sev;
    p.file = file;
    p.printed = printed;
    p.line = line, p.col = col;
    p.endLine = endLine, p.endCol = endCol;
    p.code = code;
    p.text = text;
    Push(std::move(p));
    return true;
  }

  // pytest: "path:12: AssertionError" follows the "E   assert 1 == 2" lines that explain it
  wstring PytestExplanation() const {
    int i = (int)recent.size() - 1, blanks = 0;
    while (i >= 0 && recent[i].empty() && blanks++ < 2) i--;
    auto eLine = [](const wstring& s) { return s.size() >= 2 && s[0] == L'E' && Ws(s[1]); };
    if (i < 0 || !eLine(recent[i])) return {};
    while (i > 0 && eLine(recent[i - 1])) i--;
    return TrimW(recent[i].substr(1));
  }

  bool Single(const wstring& w) {
    size_t s0 = 0;
    while (s0 < w.size() && Ws(w[s0])) s0++;
    {  // MSBuild's node prefix "12>"
      size_t k = s0;
      while (k < w.size() && iswdigit(w[k])) k++;
      if (k > s0 && k < w.size() && w[k] == L'>') {
        s0 = k + 1;
        while (s0 < w.size() && Ws(w[s0])) s0++;
      }
    }
    if (s0 >= w.size()) return false;
    wstring path, code, text;
    int line = 0, col = 0;
    size_t restAt = 0;
    Severity sev = Error;
    int endLine = 0, endCol = 0;
    if (ParenLoc(w, s0, path, line, col, restAt, &endLine, &endCol) &&
        SevPrefix(TrimW(w.substr(restAt)), sev, code, text)) {
      StripProject(text);
      if (Add(path, line, col, sev, code, text, false, endLine, endCol)) return true;
    }
    if (ColonLoc(w, s0, path, line, col, restAt)) {
      wstring raw = w.substr(restAt), rest = TrimW(raw);
      if (SevPrefix(rest, sev, code, text)) {
        StripProject(text);
        return Add(path, line, col, sev, code, text, false);
      }
      // no severity: "path:line: message" with one space, as compilers and linters print it (not grep's "a.c:3:int x;",
      // nor GCC's indented context lines "a.cpp:3:5:   required from here")
      if (raw.size() < 2 || raw[0] != L' ' || Ws(raw[1])) return false;
      if (rest.empty()) return false;
      sev = Error;
      text = rest;
      code.clear();
      size_t sp = rest.find(L' ');
      wstring first = rest.substr(0, sp);
      if (rest.back() == L']' && rest.rfind(L" [") != wstring::npos) {  // ESLint unix: "msg [Error/rule]"
        size_t b = rest.rfind(L" [");
        wstring in = rest.substr(b + 2, rest.size() - b - 3);
        if (IStarts(in, L"Error/") || IStarts(in, L"Warning/")) {
          sev = IStarts(in, L"Warning/") ? Warning : Error;
          code = in.substr(in.find(L'/') + 1);
          text = TrimW(rest.substr(0, b));
        }
      } else if (sp != wstring::npos && first.size() >= 3 && first.size() <= 7 && iswupper(first[0]) && CodeToken(first) &&
                 iswdigit(first.back())) {  // flake8 / pycodestyle / pylint: "E501 line too long"
        size_t d = 0;
        while (d < first.size() && iswupper(first[d])) d++;
        if (d >= 1 && d <= 3) {
          code = first;
          text = TrimW(rest.substr(sp));
          sev = wcschr(L"WCNDR", first[0]) ? Warning : Error;
        }
      } else if (!first.empty() && first.back() == L':' && EndsWith(first.substr(0, first.size() - 1), L"Warning")) {
        sev = Warning;  // Python's warnings: "DeprecationWarning: x"
      } else if (IsExceptionName(rest)) {  // pytest: "path:12: AssertionError"
        wstring e = PytestExplanation();
        if (!e.empty()) text = rest + L": " + e;
      }
      return Add(path, line, col, sev, code, text, true);
    }
    return Tool(w, s0);
  }

  // "LINK : fatal error LNK1104: x", "main.obj : error LNK2019: x", "cl : command line warning D9002 : x",
  // "collect2: error: ld returned 1 exit status", "clang: error: linker command failed"
  bool Tool(const wstring& w, size_t s0) {
    Severity sev;
    wstring code, text;
    size_t k = w.find(L" : ", s0);
    if (k != wstring::npos) {
      wstring name = w.substr(s0, k - s0), rest = w.substr(k + 3);
      if (!name.empty() && name.find_first_of(L" \t()") == wstring::npos && name.size() < 200) {
        if (IStarts(rest, L"command line ")) rest = rest.substr(13);
        if (SevPrefix(rest, sev, code, text) && !code.empty()) {
          StripProject(text);
          Problem p;
          p.sev = sev, p.printed = name, p.code = code, p.text = text;
          Push(std::move(p));
          return true;
        }
      }
    }
    static const wchar_t* kTools[] = {L"gcc", L"g++", L"cc", L"c++", L"clang", L"clang++", L"cc1", L"cc1plus",
                                      L"collect2", L"ld", L"lld", L"ld.lld", L"lld-link", L"ar"};
    size_t c = w.find(L": ", s0);
    if (c == wstring::npos) return false;
    wstring name = w.substr(s0, c - s0);
    bool tool = false;
    for (auto t : kTools) tool = tool || IEq(name, t) || EndsWith(Lower(name), (wstring(L"/") + t).c_str());
    if (!tool || !SevPrefix(w.substr(c + 2), sev, code, text) || sev == Info) return false;
    Problem p;
    p.sev = sev, p.printed = PathName(name), p.code = code, p.text = text;
    Push(std::move(p));
    return true;
  }

  // rustc / cargo: "error[E0425]: message" then " --> src/main.rs:3:5"
  bool StepRust(const wstring& w) {
    if (!rust.on) return false;
    wstring t = TrimW(w);
    if (t.compare(0, 4, L"--> ") == 0) {
      rust.on = false;
      wstring path;
      int line, col;
      if (TailLoc(TrimW(t.substr(4)), path, line, col, true)) Add(path, line, col, rust.sev, rust.code, rust.text, false);
      return true;
    }
    if (++rust.age > 3) rust.on = false;
    return false;
  }

  // Python: '  File "x.py", line 3, in f' ... then the exception line
  bool StepTraceback(const wstring& w) {
    wstring t = TrimW(w);
    if (t.compare(0, 6, L"File \"") == 0 && w.size() > t.size()) {
      size_t q = t.find(L"\", line ", 6);
      if (q != wstring::npos) {
        size_t j = q + 8;
        int line = 0;
        if (Num(t, j, line) && (j == t.size() || t[j] == L',')) {
          if (!tbOn) frames.clear();
          tbOn = true;
          tbAge = 0;
          if (frames.size() < 500) frames.push_back({t.substr(6, q - 6), line});
          return true;
        }
      }
    }
    if (!tbOn) return false;
    if (++tbAge > 200) {
      tbOn = false;
      frames.clear();
      return false;
    }
    if (w.empty() || Ws(w[0])) return !w.empty();  // the source lines and carets of the frames
    size_t colon = w.find(L':');
    wstring name = w.substr(0, colon);
    if (IsExceptionName(name) && (colon == wstring::npos || (colon + 1 < w.size() && w[colon + 1] == L' ') || colon + 1 == w.size())) {
      EmitTraceback(w);
      tbOn = false;
      frames.clear();
      return true;
    }
    if (w.compare(0, 9, L"Traceback") == 0) {
      frames.clear();
      return true;
    }
    tbOn = false;
    frames.clear();
    return false;
  }

  void EmitTraceback(const wstring& exc) {
    // the innermost frame in the project's own code; else the innermost one there is
    int pick = -1, any = -1;
    wstring pickFile;
    for (int i = (int)frames.size() - 1; i >= 0 && pick < 0; i--) {
      if (!PathChars(frames[i].path)) continue;
      wstring f = Resolve(frames[i].path);
      if (f.empty()) {
        if (any < 0) any = i;
        continue;
      }
      wstring lf = Lower(f);
      bool lib = lf.find(L"\\site-packages\\") != wstring::npos || lf.find(L"\\dist-packages\\") != wstring::npos ||
                 lf.find(L"\\lib\\python") != wstring::npos || lf.find(L"\\.venv\\") != wstring::npos;
      bool own = !ctx.root.empty() && PathUnder(f, ctx.root) && !lib;
      if (own || (ctx.root.empty() && !lib)) pick = i, pickFile = f;
      else if (any < 0) any = i;
    }
    if (pick < 0) pick = any;
    if (pick < 0) return;
    Problem p;
    p.sev = Error;
    p.printed = frames[pick].path;
    p.file = pickFile.empty() ? Resolve(frames[pick].path) : pickFile;
    p.line = frames[pick].line;
    p.text = TrimW(exc);
    Push(std::move(p));
  }

  // Jest "● suite › test" / Vitest " FAIL  file > suite > test": the message, then the first stack frame in the project
  void StepJs(const wstring& w) {
    if (!jsOn) return;
    wstring t = TrimW(w);
    if (t.compare(0, 2, L"● ") == 0 || StartsWord(t, L"FAIL")) return;  // the next one (Headers)
    if (++jsAge > 150) {
      jsOn = false;
      return;
    }
    if (t.empty()) return;
    wstring loc;
    if (t.compare(0, 3, L"at ") == 0) {
      loc = t.substr(3);
      size_t open = loc.rfind(L" (");
      if (!loc.empty() && loc.back() == L')' && open != wstring::npos) loc = loc.substr(open + 2, loc.size() - open - 3);
    } else if (t.compare(0, 2, L"❯ ") == 0) {
      loc = t.substr(2);
    }
    if (!loc.empty()) {
      wstring path;
      int line, col;
      if (!TailLoc(loc, path, line, col, false) || !PathChars(path)) return;
      wstring lp = Lower(path);
      if (lp.find(L"node_modules") != wstring::npos || IStarts(lp, L"node:") || IStarts(lp, L"internal/")) return;
      wstring f = Resolve(path);
      if (f.empty()) return;
      Problem p;
      p.sev = Error;
      p.file = f;
      p.printed = path;
      p.line = line, p.col = col;
      p.text = jsTitle + (jsMsg.empty() ? L"" : L": " + jsMsg);
      Push(std::move(p));
      jsOn = false;
      return;
    }
    if (jsMsg.empty()) jsMsg = t.size() > 300 ? t.substr(0, 300) + L"…" : t;
  }

  // ESLint's default (stylish) format: the file on a line of its own, then "  3:5  error  message  rule"
  bool StepEslint(const wstring& w) {
    if (eslintFile.empty()) return false;
    size_t j = 0;
    while (j < w.size() && Ws(w[j])) j++;
    int line = 0, col = 0;
    if (j == 0 || !Num(w, j, line) || j >= w.size() || w[j] != L':') {
      eslintFile.clear();
      return false;
    }
    j++;
    if (!Num(w, j, col) || j >= w.size() || !Ws(w[j])) {
      eslintFile.clear();
      return false;
    }
    wstring rest = TrimW(w.substr(j));
    Severity sev;
    if (StartsWord(rest, L"error")) sev = Error, rest = TrimW(rest.substr(5));
    else if (StartsWord(rest, L"warning")) sev = Warning, rest = TrimW(rest.substr(7));
    else {
      eslintFile.clear();
      return false;
    }
    wstring code;
    size_t gap = rest.rfind(L"  ");
    if (gap != wstring::npos && rest.find(L' ', gap + 2) == wstring::npos) {
      code = rest.substr(gap + 2);
      rest = TrimW(rest.substr(0, gap));
    }
    Problem p;
    p.sev = sev, p.file = eslintFile, p.printed = eslintPrinted, p.line = line, p.col = col, p.code = code, p.text = rest;
    if (!p.text.empty()) Push(std::move(p));
    return true;
  }

  int FindDef(const wstring& file, const wstring& name) {
    if (name.empty()) return 0;
    FILE* f = _wfopen(file.c_str(), L"rb");
    if (!f) return 0;
    string data;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0 && data.size() < (8 << 20)) data.append(buf, n);
    fclose(f);
    LoneCrToLf(data);  // (Python and the editor end a line at a lone \r too)
    string needle = "def " + Narrow(name) + "(";
    size_t at = data.find(needle);
    while (at != string::npos && at > 0 && data[at - 1] != ' ' && data[at - 1] != '\t' && data[at - 1] != '\n')
      at = data.find(needle, at + 1);
    if (at == string::npos) return 0;
    return 1 + (int)std::count(data.begin(), data.begin() + at, '\n');
  }

  void Headers(const wstring& w) {
    wstring t = TrimW(w);
    if (t.empty()) return;
    Severity sev;
    wstring code, text;
    if (!Ws(w[0]) && (IStarts(w, L"error") || IStarts(w, L"warning")) && SevPrefix(w, sev, code, text, true)) {
      rust = {true, sev, code, text, 0};
      return;
    }
    if (w.compare(0, 34, L"Traceback (most recent call last):") == 0) {
      tbOn = true;
      tbAge = 0;
      frames.clear();
      return;
    }
    if (t.compare(0, 2, L"● ") == 0) {
      wstring title = TrimW(t.substr(2));
      if (title.empty() || title == L"Console") return;
      jsOn = true, jsAge = 0, jsTitle = title, jsMsg.clear();
      return;
    }
    if (StartsWord(t, L"FAIL") && t.find(L" > ") != wstring::npos) {
      jsOn = true, jsAge = 0, jsTitle = TrimW(t.substr(4)), jsMsg.clear();
      return;
    }
    if (StartsWord(w, L"FAILED") || StartsWord(w, L"ERROR")) {  // pytest's short summary
      wstring rest = TrimW(w.substr(w[0] == L'F' ? 6 : 5)), id = rest, msg;
      size_t dash = rest.find(L" - ");
      if (dash != wstring::npos) id = rest.substr(0, dash), msg = TrimW(rest.substr(dash + 3));
      size_t sep = id.find(L"::");
      wstring path = id.substr(0, sep), name;
      if (sep != wstring::npos) {
        name = id.substr(id.rfind(L"::") + 2);
        size_t br = name.find(L'[');
        if (br != wstring::npos) name.resize(br);
      }
      if (!EndsWith(Lower(path), L".py") || !PathChars(path)) return;
      wstring f = Resolve(path);
      if (f.empty()) return;
      if (!msg.empty())  // the long report already showed where it failed: "path:7: AssertionError: <msg>"
        for (auto& p : self->problems)
          if (p.sev == Error && IEq(p.file, f) && EndsWith(p.text, msg.c_str())) return;
      Problem p;
      p.sev = Error, p.file = f, p.printed = path, p.line = FindDef(f, name);
      p.text = name.empty() ? (msg.empty() ? L"collection error" : msg) : (msg.empty() ? name : name + L": " + msg);
      Push(std::move(p));
      return;
    }
    // ESLint stylish: a file on its own line
    if (!Ws(w[0]) && t.size() == w.size() && Clean(t) && t.find_first_of(L"/\\") != wstring::npos && PathChars(t)) {
      wstring f = Resolve(t);
      if (!f.empty()) eslintFile = f, eslintPrinted = t;
    }
  }

  void Feed(const string& u8) {
    self->lines++;
    wstring w = Widen(u8);
    while (!w.empty() && (Ws(w.back()) || w.back() == L'\r')) w.pop_back();
    for (auto& c : w)
      if (c == L'\t') c = L' ';
    if (w.size() > 4000) w.resize(4000);
    bool done = StepTraceback(w) || StepRust(w);
    if (!done) {
      StepJs(w);
      done = StepEslint(w) || Single(w);
      if (!done) Headers(w);
    }
    recent.push_back(std::move(w));
    if (recent.size() > 40) recent.pop_front();
  }
};

Parser::Parser(Context ctx, size_t cap) : d_(std::make_unique<Impl>()) {
  d_->self = this;
  d_->ctx = std::move(ctx);
  d_->cap = cap;
}
Parser::~Parser() = default;
Parser::Parser(Parser&& o) noexcept : problems(std::move(o.problems)), dropped(o.dropped), lines(o.lines), d_(std::move(o.d_)) {
  memcpy(counts, o.counts, sizeof counts);
  if (d_) d_->self = this;
}

void Parser::Feed(const string& line) { d_->Feed(line); }

void Parser::Finish() {
  d_->rust.on = false;
  d_->jsOn = false;
  d_->tbOn = false;
  d_->frames.clear();
  d_->eslintFile.clear();
}

Parser ParseText(std::string_view text, Context ctx, size_t cap) {
  Parser p(std::move(ctx), cap);
  LineSplitter split;
  std::vector<string> lines;
  split.Feed(text, lines);
  split.Flush(lines);
  for (auto& l : lines) p.Feed(l);
  p.Finish();
  return p;
}
}  // namespace problems
