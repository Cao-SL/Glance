// Where language intelligence keeps files on disk that it can make again at any time (unpacked library declarations,
// declarations generated from library metadata for viewing): beside the settings, or on this machine when that place
// is a network share or can not be written.
#pragma once
#include "../base.h"

namespace lang {

// The folder `name` ("tslib", "metadata") for such files, created when it is not there; empty when no place can be
// written. The answer is found once per name; safe from any thread. What is kept in it, and for how long, is up to
// the one who asked: other windows of the program, also of other versions, use the same folder.
wstring CacheFolder(const wstring& name);

}  // namespace lang
