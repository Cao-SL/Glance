// HTML -> Markdown ("粘贴为 Markdown"): what a web page, ChatGPT / Claude.ai, GitHub or Word put on the clipboard as
// CF_HTML, as Markdown. A small tolerant tokenizer (implied end tags, unquoted attributes, Word's conditional
// sections) builds a tree of bounded depth; the converter walks it: headings, paragraphs, emphasis, links, images,
// nested and task lists, blockquotes, fenced code with its language, GFM tables, rules, KaTeX / MathJax / MathML as
// $…$ / $$…$$ from their TeX annotations. Scripts, styles, comments, buttons and hidden parts are dropped; relative
// URLs are resolved against the payload's SourceURL (or <base href>). Never recursive beyond the depth cap; the
// input is capped. Any thread.
#pragma once
#include "base.h"

namespace htmlmd {
struct Result {
  string markdown;  // UTF-8, "\n" line ends, no trailing newline
  int omittedImages = 0;  // embedded (data:) images too large to keep
};
// html: a CF_HTML payload (with its "Version:…" header: the fragment and SourceURL are used) or plain HTML.
Result Convert(const string& html, const string& sourceUrl = "");

// HTML character references in UTF-8 text decoded (named ones of HTML's common set, numeric ones).
string DecodeEntities(std::string_view s);

// The clipboard's "HTML Format" payload; false when there is none. In tests (SetTestHtml) the test payload instead.
bool ClipboardHtml(HWND owner, string& payload);
bool ClipboardHasHtml();  // (cheap: no clipboard read)
void SetTestHtml(bool on, const string& payload = "");
bool TestMode();

// Remote op (tests): htmlmd <in.html> | <out.md> [| sourceURL]
wstring Remote(const wstring& arg);
}  // namespace htmlmd
