#include "notes.h"

#include "context.h"
#include "diffview.h"
#include "doc.h"
#include "editor.h"
#include "files.h"
#include "popuplist.h"
#include "settings.h"
#include "terminal.h"
#include "textio.h"
#include "workbench.h"

// The multi-line message dialog of the Git view (scm.cpp)
bool PromptText(const wstring& title, const wstring& label, wstring& value);

namespace notes {
std::function<void()> onChanged;
namespace {
constexpr size_t kMaxCode = 16 << 10, kMaxNotes = 500, kMaxText = 8000;
constexpr int kMaxShownLines = 30;  // of the code quoted in the Markdown

std::vector<Note> g_notes;  // by path, then line
wstring g_root;
bool g_loaded = false;
uint64_t g_stamp = 1, g_fileTime = 0;
constexpr uint64_t kUnread = ~0ull;  // (g_fileTime) the file is there but could not be read: tried again at the next use
bool g_unsaved = false;  // some of g_notes may not be in the file
int g_nextId = 1;
int g_owner;  // (its address says that the list is ours)

wstring StoreFile() {
  uint32_t h = 2166136261u;
  for (wchar_t ch : Lower(g_root)) h = (h ^ ch) * 16777619u;
  return PathJoin(PathJoin(PathParent(settings::Path()), L"notes"), g_root.empty() ? wstring(L"none.txt") : Format(L"%08x.txt", h));
}

string Escape(std::string_view s) {
  string o;
  for (char c : s) {
    if (c == '\\') o += "\\\\";
    else if (c == '\n') o += "\\n";
    else if (c == '\t') o += "\\t";
    else if (c != '\r') o += c;
  }
  return o;
}
string Unescape(std::string_view s) {
  string o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] != '\\' || i + 1 >= s.size()) {
      o += s[i];
      continue;
    }
    char c = s[++i];
    o += c == 'n' ? '\n' : c == 't' ? '\t' : c;
  }
  return o;
}

void Sort() {
  std::stable_sort(g_notes.begin(), g_notes.end(), [](const Note& a, const Note& b) {
    wstring x = Lower(a.path), y = Lower(b.path);
    return x != y ? x < y : a.line != b.line ? a.line < b.line : a.side < b.side;
  });
}

// The views that show notes: markers, comparisons
void Refresh() {
  if (!g_wb) return;
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (auto* g = g_wb->Group(i)) g->NotesChanged();
}

// `again`: the folder is the one g_notes is of
void Load(bool again) {
  wstring f = StoreFile();
  g_fileTime = FileTime(f);
  string data;
  const bool was = std::exchange(g_loaded, true);
  if (!ReadAll(f, data, 64u << 20) && g_fileTime) {  // (in use by another program for a moment: not "no notes")
    if (!again) g_notes.clear(), g_unsaved = false, g_stamp++;
    g_fileTime = kUnread;
    return;
  }
  std::vector<Note> before = std::exchange(g_notes, {});
  if (!again) before.clear(), g_unsaved = false;
  g_stamp++;
  for (size_t i = 0; i < data.size() && g_notes.size() < kMaxNotes;) {
    size_t e = data.find('\n', i);
    if (e == string::npos) e = data.size();
    string line = data.substr(i, e - i);
    i = e + 1;
    std::vector<string> p;
    for (size_t s = 0;;) {
      size_t t = line.find('\t', s);
      p.push_back(line.substr(s, t == string::npos ? string::npos : t - s));
      if (t == string::npos) break;
      s = t + 1;
    }
    if (p.size() < 9 || p[0] != "n") continue;
    Note n;
    n.id = g_nextId++;
    n.side = p[1] == "0" ? 0 : 1;
    n.line = std::clamp(atoi(p[2].c_str()), 1, 1 << 28), n.end = std::clamp(atoi(p[3].c_str()), n.line, 1 << 29);
    n.sent = p[4] == "1";
    n.time = strtoull(p[5].c_str(), nullptr, 10);
    n.path = Widen(Unescape(p[6]));
    n.code = Unescape(p[7]);
    n.text = Widen(Unescape(p[8]));
    if (n.path.empty() || n.text.empty()) continue;
    // (a note known already keeps its id: a list, a dialog or a marker made before still means it)
    auto old = std::find_if(before.begin(), before.end(), [&](const Note& b) { return b.time == n.time && b.side == n.side && b.code == n.code && IEq(b.path, n.path); });
    if (old != before.end()) n.id = old->id, before.erase(old);
    g_notes.push_back(std::move(n));
  }
  if (g_unsaved)  // (what could not be written is still only here)
    for (auto& n : before) g_notes.push_back(std::move(n));
  Sort();
  if (was) RunOnUI([] { Refresh(); });  // (posted: this may run while a view paints)
}

// The store of the open folder as it is now: another window on the folder may have written it.
void Ensure() {
  const wstring& root = g_wb ? g_wb->root : g_root;
  const bool same = g_loaded && IEq(root, g_root);
  if (same && FileTime(StoreFile()) == g_fileTime) return;
  g_root = root;
  Load(same);
}

void Changed() {
  g_stamp++;
  Sort();
  wstring f = StoreFile(), err;
  bool ok = true;
  if (g_fileTime == kUnread) ok = false, err = L"原有的批注文件无法读取";  // (never written over unseen)
  else if (g_notes.empty()) {
    if (!DeleteFileW(f.c_str()))
      if (const DWORD e = GetLastError(); e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) ok = false, err = LastErrorText(e);
  } else {
    string s = "glance-notes 1\n";
    for (auto& n : g_notes)
      s += Narrow(Format(L"n\t%d\t%d\t%d\t%d\t%llu\t", n.side, n.line, n.end, (int)n.sent, (unsigned long long)n.time)) + Escape(Narrow(n.path)) +
           "\t" + Escape(n.code) + "\t" + Escape(Narrow(n.text)) + "\n";
    CreateDirectoryW(PathParent(f).c_str(), nullptr);
    ok = WriteAtomic(f, s, &err);
  }
  g_unsaved = !ok;
  if (!ok && g_wb) g_wb->Notify(L"批注没有存到磁盘，关闭窗口后会丢失: " + err, 2);
  if (g_fileTime != kUnread) g_fileTime = FileTime(f);
  Refresh();
  if (g_wb) g_wb->UpdateStatus();
  if (onChanged) onChanged();
}

Note* Find(int id) {
  for (auto& n : g_notes)
    if (n.id == id) return &n;
  return nullptr;
}

std::string_view Trimmed(std::string_view s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  return s;
}

std::vector<std::string_view> SplitText(std::string_view t) {
  std::vector<std::string_view> v;
  for (size_t s = 0;;) {
    size_t e = t.find('\n', s);
    std::string_view l = t.substr(s, e == std::string_view::npos ? e : e - s);
    if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
    v.push_back(l);
    if (e == std::string_view::npos) return v;
    s = e + 1;
  }
}

// Where the note's lines are (0-based), nearest to `at`; -1 when they are gone. Compared without the space around
// them: a formatter may have re-indented them. Lines without any text are only taken at `at`. `only`: nowhere else.
int Locate(const Note& n, const std::vector<std::string_view>& lines, int at, bool only = false) {
  auto code = SplitText(n.code);
  for (auto& c : code) c = Trimmed(c);
  int cnt = (int)code.size(), last = (int)lines.size() - cnt;
  const bool cut = cnt == 1 && n.code.size() > kMaxCode - 4;  // (Create keeps the start of a line this long)
  auto same = [&](int i) {
    if (cut) return Trimmed(lines[i]).starts_with(code[0]);
    for (int k = 0; k < cnt; k++)
      if (Trimmed(lines[i + k]) != code[k]) return false;
    return true;
  };
  if (at >= 0 && at <= last && same(at)) return at;
  if (only || last < 0 || std::all_of(code.begin(), code.end(), [](std::string_view s) { return s.empty(); })) return -1;
  at = std::clamp(at, 0, last);  // (the file may be much shorter now)
  if (same(at)) return at;
  for (int d = 1; d <= last; d++) {
    if (at - d >= 0 && at - d <= last && same(at - d)) return at - d;
    if (at + d >= 0 && at + d <= last && same(at + d)) return at + d;
  }
  return -1;
}

// The lines a note is about are those of its text; more of them than are kept: the first ones find it.
int Length(const Note& n) { return n.end - n.line + 1; }

// In an open document the markers moved with the edits, so they tell which of several equal lines a note is on. A
// marker whose line says something else now tells nothing (Locate searches then).
void FollowMarkers(Doc* d, const std::vector<std::string_view>& lines) {
  if (d->notesAt.empty() || !d->sdoc) return;
  Sci& h = HelperSci();
  h(SCI_SETDOCPOINTER, 0, d->sdoc);
  for (auto& [id, handle] : d->notesAt) {
    Note* n = Find(id);
    int at = n ? (int)h(SCI_MARKERLINEFROMHANDLE, handle) : -1;
    if (at < 0 || Locate(*n, lines, at, true) < 0) continue;
    const int len = Length(*n);
    n->line = at + 1, n->end = at + len;
  }
  h(SCI_SETDOCPOINTER, 0, 0);
}

wstring Shown(const wstring& path) {
  wstring root = g_wb ? g_wb->root : L"";
  return !root.empty() && PathUnder(path, root) ? PathRel(path, root) : path;
}
wstring LinesText(const Note& n) { return n.end > n.line ? Format(L"%d-%d", n.line, n.end) : Format(L"%d", n.line); }

wstring OneLine(wstring s) {
  for (auto& c : s)
    if (c == L'\n' || c == L'\r' || c == L'\t') c = L' ';
  return Trim(s);
}

// Finds the lines of all notes on current versions again: line numbers as of now, and which are gone. Open files by
// their text, the others from the disk on a worker (this waits for it a moment; what takes longer calls `then` later).
// The new numbers are not a change worth writing: they are found again from wherever they were.
using Gone = std::unordered_set<int>;
struct Asked {
  wstring path;
  string text;
  bool read = false, ok = false;
  std::vector<std::pair<Note, int>> notes;  // and the line found (0-based, -1: gone)
};
void Follow(std::function<void(const Gone&)> then, DWORD waitMs = 150) {
  auto asked = std::make_shared<std::vector<Asked>>();
  for (auto& n : g_notes) {
    if (n.side == 0) continue;  // (an older version: its lines are what they were)
    if (asked->empty() || !IEq(asked->back().path, n.path)) {
      Asked a;
      a.path = n.path;
      if (DocPtr d = g_wb ? g_wb->FindDoc(n.path) : nullptr; d && d->kind == DocKind::Text && d->sdoc && !d->loading && !d->binary)
        a.text = DocText(d.get()), a.ok = a.read = true, FollowMarkers(d.get(), SplitText(a.text));
      asked->push_back(std::move(a));
    }
    asked->back().notes.push_back({n, -1});
  }
  auto done = [asked, then] {
    Gone gone;
    for (auto& a : *asked)
      for (auto& [n, at] : a.notes) {
        Note* now = Find(n.id);  // (changed or removed meanwhile)
        if (!now) continue;
        if (at < 0) gone.insert(n.id);
        else now->line = at + 1, now->end = at + Length(n);
      }
    then(gone);
  };
  if (asked->empty()) return done();
  RunSoon([asked] {
    for (auto& a : *asked) {
      if (!a.read) {
        string raw;
        a.ok = ReadAll(a.path, raw, 32u << 20) && DecodeText(raw, a.text);
        LoneCrToLf(a.text);  // (the lines are the editor's)
      }
      auto lines = a.ok ? SplitText(a.text) : std::vector<std::string_view>{};
      for (auto& [n, at] : a.notes) at = a.ok ? Locate(n, lines, n.line - 1) : -1;
      a.text = {};
    }
  }, done, [] { TellNoMemory(L"无法查找批注的位置"); }, waitMs);
}

bool Ask(const wstring& where, wstring& text) {
  return PromptText(L"审阅批注", where + L"\n写下要怎么改，稍后可以把全部批注一起发给终端里的助手 (清空则删除这条批注):", text);
}

// Without what a terminal would take for a control sequence (it could end a paste there): also the 8-bit ones
wstring Printable(const wstring& s) {
  wstring o;
  for (wchar_t c : s)
    if (c == L'\n' || c == L'\t' || c >= 0x20 && c != 0x7F && !(c >= 0x80 && c < 0xA0)) o += c;
  return o;
}
wstring Clean(const wstring& s) {
  wstring o = Trim(Printable(s));
  if (o.size() > kMaxText) o.resize(kMaxText - (IS_HIGH_SURROGATE(o[kMaxText - 1]) ? 1 : 0));
  return o;
}

void Remove(int id) {
  Ensure();
  std::erase_if(g_notes, [&](const Note& n) { return n.id == id; });
  Changed();
}

void SetText(int id, const wstring& raw) {
  wstring t = Clean(raw);
  if (t.empty()) return Remove(id);
  Ensure();
  Note* n = Find(id);
  if (!n || n->text == t) return;
  n->text = t;
  n->sent = false;  // (what was sent is not what it says now)
  Changed();
}

void Jump(int id) {
  Ensure();
  Follow([id](const Gone&) {
    Note* n = Find(id);
    if (!n || !g_wb) return;
    wstring path = n->path;
    int line = n->line;
    if (!IsNetworkPath(path) && !IsFile(path) && !g_wb->FindDoc(path)) return g_wb->Notify(L"文件已不存在: " + path, 1);
    g_wb->PushNav();
    g_wb->OpenFile(path, line);
  });
}

bool Full() {
  if (g_notes.size() < kMaxNotes) return false;
  g_wb->Notify(Format(L"批注已达 %d 条，请先清除一些。", (int)kMaxNotes), 1);
  return true;
}

void Create(const wstring& path, int side, const std::vector<std::string_view>& lines, int first, int last, const wstring& raw) {
  wstring text = Clean(raw);
  if (text.empty() || Full()) return;
  Note n;
  n.id = g_nextId++;
  n.path = path, n.side = side, n.line = first + 1, n.end = last + 1;
  for (int i = first; i <= last; i++) {
    if (i > first && n.code.size() + lines[i].size() + 1 > kMaxCode) break;
    std::string_view l = lines[i];
    if (l.size() > kMaxCode) {  // (cut between characters)
      size_t k = kMaxCode;
      while (k > 0 && ((unsigned char)l[k] & 0xC0) == 0x80) k--;
      l = l.substr(0, k);
    }
    if (i > first) n.code += '\n';
    n.code.append(l);
  }
  n.text = text;
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  n.time = (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000;
  while (std::any_of(g_notes.begin(), g_notes.end(), [&](const Note& o) { return o.time == n.time; })) n.time++;  // (Load knows it by this)
  g_notes.push_back(std::move(n));
  Changed();
}

// The place the active editor or comparison is at
struct Spot {
  wstring path;
  int side = 1, first = 0, last = 0;  // 0-based
  std::vector<string> lines;
  std::vector<std::string_view> Views() const { return {lines.begin(), lines.end()}; }
};
bool ActiveSpot(Spot& s, wstring& why) {
  EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr;
  Doc* d = g ? g->Current() : nullptr;
  why = L"此视图中不能添加批注：请先打开一个文本文件或差异。";
  if (!d) return false;
  if (g->DiffActive()) {
    if (!g->diff->NoteSpot(s.path, s.side, s.first, s.last, s.lines)) return false;
    if (s.path.empty()) return why = L"这个比较不对应任何文件，不能添加批注。", false;
    return true;
  }
  if (d->kind != DocKind::Text || !d->sdoc || g->Attached() != d || d->loading || d->binary) return false;
  if (d->path.empty()) return why = L"未保存的文件不能添加批注：请先保存。", false;
  s.path = d->path;
  int a, b;
  if (!g->SelectionLines(a, b)) a = b = (int)g->sci(SCI_LINEFROMPOSITION, g->sci(SCI_GETCURRENTPOS)) + 1;
  s.first = a - 1, s.last = b - 1;
  string text = DocText(d);
  for (auto l : SplitText(text)) s.lines.emplace_back(l);
  FollowMarkers(d, s.Views());
  s.last = std::min(s.last, (int)s.lines.size() - 1);
  return s.first <= s.last;
}
}  // namespace

const std::vector<Note>& All() {
  Ensure();
  return g_notes;
}
uint64_t Stamp() { return g_stamp; }

std::vector<Placed> Place(const wstring& path, int side, const std::vector<std::string_view>& lines) {
  std::vector<Placed> v;
  if (path.empty()) return v;
  Ensure();
  for (auto& n : g_notes) {
    if (n.side != side || !IEq(n.path, path)) continue;
    int at = Locate(n, lines, n.line - 1);
    if (at >= 0) v.push_back({n.id, at, std::min(at + Length(n), (int)lines.size()) - 1, n.sent});
  }
  return v;
}

wstring Tip(const std::vector<int>& ids) {
  wstring s;
  for (int id : ids)
    if (Note* n = Find(id)) s += (s.empty() ? L"" : L"\n\n") + wstring(n->sent ? L"批注 (已发送): " : L"批注: ") + n->text;
  return s;
}

void EditOne(int id) {
  Ensure();
  Note* n = Find(id);
  if (!n) return;
  const Note was = *n;
  wstring v = was.text;
  if (!Ask(PathName(was.path) + L" 第 " + LinesText(was) + L" 行", v)) return;
  Ensure();  // (the dialog ran messages: another window may have written the notes)
  if (!Find(id) && v != was.text) g_notes.push_back(was);  // (removed there: what was typed here is not lost)
  SetText(id, v);
}

void AddFor(const wstring& path, int side, const std::vector<std::string_view>& lines, int first, int last) {
  if (path.empty() || first < 0 || last < first || last >= (int)lines.size()) return;
  for (auto& p : Place(path, side, lines))
    if (p.line == first && p.end == last) return EditOne(p.id);
  if (Full()) return;  // (said before anything is typed)
  std::vector<string> own(lines.begin(), lines.end());  // (the dialog runs messages: the caller's text may be replaced)
  wstring v, file = path;
  wstring where = PathName(path) + (last > first ? Format(L" 第 %d-%d 行", first + 1, last + 1) : Format(L" 第 %d 行", first + 1)) +
                  (side ? L"" : L" (旧版本)");
  if (!Ask(where, v)) return;
  Ensure();
  Create(file, side, {own.begin(), own.end()}, first, last, v);
}

void ApplyMarkers(Doc* d) {
  if (!d || d->kind != DocKind::Text || !d->sdoc || d->path.empty() || d->loading || d->binary) return;
  if (d->notesStamp == g_stamp && g_loaded) return;
  Ensure();
  d->notesStamp = g_stamp;
  bool any = std::any_of(g_notes.begin(), g_notes.end(), [&](const Note& n) { return n.side == 1 && IEq(n.path, d->path); });
  if (!any && d->notesAt.empty()) return;
  string text = any ? DocText(d) : string();
  auto lines = SplitText(text);
  if (any) FollowMarkers(d, lines);
  auto placed = any ? Place(d->path, 1, lines) : std::vector<Placed>{};
  d->notesAt.clear();
  Sci& h = HelperSci();
  h(SCI_SETDOCPOINTER, 0, d->sdoc);
  h(SCI_MARKERDELETEALL, kMarker);
  for (auto& p : placed) d->notesAt.push_back({p.id, (int)h(SCI_MARKERADD, p.line, kMarker)});
  h(SCI_SETDOCPOINTER, 0, 0);
}

void TextReplaced(Doc* d) {
  if (!d) return;
  d->notesAt.clear();
  if (!g_loaded || g_notes.empty()) return;
  d->notesStamp = 0;
  ApplyMarkers(d);
  for (int i = 0; g_wb && i < g_wb->GroupCount(); i++)
    if (auto* g = g_wb->Group(i); g && g->Attached() == d) g->UpdateDiagMargin();
}

void Moved(const wstring& from, const wstring& to) {
  Ensure();
  bool any = false;
  for (auto& n : g_notes)
    if (PathUnder(n.path, from)) n.path = to + n.path.substr(from.size()), any = true;
  if (any) Changed();
}

bool Has(const Doc* d) { return d && !d->notesAt.empty(); }

static std::vector<int> IdsAt(Doc* d, int line) {
  std::vector<int> ids;
  if (!Has(d) || !d->sdoc) return ids;
  Sci& h = HelperSci();  // (by the markers: one stays on its line while that is edited, and its note with it)
  h(SCI_SETDOCPOINTER, 0, d->sdoc);
  for (auto& [id, handle] : d->notesAt)
    if (h(SCI_MARKERLINEFROMHANDLE, handle) == line && Find(id)) ids.push_back(id);
  h(SCI_SETDOCPOINTER, 0, 0);
  return ids;
}
wstring TipAt(Doc* d, int line) { return Tip(IdsAt(d, line)); }
bool EditAt(Doc* d, int line) {
  auto ids = IdsAt(d, line);
  if (ids.empty()) return false;
  RunOnUI([id = ids[0]] { EditOne(id); });  // (not inside Scintilla's notification: a dialog runs messages)
  return true;
}

int NewCount() {
  Ensure();
  return (int)std::count_if(g_notes.begin(), g_notes.end(), [](const Note& n) { return !n.sent; });
}

static string Markdown(bool onlyNew, const Gone& gone) {
  string body;
  int count = 0;
  for (auto& n : g_notes) {
    if (onlyNew && n.sent) continue;
    count++;
    string head = Narrow(Printable(Shown(n.path)));
    std::replace(head.begin(), head.end(), '\\', '/');
    head += ":" + Narrow(LinesText(n));
    if (n.side == 0) head += " (修改前的版本)";
    else if (gone.count(n.id)) head += " (写批注时的行号，这段代码之后已改动)";
    string code;
    int lines = 0, total = Length(n);
    for (auto l : SplitText(n.code)) {
      if (lines++ >= kMaxShownLines) break;
      code += Narrow(Printable(Widen(l))) + '\n';
    }
    if (total > kMaxShownLines) code += Narrow(Format(L"… (共 %d 行)\n", total));
    code = ctx::NormalizeText(code);
    body += "\n" + std::to_string(count) + ". ";
    body += code.empty() ? "`" + head + "`\n" : ctx::CodeBlock(head, ctx::LangTag(n.path), code);
    body += "\n" + Narrow(n.text) + "\n";
  }
  if (!count) return {};
  return Narrow(Format(L"请根据下面的 %d 条审阅批注修改代码：\n", count)) + body;
}

static void MarkSent() {
  bool any = false;
  for (auto& n : g_notes)
    if (!n.sent) n.sent = any = true;
  if (any) Changed();
}

void Add() {
  Spot s;
  wstring why;
  if (!ActiveSpot(s, why)) {
    if (g_wb) g_wb->Notify(why, 1);
    return;
  }
  AddFor(s.path, s.side, s.Views(), s.first, s.last);
}

static const wchar_t* const kNone = L"还没有批注。在差异或编辑器里选中几行，按 Ctrl+Alt+N 添加。";

void Send() {
  Ensure();
  if (!NewCount()) return g_wb->Notify(g_notes.empty() ? kNone : L"没有新的批注：都已发送过。");
  if (!g_wb->terminal->Running()) {  // (a shell just started would run the text line by line)
    g_wb->ShowPanel(true, true);
    return g_wb->Notify(L"批注没有发送：当前终端里没有运行中的助手，请先启动它，再发送一次。", 1);
  }
  Follow([](const Gone& gone) {
    g_wb->ShowPanel(true, true);
    // A shell would run the text line by line. Asks instead of refusing: an older Windows may not pass on that a
    // program takes a paste as one text.
    if (!g_wb->terminal->TakesPaste() &&
        g_wb->Ask(L"当前终端里的程序没有表示支持整段粘贴，可能只是一个命令行提示符。\n"
                  L"在命令行提示符里，批注会被逐行当作命令执行。\n\n确定里面正在运行助手，仍要发送吗？",
                  MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
      return g_wb->Notify(L"批注没有发送。", 1);
    int n = NewCount();
    string md = Markdown(true, gone);
    if (md.empty() || !g_wb->terminal->Running()) return;
    g_wb->terminal->PasteText(Widen(md));
    g_wb->terminal->FocusTerminal();
    MarkSent();
    g_wb->Notify(Format(L"已把 %d 条批注粘贴到终端，检查后按 Enter 发送。", n));
  });
}

void Copy() {
  Ensure();
  if (g_notes.empty()) return g_wb->Notify(kNone);
  Follow([](const Gone& gone) {
    int fresh = NewCount(), n = fresh ? fresh : (int)g_notes.size();
    string md = Markdown(fresh > 0, gone);
    if (md.empty()) return;
    if (!SetClipboardText(g_wb->hwnd, ctx::ClipboardText(md))) return g_wb->Notify(L"无法写入剪贴板，批注没有复制。", 2);
    MarkSent();
    g_wb->Notify(Format(L"已复制 %d 条批注，可直接粘贴到对话中。", n));
  });
}

void ClearSent() {
  Ensure();
  size_t n = g_notes.size();
  std::erase_if(g_notes, [](const Note& x) { return x.sent; });
  n -= g_notes.size();
  if (n) Changed();
  g_wb->Notify(n ? Format(L"已清除 %d 条已发送的批注。", (int)n) : wstring(L"没有已发送的批注。"));
}

void ClearAll() {
  Ensure();
  if (g_notes.empty()) return g_wb->Notify(L"没有批注。");
  if (g_wb->Ask(Format(L"删除全部 %d 条批注？其中 %d 条还没有发送。\n\n此操作无法撤销。", (int)g_notes.size(), NewCount()),
                MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK)
    return;
  g_notes.clear();
  Changed();
}

static void ListNow(const Gone& gone) {
  if (g_notes.empty()) return;
  std::vector<PopupItem> items;
  auto action = [&](const wstring& label, wchar_t icon, void (*run)()) {
    PopupItem it;
    it.label = label, it.icon = icon;
    it.accept = [run] { run(); };
    items.push_back(std::move(it));
  };
  int fresh = NewCount(), all = (int)g_notes.size();
  if (fresh) action(Format(L"把 %d 条新批注粘贴到终端", fresh), ic::Terminal, Send);
  action(fresh ? Format(L"复制 %d 条新批注 (Markdown)", fresh) : Format(L"复制全部 %d 条批注 (Markdown)", all), ic::Copy, Copy);
  if (fresh < all) action(Format(L"清除 %d 条已发送的批注", all - fresh), ic::Discard, ClearSent);
  int first = (int)items.size();
  for (auto& n : g_notes) {
    PopupItem it;
    it.label = PathName(n.path) + L":" + LinesText(n);
    it.desc = OneLine(n.text);
    it.detail = n.sent ? L"已发送" : L"";
    if (n.side == 0) it.detail = L"旧版本" + wstring(n.sent ? L" · " : L"") + it.detail;
    else if (gone.count(n.id)) it.detail = L"代码已改动" + wstring(n.sent ? L" · " : L"") + it.detail;
    it.icon = 0xEA6B;  // codicon "comment"
    it.iconColor = g_theme.accent;
    it.colored = !n.sent;
    it.accept = [id = n.id] { Jump(id); };
    it.remove = [id = n.id] {
      Remove(id);
      return true;
    };
    items.push_back(std::move(it));
  }
  RECT rc;
  GetClientRect(g_mainHwnd, &rc);
  auto& p = PopupList::Get();
  float w = std::min(680.f, rc.right * 96.f / p.dpi - 40);
  int x = (int)((rc.right - w * p.dpi / 96.f) / 2);
  p.Open(std::move(items), first, Format(L"批注 (%d) — 输入以筛选，Enter 跳转，Delete 删除", all), x, (int)(6 * p.dpi / 96.f), w,
         &g_owner, 1);
}

void ShowList() {
  Ensure();
  if (!g_wb) return;
  if (g_notes.empty()) return g_wb->Notify(kNone);
  Follow(ListNow);
}

// note add <text> (\n for a line break) | edit <n> <text> | list | pick <row> | remove <row> | md [all] | send | clearsent |
// state: what the commands do, without the dialog. (copy is not offered: the tests leave the clipboard alone)
wstring Remote(const wstring& op, const wstring& arg) {
  auto& p = PopupList::Get();
  auto text = [](const wstring& s) { return Widen(Unescape(Narrow(s))); };
  Ensure();
  if (op == L"add") {
    Spot s;
    wstring why;
    if (!ActiveSpot(s, why)) return L"error: " + why;
    Create(s.path, s.side, s.Views(), s.first, s.last, text(arg));
  } else if (op == L"edit") {
    size_t sp = arg.find(L' ');
    int i = _wtoi(arg.c_str());
    if (i < 0 || i >= (int)g_notes.size()) return L"error: no such note";
    SetText(g_notes[i].id, sp == wstring::npos ? L"" : text(arg.substr(sp + 1)));
  } else if (op == L"list") {
    ShowList();
    return p.State();
  } else if (op == L"pick" || op == L"remove") {
    int row = _wtoi(arg.c_str());
    if (!p.OpenedBy(&g_owner) || !(op == L"pick" ? p.AcceptRow(row) : p.RemoveRow(row))) return L"error: no such row";
  } else if (op == L"close") p.Close(true);
  else if (op == L"md") {
    wstring md;  // (waited for: there is an answer to give)
    Follow([&](const Gone& gone) { md = Widen(Markdown(arg != L"all", gone)); }, INFINITE);
    return md;
  }
  else if (op == L"send") Send();
  else if (op == L"clearsent") ClearSent();
  else if (op == L"tip") return g_wb->ActiveGroup() ? TipAt(g_wb->ActiveGroup()->Current(), _wtoi(arg.c_str()) - 1) : L"";
  else if (op != L"state") return L"error: note add|edit|list|pick|remove|close|md [all]|send|clearsent|tip <line>|state";
  Gone gone;
  Follow([&](const Gone& g) { gone = g; }, INFINITE);
  wstring s = Format(L"count=%d new=%d\n", (int)g_notes.size(), NewCount());
  for (auto& n : g_notes)
    s += Shown(n.path) + L":" + LinesText(n) + (n.side ? L"" : L" old") + (n.sent ? L" sent" : L"") + (gone.count(n.id) ? L" gone" : L"") +
         L" | " + OneLine(n.text) + L"\n";
  return s;
}
}  // namespace notes
