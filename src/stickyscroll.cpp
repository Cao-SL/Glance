// Sticky scroll: see stickyscroll.h.
#include "stickyscroll.h"

#include <SciLexer.h>
#include <windowsx.h>

#include <chrono>

#include "editor.h"
#include "gfx.h"
#include "languages.h"
#include "settings.h"
#include "workbench.h"

namespace {
constexpr UINT_PTR kEditorSubclass = 0x5713C1;  // (EditorGroup uses id 1 on the same window)
constexpr UINT_PTR kViewSubclass = 0x5713C2;
constexpr int kMaxChain = 64;      // deeper nesting than this is not followed
constexpr int kBlankLook = 200;    // lines looked at past blank lines for the next text line
constexpr sptr_t kReopenLook = 3000;  // lines looked at above for an "else" of a scope (Reopened)
constexpr int kHeadingLook = 20000;  // Markdown: lines looked back at for the headings above

bool g_enabled = true, g_enabledRead = false;
int g_maxLines = 0;

const wchar_t kBoxClass[] = L"GlanceStickyScroll";

void RegisterBox(WNDPROC proc) {
  static bool done = false;
  if (done) return;
  done = true;
  WNDCLASSEXW wc{sizeof(wc)};
  wc.lpfnWndProc = proc;
  wc.hInstance = g_hInst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = kBoxClass;
  RegisterClassExW(&wc);
}

COLORREF Blend(uint32_t base, uint32_t over, float a) {
  auto ch = [&](int s) {
    float b = (float)((base >> s) & 255), o = (float)((over >> s) & 255);
    return (int)(b + (o - b) * a + 0.5f);
  };
  return RGB(ch(16), ch(8), ch(0));
}

// The window's own WS_VISIBLE (IsWindowVisible is false for every view while the box is hidden)
bool Visible(HWND h) { return (GetWindowLongPtrW(h, GWL_STYLE) & WS_VISIBLE) != 0; }

bool StartsWith(const Sci& s, sptr_t pos, sptr_t end, const char* token) {
  if (!token || !*token) return false;
  for (const char* t = token; *t; t++, pos++)
    if (pos >= end || (char)s(SCI_GETCHARAT, pos) != *t) return false;
  return true;
}
}  // namespace

// ---------------------------------------------------------------- settings
bool StickyScroll::Enabled() {
  if (!g_enabledRead) {
    g_enabled = settings::GetBool(L"editor", L"stickyScroll", true);
    g_enabledRead = true;
  }
  return g_enabled;
}

void StickyScroll::SetEnabled(bool on) {
  g_enabled = on;
  g_enabledRead = true;
  settings::SetBool(L"editor", L"stickyScroll", on);
  if (!g_wb) return;
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (auto* s = g_wb->Group(i)->sticky.get()) s->Update(true);
}

int StickyScroll::MaxLines() {
  if (!g_maxLines) g_maxLines = std::clamp(settings::GetInt(L"editor", L"stickyScrollMaxLines", 5), 1, 10);
  return g_maxLines;
}

// ---------------------------------------------------------------- lifetime
StickyScroll::StickyScroll(EditorGroup* g) : g_(g) {
  next_.reserve(16);
  chain_.reserve(kMaxChain);
  tmp_.reserve(kMaxChain);
  memo_.reserve(kMaxChain);
  reopen_.reserve(kMaxChain);
  heads_.reserve(256);
  // Every change of what the editor shows ends in a paint: the pins are checked then (before, and after the
  // paint has lexed the lines it shows), and when the editor is resized.
  SetWindowSubclass(g_->sci.hwnd, &job::UiSubclass<&StickyScroll::EditorProc>, kEditorSubclass, (DWORD_PTR)this);
}

StickyScroll::~StickyScroll() {
  if (g_->sci.hwnd && IsWindow(g_->sci.hwnd)) RemoveWindowSubclass(g_->sci.hwnd, &job::UiSubclass<&StickyScroll::EditorProc>, kEditorSubclass);
  Destroy();
}

void StickyScroll::Destroy() {
  // (destroying a Scintilla view releases its reference to the document)
  if (box_ && IsWindow(box_)) DestroyWindow(box_);
  box_ = nullptr;
  views_.clear();
  shownLine_.clear();
  pins_.clear();
  doc_ = 0;
  hover_ = -1;
  tracking_ = false;
  propsApplied_ = false;
  key_ = {};
}

LRESULT CALLBACK StickyScroll::EditorProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
  auto* self = (StickyScroll*)ref;
  switch (msg) {
    case WM_PAINT: {
      self->Update();
      LRESULT r = DefSubclassProc(h, msg, wp, lp);
      self->Update();  // (the paint lexed the lines it showed: their fold levels may be new)
      return r;
    }
    case WM_SIZE: {
      LRESULT r = DefSubclassProc(h, msg, wp, lp);
      self->Update();
      return r;
    }
    case WM_KEYDOWN:
    case WM_CHAR:
    case WM_IME_COMPOSITION:
      self->typed_ = true;  // (an edit typed here: its caret is revealed, unlike that of a reload)
      break;
    case WM_NCDESTROY:
      RemoveWindowSubclass(h, &job::UiSubclass<&StickyScroll::EditorProc>, kEditorSubclass);
      self->box_ = nullptr;  // (destroyed with its parent)
      self->views_.clear();
      break;
  }
  return DefSubclassProc(h, msg, wp, lp);
}

// ---------------------------------------------------------------- scopes
// 0: nothing to pin (no document, a large file without lexing, a language that does not fold, a diff)
int StickyScroll::Mode() const {
  Doc* d = g_->Attached();
  if (!Enabled() || !d || d->plain || d->kind != DocKind::Text || !d->lang || !d->lang->lexer) return 0;
  if (!wcscmp(d->lang->id, L"markdown")) return 2;
  return g_->sci(SCI_GETPROPERTYINT, (uptr_t)"fold", 0) ? 1 : 0;
}

bool StickyScroll::Blank(sptr_t line) const {
  const Sci& m = g_->sci;
  return m(SCI_GETLINEINDENTPOSITION, line) >= m(SCI_GETLINEENDPOSITION, line);
}

int StickyScroll::HeadingLevel(sptr_t line) const {
  const Sci& m = g_->sci;
  sptr_t pos = m(SCI_GETLINEINDENTPOSITION, line);
  if (pos >= m(SCI_GETLINEENDPOSITION, line) || m(SCI_GETCHARAT, pos) != '#') return 0;
  int st = (int)m(SCI_GETSTYLEINDEXAT, pos);
  return st >= SCE_MARKDOWN_HEADER1 && st <= SCE_MARKDOWN_HEADER6 ? st - SCE_MARKDOWN_HEADER1 + 1 : 0;
}

// A fold header that is no scope worth pinning: a comment block, a preprocessor block (#if / #region / include
// guards), a multi-line string (Python docstrings), or a line with no text.
bool StickyScroll::Skip(sptr_t header) const {
  const Sci& m = g_->sci;
  sptr_t pos = m(SCI_GETLINEINDENTPOSITION, header), end = m(SCI_GETLINEENDPOSITION, header);
  if (pos >= end) return true;
  int st = (int)m(SCI_GETSTYLEINDEXAT, pos);
  if (st >= 0 && st < 256 && skipStyle_[st]) return true;
  Doc* d = g_->Attached();
  return d && d->lang && (StartsWith(m, pos, end, d->lang->lineComment) || StartsWith(m, pos, end, d->lang->blockStart));
}

// The line shown for a scope: its header, or for a header that is a lone '{' (Allman style) the declaration on
// the line before it.
sptr_t StickyScroll::Shown(sptr_t header) const {
  const Sci& m = g_->sci;
  if (mode_ != 1 || header <= 0) return header;
  sptr_t pos = m(SCI_GETLINEINDENTPOSITION, header);
  if (m(SCI_GETCHARAT, pos) != '{') return header;
  sptr_t prev = header - 1;
  sptr_t a = m(SCI_GETLINEINDENTPOSITION, prev), b = m(SCI_GETLINEENDPOSITION, prev);
  while (b > a && (m(SCI_GETCHARAT, b - 1) == ' ' || m(SCI_GETCHARAT, b - 1) == '\t')) b--;
  if (b <= a) return header;
  char last = (char)m(SCI_GETCHARAT, b - 1);
  if (strchr(",;{}[]", last)) return header;  // (a list of objects, or the end of a statement)
  return prev;
}

// "} else {", "} catch (e) {", "}, {", "}).then(() => {": a line that starts with a brace closing its scope and opens
// another one. Lexilla (without fold.at.else, which would also change the editor's folding) keeps both branches in
// one fold whose header is the "if" line: the line in effect for what follows is this one.
bool StickyScroll::IsReopen(sptr_t line) const {
  const Sci& m = g_->sci;
  sptr_t pos = m(SCI_GETLINEINDENTPOSITION, line), end = m(SCI_GETLINEENDPOSITION, line);
  if (pos >= end || m(SCI_GETCHARAT, pos) != '}') return false;
  int st = (int)m(SCI_GETSTYLEINDEXAT, pos);
  if (st >= 0 && st < 256 && skipStyle_[st]) return false;  // (in a comment or a string)
  for (sptr_t p = pos + 1; p < end && p < pos + 400; p++)
    if (m(SCI_GETCHARAT, p) == '{' && m(SCI_GETSTYLEINDEXAT, p) == st) return true;
  return false;
}

// Walks back from `from` to `stop` (exclusive) over the lines directly inside the scope (nested scopes are stepped
// over by their fold parents): the last line that reopens it, or -1.
sptr_t StickyScroll::ScanReopen(sptr_t header, sptr_t from, sptr_t stop) {
  const Sci& m = g_->sci;
  int inner = (int)(m(SCI_GETFOLDLEVEL, header) & SC_FOLDLEVELNUMBERMASK) + 1;
  for (sptr_t z = from; z > stop && z > header;) {
    int lv = (int)(m(SCI_GETFOLDLEVEL, z) & SC_FOLDLEVELNUMBERMASK);
    if (lv < inner) return -1;  // (not inside the scope: its fold ended)
    if (lv > inner) {
      sptr_t p = FoldParent(z, false);  // (the header of the nested scope, or one around it)
      z = p >= 0 && p < z ? p : z - 1;
      continue;
    }
    if (IsReopen(z)) return z;
    z--;
  }
  return -1;
}

// The last "else" of the scope in the kReopenLook lines up to `below` (an "else" further up is not looked for: a
// scope with thousands of lines directly in it is shown by its header). The same whatever was asked before: the
// cache only saves walking the same lines again while scrolling.
sptr_t StickyScroll::Reopened(sptr_t header, sptr_t below) {
  if (mode_ != 1) return -1;
  sptr_t floor = std::max<sptr_t>(header, below - kReopenLook);
  // (lines not lexed yet have no fold levels: looked at, not remembered; the update after the paint asks again)
  if (below >= g_->sci(SCI_LINEFROMPOSITION, g_->sci(SCI_GETENDSTYLED))) return ScanReopen(header, below, floor);
  Reopen* r = nullptr;
  for (auto& x : reopen_)
    if (x.header == header) r = &x;
  if (!r) {
    if (reopen_.size() >= kMaxChain)  // (the least recently used goes: the outer scopes are asked at every update)
      reopen_.erase(std::min_element(reopen_.begin(), reopen_.end(), [](auto& a, auto& b) { return a.used < b.used; }));
    reopen_.push_back({header, below, ScanReopen(header, below, floor), 0});
    r = &reopen_.back();
  } else if (below > r->upTo) {  // further down: the lines after upTo, else what was found before (if in reach)
    sptr_t z = ScanReopen(header, below, std::max(floor, r->upTo));
    r->at = z >= 0 ? z : r->at > floor ? r->at : -1;
    r->upTo = below;
  } else if (below < r->upTo) {  // further up: what was found before if it is above, else look again
    r->at = r->at >= 0 && r->at <= below ? (r->at > floor ? r->at : -1) : ScanReopen(header, below, floor);
    r->upTo = below;
  }
  r->used = ++reopenTick_;
  return r->at;
}

// Fold parent of a line; for headers (asked again for every slot) remembered within one computation.
sptr_t StickyScroll::FoldParent(sptr_t line, bool header) {
  if (header)
    for (auto& [l, p] : memo_)
      if (l == line) return p;
  sptr_t p = g_->sci(SCI_GETFOLDPARENT, line);
  if (p >= line) p = -1;
  if (header && memo_.size() < kMaxChain * 2) memo_.push_back({line, p});
  return p;
}

void StickyScroll::Chain(sptr_t n) {
  chain_.clear();
  if (mode_ == 2) {
    // headings above n with decreasing levels (heads_ holds every heading up to the last line asked for); a
    // heading at n itself ends the sections of its level and deeper
    int level = HeadingLevel(n);
    if (!level) level = 7;
    for (size_t k = heads_.size(); k-- > 0 && level > 1;) {
      auto [line, lv] = heads_[k];
      if (line >= n || lv >= level) continue;
      level = lv;
      chain_.push_back({line, line});
    }
  } else {
    sptr_t p = FoldParent(n, false), below = n;
    while (p >= 0 && (int)chain_.size() < kMaxChain) {
      if (!Skip(p)) {
        // in an "else" branch: that line, as a scope of its own (an "else" at n itself still closes the "if": shown
        // as long as that brace is to come, like any closing brace)
        sptr_t z = Reopened(p, below == n ? n - 1 : below);
        chain_.push_back(z >= 0 ? Pin{z, z} : Pin{p, Shown(p)});
      }
      below = p;
      p = FoldParent(p, true);
    }
  }
  std::reverse(chain_.begin(), chain_.end());
}

// The pins for the editor's current view. Slot i covers display row top + i; it shows the next scope (outermost
// first) that encloses both the line at that row and the next line with text after it, and whose shown line is
// above that row. So a scope is pinned only while some of it is still to come below the pinned lines: it is
// released as its last line (the closing brace) reaches them, and a scope that has ended is never shown.
void StickyScroll::Compute(std::vector<Pin>& out) {
  out.clear();
  memo_.clear();
  const Sci& m = g_->sci;
  {  // the "else" lines found are kept while the text stays the same (lexing further down changes no level above)
    Doc* d = g_->Attached();
    uint64_t ver = d ? d->version : 0;
    sptr_t styled = m(SCI_GETENDSTYLED), doc = m(SCI_GETDOCPOINTER);
    if (ver != reopenVersion_ || styled < reopenStyled_ || doc != reopenDoc_) reopen_.clear();
    reopenVersion_ = ver, reopenStyled_ = styled, reopenDoc_ = doc;
  }
  sptr_t top = m(SCI_GETFIRSTVISIBLELINE), rows = m(SCI_LINESONSCREEN), lines = m(SCI_GETLINECOUNT);
  int maxPins = (int)std::min<sptr_t>(MaxLines(), std::max<sptr_t>(0, (rows - 1) / 2));  // (half the view stays text)
  if (maxPins <= 0 || lines < 2) return;
  sptr_t lastRow = m(SCI_VISIBLEFROMDOCLINE, lines - 1) + m(SCI_WRAPCOUNT, lines - 1) - 1;
  // the line with text after each slot's line
  sptr_t ns[16], ls[16];
  int slots = 0;
  for (int i = 0; i < maxPins; i++) {
    sptr_t row = top + i;
    if (row > lastRow) break;
    sptr_t L = m(SCI_DOCLINEFROMVISIBLE, row), n = -1;
    for (sptr_t k = L + 1; k < lines && k <= L + kBlankLook; k++)
      if (!Blank(k)) {
        n = k;
        break;
      }
    if (n < 0) break;  // (only blank lines left)
    ls[slots] = L;
    ns[slots++] = n;
  }
  if (!slots) return;
  if (mode_ == 2) {  // the headings above the last of those lines, back to a level-1 heading above the first
    heads_.clear();
    sptr_t stop = std::max<sptr_t>(0, ns[slots - 1] - kHeadingLook);
    for (sptr_t l = ns[slots - 1] - 1; l >= stop; l--) {
      int lv = HeadingLevel(l);
      if (!lv) continue;
      if (heads_.size() >= 4096) break;
      heads_.push_back({l, lv});
      if (lv == 1 && l < ls[0]) break;
    }
    std::reverse(heads_.begin(), heads_.end());
  }
  for (int i = 0; i < slots; i++) {
    Chain(ns[i]);
    tmp_.clear();
    for (auto& p : chain_)
      if (p.line < ls[i]) tmp_.push_back(p);
    if ((int)tmp_.size() <= i) break;
    bool same = true;
    for (int j = 0; j < i && same; j++) same = tmp_[j].header == out[j].header;
    if (!same) break;
    out.push_back(tmp_[i]);
  }
}

// ---------------------------------------------------------------- update
void StickyScroll::Update(bool force) {
  const Sci& m = g_->sci;
  if (!m.hwnd || !IsWindow(m.hwnd)) return;
  int mode = IsWindowVisible(m.hwnd) ? Mode() : 0;
  Doc* d = g_->Attached();
  if (!mode) {
    if (!pins_.empty() || box_) Hide();
    SetDoc(0);  // (a closed document is not kept alive by the views)
    mode_ = 0;
    key_ = {};
    caret_ = -1;
    typed_ = false;
    if (!Enabled() && box_) Destroy();  // (switched off: the views go)
    return;
  }
  RECT rc;
  GetClientRect(m.hwnd, &rc);
  Key k;
  k.doc = m(SCI_GETDOCPOINTER);
  k.top = m(SCI_GETFIRSTVISIBLELINE);
  k.maxPins = MaxLines();
  k.firstDoc = m(SCI_DOCLINEFROMVISIBLE, k.top);
  k.lastDoc = m(SCI_DOCLINEFROMVISIBLE, k.top + k.maxPins);
  k.lines = m(SCI_GETLINECOUNT);
  k.endStyled = m(SCI_GETENDSTYLED);
  k.version = d ? d->version : 0;
  k.w = rc.right;
  k.h = rc.bottom;
  k.lineH = (int)m(SCI_TEXTHEIGHT, 0);
  k.mode = mode;
  // the caret moved in this view (arrow keys, find, go to line, typing): it must not end up under the pinned lines
  // (not when the text changed otherwise: a reload or an edit in another view leaves the view where it is)
  sptr_t caret = m(SCI_GETCURRENTPOS);
  bool caretMoved = !force && caret_ >= 0 && caret != caret_ && k.doc == key_.doc &&
                    (k.version == key_.version || typed_);
  caret_ = caret;
  typed_ = false;
  if (mode != mode_ || k.doc != key_.doc) stylesDue_ = true;  // (another language: other comment styles)
  if (doc_ && doc_ != k.doc) SetDoc(k.doc);
  mode_ = mode;
  bool propsChanged = !pins_.empty() && SyncProps();
  if (!force && k == key_) {
    if (propsChanged)
      for (auto& v : views_) ApplyProps(v);
    if (caretMoved) RevealCaret();
    return;
  }
  key_ = k;
  if (stylesDue_) ReadStyles();
  Compute(next_);
  // (the same pins, but a view may have been scrolled by the edit: Scintilla keeps a view's text in place when
  // lines are inserted or deleted above its top, and a whole-text replace (reload, format) sends it to line 0)
  if (next_ != pins_ || force || propsChanged || lineH_ != k.lineH || ViewsStale()) Apply(next_);
  if (caretMoved) RevealCaret();
}

bool StickyScroll::ViewsStale() const {
  for (size_t i = 0; i < pins_.size() && i < views_.size(); i++)
    if (views_[i](SCI_GETFIRSTVISIBLELINE) != pins_[i].line) return true;
  return false;
}

// A caret moved under the pinned lines (Up at the line below them, Page Up, a find or a jump that puts its line at the
// top of the view) is scrolled down to just below them, as VS Code does. Only for the view being typed in: an edit
// made in another view of the same document moves this view's caret too.
void StickyScroll::RevealCaret() {
  Sci& m = g_->sci;
  if (revealing_ || pins_.empty() || GetFocus() != m.hwnd) return;
  revealing_ = true;
  for (int k = 0; k < 4 && !pins_.empty() && lineH_ > 0; k++) {  // (scrolling up may pin another scope: again)
    sptr_t top = m(SCI_GETFIRSTVISIBLELINE);
    int y = (int)m(SCI_POINTYFROMPOSITION, 0, m(SCI_GETCURRENTPOS));
    int cover = (int)pins_.size() * lineH_;
    if (y < 0 || y >= cover || top <= 0) break;
    m(SCI_SETFIRSTVISIBLELINE, std::max<sptr_t>(0, top - (cover - y + lineH_ - 1) / lineH_));
    Update(true);
  }
  caret_ = m(SCI_GETCURRENTPOS);
  revealing_ = false;
}

void StickyScroll::StylesChanged() {
  stylesDue_ = true;
  if (!pins_.empty()) Update(true);
  if (box_) InvalidateRect(box_, nullptr, FALSE);  // (the shadow's colours are the theme's)
}

void StickyScroll::Hide() {
  pins_.clear();
  if (box_) ShowWindow(box_, SW_HIDE);
  SetHover(-1);
}

// ---------------------------------------------------------------- views
void StickyScroll::EnsureBox() {
  if (box_) return;
  RegisterBox(job::UiProc<&StickyScroll::BoxProc>);
  box_ = CreateWindowExW(0, kBoxClass, L"", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0, 0, 1, 1, g_->sci.hwnd,
                         nullptr, g_hInst, nullptr);
  SetWindowLongPtrW(box_, GWLP_USERDATA, (LONG_PTR)this);
}

Sci& StickyScroll::View(int i) {
  EnsureBox();
  while ((int)views_.size() <= i) {
    Sci v;
    if (!v.Create(box_, WS_CHILD | WS_CLIPSIBLINGS)) break;
    const Sci& m = g_->sci;
    SetWindowLongPtrW(v.hwnd, GWLP_ID, (LONG_PTR)views_.size() + 1);
    RevokeDragDrop(v.hwnd);  // (text or files dropped here go to the editor)
    SetWindowSubclass(v.hwnd, &job::UiSubclass<&StickyScroll::ViewProc>, kViewSubclass, (DWORD_PTR)this);
    v(SCI_SETTECHNOLOGY, m(SCI_GETTECHNOLOGY));
    v(SCI_SETBUFFEREDDRAW, m(SCI_GETBUFFEREDDRAW));
    v(SCI_SETFONTQUALITY, m(SCI_GETFONTQUALITY));
    char locale[64] = {};
    if (m(SCI_GETFONTLOCALE, 0, 0) < (sptr_t)sizeof(locale)) {
      m(SCI_GETFONTLOCALE, 0, (sptr_t)locale);
      v.S(SCI_SETFONTLOCALE, 0, locale);
    }
    v(SCI_USEPOPUP, SC_POPUP_NEVER);
    v(SCI_SETHSCROLLBAR, 0);
    v(SCI_SETVSCROLLBAR, 0);
    v(SCI_SETMODEVENTMASK, 0);  // (no notifications: nothing listens)
    v(SCI_SETIDLESTYLING, SC_IDLESTYLING_NONE);
    v(SCI_SETCARETSTYLE, CARETSTYLE_INVISIBLE);
    v(SCI_SETCARETLINEVISIBLEALWAYS, 1);  // (the hover background: the caret line's colour, set while hovered)
    v(SCI_SETCARETLINELAYER, SC_LAYER_UNDER_TEXT);
    v(SCI_SETCARETLINEFRAME, 0);
    v(SCI_SETENDATLASTLINE, 0);
    v(SCI_SETWRAPMODE, SC_WRAP_NONE);  // (a wrapped header shows its first display line, cut at the edge)
    v(SCI_SETSCROLLWIDTHTRACKING, 0);
    v(SCI_SETMOUSEDWELLTIME, SC_TIME_FOREVER);
    v(SCI_SETDOCPOINTER, 0, doc_);
    views_.push_back(v);
    shownLine_.push_back(-1);
    if (!styles_.empty()) ApplyStyles(views_.back());
    if (propsApplied_) ApplyProps(views_.back());
  }
  return views_[std::min<size_t>(i, views_.size() - 1)];
}

void StickyScroll::SetDoc(sptr_t doc) {
  if (doc == doc_) return;
  doc_ = doc;
  for (size_t i = 0; i < views_.size(); i++) {
    views_[i](SCI_SETDOCPOINTER, 0, doc);
    shownLine_[i] = -1;
  }
}

// The editor's styles, indicators and the comment-like styles of its lexer.
void StickyScroll::ReadStyles() {
  stylesDue_ = false;
  const Sci& m = g_->sci;
  std::vector<StyleRec> st(STYLE_MAX + 1);
  char font[256];
  for (int i = 0; i <= STYLE_MAX; i++) {
    StyleRec& r = st[i];
    r.fore = m(SCI_STYLEGETFORE, i);
    r.back = m(SCI_STYLEGETBACK, i);
    r.weight = m(SCI_STYLEGETWEIGHT, i);
    r.size = m(SCI_STYLEGETSIZEFRACTIONAL, i);
    r.caseForce = m(SCI_STYLEGETCASE, i);
    r.charset = m(SCI_STYLEGETCHARACTERSET, i);
    r.italic = m(SCI_STYLEGETITALIC, i) != 0;
    r.underline = m(SCI_STYLEGETUNDERLINE, i) != 0;
    r.eol = m(SCI_STYLEGETEOLFILLED, i) != 0;
    r.visible = m(SCI_STYLEGETVISIBLE, i) != 0;
    r.hotspot = m(SCI_STYLEGETHOTSPOT, i) != 0;
    if (m(SCI_STYLEGETFONT, i, 0) < (sptr_t)sizeof(font)) {
      font[0] = 0;
      m(SCI_STYLEGETFONT, i, (sptr_t)font);
      r.font = font;
    }
  }
  std::vector<IndicRec> in(INDICATOR_MAX + 1);
  for (int i = 0; i <= INDICATOR_MAX; i++) {
    IndicRec& r = in[i];
    r.style = m(SCI_INDICGETSTYLE, i);
    r.fore = m(SCI_INDICGETFORE, i);
    r.alpha = m(SCI_INDICGETALPHA, i);
    r.outline = m(SCI_INDICGETOUTLINEALPHA, i);
    r.under = m(SCI_INDICGETUNDER, i);
    r.hoverStyle = m(SCI_INDICGETHOVERSTYLE, i);
    r.hoverFore = m(SCI_INDICGETHOVERFORE, i);
    r.flags = m(SCI_INDICGETFLAGS, i);
    r.stroke = m(SCI_INDICGETSTROKEWIDTH, i);
  }
  // comment / preprocessor / string styles of the lexer (its lexical classes)
  std::fill(std::begin(skipStyle_), std::end(skipStyle_), false);
  if (mode_ == 1) {
    int n = (int)m(SCI_GETNAMEDSTYLES);
    char tags[256];
    for (int i = 0; i < n && i < 256; i++) {
      tags[0] = 0;
      if (m(SCI_TAGSOFSTYLE, i, 0) >= (sptr_t)sizeof(tags)) continue;
      m(SCI_TAGSOFSTYLE, i, (sptr_t)tags);
      string t = tags;
      skipStyle_[i] = t.find("comment") != string::npos || t.find("preprocessor") != string::npos ||
                      t.find("string") != string::npos;
    }
  }
  bool changed = st != styles_ || in != indics_;
  styles_ = std::move(st);
  indics_ = std::move(in);
  if (changed)
    for (auto& v : views_) ApplyStyles(v);
}

void StickyScroll::ApplyStyles(Sci& v) {
  if (styles_.empty()) return;
  auto put = [&](int i) {
    const StyleRec& r = styles_[i];
    v(SCI_STYLESETFORE, i, r.fore);
    v(SCI_STYLESETBACK, i, r.back);
    v(SCI_STYLESETWEIGHT, i, r.weight);
    v(SCI_STYLESETSIZEFRACTIONAL, i, r.size);
    v(SCI_STYLESETCASE, i, r.caseForce);
    v(SCI_STYLESETCHARACTERSET, i, r.charset);
    v(SCI_STYLESETITALIC, i, r.italic);
    v(SCI_STYLESETUNDERLINE, i, r.underline);
    v(SCI_STYLESETEOLFILLED, i, r.eol);
    v(SCI_STYLESETVISIBLE, i, r.visible);
    v(SCI_STYLESETHOTSPOT, i, r.hotspot);
    if (!r.font.empty()) v.S(SCI_STYLESETFONT, i, r.font.c_str());
  };
  put(STYLE_DEFAULT);
  v(SCI_STYLECLEARALL);
  for (int i = 0; i <= STYLE_MAX; i++)
    if (i != STYLE_DEFAULT) put(i);
  for (int i = 0; i <= INDICATOR_MAX && i < (int)indics_.size(); i++) {
    const IndicRec& r = indics_[i];
    v(SCI_INDICSETSTYLE, i, r.style);
    v(SCI_INDICSETFORE, i, r.fore);
    v(SCI_INDICSETALPHA, i, r.alpha);
    v(SCI_INDICSETOUTLINEALPHA, i, r.outline);
    v(SCI_INDICSETUNDER, i, r.under);
    v(SCI_INDICSETHOVERSTYLE, i, r.hoverStyle);
    v(SCI_INDICSETHOVERFORE, i, r.hoverFore);
    v(SCI_INDICSETFLAGS, i, r.flags);
    v(SCI_INDICSETSTROKEWIDTH, i, r.stroke);
  }
  const Sci& m = g_->sci;
  for (int e : {SC_ELEMENT_WHITE_SPACE, SC_ELEMENT_WHITE_SPACE_BACK, SC_ELEMENT_HIDDEN_LINE}) {
    if (m(SCI_GETELEMENTISSET, e)) v(SCI_SETELEMENTCOLOUR, e, m(SCI_GETELEMENTCOLOUR, e));
    else v(SCI_RESETELEMENTCOLOUR, e);
  }
  if (hover_ >= 0) SetHover(hover_);
}

bool StickyScroll::SyncProps() {
  const Sci& m = g_->sci;
  Props p;
  p.margins = std::min((int)m(SCI_GETMARGINS), 8);
  for (int i = 0; i < p.margins; i++) {
    p.widths[i] = (int)m(SCI_GETMARGINWIDTHN, i);
    p.types[i] = (int)m(SCI_GETMARGINTYPEN, i);
  }
  p.marginLeft = (int)m(SCI_GETMARGINLEFT);
  p.marginRight = (int)m(SCI_GETMARGINRIGHT);
  p.marginBack = (COLORREF)m(SCI_STYLEGETBACK, STYLE_LINENUMBER);
  p.zoom = (int)m(SCI_GETZOOM);
  p.viewWs = (int)m(SCI_GETVIEWWS);
  p.wsSize = (int)m(SCI_GETWHITESPACESIZE);
  p.tabDraw = (int)m(SCI_GETTABDRAWMODE);
  p.guides = (int)m(SCI_GETINDENTATIONGUIDES);
  p.ascent = (int)m(SCI_GETEXTRAASCENT);
  p.descent = (int)m(SCI_GETEXTRADESCENT);
  p.xoff = m(SCI_GETWRAPMODE) == SC_WRAP_NONE ? m(SCI_GETXOFFSET) : 0;
  if (propsApplied_ && p == props_) return false;
  props_ = p;
  propsApplied_ = true;
  return true;
}

void StickyScroll::ApplyProps(Sci& v) {
  const Props& p = props_;
  // the same margins (so the text lines up), showing only the line number
  if (v(SCI_GETMARGINS) != p.margins) v(SCI_SETMARGINS, p.margins);
  for (int i = 0; i < p.margins; i++) {
    int type = p.types[i] == SC_MARGIN_NUMBER ? SC_MARGIN_NUMBER : SC_MARGIN_COLOUR;
    if (v(SCI_GETMARGINTYPEN, i) != type) v(SCI_SETMARGINTYPEN, i, type);
    if (v(SCI_GETMARGINMASKN, i) != 0) v(SCI_SETMARGINMASKN, i, 0);
    if (v(SCI_GETMARGINSENSITIVEN, i)) v(SCI_SETMARGINSENSITIVEN, i, 0);
    if (type == SC_MARGIN_COLOUR) v(SCI_SETMARGINBACKN, i, p.marginBack);
    if (v(SCI_GETMARGINWIDTHN, i) != p.widths[i]) v(SCI_SETMARGINWIDTHN, i, p.widths[i]);
  }
  if (v(SCI_GETMARGINLEFT) != p.marginLeft) v(SCI_SETMARGINLEFT, 0, p.marginLeft);
  if (v(SCI_GETMARGINRIGHT) != p.marginRight) v(SCI_SETMARGINRIGHT, 0, p.marginRight);
  if (v(SCI_GETZOOM) != p.zoom) v(SCI_SETZOOM, p.zoom);
  if (v(SCI_GETVIEWWS) != p.viewWs) v(SCI_SETVIEWWS, p.viewWs);
  if (v(SCI_GETWHITESPACESIZE) != p.wsSize) v(SCI_SETWHITESPACESIZE, p.wsSize);
  if (v(SCI_GETTABDRAWMODE) != p.tabDraw) v(SCI_SETTABDRAWMODE, p.tabDraw);
  if (v(SCI_GETINDENTATIONGUIDES) != p.guides) v(SCI_SETINDENTATIONGUIDES, p.guides);
  if (v(SCI_GETEXTRAASCENT) != p.ascent) v(SCI_SETEXTRAASCENT, p.ascent);
  if (v(SCI_GETEXTRADESCENT) != p.descent) v(SCI_SETEXTRADESCENT, p.descent);
  if (v(SCI_GETXOFFSET) != p.xoff) v(SCI_SETXOFFSET, p.xoff);
}

void StickyScroll::Apply(const std::vector<Pin>& pins) {
  const Sci& m = g_->sci;
  if (pins.empty()) {
    Hide();
    return;
  }
  EnsureBox();
  SetDoc(m(SCI_GETDOCPOINTER));
  SyncProps();
  if (styles_.empty() || stylesDue_) ReadStyles();
  int n = (int)pins.size();
  for (int i = 0; i < n; i++) View(i);
  n = std::min(n, (int)views_.size());
  RECT rc;
  GetClientRect(m.hwnd, &rc);
  lineH_ = (int)m(SCI_TEXTHEIGHT, 0);
  UINT dpi = GetDpiForWindow(m.hwnd);
  shadow_ = std::max(2, MulDiv(3, (int)(dpi ? dpi : 96), 96));
  int w = rc.right;
  for (int i = 0; i < (int)views_.size(); i++) {
    Sci& v = views_[i];
    if (i < n) {
      ApplyProps(v);
      sptr_t line = pins[i].line;
      if (shownLine_[i] != line || v(SCI_GETFIRSTVISIBLELINE) != line) {
        v(SCI_SETEMPTYSELECTION, v(SCI_POSITIONFROMLINE, line));  // (the hover background is the caret line's)
        v(SCI_SETFIRSTVISIBLELINE, line);
        shownLine_[i] = line;
      }
      RECT r;
      GetWindowRect(v.hwnd, &r);
      MapWindowPoints(nullptr, box_, (POINT*)&r, 2);
      if (r.left != 0 || r.top != i * lineH_ || r.right != w || r.bottom != (i + 1) * lineH_ || !Visible(v.hwnd))
        SetWindowPos(v.hwnd, nullptr, 0, i * lineH_, w, lineH_, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else if (Visible(v.hwnd)) {
      ShowWindow(v.hwnd, SW_HIDE);
    }
  }
  pins_.assign(pins.begin(), pins.begin() + n);
  if (hover_ >= n) SetHover(-1);
  int h = n * lineH_ + shadow_;
  RECT br;
  GetWindowRect(box_, &br);
  MapWindowPoints(nullptr, m.hwnd, (POINT*)&br, 2);
  if (br.right - br.left != w || br.bottom - br.top != h || !Visible(box_)) {
    SetWindowPos(box_, HWND_TOP, 0, 0, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(box_, nullptr, FALSE);
  }
}

// ---------------------------------------------------------------- input
void StickyScroll::SetHover(int i) {
  if (i >= (int)views_.size()) i = -1;
  int old = hover_;
  hover_ = i;
  if (old >= 0 && old < (int)views_.size() && old != i) views_[old](SCI_RESETELEMENTCOLOUR, SC_ELEMENT_CARET_LINE_BACK);
  if (i >= 0) {
    // VS Code's sticky scroll hover background
    uint32_t c = g_theme.dark ? 0x2A2D2E : 0xF0F0F0;
    views_[i](SCI_SETELEMENTCOLOUR, SC_ELEMENT_CARET_LINE_BACK, (sptr_t)CR(c) | ((sptr_t)255 << 24));
  }
}

// Scrolls the editor so that the clicked line sits just below the scopes pinned above it (where it is pinned
// now), with the caret on its first character.
void StickyScroll::Click(int i) {
  if (i < 0 || i >= (int)pins_.size()) return;
  Sci& m = g_->sci;
  sptr_t line = pins_[i].line;
  m(SCI_ENSUREVISIBLE, line);
  sptr_t top = std::max<sptr_t>(0, m(SCI_VISIBLEFROMDOCLINE, line) - i);
  m(SCI_SETEMPTYSELECTION, m(SCI_GETLINEINDENTPOSITION, line));
  m(SCI_CHOOSECARETX);
  m(SCI_SETFIRSTVISIBLELINE, top);
  m(SCI_SCROLLCARET);  // (horizontally, if the line's text is scrolled out of view)
  if (m(SCI_GETFIRSTVISIBLELINE) != top) m(SCI_SETFIRSTVISIBLELINE, top);
  if (g_wb) g_wb->SetActiveGroup(g_);
  g_->FocusEditor();
  Update(true);
}

LRESULT CALLBACK StickyScroll::ViewProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
  auto* self = (StickyScroll*)ref;
  int i = (int)GetWindowLongPtrW(h, GWLP_ID) - 1;
  switch (msg) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_SETCURSOR:
      SetCursor(LoadCursorW(nullptr, IDC_HAND));
      return TRUE;
    case WM_MOUSEMOVE:
      if (!self->tracking_) {
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        self->tracking_ = true;
      }
      if (self->hover_ != i) {
        if (self->hover_ >= 0 && self->hover_ < (int)self->views_.size() && self->views_[self->hover_].hwnd != h) {
          TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
          TrackMouseEvent(&t);
        }
        self->SetHover(i);
      }
      return 0;
    case WM_MOUSELEAVE:
      self->tracking_ = false;
      if (self->hover_ == i) self->SetHover(-1);
      return 0;
    case WM_LBUTTONDOWN: self->Click(i); return 0;
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
    case WM_CONTEXTMENU: return 0;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: return SendMessageW(self->g_->sci.hwnd, msg, wp, lp);  // the editor scrolls
    case WM_SETFOCUS:
      SetFocus(self->g_->sci.hwnd);
      return 0;
    case WM_NCDESTROY: RemoveWindowSubclass(h, &job::UiSubclass<&StickyScroll::ViewProc>, kViewSubclass); break;
  }
  return DefSubclassProc(h, msg, wp, lp);
}

// The container: under the lines, a soft shadow over the top of the text below them.
void StickyScroll::PaintBox(HDC dc) {
  RECT rc;
  GetClientRect(box_, &rc);
  const Theme& t = g_theme;
  int linesH = (int)pins_.size() * lineH_;
  HBRUSH bg = CreateSolidBrush(CR(t.edBg));
  RECT top{0, 0, rc.right, std::min<LONG>(linesH, rc.bottom)};
  FillRect(dc, &top, bg);
  DeleteObject(bg);
  int sh = rc.bottom - linesH;
  for (int y = 0; y < sh; y++) {
    float f = 1.f - (float)y / (float)sh;  // 1 at the lines, fading out
    float a = (t.dark ? 0.55f : 0.16f) * f * f;
    if (y == 0) a = t.dark ? 0.6f : 0.2f;  // (a crisp edge)
    HBRUSH b = CreateSolidBrush(Blend(t.edBg, 0x000000, a));
    RECT r{0, linesH + y, rc.right, linesH + y + 1};
    FillRect(dc, &r, b);
    DeleteObject(b);
  }
}

LRESULT CALLBACK StickyScroll::BoxProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  auto* self = (StickyScroll*)GetWindowLongPtrW(h, GWLP_USERDATA);
  switch (msg) {
    case WM_NCHITTEST: return HTTRANSPARENT;  // (the shadow: the editor's text under it)
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      if (self) self->PaintBox(dc);
      EndPaint(h, &ps);
      return 0;
    }
    case WM_PRINTCLIENT:
      if (self) self->PaintBox((HDC)wp);
      return 0;
    case WM_NOTIFY:
    case WM_COMMAND: return 0;  // (the views' notifications)
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

// ---------------------------------------------------------------- test hook
wstring StickyScroll::State() const {
  wstring s = Format(L"on=%d mode=%d n=%d top=%d", Enabled() ? 1 : 0, mode_, (int)pins_.size(),
                     (int)g_->sci(SCI_GETFIRSTVISIBLELINE));
  s += L" lines=";
  for (size_t i = 0; i < pins_.size(); i++) s += (i ? L"," : L"") + std::to_wstring(pins_[i].line + 1);
  s += Format(L" hover=%d", hover_);
  return s;
}

wstring StickyScroll::Remote(const wstring& op, const wstring& arg) {
  Sci& m = g_->sci;
  auto refresh = [&] {
    UpdateWindow(m.hwnd);  // (paints: the pins follow as they do for the user)
    Update();
  };
  if (op == L"sticky") return State();
  if (op == L"stickytext") {
    wstring s;
    for (size_t i = 0; i < pins_.size(); i++)
      s += Format(L"%d: ", (int)pins_[i].line + 1) + Widen(m.LineText(pins_[i].line)) + L"\n";
    return s.empty() ? L"(none)" : s;
  }
  if (op == L"stickyrow" || op == L"stickyline") {  // first visible display row / doc line (1-based)
    sptr_t v = _wtoi64(arg.c_str());
    if (op == L"stickyline") v = m(SCI_VISIBLEFROMDOCLINE, std::max<sptr_t>(0, v - 1));
    m(SCI_SETFIRSTVISIBLELINE, v);
    refresh();
    return State();
  }
  if (op == L"stickyclick") {
    int i = _wtoi(arg.c_str());
    if (i < 0 || i >= (int)pins_.size()) return L"error: no pinned line " + arg;
    // as a real click: through the view's window procedure
    RECT r;
    GetClientRect(views_[i].hwnd, &r);
    SendMessageW(views_[i].hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(r.right / 2, r.bottom / 2));
    SendMessageW(views_[i].hwnd, WM_LBUTTONUP, 0, MAKELPARAM(r.right / 2, r.bottom / 2));
    refresh();
    sptr_t caret = m(SCI_GETCURRENTPOS);
    return State() + Format(L" caret=%d:%d focus=%d", (int)m(SCI_LINEFROMPOSITION, caret) + 1,
                            (int)m(SCI_GETCOLUMN, caret) + 1, GetFocus() == m.hwnd ? 1 : 0);
  }
  if (op == L"stickyhover") {
    int i = _wtoi(arg.c_str());
    if (i >= (int)views_.size()) return L"error: no view " + arg;
    if (i >= 0) SendMessageW(views_[i].hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(5, 5));
    else if (hover_ >= 0) SendMessageW(views_[hover_].hwnd, WM_MOUSELEAVE, 0, 0);
    POINT pt{5, 5};
    if (i >= 0) {
      ClientToScreen(views_[i].hwnd, &pt);
      LRESULT ht = SendMessageW(views_[i].hwnd, WM_SETCURSOR, (WPARAM)views_[i].hwnd, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
      return State() + Format(L" setcursor=%d hand=%d", (int)ht, GetCursor() == LoadCursorW(nullptr, IDC_HAND) ? 1 : 0);
    }
    return State();
  }
  if (op == L"stickywheel") {  // a wheel turn over the first pinned line
    if (pins_.empty()) return L"error: nothing pinned";
    int delta = arg.empty() ? -WHEEL_DELTA : _wtoi(arg.c_str());
    POINT pt{10, lineH_ / 2};
    ClientToScreen(views_[0].hwnd, &pt);
    sptr_t before = m(SCI_GETFIRSTVISIBLELINE);
    SendMessageW(views_[0].hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, delta), MAKELPARAM(pt.x, pt.y));
    refresh();
    return State() + Format(L" before=%d viewTop=%d focus=%d", (int)before, (int)views_[0](SCI_GETFIRSTVISIBLELINE),
                            GetFocus() == views_[0].hwnd ? 1 : 0);
  }
  if (op == L"stickyinfo") {
    RECT br{};
    if (box_) {
      GetWindowRect(box_, &br);
      MapWindowPoints(nullptr, m.hwnd, (POINT*)&br, 2);
    }
    wstring s = Format(L"box=%d,%d %dx%d visible=%d views=%d lineH=%d editorLineH=%d shadow=%d", br.left, br.top,
                       br.right - br.left, br.bottom - br.top, box_ && IsWindowVisible(box_) ? 1 : 0, (int)views_.size(),
                       lineH_, (int)m(SCI_TEXTHEIGHT, 0), shadow_);
    int shown = 0;
    for (Sci& v : views_) shown += Visible(v.hwnd) ? 1 : 0;
    s += Format(L" shownViews=%d", shown);
    for (size_t i = 0; i < pins_.size() && i < views_.size(); i++) {
      Sci& v = views_[i];
      s += Format(L"\n view%d first=%d xoff=%d/%d zoom=%d/%d marginsW=%d/%d font=%d/%d", (int)i,
                  (int)v(SCI_GETFIRSTVISIBLELINE), (int)v(SCI_GETXOFFSET), (int)m(SCI_GETXOFFSET), (int)v(SCI_GETZOOM),
                  (int)m(SCI_GETZOOM), (int)(v(SCI_GETMARGINWIDTHN, 0) + v(SCI_GETMARGINWIDTHN, 1) + v(SCI_GETMARGINWIDTHN, 2) + v(SCI_GETMARGINWIDTHN, 3) + v(SCI_GETMARGINWIDTHN, 4)),
                  (int)(m(SCI_GETMARGINWIDTHN, 0) + m(SCI_GETMARGINWIDTHN, 1) + m(SCI_GETMARGINWIDTHN, 2) + m(SCI_GETMARGINWIDTHN, 3) + m(SCI_GETMARGINWIDTHN, 4)),
                  (int)v(SCI_STYLEGETSIZEFRACTIONAL, STYLE_DEFAULT), (int)m(SCI_STYLEGETSIZEFRACTIONAL, STYLE_DEFAULT));
    }
    return s;
  }
  if (op == L"stickybench") {
    // Scrolls through the whole document [step] display rows at a time, computing the pins at every position
    // (timing), and checks them: each pinned scope encloses the first line below the pinned lines (it has not
    // ended), and each is nested in the one above it.
    int step = std::max(1, _wtoi(arg.c_str()));
    if (!mode_) return L"error: nothing to pin here (mode 0)";
    m(SCI_COLOURISE, 0, -1);
    sptr_t keepTop = m(SCI_GETFIRSTVISIBLELINE);
    sptr_t lines = m(SCI_GETLINECOUNT);
    sptr_t lastRow = m(SCI_VISIBLEFROMDOCLINE, lines - 1);
    int positions = 0, bad = 0, maxN = 0;
    double total = 0, worst = 0;
    wstring firstBad;
    std::vector<Pin> out;
    out.reserve(16);
    std::vector<double> times;
    times.reserve((size_t)(lastRow / step + 1));
    std::vector<std::pair<sptr_t, sptr_t>> ends;  // scope end per header (checked once each)
    for (sptr_t row = 0; row <= lastRow; row += step) {
      m(SCI_SETFIRSTVISIBLELINE, row);
      auto t0 = std::chrono::steady_clock::now();
      Compute(out);
      double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
      total += us;
      worst = std::max(worst, us);
      times.push_back(us);
      positions++;
      maxN = std::max(maxN, (int)out.size());
      sptr_t top = m(SCI_GETFIRSTVISIBLELINE);
      sptr_t below = m(SCI_DOCLINEFROMVISIBLE, top + (sptr_t)out.size());
      for (size_t j = 0; j < out.size(); j++) {
        sptr_t h = out[j].header, last = -1;
        // an "else" line: its scope ends with the fold it is in (that of the "if")
        sptr_t fh = mode_ == 1 && !(m(SCI_GETFOLDLEVEL, h) & SC_FOLDLEVELHEADERFLAG) ? m(SCI_GETFOLDPARENT, h) : h;
        for (auto& [eh, ee] : ends)
          if (eh == h) last = ee;
        if (last < 0 && mode_ == 1) last = fh >= 0 ? m(SCI_GETLASTCHILD, fh, -1) : -1;
        if (last < 0 && mode_ == 2) {  // up to the next heading of the same or a higher level
          int lv = HeadingLevel(h);
          last = lines - 1;
          for (sptr_t l = h + 1; l < lines; l++)
            if (int x = HeadingLevel(l); x && x <= lv) {
              last = l - 1;
              break;
            }
        }
        bool known = false;
        for (auto& e : ends) known = known || e.first == h;
        if (!known) {
          if (ends.size() > 256) ends.erase(ends.begin());
          ends.push_back({h, last});
        }
        bool nested = j == 0 || (h > out[j - 1].header);
        // (the line below the pinned lines may be a blank line after the scope's end: the next line with text)
        sptr_t probe = below;
        while (probe < lines - 1 && Blank(probe)) probe++;
        // and no "else" of the same scope between the pinned line and there (checked line by line, near scopes)
        bool branch = true;
        if (mode_ == 1 && fh >= 0) {  // (within the lines Reopened looks at)
          int inner = (int)(m(SCI_GETFOLDLEVEL, fh) & SC_FOLDLEVELNUMBERMASK) + 1;
          for (sptr_t l = std::max(h + 1, probe - kReopenLook + 2); l <= probe && branch; l++)
            branch = !((int)(m(SCI_GETFOLDLEVEL, l) & SC_FOLDLEVELNUMBERMASK) == inner && IsReopen(l) && l < probe);
        }
        if (last < probe || !nested || out[j].line >= below || !branch) {
          bad++;
          if (firstBad.empty())
            firstBad = Format(L"row %d: pin %d (line %d, scope end %d) below=%d", (int)top, (int)j, (int)h + 1,
                              (int)last + 1, (int)below + 1);
        }
      }
    }
    m(SCI_SETFIRSTVISIBLELINE, keepTop);
    refresh();
    std::sort(times.begin(), times.end());
    double p50 = times.empty() ? 0 : times[times.size() / 2], p99 = times.empty() ? 0 : times[times.size() * 99 / 100];
    return Format(L"positions=%d avg=%.1fus p50=%.1fus p99=%.1fus max=%.1fus maxPinned=%d violations=%d", positions,
                  positions ? total / positions : 0.0, p50, p99, worst, maxN, bad) +
           (firstBad.empty() ? L"" : L" first: " + firstBad);
  }
  return L"error: unknown sticky op " + op;
}
