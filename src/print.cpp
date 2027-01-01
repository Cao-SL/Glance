// 打印: see print.h.
//
// Why Direct2D printing (ID2D1PrintControl into an XPS print job) and not GDI / Scintilla's SCI_FORMATRANGE:
// GDI has no font fallback for the editor's monospace fonts (Chinese would print as boxes), and the Markdown preview
// is drawn with Direct2D anyway. The print control turns the same drawing calls into vector XPS (text stays text, the
// fonts are embedded as subsets); a driver that wants something else gets it converted by the print system.
#include "print.h"

#include <cderr.h>
#include <d3d11.h>
#include <documenttarget.h>
#include <ocidl.h>
#include <prntvpt.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <winspool.h>

#include "commands.h"
#include "doc.h"
#include "editor.h"
#include "gfx.h"
#include "hugedoc.h"
#include "languages.h"
#include "lexstyle.h"
#include "markdown.h"
#include "mermaid.h"
#include "settings.h"
#include "sci.h"
#include "workbench.h"

namespace print {
namespace {
constexpr float kMm = 96.f / 25.4f;
constexpr float kPt = 96.f / 72.f;
constexpr float kHeadH = 32.f;  // from the top of the printable box to the body (header and its rule)
constexpr float kFootH = 24.f;  // from the body to the bottom of the box (footer)
constexpr size_t kPiece = 4096;  // a longer line is laid out in pieces of this many UTF-16 units

struct Opts {
  bool lineNumbers = true, frame = true;
};
Opts SavedOpts() {
  return {settings::GetBool(L"print", L"lineNumbers", true), settings::GetBool(L"print", L"headerFooter", true)};
}

// Where a job goes and the page it is laid out for.
struct Target {
  wstring printer, port, driver;
  std::vector<BYTE> devmode;
  wstring outFile;                   // written to this file (print to file; "": to the printer)
  float pageW = 816, pageH = 1056;   // the paper (DIPs)
  float left = 0, top = 0, right = 0, bottom = 0;  // the box printed in (DIPs from the paper's corner)
  std::vector<std::pair<int, int>> ranges;  // pages asked for (1-based, inclusive; empty: all)
  int copies = 1;                    // made here (the driver does not make copies itself)
  bool selection = false;
};

struct FrameInfo {
  wstring name, where, date;
  bool on = true;
};

// The paper and its margins from a printer DC (the unprintable edges are respected).
bool Geometry(HDC dc, Target& t, wstring& err) {
  int dpx = GetDeviceCaps(dc, LOGPIXELSX), dpy = GetDeviceCaps(dc, LOGPIXELSY);
  int pw = GetDeviceCaps(dc, PHYSICALWIDTH), ph = GetDeviceCaps(dc, PHYSICALHEIGHT);
  int hr = GetDeviceCaps(dc, HORZRES), vr = GetDeviceCaps(dc, VERTRES);
  int ox = GetDeviceCaps(dc, PHYSICALOFFSETX), oy = GetDeviceCaps(dc, PHYSICALOFFSETY);
  if (dpx <= 0 || dpy <= 0 || hr <= 0 || vr <= 0) {
    err = L"无法读取打印机的纸张信息";
    return false;
  }
  if (pw <= 0 || ph <= 0) pw = hr, ph = vr, ox = oy = 0;
  float kx = 96.f / dpx, ky = 96.f / dpy;
  t.pageW = pw * kx, t.pageH = ph * ky;
  float minL = ox * kx + kMm, minT = oy * ky + kMm;
  float minR = std::max(0, pw - ox - hr) * kx + kMm, minB = std::max(0, ph - oy - vr) * ky + kMm;
  auto box = [&](float l, float tp, float r, float b) {
    t.left = std::max(l, minL), t.top = std::max(tp, minT);
    t.right = t.pageW - std::max(r, minR), t.bottom = t.pageH - std::max(b, minB);
  };
  box(18 * kMm, 12 * kMm, 15 * kMm, 12 * kMm);
  if (t.right - t.left < 60 * kMm || t.bottom - t.top < 60 * kMm) box(5 * kMm, 5 * kMm, 5 * kMm, 5 * kMm);  // (small paper)
  if (t.right - t.left < 25 * kMm || t.bottom - t.top < 25 * kMm) {
    err = L"纸张太小，无法打印";
    return false;
  }
  return true;
}

bool IsFilePort(const wstring& port, const wstring& driver) {
  return IEq(port, L"PORTPROMPT:") || IEq(port, L"FILE:") || IEq(driver, L"Microsoft Print To PDF") ||
         IEq(driver, L"Microsoft XPS Document Writer v4") || IEq(driver, L"Microsoft XPS Document Writer");
}

// A printer by name, with its default settings (tests; the dialog is not shown).
bool TargetFor(const wstring& printer, Target& t, wstring& err) {
  HANDLE h = nullptr;
  if (!OpenPrinterW((LPWSTR)printer.c_str(), &h, nullptr)) {
    err = L"找不到打印机 " + printer;
    return false;
  }
  t.printer = printer;
  LONG n = DocumentPropertiesW(nullptr, h, (LPWSTR)printer.c_str(), nullptr, nullptr, 0);
  if (n > 0) {
    t.devmode.assign((size_t)n, 0);
    if (DocumentPropertiesW(nullptr, h, (LPWSTR)printer.c_str(), (DEVMODEW*)t.devmode.data(), nullptr, DM_OUT_BUFFER) < 0)
      t.devmode.clear();
  }
  DWORD need = 0;
  GetPrinterW(h, 2, nullptr, 0, &need);
  if (need) {
    std::vector<BYTE> buf(need);
    if (GetPrinterW(h, 2, buf.data(), need, &need)) {
      auto* pi = (PRINTER_INFO_2W*)buf.data();
      if (pi->pPortName) t.port = pi->pPortName;
      if (pi->pDriverName) t.driver = pi->pDriverName;
    }
  }
  ClosePrinter(h);
  HDC dc = CreateDCW(L"WINSPOOL", printer.c_str(), nullptr, t.devmode.empty() ? nullptr : (DEVMODEW*)t.devmode.data());
  if (!dc) {
    err = L"无法连接打印机 " + printer;
    return false;
  }
  bool ok = Geometry(dc, t, err);
  DeleteDC(dc);
  return ok;
}

// ---------------------------------------------------------------- the print job (XPS through the print system)
// PrintTicket of the DEVMODE the dialog returned (paper, orientation, copies, duplex, …); prntvpt.dll is loaded when
// first printing.
ComPtr<IStream> Ticket(const Target& t) {
  if (t.devmode.empty()) return nullptr;
  using Open = HRESULT(WINAPI*)(PCWSTR, DWORD, HPTPROVIDER*);
  using Conv = HRESULT(WINAPI*)(HPTPROVIDER, ULONG, PDEVMODE, EPrintTicketScope, IStream*);
  using Close = HRESULT(WINAPI*)(HPTPROVIDER);
  static HMODULE dll = LoadLibraryExW(L"prntvpt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!dll) return nullptr;
  auto open = (Open)GetProcAddress(dll, "PTOpenProvider");
  auto conv = (Conv)GetProcAddress(dll, "PTConvertDevModeToPrintTicket");
  auto close = (Close)GetProcAddress(dll, "PTCloseProvider");
  if (!open || !conv || !close) return nullptr;
  HPTPROVIDER p = nullptr;
  if (FAILED(open(t.printer.c_str(), 1, &p))) return nullptr;
  ComPtr<IStream> s;
  bool ok = SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &s)) &&
            SUCCEEDED(conv(p, (ULONG)t.devmode.size(), (PDEVMODE)t.devmode.data(), kPTJobScope, s.Get()));
  close(p);
  if (!ok) return nullptr;
  LARGE_INTEGER zero{};
  s->Seek(zero, STREAM_SEEK_SET, nullptr);
  return s;
}

// The job's state as the print system reports it (any thread).
class StatusSink : public IPrintDocumentPackageStatusEvent {
 public:
  std::atomic<int> completion{-1};  // PrintDocumentPackageCompletion once finished
  std::atomic<HRESULT> status{S_OK};
  std::atomic<uint32_t> pages{0};
  HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ~StatusSink() {
    if (done) CloseHandle(done);
  }
  STDMETHODIMP QueryInterface(REFIID iid, void** pv) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IDispatch) || iid == __uuidof(IPrintDocumentPackageStatusEvent)) {
      *pv = static_cast<IPrintDocumentPackageStatusEvent*>(this);
      AddRef();
      return S_OK;
    }
    *pv = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
  STDMETHODIMP_(ULONG) Release() override {
    ULONG r = InterlockedDecrement(&ref_);
    if (!r) delete this;
    return r;
  }
  STDMETHODIMP GetTypeInfoCount(UINT* n) override {
    *n = 0;
    return S_OK;
  }
  STDMETHODIMP GetTypeInfo(UINT, LCID, ITypeInfo**) override { return E_NOTIMPL; }
  STDMETHODIMP GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override { return E_NOTIMPL; }
  STDMETHODIMP Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP PackageStatusUpdated(PrintDocumentPackageStatus* s) override {
    if (!s) return S_OK;
    pages = s->CurrentPage;
    if (s->Completion != PrintDocumentPackageCompletion_InProgress) {
      status = s->PackageStatus;
      completion = (int)s->Completion;
      SetEvent(done);
    }
    return S_OK;
  }

 private:
  LONG ref_ = 1;
};

// One print job: the package target, the file it writes (print to file) and the Direct2D print control.
struct Spool {
  ComPtr<IPrintDocumentPackageTarget> target;
  ComPtr<IStream> file;
  wstring filePath;
  StatusSink* sink = nullptr;
  ComPtr<IConnectionPoint> cp;
  DWORD cookie = 0;
  ComPtr<ID3D11Device> d3d;
  ComPtr<ID2D1Device> dev;
  ComPtr<ID2D1DeviceContext> dc;
  ComPtr<IWICImagingFactory> wic;
  ComPtr<ID2D1PrintControl> ctl;
  bool closed = false, cancelled = false;

  ~Spool() { Release(); }
  HRESULT Open(ID2D1Factory1* f, const Target& t, const wstring& jobName, wstring& err) {
    ComPtr<IPrintDocumentPackageTargetFactory> tf;
    HRESULT hr = CoCreateInstance(__uuidof(PrintDocumentPackageTargetFactory), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&tf));
    if (FAILED(hr)) return err = L"打印系统不可用", hr;
    if (!t.outFile.empty()) {
      hr = SHCreateStreamOnFileEx(t.outFile.c_str(), STGM_CREATE | STGM_WRITE | STGM_SHARE_DENY_WRITE, FILE_ATTRIBUTE_NORMAL,
                                  TRUE, nullptr, &file);
      if (FAILED(hr)) return err = L"无法写入文件 " + t.outFile, hr;
      filePath = t.outFile;
    }
    ComPtr<IStream> ticket = Ticket(t);
    hr = tf->CreateDocumentPackageTargetForPrintJob(t.printer.c_str(), jobName.c_str(), file.Get(), ticket.Get(), &target);
    if (FAILED(hr)) return err = L"无法开始打印任务 (打印机 " + t.printer + L")", hr;
    ComPtr<IConnectionPointContainer> cpc;
    if (SUCCEEDED(target.As(&cpc)) && SUCCEEDED(cpc->FindConnectionPoint(__uuidof(IPrintDocumentPackageStatusEvent), &cp))) {
      sink = new StatusSink;
      if (FAILED(cp->Advise(sink, &cookie))) cookie = 0, cp.Reset();
    }
    static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                               D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_1};
    for (D3D_DRIVER_TYPE dt : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
      hr = D3D11CreateDevice(nullptr, dt, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels),
                             D3D11_SDK_VERSION, &d3d, nullptr, nullptr);
      if (SUCCEEDED(hr)) break;
    }
    ComPtr<IDXGIDevice> dxgi;
    if (SUCCEEDED(hr)) hr = d3d.As(&dxgi);
    if (SUCCEEDED(hr)) hr = f->CreateDevice(dxgi.Get(), &dev);
    if (SUCCEEDED(hr)) hr = dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc);
    if (SUCCEEDED(hr)) hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (SUCCEEDED(hr)) {
      D2D1_PRINT_CONTROL_PROPERTIES pp{D2D1_PRINT_FONT_SUBSET_MODE_DEFAULT, 300.f, D2D1_COLOR_SPACE_SRGB};
      hr = dev->CreatePrintControl(wic.Get(), target.Get(), &pp, &ctl);
    }
    if (FAILED(hr)) err = L"无法创建打印设备";
    return hr;
  }
  // One page: draw(dc) records it (false: drop it, nothing added). Returns the drawing's result.
  HRESULT Page(float w, float h, const std::function<bool(ID2D1DeviceContext*)>& draw, bool* dropped = nullptr) {
    ComPtr<ID2D1CommandList> cl;
    HRESULT hr = dc->CreateCommandList(&cl);
    if (FAILED(hr)) return hr;
    dc->SetTarget(cl.Get());
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    bool keep = draw(dc.Get());
    hr = dc->EndDraw();
    dc->SetTarget(nullptr);
    if (FAILED(hr)) return hr;
    hr = cl->Close();
    if (FAILED(hr)) return hr;
    if (!keep) {
      if (dropped) *dropped = true;
      return S_OK;
    }
    return ctl->AddPage(cl.Get(), D2D1::SizeF(w, h), nullptr);
  }
  HRESULT Close() {
    closed = true;
    return ctl ? ctl->Close() : E_FAIL;
  }
  void Cancel() {
    if (target && !cancelled) target->Cancel();
    cancelled = true;
  }
  // 1: finished, 0: still being written, -1: failed or cancelled
  int State() const {
    if (!sink || !cookie) return 1;  // (no status from the print system: done once closed)
    int c = sink->completion;
    if (c < 0) return 0;
    return c == PrintDocumentPackageCompletion_Completed ? 1 : -1;
  }
  void Release() {
    if (cp && cookie) cp->Unadvise(cookie);
    cookie = 0;
    cp.Reset();
    ctl.Reset();
    dc.Reset();
    dev.Reset();
    d3d.Reset();
    wic.Reset();
    target.Reset();
    file.Reset();
    if (sink) sink->Release(), sink = nullptr;
  }
};

wstring HrText(HRESULT hr) { return Format(L" (0x%08X)", (unsigned)hr); }

void DrawFrame(ID2D1DeviceContext* dc, const Target& t, const FrameInfo& f, const wstring& ui, int page, int total) {
  if (!f.on) return;
  IDWriteFactory5* dw = gfx::DW();
  ComPtr<ID2D1SolidColorBrush> ink, grey, rule;
  dc->CreateSolidColorBrush(Hex(0x303030), &ink);
  dc->CreateSolidColorBrush(Hex(0x6E6E6E), &grey);
  dc->CreateSolidColorBrush(Hex(0xB8B8B8), &rule);
  if (!ink || !grey || !rule) return;
  float fs = 8.5f * kPt, w = t.right - t.left;
  auto make = [&](const wstring& s, float width, bool bold, bool right, wchar_t delim) {
    ComPtr<IDWriteTextFormat> fmt;
    ComPtr<IDWriteTextLayout> l;
    if (FAILED(dw->CreateTextFormat(ui.c_str(), nullptr, bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, fs, L"zh-cn", &fmt)))
      return l;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt->SetTextAlignment(right ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
    ComPtr<IDWriteInlineObject> sign;
    dw->CreateEllipsisTrimmingSign(fmt.Get(), &sign);
    DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, (UINT32)delim, delim ? 1u : 0u};
    fmt->SetTrimming(&tr, sign.Get());
    dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), fmt.Get(), std::max(1.f, width), fs * 1.6f, &l);
    return l;
  };
  // header: the file's name, its folder at the right; a rule under them
  float nameW = 0;
  if (auto l = make(f.name, w * 0.62f, true, false, 0)) {
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    nameW = m.width;
    dc->DrawTextLayout({t.left, t.top}, l.Get(), ink.Get());
  }
  if (!f.where.empty() && w - nameW - 20 > 30)
    if (auto l = make(f.where, w - nameW - 20, false, true, L'\\')) dc->DrawTextLayout({t.left + nameW + 20, t.top}, l.Get(), grey.Get());
  float ry = t.top + 19;
  dc->DrawLine({t.left, ry}, {t.right, ry}, rule.Get(), 0.6f);
  // footer: the date, the page number
  float fy = t.bottom - fs * 1.45f;
  if (auto l = make(f.date, w / 2, false, false, 0)) dc->DrawTextLayout({t.left, fy}, l.Get(), grey.Get());
  wstring pn = Format(L"第 %d / %d 页", page, total);
  if (auto l = make(pn, w / 2, false, true, 0)) dc->DrawTextLayout({t.left + w / 2, fy}, l.Get(), grey.Get());
}

// The pages to print (0-based, in order; copies repeated) of total.
std::vector<int> Order(const Target& t, int total, wstring& err) {
  std::vector<int> one;
  if (t.ranges.empty())
    for (int i = 0; i < total; i++) one.push_back(i);
  for (auto [a, b] : t.ranges) {
    if (a > b) std::swap(a, b);
    for (int p = std::max(a, 1); p <= std::min(b, total); p++) one.push_back(p - 1);
  }
  if (one.empty()) {
    err = Format(L"所选页码超出了文档的范围 (共 %d 页)", total);
    return {};
  }
  std::vector<int> all;
  for (int c = 0; c < std::max(1, t.copies); c++) all.insert(all.end(), one.begin(), one.end());
  return all;
}

// ---------------------------------------------------------------- jobs
struct Job {
  std::atomic<bool> cancel{false};
  Target t;
  FrameInfo frame;
  Opts o;
  wstring ui, mono;  // font families
  uint64_t wait = 0;
  wstring shown;  // the status text shown
  bool finished = false;
  virtual ~Job() = default;
};

std::shared_ptr<Job>& Running() {
  static auto* j = new std::shared_ptr<Job>();  // (never destroyed: a job still running at exit is left to the process end)
  return *j;
}
wstring g_last = L"none", g_lastText;  // the last job's result (tests), and as told

void CancelJob();

// The status-bar text (UI thread); a click cancels the job.
void Show(const std::shared_ptr<Job>& j, const wstring& text) {
  if (!g_wb || j->cancel || j->finished || Running() != j || text == j->shown) return;
  j->shown = text;
  j->wait = g_wb->BeginWait(text, text + L"\n点击取消打印", [] { CancelJob(); });
}

// The job is over (UI thread): the status bar and the message.
void Finish(const std::shared_ptr<Job>& j, int level, const wstring& msg, const wstring& test) {
  if (j->finished) return;
  j->finished = true;
  if (Running() == j) Running().reset();
  if (g_wb && j->wait) g_wb->EndWait(std::exchange(j->wait, 0));
  g_last = test;
  g_lastText = msg;
  if (g_wb && !msg.empty()) g_wb->Notify(msg, level);
}

wstring Done(const Target& t, int printed) {
  if (!t.outFile.empty()) return Format(L"已打印到文件 %s (%d 页)", t.outFile.c_str(), printed);
  return Format(L"已发送到打印机 “%s” (%d 页)", t.printer.c_str(), printed);
}

// ---------------------------------------------------------------- code and text (worker thread)
struct Pal {
  uint32_t fg = 0x3B3B3B, lineNo = 0x6E7681;
  uint32_t c[256]{};
  bool on[256]{}, bold[256]{}, italic[256]{};
};

uint32_t Rgb(sptr_t cr) { return (uint32_t)(GetRValue(cr) << 16 | GetGValue(cr) << 8 | GetBValue(cr)); }

// The editor's colours of the light theme for lang (whatever theme the app shows).
std::shared_ptr<Pal> LightPal(const Lang* lang, bool plain) {
  auto p = std::make_shared<Pal>();
  Theme saved = g_theme;
  LoadTheme(false);
  p->fg = g_theme.edFg;
  p->lineNo = g_theme.edLineNo;
  static Sci sci;
  if (lang && !plain && (sci.hwnd || sci.Create(g_mainHwnd, WS_CHILD))) {  // never shown
    ApplyLang(sci, lang, false, 0);
    sptr_t base = sci(SCI_STYLEGETFORE, STYLE_DEFAULT);
    p->fg = Rgb(base);
    for (int st = 0; st < 256; st++) {
      if (st >= STYLE_DEFAULT && st <= STYLE_LASTPREDEFINED) continue;
      sptr_t fore = sci(SCI_STYLEGETFORE, st);
      bool bold = sci(SCI_STYLEGETBOLD, st) != 0, italic = sci(SCI_STYLEGETITALIC, st) != 0;
      if (fore == base && !bold && !italic) continue;
      p->c[st] = Rgb(fore);
      p->on[st] = true;
      p->bold[st] = bold;
      p->italic[st] = italic;
    }
  }
  g_theme = saved;
  return p;
}

struct TextJob : Job {
  std::shared_ptr<const string> text;  // UTF-8 (a Text document); printed: [a, b)
  size_t a = 0, b = 0;
  bool rect = false;                   // a rectangular selection (its pieces joined): not coloured
  std::shared_ptr<HugeDoc> huge;       // or a huge file's lines
  uint64_t hugeLines = 1;              // (its line count when the job started: LineCount reads UI-thread state)
  uint64_t firstNo = 1;                // the number of the first printed line
  Scintilla::ILexer5* lex = nullptr;   // (Run releases it)
  std::shared_ptr<Pal> pal;
  int tabWidth = 4;
  std::atomic<bool> workerDone{false};  // the worker has returned (a cancelled job: its file deleted)
  ~TextJob() override {
    if (lex) {  // (never run: released through Run with nothing to do)
      std::vector<uint8_t> st;
      std::atomic<bool> stop{true};
      lexstyle::Run(lex, string(), st, &stop);
    }
  }
};

// Where a page starts: the line (its index and, for a text, its byte offset), the piece of it and the rows of that
// piece printed on the page before.
struct PageStart {
  uint64_t line = 0, off = 0;
  uint32_t piece = 0, skip = 0;
};

// One line (UTF-8, without its end) as UTF-16, a style per unit; control characters as their symbols (tabs stay).
void Decode(std::string_view s, const uint8_t* st, wstring& w, std::vector<uint8_t>& ws, bool& ascii) {
  w.clear();
  ws.clear();
  ascii = true;
  size_t i = 0, n = s.size();
  while (i < n) {
    unsigned char c = (unsigned char)s[i];
    uint32_t cp = c;
    size_t len = 1;
    if (c >= 0x80) {
      ascii = false;
      int need = c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : 0;
      uint32_t v = need == 1 ? c & 0x1F : need == 2 ? c & 0x0F : c & 0x07;
      bool ok = need > 0 && i + need < n;
      for (int k = 1; ok && k <= need; k++) {
        unsigned char cc = (unsigned char)s[i + k];
        if ((cc & 0xC0) != 0x80) ok = false;
        else v = v << 6 | (cc & 0x3F);
      }
      if (ok && ((need == 2 && v < 0x800) || (need == 3 && (v < 0x10000 || v > 0x10FFFF)) || (v >= 0xD800 && v < 0xE000)))
        ok = false;
      cp = ok ? v : 0xFFFD;  // (a bad byte: one replacement character)
      if (ok) len = (size_t)need + 1;
    }
    uint8_t sty = st ? st[i] : 0;
    if (cp < 0x20 && cp != '\t') cp = 0x2400 + cp, ascii = false;
    else if (cp == 0x7F) cp = 0x2421, ascii = false;
    else if (cp == 0x85 || cp == 0x2028 || cp == 0x2029) cp = 0xFFFD;  // (would start a line in the layout)
    if (cp >= 0x10000) {
      cp -= 0x10000;
      w.push_back((wchar_t)(0xD800 + (cp >> 10)));
      w.push_back((wchar_t)(0xDC00 + (cp & 0x3FF)));
      ws.push_back(sty);
      ws.push_back(sty);
    } else {
      w.push_back((wchar_t)cp);
      ws.push_back(sty);
    }
    i += len;
  }
}

// The pieces a line is laid out in: [start, end) of w (an empty line: one empty piece).
void Pieces(const wstring& w, std::vector<std::pair<size_t, size_t>>& out) {
  out.clear();
  size_t i = 0, n = w.size();
  do {
    size_t e = std::min(n, i + kPiece);
    if (e < n) {  // after a space near the end when there is one (a word is not cut by the piece's own wrap)
      for (size_t k = e; k > i + kPiece / 2 && k > e - 512; k--)
        if (w[k - 1] == L' ' || w[k - 1] == L'\t') {
          e = k;
          break;
        }
    }
    if (e < n && e > i + 1 && IS_HIGH_SURROGATE(w[e - 1])) e--;
    out.push_back({i, e});
    i = e;
  } while (i < n);
}

class CodeWriter {
 public:
  explicit CodeWriter(TextJob& j) : j_(j) {}

  void Run() {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    RunJob();
    spool_.reset();
    fac_.Reset();
    if (SUCCEEDED(co)) CoUninitialize();
  }

 private:
  TextJob& j_;
  ComPtr<ID2D1Factory1> fac_;
  std::unique_ptr<Spool> spool_;
  ComPtr<IDWriteTextFormat> fmt_, numFmt_;
  float charW_ = 8, lineH_ = 17, textX_ = 0, textW_ = 100, numW_ = 0, bodyTop_ = 0, bodyH_ = 0;
  int rows_ = 1;  // per page
  std::vector<uint8_t> styles_;  // of *text (lexed)
  uint64_t lastPost_ = 0;
  bool changed_ = false;  // a huge file was saved while it was being read
  wstring lastText_;

 public:
  std::shared_ptr<Job> keep;  // (the job outlives the worker's use of it)

 private:
  void Post(const wstring& text, bool force = false) {
    uint64_t now = NowMs();
    if (!force && (text == lastText_ || now - lastPost_ < 120)) return;
    lastText_ = text;
    lastPost_ = now;
    std::shared_ptr<Job> j = keep;
    RunOnUI([j, text] { Show(j, text); });
  }
  void End(int level, const wstring& msg, const wstring& test) {
    std::shared_ptr<Job> j = keep;
    RunOnUI([j, level, msg, test] {
      if (j->cancel) Finish(j, 0, L"", L"cancelled");
      else Finish(j, level, msg, test);
    });
  }

  // Each line of the printed text from `from` on: fn(line index, its byte offset, UTF-8, styles or null) until it
  // returns false (or the job is cancelled).
  void Lines(const PageStart& from, const std::function<bool(uint64_t, uint64_t, std::string_view, const uint8_t*)>& fn) {
    if (j_.huge) {
      string u8;
      j_.huge->ForEachLine(from.line, [&](uint64_t line, std::string_view bytes) {
        if (j_.cancel) return false;
        // saved meanwhile (the file is replaced and indexed again): the rest would be of another text
        if (j_.huge->Saving() || !j_.huge->Indexed()) return !(changed_ = true);
        if (line >= j_.hugeLines) return false;
        if (bytes.empty() && line > 0 && line + 1 >= j_.hugeLines) return false;  // (no empty last line)
        u8 = ToUtf8(bytes.data(), bytes.size(), j_.huge->fmt);
        return fn(line, 0, u8, nullptr);
      });
      return;
    }
    const string& t = *j_.text;
    size_t off = (size_t)from.off;
    uint64_t line = from.line;
    while (off < j_.b) {
      if (j_.cancel) return;
      const char* p = t.data() + off;
      const char* nl = (const char*)memchr(p, '\n', j_.b - off);
      size_t end = nl ? (size_t)(nl - t.data()) : j_.b;
      size_t e = end;
      if (e > off && t[e - 1] == '\r') e--;
      bool more = fn(line, off, std::string_view(p, e - off), styles_.empty() ? nullptr : styles_.data() + off);
      if (!more || !nl) return;
      off = end + 1;
      line++;
      if (off >= j_.b) return;  // (the text ends with a line end: no empty last line)
    }
  }

  bool Fonts() {
    IDWriteFactory5* dw = gfx::DW();
    float size = 10.f * kPt;
    if (FAILED(dw->CreateTextFormat(j_.mono.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                    DWRITE_FONT_STRETCH_NORMAL, size, L"zh-cn", &fmt_)))
      return false;
    ComPtr<IDWriteTextLayout> l;
    wstring probe(64, L'0');
    if (FAILED(dw->CreateTextLayout(probe.c_str(), 64, fmt_.Get(), 1e6f, 1e6f, &l))) return false;
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    charW_ = std::max(1.f, m.widthIncludingTrailingWhitespace / 64);
    DWRITE_LINE_METRICS lm{};
    UINT32 n = 0;
    l->GetLineMetrics(&lm, 1, &n);
    float h0 = lm.height > 0 ? lm.height : size * 1.3f, b0 = lm.baseline > 0 ? lm.baseline : size;
    lineH_ = std::round(size * 1.3f * 4) / 4;
    float base = b0 + (lineH_ - h0) / 2;
    fmt_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineH_, base);
    fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    fmt_->SetIncrementalTabStop(charW_ * std::clamp(j_.tabWidth, 1, 16));
    if (j_.o.lineNumbers) {
      if (FAILED(dw->CreateTextFormat(j_.mono.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, size, L"zh-cn", &numFmt_)))
        return false;
      numFmt_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineH_, base);
      numFmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
      numFmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    return true;
  }

  // Bold / italic of the styles st (one per unit) on l from unit `at` on: as drawn (a bold fallback face, e.g. Thai
  // or Arabic, is wider than the regular one, so the rows are counted with them too).
  void Faces(IDWriteTextLayout* l, const uint8_t* st, size_t n, UINT32 at = 0) {
    if (styles_.empty() || !st) return;
    const Pal& pal = *j_.pal;
    size_t i = 0;
    while (i < n) {
      size_t e = i + 1;
      while (e < n && st[e] == st[i]) e++;
      uint8_t s = st[i];
      if (pal.on[s]) {
        DWRITE_TEXT_RANGE r{at + (UINT32)i, (UINT32)(e - i)};
        if (pal.bold[s]) l->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, r);
        if (pal.italic[s]) l->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, r);
      }
      i = e;
    }
  }

  // The rows a piece takes (st: its styles).
  int Rows(const wchar_t* p, const uint8_t* st, size_t n, bool ascii) {
    if (!n) return 1;
    if (ascii) {
      size_t col = 0, tw = (size_t)std::clamp(j_.tabWidth, 1, 16);
      for (size_t i = 0; i < n; i++) col = p[i] == L'\t' ? (col / tw + 1) * tw : col + 1;
      if (col * charW_ <= textW_ - 0.5f) return 1;
    } else {
      // CJK text: ideographs, kana, hangul and full-width forms are 1 em wide in every CJK font, so a short
      // line is known to fit without shaping it (a layout per line is what makes a huge CJK file slow)
      float x = 0, em = 10.f * kPt * 1.1f, tab = charW_ * std::clamp(j_.tabWidth, 1, 16);
      bool sure = true;
      for (size_t i = 0; i < n && sure; i++) {
        wchar_t c = p[i];
        if (c == L'\t') x = (std::floor(x / tab + 0.001f) + 1) * tab;
        else if (c >= 0x20 && c < 0x7F) x += charW_;
        else if ((c >= 0x3000 && c <= 0x30FF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) ||
                 (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xFF01 && c <= 0xFF60))
          x += em;
        else sure = false;
      }
      if (sure && x <= textW_ - 0.5f) return 1;
    }
    ComPtr<IDWriteTextLayout> l;
    if (FAILED(gfx::DW()->CreateTextLayout(p, (UINT32)n, fmt_.Get(), textW_, 1e7f, &l))) return 1;
    Faces(l.Get(), st, n);
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    return std::max(1, (int)m.lineCount);
  }

  void RunJob() {
    TextJob& j = j_;
    // colours: the editor's lexer over the text (cancellable)
    if (j.lex && j.text) {
      Post(L"正在准备打印… 0%", true);
      std::vector<uint8_t> st;
      bool ok = lexstyle::Run(std::exchange(j.lex, nullptr), *j.text, st, &j.cancel);
      if (j.cancel) return End(0, L"", L"cancelled");
      if (ok && st.size() == j.text->size()) styles_ = std::move(st);
    }
    // the page: body box, gutter, text column
    float top = j.t.top, bottom = j.t.bottom;
    bodyTop_ = j.frame.on ? top + kHeadH : top;
    float bodyBottom = j.frame.on ? bottom - kFootH : bottom;
    if (!Fonts()) return End(2, L"打印失败: 无法创建字体", L"error fonts");
    bodyH_ = bodyBottom - bodyTop_;
    rows_ = std::max(1, (int)std::floor((bodyH_ + 0.01f) / lineH_));
    uint64_t lastNo = j.firstNo;
    if (j.huge) lastNo = j.firstNo + std::max<uint64_t>(1, j.hugeLines) - 1;
    else lastNo = j.firstNo + (uint64_t)std::count(j.text->begin() + j.a, j.text->begin() + j.b, '\n');
    int digits = std::max(3, (int)std::to_string(lastNo).size());
    numW_ = j.o.lineNumbers ? digits * charW_ : 0;
    textX_ = j.t.left + (j.o.lineNumbers ? numW_ + charW_ * 2 : 0);
    textW_ = std::max(charW_ * 8, j.t.right - textX_);
    // pass 1: where each page starts
    std::vector<PageStart> pages;
    int onPage = rows_;
    uint64_t total = j.huge ? std::max<uint64_t>(1, j.hugeLines) : std::max<size_t>(1, j.b - j.a);
    double base = styles_.empty() ? 0 : 20, span = 100 - base;
    wstring w;
    std::vector<uint8_t> ws;
    std::vector<std::pair<size_t, size_t>> pcs;
    Lines(PageStart{0, j.a}, [&](uint64_t line, uint64_t off, std::string_view u8, const uint8_t* st) {
      bool ascii;
      Decode(u8, st, w, ws, ascii);
      Pieces(w, pcs);
      for (uint32_t k = 0; k < pcs.size(); k++) {
        int r = Rows(w.data() + pcs[k].first, ws.data() + pcs[k].first, pcs[k].second - pcs[k].first, ascii), skip = 0;
        while (r > 0) {
          if (onPage >= rows_) {
            pages.push_back({line, off, k, (uint32_t)skip});
            onPage = 0;
          }
          int take = std::min(r, rows_ - onPage);
          onPage += take, r -= take, skip += take;
        }
      }
      double done = j.huge ? (double)line / total : (double)(off - j.a) / total;
      Post(Format(L"正在准备打印… %d%%", (int)(base + span * 0.3 * done)));
      return true;
    });
    if (j.cancel) return End(0, L"", L"cancelled");
    if (changed_) return Changed();
    if (pages.empty()) return End(1, L"没有可打印的内容", L"error empty");
    int count = (int)pages.size();
    wstring err;
    std::vector<int> order = Order(j.t, count, err);
    if (order.empty()) return End(1, err, L"error range");
    // the job
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr, (void**)fac_.GetAddressOf())))
      return End(2, L"打印失败: Direct2D 不可用", L"error d2d");
    spool_ = std::make_unique<Spool>();
    HRESULT hr = spool_->Open(fac_.Get(), j.t, L"Glance - " + j.frame.name, err);
    if (FAILED(hr)) return Fail(err + HrText(hr), hr);
    // pass 2: the pages
    std::unordered_map<uint32_t, ComPtr<ID2D1SolidColorBrush>> brushes;
    for (size_t i = 0; i < order.size(); i++) {
      if (j.cancel) return Cancelled();
      int p = order[i];
      Post(Format(L"正在打印… 第 %d / %d 页", (int)i + 1, (int)order.size()));
      const PageStart* next = p + 1 < count ? &pages[p + 1] : nullptr;
      hr = spool_->Page(j.t.pageW, j.t.pageH, [&](ID2D1DeviceContext* dc) {
        if (spool_->dc.Get() != dc) return false;
        DrawPage(dc, pages[p], next, brushes);
        DrawFrame(dc, j.t, j.frame, j.ui, p + 1, count);
        return true;
      });
      if (j.cancel) return Cancelled();
      if (changed_) return Changed();
      if (FAILED(hr)) return Fail(L"打印失败" + HrText(hr), hr);
    }
    Post(j.t.outFile.empty() ? L"正在发送到打印机…" : L"正在写入文件…", true);
    hr = spool_->Close();
    if (FAILED(hr)) return Fail(L"打印失败" + HrText(hr), hr);
    // the print system finishes the job (a file: written when it says so)
    while (spool_->State() == 0) {
      if (j.cancel) return Cancelled();
      if (spool_->sink) WaitForSingleObject(spool_->sink->done, 150);
    }
    if (spool_->State() < 0) {
      HRESULT st = spool_->sink ? (HRESULT)spool_->sink->status : E_FAIL;
      return Fail(L"打印失败: 打印系统未能完成任务" + HrText(st), st);
    }
    spool_.reset();
    End(0, Done(j.t, (int)order.size()), Format(L"ok pages=%d total=%d", (int)order.size(), count));
  }

 public:
  void NoMemory() {
    if (spool_) spool_->Cancel();
    DropFile();
    End(2, L"打印失败: 内存不足", L"error memory");
  }

 private:
  void Cancelled() {
    if (spool_) spool_->Cancel();
    DropFile();
    End(0, L"", L"cancelled");
  }
  void Changed() {
    if (spool_) spool_->Cancel();
    DropFile();
    End(1, L"文件在打印期间被保存，已停止打印，请重新打印", L"error changed");
  }
  void Fail(const wstring& msg, HRESULT hr) {
    if (spool_) spool_->Cancel();
    DropFile();
    End(2, msg, Format(L"error 0x%08X", (unsigned)hr));
  }
  void DropFile() {
    if (!spool_) return;
    wstring path = spool_->filePath;
    spool_.reset();
    if (!path.empty()) DeleteFileW(path.c_str());
  }

  // A page: the lines from `from` up to the next page's start, the rows of its first piece before `from.skip` above
  // the body (clipped away), the line numbers in the gutter.
  void DrawPage(ID2D1DeviceContext* dc, const PageStart& from, const PageStart* next,
                std::unordered_map<uint32_t, ComPtr<ID2D1SolidColorBrush>>& brushes) {
    const Pal& pal = *j_.pal;
    wstring text;
    std::vector<uint8_t> sty;
    struct Para {
      uint64_t line;
      uint32_t piece;
    };
    std::vector<Para> paras;
    wstring w;
    std::vector<uint8_t> ws;
    std::vector<std::pair<size_t, size_t>> pcs;
    bool colours = !styles_.empty();
    Lines(from, [&](uint64_t line, uint64_t, std::string_view u8, const uint8_t* st) {
      bool ascii;
      Decode(u8, st, w, ws, ascii);
      Pieces(w, pcs);
      for (uint32_t k = line == from.line ? from.piece : 0; k < pcs.size(); k++) {
        if (next && line == next->line && k == next->piece && next->skip == 0) return false;
        if (!paras.empty()) text.push_back(L'\n'), sty.push_back(0);
        text.append(w, pcs[k].first, pcs[k].second - pcs[k].first);
        sty.insert(sty.end(), ws.begin() + pcs[k].first, ws.begin() + pcs[k].second);
        paras.push_back({line, k});
        if (next && line == next->line && k == next->piece) return false;
      }
      return !next || line < next->line;
    });
    if (paras.empty()) return;
    auto brush = [&](uint32_t rgb) {
      auto& b = brushes[rgb];
      if (!b) dc->CreateSolidColorBrush(Hex(rgb), &b);
      return b.Get();
    };
    ComPtr<IDWriteTextLayout> l;
    if (FAILED(gfx::DW()->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt_.Get(), textW_, 1e7f, &l))) return;
    if (colours) {
      size_t i = 0, n = sty.size();
      while (i < n) {
        size_t e = i + 1;
        while (e < n && sty[e] == sty[i]) e++;
        uint8_t s = sty[i];
        if (pal.on[s]) {
          DWRITE_TEXT_RANGE r{(UINT32)i, (UINT32)(e - i)};
          l->SetDrawingEffect(brush(pal.c[s]), r);
          if (pal.bold[s]) l->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, r);
          if (pal.italic[s]) l->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, r);
        }
        i = e;
      }
    }
    float y0 = bodyTop_ - from.skip * lineH_;
    dc->PushAxisAlignedClip({j_.t.left - 2, bodyTop_, j_.t.right + 2, bodyTop_ + rows_ * lineH_ + 0.5f},
                            D2D1_ANTIALIAS_MODE_ALIASED);
    dc->DrawTextLayout({textX_, y0}, l.Get(), brush(pal.fg), D2D1_DRAW_TEXT_OPTIONS_NONE);
    if (numFmt_) {
      // the row each piece starts at: from the layout's lines (a paragraph ends with a line end)
      UINT32 n = 0;
      l->GetLineMetrics(nullptr, 0, &n);
      std::vector<DWRITE_LINE_METRICS> lm(n);
      if (n && SUCCEEDED(l->GetLineMetrics(lm.data(), n, &n))) {
        wstring nums;
        size_t para = 0;
        bool start = true;
        for (UINT32 r = 0; r < n && r < from.skip + (UINT32)rows_; r++) {
          if (r >= from.skip) {
            if (r > from.skip) nums.push_back(L'\n');
            if (start && para < paras.size() && paras[para].piece == 0)
              nums += std::to_wstring(j_.firstNo + paras[para].line);
          }
          start = lm[r].newlineLength > 0;
          if (start) para++;
        }
        ComPtr<IDWriteTextLayout> nl;
        if (!nums.empty() &&
            SUCCEEDED(gfx::DW()->CreateTextLayout(nums.c_str(), (UINT32)nums.size(), numFmt_.Get(), numW_, 1e7f, &nl)))
          dc->DrawTextLayout({j_.t.left, bodyTop_}, nl.Get(), brush(pal.lineNo), D2D1_DRAW_TEXT_OPTIONS_NONE);
      }
    }
    dc->PopAxisAlignedClip();
  }
};

void StartText(std::shared_ptr<TextJob> j) {
  Running() = j;
  Show(j, L"正在准备打印…");
  StartJob([j] {
    ScopeExit over([&] { j->workerDone = true; });
    CodeWriter w(*j);
    w.keep = j;
    if (job::Try([&] { w.Run(); })) return;
    job::Critical c;
    w.NoMemory();
  }, [j] {
    j->workerDone = true;
    Finish(j, 2, L"打印失败: 内存不足", L"error memory");
  });
}

// ---------------------------------------------------------------- Markdown (UI thread, in slices)
// The light theme while the print view lays out and draws (nothing in between runs: no messages are handled).
struct LightTheme {
  Theme saved = g_theme;
  bool on = g_theme.dark;
  LightTheme() {
    if (on) LoadTheme(false);
  }
  ~LightTheme() {
    if (on) g_theme = saved;
  }
};

struct MdJob : Job {
  std::unique_ptr<MarkdownView> view;
  DocPtr pv, temp;  // the view's preview document; a selection's text
  UINT_PTR timer = 0;
  int phase = 0;  // 0 layout, 1 pages, 2 the print system finishing
  uint64_t started = 0, closedAt = 0;
  bool inStep = false;  // (the print system may pump messages: no tick runs inside another)
  float bodyTop = 0, bodyH = 0;
  std::vector<std::pair<double, double>> pages;
  std::vector<int> order;
  size_t next = 0;
  int retries = 0;
  std::unique_ptr<Spool> spool;
  ~MdJob() override { Teardown(); }
  void Teardown() {
    if (timer) KillTimer(nullptr, std::exchange(timer, 0));
    if (view && spool && spool->dc) view->PrintEnd(spool->dc.Get());
    spool.reset();
    view.reset();
    if (temp) {
      temp->path.clear();  // (it only lent the file's folder to the images)
      ReleaseDoc(temp.get());
      temp.reset();
    }
    pv.reset();
  }
};

void CALLBACK MdTick(HWND, UINT, UINT_PTR id, DWORD);

void MdEnd(const std::shared_ptr<MdJob>& j, int level, const wstring& msg, const wstring& test, bool dropFile) {
  wstring path = j->spool ? j->spool->filePath : L"";
  if (dropFile && j->spool) j->spool->Cancel();
  j->Teardown();
  if (dropFile && !path.empty()) DeleteFileW(path.c_str());
  Finish(j, level, msg, test);
}

void MdStep(const std::shared_ptr<MdJob>& j) {
  uint64_t deadline = NowMs() + 30;
  if (j->cancel) return MdEnd(j, 0, L"", L"cancelled", true);
  if (j->phase == 0) {
    int st;
    {
      LightTheme light;
      st = j->view->PrintStep(deadline);
    }
    uint64_t now = NowMs();
    if (st == 0 || (st == 1 && now - j->started < 30000)) {
      Show(j, st == 1 && now - j->started > 800 ? L"正在打印… 等待图片和图表" : L"正在打印… 排版");
      return;
    }
    j->pages = j->view->PrintPages(j->bodyH);
    if (j->pages.empty()) return MdEnd(j, 1, L"没有可打印的内容", L"error empty", false);
    wstring err;
    j->order = Order(j->t, (int)j->pages.size(), err);
    if (j->order.empty()) return MdEnd(j, 1, err, L"error range", false);
    j->spool = std::make_unique<Spool>();
    HRESULT hr = j->spool->Open(gfx::D2D(), j->t, L"Glance - " + j->frame.name, err);
    if (FAILED(hr)) return MdEnd(j, 2, err + HrText(hr), Format(L"error 0x%08X", (unsigned)hr), true);
    j->phase = 1;
    j->retries = 0;
  }
  if (j->phase == 1) {
    while (j->next < j->order.size()) {
      int p = j->order[j->next];
      auto [top, bottom] = j->pages[p];
      bool dropped = false;
      bool last = j->retries >= 60;  // (an image that does not come: drawn without it)
      HRESULT hr = j->spool->Page(j->t.pageW, j->t.pageH, [&](ID2D1DeviceContext* dc) {
        dc->PushAxisAlignedClip({0, j->bodyTop, j->t.pageW, j->bodyTop + (float)(bottom - top)}, D2D1_ANTIALIAS_MODE_ALIASED);
        dc->SetTransform(D2D1::Matrix3x2F::Translation(j->t.left, j->bodyTop));
        bool ok;
        {
          LightTheme light;
          Canvas c(dc);
          ok = j->view->PrintPaint(c, top, bottom);
        }
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->PopAxisAlignedClip();
        if (!ok && !last) return false;
        DrawFrame(dc, j->t, j->frame, j->ui, p + 1, (int)j->pages.size());
        return true;
      }, &dropped);
      if (FAILED(hr)) return MdEnd(j, 2, L"打印失败" + HrText(hr), Format(L"error 0x%08X", (unsigned)hr), true);
      if (dropped) {  // an image is being decoded for this device: the page again on a later tick
        j->retries++;
        return;
      }
      j->retries = 0;
      j->next++;
      Show(j, Format(L"正在打印… 第 %d / %d 页", (int)j->next, (int)j->order.size()));
      if (NowMs() >= deadline) return;
    }
    HRESULT hr = j->spool->Close();
    if (FAILED(hr)) return MdEnd(j, 2, L"打印失败" + HrText(hr), Format(L"error 0x%08X", (unsigned)hr), true);
    j->phase = 2;
    j->closedAt = NowMs();
    Show(j, j->t.outFile.empty() ? L"正在发送到打印机…" : L"正在写入文件…");
  }
  if (j->phase == 2) {
    int st = j->spool->State();
    if (st == 0) return;
    if (st < 0) {
      HRESULT s = j->spool->sink ? (HRESULT)j->spool->sink->status : E_FAIL;
      return MdEnd(j, 2, L"打印失败: 打印系统未能完成任务" + HrText(s), Format(L"error 0x%08X", (unsigned)s), true);
    }
    int n = (int)j->order.size(), total = (int)j->pages.size();
    MdEnd(j, 0, Done(j->t, n), Format(L"ok pages=%d total=%d", n, total), false);
  }
}

void CALLBACK MdTick(HWND, UINT, UINT_PTR id, DWORD) {
  auto j = std::dynamic_pointer_cast<MdJob>(Running());
  if (!j || j->timer != id) {
    KillTimer(nullptr, id);
    return;
  }
  if (j->inStep) return;
  j->inStep = true;
  const bool done = job::Try([&] { MdStep(j); });
  j->inStep = false;
  if (!done && Running() == j) MdEnd(j, 2, L"打印失败: 内存不足", L"error memory", true);
}

void StartMd(std::shared_ptr<MdJob> j) {
  Running() = j;
  j->started = NowMs();
  j->bodyTop = j->frame.on ? j->t.top + kHeadH : j->t.top;
  j->bodyH = (j->frame.on ? j->t.bottom - kFootH : j->t.bottom) - j->bodyTop;
  j->view = std::make_unique<MarkdownView>();
  j->view->Create(g_mainHwnd, WS_CHILD);  // never shown
  j->view->PrintSetup(j->t.right - j->t.left, 0.95f);
  j->view->SetDoc(j->pv);
  Show(j, L"正在打印… 排版");
  j->timer = SetTimer(nullptr, 0, 15, job::UiTimer<MdTick>);
}

void CancelJob() {
  std::shared_ptr<Job> j = Running();
  if (!j || j->cancel) return;
  j->cancel = true;
  if (g_wb && j->wait) g_wb->EndWait(std::exchange(j->wait, 0));
  if (g_wb) g_wb->Notify(L"已取消打印", 0);
  if (auto m = std::dynamic_pointer_cast<MdJob>(j); m && !m->inStep) MdEnd(m, 0, L"", L"cancelled", true);
  // (else on its next tick; a text job: its worker stops at the next line or page, withdraws the job and reports)
}

// ---------------------------------------------------------------- what the active view prints
struct Source {
  enum Kind { None, Text, Huge, Md } kind = None;
  DocPtr doc;      // Text / Huge: the document; Md: the source document
  DocPtr preview;  // Md: the preview
  EditorGroup* g = nullptr;
  bool shown = false;   // Text: the document is the one in g->sci (its selection counts)
  bool hasSel = false;  // a selection to offer
  wstring why;          // None: why not
};

Source Active() {
  Source s;
  EditorGroup* g = g_wb ? g_wb->ActiveGroup() : nullptr;
  Doc* d = g ? g->Current() : nullptr;
  if (!d) return s.why = L"没有打开的文档", s;
  s.g = g;
  DocPtr dp = g->CurrentPtr();
  switch (d->kind) {
    case DocKind::Image:
    case DocKind::ImageCmp: return s.why = L"图片不能打印", s;
    case DocKind::Hex: return s.why = L"十六进制视图不能打印", s;
    case DocKind::Pdf: return s.why = L"PDF 请用默认程序打开后打印（在页面上单击右键）", s;
    case DocKind::Diff:
      if (g->DiffActive()) return s.why = L"并排对比不能打印（切换到内联对比后可打印）", s;
      [[fallthrough]];
    case DocKind::Text:
      if (!d->sdoc || d->loading) return s.why = L"文档仍在读取", s;
      s.kind = Source::Text;
      s.doc = dp;
      s.shown = true;
      s.hasSel = g->sci.hwnd && g->sci(SCI_GETSELECTIONEMPTY) == 0;
      return s;
    case DocKind::Huge:
      if (!d->huge) return s.why = L"文档仍在读取", s;
      if (!d->huge->Indexed()) return s.why = L"文件仍在建立索引，请稍后再打印", s;
      if (d->huge->Saving()) return s.why = L"文件正在保存，请稍后再打印", s;
      // (a huge file is printed from the file itself: its unsaved edits would be missing)
      if (d->huge->Edited()) return s.why = L"文件有未保存的修改，请先保存再打印", s;
      s.kind = Source::Huge;
      s.doc = dp;
      return s;
    case DocKind::Preview: {
      DocPtr src = d->source.lock();
      if (d->svgPreview) return s.why = L"SVG 预览不能打印（可打印其源文本）", s;
      if (!src || !src->sdoc) return s.why = L"源文档已关闭", s;
      if (d->csvTable) {  // a CSV / JSONL table: its text
        s.kind = Source::Text;
        s.doc = src;
        return s;
      }
      s.kind = Source::Md;
      s.doc = src;
      s.preview = dp;
      s.hasSel = g->md && g->md->Current() == d && g->md->PrintHasSelection();
      return s;
    }
  }
  return s.why = L"此视图不能打印", s;
}

FrameInfo FrameOf(const Doc* d, bool selection) {
  FrameInfo f;
  f.name = d->path.empty() ? d->title : PathName(d->path);
  f.where = d->path.empty() ? L"" : PathParent(d->path);
  if (selection) f.name += L"（选定内容）";
  SYSTEMTIME st;
  GetLocalTime(&st);
  f.date = Format(L"%04d-%02d-%02d %02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
  return f;
}

// Starts the job for the source; "" or why not.
wstring Start(const Source& s, const Target& t, const Opts& o) {
  if (Running()) return L"正在打印… (点击状态栏可取消)";
  bool sel = t.selection && s.hasSel;
  if (s.kind == Source::Text || s.kind == Source::Huge) {
    auto j = std::make_shared<TextJob>();
    Doc* d = s.doc.get();
    j->t = t;
    j->o = o;
    j->frame = FrameOf(d, sel);
    j->frame.on = o.frame;
    j->ui = gfx::UiFont();
    j->mono = gfx::MonoFont();
    j->tabWidth = d->tabWidth;
    const Lang* lang = d->lang;
    if (d->kind == DocKind::Diff && !lang) lang = LangById(L"diff");
    if (s.kind == Source::Huge) {
      j->huge = d->huge;
      j->hugeLines = std::max<uint64_t>(1, d->huge->LineCount());
      j->pal = LightPal(nullptr, true);
    } else {
      auto text = std::make_shared<string>(DocText(d));
      j->a = 0, j->b = text->size();
      bool plain = d->plain || text->size() >= kLexLimit;
      if (sel && s.shown) {
        Sci& sci = s.g->sci;
        if (sci(SCI_SELECTIONISRECTANGLE) || sci(SCI_GETSELECTIONS) > 1) {  // pieces: their text, joined
          sptr_t n = sci(SCI_GETSELTEXT, 0, 0);
          string pieces((size_t)std::max<sptr_t>(0, n), '\0');
          if (n > 0) sci(SCI_GETSELTEXT, 0, (sptr_t)pieces.data());
          if (!pieces.empty() && pieces.back() == 0) pieces.pop_back();
          j->firstNo = (uint64_t)sci(SCI_LINEFROMPOSITION, sci(SCI_GETSELECTIONSTART)) + 1;
          *text = std::move(pieces);
          j->a = 0, j->b = text->size();
          j->rect = true;
          j->o.lineNumbers = false;  // (the pieces are not consecutive lines)
          plain = true;
        } else {
          size_t a = (size_t)sci(SCI_GETSELECTIONSTART), b = (size_t)sci(SCI_GETSELECTIONEND);
          j->a = std::min(a, text->size()), j->b = std::clamp(b, j->a, text->size());
          j->firstNo = (uint64_t)sci(SCI_LINEFROMPOSITION, (uptr_t)j->a) + 1;
        }
      }
      if (j->b <= j->a) return L"没有可打印的内容";
      j->text = text;
      j->pal = LightPal(lang, plain);
      if (!plain && lang) j->lex = lexstyle::MakeLexer(lang);
    }
    StartText(j);
    return L"";
  }
  if (s.kind == Source::Md) {
    auto j = std::make_shared<MdJob>();
    Doc* src = s.doc.get();
    j->t = t;
    j->o = o;
    j->frame = FrameOf(src, sel);
    j->frame.on = o.frame;
    j->ui = gfx::UiFont();
    j->mono = gfx::MonoFont();
    DocPtr from = s.doc;
    if (sel) {
      string md = s.g->md->PrintSelectionMarkdown();
      if (md.empty()) return L"没有可打印的内容";
      j->temp = MakeTextDoc(src->title, md, src->lang, true);
      if (!j->temp) return L"打印失败: 无法读取选定内容";
      j->temp->path = src->path;  // (relative image paths; a .mmd stays a diagram)
      from = j->temp;
    }
    j->pv = std::make_shared<Doc>();
    j->pv->kind = DocKind::Preview;
    j->pv->source = from;
    j->pv->title = L"预览 " + src->title;
    j->pv->readOnly = true;
    j->pv->lang = src->lang;
    StartMd(j);
    return L"";
  }
  return s.why.empty() ? L"此视图不能打印" : s.why;
}

// ---------------------------------------------------------------- the dialog
HGLOBAL g_devMode = nullptr, g_devNames = nullptr;  // the printer and its settings chosen last (this session)
Opts g_pending;                                     // the 选项 page's boxes

constexpr int kIdLines = 1001, kIdFrame = 1002;

INT_PTR CALLBACK OptionsProc(HWND h, UINT msg, WPARAM wp, LPARAM) {
  switch (msg) {
    case WM_INITDIALOG:
      CheckDlgButton(h, kIdLines, g_pending.lineNumbers ? BST_CHECKED : BST_UNCHECKED);
      CheckDlgButton(h, kIdFrame, g_pending.frame ? BST_CHECKED : BST_UNCHECKED);
      return TRUE;
    case WM_COMMAND:
      if (HIWORD(wp) == BN_CLICKED) {
        if (LOWORD(wp) == kIdLines) g_pending.lineNumbers = IsDlgButtonChecked(h, kIdLines) == BST_CHECKED;
        if (LOWORD(wp) == kIdFrame) g_pending.frame = IsDlgButtonChecked(h, kIdFrame) == BST_CHECKED;
      }
      break;
  }
  return FALSE;
}

// The 选项 page: an in-memory dialog template (DLGTEMPLATE, then its items, each DWORD-aligned).
std::vector<WORD> OptionsTemplate() {
  std::vector<WORD> v;
  auto align = [&] {
    if (v.size() % 2) v.push_back(0);
  };
  auto dword = [&](DWORD d) { v.push_back(LOWORD(d)), v.push_back(HIWORD(d)); };
  auto str = [&](const wchar_t* s) {
    for (; *s; s++) v.push_back(*s);
    v.push_back(0);
  };
  dword(DS_SETFONT | DS_CONTROL | WS_CHILD | WS_CAPTION);
  dword(0);
  v.push_back(3);  // items
  v.push_back(0), v.push_back(0), v.push_back(250), v.push_back(100);
  v.push_back(0), v.push_back(0);  // no menu, the default class
  str(L"选项");
  v.push_back(9);
  str(L"Microsoft YaHei UI");
  auto item = [&](DWORD style, short x, short y, short cx, short cy, WORD id, WORD cls, const wchar_t* text) {
    align();
    dword(style | WS_CHILD | WS_VISIBLE);
    dword(0);
    v.push_back((WORD)x), v.push_back((WORD)y), v.push_back((WORD)cx), v.push_back((WORD)cy);
    v.push_back(id);
    v.push_back(0xFFFF), v.push_back(cls);
    str(text);
    v.push_back(0);  // no creation data
  };
  item(BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, 14, 14, 220, 12, kIdLines, 0x0080, L"打印行号（代码和文本）");
  item(BS_AUTOCHECKBOX | WS_TABSTOP, 14, 32, 220, 12, kIdFrame, 0x0080, L"打印页眉和页脚（文件名、日期、页码）");
  item(SS_LEFT, 14, 56, 220, 30, 0xFFFF, 0x0082,
       L"始终以浅色主题的配色打印。打印到 PDF 请选择 “Microsoft Print to PDF”。");
  return v;
}

// The print dialog; false: cancelled (err set when it failed).
bool Dialog(bool hasSel, Target& t, Opts& o, wstring& err) {
  g_pending = SavedOpts();
  std::vector<WORD> tpl = OptionsTemplate();
  PROPSHEETPAGEW psp{sizeof(psp)};
  psp.dwFlags = PSP_DLGINDIRECT | PSP_USETITLE;
  psp.hInstance = g_hInst;
  psp.pResource = (LPCDLGTEMPLATEW)tpl.data();
  psp.pfnDlgProc = OptionsProc;
  psp.pszTitle = L"选项";
  HPROPSHEETPAGE page = CreatePropertySheetPageW(&psp);
  PRINTPAGERANGE ranges[16]{};
  PRINTDLGEXW pd{sizeof(pd)};
  pd.hwndOwner = g_mainHwnd;
  pd.hDevMode = g_devMode;
  pd.hDevNames = g_devNames;
  pd.Flags = PD_ALLPAGES | PD_USEDEVMODECOPIESANDCOLLATE | PD_NOCURRENTPAGE | PD_RETURNDC | PD_HIDEPRINTTOFILE |
             (hasSel ? 0 : PD_NOSELECTION);
  pd.nMaxPageRanges = 16;
  pd.lpPageRanges = ranges;
  pd.nMinPage = 1;
  pd.nMaxPage = 99999;
  pd.nCopies = 1;
  pd.nStartPage = START_PAGE_GENERAL;
  if (page) pd.nPropertyPages = 1, pd.lphPropertyPages = &page;
  HRESULT hr = PrintDlgExW(&pd);
  g_devMode = pd.hDevMode;
  g_devNames = pd.hDevNames;
  if (FAILED(hr)) {
    if (page) DestroyPropertySheetPage(page);
    DWORD ce = CommDlgExtendedError();
    err = ce == PDERR_NODEFAULTPRN || ce == PDERR_NODEVICES ? L"没有安装打印机" : L"无法打开打印对话框" + HrText(hr);
    return false;
  }
  if (pd.dwResultAction != PD_RESULT_PRINT) {
    if (pd.hDC) DeleteDC(pd.hDC);
    return false;
  }
  o = g_pending;
  settings::SetBool(L"print", L"lineNumbers", o.lineNumbers);
  settings::SetBool(L"print", L"headerFooter", o.frame);
  if (g_devNames) {
    auto* dn = (DEVNAMES*)GlobalLock(g_devNames);
    if (dn) {
      const wchar_t* base = (const wchar_t*)dn;
      t.driver = base + dn->wDriverOffset;
      t.printer = base + dn->wDeviceOffset;
      t.port = base + dn->wOutputOffset;
      GlobalUnlock(g_devNames);
    }
  }
  if (g_devMode) {
    auto* dm = (DEVMODEW*)GlobalLock(g_devMode);
    if (dm) {
      t.devmode.assign((const BYTE*)dm, (const BYTE*)dm + dm->dmSize + dm->dmDriverExtra);
      GlobalUnlock(g_devMode);
    }
  }
  if (pd.Flags & PD_PAGENUMS)
    for (DWORD i = 0; i < pd.nPageRanges; i++) t.ranges.push_back({(int)ranges[i].nFromPage, (int)ranges[i].nToPage});
  t.selection = (pd.Flags & PD_SELECTION) != 0;
  t.copies = std::clamp((int)pd.nCopies, 1, 999);
  bool ok = pd.hDC && Geometry(pd.hDC, t, err);
  if (pd.hDC) DeleteDC(pd.hDC);
  if (!ok) {
    if (err.empty()) err = L"无法连接打印机 " + t.printer;
    return false;
  }
  if (t.printer.empty()) {
    err = L"没有选择打印机";
    return false;
  }
  return true;
}

// Print to file (Microsoft Print to PDF, the XPS writer, a FILE: port): the file name, asked here.
bool AskFile(const Target& t, const wstring& name, wstring& out) {
  bool pdf = t.driver.find(L"PDF") != wstring::npos || t.printer.find(L"PDF") != wstring::npos;
  bool xps = !pdf && (t.driver.find(L"XPS") != wstring::npos || t.printer.find(L"XPS") != wstring::npos);
  wstring stem = name;
  if (size_t dot = stem.rfind(L'.'); dot != wstring::npos && dot > 0) stem.resize(dot);
  for (auto& ch : stem)
    if (wcschr(L"\\/:*?\"<>|", ch)) ch = L'_';
  wchar_t buf[MAX_PATH * 2]{};
  wstring init = stem + (pdf ? L".pdf" : xps ? L".oxps" : L".prn");
  wcsncpy_s(buf, init.c_str(), _TRUNCATE);
  OPENFILENAMEW ofn{sizeof(ofn)};
  ofn.hwndOwner = g_mainHwnd;
  ofn.lpstrFilter = pdf ? L"PDF 文件 (*.pdf)\0*.pdf\0所有文件 (*.*)\0*.*\0"
                    : xps ? L"XPS 文档 (*.oxps;*.xps)\0*.oxps;*.xps\0所有文件 (*.*)\0*.*\0"
                          : L"打印机文件 (*.prn)\0*.prn\0所有文件 (*.*)\0*.*\0";
  ofn.lpstrFile = buf;
  ofn.nMaxFile = ARRAYSIZE(buf);
  ofn.lpstrDefExt = pdf ? L"pdf" : xps ? L"oxps" : L"prn";
  ofn.lpstrTitle = L"打印输出另存为";
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER | OFN_HIDEREADONLY;
  if (!GetSaveFileNameW(&ofn)) return false;
  out = buf;
  return true;
}

// remote argument words ("quoted" ones may hold spaces)
std::vector<wstring> Words(const wstring& s) {
  std::vector<wstring> v;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && iswspace(s[i])) i++;
    if (i >= s.size()) break;
    wstring w;
    bool q = false;
    while (i < s.size() && (q || !iswspace(s[i]))) {
      if (s[i] == L'"') q = !q;
      else w.push_back(s[i]);
      i++;
    }
    v.push_back(w);
  }
  return v;
}
}  // namespace

bool CanPrint() { return Active().kind != Source::None; }

bool Reading(const HugeDoc* h) {
  auto t = std::dynamic_pointer_cast<TextJob>(Running());
  return t && h && t->huge.get() == h && !t->workerDone;
}

// The window is closing: a job still running is withdrawn and its half-written file deleted (the process end would
// cut it off and leave an empty file). A text job's worker is waited for (it stops at its next line or page).
void Shutdown() {
  std::shared_ptr<Job> j = Running();
  if (!j) return;
  j->cancel = true;
  if (auto m = std::dynamic_pointer_cast<MdJob>(j)) {
    if (!m->inStep) MdEnd(m, 0, L"", L"cancelled", true);
  } else if (auto t = std::dynamic_pointer_cast<TextJob>(j)) {
    for (uint64_t end = NowMs() + 3000; !t->workerDone && NowMs() < end;) Sleep(10);
  }
}

void PrintActive() {
  static bool asking = false;  // (the dialogs are up: a second request from a message handled under them is dropped)
  if (!g_wb || asking) return;
  if (Running()) return g_wb->Notify(L"正在打印… (点击状态栏可取消)", 1);
  Source s = Active();
  if (s.kind == Source::None) return g_wb->Notify(s.why, 1);
  Target t;
  Opts o;
  wstring err;
  asking = true;
  bool chosen = Dialog(s.hasSel, t, o, err);
  asking = false;
  if (!chosen) {
    if (!err.empty()) g_wb->Notify(err, 2);
    return;
  }
  // the document may have gone while the dialog was up
  Source now = Active();
  if (now.kind == Source::None || now.doc != s.doc) return g_wb->Notify(L"文档已关闭，未打印", 1);
  if (IsFilePort(t.port, t.driver)) {
    const Doc* d = s.doc.get();
    asking = true;
    bool named = AskFile(t, d->path.empty() ? d->title : PathName(d->path), t.outFile);
    asking = false;
    if (!named) return;
    now = Active();  // (and again while the file was asked for)
    if (now.kind == Source::None || now.doc != s.doc) return g_wb->Notify(L"文档已关闭，未打印", 1);
  }
  wstring why = Start(now, t, o);
  if (!why.empty()) g_wb->Notify(why, 1);
}

wstring Remote(const wstring& arg) {
  std::vector<wstring> w = Words(arg);
  if (w.empty() || w[0] == L"state") {
    if (std::shared_ptr<Job> j = Running()) return L"busy " + j->shown;
    return L"idle " + g_last + L" | " + g_lastText;
  }
  if (w[0] == L"cancel") {
    bool was = Running() != nullptr;
    CancelJob();
    return was ? L"ok" : L"idle";
  }
  if (w[0] == L"can") {
    Source s = Active();
    return s.kind == Source::None ? L"no " + s.why : Format(L"yes kind=%d sel=%d", (int)s.kind, s.hasSel ? 1 : 0);
  }
  if (w[0] != L"to" || w.size() < 2) return L"error: print to <file> [sel] [nolines] [noframe] [pages=a-b] [copies=n] [printer=name] | state | cancel | can";
  if (Running()) return L"error: busy";
  Source s = Active();
  if (s.kind == Source::None) return L"error: " + s.why;
  wstring printer = L"Microsoft Print to PDF";
  Opts o = SavedOpts();
  bool sel = false;
  std::vector<std::pair<int, int>> ranges;
  int copies = 1;
  for (size_t i = 2; i < w.size(); i++) {
    const wstring& a = w[i];
    if (a == L"sel") sel = true;
    else if (a == L"nolines") o.lineNumbers = false;
    else if (a == L"lines") o.lineNumbers = true;
    else if (a == L"noframe") o.frame = false;
    else if (a.rfind(L"pages=", 0) == 0) {
      int x = 0, y = 0;
      if (swscanf_s(a.c_str() + 6, L"%d-%d", &x, &y) == 2) ranges.push_back({x, y});
      else if (x > 0) ranges.push_back({x, x});
    } else if (a.rfind(L"copies=", 0) == 0) copies = std::clamp(_wtoi(a.c_str() + 7), 1, 99);
    else if (a.rfind(L"printer=", 0) == 0) printer = a.substr(8);
    else return L"error: unknown option " + a;
  }
  if (sel && !s.hasSel) return L"error: no selection";
  Target t;
  wstring err;
  if (!TargetFor(printer, t, err)) return L"error: " + err;
  t.outFile = FullPath(w[1]);  // (always a file: never the printer itself)
  t.ranges = ranges;
  t.copies = copies;
  t.selection = sel;
  wstring why = Start(s, t, o);
  return why.empty() ? L"ok started" : L"error: " + why;
}
}  // namespace print
