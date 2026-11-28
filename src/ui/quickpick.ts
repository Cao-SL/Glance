import { h, icon, highlightText } from '../core/util';

export interface QPItem {
  label: string;
  description?: string;
  icon?: string;
  iconClass?: string;
  highlights?: number[];
  key?: string;
  separator?: boolean;
  data?: any;
}

export interface QPOptions {
  placeholder?: string;
  title?: string;
  value?: string;
  /** Called on each input change; returns the items to show. */
  items: (query: string) => QPItem[] | Promise<QPItem[]>;
  onAccept: (item: QPItem | null, query: string) => void | boolean | Promise<void | boolean>;
  /** Live preview as selection moves (e.g. go-to-symbol). */
  onActive?: (item: QPItem | null) => void;
  onCancel?: () => void;
  /** Accept even with no items (input box mode). */
  allowFreeText?: boolean;
  selectValue?: [number, number];
}

let current: { close: (accepted: boolean) => void } | null = null;

export function quickPick(o: QPOptions) {
  current?.close(false);
  const input = h('input', { class: 'input', placeholder: o.placeholder ?? '', spellcheck: false }) as HTMLInputElement;
  const list = h('div', { class: 'qp-list' });
  const box = h('div', { class: 'quickpick' }, o.title ? h('div', { class: 'qp-title' }, o.title) : null, input, list);
  let items: QPItem[] = [];
  let active = 0;
  let seq = 0;
  let closed = false;
  const prevFocus = document.activeElement as HTMLElement | null;

  const selectable = () => items.filter((i) => !i.separator);

  const render = () => {
    list.replaceChildren();
    const sel = selectable();
    if (!items.length) {
      if (!o.allowFreeText) list.append(h('div', { class: 'qp-empty' }, '没有匹配的结果'));
      return;
    }
    let idx = 0;
    const frag = document.createDocumentFragment();
    for (const it of items) {
      if (it.separator) {
        frag.append(h('div', { class: 'qp-sep' }));
        continue;
      }
      const myIdx = idx++;
      const row = h(
        'div',
        { class: 'qp-item' + (myIdx === active ? ' active' : '') },
        it.icon ? icon(it.icon, it.iconClass) : null,
        h('span', { class: 'qp-label' }, highlightText(it.label, it.highlights ?? [])),
        it.description ? h('span', { class: 'qp-desc' }, it.description) : null,
        it.key ? h('kbd', null, it.key) : null,
      );
      row.addEventListener('mousedown', (e) => {
        e.preventDefault();
        active = myIdx;
        accept();
      });
      row.addEventListener('mousemove', () => {
        if (active !== myIdx) {
          active = myIdx;
          updateActive();
        }
      });
      frag.append(row);
    }
    list.append(frag);
    if (active >= sel.length) active = Math.max(0, sel.length - 1);
  };

  const updateActive = () => {
    const rows = list.querySelectorAll('.qp-item');
    rows.forEach((r, i) => r.classList.toggle('active', i === active));
    rows[active]?.scrollIntoView({ block: 'nearest' });
    o.onActive?.(selectable()[active] ?? null);
  };

  const refresh = async () => {
    const my = ++seq;
    const res = await o.items(input.value);
    if (my !== seq || closed) return;
    items = res;
    active = 0;
    render();
    o.onActive?.(selectable()[0] ?? null);
  };

  const close = (accepted: boolean) => {
    if (closed) return;
    closed = true;
    box.remove();
    document.removeEventListener('mousedown', outside, true);
    current = null;
    if (!accepted) {
      o.onCancel?.();
      prevFocus?.focus?.();
    }
  };

  const accept = async () => {
    const it = selectable()[active] ?? null;
    if (!it && !o.allowFreeText) return;
    const keepOpen = await o.onAccept(it, input.value);
    if (keepOpen === true) {
      refresh();
      return;
    }
    close(true);
  };

  const outside = (e: MouseEvent) => {
    if (!box.contains(e.target as Node)) close(false);
  };

  input.addEventListener('input', refresh);
  input.addEventListener('keydown', (e) => {
    const n = selectable().length;
    if (e.key === 'ArrowDown' || (e.ctrlKey && e.key === 'n')) {
      e.preventDefault();
      active = n ? (active + 1) % n : 0;
      updateActive();
    } else if (e.key === 'ArrowUp' || (e.ctrlKey && e.key === 'p' && !e.shiftKey)) {
      e.preventDefault();
      active = n ? (active - 1 + n) % n : 0;
      updateActive();
    } else if (e.key === 'PageDown') {
      e.preventDefault();
      active = Math.min(n - 1, active + 10);
      updateActive();
    } else if (e.key === 'PageUp') {
      e.preventDefault();
      active = Math.max(0, active - 10);
      updateActive();
    } else if (e.key === 'Enter') {
      e.preventDefault();
      accept();
    } else if (e.key === 'Escape') {
      e.preventDefault();
      close(false);
    }
    e.stopPropagation();
  });

  document.body.append(box);
  document.addEventListener('mousedown', outside, true);
  input.value = o.value ?? '';
  input.focus();
  if (o.selectValue) input.setSelectionRange(...o.selectValue);
  current = { close };
  refresh();

  return {
    setValue(v: string) {
      input.value = v;
      refresh();
    },
    close: () => close(false),
    input,
  };
}

/** VSCode-style input box. Resolves to null when cancelled. */
export function inputBox(o: { prompt: string; value?: string; placeholder?: string; select?: [number, number]; validate?: (v: string) => string | null }) {
  return new Promise<string | null>((resolve) => {
    let done = false;
    quickPick({
      title: o.prompt,
      placeholder: o.placeholder ?? o.prompt,
      value: o.value,
      selectValue: o.select,
      allowFreeText: true,
      items: (q) => {
        const err = o.validate?.(q);
        return err ? [{ label: err, icon: 'error' }] : [];
      },
      onAccept: (_it, q) => {
        if (o.validate?.(q)) return true;
        done = true;
        resolve(q);
      },
      onCancel: () => !done && resolve(null),
    });
  });
}

/** Simple pick from a static list. */
export function pick<T extends QPItem>(items: T[], placeholder: string, filter = true) {
  return new Promise<T | null>((resolve) => {
    let done = false;
    quickPick({
      placeholder,
      items: (q) => {
        if (!filter || !q) return items;
        const lq = q.toLowerCase();
        return items.filter((i) => !i.separator && (i.label.toLowerCase().includes(lq) || i.description?.toLowerCase().includes(lq)));
      },
      onAccept: (it) => {
        done = true;
        resolve(it as T | null);
      },
      onCancel: () => !done && resolve(null),
    });
  });
}
