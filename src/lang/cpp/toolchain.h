// The include folders of the compilers and SDKs on this machine. Found by reading the registry, the Visual Studio
// installer's records and the folders themselves; nothing is run.
#pragma once
#include "project.h"

namespace lang::cpp::proj {

// `compiler`: the path or name of the compiler a project is built with; "vc:<toolset>:<sdk>" (v143, 10.0.22621.0;
// either may be empty) for a .vcxproj; empty: not known, the newest Visual C++ and SDK. `cxx`: also the C++ library's.
std::vector<wstring> SystemDirs(std::string_view compiler, bool cxx);
void DropToolchains();

}  // namespace lang::cpp::proj
