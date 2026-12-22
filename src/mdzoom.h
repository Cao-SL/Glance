// The zoom viewer of the Markdown preview (放大查看): one Mermaid diagram or image of the document over the whole
// preview pane, like a lightbox. Diagrams are drawn again as vectors at the zoom (sharp at any size, in the current
// theme's colours), raster images from their full-resolution pixels (decoded on a worker; the preview's own copy is
// scaled down), SVG images as vectors. Fit / 100% / zoom at the cursor / drag to pan; Esc closes. The state lives
// here; the code is MarkdownView's (markdown.cpp: opening and following the document, mdzoom.cpp: the viewer).
#pragma once
#include "imageview.h"
#include "mermaid.h"

constexpr wchar_t kIconZoomIn = 0xEB81, kIconZoomOut = 0xEB82;  // codicons zoom-in / zoom-out

struct MdZoom {
  enum Kind { Diagram, Image } kind = Diagram;
  // the target in the document, followed when the document changes (MarkdownView::ZoomFollow)
  const void* key = nullptr;  // its MdBlock (a reparse keeps the blocks whose content is unchanged)
  int block = -1;             // the block's index
  int ordinal = 0, count = 0; // diagram: the ordinal-th (0-based) of count diagrams
  int srcLine = 0;
  // diagram: its source and the preview's font sizes it is built at; the build (shares the preview's cache)
  wstring code;
  float bodyFs = 14.5f, codeFs = 13, s = 1;
  bool laid = false;  // mb laid out for code
  mermaid::Block mb;
  std::shared_ptr<mermaid::Diagram> d;  // what is drawn: the newest good build (kept while a newer one is pending)
  wstring note;                         // the newest source cannot be drawn: why (the last good build shows)
  // image: its file; the full-resolution pixels of a raster one and their bitmap on the pane's render target
  wstring path;
  wstring url;       // a network image's address ("data:" for an embedded one): path is only its cache file
  int imgIndex = 0;  // the image's index in its text (to find it again)
  std::shared_ptr<ImageView::Pixels> px;
  bool decoding = false;
  wstring decodeErr;
  uint64_t decodeSeq = 0;
  uint64_t stamp = 0;  // the file's time and size when it was decoded (a change on disk decodes it again)
  ComPtr<ID2D1Bitmap> bmp;
  ID2D1RenderTarget* bmpRt = nullptr;
  wstring title;
  // view: fit, or a scale with the target's centre panned from the view area's centre
  bool fit = true;
  float zoom = 1, panX = 0, panY = 0;
  bool dragging = false, hint = true;  // hint: the help line, until the view is first zoomed or panned
  float dragX = 0, dragY = 0, dragPanX = 0, dragPanY = 0;
  int hoverBtn = -1;
};
