// Files made from assemblies and kept on disk: the name tables (pack.h) and the generated declarations (generate.h).
// Everything here can be deleted at any time. Several windows, also of other versions, use the folder together.
#pragma once
#include "../../base.h"

namespace lang::cs {

// The absolute path for `relative` ("names\x.bin"), its folders created. Empty when nothing can be kept.
wstring CachePath(const wstring& relative);
// Writes a file under a temporary name and gives it its own; one that is there already stays (somebody else made the
// same). false when it is not there afterwards. The first call of the process also cleans up: what nobody used for 30
// days goes, and the oldest above 64 MB in all.
bool StoreFile(const wstring& path, std::string_view data, bool readOnly);
// It is still used.
void TouchFile(const wstring& path);
// Deletes what is old. Returns the bytes left.
uint64_t CleanCache(uint64_t maxBytes = 64ull << 20, int maxDays = 30);

}  // namespace lang::cs
