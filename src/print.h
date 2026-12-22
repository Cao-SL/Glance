// 打印 (file.print): the active view through the system print dialog (printer, page range, copies, the selection,
// and a 选项 page: line numbers, header and footer), drawn with Direct2D into an XPS print job (vector text with the
// fonts embedded; "Microsoft Print to PDF" makes a PDF whose text can be selected — its file name is asked here).
//  - Code and text (also the text under a CSV / JSONL table, a unified diff, a huge file): the editor's monospace
//    font at 10 pt with the light theme's syntax colours whatever the app's theme, long lines wrapped, optional line
//    numbers, CJK through DirectWrite's font fallback. Coloured, paginated and spooled on a worker thread: a 50 MB
//    file does not stop the window.
//  - Markdown / Mermaid preview: the rendered document (headings, lists, tables, code colours, formulas, diagrams,
//    images) in the light theme, laid out for the page's column and cut into pages between lines and table rows (a
//    heading goes with what follows it; only a piece taller than a page is cut), in slices on the UI thread.
// Every page has a header (file name and folder) and a footer (the date, 第 N / M 页). The status bar shows the
// progress; a click there cancels (the job is withdrawn, a half-written file deleted). Not printed: images, the hex
// view and side-by-side diffs (the command is disabled there).
#pragma once
#include "base.h"

class HugeDoc;

namespace print {
bool CanPrint();     // the active view can be printed
void PrintActive();  // file.print: the dialog, then the job in the background
// A huge file is being read by a print job on a worker: it must not be saved now (the save lets go of the file
// the worker reads).
bool Reading(const HugeDoc* h);
void Shutdown();     // the window closes: a running job is cancelled (its half-written file deleted)
// Remote op (tests; never a real printer unless printer= names one): print to <out.pdf> [sel] [nolines] [noframe]
// [pages=a-b] [copies=n] [printer=<name>] — the active view without the dialog to "Microsoft Print to PDF" (the
// file is written by that printer); print state: "busy <progress>" | "idle <last message>"; print cancel.
wstring Remote(const wstring& arg);
}  // namespace print
