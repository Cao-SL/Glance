#include "editor.h"

#include "autosave.h"
#include "blame.h"
#include "bookmarks.h"
#include "notes.h"
#include "breadcrumbs.h"
#include "csvview.h"
#include "stickyscroll.h"
#include "droptarget.h"
#include "hexview.h"
#include "htmlmd.h"
#include "localhistory.h"
#include "logview.h"
#include "macro.h"
#include "netio.h"
#include "previewfollow.h"

#include <ILoader.h>
#include <chrono>
#include <commctrl.h>
#include <wincodec.h>
#include <windowsx.h>

#include "files.h"
#include "chrome.h"
#include "diffseq.h"
#include "diffview.h"
#include "commands.h"
#include "findbar.h"
#include "format.h"
#include "hugeview.h"
#include "imagecmp.h"
#include "imageview.h"
#include "pdfview.h"
#include "lang/core/index.h"
#include "lang/service.h"
#include "languages.h"
#include "linediff.h"
#include "markdown.h"
#include "mdedit.h"
#include "mermaid.h"
#include "print.h"
#include "proc.h"
#include "quickpick.h"
#include "refsview.h"
#include "rename.h"
#include "scm.h"
#include "settings.h"
#include "textio.h"
#include "texttools.h"
#include "workbench.h"

enum { TIMER_OCCUR = 1, TIMER_MDREFRESH = 2, TIMER_FINDCOUNT = 3, TIMER_SEMANTIC = 4, TIMER_GITDIFF = 5, TIMER_CONFLICT = 6,
       TIMER_BLAMETIP = 7, TIMER_DPI = 8, TIMER_GITWAIT = 9 };
constexpr int kIndSem = 11;   // 11..15 semantic colors
constexpr int kIndLink = 16;  // Ctrl+hover underline
// merge conflicts: line background markers 14..18 (translucent, under the text), muted marker-line text,
// and the inline actions as an end-of-line annotation on each <<<<<<< line
constexpr int kMkCurHdr = 14, kMkCur = 15, kMkBase = 16, kMkInc = 17, kMkIncHdr = 18;
constexpr int kConflictMarkMask = (1 << kMkCurHdr) | (1 << kMkCur) | (1 << kMkBase) | (1 << kMkInc) | (1 << kMkIncHdr);
constexpr int kIndConflict = 17;
constexpr int kStyleConflictAct = 251, kStyleConflictLabel = 252;
constexpr sptr_t kSymsLimit = 4 << 20;  // above: no symbols / semantic colors
// problems from the tasks' output (diag::): squiggles = indicators 18 info, 19 warning, 20 error; gutter icons =
// markers 9 info, 10 warning, 11 error (higher numbers are drawn on top) in their own margin
constexpr int kIndDiag = 18, kMkDiag = 9;
constexpr int kDiagIndMask = 7 << kIndDiag, kDiagMarkMask = 7 << kMkDiag;
inline int DiagSlot(int sev) { return 2 - std::clamp(sev, 0, 2); }  // indicator / marker offset of a severity
// margins: blame (blame::kMargin = 0, hidden until switched on), problem icons (hidden while there are none),
// line numbers, change markers, folding
constexpr int kMarginDiag = 1, kMarginNumber = 2, kMarginChange = 3, kMarginFold = 4;

// Markdown, SVG and Mermaid (.mmd) text documents can be shown in a preview tab.
bool Previewable(const Doc* d) {
  if (!d || d->kind != DocKind::Text || d->binary) return false;
  return (d->lang && wcscmp(d->lang->id, L"markdown") == 0) || IsSvgDoc(d) || mermaid::IsMermaidPath(d->path);
}

// ---------------------------------------------------------------- helper view & loading
Sci& HelperSci() {
  static Sci s;
  if (!s.hwnd) {
    s.Create(g_mainHwnd, WS_CHILD);
    s(SCI_SETCODEPAGE, SC_CP_UTF8);
    s(SCI_SETUNDOCOLLECTION, 0);
  }
  return s;
}

string DocText(Doc* d) {
  if (!d || !d->sdoc) return {};
  Sci& h = HelperSci();
  h(SCI_SETDOCPOINTER, 0, d->sdoc);
  sptr_t n = h(SCI_GETLENGTH);
  const char* p = (const char*)h(SCI_GETCHARACTERPOINTER);
  string s(p, (size_t)n);
  h(SCI_SETDOCPOINTER, 0, 0);
  return s;
}

void ReleaseDoc(Doc* d) {
  bookmarks::Release(d);  // (its bookmarks into the store while the text is there)
  if (d->sdoc) {
    HelperSci()(SCI_RELEASEDOCUMENT, 0, d->sdoc);
    d->sdoc = 0;
  }
  HugeDoc::Discard(std::move(d->huge));  // (network path: its indexer may be waiting for the share; stopped on a worker)
}

static void DetectIndent(Doc* d, const char* p, size_t n) {
  int tabs = 0, spaces = 0, prevIndent = 0;
  int deltas[9] = {};
  size_t lines = 0, i = 0;
  while (i < n && lines < 3000) {
    size_t e = i;
    while (e < n && p[e] != '\n') e++;
    if (e > i) {
      if (p[i] == '\t') tabs++;
      else {
        int sp = 0;
        while (i + sp < e && p[i + sp] == ' ') sp++;
        if (i + sp < e && p[i + sp] != '\r') {
          if (sp >= 2) spaces++;
          int dlt = std::abs(sp - prevIndent);
          if (dlt >= 2 && dlt <= 8) deltas[dlt]++;
          prevIndent = sp;
        }
      }
    }
    lines++;
    i = e + 1;
  }
  if (tabs > spaces) {
    d->tabSpaces = false;
    d->tabWidth = 4;
  } else if (spaces > 0) {
    d->tabSpaces = true;
    int best = 4;
    if (deltas[2] > deltas[4] * 2 && deltas[2] > deltas[8]) best = 2;
    else if (deltas[8] > deltas[4] * 2) best = 8;
    d->tabWidth = best;
  }
}

// The loader's document; a text that did not get into it whole is dropped (throws std::bad_alloc).
static intptr_t Loaded(Scintilla::ILoader* loader, int status) {
  void* doc = status == SC_STATUS_OK ? loader->ConvertToDocument() : nullptr;
  if (doc) return (intptr_t)doc;
  loader->Release();
  throw std::bad_alloc();
}

static void FinishLoad(std::weak_ptr<Doc> wd, intptr_t sdoc) {
  DocPtr d = wd.lock();
  if (!d) {
    if (sdoc) HelperSci()(SCI_RELEASEDOCUMENT, 0, sdoc);
    return;
  }
  d->sdoc = sdoc;
  d->loading = false;
  for (int i = 0; i < g_wb->GroupCount(); i++) g_wb->Group(i)->DocLoaded(d.get());
  g_wb->UpdateStatus();
}

static void FailLoad(std::weak_ptr<Doc> wd) {
  DocPtr d = wd.lock();
  if (!d) return;
  d->loading = false;
  for (int i = g_wb->GroupCount() - 1; i >= 0; i--)
    if (EditorGroup* g = g_wb->Group(i)) g->CloseDoc(d.get(), false);
  TellNoMemory((L"无法打开 " + d->path).c_str());
}

bool LoadDoc(const DocPtr& d, wstring* err) {
  d->size = FileSize(d->path);
  d->mtime = FileTime(d->path);
  if (d->size >= kHugeLimit) {
    d->kind = DocKind::Huge;
    d->huge = HugeDoc::Open(d->path, err);
    if (!d->huge) return false;
    d->fmt = d->huge->fmt;
    d->lang = LangForPath(d->path);
    return true;
  }
  auto data = std::make_shared<string>();
  if (!ReadAll(d->path, *data)) {
    if (err) *err = LastErrorText();
    return false;
  }
  return LoadDocBytes(d, std::move(data), err);
}

bool LoadDocBytes(const DocPtr& d, std::shared_ptr<string> data, wstring* err) {
  if (LooksBinary(data->data(), data->size())) {
    d->binary = true;
    d->readOnly = true;
    return true;
  }
  d->fmt = DetectFormat(data->data(), data->size(), false);
  d->plain = data->size() >= kLexLimit;
  size_t firstNl = data->find('\n');
  d->lang = LangForPath(d->path, std::string_view(*data).substr(0, std::min<size_t>(firstNl, 200)));
  int opts = d->plain ? SC_DOCUMENTOPTION_STYLES_NONE : SC_DOCUMENTOPTION_DEFAULT;
  auto* loader = (Scintilla::ILoader*)HelperSci()(SCI_CREATELOADER, data->size() + 1024, opts);
  if (!loader) {
    if (err) *err = kNoMemText;
    return false;
  }
  auto work = [loader, data, fmt = d->fmt, d]() -> intptr_t {
    int status = SC_STATUS_OK;
    if (fmt.enc == Enc::UTF8 || fmt.enc == Enc::UTF8BOM) {
      size_t bom = 0;
      DetectBom(data->data(), data->size(), &bom);
      const char* p = data->data() + bom;
      size_t n = data->size() - bom;
      for (size_t off = 0; off < n && status == SC_STATUS_OK; off += 4 << 20) status = loader->AddData(p + off, (Sci_Position)std::min<size_t>(4 << 20, n - off));
      DetectIndent(d.get(), p, n);
    } else {
      string u;
      if (!job::Try([&] { u = ToUtf8(data->data(), data->size(), fmt); })) return Loaded(loader, SC_STATUS_BADALLOC);
      data->clear();
      data->shrink_to_fit();
      status = loader->AddData(u.data(), (Sci_Position)u.size());
      DetectIndent(d.get(), u.data(), u.size());
    }
    return Loaded(loader, status);
  };
  if (data->size() < (2u << 20)) {
    if (job::Try([&] { d->sdoc = work(); })) return true;
    if (err) *err = kNoMemText;
    return false;
  }
  d->loading = true;
  std::weak_ptr<Doc> wd = d;
  StartJob([work, wd] {
    intptr_t sdoc = work();
    RunOnUI([wd, sdoc] { FinishLoad(wd, sdoc); });
  }, [wd] { FailLoad(wd); });
  return true;
}

DocPtr MakeTextDoc(const wstring& title, const string& utf8, const Lang* lang, bool readOnly) {
  auto d = std::make_shared<Doc>();
  d->title = title;
  d->lang = lang ? lang : PlainLang();
  d->readOnly = readOnly;
  d->plain = utf8.size() >= kLexLimit;
  d->fmt.eol = DetectEol(utf8.data(), utf8.size());
  auto* loader = (Scintilla::ILoader*)HelperSci()(SCI_CREATELOADER, utf8.size() + 16,
                                                  d->plain ? SC_DOCUMENTOPTION_STYLES_NONE : SC_DOCUMENTOPTION_DEFAULT);
  if (!loader) throw std::bad_alloc();
  d->sdoc = Loaded(loader, loader->AddData(utf8.data(), (Sci_Position)utf8.size()));
  return d;
}

// ---------------------------------------------------------------- group
EditorGroup::EditorGroup() = default;
EditorGroup::~EditorGroup() {
  LangGone();
  if (sci.hwnd) sci(SCI_SETDOCPOINTER, 0, 0);
}

bool EditorGroup::CreateGroup(HWND parent) {
  if (!Create(parent)) return false;
  sci.Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  InstallFileDrop(sci.hwnd);  // files dragged from Explorer onto the text are opened
  ConfigureSci();
  SetWindowSubclass(sci.hwnd, &job::UiSubclass<&EditorGroup::SciSubclass>, 1, (DWORD_PTR)this);
  sticky = std::make_unique<StickyScroll>(this);
  huge = std::make_unique<HugeView>();
  huge->Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  huge->onState = [this] {
    // the tab's unsaved mark follows the document's edits, as a text tab's follows its save point: closing the tab or
    // the window asks about them (and waits for a save of them to a network path still being written)
    Doc* d = Current();
    if (d && d->kind == DocKind::Huge && d->huge && d->huge == huge->GetDoc() && d->huge->Dirty() != d->dirty) {
      d->dirty = d->huge->Dirty();
      if (int i = IndexOf(d); d->dirty && i == previewTab) previewTab = -1;
      g_wb->DocChanged(d);
      return;
    }
    g_wb->UpdateStatus();
  };
  huge->onFocus = [this] { g_wb->SetActiveGroup(this); };
  md = std::make_unique<MarkdownView>();
  md->Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  md->onFocus = [this] { g_wb->SetActiveGroup(this); };  // (a side preview: the outline follows it)
  img = std::make_unique<ImageView>();
  img->Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  img->onState = [this] {
    if (g_wb->ActiveGroup() == this) g_wb->UpdateStatus();
  };
  img->onFocus = [this] { g_wb->SetActiveGroup(this); };
  hex = std::make_unique<HexView>();
  hex->Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  hex->onState = [this] {
    if (g_wb->ActiveGroup() == this) g_wb->UpdateStatus();
  };
  hex->onFocus = [this] { g_wb->SetActiveGroup(this); };
  pdf = std::make_unique<PdfView>();
  pdf->Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  pdf->onState = [this] {
    if (g_wb->ActiveGroup() == this) g_wb->UpdateStatus();
  };
  pdf->onFocus = [this] { g_wb->SetActiveGroup(this); };
  table.reset(csvview::Create(this));
  uiaName = L"标签页", huge->uiaName = L"大文件", md->uiaName = L"预览", img->uiaName = L"图片", hex->uiaName = L"十六进制";
  pdf->uiaName = L"PDF", table->uiaName = L"表格";
  diff = std::make_unique<DiffView>();
  diff->uiaName = L"差异";
  diff->Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  diff->onState = [this] {
    if (g_wb->ActiveGroup() == this) g_wb->UpdateStatus();
  };
  diff->onFocus = [this] { g_wb->SetActiveGroup(this); };
  crumbs = std::make_unique<Breadcrumbs>(this);
  crumbs->uiaName = L"面包屑";
  crumbs->Create(hwnd, WS_CHILD | WS_CLIPSIBLINGS);
  find =std::make_unique<FindBar>();
  find->CreateBar(hwnd);
  find->onFind = [this](int dir) { OnFind(dir); };
  find->onReplace = [this](bool all) { OnReplace(all); };
  find->onClose = [this] {
    sci(SCI_SETINDICATORCURRENT, 8);
    sci(SCI_INDICATORCLEARRANGE, 0, sci(SCI_GETLENGTH));
    huge->SetHighlight({});
    diff->FindClose();
    md->FindClose();
    pdf->FindClose();
    FocusEditor();
  };
  find->onLayout = [this] { LayoutContent(); };
  diff->findBar = find.get();
  diff->onFindCount = [this](int cur, int total, bool capped) {
    if (find->IsOpen()) find->SetCount(cur, total, capped);
  };
  // find in the Markdown preview (find only)
  md->findBar = find.get();
  md->onFindCount = [this](int cur, int total, bool capped) {
    if (find->IsOpen()) find->SetCount(cur, total, capped);
  };
  md->onOpenFind = [this](const wstring& seed) {
    if (!MdActive()) return;
    g_wb->SetActiveGroup(this);
    find->SetCanReplace(false);
    find->Open(false, seed);
    LayoutContent();
  };
  // find in a PDF (find only)
  pdf->findBar = find.get();
  pdf->onFindCount = [this](int cur, int total, bool capped) {
    if (find->IsOpen()) find->SetCount(cur, total, capped);
  };
  pdf->onOpenFind = [this](const wstring& seed) {
    if (!PdfActive() || !pdf->Ready()) return;
    g_wb->SetActiveGroup(this);
    find->SetCanReplace(false);
    find->Open(false, seed);
    LayoutContent();
  };
  wrap_ =settings::GetBool(L"editor", L"wordWrap", false);
  SetWrap(wrap_);
  return true;
}

void EditorGroup::ConfigureSci() {
  sci(SCI_SETTECHNOLOGY, SC_TECHNOLOGY_DIRECTWRITE);
  sci(SCI_SETCODEPAGE, SC_CP_UTF8);
  sci(SCI_SETBUFFEREDDRAW, 0);
  sci(SCI_SETFONTQUALITY, SC_EFF_QUALITY_LCD_OPTIMIZED);
  sci.S(SCI_SETFONTLOCALE, 0, "zh-CN");
  sci(SCI_USEPOPUP, SC_POPUP_NEVER);
  // margins: blame (0, hidden until switched on), problem icons (hidden while there are none), line numbers,
  // change markers, folding
  sci(SCI_SETMARGINS, 5);
  sci(SCI_SETMARGINTYPEN, blame::kMargin, SC_MARGIN_TEXT);
  sci(SCI_SETMARGINMASKN, blame::kMargin, 0);
  sci(SCI_SETMARGINWIDTHN, blame::kMargin, 0);
  sci(SCI_SETMARGINCURSORN, blame::kMargin, SC_CURSORARROW);
  sci(SCI_MARGINSETSTYLEOFFSET, sci(SCI_ALLOCATEEXTENDEDSTYLES, blame::kStyleCount));
  sci(SCI_SETMARGINTYPEN, kMarginDiag, SC_MARGIN_SYMBOL);
  sci(SCI_SETMARGINMASKN, kMarginDiag, kDiagMarkMask | (1 << bookmarks::kMarker) | (1 << notes::kMarker));  // problems, bookmarks, review notes
  sci(SCI_SETMARGINWIDTHN, kMarginDiag, 0);
  sci(SCI_SETMARGINCURSORN, kMarginDiag, SC_CURSORARROW);
  sci(SCI_SETMARGINSENSITIVEN, kMarginDiag, 1);  // a click puts the caret on the line's problem
  sci(SCI_SETMARGINTYPEN, kMarginNumber, SC_MARGIN_NUMBER);
  sci(SCI_SETMARGINMASKN, kMarginNumber, 0);
  sci(SCI_SETMARGINTYPEN, kMarginChange, SC_MARGIN_SYMBOL);
  // (the conflict background markers draw nothing in a margin; being in a margin's mask lets them be drawn
  // translucently over the text area, layer SC_LAYER_UNDER_TEXT)
  sci(SCI_SETMARGINMASKN, kMarginChange, (1 << 20) | (1 << 21) | (1 << 22) | kConflictMarkMask);
  sci(SCI_SETMARGINWIDTHN, kMarginChange, 6);
  sci(SCI_SETMARGINTYPEN, kMarginFold, SC_MARGIN_SYMBOL);
  sci(SCI_SETMARGINMASKN, kMarginFold, SC_MASK_FOLDERS);
  sci(SCI_SETMARGINWIDTHN, kMarginFold, 16);
  sci(SCI_SETMARGINSENSITIVEN, kMarginFold, 1);
  sci(SCI_SETMARGINLEFT, 0, 4);
  sci(SCI_SETAUTOMATICFOLD, SC_AUTOMATICFOLD_SHOW | SC_AUTOMATICFOLD_CLICK | SC_AUTOMATICFOLD_CHANGE);
  sci(SCI_SETMULTIPLESELECTION, 1);
  sci(SCI_SETADDITIONALSELECTIONTYPING, 1);
  sci(SCI_SETMULTIPASTE, SC_MULTIPASTE_EACH);
  sci(SCI_SETVIRTUALSPACEOPTIONS, SCVS_RECTANGULARSELECTION);
  sci(SCI_SETMOUSESELECTIONRECTANGULARSWITCH, 1);
  sci(SCI_SETRECTANGULARSELECTIONMODIFIER, SCMOD_ALT);
  sci(SCI_SETSCROLLWIDTHTRACKING, 1);
  sci(SCI_SETSCROLLWIDTH, 1);
  sci(SCI_SETENDATLASTLINE, 0);
  sci(SCI_SETINDENTATIONGUIDES, SC_IV_LOOKBOTH);
  sci(SCI_SETIMEINTERACTION, SC_IME_INLINE);
  sci(SCI_SETLAYOUTCACHE, SC_CACHE_PAGE);
  sci(SCI_SETIDLESTYLING, SC_IDLESTYLING_TOVISIBLE);
  sci(SCI_SETEXTRAASCENT, 1);
  sci(SCI_SETEXTRADESCENT, 2);
  sci(SCI_SETCARETPERIOD, 530);
  sci(SCI_SETMARGINOPTIONS, SC_MARGINOPTION_SUBLINESELECT);
  sci(SCI_SETXCARETPOLICY, CARET_SLOP | CARET_EVEN, 40);
  sci(SCI_SETYCARETPOLICY, CARET_EVEN, 0);
  sci(SCI_SETVISIBLEPOLICY, VISIBLE_SLOP | VISIBLE_STRICT, 5);
  sci(SCI_SETTABINDENTS, 1);
  sci(SCI_SETBACKSPACEUNINDENTS, 1);
  sci(SCI_SETCHARACTERCATEGORYOPTIMIZATION, 0x10000);
  sci(SCI_SETMOUSEWHEELCAPTURES, 0);
  sci(SCI_SETMODEVENTMASK, SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT);
  sci(SCI_SETWRAPVISUALFLAGS, SC_WRAPVISUALFLAG_NONE);
  sci(SCI_SETWRAPINDENTMODE, SC_WRAPINDENT_SAME);
  sci(SCI_SETPASTECONVERTENDINGS, 1);
  sci(SCI_ASSIGNCMDKEY, 'Z' + ((SCMOD_CTRL | SCMOD_SHIFT) << 16), SCI_REDO);
  sci(SCI_ASSIGNCMDKEY, SCK_HOME, SCI_VCHOMEWRAP);
  sci(SCI_ASSIGNCMDKEY, SCK_END, SCI_LINEENDWRAP);
  sci(SCI_ASSIGNCMDKEY, SCK_HOME + (SCMOD_SHIFT << 16), SCI_VCHOMEWRAPEXTEND);
  sci(SCI_ASSIGNCMDKEY, SCK_END + (SCMOD_SHIFT << 16), SCI_LINEENDWRAPEXTEND);
  // VS Code: copy / cut without a selection act on the whole line
  sci(SCI_ASSIGNCMDKEY, 'C' + (SCMOD_CTRL << 16), SCI_COPYALLOWLINE);
  sci(SCI_ASSIGNCMDKEY, 'X' + (SCMOD_CTRL << 16), SCI_CUTALLOWLINE);
  sci(SCI_ASSIGNCMDKEY, SCK_INSERT + (SCMOD_CTRL << 16), SCI_COPYALLOWLINE);
  // autocomplete popup
  sci(SCI_AUTOCSETIGNORECASE, 1);
  sci(SCI_AUTOCSETCASEINSENSITIVEBEHAVIOUR, SC_CASEINSENSITIVEBEHAVIOUR_IGNORECASE);
  sci(SCI_AUTOCSETAUTOHIDE, 1);
  sci(SCI_AUTOCSETMAXHEIGHT, 12);
  sci(SCI_AUTOCSETMAXWIDTH, 60);
  sci(SCI_AUTOCSETCANCELATSTART, 0);
  sci(SCI_AUTOCSETDROPRESTOFWORD, 0);
  sci(SCI_AUTOCSETCHOOSESINGLE, 0);
  sci(SCI_AUTOCSETTYPESEPARATOR, '?');
  sci(SCI_AUTOCSETOPTIONS, SC_AUTOCOMPLETE_FIXED_SIZE);
  sci(SCI_SETWHITESPACESIZE, 1);
  sci(SCI_SETMOUSEDWELLTIME, 600);
  sci(SCI_CALLTIPSETPOSITION, 1);  // above the text
  sci(SCI_SETVIEWWS, settings::GetBool(L"editor", L"renderWhitespace", false) ? SCWS_VISIBLEONLYININDENT : SCWS_INVISIBLE);
  sci(SCI_EOLANNOTATIONSETVISIBLE, EOLANNOTATION_STANDARD);
  ApplyDarkScrollbars(sci.hwnd);
  ApplyEditorTheme(sci, g_wb->editorZoom);
  SetupConflictStyles();
  SetupDiagStyles();
  blame::SetupStyles(sci);
}

void EditorGroup::ApplyTheme() {
  ApplyDarkScrollbars(sci.hwnd);
  if (attached_) ApplyDocLang(attached_);
  else {
    ApplyEditorTheme(sci, g_wb->editorZoom);
    SetupConflictStyles();
    SetupDiagStyles();
    blame::SetupStyles(sci);
  }
  UpdateMargin(true);
  huge->ApplyZoom(g_wb->editorZoom);
  md->ApplyZoom(g_wb->editorZoom);
  diff->ApplyZoom(g_wb->editorZoom);
  hex->ApplyZoom(g_wb->editorZoom);
  table->ApplyZoom(g_wb->editorZoom);
  UpdateConflictActions();  // (zoom)
  crumbs->Invalidate();
  if (sticky) sticky->StylesChanged();
  Invalidate();
  InvalidateRect(sci.hwnd, nullptr, TRUE);
}

void EditorGroup::ApplyDocLang(Doc* d) {
  ApplyLang(sci, d->kind == DocKind::Diff ? LangById(L"diff") : d->lang, d->plain, g_wb->editorZoom, identStyles_);
  SetupConflictStyles();
  SetupDiagStyles();
  blame::SetupStyles(sci);
  sci(SCI_SETCARETLINEVISIBLEALWAYS, 1);
  csvview::SetupEditor(this, d);  // (CSV: the column colours)
  // `$` is part of identifiers in some languages (double click, word highlight, go to definition)
  static const char kWord[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
  const wchar_t* id = d->lang ? d->lang->id : L"";
  bool dollar = !wcscmp(id, L"javascript") || !wcscmp(id, L"typescript") || !wcscmp(id, L"php") ||
                !wcscmp(id, L"powershell") || !wcscmp(id, L"shellscript") || !wcscmp(id, L"perl");
  sci.S(SCI_SETWORDCHARS, 0, dollar ? (string(kWord) + "$").c_str() : kWord);
  if (d->semLang != d->lang) {  // (else they stay: the update changes what differs)
    for (int k = 0; k < 5; k++) {
      sci(SCI_SETINDICATORCURRENT, kIndSem + k);
      sci(SCI_INDICATORCLEARRANGE, 0, sci(SCI_GETLENGTH));
    }
    d->semLang = d->lang;
  }
  RefreshSemantic();
  if (sticky) sticky->StylesChanged();
}

void EditorGroup::SetWrap(bool on) {
  wrap_ = on;
  sci(SCI_SETWRAPMODE, on ? SC_WRAP_WORD : SC_WRAP_NONE);
  UpdateConflictActions();
}

void EditorGroup::SetupDocOnce(Doc* d) {
  if (d->sciReady) return;
  d->sciReady = true;
  sci(SCI_SETUNDOCOLLECTION, 1);
  sci(SCI_EMPTYUNDOBUFFER);
  sci(SCI_SETSAVEPOINT);
  sci(SCI_SETEOLMODE, d->fmt.eol);
  sci(SCI_SETUSETABS, d->tabSpaces ? 0 : 1);
  sci(SCI_SETTABWIDTH, d->tabWidth);
  sci(SCI_SETINDENT, d->tabWidth);
  sci(SCI_SETREADONLY, d->readOnly ? 1 : 0);
}

void EditorGroup::SaveState() {
  Doc* d = Current();
  if (!d) return;
  ViewState& s = states_[d];
  s.valid = true;
  if (d->kind == DocKind::Huge) {
    huge->SaveView(s.hugeTop, s.hugeLine, s.hugeCol);
  } else if (d->kind == DocKind::Hex) {
    if (hex->Current() == d) hex->SaveView(s.hexTop, s.hexCaret, s.hexAnchor);
  } else if (d->kind == DocKind::Pdf) {
    if (pdf->Current() == d) s.pdfSpot = pdf->GetSpot();
  } else if (attached_ == d) {
    s.first = sci(SCI_GETFIRSTVISIBLELINE);
    s.anchor = sci(SCI_GETANCHOR);
    s.caret = sci(SCI_GETCURRENTPOS);
    s.xoff = sci(SCI_GETXOFFSET);
  }
}

void EditorGroup::RestoreState(Doc* d) {
  auto it = states_.find(d);
  if (it == states_.end() || !it->second.valid) return;
  ViewState& s = it->second;
  if (d->kind == DocKind::Huge) {
    if (s.gotoLine > 0) {  // (asked while the file was still being read: a network file found to be huge)
      s.hugeLine = s.gotoLine - 1, s.hugeCol = std::max(0, s.gotoCol - 1);
      s.gotoLine = 0;
    }
    huge->GotoLine(s.hugeLine, s.hugeCol);
  } else if (d->kind == DocKind::Hex) {
    hex->RestoreView(s.hexTop, s.hexCaret, s.hexAnchor);
  } else if (d->kind == DocKind::Pdf) {
    pdf->SetSpot(s.pdfSpot);
  } else {
    sci(SCI_SETSEL, s.anchor, s.caret);
    sci(SCI_SETFIRSTVISIBLELINE, s.first);
    sci(SCI_SETXOFFSET, s.xoff);
    if (s.gotoLine > 0) {
      ApplyGoto(s.gotoLine, s.gotoCol, s.gotoLen);
      s.gotoLine = 0;
    }
  }
}

void EditorGroup::Attach(Doc* d) {
  job::OnThrow hide([&] {  // (no memory to show it: not the text of another tab in its place)
    if (attached_ != d) ShowWindow(sci.hwnd, SW_HIDE);
  });
  if (attached_ != d) LangGone();
  bool showSci = false, showHuge = false, showMd = false, showImg = false, showDiff = false, showHex = false, showCsv = false, showPdf = false, showCmp = false;
  if (d) {
    if (d->kind == DocKind::Diff && d->sideBySide) showDiff = true;  // its (empty) sdoc is never attached
    else if (d->kind == DocKind::Huge) showHuge = true;
    else if (d->kind == DocKind::Hex) showHex = true;
    else if (d->kind == DocKind::Pdf) showPdf = !d->loading;
    else if (d->kind == DocKind::ImageCmp) showCmp = true;
    else if (d->kind == DocKind::Image || (d->kind == DocKind::Preview && d->svgPreview)) showImg = true;
    else if (d->kind == DocKind::Preview && d->csvTable) showCsv = true;
    else if (d->kind == DocKind::Preview) showMd = true;
    else if (!d->binary && !d->loading && d->sdoc) showSci = true;
  }
  if (showSci) {
    if (attached_ != d) {
      sci(SCI_SETDOCPOINTER, 0, d->sdoc);
      attached_ = d;
      SetupDocOnce(d);
      ApplyDocLang(d);
      bookmarks::Apply(d);  // (its gutter shows them: before the margins are sized)
      notes::ApplyMarkers(d);
      marginDigits_ = 0;
      UpdateMargin();
      if (auto st = states_.find(d); st == states_.end() || !st->second.valid) {
        // shown here for the first time: from the top (Scintilla keeps the previous document's scroll position)
        sci(SCI_SETFIRSTVISIBLELINE, 0);
        sci(SCI_SETXOFFSET, 0);
      }
      RestoreState(d);
      if (d->gitBaseState == 0) RefreshGitBase(d);
      UpdateChangeMarkers();
      ScanConflicts();
      diag::Show(d);  // problems published since it was last shown (or a document opened after the task ran)
    }
  } else if (attached_) {
    sci(SCI_SETDOCPOINTER, 0, 0);
    attached_ = nullptr;
    ScanConflicts();  // forgets the blocks
  }
  if (showHuge && huge->GetDoc() != d->huge) {
    huge->SetDoc(d->huge);
    huge->ApplyZoom(g_wb->editorZoom);
    RestoreState(d);
  }
  if (showMd) {
    md->ApplyZoom(g_wb->editorZoom);
    if (md->Current() != d) md->SetDoc(g_wb->Share(d));
  }
  if (showImg && img->Current() != d) img->SetDoc(g_wb->Share(d));
  if (showCsv) {
    table->ApplyZoom(g_wb->editorZoom);
    table->SetDoc(g_wb->Share(d));
  }
  if (showHex && hex->Current() != d) {
    hex->SetDoc(g_wb->Share(d));
    RestoreState(d);
  }
  if (showPdf && pdf->Current() != d) {
    pdf->SetDoc(g_wb->Share(d));
    RestoreState(d);
  }
  bool sameDiff = showDiff && diff->Current() == d && diff->Visible();  // still shown: the find bar stays open
  bool sameMd = showMd && md->FindActive() && md->Current() == d && md->Visible();
  bool samePdf = showPdf && pdf->FindActive() && pdf->Current() == d && pdf->Visible();
  if (showDiff) diff->SetDoc(g_wb->Share(d));  // also re-diffs a doc whose texts changed (diffVersion)
  ShowWindow(sci.hwnd, showSci ? SW_SHOWNA : SW_HIDE);
  huge->Show(showHuge);
  md->Show(showMd);
  img->Show(showImg);
  hex->Show(showHex);
  pdf->Show(showPdf);
  diff->Show(showDiff);
  table->Show(showCsv);
  if (showCmp && !imgCmp) imgCmp.reset(imgcmp::Create(this)), imgCmp->uiaName = L"图片比较";
  if (imgCmp) {  // (hidden, it lets go of the pictures)
    imgCmp->Show(showCmp);
    if (!showCmp) imgCmp->SetDoc(nullptr);
  }
  if (!showCsv) table->SetDoc(nullptr);
  if (find->IsOpen() && ((md->FindActive() && !sameMd) || (pdf->FindActive() && !samePdf) || !(showSci || showHuge || sameDiff || sameMd || samePdf))) find->Close();
  if (!showDiff && !sameMd && !samePdf) find->SetCanReplace(true);
  LayoutContent();
  if (showCmp) imgCmp->SetDoc(g_wb->Share(d));  // (with its size known)
  if (sticky) sticky->Update(true);  // (another document, or none: the views let go of the old one)
  Invalidate();
  diffseq::Shown(d);
  preview::Poke();
}

wstring EditorGroup::Remote(const wstring& op, const wstring& arg) {
  if (op.rfind(L"diff.", 0) == 0) return DiffActive() ? diff->Remote(op, arg) : L"error: no side-by-side diff shown";
  if (op.rfind(L"conflict.", 0) == 0) return ConflictRemote(op, arg);
  if (op.rfind(L"blame.", 0) == 0) return blame::Remote(*this, op, arg);
  if (op.rfind(L"git.", 0) == 0) return GitRemote(op, arg);
  if (op.rfind(L"diag", 0) == 0) return DiagRemote(op, arg);
  if (op == L"tones" || op == L"sig") return LangRemote(op, arg);
  if (op.rfind(L"crumb", 0) == 0) return crumbs->Remote(op, arg);
  if (op.rfind(L"sticky", 0) == 0) return sticky->Remote(op, arg);
  if (op.rfind(L"hex.", 0) == 0) return hex->Visible() ? hex->Remote(op.substr(4), arg) : L"error: no hex view shown";
  if (op.rfind(L"imgcmp.", 0) == 0) return imgCmp && imgCmp->Visible() ? imgCmp->Remote(op.substr(7), arg) : L"error: no image comparison shown";
  if (op.rfind(L"pdf.", 0) == 0) return pdf->Visible() ? pdf->Remote(op.substr(4), arg) : L"error: no PDF shown";
  if (op == L"testhtml") {  // testhtml <file>|off: a CF_HTML (or plain HTML) file as the clipboard's HTML for pastemd
    if (Trim(arg).empty() || Trim(arg) == L"off") return htmlmd::SetTestHtml(false), L"ok off";
    string payload;
    if (!ReadAll(Trim(arg), payload)) return L"error: cannot read " + Trim(arg);
    htmlmd::SetTestHtml(true, payload);
    return Format(L"ok %u bytes", (unsigned)payload.size());
  }
  if (op == L"pastemd") return htmlmd::TestMode() ? PasteMarkdown() : L"error: testhtml first (the real clipboard is not read)";
  if (op == L"md") return mdedit::Remote(*this, arg);
  return L"error: unknown editor op " + op + L" (diff.*|conflict.*|blame.*|git.*|diag*|tones|sig|crumb*|sticky*|hex.*|imgcmp.*|testhtml file|off|pastemd|md <op>)";
}

wstring EditorGroup::PasteMarkdown() {
  Doc* d = Current();
  if (!d || d->kind != DocKind::Text || !IsWindowVisible(sci.hwnd)) return L"error: no text editor";
  if (sci(SCI_GETREADONLY)) return L"error: read-only";
  // inside a fenced code block Markdown would end the block early: an ordinary paste there
  bool inCode = false;
  {
    sptr_t line = sci(SCI_LINEFROMPOSITION, sci(SCI_GETSELECTIONSTART));
    const char* text = (const char*)sci(SCI_GETCHARACTERPOINTER);
    sptr_t end = sci(SCI_POSITIONFROMLINE, line);
    char fc = 0;  // the open fence's character and length
    size_t flen = 0;
    for (sptr_t p = 0; text && p < end;) {
      sptr_t e = p;
      while (e < end && text[e] != '\n' && text[e] != '\r') e++;
      sptr_t k = p;
      while (k < e && (text[k] == ' ' || text[k] == '\t' || text[k] == '>')) k++;  // (in quotes and list items too)
      if (k < e && (text[k] == '`' || text[k] == '~')) {
        char ch = text[k];
        size_t run = 0;
        while (k + (sptr_t)run < e && text[k + run] == ch) run++;
        bool restBlank = true;
        for (sptr_t r = k + run; r < e; r++)
          if (text[r] != ' ' && text[r] != '\t') restBlank = false;
        if (run >= 3) {
          if (!fc) {
            bool tickInInfo = false;  // ("```js`x" is no fence)
            for (sptr_t r = k + run; ch == '`' && r < e; r++)
              if (text[r] == '`') tickInInfo = true;
            if (!tickInInfo) fc = ch, flen = run;
          } else if (ch == fc && run >= flen && restBlank)
            fc = 0;
        }
      }
      p = e;
      while (p < end && (text[p] == '\n' || text[p] == '\r')) p++;
    }
    inCode = fc != 0;
  }
  string payload;
  if (inCode || !htmlmd::ClipboardHtml(hwnd, payload)) {
    if (htmlmd::TestMode()) return inCode ? L"plain (code block)" : L"error: no HTML";
    sci(SCI_PASTE);  // (no HTML on the clipboard: an ordinary paste)
    return L"plain";
  }
  HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
  htmlmd::Result r = htmlmd::Convert(payload);
  SetCursor(old);
  if (r.markdown.empty()) {
    if (htmlmd::TestMode()) return L"error: empty";
    sci(SCI_PASTE);
    return L"plain";
  }
  // several selections or a rectangle: the main one only (replacing from the first to the last would take the text
  // between them too)
  if (sci(SCI_GETSELECTIONS) > 1 || sci(SCI_SELECTIONISRECTANGLE)) {
    int m = (int)sci(SCI_GETMAINSELECTION);
    sptr_t an = sci(SCI_GETSELECTIONNANCHOR, m), ca = sci(SCI_GETSELECTIONNCARET, m);
    sci(SCI_SETSELECTION, ca, an);
  }
  // a single paragraph goes in as it is; blocks get blank lines around them, as Markdown needs
  const string& md = r.markdown;
  size_t digits = md.find_first_not_of("0123456789");  // ("1. " starts a list; "3.5 billion" is text)
  bool blocks = md.find("\n\n") != string::npos || md.rfind("#", 0) == 0 || md.rfind("```", 0) == 0 || md.rfind("~~~", 0) == 0 ||
                md.rfind("- ", 0) == 0 || md.rfind("-\n", 0) == 0 || md == "-" || md.rfind("> ", 0) == 0 ||
                (md.rfind("|", 0) == 0 && md.find('\n') != string::npos) || md.rfind("$$", 0) == 0 || md == "---" ||
                (digits > 0 && digits <= 9 && digits < md.size() && md[digits] == '.' &&
                 (digits + 1 == md.size() || md[digits + 1] == ' ' || md[digits + 1] == '\n'));
  const char* eol = sci(SCI_GETEOLMODE) == SC_EOL_CRLF ? "\r\n" : sci(SCI_GETEOLMODE) == SC_EOL_CR ? "\r" : "\n";
  string body;
  body.reserve(md.size() + md.size() / 16);
  for (char c : md) c == '\n' ? body += eol : body += c;
  if (blocks) {
    sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
    // blank (white space only) between from and to; longer than 4096 characters: taken as not blank (it may have text
    // further on, which would then be replaced)
    auto blank = [&](sptr_t from, sptr_t to) {
      if (to - from > 4096) return false;
      for (sptr_t p = from; p < to; p++) {
        char c = (char)sci(SCI_GETCHARAT, p);
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return false;
      }
      return true;
    };
    auto lineBlank = [&](sptr_t line) {
      return line < 0 || line >= sci(SCI_GETLINECOUNT) || blank(sci(SCI_POSITIONFROMLINE, line), sci(SCI_GETLINEENDPOSITION, line));
    };
    sptr_t la = sci(SCI_LINEFROMPOSITION, a), lb = sci(SCI_LINEFROMPOSITION, b);
    sptr_t lineA = sci(SCI_POSITIONFROMLINE, la), endB = sci(SCI_GETLINEENDPOSITION, lb);
    string pre, post;
    auto spaceAt = [&](sptr_t p) { char c = (char)sci(SCI_GETCHARAT, p); return c == ' ' || c == '\t'; };
    if (!blank(lineA, a)) {  // text before it on its line: split there (the spaces at the split go)
      pre = string(eol) + eol;
      while (a > lineA && spaceAt(a - 1)) a--;
    } else {
      a = lineA;  // (white space before it: dropped, four spaces would make the first block code)
      if (la > 0 && !lineBlank(la - 1)) pre = eol;
    }
    if (!blank(b, endB)) {  // text after it on its line
      post = string(eol) + eol;
      while (b < endB && spaceAt(b)) b++;
    } else {
      b = std::max(a, endB);
      if (lb + 1 < sci(SCI_GETLINECOUNT) && !lineBlank(lb + 1)) post = eol;
      else if (b == sci(SCI_GETLENGTH)) post = eol;  // (the document ends with a line break)
    }
    body = pre + body + post;
    sci(SCI_SETSELECTION, b, a);
  }
  sci(SCI_BEGINUNDOACTION);
  sci(SCI_REPLACESEL, 0, (sptr_t)body.c_str());
  sci(SCI_ENDUNDOACTION);
  sci(SCI_SCROLLCARET);
  if (r.omittedImages) g_wb->Notify(Format(L"已粘贴为 Markdown；%d 张内嵌图片过大，已省略（保留了图片说明）", r.omittedImages), 1);
  return Format(L"ok %u bytes; omitted images %d", (unsigned)body.size(), r.omittedImages);
}

bool EditorGroup::PdfActive() const {
  Doc* d = Current();
  return d && d->kind == DocKind::Pdf && pdf->Current() == d && pdf->Visible();
}

bool EditorGroup::MdActive() const {
  Doc* d = Current();
  return d && d->kind == DocKind::Preview && !d->csvTable && !d->svgPreview && md->Current() == d && md->Visible();
}

bool EditorGroup::DiffActive() const {
  Doc* d = Current();
  return d && d->kind == DocKind::Diff && d->sideBySide && diff->Current() == d;
}

void EditorGroup::DiffNav(int dir) {
  if (DiffActive()) diff->NextChange(dir);
}

void EditorGroup::DiffToggleInline() {
  if (DiffActive()) diff->SetInline(!diff->IsInline());
}

void EditorGroup::DiffRefresh(Doc* d) {
  if (d && DiffActive() && Current() == d) diff->Refresh();
}

void EditorGroup::ShowDoc(const DocPtr& d, bool focus, bool preview) {
  int i = IndexOf(d.get());
  if (i < 0) {
    // Replace the current preview tab when opening another preview.
    if (preview && previewTab >= 0 && previewTab < (int)tabs.size() && !tabs[previewTab]->dirty) {
      DocPtr old = tabs[previewTab];
      if (active == previewTab) SaveState();
      tabs[previewTab] = d;
      states_.erase(old.get());
      diff->Forget(old.get());
      i = previewTab;
      if (attached_ == old.get()) {
        sci(SCI_SETDOCPOINTER, 0, 0);
        attached_ = nullptr;
      }
      if (!g_wb->AnyTabShows(old.get())) g_wb->ForgetDoc(old.get());
    } else {
      i = active >= 0 ? active + 1 : (int)tabs.size();
      tabs.insert(tabs.begin() + i, d);
      if (previewTab >= i) previewTab++;
      if (preview) previewTab = i;
    }
  } else if (!preview && i == previewTab) {
    previewTab = -1;
  }
  ActivateTab(i, focus);
}

void EditorGroup::ActivateTab(int i, bool focus) {
  if (i < 0 || i >= (int)tabs.size()) return;
  if (i != active) SaveState();
  if (Doc* prev = Current(); prev && prev != tabs[i].get()) autosave::FocusLost(prev);  // (another tab: saved soon)
  active = i;
  Attach(tabs[i].get());
  LayoutTabs();
  // scroll tab into view
  if (i < (int)tabRects_.size()) {
    auto& r = tabRects_[i];
    float avail = W() - ActionsW();
    if (r.x - tabScroll_ < 0) tabScroll_ = r.x;
    else if (r.x + r.w - tabScroll_ > avail) tabScroll_ = r.x + r.w - avail;
  }
  g_wb->SetActiveGroup(this);
  if (focus) FocusEditor();
  g_wb->UpdateStatus();
  g_wb->UpdateTitle();
  Invalidate();
}

void EditorGroup::ReplaceTab(int i, const DocPtr& d) {
  if (i < 0 || i >= (int)tabs.size() || tabs[i] == d) return;
  DocPtr old = tabs[i];
  HWND f = GetFocus();
  bool focused = i == active && f && IsChild(hwnd, f) && f != find->hwnd && !IsChild(find->hwnd, f);
  tabs[i] = d;
  if (i == active) Attach(d.get());
  LetGo(old.get());
  LayoutTabs();
  if (focused) FocusEditor();  // (the view that had it may be hidden now)
  if (!g_wb->AnyTabShows(old.get())) g_wb->ForgetDoc(old.get());
  g_wb->UpdateStatus();
  g_wb->UpdateTitle();
  Invalidate();
}

int EditorGroup::IndexOf(Doc* d) const {
  for (int i = 0; i < (int)tabs.size(); i++)
    if (tabs[i].get() == d) return i;
  return -1;
}

void EditorGroup::PinPreview() {
  if (previewTab >= 0) {
    previewTab = -1;
    Invalidate();
  }
}

void EditorGroup::DocLoaded(Doc* d) {
  if (Current() == d) Attach(d);
  Invalidate();
}

bool EditorGroup::CloseTab(int i, bool ask) {
  if (i < 0 || i >= (int)tabs.size()) return true;
  DocPtr d = tabs[i];
  bool last = true;
  for (int g = 0; g < g_wb->GroupCount(); g++) {
    auto* grp = g_wb->Group(g);
    if (grp != this && grp->IndexOf(d.get()) >= 0) last = false;
  }
  if (ask && last && d->dirty && !g_wb->ConfirmClose({d.get()})) return false;
  if (i == active) SaveState();
  tabs.erase(tabs.begin() + i);
  if (previewTab == i) previewTab = -1;
  else if (previewTab > i) previewTab--;
  if (attached_ == d.get() && active == i && !tabs.empty()) {  // (the last one: ShowNothing)
    sci(SCI_SETDOCPOINTER, 0, 0);
    attached_ = nullptr;
  }
  LetGo(d.get());
  if (tabs.empty()) {
    active = -1;
    ShowNothing();
  } else {
    if (active > i || active >= (int)tabs.size()) active = std::max(0, active - 1);
    int a = active;
    active = -1;
    ActivateTab(a, HasFocus() || EditorFocused());
  }
  if (last) g_wb->ForgetDoc(d.get());
  TabsClosed();
  return true;
}

// A closed tab's document: its view state here goes, and the views showing it are emptied. (The text view: Attach.)
void EditorGroup::LetGo(Doc* d) {
  states_.erase(d);
  if (md->Current() == d) md->SetDoc(nullptr);
  if (img->Current() == d) img->SetDoc(nullptr);
  if (hex->Current() == d) hex->SetDoc(nullptr);
  if (pdf->Current() == d) pdf->SetDoc(nullptr);
  if (table->Current() == d) table->SetDoc(nullptr);
  if (imgCmp && imgCmp->Current() == d) imgCmp->SetDoc(nullptr);
  diff->Forget(d);
  if (huge->GetDoc() == d->huge && d->huge) huge->SetDoc(nullptr);
}

// No document left. The text view's Direct2D target goes first (a change of technology releases it; the next paint
// makes a new one): emptying and hiding the view resizes it (scroll bar, breadcrumbs), and Direct2D keeps the old
// bitmap of every resize, as large as the view, until the target draws again, which a hidden view does not.
void EditorGroup::ShowNothing() {
  sptr_t tech = sci(SCI_GETTECHNOLOGY);
  sci(SCI_SETTECHNOLOGY, SC_TECHNOLOGY_DEFAULT);
  Attach(nullptr);
  sci(SCI_SETTECHNOLOGY, tech);
}

// After tabs were closed: a split group left without any goes too (not inside its own message).
void EditorGroup::TabsClosed() {
  if (tabs.empty() && g_wb->GroupCount() > 1) {
    EditorGroup* self = this;
    RunOnUI([self] {
      for (int g = 0; g < g_wb->GroupCount(); g++)
        if (g_wb->Group(g) == self && self->tabs.empty()) g_wb->CloseGroup(self);
    });
  }
  g_wb->UpdateStatus();
  g_wb->UpdateTitle();
  Invalidate();
}

bool EditorGroup::CloseDoc(Doc* d, bool ask) {
  int i = IndexOf(d);
  return i < 0 || CloseTab(i, ask);
}

void EditorGroup::CloseOthers(int keep) {
  DocPtr k = keep >= 0 && keep < (int)tabs.size() ? tabs[keep] : nullptr;
  for (int i = (int)tabs.size() - 1; i >= 0; i--)
    if (tabs[i] != k && !CloseTab(i)) return;
}

void EditorGroup::CloseRight(int from) {
  for (int i = (int)tabs.size() - 1; i > from; i--)
    if (!CloseTab(i)) return;
}

bool EditorGroup::CloseAll(bool ask) {
  std::vector<Doc*> dirty;
  for (auto& t : tabs)
    if (t->dirty) dirty.push_back(t.get());
  if (ask && !dirty.empty() && !g_wb->ConfirmClose(dirty)) return false;
  if (tabs.empty()) return true;
  // All at once: closed one by one, every remaining document would be shown in turn (work for nothing, and each
  // leaves two bitmaps behind in the text view's Direct2D target, see ShowNothing).
  std::vector<DocPtr> gone;
  gone.swap(tabs);
  active = previewTab = -1;
  for (auto& d : gone) LetGo(d.get());
  ShowNothing();
  LayoutTabs();
  for (auto it = gone.rbegin(); it != gone.rend(); ++it)  // (from the last: the first one is reopened first)
    if (!g_wb->AnyTabShows(it->get())) g_wb->ForgetDoc(it->get());
  TabsClosed();
  return true;
}

void EditorGroup::NextTab(int dir) {
  if (tabs.size() < 2) return;
  ActivateTab((active + dir + (int)tabs.size()) % (int)tabs.size());
}

void EditorGroup::FocusEditor() {
  Doc* d = Current();
  if (!d) {
    SetFocus(hwnd);
    return;
  }
  if (d->kind == DocKind::Huge) huge->Focus();
  else if (d->kind == DocKind::Hex) hex->Focus();
  else if (d->kind == DocKind::Pdf && !d->loading) pdf->Focus();
  else if (img->Current() == d && img->Visible()) img->Focus();
  else if (diff->Current() == d && diff->Visible()) diff->Focus();
  else if (table->Current() == d && table->Visible()) table->Focus();
  else if (d->kind == DocKind::ImageCmp && imgCmp) imgCmp->Focus();
  else if (d->kind == DocKind::Preview) md->Focus();
  else if (attached_ == d) SetFocus(sci.hwnd);
  else SetFocus(hwnd);
}

bool EditorGroup::EditorFocused() const {
  HWND f = GetFocus();
  return f && (f == sci.hwnd || f == huge->hwnd || f == md->hwnd || f == img->hwnd || f == hex->hwnd || f == pdf->hwnd || IsChild(pdf->hwnd, f) || f == diff->hwnd || f == table->hwnd || IsChild(table->hwnd, f) || (imgCmp && f == imgCmp->hwnd) || f == hwnd || IsChild(find->hwnd, f) || f == find->hwnd);
}

// ---------------------------------------------------------------- layout & tabs
void EditorGroup::Resized() {
  LayoutContent();
  LayoutTabs();
  SigMoved();
}

float EditorGroup::CrumbsH() const { return crumbs && crumbs->Wanted() ? Breadcrumbs::kHeight : 0; }

void EditorGroup::UpdateCrumbs() {
  LayoutContent();
  Invalidate();
}

void EditorGroup::LayoutContent() {
  int y = Px(TabsH() + CrumbsH());
  int w = wpx_, h = std::max(0, hpx_ - y);
  if (crumbs) {
    if (y > Px(TabsH()))
      SetWindowPos(crumbs->hwnd, nullptr, 0, Px(TabsH()), w, y - Px(TabsH()), SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    else ShowWindow(crumbs->hwnd, SW_HIDE);
    crumbs->DocShown();
  }
  MoveWindow(sci.hwnd, 0, y, w, h, TRUE);
  huge->Move(0, y, w, h);
  md->Move(0, y, w, h);
  img->Move(0, y, w, h);
  hex->Move(0, y, w, h);
  pdf->Move(0, y, w, h);
  table->Move(0, y, w, h);
  if (imgCmp) imgCmp->Move(0, y, w, h);
  diff->Move(0, y, w, h);
  if (find->IsOpen()) {
    float fw = std::min(find->Width(), std::max(90.f, W() - 24));  // (the bar drops parts of itself when narrow)
    int fy = y + (DiffActive() ? Px(diff->HeaderHeight()) : 0);  // below a diff's header (its buttons)
    SetWindowPos(find->hwnd, HWND_TOP, Px(std::max(0.f, W() - fw - 18)), fy, Px(fw), Px(find->Height()), SWP_SHOWWINDOW | SWP_NOACTIVATE);
  }
  UpdateConflictActions();
}

static wchar_t DocIcon(Doc* d, D2D1_COLOR_F& col) {
  wstring e = PathExt(d->path);
  col = g_theme.fgMuted;
  if (d->kind == DocKind::Preview && d->csvTable) return col = Hex(0x89D185), (wchar_t)0xEBB7;  // (codicon table)
  if (d->kind == DocKind::Preview) return col = Hex(0x519ABA), ic::OpenPreview;
  if (d->kind == DocKind::Diff || d->kind == DocKind::ImageCmp) return col = Hex(0xE2C08D), ic::Diff;
  if (d->kind == DocKind::Huge) return col = Hex(0xCBCB41), ic::Database;
  if (d->kind == DocKind::Hex) return col = Hex(0x8DA1B9), ic::FileBinary;
  if (d->kind == DocKind::Pdf) return col = Hex(0xE34C26), ic::FilePdf;
  if (d->kind == DocKind::Image || e == L"svg") return col = Hex(0xA074C4), ic::FileMedia;
  if (e == L"md" || e == L"markdown") return col = Hex(0x519ABA), ic::Markdown;
  if (e == L"csv" || e == L"tsv" || e == L"tab" || e == L"psv") return col = Hex(0x89D185), (wchar_t)0xEBB7;  // (codicon table)
  if (e == L"json" || e == L"jsonc" || e == L"jsonl" || e == L"ndjson" || e == L"jsonlines") return col = Hex(0xCBCB41), ic::Json;
  if (e == L"cpp" || e == L"cc" || e == L"cxx" || e == L"c" || e == L"h" || e == L"hpp") return col = Hex(0x519ABA), ic::FileCode;
  if (e == L"js" || e == L"mjs" || e == L"ts" || e == L"tsx" || e == L"jsx") return col = Hex(0xCBCB41), ic::FileCode;
  if (e == L"py") return col = Hex(0x3572A5), ic::FileCode;
  if (e == L"rs" || e == L"go" || e == L"java" || e == L"cs") return col = Hex(0xE37933), ic::FileCode;
  if (e == L"html" || e == L"htm" || e == L"xml") return col = Hex(0xE37933), ic::Code;
  if (e == L"css" || e == L"scss") return col = Hex(0x519ABA), ic::Code;
  if (e == L"log" || e == L"txt") return ic::Text;
  if (d->binary) return ic::FileBinary;
  if (d->path.empty()) return ic::File;
  return ic::FileCode;
}

constexpr float kLockW = 18;  // the lock on the tab of a locked preview

// The buttons at the right end of the tab bar, from the right: 0 split, 1 the document's own (a preview; a table's
// source), 2 lock / follow (a preview beside the editor)
std::vector<int> EditorGroup::Actions() const {
  std::vector<int> v{0};
  Doc* cur = Current();
  if (Previewable(cur) || csvview::TitleAction(cur, nullptr)) v.push_back(1);
  if (preview::IsSide(cur)) v.push_back(2);
  return v;
}

float EditorGroup::ActionsW() const { return 18 + 26.f * std::max<size_t>(2, Actions().size()); }

void EditorGroup::LayoutTabs() {
  tabRects_.clear();
  auto* f = gfx::Fmt(gfx::Role::UI);
  float x = 0;
  for (auto& t : tabs) {
    float w = std::clamp(gfx::TextWidth(t->title, f) + 62 + (preview::Locked(t.get()) ? kLockW : 0), 80.f, 320.f);
    tabRects_.push_back({x, w});
    x += w;
  }
  float avail = W() - ActionsW();
  tabScroll_ = std::clamp(tabScroll_, 0.f, std::max(0.f, x - avail));
}

void EditorGroup::Paint(Canvas& c) {
  bool activeGroup = g_wb->ActiveGroup() == this;
  float th = TabsH();
  c.Fill(0, 0, W(), th, g_theme.tabBg);
  c.Line(0, th - 0.5f, W(), th - 0.5f, g_theme.border);
  if (tabRects_.size() != tabs.size()) LayoutTabs();
  float avail = W() - ActionsW();
  c.PushClip(0, 0, avail, th);
  auto* f = gfx::Fmt(gfx::Role::UI);
  static ComPtr<IDWriteTextFormat> italic;
  if (!italic) italic = gfx::MakeFormat(gfx::UiFont(), 13, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_ITALIC);
  for (int i = 0; i < (int)tabs.size(); i++) {
    Doc* d = tabs[i].get();
    float x = tabRects_[i].x - tabScroll_, w = tabRects_[i].w;
    if (x + w < 0 || x > avail) continue;
    bool act = i == active;
    c.Fill(x, 0, w, th, act ? g_theme.tabActiveBg : (i == hoverTab_ ? g_theme.hover : g_theme.tabBg));
    if (act) {
      c.Fill(x, th - 1, w, 1, g_theme.tabActiveBg);
      if (activeGroup) c.Fill(x, 0, w, 1.5f, g_theme.accent);
    }
    c.Fill(x + w - 1, 0, 1, th, g_theme.border);
    D2D1_COLOR_F ic;
    wchar_t glyph = DocIcon(d, ic);
    c.Icon(glyph, x + 18, th / 2, ic, gfx::Role::IconSmall);
    D2D1_COLOR_F tc = act ? g_theme.fg : g_theme.fgMuted;
    if (d->deleted) tc = Hex(0xF14C4C);
    float lock = preview::Locked(d) ? kLockW : 0;
    c.Text(d->title, x + 30, 0, w - 58 - lock, th, tc, i == previewTab ? italic.Get() : f);
    if (lock) c.Icon(ic::Lock, x + w - 37, th / 2, tc, gfx::Role::IconSmall);
    float cx = x + w - 18, cy = th / 2;
    bool showClose = act || i == hoverTab_;
    if (showClose && i == hoverTab_ && hoverClose_) c.FillRound(cx - 9, cy - 9, 18, 18, 3, g_theme.hover);
    if (d->dirty && !(i == hoverTab_ && hoverClose_)) c.Icon(ic::Dot, cx, cy, g_theme.fg, gfx::Role::IconSmall);
    else if (showClose) c.Icon(ic::Close, cx, cy, g_theme.fg, gfx::Role::IconSmall);
  }
  c.PopClip();
  // actions: split, preview (markdown), more
  Doc* cur = Current();
  float ax = W() - 26;
  auto action = [&](int id, wchar_t g) {
    if (hoverAction_ == id) c.FillRound(ax - 11, th / 2 - 11, 22, 22, 4, g_theme.hover);
    c.Icon(g, ax, th / 2, g_theme.fgMuted, gfx::Role::IconSmall);
    ax -= 26;
  };
  for (int id : Actions())
    if (id == 0) action(0, ic::Split);
    else if (id == 1) action(1, Previewable(cur) ? ic::OpenPreview : csvview::TitleAction(cur, nullptr));  // 以表格查看 / 显示源文本
    else action(2, preview::Locked(cur) ? ic::Lock : ic::Unlock);
  // content placeholder
  float cy = th + CrumbsH();  // (under the breadcrumbs)
  if (!cur) {
    c.Fill(0, cy, W(), H() - cy, g_theme.editorBg);
    auto* fm = gfx::Fmt(gfx::Role::UI);
    struct Hint {
      const wchar_t* k;
      const wchar_t* v;
    } hints[] = {{L"显示所有命令", L"Ctrl+Shift+P"}, {L"转到文件", L"Ctrl+P"},     {L"在文件中查找", L"Ctrl+Shift+F"},
                 {L"切换终端", L"Ctrl+`"},         {L"打开文件夹", L"Ctrl+K Ctrl+O"}, {L"源代码管理", L"Ctrl+Shift+G"}};
    float hy = cy + (H() - cy) / 2 - std::size(hints) * 14;
    if (H() - cy > 260) {
      c.Icon(ic::Code, W() / 2, hy - 70, Alpha(g_theme.fgMuted, 0.25f), gfx::Role::IconLarge);
      for (auto& h : hints) {
        c.Text(h.k, W() / 2 - 210, hy, 200, 28, g_theme.fgMuted, fm, DWRITE_TEXT_ALIGNMENT_TRAILING);
        c.Text(h.v, W() / 2 + 14, hy, 200, 28, g_theme.fgMuted, fm);
        hy += 28;
      }
    }
  } else if (cur->kind != DocKind::Hex && (cur->binary || cur->loading || (cur->kind == DocKind::Text && !cur->sdoc))) {
    c.Fill(0, cy, W(), H() - cy, g_theme.editorBg);
    wstring msg = netio::Opening(cur) ? L"正在打开 " + cur->path + L"…（网络位置）"
                  : cur->loading       ? L"正在加载 " + FormatSize(cur->size) + L"..."
                                       : L"此文件是二进制文件或使用了不受支持的文本编码，因此不在编辑器中显示。";
    c.Text(msg, 20, cy + 20, W() - 40, 30, g_theme.fgMuted, gfx::Fmt(gfx::Role::UI), DWRITE_TEXT_ALIGNMENT_CENTER);
  }
}

int EditorGroup::HitTab(float x, float y, bool* onClose) const {
  if (y < 0 || y >= TabsH() || x >= W() - ActionsW()) return -1;
  for (int i = 0; i < (int)tabRects_.size(); i++) {
    float tx = tabRects_[i].x - tabScroll_;
    if (x >= tx && x < tx + tabRects_[i].w) {
      if (onClose) *onClose = x >= tx + tabRects_[i].w - 28 && x < tx + tabRects_[i].w - 8;
      return i;
    }
  }
  return -1;
}

int EditorGroup::HitAction(float x, float y) const {
  if (y >= TabsH() || x < W() - ActionsW()) return -1;
  std::vector<int> ids = Actions();
  size_t idx = (size_t)(std::max(0.f, W() - 13 - x) / 26);
  return idx < ids.size() ? ids[idx] : -1;
}

void EditorGroup::MouseMove(float x, float y, unsigned) {
  if (dragTab_ >= 0 && Captured()) {
    if (std::abs(x - dragStartX_) > 6) dragMoved_ = true;
    if (dragMoved_) {
      int over = HitTab(x, 5, nullptr);
      if (over >= 0 && over != dragTab_) {
        std::swap(tabs[over], tabs[dragTab_]);
        if (active == dragTab_) active = over;
        else if (active == over) active = dragTab_;
        if (previewTab == dragTab_) previewTab = over;
        else if (previewTab == over) previewTab = dragTab_;
        dragTab_ = over;
        LayoutTabs();
        Invalidate();
      }
    }
    return;
  }
  bool oc = false;
  int t = HitTab(x, y, &oc);
  int a = HitAction(x, y);
  if (t != hoverTab_ || oc != hoverClose_ || a != hoverAction_) {
    if (t != hoverTab_) {
      HideTip();
      if (t >= 0) ShowTip(hwnd, tabs[t]->tip.empty() ? tabs[t]->DisplayPath() : tabs[t]->tip);
    }
    if (a != hoverAction_ && a >= 0) {
      wstring csvTip;
      csvview::TitleAction(Current(), &csvTip);
      ShowTip(hwnd, a == 2 ? preview::LockTip(Current()) : a == 0 ? L"向右拆分编辑器 (Ctrl+\\)" : !csvTip.empty() ? csvTip : L"打开侧边预览 (Ctrl+K V)");
    }
    hoverTab_ = t, hoverClose_ = oc, hoverAction_ = a;
    Invalidate();
  }
}

void EditorGroup::MouseLeave() {
  hoverTab_ = -1;
  hoverAction_ = -1;
  HideTip();
  Invalidate();
}

void EditorGroup::MouseDown(float x, float y, int b, unsigned, bool dbl) {
  HideTip();
  g_wb->SetActiveGroup(this);
  bool oc = false;
  int t = HitTab(x, y, &oc);
  if (t >= 0) {
    if (b == 2 || (b == 0 && oc)) {
      CloseTab(t);
      return;
    }
    if (b == 1) {
      ActivateTab(t);
      ShowTabMenu(t);
      return;
    }
    if (dbl && t == previewTab) PinPreview();
    ActivateTab(t);
    dragTab_ = t;
    dragStartX_ = x;
    dragMoved_ = false;
    Capture(true);
    return;
  }
  int a = HitAction(x, y);
  if (a == 0 && b == 0) {
    DocPtr d = CurrentPtr();
    EditorGroup* g = g_wb->SplitEditor(false);
    if (g && d && g != this) g->ShowDoc(d, true);
    return;
  }
  if (a == 2 && b == 0) return preview::SetLocked(this, Current(), !preview::Locked(Current()));
  if (a == 1 && b == 0) {
    if (!Previewable(Current()) && csvview::TitleAction(Current(), nullptr)) return csvview::RunTitleAction(this);
    g_wb->OpenPreview(CurrentPtr(), true);
    return;
  }
  if (y < TabsH() && dbl && b == 0) g_wb->NewFile();
  if (y >= TabsH()) FocusEditor();
}

void EditorGroup::MouseUp(float, float, int, unsigned) {
  if (dragTab_ >= 0) {
    dragTab_ = -1;
    Capture(false);
  }
}

void EditorGroup::Wheel(float n, bool, unsigned) {
  tabScroll_ -= n * 60;
  LayoutTabs();
  Invalidate();
}

void EditorGroup::FocusChanged(bool f) {
  if (f) g_wb->SetActiveGroup(this);
}

void EditorGroup::ShowTabMenu(int i) {
  if (i < 0 || i >= (int)tabs.size()) return;
  DocPtr d = tabs[i];
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING, 1, L"关闭\tCtrl+W");
  AppendMenuW(m, MF_STRING, 2, L"关闭其他");
  AppendMenuW(m, MF_STRING, 3, L"关闭右侧");
  AppendMenuW(m, MF_STRING, 4, L"全部关闭");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  UINT pathFlags = d->path.empty() ? MF_GRAYED : 0;
  AppendMenuW(m, MF_STRING | pathFlags, 5, L"复制路径");
  AppendMenuW(m, MF_STRING | pathFlags, 6, L"复制相对路径");
  AppendMenuW(m, MF_STRING | pathFlags, 7, L"在文件资源管理器中显示");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 8, L"向右拆分");
  if (Previewable(d.get())) AppendMenuW(m, MF_STRING, 9, L"打开预览");
  if (i == previewTab) AppendMenuW(m, MF_STRING, 10, L"固定");
  if (preview::IsSide(d.get())) AppendMenuW(m, MF_STRING, 13, preview::Locked(d.get()) ? L"恢复跟随编辑器" : L"锁定在此文件");
  if (!d->path.empty() && (d->kind == DocKind::Text || d->kind == DocKind::Huge || d->kind == DocKind::Image || d->kind == DocKind::Pdf || d->kind == DocKind::Hex)) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (lhist::Enabled() ? 0 : MF_GRAYED), 11, L"查看本地历史");
    if (d->kind != DocKind::Hex) AppendMenuW(m, MF_STRING, 12, L"以十六进制打开");
  }
  logview::AddTabMenu(m, d.get());  // 跟随文件末尾 / 筛选行... (ids 70, 71)
  csvview::AddTabMenu(m, d.get());  // 以表格查看 / 设置 CSV 分隔符... (ids 80..)
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  switch (cmd) {
    case 1: CloseTab(IndexOf(d.get())); break;
    case 2: CloseOthers(IndexOf(d.get())); break;
    case 3: CloseRight(IndexOf(d.get())); break;
    case 4: CloseAll(); break;
    case 5: SetClipboardText(hwnd, d->path); break;
    case 6: SetClipboardText(hwnd, g_wb->root.empty() ? d->path : PathRel(d->path, g_wb->root)); break;
    case 7: RevealInExplorer(d->path); break;
    case 8: {
      EditorGroup* g = g_wb->SplitEditor(false);
      if (g && g != this) g->ShowDoc(d, true);
      break;
    }
    case 9: g_wb->OpenPreview(d, false); break;
    case 10: PinPreview(); break;
    case 11: lhist::ShowTimeline(d->path); break;
    case 12: hexview::OpenAsHex(d->path); break;
    case 13: preview::SetLocked(this, d.get(), !preview::Locked(d.get())); break;
    default: logview::TabMenuPick(cmd, d);
      csvview::TabMenuPick(cmd, d);
      break;
  }
}

void EditorGroup::ShowEditorMenu() {
  Doc* d = Current();
  if (!d) return;
  bool hasSel = sci(SCI_GETSELECTIONEMPTY) == 0;
  bool ro = sci(SCI_GETREADONLY) != 0;
  HMENU m = CreatePopupMenu();
  bool code = d->kind == DocKind::Text && !d->plain;
  if (conflictScanDue_) ScanConflicts();
  if (ConflictIndexAtCaret() >= 0) {
    AppendMenuW(m, MF_STRING, 20, L"采用当前更改");
    AppendMenuW(m, MF_STRING, 21, L"采用传入更改");
    AppendMenuW(m, MF_STRING, 22, L"保留双方更改");
    AppendMenuW(m, MF_STRING, 23, L"比较更改");
    if (conflicts_.size() > 1) {
      AppendMenuW(m, MF_STRING, 26, L"下一个冲突");
      AppendMenuW(m, MF_STRING, 27, L"上一个冲突");
    }
    AppendMenuW(m, MF_STRING, 24, L"全部采用当前更改");
    AppendMenuW(m, MF_STRING, 25, L"全部采用传入更改");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  if (code) {
    AppendMenuW(m, MF_STRING, 10, L"转到定义\tF12");
    if (lang::service::Handles(d->lang, d->path)) {
      AppendMenuW(m, MF_STRING, 63, L"转到类型定义");
      AppendMenuW(m, MF_STRING, 64, L"转到实现\tCtrl+F12");
    }
    AppendMenuW(m, MF_STRING, 11, L"查找所有引用\tShift+F12");
    if (lang::service::Handles(d->lang, d->path)) {
      AppendMenuW(m, MF_STRING, 65, L"显示调用层次结构\tShift+Alt+H");
      AppendMenuW(m, MF_STRING, 66, L"显示类型层次结构");
    }
    AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 12, L"重命名符号\tF2");
    AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 13, L"更改所有匹配项\tCtrl+F2");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    // the project's formatter (format.h); the selection only where the formatter takes a range
    wstring why;
    bool selOk = !ro && formatter::SelectionSupported(d, &why);
    wstring selLabel = L"格式化选定内容" + (selOk || ro || why.empty() ? L"" : L" (" + why + L")") + L"\tCtrl+K Ctrl+F";
    AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 40, L"格式化文档\tShift+Alt+F");
    AppendMenuW(m, MF_STRING | (selOk ? 0 : MF_GRAYED), 41, selLabel.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 1, L"剪切\tCtrl+X");
  AppendMenuW(m, MF_STRING, 2, L"复制\tCtrl+C");
  AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 3, L"粘贴\tCtrl+V");
  if (d->kind == DocKind::Text && d->lang && wcscmp(d->lang->id, L"markdown") == 0)  // (htmlmd.h: copied web / Word content)
    AppendMenuW(m, MF_STRING | (ro || !htmlmd::ClipboardHasHtml() ? MF_GRAYED : 0), 60, L"粘贴为 Markdown\tCtrl+Alt+V");
  mdedit::AppendMenu(m, *this, 900);  // (Markdown: paste image, tables, emphasis)
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 4, L"全选\tCtrl+A");
  AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 5, L"切换行注释\tCtrl+/");
  AppendMenuW(m, MF_STRING, 6, L"选择所有匹配项\tCtrl+Shift+L");
  // 文本工具 (texttools.h): ids 100.. run textIds[id - 100]
  std::vector<wstring> textIds;
  if (d->kind == DocKind::Text)
    AppendMenuW(m, MF_POPUP, (UINT_PTR)texttools::BuildMenu(100, ro || d->readOnly, hasSel, textIds), L"转换");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 7, L"命令面板...\tCtrl+Shift+P");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 17, L"复制为 Markdown 代码块\tCtrl+Alt+M");
  AppendMenuW(m, MF_STRING, 18, L"与剪贴板比较\tCtrl+K C");
  if (!d->path.empty() && d->dirty) AppendMenuW(m, MF_STRING, 19, L"与已保存的内容比较\tCtrl+K D");
  AppendMenuW(m, MF_STRING, 85, L"打印...");
  if (!d->path.empty()) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 8, L"复制路径");
    AppendMenuW(m, MF_STRING, 9, L"在文件资源管理器中显示");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 14, L"复制引用 (@路径#行号)\tCtrl+Alt+C");
    AppendMenuW(m, MF_STRING, 15, L"把引用发送到终端\tCtrl+Alt+K");
    AppendMenuW(m, MF_STRING, 51, L"添加审阅批注...\tCtrl+Alt+N");
    if (bookmarks::Eligible(d)) AppendMenuW(m, MF_STRING, 50, L"切换书签\tCtrl+K Ctrl+K");
    // the change at the caret and the changed lines of the selection (against the index, like the markers)
    bool onChange = OnChange(), selChange = hasSel && d->gitBaseState == 2 && !ChangePicks(false).empty();
    if (hasSel && d->gitBaseState == 1) {  // being read again: by the markers, still there (the action waits)
      sptr_t l = sci(SCI_MARKERNEXT, sci(SCI_LINEFROMPOSITION, sci(SCI_GETSELECTIONSTART)), (1 << 20) | (1 << 21) | (1 << 22));
      selChange = l >= 0 && l <= sci(SCI_LINEFROMPOSITION, sci(SCI_GETSELECTIONEND));
    }
    if (hasSel && d->kind == DocKind::Text && git::RepoFor(d->path)->repo) AppendMenuW(m, MF_STRING, 86, L"查找引入此代码的提交");
    if (onChange || selChange) {
      AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
      if (onChange) AppendMenuW(m, MF_STRING, 28, L"暂存此处更改");
      if (selChange) AppendMenuW(m, MF_STRING, 29, L"暂存选中的行\tCtrl+K Ctrl+Alt+S");
      if (onChange) AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 16, L"还原此处更改");
      if (selChange) AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 30, L"还原选中的行");
    }
  }
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd >= 100 && cmd < 100 + (int)textIds.size()) {
    cmds::Run(textIds[cmd - 100]);
    return;
  }
  if (cmd > 0 && mdedit::MenuCommand(*this, (UINT)cmd, 900)) return;
  // an editing item as its command (a keyboard macro being recorded records it), else directly
  auto run = [this](const wchar_t* id, auto direct) {
    if (g_wb->ActiveGroup() != this || !cmds::Run(id)) direct();
  };
  switch (cmd) {
    case 1: sci(SCI_CUTALLOWLINE); break;
    case 10: cmds::Run(L"editor.goToDefinition"); break;
    case 63: cmds::Run(L"editor.goToTypeDefinition"); break;
    case 64: cmds::Run(L"editor.goToImplementation"); break;
    case 11: cmds::Run(L"editor.findReferences"); break;
    case 65: cmds::Run(L"editor.showCallHierarchy"); break;
    case 66: cmds::Run(L"editor.showTypeHierarchy"); break;
    case 12: RenameSymbol(); break;
    case 13: run(L"editor.selectAllOccurrences", [this] { SelectAllOccurrences(); }); break;
    case 40: cmds::Run(L"editor.formatDocument"); break;
    case 41: cmds::Run(L"editor.formatSelection"); break;
    case 2: sci(SCI_COPYALLOWLINE); break;
    case 3:
      if (!mdedit::PasteImageIfAny(*this)) sci(SCI_PASTE);
      break;
    case 60: run(L"editor.pasteMarkdown", [this] { PasteMarkdown(); }); break;
    case 4: sci(SCI_SELECTALL); break;
    case 5: run(L"editor.toggleComment", [this] { ToggleComment(); }); break;
    case 6: run(L"editor.selectAllOccurrences", [this] { SelectAllOccurrences(); }); break;
    case 7: cmds::Run(L"workbench.showCommands"); break;
    case 17: cmds::Run(L"editor.copyAsMarkdown"); break;
    case 18: cmds::Run(L"compare.withClipboard"); break;
    case 86: cmds::Run(L"git.searchSelection"); break;
    case 19: cmds::Run(L"compare.withSaved"); break;
    case 85: cmds::Run(L"file.print"); break;
    case 8: SetClipboardText(hwnd, d->path); break;
    case 9: RevealInExplorer(d->path); break;
    case 14: cmds::Run(L"editor.copyReference"); break;
    case 15: cmds::Run(L"terminal.sendReference"); break;
    case 50: cmds::Run(L"bookmarks.toggle"); break;
    case 51: cmds::Run(L"notes.add"); break;
    case 16: RevertChange(); break;
    // (the menu ran a message loop: these recompute the changes from the current text and index version)
    case 28: StageChangeLines(true); break;
    case 29: StageChangeLines(false); break;
    case 30: RevertChangeLines(); break;
    // (the menu ran a message loop: these re-scan the document instead of using the blocks seen above)
    case 20: ConflictAccept(0, false); break;
    case 21: ConflictAccept(1, false); break;
    case 22: ConflictAccept(2, false); break;
    case 23: ConflictCompare(); break;
    case 24: ConflictAccept(0, true); break;
    case 25: ConflictAccept(1, true); break;
    case 26: ConflictNav(1); break;
    case 27: ConflictNav(-1); break;
  }
}

// ---------------------------------------------------------------- notifications
LRESULT EditorGroup::Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) {
  if (msg == WM_NOTIFY) {
    auto* hdr = (NMHDR*)lp;
    if (hdr->hwndFrom == sci.hwnd) {
      OnNotify((void*)lp);
      handled = true;
    }
    return 0;
  }
  if (msg == WM_COMMAND && (HWND)lp == sci.hwnd) {
    if (HIWORD(wp) == SCEN_SETFOCUS) g_wb->SetActiveGroup(this);
    handled = true;
    return 0;
  }
  if (msg == WM_CONTEXTMENU && (HWND)wp == sci.hwnd) {
    ShowEditorMenu();
    handled = true;
    return 0;
  }
  // moved to a monitor with another scale: the margins, gutter icons, caret and line spacing are in pixels;
  // they are redone once Scintilla (a child, told after this window) has its new DPI and fonts
  if (msg == WM_DPICHANGED_AFTERPARENT) SetTimer(hwnd, TIMER_DPI, 1, nullptr);  // (not handled: Pane goes on)
  return 0;
}

void EditorGroup::OnNotify(void* p) {
  auto* n = (SCNotification*)p;
  Doc* d = attached_;
  logview::EditorNotify(this, n);  // log colors of the visible lines; a filter view's double click
  csvview::EditorNotify(this, n);  // CSV column colours (SCN_STYLENEEDED)
  macro::EditorNotify(this, n);    // keyboard macros: what is recorded
  switch (n->nmhdr.code) {
    case SCN_MODIFYATTEMPTRO:
      if (attached_ && attached_->readOnly && attached_->kind == DocKind::Text && lang::service::IsLibraryCopy(attached_->path))
        g_wb->Notify(L"这是库的声明文件，仅供查看，不能修改。");
      break;
    case SCN_SAVEPOINTLEFT:
    case SCN_SAVEPOINTREACHED:
      if (d) {
        d->dirty = n->nmhdr.code == SCN_SAVEPOINTLEFT;
        if (!d->dirty) lang::service::Sync(g_wb->LangDocs());
        if (d->dirty) {
          int i = IndexOf(d);
          if (i == previewTab) previewTab = -1;
        }
        g_wb->DocChanged(d);
      }
      break;
    case SCN_UPDATEUI:
      if (peekLine_ >= 0 && (n->updated & SC_UPDATE_SELECTION) &&
          sci(SCI_LINEFROMPOSITION, sci(SCI_GETCURRENTPOS)) != peekLine_)
        ClearChangePeek();
      if (n->updated & (SC_UPDATE_SELECTION | SC_UPDATE_CONTENT)) {
        g_wb->UpdateStatus();
        UpdateBraces();
        SetTimer(hwnd, TIMER_OCCUR, 200, nullptr);
        if (n->updated & SC_UPDATE_SELECTION) crumbs->CaretMoved();
        SigUpdate();
      }
      if (n->updated & (SC_UPDATE_V_SCROLL | SC_UPDATE_H_SCROLL)) SigMoved();
      if (n->updated & SC_UPDATE_V_SCROLL) {
        if (find->IsOpen()) HighlightFindVisible();
        SetTimer(hwnd, TIMER_OCCUR, 120, nullptr);
        SetTimer(hwnd, TIMER_SEMANTIC, 60, nullptr);
        if (d && d->lang && wcscmp(d->lang->id, L"markdown") == 0) {
          int line = (int)sci(SCI_DOCLINEFROMVISIBLE, sci(SCI_GETFIRSTVISIBLELINE));
          for (int g = 0; g < g_wb->GroupCount(); g++) g_wb->Group(g)->SyncPreview(d, line);
        }
      }
      break;
    case SCN_MODIFIED:
      if (n->modificationType & (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT)) {
        if (n->linesAdded) UpdateMargin();
        if (d) {
          d->version++;
          crumbs->TextChanged();
          autosave::Edited(d);
          if (g_wb->refs) g_wb->refs->EditorChanged();
          SetTimer(hwnd, TIMER_SEMANTIC, 400, nullptr);
          if (d->gitBaseState == 2) SetTimer(hwnd, TIMER_GITDIFF, 300, nullptr);
          if (d->blame) blame::Edited(d);
          // merge conflicts: re-detect shortly (the scan bails out at once when no line starts with <<<<<<<)
          conflictScanDue_ = true;
          SetTimer(hwnd, TIMER_CONFLICT, sci(SCI_GETLENGTH) > (4 << 20) ? 700 : 150, nullptr);
          if (Previewable(d))
            for (int g = 0; g < g_wb->GroupCount(); g++) g_wb->Group(g)->RefreshPreviews(d);
          if (find->IsOpen()) SetTimer(hwnd, TIMER_FINDCOUNT, 300, nullptr);
        }
      }
      break;
    case SCN_CHARADDED:
      if (macro::Quiet quiet; true) OnCharAdded(n->ch);  // (auto-indent, closing brackets: not recorded)
      if ((n->ch == '.' || n->ch == '>' || n->ch == ':') && d && MemberAccessBefore(sci(SCI_GETCURRENTPOS)) &&
          lang::service::Handles(d->lang, d->path) && sci(SCI_GETSELECTIONS) == 1 && !macro::Playing()) {
        if (sci(SCI_AUTOCACTIVE)) sci(SCI_AUTOCCANCEL);  // (the words offered for what stands before the dot)
        TriggerSuggest(false);
      } else if (n->ch < 128 && (isalnum(n->ch) || n->ch == '_' || n->ch == '$') && !sci(SCI_AUTOCACTIVE) &&
                 sci(SCI_GETSELECTIONS) == 1 && !macro::Playing())
        TriggerSuggest(false);
      if (n->ch == '(' || (n->ch == ',' && !SigOpen())) SigTrigger(false);
      break;
    case SCN_AUTOCCANCELLED:
    case SCN_AUTOCCOMPLETED: SigMoved(); break;
    case SCN_FOCUSIN: g_wb->SetActiveGroup(this); break;
    case SCN_FOCUSOUT:
      if (d) autosave::FocusLost(d);
      SigClose();
      break;
    case SCN_ZOOM: UpdateMargin(true); break;
    case SCN_DWELLSTART:
      if (GetForegroundWindow() != g_mainHwnd || SigOpen()) break;
      if (NoteDwell(n->x, n->y)) break;
      if (DiagDwell(n->x, n->y)) break;  // a problem's squiggle or gutter icon: its messages
      dwellPos_ = n->position;
      if (n->position >= 0) ShowDefinitionTip(n->position);
      break;
    case SCN_DWELLEND:
      dwellPos_ = -1;
      sci(SCI_CALLTIPCANCEL);
      break;
    case SCN_MARGINCLICK:
      if (n->margin == kMarginDiag && notes::EditAt(attached_, (int)sci(SCI_LINEFROMPOSITION, n->position))) break;
      if (n->margin == kMarginDiag) DiagGutterClick(sci(SCI_LINEFROMPOSITION, n->position));
      break;
  }
}

void EditorGroup::Timer(UINT_PTR id) {
  KillTimer(hwnd, id);
  if (id == TIMER_OCCUR) HighlightOccurrences();
  else if (id == TIMER_MDREFRESH) {
    Doc* cur = Current();
    if (cur && cur->svgPreview) img->Reload();
    else md->Refresh();
  }
  else if (id == TIMER_SEMANTIC) UpdateSemantic();
  else if (id == TIMER_GITDIFF) UpdateChangeMarkers();
  else if (id == TIMER_CONFLICT) ScanConflicts();
  else if (id == TIMER_GITWAIT) {
    if (gitWait_.act != GitAct::None) {
      gitWait_.told = true;
      g_wb->Notify(L"正在读取此文件的 Git 版本，读取完成后继续…");
    }
  }
  else if (id == TIMER_BLAMETIP) {
    // (only while the mouse still rests on that entry: the tip is placed at the cursor)
    POINT pt;
    GetCursorPos(&pt);
    bool over = WindowFromPoint(pt) == sci.hwnd && GetForegroundWindow() == g_mainHwnd;
    ScreenToClient(sci.hwnd, &pt);
    if (over && blameHover_ >= 0 && !blameTip_ &&
        blame::EntryAt(attached_, blame::LineAtPoint(sci, attached_, pt.x, pt.y)) == blameHover_) {
      wstring tip = blame::Tooltip(attached_, blameHover_);
      if (!tip.empty()) {
        ShowTip(sci.hwnd, tip);
        blameTip_ = true;
      }
    }
  }
  else if (id == TIMER_FINDCOUNT) {
    UpdateFindCount();
    HighlightFindVisible();
  }
  else if (id == TIMER_DPI) ApplyTheme();
}

void EditorGroup::RefreshPreviews(Doc* src) {
  Doc* cur = Current();
  if (cur && cur->kind == DocKind::Preview && !cur->csvTable && cur->source.lock().get() == src) SetTimer(hwnd, TIMER_MDREFRESH, 250, nullptr);
}

void EditorGroup::SyncPreview(Doc* src, int line) {
  Doc* cur = Current();
  if (cur && cur->kind == DocKind::Preview && !cur->csvTable && cur->source.lock().get() == src) {
    cur->previewEditorTop = line;
    md->ScrollToSourceLine(line);
  }
}

void EditorGroup::UpdateMargin(bool force) {
  sptr_t lines = sci(SCI_GETLINECOUNT);
  int digits = std::max(3, (int)std::to_string(lines).size());
  if (!force && digits == marginDigits_) return;
  marginDigits_ = digits;
  string sample = "_" + string(digits, '9');
  int w = (int)sci.S(SCI_TEXTWIDTH, STYLE_LINENUMBER, sample.c_str());
  sci(SCI_SETMARGINWIDTHN, kMarginNumber, attached_ && attached_->noLineNumbers ? 0 : w + Px(10));
  sci(SCI_SETMARGINWIDTHN, kMarginFold, Px(16));
  sci(SCI_SETMARGINWIDTHN, kMarginChange, Px(6));  // (set here, not once at creation, so they follow the monitor's DPI)
  sci(SCI_SETMARGINLEFT, 0, Px(4));
  // (pixels at Scintilla's own DPI, like its fonts: the line spacing keeps its proportion at every scale)
  int sdpi = (int)GetDpiForWindow(sci.hwnd);
  sci(SCI_SETEXTRAASCENT, MulDiv(1, sdpi ? sdpi : 96, 96));
  sci(SCI_SETEXTRADESCENT, MulDiv(2, sdpi ? sdpi : 96, 96));
  UpdateBlameMargin();
  UpdateDiagMargin();
}

void EditorGroup::UpdateBlameMargin() {
  int w = blame::MarginWidth(sci, attached_);
  if (w != (int)sci(SCI_GETMARGINWIDTHN, blame::kMargin)) {
    sci(SCI_SETMARGINWIDTHN, blame::kMargin, w);
    UpdateConflictActions();  // (the text moved)
  }
  BlameHideTip();  // the entries changed (or moved)
}

void EditorGroup::BlameHover(int x, int y, bool buttons) {
  int e = buttons ? -1 : blame::EntryAt(attached_, blame::LineAtPoint(sci, attached_, x, y));
  if (e == blameHover_) return;
  BlameHideTip();
  blameHover_ = e;
  if (e >= 0) SetTimer(hwnd, TIMER_BLAMETIP, 450, nullptr);
}

void EditorGroup::BlameHideTip() {
  KillTimer(hwnd, TIMER_BLAMETIP);
  if (blameTip_) HideTip();
  blameTip_ = false;
  blameHover_ = -1;
}

void EditorGroup::UpdateBraces() {
  Doc* d = attached_;
  if (!d || d->plain) return;
  sptr_t pos = sci(SCI_GETCURRENTPOS);
  auto isBrace = [](int c) { return c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}'; };
  sptr_t at = -1;
  if (pos > 0 && isBrace((int)sci(SCI_GETCHARAT, pos - 1))) at = pos - 1;
  else if (isBrace((int)sci(SCI_GETCHARAT, pos))) at = pos;
  if (at < 0) {
    sci(SCI_BRACEHIGHLIGHT, INVALID_POSITION, INVALID_POSITION);
    return;
  }
  sptr_t m = sci(SCI_BRACEMATCH, at, 0);
  if (m < 0) sci(SCI_BRACEBADLIGHT, at);
  else sci(SCI_BRACEHIGHLIGHT, at, m);
}

void EditorGroup::HighlightOccurrences() {
  sci(SCI_SETINDICATORCURRENT, 9);
  sptr_t len = sci(SCI_GETLENGTH);
  sci(SCI_INDICATORCLEARRANGE, 0, len);
  Doc* d = attached_;
  if (!d || sci(SCI_GETSELECTIONS) > 1) return;
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  string word;
  bool wholeWord = true;
  if (a == b) {
    sptr_t ws = sci(SCI_WORDSTARTPOSITION, a, 1), we = sci(SCI_WORDENDPOSITION, a, 1);
    if (we <= ws) return;
    word = sci.Text(ws, we);
  } else {
    if (sci(SCI_LINEFROMPOSITION, a) != sci(SCI_LINEFROMPOSITION, b) || b - a > 200) return;
    word = sci.Text(a, b);
    wholeWord = false;
    if (Trim(Widen(word)).empty()) return;
  }
  if (word.empty() || (unsigned char)word[0] <= ' ') return;
  // only the visible lines (cheap for any document size)
  sptr_t firstVis = sci(SCI_DOCLINEFROMVISIBLE, sci(SCI_GETFIRSTVISIBLELINE));
  sptr_t lastVis = firstVis + sci(SCI_LINESONSCREEN) + 2;
  sptr_t from = sci(SCI_POSITIONFROMLINE, firstVis);
  sptr_t to = sci(SCI_GETLINEENDPOSITION, std::min(lastVis, sci(SCI_GETLINECOUNT) - 1));
  sci(SCI_SETSEARCHFLAGS, SCFIND_MATCHCASE | (wholeWord ? SCFIND_WHOLEWORD : 0));
  int count = 0;
  while (from < to && count < 2000) {
    sci(SCI_SETTARGETRANGE, from, to);
    sptr_t p = sci(SCI_SEARCHINTARGET, word.size(), (sptr_t)word.c_str());
    if (p < 0) break;
    sptr_t e = sci(SCI_GETTARGETEND);
    if (!(p == a && e == b) || a == b) sci(SCI_INDICATORFILLRANGE, p, e - p);
    from = std::max(e, p + 1);
    count++;
  }
  if (count <= 1) sci(SCI_INDICATORCLEARRANGE, 0, len);
}

void EditorGroup::OnCharAdded(int ch) {
  Doc* d = attached_;
  if (!d || sci(SCI_GETSELECTIONS) > 1) return;
  sptr_t pos = sci(SCI_GETCURRENTPOS);
  if (ch == '\n' || ch == '\r') {
    if (ch == '\r' && sci(SCI_GETEOLMODE) == SC_EOL_CRLF) return;  // wait for the \n
    sptr_t line = sci(SCI_LINEFROMPOSITION, pos);
    if (line == 0) return;
    sptr_t indent = sci(SCI_GETLINEINDENTATION, line - 1);
    string prev = sci.LineText(line - 1);
    while (!prev.empty() && (prev.back() == ' ' || prev.back() == '\t')) prev.pop_back();
    char last = prev.empty() ? 0 : prev.back();
    bool py = d->lang && (wcscmp(d->lang->id, L"python") == 0 || wcscmp(d->lang->id, L"yaml") == 0);
    bool opens = last == '{' || last == '[' || last == '(' || (py && last == ':');
    sptr_t width = sci(SCI_GETINDENT);
    string rest = sci.LineText(line);
    bool closesNext = !rest.empty() && (rest[0] == '}' || rest[0] == ']' || rest[0] == ')');
    if (opens) {
      sci(SCI_SETLINEINDENTATION, line, indent + width);
      sptr_t p = sci(SCI_GETLINEINDENTPOSITION, line);
      if (closesNext) {
        // put the closing bracket on its own line
        const char* eol = sci(SCI_GETEOLMODE) == SC_EOL_CRLF ? "\r\n" : sci(SCI_GETEOLMODE) == SC_EOL_CR ? "\r" : "\n";
        sci.S(SCI_INSERTTEXT, p, eol);
        sci(SCI_SETLINEINDENTATION, line + 1, indent);
      }
      sci(SCI_GOTOPOS, sci(SCI_GETLINEINDENTPOSITION, line));
      (void)p;
    } else if (indent > 0) {
      sci(SCI_SETLINEINDENTATION, line, indent);
      sci(SCI_GOTOPOS, sci(SCI_GETLINEINDENTPOSITION, line));
    }
    return;
  }
  static uint64_t closingReadAt = 0;  // (a playing macro types fast: glance.ini read at most every 2 s then)
  static bool closing = true;
  if (uint64_t now = NowMs(); !macro::Playing() || now - closingReadAt > 2000)
    closing = settings::GetBool(L"editor", L"autoClosingBrackets", true), closingReadAt = now;
  if (d->plain || !closing) return;
  auto nextCh = [&]() { return (int)sci(SCI_GETCHARAT, pos); };
  int nc = nextCh();
  bool nextOk = nc == 0 || nc == ' ' || nc == '\t' || nc == '\r' || nc == '\n' || nc == ')' || nc == ']' || nc == '}' ||
                nc == ';' || nc == ',';
  const char* close = nullptr;
  if (ch == '(') close = ")";
  else if (ch == '[') close = "]";
  else if (ch == '{') close = "}";
  else if (ch == '"' || ch == '\'' || ch == '`') {
    // skip over an existing closing quote
    if (nc == ch) {
      sci(SCI_DELETERANGE, pos, 1);
      return;
    }
    int pc = pos >= 2 ? (int)sci(SCI_GETCHARAT, pos - 2) : 0;
    if (isalnum(pc) || pc == ch) return;
    static char q[2];
    q[0] = (char)ch;
    close = q;
  } else if (ch == ')' || ch == ']' || ch == '}') {
    if (nc == ch) sci(SCI_DELETERANGE, pos, 1);
    return;
  }
  if (close && nextOk) {
    sci.S(SCI_INSERTTEXT, pos, close);
  }
}

// ---------------------------------------------------------------- find / replace
int EditorGroup::SearchFlags() const {
  FindOpts o = find->Opts();
  return (o.matchCase ? SCFIND_MATCHCASE : 0) | (o.word ? SCFIND_WHOLEWORD : 0) |
         (o.regex ? SCFIND_REGEXP | SCFIND_CXX11REGEX : 0);
}

wstring EditorGroup::WordOrSelection() const {
  Doc* d = Current();
  if (!d) return {};
  if (MdActive()) return md->FindSeed();  // (the preview: its selection)
  if (PdfActive()) return pdf->FindSeed();
  if (d->kind == DocKind::Huge) return huge->HasSelection() ? huge->SelectedText() : L"";
  if (DiffActive()) {  // the selection, if it is within one line
    wstring s = diff->SelectedText();
    return s.find_first_of(L"\r\n") == wstring::npos ? s : L"";
  }
  if (attached_ != d) return {};
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  if (a != b) {
    if (sci(SCI_LINEFROMPOSITION, a) != sci(SCI_LINEFROMPOSITION, b)) return {};
    return Widen(sci.Text(a, b));
  }
  sptr_t ws = sci(SCI_WORDSTARTPOSITION, a, 1), we = sci(SCI_WORDENDPOSITION, a, 1);
  return we > ws ? Widen(sci.Text(ws, we)) : L"";
}

void EditorGroup::Find(bool replace) {
  Doc* d = Current();
  if (csvview::Find(this)) return;  // (a table: its filter box)
  if (MdActive()) return md->onOpenFind(md->FindSeed());  // (the Markdown preview: find only)
  if (PdfActive()) return pdf->onOpenFind(pdf->FindSeed());
  if (DiffActive()) {  // find only, seeded with the selection
    find->SetCanReplace(false);
    find->Open(false, WordOrSelection());
    LayoutContent();
    return;
  }
  find->SetCanReplace(true);
  if (!d || !(d->kind == DocKind::Huge || attached_ == d)) return;
  if (replace && (d->readOnly || d->kind == DocKind::Huge && !d->huge->CanEdit())) replace = false;
  wstring seed = WordOrSelection();
  find->Open(replace, seed);
  LayoutContent();
}

void EditorGroup::FindNext(int dir) {
  if (!find->IsOpen() || find->Opts().text.empty()) {
    wstring seed = WordOrSelection();
    if (seed.empty()) return Find(false);
    find->SetCanReplace(!DiffActive() && !MdActive() && !PdfActive());
    find->Open(false, seed);
    LayoutContent();
    FocusEditor();
  }
  OnFind(dir);
}

void EditorGroup::OnFind(int dir) {
  Doc* d = Current();
  if (!d) return;
  FindOpts o = find->Opts();
  if (DiffActive()) return diff->Find(o, dir);  // (reports its count through diff->onFindCount)
  if (MdActive()) return md->Find(o, dir);      // (reports its count through md->onFindCount)
  if (PdfActive()) return pdf->Find(o, dir);
  if (d->kind == DocKind::Huge) {
    huge->SetHighlight(o);
    if (o.text.empty()) {
      find->SetCount(0, 0);
      return;
    }
    huge->Find(o, dir == 0 ? 0 : dir, [this](bool found) { find->SetCount(found ? 1 : 0, found ? 1 : 0, found); });
    return;
  }
  if (attached_ != d) return;
  if (o.text.empty()) {
    sci(SCI_SETINDICATORCURRENT, 8);
    sci(SCI_INDICATORCLEARRANGE, 0, sci(SCI_GETLENGTH));
    find->SetCount(0, 0);
    return;
  }
  macro::FindScope rec(this, dir);  // (keyboard macros)
  string needle = Narrow(o.text);
  sci(SCI_SETSEARCHFLAGS, SearchFlags());
  sptr_t len = sci(SCI_GETLENGTH);
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  sptr_t found = -1, fe = -1;
  auto search = [&](sptr_t from, sptr_t to) {
    sci(SCI_SETTARGETRANGE, from, to);
    sptr_t p = sci(SCI_SEARCHINTARGET, needle.size(), (sptr_t)needle.c_str());
    if (p >= 0) {
      found = p;
      fe = sci(SCI_GETTARGETEND);
    }
    return p >= 0;
  };
  if (dir >= 0) {
    sptr_t start = dir == 0 ? a : b;
    if (!search(start, len)) search(0, std::min(start + (sptr_t)needle.size(), len));
  } else {
    if (!search(a, 0)) search(len, a);
  }
  if (found >= 0) {
    sptr_t line = sci(SCI_LINEFROMPOSITION, found);
    sci(SCI_ENSUREVISIBLE, line);
    sci(SCI_SETSEL, found, fe);
    sci(SCI_SCROLLRANGE, fe, found);
  }
  UpdateFindCount();
  HighlightFindVisible();
}

void EditorGroup::UpdateFindCount() {
  Doc* d = attached_;
  if (!d) return;
  FindOpts o = find->Opts();
  if (o.text.empty()) return find->SetCount(0, 0);
  string needle = Narrow(o.text);
  sci(SCI_SETSEARCHFLAGS, SearchFlags());
  sptr_t len = sci(SCI_GETLENGTH), pos = 0;
  sptr_t selA = sci(SCI_GETSELECTIONSTART);
  int total = 0, cur = 0;
  bool capped = false;
  uint64_t t0 = NowMs();
  while (pos <= len) {
    sci(SCI_SETTARGETRANGE, pos, len);
    sptr_t p = sci(SCI_SEARCHINTARGET, needle.size(), (sptr_t)needle.c_str());
    if (p < 0) break;
    sptr_t e = sci(SCI_GETTARGETEND);
    total++;
    if (p <= selA) cur = total;
    pos = std::max(e, p + 1);
    if (total >= 20000 || ((total & 255) == 0 && NowMs() - t0 > 250)) {
      capped = true;
      break;
    }
  }
  find->SetCount(total ? std::max(cur, 1) : 0, total, capped);
}

void EditorGroup::HighlightFindVisible() {
  sci(SCI_SETINDICATORCURRENT, 8);
  sptr_t len = sci(SCI_GETLENGTH);
  sci(SCI_INDICATORCLEARRANGE, 0, len);
  FindOpts o = find->Opts();
  if (!find->IsOpen() || o.text.empty()) return;
  string needle = Narrow(o.text);
  sci(SCI_SETSEARCHFLAGS, SearchFlags());
  sptr_t firstVis = sci(SCI_DOCLINEFROMVISIBLE, sci(SCI_GETFIRSTVISIBLELINE));
  sptr_t lastVis = firstVis + sci(SCI_LINESONSCREEN) + 2;
  sptr_t from = sci(SCI_POSITIONFROMLINE, firstVis);
  sptr_t to = sci(SCI_GETLINEENDPOSITION, std::min(lastVis, sci(SCI_GETLINECOUNT) - 1));
  int guard = 0;
  while (from < to && guard++ < 5000) {
    sci(SCI_SETTARGETRANGE, from, to);
    sptr_t p = sci(SCI_SEARCHINTARGET, needle.size(), (sptr_t)needle.c_str());
    if (p < 0) break;
    sptr_t e = sci(SCI_GETTARGETEND);
    if (e > p) sci(SCI_INDICATORFILLRANGE, p, e - p);
    from = std::max(e, p + 1);
  }
}

void EditorGroup::OnReplace(bool all) {
  Doc* d = Current();
  if (!d || attached_ != d || d->readOnly) return;
  FindOpts o = find->Opts();
  if (o.text.empty()) return;
  macro::FindScope rec(this, all ? 3 : 2);  // (keyboard macros)
  string needle = Narrow(o.text), repl = Narrow(find->ReplaceText());
  int flags = SearchFlags();
  unsigned replMsg = o.regex ? SCI_REPLACETARGETRE : SCI_REPLACETARGET;
  sci(SCI_SETSEARCHFLAGS, flags);
  if (all) {
    sci(SCI_BEGINUNDOACTION);
    sptr_t pos = 0;
    int count = 0;
    for (;;) {
      sptr_t len = sci(SCI_GETLENGTH);
      if (pos > len) break;
      sci(SCI_SETTARGETRANGE, pos, len);
      sptr_t p = sci(SCI_SEARCHINTARGET, needle.size(), (sptr_t)needle.c_str());
      if (p < 0) break;
      sptr_t e = sci(SCI_GETTARGETEND);
      sptr_t rl = sci(replMsg, repl.size(), (sptr_t)repl.c_str());
      pos = p + rl;
      if (e == p) pos++;
      count++;
    }
    sci(SCI_ENDUNDOACTION);
    g_wb->Notify(Format(L"已替换 %d 处", count));
    UpdateFindCount();
    HighlightFindVisible();
    return;
  }
  // replace the current selection if it is a match, then find next
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  sci(SCI_SETTARGETRANGE, a, b);
  sptr_t p = sci(SCI_SEARCHINTARGET, needle.size(), (sptr_t)needle.c_str());
  if (p == a && sci(SCI_GETTARGETEND) == b && b > a) {
    sptr_t rl = sci(replMsg, repl.size(), (sptr_t)repl.c_str());
    sci(SCI_SETSEL, a + rl, a + rl);
  }
  OnFind(1);
}

// ---------------------------------------------------------------- code intelligence
const sym::DocSymbols* EditorGroup::EnsureSyms(Doc* d) {
  if (!d || d->kind != DocKind::Text || !d->sdoc || d->plain || !sym::Supported(d->lang)) return nullptr;
  if (attached_ != d) return d->syms.get();
  sptr_t len = sci(SCI_GETLENGTH);
  if (len > kSymsLimit) return nullptr;
  if (d->syms && d->symsVersion == d->version && d->symsLen == len && d->symsLang == d->lang) return d->syms.get();
  const char* p = (const char*)sci(SCI_GETCHARACTERPOINTER);
  auto ds = std::make_shared<sym::DocSymbols>();
  ds->Build(d->lang, std::string_view(p, (size_t)len));
  d->syms = std::move(ds);
  d->symsVersion = d->version;
  d->symsLen = len;
  d->symsLang = d->lang;
  return d->syms.get();
}

const sym::DocSymbols* EditorGroup::Symbols() { return EnsureSyms(Current()); }

void EditorGroup::RefreshSemantic() {
  if (hwnd) SetTimer(hwnd, TIMER_SEMANTIC, 30, nullptr);
}

void EditorGroup::UpdateSemantic() {
  Doc* d = attached_;
  if (!d || d != Current()) return;
  const sym::DocSymbols* ds = EnsureSyms(d);
  if (!ds) return;
  sptr_t lines = sci(SCI_GETLINECOUNT);
  sptr_t firstVis = sci(SCI_DOCLINEFROMVISIBLE, sci(SCI_GETFIRSTVISIBLELINE));
  sptr_t l0 = std::max<sptr_t>(0, firstVis - 30);
  sptr_t l1 = std::min<sptr_t>(lines - 1, firstVis + sci(SCI_LINESONSCREEN) + 30);
  sptr_t from = sci(SCI_POSITIONFROMLINE, l0), to = sci(SCI_GETLINEENDPOSITION, l1);
  if (to <= from) return;
  sci(SCI_COLOURISE, from, to);
  string styled((size_t)(to - from) * 2 + 2, 0);
  Sci_TextRangeFull tr{{from, to}, styled.data()};
  sci(SCI_GETSTYLEDTEXTFULL, 0, (sptr_t)&tr);
  size_t n = (size_t)(to - from);
  string text(n, 0);
  std::vector<unsigned char> styles(n);
  for (size_t i = 0; i < n; i++) {
    text[i] = styled[i * 2];
    styles[i] = (unsigned char)styled[i * 2 + 1];
  }
  std::vector<sym::SemSpan> spans;
  sym::Semantic(d->lang, text, styles.data(), identStyles_, (int)from, 0, *ds, spans);
  const sptr_t lastSeen = std::min<sptr_t>(lines - 1, l1 - 30);
  ApplySemantic(from, text, styles, spans, sci(SCI_POSITIONFROMLINE, std::min(firstVis, lines - 1)), sci(SCI_GETLINEENDPOSITION, std::max(firstVis, lastSeen)));
}

bool EditorGroup::WordAt(sptr_t pos, sptr_t& ws, sptr_t& we, bool& member) const {
  ws = sci(SCI_WORDSTARTPOSITION, pos, 1);
  we = sci(SCI_WORDENDPOSITION, pos, 1);
  if (we <= ws || we - ws > 200) return false;
  int c = (int)sci(SCI_GETCHARAT, ws) & 0xFF;
  if (c >= '0' && c <= '9') return false;
  sptr_t p = ws;
  while (p > 0) {
    int b = (int)sci(SCI_GETCHARAT, p - 1);
    if (b != ' ' && b != '\t') break;
    p--;
  }
  int b1 = p > 0 ? (int)sci(SCI_GETCHARAT, p - 1) : 0, b2 = p > 1 ? (int)sci(SCI_GETCHARAT, p - 2) : 0;
  member = (b1 == '.' && b2 != '.') || (b1 == '>' && b2 == '-');
  return true;
}

std::vector<sym::Location> EditorGroup::DefinitionsAt(sptr_t pos, sptr_t* pws, sptr_t* pwe) {
  Doc* d = attached_;
  const sym::DocSymbols* ds = EnsureSyms(d);
  if (!ds) return {};
  sptr_t ws, we;
  bool member;
  if (!WordAt(pos, ws, we, member)) return {};
  if (pws) *pws = ws;
  if (pwe) *pwe = we;
  return sym::FindDefinitions(d->lang, d->path, *ds, sci.Text(ws, we), (int)ws, member);
}

bool EditorGroup::GoToDefinition() {
  if (DiffActive()) return diff->GoTo((int)lang::service::Jump::Definition);
  if (!attached_ || attached_ != Current()) return false;
  return GoToDefinitionAt(sci(SCI_GETCURRENTPOS));
}

wstring EditorGroup::WordAtCaret() const {
  if (!attached_) return {};
  sptr_t ws, we;
  bool member;
  if (!WordAt(sci(SCI_GETCURRENTPOS), ws, we, member)) return {};
  return Widen(sci.Text(ws, we));
}

// The language's resolver when it has one (lang/service.h): it answers on a worker, at once when it is quick. What it
// cannot resolve goes to the name-based lookup, which then only offers candidates: a name alone does not say which
// declaration is meant.
bool EditorGroup::GoToDefinitionAt(sptr_t pos) { return JumpAt(pos, (int)lang::service::Jump::Definition); }
void EditorGroup::GoToTypeDefinition() {
  if (DiffActive()) return (void)diff->GoTo((int)lang::service::Jump::TypeDefinition);
  if (attached_ && attached_ == Current()) JumpAt(sci(SCI_GETCURRENTPOS), (int)lang::service::Jump::TypeDefinition);
}
void EditorGroup::GoToImplementation() {
  if (DiffActive()) return (void)diff->GoTo((int)lang::service::Jump::Implementations);
  if (attached_ && attached_ == Current()) JumpAt(sci(SCI_GETCURRENTPOS), (int)lang::service::Jump::Implementations);
}

bool EditorGroup::JumpAt(sptr_t pos, int kind) {
  using lang::service::Jump;
  static const wchar_t* const kBusy[] = {L"正在解析定义…", L"正在解析类型定义…", L"正在查找实现…"};
  static const wchar_t* const kNothing[] = {L"", L"未找到类型定义", L"未找到实现"};
  static const wchar_t* const kTitle[] = {L"的定义", L"的类型定义", L"的实现"};
  const Jump what = (Jump)kind;
  Doc* d = attached_;
  if (!d) return false;
  if (!lang::service::Handles(d->lang, d->path)) {
    if (what == Jump::Definition) return GoToDefinitionByName(pos, false);
    g_wb->Notify(what == Jump::TypeDefinition ? L"此语言不支持转到类型定义" : L"此语言不支持转到实现");
    return false;
  }
  sptr_t ws = -1, we = -1;
  bool member;
  wstring word = WordAt(pos, ws, we, member) ? Widen(sci.Text(ws, we)) : wstring();
  std::weak_ptr<Doc> wcur = g_wb->Share(d);
  const uint64_t version = d->version;
  auto told = std::make_shared<bool>(false);  // the "working on it" message is up
  const bool pending = lang::service::Targets(
      what, g_wb->LangDocs(), d->path, (uint32_t)pos, 250,
      [this, wcur, version, word, pos, told, what, kind](std::vector<lang::service::Loc> locs) {
        if (*told) g_wb->Notify(L"");
        DocPtr cur = wcur.lock();
        if (!cur || cur->version != version) return;  // closed or edited meanwhile
        if (!locs.empty()) return g_wb->GoToLocs(locs, word, cur, kTitle[kind]);
        if (what != Jump::Definition) return g_wb->Notify(kNothing[kind]);
        if (attached_ == cur.get()) GoToDefinitionByName(pos, true);
      });
  if (pending) *told = true, g_wb->Notify(kBusy[kind]);
  return true;
}

bool EditorGroup::GoToDefinitionByName(sptr_t pos, bool candidates) {
  Doc* d = attached_;
  if (!d) return false;
  sptr_t ws = -1, we = -1;
  auto locs = DefinitionsAt(pos, &ws, &we);
  if (locs.empty()) {
    if (OpenImportAt(pos)) return true;
    if (we > ws) {
      if (!sym::Supported(d->lang)) g_wb->Notify(L"此语言不支持转到定义");
      else if (sym::Building()) g_wb->Notify(L"正在建立符号索引，请稍后再试");
      else g_wb->Notify(L"未找到 \"" + Widen(sci.Text(ws, we)) + L"\" 的定义");
    }
    return false;
  }
  DocPtr cur = g_wb->Share(d);
  if (locs.size() == 1 && !candidates) g_wb->GoToLocation(locs[0], cur);
  else g_wb->PickLocation(locs, Widen(sci.Text(ws, we)), cur, candidates ? L"按名称匹配的候选" : L"的定义");
  return true;
}

// #include "x.h", import ... from './x', require('x'), import a.b (Python), mod x; (Rust), source x (shell)
bool EditorGroup::OpenImportAt(sptr_t pos) {
  Doc* d = attached_;
  if (!d) return false;
  sptr_t line = sci(SCI_LINEFROMPOSITION, pos);
  return OpenImport(sci.LineText(line), (int)(pos - sci(SCI_POSITIONFROMLINE, line)), d->lang, d->path);
}

bool EditorGroup::OpenImport(const string& L, int col, const Lang* lang, const wstring& path) {
  string spec;
  std::vector<string> exts{""};
  const wchar_t* id = lang ? lang->id : L"";
  // quoted spec around the caret
  for (int a = std::min<int>(col, (int)L.size() - 1); a >= 0 && spec.empty(); a--) {
    char q = L[a];
    if (q != '"' && q != '\'' && q != '<' && q != '`') continue;
    char close = q == '<' ? '>' : q;
    size_t b = L.find(close, a + 1);
    if (b == string::npos || (int)b < col) break;
    if (q == '<' && L.find("include") == string::npos) break;
    spec = L.substr(a + 1, b - a - 1);
  }
  string t = L;
  size_t s0 = t.find_first_not_of(" \t");
  t = s0 == string::npos ? "" : t.substr(s0);
  if (spec.empty() && !wcscmp(id, L"python")) {
    string mod;
    if (t.rfind("import ", 0) == 0) mod = t.substr(7);
    else if (t.rfind("from ", 0) == 0) mod = t.substr(5);
    size_t e = mod.find_first_of(" ,;");
    if (e != string::npos) mod.resize(e);
    size_t lead = 0;
    string prefix;
    while (lead < mod.size() && mod[lead] == '.') prefix += lead++ ? "../" : "./";
    mod = mod.substr(lead);
    std::replace(mod.begin(), mod.end(), '.', '/');
    if (!mod.empty() || !prefix.empty()) spec = prefix + mod;
  }
  if (spec.empty() && !wcscmp(id, L"rust") && (t.rfind("mod ", 0) == 0 || t.rfind("pub mod ", 0) == 0)) {
    size_t a = t.find("mod ") + 4, e = t.find_first_of(" ;{", a);
    spec = t.substr(a, e == string::npos ? string::npos : e - a);
  }
  if (spec.empty() || spec.size() > 400 || spec.find("://") != string::npos) return false;
  if (!wcscmp(id, L"cpp") || !wcscmp(id, L"c")) exts = {"", ".h", ".hpp"};
  else if (!wcscmp(id, L"javascript") || !wcscmp(id, L"typescript"))
    exts = {"", ".ts", ".tsx", ".js", ".jsx", ".mjs", ".d.ts", "/index.ts", "/index.tsx", "/index.js"};
  else if (!wcscmp(id, L"python")) exts = {".py", "/__init__.py", ".pyi", ""};
  else if (!wcscmp(id, L"rust")) exts = {".rs", "/mod.rs"};
  else if (!wcscmp(id, L"lua")) {
    std::replace(spec.begin(), spec.end(), '.', '/');
    exts = {".lua", "/init.lua", ""};
  }
  wstring ws = Widen(spec);
  std::replace(ws.begin(), ws.end(), L'/', L'\\');
  std::vector<wstring> bases;
  if (!path.empty()) bases.push_back(PathParent(path));
  if (!g_wb->root.empty()) {
    bases.push_back(g_wb->root);
    for (auto sub : {L"src", L"include", L"lib"}) bases.push_back(PathJoin(g_wb->root, sub));
  }
  auto tryOpen = [&](const wstring& p) {
    if (!IsFile(p)) return false;
    g_wb->PushNav();
    g_wb->OpenFile(p);
    return true;
  };
  for (auto& b : bases)
    for (auto& e : exts)
      if (tryOpen(NormPath(FullPath(PathJoin(b, ws + Widen(e)))))) return true;
  // anywhere in the workspace: a file whose relative path ends with the spec
  if (auto list = fileindex::Get(); list && !g_wb->root.empty()) {
    wstring tail = ws;
    while (tail.rfind(L".\\", 0) == 0) tail = tail.substr(2);
    while (tail.rfind(L"..\\", 0) == 0) tail = tail.substr(3);
    if (tail.empty()) return false;
    for (auto& e : exts) {
      wstring want = Lower(L"\\" + tail + Widen(e));
      for (auto& rel : *list) {
        wstring r = Lower(L"\\" + rel);
        std::replace(r.begin(), r.end(), L'/', L'\\');
        if (r.size() >= want.size() && r.compare(r.size() - want.size(), want.size(), want) == 0)
          return tryOpen(PathJoin(g_wb->root, rel));
      }
    }
  }
  return false;
}

void EditorGroup::SetLink(sptr_t a, sptr_t b) {
  if (a == linkStart_ && b == linkEnd_) return;
  sci(SCI_SETINDICATORCURRENT, kIndLink);
  if (linkStart_ >= 0) sci(SCI_INDICATORCLEARRANGE, linkStart_, linkEnd_ - linkStart_);
  linkStart_ = a, linkEnd_ = b;
  if (a >= 0 && b > a) sci(SCI_INDICATORFILLRANGE, a, b - a);
  // update the cursor right away
  POINT pt;
  GetCursorPos(&pt);
  if (WindowFromPoint(pt) == sci.hwnd) SendMessageW(sci.hwnd, WM_SETCURSOR, (WPARAM)sci.hwnd, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
}

static string FileLine(const wstring& path, int line) {
  if (DocPtr od = g_wb->FindDoc(path); od && od->kind == DocKind::Text && od->sdoc) {
    Sci& h = HelperSci();
    h(SCI_SETDOCPOINTER, 0, od->sdoc);
    string s = h.LineText(line);
    h(SCI_SETDOCPOINTER, 0, 0);
    return s;
  }
  string data;
  if (!ReadAll(path, data, 4u << 20)) return {};
  LoneCrToLf(data);
  size_t p = 0;
  for (int i = 0; i < line && p != string::npos; i++) {
    p = data.find('\n', p);
    if (p != string::npos) p++;
  }
  if (p == string::npos || p >= data.size()) return {};
  size_t e = data.find('\n', p);
  string s = data.substr(p, e == string::npos ? string::npos : e - p);
  if (p == 0 && s.size() >= 3 && (unsigned char)s[0] == 0xEF) s = s.substr(3);
  return s;
}

void EditorGroup::ShowDefinitionTip(sptr_t pos) {
  Doc* d = attached_;
  if (!d || !sym::Supported(d->lang)) return;
  int st = (int)sci(SCI_GETSTYLEINDEXAT, pos);
  const bool ident = st >= 0 && st <= 255 && identStyles_[st];
  if (!lang::service::Handles(d->lang, d->path)) {
    if (ident) ShowNameTip(pos);
    return;
  }
  // The resolver's answer: what the name is, with its type and documentation. Shown when it arrives, if the mouse
  // still rests there.
  std::weak_ptr<Doc> wcur = g_wb->Share(d);
  const uint64_t version = d->version;
  lang::service::Hover(g_wb->LangDocs(), d->path, (uint32_t)pos, 30,
                       [this, wcur, version, pos, ident](bool ok, uint32_t start, uint32_t, string text, string doc) {
                         DocPtr cur = wcur.lock();
                         if (!cur || cur->version != version || attached_ != cur.get() || dwellPos_ != pos) return;
                         if (!ok || text.empty()) {
                           if (ident) ShowNameTip(pos);
                           return;
                         }
                         text = TipText(std::move(text), std::move(doc));
                         lastTip_ = text;
                         sci.S(SCI_CALLTIPSHOW, start, text.c_str());
                       });
}

string EditorGroup::TipText(string text, string doc) {
  if (doc.empty()) return text;
  if (doc.size() > 900) {  // (cut on a character boundary)
    size_t n = 900;
    while (n && ((unsigned char)doc[n] & 0xC0) == 0x80) n--;
    doc = doc.substr(0, n) + "…";
  }
  return text + "\n\n" + doc;
}

wstring EditorGroup::TestTip(const wstring& arg) {
  if (arg != L"at") return Widen(lastTip_);
  lastTip_.clear();
  dwellPos_ = sci(SCI_GETCURRENTPOS);
  ShowDefinitionTip(dwellPos_);
  return L"ok";
}

void EditorGroup::ShowNameTip(sptr_t pos) {
  Doc* d = attached_;
  if (!d) return;
  sptr_t ws = -1, we = -1;
  auto locs = DefinitionsAt(pos, &ws, &we);
  if (locs.empty()) return;
  string tip = NameTipText(locs, (int)ws, [this](int line) { return sci.LineText(line); });
  if (tip.empty()) return;
  lastTip_ = tip;
  sci.S(SCI_CALLTIPSHOW, ws, tip.c_str());
}

string EditorGroup::NameTipText(const std::vector<sym::Location>& locs, int ws, const std::function<string(int)>& lineOf) {
  const sym::Location& l = locs[0];
  string code = l.path.empty() ? lineOf(l.s.line) : FileLine(l.path, l.s.line);
  // a few lines when the declaration continues (unbalanced parentheses)
  auto trim = [](string s) {
    size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == string::npos ? string() : s.substr(a, b - a + 1);
  };
  code = trim(code);
  if (code.size() > 160) code = code.substr(0, 157) + "...";
  string head = Narrow(sym::KindName(l.s.kind));
  if (!l.s.container.empty()) head += "  " + l.s.container;
  string where;
  if (!l.path.empty()) {
    wstring rel = g_wb->root.empty() ? l.path : PathRel(l.path, g_wb->root);
    where = "\n" + Narrow(rel) + ":" + std::to_string(l.s.line + 1);
  } else if (l.s.pos != ws) {
    where = "\n第 " + std::to_string(l.s.line + 1) + " 行";
  } else
    return {};  // hovering the definition itself
  if (locs.size() > 1) where += "  (+" + std::to_string(locs.size() - 1) + ")";
  return head + "\n" + code + where;
}

LRESULT CALLBACK EditorGroup::SciSubclass(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
  auto* self = (EditorGroup*)ref;
  macro::InputScope input(msg);  // (keyboard macros: the user's keys and characters)
  auto ctrlOnly = [] { return (GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000) && !(GetKeyState(VK_SHIFT) & 0x8000); };
  auto probe = [self](POINT pt) {
    sptr_t pos = self->sci(SCI_POSITIONFROMPOINTCLOSE, pt.x, pt.y);
    sptr_t ws, we;
    bool member;
    if (pos < 0 || !self->WordAt(pos, ws, we, member)) return self->SetLink(-1, -1);
    if (ws == self->linkStart_) return;
    int st = (int)self->sci(SCI_GETSTYLEINDEXAT, pos);
    bool ident = st >= 0 && st < 256 && self->identStyles_[st];
    Doc* doc = self->attached_;
    if (ident && ((doc && lang::service::Handles(doc->lang, doc->path)) || !self->DefinitionsAt(pos).empty())) self->SetLink(ws, we);
    else self->SetLink(-1, -1);
  };
  switch (msg) {
    case WM_MOUSEMOVE: {
      if ((wp & MK_CONTROL) && !(wp & (MK_LBUTTON | MK_SHIFT)) && ctrlOnly()) probe({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
      else if (self->linkStart_ >= 0) self->SetLink(-1, -1);
      // inline merge-conflict actions: hand cursor (Scintilla sets its own cursor while handling the move)
      int b = -1, a = -1;
      if (!self->conflicts_.empty() && !(wp & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)))
        a = self->ConflictActionAt(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), &b);
      self->conflictHover_ = a >= 0 ? b * 8 + a : -1;
      self->BlameHover(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), (wp & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) != 0);
      LRESULT r = DefSubclassProc(h, msg, wp, lp);
      if (self->conflictHover_ >= 0 || self->blameHover_ >= 0) SetCursor(LoadCursorW(nullptr, IDC_HAND));
      return r;
    }
    case WM_LBUTTONDBLCLK:  // the second click of a fast double click on an action: already performed
      if (!(wp & (MK_CONTROL | MK_SHIFT)) && !self->conflicts_.empty() &&
          self->ConflictActionAt(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), nullptr) >= 0)
        return 0;
      // (in the blame margin, as is the first click: no line selection)
      if (GET_X_LPARAM(lp) < (int)self->sci(SCI_GETMARGINWIDTHN, blame::kMargin)) return 0;
      break;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
      self->BlameHideTip();  // the lines move under the mouse
      break;
    case WM_CHAR:
      if (mdedit::EatChar(wp)) return 0;  // (the character of a key the Markdown helpers handled)
      break;
    case WM_KEYDOWN:
      if (self->SigKey((UINT)wp, CurrentMods())) return 0;
      if (macro::KeyScope key((UINT)wp, CurrentMods()); key.Handled(mdedit::KeyDown(*self, (UINT)wp, CurrentMods()))) {  // Markdown: lists on Enter, table cells on Tab, image paste
        if (self->linkStart_ >= 0) self->SetLink(-1, -1);
        return 0;
      }
      if (wp == VK_CONTROL && !(lp & (1 << 30))) {
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(h, &pt);
        RECT rc;
        GetClientRect(h, &rc);
        if (PtInRect(&rc, pt)) probe(pt);
      } else if (wp != VK_CONTROL && self->linkStart_ >= 0)
        self->SetLink(-1, -1);
      break;
    case WM_KEYUP:
      if (wp == VK_CONTROL) self->SetLink(-1, -1);
      break;
    case WM_KILLFOCUS:
    case WM_MOUSELEAVE:
      self->SetLink(-1, -1);
      if (msg == WM_MOUSELEAVE) self->conflictHover_ = -1;
      self->BlameHideTip();
      break;
    case WM_SETCURSOR:
      if ((self->linkStart_ >= 0 || self->conflictHover_ >= 0 || self->blameHover_ >= 0) && LOWORD(lp) == HTCLIENT) {
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return TRUE;
      }
      break;
    case WM_LBUTTONDOWN:
      self->conflictClicked_ = false;
      if (!(wp & (MK_CONTROL | MK_SHIFT)) && !self->conflicts_.empty() &&
          self->ConflictClick(GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) {
        self->conflictClicked_ = true;
        return 0;
      }
      // blame margin: a click on an entry opens what its commit did to the file; elsewhere in the margin
      // nothing happens (no line selection, as in the other margins it would look like)
      if (int x = GET_X_LPARAM(lp); x < (int)self->sci(SCI_GETMARGINWIDTHN, blame::kMargin)) {
        Doc* d = self->attached_;
        int line = blame::LineAtPoint(self->sci, d, x, GET_Y_LPARAM(lp));
        self->BlameHideTip();
        if (blame::EntryAt(d, line) >= 0) {
          self->blameClicked_ = line;
          g_wb->SetActiveGroup(self);
          blame::Open(d, line);
        }
        return 0;
      }
      if ((wp & MK_CONTROL) && !(wp & MK_SHIFT) && ctrlOnly() && self->linkStart_ >= 0) {
        sptr_t pos = self->linkStart_;
        self->SetLink(-1, -1);
        SetFocus(h);
        self->GoToDefinitionAt(pos);
        return 0;
      }
      break;
    case WM_NCDESTROY: RemoveWindowSubclass(h, &job::UiSubclass<&EditorGroup::SciSubclass>, 1); break;
  }
  return DefSubclassProc(h, msg, wp, lp);
}

// ---------------------------------------------------------------- editing helpers
EditorGroup::Cursor EditorGroup::GetCursor() const {
  Cursor c;
  Doc* d = Current();
  if (!d) return c;
  if (d->kind == DocKind::Huge) {
    c.valid = true;
    c.line = (int64_t)huge->CaretLine() + 1;
    c.col = huge->CaretCol() + 1;
    c.selLines = huge->HasSelection() ? huge->SelectedLines() : 0;
    return c;
  }
  if (DiffActive()) {
    c.valid = diff->CaretInfo(c.line, c.col, c.sel, c.selLines);
    return c;
  }
  if (attached_ != d) return c;
  c.valid = true;
  sptr_t pos = sci(SCI_GETCURRENTPOS);
  c.line = sci(SCI_LINEFROMPOSITION, pos) + 1;
  c.col = sci(SCI_GETCOLUMN, pos) + 1 + sci(SCI_GETSELECTIONNCARETVIRTUALSPACE, sci(SCI_GETMAINSELECTION));
  c.carets = sci(SCI_GETSELECTIONS);
  sptr_t sel = 0, lines = 0;
  for (sptr_t i = 0; i < c.carets; i++) {
    sptr_t s = sci(SCI_GETSELECTIONNSTART, i), e = sci(SCI_GETSELECTIONNEND, i);
    if (e > s) {
      sel += sci(SCI_COUNTCHARACTERS, s, e);
      lines += sci(SCI_LINEFROMPOSITION, e) - sci(SCI_LINEFROMPOSITION, s) + 1;
    }
  }
  c.sel = sel;
  c.selLines = lines;
  return c;
}

void EditorGroup::GotoLine(int line, int col, int len, bool focus) {
  Doc* d = Current();
  if (!d) return;
  if (d->kind == DocKind::Hex) return;  // (offsets: hex->PromptGoto)
  if (d->kind == DocKind::Pdf) {
    if (pdf->Current() == d) pdf->GoToPage(line - 1);
    if (focus) FocusEditor();
    return;
  }
  if (d->kind == DocKind::Huge) {
    huge->GotoLine(line > 0 ? line - 1 : 0, col > 0 ? col - 1 : 0);
    if (focus) huge->Focus();
    return;
  }
  if (d->kind == DocKind::Preview || d->kind == DocKind::Image || d->kind == DocKind::ImageCmp) return;
  if (d->kind == DocKind::Diff && d->sideBySide) {  // a line of the new version
    if (DiffActive()) diff->GotoLine(line);
    if (focus) FocusEditor();
    return;
  }
  if (attached_ != d) {  // still loading: apply once attached
    ViewState& s = states_[d];
    s.valid = true;
    s.gotoLine = line, s.gotoCol = col, s.gotoLen = len;
    return;
  }
  ApplyGoto(line, col, len);
  if (focus) FocusEditor();
}

void EditorGroup::ApplyGoto(int line, int col, int len) {
  sptr_t l = std::clamp<sptr_t>(line - 1, 0, sci(SCI_GETLINECOUNT) - 1);
  sci(SCI_ENSUREVISIBLE, l);
  sptr_t start = sci(SCI_POSITIONFROMLINE, l), end = sci(SCI_GETLINEENDPOSITION, l);
  sptr_t pos = col > 0 ? std::min(end, (sptr_t)sci(SCI_POSITIONRELATIVECODEUNITS, start, col - 1)) : sci(SCI_GETLINEINDENTPOSITION, l);
  if (pos < start) pos = end;
  sptr_t to = len > 0 ? sci(SCI_POSITIONRELATIVECODEUNITS, pos, len) : pos;
  if (to < pos) to = pos;
  sci(SCI_SETSEL, pos, to);
  sptr_t vis = sci(SCI_VISIBLEFROMDOCLINE, l);
  sci(SCI_SETFIRSTVISIBLELINE, std::max<sptr_t>(0, vis - sci(SCI_LINESONSCREEN) / 2));
  sci(SCI_SCROLLCARET);
}

int EditorGroup::CurrentLine() const {
  if (PdfActive()) return pdf->CurrentPage() + 1;  // (a page is what a line is elsewhere)
  Cursor c = GetCursor();
  return c.valid ? (int)c.line : 0;
}

int EditorGroup::LineCount() const {
  Doc* d = Current();
  if (!d) return 0;
  if (d->kind == DocKind::Huge) return (int)std::min<uint64_t>(d->huge->LineCount(), INT_MAX);
  if (DiffActive()) return diff->LineCount();
  if (PdfActive()) return pdf->PageCount();
  if (attached_ == d) return (int)sci(SCI_GETLINECOUNT);
  return 0;
}

// A save to a network path (netio.h): the text is taken here, on the UI thread; the worker looks at the file (the
// overwrite question, an auto-save's check) and writes it. Marked saved only when the document is still the version
// that was written.
struct EditorGroup::NetSave {
  enum Outcome { Written, Failed, Changed, Ask };
  std::weak_ptr<Doc> doc;
  wstring target;
  string text, bytes;  // UTF-8, and as written
  Enc savedEnc = Enc::UTF8;
  uint64_t version = 0, mtime = 0, size = 0;  // the document's when the text was taken
  bool conflict = false;  // d->diskConflict then
  int autoSave = 0;
  bool check = false;     // a save by hand over the document's own file: asked first when it changed on disk
  bool asked = false;     // 覆盖 was answered about the version on disk at okTime / okSize: written while it is that one
  uint64_t okTime = 0, okSize = 0;
  std::chrono::steady_clock::time_point started;
  bool late = false;      // not done within the wait: registered (netio), the status bar says 正在保存…
  uint64_t token = 0;
  // worker results
  Outcome outcome = Failed;
  uint64_t diskTime = 0, diskSize = 0, after = 0;
  wstring err;
  bool readOnly = false;

  void Run() {
    netio::TestDelay(target);
    if (autoSave || check) {
      uint64_t t = FileTime(target), sz = t ? FileSize(target) : 0;
      bool differs = t && (t != mtime || sz != size);
      // an automatic save never writes over a file another program changed (or brings back a deleted one)
      if (autoSave && (!t || differs)) return outcome = Changed, diskTime = t, diskSize = sz, void();
      if (check && t && (asked ? t != okTime || sz != okSize : conflict || differs))
        return outcome = Ask, diskTime = t, diskSize = sz, void();
    }
    if (!WriteAtomic(target, bytes, &err)) {
      DWORD a = GetFileAttributesW(target.c_str());
      readOnly = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY);
      outcome = Failed;
      return;
    }
    after = FileTime(target);
    outcome = Written;
  }
};
// 覆盖 was answered for this document's save to a network path, about the file at that time stamp and size: the next
// save writes over that version (and asks again if it changed once more)
struct NetOverwriteOk {
  Doc* doc = nullptr;
  uint64_t time = 0, size = 0;
};
static NetOverwriteOk g_netOverwriteOk;

// The file on disk is not the version d was loaded from or last saved as (or a change was kept instead of
// reloaded): 覆盖 / 比较 / 取消 (IDYES / IDNO / IDCANCEL relabelled; 比较 is the default, Esc cancels). True: write.
static HHOOK g_overwriteHook = nullptr;
static LRESULT CALLBACK OverwriteHook(int code, WPARAM wp, LPARAM lp) {
  if (code == HCBT_ACTIVATE) {
    wchar_t cls[16] = {};
    GetClassNameW((HWND)wp, cls, 16);
    if (!wcscmp(cls, L"#32770")) {
      SetDlgItemTextW((HWND)wp, IDYES, L"覆盖(&O)");
      SetDlgItemTextW((HWND)wp, IDNO, L"比较(&C)");
      SetDlgItemTextW((HWND)wp, IDCANCEL, L"取消");
      UnhookWindowsHookEx(g_overwriteHook);
      g_overwriteHook = nullptr;
    }
  }
  return CallNextHookEx(nullptr, code, wp, lp);
}
// `known`: a save to a network path looked at the file on its worker and found it changed (nothing is read here);
// the file changed once more while asking and 覆盖 was answered: *redo (the save starts over and looks again).
static bool ConfirmOverwrite(Doc* d, const uint64_t* known = nullptr, bool* redo = nullptr) {
  uint64_t t = known ? *known : FileTime(d->path);
  if (!known && (!t || (!d->diskConflict && !d->DiskDiffers(t)))) return true;
  if (d->diskAsking) return false;  // (a question about this file is open already)
  DocPtr keep = g_wb->Share(d);
  if (!keep) return false;
  d->diskAsking = true;
  d->diskRecheck = false;
  g_overwriteHook = SetWindowsHookExW(WH_CBT, job::UiHook<OverwriteHook>, nullptr, GetCurrentThreadId());
  int r = g_wb->Ask(L"“" + d->title + L"” 已被其他程序修改（比你在编辑器中打开的版本更新）。\n\n"
                    L"覆盖: 用编辑器中的内容替换磁盘上的文件\n比较: 查看两者的差异（这次不保存）",
                    MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON2);
  if (g_overwriteHook) UnhookWindowsHookEx(g_overwriteHook), g_overwriteHook = nullptr;
  d->diskAsking = false;
  bool again = std::exchange(d->diskRecheck, false);  // changed once more while asking
  auto& docs = g_wb->Docs();
  if (std::find(docs.begin(), docs.end(), keep) == docs.end()) return false;  // closed meanwhile
  if (r == IDYES && again && known) return *redo = true, false;
  if (r == IDYES) return again ? ConfirmOverwrite(d) : true;  // (the answer was about the earlier version)
  if (r == IDNO) g_wb->CompareWithSaved(d, true);
  if (d->dirty) d->diskConflict = true;  // kept: auto-save does not write it either, the next Ctrl+S asks again
  else if (again) g_wb->ReloadIfChanged(d);  // (unchanged in the editor: shows what is on disk now)
  return false;
}

bool EditorGroup::Save(Doc* d, bool saveAs, int autoSave) {
  DocPtr keep = d ? g_wb->Share(d) : nullptr;
  try {
    return SaveNow(d, saveAs, autoSave);
  } catch (const std::bad_alloc&) {  // (the file is as it was, or complete: WriteAtomic; the document stays unsaved)
    job::UiNoMemory();
    if (autoSave && keep) autosave::Failed(d, kNoMemText);
    else TellNoMemory((L"无法保存 \"" + (keep ? keep->title : L"") + L"\"").c_str());
    return false;
  }
}

bool EditorGroup::SaveNow(Doc* d, bool saveAs, int autoSave) {
  if (!d) return false;
  if (d->kind == DocKind::Hex) {  // the bytes typed over, in place (never under another name, never auto-saved)
    if (saveAs) g_wb->Notify(L"十六进制视图不能另存为；Ctrl+S 把修改的字节写回原文件。", 1);
    if (!saveAs && !autoSave && netio::HoldSave(g_wb->Share(d), 0)) return true;  // (renamed meanwhile: see below)
    return !saveAs && !autoSave && hexview::Save(d);
  }
  if (d->kind == DocKind::Preview || d->kind == DocKind::Diff || d->kind == DocKind::Image || d->kind == DocKind::Pdf ||
      d->kind == DocKind::ImageCmp || d->binary)
    return false;
  if (autoSave && (saveAs || d->path.empty() || d->kind != DocKind::Text)) return false;  // (never asks for a name)
  if (d->loading) {  // its text is not there yet (still being read): nothing to write (never an empty file)
    if (!autoSave) g_wb->Notify(L"“" + d->title + L"” 仍在加载，加载完成后再保存。", 1);
    return false;
  }
  if (d->partial) {
    if (!autoSave) g_wb->Notify(L"“" + d->title + L"” 因内存不足没有完整载入，不能保存。请关闭后重新打开。", 2);
    return false;
  }
  if (netio::Saving(d)) {  // one write of a file at a time: this save follows once the one in flight has ended
    if (saveAs) return g_wb->Notify(L"“" + d->title + L"” 正在保存，请等保存完成后再另存为。", 1), false;
    netio::SaveAgain(d, autoSave);
    return true;
  }
  // the file tree is renaming it (or a folder above it) on a network path, or moving, deleting or copying over it:
  // written once that is done, where the file is by then (written now, it would bring the old name back)
  if (!saveAs && netio::HoldSave(g_wb->Share(d), autoSave)) return true;
  NetOverwriteOk ok = std::exchange(g_netOverwriteOk, {});  // (覆盖 answered for this save to a network path)
  bool asked = ok.doc == d;
  auto started = std::chrono::steady_clock::now();
  wstring target = d->path;
  if (saveAs || target.empty()) {
    wchar_t buf[MAX_PATH * 2] = {};
    wcsncpy_s(buf, d->path.empty() ? d->title.c_str() : PathName(d->path).c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = g_mainHwnd;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = (DWORD)std::size(buf);
    ofn.lpstrFilter = L"所有文件 (*.*)\0*.*\0";
    wstring dir = d->path.empty() ? g_wb->root : PathParent(d->path);
    ofn.lpstrInitialDir = dir.empty() ? nullptr : dir.c_str();
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    if (!GetSaveFileNameW(&ofn)) return false;
    target = buf;
  }
  // saved by hand over a file another program changed since it was loaded or last saved: asked first (auto-save
  // pauses instead; a file deleted on disk is simply written again). To a network path the file is looked at on the
  // worker that writes it, right before (SaveNet), and the question comes from there.
  bool net = d->kind == DocKind::Text && IsNetworkPath(target);
  if (!autoSave && !saveAs && d->kind == DocKind::Text && !d->path.empty() && !net && !ConfirmOverwrite(d)) return false;
  started = std::chrono::steady_clock::now();  // (the cost of the write, for auto-save: not the time spent in a dialog)
  if (d->kind == DocKind::Huge) {
    if (!d->huge->Edited() && target == d->path) return true;
    if (print::Reading(d->huge.get())) {  // (the print job reads the file on a worker; a save would replace it under it)
      if (!autoSave) g_wb->Notify(L"此文件正在打印，打印完成或取消后再保存", 1);
      return false;
    }
    g_wb->Notify(L"正在保存 " + PathName(target) + L"...");
    std::weak_ptr<Doc> wd = g_wb->Share(d);
    // registered as a write in flight like a text save to a network path (closing the tab or the window waits for it,
    // another save follows it, the watcher's report of it is ours). Local files too: the write runs on a worker for
    // seconds, and a window closed meanwhile would end the process under it (the edits lost)
    uint64_t token = netio::SaveBegin(g_wb->Share(d), target, 0);
    d->huge->SaveAsync(target, [wd, target, token](bool ok, wstring err) {
      netio::SaveEnded e;
      if (token) {
        e = netio::SaveEnd(token);
        if (ok) netio::Wrote(target);
      }
      DocPtr dp = wd.lock();
      auto& docs = g_wb->Docs();
      if (!dp || std::find(docs.begin(), docs.end(), dp) == docs.end()) {  // closed meanwhile: a failure is still said
        if (!ok) g_wb->Notify(L"无法保存 \"" + PathName(target) + L"\": " + err, 2);
        return;
      }
      ScopeExit again([&] {  // (asked for while it was written; a change on disk seen meanwhile)
        if (e.recheck && !netio::Saving(dp.get())) g_wb->ReloadIfChanged(dp.get());
        if (e.again >= 0 && dp->dirty && !netio::Saving(dp.get()))
          if (EditorGroup* g = g_wb->ActiveGroup()) g->Save(dp.get(), false, e.again);
      });
      if (!ok) {
        g_wb->Notify(L"保存失败: " + err, 2);
        return;
      }
      dp->path = target;
      dp->title = PathName(target);
      dp->dirty = false;
      // (network path: taken where the file was opened again, on a worker)
      dp->mtime = IsNetworkPath(target) && dp->huge ? dp->huge->SavedTime() : FileTime(target);
      if (e.history) lhist::Saved(target);  // (a save before closing)
      g_wb->DocChanged(dp.get());
      g_wb->Notify(L"已保存 " + target);
    });
    return true;
  }
  if (d->kind == DocKind::Text && !d->readOnly && d->sdoc && autoSave != 1) {  // (not after a delay: mid-typing)
    EditorGroup* owner = nullptr;
    for (int g = 0; g < g_wb->GroupCount() && !owner; g++)
      if (g_wb->Group(g)->attached_ == d) owner = g_wb->Group(g);
    // the fixes move text: tabs that show d without being its live view keep their caret on the same line and column
    Sci& h = HelperSci();
    h(SCI_SETDOCPOINTER, 0, d->sdoc);
    struct Kept {
      ViewState* s;
      sptr_t aLine, aCol, cLine, cCol;
    };
    std::vector<Kept> kept;
    for (int g = 0; g < g_wb->GroupCount(); g++) {
      EditorGroup* eg = g_wb->Group(g);
      auto it = eg->states_.find(d);
      if (eg == owner || it == eg->states_.end() || !it->second.valid) continue;
      ViewState& s = it->second;
      sptr_t al = h(SCI_LINEFROMPOSITION, s.anchor), cl = h(SCI_LINEFROMPOSITION, s.caret);
      kept.push_back({&s, al, s.anchor - h(SCI_POSITIONFROMLINE, al), cl, s.caret - h(SCI_POSITIONFROMLINE, cl)});
    }
    if (owner) owner->ApplySaveFixes(owner->sci);
    else ApplySaveFixes(h);
    auto back = [&h](sptr_t line, sptr_t col) {
      if (line >= h(SCI_GETLINECOUNT)) return h(SCI_GETLENGTH);
      return std::min(h(SCI_POSITIONFROMLINE, line) + col, h(SCI_GETLINEENDPOSITION, line));
    };
    for (auto& k : kept) {
      k.s->anchor = back(k.aLine, k.aCol);
      k.s->caret = back(k.cLine, k.cCol);
    }
    h(SCI_SETDOCPOINTER, 0, 0);
  }
  string text = DocText(d);
  Enc savedEnc = d->fmt.enc;
  string bytes = FromUtf8(text, d->fmt);
  // Encoding round-trip check for legacy code pages.
  if (d->fmt.enc == Enc::ANSI) {
    BOOL lossy = FALSE;
    wstring w = Widen(text);
    WideCharToMultiByte(d->fmt.cp, WC_NO_BEST_FIT_CHARS, w.data(), (int)w.size(), nullptr, 0, nullptr, &lossy);
    if (lossy && autoSave) {  // (an automatic save never asks: the user saves by hand and picks)
      autosave::Failed(d, L"文件中有无法用 " + EncName(d->fmt) + L" 表示的字符，请按 Ctrl+S 手动保存。");
      return false;
    }
    if (lossy && g_wb->Ask(L"文件中有无法用 " + EncName(d->fmt) + L" 表示的字符。改用 UTF-8 保存吗？", MB_YESNO | MB_ICONWARNING) == IDYES) {
      d->fmt.enc = Enc::UTF8;
      d->fmt.cp = CP_UTF8;
      bytes = text;
    }
    if (lossy) started = std::chrono::steady_clock::now();
  }
  if (net) {
    auto s = std::make_shared<NetSave>();
    s->target = target;
    s->text = std::move(text);
    s->bytes = std::move(bytes);
    s->savedEnc = savedEnc;
    s->version = d->version;
    s->mtime = d->mtime;
    s->size = d->size;
    s->conflict = d->diskConflict;
    s->autoSave = autoSave;
    s->check = !autoSave && !saveAs && !d->path.empty();
    s->asked = asked;
    s->okTime = ok.time;
    s->okSize = ok.size;
    s->started = started;
    return SaveNet(d, std::move(s));
  }
  // an automatic save checks again right before writing: another program may have written the file meanwhile (the
  // watcher, or the next auto-save, then brings up the usual question)
  if (autoSave) {
    uint64_t t = FileTime(target);
    if (!t || d->DiskDiffers(t)) return false;
  }
  wstring err;
  if (!WriteAtomic(target, bytes, &err)) {
    if (autoSave) return autosave::Failed(d, err), false;  // (said once, not at every keystroke)
    g_wb->Notify(L"无法保存 \"" + PathName(target) + L"\": " + err, 2);
    return false;
  }
  bool renamed = target != d->path;
  d->path = target;
  d->title = PathName(target);
  d->tip = target;
  d->mtime = FileTime(target);
  d->size = bytes.size();
  d->deleted = false;
  d->untitled = 0;
  if (renamed) {
    const Lang* nl = LangForPath(target, std::string_view(text).substr(0, std::min<size_t>(text.find('\n'), 200)));
    if (nl != d->lang) {
      d->lang = nl;
      for (int g = 0; g < g_wb->GroupCount(); g++)
        if (g_wb->Group(g)->attached_ == d) g_wb->Group(g)->ApplyDocLang(d);
    }
  }
  Sci& h = HelperSci();
  h(SCI_SETDOCPOINTER, 0, d->sdoc);
  h(SCI_SETSAVEPOINT);
  h(SCI_SETDOCPOINTER, 0, 0);
  d->dirty = false;
  if (renamed || d->fmt.enc != savedEnc) blame::Reloaded(d);  // (else the blame of the buffer still holds)
  autosave::Saved(d, bytes, autoSave != 0, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
  g_wb->DocChanged(d);
  return true;
}

// Starts the write of a save to a network path. Done within the wait: as a local save (the result returned, any
// question asked before this returns); else true (going on: 正在保存… in the status bar, the tab stays unsaved until it
// is done; NetSaveDone then reports a failure and leaves the edits unsaved).
bool EditorGroup::SaveNet(Doc* d, std::shared_ptr<NetSave> s) {
  DocPtr keep = g_wb->Share(d);
  if (!keep) return false;
  s->doc = keep;
  // (an auto-save comes while typing pauses: it may not hold the editor up for long; its 正在保存… still shows only
  // once it has taken 150 ms)
  DWORD wait = netio::WaitMs(true);
  if (s->autoSave && wait > 30) wait = 30;
  if (!RunSoon([s] { s->Run(); }, [s] {
        if (s->late) NetSaveDone(s);
      }, NoMemResult([s] { s->outcome = NetSave::Failed, s->err = kNoMemText; }), wait))
    return NetSaveDone(s);
  s->late = true;
  s->token = netio::SaveBegin(keep, s->target, wait);
  return true;
}

bool EditorGroup::NetSaveDone(const std::shared_ptr<NetSave>& s) {
  netio::SaveEnded e;
  if (s->late) e = netio::SaveEnd(s->token);
  DocPtr d = s->doc.lock();
  auto& docs = g_wb->Docs();
  if (s->outcome == NetSave::Written) netio::Wrote(s->target);  // (the watcher reports it: ours)
  if (!d || std::find(docs.begin(), docs.end(), d) == docs.end()) {  // closed meanwhile (its write went on)
    if (s->outcome == NetSave::Failed) g_wb->Notify(L"无法保存 \"" + PathName(s->target) + L"\": " + s->err, 2);
    else if (s->outcome == NetSave::Written && e.history) lhist::Saved(s->target);
    return s->outcome == NetSave::Written;
  }
  bool ok = false;
  switch (s->outcome) {
    case NetSave::Changed:  // (an auto-save) changed or deleted on disk: the usual question decides, as for a local file
      if (netio::Waiting()) {  // closing: the close's own question says it (保存会覆盖磁盘上的那个版本)
        if (s->diskTime) d->diskConflict = true;
        else d->deleted = true;
        g_wb->DocChanged(d.get());
      } else g_wb->ReloadIfChanged(d.get(), false, &s->diskTime, &s->diskSize);
      break;
    case NetSave::Ask: {  // saved by hand over a file another program changed
      bool redo = false;
      if (ConfirmOverwrite(d.get(), &s->diskTime, &redo) || redo) {
        // the version asked about may be written over; changed once more meanwhile: the worker asks again
        g_netOverwriteOk = {d.get(), s->diskTime, s->diskSize};
        if (EditorGroup* g = g_wb->ActiveGroup()) ok = g->Save(d.get(), false);
        g_netOverwriteOk = {};
      }
      break;
    }
    case NetSave::Failed:
      if (s->autoSave) autosave::Failed(d.get(), s->readOnly ? L"文件是只读的" : s->err);  // (said once)
      else g_wb->Notify(L"无法保存 \"" + PathName(s->target) + L"\": " + s->err, 2);
      break;
    case NetSave::Written: {
      ok = true;
      bool renamed = s->target != d->path;
      d->path = s->target;
      d->title = PathName(s->target);
      d->tip = s->target;
      d->mtime = s->after;
      d->size = s->bytes.size();
      d->deleted = false;
      d->untitled = 0;
      if (renamed) {
        const Lang* nl = LangForPath(s->target, std::string_view(s->text).substr(0, std::min<size_t>(s->text.find('\n'), 200)));
        if (nl != d->lang) {
          d->lang = nl;
          for (int g = 0; g < g_wb->GroupCount(); g++)
            if (g_wb->Group(g)->attached_ == d.get()) g_wb->Group(g)->ApplyDocLang(d.get());
        }
      }
      // edited while it was written: unsaved still, unless the edits came back to the written text. No undo step is
      // the written text then, so none may make the tab look saved (the save point is dropped).
      // (the text compared too while it is not large: the version is what changes with every edit, the text the truth)
      bool same = d->version == s->version && s->text.size() > (16u << 20) ? true : DocText(d.get()) == s->text;
      Sci& h = HelperSci();
      h(SCI_SETDOCPOINTER, 0, d->sdoc);
      if (same) h(SCI_SETSAVEPOINT);
      else h(SCI_SETUNDOSAVEPOINT, (uptr_t)-1);
      h(SCI_SETDOCPOINTER, 0, 0);
      d->dirty = !same;
      if (renamed || d->fmt.enc != s->savedEnc) blame::Reloaded(d.get());
      autosave::Saved(d.get(), s->bytes, s->autoSave != 0,
                      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s->started).count());
      if (e.history) lhist::Saved(s->target);
      g_wb->DocChanged(d.get());
      break;
    }
  }
  if (e.recheck && !netio::Saving(d.get())) g_wb->ReloadIfChanged(d.get());  // (seen on disk meanwhile: ours or not)
  if (e.again >= 0 && d->dirty && !netio::Saving(d.get()))
    if (EditorGroup* g = g_wb->ActiveGroup()) g->Save(d.get(), false, e.again);
  g_wb->UpdateStatus();
  return ok;
}

void EditorGroup::Reload(Doc* d) {
  if (!d || d->path.empty() || d->kind != DocKind::Text) return;
  if (IsNetworkPath(d->path)) {  // read on a worker; put in once read, unless the document was edited meanwhile
    struct R {
      wstring path;
      uint64_t t = 0;
      string data;
      bool ok = false;
    };
    auto r = std::make_shared<R>();
    r->path = d->path;
    std::weak_ptr<Doc> wd = g_wb->Share(d);
    uint64_t version = d->version;
    RunSoon([r] {
      netio::TestDelay(r->path);
      r->t = FileTime(r->path);
      r->ok = ReadAll(r->path, r->data);
    }, [r, wd, version] {
      DocPtr p = wd.lock();
      auto& docs = g_wb->Docs();
      if (!p || std::find(docs.begin(), docs.end(), p) == docs.end() || !IEq(p->path, r->path) || !r->ok) return;
      if (p->version != version || netio::Saving(p.get())) return g_wb->ReloadIfChanged(p.get());  // (decided again)
      EditorGroup* g = g_wb->ActiveGroup();
      for (int i = 0; i < g_wb->GroupCount(); i++)
        if (g_wb->Group(i)->attached_ == p.get()) g = g_wb->Group(i);
      if (g) g->ReloadWith(p.get(), r->t, r->data);
    }, NoMemResult([r] {
      r->ok = false;
      TellNoMemory(L"无法重新载入文件");
    }), 100);
    return;
  }
  // the time stamp before the read: another write during the read then shows as a change (read again), never as
  // the version we hold (which auto-save would write back over it)
  uint64_t t = FileTime(d->path);
  string data;
  if (!ReadAll(d->path, data)) return;
  ReloadWith(d, t, data);
}

void EditorGroup::ReloadWith(Doc* d, uint64_t t, const string& data) {
  if (data.size() >= kHugeLimit) return;
  TextFormat f = DetectFormat(data.data(), data.size(), false);
  string u = ToUtf8(data.data(), data.size(), f);
  d->fmt = f;
  d->mtime = t;
  d->size = data.size();
  d->deleted = false;
  diag::TextReplacing(d, u);  // (before the helper view is pointed at d: it uses it too)
  bookmarks::TextReplacing(d, u);
  Sci& s = attached_ == d ? sci : HelperSci();
  if (&s == &HelperSci()) s(SCI_SETDOCPOINTER, 0, d->sdoc);
  sptr_t first = s(SCI_GETFIRSTVISIBLELINE), pos = s(SCI_GETCURRENTPOS);
  bool ro = s(SCI_GETREADONLY) != 0;
  s(SCI_SETREADONLY, 0);
  s(SCI_SETUNDOCOLLECTION, 0);
  s(SCI_SETSTATUS, SC_STATUS_OK);
  s(SCI_SETTEXT, 0, (sptr_t)u.c_str());
  d->partial = s(SCI_GETSTATUS) == SC_STATUS_BADALLOC;
  s(SCI_SETSTATUS, SC_STATUS_OK);
  s(SCI_SETUNDOCOLLECTION, 1);
  s(SCI_EMPTYUNDOBUFFER);
  s(SCI_SETSAVEPOINT);
  s(SCI_SETREADONLY, ro);
  s(SCI_SETEOLMODE, f.eol);
  s(SCI_GOTOPOS, std::min(pos, s(SCI_GETLENGTH)));
  s(SCI_SETFIRSTVISIBLELINE, first);
  if (&s == &HelperSci()) s(SCI_SETDOCPOINTER, 0, 0);
  d->version++;  // (the helper view sends no change notification: caches of the text (outline, symbols) are keyed by it)
  diag::TextReplaced(d);
  bookmarks::TextReplaced(d);
  notes::TextReplaced(d);
  d->dirty = false;
  d->diskConflict = false;  // (the disk and the buffer agree again: auto-save resumes)
  d->autoSaveFailed = UINT64_MAX;
  blame::Reloaded(d);
  g_wb->DocChanged(d);
  if (d->partial) TellNoMemory((L"“" + d->title + L"” 没有完整载入").c_str());
}

void EditorGroup::SetLanguage(const Lang* l) {
  Doc* d = Current();
  if (!d || !l) return;
  d->lang = l;
  if (attached_ == d) ApplyDocLang(d);
  g_wb->UpdateStatus();
  Invalidate();
  preview::Poke();  // (it may have a preview now)
}

void EditorGroup::SetEol(int eol) {
  Doc* d = Current();
  if (!d || attached_ != d || d->readOnly) return;
  d->fmt.eol = eol;
  sci(SCI_SETEOLMODE, eol);
  sci(SCI_CONVERTEOLS, eol);
  g_wb->UpdateStatus();
}

void EditorGroup::SetIndent(bool spaces, int width) {
  Doc* d = Current();
  if (!d) return;
  d->tabSpaces = spaces;
  d->tabWidth = width;
  if (attached_ == d) {
    sci(SCI_SETUSETABS, spaces ? 0 : 1);
    sci(SCI_SETTABWIDTH, width);
    sci(SCI_SETINDENT, width);
  }
  g_wb->UpdateStatus();
}

void EditorGroup::ToggleComment() {
  Doc* d = attached_;
  if (!d || d->readOnly || !d->lang) return;
  const char* lc = d->lang->lineComment;
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  if (!lc) {
    if (!d->lang->blockStart || a == b) return;
    string bs = d->lang->blockStart, be = d->lang->blockEnd;
    string t = sci.Text(a, b);
    sci(SCI_BEGINUNDOACTION);
    if (t.size() >= bs.size() + be.size() && t.rfind(bs, 0) == 0 && t.substr(t.size() - be.size()) == be) {
      t = t.substr(bs.size(), t.size() - bs.size() - be.size());
      if (!t.empty() && t[0] == ' ') t.erase(0, 1);
      if (!t.empty() && t.back() == ' ') t.pop_back();
    } else {
      t = bs + " " + t + " " + be;
    }
    sci(SCI_SETTARGETRANGE, a, b);
    sci(SCI_REPLACETARGET, t.size(), (sptr_t)t.c_str());
    sci(SCI_SETSEL, a, a + t.size());
    sci(SCI_ENDUNDOACTION);
    return;
  }
  string prefix = lc;
  string tok = prefix;
  while (!tok.empty() && tok.back() == ' ') tok.pop_back();
  sptr_t l1 = sci(SCI_LINEFROMPOSITION, a), l2 = sci(SCI_LINEFROMPOSITION, b);
  if (l2 > l1 && sci(SCI_POSITIONFROMLINE, l2) == b) l2--;
  bool allCommented = true;
  sptr_t minIndent = INTPTR_MAX;
  for (sptr_t l = l1; l <= l2; l++) {
    string t = sci.LineText(l);
    size_t i = t.find_first_not_of(" \t");
    if (i == string::npos) continue;
    minIndent = std::min(minIndent, sci(SCI_GETLINEINDENTATION, l));
    if (t.compare(i, tok.size(), tok) != 0) allCommented = false;
  }
  if (minIndent == INTPTR_MAX) return;
  sci(SCI_BEGINUNDOACTION);
  for (sptr_t l = l1; l <= l2; l++) {
    string t = sci.LineText(l);
    size_t i = t.find_first_not_of(" \t");
    if (i == string::npos) continue;
    sptr_t ls = sci(SCI_POSITIONFROMLINE, l);
    if (allCommented) {
      size_t n = tok.size();
      if (t.compare(i + n, 1, " ") == 0) n++;
      sci(SCI_DELETERANGE, ls + i, n);
    } else {
      sptr_t p = sci(SCI_FINDCOLUMN, l, minIndent);
      string ins = tok + " ";
      sci.S(SCI_INSERTTEXT, p, ins.c_str());
    }
  }
  sci(SCI_ENDUNDOACTION);
  if (l1 != l2 || a != b) sci(SCI_SETSEL, sci(SCI_POSITIONFROMLINE, l1), sci(SCI_GETLINEENDPOSITION, l2));
}

void EditorGroup::DuplicateLines(bool down) {
  if (!attached_ || attached_->readOnly) return;
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  sptr_t l1 = sci(SCI_LINEFROMPOSITION, a), l2 = sci(SCI_LINEFROMPOSITION, b);
  if (l2 > l1 && sci(SCI_POSITIONFROMLINE, l2) == b) l2--;
  sptr_t s = sci(SCI_POSITIONFROMLINE, l1), e = sci(SCI_GETLINEENDPOSITION, l2);
  string text = sci.Text(s, e);
  const char* eol = sci(SCI_GETEOLMODE) == SC_EOL_CRLF ? "\r\n" : sci(SCI_GETEOLMODE) == SC_EOL_CR ? "\r" : "\n";
  sci(SCI_BEGINUNDOACTION);
  string ins = eol + text;
  sci.S(SCI_INSERTTEXT, e, ins.c_str());
  if (down) {
    sptr_t off = (sptr_t)ins.size();
    sci(SCI_SETSEL, sci(SCI_GETANCHOR) + off, sci(SCI_GETCURRENTPOS) + off);
  }
  sci(SCI_ENDUNDOACTION);
}

void EditorGroup::MoveLines(bool up) {
  if (!attached_ || attached_->readOnly) return;
  sci(up ? SCI_MOVESELECTEDLINESUP : SCI_MOVESELECTEDLINESDOWN);
}

void EditorGroup::DeleteLines() {
  if (!attached_ || attached_->readOnly) return;
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  sptr_t l1 = sci(SCI_LINEFROMPOSITION, a), l2 = sci(SCI_LINEFROMPOSITION, b);
  sptr_t s = sci(SCI_POSITIONFROMLINE, l1);
  sptr_t e = l2 + 1 < sci(SCI_GETLINECOUNT) ? sci(SCI_POSITIONFROMLINE, l2 + 1) : sci(SCI_GETLENGTH);
  if (l2 + 1 >= sci(SCI_GETLINECOUNT) && l1 > 0) s = sci(SCI_GETLINEENDPOSITION, l1 - 1);
  sci(SCI_DELETERANGE, s, e - s);
}

void EditorGroup::SelectNextOccurrence() {
  if (!attached_) return;
  if (sci(SCI_GETSELECTIONEMPTY)) {
    sptr_t p = sci(SCI_GETCURRENTPOS);
    sptr_t ws = sci(SCI_WORDSTARTPOSITION, p, 1), we = sci(SCI_WORDENDPOSITION, p, 1);
    if (we > ws) sci(SCI_SETSEL, ws, we);
    return;
  }
  sci(SCI_TARGETWHOLEDOCUMENT);
  sci(SCI_SETSEARCHFLAGS, SCFIND_MATCHCASE);
  sci(SCI_MULTIPLESELECTADDNEXT);
  sci(SCI_SCROLLRANGE, sci(SCI_GETSELECTIONNANCHOR, sci(SCI_GETMAINSELECTION)), sci(SCI_GETCURRENTPOS));
}

void EditorGroup::SelectAllOccurrences() {
  if (!attached_) return;
  if (sci(SCI_GETSELECTIONEMPTY)) SelectNextOccurrence();
  sci(SCI_TARGETWHOLEDOCUMENT);
  sci(SCI_SETSEARCHFLAGS, SCFIND_MATCHCASE);
  sci(SCI_MULTIPLESELECTADDEACH);
}

void EditorGroup::AddCaret(int dir) {
  if (!attached_) return;
  sptr_t main = sci(SCI_GETMAINSELECTION);
  sptr_t caret = sci(SCI_GETSELECTIONNCARET, main);
  sptr_t line = sci(SCI_LINEFROMPOSITION, caret) + dir;
  if (line < 0 || line >= sci(SCI_GETLINECOUNT)) return;
  sptr_t col = sci(SCI_GETCOLUMN, caret);
  sptr_t pos = sci(SCI_FINDCOLUMN, line, col);
  sci(SCI_ADDSELECTION, pos, pos);
  sci(SCI_SCROLLCARET);
}

void EditorGroup::Fold(bool fold) {
  if (!attached_) return;
  sptr_t line = sci(SCI_LINEFROMPOSITION, sci(SCI_GETCURRENTPOS));
  if (!(sci(SCI_GETFOLDLEVEL, line) & SC_FOLDLEVELHEADERFLAG)) line = sci(SCI_GETFOLDPARENT, line);
  if (line >= 0) sci(SCI_FOLDLINE, line, fold ? SC_FOLDACTION_CONTRACT : SC_FOLDACTION_EXPAND);
}

void EditorGroup::FoldAll(bool fold) {
  if (attached_) sci(SCI_FOLDALL, fold ? SC_FOLDACTION_CONTRACT : SC_FOLDACTION_EXPAND);
}

void EditorGroup::ExpandSelectionLine() {
  if (!attached_) return;
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  sptr_t l1 = sci(SCI_LINEFROMPOSITION, a), l2 = sci(SCI_LINEFROMPOSITION, b);
  if (a != b && sci(SCI_POSITIONFROMLINE, l2) == b) l2--;
  sptr_t e = l2 + 1 < sci(SCI_GETLINECOUNT) ? sci(SCI_POSITIONFROMLINE, l2 + 1) : sci(SCI_GETLENGTH);
  sci(SCI_SETSEL, sci(SCI_POSITIONFROMLINE, l1), e);
}

// ---------------------------------------------------------------- more editing commands
static const char* EolOf(const Sci& s) {
  int m = (int)s(SCI_GETEOLMODE);
  return m == SC_EOL_CRLF ? "\r\n" : m == SC_EOL_CR ? "\r" : "\n";
}

void EditorGroup::SelectedLines(sptr_t& l1, sptr_t& l2) {
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  l1 = sci(SCI_LINEFROMPOSITION, a), l2 = sci(SCI_LINEFROMPOSITION, b);
  if (l2 > l1 && sci(SCI_POSITIONFROMLINE, l2) == b) l2--;
}

void EditorGroup::ReplaceLines(sptr_t l1, sptr_t l2, const std::vector<string>& lines) {
  string text;
  const char* eol = EolOf(sci);
  for (size_t i = 0; i < lines.size(); i++) {
    if (i) text += eol;
    text += lines[i];
  }
  sptr_t s = sci(SCI_POSITIONFROMLINE, l1), e = sci(SCI_GETLINEENDPOSITION, l2);
  if (sci.Text(s, e) == text) return;
  sci(SCI_SETTARGETRANGE, s, e);
  sci(SCI_REPLACETARGET, text.size(), (sptr_t)text.c_str());
  sci(SCI_SETSEL, s, s + (sptr_t)text.size());
}

void EditorGroup::ToggleBlockComment() {
  Doc* d = attached_;
  if (!d || d->readOnly || !d->lang) return;
  if (!d->lang->blockStart) return ToggleComment();
  string bs = d->lang->blockStart, be = d->lang->blockEnd;
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  sci(SCI_BEGINUNDOACTION);
  if (a == b) {
    string ins = bs + "  " + be;
    sci.S(SCI_INSERTTEXT, a, ins.c_str());
    sci(SCI_GOTOPOS, a + (sptr_t)bs.size() + 1);
  } else {
    string t = sci.Text(a, b);
    size_t i = t.find_first_not_of(" \t\r\n"), j = t.find_last_not_of(" \t\r\n");
    string core = i == string::npos ? string() : t.substr(i, j - i + 1);
    if (core.size() >= bs.size() + be.size() && core.rfind(bs, 0) == 0 &&
        core.compare(core.size() - be.size(), be.size(), be) == 0) {
      string inner = core.substr(bs.size(), core.size() - bs.size() - be.size());
      if (!inner.empty() && inner[0] == ' ') inner.erase(0, 1);
      if (!inner.empty() && inner.back() == ' ') inner.pop_back();
      t = t.substr(0, i) + inner + t.substr(j + 1);
    } else {
      t = bs + " " + t + " " + be;
    }
    sci(SCI_SETTARGETRANGE, a, b);
    sci(SCI_REPLACETARGET, t.size(), (sptr_t)t.c_str());
    sci(SCI_SETSEL, a, a + (sptr_t)t.size());
  }
  sci(SCI_ENDUNDOACTION);
}

void EditorGroup::InsertLine(bool above) {
  Doc* d = attached_;
  if (!d || d->readOnly) return;
  sptr_t line = sci(SCI_LINEFROMPOSITION, sci(SCI_GETCURRENTPOS));
  sci(SCI_BEGINUNDOACTION);
  if (above) {
    sptr_t indent = sci(SCI_GETLINEINDENTATION, line);
    sci.S(SCI_INSERTTEXT, sci(SCI_POSITIONFROMLINE, line), EolOf(sci));
    sci(SCI_SETLINEINDENTATION, line, indent);
    sci(SCI_GOTOPOS, sci(SCI_GETLINEINDENTPOSITION, line));
  } else {
    sci(SCI_GOTOPOS, sci(SCI_GETLINEENDPOSITION, line));
    sci(SCI_NEWLINE);  // SCN_CHARADDED applies the auto-indent
  }
  sci(SCI_ENDUNDOACTION);
}

void EditorGroup::JumpToBracket() {
  if (!attached_) return;
  auto isBrace = [](int c) { return c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}'; };
  sptr_t pos = sci(SCI_GETCURRENTPOS);
  sptr_t at = -1;
  if (isBrace((int)sci(SCI_GETCHARAT, pos))) at = pos;
  else if (pos > 0 && isBrace((int)sci(SCI_GETCHARAT, pos - 1))) at = pos - 1;
  if (at < 0) {
    // the innermost bracket that encloses the caret
    for (sptr_t p = pos - 1; p >= 0 && p > pos - 200000; p--) {
      int c = (int)sci(SCI_GETCHARAT, p);
      if (c != '(' && c != '[' && c != '{') continue;
      sptr_t m = sci(SCI_BRACEMATCH, p, 0);
      if (m >= pos) {
        at = p;
        break;
      }
    }
  }
  if (at < 0) return;
  sptr_t m = sci(SCI_BRACEMATCH, at, 0);
  if (m < 0) return;
  sci(SCI_GOTOPOS, m);
  sci(SCI_SCROLLCARET);
}

static void TrimTrailing(const Sci& s) {
  for (sptr_t l = s(SCI_GETLINECOUNT) - 1; l >= 0; l--) {
    sptr_t a = s(SCI_POSITIONFROMLINE, l), e = s(SCI_GETLINEENDPOSITION, l), p = e;
    while (p > a) {
      int c = (int)s(SCI_GETCHARAT, p - 1);
      if (c != ' ' && c != '\t') break;
      p--;
    }
    if (p < e) s(SCI_DELETERANGE, p, e - p);
  }
}

void EditorGroup::TrimTrailingWhitespace() {
  if (!attached_ || attached_->readOnly) return;
  sci(SCI_BEGINUNDOACTION);
  TrimTrailing(sci);
  sci(SCI_ENDUNDOACTION);
}

void EditorGroup::JoinLines() {
  if (!attached_ || attached_->readOnly) return;
  sptr_t l1, l2;
  SelectedLines(l1, l2);
  if (l2 == l1) l2 = l1 + 1;
  if (l2 >= sci(SCI_GETLINECOUNT)) return;
  string joined;
  size_t firstLen = 0;
  for (sptr_t l = l1; l <= l2; l++) {
    string t = sci.LineText(l);
    if (l > l1) {
      size_t i = t.find_first_not_of(" \t");
      t = i == string::npos ? string() : t.substr(i);
    }
    if (l < l2)
      while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
    if (l == l1) firstLen = t.size();
    if (t.empty()) continue;
    if (!joined.empty()) joined += ' ';
    joined += t;
  }
  sci(SCI_BEGINUNDOACTION);
  sptr_t s = sci(SCI_POSITIONFROMLINE, l1), e = sci(SCI_GETLINEENDPOSITION, l2);
  sci(SCI_SETTARGETRANGE, s, e);
  sci(SCI_REPLACETARGET, joined.size(), (sptr_t)joined.c_str());
  sci(SCI_GOTOPOS, s + (sptr_t)firstLen);
  sci(SCI_ENDUNDOACTION);
}

void EditorGroup::TransformCase(int mode) {
  if (!attached_ || attached_->readOnly) return;
  if (sci(SCI_GETSELECTIONEMPTY)) {
    sptr_t p = sci(SCI_GETCURRENTPOS);
    sptr_t ws = sci(SCI_WORDSTARTPOSITION, p, 1), we = sci(SCI_WORDENDPOSITION, p, 1);
    if (we <= ws) return;
    sci(SCI_SETSEL, ws, we);
  }
  if (mode == 0) {
    sci(SCI_UPPERCASE);
    return;
  }
  if (mode == 1) {
    sci(SCI_LOWERCASE);
    return;
  }
  sci(SCI_BEGINUNDOACTION);
  int n = (int)sci(SCI_GETSELECTIONS);
  for (int i = 0; i < n; i++) {
    sptr_t a = sci(SCI_GETSELECTIONNSTART, i), b = sci(SCI_GETSELECTIONNEND, i);
    wstring w = Widen(sci.Text(a, b));
    bool start = true;
    for (auto& ch : w) {
      if (iswalnum(ch) || ch == L'\'') {
        ch = start ? towupper(ch) : towlower(ch);
        start = false;
      } else {
        start = true;
      }
    }
    string t = Narrow(w);
    sci(SCI_SETTARGETRANGE, a, b);
    sci(SCI_REPLACETARGET, t.size(), (sptr_t)t.c_str());
  }
  sci(SCI_ENDUNDOACTION);
}

void EditorGroup::SortLines(bool desc) {
  if (!attached_ || attached_->readOnly) return;
  sptr_t l1, l2;
  SelectedLines(l1, l2);
  if (l1 == l2) {  // the whole document, without the empty line after a final line end (it stays the last)
    l1 = 0, l2 = sci(SCI_GETLINECOUNT) - 1;
    if (l2 > 0 && sci(SCI_POSITIONFROMLINE, l2) == sci(SCI_GETLENGTH)) l2--;
  }
  if (l2 <= l1) return;
  std::vector<string> lines;
  for (sptr_t l = l1; l <= l2; l++) lines.push_back(sci.LineText(l));
  std::stable_sort(lines.begin(), lines.end(), [desc](const string& a, const string& b) {
    int c = _stricmp(a.c_str(), b.c_str());
    if (c == 0) c = a.compare(b);
    return desc ? c > 0 : c < 0;
  });
  ReplaceLines(l1, l2, lines);
}

void EditorGroup::ShiftLines(bool out) {
  if (!attached_ || attached_->readOnly) return;
  sptr_t l1, l2;
  SelectedLines(l1, l2);
  sptr_t w = sci(SCI_GETINDENT);
  if (w <= 0) w = sci(SCI_GETTABWIDTH);
  if (w <= 0) w = 4;
  sci(SCI_BEGINUNDOACTION);
  for (sptr_t l = l1; l <= l2; l++) {
    sptr_t ind = sci(SCI_GETLINEINDENTATION, l);
    if (out) sci(SCI_SETLINEINDENTATION, l, ind <= 0 ? 0 : ((ind - 1) / w) * w);
    else if (sci(SCI_GETLINEENDPOSITION, l) > sci(SCI_POSITIONFROMLINE, l) || l1 == l2)
      sci(SCI_SETLINEINDENTATION, l, (ind / w + 1) * w);
  }
  sci(SCI_ENDUNDOACTION);
}

// F2: where a resolver knows the language, rename.h takes it. Else the identifier under the caret, in the current
// file. A parameter or local variable is renamed within its scope; other names everywhere in the file, outside comments and strings.
void EditorGroup::RenameSymbol() {
  Doc* d = attached_;
  if (const Doc* c = Current(); c && c->kind == DocKind::Diff) return g_wb->Notify(L"对比视图中不能重命名，请打开文件后再按 F2", 1);
  if (!d || d != Current() || d->readOnly || d->kind != DocKind::Text) return;
  sptr_t pos = sci(SCI_GETCURRENTPOS), ws, we;
  bool member;
  if (!WordAt(pos, ws, we, member) && !(pos > 0 && WordAt(pos - 1, ws, we, member))) {
    g_wb->Notify(L"光标处没有可重命名的标识符", 1);
    return;
  }
  string old = sci.Text(ws, we);
  if (lang::service::Handles(d->lang, d->path)) return renaming::Start(this, ws);  // by meaning, across files (rename.h)
  std::weak_ptr<Doc> wd = g_wb->Share(d);
  auto apply = [this, wd, old, ws](const wstring& input) {
    DocPtr dp = wd.lock();
    if (!dp || attached_ != dp.get()) return;
    string nw = Narrow(Trim(input));
    if (nw.empty() || nw == old) return;
    for (unsigned char c : nw)
      if (!(isalnum(c) || c == '_' || c == '$' || c >= 0x80)) {
        g_wb->Notify(L"\"" + Trim(input) + L"\" 不是有效的标识符", 1);
        return;
      }
    sptr_t len = sci(SCI_GETLENGTH);
    sptr_t from = 0, to = len;
    bool local = false;
    if (const sym::DocSymbols* syms = EnsureSyms(dp.get())) {
      if (const sym::Symbol* s = syms->VisibleLocal(old, (int)ws)) {
        from = s->pos;
        to = s->scopeEnd < 0 ? len : std::min<sptr_t>(len, s->scopeEnd);
        local = true;
      }
    }
    sci(SCI_COLOURISE, 0, -1);
    std::vector<sptr_t> hits;
    sci(SCI_SETSEARCHFLAGS, SCFIND_MATCHCASE | SCFIND_WHOLEWORD);
    for (sptr_t p = from; p < to;) {
      sci(SCI_SETTARGETRANGE, p, to);
      sptr_t f = sci(SCI_SEARCHINTARGET, old.size(), (sptr_t)old.c_str());
      if (f < 0) break;
      p = f + (sptr_t)old.size();
      int st = (int)sci(SCI_GETSTYLEINDEXAT, f);
      if (st < 0 || st >= 256 || !identStyles_[st]) continue;
      if (local && f > 0) {  // obj.name is a different name
        int pc = (int)sci(SCI_GETCHARAT, f - 1);
        if (pc == '.' || (pc == '>' && f > 1 && sci(SCI_GETCHARAT, f - 2) == '-')) continue;
      }
      hits.push_back(f);
    }
    if (hits.empty()) return;
    sci(SCI_BEGINUNDOACTION);
    for (auto it = hits.rbegin(); it != hits.rend(); ++it) {
      sci(SCI_SETTARGETRANGE, *it, *it + (sptr_t)old.size());
      sci(SCI_REPLACETARGET, nw.size(), (sptr_t)nw.c_str());
    }
    sci(SCI_ENDUNDOACTION);
    SetFocus(sci.hwnd);
    g_wb->Notify(Format(L"已将 %d 处 '%s' 重命名为 '%s'%s", (int)hits.size(), Widen(old).c_str(), Widen(nw).c_str(),
                        local ? L" (局部变量)" : L""));
  };
  g_wb->quick->OpenInput(L"重命名 '" + Widen(old) + L"' — 当前文件，按 Enter 确认", Widen(old), apply);
}

// ---------------------------------------------------------------- save fixes (files.trimTrailingWhitespace etc.)
void EditorGroup::ApplySaveFixes(Sci& s) {
  bool trim = settings::GetBool(L"files", L"trimTrailingWhitespace", false);
  bool finalNl = settings::GetBool(L"files", L"insertFinalNewline", false);
  bool trimFinal = settings::GetBool(L"files", L"trimFinalNewlines", false);
  if (!trim && !finalNl && !trimFinal) return;
  s(SCI_BEGINUNDOACTION);
  if (trim) TrimTrailing(s);
  if (trimFinal) {
    sptr_t len = s(SCI_GETLENGTH), e = len;
    while (e > 0) {
      int c = (int)s(SCI_GETCHARAT, e - 1);
      if (c != '\n' && c != '\r') break;
      e--;
    }
    // keep one line break
    sptr_t keep = e;
    if (keep < len) keep += (s(SCI_GETCHARAT, keep) == '\r' && keep + 1 < len && s(SCI_GETCHARAT, keep + 1) == '\n') ? 2 : 1;
    if (keep < len) s(SCI_DELETERANGE, keep, len - keep);
  }
  if (finalNl) {
    sptr_t len = s(SCI_GETLENGTH);
    int c = len > 0 ? (int)s(SCI_GETCHARAT, len - 1) : 0;
    if (len > 0 && c != '\n' && c != '\r') s.S(SCI_APPENDTEXT, strlen(EolOf(s)), EolOf(s));
  }
  s(SCI_ENDUNDOACTION);
}

// ---------------------------------------------------------------- autocomplete
enum { kImgWord = 1, kImgKeyword, kImgFunction, kImgType, kImgVariable, kImgConstant, kImgModule };

static void RegisterSuggestImages(const Sci& s, float dpi) {
  int n = std::max(10, (int)std::lround(12 * dpi / 96));
  s(SCI_RGBAIMAGESETWIDTH, n);
  s(SCI_RGBAIMAGESETHEIGHT, n);
  s(SCI_RGBAIMAGESETSCALE, 100);
  struct Spec {
    int id;
    uint32_t rgb;
    int shape;  // 0 square, 1 circle, 2 diamond, 3 outline square
  } specs[] = {
      {kImgWord, 0x9D9D9D, 3}, {kImgKeyword, 0x9D9D9D, 0},  {kImgFunction, 0xB180D7, 2}, {kImgType, 0xEE9D28, 0},
      {kImgVariable, 0x75BEFF, 1}, {kImgConstant, 0x4FC1FF, 0}, {kImgModule, 0xBBBBBB, 3},
  };
  std::vector<uint8_t> px((size_t)n * n * 4);
  for (auto& sp : specs) {
    std::fill(px.begin(), px.end(), (uint8_t)0);
    float c = (n - 1) / 2.f, r = n * 0.42f;
    for (int y = 0; y < n; y++)
      for (int x = 0; x < n; x++) {
        float dx = x - c, dy = y - c;
        float cov = 0;
        if (sp.shape == 1) cov = std::clamp(r + 0.5f - std::sqrt(dx * dx + dy * dy), 0.f, 1.f);
        else if (sp.shape == 2) cov = std::clamp(r + 0.5f - (std::fabs(dx) + std::fabs(dy)) * 0.8f, 0.f, 1.f);
        else {
          float m = std::max(std::fabs(dx), std::fabs(dy));
          cov = std::clamp(r + 0.5f - m, 0.f, 1.f);
          if (sp.shape == 3 && m < r - 1.2f) cov = 0;
        }
        uint8_t* p = &px[((size_t)y * n + x) * 4];
        p[0] = (sp.rgb >> 16) & 255, p[1] = (sp.rgb >> 8) & 255, p[2] = sp.rgb & 255, p[3] = (uint8_t)(cov * 255);
      }
    s(SCI_REGISTERRGBAIMAGE, sp.id, (sptr_t)px.data());
  }
}

static bool WordByte(unsigned char c, bool dollar) { return isalnum(c) || c == '_' || (dollar && c == '$'); }

static int ImageFor(sym::Kind k) {
  if (sym::IsTypeKind(k)) return kImgType;
  if (k == sym::Kind::Function || k == sym::Kind::Method) return kImgFunction;
  if (k == sym::Kind::Constant || k == sym::Kind::Macro) return kImgConstant;
  if (k == sym::Kind::Namespace) return kImgModule;
  return kImgVariable;
}

// After "." in a language that has a resolver: the members of what stands before it (SuggestMembers, which falls back
// to the words when the resolver has nothing); else the words of the document, its symbols and the index.
void EditorGroup::TriggerSuggest(bool manual) {
  Doc* d = attached_;
  if (!d || d->readOnly || d->kind != DocKind::Text || d->binary || sci(SCI_GETSELECTIONS) > 1) return;
  if (!manual && !settings::GetBool(L"editor", L"quickSuggestions", true)) return;
  if (sci(SCI_GETLENGTH) > kSymsLimit) return;
  sptr_t ws = sci(SCI_WORDSTARTPOSITION, sci(SCI_GETCURRENTPOS), 1);
  if (MemberAccessBefore(ws) && lang::service::Handles(d->lang, d->path)) return SuggestMembers(ws, manual);
  SuggestWords(manual);
}

bool EditorGroup::MemberAccessBefore(sptr_t pos) {
  Doc* d = attached_;
  if (!d || pos < 1) return false;
  const int c = (int)sci(SCI_GETCHARAT, pos - 1);
  if (c == '.') return true;
  if (pos < 2 || !d->lang) return false;
  const bool cpp = !wcscmp(d->lang->id, L"cpp") || !wcscmp(d->lang->id, L"c");
  const bool colons = cpp || !wcscmp(d->lang->id, L"java") || !wcscmp(d->lang->id, L"rust");  // Type::member
  const int b = (int)sci(SCI_GETCHARAT, pos - 2);
  return (cpp && c == '>' && b == '-') || (colons && c == ':' && b == ':');
}

void EditorGroup::SuggestMembers(sptr_t ws, bool manual) {
  Doc* d = attached_;
  const sptr_t pos = sci(SCI_GETCURRENTPOS);
  std::weak_ptr<Doc> wcur = g_wb->Share(d);
  const uint64_t version = d->version;
  lang::service::Members(g_wb->LangDocs(), d->path, (uint32_t)ws, 60, [this, wcur, version, ws, pos, manual](std::vector<lang::service::Member> members) {
    DocPtr cur = wcur.lock();
    if (!cur || cur->version != version || attached_ != cur.get() || sci(SCI_GETCURRENTPOS) != pos || sci(SCI_AUTOCACTIVE)) return;
    if (members.empty()) return SuggestWords(manual);
    const string prefix = sci.Text(ws, pos);
    auto starts = [&](const string& w, bool exact) {
      if (w.size() < prefix.size()) return false;
      for (size_t i = 0; i < prefix.size(); i++)
        if (exact ? w[i] != prefix[i] : tolower((unsigned char)w[i]) != tolower((unsigned char)prefix[i])) return false;
      return true;
    };
    std::vector<const lang::service::Member*> list;
    for (auto& m : members)
      if (starts(m.name, false) && m.name.find_first_of(" ?\t") == string::npos) list.push_back(&m);
    if (list.empty()) return;  // (nothing of it begins like that: the words would only mislead)
    // those that begin exactly like what was typed first; else as the resolver ordered them
    std::stable_sort(list.begin(), list.end(), [&](auto* a, auto* b) { return starts(a->name, true) > starts(b->name, true); });
    if (list.size() > 300) list.resize(300);
    string items;
    for (auto* m : list) {
      if (!items.empty()) items += ' ';
      items += m->name + "?" + std::to_string(ImageFor(lang::index::SymKind(m->kind, m->flags)));
    }
    RegisterSuggestImages(sci, dpi);
    sci(SCI_AUTOCSETORDER, SC_ORDER_CUSTOM);
    lastSuggest_ = "members " + items;
    sci.S(SCI_AUTOCSHOW, pos - ws, items.c_str());
    SigMoved();
  });
}

void EditorGroup::SuggestWords(bool manual) {
  Doc* d = attached_;
  if (!d) return;
  sptr_t len = sci(SCI_GETLENGTH);
  sptr_t pos = sci(SCI_GETCURRENTPOS);
  sptr_t ws = sci(SCI_WORDSTARTPOSITION, pos, 1), we = sci(SCI_WORDENDPOSITION, pos, 1);
  int minChars = std::max(1, settings::GetInt(L"editor", L"suggestMinChars", 2));
  if (!manual && pos - ws < minChars) return;
  if (pos - ws > 0 && isdigit((int)sci(SCI_GETCHARAT, ws))) return;
  if (!manual && pos > 0 && !d->plain && d->lang && d->lang->lexer) {  // not inside comments and strings
    int st = (int)sci(SCI_GETSTYLEINDEXAT, pos - 1);
    if (st < 0 || st >= 256 || !identStyles_[st]) return;
  }
  string prefix = sci.Text(ws, pos), whole = sci.Text(ws, we);
  const wchar_t* lid = d->lang ? d->lang->id : L"";
  bool dollar = !wcscmp(lid, L"javascript") || !wcscmp(lid, L"typescript") || !wcscmp(lid, L"php") ||
                !wcscmp(lid, L"powershell") || !wcscmp(lid, L"shellscript") || !wcscmp(lid, L"perl");
  // words of the document with their counts (cached per document version)
  if (!d->words || d->wordsVersion != d->version) {
    auto counts = std::make_shared<std::unordered_map<string, int>>();
    const char* p = (const char*)sci(SCI_GETCHARACTERPOINTER);
    for (sptr_t i = 0; i < len;) {
      unsigned char c = (unsigned char)p[i];
      if (!WordByte(c, dollar) || isdigit(c)) {
        i++;
        continue;
      }
      sptr_t s = i;
      while (i < len && WordByte((unsigned char)p[i], dollar)) i++;
      if (i - s >= 2 && i - s <= 80) (*counts)[string(p + s, i - s)]++;
    }
    d->words = counts;
    d->wordsVersion = d->version;
  }
  auto lowerPrefix = [](const string& w, const string& pre) {
    if (w.size() < pre.size()) return false;
    for (size_t i = 0; i < pre.size(); i++)
      if (tolower((unsigned char)w[i]) != tolower((unsigned char)pre[i])) return false;
    return true;
  };
  struct Cand {
    string text;
    int img;
    int rank;
  };
  std::unordered_map<string, Cand> cands;
  auto add = [&](const string& w, int img, int rank) {
    if (w.empty() || w == whole || !lowerPrefix(w, prefix)) return;
    if (w.find_first_of(" ?\t") != string::npos) return;
    auto it = cands.find(w);
    if (it == cands.end()) cands.emplace(w, Cand{w, img, rank});
    else if (rank > it->second.rank) it->second.img = img, it->second.rank = rank;
  };
  if (const sym::DocSymbols* syms = EnsureSyms(d)) {
    for (auto& s : syms->syms) {
      if (s.local && !(s.pos <= pos && (s.scopeEnd < 0 || pos < s.scopeEnd))) continue;
      add(s.name, ImageFor(s.kind), s.local ? 40 : 30);
    }
  }
  for (auto& [w, n] : *d->words) {
    if (w == whole && n <= 1) continue;
    add(w, kImgWord, 10 + std::min(n, 9));
  }
  if (d->lang && d->lang->kw[0]) {  // the first keyword list holds the language keywords
    std::string_view all = d->lang->kw[0];
    for (size_t s = 0; s < all.size();) {
      size_t e = all.find(' ', s);
      if (e == std::string_view::npos) e = all.size();
      if (e > s) add(string(all.substr(s, e - s)), kImgKeyword, 20);
      s = e + 1;
    }
  }
  if (prefix.size() >= 2 && sym::Supported(d->lang))  // workspace symbols: the names that would be listed first
    for (auto& h : lang::index::Current()->Prefix(prefix, 400)) add(h.name, ImageFor(h.Best()), 15);
  if (cands.empty()) {
    if (sci(SCI_AUTOCACTIVE)) sci(SCI_AUTOCCANCEL);
    return;
  }
  std::vector<Cand> list;
  list.reserve(cands.size());
  for (auto& kv : cands) list.push_back(std::move(kv.second));
  // exact-case prefix matches first, then rank, then shorter, then alphabetical
  std::sort(list.begin(), list.end(), [&](const Cand& a, const Cand& b) {
    bool ea = a.text.compare(0, prefix.size(), prefix) == 0, eb = b.text.compare(0, prefix.size(), prefix) == 0;
    if (ea != eb) return ea;
    if (a.rank != b.rank) return a.rank > b.rank;
    auto ca = d->words->find(a.text), cb = d->words->find(b.text);
    int na = ca == d->words->end() ? 0 : ca->second, nb = cb == d->words->end() ? 0 : cb->second;
    if (na != nb) return na > nb;  // used more often in this file
    if (a.text.size() != b.text.size()) return a.text.size() < b.text.size();
    return a.text < b.text;
  });
  if (list.size() > 300) list.resize(300);
  string items;
  for (auto& c : list) {
    if (!items.empty()) items += ' ';
    items += c.text + "?" + std::to_string(c.img);
  }
  RegisterSuggestImages(sci, dpi);
  sci(SCI_AUTOCSETORDER, SC_ORDER_CUSTOM);
  lastSuggest_ = "words " + items;
  sci.S(SCI_AUTOCSHOW, pos - ws, items.c_str());
  SigMoved();
}

wstring EditorGroup::TestSuggest() {
  string s = lastSuggest_.size() > 600 ? lastSuggest_.substr(0, 600) + "..." : lastSuggest_;
  return Format(L"active=%d ", (int)sci(SCI_AUTOCACTIVE)) + Widen(s);
}

// ---------------------------------------------------------------- change markers (git quick diff)
static DWORD g_gitBaseTestDelay = 0;  // ms (test hook git.basedelay)

void EditorGroup::RefreshGitBase(Doc* d) {
  if (!d || d->path.empty() || d->kind != DocKind::Text || d->binary) return;
  if (d->gitBaseState == 1) return void(d->gitBaseAgain = true);  // (what is being read may be from before this change)
  if (!g_wb->GitKnown()) return;  // the state of the repositories is still being read: called again when it is there
  auto refreshViews = [](Doc* doc) {
    for (int g = 0; g < g_wb->GroupCount(); g++)
      if (g_wb->Group(g)->attached_ == doc) g_wb->Group(g)->UpdateChangeMarkers();
    for (int g = 0; g < g_wb->GroupCount(); g++) g_wb->Group(g)->GitBaseArrived(doc);
  };
  auto st = git::RepoFor(d->path);
  wchar_t deco = git::DecoFor(d->path);
  if (!settings::GetBool(L"scm", L"diffDecorations", true) || !st->repo || deco == L'U' || deco == L'!') {
    d->gitBaseState = 3;
    d->gitBase.clear();
    refreshViews(d);
    return;
  }
  wstring rel = PathRel(d->path, st->top);
  std::replace(rel.begin(), rel.end(), L'\\', L'/');
  d->gitBaseState = 1;
  std::weak_ptr<Doc> wd = g_wb->Share(d);
  auto done = [wd, refreshViews](const ProcResult& r) {
    DocPtr dp = wd.lock();
    if (!dp) return;
    if (std::exchange(dp->gitBaseAgain, false)) {
      dp->gitBaseState = 0;
      return g_wb->Group(0)->RefreshGitBase(dp.get());
    }
    if (r.ok()) {
      dp->gitBase = ToUtf8(r.out.data(), r.out.size(), dp->fmt);
      dp->gitBaseState = 2;
    } else {
      dp->gitBase.clear();
      dp->gitBaseState = 3;
    }
    refreshViews(dp.get());
  };
  GitAsync(st->top, L"show " + QuoteArg(L":" + rel), [done](ProcResult r) {
    if (!g_gitBaseTestDelay) return done(r);
    StartJob([done, r, ms = g_gitBaseTestDelay] {
      Sleep(ms);
      RunOnUI([done, r] { done(r); });
    }, kNoMemQuiet);
  });
}

// The comparison with the index counts lines as git does, each ended by \n; the editor also ends one at a \r that no \n
// follows. Without such a \r both count the same and nothing is looked up.
struct GitLines {
  const Sci& sci;
  int count = 0;
  std::vector<sptr_t> starts;  // of git's lines, when the counts differ
  explicit GitLines(const Sci& s) : sci(s) {
    const char* p = (const char*)sci(SCI_GETCHARACTERPOINTER);
    std::string_view text(p, p ? (size_t)sci(SCI_GETLENGTH) : 0);
    count = 1 + (int)std::count(text.begin(), text.end(), '\n');
    if (count == (int)sci(SCI_GETLINECOUNT)) return;
    starts.push_back(0);
    for (size_t i = 0; (i = text.find('\n', i)) != text.npos;) starts.push_back((sptr_t)++i);
  }
  // the editor's first line of git's line (count: the line after the last)
  sptr_t ToEditor(int line) const {
    return starts.empty() ? line : line < count ? sci(SCI_LINEFROMPOSITION, starts[line]) : sci(SCI_GETLINECOUNT);
  }
  int FromEditor(sptr_t line) const {
    if (starts.empty()) return (int)line;
    return (int)(std::upper_bound(starts.begin(), starts.end(), sci(SCI_POSITIONFROMLINE, line)) - starts.begin()) - 1;
  }
};

static std::vector<linediff::Hunk> ChangeHunks(Sci& sci, Doc* d) {
  if (!d || d->gitBaseState != 2) return {};
  sptr_t len = sci(SCI_GETLENGTH);
  if (len > kSymsLimit) return {};
  std::string_view cur((const char*)sci(SCI_GETCHARACTERPOINTER), (size_t)len);
  return linediff::Hunks(linediff::SplitLines(d->gitBase), linediff::SplitLines(cur), 1000);
}

// The line a change is reached at: its first line, or the line after a pure deletion.
static sptr_t HunkLine(const GitLines& g, const linediff::Hunk& h) {
  return std::clamp<sptr_t>(g.ToEditor(h.b0), 0, g.sci(SCI_GETLINECOUNT) - 1);
}

void EditorGroup::ClearChangePeek() {
  if (peekLine_ < 0) return;
  peekLine_ = -1;
  sci(SCI_ANNOTATIONCLEARALL);
}

void EditorGroup::GoToChange(int dir) {
  Doc* d = attached_;
  if (!d || d != Current()) return;
  if (!GitBaseReady(dir > 0 ? GitAct::NextChange : GitAct::PrevChange)) return;
  auto hunks = ChangeHunks(sci, d);
  if (hunks.empty()) {
    g_wb->Notify(L"此文件没有未提交的更改。");
    return;
  }
  sptr_t line = sci(SCI_LINEFROMPOSITION, sci(SCI_GETCURRENTPOS));
  int n = (int)hunks.size(), pick = -1;
  const GitLines gl(sci);
  if (dir > 0) {
    for (int i = 0; i < n && pick < 0; i++)
      if (HunkLine(gl, hunks[i]) > line) pick = i;
    if (pick < 0) pick = 0;
  } else {
    for (int i = n - 1; i >= 0 && pick < 0; i--)
      if (HunkLine(gl, hunks[i]) < line) pick = i;
    if (pick < 0) pick = n - 1;
  }
  const auto& h = hunks[pick];
  g_wb->PushNav();
  ClearChangePeek();
  sptr_t at = HunkLine(gl, h);
  sci(SCI_ENSUREVISIBLE, at);
  sci(SCI_GOTOLINE, at);
  // the lines this change replaced, shown below it
  if (h.a1 > h.a0) {
    auto base = linediff::SplitLines(d->gitBase);
    string text;
    for (int i = h.a0; i < h.a1 && i < (int)base.size(); i++) {
      if (i > h.a0) text += "\n";
      if (i - h.a0 >= 40) {
        text += Narrow(Format(L"… 还有 %d 行", h.a1 - i));
        break;
      }
      text += base[i].empty() ? std::string_view(" ") : base[i];
    }
    sptr_t under = h.b1 > h.b0 ? std::min<sptr_t>(gl.ToEditor(h.b1) - 1, sci(SCI_GETLINECOUNT) - 1) : std::max<sptr_t>(at - 1, 0);
    const int kPeekStyle = 250;
    sci(SCI_STYLESETFORE, kPeekStyle, CR(g_theme.synDiffDel));
    sci(SCI_STYLESETBACK, kPeekStyle, CR(g_theme.edDeletedBg));
    sci(SCI_ANNOTATIONSETTEXT, under, (sptr_t)text.c_str());
    sci(SCI_ANNOTATIONSETSTYLE, under, kPeekStyle);
    sci(SCI_ANNOTATIONSETVISIBLE, ANNOTATION_STANDARD);
  }
  peekLine_ = at;
  sci(SCI_SCROLLCARET);
  g_wb->Notify(Format(L"更改 %d / %d", pick + 1, n));
  FocusEditor();
}

bool EditorGroup::OnChange() const {
  if (!attached_ || attached_ != Current() || (attached_->gitBaseState != 2 && attached_->gitBaseState != 1)) return false;
  sptr_t line = sci(SCI_LINEFROMPOSITION, sci(SCI_GETCURRENTPOS));
  return (sci(SCI_MARKERGET, line) & ((1 << 20) | (1 << 21) | (1 << 22))) != 0;
}

void EditorGroup::RevertChange() {
  Doc* d = attached_;
  if (!d || d != Current() || sci(SCI_GETREADONLY) || !GitBaseReady(GitAct::RevertChange)) return;
  auto hunks = ChangeHunks(sci, d);
  const GitLines gl(sci);
  sptr_t edLine = sci(SCI_LINEFROMPOSITION, sci(SCI_GETCURRENTPOS)), line = gl.FromEditor(edLine), lines = gl.count;
  const linediff::Hunk* h = nullptr;
  for (auto& x : hunks)
    if (x.b1 > x.b0 ? (line >= x.b0 && line < x.b1) : edLine == HunkLine(gl, x)) h = &x;
  if (!h) {
    g_wb->Notify(L"光标所在行没有更改。");
    return;
  }
  auto base = linediff::SplitLines(d->gitBase);
  const char* eol = sci(SCI_GETEOLMODE) == SC_EOL_CRLF ? "\r\n" : "\n";  // (a \r alone ends no line of git's)
  string text;
  for (int i = h->a0; i < h->a1; i++) {
    if (i > h->a0) text += eol;
    text += base[i];
  }
  sptr_t from, to;
  if (h->b1 < lines) {  // whole lines, each with its line end
    from = sci(SCI_POSITIONFROMLINE, gl.ToEditor(h->b0));
    to = sci(SCI_POSITIONFROMLINE, gl.ToEditor(h->b1));
    if (h->a1 > h->a0) text += eol;
  } else {  // reaches the last line, which has no line end
    to = sci(SCI_GETLENGTH);
    if (h->b0 >= lines) {
      from = to;
      text = eol + text;
    } else if (h->a1 == h->a0 && h->b0 > 0) from = sci(SCI_GETLINEENDPOSITION, gl.ToEditor(h->b0) - 1);
    else from = sci(SCI_POSITIONFROMLINE, gl.ToEditor(h->b0));
  }
  ClearChangePeek();
  sci(SCI_BEGINUNDOACTION);
  sci(SCI_SETTARGETRANGE, from, to);
  sci(SCI_REPLACETARGET, text.size(), (sptr_t)text.data());
  sci(SCI_ENDUNDOACTION);
  sci(SCI_GOTOPOS, from);
  UpdateChangeMarkers();
}

// ---------------------------------------------------------------- selected lines against the index
std::vector<hunk::Block> EditorGroup::ChangePicks(bool whole, bool* hasSel) const {
  Doc* d = attached_;
  if (hasSel) *hasSel = false;
  if (!d || d != Current() || d->gitBaseState != 2) return {};
  sptr_t len = sci(SCI_GETLENGTH);
  if (len > kSymsLimit) return {};
  std::string_view cur((const char*)sci(SCI_GETCHARACTERPOINTER), (size_t)len);
  // lines counted as the comparisons count them (no empty line after a final line break): the line numbers are the
  // editor's, the blocks index the stored files' lines
  auto hunks = linediff::Hunks(hunk::TextLines(d->gitBase), hunk::TextLines(cur), 1000);
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND), caret = sci(SCI_GETCURRENTPOS);
  int first, last;
  if (whole || a == b) {
    first = last = (int)sci(SCI_LINEFROMPOSITION, caret);
  } else {
    first = (int)sci(SCI_LINEFROMPOSITION, a);
    last = (int)sci(SCI_LINEFROMPOSITION, b);
    if (last > first && b == sci(SCI_POSITIONFROMLINE, last)) last--;  // ends at the start of a line
    if (hasSel) *hasSel = true;
  }
  const GitLines gl(sci);
  return hunk::PickEditorLines(hunks, gl.count, gl.FromEditor(first), gl.FromEditor(last), whole);
}

static bool g_stageLinesBusy = false;  // an editor staging runs in the background

void EditorGroup::StageChangeLines(bool whole) {
  Doc* d = attached_;
  if (!d || d != Current()) return;
  if (!GitBaseReady(whole ? GitAct::StageChange : GitAct::StageLines)) return;
  if (g_stageLinesBusy) return g_wb->Notify(L"上一个暂存操作仍在进行，请稍候。");
  bool sel = false;
  std::vector<hunk::Block> picks = ChangePicks(whole, &sel);
  if (picks.empty()) return g_wb->Notify(sel ? L"选中的内容里没有更改。" : L"光标所在行没有更改。");
  // what is staged comes from the file on disk: with unsaved edits the markers show something else
  if (d->dirty)
    return g_wb->Notify(L"\"" + d->title + L"\" 有未保存的更改。暂存使用磁盘上的文件内容，请先保存文件再暂存。", 1);
  auto st = git::RepoFor(d->path);
  if (!st->repo) return g_wb->Notify(L"找不到此文件所在的 Git 仓库。", 2);
  hunk::Request q;
  q.op = hunk::Op::Stage;
  q.path = d->path;
  q.top = st->top;
  q.left = d->gitBase;  // what the markers compare with; the worker checks the index still holds it
  sptr_t len = sci(SCI_GETLENGTH);
  q.right.assign((const char*)sci(SCI_GETCHARACTERPOINTER), (size_t)len);  // and that the file still holds this
  q.fmt = d->fmt;  // both decoded the way the editor decodes the file
  int added = 0, removed = 0;
  for (auto& b : picks)
    for (auto& r : b.rows) added += r.r >= 0 && r.selR, removed += r.l >= 0 && r.selL;
  q.lines = std::move(picks);
  g_stageLinesBusy = true;
  StartJob([q = std::move(q), added, removed, wd = std::weak_ptr<Doc>(g_wb->Share(d))] {
    auto res = std::make_shared<hunk::Result>(hunk::Apply(q));
    RunOnUI([res, added, removed, wd] {
      g_stageLinesBusy = false;
      if (!g_wb) return;
      // (at once, not only when git's new state is there: the next lines staged compare with the index as it is now)
      if (DocPtr dp = wd.lock()) g_wb->Group(0)->RefreshGitBase(dp.get());
      // the index changed (or the markers are stale): comparisons and markers are refreshed either way
      g_wb->RefreshCompares(nullptr);
      git::Refresh(g_wb->root);
      if (res->status == hunk::Result::Stale)
        g_wb->Notify(L"文件或暂存区已被更改，未执行任何操作。更改标记将刷新，请重新检查后再试。", 1);
      else if (res->status != hunk::Result::Ok)
        g_wb->Notify(res->message, 2);
      else
        g_wb->Notify(added && removed ? Format(L"已暂存：%d 行新增，%d 行删除。", added, removed)
                     : added          ? Format(L"已暂存 %d 行新增的内容。", added)
                                      : Format(L"已暂存 %d 行删除。", removed));
    });
  }, [] {
    g_stageLinesBusy = false;
    TellNoMemory(L"无法暂存");
    git::Refresh(g_wb->root);
  });
}

void EditorGroup::RevertChangeLines() {
  Doc* d = attached_;
  if (!d || d != Current()) return;
  if (sci(SCI_GETREADONLY)) return g_wb->Notify(L"文档是只读的。");
  if (!GitBaseReady(GitAct::RevertLines)) return;
  bool sel = false;
  std::vector<hunk::Block> picks = ChangePicks(false, &sel);
  if (picks.empty()) return g_wb->Notify(sel ? L"选中的内容里没有更改。" : L"光标所在行没有更改。");
  sptr_t len = sci(SCI_GETLENGTH);
  string cur((const char*)sci(SCI_GETCHARACTERPOINTER), (size_t)len), next;
  hunk::Lines T = hunk::SplitRaw(cur), S = hunk::SplitRaw(d->gitBase);
  T.bom.clear(), S.bom.clear();  // the buffer holds text only
  if (!hunk::SpliceRows(T, S, picks, false, next)) return g_wb->Notify(L"无法还原选中的行：更改标记已过期，请稍后再试。", 1);
  // replace only what differs, whole lines (never inside a character)
  size_t p = 0, n = std::min(cur.size(), next.size());
  while (p < n && cur[p] == next[p]) p++;
  while (p > 0 && cur[p - 1] != '\n') p--;
  size_t s = 0;
  while (s < n - p && cur[cur.size() - 1 - s] == next[next.size() - 1 - s]) s++;
  while (s > 0 && s < cur.size() && cur[cur.size() - s - 1] != '\n') s--;
  if (p == cur.size() - s && p == next.size() - s) return;
  ClearChangePeek();
  sci(SCI_BEGINUNDOACTION);
  sci(SCI_SETTARGETRANGE, p, cur.size() - s);
  sci(SCI_REPLACETARGET, next.size() - s - p, (sptr_t)(next.data() + p));
  sci(SCI_ENDUNDOACTION);
  sci(SCI_GOTOPOS, p);
  UpdateChangeMarkers();
}

wstring EditorGroup::GitRemote(const wstring& op, const wstring& arg) {
  Doc* d = attached_;
  if (op == L"git.selftest") return hunk::SelfTest();
  if (!d || d != Current() || d->kind != DocKind::Text) return L"error: no text editor";
  auto p = Split(arg, L' ');
  if (op == L"git.select") {  // git.select <line0> <line1>: whole lines (1-based); line1 0: the caret at line0
    if (p.size() < 2) return L"error: git.select <line0> <line1>";
    sptr_t lines = sci(SCI_GETLINECOUNT);
    sptr_t l0 = std::clamp<sptr_t>(_wtoi(p[0].c_str()) - 1, 0, lines - 1), l1 = _wtoi(p[1].c_str()) - 1;
    sptr_t a = sci(SCI_POSITIONFROMLINE, l0);
    if (l1 < 0) sci(SCI_SETSEL, a, a);
    else sci(SCI_SETSEL, a, sci(SCI_GETLINEENDPOSITION, std::clamp<sptr_t>(l1, l0, lines - 1)));
    return Format(L"sel=%lld-%lld", (long long)sci(SCI_GETSELECTIONSTART), (long long)sci(SCI_GETSELECTIONEND));
  }
  if (op == L"git.picked") {  // git.picked [whole]: the changed lines the actions would take
    bool sel = false;
    auto picks = ChangePicks(arg == L"whole", &sel);
    wstring s = Format(L"base=%d dirty=%d busy=%d sel=%d onChange=%d blocks=%d", d->gitBaseState, d->dirty,
                       g_stageLinesBusy, sel, OnChange(), (int)picks.size());
    for (auto& b : picks) {
      s += Format(L" [a=%d-%d b=%d-%d", b.a0, b.a1, b.b0, b.b1);
      for (auto& r : b.rows) s += Format(L" %d%s/%d%s", r.l, r.selL ? L"*" : L"", r.r, r.selR ? L"*" : L"");
      s += L"]";
    }
    return s;
  }
  if (op == L"git.stagelines" || op == L"git.stagechange") {
    StageChangeLines(op == L"git.stagechange");
    return Format(L"ok busy=%d", g_stageLinesBusy);
  }
  if (op == L"git.revertlines") {
    RevertChangeLines();
    return Format(L"ok dirty=%d", d->dirty);
  }
  // git.reload [<action> [edit|move]]: reads the index version again and asks for the action in the same moment; then
  // types a character or moves the caret to the first line
  if (op == L"git.reload") {
    static const std::pair<const wchar_t*, GitAct> kActs[] = {
        {L"stagelines", GitAct::StageLines}, {L"stagechange", GitAct::StageChange}, {L"revertlines", GitAct::RevertLines},
        {L"revert", GitAct::RevertChange},   {L"next", GitAct::NextChange},         {L"prev", GitAct::PrevChange}};
    RefreshGitBase(d);
    for (auto& [name, act] : kActs)
      if (p[0] == name) RunGitAct(act);
    if (p.size() > 1 && p[1] == L"edit") sci.S(SCI_APPENDTEXT, 1, "x");
    if (p.size() > 1 && p[1] == L"move") sci(SCI_GOTOPOS, 0);
    return Format(L"ok base=%d waiting=%d", d->gitBaseState, gitWait_.act != GitAct::None);
  }
  if (op == L"git.basedelay") {  // git.basedelay <ms>: the index version takes that much longer to read
    g_gitBaseTestDelay = (DWORD)std::clamp(_wtoi(arg.c_str()), 0, 10000);
    return L"ok";
  }
  if (op == L"git.markers") {  // the lines with change markers: + added, ~ modified, - removed before / at the end
    wstring s;
    for (sptr_t l = 0; (l = sci(SCI_MARKERNEXT, l, (1 << 20) | (1 << 21) | (1 << 22))) >= 0; l++) {
      int m = (int)sci(SCI_MARKERGET, l);
      s += Format(L"%d%s%s%s ", (int)l + 1, m & (1 << 20) ? L"+" : L"", m & (1 << 21) ? L"~" : L"", m & (1 << 22) ? L"-" : L"");
    }
    return s.empty() ? L"none" : s;
  }
  return L"error: unknown git op " + op;
}

bool EditorGroup::SelectionLines(int& first, int& last) const {
  Doc* d = Current();
  if (!d || attached_ != d || d->kind != DocKind::Text) return false;
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  first = (int)sci(SCI_LINEFROMPOSITION, a) + 1;
  last = (int)sci(SCI_LINEFROMPOSITION, b) + 1;
  if (last > first && b == sci(SCI_POSITIONFROMLINE, last - 1)) last--;  // ends at the start of a line
  return a != b;
}

wstring EditorGroup::SelectedText() const {
  Doc* d = Current();
  if (DiffActive()) return diff->SelectedText();
  if (PdfActive()) return pdf->SelectedText();
  if (!d || attached_ != d) return {};
  sptr_t a = sci(SCI_GETSELECTIONSTART), b = sci(SCI_GETSELECTIONEND);
  return a != b ? Widen(sci.Text(a, b)) : L"";
}

void EditorGroup::UpdateChangeMarkers() {
  ClearChangePeek();
  Doc* d = attached_;
  if (d && d->gitBaseState == 1) return;  // being read again: the markers stay until it is there
  for (int m = 20; m <= 22; m++) sci(SCI_MARKERDELETEALL, m);
  if (!d || d->gitBaseState != 2) return;
  sptr_t len = sci(SCI_GETLENGTH);
  if (len > kSymsLimit) return;
  std::string_view cur((const char*)sci(SCI_GETCHARACTERPOINTER), (size_t)len);
  auto r = linediff::Diff(linediff::SplitLines(d->gitBase), linediff::SplitLines(cur), 1000);
  const GitLines gl(sci);
  for (size_t i = 0; i < r.lines.size(); i++)
    if (r.lines[i] != linediff::Mark::None)
      for (sptr_t l = gl.ToEditor((int)i), e = gl.ToEditor((int)i + 1); l < e; l++)
        sci(SCI_MARKERADD, l, r.lines[i] == linediff::Mark::Added ? 20 : 21);
  sptr_t lines = sci(SCI_GETLINECOUNT);
  for (int at : r.deletedAt) sci(SCI_MARKERADD, std::clamp<sptr_t>(gl.ToEditor(at), 0, lines - 1), 22);
}

// ---------------------------------------------------------------- merge conflicts
// Inline actions shown after each <<<<<<< line (an end-of-line annotation: drawn by Scintilla, never part
// of the text). Hit-testing measures the same strings with the same style.
// A compact form is used for a block whose full form would not fit in the view's width (the annotation is
// never wrapped); the text in the document tells the hit-testing which form a block shows.
static const char* const kConflictActs[3][4] = {{"采用当前更改", "采用传入更改", "保留双方更改", "比较更改"},
                                                {"采用当前", "采用传入", "保留双方", "比较"},
                                                {"当前", "传入", "双方", "比较"}};
static const char* const kConflictSep[3] = {"  |  ", " | ", " | "};
constexpr int kConflictForms = 3;
constexpr int kConflictActCount = 4;
static std::unordered_set<intptr_t> g_conflictDecorated;  // documents (sdoc) carrying conflict decorations

static string ConflictActText(int form) {
  string s;
  for (int i = 0; i < kConflictActCount; i++) {
    if (i) s += kConflictSep[form];
    s += kConflictActs[form][i];
  }
  return s;
}

// x where Scintilla draws the end-of-line annotation of `line` (line end + STYLE_DEFAULT's average char width)
static double EolAnnotationX(const Sci& sci, sptr_t line) {
  static const char kAlpha[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
  double ave = (double)sci(SCI_TEXTWIDTH, STYLE_DEFAULT, (sptr_t)kAlpha) / 52.0;
  return (double)sci(SCI_POINTXFROMPOSITION, 0, sci(SCI_GETLINEENDPOSITION, line)) + ave;
}

// Form (0 full .. 2 shortest) of the actions on block line `line`: the longest that fits this view's width;
// -1 when unknown (no window size yet).
static int ConflictActForm(const Sci& sci, sptr_t line) {
  RECT cl;
  GetClientRect(sci.hwnd, &cl);
  if (cl.right <= 0) return -1;
  double x = EolAnnotationX(sci, line) + (double)sci(SCI_GETXOFFSET);
  for (int f = 0; f < kConflictForms - 1; f++) {
    string t = ConflictActText(f);
    if (x + (double)sci(SCI_TEXTWIDTH, kStyleConflictAct, (sptr_t)t.c_str()) <= cl.right - 4) return f;
  }
  return kConflictForms - 1;
}

// The form the document currently shows on `line`, -1 none
static int ConflictActShown(const Sci& sci, sptr_t line) {
  sptr_t n = sci(SCI_EOLANNOTATIONGETTEXT, line, 0);
  if (n <= 0) return -1;
  string t((size_t)n, 0);
  sci(SCI_EOLANNOTATIONGETTEXT, line, (sptr_t)t.data());
  for (int f = 0; f < kConflictForms; f++)
    if (t == ConflictActText(f)) return f;
  return -1;
}

// After a size / zoom / wrap change: switches blocks between the full and the compact actions.
void EditorGroup::UpdateConflictActions() {
  if (conflicts_.empty() || !attached_) return;
  for (auto& b : conflicts_) {
    int want = ConflictActForm(sci, b.start), shown = ConflictActShown(sci, b.start);
    if (want >= 0 && shown >= 0 && want != shown) {
      string t = ConflictActText(want);
      sci(SCI_EOLANNOTATIONSETTEXT, b.start, (sptr_t)t.c_str());
      sci(SCI_EOLANNOTATIONSETSTYLE, b.start, kStyleConflictAct);
    }
  }
}

static uint32_t Blend(uint32_t bg, uint32_t c, int alpha) {
  auto ch = [&](int sh) {
    int a = (bg >> sh) & 255, b = (c >> sh) & 255;
    return (uint32_t)((a * (255 - alpha) + b * alpha + 127) / 255) << sh;
  };
  return ch(16) | ch(8) | ch(0);
}

// Colors (both themes): current = teal, incoming = blue, base = grey; headers stronger than the bodies.
constexpr uint32_t kConflictCurRgb = 0x40C8AE, kConflictIncRgb = 0x40A6FF, kConflictBaseRgb = 0x808080;
static int ConflictBodyAlpha() { return g_theme.dark ? 0x2C : 0x30; }
static int ConflictHeadAlpha() { return g_theme.dark ? 0x60 : 0x66; }

void EditorGroup::SetupConflictStyles() {
  const Theme& t = g_theme;
  auto bg = [&](int m, uint32_t rgb, int alpha) {
    sci(SCI_MARKERDEFINE, m, SC_MARK_BACKGROUND);
    sci(SCI_MARKERSETBACK, m, CR(rgb));
    sci(SCI_MARKERSETALPHA, m, alpha);  // (the translucent drawing uses this alpha, not the colour's)
    sci(SCI_MARKERSETLAYER, m, SC_LAYER_UNDER_TEXT);
  };
  bg(kMkCurHdr, kConflictCurRgb, ConflictHeadAlpha());
  bg(kMkCur, kConflictCurRgb, ConflictBodyAlpha());
  bg(kMkBase, kConflictBaseRgb, t.dark ? 0x22 : 0x1C);
  bg(kMkInc, kConflictIncRgb, ConflictBodyAlpha());
  bg(kMkIncHdr, kConflictIncRgb, ConflictHeadAlpha());
  // marker lines and the common-ancestor lines: muted text
  sci(SCI_INDICSETSTYLE, kIndConflict, INDIC_TEXTFORE);
  sci(SCI_INDICSETFORE, kIndConflict, CR(t.dark ? 0x8B949E : 0x6E7781));
  // inline actions (same font as the text: the line height must not change) on the <<<<<<< line, whose
  // background they take as an opaque fill
  sci(SCI_STYLESETFORE, kStyleConflictAct, CR(t.dark ? 0x9CDCFE : 0x005FB8));
  sci(SCI_STYLESETBACK, kStyleConflictAct, CR(Blend(t.edBg, kConflictCurRgb, ConflictHeadAlpha())));
  sci(SCI_STYLESETFORE, kStyleConflictLabel, CR(t.dark ? 0x8B949E : 0x6E7781));
  sci(SCI_STYLESETBACK, kStyleConflictLabel, CR(Blend(t.edBg, kConflictIncRgb, ConflictHeadAlpha())));
}

// Detects the blocks of the attached document and (re)applies their decorations, which live in the
// document (shared by every view showing it); the looks come from each view's SetupConflictStyles.
void EditorGroup::ScanConflicts() {
  KillTimer(hwnd, TIMER_CONFLICT);
  conflictScanDue_ = false;
  Doc* d = attached_;
  std::vector<conflict::Block> blocks;
  bool editable = d && d->kind == DocKind::Text && !d->binary && !d->readOnly && !sci(SCI_GETREADONLY);
  if (editable)
    blocks = conflict::Scan(std::string_view((const char*)sci(SCI_GETCHARACTERPOINTER), (size_t)sci(SCI_GETLENGTH)));
  bool changed = blocks != conflicts_;
  conflicts_ = std::move(blocks);
  if (changed) conflictHover_ = -1;
  if (d && d->sdoc && (!conflicts_.empty() || g_conflictDecorated.count(d->sdoc))) {
    // markers (whole lines)
    for (int m = kMkCurHdr; m <= kMkIncHdr; m++) sci(SCI_MARKERDELETEALL, m);
    sptr_t len = sci(SCI_GETLENGTH);
    sci(SCI_SETINDICATORCURRENT, kIndConflict);
    sci(SCI_INDICATORCLEARRANGE, 0, len);
    sci(SCI_EOLANNOTATIONCLEARALL);
    if (!conflicts_.empty()) {
      string acts[kConflictForms] = {ConflictActText(0), ConflictActText(1), ConflictActText(2)};
      static const string kIncLabel = "传入的更改";
      auto mute = [&](size_t a, size_t b) {
        if (b > a) sci(SCI_INDICATORFILLRANGE, a, b - a);
      };
      for (auto& b : conflicts_) {
        sci(SCI_MARKERADD, b.start, kMkCurHdr);
        int oursEnd = b.base >= 0 ? b.base : b.sep;
        for (int l = b.start + 1; l < oursEnd; l++) sci(SCI_MARKERADD, l, kMkCur);
        if (b.base >= 0)
          for (int l = b.base; l < b.sep; l++) sci(SCI_MARKERADD, l, kMkBase);
        for (int l = b.sep + 1; l < b.end; l++) sci(SCI_MARKERADD, l, kMkInc);
        sci(SCI_MARKERADD, b.end, kMkIncHdr);
        mute(b.startPos, b.oursPos);
        mute(b.basePos, b.theirsPos);  // ||||||| + base lines (if any) and =======
        mute(b.endPos, b.afterPos);
        sci(SCI_EOLANNOTATIONSETTEXT, b.start, (sptr_t)acts[std::max(0, ConflictActForm(sci, b.start))].c_str());
        sci(SCI_EOLANNOTATIONSETSTYLE, b.start, kStyleConflictAct);
        sci(SCI_EOLANNOTATIONSETTEXT, b.end, (sptr_t)kIncLabel.c_str());
        sci(SCI_EOLANNOTATIONSETSTYLE, b.end, kStyleConflictLabel);
      }
      g_conflictDecorated.insert(d->sdoc);
    } else {
      g_conflictDecorated.erase(d->sdoc);
    }
  }
  if (changed && g_wb && g_wb->ActiveGroup() == this) g_wb->UpdateStatus();
}

int EditorGroup::ConflictCount() const {
  if (!attached_ || attached_ != Current()) return 0;
  return (int)conflicts_.size();
}

int EditorGroup::ConflictIndexAtCaret() const {
  if (!ConflictCount()) return -1;
  int line = (int)sci(SCI_LINEFROMPOSITION, sci(SCI_GETCURRENTPOS));
  // blocks are ordered and disjoint: the last one starting at or before the line
  auto it = std::upper_bound(conflicts_.begin(), conflicts_.end(), line,
                             [](int l, const conflict::Block& b) { return l < b.start; });
  if (it == conflicts_.begin()) return -1;
  --it;
  return line <= it->end ? (int)(it - conflicts_.begin()) : -1;
}

bool EditorGroup::ConflictNav(int dir) {
  Doc* d = attached_;
  if (!d || d != Current()) return false;
  ScanConflicts();
  int n = (int)conflicts_.size();
  if (!n) {
    g_wb->Notify(L"此文件中没有合并冲突。");
    return false;
  }
  int line = (int)sci(SCI_LINEFROMPOSITION, sci(SCI_GETCURRENTPOS)), pick = -1;
  if (dir > 0) {
    for (int i = 0; i < n && pick < 0; i++)
      if (conflicts_[i].start > line) pick = i;
    if (pick < 0) pick = 0;
  } else {
    for (int i = n - 1; i >= 0 && pick < 0; i--)
      if (conflicts_[i].start < line) pick = i;
    if (pick < 0) pick = n - 1;
  }
  const auto& b = conflicts_[pick];
  g_wb->PushNav();
  ClearChangePeek();
  for (int l = b.start; l <= b.end; l++) sci(SCI_ENSUREVISIBLE, l);
  sci(SCI_GOTOPOS, (sptr_t)b.startPos);
  // the whole block when it fits, else its start
  sci(SCI_SCROLLRANGE, (sptr_t)b.endPos, (sptr_t)b.startPos);
  FocusEditor();
  return true;
}

bool EditorGroup::ConflictAccept(int which, bool all) {
  if (which < 0 || which > 2) return false;
  if (all && which == 2) return false;
  return ConflictResolve(all ? -1 : -2, which, true);
}

// idx: block index, -1 every block, -2 the block at the caret.
bool EditorGroup::ConflictResolve(int idx, int which, bool notify) {
  Doc* d = attached_;
  if (!d || d != Current()) return false;
  if (d->readOnly || sci(SCI_GETREADONLY)) {
    if (notify) g_wb->Notify(L"文档是只读的。");
    return false;
  }
  ScanConflicts();
  int n = (int)conflicts_.size();
  if (!n) {
    if (notify) g_wb->Notify(L"此文件中没有合并冲突。");
    return false;
  }
  if (idx == -2) {
    idx = ConflictIndexAtCaret();
    if (idx < 0) {
      if (notify) g_wb->Notify(L"光标不在合并冲突中。可用“下一个冲突”跳转到冲突处。");
      return false;
    }
  }
  if (idx >= n) return false;
  struct Edit {
    size_t from, to;
    string with;
  };
  std::vector<Edit> edits;
  {
    std::string_view text((const char*)sci(SCI_GETCHARACTERPOINTER), (size_t)sci(SCI_GETLENGTH));
    for (int i = idx < 0 ? 0 : idx; i < (idx < 0 ? n : idx + 1); i++) {
      const auto& b = conflicts_[i];
      edits.push_back({b.startPos, b.afterPos, conflict::Resolution(text, b, (conflict::Pick)which)});
    }
  }
  // the caret: kept where it was (shifted by the edits before it), at the start of the resolved text when
  // it was inside a block
  sptr_t caret = sci(SCI_GETCURRENTPOS), newCaret = -1;
  if (idx >= 0) {
    newCaret = (sptr_t)edits[0].from;
  } else {
    sptr_t delta = 0;
    for (auto& e : edits) {
      if ((size_t)caret >= e.to) {
        delta += (sptr_t)e.with.size() - (sptr_t)(e.to - e.from);
      } else {
        if ((size_t)caret >= e.from) newCaret = (sptr_t)e.from + delta;
        break;
      }
    }
    if (newCaret < 0) newCaret = caret + delta;
  }
  ClearChangePeek();
  int resolved = (int)edits.size();
  if (edits.size() > 1) {
    // one replacement of the span from the first block to the last (unchanged text between them copied):
    // hundreds of separate replacements are slow (each one is a modification notification and re-layout)
    std::string_view text((const char*)sci(SCI_GETCHARACTERPOINTER), (size_t)sci(SCI_GETLENGTH));
    string all;
    for (size_t i = 0; i < edits.size(); i++) {
      if (i) all += text.substr(edits[i - 1].to, edits[i].from - edits[i - 1].to);
      all += edits[i].with;
    }
    edits = {{edits.front().from, edits.back().to, std::move(all)}};
  }
  // The new text goes in before the old one goes out. Undo runs the steps backwards and leaves the caret where the last
  // one ends: taking the new text out again, that is the start of the conflict, and the next accept finds it. The other
  // way round it would be the end of the text put back, behind the conflict. (Nothing to put in: a line break that goes
  // out again with the old text, for the same step.)
  const auto& e0 = edits[0];
  const string in = e0.with.empty() ? "\n" : e0.with;
  sci(SCI_BEGINUNDOACTION);
  sci(SCI_SETTARGETRANGE, (sptr_t)e0.from, (sptr_t)e0.from);
  sci(SCI_REPLACETARGET, in.size(), (sptr_t)in.data());
  sci(SCI_DELETERANGE, (sptr_t)(e0.from + e0.with.size()), (sptr_t)(e0.to - e0.from + in.size() - e0.with.size()));
  sci(SCI_ENDUNDOACTION);
  sci(SCI_GOTOPOS, std::clamp<sptr_t>(newCaret, 0, sci(SCI_GETLENGTH)));
  ScanConflicts();
  if (notify && idx < 0)
    g_wb->Notify(Format(which == 0 ? L"已在 %d 处冲突中采用当前更改。" : L"已在 %d 处冲突中采用传入更改。", resolved));
  g_wb->UpdateStatus();
  return true;
}

static wstring MarkerLabel(const Sci& s, int line) {
  string t = s.LineText(line);
  return t.size() > 8 ? Trim(Widen(std::string_view(t).substr(8))) : L"";
}

bool EditorGroup::ConflictCompare() {
  Doc* d = attached_;
  if (!d || d != Current()) return false;
  ScanConflicts();
  int i = ConflictIndexAtCaret();
  if (i < 0) {
    g_wb->Notify(conflicts_.empty() ? L"此文件中没有合并冲突。" : L"光标不在合并冲突中。");
    return false;
  }
  const auto& b = conflicts_[i];
  std::string_view text((const char*)sci(SCI_GETCHARACTERPOINTER), (size_t)sci(SCI_GETLENGTH));
  string ours(conflict::Ours(text, b)), theirs(conflict::Theirs(text, b));
  wstring lo = MarkerLabel(sci, b.start), li = MarkerLabel(sci, b.end);
  wstring name = d->path.empty() ? d->title : PathName(d->path);
  wstring left = L"当前更改" + (lo.empty() ? L"" : L" (" + lo + L")");
  wstring right = L"传入的更改" + (li.empty() ? L"" : L" (" + li + L")");
  g_wb->SetActiveGroup(this);
  g_wb->OpenCompare(Format(L"%s: 冲突 %d", name.c_str(), i + 1), ours, theirs, left, right,
                    L"conflict|" + d->DisplayPath(), d->path, true, true);
  return true;
}

bool EditorGroup::ConflictActionRect(int bi, int a, RECT& r) const {
  if (bi < 0 || bi >= (int)conflicts_.size() || a < 0 || a >= kConflictActCount) return false;
  sptr_t line = conflicts_[bi].start;
  if (line >= sci(SCI_GETLINECOUNT) || !sci(SCI_GETLINEVISIBLE, line)) return false;
  int form = ConflictActShown(sci, line);
  if (form < 0) return false;
  double x = EolAnnotationX(sci, line);
  sptr_t le = sci(SCI_GETLINEENDPOSITION, line);
  int y = (int)sci(SCI_POINTYFROMPOSITION, 0, le), h = (int)sci(SCI_TEXTHEIGHT, line);
  string prefix;
  for (int i = 0; i < a; i++) prefix += string(kConflictActs[form][i]) + kConflictSep[form];
  if (!prefix.empty()) x += (double)sci(SCI_TEXTWIDTH, kStyleConflictAct, (sptr_t)prefix.c_str());
  double w = (double)sci(SCI_TEXTWIDTH, kStyleConflictAct, (sptr_t)kConflictActs[form][a]);
  r = {(LONG)std::floor(x), y, (LONG)std::ceil(x + w), y + h};
  // only inside the text area
  RECT cl;
  GetClientRect(sci.hwnd, &cl);
  int textLeft = (int)sci(SCI_GETMARGINLEFT);
  for (int m = 0; m < (int)sci(SCI_GETMARGINS); m++) textLeft += (int)sci(SCI_GETMARGINWIDTHN, m);
  r.left = std::max<LONG>(r.left, textLeft);
  r.right = std::min<LONG>(r.right, cl.right);
  return r.left < r.right && r.top < cl.bottom && r.bottom > 0;
}

int EditorGroup::ConflictActionAt(int x, int y, int* block) const {
  if (conflicts_.empty()) return -1;
  sptr_t pos = sci(SCI_POSITIONFROMPOINT, x, y);
  if (pos < 0) return -1;
  int line = (int)sci(SCI_LINEFROMPOSITION, pos);
  auto it = std::lower_bound(conflicts_.begin(), conflicts_.end(), line,
                             [](const conflict::Block& b, int l) { return b.start < l; });
  if (it == conflicts_.end() || it->start != line) return -1;
  int bi = (int)(it - conflicts_.begin());
  for (int a = 0; a < kConflictActCount; a++) {
    RECT r;
    if (ConflictActionRect(bi, a, r) && x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
      if (block) *block = bi;
      return a;
    }
  }
  return -1;
}

bool EditorGroup::ConflictClick(int x, int y) {
  if (conflictScanDue_) ScanConflicts();  // the annotations moved with their lines; the blocks are re-read
  int bi = -1, a = ConflictActionAt(x, y, &bi);
  if (a < 0) return false;
  conflictHover_ = -1;
  g_wb->SetActiveGroup(this);
  SetFocus(sci.hwnd);
  if (a == 3) {
    sci(SCI_GOTOPOS, (sptr_t)conflicts_[bi].startPos);
    ConflictCompare();
  } else {
    ConflictResolve(bi, a, true);
  }
  return true;
}

wstring EditorGroup::ConflictRemote(const wstring& op, const wstring& arg) {
  Doc* d = Current();
  if (!d || attached_ != d) return L"error: no text document";
  if (conflictScanDue_) ScanConflicts();
  auto pick = [](const wstring& s) {
    return s == L"current" ? 0 : s == L"incoming" ? 1 : s == L"both" ? 2 : s == L"compare" ? 3 : -1;
  };
  auto args = Split(arg, L' ');
  if (op == L"conflict.info") {
    wstring s = Format(L"count=%d at=%d", ConflictCount(), ConflictIndexAtCaret() + 1);
    for (auto& b : conflicts_) {
      s += Format(L" [%d", b.start + 1);
      if (b.base >= 0) s += Format(L" base=%d", b.base + 1);
      s += Format(L" sep=%d end=%d", b.sep + 1, b.end + 1);
      // decorations present: header/body markers and the action annotation
      int mk = (int)sci(SCI_MARKERGET, b.start) | (int)sci(SCI_MARKERGET, b.end);
      if (b.start + 1 < (b.base >= 0 ? b.base : b.sep)) mk |= (int)sci(SCI_MARKERGET, b.start + 1);
      if (b.sep + 1 < b.end) mk |= (int)sci(SCI_MARKERGET, b.end - 1);
      if (b.base >= 0) mk |= (int)sci(SCI_MARKERGET, b.base);
      s += Format(L" deco=%x%s]", (mk & kConflictMarkMask) >> kMkCurHdr,
                  sci(SCI_EOLANNOTATIONGETTEXT, b.start, 0) > 0 ? L"+actions" : L"");
    }
    return s;
  }
  if (op == L"conflict.undo" || op == L"conflict.redo") {  // Ctrl+Z / Ctrl+Y (decorations follow via SCN_MODIFIED)
    sci(op == L"conflict.undo" ? SCI_UNDO : SCI_REDO);
    return L"ok";
  }
  if (op == L"conflict.text") {  // the document text, line breaks shown as \r \n
    wstring t = Widen(sci.Text(0, std::min<sptr_t>(sci(SCI_GETLENGTH), 100000))), s;
    s.reserve(t.size() + t.size() / 8);
    for (wchar_t c : t) {
      if (c == L'\r') s += L"\\r";
      else if (c == L'\n') s += L"\\n";
      else s += c;
    }
    return s;
  }
  if (op == L"conflict.next" || op == L"conflict.prev") {
    if (!ConflictNav(op == L"conflict.next" ? 1 : -1)) return L"error: no conflicts";
    return Format(L"line=%d", CurrentLine());
  }
  if (op == L"conflict.accept") {
    int w = args.empty() ? -1 : pick(args[0]);
    bool all = args.size() > 1 && args[1] == L"all";
    if (w < 0 || w > 2) return L"error: conflict.accept current|incoming|both [all]";
    return ConflictAccept(w, all) ? L"ok" : L"error: not done";
  }
  if (op == L"conflict.rect" || op == L"conflict.click" || op == L"conflict.hover") {
    int bi = args.size() > 0 ? _wtoi(args[0].c_str()) - 1 : -1, a = args.size() > 1 ? pick(args[1]) : -1;
    RECT r;
    if (!ConflictActionRect(bi, a, r)) return L"error: no such visible action";
    if (op == L"conflict.rect") return Format(L"%d %d %d %d", r.left, r.top, r.right, r.bottom);
    LPARAM lp = MAKELPARAM((r.left + r.right) / 2, (r.top + r.bottom) / 2);
    if (op == L"conflict.hover") {
      SendMessageW(sci.hwnd, WM_MOUSEMOVE, 0, lp);
      return conflictHover_ == bi * 8 + a ? L"ok" : L"error: not hovered";
    }
    conflictClicked_ = false;
    SendMessageW(sci.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    SendMessageW(sci.hwnd, WM_LBUTTONUP, 0, lp);
    return conflictClicked_ ? L"ok" : L"error: the click missed";
  }
  return L"error: conflict.info|text|undo|redo|next|prev|accept|rect|click|hover";
}

// ================================================================ problems in the text (diag::)
// Every owner (a task) publishes its problems by file; every open text document of a named file shows them as
// indicators (the squiggles) and markers (the gutter icons) in its Scintilla document: they move with the edits
// and every view of the document shows them. A document remembers which version of each owner's problems it
// shows: when another owner publishes, the marks of the others stay where the edits moved them.
namespace diag {
struct Mark {
  wstring owner, label;
  Diagnostic d;
  int handle = -1;          // its gutter marker (the line it is on now)
  sptr_t off = 0, len = 0;  // squiggle: bytes from the start of its line and length, as placed (or last seen)
  sptr_t line = -1;         // while re-applying: the line it goes to (-1: from its line / column)
};
struct DocMarks {
  std::vector<std::pair<wstring, uint64_t>> shown;  // owner, version of its problems for this file
  std::vector<Mark> marks;
  bool replaced = false;  // TextReplacing worked out where the marks go once the text is replaced
};
}  // namespace diag

namespace {
struct DiagOwner {
  wstring root, label;
  uint64_t since = 0;  // FILETIME
  struct File {
    std::vector<Diagnostic> v;
    uint64_t version = 0;
  };
  std::unordered_map<wstring, File> files;  // by DiagKey
};
std::map<wstring, DiagOwner> g_diagOwners;
uint64_t g_diagVersion = 0;
double g_diagPublishMs = 0;  // how long the last Publish that changed something took (test hook)
int g_diagEnabled = -1;  // -1: not read yet
constexpr size_t kDiagTipMax = 12;  // problems listed in a tip

wstring DiagKey(const wstring& path) { return Lower(NormPath(FullPath(path))); }

bool DiagDoc(const Doc* d) {
  return d && d->kind == DocKind::Text && !d->binary && d->sdoc && !d->loading && !d->path.empty();
}

// the owners with problems in a file (of the open folder), in a stable order
std::vector<std::pair<wstring, uint64_t>> DiagWanted(const wstring& key) {
  std::vector<std::pair<wstring, uint64_t>> w;
  for (auto& [id, o] : g_diagOwners) {
    if (!IEq(o.root, g_wb->root)) continue;
    auto it = o.files.find(key);
    if (it != o.files.end() && !it->second.v.empty()) w.push_back({id, it->second.version});
  }
  return w;
}

bool DiagAny() {  // any problem to show in the open folder (the gutter is there while there is)
  for (auto& [id, o] : g_diagOwners)
    if (IEq(o.root, g_wb->root))
      for (auto& [k, f] : o.files)
        if (!f.v.empty()) return true;
  return false;
}

// VS Code's editorError / editorWarning / editorInfo foregrounds
uint32_t DiagColor(int sev, bool dark) {
  if (sev == 0) return dark ? 0xF14C4C : 0xE51400;
  if (sev == 1) return dark ? 0xCCA700 : 0xBF8803;
  return dark ? 0x3794FF : 0x1A85FF;
}
const wchar_t* DiagSevName(int sev) { return sev == 0 ? L"error" : sev == 1 ? L"warning" : L"info"; }

bool DiagBlank(int c) { return c == ' ' || c == '\t'; }
bool DiagWordByte(int c) {  // identifiers, numbers, and any non-ASCII character (UTF-8 bytes)
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' ||
         c >= 0x80;
}
bool DiagOpByte(int c) { return c && strchr("+-*/%=<>!&|^~?:.", c); }

// Where a problem goes: its line (0-based, clamped to the text) and the squiggle [a, b) (b == a: the icon only).
// With a column: the tool's range when it printed one, else the token there — the word around it, a quoted
// string, an operator, or one character; past the end of the text (e.g. "expected ';'"), the line's last token.
// Without a column: the line's text, without the indentation and trailing blanks.
void DiagRangeOf(const Sci& h, const Diagnostic& d, sptr_t& line, sptr_t& a, sptr_t& b) {
  sptr_t lines = h(SCI_GETLINECOUNT);
  line = std::clamp<sptr_t>(d.line - 1, 0, lines - 1);
  sptr_t ls = h(SCI_POSITIONFROMLINE, line), le = h(SCI_GETLINEENDPOSITION, line);
  auto ch = [&](sptr_t p) { return (int)(unsigned char)h(SCI_GETCHARAT, p); };
  auto at = [&](int col, sptr_t s, sptr_t e) {  // 1-based UTF-16 column of the line [s, e) -> position
    if (col <= 1) return s;
    if (h(SCI_COUNTCODEUNITS, s, e) <= col - 1) return e;
    sptr_t p = h(SCI_POSITIONRELATIVECODEUNITS, s, col - 1);
    return p < s || p > e ? e : p;
  };
  if (d.col <= 0) {
    a = ls;
    while (a < le && DiagBlank(ch(a))) a++;
    b = le;
    while (b > a && DiagBlank(ch(b - 1))) b--;
    return;
  }
  a = at(d.col, ls, le);
  if (d.endLine > 0) {
    sptr_t el = std::clamp<sptr_t>(d.endLine - 1, line, lines - 1);
    sptr_t es = h(SCI_POSITIONFROMLINE, el), ee = h(SCI_GETLINEENDPOSITION, el);
    b = d.endCol > 0 ? at(d.endCol, es, ee) : ee;
    if (b > a) return;
  }
  sptr_t p = a;
  while (p < le && DiagBlank(ch(p))) p++;
  if (p >= le) {
    sptr_t e = le;
    while (e > ls && DiagBlank(ch(e - 1))) e--;
    if (e == ls) {  // a blank line
      b = a = std::min(a, le);
      return;
    }
    sptr_t s = h(SCI_POSITIONBEFORE, e);
    if (DiagWordByte(ch(s)))
      while (s > ls && DiagWordByte(ch(s - 1))) s--;
    a = s, b = e;
    return;
  }
  a = p;
  int c = ch(a);
  if (DiagWordByte(c)) {  // the whole word (VS Code: the word at a position)
    while (a > ls && DiagWordByte(ch(a - 1))) a--;
    b = a;
    while (b < le && DiagWordByte(ch(b))) b++;
  } else if (c == '"' || c == '\'' || c == '`') {
    b = a + 1;
    while (b < le && ch(b) != c) b += ch(b) == '\\' ? 2 : 1;
    b = b < le ? b + 1 : h(SCI_POSITIONAFTER, a);
  } else if (DiagOpByte(c)) {
    b = a;
    while (b < le && b - a < 3 && DiagOpByte(ch(b))) b++;
  } else {
    b = h(SCI_POSITIONAFTER, a);
  }
  b = std::clamp(b, a, le);
}

// The run of indicator `ind` starting on the line [ls, le] nearest to `want`.
bool DiagRunOnLine(const Sci& h, int ind, sptr_t ls, sptr_t le, sptr_t want, sptr_t& a, sptr_t& b) {
  bool found = false;
  sptr_t best = 0;
  for (sptr_t p = ls; p <= le;) {
    sptr_t e = h(SCI_INDICATOREND, ind, p);
    if (h(SCI_INDICATORVALUEAT, ind, p)) {
      sptr_t s = h(SCI_INDICATORSTART, ind, p);
      sptr_t dist = s > want ? s - want : want - s;
      if (s >= ls && (!found || dist < best)) found = true, best = dist, a = s, b = e;
    }
    if (e <= p) break;
    p = e;
  }
  return found;
}

// Updates a mark's squiggle (off, len) from where the edits moved it on line m.line.
void DiagSeen(const Sci& h, diag::Mark& m) {
  sptr_t ls = h(SCI_POSITIONFROMLINE, m.line), le = h(SCI_GETLINEENDPOSITION, m.line), a, b;
  if (m.len > 0 && DiagRunOnLine(h, kIndDiag + DiagSlot(m.d.sev), ls, le, ls + m.off, a, b)) {
    m.off = a - ls, m.len = b - a;
  } else {
    m.off = std::min(m.off, le - ls);
    m.len = 0;  // the text it marked is gone: the icon stays (like VS Code, until the task runs again)
  }
}

// (Re)applies the problems published for d. mode 0: only when something was published since; the marks of owners
// that did not publish stay where the edits moved them. 1: after TextReplacing/TextReplaced. 2: all from line/column.
void DiagApply(Doc* d, int mode) {
  if (!DiagDoc(d)) return;
  wstring key = DiagKey(d->path);
  auto want = DiagWanted(key);
  if (!d->diag) {
    if (want.empty()) return;
    d->diag = std::make_shared<diag::DocMarks>();
  }
  diag::DocMarks& st = *d->diag;
  bool replaced = st.replaced;
  st.replaced = false;
  if (mode == 1 && !replaced) mode = 2;
  if (mode == 0 && st.shown == want) return;
  auto unchanged = [&](const wstring& owner) {
    if (mode == 2) return false;
    for (auto& [o, v] : want)
      if (o == owner)
        for (auto& [o2, v2] : st.shown)
          if (o2 == owner) return v2 == v;
    return false;
  };
  Sci& h = HelperSci();
  h(SCI_SETDOCPOINTER, 0, d->sdoc);
  std::vector<diag::Mark> marks;
  for (auto& m : st.marks) {
    if (!unchanged(m.owner)) continue;
    if (mode == 0) {
      m.line = h(SCI_MARKERLINEFROMHANDLE, m.handle);
      if (m.line >= 0) DiagSeen(h, m);
    }
    marks.push_back(std::move(m));
  }
  for (int k = 0; k < 3; k++) h(SCI_MARKERDELETEALL, kMkDiag + k);
  sptr_t len = h(SCI_GETLENGTH);
  for (int k = 0; k < 3; k++) {
    h(SCI_SETINDICATORCURRENT, kIndDiag + k);
    h(SCI_INDICATORCLEARRANGE, 0, len);
  }
  for (auto& [o, v] : want) {
    if (unchanged(o)) continue;
    DiagOwner& ow = g_diagOwners[o];
    for (auto& dg : ow.files[key].v) {
      diag::Mark m;
      m.owner = o;
      m.label = ow.label;
      m.d = dg;
      marks.push_back(std::move(m));
    }
  }
  sptr_t lines = h(SCI_GETLINECOUNT);
  for (auto& m : marks) {
    sptr_t line, a, b;
    if (m.line >= 0) {
      line = std::min(m.line, lines - 1);
      sptr_t ls = h(SCI_POSITIONFROMLINE, line), le = h(SCI_GETLINEENDPOSITION, line);
      a = std::min(ls + m.off, le);
      b = std::min(a + m.len, len);
    } else {
      DiagRangeOf(h, m.d, line, a, b);
      m.off = a - h(SCI_POSITIONFROMLINE, line), m.len = b - a;
    }
    int k = DiagSlot(m.d.sev);
    if (b > a) {
      h(SCI_SETINDICATORCURRENT, kIndDiag + k);
      h(SCI_INDICATORFILLRANGE, a, b - a);
    }
    m.handle = (int)h(SCI_MARKERADD, line, kMkDiag + k);
    m.line = -1;
  }
  h(SCI_SETDOCPOINTER, 0, 0);
  st.shown = std::move(want);
  st.marks = std::move(marks);
}

// A gutter icon: the problem list's Codicon glyph in the severity's color, rendered once per size and theme, on an
// opaque square of the gutter's color: several problems on a line show the most severe (drawn last) alone.
const std::vector<uint8_t>& DiagIconPixels(int sev, int n, bool dark, uint32_t bg) {
  static std::map<uint64_t, std::vector<uint8_t>> cache;
  uint64_t key = ((uint64_t)bg << 32) | (uint64_t)((n * 8 + sev) * 2 + (dark ? 1 : 0));
  if (auto it = cache.find(key); it != cache.end()) return it->second;
  std::vector<uint8_t>& px = cache[key];
  px.assign((size_t)n * n * 4, 0);
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICBitmap> bmp;
  ComPtr<ID2D1RenderTarget> rt;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
      FAILED(wic->CreateBitmap(n, n, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp)))
    return px;
  auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
  auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, pf, 96.f, 96.f);
  if (FAILED(gfx::D2D()->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return px;
  auto fmt = gfx::MakeFormat(L"codicon", (float)n, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, false,
                             gfx::IconCollection());
  ComPtr<ID2D1SolidColorBrush> br;
  rt->CreateSolidColorBrush(Hex(sev == 4 ? (dark ? 0xE2B34Bu : 0xA86A00u) : sev == 3 ? (dark ? 0x4FA3FFu : 0x1A73E8u) : DiagColor(sev, dark)), &br);  // 3: a bookmark, 4: a note
  if (!fmt || !br) return px;
  fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
  fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  wchar_t glyph = sev == 0 ? ic::Error : sev == 1 ? ic::Warning : sev == 2 ? ic::Info : sev == 3 ? (wchar_t)0xEAA5 /* bookmark */ : (wchar_t)0xEA6B /* comment */;
  rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  rt->BeginDraw();
  rt->Clear(Hex(bg));
  rt->DrawText(&glyph, 1, fmt.Get(), D2D1::RectF(0, 0, (float)n, (float)n), br.Get());
  if (FAILED(rt->EndDraw())) return px;
  WICRect r{0, 0, n, n};
  ComPtr<IWICBitmapLock> lock;
  UINT stride = 0, size = 0;
  BYTE* data = nullptr;
  if (FAILED(bmp->Lock(&r, WICBitmapLockRead, &lock)) || FAILED(lock->GetStride(&stride)) ||
      FAILED(lock->GetDataPointer(&size, &data)) || !data)
    return px;
  for (int y = 0; y < n; y++)
    for (int x = 0; x < n; x++) {
      const BYTE* s = data + (size_t)y * stride + (size_t)x * 4;  // premultiplied BGRA
      uint8_t* p = &px[((size_t)y * n + x) * 4];                  // straight RGBA
      int al = s[3];
      if (!al) continue;
      p[0] = (uint8_t)std::min(255, s[2] * 255 / al);
      p[1] = (uint8_t)std::min(255, s[1] * 255 / al);
      p[2] = (uint8_t)std::min(255, s[0] * 255 / al);
      p[3] = (uint8_t)al;
    }
  return px;
}

int DiagWidth(wchar_t c) { return c >= 0x1100 && !(c >= 0xD800 && c <= 0xDFFF) ? 2 : 1; }  // (CJK: double)
// Breaks a tip line at about `cols` columns, continuation lines indented.
wstring DiagWrap(const wstring& s, int cols) {
  wstring out;
  size_t lineStart = 0, lastSpace = wstring::npos;  // in out
  int w = 0;
  for (size_t i = 0; i < s.size(); i++) {
    out += s[i];
    w += DiagWidth(s[i]);
    if (s[i] == L' ') lastSpace = out.size() - 1;
    if (w <= cols || i + 1 == s.size()) continue;
    if (lastSpace != wstring::npos && lastSpace > lineStart + 8) {  // at the last space (not leaving a stub)
      wstring rest = out.substr(lastSpace + 1);
      out.resize(lastSpace);
      out += L"\n    ";
      lineStart = out.size() - 4;
      out += rest;
      w = 4;
      for (wchar_t c : rest) w += DiagWidth(c);
    } else {  // a long word (a path): anywhere
      out += L"\n    ";
      lineStart = out.size() - 4;
      w = 4;
    }
    lastSpace = wstring::npos;
  }
  return out;
}
}  // namespace

namespace diag {
bool Enabled() {
  if (g_diagEnabled < 0) g_diagEnabled = settings::GetBool(L"problems", L"showInEditor", true) ? 1 : 0;
  return g_diagEnabled == 1;
}

void SetEnabled(bool on) {
  settings::SetBool(L"problems", L"showInEditor", on);
  g_diagEnabled = on ? 1 : 0;
  for (int i = 0; i < g_wb->GroupCount(); i++) {
    EditorGroup* g = g_wb->Group(i);
    if (!on) g->sci(SCI_CALLTIPCANCEL);
    g->SetupDiagStyles();
    g->UpdateDiagMargin();
    InvalidateRect(g->sci.hwnd, nullptr, FALSE);
  }
}

void Publish(const wstring& owner, const wstring& root, const wstring& label, uint64_t since,
             std::unordered_map<wstring, std::vector<Diagnostic>> files) {
  LARGE_INTEGER t0, t1, fq;
  QueryPerformanceCounter(&t0);
  DiagOwner& o = g_diagOwners[owner];
  o.root = root, o.label = label, o.since = since;
  std::unordered_map<wstring, std::vector<Diagnostic>> next;
  for (auto& [path, v] : files) {
    if (v.empty()) continue;
    auto& t = next[DiagKey(path)];
    if (t.empty()) t = std::move(v);
    else t.insert(t.end(), v.begin(), v.end());
  }
  std::unordered_set<wstring> changed;
  for (auto& [k, f] : o.files)
    if (!f.v.empty() && !next.count(k)) {
      f.v.clear();
      f.version = ++g_diagVersion;
      changed.insert(k);
    }
  for (auto& [k, v] : next) {
    auto& f = o.files[k];
    if (f.v == v) continue;
    f.v = std::move(v);
    f.version = ++g_diagVersion;
    changed.insert(k);
  }
  if (changed.empty()) return;
  for (auto& d : g_wb->Docs())
    if (DiagDoc(d.get()) && changed.count(DiagKey(d->path))) DiagApply(d.get(), 0);
  for (int i = 0; i < g_wb->GroupCount(); i++) g_wb->Group(i)->UpdateDiagMargin();
  QueryPerformanceCounter(&t1);
  QueryPerformanceFrequency(&fq);
  g_diagPublishMs = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
}

void Show(Doc* d) { DiagApply(d, 0); }

void TextReplacing(Doc* d, std::string_view nu) {
  if (!DiagDoc(d) || !d->diag || d->diag->marks.empty()) return;
  diag::DocMarks& st = *d->diag;
  Sci& h = HelperSci();
  h(SCI_SETDOCPOINTER, 0, d->sdoc);
  std::string_view old((const char*)h(SCI_GETCHARACTERPOINTER), (size_t)h(SCI_GETLENGTH));
  // whole lines the same at the start (the first P) and at the end (the last S)
  size_t n = std::min(old.size(), nu.size()), i = 0;
  sptr_t P = 0, S = 0;
  // (the lines the marks are on are the editor's: a \r of its own ends one too)
  auto lineEnd = [](std::string_view s, size_t at) {
    return s[at] == '\n' || (s[at] == '\r' && (at + 1 == s.size() || s[at + 1] != '\n'));
  };
  while (i < n && old[i] == nu[i]) {
    if (lineEnd(old, i)) P++;
    i++;
  }
  bool same = i == old.size() && i == nu.size();
  size_t prefixLines = i;
  while (prefixLines && !lineEnd(old, prefixLines - 1)) prefixLines--;
  size_t j = 0, maxS = n - prefixLines;
  while (j < maxS && old[old.size() - 1 - j] == nu[nu.size() - 1 - j]) {
    if (lineEnd(old, old.size() - 1 - j)) S++;
    j++;
  }
  size_t os = old.size() - j, ns = nu.size() - j;  // the suffix starts a line in both: that line is the same too
  if (j > 0 && (os == 0 || lineEnd(old, os - 1)) && (ns == 0 || lineEnd(nu, ns - 1)) && os != old.size()) S++;
  sptr_t oldLines = h(SCI_GETLINECOUNT), newLines = 1;
  for (size_t k = 0; k < nu.size(); k++) newLines += lineEnd(nu, k);
  uint64_t mtime = FileTime(d->path);
  for (auto& m : st.marks) {
    m.line = -1;
    auto it = g_diagOwners.find(m.owner);
    // the task read the file before this change: its problems are about the old text, follow it
    bool follow = it != g_diagOwners.end() && mtime > it->second.since;
    sptr_t l = h(SCI_MARKERLINEFROMHANDLE, m.handle);
    if (!follow || l < 0) continue;
    m.line = l;
    DiagSeen(h, m);
    if (same || l < P) m.line = l;
    else if (l >= oldLines - S) m.line = l + (newLines - oldLines);
    else m.line = -1;  // its line changed: placed from its line / column again
  }
  h(SCI_SETDOCPOINTER, 0, 0);
  st.replaced = true;
}

void TextReplaced(Doc* d) { DiagApply(d, 1); }

bool Locate(const wstring& path, const wstring& owner, const Diagnostic& p, int& line, int& col) {
  DocPtr d = g_wb->FindDoc(path);
  if (!d || !DiagDoc(d.get()) || !d->diag) return false;
  for (auto& mk : d->diag->marks) {
    if (mk.owner != owner || !(mk.d == p)) continue;
    Sci& h = HelperSci();
    h(SCI_SETDOCPOINTER, 0, d->sdoc);
    diag::Mark m = mk;
    m.line = h(SCI_MARKERLINEFROMHANDLE, m.handle);
    bool ok = m.line >= 0;
    if (ok) {
      DiagSeen(h, m);
      sptr_t ls = h(SCI_POSITIONFROMLINE, m.line);
      line = (int)m.line + 1;
      col = (int)h(SCI_COUNTCODEUNITS, ls, ls + m.off) + 1;
    }
    h(SCI_SETDOCPOINTER, 0, 0);
    return ok;
  }
  return false;
}
}  // namespace diag

void EditorGroup::SetupDiagStyles() {
  bool on = diag::Enabled(), dark = g_theme.dark;
  for (int sev = 0; sev < 3; sev++) {
    int ind = kIndDiag + DiagSlot(sev);
    sci(SCI_INDICSETSTYLE, ind, !on ? INDIC_HIDDEN : sev == 2 ? INDIC_DOTS : INDIC_SQUIGGLE);
    sci(SCI_INDICSETFORE, ind, CR(DiagColor(sev, dark)));
    sci(SCI_INDICSETSTROKEWIDTH, ind, std::max(100, Px(100)));  // (hundredths of a pixel: follows the DPI)
  }
}

void EditorGroup::UpdateDiagMargin() {
  if (!sci.hwnd) return;
  int lineH = (int)sci(SCI_TEXTHEIGHT, 0);
  int n = std::clamp(lineH - Px(4), Px(10), Px(16));
  COLORREF cr = (COLORREF)sci(SCI_STYLEGETBACK, STYLE_LINENUMBER);  // (the gutter's color: the icons' backing)
  uint32_t bg = (uint32_t)GetRValue(cr) << 16 | (uint32_t)GetGValue(cr) << 8 | GetBValue(cr);
  uint64_t look = (uint64_t)bg << 32 | (uint64_t)(n * 2 + (g_theme.dark ? 1 : 0));
  if (look != diagIcon_) {
    diagIcon_ = look;
    for (int sev = 0; sev < 5; sev++) {  // (3: the bookmark, 4: a review note, drawn over a problem's icon)
      const auto& px = DiagIconPixels(sev, n, g_theme.dark, bg);
      sci(SCI_RGBAIMAGESETWIDTH, n);
      sci(SCI_RGBAIMAGESETHEIGHT, n);
      sci(SCI_RGBAIMAGESETSCALE, 100);
      sci(SCI_MARKERDEFINERGBAIMAGE, sev == 4 ? notes::kMarker : sev == 3 ? bookmarks::kMarker : kMkDiag + DiagSlot(sev), (sptr_t)px.data());
    }
  }
  bool problems = diag::Enabled() && DiagAny(), marks = bookmarks::Has(attached_) || notes::Has(attached_);
  int mask = (problems ? kDiagMarkMask : 0) | (1 << bookmarks::kMarker) | (1 << notes::kMarker);
  if (mask != (int)sci(SCI_GETMARGINMASKN, kMarginDiag)) sci(SCI_SETMARGINMASKN, kMarginDiag, mask);
  int w = problems || marks ? n + Px(6) : 0;
  if (w != (int)sci(SCI_GETMARGINWIDTHN, kMarginDiag)) {
    sci(SCI_SETMARGINWIDTHN, kMarginDiag, w);
    UpdateConflictActions();  // (the text moved)
  }
}

wstring EditorGroup::DiagHoverText(sptr_t line) const {
  Doc* d = attached_;
  if (!d || !d->diag || !diag::Enabled() || line < 0) return {};
  std::vector<const diag::Mark*> v;
  for (auto& m : d->diag->marks)
    if (sci(SCI_MARKERLINEFROMHANDLE, m.handle) == line) v.push_back(&m);
  std::stable_sort(v.begin(), v.end(), [](const diag::Mark* a, const diag::Mark* b) {
    return a->d.sev != b->d.sev ? a->d.sev < b->d.sev : a->off < b->off;
  });
  wstring s;
  for (size_t i = 0; i < v.size() && i < kDiagTipMax; i++) {
    const diag::Mark& m = *v[i];
    if (!s.empty()) s += L"\n";
    s += wstring(DiagSevName(m.d.sev)) + (m.d.code.empty() ? L"" : L" " + m.d.code) + L": " + m.d.message;
    if (!m.label.empty()) s += L" · 任务 " + m.label;
  }
  if (v.size() > kDiagTipMax) s += Format(L"\n… 另有 %d 个问题", (int)(v.size() - kDiagTipMax));
  return s;
}

void EditorGroup::ShowDiagTip(sptr_t line, sptr_t pos) {
  wstring text = DiagHoverText(line);
  if (text.empty()) return;
  wstring tip;
  for (auto& l : Split(text, L'\n')) tip += (tip.empty() ? L"" : L"\n") + DiagWrap(l, 100);
  diagTip_ = tip;
  sci.S(SCI_CALLTIPSHOW, pos, Narrow(tip).c_str());
}

void EditorGroup::DiffRepaint() {
  if (DiffActive()) diff->Invalidate();
}

void EditorGroup::NotesChanged() {
  if (attached_) notes::ApplyMarkers(attached_);
  UpdateDiagMargin();
  DiffRepaint();
}

// The tip of a review note's gutter icon
bool EditorGroup::NoteDwell(int x, int y) {
  int gx = (int)sci(SCI_GETMARGINWIDTHN, blame::kMargin), gw = (int)sci(SCI_GETMARGINWIDTHN, kMarginDiag);
  if (!notes::Has(attached_) || x < gx || x >= gx + gw) return false;
  sptr_t line = sci(SCI_LINEFROMPOSITION, sci(SCI_POSITIONFROMPOINT, x, y));
  int top = (int)sci(SCI_POINTYFROMPOSITION, 0, sci(SCI_POSITIONFROMLINE, line));
  if (y < top || y >= top + (int)sci(SCI_TEXTHEIGHT, line) || !(sci(SCI_MARKERGET, line) & (1 << notes::kMarker))) return false;
  wstring text = notes::TipAt(attached_, (int)line), tip;
  if (text.empty()) return false;
  for (auto& l : Split(text, L'\n')) tip += (tip.empty() ? L"" : L"\n") + DiagWrap(l, 100);
  sci.S(SCI_CALLTIPSHOW, sci(SCI_GETLINEINDENTPOSITION, line), Narrow(tip).c_str());
  return true;
}

bool EditorGroup::DiagDwell(int x, int y) {
  Doc* d = attached_;
  if (!d || !d->diag || d->diag->marks.empty() || !diag::Enabled()) return false;
  int gx = (int)sci(SCI_GETMARGINWIDTHN, blame::kMargin), gw = (int)sci(SCI_GETMARGINWIDTHN, kMarginDiag);
  if (x >= gx && x < gx + gw) {  // the gutter icon
    sptr_t line = sci(SCI_LINEFROMPOSITION, sci(SCI_POSITIONFROMPOINT, x, y));
    int top = (int)sci(SCI_POINTYFROMPOSITION, 0, sci(SCI_POSITIONFROMLINE, line));
    int h = (int)(sci(SCI_TEXTHEIGHT, line) * std::max<sptr_t>(1, sci(SCI_WRAPCOUNT, line)));
    if (y < top || y >= top + h || !(sci(SCI_MARKERGET, line) & kDiagMarkMask)) return false;
    ShowDiagTip(line, sci(SCI_GETLINEINDENTPOSITION, line));
    return true;
  }
  sptr_t pos = sci(SCI_CHARPOSITIONFROMPOINTCLOSE, x, y);
  if (pos < 0) return false;
  int on = (int)sci(SCI_INDICATORALLONFOR, pos) & kDiagIndMask;
  if (!on) return false;
  int ind = kIndDiag + 2;
  while (!(on & (1 << ind))) ind--;  // the most severe
  sptr_t start = sci(SCI_INDICATORSTART, ind, pos);
  sptr_t line = sci(SCI_LINEFROMPOSITION, start);  // (a range over several lines belongs to its first line)
  if (DiagHoverText(line).empty()) line = sci(SCI_LINEFROMPOSITION, pos), start = pos;
  ShowDiagTip(line, start);
  return true;
}

bool EditorGroup::DiagRange(sptr_t line, sptr_t& a, sptr_t& b) const {
  Doc* d = attached_;
  if (!d || !d->diag) return false;
  const diag::Mark* best = nullptr;
  for (auto& m : d->diag->marks)
    if (sci(SCI_MARKERLINEFROMHANDLE, m.handle) == line &&
        (!best || m.d.sev < best->d.sev || (m.d.sev == best->d.sev && m.off < best->off)))
      best = &m;
  if (!best) return false;
  diag::Mark m = *best;
  m.line = line;
  DiagSeen(sci, m);
  a = sci(SCI_POSITIONFROMLINE, line) + m.off;
  b = a + m.len;
  return true;
}

void EditorGroup::DiagGutterClick(sptr_t line) {
  sptr_t a, b;
  if (!diag::Enabled() || !DiagRange(line, a, b)) return;
  sci(SCI_GOTOPOS, a);
  FocusEditor();
  ShowDiagTip(line, a);
}

wstring EditorGroup::DiagRemote(const wstring& op, const wstring& arg) {
  Doc* d = attached_;
  if (op == L"diag") {  // the marks of the shown document, its squiggles and gutter icons (columns: UTF-16, 1-based)
    wstring s = Format(L"enabled=%d margin=%d publishMs=%.1f marks=%d\n", diag::Enabled() ? 1 : 0,
                       (int)sci(SCI_GETMARGINWIDTHN, kMarginDiag), g_diagPublishMs,
                       d && d->diag ? (int)d->diag->marks.size() : 0);
    if (!d) return s;
    auto lc = [&](sptr_t p) {
      sptr_t l = sci(SCI_LINEFROMPOSITION, p);
      return Format(L"%d:%d", (int)l + 1, (int)sci(SCI_COUNTCODEUNITS, sci(SCI_POSITIONFROMLINE, l), p) + 1);
    };
    if (d->diag) {
      std::vector<std::pair<sptr_t, wstring>> rows;
      for (auto& m : d->diag->marks) {
        diag::Mark c = m;
        c.line = sci(SCI_MARKERLINEFROMHANDLE, m.handle);
        if (c.line < 0) continue;
        DiagSeen(sci, c);
        sptr_t a = sci(SCI_POSITIONFROMLINE, c.line) + c.off;
        wstring row = L"mark " + lc(a) + Format(L"+%d ", (int)sci(SCI_COUNTCODEUNITS, a, a + c.len));
        row += DiagSevName(m.d.sev);
        row += (m.d.code.empty() ? L"" : L" " + m.d.code) + L": " + m.d.message + L" (" + m.label + L")";
        rows.push_back({c.line * 100000 + c.off, row});
      }
      std::stable_sort(rows.begin(), rows.end(), [](auto& x, auto& y) { return x.first < y.first; });
      for (auto& r : rows) s += r.second + L"\n";
    }
    sptr_t len = sci(SCI_GETLENGTH);
    for (int sev = 0; sev < 3; sev++) {
      int ind = kIndDiag + DiagSlot(sev);
      for (sptr_t p = 0; p < len;) {
        sptr_t e = sci(SCI_INDICATOREND, ind, p);
        if (sci(SCI_INDICATORVALUEAT, ind, p))
          s += Format(L"squiggle %s ", DiagSevName(sev)) + lc(p) + Format(L"+%d\n", (int)sci(SCI_COUNTCODEUNITS, p, e));
        if (e <= p) break;
        p = e;
      }
    }
    for (sptr_t l = sci(SCI_MARKERNEXT, 0, kDiagMarkMask); l >= 0; l = sci(SCI_MARKERNEXT, l + 1, kDiagMarkMask)) {
      int mk = (int)sci(SCI_MARKERGET, l);
      s += Format(L"gutter %d", (int)l + 1);
      for (int sev = 0; sev < 3; sev++)
        if (mk & (1 << (kMkDiag + DiagSlot(sev)))) s += L" " + wstring(DiagSevName(sev));
      s += L"\n";
    }
    return s;
  }
  if (op == L"diaghover") {  // diaghover <line> [<col>] | off: the mouse resting on a squiggle (col: UTF-16, 1-based)
    // or on the gutter icon (no col): the tip shown, or "none"
    sci(SCI_CALLTIPCANCEL);
    if (arg == L"off") return L"ok";
    auto p = Split(arg, L' ');
    int line = p.size() > 0 ? _wtoi(p[0].c_str()) - 1 : -1, col = p.size() > 1 ? _wtoi(p[1].c_str()) : 0;
    if (!d || line < 0 || line >= (int)sci(SCI_GETLINECOUNT)) return L"error: diaghover <line> [<col>]";
    sptr_t ls = sci(SCI_POSITIONFROMLINE, line);
    sptr_t pos = col > 0 ? sci(SCI_POSITIONRELATIVECODEUNITS, ls, col - 1) : ls;
    sci(SCI_SCROLLRANGE, pos, pos);
    UpdateWindow(sci.hwnd);
    int x, y = (int)sci(SCI_POINTYFROMPOSITION, 0, pos) + (int)sci(SCI_TEXTHEIGHT, line) / 2;
    if (col > 0)
      x = (int)(sci(SCI_POINTXFROMPOSITION, 0, pos) + sci(SCI_POINTXFROMPOSITION, 0, sci(SCI_POSITIONAFTER, pos))) / 2;
    else x = (int)sci(SCI_GETMARGINWIDTHN, blame::kMargin) + (int)sci(SCI_GETMARGINWIDTHN, kMarginDiag) / 2;
    diagTip_.clear();
    if (!DiagDwell(x, y)) return L"none";
    return sci(SCI_CALLTIPACTIVE) ? diagTip_ : L"error: no call tip";
  }
  if (op == L"diagclick") {  // diagclick <line>: a click on the gutter icon; the caret then
    int line = _wtoi(arg.c_str()) - 1;
    if (!d || line < 0) return L"error: diagclick <line>";
    DiagGutterClick(line);
    sptr_t pos = sci(SCI_GETCURRENTPOS), l = sci(SCI_LINEFROMPOSITION, pos);
    return Format(L"%d:%d", (int)l + 1, (int)sci(SCI_COUNTCODEUNITS, sci(SCI_POSITIONFROMLINE, l), pos) + 1);
  }
  return L"error: diag | diaghover <line> [<col>] | diaghover off | diagclick <line>";
}

void EditorGroup::DocTitleChanged() {
  LayoutTabs();
  Invalidate();
  if (crumbs) crumbs->DocShown();
}
