#include "quickpick.h"

#include "commands.h"
#include "editor.h"
#include "files.h"
#include "workbench.h"

static const float kRowH = 24;

QuickPick::QuickPick() = default;
QuickPick::~QuickPick() = default;

bool QuickPick::CreatePick(HWND parent) {
  if (!Create(parent, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS)) return false;
  input_ = std::make_unique<TextInput>();
  input_->Create(hwnd, false, L"");
  input_->onChange = [this] { Filter(); };
  input_->onKey = [this](UINT vk, unsigned mods) -> bool {
    int n = (int)items_.size();
    switch (vk) {
      case VK_ESCAPE: Close(); return true;
      case VK_RETURN: Accept(sel_); return true;
      case VK_DOWN: if (n) sel_ = (sel_ + 1) % n; EnsureVisible(); Invalidate(); return true;
      case VK_UP: if (n) sel_ = (sel_ + n - 1) % n; EnsureVisible(); Invalidate(); return true;
      case VK_NEXT: sel_ = std::min(n - 1, sel_ + VisibleRows()); EnsureVisible(); Invalidate(); return true;
      case VK_PRIOR: sel_ = std::max(0, sel_ - VisibleRows()); EnsureVisible(); Invalidate(); return true;
      case VK_TAB: return true;
    }
    if ((mods & MOD_CTRL_) && (vk == 'P' || vk == 'E') && !custom_) {  // repeated Ctrl+P cycles down
      if (n) sel_ = (sel_ + 1) % n;
      EnsureVisible();
      Invalidate();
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

void QuickPick::Filter() {
  wstring q = input_->Text();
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
    // workspace symbols
    wstring sq = Trim(q.substr(1));
    const wstring& root = g_wb->root;
    if (sq.empty()) {
      PickItem it;
      it.label = root.empty() ? L"打开文件夹后可搜索工作区符号" : sym::Building() ? L"正在建立符号索引..." : Format(L"键入以搜索 %s 个符号", FormatCount((uint64_t)sym::SymbolCount()).c_str());
      items_.push_back(std::move(it));
    } else {
      struct Hit {
        int score;
        wstring path;
        sym::Symbol s;
      };
      std::vector<Hit> hits;
      string lowFirst;
      for (wchar_t c : sq) if (c < 128) lowFirst += (char)towlower(c);
      sym::ForEach([&](const wstring& path, const sym::Symbol& s) {
        if (s.kind == sym::Kind::Field || s.kind == sym::Kind::Variable) {
          if (sq.size() < 3) return true;  // keep short queries focused on types and functions
        }
        // cheap prefilter: every ASCII query char must appear in the name
        size_t at = 0;
        for (char c : lowFirst) {
          size_t k = at;
          while (k < s.name.size() && (char)tolower((unsigned char)s.name[k]) != c) k++;
          if (k >= s.name.size()) return true;
          at = k + 1;
        }
        int sc = FuzzyScore(sq, Widen(s.name));
        if (sc < 0) return true;
        if (sym::IsTypeKind(s.kind)) sc += 2;
        else if (s.kind == sym::Kind::Function || s.kind == sym::Kind::Method) sc += 1;
        hits.push_back({sc, path, s});
        return hits.size() < 20000;
      });
      size_t keep = std::min<size_t>(hits.size(), 300);
      std::partial_sort(hits.begin(), hits.begin() + keep, hits.end(), [](auto& a, auto& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.s.name.size() < b.s.name.size();
      });
      for (size_t k = 0; k < keep; k++) {
        auto& h = hits[k];
        PickItem it;
        it.label = Widen(h.s.name);
        FuzzyScore(sq, it.label, &it.hl);
        wstring rel = root.empty() ? h.path : PathRel(h.path, root);
        it.desc = (h.s.container.empty() ? L"" : Widen(h.s.container) + L"  ") + rel + Format(L":%d", h.s.line + 1);
        it.detail = sym::KindName(h.s.kind);
        it.icon = sym::KindIcon(h.s.kind);
        sym::Location loc{h.path, h.s};
        it.accept = [loc] { g_wb->GoToLocation(loc, nullptr); };
        items_.push_back(std::move(it));
      }
      if (items_.empty()) {
        PickItem it;
        it.label = sym::Building() ? L"正在建立符号索引..." : L"没有匹配的符号";
        items_.push_back(std::move(it));
      }
    }
  } else if (!q.empty() && q[0] == L':') {
    EditorGroup* g = g_wb->ActiveGroup();
    int line = 0, col = 0;
    swscanf_s(q.c_str() + 1, L"%d:%d", &line, &col);
    PickItem it;
    int total = g ? g->LineCount() : 0;
    if (line > 0) {
      it.label = col > 0 ? Format(L"转到第 %d 行, 第 %d 个字符", line, col) : Format(L"转到第 %d 行", line);
      it.accept = [line, col] {
        if (auto* g = g_wb->ActiveGroup()) g->GotoLine(line, col > 0 ? col : -1);
      };
    } else {
      it.label = Format(L"当前行: %d, 共 %s 行。请键入要转到的行号。", g ? g->CurrentLine() : 0, FormatCount(total).c_str());
    }
    items_.push_back(std::move(it));
  } else {
    // File mode, optional ":line" suffix
    wstring fq = q;
    int gotoLine = 0;
    size_t colon = fq.rfind(L':');
    if (colon != wstring::npos && colon > 0 && colon + 1 < fq.size() && iswdigit(fq[colon + 1])) {
      gotoLine = _wtoi(fq.c_str() + colon + 1);
      fq = fq.substr(0, colon);
    }
    fq = Trim(fq);
    const wstring& root = g_wb->root;
    auto mk = [&](const wstring& rel, const wstring& full) {
      PickItem it;
      it.label = PathName(rel);
      wstring dir = PathParent(rel);
      it.desc = dir;
      it.icon = IconForFile(it.label);
      wstring path = full;
      it.accept = [this, path, gotoLine] {
        g_wb->OpenFile(path, gotoLine > 0 ? gotoLine : -1);
      };
      return it;
    };
    if (fq.empty()) {
      for (auto& p : recentFiles_) {
        PickItem it = mk(root.empty() ? p : PathRel(p, root), p);
        it.detail = L"最近打开";
        items_.push_back(std::move(it));
      }
    } else {
      auto list = fileindex::Get();
      struct Hit {
        int score;
        size_t idx;
      };
      std::vector<Hit> hits;
      for (size_t i = 0; i < list->size(); i++) {
        int s = FuzzyScore(fq, (*list)[i]);
        if (s >= 0) hits.push_back({s, i});
      }
      size_t keep = std::min<size_t>(hits.size(), 200);
      std::partial_sort(hits.begin(), hits.begin() + keep, hits.end(), [&](auto& a, auto& b) {
        if (a.score != b.score) return a.score > b.score;
        return (*list)[a.idx].size() < (*list)[b.idx].size();
      });
      for (size_t k = 0; k < keep; k++) {
        const wstring& rel = (*list)[hits[k].idx];
        PickItem it = mk(rel, PathJoin(root, rel));
        // highlight positions inside the name part
        std::vector<int> pos;
        FuzzyScore(fq, rel, &pos);
        size_t nameStart = rel.size() - it.label.size();
        for (int p : pos)
          if ((size_t)p >= nameStart) it.hl.push_back(p - (int)nameStart);
        items_.push_back(std::move(it));
      }
      // Absolute path typed?
      if (items_.empty() && (fq.size() > 2 && (fq[1] == L':' || fq[0] == L'\\'))) {
        wstring full = FullPath(fq);
        if (IsFile(full)) items_.push_back(mk(full, full));
      }
    }
    if (items_.empty() && !fq.empty()) {
      PickItem it;
      it.label = fileindex::Building() ? L"正在索引文件..." : L"没有匹配的结果";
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
