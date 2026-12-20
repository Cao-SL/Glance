// 文本工具: built-in text transformations, no external tools.
//  - JSON (JSON: 格式化 / 压缩 / 检查语法): an own streaming parser (iterative: any nesting depth) that keeps the key
//    order, the text of every number and every string byte for byte; comments and trailing commas are accepted and
//    kept (压缩 refuses text with comments rather than dropping them); several top-level values (JSON Lines) are
//    formatted one after the other / minified one per line. Indentation follows the document. The selections, else
//    the whole document. Large texts run on a worker (progress and cancel in the status bar); the result is applied
//    only if the document did not change meanwhile. A syntax error changes nothing: message with 行/列, caret there.
//  - lines (selected lines, else the whole document; the final line end is kept): 删除重复行 (first occurrence kept),
//    删除空行 (also white-space-only lines), 反转行顺序, 按自然顺序排序 (file2 < file10).
//  - encode / decode of each selection: Base64 (UTF-8; decode accepts white space and the URL-safe alphabet), URL
//    percent-encoding (UTF-8), JSON string escapes (\n \" \uXXXX with surrogate pairs), HTML entities. Decoded line
//    ends become the document's; decoding to something that is not UTF-8 text is refused.
//  - insert at every caret: a UUID v4 (BCryptGenRandom), the local date and time (also ISO 8601 with offset).
//  - columns: 插入序号 (a number or letters at every caret / rectangle row, or at the start of every selected line;
//    asks "起始 [步长] [位数] [x|X|d]": start, step, zero padding, decimal / hex; "A" or "aa" counts in letters),
//    按字符对齐 (pads the selected lines so the first occurrence of a separator such as = : // lines up; CJK and
//    emoji count two columns, tabs to the next tab stop; lines without it are left alone).
// Every change is one undo step; read-only and huge (HugeDoc) documents are refused with a message.
#pragma once
#include "base.h"

struct StatusItem;

namespace texttools {
void RegisterCommands();  // text.* (文本: / JSON: in the command palette)
// The editor context menu's 转换 submenu: item i has the command id first + i and runs ids[i].
HMENU BuildMenu(int first, bool readOnly, bool hasSel, std::vector<wstring>& ids);
void AddStatusItems(std::vector<StatusItem>& items);  // a JSON job running for a while: progress, click cancels
bool Busy();                                          // a JSON job is running

// The JSON engine (any thread), exposed for the test hook.
namespace json {
enum class Mode { Format, Minify, Validate };
struct Options {
  Mode mode = Mode::Format;
  bool strict = false;  // comments, trailing commas and several top-level values are errors
  string eol = "\n";    // line end written
  string unit = "    ";  // one indentation level
  string base;          // indentation of the first line (a selection inside indented text)
  size_t maxOut = 256u << 20;
  std::atomic<size_t>* progress = nullptr;  // bytes read are added to it
  const std::atomic<bool>* cancel = nullptr;
};
struct Result {
  bool ok = false, cancelled = false, tooBig = false, commentRefused = false;
  string out;
  size_t errPos = 0;  // byte offset of the error in the input
  wstring err;
  size_t openPos = SIZE_MAX;  // the bracket left open (error at the end of the text)
  char openCh = 0;
  size_t values = 0, topValues = 0, maxDepth = 0;
  bool comments = false, trailingCommas = false;
};
bool Process(std::string_view text, const Options& o, Result& r);
}  // namespace json

// test hook: state | cancel | items | menu | select <a> <b> | addsel <a> <b> | rect <anchor> <caret> | sels | view |
// dump <file> | undo | redo | seq <spec> | align <separator> | <name>: runs the command text.<name>
wstring Remote(const wstring& arg);
}  // namespace texttools
