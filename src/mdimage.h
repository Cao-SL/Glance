// Images of the Markdown preview: local files (and the cache files of network and data: images, mdnet.h) decoded with WIC (SVG rendered with Direct2D) on one background
// worker, cached per path (with the file's time and size: a changed file is decoded again), decoded pixels kept
// within a memory budget (the least recently drawn are dropped first and decoded again when drawn).
// All functions are for the UI thread.
#pragma once
#include "base.h"

namespace mdimg {
enum class St : uint8_t { Loading, Ready, Missing, Error };
struct Info {
  St st = St::Loading;
  int w = 0, h = 0;  // natural size: pixels (raster), CSS px (SVG)
  bool svg = false;
  bool ratioOnly = false;  // SVG with a viewBox but no width / height of its own: w x h is only its aspect ratio
                           // (a browser fills the width it has)
  wstring err;
};
// The state of the image at path (absolute); an unknown path starts loading.
Info Query(const wstring& path);
// The same when the path is known already (true); never starts loading.
bool Peek(const wstring& path, Info& info);
// Draws the image into dst (DIPs); false when it cannot be drawn now (not loaded, pixels being decoded again).
bool Draw(ID2D1RenderTarget* rt, const wstring& path, D2D1_RECT_F dst);
// The render target is let go (its pane closed, the device lost): the bitmaps and SVG documents made for it too.
void ReleaseTarget(ID2D1RenderTarget* rt);
// Checks (in the background) whether these files changed since they were read; changed ones load again.
void Revalidate(const std::vector<wstring>& paths);
// Loads the image again from the start (a failed download, on the user's wish).
void Reload(const wstring& path);
// Called with the path whenever an image's state, size or pixels change.
int Listen(std::function<void(const wstring& path)> f);
void Unlisten(int id);
// Test hook: the cache as text.
wstring Remote(const wstring& op, const wstring& arg);
}  // namespace mdimg
