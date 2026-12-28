// Where the compilers and SDKs of this machine keep their headers (see toolchain.h).
#pragma optimize("s", on)
#include "toolchain.h"

#include "../ts/modules.h"
#include "project_table.h"

#include <array>

namespace lang::cpp::proj {
namespace {
using Version = std::array<int, 4>;
Version VersionOf(std::wstring_view s) {
  Version v{};
  size_t k = 0;
  for (size_t i = 0; i < s.size() && k < 4; i++) {
    if (iswdigit(s[i])) v[k] = std::min(v[k], 100000000) * 10 + (s[i] - L'0');
    else if (s[i] == L'.') k++;
    else break;
  }
  return v;
}

struct Vc {
  wstring dir;  // ...\VC\Tools\MSVC\14.44.35207, or ...\VC of Visual Studio 2015 and before
  Version version;
};
struct Kit {
  wstring dir;  // ...\Windows Kits\10\Include\10.0.26100.0
  Version version;
};
struct Machine {
  std::vector<Vc> vcs;    // the newest first
  std::vector<Kit> kits;  // the newest first
};

wstring RegString(const wchar_t* key, const wchar_t* value, DWORD view) {
  wchar_t buf[1024];
  DWORD n = sizeof buf;
  if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ | view, nullptr, buf, &n)) return {};
  return NormPath(buf);
}

std::vector<wstring> Folders(const wstring& dir) {
  std::vector<wstring> out;
  ListDir(dir, [&](const WIN32_FIND_DATAW& d) {
    if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) out.push_back(d.cFileName);
    return out.size() < 1000;
  });
  return out;
}
wstring Env(const wchar_t* name) {
  wstring s(32767, 0);
  s.resize(GetEnvironmentVariableW(name, s.data(), (DWORD)s.size()));
  return s;
}

Machine Search() {
  Machine m;
  auto vc = [&](const wstring& dir, Version v) {
    for (auto& x : m.vcs)
      if (IEq(x.dir, dir)) return;
    m.vcs.push_back({dir, v});
  };
  auto installation = [&](const wstring& root) {
    if (root.size() < 4) return;
    const wstring tools = PathJoin(root, L"VC\\Tools\\MSVC");
    for (auto& n : Folders(tools))
      if (iswdigit(n[0]) && IsFile(PathJoin(tools, n + L"\\include\\vcruntime.h"))) vc(PathJoin(tools, n), VersionOf(n));
  };
  constexpr DWORD k32 = RRF_SUBKEY_WOW6432KEY, k64 = RRF_SUBKEY_WOW6464KEY;
  // the installer's record of every Visual Studio and Build Tools since 2017
  const wchar_t* const setup = L"SOFTWARE\\Microsoft\\VisualStudio\\Setup";
  for (const wstring& p : {PathJoin(Env(L"ProgramData"), L"Microsoft\\VisualStudio\\Packages"), RegString(setup, L"CachePath", k32),
                           RegString(setup, L"CachePath", k64)}) {
    if (p.empty()) continue;
    const wstring all = PathJoin(p, L"_Instances");
    for (auto& i : Folders(all))
      if (const ts::Json j = ts::Json::Load(PathJoin(PathJoin(all, i), L"state.json")); const ts::Json* d = j.Get("installationPath"))
        installation(NormPath(Widen(d->s)));
  }
  // older ones, and what some installations write
  for (const wchar_t* v : {L"18.0", L"17.0", L"16.0", L"15.0"}) installation(RegString(L"SOFTWARE\\Microsoft\\VisualStudio\\SxS\\VS7", v, k32));
  if (m.vcs.empty())  // where they go when nobody says otherwise
    for (const wchar_t* e : {L"ProgramFiles", L"ProgramFiles(x86)"}) {
      const wstring all = PathJoin(Env(e), L"Microsoft Visual Studio");
      for (auto& year : Folders(all))
        if (iswdigit(year[0]))
          for (auto& edition : Folders(PathJoin(all, year))) installation(PathJoin(PathJoin(all, year), edition));
    }
  for (const wchar_t* v : {L"14.0", L"12.0", L"11.0", L"10.0"})
    if (const wstring d = RegString(L"SOFTWARE\\Microsoft\\VisualStudio\\SxS\\VC7", v, k32); !d.empty() && IsFile(PathJoin(d, L"include\\vcruntime.h")))
      vc(d, VersionOf(v));
  std::sort(m.vcs.begin(), m.vcs.end(), [](auto& a, auto& b) { return a.version > b.version; });

  for (DWORD view : {k32, k64}) {
    const wstring root = RegString(L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots", L"KitsRoot10", view);
    if (root.empty()) continue;
    const wstring all = PathJoin(root, L"Include");
    for (auto& n : Folders(all)) {
      const wstring d = PathJoin(all, n);
      if (iswdigit(n[0]) && IsDir(PathJoin(d, L"ucrt")) && std::none_of(m.kits.begin(), m.kits.end(), [&](auto& k) { return IEq(k.dir, d); }))
        m.kits.push_back({d, VersionOf(n)});
    }
  }
  // (one whose installation is not complete has no um: after the ones that do)
  std::sort(m.kits.begin(), m.kits.end(), [](auto& a, auto& b) {
    const bool x = IsFile(PathJoin(a.dir, L"um\\windows.h")), y = IsFile(PathJoin(b.dir, L"um\\windows.h"));
    return x != y ? x : a.version > b.version;
  });
  return m;
}

std::mutex g_mu;
std::shared_ptr<const Machine> g_machine;
std::vector<std::pair<string, std::vector<wstring>>> g_answers;

struct List {
  std::vector<wstring> dirs;
  bool Add(const wstring& d) {
    if (!IsDir(d)) return false;
    for (auto& x : dirs)
      if (IEq(x, d)) return true;
    dirs.push_back(d);
    return true;
  }
};

void AddVc(List& l, const wstring& dir) {  // in the order of vcvars
  l.Add(PathJoin(dir, L"include"));
  if (!l.Add(PathJoin(dir, L"atlmfc\\include"))) l.Add(PathJoin(PathParent(dir), L"ATLMFC\\include"));
  l.Add(FullPath(PathJoin(dir, L"..\\..\\..\\Auxiliary\\VS\\include")));
}
void AddKit(List& l, const Machine& m, Version want) {
  const Kit* k = m.kits.empty() ? nullptr : &m.kits[0];
  if (want[2])
    for (auto& x : m.kits)
      if (x.version == want) k = &x;
  if (k)
    for (const wchar_t* d : {L"ucrt", L"um", L"shared", L"winrt", L"cppwinrt"}) l.Add(PathJoin(k->dir, d));
}
void AddNewest(List& l, const Machine& m, const wstring& toolset, Version sdk) {
  const Vc* vc = m.vcs.empty() ? nullptr : &m.vcs[0];
  int t = toolset.size() > 3 && toolset[0] == L'v' ? _wtoi(toolset.c_str() + 1) : 0;  // v143: 14.30 to 14.49
  if (t >= 140) {
    const int lo = t == 140 ? 0 : (t - 140) * 10, hi = t == 143 ? 49 : t == 145 ? 59 : lo + 9;
    for (auto& x : m.vcs)
      if (x.version[0] == 14 && x.version[1] >= (t == 145 ? 50 : lo) && x.version[1] <= hi) {
        vc = &x;
        break;
      }
  }
  if (vc) AddVc(l, vc->dir);
  AddKit(l, m, sdk);
}

wstring Newest(const wstring& dir) {  // the folder in it with the highest version for a name
  wstring best;
  for (auto& n : Folders(dir))
    if (iswdigit(n[0]) && (best.empty() || VersionOf(n) > VersionOf(best))) best = n;
  return best.empty() ? best : PathJoin(dir, best);
}

// gcc or clang by the folders beside its bin
bool AddGnu(List& l, const Machine& m, const wstring& exe, bool cxx) {
  const wstring base = PathParent(PathParent(exe));
  if (base.empty()) return false;
  wstring name = Lower(PathName(exe));
  if (name.ends_with(L".exe")) name.resize(name.size() - 4);
  const bool clang = name.find(L"clang") != name.npos;
  // the target: "arm-none-eabi-g++", else the one there is
  wstring target;
  const wstring libs = PathJoin(base, L"lib\\gcc");
  for (auto& t : Folders(libs))
    if (target.empty() || name.starts_with(Lower(t) + L"-")) target = t;
  if (target.empty())
    for (const wchar_t* t : {L"x86_64-w64-mingw32", L"i686-w64-mingw32", L"aarch64-w64-mingw32"})
      if (target.empty() && IsDir(PathJoin(base, t))) target = t;
  const wstring lib = target.empty() ? wstring() : Newest(PathJoin(libs, target));
  if (cxx) {
    if (clang) l.Add(PathJoin(base, L"include\\c++\\v1"));
    if (!lib.empty()) {
      const wstring version = PathName(lib);
      for (const wstring& d : {PathJoin(base, target + L"\\include\\c++\\" + version), PathJoin(base, L"include\\c++\\" + version),
                               PathJoin(lib, L"include\\c++"), PathJoin(base, L"include\\c++")}) {
        if (!IsFile(PathJoin(d, L"vector"))) continue;
        l.Add(d), l.Add(PathJoin(d, target)), l.Add(PathJoin(d, L"backward"));
        break;
      }
    }
  }
  if (clang) {
    if (const wstring r = Newest(PathJoin(base, L"lib\\clang")); !r.empty()) l.Add(PathJoin(r, L"include"));
  }
  if (!lib.empty() && !clang) l.Add(PathJoin(lib, L"include"));
  if (!lib.empty() && !clang) l.Add(PathJoin(lib, L"include-fixed"));
  bool libc = false;
  const wstring own = target.empty() ? wstring() : PathJoin(base, target);
  for (const wstring& d : {PathJoin(base, L"include"), own.empty() ? own : own + L"\\include", own.empty() ? own : own + L"\\libc\\usr\\include",
                           own.empty() ? own : own + L"\\sysroot\\usr\\include"})
    if (const bool c = !d.empty() && IsFile(PathJoin(d, L"stdio.h")); c || (!d.empty() && PathUnder(d, own))) l.Add(d), libc = libc || c;
  if (!libc && clang) AddNewest(l, m, {}, {}), libc = true;  // (clang on Windows uses Visual C++'s)
  return libc || !lib.empty();
}
}  // namespace

std::vector<wstring> SystemDirs(std::string_view compiler, bool cxx) {
  std::lock_guard lock(g_mu);
  const string key = string(cxx ? "+" : "c") + string(compiler);
  for (auto& a : g_answers)
    if (a.first == key) return a.second;
  if (!g_machine) g_machine = std::make_shared<Machine>(Search());
  const Machine& m = *g_machine;
  List l;

  wstring toolset, exe;
  Version sdk{};
  if (compiler.starts_with("vc:")) {
    const size_t c = compiler.find(':', 3);
    toolset = Widen(compiler.substr(3, c - 3));
    if (c != compiler.npos) sdk = VersionOf(Widen(compiler.substr(c + 1)));
  } else if (!compiler.empty()) {
    exe = NormPath(Widen(compiler));
    if (exe.size() > 2 && exe[1] != L':' && !exe.starts_with(L"\\\\")) {  // by name only: the one in PATH
      wchar_t buf[1024];
      const DWORD n = exe.find(L'\\') != exe.npos ? 0 : SearchPathW(nullptr, exe.c_str(), L".exe", 1024, buf, nullptr);
      exe = n && n < 1024 ? wstring(buf, n) : PathName(exe);
    } else if (!IsFile(exe) && IsFile(exe + L".exe")) {
      exe += L".exe";
    }
    wchar_t buf[1024];  // (CMake writes C:\PROGRA~1\...)
    if (const DWORD n = exe.find(L'~') == exe.npos ? 0 : GetLongPathNameW(exe.c_str(), buf, 1024); n && n < 1024) exe.assign(buf, n);
  }
  wstring name = Lower(PathName(exe));
  if (name.ends_with(L".exe")) name.resize(name.size() - 4);
  const bool gnu = !name.empty() && name != L"cl" && name != L"icl" && name != L"icx-cl";
  bool done = false;
  if (gnu && exe.find(L'\\') != exe.npos) {
    done = AddGnu(l, m, exe, cxx);
    if (!done) l.dirs.clear();
  }
  if (!done) {
    if (const wstring include = Env(L"INCLUDE"); !include.empty()) {
      for (auto& d : Split(include, L';'))
        if (const wstring t = Trim(d); !t.empty()) l.Add(FullPath(t));
      done = !l.dirs.empty();
    }
  }
  if (!done && name == L"cl") {  // ...\VC\Tools\MSVC\<version>\bin\Hostx64\x64\cl.exe
    wstring d = PathParent(exe);
    for (int i = 0; i < 4 && !d.empty() && !done; i++, d = PathParent(d))
      if (IsFile(PathJoin(d, L"include\\vcruntime.h"))) AddVc(l, d), AddKit(l, m, sdk), done = true;
  }
  if (!done) AddNewest(l, m, toolset, sdk);
  if (g_answers.size() > 64) g_answers.clear();
  g_answers.push_back({key, l.dirs});
  return l.dirs;
}

void DropToolchains() {
  std::lock_guard lock(g_mu);
  g_machine = nullptr;
  decltype(g_answers)().swap(g_answers);
}

}  // namespace lang::cpp::proj
