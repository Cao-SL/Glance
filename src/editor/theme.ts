// Editor theme driven entirely by CSS variables, so switching dark/light needs no reconfigure.
import { HighlightStyle, syntaxHighlighting } from '@codemirror/language';
import { EditorView } from '@codemirror/view';
import { tags as t } from '@lezer/highlight';

export const editorTheme = EditorView.theme({
  '&': { color: 'var(--editor-fg)', backgroundColor: 'var(--editor-bg)' },
  '.cm-content': { caretColor: 'var(--editor-cursor)', padding: '0' },
  '.cm-cursor, .cm-dropCursor': { borderLeftColor: 'var(--editor-cursor)', borderLeftWidth: '2px' },
  '&.cm-focused > .cm-scroller > .cm-selectionLayer .cm-selectionBackground, .cm-selectionBackground, .cm-content ::selection':
    { backgroundColor: 'var(--editor-sel-inactive)' },
  '&.cm-focused > .cm-scroller > .cm-selectionLayer .cm-selectionBackground': { backgroundColor: 'var(--editor-sel)' },
  '.cm-activeLine': { backgroundColor: 'var(--editor-line)' },
  '.cm-selectionMatch': { backgroundColor: 'var(--editor-match)' },
  '.cm-searchMatch': { backgroundColor: 'var(--editor-search)', outline: '1px solid transparent' },
  '.cm-searchMatch.cm-searchMatch-selected': { backgroundColor: 'var(--editor-search-active)' },
  '&.cm-focused .cm-matchingBracket': { backgroundColor: 'var(--editor-bracket)', outline: '1px solid var(--editor-bracket-border)' },
  '&.cm-focused .cm-nonmatchingBracket': { outline: '1px solid var(--git-del)' },
  '.cm-gutters': { backgroundColor: 'var(--editor-bg)', color: 'var(--gutter-fg)', border: 'none' },
  '.cm-lineNumbers .cm-gutterElement': { padding: '0 12px 0 16px', minWidth: '40px' },
  '.cm-activeLineGutter': { backgroundColor: 'transparent', color: 'var(--gutter-fg-active)' },
  '.cm-foldGutter .cm-gutterElement': { padding: '0 4px', cursor: 'pointer', opacity: '0', transition: 'opacity .15s' },
  '.cm-gutters:hover .cm-foldGutter .cm-gutterElement': { opacity: '1' },
  '.cm-foldPlaceholder': { backgroundColor: 'var(--bg-active)', border: 'none', color: 'var(--fg-dim)', padding: '0 6px', borderRadius: '3px' },
  '.cm-tooltip': { backgroundColor: 'var(--bg-3)', border: '1px solid var(--border-strong)', borderRadius: '4px', boxShadow: 'var(--shadow)' },
  '.cm-tooltip-autocomplete > ul': { fontFamily: 'var(--mono-font)', maxHeight: '18em' },
  '.cm-tooltip-autocomplete > ul > li': { padding: '2px 8px !important' },
  '.cm-tooltip-autocomplete > ul > li[aria-selected]': { backgroundColor: 'var(--list-active)', color: 'var(--list-active-fg)' },
  '.cm-completionMatchedText': { textDecoration: 'none', color: 'var(--syn-link)', fontWeight: '600' },
  '.cm-panels': { backgroundColor: 'var(--bg-3)', color: 'var(--fg)' },
  '.cm-panels.cm-panels-top': { borderBottom: '1px solid var(--border-strong)', boxShadow: 'var(--shadow)' },
  '.cm-panel.cm-search': { padding: '6px 10px', fontSize: '12px' },
  '.cm-panel.cm-search input, .cm-panel.cm-gotoLine input': {
    background: 'var(--bg-input)', border: '1px solid var(--border-strong)', borderRadius: '2px', padding: '3px 6px', outline: 'none', color: 'var(--fg)',
  },
  '.cm-panel.cm-search input:focus': { borderColor: 'var(--focus)' },
  '.cm-panel.cm-search button, .cm-panel.cm-gotoLine button': {
    background: 'var(--bg-active)', border: 'none', borderRadius: '2px', color: 'var(--fg)', padding: '3px 8px', cursor: 'pointer', backgroundImage: 'none',
  },
  '.cm-panel.cm-search label': { color: 'var(--fg-dim)' },
  '.cm-panel button[name=close]': { fontSize: '16px', color: 'var(--fg-dim)', background: 'none', right: '6px', top: '4px' },
  '.cm-specialChar': { color: 'var(--syn-invalid)' },
  '.cm-scroller::-webkit-scrollbar': { width: '14px', height: '14px' },
});

export const highlightStyle = HighlightStyle.define([
  { tag: [t.keyword, t.modifier, t.operatorKeyword, t.definitionKeyword, t.moduleKeyword, t.self], color: 'var(--syn-keyword)' },
  { tag: [t.controlKeyword], color: 'var(--syn-control)' },
  { tag: [t.string, t.special(t.string), t.character, t.docString, t.attributeValue], color: 'var(--syn-string)' },
  { tag: [t.regexp, t.escape], color: 'var(--syn-regexp)' },
  { tag: [t.comment, t.lineComment, t.blockComment, t.docComment], color: 'var(--syn-comment)' },
  { tag: [t.number, t.integer, t.float, t.unit], color: 'var(--syn-number)' },
  { tag: [t.bool, t.null, t.atom, t.constant(t.variableName), t.standard(t.variableName)], color: 'var(--syn-constant)' },
  {
    tag: [t.function(t.variableName), t.function(t.propertyName), t.function(t.definition(t.variableName)), t.macroName],
    color: 'var(--syn-function)',
  },
  { tag: [t.typeName, t.className, t.namespace, t.standard(t.typeName), t.definition(t.typeName)], color: 'var(--syn-type)' },
  { tag: [t.variableName, t.definition(t.variableName)], color: 'var(--syn-variable)' },
  { tag: [t.propertyName, t.definition(t.propertyName), t.labelName], color: 'var(--syn-property)' },
  { tag: [t.attributeName], color: 'var(--syn-attr)' },
  { tag: [t.tagName, t.angleBracket], color: 'var(--syn-tag)' },
  { tag: [t.heading, t.heading1, t.heading2, t.heading3], color: 'var(--syn-heading)', fontWeight: 'bold' },
  { tag: [t.link, t.url], color: 'var(--syn-link)', textDecoration: 'underline' },
  { tag: t.emphasis, fontStyle: 'italic' },
  { tag: t.strong, fontWeight: 'bold' },
  { tag: t.strikethrough, textDecoration: 'line-through' },
  { tag: [t.meta, t.annotation, t.processingInstruction, t.documentMeta], color: 'var(--syn-meta)' },
  { tag: t.invalid, color: 'var(--syn-invalid)' },
  { tag: [t.operator, t.punctuation, t.separator, t.bracket], color: 'var(--syn-operator)' },
  { tag: t.inserted, color: 'var(--git-add)' },
  { tag: t.deleted, color: 'var(--git-del)' },
  { tag: t.changed, color: 'var(--git-mod)' },
  { tag: t.monospace, fontFamily: 'var(--mono-font)' },
]);

export const syntaxTheme = syntaxHighlighting(highlightStyle);
