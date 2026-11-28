import { autocompletion, closeBrackets, closeBracketsKeymap, completeAnyWord, completionKeymap } from '@codemirror/autocomplete';
import { defaultKeymap, history, historyKeymap, indentWithTab } from '@codemirror/commands';
import { bracketMatching, foldGutter, foldKeymap, indentOnInput, indentUnit, LanguageDescription, LanguageSupport } from '@codemirror/language';
import { highlightSelectionMatches, openSearchPanel, search, searchKeymap } from '@codemirror/search';
import { Compartment, EditorState, Extension } from '@codemirror/state';
import {
  crosshairCursor,
  drawSelection,
  dropCursor,
  EditorView,
  highlightActiveLine,
  highlightActiveLineGutter,
  highlightSpecialChars,
  keymap,
  lineNumbers,
  rectangularSelection,
  scrollPastEnd,
  ViewUpdate,
} from '@codemirror/view';
import { settings } from '../core/settings';
import { h } from '../core/util';
import { editorTheme, syntaxTheme } from './theme';

export const languageConf = new Compartment();
export const indentConf = new Compartment();
export const wrapConf = new Compartment();
export const readOnlyConf = new Compartment();

export const LARGE_FILE = 8 * 1024 * 1024;

export function indentExtension(useTabs: boolean, size: number): Extension {
  return [EditorState.tabSize.of(size), indentUnit.of(useTabs ? '\t' : ' '.repeat(size))];
}

/** Guess indentation from content: tabs vs spaces and the most common step. */
export function detectIndent(text: string): { useTabs: boolean; size: number } | null {
  const lines = text.split('\n', 2000);
  let tabs = 0;
  let spaces = 0;
  const steps: Record<number, number> = {};
  let prev = 0;
  for (const line of lines) {
    if (!line.trim()) continue;
    if (line[0] === '\t') tabs++;
    else if (line[0] === ' ') {
      spaces++;
      const n = line.length - line.trimStart().length;
      const d = Math.abs(n - prev);
      if (d >= 2 && d <= 8) steps[d] = (steps[d] ?? 0) + 1;
      prev = n;
      continue;
    }
    prev = 0;
  }
  if (!tabs && !spaces) return null;
  if (tabs > spaces) return { useTabs: true, size: settings.tabSize };
  const best = Object.entries(steps).sort((a, b) => b[1] - a[1])[0];
  return { useTabs: false, size: best ? Number(best[0]) : settings.tabSize };
}

const foldMarker = (open: boolean) =>
  h('span', { class: `codicon codicon-chevron-${open ? 'down' : 'right'}`, style: 'font-size:14px' });

export interface StateOpts {
  doc: string;
  language?: LanguageSupport | null;
  useTabs: boolean;
  tabSize: number;
  readOnly?: boolean;
  large?: boolean;
  onUpdate?: (u: ViewUpdate) => void;
  extra?: Extension[];
}

export function baseExtensions(large = false): Extension[] {
  return [
    lineNumbers(),
    highlightActiveLineGutter(),
    highlightSpecialChars(),
    history(),
    foldGutter({ markerDOM: foldMarker }),
    drawSelection(),
    dropCursor(),
    EditorState.allowMultipleSelections.of(true),
    indentOnInput(),
    syntaxTheme,
    large ? [] : bracketMatching(),
    closeBrackets(),
    autocompletion({ activateOnTyping: true, maxRenderedOptions: 50 }),
    EditorState.languageData.of(() => [{ autocomplete: completeAnyWord }]),
    rectangularSelection(),
    crosshairCursor(),
    highlightActiveLine(),
    large ? [] : highlightSelectionMatches(),
    search({ top: true }),
    scrollPastEnd(),
    keymap.of([
      { key: 'Mod-h', run: openSearchPanel },
      ...closeBracketsKeymap,
      ...defaultKeymap,
      ...searchKeymap,
      ...historyKeymap,
      ...foldKeymap,
      ...completionKeymap,
      indentWithTab,
    ]),
    editorTheme,
  ];
}

export function createState(o: StateOpts): EditorState {
  return EditorState.create({
    doc: o.doc,
    extensions: [
      baseExtensions(o.large),
      languageConf.of(o.language ?? []),
      indentConf.of(indentExtension(o.useTabs, o.tabSize)),
      wrapConf.of(settings.wordWrap ? EditorView.lineWrapping : []),
      readOnlyConf.of(o.readOnly ? [EditorState.readOnly.of(true)] : []),
      o.onUpdate ? EditorView.updateListener.of(o.onUpdate) : [],
      o.extra ?? [],
    ],
  });
}

/** Loads a language (lazily) and returns its support, or null. */
export async function loadLanguage(desc: LanguageDescription | null): Promise<LanguageSupport | null> {
  if (!desc) return null;
  try {
    return desc.support ?? (await desc.load());
  } catch (e) {
    console.warn('language load failed', desc.name, e);
    return null;
  }
}
