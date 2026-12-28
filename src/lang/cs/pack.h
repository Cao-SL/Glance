// The names of a set of assemblies: which types they have, in which namespaces, and which extension methods. Made once
// by opening every assembly, then kept in a file (lang::CacheFolder) that is mapped, so that later only the assemblies
// are opened whose types are really read. The file's name comes from the paths, sizes and times of the assemblies: when
// one of them changes, another file is made, and the old one is removed when nobody has used it for a while (see
// diskcache.h).
#pragma once
#include "../net/metadata.h"

namespace lang::cs {

struct AsmFile {
  wstring path;
  uint64_t size = 0, mtime = 0;
};

class Pack {
 public:
  using sv = std::string_view;
  struct TypeInfo {  // net::TypeName, over the mapped names
    sv ns, name;
    uint16_t arity = 0;
    DeclKind kind = DeclKind::Class;
    uint32_t flags = 0, token = 0;
    uint32_t assembly = 0;
  };

  // The one for these files: from memory, from its file, or made now. Never null.
  static std::shared_ptr<const Pack> For(std::vector<AsmFile> files);
  // Which files these are, as For() tells them apart.
  static string KeyOf(const std::vector<AsmFile>& files);
  ~Pack();

  const string& Key() const { return key_; }
  uint64_t Serial() const { return serial_; }  // different for every object of the process
  uint32_t TypeCount() const { return head_->types; }
  TypeInfo Type(uint32_t i) const;
  const wstring& Path(uint32_t assembly) const { return files_[assembly].path; }
  string Stamp(uint32_t assembly) const;  // of this version of the file, for the name of a folder
  // Types are sorted by namespace, then name. Appends their numbers.
  void Named(sv name, std::vector<uint32_t>& out) const;
  void InNamespace(sv ns, std::vector<uint32_t>& out) const;
  bool HasNamespace(sv ns) const;
  void Namespaces(sv under, std::vector<string>& out) const;                  // names of the ones directly inside
  void Extensions(sv ns, sv name, std::vector<uint32_t>& out) const;          // types with an extension method `name`
  void ExtensionClasses(sv ns, std::vector<uint32_t>& out) const;
  // Opens it when it is not open. Assemblies that may be built again meanwhile are not kept open (a mapped file cannot
  // be written). nullptr when it cannot be read.
  std::shared_ptr<const net::Assembly> Open(uint32_t assembly) const;
  size_t Bytes() const;      // private memory, estimated
  size_t OpenCount() const;  // assemblies open now

 private:
  struct Head {
    char magic[8];
    uint64_t sum;  // of everything behind it
    uint32_t size, assemblies, spaces, types, exts, hashes, strings;
    uint32_t atSpaces, atTypes, atNames, atExts, atHashes, atStrings;
  };
  struct SpaceRow {
    uint32_t name, len, first, count;  // the types directly inside
  };
  struct TypeRow {
    uint32_t name, flags, token;
    uint16_t len, arity, assembly, space;
    uint32_t kind;
  };
  struct NameRow {
    uint32_t hash, type;
  };
  struct ExtRow {
    uint32_t type, first, count;  // hashes of the names of its extension methods, sorted
  };
  static uint32_t Hash(sv s);
  static string Make(const std::vector<AsmFile>& files);
  bool Use(sv data);
  template <class T>
  const T* At(uint32_t offset) const {
    return reinterpret_cast<const T*>(data_.data() + offset);
  }
  const SpaceRow* Space(sv ns) const;
  sv Text(uint32_t at, uint32_t len) const { return data_.substr(head_->atStrings + at, len); }

  string key_, own_;
  uint64_t serial_ = 0;
  std::vector<AsmFile> files_;
  HANDLE file_ = INVALID_HANDLE_VALUE, map_ = nullptr;
  const char* view_ = nullptr;
  sv data_;  // of own_ or of the mapped file
  const Head* head_ = nullptr;
  mutable std::mutex mu_;
  mutable std::vector<std::shared_ptr<const net::Assembly>> open_;
};

}  // namespace lang::cs
