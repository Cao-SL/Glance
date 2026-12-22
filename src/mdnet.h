// Images of the Markdown preview that are not files: http(s) URLs and data: URIs. Each gets a cache file in
// %TEMP%\glance-images (named by a hash of its source); mdimage.cpp has it filled on a worker and then reads it like
// any local image. Requests carry no cookies and no credentials; the setting [markdown] remoteImages turns them off
// (data: images need no network and always show).
#pragma once
#include "base.h"

namespace mdnet {
void Init();  // UI thread, before the first PathFor: reads the setting, cleans old cache files up (in the background)
bool Enabled();
void SetEnabled(bool on);
// The cache file a source is shown from, "" when it is not one of these (or network images are off). Any thread.
wstring PathFor(const wstring& src);
bool IsCachePath(const wstring& path);
// Makes sure the cache file is there and recent (blocks: worker threads only). retry: a later attempt may work.
bool Fetch(const wstring& path, wstring& err, bool& retry);
// The file holds an SVG document (its name does not tell).
bool LooksLikeSvg(const wstring& path);
}  // namespace mdnet
