#include "context.h"

#include <shlwapi.h>

#include "languages.h"
#include "proc.h"
#include "textio.h"

namespace ctx {

// ---------------------------------------------------------------- code blocks
string NormalizeText(std::string_view body) {
  string text;
  text.reserve(body.size());
  for (size_t i = 0; i < body.size(); i++) {
    if (body[i] == '\r') {
      if (i + 1 < body.size() && body[i + 1] == '\n') continue;
      text += '\n';
    } else {
      text += body[i];
    }
  }
  while (!text.empty() && (text.back() == '\n' || text.back() == ' ' || text.back() == '\t')) text.pop_back();
  return text;
}

string CodeBlock(const string& header, const string& lang, const string& text) {
  size_t run = 0, longest = 0;
  for (char ch : text) {
    run = ch == '`' ? run + 1 : 0;
    longest = std::max(longest, run);
  }
  string fence(std::max<size_t>(3, longest + 1), '`');
  string out;
  out.reserve(text.size() + header.size() + lang.size() + 2 * fence.size() + 8);
  if (!header.empty()) out += "`" + header + "`\n";
  out += fence + lang + "\n" + text + "\n" + fence + "\n";
  return out;
}

string LangTag(const wstring& path, std::string_view firstLine) {
  const Lang* l = LangForPath(path, firstLine);
  return l && l != PlainLang() ? Narrow(l->id) : string();
}

wstring ClipboardText(std::string_view utf8) {
  wstring w = Widen(utf8), crlf;
  crlf.reserve(w.size() + w.size() / 16 + 4);
  for (wchar_t ch : w) {
    if (ch == L'\n') crlf += L'\r';
    crlf += ch;
  }
  return crlf;
}

// ---------------------------------------------------------------- sizes
uint64_t EstimateTokens(std::string_view s) {
  uint64_t ascii = 0, other = 0;
  for (unsigned char c : s) {
    if (c < 0x80) ascii++;
    else if ((c & 0xC0) != 0x80) other++;  // a lead byte: one character
  }
  return (ascii + 3) / 4 + other;
}

wstring TokenText(uint64_t t) {
  if (t < 10000) return Format(L"约 %llu tokens", t);
  return Format(L"约 %.1f 万 tokens", t / 10000.0);
}

wstring SizeText(uint64_t b) {
  if (b < 1024) return Format(L"%llu B", b);
  if (b < 10 * 1024) return Format(L"%.1f KB", b / 1024.0);
  if (b < 1024 * 1024) return Format(L"%.0f KB", b / 1024.0);
  return Format(L"%.1f MB", b / 1048576.0);
}

// ---------------------------------------------------------------- collecting files
bool IsHeavyDir(const wstring& name) {
  static const wchar_t* names[] = {L".git", L".hg", L".svn", L"node_modules", L"bower_components",
                                   L"__pycache__", L".venv", L"venv", L".vs", L".idea"};
  for (auto* n : names)
    if (IEq(name, n)) return true;
  return false;
}

static bool HasGitEntry(const wstring& dir) {
  return GetFileAttributesW(PathJoin(dir, L".git").c_str()) != INVALID_FILE_ATTRIBUTES;
}

wstring RepoTopOf(const wstring& path) {
  wstring p = path;
  while (!p.empty()) {
    if (HasGitEntry(p)) return p;
    wstring up = PathParent(p);
    if (up.empty() || IEq(up, p)) break;
    p = up;
  }
  return L"";
}

namespace {
// Walks `dir` without ignore files, skipping IsHeavyDir; folders holding a repository are listed by Git instead.
void Walk(const wstring& dir, size_t maxFiles, std::vector<wstring>& out, bool* truncated, const Cancelled& cancelled,
          int depth);

// `git ls-files` for `dir` inside the work tree `top`; false when Git is not usable here.
bool GitList(const wstring& dir, size_t maxFiles, std::vector<wstring>& out, bool* truncated, const Cancelled& cancelled,
             int depth) {
  ProcResult r = Git(dir, L"ls-files --cached --others --exclude-standard -z -- .");
  if (!r.ok()) return false;
  size_t start = 0;
  const string& s = r.out;
  while (start < s.size()) {
    if (cancelled && cancelled()) return true;
    size_t end = s.find('\0', start);
    if (end == string::npos) end = s.size();
    string rel(s, start, end - start);
    start = end + 1;
    if (rel.empty()) continue;
    wstring w = Widen(rel);
    std::replace(w.begin(), w.end(), L'/', L'\\');
    while (!w.empty() && w.back() == L'\\') w.pop_back();
    wstring full = PathJoin(dir, w);
    DWORD a = GetFileAttributesW(full.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) continue;  // in the index but deleted from the work tree
    if (a & FILE_ATTRIBUTE_DIRECTORY) {
      // a nested repository ("sub/") or a submodule: listed by its own rules
      if (depth < 16 && HasGitEntry(full) && !(a & FILE_ATTRIBUTE_REPARSE_POINT)) {
        if (!GitList(full, maxFiles, out, truncated, cancelled, depth + 1)) Walk(full, maxFiles, out, truncated, cancelled, depth + 1);
      }
      continue;
    }
    if (out.size() >= maxFiles) {
      if (truncated) *truncated = true;
      return true;
    }
    out.push_back(std::move(full));
  }
  return true;
}

void Walk(const wstring& dir, size_t maxFiles, std::vector<wstring>& out, bool* truncated, const Cancelled& cancelled,
          int depth) {
  std::vector<wstring> stack{dir};
  while (!stack.empty()) {
    if (cancelled && cancelled()) return;
    wstring d = std::move(stack.back());
    stack.pop_back();
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(PathJoin(d, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) continue;
    do {
      if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
      wstring full = PathJoin(d, fd.cFileName);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        if (IsHeavyDir(fd.cFileName) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        if (HasGitEntry(full) && depth < 16) {
          if (GitList(full, maxFiles, out, truncated, cancelled, depth + 1)) continue;
        }
        stack.push_back(std::move(full));
      } else {
        if (out.size() >= maxFiles) {
          if (truncated) *truncated = true;
          FindClose(h);
          return;
        }
        out.push_back(std::move(full));
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (truncated && *truncated) return;
  }
}
}  // namespace

std::vector<wstring> ListFiles(const wstring& dir, size_t maxFiles, bool* truncated, const Cancelled& cancelled) {
  std::vector<wstring> out;
  wstring top = RepoTopOf(dir);
  if (!top.empty() && GitList(dir, maxFiles, out, truncated, cancelled, 0)) {
    if (!out.empty() || IEq(top, dir)) return out;
    // nothing listed: walk it only when Git ignores the folder itself (it was asked for by name)
    if (!Git(PathParent(dir), L"check-ignore -q -- " + QuoteArg(PathName(dir))).ok()) return out;
  }
  // not a repository, Git unavailable, or a folder Git ignores as a whole: walk it
  out.clear();
  Walk(dir, maxFiles, out, truncated, cancelled, 0);
  return out;
}

void SortTreeOrder(std::vector<wstring>& paths) {
  struct Key {
    std::vector<wstring> parts;
    size_t index;
  };
  std::vector<Key> keys;
  keys.reserve(paths.size());
  for (size_t i = 0; i < paths.size(); i++) keys.push_back({Split(paths[i], L'\\'), i});
  std::sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) {
    size_t n = std::min(a.parts.size(), b.parts.size());
    for (size_t i = 0; i < n; i++) {
      bool aDir = i + 1 < a.parts.size(), bDir = i + 1 < b.parts.size();
      if (IEq(a.parts[i], b.parts[i])) {
        if (aDir == bDir) continue;
        return aDir;  // "x\..." (a folder) before a file named "x"
      }
      if (aDir != bDir) return aDir;  // folders before files
      int c = StrCmpLogicalW(a.parts[i].c_str(), b.parts[i].c_str());
      if (c) return c < 0;
      return a.parts[i] < b.parts[i];
    }
    return a.parts.size() < b.parts.size();
  });
  std::vector<wstring> sorted;
  sorted.reserve(paths.size());
  for (auto& k : keys) sorted.push_back(std::move(paths[k.index]));
  paths = std::move(sorted);
}

std::vector<wstring> ExpandSelection(const std::vector<wstring>& sel, size_t maxFiles, bool* truncated,
                                     const Cancelled& cancelled) {
  std::vector<wstring> all;
  for (auto& p : sel) {
    if (cancelled && cancelled()) break;
    DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) continue;
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
      all.push_back(NormPath(p));  // chosen by name: included even when ignored
      continue;
    }
    size_t room = maxFiles > all.size() ? maxFiles - all.size() : 0;
    bool t = false;
    for (auto& f : ListFiles(NormPath(p), room, &t, cancelled)) all.push_back(std::move(f));
    if (t && truncated) *truncated = true;
  }
  std::unordered_set<wstring> seen;
  std::vector<wstring> out;
  out.reserve(all.size());
  for (auto& f : all)
    if (seen.insert(Lower(f)).second) out.push_back(std::move(f));
  SortTreeOrder(out);
  return out;
}

// ---------------------------------------------------------------- Markdown
MdResult BuildMarkdown(const std::vector<wstring>& files, const wstring& root, const Limits& lim,
                       const Cancelled& cancelled) {
  MdResult r;
  for (size_t i = 0; i < files.size(); i++) {
    if (cancelled && cancelled()) break;
    const wstring& f = files[i];
    if (FileSize(f) > lim.perFile) {
      r.large++;
      continue;
    }
    string raw, utf8;
    if (!ReadAll(f, raw, lim.perFile + 1)) {
      r.unreadable++;
      continue;
    }
    if (raw.size() > lim.perFile) {  // grew since
      r.large++;
      continue;
    }
    if (!DecodeText(raw, utf8)) {
      r.binary++;
      continue;
    }
    string text = NormalizeText(utf8);
    if (text.empty()) {
      r.empty++;
      continue;
    }
    wstring rel = !root.empty() && PathUnder(f, root) && !IEq(f, root) ? PathRel(f, root) : f;
    std::replace(rel.begin(), rel.end(), L'\\', L'/');
    size_t eol = text.find('\n');
    string block = CodeBlock(Narrow(rel), LangTag(f, std::string_view(text).substr(0, std::min<size_t>(eol, 200))), text);
    size_t add = block.size() + (r.text.empty() ? 0 : 1);
    if (r.text.size() + add > lim.total) {
      r.overCap = (int)(files.size() - i);
      break;
    }
    if (!r.text.empty()) r.text += '\n';
    r.text += block;
    r.files++;
  }
  r.tokens = EstimateTokens(r.text);
  return r;
}

wstring MdSummary(const MdResult& r, const Limits& lim) {
  std::vector<wstring> why;
  if (r.binary) why.push_back(Format(L"%d 个二进制", r.binary));
  if (r.large) why.push_back(Format(L"%d 个超过 %s", r.large, SizeText(lim.perFile).c_str()));
  if (r.unreadable) why.push_back(Format(L"%d 个无法读取", r.unreadable));
  if (r.empty) why.push_back(Format(L"%d 个空文件", r.empty));
  wstring reasons;
  for (auto& w : why) reasons += (reasons.empty() ? L"" : L"，") + w;
  if (!r.files) {
    if (!r.Skipped()) return L"没有可复制的文件 (所选文件夹为空，或其中的文件都被 .gitignore 忽略)。";
    return Format(L"没有可复制的文本文件: 所选的 %d 个文件中 ", r.Skipped()) + reasons + L"。";
  }
  wstring s = Format(L"已复制 %d 个文件 (约 %s，%s)", r.files, SizeText(r.text.size()).c_str(), TokenText(r.tokens).c_str());
  if (r.Skipped()) s += Format(L" · 跳过 %d 个 (", r.Skipped()) + reasons + L")";
  if (r.overCap) s += Format(L" · 已达 %s 上限，另有 %d 个文件未复制", SizeText(lim.total).c_str(), r.overCap);
  if (r.listTruncated) s += L" · 文件过多，只处理了前一部分";
  return s;
}

// ---------------------------------------------------------------- tree
namespace {
struct TNode {
  wstring name;
  bool dir = false;
  std::vector<std::unique_ptr<TNode>> kids;
  std::unordered_map<wstring, TNode*> index;  // lower-case name -> kid
  TNode* Child(const wstring& name, bool dir) {
    wstring key = Lower(name) + (dir ? L"/" : L"");
    auto it = index.find(key);
    if (it != index.end()) return it->second;
    auto k = std::make_unique<TNode>();
    k->name = name;
    k->dir = dir;
    TNode* p = k.get();
    kids.push_back(std::move(k));
    index[key] = p;
    return p;
  }
  void Sort() {
    std::sort(kids.begin(), kids.end(), [](const auto& a, const auto& b) {
      if (a->dir != b->dir) return a->dir;
      int c = StrCmpLogicalW(a->name.c_str(), b->name.c_str());
      return c ? c < 0 : a->name < b->name;
    });
    for (auto& k : kids)
      if (k->dir) k->Sort();
  }
};

void Emit(const TNode& n, const string& prefix, size_t maxEntries, TreeResult& r) {
  for (size_t i = 0; i < n.kids.size(); i++) {
    if (r.shown >= (int)maxEntries) return;
    const TNode& k = *n.kids[i];
    bool last = i + 1 == n.kids.size();
    r.text += "\n" + prefix + (last ? "└── " : "├── ") + Narrow(k.name) + (k.dir ? "/" : "");
    r.shown++;
    if (k.dir) Emit(k, prefix + (last ? "    " : "│   "), maxEntries, r);
  }
}
}  // namespace

TreeResult BuildTree(const wstring& dir, size_t maxEntries, const Cancelled& cancelled) {
  TreeResult r;
  wstring top = NormPath(dir);
  auto files = ListFiles(top, 200000, &r.listTruncated, cancelled);
  TNode root;
  for (auto& f : files) {
    if (cancelled && cancelled()) return r;
    if (!PathUnder(f, top) || IEq(f, top)) continue;
    auto parts = Split(PathRel(f, top), L'\\');
    TNode* n = &root;
    for (size_t i = 0; i < parts.size(); i++) {
      if (parts[i].empty()) continue;
      bool dir = i + 1 < parts.size();
      n = n->Child(parts[i], dir);
    }
  }
  // count entries
  std::function<int(const TNode&)> count = [&](const TNode& n) {
    int c = (int)n.kids.size();
    for (auto& k : n.kids)
      if (k->dir) c += count(*k);
    return c;
  };
  root.Sort();
  int total = count(root);
  wstring name = PathName(top);
  if (name.empty()) name = top;
  r.text = Narrow(name) + "/";
  Emit(root, "", maxEntries, r);
  r.omitted = total - r.shown;
  if (r.omitted > 0) r.text += "\n" + Narrow(Format(L"… 另有 %d 项", r.omitted));
  return r;
}

}  // namespace ctx
