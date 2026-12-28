// Code intelligence without language servers: a tokenizer-based symbol extractor for many languages, a background
// workspace symbol index, go-to-definition lookup and semantic classification of identifiers.
#pragma once
#include "base.h"

struct Lang;

namespace sym {
enum class Kind : uint8_t {
  Function, Method, Class, Struct, Interface, Enum, Type, Namespace, Variable, Constant, Macro, Field, Param, Local,
};
bool IsTypeKind(Kind k);
const wchar_t* KindName(Kind k);
wchar_t KindIcon(Kind k);

struct Symbol {
  string name;       // UTF-8
  string container;  // enclosing type / namespace ("" at top level)
  Kind kind = Kind::Variable;
  bool decl = false;   // declaration only (prototype, forward declaration, extern)
  bool local = false;  // visible only inside a function (parameters, locals, nested functions)
  int line = 0;        // 0-based
  int col16 = 0;       // UTF-16 column of the name in its line
  int pos = 0;         // byte offset of the name
  int scopeEnd = -1;   // local: byte offset where the name stops being visible (-1 = end of text)
  // Definitions with a body (types, namespaces, functions, methods): byte offset just past the body's end ('}', or the
  // last token of an indented block; the end of the text when unterminated). -1 = no body (fields, prototypes, ...).
  int bodyEnd = -1;
};

// True for languages that get symbols, semantic colors and go-to-definition.
bool Supported(const Lang* lang);
// Languages whose symbols may resolve each other (C with C++, JavaScript with TypeScript, ...).
int Group(const Lang* lang);
// Symbols of one text, in text order. Locals and parameters are included.
std::vector<Symbol> Extract(const Lang* lang, std::string_view text);

// Symbols of an open document with a by-name lookup.
struct DocSymbols {
  std::vector<Symbol> syms;
  std::unordered_map<string, std::vector<int>> byName;
  void Build(const Lang* lang, std::string_view text);
  // The local (parameter / variable) named `name` visible at byte offset `pos`, if any.
  const Symbol* VisibleLocal(const string& name, int pos) const;
  const Symbol* At(int pos) const;  // the symbol whose name starts exactly at pos
};

// ---- workspace index: kept on disk by lang::index (lang/core/index.h), which can also be asked more than this ----
// Extract for the index: also every identifier of the text (as often as it occurs), pointing into it.
std::vector<Symbol> ExtractForIndex(const Lang* lang, std::string_view text, std::vector<std::string_view>& idents);
struct Location {
  wstring path;  // "" = the current document
  Symbol s;
  wstring label;  // how it reads in a list, when that is more than container::name (from a language's resolver)
};
void Open(const wstring& root);     // a folder was opened: what was indexed of it before is there at once
void Rebuild(const wstring& root);  // brings it up to date with the file index; empty root clears
bool Building();
size_t SymbolCount();
extern std::function<void()> onReady;  // UI thread, after (re)builds
// Non-local symbols named `name` in files of the given group (-1 = any).
std::vector<Location> Lookup(const string& name, int group);
// Kind of the best known symbol with that name in the group: types first, then functions, constants, others.
std::optional<Kind> KnownKind(const string& name, int group);
// Walks every indexed symbol; return false to stop.
void ForEach(const std::function<bool(const wstring& path, const Symbol& s)>& fn);

// Definition candidates for `word` used at byte offset `pos` of the current document (path may be ""),
// best first. `member` = the word follows '.', '->' or '?.'.
std::vector<Location> FindDefinitions(const Lang* lang, const wstring& docPath, const DocSymbols& doc,
                                      const string& word, int pos, bool member);

// ---- semantic coloring ----
enum class Sem : uint8_t { None, Function, Type, Variable, Property, Constant };
struct SemSpan {
  int pos, len;  // document byte offsets
  Sem sem;
};
// Classifies identifiers of `text` (document offset `base`) from relative offset `from` on. `styles` has one
// lexer style per byte; only bytes whose style has plain[style] set are considered identifiers.
void Semantic(const Lang* lang, std::string_view text, const unsigned char* styles, const bool* plain, int base, int from,
              const DocSymbols& doc, std::vector<SemSpan>& out);
}  // namespace sym
