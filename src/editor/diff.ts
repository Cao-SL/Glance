import { goToNextChunk, goToPreviousChunk, MergeView, unifiedMergeView } from '@codemirror/merge';
import { EditorState } from '@codemirror/state';
import { EditorView } from '@codemirror/view';
import { settings } from '../core/settings';
import { basename, h, icon } from '../core/util';
import { showError } from '../ui/overlays';
import { openFile } from './editors';
import { detectLanguage } from './languages';
import { baseExtensions, loadLanguage } from './setup';
import { Tab } from './tab';

export interface DiffSpec {
  path: string; // used for language + title
  title?: string;
  leftLabel: string;
  rightLabel: string;
  left: () => Promise<string>;
  right: () => Promise<string>;
  /** Working-tree file to open from the toolbar. */
  openPath?: string;
  line?: number;
  preview?: boolean;
}

let inlineMode = false;

export class DiffTab extends Tab {
  readonly kind = 'diff';
  private el: HTMLElement;
  private body: HTMLElement;
  private merge: MergeView | null = null;
  private unified: EditorView | null = null;
  private texts: [string, string] | null = null;

  constructor(
    public spec: DiffSpec,
    public key: string,
  ) {
    super();
    this.path = null;
    this.body = h('div', { class: 'diff-body' });
    const head = h(
      'div',
      { class: 'diff-head' },
      h('span', null, `${spec.leftLabel}  ↔  ${spec.rightLabel}`),
      h('span', { class: 'spacer' }),
      h('button', { class: 'icon-btn', title: '上一处更改', onclick: () => this.nav(-1) }, icon('arrow-up')),
      h('button', { class: 'icon-btn', title: '下一处更改', onclick: () => this.nav(1) }, icon('arrow-down')),
      h('button', { class: 'icon-btn', title: '切换并排 / 内联视图', onclick: () => this.toggleMode() }, icon('diff')),
      spec.openPath ? h('button', { class: 'icon-btn', title: '打开文件', onclick: () => openFile(spec.openPath!) }, icon('go-to-file')) : null,
    );
    this.el = h('div', { class: 'diff-tab', style: 'height:100%' }, head, this.body);
    this.load();
  }

  get title() {
    return this.spec.title ?? `${basename(this.spec.path)} (${this.spec.rightLabel})`;
  }
  get tooltip() {
    return `${this.spec.path}\n${this.spec.leftLabel} ↔ ${this.spec.rightLabel}`;
  }
  icon() {
    return icon('diff', 'ficon');
  }

  private async load() {
    try {
      this.texts = await Promise.all([this.spec.left(), this.spec.right()]);
      await this.build();
    } catch (e) {
      showError(e, '无法加载差异：');
    }
  }

  private async build() {
    if (!this.texts) return;
    this.destroyViews();
    const support = await loadLanguage(detectLanguage(this.spec.path));
    const ext = [
      baseExtensions(),
      support ?? [],
      EditorState.readOnly.of(true),
      settings.wordWrap ? EditorView.lineWrapping : [],
    ];
    const [a, b] = this.texts;
    if (inlineMode) {
      this.unified = new EditorView({
        parent: this.body,
        doc: b,
        extensions: [ext, unifiedMergeView({ original: a, mergeControls: false, collapseUnchanged: { margin: 3, minSize: 6 } })],
      });
    } else {
      this.merge = new MergeView({
        parent: this.body,
        a: { doc: a, extensions: ext },
        b: { doc: b, extensions: ext },
        highlightChanges: true,
        gutter: true,
        collapseUnchanged: { margin: 3, minSize: 6 },
      });
    }
    // Jump to the first change.
    requestAnimationFrame(() => this.nav(1));
  }

  private nav(dir: 1 | -1) {
    const v = this.merge?.b ?? this.unified;
    if (!v) return;
    (dir > 0 ? goToNextChunk : goToPreviousChunk)(v);
  }

  private toggleMode() {
    inlineMode = !inlineMode;
    this.build();
  }

  private destroyViews() {
    this.merge?.destroy();
    this.unified?.destroy();
    this.merge = null;
    this.unified = null;
    this.body.replaceChildren();
  }

  mount(host: HTMLElement) {
    host.append(this.el);
    this.merge?.a.requestMeasure();
    this.merge?.b.requestMeasure();
    this.unified?.requestMeasure();
  }
  dispose() {
    this.destroyViews();
  }
}
