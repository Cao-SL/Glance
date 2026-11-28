// Editor groups (left/right split), tabs, open/save/close flows.
import { save as saveDialog } from '@tauri-apps/plugin-dialog';
import { EditorView } from '@codemirror/view';
import { api } from '../api';
import { bus } from '../core/bus';
import { pushRecent, settings } from '../core/settings';
import { basename, debounce, dirname, extname, h, icon, isUnder, makeSash, norm, previewUrl, relative, samePath } from '../core/util';
import { openFolder, workspace } from '../core/workspace';
import { run as runCommand } from '../core/commands';
import { IMAGE_EXT } from '../ui/fileicons';
import { confirmDialog, showError, showMenu, toast } from '../ui/overlays';
import { detectLanguage } from './languages';
import { CodeTab, ImageTab, Tab } from './tab';

export class Group {
  readonly el: HTMLElement;
  readonly tabsEl: HTMLElement;
  readonly crumbs: HTMLElement;
  readonly host: HTMLElement;
  tabs: Tab[] = [];
  active: Tab | null = null;
  private cm: EditorView | null = null;

  constructor(public index: number) {
    this.tabsEl = h('div', { class: 'tabs' });
    this.crumbs = h('div', { class: 'breadcrumbs' });
    this.host = h('div', { class: 'editor-host' });
    this.el = h('div', { class: 'group' }, this.tabsEl, this.crumbs, this.host);
    this.el.addEventListener('mousedown', () => setActiveGroup(this), true);
    this.el.addEventListener('focusin', () => setActiveGroup(this));
    this.tabsEl.addEventListener('dblclick', (e) => {
      if (e.target === this.tabsEl) newUntitled(this);
    });
    this.tabsEl.addEventListener('wheel', (e) => {
      if (e.deltaY) {
        this.tabsEl.scrollLeft += e.deltaY;
        e.preventDefault();
      }
    });
  }

  /** One CodeMirror view per group, shared by all its code tabs (states are swapped). */
  getView(): EditorView {
    if (!this.cm) {
      this.cm = new EditorView({});
      const emitScroll = debounce(() => {
        const t = this.active;
        if (!(t instanceof CodeTab) || !this.cm) return;
        const top = this.cm.lineBlockAtHeight(this.cm.scrollDOM.scrollTop);
        bus.emit('editor-scroll', { path: t.path, line: this.cm.state.doc.lineAt(top.from).number - 1 });
      }, 16);
      this.cm.scrollDOM.addEventListener('scroll', emitScroll, { passive: true });
    }
    return this.cm;
  }

  open(tab: Tab, o: { activate?: boolean; focus?: boolean; index?: number } = {}) {
    tab.group = this;
    if (tab.preview) {
      const old = this.tabs.find((t) => t.preview && !t.dirty && t !== tab);
      if (old) {
        const i = this.tabs.indexOf(old);
        this.tabs.splice(i, 1, tab);
        if (this.active === old) {
          old.unmount();
          this.active = null;
        }
        old.dispose();
        this.activate(tab, o.focus ?? true);
        return;
      }
    }
    const idx = o.index ?? (this.active ? this.tabs.indexOf(this.active) + 1 : this.tabs.length);
    this.tabs.splice(idx, 0, tab);
    if (o.activate !== false) this.activate(tab, o.focus ?? true);
    else this.render();
  }

  activate(tab: Tab, focus = true) {
    if (this.active !== tab) {
      this.active?.unmount();
      this.host.replaceChildren();
      this.active = tab;
      tab.mount(this.host);
    }
    setActiveGroup(this, false);
    this.render();
    if (focus) requestAnimationFrame(() => tab.focus());
    bus.emit('active-editor-changed');
  }

  /** Removes the tab without prompting. */
  remove(tab: Tab, dispose = true) {
    const i = this.tabs.indexOf(tab);
    if (i < 0) return;
    this.tabs.splice(i, 1);
    if (this.active === tab) {
      tab.unmount();
      this.active = null;
      this.host.replaceChildren();
      const next = this.tabs[Math.min(i, this.tabs.length - 1)] ?? null;
      if (next) this.activate(next, false);
    }
    if (dispose) tab.dispose();
    if (!this.tabs.length) onGroupEmpty(this);
    this.render();
    bus.emit('active-editor-changed');
  }

  render() {
    const frag = document.createDocumentFragment();
    const names = new Map<string, number>();
    for (const t of this.tabs) names.set(t.title, (names.get(t.title) ?? 0) + 1);
    for (const t of this.tabs) {
      const dup = (names.get(t.title) ?? 0) > 1 && t.path;
      const close = h('div', { class: 'close', title: '关闭 (Ctrl+W)' }, icon('close'));
      const tabEl = h(
        'div',
        {
          class: `tab${t === this.active ? ' active' : ''}${t.preview ? ' preview' : ''}${t.dirty ? ' dirty' : ''}`,
          title: t.tooltip,
          dataset: { tab: t.id },
        },
        t.icon(),
        h('span', { class: 'label' }, t.title, dup ? h('span', { class: 'dir' }, basename(dirname(t.path!))) : null),
        close,
      );
      tabEl.addEventListener('mousedown', (e) => {
        if (e.button === 1) {
          e.preventDefault();
          closeTab(t);
        } else if (e.button === 0 && !close.contains(e.target as Node)) {
          this.activate(t);
          startTabDrag(t, e);
        }
      });
      tabEl.addEventListener('dblclick', () => {
        t.preview = false;
        this.render();
      });
      close.addEventListener('click', (e) => {
        e.stopPropagation();
        closeTab(t);
      });
      tabEl.addEventListener('contextmenu', (e) => {
        e.preventDefault();
        tabMenu(t, e.clientX, e.clientY);
      });
      frag.append(tabEl);
    }
    const actions = h('div', { class: 'tabs-actions' });
    const a = this.active;
    if (a instanceof CodeTab && a.path && /^(md|markdown|mdx|html?|svg)$/.test(extname(a.path))) {
      actions.append(
        h('button', { class: 'icon-btn', title: '在侧边打开预览 (Ctrl+K V)', onclick: () => openPreview(a.path!, true) }, icon('open-preview')),
      );
    }
    if (this.tabs.length) {
      actions.append(
        h('button', { class: 'icon-btn', title: '向右拆分 (Ctrl+\\)', onclick: () => splitActive() }, icon('split-horizontal')),
      );
    }
    frag.append(actions);
    this.tabsEl.replaceChildren(frag);
    this.tabsEl.querySelector('.tab.active')?.scrollIntoView({ block: 'nearest', inline: 'nearest' });
    this.renderCrumbs();
    if (!this.tabs.length && this.index === 0) renderWelcome(this.host);
  }

  renderCrumbs() {
    const t = this.active;
    this.crumbs.replaceChildren();
    this.crumbs.classList.toggle('hidden', !t?.path);
    if (!t?.path) return;
    const rel = workspace.root ? relative(workspace.root, t.path) : t.path;
    const parts = rel.split('/');
    parts.forEach((p, i) => {
      if (i) this.crumbs.append(icon('chevron-right', 'sep'));
      this.crumbs.append(h('span', null, p));
    });
  }
}

/* ───────────── Manager ───────────── */

let area: HTMLElement;
export const groups: Group[] = [];
export let activeGroup: Group;
let untitledSeq = 0;
const closedStack: string[] = [];

export function initEditors(container: HTMLElement) {
  area = container;
  const g = new Group(0);
  groups.push(g);
  activeGroup = g;
  layoutGroups();
  g.render();
  bus.on('tabs-changed', () => groups.forEach((x) => x.render()));
  bus.on('workspace-changed', () => groups.forEach((x) => x.render()));
  bus.on('settings-changed', (k) => {
    if (k === 'wordWrap') allTabs().forEach((t) => t instanceof CodeTab && t.applyWrap());
    if (k === 'recent' || k === 'recentFiles') if (!groups[0].tabs.length) groups[0].render();
  });
  bus.on('fs-change', onFsChange);
}

function layoutGroups() {
  area.replaceChildren();
  groups.forEach((g, i) => {
    g.index = i;
    if (i > 0) {
      const sash = h('div', { class: 'sash-v' });
      makeSash(sash, 'x', (d) => {
        const left = groups[i - 1].el;
        const w = left.getBoundingClientRect().width + d;
        const total = area.getBoundingClientRect().width;
        const pct = Math.max(15, Math.min(85, (w / total) * 100));
        left.style.flex = `0 0 ${pct}%`;
      });
      area.append(sash);
    } else g.el.style.flex = groups.length > 1 ? '0 0 50%' : '';
    area.append(g.el);
  });
}

export function setActiveGroup(g: Group, emit = true) {
  if (activeGroup === g) return;
  activeGroup = g;
  groups.forEach((x) => x.el.classList.toggle('focused', x === g));
  if (emit) bus.emit('active-editor-changed');
}

/* Pointer-based tab dragging (HTML5 DnD is unavailable while native file drop is on). */
function startTabDrag(t: Tab, down: MouseEvent) {
  let dragging = false;
  let target: HTMLElement | null = null;
  const clear = () => target?.classList.remove('drop-target');
  const move = (e: MouseEvent) => {
    if (!dragging && Math.abs(e.clientX - down.clientX) + Math.abs(e.clientY - down.clientY) < 6) return;
    dragging = true;
    document.body.style.cursor = 'grabbing';
    const el = document.elementFromPoint(e.clientX, e.clientY) as HTMLElement | null;
    const over = (el?.closest('.tab') ?? el?.closest('.tabs')) as HTMLElement | null;
    if (over !== target) {
      clear();
      target = over;
      target?.classList.add('drop-target');
    }
  };
  const up = () => {
    document.removeEventListener('mousemove', move);
    document.removeEventListener('mouseup', up);
    document.body.style.cursor = '';
    clear();
    if (!dragging || !target) return;
    const g = groups.find((x) => x.tabsEl.contains(target!));
    if (!g) return;
    const overId = target.dataset.tab;
    const idx = overId ? g.tabs.findIndex((x) => x.id === overId) : g.tabs.length;
    if (overId === t.id) return;
    moveTab(t, g, idx < 0 ? g.tabs.length : idx);
  };
  document.addEventListener('mousemove', move);
  document.addEventListener('mouseup', up);
}

export function ensureGroup(index: number): Group {
  while (groups.length <= index) {
    groups.push(new Group(groups.length));
    layoutGroups();
  }
  return groups[index];
}

function onGroupEmpty(g: Group) {
  if (g.index === 0 && groups.length > 1) {
    // Keep group 0 as the main one: move group 1's tabs over.
    const other = groups[1];
    groups.splice(1, 1);
    for (const t of [...other.tabs]) {
      other.tabs.splice(other.tabs.indexOf(t), 1);
      if (other.active === t) t.unmount();
      t.group = g;
      g.tabs.push(t);
    }
    const act = other.active ?? g.tabs[0];
    other.active = null;
    layoutGroups();
    if (act) g.activate(act);
    activeGroup = g;
  } else if (g.index > 0) {
    groups.splice(g.index, 1);
    layoutGroups();
    activeGroup = groups[0];
    groups[0].render();
  }
}

export const allTabs = () => groups.flatMap((g) => g.tabs);
export const activeTab = () => activeGroup?.active ?? null;
export const activeCodeTab = () => {
  const t = activeTab();
  return t instanceof CodeTab ? t : null;
};
export const findTab = (path: string, kind = 'code') =>
  allTabs().find((t) => t.kind === kind && t.path && samePath(t.path, path)) ?? null;
export const findCodeTab = (path: string) => findTab(path, 'code') as CodeTab | null;

export interface OpenOpts {
  preview?: boolean;
  group?: Group;
  line?: number;
  col?: number;
  endCol?: number;
  focus?: boolean;
  force?: boolean;
  encoding?: string;
}

export async function openFile(path: string, o: OpenOpts = {}): Promise<Tab | null> {
  path = norm(path);
  const existing = findCodeTab(path) ?? findTab(path, 'image');
  if (existing) {
    existing.group.activate(existing, o.focus ?? true);
    if (o.preview === false && existing.preview) {
      existing.preview = false;
      existing.group.render();
    }
    if (existing instanceof CodeTab && o.line) existing.revealLine(o.line, o.col, o.endCol, o.focus ?? true);
    return existing;
  }
  const g = o.group ?? activeGroup;
  if (IMAGE_EXT.has(extname(path)) && !o.force) {
    await api.previewAllow(path).catch(() => {});
    const t = new ImageTab(path, previewUrl(path));
    t.preview = o.preview ?? false;
    g.open(t, { focus: o.focus });
    return t;
  }
  let content;
  try {
    content = await api.readFile(path, o.encoding, o.force);
  } catch (e) {
    showError(e, `无法打开 ${basename(path)}：`);
    return null;
  }
  if (content.binary) {
    toast(`“${basename(path)}”是二进制文件或使用了不支持的编码。`, 'warn', [
      { label: '仍然打开', run: () => openFile(path, { ...o, force: true }) },
    ]);
    return null;
  }
  // The file may have been opened by a concurrent call while we were reading.
  const raced = findCodeTab(path);
  if (raced) return openFile(path, o);
  const tab = new CodeTab(path, content);
  tab.preview = o.preview ?? false;
  g.open(tab, { focus: o.focus });
  if (o.line) tab.revealLine(o.line, o.col, o.endCol, o.focus ?? true);
  if (content.size > 64 * 1024 * 1024) toast('大文件：已关闭语法高亮以保证流畅。', 'info');
  pushRecent('recentFiles', path, 30);
  return tab;
}

export function newUntitled(g = activeGroup) {
  const t = new CodeTab(null, null, `Untitled-${++untitledSeq}`);
  g.open(t);
  return t;
}

export async function saveTab(t: Tab, saveAs = false): Promise<boolean> {
  if (!(t instanceof CodeTab)) return true;
  try {
    if (!t.path || saveAs) {
      const p = await saveDialog({
        defaultPath: t.path ?? (workspace.root ? `${workspace.root}/${t.title}` : t.title),
      });
      if (!p) return false;
      const np = norm(p);
      const clash = findCodeTab(np);
      if (clash && clash !== t) clash.group.remove(clash);
      t.path = np;
      t.setLanguage(detectLanguage(np));
    }
    await t.save();
    pushRecent('recentFiles', t.path!, 30);
    return true;
  } catch (e) {
    showError(e, '保存失败：');
    return false;
  }
}

export async function saveAll() {
  for (const t of allTabs()) if (t.dirty) await saveTab(t);
}

/** Asks about unsaved changes. Returns false if the user cancelled. */
async function confirmClose(t: Tab): Promise<boolean> {
  if (!t.dirty) return true;
  t.group.activate(t);
  const r = await confirmDialog(`是否要保存对“${t.title}”的更改？`, '如果不保存，你的更改将丢失。', ['保存', '不保存', '取消'], 0);
  if (r === 0) return saveTab(t);
  return r === 1;
}

export async function closeTab(t: Tab | null = activeTab()) {
  if (!t) return;
  if (!(await confirmClose(t))) return;
  if (t.path && t instanceof CodeTab) {
    closedStack.push(t.path);
    if (closedStack.length > 30) closedStack.shift();
  }
  t.group.remove(t);
}

export async function closeTabs(list: Tab[]) {
  for (const t of list) {
    if (!(await confirmClose(t))) return;
    t.group.remove(t);
  }
}

export function reopenClosed() {
  const p = closedStack.pop();
  if (p) openFile(p);
}

export function cycleTab(dir: 1 | -1) {
  const g = activeGroup;
  if (!g.active || g.tabs.length < 2) return;
  const i = g.tabs.indexOf(g.active);
  g.activate(g.tabs[(i + dir + g.tabs.length) % g.tabs.length]);
}

export function moveTab(t: Tab, to: Group, index: number) {
  const from = t.group;
  if (from === to) {
    const i = from.tabs.indexOf(t);
    from.tabs.splice(i, 1);
    from.tabs.splice(index > i ? index - 1 : index, 0, t);
    from.render();
    return;
  }
  // Code tabs carry their state; detach from the old group's shared view first.
  if (from.active === t) {
    t.unmount();
    from.active = null;
    from.host.replaceChildren();
  }
  from.tabs.splice(from.tabs.indexOf(t), 1);
  t.preview = false;
  to.open(t, { index: Math.min(index, to.tabs.length) });
  if (from.tabs.length) {
    if (!from.active) from.activate(from.tabs[0], false);
    else from.render();
  } else onGroupEmpty(from);
}

/** Ctrl+\ — move the active editor to the right group (creating it). */
export function splitActive() {
  const t = activeTab();
  if (!t) return;
  const target = activeGroup.index === 0 ? ensureGroup(1) : groups[0];
  if (t.group.tabs.length === 1 && t.group.index === 0 && !(t instanceof CodeTab && t.path)) return;
  if (t instanceof CodeTab && t.path && t.group.tabs.length > 1) {
    moveTab(t, target, target.tabs.length);
  } else if (t.group.tabs.length > 1) {
    moveTab(t, target, target.tabs.length);
  } else if (t.group.index === 1) {
    moveTab(t, groups[0], groups[0].tabs.length);
  }
}

export function focusGroup(i: number) {
  const g = groups[i];
  if (g?.active) g.activate(g.active);
}

/* ───────────── Previews & diffs (lazy modules) ───────────── */

export async function openPreview(path: string, side: boolean) {
  const ext = extname(path);
  const g = side ? ensureGroup(activeGroup.index === 0 ? 1 : 0) : activeGroup;
  if (/^(md|markdown|mdx)$/.test(ext)) {
    const existing = findTab(path, 'md-preview');
    if (existing) return existing.group.activate(existing, false);
    const { MarkdownPreviewTab } = await import('../preview/markdown');
    g.open(new MarkdownPreviewTab(path), { focus: false });
  } else {
    const existing = findTab(path, 'html-preview');
    if (existing) return existing.group.activate(existing, false);
    const { HtmlPreviewTab } = await import('../preview/html');
    await api.previewAllow(path).catch(() => {});
    g.open(new HtmlPreviewTab(path), { focus: false });
  }
}

export async function openDiff(o: import('./diff').DiffSpec) {
  const key = `diff:${o.leftLabel}|${o.rightLabel}|${o.path}`;
  const existing = allTabs().find((t) => t.kind === 'diff' && (t as any).key === key);
  if (existing) {
    existing.group.activate(existing);
    return;
  }
  const { DiffTab } = await import('./diff');
  const t = new DiffTab(o, key);
  t.preview = o.preview ?? true;
  activeGroup.open(t);
}

/* ───────────── External changes ───────────── */

function onFsChange(e: { paths: string[] }) {
  for (const p of e.paths) {
    const t = findCodeTab(p);
    if (!t) continue;
    if (t.dirty) {
      continue;
    }
    t.reloadFromDisk().catch(() => {
      /* deleted: keep content, mark dirty so it can be saved again */
    });
  }
}

/* ───────────── Tab context menu ───────────── */

function tabMenu(t: Tab, x: number, y: number) {
  const g = t.group;
  const idx = g.tabs.indexOf(t);
  const md = t.path && /^(md|markdown|mdx)$/.test(extname(t.path));
  const html = t.path && /^(html?|svg)$/.test(extname(t.path));
  showMenu(x, y, [
    { label: '关闭', key: 'Ctrl+W', run: () => closeTab(t) },
    { label: '关闭其他', run: () => closeTabs(g.tabs.filter((o) => o !== t)) },
    { label: '关闭右侧', run: () => closeTabs(g.tabs.slice(idx + 1)) },
    { label: '关闭已保存', run: () => closeTabs(g.tabs.filter((o) => !o.dirty)) },
    { label: '全部关闭', run: () => closeTabs([...g.tabs]) },
    '-',
    { label: '复制路径', disabled: !t.path, run: () => navigator.clipboard.writeText(t.path!.replace(/\//g, '\\')) },
    {
      label: '复制相对路径',
      disabled: !t.path || !workspace.root || !isUnder(t.path, workspace.root),
      run: () => navigator.clipboard.writeText(relative(workspace.root!, t.path!)),
    },
    { label: '在文件资源管理器中显示', disabled: !t.path, run: () => api.revealInExplorer(t.path!) },
    '-',
    ...(md || html ? [{ label: '打开预览', key: 'Ctrl+Shift+V', run: () => openPreview(t.path!, false) }, { label: '在侧边打开预览', key: 'Ctrl+K V', run: () => openPreview(t.path!, true) }, '-' as const] : []),
    { label: g.index === 0 ? '移动到右侧编辑组' : '移动到左侧编辑组', run: () => moveTab(t, g.index === 0 ? ensureGroup(1) : groups[0], 999) },
  ]);
}

/* ───────────── Welcome page ───────────── */

function renderWelcome(host: HTMLElement) {
  const link = (label: string, desc: string, run: () => void, ic = 'folder') =>
    h('a', { onclick: run, title: desc }, icon(ic), h('span', null, label), desc ? h('span', { class: 'path' }, desc) : null);
  const run = (id: string) => () => runCommand(id);
  const recent = settings.recent.slice(0, 8).map((p) =>
    link(basename(p), dirname(p), () => openFolder(p), 'folder'),
  );
  const recentFiles = workspace.root
    ? settings.recentFiles.filter((p) => isUnder(p, workspace.root!)).slice(0, 6).map((p) => link(basename(p), relative(workspace.root!, p), () => openFile(p), 'file'))
    : [];
  const keys: [string, string][] = [
    ['Ctrl+P', '快速打开文件'],
    ['Ctrl+Shift+P', '命令面板'],
    ['Ctrl+Shift+F', '在文件中搜索'],
    ['Ctrl+`', '切换终端'],
    ['Ctrl+Shift+G', '源代码管理'],
    ['Ctrl+Shift+V', 'Markdown / HTML 预览'],
    ['Ctrl+G', '转到行'],
    ['Ctrl+Shift+O', '转到符号'],
  ];
  host.replaceChildren(
    h(
      'div',
      { class: 'welcome' },
      h(
        'div',
        { class: 'inner' },
        h('h1', null, h('img', { src: '/icon.svg', alt: '' }), 'Glance'),
        h('div', { class: 'sub' }, workspace.root ? `当前文件夹：${workspace.root}` : '轻量 · 快速 · 专注于阅读代码'),
        h(
          'div',
          { class: 'cols' },
          h(
            'div',
            null,
            h('h2', null, '开始'),
            link('打开文件夹…', 'Ctrl+K Ctrl+O', run('workbench.openFolder'), 'folder-opened'),
            link('打开文件…', 'Ctrl+O', run('workbench.openFile'), 'go-to-file'),
            link('新建文件', 'Ctrl+N', run('workbench.newFile'), 'new-file'),
            recentFiles.length ? h('h2', { style: 'margin-top:24px' }, '最近的文件') : null,
            ...recentFiles,
            recent.length ? h('h2', { style: 'margin-top:24px' }, '最近的文件夹') : null,
            ...recent,
          ),
          h('div', null, h('h2', null, '快捷键'), h('div', { class: 'keys' }, ...keys.flatMap(([k, d]) => [h('kbd', null, k), h('span', null, d)]))),
        ),
      ),
    ),
  );
}
