// See signature.h.
#include "signature.h"

#include "core/workspace.h"

namespace lang::signature {
namespace {
using sv = std::string_view;

bool IdStart(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || (unsigned char)c >= 0x80; }
bool IdChar(char c) { return IdStart(c) || (c >= '0' && c <= '9'); }
bool Space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
bool OneOf(char c, const char* set) { return c && strchr(set, c); }

sv Trimmed(sv s) {
  while (!s.empty() && Space(s.front())) s.remove_prefix(1);
  while (!s.empty() && Space(s.back())) s.remove_suffix(1);
  return s;
}

bool Among(sv word, std::initializer_list<sv> list) { return std::find(list.begin(), list.end(), word) != list.end(); }

// ---------------------------------------------------------------- the scanner
struct StrKind {
  char q = '"';
  int n = 1;           // quotes at each end
  int hashes = 0;      // Rust r#"..."#
  int hole = 0;        // 0 none, 1 "${", 2 "{"
  int braces = 1;      // C# $$"""...""": how many open a hole
  bool escapes = true;
  bool lines = false;  // may go over line ends
  bool twice = false;  // "" stands for a quote (C# @"...")
};

struct Frame {
  char ch = 0;         // ( [ {, or $ for the hole of a string
  uint32_t open = 0;   // its position
  uint32_t arg = 0;    // where the current argument starts
  int commas = 0;
  bool block = false;  // {: statements, not the members of a value
  StrKind str;         // $: the string to go on with
};

class Scanner {
 public:
  Scanner(Fam fam, sv text, size_t end) : f_(fam), t_(text.substr(0, end)) {}

  std::vector<Frame> stack;
  bool quoted = false;     // the end is in a string or comment
  bool left = false;       // the bracket it was started in was closed
  int marks = 0;           // PlaceIn: how many frames were there at the start

  void Run(size_t i) {
    const size_t n = t_.size();
    while (i < n && !left) {
      const char c = t_[i];
      if (Space(c)) {
        i++;
        continue;
      }
      if (IdStart(c)) {
        const size_t s = i;
        while (i < n && IdChar(t_[i])) i++;
        word_ = t_.substr(s, i - s);
        if (f_ == Fam::Python && word_ == "lambda") lambda_ = (int)stack.size() + 1;
        last_ = 'a';
        continue;
      }
      if (c >= '0' && c <= '9') {
        while (i < n && (IdChar(t_[i]) || (t_[i] == '\'' && f_ == Fam::Cpp) || (t_[i] == '.' && i + 1 < n && t_[i + 1] >= '0' && t_[i + 1] <= '9'))) i++;
        last_ = '0', word_ = {};
        continue;
      }
      if (const size_t e = Comment(i)) {
        if (e > n) quoted = true;
        i = e;
        continue;
      }
      StrKind k;
      if (const size_t e = Quote(i, k)) {
        i = String(e, k);
        last_ = '"', word_ = {};
        continue;
      }
      i = Sign(i);
    }
    if (i > n) quoted = true;
  }

 private:
  Fam f_;
  sv t_;
  char last_ = 0;   // the last sign of code: a for a word, 0 for a number
  char before_ = 0; // the one in front of it
  sv word_;
  int lambda_ = 0, pipe_ = 0;  // Python's lambda x, y: / Rust's |x, y|: the depth its parameters are at, plus one

  char At(size_t i) const { return i < t_.size() ? t_[i] : 0; }

  size_t Comment(size_t i) {
    const size_t n = t_.size();
    if (f_ == Fam::Python) {
      if (t_[i] != '#') return 0;
      const size_t e = t_.find('\n', i);
      return e == sv::npos ? n + 1 : e;
    }
    if (t_[i] != '/') return 0;
    if (At(i + 1) == '/') {
      const size_t e = t_.find('\n', i);
      return e == sv::npos ? n + 1 : e;
    }
    if (At(i + 1) != '*') return 0;
    int depth = 0;
    for (size_t p = i; p + 1 < n; p++) {
      if (t_[p] == '/' && t_[p + 1] == '*') depth = f_ == Fam::Rust ? depth + 1 : 1, p++;
      else if (t_[p] == '*' && t_[p + 1] == '/' && (p > i + 1)) {
        p++;
        if (--depth <= 0) return p + 1;
      }
    }
    return n + 1;
  }

  // A string or character literal at i: where its text starts, else 0.
  size_t Quote(size_t i, StrKind& k) {
    const char c = t_[i];
    auto three = [&](size_t p, char q) { return At(p) == q && At(p + 1) == q && At(p + 2) == q; };
    const bool glued = last_ == 'a' && i && IdChar(t_[i - 1]);  // the word in front is its prefix
    switch (f_) {
      case Fam::Cpp:
        if (c == '"' && glued && !word_.empty() && word_.back() == 'R') {
          const size_t p = t_.find('(', i);
          if (p == sv::npos || p - i > 18) return i + 1;
          const string close = ")" + string(t_.substr(i + 1, p - i - 1)) + "\"";
          const size_t e = t_.find(close, p);
          k.q = 0, k.n = (int)(e == sv::npos ? t_.size() + 1 : e + close.size());  // (all of it is known)
          return p + 1;
        }
        if (c == '"' || c == '\'') return k.q = c, i + 1;
        return 0;
      case Fam::CSharp: {
        if (c == '\'') return k.q = c, i + 1;
        size_t p = i;
        int dollars = 0;
        bool at = false;
        while (At(p) == '$' || At(p) == '@') (At(p) == '$' ? (void)dollars++ : (void)(at = true)), p++;
        if (At(p) != '"') return 0;
        int q = 0;
        while (At(p + q) == '"') q++;
        k.hole = dollars ? 2 : 0, k.braces = std::max(1, dollars);
        if (q >= 3) return k.n = q, k.escapes = false, k.lines = true, p + q;
        k.braces = 1;
        if (at) k.escapes = false, k.lines = k.twice = true;
        return p + 1;
      }
      case Fam::Ts:
        if (c == '`') return k.q = c, k.lines = true, k.hole = 1, i + 1;
        if (c == '"' || c == '\'') return k.q = c, i + 1;
        if (c == '/' && (!last_ || OneOf(last_, "(,=:[!&|?{};+-*%~^<>") || (last_ == 'a' && Among(word_, {"return", "typeof", "case", "in", "of"})))) {
          bool set = false;  // a regular expression
          for (size_t p = i + 1; p < t_.size() && t_[p] != '\n'; p++) {
            if (t_[p] == '\\') p++;
            else if (t_[p] == '[') set = true;
            else if (t_[p] == ']') set = false;
            else if (t_[p] == '/' && !set) return k.q = 0, k.n = (int)p + 1, p;
          }
        }
        return 0;
      case Fam::Python: {
        if (c != '"' && c != '\'') return 0;
        k.q = c;
        if (glued && word_.size() <= 2) {
          for (char w : word_) {
            if (w == 'f' || w == 'F') k.hole = 2;
          }
        }
        if (three(i, c)) return k.n = 3, k.lines = true, i + 3;
        return i + 1;
      }
      case Fam::Go:
        if (c == '`') return k.q = c, k.lines = true, k.escapes = false, i + 1;
        if (c == '"' || c == '\'') return k.q = c, i + 1;
        return 0;
      case Fam::Java:
        if (c == '"' && three(i, '"')) return k.n = 3, k.lines = true, i + 3;
        if (c == '"' || c == '\'') return k.q = c, i + 1;
        return 0;
      case Fam::Rust:
        if ((c == '"' || c == '#') && glued && Among(word_, {"r", "br", "cr"})) {
          size_t p = i;
          while (At(p) == '#') p++, k.hashes++;
          if (At(p) == '"') return k.escapes = false, k.lines = true, p + 1;
          k.hashes = 0;
          return 0;
        }
        if (c == '"') return k.lines = true, i + 1;
        if (c == '\'') {
          size_t p = i + 2;  // a character, or a lifetime
          while ((At(p) & 0xC0) == 0x80) p++;
          return At(i + 1) == '\\' || At(p) == '\'' ? (k.q = c, i + 1) : 0;
        }
        return 0;
    }
    return 0;
  }

  // From inside a string to behind it (or behind the end of the text, when it does not end); stops at a hole.
  size_t String(size_t i, const StrKind& k) {
    const size_t n = t_.size();
    if (!k.q) return (size_t)k.n;
    while (i < n) {
      const char c = t_[i];
      if (c == '\\' && k.escapes) {
        i += 2;
        continue;
      }
      if (c == '\n' && !k.lines) return i;
      if (c == k.q) {
        if (k.twice && At(i + 1) == c) {
          i += 2;
          continue;
        }
        int q = 0;
        while (q < k.n && At(i + q) == c) q++;
        if (q == k.n) {
          int h = 0;
          while (h < k.hashes && At(i + q + h) == '#') h++;
          if (h == k.hashes) return i + q + h;
        }
        i++;
        continue;
      }
      if (k.hole == 1 && c == '$' && At(i + 1) == '{') return Hole(i + 1, k);
      if (k.hole == 2 && c == '{') {
        int b = 0;
        while (At(i + b) == '{') b++;
        if (k.n >= 3 && f_ == Fam::CSharp) {
          if (b >= k.braces) return Hole(i + b - 1, k);
        } else if (b & 1) {
          return Hole(i + b - 1, k);
        }
        i += b;
        continue;
      }
      i++;
    }
    return n + 1;
  }
  size_t Hole(size_t i, const StrKind& k) {
    Frame f;
    f.ch = '$', f.open = (uint32_t)i, f.arg = (uint32_t)i + 1, f.str = k;
    stack.push_back(f);
    last_ = '(', word_ = {};
    return i + 1;
  }

  // text[i] == '<' behind a name: the end of a list of type arguments, 0 when it is an operator.
  size_t Generic(size_t i) const {
    int d = 0;
    for (size_t p = i; p < t_.size() && p < i + 400; p++) {
      const char c = t_[p];
      if (c == '<') d++;
      else if (c == '>') {
        if (p && t_[p - 1] == '=') continue;  // =>
        if (--d) continue;
        size_t q = p + 1;
        while (q < t_.size() && Space(t_[q])) q++;
        return q == t_.size() || OneOf(t_[q], "(),{;:[.>&*") || (f_ != Fam::Ts && IdStart(t_[q])) ? p + 1 : 0;
      } else if (c == '&' || c == '|') {
        if (At(p + 1) == c) return 0;
      } else if (!(IdChar(c) || Space(c) || OneOf(c, ",.:*[]?()='\"{};-"))) return 0;
      else if (OneOf(c, ";{") && f_ != Fam::Ts) return 0;
    }
    return 0;
  }

  size_t Sign(size_t i) {
    const char c = t_[i];
    auto keep = [&] { before_ = last_, last_ = c; };
    if (c == '<' && last_ == 'a' && i && (IdChar(t_[i - 1])) && f_ != Fam::Go && f_ != Fam::Python)
      if (const size_t e = Generic(i)) return last_ = 'a', e;
    if (c == '<' && f_ == Fam::Rust && i > 1 && t_[i - 1] == ':' && t_[i - 2] == ':')
      if (const size_t e = Generic(i)) return last_ = 'a', e;
    if (c == '(' || c == '[' || c == '{') {
      Frame f;
      f.ch = c, f.open = (uint32_t)i, f.arg = (uint32_t)i + 1;
      if (c == '{')
        f.block = last_ == ')' || (last_ == '>' && (before_ == '=' || before_ == '-')) || last_ == '|' || last_ == ';' || (last_ == ']' && f_ == Fam::Cpp) || last_ == '}' || last_ == '{' ||
                  (last_ == 'a' && Among(word_, {"else", "do", "try", "finally", "unsafe", "loop", "async", "mutable", "noexcept", "static", "get", "set", "init", "checked", "defer"}));
      stack.push_back(f);
      keep(), word_ = {};
      return i + 1;
    }
    if (c == ')' || c == ']' || c == '}') {
      const char want = c == ')' ? '(' : c == ']' ? '[' : '{';
      for (int k = (int)stack.size() - 1; k >= 0; k--) {
        if (stack[k].ch == want || (c == '}' && stack[k].ch == '$')) {
          const Frame f = stack[k];
          stack.resize(k);
          if ((int)stack.size() < marks) return left = true, i + 1;
          if (lambda_ > (int)stack.size() + 1) lambda_ = 0;
          if (pipe_ > (int)stack.size() + 1) pipe_ = 0;
          if (f.ch == '$') {
            size_t p = i + 1;
            for (int b = 1; b < f.str.braces && At(p) == '}'; b++) p++;
            const size_t e = String(p, f.str);
            last_ = '"', word_ = {};
            return e;
          }
          break;
        }
        if (stack[k].ch == '$') break;  // (not out of a string's hole)
        if (c != '}' && stack[k].ch == '{') break;
      }
      keep(), word_ = {};
      return i + 1;
    }
    if (c == ',' && !stack.empty() && lambda_ != (int)stack.size() + 1 && pipe_ != (int)stack.size() + 1) {
      stack.back().commas++, stack.back().arg = (uint32_t)i + 1;
    } else if (c == ':' && lambda_ == (int)stack.size() + 1) {
      lambda_ = 0;
    } else if (c == '|' && f_ == Fam::Rust) {
      if (pipe_ == (int)stack.size() + 1) {
        pipe_ = 0;
      } else if (OneOf(last_, "(,={;[>") || (last_ == 'a' && Among(word_, {"move", "return", "async"}))) {
        if (At(i + 1) == '|') return keep(), i + 2;
        pipe_ = (int)stack.size() + 1;
      }
    } else if (c == ';') {
      // a statement ends in the middle of a call: that call was never finished
      while (!stack.empty() && stack.back().ch == '(' && !ForHeader(stack.back().open)) {
        stack.pop_back();
        if ((int)stack.size() < marks) return left = true, i + 1;
      }
    }
    keep(), word_ = {};
    return i + 1;
  }

  bool ForHeader(size_t open) const {
    while (open && Space(t_[open - 1])) open--;
    return open >= 3 && t_.substr(open - 3, 3) == "for";
  }
};

// What stands in front of a "(".
enum class Before { Nothing, Callee, Stop };

// `text[end - 1]` == '>': where its list of type arguments opens, else `end`.
size_t GenericStart(sv t, size_t end) {
  int d = 0;
  for (size_t p = end; p > 0 && p + 400 > end; p--) {
    const char c = t[p - 1];
    if (c == '>') d++;
    else if (c == '<') {
      if (--d == 0) return p - 1;
    } else if (OneOf(c, ";{}")) break;
  }
  return end;
}

Before CalleeOf(Fam f, sv t, size_t open, Span& name) {
  size_t e = open;
  auto space = [&] {
    while (e && Space(t[e - 1])) e--;
  };
  space();
  if (f == Fam::Ts && e >= 2 && t[e - 1] == '.' && t[e - 2] == '?') e -= 2;  // f?.(
  if (f == Fam::Ts && e && t[e - 1] == '!') e--;
  if (e && t[e - 1] == '>' && !(e > 1 && (t[e - 2] == '=' || t[e - 2] == '-'))) {
    e = GenericStart(t, e);
    if (e >= 2 && t[e - 1] == ':' && t[e - 2] == ':') e -= 2;
    space();
  } else if (f == Fam::Go && e && t[e - 1] == ']') {  // Map[int, string](
    int d = 0;
    size_t p = e;
    for (; p > 0 && p + 300 > e; p--) {
      if (t[p - 1] == ']') d++;
      else if (t[p - 1] == '[' && --d == 0) break;
    }
    if (d || !p) return Before::Nothing;
    e = p - 1;
  }
  size_t s = e;
  while (s && IdChar(t[s - 1])) s--;
  if (s == e) return e && OneOf(t[e - 1], ")]") ? Before::Stop : e && t[e - 1] == '!' ? Before::Stop : Before::Nothing;
  if (t[s] >= '0' && t[s] <= '9') return Before::Nothing;
  const sv word = t.substr(s, e - s);
  size_t p = s;
  while (p && Space(t[p - 1])) p--;
  if (p && (t[p - 1] == '.' || (p > 1 && t[p - 1] == ':' && t[p - 2] == ':') || (p > 1 && t[p - 1] == '>' && t[p - 2] == '-'))) {  // a member, whatever its name
    name = {(uint32_t)s, (uint32_t)(e - s)};
    return Before::Callee;
  }
  // Keywords with a "(" behind them: a statement or a declaration, which is no call; and those where the "(" only
  // groups what is in it. Each language has its own: from(..), of(..) and match(..) are functions elsewhere.
  struct Words {
    std::initializer_list<sv> stop, group;
  };
  static const Words kWords[] = {
      {{"if", "while", "for", "switch", "catch", "sizeof", "alignof", "alignas", "decltype", "typeid", "noexcept", "static_assert", "defined", "new", "requires", "explicit", "constexpr", "__declspec", "__attribute__"},
       {"return", "case", "throw", "and", "or", "not", "else", "do", "delete", "co_await", "co_return", "co_yield", "void"}},
      {{"if", "while", "for", "foreach", "switch", "catch", "lock", "using", "fixed", "sizeof", "typeof", "nameof", "default", "checked", "unchecked", "when", "delegate"},
       {"return", "in", "is", "and", "or", "not", "else", "await", "yield", "case", "throw", "as", "do", "void", "var", "ref", "out", "where", "select", "from", "orderby", "by", "on", "equals"}},
      {{"if", "while", "for", "switch", "catch", "with", "function", "constructor", "new", "async"},
       {"return", "in", "of", "else", "yield", "await", "case", "throw", "delete", "void", "typeof", "instanceof", "extends", "default", "do", "as", "is", "keyof"}},
      {{"class", "def"},
       {"if", "elif", "while", "for", "with", "except", "return", "in", "and", "or", "not", "is", "else", "yield", "await", "case", "match", "assert", "as", "lambda", "from", "import", "raise", "del", "async"}},
      {{"func", "select", "import", "const", "var", "type"}, {"if", "for", "switch", "return", "case", "go", "defer", "range", "else"}},
      {{"if", "while", "for", "switch", "catch", "try", "synchronized", "new"}, {"return", "case", "throw", "else", "yield", "assert", "do", "instanceof", "when"}},
      {{"fn", "pub", "extern"}, {"if", "while", "for", "match", "return", "in", "else", "as", "let", "move", "ref", "mut", "await", "break", "unsafe", "dyn", "impl", "where"}},
  };
  const Words& words = kWords[(int)f];
  if (Among(word, words.group)) return Before::Nothing;
  if (Among(word, words.stop)) return Before::Stop;
  // the name of a declaration
  size_t w = p;
  while (w && IdChar(t[w - 1])) w--;
  if (p != s && Among(t.substr(w, p - w), f == Fam::Python ? std::initializer_list<sv>{"def", "class"} : f == Fam::Go ? std::initializer_list<sv>{"func", "type"} : f == Fam::Rust ? std::initializer_list<sv>{"fn", "struct", "enum", "trait"} : f == Fam::Ts ? std::initializer_list<sv>{"function", "get", "set"} : std::initializer_list<sv>{"record", "class", "struct"})) return Before::Stop;
  name = {(uint32_t)s, (uint32_t)(e - s)};
  return Before::Callee;
}

}  // namespace

Fam FamOf(const Frontend* fe) {
  return fe == CSharpFrontend() ? Fam::CSharp : fe == TypeScriptFrontend() ? Fam::Ts : fe == PythonFrontend() ? Fam::Python
         : fe == GoFrontend() ? Fam::Go : fe == JavaFrontend() ? Fam::Java : fe == RustFrontend() ? Fam::Rust : Fam::Cpp;
}

bool CallAt(Fam fam, sv text, uint32_t pos, bool manual, Call& out) {
  Scanner s(fam, text, pos);
  s.Run(0);
  out.quoted = s.quoted;
  for (size_t k = s.stack.size(); k-- > 0;) {
    const Frame& f = s.stack[k];
    if (f.ch == '{' && f.block && !manual) return false;  // the statements of a function that is passed
    if (f.ch != '(') continue;
    const Before b = CalleeOf(fam, text, f.open, out.name);
    if (b == Before::Nothing) continue;
    if (b == Before::Stop) return false;
    out.open = f.open;
    return true;
  }
  return false;
}

Place PlaceIn(Fam fam, sv args) {
  Place p;
  const string text = "(" + string(args);
  Scanner s(fam, text, text.size());
  s.marks = 1;
  s.Run(0);
  if (s.left || s.stack.empty()) return p;
  for (size_t k = s.stack.size(); k-- > 1;) {
    const Frame& f = s.stack[k];
    if (f.ch == '{' && f.block) return p;
    Span name;
    if (f.ch == '(' && CalleeOf(fam, text, f.open, name) != Before::Nothing) return p;  // another call
  }
  p.inside = true;
  p.arg = s.stack[0].commas;
  const sv arg = Trimmed(sv(text).substr(s.stack[0].arg));
  p.any = !arg.empty();
  if (fam == Fam::CSharp || fam == Fam::Python) {
    size_t e = 0;
    while (e < arg.size() && IdChar(arg[e])) e++;
    size_t q = e;
    while (q < arg.size() && Space(arg[q])) q++;
    if (e && q < arg.size() && arg[q] == (fam == Fam::Python ? '=' : ':') && !(q + 1 < arg.size() && (arg[q + 1] == '=' || arg[q + 1] == ':'))) p.name = arg.substr(0, e);
  }
  return p;
}

int ParamFor(const Signature& s, const Place& p) {
  int last = -1;
  if (!p.name.empty()) {
    for (size_t i = 0; i < s.params.size(); i++) {
      if (s.params[i].name == p.name && !s.params[i].marker) return (int)i;
      if (s.params[i].rest) last = (int)i;
    }
    return last;  // (**kwargs)
  }
  int n = 0;
  for (size_t i = 0; i < s.params.size(); i++) {
    const Param& x = s.params[i];
    if (x.marker) {
      if (s.label.compare(x.pos, x.len, "*") == 0) return -1;  // what follows takes a name
      continue;
    }
    if (x.rest || n == p.arg) return (int)i;
    n++;
  }
  return -1;
}

int Choose(const Help& h, const Place& p, int keep, bool chosen) {
  const int n = (int)h.all.size();
  auto takes = [&](int i) { return ParamFor(h.all[i], p) >= 0 || (!p.arg && !p.any); };
  if (keep >= 0 && keep < n && (chosen || takes(keep))) return keep;
  const int best = std::clamp(h.best, 0, std::max(0, n - 1));
  if (n && takes(best)) return best;
  for (int i = 0; i < n; i++)
    if (takes(i)) return i;
  return keep >= 0 && keep < n ? keep : best;
}

// ---------------------------------------------------------------- how a declaration reads
namespace {

// `s` on one line, without comments.
string OneLine(Fam f, sv s) {
  string out;
  for (size_t i = 0; i < s.size() && out.size() < 4000;) {
    const char c = s[i];
    if (c == '"' || c == '\'') {  // (a default value)
      size_t e = i + 1;
      while (e < s.size() && s[e] != c && s[e] != '\n') e += s[e] == '\\' ? 2 : 1;
      if (e < s.size() && s[e] == c) {
        out += s.substr(i, e + 1 - i), i = e + 1;
        continue;
      }
    }
    if ((f == Fam::Python && c == '#') || (f != Fam::Python && c == '/' && i + 1 < s.size() && s[i + 1] == '/')) {
      i = std::min(s.find('\n', i), s.size());
      continue;
    }
    if (f != Fam::Python && c == '/' && i + 1 < s.size() && s[i + 1] == '*') {
      const size_t e = s.find("*/", i + 2);
      i = e == sv::npos ? s.size() : e + 2;
      continue;
    }
    if (f == Fam::Rust && c == '#' && i + 1 < s.size() && s[i + 1] == '[') {  // an attribute
      const size_t e = s.find(']', i);
      i = e == sv::npos ? s.size() : e + 1;
      while (i < s.size() && Space(s[i])) i++;
      continue;
    }
    if (f == Fam::Rust && s.substr(i, 8) == "[const] ") {
      i += 8;
      continue;
    }
    if (f == Fam::Cpp && c == '_' && (i == 0 || !IdChar(s[i - 1]))) {  // a library's macros: _NODISCARD
      size_t e = i;
      while (e < s.size() && (s[e] == '_' || (s[e] >= 'A' && s[e] <= 'Z') || (s[e] >= '0' && s[e] <= '9'))) e++;
      if (e > i + 4 && (e == s.size() || Space(s[e]) || OneOf(s[e], ",)"))) {
        i = e;
        while (i < s.size() && Space(s[i])) i++;
        while (!out.empty() && out.back() == ' ' && i < s.size() && OneOf(s[i], ",)")) out.pop_back();
        continue;
      }
    }
    if (Space(c)) {
      while (i < s.size() && Space(s[i])) i++;
      if (!out.empty() && !OneOf(out.back(), " ([") && i < s.size() && !OneOf(s[i], ")],")) out += ' ';
      continue;
    }
    out += c, i++;
  }
  // "(a, b,)" of a list written on several lines
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

// text[open] is a bracket: behind the one that closes it, 0 when there is none. `commas`: those at its level.
size_t Closing(sv t, size_t open, std::vector<size_t>* commas = nullptr) {
  int depth = 0, angle = 0;
  for (size_t i = open; i < t.size(); i++) {
    const char c = t[i];
    if (c == '"' || c == '`' || (c == '\'' && t.find('\'', i + 1) != sv::npos && t.find('\'', i + 1) <= i + 40)) {
      size_t e = i + 1;
      while (e < t.size() && t[e] != c) e += t[e] == '\\' ? 2 : 1;
      if (e < t.size()) i = e;
      continue;
    }
    if (OneOf(c, "([{")) depth++, angle = 0;
    else if (OneOf(c, ")]}")) {
      angle = 0;
      if (--depth == 0) return i + 1;
    } else if (c == '<' && i && (IdChar(t[i - 1]) || t[i - 1] == ':')) angle++;
    else if (c == '>' && angle && t[i - 1] != '=' && t[i - 1] != '-') angle--;
    else if (c == ',' && depth == 1 && !angle && commas) commas->push_back(i);
  }
  return 0;
}

string NameIn(Fam f, sv p) {
  p = Trimmed(p);
  if (f == Fam::Ts || f == Fam::Python || f == Fam::Rust || f == Fam::Go) {
    while (!p.empty() && OneOf(p[0], ".*&")) p.remove_prefix(1);
    for (;;) {
      size_t e = 0;
      while (e < p.size() && IdChar(p[e])) e++;
      const sv w = p.substr(0, e);
      if (e < p.size() && Space(p[e]) && Among(w, {"mut", "ref", "public", "private", "protected", "readonly", "override"})) {
        p = Trimmed(p.substr(e));
        continue;
      }
      return string(w);
    }
  }
  int depth = 0;
  size_t end = p.size();
  for (size_t i = 0; i < p.size(); i++) {
    if (OneOf(p[i], "<([{")) depth++;
    else if (OneOf(p[i], ">)]}")) depth--;
    else if (p[i] == '=' && !depth) {
      end = i;
      break;
    }
  }
  p = Trimmed(p.substr(0, end));
  while (p.ends_with("]")) p = Trimmed(p.substr(0, p.rfind('[') == sv::npos ? 0 : p.rfind('[')));
  size_t s = p.size();
  while (s && IdChar(p[s - 1])) s--;
  if (!s) return {};  // (a type alone)
  return string(p.substr(s));
}

// The parameters in a label, between the "(" at `open` and its ")".
bool Split(Fam f, Signature& s, size_t open) {
  std::vector<size_t> cuts;
  const size_t end = Closing(s.label, open, &cuts);
  if (!end) return false;
  cuts.push_back(end - 1);
  size_t from = open + 1;
  for (size_t c : cuts) {
    sv piece = sv(s.label).substr(from, c - from);
    size_t a = from;
    while (!piece.empty() && Space(piece.front())) piece.remove_prefix(1), a++;
    while (!piece.empty() && Space(piece.back())) piece.remove_suffix(1);
    from = c + 1;
    if (piece.empty() || (f == Fam::Cpp && piece == "void")) continue;
    Param p;
    p.pos = (uint32_t)a, p.len = (uint32_t)piece.size();
    p.marker = f == Fam::Python && (piece == "*" || piece == "/");
    p.name = NameIn(f, piece);
    p.rest = !p.marker && (piece.find("...") != sv::npos || (f == Fam::Python && piece[0] == '*') || (f == Fam::CSharp && (piece.starts_with("params ") || piece.find(" params ") != sv::npos)));
    if (f == Fam::Python || f == Fam::Ts) {  // (a default of ... is not one)
      p.rest = f == Fam::Python ? piece[0] == '*' && !p.marker : piece.starts_with("...");
    }
    s.params.push_back(std::move(p));
  }
  return true;
}

// Takes the first parameter away (self, the object an extension method is called on).
void DropFirst(Signature& s) {
  if (s.params.empty()) return;
  const uint32_t a = s.params[0].pos, b = s.params.size() > 1 ? s.params[1].pos : a + s.params[0].len;
  s.label.erase(a, b - a);
  s.params.erase(s.params.begin());
  for (auto& p : s.params) p.pos -= b - a;
}

// ---------------------------------------------------------------- documentation
struct DocParts {
  string summary;
  std::unordered_map<string, string> params;
};

void Cut(string& s, size_t max) {
  if (s.size() <= max) return;
  size_t n = max;
  while (n && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
  s.resize(n);
  if (const size_t w = s.rfind(' '); w != string::npos && w + 40 > n) s.resize(w);
  s += "…";
}

// The comment without its signs, one line of text per line.
std::vector<string> DocLines(sv raw) {
  std::vector<string> out;
  if (raw.size() > 20000) raw = raw.substr(0, 20000);
  size_t q = 0;
  while (q < raw.size() && q < 2 && isalpha((unsigned char)raw[q])) q++;
  if (q < raw.size() && (raw[q] == '"' || raw[q] == '\'')) {  // a docstring
    const char c = raw[q];
    raw.remove_prefix(q);
    while (!raw.empty() && raw.front() == c) raw.remove_prefix(1);
    while (!raw.empty() && raw.back() == c) raw.remove_suffix(1);
    for (size_t i = 0; i <= raw.size();) {
      const size_t e = std::min(raw.find('\n', i), raw.size());
      sv l = raw.substr(i, e - i);
      while (!l.empty() && Space(l.back())) l.remove_suffix(1);
      out.emplace_back(l);  // (the indent says what belongs together)
      i = e + 1;
    }
    return out;
  }
  for (size_t i = 0; i < raw.size();) {
    const size_t e = std::min(raw.find('\n', i), raw.size());
    sv l = Trimmed(raw.substr(i, e - i));
    i = e + 1;
    if (l.ends_with("*/")) l.remove_suffix(2);
    for (sv m : {sv("/**<"), sv("/**"), sv("/*!"), sv("/*"), sv("///<"), sv("///"), sv("//!"), sv("//"), sv("*")})
      if (l.starts_with(m)) {
        l.remove_prefix(m.size());
        break;
      }
    out.emplace_back(Trimmed(l));
  }
  return out;
}

// Without markup: <c>x</c>, <see cref="X"/>, {@link X}, &lt;.
string Plain(sv s) {
  string out;
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '<' && i + 1 < s.size() && (isalpha((unsigned char)s[i + 1]) || s[i + 1] == '/')) {
      const size_t e = s.find('>', i);
      size_t w = i + (s[i + 1] == '/' ? 2 : 1), we = w;
      while (we < s.size() && isalnum((unsigned char)s[we])) we++;
      if (e != sv::npos && e - i < 200 &&
          Among(s.substr(w, we - w), {"c", "see", "seealso", "paramref", "typeparamref", "para", "code", "b", "i", "p", "em", "strong", "ul", "ol", "li", "br", "a", "tt", "pre", "inheritdoc", "list", "item", "description", "term", "ref", "exception"})) {
        const sv tag = s.substr(i + 1, e - i - 1);
        for (sv a : {sv("cref=\""), sv("langword=\""), sv("name=\"")})
          if (const size_t p = tag.find(a); p != sv::npos && tag.ends_with("/")) {
            sv v = tag.substr(p + a.size());
            v = v.substr(0, v.find('"'));
            if (v.size() > 2 && v[1] == ':') v.remove_prefix(2);
            out += v.substr(0, v.find('('));
          }
        i = e + 1;
        continue;
      }
    }
    if (s[i] == '[') {  // [text](address)
      const size_t e = s.find("](", i), b = e == sv::npos ? e : s.find(')', e);
      if (b != sv::npos && e - i < 200 && s.substr(i + 1, e - i - 1).find('[') == sv::npos) {
        const sv t = s.substr(i + 1, e - i - 1);
        if (t != "MDN Reference") out += t;
        i = b + 1;
        continue;
      }
    }
    if (s[i] == '{' && i + 1 < s.size() && s[i + 1] == '@') {
      const size_t e = s.find('}', i);
      if (e != sv::npos) {
        sv v = s.substr(i + 2, e - i - 2);
        const size_t sp = v.find(' ');
        out += sp == sv::npos ? sv() : Trimmed(v.substr(sp));
        i = e + 1;
        continue;
      }
    }
    if (s[i] == '&') {
      bool hit = false;
      for (auto [e, c] : {std::pair<sv, char>{"&lt;", '<'}, {"&gt;", '>'}, {"&amp;", '&'}, {"&quot;", '"'}})
        if (s.substr(i).starts_with(e)) out += c, i += e.size(), hit = true;
      if (hit) continue;
    }
    if (Space(s[i])) {
      if (!out.empty() && out.back() != ' ') out += ' ';
    } else {
      out += s[i];
    }
    i++;
  }
  while (!out.empty() && Space(out.back())) out.pop_back();
  return out;
}

DocParts ReadDoc(Fam f, sv raw) {
  DocParts d;
  std::vector<string> lines = DocLines(raw);
  string all;
  for (auto& l : lines) all += l + "\n";
  if (all.find("<param") != string::npos || all.find("<summary") != string::npos) {  // XML
    auto inner = [&](size_t open, sv close) {
      const size_t a = all.find('>', open), b = a == string::npos ? a : all.find(close, a);
      return b == string::npos ? string() : Plain(sv(all).substr(a + 1, b - a - 1));
    };
    if (const size_t p = all.find("<summary"); p != string::npos) d.summary = inner(p, "</summary>");
    for (size_t p = all.find("<param "); p != string::npos; p = all.find("<param ", p + 7)) {
      const size_t a = all.find('"', p), b = a == string::npos ? a : all.find('"', a + 1);
      if (b != string::npos) d.params[all.substr(a + 1, b - a - 1)] = inner(b, "</param>");
    }
    return d;
  }
  enum { Summary, Param, Args, Skip } at = Summary;
  string name;
  size_t indent = 0, argIndent = 0;
  auto indentOf = [](const string& l) { return std::min(l.find_first_not_of(" \t"), l.size()); };
  auto add = [&](string& to, sv s) {
    if (!to.empty()) to += ' ';
    to += s;
  };
  for (size_t i = 0; i < lines.size(); i++) {
    const string& line = lines[i];
    sv l = Trimmed(line);
    if (l.starts_with("@param") || l.starts_with("\\param") || l.starts_with(":param")) {
      const bool sphinx = l[0] == ':';
      l.remove_prefix(6);
      if (l.starts_with("[")) l.remove_prefix(std::min(l.size(), l.find(']') + 1));  // \param[in]
      l = Trimmed(l);
      if (sphinx) {
        const size_t c = l.find(':');
        if (c == sv::npos) continue;
        sv n = Trimmed(l.substr(0, c));
        name = n.substr(n.rfind(' ') == sv::npos ? 0 : n.rfind(' ') + 1);
        l = Trimmed(l.substr(c + 1));
      } else {
        if (l.starts_with("{")) {
          int depth = 0;
          size_t e = 0;
          for (; e < l.size(); e++)
            if (l[e] == '{') depth++;
            else if (l[e] == '}' && --depth == 0) break;
          l = Trimmed(l.substr(std::min(l.size(), e + 1)));
        }
        size_t e = l.starts_with("[") ? std::min(l.size(), l.find(']') + 1) : std::min(l.find_first_of(" \t"), l.size());
        sv n = l.substr(0, e);
        if (n.starts_with("[")) n = n.substr(1, n.find_first_of("=]") - 1);
        name = n;
        l = Trimmed(l.substr(e));
        if (l.starts_with("- ")) l = Trimmed(l.substr(2));
        if (name.find('.') != string::npos) name.clear();  // (a property of the parameter)
      }
      at = name.empty() ? Skip : Param;
      if (at == Param) d.params[name] = l;
      continue;
    }
    if (!l.empty() && (l[0] == '@' || l[0] == '\\') && l.size() > 1 && isalpha((unsigned char)l[1])) {
      if (l.starts_with("\\brief") || l.starts_with("@brief")) l = Trimmed(l.substr(6)), at = Summary;
      else {
        at = Skip;
        continue;
      }
    }
    if (l.starts_with(":") && l.find(':', 1) != sv::npos) {
      at = Skip;
      continue;
    }
    if (f == Fam::Python) {
      const bool head = Among(l, {"Args:", "Arguments:", "Parameters:", "Params:"});
      const bool under = i + 1 < lines.size() && Trimmed(lines[i + 1]).starts_with("---");
      if (head || (l == "Parameters" && under)) {
        at = Args, indent = indentOf(line), argIndent = 0, name.clear();
        if (under) i++;
        continue;
      }
      if (under || (!l.empty() && l.back() == ':' && Among(l, {"Returns:", "Raises:", "Yields:", "Example:", "Examples:", "Note:", "Notes:"}))) {
        at = Skip;
        continue;
      }
      if (at == Args) {
        if (l.empty()) continue;
        const size_t in = indentOf(line);
        const size_t colon = l.find(':');
        if (!argIndent) argIndent = in + 1;
        if (in + 1 <= argIndent) {
          sv n = Trimmed(l.substr(0, std::min(colon, l.find('('))));
          while (n.starts_with("*")) n.remove_prefix(1);
          if (n.empty() || n.find(' ') != sv::npos) {
            at = Skip;
            continue;
          }
          name = n;
          const bool numpy = i + 1 < lines.size() && indentOf(lines[i + 1]) > in && colon != sv::npos && colon && l[colon - 1] == ' ';
          d.params[name] = numpy || colon == sv::npos ? sv() : Trimmed(l.substr(colon + 1));
        } else if (!name.empty()) {
          add(d.params[name], l);
        }
        continue;
      }
    }
    if (l.empty()) {
      if (at == Summary && !d.summary.empty()) at = Skip;
      if (at == Param) at = Skip;
      continue;
    }
    if (at == Summary) add(d.summary, l);
    else if (at == Param) add(d.params[name], l);
  }
  d.summary = Plain(d.summary);
  for (auto& [n, t] : d.params) t = Plain(t);
  return d;
}

// ---------------------------------------------------------------- what can be called
class Finder {
 public:
  Finder(const index::IndexWorkspace& ws, const Semantics& sema, FileId home, const Call& call, const std::atomic<bool>* cancel, Help& out)
      : ws_(ws), sema_(sema), cancel_(cancel), home_(home), call_(call), out_(out), f_(FamOf(ws.FrontendOf(home))) {}

  bool Run() {
    const Parsed p = ws_.Bodies(home_);
    if (!p || call_.open >= p.text->size()) return false;
    const Unit& u = *p.unit;
    const sv text = *p.text;
    word_ = text.substr(call_.name.pos, call_.name.len);
    out_.callee = call_.name.pos, out_.open = call_.open;
    out_.before = text.substr(call_.name.pos, call_.open + 1 - call_.name.pos);
    const char prev = PrevSign(text, call_.name.pos);
    member_ = prev == '.' || (prev == '>' && f_ == Fam::Cpp);

    const bool super = Among(word_, {"super", "base"}) && (f_ == Fam::Ts || f_ == Fam::Java || f_ == Fam::CSharp);
    if (super || (word_ == "this" && f_ != Fam::Ts)) {  // the constructor of the class around, or of its base
      DeclId c = Around(u, call_.name.pos);
      if (c == kNone) return false;
      word_ = u.Str(u.decls[c].name);
      if (!super) return Constructors(home_, p, c, 0), Done();
      for (uint32_t k = 0; k < u.decls[c].bases.count && out_.all.empty(); k++) {
        const Type& b = u.types[u.lists[u.decls[c].bases.first + k]];
        word_ = u.Str(b.name);
        At(home_, b.nameSpan.pos, 0);
      }
      return Done();
    }
    if (word_ == "new" && f_ == Fam::CSharp && !member_) {  // Box b = new(1, 2);
      for (const Decl& d : u.decls) {
        if (!d.init || u.exprs[d.init].span.pos != call_.name.pos || !d.type) continue;
        const TypeId t = Named(u, d.type);
        if (!t) return false;
        word_ = u.Str(u.types[t].name);
        At(home_, u.types[t].nameSpan.pos, 0);
        break;
      }
      return Done();
    }
    const Ref* r = RefAt(u, call_.name.pos);
    if (r && r->kind == RefKind::Decl) {
      // T x(...): the constructor; else what stands there is a declaration, not a call
      const Decl& d = u.decls[r->id];
      const bool variable = d.kind == DeclKind::Local || d.kind == DeclKind::Variable || d.kind == DeclKind::Field || (d.kind == DeclKind::Function && d.flags & F_NoBody && d.flags & F_Local);
      if (d.kind == DeclKind::EnumMember && d.parent != kNone && f_ == Fam::Java) {
        word_ = u.Str(u.decls[d.parent].name);
        return Constructors(home_, p, d.parent, 0), Done();
      }
      if (f_ != Fam::Cpp || !variable || !d.type) return false;
      const TypeId t = Named(u, d.type);
      if (!t) return false;
      word_ = u.Str(u.types[t].name);
      At(home_, u.types[t].nameSpan.pos, 0);
      return Done();
    }
    At(home_, call_.name.pos, 0);
    if (out_.all.empty() && !Stop()) FromHover();
    return Done();
  }

 private:
  const index::IndexWorkspace& ws_;
  const Semantics& sema_;
  const std::atomic<bool>* cancel_;
  FileId home_;
  Call call_;
  Help& out_;
  Fam f_;
  string word_;          // how the callee is called
  bool member_ = false;  // behind a "."
  std::unordered_set<string> seen_;

  bool Stop() const { return (cancel_ && cancel_->load(std::memory_order_relaxed)) || out_.all.size() >= 60; }
  bool Done() {
    out_.best = std::clamp(out_.best, 0, std::max(0, (int)out_.all.size() - 1));
    return !out_.all.empty() && !(cancel_ && cancel_->load());
  }

  static char PrevSign(sv t, size_t i) {
    while (i && Space(t[i - 1])) i--;
    return i ? t[i - 1] : 0;
  }
  static const Ref* RefAt(const Unit& u, uint32_t pos) {
    auto it = std::upper_bound(u.refs.begin(), u.refs.end(), pos, [](uint32_t p, const Ref& r) { return p < r.span.pos; });
    return it != u.refs.begin() && (--it)->span.has(pos) ? &*it : nullptr;
  }
  static bool IsClass(DeclKind k) { return k == DeclKind::Class || k == DeclKind::Struct || k == DeclKind::Enum || k == DeclKind::Interface; }
  static bool IsFn(DeclKind k) { return k == DeclKind::Function || k == DeclKind::Method || k == DeclKind::Operator || k == DeclKind::Constructor; }
  static DeclId Around(const Unit& u, uint32_t pos) {
    DeclId best = kNone;
    for (DeclId d = 0; d < u.decls.size(); d++)
      if (IsClass(u.decls[d].kind) && u.decls[d].span.has(pos)) best = d;  // (the later one is further in)
    return best;
  }

  // The declarations of a file, and its text. The bodies only where they are needed.
  Parsed Read(FileId f, bool bodies) {
    if (f == home_ || bodies) return ws_.Bodies(f);
    return {ws_.Stub(f), ws_.TextOf(f)};
  }

  static DeclId Find(const Unit& u, const Target& t) {
    DeclId loose = kNone;
    for (DeclId d = 0; d < u.decls.size(); d++) {
      const Decl& x = u.decls[d];
      if (!t.name.len) {
        if (x.kind == t.kind && x.span.pos == t.whole.pos && x.span.len == t.whole.len) return d;
        continue;
      }
      if (x.nameSpan.len && x.nameSpan.pos == t.name.pos) {
        if (x.kind == t.kind) return d;
        if (loose == kNone) loose = d;
      }
      // the constructor in the head of a class: it is found at the name of the class
      if (t.kind == DeclKind::Constructor && x.kind == t.kind && !x.nameSpan.len && x.parent != kNone && u.decls[x.parent].nameSpan.pos == t.name.pos) return d;
    }
    return loose;
  }

  // What is declared by the name at `pos` of a file.
  void At(FileId file, uint32_t pos, int depth) {
    if (depth > 8 || Stop()) return;
    std::vector<Target> ts;
    Query q;
    q.ws = &ws_, q.file = file, q.pos = pos, q.cancel = cancel_;
    sema_.Definition(q, ts);
    Take(ts, {file, pos}, depth);
  }

  struct From {
    FileId file;
    uint32_t pos;
  };

  void Take(std::vector<Target>& ts, From from, int depth) {
    // a class and its constructors: only these
    if (std::any_of(ts.begin(), ts.end(), [](auto& t) { return t.kind == DeclKind::Constructor; }))
      std::erase_if(ts, [](auto& t) { return t.kind != DeclKind::Constructor; });
    // an interface and the variable with its name
    if (f_ == Fam::Ts && std::any_of(ts.begin(), ts.end(), [](auto& t) { return t.kind == DeclKind::Variable; }))
      std::erase_if(ts, [](auto& t) { return t.kind == DeclKind::Interface; });
    size_t n = 0;
    for (const Target& t : ts) {
      if (Stop() || ++n > 40) return;
      if (f_ == Fam::Ts && t.kind == DeclKind::Constructor && !out_.all.empty()) return;  // (then those of its base)
      if (t.file == kNone) {
        FromLabel(t.label);
        continue;
      }
      OfTarget(t, from, depth, ts.size() == 1);
    }
  }

  void OfTarget(const Target& t, From from, int depth, bool only) {
    Parsed p = Read(t.file, false);
    if (!p) return;
    DeclId d = Find(*p.unit, t);
    if (d == kNone && t.file != home_) {  // (only visible in a function)
      p = Read(t.file, true);
      if (p) d = Find(*p.unit, t);
    }
    if (d == kNone) return;
    const Unit& u = *p.unit;
    const Decl& x = u.decls[d];
    if (x.kind == DeclKind::Constructor && x.parent != kNone && f_ != Fam::Cpp) {
      word_ = depth ? word_ : string(word_);
      Overloads(t.file, p, d, only);
    } else if (IsFn(x.kind)) {
      if (f_ == Fam::Cpp && (!x.body.empty() || x.bases.count) && depth < 6) {  // the definition: how it is declared says more (defaults, documentation)
        std::vector<Target> other;
        Query q;
        q.ws = &ws_, q.file = t.file, q.pos = x.nameSpan.pos, q.cancel = cancel_;
        sema_.Definition(q, other);
        std::erase_if(other, [&](auto& o) { return !IsFn(o.kind) || o.file == kNone || (o.file == t.file && o.name.pos == x.nameSpan.pos); });
        const size_t had = out_.all.size();
        for (auto& o : other) OfTarget(o, from, 6, only && other.size() == 1);
        if (out_.all.size() > had) return;
      }
      Overloads(t.file, p, d, only);
    } else if (IsClass(x.kind)) {
      if (x.kind == DeclKind::Interface && f_ == Fam::Ts) return Callable(t.file, p, d);
      if (x.kind == DeclKind::Interface || f_ == Fam::Go) return;
      Constructors(t.file, p, d, depth);
    } else if (x.kind == DeclKind::EnumMember || x.kind == DeclKind::Macro || x.kind == DeclKind::Delegate) {
      Add(p, d, x.kind == DeclKind::Delegate && depth ? word_ : string(), only);
    } else if (x.kind == DeclKind::TypeAlias) {
      OfType(t.file, p, x.type, depth);
    } else if (x.kind == DeclKind::Field || x.kind == DeclKind::Property || x.kind == DeclKind::Variable || x.kind == DeclKind::Local || x.kind == DeclKind::Param || x.kind == DeclKind::Event) {
      const size_t had = out_.all.size();
      if (x.type) {
        OfType(t.file, p, x.type, depth);
      } else {
        const Parsed b = Read(t.file, true);
        const DeclId bd = b ? Find(*b.unit, t) : kNone;
        if (bd != kNone) {
          const ExprId init = b.unit->decls[bd].init;
          if (init && b.unit->exprs[init].kind == ExprKind::Lambda) Lambda(b, b.unit->exprs[init].decl);
        }
      }
      if (out_.all.size() == had && from.file == home_ && from.pos == call_.name.pos) {
        FromHover();
        if (out_.all.size() == had) {  // by its type
          std::vector<Target> ts;
          Query q;
          q.ws = &ws_, q.file = from.file, q.pos = from.pos, q.cancel = cancel_;
          sema_.TypeDefinition(q, ts);
          std::erase_if(ts, [](auto& o) { return o.kind == DeclKind::Param || o.kind == DeclKind::Local || o.kind == DeclKind::Variable; });
          for (auto& o : ts) Typed(o, depth);
        }
      }
    }
  }

  // A value of the type `t` is called.
  void Typed(const Target& t, int depth) {
    if (t.file == kNone) return;
    if (f_ != Fam::Cpp || !IsClass(t.kind)) {
      if (IsClass(t.kind) && t.kind != DeclKind::Interface) return;  // (an object that can be called says so in a way not known here)
      return OfTarget(t, {t.file, t.name.pos}, depth + 1, true);
    }
    const Parsed p = Read(t.file, false);
    const DeclId d = p ? Find(*p.unit, t) : kNone;
    if (d == kNone) return;
    // T x(...) in the list behind a constructor: the member's constructor; else its operator()
    const Parsed h = ws_.Bodies(home_);
    const char prev = h ? PrevSign(*h.text, call_.name.pos) : 0;
    if (prev == ':' || prev == ',') {
      size_t i = call_.name.pos;
      const sv text = *h.text;
      int depthP = 0;
      while (i && !OneOf(text[i - 1], ";{}") && depthP >= 0) {  // ) : a(..), b(
        i--;
        if (text[i] == ')') depthP++;
        else if (text[i] == '(') depthP--;
        else if (text[i] == ':' && !depthP && text[i + 1] != ':' && (!i || text[i - 1] != ':') && PrevSign(text, i) == ')') return Constructors(t.file, p, d, depth);
      }
    }
    for (DeclId c = d + 1; c < p.unit->decls.size(); c++)
      if (p.unit->decls[c].parent == d && p.unit->decls[c].kind == DeclKind::Operator && p.unit->Str(p.unit->decls[c].name) == "operator()") Add(p, c, word_, false);
  }

  static TypeId Named(const Unit& u, TypeId t) {
    for (int i = 0; t && i < 10; i++) {
      const Type& x = u.types[t];
      if (x.kind == TypeKind::Name || x.kind == TypeKind::Qualified) return t;
      if (x.kind != TypeKind::Nullable && x.kind != TypeKind::Ref && x.kind != TypeKind::Pointer) return 0;
      t = x.a;
    }
    return 0;
  }

  // A function type in a written type: itself, or what std::function<..>, Box<dyn Fn(..)>, a union holds.
  static TypeId Function(const Unit& u, TypeId t, int depth = 0) {
    if (!t || depth > 6) return 0;
    const Type& x = u.types[t];
    if (x.kind == TypeKind::Function) return t;
    if (x.kind == TypeKind::Nullable || x.kind == TypeKind::Ref || x.kind == TypeKind::Pointer) return Function(u, x.a, depth + 1);
    if (x.kind == TypeKind::Union || x.kind == TypeKind::Other || ((x.kind == TypeKind::Name || x.kind == TypeKind::Qualified) && Among(u.Str(x.name), {"function", "Box", "Arc", "Rc", "Option", "move_only_function"})))
      for (uint32_t i = 0; i < x.args.count; i++)
        if (const TypeId r = Function(u, u.lists[x.args.first + i], depth + 1)) return r;
    return 0;
  }

  void OfType(FileId file, const Parsed& p, TypeId type, int depth) {
    const Unit& u = *p.unit;
    if (const TypeId fn = Function(u, type)) {
      const Type& t = u.types[fn];
      string s = OneLine(f_, sv(*p.text).substr(t.span.pos, t.span.len));
      size_t open = s.find('(');
      if (open == string::npos) return;
      Signature g;
      if (f_ == Fam::Cpp) {  // int(int a)
        g.label = string(Trimmed(sv(s).substr(0, open))) + " " + word_;
        if (g.label.ends_with("(*) " + word_)) return;
      } else {
        g.label = word_;
      }
      const size_t at = g.label.size();
      g.label += s.substr(open);
      const size_t close = Closing(g.label, at);
      if (!close) return;
      if (f_ == Fam::Ts)
        if (const size_t a = g.label.find("=>", close); a != string::npos && Trimmed(sv(g.label).substr(close, a - close)).empty())
          g.label = g.label.substr(0, close) + ": " + string(Trimmed(sv(g.label).substr(a + 2)));
      if (!Split(f_, g, at)) return;
      return Put(std::move(g), false);
    }
    const TypeId n = Named(u, type);
    if (!n || !u.types[n].nameSpan.len) return;
    const size_t had = out_.all.size();
    std::vector<Target> ts;
    Query q;
    q.ws = &ws_, q.file = file, q.pos = u.types[n].nameSpan.pos, q.cancel = cancel_;
    if (depth > 6 || Stop()) return;
    sema_.Definition(q, ts);
    for (auto& t : ts) Typed(t, depth);
    if (f_ == Fam::CSharp && out_.all.size() == had + 1 && u.types[n].args.count) Fill(p, n, ts);
  }

  // A delegate with its type arguments: string Func(int arg) for a Func<int, string>.
  void Fill(const Parsed& p, TypeId n, const std::vector<Target>& ts) {
    const Unit& u = *p.unit;
    if (ts.size() != 1) return;
    const Parsed dp = Read(ts[0].file, false);
    const DeclId d = dp ? Find(*dp.unit, ts[0]) : kNone;
    if (d == kNone) return;
    std::unordered_map<string, string> with;
    uint32_t i = 0;
    for (DeclId c = d + 1; c < dp.unit->decls.size() && i < u.types[n].args.count; c++)
      if (dp.unit->decls[c].parent == d && dp.unit->decls[c].kind == DeclKind::TypeParam) {
        const Span a = u.types[u.lists[u.types[n].args.first + i++]].span;
        with[string(dp.unit->Str(dp.unit->decls[c].name))] = OneLine(f_, sv(*p.text).substr(a.pos, a.len));
      }
    Signature& s = out_.all.back();
    string label;
    for (size_t k = 0; k < s.label.size();) {
      if (!IdStart(s.label[k])) {
        label += s.label[k++];
        continue;
      }
      size_t e = k;
      while (e < s.label.size() && IdChar(s.label[e])) e++;
      const string w = s.label.substr(k, e - k);
      const auto it = with.find(w);
      label += it == with.end() ? w : it->second;
      k = e;
    }
    std::vector<Param> old = std::move(s.params);
    s.params.clear();
    s.label = std::move(label);
    if (const size_t open = s.label.find('('); open != string::npos) Split(f_, s, open);
    for (size_t k = 0; k < s.params.size() && k < old.size(); k++) s.params[k].doc = old[k].doc;
  }

  // The function `d` and what is called the same next to it.
  void Overloads(FileId file, const Parsed& p, DeclId d, bool best) {
    const Unit& u = *p.unit;
    const Decl& x = u.decls[d];
    std::vector<DeclId> all;
    const string path = Path(u, x.parent);
    for (DeclId c = 0; c < u.decls.size(); c++) {
      const Decl& y = u.decls[c];
      if (y.kind != x.kind && !(IsFn(y.kind) && IsFn(x.kind) && x.name && y.name)) continue;
      if (y.name != x.name && !(x.kind == DeclKind::Constructor && y.kind == x.kind && y.parent == x.parent)) continue;
      if (y.parent != x.parent && !(f_ == Fam::Cpp && y.parent != kNone && x.parent != kNone && !(x.flags & F_Local) && Path(u, y.parent) == path)) continue;
      if (x.kind == DeclKind::Constructor && (y.flags & F_Static) != (x.flags & F_Static)) continue;
      all.push_back(c);
    }
    if (f_ == Fam::Ts || f_ == Fam::Python) {  // overloads and what they are implemented by: only the former
      auto typing = [&](DeclId c) {
        if (f_ == Fam::Ts) return (u.decls[c].flags & F_NoBody) != 0;
        const Decl& y = u.decls[c];  // @overload
        return sv(*p.text).substr(y.span.pos, std::min<size_t>(400, y.nameSpan.pos - y.span.pos)).find("overload") != sv::npos;
      };
      if (std::any_of(all.begin(), all.end(), typing)) std::erase_if(all, [&](DeclId c) { return !typing(c); });
      else if (f_ == Fam::Python) all = {all.empty() ? d : std::find(all.begin(), all.end(), d) != all.end() ? d : all.back()};  // (the last one counts)
    }
    (void)file;
    for (DeclId c : all) {
      if (Stop()) return;
      Add(p, c, u.decls[c].kind == DeclKind::Constructor || Special(u.Str(u.decls[c].name)) ? word_ : string(), best && c == d);
    }
  }
  static bool Special(sv n) { return n == "__init__" || n == "__new__" || n == "__call__" || n == "operator()" || n == "constructor"; }
  static string Path(const Unit& u, DeclId d) {
    string s;
    for (; d != kNone; d = u.decls[d].parent) s += string(u.Str(u.decls[d].name)) + "/";
    return s;
  }

  void Constructors(FileId file, const Parsed& p, DeclId cls, int depth) {
    const Unit& u = *p.unit;
    const Decl& x = u.decls[cls];
    const sv text = *p.text;
    if (depth > 8 || Stop()) return;
    if (f_ == Fam::Rust) {
      if (x.kind == DeclKind::Struct) Add(p, cls, {}, true);  // struct P(f64, f64)
      return;
    }
    std::vector<DeclId> all;
    for (DeclId c = cls + 1; c < u.decls.size() && u.decls[c].span.pos < x.span.end(); c++) {
      const Decl& y = u.decls[c];
      if (y.parent != cls) continue;
      if (f_ == Fam::Python ? u.Str(y.name) == "__init__" && IsFn(y.kind) : y.kind == DeclKind::Constructor && !(f_ == Fam::CSharp && y.flags & F_Static)) all.push_back(c);
    }
    if (f_ == Fam::Cpp) std::erase_if(all, [&](DeclId c) {
      const Decl& y = u.decls[c];
      const sv t = text.substr(y.nameSpan.pos, y.span.end() - y.nameSpan.pos);
      return t.find("= delete") != sv::npos || t.find("=delete") != sv::npos;
    });
    if (!all.empty()) {
      if (f_ == Fam::Python) return Overloads(file, p, all.back(), true);
      for (DeclId c : all) Add(p, c, word_, false);
      return;
    }
    if (f_ == Fam::Python && x.flags & F_Record) {  // a dataclass, a NamedTuple: its fields
      Signature s;
      s.label = word_ + "(";
      for (DeclId c = cls + 1; c < u.decls.size(); c++) {
        const Decl& y = u.decls[c];
        if (y.parent != cls || y.kind != DeclKind::Field || !y.type) continue;
        if (sv(OneLine(f_, text.substr(u.types[y.type].span.pos, u.types[y.type].span.len))).starts_with("ClassVar")) continue;
        s.label += (s.label.back() == '(' ? "" : ", ") + OneLine(f_, text.substr(y.span.pos, y.span.len));
      }
      s.label += ")";
      Split(f_, s, word_.size());
      return Put(std::move(s), true);
    }
    // inherited ones
    if (f_ == Fam::Ts || f_ == Fam::Python)
      for (uint32_t k = 0; k < x.bases.count && out_.all.empty(); k++) {
        const Type& b = u.types[u.lists[x.bases.first + k]];
        if (b.nameSpan.len && (b.kind == TypeKind::Name || b.kind == TypeKind::Qualified)) At(file, b.nameSpan.pos, depth + 1);
      }
    if (out_.all.empty() && f_ != Fam::Python) {
      Signature s;
      s.label = word_ + "()";
      s.doc = DocOf(p, x).summary;
      Put(std::move(s), true);
    }
  }

  // TypeScript: what an interface says about being called or made.
  void Callable(FileId, const Parsed& p, DeclId d) {
    const Unit& u = *p.unit;
    const Parsed h = ws_.Bodies(home_);
    bool made = false;
    if (h)
      if (const Ref* r = RefAt(*h.unit, call_.name.pos); r && r->kind == RefKind::Expr)
        for (const Expr& e : h.unit->exprs) made |= e.kind == ExprKind::New && e.a == r->id;
    for (DeclId c = d + 1; c < u.decls.size() && u.decls[c].span.pos < u.decls[d].span.end(); c++) {
      const Decl& y = u.decls[c];
      if (y.parent != d || y.nameSpan.len || (made ? y.kind != DeclKind::Constructor : y.kind != DeclKind::Method && y.kind != DeclKind::Function)) continue;
      Add(p, c, word_, false);
    }
  }

  void Lambda(const Parsed& p, DeclId fn) {
    const Unit& u = *p.unit;
    if (fn == kNone) return;
    uint32_t a = UINT32_MAX, b = 0;
    for (DeclId c = fn + 1; c < u.decls.size() && u.decls[c].span.pos < u.decls[fn].span.end(); c++)
      if (u.decls[c].parent == fn && u.decls[c].kind == DeclKind::Param) a = std::min(a, u.decls[c].span.pos), b = std::max(b, u.decls[c].span.end());
    Signature s;
    s.label = word_ + "(";
    if (b > a) s.label += OneLine(f_, sv(*p.text).substr(a, b - a));
    s.label += ")";
    if (const TypeId t = u.decls[fn].type) {
      const Span r = u.types[t].span;
      if (r.len && r.pos >= b && r.pos != u.decls[fn].span.pos) s.label += (f_ == Fam::Ts ? ": " : f_ == Fam::Go ? " " : " -> ") + OneLine(f_, sv(*p.text).substr(r.pos, r.len));
    }
    Split(f_, s, word_.size());
    Put(std::move(s), true);
  }

  DocParts DocOf(const Parsed& p, const Decl& d) const {
    return d.doc.len && d.doc.end() <= p.text->size() ? ReadDoc(f_, sv(*p.text).substr(d.doc.pos, d.doc.len)) : DocParts();
  }

  // The declaration as a signature. `name`: how to call it, else as it is written.
  void Add(const Parsed& p, DeclId id, const string& name, bool best) {
    const Unit& u = *p.unit;
    const Decl& d = u.decls[id];
    const sv text = *p.text;
    // from its name (a constructor in the head of a class, a signature without a name: from where it starts)
    size_t at = d.nameSpan.len ? d.nameSpan.end() : d.span.pos;
    if (!d.nameSpan.len && text.substr(at, 3) == "new") at += 3;
    const size_t end = std::min<size_t>(text.size(), std::max<size_t>(d.span.end(), at));
    size_t open = at;
    string generics;
    while (open < end && Space(text[open])) open++;
    if (f_ == Fam::Cpp && open < end && text[open] == ')' && PrevSign(text, d.nameSpan.pos) == '(') open++;  // (max)(a, b)
    if (open < end && (text[open] == '<' || (f_ == Fam::Go && text[open] == '['))) {
      const size_t g = open;
      int depth = 0;
      for (; open < end; open++) {
        if (OneOf(text[open], "<[(")) depth++;
        else if (OneOf(text[open], ">])") && !(text[open] == '>' && OneOf(text[open - 1], "=-")) && --depth == 0) break;
      }
      if (open < end) open++;
      generics = OneLine(f_, text.substr(g, open - g));
      while (open < end && Space(text[open])) open++;
    }
    if (open >= end || text[open] != '(') return;
    const size_t close = Closing(text, open);
    if (!close) return;
    Signature s;
    const bool named = d.kind == DeclKind::Constructor || !name.empty();
    if (const Span t = d.type ? u.types[d.type].span : Span(); t.len && t.end() <= d.nameSpan.pos && d.nameSpan.len) s.label = OneLine(f_, text.substr(t.pos, t.len)) + " ";
    s.label += named ? (name.empty() ? word_ : name) : string(text.substr(d.nameSpan.pos, d.nameSpan.len));
    s.label += named ? string() : generics;
    const size_t head = s.label.size();
    s.label += OneLine(f_, text.substr(open, close - open));
    if (s.label.size() > 2 && s.label.ends_with(",)")) s.label.erase(s.label.size() - 2, 1);
    if (const Span t = d.type ? u.types[d.type].span : Span(); t.len && t.pos >= close && !(named && Special(u.Str(d.name))))  // what it returns, written behind
      s.label += OneLine(f_, "x" + string(text.substr(close, t.end() - close))).substr(1);
    if (!Split(f_, s, head)) return;
    if (!s.params.empty()) {
      const string& first = s.params[0].name;
      const bool method = d.parent != kNone;
      if (f_ == Fam::Python && method && (first == "self" || first == "cls") && !(member_ && OnClass() && d.kind != DeclKind::Constructor && !Special(u.Str(d.name)) && first == "self")) DropFirst(s);
      else if (f_ == Fam::Rust && first == "self" && member_) DropFirst(s);
      else if (f_ == Fam::CSharp && d.flags & F_Extension && member_ && LeftName() != u.Str(d.parent == kNone ? 0 : u.decls[d.parent].name)) DropFirst(s);
    }
    DocParts doc = DocOf(p, d);
    if (d.kind == DeclKind::Constructor && d.parent != kNone && !d.doc.len) doc = DocOf(p, u.decls[d.parent]);
    s.doc = std::move(doc.summary);
    for (auto& x : s.params)
      if (auto it = doc.params.find(x.name); it != doc.params.end()) x.doc = it->second;
    Put(std::move(s), best);
  }

  // The name in front of the ".".
  string LeftName() const {
    const Parsed h = ws_.Bodies(home_);
    if (!h) return {};
    const sv t = *h.text;
    size_t e = call_.name.pos;
    while (e && (Space(t[e - 1]) || t[e - 1] == '.' || t[e - 1] == '?')) e--;
    size_t s = e;
    while (s && IdChar(t[s - 1])) s--;
    return string(t.substr(s, e - s));
  }
  bool OnClass() const { const string l = LeftName(); return !l.empty() && l[0] >= 'A' && l[0] <= 'Z'; }

  void Put(Signature s, bool best) {
    for (auto& p : s.params) Cut(p.doc, 240);
    Cut(s.doc, 320);
    if (s.label.size() > 1500 || !seen_.insert(s.label).second) return;
    if (best) out_.best = (int)out_.all.size();
    out_.all.push_back(std::move(s));
  }

  // "public void PrintStream.println(String x)", "const f: (a: number) => void"
  bool FromLabel(sv line) {
    Signature s;
    s.label = OneLine(f_, line);
    if (s.label.starts_with("(")) {  // (method) ...
      const size_t e = Closing(s.label, 0);
      s.label = e ? string(Trimmed(sv(s.label).substr(e))) : string();
    }
    for (bool more = true; std::exchange(more, false);)  // pub const fn ..
      for (sv m : {sv("public "), sv("static "), sv("protected "), sv("final "), sv("abstract "), sv("synchronized "), sv("native "), sv("default "), sv("constructor "), sv("function "), sv("const "), sv("let "), sv("var "), sv("def "), sv("func "), sv("pub "), sv("fn "), sv("class ")})
        if (s.label.starts_with(m)) s.label.erase(0, m.size()), more = true;
    if (f_ == Fam::Cpp && s.label.starts_with("template")) return false;  // (its head may hold anything)
    size_t open = s.label.find('(');
    if (f_ == Fam::Rust && open != string::npos)  // cb: &dyn Fn(i32) -> bool
      if (const size_t colon = s.label.find(": "); colon < open && s.label.find_first_of(" <") > colon) s.label.erase(colon, open - colon), open = colon;
    if (f_ == Fam::Go && open == 0) {  // func (t *T) Add(...)
      const size_t e = Closing(s.label, 0);
      if (!e) return false;
      s.label = string(Trimmed(sv(s.label).substr(e)));
      open = s.label.find('(');
    }
    if (open == string::npos) return false;
    if (f_ == Fam::Ts || f_ == Fam::Python) {  // name: (a) => T
      const size_t colon = s.label.find(": (");
      if (colon != string::npos && colon + 2 == open) {
        const size_t close = Closing(s.label, open);
        const size_t arrow = close ? s.label.find("=>", close) : string::npos;
        string rest = arrow == string::npos ? string() : ": " + string(Trimmed(sv(s.label).substr(arrow + 2)));
        if (f_ == Fam::Ts && arrow == string::npos) return false;
        s.label = s.label.substr(0, colon) + s.label.substr(open, close - open) + rest;
        open = colon;
      }
    }
    if (!open || !(IdChar(s.label[open - 1]) || s.label[open - 1] == '>')) return false;
    if (!Split(f_, s, open)) return false;
    if (f_ == Fam::Rust && member_ && !s.params.empty() && s.params[0].name == "self") DropFirst(s);  // (as in Add)
    Put(std::move(s), false);
    return true;
  }

  // What the resolver says about it in words: for what is in no file (a library's class files), and values whose
  // type was worked out.
  void FromHover() {
    HoverInfo h;
    Query q;
    q.ws = &ws_, q.file = home_, q.pos = call_.name.pos, q.cancel = cancel_;
    if (!sema_.Hover(q, h)) return;
    const size_t had = out_.all.size();
    for (size_t i = 0; i < h.text.size();) {
      const size_t e = std::min(h.text.find('\n', i), h.text.size());
      FromLabel(sv(h.text).substr(i, e - i));
      i = e + 1;
    }
    if (out_.all.size() == had + 1 && !h.doc.empty()) {
      const size_t e = h.doc.find('\n');
      out_.all.back().doc = h.doc.substr(0, e);
      Cut(out_.all.back().doc, 320);
    }
  }
};

}  // namespace

bool Find(const index::IndexWorkspace& ws, const Semantics& sema, FileId file, const Call& call, const std::atomic<bool>* cancel, Help& out) {
  if (!ws.FrontendOf(file)) return false;
  return Finder(ws, sema, file, call, cancel, out).Run();
}

}  // namespace lang::signature
