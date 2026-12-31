PDFium (https://pdfium.googlesource.com/pdfium/), the build for Windows x64 without JavaScript and XFA from
https://github.com/bblanchon/pdfium-binaries, release `chromium/8244` (162.0.8244.0), unmodified.

`pdfium-win-x64.tgz` SHA-256 `10b05c6add7e0cdc5d675321b794215356c3ec48bff410c673d62a83538b798b`
`pdfium.dll` SHA-256 `f8cea576810eeec19bb58c26a9119759c50d9e418d6be39057e6b1437ef7f760`

`bin/` is packed into glance.exe (CMakeLists.txt) and unpacked the first time a PDF is opened (src/pdfdoc.cpp), with
the licences. `include/` holds the headers used. A PDF is untrusted input and PDFium runs inside Glance: take the
current release before each release of Glance (replace both folders; nothing else names the version).
