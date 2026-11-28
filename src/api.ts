// Typed wrappers around the Rust commands.
import { Channel, invoke } from '@tauri-apps/api/core';

export interface DirEntry {
  name: string;
  path: string;
  is_dir: boolean;
}
export interface FileContent {
  text: string;
  encoding: string;
  bom: boolean;
  eol: 'LF' | 'CRLF';
  binary: boolean;
  size: number;
}
export interface LineMatch {
  line: number;
  text: string;
  ranges: [number, number][];
  col: [number, number];
}
export interface FileMatches {
  path: string;
  matches: LineMatch[];
}
export interface SearchResult {
  files: FileMatches[];
  total: number;
  truncated: boolean;
  cancelled: boolean;
}
export interface StatusFile {
  path: string;
  orig_path: string | null;
  x: string;
  y: string;
}
export interface GitStatus {
  is_repo: boolean;
  root: string;
  branch: string;
  detached: boolean;
  upstream: string | null;
  ahead: number;
  behind: number;
  files: StatusFile[];
}
export interface Commit {
  hash: string;
  short: string;
  author: string;
  email: string;
  time: number;
  subject: string;
  refs: string;
}
export interface CommitFile {
  status: string;
  path: string;
  orig_path: string | null;
}
export interface Branch {
  name: string;
  current: boolean;
  remote: boolean;
}
export interface Shell {
  id: string;
  name: string;
  path: string;
  args: string[];
}
export type PtyEvent = { type: 'data'; data: string } | { type: 'exit'; data: number | null };

export const api = {
  listDir: (path: string) => invoke<DirEntry[]>('list_dir', { path }),
  readFile: (path: string, encoding?: string, force?: boolean) =>
    invoke<FileContent>('read_file', { path, encoding, force }),
  writeFile: (path: string, text: string, encoding: string, bom: boolean, eol: string) =>
    invoke<void>('write_file', { path, text, encoding, bom, eol }),
  createFile: (path: string) => invoke<void>('create_file', { path }),
  createDir: (path: string) => invoke<void>('create_dir', { path }),
  renamePath: (from: string, to: string) => invoke<void>('rename_path', { from, to }),
  deletePath: (paths: string[]) => invoke<void>('delete_path', { paths }),
  pathInfo: (path: string) => invoke<{ exists: boolean; is_dir: boolean; path: string }>('path_info', { path }),
  revealInExplorer: (path: string) => invoke<void>('reveal_in_explorer', { path }),
  openExternal: (url: string) => invoke<void>('open_external', { url }),
  startupArgs: () => invoke<string[]>('startup_args'),

  listFiles: (root: string) => invoke<string[]>('list_files', { root }),
  searchText: (o: {
    root: string;
    query: string;
    regex: boolean;
    caseSensitive: boolean;
    wholeWord: boolean;
    include?: string;
    exclude?: string;
    maxResults?: number;
  }) => invoke<SearchResult>('search_text', o),

  gitStatus: (cwd: string) => invoke<GitStatus>('git_status', { cwd }),
  gitShow: (root: string, path: string, rev: string) => invoke<string>('git_show', { root, path, rev }),
  gitStage: (root: string, paths: string[]) => invoke<void>('git_stage', { root, paths }),
  gitUnstage: (root: string, paths: string[]) => invoke<void>('git_unstage', { root, paths }),
  gitDiscard: (root: string, tracked: string[], untracked: string[]) =>
    invoke<void>('git_discard', { root, tracked, untracked }),
  gitCommit: (root: string, message: string, amend: boolean, all: boolean) =>
    invoke<string>('git_commit', { root, message, amend, all }),
  gitLog: (root: string, limit: number, path?: string) => invoke<Commit[]>('git_log', { root, limit, path }),
  gitCommitFiles: (root: string, hash: string) => invoke<CommitFile[]>('git_commit_files', { root, hash }),
  gitBranches: (root: string) => invoke<Branch[]>('git_branches', { root }),
  gitCheckout: (root: string, branch: string, remote: boolean) =>
    invoke<void>('git_checkout', { root, branch, remote }),
  gitCreateBranch: (root: string, name: string) => invoke<void>('git_create_branch', { root, name }),
  gitInit: (cwd: string) => invoke<void>('git_init', { cwd }),
  gitRemoteOp: (root: string, op: 'pull' | 'push' | 'fetch') => invoke<string>('git_remote_op', { root, op }),

  ptyShells: () => invoke<Shell[]>('pty_shells'),
  ptySpawn: (shell: string, args: string[], cwd: string | undefined, cols: number, rows: number, onEvent: Channel<PtyEvent>) =>
    invoke<number>('pty_spawn', { shell, args, cwd, cols, rows, onEvent }),
  ptyWrite: (id: number, data: string) => invoke<void>('pty_write', { id, data }),
  ptyResize: (id: number, cols: number, rows: number) => invoke<void>('pty_resize', { id, cols, rows }),
  ptyKill: (id: number) => invoke<void>('pty_kill', { id }),

  watchRoot: (path: string) => invoke<void>('watch_root', { path }),
  previewAllow: (path: string) => invoke<void>('preview_allow', { path }),
};

export { Channel };
