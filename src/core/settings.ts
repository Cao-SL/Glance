import { bus } from './bus';

export interface Settings {
  theme: 'dark' | 'light';
  fontSize: number;
  tabSize: number;
  wordWrap: boolean;
  sidebarWidth: number;
  panelHeight: number;
  sidebarVisible: boolean;
  defaultShell: string;
  autoSave: boolean;
  recent: string[];
  recentFiles: string[];
}

const DEFAULTS: Settings = {
  theme: 'dark',
  fontSize: 14,
  tabSize: 4,
  wordWrap: false,
  sidebarWidth: 260,
  panelHeight: 260,
  sidebarVisible: true,
  defaultShell: '',
  autoSave: false,
  recent: [],
  recentFiles: [],
};

const KEY = 'glance.settings';

function load(): Settings {
  try {
    return { ...DEFAULTS, ...JSON.parse(localStorage.getItem(KEY) || '{}') };
  } catch {
    return { ...DEFAULTS };
  }
}

export const settings: Settings = load();

export function setSetting<K extends keyof Settings>(key: K, value: Settings[K]) {
  settings[key] = value;
  try {
    localStorage.setItem(KEY, JSON.stringify(settings));
  } catch {
    /* storage may be unavailable */
  }
  bus.emit('settings-changed', key);
}

export function pushRecent(key: 'recent' | 'recentFiles', path: string, max = 15) {
  const list = settings[key].filter((p) => p.toLowerCase() !== path.toLowerCase());
  list.unshift(path);
  setSetting(key, list.slice(0, max));
}

export function applyAppearance() {
  const root = document.documentElement;
  root.dataset.theme = settings.theme;
  root.style.setProperty('--editor-font-size', `${settings.fontSize}px`);
  root.style.setProperty('--sidebar-w', `${settings.sidebarWidth}px`);
  root.style.setProperty('--panel-h', `${settings.panelHeight}px`);
}

/** Session = what was open last time, restored on startup. */
export interface Session {
  root: string | null;
  tabs: { path: string; group: number }[];
  active: { path: string; group: number } | null;
  panelOpen: boolean;
  view: string;
}
const SKEY = 'glance.session';
export function loadSession(): Session | null {
  try {
    return JSON.parse(localStorage.getItem(SKEY) || 'null');
  } catch {
    return null;
  }
}
export function saveSession(s: Session) {
  try {
    localStorage.setItem(SKEY, JSON.stringify(s));
  } catch {
    /* ignore */
  }
}
