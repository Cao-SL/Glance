#include "blame.h"

#include <ctime>

#include "editor.h"
#include "gfx.h"
#include "proc.h"
#include "scm.h"
#include "textio.h"
#include "workbench.h"

namespace blame {
namespace {

// Relative style numbers (the margin style offset of each view points at its extended styles). Two shades
// alternate between neighbouring runs; T: date and author, H: the hash (dimmer), U: "未提交";
// S0..S5: the age strip at the left edge (newest strongest), SU: the strip of uncommitted lines.
enum : unsigned char { kT0 = 0, kT1, kH0, kH1, kU0, kU1, kS0, kSU = kS0 + 6 };
static_assert(kSU + 1 == kStyleCount);

constexpr DWORD kEditDelay = 1000;  // re-blame this long after the last edit
constexpr const char* kZwsp = "\xE2\x80\x8B";  // zero width: the run's shade fills the line (first style)
constexpr int kAuthorCells = 16;

std::vector<std::weak_ptr<Doc>> g_docs;  // documents that had blame switched on
UINT_PTR g_timer = 0;

uint32_t Blend(uint32_t bg, uint32_t c, int alpha) {
  auto ch = [&](int sh) {
    int a = (bg >> sh) & 255, b = (c >> sh) & 255;
    return (uint32_t)((a * (255 - alpha) + b * alpha + 127) / 255) << sh;
  };
  return ch(16) | ch(8) | ch(0);
}

uint32_t ShadeBg(int parity) {
  const Theme& t = g_theme;
  return t.dark ? Blend(t.edBg, 0xFFFFFF, parity ? 0x13 : 0x09) : Blend(t.edBg, 0x000000, parity ? 0x0F : 0x07);
}
uint32_t UncommittedRgb() { return g_theme.dark ? 0x3794FF : 0x005FB8; }
uint32_t HeatRgb() { return g_theme.dark ? 0xF0883E : 0xE36209; }
constexpr int kAgeAlpha[6] = {255, 200, 150, 110, 75, 45};

string DateText(int64_t t, bool withTime) {
  time_t tt = (time_t)t;
  tm lt{};
  if (localtime_s(&lt, &tt) != 0) return "?";
  char buf[32];
  strftime(buf, sizeof buf, withTime ? "%Y-%m-%d %H:%M" : "%Y-%m-%d", &lt);
  return buf;
}

wstring RelTime(int64_t t) {
  int64_t s = (int64_t)time(nullptr) - t;
  if (s < 60) return L"刚刚";
  if (s < 3600) return Format(L"%d 分钟前", (int)(s / 60));
  if (s < 86400) return Format(L"%d 小时前", (int)(s / 3600));
  if (s < 86400 * 30) return Format(L"%d 天前", (int)(s / 86400));
  if (s < 86400 * 365) return Format(L"%d 个月前", (int)(s / (86400 * 30)));
  return Format(L"%d 年前", (int)(s / (86400 * 365)));
}

int AgeBucket(int64_t t, int64_t now) {
  int64_t days = (now - t) / 86400;
  return days <= 7 ? 0 : days <= 30 ? 1 : days <= 90 ? 2 : days <= 365 ? 3 : days <= 3 * 365 ? 4 : 5;
}

// At most `cells` columns (CJK and other wide characters count two).
wstring Truncate(const wstring& s, int cells) {
  int n = 0;
  for (size_t i = 0; i < s.size(); i++) {
    int w = s[i] >= 0x1100 ? 2 : 1;
    if (n + w > cells) {
      wstring r = s.substr(0, i);
      while (!r.empty() && n + 1 > cells) {  // room for the ellipsis
        n -= r.back() >= 0x1100 ? 2 : 1;
        r.pop_back();
      }
      return r + L"…";
    }
    n += w;
  }
  return s;
}

bool IsHex(std::string_view s) {
  for (char c : s)
    if (!isxdigit((unsigned char)c)) return false;
  return !s.empty();
}

// `git blame --porcelain`: a header "<hash> <orig line> <final line> [<count>]" per line, the commit's
// fields the first time it appears, then the line itself after a tab.
std::shared_ptr<Data> Parse(const string& out) {
  auto data = std::make_shared<Data>();
  std::unordered_map<string, int> index;
  int cur = -1, finalLine = 0;
  int more = 0;  // git ends lines at \n only: the lines the editor has more so far, one for each \r of its own
  size_t i = 0;
  while (i < out.size()) {
    size_t e = out.find('\n', i);
    if (e == string::npos) e = out.size();
    std::string_view l(out.data() + i, e - i);
    i = e + 1;
    if (l.empty()) continue;
    if (l[0] == '\t') {
      if (cur >= 0 && finalLine >= 1) {
        const int first = finalLine - 1 + more;
        l.remove_prefix(1);
        for (size_t p = 0; (p = l.find('\r', p)) != l.npos; p++)
          if (p + 1 < l.size() && l[p + 1]) more++;  // (last: \r\n; before a 0: UTF-16)
        if ((int)data->lines.size() < finalLine + more) data->lines.resize(finalLine + more, -1);
        std::fill(data->lines.begin() + first, data->lines.begin() + finalLine + more, cur);
      }
      continue;
    }
    if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
    size_t sp = l.find(' ');
    if ((sp == 40 || sp == 64) && IsHex(l.substr(0, sp))) {
      string h(l.substr(0, sp));
      auto it = index.find(h);
      if (it == index.end()) {
        Commit c;
        c.hash = h;
        c.uncommitted = h.find_first_not_of('0') == string::npos;
        it = index.emplace(h, (int)data->commits.size()).first;
        data->commits.push_back(std::move(c));
      }
      cur = it->second;
      int orig = 0;
      finalLine = 0;
      sscanf_s(string(l.substr(sp + 1)).c_str(), "%d %d", &orig, &finalLine);
      continue;
    }
    if (cur < 0) continue;
    Commit& c = data->commits[cur];
    auto val = [&](std::string_view key, auto&& set) {
      if (l.size() >= key.size() && l.substr(0, key.size()) == key) {
        set(l.substr(key.size()));
        return true;
      }
      return false;
    };
    val("author ", [&](std::string_view v) { c.author = Widen(v); }) ||
        val("author-time ", [&](std::string_view v) { c.time = _atoi64(string(v).c_str()); }) ||
        val("summary ", [&](std::string_view v) { c.summary = Widen(v); }) ||
        val("filename ", [&](std::string_view v) { c.filename = Widen(v); }) ||
        val("previous ", [&](std::string_view v) {
          size_t s2 = v.find(' ');
          if (s2 != string::npos) c.prevFile = Widen(v.substr(s2 + 1));
        });
  }
  return data;
}

// Margin text and style bytes of every line: the first line of each run carries the label.
void Build(Data& d) {
  int64_t now = (int64_t)time(nullptr);
  for (auto& c : d.commits) {
    if (c.uncommitted) {
      c.head = " 未提交";
      continue;
    }
    c.age = AgeBucket(c.time, now);
    c.head = " " + c.hash.substr(0, 7);
    c.label = "  " + DateText(c.time, false) + "  " + Narrow(Truncate(c.author, kAuthorCells));
  }
  size_t n = d.lines.size();
  d.text.resize(n);
  d.styles.resize(n);
  int run = -1;
  for (size_t i = 0; i < n; i++) {
    int ci = d.lines[i];
    if (ci < 0) continue;
    bool first = i == 0 || d.lines[i - 1] != ci;
    if (first) run++;
    const Commit& c = d.commits[ci];
    int p = run & 1;
    unsigned char t = (unsigned char)(kT0 + p), strip = (unsigned char)(c.uncommitted ? kSU : kS0 + c.age);
    string& s = d.text[i];
    string& st = d.styles[i];
    s = kZwsp;
    st.assign(s.size(), (char)t);
    s += ' ';
    st += (char)strip;
    if (first) {
      s += c.head;
      st.append(c.head.size(), (char)(c.uncommitted ? kU0 + p : kH0 + p));
      s += c.label;
      st.append(c.label.size(), (char)t);
    }
  }
  d.runs = run + 1;
}

struct Result {
  int err = 0;  // 0 ok, 1 not in a repository, 2 not committed, 3 other
  wstring msg, top, rel;
  string head;
  std::shared_ptr<Data> data;
};

Result Run(wstring top, const wstring& path, const string* input) {
  Result r;
  if (top.empty()) {  // a file outside the workspace's repositories: look for its own
    ProcResult t = Git(PathParent(path), L"rev-parse --show-toplevel");
    wstring s = Trim(Widen(t.out));
    if (!t.ok() || s.empty()) return r.err = 1, r;
    std::replace(s.begin(), s.end(), L'/', L'\\');
    top = s;
  }
  r.top = top;
  r.rel = PathRel(path, top);
  std::replace(r.rel.begin(), r.rel.end(), L'\\', L'/');
  ProcResult h = Git(top, L"rev-parse HEAD");
  if (h.ok()) r.head = h.out.substr(0, h.out.find_first_of("\r\n"));
  wstring args = L"blame --porcelain ";
  if (input) args += L"--contents - ";
  ProcResult b = Git(top, args + L"-- " + QuoteArg(r.rel), input);
  if (!b.ok()) {
    r.msg = Trim(Widen(b.err));
    if (r.msg.find(L"no such path") != wstring::npos || r.msg.find(L"no such ref") != wstring::npos ||
        r.msg.find(L"bad revision") != wstring::npos || r.head.empty())
      r.err = 2;
    else if (r.msg.find(L"not a git repository") != wstring::npos)
      r.err = 1;
    else
      r.err = 3;
    return r;
  }
  r.data = Parse(b.out);
  Build(*r.data);
  return r;
}

template <class F>
void ForViews(Doc* d, F&& f) {
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (EditorGroup* g = g_wb->Group(i); g && g->Attached() == d) f(*g);
}

// Runs f with a view of d's Scintilla document (margin text belongs to the document).
template <class F>
void WithSci(Doc* d, F&& f) {
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (EditorGroup* g = g_wb->Group(i); g && g->Attached() == d) return f(g->sci);
  if (!d->sdoc) return;
  Sci& h = HelperSci();
  h(SCI_SETDOCPOINTER, 0, d->sdoc);
  f(h);
  h(SCI_SETDOCPOINTER, 0, 0);
}

void UpdateViews(Doc* d) {
  ForViews(d, [](EditorGroup& g) { g.UpdateBlameMargin(); });
}

// Puts the margin text of st.data into d, touching only the lines whose text or looks changed (Scintilla
// keeps each line's text with the line, so after edits most lines are already right).
void ApplyMargin(Doc* d) {
  auto data = d->blame ? d->blame->data : nullptr;
  WithSci(d, [&](Sci& s) {
    sptr_t lc = s(SCI_GETLINECOUNT);
    size_t n = data ? data->text.size() : 0;
    string cur, curSt;
    for (sptr_t l = 0; l < lc; l++) {
      const string* t = (size_t)l < n ? &data->text[(size_t)l] : nullptr;
      sptr_t len = s(SCI_MARGINGETTEXT, l, 0);
      if (!t || t->empty()) {
        if (len > 0) s(SCI_MARGINSETTEXT, l, 0);
        continue;
      }
      const string& sty = data->styles[(size_t)l];
      if ((size_t)len == t->size()) {
        cur.assign((size_t)len + 1, 0);
        s(SCI_MARGINGETTEXT, l, (sptr_t)cur.data());
        cur.resize((size_t)len);
        curSt.assign((size_t)len + 1, 0);
        s(SCI_MARGINGETSTYLES, l, (sptr_t)curSt.data());
        curSt.resize((size_t)len);
        if (cur == *t && curSt == sty) continue;
      }
      s.S(SCI_MARGINSETTEXT, l, t->c_str());
      s.S(SCI_MARGINSETSTYLES, l, sty.data());
    }
  });
}

void Launch(const DocPtr& d);

void ArmTimer();
void CALLBACK TimerProc(HWND, UINT, UINT_PTR, DWORD) {
  ULONGLONG now = GetTickCount64();
  std::vector<DocPtr> due;
  for (auto& w : g_docs)
    if (DocPtr d = w.lock(); d && d->blame && d->blame->on && d->blame->due && d->blame->due <= now) {
      d->blame->due = 0;
      due.push_back(d);
    }
  for (auto& d : due) Launch(d);
  ArmTimer();
}

void ArmTimer() {
  ULONGLONG next = 0;
  g_docs.erase(std::remove_if(g_docs.begin(), g_docs.end(),
                              [](const std::weak_ptr<Doc>& w) {
                                DocPtr d = w.lock();
                                return !d || !d->blame || !d->blame->on;
                              }),
               g_docs.end());
  for (auto& w : g_docs)
    if (DocPtr d = w.lock(); d && d->blame->due && (!next || d->blame->due < next)) next = d->blame->due;
  if (!next) {
    if (g_timer) KillTimer(nullptr, g_timer);
    g_timer = 0;
    return;
  }
  ULONGLONG now = GetTickCount64();
  UINT ms = next > now ? (UINT)std::min<ULONGLONG>(next - now, 60000) : 1;
  g_timer = SetTimer(nullptr, g_timer, ms, job::UiTimer<TimerProc>);
}

void Schedule(Doc* d, DWORD delay) {
  if (!On(d)) return;
  d->blame->due = GetTickCount64() + delay;
  ArmTimer();
}

void SwitchOff(Doc* d) {
  State& st = *d->blame;
  st.on = false;
  st.gen++;  // a running request is dropped when it completes
  st.again = false;
  st.due = 0;
  st.status = 0;
  st.data.reset();
  if (d->sdoc) WithSci(d, [](Sci& s) { s(SCI_MARGINTEXTCLEARALL); });
  UpdateViews(d);
  ArmTimer();
}

void Finish(std::weak_ptr<Doc> wd, uint64_t gen, uint64_t version, Result r) {
  DocPtr d = wd.lock();
  if (!d || !d->blame) return;
  State& st = *d->blame;
  st.inflight = false;
  if (gen != st.gen || !st.on) {  // switched off (and maybe on again) meanwhile
    if (st.on && st.again) {
      st.again = false;
      Launch(d);
    }
    return;
  }
  if (r.err) {
    wstring name = L"\"" + d->title + L"\"";
    switch (r.err) {
      case 1: g_wb->Notify(name + L" 不在 Git 仓库中，无法显示逐行作者。", 1); break;
      case 2: g_wb->Notify(name + L" 还没有提交过（未跟踪或刚添加），没有可显示的逐行作者。", 1); break;
      default: g_wb->Notify(L"无法获取 blame 信息: " + r.msg, 2); break;
    }
    st.error = r.msg.empty() ? L"not in a repository" : r.msg;
    SwitchOff(d.get());
    st.status = 3;
    return;
  }
  st.top = r.top;
  st.rel = r.rel;
  st.headHash = r.head;
  st.data = r.data;
  st.version = version;
  st.status = 2;
  st.error.clear();
  if (d->sdoc) ApplyMargin(d.get());
  UpdateViews(d.get());
  if (st.again) {
    st.again = false;
    Schedule(d.get(), 0);
  }
}

void Launch(const DocPtr& d) {
  State& st = *d->blame;
  if (st.inflight) {  // one request at a time per document; the newest text is blamed when it returns
    st.again = true;
    return;
  }
  if (d->loading || !d->sdoc) return Schedule(d.get(), 300);
  st.inflight = true;
  uint64_t gen = ++st.gen, version = d->version;
  // an unsaved buffer is blamed as it would be saved (same encoding and line ends as the file)
  std::shared_ptr<string> input;
  if (d->dirty) input = std::make_shared<string>(FromUtf8(DocText(d.get()), d->fmt));
  std::weak_ptr<Doc> wd = d;
  StartJob([wd, gen, version, input, top = st.top, path = d->path] {
    Result r = Run(top, path, input.get());
    RunOnUI([wd, gen, version, r = std::move(r)]() mutable { Finish(wd, gen, version, std::move(r)); });
  }, [wd, gen, version] {
    Result r;
    r.err = 3, r.msg = kNoMemText;
    Finish(wd, gen, version, std::move(r));
  });
}

const Commit* CommitAt(Doc* d, int line) {
  if (!On(d) || !d->blame->data) return nullptr;
  // Between an edit and the blame of the new text the line numbers of the data are those of the old text:
  // pointing at a line then would name the wrong commit, so nothing answers until the margin is current.
  if (d->blame->version != d->version) return nullptr;
  const Data& data = *d->blame->data;
  if (line < 0 || line >= (int)data.lines.size() || data.lines[line] < 0) return nullptr;
  return &data.commits[data.lines[line]];
}

}  // namespace

bool On(const Doc* d) { return d && d->blame && d->blame->on; }

void Toggle(Doc* d) {
  if (!d) return;
  if (On(d)) return SwitchOff(d);
  if (d->kind == DocKind::Huge) return g_wb->Notify(L"大文件模式下不支持逐行作者 (Blame)。", 1);
  if (d->kind != DocKind::Text || d->binary) return g_wb->Notify(L"只能为文本文件显示逐行作者 (Blame)。", 1);
  if (d->path.empty()) return g_wb->Notify(L"请先保存文件，再显示逐行作者 (Blame)。", 1);
  if (d->loading || !d->sdoc) return g_wb->Notify(L"文件仍在加载，请稍后再试。", 1);
  wstring top;
  auto rs = git::RepoFor(d->path);
  if (rs->repo) {
    switch (git::DecoFor(d->path)) {
      case L'U': return g_wb->Notify(L"\"" + d->title + L"\" 尚未被 Git 跟踪，没有可显示的逐行作者。", 1);
      case L'!': return g_wb->Notify(L"\"" + d->title + L"\" 被 Git 忽略，没有可显示的逐行作者。", 1);
    }
    top = rs->top;
  }
  if (!d->blame) d->blame = std::make_shared<State>();
  State& st = *d->blame;
  st.on = true;
  st.status = 1;
  st.error.clear();
  st.data.reset();
  st.top = top;
  st.headHash.clear();
  g_docs.push_back(g_wb->Share(d));
  UpdateViews(d);  // the (empty) margin appears at once
  Launch(g_wb->Share(d));
}

void Edited(Doc* d) {
  if (On(d)) Schedule(d, kEditDelay);
}

void Reloaded(Doc* d) {
  if (!On(d)) return;
  if (d->blame->rel.empty() || !PathUnder(d->path, d->blame->top)) d->blame->top.clear();  // saved elsewhere
  Schedule(d, 100);
}

void RepoChanged() {
  std::vector<wstring> tops;
  for (auto& w : g_docs)
    if (DocPtr d = w.lock(); On(d.get()) && !d->blame->top.empty() &&
                             std::find(tops.begin(), tops.end(), d->blame->top) == tops.end())
      tops.push_back(d->blame->top);
  for (auto& top : tops)
    GitAsync(top, L"rev-parse HEAD", [top](ProcResult r) {
      string head = r.ok() ? r.out.substr(0, r.out.find_first_of("\r\n")) : string();
      for (auto& w : g_docs)
        if (DocPtr d = w.lock(); On(d.get()) && d->blame->top == top && d->blame->status == 2 && d->blame->headHash != head)
          Schedule(d.get(), 0);
    });
}

void SetupStyles(Sci& sci) {
  const Theme& t = g_theme;
  int off = (int)sci(SCI_MARGINGETSTYLEOFFSET);
  if (off < STYLE_MAX) return;  // no extended styles allocated for this view
  sptr_t size = sci(SCI_STYLEGETSIZEFRACTIONAL, STYLE_DEFAULT);
  auto style = [&](int s, uint32_t fore, uint32_t back, double scale, bool italic = false) {
    sci(SCI_STYLESETFORE, off + s, CR(fore));
    sci(SCI_STYLESETBACK, off + s, CR(back));
    sci(SCI_STYLESETSIZEFRACTIONAL, off + s, (sptr_t)(size * scale));
    sci(SCI_STYLESETITALIC, off + s, italic);
    sci(SCI_STYLESETBOLD, off + s, 0);
  };
  for (int p = 0; p < 2; p++) {
    uint32_t bg = ShadeBg(p);
    style(kT0 + p, Blend(bg, t.edFg, t.dark ? 0x98 : 0xA0), bg, 1.0);
    style(kH0 + p, Blend(bg, t.edFg, t.dark ? 0x68 : 0x70), bg, 1.0);
    style(kU0 + p, Blend(bg, UncommittedRgb(), 0xE0), bg, 1.0, true);
  }
  // the strip: one space of a tiny font, so it is a few pixels wide at any zoom / DPI (and, being small,
  // it never raises the line height)
  for (int a = 0; a < 6; a++) style(kS0 + a, t.edBg, Blend(ShadeBg(0), HeatRgb(), kAgeAlpha[a]), 0.5);
  style(kSU, t.edBg, UncommittedRgb(), 0.5);
}

int MarginWidth(Sci& sci, Doc* d) {
  if (!On(d)) return 0;
  int off = (int)sci(SCI_MARGINGETSTYLEOFFSET);
  if (off < STYLE_MAX) return 0;
  auto w = [&](int style, const string& s) { return (int)sci.S(SCI_TEXTWIDTH, off + style, s.c_str()); };
  int strip = w(kS0, " ");
  // at least room for a hash and a date (also while loading, and for an empty file): no jump for most files
  int widest = w(kH0, " 0000000") + w(kT0, "  0000-00-00  " + string(8, 'm'));
  if (auto& data = d->blame->data)
    for (auto& c : data->commits) widest = std::max(widest, w(c.uncommitted ? kU0 : kH0, c.head) + w(kT0, c.label));
  // (DirectWrite draws with glyph advances fitted to whole pixels at some sizes, a little wider than measured:
  // a few percent of slack keeps the last characters from being clipped)
  int pad = w(kT0, " ");
  return strip + widest + widest / 32 + pad;
}

int LineAtPoint(Sci& sci, Doc* d, int x, int y) {
  if (!On(d)) return -1;
  int width = (int)sci(SCI_GETMARGINWIDTHN, kMargin);
  int h = (int)sci(SCI_TEXTHEIGHT, 0);
  if (x < 0 || x >= width || y < 0 || h <= 0) return -1;
  sptr_t vis = sci(SCI_GETFIRSTVISIBLELINE) + y / h;
  sptr_t lc = sci(SCI_GETLINECOUNT);
  sptr_t lastVis = sci(SCI_VISIBLEFROMDOCLINE, lc - 1) + sci(SCI_WRAPCOUNT, lc - 1);
  if (vis >= lastVis) return -1;
  sptr_t line = sci(SCI_DOCLINEFROMVISIBLE, vis);
  return line >= 0 && line < lc ? (int)line : -1;
}

int EntryAt(Doc* d, int line) {
  if (!CommitAt(d, line)) return -1;
  const auto& lines = d->blame->data->lines;
  while (line > 0 && lines[line - 1] == lines[line]) line--;
  return line;
}

wstring Tooltip(Doc* d, int line) {
  const Commit* c = CommitAt(d, line);
  if (!c) return {};
  if (c->uncommitted) return L"尚未提交的更改\n单击与最近一次提交 (HEAD) 比较";
  wstring s = c->summary + L"\n" + c->author + L"  ·  " + Widen(DateText(c->time, true)) + L"（" + RelTime(c->time) +
              L"）\n提交 " + Widen(c->hash);
  if (!c->filename.empty() && c->filename != d->blame->rel) s += L"\n当时的路径: " + c->filename;
  return s + L"\n单击查看此提交对该文件的更改";
}

void Open(Doc* d, int line) {
  const Commit* c = CommitAt(d, line);
  if (!c) return;
  // uncommitted lines (on disk or only in the editor): the last commit against what the editor shows
  if (c->uncommitted) return g_wb->CompareWithRevisionOf(d->path, d->blame->top, L"HEAD", {d->blame->rel}, L"HEAD");
  wstring name = c->filename.empty() ? d->blame->rel : c->filename;
  OpenFileCommitChanges(d->blame->top, Widen(c->hash), c->summary, name, c->prevFile, d->path);
}

wstring Remote(EditorGroup& g, const wstring& op, const wstring& arg) {
  Doc* d = g.Current();
  if (!d || g.Attached() != d) return L"error: no text document";
  State* st = d->blame.get();
  const Data* data = st && st->data ? st->data.get() : nullptr;
  if (op == L"blame.info") {
    static const wchar_t* kStatus[] = {L"off", L"loading", L"ready", L"error"};
    return Format(L"on=%d state=%s lines=%d doclines=%d runs=%d commits=%d width=%d gen=%llu inflight=%d "
                  L"due=%d version=%llu/%llu font=%d/%d em10=%d error=%s",
                  On(d) ? 1 : 0, kStatus[st ? std::clamp(st->status, 0, 3) : 0], data ? (int)data->lines.size() : 0,
                  (int)g.sci(SCI_GETLINECOUNT), data ? data->runs : 0, data ? (int)data->commits.size() : 0,
                  (int)g.sci(SCI_GETMARGINWIDTHN, kMargin), st ? st->gen : 0ull, st && st->inflight ? 1 : 0,
                  st && st->due ? 1 : 0, st ? st->version : 0ull, d->version,
                  (int)g.sci(SCI_STYLEGETSIZEFRACTIONAL, g.sci(SCI_MARGINGETSTYLEOFFSET) + kT0),
                  (int)g.sci(SCI_STYLEGETSIZEFRACTIONAL, STYLE_DEFAULT),
                  (int)g.sci.S(SCI_TEXTWIDTH, g.sci(SCI_MARGINGETSTYLEOFFSET) + kT0, "0000000000") * 1000 +
                      (int)g.sci.S(SCI_TEXTWIDTH, STYLE_DEFAULT, "0000000000"),
                  st ? st->error.c_str() : L"");
  }
  if (op == L"blame.margins") {  // every margin of the view: type width mask sensitive
    wstring s;
    for (int m = 0; m < (int)g.sci(SCI_GETMARGINS); m++)
      s += Format(L"[%d t=%d w=%d mask=%x sens=%d] ", m, (int)g.sci(SCI_GETMARGINTYPEN, m), (int)g.sci(SCI_GETMARGINWIDTHN, m),
                  (unsigned)g.sci(SCI_GETMARGINMASKN, m), (int)g.sci(SCI_GETMARGINSENSITIVEN, m));
    return s;
  }
  int line = _wtoi(arg.c_str()) - 1;
  if (op == L"blame.line" || op == L"blame.tip") {
    if (line < 0 || line >= (int)g.sci(SCI_GETLINECOUNT)) return L"error: no such line";
    // the margin text as shown (the zero-width lead dropped, the strip shown as '|')
    sptr_t len = g.sci(SCI_MARGINGETTEXT, line, 0);
    string m((size_t)len + 1, 0);
    g.sci(SCI_MARGINGETTEXT, line, (sptr_t)m.data());
    m.resize((size_t)len);
    if (m.rfind(kZwsp, 0) == 0) m = "|" + m.substr(strlen(kZwsp) + 1);
    if (op == L"blame.tip") return Tooltip(d, line);
    const Commit* c = CommitAt(d, line);
    if (!c) return L"none margin=\"" + Widen(m) + L"\"";
    return Format(L"hash=%s author=%s date=%s summary=%s file=%s prev=%s entry=%d margin=\"%s\"",
                  Widen(c->hash).c_str(), c->uncommitted ? L"(uncommitted)" : c->author.c_str(),
                  c->uncommitted ? L"-" : Widen(DateText(c->time, true)).c_str(), c->summary.c_str(), c->filename.c_str(),
                  c->prevFile.c_str(), EntryAt(d, line) + 1, Widen(m).c_str());
  }
  if (op == L"blame.click" || op == L"blame.hover") {
    if (line < 0 || line >= (int)g.sci(SCI_GETLINECOUNT)) return L"error: no such line";
    g.sci(SCI_ENSUREVISIBLE, line);
    sptr_t vis = g.sci(SCI_VISIBLEFROMDOCLINE, line), first = g.sci(SCI_GETFIRSTVISIBLELINE);
    if (vis < first || vis >= first + g.sci(SCI_LINESONSCREEN)) g.sci(SCI_SETFIRSTVISIBLELINE, std::max<sptr_t>(0, vis - 3));
    int y = (int)g.sci(SCI_POINTYFROMPOSITION, 0, g.sci(SCI_POSITIONFROMLINE, line)) + (int)g.sci(SCI_TEXTHEIGHT, line) / 2;
    int x = (int)g.sci(SCI_GETMARGINWIDTHN, kMargin) / 2;
    LPARAM lp = MAKELPARAM(x, y);
    if (op == L"blame.hover") {  // the hover state (hand cursor, tooltip pending) as a mouse move there sets it
      SendMessageW(g.sci.hwnd, WM_MOUSEMOVE, 0, lp);
      return Format(L"hover=%d", g.BlameHovered() + 1);
    }
    g.blameClicked_ = -1;
    SendMessageW(g.sci.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    SendMessageW(g.sci.hwnd, WM_LBUTTONUP, 0, lp);
    if (g.blameClicked_ < 0) return L"error: the click missed";
    const Commit* c = CommitAt(d, g.blameClicked_);
    return Format(L"ok line=%d entry=%d hash=%s", g.blameClicked_ + 1, EntryAt(d, g.blameClicked_) + 1,
                  c ? Widen(c->hash).c_str() : L"-");
  }
  return L"error: blame.info|margins|line <n>|tip <n>|click <n>|hover <n>";
}

}  // namespace blame
