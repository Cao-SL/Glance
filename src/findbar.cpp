#include "findbar.h"

#include "chrome.h"

enum { B_TOGGLE = 1, B_CASE, B_WORD, B_REGEX, B_PREV, B_NEXT, B_CLOSE, B_REPL1, B_REPLALL };

FindBar::FindBar() = default;
FindBar::~FindBar() = default;

bool FindBar::CreateBar(HWND parent) {
  if (!Create(parent, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS)) return false;
  find_ = std::make_unique<TextInput>();
  find_->Create(hwnd, false, L"查找");
  repl_ = std::make_unique<TextInput>();
  repl_->Create(hwnd, false, L"替换");
  find_->onChange = [this] {
    if (onFind) onFind(0);
  };
  find_->onKey = [this](UINT vk, unsigned mods) { return OnKey(vk, mods, false); };
  repl_->onKey = [this](UINT vk, unsigned mods) { return OnKey(vk, mods, true); };
  find_->onFocus = [this](bool) { Invalidate(); };
  repl_->onFocus = [this](bool) { Invalidate(); };
  return true;
}

bool FindBar::OnKey(UINT vk, unsigned mods, bool inReplace) {
  if (vk == VK_ESCAPE) {
    Close();
    return true;
  }
  if (vk == VK_RETURN) {
    if (inReplace) {
      if (onReplace) onReplace((mods & MOD_CTRL_) && (mods & MOD_ALT_));
    } else if (onFind) onFind((mods & MOD_SHIFT_) ? -1 : 1);
    return true;
  }
  if (vk == VK_F3) {
    if (onFind) onFind((mods & MOD_SHIFT_) ? -1 : 1);
    return true;
  }
  if (vk == VK_TAB) {
    if (replace_) (inReplace ? find_ : repl_)->Focus();
    return true;
  }
  if (mods == MOD_ALT_) {
    if (vk == 'C') return Click(B_CASE), true;
    if (vk == 'W') return Click(B_WORD), true;
    if (vk == 'R') return Click(B_REGEX), true;
  }
  if ((mods & MOD_CTRL_) && (mods & MOD_ALT_) && vk == VK_RETURN) {
    if (onReplace) onReplace(true);
    return true;
  }
  return false;
}

void FindBar::Open(bool replace, const wstring& seed) {
  if (!canReplace_) replace = false;
  bool layoutChanged = !open_ || replace != replace_;
  open_ = true;
  replace_ = replace;
  find_->ApplyFont(dpi);
  repl_->ApplyFont(dpi);
  if (!seed.empty()) find_->SetText(seed);
  repl_->Show(replace_);
  ShowWindow(hwnd, SW_SHOWNA);
  if (layoutChanged && onLayout) onLayout();
  Resized();
  find_->Focus();
  find_->SelectAll();
  if (onFind) onFind(0);
}

void FindBar::Close() {
  if (!open_) return;
  open_ = false;
  ShowWindow(hwnd, SW_HIDE);
  if (onClose) onClose();
}

bool FindBar::HasFocusWithin() const {
  HWND f = GetFocus();
  return open_ && (f == hwnd || f == find_->hwnd || f == repl_->hwnd);
}

FindOpts FindBar::Opts() const {
  FindOpts o;
  o.text = find_ ? find_->Text() : L"";
  o.matchCase = matchCase_;
  o.word = word_;
  o.regex = regex_;
  return o;
}

wstring FindBar::ReplaceText() const { return repl_->Text(); }

void FindBar::SetCount(int cur, int total, bool capped) {
  cur_ = cur, total_ = total, capped_ = capped;
  Invalidate();
}

void FindBar::SetCanReplace(bool on) {
  if (on == canReplace_) return;
  canReplace_ = on;
  if (!on && replace_ && open_) {  // drop the replace row
    replace_ = false;
    repl_->Show(false);
    if (onLayout) onLayout();
    Resized();
  }
  Invalidate();
}

void FindBar::SetOptions(bool matchCase, bool word, bool regex) {
  matchCase_ = matchCase, word_ = word, regex_ = regex;
  Invalidate();
  if (onFind) onFind(0);
}

// The bar adapts to a narrow editor group: first the count label goes, then the option toggles, then the
// previous / next buttons (Enter and Shift+Enter still work), so the input box always keeps room for text.
struct BarMetrics {
  float inputX = 26, inputW, replW;  // replW: the replace box (its two buttons sit right of it)
  bool label, toggles, nav;
  explicit BarMetrics(float w) {
    label = w >= 340;
    toggles = w >= 230;
    nav = w >= 150;
    inputW = std::max(24.f, w - inputX - (label ? 170.f : nav ? 80.f : 32.f));
    replW = nav ? inputW : std::max(20.f, inputW - 24);
  }
};

void FindBar::LayoutButtons() {
  btns_.clear();
  float w = W();
  BarMetrics m(w);
  float inputX = m.inputX, inputW = m.inputW;
  // inside-input toggles
  float tx = inputX + inputW - 3 * 22 - 2;
  if (canReplace_)
    btns_.push_back({B_TOGGLE, 3, 5, 18, replace_ ? 56.f : 26.f, replace_ ? ic::ChevronDown : ic::ChevronRight, L"切换替换"});
  if (m.toggles) {
    btns_.push_back({B_CASE, tx, 7, 20, 20, ic::CaseSensitive, L"区分大小写 (Alt+C)"});
    btns_.push_back({B_WORD, tx + 22, 7, 20, 20, ic::WholeWord, L"全字匹配 (Alt+W)"});
    btns_.push_back({B_REGEX, tx + 44, 7, 20, 20, ic::Regex, L"使用正则表达式 (Alt+R)"});
  }
  float bx = w - 76;
  if (m.nav) {
    btns_.push_back({B_PREV, bx, 7, 22, 22, ic::ArrowUp, L"上一个匹配项 (Shift+Enter)"});
    btns_.push_back({B_NEXT, bx + 24, 7, 22, 22, ic::ArrowDown, L"下一个匹配项 (Enter)"});
  }
  btns_.push_back({B_CLOSE, bx + 48, 7, 22, 22, ic::Close, L"关闭 (Escape)"});
  if (replace_) {
    btns_.push_back({B_REPL1, inputX + m.replW + 6, 37, 22, 22, ic::Replace, L"替换 (Enter)"});
    btns_.push_back({B_REPLALL, inputX + m.replW + 30, 37, 22, 22, ic::ReplaceAll, L"全部替换 (Ctrl+Alt+Enter)"});
  }
}

void FindBar::Resized() {
  if (!find_) return;
  BarMetrics m(W());
  float inputX = m.inputX, inputW = m.inputW;
  // (each box fills its frame inside the border: TextInput centres the line in it)
  find_->Move(Px(inputX + 4), Px(7), Px(m.toggles ? inputW - 3 * 22 - 10 : inputW - 8), Px(22));
  repl_->Move(Px(inputX + 4), Px(39), Px(m.replW - 8), Px(22));
  LayoutButtons();
  Invalidate();
}

void FindBar::Paint(Canvas& c) {
  LayoutButtons();
  c.Fill(0, 0, W(), H(), g_theme.menuBg);
  c.Fill(0, 0, 3, H(), g_theme.border);
  c.Line(0, H() - 0.5f, W(), H() - 0.5f, g_theme.border);
  BarMetrics m(W());
  float inputX = m.inputX, inputW = m.inputW;
  auto box = [&](float y, float bw, bool focus) {
    c.Fill(inputX, y, bw, 24, g_theme.inputBg);
    c.Stroke(inputX + 0.5f, y + 0.5f, bw - 1, 23, focus ? g_theme.focusBorder : g_theme.inputBorder);
  };
  HWND f = GetFocus();
  box(6, inputW, f == find_->hwnd);
  if (replace_) box(38, m.replW, f == repl_->hwnd);
  // count label
  wstring label;
  if (find_->Text().empty()) label = L"无结果";
  else if (total_ < 0) label = L"查找中...";  // (a PDF: nothing yet)
  else if (total_ == 0) label = capped_ ? L"未找完" : L"无结果";  // (given up on a slow pattern: there may be some)
  else label = Format(L"%d / %d%s", cur_, total_, capped_ ? L"+" : L"");
  if (m.label)
    c.Text(label, inputX + inputW + 4, 6, W() - 80 - (inputX + inputW + 4), 24,
           (total_ == 0 && !find_->Text().empty()) ? Hex(0xF48771) : g_theme.fgMuted, gfx::Fmt(gfx::Role::UISmall));
  for (auto& b : btns_) {
    bool on = (b.id == B_CASE && matchCase_) || (b.id == B_WORD && word_) || (b.id == B_REGEX && regex_);
    if (on) {
      c.FillRound(b.x, b.y, b.w, b.h, 3, Alpha(g_theme.accent, 0.35f));
      c.StrokeRound(b.x + 0.5f, b.y + 0.5f, b.w - 1, b.h - 1, 3, g_theme.focusBorder);
    } else if (hover_ == b.id) c.FillRound(b.x, b.y, b.w, b.h, 3, g_theme.hover);
    bool disabled = (b.id == B_PREV || b.id == B_NEXT) && total_ == 0;
    c.Icon(b.icon, b.x + b.w / 2, b.y + b.h / 2, disabled ? g_theme.fgDisabled : g_theme.fg, gfx::Role::IconSmall);
  }
}

int FindBar::HitBtn(float x, float y) {
  for (auto& b : btns_)
    if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) return b.id;
  return -1;
}

void FindBar::MouseMove(float x, float y, unsigned) {
  int h = HitBtn(x, y);
  if (h != hover_) {
    hover_ = h;
    Invalidate();
    HideTip();
    for (auto& b : btns_)
      if (b.id == h) ShowTip(hwnd, b.tip);
  }
}

void FindBar::MouseDown(float x, float y, int b, unsigned, bool) {
  HideTip();
  if (b == 0) {
    int h = HitBtn(x, y);
    if (h > 0) Click(h);
  }
}

void FindBar::Click(int id) {
  switch (id) {
    case B_TOGGLE:
      if (!canReplace_) break;
      replace_ = !replace_;
      repl_->Show(replace_);
      if (onLayout) onLayout();
      Resized();
      break;
    case B_CASE: matchCase_ = !matchCase_; if (onFind) onFind(0); break;
    case B_WORD: word_ = !word_; if (onFind) onFind(0); break;
    case B_REGEX: regex_ = !regex_; if (onFind) onFind(0); break;
    case B_PREV: if (onFind) onFind(-1); break;
    case B_NEXT: if (onFind) onFind(1); break;
    case B_CLOSE: Close(); break;
    case B_REPL1: if (onReplace) onReplace(false); break;
    case B_REPLALL: if (onReplace) onReplace(true); break;
  }
  Invalidate();
}
