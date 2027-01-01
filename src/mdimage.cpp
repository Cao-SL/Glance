#include "mdimage.h"

#include <d2d1_3.h>
#include <shlwapi.h>

#include "imageview.h"
#include "mdnet.h"
#include "svgtext.h"
#include "textio.h"

namespace mdimg {
namespace {

constexpr size_t kBudget = 256u << 20;  // decoded pixels kept (bytes)
constexpr int kMaxDim = 2560;           // decoded bitmaps are scaled down to this on their longer side
constexpr size_t kMaxEntries = 600;
constexpr uint64_t kSvgMaxBytes = 8u << 20;
constexpr int kNetWorkers = 4;          // network images are fetched side by side, apart from the local files

struct Entry {
  wstring path;
  St st = St::Loading;
  int w = 0, h = 0;
  bool svg = false, ratioOnly = false;
  // Error: the file was in use (opened by a program that shares it with nobody: being written, mostly), and how
  // often the same error came again while the file stayed the same; such an error is looked at again (Revalidate)
  bool inUse = false;
  int errAgain = 0;
  bool retry = false;  // Error of a network image that may load later: asked for again, less and less often
  wstring err;
  uint64_t stamp = 0;  // write time and size of the file the data came from
  std::shared_ptr<ImageView::Pixels> px;
  std::shared_ptr<string> svgText;
  bool busy = false;  // a job is queued or running
  uint64_t lastUse = 0, checkedAt = 0;  // lastUse: drawn (or delivered)
  uint64_t wantedAt = 0;               // asked for by a view (the entry cap never drops those wanted lately)
  // per render target
  ComPtr<ID2D1RenderTarget> rt;
  ComPtr<ID2D1Bitmap> bmp;
  ComPtr<ID2D1SvgDocument> svgDoc;
  D2D1_SIZE_F svgViewport{};  // the size it is drawn at (its viewport)
  bool svgFailed = false;
};

struct Job {
  wstring path;
  uint64_t known = 0;  // stamp the cache has
  bool decode = true;  // else only when the file changed
};

struct Result {
  wstring key, path;
  bool unchanged = false;
  St st = St::Missing;
  int w = 0, h = 0;
  bool svg = false, ratioOnly = false;
  bool inUse = false;  // Error: another program has the file open without sharing it (being written)
  bool retry = false;  // Error: the network failed
  wstring err;
  uint64_t stamp = 0;
  std::shared_ptr<ImageView::Pixels> px;
  std::shared_ptr<string> svgText;
};

std::unordered_map<wstring, Entry> g_cache;  // by lower-case path
std::map<int, std::function<void(const wstring&)>> g_listeners;
int g_nextListener = 1;
std::mutex g_mu;
std::deque<std::pair<wstring, Job>> g_queue;  // (key, job)
bool g_running = false;
std::deque<std::pair<wstring, Job>> g_netQueue;  // images fetched first (mdnet.h)
int g_netRunning = 0;

wstring Key(const wstring& path) { return Lower(path); }

// The file cannot be opened for reading because another program has it open without sharing it (writing it).
bool InUse(const wstring& path) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (h != INVALID_HANDLE_VALUE) return CloseHandle(h), false;
  DWORD e = GetLastError();
  return e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION;
}

Result Process(const wstring& key, const Job& j) {
  Result r;
  r.key = key;
  r.path = j.path;
  bool net = mdnet::IsCachePath(j.path);
  if (net && !(j.known && GetFileAttributesW(j.path.c_str()) != INVALID_FILE_ATTRIBUTES) &&  // (else: only decoded again)
      !mdnet::Fetch(j.path, r.err, r.retry)) {
    r.st = St::Error;
    return r;
  }
  WIN32_FILE_ATTRIBUTE_DATA fa{};
  if (!GetFileAttributesExW(j.path.c_str(), GetFileExInfoStandard, &fa) || (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
    r.st = St::Missing;
    r.unchanged = j.known == 0 && !j.decode;
    return r;
  }
  uint64_t size = (uint64_t)fa.nFileSizeHigh << 32 | fa.nFileSizeLow;
  r.stamp = ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32 | fa.ftLastWriteTime.dwLowDateTime) ^ (size * 0x9E3779B97F4A7C15ull);
  if (!r.stamp) r.stamp = 1;
  if (!j.decode && r.stamp == j.known) {
    r.unchanged = true;
    return r;
  }
  if (net ? mdnet::LooksLikeSvg(j.path) : PathExt(j.path) == L"svg") {
    auto text = std::make_shared<string>();
    float w = 0, h = 0;
    if (!ReadAll(j.path, *text, kSvgMaxBytes + 1) || text->size() > kSvgMaxBytes) {
      r.st = St::Error;
      r.err = text->size() > kSvgMaxBytes ? L"SVG 文件过大" : L"无法读取文件";
      r.inUse = text->size() <= kSvgMaxBytes && InUse(j.path);
      if (r.inUse) r.err = L"文件正被其他程序使用";
    } else if (!SvgNaturalSize(*text, w, h, &r.ratioOnly)) {
      r.st = St::Error;
      r.err = L"不是有效的 SVG 文档";
    } else if (SvgTooComplex(*text)) {
      r.st = St::Error;
      r.err = kSvgTooComplex;
    } else {
      r.st = St::Ready;
      r.svg = true;
      if (r.ratioOnly) {  // (only the aspect ratio counts: kept precise, a viewBox may be "0 0 1.5 1")
        float k = 1000 / std::max(w, h);
        w *= k, h *= k;
      }
      r.w = std::max(1, (int)std::lround(w)), r.h = std::max(1, (int)std::lround(h));
      *text = SvgPrepare(*text);
      r.svgText = text;
    }
    return r;
  }
  wstring err;
  auto px = ImageView::DecodeFile(j.path, err, kMaxDim);
  if (!px) {
    r.st = St::Error;
    r.err = err;
    r.inUse = InUse(j.path);
    if (r.inUse) r.err = L"文件正被其他程序使用";
    return r;
  }
  r.st = St::Ready;
  r.w = px->srcW, r.h = px->srcH;
  r.px = px;
  return r;
}

void Deliver(Result& r);

// Process, and its failure for lack of memory (an error that may go away: asked for again after a while).
void One(const std::pair<wstring, Job>& j) {
  std::shared_ptr<Result> r;
  if (!job::Try([&] { r = std::make_shared<Result>(Process(j.first, j.second)); })) {
    job::Critical c;
    r = std::make_shared<Result>();
    r->key = j.first, r->path = j.second.path;
    r->st = St::Error, r->err = kNoMemText, r->retry = r->inUse = true;
  }
  RunOnUI([r] { Deliver(*r); });
}

// (UI thread) A worker went, and the picture it had with it.
void Lost(bool net) {
  {
    std::lock_guard<std::mutex> l(g_mu);
    net ? (void)g_netRunning-- : (void)(g_running = false);
  }
  for (auto& [k, e] : g_cache)
    if (e.busy && mdnet::IsCachePath(e.path) == net) {
      e.busy = false;
      if (e.st == St::Loading) e.st = St::Error, e.err = kNoMemText, e.retry = e.inUse = true;
    }
}

void NetWork() {
  for (;;) {
    std::pair<wstring, Job> j;
    {
      std::lock_guard<std::mutex> l(g_mu);
      if (g_netQueue.empty()) {
        g_netRunning--;
        return;
      }
      j = std::move(g_netQueue.front());
      g_netQueue.pop_front();
    }
    One(j);
  }
}

void Work() {
  for (;;) {
    std::pair<wstring, Job> j;
    {
      std::lock_guard<std::mutex> l(g_mu);
      if (g_queue.empty()) {
        g_running = false;
        return;
      }
      j = std::move(g_queue.front());
      g_queue.pop_front();
    }
    One(j);
  }
}

void Enqueue(Entry& e, bool decode) {
  std::lock_guard<std::mutex> l(g_mu);
  if (mdnet::IsCachePath(e.path)) {
    g_netQueue.push_back({Key(e.path), {e.path, e.stamp, decode}});
    e.busy = true;
    if (g_netRunning < kNetWorkers) {
      g_netRunning++;
      StartJob(NetWork, [] { Lost(true); });
    }
    return;
  }
  g_queue.push_back({Key(e.path), {e.path, e.stamp, decode}});
  e.busy = true;
  if (!g_running) {
    g_running = true;
    StartJob(Work, [] { Lost(false); });
  }
}

void Notify(const wstring& path) {
  auto ls = g_listeners;  // (a listener may unlisten)
  for (auto& [id, f] : ls) f(path);
}

size_t Bytes() {
  size_t n = 0;
  for (auto& [k, e] : g_cache)
    if (e.px) n += e.px->data.size();
  return n;
}

// Drops the pixels of the least recently drawn images until within budget (never those drawn in the last 2 s:
// they are on screen), and forgets old entries beyond the entry cap.
void Evict() {
  uint64_t now = NowMs();
  size_t total = Bytes();
  while (total > kBudget) {
    Entry* old = nullptr;
    for (auto& [k, e] : g_cache)
      if (e.px && e.lastUse + 2000 < now && (!old || e.lastUse < old->lastUse)) old = &e;
    if (!old) break;
    total -= old->px->data.size();
    old->px.reset();
    old->bmp.Reset();
  }
  // (never entries a view asked for lately: a document with more images than the cap would load them forever)
  while (g_cache.size() > kMaxEntries) {
    auto old = g_cache.end();
    for (auto it = g_cache.begin(); it != g_cache.end(); ++it)
      if (!it->second.busy && std::max(it->second.lastUse, it->second.wantedAt) + 30000 < now &&
          (old == g_cache.end() || it->second.lastUse < old->second.lastUse))
        old = it;
    if (old == g_cache.end()) break;
    g_cache.erase(old);
  }
}

void Deliver(Result& r) {
  auto it = g_cache.find(r.key);
  if (it == g_cache.end()) return;
  Entry& e = it->second;
  e.busy = false;
  e.checkedAt = NowMs();
  if (r.unchanged) return;
  if (r.st == St::Missing && e.st == St::Missing) return;
  if (r.st == St::Error && e.st == St::Error && r.err == e.err && r.stamp == e.stamp) {  // (looked at again: the same)
    e.inUse = r.inUse;
    e.retry = r.retry;
    e.errAgain++;
    return;
  }
  e.inUse = r.inUse;
  e.retry = r.retry;
  e.errAgain = 0;
  e.st = r.st;
  e.w = r.w, e.h = r.h;
  e.svg = r.svg;
  e.ratioOnly = r.ratioOnly;
  e.err = r.err;
  e.stamp = r.stamp;
  e.px = r.px;
  e.svgText = r.svgText;
  e.bmp.Reset();
  e.svgDoc.Reset();
  e.svgFailed = false;
  e.lastUse = NowMs();  // (wanted now: the view asked for it)
  wstring path = e.path;  // (e is not evicted, being in use: but keep no reference across Evict)
  Evict();
  Notify(path);
}

Entry& Get(const wstring& path) {
  wstring k = Key(path);
  auto it = g_cache.find(k);
  if (it != g_cache.end()) return it->second;
  Entry& e = g_cache[k];
  e.path = path;
  e.lastUse = NowMs();
  Enqueue(e, true);
  return e;
}

}  // namespace

Info Query(const wstring& path) {
  Entry& e = Get(path);
  e.wantedAt = NowMs();
  Info i;
  i.st = e.st;
  i.w = e.w, i.h = e.h;
  i.svg = e.svg;
  i.ratioOnly = e.ratioOnly;
  i.err = e.err;
  return i;
}

bool Peek(const wstring& path, Info& info) {
  auto it = g_cache.find(Key(path));
  if (it == g_cache.end()) return false;
  const Entry& e = it->second;
  info.st = e.st;
  info.w = e.w, info.h = e.h;
  info.svg = e.svg;
  info.ratioOnly = e.ratioOnly;
  info.err = e.err;
  return true;
}

bool Draw(ID2D1RenderTarget* rt, const wstring& path, D2D1_RECT_F dst) {
  Entry& e = Get(path);
  e.lastUse = NowMs();
  if (e.st != St::Ready || dst.right <= dst.left || dst.bottom <= dst.top) return false;
  if (e.rt.Get() != rt) {
    e.rt = rt;
    e.bmp.Reset();
    e.svgDoc.Reset();
    e.svgFailed = false;
  }
  if (e.svg) {
    ComPtr<ID2D1DeviceContext5> dc5;
    rt->QueryInterface(IID_PPV_ARGS(&dc5));
    if (!dc5 || !e.svgText || e.svgFailed) return false;
    // drawn at the size of dst as its viewport (not stretched to it): a box of another aspect ratio than the image's
    // (<img width height>) gets it as a browser draws it, by its preserveAspectRatio (centred, undistorted by default)
    D2D1_SIZE_F vp = D2D1::SizeF(dst.right - dst.left, dst.bottom - dst.top);
    if (!e.svgDoc) {
      ComPtr<IStream> stream;
      stream.Attach(SHCreateMemStream((const BYTE*)e.svgText->data(), (UINT)e.svgText->size()));
      if (!stream || FAILED(dc5->CreateSvgDocument(stream.Get(), vp, &e.svgDoc))) {
        e.svgFailed = true;
        return false;
      }
      SvgFitRoot(e.svgDoc.Get(), (float)e.w, (float)e.h);
      e.svgViewport = vp;
    } else if (vp.width != e.svgViewport.width || vp.height != e.svgViewport.height) {
      e.svgDoc->SetViewportSize(vp);
      e.svgViewport = vp;
    }
    D2D1_MATRIX_3X2_F old;
    rt->GetTransform(&old);
    rt->PushAxisAlignedClip(dst, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(dst.left, dst.top) * old);
    dc5->DrawSvgDocument(e.svgDoc.Get());
    rt->SetTransform(old);
    rt->PopAxisAlignedClip();
    return true;
  }
  if (!e.px) {  // dropped to stay within the budget: decode again
    if (!e.busy) Enqueue(e, true);
    return false;
  }
  if (!e.bmp) {
    float dx, dy;
    rt->GetDpi(&dx, &dy);
    D2D1_BITMAP_PROPERTIES bp =
        D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dx, dy);
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(e.px->w, e.px->h), e.px->data.data(), e.px->w * 4, bp, &e.bmp))) return false;
  }
  ComPtr<ID2D1DeviceContext> dc;
  rt->QueryInterface(IID_PPV_ARGS(&dc));
  D2D1_SIZE_F bs = e.bmp->GetSize();  // (DIPs at the target's DPI)
  D2D1_RECT_F src = D2D1::RectF(0, 0, bs.width, bs.height);
  float dx, dy;
  rt->GetDpi(&dx, &dy);
  float ratio = (dst.right - dst.left) * dx / 96.f / e.px->w;  // screen pixels per bitmap pixel
  if (dc)
    dc->DrawBitmap(e.bmp.Get(), dst, 1.f,
                   ratio < 0.9f ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC : D2D1_INTERPOLATION_MODE_LINEAR, &src);
  else rt->DrawBitmap(e.bmp.Get(), dst, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
  return true;
}

void Revalidate(const std::vector<wstring>& paths) {
  uint64_t now = NowMs();
  for (auto& p : paths) {
    auto it = g_cache.find(Key(p));
    if (it == g_cache.end()) continue;
    Entry& e = it->second;
    if (e.busy || e.checkedAt + 1500 > now) continue;
    if (mdnet::IsCachePath(p)) {  // (nobody changes a cache file; a failed download: after 30 s, 1 min … 8 min)
      if (e.st == St::Error && e.retry && e.checkedAt + (30000ull << std::min(e.errAgain, 4)) < now) Enqueue(e, true);
      continue;
    }
    // an image that could not be read is read again although the file looks the same: one in use (being written)
    // for as long as it is, another error twice more (written without its time or size changing at the end)
    Enqueue(e, e.st == St::Error && (e.inUse || e.errAgain < 2));
  }
}

void Reload(const wstring& path) {
  auto it = g_cache.find(Key(path));
  if (it == g_cache.end() || it->second.busy) return;
  Entry& e = it->second;
  e.st = St::Loading;
  e.stamp = 0;
  Enqueue(e, true);
  Notify(wstring(path));
}

void ReleaseTarget(ID2D1RenderTarget* rt) {
  if (!rt) return;
  for (auto& [k, e] : g_cache)
    if (e.rt.Get() == rt) {
      e.rt.Reset();
      e.bmp.Reset();
      e.svgDoc.Reset();
      e.svgFailed = false;
    }
}

int Listen(std::function<void(const wstring&)> f) {
  int id = g_nextListener++;
  g_listeners[id] = std::move(f);
  return id;
}

void Unlisten(int id) { g_listeners.erase(id); }

wstring Remote(const wstring& op, const wstring&) {
  if (op == L"clear") {
    for (auto it = g_cache.begin(); it != g_cache.end();)
      it = it->second.busy ? std::next(it) : g_cache.erase(it);
    return L"ok";
  }
  wstring s = Format(L"entries=%d bytes=%llu\n", (int)g_cache.size(), (unsigned long long)Bytes());
  for (auto& [k, e] : g_cache) {
    static const wchar_t* names[] = {L"loading", L"ready", L"missing", L"error"};
    s += Format(L"%s %s %dx%d%s%s%s%s%s\n", PathName(e.path).c_str(), names[(int)e.st], e.w, e.h, e.svg ? L" svg" : L"",
                e.px ? Format(L" px=%dx%d", e.px->w, e.px->h).c_str() : L"", e.busy ? L" busy" : L"",
                e.inUse ? L" inuse" : e.errAgain ? Format(L" again=%d", e.errAgain).c_str() : L"", e.rt ? L" rt" : L"");
  }
  return s;
}

}  // namespace mdimg
