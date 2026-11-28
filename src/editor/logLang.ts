// Minimal log-file highlighter: levels, timestamps, numbers, strings, URLs.
import { LanguageSupport, StreamLanguage } from '@codemirror/language';

const log = StreamLanguage.define<{}>({
  name: 'log',
  startState: () => ({}),
  token(stream) {
    if (stream.eatSpace()) return null;
    if (stream.match(/^\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}([.,]\d+)?(Z|[+-]\d{2}:?\d{2})?/)) return 'number';
    if (stream.match(/^\d{2}:\d{2}:\d{2}([.,]\d+)?/)) return 'number';
    if (stream.match(/^(ERROR|FATAL|CRITICAL|FAIL(ED|URE)?|PANIC|Exception)\b/i)) return 'invalid';
    if (stream.match(/^(WARN(ING)?)\b/i)) return 'keyword';
    if (stream.match(/^(INFO|NOTICE)\b/i)) return 'typeName';
    if (stream.match(/^(DEBUG|TRACE|VERBOSE)\b/i)) return 'comment';
    if (stream.match(/^https?:\/\/\S+/)) return 'link';
    if (stream.match(/^"(?:[^"\\]|\\.)*"/) || stream.match(/^'(?:[^'\\]|\\.)*'/)) return 'string';
    if (stream.match(/^0x[0-9a-f]+\b/i) || stream.match(/^\d+(\.\d+)?\b/)) return 'number';
    if (stream.match(/^[\w.$]+(?=\()/)) return 'function';
    stream.next();
    return null;
  },
});

export const logLanguage = () => new LanguageSupport(log);
