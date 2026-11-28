import { LanguageDescription } from '@codemirror/language';
import { EditorSelection, EditorState, StateEffect, Text, TransactionSpec } from '@codemirror/state';
import { EditorView, ViewUpdate } from '@codemirror/view';
import { api, FileContent } from '../api';
import { bus } from '../core/bus';
import { settings } from '../core/settings';
import { basename, debounce, h } from '../core/util';
import { fileIcon } from '../ui/fileicons';
import type { Group } from './editors';
import { detectLanguage } from './languages';
import { createState, detectIndent, indentConf, indentExtension, LARGE_FILE, languageConf, loadLanguage, wrapConf } from './setup';

let seq = 0;

export abstract class Tab {
  readonly id = `t${++seq}`;
  group!: Group;
  preview = false;
  path: string | null = null;
  dirty = false;
  abstract readonly kind: string;
  abstract get title(): string;
  get tooltip() {
    return this.path ?? this.title;
  }
  icon(): HTMLElement {
    return fileIcon(this.path ?? this.title);
  }
  get isActive() {
    return this.group?.active === this;
  }
  abstract mount(host: HTMLElement): void;
  unmount() {}
  dispose() {}
  focus() {}
  /** Persist in session? */
  get restorable() {
    return false;
  }
}

/* ───────────── Code editor tab ───────────── */

export class CodeTab extends Tab {
  readonly kind = 'code';
  state: EditorState;
  savedDoc: Text;
  encoding: string;
  bom: boolean;
  eol: 'LF' | 'CRLF';
  langDesc: LanguageDescription | null = null;
  useTabs: boolean;
  tabSize: number;
  untitledName = '';
  large: boolean;
  private scroll: StateEffect<unknown> | null = null;
  private autoSave = debounce(() => this.path && this.dirty && this.save(), 1000);

  constructor(path: string | null, content: FileContent | null, untitledName = '') {
    super();
    this.path = path;
    this.untitledName = untitledName;
    const text = content?.text ?? '';
    this.encoding = content?.encoding || 'UTF-8';
    this.bom = content?.bom ?? false;
    this.eol = content?.eol ?? 'CRLF';
    this.large = (content?.size ?? 0) > LARGE_FILE;
    const ind = detectIndent(text) ?? { useTabs: false, size: settings.tabSize };
    this.useTabs = ind.useTabs;
    this.tabSize = ind.size;
    this.langDesc = this.large ? null : detectLanguage(path);
    this.state = createState({
      doc: text,
      language: this.langDesc?.support ?? null,
      useTabs: this.useTabs,
      tabSize: this.tabSize,
      large: this.large,
      onUpdate: (u) => this.onUpdate(u),
    });
    this.savedDoc = this.state.doc;
    if (this.langDesc && !this.langDesc.support) this.setLanguage(this.langDesc);
  }

  get title() {
    return this.path ? basename(this.path) : this.untitledName;
  }
  get restorable() {
    return !!this.path;
  }
  get view(): EditorView | null {
    return this.isActive ? this.group.getView() : null;
  }
  getState(): EditorState {
    return this.view?.state ?? this.state;
  }
  dispatch(spec: TransactionSpec) {
    const v = this.view;
    if (v) v.dispatch(spec);
    else this.state = this.state.update(spec).state;
  }

  async setLanguage(desc: LanguageDescription | null) {
    this.langDesc = desc;
    const support = await loadLanguage(desc);
    if (this.langDesc !== desc) return;
    this.dispatch({ effects: languageConf.reconfigure(support ?? []) });
    if (this.isActive) bus.emit('editor-updated');
  }

  setIndent(useTabs: boolean, size: number) {
    this.useTabs = useTabs;
    this.tabSize = size;
    this.dispatch({ effects: indentConf.reconfigure(indentExtension(useTabs, size)) });
    bus.emit('editor-updated');
  }

  applyWrap() {
    this.dispatch({ effects: wrapConf.reconfigure(settings.wordWrap ? EditorView.lineWrapping : []) });
  }

  private onUpdate(u: ViewUpdate) {
    if (u.docChanged) {
      const doc = u.state.doc;
      const dirty = !(doc.length === this.savedDoc.length && doc.eq(this.savedDoc));
      if (dirty !== this.dirty) {
        this.dirty = dirty;
        bus.emit('tabs-changed');
      }
      if (this.preview) {
        this.preview = false;
        bus.emit('tabs-changed');
      }
      if (settings.autoSave && this.path) this.autoSave();
    }
    if (this.isActive && (u.docChanged || u.selectionSet)) bus.emit('editor-updated');
  }

  mount(host: HTMLElement) {
    const v = this.group.getView();
    host.append(v.dom);
    v.setState(this.state);
    if (this.scroll) v.dispatch({ effects: this.scroll });
    else v.requestMeasure();
  }

  unmount() {
    const v = this.group.getView();
    this.state = v.state;
    this.scroll = v.scrollSnapshot();
  }

  focus() {
    this.view?.focus();
  }

  markSaved() {
    this.savedDoc = this.getState().doc;
    this.dirty = false;
    bus.emit('tabs-changed');
  }

  /** Writes to disk. Untitled tabs must get a path first (handled by editors.saveTab). */
  async save(): Promise<void> {
    if (!this.path) return;
    const doc = this.getState().doc;
    await api.writeFile(this.path, doc.toString(), this.encoding, this.bom, this.eol);
    this.savedDoc = doc;
    this.dirty = !doc.eq(this.getState().doc);
    bus.emit('tabs-changed');
    bus.emit('file-saved', this.path);
  }

  /** Replace the whole document (external change / reopen with encoding). */
  replaceContent(text: string) {
    const st = this.getState();
    const norm = text.replace(/\r\n?/g, '\n');
    if (norm === st.doc.toString()) {
      this.markSaved();
      return;
    }
    const head = Math.min(st.selection.main.head, norm.length);
    this.dispatch({
      changes: { from: 0, to: st.doc.length, insert: norm },
      selection: EditorSelection.cursor(head),
    });
    this.markSaved();
  }

  async reloadFromDisk(encoding?: string) {
    if (!this.path) return;
    const c = await api.readFile(this.path, encoding);
    if (c.binary) return;
    this.encoding = c.encoding;
    this.bom = c.bom;
    this.eol = c.eol;
    this.replaceContent(c.text);
    if (this.isActive) bus.emit('editor-updated');
  }

  revealLine(line: number, col = 0, endCol?: number, focus = true) {
    const st = this.getState();
    const ln = st.doc.line(Math.max(1, Math.min(line, st.doc.lines)));
    const from = Math.min(ln.from + col, ln.to);
    const to = endCol != null ? Math.min(ln.from + endCol, ln.to) : from;
    this.dispatch({
      selection: EditorSelection.range(from, to),
      effects: EditorView.scrollIntoView(from, { y: 'center' }),
    });
    if (focus) this.focus();
  }
}

/* ───────────── Simple tabs ───────────── */

export class ImageTab extends Tab {
  readonly kind = 'image';
  private el: HTMLElement;
  constructor(path: string, url: string) {
    super();
    this.path = path;
    const img = h('img', { src: url, draggable: false });
    const info = h('div', { class: 'breadcrumbs', style: 'justify-content:center' });
    img.addEventListener('load', () => (info.textContent = `${img.naturalWidth} × ${img.naturalHeight}`));
    this.el = h('div', { style: 'display:flex;flex-direction:column;height:100%' }, h('div', { class: 'image-view', style: 'flex:1' }, img), info);
  }
  get title() {
    return basename(this.path!);
  }
  get restorable() {
    return true;
  }
  mount(host: HTMLElement) {
    host.append(this.el);
  }
}
