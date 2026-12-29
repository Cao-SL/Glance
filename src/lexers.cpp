// The lexers the language table (languages.cpp) names. Lexilla's own list (Lexilla.cxx, not linked) refers to all 130 of
// them, which makes the exe about a megabyte larger; what is not named here is left out by the linker. A new row in
// the table with another lexer needs its module here, or its files stay without colours.
#include <cstring>
#include <string>
#include <string_view>

#include <ILexer.h>
#include <Lexilla.h>
#include <LexerModule.h>

using Lexilla::LexerModule;

#define LEXERS(X) \
  X(Asm) X(Bash) X(Batch) X(Cmake) X(CPP) X(Css) X(Dart) X(Diff) X(GDScript) X(HTML) X(JSON) X(Julia) X(Lua) X(Make) \
  X(Markdown) X(Nim) X(Pascal) X(Perl) X(PowerShell) X(Props) X(Python) X(R) X(Ruby) X(Rust) X(SQL) X(TOML) X(VB) \
  X(XML) X(YAML) X(Zig)

#define DECLARE(n) extern const LexerModule lm##n;
LEXERS(DECLARE)
#undef DECLARE

extern "C" Scintilla::ILexer5* __stdcall CreateLexer(const char* name) {
#define ADDRESS(n) &lm##n,
  static const LexerModule* const all[] = {LEXERS(ADDRESS)};
#undef ADDRESS
  for (const LexerModule* m : all)
    if (!strcmp(m->languageName, name)) return m->Create();
  return nullptr;
}
