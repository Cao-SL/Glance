// PDF files, read and drawn by PDFium (third_party/pdfium), which glance.exe carries packed and unpacks beside its
// settings when the first PDF is opened; without a PDF it is never loaded.
// PDFium is not thread-safe: everything that calls it runs as a task on one queue (Post), on a worker thread that ends
// when the queue is empty. The UI thread never calls it and never waits for it.
// The file is read in pieces as they are needed, shared for writing and deleting: other programs can replace it (a
// document being typeset again), and a large one is never read whole.
#pragma once
#include "base.h"

namespace pdf {

bool IsPdfPath(const wstring& path);  // *.pdf
bool SniffPdf(const wstring& path);   // "%PDF-" in the first KB (reads the file)

// Points (1/72 inch) from the top left corner of the page as it is shown (its own rotation applied), y down.
struct Box {
  float l = 0, t = 0, r = 0, b = 0;
  bool Has(float x, float y) const { return x >= l && x < r && y >= t && y < b; }
};
struct PageSize {
  float w = 0, h = 0;
};
struct Link {
  Box box;
  int page = -1;  // 0-based target in this file, -1: url
  float y = -1;   // place in that page, -1: its top
  wstring url;
};
// The text of a page in reading order. Lines end with '\n'. A word divided by a hyphen at the end of a line is whole,
// and ligatures and the look-alike radicals some fonts map Chinese characters to are ordinary characters, so that what
// is copied and searched is what is read.
struct PageText {
  struct Line {
    int a = 0, b = 0;  // [a, b) of `text`
    Box box;
  };
  wstring text;
  std::vector<Box> boxes;  // one for each UTF-16 unit of `text`
  std::vector<Line> lines;
  std::vector<Link> links;
};
struct Mark {  // an entry of the document's own outline
  wstring title;
  int depth = 0;
  int page = -1;  // -1: leads nowhere
  float y = -1;
};
// What part of a page, at what size
struct Tile {
  int page = 0;
  int pageW = 0, pageH = 0;        // the whole page, pixels
  int x = 0, y = 0, w = 0, h = 0;  // the part of it
  bool operator==(const Tile&) const = default;
};

enum class OpenError { None, NoEngine, Io, NotPdf, Password, Unsupported, Empty };

class File {
 public:
  // Everything below but the data is for tasks only. The last reference may go on any thread.
  static std::shared_ptr<File> Open(const wstring& path, const wstring& password, OpenError& error, wstring& why);
  // BGRX, w * h * 4 bytes. False: `stop` said so, or it cannot be drawn. (`stop` is asked again and again.)
  bool Render(const Tile& t, std::vector<uint8_t>& out, const std::function<bool()>& stop);
  std::shared_ptr<const PageText> Text(int page);

  std::vector<PageSize> pages;  // not empty
  std::vector<Mark> marks;
  wstring password;
  bool canCopy = true;  // the file does not forbid it

  struct Impl;
  explicit File(std::unique_ptr<Impl> p);
  ~File();

 private:
  std::unique_ptr<Impl> p_;
};

// Runs `work` after the tasks posted before it with the same or a smaller `order`. It hands its result over itself
// (RunOnUI); `failed` runs on the UI thread when it gets no memory.
enum Order { kOpen, kDraw, kText, kAhead, kFind };
void Post(Order order, std::function<void()> work, NoMem failed);

}  // namespace pdf
