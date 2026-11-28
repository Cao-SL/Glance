// Command registry shared by the command palette, menus and keyboard shortcuts.

export interface Command {
  id: string;
  title: string;
  key?: string; // e.g. "Ctrl+Shift+P" or chord "Ctrl+K V"
  run: () => unknown;
  when?: () => boolean;
  /** Also fires while the terminal has focus. */
  global?: boolean;
  /** Hidden from the command palette. */
  hidden?: boolean;
}

const commands = new Map<string, Command>();

export function register(...cmds: Command[]) {
  for (const c of cmds) commands.set(c.id, c);
}
export const allCommands = () => [...commands.values()].filter((c) => !c.hidden);
export function run(id: string) {
  const c = commands.get(id);
  if (c && (!c.when || c.when())) return c.run();
}

const CODE_KEYS: Record<string, string> = {
  Backquote: '`',
  Backslash: '\\',
  Equal: '=',
  Minus: '-',
  BracketLeft: '[',
  BracketRight: ']',
  Comma: ',',
  Period: '.',
  Slash: '/',
  Semicolon: ';',
  Quote: "'",
  NumpadAdd: '=',
  NumpadSubtract: '-',
};

export function eventToKey(e: KeyboardEvent): string {
  let k: string;
  if (e.code.startsWith('Key')) k = e.code.slice(3);
  else if (e.code.startsWith('Digit')) k = e.code.slice(5);
  else if (CODE_KEYS[e.code]) k = CODE_KEYS[e.code];
  else k = e.key.length === 1 ? e.key.toUpperCase() : e.key;
  const mods = [];
  if (e.ctrlKey || e.metaKey) mods.push('Ctrl');
  if (e.shiftKey) mods.push('Shift');
  if (e.altKey) mods.push('Alt');
  return [...mods, k].join('+');
}

let chord: string | null = null;
let chordTimer: number | undefined;

/** Global keydown handler (capture phase). Returns true if handled. */
export function handleKey(e: KeyboardEvent, inTerminal: boolean): boolean {
  if (['Control', 'Shift', 'Alt', 'Meta'].includes(e.key)) return false;
  const key = eventToKey(e);
  const full = chord ? `${chord} ${key}` : key;
  const candidates = [...commands.values()].filter((c) => c.key && (!inTerminal || c.global));
  const exact = candidates.find((c) => c.key === full && (!c.when || c.when()));
  if (exact) {
    chord = null;
    e.preventDefault();
    e.stopPropagation();
    exact.run();
    return true;
  }
  if (!chord && candidates.some((c) => c.key!.startsWith(full + ' '))) {
    chord = full;
    clearTimeout(chordTimer);
    chordTimer = window.setTimeout(() => (chord = null), 1500);
    e.preventDefault();
    e.stopPropagation();
    return true;
  }
  chord = null;
  return false;
}
