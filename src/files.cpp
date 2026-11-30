#include "files.h"

#include "proc.h"

namespace fileindex {
std::function<void()> onReady;
static std::mutex s_mu;
static std::shared_ptr<const List> s_list = std::make_shared<List>();
static std::atomic<int> s_gen{0};
static std::atomic<bool> s_building{false};

bool IsSkippedDir(const wstring& n) {
  static const wchar_t* skip[] = {L".git", L"node_modules", L".svn", L".hg", L"__pycache__", L".vs", L".idea",
                                  L".cache", L".venv", L".mypy_cache", L".pytest_cache", L".gradle", L".next"};
  for (auto* s : skip)
    if (IEq(n, s)) return true;
  return false;
}

void Walk(const wstring& root, List& out, size_t limit, const std::atomic<bool>* cancel) {
  std::vector<wstring> stack{L""};
  while (!stack.empty() && out.size() < limit) {
    if (cancel && *cancel) return;
    wstring rel = std::move(stack.back());
    stack.pop_back();
    wstring dir = rel.empty() ? root : PathJoin(root, rel);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) continue;
    do {
      const wchar_t* n = fd.cFileName;
      if (n[0] == L'.' && (n[1] == 0 || (n[1] == L'.' && n[2] == 0))) continue;
      wstring r = rel.empty() ? wstring(n) : rel + L"\\" + n;
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && !IsSkippedDir(n)) stack.push_back(r);
      } else {
        out.push_back(std::move(r));
      }
    } while (FindNextFileW(h, &fd) && out.size() < limit);
    FindClose(h);
  }
}

// Files of `dir` (prefixed with `prefix`): git ls-files when it is a repository, a plain walk otherwise.
// Nested repositories show up as a single "sub/" entry in the outer listing and are expanded recursively.
static void Collect(const wstring& dir, const wstring& prefix, List& out, int depth) {
  ProcResult r = Git(dir, L"ls-files -co --exclude-standard -z");
  if (!r.ok()) {
    List sub;
    Walk(dir, sub, 300000);
    for (auto& p : sub) out.push_back(prefix + p);
    return;
  }
  const string& o = r.out;
  size_t s = 0;
  while (s < o.size()) {
    size_t e = o.find('\0', s);
    if (e == string::npos) e = o.size();
    if (e > s) {
      wstring p = Widen(std::string_view(o).substr(s, e - s));
      std::replace(p.begin(), p.end(), L'/', L'\\');
      if (p.back() == L'\\') {
        p.pop_back();
        if (depth < 4) Collect(PathJoin(dir, p), prefix + p + L"\\", out, depth + 1);
      } else out.push_back(prefix + p);
    }
    s = e + 1;
  }
  // ls-files lists deleted-but-tracked files too; cheap enough to keep, the opener checks existence.
}

void Rebuild(const wstring& root) {
  int gen = ++s_gen;
  if (root.empty()) {
    std::lock_guard l(s_mu);
    s_list = std::make_shared<List>();
    return;
  }
  s_building = true;
  std::thread([root, gen] {
    auto list = std::make_shared<List>();
    Collect(root, L"", *list, 0);
    if (gen != s_gen) return;
    {
      std::lock_guard l(s_mu);
      s_list = list;
    }
    s_building = false;
    RunOnUI([] {
      if (onReady) onReady();
    });
  }).detach();
}

std::shared_ptr<const List> Get() {
  std::lock_guard l(s_mu);
  return s_list;
}

bool Building() { return s_building; }
}  // namespace fileindex
