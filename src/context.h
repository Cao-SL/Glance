// "Copy as context for an assistant": gathers files under a selection (honouring ignore rules) and formats them as
// Markdown code blocks or as a text tree. Pure functions without UI state: safe to call on a worker thread.
#pragma once
#include "base.h"

namespace ctx {

// ---- single code blocks (shared with Workbench::CopyAsMarkdown) ----
// LF line endings throughout, no trailing blank lines / spaces; "" when nothing is left.
string NormalizeText(std::string_view body);
// "`header`\n```lang\ntext\n```\n"; the header line is left out when empty. The fence is longer than any backtick run
// inside `text` (which must already be normalised).
string CodeBlock(const string& header, const string& lang, const string& text);
// The fence language tag for a file: the editor's language id, "" for plain text.
string LangTag(const wstring& path, std::string_view firstLine = {});
// UTF-8 text with LF line endings -> UTF-16 with CRLF (what the clipboard gets).
wstring ClipboardText(std::string_view utf8);

// ---- sizes ----
// A rough token count: ASCII bytes / 4 plus one per non-ASCII character (CJK is about one token per character).
uint64_t EstimateTokens(std::string_view utf8);
wstring TokenText(uint64_t tokens);  // "约 850 tokens", "约 1.2 万 tokens"
wstring SizeText(uint64_t bytes);    // "312 B", "48 KB", "1.2 MB"

// ---- collecting files ----
// Folder names never walked into outside a Git repository (inside one, .gitignore decides):
// .git .hg .svn (VCS data), node_modules, bower_components (JS packages), __pycache__, .venv, venv (Python),
// .vs, .idea (IDE state). Kept short on purpose: anything else is better excluded with a .gitignore.
bool IsHeavyDir(const wstring& name);
// The innermost Git work tree containing `path` (a folder with a .git entry), "" when none.
wstring RepoTopOf(const wstring& path);

using Cancelled = std::function<bool()>;  // polled while working; true = give up (result is discarded)

// Every file under `dir` (absolute paths, unsorted). In a Git repository this is `git ls-files --cached --others
// --exclude-standard` (nested repositories are listed with their own rules); elsewhere a walk that skips IsHeavyDir.
// A folder that Git ignores itself (say build/, selected by name) is walked instead.
// Stops after `maxFiles` (sets *truncated).
std::vector<wstring> ListFiles(const wstring& dir, size_t maxFiles, bool* truncated, const Cancelled& cancelled);

// Sorts paths in file tree order: folder by folder, subfolders before files, names compared like the tree view does.
void SortTreeOrder(std::vector<wstring>& paths);

// Expands a selection to files: selected files are kept as they are (even if ignored), folders are listed with
// ListFiles. Duplicates are dropped; the result is in tree order.
std::vector<wstring> ExpandSelection(const std::vector<wstring>& sel, size_t maxFiles, bool* truncated,
                                     const Cancelled& cancelled);

// ---- Markdown ----
struct Limits {
  uint64_t perFile = 256 << 10;  // larger files are skipped
  uint64_t total = 1 << 20;      // stop adding files once the text would grow past this
};
struct MdResult {
  string text;         // UTF-8, LF line endings
  int files = 0;       // files included
  int binary = 0;      // skipped: not text
  int large = 0;       // skipped: over Limits::perFile
  int unreadable = 0;  // skipped: could not be read (gone, locked)
  int empty = 0;       // skipped: nothing but blank space
  int overCap = 0;     // not added: Limits::total reached
  bool listTruncated = false;
  uint64_t tokens = 0;
  int Skipped() const { return binary + large + unreadable + empty; }
};
// One block per file: its path relative to `root` (forward slashes; absolute when outside it) in backticks, then a
// fenced block with the language tag. Blocks are separated by a blank line.
MdResult BuildMarkdown(const std::vector<wstring>& files, const wstring& root, const Limits& lim,
                       const Cancelled& cancelled);
// The status line for a result, e.g. "已复制 12 个文件 (约 48 KB，约 1.2 万 tokens) · 跳过 3 个 (2 个二进制，1 个超过 256 KB)".
// When nothing was included it says why.
wstring MdSummary(const MdResult& r, const Limits& lim);

// ---- tree ----
struct TreeResult {
  string text;  // UTF-8, LF line endings, no trailing newline
  int shown = 0, omitted = 0;
  bool listTruncated = false;
};
// A text tree of `dir` ("name/" first, then "├── " / "└── " lines; folders before files, tree view order). At most
// maxEntries lines below the root, then "… 另有 N 项". Folders without any listed file do not appear.
TreeResult BuildTree(const wstring& dir, size_t maxEntries, const Cancelled& cancelled);

}  // namespace ctx
