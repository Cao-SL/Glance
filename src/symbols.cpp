#include "symbols.h"

#include "files.h"
#include "gfx.h"
#include "languages.h"
#include "textio.h"

namespace sym {

// ---------------------------------------------------------------- languages
enum Fam : uint8_t {
  F_NONE, F_C, F_CS, F_JAVA, F_KOTLIN, F_JS, F_GO, F_SWIFT, F_RUST, F_DART, F_PHP, F_ZIG, F_SH, F_PS, F_PERL, F_R,
  F_PY, F_GD, F_NIM, F_RUBY, F_LUA, F_PASCAL, F_VB, F_JULIA, F_SQL, F_CMAKE, F_MAKE, F_BAT,
};

static Fam FamOf(const Lang* l) {
  if (!l || !l->id) return F_NONE;
  static const std::pair<const wchar_t*, Fam> map[] = {
      {L"cpp", F_C},          {L"c", F_C},           {L"csharp", F_CS},         {L"java", F_JAVA},
      {L"kotlin", F_KOTLIN},  {L"javascript", F_JS}, {L"typescript", F_JS},     {L"go", F_GO},
      {L"swift", F_SWIFT},    {L"rust", F_RUST},     {L"dart", F_DART},         {L"php", F_PHP},
      {L"zig", F_ZIG},        {L"shellscript", F_SH}, {L"powershell", F_PS},    {L"perl", F_PERL},
      {L"r", F_R},            {L"python", F_PY},     {L"gdscript", F_GD},       {L"nim", F_NIM},
      {L"ruby", F_RUBY},      {L"lua", F_LUA},       {L"pascal", F_PASCAL},     {L"vb", F_VB},
      {L"julia", F_JULIA},    {L"sql", F_SQL},       {L"cmake", F_CMAKE},       {L"makefile", F_MAKE},
      {L"bat", F_BAT},
  };
  for (auto& [id, f] : map)
    if (wcscmp(id, l->id) == 0) return f;
  return F_NONE;
}

static bool BraceFam(Fam f) { return f >= F_C && f <= F_R; }
static bool IndentFam(Fam f) { return f == F_PY || f == F_GD || f == F_NIM; }
static bool TypeFirst(Fam f) { return f == F_C || f == F_CS || f == F_JAVA || f == F_DART; }
static bool NoCase(Fam f) { return f == F_PS || f == F_PASCAL || f == F_VB || f == F_SQL || f == F_CMAKE || f == F_BAT; }
static bool CharQuote(Fam f) {
  return f == F_C || f == F_CS || f == F_JAVA || f == F_KOTLIN || f == F_GO || f == F_RUST || f == F_ZIG;
}
static bool HashComment(Fam f) {
  return f == F_SH || f == F_PS || f == F_PERL || f == F_R || f == F_PY || f == F_GD || f == F_NIM || f == F_RUBY ||
         f == F_JULIA || f == F_CMAKE || f == F_MAKE || f == F_PHP;
}
static bool SlashComment(Fam f) {
  return f == F_C || f == F_CS || f == F_JAVA || f == F_KOTLIN || f == F_JS || f == F_GO || f == F_SWIFT ||
         f == F_RUST || f == F_DART || f == F_PHP || f == F_ZIG || f == F_PASCAL;
}
static bool BlockComment(Fam f) { return (SlashComment(f) && f != F_ZIG && f != F_PASCAL) || f == F_SQL; }
static bool MultiLine(Fam f) {
  return f == F_RUST || f == F_SH || f == F_PS || f == F_PERL || f == F_PHP || f == F_R || f == F_RUBY ||
         f == F_JULIA || f == F_SQL || f == F_CMAKE;
}
static bool TripleQuote(Fam f) {
  return f == F_PY || f == F_GD || f == F_JULIA || f == F_KOTLIN || f == F_SWIFT || f == F_DART || f == F_NIM;
}
// Languages whose names are not semicolon-terminated: a definition header ends at the line end.
static bool NoSemi(Fam f) { return f == F_GO || f == F_KOTLIN || f == F_SWIFT || f == F_JS || f == F_R || f == F_SH || f == F_PS; }
// Languages where PascalCase identifiers are types by convention.
static bool PascalTypes(Fam f) {
  return f == F_JAVA || f == F_CS || f == F_KOTLIN || f == F_SWIFT || f == F_JS || f == F_DART || f == F_RUST ||
         f == F_PY || f == F_GD || f == F_PHP || f == F_ZIG || f == F_NIM || f == F_JULIA;
}
static bool DollarIds(Fam f) { return f == F_JS || f == F_PHP || f == F_PS || f == F_PERL || f == F_SH; }

bool Supported(const Lang* lang) { return FamOf(lang) != F_NONE; }
int Group(const Lang* lang) { return (int)FamOf(lang); }

bool IsTypeKind(Kind k) {
  return k == Kind::Class || k == Kind::Struct || k == Kind::Interface || k == Kind::Enum || k == Kind::Type ||
         k == Kind::Namespace;
}

const wchar_t* KindName(Kind k) {
  switch (k) {
    case Kind::Function: return L"函数";
    case Kind::Method: return L"方法";
    case Kind::Class: return L"类";
    case Kind::Struct: return L"结构";
    case Kind::Interface: return L"接口";
    case Kind::Enum: return L"枚举";
    case Kind::Type: return L"类型";
    case Kind::Namespace: return L"命名空间";
    case Kind::Variable: return L"变量";
    case Kind::Constant: return L"常量";
    case Kind::Macro: return L"宏";
    case Kind::Field: return L"字段";
    case Kind::Param: return L"参数";
    case Kind::Local: return L"局部变量";
  }
  return L"";
}

wchar_t KindIcon(Kind k) {
  // codicon symbol-* glyphs
  switch (k) {
    case Kind::Function:
    case Kind::Method: return ic::Method;
    case Kind::Class:
    case Kind::Type: return ic::Class;
    case Kind::Struct: return 0xEA91;     // symbol-structure
    case Kind::Interface: return 0xEB61;  // symbol-interface
    case Kind::Enum: return 0xEA95;       // symbol-enum
    case Kind::Namespace: return 0xEA8B;  // symbol-namespace
    case Kind::Constant: return 0xEB5D;   // symbol-constant
    case Kind::Macro: return ic::Key;
    case Kind::Field: return 0xEB5F;      // symbol-field
    case Kind::Param: return 0xEA92;      // symbol-parameter
    default: return ic::Variable;
  }
}

// ---------------------------------------------------------------- small helpers
static inline bool IdStart(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80; }
static inline bool IdChar(unsigned char c) { return IdStart(c) || (c >= '0' && c <= '9'); }
static inline char Low(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static bool KwEq(std::string_view a, std::string_view b, bool nocase) {
  if (a.size() != b.size()) return false;
  if (!nocase) return a == b;
  for (size_t i = 0; i < a.size(); i++)
    if (Low(a[i]) != Low(b[i])) return false;
  return true;
}

static bool AllCaps(std::string_view w) {
  bool letter = false;
  for (unsigned char c : w) {
    if (c >= 'a' && c <= 'z') return false;
    if (c >= 'A' && c <= 'Z') letter = true;
    else if (!(c == '_' || (c >= '0' && c <= '9'))) return false;
  }
  return letter && w.size() >= 2;
}

static bool HasLower(std::string_view w) {
  for (unsigned char c : w)
    if (c >= 'a' && c <= 'z') return true;
  return false;
}

static int Col16(std::string_view s, size_t from, size_t to) {
  int n = 0;
  for (size_t i = from; i < to && i < s.size(); i++) {
    unsigned char b = (unsigned char)s[i];
    if ((b & 0xC0) != 0x80) n++;
    if (b >= 0xF0) n++;
  }
  return n;
}

static bool InWords(std::string_view w, const char* list, bool nocase) {
  const char* p = list;
  while (*p) {
    const char* e = p;
    while (*e && *e != ' ') e++;
    if (KwEq(w, std::string_view(p, e - p), nocase)) return true;
    p = *e ? e + 1 : e;
  }
  return false;
}

// ---------------------------------------------------------------- tokenizer
struct Tok {
  enum T : uint8_t { Id, Punct, Str, Num };
  T t;
  bool bol;  // first token of its line
  int pos, len, line, lineStart, indent;
};

enum class PMode { NameFirst, TypeFirst, BeforeColon, Dollar };
enum FK : uint8_t { FTop, FNs, FType, FEnum, FFunc, FBlock, FInit };

static const char* const kNotType =
    "return else case goto throw new delete co_return co_await co_yield sizeof typeof alignof await yield in of and "
    "or not is as using namespace break continue do echo print package import export from default public private "
    "protected operator typedef friend template typename class struct enum union if while for switch catch try "
    "lambda";
static const char* const kNotName =
    "const volatile override final noexcept default delete this true false nullptr NULL null super base get set "
    "public private protected internal static virtual inline extern mutable constexpr return else case goto throw "
    "new sizeof typeof await yield in of and or not is as using namespace break continue do import export from "
    "operator typedef friend template typename class struct enum union if while for switch catch try abstract "
    "sealed partial readonly async var let unsigned signed long short int char bool void float double auto";
static const char* const kParamSkip =
    "self cls mut ref out in params this val var vararg const readonly public private protected internal override "
    "final inout let required byval byref optional paramarray _ crate";

class Parser {
 public:
  Parser(std::string_view s, Fam f) : s_(s), f_(f), nc_(NoCase(f)) {}
  std::vector<Symbol> Run();

 private:
  struct Frame {
    FK k = FTop;
    string name;
    int paren = 0;
    int pstack = 0;
    int indent = -1;
    int sym = -1;  // the definition whose body this frame is (its bodyEnd is set when the frame closes)
    std::vector<int> locals;
  };
  struct Pending {
    bool on = false;
    FK k = FBlock;
    string name;
    int paren = 0, sym = -1, line = 0, indent = -1;
    std::vector<int> params;
  };

  std::string_view s_;
  Fam f_;
  bool nc_;
  std::vector<Tok> toks_;
  std::vector<int> match_;
  int N_ = 0;
  std::vector<Symbol> syms_, macros_;
  std::vector<Frame> frames_;
  Pending pend_;
  int paren_ = 0;
  std::vector<int> parenStack_;
  int handled_ = -1;
  Kind goGroupKind_ = Kind::Variable;
  int goGroupParen_ = -1;
  int fnVal_ = -1, fnValParen_ = -1;  // JS: a variable / field just declared with a function value (owns its body)

  void Lex();
  void Pair();
  void RunBrace();
  void RunIndent();
  void RunFlat();

  // tokens
  std::string_view T(int i) const { return s_.substr(toks_[i].pos, toks_[i].len); }
  bool Id(int i) const { return i >= 0 && i < N_ && toks_[i].t == Tok::Id; }
  bool P(int i, char c) const {
    return i >= 0 && i < N_ && toks_[i].t == Tok::Punct && toks_[i].len == 1 && s_[toks_[i].pos] == c;
  }
  bool P2(int i, const char* op) const {
    return i >= 0 && i < N_ && toks_[i].t == Tok::Punct && toks_[i].len == 2 && s_[toks_[i].pos] == op[0] &&
           s_[toks_[i].pos + 1] == op[1];
  }
  bool Is(int i, const char* kw) const { return Id(i) && KwEq(T(i), kw, nc_); }
  bool IsAny(int i, std::initializer_list<const char*> kws) const {
    if (!Id(i)) return false;
    for (auto k : kws)
      if (KwEq(T(i), k, nc_)) return true;
    return false;
  }
  bool InList(int i, const char* list) const { return Id(i) && InWords(T(i), list, nc_); }
  bool Adjacent(int a, int b) const {
    return a >= 0 && b < N_ && a < N_ && b >= 0 && toks_[a].pos + toks_[a].len == toks_[b].pos;
  }
  int M(int i) const { return i >= 0 && i < N_ ? match_[i] : -1; }
  int MatchAngle(int i) const;
  int MatchAngleBack(int i) const;

  // frames / symbols
  bool InFunc() const {
    for (auto& f : frames_)
      if (f.k == FFunc) return true;
    return false;
  }
  FK Top() const { return frames_.back().k; }
  string Container() const {
    for (int k = (int)frames_.size() - 1; k >= 0; k--)
      if ((frames_[k].k == FType || frames_[k].k == FNs || frames_[k].k == FEnum) && !frames_[k].name.empty())
        return frames_[k].name;
    return {};
  }
  int AddSym(int ti, Kind k, bool decl, bool local, std::string_view name = {}, const string* cont = nullptr,
             bool attach = true);
  void SetPending(FK k, std::string_view name, int sym, std::vector<int> params = {}, int indent = -1);
  void DropPending(bool asDecl = false);
  void OpenBrace(int i);
  void CloseBrace(int i);
  void Punct(int i);
  void Arrow(int i);
  int StatementEnd(int i) const;
  PMode ParamMode() const;
  void ParseParams(int open, std::vector<int>& out, PMode mode);
  void ParamSeg(int a, int b, std::vector<int>& out, PMode mode);

  // rules
  std::optional<Kind> ClassKw(int i) const;
  bool FuncKw(int i) const;
  bool VarKw(int i) const;
  void RuleBrace(int i);
  void RuleIndent(int i);
  void RuleFlat(int i);
  bool ClassRule(int i);
  bool FuncKwRule(int i);
  bool VarKwRule(int i);
  bool SpecialRule(int i);
  bool EnumMember(int i);
  bool CFunction(int i);
  bool CVariable(int i);
  bool FieldRule(int i);
  bool AssignRule(int i);
  bool ForInRule(int i);
  void Typedef(int i);
  void Impl(int i);
  void Destructure(int open, bool local);
  void MoreNames(int from, Kind k, bool local);
  bool IsFunctionValue(int v) const;
  bool TypeChainBefore(int b) const;
  bool ChainHas(int b, const char* kw) const;
};

void Parser::Lex() {
  const std::string_view s = s_;
  const Fam f = f_;
  size_t n = s.size(), i = 0;
  int line = 0;
  size_t lineStart = 0;
  bool bol = true;
  int curIndent = 0;
  int tl = 0;
  size_t tls = 0;
  bool tb = true;
  toks_.reserve(n / 5 + 16);
  auto newline = [&](size_t at) {
    line++;
    lineStart = at + 1;
    bol = true;
  };
  auto skipTo = [&](size_t end) {
    if (end > n) end = n;
    for (; i < end; i++)
      if (s[i] == '\n') newline(i);
  };
  auto emit = [&](Tok::T t, size_t st) {
    if (tb) curIndent = (int)(st - tls);
    toks_.push_back({t, tb, (int)st, (int)(i - st), tl, (int)tls, curIndent});
    bol = false;
  };
  auto at = [&](size_t k) -> char { return k < n ? s[k] : 0; };
  bool multi = MultiLine(f);
  auto quoted = [&](size_t st, char q, bool backslash, bool dbl, bool span) {
    while (i < n) {
      char c = s[i];
      if (backslash && c == '\\') {
        if (i + 1 < n && s[i + 1] == '\n') newline(i + 1);
        i += 2;
        continue;
      }
      if (c == '\n') {
        if (!span) break;
        newline(i);
        i++;
        continue;
      }
      if (c == q) {
        if (dbl && i + 1 < n && s[i + 1] == q) {
          i += 2;
          continue;
        }
        i++;
        break;
      }
      i++;
    }
    if (i > n) i = n;
    emit(Tok::Str, st);
  };

  while (i < n) {
    unsigned char c = (unsigned char)s[i];
    if (c == '\n') {
      newline(i);
      i++;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
      i++;
      continue;
    }
    tl = line, tls = lineStart, tb = bol;
    size_t st = i;
    char c1 = at(i + 1);
    // ---- comments
    if (SlashComment(f) && c == '/' && c1 == '/') {
      while (i < n && s[i] != '\n') i++;
      continue;
    }
    if (BlockComment(f) && c == '/' && c1 == '*') {
      size_t e = s.find("*/", i + 2);
      skipTo(e == string::npos ? n : e + 2);
      continue;
    }
    if (c == '#' && (f == F_C || f == F_CS) && tb) {  // preprocessor directive
      size_t j = i + 1;
      while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
      size_t ws = j;
      while (j < n && IdChar(s[j])) j++;
      if (f == F_C && s.substr(ws, j - ws) == "define") {
        while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
        size_t ns = j;
        while (j < n && IdChar(s[j])) j++;
        if (j > ns) {
          Symbol m;
          m.name = string(s.substr(ns, j - ns));
          m.kind = Kind::Macro;
          m.line = line;
          m.pos = (int)ns;
          m.col16 = Col16(s, lineStart, ns);
          macros_.push_back(std::move(m));
        }
      }
      while (i < n && s[i] != '\n') {
        if (s[i] == '\\' && (at(i + 1) == '\n' || (at(i + 1) == '\r' && at(i + 2) == '\n'))) {
          i += at(i + 1) == '\r' ? 2 : 1;
          newline(i);
          i++;
          continue;
        }
        if (s[i] == '/' && at(i + 1) == '*') {
          size_t e = s.find("*/", i + 2);
          skipTo(e == string::npos ? n : e + 2);
          continue;
        }
        if (s[i] == '/' && at(i + 1) == '/') {
          while (i < n && s[i] != '\n') i++;
          break;
        }
        i++;
      }
      continue;
    }
    if (c == '#' && HashComment(f)) {
      if (f == F_NIM && c1 == '[') {
        size_t e = s.find("]#", i + 2);
        skipTo(e == string::npos ? n : e + 2);
        continue;
      }
      if (f == F_JULIA && c1 == '=') {
        size_t e = s.find("=#", i + 2);
        skipTo(e == string::npos ? n : e + 2);
        continue;
      }
      bool comment = true;
      if (f == F_SH && !(tb || (i > 0 && (s[i - 1] == ' ' || s[i - 1] == '\t' || s[i - 1] == ';')))) comment = false;
      if (f == F_PHP && c1 == '[') comment = false;
      if (comment) {
        while (i < n && s[i] != '\n') i++;
        continue;
      }
    }
    if (f == F_PS && c == '<' && c1 == '#') {
      size_t e = s.find("#>", i + 2);
      skipTo(e == string::npos ? n : e + 2);
      continue;
    }
    if ((f == F_LUA || f == F_SQL) && c == '-' && c1 == '-') {
      if (f == F_LUA && at(i + 2) == '[') {
        size_t j = i + 3;
        int eq = 0;
        while (at(j) == '=') j++, eq++;
        if (at(j) == '[') {
          string close = "]" + string(eq, '=') + "]";
          size_t e = s.find(close, j + 1);
          skipTo(e == string::npos ? n : e + close.size());
          continue;
        }
      }
      while (i < n && s[i] != '\n') i++;
      continue;
    }
    if (f == F_VB && (c == '\'' || (tb && Low(c) == 'r' && Low(c1) == 'e' && Low(at(i + 2)) == 'm' &&
                                   (at(i + 3) == ' ' || at(i + 3) == '\t' || at(i + 3) == '\r' || at(i + 3) == '\n')))) {
      while (i < n && s[i] != '\n') i++;
      continue;
    }
    if (f == F_PASCAL && c == '{') {
      size_t e = s.find('}', i + 1);
      skipTo(e == string::npos ? n : e + 1);
      continue;
    }
    if (f == F_PASCAL && c == '(' && c1 == '*') {
      size_t e = s.find("*)", i + 2);
      skipTo(e == string::npos ? n : e + 2);
      continue;
    }
    if ((f == F_RUBY || f == F_PERL) && tb && c == '=' && IdStart(c1)) {  // =begin ... =end / POD
      size_t e = s.find(f == F_RUBY ? "\n=end" : "\n=cut", i);
      if (e == string::npos) e = n;
      else {
        e = s.find('\n', e + 1);
        if (e == string::npos) e = n;
      }
      skipTo(e);
      continue;
    }
    // ---- strings
    if (c == '"') {
      if (TripleQuote(f) && c1 == '"' && at(i + 2) == '"') {
        size_t e = s.find("\"\"\"", i + 3);
        skipTo(e == string::npos ? n : e + 3);
        emit(Tok::Str, st);
        continue;
      }
      bool dbl = f == F_VB || f == F_SQL || f == F_PASCAL || f == F_BAT;
      i++;
      quoted(st, '"', !dbl, dbl, multi);
      continue;
    }
    if (c == '\'') {
      if ((f == F_PY || f == F_GD || f == F_DART) && c1 == '\'' && at(i + 2) == '\'') {
        size_t e = s.find("'''", i + 3);
        skipTo(e == string::npos ? n : e + 3);
        emit(Tok::Str, st);
        continue;
      }
      if (CharQuote(f)) {  // char literal; otherwise a Rust lifetime / label marker
        size_t j = i + 1;
        if (at(j) == '\\') {
          size_t e = s.find('\'', j + 2);
          if (e != string::npos && e - i <= 12 && s.substr(i, e - i).find('\n') == string::npos) {
            i = e + 1;
            emit(Tok::Str, st);
            continue;
          }
        } else if (j < n && s[j] != '\n') {
          size_t k = j + 1;
          while (k < n && ((unsigned char)s[k] & 0xC0) == 0x80) k++;
          if (at(k) == '\'') {
            i = k + 1;
            emit(Tok::Str, st);
            continue;
          }
        }
        i++;
        emit(Tok::Punct, st);
        continue;
      }
      bool bs = !(f == F_SQL || f == F_PASCAL || f == F_SH || f == F_PS);
      bool dbl = f == F_SQL || f == F_PASCAL || f == F_PS;
      i++;
      quoted(st, '\'', bs, dbl, multi);
      continue;
    }
    if (c == '`') {
      if (f == F_JS || f == F_GO || f == F_SH) {
        i++;
        quoted(st, '`', f != F_GO, false, true);
        continue;
      }
      size_t e = s.find('`', i + 1);  // quoted identifier (Kotlin, Swift, SQL, Nim, R)
      size_t nl = s.find('\n', i + 1);
      if (e != string::npos && (nl == string::npos || e < nl) && e > i + 1) {
        i = e + 1;
        if (tb) curIndent = (int)(st - tls);
        toks_.push_back({Tok::Id, tb, (int)st + 1, (int)(e - st - 1), tl, (int)tls, curIndent});
        bol = false;
        continue;
      }
    }
    if (f == F_CS && (c == '@' || c == '$')) {  // verbatim / interpolated strings
      size_t j = i;
      while (j < n && j < i + 3 && (s[j] == '@' || s[j] == '$')) j++;
      if (at(j) == '"') {
        bool verbatim = s.substr(i, j - i).find('@') != string::npos;
        i = j + 1;
        quoted(st, '"', !verbatim, verbatim, verbatim);
        continue;
      }
    }
    if (f == F_LUA && c == '[' && (c1 == '[' || c1 == '=')) {
      size_t j = i + 1;
      int eq = 0;
      while (at(j) == '=') j++, eq++;
      if (at(j) == '[') {
        string close = "]" + string(eq, '=') + "]";
        size_t e = s.find(close, j + 1);
        skipTo(e == string::npos ? n : e + close.size());
        emit(Tok::Str, st);
        continue;
      }
    }
    if (f == F_JS && c == '/') {  // regular expression literal
      bool regex = toks_.empty();
      if (!toks_.empty()) {
        const Tok& p = toks_.back();
        if (p.t == Tok::Punct) {
          char pc = s[p.pos];
          regex = p.len == 1 ? strchr("(,=:[!&|?{};+-*%<>~^", pc) != nullptr : true;
        } else if (p.t == Tok::Id) {
          std::string_view w = s.substr(p.pos, p.len);
          regex = InWords(w, "return typeof case do else in of new delete void throw yield await", false);
        }
      }
      if (regex && c1 != '/' && c1 != '*') {
        i++;
        bool cls = false;
        while (i < n && s[i] != '\n') {
          char d = s[i];
          if (d == '\\') {
            i += 2;
            continue;
          }
          if (d == '[') cls = true;
          else if (d == ']') cls = false;
          else if (d == '/' && !cls) {
            i++;
            break;
          }
          i++;
        }
        if (i > n) i = n;
        while (i < n && IdChar(s[i])) i++;
        emit(Tok::Str, st);
        continue;
      }
    }
    // ---- numbers
    if ((c >= '0' && c <= '9') || (c == '.' && c1 >= '0' && c1 <= '9')) {
      bool hex = c == '0' && (c1 == 'x' || c1 == 'X');
      i++;
      while (i < n) {
        char d = s[i];
        if (IdChar(d) || d == '.') {
          i++;
          continue;
        }
        if ((d == '+' || d == '-') && !hex && (s[i - 1] == 'e' || s[i - 1] == 'E')) {
          i++;
          continue;
        }
        if (d == '\'' && f == F_C && i + 1 < n && isxdigit((unsigned char)s[i + 1])) {
          i++;
          continue;
        }
        break;
      }
      emit(Tok::Num, st);
      continue;
    }
    // ---- identifiers
    bool dollarStart = c == '$' && DollarIds(f) && (IdStart(c1) || f == F_JS);
    bool atStart = c == '@' && (f == F_RUBY || f == F_PERL || f == F_CS) && (IdStart(c1) || c1 == '@');
    if (IdStart(c) || dollarStart || atStart) {
      i++;
      if (atStart && at(i) == '@') i++;
      while (i < n && (IdChar(s[i]) || (s[i] == '$' && f == F_JS))) i++;
      if (f == F_RUBY && i < n && (s[i] == '?' || s[i] == '!') && at(i + 1) != '=') i++;
      std::string_view w = s.substr(st, i - st);
      // raw strings: C++ R"x(...)x", Rust r#"..."#
      if (f == F_C && at(i) == '"' && (w == "R" || w == "LR" || w == "uR" || w == "UR" || w == "u8R")) {
        size_t j = i + 1;
        while (j < n && s[j] != '(' && j - i < 18) j++;
        string close = ")" + string(s.substr(i + 1, j - i - 1)) + "\"";
        size_t e = s.find(close, j);
        skipTo(e == string::npos ? n : e + close.size());
        emit(Tok::Str, st);
        continue;
      }
      if (f == F_RUST && (w == "r" || w == "br") && (at(i) == '"' || at(i) == '#')) {
        size_t j = i;
        int hashes = 0;
        while (at(j) == '#') j++, hashes++;
        if (at(j) == '"') {
          string close = "\"" + string(hashes, '#');
          size_t e = s.find(close, j + 1);
          skipTo(e == string::npos ? n : e + close.size());
          emit(Tok::Str, st);
          continue;
        }
      }
      emit(Tok::Id, st);
      continue;
    }
    // ---- punctuation (a few two-character operators stay together)
    if (i + 1 < n) {
      char d = c1;
      if ((c == ':' && d == ':') || (c == '-' && d == '>') || (c == '=' && d == '>') || (c == ':' && d == '=') ||
          (c == '?' && d == '.') || (c == '=' && d == '=') || (c == '!' && d == '=') || (c == '<' && d == '=') ||
          (c == '>' && d == '=') || (c == '&' && d == '&') || (c == '|' && d == '|') ||
          (c == '<' && d == '-' && f == F_R) || (c == '+' && d == '=') || (c == '-' && d == '=') ||
          (c == '*' && d == '=') || (c == '/' && d == '=')) {
        i += 2;
        emit(Tok::Punct, st);
        continue;
      }
    }
    i++;
    emit(Tok::Punct, st);
  }
}

void Parser::Pair() {
  match_.assign(N_, -1);
  std::vector<int> st;
  for (int i = 0; i < N_; i++) {
    if (toks_[i].t != Tok::Punct || toks_[i].len != 1) continue;
    char c = s_[toks_[i].pos];
    if (c == '(' || c == '[' || c == '{') st.push_back(i);
    else if (c == ')' || c == ']' || c == '}') {
      char o = c == ')' ? '(' : c == ']' ? '[' : '{';
      for (int k = (int)st.size() - 1; k >= 0 && k >= (int)st.size() - 8; k--)
        if (s_[toks_[st[k]].pos] == o) {
          match_[st[k]] = i;
          match_[i] = st[k];
          st.resize(k);
          break;
        }
    }
  }
}

int Parser::MatchAngle(int i) const {
  int d = 0;
  for (int k = i; k < N_ && k < i + 96; k++) {
    if (P(k, '<')) d++;
    else if (P(k, '>')) {
      if (--d == 0) return k;
    } else if (P(k, '(') || P(k, '[')) {
      if (match_[k] < 0) return -1;
      k = match_[k];
    } else if (P(k, ';') || P(k, '{') || P(k, '}') || P(k, ')') || P2(k, "&&") || P2(k, "||") || P(k, '='))
      return -1;
  }
  return -1;
}

int Parser::MatchAngleBack(int i) const {
  int d = 0;
  for (int k = i; k >= 0 && k > i - 96; k--) {
    if (P(k, '>')) d++;
    else if (P(k, '<')) {
      if (--d == 0) return k;
    } else if (P(k, ')') || P(k, ']')) {
      if (match_[k] < 0) return -1;
      k = match_[k];
    } else if (P(k, ';') || P(k, '{') || P(k, '}') || P(k, '(') || P2(k, "&&") || P2(k, "||") || P(k, '='))
      return -1;
  }
  return -1;
}

// ---------------------------------------------------------------- symbols & frames
int Parser::AddSym(int ti, Kind k, bool decl, bool local, std::string_view name, const string* cont, bool attach) {
  if (ti < 0 || ti >= N_) return -1;
  Symbol s;
  s.name = name.empty() ? string(T(ti)) : string(name);
  if (s.name.empty()) return -1;
  s.kind = k;
  s.decl = decl;
  s.local = local || k == Kind::Param || k == Kind::Local;
  const Tok& t = toks_[ti];
  s.line = t.line;
  s.pos = t.pos;
  s.col16 = Col16(s_, t.lineStart, t.pos);
  s.container = cont ? *cont : Container();
  syms_.push_back(std::move(s));
  int idx = (int)syms_.size() - 1;
  if (syms_[idx].local && attach && !frames_.empty()) {
    if (IndentFam(f_)) {
      for (int f = (int)frames_.size() - 1; f > 0; f--)
        if (frames_[f].k == FFunc) {
          frames_[f].locals.push_back(idx);
          break;
        }
    } else if (BraceFam(f_)) {
      frames_.back().locals.push_back(idx);
    }
  }
  return idx;
}

void Parser::SetPending(FK k, std::string_view name, int sym, std::vector<int> params, int indent) {
  DropPending();
  pend_.on = true;
  pend_.k = k;
  pend_.name = string(name);
  pend_.paren = paren_;
  pend_.sym = sym;
  pend_.params = std::move(params);
  pend_.indent = indent;
  pend_.line = handled_ >= 0 && handled_ < N_ ? toks_[handled_].line : 0;
}

void Parser::DropPending(bool asDecl) {
  if (!pend_.on) return;
  for (int p : pend_.params)
    if (p >= 0 && p < (int)syms_.size()) syms_[p].name.clear();
  if (asDecl && pend_.sym >= 0 && pend_.k == FFunc) syms_[pend_.sym].decl = true;
  pend_ = Pending{};
}

void Parser::OpenBrace(int i) {
  Frame fr;
  fr.paren = paren_;
  fr.pstack = (int)parenStack_.size();
  bool initList = pend_.on && pend_.k == FFunc && f_ == F_C && Id(i - 1) && (P(i - 2, ',') || P(i - 2, ':'));
  if (pend_.on && pend_.paren == paren_ && !initList) {
    fr.k = pend_.k;
    fr.name = pend_.name;
    fr.sym = pend_.sym;
    fr.locals = std::move(pend_.params);
    pend_ = Pending{};
  } else {
    bool literal = P(i - 1, '=') || P(i - 1, ',') || P(i - 1, '(') || P(i - 1, '[') || P(i - 1, ':') ||
                   Is(i - 1, "return");
    fr.k = literal ? FInit : FBlock;
  }
  frames_.push_back(std::move(fr));
  paren_ = 0;
}

void Parser::CloseBrace(int i) {
  if (frames_.size() <= 1) return;
  Frame& fr = frames_.back();
  for (int idx : fr.locals)
    if (idx >= 0 && idx < (int)syms_.size()) syms_[idx].scopeEnd = toks_[i].pos;
  if (fr.sym >= 0 && fr.sym < (int)syms_.size()) syms_[fr.sym].bodyEnd = toks_[i].pos + 1;
  paren_ = fr.paren;
  if ((int)parenStack_.size() > fr.pstack) parenStack_.resize(fr.pstack);
  frames_.pop_back();
  DropPending();
}

int Parser::StatementEnd(int i) const {
  for (int k = i + 1; k < N_; k++) {
    if (P(k, '(') || P(k, '[') || P(k, '{')) {
      if (match_[k] < 0) return toks_[k].pos;
      k = match_[k];
      continue;
    }
    if (P(k, ')') || P(k, ']') || P(k, '}') || P(k, ';') || P(k, ',')) return toks_[k].pos;
  }
  return -1;
}

void Parser::Arrow(int i) {
  int owner = fnVal_ >= 0 && paren_ == fnValParen_ ? fnVal_ : -1;  // const f = (...) => { ... }
  fnVal_ = -1;
  std::vector<int> params;
  int b = i - 1;
  PMode mode = f_ == F_JS ? PMode::NameFirst : PMode::TypeFirst;
  if (P(b, ')') && match_[b] >= 0) {
    int open = match_[b];
    int close = b;
    int seg = open + 1;
    for (int k = open + 1; k <= close; k++) {
      if (k < close && (P(k, '(') || P(k, '[') || P(k, '{')) && match_[k] > 0) {
        k = match_[k];
        continue;
      }
      if (k == close || P(k, ',')) {
        // untyped lambda parameters (a, b) => in C#/Java: a single identifier per segment
        if (mode == PMode::TypeFirst && k - seg == 1 && Id(seg)) {
          int si = AddSym(seg, Kind::Param, false, true, {}, nullptr, false);
          if (si >= 0) params.push_back(si);
        } else
          ParamSeg(seg, k, params, mode);
        seg = k + 1;
      }
    }
  } else if (Id(b)) {
    int si = AddSym(b, Kind::Param, false, true, {}, nullptr, false);
    if (si >= 0) params.push_back(si);
  }
  if (params.empty() && owner < 0) return;
  if (P(i + 1, '{')) {
    if (pend_.on) DropPending();
    pend_.on = true;
    pend_.k = FFunc;
    pend_.paren = paren_;
    pend_.sym = owner;
    pend_.params = std::move(params);
    pend_.line = toks_[i].line;
  } else {
    int end = StatementEnd(i);
    for (int p : params) syms_[p].scopeEnd = end;
    if (owner >= 0 && end > 0) syms_[owner].bodyEnd = end;
  }
}

void Parser::Punct(int i) {
  const Tok& t = toks_[i];
  if (t.len == 2) {
    if (P2(i, "=>") || (f_ == F_JAVA && P2(i, "->"))) {
      if (pend_.on && pend_.paren == paren_ && pend_.k == FFunc) DropPending();  // expression-bodied member
      Arrow(i);
    }
    return;
  }
  char c = s_[t.pos];
  switch (c) {
    case '(':
    case '[':
      paren_++;
      parenStack_.push_back(i);
      break;
    case ')':
    case ']':
      if (paren_ > 0) paren_--;
      if (!parenStack_.empty()) parenStack_.pop_back();
      if (goGroupParen_ >= 0 && paren_ < goGroupParen_) goGroupParen_ = -1;
      break;
    case '{': OpenBrace(i); break;
    case '}': CloseBrace(i); break;
    case ';':
      fnVal_ = -1;
      if (pend_.on && pend_.paren == paren_) DropPending(true);
      if (paren_ == 0 && f_ == F_JAVA && frames_.back().k == FEnum) frames_.back().k = FType;
      break;
    case '=':
      if (pend_.on && pend_.paren == paren_ && pend_.k == FFunc && !TypeFirst(f_)) DropPending();
      break;
  }
}

PMode Parser::ParamMode() const {
  if (TypeFirst(f_)) return PMode::TypeFirst;
  if (f_ == F_SWIFT) return PMode::BeforeColon;
  if (f_ == F_PHP || f_ == F_PS) return PMode::Dollar;
  return PMode::NameFirst;
}

void Parser::ParseParams(int open, std::vector<int>& out, PMode mode) {
  int close = M(open);
  if (close < 0) return;
  int seg = open + 1;
  for (int k = open + 1; k <= close; k++) {
    if (k < close && (P(k, '(') || P(k, '[') || P(k, '{')) && match_[k] > 0) {
      k = match_[k];
      continue;
    }
    if (k < close && P(k, '<') && mode == PMode::TypeFirst) {
      int m = MatchAngle(k);
      if (m > 0 && m < close) {
        k = m;
        continue;
      }
    }
    if (k == close || P(k, ',') || (f_ == F_PASCAL && P(k, ';'))) {
      ParamSeg(seg, k, out, mode);
      seg = k + 1;
    }
  }
}

void Parser::ParamSeg(int a, int b, std::vector<int>& out, PMode mode) {
  if (a >= b) return;
  int e = b;
  for (int k = a; k < b; k++) {
    if ((P(k, '(') || P(k, '[') || P(k, '{')) && match_[k] > 0 && match_[k] < b) {
      k = match_[k];
      continue;
    }
    if (P(k, '=') || P2(k, ":=")) {
      e = k;
      break;
    }
  }
  int name = -1;
  switch (mode) {
    case PMode::NameFirst:
      for (int k = a; k < e; k++) {
        if (P(k, ':') || P2(k, "::")) break;
        if (P(k, '{') || P(k, '[') || P(k, '(')) break;
        if (Id(k)) {
          if (InList(k, kParamSkip)) continue;
          name = k;
          break;
        }
      }
      break;
    case PMode::BeforeColon:
      for (int k = a; k < e; k++)
        if (P(k, ':')) {
          if (k - 1 >= a && Id(k - 1)) name = k - 1;
          break;
        }
      if (name < 0)
        for (int k = a; k < e; k++)
          if (Id(k) && !InList(k, kParamSkip)) {
            name = k;
            break;
          }
      break;
    case PMode::Dollar:
      for (int k = a; k < e; k++)
        if (Id(k) && T(k)[0] == '$') {
          name = k;
          break;
        }
      break;
    case PMode::TypeFirst: {
      int k = e - 1;
      while (k >= a && P(k, ']') && match_[k] >= a) k = match_[k] - 1;
      if (k > a && Id(k) && !IsAny(k, {"const", "volatile"})) {
        int pk = k - 1;
        if (Id(pk) || P(pk, '*') || P(pk, '&') || P2(pk, "&&") || P(pk, '>') || P(pk, ']') || P(pk, '?') || P(pk, '.'))
          name = k;
      }
      break;
    }
  }
  if (name >= 0 && T(name) != "_") {
    int si = AddSym(name, Kind::Param, false, true, {}, nullptr, false);
    if (si >= 0) out.push_back(si);
  }
}

// ---------------------------------------------------------------- keyword tables
std::optional<Kind> Parser::ClassKw(int i) const {
  if (!Id(i)) return std::nullopt;
  const char* list = "";
  switch (f_) {
    case F_C: list = "class struct union enum namespace"; break;
    case F_CS: list = "class struct interface enum namespace record"; break;
    case F_JAVA: list = "class interface enum record"; break;
    case F_KOTLIN: list = "class interface object typealias"; break;
    case F_JS: list = "class interface enum namespace module type"; break;
    case F_GO: list = "type"; break;
    case F_SWIFT: list = "class struct enum protocol actor typealias extension"; break;
    case F_RUST: list = "struct enum trait union type mod"; break;
    case F_DART: list = "class enum mixin typedef extension"; break;
    case F_PHP: list = "class interface trait enum namespace"; break;
    case F_PS: list = "class enum"; break;
    case F_PERL: list = "package"; break;
    case F_PY: case F_GD: list = "class"; break;
    case F_RUBY: list = "class module"; break;
    case F_VB: list = "class structure module interface enum namespace"; break;
    case F_JULIA: list = "struct module"; break;
    default: return std::nullopt;
  }
  std::string_view w = T(i);
  if (!InWords(w, list, nc_)) return std::nullopt;
  if (KwEq(w, "struct", nc_) || KwEq(w, "union", nc_) || KwEq(w, "structure", nc_)) return Kind::Struct;
  if (KwEq(w, "interface", nc_) || KwEq(w, "trait", nc_) || KwEq(w, "protocol", nc_)) return Kind::Interface;
  if (KwEq(w, "enum", nc_)) return Kind::Enum;
  if (KwEq(w, "type", nc_) || KwEq(w, "typealias", nc_) || KwEq(w, "typedef", nc_)) return Kind::Type;
  if (KwEq(w, "namespace", nc_) || KwEq(w, "module", nc_) || KwEq(w, "mod", nc_) || KwEq(w, "package", nc_))
    return Kind::Namespace;
  return Kind::Class;
}

bool Parser::FuncKw(int i) const {
  switch (f_) {
    case F_KOTLIN: return Is(i, "fun");
    case F_JS: case F_PHP: return Is(i, "function");
    case F_GO: case F_SWIFT: case F_GD: return Is(i, "func");
    case F_RUST: case F_ZIG: return Is(i, "fn");
    case F_SH: return Is(i, "function");
    case F_PS: return IsAny(i, {"function", "filter", "workflow"});
    case F_PERL: return Is(i, "sub");
    case F_PY: return Is(i, "def");
    case F_NIM: return IsAny(i, {"proc", "func", "method", "iterator", "converter", "macro", "template"});
    case F_RUBY: return Is(i, "def");
    case F_LUA: return Is(i, "function");
    case F_PASCAL: return IsAny(i, {"procedure", "function", "constructor", "destructor"});
    case F_VB: return IsAny(i, {"sub", "function", "property"});
    case F_JULIA: return IsAny(i, {"function", "macro"});
    default: return false;
  }
}

bool Parser::VarKw(int i) const {
  switch (f_) {
    case F_KOTLIN: return IsAny(i, {"val", "var"});
    case F_JS: return IsAny(i, {"var", "let", "const"});
    case F_GO: return IsAny(i, {"var", "const"});
    case F_SWIFT: return IsAny(i, {"let", "var"});
    case F_RUST: return IsAny(i, {"let", "const", "static"});
    case F_DART: return IsAny(i, {"var", "final", "const", "late"});
    case F_PHP: return Is(i, "const");
    case F_ZIG: return IsAny(i, {"const", "var"});
    case F_SH: return IsAny(i, {"local", "declare", "export", "readonly", "typeset"});
    case F_PERL: return IsAny(i, {"my", "our", "local", "state"});
    case F_GD: return IsAny(i, {"var", "const", "signal"});
    case F_NIM: return IsAny(i, {"var", "let", "const"});
    case F_LUA: return Is(i, "local");
    case F_VB: return IsAny(i, {"dim", "const"});
    case F_JULIA: return IsAny(i, {"const", "global", "local"});
    default: return false;
  }
}

// ---------------------------------------------------------------- rules (brace languages)
void Parser::RunBrace() {
  frames_.push_back(Frame{});
  for (int i = 0; i < N_; i++) {
    const Tok& t = toks_[i];
    if (t.t == Tok::Punct) {
      Punct(i);
      continue;
    }
    if (t.t != Tok::Id) continue;
    // a definition header without a body ends with its line in languages without semicolons
    if (pend_.on && t.bol && NoSemi(f_) && paren_ == pend_.paren && t.line > pend_.line) {
      bool cont = P(i - 1, ',') || P(i - 1, ':') || P2(i - 1, "->") || P2(i - 1, "=>") || P(i - 1, '=') ||
                  P(i - 1, '|') || P(i - 1, '&') || P(i - 1, '.') || P(i - 1, '(') ||
                  IsAny(i, {"extends", "implements", "where", "throws"}) ||
                  IsAny(i - 1, {"extends", "implements", "where", "throws"});
      if (!cont) DropPending();
    }
    if (i <= handled_) continue;
    RuleBrace(i);
  }
}

void Parser::RuleBrace(int i) {
  bool inFunc = InFunc();
  if (f_ == F_GO && goGroupParen_ >= 0 && paren_ == goGroupParen_ && toks_[i].bol) {
    Kind k = goGroupKind_;
    if (k == Kind::Type) k = Is(i + 1, "struct") ? Kind::Struct : Is(i + 1, "interface") ? Kind::Interface : Kind::Type;
    int si = AddSym(i, inFunc && k != Kind::Type ? Kind::Local : k, false, inFunc && k != Kind::Type);
    handled_ = i;
    if (k == Kind::Struct || k == Kind::Interface) SetPending(FType, T(i), si);
    for (int j = i; P(j + 1, ',') && Id(j + 2); j += 2) {
      AddSym(j + 2, inFunc ? Kind::Local : goGroupKind_, false, inFunc);
      handled_ = j + 2;
    }
    return;
  }
  if (ClassRule(i) || FuncKwRule(i) || VarKwRule(i) || SpecialRule(i)) return;
  FK top = Top();
  if (top == FEnum && EnumMember(i)) return;
  if ((TypeFirst(f_) || (f_ == F_JS && top == FType)) && CFunction(i)) return;
  if (TypeFirst(f_) && CVariable(i)) return;
  if (FieldRule(i) || AssignRule(i)) return;
  ForInRule(i);
}

bool Parser::ClassRule(int i) {
  auto kk = ClassKw(i);
  if (!kk) return false;
  Kind k = *kk;
  std::string_view kw = T(i);
  if (f_ == F_VB && IsAny(i - 1, {"end", "exit"})) return false;
  if (P(i - 1, '.') || P2(i - 1, "->") || P2(i - 1, "?.") || (P2(i - 1, "::") && f_ != F_C)) return false;
  if (P(i + 1, ':') || P(i + 1, '=') || P(i + 1, ',') || P(i + 1, ')') || P(i + 1, '.') || P(i + 1, ';')) {
    if (!(f_ == F_C && P(i + 1, ':') == false)) return false;
  }
  if (f_ == F_JS && KwEq(kw, "type", false) && !(Id(i + 1) && (P(i + 2, '=') || P(i + 2, '<')))) return false;
  if (f_ == F_JS && (KwEq(kw, "module", false) || KwEq(kw, "namespace", false)) &&
      !(Id(i + 1) || (i + 1 < N_ && toks_[i + 1].t == Tok::Str)))
    return false;
  if (f_ == F_KOTLIN && KwEq(kw, "class", false) && Is(i - 1, "enum")) k = Kind::Enum;
  if (f_ == F_KOTLIN && KwEq(kw, "object", false) && !Id(i + 1)) {  // companion object { ... }
    SetPending(FType, "Companion", -1);
    handled_ = i;
    return true;
  }
  int j = i + 1;
  if (k == Kind::Enum && IsAny(j, {"class", "struct"})) j++;
  for (int guard = 0; guard < 8; guard++) {  // attributes and export macros
    if (P(j, '[') && P(j + 1, '[') && M(j) > 0) {
      j = M(j) + 1;
      continue;
    }
    if (IsAny(j, {"alignas", "__declspec"}) && P(j + 1, '(') && M(j + 1) > 0) {
      j = M(j + 1) + 1;
      continue;
    }
    if (f_ == F_C && Id(j) && Id(j + 1) && AllCaps(T(j))) {
      j++;
      continue;
    }
    break;
  }
  if (f_ == F_GO && P(j, '(')) {
    goGroupKind_ = Kind::Type;
    goGroupParen_ = paren_ + 1;
    handled_ = i;
    return true;
  }
  if (!Id(j)) {
    if (P(j, '{') && BraceFam(f_)) SetPending(k == Kind::Enum ? FEnum : k == Kind::Namespace ? FNs : FType, "", -1);
    handled_ = i;
    return true;
  }
  int name = j;
  while ((P2(name + 1, "::") || (P(name + 1, '.') && k == Kind::Namespace)) && Id(name + 2)) name += 2;
  int after = name + 1;
  if (P(after, '<')) {
    int m = MatchAngle(after);
    if (m > 0) after = m + 1;
  }
  bool fwd = P(after, ';');
  if (TypeFirst(f_) && !fwd) {  // elaborated type in a declaration: struct stat st; class Foo* p;
    if (Id(after) && !IsAny(after, {"final", "sealed", "extends", "implements", "where", "permits", "abstract", "with", "on"}))
      return false;
    if (P(after, '*') || P(after, '&') || P2(after, "&&") || P(after, ')') || P(after, ',') || P(after, '>') ||
        P(after, '=') || P(after, '('))
      return false;
  }
  if (f_ == F_GO) k = Is(after, "struct") ? Kind::Struct : Is(after, "interface") ? Kind::Interface : Kind::Type;
  if ((f_ == F_SWIFT || f_ == F_DART) && KwEq(kw, "extension", false)) {  // members belong to the extended type
    SetPending(FType, T(name), -1);
    handled_ = name;
    return true;
  }
  int si = AddSym(name, k, fwd, false);
  handled_ = name;
  if (fwd && k == Kind::Namespace && f_ == F_CS && si >= 0) syms_[si].bodyEnd = (int)s_.size();  // namespace N;
  if (!fwd && BraceFam(f_)) {
    bool body = !(f_ == F_GO && k == Kind::Type) && !(k == Kind::Type && (f_ == F_RUST || f_ == F_KOTLIN || f_ == F_SWIFT));
    if (body) SetPending(k == Kind::Enum ? FEnum : k == Kind::Namespace ? FNs : FType, T(name), si);
  }
  return true;
}

bool Parser::FuncKwRule(int i) {
  if (!FuncKw(i)) return false;
  if (f_ == F_VB && IsAny(i - 1, {"end", "exit", "declare"})) return false;
  if (P(i - 1, '.') || P2(i - 1, "->") || P2(i - 1, "?.")) return false;
  if (P(i + 1, ':') || P(i + 1, '=') || P(i + 1, ',')) return false;
  int j = i + 1;
  std::vector<int> params;
  string recvType;
  if (f_ == F_GO && P(j, '(') && M(j) > 0) {  // method receiver
    int m = M(j);
    std::vector<int> ids;
    for (int k = j + 1; k < m; k++)
      if (Id(k)) ids.push_back(k);
    if (!ids.empty()) recvType = string(T(ids.size() >= 2 ? ids[1] : ids[0]));
    ParseParams(j, params, PMode::NameFirst);
    j = m + 1;
  }
  if (f_ == F_JS && P(j, '*')) j++;
  if ((f_ == F_KOTLIN || f_ == F_SWIFT) && P(j, '<')) {
    int m = MatchAngle(j);
    if (m > 0) j = m + 1;
  }
  if (!Id(j)) {  // anonymous function
    int owner = fnVal_ >= 0 && paren_ == fnValParen_ ? fnVal_ : -1;  // const f = function (...) { ... }
    fnVal_ = -1;
    if (P(j, '(') && M(j) > 0) {
      ParseParams(j, params, ParamMode());
      handled_ = M(j);
      if (BraceFam(f_)) SetPending(FFunc, "", owner, std::move(params));
    }
    return true;
  }
  int name = j;
  string container;
  while ((P(name + 1, '.') || P2(name + 1, "::") || (f_ == F_LUA && P(name + 1, ':'))) && Id(name + 2) &&
         Adjacent(name, name + 1)) {
    container = string(T(name));
    name += 2;
  }
  if (f_ == F_RUBY && container == "self") container.clear();
  int last = name;
  string nameText(T(name));
  if (f_ == F_PS) {
    while (P(last + 1, '-') && Id(last + 2) && Adjacent(last, last + 1) && Adjacent(last + 1, last + 2)) last += 2;
    nameText = string(s_.substr(toks_[name].pos, toks_[last].pos + toks_[last].len - toks_[name].pos));
  }
  Kind k = (Top() == FType || !container.empty() || !recvType.empty()) ? Kind::Method : Kind::Function;
  bool local = InFunc() && BraceFam(f_);
  string cont = !recvType.empty() ? recvType : container;
  int si = AddSym(name, k, false, local, nameText, cont.empty() ? nullptr : &cont);
  int p = last + 1;
  if (P(p, '<')) {
    int m = MatchAngle(p);
    if (m > 0) p = m + 1;
  }
  if (f_ == F_NIM && P(p, '*')) p++;
  if (P(p, '[') && M(p) > 0 && (f_ == F_NIM || f_ == F_GO)) p = M(p) + 1;
  handled_ = last;
  if (P(p, '(') && M(p) > 0) {
    ParseParams(p, params, ParamMode());
    handled_ = M(p);
  }
  if (BraceFam(f_)) SetPending(FFunc, nameText, si, std::move(params));
  return true;
}

bool Parser::IsFunctionValue(int v) const {
  if (IsAny(v, {"function", "async"})) return true;
  if (P(v, '(') && M(v) > 0) {
    int m = M(v) + 1;
    if (P(m, ':')) {
      for (int k = m; k < N_ && k < m + 30; k++)
        if (P2(k, "=>")) return true;
      return false;
    }
    return P2(m, "=>");
  }
  return Id(v) && P2(v + 1, "=>");
}

bool Parser::VarKwRule(int i) {
  if (!VarKw(i)) return false;
  if (P(i - 1, '.') || P2(i - 1, "->")) return false;
  if (P(i + 1, ':') || P(i + 1, '=') || P(i + 1, ',') || P(i + 1, ')')) return false;
  int j = i + 1;
  while (IsAny(j, {"mut", "ref", "val", "var"}) && Id(j + 1)) j++;
  if (f_ == F_LUA && Is(j, "function")) return false;  // local function: handled by the function rule
  if (f_ == F_SH)
    while (P(j, '-') && Id(j + 1)) j += 2;
  if (TypeFirst(f_) && Id(j) && Id(j + 1)) j++;  // final int x
  bool local = InFunc() || (!BraceFam(f_) && !IndentFam(f_) && toks_[i].indent > 0);
  if (f_ == F_GO && P(j, '(')) {
    goGroupKind_ = Is(i, "const") ? Kind::Constant : Kind::Variable;
    goGroupParen_ = paren_ + 1;
    handled_ = i;
    return true;
  }
  if ((P(j, '{') || P(j, '[') || P(j, '(')) && M(j) > 0) {
    Destructure(j, local);
    handled_ = M(j);
    return true;
  }
  if (f_ == F_RUST && Id(j) && (P(j + 1, '(') || P(j + 1, '{')) && M(j + 1) > 0) {  // let Some(x) = ...
    Destructure(j + 1, true);
    handled_ = M(j + 1);
    return true;
  }
  if (!Id(j)) return true;
  Kind k;
  if (local) k = Kind::Local;
  else if (Top() == FType) k = Kind::Field;
  else if (AllCaps(T(j)) || (IsAny(i, {"const", "static"}) && f_ != F_JS && f_ != F_ZIG) || (f_ == F_KOTLIN && Is(i - 1, "const")))
    k = Kind::Constant;
  else k = Kind::Variable;
  if (Is(i, "signal")) k = Kind::Function;
  int si = AddSym(j, k, false, local);
  handled_ = j;
  if (si >= 0 && P(j + 1, '=')) {
    int v = j + 2;
    if (f_ == F_ZIG) {
      while (IsAny(v, {"packed", "extern"})) v++;
      if (IsAny(v, {"struct", "union", "enum", "opaque"})) {
        bool en = Is(v, "enum");
        syms_[si].kind = en ? Kind::Enum : Kind::Struct;
        syms_[si].local = false;
        SetPending(en ? FEnum : FType, T(j), si);
        return true;
      }
    }
    if (f_ == F_JS && !local && IsFunctionValue(v)) {
      syms_[si].kind = Top() == FType ? Kind::Method : Kind::Function;
      fnVal_ = si;
      fnValParen_ = paren_;
    }
    if (f_ == F_JS && Is(v, "class")) syms_[si].kind = Kind::Class;
  }
  MoreNames(j, k, local);
  return true;
}

void Parser::Destructure(int open, bool local) {
  int close = M(open);
  for (int k = open + 1; k < close && k < N_; k++) {
    if (P(k, '(') && M(k) > 0 && !P(k - 1, '(') && Id(k - 1)) {  // call in a default value
      k = M(k);
      continue;
    }
    if (!Id(k) || P(k - 1, '.') || InList(k, kParamSkip)) continue;
    if (P(k + 1, ',') || P(k + 1, '}') || P(k + 1, ']') || P(k + 1, ')') || P(k + 1, '=')) {
      if (T(k) == "_") continue;
      AddSym(k, local ? Kind::Local : Kind::Variable, false, local);
      if (P(k + 1, '=')) {  // default value: skip to the next separator
        for (int q = k + 2; q < close; q++) {
          if ((P(q, '(') || P(q, '[') || P(q, '{')) && M(q) > 0) {
            q = M(q);
            continue;
          }
          if (P(q, ',')) {
            k = q;
            break;
          }
          if (q == close - 1) k = q;
        }
      }
    }
  }
}

void Parser::MoreNames(int from, Kind k, bool local) {
  bool afterEq = false;
  for (int q = from + 1, guard = 0; q < N_ && guard < 300; q++, guard++) {
    if (P(q, ';') || P(q, '}') || P(q, '{')) return;
    if (q > from + 1 && toks_[q].bol && !P(q - 1, ',')) return;
    if ((P(q, '(') || P(q, '[')) && M(q) > 0) {
      q = M(q);
      continue;
    }
    if (P(q, '=')) {
      if (f_ != F_JS && f_ != F_RUST && f_ != F_SWIFT && f_ != F_KOTLIN && f_ != F_DART) return;
      afterEq = true;
      continue;
    }
    if (P(q, ',') && Id(q + 1) && (P(q + 2, '=') || P(q + 2, ',') || P(q + 2, ';') || P(q + 2, ':') ||
                                   (f_ == F_GO && Id(q + 2)))) {
      AddSym(q + 1, k, false, local);
      handled_ = std::max(handled_, q + 1);
      q++;
    }
  }
  (void)afterEq;
}

bool Parser::SpecialRule(int i) {
  if (f_ == F_C && Is(i, "typedef")) {
    Typedef(i);
    return true;
  }
  if ((f_ == F_C || f_ == F_CS) && Is(i, "using") && Id(i + 1) && P(i + 2, '=')) {
    AddSym(i + 1, Kind::Type, false, InFunc());
    handled_ = i + 1;
    return true;
  }
  if (f_ == F_RUST && Is(i, "impl")) {
    Impl(i);
    return true;
  }
  if (f_ == F_RUST && Is(i, "macro_rules") && P(i + 1, '!') && Id(i + 2)) {
    AddSym(i + 2, Kind::Macro, false, false);
    handled_ = i + 2;
    return true;
  }
  if (f_ == F_SH && toks_[i].bol && P(i + 1, '(') && P(i + 2, ')')) {  // name() { ... }
    int si = AddSym(i, Kind::Function, false, false);
    handled_ = i + 2;
    SetPending(FFunc, T(i), si);
    return true;
  }
  if (f_ == F_PS && Is(i, "param") && P(i + 1, '(') && M(i + 1) > 0) {
    int close = M(i + 1);
    for (int k = i + 2; k < close; k++) {
      if (P(k, '[') && M(k) > 0) {
        k = M(k);
        continue;
      }
      if (Id(k) && T(k)[0] == '$' && (P(k + 1, ',') || P(k + 1, ')') || P(k + 1, '=')))
        AddSym(k, Kind::Param, false, true);
    }
    handled_ = close;
    return true;
  }
  if (f_ == F_GO && !P(i - 1, '.') && !P(i - 1, ',')) {  // a, b := ...
    int k = i;
    std::vector<int> names{i};
    while (P(k + 1, ',') && Id(k + 2)) {
      k += 2;
      names.push_back(k);
    }
    if (P2(k + 1, ":=")) {
      for (int nm : names)
        if (T(nm) != "_") AddSym(nm, Kind::Local, false, true);
      handled_ = k;
      return true;
    }
  }
  return false;
}

void Parser::Typedef(int i) {
  handled_ = i;
  int fnptr = -1;
  std::vector<int> names;
  for (int k = i + 1; k < N_ && k < i + 400; k++) {
    if (P(k, ';')) break;
    if (P(k, '{') && M(k) > 0) {
      k = M(k);
      continue;
    }
    if (P(k, '(') && M(k) > 0) {
      if (fnptr < 0 && names.empty()) {
        int q = k + 1;
        while (P(q, '*') || P(q, '^') || Id(q + 1)) {
          if (Id(q) && !Id(q + 1)) break;
          q++;
        }
        if (Id(q) && P(q + 1, ')')) fnptr = q;
      }
      k = M(k);
      continue;
    }
    if (P(k, '[') && M(k) > 0) {
      k = M(k);
      continue;
    }
    if (Id(k) && (P(k + 1, ',') || P(k + 1, ';') || P(k + 1, '['))) names.push_back(k);
  }
  if (fnptr >= 0) AddSym(fnptr, Kind::Type, false, InFunc());
  else
    for (int nm : names) AddSym(nm, Kind::Type, false, InFunc());
}

void Parser::Impl(int i) {
  handled_ = i;
  int j = i + 1;
  if (P(j, '<')) {
    int m = MatchAngle(j);
    if (m > 0) j = m + 1;
  }
  int name = -1, depth = 0;
  for (int k = j; k < N_ && k < j + 60; k++) {
    if (P(k, '{') || P(k, ';')) break;
    if (P(k, '<')) depth++;
    else if (P(k, '>')) depth--;
    else if (depth == 0 && Id(k)) {
      if (Is(k, "for")) {
        name = -1;
        continue;
      }
      if (Is(k, "where")) break;
      if (name < 0 || P2(k - 1, "::")) name = k;
    }
  }
  SetPending(FType, name >= 0 ? T(name) : std::string_view(), -1);
}

bool Parser::EnumMember(int i) {
  if (paren_ != 0) return false;
  bool start = P(i - 1, '{') || P(i - 1, ',') || P(i - 1, ']') || toks_[i].bol || Is(i - 1, "case");
  if (!start || P(i - 1, '.')) return false;
  bool nextLine = i + 1 < N_ && toks_[i + 1].line > toks_[i].line;
  bool end = P(i + 1, ',') || P(i + 1, '=') || P(i + 1, '}') || P(i + 1, '(') || P(i + 1, '{') || P(i + 1, ';') ||
             nextLine || i + 1 >= N_;
  if (!end || Is(i, "case")) return false;
  AddSym(i, Kind::Constant, false, false);
  handled_ = i;
  if (Is(i - 1, "case"))
    for (int k = i; P(k + 1, ',') && Id(k + 2); k += 2) {
      AddSym(k + 2, Kind::Constant, false, false);
      handled_ = k + 2;
    }
  return true;
}

bool Parser::CFunction(int i) {
  FK top = Top();
  if (paren_ != 0 || !(top == FTop || top == FNs || top == FType)) return false;
  int open = i + 1;
  if (P(open, '<')) {
    int m = MatchAngle(open);
    if (m < 0) return false;
    open = m + 1;
  }
  if (!P(open, '(') || M(open) < 0) return false;
  if (IsAny(i, {"if", "while", "for", "switch", "catch", "return", "sizeof", "alignof", "decltype", "typeof", "new",
                "delete", "throw", "foreach", "using", "lock", "fixed", "synchronized", "else", "do", "case",
                "defined", "static_assert", "assert", "super", "this", "base", "noexcept", "alignas", "__declspec",
                "__attribute__", "requires"}))
    return false;
  int b = i - 1;
  bool dtor = false;
  if (P(b, '~')) {  // ~A() / A::~A()
    dtor = true;
    b--;
  }
  string container;
  while (P2(b, "::") && Id(b - 1)) {
    container = container.empty() ? string(T(b - 1)) : string(T(b - 1)) + "::" + container;
    b -= 2;
  }
  bool ctor = top == FType && T(i) == frames_.back().name;
  bool typeBefore = false;
  if (Id(b)) typeBefore = !InList(b, kNotType) || IsAny(b, {"public", "private", "protected"});
  else if (P(b, '*') || P(b, '&') || P2(b, "&&") || P(b, '>') || P(b, ']') || P(b, '?')) typeBefore = true;
  if (Id(b) && IsAny(b, {"public", "private", "protected"}) && f_ == F_C) typeBefore = false;
  bool memberJs = false;
  if (f_ == F_JS) {
    memberJs = !Id(b) || IsAny(b, {"async", "static", "get", "set", "public", "private", "protected", "readonly",
                                   "override", "abstract", "declare"}) ||
               toks_[i].bol;
    if (P(b, '.') || P(b, '=') || P(b, '(') || P(b, ',') || P(b, ':') || P(b, '?')) memberJs = false;
    if (P(b, '#') || P(b, '*')) memberJs = true;
    if (!memberJs) return false;
  }
  bool qualifiedTop = !container.empty() && (b < 0 || P(b, ';') || P(b, '}') || P(b, '{') || toks_[b + 1].bol);
  if (!(typeBefore || ctor || memberJs || qualifiedTop || dtor)) return false;
  int close = M(open);
  int k = close + 1;
  bool def = false, decl = false, expr = false;
  for (int guard = 0; k < N_ && guard < 120; guard++) {
    if (P(k, '{')) {
      def = true;
      break;
    }
    if (P(k, ';')) {
      decl = true;
      break;
    }
    if (P2(k, "=>")) {
      def = expr = true;
      break;
    }
    if (P(k, '=')) {
      if ((toks_[k + 1].t == Tok::Num || IsAny(k + 1, {"default", "delete"})) && P(k + 2, ';')) decl = true;
      break;
    }
    if (P(k, ':')) {
      if (f_ == F_JS) {  // return type annotation
        k++;
        while (k < N_ && !P(k, '{') && !P(k, ';') && !P(k, '}') && !P2(k, "=>") && guard++ < 120) {
          if ((P(k, '(') || P(k, '[')) && M(k) > 0) k = M(k);
          k++;
        }
        continue;
      }
      if (f_ == F_C) {  // constructor initializer list
        k++;
        while (k < N_ && guard++ < 300) {
          if (Id(k) || P2(k, "::") || P(k, ',') || P(k, '.')) {
            k++;
            continue;
          }
          if (P(k, '<')) {
            int m = MatchAngle(k);
            if (m < 0) break;
            k = m + 1;
            continue;
          }
          if ((P(k, '(') || P(k, '{')) && M(k) > 0 && (Id(k - 1) || P(k - 1, '>'))) {
            k = M(k) + 1;
            continue;
          }
          break;
        }
        continue;
      }
      k++;  // C# : base(...), Dart initializers
      continue;
    }
    if ((P(k, '(') || P(k, '[')) && M(k) > 0) {
      k = M(k) + 1;
      continue;
    }
    if (P(k, '<')) {
      int m = MatchAngle(k);
      if (m < 0) break;
      k = m + 1;
      continue;
    }
    if (Id(k) || P2(k, "->") || P(k, '&') || P2(k, "&&") || P(k, '*') || P2(k, "::") || P(k, ',') || P(k, '.') ||
        P(k, '?') || P(k, '>')) {
      k++;
      continue;
    }
    break;
  }
  if (!def && !decl) return false;
  Kind kd = (top == FType || !container.empty()) ? Kind::Method : Kind::Function;
  string nameText = dtor ? "~" + string(T(i)) : string(T(i));
  int si = AddSym(i, kd, decl, false, nameText, container.empty() ? nullptr : &container);
  std::vector<int> params;
  ParseParams(open, params, f_ == F_JS ? PMode::NameFirst : PMode::TypeFirst);
  handled_ = close;
  if (def && !expr) {
    SetPending(FFunc, nameText, si, std::move(params));
    pend_.line = toks_[i].line;
  } else if (expr) {
    int end = StatementEnd(k);
    for (int p : params) syms_[p].scopeEnd = end;
  } else {
    for (int p : params) syms_[p].name.clear();
  }
  return true;
}

bool Parser::ChainHas(int b, const char* kw) const {
  for (int k = b; k >= 0 && k > b - 20; k--) {
    if (P(k, ';') || P(k, '{') || P(k, '}')) break;
    if (Is(k, kw)) return true;
  }
  return false;
}

bool Parser::TypeChainBefore(int b) const {
  int k = b;
  if (P(k, '*') || P(k, '&') || P2(k, "&&")) {  // int* p / int *p, but not a * b
    bool spaceBefore = !Adjacent(k - 1, k);
    bool spaceAfter = !Adjacent(k, k + 1);
    if (spaceBefore == spaceAfter) return false;
  }
  int ids = 0;
  for (int guard = 0; k >= 0 && guard < 48; guard++) {
    if (Id(k)) {
      if (InList(k, kNotType))  // (C#, Java: "private double r;" -- a modifier ends the type)
        return ids > 0 && f_ != F_C && IsAny(k, {"public", "private", "protected"});
      ids++;
      k--;
      continue;
    }
    if (P(k, '*') || P(k, '&') || P2(k, "&&") || P2(k, "::")) {
      k--;
      continue;
    }
    if (P(k, '.') && (f_ == F_JAVA || f_ == F_CS || f_ == F_DART)) {
      k--;
      continue;
    }
    if (P(k, '?') && (f_ == F_CS || f_ == F_DART) && Adjacent(k - 1, k)) {
      k--;
      continue;
    }
    if (P(k, '>')) {
      int m = MatchAngleBack(k);
      if (m < 0) return false;
      k = m - 1;
      continue;
    }
    if (P(k, ']') && M(k) == k - 1) {  // int[] a
      k -= 2;
      continue;
    }
    break;
  }
  if (ids == 0) return false;
  if (k < 0) return true;
  if (P(k, ';') || P(k, '{') || P(k, '}') || P(k, '(') || P(k, ',') || P(k, ':') || P(k, ']')) return true;
  return k + 1 < N_ && toks_[k + 1].bol && toks_[k + 1].line > toks_[k].line;
}

bool Parser::CVariable(int i) {
  FK top = Top();
  if (top == FEnum || top == FInit) return false;
  int nx = i + 1;
  bool okNext = P(nx, '=') || P(nx, ';') || P(nx, ',') || P(nx, '[') || P(nx, '{') || P(nx, ':') || P(nx, ')');
  if (!okNext || InList(i, kNotName)) return false;
  if (P(i - 1, '.') || P2(i - 1, "->") || P2(i - 1, "::")) return false;
  if (!TypeChainBefore(i - 1)) return false;
  bool inParens = paren_ > 0;
  bool inFunc = InFunc();
  if (inParens) {
    int op = parenStack_.empty() ? -1 : parenStack_.back();
    if (op < 0 || !(IsAny(op - 1, {"for", "foreach", "catch", "using", "fixed", "if", "while", "switch"}) || P(op - 1, ']')))
      return false;
    if (!P(nx, ')') && !P(nx, '=') && !P(nx, ':') && !P(nx, ';') && !P(nx, ',')) return false;
  } else if (P(nx, ')')) {
    return false;
  }
  if (P(nx, ':') && !inParens && top != FType) return false;
  if (P(nx, '{') && !inFunc && top != FType) return false;
  Kind k = inFunc ? Kind::Local : top == FType ? Kind::Field : (AllCaps(T(i)) ? Kind::Constant : Kind::Variable);
  AddSym(i, k, !inFunc && ChainHas(i - 1, "extern"), inFunc);
  handled_ = i;
  if (!inParens) {  // further declarators: int a = 1, b, *c;
    for (int q = i + 1, guard = 0; q < N_ && guard < 400; q++, guard++) {
      if (P(q, ';') || P(q, '}') || (P(q, '{') && !P(q - 1, '='))) break;
      if ((P(q, '(') || P(q, '[') || P(q, '{')) && M(q) > 0) {
        q = M(q);
        continue;
      }
      if (P(q, ',')) {
        int nm = q + 1;
        while (P(nm, '*') || P(nm, '&')) nm++;
        if (Id(nm) && (P(nm + 1, '=') || P(nm + 1, ';') || P(nm + 1, ',') || P(nm + 1, '['))) {
          AddSym(nm, k, false, inFunc);
          handled_ = nm;
          q = nm;
        } else
          break;
      }
    }
  }
  return true;
}

bool Parser::FieldRule(int i) {
  FK top = Top();
  if (top != FType || paren_ != 0) return false;
  if (f_ == F_GO) {
    if (!toks_[i].bol) return false;
    if (P(i + 1, '(')) {
      AddSym(i, Kind::Method, true, false);
      handled_ = i;
      return true;
    }
    if (Id(i + 1) || P(i + 1, '*') || P(i + 1, '[') || P(i + 1, ',')) {
      AddSym(i, Kind::Field, false, false);
      handled_ = i;
      for (int k = i; P(k + 1, ',') && Id(k + 2); k += 2) {
        AddSym(k + 2, Kind::Field, false, false);
        handled_ = k + 2;
      }
      return true;
    }
    return false;
  }
  if (f_ == F_PHP) {
    if (T(i)[0] == '$' && (P(i + 1, ';') || P(i + 1, '=') || P(i + 1, ','))) {
      AddSym(i, Kind::Field, false, false);
      handled_ = i;
      return true;
    }
    return false;
  }
  if (f_ != F_RUST && f_ != F_JS) return false;
  bool start = toks_[i].bol || P(i - 1, '{') || P(i - 1, ',') || P(i - 1, ';') || P(i - 1, '#') ||
               IsAny(i - 1, {"pub", "public", "private", "protected", "readonly", "static", "declare", "override",
                             "abstract", "crate"}) ||
               (f_ == F_RUST && P(i - 1, ')'));
  if (!start) return false;
  bool colon = P(i + 1, ':') || ((P(i + 1, '?') || P(i + 1, '!')) && P(i + 2, ':'));
  bool jsInit = f_ == F_JS && (P(i + 1, '=') || P(i + 1, ';'));
  if (!colon && !jsInit) return false;
  Kind k = Kind::Field;
  if (f_ == F_JS && P(i + 1, '=') && IsFunctionValue(i + 2)) k = Kind::Method;
  int si = AddSym(i, k, false, false);
  if (k == Kind::Method && si >= 0) {
    fnVal_ = si;
    fnValParen_ = paren_;
  }
  handled_ = i;
  return true;
}

bool Parser::AssignRule(int i) {
  if (!(f_ == F_SH || f_ == F_PS || f_ == F_PERL || f_ == F_R || f_ == F_PHP || f_ == F_RUBY || f_ == F_LUA || f_ == F_JULIA))
    return false;
  if (!toks_[i].bol || paren_ != 0) return false;
  bool inFn = InFunc() || (!BraceFam(f_) && toks_[i].indent > 0);
  if (f_ == F_JULIA && P(i + 1, '(') && M(i + 1) > 0 && P(M(i + 1) + 1, '=')) {  // f(x) = ...
    int si = AddSym(i, Kind::Function, false, false);
    (void)si;
    std::vector<int> params;
    ParseParams(i + 1, params, PMode::NameFirst);
    for (int p : params) syms_[p].scopeEnd = StatementEnd(M(i + 1));
    handled_ = M(i + 1);
    return true;
  }
  int k = i;
  string container;
  while (P(k + 1, '.') && Id(k + 2) && Adjacent(k, k + 1)) {
    container = string(T(k));
    k += 2;
  }
  bool eq = (P(k + 1, '=') && !P(k + 2, '=')) || (f_ == F_R && P2(k + 1, "<-"));
  if (!eq) return false;
  if (f_ == F_SH && !Adjacent(k, k + 1)) return false;  // `x = 1` runs a command in sh
  int v = k + 2;
  bool fn = IsAny(v, {"function", "func"});
  Kind kd;
  if (fn) kd = container.empty() ? Kind::Function : Kind::Method;
  else if (!container.empty()) {
    if (!(container == "self" || container == "this" || container == "$this")) return false;
    kd = Kind::Field;
    container = Container();
    inFn = false;
  } else
    kd = inFn ? Kind::Local : AllCaps(T(k)) ? Kind::Constant : Kind::Variable;
  int si = AddSym(k, kd, false, inFn && !fn, {}, container.empty() ? nullptr : &container);
  handled_ = k;
  if (fn) {
    int p = v + 1;
    std::vector<int> params;
    if (P(p, '(') && M(p) > 0) {
      ParseParams(p, params, ParamMode());
      handled_ = M(p);
    }
    if (BraceFam(f_)) SetPending(FFunc, T(k), si, std::move(params));
  }
  return true;
}

bool Parser::ForInRule(int i) {
  bool isFor = Is(i, "for") || (f_ == F_PS && Is(i, "foreach"));
  if (!isFor) return false;
  if (!(f_ == F_RUST || f_ == F_SWIFT || f_ == F_KOTLIN || f_ == F_JULIA || f_ == F_LUA || f_ == F_RUBY || f_ == F_R ||
        f_ == F_SH || f_ == F_PS || f_ == F_NIM || f_ == F_PY || f_ == F_GD))
    return false;
  std::vector<int> names;
  for (int k = i + 1; k < N_ && k < i + 16; k++) {
    if (Is(k, "in") || (f_ == F_LUA && P(k, '=') && names.size() == 1)) {
      for (int nm : names) AddSym(nm, Kind::Local, false, true);
      handled_ = k;
      return true;
    }
    if (Id(k) && !InList(k, kParamSkip) && T(k) != "each") names.push_back(k);
    else if (!(P(k, '(') || P(k, ')') || P(k, ',') || P(k, '&') || P(k, '[') || P(k, ']') || Id(k))) break;
  }
  return false;
}

// ---------------------------------------------------------------- indentation languages (Python, GDScript, Nim)
void Parser::RunIndent() {
  Frame top;
  top.indent = -1;
  frames_.push_back(top);
  for (int i = 0; i < N_; i++) {
    const Tok& t = toks_[i];
    if (t.bol && paren_ == 0) {
      while (frames_.size() > 1 && t.indent <= frames_.back().indent) {
        for (int idx : frames_.back().locals) syms_[idx].scopeEnd = t.lineStart;
        if (int si = frames_.back().sym; si >= 0 && i > 0) syms_[si].bodyEnd = toks_[i - 1].pos + toks_[i - 1].len;
        frames_.pop_back();
      }
      if (pend_.on && t.line > pend_.line) DropPending();
    }
    if (t.t == Tok::Punct) {
      if (t.len != 1) continue;
      char c = s_[t.pos];
      if (c == '(' || c == '[' || c == '{') paren_++;
      else if (c == ')' || c == ']' || c == '}') {
        if (paren_ > 0) paren_--;
      } else if (paren_ == 0 && pend_.on && ((c == ':' && f_ != F_NIM) || (c == '=' && f_ == F_NIM))) {
        Frame fr;
        fr.k = pend_.k;
        fr.name = pend_.name;
        fr.indent = pend_.indent;
        fr.sym = pend_.sym;
        fr.locals = std::move(pend_.params);
        pend_ = Pending{};
        frames_.push_back(std::move(fr));
      }
      continue;
    }
    if (t.t != Tok::Id || i <= handled_) continue;
    RuleIndent(i);
  }
}

void Parser::RuleIndent(int i) {
  FK top = Top();
  bool inFunc = InFunc();
  const Tok& t = toks_[i];
  if (P(i - 1, '.')) return;
  auto pending = [&](FK k, int nameTok, int si, std::vector<int> params) {
    SetPending(k, T(nameTok), si, std::move(params), t.indent);
    pend_.line = t.line;
  };
  if ((f_ == F_PY || f_ == F_GD) && Is(i, "class") && Id(i + 1)) {
    int si = AddSym(i + 1, Kind::Class, false, false);
    handled_ = i + 1;
    pending(FType, i + 1, si, {});
    return;
  }
  if (f_ == F_GD && Is(i, "class_name") && Id(i + 1)) {
    AddSym(i + 1, Kind::Class, false, false);
    handled_ = i + 1;
    return;
  }
  if (FuncKw(i) && Id(i + 1)) {
    int name = i + 1;
    int p = name + 1;
    if (f_ == F_NIM) {
      if (P(p, '*')) p++;
      if (P(p, '[') && M(p) > 0) p = M(p) + 1;
    }
    Kind k = top == FType ? Kind::Method : Kind::Function;
    int si = AddSym(name, k, false, inFunc);
    std::vector<int> params;
    handled_ = name;
    if (P(p, '(') && M(p) > 0) {
      ParseParams(p, params, PMode::NameFirst);
      handled_ = M(p);
    }
    pending(FFunc, name, si, std::move(params));
    return;
  }
  if (VarKw(i) && Id(i + 1)) {
    Kind k = inFunc ? Kind::Local : top == FType ? Kind::Field
                                  : (Is(i, "const") || AllCaps(T(i + 1))) ? Kind::Constant : Kind::Variable;
    if (Is(i, "signal")) k = Kind::Function;
    AddSym(i + 1, k, false, inFunc);
    handled_ = i + 1;
    return;
  }
  if (f_ == F_GD && Is(i, "enum")) {
    int j = i + 1;
    if (Id(j)) {
      AddSym(j, Kind::Enum, false, false);
      j++;
    }
    if (P(j, '{') && M(j) > 0) {
      for (int k = j + 1; k < M(j); k++)
        if (Id(k) && (P(k + 1, ',') || P(k + 1, '}') || P(k + 1, '='))) AddSym(k, Kind::Constant, false, false);
      handled_ = M(j);
    }
    return;
  }
  if (f_ == F_NIM && t.bol) {  // type section: Name* = object / enum / ref object / tuple / distinct / concept
    int k = i + 1;
    if (P(k, '*')) k++;
    if (P(k, '[') && M(k) > 0) k = M(k) + 1;
    if (P(k, '=')) {
      int v = k + 1;
      while (IsAny(v, {"ref", "ptr"})) v++;
      if (IsAny(v, {"object", "enum", "tuple", "distinct", "concept"})) {
        AddSym(i, Is(v, "enum") ? Kind::Enum : Kind::Class, false, false);
        handled_ = i;
        return;
      }
    }
  }
  if (ForInRule(i)) return;
  if (f_ == F_PY && Is(i, "as") && Id(i + 1)) {  // with ... as x / except E as e
    AddSym(i + 1, inFunc ? Kind::Local : Kind::Variable, false, inFunc);
    handled_ = i + 1;
    return;
  }
  if ((f_ == F_PY || f_ == F_GD) && Is(i, "self") && P(i + 1, '.') && Id(i + 2) && P(i + 3, '=')) {  // self.x = ...
    for (int k = (int)frames_.size() - 1; k > 0; k--)
      if (frames_[k].k == FType) {
        AddSym(i + 2, Kind::Field, false, false, {}, &frames_[k].name);
        break;
      }
    handled_ = i + 2;
    return;
  }
  if (t.bol && paren_ == 0 && f_ != F_NIM &&
      !IsAny(i, {"else", "try", "finally", "elif", "except", "return", "pass", "break", "continue", "global",
                 "nonlocal", "del", "assert", "raise", "import", "from", "print", "match", "case", "lambda"})) {
    std::vector<int> names{i};
    int k = i;
    while (P(k + 1, ',') && Id(k + 2)) {
      k += 2;
      names.push_back(k);
    }
    bool assign = P(k + 1, '=') || (P(k + 1, ':') && names.size() == 1);
    if (assign) {
      for (int nm : names) {
        Kind kd = inFunc ? Kind::Local : top == FType ? Kind::Field : AllCaps(T(nm)) ? Kind::Constant : Kind::Variable;
        AddSym(nm, kd, false, inFunc);
      }
      handled_ = k;
    }
  }
}

// ---------------------------------------------------------------- flat languages (Ruby, Lua, Pascal, VB, Julia, SQL, CMake)
void Parser::RunFlat() {
  frames_.push_back(Frame{});
  for (int i = 0; i < N_; i++) {
    const Tok& t = toks_[i];
    if (t.t == Tok::Punct) {
      if (t.len == 1) {
        char c = s_[t.pos];
        if (c == '(' || c == '[') paren_++;
        else if ((c == ')' || c == ']') && paren_ > 0) paren_--;
      }
      continue;
    }
    if (t.t != Tok::Id || i <= handled_) continue;
    RuleFlat(i);
  }
}

void Parser::RuleFlat(int i) {
  if (ClassRule(i) || FuncKwRule(i) || VarKwRule(i)) return;
  if (f_ == F_PASCAL) {
    if (P(i + 1, '=') && IsAny(i + 2, {"class", "record", "interface", "object", "packed"})) {
      AddSym(i, Kind::Class, false, false);
      handled_ = i;
      return;
    }
    if (P(i + 1, '=') && P(i + 2, '(') && M(i + 2) > 0) {
      AddSym(i, Kind::Enum, false, false);
      for (int k = i + 3; k < M(i + 2); k++)
        if (Id(k)) AddSym(k, Kind::Constant, false, false);
      handled_ = M(i + 2);
      return;
    }
    if (toks_[i].bol && (P(i + 1, ':') || P(i + 1, ',')) && !IsAny(i, {"begin", "end", "else"})) {
      bool local = toks_[i].indent > 2;
      int k = i;
      AddSym(k, local ? Kind::Local : Kind::Variable, false, local);
      while (P(k + 1, ',') && Id(k + 2)) {
        k += 2;
        AddSym(k, local ? Kind::Local : Kind::Variable, false, local);
      }
      handled_ = k;
      return;
    }
  }
  if (f_ == F_SQL && IsAny(i, {"create", "alter"})) {
    int k = i + 1;
    Kind kd = Kind::Class;
    bool found = false;
    for (int g = 0; g < 8 && Id(k); g++, k++) {
      if (IsAny(k, {"table", "view"})) kd = Kind::Class, found = true;
      else if (IsAny(k, {"function", "procedure", "proc", "trigger"})) kd = Kind::Function, found = true;
      else if (IsAny(k, {"type", "domain"})) kd = Kind::Type, found = true;
      else if (IsAny(k, {"index", "sequence"})) kd = Kind::Variable, found = true;
      else if (IsAny(k, {"schema", "database"})) kd = Kind::Namespace, found = true;
      if (found) {
        k++;
        break;
      }
    }
    if (!found) return;
    if (Is(k, "if")) {
      while (IsAny(k, {"if", "not", "exists"})) k++;
    }
    int name = -1;
    for (int g = 0; g < 8 && k < N_; g++, k++) {
      if (P(k, '[') || P(k, ']') || P(k, '.')) continue;
      if (Id(k)) name = k;
      if (!P(k + 1, '.') && !P(k + 1, ']')) break;
    }
    if (name >= 0) {
      AddSym(name, kd, false, false);
      handled_ = name;
    }
    return;
  }
  if (f_ == F_CMAKE && P(i + 1, '(') && Id(i + 2)) {
    if (IsAny(i, {"function", "macro"})) AddSym(i + 2, Kind::Function, false, false);
    else if (IsAny(i, {"set", "option"})) AddSym(i + 2, Kind::Variable, false, false);
    else if (IsAny(i, {"add_executable", "add_library", "add_custom_target"})) AddSym(i + 2, Kind::Class, false, false);
    else return;
    handled_ = i + 2;
    return;
  }
  if (AssignRule(i)) return;
  ForInRule(i);
}

std::vector<Symbol> Parser::Run() {
  Lex();
  N_ = (int)toks_.size();
  Pair();
  if (IndentFam(f_)) RunIndent();
  else if (BraceFam(f_)) RunBrace();
  else RunFlat();
  for (auto& fr : frames_)  // bodies still open at the end of the text
    if (fr.sym >= 0 && fr.sym < (int)syms_.size() && syms_[fr.sym].bodyEnd < 0) syms_[fr.sym].bodyEnd = (int)s_.size();
  for (auto& m : macros_) syms_.push_back(std::move(m));
  std::erase_if(syms_, [](const Symbol& s) { return s.name.empty(); });
  std::stable_sort(syms_.begin(), syms_.end(), [](const Symbol& a, const Symbol& b) { return a.pos < b.pos; });
  // repeated assignments of the same global: keep the first
  std::unordered_set<string> seen;
  std::erase_if(syms_, [&](const Symbol& s) {
    if (s.local || !(s.kind == Kind::Variable || s.kind == Kind::Field || s.kind == Kind::Constant)) return false;
    string key = s.container + '\x01' + s.name + (char)('0' + (int)s.kind);
    return !seen.insert(key).second;
  });
  return std::move(syms_);
}

// Makefiles and batch files: line based.
static void LineSymbols(std::string_view s, Fam f, std::vector<Symbol>& out) {
  size_t i = 0;
  int line = 0;
  while (i <= s.size()) {
    size_t e = s.find('\n', i);
    if (e == string::npos) e = s.size();
    std::string_view L = s.substr(i, e - i);
    if (!L.empty() && L.back() == '\r') L.remove_suffix(1);
    auto add = [&](size_t start, size_t len, Kind k) {
      Symbol sy;
      sy.name = string(L.substr(start, len));
      sy.kind = k;
      sy.line = line;
      sy.pos = (int)(i + start);
      sy.col16 = Col16(s, i, i + start);
      out.push_back(std::move(sy));
    };
    if (f == F_MAKE) {
      if (!L.empty() && L[0] != '\t' && L[0] != '#' && L[0] != ' ') {
        size_t k = 0;
        while (k < L.size() && (IdChar(L[k]) || L[k] == '.' || L[k] == '-' || L[k] == '/')) k++;
        size_t j = k;
        while (j < L.size() && (L[j] == ' ' || L[j] == '\t')) j++;
        if (k > 0 && j < L.size()) {
          bool assign = L[j] == '=' ||
                        (j + 1 < L.size() && (L[j] == ':' || L[j] == '?' || L[j] == '+' || L[j] == '!') && L[j + 1] == '=');
          bool rule = L[j] == ':' && !assign;
          if (assign || rule) add(0, k, assign ? Kind::Variable : Kind::Function);
        }
      }
    } else {
      size_t k = 0;
      while (k < L.size() && (L[k] == ' ' || L[k] == '\t' || L[k] == '@')) k++;
      if (k + 1 < L.size() && L[k] == ':' && L[k + 1] != ':') {
        size_t j = k + 1;
        while (j < L.size() && L[j] != ' ' && L[j] != '\t') j++;
        if (j > k + 1) add(k + 1, j - k - 1, Kind::Function);
      } else if (L.size() > k + 4 && Low(L[k]) == 's' && Low(L[k + 1]) == 'e' && Low(L[k + 2]) == 't' && L[k + 3] == ' ') {
        size_t j = k + 4;
        while (j < L.size() && (L[j] == ' ' || L[j] == '"')) j++;
        if (j + 1 < L.size() && L[j] == '/') j += 3;  // set /a, set /p
        while (j < L.size() && (L[j] == ' ' || L[j] == '"')) j++;
        size_t ne = L.find('=', j);
        if (ne != string::npos && ne > j && L.substr(j, ne - j).find(' ') == string::npos) add(j, ne - j, Kind::Variable);
      }
    }
    if (e == s.size()) break;
    i = e + 1;
    line++;
  }
}

std::vector<Symbol> Extract(const Lang* lang, std::string_view text) {
  Fam f = FamOf(lang);
  std::vector<Symbol> out;
  if (f == F_NONE) return out;
  if (f == F_MAKE || f == F_BAT) {
    LineSymbols(text, f, out);
    return out;
  }
  Parser p(text, f);
  return p.Run();
}

// ---------------------------------------------------------------- document symbols
void DocSymbols::Build(const Lang* lang, std::string_view text) {
  syms = Extract(lang, text);
  byName.clear();
  for (int i = 0; i < (int)syms.size(); i++) byName[syms[i].name].push_back(i);
}

const Symbol* DocSymbols::VisibleLocal(const string& name, int pos) const {
  auto it = byName.find(name);
  if (it == byName.end()) return nullptr;
  const Symbol* best = nullptr;
  for (int idx : it->second) {
    const Symbol& s = syms[idx];
    if (!s.local || s.pos > pos) continue;
    if (s.scopeEnd >= 0 && pos >= s.scopeEnd) continue;
    if (!best || s.pos > best->pos) best = &s;
  }
  return best;
}

const Symbol* DocSymbols::At(int pos) const {
  auto it = std::lower_bound(syms.begin(), syms.end(), pos, [](const Symbol& s, int p) { return s.pos < p; });
  return it != syms.end() && it->pos == pos ? &*it : nullptr;
}

// ---------------------------------------------------------------- workspace index
struct FileSyms {
  wstring path;
  uint64_t mtime = 0;
  int group = 0;
  std::vector<Symbol> syms;
};
struct Index {
  std::vector<std::shared_ptr<const FileSyms>> files;
  std::unordered_map<string, std::vector<std::pair<uint32_t, uint32_t>>> byName;
  size_t count = 0;
};

static std::mutex g_mu;
static std::shared_ptr<const Index> g_index = std::make_shared<Index>();
static bool g_busy = false, g_again = false;
static wstring g_root;
std::function<void()> onReady;

static std::shared_ptr<const Index> Snap() {
  std::lock_guard<std::mutex> l(g_mu);
  return g_index;
}

static std::shared_ptr<Index> BuildIndex(const wstring& root, const std::shared_ptr<const Index>& old) {
  auto idx = std::make_shared<Index>();
  if (root.empty()) return idx;
  auto list = fileindex::Get();
  if (!list) return idx;
  std::unordered_map<wstring, std::shared_ptr<const FileSyms>> prev;
  for (auto& f : old->files) prev[Lower(f->path)] = f;
  size_t files = 0;
  for (auto& rel : *list) {
    if (files >= 20000) break;
    wstring path = PathJoin(root, rel);
    const Lang* l = LangForPath(path);
    if (!Supported(l)) continue;
    files++;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) continue;
    uint64_t mt = ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
    uint64_t sz = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    auto it = prev.find(Lower(path));
    if (it != prev.end() && it->second->mtime == mt) {
      idx->files.push_back(it->second);
      continue;
    }
    if (sz > (1u << 20)) continue;
    string data;
    if (!ReadAll(path, data) || LooksBinary(data.data(), data.size())) continue;
    size_t bom = 0;
    Enc e = DetectBom(data.data(), data.size(), &bom);
    if (e == Enc::UTF16LE || e == Enc::UTF16BE) data = ToUtf8(data.data(), data.size(), DetectFormat(data.data(), data.size(), false));
    else if (bom) data.erase(0, bom);
    auto fs = std::make_shared<FileSyms>();
    fs->path = path;
    fs->mtime = mt;
    fs->group = Group(l);
    for (auto& s : Extract(l, data))
      if (!s.local) fs->syms.push_back(std::move(s));
    fs->syms.shrink_to_fit();
    idx->files.push_back(std::move(fs));
  }
  for (uint32_t fi = 0; fi < idx->files.size(); fi++) {
    auto& syms = idx->files[fi]->syms;
    for (uint32_t si = 0; si < syms.size(); si++) idx->byName[syms[si].name].emplace_back(fi, si);
    idx->count += syms.size();
  }
  return idx;
}

static void Worker() {
  for (;;) {
    wstring root;
    std::shared_ptr<const Index> old;
    {
      std::lock_guard<std::mutex> l(g_mu);
      root = g_root;
      old = g_index;
      g_again = false;
    }
    std::shared_ptr<Index> idx;
    try {
      idx = BuildIndex(root, old);
    } catch (...) {
      idx = std::make_shared<Index>();
    }
    bool again;
    {
      std::lock_guard<std::mutex> l(g_mu);
      if (root == g_root) g_index = idx;
      again = g_again;
      if (!again) g_busy = false;
    }
    RunOnUI([] {
      if (onReady) onReady();
    });
    if (!again) return;
  }
}

void Rebuild(const wstring& root) {
  {
    std::lock_guard<std::mutex> l(g_mu);
    if (!IEq(root, g_root)) g_index = std::make_shared<Index>();
    g_root = root;
    if (g_busy) {
      g_again = true;
      return;
    }
    g_busy = true;
  }
  std::thread(Worker).detach();
}

bool Building() {
  std::lock_guard<std::mutex> l(g_mu);
  return g_busy;
}

size_t SymbolCount() { return Snap()->count; }

std::vector<Location> Lookup(const string& name, int group) {
  std::vector<Location> out;
  auto idx = Snap();
  auto it = idx->byName.find(name);
  if (it == idx->byName.end()) return out;
  for (auto [fi, si] : it->second) {
    auto& f = idx->files[fi];
    if (group >= 0 && f->group != group) continue;
    out.push_back({f->path, f->syms[si]});
  }
  return out;
}

std::optional<Kind> KnownKind(const string& name, int group) {
  auto idx = Snap();
  auto it = idx->byName.find(name);
  if (it == idx->byName.end()) return std::nullopt;
  int bestRank = -1;
  Kind best = Kind::Variable;
  for (auto [fi, si] : it->second) {
    auto& f = idx->files[fi];
    if (group >= 0 && f->group != group) continue;
    Kind k = f->syms[si].kind;
    int r = IsTypeKind(k) ? 4 : (k == Kind::Function || k == Kind::Method) ? 3 : (k == Kind::Macro || k == Kind::Constant) ? 2 : 1;
    if (r > bestRank) bestRank = r, best = k;
  }
  if (bestRank < 0) return std::nullopt;
  return best;
}

void ForEach(const std::function<bool(const wstring& path, const Symbol& s)>& fn) {
  auto idx = Snap();
  for (auto& f : idx->files)
    for (auto& s : f->syms)
      if (!fn(f->path, s)) return;
}

// ---------------------------------------------------------------- go to definition
std::vector<Location> FindDefinitions(const Lang* lang, const wstring& docPath, const DocSymbols& doc,
                                      const string& word, int pos, bool member) {
  std::vector<Location> out;
  if (word.empty()) return out;
  if (!member)
    if (const Symbol* l = doc.VisibleLocal(word, pos)) {
      out.push_back({L"", *l});
      return out;
    }
  std::vector<Location> cand;
  if (auto it = doc.byName.find(word); it != doc.byName.end())
    for (int idx : it->second)
      if (!doc.syms[idx].local) cand.push_back({L"", doc.syms[idx]});
  for (auto& l : Lookup(word, Group(lang)))
    if (docPath.empty() || !IEq(l.path, docPath)) cand.push_back(std::move(l));
  if (cand.empty()) return out;
  auto isMember = [](Kind k) { return k == Kind::Method || k == Kind::Field || k == Kind::Constant; };
  if (member && std::any_of(cand.begin(), cand.end(), [&](auto& c) { return isMember(c.s.kind); }))
    std::erase_if(cand, [&](auto& c) { return !isMember(c.s.kind) && c.s.kind != Kind::Function; });
  auto score = [&](const Location& l) {
    int sc = 0;
    if (!l.s.decl) sc += 100;
    if (l.path.empty()) sc += 20;
    if (member && isMember(l.s.kind)) sc += 10;
    if (!member && l.s.kind == Kind::Field) sc -= 5;
    return sc;
  };
  std::stable_sort(cand.begin(), cand.end(), [&](auto& a, auto& b) { return score(a) > score(b); });
  // on a definition already: offer the other places (definition <-> declaration)
  auto self = [&](const Location& l) { return l.path.empty() && l.s.pos == pos; };
  if (std::any_of(cand.begin(), cand.end(), self)) {
    if (cand.size() == 1) return cand;
    std::erase_if(cand, self);
    if (cand.size() > 50) cand.resize(50);
    return cand;
  }
  bool anyDef = std::any_of(cand.begin(), cand.end(), [](auto& c) { return !c.s.decl; });
  for (auto& c : cand)
    if (!anyDef || !c.s.decl) out.push_back(std::move(c));
  if (out.size() > 50) out.resize(50);
  return out;
}

// ---------------------------------------------------------------- semantic coloring
static Sem SemOf(Kind k) {
  switch (k) {
    case Kind::Function: case Kind::Method: return Sem::Function;
    case Kind::Variable: case Kind::Param: case Kind::Local: return Sem::Variable;
    case Kind::Field: return Sem::Property;
    case Kind::Constant: case Kind::Macro: return Sem::Constant;
    default: return Sem::Type;
  }
}

// text[q] == '<': a short generic argument list on this line followed by `(` (call) or an identifier (type).
static size_t SkipGeneric(std::string_view text, size_t q) {
  int d = 0;
  for (size_t r = q; r < text.size() && r < q + 120; r++) {
    char c = text[r];
    if (c == '<') d++;
    else if (c == '>') {
      if (--d == 0) return r + 1;
    } else if (!(IdChar(c) || c == ' ' || c == ',' || c == ':' || c == '*' || c == '&' || c == '[' || c == ']' ||
                 c == '.' || c == '?'))
      return string::npos;
  }
  return string::npos;
}

void Semantic(const Lang* lang, std::string_view text, const unsigned char* styles, const bool* plain, int base, int from,
              const DocSymbols& doc, std::vector<SemSpan>& out) {
  Fam f = FamOf(lang);
  if (f == F_NONE) return;
  int g = (int)f;
  bool nc = NoCase(f);
  size_t n = text.size();
  size_t i = std::min<size_t>((size_t)std::max(0, from), n);
  while (i > 0 && i < n && IdChar(text[i - 1]) && IdChar(text[i])) i++;
  const char* typeIntro =
      "class struct enum interface trait union namespace typedef extends implements impl new record object mod "
      "module protocol typename concept typealias instanceof throws actor extension mixin";
  const char* fnIntro = "def fn func function fun sub proc procedure method macro";
  bool asIntro = f == F_JS || f == F_RUST || f == F_CS || f == F_KOTLIN || f == F_SWIFT;
  std::unordered_map<string, Sem> cache;
  while (i < n) {
    unsigned char c = (unsigned char)text[i];
    bool dollar = c == '$' && DollarIds(f);
    if (!(IdStart(c) || dollar) || (i > 0 && (IdChar(text[i - 1]) || text[i - 1] == '$')) || !plain[styles[i]]) {
      i++;
      continue;
    }
    size_t e = i + 1;
    while (e < n && (IdChar(text[e]) || (text[e] == '$' && f == F_JS))) e++;
    bool allPlain = true;
    for (size_t k = i; k < e; k++)
      if (!plain[styles[k]]) {
        allPlain = false;
        break;
      }
    if (!allPlain || (e < n && (text[e] == '\'' || text[e] == '"') && f == F_PY)) {
      i = e;
      continue;
    }
    std::string_view w = text.substr(i, e - i);
    size_t p = i;
    while (p > 0 && (text[p - 1] == ' ' || text[p - 1] == '\t')) p--;
    char prev = p > 0 ? text[p - 1] : 0;
    char prev2 = p > 1 ? text[p - 2] : 0;
    std::string_view prevWord;
    if (p > 0 && p != i && IdChar(prev)) {
      size_t q = p;
      while (q > 0 && IdChar(text[q - 1])) q--;
      prevWord = text.substr(q, p - q);
    }
    size_t q = e;
    while (q < n && (text[q] == ' ' || text[q] == '\t')) q++;
    char next = q < n ? text[q] : 0;
    char next2 = q + 1 < n ? text[q + 1] : 0;
    string word(w);
    int dpos = base + (int)i;
    Sem sem = Sem::None;
    bool member = prev == '.' || (prev == '>' && prev2 == '-');
    if (const Symbol* s = doc.At(dpos); s && s->name == word) sem = SemOf(s->kind);
    else if (!prevWord.empty() && (InWords(prevWord, typeIntro, nc) || (asIntro && prevWord == "as") ||
                                   ((f == F_CS || f == F_KOTLIN || f == F_DART) && prevWord == "is") ||
                                   ((f == F_JS || f == F_GO || f == F_RUST || f == F_NIM) && prevWord == "type")))
      sem = Sem::Type;
    else if (!prevWord.empty() && InWords(prevWord, fnIntro, nc)) sem = Sem::Function;
    else if (next == '(') sem = Sem::Function;
    else if (f == F_RUST && next == '!' && (next2 == '(' || next2 == '[' || next2 == '{')) sem = Sem::Function;
    else if (next == '<' && f != F_PY && f != F_SH && f != F_RUBY && f != F_LUA) {
      size_t r = SkipGeneric(text, q);
      if (r != string::npos) {
        while (r < n && text[r] == ' ') r++;
        if (r < n && text[r] == '(') sem = Sem::Function;
        else if (r < n && (IdStart(text[r]) || text[r] == '*' || text[r] == '&' || text[r] == ':')) sem = Sem::Type;
      }
    }
    if (sem == Sem::None) {
      if (next == ':' && next2 == ':' && f != F_PY && f != F_PASCAL) sem = Sem::Type;
      else if (member) sem = AllCaps(w) ? Sem::Constant : Sem::Property;
      else if (doc.VisibleLocal(word, dpos)) sem = Sem::Variable;
      else {
        auto cit = cache.find(word);
        if (cit != cache.end()) sem = cit->second;
        else {
          Sem found = Sem::None;
          if (auto it = doc.byName.find(word); it != doc.byName.end()) {
            int bestRank = -1;
            for (int idx : it->second) {
              const Symbol& s = doc.syms[idx];
              if (s.local) continue;
              int r = IsTypeKind(s.kind) ? 4 : (s.kind == Kind::Function || s.kind == Kind::Method) ? 3
                                             : (s.kind == Kind::Macro || s.kind == Kind::Constant) ? 2 : 1;
              if (r > bestRank) bestRank = r, found = SemOf(s.kind);
            }
          }
          if (found == Sem::None && AllCaps(w)) found = Sem::Constant;
          if (found == Sem::None)
            if (auto k = KnownKind(word, g); k && *k != Kind::Variable && *k != Kind::Field) found = SemOf(*k);
          if (found == Sem::None && PascalTypes(f) && w[0] >= 'A' && w[0] <= 'Z' && HasLower(w)) found = Sem::Type;
          cache[word] = found;
          sem = found;
        }
        if (sem == Sem::None && TypeFirst(f)) {  // Type name / Type* name / Type& name
          if (q > e && q < n && IdStart(text[q]) && plain[styles[q]]) sem = Sem::Type;
          else if ((next == '*' || next == '&') && q == e) {
            size_t r = q;
            while (r < n && (text[r] == '*' || text[r] == '&')) r++;
            if (r < n && text[r] == ' ') {
              while (r < n && text[r] == ' ') r++;
              if (r < n && IdStart(text[r]) && plain[styles[r]]) sem = Sem::Type;
            }
          }
        }
      }
    }
    if (sem != Sem::None) out.push_back({dpos, (int)(e - i), sem});
    i = e;
  }
}

}  // namespace sym
