// Shared git status state (used by the SCM view, explorer decorations and status bar).
import { api, GitStatus, StatusFile } from '../api';
import { bus } from './bus';
import { debounce, dirname, join, norm } from './util';
import { workspace } from './workspace';

export let gitState: GitStatus | null = null;
/** lower-case absolute path → decoration class (git-M / git-A / ...). */
export const fileDeco = new Map<string, { cls: string; letter: string }>();
export const dirDeco = new Set<string>();

let running = false;
let again = false;

export async function refreshGit() {
  const root = workspace.root;
  if (!root) {
    gitState = null;
    fileDeco.clear();
    dirDeco.clear();
    bus.emit('git-status', null);
    return;
  }
  if (running) {
    again = true;
    return;
  }
  running = true;
  try {
    const st = await api.gitStatus(root);
    if (workspace.root !== root) return;
    gitState = st.is_repo ? st : null;
    rebuildDeco();
    bus.emit('git-status', gitState);
  } catch (e) {
    console.warn('git status failed', e);
  } finally {
    running = false;
    if (again) {
      again = false;
      refreshGit();
    }
  }
}

export const refreshGitSoon = debounce(refreshGit, 400);

export function decoFor(f: StatusFile): { cls: string; letter: string } {
  if (f.x === 'U' || f.y === 'U' || (f.x === 'A' && f.y === 'A') || (f.x === 'D' && f.y === 'D')) return { cls: 'git-C', letter: '!' };
  if (f.y === '?') return { cls: 'git-A', letter: 'U' };
  const c = f.y !== '.' ? f.y : f.x;
  if (c === 'A') return { cls: 'git-A', letter: 'A' };
  if (c === 'D') return { cls: 'git-D', letter: 'D' };
  if (c === 'R' || c === 'C') return { cls: 'git-A', letter: 'R' };
  return { cls: 'git-M', letter: 'M' };
}

function rebuildDeco() {
  fileDeco.clear();
  dirDeco.clear();
  if (!gitState) return;
  const root = norm(gitState.root);
  for (const f of gitState.files) {
    const abs = join(root, f.path).toLowerCase();
    fileDeco.set(abs, decoFor(f));
    let d = dirname(abs);
    while (d.length >= root.length && !dirDeco.has(d)) {
      dirDeco.add(d);
      const p = dirname(d);
      if (p === d) break;
      d = p;
    }
  }
}

bus.on('workspace-changed', () => refreshGit());
bus.on('fs-change', () => refreshGitSoon());
bus.on('file-saved', () => refreshGitSoon());
window.addEventListener('focus', () => refreshGitSoon());
