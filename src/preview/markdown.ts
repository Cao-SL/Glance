import { LanguageDescription } from '@codemirror/language';
import { classHighlighter, highlightCode } from '@lezer/highlight';
import DOMPurify from 'dompurify';
import MarkdownIt from 'markdown-it';
import { api } from '../api';
import { bus } from '../core/bus';
import { basename, debounce, dirname, escapeHtml, h, icon, join, previewUrl, samePath } from '../core/util';
import { findCodeTab, openFile } from '../editor/editors';
import { languages } from '../editor/languages';
import { Tab } from '../editor/tab';

let md: InstanceType<typeof MarkdownIt> | null = null;
let rerenderAll: (() => void) | null = null;

function slug(s: string) {
  return s
    .trim()
    .toLowerCase()
    .replace(/[^\p{L}\p{N}\s-]/gu, '')
    .replace(/\s+/g, '-');
}

function getMd() {
  if (md) return md;
  md = new MarkdownIt({
    html: true,
    linkify: true,
    highlight(code, info) {
      const name = info.trim().split(/\s+/)[0];
      if (!name) return '';
      const desc = LanguageDescription.matchLanguageName(languages, name, true);
      if (!desc) return '';
      if (!desc.support) {
        // Load the grammar once, then re-render with highlighting.
        desc.load().then(() => rerenderAll?.(), () => {});
        return '';
      }
      let out = '';
      highlightCode(
        code,
        desc.support.language.parser.parse(code),
        classHighlighter,
        (text, classes) => (out += classes ? `<span class="${classes}">${escapeHtml(text)}</span>` : escapeHtml(text)),
        () => (out += '\n'),
      );
      return out;
    },
  });
  // Source line markers for scroll sync + heading anchors.
  md.core.ruler.push('glance_lines', (state) => {
    const used = new Map<string, number>();
    state.tokens.forEach((tok, i) => {
      if (tok.map && tok.nesting >= 0 && tok.block) tok.attrSet('data-line', String(tok.map[0]));
      if (tok.type === 'heading_open') {
        const inline = state.tokens[i + 1];
        let id = slug(inline?.content ?? '');
        const n = used.get(id) ?? 0;
        used.set(id, n + 1);
        if (n) id += `-${n}`;
        tok.attrSet('id', id);
      }
    });
  });
  return md;
}

function render(src: string, baseDir: string): string {
  let html = getMd().render(src);
  html = html.replace(/<li([^>]*)>(\s*<p[^>]*>)?\s*\[([ xX])\]\s/g, (_m: string, attrs: string, p: string | undefined, c: string) => {
    return `<li${attrs} class="task">${p ?? ''}<input type="checkbox" disabled ${c.trim() ? 'checked' : ''}> `;
  });
  const clean = DOMPurify.sanitize(html, { ADD_ATTR: ['target'], FORBID_TAGS: ['style'] });
  // Resolve relative image paths against the markdown file.
  const tpl = document.createElement('template');
  tpl.innerHTML = clean;
  tpl.content.querySelectorAll('img[src]').forEach((img) => {
    const src = img.getAttribute('src')!;
    if (/^([a-z]+:|\/\/|data:)/i.test(src)) return;
    const abs = src.startsWith('/') ? src : join(baseDir, decodeURI(src));
    img.setAttribute('src', previewUrl(abs));
  });
  const div = document.createElement('div');
  div.append(tpl.content);
  return div.innerHTML;
}

const previews = new Set<MarkdownPreviewTab>();

export class MarkdownPreviewTab extends Tab {
  readonly kind = 'md-preview';
  private wrap: HTMLElement;
  private body: HTMLElement;
  private offs: (() => void)[] = [];
  private lastSrc = '';

  constructor(path: string) {
    super();
    this.path = path;
    this.body = h('article', { class: 'markdown-body' });
    this.wrap = h('div', { class: 'preview-wrap' }, this.body);
    this.body.addEventListener('click', (e) => this.onClick(e));
    api.previewAllow(path).catch(() => {});
    previews.add(this);
    rerenderAll = () => previews.forEach((p) => p.refresh(true));

    const schedule = debounce(() => this.refresh(), 120);
    this.offs.push(
      bus.on('editor-updated', () => {
        const t = findCodeTab(this.path!);
        if (t?.isActive) schedule();
      }),
      bus.on('file-saved', (p) => samePath(p, this.path!) && schedule()),
      bus.on('fs-change', (e) => e.paths.some((p) => samePath(p, this.path!)) && !findCodeTab(this.path!) && schedule()),
      bus.on('editor-scroll', (e) => e.path && samePath(e.path, this.path!) && this.syncTo(e.line)),
    );
    this.refresh();
  }

  get title() {
    return `预览 ${basename(this.path!)}`;
  }
  icon() {
    return icon('open-preview', 'ficon');
  }

  async refresh(force = false) {
    const tab = findCodeTab(this.path!);
    let src: string;
    if (tab) src = tab.getState().doc.toString();
    else {
      try {
        src = (await api.readFile(this.path!)).text;
      } catch (e) {
        this.body.textContent = String(e);
        return;
      }
    }
    if (!force && src === this.lastSrc) return;
    this.lastSrc = src;
    const top = this.wrap.scrollTop;
    this.body.innerHTML = render(src, dirname(this.path!));
    this.wrap.scrollTop = top;
  }

  private syncTo(line: number) {
    if (!this.wrap.isConnected) return;
    const els = this.body.querySelectorAll<HTMLElement>('[data-line]');
    let best: HTMLElement | null = null;
    for (const el of els) {
      if (Number(el.dataset.line) <= line) best = el;
      else break;
    }
    if (!best) {
      this.wrap.scrollTop = 0;
      return;
    }
    const target = best.offsetTop - 8;
    this.wrap.scrollTo({ top: target });
  }

  private onClick(e: MouseEvent) {
    const a = (e.target as HTMLElement).closest('a');
    if (!a) return;
    e.preventDefault();
    const href = a.getAttribute('href') ?? '';
    if (href.startsWith('#')) {
      this.body.querySelector(`[id="${CSS.escape(decodeURIComponent(href.slice(1)))}"]`)?.scrollIntoView();
    } else if (/^(https?:|mailto:)/i.test(href)) {
      api.openExternal(href);
    } else if (href) {
      const [file, hash] = href.split('#');
      const abs = join(dirname(this.path!), decodeURIComponent(file));
      openFile(abs).then((t) => {
        if (hash && t) {
          /* anchors inside other docs: not resolved */
        }
      });
    }
  }

  mount(host: HTMLElement) {
    host.append(this.wrap);
  }
  dispose() {
    this.offs.forEach((f) => f());
    previews.delete(this);
  }
  get restorable() {
    return false;
  }
}
