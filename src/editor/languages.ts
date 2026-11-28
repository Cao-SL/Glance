import { LanguageDescription, LanguageSupport, StreamLanguage } from '@codemirror/language';
import { languages as builtin } from '@codemirror/language-data';
import { basename } from '../core/util';

// Markdown with highlighting inside fenced code blocks.
const markdown = LanguageDescription.of({
  name: 'Markdown',
  alias: ['md'],
  extensions: ['md', 'markdown', 'mkd', 'mdx'],
  async load() {
    const m = await import('@codemirror/lang-markdown');
    return m.markdown({ base: m.markdownLanguage, codeLanguages: builtin });
  },
});

const byName = (n: string) => builtin.find((l) => l.name === n)!;

const extras = [
  LanguageDescription.of({ name: 'JSON with Comments', alias: ['jsonc'], extensions: ['jsonc', 'json5'], load: () => byName('JSON').load() }),
  LanguageDescription.of({
    name: 'Batch',
    extensions: ['bat', 'cmd'],
    load: async () => {
      const { powerShell } = await import('@codemirror/legacy-modes/mode/powershell');
      return new LanguageSupport(StreamLanguage.define(powerShell));
    },
  }),
  LanguageDescription.of({
    name: 'Log',
    extensions: ['log'],
    load: async () => (await import('./logLang')).logLanguage(),
  }),
  LanguageDescription.of({
    name: 'Ignore',
    filename: /^\.(git|docker|npm|prettier|eslint)ignore$|^\.gitattributes$|^\.editorconfig$/,
    load: async () => {
      const { properties } = await import('@codemirror/legacy-modes/mode/properties');
      return new LanguageSupport(StreamLanguage.define(properties));
    },
  }),
];

export const languages: LanguageDescription[] = [markdown, ...extras, ...builtin.filter((l) => l.name !== 'Markdown')];

export function detectLanguage(path: string | null): LanguageDescription | null {
  if (!path) return null;
  const name = basename(path);
  return LanguageDescription.matchFilename(languages, name) ?? LanguageDescription.matchFilename(languages, name.toLowerCase());
}

export function findLanguageByName(name: string): LanguageDescription | null {
  return LanguageDescription.matchLanguageName(languages, name, true);
}
