#include "pdfdoc.h"

#include "lang/tslib.h"

#include <bcrypt.h>

#include <condition_variable>
#include <map>

#include "fpdf_doc.h"
#include "fpdf_formfill.h"
#include "fpdf_progressive.h"
#include "fpdf_text.h"
#include "fpdfview.h"

namespace pdf {
namespace {

// ---------------------------------------------------------------- the library
#define PDFIUM_FUNCTIONS(X)                                                                                             \
  X(FPDF_InitLibraryWithConfig) X(FPDF_LoadCustomDocument) X(FPDF_CloseDocument) X(FPDF_GetLastError)                    \
  X(FPDF_GetPageCount) X(FPDF_GetPageSizeByIndexF) X(FPDF_GetDocUserPermissions) X(FPDF_LoadPage) X(FPDF_ClosePage)      \
  X(FPDF_GetPageWidthF) X(FPDF_GetPageHeightF) X(FPDF_PageToDevice) X(FPDFBitmap_CreateEx) X(FPDFBitmap_Destroy)         \
  X(FPDF_RenderPageBitmap_Start) X(FPDF_RenderPage_Continue) X(FPDF_RenderPage_Close) X(FPDFText_LoadPage)               \
  X(FPDFText_ClosePage) X(FPDFText_CountChars) X(FPDFText_GetUnicode) X(FPDFText_IsHyphen) X(FPDFText_GetCharBox)        \
  X(FPDFText_GetLooseCharBox) X(FPDFLink_LoadWebLinks) X(FPDFLink_CountWebLinks) X(FPDFLink_GetURL)                      \
  X(FPDFLink_CountRects) X(FPDFLink_GetRect) X(FPDFLink_CloseWebLinks) X(FPDFLink_Enumerate) X(FPDFLink_GetAnnotRect)    \
  X(FPDFLink_GetDest) X(FPDFLink_GetAction) X(FPDFBookmark_GetFirstChild) X(FPDFBookmark_GetNextSibling)                 \
  X(FPDFBookmark_GetTitle) X(FPDFBookmark_GetDest) X(FPDFBookmark_GetAction) X(FPDFAction_GetType)                       \
  X(FPDFAction_GetDest) X(FPDFAction_GetURIPath) X(FPDFDest_GetDestPageIndex) X(FPDFDest_GetView)                        \
  X(FPDFDest_GetLocationInPage) X(FPDFDOC_InitFormFillEnvironment) X(FPDFDOC_ExitFormFillEnvironment)                    \
  X(FORM_OnAfterLoadPage) X(FORM_OnBeforeClosePage) X(FPDF_FFLDraw) X(FPDF_SetFormFieldHighlightAlpha)

struct Api {
#define X(f) decltype(&::f) f = nullptr;
  PDFIUM_FUNCTIONS(X)
#undef X
} g_api;

HANDLE OpenShared(const wstring& path, DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE) {
  return CreateFileW(path.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

// The file is the one that was packed. (It lies where any program of the user can write.)
bool SameHash(HANDLE f) {
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(f, &size) || size.QuadPart > (64 << 20)) return false;
  std::vector<uint8_t> data((size_t)size.QuadPart);
  DWORD got = 0;
  if (!ReadFile(f, data.data(), (DWORD)data.size(), &got, nullptr) || got != data.size()) return false;
  BCRYPT_ALG_HANDLE alg = nullptr;
  uint8_t hash[32] = {};
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
  const bool ok = BCryptHash(alg, nullptr, 0, data.data(), (ULONG)data.size(), hash, sizeof hash) >= 0;
  BCryptCloseAlgorithmProvider(alg, 0);
  string hex;
  for (uint8_t b : hash) hex += "0123456789abcdef"[b >> 4], hex += "0123456789abcdef"[b & 15];
  return ok && hex == PDFIUM_SHA256;
}

// (a task: only one thread at a time)
bool LoadEngine(wstring& why) {
  static bool loaded = false;
  if (loaded) return true;
  HMODULE dll = nullptr;
  for (int go = 0; go < 2 && !dll; go++) {
    const wstring dir = lang::BuiltinPdfium(go > 0);
    if (dir.empty()) return why = L"无法解包 PDF 组件 (磁盘空间不足，或缓存文件夹不可写)", false;
    const wstring path = PathJoin(dir, L"pdfium.dll");
    HANDLE f = OpenShared(path, FILE_SHARE_READ);  // (nobody changes it between the look and the loading)
    if (f == INVALID_HANDLE_VALUE) continue;
    if (SameHash(f)) {
      dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!dll) why = L"无法加载 PDF 组件: " + Format(L"错误 %lu", GetLastError());
    }
    CloseHandle(f);
    if (!why.empty()) return false;
  }
  if (!dll) return why = L"PDF 组件的文件已损坏，重新解包也没有成功", false;
#define X(f)                                                               \
  g_api.f = (decltype(g_api.f))(void*)GetProcAddress(dll, #f);             \
  if (!g_api.f) return why = L"PDF 组件不完整: " + Widen(#f), false;
  PDFIUM_FUNCTIONS(X)
#undef X
  FPDF_LIBRARY_CONFIG cfg{};
  cfg.version = 2;
  g_api.FPDF_InitLibraryWithConfig(&cfg);
  return loaded = true;
}

// ---------------------------------------------------------------- the queue
struct Task {
  std::function<void()> work, failed;
};
std::mutex g_mu;
std::condition_variable g_cv;
std::multimap<int, Task> g_tasks;  // (equal keys stay in the order they came)
bool g_running = false;
std::vector<File::Impl*> g_open;  // tasks only

void ClosePages();

void Run() {
  for (;;) {
    Task t;
    {
      std::unique_lock l(g_mu);
      // (the next part of the same page is usually asked for at once; the pages stay loaded until nothing is)
      if (g_tasks.empty() && !g_cv.wait_for(l, std::chrono::milliseconds(400), [] { return !g_tasks.empty(); })) {
        l.unlock();
        ClosePages();
        l.lock();
        if (g_tasks.empty()) {
          g_running = false;
          return;
        }
      }
      t = std::move(g_tasks.begin()->second);
      g_tasks.erase(g_tasks.begin());
    }
    if (!job::Try(t.work) && t.failed) {
      t.work = nullptr;
      RunOnUI(std::move(t.failed));
    }
  }
}

// ---------------------------------------------------------------- characters
bool IsLookAlike(wchar_t c) {
  return (c >= 0xFB00 && c <= 0xFB06) || (c >= 0x2E80 && c <= 0x2FDF) || (c >= 0xF900 && c <= 0xFAFF);
}

void AddChar(PageText& t, uint32_t u, const Box& b) {
  wchar_t w[3] = {};
  int n = 1;
  if (u >= 0x10000 && u <= 0x10FFFF) w[0] = (wchar_t)(0xD7C0 + (u >> 10)), w[1] = (wchar_t)(0xDC00 + (u & 0x3FF)), n = 2;
  else w[0] = (wchar_t)u;
  wchar_t f[8] = {};
  if (n == 1 && IsLookAlike(w[0])) {
    int k = NormalizeString(NormalizationKC, w, 1, f, (int)std::size(f));
    if (k > 0 && k < (int)std::size(f)) {
      t.text.append(f, k);
      for (int i = 0; i < k; i++) {  // (each its share of the ligature)
        const float dx = (b.r - b.l) / k;
        t.boxes.push_back({b.l + dx * i, b.t, b.l + dx * (i + 1), b.b});
      }
      return;
    }
  }
  t.text.append(w, n);
  t.boxes.insert(t.boxes.end(), n, b);
}

wstring Utf16(const std::vector<uint8_t>& bytes, size_t n) {
  wstring s((const wchar_t*)bytes.data(), n / 2);
  while (!s.empty() && !s.back()) s.pop_back();
  for (wchar_t& c : s)
    if (c < 0x20) c = L' ';
  return Trim(s);
}
}  // namespace

// ---------------------------------------------------------------- a file
struct File::Impl {
  HANDLE file = INVALID_HANDLE_VALUE;
  FPDF_FILEACCESS access{};
  FPDF_DOCUMENT doc = nullptr;
  FPDF_FORMFILLINFO info{};
  FPDF_FORMHANDLE form = nullptr;
  struct Loaded {
    int index;
    FPDF_PAGE page;
  };
  std::vector<Loaded> loaded;  // the last used one first
  struct Block {
    uint64_t at = UINT64_MAX, used = 0;
    DWORD n = 0;
    std::vector<uint8_t> data;
  } blocks[8];
  uint64_t clock = 0;

  ~Impl() {
    ClosePages();
    if (form) g_api.FPDFDOC_ExitFormFillEnvironment(form);
    if (doc) g_api.FPDF_CloseDocument(doc);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    std::erase(g_open, this);
  }

  void ClosePages(size_t keep = 0) {
    while (loaded.size() > keep) {
      if (form) g_api.FORM_OnBeforeClosePage(loaded.back().page, form);
      g_api.FPDF_ClosePage(loaded.back().page);
      loaded.pop_back();
    }
  }

  FPDF_PAGE Page(int i) {
    for (size_t k = 0; k < loaded.size(); k++)
      if (loaded[k].index == i) {
        std::rotate(loaded.begin(), loaded.begin() + k, loaded.begin() + k + 1);
        return loaded[0].page;
      }
    ClosePages(1);
    FPDF_PAGE p = g_api.FPDF_LoadPage(doc, i);
    if (!p) return nullptr;
    loaded.insert(loaded.begin(), {i, p});
    if (form) g_api.FORM_OnAfterLoadPage(p, form);
    return p;
  }

  // PDFium asks for a few hundred bytes at a time.
  bool Read(uint64_t at, uint8_t* out, size_t n) {
    constexpr uint64_t kBlock = 64 << 10;
    while (n) {
      const uint64_t start = at / kBlock * kBlock;
      Block* b = &blocks[0];
      for (Block& x : blocks) {
        if (x.at == start) {
          b = &x;
          break;
        }
        if (x.used < b->used) b = &x;
      }
      if (b->at != start) {
        b->at = UINT64_MAX;
        b->data.resize((size_t)kBlock);
        OVERLAPPED o{};
        o.Offset = (DWORD)start, o.OffsetHigh = (DWORD)(start >> 32);
        if (!ReadFile(file, b->data.data(), (DWORD)kBlock, &b->n, &o)) return false;
        b->at = start;
      }
      b->used = ++clock;
      const size_t off = (size_t)(at - start);
      if (off >= b->n) return false;  // (shorter than it was)
      const size_t k = std::min(n, (size_t)b->n - off);
      memcpy(out, b->data.data() + off, k);
      out += k, at += k, n -= k;
    }
    return true;
  }

  // Where a point of a page's own coordinates is on the page as it is shown.
  static void Place(FPDF_PAGE p, float w, float h, double x, double y, float& ox, float& oy) {
    constexpr float k = 64;
    int dx = 0, dy = 0;
    g_api.FPDF_PageToDevice(p, 0, 0, (int)(w * k), (int)(h * k), 0, x, y, &dx, &dy);
    ox = dx / k, oy = dy / k;
  }
  static Box PlaceBox(FPDF_PAGE p, float w, float h, double l, double t, double r, double b) {
    float x1, y1, x2, y2;
    Place(p, w, h, l, t, x1, y1);
    Place(p, w, h, r, b, x2, y2);
    return {std::min(x1, x2), std::min(y1, y2), std::max(x1, x2), std::max(y1, y2)};
  }
};

namespace {
void ClosePages() {
  for (File::Impl* f : g_open) f->ClosePages();
}

// Where a destination leads. (Its height is turned over without loading that page: right unless the page is turned.)
void Target(const File& f, FPDF_DOCUMENT doc, FPDF_DEST dest, int& page, float& y) {
  page = -1, y = -1;
  if (!dest) return;
  const int p = g_api.FPDFDest_GetDestPageIndex(doc, dest);
  if (p < 0 || p >= (int)f.pages.size()) return;
  page = p;
  FPDF_BOOL hasX = 0, hasY = 0, hasZoom = 0;
  FS_FLOAT px = 0, py = 0, zoom = 0;
  if (!g_api.FPDFDest_GetLocationInPage(dest, &hasX, &hasY, &hasZoom, &px, &py, &zoom)) hasY = 0;
  if (!hasY) {  // a view: fit the width (2) or a rectangle (4), at a height
    unsigned long n = 0;
    FS_FLOAT v[4] = {};
    const unsigned long kind = g_api.FPDFDest_GetView(dest, &n, v);
    if (kind == PDFDEST_VIEW_FITH && n >= 1) py = v[0], hasY = 1;
    else if (kind == PDFDEST_VIEW_FITR && n >= 4) py = v[3], hasY = 1;
  }
  if (hasY && std::isfinite(py)) y = std::clamp(f.pages[p].h - py, 0.f, f.pages[p].h);
}

wstring UriOf(FPDF_DOCUMENT doc, FPDF_ACTION a) {
  if (!a || g_api.FPDFAction_GetType(a) != PDFACTION_URI) return {};
  const unsigned long n = g_api.FPDFAction_GetURIPath(doc, a, nullptr, 0);
  if (n < 2 || n > 8192) return {};
  string s(n, 0);
  g_api.FPDFAction_GetURIPath(doc, a, s.data(), n);
  while (!s.empty() && !s.back()) s.pop_back();
  return Trim(Widen(s));
}

void ReadMarks(File& f, FPDF_DOCUMENT doc) {
  constexpr size_t kMax = 20000;
  std::unordered_set<void*> seen;  // (a damaged outline may lead back into itself)
  std::vector<uint8_t> buf;
  std::vector<std::pair<FPDF_BOOKMARK, int>> todo;  // the next one of each level
  if (FPDF_BOOKMARK b = g_api.FPDFBookmark_GetFirstChild(doc, nullptr)) todo.push_back({b, 0});
  while (!todo.empty() && f.marks.size() < kMax) {
    auto [b, depth] = todo.back();
    todo.pop_back();
    if (!seen.insert(b).second) continue;
    if (FPDF_BOOKMARK n = g_api.FPDFBookmark_GetNextSibling(doc, b)) todo.push_back({n, depth});
    Mark m;
    m.depth = depth;
    const unsigned long n = g_api.FPDFBookmark_GetTitle(b, nullptr, 0);
    if (n >= 2 && n < 65536) {
      buf.assign(n, 0);
      g_api.FPDFBookmark_GetTitle(b, buf.data(), n);
      m.title = Utf16(buf, n);
    }
    if (m.title.empty()) m.title = L"(无标题)";
    FPDF_DEST dest = g_api.FPDFBookmark_GetDest(doc, b);
    if (!dest)
      if (FPDF_ACTION a = g_api.FPDFBookmark_GetAction(b); a && g_api.FPDFAction_GetType(a) == PDFACTION_GOTO)
        dest = g_api.FPDFAction_GetDest(doc, a);
    Target(f, doc, dest, m.page, m.y);
    f.marks.push_back(std::move(m));
    if (depth < 64)
      if (FPDF_BOOKMARK c = g_api.FPDFBookmark_GetFirstChild(doc, b)) todo.push_back({c, depth + 1});
  }
}
}  // namespace

File::File(std::unique_ptr<Impl> p) : p_(std::move(p)) {}

File::~File() {
  // (a shared_ptr: std::function wants to be able to copy)
  Post(kOpen, [p = std::shared_ptr<Impl>(std::move(p_))]() mutable { p.reset(); }, kNoMemQuiet);
}

std::shared_ptr<File> File::Open(const wstring& path, const wstring& password, OpenError& error, wstring& why) {
  auto fail = [&](OpenError e, const wstring& text = {}) {
    error = e;
    if (!text.empty()) why = text;
    return nullptr;
  };
  if (!LoadEngine(why)) return fail(OpenError::NoEngine);
  auto p = std::make_unique<Impl>();
  p->file = OpenShared(path);
  if (p->file == INVALID_HANDLE_VALUE) {
    const DWORD e = GetLastError();
    return fail(OpenError::Io, e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? wstring(L"文件不存在") : Format(L"错误 %lu", e));
  }
  LARGE_INTEGER size{};
  GetFileSizeEx(p->file, &size);
  if (!size.QuadPart) return fail(OpenError::Empty);
  if (size.QuadPart > 0xFFFFFFFFll) return fail(OpenError::Unsupported, L"文件超过 4 GB");
  p->access.m_FileLen = (unsigned long)size.QuadPart;
  p->access.m_Param = p.get();
  p->access.m_GetBlock = [](void* self, unsigned long at, unsigned char* out, unsigned long n) -> int {
    int ok = 0;
    job::Try([&] { ok = ((Impl*)self)->Read(at, out, n); });
    return ok;
  };
  g_open.push_back(p.get());
  const string pw = Narrow(password);
  p->doc = g_api.FPDF_LoadCustomDocument(&p->access, pw.empty() ? nullptr : pw.c_str());
  if (!p->doc) {
    switch (g_api.FPDF_GetLastError()) {
      case FPDF_ERR_PASSWORD: return fail(OpenError::Password);
      case FPDF_ERR_SECURITY: return fail(OpenError::Unsupported, L"不支持它的加密方式");
      case FPDF_ERR_FILE: return fail(OpenError::Io, L"读取失败");
      default: return fail(OpenError::NotPdf);
    }
  }
  const int n = g_api.FPDF_GetPageCount(p->doc);
  if (n <= 0) return fail(OpenError::NotPdf);
  auto f = std::make_shared<File>(std::move(p));
  Impl& im = *f->p_;
  f->password = password;
  f->pages.resize(n);
  for (int i = 0; i < n; i++) {
    FS_SIZEF s{};
    if (!g_api.FPDF_GetPageSizeByIndexF(im.doc, i, &s) || !(s.width > 0) || !(s.height > 0)) s = {612, 792};
    f->pages[i] = {std::clamp(s.width, 1.f, 20000.f), std::clamp(s.height, 1.f, 20000.f)};
  }
  f->canCopy = (g_api.FPDF_GetDocUserPermissions(im.doc) & 0x10) != 0;
  ReadMarks(*f, im.doc);
  // Form fields are drawn with what is filled in; nothing is typed into them, so nothing of this is ever called.
  im.info.version = 1;
  im.info.FFI_Invalidate = [](FPDF_FORMFILLINFO*, FPDF_PAGE, double, double, double, double) {};
  im.info.FFI_SetCursor = [](FPDF_FORMFILLINFO*, int) {};
  im.info.FFI_SetTimer = [](FPDF_FORMFILLINFO*, int, TimerCallback) { return 0; };
  im.info.FFI_KillTimer = [](FPDF_FORMFILLINFO*, int) {};
  im.info.FFI_GetLocalTime = [](FPDF_FORMFILLINFO*) { return FPDF_SYSTEMTIME{}; };
  im.info.FFI_GetPage = [](FPDF_FORMFILLINFO*, FPDF_DOCUMENT, int) -> FPDF_PAGE { return nullptr; };
  im.info.FFI_GetRotation = [](FPDF_FORMFILLINFO*, FPDF_PAGE) { return 0; };
  im.info.FFI_ExecuteNamedAction = [](FPDF_FORMFILLINFO*, FPDF_BYTESTRING) {};
  im.form = g_api.FPDFDOC_InitFormFillEnvironment(im.doc, &im.info);
  if (im.form) g_api.FPDF_SetFormFieldHighlightAlpha(im.form, 0);
  error = OpenError::None;
  return f;
}

bool File::Render(const Tile& t, std::vector<uint8_t>& out, const std::function<bool()>& stop) {
  if (t.w <= 0 || t.h <= 0) return false;
  FPDF_PAGE page = p_->Page(t.page);
  if (!page || stop()) return false;
  out.assign((size_t)t.w * t.h * 4, 0xFF);
  FPDF_BITMAP bmp = g_api.FPDFBitmap_CreateEx(t.w, t.h, FPDFBitmap_BGRx, out.data(), t.w * 4);
  if (!bmp) return false;
  IFSDK_PAUSE pause{};
  pause.version = 1;
  pause.user = (void*)&stop;
  pause.NeedToPauseNow = [](IFSDK_PAUSE* p) -> FPDF_BOOL { return (*(const std::function<bool()>*)p->user)(); };
  int s = g_api.FPDF_RenderPageBitmap_Start(bmp, page, -t.x, -t.y, t.pageW, t.pageH, 0, FPDF_ANNOT, &pause);
  while (s == FPDF_RENDER_TOBECONTINUED && !stop()) s = g_api.FPDF_RenderPage_Continue(page, &pause);
  g_api.FPDF_RenderPage_Close(page);
  const bool ok = s == FPDF_RENDER_DONE;
  if (ok && p_->form) g_api.FPDF_FFLDraw(p_->form, bmp, page, -t.x, -t.y, t.pageW, t.pageH, 0, FPDF_ANNOT);
  g_api.FPDFBitmap_Destroy(bmp);
  return ok;
}

std::shared_ptr<const PageText> File::Text(int index) {
  auto t = std::make_shared<PageText>();
  FPDF_PAGE page = p_->Page(index);
  if (!page) return t;
  const float w = pages[index].w, h = pages[index].h;
  FPDF_TEXTPAGE tp = g_api.FPDFText_LoadPage(page);
  ScopeExit close{[&] {
    if (tp) g_api.FPDFText_ClosePage(tp);
  }};
  const int n = tp ? g_api.FPDFText_CountChars(tp) : 0;
  t->text.reserve(n), t->boxes.reserve(n);
  int lineAt = 0;
  Box line{};
  bool any = false;  // the line has a character with a place
  auto end = [&] {
    const int b = (int)t->text.size();
    if (b > lineAt && any) t->lines.push_back({lineAt, b, line});
    lineAt = b, any = false;
  };
  for (int i = 0; i < n; i++) {
    uint32_t u = g_api.FPDFText_GetUnicode(tp, i);
    if (u == '\r' || u == 0) continue;
    if (u == '\n') {
      if (!t->text.empty() && t->text.back() != L'\n') {
        const Box& last = t->boxes.back();
        AddChar(*t, u, {last.r, last.t, last.r, last.b});
      }
      end();
      continue;
    }
    if (u == 0x02 || u == 0xFFFE || g_api.FPDFText_IsHyphen(tp, i) == 1) {
      int k = i + 1;
      while (k < n && (g_api.FPDFText_GetUnicode(tp, k) == '\r' || g_api.FPDFText_GetUnicode(tp, k) == '\n')) k++;
      // The word goes on in the next line (PDFium leaves out the line break then). A number, a name (Jean-Paul) or
      // anything else keeps its hyphen.
      const uint32_t v = k < n ? g_api.FPDFText_GetUnicode(tp, k) : 0;
      if (v && v < 0x10000 && IsCharLowerW((wchar_t)v) && !t->text.empty() && IsCharAlphaW(t->text.back())) {
        i = k - 1;
        end();
        continue;
      }
      u = '-';
    }
    if (u < 0x20) u = ' ';
    Box b{};
    FS_RECTF r{};
    double cl = 0, cr = 0, cb = 0, ct = 0;
    const bool tight = g_api.FPDFText_GetCharBox(tp, i, &cl, &cr, &cb, &ct) && cr > cl && ct > cb;
    if (g_api.FPDFText_GetLooseCharBox(tp, i, &r) && r.right > r.left && r.top != r.bottom) {
      b = Impl::PlaceBox(page, w, h, r.left, r.top, r.right, r.bottom);
      // (some fonts claim to be many times as tall as they are)
      if (tight) {
        const Box g = Impl::PlaceBox(page, w, h, cl, ct, cr, cb);
        if (b.b - b.t > 3 * std::max(g.b - g.t, g.r - g.l) && b.b - b.t > 40) b = g;
      }
    } else if (tight) b = Impl::PlaceBox(page, w, h, cl, ct, cr, cb);
    const bool placed = b.r > b.l && b.b > b.t;
    if (!placed) {  // (a space PDFium put between two words: where the one before ends)
      if (t->boxes.empty()) b = {};
      else b = {t->boxes.back().r, t->boxes.back().t, t->boxes.back().r, t->boxes.back().b};
    } else {
      const float mid = (b.t + b.b) / 2, lmid = (line.t + line.b) / 2;
      if (any && u != ' ' && !((mid > line.t && mid < line.b) || (lmid > b.t && lmid < b.b))) end();
      if (!any) line = b, any = true;
      else line = {std::min(line.l, b.l), std::min(line.t, b.t), std::max(line.r, b.r), std::max(line.b, b.b)};
    }
    AddChar(*t, u, b);
  }
  end();

  int pos = 0;
  FPDF_LINK l = nullptr;
  while (t->links.size() < 5000 && g_api.FPDFLink_Enumerate(page, &pos, &l)) {
    FS_RECTF r{};
    if (!g_api.FPDFLink_GetAnnotRect(l, &r)) continue;
    Link k;
    k.box = Impl::PlaceBox(page, w, h, r.left, r.top, r.right, r.bottom);
    FPDF_DEST dest = g_api.FPDFLink_GetDest(p_->doc, l);
    FPDF_ACTION a = g_api.FPDFLink_GetAction(l);
    if (!dest && a && g_api.FPDFAction_GetType(a) == PDFACTION_GOTO) dest = g_api.FPDFAction_GetDest(p_->doc, a);
    Target(*this, p_->doc, dest, k.page, k.y);
    if (k.page < 0) k.url = UriOf(p_->doc, a);
    if (k.page >= 0 || !k.url.empty()) t->links.push_back(std::move(k));
  }
  if (FPDF_PAGELINK web = tp ? g_api.FPDFLink_LoadWebLinks(tp) : nullptr) {  // addresses that are only text
    const size_t own = t->links.size();
    const int count = std::min(g_api.FPDFLink_CountWebLinks(web), 5000);
    for (int i = 0; i < count; i++) {
      const int len = g_api.FPDFLink_GetURL(web, i, nullptr, 0);
      if (len < 2 || len > 8192) continue;
      wstring url(len, 0);
      g_api.FPDFLink_GetURL(web, i, (unsigned short*)url.data(), len);
      while (!url.empty() && !url.back()) url.pop_back();
      const int rects = std::min(g_api.FPDFLink_CountRects(web, i), 50);
      for (int k = 0; k < rects; k++) {
        double left, top, right, bottom;
        if (!g_api.FPDFLink_GetRect(web, i, k, &left, &top, &right, &bottom)) continue;
        Link x;
        x.box = Impl::PlaceBox(page, w, h, left, top, right, bottom);
        x.url = url;
        const float mx = (x.box.l + x.box.r) / 2, my = (x.box.t + x.box.b) / 2;
        if (std::none_of(t->links.begin(), t->links.begin() + own, [&](const Link& o) { return o.box.Has(mx, my); }))
          t->links.push_back(std::move(x));
      }
    }
    g_api.FPDFLink_CloseWebLinks(web);
  }
  return t;
}

void Post(Order order, std::function<void()> work, NoMem failed) {
  bool start;
  {
    std::lock_guard l(g_mu);
    g_tasks.insert({order, {std::move(work), std::move(failed.fn)}});
    start = !std::exchange(g_running, true);
  }
  if (!start) return g_cv.notify_one();
  StartJob(Run, [] {  // no thread for it: none of what waits will be done
    std::multimap<int, Task> all;
    {
      std::lock_guard l(g_mu);
      all.swap(g_tasks);
      g_running = false;
    }
    for (auto& [o, t] : all)
      if (t.failed) t.failed();
  });
}

bool IsPdfPath(const wstring& path) { return PathExt(path) == L"pdf"; }

bool SniffPdf(const wstring& path) {
  HANDLE f = OpenShared(path);
  if (f == INVALID_HANDLE_VALUE) return false;
  char buf[1024];
  DWORD got = 0;
  const bool ok = ReadFile(f, buf, sizeof buf, &got, nullptr);
  CloseHandle(f);
  return ok && std::string_view(buf, got).find("%PDF-") != std::string_view::npos;
}

}  // namespace pdf
