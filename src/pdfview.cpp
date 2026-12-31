#include "pdfview.h"

#include <regex>

#include "chrome.h"
#include "commands.h"
#include "editor.h"
#include "hexview.h"
#include "settings.h"
#include "workbench.h"

namespace {
enum : UINT_PTR { kTimerSlow = 1, kTimerRetry = 2, kTimerScroll = 3 };
constexpr float kPad = 12, kGap = 10;             // DIPs beside, and between, the pages
constexpr float kFull = 96.f / 72;                // DIPs a point at 100%
constexpr float kAutoMax = 1.3f;                  // Fit::Auto goes no further
constexpr float kMinZoom = 0.1f, kMaxZoom = 10;
constexpr size_t kBudget = 40u << 20;             // bytes of drawn pages kept beyond what is on the screen
constexpr int64_t kWholePage = 4'000'000;         // pixels: a larger page is drawn in parts
constexpr int kPart = 1024;
constexpr size_t kMaxHits = 20000;
bool g_testClip = false;  // tests: what is copied goes to g_testCopied, never to the clipboard
wstring g_testCopied;

bool Cjk(wchar_t c) {
  return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFF00 && c <= 0xFFEF);
}
bool Space(wchar_t c) { return c == L' ' || c == L'\t' || c == L'\n' || c == L'\r' || c == 0xA0 || c == 0x3000; }
// 0 space, 1 word, 2 punctuation, 3 Chinese, Japanese, Korean (a run of it is what a double click takes)
int Class(wchar_t c) {
  if (Space(c)) return 0;
  if ((c >= 0x3001 && c <= 0x303F) || (c >= 0xFF01 && c <= 0xFF0F) || (c >= 0xFF1A && c <= 0xFF20) || (c >= 0xFF3B && c <= 0xFF40) ||
      (c >= 0xFF5B && c <= 0xFF65) || (c >= 0x2000 && c <= 0x206F))
    return 2;
  if (Cjk(c)) return 3;
  return c == L'_' || IS_SURROGATE_PAIR(c, 0xDC00) || (c >= 0xDC00 && c < 0xE000) || IsCharAlphaNumericW(c) ? 1 : 2;
}
bool SameWord(wchar_t a, wchar_t b) { return Class(a) == Class(b); }

// Text as it is searched: white space (and the end of a line) is one space, and none between two Chinese characters,
// which a line may divide anywhere. `at`: where each character is in the page's text.
wstring Searchable(const wstring& s, std::vector<int>* at) {
  wstring out;
  out.reserve(s.size());
  if (at) at->reserve(s.size() + 1);
  for (size_t i = 0; i < s.size();) {
    if (!Space(s[i])) {
      out += s[i];
      if (at) at->push_back((int)i);
      i++;
      continue;
    }
    size_t k = i;
    while (k < s.size() && Space(s[k])) k++;
    if (!(i > 0 && k < s.size() && Cjk(s[i - 1]) && Cjk(s[k]))) {
      out += L' ';
      if (at) at->push_back((int)i);
    }
    i = k;
  }
  if (at) at->push_back((int)s.size());
  return out;
}

wstring LowerAll(wstring s) {
  if (!s.empty()) CharLowerBuffW(s.data(), (DWORD)s.size());
  return s;
}
}  // namespace

PdfView::PdfView() = default;

PdfView::~PdfView() {
  if (stop_) *stop_ = true;
  *findLatest_ = UINT64_MAX;
}

// ---------------------------------------------------------------- the document
void PdfView::SetDoc(DocPtr d) {
  if (d == doc_) return;
  gen_++;
  Drop();
  file_.reset();
  doc_ = std::move(d);
  opening_ = slow_ = false;
  retries_ = 0;
  error_ = pdf::OpenError::None;
  why_.clear();
  passWrong_ = false;
  hasPending_ = false;
  pending_ = {};
  selA_ = selB_ = {};
  fit_ = pdf::Fit::Auto;
  zoom_ = 1;
  scroll_ = 0, hscroll_ = 0;
  if (hwnd) KillTimer(hwnd, kTimerRetry);
  AskPassword(false);
  if (!doc_) return;
  if (doc_->pdf) TakeFile();
  else Open(L"");
}

void PdfView::Reload() {
  if (!doc_) return;
  retries_ = 0;
  Open(file_ ? file_->password : L"");
}

void PdfView::Open(const wstring& password) {
  const uint64_t gen = ++gen_;
  opening_ = true;
  drawing_ = false;  // (what is being drawn is of an earlier `gen_`)
  if (stop_) *stop_ = true;
  textAsked_.clear();
  SetTimer(hwnd, kTimerSlow, 300, nullptr);
  std::weak_ptr<int> alive = alive_;
  const bool again = file_ != nullptr;
  pdf::Post(pdf::kOpen, [this, alive, gen, again, password, path = doc_->path] {
    pdf::OpenError e = pdf::OpenError::None;
    wstring why;
    auto f = pdf::File::Open(path, password, e, why);
    RunOnUI([this, alive, gen, again, f = std::move(f), e, why]() mutable {
      if (alive.expired() || gen != gen_) return;
      Opened(std::move(f), e, why, again);
    });
  }, [this, alive, gen] {
    if (alive.expired() || gen != gen_) return;
    Opened(nullptr, pdf::OpenError::Io, kNoMemText, false);
  });
  Invalidate();
}

void PdfView::Opened(std::shared_ptr<pdf::File> f, pdf::OpenError e, const wstring& why, bool again) {
  opening_ = slow_ = false;
  KillTimer(hwnd, kTimerSlow);
  if (!f) {
    // A program that writes the file anew has it empty or incomplete for a moment: what is shown stays meanwhile.
    if (again && retries_ < 10 && e != pdf::OpenError::Password && e != pdf::OpenError::NoEngine) {
      retries_++;
      SetTimer(hwnd, kTimerRetry, 400, nullptr);
      return;
    }
    if (file_) pending_ = GetSpot(), hasPending_ = true;
    Drop();
    file_.reset();
    if (doc_) doc_->pdf.reset();
    passWrong_ = e == pdf::OpenError::Password && pass_ && !pass_->Text().empty();
    error_ = e;
    why_ = why;
    AskPassword(e == pdf::OpenError::Password);
    Changed();
    return;
  }
  doc_->pdf = std::move(f);
  doc_->version++;  // (the outline view reads it again)
  TakeFile();
  for (int i = 0; i < g_wb->GroupCount(); i++)  // the same document in the other group
    if (PdfView* v = g_wb->Group(i)->pdf.get(); v != this && v->Current() == doc_.get()) v->TakeFile();
}

// Shows doc_->pdf, at the place the view was at or was asked to go to.
void PdfView::TakeFile() {
  if (file_ == doc_->pdf) return;
  const pdf::Spot at = file_ ? GetSpot() : pending_;
  const bool restore = file_ || hasPending_;
  gen_++;
  Drop();
  file_ = doc_->pdf;
  opening_ = slow_ = false;
  error_ = pdf::OpenError::None;
  AskPassword(false);
  hasPending_ = false;
  std::vector<float> w;
  for (auto& p : file_->pages) w.push_back(p.w);
  const size_t most = (w.size() - 1) * 4 / 5;  // (a few turned or folded out pages do not make all the others small)
  std::nth_element(w.begin(), w.begin() + most, w.end());
  typicalW_ = w[most];
  if (restore) SetSpot(at);
  else Relayout(false);
  const int n = (int)file_->pages.size();
  if (std::max(selA_, selB_).page >= n) selA_ = selB_ = {};
  if (findOn_) FindStart(false);
  Changed();
}

void PdfView::Drop() {
  if (stop_) *stop_ = true;
  drawing_ = false;
  bits_.clear();
  undrawable_.clear();
  text_.clear();
  textAsked_.clear();
  hits_.clear();
  cur_ = -1;
  *findLatest_ = ++findSeq_;
  findBusy_ = false;
  selecting_ = panning_ = false;
  linkPage_ = linkIdx_ = -1;
  if (!tip_.empty()) tip_.clear(), HideTip();
}

void PdfView::AskPassword(bool on) {
  if (!on) {
    if (pass_) {
      const bool focus = GetFocus() == pass_->hwnd;
      pass_->SetText(L"");
      pass_->Show(false);
      if (focus) Focus();
    }
    return;
  }
  if (!pass_) {
    pass_ = std::make_unique<TextInput>();
    pass_->Create(hwnd);
    SendMessageW(pass_->hwnd, EM_SETPASSWORDCHAR, 0x25CF, 0);
    pass_->onKey = [this](UINT vk, unsigned) {
      if (vk != VK_RETURN) return false;
      if (doc_ && !opening_ && !pass_->Text().empty()) Open(pass_->Text());
      return true;
    };
    pass_->onFocus = [this](bool f) {
      if (f && onFocus) onFocus();
    };
  }
  pass_->ApplyFont(dpi);
  PlacePassword();
  pass_->Show(true);
  pass_->SelectAll();
  if (HasFocus()) pass_->Focus();
}

void PdfView::PlacePassword() {
  if (!pass_) return;
  const float w = std::min(300.f, W() - 40);
  pass_->Move(Px((W() - w) / 2 + 8), Px(H() / 2 + 5), Px(w - 16), Px(20));
}

// ---------------------------------------------------------------- layout
float PdfView::ScaleFor() const {
  const float avail = std::max(40.f, ViewW() - 2 * kPad);
  float s = kFull;
  switch (fit_) {
    case pdf::Fit::Auto: s = std::min(avail / typicalW_, kFull * kAutoMax); break;
    case pdf::Fit::Width: s = avail / typicalW_; break;
    case pdf::Fit::Page: {
      const auto& p = file_->pages[CurrentPage()];
      s = std::min(avail / p.w, std::max(40.f, H() - 2 * kGap) / p.h);
      break;
    }
    case pdf::Fit::Fixed: s = kFull * zoom_; break;
  }
  return std::clamp(s, kFull * (fit_ == pdf::Fit::Fixed ? kMinZoom : 0.01f), kFull * kMaxZoom);
}

void PdfView::Relayout(bool keep) {
  if (!file_) return;
  const pdf::Spot at = keep && !top_.empty() ? GetSpot() : pdf::Spot{};
  scale_ = ScaleFor();
  const auto& pages = file_->pages;
  top_.resize(pages.size() + 1);
  double y = kGap;
  float w = 0;
  for (size_t i = 0; i < pages.size(); i++) {
    top_[i] = y;
    y += pages[i].h * scale_ + kGap;
    w = std::max(w, pages[i].w * scale_);
  }
  top_.back() = y;
  contentW_ = w + 2 * kPad;
  if (keep) {
    scroll_ = top_[std::clamp(at.page, 0, (int)pages.size() - 1)] + at.y * scale_;
  }
  hscroll_ = HMid() + at.x * scale_;
  Clamp();
}

void PdfView::Clamp() {
  const double view = H() - (HShown() ? 12 : 0);
  scroll_ = std::clamp(scroll_, 0.0, std::max(0.0, (top_.empty() ? 0 : top_.back()) - view));
  hscroll_ = std::clamp(hscroll_, 0.f, std::max(0.f, contentW_ - ViewW()));
}

pdf::Spot PdfView::GetSpot() const {
  if (!file_ || top_.empty()) {
    pdf::Spot s = pending_;
    s.fit = fit_, s.zoom = zoom_;
    return s;
  }
  pdf::Spot s;
  s.fit = fit_, s.zoom = zoom_;
  s.page = PageAt(scroll_);
  s.y = (float)((scroll_ - top_[s.page]) / scale_);
  s.x = (hscroll_ - HMid()) / scale_;
  return s;
}

void PdfView::SetSpot(const pdf::Spot& s) {
  fit_ = s.fit, zoom_ = s.zoom;
  if (!file_) {
    pending_ = s, hasPending_ = true;
    return;
  }
  top_.clear();  // (nothing to keep)
  Relayout(false);
  const int p = std::clamp(s.page, 0, PageCount() - 1);
  scroll_ = top_[p];  // (fitting a page asks for the current one)
  if (fit_ == pdf::Fit::Page) Relayout(true);
  scroll_ = top_[p] + s.y * scale_;
  hscroll_ = HMid() + s.x * scale_;
  Clamp();
  Changed();
}

int PdfView::PageAt(double y) const {
  if (top_.size() < 2) return 0;
  const auto it = std::upper_bound(top_.begin(), top_.end() - 1, y);
  return std::max(0, (int)(it - top_.begin()) - 1);
}

int PdfView::CurrentPage() const {
  if (!file_ || top_.size() != file_->pages.size() + 1) return std::clamp(pending_.page, 0, std::max(0, PageCount() - 1));
  int best = PageAt(scroll_);
  double most = -1;
  for (int p = best; p < PageCount() && top_[p] < scroll_ + H(); p++) {
    const double seen = std::min(scroll_ + H(), top_[p] + PageH(p)) - std::max(scroll_, top_[p]);
    if (seen > most + 1) most = seen, best = p;
  }
  return best;
}

void PdfView::ScrollTo(double y) {
  const double was = scroll_;
  scroll_ = y;
  Clamp();
  if (scroll_ != was) Changed();
}

void PdfView::GoToPage(int page, float y) {
  if (!file_) {
    pending_.page = std::max(0, page), pending_.y = y < 0 ? -kGap / 2 : y - 12;
    pending_.fit = fit_, pending_.zoom = zoom_;
    hasPending_ = true;
    return;
  }
  page = std::clamp(page, 0, PageCount() - 1);
  scroll_ = top_[page] + (y < 0 ? -kGap / 2 : y * scale_ - 16);
  if (fit_ == pdf::Fit::Page) {
    scroll_ = top_[page];
    Relayout(true);
  }
  Clamp();
  Changed();
}

void PdfView::ZoomTo(pdf::Fit fit, float zoom, float cx, float cy) {
  if (!file_) return;
  const int p = PageAt(scroll_ + cy);
  const double fy = (scroll_ + cy - top_[p]) / scale_;
  const float fx = (cx - PageX(p)) / scale_;
  fit_ = fit;
  zoom_ = std::clamp(zoom, kMinZoom, kMaxZoom);
  Relayout(true);
  scroll_ = top_[p] + fy * scale_ - cy;
  if (fit == pdf::Fit::Fixed) hscroll_ += PageX(p) + fx * scale_ - cx;
  else hscroll_ = HMid();
  Clamp();
  Changed();
}

void PdfView::Zoom(int how) {
  if (how == 0) return ZoomTo(pdf::Fit::Auto, 1, W() / 2, 0);
  static const float steps[] = {.1f, .25f, .33f, .5f, .67f, .75f, .8f, .9f, 1, 1.1f, 1.25f, 1.5f, 1.75f, 2, 2.5f, 3, 4, 5, 6, 8, 10};
  const float now = scale_ / kFull;
  float to = now;
  if (how > 0) {
    for (float s : steps)
      if (s > now * 1.01f) {
        to = s;
        break;
      }
  } else {
    for (float s : steps)
      if (s < now * 0.99f) to = s;
  }
  ZoomTo(pdf::Fit::Fixed, to, W() / 2, H() / 2);
}

void PdfView::ZoomMenu() {
  if (!file_) return;
  HMENU m = CreatePopupMenu();
  auto check = [](bool on) -> UINT { return MF_STRING | (on ? MF_CHECKED : 0); };
  AppendMenuW(m, check(fit_ == pdf::Fit::Auto), 1, L"自动\t0");
  AppendMenuW(m, check(fit_ == pdf::Fit::Width), 2, L"适应宽度");
  AppendMenuW(m, check(fit_ == pdf::Fit::Page), 3, L"适应页面");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  static const int levels[] = {50, 75, 100, 125, 150, 200, 300, 400};
  for (int k = 0; k < (int)std::size(levels); k++)
    AppendMenuW(m, check(fit_ == pdf::Fit::Fixed && std::abs(zoom_ * 100 - levels[k]) < 0.5f), 10 + k, Format(L"%d%%", levels[k]).c_str());
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 4, L"放大\t+");
  AppendMenuW(m, MF_STRING, 5, L"缩小\t-");
  POINT p;
  GetCursorPos(&p);
  std::weak_ptr<int> alive = alive_;
  const int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (alive.expired()) return;
  if (cmd == 1) Zoom(0);
  else if (cmd == 2) ZoomTo(pdf::Fit::Width, 1, W() / 2, 0);
  else if (cmd == 3) ZoomTo(pdf::Fit::Page, 1, W() / 2, 0);
  else if (cmd == 4) Zoom(1);
  else if (cmd == 5) Zoom(-1);
  else if (cmd >= 10) ZoomTo(pdf::Fit::Fixed, levels[cmd - 10] / 100.f, W() / 2, H() / 2);
}

float PdfView::PageX(int p) const {
  const float x = std::max((ViewW() - contentW_) / 2, 0.f) + (contentW_ - PageW(p)) / 2 - hscroll_;
  return std::round(x * dpi / 96) * 96 / dpi;
}

void PdfView::HThumb(float& x, float& w) const {
  w = std::max(24.f, ViewW() * ViewW() / contentW_);
  x = (ViewW() - w) * hscroll_ / std::max(1.f, contentW_ - ViewW());
}

void PdfView::Changed() {
  Invalidate();
  if (Visible()) Request();
  if (onState) onState();
}

int PdfView::OutlinePos(const pdf::Mark& m, const pdf::File& f) {
  if (m.page < 0) return -1;
  return m.page * 1000 + (m.y < 0 ? 0 : (int)(999 * std::clamp(m.y / f.pages[m.page].h, 0.f, 1.f)));
}

int PdfView::OutlinePos() const {
  if (!file_ || top_.empty()) return -1;
  const double y = scroll_ + 40;
  const int p = PageAt(y);
  return p * 1000 + (int)(999 * std::clamp((y - top_[p]) / std::max(1.f, PageH(p)), 0.0, 1.0));
}

// ---------------------------------------------------------------- drawing the pages
std::vector<pdf::Tile> PdfView::TilesOf(int page, float from, float to) const {
  std::vector<pdf::Tile> v;
  const float k = dpi / 96;
  pdf::Tile t;
  t.page = page;
  t.pageW = std::max(1, (int)std::lround(PageW(page) * k));
  t.pageH = std::max(1, (int)std::lround(PageH(page) * k));
  const bool whole = (int64_t)t.pageW * t.pageH <= kWholePage;
  const int tw = whole || t.pageW <= 3072 ? t.pageW : kPart * 3 / 2, th = whole ? t.pageH : kPart;
  const float y0 = PageY(page) * k, x0 = PageX(page) * k;
  for (int y = 0; y < t.pageH; y += th) {
    t.y = y, t.h = std::min(th, t.pageH - y);
    if (y0 + y + t.h <= from * k || y0 + y >= to * k) continue;
    for (int x = 0; x < t.pageW; x += tw) {
      t.x = x, t.w = std::min(tw, t.pageW - x);
      if (x0 + x + t.w > 0 && x0 + x < W() * k) v.push_back(t);
    }
  }
  return v;
}

// Asks for the next part that is missing: what is on the screen first, then a view's height below and above it.
// One at a time: what is wanted may be something else by the time it is there.
void PdfView::Request() {
  if (!file_ || opening_ || top_.empty() || W() < 1 || H() < 1) return;
  std::vector<pdf::Tile> want;
  size_t shown = 0;
  auto add = [&](float from, float to) {
    for (int p = PageAt(scroll_ + from); p < PageCount() && top_[p] < scroll_ + to; p++) {
      auto v = TilesOf(p, from, to);
      for (auto& t : v)
        if (std::find(want.begin(), want.end(), t) == want.end()) want.push_back(t);
    }
  };
  add(0, H());
  shown = want.size();
  for (int p = PageAt(scroll_); p < PageCount() && top_[p] < scroll_ + H(); p++) NeedText(p);
  if (!selecting_) add(H(), H() * 2), add(-H() / 2, 0);
  size_t bytes = 0;
  for (size_t i = 0; i < want.size(); i++) {
    bytes += (size_t)want[i].w * want[i].h * 4;
    if (i >= shown && bytes > kBudget) {
      want.resize(i);
      break;
    }
  }
  if (drawing_) {
    if (std::find(want.begin(), want.end(), drawingTile_) == want.end()) *stop_ = true;
    return;
  }
  for (size_t i = 0; i < want.size(); i++) {
    const pdf::Tile& t = want[i];
    if (std::any_of(bits_.begin(), bits_.end(), [&](const Bits& b) { return b.tile == t; }) ||
        std::find(undrawable_.begin(), undrawable_.end(), t) != undrawable_.end())
      continue;
    drawing_ = true;
    drawingTile_ = t;
    stop_ = std::make_shared<std::atomic<bool>>(false);
    std::weak_ptr<int> alive = alive_;
    const uint64_t gen = gen_;
    pdf::Post(i < shown ? pdf::kDraw : pdf::kAhead, [this, alive, gen, t, f = file_, stop = stop_] {
      auto px = std::make_shared<std::vector<uint8_t>>();
      const bool ok = !*stop && f->Render(t, *px, [&] { return stop->load(std::memory_order_relaxed); });
      const bool stopped = !ok && *stop;
      RunOnUI([this, alive, gen, t, px, ok, stopped] {
        if (alive.expired() || gen != gen_) return;
        drawing_ = false;
        if (ok) Got(t, std::move(*px));
        else if (!stopped) undrawable_.push_back(t), Invalidate();
        if (Visible()) Request();
      });
    }, [this, alive, gen, t] {
      if (alive.expired() || gen != gen_) return;
      drawing_ = false;
      undrawable_.push_back(t);
      Invalidate();
    });
    return;
  }
}

void PdfView::Got(const pdf::Tile& t, std::vector<uint8_t>&& px) {
  bits_.push_back({t, std::move(px), nullptr, nullptr, ++clock_});
  Trim();
  if (top_[t.page] < scroll_ + H() && top_[t.page] + PageH(t.page) > scroll_) Invalidate();
}

void PdfView::Trim() {
  // at another size: only as long as the right one is missing
  std::unordered_map<int, bool> complete;
  auto done = [&](int p) {
    if (p >= PageCount() || top_[p] >= scroll_ + H() || top_[p] + PageH(p) <= scroll_) return true;
    if (auto it = complete.find(p); it != complete.end()) return it->second;
    bool all = true;
    for (auto& t : TilesOf(p, 0, H()))
      all = all && std::any_of(bits_.begin(), bits_.end(), [&](const Bits& b) { return b.tile == t; });
    return complete[p] = all;
  };
  const float k = dpi / 96;
  std::erase_if(bits_, [&](const Bits& b) {
    return b.tile.pageW != std::max(1, (int)std::lround(PageW(b.tile.page) * k)) && done(b.tile.page);
  });
  size_t bytes = 0;
  for (auto& b : bits_) bytes += b.px.size();
  while (bytes > kBudget) {
    int oldest = -1;
    for (int i = 0; i < (int)bits_.size(); i++) {
      const pdf::Tile& t = bits_[i].tile;
      const float s = PageH(t.page) / t.pageH, y = PageY(t.page) + t.y * s;
      if (y < H() * 2 && y + t.h * s > -H() / 2) continue;  // (on the screen, or beside it)
      if (oldest < 0 || bits_[i].used < bits_[oldest].used) oldest = i;
    }
    if (oldest < 0) break;
    bytes -= bits_[oldest].px.size();
    bits_.erase(bits_.begin() + oldest);
  }
}

void PdfView::TargetGone(ID2D1RenderTarget* rt) {
  for (auto& b : bits_)
    if (b.rt == rt) b.bmp.Reset(), b.rt = nullptr;
}

void PdfView::NeedText(int page) {
  if (!file_ || text_.count(page) || !textAsked_.insert(page).second) return;
  std::weak_ptr<int> alive = alive_;
  const uint64_t gen = gen_;
  pdf::Post(pdf::kText, [this, alive, gen, page, f = file_] {
    auto t = f->Text(page);
    RunOnUI([this, alive, gen, page, t] {
      if (alive.expired() || gen != gen_) return;
      if (text_.size() > 40) {  // (pages far from here)
        const int here = CurrentPage();
        std::erase_if(text_, [&](auto& e) { return std::abs(e.first - here) > 10; });
        std::erase_if(textAsked_, [&](int p) { return !text_.count(p) && std::abs(p - here) > 10; });
      }
      text_[page] = t;
      if (HasSelection() || findOn_) Invalidate();
    });
  }, kNoMemQuiet);
}

D2D1_RECT_F PdfView::OnScreen(int page, const pdf::Box& b) const {
  const float x = PageX(page), y = PageY(page);
  return {x + b.l * scale_, y + b.t * scale_, x + b.r * scale_, y + b.b * scale_};
}

std::vector<pdf::Box> PdfView::RangeBoxes(const pdf::PageText& t, int a, int b) const {
  std::vector<pdf::Box> v;
  for (auto& l : t.lines) {
    const int from = std::max(a, l.a), to = std::min({b, l.b, (int)t.boxes.size()});
    if (from >= to) continue;
    pdf::Box x{1e9f, l.box.t, -1e9f, l.box.b};
    for (int i = from; i < to; i++) x.l = std::min(x.l, t.boxes[i].l), x.r = std::max(x.r, t.boxes[i].r);
    if (x.r - x.l < 0.5f) continue;
    v.push_back(x);
  }
  return v;
}

void PdfView::Paint(Canvas& c) {
  const Theme& th = g_theme;
  const D2D1_COLOR_F bg = th.dark ? th.editorBg : th.sideBg;  // (the pages are white)
  c.Fill(0, 0, W(), H(), bg);
  auto* f = gfx::Fmt(gfx::Role::UI);
  if (!doc_) return;
  if (!file_) {
    wstring s;
    if (error_ == pdf::OpenError::Password) {
      const float w = std::min(300.f, W() - 40), x = (W() - w) / 2, y = H() / 2;
      c.Icon(ic::Lock, W() / 2, y - 62, th.fgMuted);
      c.Text(L"此 PDF 有密码保护，请输入密码", 20, y - 46, W() - 40, 28, th.fg, f, DWRITE_TEXT_ALIGNMENT_CENTER);
      c.Fill(x, y, w, 30, th.inputBg);
      c.Stroke(x, y, w, 30, pass_ && GetFocus() == pass_->hwnd ? th.focusBorder : th.inputBorder);
      c.Text(opening_ ? L"正在打开..." : passWrong_ ? L"密码不正确，请重新输入" : L"按 Enter 打开", 20, y + 36, W() - 40, 24,
             passWrong_ && !opening_ ? Hex(th.dark ? 0xF48771 : 0xB01011) : th.fgMuted, gfx::Fmt(gfx::Role::UISmall),
             DWRITE_TEXT_ALIGNMENT_CENTER);
      return;
    }
    if (opening_) s = slow_ ? L"正在打开 PDF..." : L"";
    else
      switch (error_) {
        case pdf::OpenError::NoEngine: s = why_; break;
        case pdf::OpenError::Io: s = L"无法读取此文件: " + why_; break;
        case pdf::OpenError::Empty: s = L"文件是空的。"; break;
        case pdf::OpenError::Unsupported: s = L"无法打开此 PDF: " + why_ + L"。"; break;
        case pdf::OpenError::NotPdf: s = L"此文件已损坏，或不是有效的 PDF。可右键标签页，选择“以十六进制打开”。"; break;
        default: break;
      }
    c.Text(s, 20, 0, W() - 40, H(), th.fgMuted, f, DWRITE_TEXT_ALIGNMENT_CENTER);
    return;
  }
  if (top_.empty()) return;

  ComPtr<ID2D1DeviceContext> dc;
  c.rt->QueryInterface(IID_PPV_ARGS(&dc));
  auto put = [&](Bits& b, bool exact) {
    if (b.rt != c.rt || !b.bmp) {
      b.bmp.Reset(), b.rt = nullptr;
      D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), dpi, dpi);
      if (FAILED(c.rt->CreateBitmap(D2D1::SizeU(b.tile.w, b.tile.h), b.px.data(), b.tile.w * 4, bp, &b.bmp))) return;
      b.rt = c.rt;
    }
    b.used = ++clock_;
    const float x = PageX(b.tile.page), y = PageY(b.tile.page);
    const float sx = exact ? 96 / dpi : PageW(b.tile.page) / b.tile.pageW, sy = exact ? 96 / dpi : PageH(b.tile.page) / b.tile.pageH;
    const D2D1_RECT_F r{x + b.tile.x * sx, y + b.tile.y * sy, x + (b.tile.x + b.tile.w) * sx, y + (b.tile.y + b.tile.h) * sy};
    if (dc && !exact) dc->DrawBitmap(b.bmp.Get(), &r, 1.f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
    else c.rt->DrawBitmap(b.bmp.Get(), r, 1.f, exact ? D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  };
  const float k = dpi / 96;
  const Pos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
  std::vector<int> onScreen;
  for (int p = PageAt(scroll_); p < PageCount() && top_[p] < scroll_ + H(); p++) {
    onScreen.push_back(p);
    const int pw = std::max(1, (int)std::lround(PageW(p) * k)), ph = std::max(1, (int)std::lround(PageH(p) * k));
    const float x = PageX(p), y = PageY(p), w = pw / k, h = ph / k;
    if (y + h <= 0) continue;
    c.Fill(x, y, w, h, Hex(0xFFFFFF));
    c.PushClip(x, y, w, h);
    for (auto& t : bits_)
      if (t.tile.page == p && t.tile.pageW != pw) put(t, false);
    for (auto& t : bits_)
      if (t.tile.page == p && t.tile.pageW == pw) put(t, true);
    if (std::any_of(undrawable_.begin(), undrawable_.end(), [&](const pdf::Tile& t) { return t.page == p && t.pageW == pw; }))
      c.Text(L"此页无法显示", x, y, w, std::min(h, 200.f), Hex(0x808080), f, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (auto it = text_.find(p); it != text_.end()) {  // (over a page that is always white: the same in both themes)
      const pdf::PageText& t = *it->second;
      if (a != b && p >= a.page && p <= b.page)
        for (auto& box : RangeBoxes(t, p == a.page ? a.at : 0, p == b.page ? b.at : INT_MAX)) {
          const auto r = OnScreen(p, box);
          c.Fill(r.left, r.top, r.right - r.left, r.bottom - r.top, Hex(0x2F80ED, HasFocus() ? 0.35f : 0.22f));
        }
      if (findOn_)
        for (auto h = std::lower_bound(hits_.begin(), hits_.end(), Hit{p, 0, 0}); h != hits_.end() && h->page == p; ++h) {
          const bool cur = h - hits_.begin() == cur_;
          for (auto& box : RangeBoxes(t, h->a, h->b)) {
            const auto r = OnScreen(p, box);
            c.Fill(r.left, r.top, r.right - r.left, r.bottom - r.top, cur ? Hex(0xFF8A00, 0.5f) : Hex(0xFFD400, 0.4f));
            if (cur) c.Stroke(r.left - 1, r.top - 1, r.right - r.left + 2, r.bottom - r.top + 2, Hex(0xC2621B));
          }
        }
    }
    c.PopClip();
    if (!th.dark) c.Stroke(x - 1, y - 1, w + 2, h + 2, th.border);
  }
  for (auto& t : bits_)  // (their pixels are kept: made again when they are shown again)
    if (t.rt == c.rt && std::find(onScreen.begin(), onScreen.end(), t.tile.page) == onScreen.end()) t.bmp.Reset(), t.rt = nullptr;

  vbar_.SetTrack(W() - 11, 0, H());
  vbar_.pos = scroll_, vbar_.page = H() - (HShown() ? 12 : 0), vbar_.total = top_.back();
  vbar_.Paint(c);
  if (HShown()) {
    float x, w;
    HThumb(x, w);
    c.Fill(x, H() - 10, w, 8, hdrag_ ? th.scrollThumbHover : th.scrollThumb);
  }
  Request();
}

void PdfView::Resized() {
  PlacePassword();
  if (!file_) return;
  Relayout(true);
  if (onState && fit_ != pdf::Fit::Fixed) onState();
}

LRESULT PdfView::Message(UINT msg, WPARAM wp, LPARAM lp, bool& handled) {
  handled = false;
  if (msg == WM_SHOWWINDOW && !wp) {  // hidden: what was drawn is drawn again when it is shown
    if (stop_) *stop_ = true;
    bits_.clear();
    bits_.shrink_to_fit();
    if (!tip_.empty()) tip_.clear(), HideTip();
  }
  return 0;
}

// ---------------------------------------------------------------- text
bool PdfView::PosAt(float x, float y, Pos& out) const {
  if (!file_ || top_.empty()) return false;
  int p = PageAt(scroll_ + y);
  if (p + 1 < PageCount() && scroll_ + y > top_[p] + PageH(p) + kGap / 2) p++;
  auto it = text_.find(p);
  if (it == text_.end() || it->second->lines.empty()) return false;
  const pdf::PageText& t = *it->second;
  const float px = (x - PageX(p)) / scale_, py = (y - PageY(p)) / scale_;
  // The line at that height, however far to the side its text ends; but beyond the end of a column that column's own
  // last line, not the one beside it.
  auto off = [](float v, float a, float b) { return v < a ? a - v : v > b ? v - b : 0.f; };
  auto mid = [&](const pdf::PageText::Line& l) { return std::abs(py - (l.box.t + l.box.b) / 2); };
  auto beside = [](const pdf::PageText::Line& a, const pdf::PageText::Line& b) { return a.box.r <= b.box.l || a.box.l >= b.box.r; };
  float level = 1e30f, side = 1e30f, above = 1e30f;
  for (auto& l : t.lines) level = std::min(level, off(py, l.box.t, l.box.b));
  const pdf::PageText::Line *best = nullptr, *column = nullptr;
  for (auto& l : t.lines) {
    const float dx = off(px, l.box.l, l.box.r), dy = off(py, l.box.t, l.box.b);
    // (between two lines, or where their boxes overlap: the one whose middle is nearer, not the longer one)
    if (dy <= level + 0.5f && (!best || (beside(l, *best) ? dx < side : mid(l) < mid(*best)))) side = dx, best = &l;
    if (dx == 0 && dy + mid(l) * 1e-3f < above) above = dy + mid(l) * 1e-3f, column = &l;
  }
  if (column && above < side && beside(*column, *best)) best = column;
  int end = best->b;
  while (end > best->a && t.text[end - 1] == L'\n') end--;
  int at = end;
  for (int i = best->a; i < end; i++)
    if (px < (t.boxes[i].l + t.boxes[i].r) / 2) {
      at = i;
      break;
    }
  if (at < (int)t.text.size() && at > 0 && IS_SURROGATE_PAIR(t.text[at - 1], t.text[at])) at--;
  out = {p, at};
  return true;
}

bool PdfView::OverText(float x, float y) const {
  if (!file_ || top_.empty()) return false;
  const int p = PageAt(scroll_ + y);
  auto it = text_.find(p);
  if (it == text_.end()) return false;
  const float px = (x - PageX(p)) / scale_, py = (y - PageY(p)) / scale_;
  for (auto& l : it->second->lines)
    if (px >= l.box.l - 3 && px <= l.box.r + 3 && py >= l.box.t - 1 && py <= l.box.b + 1) return true;
  return false;
}

const pdf::Link* PdfView::LinkAt(float x, float y, int* page, int* idx) const {
  if (!file_ || top_.empty() || x >= ViewW()) return nullptr;
  const int p = PageAt(scroll_ + y);
  auto it = text_.find(p);
  if (it == text_.end()) return nullptr;
  const float px = (x - PageX(p)) / scale_, py = (y - PageY(p)) / scale_;
  const auto& v = it->second->links;
  for (int i = 0; i < (int)v.size(); i++)
    if (v[i].box.Has(px, py)) {
      if (page) *page = p;
      if (idx) *idx = i;
      return &v[i];
    }
  return nullptr;
}

void PdfView::OpenLink(const pdf::Link& l) {
  if (l.page >= 0) {
    g_wb->PushNav();
    GoToPage(l.page, l.y);
    return;
  }
  const wstring low = Lower(l.url);
  if (low.starts_with(L"http://") || low.starts_with(L"https://") || low.starts_with(L"mailto:")) return OpenUrl(l.url);
  g_wb->Notify(L"没有打开此链接 (只打开网页和邮件地址): " + l.url, 1);
}

void PdfView::Grow(Pos p, Pos& a, Pos& b) const {
  a = b = p;
  auto it = text_.find(p.page);
  if (it == text_.end()) return;
  const pdf::PageText& t = *it->second;
  const pdf::PageText::Line* line = nullptr;
  for (auto& l : t.lines)
    if (p.at >= l.a && p.at <= l.b) {
      line = &l;
      if (p.at < l.b) break;
    }
  if (!line) return;
  int end = line->b;
  while (end > line->a && t.text[end - 1] == L'\n') end--;
  if (grain_ == 2) {
    a.at = line->a, b.at = end;
    return;
  }
  // (a word at the end of a line goes on in the next when a hyphen divided it: the text has it whole)
  const int n = (int)t.text.size();
  int i = std::min(p.at, end - 1);
  if (i < line->a) return;
  int from = i, to = i + 1;
  while (from > 0 && t.text[from - 1] != L'\n' && SameWord(t.text[from - 1], t.text[i])) from--;
  while (to < n && t.text[to] != L'\n' && SameWord(t.text[to], t.text[i])) to++;
  a.at = from, b.at = to;
}

void PdfView::DragTo(float x, float y) {
  Pos p;
  if (!PosAt(std::clamp(x, 0.f, ViewW()), std::clamp(y, 0.f, H()), p)) return;
  if (!grain_) selB_ = p;
  else {
    Pos a, b;
    Grow(p, a, b);
    if (a < wordA_) selA_ = wordB_, selB_ = a;
    else selA_ = wordA_, selB_ = std::max(b, wordB_);
  }
  Changed();
}

wstring PdfView::SelectedText() const {
  if (!file_ || !HasSelection() || !file_->canCopy) return {};
  const Pos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
  wstring s;
  for (int p = a.page; p <= b.page; p++) {
    auto it = text_.find(p);
    if (it == text_.end()) return {};
    const wstring& t = it->second->text;
    const size_t from = p == a.page ? std::min((size_t)a.at, t.size()) : 0, to = p == b.page ? std::min((size_t)b.at, t.size()) : t.size();
    if (p > a.page && !s.empty() && s.back() != L'\n') s += L'\n';
    s += t.substr(from, to - from);
  }
  return s;
}

void PdfView::Copy() {
  if (!file_ || !HasSelection()) return;
  if (!file_->canCopy) return g_wb->Notify(L"此 PDF 的作者设置了不允许复制文字。", 1);
  const Pos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
  if (b.page - a.page > 30) g_wb->Notify(L"正在读取选中的文字...");
  std::weak_ptr<int> alive = alive_;
  const uint64_t gen = gen_;
  const bool tell = b.page - a.page > 30;
  pdf::Post(pdf::kText, [this, alive, gen, a, b, tell, f = file_] {
    auto s = std::make_shared<wstring>();
    for (int p = a.page; p <= b.page; p++) {
      auto t = f->Text(p);
      const size_t n = t->text.size(), from = p == a.page ? std::min((size_t)a.at, n) : 0, to = p == b.page ? std::min((size_t)b.at, n) : n;
      if (p > a.page && !s->empty() && s->back() != L'\n') *s += L'\n';
      s->append(t->text, from, to - from);
    }
    wstring crlf;
    crlf.reserve(s->size() + s->size() / 40);
    for (wchar_t c : *s) {
      if (c == L'\n') crlf += L'\r';
      crlf += c;
    }
    *s = std::move(crlf);
    RunOnUI([this, alive, gen, s, tell] {
      if (alive.expired() || gen != gen_) return;
      if (s->empty()) return g_wb->Notify(L"选中的页面里没有文字 (可能是扫描件)。", 1);
      if (g_testClip) g_testCopied = *s;
      else SetClipboardText(hwnd, *s);
      if (tell) g_wb->Notify(L"已复制 " + FormatCount(s->size()) + L" 个字符。");
    });
  }, [] { TellNoMemory(L"无法复制"); });
}

void PdfView::SelectAll() {
  if (!file_) return;
  selA_ = {0, 0};
  selB_ = {PageCount() - 1, INT_MAX};
  Changed();
}

// ---------------------------------------------------------------- input
void PdfView::Wheel(float n, bool horizontal, unsigned mods) {
  if (!file_) return;
  if (mods & MOD_CTRL_) {
    POINT p;
    GetCursorPos(&p);
    ScreenToClient(hwnd, &p);
    return ZoomTo(pdf::Fit::Fixed, scale_ / kFull * std::pow(1.1f, n), std::clamp(Dip(p.x), 0.f, W()), std::clamp(Dip(p.y), 0.f, H()));
  }
  if (horizontal) {
    hscroll_ -= n * 60;
    Clamp();
    Changed();
  } else ScrollTo(scroll_ - n * 90);
}

void PdfView::MouseDown(float x, float y, int b, unsigned mods, bool dbl) {
  if (!file_) {
    if (onFocus) onFocus();
    if (error_ == pdf::OpenError::Password && pass_) pass_->Focus();
    else Focus();
    return;
  }
  Focus();
  if (onFocus) onFocus();
  if (!tip_.empty()) tip_.clear(), HideTip();
  if (b == 1) return Menu();
  downX_ = x, downY_ = y, moved_ = false;
  auto pan = [&] {
    panning_ = true;
    panH_ = hscroll_, panV_ = scroll_;
    Capture(true);
    SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
  };
  if (b == 2) return pan();
  if (vbar_.Hit(x, y)) {
    vbar_.Down(x, y);
    if (vbar_.dragging) Capture(true);
    return ScrollTo(vbar_.pos);
  }
  if (HShown() && y >= H() - 12 && x < ViewW()) {
    float tx, tw;
    HThumb(tx, tw);
    if (x < tx || x >= tx + tw) hscroll_ += x < tx ? -ViewW() : ViewW();
    else {
      hdrag_ = true;
      hdragX_ = x, hdragPos_ = hscroll_;
      Capture(true);
    }
    Clamp();
    return Changed();
  }
  if (LinkAt(x, y, &linkPage_, &linkIdx_) && !(mods & MOD_SHIFT_) && !dbl) {
    Capture(true);
    return;
  }
  linkPage_ = -1;
  Pos p;
  if (!PosAt(x, y, p)) return pan();  // a scan, or its text is not there yet
  const uint64_t now = NowMs();
  if (dbl) grain_ = 1, lastDbl_ = now;
  else if (lastDbl_ && now - lastDbl_ < GetDoubleClickTime()) grain_ = 2, lastDbl_ = 0;
  else grain_ = 0;
  if (grain_) {
    Grow(p, wordA_, wordB_);
    selA_ = wordA_, selB_ = wordB_;
  } else if (mods & MOD_SHIFT_) selB_ = p;
  else selA_ = selB_ = p;
  selecting_ = true;
  Capture(true);
  Changed();
}

void PdfView::MouseMove(float x, float y, unsigned) {
  if (vbar_.dragging) {
    if (vbar_.Move(x, y)) ScrollTo(vbar_.pos);
    return;
  }
  if (hdrag_) {
    float tx, tw;
    HThumb(tx, tw);
    hscroll_ = hdragPos_ + (x - hdragX_) * (contentW_ - ViewW()) / std::max(1.f, ViewW() - tw);
    Clamp();
    return Changed();
  }
  if (std::abs(x - downX_) + std::abs(y - downY_) > 4) moved_ = true;
  if (panning_) {
    hscroll_ = panH_ - (x - downX_);
    scroll_ = panV_ - (y - downY_);
    Clamp();
    return Changed();
  }
  if (selecting_) {
    if (!moved_ && !grain_) return;
    DragTo(x, y);
    if (y < 0 || y > H()) SetTimer(hwnd, kTimerScroll, 30, nullptr);
    return;
  }
  if (Captured()) return;
  const bool hot = vbar_.Hit(x, y);
  if (hot != vbar_.hot) vbar_.hot = hot, Invalidate();
  wstring tip;
  if (const pdf::Link* l = LinkAt(x, y)) tip = l->page >= 0 ? Format(L"转到第 %d 页", l->page + 1) : l->url;
  if (tip != tip_) {
    tip_ = tip;
    if (tip_.empty()) HideTip();
    else ShowTip(hwnd, tip_);
  }
}

void PdfView::MouseUp(float x, float y, int, unsigned) {
  KillTimer(hwnd, kTimerScroll);
  const bool bar = vbar_.dragging || hdrag_;
  vbar_.Up();
  hdrag_ = panning_ = selecting_ = false;
  if (Captured()) Capture(false);
  if (bar) Invalidate();
  if (linkPage_ >= 0) {
    int p = -1, i = -1;
    const pdf::Link* l = LinkAt(x, y, &p, &i);
    const bool same = l && p == linkPage_ && i == linkIdx_;
    linkPage_ = -1;
    if (same) OpenLink(pdf::Link(*l));
  }
}

void PdfView::MouseLeave() {
  if (!tip_.empty()) tip_.clear(), HideTip();
  if (vbar_.hot) vbar_.hot = false, Invalidate();
}

void PdfView::Timer(UINT_PTR id) {
  if (id == kTimerScroll) {
    POINT pt;
    GetCursorPos(&pt);
    ScreenToClient(hwnd, &pt);
    const float x = Dip(pt.x), y = Dip(pt.y);
    if (!selecting_ || (y >= 0 && y <= H())) return void(KillTimer(hwnd, id));
    ScrollTo(scroll_ + std::clamp((y < 0 ? y : y - H()) * 0.5f, -60.f, 60.f));
    return DragTo(x, y);
  }
  KillTimer(hwnd, id);
  if (id == kTimerSlow && opening_) slow_ = true, Invalidate();
  if (id == kTimerRetry && doc_) Open(file_ ? file_->password : L"");
}

HCURSOR PdfView::CursorAt(float x, float y) {
  if (panning_) return LoadCursor(nullptr, IDC_SIZEALL);
  if (!file_ || vbar_.Hit(x, y) || (HShown() && y >= H() - 12)) return LoadCursor(nullptr, IDC_ARROW);
  if (selecting_) return LoadCursor(nullptr, IDC_IBEAM);
  if (LinkAt(x, y)) return LoadCursor(nullptr, IDC_HAND);
  return LoadCursor(nullptr, OverText(x, y) ? IDC_IBEAM : IDC_ARROW);
}

bool PdfView::KeyDown(UINT vk, unsigned mods) {
  if (!file_ || (mods & MOD_ALT_)) return false;
  const bool ctrl = mods & MOD_CTRL_, shift = mods & MOD_SHIFT_;
  if (ctrl) {
    if (!shift && (vk == 'C' || vk == VK_INSERT)) return Copy(), true;
    if (!shift && vk == 'A') return SelectAll(), true;
    if (vk == VK_HOME) return ScrollTo(0), true;
    if (vk == VK_END) return ScrollTo(top_.back()), true;
    return false;
  }
  const double view = std::max(40.f, H() - 40);
  switch (vk) {
    case VK_DOWN: return ScrollTo(scroll_ + 48), true;
    case VK_UP: return ScrollTo(scroll_ - 48), true;
    case VK_NEXT: return ScrollTo(scroll_ + view), true;
    case VK_PRIOR: return ScrollTo(scroll_ - view), true;
    case VK_SPACE: return ScrollTo(scroll_ + (shift ? -view : view)), true;
    case VK_HOME: return ScrollTo(0), true;
    case VK_END: return ScrollTo(top_.back()), true;
    case VK_LEFT: case VK_RIGHT:
      if (HShown()) {
        hscroll_ += vk == VK_LEFT ? -48 : 48;
        Clamp();
        Changed();
      } else GoToPage(CurrentPage() + (vk == VK_LEFT ? -1 : 1));
      return true;
    case VK_OEM_PLUS: case VK_ADD: return Zoom(1), true;
    case VK_OEM_MINUS: case VK_SUBTRACT: return Zoom(-1), true;
    case '0': case VK_NUMPAD0: return Zoom(0), true;
    case VK_ESCAPE:
      if (!HasSelection()) return false;
      selA_ = selB_;
      return Changed(), true;
  }
  return false;
}

void PdfView::FocusChanged(bool f) {
  if (f && onFocus) onFocus();
  if (f && !file_ && error_ == pdf::OpenError::Password && pass_ && IsWindowVisible(pass_->hwnd)) pass_->Focus();
}

void PdfView::Menu() {
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | (HasSelection() ? 0 : MF_GRAYED), 1, L"复制\tCtrl+C");
  AppendMenuW(m, MF_STRING, 2, L"全选\tCtrl+A");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 3, L"查找...\tCtrl+F");
  AppendMenuW(m, MF_STRING, 4, L"转到页...\tCtrl+G");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 5, L"放大\t+");
  AppendMenuW(m, MF_STRING, 6, L"缩小\t-");
  AppendMenuW(m, MF_STRING | (fit_ == pdf::Fit::Width ? MF_CHECKED : 0), 7, L"适应宽度");
  AppendMenuW(m, MF_STRING | (fit_ == pdf::Fit::Page ? MF_CHECKED : 0), 8, L"适应页面");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, 9, L"用默认程序打开");
  POINT p;
  GetCursorPos(&p);
  std::weak_ptr<int> alive = alive_;
  const int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (alive.expired() || !doc_) return;
  switch (cmd) {
    case 1: Copy(); break;
    case 2: SelectAll(); break;
    case 3: if (onOpenFind) onOpenFind(FindSeed()); break;
    case 4: cmds::Run(L"workbench.gotoLine"); break;
    case 5: Zoom(1); break;
    case 6: Zoom(-1); break;
    case 7: ZoomTo(pdf::Fit::Width, 1, W() / 2, 0); break;
    case 8: ZoomTo(pdf::Fit::Page, 1, W() / 2, 0); break;
    case 9: ShellExecuteW(nullptr, L"open", doc_->path.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
  }
}

void PdfView::StatusItems(std::vector<StatusItem>& out) {
  if (!file_) return;
  StatusItem pg;
  pg.text = Format(L"第 %d / %d 页", CurrentPage() + 1, PageCount());
  pg.tip = L"转到页 (Ctrl+G)";
  pg.onClick = [] { cmds::Run(L"workbench.gotoLine"); };
  out.push_back(pg);
  if (HasSelection() && selA_.page == selB_.page && text_.count(selA_.page)) {
    const int n = (int)text_.at(selA_.page)->text.size();
    StatusItem sel;
    sel.text = Format(L"已选择 %d 个字符", std::abs(std::min(selA_.at, n) - std::min(selB_.at, n)));
    out.push_back(sel);
  }
  StatusItem sz;
  sz.text = FormatSize(doc_->size);
  sz.tip = L"文件大小";
  out.push_back(sz);
  StatusItem zm;
  zm.text = Format(L"%d%%", (int)std::lround(scale_ / kFull * 100)) +
            (fit_ == pdf::Fit::Width ? L" (适应宽度)" : fit_ == pdf::Fit::Page ? L" (适应页面)" : L"");
  zm.tip = L"缩放 (Ctrl+滚轮)";
  zm.onClick = [this] { ZoomMenu(); };
  out.push_back(zm);
}

// ---------------------------------------------------------------- find
struct PdfView::FindJob {
  PdfView* view = nullptr;
  std::weak_ptr<int> alive;
  std::shared_ptr<pdf::File> file;
  FindOpts o;
  wstring needle;                   // as Searchable (and in lower case)
  std::optional<std::wregex> re;
  std::shared_ptr<std::atomic<uint64_t>> latest;
  uint64_t seq = 0;
  int start = 0, read = 0;          // pages: where it began, how many are done
  size_t found = 0;
  bool anyText = false;
  double lost = 0;                  // ms spent on pages too complex for the pattern

  bool Stopped() const { return latest->load(std::memory_order_relaxed) != seq; }
  void Page(int p, std::vector<Hit>& out) {
    auto t = file->Text(p);
    if (t->text.empty()) return;
    anyText = true;
    std::vector<int> at;
    wstring s = Searchable(t->text, &at);
    auto add = [&](size_t a, size_t b) {
      Hit h{p, at[a], at[b - 1] + 1};
      for (auto& l : t->lines)
        if (h.a >= l.a && h.a < l.b) h.box = {t->boxes[h.a].l, l.box.t, t->boxes[std::min(h.b, l.b) - 1].r, l.box.b};
      out.push_back(h);
      return ++found < kMaxHits;
    };
    if (re) {
      const uint64_t t0 = NowMs();
      try {
        const wchar_t *b = s.c_str(), *e = b + s.size();
        std::wcmatch m;
        for (const wchar_t* q = b; q < e;) {
          if (!std::regex_search(q, e, m, *re, q > b ? std::regex_constants::match_prev_avail : std::regex_constants::match_default)) break;
          const size_t a = (size_t)(q - b) + m.position(0), z = a + m.length(0);
          if (z > a && !add(a, z)) break;
          q = b + (z > a ? z : a + 1);
        }
      } catch (const std::regex_error&) {
        lost += (double)(NowMs() - t0);
      }
      return;
    }
    if (needle.empty()) return;
    if (!o.matchCase) s = LowerAll(std::move(s));
    for (size_t i = 0; (i = s.find(needle, i)) != wstring::npos;) {
      const size_t z = i + needle.size();
      const bool ok = !o.word || ((i == 0 || !SameWord(s[i - 1], s[i])) && (z == s.size() || !SameWord(s[z], s[z - 1])));
      if (ok && !add(i, z)) break;
      i = ok ? z : i + 1;
    }
  }
};

// Some pages at a time, so that pages are drawn in between.
void PdfView::FindRun(std::shared_ptr<FindJob> j) {
  if (j->Stopped()) return;
  auto hits = std::make_shared<std::vector<Hit>>();
  const int n = (int)j->file->pages.size();
  const uint64_t t0 = NowMs();
  bool capped = false;
  do {
    j->Page((j->start + j->read) % n, *hits);
    j->read++;
    capped = j->found >= kMaxHits || j->lost > 1000;
    if ((j->start + j->read) % n == 0) break;  // (what is handed over is in the order of the pages)
  } while (j->read < n && !capped && NowMs() - t0 < 40);
  if (j->Stopped()) return;
  const bool last = j->read >= n || capped;
  RunOnUI([view = j->view, alive = j->alive, seq = j->seq, hits, read = j->read, last, capped, noText = last && !j->anyText] {
    if (alive.expired() || seq != view->findSeq_) return;
    view->FindGot(std::move(*hits), read, last, capped, noText);
  });
  if (last) return;
  pdf::Post(pdf::kFind, [j] { FindRun(j); }, [view = j->view, alive = j->alive, seq = j->seq, read = j->read] {
    if (!alive.expired() && seq == view->findSeq_) view->FindGot({}, read, true, true, false);
  });
}

void PdfView::FindStart(bool jump) {
  *findLatest_ = ++findSeq_;
  hits_.clear();
  cur_ = -1;
  findRead_ = 0;
  findBad_ = findCapped_ = findBusy_ = false;
  if (!jump) findPending_ = 0;
  if (!file_) return Report();
  auto j = std::make_shared<FindJob>();
  j->view = this, j->alive = alive_, j->file = file_, j->o = findOpts_, j->latest = findLatest_, j->seq = findSeq_;
  if (findOpts_.regex) {
    try {
      auto fl = std::regex_constants::ECMAScript;
      if (!findOpts_.matchCase) fl |= std::regex_constants::icase;
      j->re.emplace(findOpts_.text, fl);
    } catch (const std::regex_error&) {
      findBad_ = true;
      Invalidate();
      return Report();
    }
  } else {
    j->needle = Searchable(findOpts_.text, nullptr);
    if (!findOpts_.matchCase) j->needle = LowerAll(j->needle);
  }
  j->start = std::clamp(findFrom_.page, 0, PageCount() - 1);
  findBusy_ = true;
  Report();
  pdf::Post(pdf::kFind, [j] { FindRun(j); }, [this, seq = findSeq_, weak = std::weak_ptr<int>(alive_)] {
    if (weak.expired() || seq != findSeq_) return;
    FindGot({}, 0, true, false, false);
    TellNoMemory(L"查找没有完成");
  });
}

void PdfView::FindGot(std::vector<Hit>&& h, int read, bool last, bool capped, bool noText) {
  findRead_ = read;
  if (last) findBusy_ = false;
  findCapped_ = capped;
  if (!h.empty()) {
    const auto at = std::lower_bound(hits_.begin(), hits_.end(), h.front());
    const int i = (int)(at - hits_.begin());
    if (cur_ >= i) cur_ += (int)h.size();
    hits_.insert(at, h.begin(), h.end());
    Invalidate();
  }
  const int n = (int)hits_.size();
  if (cur_ < 0 && n) {
    // the first match from where the search began (the pages come in that order, then the ones before it)
    int i = (int)(std::lower_bound(hits_.begin(), hits_.end(), Hit{findFrom_.page, findFrom_.at, 0}) - hits_.begin());
    if (i < n || findRead_ >= PageCount() - findFrom_.page || last) {
      if (i >= n) i = 0;
      cur_ = i;
      if (!findPending_) GoToHit(i, true);
    }
  }
  // Enter before all was read: a step that goes past what is known waits
  if (findPending_ && cur_ >= 0) {
    const int i = cur_ + findPending_;
    if (last || (i > 0 && i < n)) {
      findPending_ = 0;
      GoToHit(((i % n) + n) % n, true);
    }
  }
  if (last) findPending_ = 0;
  Report();
  if (noText && last && !findOpts_.text.empty()) g_wb->Notify(L"此 PDF 里没有文字 (可能是扫描件)，无法查找。", 1);
}

void PdfView::GoToHit(int i, bool scroll) {
  if (i < 0 || i >= (int)hits_.size()) return;
  cur_ = i;
  const Hit& h = hits_[i];
  if (scroll) {
    const auto r = OnScreen(h.page, h.box);
    const float inset = findBar && findBar->IsOpen() ? findBar->Height() + 4 : 0;
    if (r.top < inset || r.bottom > H() - 14) scroll_ = top_[h.page] + (h.box.t + h.box.b) / 2 * scale_ - H() / 2;
    if (r.left < 4 || r.right > ViewW() - 4) hscroll_ += (r.left + r.right) / 2 - ViewW() / 2;
    Clamp();
  }
  Report();
  Changed();
}

// (a total of -1: still searching, nothing yet)
void PdfView::Report() {
  if (onFindCount) onFindCount(hits_.empty() ? 0 : std::max(1, cur_ + 1), hits_.empty() && findBusy_ ? -1 : (int)hits_.size(), findCapped_ || findBusy_);
}

void PdfView::Find(const FindOpts& o, int dir) {
  const bool same = findOn_ && o.text == findOpts_.text && o.matchCase == findOpts_.matchCase && o.word == findOpts_.word && o.regex == findOpts_.regex;
  if (!same) {
    const bool seen = cur_ >= 0 && cur_ < (int)hits_.size() && file_ && [&] {
      const auto r = OnScreen(hits_[cur_].page, hits_[cur_].box);
      return r.bottom > 0 && r.top < H();
    }();
    if (seen) findFrom_ = {hits_[cur_].page, hits_[cur_].a};
    else if (HasSelection() && !findOn_ && std::min(selA_, selB_).page >= PageAt(scroll_) && std::min(selA_, selB_).page <= PageAt(scroll_ + H()))
      findFrom_ = std::min(selA_, selB_);
    else {
      findFrom_ = {PageAt(scroll_), 0};
      if (file_ && !top_.empty() && findFrom_.page + 1 < PageCount() && top_[findFrom_.page] + PageH(findFrom_.page) <= scroll_) findFrom_.page++;
      if (auto it = text_.find(findFrom_.page); it != text_.end() && !top_.empty()) {
        findFrom_.at = INT_MAX;  // (nothing of it in the view: from the next page on)
        for (auto& l : it->second->lines)
          if (l.box.t * scale_ + PageY(findFrom_.page) >= 0) {
            findFrom_.at = l.a;
            break;
          }
      }
    }
  }
  findOpts_ = o;
  findOn_ = !o.text.empty();
  if (!findOn_) {
    *findLatest_ = ++findSeq_;
    hits_.clear();
    cur_ = -1;
    findBusy_ = findCapped_ = false;
    if (onFindCount) onFindCount(0, 0, false);
    return Invalidate();
  }
  if (!same) {
    findPending_ = dir;
    return FindStart(true);
  }
  if (!dir) return cur_ >= 0 ? GoToHit(cur_, true) : Report();
  const int n = (int)hits_.size(), i = cur_ + dir;
  if (findBusy_ && (cur_ < 0 || i < 0 || i >= n)) return void(findPending_ = dir);
  if (n) GoToHit(((i % n) + n) % n, true);
}

void PdfView::FindClose() {
  if (findOn_ && cur_ >= 0 && cur_ < (int)hits_.size()) {  // the current match becomes the selection
    selA_ = {hits_[cur_].page, hits_[cur_].a};
    selB_ = {hits_[cur_].page, hits_[cur_].b};
  }
  findOn_ = findBusy_ = false;
  findOpts_ = {};
  *findLatest_ = ++findSeq_;
  hits_.clear();
  cur_ = -1;
  Changed();
}

wstring PdfView::FindSeed() const {
  if (findOn_) return {};
  const wstring s = SelectedText();
  return s.empty() || s.size() > 200 || s.find_first_of(L"\r\n\t") != wstring::npos ? L"" : s;
}

// ---------------------------------------------------------------- test hook
// view editor pdf.<op>: state | page <n> | zoom in|out|auto|width|page|<percent> | scroll <DIPs> | text <page> |
// links <page> | link <page> <n> (as clicked) | marks | select <page> <from> <page> <to> | selectall | seltext |
// testclip 1|0 | copy | copied | word <page> <at> | line <page> <at> | drag <x> <y> <x> <y> | find <text> [case] [word] [regex] | findnext |
// findprev | findclose | findstate | password <text> | ink (the share of the view's page area that is not white, %)
wstring PdfView::Remote(const wstring& op, const wstring& arg) {
  auto num = [](const wstring& s) { return _wtoi(s.c_str()); };
  const auto args = Split(arg, L' ');
  auto show = [](wstring s) {
    wstring o;
    for (wchar_t c : s) c == L'\n' ? o += L"\\n" : c == L'\r' ? o += L"\\r" : o += c;
    return o;
  };
  static const wchar_t* const fits[] = {L"auto", L"width", L"page", L"fixed"};
  static const wchar_t* const errors[] = {L"none", L"engine", L"io", L"notpdf", L"password", L"unsupported", L"empty"};
  if (op == L"state") {
    if (!file_) return Format(L"ready=0 busy=%d error=%s wrong=%d", opening_, errors[(int)error_], passWrong_);
    bool drawn = true;
    for (int p = PageAt(scroll_); p < PageCount() && top_[p] < scroll_ + H(); p++) {
      drawn = drawn && text_.count(p);
      for (auto& t : TilesOf(p, 0, H()))
        drawn = drawn && (std::any_of(bits_.begin(), bits_.end(), [&](const Bits& b) { return b.tile == t; }) ||
                          std::find(undrawable_.begin(), undrawable_.end(), t) != undrawable_.end());
    }
    size_t bytes = 0;
    for (auto& b : bits_) bytes += b.px.size();
    return Format(L"ready=1 busy=%d page=%d pages=%d fit=%s zoom=%d marks=%d copy=%d failed=%d scroll=%.0f h=%.0f parts=%d bytes=%zu",
                  opening_ || !drawn, CurrentPage() + 1, PageCount(), fits[(int)fit_], (int)std::lround(scale_ / kFull * 100),
                  (int)file_->marks.size(), file_->canCopy, (int)undrawable_.size(), scroll_, top_.back(), (int)bits_.size(), bytes);
  }
  if (op == L"password") {
    if (!pass_ || file_) return L"error: no password asked for";
    pass_->SetText(arg);
    return pass_->onKey(VK_RETURN, 0), L"ok";
  }
  if (!file_) return L"error: no PDF read";
  auto page = [&](const wstring& s) { return std::clamp(num(s) - 1, 0, PageCount() - 1); };
  if (op == L"page") return GoToPage(num(arg) - 1), L"ok";
  if (op == L"zoom") {
    if (arg == L"in") Zoom(1);
    else if (arg == L"out") Zoom(-1);
    else if (arg == L"auto") Zoom(0);
    else if (arg == L"width") ZoomTo(pdf::Fit::Width, 1, W() / 2, 0);
    else if (arg == L"page") ZoomTo(pdf::Fit::Page, 1, W() / 2, 0);
    else ZoomTo(pdf::Fit::Fixed, num(arg) / 100.f, W() / 2, H() / 2);
    return L"ok";
  }
  if (op == L"scroll") return ScrollTo(scroll_ + num(arg)), L"ok";
  if (op == L"marks") {
    wstring s;
    for (auto& m : file_->marks) s += Format(L"%*s%s -> %d\n", m.depth * 2, L"", m.title.c_str(), m.page + 1);
    return s.empty() ? L"none" : s;
  }
  if (op == L"text" || op == L"links" || op == L"link" || op == L"word" || op == L"line") {
    const int p = page(args[0]);
    auto it = text_.find(p);
    if (it == text_.end()) return NeedText(p), L"busy";
    const pdf::PageText& t = *it->second;
    if (op == L"text") return show(t.text);
    if (op == L"links") {
      wstring s;
      for (auto& l : t.links) s += (l.page >= 0 ? Format(L"page %d", l.page + 1) : l.url) + L"\n";
      return s.empty() ? L"none" : s;
    }
    const int i = args.size() > 1 ? num(args[1]) : 0;
    if (op == L"link") return i < 0 || i >= (int)t.links.size() ? L"error: no such link" : (OpenLink(pdf::Link(t.links[i])), L"ok");
    grain_ = op == L"word" ? 1 : 2;
    Grow({p, i}, selA_, selB_);
    return Changed(), show(SelectedText());
  }
  if (op == L"select" && args.size() == 4) {
    selA_ = {page(args[0]), num(args[1])}, selB_ = {page(args[2]), num(args[3])};
    return Changed(), L"ok";
  }
  if (op == L"selectall") return SelectAll(), L"ok";
  if (op == L"seltext") return show(SelectedText());
  if (op == L"testclip") return g_testClip = arg != L"0", g_testCopied.clear(), L"ok";
  if (op == L"copy") return Copy(), L"ok";
  if (op == L"copied") return show(g_testCopied);
  if (op == L"drag" && args.size() == 4) {
    MouseDown((float)num(args[0]), (float)num(args[1]), 0, 0, false);
    MouseMove((float)num(args[2]), (float)num(args[3]), 0);
    MouseUp((float)num(args[2]), (float)num(args[3]), 0, 0);
    return show(SelectedText());
  }
  if (op == L"find") {
    auto p = args;
    bool mc = false, w = false, re = false;
    while (p.size() > 1 && (p.back() == L"case" || p.back() == L"word" || p.back() == L"regex")) {
      (p.back() == L"case" ? mc : p.back() == L"word" ? w : re) = true;
      p.pop_back();
    }
    wstring text;
    for (auto& x : p) text += (text.empty() ? L"" : L" ") + x;
    if (!findBar || !onOpenFind) return L"error: no find bar";
    onOpenFind(text);
    findBar->SetOptions(mc, w, re);
    return L"ok";
  }
  if (op == L"findnext" || op == L"findprev") return findBar->onFind(op == L"findnext" ? 1 : -1), L"ok";
  if (op == L"findclose") return findBar->Close(), L"ok";
  if (op == L"findstate") {
    wstring s = Format(L"on=%d busy=%d total=%d cur=%d bad=%d capped=%d", findOn_, findBusy_, (int)hits_.size(), cur_ + 1, findBad_, findCapped_);
    if (cur_ >= 0) {
      const auto r = OnScreen(hits_[cur_].page, hits_[cur_].box);
      s += Format(L" page=%d shown=%d", hits_[cur_].page + 1, r.top >= 0 && r.bottom <= H());
      if (auto it = text_.find(hits_[cur_].page); it != text_.end())
        s += L" text=[" + show(it->second->text.substr(hits_[cur_].a, hits_[cur_].b - hits_[cur_].a)) + L"]";
    }
    return s;
  }
  if (op == L"ink") {
    size_t all = 0, dark = 0;
    for (int p = PageAt(scroll_); p < PageCount() && top_[p] < scroll_ + H(); p++)
      for (auto& t : TilesOf(p, 0, H()))
        for (auto& b : bits_)
          if (b.tile == t)
            for (size_t i = 0; i + 3 < b.px.size(); i += 4) all++, dark += b.px[i] < 0xF0 || b.px[i + 1] < 0xF0 || b.px[i + 2] < 0xF0;
    return Format(L"%.1f", all ? 100.0 * dark / all : 0.0);
  }
  return L"error: unknown op " + op;
}
