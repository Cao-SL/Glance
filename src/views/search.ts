import { api, SearchResult } from '../api';
import { bus } from '../core/bus';
import { run as runCommand } from '../core/commands';
import { basename, debounce, dirname, errMsg, h, icon, join } from '../core/util';
import { workspace } from '../core/workspace';
import { activeCodeTab, openFile } from '../editor/editors';
import { fileIcon } from '../ui/fileicons';

let qInput: HTMLInputElement;
let incInput: HTMLInputElement;
let excInput: HTMLInputElement;
let results: HTMLElement;
let summary: HTMLElement;
let progress: HTMLElement;
const opts = { caseSensitive: false, wholeWord: false, regex: false };
const collapsed = new Set<string>();
let last: SearchResult | null = null;

function toggleBtn(ic: string, title: string, key: keyof typeof opts) {
  const b = h('button', { class: 'icon-btn' + (opts[key] ? ' on' : ''), title }, icon(ic));
  b.addEventListener('click', () => {
    opts[key] = !opts[key];
    b.classList.toggle('on', opts[key]);
    runSearch();
  });
  return b;
}

export function createSearch(): HTMLElement {
  qInput = h('input', { class: 'input', placeholder: '搜索', spellcheck: false }) as HTMLInputElement;
  incInput = h('input', { class: 'input', placeholder: '包含的文件（如 *.ts, src）', spellcheck: false }) as HTMLInputElement;
  excInput = h('input', { class: 'input', placeholder: '排除的文件（如 *.min.js, dist）', spellcheck: false }) as HTMLInputElement;
  const live = debounce(() => runSearch(), 350);
  qInput.addEventListener('input', live);
  for (const i of [qInput, incInput, excInput])
    i.addEventListener('keydown', (e) => {
      if (e.key === 'Enter') {
        live.cancel();
        runSearch();
      }
    });
  incInput.addEventListener('input', live);
  excInput.addEventListener('input', live);
  summary = h('div', { class: 'search-summary' });
  results = h('div', { class: 'view-body' });
  progress = h('div', { class: 'progress' });
  const form = h(
    'div',
    { class: 'search-form' },
    h('div', { class: 'input-wrap' }, qInput, h('div', { class: 'toggles' }, toggleBtn('case-sensitive', '区分大小写', 'caseSensitive'), toggleBtn('whole-word', '全字匹配', 'wholeWord'), toggleBtn('regex', '使用正则表达式', 'regex'))),
    incInput,
    excInput,
  );
  const view = h(
    'div',
    { class: 'view' },
    h(
      'div',
      { class: 'view-title' },
      h('span', { class: 'title' }, '搜索'),
      h('button', { class: 'icon-btn', title: '刷新', onclick: () => runSearch() }, icon('refresh')),
      h('button', { class: 'icon-btn', title: '全部折叠/展开', onclick: () => toggleCollapseAll() }, icon('collapse-all')),
      h('button', { class: 'icon-btn', title: '清除结果', onclick: () => ((qInput.value = ''), runSearch()) }, icon('clear-all')),
    ),
    progress,
    form,
    summary,
    results,
  );
  bus.on('workspace-changed', () => {
    last = null;
    results.replaceChildren();
    summary.textContent = '';
  });
  return view;
}

export function focusSearch() {
  const t = activeCodeTab();
  if (t) {
    const st = t.getState();
    const sel = st.sliceDoc(st.selection.main.from, st.selection.main.to);
    if (sel && !sel.includes('\n') && sel.length < 200) {
      qInput.value = sel;
      runSearch();
    }
  }
  qInput.focus();
  qInput.select();
}

export function searchIn(relDir: string) {
  runCommand('workbench.view.search');
  incInput.value = relDir ? `${relDir}/**` : '';
  qInput.focus();
  if (qInput.value) runSearch();
}

let seq = 0;
async function runSearch() {
  const root = workspace.root;
  const query = qInput.value;
  const my = ++seq;
  if (!root || !query) {
    results.replaceChildren();
    summary.textContent = root ? '' : '请先打开文件夹。';
    progress.classList.remove('on');
    return;
  }
  progress.classList.add('on');
  try {
    const res = await api.searchText({
      root,
      query,
      ...opts,
      include: incInput.value,
      exclude: excInput.value,
      maxResults: 20000,
    });
    if (my !== seq || res.cancelled) return;
    last = res;
    collapsed.clear();
    renderResults();
  } catch (e) {
    if (my === seq) {
      summary.textContent = errMsg(e);
      results.replaceChildren();
    }
  } finally {
    if (my === seq) progress.classList.remove('on');
  }
}

function toggleCollapseAll() {
  if (!last) return;
  if (collapsed.size) collapsed.clear();
  else last.files.forEach((f) => collapsed.add(f.path));
  renderResults();
}

const MAX_RENDER = 3000;

function renderResults() {
  if (!last || !workspace.root) return;
  const root = workspace.root;
  const r = last;
  summary.textContent = r.total
    ? `${r.files.length} 个文件中有 ${r.total} 个结果${r.truncated ? '（结果过多，已截断）' : ''}`
    : '未找到结果。';
  const frag = document.createDocumentFragment();
  let rendered = 0;
  for (const f of r.files) {
    const isCol = collapsed.has(f.path);
    const abs = join(root, f.path);
    const head = h(
      'div',
      { class: 'row', style: 'padding-left:8px', title: abs },
      h('i', { class: `codicon twisty codicon-chevron-${isCol ? 'right' : 'down'}` }),
      fileIcon(f.path),
      h('span', { class: 'name' }, basename(f.path)),
      h('span', { class: 'desc' }, dirname(f.path) === f.path ? '' : dirname(f.path)),
      h('span', { class: 'deco', style: 'color:var(--fg-dim);font-weight:400' }, String(f.matches.length)),
    );
    head.addEventListener('click', () => {
      isCol ? collapsed.delete(f.path) : collapsed.add(f.path);
      renderResults();
    });
    frag.append(head);
    if (isCol) continue;
    for (const m of f.matches) {
      if (rendered++ > MAX_RENDER) break;
      const text = h('span', { class: 'name' });
      let pos = 0;
      for (const [s, e] of m.ranges) {
        text.append(m.text.slice(pos, s), h('mark', null, m.text.slice(s, e)));
        pos = e;
      }
      text.append(m.text.slice(pos));
      const row = h('div', { class: 'row match-line', style: 'padding-left:38px', title: `${m.line}: ${m.text.trim()}` }, text);
      row.addEventListener('click', () => openFile(abs, { preview: true, line: m.line, col: m.col[0], endCol: m.col[1], focus: false }));
      row.addEventListener('dblclick', () => openFile(abs, { preview: false, line: m.line, col: m.col[0], endCol: m.col[1] }));
      frag.append(row);
    }
  }
  if (rendered > MAX_RENDER) frag.append(h('div', { class: 'empty-hint' }, `仅显示前 ${MAX_RENDER} 条，请缩小搜索范围。`));
  results.replaceChildren(frag);
}
