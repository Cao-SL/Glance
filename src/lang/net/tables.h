// The physical side of ECMA-335 metadata: finding it in a PE file, the heaps, and the tables with their variable
// column widths. Everything read here is checked against the bounds of the metadata, so that callers can follow
// whatever a damaged file says and only ever get zeros, empty strings and empty blobs.
#pragma once
#include "../../base.h"

namespace lang::net {

enum Tab : uint8_t {
  T_Module = 0x00, T_TypeRef, T_TypeDef, T_FieldPtr, T_Field, T_MethodPtr, T_Method, T_ParamPtr, T_Param,
  T_InterfaceImpl, T_MemberRef, T_Constant, T_CustomAttribute, T_FieldMarshal, T_DeclSecurity, T_ClassLayout,
  T_FieldLayout = 0x10, T_StandAloneSig, T_EventMap, T_EventPtr, T_Event, T_PropertyMap, T_PropertyPtr, T_Property,
  T_MethodSemantics, T_MethodImpl, T_ModuleRef, T_TypeSpec, T_ImplMap, T_FieldRva, T_EncLog, T_EncMap,
  T_Assembly = 0x20, T_AssemblyProcessor, T_AssemblyOS, T_AssemblyRef, T_AssemblyRefProcessor, T_AssemblyRefOS,
  T_File, T_ExportedType, T_ManifestResource, T_NestedClass, T_GenericParam, T_MethodSpec, T_GenericParamConstraint,
  T_Count,
};

// Coded indexes: the low bits say which table the rest is a row of.
enum Coded : uint8_t {
  C_TypeDefOrRef, C_HasConstant, C_HasCustomAttribute, C_HasFieldMarshal, C_HasDeclSecurity, C_MemberRefParent,
  C_HasSemantics, C_MethodDefOrRef, C_MemberForwarded, C_Implementation, C_CustomAttributeType, C_ResolutionScope,
  C_TypeOrMethodDef, C_Count,
};

struct Row {  // a decoded coded index; row 0: nil or out of range
  uint8_t tab = T_Count;
  uint32_t rid = 0;
};

struct Blob {
  const uint8_t* p = nullptr;
  uint32_t n = 0;
};

// Reads forward through a blob. Past the end it gives zeros and `bad` is set, for good.
struct Cursor {
  const uint8_t *p, *end;
  bool bad = false;
  explicit Cursor(Blob b) : p(b.p), end(b.p + b.n) {}
  uint32_t Left() const { return (uint32_t)(end - p); }
  void Fail() { bad = true, p = end; }
  uint8_t Peek() const { return p < end ? *p : 0; }
  uint8_t U1() { return p < end ? *p++ : (bad = true, (uint8_t)0); }
  template <class T>
  T Fixed() {
    T v{};
    if (Left() < sizeof v) return Fail(), v;
    memcpy(&v, p, sizeof v);
    p += sizeof v;
    return v;
  }
  uint32_t Compressed();                // II.23.2
  bool SerString(std::string_view& s);  // of a custom attribute; false: null (or damaged)
};

class Tables {
 public:
  Tables() = default;
  ~Tables();
  Tables(const Tables&) = delete;
  Tables& operator=(const Tables&) = delete;

  bool Open(const wstring& path, string& err);
  bool Open(Blob file, string& err);  // the bytes of the file, which are not needed any more afterwards

  uint32_t Rows(Tab t) const { return tabs_[t].rows; }
  // Column `col` of row `rid` (1-based); 0 when there is no such row.
  uint32_t Get(Tab t, uint32_t rid, int col) const {
    const Table& x = tabs_[t];
    if (rid - 1 >= x.rows) return 0;
    const uint8_t* p = x.base + (size_t)(rid - 1) * x.rowSize + x.off[col];
    if (x.wide >> col & 1) {
      uint32_t v;
      memcpy(&v, p, 4);
      return v;
    }
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
  }
  Row Decode(Coded c, uint32_t v) const;
  static uint32_t Encode(Coded c, Tab t, uint32_t rid);
  std::string_view Str(uint32_t off) const;
  std::string_view Str(Tab t, uint32_t rid, int col) const { return Str(Get(t, rid, col)); }
  Blob BlobAt(uint32_t off) const;
  Blob BlobAt(Tab t, uint32_t rid, int col) const { return BlobAt(Get(t, rid, col)); }

  // The rows [first, end) of `list` that belong to row `rid` of `owner`, whose column `col` holds the first of them.
  // Each must go through Via() (the uncompressed format has tables of pointers in between).
  struct Range {
    uint32_t first = 1, end = 1;
  };
  Range ListOf(Tab owner, uint32_t rid, int col, Tab list) const;
  uint32_t Via(Tab list, uint32_t i) const;

  // The rows of a table whose key column has the value `key`: positions, to be turned into rows with KeyRow().
  enum Key : uint8_t {
    K_InterfaceImpl, K_Constant, K_Attribute, K_Semantics, K_Nested, K_GenericParam, K_Constraint, K_EventMap,
    K_PropertyMap, K_Count,
  };
  Range Find(Key k, uint32_t key) const;
  uint32_t KeyRow(Key k, uint32_t pos) const { return order_[k].empty() ? pos : order_[k][pos - 1]; }

  uint32_t MetaSize() const { return size_; }
  bool Mapped() const { return view_ != nullptr; }

 private:
  struct Table {
    const uint8_t* base = nullptr;
    uint32_t rows = 0;
    uint16_t rowSize = 0;
    uint16_t wide = 0;  // bit per column: 4 bytes, else 2
    uint8_t off[9] = {};
  };
  using ReadAt = std::function<bool(uint64_t pos, void* out, uint32_t n)>;
  static uint64_t Locate(const ReadAt& read, uint64_t size, uint32_t& metaSize, string& err);
  bool Parse(string& err);
  bool ParseTables(Blob s, bool uncompressed, string& err);

  Table tabs_[T_Count];
  std::vector<uint32_t> order_[K_Count];  // rows in key order, for tables that are not sorted
  Blob strings_, blobs_;
  const uint8_t* meta_ = nullptr;  // the metadata, inside view_ or copy_
  uint32_t size_ = 0;
  void* view_ = nullptr;
  std::unique_ptr<uint8_t[]> copy_;
};

}  // namespace lang::net
