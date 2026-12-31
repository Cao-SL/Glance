// TypeScript's declarations of the language and the browser (lib.*.d.ts, res/tslib), which Glance carries for
// projects that have no typescript package of their own: packed into the program (tools/packlib.cpp) and unpacked to
// a folder beside the settings the first time a question needs them.
#pragma once
#include "../base.h"

namespace lang {

// The folder with the unpacked files, unpacking them first when it is not there yet; empty when that is not possible.
// May write some megabytes: not for the UI thread. Safe to call from several threads and several windows at once.
wstring BuiltinTsLib();

// The same for Python: typeshed's declarations of the standard library (res/typeshed), the folder holding "stdlib".
wstring BuiltinTypeshed();

// The same for PDFium (third_party/pdfium/bin), the library PDF files are shown with: the folder holding pdfium.dll.
// again: what is there is not what was packed (damaged, or changed by somebody): removed and unpacked once more.
wstring BuiltinPdfium(bool again = false);

}  // namespace lang
