// Tiny typed event bus for decoupling views.
import type { GitStatus } from '../api';

export interface Events {
  'workspace-changed': string | null;
  'active-editor-changed': void;
  'editor-updated': void; // cursor / doc changes in the active code editor
  'tabs-changed': void;
  'file-saved': string;
  'fs-change': { paths: string[]; git: boolean; overflow: boolean };
  'git-status': GitStatus | null;
  'settings-changed': string;
  'editor-scroll': { path: string | null; line: number };
}

type Handler<T> = (payload: T) => void;
const handlers: { [K in keyof Events]?: Set<Handler<Events[K]>> } = {};

export const bus = {
  on<K extends keyof Events>(ev: K, fn: Handler<Events[K]>) {
    ((handlers[ev] ??= new Set() as any) as Set<Handler<Events[K]>>).add(fn);
    return () => (handlers[ev] as Set<Handler<Events[K]>>).delete(fn);
  },
  emit<K extends keyof Events>(ev: K, ...payload: Events[K] extends void ? [] : [Events[K]]) {
    const set = handlers[ev] as Set<Handler<Events[K]>> | undefined;
    if (!set) return;
    for (const fn of [...set]) {
      try {
        fn(payload[0] as Events[K]);
      } catch (e) {
        console.error(`[bus] ${ev}`, e);
      }
    }
  },
};
