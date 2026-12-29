// The editor's side of the language service (lang/service.h) where it is more than a question and its answer:
// colouring identifiers by what they mean, and the parameter hint.
#include "editor.h"
#include "lang/service.h"
#include "languages.h"
#include "macro.h"
#include "paramhint.h"
#include "settings.h"
#include "symbols.h"
#include "workbench.h"

namespace {
constexpr int kIndSem = 11;  // (editor.cpp) 11..15: function, type, variable, property, constant
constexpr int kGuessed = 1, kMeant = 2;  // the indicators' values: coloured by the name alone, by what it means
constexpr sptr_t kLangLimit = 4 << 20;   // (editor.cpp's kSymsLimit)

bool IdByte(char c) { return isalnum((unsigned char)c) || c == '_' || c == '$' || (unsigned char)c >= 0x80; }
bool ByMeaning(const Doc* d) {
  return d && lang::service::Handles(d->lang, d->path) && settings::GetBool(L"editor", L"semanticHighlighting", true);
}
bool Alive(const EditorGroup* g) {
  for (int i = 0; i < g_wb->GroupCount(); i++)
    if (g_wb->Group(i) == g) return true;
  return false;
}
const wchar_t* const kTones[] = {L"none", L"function", L"type", L"variable", L"property", L"constant"};
}  // namespace

struct EditorGroup::LangUi {
  // the range that was asked about last
  const Doc* doc = nullptr;
  uint64_t version = 0;
  sptr_t from = 0, to = 0;
  bool done = false;  // everything in it is told
  int again = 0;      // times it went on where the time was up
  int paints = 0, changed = 0;  // test hook: updates, and ranges whose colour was changed by them
  // the parameter hint
  std::shared_ptr<const lang::signature::Help> help;
  int index = -1;
  bool chosen = false;   // by the arrows
  bool pending = false;  // asked
  int retries = 0;
  struct Shown {  // the overloads shown for the calls around, for when the caret is back there
    uint32_t callee;
    string before;
    int index;
    bool chosen;
  };
  std::vector<Shown> outer;
};
EditorGroup::LangUi& EditorGroup::Lu() {
  if (!lu_) lu_ = std::make_shared<LangUi>();
  return *lu_;
}
void EditorGroup::LangGone() {
  lang::service::StopTones(this);
  asking_ = false;
  if (lu_) lu_->doc = nullptr;
  SigClose();
}

// ---------------------------------------------------------------- colouring by meaning
// `text` / `styles`: the bytes from `from` on; `spans`: what the names look like. The colours in place are only
// touched where they are to change: a name that was coloured by its meaning keeps that until the new version of the
// text has been looked at.
void EditorGroup::ApplySemantic(sptr_t from, const string& text, const std::vector<unsigned char>& styles,
                                const std::vector<sym::SemSpan>& spans, sptr_t seenFrom, sptr_t seenTo) {
  Doc* d = attached_;
  LangUi& lu = Lu();
  const sptr_t n = (sptr_t)text.size(), to = from + n;
  const bool on = ByMeaning(d);
  constexpr uint8_t kSure = 8;
  std::vector<uint8_t> cur(n), base(n);
  for (int k = 0; k < 5; k++)
    for (sptr_t p = from; p < to;) {
      const int v = (int)sci(SCI_INDICATORVALUEAT, kIndSem + k, p);
      const sptr_t e = sci(SCI_INDICATOREND, kIndSem + k, p);
      if (v) std::fill(cur.begin() + (p - from), cur.begin() + (std::min(std::max(e, p + 1), to) - from), (uint8_t)((k + 1) | (v == kMeant ? kSure : 0)));
      if (e <= p) break;
      p = e;
    }
  auto set = [&](std::vector<uint8_t>& to_, sptr_t a, sptr_t b, uint8_t v) {
    a = std::max(a, from) - from, b = std::min(b, to) - from;
    if (a < b) std::fill(to_.begin() + a, to_.begin() + b, v);
  };
  for (auto& s : spans)
    if (int k = (int)s.sem; k >= 1 && k <= 5) set(base, s.pos, s.pos + s.len, (uint8_t)k);
  std::vector<uint8_t> want = base;
  if (on) {
    auto name = [&](sptr_t a, sptr_t b) {  // [a, b) is a whole identifier, in code
      if (a < 0 || b > n || a >= b || (a && IdByte(text[a - 1])) || (b < n && IdByte(text[b]))) return false;
      for (sptr_t i = a; i < b; i++)
        if (!IdByte(text[i]) || !identStyles_[styles[i]]) return false;
      return true;
    };
    for (sptr_t i = 0; i < n;) {
      sptr_t e = i + 1;
      if (cur[i] & kSure) {
        while (e < n && cur[e] == cur[i]) e++;
        if (name(i, e)) std::fill(want.begin() + i, want.begin() + e, cur[i]);
      }
      i = e;
    }
    std::vector<lang::classify::Word> words;
    lang::service::Tones(d->path, d->version, (uint32_t)from, (uint32_t)to, words);
    for (auto& w : words) {
      const sptr_t a = (sptr_t)w.pos - from, b = a + w.len;
      if (w.open || !name(a, b)) continue;
      if (w.tone != lang::classify::Tone::None) std::fill(want.begin() + a, want.begin() + b, (uint8_t)((int)w.tone | kSure));
      else std::copy(base.begin() + a, base.begin() + b, want.begin() + a);  // (it could not be told: its name's colour)
    }
  }
  lu.paints++;
  for (sptr_t i = 0; i < n;) {
    sptr_t e = i + 1;
    while (e < n && cur[e] == cur[i] && want[e] == want[i]) e++;
    if (cur[i] != want[i]) {
      const int was = cur[i] & 7, is = want[i] & 7;
      if (was != is) lu.changed++;
      if (was && was != is) {
        sci(SCI_SETINDICATORCURRENT, kIndSem + was - 1);
        sci(SCI_INDICATORCLEARRANGE, from + i, e - i);
      }
      if (is) {
        sci(SCI_SETINDICATORCURRENT, kIndSem + is - 1);
        sci(SCI_SETINDICATORVALUE, want[i] & kSure ? kMeant : kGuessed);
        sci(SCI_INDICATORFILLRANGE, from + i, e - i);
      }
    }
    i = e;
  }
  if (!on || !d) return;
  // Ask about what is in sight, once for a text and a range: nothing is asked again while nobody types or scrolls.
  if (lu.doc == d && lu.version == d->version && from >= lu.from && to <= lu.to && (lu.done || asking_)) return;
  if (askHeld_) return;  // (called by an answer)
  const sptr_t lines = sci(SCI_GETLINECOUNT), more = 40;
  const sptr_t l0 = std::max<sptr_t>(0, sci(SCI_LINEFROMPOSITION, from) - more), l1 = std::min(lines - 1, sci(SCI_LINEFROMPOSITION, to) + more);
  if (lu.doc != d || lu.version != d->version || from < lu.from || to > lu.to) lu.again = 0;
  lu.doc = d, lu.version = d->version, lu.done = false;
  lu.from = sci(SCI_POSITIONFROMLINE, l0), lu.to = sci(SCI_GETLINEENDPOSITION, l1);
  asking_ = true;
  lang::service::AskTones(this, [] { return g_wb->LangDocs(); }, d->path, (uint32_t)lu.from, (uint32_t)lu.to, (uint32_t)seenFrom, (uint32_t)seenTo,
                          [this, d, version = d->version](bool last, bool complete) {
                            if (!Alive(this)) return;
                            if (last) asking_ = false;
                            if (attached_ != d || d->version != version) return;
                            if (last) Lu().done = complete;
                            askHeld_ = true;
                            UpdateSemantic();
                            askHeld_ = false;
                            if (last && !complete && Lu().again++ < 3) RefreshSemantic();  // (a library took its time to load)
                          });
}

// ---------------------------------------------------------------- the parameter hint
bool EditorGroup::SigOpen() const { return lu_ && lu_->help != nullptr; }

void EditorGroup::SigClose() {
  if (!lu_) return;
  if (lu_->pending) lang::service::StopSignature();
  lu_->pending = false, lu_->help = nullptr, lu_->index = -1, lu_->chosen = false, lu_->outer.clear();
  if (ParamHint::Get().IsOpen(this)) ParamHint::Get().Close();
}

void EditorGroup::SigTrigger(bool manual) {
  Doc* d = attached_;
  if (!d || d != Current() || d->kind != DocKind::Text || !lang::service::Handles(d->lang, d->path)) return;
  if (sci(SCI_GETSELECTIONS) > 1 || sci(SCI_GETLENGTH) > kLangLimit) return SigClose();
  if (!manual && (macro::Playing() || !settings::GetBool(L"editor", L"parameterHints", true))) return;
  LangUi& lu = Lu();
  lu.pending = true;
  lang::service::SignatureHelp([] { return g_wb->LangDocs(); }, d->path, (uint32_t)sci(SCI_GETCURRENTPOS), manual,
                               [this, d, manual](std::shared_ptr<const lang::signature::Help> help, bool stale) {
                                 if (!Alive(this)) return;
                                 LangUi& lu = Lu();
                                 lu.pending = false;
                                 if (attached_ != d) return;
                                 if (stale) {  // typed on meanwhile: from where the caret is now
                                   if (lu.retries++ < 20) return SigTrigger(manual);
                                   return SigClose();
                                 }
                                 lu.retries = 0;
                                 if (help && lu.help && lu.help->callee == help->callee && lu.help->before == help->before) {
                                   if (lu.chosen) help = lu.help;  // (the overload somebody picked stays)
                                   else lu.index = -1;
                                 } else if (help) {
                                   lu.index = -1, lu.chosen = false;
                                   for (auto& o : lu.outer)
                                     if (o.callee == help->callee && o.before == help->before && o.index < (int)help->all.size()) lu.index = o.index, lu.chosen = o.chosen;
                                 }
                                 if (help) lu.help = std::move(help);  // else: none here; what is open may still hold
                                 SigUpdate(true);
                               });
}

// The caret moved or the text changed: another parameter, another call, or none.
void EditorGroup::SigUpdate(bool answered) {
  if (!SigOpen()) return;
  LangUi& lu = Lu();
  const auto& h = *lu.help;
  const sptr_t pos = sci(SCI_GETCURRENTPOS);
  if (sci(SCI_GETSELECTIONS) > 1 || sci(SCI_GETSELECTIONEMPTY) == 0) return SigClose();
  const bool here = pos > (sptr_t)h.open && pos - h.open < 60000 && sci.Text(h.callee, h.open + 1) == h.before &&
                    sci(SCI_LINEFROMPOSITION, pos) - sci(SCI_LINEFROMPOSITION, h.open) < 60;
  lang::signature::Place p;
  if (here) p = lang::signature::PlaceIn(lang::signature::FamOf(lang::FrontendFor(attached_->lang)), sci.Text(h.open + 1, pos));
  if (!p.inside) {
    if (answered) return SigClose();  // (no more of this: it would ask forever)
    std::erase_if(lu.outer, [&](auto& o) { return o.callee == h.callee; });
    if (lu.outer.size() > 8) lu.outer.erase(lu.outer.begin());
    lu.outer.push_back({h.callee, h.before, lu.index, lu.chosen});
    return SigTrigger(false);         // the call around this one, one inside of it, or none: the answer closes it
  }
  lu.index = lang::signature::Choose(h, p, lu.index, lu.chosen);
  const auto& s = h.all[lu.index];
  const int k = lang::signature::ParamFor(s, p);
  ParamHint::View v;
  v.label = Widen(s.label), v.doc = Widen(s.doc);
  v.index = lu.index, v.count = (int)h.all.size();
  if (k >= 0) {
    const auto& x = s.params[k];
    v.from = (int)Widen(std::string_view(s.label).substr(0, x.pos)).size();
    v.len = (int)Widen(std::string_view(s.label).substr(x.pos, x.len)).size();
    v.param = Widen(x.name), v.paramDoc = Widen(x.doc);
  }
  int x, top, bottom;
  RECT area;
  if (!SigPlaceAt(x, top, bottom, area)) return SigClose();
  if (sci(SCI_CALLTIPACTIVE)) sci(SCI_CALLTIPCANCEL);
  ParamHint& hint = ParamHint::Get();
  hint.Open(this, std::move(v), x, top, bottom, area);
  hint.onSwitch = [this](int dir) {
    if (Alive(this)) SigSwitch(dir);
  };
}

bool EditorGroup::SigPlaceAt(int& x, int& top, int& bottom, RECT& area) const {
  const sptr_t pos = sci(SCI_GETCURRENTPOS), line = sci(SCI_LINEFROMPOSITION, pos);
  sptr_t at = lu_->help->callee;
  if (sci(SCI_LINEFROMPOSITION, at) != line) at = std::min(pos, (sptr_t)sci(SCI_GETLINEINDENTPOSITION, line));
  POINT p{(int)sci(SCI_POINTXFROMPOSITION, 0, at), (int)sci(SCI_POINTYFROMPOSITION, 0, pos)};
  RECT rc;
  GetClientRect(sci.hwnd, &rc);
  const int h = (int)sci(SCI_TEXTHEIGHT, line);
  if (p.y + h <= 0 || p.y >= rc.bottom) return false;  // scrolled away
  p.x = std::max<LONG>(p.x, 0);
  MapWindowPoints(sci.hwnd, g_mainHwnd, &p, 1);
  x = p.x, top = p.y, bottom = p.y + h;
  GetClientRect(g_mainHwnd, &area);
  RECT mine;
  GetWindowRect(hwnd, &mine);
  MapWindowPoints(nullptr, g_mainHwnd, (POINT*)&mine, 2);
  area.top = mine.top;
  if (sci(SCI_AUTOCACTIVE)) {  // the completion list, when it had to go above the line: over it
    struct Find {
      RECT rc{};
      bool any = false;
    } list;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND w, LPARAM l) -> BOOL {
      wchar_t cls[16];
      if (!IsWindowVisible(w) || !GetClassNameW(w, cls, 16) || wcscmp(cls, L"ListBoxX")) return TRUE;
      auto* f = (Find*)l;
      GetWindowRect(w, &f->rc);
      f->any = true;
      return FALSE;
    }, (LPARAM)&list);
    MapWindowPoints(nullptr, g_mainHwnd, (POINT*)&list.rc, 2);
    if (list.any && list.rc.top < top) top = list.rc.top;
    else if (list.any) bottom = std::max(bottom, (int)list.rc.bottom);
  }
  return true;
}

void EditorGroup::SigMoved() {
  if (!SigOpen()) return;
  int x, top, bottom;
  RECT area;
  if (SigPlaceAt(x, top, bottom, area)) ParamHint::Get().MoveTo(x, top, bottom, area);
  else SigClose();
}

void EditorGroup::SigSwitch(int dir) {
  if (!SigOpen()) return;
  LangUi& lu = Lu();
  const int n = (int)lu.help->all.size();
  if (n < 2) return;
  lu.index = (lu.index + dir + n) % n, lu.chosen = true;
  SigUpdate();
}

bool EditorGroup::SigKey(UINT vk, unsigned mods) {
  if (!SigOpen() || mods || sci(SCI_AUTOCACTIVE)) return false;
  if (vk == VK_ESCAPE) return SigClose(), true;
  if ((vk == VK_UP || vk == VK_DOWN) && Lu().help->all.size() > 1) return SigSwitch(vk == VK_UP ? -1 : 1), true;
  return false;
}

// ---------------------------------------------------------------- test hooks
// tones <line>         the identifiers of a line with their colours: "name:function" by its name, "name:function*" by
//                      what it means
// tones state          the last range asked about, how many updates there were and how many colours they changed
// sig [state]          the parameter hint: "open 1/2 label | active=... | ..." or "closed"
// sig show|up|down|esc|off
wstring EditorGroup::LangRemote(const wstring& op, const wstring& arg) {
  Doc* d = attached_;
  if (!d) return L"error: no text document";
  if (op == L"tones") {
    if (arg == L"state")
      return Format(L"asked=%d-%d done=%d asking=%d paints=%d changed=%d | ", (int)sci(SCI_LINEFROMPOSITION, Lu().from) + 1, (int)sci(SCI_LINEFROMPOSITION, Lu().to) + 1,
                    Lu().done ? 1 : 0, asking_ ? 1 : 0, Lu().paints, Lu().changed) + lang::service::TonesState();
    const int line = _wtoi(arg.c_str()) - 1;
    if (line < 0 || line >= (int)sci(SCI_GETLINECOUNT)) return L"error: tones <line> | state";
    const sptr_t a = sci(SCI_POSITIONFROMLINE, line), b = sci(SCI_GETLINEENDPOSITION, line);
    const string text = sci.Text(a, b);
    wstring s;
    for (size_t i = 0; i < text.size();) {
      if (!IdByte(text[i])) {
        i++;
        continue;
      }
      size_t e = i;
      while (e < text.size() && IdByte(text[e])) e++;
      for (int k = 0; k < 5; k++)
        if (const int v = (int)sci(SCI_INDICATORVALUEAT, kIndSem + k, a + i))
          s += (s.empty() ? L"" : L" ") + Widen(text.substr(i, e - i)) + L":" + kTones[k + 1] + (v == kMeant ? L"*" : L"");
      i = e;
    }
    return s.empty() ? L"none" : s;
  }
  if (arg == L"show") return SigTrigger(true), L"ok";
  if (arg == L"up" || arg == L"down" || arg == L"esc") return SigKey(arg == L"up" ? VK_UP : arg == L"down" ? VK_DOWN : VK_ESCAPE, 0) ? L"ok" : L"passed";
  if (arg == L"off") return SigClose(), L"ok";
  return ParamHint::Get().IsOpen(this) ? ParamHint::Get().State() : Lu().pending ? L"pending" : L"closed";
}
