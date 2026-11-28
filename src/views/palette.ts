// Ctrl+P quick open with VSCode-style prefixes: ">" commands, ":" line, "@" symbols.
import { allCommands } from '../core/commands';
import { pushRecent, settings } from '../core/settings';
import { basename, dirname, fuzzy, fuzzyPath, isUnder, join, relative } from '../core/util';
import { getFileList, workspace } from '../core/workspace';
import { activeCodeTab, allTabs, openFile } from '../editor/editors';
import { CodeTab } from '../editor/tab';
import { QPItem, quickPick } from '../ui/quickpick';
import { computeSymbols, symIcon } from './outline';

const recentCommands: string[] = JSON.parse(localStorage.getItem('glance.recentCmds') || '[]');

function commandItems(q: string): QPItem[] {
  const cmds = allCommands().filter((c) => !c.when || c.when());
  const scored = cmds
    .map((c) => ({ c, m: fuzzy(q, c.title) }))
    .filter((x) => x.m)
    .sort((a, b) => {
      if (!q) {
        const ra = recentCommands.indexOf(a.c.id);
        const rb = recentCommands.indexOf(b.c.id);
        if (ra !== rb) return (ra < 0 ? 999 : ra) - (rb < 0 ? 999 : rb);
        return a.c.title.localeCompare(b.c.title, 'zh');
      }
      return b.m!.score - a.m!.score;
    });
  return scored.map(({ c, m }) => ({ label: c.title, highlights: m!.pos, key: c.key, data: { cmd: c } }));
}

function lineItems(q: string): QPItem[] {
  const t = activeCodeTab();
  if (!t) return [{ label: '打开一个文本编辑器以转到行' }];
  const total = t.getState().doc.lines;
  const [l, c] = q.split(/[:,]/).map((s) => parseInt(s, 10));
  if (!l) return [{ label: `当前行：${t.getState().doc.lineAt(t.getState().selection.main.head).number}，输入 1 到 ${total} 之间的行号` }];
  return [{ label: `转到第 ${Math.min(l, total)} 行${c ? `，第 ${c} 列` : ''}`, data: { line: Math.min(l, total), col: c ? c - 1 : 0 } }];
}

let symbolCache: { tab: CodeTab; syms: ReturnType<typeof computeSymbols> } | null = null;
function symbolItems(q: string): QPItem[] {
  const t = activeCodeTab();
  if (!t) return [{ label: '打开一个文本编辑器以转到符号' }];
  if (symbolCache?.tab !== t) symbolCache = { tab: t, syms: computeSymbols(t.getState()) };
  const items = symbolCache.syms
    .map((s) => ({ s, m: fuzzy(q, s.name) }))
    .filter((x) => x.m)
    .sort((a, b) => (q ? b.m!.score - a.m!.score : a.s.from - b.s.from))
    .map(({ s, m }) => ({ label: s.name, highlights: m!.pos, icon: symIcon(s.kind), description: `行 ${s.line}`, data: { line: s.line, col: 0 } }));
  return items.length ? items : [{ label: '没有符号' }];
}

async function fileItems(q: string): Promise<QPItem[]> {
  const root = workspace.root;
  const query = q.trim();
  const openPaths = allTabs().filter((t) => t.path).map((t) => t.path!);
  if (!query) {
    // Recently opened first.
    const recent = [...new Set([...settings.recentFiles, ...openPaths].map((p) => p))]
      .filter((p) => !root || isUnder(p, root))
      .slice(0, 30);
    return recent.map((p) => ({
      label: basename(p),
      description: root ? dirname(relative(root, p)) : dirname(p),
      icon: 'file',
      data: { path: p },
    }));
  }
  // Absolute path or path:line typed directly.
  const lineMatch = /^(.*?)(?::(\d+))?(?::(\d+))?$/.exec(query)!;
  const fq = lineMatch[1];
  const line = lineMatch[2] ? parseInt(lineMatch[2], 10) : undefined;
  if (!root) return [];
  const files = await getFileList();
  const scored: { rel: string; score: number; pos: number[] }[] = [];
  for (const rel of files) {
    const m = fuzzyPath(fq, rel);
    if (m) scored.push({ rel, score: m.score, pos: m.pos });
  }
  scored.sort((a, b) => b.score - a.score || a.rel.length - b.rel.length);
  return scored.slice(0, 80).map(({ rel, pos }) => {
    const slash = rel.lastIndexOf('/');
    return {
      label: rel.slice(slash + 1),
      highlights: pos.filter((p) => p > slash).map((p) => p - slash - 1),
      description: slash > 0 ? rel.slice(0, slash) : '',
      icon: 'file',
      data: { path: join(root, rel), line },
    };
  });
}

export function openPalette(initial = '') {
  const qp = quickPick({
    placeholder: '按名称搜索文件（追加 : 转到行，或用 > 执行命令，@ 转到符号）',
    value: initial,
    items: (q) => {
      if (q.startsWith('>')) return commandItems(q.slice(1).trim());
      if (q.startsWith(':')) return lineItems(q.slice(1).trim());
      if (q.startsWith('@')) return symbolItems(q.slice(1).trim());
      return fileItems(q);
    },
    onActive: (it) => {
      // Live preview while browsing symbols, like VSCode.
      if (qp && qp.input.value.startsWith('@') && it?.data?.line) activeCodeTab()?.revealLine(it.data.line, 0, undefined, false);
    },
    onAccept: (it) => {
      if (!it?.data) return true;
      const d = it.data;
      if (d.cmd) {
        const i = recentCommands.indexOf(d.cmd.id);
        if (i >= 0) recentCommands.splice(i, 1);
        recentCommands.unshift(d.cmd.id);
        localStorage.setItem('glance.recentCmds', JSON.stringify(recentCommands.slice(0, 20)));
        setTimeout(() => d.cmd.run());
      } else if (d.path) {
        openFile(d.path, { line: d.line, preview: false });
        pushRecent('recentFiles', d.path, 30);
      } else if (d.line) {
        activeCodeTab()?.revealLine(d.line, d.col ?? 0);
      }
    },
  });
}
