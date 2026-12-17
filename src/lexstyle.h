// Runs a Lexilla lexer over a plain UTF-8 string, without a Scintilla window: one style byte per text byte.
// Used where text is shown outside Scintilla (the diff view) so it can be coloured like the editor.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace Scintilla {
class ILexer5;
}
struct Lang;

namespace lexstyle {
// A lexer configured exactly like the editor's for lang (keywords, properties), or nullptr when the language has
// no lexer. Create it on the UI thread; Run (on any thread) releases it.
Scintilla::ILexer5* MakeLexer(const Lang* lang);
// Styles all of text (styles receives text.size() bytes). Works in chunks and gives up when *cancel becomes true
// (returns false, styles then incomplete). Always releases lex.
bool Run(Scintilla::ILexer5* lex, const std::string& text, std::vector<uint8_t>& styles,
         const std::atomic<bool>* cancel = nullptr);
}  // namespace lexstyle
