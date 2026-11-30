// Language table: file associations, Lexilla lexers, keywords and theme styling.
#pragma once
#include "sci.h"

enum Syn : uint8_t {
  S_DEF, S_COM, S_DOC, S_KW, S_CTRL, S_TYPE, S_STR, S_NUM, S_PRE, S_OP, S_FN, S_VAR, S_RE, S_ESC, S_TAG, S_ATTR,
  S_HEAD, S_LINK, S_ERR, S_PROP, S_CONST, S_DADD, S_DDEL, S_DHEAD, S_DPOS, S_BOLD, S_ITALIC, S_CODE, S_QUOTE,
  S_STRIKE, S_LIST, S_INACTIVE, S_KEEP,
};

struct StyleMap {
  int style;
  Syn syn;
};

struct Lang {
  const wchar_t* id;
  const wchar_t* name;
  const char* lexer;  // Lexilla name, nullptr = plain text
  const wchar_t* exts;
  const wchar_t* files;
  const char* kw[4];
  const char* lineComment;
  const char* blockStart;
  const char* blockEnd;
  std::vector<StyleMap> map;  // manual mapping (lexers without lexical class tags) or overrides
  bool manual;                // map is the full mapping (no tag classification)
  std::vector<std::pair<const char*, const char*>> props;
};

const std::vector<Lang>& Langs();
const Lang* LangById(const wstring& id);
const Lang* PlainLang();
const Lang* LangForPath(const wstring& path, std::string_view firstLine = {});
// Installs lexer + styles on a Scintilla view for its current document.
// identStyles (256 entries, optional) receives which styles are plain identifiers (semantic coloring candidates).
void ApplyLang(const Sci& sci, const Lang* lang, bool plain, int zoom, bool* identStyles = nullptr);
// Base editor look (fonts, colors, margins); call once per view and after theme changes.
void ApplyEditorTheme(const Sci& sci, int zoom);
