// Where a PDF view is in its document, to come back to (pdfview.h).
#pragma once

namespace pdf {
enum class Fit { Auto, Width, Page, Fixed };  // Auto: the width of the view, up to a size that is easy to read
struct Spot {
  int page = 0;     // 0-based: the page at the top of the view ...
  float y = 0;      // ... and the point of it there, points from its top
  float x = 0;      // scrolled sideways, points from where the pages are centred
  Fit fit = Fit::Auto;
  float zoom = 1;   // Fixed
};
}  // namespace pdf
