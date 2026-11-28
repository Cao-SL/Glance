import '@vscode/codicons/dist/codicon.css';
import './styles.css';
import { listen } from '@tauri-apps/api/event';
import { getCurrentWebview } from '@tauri-apps/api/webview';
import { getCurrentWindow } from '@tauri-apps/api/window';
import { api } from './api';
import { bus } from './core/bus';
import { handleKey, register, run } from './core/commands';
import { gitState, refreshGit } from './core/git';
import { applyAppearance, loadSession, saveSession, settings, setSetting } from './core/settings';
import { h, icon, isUnder, samePath, makeSash, relative } from './core/util';
import { openFolder, workspace } from './core/workspace';
import {
  activeCodeTab,
  activeGroup,
  activeTab,
  allTabs,
  closeTab,
  closeTabs,
  cycleTab,
  ensureGroup,
  focusGroup,
  groups,
  initEditors,
  moveTab,
  newUntitled,
  openFile,
  openPreview,
  reopenClosed,
  saveAll,
  saveTab,
  splitActive,
} from './editor/editors';
import { CodeTab, Tab } from './editor/tab';
import { confirmDialog, toast } from './ui/overlays';
import { createExplorer, pickFile, pickFolder, reveal } from './views/explorer';
import { checkoutBranch, createBranch, createGitView, onGitBadge, showHistory } from './views/git';
import { createOutline, render as renderOutline } from './views/outline';
import { openPalette } from './views/palette';
import { createSearch, focusSearch } from './views/search';
import { createStatusBar, pickLanguage, toggleTheme } from './views/statusbar';
import { createPanel, isPanelOpen, killAllTerminals, newTerminal, togglePanel, toggleTerminalFocus } from './views/terminal';

const appWindow = getCurrentWindow();
applyAppearance();

/* ───────────── Layout ───────────── */

type ViewId = 'explorer' | 'search' | 'scm' | 'outline';
const views: Record<ViewId, { el: HTMLElement; act: HTMLElement }> = {} as any;
let currentView: ViewId = 'explorer';

const sidebar = h('div', { class: 'sidebar' });
const activity = h('div', { class: 'activitybar' });
const scmBadge = h('span', { class: 'badge hidden' });

function addView(id: ViewId, ic: string, title: string, el: HTMLElement, extra?: HTMLElement) {
  const act = h('div', { class: 'act', title }, icon(ic), extra ?? null);
  act.addEventListener('click', () => {
    if (currentView === id && settings.sidebarVisible) toggleSidebar(false);
    else showView(id);
  });
  activity.append(act);
  el.classList.add('hidden');
  sidebar.append(el);
  views[id] = { el, act };
}

addView('explorer', 'files', '资源管理器 (Ctrl+Shift+E)', createExplorer());
addView('search', 'search', '搜索 (Ctrl+Shift+F)', createSearch());
addView('scm', 'source-control', '源代码管理 (Ctrl+Shift+G)', createGitView(), scmBadge);
addView('outline', 'list-tree', '大纲 (Ctrl+Shift+O)', createOutline());
activity.append(
  h('div', { class: 'spacer' }),
  (() => {
    const a = h('div', { class: 'act', title: '命令面板 (Ctrl+Shift+P)' }, icon('settings-gear'));
    a.addEventListener('click', () => openPalette('>'));
    return a;
  })(),
);
onGitBadge((n) => {
  scmBadge.textContent = n > 99 ? '99+' : String(n);
  scmBadge.classList.toggle('hidden', !n);
});

function showView(id: ViewId) {
  currentView = id;
  for (const [k, v] of Object.entries(views)) {
    v.el.classList.toggle('hidden', k !== id);
    v.act.classList.toggle('active', k === id && settings.sidebarVisible);
  }
  toggleSidebar(true);
  if (id === 'outline') renderOutline();
  if (id === 'scm') refreshGit();
  saveSessionSoon();
}

function toggleSidebar(show = !settings.sidebarVisible) {
  if (show !== settings.sidebarVisible) setSetting('sidebarVisible', show);
  sidebar.classList.toggle('hidden', !show);
  sideSash.classList.toggle('hidden', !show);
  for (const [k, v] of Object.entries(views)) v.act.classList.toggle('active', show && k === currentView);
}

const sideSash = h('div', { class: 'sash-v' });
makeSash(
  sideSash,
  'x',
  (d) => {
    settings.sidebarWidth = Math.max(160, Math.min(800, settings.sidebarWidth + d));
    document.documentElement.style.setProperty('--sidebar-w', `${settings.sidebarWidth}px`);
  },
  () => setSetting('sidebarWidth', settings.sidebarWidth),
);

const editorArea = h('div', { class: 'editor-area' });
const panelSash = h('div', { class: 'sash-h hidden' });
const panel = createPanel((open) => {
  panelSash.classList.toggle('hidden', !open);
  saveSessionSoon();
});
makeSash(
  panelSash,
  'y',
  (d) => {
    settings.panelHeight = Math.max(80, Math.min(window.innerHeight - 160, settings.panelHeight - d));
    document.documentElement.style.setProperty('--panel-h', `${settings.panelHeight}px`);
  },
  () => setSetting('panelHeight', settings.panelHeight),
);
const main = h('div', { class: 'main' }, editorArea, panelSash, panel);
const app = document.getElementById('app')!;
app.append(h('div', { class: 'workbench' }, activity, sidebar, sideSash, main), createStatusBar());
initEditors(editorArea);
toggleSidebar(settings.sidebarVisible);
showView('explorer');
if (!settings.sidebarVisible) toggleSidebar(false);

/* ───────────── Commands ───────────── */

const hasEditor = () => !!activeCodeTab();
const isMdOrHtml = () => {
  const p = activeTab()?.path;
  return !!p && /\.(md|markdown|mdx|html?|svg)$/i.test(p);
};
function zoom(delta: number) {
  setSetting('fontSize', delta ? Math.max(8, Math.min(40, settings.fontSize + delta)) : 14);
  applyAppearance();
}

register(
  { id: 'workbench.quickOpen', title: '转到文件…', key: 'Ctrl+P', global: true, run: () => openPalette() },
  { id: 'workbench.commandPalette', title: '显示所有命令', key: 'Ctrl+Shift+P', global: true, run: () => openPalette('>') },
  { id: 'workbench.commandPalette2', title: '显示所有命令', key: 'F1', global: true, hidden: true, run: () => openPalette('>') },
  { id: 'workbench.openFolder', title: '文件: 打开文件夹…', key: 'Ctrl+K Ctrl+O', run: () => pickFolder() },
  { id: 'workbench.openFile', title: '文件: 打开文件…', key: 'Ctrl+O', run: () => pickFile() },
  { id: 'workbench.closeFolder', title: '文件: 关闭文件夹', when: () => !!workspace.root, run: () => openFolder(null) },
  { id: 'workbench.newFile', title: '文件: 新建文本文件', key: 'Ctrl+N', run: () => newUntitled() },
  { id: 'workbench.save', title: '文件: 保存', key: 'Ctrl+S', run: () => activeTab() && saveTab(activeTab()!) },
  { id: 'workbench.saveAs', title: '文件: 另存为…', key: 'Ctrl+Shift+S', run: () => activeTab() && saveTab(activeTab()!, true) },
  { id: 'workbench.saveAll', title: '文件: 全部保存', key: 'Ctrl+K S', run: () => saveAll() },
  { id: 'workbench.closeTab', title: '视图: 关闭编辑器', key: 'Ctrl+W', run: () => closeTab() },
  { id: 'workbench.closeTab2', title: '视图: 关闭编辑器', key: 'Ctrl+F4', hidden: true, run: () => closeTab() },
  { id: 'workbench.closeAll', title: '视图: 关闭所有编辑器', key: 'Ctrl+K Ctrl+W', run: () => closeTabs(allTabs()) },
  { id: 'workbench.reopenClosed', title: '视图: 重新打开已关闭的编辑器', key: 'Ctrl+Shift+T', run: () => reopenClosed() },
  { id: 'workbench.nextTab', title: '视图: 下一个编辑器', key: 'Ctrl+Tab', run: () => cycleTab(1) },
  { id: 'workbench.prevTab', title: '视图: 上一个编辑器', key: 'Ctrl+Shift+Tab', run: () => cycleTab(-1) },
  { id: 'workbench.nextTab2', title: '', key: 'Ctrl+PageDown', hidden: true, run: () => cycleTab(1) },
  { id: 'workbench.prevTab2', title: '', key: 'Ctrl+PageUp', hidden: true, run: () => cycleTab(-1) },
  { id: 'workbench.split', title: '视图: 向右拆分编辑器', key: 'Ctrl+\\', run: () => splitActive() },
  { id: 'workbench.focusGroup1', title: '视图: 聚焦第一个编辑组', key: 'Ctrl+1', run: () => focusGroup(0) },
  { id: 'workbench.focusGroup2', title: '视图: 聚焦第二个编辑组', key: 'Ctrl+2', run: () => focusGroup(1) },
  { id: 'workbench.toggleSidebar', title: '视图: 切换侧边栏', key: 'Ctrl+B', global: true, run: () => toggleSidebar() },
  { id: 'workbench.togglePanel', title: '视图: 切换面板', key: 'Ctrl+J', global: true, run: () => togglePanel() },
  { id: 'terminal.toggle', title: '终端: 切换终端', key: 'Ctrl+`', global: true, run: () => toggleTerminalFocus() },
  { id: 'terminal.new', title: '终端: 新建终端', key: 'Ctrl+Shift+`', global: true, run: () => newTerminal() },
  { id: 'workbench.view.explorer', title: '视图: 显示资源管理器', key: 'Ctrl+Shift+E', global: true, run: () => showView('explorer') },
  {
    id: 'workbench.view.search',
    title: '搜索: 在文件中查找',
    key: 'Ctrl+Shift+F',
    global: true,
    run: () => {
      showView('search');
      focusSearch();
    },
  },
  { id: 'workbench.view.scm', title: '视图: 显示源代码管理', key: 'Ctrl+Shift+G', global: true, run: () => showView('scm') },
  { id: 'workbench.view.outline', title: '视图: 显示大纲', run: () => showView('outline') },
  { id: 'workbench.gotoLine', title: '转到行/列…', key: 'Ctrl+G', when: hasEditor, run: () => openPalette(':') },
  { id: 'workbench.gotoSymbol', title: '转到编辑器中的符号…', key: 'Ctrl+Shift+O', when: hasEditor, run: () => openPalette('@') },
  { id: 'markdown.preview', title: 'Markdown/HTML: 打开预览', key: 'Ctrl+Shift+V', when: isMdOrHtml, run: () => openPreview(activeTab()!.path!, false) },
  { id: 'markdown.previewSide', title: 'Markdown/HTML: 在侧边打开预览', key: 'Ctrl+K V', when: isMdOrHtml, run: () => openPreview(activeTab()!.path!, true) },
  {
    id: 'editor.toggleWordWrap',
    title: '查看: 切换自动换行',
    key: 'Alt+Z',
    run: () => setSetting('wordWrap', !settings.wordWrap),
  },
  { id: 'editor.zoomIn', title: '视图: 放大编辑器字体', key: 'Ctrl+=', global: true, run: () => zoom(1) },
  { id: 'editor.zoomOut', title: '视图: 缩小编辑器字体', key: 'Ctrl+-', global: true, run: () => zoom(-1) },
  { id: 'editor.zoomReset', title: '视图: 重置编辑器字体大小', key: 'Ctrl+0', global: true, run: () => zoom(0) },
  { id: 'workbench.toggleTheme', title: '首选项: 切换深色/浅色主题', run: () => toggleTheme() },
  { id: 'editor.changeLanguage', title: '更改语言模式', key: 'Ctrl+K M', when: hasEditor, run: () => pickLanguage() },
  {
    id: 'files.toggleAutoSave',
    title: '文件: 切换自动保存',
    run: () => {
      setSetting('autoSave', !settings.autoSave);
      toast(`自动保存已${settings.autoSave ? '开启' : '关闭'}`);
    },
  },
  {
    id: 'file.revealInOS',
    title: '文件: 在文件资源管理器中显示活动文件',
    key: 'Shift+Alt+R',
    when: () => !!activeTab()?.path,
    run: () => api.revealInExplorer(activeTab()!.path!),
  },
  {
    id: 'file.copyPath',
    title: '文件: 复制活动文件的路径',
    key: 'Shift+Alt+C',
    when: () => !!activeTab()?.path,
    run: () => navigator.clipboard.writeText(activeTab()!.path!.replace(/\//g, '\\')),
  },
  {
    id: 'file.copyRelativePath',
    title: '文件: 复制活动文件的相对路径',
    when: () => !!activeTab()?.path && !!workspace.root,
    run: () => navigator.clipboard.writeText(relative(workspace.root!, activeTab()!.path!)),
  },
  {
    id: 'file.revealInSidebar',
    title: '文件: 在资源管理器视图中显示活动文件',
    when: () => !!activeTab()?.path,
    run: () => {
      showView('explorer');
      reveal(activeTab()!.path!);
    },
  },
  { id: 'git.refresh', title: 'Git: 刷新', run: () => refreshGit() },
  { id: 'git.checkout', title: 'Git: 签出到…', run: () => checkoutBranch() },
  { id: 'git.createBranch', title: 'Git: 创建分支…', when: () => !!gitState, run: () => createBranch() },
  { id: 'git.history', title: 'Git: 查看提交历史', when: () => !!gitState, run: () => showHistory() },
  { id: 'git.pull', title: 'Git: 拉取', when: () => !!gitState, run: () => remoteOp('pull') },
  { id: 'git.push', title: 'Git: 推送', when: () => !!gitState, run: () => remoteOp('push') },
  { id: 'git.fetch', title: 'Git: 抓取', when: () => !!gitState, run: () => remoteOp('fetch') },
  { id: 'git.commit', title: 'Git: 提交', when: () => !!gitState, run: () => showView('scm') },
  {
    id: 'workbench.reload',
    title: '开发人员: 重新加载窗口',
    run: async () => {
      if (allTabs().some((t) => t.dirty)) {
        const r = await confirmDialog('有未保存的更改', '重新加载会丢失这些更改。', ['重新加载', '取消'], 1);
        if (r !== 0) return;
      }
      persistSession();
      killAllTerminals();
      location.reload();
    },
  },
);

async function remoteOp(op: 'pull' | 'push' | 'fetch') {
  if (!gitState) return;
  const close = toast(`Git ${op}…`, 'info', [], 0);
  try {
    const out = await api.gitRemoteOp(gitState.root, op);
    toast(`Git ${op} 完成${out.trim() ? '\n' + out.trim().slice(0, 400) : ''}`);
  } catch (e) {
    toast(String(e), 'error');
  } finally {
    close();
    refreshGit();
  }
}

/* ───────────── Keyboard & browser defaults ───────────── */

window.addEventListener(
  'keydown',
  (e) => {
    const inTerminal = !!(document.activeElement as HTMLElement | null)?.closest('.panel');
    if (handleKey(e, inTerminal)) return;
    // Suppress WebView defaults that make no sense in an editor.
    if ((e.ctrlKey && (e.key === 'r' || e.key === 'R')) || e.key === 'F5' || (e.ctrlKey && e.key === 'p')) e.preventDefault();
  },
  true,
);
window.addEventListener(
  'wheel',
  (e) => {
    if (e.ctrlKey) {
      e.preventDefault();
      zoom(e.deltaY < 0 ? 1 : -1);
    }
  },
  { passive: false },
);
document.addEventListener('contextmenu', (e) => {
  const t = e.target as HTMLElement;
  if (!t.closest('input, textarea, .cm-content, .markdown-body')) e.preventDefault();
});

/* ───────────── Title, theme, session ───────────── */

function updateTitle() {
  const t = activeTab();
  const parts = [t ? `${t.dirty ? '● ' : ''}${t.title}` : null, workspace.name, 'Glance'].filter(Boolean);
  appWindow.setTitle(parts.join(' - ')).catch(() => {});
}
bus.on('active-editor-changed', updateTitle);
bus.on('tabs-changed', updateTitle);
bus.on('workspace-changed', updateTitle);
const syncTheme = () => appWindow.setTheme(settings.theme).catch(() => {});
bus.on('settings-changed', (k) => {
  if (k === 'theme') {
    applyAppearance();
    syncTheme();
  }
});
syncTheme();

function persistSession() {
  const tabs = groups.flatMap((g) => g.tabs.filter((t) => t.restorable && t.path).map((t) => ({ path: t.path!, group: g.index })));
  const a = activeTab();
  saveSession({
    root: workspace.root,
    tabs,
    active: a?.path ? { path: a.path, group: activeGroup.index } : null,
    panelOpen: isPanelOpen(),
    view: currentView,
  });
}
// Function declaration (hoisted): showView() runs at module init, long before this line.
let sessionTimer = 0;
let sessionReady = false; // don't overwrite the stored session while it is being restored
function saveSessionSoon() {
  if (!sessionReady) return;
  clearTimeout(sessionTimer);
  sessionTimer = window.setTimeout(persistSession, 500);
}
bus.on('tabs-changed', saveSessionSoon);
bus.on('active-editor-changed', saveSessionSoon);
bus.on('workspace-changed', saveSessionSoon);

/* ───────────── Backend events ───────────── */

listen<{ paths: string[]; git: boolean; overflow: boolean }>('fs-change', (e) => bus.emit('fs-change', e.payload));

let dropOverlay: HTMLElement | null = null;
getCurrentWebview()
  .onDragDropEvent(async (e) => {
    const p = e.payload;
    if (p.type === 'enter' || p.type === 'over') {
      if (!dropOverlay) {
        dropOverlay = h('div', { class: 'drop-overlay' });
        document.body.append(dropOverlay);
      }
    } else {
      dropOverlay?.remove();
      dropOverlay = null;
      if (p.type === 'drop') {
        for (const path of p.paths) {
          const info = await api.pathInfo(path).catch(() => null);
          if (!info) continue;
          if (info.is_dir) await openFolder(info.path);
          else await openFile(info.path, { preview: false });
        }
      }
    }
  })
  .catch(() => {});

appWindow
  .onCloseRequested(async (event) => {
    persistSession();
    const dirty = allTabs().filter((t) => t.dirty);
    if (dirty.length) {
      event.preventDefault();
      const r = await confirmDialog(
        `是否要保存对 ${dirty.length} 个文件的更改？`,
        dirty.map((t) => t.title).join('\n'),
        ['全部保存', '不保存', '取消'],
        0,
      );
      if (r === 0) {
        for (const t of dirty) if (!(await saveTab(t))) return;
      } else if (r !== 1) return;
      killAllTerminals();
      await appWindow.destroy();
      return;
    }
    killAllTerminals();
  })
  .catch(() => {});

/* ───────────── Startup ───────────── */

async function start() {
  const args = await api.startupArgs().catch(() => [] as string[]);
  const s = loadSession();
  if (args.length) {
    const info = await api.pathInfo(args[0]).catch(() => null);
    // Reopening the last folder restores its tabs (like VSCode); anything else opens fresh.
    const sameRoot = info?.is_dir && s?.root && samePath(info.path, s.root);
    if (info?.exists && !sameRoot) {
      if (info.is_dir) await openFolder(info.path);
      else await openFile(info.path, { preview: false });
      return;
    }
  }
  if (!s) return;
  if (s.root) await openFolder(s.root);
  if (s.view && s.view in views) showView(s.view as ViewId);
  if (!settings.sidebarVisible) toggleSidebar(false);
  const right: Tab[] = [];
  for (const t of s.tabs) {
    if (s.root && !isUnder(t.path, s.root)) continue;
    const info = await api.pathInfo(t.path).catch(() => null);
    if (!info?.exists) continue;
    const tab = await openFile(t.path, { group: groups[0], focus: false, preview: false });
    if (tab && t.group > 0) right.push(tab);
  }
  if (right.length && right.length < groups[0].tabs.length) {
    const g1 = ensureGroup(1);
    for (const tab of right) moveTab(tab, g1, g1.tabs.length);
  }
  if (s.active) {
    const t = allTabs().find((x) => x.path === s.active!.path);
    if (t) t.group.activate(t);
  }
  if (s.panelOpen) togglePanel(true);
}

start()
  .catch((e) => console.error('session restore failed', e))
  .finally(() => {
    sessionReady = true;
    updateTitle();
    saveSessionSoon();
  });

// Expose for debugging in devtools.
(window as any).glance = { activeTab, allTabs, CodeTab, run };
