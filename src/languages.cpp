#include "languages.h"

#include <ILexer.h>
#include <Lexilla.h>

#include "gfx.h"

// ---------------------------------------------------------------- keywords
static const char kCppCtrl[] =
    "break case catch co_await co_return co_yield continue default do else for goto if return switch throw try while "
    "new delete";
static const char kCppKw[] =
    "alignas alignof and asm auto bool char char8_t char16_t char32_t class concept const consteval constexpr "
    "constinit const_cast decltype double dynamic_cast enum explicit export extern false final float friend inline int "
    "long mutable namespace noexcept not nullptr operator or override private protected public register "
    "reinterpret_cast requires short signed sizeof static static_assert static_cast struct template this thread_local "
    "true typedef typeid typename union unsigned using virtual void volatile wchar_t xor size_t ssize_t ptrdiff_t "
    "int8_t int16_t int32_t int64_t uint8_t uint16_t uint32_t uint64_t intptr_t uintptr_t NULL TRUE FALSE BOOL DWORD "
    "HANDLE HWND WORD BYTE UINT LPARAM WPARAM LRESULT HRESULT";
static const char kCsCtrl[] =
    "break case catch continue default do else finally for foreach goto if return switch throw try while yield await "
    "in new";
static const char kCsKw[] =
    "abstract as async base bool byte char checked class const decimal delegate double enum event explicit extern "
    "false fixed float implicit int interface internal is lock long namespace null object operator out override "
    "params private protected public readonly record ref sbyte sealed short sizeof stackalloc static string struct "
    "this true typeof uint ulong unchecked unsafe ushort using var virtual void volatile get set init value where "
    "partial dynamic nameof";
static const char kJavaCtrl[] =
    "break case catch continue default do else finally for if return switch throw try while yield import package "
    "assert new";
static const char kJavaKw[] =
    "abstract boolean byte char class const double enum extends final float implements instanceof int interface long "
    "native private protected public short static strictfp super synchronized this throws transient void volatile var "
    "record sealed permits non-sealed true false null";
static const char kJsCtrl[] =
    "break case catch continue debugger default do else finally for if return switch throw try while with yield await "
    "import export from as of in instanceof typeof new delete void";
static const char kJsKw[] =
    "var let const function class extends static get set async this super null undefined true false NaN Infinity "
    "interface type enum implements private public protected readonly abstract declare namespace module keyof infer "
    "any number string boolean never unknown object symbol bigint is asserts satisfies override accessor";
static const char kGoCtrl[] =
    "break case continue default defer else fallthrough for go goto if range return select switch import package";
static const char kGoKw[] =
    "chan const func interface map struct type var nil true false iota bool byte complex64 complex128 error float32 "
    "float64 int int8 int16 int32 int64 rune string uint uint8 uint16 uint32 uint64 uintptr any comparable";
static const char kPyCtrl[] =
    "and as assert async await break continue del elif else except finally for from global if import in is lambda "
    "nonlocal not or pass raise return try while with yield match case";
static const char kPyKw[] = "def class True False None self cls print len range str int float list dict set tuple bool super";
static const char kRustCtrl[] = "break continue else for if in loop match return while yield await";
static const char kRustKw[] =
    "as async const crate dyn enum extern false fn impl let mod move mut pub ref self Self static struct super trait "
    "true type union unsafe use where macro_rules";
static const char kRustTypes[] =
    "bool char f32 f64 i8 i16 i32 i64 i128 isize u8 u16 u32 u64 u128 usize str String Vec Option Result Box Some None "
    "Ok Err Rc Arc HashMap";
static const char kLua[] =
    "and break do else elseif end false for function goto if in local nil not or repeat return then true until while";
static const char kBash[] =
    "if then else elif fi case esac for while until do done in function return select time break continue local "
    "export declare readonly unset shift exit source alias echo cd printf read test eval exec set trap";
static const char kPs[] =
    "begin break catch class continue data define do dynamicparam else elseif end exit filter finally for foreach "
    "from function if in param process return switch throw trap try until using var while workflow parallel";
static const char kSql[] =
    "select from where insert into values update set delete create table index view drop alter add column primary "
    "key foreign references join inner left right outer full cross on group by order having limit offset union all "
    "distinct as and or not null is in like between exists case when then else end begin commit rollback "
    "transaction database schema default unique check constraint asc desc with returning truncate replace if "
    "procedure function trigger declare exec execute top";
static const char kSqlTypes[] =
    "int integer bigint smallint tinyint decimal numeric float real double char varchar nvarchar text blob date time "
    "datetime timestamp boolean bool serial uuid json jsonb count sum avg min max coalesce cast";
static const char kCss[] =
    "align-content align-items align-self animation background background-color background-image "
    "background-position background-repeat background-size border border-bottom border-collapse border-color "
    "border-left border-radius border-right border-spacing border-style border-top border-width bottom box-shadow "
    "box-sizing clear color column-gap content cursor display fill filter flex flex-basis flex-direction flex-flow "
    "flex-grow flex-shrink flex-wrap float font font-family font-size font-style font-weight gap grid grid-area "
    "grid-column grid-row grid-template-areas grid-template-columns grid-template-rows height inset justify-content "
    "justify-items left letter-spacing line-height list-style margin margin-bottom margin-left margin-right "
    "margin-top max-height max-width min-height min-width object-fit opacity outline overflow overflow-x overflow-y "
    "padding padding-bottom padding-left padding-right padding-top pointer-events position right row-gap stroke "
    "text-align text-decoration text-overflow text-transform top transform transition user-select vertical-align "
    "visibility white-space width word-break z-index";
static const char kBatch[] =
    "rem set if else goto call exit echo for do in not exist defined errorlevel setlocal endlocal pushd popd shift "
    "start cd chdir md mkdir rd rmdir del copy move type pause cls title enabledelayedexpansion equ neq lss leq gtr geq";
static const char kCmake[] =
    "add_compile_definitions add_compile_options add_custom_command add_custom_target add_definitions "
    "add_dependencies add_executable add_library add_link_options add_subdirectory add_test cmake_minimum_required "
    "cmake_policy configure_file else elseif enable_language enable_testing endforeach endfunction endif endmacro "
    "endwhile execute_process file find_file find_library find_package find_path find_program foreach function "
    "get_filename_component get_property get_target_property if include include_directories install link_directories "
    "link_libraries list macro message option project return set set_property set_source_files_properties "
    "set_target_properties string target_compile_definitions target_compile_features target_compile_options "
    "target_include_directories target_link_libraries target_link_options target_sources unset while";
static const char kRuby[] =
    "alias and begin break case class def defined? do else elsif end ensure false for if in module next nil not or "
    "redo rescue retry return self super then true undef unless until when while yield require attr_accessor";
static const char kPerl[] =
    "my our local sub if elsif else unless while until for foreach last next redo return use no package require do "
    "eval print printf die warn";
static const char kPascal[] =
    "and array as asm begin case class const constructor destructor div do downto else end except exports file "
    "finalization finally for function goto if implementation in inherited initialization inline interface is label "
    "library mod nil not object of or out packed procedure program property raise record repeat set shl shr string "
    "then to try type unit until uses var while with xor";
static const char kDart[] =
    "abstract as assert async await break case catch class const continue covariant default deferred do dynamic else "
    "enum export extends extension external factory false final finally for get if implements import in interface is "
    "late library mixin new null on operator part required rethrow return set show static super switch sync this "
    "throw true try typedef var void while with yield";
static const char kZig[] =
    "addrspace align allowzero and anyframe anytype asm async await break callconv catch comptime const continue "
    "defer else enum errdefer error export extern fn for if inline linksection noalias noinline nosuspend opaque or "
    "orelse packed pub resume return struct suspend switch test threadlocal try union unreachable usingnamespace var "
    "volatile while";
static const char kNim[] =
    "addr and as asm bind block break case cast concept const continue converter defer discard distinct div do elif "
    "else end enum except export finally for from func if import in include interface is isnot iterator let macro "
    "method mixin mod nil not notin object of or out proc ptr raise ref return shl shr static template try tuple type "
    "using var when while xor yield";
static const char kJulia[] =
    "abstract baremodule begin break catch const continue do else elseif end export false finally for function global "
    "if import let local macro module mutable primitive quote return struct true try type using while";
static const char kVb[] =
    "and as boolean byref byte byval call case catch class const continue date decimal declare dim do double each else "
    "elseif end enum error event exit false finally for friend function get handles if implements imports in "
    "inherits integer interface is let lib like long loop me mod module mustinherit mustoverride namespace new next "
    "not nothing object of on option optional or overloads overridable overrides paramarray private property "
    "protected public raiseevent readonly redim resume return select set shadows shared short single static step "
    "stop string structure sub then throw to true try typeof until variant when while with withevents writeonly xor";
static const char kR[] =
    "if else repeat while function for in next break TRUE FALSE NULL Inf NaN NA NA_integer_ NA_real_ NA_character_ "
    "library require return";
static const char kHtmlJs[] =
    "break case catch class const continue debugger default delete do else export extends false finally for function "
    "if import in instanceof let new null return super switch this throw true try typeof var void while with yield "
    "async await";
static const char kMake[] = "";
static const char kYaml[] = "true false yes no null on off";

static const std::vector<std::pair<const char*, const char*>> kFoldProps = {
    {"fold", "1"},          {"fold.compact", "0"},         {"fold.comment", "1"},
    {"fold.preprocessor", "1"}, {"fold.html", "1"},        {"fold.quotes.python", "1"},
    {"lexer.cpp.track.preprocessor", "0"}, {"lexer.cpp.escape.sequence", "1"},
};

#define CPPMAP {{5, S_CTRL}, {16, S_KW}, {19, S_TYPE}}

static std::vector<Lang> BuildLangs() {
  std::vector<Lang> v;
  auto add = [&](Lang l) { v.push_back(std::move(l)); };
  add({L"plaintext", L"纯文本", nullptr, L"txt text", L"", {}, nullptr, nullptr, nullptr, {}, false, {}});
  add({L"log", L"Log", nullptr, L"log out", L"", {}, nullptr, nullptr, nullptr, {}, false, {}});
  // (no lexer: the columns are coloured by csv::StyleNeeded)
  add({L"csv", L"CSV", nullptr, L"csv psv", L"", {}, nullptr, nullptr, nullptr, {}, false, {}});
  add({L"tsv", L"TSV", nullptr, L"tsv tab", L"", {}, nullptr, nullptr, nullptr, {}, false, {}});
  add({L"cpp", L"C++", "cpp", L"cpp cc cxx c++ hpp hh hxx h++ h inl ipp ixx cppm tpp", L"",
       {kCppCtrl, kCppKw}, "//", "/*", "*/", CPPMAP, false, kFoldProps});
  add({L"c", L"C", "cpp", L"c", L"", {kCppCtrl, kCppKw}, "//", "/*", "*/", CPPMAP, false, kFoldProps});
  add({L"csharp", L"C#", "cpp", L"cs csx", L"", {kCsCtrl, kCsKw}, "//", "/*", "*/", CPPMAP, false, kFoldProps});
  add({L"java", L"Java", "cpp", L"java", L"", {kJavaCtrl, kJavaKw}, "//", "/*", "*/", CPPMAP, false, kFoldProps});
  add({L"kotlin", L"Kotlin", "cpp", L"kt kts", L"", {kJavaCtrl, "fun val var when object data sealed class interface override open private public internal protected companion suspend inline null true false this super is as typealias"}, "//", "/*", "*/", CPPMAP, false, kFoldProps});
  add({L"javascript", L"JavaScript", "cpp", L"js mjs cjs jsx", L"", {kJsCtrl, kJsKw}, "//", "/*", "*/", CPPMAP, false,
       {{"fold", "1"}, {"fold.compact", "0"}, {"fold.comment", "1"}, {"lexer.cpp.backquoted.strings", "2"}, {"lexer.cpp.allow.dollars", "1"}, {"lexer.cpp.track.preprocessor", "0"}}});
  add({L"typescript", L"TypeScript", "cpp", L"ts mts cts tsx", L"", {kJsCtrl, kJsKw}, "//", "/*", "*/", CPPMAP, false,
       {{"fold", "1"}, {"fold.compact", "0"}, {"fold.comment", "1"}, {"lexer.cpp.backquoted.strings", "2"}, {"lexer.cpp.allow.dollars", "1"}, {"lexer.cpp.track.preprocessor", "0"}}});
  add({L"go", L"Go", "cpp", L"go", L"", {kGoCtrl, kGoKw}, "//", "/*", "*/", CPPMAP, false,
       {{"fold", "1"}, {"fold.compact", "0"}, {"fold.comment", "1"}, {"lexer.cpp.backquoted.strings", "1"}, {"lexer.cpp.track.preprocessor", "0"}}});
  add({L"swift", L"Swift", "cpp", L"swift", L"", {kJsCtrl, "func var let class struct enum protocol extension import guard defer self Self nil true false init deinit static private public internal fileprivate open override mutating inout where some any"}, "//", "/*", "*/", CPPMAP, false, kFoldProps});
  add({L"rust", L"Rust", "rust", L"rs", L"", {kRustCtrl, kRustKw, kRustTypes}, "//", "/*", "*/",
       {{6, S_CTRL}, {7, S_KW}, {8, S_TYPE}, {19, S_FN}, {18, S_TYPE}}, false, kFoldProps});
  add({L"python", L"Python", "python", L"py pyw pyi", L"SConstruct SConscript", {kPyCtrl, kPyKw}, "#", nullptr, nullptr,
       {{5, S_CTRL}, {14, S_KW}, {8, S_TYPE}, {9, S_FN}, {15, S_FN}}, false, kFoldProps});
  add({L"lua", L"Lua", "lua", L"lua", L"", {kLua}, "--", "--[[", "]]", {}, false, kFoldProps});
  add({L"shellscript", L"Shell Script", "bash", L"sh bash zsh ksh", L".bashrc .zshrc .profile .bash_profile Dockerfile",
       {kBash}, "#", nullptr, nullptr, {}, false, kFoldProps});
  add({L"powershell", L"PowerShell", "powershell", L"ps1 psm1 psd1", L"", {kPs}, "#", "<#", "#>",
       {{1, S_COM}, {2, S_STR}, {3, S_STR}, {4, S_NUM}, {5, S_VAR}, {6, S_OP}, {8, S_KW}, {9, S_FN}, {10, S_FN},
        {11, S_FN}, {12, S_KW}, {13, S_COM}, {14, S_STR}, {15, S_STR}, {16, S_DOC}},
       true, kFoldProps});
  add({L"bat", L"Batch", "batch", L"bat cmd", L"", {kBatch}, "REM ", nullptr, nullptr, {}, false, {}});
  add({L"sql", L"SQL", "sql", L"sql", L"", {kSql, kSqlTypes}, "--", "/*", "*/",
       {{1, S_COM}, {2, S_COM}, {3, S_DOC}, {4, S_NUM}, {5, S_KW}, {6, S_STR}, {7, S_STR}, {8, S_KW}, {10, S_OP},
        {15, S_DOC}, {16, S_TYPE}, {19, S_FN}, {20, S_FN}, {21, S_FN}, {22, S_FN}, {23, S_VAR}},
       true, kFoldProps});
  add({L"html", L"HTML", "hypertext", L"html htm xhtml shtml vue svelte", L"", {"", kHtmlJs}, nullptr, "<!--", "-->", {},
       false, kFoldProps});
  add({L"xml", L"XML", "xml", L"xml xsd xsl xslt svg plist csproj vcxproj props targets resx xaml config nuspec manifest",
       L"", {}, nullptr, "<!--", "-->", {}, false, kFoldProps});
  add({L"php", L"PHP", "hypertext", L"php phtml", L"", {"", kHtmlJs}, "//", "/*", "*/", {}, false, kFoldProps});
  add({L"css", L"CSS", "css", L"css scss less", L"", {kCss}, nullptr, "/*", "*/",
       {{1, S_TAG}, {2, S_TYPE}, {3, S_KW}, {4, S_KW}, {5, S_OP}, {6, S_PROP}, {7, S_PROP}, {8, S_STR}, {9, S_COM},
        {10, S_TYPE}, {11, S_KW}, {12, S_KW}, {13, S_STR}, {14, S_STR}, {15, S_PROP}, {16, S_ATTR}, {17, S_PROP},
        {18, S_KW}, {19, S_PROP}, {20, S_KW}, {21, S_KW}, {22, S_KW}, {23, S_VAR}},
       true, kFoldProps});
  add({L"json", L"JSON", "json", L"json jsonc json5 code-workspace babelrc eslintrc webmanifest har ipynb",
       L".prettierrc composer.lock", {"true false null"}, "//", "/*", "*/",
       {{1, S_NUM}, {2, S_STR}, {3, S_STR}, {4, S_PROP}, {5, S_ESC}, {6, S_COM}, {7, S_COM}, {8, S_DEF}, {9, S_LINK},
        {10, S_LINK}, {11, S_CONST}, {12, S_KW}, {13, S_ERR}},
       true, {{"fold", "1"}, {"fold.compact", "0"}, {"lexer.json.allow.comments", "1"}, {"lexer.json.escape.sequence", "1"}}});
  // JSON Lines: a JSON value per line (the JSON lexer colours each line; the table view reads it as records)
  add({L"jsonl", L"JSON Lines", "json", L"jsonl ndjson jsonlines", L"", {"true false null"}, nullptr, nullptr, nullptr,
       {{1, S_NUM}, {2, S_STR}, {3, S_STR}, {4, S_PROP}, {5, S_ESC}, {6, S_COM}, {7, S_COM}, {8, S_DEF}, {9, S_LINK},
        {10, S_LINK}, {11, S_CONST}, {12, S_KW}, {13, S_ERR}},
       true, {{"fold", "0"}, {"lexer.json.escape.sequence", "1"}}});
  add({L"yaml", L"YAML", "yaml", L"yaml yml", L".clang-format .clangd", {kYaml}, "#", nullptr, nullptr,
       {{1, S_COM}, {2, S_PROP}, {3, S_CONST}, {4, S_NUM}, {5, S_VAR}, {6, S_KW}, {7, S_STR}, {8, S_ERR}, {9, S_OP}},
       true, {{"fold", "1"}, {"fold.compact", "0"}, {"fold.comment.yaml", "1"}}});
  add({L"toml", L"TOML", "toml", L"toml", L"Cargo.lock Pipfile", {"true false"}, "#", nullptr, nullptr,
       {{1, S_COM}, {3, S_CONST}, {4, S_NUM}, {5, S_TAG}, {6, S_PROP}, {7, S_ERR}, {8, S_OP}, {9, S_STR}, {10, S_STR},
        {11, S_STR}, {12, S_STR}, {13, S_ESC}, {14, S_NUM}, {15, S_STR}},
       true, {{"fold", "1"}}});
  add({L"ini", L"INI", "props", L"ini cfg conf properties inf reg editorconfig gitconfig gitattributes gitignore env",
       L".gitignore .gitattributes .editorconfig .env .npmrc .gitmodules", {}, "#", nullptr, nullptr,
       {{1, S_COM}, {2, S_TAG}, {3, S_OP}, {4, S_CONST}, {5, S_PROP}}, true, {{"fold", "1"}}});
  add({L"markdown", L"Markdown", "markdown", L"md markdown mdx mkd", L"", {}, nullptr, "<!--", "-->",
       {{1, S_DEF}, {2, S_BOLD}, {3, S_BOLD}, {4, S_ITALIC}, {5, S_ITALIC}, {6, S_HEAD}, {7, S_HEAD}, {8, S_HEAD},
        {9, S_HEAD}, {10, S_HEAD}, {11, S_HEAD}, {12, S_DEF}, {13, S_LIST}, {14, S_LIST}, {15, S_QUOTE},
        {16, S_STRIKE}, {17, S_COM}, {18, S_LINK}, {19, S_CODE}, {20, S_CODE}, {21, S_CODE}, {22, S_COM}, {23, S_COM},
        {24, S_PROP}},
       true, {}});
  add({L"diff", L"Diff", "diff", L"diff patch", L"", {}, nullptr, nullptr, nullptr,
       {{1, S_COM}, {2, S_KW}, {3, S_DHEAD}, {4, S_DPOS}, {5, S_DDEL}, {6, S_DADD}, {7, S_KW}, {8, S_DADD},
        {9, S_DDEL}, {10, S_DADD}, {11, S_DDEL}},
       true, {}});
  add({L"makefile", L"Makefile", "makefile", L"mk mak", L"Makefile makefile GNUmakefile", {kMake}, "#", nullptr, nullptr,
       {}, false, {}});
  add({L"cmake", L"CMake", "cmake", L"cmake", L"CMakeLists.txt", {kCmake}, "#", nullptr, nullptr,
       {{1, S_COM}, {2, S_STR}, {3, S_STR}, {4, S_STR}, {5, S_FN}, {6, S_PROP}, {7, S_VAR}, {8, S_FN}, {9, S_KW},
        {10, S_KW}, {11, S_KW}, {12, S_KW}, {13, S_VAR}, {14, S_NUM}},
       true, {{"fold", "1"}}});
  add({L"r", L"R", "r", L"r rmd", L"", {kR}, "#", nullptr, nullptr,
       {{1, S_COM}, {2, S_KW}, {3, S_FN}, {4, S_FN}, {5, S_NUM}, {6, S_STR}, {7, S_STR}, {8, S_OP}, {10, S_OP},
        {12, S_STR}, {13, S_STR}, {14, S_STR}, {15, S_ESC}},
       true, {{"fold", "1"}}});
  add({L"ruby", L"Ruby", "ruby", L"rb rake gemspec", L"Gemfile Rakefile", {kRuby}, "#", nullptr, nullptr, {}, false, kFoldProps});
  add({L"perl", L"Perl", "perl", L"pl pm t", L"", {kPerl}, "#", nullptr, nullptr, {}, false, kFoldProps});
  add({L"pascal", L"Pascal", "pascal", L"pas dpr pp lpr", L"", {kPascal}, "//", "{", "}", {}, false, kFoldProps});
  add({L"dart", L"Dart", "dart", L"dart", L"", {kDart}, "//", "/*", "*/", {}, false, kFoldProps});
  add({L"zig", L"Zig", "zig", L"zig zon", L"", {kZig}, "//", nullptr, nullptr, {}, false, kFoldProps});
  add({L"nim", L"Nim", "nim", L"nim nims nimble", L"", {kNim}, "#", "#[", "]#", {}, false, kFoldProps});
  add({L"julia", L"Julia", "julia", L"jl", L"", {kJulia}, "#", "#=", "=#", {}, false, kFoldProps});
  add({L"vb", L"Visual Basic", "vb", L"vb vbs bas cls frm", L"", {kVb}, "'", nullptr, nullptr, {}, false, kFoldProps});
  add({L"asm", L"Assembly", "asm", L"asm s nasm", L"", {}, ";", nullptr, nullptr, {}, false, {}});
  add({L"gdscript", L"GDScript", "gdscript", L"gd", L"", {kPyCtrl, "func var const class extends signal enum static onready export self null true false"}, "#", nullptr, nullptr, {}, false, kFoldProps});
  return v;
}

const std::vector<Lang>& Langs() {
  static std::vector<Lang> v = BuildLangs();
  return v;
}

const Lang* LangById(const wstring& id) {
  for (auto& l : Langs())
    if (IEq(l.id, id)) return &l;
  return nullptr;
}

const Lang* PlainLang() { return &Langs()[0]; }

static bool InList(const wchar_t* list, const wstring& word) {
  if (!list || word.empty()) return false;
  std::wstring_view s(list);
  size_t i = 0;
  while (i < s.size()) {
    size_t e = s.find(L' ', i);
    if (e == std::wstring_view::npos) e = s.size();
    if (IEq(s.substr(i, e - i), word)) return true;
    i = e + 1;
  }
  return false;
}

const Lang* LangForPath(const wstring& path, std::string_view first) {
  wstring name = PathName(path);
  for (auto& l : Langs())
    if (InList(l.files, name)) return &l;
  wstring ext = PathExt(path);
  if (ext.empty() && name.size() > 1 && name[0] == L'.') ext = Lower(name.substr(1));
  // .h defaults to C++
  for (auto& l : Langs())
    if (InList(l.exts, ext)) return &l;
  // The headers of the C++ library have no extension (<vector>, <QString>): a name without a dot below an "include"
  // folder that begins like C++.
  if (ext.empty() && first.size() > 1 && name.find(L'.') == wstring::npos && Lower(path).find(L"\\include\\") != wstring::npos &&
      ((first[0] == '/' && (first[1] == '/' || first[1] == '*')) || (first[0] == '#' && first[1] != '!')))
    return LangById(L"cpp");
  if (first.size() > 2 && first[0] == '#' && first[1] == '!') {
    if (first.find("python") != string::npos) return LangById(L"python");
    if (first.find("bash") != string::npos || first.find("/sh") != string::npos) return LangById(L"shellscript");
    if (first.find("node") != string::npos) return LangById(L"javascript");
    if (first.find("perl") != string::npos) return LangById(L"perl");
    if (first.find("ruby") != string::npos) return LangById(L"ruby");
  }
  if (first.rfind("<?xml", 0) == 0) return LangById(L"xml");
  if (first.rfind("diff --git", 0) == 0) return LangById(L"diff");
  return PlainLang();
}

// ---------------------------------------------------------------- styling
struct SynStyle {
  uint32_t fore;
  bool bold = false, italic = false, underline = false;
  int back = -1;
};

static SynStyle StyleFor(Syn s) {
  const Theme& t = g_theme;
  switch (s) {
    case S_COM: return {t.synComment};
    case S_DOC: return {t.synComment};
    case S_QUOTE: return {t.synComment, false, true};
    case S_STRIKE: return {t.synComment};
    case S_KW: return {t.synKeyword};
    case S_CTRL: return {t.synControl};
    case S_TYPE: return {t.synType};
    case S_STR: return {t.synString};
    case S_CODE: return {t.synString};
    case S_NUM: return {t.synNumber};
    case S_PRE: return {t.synPreproc};
    case S_OP: return {t.synOperator};
    case S_FN: return {t.synFunction};
    case S_VAR: return {t.synVariable};
    case S_RE: return {t.synRegex};
    case S_ESC: return {t.synEscape};
    case S_TAG: return {t.synTag};
    case S_ATTR: return {t.synAttr};
    case S_HEAD: return {t.synHeading, true};
    case S_LINK: return {t.synLink, false, false, true};
    case S_ERR: return {t.synError};
    case S_PROP: return {t.synProperty};
    case S_CONST: return {t.synKeyword};
    case S_DADD: return {t.synDiffAdd, false, false, false, (int)t.edAddedBg};
    case S_DDEL: return {t.synDiffDel, false, false, false, (int)t.edDeletedBg};
    case S_DHEAD: return {t.synDiffHeader, true};
    case S_DPOS: return {t.synKeyword};
    case S_BOLD: return {t.synFg, true};
    case S_ITALIC: return {t.synFg, false, true};
    case S_LIST: return {t.synKeyword};
    case S_INACTIVE: return {t.edLineNo};
    default: return {t.synFg};
  }
}

static bool HasWord(const string& s, const char* w) {
  size_t n = strlen(w), i = 0;
  while ((i = s.find(w, i)) != string::npos) {
    bool startOk = i == 0 || s[i - 1] == ' ';
    bool endOk = i + n == s.size() || s[i + n] == ' ';
    if (startOk && endOk) return true;
    i += n;
  }
  return false;
}

static Syn Classify(const string& tags, const string& descRaw) {
  string desc = descRaw;
  for (auto& c : desc) c = (char)tolower((unsigned char)c);
  if (HasWord(tags, "inactive")) return S_INACTIVE;
  if (HasWord(tags, "error")) return S_ERR;
  if (HasWord(tags, "comment")) return HasWord(tags, "documentation") && !HasWord(tags, "keyword") ? S_DOC : S_COM;
  if (HasWord(tags, "escapesequence")) return S_ESC;
  if (HasWord(tags, "regex")) return S_RE;
  if (HasWord(tags, "numeric")) return S_NUM;
  if (HasWord(tags, "literal") && (HasWord(tags, "string") || HasWord(tags, "character"))) return S_STR;
  if (HasWord(tags, "string")) return S_STR;
  if (HasWord(tags, "tag")) return S_TAG;
  if (HasWord(tags, "attribute")) return S_ATTR;
  if (HasWord(tags, "entity")) return S_ESC;
  if (HasWord(tags, "macro")) return S_FN;
  if (HasWord(tags, "preprocessor")) return S_PRE;
  if (HasWord(tags, "annotation")) return S_TYPE;
  if (HasWord(tags, "keyword")) {
    if (desc.find("2") != string::npos || desc.find("secondary") != string::npos) return S_TYPE;
    return S_KW;
  }
  if (HasWord(tags, "operator")) return S_OP;
  if (HasWord(tags, "identifier")) {
    if (desc.find("class") != string::npos) return S_TYPE;
    if (desc.find("function") != string::npos || desc.find("method") != string::npos) return S_FN;
    if (desc.find("keyword") != string::npos || desc.find("highlighted") != string::npos) return S_TYPE;
    if (desc.find("variable") != string::npos) return S_VAR;
    return S_DEF;
  }
  if (HasWord(tags, "variable")) return S_VAR;
  if (HasWord(tags, "literal")) return S_NUM;
  if (desc.find("heading") != string::npos || desc.find("header") != string::npos) return S_HEAD;
  return S_DEF;
}

static void SetStyle(const Sci& sci, int style, Syn syn) {
  if (syn == S_KEEP) return;
  SynStyle s = StyleFor(syn);
  sci(SCI_STYLESETFORE, style, CR(s.fore));
  sci(SCI_STYLESETBOLD, style, s.bold);
  sci(SCI_STYLESETITALIC, style, s.italic);
  sci(SCI_STYLESETUNDERLINE, style, s.underline);
  if (s.back >= 0) {
    sci(SCI_STYLESETBACK, style, CR((uint32_t)s.back));
    sci(SCI_STYLESETEOLFILLED, style, 1);
  }
}

static float BaseFontPt(int zoom) { return std::clamp(10.5f + zoom, 6.f, 40.f); }

void ApplyEditorTheme(const Sci& sci, int zoom) {
  const Theme& t = g_theme;
  string font = Narrow(gfx::MonoFont());
  sci(SCI_STYLERESETDEFAULT);
  sci.S(SCI_STYLESETFONT, STYLE_DEFAULT, font.c_str());
  sci(SCI_STYLESETSIZEFRACTIONAL, STYLE_DEFAULT, (sptr_t)(BaseFontPt(zoom) * SC_FONT_SIZE_MULTIPLIER));
  sci(SCI_STYLESETFORE, STYLE_DEFAULT, CR(t.edFg));
  sci(SCI_STYLESETBACK, STYLE_DEFAULT, CR(t.edBg));
  sci(SCI_STYLECLEARALL);
  sci(SCI_STYLESETFORE, STYLE_LINENUMBER, CR(t.edLineNo));
  sci(SCI_STYLESETBACK, STYLE_LINENUMBER, CR(t.edBg));
  sci(SCI_STYLESETFORE, STYLE_INDENTGUIDE, CR(t.edIndentGuide));
  sci(SCI_STYLESETBACK, STYLE_INDENTGUIDE, CR(t.edBg));
  sci(SCI_STYLESETFORE, STYLE_BRACELIGHT, CR(t.edFg));
  sci(SCI_STYLESETBACK, STYLE_BRACELIGHT, CR(t.dark ? 0x3A3D41 : 0xD8E6F0));
  sci(SCI_STYLESETBOLD, STYLE_BRACELIGHT, 1);
  sci(SCI_STYLESETFORE, STYLE_BRACEBAD, CR(t.synError));
  sci(SCI_STYLESETFORE, STYLE_CONTROLCHAR, CR(t.edWhitespace));

  auto el = [&](int e, uint32_t rgb, int a = 255) { sci(SCI_SETELEMENTCOLOUR, e, CR(rgb) | ((sptr_t)a << 24)); };
  el(SC_ELEMENT_SELECTION_BACK, t.edSelection);
  el(SC_ELEMENT_SELECTION_ADDITIONAL_BACK, t.edSelection);
  el(SC_ELEMENT_SELECTION_SECONDARY_BACK, t.edSelectionInactive);
  el(SC_ELEMENT_SELECTION_INACTIVE_BACK, t.edSelectionInactive);
  el(SC_ELEMENT_CARET, t.edCaret);
  el(SC_ELEMENT_CARET_ADDITIONAL, t.edCaret);
  el(SC_ELEMENT_CARET_LINE_BACK, t.edCaretLine);
  el(SC_ELEMENT_WHITE_SPACE, t.edWhitespace);
  el(SC_ELEMENT_FOLD_LINE, t.edIndentGuide);
  // autocomplete list
  el(SC_ELEMENT_LIST, t.dark ? 0xCCCCCC : 0x1F1F1F);
  el(SC_ELEMENT_LIST_BACK, t.dark ? 0x252526 : 0xF8F8F8);
  el(SC_ELEMENT_LIST_SELECTED, t.dark ? 0xFFFFFF : 0x000000);
  el(SC_ELEMENT_LIST_SELECTED_BACK, t.dark ? 0x04395E : 0xC4DDF5);
  sci(SCI_SETCARETLINEFRAME, 0);
  sci(SCI_SETCARETLINEVISIBLEALWAYS, 1);
  sci(SCI_SETCARETLINELAYER, SC_LAYER_UNDER_TEXT);
  sci(SCI_SETSELECTIONLAYER, SC_LAYER_UNDER_TEXT);
  {  // 2 px at 100%, scaled like Scintilla's fonts (its own DPI)
    UINT d = sci.hwnd ? GetDpiForWindow(sci.hwnd) : 96;
    sci(SCI_SETCARETWIDTH, std::clamp(MulDiv(2, d ? (int)d : 96, 96), 1, 20));
  }

  // fold margin markers (chevrons look)
  sci(SCI_SETFOLDMARGINCOLOUR, 1, CR(t.edBg));
  sci(SCI_SETFOLDMARGINHICOLOUR, 1, CR(t.edBg));
  int markers[][2] = {{SC_MARKNUM_FOLDEROPEN, SC_MARK_ARROWDOWN}, {SC_MARKNUM_FOLDER, SC_MARK_ARROW},
                      {SC_MARKNUM_FOLDERSUB, SC_MARK_EMPTY},      {SC_MARKNUM_FOLDERTAIL, SC_MARK_EMPTY},
                      {SC_MARKNUM_FOLDEREND, SC_MARK_ARROW},      {SC_MARKNUM_FOLDEROPENMID, SC_MARK_ARROWDOWN},
                      {SC_MARKNUM_FOLDERMIDTAIL, SC_MARK_EMPTY}};
  for (auto& m : markers) {
    sci(SCI_MARKERDEFINE, m[0], m[1]);
    sci(SCI_MARKERSETFORE, m[0], CR(t.edLineNo));
    sci(SCI_MARKERSETBACK, m[0], CR(t.edLineNo));
  }
  // indicators: 8 find matches, 9 word highlight, 10 search result
  sci(SCI_INDICSETSTYLE, 8, INDIC_FULLBOX);
  sci(SCI_INDICSETFORE, 8, CR(t.edFindMatch));
  sci(SCI_INDICSETALPHA, 8, 110);
  sci(SCI_INDICSETOUTLINEALPHA, 8, 200);
  sci(SCI_INDICSETUNDER, 8, 1);
  sci(SCI_INDICSETSTYLE, 9, INDIC_FULLBOX);
  sci(SCI_INDICSETFORE, 9, CR(t.edWordHighlight));
  sci(SCI_INDICSETALPHA, 9, 90);
  sci(SCI_INDICSETOUTLINEALPHA, 9, 140);
  sci(SCI_INDICSETUNDER, 9, 1);
  sci(SCI_INDICSETSTYLE, 10, INDIC_FULLBOX);
  sci(SCI_INDICSETFORE, 10, CR(t.dark ? 0xFF8C00 : 0xF5A623));
  sci(SCI_INDICSETALPHA, 10, 120);
  sci(SCI_INDICSETOUTLINEALPHA, 10, 255);
  sci(SCI_INDICSETUNDER, 10, 1);
  // semantic colors 11 function, 12 type, 13 variable, 14 property, 15 constant (text color over the lexer style)
  const uint32_t semFore[5] = {t.synFunction, t.synType, t.synVariable, t.synProperty, t.synConstant};
  for (int k = 0; k < 5; k++) {
    sci(SCI_INDICSETSTYLE, 11 + k, INDIC_TEXTFORE);
    sci(SCI_INDICSETFORE, 11 + k, CR(semFore[k]));
  }
  // 16: Ctrl+hover link underline
  sci(SCI_INDICSETSTYLE, 16, INDIC_PLAIN);
  sci(SCI_INDICSETFORE, 16, CR(t.synLink));
  sci(SCI_INDICSETHOVERSTYLE, 16, INDIC_PLAIN);
  sci(SCI_INDICSETHOVERFORE, 16, CR(t.synLink));
  // hover tooltips
  sci(SCI_STYLESETFORE, STYLE_CALLTIP, CR(t.edFg));
  sci(SCI_STYLESETBACK, STYLE_CALLTIP, CR(t.dark ? 0x252526 : 0xF3F3F3));
  sci(SCI_CALLTIPUSESTYLE, 0);
  // change-margin markers 20/21/22 (git: added, modified, deleted)
  sci(SCI_MARKERDEFINE, 20, SC_MARK_LEFTRECT);
  sci(SCI_MARKERSETBACK, 20, CR(t.dark ? 0x2EA043 : 0x2EA043));
  sci(SCI_MARKERDEFINE, 21, SC_MARK_LEFTRECT);
  sci(SCI_MARKERSETBACK, 21, CR(t.dark ? 0x0078D4 : 0x005FB8));
  sci(SCI_MARKERDEFINE, 22, SC_MARK_ARROW);
  sci(SCI_MARKERSETFORE, 22, CR(0xF85149));
  sci(SCI_MARKERSETBACK, 22, CR(0xF85149));
  // line highlight for go-to (marker 23 background)
  sci(SCI_MARKERDEFINE, 23, SC_MARK_BACKGROUND);
  sci(SCI_MARKERSETBACK, 23, CR(t.dark ? 0x3B3A20 : 0xFFF3C4));
}

void ApplyLang(const Sci& sci, const Lang* lang, bool plain, int zoom, bool* identStyles) {
  ApplyEditorTheme(sci, zoom);
  if (identStyles) std::fill(identStyles, identStyles + 256, true);
  if (!lang || !lang->lexer || plain) {
    sci(SCI_SETILEXER, 0, 0);
    return;
  }
  Scintilla::ILexer5* lex = CreateLexer(lang->lexer);
  sci(SCI_SETILEXER, 0, (sptr_t)lex);
  if (!lex) return;
  for (int i = 0; i < 4; i++)
    if (lang->kw[i]) sci.S(SCI_SETKEYWORDS, i, lang->kw[i]);
  for (auto& [k, v] : lang->props) sci(SCI_SETPROPERTY, (uptr_t)k, (sptr_t)v);
  if (!lang->manual) {
    int n = (int)sci(SCI_GETNAMEDSTYLES);
    char tags[256], desc[256];
    for (int i = 0; i < n && i < 256; i++) {
      if (i == STYLE_DEFAULT) continue;
      tags[0] = desc[0] = 0;
      if (sci(SCI_TAGSOFSTYLE, i, 0) < (sptr_t)sizeof(tags)) sci(SCI_TAGSOFSTYLE, i, (sptr_t)tags);
      if (sci(SCI_DESCRIPTIONOFSTYLE, i, 0) < (sptr_t)sizeof(desc)) sci(SCI_DESCRIPTIONOFSTYLE, i, (sptr_t)desc);
      Syn syn = Classify(tags, desc);
      SetStyle(sci, i, syn);
      if (identStyles) identStyles[i] = syn == S_DEF;
    }
  }
  for (auto& m : lang->map) {
    SetStyle(sci, m.style, m.syn);
    if (identStyles && m.style >= 0 && m.style < 256 && m.syn != S_KEEP) identStyles[m.style] = m.syn == S_DEF;
  }
}
