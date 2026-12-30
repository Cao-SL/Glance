// The front end registry and the test hooks of the language module (see frontend.h).
#include "frontend.h"

#include "cpp/project.h"
#include "py/modules.h"
#include "sema.h"
#include "ts/modules.h"
#include "tslib.h"

#include "../files.h"
#include "../languages.h"
#include "../textio.h"

namespace lang {

static const std::vector<const Frontend*>& All() {
  static const std::vector<const Frontend*> all{CSharpFrontend(), TypeScriptFrontend(), CppFrontend(), PythonFrontend(), GoFrontend(), JavaFrontend(), RustFrontend()};
  return all;
}

const Frontend* FrontendFor(const Lang* lang) {
  if (!lang || !lang->id) return nullptr;
  for (const Frontend* f : All())
    if (f)
      for (const wchar_t* id : f->LangIds())
        if (!wcscmp(id, lang->id)) return f;
  return nullptr;
}

const Frontend* FrontendForPath(const wstring& path) {
  const Lang* l = LangForPath(path);
  if (const Frontend* fe = FrontendFor(l)) return fe;
  if (l == PlainLang() && PathName(path).find(L'.') == wstring::npos && Lower(path).find(L"\\include\\") != wstring::npos) return CppFrontend();
  return nullptr;
}

const Semantics* SemanticsFor(const Frontend* fe) {
  if (!fe) return nullptr;
  if (fe == CSharpFrontend()) return CSharpSemantics();
  if (fe == CppFrontend()) return CppSemantics();
  if (fe == GoFrontend()) return GoSemantics();
  if (fe == JavaFrontend()) return JavaSemantics();
  if (fe == RustFrontend()) return RustSemantics();
  if (fe == PythonFrontend()) {
    // The declarations of the standard library (typeshed) for what has no Python source: Glance's copy, unless a
    // tool in the project's environment brings its own.
    static std::once_flag once;
    std::call_once(once, [] { py::SetStubSource(&BuiltinTypeshed); });
    return PythonSemantics();
  }
  if (fe == TypeScriptFrontend()) {
    // The declarations of the language and the browser (lib.*.d.ts) for projects without a typescript package of
    // their own: the copy Glance carries (tslib.h), unpacked when a question first needs it.
    static std::once_flag once;
    std::call_once(once, [] { ts::SetLibSource(&BuiltinTsLib); });
    return TypeScriptSemantics();
  }
  return nullptr;
}

// ---------------------------------------------------------------- test hooks
namespace {
std::mutex g_wsMu;
std::shared_ptr<Workspace> g_ws;  // the workspace of the "ws ..." hooks

// byte offset <-> "line:column" (both 1-based, the column in bytes), as Dump() prints positions
string LineCol(std::string_view text, uint32_t pos) {
  uint32_t line = 1, start = 0;
  for (uint32_t i = 0; i < pos && i < text.size(); i++)
    if (text[i] == '\n') line++, start = i + 1;
  return std::to_string(line) + ":" + std::to_string(pos - start + 1);
}

bool Offset(std::string_view text, int line, int col, uint32_t& pos) {
  size_t p = 0;
  for (int l = 1; l < line; l++) {
    p = text.find('\n', p);
    if (p == std::string_view::npos) return false;
    p++;
  }
  pos = (uint32_t)std::min(p + (size_t)std::max(col - 1, 0), text.size());
  return true;
}

string Rel(const Workspace& ws, FileId f) {
  wstring p = ws.PathOf(f);
  return Narrow(PathUnder(p, ws.Root()) ? PathRel(p, ws.Root()) : p);
}

string Where(const Workspace& ws, FileId f, uint32_t pos) {
  Parsed p = ws.Bodies(f);
  return Rel(ws, f) + ":" + (p ? LineCol(*p.text, pos) : string("?"));
}

string TargetLine(const Workspace& ws, const Target& t) {
  static const char* const kinds[] = {"Namespace", "Class", "Struct", "Interface", "Enum", "EnumMember", "TypeAlias",
                                      "Delegate", "Function", "Method", "Constructor", "Destructor", "Operator",
                                      "Property", "Indexer", "Event", "Field", "Variable", "Param", "TypeParam",
                                      "Local", "Macro", "Object", "Label"};
  return Where(ws, t.file, t.name.pos) + " " + kinds[(int)t.kind] + " " + t.label;
}

// "<file>:<line>:<col>" -> a Query on the hooks' workspace
bool ParseWhere(const wstring& arg, const std::shared_ptr<Workspace>& ws, Query& q, const Semantics*& sema, wstring& err) {
  size_t c2 = arg.rfind(L':'), c1 = c2 == wstring::npos || !c2 ? wstring::npos : arg.rfind(L':', c2 - 1);
  if (c1 == wstring::npos) return err = L"error: <file>:<line>:<col>", false;
  if (!ws) return err = L"error: no workspace (ws open <dir>)", false;
  q.ws = ws.get();
  q.file = ws->FileAt(Trim(arg.substr(0, c1)));
  if (q.file == kNone) return err = L"error: not a file a front end handles", false;
  Parsed p = ws->Bodies(q.file);
  if (!p || !Offset(*p.text, _wtoi(arg.c_str() + c1 + 1), _wtoi(arg.c_str() + c2 + 1), q.pos))
    return err = L"error: no such position", false;
  sema = SemanticsFor(ws->FrontendOf(q.file));
  if (!sema) return err = L"error: no resolver for this language", false;
  return true;
}

// ws ...: the resolvers on an in-memory workspace
wstring WsRemote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  std::shared_ptr<Workspace> ws;
  {
    std::lock_guard l(g_wsMu);
    ws = g_ws;
  }
  if (op == L"open") {
    if (!IsDir(rest)) return L"error: ws open <dir>";
    uint64_t t0 = NowMs();
    ws = OpenMemoryWorkspace(rest);
    std::vector<FileId> files;
    ws->Files(nullptr, files);
    std::lock_guard l(g_wsMu);
    g_ws = ws;
    return Format(L"ok files=%d ms=%d", (int)files.size(), (int)(NowMs() - t0));
  }
  if (op == L"close") {
    std::lock_guard l(g_wsMu);
    g_ws = nullptr;
    return L"ok";
  }
  Query q;
  const Semantics* sema = nullptr;
  wstring err;
  if (op == L"def" || op == L"typedef" || op == L"impl" || op == L"base" || op == L"members") {
    if (!ParseWhere(rest, ws, q, sema, err)) return err;
    std::vector<Target> out;
    if (op == L"def") sema->Definition(q, out);
    else if (op == L"typedef") sema->TypeDefinition(q, out);
    else if (op == L"members") sema->Members(q, out);
    else sema->Implementations(q, op == L"base", out);
    string s = std::to_string(out.size()) + " target(s)";
    for (auto& t : out) s += "\n" + TargetLine(*ws, t);
    return Widen(s);
  }
  if (op == L"hover") {
    if (!ParseWhere(rest, ws, q, sema, err)) return err;
    HoverInfo h;
    if (!sema->Hover(q, h)) return L"nothing";
    return Widen(Where(*ws, q.file, h.token.pos) + "+" + std::to_string(h.token.len) + "\n" + h.text +
                 (h.doc.empty() ? "" : "\n---\n" + h.doc));
  }
  if (op == L"refs") {
    if (!ParseWhere(rest, ws, q, sema, err)) return err;
    string s;
    int n = 0;
    sema->References(q, [&](const Occurrence& o) {
      s += "\n" + Where(*ws, o.file, o.span.pos) + (o.isDecl ? " decl" : "") + (o.write ? " write" : "");
      return ++n < 5000;
    });
    return Widen(std::to_string(n) + " occurrence(s)" + s);
  }
  if (op == L"defs") {
    // defs <file> > <out>: Definition() for every reference of the file, one line each:
    //   <line:col> <token> -> <target> | <target> ...      (nothing after "->": no answer)
    size_t gt = rest.find(L" > ");
    if (gt == wstring::npos || !ws) return L"error: ws defs <file> > <out> (after ws open)";
    wstring outPath = Trim(rest.substr(gt + 3));
    q.ws = ws.get();
    q.file = ws->FileAt(Trim(rest.substr(0, gt)));
    Parsed p = q.file == kNone ? Parsed() : ws->Bodies(q.file);
    sema = q.file == kNone ? nullptr : SemanticsFor(ws->FrontendOf(q.file));
    if (!p || !sema) return L"error: no such file, or no resolver for it";
    string s;
    int answered = 0;
    uint64_t t0 = NowMs();
    for (const Ref& r : p.unit->refs) {
      q.pos = r.span.pos;
      std::vector<Target> out;
      sema->Definition(q, out);
      s += LineCol(*p.text, r.span.pos) + " " + string(p.text->substr(r.span.pos, r.span.len)) + " ->";
      for (size_t i = 0; i < out.size(); i++) s += string(i ? " | " : " ") + TargetLine(*ws, out[i]);
      s += "\n";
      answered += !out.empty();
    }
    if (!WriteAtomic(outPath, s)) return L"error: cannot write " + outPath;
    return Format(L"ok refs=%d answered=%d ms=%d", (int)p.unit->refs.size(), answered, (int)(NowMs() - t0));
  }
  return L"error: lang ws open <dir> | close | def|typedef|hover|refs|members|impl|base <file>:<line>:<col> | "
         L"defs <file> > <out>";
}

double Ms(LARGE_INTEGER a, LARGE_INTEGER b) {
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  return (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
}

bool ReadText(const wstring& path, string& text) {
  string raw;
  return ReadAll(path, raw, 64ull << 20) && DecodeText(raw, text);
}

struct Checked {
  Unit unit;
  double ms = 0;
  string problems;  // Validate()
};

Checked ParseOne(const Frontend* fe, const wstring& path, std::string_view text, bool bodies) {
  Checked p;
  ParseOptions opt;
  opt.bodies = bodies;
  opt.path = path;
  LARGE_INTEGER a, b;
  QueryPerformanceCounter(&a);
  fe->Parse(text, opt, p.unit);
  QueryPerformanceCounter(&b);
  p.ms = Ms(a, b);
  p.problems = Validate(p.unit, text);
  if (p.problems.empty() && p.unit.bodies != bodies) p.problems = "Unit::bodies does not match the options\n";
  return p;
}

wstring Counts(const Unit& u) {
  return Format(L"decls=%d types=%d imports=%d idents=%d exprs=%d refs=%d errors=%d", (int)u.decls.size(),
                (int)u.types.size() - 1, (int)u.imports.size(), (int)u.idents.size(), (int)u.exprs.size() - 1,
                (int)u.refs.size(), (int)u.errors);
}

std::mutex g_benchMu;
wstring g_benchResult = L"no bench was run";
bool g_benchRunning = false;

void Bench(wstring dir, bool bodies) {
  fileindex::List files;
  fileindex::Walk(dir, files, 2000000);
  uint64_t bytes = 0, errors = 0, decls = 0, refs = 0;
  int parsed = 0, invalid = 0, unread = 0;
  double ms = 0, worstMs = 0;
  wstring worst, bad;
  for (auto& rel : files) {
    wstring path = PathJoin(dir, rel);
    const Frontend* fe = FrontendFor(LangForPath(path));
    if (!fe) continue;
    string text;
    if (!ReadText(path, text)) {
      unread++;
      continue;
    }
    Checked p = ParseOne(fe, path, text, bodies);
    parsed++;
    bytes += text.size();
    ms += p.ms;
    errors += p.unit.errors;
    decls += p.unit.decls.size();
    refs += p.unit.refs.size();
    if (p.ms > worstMs) worstMs = p.ms, worst = rel;
    if (!p.problems.empty() && invalid++ < 10) {
      size_t nl = p.problems.find('\n');
      bad += L"\n  " + rel + L": " + Widen(p.problems.substr(0, nl));
    }
    {
      std::lock_guard l(g_benchMu);
      g_benchResult = Format(L"running: %d files parsed", parsed);
    }
  }
  std::lock_guard l(g_benchMu);
  g_benchResult = Format(L"done bodies=%d files=%d unread=%d bytes=%llu ms=%.1f MB/s=%.1f decls=%llu refs=%llu errors=%llu "
                         L"invalid=%d slowest=%.1f ms %s",
                         (int)bodies, parsed, unread, bytes, ms, ms > 0 ? bytes / 1048576.0 / (ms / 1000.0) : 0.0, decls,
                         refs, errors, invalid, worstMs, worst.c_str()) +
                  bad;
  g_benchRunning = false;
}
}  // namespace

wstring Remote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring op = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  if (op == L"frontends") {
    wstring s;
    for (const Frontend* f : All()) {
      if (!f) continue;
      s += wstring(s.empty() ? L"" : L"\n") + f->Name() + L":";
      for (const wchar_t* id : f->LangIds()) s += wstring(L" ") + id;
    }
    return s.empty() ? L"none" : s;
  }
  if (op == L"ws") return WsRemote(rest);
  if (op == L"cpp") {
    // cpp config <root> | <file>          the configuration of a file
    // cpp include <root> | <file> | <name>  where #include <name> (or "name") in the file leads
    std::vector<wstring> a;
    size_t sp2 = rest.find(L' ');
    const wstring what = rest.substr(0, sp2);
    for (wstring r = sp2 == wstring::npos ? L"" : rest.substr(sp2 + 1);;) {
      size_t bar = r.find(L" | ");
      a.push_back(Trim(r.substr(0, bar)));
      if (bar == wstring::npos) break;
      r = r.substr(bar + 3);
    }
    if (what == L"drop") return cpp::DropProjectCaches(), L"ok";
    if (a.size() < 2 || (what != L"config" && what != L"include")) return L"error: lang cpp config <root> | <file>, include <root> | <file> | <name>, drop";
    const uint64_t t0 = NowMs();
    auto cfg = cpp::ConfigFor(a[0], a[1]);
    if (!cfg) return L"error: no configuration";
    if (what == L"include") {
      if (a.size() < 3 || a[2].size() < 3) return L"error: the name as <x.h> or \"x.h\"";
      const wstring f = cpp::FindInclude(*cfg, a[1], Narrow(a[2].substr(1, a[2].size() - 2)), a[2][0] == L'<');
      return f.empty() ? L"not found" : f;
    }
    static const wchar_t* const kSource[] = {L"guess", L"compile_commands", L"vcxproj", L"cmake", L"other"};
    wstring s = Format(L"source=%s std=%d c=%d ms=%d from=%s", kSource[(int)cfg->source], cfg->standard, (int)cfg->c, (int)(NowMs() - t0), cfg->from.c_str());
    auto list = [&](const wchar_t* name, const std::vector<wstring>& v) {
      for (auto& d : v) s += wstring(L"\n") + name + L" " + d;
    };
    list(L"quote", cfg->quoteDirs), list(L"dir", cfg->dirs), list(L"system", cfg->systemDirs), list(L"forced", cfg->forced);
    for (auto& [k, v] : cfg->defines) s += L"\ndefine " + Widen(k) + (v.empty() ? L"" : L"=" + Widen(v));
    return s;
  }
  if (op == L"benchresult") {
    std::lock_guard l(g_benchMu);
    return g_benchResult;
  }
  bool bodies = false;
  if (rest.size() > 7 && rest.ends_with(L" bodies")) bodies = true, rest = Trim(rest.substr(0, rest.size() - 7));
  if (op == L"bench") {
    if (!IsDir(rest)) return L"error: bench <dir> [bodies]";
    std::lock_guard l(g_benchMu);
    if (g_benchRunning) return L"error: a bench is running";
    g_benchRunning = true;
    g_benchResult = L"running: 0 files parsed";
    StartJob([rest, bodies] { Bench(rest, bodies); }, [] {
      std::lock_guard l(g_benchMu);
      g_benchRunning = false;
      g_benchResult = L"no memory";
    });
    return L"started";
  }
  if (op == L"check" || op == L"dump") {
    wstring path = rest, outPath;
    if (op == L"dump") {
      // dump <file> <out>: the paths are separated by " > " so that both may hold spaces
      size_t gt = rest.find(L" > ");
      if (gt == wstring::npos) return L"error: dump <file> > <out> [bodies]";
      path = Trim(rest.substr(0, gt)), outPath = Trim(rest.substr(gt + 3));
    }
    const Frontend* fe = FrontendFor(LangForPath(path));
    if (!fe) return L"error: no front end for this file";
    string text;
    if (!ReadText(path, text)) return L"error: cannot read the file as text";
    if (op == L"dump") {
      Checked p = ParseOne(fe, path, text, bodies);
      string d = Dump(p.unit, text);
      if (!p.problems.empty()) d += "INVALID:\n" + p.problems;
      if (!WriteAtomic(outPath, d)) return L"error: cannot write " + outPath;
      return (p.problems.empty() ? L"ok " : L"invalid ") + Counts(p.unit) + Format(L" ms=%.2f", p.ms);
    }
    Checked a = ParseOne(fe, path, text, false), b = ParseOne(fe, path, text, true);
    wstring s = (a.problems.empty() && b.problems.empty() ? L"ok" : L"invalid");
    s += Format(L" bytes=%d\n  stub:   ", (int)text.size()) + Counts(a.unit) + Format(L" ms=%.2f", a.ms);
    s += L"\n  bodies: " + Counts(b.unit) + Format(L" ms=%.2f", b.ms);
    if (!a.problems.empty()) s += L"\n  stub problems:\n" + Widen(a.problems);
    if (!b.problems.empty()) s += L"\n  bodies problems:\n" + Widen(b.problems);
    return s;
  }
  return L"error: lang frontends | check <file> | dump <file> > <out> [bodies] | bench <dir> [bodies] | benchresult | "
         L"ws ...";
}

}  // namespace lang
