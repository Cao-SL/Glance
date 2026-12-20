#include "commands.h"

#include "pane.h"

namespace cmds {
static std::vector<std::unique_ptr<Command>> s_cmds;
static std::vector<Command::Stroke> s_pending;
static uint64_t s_pendingAt;

static UINT ParseKey(const wstring& k) {
  wstring u = Lower(k);
  if (u.size() == 1) {
    wchar_t c = u[0];
    if (c >= L'a' && c <= L'z') return c - L'a' + 'A';
    if (c >= L'0' && c <= L'9') return c;
    switch (c) {
      case L'`': return VK_OEM_3;
      case L'-': return VK_OEM_MINUS;
      case L'=': return VK_OEM_PLUS;
      case L'[': return VK_OEM_4;
      case L']': return VK_OEM_6;
      case L'\\': return VK_OEM_5;
      case L';': return VK_OEM_1;
      case L'\'': return VK_OEM_7;
      case L',': return VK_OEM_COMMA;
      case L'.': return VK_OEM_PERIOD;
      case L'/': return VK_OEM_2;
    }
  }
  if (u.size() >= 2 && u[0] == L'f' && iswdigit(u[1])) return VK_F1 + _wtoi(u.c_str() + 1) - 1;
  static const std::pair<const wchar_t*, UINT> names[] = {
      {L"tab", VK_TAB},       {L"enter", VK_RETURN},   {L"esc", VK_ESCAPE},  {L"escape", VK_ESCAPE},
      {L"space", VK_SPACE},   {L"pageup", VK_PRIOR},   {L"pagedown", VK_NEXT}, {L"home", VK_HOME},
      {L"end", VK_END},       {L"up", VK_UP},          {L"down", VK_DOWN},   {L"left", VK_LEFT},
      {L"right", VK_RIGHT},   {L"delete", VK_DELETE},  {L"backspace", VK_BACK}, {L"insert", VK_INSERT},
  };
  for (auto& [n, vk] : names)
    if (u == n) return vk;
  return 0;
}

static std::vector<Command::Stroke> ParseKeys(const wstring& keys) {
  std::vector<Command::Stroke> r;
  for (auto& part : Split(keys, L' ')) {
    if (part.empty()) continue;
    Command::Stroke s;
    wstring rest = part;
    for (;;) {
      size_t p = rest.find(L'+', 1);
      if (p == wstring::npos) break;
      wstring m = Lower(rest.substr(0, p));
      if (m == L"ctrl") s.mods |= MOD_CTRL_;
      else if (m == L"shift") s.mods |= MOD_SHIFT_;
      else if (m == L"alt") s.mods |= MOD_ALT_;
      rest = rest.substr(p + 1);
    }
    s.vk = ParseKey(rest);
    if (s.vk) r.push_back(s);
  }
  return r;
}

Command& Add(const wstring& id, const wstring& title, const wstring& keys, std::function<void()> run,
             std::function<bool()> when, bool global) {
  auto c = std::make_unique<Command>();
  c->id = id;
  c->title = title;
  c->keys = keys;
  c->run = std::move(run);
  c->when = std::move(when);
  c->global = global;
  c->strokes = ParseKeys(keys);
  s_cmds.push_back(std::move(c));
  return *s_cmds.back();
}

void Rebind(const wstring& id, const wstring& keys) {
  if (Command* c = Find(id)) {
    c->keys = keys;
    c->strokes = ParseKeys(keys);
  }
}

Command* Find(const wstring& id) {
  for (auto& c : s_cmds)
    if (c->id == id) return c.get();
  return nullptr;
}

static void Invoke(Command& c) {
  if (!onRun) return c.run();
  onRun(c, true);
  ScopeExit done{[&] { onRun(c, false); }};
  c.run();
}

bool Run(const wstring& id) {
  Command* c = Find(id);
  if (!c || !c->run || (c->when && !c->when())) return false;
  Invoke(*c);
  return true;
}

const std::vector<std::unique_ptr<Command>>& All() { return s_cmds; }

bool ChordPending() { return !s_pending.empty() && NowMs() - s_pendingAt < 3000; }

bool HandleKey(UINT vk, unsigned mods, bool terminalFocus) {
  if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN) return false;
  if (!ChordPending()) s_pending.clear();
  std::vector<Command::Stroke> seq = s_pending;
  seq.push_back({vk, mods});
  bool prefix = false;
  for (auto& c : s_cmds) {
    if (c->strokes.empty() || c->strokes.size() < seq.size()) continue;
    if (terminalFocus && !c->global) continue;
    bool match = true;
    for (size_t i = 0; i < seq.size() && match; i++)
      match = c->strokes[i].vk == seq[i].vk && c->strokes[i].mods == seq[i].mods;
    if (!match) continue;
    if (c->strokes.size() == seq.size()) {
      if (c->when && !c->when()) continue;
      s_pending.clear();
      Invoke(*c);
      return true;
    }
    prefix = true;
  }
  if (prefix) {
    s_pending = seq;
    s_pendingAt = NowMs();
    return true;
  }
  bool hadPending = !s_pending.empty();
  s_pending.clear();
  return hadPending;  // swallow the unmatched second stroke of a chord
}

wstring StrokeText(UINT vk, unsigned mods) {
  wstring s;
  if (mods & MOD_CTRL_) s += L"Ctrl+";
  if (mods & MOD_SHIFT_) s += L"Shift+";
  if (mods & MOD_ALT_) s += L"Alt+";
  wchar_t name[64] = {};
  UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
  GetKeyNameTextW(sc << 16, name, 64);
  return s + name;
}
}  // namespace cmds
