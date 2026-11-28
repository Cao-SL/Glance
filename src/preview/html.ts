import { api } from '../api';
import { bus } from '../core/bus';
import { basename, debounce, dirname, h, icon, isUnder, previewUrl } from '../core/util';
import { workspace } from '../core/workspace';
import { Tab } from '../editor/tab';

/** Live HTML preview served through the `preview://` protocol (relative assets work). */
export class HtmlPreviewTab extends Tab {
  readonly kind = 'html-preview';
  private el: HTMLElement;
  private frame: HTMLIFrameElement;
  private urlLabel: HTMLElement;
  private offs: (() => void)[] = [];

  constructor(path: string) {
    super();
    this.path = path;
    this.frame = h('iframe', {
      sandbox: 'allow-scripts allow-same-origin allow-forms allow-modals allow-popups',
    }) as HTMLIFrameElement;
    this.urlLabel = h('span', { style: 'overflow:hidden;text-overflow:ellipsis' });
    const head = h(
      'div',
      { class: 'diff-head' },
      icon('globe'),
      this.urlLabel,
      h('span', { class: 'spacer' }),
      h('button', { class: 'icon-btn', title: '刷新', onclick: () => this.reload() }, icon('refresh')),
    );
    this.el = h('div', { class: 'html-preview' }, head, this.frame);
    const dir = dirname(path);
    const root = workspace.root && isUnder(path, workspace.root) ? workspace.root : dir;
    const schedule = debounce(() => this.reload(), 250);
    this.offs.push(
      bus.on('file-saved', (p) => isUnder(p, root) && schedule()),
      bus.on('fs-change', (e) => e.paths.some((p) => isUnder(p, root) && /\.(html?|css|js|mjs|svg|png|jpe?g|gif|webp|json)$/i.test(p)) && schedule()),
    );
    api.previewAllow(path).then(() => this.reload());
  }

  get title() {
    return `预览 ${basename(this.path!)}`;
  }
  icon() {
    return icon('globe', 'ficon');
  }

  reload() {
    const url = previewUrl(this.path!);
    this.urlLabel.textContent = this.path!;
    this.frame.src = `${url}?t=${Date.now()}`;
  }

  mount(host: HTMLElement) {
    host.append(this.el);
  }
  dispose() {
    this.offs.forEach((f) => f());
    this.frame.src = 'about:blank';
  }
}
