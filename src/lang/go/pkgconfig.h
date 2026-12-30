// #cgo pkg-config: name. What "pkg-config --cflags name" would print, read from the .pc files directly.
#pragma once
#include "../../base.h"

namespace lang::go {

// The words of a line of flags, as cgo and pkg-config take it apart: quotes, and a backslash in front of a quote, a
// space or another backslash (so that C:\include stays what it is).
std::vector<string> FlagWords(std::string_view line);

// `args`: the names of packages, with the options that make a difference (--static, --define-variable=a=b). `root`: the
// folder of the workspace, where vcpkg may have put its packages. What is not found is left out.
// Where it looks: PKG_CONFIG_PATH, then PKG_CONFIG_LIBDIR, or without that beside the programs on PATH, in MSYS2 and
// in vcpkg.
std::vector<string> PkgConfigFlags(const std::vector<string>& args, const wstring& root);
void DropPkgConfig();

}  // namespace lang::go
