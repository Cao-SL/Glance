#include "editor.h"

#include <ILoader.h>
#include <commctrl.h>
#include <windowsx.h>

#include "files.h"
#include "chrome.h"
#include "commands.h"
#include "findbar.h"
#include "hugeview.h"
#include "imageview.h"
#include "languages.h"
#include "linediff.h"
#include "markdown.h"
#include "proc.h"
#include "quickpick.h"
#include "scm.h"
#include "settings.h"
#include "textio.h"
#include "workbench.h"

enum { TIMER_OCCUR = 1, TIMER_MDREFRESH = 2, TIMER_FINDCOUNT = 3, TIMER_SEMANTIC = 4, TIMER_GITDIFF = 5 };
constexpr int kIndSem = 11;   // 11..15 semantic colors
constexpr int kIndLink = 16;  // Ctrl+hover underline
constexpr sptr_t kSymsLimit = 4 << 20;  // above: no symbols / semantic colors

// Markdown and SVG text documents can be shown in a preview tab.
bool Previewable(const Doc* d) {
  if (!d || d->kind != DocKind::Text || d->binary) return false;
  return (d->lang && wcscmp(d->lang->id, L"markdown") == 0) || IsSvgDoc(d);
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
  if (d->sdoc) {
    HelperSci()(SCI_RELEASEDOCUMENT, 0, d->sdoc);
    d->sdoc = 0;
  }
  d->huge.reset();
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
    if (err) *err = L"无法创建文档";
    return false;
  }
  auto work = [loader, data, fmt = d->fmt, d]() -> intptr_t {
    if (fmt.enc == Enc::UTF8 || fmt.enc == Enc::UTF8BOM) {
      size_t bom = 0;
      DetectBom(data->data(), data->size(), &bom);
      const char* p = data->data() + bom;
      size_t n = data->size() - bom;
      for (size_t off = 0; off < n; off += 4 << 20) loader->AddData(p + off, (Sci_Position)std::min<size_t>(4 << 20, n - off));
      DetectIndent(d.get(), p, n);
    } else {
      string u = ToUtf8(data->data(), data->size(), fmt);
      data->clear();
      data->shrink_to_fit();
      loader->AddData(u.data(), (Sci_Position)u.size());
      DetectIndent(d.get(), u.data(), u.size());
    }
    return (intptr_t)loader->ConvertToDocument();
  };
  if (data->size() < (2u << 20)) {
    d->sdoc = work();
    return true;
  }
  d->loading = true;
  std::weak_ptr<Doc> wd = d;
  std::thread([work, wd] {
    intptr_t sdoc = work();
    RunOnUI([wd, sdoc] { FinishLoad(wd, sdoc); });
  }).detach();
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
  loader->AddData(utf8.data(), (Sci_Position)utf8.size());
  d->sdoc = (intptr_t)loader->ConvertToDocument();
  return d;
}

// ---------------------------------------------------------------- group
EditorGroup::EditorGroup() = default;
EditorGroup::~EditorGroup() {
  if (sci.hwnd) sci(SCI_SETDOCPOINTER, 0, 0);
}

bool EditorGroup::CreateGroup(HWND parent) {
  if (!Create(parent)) return false;
  sci.Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  ConfigureSci();
  SetWindowSubclass(sci.hwnd, &EditorGroup::SciSubclass, 1, (DWORD_PTR)this);
  huge = std::make_unique<HugeView>();
  huge->Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  huge->onState = [this] { g_wb->UpdateStatus(); };
  huge->onFocus = [this] { g_wb->SetActiveGroup(this); };
  md = std::make_unique<MarkdownView>();
  md->Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  img = std::make_unique<ImageView>();
  img->Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  img->onState = [this] {
    if (g_wb->ActiveGroup() == this) g_wb->UpdateStatus();
  };
  img->onFocus = [this] { g_wb->SetActiveGroup(this); };
  find =std::make_unique<FindBar>();
  find->CreateBar(hwnd);
  find->onFind = [this](int dir) { OnFind(dir); };
  find->onReplace = [this](bool all) { OnReplace(all); };
  find->onClose = [this] {
    sci(SCI_SETINDICATORCURRENT, 8);
    sci(SCI_INDICATORCLEARRANGE, 0, sci(SCI_GETLENGTH));
    huge->SetHighlight({});
    FocusEditor();
  };
  find->onLayout = [this] { LayoutContent(); };
  wrap_ = settings::GetBool(L"editor", L"wordWrap", false);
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
  sci(SCI_SETMARGINS, 3);
  sci(SCI_SETMARGINTYPEN, 0, SC_MARGIN_NUMBER);
  sci(SCI_SETMARGINTYPEN, 1, SC_MARGIN_SYMBOL);
  sci(SCI_SETMARGINMASKN, 1, (1 << 20) | (1 << 21) | (1 << 22));
  sci(SCI_SETMARGINWIDTHN, 1, 6);
  sci(SCI_SETMARGINTYPEN, 2, SC_MARGIN_SYMBOL);
  sci(SCI_SETMARGINMASKN, 2, SC_MASK_FOLDERS);
  sci(SCI_SETMARGINWIDTHN, 2, 16);
  sci(SCI_SETMARGINSENSITIVEN, 2, 1);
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
  ApplyDarkScrollbars(sci.hwnd);
  ApplyEditorTheme(sci, g_wb->editorZoom);
}

void EditorGroup::ApplyTheme() {
  ApplyDarkScrollbars(sci.hwnd);
  if (attached_) ApplyDocLang(attached_);
  else ApplyEditorTheme(sci, g_wb->editorZoom);
  UpdateMargin(true);
  huge->ApplyZoom(g_wb->editorZoom);
  md->ApplyZoom(g_wb->editorZoom);
  Invalidate();
  InvalidateRect(sci.hwnd, nullptr, TRUE);
}

void EditorGroup::ApplyDocLang(Doc* d) {
  ApplyLang(sci, d->kind == DocKind::Diff ? LangById(L"diff") : d->lang, d->plain, g_wb->editorZoom, identStyles_);
  sci(SCI_SETCARETLINEVISIBLEALWAYS, 1);
  // `$` is part of identifiers in some languages (double click, word highlight, go to definition)
  static const char kWord[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
  const wchar_t* id = d->lang ? d->lang->id : L"";
  bool dollar = !wcscmp(id, L"javascript") || !wcscmp(id, L"typescript") || !wcscmp(id, L"php") ||
                !wcscmp(id, L"powershell") || !wcscmp(id, L"shellscript") || !wcscmp(id, L"perl");
  sci.S(SCI_SETWORDCHARS, 0, dollar ? (string(kWord) + "$").c_str() : kWord);
  for (int k = 0; k < 5; k++) {
    sci(SCI_SETINDICATORCURRENT, kIndSem + k);
    sci(SCI_INDICATORCLEARRANGE, 0, sci(SCI_GETLENGTH));
  }
  RefreshSemantic();
}

void EditorGroup::SetWrap(bool on) {
  wrap_ = on;
  sci(SCI_SETWRAPMODE, on ? SC_WRAP_WORD : SC_WRAP_NONE);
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
    huge->GotoLine(s.hugeLine, s.hugeCol);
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
  bool showSci = false, showHuge = false, showMd = false, showImg = false;
  if (d) {
    if (d->kind == DocKind::Huge) showHuge = true;
    else if (d->kind == DocKind::Image || (d->kind == DocKind::Preview && d->svgPreview)) showImg = true;
    else if (d->kind == DocKind::Preview) showMd = true;
    else if (!d->binary && !d->loading && d->sdoc) showSci = true;
  }
  if (showSci) {
    if (attached_ != d) {
      sci(SCI_SETDOCPOINTER, 0, d->sdoc);
      attached_ = d;
      SetupDocOnce(d);
      ApplyDocLang(d);
      marginDigits_ = 0;
      UpdateMargin();
      RestoreState(d);
      if (d->gitBaseState == 0) RefreshGitBase(d);
      UpdateChangeMarkers();
    }
  } else if (attached_) {
    sci(SCI_SETDOCPOINTER, 0, 0);
    attached_ = nullptr;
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
  ShowWindow(sci.hwnd, showSci ? SW_SHOWNA : SW_HIDE);
  huge->Show(showHuge);
  md->Show(showMd);
  img->Show(showImg);
  if (find->IsOpen() && !(showSci || showHuge)) find->Close();
  LayoutContent();
  Invalidate();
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
  active = i;
  Attach(tabs[i].get());
  LayoutTabs();
  // scroll tab into view
  if (i < (int)tabRects_.size()) {
    auto& r = tabRects_[i];
    float avail = W() - 70;
    if (r.x - tabScroll_ < 0) tabScroll_ = r.x;
    else if (r.x + r.w - tabScroll_ > avail) tabScroll_ = r.x + r.w - avail;
  }
  g_wb->SetActiveGroup(this);
  if (focus) FocusEditor();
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
  states_.erase(d.get());
  if (previewTab == i) previewTab = -1;
  else if (previewTab > i) previewTab--;
  if (attached_ == d.get() && (active == i)) {
    sci(SCI_SETDOCPOINTER, 0, 0);
    attached_ = nullptr;
  }
  if (md->Current() == d.get()) md->SetDoc(nullptr);
  if (img->Current() == d.get()) img->SetDoc(nullptr);
  if (huge->GetDoc() == d->huge && d->huge) huge->SetDoc(nullptr);
  if (tabs.empty()) {
    active = -1;
    Attach(nullptr);
  } else {
    if (active > i || active >= (int)tabs.size()) active = std::max(0, active - 1);
    int a = active;
    active = -1;
    ActivateTab(a, HasFocus() || EditorFocused());
  }
  if (last) g_wb->ForgetDoc(d.get());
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
  return true;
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
  while (!tabs.empty()) CloseTab((int)tabs.size() - 1, false);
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
  else if (img->Current() == d && img->Visible()) img->Focus();
  else if (d->kind == DocKind::Preview) md->Focus();
  else if (attached_ == d) SetFocus(sci.hwnd);
  else SetFocus(hwnd);
}

bool EditorGroup::EditorFocused() const {
  HWND f = GetFocus();
  return f && (f == sci.hwnd || f == huge->hwnd || f == md->hwnd || f == img->hwnd || f == hwnd || IsChild(find->hwnd, f) || f == find->hwnd);
}

// ---------------------------------------------------------------- layout & tabs
void EditorGroup::Resized() {
  LayoutContent();
  LayoutTabs();
}

void EditorGroup::LayoutContent() {
  int y = Px(TabsH());
  int w = wpx_, h = std::max(0, hpx_ - y);
  MoveWindow(sci.hwnd, 0, y, w, h, TRUE);
  huge->Move(0, y, w, h);
  md->Move(0, y, w, h);
  img->Move(0, y, w, h);
  if (find->IsOpen()) {
    float fw = std::min(find->Width(), W() - 30);
    SetWindowPos(find->hwnd, HWND_TOP, Px(W() - fw - 18), y, Px(fw), Px(find->Height()), SWP_SHOWWINDOW | SWP_NOACTIVATE);
  }
}

static wchar_t DocIcon(Doc* d, D2D1_COLOR_F& col) {
  wstring e = PathExt(d->path);
  col = g_theme.fgMuted;
  if (d->kind == DocKind::Preview) return col = Hex(0x519ABA), ic::OpenPreview;
  if (d->kind == DocKind::Diff) return col = Hex(0xE2C08D), ic::Diff;
  if (d->kind == DocKind::Huge) return col = Hex(0xCBCB41), ic::Database;
  if (d->kind == DocKind::Image || e == L"svg") return col = Hex(0xA074C4), ic::FileMedia;
  if (e == L"md" || e == L"markdown") return col = Hex(0x519ABA), ic::Markdown;
  if (e == L"json" || e == L"jsonc") return col = Hex(0xCBCB41), ic::Json;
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

void EditorGroup::LayoutTabs() {
  tabRects_.clear();
  auto* f = gfx::Fmt(gfx::Role::UI);
  float x = 0;
  for (auto& t : tabs) {
    float w = std::clamp(gfx::TextWidth(t->title, f) + 62, 80.f, 320.f);
    tabRects_.push_back({x, w});
    x += w;
  }
  float avail = W() - 70;
  tabScroll_ = std::clamp(tabScroll_, 0.f, std::max(0.f, x - avail));
}

void EditorGroup::Paint(Canvas& c) {
  bool activeGroup = g_wb->ActiveGroup() == this;
  float th = TabsH();
  c.Fill(0, 0, W(), th, g_theme.tabBg);
  c.Line(0, th - 0.5f, W(), th - 0.5f, g_theme.border);
  if (tabRects_.size() != tabs.size()) LayoutTabs();
  float avail = W() - 70;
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
    c.Text(d->title, x + 30, 0, w - 58, th, tc, i == previewTab ? italic.Get() : f);
    float cx = x + w - 18, cy = th / 2;
    bool showClose = act || i == hoverTab_;
    if (showClose && i == hoverTab_ && hoverClose_) c.FillRound(cx - 9, cy - 9, 18, 18, 3, g_theme.hover);
    if (d->dirty && !(i == hoverTab_ && hoverClose_)) c.Icon(ic::Dot, cx, cy, g_theme.fg, gfx::Role::IconSmall);
    else if (showClose) c.Icon(ic::Close, cx, cy, g_theme.fg, gfx::Role::IconSmall);
  }
  c.PopClip();
  // actions: split, preview (markdown), more
  Doc* cur = Current();
  bool isMd = Previewable(cur);
  float ax = W() - 26;
  auto action = [&](int id, wchar_t g) {
    if (hoverAction_ == id) c.FillRound(ax - 11, th / 2 - 11, 22, 22, 4, g_theme.hover);
    c.Icon(g, ax, th / 2, g_theme.fgMuted, gfx::Role::IconSmall);
    ax -= 26;
  };
  action(0, ic::Split);
  if (isMd) action(1, ic::OpenPreview);
  // content placeholder
  float cy = th;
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
  } else if (cur->binary || cur->loading || (cur->kind == DocKind::Text && !cur->sdoc)) {
    c.Fill(0, cy, W(), H() - cy, g_theme.editorBg);
    wstring msg = cur->loading ? L"正在加载 " + FormatSize(cur->size) + L"..." : L"此文件是二进制文件或使用了不受支持的文本编码，因此不在编辑器中显示。";
    c.Text(msg, 20, cy + 20, W() - 40, 30, g_theme.fgMuted, gfx::Fmt(gfx::Role::UI), DWRITE_TEXT_ALIGNMENT_CENTER);
  }
}

int EditorGroup::HitTab(float x, float y, bool* onClose) const {
  if (y < 0 || y >= TabsH() || x >= W() - 70) return -1;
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
  if (y >= TabsH() || x < W() - 70) return -1;
  int idx = (int)((W() - 13 - x) / 26);
  Doc* cur = Current();
  bool isMd = Previewable(cur);
  if (idx == 0) return 0;
  if (idx == 1 && isMd) return 1;
  return -1;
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
    if (a != hoverAction_ && a >= 0) ShowTip(hwnd, a == 0 ? L"向右拆分编辑器 (Ctrl+\\)" : L"打开侧边预览 (Ctrl+K V)");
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
  if (a == 1 && b == 0) {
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
  }
}

void EditorGroup::ShowEditorMenu() {
  Doc* d = Current();
  if (!d) return;
  bool hasSel = sci(SCI_GETSELECTIONEMPTY) == 0;
  bool ro = sci(SCI_GETREADONLY) != 0;
  HMENU m = CreatePopupMenu();
  bool code = d->kind == DocKind::Text && !d->plain;
  if (code) {
    AppendMenuW(m, MF_STRING, 10, L"转到定义\tF12");
    AppendMenuW(m, MF_STRING, 11, L"查找所有引用\tShift+F12");
    AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 12, L"重命名符号\tF2");
    AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 13, L"更改所有匹配项\tCtrl+F2");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  }
  AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 1, L"剪切\tCtrl+X");
  AppendMenuW(m, MF_STRING, 2, L"复制\tCtrl+C");
  AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 3, L"粘贴\tCtrl+V");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 4, L"全选\tCtrl+A");
  AppendMenuW(m, MF_STRING | (ro ? MF_GRAYED : 0), 5, L"切换行注释\tCtrl+/");
  AppendMenuW(m, MF_STRING, 6, L"选择所有匹配项\tCtrl+Shift+L");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 7, L"命令面板...\tCtrl+Shift+P");
  if (!d->path.empty()) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 8, L"复制路径");
    AppendMenuW(m, MF_STRING, 9, L"在文件资源管理器中显示");
  }
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  switch (cmd) {
    case 1: sci(SCI_CUTALLOWLINE); break;
    case 10: cmds::Run(L"editor.goToDefinition"); break;
    case 11: cmds::Run(L"editor.findReferences"); break;
    case 12: RenameSymbol(); break;
    case 13: SelectAllOccurrences(); break;
    case 2: sci(SCI_COPYALLOWLINE); break;
    case 3: sci(SCI_PASTE); break;
    case 4: sci(SCI_SELECTALL); break;
    case 5: ToggleComment(); break;
    case 6: SelectAllOccurrences(); break;
    case 7: cmds::Run(L"workbench.showCommands"); break;
    case 8: SetClipboardText(hwnd, d->path); break;
    case 9: RevealInExplorer(d->path); break;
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
  return 0;
}

void EditorGroup::OnNotify(void* p) {
  auto* n = (SCNotification*)p;
  Doc* d = attached_;
  switch (n->nmhdr.code) {
    case SCN_SAVEPOINTLEFT:
    case SCN_SAVEPOINTREACHED:
      if (d) {
        d->dirty = n->nmhdr.code == SCN_SAVEPOINTLEFT;
        if (d->dirty) {
          int i = IndexOf(d);
          if (i == previewTab) previewTab = -1;
        }
        g_wb->DocChanged(d);
      }
      break;
    case SCN_UPDATEUI:
      if (n->updated & (SC_UPDATE_SELECTION | SC_UPDATE_CONTENT)) {
        g_wb->UpdateStatus();
        UpdateBraces();
        SetTimer(hwnd, TIMER_OCCUR, 200, nullptr);
      }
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
          SetTimer(hwnd, TIMER_SEMANTIC, 400, nullptr);
          if (d->gitBaseState == 2) SetTimer(hwnd, TIMER_GITDIFF, 300, nullptr);
          if (Previewable(d))
            for (int g = 0; g < g_wb->GroupCount(); g++) g_wb->Group(g)->RefreshPreviews(d);
          if (find->IsOpen()) SetTimer(hwnd, TIMER_FINDCOUNT, 300, nullptr);
        }
      }
      break;
    case SCN_CHARADDED:
      OnCharAdded(n->ch);
      if (n->ch < 128 && (isalnum(n->ch) || n->ch == '_' || n->ch == '$') && !sci(SCI_AUTOCACTIVE) &&
          sci(SCI_GETSELECTIONS) == 1)
        TriggerSuggest(false);
      break;
    case SCN_FOCUSIN: g_wb->SetActiveGroup(this); break;
    case SCN_ZOOM: UpdateMargin(true); break;
    case SCN_DWELLSTART:
      if (n->position >= 0 && GetForegroundWindow() == g_mainHwnd) ShowDefinitionTip(n->position);
      break;
    case SCN_DWELLEND: sci(SCI_CALLTIPCANCEL); break;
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
  else if (id == TIMER_FINDCOUNT) {
    UpdateFindCount();
    HighlightFindVisible();
  }
}

void EditorGroup::RefreshPreviews(Doc* src) {
  Doc* cur = Current();
  if (cur && cur->kind == DocKind::Preview && cur->source.lock().get() == src) SetTimer(hwnd, TIMER_MDREFRESH, 250, nullptr);
}

void EditorGroup::SyncPreview(Doc* src, int line) {
  Doc* cur = Current();
  if (cur && cur->kind == DocKind::Preview && cur->source.lock().get() == src) md->ScrollToSourceLine(line);
}

void EditorGroup::UpdateMargin(bool force) {
  sptr_t lines = sci(SCI_GETLINECOUNT);
  int digits = std::max(3, (int)std::to_string(lines).size());
  if (!force && digits == marginDigits_) return;
  marginDigits_ = digits;
  string sample = "_" + string(digits, '9');
  int w = (int)sci.S(SCI_TEXTWIDTH, STYLE_LINENUMBER, sample.c_str());
  sci(SCI_SETMARGINWIDTHN, 0, w + Px(10));
  sci(SCI_SETMARGINWIDTHN, 2, Px(16));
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
  if (d->plain || !settings::GetBool(L"editor", L"autoClosingBrackets", true)) return;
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
  if (d->kind == DocKind::Huge) return huge->HasSelection() ? huge->SelectedText() : L"";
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
  for (int k = 0; k < 5; k++) {
    sci(SCI_SETINDICATORCURRENT, kIndSem + k);
    sci(SCI_INDICATORCLEARRANGE, from, to - from);
  }
  for (auto& s : spans) {
    int k = (int)s.sem - 1;  // Function, Type, Variable, Property, Constant
    if (k < 0 || k > 4) continue;
    sci(SCI_SETINDICATORCURRENT, kIndSem + k);
    sci(SCI_INDICATORFILLRANGE, s.pos, s.len);
  }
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

bool EditorGroup::GoToDefinitionAt(sptr_t pos) {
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
  if (locs.size() == 1) g_wb->GoToLocation(locs[0], cur);
  else g_wb->PickLocation(locs, Widen(sci.Text(ws, we)), cur);
  return true;
}

// #include "x.h", import ... from './x', require('x'), import a.b (Python), mod x; (Rust), source x (shell)
bool EditorGroup::OpenImportAt(sptr_t pos) {
  Doc* d = attached_;
  if (!d) return false;
  sptr_t line = sci(SCI_LINEFROMPOSITION, pos);
  string L = sci.LineText(line);
  int col = (int)(pos - sci(SCI_POSITIONFROMLINE, line));
  string spec;
  std::vector<string> exts{""};
  const wchar_t* id = d->lang ? d->lang->id : L"";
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
  if (!d->path.empty()) bases.push_back(PathParent(d->path));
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
  if (st < 0 || st > 255 || !identStyles_[st]) return;
  sptr_t ws = -1, we = -1;
  auto locs = DefinitionsAt(pos, &ws, &we);
  if (locs.empty()) return;
  const sym::Location& l = locs[0];
  string code = l.path.empty() ? sci.LineText(l.s.line) : FileLine(l.path, l.s.line);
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
  } else if (l.s.pos != (int)ws) {
    where = "\n第 " + std::to_string(l.s.line + 1) + " 行";
  } else
    return;  // hovering the definition itself
  if (locs.size() > 1) where += "  (+" + std::to_string(locs.size() - 1) + ")";
  string tip = head + "\n" + code + where;
  sci.S(SCI_CALLTIPSHOW, ws, tip.c_str());
}

LRESULT CALLBACK EditorGroup::SciSubclass(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
  auto* self = (EditorGroup*)ref;
  auto ctrlOnly = [] { return (GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000) && !(GetKeyState(VK_SHIFT) & 0x8000); };
  auto probe = [self](POINT pt) {
    sptr_t pos = self->sci(SCI_POSITIONFROMPOINTCLOSE, pt.x, pt.y);
    sptr_t ws, we;
    bool member;
    if (pos < 0 || !self->WordAt(pos, ws, we, member)) return self->SetLink(-1, -1);
    if (ws == self->linkStart_) return;
    int st = (int)self->sci(SCI_GETSTYLEINDEXAT, pos);
    bool ident = st >= 0 && st < 256 && self->identStyles_[st];
    if (ident && !self->DefinitionsAt(pos).empty()) self->SetLink(ws, we);
    else self->SetLink(-1, -1);
  };
  switch (msg) {
    case WM_MOUSEMOVE:
      if ((wp & MK_CONTROL) && !(wp & (MK_LBUTTON | MK_SHIFT)) && ctrlOnly()) probe({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
      else if (self->linkStart_ >= 0) self->SetLink(-1, -1);
      break;
    case WM_KEYDOWN:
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
      break;
    case WM_SETCURSOR:
      if (self->linkStart_ >= 0 && LOWORD(lp) == HTCLIENT) {
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return TRUE;
      }
      break;
    case WM_LBUTTONDOWN:
      if ((wp & MK_CONTROL) && !(wp & MK_SHIFT) && ctrlOnly() && self->linkStart_ >= 0) {
        sptr_t pos = self->linkStart_;
        self->SetLink(-1, -1);
        SetFocus(h);
        self->GoToDefinitionAt(pos);
        return 0;
      }
      break;
    case WM_NCDESTROY: RemoveWindowSubclass(h, &EditorGroup::SciSubclass, 1); break;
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
  if (d->kind == DocKind::Huge) {
    huge->GotoLine(line > 0 ? line - 1 : 0, col > 0 ? col - 1 : 0);
    if (focus) huge->Focus();
    return;
  }
  if (d->kind == DocKind::Preview || d->kind == DocKind::Image) return;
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
  Cursor c = GetCursor();
  return c.valid ? (int)c.line : 0;
}

int EditorGroup::LineCount() const {
  Doc* d = Current();
  if (!d) return 0;
  if (d->kind == DocKind::Huge) return (int)std::min<uint64_t>(d->huge->LineCount(), INT_MAX);
  if (attached_ == d) return (int)sci(SCI_GETLINECOUNT);
  return 0;
}

bool EditorGroup::Save(Doc* d, bool saveAs) {
  if (!d) return false;
  if (d->kind == DocKind::Preview || d->kind == DocKind::Diff || d->kind == DocKind::Image || d->binary) return false;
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
  if (d->kind == DocKind::Huge) {
    if (!d->huge->Edited() && target == d->path) return true;
    g_wb->Notify(L"正在保存 " + PathName(target) + L"...");
    std::weak_ptr<Doc> wd = g_wb->Share(d);
    d->huge->SaveAsync(target, [wd, target](bool ok, wstring err) {
      DocPtr dp = wd.lock();
      if (!dp) return;
      if (!ok) {
        g_wb->Notify(L"保存失败: " + err, 2);
        return;
      }
      dp->path = target;
      dp->title = PathName(target);
      dp->dirty = false;
      dp->mtime = FileTime(target);
      g_wb->DocChanged(dp.get());
      g_wb->Notify(L"已保存 " + target);
    });
    return true;
  }
  if (d->kind == DocKind::Text && !d->readOnly && d->sdoc) {
    EditorGroup* owner = nullptr;
    for (int g = 0; g < g_wb->GroupCount() && !owner; g++)
      if (g_wb->Group(g)->attached_ == d) owner = g_wb->Group(g);
    if (owner) owner->ApplySaveFixes(owner->sci);
    else {
      Sci& h = HelperSci();
      h(SCI_SETDOCPOINTER, 0, d->sdoc);
      ApplySaveFixes(h);
      h(SCI_SETDOCPOINTER, 0, 0);
    }
  }
  string text = DocText(d);
  string bytes = FromUtf8(text, d->fmt);
  // Encoding round-trip check for legacy code pages.
  if (d->fmt.enc == Enc::ANSI) {
    BOOL lossy = FALSE;
    wstring w = Widen(text);
    WideCharToMultiByte(d->fmt.cp, WC_NO_BEST_FIT_CHARS, w.data(), (int)w.size(), nullptr, 0, nullptr, &lossy);
    if (lossy && g_wb->Ask(L"文件中有无法用 " + EncName(d->fmt) + L" 表示的字符。改用 UTF-8 保存吗？", MB_YESNO | MB_ICONWARNING) == IDYES) {
      d->fmt.enc = Enc::UTF8;
      d->fmt.cp = CP_UTF8;
      bytes = text;
    }
  }
  wstring err;
  if (!WriteAtomic(target, bytes, &err)) {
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
  g_wb->DocChanged(d);
  return true;
}

void EditorGroup::Reload(Doc* d) {
  if (!d || d->path.empty() || d->kind != DocKind::Text) return;
  string data;
  if (!ReadAll(d->path, data)) return;
  if (data.size() >= kHugeLimit) return;
  TextFormat f = DetectFormat(data.data(), data.size(), false);
  string u = ToUtf8(data.data(), data.size(), f);
  d->fmt = f;
  d->mtime = FileTime(d->path);
  d->size = data.size();
  d->deleted = false;
  Sci& s = attached_ == d ? sci : HelperSci();
  if (&s == &HelperSci()) s(SCI_SETDOCPOINTER, 0, d->sdoc);
  sptr_t first = s(SCI_GETFIRSTVISIBLELINE), pos = s(SCI_GETCURRENTPOS);
  bool ro = s(SCI_GETREADONLY) != 0;
  s(SCI_SETREADONLY, 0);
  s(SCI_SETUNDOCOLLECTION, 0);
  s(SCI_SETTEXT, 0, (sptr_t)u.c_str());
  s(SCI_SETUNDOCOLLECTION, 1);
  s(SCI_EMPTYUNDOBUFFER);
  s(SCI_SETSAVEPOINT);
  s(SCI_SETREADONLY, ro);
  s(SCI_SETEOLMODE, f.eol);
  s(SCI_GOTOPOS, std::min(pos, s(SCI_GETLENGTH)));
  s(SCI_SETFIRSTVISIBLELINE, first);
  if (&s == &HelperSci()) s(SCI_SETDOCPOINTER, 0, 0);
  d->dirty = false;
  g_wb->DocChanged(d);
}

void EditorGroup::SetLanguage(const Lang* l) {
  Doc* d = Current();
  if (!d || !l) return;
  d->lang = l;
  if (attached_ == d) ApplyDocLang(d);
  g_wb->UpdateStatus();
  Invalidate();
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
  if (l1 == l2) l1 = 0, l2 = sci(SCI_GETLINECOUNT) - 1;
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

// F2: renames the identifier under the caret in the current file. A parameter or local variable is renamed
// within its scope; other names everywhere in the file, outside comments and strings.
void EditorGroup::RenameSymbol() {
  Doc* d = attached_;
  if (!d || d->readOnly || d->kind != DocKind::Text) return;
  sptr_t pos = sci(SCI_GETCURRENTPOS), ws, we;
  bool member;
  if (!WordAt(pos, ws, we, member) && !(pos > 0 && WordAt(pos - 1, ws, we, member))) {
    g_wb->Notify(L"光标处没有可重命名的标识符", 1);
    return;
  }
  string old = sci.Text(ws, we);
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

void EditorGroup::TriggerSuggest(bool manual) {
  Doc* d = attached_;
  if (!d || d->readOnly || d->kind != DocKind::Text || d->binary || sci(SCI_GETSELECTIONS) > 1) return;
  if (!manual && !settings::GetBool(L"editor", L"quickSuggestions", true)) return;
  sptr_t len = sci(SCI_GETLENGTH);
  if (len > kSymsLimit) return;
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
  if (prefix.size() >= 2 && sym::Supported(d->lang)) {  // workspace symbols
    int taken = 0;
    sym::ForEach([&](const wstring&, const sym::Symbol& s) {
      if (s.local || !lowerPrefix(s.name, prefix)) return true;
      add(s.name, ImageFor(s.kind), 15);
      return ++taken < 400;
    });
  }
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
  sci.S(SCI_AUTOCSHOW, pos - ws, items.c_str());
}

// ---------------------------------------------------------------- change markers (git quick diff)
void EditorGroup::RefreshGitBase(Doc* d) {
  if (!d || d->path.empty() || d->kind != DocKind::Text || d->binary || d->gitBaseState == 1) return;
  auto refreshViews = [](Doc* doc) {
    for (int g = 0; g < g_wb->GroupCount(); g++)
      if (g_wb->Group(g)->attached_ == doc) g_wb->Group(g)->UpdateChangeMarkers();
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
  GitAsync(st->top, L"show " + QuoteArg(L":" + rel), [wd, refreshViews](ProcResult r) {
    DocPtr dp = wd.lock();
    if (!dp) return;
    if (r.ok()) {
      dp->gitBase = ToUtf8(r.out.data(), r.out.size(), dp->fmt);
      dp->gitBaseState = 2;
    } else {
      dp->gitBase.clear();
      dp->gitBaseState = 3;
    }
    refreshViews(dp.get());
  });
}

void EditorGroup::UpdateChangeMarkers() {
  Doc* d = attached_;
  for (int m = 20; m <= 22; m++) sci(SCI_MARKERDELETEALL, m);
  if (!d || d->gitBaseState != 2) return;
  sptr_t len = sci(SCI_GETLENGTH);
  if (len > kSymsLimit) return;
  std::string_view cur((const char*)sci(SCI_GETCHARACTERPOINTER), (size_t)len);
  auto r = linediff::Diff(linediff::SplitLines(d->gitBase), linediff::SplitLines(cur), 1000);
  for (size_t i = 0; i < r.lines.size(); i++)
    if (r.lines[i] != linediff::Mark::None) sci(SCI_MARKERADD, i, r.lines[i] == linediff::Mark::Added ? 20 : 21);
  sptr_t lines = sci(SCI_GETLINECOUNT);
  for (int at : r.deletedAt) sci(SCI_MARKERADD, std::clamp<sptr_t>(at, 0, lines - 1), 22);
}
