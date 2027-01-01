// An open document (shown in one or more editor tabs).
#pragma once
#include "symbols.h"
#include "textio.h"

struct Lang;
struct OutlineTree;
class HugeDoc;
namespace blame {
struct State;
}
namespace diag {
struct DocMarks;
}
namespace hexview {
struct Edits;
}
namespace pdf {
class File;
}
namespace imgcmp {
struct State;
}
namespace csv {
struct Opts;
class Table;
}

// Pdf: a PDF file in the PDF view (pdfview.h)
// Hex: the file's bytes in the hex view (hexview.h) — a binary file, or any file opened with 以十六进制打开
// ImageCmp: two versions of an image (imagecmp.h); it has no path and no text
enum class DocKind { Text, Huge, Preview, Diff, Image, Hex, Pdf, ImageCmp };
enum class SidePreview { None, Follows, Locked };  // a preview beside the editor (previewfollow.h)

struct Doc {
  DocKind kind = DocKind::Text;
  bool binary = false;  // not shown as text (Hex: opened as hex because the file is binary)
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
  bool partial = false;  // memory ran out while its text was put in: never saved (a reload puts it right)
  bool deleted = false;  // file removed on disk
  bool noLineNumbers = false;  // no line number margin (a log filter view shows the source's numbers in its text)
  uint64_t mtime = 0, size = 0;
  // auto-save (autosave.h): diskConflict — the file changed on disk under unsaved edits that were kept (no
  // auto-save until a save by hand or a reload); autoSaveFailed — the version an auto-save failed at (retried
  // after the next edit)
  bool diskConflict = false;
  uint64_t autoSaveFailed = UINT64_MAX;
  // a question about the file on disk (reload? overwrite?) is open for this document: another change seen meanwhile
  // only sets diskRecheck, and the disk is looked at again once the question is answered
  bool diskAsking = false, diskRecheck = false;
  bool tabSpaces = true;
  int tabWidth = 4;
  std::shared_ptr<HugeDoc> huge;
  std::shared_ptr<hexview::Edits> hexEdits;  // Hex: the bytes typed over, not saved yet, and their undo (hexview.cpp)
  std::shared_ptr<pdf::File> pdf;            // Pdf: the open file, shared by the views (null: not read yet)
  std::shared_ptr<imgcmp::State> imgCmp;     // ImageCmp: what is compared, and where the view is
  std::weak_ptr<Doc> source;  // Preview: the markdown document
  wstring diffPath;           // Diff: file path
  wstring diffFrom;           // a git change that renamed the file: its old path, which the left side is read from
  bool diffStaged = false;
  bool diffReview = false;    // Diff: changes since the review checkpoint (not a git diff)
  // Diff shown side by side (DiffView) instead of as unified text: both versions as UTF-8
  bool sideBySide = false;
  string diffLeft, diffRight;
  wstring diffLeftLabel, diffRightLabel;
  uint64_t diffVersion = 0;   // bumped whenever the two texts are replaced
  wstring diffKey;            // identifies the comparison: opening it again reuses the tab
  wstring diffLeftPath;       // file the left side was read from ("" when none); watched like diffPath
  bool diffGit = false;       // a side comes from git: reloaded when the repository state changes
  // Re-reads both sides when a source changes; false keeps the current texts.
  std::function<bool(string& left, string& right)> diffReload;
  // A side on a network path (the share may be slow): reloaded on a worker (Workbench::ReloadCompare). Called on the
  // UI thread instead of diffReload, it returns the reading to run on a worker (file and git I/O only, no UI state),
  // or null when there is nothing to read from disk (diffReload then runs right here: the side is an open buffer).
  std::function<std::function<bool(string& left, string& right)>()> diffReloadOff;
  bool diffLoading = false;    // the first reading is in flight: no texts yet (the view says 正在读取…)
  int diffReads = 0;           // readings in flight (on workers)
  bool diffReadAgain = false;  // asked for once more while one was in flight: started when it ends
  // each reading is numbered when it starts; only one newer than what the texts came from replaces them (a
  // replacement right here — opening the comparison again, a reload of a local side — counts as the newest)
  uint64_t diffReadSeq = 0, diffShownSeq = 0;
  // the version (0 old, 1 new) definitions / references were last asked about in: their places in this file are
  // places in that text (DiffView::GoToLoc)
  int diffDefSide = 1, diffRefSide = 1;
  // a side is another document's unsaved buffer: reloaded shortly after that document changes
  std::weak_ptr<Doc> diffSource;
  uint64_t diffSourceStamp = 0;
  int previewScrollLine = -1;  // scroll sync hint from the editor
  int previewEditorTop = -1;   // the editor's first line when the preview was last put in step with it
  wstring previewPath;         // the file of `source` ("" untitled), known when that is closed
  SidePreview side = SidePreview::None;
  bool svgPreview = false;     // Preview of an SVG document (else Markdown)
  std::shared_ptr<csv::Opts> csvOpts;   // a CSV / TSV text: the delimiter chosen, the header row (csv.h)
  std::shared_ptr<csv::Table> csvTable; // Preview shown as a table (csvview.h) instead of Markdown
  // code intelligence: symbols of the text at `version` (bumped on every modification)
  uint64_t version = 0, symsVersion = UINT64_MAX;
  int64_t symsLen = -1;
  const Lang* symsLang = nullptr;
  const Lang* semLang = nullptr;  // the language its identifiers are coloured for
  std::shared_ptr<sym::DocSymbols> syms;
  // the outline's tree of the text at outlineVersion (outline.h): shared by the outline view and the breadcrumbs
  std::shared_ptr<const OutlineTree> outline;
  uint64_t outlineVersion = UINT64_MAX;
  int64_t outlineLen = -1;
  const Lang* outlineLang = nullptr;
  // bookmarks (bookmarks.h): the stored ones are in the text as markers (put there once, when first shown);
  // bmKey: the file they were stored under (follows a rename); bmAny: the text may carry some
  bool bmApplied = false, bmAny = false;
  wstring bmKey;
  // review notes (notes.h): the state of the notes the text's markers were put for; the markers (note, handle)
  uint64_t notesStamp = 0;
  std::vector<std::pair<int, int>> notesAt;
  // change markers: the file's text in the git index (UTF-8); gitBaseState 0 unknown, 1 loading, 2 ready, 3 none
  string gitBase;
  int gitBaseState = 0;
  bool gitBaseAgain = false;  // the repository changed while it was being read: read once more
  // full-file blame margin (git.toggleBlame); null until first switched on
  std::shared_ptr<blame::State> blame;
  // problems from the tasks' output shown in the text (editor.cpp, diag::); null until some were applied
  std::shared_ptr<diag::DocMarks> diag;
  // autocomplete word cache
  uint64_t wordsVersion = UINT64_MAX;
  std::shared_ptr<std::unordered_map<string, int>> words;  // identifier -> occurrences

  // The file on disk (its time stamp t) is not the version this document last read, wrote or was told about: the
  // time stamp differs or, for a text, hex or PDF document, the size. (The size catches another program writing within
  // the same time stamp as our own save or load: one NTFS tick, 2 s on FAT, a network share's rounding.)
  bool DiskDiffers(uint64_t t) const {
    return t != mtime || ((kind == DocKind::Text || kind == DocKind::Hex || kind == DocKind::Pdf) && FileSize(path) != size);
  }
  // The same with the size read already (with t, on a worker: a file on a network path)
  bool DiskDiffers(uint64_t t, uint64_t sz) const {
    return t != mtime || ((kind == DocKind::Text || kind == DocKind::Hex || kind == DocKind::Pdf) && sz != size);
  }

  bool IsVirtual() const { return path.empty(); }
  wstring DisplayPath() const { return path.empty() ? title : path; }
};
using DocPtr = std::shared_ptr<Doc>;
