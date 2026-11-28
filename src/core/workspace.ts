import { api } from '../api';
import { showError } from '../ui/overlays';
import { bus } from './bus';
import { pushRecent } from './settings';
import { basename, norm } from './util';

export const workspace = {
  root: null as string | null,
  get name() {
    return this.root ? basename(this.root) : null;
  },
};

let fileList: string[] | null = null;
let fileListPromise: Promise<string[]> | null = null;

export async function openFolder(path: string | null) {
  if (path) {
    const info = await api.pathInfo(path).catch(() => null);
    if (!info?.exists || !info.is_dir) {
      showError(`文件夹不存在：${path}`);
      return;
    }
    path = norm(info.path);
    pushRecent('recent', path);
    api.previewAllow(path).catch(() => {});
    api.watchRoot(path).catch((e) => console.warn('watch failed', e));
  }
  workspace.root = path;
  fileList = null;
  bus.emit('workspace-changed', path);
}

/** Cached relative file list for quick open; refreshed lazily after fs changes. */
export function getFileList(): Promise<string[]> {
  if (!workspace.root) return Promise.resolve([]);
  if (fileList) return Promise.resolve(fileList);
  if (!fileListPromise) {
    const root = workspace.root;
    fileListPromise = api
      .listFiles(root)
      .then((l) => {
        if (workspace.root === root) fileList = l;
        return l;
      })
      .catch(() => [])
      .finally(() => (fileListPromise = null));
  }
  return fileListPromise;
}

bus.on('fs-change', (e) => {
  // Only creations/deletions matter for the list, but we can't tell cheaply: invalidate.
  if (e.overflow || e.paths.length) fileList = null;
});
