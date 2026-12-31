#include "previewfollow.h"

#include <algorithm>

#include "commands.h"
#include "csv.h"
#include "csvview.h"
#include "editor.h"
#include "imageview.h"
#include "markdown.h"
#include "mermaid.h"
#include "workbench.h"

namespace preview {
namespace {
constexpr UINT_PTR kTimer = 0x5046;
constexpr UINT kDelayMs = 150;
constexpr size_t kMemos = 40;
constexpr const wchar_t* kGone = L"（源已关闭）";

// How a document's preview was looked at
struct Memo {
  std::weak_ptr<Doc> src;
  wstring path;
  std::shared_ptr<csv::ViewMemo> table;
  bool svg = false;
  MarkdownView::Spot md;
  int editorTop = -1;  // the editor's first line then: scrolled since, the preview goes where the editor is
  ImageView::Spot img;
};
std::vector<Memo> g_memos;  // the latest last

bool SameKind(const Doc* pv, const Doc* src) {
  return !!pv->csvTable == csv::IsTableSource(src) && pv->svgPreview == IsSvgDoc(src);
}

// The first line the editor group shows of a text document, -1 when it is not in its text view
int EditorTop(const EditorGroup* g, const Doc* src) {
  if (!g || g->Attached() != src) return -1;
  return (int)g->sci(SCI_DOCLINEFROMVISIBLE, g->sci(SCI_GETFIRSTVISIBLELINE));
}

EditorGroup* Other(const EditorGroup* g) {
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (g_wb->Group(i) != g) return g_wb->Group(i);
  return nullptr;
}

const Memo* Find(const DocPtr& src) {
  for (auto it = g_memos.rbegin(); it != g_memos.rend(); ++it)
    if (it->src.lock() == src || (!src->path.empty() && IEq(it->path, src->path))) return &*it;
  return nullptr;
}

void Remember(EditorGroup* g, Doc* pv) {
  if (g->Current() != pv) return;  // (its view shows another tab)
  Memo m;
  m.src = pv->source;
  m.path = pv->previewPath;
  m.editorTop = pv->previewEditorTop;
  if (pv->csvTable) {
    if (!pv->csvTable->Ready()) return;  // (what it is to go back to is not there yet: the memo before stays)
    m.table = std::make_shared<csv::ViewMemo>(pv->csvTable->SaveView());
  } else if (pv->svgPreview) {
    m.svg = true;
    m.img = g->img->GetSpot();
  } else m.md = g->md->GetSpot();
  DocPtr s = m.src.lock();
  std::erase_if(g_memos, [&](const Memo& o) {
    DocPtr os = o.src.lock();
    return (s && os == s) || (!m.path.empty() && IEq(o.path, m.path)) || (!os && o.path.empty());
  });
  g_memos.push_back(std::move(m));
  if (g_memos.size() > kMemos) g_memos.erase(g_memos.begin());
}

DocPtr Make(const DocPtr& src) {
  auto pv = std::make_shared<Doc>();
  pv->kind = DocKind::Preview;
  pv->side = SidePreview::Follows;
  pv->source = src;
  pv->readOnly = true;
  pv->lang = src->lang;
  if (csv::IsTableSource(src.get())) {
    const Memo* m = Find(src);
    pv->csvTable = std::make_shared<csv::Table>(src, m ? m->table.get() : nullptr);
  } else pv->svgPreview = IsSvgDoc(src.get());
  SetNames(pv.get(), src.get());
  g_wb->Docs().push_back(pv);
  return pv;
}

// pv, just shown in g for the first time: where it was the last time, else where the editor is
void PlaceView(EditorGroup* g, Doc* pv, const DocPtr& src, int editorTop) {
  pv->previewEditorTop = editorTop;
  if (pv->csvTable || g->Current() != pv) return;
  const Memo* m = Find(src);
  if (pv->svgPreview) {
    if (m && m->svg) g->img->SetSpot(m->img);
  } else if (m && !m->table && !m->svg && m->src.lock() == src && m->editorTop == editorTop) g->md->SetSpot(m->md);
}

// The tab i of g shows src now
void Retarget(EditorGroup* g, int i, const DocPtr& src, EditorGroup* editor, int line) {
  DocPtr old = g->tabs[i];
  Remember(g, old.get());
  DocPtr pv = Make(src);
  pv->previewScrollLine = line;
  g->ReplaceTab(i, pv);
  PlaceView(g, pv.get(), src, EditorTop(editor, src.get()));
}

// Previews whose document was closed: the file opened again is their document again; else the tab says so.
void Reconnect() {
  bool names = false;
  std::vector<DocPtr> docs = g_wb->Docs();
  for (auto& pv : docs) {
    if (pv->kind != DocKind::Preview) continue;
    if (DocPtr s = pv->source.lock()) {
      pv->previewPath = s->path;  // (renamed, saved under a name)
      continue;
    }
    DocPtr s = pv->previewPath.empty() ? nullptr : g_wb->FindDoc(pv->previewPath);
    if (s && !s->loading && CanShow(s.get()) && SameKind(pv.get(), s.get())) {
      pv->source = s;
      SetNames(pv.get(), s.get());
      if (pv->csvTable) {
        pv->csvTable->src = s;
        pv->csvTable->Refresh(true);
      }
      for (int i = 0; i < g_wb->GroupCount(); i++) {
        EditorGroup* g = g_wb->Group(i);
        if (g->md->Current() == pv.get()) g->md->Refresh();
        if (g->img->Current() == pv.get()) g->img->Reload();
      }
      names = true;
    } else if (!pv->title.ends_with(kGone)) {
      pv->title += kGone;
      pv->tip += L"\n源文档已关闭：内容不再更新，重新打开该文件后恢复";
      names = true;
    }
  }
  if (!names) return;
  for (int i = 0; i < g_wb->GroupCount(); i++) g_wb->Group(i)->DocTitleChanged();
  g_wb->UpdateTitle();
}

void Follow() {
  if (!g_wb || !g_wb->hwnd) return;
  for (int i = 0; i < g_wb->GroupCount(); i++) {
    EditorGroup* g = g_wb->Group(i);
    DocPtr pv = g->CurrentPtr();
    EditorGroup* editor = Other(g);
    if (!pv || pv->side != SidePreview::Follows || !editor) continue;
    DocPtr src = editor->CurrentPtr();
    if (!src || src->loading || !CanShow(src.get())) continue;
    if (pv->source.lock() == src && SameKind(pv.get(), src.get())) continue;
    if (HWND cap = GetCapture(); cap && IsChild(g->hwnd, cap)) {  // (something is being dragged in it)
      Poke();
      continue;
    }
    Retarget(g, g->active, src, editor, EditorTop(editor, src.get()));
  }
  Reconnect();
}

// The side preview a command is about: the active tab, else the one shown in the other group
EditorGroup* SideGroup() {
  EditorGroup* g = g_wb->ActiveGroup();
  if (!g || IsSide(g->Current())) return g;
  EditorGroup* o = Other(g);
  return o && IsSide(o->Current()) ? o : nullptr;
}
}  // namespace

void SetNames(Doc* pv, const Doc* src) {
  pv->previewPath = src->path;
  if (pv->csvTable) {
    pv->title = src->title + L" (表格)";
    pv->tip = (csv::IsJsonlDoc(src) ? L"JSONL 表格: " : L"CSV 表格: ") + src->DisplayPath();
  } else {
    pv->title = L"预览 " + src->title;
    pv->tip = (pv->svgPreview                         ? L"SVG 预览: "
               : mermaid::IsMermaidPath(src->path) ? L"Mermaid 预览: "
                                                   : L"Markdown 预览: ") +
              src->DisplayPath();
  }
}

bool CanShow(const Doc* d) { return Previewable(d) || csv::IsTableSource(d); }
bool IsSide(const Doc* d) { return d && d->side != SidePreview::None; }
bool Locked(const Doc* d) { return d && d->side == SidePreview::Locked; }

void Poke() {
  SetTimer(g_mainHwnd, kTimer, kDelayMs, [](HWND h, UINT, UINT_PTR id, DWORD) {
    KillTimer(h, id);
    Follow();
  });
}

void OpenBeside(const DocPtr& src) {
  if (!src || !CanShow(src.get())) return;
  EditorGroup* editor = g_wb->ActiveGroup();
  EditorGroup* target = g_wb->SplitEditor(false);  // (a new group shows the current document: replaced below)
  if (!editor || !target) return;
  int line = -1;
  if (auto c = editor->GetCursor(); c.valid) line = (int)c.line - 1;
  int at = -1;
  for (int i = 0; i < (int)target->tabs.size() && at < 0; i++)
    if (target->tabs[i]->side == SidePreview::Follows) at = i;
  if (at < 0) {
    DocPtr pv = Make(src);
    pv->previewScrollLine = line;
    target->ShowDoc(pv, false);
    PlaceView(target, pv.get(), src, EditorTop(editor, src.get()));
  } else {
    DocPtr pv = target->tabs[at];
    if (pv->source.lock() != src || !SameKind(pv.get(), src.get())) Retarget(target, at, src, editor, line);
    pv = target->tabs[at];
    bool shown = target->active == at;
    target->ShowDoc(pv, false);
    if (!shown && target->md->Current() == pv.get()) PlaceView(target, pv.get(), src, EditorTop(editor, src.get()));
  }
  if (target == editor) return;
  int dup = target->IndexOf(src.get());
  if (dup >= 0 && target->tabs.size() > 1) target->CloseTab(dup, false);
  g_wb->SetActiveGroup(editor);
  editor->FocusEditor();
}

void SetLocked(EditorGroup* g, Doc* d, bool lock) {
  if (!g || !IsSide(d) || Locked(d) == lock) return;
  EditorGroup* was = g_wb->ActiveGroup();
  if (!lock)  // one of a group's previews follows: this one takes the other's place
    for (int i = (int)g->tabs.size() - 1; i >= 0; i--)
      if (g->tabs[i].get() != d && g->tabs[i]->side == SidePreview::Follows) g->CloseTab(i, false);
  d->side = lock ? SidePreview::Locked : SidePreview::Follows;
  for (int i = 0; i < g_wb->GroupCount(); i++) g_wb->Group(i)->DocTitleChanged();
  g_wb->SetActiveGroup(was);  // (closing a tab made g the active one)
  if (!lock) Poke();
}

wstring LockTip(const Doc* d) {
  return Locked(d) ? L"预览已锁定在此文件，单击恢复跟随编辑器" : L"预览跟随编辑器切换文件，单击锁定在此文件";
}

void RegisterCommands() {
  cmds::Add(L"preview.toggleLock", L"预览: 锁定 / 取消锁定侧边预览", L"", [] {
    if (EditorGroup* g = SideGroup()) SetLocked(g, g->Current(), !Locked(g->Current()));
  }, [] { return SideGroup() && IsSide(SideGroup()->Current()); });
}
}  // namespace preview
