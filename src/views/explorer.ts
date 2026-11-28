import { open as openDialog } from '@tauri-apps/plugin-dialog';
import { api } from '../api';
import { bus } from '../core/bus';
import { run } from '../core/commands';
import { dirDeco, fileDeco } from '../core/git';
import { basename, debounce, dirname, extname, h, icon, isUnder, join, norm, relative, samePath } from '../core/util';
import { openFolder, workspace } from '../core/workspace';
import { activeTab, allTabs, openFile, openPreview, saveAll } from '../editor/editors';
import { searchIn } from './search';
import { newTerminal } from './terminal';
import { fileIcon, folderIcon } from '../ui/fileicons';
import { confirmDialog, showError, showMenu } from '../ui/overlays';
import { inputBox } from '../ui/quickpick';

interface Node {
  path: string;
  name: string;
  isDir: boolean;
  depth: number;
  expanded: boolean;
  children: Node[] | null;
  parent: Node | null;
}

let rootNode: Node | null = null;
let selected: string | null = null;
let body: HTMLElement;
let titleEl: HTMLElement;
const expandedSet = new Set<string>(); // lower-case paths, survives refresh

export function createExplorer(): HTMLElement {
  titleEl = h('span', { class: 'title' }, '资源管理器');
  const actions = h(
    'div',
    { style: 'display:flex;gap:2px' },
    h('button', { class: 'icon-btn', title: '新建文件', onclick: () => newEntry(false) }, icon('new-file')),
    h('button', { class: 'icon-btn', title: '新建文件夹', onclick: () => newEntry(true) }, icon('new-folder')),
    h('button', { class: 'icon-btn', title: '刷新', onclick: () => refreshAll() }, icon('refresh')),
    h('button', { class: 'icon-btn', title: '全部折叠', onclick: () => collapseAll() }, icon('collapse-all')),
  );
  body = h('div', { class: 'view-body', tabindex: 0 });
  body.addEventListener('keydown', onKey);
  body.addEventListener('contextmenu', (e) => {
    if (e.target === body && rootNode) {
      e.preventDefault();
      nodeMenu(rootNode, e.clientX, e.clientY);
    }
  });
  const view = h('div', { class: 'view' }, h('div', { class: 'view-title' }, titleEl, actions), body);

  bus.on('workspace-changed', (root) => setRoot(root));
  bus.on('git-status', () => render());
  bus.on('fs-change', (e) => onFsChange(e.paths, e.overflow));
  bus.on('active-editor-changed', () => {
    const t = activeTab();
    if (t?.path && workspace.root && isUnder(t.path, workspace.root)) reveal(t.path, false);
  });
  bus.on('tabs-changed', () => render());
  setRoot(workspace.root);
  return view;
}

async function loadChildren(n: Node) {
  try {
    const list = await api.listDir(n.path);
    const old = new Map((n.children ?? []).map((c) => [c.path.toLowerCase(), c]));
    n.children = list.map((e) => {
      const prev = old.get(e.path.toLowerCase());
      if (prev && prev.isDir === e.is_dir) return prev;
      const key = e.path.toLowerCase();
      return { path: e.path, name: e.name, isDir: e.is_dir, depth: n.depth + 1, expanded: expandedSet.has(key), children: null, parent: n };
    });
    // Re-load already expanded children (e.g. after refresh).
    await Promise.all(n.children.filter((c) => c.isDir && c.expanded && !c.children).map(loadChildren));
  } catch {
    n.children = [];
  }
}

async function setRoot(root: string | null) {
  selected = null;
  if (!root) {
    rootNode = null;
    titleEl.textContent = '资源管理器';
    body.replaceChildren(
      h(
        'div',
        { class: 'empty-hint' },
        h('p', null, '尚未打开文件夹。'),
        h('button', { class: 'btn block', onclick: () => run('workbench.openFolder') }, '打开文件夹'),
      ),
    );
    return;
  }
  expandedSet.clear();
  rootNode = { path: root, name: basename(root), isDir: true, depth: -1, expanded: true, children: null, parent: null };
  titleEl.textContent = basename(root);
  titleEl.title = root;
  await loadChildren(rootNode);
  render();
}

const render = debounce(renderNow, 16);

function renderNow() {
  if (!rootNode) return;
  const frag = document.createDocumentFragment();
  const open = new Set(allTabs().map((t) => t.path?.toLowerCase()).filter(Boolean));
  const walk = (nodes: Node[]) => {
    for (const n of nodes) {
      frag.append(rowFor(n, open));
      if (n.isDir && n.expanded && n.children) walk(n.children);
    }
  };
  walk(rootNode.children ?? []);
  const scroll = body.scrollTop;
  body.replaceChildren(frag);
  body.scrollTop = scroll;
}

function rowFor(n: Node, _open: Set<string | undefined>) {
  const key = n.path.toLowerCase();
  const deco = n.isDir ? (dirDeco.has(key) ? { cls: 'git-M', letter: '•' } : null) : fileDeco.get(key);
  const row = h(
    'div',
    {
      class: `row${selected && samePath(selected, n.path) ? ' selected' : ''}${deco ? ' ' + deco.cls : ''}`,
      style: `padding-left:${8 + n.depth * 12}px`,
      title: n.path,
      dataset: { path: n.path },
    },
    h('i', { class: `codicon twisty ${n.isDir ? (n.expanded ? 'codicon-chevron-down' : 'codicon-chevron-right') : ''}` }),
    n.isDir ? folderIcon(n.expanded) : fileIcon(n.name),
    h('span', { class: 'name' }, n.name),
    deco ? h('span', { class: 'deco' }, deco.letter) : null,
  );
  row.addEventListener('mousedown', (e) => {
    if (e.button !== 0) return;
    selected = n.path;
    if (n.isDir) toggle(n);
    else {
      openFile(n.path, { preview: true, focus: false });
      render();
    }
  });
  row.addEventListener('dblclick', () => {
    if (!n.isDir) openFile(n.path, { preview: false });
  });
  row.addEventListener('contextmenu', (e) => {
    e.preventDefault();
    selected = n.path;
    render();
    nodeMenu(n, e.clientX, e.clientY);
  });
  return row;
}

async function toggle(n: Node, force?: boolean) {
  n.expanded = force ?? !n.expanded;
  if (n.expanded) expandedSet.add(n.path.toLowerCase());
  else expandedSet.delete(n.path.toLowerCase());
  if (n.expanded && !n.children) await loadChildren(n);
  render();
}

function collapseAll() {
  const walk = (ns: Node[] | null) => ns?.forEach((n) => ((n.expanded = false), walk(n.children)));
  walk(rootNode?.children ?? null);
  expandedSet.clear();
  render();
}

async function refreshAll() {
  if (!rootNode) return;
  const walk = async (n: Node) => {
    if (n.children) {
      await loadChildren(n);
      await Promise.all(n.children!.filter((c) => c.isDir && c.children).map(walk));
    }
  };
  await walk(rootNode);
  render();
}

function findNode(path: string): Node | null {
  if (!rootNode) return null;
  const key = norm(path).toLowerCase();
  if (key === rootNode.path.toLowerCase()) return rootNode;
  let cur: Node | null = rootNode;
  while (cur) {
    const next: Node | undefined = cur.children?.find((c) => key === c.path.toLowerCase() || key.startsWith(c.path.toLowerCase() + '/'));
    if (!next) return null;
    if (next.path.toLowerCase() === key) return next;
    cur = next;
  }
  return null;
}

const pendingDirs = new Set<string>();
const flushFs = debounce(async () => {
  const dirs = [...pendingDirs];
  pendingDirs.clear();
  let changed = false;
  for (const d of dirs) {
    const n = findNode(d);
    if (n && n.children) {
      await loadChildren(n);
      changed = true;
    }
  }
  if (changed) render();
}, 100);

function onFsChange(paths: string[], overflow: boolean) {
  if (!rootNode) return;
  if (overflow) {
    refreshAll();
    return;
  }
  for (const p of paths) pendingDirs.add(dirname(p).toLowerCase());
  flushFs();
}

/** Expands ancestors and selects the file. */
export async function reveal(path: string, focus = true) {
  if (!rootNode || !isUnder(path, rootNode.path)) return;
  const parts = relative(rootNode.path, path).split('/');
  let cur = rootNode;
  for (let i = 0; i < parts.length - 1; i++) {
    if (!cur.children) await loadChildren(cur);
    const next = cur.children?.find((c) => c.name.toLowerCase() === parts[i].toLowerCase());
    if (!next) break;
    if (!next.expanded) {
      next.expanded = true;
      expandedSet.add(next.path.toLowerCase());
      if (!next.children) await loadChildren(next);
    }
    cur = next;
  }
  selected = path;
  renderNow();
  const row = body.querySelector<HTMLElement>(`.row[data-path="${CSS.escape(path)}"]`);
  row?.scrollIntoView({ block: 'nearest' });
  if (focus) body.focus();
}

function visibleNodes(): Node[] {
  const out: Node[] = [];
  const walk = (ns: Node[] | null) =>
    ns?.forEach((n) => {
      out.push(n);
      if (n.isDir && n.expanded) walk(n.children);
    });
  walk(rootNode?.children ?? null);
  return out;
}

function onKey(e: KeyboardEvent) {
  const nodes = visibleNodes();
  const i = nodes.findIndex((n) => selected && samePath(n.path, selected));
  const cur = nodes[i];
  const sel = (n: Node | undefined) => {
    if (!n) return;
    selected = n.path;
    renderNow();
    body.querySelector('.row.selected')?.scrollIntoView({ block: 'nearest' });
  };
  switch (e.key) {
    case 'ArrowDown':
      sel(nodes[Math.min(nodes.length - 1, i + 1)]);
      break;
    case 'ArrowUp':
      sel(nodes[Math.max(0, i - 1)]);
      break;
    case 'ArrowRight':
      if (cur?.isDir) cur.expanded ? sel(cur.children?.[0]) : toggle(cur, true);
      break;
    case 'ArrowLeft':
      if (cur?.isDir && cur.expanded) toggle(cur, false);
      else if (cur?.parent && cur.parent !== rootNode) sel(cur.parent);
      break;
    case 'Enter':
      if (cur) cur.isDir ? toggle(cur) : openFile(cur.path);
      break;
    case 'F2':
      if (cur) renameNode(cur);
      break;
    case 'Delete':
      if (cur) deleteNode(cur);
      break;
    default:
      return;
  }
  e.preventDefault();
}

/* ───── File operations ───── */

function targetDir(): string | null {
  if (!rootNode) return null;
  if (!selected) return rootNode.path;
  const n = findNode(selected);
  if (!n) return rootNode.path;
  return n.isDir ? n.path : dirname(n.path);
}

async function newEntry(dir: boolean, base = targetDir()) {
  if (!base) return;
  const name = await inputBox({
    prompt: dir ? '新建文件夹名称（可包含子路径，如 a/b）' : '新建文件名称（可包含子路径，如 src/a.ts）',
    validate: (v) => (/[<>:"|?*]/.test(v) ? '名称包含非法字符' : null),
  });
  if (!name) return;
  const p = join(base, name.replace(/\\/g, '/'));
  try {
    if (dir) await api.createDir(p);
    else {
      await api.createFile(p);
      openFile(p);
    }
    const n = findNode(base);
    if (n && !n.expanded) await toggle(n, true);
    selected = p;
  } catch (e) {
    showError(e);
  }
}

function retargetTabs(from: string, to: string) {
  for (const t of allTabs()) {
    if (!t.path) continue;
    if (samePath(t.path, from)) t.path = to;
    else if (isUnder(t.path, from)) t.path = to + t.path.slice(from.length);
  }
  bus.emit('tabs-changed');
}

async function renameNode(n: Node) {
  const dot = n.isDir ? -1 : n.name.lastIndexOf('.');
  const name = await inputBox({
    prompt: '重命名',
    value: n.name,
    select: [0, dot > 0 ? dot : n.name.length],
    validate: (v) => (!v.trim() ? '名称不能为空' : /[\\/<>:"|?*]/.test(v) ? '名称包含非法字符' : null),
  });
  if (!name || name === n.name) return;
  const to = join(dirname(n.path), name);
  try {
    await api.renamePath(n.path, to);
    retargetTabs(n.path, to);
    selected = to;
  } catch (e) {
    showError(e);
  }
}

async function deleteNode(n: Node) {
  const r = await confirmDialog(`确定要删除“${n.name}”吗？`, '可以从回收站中还原。', ['移到回收站', '取消'], 0);
  if (r !== 0) return;
  try {
    for (const t of allTabs()) if (t.path && (samePath(t.path, n.path) || isUnder(t.path, n.path)) && !t.dirty) t.group.remove(t);
    await api.deletePath([n.path]);
  } catch (e) {
    showError(e);
  }
}

function nodeMenu(n: Node, x: number, y: number) {
  const dir = n.isDir ? n.path : dirname(n.path);
  const ext = extname(n.path);
  const isRoot = n === rootNode;
  showMenu(x, y, [
    { label: '新建文件…', run: () => newEntry(false, dir) },
    { label: '新建文件夹…', run: () => newEntry(true, dir) },
    '-',
    ...(n.isDir
      ? []
      : [
          { label: '打开', run: () => openFile(n.path) },
          ...(/^(md|markdown|mdx|html?|svg)$/.test(ext) ? [{ label: '打开预览', run: () => openPreview(n.path, false) }] : []),
          '-' as const,
        ]),
    { label: '在文件资源管理器中显示', key: 'Shift+Alt+R', run: () => api.revealInExplorer(n.path) },
    { label: '在集成终端中打开', run: () => newTerminal(dir) },
    { label: '在文件夹中查找…', run: () => searchIn(relative(workspace.root!, dir)) },
    '-',
    { label: '复制路径', key: 'Shift+Alt+C', run: () => navigator.clipboard.writeText(n.path.replace(/\//g, '\\')) },
    { label: '复制相对路径', run: () => navigator.clipboard.writeText(relative(workspace.root!, n.path)) },
    '-',
    { label: '重命名…', key: 'F2', disabled: isRoot, run: () => renameNode(n) },
    { label: '删除', key: 'Delete', disabled: isRoot, run: () => deleteNode(n) },
  ]);
}

export async function pickFolder() {
  const p = await openDialog({ directory: true, multiple: false });
  if (typeof p === 'string') {
    if (allTabs().some((t) => t.dirty)) {
      const r = await confirmDialog('有未保存的文件', '切换文件夹前是否保存全部？', ['全部保存', '不保存', '取消']);
      if (r === 2 || r === -1) return;
      if (r === 0) await saveAll();
    }
    await openFolder(p);
  }
}

export async function pickFile() {
  const p = await openDialog({ multiple: true, directory: false, defaultPath: workspace.root ?? undefined });
  const list = Array.isArray(p) ? p : p ? [p] : [];
  for (const f of list) await openFile(f, { preview: false });
}

