// Small DOM + path helpers. No framework on purpose: fewer bytes, less memory.

type Attrs = Record<string, any> & { class?: string; style?: string };

export function h<K extends keyof HTMLElementTagNameMap>(
  tag: K,
  attrs?: Attrs | null,
  ...children: (Node | string | null | undefined | false)[]
): HTMLElementTagNameMap[K] {
  const el = document.createElement(tag);
  if (attrs) {
    for (const [k, v] of Object.entries(attrs)) {
      if (v == null || v === false) continue;
      if (k === 'class') el.className = v;
      else if (k === 'style') el.setAttribute('style', v);
      else if (k.startsWith('on') && typeof v === 'function') el.addEventListener(k.slice(2).toLowerCase(), v);
      else if (k === 'dataset') Object.assign(el.dataset, v);
      else if (k in el && typeof v !== 'string') (el as any)[k] = v;
      else el.setAttribute(k, v === true ? '' : String(v));
    }
  }
  for (const c of children) {
    if (c == null || c === false) continue;
    el.append(c);
  }
  return el;
}

export const icon = (name: string, extra = '') => h('i', { class: `codicon codicon-${name} ${extra}` });

export function debounce<A extends any[]>(fn: (...a: A) => void, ms: number) {
  let t: number | undefined;
  const d = (...a: A) => {
    clearTimeout(t);
    t = window.setTimeout(() => fn(...a), ms);
  };
  d.cancel = () => clearTimeout(t);
  return d;
}

export const norm = (p: string) => p.replace(/\\/g, '/').replace(/\/+$/, '') || '/';
export const basename = (p: string) => norm(p).split('/').pop() || p;
export function dirname(p: string) {
  const n = norm(p);
  const i = n.lastIndexOf('/');
  return i <= 0 ? n : n.slice(0, i);
}
export const join = (...parts: string[]) => norm(parts.filter(Boolean).join('/').replace(/\/+/g, '/'));
export function relative(root: string, p: string) {
  const r = norm(root);
  const n = norm(p);
  if (n.toLowerCase() === r.toLowerCase()) return '';
  if (n.toLowerCase().startsWith(r.toLowerCase() + '/')) return n.slice(r.length + 1);
  return n;
}
export const samePath = (a: string, b: string) => norm(a).toLowerCase() === norm(b).toLowerCase();
export const isUnder = (child: string, parent: string) =>
  norm(child).toLowerCase().startsWith(norm(parent).toLowerCase() + '/');
export const extname = (p: string) => {
  const b = basename(p);
  const i = b.lastIndexOf('.');
  return i > 0 ? b.slice(i + 1).toLowerCase() : '';
};

export const isWindows = navigator.userAgent.includes('Windows');

/** URL served by the Rust `preview://` protocol for a local absolute path. */
export function previewUrl(absPath: string) {
  const parts = norm(absPath).split('/');
  const enc = parts.map((s, i) => (i === 0 && /^[a-zA-Z]:$/.test(s) ? s : encodeURIComponent(s))).join('/');
  return isWindows ? `http://preview.localhost/${enc}` : `preview://localhost/${enc.replace(/^\//, '')}`;
}

export function escapeHtml(s: string) {
  return s.replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c]!);
}

export function formatTime(unix: number) {
  const d = new Date(unix * 1000);
  const diff = (Date.now() - d.getTime()) / 1000;
  if (diff < 60) return '刚刚';
  if (diff < 3600) return `${Math.floor(diff / 60)} 分钟前`;
  if (diff < 86400) return `${Math.floor(diff / 3600)} 小时前`;
  if (diff < 86400 * 30) return `${Math.floor(diff / 86400)} 天前`;
  return d.toLocaleDateString();
}

/** Drag-to-resize helper used by the sidebar, panel and split sashes. */
export function makeSash(sash: HTMLElement, axis: 'x' | 'y', onMove: (delta: number) => void, onEnd?: () => void) {
  sash.addEventListener('pointerdown', (e) => {
    e.preventDefault();
    sash.setPointerCapture(e.pointerId);
    sash.classList.add('dragging');
    let last = axis === 'x' ? e.clientX : e.clientY;
    const move = (ev: PointerEvent) => {
      const cur = axis === 'x' ? ev.clientX : ev.clientY;
      onMove(cur - last);
      last = cur;
    };
    const up = () => {
      sash.classList.remove('dragging');
      sash.removeEventListener('pointermove', move);
      sash.removeEventListener('pointerup', up);
      onEnd?.();
    };
    sash.addEventListener('pointermove', move);
    sash.addEventListener('pointerup', up);
  });
}

export function errMsg(e: unknown) {
  return typeof e === 'string' ? e : e instanceof Error ? e.message : JSON.stringify(e);
}

/** Fuzzy subsequence match with VSCode-like scoring. Returns null if no match. */
export function fuzzy(query: string, target: string): { score: number; pos: number[] } | null {
  if (!query) return { score: 0, pos: [] };
  const q = query.toLowerCase();
  const t = target.toLowerCase();
  const pos: number[] = [];
  let score = 0;
  let ti = 0;
  let prev = -2;
  for (let qi = 0; qi < q.length; qi++) {
    const c = q[qi];
    if (c === ' ') continue;
    let found = -1;
    while (ti < t.length) {
      if (t[ti] === c) {
        found = ti;
        break;
      }
      ti++;
    }
    if (found < 0) return null;
    const ch = target[found];
    const before = found > 0 ? target[found - 1] : '/';
    let s = 1;
    if (found === prev + 1) s += 5;
    if ('/\\_-. '.includes(before)) s += 8;
    else if (ch !== ch.toLowerCase() && before === before.toLowerCase()) s += 6;
    if (ch === query[qi]) s += 1;
    score += s;
    pos.push(found);
    prev = found;
    ti++;
  }
  score -= target.length * 0.05;
  return { score, pos };
}

/** Match against "path/to/file.ts", favouring hits in the file name. */
export function fuzzyPath(query: string, rel: string) {
  const q = query.replace(/\\/g, '/').trim();
  const slash = rel.lastIndexOf('/');
  const base = rel.slice(slash + 1);
  if (!q.includes('/')) {
    const m = fuzzy(q, base);
    if (m) return { score: m.score * 2 + 20, pos: m.pos.map((p) => p + slash + 1) };
  }
  return fuzzy(q, rel);
}

export function highlightText(text: string, pos: number[]) {
  const frag = document.createDocumentFragment();
  if (!pos.length) {
    frag.append(text);
    return frag;
  }
  const set = new Set(pos);
  let buf = '';
  let inHl = false;
  const flush = () => {
    if (!buf) return;
    frag.append(inHl ? h('span', { class: 'hl' }, buf) : buf);
    buf = '';
  };
  for (let i = 0; i < text.length; i++) {
    const hl = set.has(i);
    if (hl !== inHl) {
      flush();
      inHl = hl;
    }
    buf += text[i];
  }
  flush();
  return frag;
}
