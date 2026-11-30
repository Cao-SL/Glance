// An open document (shown in one or more editor tabs).
#pragma once
#include "symbols.h"
#include "textio.h"

struct Lang;
class HugeDoc;

enum class DocKind { Text, Huge, Preview, Diff, Image };

struct Doc {
  DocKind kind = DocKind::Text;
  bool binary = false;  // not shown as text
  bool sciReady = false;  // per-document Scintilla settings applied
  wstring path;   // empty for untitled / virtual docs
  wstring title;  // tab title
  wstring tip;    // tooltip / status (full path or description)
  int untitled = 0;
  intptr_t sdoc = 0;  // Scintilla document pointer (Text/Diff)
  TextFormat fmt;
  const Lang* lang = nullptr;
  bool dirty = false;
  bool readOnly = false;
  bool plain = false;    // large file: no lexing/folding
  bool loading = false;  // background load in progress
  bool deleted = false;  // file removed on disk
  uint64_t mtime = 0, size = 0;
  bool tabSpaces = true;
  int tabWidth = 4;
  std::shared_ptr<HugeDoc> huge;
  std::weak_ptr<Doc> source;  // Preview: the markdown document
  wstring diffPath;           // Diff: file path
  bool diffStaged = false;
  int previewScrollLine = -1;  // scroll sync hint from the editor
  bool svgPreview = false;     // Preview of an SVG document (else Markdown)
  // code intelligence: symbols of the text at `version` (bumped on every modification)
  uint64_t version = 0, symsVersion = UINT64_MAX;
  int64_t symsLen = -1;
  const Lang* symsLang = nullptr;
  std::shared_ptr<sym::DocSymbols> syms;
  // change markers: the file's text in the git index (UTF-8); gitBaseState 0 unknown, 1 loading, 2 ready, 3 none
  string gitBase;
  int gitBaseState = 0;
  // autocomplete word cache
  uint64_t wordsVersion = UINT64_MAX;
  std::shared_ptr<std::unordered_map<string, int>> words;  // identifier -> occurrences

  bool IsVirtual() const { return path.empty(); }
  wstring DisplayPath() const { return path.empty() ? title : path; }
};
using DocPtr = std::shared_ptr<Doc>;
