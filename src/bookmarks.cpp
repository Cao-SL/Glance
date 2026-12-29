#include "bookmarks.h"

#include "commands.h"
#include "doc.h"
#include "editor.h"
#include "linediff.h"
#include "popuplist.h"
#include "settings.h"
#include "textio.h"
#include "workbench.h"

namespace bookmarks {
namespace {
struct Entry {
  wstring path;
  std::vector<int> lines;  // 0-based, sorted, unique
};
std::map<wstring, Entry> g_store;  // by Lower(path)
wstring g_root;                    // the workspace the store is of
bool g_loaded = false;
string g_written;  // what the file holds (not written again unchanged)
std::unordered_map<Doc*, std::vector<int>> g_pending;  // TextReplacing → TextReplaced

wstring Key(const wstring& path) { return Lower(path); }

wstring StoreFile(const wstring& root) {
  uint32_t h = 2166136261u;
  for (wchar_t ch : Lower(root)) h = (h ^ ch) * 16777619u;
  wstring dir = PathJoin(PathParent(settings::Path()), L"bookmarks");
  return PathJoin(dir, root.empty() ? wstring(L"none.txt") : Format(L"%08x.txt", h));
}

// d's bookmarked lines (its markers)
std::vector<int> MarkerLines(Doc* d) {
  std::vector<int> v;
  if (!d || !d->sdoc) return v;
  Sci& h = HelperSci();
  h(SCI_SETDOCPOINTER, 0, d->sdoc);
  for (sptr_t l = h(SCI_MARKERNEXT, 0, 1 << kMarker); l >= 0; l = h(SCI_MARKERNEXT, l + 1, 1 << kMarker))
    v.push_back((int)l);
  h(SCI_SETDOCPOINTER, 0, 0);
  return v;
}

void SetMarkers(Doc* d, std::vector<int> lines) {
  if (!d || !d->sdoc) return;
  Sci& h = HelperSci();
  h(SCI_SETDOCPOINTER, 0, d->sdoc);
  h(SCI_MARKERDELETEALL, kMarker);
  int n = (int)h(SCI_GETLINECOUNT);
  for (int& l : lines) l = std::clamp(l, 0, std::max(0, n - 1));
  for (int l : lines) h(SCI_MARKERADD, l, kMarker);
  h(SCI_SETDOCPOINTER, 0, 0);
  d->bmAny = !lines.empty();
}

string Serialize() {
  string s = "glance-bookmarks 1\nroot\t" + Narrow(g_root) + "\n";
  for (auto& [k, e] : g_store) {
    if (e.lines.empty()) continue;
    s += Narrow(e.path) + "\t";
    for (size_t i = 0; i < e.lines.size(); i++) s += (i ? "," : "") + std::to_string(e.lines[i] + 1);
    s += "\n";
  }
  return s;
}

void Write() {
  if (!g_loaded) return;
  string s = Serialize();
  if (s == g_written) return;
  wstring f = StoreFile(g_root);
  CreateDirectoryW(PathParent(f).c_str(), nullptr);
  if (WriteAtomic(f, s)) g_written = std::move(s);
}

void Load(const wstring& root) {
  g_store.clear();
  g_root = root;
  g_loaded = true;
  g_written.clear();
  string data;
  if (!ReadAll(StoreFile(root), data, 16u << 20)) return;
  g_written = data;
  size_t i = 0;
  while (i < data.size()) {
    size_t e = data.find('\n', i);
    if (e == string::npos) e = data.size();
    string line = data.substr(i, e - i);
    i = e + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t tab = line.rfind('\t');
    if (tab == string::npos || line.rfind("root\t", 0) == 0) continue;
    wstring path = Widen(line.substr(0, tab));
    if (path.empty()) continue;
    Entry en;
    en.path = path;
    for (auto& n : Split(Widen(line.substr(tab + 1)), L',')) {
      int v = _wtoi(n.c_str());
      if (v > 0) en.lines.push_back(v - 1);
    }
    std::sort(en.lines.begin(), en.lines.end());
    en.lines.erase(std::unique(en.lines.begin(), en.lines.end()), en.lines.end());
    if (!en.lines.empty()) g_store[Key(path)] = std::move(en);
  }
}

// the store is of the open workspace (loaded on first use, switched with the folder)
void EnsureRoot() {
  const wstring& root = g_wb ? g_wb->root : g_root;
  if (g_loaded && IEq(root, g_root)) return;
  if (g_loaded) Write();
  Load(root);
}

// Lines of `old` → lines of `nu` through a line diff (line ends ignored, so CRLF→LF still matches). A line
// that is unchanged follows it; one on a replaced line stays at the same offset in the replacement, and one
// on a removed line lands on the line that takes its place.
void MapLines(std::vector<int>& lines, std::string_view old, std::string_view nu) {
  auto hunks = linediff::Hunks(linediff::SplitLines(old), linediff::SplitLines(nu), 500);
  for (int& l : lines) {
    int shift = 0;
    bool inside = false;
    for (auto& k : hunks) {
      if (l < k.a0) break;
      if (l < k.a1) {
        l = k.b0 + std::min(l - k.a0, std::max(0, k.b1 - k.b0 - 1));
        inside = true;
        break;
      }
      shift = k.b1 - k.a1;
    }
    if (!inside) l += shift;
  }
  std::sort(lines.begin(), lines.end());
  lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
}

// d's markers → the store. The store holds lines of the file as it is on disk: the marks of a buffer with
// unsaved edits are mapped onto the saved text, so closing without saving (or quitting and discarding)
// leaves them where they belong in the file; a restored backup maps them forward again.
void Sync(Doc* d) {
  if (!d || !d->bmApplied || d->path.empty()) return;
  wstring key = Key(d->path);
  auto lines = MarkerLines(d);
  // (unsaved edits: the document's save point, not only d->dirty, which closing a folder or the window clears
  // before the documents go once the user chose not to save)
  bool modified = d->dirty;
  if (!modified && !lines.empty() && d->sdoc) {
    Sci& h = HelperSci();
    h(SCI_SETDOCPOINTER, 0, d->sdoc);
    modified = h(SCI_GETMODIFY) != 0;
    h(SCI_SETDOCPOINTER, 0, 0);
  }
  if (modified && !lines.empty() && d->sdoc) {
    string raw, disk;
    if (ReadAll(d->path, raw, 16u << 20) && DecodeText(raw, disk)) {
      Sci& h = HelperSci();
      h(SCI_SETDOCPOINTER, 0, d->sdoc);
      std::string_view cur((const char*)h(SCI_GETCHARACTERPOINTER), (size_t)h(SCI_GETLENGTH));
      MapLines(lines, cur, disk);
      h(SCI_SETDOCPOINTER, 0, 0);
    }
  }
  d->bmAny = !lines.empty();
  d->bmKey = key;
  if (lines.empty()) g_store.erase(key);
  else g_store[key] = Entry{d->path, std::move(lines)};
}

void SyncOpen() {
  if (!g_wb) return;
  for (auto& d : g_wb->Docs())
    if (d->bmApplied && Eligible(d.get())) Sync(d.get());
}

// the gutter of the views that show d (it is there while d has bookmarks)
void Refresh(Doc* d) {
  if (!g_wb) return;
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (auto* g = g_wb->Group(i); g && (!d || g->Attached() == d)) g->UpdateDiagMargin();
}

struct Mark {
  wstring key, path;
  int line;
};

// every bookmark, by path then line: the open documents' markers, the store for the rest
std::vector<Mark> Collect() {
  EnsureRoot();
  std::vector<Mark> v;
  std::unordered_set<wstring> live;
  if (g_wb)
    for (auto& d : g_wb->Docs()) {
      if (!d->bmApplied || !Eligible(d.get())) continue;
      wstring k = Key(d->path);
      if (!live.insert(k).second) continue;
      for (int l : MarkerLines(d.get())) v.push_back({k, d->path, l});
    }
  for (auto& [k, e] : g_store)
    if (!live.count(k))
      for (int l : e.lines) v.push_back({k, e.path, l});
  std::sort(v.begin(), v.end(), [](const Mark& a, const Mark& b) { return a.key != b.key ? a.key < b.key : a.line < b.line; });
  return v;
}

Doc* OpenDoc(const wstring& key) {
  if (!g_wb) return nullptr;
  for (auto& d : g_wb->Docs())
    if (d->bmApplied && Eligible(d.get()) && Key(d->path) == key) return d.get();
  return nullptr;
}

// the document of the active editor, when it can have bookmarks (else a notification)
Doc* ActiveDoc(bool notify) {
  EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr;
  Doc* d = g ? g->Current() : nullptr;
  if (d && g->Attached() == d && Eligible(d)) {
    Apply(d);
    return d;
  }
  if (notify && g_wb)
    g_wb->Notify(d && d->path.empty() && d->kind == DocKind::Text ? L"未保存的文件不能添加书签：请先保存。"
                                                                    : L"此编辑器中的文件不能添加书签。",
                 1);
  return nullptr;
}

bool RemoveMark(const Mark& m) {
  if (Doc* d = OpenDoc(m.key)) {
    Sci& h = HelperSci();
    h(SCI_SETDOCPOINTER, 0, d->sdoc);
    h(SCI_MARKERDELETE, m.line, kMarker);
    h(SCI_SETDOCPOINTER, 0, 0);
    Sync(d);
    Refresh(d);
  } else {
    auto it = g_store.find(m.key);
    if (it == g_store.end()) return false;
    auto& ls = it->second.lines;
    ls.erase(std::remove(ls.begin(), ls.end(), m.line), ls.end());
    if (ls.empty()) g_store.erase(it);
  }
  Write();
  return true;
}

void Jump(const Mark& m) {
  if (!g_wb) return;
  g_wb->PushNav();
  g_wb->OpenFile(m.path, m.line + 1);
}

wstring Shown(const wstring& path) {
  wstring root = g_wb ? g_wb->root : L"";
  return !root.empty() && PathUnder(path, root) ? PathRel(path, root) : path;
}

// the text of each bookmarked line (open documents: as edited; else from the file), trimmed
std::vector<wstring> LineTexts(const std::vector<Mark>& marks) {
  std::vector<wstring> out(marks.size());
  std::unordered_map<wstring, std::vector<string>> files;
  for (size_t i = 0; i < marks.size(); i++) {
    const Mark& m = marks[i];
    string text;
    if (Doc* d = OpenDoc(m.key)) {
      Sci& h = HelperSci();
      h(SCI_SETDOCPOINTER, 0, d->sdoc);
      if (m.line < h(SCI_GETLINECOUNT)) text = h.Text(h(SCI_POSITIONFROMLINE, m.line), h(SCI_GETLINEENDPOSITION, m.line));
      h(SCI_SETDOCPOINTER, 0, 0);
    } else {
      auto it = files.find(m.key);
      if (it == files.end()) {
        std::vector<string> lines;
        string data;
        if (ReadAll(m.path, data, 8u << 20)) {
          TextFormat f = DetectFormat(data.data(), data.size(), false);
          string u = ToUtf8(data.data(), data.size(), f);
          LoneCrToLf(u);  // (the bookmark's line is the editor's)
          size_t a = 0;
          while (a <= u.size()) {
            size_t e = u.find('\n', a);
            if (e == string::npos) e = u.size();
            string l = u.substr(a, std::min<size_t>(e - a, 400));
            if (!l.empty() && l.back() == '\r') l.pop_back();
            lines.push_back(std::move(l));
            a = e + 1;
          }
        }
        it = files.emplace(m.key, std::move(lines)).first;
      }
      if (m.line < (int)it->second.size()) text = it->second[m.line];
    }
    if (text.size() > 400) text.resize(400);
    wstring w = Trim(Widen(text));
    for (auto& ch : w)
      if (ch == L'\t') ch = L' ';
    out[i] = w;
  }
  return out;
}
}  // namespace

bool Eligible(const Doc* d) {
  return d && d->kind == DocKind::Text && !d->path.empty() && d->sdoc && !d->loading && !d->binary;
}

bool Has(const Doc* d) { return d && d->bmApplied && d->bmAny; }

void Apply(Doc* d) {
  if (!Eligible(d) || d->bmApplied) return;
  EnsureRoot();
  d->bmApplied = true;
  d->bmKey = Key(d->path);
  auto it = g_store.find(d->bmKey);
  if (it != g_store.end()) SetMarkers(d, it->second.lines);
  else d->bmAny = MarkerLines(d).size() > 0;
}

void Release(Doc* d) {
  if (!d || !d->bmApplied) return;
  if (Eligible(d)) {
    EnsureRoot();
    Sync(d);
    Write();
  }
  d->bmApplied = false;
}

void TextReplacing(Doc* d, std::string_view nu, bool keepLines) {
  g_pending.erase(d);
  if (!d || !d->bmApplied || !d->bmAny || !d->sdoc) return;
  auto lines = MarkerLines(d);
  if (lines.empty()) return;
  if (!keepLines) {
    // Map the marks through a line diff of the old and new text (line ends ignored, so CRLF→LF still
    // matches). A mark on an unchanged line follows it; one on a replaced line stays at the same offset
    // in the replacement, and one on a removed line lands on the line that takes its place.
    Sci& h = HelperSci();
    h(SCI_SETDOCPOINTER, 0, d->sdoc);
    std::string_view old((const char*)h(SCI_GETCHARACTERPOINTER), (size_t)h(SCI_GETLENGTH));
    MapLines(lines, old, nu);
    h(SCI_SETDOCPOINTER, 0, 0);
  }
  g_pending[d] = std::move(lines);
}

void TextReplaced(Doc* d) {
  auto it = g_pending.find(d);
  if (it == g_pending.end()) return;
  auto lines = std::move(it->second);
  g_pending.erase(it);
  SetMarkers(d, std::move(lines));
  EnsureRoot();
  Sync(d);
  Write();
  Refresh(d);
}

void Save() {
  if (!g_loaded) return;
  EnsureRoot();
  SyncOpen();
  Write();
}

void Toggle() {
  Doc* d = ActiveDoc(true);
  if (!d) return;
  EditorGroup* g = g_wb->ActiveGroup();
  sptr_t line = g->sci(SCI_LINEFROMPOSITION, g->sci(SCI_GETCURRENTPOS));
  if (g->sci(SCI_MARKERGET, line) & (1 << kMarker)) g->sci(SCI_MARKERDELETE, line, kMarker);
  else g->sci(SCI_MARKERADD, line, kMarker);
  Sync(d);
  Write();
  Refresh(d);
}

void Go(int dir) {
  EnsureRoot();
  for (int attempt = 0; attempt < 64; attempt++) {
    auto marks = Collect();
    if (marks.empty()) {
      if (g_wb) g_wb->Notify(L"没有书签。按 Ctrl+K Ctrl+K 在当前行添加书签。");
      return;
    }
    // where the caret is (a file without bookmarks sorts where its path would)
    wstring curKey;
    int curLine = -1;
    EditorGroup* g = g_wb->ActiveGroup();
    Doc* cd = g ? g->Current() : nullptr;
    if (cd && !cd->path.empty() && g->Attached() == cd) {
      curKey = Key(cd->path);
      curLine = (int)g->sci(SCI_LINEFROMPOSITION, g->sci(SCI_GETCURRENTPOS));
    }
    auto before = [&](const Mark& m) { return m.key != curKey ? m.key < curKey : m.line < curLine; };
    auto after = [&](const Mark& m) { return m.key != curKey ? m.key > curKey : m.line > curLine; };
    const Mark* target = nullptr;
    if (dir > 0) {
      for (auto& m : marks)
        if (after(m)) {
          target = &m;
          break;
        }
      if (!target) target = &marks.front();
    } else {
      for (auto it = marks.rbegin(); it != marks.rend(); ++it)
        if (before(*it)) {
          target = &*it;
          break;
        }
      if (!target) target = &marks.back();
    }
    if (!OpenDoc(target->key) && !IsFile(target->path)) {  // its file is gone: the bookmark too
      g_store.erase(target->key);
      Write();
      continue;
    }
    Jump(*target);
    return;
  }
}

void ShowList() {
  auto marks = Collect();
  // bookmarks of files that are gone go away
  bool gone = false;
  for (size_t i = 0; i < marks.size();)
    if (!OpenDoc(marks[i].key) && !IsFile(marks[i].path)) {
      g_store.erase(marks[i].key);
      marks.erase(marks.begin() + i);
      gone = true;
    } else i++;
  if (gone) Write();
  if (!g_wb) return;
  if (marks.empty()) {
    g_wb->Notify(L"没有书签。按 Ctrl+K Ctrl+K 在当前行添加书签。");
    return;
  }
  auto texts = LineTexts(marks);
  // selected: the first at or after the caret
  int sel = 0;
  EditorGroup* g = g_wb->ActiveGroup();
  Doc* cd = g ? g->Current() : nullptr;
  if (cd && !cd->path.empty() && g->Attached() == cd) {
    wstring k = Key(cd->path);
    int line = (int)g->sci(SCI_LINEFROMPOSITION, g->sci(SCI_GETCURRENTPOS));
    for (int i = (int)marks.size() - 1; i >= 0; i--)
      if (marks[i].key > k || (marks[i].key == k && marks[i].line >= line)) sel = i;
  }
  std::vector<PopupItem> items;
  for (size_t i = 0; i < marks.size(); i++) {
    Mark m = marks[i];
    PopupItem it;
    it.label = PathName(m.path) + Format(L":%d", m.line + 1);
    it.desc = texts[i].empty() ? L"(空行)" : texts[i];
    wstring rel = Shown(PathParent(m.path));
    it.detail = rel == g_wb->root ? L"" : rel;
    it.icon = 0xEAA5;  // bookmark
    it.iconColor = g_theme.dark ? Hex(0x4FA3FF) : Hex(0x1A73E8);
    it.colored = true;
    it.accept = [m] { Jump(m); };
    it.remove = [m] { return RemoveMark(m); };
    items.push_back(std::move(it));
  }
  RECT rc;
  GetClientRect(g_mainHwnd, &rc);
  auto& p = PopupList::Get();
  float w = std::min(620.f, rc.right * 96.f / p.dpi - 40);
  int x = (int)((rc.right - w * p.dpi / 96.f) / 2);
  p.Open(std::move(items), sel, Format(L"书签 (%d) — 输入以筛选，Enter 跳转，Delete 删除", (int)marks.size()), x,
         (int)(6 * p.dpi / 96.f), w, (const void*)&g_store, 1);
}

void ClearFile() {
  Doc* d = ActiveDoc(true);
  if (!d) return;
  int n = (int)MarkerLines(d).size();
  SetMarkers(d, {});
  Sync(d);
  Write();
  Refresh(d);
  g_wb->Notify(n ? Format(L"已清除此文件的 %d 个书签。", n) : wstring(L"此文件没有书签。"));
}

void ClearAll() {
  int n = (int)Collect().size();
  if (g_wb)
    for (auto& d : g_wb->Docs())
      if (d->bmApplied && Eligible(d.get())) SetMarkers(d.get(), {});
  g_store.clear();
  Write();
  Refresh(nullptr);
  if (g_wb) g_wb->Notify(n ? Format(L"已清除所有书签 (%d 个)。", n) : wstring(L"没有书签。"));
}

wstring Remote(const wstring& op, const wstring& arg) {
  auto& p = PopupList::Get();
  // keys: the bookmark bindings, and any other command bound to the same strokes or a prefix of them
  if (op == L"keys") {
    wstring s;
    for (const wchar_t* id : {L"bookmarks.toggle", L"bookmarks.next", L"bookmarks.prev"}) {
      Command* c = cmds::Find(id);
      if (!c) continue;
      s += wstring(id) + L"\t" + c->keys + L"\tconflicts:";
      for (auto& o : cmds::All()) {
        if (o.get() == c || o->strokes.empty()) continue;
        size_t n = std::min(o->strokes.size(), c->strokes.size()), i = 0;
        while (i < n && o->strokes[i].vk == c->strokes[i].vk && o->strokes[i].mods == c->strokes[i].mods) i++;
        if (i == n) s += L" " + o->id + L"(" + o->keys + L")";
      }
      s += L"\n";
    }
    return s;
  }
  // press <command id>: that command's key strokes through the keybinding dispatch, as typed
  if (op == L"press") {
    Command* c = cmds::Find(arg);
    if (!c || c->strokes.empty()) return L"error: no binding for " + arg;
    for (auto& k : c->strokes) cmds::HandleKey(k.vk, k.mods, false);
    return Remote(L"state", L"");
  }
  if (op == L"toggle") Toggle();
  else if (op == L"next") Go(1);
  else if (op == L"prev") Go(-1);
  else if (op == L"list") {
    ShowList();
    return p.State();
  } else if (op == L"popup") return p.State();
  else if (op == L"pick") {
    if (!p.OpenedBy(&g_store) || !p.AcceptRow(_wtoi(arg.c_str()))) return L"error: no such row";
  } else if (op == L"remove") {
    if (!p.OpenedBy(&g_store) || !p.RemoveRow(_wtoi(arg.c_str()))) return L"error: no such row";
    return p.State();
  } else if (op == L"filter") {
    if (!p.OpenedBy(&g_store)) return L"error: the list is not open";
    p.SetFilter(arg);
    return p.State();
  } else if (op == L"close") p.Close(true);
  else if (op == L"clear") ClearFile();
  else if (op == L"clearall") ClearAll();
  else if (op == L"save") Save();
  else if (op != L"state") return L"error: bookmark toggle|next|prev|list|popup|pick|remove|filter|close|clear|clearall|save|state|keys|press <id>";
  // state: every bookmark (1-based lines), and where the caret is
  auto marks = Collect();
  wstring at = L"-";
  if (EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr; g && g->Current() && g->Attached() == g->Current())
    at = Format(L"%s:%d", Shown(g->Current()->path.empty() ? g->Current()->title : g->Current()->path).c_str(),
                (int)g->sci(SCI_LINEFROMPOSITION, g->sci(SCI_GETCURRENTPOS)) + 1);
  wstring s = Format(L"count=%d at=%s file=%s\n", (int)marks.size(), at.c_str(), StoreFile(g_root).c_str());
  for (auto& m : marks) s += Format(L"%s:%d\n", Shown(m.path).c_str(), m.line + 1);
  return s;
}
}  // namespace bookmarks
