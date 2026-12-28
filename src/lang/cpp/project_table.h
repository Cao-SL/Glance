// What the readers of project files (project_table.cpp: compile_commands.json, project_vs.cpp: .vcxproj and
// c_cpp_properties.json, project_cmake.cpp: CMakeLists.txt) produce and project.cpp asks: a Table, the files a project
// builds and how, in little memory. Text in here is UTF-8, paths are absolute with backslashes.
#pragma once
#include "project.h"

namespace lang::cpp::proj {

// ---- paths ----
// `p` as written, relative to the absolute folder `dir`: absolute, either slash, "." and ".." resolved, no slash at
// the end. "/mnt/c/..", "/cygdrive/c/.." and "/c/.." are taken for drives. Empty: names nothing on this machine (as
// "/usr/include").
string AbsPath(std::string_view dir, std::string_view p);
string LowerKey(std::string_view s);  // lower case, for comparing names
std::string_view DirOf(std::string_view path);
std::string_view NameOf(std::string_view path);
enum class Kind { Other, C, Cxx, Header, CxxHeader };  // by extension; Header: of either language
Kind KindOf(std::string_view name);
wstring SysPath(const wstring& p);  // for calls to Windows: long paths get their prefix
bool Glob(const char* pattern, const char* s, int depth = 0);  // * ? within a name, **\ across folders; both lower case

uint64_t StampOf(const wstring& path);  // changes when the file (or the list of files of a folder) does; 0 = missing
struct Watch {
  wstring path;
  uint64_t stamp;
};
bool Changed(const std::vector<Watch>& w);
bool ReadText(const wstring& path, string& out, std::vector<Watch>* watch);  // decoded; notes the stamp from before

// The entries of a folder, false when it can not be listed. `each` gets the name and its attributes.
bool ListDir(const wstring& dir, const std::function<bool(const WIN32_FIND_DATAW&)>& each);

// ---- table ----
struct Interner {  // strings -> 0, 1, 2, ...
  string text;
  std::vector<uint32_t> off{0};
  uint32_t Add(std::string_view s, bool* fresh = nullptr);
  std::string_view Get(uint32_t i) const { return std::string_view(text).substr(off[i], off[i + 1] - off[i]); }
  uint32_t Size() const { return (uint32_t)off.size() - 1; }
  void Seal() { std::vector<uint32_t>().swap(slots_), text.shrink_to_fit(), off.shrink_to_fit(); }

 private:
  std::vector<uint32_t> slots_;
};

struct Table {
  static constexpr uint32_t kNone = UINT32_MAX;
  struct Recipe {  // how one or many files are built
    uint32_t inc = 0, def = 0;  // lists
    uint32_t compiler = kNone;  // token: see toolchain.h
    uint32_t files = 0;
    uint8_t stdC = 0, stdCxx = 0;
    bool c = false, said = false;  // compiled as C; said by an option (else by the extension of a source file)
    bool nostdinc = false;
  };
  struct Entry {
    uint32_t folder, stem, name, recipe;  // stem, name: hashes
  };
  struct Pattern {
    enum Rank : uint8_t { Sources, Includes, Scope };  // files that are built / a target's include folder / a folder's settings
    string folder;                                     // lower case; the part without wildcards
    string glob;                                       // Sources: lower case, absolute
    bool deep;
    Rank rank;
    uint32_t recipe;
  };
  struct Hit {
    int level = 9;  // 0 the file itself, 1 same folder and stem, 2 same folder, 3 nearest folder, 4 the most common; 9 none
    uint32_t recipe = kNone;
  };

  Config::Source source = Config::Source::Other;
  wstring from;
  Interner tokens;              // first character: q -iquote, i -I, s system, a -idirafter, f forced; D, U
  std::vector<uint32_t> items;  // lists of tokens
  std::vector<std::pair<uint32_t, uint32_t>> lists;  // begin, count
  std::vector<Recipe> recipes;
  std::vector<Entry> entries;  // sorted by folder, stem
  Interner folders;            // lower case, sorted
  std::vector<Pattern> patterns;
  std::vector<string> headers;  // lower case, sorted: headers the project lists
  std::vector<Watch> files;     // what it was read from
  bool plain = false;           // says only what a new project says (c_cpp_properties.json)

  bool Empty() const { return recipes.empty(); }
  Hit Find(const string& lowerPath) const;
  std::shared_ptr<Config> Make(uint32_t recipe, Kind kind) const;  // without the toolchain's folders
};

struct Draft {  // a recipe being put together
  std::vector<uint32_t> inc, def;
  uint32_t compiler = Table::kNone;
  uint8_t stdC = 0, stdCxx = 0;
  int lang = 0;  // 1 C, 2 C++ (said)
  bool nostdinc = false;
};

struct Step {  // where an argument begins, and the draft before it
  uint32_t arg, inc, def;
  uint8_t stdC, stdCxx, lang;
  bool nostdinc;
};

class Builder {
 public:
  explicit Builder(Table& t) : t_(t) {}
  void Path(Draft& d, char kind, std::string_view dir, std::string_view raw);  // an include folder or forced file
  void Define(Draft& d, std::string_view def, bool undef = false);            // "X", "X=1", "F(a)=a"
  void Compiler(Draft& d, std::string_view text);
  // The arguments of a compiler, `cl`: options may start with '/' and mean what they mean to cl.
  void Args(Draft& d, std::string_view dir, const std::vector<std::string_view>& args, size_t first, bool cl, int depth = 0,
            std::vector<Step>* steps = nullptr);
  uint32_t Commit(const Draft& d, bool c);
  void File(std::string_view path, uint32_t recipe);  // absolute; may hold wildcards
  void Seal();

 private:
  Table& t_;
  Interner memo_, lists_, recipes_, dirs_, dirMemo_;
  std::vector<uint32_t> memoTo_, dirTo_;
  struct Response {
    string text;
    std::vector<std::string_view> args;
  };
  Interner rsp_;
  std::vector<std::shared_ptr<Response>> rspTo_;
  string key_;
  uint32_t List(const std::vector<uint32_t>& v);
  void Std(Draft& d, std::string_view v);
};

// Splits a command line. The views are into `store`. `starts`: where each begins in `s`.
void SplitArgs(std::string_view s, bool posix, string& store, std::vector<std::string_view>& out, std::vector<uint32_t>* starts = nullptr);
int StandardOf(std::string_view v, bool* cxx);  // "c++17", "gnu11", "c++latest" -> 17, 11, 23; before 11: 3 (C++98), 9, 1 (C99, C90)

// ---- readers ---- null when there is nothing in the file that helps
std::shared_ptr<Table> ReadCompileCommands(const wstring& path);
std::shared_ptr<Table> ReadVcxproj(const wstring& path, const wstring& solutionDir);
std::shared_ptr<Table> ReadCppProperties(const wstring& path, const wstring& root, bool walk);
std::vector<wstring> ProjectsOfSolution(const wstring& sln, std::vector<Watch>* watch);
// `buildDirs`: folders that may hold a CMakeCache.txt of the project. `maxFiles`: CMakeLists.txt read at most.
std::shared_ptr<Table> ReadCMake(const wstring& lists, const std::vector<wstring>& buildDirs, int maxFiles);

// ---- folders ----
bool HasFile(const wstring& dir, std::string_view name);  // from the names kept for FindInclude
void DropDirNames();

}  // namespace lang::cpp::proj
