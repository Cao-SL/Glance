// Lightweight file icons: a codicon + a colour per file type (no icon-theme assets to load).
import { basename, extname, h } from '../core/util';

const C = {
  ts: '#3178c6',
  js: '#e8d44d',
  json: '#cbcb41',
  html: '#e44d26',
  css: '#42a5f5',
  md: '#519aba',
  py: '#3572a5',
  rs: '#dea584',
  go: '#00add8',
  java: '#b07219',
  c: '#659ad2',
  cs: '#68217a',
  img: '#a074c4',
  cfg: '#6d8086',
  sh: '#89e051',
  vue: '#41b883',
  git: '#f05033',
  sql: '#e38c00',
  xml: '#e37933',
  lock: '#8a8a8a',
};

const BY_EXT: Record<string, [string, string]> = {
  ts: ['file-code', C.ts], tsx: ['file-code', C.ts], mts: ['file-code', C.ts], cts: ['file-code', C.ts],
  js: ['file-code', C.js], jsx: ['file-code', C.js], mjs: ['file-code', C.js], cjs: ['file-code', C.js],
  json: ['json', C.json], jsonc: ['json', C.json], json5: ['json', C.json],
  html: ['code', C.html], htm: ['code', C.html], vue: ['file-code', C.vue], svelte: ['file-code', C.html],
  css: ['symbol-color', C.css], scss: ['symbol-color', '#c6538c'], less: ['symbol-color', C.css], sass: ['symbol-color', '#c6538c'],
  md: ['markdown', C.md], mdx: ['markdown', C.md], markdown: ['markdown', C.md], txt: ['file', C.cfg], log: ['output', C.cfg],
  py: ['file-code', C.py], pyw: ['file-code', C.py], ipynb: ['notebook', '#f37626'],
  rs: ['file-code', C.rs], go: ['file-code', C.go], java: ['file-code', C.java], kt: ['file-code', '#a97bff'], scala: ['file-code', '#c22d40'],
  c: ['file-code', C.c], h: ['file-code', C.c], cpp: ['file-code', '#f34b7d'], cc: ['file-code', '#f34b7d'], hpp: ['file-code', '#f34b7d'], cxx: ['file-code', '#f34b7d'],
  cs: ['file-code', C.cs], fs: ['file-code', '#378bba'], vb: ['file-code', '#945db7'],
  php: ['file-code', '#777bb4'], rb: ['ruby', '#cc342d'], swift: ['file-code', '#f05138'], dart: ['file-code', '#00b4ab'], lua: ['file-code', '#000080'],
  sh: ['terminal', C.sh], bash: ['terminal', C.sh], zsh: ['terminal', C.sh], ps1: ['terminal', '#012456'], psm1: ['terminal', '#012456'], bat: ['terminal', '#c1f12e'], cmd: ['terminal', '#c1f12e'],
  png: ['file-media', C.img], jpg: ['file-media', C.img], jpeg: ['file-media', C.img], gif: ['file-media', C.img], webp: ['file-media', C.img], svg: ['file-media', '#ffb13b'], ico: ['file-media', C.img], bmp: ['file-media', C.img], avif: ['file-media', C.img],
  pdf: ['file-pdf', '#e53935'], zip: ['file-zip', '#999'], gz: ['file-zip', '#999'], '7z': ['file-zip', '#999'], rar: ['file-zip', '#999'],
  yml: ['settings', '#cb171e'], yaml: ['settings', '#cb171e'], toml: ['settings', '#9c4221'], ini: ['settings', C.cfg], conf: ['settings', C.cfg], cfg: ['settings', C.cfg], env: ['settings', '#ecd53f'], properties: ['settings', C.cfg],
  xml: ['code', C.xml], xaml: ['code', C.xml], csproj: ['code', C.xml], sln: ['code', C.cs],
  sql: ['database', C.sql], db: ['database', C.sql], sqlite: ['database', C.sql],
  lock: ['lock', C.lock], exe: ['file-binary', '#999'], dll: ['file-binary', '#999'], wasm: ['file-binary', '#654ff0'],
};

const BY_NAME: Record<string, [string, string]> = {
  '.gitignore': ['git-commit', C.git], '.gitattributes': ['git-commit', C.git], '.gitmodules': ['git-commit', C.git],
  dockerfile: ['package', '#2496ed'], makefile: ['tools', '#6d8086'], 'cmakelists.txt': ['tools', '#6d8086'],
  'package.json': ['package', '#cb3837'], 'cargo.toml': ['package', C.rs], license: ['law', '#d0bf41'], 'readme.md': ['book', C.md],
  '.editorconfig': ['settings', C.cfg], '.prettierrc': ['settings', '#56b3b4'], 'tsconfig.json': ['settings', C.ts],
};

export function fileIcon(path: string) {
  const name = basename(path).toLowerCase();
  const [ic, color] = BY_NAME[name] ?? BY_EXT[extname(name)] ?? ['file', 'var(--fg-dim)'];
  return h('i', { class: `codicon codicon-${ic} ficon`, style: `color:${color}` });
}

export function folderIcon(open: boolean) {
  return h('i', { class: `codicon codicon-${open ? 'folder-opened' : 'folder'} ficon`, style: 'color:#c09553' });
}

export const IMAGE_EXT = new Set(['png', 'jpg', 'jpeg', 'gif', 'webp', 'svg', 'ico', 'bmp', 'avif']);
