import { h, icon, errMsg } from '../core/util';

/* ───── Context menu ───── */
export interface MenuItem {
  label: string;
  key?: string;
  run?: () => void;
  disabled?: boolean;
}
export type MenuEntry = MenuItem | '-';

let openMenu: HTMLElement | null = null;
export function closeMenu() {
  openMenu?.remove();
  openMenu = null;
}

export function showMenu(x: number, y: number, entries: MenuEntry[]) {
  closeMenu();
  const menu = h('div', { class: 'ctxmenu' });
  for (const e of entries) {
    if (e === '-') {
      menu.append(h('div', { class: 'msep' }));
      continue;
    }
    const mi = h('div', { class: 'mi' + (e.disabled ? ' disabled' : '') }, h('span', null, e.label), e.key ? h('span', { class: 'k' }, e.key) : null);
    mi.addEventListener('mousedown', (ev) => ev.preventDefault());
    mi.addEventListener('click', () => {
      closeMenu();
      e.run?.();
    });
    menu.append(mi);
  }
  document.body.append(menu);
  const r = menu.getBoundingClientRect();
  menu.style.left = `${Math.min(x, innerWidth - r.width - 4)}px`;
  menu.style.top = `${Math.min(y, innerHeight - r.height - 4)}px`;
  openMenu = menu;
  setTimeout(() => {
    const off = (ev: Event) => {
      if (openMenu && !openMenu.contains(ev.target as Node)) {
        closeMenu();
        document.removeEventListener('mousedown', off, true);
        window.removeEventListener('blur', off);
      }
    };
    document.addEventListener('mousedown', off, true);
    window.addEventListener('blur', closeMenu, { once: true });
  });
}

/* ───── Modal confirm ───── */
export function confirmDialog(message: string, detail: string, buttons: string[], primary = 0): Promise<number> {
  return new Promise((resolve) => {
    const prev = document.activeElement as HTMLElement | null;
    const finish = (i: number) => {
      back.remove();
      document.removeEventListener('keydown', key, true);
      prev?.focus?.();
      resolve(i);
    };
    const btns = buttons.map((b, i) =>
      h('button', { class: 'btn' + (i === primary ? '' : ' secondary'), onclick: () => finish(i) }, b),
    );
    const back = h(
      'div',
      { class: 'modal-backdrop' },
      h('div', { class: 'modal' }, h('div', { class: 'msg' }, message), h('div', { class: 'detail' }, detail), h('div', { class: 'buttons' }, ...btns)),
    );
    const key = (e: KeyboardEvent) => {
      if (e.key === 'Escape') {
        e.preventDefault();
        e.stopPropagation();
        finish(-1);
      } else if (e.key === 'Enter') {
        e.preventDefault();
        e.stopPropagation();
        finish(primary);
      }
    };
    document.addEventListener('keydown', key, true);
    document.body.append(back);
    btns[primary]?.focus();
  });
}

/* ───── Toasts ───── */
let toastHost: HTMLElement | null = null;
export function toast(
  message: string,
  kind: 'info' | 'warn' | 'error' = 'info',
  actions: { label: string; run: () => void }[] = [],
  timeout = kind === 'error' ? 10000 : 4000,
) {
  if (!toastHost) {
    toastHost = h('div', { class: 'toasts' });
    document.body.append(toastHost);
  }
  const close = () => t.remove();
  const t = h(
    'div',
    { class: `toast ${kind}` },
    icon(kind === 'error' ? 'error' : kind === 'warn' ? 'warning' : 'info'),
    h(
      'div',
      { class: 'tbody' },
      message,
      actions.length
        ? h(
            'div',
            { class: 'tactions' },
            ...actions.map((a) =>
              h('button', { class: 'btn secondary', onclick: () => (close(), a.run()) }, a.label),
            ),
          )
        : null,
    ),
    h('button', { class: 'icon-btn', onclick: close }, icon('close')),
  );
  toastHost.append(t);
  if (timeout > 0 && !actions.length) setTimeout(close, timeout);
  return close;
}

export const showError = (e: unknown, prefix = '') => toast(prefix + errMsg(e), 'error');
