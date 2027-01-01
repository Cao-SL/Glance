#include "logview.h"

#include <condition_variable>
#include <regex>

#include "blame.h"
#include "bookmarks.h"
#include "chrome.h"
#include "commands.h"
#include "editor.h"
#include "gfx.h"
#include "hugedoc.h"
#include "hugeview.h"
#include "languages.h"
#include "notes.h"
#include "settings.h"
#include "textio.h"
#include "workbench.h"

namespace logview {
namespace {

// indicators (per document; their looks per view): 24..28 log colors, 29 a filter view's line number, 30 its matches
constexpr int kIndErr = 24, kIndWarn = 25, kIndDim = 26, kIndInfo = 27, kIndTime = 28, kIndNum = 29, kIndMatch = 30;
constexpr UINT_PTR kTimer = 0x4C4F;  // 'LO'
constexpr uint64_t kReadChunk = 16ull << 20;  // most bytes appended per update
constexpr size_t kHeadSig = 1024, kTailSig = 256;
constexpr uint64_t kMaxFilterLines = 1000000, kMaxFilterBytes = 64ull << 20;
constexpr const char* kSep = "\xE2\x94\x82 ";  // "│ " between a filter view's line number and the line
constexpr size_t kSepLen = 4;

bool HighlightOn() { return settings::GetBool(L"log", L"highlight", true); }
bool AutoFollowOn() { return settings::GetBool(L"log", L"autoFollow", true); }
uint64_t MaxFollowBytes() { return (uint64_t)std::clamp(settings::GetInt(L"log", L"maxFollowMB", 256), 1, 4096) << 20; }

bool IsLogDoc(const Doc* d) {
  return d && ((d->lang && wcscmp(d->lang->id, L"log") == 0) || (!d->path.empty() && PathExt(d->path) == L"log"));
}

bool InDocs(const Doc* d) {
  if (!d || !g_wb) return false;
  for (auto& p : g_wb->Docs())
    if (p.get() == d) return true;
  return false;
}

// The hidden helper view pointed at a document for a while (and back to whatever it showed before).
struct HelperOn {
  Sci& h;
  sptr_t prev;
  explicit HelperOn(intptr_t doc) : h(HelperSci()) {
    prev = h(SCI_GETDOCPOINTER);
    h(SCI_ADDREFDOCUMENT, 0, prev);
    job::OnThrow back([&] { h(SCI_RELEASEDOCUMENT, 0, prev); });
    h(SCI_SETDOCPOINTER, 0, doc);
  }
  ~HelperOn() {
    job::Critical c;
    job::Try([&] { h(SCI_SETDOCPOINTER, 0, prev); });  // (else it stays with this one: whoever needs it sets it anyway)
    h(SCI_RELEASEDOCUMENT, 0, prev);
  }
};

// Appends UTF-8 to a document without an undo step and without moving its save point (no dirty flag, no question,
// no auto-save); a read-only document stays read-only.
void AppendToDoc(intptr_t sdoc, std::string_view u) {
  if (!sdoc || u.empty()) return;
  HelperOn ho(sdoc);
  Sci& h = ho.h;
  bool ro = h(SCI_GETREADONLY) != 0;
  h(SCI_SETREADONLY, 0);
  h(SCI_SETUNDOCOLLECTION, 0);
  h(SCI_SETSTATUS, SC_STATUS_OK);
  h(SCI_APPENDTEXT, u.size(), (sptr_t)u.data());
  const bool noMemory = h(SCI_GETSTATUS) == SC_STATUS_BADALLOC;
  h(SCI_SETSTATUS, SC_STATUS_OK);
  h(SCI_SETUNDOCOLLECTION, 1);
  h(SCI_SETREADONLY, ro);
  if (noMemory) throw std::bad_alloc();
}

sptr_t DocLength(intptr_t sdoc) {
  if (!sdoc) return 0;
  HelperOn ho(sdoc);
  return ho.h(SCI_GETLENGTH);
}

// ---------------------------------------------------------------- decoding of appended bytes
// Bytes at the end of b that do not finish a character in f's encoding (kept for the next read).
size_t IncompleteTail(std::string_view b, const TextFormat& f) {
  size_t n = b.size();
  switch (f.enc) {
    case Enc::UTF8:
    case Enc::UTF8BOM:
      for (size_t k = 1; k <= 3 && k <= n; k++) {
        unsigned char c = (unsigned char)b[n - k];
        if ((c & 0xC0) == 0x80) continue;
        if (c >= 0xC0) {
          size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
          return need > k ? k : 0;
        }
        return 0;
      }
      return 0;
    case Enc::UTF16LE:
    case Enc::UTF16BE: {
      size_t odd = n & 1, m = n - odd;
      if (m >= 2) {
        unsigned char x = (unsigned char)b[m - 2], y = (unsigned char)b[m - 1];
        wchar_t u = f.enc == Enc::UTF16LE ? (wchar_t)(x | (y << 8)) : (wchar_t)((x << 8) | y);
        if (u >= 0xD800 && u <= 0xDBFF) return odd + 2;
      }
      return odd;
    }
    case Enc::ANSI: {
      CPINFO ci{};
      if (!GetCPInfo(f.cp, &ci) || ci.MaxCharSize < 2) return 0;
      size_t i = 0;
      while (i < n) {
        unsigned char c = (unsigned char)b[i];
        if (f.cp == 54936 && c >= 0x81 && c <= 0xFE) {  // GB18030: 2 or 4 bytes
          if (i + 1 >= n) return n - i;
          unsigned char c2 = (unsigned char)b[i + 1];
          if (c2 >= 0x30 && c2 <= 0x39) {
            if (i + 4 > n) return n - i;
            i += 4;
          } else i += 2;
        } else if (f.cp != 54936 && IsDBCSLeadByteEx(f.cp, c)) {
          if (i + 1 >= n) return n - i;
          i += 2;
        } else i++;
      }
      return 0;
    }
  }
  return 0;
}

string WideToUtf8(const wchar_t* p, size_t n) {
  if (!n) return {};
  int len = WideCharToMultiByte(CP_UTF8, 0, p, (int)n, nullptr, 0, nullptr, nullptr);
  string s((size_t)len, 0);
  WideCharToMultiByte(CP_UTF8, 0, p, (int)n, s.data(), len, nullptr, nullptr);
  return s;
}

// Whole characters in f's encoding (no BOM) to UTF-8.
string BytesToUtf8(std::string_view b, const TextFormat& f) {
  switch (f.enc) {
    case Enc::UTF8:
    case Enc::UTF8BOM: return string(b);
    case Enc::UTF16LE:
    case Enc::UTF16BE: {
      size_t n = b.size() / 2;
      std::wstring w(n, 0);
      for (size_t i = 0; i < n; i++) {
        unsigned char x = (unsigned char)b[2 * i], y = (unsigned char)b[2 * i + 1];
        w[i] = f.enc == Enc::UTF16LE ? (wchar_t)(x | (y << 8)) : (wchar_t)((x << 8) | y);
      }
      return WideToUtf8(w.data(), w.size());
    }
    case Enc::ANSI: {
      if (b.empty()) return {};
      int len = MultiByteToWideChar(f.cp, 0, b.data(), (int)b.size(), nullptr, 0);
      std::wstring w((size_t)std::max(len, 0), 0);
      if (len > 0) MultiByteToWideChar(f.cp, 0, b.data(), (int)b.size(), w.data(), len);
      return WideToUtf8(w.data(), w.size());
    }
  }
  return string(b);
}

struct Decoder {
  TextFormat fmt;
  string carry;
  string Feed(std::string_view in) {
    string buf = std::move(carry);
    buf.append(in);
    carry.clear();
    size_t keep = IncompleteTail(buf, fmt);
    if (keep) {
      carry.assign(buf.end() - (ptrdiff_t)keep, buf.end());
      buf.resize(buf.size() - keep);
    }
    return BytesToUtf8(buf, fmt);
  }
};

// ---------------------------------------------------------------- log line colors
enum Lvl : uint8_t { L_None, L_Err, L_Warn, L_Dbg, L_Info };
struct LineClass {
  Lvl lvl = L_None;
  int infoA = -1, infoB = -1;  // the INFO token
  int tsEnd = 0;               // a time stamp at the start: [0, tsEnd)
};

bool Dig(const char* p, int n, int i, int k) {
  for (int j = 0; j < k; j++)
    if (i + j >= n || p[i + j] < '0' || p[i + j] > '9') return false;
  return true;
}

// HH:MM[:SS[.fff]][Z|±hh[:]mm] at i; returns the end, or -1
int ParseTime(const char* p, int n, int i) {
  if (!Dig(p, n, i, 2) || i + 2 >= n || p[i + 2] != ':' || !Dig(p, n, i + 3, 2)) return -1;
  i += 5;
  if (i < n && p[i] == ':' && Dig(p, n, i + 1, 2)) {
    i += 3;
    if (i + 1 < n && (p[i] == '.' || p[i] == ',') && Dig(p, n, i + 1, 1)) {
      i++;
      while (i < n && p[i] >= '0' && p[i] <= '9') i++;
    }
  }
  if (i < n && p[i] == 'Z') i++;
  else if (i < n && (p[i] == '+' || p[i] == '-') && Dig(p, n, i + 1, 2)) {
    int j = i + 3;
    if (j < n && p[j] == ':') j++;
    if (Dig(p, n, j, 2)) i = j + 2;
  }
  return i;
}

int TimestampEnd(const char* p, int n) {
  int i = 0;
  bool br = n > 0 && p[0] == '[';
  if (br) i++;
  bool date = false, time = false;
  auto isSep = [](char c) { return c == '-' || c == '/' || c == '.'; };
  if (Dig(p, n, i, 4) && i + 4 < n && isSep(p[i + 4]) && Dig(p, n, i + 5, 2) && i + 7 < n && p[i + 7] == p[i + 4] &&
      Dig(p, n, i + 8, 2)) {  // 2024-05-01, 2024/05/01, 2024.05.01
    i += 10;
    date = true;
  } else if (Dig(p, n, i, 2) && i + 2 < n && isSep(p[i + 2]) && Dig(p, n, i + 3, 2) && i + 5 < n && p[i + 5] == p[i + 2] &&
             Dig(p, n, i + 6, 4)) {  // 01/05/2024, 05-01-2024
    i += 10;
    date = true;
  } else if (i + 6 < n && isupper((unsigned char)p[i]) && islower((unsigned char)p[i + 1]) &&
             islower((unsigned char)p[i + 2]) && p[i + 3] == ' ' && (p[i + 4] == ' ' || Dig(p, n, i + 4, 1)) &&
             Dig(p, n, i + 5, 1) && p[i + 6] == ' ') {  // syslog: "May  1 12:00:00"
    int t = ParseTime(p, n, i + 7);
    if (t > 0) {
      i = t;
      date = time = true;
    }
  }
  if (date && !time && i < n && (p[i] == 'T' || p[i] == ' ' || p[i] == '_')) {
    int t = ParseTime(p, n, i + 1);
    if (t > 0) i = t, time = true;
  } else if (!date) {
    int t = ParseTime(p, n, i);
    if (t > 0) i = t, time = true;
  }
  if (!date && !time) return 0;
  if (br) {
    if (i < n && p[i] == ']') i++;
    else return i;
  }
  return i;
}

Lvl LevelWord(const char* w, int len) {
  if (len < 3 || len > 8) return L_None;
  char u[9] = {};
  for (int i = 0; i < len; i++) u[i] = (char)toupper((unsigned char)w[i]);
  static const std::pair<const char*, Lvl> words[] = {
      {"ERROR", L_Err},  {"ERR", L_Err},      {"FATAL", L_Err},   {"CRITICAL", L_Err}, {"CRIT", L_Err},
      {"SEVERE", L_Err}, {"PANIC", L_Err},    {"FAILED", L_Err},  {"FAIL", L_Err},     {"EMERG", L_Err},
      {"ALERT", L_Err},  {"WARN", L_Warn},    {"WARNING", L_Warn}, {"DEBUG", L_Dbg},   {"TRACE", L_Dbg},
      {"VERBOSE", L_Dbg}, {"DBG", L_Dbg},     {"FINE", L_Dbg},    {"FINER", L_Dbg},    {"FINEST", L_Dbg},
      {"INFO", L_Info},  {"NOTICE", L_Info},  {"INF", L_Info}};
  for (auto& [s, l] : words)
    if (strcmp(s, u) == 0) return l;
  return L_None;
}

bool IStartsA(const char* p, int n, const char* s) {
  int k = (int)strlen(s);
  if (k > n) return false;
  for (int i = 0; i < k; i++)
    if (tolower((unsigned char)p[i]) != s[i]) return false;
  return true;
}

LineClass Classify(const char* p, int n) {
  LineClass c;
  n = std::min(n, 512);
  c.tsEnd = TimestampEnd(p, n);
  bool force = false;
  {  // stack frames: "\tat com.x.Y(...)", '  File "x.py", line 3', "Caused by: ..."
    int k = 0;
    while (k < n && (p[k] == ' ' || p[k] == '\t')) k++;
    if (k > 0 && (IStartsA(p + k, n - k, "at ") || IStartsA(p + k, n - k, "file \"") || IStartsA(p + k, n - k, "... ")))
      force = true;
    if (IStartsA(p, n, "caused by:")) force = true;
  }
  Lvl first = L_None;
  int i = 0;
  auto alnum = [](unsigned char ch) { return isalnum(ch) || ch == '_' || ch >= 0x80; };
  while (i < n) {
    unsigned char ch = (unsigned char)p[i];
    if (!isalpha(ch)) {
      i++;
      continue;
    }
    int a = i;
    while (i < n && alnum((unsigned char)p[i])) i++;
    if (a > 0 && alnum((unsigned char)p[a - 1])) continue;
    int len = i - a;
    const char* w = p + a;
    if (len >= 9 && memcmp(w + len - 9, "Exception", 9) == 0) {
      force = true;
      continue;
    }
    if (len == 9 && memcmp(w, "Traceback", 9) == 0) {
      force = true;
      continue;
    }
    if (len > 5 && memcmp(w + len - 5, "Error", 5) == 0 && isupper((unsigned char)w[0]) && i < n && p[i] == ':') {
      force = true;  // "ValueError: ...", "TypeError: ..."
      continue;
    }
    if (first != L_None) continue;
    Lvl l = LevelWord(w, len);
    if (l == L_None) continue;
    bool upper = true;
    for (int j = 0; j < len; j++)
      if (islower((unsigned char)w[j])) upper = false;
    bool ok = upper;
    if (!ok) {
      char before = a > 0 ? p[a - 1] : 0, after = i < n ? p[i] : 0;
      ok = before == '[' || before == '<' || before == '(' || before == '|' || after == ':' || after == ']' ||
           after == '>' || after == ')' || after == '|';
      if (!ok && before == '=') {
        for (const char* key : {"level=", "lvl=", "severity=", "loglevel="}) {
          int kl = (int)strlen(key);
          if (a >= kl && IStartsA(p + a - kl, kl, key)) ok = true;
        }
      }
      if (!ok && before == '"' && a >= 9) {  // "level":"info"
        for (const char* key : {"\"level\":\"", "\"level\": \"", "\"severity\":\""}) {
          int kl = (int)strlen(key);
          if (a >= kl && IStartsA(p + a - kl, kl, key)) ok = true;
        }
      }
    }
    if (!ok) continue;
    first = l;
    if (l == L_Info) c.infoA = a, c.infoB = i;
  }
  c.lvl = force ? L_Err : first;
  if (c.lvl != L_Info) c.infoA = c.infoB = -1;
  return c;
}

// ---------------------------------------------------------------- file access (worker threads)
bool ReadAt(HANDLE h, uint64_t off, size_t n, string& out, const std::atomic<bool>* stop = nullptr) {
  out.resize(n);
  size_t got = 0;
  while (got < n) {
    if (stop && *stop) return false;
    OVERLAPPED ov{};
    uint64_t at = off + got;
    ov.Offset = (DWORD)at;
    ov.OffsetHigh = (DWORD)(at >> 32);
    DWORD want = (DWORD)std::min<size_t>(n - got, 4u << 20), r = 0;
    if (!ReadFile(h, out.data() + got, want, &r, &ov)) {
      if (GetLastError() == ERROR_HANDLE_EOF) break;
      out.resize(got);
      return false;
    }
    if (r == 0) break;
    got += r;
  }
  out.resize(got);
  return true;
}

// ---------------------------------------------------------------- follow
struct Result {
  enum Kind { Append, Replace, HugeGrow, HugeReopen, TooBig } kind = Append;
  uint64_t gen = 0, base = 0, newOffset = 0, mtime = 0, fileId = 0;
  string utf8, carry, head, tail;
  TextFormat fmt;
};

struct Follow {
  std::weak_ptr<Doc> doc;
  Doc* raw = nullptr;
  wstring path;
  bool huge = false;
  bool autoMode = false, engaged = false;
  // shared with the worker (mu)
  std::mutex mu;
  std::condition_variable cv;
  bool kick = false, inflight = false, forceReplace = false, suspended = false, sigsKnown = false, grew = false;
  std::atomic<bool> stop{false}, done{false};
  uint64_t gen = 1, offset = 0, fileId = 0, maxBytes = 0;
  uint64_t knownMtime = 0;  // the file's time stamp the document agrees with
  uint64_t lastVerify = 0;  // (worker only) when a same-size change was last read whole
  bool verifyDue = false;   // (worker only) such a change waits for that
  TextFormat fmt;
  string carry, head, tail;
  string docTail;  // the end of the document's text (UTF-8) when rebased: checked against the file once
  job::Thread th;
  // UI thread
  uint64_t appliedSize = 0, appliedMtime = 0;
  TextFormat appliedFmt;
  bool wasDirty = false;
  std::shared_ptr<HugeDoc> pending;  // the file opened again, being indexed (large-file mode)
  std::shared_ptr<Result> pendingResult;
  struct ViewRec {
    bool attached = false, atEnd = false;
    sptr_t parked = -1;  // where following left the caret: scrolling back down with it still there resumes
  };
  std::map<EditorGroup*, ViewRec> views;
  uint64_t updates = 0, bytes = 0, replaces = 0;  // test hook counters
};

std::vector<std::shared_ptr<Follow>> g_follows, g_stopping;
std::vector<std::weak_ptr<Doc>> g_optOut;  // followed by hand and switched off: not followed again by itself
// Dropped documents, freed a little later: once indexed and that seen at an earlier tick (the indexer posts its last
// callback, holding the raw document, right after it says indexed).
struct Grave {
  uint64_t at = 0, indexedSeen = 0;
  std::shared_ptr<HugeDoc> doc;
};
std::vector<Grave> g_graveyard;
bool g_timerOn = false;
wstring g_lastNote;  // test hook: the last message about following

void EnsureTimer();
void FilterSourceGrew(Doc* src, uint64_t before, uint64_t after);
void FilterSourceReplaced(Doc* src);

Follow* FollowOf(const Doc* d) {
  for (auto& f : g_follows)
    if (f->raw == d && !f->doc.expired()) return f.get();
  return nullptr;
}
std::shared_ptr<Follow> FollowPtr(const Doc* d) {
  for (auto& f : g_follows)
    if (f->raw == d && !f->doc.expired()) return f;
  return nullptr;
}

bool OptedOut(const Doc* d) {
  std::erase_if(g_optOut, [](auto& w) { return w.expired(); });
  for (auto& w : g_optOut)
    if (w.lock().get() == d) return true;
  return false;
}

void Bury(std::shared_ptr<HugeDoc> h) {
  if (h) g_graveyard.push_back({NowMs(), 0, std::move(h)});
}

bool HugeClean(const Doc* d) { return d->huge && !d->huge->Edited() && !d->huge->Saving() && !d->huge->Dirty(); }

bool Followable(const Doc* d) {
  if (!d || d->path.empty() || d->loading || d->binary) return false;
  if (d->kind == DocKind::Text) return d->sdoc != 0;
  if (d->kind == DocKind::Huge) return d->huge != nullptr;
  return false;
}

bool Clean(const Doc* d) {
  if (d->dirty) return false;
  if (d->kind == DocKind::Huge) return HugeClean(d);
  return true;
}

uint64_t BaselineOffset(Doc* d) {
  if (d->kind == DocKind::Huge) return d->huge ? d->huge->Size() : d->size;
  if (d->fmt.enc == Enc::UTF8) return (uint64_t)DocLength(d->sdoc);  // exactly what was read (the file may have grown since d->size)
  if (d->fmt.enc == Enc::UTF8BOM) return 3 + (uint64_t)DocLength(d->sdoc);
  return d->size;
}

void WorkerProc(std::shared_ptr<Follow> f);

// The worker starts over from what the document holds now (after a save, a reload or a dirty spell).
void Rebase(Follow& f, Doc* d) {
  string docTail;
  if (d->kind == DocKind::Text && d->sdoc) {
    HelperOn ho(d->sdoc);
    sptr_t len = ho.h(SCI_GETLENGTH), n = std::min<sptr_t>(len, 16384);
    if (const char* p = n ? (const char*)ho.h(SCI_GETRANGEPOINTER, len - n, n) : nullptr) docTail.assign(p, (size_t)n);
  }
  {
    std::lock_guard l(f.mu);
    f.docTail = std::move(docTail);
    f.gen++;
    f.offset = BaselineOffset(d);
    f.fmt = d->fmt;
    f.carry.clear();
    f.head.clear();
    f.tail.clear();
    f.sigsKnown = false;
    f.fileId = 0;
    f.forceReplace = d->diskConflict;  // (the buffer and the file disagree: read it all again)
    f.knownMtime = d->mtime;
    f.suspended = false;
    f.maxBytes = d->kind == DocKind::Huge ? UINT64_MAX : MaxFollowBytes();
    f.kick = true;
    if (f.pending) f.inflight = false;
  }
  if (f.pending) Bury(std::move(f.pending));
  f.pendingResult.reset();
  f.appliedSize = d->size;
  f.appliedMtime = d->mtime;
  f.appliedFmt = d->fmt;
  f.cv.notify_all();
}

bool SameFmt(const TextFormat& a, const TextFormat& b) { return a.enc == b.enc && a.cp == b.cp; }

// Views: caret on the last line (one empty selection; or still where following parked it) with that line in sight
bool TextAtEnd(const Sci& s, sptr_t parked = -1) {
  if (s(SCI_GETSELECTIONS) != 1 || !s(SCI_GETSELECTIONEMPTY)) return false;
  sptr_t lines = s(SCI_GETLINECOUNT), caret = s(SCI_GETCURRENTPOS);
  if (caret != parked && s(SCI_LINEFROMPOSITION, caret) != lines - 1) return false;
  sptr_t vis = s(SCI_VISIBLEFROMDOCLINE, lines - 1) + std::max<sptr_t>(1, s(SCI_WRAPCOUNT, lines - 1)) - 1;
  sptr_t first = s(SCI_GETFIRSTVISIBLELINE), on = std::max<sptr_t>(1, s(SCI_LINESONSCREEN));
  return vis >= first && vis <= first + on;  // (a line partly in sight counts: e.g. a horizontal scroll bar came)
}

bool ShowsText(EditorGroup* g, const Doc* d) { return g && d && g->Attached() == d && g->Current() == d; }
bool ShowsHuge(EditorGroup* g, const Doc* d) {
  return g && d && d->kind == DocKind::Huge && g->Current() == d && g->huge && d->huge && g->huge->GetDoc() == d->huge;
}

sptr_t Parked(EditorGroup* g, const Doc* d) {
  Follow* f = FollowOf(d);
  if (!f) return -1;
  auto it = f->views.find(g);
  return it == f->views.end() ? -1 : it->second.parked;
}

bool CaretOnLastLine(const Sci& s) {
  return s(SCI_LINEFROMPOSITION, s(SCI_GETCURRENTPOS)) == s(SCI_GETLINECOUNT) - 1;
}

bool ViewAtEnd(EditorGroup* g, const Doc* d) {
  if (ShowsText(g, d)) return TextAtEnd(g->sci, Parked(g, d));
  if (ShowsHuge(g, d)) return g->huge->AtEnd();
  return false;
}

void MoveToEnd(EditorGroup* g, Doc* d) {
  if (ShowsText(g, d)) {
    g->sci(SCI_GOTOPOS, g->sci(SCI_GETLENGTH));
    g->sci(SCI_SCROLLCARET);
  } else if (ShowsHuge(g, d)) g->huge->ShowEnd();
}

void StopFollow(const std::shared_ptr<Follow>& f) {
  f->stop = true;
  f->cv.notify_all();
  if (f->pending) Bury(std::move(f->pending));
  std::erase(g_follows, f);
  g_stopping.push_back(f);
  EnsureTimer();
}

std::shared_ptr<Follow> StartFollow(const DocPtr& d, bool autoMode) {
  if (!Followable(d.get())) return nullptr;
  auto f = std::make_shared<Follow>();
  f->doc = d;
  f->raw = d.get();
  f->path = d->path;
  f->huge = d->kind == DocKind::Huge;
  f->autoMode = autoMode;
  f->engaged = !autoMode;
  f->wasDirty = !Clean(d.get());
  Rebase(*f, d.get());
  f->suspended = f->wasDirty;
  f->th = job::Thread([f] { WorkerProc(f); });
  if (!f->th.joinable()) return nullptr;
  g_follows.push_back(f);
  std::erase_if(g_optOut, [&](auto& w) { return w.expired() || w.lock() == d; });
  EnsureTimer();
  return f;
}

// The file's bytes before offset decode to the end of the document's text (docTail). They may not: the file grew
// between its size and its reading when it was loaded, or loading converted bytes. Then it is read again whole.
bool TailAgrees(HANDLE h, uint64_t offset, const TextFormat& fmt, const string& docTail) {
  size_t bom = 0;
  string b4;
  if (!ReadAt(h, 0, (size_t)std::min<uint64_t>(4, offset), b4)) return true;  // (cannot tell)
  DetectBom(b4.data(), b4.size(), &bom);
  if (fmt.enc == Enc::UTF8 || fmt.enc == Enc::ANSI) bom = 0;
  if (offset <= bom) return docTail.empty();
  bool u16 = fmt.enc == Enc::UTF16LE || fmt.enc == Enc::UTF16BE;
  uint64_t start = std::max<uint64_t>(bom, offset > 4096 ? offset - 4096 : 0);
  if (u16 && ((offset - start) & 1)) start++;
  string raw;
  if (!ReadAt(h, start, (size_t)(offset - start), raw) || raw.size() != offset - start) return true;
  size_t from = 0;
  if (start > bom) {  // from after a line end on (a character starts there in every encoding)
    size_t k = string::npos;
    if (u16) {
      for (size_t i = 0; i + 1 < raw.size() && k == string::npos; i += 2)
        if (fmt.enc == Enc::UTF16LE ? raw[i] == '\n' && raw[i + 1] == 0 : raw[i] == 0 && raw[i + 1] == '\n') k = i + 2;
    } else if (size_t p = raw.find('\n'); p != string::npos) k = p + 1;
    if (k == string::npos) return true;  // (one long line)
    from = k;
  }
  Decoder dec{fmt, {}};
  string u = dec.Feed(std::string_view(raw).substr(from));
  if (!dec.carry.empty()) return false;  // (the file ended inside a character when it was read)
  return docTail.size() >= u.size() && docTail.compare(docTail.size() - u.size(), u.size(), u) == 0;
}

// One poll: true with a result to post.
bool Poll(Follow& f, Result& r, bool kicked) {
  uint64_t gen, offset, fileId, maxBytes, knownMtime;
  TextFormat fmt;
  string carry, head, tail, docTail;
  bool sigsKnown, force, huge = f.huge;
  {
    std::lock_guard l(f.mu);
    gen = f.gen, offset = f.offset, fileId = f.fileId, maxBytes = f.maxBytes, knownMtime = f.knownMtime;
    fmt = f.fmt, carry = f.carry, head = f.head, tail = f.tail;
    sigsKnown = f.sigsKnown, force = f.forceReplace;
    if (!sigsKnown && !huge) docTail = f.docTail;
  }
  HANDLE h = CreateFileW(f.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    f.grew = false;
    return false;  // (deleted, or locked for a moment: the next poll looks again)
  }
  ScopeExit closeH([&] { CloseHandle(h); });
  BY_HANDLE_FILE_INFORMATION bi{};
  if (!GetFileInformationByHandle(h, &bi)) return false;
  uint64_t size = ((uint64_t)bi.nFileSizeHigh << 32) | bi.nFileSizeLow;
  uint64_t id = ((((uint64_t)bi.nFileIndexHigh << 32) | bi.nFileIndexLow) ^ ((uint64_t)bi.dwVolumeSerialNumber << 32)) | 1;
  uint64_t mtime = ((uint64_t)bi.ftLastWriteTime.dwHighDateTime << 32) | bi.ftLastWriteTime.dwLowDateTime;
  bool rotated = force || (fileId && id != fileId) || size < offset;
  string buf;
  if (!rotated && !sigsKnown && !huge && !TailAgrees(h, offset, fmt, docTail)) {
    rotated = true;
  } else if (!rotated && !sigsKnown) {  // first look: the bytes the document holds, as they are on disk now
    size_t hn = (size_t)std::min<uint64_t>(kHeadSig, offset), tn = (size_t)std::min<uint64_t>(kTailSig, offset);
    string nh, nt;
    if (!ReadAt(h, 0, hn, nh) || !ReadAt(h, offset - tn, tn, nt) || nh.size() != hn || nt.size() != tn) return false;
    std::lock_guard l(f.mu);
    if (f.gen != gen) return false;
    f.head = head = nh;
    f.tail = tail = nt;
    f.fileId = fileId = id;
    f.sigsKnown = sigsKnown = true;
  } else if (!rotated && (size != offset || kicked || f.verifyDue)) {  // rewritten in place? (the start or the end we hold changed)
    kicked |= f.verifyDue;
    if (!head.empty()) {
      size_t hn = std::min(head.size(), (size_t)std::min<uint64_t>(size, kHeadSig));
      if (!ReadAt(h, 0, hn, buf)) return false;
      if (buf.size() != hn || memcmp(buf.data(), head.data(), hn) != 0) rotated = true;
    }
    if (!rotated && !tail.empty()) {
      if (!ReadAt(h, offset - tail.size(), tail.size(), buf)) return false;
      if (buf != tail) rotated = true;
    }
    // written to without growing (the watcher saw a new time stamp, the first and last bytes are the same): maybe
    // rewritten in the middle. Read again whole (the document only changes if the text differs); for a file of up to
    // 16 MB and at most every 2 s (a writer closing its handle can touch the time stamp after its bytes were read).
    f.verifyDue = false;
    if (!rotated && !huge && size == offset && kicked && mtime != knownMtime && size <= (16ull << 20)) {
      if (NowMs() - f.lastVerify >= 2000) {
        f.lastVerify = NowMs();
        rotated = true;
      } else {
        f.verifyDue = true;  // (looked at again at a later poll)
      }
    }
  }
  r.gen = gen;
  r.base = offset;
  r.mtime = mtime;
  r.fileId = id;
  if (rotated) {
    if (huge) {
      r.kind = Result::HugeReopen;
      r.newOffset = size;
      return true;
    }
    if (size > maxBytes) {
      r.kind = Result::TooBig;
      r.newOffset = size;
      return true;
    }
    string data;
    if (!ReadAt(h, 0, (size_t)size, data, &f.stop)) return false;
    // the encoding: the new file's, unless it says nothing new (no BOM, plain ASCII: keep the document's)
    TextFormat nf = DetectFormat(data.data(), data.size(), false);
    size_t bom = 0;
    DetectBom(data.data(), std::min<size_t>(data.size(), 4), &bom);
    bool ascii = std::all_of(data.begin(), data.end(), [](char c) { return (unsigned char)c < 0x80; });
    if (data.empty() || (bom == 0 && ascii && (fmt.enc == Enc::UTF8 || fmt.enc == Enc::ANSI))) {
      int eol = nf.eol;
      nf = fmt;
      if (!data.empty()) nf.eol = eol;
    }
    if (nf.enc == Enc::UTF8) bom = 0;
    Decoder dec{nf, {}};
    r.kind = Result::Replace;
    r.fmt = nf;
    r.utf8 = dec.Feed(std::string_view(data).substr(std::min(bom, data.size())));
    r.carry = std::move(dec.carry);
    r.newOffset = data.size();
    r.head = data.substr(0, kHeadSig);
    r.tail = data.substr(data.size() - std::min<size_t>(kTailSig, data.size()));
    return true;
  }
  if (size == offset) {
    f.grew = false;
    return false;
  }
  f.grew = true;
  if (huge) {
    r.kind = Result::HugeGrow;
    r.newOffset = size;
    return true;
  }
  if (size > maxBytes) {
    r.kind = Result::TooBig;
    r.newOffset = size;
    return true;
  }
  size_t want = (size_t)std::min<uint64_t>(size - offset, kReadChunk);
  if (!ReadAt(h, offset, want, buf, &f.stop) || buf.empty()) return false;
  Decoder dec{fmt, carry};
  r.kind = Result::Append;
  r.utf8 = dec.Feed(buf);
  r.carry = std::move(dec.carry);
  r.newOffset = offset + buf.size();
  string t = tail + buf;
  r.tail = t.substr(t.size() - std::min<size_t>(kTailSig, t.size()));
  r.head = head.size() < kHeadSig ? (head + buf).substr(0, kHeadSig) : head;
  return true;
}

void Apply(const std::shared_ptr<Follow>& f, const std::shared_ptr<Result>& r);
void ApplyLost(const std::shared_ptr<Follow>& f);
void Release(Follow& f);

void WorkerProc(std::shared_ptr<Follow> f) {
  uint64_t lastPost = 0;
  while (!f->stop) {
    bool kicked;
    {
      std::unique_lock l(f->mu);
      f->cv.wait_for(l, std::chrono::milliseconds(f->grew ? 100 : 250), [&] { return f->stop || f->kick; });
      if (f->stop) break;
      kicked = std::exchange(f->kick, false);
      if (f->inflight || f->suspended) continue;
    }
    uint64_t since = NowMs() - lastPost;
    if (since < 100) {  // at most ~10 updates a second
      std::unique_lock l(f->mu);
      f->cv.wait_for(l, std::chrono::milliseconds(100 - since), [&] { return f->stop.load(); });
      if (f->stop) break;
    }
    const bool read = job::Try([&] {
      auto r = std::make_shared<Result>();
      if (!Poll(*f, *r, kicked)) return;
      std::function<void()> apply = [f, r] {
        if (!job::Try([&] { Apply(f, r); })) ApplyLost(f);
      };
      {
        std::lock_guard l(f->mu);
        if (f->stop || f->gen != r->gen) return;
        f->inflight = true;
      }
      job::OnThrow undo([&] { Release(*f); });
      lastPost = NowMs();
      RunOnUI(std::move(apply));
    });
    if (read) continue;
    std::unique_lock l(f->mu);  // no memory for it: read again in a while
    f->kick |= kicked;
    f->cv.wait_for(l, std::chrono::seconds(1), [&] { return f->stop.load(); });
  }
  f->done = true;
}

void Release(Follow& f) {
  {
    std::lock_guard l(f.mu);
    f.inflight = false;
  }
  f.cv.notify_all();
}

// The views of d that are at the end before a change (to keep them there after it).
std::vector<EditorGroup*> AtEndViews(Follow& f, Doc* d) {
  std::vector<EditorGroup*> v;
  for (int i = 0; i < g_wb->GroupCount(); i++) {
    EditorGroup* g = g_wb->Group(i);
    if (ViewAtEnd(g, d)) v.push_back(g);
  }
  if (f.autoMode && !f.engaged && !v.empty()) f.engaged = true;
  return v;
}

// No memory to put a result in: the document may hold a part of it, so the file is read again whole.
void ApplyLost(const std::shared_ptr<Follow>& f) {
  if (DocPtr d = f->doc.lock(); d && d->kind == DocKind::Text && Clean(d.get())) d->partial = true;
  if (f->pending) Bury(std::move(f->pending));
  f->pendingResult.reset();
  {
    std::lock_guard l(f->mu);
    f->gen++;
    f->forceReplace = f->forceReplace || !f->huge;
    f->inflight = false;
  }
  job::UiNoMemory();
}

void SwapHuge(const std::shared_ptr<Follow>& f, HugeDoc* expect);

void Apply(const std::shared_ptr<Follow>& f, const std::shared_ptr<Result>& r) {
  DocPtr d = f->doc.lock();
  bool current;
  {
    std::lock_guard l(f->mu);
    current = !f->stop && r->gen == f->gen && (r->kind == Result::Replace || r->kind == Result::HugeReopen ||
                                               r->kind == Result::TooBig || r->base == f->offset);
  }
  if (!current || !d || !InDocs(d.get()) || !Followable(d.get()) || !Clean(d.get()) || d->path != f->path ||
      (d->kind == DocKind::Huge) != f->huge) {
    Release(*f);
    return;
  }
  if (r->kind == Result::TooBig) {
    g_lastNote = Format(L"\"%s\" 已超过 %d MB（[log] maxFollowMB），已停止跟随文件末尾。", d->title.c_str(),
                        (int)(MaxFollowBytes() >> 20));
    g_wb->Notify(g_lastNote, 1);
    g_optOut.push_back(d);
    StopFollow(f);
    g_wb->UpdateStatus();
    return;
  }
  if (r->kind == Result::Append) {
    auto atEnd = AtEndViews(*f, d.get());
    uint64_t before = d->version;
    AppendToDoc(d->sdoc, r->utf8);
    if (d->version == before) d->version++;  // (no view showed it: caches keyed by the version see the change)
    uint64_t after = d->version;
    d->size = r->newOffset;
    d->mtime = r->mtime;
    f->appliedSize = d->size;
    f->appliedMtime = d->mtime;
    {
      std::lock_guard l(f->mu);
      f->offset = r->newOffset;
      f->carry = r->carry;
      f->head = r->head;
      f->tail = r->tail;
      f->knownMtime = r->mtime;
    }
    if (f->engaged)
      for (EditorGroup* g : atEnd) MoveToEnd(g, d.get());
    f->updates++;
    f->bytes += r->utf8.size();
    Release(*f);
    FilterSourceGrew(d.get(), before, after);
    return;
  }
  if (r->kind == Result::Replace) {
    bool same = false;  // (read again but nothing changed: the views keep their place)
    if (SameFmt(d->fmt, r->fmt) && d->fmt.eol == r->fmt.eol) {
      HelperOn ho(d->sdoc);
      sptr_t len = ho.h(SCI_GETLENGTH);
      const char* p = (size_t)len == r->utf8.size() ? (const char*)ho.h(SCI_GETCHARACTERPOINTER) : nullptr;
      same = p && memcmp(p, r->utf8.data(), r->utf8.size()) == 0;
    }
    if (same) {
      d->partial = false;
      d->size = r->newOffset;
      d->mtime = r->mtime;
      d->diskConflict = false;
      f->appliedSize = d->size;
      f->appliedMtime = d->mtime;
      {
        std::lock_guard l(f->mu);
        f->offset = r->newOffset;
        f->carry = r->carry;
        f->head = r->head;
        f->tail = r->tail;
        f->fileId = r->fileId;
        f->sigsKnown = true;
        f->forceReplace = false;
        f->knownMtime = r->mtime;
      }
      f->updates++;
      Release(*f);
      return;
    }
    auto atEnd = AtEndViews(*f, d.get());
    struct Kept {  // views not at the end stay where they were (as a reload keeps them)
      EditorGroup* g;
      sptr_t first, pos;
    };
    std::vector<Kept> kept;
    for (int i = 0; i < g_wb->GroupCount(); i++) {
      EditorGroup* g = g_wb->Group(i);
      if (ShowsText(g, d.get()) && std::find(atEnd.begin(), atEnd.end(), g) == atEnd.end())
        kept.push_back({g, g->sci(SCI_GETFIRSTVISIBLELINE), g->sci(SCI_GETCURRENTPOS)});
    }
    diag::TextReplacing(d.get(), r->utf8);
    bookmarks::TextReplacing(d.get(), r->utf8);
    {
      HelperOn ho(d->sdoc);
      Sci& h = ho.h;
      bool ro = h(SCI_GETREADONLY) != 0;
      h(SCI_SETREADONLY, 0);
      h(SCI_SETUNDOCOLLECTION, 0);
      h(SCI_SETSTATUS, SC_STATUS_OK);
      h(SCI_CLEARALL);
      h(SCI_APPENDTEXT, r->utf8.size(), (sptr_t)r->utf8.data());
      d->partial = h(SCI_GETSTATUS) == SC_STATUS_BADALLOC;
      h(SCI_SETSTATUS, SC_STATUS_OK);
      h(SCI_SETUNDOCOLLECTION, 1);
      h(SCI_EMPTYUNDOBUFFER);
      h(SCI_SETSAVEPOINT);
      h(SCI_SETREADONLY, ro);
      h(SCI_SETEOLMODE, r->fmt.eol);
    }
    d->version++;
    if (d->partial) throw std::bad_alloc();
    diag::TextReplaced(d.get());
    bookmarks::TextReplaced(d.get());
    notes::TextReplaced(d.get());
    d->fmt = r->fmt;
    d->size = r->newOffset;
    d->mtime = r->mtime;
    d->dirty = false;
    d->diskConflict = false;
    d->autoSaveFailed = UINT64_MAX;
    blame::Reloaded(d.get());
    f->appliedSize = d->size;
    f->appliedMtime = d->mtime;
    f->appliedFmt = d->fmt;
    {
      std::lock_guard l(f->mu);
      f->offset = r->newOffset;
      f->fmt = r->fmt;
      f->carry = r->carry;
      f->head = r->head;
      f->tail = r->tail;
      f->fileId = r->fileId;
      f->sigsKnown = true;
      f->forceReplace = false;
      f->knownMtime = r->mtime;
    }
    for (auto& [vg, rec] : f->views) rec.parked = -1;  // (positions in the old text)
    for (auto& k : kept) {
      k.g->sci(SCI_GOTOPOS, std::min(k.pos, k.g->sci(SCI_GETLENGTH)));
      k.g->sci(SCI_SETFIRSTVISIBLELINE, k.first);
    }
    if (f->engaged)
      for (EditorGroup* g : atEnd) MoveToEnd(g, d.get());
    f->updates++;
    f->replaces++;
    g_wb->DocChanged(d.get());
    Release(*f);
    FilterSourceReplaced(d.get());
    return;
  }
  // large-file mode: the file opened again, indexed from the old one's last checkpoint (grown) or whole (replaced); shown
  // once indexed. The worker waits meanwhile (inflight).
  if (f->pending) return;  // (one at a time; the worker is waiting anyway)
  if (!d->huge->Indexed()) {
    Release(*f);
    return;
  }
  wstring err;
  std::shared_ptr<HugeDoc> nd = r->kind == Result::HugeGrow ? d->huge->Grown(&err) : HugeDoc::Open(d->path, &err);
  if (!nd) {
    Release(*f);
    return;
  }
  f->pending = nd;
  f->pendingResult = r;
  HugeDoc* raw = nd.get();
  std::weak_ptr<Follow> wf = f;
  nd->onIndexed = [wf, raw] {  // (posted: the swap gives nd to views, whose SetDoc replaces this very function)
    RunOnUI([wf, raw] {
      if (auto sf = wf.lock()) SwapHuge(sf, raw);
    });
  };
}

void SwapHuge(const std::shared_ptr<Follow>& f, HugeDoc* expect) {
  if (!f->pending || f->pending.get() != expect) return;
  std::shared_ptr<HugeDoc> nd = std::move(f->pending);
  auto r = std::move(f->pendingResult);
  DocPtr d = f->doc.lock();
  bool current;
  {
    std::lock_guard l(f->mu);
    current = !f->stop && r && r->gen == f->gen;
  }
  if (!current || !d || !InDocs(d.get()) || d->kind != DocKind::Huge || !HugeClean(d.get())) {
    Bury(std::move(nd));
    Release(*f);
    return;
  }
  bool replaced = r->kind == Result::HugeReopen;
  auto atEnd = AtEndViews(*f, d.get());
  std::shared_ptr<HugeDoc> old = d->huge;
  for (int i = 0; i < g_wb->GroupCount(); i++) {
    EditorGroup* g = g_wb->Group(i);
    if (!g->huge || g->huge->GetDoc() != old) continue;
    uint64_t top, line;
    uint32_t col;
    g->huge->SaveView(top, line, col);
    g->huge->SetDoc(nd);
    if (f->engaged && std::find(atEnd.begin(), atEnd.end(), g) != atEnd.end()) g->huge->ShowEnd();
    else g->huge->SetView(top, line, col);
  }
  d->huge = nd;
  d->fmt = nd->fmt;
  d->size = nd->Size();
  d->mtime = r->mtime;
  f->appliedSize = d->size;
  f->appliedMtime = d->mtime;
  f->appliedFmt = d->fmt;
  {
    std::lock_guard l(f->mu);
    f->offset = nd->Size();
    f->fmt = nd->fmt;
    f->head.clear();
    f->tail.clear();
    f->sigsKnown = false;  // (taken again from disk on the next poll)
    f->fileId = r->fileId;
    f->forceReplace = false;
  }
  Bury(std::move(old));
  f->updates++;
  if (replaced) f->replaces++;
  Release(*f);
  g_wb->UpdateStatus();
  if (replaced) FilterSourceReplaced(d.get());
  else FilterSourceGrew(d.get(), d->version, d->version);
}

// ---------------------------------------------------------------- filter
struct FilterOpts {
  wstring text;
  bool matchCase = false, regex = false, invert = false;
};

void LowerInPlace(std::wstring& w) {
  if (!w.empty()) CharLowerBuffW(w.data(), (DWORD)w.size());
}

void Utf8ToWide(std::string_view s, std::wstring& out) {
  out.resize(s.size());
  int n = s.empty() ? 0 : MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), (int)out.size());
  out.resize((size_t)std::max(n, 0));
}

constexpr size_t kRegexMaxBytes = 256 << 10;  // a regex looks at the first 256 KB of a line

struct Matcher {
  FilterOpts o;
  bool ascii = false;
  string bneedle;   // UTF-8 (ASCII-lowered when !matchCase)
  std::wstring wneedle;  // lowered when !matchCase
  std::wregex re;

  bool Init(const FilterOpts& opts, wstring* err) {
    o = opts;
    if (o.regex) {
      try {
        auto fl = std::regex_constants::ECMAScript | std::regex_constants::optimize;
        if (!o.matchCase) fl |= std::regex_constants::icase;
        re = std::wregex(o.text, fl);
      } catch (const std::regex_error& e) {
        namespace rc = std::regex_constants;
        auto c = e.code();
        const wchar_t* why = c == rc::error_paren     ? L"圆括号不配对"
                             : c == rc::error_brack   ? L"方括号不配对"
                             : c == rc::error_brace   ? L"花括号不配对"
                             : c == rc::error_badbrace ? L"{} 中的次数无效"
                             : c == rc::error_escape  ? L"转义序列无效"
                             : c == rc::error_badrepeat ? L"重复符号 (* + ? {}) 前面缺少内容"
                             : c == rc::error_range   ? L"字符范围无效"
                             : c == rc::error_backref ? L"反向引用无效"
                             : c == rc::error_ctype || c == rc::error_collate ? L"字符类无效"
                             : c == rc::error_complexity || c == rc::error_stack ? L"表达式过于复杂"
                                                                               : L"语法错误";
        if (err) *err = wstring(L"正则表达式无效: ") + why;
        return false;
      }
      return true;
    }
    ascii = std::all_of(o.text.begin(), o.text.end(), [](wchar_t c) { return c < 0x80; });
    bneedle = Narrow(o.text);
    wneedle = o.text;
    if (!o.matchCase) {
      for (char& c : bneedle) c = (char)tolower((unsigned char)c);
      LowerInPlace(wneedle);
    }
    return true;
  }

  // the line matches (before inversion); bufs are scratch space
  bool Hit(std::string_view line, string& lb, std::wstring& wb) const {
    if (o.text.empty()) return true;
    if (o.regex) {
      Utf8ToWide(line.substr(0, kRegexMaxBytes), wb);
      try {
        return std::regex_search(wb, re);
      } catch (...) {
        return false;
      }
    }
    if (ascii || o.matchCase) {
      if (o.matchCase) return line.find(bneedle) != std::string_view::npos;
      lb.assign(line);
      for (char& c : lb) c = (char)tolower((unsigned char)c);
      return lb.find(bneedle) != string::npos;
    }
    Utf8ToWide(line, wb);
    LowerInPlace(wb);
    return wb.find(wneedle) != std::wstring::npos;
  }
  bool Match(std::string_view line, string& lb, std::wstring& wb) const { return Hit(line, lb, wb) != o.invert; }

  // byte ranges of the matches in a UTF-8 line (for the highlight)
  void Ranges(std::string_view line, std::vector<std::pair<size_t, size_t>>& out, size_t maxN = 200) const {
    out.clear();
    if (o.text.empty() || o.invert) return;
    if (!o.regex && (ascii || o.matchCase)) {
      string low;
      std::string_view hay = line;
      if (!o.matchCase) {
        low.assign(line);
        for (char& c : low) c = (char)tolower((unsigned char)c);
        hay = low;
      }
      for (size_t p = hay.find(bneedle); p != std::string_view::npos && out.size() < maxN; p = hay.find(bneedle, p + bneedle.size()))
        out.push_back({p, bneedle.size()});
      return;
    }
    std::wstring w;
    Utf8ToWide(line.substr(0, o.regex ? kRegexMaxBytes : line.size()), w);
    std::vector<std::pair<size_t, size_t>> wr;  // in UTF-16 units
    if (o.regex) {
      try {
        for (auto it = std::wsregex_iterator(w.begin(), w.end(), re); it != std::wsregex_iterator() && wr.size() < maxN; ++it)
          if (it->length(0) > 0) wr.push_back({(size_t)it->position(0), (size_t)it->length(0)});
      } catch (...) {
      }
    } else {
      std::wstring lw = w;
      LowerInPlace(lw);
      for (size_t p = lw.find(wneedle); p != std::wstring::npos && wr.size() < maxN; p = lw.find(wneedle, p + wneedle.size()))
        wr.push_back({p, wneedle.size()});
    }
    // UTF-16 offsets to byte offsets
    for (auto [a, n] : wr) {
      size_t ba = WideToUtf8(w.data(), a).size(), bn = WideToUtf8(w.data() + a, n).size();
      out.push_back({ba, bn});
    }
  }
  // the first match as (UTF-16 column, length) in the line, for the jump
  std::pair<int, int> First(std::string_view line) const {
    std::vector<std::pair<size_t, size_t>> r;
    Ranges(line, r, 1);
    if (r.empty()) return {0, 0};
    std::wstring a, b;
    Utf8ToWide(line.substr(0, r[0].first), a);
    Utf8ToWide(line.substr(r[0].first, r[0].second), b);
    return {(int)a.size(), (int)b.size()};
  }
};

struct Job {
  std::atomic<bool> cancel{false}, done{false};
  std::atomic<uint64_t> progress{0};
  uint64_t total = 1, started = 0;
  bool incremental = false;
  job::Thread th;
};

struct Filter {
  std::weak_ptr<Doc> src, view;
  Doc* srcRaw = nullptr;
  Doc* viewRaw = nullptr;
  wstring srcPath, srcTitle;
  FilterOpts opts;
  std::shared_ptr<const Matcher> m;
  uint64_t doneLines = 0;   // source lines looked at for good: the next run starts at this line
  bool tailListed = false;  // the view's last entry is line doneLines (the source's last line, maybe unfinished)
  uint64_t matches = 0, outBytes = 0, srcLines = 0;
  int numW = 4;
  std::shared_ptr<Job> job;
  uint64_t jobGen = 0;
  bool cancelled = false, capped = false, stale = false, more = false, complete = false, scrollEndWhenDone = false;
  uint64_t expectVersion = 0;  // the source's version the view agrees with (a Text source)
};

std::vector<std::shared_ptr<Filter>> g_filters;
std::vector<std::shared_ptr<Job>> g_deadJobs;

Filter* FilterOfView(const Doc* v) {
  if (!v) return nullptr;
  for (auto& f : g_filters)
    if (f->viewRaw == v && !f->view.expired()) return f.get();
  return nullptr;
}
std::shared_ptr<Filter> FilterPtrOfView(const Doc* v) {
  for (auto& f : g_filters)
    if (f->viewRaw == v && !f->view.expired()) return f;
  return nullptr;
}
std::shared_ptr<Filter> FilterOfSource(const Doc* s) {
  for (auto& f : g_filters)
    if (f->srcRaw == s && !f->src.expired() && !f->view.expired()) return f;
  return nullptr;
}

void EndJob(Filter& f) {
  if (!f.job) return;
  f.job->cancel = true;
  g_deadJobs.push_back(std::move(f.job));
  EnsureTimer();
}

string NumPrefix(uint64_t line1, int w) {
  char b[32];
  snprintf(b, sizeof b, "%*llu", w, (unsigned long long)line1);
  return string(b) + kSep;
}

// Lines handed to a job: Push(line, bytes) in order, Finish() at the end. The last line of the source is only
// known at the end (it is held back one step): an empty last line (after the final line end) is not listed.
struct LineSink {
  const Matcher* m;
  int numW;
  uint64_t budgetLines, budgetBytes;
  string out, lb;
  std::wstring wb;
  uint64_t count = 0, outTotal = 0;
  bool capped = false;
  bool havePending = false;
  uint64_t pendingLine = 0;
  std::string_view pending;
  uint64_t lastLine = 0;
  bool lastListed = false, any = false;

  bool List(uint64_t line, std::string_view s) {
    if (!m->Match(s, lb, wb)) return false;
    if (count >= budgetLines || outTotal >= budgetBytes) {
      capped = true;
      return false;
    }
    string p = NumPrefix(line + 1, numW);
    out += p;
    out.append(s);
    out += '\n';
    count++;
    outTotal += p.size() + s.size() + 1;
    return true;
  }
  void Push(uint64_t line, std::string_view s) {
    if (havePending) List(pendingLine, pending);
    havePending = true;
    pendingLine = line;
    pending = s;
  }
  void Finish() {
    if (!havePending) return;
    any = true;
    lastLine = pendingLine;
    lastListed = !pending.empty() && List(pendingLine, pending);
    havePending = false;
  }
};

struct Batch {
  string text;
  uint64_t count = 0;
};

void FilterBatch(const std::shared_ptr<Filter>& f, uint64_t gen, const std::shared_ptr<Batch>& b);
void FilterDone(const std::shared_ptr<Filter>& f, uint64_t gen, uint64_t lastLine, bool any, bool lastListed, bool capped,
                bool cancelled);

// The job: lines of a Text snapshot (from line `from`) or of a large file, matched and posted in batches.
void JobProc(std::weak_ptr<Filter> wf, std::shared_ptr<Job> job, uint64_t gen, std::shared_ptr<const Matcher> m,
             std::shared_ptr<string> snap, std::shared_ptr<HugeDoc> huge, uint64_t from, int numW, uint64_t budgetLines,
             uint64_t budgetBytes) {
  LineSink sink{m.get(), numW, budgetLines, budgetBytes};
  uint64_t lastPost = NowMs();
  auto flush = [&](bool force) {
    if (sink.out.empty()) return;
    if (!force && sink.out.size() < (1u << 20) && NowMs() - lastPost < 150) return;
    auto b = std::make_shared<Batch>();
    b->text = std::move(sink.out);
    b->count = sink.count;
    sink.out.clear();
    sink.count = 0;
    lastPost = NowMs();
    RunOnUI([wf, gen, b] {
      if (auto f = wf.lock()) FilterBatch(f, gen, b);
    });
  };
  bool cancelled = false;
  uint64_t n = 0;
  if (snap) {
    const string& s = *snap;
    size_t i = 0, len = s.size();
    uint64_t line = from;
    while (true) {
      size_t e = i;
      while (e < len && s[e] != '\n' && s[e] != '\r') e++;
      sink.Push(line, std::string_view(s).substr(i, e - i));
      if (e >= len) break;
      i = s[e] == '\r' && e + 1 < len && s[e + 1] == '\n' ? e + 2 : e + 1;
      line++;
      if ((++n & 4095) == 0) {
        job->progress = i;
        if (job->cancel) {
          cancelled = true;
          break;
        }
        if (sink.capped) break;
        flush(false);
      }
    }
  } else if (huge) {
    std::string cvt;
    TextFormat fmt = huge->fmt;
    bool utf8 = fmt.enc == Enc::UTF8 || fmt.enc == Enc::UTF8BOM;
    // the held-back line must outlive the call that gave it (and its conversion buffer): the bytes are the reader's,
    // valid during that call only
    std::vector<string> keep(2);
    int k = 0;
    huge->ForEachLine(from, [&](uint64_t line, std::string_view bytes) {
      k ^= 1;
      if (!utf8) keep[k] = BytesToUtf8(bytes, fmt);
      else keep[k].assign(bytes.data(), bytes.size());
      std::string_view u = keep[k];
      sink.Push(line, u);
      if ((++n & 4095) == 0) {
        job->progress = line;
        if (job->cancel) {
          cancelled = true;
          return false;
        }
        if (sink.capped) return false;
        flush(false);
      }
      return true;
    });
  }
  if (!cancelled && !sink.capped) sink.Finish();
  else sink.havePending = false;
  flush(true);
  job->progress = job->total;
  bool any = sink.any, lastListed = sink.lastListed, capped = sink.capped;
  uint64_t lastLine = sink.lastLine;
  RunOnUI([wf, gen, lastLine, any, lastListed, capped, cancelled] {
    if (auto f = wf.lock()) FilterDone(f, gen, lastLine, any, lastListed, capped, cancelled);
  });
  job->done = true;
}

wstring FilterTitle(const Filter& f) {
  wstring t = f.opts.text;
  if (t.size() > 40) t = t.substr(0, 39) + L"…";
  if (f.opts.regex) t = L"/" + t + L"/";
  return f.srcTitle + L" (筛选: " + wstring(f.opts.invert ? L"不含 " : L"") + t + L")";
}

wstring OptsText(const FilterOpts& o) {
  wstring s = o.regex ? L"正则" : L"文本";
  if (o.matchCase) s += L"，区分大小写";
  if (o.invert) s += L"，反向（不含匹配的行）";
  return s;
}

// Starts a job over the source lines from f.doneLines (after the whole view was cleared, or to add new lines).
bool StartJob(const std::shared_ptr<Filter>& f, bool incremental) {
  DocPtr src = f->src.lock();
  if (!src || !InDocs(src.get())) return false;
  auto job = std::make_shared<Job>();
  job->started = NowMs();
  job->incremental = incremental;
  std::shared_ptr<string> snap;
  std::shared_ptr<HugeDoc> huge;
  if (src->kind == DocKind::Huge) {
    if (!src->huge || src->huge->Edited() || !src->huge->Indexed()) return false;
    huge = src->huge;
    f->srcLines = huge->LineCount();
    job->total = std::max<uint64_t>(1, f->srcLines);
    job->progress = f->doneLines;
  } else {
    if (!src->sdoc || src->loading) return false;
    HelperOn ho(src->sdoc);
    Sci& h = ho.h;
    sptr_t lines = h(SCI_GETLINECOUNT);
    f->srcLines = (uint64_t)lines;
    sptr_t from = h(SCI_POSITIONFROMLINE, (sptr_t)std::min<uint64_t>(f->doneLines, (uint64_t)lines - 1));
    sptr_t len = h(SCI_GETLENGTH) - from;
    snap = std::make_shared<string>();
    if (len > 0) {
      const char* p = (const char*)h(SCI_GETRANGEPOINTER, from, len);
      if (p) snap->assign(p, (size_t)len);
    }
    job->total = std::max<uint64_t>(1, snap->size());
    f->expectVersion = src->version;
  }
  if (!incremental) f->numW = std::max(4, (int)std::to_string(std::max<uint64_t>(f->srcLines, 1)).size());
  f->jobGen++;
  f->job = job;
  f->complete = false;
  f->more = false;
  uint64_t budgetLines = f->matches < kMaxFilterLines ? kMaxFilterLines - f->matches : 0;
  uint64_t budgetBytes = f->outBytes < kMaxFilterBytes ? kMaxFilterBytes - f->outBytes : 0;
  std::weak_ptr<Filter> wf = f;
  auto lost = [wf, gen = f->jobGen] {
    auto f = wf.lock();
    if (!f || gen != f->jobGen) return;
    TellNoMemory(L"筛选没有完成");
    FilterDone(f, gen, 0, false, false, false, true);
  };
  job->th = job::Thread([=, m = f->m, gen = f->jobGen, from = f->doneLines, numW = f->numW] {
    if (!job::Try([&] { JobProc(wf, job, gen, m, snap, huge, from, numW, budgetLines, budgetBytes); })) RunOnUI(lost);
    job->done = true;
  });
  if (!job->th.joinable()) job->done = true, RunOnUI(lost);
  EnsureTimer();
  return true;
}

void ClearView(Doc* v) {
  if (!v || !v->sdoc) return;
  HelperOn ho(v->sdoc);
  Sci& h = ho.h;
  bool ro = h(SCI_GETREADONLY) != 0;
  h(SCI_SETREADONLY, 0);
  h(SCI_SETUNDOCOLLECTION, 0);
  h(SCI_CLEARALL);
  h(SCI_SETUNDOCOLLECTION, 1);
  h(SCI_EMPTYUNDOBUFFER);
  h(SCI_SETSAVEPOINT);
  h(SCI_SETREADONLY, ro);
  v->version++;
}

void FilterBatch(const std::shared_ptr<Filter>& f, uint64_t gen, const std::shared_ptr<Batch>& b) {
  if (gen != f->jobGen) return;
  DocPtr v = f->view.lock();
  if (!v || !InDocs(v.get())) return;
  bool incremental = f->job && f->job->incremental;
  std::vector<EditorGroup*> atEnd;
  if (incremental)
    for (int i = 0; i < g_wb->GroupCount(); i++)
      if (ShowsText(g_wb->Group(i), v.get()) && TextAtEnd(g_wb->Group(i)->sci)) atEnd.push_back(g_wb->Group(i));
  uint64_t before = v->version;
  if (!job::Try([&] { AppendToDoc(v->sdoc, b->text); })) {  // no memory for more: it ends here
    TellNoMemory(L"筛选没有完成");
    if (f->job) f->job->cancel = true;
    return FilterDone(f, gen, 0, false, false, false, true);
  }
  if (v->version == before) v->version++;
  f->matches += b->count;
  f->outBytes += b->text.size();
  for (EditorGroup* g : atEnd) MoveToEnd(g, v.get());
  g_wb->UpdateStatus();
}

void FilterDone(const std::shared_ptr<Filter>& f, uint64_t gen, uint64_t lastLine, bool any, bool lastListed, bool capped,
                bool cancelled) {
  if (gen != f->jobGen) return;
  if (f->job) {
    g_deadJobs.push_back(std::move(f->job));
    EnsureTimer();
  }
  if (cancelled) f->cancelled = true;
  if (capped) f->capped = true;
  if (!cancelled && !capped) {
    if (any) {
      f->doneLines = lastLine;
      f->tailListed = lastListed;
    }
    f->complete = true;
  }
  DocPtr v = f->view.lock();
  if (v && f->scrollEndWhenDone && !cancelled) {
    for (int i = 0; i < g_wb->GroupCount(); i++)
      if (ShowsText(g_wb->Group(i), v.get())) MoveToEnd(g_wb->Group(i), v.get());
  }
  f->scrollEndWhenDone = false;
  if (capped && v)
    g_wb->Notify(Format(L"筛选结果超过 %s 行或 %s，只显示了前面的部分。", FormatCount(kMaxFilterLines).c_str(),
                        FormatSize(kMaxFilterBytes).c_str()), 1);
  if (f->complete && f->more && !f->stale) {  // the source grew meanwhile
    f->more = false;
    DocPtr src = f->src.lock();
    if (src && v) {
      if (f->tailListed && v->sdoc) {  // the last entry is looked at again (its line may have grown)
        HelperOn ho(v->sdoc);
        Sci& h = ho.h;
        sptr_t lines = h(SCI_GETLINECOUNT);
        if (lines >= 2) {
          sptr_t a = h(SCI_POSITIONFROMLINE, lines - 2), e = h(SCI_GETLENGTH);
          bool ro = h(SCI_GETREADONLY) != 0;
          h(SCI_SETREADONLY, 0);
          h(SCI_SETUNDOCOLLECTION, 0);
          h(SCI_DELETERANGE, a, e - a);
          h(SCI_SETUNDOCOLLECTION, 1);
          h(SCI_SETREADONLY, ro);
          f->matches = f->matches ? f->matches - 1 : 0;
          f->outBytes = f->outBytes >= (uint64_t)(e - a) ? f->outBytes - (e - a) : 0;
        }
        f->tailListed = false;
      }
      StartJob(f, true);
    }
  }
  g_wb->UpdateStatus();
}

// The followed source got more text (before / after: its version around the append; equal for a large file).
void FilterSourceGrew(Doc* src, uint64_t before, uint64_t after) {
  auto f = FilterOfSource(src);
  if (!f || f->cancelled || f->capped || f->stale) return;
  if (src->kind == DocKind::Text) {
    if (before != f->expectVersion) {  // edited in between: the line numbers may not agree any more
      f->stale = true;
      g_wb->UpdateStatus();
      return;
    }
    f->expectVersion = after;
  }
  f->more = true;
  if (!f->job && f->complete) FilterDone(f, f->jobGen, 0, false, false, false, false);
}

void RunFilter(const std::shared_ptr<Filter>& f);

void FilterSourceReplaced(Doc* src) {
  auto f = FilterOfSource(src);
  if (!f) return;
  RunFilter(f);
}

// (Re)fills the view from the start of the source.
void RunFilter(const std::shared_ptr<Filter>& f) {
  EndJob(*f);
  DocPtr v = f->view.lock();
  DocPtr src = f->src.lock();
  if (!v || !src) return;
  ClearView(v.get());
  f->doneLines = 0;
  f->tailListed = false;
  f->matches = f->outBytes = 0;
  f->cancelled = f->capped = f->stale = f->more = f->complete = false;
  Follow* fo = FollowOf(src.get());
  f->scrollEndWhenDone = fo && fo->engaged;
  if (!StartJob(f, false)) {
    f->cancelled = true;
    g_wb->Notify(src->kind == DocKind::Huge ? L"大文件有未保存的编辑或仍在建立索引，暂时不能筛选。" : L"文档尚未加载完成，暂时不能筛选。", 1);
  }
  g_wb->UpdateStatus();
}

EditorGroup* GroupShowing(const Doc* d, EditorGroup* avoid = nullptr) {
  EditorGroup* any = nullptr;
  for (int i = 0; i < g_wb->GroupCount(); i++) {
    EditorGroup* g = g_wb->Group(i);
    if (g->Current() == d) {
      if (g != avoid) return g;
      any = g;
    }
  }
  return any;
}

// Filters the lines of src into its filter view (made beside it, or reused).
wstring Filter_(const DocPtr& srcIn, const FilterOpts& o, bool focusView) {
  DocPtr src = srcIn;
  if (Filter* vf = FilterOfView(src.get())) src = vf->src.lock();  // (from a filter view: its source again)
  if (!src || (src->kind != DocKind::Text && src->kind != DocKind::Huge)) return L"error: not a text document";
  auto m = std::make_shared<Matcher>();
  wstring err;
  if (!m->Init(o, &err)) return L"error: " + err;
  auto f = FilterOfSource(src.get());
  DocPtr v;
  if (f) v = f->view.lock();
  if (!f || !v) {
    f = std::make_shared<Filter>();
    f->src = src;
    f->srcRaw = src.get();
    v = MakeTextDoc(L"", "", LangById(L"log"), true);
    if (!v->lang) v->lang = PlainLang();
    v->noLineNumbers = true;
    v->fmt.eol = SC_EOL_LF;  // (its lines end in LF)
    if (v->sdoc) {
      HelperOn ho(v->sdoc);
      ho.h(SCI_SETEOLMODE, SC_EOL_LF);
    }
    f->view = v;
    f->viewRaw = v.get();
    g_filters.push_back(f);
    g_wb->Docs().push_back(v);
  }
  f->srcPath = src->path;
  f->srcTitle = src->title;
  f->opts = o;
  f->m = m;
  v->title = FilterTitle(*f);
  v->tip = L"筛选 " + src->DisplayPath() + L"\n条件: " + o.text + L" (" + OptsText(o) + L")";
  // shown beside the source
  EditorGroup* showing = GroupShowing(v.get());
  if (!showing) {
    EditorGroup* srcG = GroupShowing(src.get());
    if (srcG) g_wb->SetActiveGroup(srcG);
    bool had = g_wb->GroupCount() >= 2;
    EditorGroup* g = g_wb->SplitEditor(false);
    if (!g) g = g_wb->ActiveGroup();
    g->ShowDoc(v, focusView);
    if (!had && g != srcG) {  // a new group shows the source too: not needed beside it
      int i = g->IndexOf(src.get());
      if (i >= 0) g->CloseTab(i, false);
    }
    showing = g;
  } else {
    showing->ShowDoc(v, focusView);
  }
  if (focusView) g_wb->SetActiveGroup(showing);
  for (int i = 0; i < g_wb->GroupCount(); i++) g_wb->Group(i)->DocTitleChanged();
  g_wb->DocChanged(v.get());
  RunFilter(f);
  std::vector<wstring> hist = settings::GetList(L"log", L"filterHistory");
  std::erase(hist, o.text);
  hist.insert(hist.begin(), o.text);
  if (hist.size() > 20) hist.resize(20);
  settings::SetList(L"log", L"filterHistory", hist);
  return L"ok";
}

// The source line a filter view's line stands for (1-based), and the line's text after the number.
bool ParseViewLine(const string& t, uint64_t& line, std::string_view& rest) {
  size_t i = 0;
  while (i < t.size() && t[i] == ' ') i++;
  size_t a = i;
  while (i < t.size() && t[i] >= '0' && t[i] <= '9') i++;
  if (i == a || t.compare(i, kSepLen, kSep) != 0) return false;
  line = std::stoull(t.substr(a, i - a));
  rest = std::string_view(t).substr(i + kSepLen);
  return true;
}

wstring JumpTo(Doc* view, sptr_t viewLine, EditorGroup* from) {
  Filter* f = FilterOfView(view);
  if (!f || !view->sdoc) return L"error: not a filter view";
  string t;
  {
    HelperOn ho(view->sdoc);
    if (viewLine < 0 || viewLine >= ho.h(SCI_GETLINECOUNT)) return L"error: no such line";
    t = ho.h.LineText(viewLine);
  }
  uint64_t line = 0;
  std::string_view rest;
  if (!ParseViewLine(t, line, rest)) return L"error: no line number";
  auto [col, len] = f->m ? f->m->First(rest) : std::pair<int, int>{0, 0};
  DocPtr src = f->src.lock();
  EditorGroup* target = nullptr;
  if (src && InDocs(src.get())) {
    target = GroupShowing(src.get(), from);
    if (target == from && g_wb->GroupCount() >= 2) target = nullptr;  // (shown in the view's group: rather beside)
    if (!target)
      for (int i = 0; i < g_wb->GroupCount() && !target; i++) {
        EditorGroup* g = g_wb->Group(i);
        if (g != from && g->IndexOf(src.get()) >= 0) {
          g->ShowDoc(src, true);
          target = g;
        }
      }
    if (!target) {
      EditorGroup* g = g_wb->GroupCount() >= 2 ? g_wb->SplitEditor(false) : from;
      if (!g) g = from;
      g->ShowDoc(src, true);
      target = g;
    }
    g_wb->SetActiveGroup(target);
    target->GotoLine((int)line, col + 1, len, true);
  } else if (!f->srcPath.empty()) {
    int gi = -1;
    for (int i = 0; i < g_wb->GroupCount(); i++)
      if (g_wb->Group(i) != from) gi = i;
    if (!g_wb->OpenFile(f->srcPath, (int)line, col + 1, gi, true)) return L"error: cannot open the source";
  } else {
    g_wb->Notify(L"源文档已关闭。", 1);
    return L"error: source closed";
  }
  return Format(L"ok %llu:%d", (unsigned long long)line, col + 1);
}

wstring JumpFromActive() {
  EditorGroup* g = g_wb->ActiveGroup();
  Doc* d = g ? g->Attached() : nullptr;
  if (!d || g->Current() != d || !FilterOfView(d)) return L"error: not a filter view";
  return JumpTo(d, g->sci(SCI_LINEFROMPOSITION, g->sci(SCI_GETCURRENTPOS)), g);
}

// ---------------------------------------------------------------- filter bar
class FilterBar : public Pane {
 public:
  std::unique_ptr<TextInput> input;
  FilterOpts opts;
  wstring msg;
  bool msgError = false;
  std::weak_ptr<Doc> src;
  int histPos = -1;
  bool open = false;

  bool Make(HWND parent) {
    if (!Create(parent, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS)) return false;
    input = std::make_unique<TextInput>();
    input->Create(hwnd, false, L"");
    input->onKey = [this](UINT vk, unsigned mods) { return OnKey(vk, mods); };
    input->onChange = [this] {
      if (msgError) {
        msgError = false;
        UpdateHint();
        Invalidate();
      }
    };
    input->onFocus = [this](bool f) {
      if (!f)
        RunOnUI([this] {
          HWND fh = GetFocus();
          if (open && fh != hwnd && fh != input->hwnd) Close(false);
        });
      Invalidate();
    };
    SetWindowSubclass(input->hwnd, &job::UiSubclass<&FilterBar::AltKeys>, 0x4C46, (DWORD_PTR)this);
    return true;
  }

  void Open(const DocPtr& d, const wstring& seed) {
    src = d;
    open = true;
    dpi = WindowDpi(GetParent(hwnd));
    input->ApplyFont(dpi);
    input->SetCue(L"筛选行: 输入文本或正则表达式");
    input->SetText(seed);
    input->SelectAll();
    msgError = false;
    histPos = -1;
    UpdateHint();
    Reposition();
    input->Focus();
    Invalidate();
  }

  void Close(bool refocus) {
    if (!open) return;
    open = false;
    HideTip();
    ShowWindow(hwnd, SW_HIDE);
    if (refocus) g_wb->FocusActiveEditor();
  }

  void Reposition() {
    if (!open) return;
    RECT rc;
    GetClientRect(GetParent(hwnd), &rc);
    float pw = rc.right * 96.f / dpi;
    float w = std::min(580.f, pw - 40);
    float x = (pw - w) / 2;
    SetWindowPos(hwnd, HWND_TOP, Px(x), Px(6), Px(w), Px(kH), SWP_SHOWWINDOW | SWP_NOACTIVATE);
    Layout();
  }

  void UpdateHint() {
    if (msgError) return;
    DocPtr d = src.lock();
    wstring name = d ? d->title : L"";
    msg = L"筛选 " + name + L" 的行 · Enter 执行 · ↑↓ 历史 · Esc 关闭";
  }

  void Toggle(int id) {
    if (id == B_CASE) opts.matchCase = !opts.matchCase;
    else if (id == B_REGEX) opts.regex = !opts.regex;
    else if (id == B_INVERT) opts.invert = !opts.invert;
    else if (id == B_CLOSE) {
      Close(true);
      return;
    }
    settings::SetBool(L"log", L"filterCase", opts.matchCase);
    settings::SetBool(L"log", L"filterRegex", opts.regex);
    settings::SetBool(L"log", L"filterInvert", opts.invert);
    if (msgError) msgError = false, UpdateHint();
    Invalidate();
  }

  void Run() {
    DocPtr d = src.lock();
    if (!d || !InDocs(d.get())) {
      Close(true);
      return;
    }
    FilterOpts o = opts;
    o.text = input->Text();
    if (o.text.empty()) {
      msg = L"请输入要筛选的文本";
      msgError = true;
      Invalidate();
      return;
    }
    Matcher m;
    wstring err;
    if (!m.Init(o, &err)) {
      msg = err;
      msgError = true;
      Invalidate();
      return;
    }
    Close(false);
    wstring r = Filter_(d, o, true);
    if (r != L"ok") g_wb->Notify(r.substr(r.find(L' ') + 1), 2);
  }

  bool OnKey(UINT vk, unsigned mods) {
    if (vk == VK_ESCAPE) return Close(true), true;
    if (vk == VK_RETURN) return Run(), true;
    if ((vk == VK_UP || vk == VK_DOWN) && !mods) {
      auto hist = settings::GetList(L"log", L"filterHistory");
      if (hist.empty()) return true;
      wstring cur = input->Text();
      int step = vk == VK_UP ? 1 : -1, p = histPos;
      do p += step;  // (skipping entries that read as what is typed now)
      while (p >= 0 && p < (int)hist.size() && hist[p] == cur);
      if (p >= (int)hist.size()) return true;
      histPos = std::max(p, -1);
      input->SetText(histPos < 0 ? L"" : hist[histPos]);
      input->SelectAll();
      return true;
    }
    if (vk == VK_TAB) return true;
    return false;
  }

  wstring State() const {
    return Format(L"open=%d text=%s case=%d regex=%d invert=%d error=%d msg=%s", open ? 1 : 0, input->Text().c_str(),
                  opts.matchCase ? 1 : 0, opts.regex ? 1 : 0, opts.invert ? 1 : 0, msgError ? 1 : 0, msg.c_str());
  }

  static constexpr float kH = 60;
  enum { B_CASE = 1, B_REGEX, B_INVERT, B_CLOSE };

 protected:
  void Paint(Canvas& c) override {
    c.Fill(0, 0, W(), H(), g_theme.menuBg);
    c.Stroke(0.5f, 0.5f, W() - 1, H() - 1, g_theme.border);
    c.Icon(ic::Filter, 18, 20, g_theme.fgMuted, gfx::Role::IconSmall);
    bool focus = GetFocus() == input->hwnd;
    c.Fill(inX_, 7, inW_, 26, g_theme.inputBg);
    c.Stroke(inX_ + 0.5f, 7.5f, inW_ - 1, 25, focus ? g_theme.focusBorder : g_theme.inputBorder);
    for (auto& b : btns_) {
      bool on = (b.id == B_CASE && opts.matchCase) || (b.id == B_REGEX && opts.regex) || (b.id == B_INVERT && opts.invert);
      if (on) {
        c.FillRound(b.x, b.y, b.w, b.h, 3, Alpha(g_theme.accent, 0.35f));
        c.StrokeRound(b.x + 0.5f, b.y + 0.5f, b.w - 1, b.h - 1, 3, g_theme.focusBorder);
      } else if (hover_ == b.id) c.FillRound(b.x, b.y, b.w, b.h, 3, g_theme.hover);
      c.Icon(b.icon, b.x + b.w / 2, b.y + b.h / 2, g_theme.fg, gfx::Role::IconSmall);
    }
    c.Text(msg, 12, 36, W() - 24, 20, msgError ? Hex(g_theme.dark ? 0xF48771 : 0xCD3131) : g_theme.fgMuted,
           gfx::Fmt(gfx::Role::UISmall));
  }
  void Resized() override { Layout(); }
  void MouseMove(float x, float y, unsigned) override {
    int h = Hit(x, y);
    if (h == hover_) return;
    hover_ = h;
    Invalidate();
    HideTip();
    for (auto& b : btns_)
      if (b.id == h) ShowTip(hwnd, b.tip);
  }
  void MouseLeave() override {
    if (hover_ != -1) hover_ = -1, Invalidate();
    HideTip();
  }
  void MouseDown(float x, float y, int b, unsigned, bool) override {
    int h = Hit(x, y);
    if (b == 0 && h > 0) Toggle(h);
    if (open) input->Focus();
  }

 private:
  struct Btn {
    int id;
    float x, y, w, h;
    wchar_t icon;
    const wchar_t* tip;
  };
  std::vector<Btn> btns_;
  int hover_ = -1;
  float inX_ = 30, inW_ = 100;

  void Layout() {
    float w = W();
    btns_.clear();
    float bx = w - 8 - 4 * 24;
    btns_.push_back({B_CASE, bx, 9, 22, 22, ic::CaseSensitive, L"区分大小写 (Alt+C)"});
    btns_.push_back({B_REGEX, bx + 24, 9, 22, 22, ic::Regex, L"使用正则表达式 (Alt+R)"});
    btns_.push_back({B_INVERT, bx + 48, 9, 22, 22, ic::Remove, L"反向: 只保留不匹配的行 (Alt+X)"});
    btns_.push_back({B_CLOSE, bx + 72, 9, 22, 22, ic::Close, L"关闭 (Esc)"});
    inX_ = 30;
    inW_ = std::max(60.f, bx - 6 - inX_);
    input->Move(Px(inX_ + 4), Px(8), Px(inW_ - 8), Px(24));  // (the box inside its frame: the line is centred in it)
  }
  int Hit(float x, float y) const {
    for (auto& b : btns_)
      if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) return b.id;
    return -1;
  }
  static LRESULT CALLBACK AltKeys(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR ref) {
    auto* self = (FilterBar*)ref;
    if ((m == WM_SYSKEYDOWN || m == WM_SYSCHAR) && !(GetKeyState(VK_CONTROL) & 0x8000)) {
      wchar_t k = (wchar_t)towupper((wint_t)w);
      int id = k == 'C' ? B_CASE : k == 'R' ? B_REGEX : k == 'X' ? B_INVERT : 0;
      if (id) {
        if (m == WM_SYSKEYDOWN) self->Toggle(id);
        return 0;
      }
    }
    return DefSubclassProc(h, m, w, l);
  }
};

FilterBar* g_bar = nullptr;

FilterBar* Bar() {
  if (!g_bar && g_wb && g_wb->hwnd) {
    g_bar = new FilterBar();
    if (!g_bar->Make(g_wb->hwnd)) {
      delete g_bar;
      g_bar = nullptr;
    } else {
      g_bar->opts.matchCase = settings::GetBool(L"log", L"filterCase", false);
      g_bar->opts.regex = settings::GetBool(L"log", L"filterRegex", false);
      g_bar->opts.invert = settings::GetBool(L"log", L"filterInvert", false);
    }
  }
  return g_bar;
}

// ---------------------------------------------------------------- colors in the views
struct DecoKey {
  intptr_t sdoc = 0;
  sptr_t first = -1, last = -1, len = -1;
  uint64_t version = 0;
  const void* matcher = nullptr;
  bool operator==(const DecoKey&) const = default;
};
std::unordered_map<HWND, DecoKey> g_deco;
std::unordered_map<HWND, uint64_t> g_styled;  // theme the indicator looks of a view were set for

uint64_t ThemeStamp() {
  return ((uint64_t)g_theme.edLineNo << 33) ^ ((uint64_t)g_theme.edFindMatch << 9) ^ g_theme.synLink ^ (g_theme.dark ? 1 : 2);
}
// The view's log indicator looks are missing or from another theme.
bool NeedsStyles(const Sci& s) {
  auto it = g_styled.find(s.hwnd);
  return it == g_styled.end() || it->second != ThemeStamp() || s(SCI_INDICGETSTYLE, kIndErr) != INDIC_TEXTFORE;
}

void SetupStyles(const Sci& s) {
  bool dk = g_theme.dark;
  auto fore = [&](int ind, uint32_t rgb) {
    s(SCI_INDICSETSTYLE, ind, INDIC_TEXTFORE);
    s(SCI_INDICSETFORE, ind, CR(rgb));
  };
  fore(kIndErr, dk ? 0xF48771 : 0xCD3131);
  fore(kIndWarn, dk ? 0xCCA700 : 0x9A6700);
  fore(kIndDim, dk ? 0x7A7A7A : 0x8E8E8E);
  fore(kIndInfo, dk ? 0x3794FF : 0x005FB8);
  fore(kIndTime, dk ? 0x7F98AD : 0x6B8196);
  fore(kIndNum, g_theme.edLineNo);
  s(SCI_INDICSETHOVERSTYLE, kIndNum, INDIC_TEXTFORE);
  s(SCI_INDICSETHOVERFORE, kIndNum, CR(g_theme.synLink));
  s(SCI_INDICSETSTYLE, kIndMatch, INDIC_FULLBOX);
  s(SCI_INDICSETFORE, kIndMatch, CR(g_theme.edFindMatch));
  s(SCI_INDICSETALPHA, kIndMatch, g_theme.dark ? 80 : 110);
  s(SCI_INDICSETOUTLINEALPHA, kIndMatch, 200);
  s(SCI_INDICSETUNDER, kIndMatch, 1);
}

void ClearDeco(const Sci& s, sptr_t a, sptr_t n) {
  for (int ind = kIndErr; ind <= kIndMatch; ind++) {
    s(SCI_SETINDICATORCURRENT, ind);
    s(SCI_INDICATORCLEARRANGE, a, n);
  }
}

void Fill(const Sci& s, int ind, sptr_t a, sptr_t n) {
  if (n <= 0) return;
  s(SCI_SETINDICATORCURRENT, ind);
  s(SCI_INDICATORFILLRANGE, a, n);
}

void Decorate(EditorGroup* g) {
  Doc* d = g->Attached();
  if (!d || g->Current() != d || d->kind != DocKind::Text || !d->sdoc) return;
  const Sci& s = g->sci;
  Filter* f = FilterOfView(d);
  bool on = (f || IsLogDoc(d)) && HighlightOn();
  auto it = g_deco.find(s.hwnd);
  if (!on) {
    if (it != g_deco.end()) {  // (was colored: the language changed, or the colors were switched off)
      if (it->second.sdoc == d->sdoc) ClearDeco(s, 0, s(SCI_GETLENGTH));
      g_deco.erase(it);
    }
    return;
  }
  if (NeedsStyles(s)) {
    SetupStyles(s);
    g_styled[s.hwnd] = ThemeStamp();
    if (it != g_deco.end()) it->second = DecoKey{};
  }
  sptr_t lines = s(SCI_GETLINECOUNT), top = s(SCI_GETFIRSTVISIBLELINE);
  DecoKey k;
  k.sdoc = d->sdoc;
  k.first = s(SCI_DOCLINEFROMVISIBLE, top);
  k.last = std::min<sptr_t>(lines - 1, s(SCI_DOCLINEFROMVISIBLE, top + s(SCI_LINESONSCREEN) + 1));
  k.len = s(SCI_GETLENGTH);
  k.version = d->version;
  k.matcher = f ? f->m.get() : nullptr;
  if (it != g_deco.end() && it->second == k) return;
  g_deco[s.hwnd] = k;
  sptr_t a = s(SCI_POSITIONFROMLINE, k.first), b = s(SCI_GETLINEENDPOSITION, k.last);
  ClearDeco(s, a, b - a);
  std::vector<std::pair<size_t, size_t>> ranges;
  for (sptr_t line = k.first; line <= k.last; line++) {
    sptr_t ls = s(SCI_POSITIONFROMLINE, line), le = s(SCI_GETLINEENDPOSITION, line);
    if (le <= ls) continue;
    sptr_t n = std::min<sptr_t>(le - ls, f ? 1 << 16 : 512);
    const char* p = (const char*)s(SCI_GETRANGEPOINTER, ls, n);
    if (!p) continue;
    string t(p, (size_t)n);  // (a copy: filling indicators may move the gap)
    sptr_t cs = ls;          // where the log line starts
    std::string_view content = t;
    if (f) {
      size_t i = 0;
      while (i < t.size() && t[i] == ' ') i++;
      size_t a2 = i;
      while (i < t.size() && t[i] >= '0' && t[i] <= '9') i++;
      if (i > a2 && t.compare(i, kSepLen, kSep) == 0) {
        Fill(s, kIndNum, ls + (sptr_t)a2, (sptr_t)(i - a2));
        Fill(s, kIndDim, ls + (sptr_t)i, (sptr_t)kSepLen);
        cs = ls + (sptr_t)(i + kSepLen);
        content = std::string_view(t).substr(i + kSepLen);
      }
    }
    LineClass c = Classify(content.data(), (int)std::min<size_t>(content.size(), 512));
    if (c.lvl == L_Err || c.lvl == L_Warn || c.lvl == L_Dbg)
      Fill(s, c.lvl == L_Err ? kIndErr : c.lvl == L_Warn ? kIndWarn : kIndDim, cs, le - cs);
    else {
      if (c.tsEnd > 0) Fill(s, kIndTime, cs, c.tsEnd);
      if (c.infoA >= 0) Fill(s, kIndInfo, cs + c.infoA, c.infoB - c.infoA);
    }
    if (f && f->m) {
      f->m->Ranges(content, ranges);
      for (auto [ra, rn] : ranges) Fill(s, kIndMatch, cs + (sptr_t)ra, (sptr_t)rn);
    }
  }
}

// ---------------------------------------------------------------- tick
void Tick();
void CALLBACK TickProc(HWND, UINT, UINT_PTR, DWORD) { Tick(); }

void EnsureTimer() {
  if (g_timerOn || !g_mainHwnd) return;
  g_timerOn = SetTimer(g_mainHwnd, kTimer, 100, job::UiTimer<TickProc>) != 0;
}

// A view of a followed document after it was shown or moved: at the end or not (paused), the caret parked.
void UpdateRec(Follow& f, EditorGroup* g, Doc* d, Follow::ViewRec& rec) {
  bool changed = !rec.attached;
  if (!rec.attached && rec.atEnd && f.engaged && Clean(d)) MoveToEnd(g, d);  // shown again: still at the end
  bool e = ViewAtEnd(g, d);
  if (e && f.engaged && ShowsText(g, d) && !CaretOnLastLine(g->sci)) {
    MoveToEnd(g, d);  // scrolled back down with the caret where following left it: resumed
    e = ViewAtEnd(g, d);
  }
  if (e && ShowsText(g, d)) rec.parked = g->sci(SCI_GETCURRENTPOS);
  changed |= e != rec.atEnd;
  rec.atEnd = e;
  rec.attached = true;
  if (e && f.autoMode && !f.engaged) {
    f.engaged = true;
    changed = true;
  }
  if (changed && g == g_wb->ActiveGroup()) g_wb->UpdateStatus();
}

void TrackViews(Follow& f, Doc* d) {
  for (auto it = f.views.begin(); it != f.views.end();) {  // (groups closed meanwhile)
    bool alive = false;
    for (int i = 0; i < g_wb->GroupCount(); i++) alive |= g_wb->Group(i) == it->first;
    it = alive ? std::next(it) : f.views.erase(it);
  }
  for (int i = 0; i < g_wb->GroupCount(); i++) {
    EditorGroup* g = g_wb->Group(i);
    bool attached = ShowsText(g, d) || ShowsHuge(g, d);
    auto& rec = f.views[g];
    if (attached) UpdateRec(f, g, d, rec);
    rec.attached = attached;
  }
}

void Tick() {
  if (!g_wb) return;
  for (auto f : std::vector<std::shared_ptr<Follow>>(g_follows)) {
    DocPtr d = f->doc.lock();
    if (!d || !InDocs(d.get()) || d->path != f->path || (d->kind == DocKind::Huge) != f->huge ||
        (d->kind == DocKind::Text && !d->sdoc && !d->loading)) {
      StopFollow(f);
      continue;
    }
    if (d->loading) continue;
    bool clean = Clean(d.get());
    if (!clean) {
      if (!f->wasDirty) {
        f->wasDirty = true;
        std::lock_guard l(f->mu);
        f->suspended = true;
      }
      continue;
    }
    if (f->wasDirty || d->size != f->appliedSize || d->mtime != f->appliedMtime || !SameFmt(d->fmt, f->appliedFmt)) {
      f->wasDirty = false;  // (saved, reloaded or reopened with another encoding: start over from the document)
      Rebase(*f, d.get());
    }
    TrackViews(*f, d.get());
  }
  // stopped readers / filter jobs: joined once finished
  for (auto it = g_stopping.begin(); it != g_stopping.end();) {
    if ((*it)->done) {
      if ((*it)->th.joinable()) (*it)->th.join();
      it = g_stopping.erase(it);
    } else ++it;
  }
  for (auto it = g_deadJobs.begin(); it != g_deadJobs.end();) {
    if ((*it)->done) {
      if ((*it)->th.joinable()) (*it)->th.join();
      it = g_deadJobs.erase(it);
    } else ++it;
  }
  uint64_t now = NowMs();
  std::erase_if(g_graveyard, [&](Grave& e) {
    if (!e.indexedSeen && e.doc->Indexed()) e.indexedSeen = now;
    return now - e.at > 1500 && ((e.indexedSeen && now - e.indexedSeen >= 200) || now - e.at > 60000);
  });
  // filters whose view was closed
  bool running = false;
  for (auto f : std::vector<std::shared_ptr<Filter>>(g_filters)) {
    DocPtr v = f->view.lock();
    if (!v || !InDocs(v.get())) {
      EndJob(*f);
      std::erase(g_filters, f);
      continue;
    }
    if (f->job) running = true;
  }
  static uint64_t lastStatus = 0;
  if (running && now - lastStatus > 250) {
    lastStatus = now;
    g_wb->UpdateStatus();
  }
  if (g_follows.empty() && g_stopping.empty() && g_deadJobs.empty() && g_graveyard.empty() && !running) {
    KillTimer(g_mainHwnd, kTimer);
    g_timerOn = false;
  }
}

void MaybeAutoFollow(Doc* d) {
  if (!d || FollowOf(d) || !IsLogDoc(d) || !AutoFollowOn() || !Followable(d) || !Clean(d) || OptedOut(d)) return;
  if (d->kind == DocKind::Text && d->size > MaxFollowBytes()) return;
  for (auto& p : g_wb->Docs())
    if (p.get() == d) {
      StartFollow(p, true);
      return;
    }
}

Doc* ActiveDoc() {
  EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr;
  return g ? g->Current() : nullptr;
}
DocPtr ActivePtr() {
  EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr;
  return g ? g->CurrentPtr() : nullptr;
}

wstring FollowState(Doc* d) {
  if (!d) return L"error: no document";
  Follow* f = FollowOf(d);
  EditorGroup* g = g_wb->ActiveGroup();
  wstring s = Format(L"follow=%d", f ? 1 : 0);
  if (f) {
    std::lock_guard l(f->mu);
    s += Format(L" auto=%d engaged=%d paused=%d offset=%llu carry=%zu inflight=%d suspended=%d updates=%llu bytes=%llu "
                L"replaces=%llu",
                f->autoMode ? 1 : 0, f->engaged ? 1 : 0, ViewAtEnd(g, d) ? 0 : 1, (unsigned long long)f->offset,
                f->carry.size(), f->inflight ? 1 : 0, f->suspended ? 1 : 0, (unsigned long long)f->updates,
                (unsigned long long)f->bytes, (unsigned long long)f->replaces);
  }
  s += Format(L" kind=%s dirty=%d size=%llu enc=%s", d->kind == DocKind::Huge ? L"huge" : L"text", d->dirty ? 1 : 0,
              (unsigned long long)d->size, EncName(d->fmt).c_str());
  if (d->kind == DocKind::Text && d->sdoc) {
    HelperOn ho(d->sdoc);
    s += Format(L" len=%lld lines=%lld", (long long)ho.h(SCI_GETLENGTH), (long long)ho.h(SCI_GETLINECOUNT));
  } else if (d->huge)
    s += Format(L" lines=%llu indexed=%d", (unsigned long long)d->huge->LineCount(), d->huge->Indexed() ? 1 : 0);
  if (ShowsText(g, d)) {
    const Sci& v = g->sci;
    RECT rc{};
    GetClientRect(v.hwnd, &rc);
    s += Format(L" caretLine=%lld first=%lld onScreen=%lld atEnd=%d lineH=%lld clientH=%ld", (long long)v(SCI_LINEFROMPOSITION, v(SCI_GETCURRENTPOS)),
                (long long)v(SCI_GETFIRSTVISIBLELINE), (long long)v(SCI_LINESONSCREEN), ViewAtEnd(g, d) ? 1 : 0,
                (long long)v(SCI_TEXTHEIGHT, 0), rc.bottom);
  } else if (ShowsHuge(g, d))
    s += Format(L" caretLine=%llu atEnd=%d", (unsigned long long)g->huge->CaretLine(), g->huge->AtEnd() ? 1 : 0);
  return s;
}

wstring FilterState(Filter* f) {
  if (!f) return L"none";
  DocPtr v = f->view.lock();
  sptr_t lines = 0;
  if (v && v->sdoc) {
    HelperOn ho(v->sdoc);
    lines = ho.h(SCI_GETLINECOUNT);
  }
  uint64_t pct = f->job ? std::min<uint64_t>(100, f->job->progress * 100 / std::max<uint64_t>(1, f->job->total)) : 100;
  return Format(L"running=%d progress=%llu matches=%llu viewLines=%lld doneLines=%llu tail=%d complete=%d cancelled=%d "
                L"capped=%d stale=%d title=%s",
                f->job ? 1 : 0, (unsigned long long)pct, (unsigned long long)f->matches, (long long)lines,
                (unsigned long long)f->doneLines, f->tailListed ? 1 : 0, f->complete ? 1 : 0, f->cancelled ? 1 : 0,
                f->capped ? 1 : 0, f->stale ? 1 : 0, v ? v->title.c_str() : L"");
}

// Compares the text of d with its file decoded now (test hook).
wstring Verify(Doc* d) {
  if (!d || d->kind != DocKind::Text || !d->sdoc) return L"error: not a text document";
  string data;
  if (!ReadAll(d->path, data)) return L"error: cannot read";
  size_t bom = 0;
  DetectBom(data.data(), std::min<size_t>(4, data.size()), &bom);
  if (d->fmt.enc == Enc::UTF8) bom = 0;
  Decoder dec{d->fmt, {}};
  string disk = dec.Feed(std::string_view(data).substr(std::min(bom, data.size())));
  string text;
  {
    HelperOn ho(d->sdoc);
    text = ho.h.All();
  }
  if (text == disk) return Format(L"equal len=%zu", text.size());
  size_t i = 0;
  while (i < text.size() && i < disk.size() && text[i] == disk[i]) i++;
  return Format(L"differ at=%zu doc=%zu disk=%zu", i, text.size(), disk.size());
}

}  // namespace

// ---------------------------------------------------------------- public
bool DiskChanged(Doc* d) {
  auto f = FollowPtr(d);
  if (!f || !Followable(d) || !Clean(d) || f->wasDirty) return false;
  {
    std::lock_guard l(f->mu);
    f->kick = true;
  }
  f->cv.notify_all();
  return true;
}

void ToggleFollow(const DocPtr& d) {
  if (!d) return;
  auto f = FollowPtr(d.get());
  if (f && f->engaged) {
    StopFollow(f);
    g_optOut.push_back(d);
    g_wb->UpdateStatus();
    return;
  }
  if (!Followable(d.get())) {
    g_wb->Notify(d->loading ? L"文件仍在加载，稍后再试。" : L"只有磁盘上的文本文件可以跟随。", 1);
    return;
  }
  if (d->kind == DocKind::Text && d->size > MaxFollowBytes()) {
    g_wb->Notify(Format(L"文件超过 %d MB（[log] maxFollowMB），不跟随。", (int)(MaxFollowBytes() >> 20)), 1);
    return;
  }
  if (!f) f = StartFollow(d, false);
  if (!f) return;
  f->engaged = true;
  f->autoMode = false;
  if (!Clean(d.get())) g_wb->Notify(L"文件有未保存的更改：保存或还原后才会跟随。", 1);
  EditorGroup* g = g_wb->ActiveGroup();
  if (g && g->Current() == d.get()) MoveToEnd(g, d.get());
  DiskChanged(d.get());  // (looks at the file now)
  g_wb->UpdateStatus();
}

void OpenFilterBar(const DocPtr& dIn) {
  DocPtr d = dIn;
  wstring seed;
  if (Filter* vf = FilterOfView(d.get())) {
    seed = vf->opts.text;
    d = vf->src.lock();
  }
  if (!d || (d->kind != DocKind::Text && d->kind != DocKind::Huge) || d->binary) {
    if (g_wb) g_wb->Notify(d || !FilterOfView(dIn.get()) ? L"只能筛选文本文档的行。" : L"筛选的源文档已关闭：请重新打开它再筛选。", 1);
    return;
  }
  FilterBar* b = Bar();
  if (!b) return;
  if (seed.empty()) {
    if (auto f = FilterOfSource(d.get())) seed = f->opts.text;
    EditorGroup* g = g_wb->ActiveGroup();
    if (g && g->Current() == d.get()) {
      wstring sel = g->SelectedText();
      if (!sel.empty() && sel.size() < 200 && sel.find_first_of(L"\r\n") == wstring::npos) seed = sel;
    }
  }
  b->Open(d, seed);
}

void RegisterCommands() {
  auto textDoc = [] {
    Doc* d = ActiveDoc();
    return d && (d->kind == DocKind::Text || d->kind == DocKind::Huge) && !d->binary;
  };
  cmds::Add(L"log.toggleFollow", L"日志: 跟随文件末尾", L"", [] { ToggleFollow(ActivePtr()); }, [] {
    Doc* d = ActiveDoc();
    return d && !d->path.empty() && (d->kind == DocKind::Text || d->kind == DocKind::Huge) && !d->binary;
  });
  cmds::Add(L"log.filterLines", L"日志: 筛选行...", L"Ctrl+K Ctrl+L", [] { OpenFilterBar(ActivePtr()); }, textDoc);
  cmds::Add(L"log.cancelFilter", L"日志: 取消筛选", L"", [] {
    for (auto& f : g_filters)
      if (f->job) {
        EndJob(*f);
        f->cancelled = true;
      }
    g_wb->UpdateStatus();
  }, [] { return std::any_of(g_filters.begin(), g_filters.end(), [](auto& f) { return f->job != nullptr; }); });
  auto& jump = cmds::Add(L"log.jumpToSource", L"日志: 跳转到源文件中的该行", L"Enter", [] { JumpFromActive(); }, [] {
    EditorGroup* g = g_wb->ActiveGroup();
    if (!g || GetFocus() != g->sci.hwnd || g->sci(SCI_AUTOCACTIVE)) return false;
    Doc* d = g->Attached();
    return d && g->Current() == d && FilterOfView(d) != nullptr;
  });
  jump.palette = false;
}

void AddStatusItems(std::vector<StatusItem>& left, std::vector<StatusItem>& right, Doc* d) {
  if (d && d->kind == DocKind::Huge) MaybeAutoFollow(d);  // (text documents: when their view updates)
  if (Follow* f = FollowOf(d); f && f->engaged) {
    EditorGroup* g = g_wb->ActiveGroup();
    bool paused = !ViewAtEnd(g, d);
    std::lock_guard l(f->mu);
    StatusItem it;
    it.icon = ic::ArrowDown;
    it.text = paused ? L"跟随 (已暂停)" : f->suspended ? L"跟随 (未保存)" : L"跟随";
    it.tip = f->suspended ? L"文件有未保存的更改，暂不跟随：保存或还原后继续。\n点击停止跟随"
             : paused     ? L"已暂停跟随文件末尾：光标不在最后一行，或视图已向上滚动。\n按 Ctrl+End 或滚动到底部继续；点击停止跟随"
                          : L"正在跟随文件末尾：新追加到文件的内容会自动显示。\n向上滚动或把光标移离最后一行会暂停；点击停止跟随";
    std::weak_ptr<Doc> wd = f->doc;
    it.onClick = [wd] {
      if (auto dd = wd.lock()) ToggleFollow(dd);
    };
    right.push_back(std::move(it));
  }
  for (auto& f : g_filters) {
    if (!f->job || NowMs() - f->job->started < 200) continue;
    StatusItem it;
    it.icon = ic::Sync;
    uint64_t pct = std::min<uint64_t>(99, f->job->progress * 100 / std::max<uint64_t>(1, f->job->total));
    it.text = Format(L"筛选 %llu%%", (unsigned long long)pct);
    it.tip = Format(L"正在筛选 %s 的行（已找到 %s 行）\n点击取消", f->srcTitle.c_str(), FormatCount(f->matches).c_str());
    std::weak_ptr<Filter> wf = f;
    it.onClick = [wf] {
      if (auto ff = wf.lock()) {
        EndJob(*ff);
        ff->cancelled = true;
        g_wb->UpdateStatus();
      }
    };
    left.push_back(std::move(it));
    break;
  }
  if (Filter* f = FilterOfView(d)) {
    StatusItem it;
    it.icon = ic::Filter;
    it.text = Format(L"%s 行匹配", FormatCount(f->matches).c_str());
    if (f->job) it.text += L"…";
    if (f->capped) it.text += L" (已达上限)";
    else if (f->cancelled) it.text += L" (已取消)";
    else if (f->stale) it.text += L" (源已更改)";
    it.tip = L"筛选 " + (f->srcPath.empty() ? f->srcTitle : f->srcPath) + L"\n条件: " + f->opts.text + L" (" +
             OptsText(f->opts) + L")\nEnter、双击或点击行号: 跳转到源文件中的该行\n点击重新筛选";
    if (f->stale) it.tip += L"\n源文件在筛选后被编辑过，新增的行不再自动加入：请重新筛选。";
    std::weak_ptr<Doc> wv = f->view;
    it.onClick = [wv] {
      if (auto v = wv.lock()) OpenFilterBar(v);
    };
    right.push_back(std::move(it));
  }
}

void EditorNotify(EditorGroup* g, SCNotification* n) {
  switch (n->nmhdr.code) {
    case SCN_UPDATEUI: {
      Doc* d = g->Attached();
      if (!d || g->Current() != d) break;
      Decorate(g);
      if (d->kind == DocKind::Text) MaybeAutoFollow(d);
      for (auto& f : std::vector<std::shared_ptr<Follow>>(g_follows)) {
        auto& rec = f->views[g];
        if (f->raw != d) {
          rec.attached = false;
          continue;
        }
        UpdateRec(*f, g, d, rec);
      }
      break;
    }
    case SCN_PAINTED:  // (the theme changed: the indicator looks follow it)
      if (g_styled.count(g->sci.hwnd) && NeedsStyles(g->sci)) Decorate(g);
      break;
    case SCN_DOUBLECLICK: {
      Doc* d = g->Attached();
      if (!d || !FilterOfView(d)) break;
      sptr_t line = n->line;
      std::weak_ptr<Doc> wv;
      for (auto& f : g_filters)
        if (f->viewRaw == d) wv = f->view;
      RunOnUI([wv, line, g] {
        DocPtr v = wv.lock();
        for (int i = 0; i < g_wb->GroupCount(); i++)
          if (g_wb->Group(i) == g && v && g->Current() == v.get()) JumpTo(v.get(), line, g);
      });
      break;
    }
    case SCN_INDICATORRELEASE: {
      Doc* d = g->Attached();
      if (!d || !FilterOfView(d)) break;
      if (!(g->sci(SCI_INDICATORALLONFOR, n->position) & (1 << kIndNum))) break;
      sptr_t line = g->sci(SCI_LINEFROMPOSITION, n->position);
      std::weak_ptr<Doc> wv;
      for (auto& f : g_filters)
        if (f->viewRaw == d) wv = f->view;
      RunOnUI([wv, line, g] {
        DocPtr v = wv.lock();
        for (int i = 0; i < g_wb->GroupCount(); i++)
          if (g_wb->Group(i) == g && v && g->Current() == v.get()) JumpTo(v.get(), line, g);
      });
      break;
    }
  }
}

void AddTabMenu(HMENU m, Doc* d) {
  if (!d || (d->kind != DocKind::Text && d->kind != DocKind::Huge) || d->binary) return;
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  if (!d->path.empty()) {
    Follow* f = FollowOf(d);
    AppendMenuW(m, MF_STRING | (f && f->engaged ? MF_CHECKED : 0), 70, L"跟随文件末尾");
  }
  AppendMenuW(m, MF_STRING, 71, L"筛选行...\tCtrl+K Ctrl+L");
}

void TabMenuPick(int id, const DocPtr& d) {
  if (id == 70) ToggleFollow(d);
  else if (id == 71) OpenFilterBar(d);
}

void Shutdown() {
  for (auto& f : g_follows) f->stop = true, f->cv.notify_all();
  for (auto& f : g_filters)
    if (f->job) f->job->cancel = true;
  for (auto& j : g_deadJobs) j->cancel = true;
  // A reader may be stuck in CreateFile / ReadFile (a file on a share that stopped answering): its I/O is cancelled,
  // and what does not finish within ~2 s is let go (detached) rather than holding the window open.
  struct T {
    job::Thread* th;
    const std::atomic<bool>* done;
  };
  std::vector<T> all;
  for (auto& f : g_follows) all.push_back({&f->th, &f->done});
  for (auto& f : g_stopping) all.push_back({&f->th, &f->done});
  for (auto& f : g_filters)
    if (f->job) all.push_back({&f->job->th, &f->job->done});
  for (auto& j : g_deadJobs) all.push_back({&j->th, &j->done});
  uint64_t until = NowMs() + 2000;
  for (;;) {
    bool waiting = false;
    for (auto& t : all)
      if (t.th->joinable() && !*t.done) {
        waiting = true;
        CancelSynchronousIo(t.th->native_handle());
      }
    if (!waiting || NowMs() > until) break;
    Sleep(10);
  }
  for (auto& t : all)
    if (t.th->joinable()) {
      if (*t.done) t.th->join();
      else t.th->detach();
    }
  g_follows.clear();
  g_stopping.clear();
  g_deadJobs.clear();
  for (auto& f : g_filters) f->job.reset();
  if (g_timerOn && g_mainHwnd) KillTimer(g_mainHwnd, kTimer);
  g_timerOn = false;
}

wstring Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  EditorGroup* g = g_wb->ActiveGroup();
  DocPtr d = ActivePtr();
  if (op == L"state") return FollowState(d.get());
  if (op == L"follow") {
    if (!d) return L"error: no document";
    Follow* f = FollowOf(d.get());
    bool want = rest != L"0";
    if (want != (f && f->engaged)) ToggleFollow(d);
    return FollowState(d.get());
  }
  if (op == L"filter") {  // filter <flags|-> <text>: c match case, r regex, v invert
    if (!d) return L"error: no document";
    size_t s2 = rest.find(L' ');
    wstring flags = rest.substr(0, s2), text = s2 == wstring::npos ? L"" : rest.substr(s2 + 1);
    FilterOpts o;
    o.text = text;
    o.matchCase = flags.find(L'c') != wstring::npos;
    o.regex = flags.find(L'r') != wstring::npos;
    o.invert = flags.find(L'v') != wstring::npos;
    return Filter_(d, o, true);
  }
  if (op == L"filterstate") {
    Filter* f = FilterOfView(d.get());
    if (!f) {
      auto fs = FilterOfSource(d.get());
      f = fs.get();
    }
    if (!f && !g_filters.empty()) f = g_filters.back().get();
    return FilterState(f);
  }
  if (op == L"cancel") {
    for (auto& f : g_filters)
      if (f->job) EndJob(*f), f->cancelled = true;
    g_wb->UpdateStatus();
    return L"ok";
  }
  if (op == L"jump") {  // jump <view line, 1-based> (or the caret's line)
    if (!g || !d || !FilterOfView(d.get())) return L"error: not a filter view";
    if (!rest.empty()) {
      sptr_t l = _wtoi(rest.c_str()) - 1;
      g->sci(SCI_GOTOLINE, l);
    }
    return JumpFromActive();
  }
  if (op == L"enter") {  // the Enter key as the key handler sees it
    return cmds::HandleKey(VK_RETURN, 0, false) ? L"handled" : L"passed";
  }
  if (op == L"viewtext") {  // viewtext [max lines]
    Filter* f = FilterOfView(d.get());
    if (!f) f = FilterOfSource(d.get()).get();
    DocPtr v = f ? f->view.lock() : nullptr;
    if (!v || !v->sdoc) return L"error: no filter view";
    HelperOn ho(v->sdoc);
    sptr_t max = rest.empty() ? 50 : _wtoi(rest.c_str());
    sptr_t lines = std::min<sptr_t>(ho.h(SCI_GETLINECOUNT), max);
    return Widen(ho.h.Text(0, ho.h(SCI_POSITIONFROMLINE, lines)));
  }
  if (op == L"bar") {
    if (rest == L"close") {
      if (g_bar) g_bar->Close(true);
      return L"ok";
    }
    OpenFilterBar(d);
    if (g_bar && !rest.empty()) g_bar->input->SetText(rest);
    return g_bar ? g_bar->State() : L"error: no bar";
  }
  if (op == L"barstate") return g_bar ? g_bar->State() : L"open=0";
  if (op == L"bartext") {
    if (!g_bar || !g_bar->open) return L"error: bar closed";
    g_bar->input->SetText(rest);
    return g_bar->State();
  }
  if (op == L"barkey") {  // enter | esc | up | down | altc | altr | altx
    if (!g_bar || !g_bar->open) return L"error: bar closed";
    if (rest == L"enter") g_bar->OnKey(VK_RETURN, 0);
    else if (rest == L"esc") g_bar->OnKey(VK_ESCAPE, 0);
    else if (rest == L"up") g_bar->OnKey(VK_UP, 0);
    else if (rest == L"down") g_bar->OnKey(VK_DOWN, 0);
    else if (rest == L"altc") SendMessageW(g_bar->input->hwnd, WM_SYSKEYDOWN, 'C', 0);
    else if (rest == L"altr") SendMessageW(g_bar->input->hwnd, WM_SYSKEYDOWN, 'R', 0);
    else if (rest == L"altx") SendMessageW(g_bar->input->hwnd, WM_SYSKEYDOWN, 'X', 0);
    else return L"error: unknown key";
    return g_bar->State();
  }
  if (op == L"deco") {  // the log colors of the visible lines: "<line>: <ind>@<col>+<len> ..."
    if (!g || !d || g->Attached() != d.get()) return L"error: no text view";
    Decorate(g);
    const Sci& s = g->sci;
    sptr_t top = s(SCI_GETFIRSTVISIBLELINE);
    sptr_t first = s(SCI_DOCLINEFROMVISIBLE, top);
    sptr_t last = std::min<sptr_t>(s(SCI_GETLINECOUNT) - 1, s(SCI_DOCLINEFROMVISIBLE, top + s(SCI_LINESONSCREEN) - 1));
    if (!rest.empty()) last = std::min<sptr_t>(last, first + _wtoi(rest.c_str()) - 1);
    static const wchar_t* names[] = {L"err", L"warn", L"dim", L"info", L"time", L"num", L"match"};
    wstring out;
    for (sptr_t line = first; line <= last; line++) {
      sptr_t ls = s(SCI_POSITIONFROMLINE, line), le = s(SCI_GETLINEENDPOSITION, line);
      wstring row = Format(L"%lld:", (long long)line + 1);
      for (int ind = kIndErr; ind <= kIndMatch; ind++) {
        sptr_t p = ls;
        while (p < le) {
          sptr_t a = s(SCI_INDICATORVALUEAT, ind, p) ? p : s(SCI_INDICATOREND, ind, p);
          if (a >= le || a < p) break;
          sptr_t b = std::min(le, (sptr_t)s(SCI_INDICATOREND, ind, a));
          if (b <= a) break;
          row += Format(L" %s@%lld+%lld", names[ind - kIndErr], (long long)(a - ls), (long long)(b - a));
          p = b;
        }
      }
      out += row + L"\n";
    }
    return out;
  }
  if (op == L"classify") {  // classify <text>: the level of a line
    string u = Narrow(rest);
    LineClass c = Classify(u.data(), (int)u.size());
    static const wchar_t* lv[] = {L"none", L"err", L"warn", L"dbg", L"info"};
    return Format(L"lvl=%s ts=%d info=%d", lv[c.lvl], c.tsEnd, c.infoA);
  }
  if (op == L"verify") return Verify(d.get());
  if (op == L"scroll") {  // scroll top | end | up [n] (the view only; the caret stays)
    if (!g || !d) return L"error: no view";
    if (d->kind == DocKind::Huge) return L"error: text views only";
    if (rest == L"top") g->sci(SCI_SETFIRSTVISIBLELINE, 0);
    else if (rest == L"end") g->sci(SCI_SETFIRSTVISIBLELINE, g->sci(SCI_GETLINECOUNT));
    else if (rest.rfind(L"up", 0) == 0) g->sci(SCI_LINESCROLL, 0, -std::max(1, _wtoi(rest.c_str() + 2)));
    return FollowState(d.get());
  }
  if (op == L"caret") {  // caret up | end | top: as the keys would
    if (!g || !d) return L"error: no view";
    if (d->kind == DocKind::Huge) {
      if (rest == L"end") g->huge->ShowEnd();
      else if (rest == L"up") g->huge->GotoLine(g->huge->CaretLine() ? g->huge->CaretLine() - 1 : 0);
      else g->huge->GotoLine(0);
    } else {
      g->sci(rest == L"end" ? SCI_DOCUMENTEND : rest == L"up" ? SCI_LINEUP : SCI_DOCUMENTSTART);
    }
    return FollowState(d.get());
  }
  if (op == L"note") return g_lastNote;
  if (op == L"menu") {  // the tab menu items for the active document
    HMENU m = CreatePopupMenu();
    AddTabMenu(m, d.get());
    wstring s;
    for (int i = 0; i < GetMenuItemCount(m); i++) {
      wchar_t buf[128] = {};
      GetMenuStringW(m, i, buf, 128, MF_BYPOSITION);
      UINT st = GetMenuState(m, i, MF_BYPOSITION);
      if (buf[0]) s += Format(L"%s%s\n", buf, (st & MF_CHECKED) ? L" [checked]" : L"");
    }
    DestroyMenu(m);
    return s.empty() ? L"none" : s;
  }
  if (op == L"menupick") {
    TabMenuPick(_wtoi(rest.c_str()), d);
    return L"ok";
  }
  if (op == L"threads") {
    return Format(L"follows=%zu stopping=%zu filters=%zu deadJobs=%zu graveyard=%zu timer=%d", g_follows.size(),
                  g_stopping.size(), g_filters.size(), g_deadJobs.size(), g_graveyard.size(), g_timerOn ? 1 : 0);
  }
  return L"error: unknown log op " + op;
}

}  // namespace logview
