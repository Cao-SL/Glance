import type { FitAddon } from '@xterm/addon-fit';
import type { Terminal } from '@xterm/xterm';
import { api, Channel, PtyEvent, Shell } from '../api';
import { bus } from '../core/bus';
import { settings, setSetting } from '../core/settings';
import { debounce, h, icon } from '../core/util';
import { workspace } from '../core/workspace';
import { activeTab } from '../editor/editors';
import { showError, showMenu } from '../ui/overlays';

interface Term {
  id: number;
  name: string;
  term: Terminal;
  fit: FitAddon;
  el: HTMLElement;
  exited: boolean;
}

let panel: HTMLElement;
let tabsEl: HTMLElement;
let host: HTMLElement;
const terms: Term[] = [];
let active: Term | null = null;
let shells: Shell[] | null = null;
let onToggle: (open: boolean) => void = () => {};

function cssVar(name: string) {
  return getComputedStyle(document.documentElement).getPropertyValue(name).trim();
}

function theme() {
  const dark = settings.theme === 'dark';
  return {
    background: cssVar('--editor-bg'),
    foreground: dark ? '#cccccc' : '#3b3b3b',
    cursor: dark ? '#aeafad' : '#000000',
    selectionBackground: dark ? '#264f78' : '#add6ff',
    black: dark ? '#000000' : '#000000',
    red: dark ? '#cd3131' : '#cd3131',
    green: dark ? '#0dbc79' : '#00bc00',
    yellow: dark ? '#e5e510' : '#949800',
    blue: dark ? '#2472c8' : '#0451a5',
    magenta: dark ? '#bc3fbc' : '#bc05bc',
    cyan: dark ? '#11a8cd' : '#0598bc',
    white: dark ? '#e5e5e5' : '#555555',
    brightBlack: '#666666',
    brightRed: dark ? '#f14c4c' : '#cd3131',
    brightGreen: dark ? '#23d18b' : '#14ce14',
    brightYellow: dark ? '#f5f543' : '#b5ba00',
    brightBlue: dark ? '#3b8eea' : '#0451a5',
    brightMagenta: dark ? '#d670d6' : '#bc05bc',
    brightCyan: dark ? '#29b8db' : '#0598bc',
    brightWhite: dark ? '#e5e5e5' : '#a5a5a5',
  };
}

export function createPanel(toggleCb: (open: boolean) => void): HTMLElement {
  onToggle = toggleCb;
  tabsEl = h('div', { class: 'term-tabs' });
  host = h('div', { class: 'term-host' });
  const addBtn = h('button', { class: 'icon-btn', title: '新建终端 (Ctrl+Shift+`)', onclick: () => newTerminal() }, icon('add'));
  const shellBtn = h('button', { class: 'icon-btn', title: '选择 Shell' }, icon('chevron-down'));
  shellBtn.addEventListener('click', async (e) => {
    const r = (e.currentTarget as HTMLElement).getBoundingClientRect();
    const list = await getShells();
    showMenu(r.left, r.bottom + 2, [
      ...list.map((s) => ({ label: s.name + (settings.defaultShell === s.id ? '  (默认)' : ''), run: () => newTerminal(undefined, s) })),
      '-',
      ...list.map((s) => ({ label: `设为默认：${s.name}`, run: () => setSetting('defaultShell', s.id) })),
    ]);
  });
  panel = h(
    'div',
    { class: 'panel hidden' },
    h(
      'div',
      { class: 'panel-head' },
      h('span', { class: 'ptitle' }, '终端'),
      tabsEl,
      addBtn,
      shellBtn,
      h('button', { class: 'icon-btn', title: '终止终端', onclick: () => active && killTerm(active) }, icon('trash')),
      h('button', { class: 'icon-btn', title: '关闭面板 (Ctrl+J)', onclick: () => togglePanel(false) }, icon('close')),
    ),
    host,
  );
  const refit = debounce(() => fitActive(), 50);
  new ResizeObserver(refit).observe(host);
  bus.on('settings-changed', (k) => {
    // Next frame: data-theme (and thus --editor-bg) is applied by another listener after this one.
    if (k === 'theme') requestAnimationFrame(() => { for (const t of terms) t.term.options.theme = theme(); });
    if (k === 'fontSize') for (const t of terms) t.term.options.fontSize = Math.max(11, settings.fontSize - 1);
  });
  return panel;
}

export const isPanelOpen = () => !panel.classList.contains('hidden');

export function togglePanel(open = !isPanelOpen()) {
  panel.classList.toggle('hidden', !open);
  onToggle(open);
  if (open) {
    if (!terms.length) newTerminal();
    else requestAnimationFrame(() => {
      fitActive();
      active?.term.focus();
    });
  } else {
    // Return focus to the editor.
    activeTab()?.focus();
  }
}

/** Ctrl+` : open + focus terminal, or hide if the terminal already has focus. */
export function toggleTerminalFocus() {
  if (isPanelOpen() && panel.contains(document.activeElement)) togglePanel(false);
  else {
    togglePanel(true);
    requestAnimationFrame(() => active?.term.focus());
  }
}

async function getShells() {
  if (!shells) shells = await api.ptyShells().catch(() => []);
  return shells;
}

function fitActive() {
  if (!active || !isPanelOpen()) return;
  try {
    active.fit.fit();
  } catch {
    /* not visible */
  }
}

export async function newTerminal(cwd?: string, shell?: Shell) {
  if (!isPanelOpen()) {
    panel.classList.remove('hidden');
    onToggle(true);
  }
  const list = await getShells();
  const sh = shell ?? list.find((s) => s.id === settings.defaultShell) ?? list[0];
  if (!sh) return showError('没有可用的 Shell');
  const [{ Terminal }, { FitAddon }] = await Promise.all([
    import('@xterm/xterm'),
    import('@xterm/addon-fit'),
    import('@xterm/xterm/css/xterm.css'),
  ]);
  const term = new Terminal({
    fontFamily: getComputedStyle(document.documentElement).getPropertyValue('--mono-font'),
    fontSize: Math.max(11, settings.fontSize - 1),
    lineHeight: 1.2,
    cursorBlink: true,
    allowProposedApi: true,
    scrollback: 5000,
    theme: theme(),
  });
  const fit = new FitAddon();
  term.loadAddon(fit);
  const el = h('div');
  host.append(el);
  term.open(el);
  try {
    const { WebglAddon } = await import('@xterm/addon-webgl');
    const gl = new WebglAddon();
    gl.onContextLoss(() => gl.dispose());
    term.loadAddon(gl);
  } catch {
    /* DOM renderer fallback */
  }
  try {
    fit.fit();
  } catch {
    /* ignore */
  }

  const t: Term = { id: 0, name: sh.name, term, fit, el, exited: false };
  const ch = new Channel<PtyEvent>();
  ch.onmessage = (ev) => {
    if (ev.type === 'data') term.write(ev.data);
    else {
      t.exited = true;
      term.write('\r\n\x1b[90m[进程已退出，按任意键关闭]\x1b[0m\r\n');
      renderTabs();
    }
  };
  try {
    t.id = await api.ptySpawn(sh.path, sh.args, cwd ?? workspace.root ?? undefined, term.cols, term.rows, ch);
  } catch (e) {
    term.dispose();
    el.remove();
    return showError(e, '无法启动终端：');
  }
  term.onData((d) => {
    if (t.exited) killTerm(t);
    else api.ptyWrite(t.id, d).catch(() => {});
  });
  term.onResize(({ cols, rows }) => api.ptyResize(t.id, cols, rows).catch(() => {}));
  term.onTitleChange((title) => {
    t.name = title.split(/[\\/]/).pop() || sh.name;
    renderTabs();
  });
  // Windows Terminal style copy/paste and app shortcut passthrough.
  term.attachCustomKeyEventHandler((e) => {
    if (e.type !== 'keydown') return true;
    if (e.ctrlKey && e.key === 'c' && term.hasSelection()) {
      navigator.clipboard.writeText(term.getSelection());
      term.clearSelection();
      return false;
    }
    if (e.ctrlKey && (e.key === 'v' || (e.shiftKey && e.key === 'V'))) {
      navigator.clipboard.readText().then((txt) => void (txt && api.ptyWrite(t.id, txt)));
      e.preventDefault();
      return false;
    }
    return true;
  });
  el.addEventListener('contextmenu', (e) => {
    e.preventDefault();
    if (term.hasSelection()) {
      navigator.clipboard.writeText(term.getSelection());
      term.clearSelection();
    } else navigator.clipboard.readText().then((txt) => void (txt && api.ptyWrite(t.id, txt)));
  });
  terms.push(t);
  activate(t);
}

function activate(t: Term) {
  active = t;
  for (const x of terms) x.el.style.display = x === t ? '' : 'none';
  renderTabs();
  requestAnimationFrame(() => {
    fitActive();
    t.term.focus();
  });
}

function killTerm(t: Term) {
  api.ptyKill(t.id).catch(() => {});
  t.term.dispose();
  t.el.remove();
  const i = terms.indexOf(t);
  terms.splice(i, 1);
  if (active === t) {
    active = terms[Math.min(i, terms.length - 1)] ?? null;
    if (active) activate(active);
  }
  if (!terms.length) togglePanel(false);
  renderTabs();
}

function renderTabs() {
  tabsEl.replaceChildren(
    ...terms.map((t, i) => {
      const el = h(
        'div',
        { class: 'term-tab' + (t === active ? ' active' : '') },
        icon('terminal'),
        h('span', null, `${i + 1}: ${t.name}${t.exited ? ' (已退出)' : ''}`),
        h('button', { class: 'icon-btn', title: '终止', onclick: (e: Event) => (e.stopPropagation(), killTerm(t)) }, icon('close')),
      );
      el.addEventListener('click', () => activate(t));
      return el;
    }),
  );
}

export function killAllTerminals() {
  for (const t of [...terms]) api.ptyKill(t.id).catch(() => {});
}
