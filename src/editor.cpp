#include "editor.h"

#include <ILoader.h>

#include "chrome.h"
#include "commands.h"
#include "findbar.h"
#include "hugeview.h"
#include "languages.h"
#include "markdown.h"
#include "settings.h"
#include "workbench.h"

enum { TIMER_OCCUR = 1, TIMER_MDREFRESH = 2, TIMER_FINDCOUNT = 3 };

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
  huge = std::make_unique<HugeView>();
  huge->Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  huge->onState = [this] { g_wb->UpdateStatus(); };
  huge->onFocus = [this] { g_wb->SetActiveGroup(this); };
  md = std::make_unique<MarkdownView>();
  md->Create(hwnd, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
  find = std::make_unique<FindBar>();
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
  sci(SCI_SETWHITESPACESIZE, 1);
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
  ApplyLang(sci, d->kind == DocKind::Diff ? LangById(L"diff") : d->lang, d->plain, g_wb->editorZoom);
  sci(SCI_SETCARETLINEVISIBLEALWAYS, 1);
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
  bool showSci = false, showHuge = false, showMd = false;
  if (d) {
    if (d->kind == DocKind::Huge) showHuge = true;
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
  ShowWindow(sci.hwnd, showSci ? SW_SHOWNA : SW_HIDE);
  huge->Show(showHuge);
  md->Show(showMd);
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
  else if (d->kind == DocKind::Preview) md->Focus();
  else if (attached_ == d) SetFocus(sci.hwnd);
  else SetFocus(hwnd);
}

bool EditorGroup::EditorFocused() const {
  HWND f = GetFocus();
  return f && (f == sci.hwnd || f == huge->hwnd || f == md->hwnd || f == hwnd || IsChild(find->hwnd, f) || f == find->hwnd);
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
  bool isMd = cur && cur->lang && wcscmp(cur->lang->id, L"markdown") == 0 && cur->kind == DocKind::Text;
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
  bool isMd = cur && cur->lang && wcscmp(cur->lang->id, L"markdown") == 0 && cur->kind == DocKind::Text;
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
  if (d->lang && wcscmp(d->lang->id, L"markdown") == 0 && d->kind == DocKind::Text)
    AppendMenuW(m, MF_STRING, 9, L"打开预览");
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
  AppendMenuW(m, MF_STRING | (hasSel && !ro ? 0 : MF_GRAYED), 1, L"剪切\tCtrl+X");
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
    case 1: sci(SCI_CUT); break;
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
          if (d->lang && wcscmp(d->lang->id, L"markdown") == 0)
            for (int g = 0; g < g_wb->GroupCount(); g++) g_wb->Group(g)->RefreshPreviews(d);
          if (find->IsOpen()) SetTimer(hwnd, TIMER_FINDCOUNT, 300, nullptr);
        }
      }
      break;
    case SCN_CHARADDED: OnCharAdded(n->ch); break;
    case SCN_FOCUSIN: g_wb->SetActiveGroup(this); break;
    case SCN_ZOOM: UpdateMargin(true); break;
  }
}

void EditorGroup::Timer(UINT_PTR id) {
  KillTimer(hwnd, id);
  if (id == TIMER_OCCUR) HighlightOccurrences();
  else if (id == TIMER_MDREFRESH) md->Refresh();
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
  if (d->kind == DocKind::Preview) return;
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
  if (d->kind == DocKind::Preview || d->kind == DocKind::Diff || d->binary) return false;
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
