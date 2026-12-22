// Markdown -> HTML, for people and tools that do not read Markdown (Word, Outlook, 飞书 / 钉钉 / 企业微信, mail):
//  - 复制为富文本: CF_HTML ("HTML Format", UTF-8) + CF_UNICODETEXT on the clipboard. Every element carries inline
//    styles (Word and web editors drop classes and <style>); code keeps the editor's syntax colours (light theme);
//    Mermaid diagrams and formulas are PNG images (data URIs, drawn offscreen at 2x on white), local images are
//    embedded as data URIs (over the size cap: file:/// links).
//  - 导出为 HTML: one self-contained file: GitHub-like CSS (light, prints well), Mermaid as inline SVG, formulas as
//    PNG data URIs, local images embedded (over the cap: the relative link as written), heading anchors.
// A separate md4c pass with the preview's flags and its math pre-pass, so the output matches what the preview shows.
// Called on the UI thread (formulas, diagrams and syntax colours use DirectWrite / Direct2D / a hidden Scintilla). A
// copy / export that takes long (many formulas or diagrams, large images) goes on in the background: drawn in slices
// on a UI timer, encoded on workers; the status bar shows the progress (a click cancels), then the message.
#pragma once
#include "base.h"

namespace mdhtml {
struct Options {
  bool clipboard = true;  // inline styles + PNG diagrams; false: an exported page (CSS + SVG diagrams)
  wstring dir, root;      // the document's folder ("" when unsaved) and the workspace folder: local images
  bool absoluteLinks = false;  // a page saved away from the document: images not embedded linked by file URL
};
struct Output {
  string html;    // UTF-8: the body's content
  wstring text;   // plain text of the same content (CF_UNICODETEXT)
  wstring title;  // the first heading's text ("" when none)
  int images = 0, embedded = 0, linked = 0, diagrams = 0, diagramErrors = 0, maths = 0, mathImages = 0;
};
Output Convert(const string& markdown, const Options& o);
// The exported page around a converted body.
string Page(const Output& body, const wstring& title);
// The CF_HTML payload (version 0.9 header with byte offsets, then an HTML document holding the fragment).
string CfHtml(const string& fragment, const string& sourceUrl = "");

// 复制为富文本: converts and puts HTML + plain text on the clipboard. selectionText: the plain text to put instead of
// the converted text ("" to use the converted). Returns the message to show; *ok tells success. *pending: it goes on
// in the background (returns ""; the status bar reports; a copy made meanwhile by something else is not overwritten).
wstring CopyRich(const string& markdown, const wstring& dir, HWND owner, const wstring& selectionText = L"", bool* ok = nullptr,
                 bool* pending = nullptr);
// 导出为 HTML: path "" asks with a save dialog (in the document's folder, named after it: docPath). Returns the
// message to show ("" when cancelled, or *pending: in the background, as CopyRich).
wstring ExportHtml(const string& markdown, const wstring& docPath, HWND owner, const wstring& path = L"", bool* ok = nullptr,
                   bool* pending = nullptr);

// The Markdown a selection of whole source lines stands for: dedented (a nested item is not read as indented code)
// and followed by the document's link reference definitions (so [text][ref] still resolves).
string SourceSlice(const string& doc, int firstLine, int endLine);

// Tests: on, copies never reach the clipboard; the last copy's payload and text are kept here instead.
void SetTestClipboard(bool on);
bool TestClipboard();
const string& TestHtml();
const wstring& TestText();
// Remote op (tests): mdhtml <in.md> | <out.html> [| clip|export]: converts a file (clip: writes the CF_HTML payload);
// mdhtml state: "busy …" while a copy / export goes on in the background, else "idle <its message>"; mdhtml cancel.
wstring Remote(const wstring& arg);

// ---- implemented in markdown.cpp (the preview's own pieces, so both agree)
bool MathPrepass(const string& in, string& out);  // \(…\) / \[…\] / $$ blocks and image paths with spaces as md4c reads them; an image's size: "#glance-size=WxH" on its path
wstring Slug(const wstring& heading);              // GitHub-style anchor
wstring LocalTarget(const wstring& target, const wstring& dir, const wstring& root);  // a link / image's local file
struct SynSpan {
  uint32_t a, b;  // UTF-16 offsets in the code
  uint32_t rgb;
  bool bold, italic;
};
// The editor's light-theme syntax colours of a fenced block's code (info: the fence's info string); empty: plain.
std::vector<SynSpan> CodeColors(const wstring& info, const wstring& code);
}  // namespace mdhtml
