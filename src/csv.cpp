#include "csv.h"

#include <array>
#include <cmath>
#include <unordered_set>

#include "editor.h"
#include "hugedoc.h"
#include "languages.h"
#include "workbench.h"

namespace csv {
namespace {
constexpr size_t kSample = 64 * 1024;    // bytes looked at to detect the delimiter
constexpr size_t kChunk = 4u << 20;      // file reads while scanning
constexpr size_t kMaxRecord = 1u << 20;  // bytes of one record decoded for display at most
constexpr size_t kCellChars = 1000;      // characters of a cell kept for display
constexpr size_t kCacheRows = 4000;      // decoded rows kept
constexpr size_t kKeyBytes = 48;         // bytes of a text sort key compared
// JSONL
constexpr size_t kMaxJson = 16u << 20;   // bytes of a record read at most (longer ones are flagged)
constexpr uint64_t kKeySample = 2000;    // records the columns are found in
constexpr size_t kMaxKeys = 64;          // columns found at most
constexpr size_t kJsonCellChars = 300;   // characters of a cell kept for display

HANDLE OpenShared(const wstring& path) {
  // shared for writing and deleting: other programs keep working on the file while it is shown
  return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
}

bool ReadAt(HANDLE h, uint64_t off, void* buf, DWORD n, DWORD& got) {
  OVERLAPPED ov{};
  ov.Offset = (DWORD)off;
  ov.OffsetHigh = (DWORD)(off >> 32);
  got = 0;
  if (ReadFile(h, buf, n, &got, &ov)) return true;
  return GetLastError() == ERROR_HANDLE_EOF;
}

// lead bytes of a double-byte code page (their trail bytes may equal '|' or other ASCII); null: none
const bool* LeadBytes(UINT cp) {
  CPINFO ci{};
  if (cp == CP_UTF8 || !GetCPInfo(cp, &ci) || ci.MaxCharSize < 2) return nullptr;
  static std::mutex mu;
  static std::map<UINT, std::unique_ptr<std::array<bool, 256>>> tabs;
  std::lock_guard lock(mu);
  auto& t = tabs[cp];
  if (!t) {
    t = std::make_unique<std::array<bool, 256>>();
    for (int b = 0; b < 256; b++)
      (*t)[b] = (cp == 936 || cp == 54936) ? (b >= 0x81 && b <= 0xFE) : IsDBCSLeadByteEx(cp, (BYTE)b) != 0;
  }
  return t->data();
}

// The record reader's state machine, over 1- or 2-byte units, resumable across chunks.
struct Scanner {
  uint32_t delim = ',';
  const bool* lead = nullptr;
  int unit = 1;
  bool be = false;
  bool inQ = false, qEnd = false, fStart = true, trail = false, content = false;
  uint32_t fields = 1;
  uint64_t lines = 0;  // line breaks passed

  // row(end, fields, empty): a record ended (end: the offset after its line break)
  template <class F>
  void Feed(const uint8_t* p, size_t n, uint64_t at, F&& row) {
    for (size_t i = 0; i + unit <= n; i += unit) {
      uint32_t c = unit == 1 ? p[i] : be ? ((uint32_t)p[i] << 8 | p[i + 1]) : (p[i] | (uint32_t)p[i + 1] << 8);
      if (trail) {
        trail = false;
        continue;
      }
      if (inQ) {
        if (!qEnd) {
          if (c == '"') qEnd = true;
          else if (c == '\n') lines++;
          else if (lead && lead[c & 255] && c < 256) trail = true;
          continue;
        }
        qEnd = false;
        if (c == '"') continue;  // "" inside quotes
        inQ = false;             // that quote closed the field: c is outside again
      }
      if (c == delim) {
        fields++;
        fStart = content = true;
        continue;
      }
      if (c == '\n') {
        lines++;
        row(at + i + unit, fields, !content);
        fields = 1;
        fStart = true;
        content = false;
        continue;
      }
      if (c == '\r') continue;
      content = true;
      if (c == '"' && fStart) {
        inQ = true;
        fStart = false;
        continue;
      }
      fStart = false;
      if (lead && c < 256 && lead[c]) trail = true;
    }
  }
  template <class F>
  void Finish(uint64_t end, F&& row) {
    if (content || inQ || fields > 1) row(end, fields, false);
  }
};

void LowerAscii(string& s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
}

// display text of a field: line breaks as ↵, other control characters as spaces, long text cut
wstring Display(const string& f) {
  wstring w = Widen(f.size() > kCellChars * 4 ? std::string_view(f).substr(0, kCellChars * 4) : std::string_view(f));
  wstring out;
  out.reserve(std::min(w.size(), kCellChars + 1));
  for (size_t i = 0; i < w.size(); i++) {
    wchar_t c = w[i];
    if (out.size() >= kCellChars) {
      out += L'…';
      break;
    }
    if (c == L'\r') {
      if (i + 1 < w.size() && w[i + 1] == L'\n') continue;
      out += L'↵';
    } else if (c == L'\n') out += L'↵';
    else if (c < 0x20) out += L' ';
    else out += c;
  }
  return out;
}

// the field at index k of a record (UTF-8), unquoted; false: the record has fewer fields
bool FieldOf(std::string_view rec, char delim, uint32_t k, string& out) {
  out.clear();
  while (!rec.empty() && (rec.back() == '\n' || rec.back() == '\r')) rec.remove_suffix(1);
  uint32_t idx = 0;
  bool inQ = false, start = true;
  for (size_t i = 0; i < rec.size(); i++) {
    char c = rec[i];
    if (inQ) {
      if (c == '"') {
        if (i + 1 < rec.size() && rec[i + 1] == '"') {
          if (idx == k) out += '"';
          i++;
        } else inQ = false;
      } else if (idx == k) out += c;
      continue;
    }
    if (c == delim) {
      if (idx == k) return true;
      idx++;
      start = true;
      continue;
    }
    if (c == '"' && start) {
      inQ = true;
      start = false;
      continue;
    }
    start = false;
    if (idx == k) out += c;
  }
  return idx >= k;
}
}  // namespace

// ---------------------------------------------------------------- documents
Opts& OptsOf(Doc* d) {
  if (!d->csvOpts) d->csvOpts = std::make_shared<Opts>();
  return *d->csvOpts;
}

bool IsCsvLang(const Lang* l) { return l && (!wcscmp(l->id, L"csv") || !wcscmp(l->id, L"tsv")); }

bool IsCsvDoc(const Doc* d) {
  return d && (d->kind == DocKind::Text || d->kind == DocKind::Huge) && !d->binary && IsCsvLang(d->lang);
}

bool IsJsonlLang(const Lang* l) { return l && !wcscmp(l->id, L"jsonl"); }

bool IsJsonlDoc(const Doc* d) {
  return d && (d->kind == DocKind::Text || d->kind == DocKind::Huge) && !d->binary && IsJsonlLang(d->lang);
}

bool IsTableSource(const Doc* d) { return IsCsvDoc(d) || IsJsonlDoc(d); }

int64_t JsonlRecordAt(const Sci& s, Doc* d, int64_t line) {
  constexpr int64_t kStep = 4096;
  Opts& o = OptsOf(d);
  if (o.blankVer != d->version + (uint64_t)d->sdoc * 7) {
    o.blankVer = d->version + (uint64_t)d->sdoc * 7;
    o.blankCk.assign(1, 0);
  }
  int64_t lines = (int64_t)s(SCI_GETLINECOUNT);
  line = std::clamp<int64_t>(line, 0, std::max<int64_t>(0, lines - 1));
  auto blank = [&](int64_t l) { return s(SCI_GETLINEINDENTPOSITION, l) >= s(SCI_GETLINEENDPOSITION, l); };
  // checkpoints (blank lines before line k * kStep) as far as needed, then the lines after the last one
  while ((int64_t)(o.blankCk.size() - 1) * kStep + kStep <= line) {
    int64_t from = (int64_t)(o.blankCk.size() - 1) * kStep;
    uint32_t n = o.blankCk.back();
    for (int64_t l = from; l < from + kStep; l++) n += blank(l);
    o.blankCk.push_back(n);
  }
  int64_t ck = line / kStep;
  int64_t n = o.blankCk[(size_t)ck];
  for (int64_t l = ck * kStep; l < line; l++) n += blank(l);
  return blank(line) ? -1 : line - n;
}

wstring DelimName(char c) {
  switch (c) {
    case ',': return L"逗号 (,)";
    case '\t': return L"制表符 (Tab)";
    case ';': return L"分号 (;)";
    case '|': return L"竖线 (|)";
  }
  return L"“" + Widen(string(1, c)) + L"”";
}

wstring DelimShort(char c) {
  switch (c) {
    case ',': return L"逗号";
    case '\t': return L"制表符";
    case ';': return L"分号";
    case '|': return L"竖线";
  }
  return L"“" + Widen(string(1, c)) + L"”";
}

char DetectDelimiter(std::string_view s, const wstring& ext) {
  if (s.size() >= 3 && (uint8_t)s[0] == 0xEF && (uint8_t)s[1] == 0xBB && (uint8_t)s[2] == 0xBF) s.remove_prefix(3);
  char pref = ext == L"tsv" || ext == L"tab" ? '\t' : ext == L"psv" ? '|' : ',';
  const char cands[] = {pref, ',', '\t', ';', '|'};
  char best = pref;
  double bestScore = 0;
  for (char d : cands) {
    // field counts of the first records (a record cut by the end of the sample is left out)
    Scanner sc;
    sc.delim = (uint8_t)d;
    std::vector<uint32_t> counts;
    sc.Feed((const uint8_t*)s.data(), s.size(), 0, [&](uint64_t, uint32_t f, bool empty) {
      if (!empty && counts.size() < 50) counts.push_back(f);
    });
    if (counts.empty()) sc.Finish(s.size(), [&](uint64_t, uint32_t f, bool) { counts.push_back(f); });
    if (counts.empty()) continue;
    std::map<uint32_t, int> freq;
    for (uint32_t c : counts) freq[c]++;
    uint32_t mode = 0;
    int mf = 0;
    for (auto& [c, f] : freq)
      if (c > 1 && f > mf) mode = c, mf = f;
    if (mode < 2) continue;
    double score = 1000.0 * mf / counts.size() + std::min<uint32_t>(mode, 50) + (d == pref ? 5 : 0);
    if (score > bestScore + 0.01) bestScore = score, best = d;
  }
  return best;
}

namespace {
// the first bytes of a document as UTF-8 (a text document's buffer, or a large file read and decoded)
string HeadText(Doc* d, const Sci* view, size_t n) {
  if (d->kind == DocKind::Text && d->sdoc) {
    const Sci& s = view ? *view : HelperSci();
    if (!view) s(SCI_SETDOCPOINTER, 0, d->sdoc);
    sptr_t len = std::min<sptr_t>(s(SCI_GETLENGTH), (sptr_t)n);
    const char* p = (const char*)s(SCI_GETRANGEPOINTER, 0, len);
    string out = p ? string(p, (size_t)len) : string();
    if (!view) s(SCI_SETDOCPOINTER, 0, 0);
    return out;
  }
  if (d->kind == DocKind::Huge && !d->path.empty()) {
    HANDLE h = OpenShared(d->path);
    if (h == INVALID_HANDLE_VALUE) return {};
    string raw(n, 0);
    DWORD got = 0;
    ReadAt(h, 0, raw.data(), (DWORD)n, got);
    CloseHandle(h);
    raw.resize(got);
    TextFormat f = d->huge ? d->huge->fmt : d->fmt;
    if (f.enc == Enc::UTF16LE || f.enc == Enc::UTF16BE) raw.resize(raw.size() & ~size_t(1));
    return ToUtf8(raw.data(), raw.size(), f);
  }
  return {};
}

char DelimiterOf(Doc* d, const Sci* view) {
  Opts& o = OptsOf(d);
  if (o.delim) return o.delim;
  uint64_t key = d->version * 1000003 + d->mtime + (uint64_t)d->sdoc;
  if (o.detVersion != key) {
    o.detVersion = key;
    o.detected = DetectDelimiter(HeadText(d, view, kSample), PathExt(d->path));
  }
  return o.detected;
}

std::vector<EditorGroup*> GroupsShowing(Doc* d) {
  std::vector<EditorGroup*> out;
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (g_wb->Group(i)->Attached() == d) out.push_back(g_wb->Group(i));
  return out;
}

template <class F>
void ForTables(Doc* src, F f) {
  for (auto& d : g_wb->Docs())
    if (d->csvTable && d->source.lock().get() == src) f(*d->csvTable);
}
}  // namespace

char Delimiter(Doc* d) { return DelimiterOf(d, nullptr); }

void SetDelimiter(Doc* src, char c) {
  if (!src) return;
  OptsOf(src).delim = c;
  OptsOf(src).detVersion = UINT64_MAX;
  Restyle(src);
  ForTables(src, [](Table& t) {
    t.resizeOnData = true;  // (other columns: sized again when read)
    t.Refresh(true);
  });
  g_wb->UpdateStatus();
}

void SetHeader(Doc* src, bool on) {
  if (!src) return;
  OptsOf(src).header = on;
  ForTables(src, [](Table& t) { t.Reorder(); });
  g_wb->UpdateStatus();
}

void SplitRecord(std::string_view rec, char delim, std::vector<string>& out, std::vector<size_t>* starts) {
  out.clear();
  if (starts) starts->clear();
  while (!rec.empty() && (rec.back() == '\n' || rec.back() == '\r')) rec.remove_suffix(1);
  string cur;
  bool inQ = false, start = true;
  if (starts) starts->push_back(0);
  for (size_t i = 0; i < rec.size(); i++) {
    char c = rec[i];
    if (inQ) {
      if (c == '"') {
        if (i + 1 < rec.size() && rec[i + 1] == '"') cur += '"', i++;
        else inQ = false;
      } else cur += c;
      continue;
    }
    if (c == delim) {
      out.push_back(std::move(cur));
      cur.clear();
      start = true;
      if (starts) starts->push_back(i + 1);
      continue;
    }
    if (c == '"' && start) {
      inQ = true;
      start = false;
      continue;
    }
    start = false;
    cur += c;
  }
  out.push_back(std::move(cur));
}

bool ParseNumber(std::string_view s, double& v) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  if (!s.empty() && s.back() == '%') s.remove_suffix(1);
  if (s.empty() || s.size() > 64) return false;
  char buf[72];
  size_t n = 0, digits = 0;
  bool comma = false;
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (c == ',') {  // thousands separators: a digit before, three digits after
      if (!digits || i + 3 >= s.size() + 0 || i + 3 > s.size()) return false;
      for (int k = 1; k <= 3; k++)
        if (s[i + k] < '0' || s[i + k] > '9') return false;
      if (i + 4 < s.size() && s[i + 4] >= '0' && s[i + 4] <= '9') return false;
      comma = true;
      continue;
    }
    if (c >= '0' && c <= '9') digits++;
    else if (!(c == '.' || c == '-' || c == '+' || c == 'e' || c == 'E')) return false;
    buf[n++] = c;
  }
  (void)comma;
  if (!digits) return false;
  buf[n] = 0;
  char* end = nullptr;
  v = strtod(buf, &end);
  return end == buf + n && std::isfinite(v);
}

// ---------------------------------------------------------------- the parsed text
struct Data {
  std::shared_ptr<const string> mem;  // the UTF-8 text (a text document's), else the file is read
  wstring path;
  TextFormat fmt;
  uint64_t base = 0, size = 0;  // (the file: where the text starts after a byte-order mark; its size)
  char delim = ',';
  std::vector<uint64_t> starts;  // record r: [starts[r], starts[r + 1])
  std::vector<std::pair<uint64_t, uint32_t>> bad;  // records with another field count than the first (record, count)
  std::vector<uint64_t> lineAt;  // the line record k * kLineStep starts on (0-based)
  uint32_t cols = 0, firstCols = 0;
  // JSONL: bad holds the records that are not one JSON value (count 0) or too long to read (1)
  bool jsonl = false;
  std::vector<string> keys;  // the top-level keys of the first records
  bool nonObject = false;    // some of them are not objects
  size_t maxRecord = kMaxRecord;
  uint64_t Records() const { return starts.empty() ? 0 : starts.size() - 1; }
  bool Utf8() const { return mem || fmt.enc == Enc::UTF8 || fmt.enc == Enc::UTF8BOM; }
  int Unit() const { return !mem && (fmt.enc == Enc::UTF16LE || fmt.enc == Enc::UTF16BE) ? 2 : 1; }
  void Decode(const char* p, size_t n, string& out) const {
    if (Utf8()) {
      out.assign(p, n);
    } else if (Unit() == 2) {
      std::wstring w(n / 2, 0);
      bool be = fmt.enc == Enc::UTF16BE;
      for (size_t i = 0; i < w.size(); i++) {
        uint8_t a = (uint8_t)p[i * 2], b = (uint8_t)p[i * 2 + 1];
        w[i] = (wchar_t)(be ? (a << 8 | b) : (b << 8 | a));
      }
      out = Narrow(w);
    } else {
      out = Narrow(Widen(std::string_view(p, n), fmt.cp));
    }
  }
};

struct Job {
  Table* owner = nullptr;  // (UI thread) cleared when the table goes away
  std::atomic<bool> cancel{false};
  std::atomic<int> phase{0};  // 1 parsing, 2 sorting, 3 filtering
  std::atomic<int> permille{-1};
  // what to do
  bool reparse = false;
  std::shared_ptr<const string> mem;
  wstring path, ext;
  TextFormat fmt;
  char delim = 0;  // 0: detect
  bool header = true;
  bool jsonl = false;
  std::vector<wstring> extra;  // (JSONL) the columns added by hand
  std::vector<Column> cols;    // (JSONL) all columns (found with the records when reparsing)
  std::shared_ptr<const Data> data;  // (not reparsing) the records
  int sortCol = -1, sortDir = 0, filterCol = -1;
  string filter;  // UTF-8, lower-case ASCII
  std::shared_ptr<const std::vector<uint32_t>> perm;  // reusable results (null: to compute)
  std::shared_ptr<const std::vector<bool>> mask;
  bool numeric = false;
  // results
  std::shared_ptr<const std::vector<uint32_t>> order;
  wstring error;
  uint64_t parseMs = 0, orderMs = 0;
};

namespace {
// JSON Lines: a record per line that is not blank (a blank line goes with the next record); each is checked to be
// one JSON value; the first ones' top-level keys are the columns
void ParseJsonl(Job& j) {
  auto d = std::make_shared<Data>();
  d->jsonl = true;
  d->maxRecord = kMaxJson;
  d->mem = j.mem;
  d->path = j.path;
  d->fmt = j.fmt;
  HANDLE h = INVALID_HANDLE_VALUE;
  if (d->mem) d->size = d->mem->size();
  else {
    h = OpenShared(d->path);
    if (h == INVALID_HANDLE_VALUE) {
      j.error = L"无法读取文件: " + LastErrorText();
      return;
    }
    LARGE_INTEGER li{};
    GetFileSizeEx(h, &li);
    d->size = (uint64_t)li.QuadPart;
    char head[4] = {};
    DWORD got = 0;
    ReadAt(h, 0, head, 4, got);
    size_t bom = 0;
    DetectBom(head, got, &bom);
    d->base = bom;
  }
  d->starts.reserve((size_t)std::max<uint64_t>(1024, std::min<uint64_t>(d->size / 200, 64u << 20)));
  d->starts.push_back(d->base);
  d->lineAt.push_back(0);
  uint64_t lines = 0;  // line breaks passed
  std::unordered_set<string> seen;
  string dec;
  bool utf8 = d->Utf8();
  // a line (without its line break, in the file's encoding) that ends at `end` (after its line break)
  auto line = [&](std::string_view raw, bool tooLong, uint64_t end) {
    std::string_view u = raw;
    if (!tooLong && !utf8) {
      d->Decode(raw.data(), raw.size() & (d->Unit() == 2 ? ~size_t(1) : ~size_t(0)), dec);
      u = dec;
    }
    if (!tooLong && jsonl::IsBlank(u)) return;
    uint64_t rec = d->starts.size() - 1;
    if (tooLong) d->bad.push_back({rec, 1u});
    else if (!jsonl::Validate(u)) d->bad.push_back({rec, 0u});
    else if (rec < kKeySample && !jsonl::TopKeys(u, d->keys, seen, kMaxKeys)) d->nonObject = true;
    d->starts.push_back(end);
    if ((d->starts.size() - 1) % kLineStep == 0) d->lineAt.push_back(lines);
  };
  uint64_t total = std::max<uint64_t>(1, d->size - d->base);
  if (d->mem) {
    const char* p = d->mem->data();
    size_t n = d->mem->size(), at = 0, report = 0;
    if (n >= 3 && (uint8_t)p[0] == 0xEF && (uint8_t)p[1] == 0xBB && (uint8_t)p[2] == 0xBF) {
      at = 3;  // (a byte-order mark in the text)
      d->starts[0] = 3;
    }
    while (at < n) {
      if (at - report >= kChunk) {
        report = at;
        if (j.cancel) return;
        j.permille = (int)(at * 1000 / total);
      }
      const char* nl = (const char*)memchr(p + at, '\n', n - at);
      size_t stop = nl ? (size_t)(nl - p) : n;
      if (nl) lines++;
      line(std::string_view(p + at, stop - at), stop - at > kMaxJson, nl ? stop + 1 : n);
      at = nl ? stop + 1 : n;
    }
  } else {
    int unit = d->Unit();
    bool be = d->fmt.enc == Enc::UTF16BE;
    auto findNl = [&](const char* b, size_t from, size_t to) -> size_t {
      if (unit == 1) {
        const char* q = (const char*)memchr(b + from, '\n', to - from);
        return q ? (size_t)(q - b) : string::npos;
      }
      for (size_t k = from; k + 1 < to; k += 2)
        if (be ? (b[k] == 0 && b[k + 1] == '\n') : (b[k] == '\n' && b[k + 1] == 0)) return k;
      return string::npos;
    };
    string buf(kChunk, 0), carry;
    bool carryLong = false;
    uint64_t off = d->base;
    bool ok = true;
    while (off < d->size) {
      if (j.cancel) {
        CloseHandle(h);
        return;
      }
      DWORD want = (DWORD)std::min<uint64_t>(kChunk, d->size - off), got = 0;
      if (!ReadAt(h, off, buf.data(), want, got)) {
        ok = false;
        break;
      }
      if (unit == 2) got &= ~DWORD(1);
      if (!got) break;
      size_t i = 0;
      while (i < got) {
        size_t nl = findNl(buf.data(), i, got);
        size_t segEnd = nl == string::npos ? got : nl;
        if (nl != string::npos && carry.empty() && !carryLong) {  // the whole line is in the buffer
          lines++;
          line(std::string_view(buf.data() + i, nl - i), nl - i > kMaxJson, off + nl + unit);
        } else {
          if (!carryLong) {
            if (carry.size() + (segEnd - i) > kMaxJson) {
              carryLong = true;
              string().swap(carry);
            } else carry.append(buf.data() + i, segEnd - i);
          }
          if (nl == string::npos) break;
          lines++;
          line(carry, carryLong, off + nl + unit);
          carry.clear();
          carryLong = false;
        }
        i = nl + unit;
      }
      off += got;
      j.permille = (int)((off - d->base) * 1000 / total);
    }
    CloseHandle(h);
    if (!ok) {
      j.error = L"读取文件失败: " + LastErrorText();
      return;
    }
    if (!carry.empty() || carryLong) line(carry, carryLong, off);  // (the last line has no line break)
    d->size = off;
  }
  if (d->starts.size() == 1) d->starts.clear();  // no records
  d->starts.shrink_to_fit();
  d->bad.shrink_to_fit();
  j.data = std::move(d);
}

// a JSONL table's columns: the keys found, the whole value for records that are not objects, the paths added
std::vector<Column> MakeColumns(const Data& d, const std::vector<wstring>& extra) {
  std::vector<Column> cols;
  for (auto& k : d.keys) {
    Column c;
    c.name = Widen(k);
    c.path.push_back({k, -1});
    cols.push_back(std::move(c));
  }
  if (d.nonObject || d.keys.empty()) cols.push_back({L"值", {}, false});
  for (auto& x : extra) {
    Column c;
    if (!jsonl::ParsePath(x, c.path)) continue;
    bool dup = false;
    for (auto& o : cols) dup |= o.path == c.path;
    if (dup) continue;
    c.name = jsonl::PathText(c.path, false);
    c.user = true;
    cols.push_back(std::move(c));
  }
  return cols;
}

// a JSONL record's value in a column: its text (ValueText) and what it is
void JsonField(std::string_view rec, const Column& c, string& out, jsonl::Kind& kind, size_t cap) {
  std::string_view raw;
  if (!jsonl::Find(rec, c.path, raw) || (c.path.empty() && raw[0] == '{')) {
    out.clear();
    kind = jsonl::Kind::Missing;
    return;
  }
  kind = jsonl::KindOf(raw);
  jsonl::ValueText(raw, out, cap);
}

void Parse(Job& j) {
  if (j.jsonl) return ParseJsonl(j);
  auto d = std::make_shared<Data>();
  d->mem = j.mem;
  d->path = j.path;
  d->fmt = j.fmt;
  Scanner sc;
  HANDLE h = INVALID_HANDLE_VALUE;
  string head;
  if (d->mem) {
    head = d->mem->substr(0, kSample);
    d->size = d->mem->size();
  } else {
    h = OpenShared(d->path);
    if (h == INVALID_HANDLE_VALUE) {
      j.error = L"无法读取文件: " + LastErrorText();
      return;
    }
    LARGE_INTEGER li{};
    GetFileSizeEx(h, &li);
    d->size = (uint64_t)li.QuadPart;
    string raw(kSample, 0);
    DWORD got = 0;
    ReadAt(h, 0, raw.data(), (DWORD)raw.size(), got);
    raw.resize(got);
    size_t bom = 0;
    DetectBom(raw.data(), raw.size(), &bom);
    d->base = bom;
    if (d->Unit() == 2) raw.resize(bom + ((raw.size() - bom) & ~size_t(1)));
    d->Decode(raw.data() + bom, raw.size() - bom, head);
    if (d->fmt.enc == Enc::ANSI) sc.lead = LeadBytes(d->fmt.cp);
    sc.unit = d->Unit();
    sc.be = d->fmt.enc == Enc::UTF16BE;
  }
  d->delim = j.delim ? j.delim : DetectDelimiter(head, j.ext);
  sc.delim = (uint8_t)d->delim;
  d->starts.reserve(std::max<uint64_t>(1024, d->size / 64));
  d->starts.push_back(d->base);
  d->lineAt.push_back(0);
  uint64_t content = 0;  // records up to the last one that is not empty
  auto row = [&](uint64_t end, uint32_t fields, bool empty) {
    uint64_t rec = d->starts.size() - 1;
    if (!empty) content = rec + 1;
    if (!d->firstCols && !empty) d->firstCols = fields;  // (the first record that is not blank)
    else if (!empty && fields != d->firstCols) d->bad.push_back({rec, fields});
    d->cols = std::max(d->cols, fields);
    d->starts.push_back(end);
    if ((d->starts.size() - 1) % kLineStep == 0) d->lineAt.push_back(sc.lines);
  };
  uint64_t total = d->size - d->base;
  if (d->mem) {
    const uint8_t* p = (const uint8_t*)d->mem->data();
    for (size_t off = 0; off < d->mem->size(); off += kChunk) {
      if (j.cancel) return;
      size_t n = std::min(kChunk, d->mem->size() - off);
      sc.Feed(p + off, n, off, row);
      j.permille = total ? (int)((off + n) * 1000 / total) : 1000;
    }
  } else {
    string buf(kChunk, 0);
    uint64_t off = d->base;
    bool ok = true;
    while (off < d->size) {
      if (j.cancel) {
        CloseHandle(h);
        return;
      }
      DWORD want = (DWORD)std::min<uint64_t>(kChunk, d->size - off), got = 0;
      if (!ReadAt(h, off, buf.data(), want, got)) {
        ok = false;
        break;
      }
      if (!got) break;
      if (sc.unit == 2) got &= ~DWORD(1);
      if (!got) break;
      sc.Feed((const uint8_t*)buf.data(), got, off, row);
      off += got;
      j.permille = total ? (int)((off - d->base) * 1000 / total) : 1000;
    }
    CloseHandle(h);
    if (!ok) {
      j.error = L"读取文件失败: " + LastErrorText();
      return;
    }
    d->size = off;  // (a file that shrank meanwhile: what was read)
  }
  sc.Finish(d->size, row);
  d->starts.resize((size_t)content + 1);  // (blank lines at the end are no rows)
  if (!content) d->starts.clear();         // no records
  d->starts.shrink_to_fit();
  d->bad.shrink_to_fit();
  j.data = std::move(d);
}

// Calls f(index, utf8) for the records [from, Records()), in order. False: cancelled or unreadable.
template <class F>
bool ForRecords(const Data& d, uint64_t from, Job& j, F&& f) {
  uint64_t n = d.Records();
  string u;
  if (d.mem) {
    for (uint64_t r = from; r < n; r++) {
      if ((r & 0x3FFF) == 0) {
        if (j.cancel) return false;
        j.permille = (int)(r * 1000 / std::max<uint64_t>(1, n));
      }
      f(r, std::string_view(d.mem->data() + d.starts[r], (size_t)(d.starts[r + 1] - d.starts[r])));
    }
    return true;
  }
  HANDLE h = OpenShared(d.path);
  if (h == INVALID_HANDLE_VALUE) return false;
  string win;
  uint64_t winAt = 0;
  bool ok = true;
  for (uint64_t r = from; r < n && ok; r++) {
    if ((r & 0x3FFF) == 0) {
      if (j.cancel) {
        ok = false;
        break;
      }
      j.permille = (int)(r * 1000 / std::max<uint64_t>(1, n));
    }
    uint64_t a = d.starts[r], b = std::min(d.starts[r + 1], a + d.maxRecord);
    if (a < winAt || b > winAt + win.size()) {  // the next window from this record on
      size_t want = (size_t)std::min<uint64_t>(std::max<uint64_t>(kChunk, b - a), d.size > a ? d.size - a : 0);
      win.resize(want);
      DWORD got = 0;
      if (!ReadAt(h, a, win.data(), (DWORD)want, got)) ok = false;
      win.resize(got);
      winAt = a;
      if (b > winAt + win.size()) b = winAt + win.size();
    }
    size_t len = (size_t)(b - a);
    if (d.Unit() == 2) len &= ~size_t(1);
    d.Decode(win.data() + (a - winAt), len, u);
    f(r, std::string_view(u));
  }
  CloseHandle(h);
  return ok;
}

void Order(Job& j) {
  const Data& d = *j.data;
  uint64_t first = j.header && d.Records() > 0 ? 1 : 0;
  uint64_t n = d.Records() - first;
  bool needPerm = j.sortDir != 0 && j.sortCol >= 0 && !j.perm;
  bool needMask = !j.filter.empty() && !j.mask;
  if (!j.sortDir) j.perm.reset();
  if (j.filter.empty()) j.mask.reset();
  if (n > UINT32_MAX) {
    j.error = L"行数过多，无法排序或筛选。";
    return;
  }
  if (needPerm || needMask) {
    struct Key {
      double num;
      uint32_t off;
      uint16_t len;
      uint8_t cls;  // 0 number, 1 text, 2 empty
    };
    std::vector<Key> keys;
    string arena;
    std::vector<bool> mask;
    if (needPerm) keys.resize((size_t)n);
    if (needMask) mask.assign((size_t)n, false);
    uint64_t numbers = 0, nonEmpty = 0;
    string field, low;
    std::vector<string> fields;
    const string& needle = j.filter;
    j.phase = needPerm ? 2 : 3;
    const Column* sortCol = d.jsonl && needPerm && (size_t)j.sortCol < j.cols.size() ? &j.cols[(size_t)j.sortCol] : nullptr;
    const Column* filterCol = d.jsonl && needMask && j.filterCol >= 0 && (size_t)j.filterCol < j.cols.size()
                                  ? &j.cols[(size_t)j.filterCol] : nullptr;
    if (d.jsonl && needPerm && !sortCol) needPerm = false, j.perm.reset();
    if (d.jsonl && needMask && j.filterCol >= 0 && !filterCol) needMask = false, j.mask.reset();
    if (!needPerm) keys.clear();
    jsonl::Kind kind = jsonl::Kind::Missing;
    bool ok = ForRecords(d, first, j, [&](uint64_t r, std::string_view rec) {
      size_t i = (size_t)(r - first);
      if (needPerm) {
        bool blankJson = false;
        if (sortCol) {
          JsonField(rec, *sortCol, field, kind, 72);
          blankJson = kind == jsonl::Kind::Missing || kind == jsonl::Kind::Null;
        } else FieldOf(rec, d.delim, (uint32_t)j.sortCol, field);
        Key& k = keys[i];
        k.num = 0;
        k.off = 0;
        k.len = 0;
        bool blank = blankJson || field.find_first_not_of(" \t") == string::npos;
        if (blank) k.cls = 2;
        else {
          nonEmpty++;
          if (ParseNumber(field, k.num)) numbers++, k.cls = 0;
          else k.cls = 1;
          if (k.cls == 1 || true) {
            if (arena.size() < 3'500'000'000ull) {
              k.off = (uint32_t)arena.size();
              k.len = (uint16_t)std::min(field.size(), kKeyBytes);
              size_t at = arena.size();
              arena.append(field, 0, k.len);
              for (size_t q = at; q < arena.size(); q++)
                if (arena[q] >= 'A' && arena[q] <= 'Z') arena[q] = (char)(arena[q] + 32);
            }
          }
        }
      }
      if (needMask && d.jsonl) {
        if (filterCol) {
          JsonField(rec, *filterCol, field, kind, 1u << 20);
          LowerAscii(field);
          mask[i] = field.find(needle) != string::npos;
        } else mask[i] = jsonl::MatchAny(rec, needle);
      } else if (needMask) {
        if (j.filterCol >= 0) {
          FieldOf(rec, d.delim, (uint32_t)j.filterCol, field);
          LowerAscii(field);
          mask[i] = field.find(needle) != string::npos;
        } else {
          low.assign(rec);
          LowerAscii(low);
          if (low.find(needle) != string::npos) {  // (then the fields: not a match across a delimiter or quotes)
            SplitRecord(rec, d.delim, fields);
            for (auto& f : fields) {
              LowerAscii(f);
              if (f.find(needle) != string::npos) {
                mask[i] = true;
                break;
              }
            }
          }
        }
      }
    });
    if (!ok) {
      if (!j.cancel) j.error = L"读取文件失败: " + LastErrorText();
      return;
    }
    if (needMask) j.mask = std::make_shared<const std::vector<bool>>(std::move(mask));
    if (needPerm) {
      j.phase = 2;
      j.permille = -1;
      // numbers when nearly all values are: the others are compared as text after them
      bool numeric = nonEmpty > 0 && numbers * 10 >= nonEmpty * 9;
      j.numeric = numeric;
      if (!numeric)
        for (auto& k : keys)
          if (k.cls == 0) k.cls = 1;
      auto perm = std::make_shared<std::vector<uint32_t>>((size_t)n);
      for (uint32_t i = 0; i < (uint32_t)n; i++) (*perm)[i] = i;
      bool desc = j.sortDir < 0;
      const char* ar = arena.data();
      std::stable_sort(perm->begin(), perm->end(), [&](uint32_t a, uint32_t b) {
        const Key& x = keys[a];
        const Key& y = keys[b];
        if (x.cls != y.cls) return x.cls < y.cls;  // numbers, then text, then empty cells: in both directions
        int c = 0;
        if (x.cls == 0) c = x.num < y.num ? -1 : x.num > y.num ? 1 : 0;
        else if (x.cls == 1) {
          c = memcmp(ar + x.off, ar + y.off, std::min(x.len, y.len));
          if (!c) c = (int)x.len - (int)y.len;
        }
        return desc ? c > 0 : c < 0;
      });
      if (j.cancel) return;
      j.perm = std::move(perm);
    }
  } else if (j.perm && j.sortDir) {
    // (reused: the numeric flag came with it)
  }
  if (j.cancel) return;
  if (!j.perm && !j.mask) {
    j.order.reset();
    return;
  }
  auto order = std::make_shared<std::vector<uint32_t>>();
  const std::vector<bool>* m = j.mask.get();
  if (m) {
    size_t cnt = 0;
    for (bool b : *m) cnt += b;
    order->reserve(cnt);
  } else order->reserve((size_t)n);
  if (j.perm) {
    for (uint32_t r : *j.perm)
      if (!m || (*m)[r]) order->push_back(r);
  } else {
    for (uint32_t r = 0; r < (uint32_t)n; r++)
      if ((*m)[r]) order->push_back(r);
  }
  j.order = std::move(order);
}

void Run(Job& j) {
  uint64_t t0 = NowMs();
  if (j.reparse) {
    j.phase = 1;
    Parse(j);
    j.parseMs = NowMs() - t0;
    if (j.cancel || !j.error.empty()) return;
    if (j.data && j.data->jsonl) j.cols = MakeColumns(*j.data, j.extra);
  }
  uint64_t t1 = NowMs();
  Order(j);
  j.orderMs = NowMs() - t1;
}
}  // namespace

// ---------------------------------------------------------------- table
Table::Table(const DocPtr& s, const ViewMemo* as) : src(s) {
  if (s) {
    srcPath = s->path;
    srcTitle = s->title;
  }
  if (s && as && as->jsonl == IsJsonlDoc(s.get()) && (as->jsonl || (as->delim == OptsOf(s.get()).delim && as->header == OptsOf(s.get()).header))) {
    sortCol_ = as->sortCol, sortDir_ = as->sortDir;
    filter_ = as->filter, filterCol_ = as->filterCol;
    top = as->top, xoff = as->xoff;
    caretRow = as->caretRow, anchorRow = as->anchorRow;
    caretCol = as->caretCol, anchorCol = as->anchorCol;
    widths = as->widths;
  }
  Refresh(true);
}

ViewMemo Table::SaveView() const {
  ViewMemo m;
  m.jsonl = Jsonl();
  if (DocPtr s = src.lock()) m.delim = OptsOf(s.get()).delim;
  m.header = m.jsonl || header_;
  m.sortCol = sortCol_, m.sortDir = sortDir_;
  m.filter = filter_, m.filterCol = filterCol_;
  m.top = top, m.xoff = xoff;
  m.caretRow = caretRow, m.anchorRow = anchorRow;
  m.caretCol = caretCol, m.anchorCol = anchorCol;
  m.widths = widths;
  return m;
}

Table::~Table() {
  if (job_) {
    job_->cancel = true;
    job_->owner = nullptr;
  }
}

void Table::Refresh(bool force) {
  DocPtr s = src.lock();
  if (s && s->loading) {
    pending_ = true;
    return;
  }
  if (!force && !pending_) return;
  pending_ = false;
  Start(true);
}

void Table::Poll() {
  DocPtr s = src.lock();
  if (!s) return;
  if (s->loading) {
    seenLoading_ = true;
    return;
  }
  bool changed = seenLoading_ || s->sdoc != seenSdoc_ || s->version != seenVersion_ || s->huge.get() != seenHuge_ ||
                 (s->kind == DocKind::Huge && s->mtime != seenMtime_) ||
                 (IsTableSource(s.get()) && IsJsonlDoc(s.get()) != fmtJsonl_);  // (the language changed: CSV / JSONL)
  uint64_t now = NowMs();
  if (changed) {
    if (!pending_) changedAt_ = now;
    pending_ = true;
    seenLoading_ = false;
    seenSdoc_ = s->sdoc;
    seenVersion_ = s->version;
    seenHuge_ = s->huge.get();
    seenMtime_ = s->mtime;
    lastChange_ = now;
  }
  // read again once the edits pause (or every 1.5 s while they go on: a followed log)
  if (pending_ && (now - lastChange_ >= 300 || now - changedAt_ >= 1500)) {
    pending_ = false;
    Start(true);
  }
}

void Table::Start(bool reparse) {
  DocPtr s = src.lock();
  auto j = std::make_shared<Job>();
  // (a re-read still running is replaced by this job: it re-reads too, or the table would keep the old rows)
  j->reparse = reparse || !data_ || (job_ && job_->reparse);
  if (j->reparse) {
    if (s) {
      if (s->loading) {
        pending_ = true;
        return;
      }
      seenSdoc_ = s->sdoc;
      seenVersion_ = s->version;
      seenHuge_ = s->huge.get();
      seenMtime_ = s->mtime;
      seenLoading_ = false;
      Opts& o = OptsOf(s.get());
      j->jsonl = IsJsonlDoc(s.get());
      header_ = j->jsonl ? false : o.header;
      extra_ = o.jsonCols;
      j->delim = o.delim;
      j->ext = PathExt(s->path);
      if (s->kind == DocKind::Text && s->sdoc) j->mem = std::make_shared<const string>(DocText(s.get()));
      else if (s->kind == DocKind::Huge && !s->path.empty()) {
        j->path = s->path;
        j->fmt = s->huge ? s->huge->fmt : s->fmt;
      } else {
        error_ = L"此文档无法以表格显示。";
        if (onChange) onChange();
        return;
      }
    } else if (data_ && !data_->mem && !data_->path.empty()) {  // the document was closed: the file again
      j->path = data_->path;
      j->fmt = data_->fmt;
      j->delim = data_->delim;
      j->ext = PathExt(data_->path);
      j->jsonl = data_->jsonl;
    } else {
      return;  // (a closed text document: its last text stays)
    }
    if (data_ && data_->jsonl != j->jsonl) {  // (another format: other columns)
      resizeOnData = true;
      sortCol_ = filterCol_ = -1;
      sortDir_ = 0;
      perm_.reset();
      mask_.reset();
    }
    j->extra = extra_;
    fmtJsonl_ = j->jsonl;
  } else {
    j->data = data_;
    j->jsonl = data_->jsonl;
    j->cols = cols_;
    if (s && !data_->jsonl) header_ = OptsOf(s.get()).header;
  }
  j->header = header_;
  j->sortCol = sortCol_;
  j->sortDir = sortDir_;
  j->filterCol = filterCol_;
  j->filter = Narrow(filter_);
  LowerAscii(j->filter);
  if (!j->reparse && headerOf_ == header_) {  // results still valid for the same records
    if (perm_ && permCol_ == sortCol_ && permDir_ == sortDir_) j->perm = perm_, j->numeric = sortNumeric_;
    if (mask_ && maskText_ == filter_ && maskCol_ == filterCol_) j->mask = mask_;
  }
  if (job_) {
    job_->cancel = true;
    job_->owner = nullptr;
  }
  j->owner = this;
  job_ = j;
  StartJob([j] {
    Run(*j);
    RunOnUI([j] {
      if (j->owner && j->owner->job_ == j) j->owner->Publish(j);
    });
  }, [j] {
    j->error = kNoMemText;
    if (j->owner && j->owner->job_ == j) j->owner->Publish(j);
  });
  if (onChange) onChange();
}

void Table::Publish(const std::shared_ptr<Job>& j) {
  job_.reset();
  if (j->cancel) return;
  if (!j->error.empty()) {
    error_ = j->error;
    if (onChange) onChange();
    return;
  }
  error_.clear();
  // the shown position: the data row under the caret / at the top, found again in the new order
  uint64_t caretData = data_ && caretRow < ViewRows() ? RowAt(caretRow) : UINT64_MAX;
  bool newData = j->reparse;
  if (newData) {
    data_ = j->data;
    gen_++;
    cache_.clear();
    numeric_.clear();
    cols_ = data_->jsonl ? MakeColumns(*data_, extra_) : std::vector<Column>();  // (extra_: also one added meanwhile)
    SetColumns();
    parseMs = j->parseMs;
    if (resizeOnData) widths.clear();
    resizeOnData = false;
  }
  headerOf_ = j->header;
  perm_ = j->perm;
  mask_ = j->mask;
  order_ = j->order;
  sortNumeric_ = j->numeric;
  permCol_ = j->sortCol;
  permDir_ = j->sortDir;
  maskText_ = filter_;
  maskCol_ = filterCol_;
  orderMs = j->orderMs;
  uint64_t rows = ViewRows();
  if (newData) {  // (re-read: the same positions, as far as there are rows)
    caretRow = std::min<uint64_t>(caretRow, rows ? rows - 1 : 0);
    anchorRow = std::min<uint64_t>(anchorRow, rows ? rows - 1 : 0);
    top = std::min<uint64_t>(top, rows ? rows - 1 : 0);
  } else {
    int64_t c = caretData != UINT64_MAX ? ViewOf(caretData) : -1;
    caretRow = anchorRow = c >= 0 ? (uint64_t)c : 0;
    anchorCol = caretCol;
    top = 0;  // (another order: from its start, the caret shown if it is further down)
    revealCaret = c >= 0;
  }
  uint32_t cols = Cols();
  if (caretCol >= cols) caretCol = cols ? cols - 1 : 0;
  if (anchorCol >= cols) anchorCol = caretCol;
  if (gotoRecord != UINT64_MAX && newData) {  // (asked for before the rows were read: 记录 N in the editor)
    uint64_t want = gotoRecord;
    gotoRecord = UINT64_MAX;
    int64_t v = want < DataRows() ? ViewOf(want) : -1;
    if (v >= 0) {
      caretRow = anchorRow = (uint64_t)v;
      revealCaret = true;
    }
  }
  if (onChange) onChange();
}

wstring Table::Busy() const {
  if (!job_) return L"";
  int pm = job_->permille;
  switch (job_->phase.load()) {
    case 1: return pm >= 0 ? Format(L"正在解析 %d%%", pm / 10) : L"正在解析…";
    case 2: return pm >= 0 ? Format(L"正在排序 %d%%", pm / 10) : L"正在排序…";
    case 3: return pm >= 0 ? Format(L"正在筛选 %d%%", pm / 10) : L"正在筛选…";
  }
  return L"正在处理…";
}

double Table::Progress() const {
  if (!job_) return -1;
  int pm = job_->permille;
  return pm < 0 ? -1 : pm / 1000.0;
}

uint64_t Table::Records() const { return data_ ? data_->Records() : 0; }
uint32_t Table::Cols() const {
  if (!data_) return 0;
  return data_->jsonl ? std::max<uint32_t>((uint32_t)cols_.size(), 1) : std::max<uint32_t>(data_->cols, 1);
}
bool Table::Jsonl() const { return data_ ? data_->jsonl : fmtJsonl_; }
bool Table::Header() const { return headerOf_ && Records() > 0; }
char Table::Delim() const { return data_ ? data_->delim : ','; }
uint32_t Table::FirstCols() const { return data_ ? data_->firstCols : 0; }
size_t Table::BadCount() const { return data_ ? data_->bad.size() : 0; }
uint64_t Table::DataRows() const {
  uint64_t n = Records();
  return Header() ? n - 1 : n;
}
uint64_t Table::ViewRows() const { return order_ ? order_->size() : DataRows(); }
uint64_t Table::RowAt(uint64_t v) const { return order_ ? (v < order_->size() ? (*order_)[(size_t)v] : 0) : v; }

int64_t Table::ViewOf(uint64_t row) const {
  if (!order_) return row < DataRows() ? (int64_t)row : -1;
  for (size_t i = 0; i < order_->size(); i++)
    if ((*order_)[i] == row) return (int64_t)i;
  return -1;
}

wstring Table::EncodingName() const {
  if (!data_) return L"";
  if (data_->mem) {
    DocPtr s = src.lock();
    return s ? EncName(s->fmt) : L"UTF-8";
  }
  return EncName(data_->fmt);
}

int Table::BadFields(uint64_t record) const {
  if (!data_ || data_->bad.empty()) return -1;
  auto it = std::lower_bound(data_->bad.begin(), data_->bad.end(), std::make_pair(record, 0u));
  return it != data_->bad.end() && it->first == record ? (int)it->second : -1;
}

bool Table::ReadRecord(uint64_t record, string& utf8, HANDLE* file) {
  utf8.clear();
  if (!data_ || record >= data_->Records()) return false;
  const Data& d = *data_;
  uint64_t a = d.starts[record], b = std::min(d.starts[record + 1], a + d.maxRecord);
  auto trim = [&] {  // (JSONL: a record is its line, without the line break)
    if (d.jsonl)
      while (!utf8.empty() && (utf8.back() == '\n' || utf8.back() == '\r')) utf8.pop_back();
  };
  if (d.mem) {
    utf8.assign(d.mem->data() + a, (size_t)(b - a));
    trim();
    return true;
  }
  HANDLE h = file && *file != INVALID_HANDLE_VALUE ? *file : OpenShared(d.path);
  if (h == INVALID_HANDLE_VALUE) return false;
  if (file) *file = h;
  string raw((size_t)(b - a), 0);
  DWORD got = 0;
  bool ok = ReadAt(h, a, raw.data(), (DWORD)raw.size(), got);
  if (!file) CloseHandle(h);
  raw.resize(got);
  if (d.Unit() == 2) raw.resize(raw.size() & ~size_t(1));
  d.Decode(raw.data(), raw.size(), utf8);
  trim();
  return ok;
}

const std::vector<wstring>& Table::Cells(uint64_t record) {
  auto it = cache_.find(record);
  if (it != cache_.end()) {
    it->second.tick = ++tick_;
    return it->second.cells;
  }
  if (!data_ || record >= Records()) return empty_;
  if (cache_.size() >= kCacheRows) {  // the older half goes
    std::vector<uint64_t> ticks;
    ticks.reserve(cache_.size());
    for (auto& [k, r] : cache_) ticks.push_back(r.tick);
    std::nth_element(ticks.begin(), ticks.begin() + ticks.size() / 2, ticks.end());
    uint64_t cut = ticks[ticks.size() / 2];
    for (auto i = cache_.begin(); i != cache_.end();)
      i = i->second.tick < cut ? cache_.erase(i) : std::next(i);
  }
  string u;
  ReadRecord(record, u);
  Row& r = cache_[record];
  r.tick = ++tick_;
  MakeRow(u, record, r);
  return r.cells;
}

void Table::MakeRow(const string& u, uint64_t record, Row& r) {
  r.cells.clear();
  r.kinds.clear();
  if (!data_->jsonl) {
    std::vector<string> f;
    SplitRecord(u, data_->delim, f);
    r.cells.reserve(f.size());
    for (auto& s : f) r.cells.push_back(Display(s));
    return;
  }
  size_t n = cols_.size();
  std::vector<std::string_view> raws;
  jsonl::FindAll(u, colPaths_, raws);
  r.cells.resize(n);
  r.kinds.resize(n);
  bool any = false;
  for (size_t i = 0; i < n; i++) {
    std::string_view raw = raws[i];
    if (cols_[i].path.empty() && !raw.empty() && raw[0] == '{') raw = {};  // (the whole value: not of objects)
    jsonl::Kind k;
    r.cells[i] = jsonl::CellText(raw, k, kJsonCellChars);
    r.kinds[i] = (uint8_t)k;
    any |= k != jsonl::Kind::Missing && !cols_[i].path.empty();
  }
  if (!any && n && BadFields(record) >= 0) {  // (no member found in a line that is not JSON: the line as it is)
    std::string_view t(u);
    while (!t.empty() && (uint8_t)t[0] <= ' ') t.remove_prefix(1);
    std::fill(r.cells.begin(), r.cells.end(), wstring());
    std::fill(r.kinds.begin(), r.kinds.end(), (uint8_t)jsonl::Kind::Missing);
    r.cells[0] = Display(string(t.substr(0, std::min<size_t>(t.size(), kJsonCellChars * 4))));
    r.kinds[0] = (uint8_t)jsonl::Kind::Bad;
  }
}

const std::vector<uint8_t>* Table::Kinds(uint64_t record) const {
  auto it = cache_.find(record);
  return it != cache_.end() && !it->second.kinds.empty() ? &it->second.kinds : nullptr;
}

void Table::Prefetch(uint64_t firstView, uint64_t lastView) {
  if (!data_ || data_->mem) return;  // (the text in memory: decoded as drawn)
  HANDLE h = INVALID_HANDLE_VALUE;
  uint64_t rows = ViewRows();
  string u;
  for (uint64_t v = firstView; v <= lastView && v < rows; v++) {
    uint64_t rec = RecordOf(RowAt(v));
    if (cache_.count(rec)) continue;
    if (cache_.size() >= kCacheRows) break;  // (Cells makes room)
    if (!ReadRecord(rec, u, &h) && h == INVALID_HANDLE_VALUE) break;
    Row& r = cache_[rec];
    r.tick = ++tick_;
    MakeRow(u, rec, r);
  }
  if (Header() && !cache_.count(0)) Cells(0);
  if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

string Table::RawField(uint64_t record, uint32_t col, size_t cap) {
  string u, out;
  if (!ReadRecord(record, u)) return out;
  if (Jsonl()) {
    jsonl::Kind k;
    if (col < cols_.size()) JsonField(u, cols_[col], out, k, cap);
    return out;
  }
  FieldOf(u, Delim(), col, out);
  return out;
}

void Table::FieldTexts(uint64_t record, std::vector<string>& out, HANDLE* file) {
  out.clear();
  string u;
  ReadRecord(record, u, file);
  if (!Jsonl()) return SplitRecord(u, Delim(), out);
  std::vector<std::string_view> raws;
  jsonl::FindAll(u, colPaths_, raws);
  out.resize(cols_.size());
  for (size_t i = 0; i < cols_.size(); i++)
    if (!(cols_[i].path.empty() && !raws[i].empty() && raws[i][0] == '{')) jsonl::ValueText(raws[i], out[i]);
}

void Table::SetColumns() {
  colPaths_.clear();
  for (auto& c : cols_) colPaths_.push_back(&c.path);
}

void Table::ColumnsChanged() {
  SetColumns();
  cache_.clear();
  numeric_.clear();
  uint32_t cols = Cols();
  if (caretCol >= cols) caretCol = cols ? cols - 1 : 0;
  if (anchorCol >= cols) anchorCol = caretCol;
  if (DocPtr s = src.lock()) OptsOf(s.get()).jsonCols = extra_;
  if (onChange) onChange();
}

bool Table::AddColumn(const wstring& text, wstring* err, uint32_t* index) {
  if (!data_ || !data_->jsonl) {
    if (err) *err = L"只有 JSONL 表格可以添加路径列。";
    return false;
  }
  Column c;
  if (!jsonl::ParsePath(text, c.path, err)) return false;
  for (size_t i = 0; i < cols_.size(); i++)
    if (cols_[i].path == c.path) {
      if (index) *index = (uint32_t)i;
      return true;
    }
  c.name = jsonl::PathText(c.path, false);
  c.user = true;
  extra_.push_back(c.name);
  cols_.push_back(std::move(c));
  if (index) *index = (uint32_t)cols_.size() - 1;
  ColumnsChanged();
  return true;
}

bool Table::RemoveColumn(uint32_t col) {
  if (!Jsonl() || col >= cols_.size() || !cols_[col].user) return false;
  wstring name = cols_[col].name;
  extra_.erase(std::remove(extra_.begin(), extra_.end(), name), extra_.end());
  cols_.erase(cols_.begin() + col);
  if (col < widths.size()) widths.erase(widths.begin() + col);
  bool reorder = false;
  auto shift = [&](int& c, bool isSort) {
    if (c == (int)col) {
      c = -1;
      if (isSort) sortDir_ = 0;
      reorder = true;
    } else if (c > (int)col) c--;
  };
  shift(sortCol_, true);
  shift(filterCol_, false);
  if (permCol_ > (int)col) permCol_--;
  else if (permCol_ == (int)col) permCol_ = -1, perm_.reset();
  if (maskCol_ > (int)col) maskCol_--;
  else if (maskCol_ == (int)col) maskCol_ = -2, mask_.reset();
  if (caretCol > col) caretCol--;
  if (anchorCol > col) anchorCol--;
  ColumnsChanged();
  if (reorder) Start(false);
  return true;
}

bool Table::RecordError(uint64_t record, wstring& why, int64_t* line, int64_t* col) {
  int bad = BadFields(record);
  if (!Jsonl() || bad < 0) return false;
  int64_t l = 0, c = 0, len = 0;
  if (line || col) SourcePos(record, 0, l, c, len);  // (bad records: the error's position)
  if (line) *line = l;
  if (col) *col = c;
  if (bad == 1) {
    uint64_t bytes = data_->starts[record + 1] - data_->starts[record];
    why = L"记录过长 (" + FormatSize(bytes) + L")，只读取了前 " + FormatSize(kMaxJson);
    return true;
  }
  string u;
  ReadRecord(record, u);
  size_t pos = 0;
  if (jsonl::Validate(u, &pos, &why)) why = L"(记录已变化)";
  return true;
}

wstring Table::ColumnName(uint32_t col) {
  if (Jsonl()) return col < cols_.size() ? cols_[col].name : Format(L"列 %u", col + 1);
  if (Header()) {
    auto& h = Cells(0);
    if (col < h.size() && !Trim(h[col]).empty()) return h[col];
  }
  return Format(L"列 %u", col + 1);
}

bool Table::Numeric(uint32_t col) {
  if (!data_) return false;
  if (numeric_.size() != Cols()) numeric_.assign(Cols(), -1);
  if (col >= numeric_.size()) return false;
  if (numeric_[col] >= 0) return numeric_[col] == 1;
  // the first rows of the file decide (they are decoded and cached anyway)
  uint64_t first = Header() ? 1 : 0, last = std::min<uint64_t>(Records(), first + 200);
  if (!data_->mem && last > first) Prefetch(0, std::min<uint64_t>(DataRows(), 200) - 1);
  int nums = 0, nonEmpty = 0;
  for (uint64_t r = first; r < last; r++) {
    auto& cells = Cells(r);
    if (col >= cells.size()) continue;
    const wstring& c = cells[col];
    if (auto* k = Kinds(r); k && col < k->size()) {  // (JSONL: null and missing values do not count; nor objects)
      auto kind = (jsonl::Kind)(*k)[col];
      if (kind == jsonl::Kind::Missing || kind == jsonl::Kind::Null) continue;
      if (kind != jsonl::Kind::Number && kind != jsonl::Kind::String) {
        nonEmpty++;
        continue;
      }
    }
    if (Trim(c).empty()) continue;
    nonEmpty++;
    double v;
    if (ParseNumber(Narrow(c), v)) nums++;
  }
  bool num = nonEmpty > 0 && nums * 10 >= nonEmpty * 9;
  numeric_[col] = num ? 1 : 0;
  return num;
}

void Table::Reorder() {
  if (data_) Start(false);
}

void Table::SetSort(int col, int dir) {
  if (col < 0 || dir == 0) col = -1, dir = 0;
  if (col == sortCol_ && dir == sortDir_) return;
  sortCol_ = col;
  sortDir_ = dir;
  if (data_) Start(false);
}

void Table::SetFilter(const wstring& text, int col) {
  if (text == filter_ && col == filterCol_) return;
  filter_ = text;
  filterCol_ = col;
  if (data_) Start(false);
}

bool Table::SourceAt(uint64_t record, size_t off, size_t n, int64_t& line, int64_t& colUnits, int64_t& len) {
  if (!data_ || record >= Records()) return false;
  string u;
  ReadRecord(record, u);
  off = std::min(off, u.size());
  n = std::min(n, u.size() - off);
  size_t nl = u.find('\n', off);
  if (nl != string::npos && off + n > nl) n = nl - off;
  return SourceIn(record, u, off, off + n, line, colUnits, len);
}

bool Table::SourcePos(uint64_t record, uint32_t col, int64_t& line, int64_t& colUnits, int64_t& len) {
  if (!data_ || record >= Records()) return false;
  const Data& d = *data_;
  // within the record (UTF-8): the field's start and end
  string u;
  ReadRecord(record, u);
  size_t fs, fe;
  if (d.jsonl) {  // the value's text in the line; a record that is not valid: the error
    fs = 0;
    while (fs < u.size() && (u[fs] == ' ' || u[fs] == '\t' || u[fs] == '\r' || u[fs] == '\n')) fs++;
    if (fs + 3 <= u.size() && u.compare(fs, 3, "\xEF\xBB\xBF") == 0) fs += 3;
    fe = fs;
    size_t pos = 0;
    std::string_view raw;
    if (BadFields(record) >= 0) {
      if (BadFields(record) == 0 && !jsonl::Validate(u, &pos)) fs = fe = std::min(pos, u.size());
    } else if (col < cols_.size() && jsonl::Find(u, cols_[col].path, raw) &&
               !(cols_[col].path.empty() && raw[0] == '{')) {
      fs = (size_t)(raw.data() - u.data());
      fe = fs + raw.size();
    }
    // (a value never spans lines: up to the line's end)
    size_t nl = u.find('\n', fs);
    if (nl != string::npos && fe > nl) fe = nl;
  } else {
    std::vector<string> f;
    std::vector<size_t> st;
    SplitRecord(u, d.delim, f, &st);
    fs = col < st.size() ? st[col] : u.size();
    fe = col + 1 < st.size() ? st[col + 1] - 1 : u.size();
  }
  while (fe > fs && (u[fe - 1] == '\n' || u[fe - 1] == '\r')) fe--;
  return SourceIn(record, u, fs, fe, line, colUnits, len);
}

bool Table::SourceIn(uint64_t record, const string& u, size_t fs, size_t fe, int64_t& line, int64_t& colUnits,
                     int64_t& len) {
  const Data& d = *data_;
  int unit = d.Unit();
  bool be = d.fmt.enc == Enc::UTF16BE;
  // the bytes from the record's line checkpoint to the record's start: their line breaks
  uint64_t ck = record / kLineStep;
  uint64_t from = d.starts[ck * kLineStep], at = d.starts[record];
  if (ck >= d.lineAt.size()) return false;
  line = (int64_t)d.lineAt[ck];
  auto countLines = [&](const char* p, size_t n) {
    for (size_t i = 0; i + unit <= n; i += unit) {
      uint32_t c = unit == 1 ? (uint8_t)p[i] : be ? ((uint8_t)p[i] << 8 | (uint8_t)p[i + 1]) : ((uint8_t)p[i] | (uint8_t)p[i + 1] << 8);
      if (c == '\n') line++;
    }
  };
  string raw;
  if (d.mem) countLines(d.mem->data() + from, (size_t)(at - from));
  else {
    HANDLE h = OpenShared(d.path);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint64_t pos = from;
    string buf;
    while (pos < at) {
      size_t n = (size_t)std::min<uint64_t>(kChunk, at - pos);
      buf.resize(n);
      DWORD got = 0;
      if (!ReadAt(h, pos, buf.data(), (DWORD)n, got) || !got) break;
      countLines(buf.data(), got);
      pos += got;
    }
    CloseHandle(h);
  }
  // within the record: the field's line and column
  size_t ls = 0;
  for (size_t i = 0; i < fs; i++)
    if (u[i] == '\n') line++, ls = i + 1;
  colUnits = (int64_t)Widen(std::string_view(u).substr(ls, fs - ls)).size() + 1;
  len = (int64_t)Widen(std::string_view(u).substr(fs, fe - fs)).size();
  line += 1;
  return true;
}

// ---------------------------------------------------------------- the editor's CSV text
namespace {
constexpr int kStyleField = 1;  // 1..8: the fields, by column
constexpr int kStyleDelim = 9;
}  // namespace

void SetupEditorStyles(const Sci& s, Doc* d) {
  if (!IsCsvDoc(d) || d->kind != DocKind::Text || d->plain) return;
  static const uint32_t dark[8] = {0xCCCCCC, 0x569CD6, 0xD7BA7D, 0x4EC9B0, 0xC586C0, 0xCE9178, 0xB5CEA8, 0x9CDCFE};
  static const uint32_t light[8] = {0x3B3B3B, 0x0451A5, 0x8A6100, 0x0F7F7F, 0xAF00DB, 0xA31515, 0x098658, 0x5E3BB3};
  const uint32_t* pal = g_theme.dark ? dark : light;
  for (int i = 0; i < 8; i++) s(SCI_STYLESETFORE, kStyleField + i, CR(pal[i]));
  s(SCI_STYLESETFORE, kStyleDelim, CR(g_theme.dark ? 0x808080 : 0x9A9A9A));
  OptsOf(d).styled = 0;
  s(SCI_STARTSTYLING, 0, 0);  // (colour from the start: another language may have styled the text)
}

void StyleNeeded(const Sci& s, Doc* d, intptr_t endPos) {
  if (!IsCsvDoc(d) || d->kind != DocKind::Text || d->plain) return;
  Opts& o = OptsOf(d);
  char delim = DelimiterOf(d, &s);
  sptr_t start = s(SCI_GETENDSTYLED);
  if (o.styled != delim) {
    o.styled = delim;
    start = 0;
  }
  sptr_t line = s(SCI_LINEFROMPOSITION, start);
  start = s(SCI_POSITIONFROMLINE, line);
  sptr_t endLine = s(SCI_LINEFROMPOSITION, endPos);
  sptr_t end = endLine + 1 < s(SCI_GETLINECOUNT) ? s(SCI_POSITIONFROMLINE, endLine + 1) : s(SCI_GETLENGTH);
  if (end <= start) return;
  int state = line > 0 ? (int)s(SCI_GETLINESTATE, line - 1) : 0;
  bool inQ = state & 1, qEnd = false, fStart = !inQ;
  uint32_t field = inQ ? (uint32_t)state >> 1 : 0;
  const char* p = (const char*)s(SCI_GETRANGEPOINTER, start, end - start);
  if (!p) return;
  size_t n = (size_t)(end - start);
  string st(n, (char)kStyleField);
  std::vector<std::pair<sptr_t, int>> lineStates;
  auto fieldStyle = [&] { return (char)(kStyleField + field % 8); };
  for (size_t i = 0; i < n; i++) {
    char c = p[i];
    if (inQ) {
      if (!qEnd) {
        st[i] = fieldStyle();
        if (c == '"') qEnd = true;
        else if (c == '\n') lineStates.push_back({line++, (int)(field << 1 | 1)});
        continue;
      }
      qEnd = false;
      if (c == '"') {
        st[i] = fieldStyle();
        continue;
      }
      inQ = false;
    }
    if (c == delim) {
      st[i] = (char)kStyleDelim;
      field++;
      fStart = true;
      continue;
    }
    if (c == '\n') {
      st[i] = fieldStyle();
      lineStates.push_back({line++, 0});
      field = 0;
      fStart = true;
      continue;
    }
    st[i] = fieldStyle();
    if (c == '\r') continue;
    if (c == '"' && fStart) inQ = true;
    fStart = false;
  }
  for (auto& [l, v] : lineStates)
    if (s(SCI_GETLINESTATE, l) != v) s(SCI_SETLINESTATE, l, v);
  s(SCI_STARTSTYLING, start, 0);
  s(SCI_SETSTYLINGEX, n, (sptr_t)st.data());
}

bool CaretField(const Sci& s, Doc* d, uint32_t& col, wstring& name) {
  if (!IsCsvDoc(d) || d->kind != DocKind::Text || !d->sdoc) return false;
  char delim = DelimiterOf(d, &s);
  sptr_t pos = s(SCI_GETCURRENTPOS), line = s(SCI_LINEFROMPOSITION, pos), ls = s(SCI_POSITIONFROMLINE, line);
  // where the line starts: inside a quoted field of a record that began above (known from the colouring)
  int state = line > 0 && !d->plain && s(SCI_GETENDSTYLED) >= ls ? (int)s(SCI_GETLINESTATE, line - 1) : 0;
  bool inQ = state & 1, qEnd = false, fStart = !inQ;
  uint32_t field = inQ ? (uint32_t)state >> 1 : 0;
  sptr_t from = std::max(ls, pos - 65536);
  const char* p = (const char*)s(SCI_GETRANGEPOINTER, from, pos - from);
  for (sptr_t i = 0; p && i < pos - from; i++) {
    char c = p[i];
    if (inQ) {
      if (!qEnd) {
        if (c == '"') qEnd = true;
        continue;
      }
      qEnd = false;
      if (c == '"') continue;
      inQ = false;
    }
    if (c == delim) field++, fStart = true;
    else if (c == '"' && fStart) inQ = true, fStart = false;
    else if (c != '\r') fStart = false;
  }
  col = field;
  name.clear();
  Opts& o = OptsOf(d);
  if (o.header) {
    if (o.namesVersion != d->version || o.names.empty()) {
      o.namesVersion = d->version;
      o.names.clear();
      string head = HeadText(d, &s, kSample);
      Scanner sc;
      sc.delim = (uint8_t)delim;
      size_t end = head.size();
      bool got = false;
      sc.Feed((const uint8_t*)head.data(), head.size(), 0, [&](uint64_t e, uint32_t, bool) {
        if (!got) end = (size_t)e, got = true;
      });
      std::vector<string> f;
      SplitRecord(std::string_view(head).substr(0, end), delim, f);
      for (auto& x : f) o.names.push_back(Display(x));
    }
    if (col < o.names.size()) name = o.names[col];
  }
  return true;
}

void Restyle(Doc* d) {
  for (EditorGroup* g : GroupsShowing(d)) {
    OptsOf(d).styled = 0;
    g->sci(SCI_STARTSTYLING, 0, 0);
    InvalidateRect(g->sci.hwnd, nullptr, FALSE);
  }
}
}  // namespace csv
