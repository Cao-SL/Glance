// The types that come from outside of the workspace: the JDK and the jars a module is compiled with. Every one of them is
// a source file to the resolver: the real one from src.zip or a -sources.jar, else one written from the class files
// (classfile.h). A type is read when it is asked for. A Library is immutable to its users and shared by all questions;
// the types read are kept for the whole process, bounded and thread-safe.
#pragma once
#include <deque>
#include <list>
#include <map>

#include "../model.h"
#include "archive.h"

namespace lang::java {

uint32_t HashName(sv s);

// The children of every declaration of a Unit, in order, and its declarations by name.
struct UnitIndex {
  std::shared_ptr<const Unit> unit;
  std::vector<DeclId> first, next;  // by DeclId; first has one more entry, for the declarations without a parent
  std::vector<std::pair<uint32_t, DeclId>> names;  // hash of the name, sorted. (Parameters of a file with bodies only.)
  std::vector<DeclId> order;          // by position in the text, without the generated ones; empty when they are in that order anyway
  explicit UnitIndex(std::shared_ptr<const Unit> u);
  size_t Bytes() const;
  template <class F>
  void Named(sv name, F&& f) const {
    const uint32_t h = HashName(name);
    for (auto it = std::lower_bound(names.begin(), names.end(), std::pair<uint32_t, DeclId>(h, 0)); it != names.end() && it->first == h; ++it)
      if (unit->Str(unit->decls[it->second].name) == name) f(it->second);
  }
};
size_t UnitBytes(const Unit& u);

struct LibFile {
  wstring classes, sources;  // either may be empty
  bool operator==(const LibFile&) const = default;
};

// One jar with its sources, or a JDK.
class Jar {
 public:
  // nullptr when neither file can be read
  static std::shared_ptr<const Jar> For(const LibFile& f);
  Jar(LibFile f, std::shared_ptr<const Archive> classes, std::shared_ptr<const Archive> sources, uint64_t stamp);

  // Whether there is a top-level type "java/util/List" / anything in "java/util"
  bool Has(sv path) const;
  bool HasPackage(sv path) const;
  void Types(sv package, std::vector<string>& out) const;     // the names of the top-level types in it
  void Packages(sv package, std::vector<string>& out) const;  // the names of the packages directly inside
  bool Text(sv path, string& out) const;                      // the source of the type
  std::shared_ptr<const UnitIndex> Read(sv path) const;
  // The source as a read-only file on disk, written when it is not there. Empty when it cannot be.
  wstring FileFor(sv path) const;
  const LibFile& File() const { return file_; }
  uint64_t Stamp() const { return stamp_; }
  size_t Bytes() const { return sizeof *this + (classes_ ? classes_->Bytes() : 0) + (sources_ ? sources_->Bytes() : 0); }

 private:
  LibFile file_;
  std::shared_ptr<const Archive> classes_, sources_;
  uint64_t stamp_ = 0, serial_ = 0;
};

class Library {
 public:
  explicit Library(std::vector<std::shared_ptr<const Jar>> jars) : jars_(std::move(jars)) {}
  // The first jar with this top-level type, or -1.
  int Find(sv path) const;
  bool HasPackage(sv path) const;
  const std::vector<std::shared_ptr<const Jar>>& Jars() const { return jars_; }

 private:
  std::vector<std::shared_ptr<const Jar>> jars_;
};

// The Library for these files; the last few are kept.
std::shared_ptr<const Library> LibraryFor(const std::vector<LibFile>& files);

// Is this one of the files Jar::FileFor writes? Then the type it shows, and the jar it is from.
bool IsLibraryFile(const wstring& path);
bool OriginOf(const wstring& path, LibFile& jar, string& type);

// Gives everything back that is kept between questions. Who still uses a part of it keeps that part.
void DropLibraries();
string LibraryReport();     // sizes of the process-wide caches, for tests
size_t LibraryCacheBytes();

}  // namespace lang::java
