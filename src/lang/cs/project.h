// What a C# file is compiled with: its project file, the projects that one refers to, and the assemblies behind both.
// Everything here depends on files outside the workspace's index only, so it is cached process-wide (by path and time
// of the last write) and shared by all workspaces.
#pragma once
#include "../../base.h"

namespace lang::cs {

// A project file and the Directory.Build.props above it, read tolerantly: only what name resolution needs.
struct Project {
  wstring path, dir;                  // the .csproj and its folder
  string sdk;                         // "Microsoft.NET.Sdk.Web"; empty for the old format
  std::vector<string> frameworks;     // "net8.0", ... as written
  string langVersion;                 // <LangVersion>, usually empty: what goes with the framework
  std::vector<wstring> projectRefs;   // absolute paths of .csproj files
  std::vector<wstring> hintPaths;     // assemblies named by <HintPath>
  std::vector<string> frameworkRefs;  // <FrameworkReference>, and what UseWPF / UseWindowsForms and the SDK stand for
  struct Using {
    string name, alias;
    bool isStatic = false;
  };
  std::vector<Using> usings;          // <Using Include=...> and what ImplicitUsings adds
  std::vector<wstring> include, exclude;  // absolute patterns of <Compile Include / Remove>, lower case
  bool friends = false;               // <InternalsVisibleTo>: another project may use what is internal in it
  uint64_t stamp = 0;                 // changes when one of the files read changes
};

// The project a file in `dir` belongs to: the nearest folder upwards with a .csproj. nullptr when there is none.
// Looks at the disk at most every few seconds for the same folder.
std::shared_ptr<const Project> ProjectFor(const wstring& dir);
// The project file at `path`, nullptr when it cannot be read.
std::shared_ptr<const Project> ProjectAt(const wstring& path);
// The version of the language times ten, 140 when nothing tells (no project).
int LangVersion(const Project* p);
// Is the file compiled into the project by an explicit <Compile Include>? 1 yes, -1 it is removed, 0 not mentioned.
int CompileItem(const Project& p, const wstring& file);

// ---- refs.cpp: where the assemblies are. More sources go here: .NET Framework, Unity, Mono.
// The assemblies the project (nullptr: a file without one) is compiled against, absolute paths, each simple name
// once. From obj\project.assets.json (written by a restore: exact), <HintPath>s, and the reference packs under the
// dotnet folder; when nothing says which, the newest pack.
std::vector<wstring> FindAssemblies(const Project* p);
// FindAssemblies, looked up again only when something it was read from may have changed.
std::shared_ptr<const std::vector<wstring>> AssembliesOf(const Project* p);

// Forgets everything kept here.
void DropProjects();
void DropAssemblyLists();

}  // namespace lang::cs
