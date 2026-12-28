// A type of an assembly as a C# file to look at: what "go to definition" opens for a library member. Signatures only,
// with the summaries of the .xml beside the assembly. The files are kept on disk (diskcache.h), one per top-level type
// in a folder per assembly and version, and are read-only.
#pragma once
#include "library.h"

namespace lang::cs {

// The declarations that are written, of the ones in the Unit: not those whose names C# cannot write.
bool Writable(const Unit& u, DeclId d);
// The text of the file. docs: summaries by documentation id, already tidied.
string GenerateText(const Library& lib, Library::Id type, const std::unordered_map<string, string>& docs);
// Its path, made when it is not there. Empty when it cannot be.
wstring GeneratedFile(const Library& lib, Library::Id type);
bool IsGenerated(const wstring& path);  // by its folder
// The type a generated file shows and the assemblies it is seen with: those of the project it was opened from, or, when
// that was in an earlier session, the newest framework's and the folder of its assembly (whose path is in the first line).
void Remember(const wstring& path, const std::shared_ptr<const Library>& lib, Library::Id type);
std::shared_ptr<const Library> LibraryOfGenerated(const wstring& path, Library::Id& type);

}  // namespace lang::cs
