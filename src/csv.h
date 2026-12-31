// CSV / TSV: the record reader (RFC 4180) shared by the table view (csvview.h) and the editor's column colours, and
// the table model behind the view.
//
// Records: fields separated by the delimiter (comma, tab, semicolon or pipe: detected from the first records, or
// chosen by hand); a field in double quotes may hold the delimiter, line breaks and "" (one quote); records end at
// LF or CRLF outside quotes. A byte-order mark is skipped and a last line break does not start an empty record.
// The text is read in its own encoding (UTF-8, UTF-16, ANSI code pages: double-byte ones such as GBK keep their
// trail bytes out of the delimiter test) and decoded per record when shown.
//
// Table model: a worker scans the text once and keeps only where each record starts (8 bytes a record), the line
// it starts on (one number per 1024 records) and the records whose field count differs from the first one's. A
// text document's table reads a UTF-8 copy of the editor's text (its unsaved edits included; files under 64 MB); a
// large file's (HugeDoc) reads the file itself, in its encoding, a block at a time. Cells are decoded only for the
// rows drawn (a small cache). Sorting (a column, ascending / descending, stable; numbers when nearly all values
// are) and the filter (text in any field, or one column; case-insensitive) run on a worker too, in one pass over
// the records, and replace the shown order when done.
//
// JSON Lines (the source in the JSONL language: .jsonl .ndjson .jsonlines, or 按 JSONL 查看): the same model with
// a record per line (blank lines are no records) and columns that are paths into each record (jsonl.h): the
// top-level keys of the first 2000 records (first seen first, up to 64; a "值" column for records that are not
// objects) and paths added by hand (message.role). The scan checks every line is one JSON value (the invalid ones
// are kept like CSV rows with another field count, the reason found again when asked); a cell is the value found
// at its path in the record's text (no tree is built), sorting and filtering read the column's values the same way.
#pragma once
#include "doc.h"
#include "jsonl.h"

struct Lang;
struct Sci;

namespace csv {
constexpr uint32_t kLineStep = 1024;  // records per line-number checkpoint

// What a CSV text document uses (Doc::csvOpts): chosen by hand, else detected; and caches for the editor.
struct Opts {
  char delim = 0;      // chosen by hand (0: detected)
  bool header = true;  // the first record names the columns
  bool asCsv = false;  // shown as CSV by hand (按 CSV 查看): the language was set for it
  uint64_t detVersion = UINT64_MAX;  // the document version `detected` is of
  char detected = ',';
  char styled = 0;  // the delimiter the editor's colours were made with
  uint64_t namesVersion = UINT64_MAX;
  std::vector<wstring> names;  // the first record's fields (status bar)
  // JSONL
  std::vector<wstring> jsonCols;  // the columns added by hand (paths), kept for the next table of this document
  uint64_t blankVer = UINT64_MAX;  // the editor's 记录 N: blank lines before line k * 4096, of this version
  std::vector<uint32_t> blankCk;
};
Opts& OptsOf(Doc* d);

bool IsCsvLang(const Lang* l);
bool IsCsvDoc(const Doc* d);  // a text or large-file document in the CSV / TSV language
bool IsJsonlLang(const Lang* l);
bool IsJsonlDoc(const Doc* d);     // a text or large-file document in the JSONL language
bool IsTableSource(const Doc* d);  // CSV / TSV or JSONL: can be shown as a table
// JSONL: the record (0-based) a line of a text document holds, -1 for a blank line (blank lines are no records)
int64_t JsonlRecordAt(const Sci& sci, Doc* d, int64_t line);
// the delimiter the first records agree on (`ext`: the file's extension, the tie-breaker); ',' when none fits
char DetectDelimiter(std::string_view utf8, const wstring& ext);
wstring DelimName(char c);   // 逗号 (,) …
wstring DelimShort(char c);  // 逗号 / 制表符 / 分号 / 竖线 / "x"
char Delimiter(Doc* d);      // chosen, else detected from the start of the document
// sets the delimiter of a CSV document by hand (0: detect again): the editor's colours and its tables follow
void SetDelimiter(Doc* src, char c);
void SetHeader(Doc* src, bool on);

// The fields of one record (UTF-8; the line break at its end is ignored). starts: each field's byte offset in rec.
void SplitRecord(std::string_view rec, char delim, std::vector<string>& out, std::vector<size_t>* starts = nullptr);
// "12", "-3.5", "1e6", "1,234.5", " 42 ", "12%": a number (v); false: text
bool ParseNumber(std::string_view s, double& v);

// ---------------------------------------------------------------- table model
struct Data;
struct Job;

// a JSONL table's column
struct Column {
  wstring name;
  jsonl::Path path;   // empty: the whole value (shown for the records that are not objects)
  bool user = false;  // added by hand (can be removed)
};

// How a table was looked at, for one made later for the same document (previewfollow.h)
struct ViewMemo {
  char delim = 0;  // (Opts::delim) of other columns or records, the rest means nothing
  bool header = true, jsonl = false;
  int sortCol = -1, sortDir = 0, filterCol = -1;
  wstring filter;
  uint64_t top = 0, caretRow = 0, anchorRow = 0;
  uint32_t caretCol = 0, anchorCol = 0;
  float xoff = 0;
  std::vector<float> widths;
};

class Table {
 public:
  explicit Table(const DocPtr& src, const ViewMemo* as = nullptr);
  ViewMemo SaveView() const;
  ~Table();
  std::weak_ptr<Doc> src;
  wstring srcPath, srcTitle;

  // (UI thread) the source changed (edited, reloaded, finished loading, another delimiter): read it again, keeping
  // the sort and the filter. force: even if it looks unchanged.
  void Refresh(bool force = false);
  void Reorder();  // the header option changed: the rows again (sorted / filtered as before)
  void Poll();  // looks whether the source changed (a view shows the table: every few hundred ms)

  bool Ready() const { return data_ != nullptr; }
  wstring Busy() const;   // what a worker is doing ("正在解析 45%"), "" none
  double Progress() const;  // 0..1 (-1 none)
  const wstring& Error() const { return error_; }
  uint64_t Records() const;     // all records (the header included)
  uint32_t Cols() const;        // the most fields of any record
  bool Header() const;          // the first record is the header (and not a data row)
  char Delim() const;
  uint64_t DataRows() const;    // records shown as rows (without the header)
  uint64_t ViewRows() const;    // rows shown (the filter's)
  uint64_t RowAt(uint64_t view) const;  // the data row shown at a position (sorted / filtered order)
  int64_t ViewOf(uint64_t row) const;   // where a data row is shown, -1 filtered out
  uint64_t RecordOf(uint64_t row) const { return row + (Header() ? 1 : 0); }
  const std::vector<wstring>& Cells(uint64_t record);  // display text of a record's fields (cached)
  // JSONL: what each cell of a record is (jsonl::Kind; after Cells), null for CSV or a record not decoded
  const std::vector<uint8_t>* Kinds(uint64_t record) const;
  // a field's text (UTF-8, as is; JSONL: a string's content, other values as compact JSON)
  string RawField(uint64_t record, uint32_t col, size_t cap = SIZE_MAX);  // (JSONL: at most cap bytes)
  // the fields' texts of a record (as RawField: what copying copies); file: as with ReadRecord
  void FieldTexts(uint64_t record, std::vector<string>& out, HANDLE* file = nullptr);
  bool Jsonl() const;  // the records are JSON Lines
  bool Named() const { return Header() || Jsonl(); }  // the columns have names
  const std::vector<Column>& Columns() const { return cols_; }
  // JSONL: adds a column for a path (message.role); index: the new column (or the one that is that path already)
  bool AddColumn(const wstring& path, wstring* err, uint32_t* index);
  bool RemoveColumn(uint32_t col);  // a column added by hand
  // JSONL: why a record is not valid JSON (the line it is on, 1-based, and the column of the error, 1-based)
  bool RecordError(uint64_t record, wstring& why, int64_t* line = nullptr, int64_t* col = nullptr);
  uint64_t gotoRecord = UINT64_MAX;  // (the view) once the rows are read: put the caret on this record
  // a record's text (UTF-8, the line break included); file: an open handle to reuse (a large file's; closed by the caller)
  bool ReadRecord(uint64_t record, string& utf8, HANDLE* file = nullptr);
  wstring ColumnName(uint32_t col);  // the header's field, or "列 n"
  int BadFields(uint64_t record) const;  // the field count of a record that has not the first record's, else -1
  uint32_t FirstCols() const;
  bool Numeric(uint32_t col);  // the sampled values are numbers (shown right-aligned)
  size_t BadCount() const;
  wstring EncodingName() const;
  // where a field starts in the source: line (1-based), column (UTF-16 units, 1-based) and length; false: unknown
  bool SourcePos(uint64_t record, uint32_t col, int64_t& line, int64_t& colUnits, int64_t& len);
  // the same for n bytes at off in the record's text (UTF-8, as ReadRecord reads it)
  bool SourceAt(uint64_t record, size_t off, size_t n, int64_t& line, int64_t& colUnits, int64_t& len);
  void Prefetch(uint64_t firstView, uint64_t lastView);  // decodes the rows about to be drawn (one file open)

  // sorting / filtering (in the background for large tables); dir 0 none, 1 ascending, -1 descending
  int SortCol() const { return sortCol_; }
  int SortDir() const { return sortDir_; }
  void SetSort(int col, int dir);
  const wstring& Filter() const { return filter_; }
  int FilterCol() const { return filterCol_; }
  void SetFilter(const wstring& text, int col);
  bool SortNumeric() const { return sortNumeric_; }

  std::function<void()> onChange;  // new rows, order or progress (UI thread)

  // view state shared by the views of this table (so a tab shown again is where it was)
  uint64_t top = 0;      // first view row shown
  float xoff = 0;        // horizontal scroll (DIPs at zoom 0)
  uint64_t caretRow = 0, anchorRow = 0;  // view rows
  uint32_t caretCol = 0, anchorCol = 0;
  std::vector<float> widths;  // column widths (DIPs at zoom 0); empty: not sized yet
  uint64_t widthsFor = 0;     // the data generation the widths were sized for
  uint64_t Generation() const { return gen_; }
  uint64_t parseMs = 0, orderMs = 0;  // how long the last parse / sort+filter took (test hook)
  bool revealCaret = false;  // the order changed: the view scrolls the caret into sight
  bool resizeOnData = false;  // the columns are other ones (another delimiter): their widths go with the next read

 private:
  std::shared_ptr<const Data> data_;
  std::shared_ptr<const std::vector<uint32_t>> order_;  // shown data rows (null: all, in file order)
  std::shared_ptr<const std::vector<uint32_t>> perm_;   // the sort's order of all data rows (null: none)
  std::shared_ptr<const std::vector<bool>> mask_;       // the filter's rows (null: none)
  bool sortNumeric_ = false;
  int sortCol_ = -1, sortDir_ = 0, filterCol_ = -1;
  wstring filter_;
  int permCol_ = -1, permDir_ = 0;  // what perm_ is of
  wstring maskText_;
  int maskCol_ = -1;
  std::shared_ptr<Job> job_;
  wstring error_;
  uint64_t gen_ = 0;
  // the source as last read: changes are looked for against these
  intptr_t seenSdoc_ = 0;
  uint64_t seenVersion_ = UINT64_MAX, seenMtime_ = 0, changedAt_ = 0, lastChange_ = 0;
  bool header_ = true, headerOf_ = true;  // the header option asked for / of the shown rows
  bool seenLoading_ = false, pending_ = false;
  const void* seenHuge_ = nullptr;
  char seenDelim_ = 0;
  // cells
  struct Row {
    std::vector<wstring> cells;
    std::vector<uint8_t> kinds;  // (JSONL)
    uint64_t tick = 0;
  };
  std::unordered_map<uint64_t, Row> cache_;
  uint64_t tick_ = 0;
  std::vector<int8_t> numeric_;  // per column: -1 unknown, 0 text, 1 numbers
  std::vector<wstring> empty_;
  // JSONL columns: found in the records (with the data) and added by hand (extra_, also kept in the source's Opts)
  std::vector<Column> cols_;
  std::vector<const jsonl::Path*> colPaths_;
  std::vector<wstring> extra_;
  bool fmtJsonl_ = false;  // the format asked for (before its records are read)
  void SetColumns();  // cols_ from the data and extra_
  void ColumnsChanged();
  void MakeRow(const string& utf8, uint64_t record, Row& r);
  bool SourceIn(uint64_t record, const string& utf8, size_t fs, size_t fe, int64_t& line, int64_t& colUnits, int64_t& len);
  void Start(bool reparse);  // a worker: parse (reparse) and / or sort and filter
  void Publish(const std::shared_ptr<Job>& j);
};

// ---------------------------------------------------------------- the editor's CSV text
// Column colours: the CSV language has no Lexilla lexer: Scintilla asks the container (SCN_STYLENEEDED) and the
// fields get a colour per column (8, theme-aware), delimiters a muted one. A line's state is where it ends (inside
// a quoted field: which field), so records spanning lines keep their colours.
void SetupEditorStyles(const Sci& sci, Doc* d);  // after the language's styles were applied
void StyleNeeded(const Sci& sci, Doc* d, intptr_t endPos);
// the field at the caret: index (0-based) and the column's name ("" without a header); false: not a CSV document
bool CaretField(const Sci& sci, Doc* d, uint32_t& col, wstring& name);
void Restyle(Doc* d);  // the delimiter changed: colour again where it is shown
}  // namespace csv
