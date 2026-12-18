// JSON Lines (.jsonl / .ndjson / .jsonlines): one JSON value per line. The small JSON reader behind the JSONL table
// (csv.h: a csv::Table in JSONL mode) and its record detail tree (csvview.h).
//
// Everything works on the text of one record (UTF-8, a line). No DOM is built for the table: a value at a path is
// found by walking the text and skipping what is not on the path (strings and brackets only), so a column of a
// million records sorts without allocating per record. The validator and the tree builder share one recursive
// descent reader with a depth cap (kMaxDepth, deeper text is an error, never a stack overflow); strings decode
// \uXXXX escapes with surrogate pairs (a lone surrogate becomes U+FFFD). A tree keeps a budget of nodes and of
// children per container: beyond it a container is kept as its text (shown collapsed, copied whole).
#pragma once
#include "base.h"

namespace jsonl {
constexpr int kMaxDepth = 256;
constexpr size_t kMaxKids = 5000;  // children of one container built into a tree (the rest are counted)

enum class Kind : uint8_t { Missing, String, Number, True, False, Null, Object, Array, Bad };

// A path into a value: object keys and array indices (.messages[2].content).
struct Seg {
  string key;          // a member's name (UTF-8)
  int64_t index = -1;  // >= 0: an array element ([2])
  bool operator==(const Seg& o) const { return index == o.index && key == o.key; }
};
using Path = std::vector<Seg>;
// "message.role", ".messages[2].content", "usage.input_tokens", "[\"a.b\"].c", "$.x": false (and why) when malformed
bool ParsePath(std::wstring_view text, Path& out, wstring* err = nullptr);
// the path as text: lead ".messages[2].content" (the detail tree's 复制路径), else "messages[2].content"
wstring PathText(const Path& p, bool lead);

bool IsBlank(std::string_view s);  // white space only
// the record is one JSON value (white space around it allowed); else errPos (byte offset) and why (Chinese)
bool Validate(std::string_view rec, size_t* errPos = nullptr, wstring* why = nullptr);

// the raw text of the value at path (the whole value for an empty path); false: not there (or the text is cut)
bool Find(std::string_view rec, const Path& p, std::string_view& raw);
// the values of several paths in one pass over the record's members (raws[i] empty / kinds Missing: not there)
void FindAll(std::string_view rec, const std::vector<const Path*>& paths, std::vector<std::string_view>& raws);
Kind KindOf(std::string_view raw);
// the members of an object / items of an array (raw text), -1 when not a container
int64_t CountMembers(std::string_view raw);
// the top-level keys of an object record, first seen first, added to keys (up to max in all); false: not an object
bool TopKeys(std::string_view rec, std::vector<string>& keys, std::unordered_set<string>& seen, size_t max);

// a string value's text (raw: with its quotes), decoded; at most cap bytes
string Unescape(std::string_view raw, size_t cap = SIZE_MAX);
// a value without the white space between its tokens, strings decoded where that keeps it valid JSON (non-ASCII
// as UTF-8, \uXXXX of letters as the letters); at most cap bytes (then "…")
void Compact(std::string_view raw, string& out, size_t cap = SIZE_MAX);
// the text of a value for sorting, filtering and copying: a string's content, a number / true / false / null as
// written, an object / array compact
void ValueText(std::string_view raw, string& out, size_t cap = SIZE_MAX);
// what a table cell shows: strings without quotes (line breaks as ↵), numbers / true / false / null as written,
// objects / arrays as compact JSON when short, else "{…3 键}" / "[…5 项]"; kind: what the value is
wstring CellText(std::string_view raw, Kind& kind, size_t maxChars);
// a value pretty-printed (two spaces; a string: its content)
string Pretty(std::string_view raw);
// any value in the record (strings decoded, numbers, true / false / null; not the keys) contains needle (lower-case
// ASCII, compared case-insensitively for ASCII)
bool MatchAny(std::string_view rec, std::string_view needle);

// ---------------------------------------------------------------- tree (the record detail)
struct Node {
  Kind kind = Kind::Null;
  string key;          // a member's name
  int64_t index = -1;  // an array element's position
  string text;         // a string's content; a number / true / false / null as written
  std::vector<Node> kids;
  int64_t count = 0;   // members / items (all of them: kids may hold fewer)
  bool lazy = false;   // a container over the budget: not built (kids empty), shown as a summary
  uint32_t off = 0, len = 0;  // the value's raw text in the record
};
bool ParseTree(std::string_view rec, Node& root, size_t* errPos = nullptr, wstring* why = nullptr);
}  // namespace jsonl
