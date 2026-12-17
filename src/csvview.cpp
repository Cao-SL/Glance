#include "csvview.h"

#include <cmath>

#include "chrome.h"
#include "commands.h"
#include "csv.h"
#include "editor.h"
#include "languages.h"
#include "quickpick.h"
#include "workbench.h"

namespace {
constexpr wchar_t kTableGlyph = 0xEBB7;  // codicon "table"
constexpr UINT_PTR kPollTimer = 1, kFilterTimer = 2;
constexpr float kMinCol = 36, kMaxAuto = 320, kMaxFit = 1200, kPad = 7;
constexpr uint64_t kCopyRows = 100000;  // rows Ctrl+C copies at most
constexpr uint64_t kSampleRows = 200;   // rows the column widths are sized from

EditorGroup* GroupOf(const CsvView* v) {
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (g_wb->Group(i)->table.get() == v) return g_wb->Group(i);
  return nullptr;
}

// the table view showing the active group's document, else any group's
CsvView* ActiveView() {
  auto shows = [](EditorGroup* g) {
    return g && g->table && g->table->Visible() && g->Current() && g->table->Current() == g->Current();
  };
  if (shows(g_wb->ActiveGroup())) return g_wb->ActiveGroup()->table.get();
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (shows(g_wb->Group(i))) return g_wb->Group(i)->table.get();
  return nullptr;
}

// every view showing a table: tells them the model changed
void NotifyViews(csv::Table* t) {
  for (int i = 0; i < g_wb->GroupCount(); i++) {
    EditorGroup* g = g_wb->Group(i);
    if (g->table && g->table->Current() && g->table->Current()->csvTable.get() == t) g->table->TableChanged();
  }
}

wstring Quote(const string& f) {  // a field for tab-separated text (Excel's quoting)
  wstring w = Widen(f);
  if (w.find_first_of(L"\t\r\n\"") == wstring::npos) return w;
  wstring q = L"\"";
  for (wchar_t c : w) {
    if (c == L'"') q += L'"';
    q += c;
  }
  return q + L"\"";
}

void ShowSource(EditorGroup* g, Doc* table) {
  if (!table) return;
  DocPtr src = table->source.lock();
  if (!src) {
    if (table->csvTable && !table->csvTable->srcPath.empty()) g_wb->OpenFile(table->csvTable->srcPath);
    return;
  }
  for (int i = 0; i < g_wb->GroupCount(); i++) {  // shown in another group: go there
    EditorGroup* o = g_wb->Group(i);
    if (o != g && o->Current() == src.get()) {
      g_wb->SetActiveGroup(o);
      o->FocusEditor();
      return;
    }
  }
  g->ShowDoc(src, true);
}

void PickDelimiter(Doc* src) {
  if (!src) return;
  std::weak_ptr<Doc> ws = g_wb->Share(src);
  csv::Opts& o = csv::OptsOf(src);
  std::vector<PickItem> items;
  auto add = [&](const wstring& label, const wstring& desc, char c) {
    PickItem it;
    it.label = label;
    it.desc = desc;
    it.icon = (c ? o.delim == c : o.delim == 0) ? ic::Check : 0;
    it.accept = [ws, c] {
      if (auto s = ws.lock()) csv::SetDelimiter(s.get(), c);
    };
    items.push_back(std::move(it));
  };
  o.detVersion = UINT64_MAX;  // (detected again from the current text)
  char auto_ = 0;
  {
    char keep = o.delim;
    o.delim = 0;
    auto_ = csv::Delimiter(src);
    o.delim = keep;
  }
  add(L"自动检测", L"当前检测到: " + csv::DelimName(auto_), 0);
  add(L"逗号", L",", ',');
  add(L"制表符", L"Tab", '\t');
  add(L"分号", L";", ';');
  add(L"竖线", L"|", '|');
  PickItem other;
  other.label = L"其他字符...";
  bool custom = o.delim && wstring(L",\t;|").find((wchar_t)(uint8_t)o.delim) == wstring::npos;
  other.icon = custom ? ic::Check : 0;
  if (custom) other.desc = L"当前: " + csv::DelimName(o.delim);
  other.accept = [ws] {
    g_wb->quick->OpenInput(L"分隔符 (一个 ASCII 字符，例如 : 或 ^)", L"", [ws](const wstring& text) {
      auto s = ws.lock();
      if (!s) return;
      wstring t = text == L"\\t" ? L"\t" : text;
      if (t.size() != 1 || t[0] > 0x7E || t[0] == L'"' || t[0] == L'\r' || t[0] == L'\n' || (t[0] < 0x20 && t[0] != L'\t'))
        return g_wb->Notify(L"分隔符须是一个 ASCII 字符 (不能是引号或换行)。", 1);
      csv::SetDelimiter(s.get(), (char)t[0]);
    });
  };
  items.push_back(std::move(other));
  int sel = 0;
  for (size_t i = 0; i < items.size(); i++)
    if (items[i].icon == ic::Check) sel = (int)i;
  g_wb->quick->OpenList(L"CSV 分隔符 — " + src->title, std::move(items), sel);
}

// the CSV document a command acts on: the active one, or the active table's source
Doc* CsvSource() {
  Doc* d = g_wb->ActiveDoc();
  if (csv::IsCsvDoc(d)) return d;
  if (csvview::IsTable(d)) return d->source.lock().get();
  return nullptr;
}

void ViewAsCsv() {
  EditorGroup* g = g_wb->ActiveGroup();
  Doc* d = g ? g->Current() : nullptr;
  if (!d || !(d->kind == DocKind::Text || d->kind == DocKind::Huge) || d->binary) return;
  const Lang* l = LangById(PathExt(d->path) == L"tsv" ? L"tsv" : L"csv");
  csv::OptsOf(d).asCsv = true;
  if (d->kind == DocKind::Text) g->SetLanguage(l);
  else {
    d->lang = l;
    g_wb->UpdateStatus();
  }
  csvview::OpenTable(g_wb->Share(d), false);
}
}  // namespace

// ---------------------------------------------------------------- module
namespace csvview {
bool IsTable(const Doc* d) { return d && d->kind == DocKind::Preview && d->csvTable; }

void OpenTable(const DocPtr& src, bool beside) {
  if (!src || !csv::IsCsvDoc(src.get())) return;
  DocPtr tv;
  for (auto& d : g_wb->Docs())
    if (d->csvTable && d->source.lock() == src) tv = d;
  if (!tv) {
    tv = std::make_shared<Doc>();
    tv->kind = DocKind::Preview;
    tv->source = src;
    tv->title = src->title + L" (表格)";
    tv->tip = L"CSV 表格: " + src->DisplayPath();
    tv->readOnly = true;
    tv->lang = src->lang;
    tv->csvTable = std::make_shared<csv::Table>(src);
    g_wb->Docs().push_back(tv);
  }
  EditorGroup* srcGroup = g_wb->ActiveGroup();
  EditorGroup* target = beside ? g_wb->SplitEditor(false) : srcGroup;
  if (!target) return;
  target->ShowDoc(tv, !beside);
  if (beside && srcGroup && target != srcGroup) {
    int dup = target->IndexOf(src.get());  // (SplitEditor shows the current document there too)
    if (dup >= 0 && target->tabs.size() > 1) target->CloseTab(dup, false);
    g_wb->SetActiveGroup(srcGroup);
    srcGroup->FocusEditor();
  }
}

CsvView* Create(EditorGroup* g) {
  auto* v = new CsvView();
  v->CreateView(g->hwnd);
  v->onState = [g] {
    if (g_wb->ActiveGroup() == g) g_wb->UpdateStatus();
  };
  v->onFocus = [g] { g_wb->SetActiveGroup(g); };
  return v;
}

void EditorNotify(EditorGroup* g, void* p) {
  auto* n = (SCNotification*)p;
  if (n->nmhdr.code != SCN_STYLENEEDED) return;
  Doc* d = g->Attached();
  if (csv::IsCsvDoc(d)) csv::StyleNeeded(g->sci, d, n->position);
}

void SetupEditor(EditorGroup* g, Doc* d) {
  if (csv::IsCsvDoc(d)) csv::SetupEditorStyles(g->sci, d);
}

void AddStatusItems(std::vector<StatusItem>&, std::vector<StatusItem>& R, Doc* d) {
  if (!d) return;
  EditorGroup* g = g_wb->ActiveGroup();
  if (IsTable(d)) {
    if (g && g->table && g->table->Current() == d) g->table->StatusItems(R);
    return;
  }
  if (!csv::IsCsvDoc(d)) return;
  std::vector<StatusItem> mine;
  uint32_t col = 0;
  wstring name;
  if (g && g->Attached() == d && csv::CaretField(g->sci, d, col, name)) {
    StatusItem c;
    c.text = Format(L"列 %u", col + 1) + (name.empty() ? L"" : L": " + name);
    if (c.text.size() > 40) c.text = c.text.substr(0, 39) + L"…";
    c.tip = L"光标所在的字段" + wstring(name.empty() ? L"" : L" (标题行中的列名)") + L"\n点击以表格查看 (Ctrl+Shift+V)";
    std::weak_ptr<Doc> wd = g_wb->Share(d);
    c.onClick = [wd] {
      if (auto s = wd.lock()) OpenTable(s, false);
    };
    mine.push_back(c);
  }
  StatusItem dl;
  dl.text = csv::DelimShort(csv::Delimiter(d));
  dl.tip = L"CSV 分隔符: " + csv::DelimName(csv::Delimiter(d)) + (csv::OptsOf(d).delim ? L" (手动设置)" : L" (自动检测)") +
           L"\n点击更改";
  dl.onClick = [d] { PickDelimiter(d); };
  mine.push_back(dl);
  // next to 行 x，列 y
  size_t at = R.size();
  for (size_t i = 0; i < R.size(); i++)
    if (R[i].tip == L"转到行/列") at = i + 1;
  R.insert(R.begin() + at, mine.begin(), mine.end());
}

wchar_t TitleAction(Doc* d, wstring* tip) {
  if (csv::IsCsvDoc(d)) {
    if (tip) *tip = L"在侧边以表格查看 (Ctrl+K V)";
    return kTableGlyph;
  }
  if (IsTable(d)) {
    if (tip) *tip = L"显示源文本 (Ctrl+Shift+V)";
    return ic::GoToFile;
  }
  return 0;
}

void RunTitleAction(EditorGroup* g) {
  Doc* d = g->Current();
  if (csv::IsCsvDoc(d)) OpenTable(g_wb->Share(d), true);
  else if (IsTable(d)) ShowSource(g, d);
}

void AddTabMenu(HMENU m, Doc* d) {
  if (csv::IsCsvDoc(d)) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 80, L"以表格查看\tCtrl+Shift+V");
    AppendMenuW(m, MF_STRING, 81, L"设置 CSV 分隔符...");
  } else if (IsTable(d)) {
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 82, L"显示源文本\tCtrl+Shift+V");
    AppendMenuW(m, MF_STRING, 81, L"设置 CSV 分隔符...");
  }
}

void TabMenuPick(int id, const DocPtr& d) {
  if (!d) return;
  if (id == 80) OpenTable(d, false);
  else if (id == 81) PickDelimiter(IsTable(d.get()) ? d->source.lock().get() : d.get());
  else if (id == 82) {
    for (int i = 0; i < g_wb->GroupCount(); i++)
      if (g_wb->Group(i)->Current() == d.get()) return ShowSource(g_wb->Group(i), d.get());
  }
}

bool Find(EditorGroup* g) {
  if (!g || !IsTable(g->Current()) || !g->table || g->table->Current() != g->Current()) return false;
  g->table->FocusFilter();
  return true;
}

bool GotoPrompt(EditorGroup* g) {
  if (!g || !IsTable(g->Current()) || !g->table || g->table->Current() != g->Current()) return false;
  g->table->PromptGoto();
  return true;
}

void RegisterCommands() {
  auto csvDoc = [] { return csv::IsCsvDoc(g_wb->ActiveDoc()); };
  auto tableDoc = [] { return IsTable(g_wb->ActiveDoc()); };
  auto either = [] { return CsvSource() != nullptr; };
  cmds::Add(L"csv.showTable", L"CSV: 以表格查看", L"Ctrl+Shift+V", [] { OpenTable(g_wb->Share(g_wb->ActiveDoc()), false); }, csvDoc);
  cmds::Add(L"csv.showTableSide", L"CSV: 在侧边以表格查看", L"Ctrl+K V", [] { OpenTable(g_wb->Share(g_wb->ActiveDoc()), true); }, csvDoc);
  cmds::Add(L"csv.showSource", L"CSV: 显示源文本", L"Ctrl+Shift+V", [] { ShowSource(g_wb->ActiveGroup(), g_wb->ActiveDoc()); }, tableDoc);
  cmds::Add(L"csv.setDelimiter", L"CSV: 设置分隔符...", L"", [] { PickDelimiter(CsvSource()); }, either);
  cmds::Add(L"csv.toggleHeader", L"CSV: 切换首行为标题", L"", [] {
    if (Doc* s = CsvSource()) csv::SetHeader(s, !csv::OptsOf(s).header);
  }, either);
  cmds::Add(L"csv.viewAsCsv", L"按 CSV 查看", L"", [] { ViewAsCsv(); }, [] {
    Doc* d = g_wb->ActiveDoc();
    return d && (d->kind == DocKind::Text || d->kind == DocKind::Huge) && !d->binary;
  });
}

wstring Remote(const wstring& op, const wstring& arg) {
  if (op == L"open") {
    Doc* d = g_wb->ActiveDoc();
    if (!csv::IsCsvDoc(d)) return L"error: the active document is not CSV";
    OpenTable(g_wb->Share(d), arg == L"side");
    return L"ok";
  }
  if (op == L"viewas") return ViewAsCsv(), L"ok";
  if (op == L"editor") {  // the editor's caret field and delimiter (as the status bar shows them)
    EditorGroup* g = g_wb->ActiveGroup();
    Doc* d = g ? g->Current() : nullptr;
    if (!csv::IsCsvDoc(d)) return L"error: no CSV document";
    std::vector<StatusItem> L, R;
    AddStatusItems(L, R, d);
    wstring s;
    for (auto& i : R) s += (s.empty() ? L"" : L" | ") + i.text;
    if (g->Attached() == d) {  // the styles of the caret's line (column colours)
      sptr_t pos = g->sci(SCI_GETCURRENTPOS), line = g->sci(SCI_LINEFROMPOSITION, pos);
      sptr_t a = g->sci(SCI_POSITIONFROMLINE, line), b = g->sci(SCI_GETLINEENDPOSITION, line);
      g->sci(SCI_COLOURISE, 0, b);
      wstring st;
      for (sptr_t p = a; p < b && p < a + 80; p++) st += (wchar_t)(L'0' + g->sci(SCI_GETSTYLEAT, p));
      s += L" styles=" + st + Format(L" endStyled=%lld", (long long)g->sci(SCI_GETENDSTYLED));
    }
    return s;
  }
  if (op == L"delim" || op == L"header") {  // (also without a table: the active CSV document)
    Doc* s = CsvSource();
    if (!s) return L"error: no CSV document";
    if (op == L"header") {
      csv::SetHeader(s, arg != L"0");
      return L"ok";
    }
    char c = arg == L"auto" ? 0 : arg == L"comma" ? ',' : arg == L"tab" ? '\t' : arg == L"semicolon" ? ';'
           : arg == L"pipe" ? '|' : arg.size() == 1 ? (char)arg[0] : -1;
    if (c == -1) return L"error: delim auto|comma|tab|semicolon|pipe|<c>";
    csv::SetDelimiter(s, c);
    return L"ok";
  }
  CsvView* v = ActiveView();
  if (!v) return L"error: no table shown";
  return v->Remote(op, arg);
}
}  // namespace csvview

// ---------------------------------------------------------------- view
CsvView::CsvView() = default;
CsvView::~CsvView() {
  if (t_ && t_->onChange) t_->onChange = nullptr;
}

bool CsvView::CreateView(HWND parent) {
  if (!Create(parent, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS)) return false;
  filter_ = std::make_unique<TextInput>();
  filter_->Create(hwnd, false, L"筛选 (Ctrl+F)");
  filter_->onChange = [this] {
    if (!t_) return;
    if (t_->Records() > 200000) SetTimer(hwnd, kFilterTimer, 250, nullptr);  // (large: once the typing pauses)
    else ApplyFilterText();
    Invalidate();
  };
  filter_->onKey = [this](UINT vk, unsigned mods) -> bool {
    if (mods & (MOD_CTRL_ | MOD_ALT_)) return false;
    switch (vk) {
      case VK_DOWN:
      case VK_RETURN:
      case VK_TAB:
        ApplyFilterText();
        Focus();
        return true;
      case VK_ESCAPE:
        if (!filter_->Text().empty()) filter_->SetText(L"");
        else Focus();
        return true;
    }
    return false;
  };
  filter_->onFocus = [this](bool f) {
    if (f && onFocus) onFocus();
    Invalidate();
  };
  ApplyZoom(0);
  return true;
}

void CsvView::SetDoc(DocPtr d) {
  if (doc_ == d) return;
  doc_ = std::move(d);
  t_ = doc_ ? doc_->csvTable.get() : nullptr;
  resizeCol_ = -1;
  selecting_ = hdragging_ = false;
  tipRow_ = -2;
  if (!t_) {
    KillTimer(hwnd, kPollTimer);
    return;
  }
  csv::Table* t = t_;
  t_->onChange = [t] { NotifyViews(t); };
  if (filter_ && filter_->Text() != t_->Filter()) {
    auto keep = std::move(filter_->onChange);
    filter_->SetText(t_->Filter());
    filter_->onChange = std::move(keep);
  }
  SetTimer(hwnd, kPollTimer, 250, nullptr);
  t_->Poll();
  ClampScroll();
  LayoutFilter();
  Invalidate();
}

void CsvView::ApplyZoom(int zoom) {
  scale_ = std::clamp(10.5f + zoom, 6.f, 40.f) / 10.5f;
  fontSize_ = 13.f * scale_;
  cell_ = gfx::MakeFormat(gfx::UiFont(), fontSize_);
  head_ = gfx::MakeFormat(gfx::UiFont(), fontSize_, DWRITE_FONT_WEIGHT_SEMI_BOLD);
  num_ = gfx::MakeFormat(gfx::UiFont(), fontSize_ * 0.92f);
  rowH_ = std::round(fontSize_ * 1.75f);
  charW_ = gfx::TextWidth(L"0123456789", cell_.Get()) / 10;
  if (charW_ <= 0) charW_ = fontSize_ * 0.55f;
  ClampScroll();
  Invalidate();
}

void CsvView::Resized() {
  LayoutFilter();
  ClampScroll();
  Invalidate();
}

void CsvView::LayoutFilter() {
  if (!filter_) return;
  filter_->ApplyFont(dpi);
  float x, w;
  PartRect(kNone, x, w);  // (kNone: the filter box)
  float right = t_ && !filter_->Text().empty() ? 24.f : 4.f;
  filter_->Move(Px(x + 24), Px(8), std::max(0, Px(w - 24 - right)), Px(BarH() - 16));
  filter_->Show(t_ != nullptr && Visible());
}

void CsvView::FocusFilter() {
  if (!filter_) return;
  LayoutFilter();
  filter_->Show(true);
  filter_->Focus();
  filter_->SelectAll();
}

bool CsvView::OwnsFocus() const {
  HWND f = GetFocus();
  return f && (f == hwnd || (filter_ && f == filter_->hwnd));
}

void CsvView::ApplyFilterText() {
  KillTimer(hwnd, kFilterTimer);
  if (!t_ || !filter_) return;
  t_->SetFilter(filter_->Text(), t_->FilterCol());
}

// ---------------------------------------------------------------- geometry
float CsvView::GutterW() const {
  uint64_t n = t_ ? t_->DataRows() : 0;
  int digits = 3;
  for (uint64_t v = n; v >= 1000; v /= 10) digits++;
  return std::round(digits * charW_ * 0.92f + 22);
}

float CsvView::ColW(uint32_t c) const {
  float w = t_ && c < t_->widths.size() ? t_->widths[c] : 100.f;
  return std::round(w * scale_);
}

float CsvView::ColX(uint32_t c) const {
  float x = 0;
  for (uint32_t i = 0; i < c; i++) x += ColW(i);
  return x;
}

float CsvView::TotalW() const { return t_ ? ColX(t_->Cols()) : 0; }

bool CsvView::HBarShown() const { return t_ && t_->Ready() && TotalW() > ViewW() + 0.5f; }

void CsvView::EnsureWidths() {
  if (!t_ || !t_->Ready()) return;
  uint32_t cols = t_->Cols();
  if (t_->widths.size() == cols && t_->widthsFor == t_->Generation()) return;
  size_t had = t_->widths.size();
  if (t_->widthsFor == t_->Generation() && had >= cols) return;
  t_->widthsFor = t_->Generation();
  if (had >= cols) {  // (a re-read: the widths the user had stay)
    t_->widths.resize(cols);
    return;
  }
  // new columns: from the header and the first rows (estimated: narrow characters by the font's average width,
  // wide ones (CJK) a full em), capped
  std::vector<float> est(cols, 0);
  float narrow = gfx::TextWidth(L"abcdefghijklmnopqrstuvwxyz0123456789", cell_.Get()) / 36;
  auto width = [&](const wstring& s) {
    float w = 0;
    for (wchar_t ch : s) w += ch >= 0x1100 ? fontSize_ : narrow;
    return w;
  };
  uint64_t first = t_->Header() ? 1 : 0, last = std::min<uint64_t>(t_->Records(), first + kSampleRows);
  if (last > first) t_->Prefetch(0, last - first - 1);  // (file order: view rows = data rows before sorting)
  for (uint64_t r = first; r < last; r++) {
    auto& cells = t_->Cells(r);
    for (uint32_t c = (uint32_t)had; c < cols && c < cells.size(); c++) est[c] = std::max(est[c], width(cells[c]));
  }
  for (uint32_t c = (uint32_t)had; c < cols; c++) {
    float head = 0;
    if (t_->Header() && c < 500) head = gfx::TextWidth(t_->ColumnName(c), head_.Get()) + 20;  // (+ the sort arrow)
    else head = width(Format(L"列 %u", c + 1)) + 20;
    float w = std::max(est[c] + 2 * kPad + 2, head);
    t_->widths.push_back(std::clamp(w / scale_, kMinCol, kMaxAuto));
  }
}

void CsvView::FitColumn(uint32_t c) {
  if (!t_ || c >= t_->Cols()) return;
  EnsureWidths();
  float w = gfx::TextWidth(t_->ColumnName(c), head_.Get()) + 20;
  uint64_t rows = t_->ViewRows();
  auto measure = [&](uint64_t v) {
    auto& cells = t_->Cells(t_->RecordOf(t_->RowAt(v)));
    if (c < cells.size() && !cells[c].empty()) w = std::max(w, gfx::TextWidth(cells[c], cell_.Get()) + 2 * kPad + 2);
  };
  uint64_t top = t_->top, vis = (uint64_t)VisibleRows();
  t_->Prefetch(top, top + vis);
  for (uint64_t v = top; v < rows && v <= top + vis; v++) measure(v);
  for (uint64_t v = 0; v < rows && v < 100; v++) measure(v);
  t_->widths[c] = std::clamp(w / scale_, kMinCol * 0.75f, kMaxFit);
  ClampScroll();
  Invalidate();
}

void CsvView::ClampScroll() {
  if (!t_) return;
  uint64_t rows = t_->ViewRows(), vis = (uint64_t)VisibleRows();
  uint64_t maxTop = rows > vis ? rows - vis : 0;
  if (t_->top > maxTop) t_->top = maxTop;
  float xo = t_->xoff * scale_;
  xo = std::clamp(xo, 0.f, MaxXOff());
  t_->xoff = xo / scale_;
}

void CsvView::EnsureVisible(uint64_t row, uint32_t col) {
  uint64_t vis = (uint64_t)VisibleRows();
  if (row < t_->top) t_->top = row;
  else if (row >= t_->top + vis) t_->top = row - vis + 1;
  float x = ColX(col), w = ColW(col), xo = t_->xoff * scale_, vw = ViewW();
  if (x < xo || w >= vw) xo = x;
  else if (x + w > xo + vw) xo = x + w - vw;
  t_->xoff = xo / scale_;
  ClampScroll();
}

void CsvView::MoveCaret(int64_t row, int64_t col, bool extend) {
  if (!t_ || !t_->Ready()) return;
  int64_t rows = (int64_t)t_->ViewRows(), cols = (int64_t)t_->Cols();
  row = std::clamp<int64_t>(row, 0, std::max<int64_t>(0, rows - 1));
  col = std::clamp<int64_t>(col, 0, std::max<int64_t>(0, cols - 1));
  t_->caretRow = (uint64_t)row;
  t_->caretCol = (uint32_t)col;
  if (!extend) {
    t_->anchorRow = t_->caretRow;
    t_->anchorCol = t_->caretCol;
  }
  EnsureWidths();
  EnsureVisible(t_->caretRow, t_->caretCol);
  Changed();
}

void CsvView::SelectAll() {
  if (!t_ || !t_->Ready() || !t_->ViewRows()) return;
  t_->anchorRow = 0;
  t_->anchorCol = 0;
  t_->caretRow = t_->ViewRows() - 1;
  t_->caretCol = t_->Cols() - 1;
  Changed();
}

void CsvView::Changed() {
  Invalidate();
  if (onState) onState();
}

void CsvView::TableChanged() {
  if (!t_) return;
  EnsureWidths();
  ClampScroll();
  if (t_->revealCaret) {
    t_->revealCaret = false;
    if (t_->ViewRows()) EnsureVisible(t_->caretRow, t_->caretCol);
  }
  LayoutFilter();
  Invalidate();
  if (onState) onState();
}

void CsvView::PartRect(int part, float& x, float& w) const {
  auto* ui = gfx::Fmt(gfx::Role::UI);
  float fx = 8, fw = std::clamp(W() * 0.32f, 150.f, 300.f);
  if (part == kNone) return x = fx, w = fw, void();
  if (part == kFilterClear) return x = fx + fw - 24, w = 20, void();
  if (part == kFilterCol) {
    wstring label = !t_ || t_->FilterCol() < 0 ? L"所有列" : t_->ColumnName((uint32_t)t_->FilterCol());
    if (label.size() > 16) label = label.substr(0, 15) + L"…";
    x = fx + fw + 6;
    w = gfx::TextWidth(label, ui) + 30;
    return;
  }
  float hw = gfx::TextWidth(L"首行为标题", ui) + 34;
  if (part == kHeaderToggle) return x = W() - 8 - hw, w = hw, void();
  wstring dl = L"分隔符: " + (t_ ? csv::DelimShort(t_->Delim()) : wstring(L"逗号"));
  float dw = gfx::TextWidth(dl, ui) + 30;
  x = W() - 8 - hw - 6 - dw;
  w = dw;
}

int CsvView::PartAt(float x, float y) const {
  if (y < 4 || y > BarH() - 4 || !t_) return 0;
  float px, pw;
  if (!filter_->Text().empty()) {
    PartRect(kFilterClear, px, pw);
    if (x >= px && x < px + pw) return kFilterClear;
  }
  float cx, cw;
  PartRect(kFilterCol, cx, cw);
  if (x >= cx && x < cx + cw) return kFilterCol;
  PartRect(kDelim, px, pw);
  if (px > cx + cw + 8) {  // (narrow: the chips on the right are left out)
    if (x >= px && x < px + pw) return kDelim;
    PartRect(kHeaderToggle, px, pw);
    if (x >= px && x < px + pw) return kHeaderToggle;
  }
  return 0;
}

bool CsvView::HitCell(float x, float y, int64_t& row, int& col) const {
  if (!t_ || !t_->Ready() || y < BarH() || x < 0 || x >= W()) return false;
  if (y < GridY()) row = -1;
  else {
    uint64_t r = t_->top + (uint64_t)((y - GridY()) / rowH_);
    if (r >= t_->ViewRows()) return false;
    row = (int64_t)r;
  }
  if (x < GutterW()) {
    col = -1;
    return true;
  }
  float cx = GutterW() - t_->xoff * scale_;
  for (uint32_t c = 0; c < t_->Cols(); c++) {
    float w = ColW(c);
    if (x >= cx && x < cx + w) {
      col = (int)c;
      return true;
    }
    cx += w;
    if (cx > W()) break;
  }
  return false;
}

int CsvView::EdgeAt(float x, float y) const {
  if (!t_ || !t_->Ready() || y < BarH() || y >= GridY() || x < GutterW() + 3) return -1;
  float cx = GutterW() - t_->xoff * scale_;
  for (uint32_t c = 0; c < t_->Cols(); c++) {
    cx += ColW(c);
    if (std::abs(x - cx) <= 4) return (int)c;
    if (cx > x + 5) break;
  }
  return -1;
}

wstring CsvView::InfoText() const {
  if (!t_) return L"";
  wstring busy = t_->Busy();
  if (!busy.empty() && !t_->Ready()) return busy;
  if (!t_->Error().empty() && !t_->Ready()) return t_->Error();
  wstring s;
  if (!t_->Filter().empty() && t_->Ready())
    s = L"已筛选 " + FormatCount(t_->ViewRows()) + L" / " + FormatCount(t_->DataRows()) + L" 行";
  else s = FormatCount(t_->DataRows()) + L" 行";
  s += L" × " + FormatCount(t_->Cols()) + L" 列";
  if (size_t bad = t_->BadCount()) s += L" · " + FormatCount(bad) + L" 行字段数不一致";
  if (!busy.empty()) s += L" · " + busy;
  return s;
}

// ---------------------------------------------------------------- painting
void CsvView::Paint(Canvas& c) {
  const Theme& th = g_theme;
  D2D1_COLOR_F bg = Hex(th.edBg), fg = Hex(th.edFg), muted = Hex(th.edLineNo);
  c.Fill(0, 0, W(), H(), bg);
  if (!t_) return;
  EnsureWidths();
  ClampScroll();
  auto* ui = gfx::Fmt(gfx::Role::UI);
  bool focus = HasFocus();
  // ---- toolbar: filter box, column, info, delimiter, header
  {
    float fx, fw;
    PartRect(kNone, fx, fw);
    float by = 6, bh = BarH() - 12;
    c.Fill(fx, by, fw, bh, th.inputBg);
    c.Stroke(fx + 0.5f, by + 0.5f, fw - 1, bh - 1, GetFocus() == filter_->hwnd ? th.focusBorder : th.inputBorder);
    c.Icon(ic::Filter, fx + 13, by + bh / 2, t_->Filter().empty() ? th.fgMuted : th.accent, gfx::Role::IconSmall);
    if (!filter_->Text().empty()) {
      float cx, cw;
      PartRect(kFilterClear, cx, cw);
      if (hoverPart_ == kFilterClear) c.FillRound(cx, by + bh / 2 - 10, cw, 20, 3, th.hover);
      c.Icon(ic::Close, cx + cw / 2, by + bh / 2, th.fg, gfx::Role::IconSmall);
    }
    auto chip = [&](int part, const wstring& label, wchar_t icon, bool on) {
      float x, w;
      PartRect(part, x, w);
      if (hoverPart_ == part) c.FillRound(x, by, w, bh, 4, th.hover);
      else if (on) c.FillRound(x, by, w, bh, 4, Alpha(th.accent, 0.14f));
      c.Text(label, x + 9, by, w - 26, bh, on ? th.fg : th.fgMuted, ui);
      c.Icon(icon, x + w - 12, by + bh / 2, th.fgMuted, gfx::Role::IconSmall);
      return x + w;
    };
    wstring colLabel = t_->FilterCol() < 0 ? L"所有列" : t_->ColumnName((uint32_t)t_->FilterCol());
    if (colLabel.size() > 16) colLabel = colLabel.substr(0, 15) + L"…";
    float after = chip(kFilterCol, colLabel, ic::ChevronDown, t_->FilterCol() >= 0);
    float dx, dw;
    PartRect(kDelim, dx, dw);
    bool chips = dx > after + 8;
    float infoEnd = chips ? dx - 10 : W() - 8;
    if (chips) {
      chip(kDelim, L"分隔符: " + csv::DelimShort(t_->Delim()), ic::ChevronDown, false);
      float hx, hw;
      PartRect(kHeaderToggle, hx, hw);
      bool on = t_->Header();
      if (hoverPart_ == kHeaderToggle) c.FillRound(hx, by, hw, bh, 4, th.hover);
      c.StrokeRound(hx + 8.5f, by + bh / 2 - 6.5f, 13, 13, 2, on ? th.accent : th.inputBorder);
      if (on) {
        c.FillRound(hx + 8, by + bh / 2 - 7, 14, 14, 2, th.accent);
        c.Icon(ic::Check, hx + 15, by + bh / 2, th.buttonFg, gfx::Role::IconSmall);
      }
      c.Text(L"首行为标题", hx + 28, by, hw - 30, bh, th.fg, ui);
    }
    wstring info = InfoText();
    bool err = !t_->Error().empty();
    if (infoEnd - after - 14 > 40)
      c.Text(info, after + 14, by, infoEnd - after - 14, bh, err ? Hex(0xF14C4C) : th.fgMuted, ui);
    double prog = t_->Progress();
    c.Line(0, BarH() - 0.5f, W(), BarH() - 0.5f, th.border);
    if (prog >= 0) c.Fill(0, BarH() - 2, (float)(W() * prog), 2, th.accent);
  }
  if (!t_->Ready()) {
    wstring msg = !t_->Error().empty() ? t_->Error() : t_->Busy().empty() ? L"正在读取…" : t_->Busy();
    c.Text(msg, 20, BarH() + 30, W() - 40, 30, th.fgMuted, ui, DWRITE_TEXT_ALIGNMENT_CENTER);
    return;
  }
  // ---- grid
  float gw = GutterW(), gy = GridY(), hh = HeadH(), rh = rowH_;
  float xo = t_->xoff * scale_;
  uint32_t cols = t_->Cols();
  uint64_t rows = t_->ViewRows(), top = t_->top;
  int vis = VisibleRows();
  uint64_t last = std::min<uint64_t>(rows, top + vis + 1);
  if (last > top) t_->Prefetch(top, last - 1);
  // visible columns
  uint32_t c0 = 0;
  float x0 = 0;
  while (c0 < cols && x0 + ColW(c0) <= xo) x0 += ColW(c0++);
  uint32_t c1 = c0;
  for (float x = x0; c1 < cols && x < xo + (W() - gw); c1++) x += ColW(c1);
  uint64_t r0 = std::min(t_->anchorRow, t_->caretRow), r1 = std::max(t_->anchorRow, t_->caretRow);
  uint32_t s0 = std::min(t_->anchorCol, t_->caretCol), s1 = std::max(t_->anchorCol, t_->caretCol);
  bool multi = r0 != r1 || s0 != s1;
  D2D1_COLOR_F band = Alpha(th.fg, th.dark ? 0.045f : 0.035f), lineCol = Alpha(th.fgMuted, th.dark ? 0.16f : 0.14f);
  D2D1_COLOR_F badCol = Hex(th.dark ? 0xCCA700 : 0xBF8803);
  D2D1_COLOR_F sel = Hex(focus ? th.edSelection : th.edSelectionInactive);
  // header row
  c.Fill(0, BarH(), W(), hh, band);
  c.PushClip(gw, BarH(), W() - gw, hh);
  {
    float x = gw + x0 - xo;
    for (uint32_t col = c0; col < c1; col++) {
      float w = ColW(col);
      if (multi && col >= s0 && col <= s1) c.Fill(x, BarH(), w, hh, Alpha(sel, 0.6f));
      else if (col == t_->caretCol) c.Fill(x, BarH(), w, hh, Alpha(th.fg, 0.05f));
      bool sorted = t_->SortCol() == (int)col && t_->SortDir() != 0;
      bool filtered = t_->FilterCol() == (int)col && !t_->Filter().empty();
      float icons = (sorted ? 16.f : 0.f) + (filtered ? 16.f : 0.f);
      wstring name = t_->Header() ? t_->ColumnName(col) : Format(L"列 %u", col + 1);
      bool numeric = t_->Numeric(col);
      c.Text(name, x + kPad, BarH(), w - 2 * kPad - icons, hh, t_->Header() ? fg : th.fgMuted, head_.Get(),
             numeric ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
      float ix = numeric ? x + w - kPad - 6 : x + w - kPad - 6;
      if (sorted) {
        c.Icon(t_->SortDir() > 0 ? ic::ArrowUp : ic::ArrowDown, ix, BarH() + hh / 2, th.accent, gfx::Role::IconSmall);
        ix -= 16;
      }
      if (filtered) c.Icon(ic::Filter, ix, BarH() + hh / 2, th.accent, gfx::Role::IconSmall);
      x += w;
      c.Line(x - 0.5f, BarH() + 4, x - 0.5f, BarH() + hh - 4, lineCol);
    }
  }
  c.PopClip();
  c.Line(0, gy - 0.5f, W(), gy - 0.5f, th.border);
  // rows
  c.PushClip(0, gy, W(), GridH());
  if (!rows) {
    c.Text(t_->Filter().empty() ? L"没有数据行" : L"没有符合筛选条件的行", gw + 12, gy + 8, W() - gw - 24, rh, th.fgMuted, ui);
  }
  for (uint64_t v = top; v < last; v++) {
    float y = gy + (float)(v - top) * rh;
    uint64_t row = t_->RowAt(v), rec = t_->RecordOf(row);
    const auto& cells = t_->Cells(rec);
    int bad = t_->BadFields(rec);
    bool caretRow = v == t_->caretRow;
    if (bad >= 0) c.Fill(0, y, W(), rh, Alpha(badCol, th.dark ? 0.10f : 0.09f));
    else if (caretRow && !multi) c.Fill(0, y, W(), rh, Hex(th.edCaretLine));
    bool rowSel = multi && v >= r0 && v <= r1;
    c.PushClip(gw, y, W() - gw, rh);
    float x = gw + x0 - xo;
    for (uint32_t col = c0; col < c1; col++) {
      float w = ColW(col);
      if (rowSel && col >= s0 && col <= s1) c.Fill(x, y, w, rh, sel);
      if (col < cells.size() && !cells[col].empty()) {
        bool numeric = t_->Numeric(col);
        c.Text(cells[col], x + kPad, y, w - 2 * kPad, rh, fg, cell_.Get(),
               numeric ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
      }
      x += w;
      c.Line(x - 0.5f, y, x - 0.5f, y + rh, lineCol);
    }
    if (caretRow && t_->caretCol >= c0 && t_->caretCol < c1) {  // the caret cell
      float cx = gw + ColX(t_->caretCol) - xo, cw = ColW(t_->caretCol);
      c.Stroke(cx + 0.5f, y + 0.5f, cw - 1, rh - 1, focus ? th.focusBorder : Alpha(th.fgMuted, 0.7f), focus ? 1.5f : 1.f);
    }
    c.PopClip();
    c.Line(gw, y + rh - 0.5f, W(), y + rh - 0.5f, lineCol);
    // row number (the data row in the file)
    c.Fill(0, y, gw, rh, band);
    if (rowSel) c.Fill(0, y, gw, rh, Alpha(sel, 0.6f));
    if (bad >= 0) c.Icon(ic::Warning, 10, y + rh / 2, badCol, gfx::Role::IconSmall);
    c.Text(FormatCount(row + 1), 4, y, gw - 10, rh, caretRow ? Hex(th.edLineNoActive) : muted, num_.Get(),
           DWRITE_TEXT_ALIGNMENT_TRAILING);
  }
  c.PopClip();
  c.Fill(0, BarH(), gw, hh, band);
  c.Line(gw - 0.5f, BarH(), gw - 0.5f, gy + std::min<float>(GridH(), (float)(last - top) * rh), th.border);
  // scroll bars
  vbar_.total = (double)rows;
  vbar_.page = vis;
  vbar_.pos = (double)top;
  vbar_.w = 14;
  vbar_.SetTrack(W() - 14, gy, GridH());
  vbar_.Paint(c);
  if (HBarShown()) {
    float tx = gw, tw = W() - 14 - gw, ty = H() - HBarH();
    float thumbW = std::max(24.f, tw * ViewW() / TotalW());
    float thumbX = tx + (tw - thumbW) * (MaxXOff() > 0 ? xo / MaxXOff() : 0);
    c.Fill(thumbX, ty + 2, thumbW, HBarH() - 3, hdragging_ || hoverPart_ == 100 ? th.scrollThumbHover : th.scrollThumb);
  }
  paintGen_ = t_->Generation();
}

// ---------------------------------------------------------------- input
HCURSOR CsvView::CursorAt(float x, float y) {
  if (resizeCol_ >= 0 || EdgeAt(x, y) >= 0) return LoadCursor(nullptr, IDC_SIZEWE);
  if (PartAt(x, y)) return LoadCursor(nullptr, IDC_HAND);
  return LoadCursor(nullptr, IDC_ARROW);
}

void CsvView::MouseDown(float x, float y, int b, unsigned mods, bool dbl) {
  HideTip();
  tipRow_ = -2;
  if (!t_) return;
  if (int part = PartAt(x, y); part && b == 0) {
    if (part == kFilterClear) {
      filter_->SetText(L"");
      ApplyFilterText();
      filter_->Focus();
    } else if (part == kFilterCol) ColumnMenu();
    else if (part == kDelim) {
      if (DocPtr s = doc_->source.lock()) PickDelimiter(s.get());
    } else if (part == kHeaderToggle) {
      if (DocPtr s = doc_->source.lock()) csv::SetHeader(s.get(), !csv::OptsOf(s.get()).header);
    }
    return;
  }
  if (y < BarH()) {
    float fx, fw;
    PartRect(kNone, fx, fw);
    if (x >= fx && x < fx + fw) filter_->Focus();
    else Focus();
    return;
  }
  Focus();
  if (!t_->Ready()) return;
  if (b == 0 && vbar_.Down(x, y)) {
    if (vbar_.dragging) Capture(true);
    else {
      t_->top = (uint64_t)vbar_.pos;
      ClampScroll();
    }
    Invalidate();
    return;
  }
  if (b == 0 && HBarShown() && y >= H() - HBarH() && x >= GutterW()) {
    float tx = GutterW(), tw = W() - 14 - tx;
    float thumbW = std::max(24.f, tw * ViewW() / TotalW());
    float xo = t_->xoff * scale_;
    float thumbX = tx + (tw - thumbW) * (MaxXOff() > 0 ? xo / MaxXOff() : 0);
    if (x >= thumbX && x < thumbX + thumbW) {
      hdragging_ = true;
      hdragX0_ = x;
      hdragOff0_ = xo;
      Capture(true);
    } else {
      xo += x < thumbX ? -ViewW() : ViewW();
      t_->xoff = std::clamp(xo, 0.f, MaxXOff()) / scale_;
    }
    Invalidate();
    return;
  }
  if (int edge = EdgeAt(x, y); edge >= 0 && b == 0) {
    if (dbl) return FitColumn((uint32_t)edge);
    resizeCol_ = edge;
    resizeX0_ = x;
    resizeW0_ = ColW((uint32_t)edge);
    Capture(true);
    return;
  }
  int64_t row;
  int col;
  if (!HitCell(x, y, row, col)) return;
  bool shift = mods & MOD_SHIFT_;
  if (b == 1) {  // right click: on the selection keeps it
    uint64_t r0 = std::min(t_->anchorRow, t_->caretRow), r1 = std::max(t_->anchorRow, t_->caretRow);
    uint32_t s0 = std::min(t_->anchorCol, t_->caretCol), s1 = std::max(t_->anchorCol, t_->caretCol);
    bool inside = row >= 0 && col >= 0 && (uint64_t)row >= r0 && (uint64_t)row <= r1 && (uint32_t)col >= s0 && (uint32_t)col <= s1;
    if (!inside && row >= 0 && col >= 0) MoveCaret(row, col, false);
    ShowMenu();
    return;
  }
  if (b != 0) return;
  if (row < 0) {  // the header: sort by the column (ascending, descending, file order)
    if (col < 0) return SelectAll();
    int dir = t_->SortCol() == col ? (t_->SortDir() > 0 ? -1 : t_->SortDir() < 0 ? 0 : 1) : 1;
    t_->SetSort(col, dir);
    Changed();
    return;
  }
  if (col < 0) {  // a row number: the whole row
    if (!shift) {
      t_->anchorRow = (uint64_t)row;
      t_->anchorCol = 0;
    }
    t_->caretRow = (uint64_t)row;
    t_->caretCol = t_->Cols() ? t_->Cols() - 1 : 0;
    EnsureVisible(t_->caretRow, 0);
    Changed();
    return;
  }
  MoveCaret(row, col, shift);
  if (dbl) return Jump();
  selecting_ = true;
  Capture(true);
}

void CsvView::MouseMove(float x, float y, unsigned) {
  if (!t_) return;
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) {
      t_->top = (uint64_t)vbar_.pos;
      ClampScroll();
      Invalidate();
    }
    return;
  }
  if (hdragging_) {
    float tw = W() - 14 - GutterW(), thumbW = std::max(24.f, tw * ViewW() / TotalW());
    float span = tw - thumbW;
    float xo = hdragOff0_ + (span > 0 ? (x - hdragX0_) * MaxXOff() / span : 0);
    t_->xoff = std::clamp(xo, 0.f, MaxXOff()) / scale_;
    Invalidate();
    return;
  }
  if (resizeCol_ >= 0) {
    float w = std::max(kMinCol * 0.75f * scale_, resizeW0_ + x - resizeX0_);
    if ((size_t)resizeCol_ < t_->widths.size()) t_->widths[resizeCol_] = w / scale_;
    ClampScroll();
    Invalidate();
    return;
  }
  if (selecting_ && Captured()) {
    float gy = GridY();
    if (y < gy && t_->top > 0) t_->top--;  // past the edges: scroll
    else if (y > gy + GridH()) t_->top++;
    float xo = t_->xoff * scale_;
    if (x < GutterW()) xo -= 20;
    else if (x > W() - 14) xo += 20;
    t_->xoff = std::clamp(xo, 0.f, MaxXOff()) / scale_;
    ClampScroll();
    int64_t row;
    int col;
    float cy = std::clamp(y, gy, gy + GridH() - 1), cx = std::clamp(x, GutterW() + 1, W() - 15);
    if (HitCell(cx, cy, row, col) && row >= 0 && col >= 0 && ((uint64_t)row != t_->caretRow || (uint32_t)col != t_->caretCol)) {
      t_->caretRow = (uint64_t)row;
      t_->caretCol = (uint32_t)col;
      Changed();
    } else Invalidate();
    return;
  }
  int part = PartAt(x, y);
  if (HBarShown() && y >= H() - HBarH() && x >= GutterW()) part = 100;
  bool vh = vbar_.Hit(x, y);
  if (part != hoverPart_ || vh != vbar_.hot) {
    hoverPart_ = part;
    vbar_.hot = vh;
    Invalidate();
  }
  UpdateTip(x, y);
}

void CsvView::UpdateTip(float x, float y) {
  int64_t row = -2;
  int col = -2;
  wstring tip;
  if (int part = PartAt(x, y)) {
    row = -10 - part;
    tip = part == kFilterClear ? L"清除筛选 (Esc)"
          : part == kFilterCol ? L"筛选的范围: 所有列或某一列"
          : part == kDelim     ? L"分隔符: " + csv::DelimName(t_->Delim()) + L" — 点击更改"
                               : L"第一行是否为列名 (标题行)";
  } else if (EdgeAt(x, y) >= 0) {
    row = -20;
    tip = L"拖动调整列宽，双击适应内容";
  } else if (HitCell(x, y, row, col)) {
    if (row < 0 && col >= 0) {
      wstring name = t_->ColumnName((uint32_t)col);
      tip = name + Format(L" (第 %d 列%s)", col + 1, t_->Numeric((uint32_t)col) ? L"，数字" : L"") +
            L"\n点击排序: 升序 → 降序 → 原顺序";
    } else if (row >= 0) {
      uint64_t rec = t_->RecordOf(t_->RowAt((uint64_t)row));
      int bad = t_->BadFields(rec);
      if (bad >= 0)
        tip = Format(L"此行有 %d 个字段，%s有 %u 个", bad, t_->Header() ? L"标题行" : L"第一行", t_->FirstCols());
      if (col >= 0) {
        auto& cells = t_->Cells(rec);
        if ((size_t)col < cells.size() && !cells[col].empty() &&
            gfx::TextWidth(cells[col], cell_.Get()) > ColW((uint32_t)col) - 2 * kPad) {
          wstring full = Widen(t_->RawField(rec, (uint32_t)col));
          if (full.size() > 2000) full = full.substr(0, 2000) + L"…";
          tip = tip.empty() ? full : full + L"\n\n" + tip;
        }
      }
    }
  }
  if (row == tipRow_ && col == tipCol_) return;
  tipRow_ = row;
  tipCol_ = col;
  tip_ = tip;
  if (tip.empty()) HideTip();
  else ShowTip(hwnd, tip);
}

void CsvView::MouseUp(float, float, int, unsigned) {
  vbar_.Up();
  selecting_ = hdragging_ = false;
  if (resizeCol_ >= 0) {
    resizeCol_ = -1;
    ClampScroll();
  }
  if (Captured()) Capture(false);
  Invalidate();
}

void CsvView::MouseLeave() {
  hoverPart_ = 0;
  vbar_.hot = false;
  tipRow_ = -2;
  tip_.clear();
  HideTip();
  Invalidate();
}

void CsvView::Wheel(float n, bool horizontal, unsigned mods) {
  if (!t_) return;
  if (mods & MOD_CTRL_) {
    g_wb->ApplyZoom(n > 0 ? 1 : -1);
    return;
  }
  HideTip();
  tipRow_ = -2;
  if (horizontal || (mods & MOD_SHIFT_)) {
    float xo = t_->xoff * scale_ + (horizontal ? n : -n) * 80;
    t_->xoff = std::clamp(xo, 0.f, MaxXOff()) / scale_;
  } else {
    int64_t top = (int64_t)t_->top - (int64_t)std::round(n * 3);
    t_->top = (uint64_t)std::max<int64_t>(0, top);
    ClampScroll();
  }
  Invalidate();
}

bool CsvView::KeyDown(UINT vk, unsigned mods) {
  if (!t_) return false;
  bool ctrl = mods & MOD_CTRL_, shift = mods & MOD_SHIFT_;
  if (mods & MOD_ALT_) return false;
  if (ctrl && !shift && vk == 'F') return FocusFilter(), true;
  if (ctrl && !shift && vk == 'G') return PromptGoto(), true;
  if (!t_->Ready()) return false;
  if (ctrl && !shift && (vk == 'C' || vk == VK_INSERT)) return Copy(), true;
  if (ctrl && !shift && vk == 'A') return SelectAll(), true;
  int64_t row = (int64_t)t_->caretRow, col = (int64_t)t_->caretCol;
  int64_t rows = (int64_t)t_->ViewRows(), cols = (int64_t)t_->Cols();
  int64_t page = std::max(1, VisibleRows() - 1);
  switch (vk) {
    case VK_RETURN: return Jump(), true;
    case VK_ESCAPE:
      if (t_->anchorRow != t_->caretRow || t_->anchorCol != t_->caretCol) {
        t_->anchorRow = t_->caretRow;
        t_->anchorCol = t_->caretCol;
        Changed();
        return true;
      }
      if (!t_->Filter().empty()) {
        filter_->SetText(L"");
        ApplyFilterText();
        return true;
      }
      return false;
    case VK_LEFT: col = ctrl ? 0 : col - 1; break;
    case VK_RIGHT: col = ctrl ? cols - 1 : col + 1; break;
    case VK_UP: row = ctrl ? 0 : row - 1; break;
    case VK_DOWN: row = ctrl ? rows - 1 : row + 1; break;
    case VK_TAB: col += shift ? -1 : 1; return MoveCaret(row, col, false), true;
    case VK_PRIOR:
      row -= page;
      t_->top = t_->top >= (uint64_t)page ? t_->top - page : 0;
      break;
    case VK_NEXT:
      row += page;
      t_->top += page;
      ClampScroll();
      break;
    case VK_HOME:
      col = 0;
      if (ctrl) row = 0;
      break;
    case VK_END:
      col = cols - 1;
      if (ctrl) row = rows - 1;
      break;
    default: return false;
  }
  MoveCaret(row, col, shift);
  return true;
}

void CsvView::FocusChanged(bool f) {
  if (f && onFocus) onFocus();
  Invalidate();
}

void CsvView::Timer(UINT_PTR id) {
  if (id == kFilterTimer) return ApplyFilterText();
  if (id != kPollTimer || !t_) return;
  t_->Poll();
  if (!t_->Busy().empty()) Invalidate();  // (the progress)
}

wstring CsvView::SelectionTsv(size_t* rowsCopied, bool* capped) {
  if (!t_ || !t_->Ready() || !t_->ViewRows()) return L"";
  uint64_t r0 = std::min(t_->anchorRow, t_->caretRow), r1 = std::max(t_->anchorRow, t_->caretRow);
  uint32_t s0 = std::min(t_->anchorCol, t_->caretCol), s1 = std::max(t_->anchorCol, t_->caretCol);
  if (r0 == r1 && s0 == s1) {  // one cell: its text as is
    if (rowsCopied) *rowsCopied = 1;
    return Widen(t_->RawField(t_->RecordOf(t_->RowAt(r0)), s0));
  }
  bool cap = r1 - r0 + 1 > kCopyRows;
  if (cap) r1 = r0 + kCopyRows - 1;
  if (capped) *capped = cap;
  wstring out;
  HANDLE h = INVALID_HANDLE_VALUE;
  string u;
  std::vector<string> f;
  for (uint64_t v = r0; v <= r1; v++) {
    t_->ReadRecord(t_->RecordOf(t_->RowAt(v)), u, &h);
    csv::SplitRecord(u, t_->Delim(), f);
    for (uint32_t c = s0; c <= s1; c++) {
      if (c > s0) out += L'\t';
      if (c < f.size()) out += Quote(f[c]);
    }
    out += L"\r\n";
  }
  if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  if (rowsCopied) *rowsCopied = (size_t)(r1 - r0 + 1);
  return out;
}

void CsvView::Copy() {
  bool capped = false;
  size_t n = 0;
  wstring s = SelectionTsv(&n, &capped);
  if (!n) return;
  SetClipboardText(hwnd, s);
  if (capped) g_wb->Notify(L"选区超过 " + FormatCount(kCopyRows) + L" 行，只复制了前 " + FormatCount(kCopyRows) + L" 行。", 1);
}

void CsvView::Jump() {
  if (!t_ || !t_->Ready() || !t_->ViewRows()) return;
  int64_t line = 0, col = 0, len = 0;
  uint64_t rec = t_->RecordOf(t_->RowAt(t_->caretRow));
  if (!t_->SourcePos(rec, t_->caretCol, line, col, len)) return g_wb->Notify(L"无法确定此单元格在源文本中的位置。", 1);
  DocPtr src = doc_->source.lock();
  EditorGroup* self = GroupOf(this);
  if (!src) {
    if (!t_->srcPath.empty()) g_wb->OpenFile(t_->srcPath, (int)line, (int)col);
    return;
  }
  EditorGroup* target = nullptr;
  for (int i = 0; i < g_wb->GroupCount() && !target; i++)  // the source shown elsewhere: there
    if (g_wb->Group(i) != self && g_wb->Group(i)->Current() == src.get()) target = g_wb->Group(i);
  for (int i = 0; i < g_wb->GroupCount() && !target; i++)  // open in another group: there
    if (g_wb->Group(i) != self && g_wb->Group(i)->IndexOf(src.get()) >= 0) target = g_wb->Group(i);
  if (!target) target = self ? self : g_wb->ActiveGroup();
  target->ShowDoc(src, true);
  g_wb->SetActiveGroup(target);
  target->GotoLine((int)line, (int)col, (int)len, true);
}

void CsvView::PromptGoto() {
  if (!t_ || !t_->Ready()) return;
  if (!t_->DataRows()) return g_wb->Notify(L"表格没有数据行。");
  std::weak_ptr<Doc> wd = doc_;
  CsvView* self = this;
  wstring prompt = Format(L"转到行 (1 – %s)：数据行号，即左侧显示的行号", FormatCount(t_->DataRows()).c_str());
  g_wb->quick->OpenInput(prompt, std::to_wstring(t_->RowAt(t_->caretRow) + 1), [self, wd](const wstring& text) {
    auto d = wd.lock();
    if (!d || !GroupOf(self) || self->doc_ != d || !self->t_) return;
    wstring s;
    for (wchar_t ch : text)
      if (ch != L',' && ch != L' ') s += ch;
    uint64_t n = _wcstoui64(s.c_str(), nullptr, 10);
    if (!n) return g_wb->Notify(L"无效的行号: " + text, 1);
    n = std::min<uint64_t>(n, self->t_->DataRows());
    int64_t v = self->t_->ViewOf(n - 1);
    if (v < 0) return g_wb->Notify(Format(L"第 %s 行不在筛选结果中。", FormatCount(n).c_str()), 1);
    uint64_t vis = (uint64_t)self->VisibleRows();
    self->t_->top = (uint64_t)v > vis / 2 ? (uint64_t)v - vis / 2 : 0;
    self->MoveCaret(v, self->t_->caretCol, false);
    self->Focus();
  });
}

void CsvView::ColumnMenu() {
  if (!t_ || !t_->Ready()) return;
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | (t_->FilterCol() < 0 ? MF_CHECKED : 0), 1, L"所有列");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  uint32_t n = std::min<uint32_t>(t_->Cols(), 200);
  for (uint32_t c = 0; c < n; c++) {
    wstring name = t_->ColumnName(c);
    if (name.size() > 40) name = name.substr(0, 39) + L"…";
    AppendMenuW(m, MF_STRING | (t_->FilterCol() == (int)c ? MF_CHECKED : 0) | (c && c % 30 == 0 ? MF_MENUBARBREAK : 0),
                100 + c, name.c_str());
  }
  float x, w;
  PartRect(kFilterCol, x, w);
  POINT p{Px(x), Px(BarH() - 4)};
  ClientToScreen(hwnd, &p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (!cmd || !t_) return;
  t_->SetFilter(filter_->Text(), cmd == 1 ? -1 : cmd - 100);
  Changed();
}

void CsvView::ShowMenu() {
  if (!t_ || !t_->Ready()) return;
  DocPtr src = doc_->source.lock();
  bool any = t_->ViewRows() > 0;
  UINT g = any ? 0 : MF_GRAYED;
  uint32_t col = t_->caretCol;
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | g, 1, L"复制\tCtrl+C");
  AppendMenuW(m, MF_STRING | g, 2, L"全选\tCtrl+A");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | g, 3, L"在源文本中定位\tEnter");
  AppendMenuW(m, MF_STRING | g, 4, L"转到行...\tCtrl+G");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  wstring name = t_->ColumnName(col);
  if (name.size() > 24) name = name.substr(0, 23) + L"…";
  AppendMenuW(m, MF_STRING, 5, (L"按“" + name + L"”升序排序").c_str());
  AppendMenuW(m, MF_STRING, 6, (L"按“" + name + L"”降序排序").c_str());
  AppendMenuW(m, MF_STRING | (t_->SortDir() ? 0 : MF_GRAYED), 7, L"取消排序 (按文件顺序)");
  AppendMenuW(m, MF_STRING, 8, (L"只在“" + name + L"”中筛选...").c_str());
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 9, L"适应列宽");
  AppendMenuW(m, MF_STRING, 10, L"重置所有列宽");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  UINT s = src ? 0 : MF_GRAYED;
  AppendMenuW(m, MF_STRING | s | (t_->Header() ? MF_CHECKED : 0), 11, L"首行为标题");
  AppendMenuW(m, MF_STRING | s, 12, L"设置分隔符...");
  AppendMenuW(m, MF_STRING, 13, L"显示源文本\tCtrl+Shift+V");
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (!t_) return;
  switch (cmd) {
    case 1: Copy(); break;
    case 2: SelectAll(); break;
    case 3: Jump(); break;
    case 4: PromptGoto(); break;
    case 5: t_->SetSort(col, 1); break;
    case 6: t_->SetSort(col, -1); break;
    case 7: t_->SetSort(-1, 0); break;
    case 8:
      t_->SetFilter(filter_->Text(), col);
      FocusFilter();
      break;
    case 9: FitColumn(col); break;
    case 10:
      t_->widths.clear();
      t_->widthsFor = UINT64_MAX;
      EnsureWidths();
      ClampScroll();
      break;
    case 11:
      if (src) csv::SetHeader(src.get(), !csv::OptsOf(src.get()).header);
      break;
    case 12:
      if (src) PickDelimiter(src.get());
      break;
    case 13:
      if (EditorGroup* gr = GroupOf(this)) ShowSource(gr, doc_.get());
      break;
  }
  Changed();
}

void CsvView::StatusItems(std::vector<StatusItem>& out) {
  if (!t_) return;
  if (!t_->Ready()) {
    StatusItem b;
    b.text = t_->Busy().empty() ? (t_->Error().empty() ? L"正在读取…" : L"无法读取") : t_->Busy();
    out.push_back(b);
    return;
  }
  StatusItem pos;
  uint64_t rows = t_->ViewRows();
  pos.text = rows ? L"行 " + FormatCount(t_->RowAt(t_->caretRow) + 1) + L" / " + FormatCount(t_->DataRows())
                  : L"行 - / " + FormatCount(t_->DataRows());
  pos.text += Format(L" · 列 %u / %u", t_->caretCol + 1, t_->Cols());
  if (!t_->Filter().empty()) pos.text += L" · 已筛选 " + FormatCount(rows) + L" 行";
  pos.tip = L"转到行 (Ctrl+G)";
  pos.onClick = [this] { PromptGoto(); };
  out.push_back(pos);
  uint64_t r0 = std::min(t_->anchorRow, t_->caretRow), r1 = std::max(t_->anchorRow, t_->caretRow);
  uint32_t s0 = std::min(t_->anchorCol, t_->caretCol), s1 = std::max(t_->anchorCol, t_->caretCol);
  if (rows && (r0 != r1 || s0 != s1)) {
    StatusItem sel;
    sel.text = L"已选择 " + FormatCount(r1 - r0 + 1) + L" × " + FormatCount(s1 - s0 + 1);
    sel.tip = L"选中的行 × 列 (Ctrl+C 复制为制表符分隔的文本)";
    out.push_back(sel);
  }
  if (wstring busy = t_->Busy(); !busy.empty()) {
    StatusItem b;
    b.text = busy;
    out.push_back(b);
  }
  StatusItem dl;
  dl.text = csv::DelimShort(t_->Delim());
  dl.tip = L"CSV 分隔符: " + csv::DelimName(t_->Delim()) + L"\n点击更改";
  std::weak_ptr<Doc> wd = doc_;
  dl.onClick = [wd] {
    if (auto d = wd.lock())
      if (auto s = d->source.lock()) PickDelimiter(s.get());
  };
  out.push_back(dl);
  StatusItem enc;
  enc.text = t_->EncodingName();
  enc.tip = L"源文件的编码";
  if (!enc.text.empty()) out.push_back(enc);
}

// ---------------------------------------------------------------- test hook
wstring CsvView::Remote(const wstring& op, const wstring& arg) {
  if (!t_) return L"error: no table";
  auto nums = [&](int n) {
    std::vector<int64_t> v;
    for (auto& p : Split(arg, L' '))
      if (!p.empty()) v.push_back(_wtoi64(p.c_str()));
    v.resize(std::max<size_t>(v.size(), (size_t)n), 0);
    return v;
  };
  if (op == L"state") {
    wstring w;
    for (size_t i = 0; i < t_->widths.size() && i < 12; i++) w += (i ? L"," : L"") + Format(L"%.0f", ColW((uint32_t)i));
    return Format(L"ready=%d busy=%s error=%s records=%llu rows=%llu shown=%llu cols=%u delim=%s header=%d bad=%zu "
                  L"parseMs=%llu orderMs=%llu gen=%llu sort=%d dir=%d numeric=%d filter=%s filtercol=%d ",
                  (int)t_->Ready(), t_->Busy().c_str(), t_->Error().c_str(), (unsigned long long)t_->Records(),
                  (unsigned long long)t_->DataRows(), (unsigned long long)t_->ViewRows(), t_->Cols(),
                  t_->Delim() == '\t' ? L"tab" : Widen(string(1, t_->Delim())).c_str(), (int)t_->Header(), t_->BadCount(),
                  (unsigned long long)t_->parseMs, (unsigned long long)t_->orderMs, (unsigned long long)t_->Generation(),
                  t_->SortCol(), t_->SortDir(), (int)t_->SortNumeric(), t_->Filter().c_str(), t_->FilterCol()) +
           Format(L"caret=%llu,%u anchor=%llu,%u top=%llu xoff=%.0f vis=%d gutter=%.0f rowH=%.0f totalW=%.0f viewW=%.0f "
                  L"hbar=%d focus=%d filterFocus=%d enc=%s widths=%s",
                  (unsigned long long)t_->caretRow, t_->caretCol, (unsigned long long)t_->anchorRow, t_->anchorCol,
                  (unsigned long long)t_->top, t_->xoff * scale_, VisibleRows(), GutterW(), rowH_, TotalW(), ViewW(),
                  (int)HBarShown(), (int)HasFocus(), (int)(filter_ && GetFocus() == filter_->hwnd),
                  t_->EncodingName().c_str(), w.c_str());
  }
  if (op == L"status") {
    std::vector<StatusItem> items;
    StatusItems(items);
    wstring s;
    for (auto& i : items) s += (s.empty() ? L"" : L" | ") + i.text;
    return s;
  }
  if (op == L"info") return InfoText();
  if (op == L"scroll") {
    Wheel(-(float)_wtoi(arg.c_str()) / 3, false, 0);
    return L"ok";
  }
  if (op == L"top") {
    t_->top = (uint64_t)_wtoi64(arg.c_str());
    ClampScroll();
    Invalidate();
    return L"ok";
  }
  if (op == L"hscroll") {
    t_->xoff = std::clamp((float)_wtof(arg.c_str()), 0.f, MaxXOff()) / scale_;
    Invalidate();
    return L"ok";
  }
  if (op == L"select") {
    auto v = nums(4);
    bool two = Split(arg, L' ').size() >= 4;
    MoveCaret(v[0], v[1], false);
    if (two) MoveCaret(v[2], v[3], true);
    return L"ok";
  }
  if (op == L"cell") {
    auto v = nums(2);
    if (v[0] < 0 || (uint64_t)v[0] >= t_->ViewRows()) return L"error: no such row";
    auto& cells = t_->Cells(t_->RecordOf(t_->RowAt((uint64_t)v[0])));
    return (size_t)v[1] < cells.size() ? cells[(size_t)v[1]] : L"";
  }
  if (op == L"row") {
    int64_t r = _wtoi64(arg.c_str());
    if (r < 0 || (uint64_t)r >= t_->ViewRows()) return L"error: no such row";
    uint64_t row = t_->RowAt((uint64_t)r);
    auto& cells = t_->Cells(t_->RecordOf(row));
    wstring s = FormatCount(row + 1) + L":";
    for (auto& c : cells) s += L" [" + c + L"]";
    return s;
  }
  if (op == L"head") {
    wstring s;
    for (uint32_t c = 0; c < t_->Cols(); c++) s += (c ? L" | " : L"") + t_->ColumnName(c);
    return s;
  }
  if (op == L"copy") return SelectionTsv();  // (what Ctrl+C copies; the clipboard is left alone)
  if (op == L"sort") {
    size_t sp = arg.find(L' ');
    int col = _wtoi(arg.c_str());
    wstring d = sp == wstring::npos ? L"asc" : arg.substr(sp + 1);
    t_->SetSort(col, d == L"desc" ? -1 : d == L"none" ? 0 : 1);
    Changed();
    return L"ok";
  }
  if (op == L"clicksort") {  // a click on the column's header
    int col = _wtoi(arg.c_str());
    if (col < 0 || (uint32_t)col >= t_->Cols()) return L"error: no such column";
    EnsureVisible(t_->top, (uint32_t)col);
    float x = GutterW() + ColX((uint32_t)col) - t_->xoff * scale_ + ColW((uint32_t)col) / 2;
    MouseDown(x, BarH() + HeadH() / 2, 0, 0, false);
    MouseUp(x, BarH() + HeadH() / 2, 0, 0);
    return L"ok";
  }
  if (op == L"filter") {
    filter_->SetText(arg == L"-" ? L"" : arg);
    ApplyFilterText();
    return L"ok";
  }
  if (op == L"filtercol") {
    t_->SetFilter(filter_->Text(), _wtoi(arg.c_str()));
    Changed();
    return L"ok";
  }
  if (op == L"focusfilter") return FocusFilter(), L"ok";
  if (op == L"key") {
    unsigned mods = 0;
    wstring k = Lower(arg);
    for (;;) {
      if (k.rfind(L"shift+", 0) == 0) mods |= MOD_SHIFT_, k = k.substr(6);
      else if (k.rfind(L"ctrl+", 0) == 0) mods |= MOD_CTRL_, k = k.substr(5);
      else break;
    }
    static const struct {
      const wchar_t* name;
      UINT vk;
    } keys[] = {{L"left", VK_LEFT},     {L"right", VK_RIGHT},   {L"up", VK_UP},          {L"down", VK_DOWN},
                {L"pageup", VK_PRIOR},  {L"pagedown", VK_NEXT}, {L"home", VK_HOME},      {L"end", VK_END},
                {L"escape", VK_ESCAPE}, {L"enter", VK_RETURN},  {L"tab", VK_TAB},        {L"a", 'A'},
                {L"f", 'F'},            {L"g", 'G'}};
    for (auto& e : keys)
      if (k == e.name) return KeyDown(e.vk, mods) ? L"ok" : L"ok (not handled)";
    return L"error: unknown key";
  }
  if (op == L"click" || op == L"dblclick" || op == L"rclickless") {
    float x = 0, y = 0;
    swscanf_s(arg.c_str(), L"%f %f", &x, &y);
    unsigned mods = arg.find(L"shift") != wstring::npos ? MOD_SHIFT_ : 0;
    MouseDown(x, y, 0, mods, op == L"dblclick");
    MouseUp(x, y, 0, mods);
    return L"ok";
  }
  if (op == L"drag") {  // drag x1 y1 x2 y2 (a column edge, a selection)
    float a = 0, b = 0, cx = 0, cy = 0;
    swscanf_s(arg.c_str(), L"%f %f %f %f", &a, &b, &cx, &cy);
    MouseDown(a, b, 0, 0, false);
    MouseMove(cx, cy, 0);
    MouseUp(cx, cy, 0, 0);
    return L"ok";
  }
  if (op == L"hover") {
    float x = 0, y = 0;
    swscanf_s(arg.c_str(), L"%f %f", &x, &y);
    tipRow_ = -2;
    MouseMove(x, y, 0);
    return L"ok";
  }
  if (op == L"tip") return tip_;
  if (op == L"widths") {
    wstring s;
    for (uint32_t c = 0; c < t_->Cols() && c < 200; c++) s += (c ? L"," : L"") + Format(L"%.0f", ColW(c));
    return s;
  }
  if (op == L"fit") return FitColumn((uint32_t)_wtoi(arg.c_str())), L"ok";
  if (op == L"resize") {
    auto v = nums(2);
    if (v[0] < 0 || (uint64_t)v[0] >= t_->widths.size()) return L"error: no such column";
    t_->widths[(size_t)v[0]] = (float)v[1] / scale_;
    ClampScroll();
    Invalidate();
    return L"ok";
  }
  if (op == L"jump") return Jump(), L"ok";
  if (op == L"srcpos") {  // srcpos <row> <col>: line col len in the source
    auto v = nums(2);
    int64_t line, col, len;
    if (v[0] < 0 || (uint64_t)v[0] >= t_->ViewRows()) return L"error: no such row";
    if (!t_->SourcePos(t_->RecordOf(t_->RowAt((uint64_t)v[0])), (uint32_t)v[1], line, col, len)) return L"error: unknown";
    return Format(L"%lld %lld %lld", line, col, len);
  }
  if (op == L"goto") {  // goto <data row>: as 转到行 does
    uint64_t n = (uint64_t)_wtoi64(arg.c_str());
    if (!n || n > t_->DataRows()) return L"error: no such row";
    int64_t v = t_->ViewOf(n - 1);
    if (v < 0) return L"error: filtered out";
    uint64_t vis = (uint64_t)VisibleRows();
    t_->top = (uint64_t)v > vis / 2 ? (uint64_t)v - vis / 2 : 0;
    MoveCaret(v, t_->caretCol, false);
    return L"ok";
  }
  if (op == L"prompt") {  // prompt [text]: opens 转到行 and types text into it (then: key enter)
    PromptGoto();
    if (!arg.empty())
      if (HWND f = GetFocus()) SetWindowTextW(f, arg.c_str());
    return L"ok";
  }
  if (op == L"refresh") return t_->Refresh(true), L"ok";
  return L"error: unknown csv op " + op;
}
