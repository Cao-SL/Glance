// Between libvterm and a terminal session: what the library has no place for. The targets of OSC 8 links (each cell of
// its screen carries a mark behind its character, see TermLinks), which rows continue in the next one when they go to
// the scrollback, and the notifications a program sends (OSC 9, 99, 777).
#include "terminal_impl.h"

// (the library's own callbacks for its screen can only be read from its internals; nothing in them is changed)
extern "C" {
#include "../third_party/libvterm/src/vterm_internal.h"
}

// ---------------------------------------------------------------- links
uint32_t TermLinks::MarkOf(uint16_t slot) const {
  return Uri(slot) ? kMark | (uint32_t)slots_[slot].gen << 16 | slot : 0;
}

uint16_t TermLinks::SlotOf(uint32_t mark) const {
  const uint16_t slot = (uint16_t)(mark & 0xFFFF);
  return mark && MarkOf(slot) == mark ? slot : 0;
}

uint32_t TermLinks::Intern(std::string_view uri) {
  if (uri.empty() || uri.size() > kMaxUri) return 0;
  const size_t h = std::hash<std::string_view>()(uri);
  if (auto it = byHash_.find(h); it != byHash_.end() && slots_[it->second].uri == uri) return MarkOf(it->second);
  if ((free_.empty() && slots_.size() > kMaxSlots) || bytes_ + uri.size() > kMaxBytes) {
    full_ = true;
    return 0;
  }
  if (slots_.empty()) slots_.emplace_back();
  uint16_t slot;
  if (!free_.empty()) {
    slot = free_.back();
    free_.pop_back();
  } else {
    slot = (uint16_t)slots_.size();
    slots_.emplace_back();
  }
  Slot& s = slots_[slot];
  s.uri = uri;
  s.gen = (s.gen + 1) & 0x7FFF;
  s.used = true;
  byHash_[h] = slot;  // (two addresses with one hash: the later one is found, the other keeps its slot)
  bytes_ += uri.size();
  count_++;
  return MarkOf(slot);
}

void TermLinks::Sweep(const std::vector<bool>& shown) {
  for (size_t i = 1; i < slots_.size(); i++) {
    Slot& s = slots_[i];
    if (!s.used || (i < shown.size() && shown[i])) continue;
    auto it = byHash_.find(std::hash<std::string_view>()(s.uri));
    if (it != byHash_.end() && it->second == i) byHash_.erase(it);
    bytes_ -= s.uri.size();
    count_--;
    s.uri = string();
    s.used = false;
    free_.push_back((uint16_t)i);
  }
  full_ = false;
}

static uint32_t MarkIn(const VTermScreenCell& vc) {
  if (!vc.chars[0] || vc.chars[0] == 0xFFFFFFFFu) return 0;  // (what follows is not set then)
  for (int i = 1; i < VTERM_MAX_CHARS_PER_CELL && vc.chars[i]; i++)
    if (TermLinks::IsMark(vc.chars[i])) return vc.chars[i];
  return 0;
}

void TermSession::SetLink(std::string_view uri) {
  linkMark = 0;
  for (unsigned char c : uri)
    if (c < 0x20 || c == 0x7F) return;
  linkMark = links.Intern(uri);
  if (linkMark || !links.Full()) return;
  if (linkWait > 0) {  // (looking through every cell for each link of a listing would take longer than printing it)
    linkWait--;
    return;
  }
  linkWait = 512;
  std::vector<bool> shown(links.Slots());
  for (auto& row : sb)
    for (auto& cell : row) shown[cell.link] = true;
  for (int r = 0; r < rows; r++)
    for (int c = 0; c < cols; c++) {
      VTermScreenCell vc;
      if (vterm_screen_get_cell(screen, {r, c}, &vc)) shown[links.SlotOf(MarkIn(vc))] = true;
    }
  links.Sweep(shown);
  linkMark = links.Intern(uri);
}

// ---------------------------------------------------------------- cells
static uint32_t Rgb(const VTermColor& c) { return (c.rgb.red << 16) | (c.rgb.green << 8) | c.rgb.blue; }

TCell TermSession::Convert(const VTermScreenCell& vc) const {
  TCell t;
  t.ch = vc.chars[0] == 0xFFFFFFFFu ? 0 : vc.chars[0];  // (the second half of a wide character whose first is gone)
  t.width = (uint8_t)std::max<int>(1, vc.width);
  if (vc.attrs.bold) t.attr |= A_BOLD;
  if (vc.attrs.italic) t.attr |= A_ITALIC;
  if (vc.attrs.underline) t.attr |= A_UNDER;
  if (vc.attrs.reverse) t.attr |= A_REVERSE;
  if (vc.attrs.strike) t.attr |= A_STRIKE;
  VTermColor fg = vc.fg, bg = vc.bg;
  if (VTERM_COLOR_IS_DEFAULT_FG(&fg)) t.attr |= A_DEFFG;
  if (VTERM_COLOR_IS_DEFAULT_BG(&bg)) t.attr |= A_DEFBG;
  vterm_screen_convert_color_to_rgb(screen, &fg);
  vterm_screen_convert_color_to_rgb(screen, &bg);
  t.fg = Rgb(fg);
  t.bg = Rgb(bg);
  if (uint32_t m = MarkIn(vc)) t.link = links.SlotOf(m);
  return t;
}

TCell TermSession::CellAbs(int64_t a, int col) const {
  TCell blank;
  blank.attr = A_DEFFG | A_DEFBG;
  if (a < 0) return blank;
  if (a < (int64_t)sb.size()) {
    auto& line = sb[(size_t)a];
    if (col >= (int)line.size()) return blank;
    TCell t = line[col];
    t.attr &= ~A_WRAPS;
    return t;
  }
  VTermScreenCell vc;
  VTermPos p{(int)(a - (int64_t)sb.size()), col};
  return vterm_screen_get_cell(screen, p, &vc) ? Convert(vc) : blank;
}

bool TermSession::Wraps(int64_t a) const {
  if (a < (int64_t)sb.size()) {
    auto& line = sb[(size_t)a];
    return !line.empty() && (line.back().attr & A_WRAPS);
  }
  const int next = (int)(a - (int64_t)sb.size()) + 1;
  return next < rows && vterm_state_get_lineinfo(vterm_obtain_state(vt), next)->continuation;
}

// The rows' line information has moved up already when a scroll hands over the rows: what belonged to the row below
// the last of them is now the first. (Several rows at once, CSI S: only the last one is known.) A resize hands over
// its rows, always of the main screen, before it touches anything.
bool TermSession::NextContinues() const {
  const VTermLineInfo* info = vterm_obtain_state(vt)->lineinfos[BUFIDX_PRIMARY];
  if (!info) return false;
  if (resizing) return pushed + 1 < scrolled && info[pushed + 1].continuation;
  return scrolled > 0 && pushed == scrolled - 1 && info[0].continuation;
}

// ---------------------------------------------------------------- libvterm's calls to its own screen
static TermSession* Of(void* screen) { return (TermSession*)vterm_screen_get_cbdata((VTermScreen*)screen); }

static int OnGlyph(VTermGlyphInfo* info, VTermPos pos, void* u) {
  TermSession* s = Of(u);
  if (!s->linkMark || !info->chars[0]) return s->screenCbs->putglyph(info, pos, u);
  uint32_t chars[VTERM_MAX_CHARS_PER_CELL + 1];
  int n = 0;
  while (n < VTERM_MAX_CHARS_PER_CELL - 1 && info->chars[n]) chars[n] = info->chars[n], n++;
  chars[n++] = s->linkMark;
  chars[n] = 0;
  VTermGlyphInfo with = *info;
  with.chars = chars;
  return s->screenCbs->putglyph(&with, pos, u);
}

static int OnScroll(VTermRect rect, int downward, int rightward, void* u) {
  TermSession* s = Of(u);
  s->pushed = 0;
  s->scrolled = rect.start_row == 0 && downward > 0 && rect.end_row > downward ? downward : 0;
  const int r = s->screenCbs->scrollrect(rect, downward, rightward, u);
  s->scrolled = 0;
  return r;
}

static int OnInitPen(void* u) {  // (a reset of the terminal ends the link too, and forgets the mouse without a word)
  Of(u)->linkMark = 0;
  Of(u)->mouse = VTERM_PROP_MOUSE_NONE;
  return 1;
}

// ---------------------------------------------------------------- operating system commands
wstring CleanText(std::string_view utf8, size_t most) {
  wstring in = Widen(utf8.substr(0, most * 4)), out;
  for (wchar_t c : in) {
    if (c < 0x20 || (c >= 0x7F && c < 0xA0) || c == 0x2028 || c == 0x2029) c = L' ';
    // (direction marks can make a text or an address read as another one)
    else if (c == 0x200E || c == 0x200F || c == 0x061C || (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069)) c = 0xFFFD;
    if (c == L' ' && (out.empty() || out.back() == L' ')) continue;
    out += c;
  }
  out = Trim(out);
  if (out.size() > most) {
    size_t n = most - 1;
    if (IS_HIGH_SURROGATE(out[n - 1])) n--;
    out = out.substr(0, n) + L"…";
  }
  return out;
}

static wstring Joined(const wstring& title, const wstring& body) {
  return title.empty() || body.empty() ? title + body : title + L": " + body;
}

void TermSession::Osc(int command, std::string_view s) {
  constexpr size_t kMostText = 200;
  if (command == 8) {  // <parameters> ; <address>, no address: the end of the link
    size_t semi = s.find(';');
    SetLink(semi == s.npos ? std::string_view() : s.substr(semi + 1));
    return;
  }
  if (command == 9) {
    // ConEmu's commands share the number: 9;4;1;50 is progress, 9;9;<dir> the current folder. Not messages.
    size_t n = 0;
    while (n < s.size() && s[n] >= '0' && s[n] <= '9') n++;
    if (s.empty() || (n && n <= 2 && (n == s.size() || s[n] == ';'))) return;
    note = CleanText(s, kMostText);
    return;
  }
  if (command == 777) {  // notify ; <title> ; <text>
    if (!s.starts_with("notify;")) return;
    s.remove_prefix(7);
    size_t semi = s.find(';');
    note = semi == s.npos ? CleanText(s, kMostText)
                          : Joined(CleanText(s.substr(0, semi), 80), CleanText(s.substr(semi + 1), kMostText));
    return;
  }
  // 99 (kitty): key=value:key=value ; <payload>. Its plain part: title and body, whole or in pieces.
  size_t semi = s.find(';');
  if (semi == s.npos) return;
  std::string_view meta = s.substr(0, semi), text = s.substr(semi + 1), id, part = "title";
  bool done = true, base64 = false;
  while (!meta.empty()) {
    size_t colon = meta.find(':');
    std::string_view kv = meta.substr(0, colon);
    meta = colon == meta.npos ? std::string_view() : meta.substr(colon + 1);
    if (kv.size() < 2 || kv[1] != '=') continue;
    std::string_view v = kv.substr(2);
    if (kv[0] == 'i') id = v;
    else if (kv[0] == 'd') done = v != "0";
    else if (kv[0] == 'p') part = v;
    else if (kv[0] == 'e') base64 = v == "1";
  }
  if (part != "title" && part != "body") return;  // (icons, buttons, questions about what is supported)
  if (id != kittyId) kittyTitle.clear(), kittyBody.clear();
  kittyId = id.substr(0, 64);
  string& to = part == "title" ? kittyTitle : kittyBody;
  if (!base64 && to.size() + text.size() <= 2048) to += text;
  if (!done) return;
  note = Joined(CleanText(kittyTitle, 80), CleanText(kittyBody, kMostText));
  kittyId.clear(), kittyTitle.clear(), kittyBody.clear();
}

static int OnOsc(int command, VTermStringFragment frag, void* u) {
  if (command != 8 && command != 9 && command != 99 && command != 777) return 0;
  auto* s = (TermSession*)u;
  if (frag.initial) s->osc.clear(), s->oscBad = false;
  constexpr size_t kMost = 4096;  // (a program that never ends its string must not fill the memory)
  if (s->osc.size() + frag.len > kMost) s->oscBad = true, s->osc.clear();
  if (!s->oscBad) s->osc.append(frag.str, frag.len);
  if (!frag.final) return 1;
  if (!s->oscBad) s->Osc(command, s->osc);
  else if (command == 8) s->linkMark = 0;  // (not what was linked before)
  s->osc = string();
  return 1;
}
static const VTermStateFallbacks kFallbacks = {nullptr, nullptr, OnOsc, nullptr, nullptr, nullptr, nullptr};

void TermSession::HookVt() {
  VTermState* st = vterm_obtain_state(vt);
  screenCbs = st->callbacks;
  stateCbs = *screenCbs;
  stateCbs.putglyph = OnGlyph;
  stateCbs.scrollrect = OnScroll;
  stateCbs.initpen = OnInitPen;
  vterm_state_set_callbacks(st, &stateCbs, vterm_state_get_cbdata(st));
  vterm_screen_set_unrecognised_fallbacks(screen, &kFallbacks, this);
}
