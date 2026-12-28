// The types that come from assemblies: a set of assemblies seen as one thing to look names up in, over their name tables
// (pack.h). An assembly is opened, and a type read, when it is asked for. A Library is immutable to its users and shared
// by all questions; the types read are kept for the whole process, bounded and thread-safe.
#pragma once
#include <list>

#include "pack.h"

namespace lang::cs {

// The children of every declaration of a Unit, in order: Decl only knows its parent.
struct UnitIndex {
  std::shared_ptr<const Unit> unit;
  std::vector<DeclId> first, next;  // by DeclId; first has one more entry, for the declarations without a parent
  explicit UnitIndex(std::shared_ptr<const Unit> u);
  size_t Bytes() const;
};

class Library {
 public:
  struct Id {
    uint32_t pack = kNone, type = 0;
    bool operator==(const Id&) const = default;
  };
  Library(std::vector<std::shared_ptr<const Pack>> packs, std::shared_ptr<const std::vector<wstring>> files) : packs_(std::move(packs)), files_(std::move(files)) {}

  bool Empty() const;
  // The types called `name` whatever their namespace and arity are. Forwarded ones are given where they really are.
  void Find(std::string_view name, std::vector<Id>& out) const;
  Pack::TypeInfo Name(Id id) const { return packs_[id.pack]->Type(id.type); }
  bool HasNamespace(std::string_view ns) const;
  void Namespaces(std::string_view under, std::vector<string>& out) const;  // the names of the ones directly inside
  void TypesIn(std::string_view ns, std::vector<Id>& out) const;
  // nullptr when it cannot be read. The flags are the ones the front end gives for the same thing in source: what
  // the reader keeps in its Details (out / in, variance, class / struct, implicit conversions) is put back into them.
  std::shared_ptr<const UnitIndex> Read(Id id) const;
  // The types of the namespace that declare an extension method `name`, or any (without a name)
  void Extensions(std::string_view ns, std::string_view name, std::vector<Id>& out) const;
  // What is only needed to show a member: default values, the name in the documentation. Read anew every time.
  std::vector<net::Detail> Details(Id id) const;
  std::shared_ptr<const net::Assembly> Assembly(Id id) const { return packs_[id.pack]->Open(Name(id).assembly); }
  const wstring& PathOf(Id id) const { return packs_[id.pack]->Path(Name(id).assembly); }
  // The same for the same type of the same assembly, whichever Library it was found through.
  uint64_t KeyOf(Id id) const;
  // The inside of its <member> element in the .xml beside the assembly (or in the folder of the user's language).
  // The file is mapped and searched, nothing of it is kept.
  string Doc(Id id, const string& docId) const;
  // The summaries of all of these at once, as plain text (keys: documentation ids).
  void Summaries(Id id, std::unordered_map<string, string>& docs) const;
  const std::shared_ptr<const std::vector<wstring>>& Files() const { return files_; }
  const std::vector<std::shared_ptr<const Pack>>& Packs() const { return packs_; }

 private:
  std::vector<std::shared_ptr<const Pack>> packs_;
  std::shared_ptr<const std::vector<wstring>> files_;
};

// The Library for these assemblies; the last few are kept.
std::shared_ptr<const Library> LibraryFor(const std::shared_ptr<const std::vector<wstring>>& files);

// Gives everything back that is kept between questions. Who still uses a part of it keeps that part.
void DropLibraries();

size_t UnitBytes(const Unit& u);
string CacheReport();  // sizes of the process-wide caches, for tests

}  // namespace lang::cs
