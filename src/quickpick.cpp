#include "quickpick.h"

#include "commands.h"
#include "editor.h"
#include "files.h"
#include "lang/core/index.h"
#include "workbench.h"

#include <emmintrin.h>

static const float kRowH = 24;

// ---- file query (names in the workspace index) ----
static constexpr size_t kFileRows = 200;       // best matches shown
static constexpr size_t kInlineFiles = 10000;  // up to this many paths are matched at once on the UI thread (< 1 ms)

struct QuickPick::FileQuery {
  std::shared_ptr<const fileindex::List> list;
  wstring text;
  int gotoLine = 0;
  std::shared_ptr<const FileQuery> base;  // a finished query on the same list whose text this one extends
  std::atomic<bool> cancel{false};
  // results
  std::vector<uint32_t> hits;  // every match, in list order: all a longer text can match
  std::vector<uint32_t> top;   // the best ones, best first
  // workspace symbols instead of files (list is null then)
  std::shared_ptr<const lang::index::Snapshot> symbols;
  std::vector<lang::index::DeclHit> decls;
  double ms = 0, showMs = 0;  // matching, and listing the result on the UI thread (for the test hooks)

  static double Ms() {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return t.QuadPart * 1000.0 / f.QuadPart;
  }

  ~FileQuery() { fileindex::Release(std::move(list)); }

  bool Extends(const FileQuery& q) const { return q.list == list && text.compare(0, q.text.size(), q.text) == 0; }

  // Any thread; false when cancelled.
  bool Run() {
    const double t0 = Ms();
    if (symbols) {  // (short queries stay focused on types and functions)
      decls = symbols->Fuzzy(text, 300, text.size() >= 3, &cancel);
      ms = Ms() - t0;
      return !cancel;
    }
    struct Hit {
      int score;
      uint32_t len, idx;
    };
    std::vector<Hit> found;
    const FuzzyPattern pat(text);
    const auto& L = *list;
    const size_t n = base ? base->hits.size() : L.size();
    auto at = [&](size_t k) { return base ? base->hits[k] : (uint32_t)k; };
    for (size_t k = 0; k < n; k++) {
      if (k % 2048 == 0 && cancel) return false;
      if (k + 8 < n) {  // (the characters of the paths are the memory this waits for)
        const char* next = (const char*)L[at(k + 8)].data();
        _mm_prefetch(next, _MM_HINT_T0);
        _mm_prefetch(next + 64, _MM_HINT_T0);
      }
      uint32_t i = at(k);
      int s = pat.Score(L[i]);
      if (s >= 0) found.push_back({s, (uint32_t)L[i].size(), i});
    }
    base.reset();
    hits.reserve(found.size());
    for (auto& h : found) hits.push_back(h.idx);
    size_t keep = std::min(found.size(), kFileRows);
    std::partial_sort(found.begin(), found.begin() + keep, found.end(), [](const Hit& a, const Hit& b) {
      if (a.score != b.score) return a.score > b.score;
      return a.len < b.len;
    });
    for (size_t k = 0; k < keep; k++) top.push_back(found[k].idx);
    ms = Ms() - t0;
    return !cancel;
  }
};
// ---- end of file query ----

QuickPick::QuickPick() = default;
QuickPick::~QuickPick() = default;

bool QuickPick::CreatePick(HWND parent) {
  if (!Create(parent, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS)) return false;
  input_ = std::make_unique<TextInput>();
  input_->Create(hwnd, false, L"");
  input_->onChange = [this] { Filter(); };
  input_->onKey = [this](UINT vk, unsigned mods) -> bool {
    switch (vk) {
      case VK_ESCAPE: Close(); return true;
      case VK_RETURN: case VK_DOWN: case VK_UP: case VK_NEXT: case VK_PRIOR: ListKey(vk); return true;
      case VK_TAB: return true;
    }
    if ((mods & MOD_CTRL_) && (vk == 'P' || vk == 'E') && !custom_) {  // repeated Ctrl+P cycles down
      ListKey(VK_DOWN);
      return true;
    }
    return false;
  };
  input_->onFocus = [this](bool f) {
    if (!f)
      RunOnUI([this] {
        HWND fh = GetFocus();
        if (open_ && fh != hwnd && fh != input_->hwnd) Close(false);
      });
  };
  return true;
}

// Enter and the keys that move the selection. While the list still belongs to an earlier text they wait for the
// results of the text as typed, and act on those.
void QuickPick::ListKey(UINT vk) {
  if (pending_) {
    pendingKeys_.push_back(vk);
    return;
  }
  int n = (int)items_.size();
  switch (vk) {
    case VK_RETURN: Accept(sel_); return;
    case VK_DOWN: if (n) sel_ = (sel_ + 1) % n; break;
    case VK_UP: if (n) sel_ = (sel_ + n - 1) % n; break;
    case VK_NEXT: sel_ = std::max(0, std::min(n - 1, sel_ + VisibleRows())); break;
    case VK_PRIOR: sel_ = std::max(0, sel_ - VisibleRows()); break;
  }
  EnsureVisible();
  Invalidate();
}

void QuickPick::Reposition() {
  if (!open_) return;
  RECT rc;
  GetClientRect(GetParent(hwnd), &rc);
  float pw = (rc.right) * 96.f / dpi;
  float w = std::min(620.f, pw - 40);
  int rows = std::min<int>((int)items_.size(), 14);
  float h = ListTop() + rows * kRowH + (rows ? 6 : 0) + (items_.empty() ? 0 : 0);
  if (items_.empty()) h = ListTop() + 2;
  float x = (pw - w) / 2;
  SetWindowPos(hwnd, HWND_TOP, Px(x), Px(6), Px(w), Px(h), SWP_SHOWWINDOW | SWP_NOACTIVATE);
  input_->Move(Px(8), Px(7), Px(w - 16), Px(26));
}

void QuickPick::AddRecentFile(const wstring& path) {
  std::erase_if(recentFiles_, [&](auto& p) { return IEq(p, path); });
  recentFiles_.insert(recentFiles_.begin(), path);
  if (recentFiles_.size() > 30) recentFiles_.pop_back();
}

void QuickPick::AddRecentCommand(const wstring& id) {
  std::erase(recentCmds_, id);
  recentCmds_.insert(recentCmds_.begin(), id);
  if (recentCmds_.size() > 10) recentCmds_.pop_back();
}

void QuickPick::OpenInput(const wstring& prompt, const wstring& initial, std::function<void(const wstring&)> onAccept) {
  custom_ = true;
  inputMode_ = true;
  prompt_ = prompt;
  onInput_ = std::move(onAccept);
  source_.clear();
  open_ = true;
  input_->ApplyFont(dpi);
  SendMessageW(input_->hwnd, EM_SETCUEBANNER, TRUE, (LPARAM)prompt.c_str());
  input_->SetText(initial);
  Filter();
  Reposition();
  input_->Focus();
  SendMessageW(input_->hwnd, EM_SETSEL, 0, -1);
}

void QuickPick::Open(const wstring& text) {
  custom_ = false;
  inputMode_ = false;
  source_.clear();
  open_ = true;
  input_->ApplyFont(dpi);
  SendMessageW(input_->hwnd, EM_SETCUEBANNER, TRUE,
               (LPARAM)L"按名称搜索文件 (追加 : 转到行, > 执行命令, @ 文档符号, # 工作区符号)");
  input_->SetText(text);
  Filter();
  Reposition();
  input_->Focus();
}

void QuickPick::OpenList(const wstring& placeholder, std::vector<PickItem> items, int selected) {
  custom_ = true;
  inputMode_ = false;
  source_ = std::move(items);
  open_ = true;
  input_->ApplyFont(dpi);
  SendMessageW(input_->hwnd, EM_SETCUEBANNER, TRUE, (LPARAM)placeholder.c_str());
  input_->SetText(L"");
  Filter();
  sel_ = std::clamp(selected, 0, std::max(0, (int)items_.size() - 1));
  EnsureVisible();
  Reposition();
  input_->Focus();
}

void QuickPick::Close(bool refocus) {
  if (!open_) return;
  open_ = false;
  CancelQuery();
  done_.reset();
  ShowWindow(hwnd, SW_HIDE);
  source_.clear();
  items_.clear();
  if (refocus) g_wb->FocusActiveEditor();
}

int QuickPick::VisibleRows() const { return std::max(1, (int)((H() - ListTop() - 4) / kRowH)); }

void QuickPick::EnsureVisible() {
  int vr = VisibleRows();
  if (sel_ < top_) top_ = sel_;
  if (sel_ >= top_ + vr) top_ = sel_ - vr + 1;
  top_ = std::max(0, std::min(top_, (int)items_.size() - vr));
}

static wchar_t IconForFile(const wstring& name) {
  wstring e = PathExt(name);
  if (e == L"md" || e == L"markdown") return ic::Markdown;
  if (e == L"json" || e == L"jsonc") return ic::Json;
  if (e == L"png" || e == L"jpg" || e == L"jpeg" || e == L"gif" || e == L"bmp" || e == L"ico" || e == L"svg" || e == L"webp")
    return ic::FileMedia;
  if (e == L"zip" || e == L"7z" || e == L"gz" || e == L"tar" || e == L"rar") return ic::FileZip;
  if (e == L"pdf") return ic::FilePdf;
  if (e == L"txt" || e == L"log" || e.empty()) return ic::File;
  return ic::FileCode;
}

void QuickPick::CancelQuery() {
  if (pending_) pending_->cancel = true;
  pending_.reset();
  pendingKeys_.clear();
}

void QuickPick::FilterFiles(const wstring& text, int gotoLine) {
  auto list = fileindex::Get();
  if (pending_ && pending_->text == text && pending_->list == list && pendingKeys_.empty()) {
    pending_->gotoLine = gotoLine;  // (already on its way)
    return;
  }
  CancelQuery();
  auto q = std::make_shared<FileQuery>();
  q->list = std::move(list);
  q->text = text;
  q->gotoLine = gotoLine;
  if (done_ && q->Extends(*done_)) q->base = done_;
  if ((q->base ? q->base->hits.size() : q->list->size()) <= kInlineFiles) {
    q->Run();
    ShowFiles(q);
    return;
  }
  StartQuery(q);
}

void QuickPick::StartQuery(std::shared_ptr<FileQuery> q) {
  // What is listed stays until the results are here (tens of milliseconds, with hundreds of thousands of files).
  pending_ = q;
  StartJob([this, q]() mutable {
    if (!q->Run()) return;
    RunOnUI([this, q] {
      if (pending_ != q) return;  // (typed on, or closed)
      pending_.reset();
      std::vector<UINT> keys;
      keys.swap(pendingKeys_);
      ShowFiles(q);
      for (UINT vk : keys) {
        if (!open_) break;
        ListKey(vk);
      }
    });
  }, [this, q] {
    if (pending_ != q) return;
    CancelQuery();
    TellNoMemory(L"没有得到匹配项");
  });
}

PickItem QuickPick::FileItem(const wstring& rel, const wstring& full, int gotoLine) const {
  PickItem it;
  it.label = PathName(rel);
  it.desc = PathParent(rel);
  it.icon = IconForFile(it.label);
  it.accept = [full, gotoLine] { g_wb->OpenFile(full, gotoLine > 0 ? gotoLine : -1); };
  return it;
}

void QuickPick::FilterSymbols(const wstring& text) {
  CancelQuery();
  auto q = std::make_shared<FileQuery>();
  q->text = text;
  q->symbols = lang::index::Current();
  if (q->symbols->DeclCount() > 20000) return StartQuery(q);
  q->Run();
  ShowFiles(q);
}

void QuickPick::ShowSymbols(const FileQuery& q) {
  const wstring& root = g_wb->root;
  items_.clear();
  sel_ = top_ = 0;
  for (auto& h : q.decls) {
    sym::Location loc{q.symbols->PathOf(h.file), {}};
    loc.s.name = h.name;
    loc.s.container = h.container;
    loc.s.kind = lang::index::SymKind(h.kind, h.flags);
    loc.s.decl = h.flags & lang::F_NoBody;
    loc.s.line = (int)h.at.line;
    loc.s.col16 = (int)h.at.col16;
    loc.s.pos = (int)h.pos;
    PickItem it;
    it.label = Widen(h.name);
    if (h.kind == lang::DeclKind::Destructor && !h.name.starts_with('~')) it.label = L"~" + it.label;  // (C#: named by its type)
    FuzzyScore(q.text, it.label, &it.hl);
    wstring rel = root.empty() ? loc.path : PathRel(loc.path, root);
    it.desc = (h.container.empty() ? L"" : Widen(h.container) + L"  ") + rel + Format(L":%d", loc.s.line + 1);
    it.detail = sym::KindName(loc.s.kind);
    it.icon = sym::KindIcon(loc.s.kind);
    it.accept = [loc] { g_wb->GoToLocation(loc, nullptr); };
    items_.push_back(std::move(it));
  }
  if (items_.empty()) {
    PickItem it;
    it.label = sym::Building() ? L"正在建立符号索引..." : L"没有匹配的符号";
    items_.push_back(std::move(it));
  }
  done_.reset();
  Reposition();
  Invalidate();
}

void QuickPick::ShowFiles(std::shared_ptr<FileQuery> q) {
  if (q->symbols) return ShowSymbols(*q);
  const double t0 = FileQuery::Ms();
  const wstring& root = g_wb->root;
  const wstring& fq = q->text;
  items_.clear();
  sel_ = top_ = 0;
  const FuzzyPattern pat(fq);
  std::vector<int> pos;
  for (uint32_t idx : q->top) {
    const wstring& rel = (*q->list)[idx];
    PickItem it = FileItem(rel, PathJoin(root, rel), q->gotoLine);
    // highlight positions inside the name part
    pat.Score(rel, &pos);
    size_t nameStart = rel.size() - it.label.size();
    for (int p : pos)
      if ((size_t)p >= nameStart) it.hl.push_back(p - (int)nameStart);
    items_.push_back(std::move(it));
  }
  // Absolute path typed?
  if (items_.empty() && (fq.size() > 2 && (fq[1] == L':' || fq[0] == L'\\'))) {
    wstring full = FullPath(fq);
    if (IsFile(full)) items_.push_back(FileItem(full, full, q->gotoLine));
  }
  if (items_.empty()) {
    PickItem it;
    it.label = fileindex::Building() ? L"正在索引文件..." : L"没有匹配的结果";
    items_.push_back(std::move(it));
  }
  done_ = std::move(q);
  Reposition();
  Invalidate();
  done_->showMs = FileQuery::Ms() - t0;
}

// A list that says there is nothing (yet) is made again. One with entries stays as it is: the user is choosing.
void QuickPick::IndexChanged() {
  if (open_ && !inputMode_ && !custom_ && !pending_ && items_.size() == 1 && !items_[0].accept) Filter();
}

void QuickPick::Filter() {
  wstring q = input_->Text();
  int gotoLine = 0;
  if (!inputMode_ && !custom_ && !q.empty() && !wcschr(L">@#:", q[0])) {
    // File mode, optional ":line" suffix
    wstring fq = q;
    size_t colon = fq.rfind(L':');
    if (colon != wstring::npos && colon > 0 && colon + 1 < fq.size() && iswdigit(fq[colon + 1])) {
      gotoLine = _wtoi(fq.c_str() + colon + 1);
      fq = fq.substr(0, colon);
    }
    fq = Trim(fq);
    if (!fq.empty()) return FilterFiles(fq, gotoLine);
  }
  if (!inputMode_ && !custom_ && !q.empty() && q[0] == L'#')
    if (wstring sq = Trim(q.substr(1)); !sq.empty()) return FilterSymbols(sq);
  CancelQuery();
  items_.clear();
  sel_ = top_ = 0;
  if (inputMode_) {
    PickItem it;
    it.label = prompt_;
    it.desc = L"Enter 确认  ·  Esc 取消";
    it.icon = ic::Edit;
    auto fn = onInput_;
    wstring text = q;
    it.accept = [fn, text] {
      if (fn) fn(text);
    };
    items_.push_back(std::move(it));
  } else if (custom_) {
    for (auto& it : source_) {
      if (q.empty()) {
        items_.push_back(it);
        items_.back().hl.clear();
        continue;
      }
      std::vector<int> pos;
      int s = FuzzyScore(q, it.label, &pos);
      if (s < 0) continue;
      PickItem c = it;
      c.hl = std::move(pos);
      c.score = s;
      c.separatorAbove = false;
      items_.push_back(std::move(c));
    }
    if (!q.empty())
      std::stable_sort(items_.begin(), items_.end(), [](auto& a, auto& b) { return a.score > b.score; });
  } else if (!q.empty() && q[0] == L'>') {
    wstring cq = Trim(q.substr(1));
    std::vector<PickItem> recent;
    for (auto& c : cmds::All()) {
      if (!c->palette || (c->when && !c->when())) continue;
      PickItem it;
      it.label = c->title;
      it.desc = c->keys;
      wstring id = c->id;
      it.accept = [this, id] {
        AddRecentCommand(id);
        cmds::Run(id);
      };
      if (!cq.empty()) {
        it.score = FuzzyScore(cq, it.label, &it.hl);
        if (it.score < 0) {
          std::vector<int> dummy;
          if (FuzzyScore(cq, c->id, &dummy) < 0) continue;
          it.score = 1;
        }
      }
      auto rit = std::find(recentCmds_.begin(), recentCmds_.end(), id);
      if (cq.empty() && rit != recentCmds_.end()) {
        it.score = 1000 - (int)(rit - recentCmds_.begin());
        it.detail = L"最近使用";
      }
      items_.push_back(std::move(it));
    }
    std::stable_sort(items_.begin(), items_.end(), [&](auto& a, auto& b) {
      if (a.score != b.score) return a.score > b.score;
      return cq.empty() && a.label < b.label;
    });
  } else if (!q.empty() && q[0] == L'@') {
    // symbols of the current document
    wstring sq = Trim(q.substr(1));
    EditorGroup* g = g_wb->ActiveGroup();
    const sym::DocSymbols* ds = g ? g->Symbols() : nullptr;
    DocPtr cur = g ? g->CurrentPtr() : nullptr;
    if (ds) {
      for (auto& s : ds->syms) {
        if (s.local) continue;
        PickItem it;
        it.label = Widen(s.name);
        it.desc = Widen(s.container);
        it.detail = sym::KindName(s.kind);
        it.icon = sym::KindIcon(s.kind);
        if (!sq.empty()) {
          it.score = FuzzyScore(sq, it.label, &it.hl);
          if (it.score < 0) continue;
        }
        sym::Location loc{L"", s};
        it.accept = [loc, cur] { g_wb->GoToLocation(loc, cur); };
        items_.push_back(std::move(it));
      }
      if (!sq.empty())
        std::stable_sort(items_.begin(), items_.end(), [](auto& a, auto& b) { return a.score > b.score; });
    }
    if (items_.empty()) {
      PickItem it;
      it.label = ds ? L"没有匹配的符号" : L"当前编辑器不支持符号 (或文件过大)";
      items_.push_back(std::move(it));
    }
  } else if (!q.empty() && q[0] == L'#') {
    // workspace symbols, no name typed yet
    const wstring& root = g_wb->root;
    PickItem it;
    it.label = root.empty() ? L"打开文件夹后可搜索工作区符号" : sym::Building() ? L"正在建立符号索引..." : Format(L"键入以搜索 %s 个符号", FormatCount((uint64_t)sym::SymbolCount()).c_str());
    items_.push_back(std::move(it));
  } else if (!q.empty() && q[0] == L':') {
    EditorGroup* g = g_wb->ActiveGroup();
    int line = 0, col = 0;
    swscanf_s(q.c_str() + 1, L"%d:%d", &line, &col);
    PickItem it;
    int total = g ? g->LineCount() : 0;
    const bool pages = g && g->PdfActive();
    if (line > 0) {
      it.label = pages ? Format(L"转到第 %d 页", total > 0 ? std::min(line, total) : line) : col > 0 ? Format(L"转到第 %d 行, 第 %d 个字符", line, col) : Format(L"转到第 %d 行", line);
      it.accept = [line, col] {
        if (auto* g = g_wb->ActiveGroup()) g->GotoLine(line, col > 0 ? col : -1);
      };
    } else if (pages) {
      it.label = Format(L"当前页: %d, 共 %s 页。请键入要转到的页码。", g->CurrentLine(), FormatCount(total).c_str());
    } else {
      it.label = Format(L"当前行: %d, 共 %s 行。请键入要转到的行号。", g ? g->CurrentLine() : 0, FormatCount(total).c_str());
    }
    items_.push_back(std::move(it));
  } else {
    // No file name typed: the files opened last
    const wstring& root = g_wb->root;
    for (auto& p : recentFiles_) {
      PickItem it = FileItem(root.empty() ? p : PathRel(p, root), p, gotoLine);
      it.detail = L"最近打开";
      items_.push_back(std::move(it));
    }
  }
  Reposition();
  Invalidate();
}

void QuickPick::Accept(int i) {
  if (i < 0 || i >= (int)items_.size() || !items_[i].accept) {
    if (items_.empty()) Close();
    return;
  }
  auto fn = items_[i].accept;
  Close(true);
  fn();
}

void QuickPick::Paint(Canvas& c) {
  c.Fill(0, 0, W(), H(), g_theme.menuBg);
  c.Stroke(0.5f, 0.5f, W() - 1, H() - 1, g_theme.border);
  // input border
  c.Stroke(7.5f, 6.5f, W() - 15, 27, g_theme.focusBorder);
  c.Fill(8, 7, W() - 16, 26, g_theme.inputBg);
  int vr = VisibleRows();
  auto* f = gfx::Fmt(gfx::Role::UI);
  auto* fs = gfx::Fmt(gfx::Role::UISmall);
  for (int r = 0; r < vr && top_ + r < (int)items_.size(); r++) {
    int i = top_ + r;
    auto& it = items_[i];
    float y = ListTop() + r * kRowH;
    // a group boundary (only in the unfiltered list: filtering clears the flag)
    if (it.separatorAbove && i > 0) c.Fill(10, y - 0.5f, W() - 20, 1, g_theme.border);
    if (i == sel_) c.FillRound(4, y, W() - 8, kRowH, 3, g_theme.selected);
    else if (i == hover_) c.FillRound(4, y, W() - 8, kRowH, 3, g_theme.hover);
    float x = 12;
    if (it.icon) {
      c.Icon(it.icon, x + 8, y + kRowH / 2, g_theme.fgMuted, gfx::Role::IconSmall);
      x += 22;
    }
    float lw = gfx::TextWidth(it.label, f);
    float right = W() - 12;
    float detailW = 0;
    if (!it.detail.empty()) {
      detailW = gfx::TextWidth(it.detail, fs) + 8;
      c.Text(it.detail, right - detailW, y, detailW, kRowH, g_theme.fgMuted, fs, DWRITE_TEXT_ALIGNMENT_TRAILING);
      right -= detailW + 4;
    }
    bool rightDesc = custom_ ? false : (!input_->Text().empty() && input_->Text()[0] == L'>');
    if (rightDesc && !it.desc.empty()) {
      float dw = gfx::TextWidth(it.desc, fs) + 8;
      c.FillRound(right - dw, y + 4, dw, kRowH - 8, 3, g_theme.hover);
      c.Text(it.desc, right - dw, y, dw, kRowH, g_theme.fg, fs, DWRITE_TEXT_ALIGNMENT_CENTER);
      right -= dw + 6;
    }
    float labelW = std::min(lw + (it.hl.empty() ? 2.f : 2.f + it.hl.size() * 1.5f), right - x);  // bold highlights are wider
    c.TextHighlighted(it.label, it.hl, x, y, labelW, kRowH, g_theme.fg, g_theme.matchFg, f);
    if (!rightDesc && !it.desc.empty() && right - (x + labelW + 8) > 20)
      c.Text(it.desc, x + labelW + 8, y, right - (x + labelW + 8), kRowH, g_theme.fgMuted, fs);
  }
  // scrollbar hint
  if ((int)items_.size() > vr) {
    float trackH = H() - ListTop() - 4;
    float th = std::max(20.f, trackH * vr / items_.size());
    float ty = ListTop() + (trackH - th) * top_ / std::max(1, (int)items_.size() - vr);
    c.Fill(W() - 8, ty, 6, th, g_theme.scrollThumb);
  }
}

void QuickPick::MouseMove(float x, float y, unsigned) {
  int h = y >= ListTop() ? top_ + (int)((y - ListTop()) / kRowH) : -1;
  if (h >= (int)items_.size()) h = -1;
  if (h != hover_) {
    hover_ = h;
    Invalidate();
  }
}

void QuickPick::MouseDown(float x, float y, int b, unsigned, bool) {
  if (b != 0) return;
  if (y >= ListTop()) {
    int i = top_ + (int)((y - ListTop()) / kRowH);
    if (i < (int)items_.size()) Accept(i);
  }
}

void QuickPick::Wheel(float n, bool, unsigned) {
  top_ = std::clamp(top_ - (int)std::round(n * 3), 0, std::max(0, (int)items_.size() - VisibleRows()));
  Invalidate();
}

wstring QuickPick::Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : arg.substr(sp + 1);
  if (op == L"state")
    return Format(L"open=%d pending=%d keys=%d items=%d sel=%d files=%d hits=%d ms=%.2f show=%.2f text=%s", (int)open_, (int)!!pending_,
                  (int)pendingKeys_.size(), (int)items_.size(), sel_, done_ ? (int)done_->list->size() : 0,
                  done_ ? (int)done_->hits.size() : 0, done_ ? done_->ms : 0.0, done_ ? done_->showMs : 0.0, open_ ? input_->Text().c_str() : L"");
  if (op == L"rows") {
    wstring out;
    int n = rest.empty() ? 20 : _wtoi(rest.c_str());
    for (int i = 0; i < (int)items_.size() && i < n; i++) {
      out += (i == sel_ ? L"> " : L"  ") + items_[i].label + L" | " + items_[i].desc + L" | ";
      for (int p : items_[i].hl) out += std::to_wstring(p) + L",";
      out += L"\n";
    }
    return out;
  }
  if (op == L"enter") {  // pick enter <text>: types the text and presses Enter before anything else can run
    if (!open_) return L"error: not open";
    input_->SetText(rest);
    bool waits = !!pending_;
    ListKey(VK_RETURN);
    return waits ? L"ok deferred" : L"ok at once";
  }
  return L"error: pick state|rows [n]|enter <text>";
}
