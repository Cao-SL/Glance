// Symbol outline computed from the Lezer syntax tree (no language server needed).
import { ensureSyntaxTree } from '@codemirror/language';
import { EditorState } from '@codemirror/state';
import { SyntaxNode } from '@lezer/common';
import { bus } from '../core/bus';
import { debounce, h, icon } from '../core/util';
import { activeCodeTab } from '../editor/editors';

export interface Sym {
  name: string;
  kind: string;
  from: number;
  line: number;
  depth: number;
}

const DEF = /^(Function|Method|Class|Struct|Enum|Interface|Trait|Impl|Mod|Module|Namespace|TypeAlias|Constructor|Macro|Object|Record|Union)(Declaration|Definition|Item|Decl|Specifier|Spec)$/;
const NAME_PRIORITY = [
  'VariableDefinition',
  'PropertyDefinition',
  'TypeDefinition',
  'Definition',
  'DefName',
  'BoundIdentifier',
  'Identifier',
  'FieldIdentifier',
  'VariableName',
  'Name',
  'TypeIdentifier',
  'PropertyName',
];
const STOP = /Body|Block|List|Params|ParamList|Arguments|Parameters/;

function kindOf(type: string): string {
  if (/^ATXHeading|^SetextHeading/.test(type)) return 'heading';
  const m = DEF.exec(type);
  if (!m) return type === 'TypeSpec' ? 'type' : '';
  return m[1].toLowerCase();
}

function findName(node: SyntaxNode, state: EditorState): string | null {
  let best: SyntaxNode | null = null;
  let bestRank = Infinity;
  const visit = (n: SyntaxNode, depth: number) => {
    for (let c = n.firstChild; c; c = c.nextSibling) {
      if (STOP.test(c.name)) continue;
      const r = NAME_PRIORITY.indexOf(c.name);
      if (r >= 0 && r < bestRank) {
        best = c;
        bestRank = r;
      }
      if (depth < 2) visit(c, depth + 1);
    }
  };
  visit(node, 0);
  return best ? state.sliceDoc((best as SyntaxNode).from, (best as SyntaxNode).to) : null;
}

export function computeSymbols(state: EditorState): Sym[] {
  const tree = ensureSyntaxTree(state, state.doc.length, 300);
  if (!tree) return [];
  const out: Sym[] = [];
  const stack: number[] = []; // end positions of open symbols
  tree.iterate({
    enter: (ref) => {
      const kind = kindOf(ref.name);
      if (!kind) return;
      const node = ref.node;
      let name: string | null;
      if (kind === 'heading') {
        name = state.sliceDoc(node.from, node.to).replace(/^#+\s*/, '').replace(/\n[=-]+\s*$/, '').trim();
      } else {
        name = findName(node, state);
        if (!name) name = state.doc.lineAt(node.from).text.trim().slice(0, 60);
      }
      while (stack.length && stack[stack.length - 1] <= node.from) stack.pop();
      const depth = kind === 'heading' ? Number(/(\d)$/.exec(ref.name)?.[1] ?? 1) - 1 : stack.length;
      out.push({ name, kind, from: node.from, line: state.doc.lineAt(node.from).number, depth });
      if (kind !== 'heading') stack.push(node.to);
    },
  });
  return out;
}

export const symIcon = (k: string) =>
  ({
    function: 'symbol-method',
    method: 'symbol-method',
    constructor: 'symbol-method',
    class: 'symbol-class',
    object: 'symbol-class',
    record: 'symbol-class',
    struct: 'symbol-structure',
    union: 'symbol-structure',
    enum: 'symbol-enum',
    interface: 'symbol-interface',
    trait: 'symbol-interface',
    impl: 'symbol-namespace',
    mod: 'symbol-namespace',
    module: 'symbol-namespace',
    namespace: 'symbol-namespace',
    typealias: 'symbol-parameter',
    type: 'symbol-parameter',
    macro: 'symbol-constant',
    heading: 'symbol-key',
  })[k] ?? 'symbol-misc';

let body: HTMLElement;

export function createOutline(): HTMLElement {
  body = h('div', { class: 'view-body' });
  const view = h('div', { class: 'view' }, h('div', { class: 'view-title' }, h('span', { class: 'title' }, '大纲')), body);
  const refresh = debounce(render, 300);
  bus.on('active-editor-changed', refresh);
  bus.on('editor-updated', refresh);
  return view;
}

export function render() {
  if (!body || !body.isConnected) return;
  const t = activeCodeTab();
  if (!t) {
    body.replaceChildren(h('div', { class: 'empty-hint' }, '活动编辑器无法提供大纲信息。'));
    return;
  }
  const syms = computeSymbols(t.getState());
  if (!syms.length) {
    body.replaceChildren(h('div', { class: 'empty-hint' }, '未在文档中找到符号。'));
    return;
  }
  const frag = document.createDocumentFragment();
  for (const s of syms) {
    const row = h(
      'div',
      { class: 'row', style: `padding-left:${12 + s.depth * 14}px`, title: `${s.name}  (行 ${s.line})` },
      icon(symIcon(s.kind), 'ficon'),
      h('span', { class: 'name' }, s.name),
      h('span', { class: 'desc', style: 'text-align:right' }, String(s.line)),
    );
    row.addEventListener('click', () => t.revealLine(s.line, 0, undefined, true));
    frag.append(row);
  }
  body.replaceChildren(frag);
}
