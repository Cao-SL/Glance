// Language navigation in the diff view: definitions, implementations, references and hover tips for the names of either
// side. The resolvers (lang/service.h) are asked about the side's own text; languages without one, and names a resolver
// cannot place, go by name (symbols.h), as in the editor.
#include "chrome.h"
#include "diffview.h"
#include "editor.h"
#include "lang/service.h"
#include "languages.h"
#include "search.h"
#include "workbench.h"

using lang::service::DocState;
using lang::service::Jump;
using lang::service::Loc;

enum { TIMER_HOVER = 2 };  // (1: diffview.cpp)
constexpr UINT kDwellMs = 600;  // SCI_SETMOUSEDWELLTIME of the editor

// ---------------------------------------------------------------- names in the text
namespace {
// `$` belongs to names in these (EditorGroup::ApplyDocLang)
bool DollarNames(const Lang* l) {
  for (const wchar_t* id : {L"javascript", L"typescript", L"php", L"powershell", L"shellscript", L"perl"})
    if (l && !wcscmp(l->id, id)) return true;
  return false;
}

// The bytes the first `units` UTF-16 units of UTF-8 text take.
size_t BytesOf(std::string_view s, int units) {
  size_t i = 0;
  while (i < s.size() && units > 0) {
    const unsigned char c = (unsigned char)s[i];
    units -= c >= 0xF0 ? 2 : 1;
    i += c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
  }
  return std::min(i, s.size());
}
}  // namespace

bool DiffView::Locate(int row, int side, int col, At& at) const {
  at = {};
  if (row < 0 || row >= (int)rows_.size()) return false;
  int line = -1, ver = 0;
  const std::string_view* t = LineOf(rows_[row], side, &line, &ver);
  if (!t) return false;
  const wstring w = Widen(*t);
  at.row = row, at.side = side, at.ver = ver, at.line = line;
  at.col16 = std::clamp(col, 0, (int)w.size());
  at.a = at.b = at.col16;
  const bool dollar = DollarNames(SideLang(ver));
  auto isW = [&](wchar_t c) { return c < 0x80 ? isalnum(c) || c == L'_' || (dollar && c == L'$') : IsCharAlphaNumericW(c) != 0; };
  int a = at.col16, b = a;
  while (a > 0 && isW(w[a - 1])) a--;
  while (b < (int)w.size() && isW(w[b])) b++;
  if (b == a || b - a > 200 || (w[a] >= L'0' && w[a] <= L'9')) return true;
  at.a = a, at.b = b;
  while (a > 0 && (w[a - 1] == L' ' || w[a - 1] == L'\t')) a--;
  const wchar_t c1 = a > 0 ? w[a - 1] : 0, c2 = a > 1 ? w[a - 2] : 0;
  at.member = (c1 == L'.' && c2 != L'.') || (c1 == L'>' && c2 == L'-');
  return true;
}

bool DiffView::AtCaret(At& at) const {
  return !rows_.empty() && Locate(std::clamp(caret_.row, 0, (int)rows_.size() - 1), inline_ ? 0 : selSide_, caret_.col, at);
}

bool DiffView::AtPoint(float x, float y, At& at) {
  at = {};
  if (rows_.empty() || y < BodyTop() || y >= BodyTop() + BodyH() || x < 0 || x >= ContentW()) return false;
  const double ay = y - BodyTop() + scrollY_;
  const int row = RowAtY(ay), side = inline_ || x < ColW() ? 0 : 1;
  if (row < 0 || row >= (int)rows_.size() || x < TextX(side)) return false;
  int line, ver;
  if (!LineOf(rows_[row], side, &line, &ver)) return false;
  LineLayout* ll = Layout(ver, line);
  const float ty = (float)(ay - RowY(row));
  if (!ll->layout || ty >= ll->lines * lineH_) return false;
  bool trailing, inside;
  const int col = ColOfPoint(ll, x - TextX(side) + (float)scrollX_, ty, &inside, &trailing);
  if (!inside || !Locate(row, side, col, at)) return false;
  if (at.col16 >= at.b) at.a = at.b = at.col16;  // (on what follows a name, not on the name)
  return true;
}

// The file a version is of: its own when two files are compared.
wstring DiffView::SidePath(int ver) const {
  if (!doc_) return {};
  return NormPath(ver == 0 && !doc_->diffLeftPath.empty() ? doc_->diffLeftPath : doc_->diffPath);
}

const Lang* DiffView::SideLang(int ver) const {
  if (!doc_) return nullptr;
  if (ver == 0 && !doc_->diffLeftPath.empty() && !IEq(PathName(doc_->diffLeftPath), PathName(doc_->diffPath)))
    if (const Lang* l = LangForPath(doc_->diffLeftPath); l && l->lexer) return l;
  return doc_->lang;
}

std::vector<DocState> DiffView::SideDocs(int ver) const {
  auto docs = g_wb->LangDocs();
  DocState d;
  d.path = SidePath(ver), d.lang = SideLang(ver);
  d.version = sideVer_[ver];
  d.dirty = d.aside = true;
  d.text = [this, ver] { return ver ? rightText_ : leftText_; };  // (asked for before the question returns)
  docs.push_back(std::move(d));
  return docs;
}

uint32_t DiffView::ByteAt(int ver, int line, int col16) const {
  const std::string_view s = ver ? R_[line] : L_[line];
  const string& text = ver ? rightText_ : leftText_;
  return (uint32_t)(s.data() - text.data() + BytesOf(s, col16));
}

wstring DiffView::Word(const At& at) const {
  return Widen((at.ver ? R_ : L_)[at.line]).substr(at.a, at.b - at.a);
}

bool DiffView::IsName(const At& at) const {
  if (at.b <= at.a) return false;
  const uint32_t pos = ByteAt(at.ver, at.line, at.a);
  const SynSide& s = syn_[at.ver];
  return pos >= s.valid || pos >= s.st.size() || ident_[s.st[pos]];
}

// ---------------------------------------------------------------- definitions, references
bool DiffView::GoTo(int what) {
  At at;
  return AtCaret(at) && JumpFrom(at, what);
}

void DiffView::FindReferences() {
  if (At at; AtCaret(at)) ReferencesFrom(at);
}

bool DiffView::JumpFrom(const At& at, int kind) {
  static const wchar_t* const kBusy[] = {L"正在解析定义…", L"正在解析类型定义…", L"正在查找实现…"};
  static const wchar_t* const kNothing[] = {L"", L"未找到类型定义", L"未找到实现"};
  static const wchar_t* const kTitle[] = {L"的定义", L"的类型定义", L"的实现"};
  const Jump what = (Jump)kind;
  const wstring path = SidePath(at.ver);
  if (!lang::service::Handles(SideLang(at.ver), path)) {
    if (what == Jump::Definition) return JumpByName(at, false);
    g_wb->Notify(what == Jump::TypeDefinition ? L"此语言不支持转到类型定义" : L"此语言不支持转到实现");
    return false;
  }
  auto told = std::make_shared<bool>(false);  // the "working on it" message is up
  const bool pending = lang::service::Targets(
      what, SideDocs(at.ver), path, ByteAt(at.ver, at.line, at.b > at.a ? at.a : at.col16), 250,
      [this, alive = alive_, wdoc = std::weak_ptr<Doc>(doc_), version = version_, at, told, path, kind](std::vector<Loc> locs) {
        if (*told) g_wb->Notify(L"");
        DocPtr cur = wdoc.lock();
        if (!*alive || !cur || doc_ != cur || version_ != version) return;  // closed, or another text by now
        if (locs.empty()) {
          if (kind) g_wb->Notify(kNothing[kind]);
          else JumpByName(at, true);
          return;
        }
        for (Loc& l : locs)
          if (IEq(l.path, path)) l.path.clear();  // in the text asked about
        cur->diffDefSide = at.ver;
        g_wb->GoToLocs(locs, Word(at), cur, kTitle[kind]);
      });
  if (pending) *told = true, g_wb->Notify(kBusy[kind]);
  return true;
}

// What is known by name of the name at a point (sym::FindDefinitions; path "": in this text). The side's own names are
// read from its text the first time, on a worker.
void DiffView::Names(const At& at, DWORD waitMs, std::function<void(std::vector<sym::Location>)> done) {
  const Lang* lang = SideLang(at.ver);
  if (at.b <= at.a || !sym::Supported(lang)) return done({});
  struct Job {
    string text, word;
    std::shared_ptr<const sym::DocSymbols> syms;
    std::vector<sym::Location> locs;
  };
  auto job = std::make_shared<Job>();
  job->syms = syms_[at.ver];
  if (!job->syms) job->text = at.ver ? rightText_ : leftText_;
  job->word = Narrow(Word(at));
  RunSoon(
      [job, lang, path = SidePath(at.ver), pos = (int)ByteAt(at.ver, at.line, at.a), member = at.member] {
        if (!job->syms) {
          auto s = std::make_shared<sym::DocSymbols>();
          s->Build(lang, job->text);
          job->syms = std::move(s);
        }
        job->locs = sym::FindDefinitions(lang, path, *job->syms, job->word, pos, member);
      },
      [this, alive = alive_, wdoc = std::weak_ptr<Doc>(doc_), version = version_, ver = at.ver, job, done] {
        DocPtr cur = wdoc.lock();
        if (!*alive || !cur || doc_ != cur || version_ != version) return;
        syms_[ver] = job->syms;
        done(std::move(job->locs));
      },
      [alive = alive_, wdoc = std::weak_ptr<Doc>(doc_), done] {
        if (*alive && !wdoc.expired()) done({});
      },
      waitMs);
}

// candidates: a resolver had no answer, so what is found by name is only offered (EditorGroup::GoToDefinitionByName).
bool DiffView::JumpByName(const At& at, bool candidates) {
  Names(at, 250, [this, at, candidates](std::vector<sym::Location> locs) {
    DocPtr cur = doc_;
    if (locs.empty()) {
      const std::string_view s = (at.ver ? R_ : L_)[at.line];
      if (EditorGroup::OpenImport(string(s), (int)BytesOf(s, at.col16), SideLang(at.ver), SidePath(at.ver)) || at.b <= at.a) return;
      if (!sym::Supported(SideLang(at.ver))) g_wb->Notify(L"此语言不支持转到定义");
      else if (sym::Building()) g_wb->Notify(L"正在建立符号索引，请稍后再试");
      else g_wb->Notify(L"未找到 \"" + Word(at) + L"\" 的定义");
      return;
    }
    cur->diffDefSide = at.ver;
    if (locs.size() == 1 && !candidates) g_wb->GoToLocation(locs[0], cur);
    else g_wb->PickLocation(locs, Word(at), cur, candidates ? L"按名称匹配的候选" : L"的定义");
  });
  return true;
}

void DiffView::ReferencesFrom(const At& at) {
  if (at.b <= at.a) return;
  const wstring word = Word(at), path = SidePath(at.ver);
  auto byWord = [word] {
    g_wb->ShowSideView(SideView::Search, false, false);
    g_wb->search->SearchWord(word);
  };
  if (!lang::service::Handles(SideLang(at.ver), path)) return byWord();
  auto told = std::make_shared<bool>(false);
  const bool pending = lang::service::References(
      SideDocs(at.ver), path, ByteAt(at.ver, at.line, at.a), 400, 5000,
      [this, alive = alive_, wdoc = std::weak_ptr<Doc>(doc_), version = version_, ver = at.ver, word, byWord, told](std::vector<Loc> refs, bool more) {
        if (*told) g_wb->Notify(L"");
        DocPtr cur = wdoc.lock();
        if (!*alive || !cur || doc_ != cur || version_ != version) return;
        if (refs.empty()) return byWord();
        cur->diffRefSide = ver;
        g_wb->ShowReferences(word, std::move(refs), more, cur);
      });
  if (pending) *told = true, g_wb->Notify(L"正在查找引用…");
}

// ---------------------------------------------------------------- places
bool DiffView::GoToLoc(const sym::Location& l) {
  if (!doc_ || rows_.empty()) return false;
  // (a destructor is found under "~Name" at the name behind the "~")
  const wstring name = Widen(!l.s.name.empty() && l.s.name[0] == '~' ? l.s.name.substr(1) : l.s.name);
  auto has = [&](int ver) {
    auto& lines = ver ? R_ : L_;
    if (l.s.line < 0 || l.s.line >= (int)lines.size()) return false;
    const wstring w = Widen(lines[l.s.line]);
    size_t at = std::max(0, l.s.col16);
    if (at < w.size() && w[at] == L'~') at++;
    return name.empty() || (at < w.size() && w.compare(at, name.size(), name) == 0);
  };
  int ver = l.path.empty() ? doc_->diffDefSide : doc_->diffRefSide;
  if (!l.path.empty()) {
    if (!IEq(NormPath(l.path), SidePath(ver))) return false;
    // (the texts may have been replaced since the list was made: then only a side that still has it there)
    if (!has(ver)) ver = 1 - ver;
    if (!IEq(NormPath(l.path), SidePath(ver)) || !has(ver)) return false;
  }
  GoToPlace(ver, l.s.line + 1, l.s.col16 + 1, (int)name.size());
  return true;
}

bool DiffView::CaretPlace(int& side, int& line, int& col) const {
  if (rows_.empty()) return false;
  const int row = std::clamp(caret_.row, 0, (int)rows_.size() - 1);
  for (int r = row; r >= 0; r--) {  // (beside a gap: the line above it)
    int i, ver;
    if (!LineOf(rows_[r], inline_ ? 0 : selSide_, &i, &ver)) continue;
    side = ver, line = i + 1, col = r == row ? std::min(anchor_.row == caret_.row ? anchor_.col : 0, caret_.col) + 1 : 1;
    return true;
  }
  return false;
}

void DiffView::GoToPlace(int ver, int line, int col, int len) {
  const int lines = (int)(ver ? R_ : L_).size();
  if (!lines || rows_.empty()) return;
  line = std::clamp(line - 1, 0, lines - 1);
  int row = 0;
  while (row < (int)rows_.size() && (ver ? rows_[row].r : rows_[row].l) != line) row++;
  if (row == (int)rows_.size()) return;
  ClearHover();
  pendingFirst_ = false;
  selSide_ = inline_ ? 0 : ver;
  int i, v;
  const bool shown = LineOf(rows_[row], selSide_, &i, &v);
  col--;
  if (int end = col + len; shown && v != ver) {  // inline: an unchanged line is there once, as the new version has it
    const wstring from = Widen(L_[line]), to = Widen(R_[i]);
    if (from != to) col = MapSpaceCol(from, to, col), len = std::max(0, MapSpaceCol(from, to, end) - col);
  }
  const int n = RowLen(row, selSide_), a = std::clamp(col, 0, n), b = std::clamp(a + len, a, n);
  anchor_ = {row, a}, caret_ = {row, b};
  SetCurHunkFromRow(row);
  float xa = 0, xb = 0, ya = 0, yb = 0;
  if (shown) {
    LineLayout* ll = Layout(v, i);
    PointOfCol(ll, a, xa, ya), PointOfCol(ll, b, xb, yb);
  }
  const double y = RowY(row) + ya;
  if (y < scrollY_ + lineH_ || y + 2 * lineH_ > scrollY_ + BodyH()) Place(row, VisibleRows() / 2 * (double)lineH_ - ya);
  if (shown) {
    if (xa < scrollX_ || xb > scrollX_ + TextW() - charW_) ScrollToX(xb < TextW() - charW_ * 2 ? 0 : xa - TextW() / 3);
  }
  Invalidate();
  Changed();
}

// ---------------------------------------------------------------- the mouse
void DiffView::HoverMove(float x, float y, unsigned mods) {
  if (selecting_ || vbar_.dragging || hdrag_ || Captured()) return ClearHover();
  if (mods == MOD_CTRL_) ProbeLink(x, y);
  else SetLink({}), probed_ = {};
  if (x == hoverX_ && y == hoverY_) return;  // (Windows sends moves that are none)
  hoverX_ = x, hoverY_ = y;
  if (tipAt_.row >= 0) {
    if (At at; AtPoint(x, y, at) && at.SameName(tipAt_)) return;
    HideHover();
  }
  SetTimer(hwnd, TIMER_HOVER, kDwellMs, nullptr);
}

// The mouse still rests where it stopped: over this view, in the window at the front.
bool DiffView::HoverStill() const {
  if (hoverX_ < 0 || selecting_) return false;
  if (g_testHover) return true;
  POINT p;
  GetCursorPos(&p);
  return GetForegroundWindow() == g_mainHwnd && WindowFromPoint(p) == hwnd;
}

void DiffView::ProbeLink(float x, float y) {
  At at;
  if (!AtPoint(x, y, at) || !IsName(at)) return SetLink({}), (void)(probed_ = {});
  if (at.SameName(probed_)) return;
  probed_ = at;
  if (lang::service::Handles(SideLang(at.ver), SidePath(at.ver))) return SetLink(at);
  SetLink({});
  Names(at, 30, [this, at](std::vector<sym::Location> locs) {
    if (!locs.empty() && at.SameName(probed_)) SetLink(at);
  });
}

void DiffView::SetLink(const At& at) {
  if (at.SameName(link_)) return;
  link_ = at;
  if (!hwnd) return;
  Invalidate();
  POINT p;
  GetCursorPos(&p);  // the cursor changes right away (posted: the rows may be in the making)
  if (WindowFromPoint(p) == hwnd) PostMessageW(hwnd, WM_SETCURSOR, (WPARAM)hwnd, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
}

LRESULT DiffView::Message(UINT msg, WPARAM wp, LPARAM, bool& handled) {
  if ((msg == WM_KEYUP && wp == VK_CONTROL) || (msg == WM_SHOWWINDOW && !wp)) ClearHover();
  handled = false;
  return 0;
}

// ---------------------------------------------------------------- hover tips
void DiffView::AskTip(const At& at) {
  const Lang* lang = SideLang(at.ver);
  if (!sym::Supported(lang)) return;
  const std::string_view s = (at.ver ? R_ : L_)[at.line];
  if (at.b <= at.a) {
    const size_t i = BytesOf(s, at.col16);
    if (i >= s.size() || s[i] == ' ' || s[i] == '\t') return;
  }
  tipAt_ = at;
  const wstring path = SidePath(at.ver);
  if (!lang::service::Handles(lang, path)) return NameTip(at);
  lang::service::Hover(SideDocs(at.ver), path, ByteAt(at.ver, at.line, at.col16), 30,
                       [this, alive = alive_, wdoc = std::weak_ptr<Doc>(doc_), version = version_, at](bool ok, uint32_t start, uint32_t, string text, string doc) {
                         DocPtr cur = wdoc.lock();
                         if (!*alive || !cur || doc_ != cur || version_ != version || !at.SameName(tipAt_)) return;
                         if (!ok || text.empty()) return NameTip(at);
                         const uint32_t line = ByteAt(at.ver, at.line, 0);  // the token the answer is about
                         const std::string_view s = (at.ver ? R_ : L_)[at.line];
                         const int col = start >= line && start < line + s.size() ? (int)Widen(s.substr(0, start - line)).size() : at.a;
                         PutTip(at, col, EditorGroup::TipText(std::move(text), std::move(doc)));
                       });
}

void DiffView::NameTip(const At& at) {
  if (!IsName(at)) return;
  Names(at, 30, [this, at](std::vector<sym::Location> locs) {
    if (locs.empty() || !at.SameName(tipAt_)) return;
    auto& lines = at.ver ? R_ : L_;
    PutTip(at, at.a, EditorGroup::NameTipText(locs, (int)ByteAt(at.ver, at.line, at.a), [&](int line) {
             return line >= 0 && line < (int)lines.size() ? string(lines[line]) : string();
           }));
  });
}

void DiffView::PutTip(const At& at, int col16, const string& text) {
  if (text.empty() || !Visible()) return;
  float tx, ty;
  PointOfCol(Layout(at.ver, at.line), col16, tx, ty);
  const float x = std::clamp(TextX(at.side) + tx - (float)scrollX_, TextX(at.side), ContentW());
  const float y = BodyTop() + (float)(RowY(at.row) - scrollY_) + ty;
  POINT p{Px(x), Px(y)};
  ClientToScreen(hwnd, &p);
  HideTip();  // (a button's)
  tip_.ShowAt(hwnd, Widen(text), p.x, p.y, Px(lineH_), fontSize_);
}

void DiffView::HideHover() {
  tipAt_ = {};
  tip_.Hide();
  if (hwnd) KillTimer(hwnd, TIMER_HOVER);
}

// ---------------------------------------------------------------- test hooks
wstring DiffView::NavRemote(const wstring& op, const wstring& arg) {
  // diff.caret L|R <line> <col>: the caret (1-based, UTF-16); diff.point the same: that character's middle, in DIPs of
  // the view and in pixels of the main window (for diff.click / diff.move, and for hover / menu.ps1)
  if (op == L"diff.caret" || op == L"diff.point") {
    auto p = Split(arg, L' ');
    if (p.size() < 3 || (p[0] != L"L" && p[0] != L"R") || rows_.empty()) return L"error: " + op + L" L|R <line> <col>";
    const int ver = p[0] == L"R", col = _wtoi(p[2].c_str());
    GoToPlace(ver, _wtoi(p[1].c_str()), col, 0);
    if (op == L"diff.point") {
      At at;
      if (!AtCaret(at)) return L"error: no text there";
      LineLayout* ll = Layout(at.ver, at.line);
      float x0, x1, y0, y1;
      PointOfCol(ll, at.col16, x0, y0), PointOfCol(ll, at.col16 + 1, x1, y1);
      const float x = TextX(at.side) - (float)scrollX_ + (y0 == y1 ? (x0 + x1) / 2 : x0 + charW_ / 2);
      const float y = BodyTop() + (float)(RowY(at.row) - scrollY_) + y0 + lineH_ / 2;
      POINT q{Px(x), Px(y)};
      MapWindowPoints(hwnd, g_mainHwnd, &q, 1);
      return Format(L"%.1f %.1f | %d %d", x, y, q.x, q.y);
    }
  }
  if (op == L"diff.caret" || op == L"diff.where") {  // where the caret is, the name there, the selection
    int ver = -1, line = 0, col = 0;
    CaretPlace(ver, line, col);
    At at;
    AtCaret(at);
    return Format(L"%s %d:%d word=[%s] name=%d sel=[%s] row=%d top=%d visible=%d inline=%d", ver < 0 ? L"-" : ver ? L"R" : L"L", line, col,
                  at.b > at.a ? Word(at).c_str() : L"", (int)IsName(at), SelectedText().c_str(), caret_.row, TopRow(),
                  (int)(caret_.row >= TopRow() && caret_.row < EndRow()), (int)inline_);
  }
  if (op == L"diff.link")  // the name underlined for Ctrl+click
    return link_.row < 0 ? L"none" : Format(L"%s %d:%d [%s]", link_.ver ? L"R" : L"L", link_.line + 1, link_.a + 1, Word(link_).c_str());
  if (op == L"diff.tip") {  // the hover tip that is up; diff.tip at: asks for the one at the caret first
    if (arg == L"at") {
      HideHover();
      if (At at; AtCaret(at)) AskTip(at);
    }
    return tip_.Text();
  }
  return L"error: unknown diff op " + op;
}
