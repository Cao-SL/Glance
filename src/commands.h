// Command registry and keybinding dispatch (supports chords such as "Ctrl+K V").
#pragma once
#include "base.h"

struct Command {
  wstring id, title, keys;  // keys as display text, e.g. "Ctrl+Shift+P"
  std::function<void()> run;
  std::function<bool()> when;  // null = always enabled
  bool global = false;         // also active while the terminal has focus
  bool palette = true;         // listed in the command palette
  // parsed key strokes
  struct Stroke {
    UINT vk = 0;
    unsigned mods = 0;
  };
  std::vector<Stroke> strokes;
};

namespace cmds {
Command& Add(const wstring& id, const wstring& title, const wstring& keys, std::function<void()> run,
             std::function<bool()> when = nullptr, bool global = false);
bool Run(const wstring& id);
Command* Find(const wstring& id);
const std::vector<std::unique_ptr<Command>>& All();
// Returns true if the key was consumed. terminalFocus limits matching to global commands.
bool HandleKey(UINT vk, unsigned mods, bool terminalFocus);
bool ChordPending();
void Rebind(const wstring& id, const wstring& keys);  // "" removes the binding
wstring StrokeText(UINT vk, unsigned mods);
// Observer of every command run through Run / HandleKey (keyboard macros, macro.h): called with begin = true just
// before the command runs and with false right after it.
inline std::function<void(const Command&, bool begin)> onRun;
}  // namespace cmds
