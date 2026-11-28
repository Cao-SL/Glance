import { bus } from '../core/bus';
import { run } from '../core/commands';
import { gitState } from '../core/git';
import { settings, setSetting } from '../core/settings';
import { debounce, h, icon } from '../core/util';
import { workspace } from '../core/workspace';
import { activeCodeTab, activeTab } from '../editor/editors';
import { findLanguageByName, languages } from '../editor/languages';
import { confirmDialog, showError } from '../ui/overlays';
import { pick, QPItem } from '../ui/quickpick';

let bar: HTMLElement;

function item(ic: string | null, text: string, title: string, onClick?: () => void) {
  const el = h('div', { class: 'sb-item', title }, ic ? icon(ic) : null, text ? h('span', null, text) : null);
  if (onClick) el.addEventListener('click', onClick);
  return el;
}

export function createStatusBar(): HTMLElement {
  bar = h('div', { class: 'statusbar' });
  const update = debounce(render, 30);
  bus.on('editor-updated', update);
  bus.on('active-editor-changed', update);
  bus.on('git-status', update);
  bus.on('workspace-changed', update);
  bus.on('tabs-changed', update);
  bus.on('settings-changed', update);
  render();
  return bar;
}

function render() {
  const left: HTMLElement[] = [];
  const right: HTMLElement[] = [];
  bar.classList.toggle('no-folder', !workspace.root);
  const g = gitState;
  if (g) {
    left.push(item(g.detached ? 'git-commit' : 'git-branch', g.branch + (g.files.length ? '*' : ''), '切换分支', () => run('git.checkout')));
    if (g.upstream) {
      left.push(item('sync', `${g.behind}↓ ${g.ahead}↑`, `与 ${g.upstream} 同步：拉取 / 推送`, () => run(g.behind ? 'git.pull' : 'git.push')));
    }
  }
  const t = activeCodeTab();
  if (t) {
    const st = t.getState();
    const sel = st.selection.main;
    const line = st.doc.lineAt(sel.head);
    const selLen = st.selection.ranges.reduce((n, r) => n + (r.to - r.from), 0);
    const multi = st.selection.ranges.length > 1 ? `（${st.selection.ranges.length} 个选区）` : selLen ? `（已选择 ${selLen}）` : '';
    right.push(item(null, `行 ${line.number}，列 ${sel.head - line.from + 1}${multi}`, '转到行 (Ctrl+G)', () => run('workbench.gotoLine')));
    right.push(item(null, `${t.useTabs ? '制表符长度' : '空格'}: ${t.tabSize}`, '选择缩进', () => pickIndent()));
    right.push(item(null, t.encoding.toUpperCase() + (t.bom ? ' with BOM' : ''), '选择编码', () => pickEncoding()));
    right.push(item(null, t.eol, '选择行尾序列', () => pickEol()));
    right.push(item(null, t.langDesc?.name ?? '纯文本', '选择语言模式', () => pickLanguage()));
    if (t.large) right.push(item('warning', '大文件', '已关闭部分功能以保证性能'));
  } else if (activeTab()) {
    right.push(item(null, activeTab()!.title, ''));
  }
  right.push(item(settings.theme === 'dark' ? 'color-mode' : 'color-mode', '', '切换深色 / 浅色主题', () => run('workbench.toggleTheme')));
  bar.replaceChildren(...left, h('div', { class: 'spacer' }), ...right);
}

async function pickIndent() {
  const t = activeCodeTab();
  if (!t) return;
  const items: QPItem[] = [
    ...[2, 4, 8].map((n) => ({ label: `使用空格缩进：${n}`, data: { tabs: false, n } })),
    { label: '', separator: true },
    ...[2, 4, 8].map((n) => ({ label: `使用制表符缩进，长度：${n}`, data: { tabs: true, n } })),
  ];
  const it = await pick(items, '选择缩进方式', false);
  if (it) t.setIndent(it.data.tabs, it.data.n);
}

const ENCODINGS = ['UTF-8', 'UTF-16LE', 'UTF-16BE', 'GBK', 'gb18030', 'Big5', 'Shift_JIS', 'EUC-JP', 'EUC-KR', 'windows-1252', 'ISO-8859-1', 'KOI8-R'];

async function pickEncoding() {
  const t = activeCodeTab();
  if (!t || !t.path) return;
  const action = await pick(
    [
      { label: '通过编码重新打开', icon: 'refresh', data: 'reopen' },
      { label: '通过编码保存', icon: 'save', data: 'save' },
    ],
    '选择操作',
  );
  if (!action) return;
  const enc = await pick(
    [
      ...ENCODINGS.map((e) => ({ label: e, description: e.toLowerCase() === t.encoding.toLowerCase() ? '当前' : '', data: e })),
      ...(action.data === 'save' ? [{ label: 'UTF-8 with BOM', data: 'UTF-8+BOM' }] : []),
    ],
    action.data === 'reopen' ? '选择用于重新打开文件的编码' : '选择用于保存文件的编码',
  );
  if (!enc) return;
  if (action.data === 'reopen') {
    if (t.dirty) {
      const r = await confirmDialog('文件有未保存的更改', '重新打开会丢弃这些更改。', ['重新打开', '取消'], 1);
      if (r !== 0) return;
    }
    t.reloadFromDisk(enc.data).catch((e) => showError(e));
  } else {
    t.encoding = enc.data === 'UTF-8+BOM' ? 'UTF-8' : enc.data;
    t.bom = enc.data === 'UTF-8+BOM' || (t.encoding.startsWith('UTF-16') && t.bom);
    t.save().catch((e) => showError(e));
    bus.emit('editor-updated');
  }
}

async function pickEol() {
  const t = activeCodeTab();
  if (!t) return;
  const it = await pick(
    [
      { label: 'LF', description: 'Unix / macOS', data: 'LF' },
      { label: 'CRLF', description: 'Windows', data: 'CRLF' },
    ],
    '选择行尾序列',
    false,
  );
  if (!it || it.data === t.eol) return;
  t.eol = it.data as 'LF' | 'CRLF';
  t.dirty = true;
  bus.emit('tabs-changed');
  bus.emit('editor-updated');
}

export async function pickLanguage() {
  const t = activeCodeTab();
  if (!t) return;
  const items: QPItem[] = [
    { label: '纯文本', data: null },
    ...languages
      .map((l) => ({ label: l.name, description: l.extensions.slice(0, 4).map((e) => '.' + e).join(' '), data: l.name }))
      .sort((a, b) => a.label.localeCompare(b.label)),
  ];
  const it = await pick(items, '选择语言模式');
  if (!it) return;
  t.setLanguage(it.data ? findLanguageByName(it.data) : null);
}

export function toggleTheme() {
  setSetting('theme', settings.theme === 'dark' ? 'light' : 'dark');
}
