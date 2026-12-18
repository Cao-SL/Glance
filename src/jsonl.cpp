#include "jsonl.h"

#include "texttools.h"

namespace jsonl {
namespace {
inline bool IsWs(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
inline bool IsDigit(char c) { return c >= '0' && c <= '9'; }
inline bool IsHex(char c) { return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
inline int HexVal(char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; }
inline uint32_t Hex4(const char* p) {
  return (uint32_t)(HexVal(p[0]) << 12 | HexVal(p[1]) << 8 | HexVal(p[2]) << 4 | HexVal(p[3]));
}
inline bool IsEnd(char c) { return IsWs(c) || c == ',' || c == ']' || c == '}'; }
size_t Utf8Len(unsigned char c) { return c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1; }

void AppendUtf8(string& o, uint32_t cp) {
  if (cp < 0x80) o += (char)cp;
  else if (cp < 0x800) o += (char)(0xC0 | cp >> 6), o += (char)(0x80 | (cp & 63));
  else if (cp < 0x10000) o += (char)(0xE0 | cp >> 12), o += (char)(0x80 | (cp >> 6 & 63)), o += (char)(0x80 | (cp & 63));
  else
    o += (char)(0xF0 | cp >> 18), o += (char)(0x80 | (cp >> 12 & 63)), o += (char)(0x80 | (cp >> 6 & 63)),
        o += (char)(0x80 | (cp & 63));
}

const char* SkipWs(const char* p, const char* e) {
  while (p < e && IsWs(*p)) p++;
  return p;
}

const char* SkipBom(const char* p, const char* e) {
  return e - p >= 3 && (uint8_t)p[0] == 0xEF && (uint8_t)p[1] == 0xBB && (uint8_t)p[2] == 0xBF ? p + 3 : p;
}

// what is at p, for a message: 'x', 字符串 "abc", 行尾
wstring What(const char* p, const char* e) {
  if (p >= e) return L"行尾";
  unsigned char c = (unsigned char)*p;
  if (c == '\t') return L"制表符";
  if (c < 0x20 || c == 0x7F) return Format(L"控制字符 0x%02X", c);
  if (c == '"') {
    const char* q = p + 1;
    while (q < e && *q != '"' && q - p < 24) q += *q == '\\' ? 2 : Utf8Len((unsigned char)*q);
    if (q < e && *q == '"') return L"字符串 " + Widen(std::string_view(p, q + 1 - p));
    return L"字符串 " + Widen(std::string_view(p, std::min(q, e) - p)) + L"…";
  }
  if (IsDigit((char)c) || c == '-' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c >= 0x80) {
    const char* q = p;
    while (q < e && !IsEnd(*q) && *q != '"' && *q != ':' && q - p < 24) q += Utf8Len((unsigned char)*q);
    q = std::min(q, e);
    return L"'" + Widen(std::string_view(p, q - p)) + (q < e && !IsEnd(*q) && *q != ':' && *q != '"' ? L"…'" : L"'");
  }
  return L"'" + Widen(std::string_view(p, std::min<size_t>(Utf8Len(c), e - p))) + L"'";
}

// at '"': after the closing quote (fast, not validating); null: not closed
const char* SkipStr(const char* p, const char* e) {
  p++;
  for (;;) {
    const char* q = (const char*)memchr(p, '"', e - p);
    if (!q) return nullptr;
    // the quote is escaped when an odd number of backslashes precede it
    const char* b = q;
    while (b > p && b[-1] == '\\') b--;
    if (((q - b) & 1) == 0) return q + 1;
    p = q + 1;
  }
}

// a value starting at p: its end (fast, not validating); null: cut off
const char* Skip(const char* p, const char* e) {
  if (p >= e) return nullptr;
  char c = *p;
  if (c == '"') return SkipStr(p, e);
  if (c == '{' || c == '[') {
    int depth = 0;
    while (p < e) {
      char ch = *p;
      if (ch == '"') {
        p = SkipStr(p, e);
        if (!p) return nullptr;
        continue;
      }
      if (ch == '{' || ch == '[') depth++;
      else if (ch == '}' || ch == ']') {
        if (--depth == 0) return p + 1;
      }
      p++;
    }
    return nullptr;
  }
  while (p < e && !IsEnd(*p)) p++;
  return p;
}

// the member key at p ('"'): equals key? (decoded only when it has escapes); end: after the key
bool KeyIs(const char* p, const char* end, std::string_view key) {
  std::string_view raw(p + 1, end - p - 2);
  if (raw.find('\\') == std::string_view::npos) return raw == key;
  return Unescape(std::string_view(p, end - p)) == key;
}

// ---------------------------------------------------------------- the reader
struct Reader {
  const char* p;
  const char* e;
  const char* b;
  const char* errAt = nullptr;
  wstring why;
  bool wantWhy = true;
  size_t budget = 200000;  // tree nodes still to build

  bool Fail(const char* at, wstring m) {
    errAt = at;
    if (wantWhy) why = std::move(m);
    return false;
  }
  bool Expect(const char* at, const wchar_t* what) {
    errAt = at;
    if (wantWhy) why = wstring(L"应为") + what + L"，但遇到 " + What(at, e);
    return false;
  }
  void Ws() { p = SkipWs(p, e); }

  // at '"': the string (decoded into out when given)
  bool Str(string* out) {
    const char* start = p;
    const char* q = p + 1;
    const char* run = q;
    for (;;) {
      while (q < e) {
        unsigned char c = (unsigned char)*q;
        if (c == '"' || c == '\\' || c < 0x20) break;
        q++;
      }
      if (q >= e) return Fail(start, L"字符串没有结束 (缺少右引号 \")");
      char c = *q;
      if (out) out->append(run, q - run);
      if (c == '"') {
        p = q + 1;
        return true;
      }
      if (c == '\\') {
        if (q + 1 >= e) return Fail(start, L"字符串没有结束 (缺少右引号 \")");
        char x = q[1];
        if (x == 'u') {
          if (e - q < 6 || !IsHex(q[2]) || !IsHex(q[3]) || !IsHex(q[4]) || !IsHex(q[5]))
            return Fail(q, L"无效的 \\u 转义 (需要 4 位十六进制数字)");
          uint32_t cp = Hex4(q + 2);
          q += 6;
          if (out) {
            if (cp >= 0xD800 && cp < 0xDC00) {
              if (e - q >= 6 && q[0] == '\\' && q[1] == 'u' && IsHex(q[2]) && IsHex(q[3]) && IsHex(q[4]) && IsHex(q[5])) {
                uint32_t lo = Hex4(q + 2);
                if (lo >= 0xDC00 && lo < 0xE000) {
                  cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                  q += 6;
                } else cp = 0xFFFD;
              } else cp = 0xFFFD;
            } else if (cp >= 0xDC00 && cp < 0xE000) cp = 0xFFFD;
            AppendUtf8(*out, cp);
          }
        } else {
          char r;
          switch (x) {
            case '"': r = '"'; break;
            case '\\': r = '\\'; break;
            case '/': r = '/'; break;
            case 'b': r = '\b'; break;
            case 'f': r = '\f'; break;
            case 'n': r = '\n'; break;
            case 'r': r = '\r'; break;
            case 't': r = '\t'; break;
            default:
              return Fail(q, L"无效的转义序列 " +
                                 (q + 1 < e && x > 0x20 && x < 0x7F ? wstring{L'\\', (wchar_t)x} : L"\\ 后接" + What(q + 1, e)) +
                                 L" (可用: \\\" \\\\ \\/ \\b \\f \\n \\r \\t \\uXXXX)");
          }
          if (out) *out += r;
          q += 2;
        }
        run = q;
        continue;
      }
      return Fail(q, Format(L"字符串中有未转义的控制字符 0x%02X (应写成 \\u%04X)", (unsigned char)c, (unsigned char)c));
    }
  }

  bool Number() {
    const char* q = p;
    if (*q == '-') q++;
    if (q < e && *q == '0') q++;
    else if (q < e && IsDigit(*q))
      while (q < e && IsDigit(*q)) q++;
    else return Fail(p, L"无效的值 " + What(p, e) + L" (只能是对象、数组、字符串、数字、true、false 或 null)");
    bool ok = true;
    if (q < e && *q == '.') {
      q++;
      if (q < e && IsDigit(*q))
        while (q < e && IsDigit(*q)) q++;
      else ok = false;
    }
    if (ok && q < e && (*q == 'e' || *q == 'E')) {
      q++;
      if (q < e && (*q == '+' || *q == '-')) q++;
      if (q < e && IsDigit(*q))
        while (q < e && IsDigit(*q)) q++;
      else ok = false;
    }
    if (!ok || (q < e && !IsEnd(*q))) return Fail(p, L"无效的数字 " + What(p, e));
    p = q;
    return true;
  }

  // a value; n: the node to fill (null: only read)
  bool Value(int depth, Node* n) {
    Ws();
    if (p >= e) return Expect(p, L"值");
    const char* at = p;
    char c = *p;
    bool ok;
    if (c == '{' || c == '[') {
      if (depth >= kMaxDepth) return Fail(p, Format(L"嵌套超过 %d 层", kMaxDepth));
      bool obj = c == '{';
      char close = obj ? '}' : ']';
      Node* fill = n;
      if (n) {
        n->kind = obj ? Kind::Object : Kind::Array;
        if (budget == 0) {
          n->lazy = true;
          fill = nullptr;
        }
      }
      p++;
      Ws();
      int64_t count = 0;
      if (p < e && *p == close) p++;
      else {
        for (;;) {
          Ws();
          Node* kid = nullptr;
          if (fill && fill->kids.size() < kMaxKids && budget > 0) {
            budget--;
            kid = &fill->kids.emplace_back();
          }
          if (obj) {
            if (p >= e || *p != '"') {
              if (p < e && *p == '}') return Fail(p, L"多余的逗号：最后一项之后不能有逗号");
              return Expect(p, L"属性名 (双引号字符串)");
            }
            if (!Str(kid ? &kid->key : nullptr)) return false;
            Ws();
            if (p >= e || *p != ':') return Expect(p, L" ':'");
            p++;
          } else if (p < e && *p == ']') {
            return Fail(p, L"多余的逗号：最后一项之后不能有逗号");
          }
          if (kid && !obj) kid->index = count;
          if (!Value(depth + 1, kid)) return false;
          count++;
          Ws();
          if (p < e && *p == ',') {
            p++;
            continue;
          }
          if (p < e && *p == close) {
            p++;
            break;
          }
          return Expect(p, obj ? L" ',' 或 '}'" : L" ',' 或 ']'");
        }
      }
      if (n) n->count = count;
      ok = true;
    } else if (c == '"') {
      if (n) n->kind = Kind::String;
      ok = Str(n ? &n->text : nullptr);
    } else if (c == 't' || c == 'f' || c == 'n') {
      std::string_view w = c == 't' ? "true" : c == 'f' ? "false" : "null";
      if ((size_t)(e - p) < w.size() || std::string_view(p, w.size()) != w || (p + w.size() < e && !IsEnd(p[w.size()])))
        return Fail(p, L"无效的值 " + What(p, e) + L" (只能是对象、数组、字符串、数字、true、false 或 null)");
      p += w.size();
      if (n) {
        n->kind = c == 't' ? Kind::True : c == 'f' ? Kind::False : Kind::Null;
        n->text = w;
      }
      ok = true;
    } else if (c == '-' || IsDigit(c)) {
      ok = Number();
      if (ok && n) {
        n->kind = Kind::Number;
        n->text.assign(at, p - at);
      }
    } else if (c == '\'') {
      return Fail(p, L"JSON 字符串必须用双引号 \"，不能用单引号");
    } else {
      return Expect(p, L"值 (对象、数组、字符串、数字、true、false 或 null)");
    }
    if (ok && n) {
      n->off = (uint32_t)(at - b);
      n->len = (uint32_t)(p - at);
    }
    return ok;
  }

  bool Top(Node* n) {
    p = SkipBom(p, e);
    Ws();
    if (p >= e) return Fail(p, L"空记录");
    if (!Value(0, n)) return false;
    Ws();
    if (p < e) return Fail(p, L"值之后还有多余的内容: " + What(p, e) + L" (每行只能有一个 JSON 值)");
    return true;
  }
};

// the member values of an object starting at p ('{'): f(keyStart, keyEnd, valueStart, valueEnd) until it returns false
template <class F>
bool ForMembers(const char* p, const char* e, F&& f) {
  if (p >= e || *p != '{') return false;
  p++;
  for (;;) {
    p = SkipWs(p, e);
    if (p >= e) return false;
    if (*p == '}') return true;
    if (*p != '"') return false;
    const char* ks = p;
    const char* ke = SkipStr(p, e);
    if (!ke) return false;
    p = SkipWs(ke, e);
    if (p >= e || *p != ':') return false;
    p = SkipWs(p + 1, e);
    const char* ve = Skip(p, e);
    if (!ve) return false;
    if (!f(ks, ke, p, ve)) return true;
    p = SkipWs(ve, e);
    if (p < e && *p == ',') {
      p++;
      continue;
    }
    return p < e && *p == '}';
  }
}

template <class F>
bool ForItems(const char* p, const char* e, F&& f) {
  if (p >= e || *p != '[') return false;
  p++;
  int64_t i = 0;
  for (;;) {
    p = SkipWs(p, e);
    if (p >= e) return false;
    if (*p == ']') return true;
    const char* ve = Skip(p, e);
    if (!ve) return false;
    if (!f(i++, p, ve)) return true;
    p = SkipWs(ve, e);
    if (p < e && *p == ',') {
      p++;
      continue;
    }
    return p < e && *p == ']';
  }
}

bool FindFrom(const char* p, const char* e, const Path& path, size_t from, std::string_view& raw) {
  p = SkipWs(p, e);
  for (size_t i = from; i < path.size(); i++) {
    const Seg& s = path[i];
    if (p >= e) return false;
    const char* next = nullptr;
    if (*p == '{') {
      if (s.index >= 0) return false;
      ForMembers(p, e, [&](const char* ks, const char* ke, const char* vs, const char*) {
        if (!KeyIs(ks, ke, s.key)) return true;
        next = vs;
        return false;
      });
    } else if (*p == '[') {
      int64_t want = s.index;
      if (want < 0 && !s.key.empty() && s.key.size() < 12 &&
          std::all_of(s.key.begin(), s.key.end(), [](char c) { return IsDigit(c); }))
        want = _atoi64(s.key.c_str());
      if (want < 0) return false;
      ForItems(p, e, [&](int64_t k, const char* vs, const char*) {
        if (k != want) return true;
        next = vs;
        return false;
      });
    }
    if (!next) return false;
    p = next;
  }
  const char* end = Skip(p, e);
  if (!end) return false;
  raw = std::string_view(p, end - p);
  return !raw.empty();
}

const wchar_t kEllipsis = L'…';
}  // namespace

// ---------------------------------------------------------------- paths
bool ParsePath(std::wstring_view text, Path& out, wstring* err) {
  out.clear();
  string s = Narrow(text);
  size_t i = 0, n = s.size();
  while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
  while (n > i && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
  auto fail = [&](const wstring& m) {
    if (err) *err = m;
    out.clear();
    return false;
  };
  if (i < n && s[i] == '$') i++;  // ($.a.b, as jq / JSONPath write it)
  if (i < n && s[i] == '.') i++;
  if (i >= n) return fail(L"路径为空");
  while (i < n) {
    Seg seg;
    if (s[i] == '[') {
      i++;
      if (i < n && (s[i] == '"' || s[i] == '\'')) {
        char q = s[i++];
        while (i < n && s[i] != q) {
          if (s[i] == '\\' && i + 1 < n) i++;
          seg.key += s[i++];
        }
        if (i >= n) return fail(L"引号没有结束");
        i++;
      } else {
        size_t a = i;
        while (i < n && IsDigit(s[i])) i++;
        if (i == a || i - a > 12) return fail(L"[ ] 中应是数组下标 (数字) 或带引号的键名");
        seg.index = _atoi64(s.substr(a, i - a).c_str());
      }
      if (i >= n || s[i] != ']') return fail(L"缺少 ]");
      i++;
    } else {
      size_t a = i;
      while (i < n && s[i] != '.' && s[i] != '[') i++;
      if (i == a) return fail(L"路径中有空的键名 (连续的 . 或以 . 结尾)");
      seg.key = s.substr(a, i - a);
    }
    out.push_back(std::move(seg));
    if (i < n && s[i] == '.') {
      i++;
      if (i >= n) return fail(L"路径不能以 . 结尾");
    } else if (i < n && s[i] != '[') {
      return fail(L"路径格式无效");
    }
  }
  return true;
}

wstring PathText(const Path& p, bool lead) {
  string s;
  for (size_t i = 0; i < p.size(); i++) {
    const Seg& g = p[i];
    if (g.index >= 0) {
      s += "[" + std::to_string(g.index) + "]";
      continue;
    }
    bool ident = !g.key.empty() && !IsDigit(g.key[0]);
    for (char c : g.key) {
      unsigned char u = (unsigned char)c;
      if (!(u >= 0x80 || c == '_' || c == '$' || c == '-' || IsDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
        ident = false;
    }
    if (ident) {
      if (lead || i > 0) s += '.';
      s += g.key;
    } else {
      s += "[\"";
      for (char c : g.key) {
        if (c == '"' || c == '\\') s += '\\';
        s += c;
      }
      s += "\"]";
    }
  }
  return Widen(s);
}

// ---------------------------------------------------------------- reading
bool IsBlank(std::string_view s) {
  for (char c : s)
    if (!IsWs(c)) return false;
  return true;
}

bool Validate(std::string_view rec, size_t* errPos, wstring* why) {
  Reader r{rec.data(), rec.data() + rec.size(), rec.data()};
  r.wantWhy = why != nullptr;
  if (r.Top(nullptr)) return true;
  if (errPos) *errPos = (size_t)(r.errAt - rec.data());
  if (why) *why = r.why;
  return false;
}

bool ParseTree(std::string_view rec, Node& root, size_t* errPos, wstring* why) {
  root = Node{};
  Reader r{rec.data(), rec.data() + rec.size(), rec.data()};
  r.wantWhy = why != nullptr;
  if (r.Top(&root)) return true;
  if (errPos) *errPos = (size_t)(r.errAt - rec.data());
  if (why) *why = r.why;
  return false;
}

bool Find(std::string_view rec, const Path& p, std::string_view& raw) {
  const char* b = SkipBom(rec.data(), rec.data() + rec.size());
  return FindFrom(b, rec.data() + rec.size(), p, 0, raw);
}

void FindAll(std::string_view rec, const std::vector<const Path*>& paths, std::vector<std::string_view>& raws) {
  raws.assign(paths.size(), {});
  const char* e = rec.data() + rec.size();
  const char* p = SkipWs(SkipBom(rec.data(), e), e);
  if (p >= e) return;
  bool any = false;
  for (size_t i = 0; i < paths.size(); i++) {
    if (paths[i]->empty()) {  // (the whole value)
      const char* end = Skip(p, e);
      if (end) raws[i] = std::string_view(p, end - p);
    } else any = true;
  }
  if (!any) return;
  if (*p != '{') {  // (an array or a scalar: each path on its own)
    for (size_t i = 0; i < paths.size(); i++)
      if (!paths[i]->empty()) FindFrom(p, e, *paths[i], 0, raws[i]);
    return;
  }
  size_t left = 0;
  std::vector<bool> done(paths.size(), true);
  for (size_t i = 0; i < paths.size(); i++)
    if (!paths[i]->empty() && (*paths[i])[0].index < 0) done[i] = false, left++;
  string key;
  ForMembers(p, e, [&](const char* ks, const char* ke, const char* vs, const char* ve) {
    std::string_view rk(ks + 1, ke - ks - 2);
    if (rk.find('\\') != std::string_view::npos) {
      key = Unescape(std::string_view(ks, ke - ks));
      rk = key;
    }
    for (size_t i = 0; i < paths.size(); i++) {
      const Path& q = *paths[i];
      if (done[i] || q[0].key != rk) continue;
      if (q.size() == 1) raws[i] = std::string_view(vs, ve - vs);
      else FindFrom(vs, ve, q, 1, raws[i]);
      done[i] = true;  // (the first member of that name wins)
      left--;
    }
    return left > 0;
  });
}

Kind KindOf(std::string_view raw) {
  if (raw.empty()) return Kind::Missing;
  switch (raw[0]) {
    case '"': return Kind::String;
    case '{': return Kind::Object;
    case '[': return Kind::Array;
    case 't': return Kind::True;
    case 'f': return Kind::False;
    case 'n': return Kind::Null;
  }
  return raw[0] == '-' || IsDigit(raw[0]) ? Kind::Number : Kind::Bad;
}

int64_t CountMembers(std::string_view raw) {
  const char* p = raw.data();
  const char* e = p + raw.size();
  int64_t n = 0;
  if (raw.empty()) return -1;
  if (*p == '{') ForMembers(p, e, [&](const char*, const char*, const char*, const char*) { return ++n, true; });
  else if (*p == '[') ForItems(p, e, [&](int64_t, const char*, const char*) { return ++n, true; });
  else return -1;
  return n;
}

bool TopKeys(std::string_view rec, std::vector<string>& keys, std::unordered_set<string>& seen, size_t max) {
  const char* e = rec.data() + rec.size();
  const char* p = SkipWs(SkipBom(rec.data(), e), e);
  if (p >= e || *p != '{') return false;
  ForMembers(p, e, [&](const char* ks, const char* ke, const char*, const char*) {
    if (keys.size() >= max) return false;
    string k = Unescape(std::string_view(ks, ke - ks));
    if (seen.insert(k).second) keys.push_back(std::move(k));
    return true;
  });
  return true;
}

string Unescape(std::string_view raw, size_t cap) {
  string out;
  if (raw.size() < 2 || raw[0] != '"') return string(raw);
  std::string_view in = raw;
  if (cap != SIZE_MAX && in.size() > cap + 16) in = in.substr(0, cap + 16);  // (escapes: a little more)
  Reader r{in.data(), in.data() + in.size(), in.data()};
  r.wantWhy = false;
  r.Str(&out);  // (a string cut short: what was read)
  if (out.size() > cap) {
    size_t k = cap;
    while (k > 0 && ((unsigned char)out[k] & 0xC0) == 0x80) k--;  // (not inside a character)
    out.resize(k);
  }
  return out;
}

void Compact(std::string_view raw, string& out, size_t cap) {
  out.clear();
  const char* p = raw.data();
  const char* e = p + raw.size();
  string s;
  while (p < e) {
    if (out.size() >= cap) {
      out += "…";
      return;
    }
    char c = *p;
    if (IsWs(c)) {
      p++;
      continue;
    }
    if (c != '"') {
      out += c;
      p++;
      continue;
    }
    const char* end = SkipStr(p, e);
    if (!end) end = e;
    std::string_view str(p, end - p);
    if (str.find('\\') == std::string_view::npos) out.append(str);
    else {  // decoded, written back as JSON with only the escapes it needs
      s = Unescape(str);
      out += '"';
      for (char ch : s) {
        unsigned char u = (unsigned char)ch;
        if (ch == '"' || ch == '\\') out += '\\', out += ch;
        else if (ch == '\n') out += "\\n";
        else if (ch == '\r') out += "\\r";
        else if (ch == '\t') out += "\\t";
        else if (u < 0x20) {
          char b[8];
          snprintf(b, sizeof b, "\\u%04x", u);
          out += b;
        } else out += ch;
      }
      out += '"';
    }
    p = end;
  }
}

void ValueText(std::string_view raw, string& out, size_t cap) {
  switch (KindOf(raw)) {
    case Kind::Missing: out.clear(); return;
    case Kind::String: out = Unescape(raw, cap); return;
    case Kind::Object:
    case Kind::Array: Compact(raw, out, cap); return;
    default: out.assign(raw.substr(0, std::min(raw.size(), cap)));
  }
}

wstring CellText(std::string_view raw, Kind& kind, size_t maxChars) {
  kind = KindOf(raw);
  switch (kind) {
    case Kind::Missing: return L"";
    case Kind::String: {
      wstring w = Widen(Unescape(raw, maxChars * 4));
      wstring out;
      out.reserve(std::min(w.size(), maxChars + 1));
      for (size_t i = 0; i < w.size(); i++) {
        if (out.size() >= maxChars) {
          out += kEllipsis;
          break;
        }
        wchar_t c = w[i];
        if (c == L'\r') {
          if (i + 1 < w.size() && w[i + 1] == L'\n') continue;
          out += L'↵';
        } else if (c == L'\n') out += L'↵';
        else if (c < 0x20) out += L' ';
        else out += c;
      }
      return out;
    }
    case Kind::Object:
    case Kind::Array: {
      string c;
      Compact(raw, c, 240);
      wstring w = Widen(c);
      if (w.size() <= 80) return w;
      int64_t n = CountMembers(raw);
      if (n < 0) return w.substr(0, 80) + kEllipsis;  // (cut off)
      return kind == Kind::Object ? L"{…" + FormatCount((uint64_t)n) + L" 键}" : L"[…" + FormatCount((uint64_t)n) + L" 项]";
    }
    default: {
      wstring w = Widen(raw.substr(0, std::min(raw.size(), maxChars)));
      return w;
    }
  }
}

string Pretty(std::string_view raw) {
  Kind k = KindOf(raw);
  if (k == Kind::String) return Unescape(raw);
  if (k != Kind::Object && k != Kind::Array) return string(raw);
  texttools::json::Options o;
  o.mode = texttools::json::Mode::Format;
  o.unit = "  ";
  o.eol = "\r\n";
  texttools::json::Result r;
  if (texttools::json::Process(raw, o, r) && r.ok) return r.out;
  return string(raw);
}

bool MatchAny(std::string_view rec, std::string_view needle) {
  if (needle.empty()) return true;
  // the record as written: no match and nothing escaped (the decoded text is the same) settles it
  string low(rec);
  for (char& c : low)
    if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
  bool escapes = rec.find('\\') != std::string_view::npos;
  if (!escapes && low.find(needle) == string::npos) return false;
  const char* b = low.data();
  const char* p = b;
  const char* e = b + low.size();
  string s;
  while (p < e) {
    char c = *p;
    if (c == '"') {
      const char* end = SkipStr(p, e);
      if (!end) end = e;
      const char* after = SkipWs(end, e);
      bool key = after < e && *after == ':';
      if (!key) {
        std::string_view str(p, end - p);
        if (str.find('\\') == std::string_view::npos) {
          if (str.size() >= 2 && str.substr(1, str.size() - 2).find(needle) != std::string_view::npos) return true;
        } else {
          s = Unescape(str);
          for (char& ch : s)
            if (ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
          if (s.find(needle) != string::npos) return true;
        }
      }
      p = end;
      continue;
    }
    if (c == '-' || IsDigit(c) || (c >= 'a' && c <= 'z')) {  // a number, true, false, null
      const char* q = p;
      while (q < e && !IsEnd(*q) && *q != ':' && *q != '"') q++;
      if (std::string_view(p, q - p).find(needle) != std::string_view::npos) return true;
      p = q;
      continue;
    }
    p++;
  }
  return false;
}
}  // namespace jsonl
