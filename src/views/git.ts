import { api, Commit, StatusFile } from '../api';
import { bus } from '../core/bus';
import { decoFor, gitState, refreshGit } from '../core/git';
import { basename, dirname, errMsg, formatTime, h, icon, join } from '../core/util';
import { workspace } from '../core/workspace';
import { findCodeTab, openDiff, openFile } from '../editor/editors';
import { fileIcon } from '../ui/fileicons';
import { confirmDialog, showError, showMenu, toast } from '../ui/overlays';
import { inputBox, pick, QPItem } from '../ui/quickpick';

let body: HTMLElement;
let msg: HTMLTextAreaElement;
let commitBtn: HTMLButtonElement;
let progress: HTMLElement;
let badgeCb: (n: number) => void = () => {};
const collapsedSections = new Set<string>();
let history: Commit[] | null = null;

export function onGitBadge(cb: (n: number) => void) {
  badgeCb = cb;
}

async function busy<T>(fn: () => Promise<T>): Promise<T | undefined> {
  progress.classList.add('on');
  try {
    return await fn();
  } catch (e) {
    showError(e);
    return undefined;
  } finally {
    progress.classList.remove('on');
    refreshGit();
  }
}

export function createGitView(): HTMLElement {
  msg = h('textarea', { class: 'input', placeholder: '消息（按 Ctrl+Enter 提交）', rows: 2, spellcheck: false }) as HTMLTextAreaElement;
  msg.addEventListener('keydown', (e) => {
    if (e.key === 'Enter' && e.ctrlKey) {
      e.preventDefault();
      commit(false);
    }
  });
  commitBtn = h('button', { class: 'btn', onclick: () => commit(false) }, icon('check'), '提交') as HTMLButtonElement;
  const more = h('button', { class: 'btn', style: 'padding:0 6px', title: '更多提交操作' }, icon('chevron-down'));
  more.addEventListener('click', (e) => {
    const r = (e.currentTarget as HTMLElement).getBoundingClientRect();
    showMenu(r.left, r.bottom + 2, [
      { label: '提交', run: () => commit(false) },
      { label: '提交（修改上次提交 Amend）', run: () => commit(true) },
      { label: '提交全部已跟踪更改（-a）', run: () => commit(false, true) },
    ]);
  });
  progress = h('div', { class: 'progress' });
  body = h('div', { class: 'view-body' });
  const box = h('div', { class: 'scm-box' }, msg, h('div', { class: 'commit-row' }, commitBtn, more));
  const view = h(
    'div',
    { class: 'view' },
    h(
      'div',
      { class: 'view-title' },
      h('span', { class: 'title' }, '源代码管理'),
      h('button', { class: 'icon-btn', title: '拉取 (pull)', onclick: () => remote('pull') }, icon('arrow-down')),
      h('button', { class: 'icon-btn', title: '推送 (push)', onclick: () => remote('push') }, icon('arrow-up')),
      h('button', { class: 'icon-btn', title: '刷新', onclick: () => busy(async () => (history = null)) }, icon('refresh')),
      h('button', { class: 'icon-btn', title: '更多', onclick: (e: MouseEvent) => moreMenu(e) }, icon('ellipsis')),
    ),
    progress,
    box,
    body,
  );
  bus.on('git-status', () => {
    history = null;
    render();
  });
  bus.on('workspace-changed', () => render());
  render();
  return view;
}

function moreMenu(e: MouseEvent) {
  const r = (e.currentTarget as HTMLElement).getBoundingClientRect();
  showMenu(r.left, r.bottom + 2, [
    { label: '拉取 (pull --ff-only)', run: () => remote('pull') },
    { label: '推送 (push)', run: () => remote('push') },
    { label: '抓取 (fetch --all)', run: () => remote('fetch') },
    '-',
    { label: '切换分支…', run: () => checkoutBranch() },
    { label: '创建分支…', run: () => createBranch() },
    '-',
    { label: '全部暂存', run: () => stageAll() },
    { label: '全部取消暂存', run: () => unstageAll() },
    { label: '放弃所有更改…', run: () => discardAll() },
    '-',
    { label: '查看提交历史', run: () => showHistory() },
  ]);
}

/* ───── Model helpers ───── */

const isStaged = (f: StatusFile) => f.x !== '.' && f.x !== '?' && f.x !== 'U' && f.y !== 'U';
const isUnstaged = (f: StatusFile) => f.y !== '.' && !(f.x === 'U' || f.y === 'U');
const isConflict = (f: StatusFile) => f.x === 'U' || f.y === 'U' || (f.x === 'A' && f.y === 'A') || (f.x === 'D' && f.y === 'D');

function render() {
  if (!body) return;
  const st = gitState;
  badgeCb(st?.files.length ?? 0);
  if (!workspace.root) {
    body.replaceChildren(h('div', { class: 'empty-hint' }, '打开一个文件夹后才能使用源代码管理。'));
    msg.parentElement!.classList.add('hidden');
    return;
  }
  if (!st) {
    msg.parentElement!.classList.add('hidden');
    body.replaceChildren(
      h(
        'div',
        { class: 'empty-hint' },
        h('p', null, '当前文件夹不是 Git 仓库。'),
        h('button', { class: 'btn block', onclick: () => busy(() => api.gitInit(workspace.root!)) }, '初始化仓库'),
      ),
    );
    return;
  }
  msg.parentElement!.classList.remove('hidden');
  msg.placeholder = `消息（按 Ctrl+Enter 在“${st.branch}”上提交）`;
  const conflicts = st.files.filter(isConflict);
  const staged = st.files.filter((f) => !isConflict(f) && isStaged(f));
  const changes = st.files.filter((f) => !isConflict(f) && isUnstaged(f));
  commitBtn.disabled = false;

  const frag = document.createDocumentFragment();
  if (conflicts.length) frag.append(...section('merge', '合并冲突', conflicts, 'conflict'));
  if (staged.length) frag.append(...section('staged', '暂存的更改', staged, 'staged'));
  frag.append(...section('changes', '更改', changes, 'changes'));
  frag.append(...historySection());
  body.replaceChildren(frag);
}

function section(id: string, label: string, files: StatusFile[], kind: 'staged' | 'changes' | 'conflict'): HTMLElement[] {
  const col = collapsedSections.has(id);
  const actions = h('div', { class: 'actions' });
  if (kind === 'staged') actions.append(h('button', { class: 'icon-btn', title: '全部取消暂存', onclick: (e: Event) => (e.stopPropagation(), unstageAll()) }, icon('remove')));
  if (kind === 'changes' && files.length) {
    actions.append(
      h('button', { class: 'icon-btn', title: '放弃所有更改', onclick: (e: Event) => (e.stopPropagation(), discardAll()) }, icon('discard')),
      h('button', { class: 'icon-btn', title: '全部暂存', onclick: (e: Event) => (e.stopPropagation(), stageAll()) }, icon('add')),
    );
  }
  const head = h(
    'div',
    { class: 'section-head' },
    icon(col ? 'chevron-right' : 'chevron-down'),
    h('span', { class: 'label' }, label),
    actions,
    h('span', { class: 'count' }, String(files.length)),
  );
  head.addEventListener('click', () => {
    col ? collapsedSections.delete(id) : collapsedSections.add(id);
    render();
  });
  if (col) return [head];
  return [head, ...files.map((f) => fileRow(f, kind))];
}

function fileRow(f: StatusFile, kind: 'staged' | 'changes' | 'conflict') {
  const root = gitState!.root;
  const abs = join(root, f.path);
  const deco =
    kind === 'staged'
      ? { cls: f.x === 'D' ? 'git-D' : f.x === 'A' ? 'git-A' : f.x === 'R' ? 'git-A' : 'git-M', letter: f.x }
      : decoFor(f);
  const actions = h('div', { class: 'row-actions' });
  const act = (ic: string, title: string, fn: () => void) =>
    h('button', { class: 'icon-btn', title, onclick: (e: Event) => (e.stopPropagation(), fn()) }, icon(ic));
  actions.append(act('go-to-file', '打开文件', () => openFile(abs, { preview: false })));
  if (kind === 'staged') actions.append(act('remove', '取消暂存', () => busy(() => api.gitUnstage(root, [f.path]))));
  else {
    actions.append(act('discard', '放弃更改', () => discard([f])));
    actions.append(act('add', '暂存更改', () => busy(() => api.gitStage(root, [f.path]))));
  }
  const dir = dirname(f.path);
  const row = h(
    'div',
    { class: `row ${deco.cls}`, style: 'padding-left:20px', title: `${abs}${f.orig_path ? `\n← ${f.orig_path}` : ''}` },
    fileIcon(f.path),
    h('span', { class: 'name' }, basename(f.path)),
    h('span', { class: 'desc' }, dir === f.path ? '' : dir),
    actions,
    h('span', { class: 'deco' }, deco.letter),
  );
  row.addEventListener('click', () => openChange(f, kind, true));
  row.addEventListener('dblclick', () => openChange(f, kind, false));
  row.addEventListener('contextmenu', (e) => {
    e.preventDefault();
    showMenu(e.clientX, e.clientY, [
      { label: '打开更改', run: () => openChange(f, kind, false) },
      { label: '打开文件', run: () => openFile(abs, { preview: false }) },
      '-',
      kind === 'staged'
        ? { label: '取消暂存', run: () => busy(() => api.gitUnstage(root, [f.path])) }
        : { label: '暂存更改', run: () => busy(() => api.gitStage(root, [f.path])) },
      ...(kind !== 'staged' ? [{ label: '放弃更改', run: () => discard([f]) }] : []),
      '-',
      { label: '在文件资源管理器中显示', run: () => api.revealInExplorer(abs) },
    ]);
  });
  return row;
}

async function workingText(abs: string) {
  const t = findCodeTab(abs);
  if (t) return t.getState().doc.toString();
  try {
    return (await api.readFile(abs)).text;
  } catch {
    return '';
  }
}

function openChange(f: StatusFile, kind: string, preview: boolean) {
  const root = gitState!.root;
  const abs = join(root, f.path);
  const orig = f.orig_path ?? f.path;
  if (kind === 'staged') {
    openDiff({
      path: f.path,
      leftLabel: 'HEAD',
      rightLabel: '暂存区',
      left: () => (f.x === 'A' ? Promise.resolve('') : api.gitShow(root, orig, 'HEAD')),
      right: () => (f.x === 'D' ? Promise.resolve('') : api.gitShow(root, f.path, '')),
      openPath: abs,
      preview,
    });
  } else {
    const untracked = f.y === '?';
    openDiff({
      path: f.path,
      leftLabel: untracked ? '(空)' : f.x !== '.' ? '暂存区' : 'HEAD',
      rightLabel: '工作区',
      left: () => (untracked ? Promise.resolve('') : api.gitShow(root, f.path, '')),
      right: () => (f.y === 'D' ? Promise.resolve('') : workingText(abs)),
      openPath: f.y === 'D' ? undefined : abs,
      preview,
    });
  }
}

/* ───── Actions ───── */

async function commit(amend: boolean, all = false) {
  const st = gitState;
  if (!st) return;
  let message = msg.value.trim();
  if (!message && amend) {
    const log = await api.gitLog(st.root, 1).catch(() => []);
    message = log[0]?.subject ?? '';
  }
  if (!message) {
    toast('请输入提交消息。', 'warn');
    msg.focus();
    return;
  }
  const hasStaged = st.files.some((f) => !isConflict(f) && isStaged(f));
  if (!hasStaged && !all && !amend) {
    const unstaged = st.files.filter(isUnstaged);
    if (!unstaged.length) {
      toast('没有可提交的更改。', 'info');
      return;
    }
    const r = await confirmDialog('没有暂存的更改', '是否暂存所有更改并直接提交？', ['全部暂存并提交', '取消']);
    if (r !== 0) return;
    const ok = await busy(() => api.gitStage(st.root, ['.']));
    if (ok === undefined && progress) {
      /* stage errors already shown */
    }
  }
  const res = await busy(() => api.gitCommit(st.root, message, amend, all));
  if (res !== undefined) {
    msg.value = '';
    toast(res.split('\n')[0] || '已提交', 'info');
  }
}

async function remote(op: 'pull' | 'push' | 'fetch') {
  const st = gitState;
  if (!st) return;
  const label = { pull: '拉取', push: '推送', fetch: '抓取' }[op];
  const close = toast(`正在${label}…`, 'info', [], 0);
  const out = await busy(() => api.gitRemoteOp(st.root, op));
  close();
  if (out !== undefined) toast(`${label}完成${out.trim() ? '\n' + out.trim().slice(0, 500) : ''}`, 'info');
}

async function discard(files: StatusFile[]) {
  const st = gitState;
  if (!st) return;
  const untracked = files.filter((f) => f.y === '?').map((f) => f.path);
  const tracked = files.filter((f) => f.y !== '?').map((f) => f.path);
  const name = files.length === 1 ? `“${basename(files[0].path)}”` : `${files.length} 个文件`;
  const r = await confirmDialog(
    `确定要放弃 ${name} 中的更改吗？`,
    untracked.length ? '未跟踪的文件会被移到回收站；已跟踪文件的更改无法撤销。' : '此操作无法撤销。',
    ['放弃更改', '取消'],
    1,
  );
  if (r !== 0) return;
  await busy(() => api.gitDiscard(st.root, tracked, untracked));
}

function stageAll() {
  const st = gitState;
  if (st) busy(() => api.gitStage(st.root, ['.']));
}
function unstageAll() {
  const st = gitState;
  if (!st) return;
  const staged = st.files.filter(isStaged).map((f) => f.path);
  if (staged.length) busy(() => api.gitUnstage(st.root, staged));
}
function discardAll() {
  const st = gitState;
  if (st) discard(st.files.filter((f) => isUnstaged(f) && !isConflict(f)));
}

export async function checkoutBranch() {
  const st = gitState;
  if (!st) return toast('当前文件夹不是 Git 仓库。', 'warn');
  let branches;
  try {
    branches = await api.gitBranches(st.root);
  } catch (e) {
    return showError(e);
  }
  const items: QPItem[] = [
    { label: '创建新分支…', icon: 'add', data: { create: true } },
    { label: '', separator: true },
    ...branches.map((b) => ({
      label: b.name,
      icon: b.remote ? 'cloud' : 'git-branch',
      description: b.current ? '当前分支' : b.remote ? '远程分支' : '',
      data: b,
    })),
  ];
  const it = await pick(items, '选择要切换到的分支');
  if (!it) return;
  if (it.data.create) return createBranch();
  if (it.data.current) return;
  await busy(() => api.gitCheckout(st.root, it.data.name, it.data.remote));
}

export async function createBranch() {
  const st = gitState;
  if (!st) return;
  const name = await inputBox({ prompt: '新分支名称', validate: (v) => (/\s|\.\.|[~^:?*[\\]/.test(v) ? '分支名称无效' : null) });
  if (name) await busy(() => api.gitCreateBranch(st.root, name));
}

/* ───── History ───── */

function historySection(): HTMLElement[] {
  const id = 'history';
  const col = !collapsedSections.has('history-open');
  const head = h('div', { class: 'section-head' }, icon(col ? 'chevron-right' : 'chevron-down'), h('span', { class: 'label' }, '提交历史'));
  head.addEventListener('click', () => {
    col ? collapsedSections.add('history-open') : collapsedSections.delete('history-open');
    render();
  });
  if (col) return [head];
  if (!history) {
    api
      .gitLog(gitState!.root, 100)
      .then((l) => {
        history = l;
        render();
      })
      .catch((e) => toast(errMsg(e), 'error'));
    return [head, h('div', { class: 'empty-hint' }, '加载中…')];
  }
  void id;
  return [
    head,
    ...history.map((c) => {
      const row = h(
        'div',
        { class: 'row', style: 'padding-left:20px', title: `${c.short}  ${c.author} <${c.email}>\n${new Date(c.time * 1000).toLocaleString()}\n\n${c.subject}` },
        icon('git-commit', 'ficon'),
        h('span', { class: 'name' }, c.subject),
        h('span', { class: 'desc' }, `${c.author} · ${formatTime(c.time)}`),
      );
      row.addEventListener('click', () => showCommit(c));
      return row;
    }),
  ];
}

export async function showHistory() {
  const st = gitState;
  if (!st) return;
  const log = await api.gitLog(st.root, 300).catch((e) => (showError(e), []));
  const it = await pick(
    log.map((c) => ({ label: c.subject, description: `${c.short} · ${c.author} · ${formatTime(c.time)}`, icon: 'git-commit', data: c })),
    '搜索提交',
  );
  if (it) showCommit(it.data);
}

async function showCommit(c: Commit) {
  const root = gitState!.root;
  const files = await api.gitCommitFiles(root, c.hash).catch((e) => (showError(e), []));
  const it = await pick(
    files.map((f) => ({ label: basename(f.path), description: `${f.status}  ${dirname(f.path) === f.path ? '' : dirname(f.path)}`, icon: 'diff', data: f })),
    `${c.short} ${c.subject} — 选择文件查看差异`,
  );
  if (!it) return;
  const f = it.data;
  openDiff({
    path: f.path,
    title: `${basename(f.path)} (${c.short})`,
    leftLabel: `${c.short}^`,
    rightLabel: c.short,
    left: () => (f.status === 'A' ? Promise.resolve('') : api.gitShow(root, f.orig_path ?? f.path, `${c.hash}^`)),
    right: () => (f.status === 'D' ? Promise.resolve('') : api.gitShow(root, f.path, c.hash)),
    openPath: join(root, f.path),
    preview: true,
  });
}
