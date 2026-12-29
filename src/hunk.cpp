#include "hunk.h"

#include "linediff.h"
#include "proc.h"
#include "textio.h"

namespace hunk {
using SV = std::string_view;

constexpr size_t kMaxBytes = 64u << 20;  // what the comparison reads at most

Lines SplitRaw(const string& raw) {
  Lines L;
  SV s(raw);
  if (s.size() >= 3 && memcmp(s.data(), "\xEF\xBB\xBF", 3) == 0) {
    L.bom.assign(s.data(), 3);
    s.remove_prefix(3);
  }
  size_t p = 0;
  while (p < s.size()) {
    size_t e = s.find('\n', p);
    size_t end = e == SV::npos ? s.size() : e + 1;
    L.v.push_back(s.substr(p, end - p));
    p = end;
  }
  return L;
}

int LineCount(SV text) {
  if (text.empty()) return 0;
  int n = (int)std::count(text.begin(), text.end(), '\n');
  return text.back() == '\n' ? n : n + 1;
}

// A line without its line break ("\n" or "\r\n"); `term` receives the break.
static SV Body(SV l, SV* term = nullptr) {
  SV b = l;
  if (!b.empty() && b.back() == '\n') {
    b.remove_suffix(1);
    if (!b.empty() && b.back() == '\r') b.remove_suffix(1);
  }
  if (term) *term = l.substr(b.size());
  return b;
}

// Line ending used by the terminated lines outside [skip0, skip1): 1 LF, 2 CRLF, 0 none, -1 mixed.
static int EolStyle(const std::vector<SV>& v, int skip0, int skip1) {
  int st = 0;
  for (int i = 0; i < (int)v.size(); i++) {
    if (i >= skip0 && i < skip1) continue;
    SV l = v[i];
    if (l.empty() || l.back() != '\n') continue;
    int s = l.size() >= 2 && l[l.size() - 2] == '\r' ? 2 : 1;
    if (st && st != s) return -1;
    st = s;
  }
  return st;
}

bool Splice(const Lines& T, int t0, int t1, const Lines& S, int s0, int s1, string& out,
            const std::function<bool(SV, string&)>& conv) {
  out.clear();
  if (t0 < 0 || t1 < t0 || t1 > (int)T.v.size() || s0 < 0 || s1 < s0 || s1 > (int)S.v.size()) return false;
  int tS = EolStyle(T.v, t0, t1), sS = EolStyle(S.v, s0, s1);
  int norm = tS > 0 ? tS : tS == 0 ? sS : -1;  // ending of inserted lines; <= 0 keeps theirs
  const char* join = norm == 2 || (norm <= 0 && (tS == 2 || sS == 2)) ? "\r\n" : "\n";
  // the BOM belongs to the file being changed; a file that had no lines takes the source's
  out = T.v.empty() ? S.bom : T.bom;
  size_t base = out.size();
  auto put = [&](SV line) {
    if (out.size() > base && out.back() != '\n') out += join;  // a former last line without a line break
    out.append(line);
  };
  for (int i = 0; i < t0; i++) put(T.v[i]);
  string line;
  for (int i = s0; i < s1; i++) {
    SV term;
    SV body = Body(S.v[i], &term);
    if (conv) {
      if (!conv(body, line)) return false;
    } else {
      line.assign(body);
    }
    if (!term.empty()) line += norm == 2 ? SV("\r\n") : norm == 1 ? SV("\n") : term;
    put(line);
  }
  for (int i = t1; i < (int)T.v.size(); i++) put(T.v[i]);
  return true;
}

// EolStyle over the lines not marked in `skip`.
static int EolStyleOutside(const std::vector<SV>& v, const std::vector<char>& skip) {
  int st = 0;
  for (int i = 0; i < (int)v.size(); i++) {
    if (skip[i]) continue;
    SV l = v[i];
    if (l.empty() || l.back() != '\n') continue;
    int s = l.size() >= 2 && l[l.size() - 2] == '\r' ? 2 : 1;
    if (st && st != s) return -1;
    st = s;
  }
  return st;
}

bool SpliceRows(const Lines& T, const Lines& S, const std::vector<Block>& blocks, bool forward, string& out,
                const std::function<bool(SV, string&)>& conv) {
  out.clear();
  int nT = (int)T.v.size(), nS = (int)S.v.size();
  std::vector<char> skipT(nT, 0), skipS(nS, 0);
  int endT = 0, endS = 0;
  for (auto& b : blocks) {
    int t0 = forward ? b.a0 : b.b0, t1 = forward ? b.a1 : b.b1, s0 = forward ? b.b0 : b.a0, s1 = forward ? b.b1 : b.a1;
    if (t0 < endT || t1 < t0 || t1 > nT || s0 < endS || s1 < s0 || s1 > nS) return false;
    // every line of both ranges exactly once, in order
    int nt = t0, ns = s0;
    for (auto& r : b.rows) {
      int t = forward ? r.l : r.r, s = forward ? r.r : r.l;
      if (t < 0 && s < 0) return false;
      if (t >= 0 && t != nt++) return false;
      if (s >= 0 && s != ns++) return false;
    }
    if (nt != t1 || ns != s1) return false;
    for (int i = t0; i < t1; i++) skipT[i] = 1;
    for (int i = s0; i < s1; i++) skipS[i] = 1;
    endT = t1, endS = s1;
  }
  int tS = EolStyleOutside(T.v, skipT), sS = EolStyleOutside(S.v, skipS);
  int norm = tS > 0 ? tS : tS == 0 ? sS : -1;  // ending of inserted lines; <= 0 keeps theirs
  const char* join = norm == 2 || (norm <= 0 && (tS == 2 || sS == 2)) ? "\r\n" : "\n";
  out = T.v.empty() ? S.bom : T.bom;
  size_t base = out.size();
  auto put = [&](SV line) {
    if (out.size() > base && out.back() != '\n') out += join;  // a former last line without a line break
    out.append(line);
  };
  string line;
  auto take = [&](int i) {  // a source line, converted, with the target's line ending
    SV term;
    SV body = Body(S.v[i], &term);
    if (conv) {
      if (!conv(body, line)) return false;
    } else {
      line.assign(body);
    }
    if (!term.empty()) line += norm == 2 ? SV("\r\n") : norm == 1 ? SV("\n") : term;
    put(line);
    return true;
  };
  std::vector<int> keepOld, takeNew;  // the current run of rows that keep their old line and/or take the new one
  // the old side's lines first, then the new side's (as the comparison lists a replaced block)
  auto flush = [&] {
    if (forward)
      for (int t : keepOld) put(T.v[t]);
    for (int s : takeNew)
      if (!take(s)) return false;
    if (!forward)
      for (int t : keepOld) put(T.v[t]);
    keepOld.clear(), takeNew.clear();
    return true;
  };
  int ti = 0;
  for (auto& b : blocks) {
    int t0 = forward ? b.a0 : b.b0, t1 = forward ? b.a1 : b.b1;
    while (ti < t0) put(T.v[ti++]);
    for (auto& r : b.rows) {
      int t = forward ? r.l : r.r, s = forward ? r.r : r.l;
      bool drop = forward ? r.selL : r.selR, pick = forward ? r.selR : r.selL;
      if (t >= 0 && s >= 0) {
        if (drop && pick) {  // replaced: the new line where the old one was
          if (!flush() || !take(s)) return false;
          continue;
        }
        if (!drop) keepOld.push_back(t);
        if (pick) takeNew.push_back(s);
      } else if (t >= 0) {  // a line only the target has
        if (!flush()) return false;
        if (!drop) put(T.v[t]);
      } else {  // a line only the source has
        if (!flush()) return false;
        if (pick && !take(s)) return false;
      }
    }
    if (!flush()) return false;
    ti = t1;
  }
  while (ti < nT) put(T.v[ti++]);
  return true;
}

bool AllPicked(const std::vector<Block>& blocks) {
  for (auto& b : blocks)
    for (auto& r : b.rows)
      if ((r.l >= 0 && !r.selL) || (r.r >= 0 && !r.selR)) return false;
  return true;
}

std::vector<SV> TextLines(SV s) {
  if (s.empty()) return {};
  auto v = linediff::SplitLines(s);
  if (s.back() == '\n' && v.size() > 1) v.pop_back();
  return v;
}

std::vector<Block> PickEditorLines(const std::vector<linediff::Hunk>& hunks, int lineCount, int first, int last,
                                   bool whole) {
  std::vector<Block> out;
  auto in = [&](int line) { return line >= first && line <= last; };
  for (auto& h : hunks) {
    Block b{h.a0, h.a1, h.b0, h.b1, {}};
    int n = h.a1 - h.a0, m = h.b1 - h.b0, pairs = std::min(n, m);
    bool any = false;
    if (m == 0) {
      bool on = in(std::clamp(h.b0, 0, std::max(0, lineCount - 1)));
      for (int i = 0; i < n; i++) b.rows.push_back({h.a0 + i, -1, on, false});
      any = on;
    } else {
      bool lastOn = in(h.b1 - 1);
      for (int i = 0; i < std::max(n, m); i++) {
        LineRow r;
        r.l = i < n ? h.a0 + i : -1;
        r.r = i < m ? h.b0 + i : -1;
        bool on = r.r >= 0 ? in(r.r) : lastOn;
        r.selL = r.l >= 0 && on;
        r.selR = r.r >= 0 && on;
        any = any || on;
        b.rows.push_back(r);
      }
    }
    if (!any) continue;
    if (whole)
      for (auto& r : b.rows) r.selL = r.l >= 0, r.selR = r.r >= 0;
    out.push_back(std::move(b));
  }
  return out;
}

// ---------------------------------------------------------------- git
namespace {
struct Entry {
  int count = 0;  // records for the path (more than one: unmerged)
  wstring mode, sha;
  int stage = 0;
  string raw;  // the whole ls-files output, to notice any change
};

struct Ctx {
  const Request& q;
  wstring rel;  // relative to the repository root, '/' separated
  wstring qrel;
  wstring from;  // the path of the old side: rel, or the old name of a renamed file
  Result res;
  explicit Ctx(const Request& r) : q(r) {
    rel = PathRel(q.path, q.top);
    std::replace(rel.begin(), rel.end(), L'\\', L'/');
    qrel = QuoteArg(rel);
    from = q.from.empty() ? rel : PathRel(q.from, q.top);
    std::replace(from.begin(), from.end(), L'\\', L'/');
  }
  // pathspecs are literal: a file named "a[1].txt" must not match anything else
  ProcResult Run(const wstring& args, const string* input = nullptr) {
    return Git(q.top, L"--literal-pathspecs " + args, input);
  }
  static wstring Err(const ProcResult& r) {
    wstring e = Trim(Widen(r.err.empty() ? r.out : r.err));
    if (e.size() > 400) e = e.substr(0, 400) + L"...";
    return e;
  }
  Result& Fail(const wstring& msg) {
    res.status = Result::Failed;
    res.message = msg;
    return res;
  }
  Result& Stale() {
    res.status = Result::Stale;
    res.message = L"文件或暂存区在显示差异之后已被更改，未执行任何操作。差异已刷新，请重新检查后再试。";
    return res;
  }
  Result& Done() {
    res.status = Result::Ok;
    return res;
  }
  bool IndexEntry(Entry& e, wstring& err) { return IndexEntry(e, err, rel); }
  bool IndexEntry(Entry& e, wstring& err, const wstring& path) {
    e = {};
    ProcResult r = Run(L"ls-files -s -z -- " + QuoteArg(path));
    if (!r.ok()) {
      err = L"git ls-files 失败: " + Err(r);
      return false;
    }
    e.raw = r.out;
    string want = Narrow(path);
    size_t p = 0;
    while (p < r.out.size()) {
      size_t z = r.out.find('\0', p);
      if (z == string::npos) z = r.out.size();
      string rec = r.out.substr(p, z - p);
      p = z + 1;
      // "<mode> <sha> <stage>\t<path>"
      size_t tab = rec.find('\t');
      if (tab == string::npos || rec.substr(tab + 1) != want) continue;
      auto f = Split(Widen(rec.substr(0, tab)), L' ');
      if (f.size() < 3) continue;
      if (e.count++ == 0) e.mode = f[0], e.sha = f[1], e.stage = _wtoi(f[2].c_str());
    }
    return true;
  }
  // HEAD's entry of the old side; false when there is none (new file, or no commit yet)
  bool HeadEntry(wstring& mode, wstring& sha) {
    ProcResult r = Run(L"ls-tree -z HEAD -- " + QuoteArg(from));
    if (!r.ok()) return false;
    string want = Narrow(from);
    size_t p = 0;
    while (p < r.out.size()) {
      size_t z = r.out.find('\0', p);
      if (z == string::npos) z = r.out.size();
      string rec = r.out.substr(p, z - p);
      p = z + 1;
      size_t tab = rec.find('\t');  // "<mode> <type> <sha>\t<path>"
      if (tab == string::npos || rec.substr(tab + 1) != want) continue;
      auto f = Split(Widen(rec.substr(0, tab)), L' ');
      if (f.size() < 3 || f[1] != L"blob") return false;
      mode = f[0], sha = f[2];
      return true;
    }
    return false;
  }
  bool Blob(const wstring& sha, string& out, wstring& err) {
    ProcResult r = Run(L"cat-file blob " + sha);
    if (!r.ok()) {
      err = L"git cat-file 失败: " + Err(r);
      return false;
    }
    out = std::move(r.out);
    return true;
  }
  bool Hash(const string& data, bool filters, wstring& sha, wstring& err) {
    ProcResult r = Run(filters ? L"hash-object -w --stdin " + QuoteArg(L"--path=" + rel) : wstring(L"hash-object -w --no-filters --stdin"),
                       &data);
    sha = Trim(Widen(r.out));
    if (!r.ok() || sha.size() < 40) {
      err = L"git hash-object 失败: " + Err(r);
      return false;
    }
    return true;
  }
  // Runs an index update after checking that the index entry is still the one the content was computed from.
  // Retries briefly while another git process (a status refresh) holds index.lock.
  Result& UpdateIndex(const Entry& before, const wstring& args) {
    Entry now;
    wstring err;
    if (!IndexEntry(now, err)) return Fail(err);
    if (now.raw != before.raw) return Stale();
    ProcResult r;
    for (int i = 0; i < 8; i++) {
      r = Run(args);
      if (r.ok() || r.err.find("index.lock") == string::npos) break;
      Sleep(120);
    }
    if (!r.ok()) return Fail(L"无法更新暂存区: " + Err(r));
    return Done();
  }
};

bool Regular(const wstring& mode) { return mode == L"100644" || mode == L"100755"; }

// raw bytes still decode to the text the diff showed
bool Matches(const string& raw, const string& shown, const Request& q) {
  if (raw.size() > kMaxBytes) return false;
  if (q.fmt) return ToUtf8(raw.data(), raw.size(), *q.fmt) == shown;
  string u;
  return DecodeText(raw, u) && u == shown;
}

bool Utf16(const string& raw) {
  size_t bom;
  Enc e = DetectBom(raw.data(), raw.size(), &bom);
  return e == Enc::UTF16LE || e == Enc::UTF16BE;
}

// The same lines apart from their line breaks (a conversion git applies on the way in or out).
bool SameLines(const Lines& a, const Lines& b) {
  if (a.v.size() != b.v.size()) return false;
  for (size_t i = 0; i < a.v.size(); i++)
    if (Body(a.v[i]) != Body(b.v[i])) return false;
  return true;
}

bool AsciiOnly(SV s) {
  for (unsigned char c : s)
    if (c >= 0x80) return false;
  return true;
}

// encodings that store text the same way byte for byte: UTF-8 with or without BOM, or one ANSI code page
UINT Family(const TextFormat& f) { return f.enc == Enc::UTF8 || f.enc == Enc::UTF8BOM ? CP_UTF8 : f.cp; }

const wchar_t* kStructure = L"无法按块操作：文件的行结构与显示的差异不一致（可能是不支持的编码）。";
const wchar_t* kFiltered = L"此文件经过 Git 过滤器转换（例如 Git LFS 或自定义 filter），无法按块操作。";
const wchar_t* kUtf16 = L"不支持对 UTF-16 编码的文件按块操作。";
const wchar_t* kConflict = L"此文件有未解决的合并冲突，请先解决冲突。";
const wchar_t* kSpecial = L"只能对普通文件按块操作（符号链接和子模块不支持）。";
}  // namespace

static Result StageOp(Ctx& c) {
  const Request& q = c.q;
  Entry e;
  wstring err;
  if (!c.IndexEntry(e, err)) return c.Fail(err);
  if (e.count > 1 || e.stage != 0) return c.Fail(kConflict);
  bool exists = IsFile(q.path);
  // only some lines: the whole-file cases below (untracked, deleted) then build an entry from the picked lines
  bool partial = !q.lines.empty() && !AllPicked(q.lines);
  // renamed in the working tree (a new name git was told of with add -N): the old side is the old name's entry; the
  // result goes to the new name
  Entry old = e;
  if (!q.from.empty()) {
    if (!c.IndexEntry(old, err, c.from)) return c.Fail(err);
    if (old.count != 1 || !e.count || !exists) return c.Stale();
  }
  if (e.count == 0) {
    // not in the index (untracked): its only change block is the whole file
    if (!q.left.empty() || !exists) return c.Stale();
    string W;
    if (!ReadAll(q.path, W, kMaxBytes + 1) || !Matches(W, q.right, q)) return c.Stale();
    if (!partial) {
      ProcResult r = c.Run(L"add -- " + c.qrel);
      if (!r.ok()) return c.Fail(L"git add 失败: " + Ctx::Err(r));
      return c.Done();
    }
  }
  string I;
  if (e.count) {
    if (!Regular(old.mode)) return c.Fail(kSpecial);
    if (!c.Blob(old.sha, I, err)) return c.Fail(err);
    if (Utf16(I)) return c.Fail(kUtf16);
    if (!Matches(I, q.left, q)) return c.Stale();
  }
  if (!exists) {
    // deleted from the working tree: the only change block is the whole file; staging it stages the deletion
    if (!q.right.empty()) return c.Stale();
    if (!partial) return c.UpdateIndex(e, L"update-index --remove -- " + c.qrel);
  }
  string W;
  if (exists) {
    if (!ReadAll(q.path, W, kMaxBytes + 1)) return c.Fail(L"无法读取文件: " + q.path);
    if (Utf16(W)) return c.Fail(kUtf16);
    if (!Matches(W, q.right, q)) return c.Stale();
  }
  Lines li = SplitRaw(I), lw = SplitRaw(W);
  if ((int)li.v.size() != LineCount(q.left) || (int)lw.v.size() != LineCount(q.right)) return c.Fail(kStructure);
  // the working file as git stores it (autocrlf, eol / text attributes, clean filters)
  string C;
  if (exists) {
    wstring shaClean;
    if (!c.Hash(W, true, shaClean, err)) return c.Fail(err);
    if (!c.Blob(shaClean, C, err)) return c.Fail(err);
  }
  Lines lc = SplitRaw(C);
  if (!SameLines(lc, lw)) return c.Fail(kFiltered);
  string N;
  bool ok = q.lines.empty() ? Splice(li, q.a0, q.a1, lc, q.b0, q.b1, N) : SpliceRows(li, lc, q.lines, true, N);
  if (!ok) return c.Fail(kStructure);
  wstring sha;
  if (!c.Hash(N, false, sha, err)) return c.Fail(err);
  // a new entry (part of an untracked file) is a regular file
  wstring mode = e.count ? old.mode : wstring(L"100644");
  return c.UpdateIndex(e, L"update-index --add --cacheinfo " + QuoteArg(mode + L"," + sha + L"," + c.rel));
}

static Result UnstageOp(Ctx& c) {
  const Request& q = c.q;
  Entry e;
  wstring err;
  if (!c.IndexEntry(e, err)) return c.Fail(err);
  if (e.count > 1 || e.stage != 0) return c.Fail(kConflict);
  wstring hmode, hsha;
  bool inHead = c.HeadEntry(hmode, hsha);
  string H, I;
  if (inHead && !c.Blob(hsha, H, err)) return c.Fail(err);
  if (e.count && !c.Blob(e.sha, I, err)) return c.Fail(err);
  if (Utf16(H) || Utf16(I)) return c.Fail(kUtf16);
  if (!Matches(H, q.left, q) || !Matches(I, q.right, q)) return c.Stale();
  // only some lines: the whole-file cases below (added, deleted) then keep an entry with the other lines
  bool partial = !q.lines.empty() && !AllPicked(q.lines);
  if (!inHead) {
    // a newly added file: its only change block is the whole file; unstaging it makes the file untracked again
    if (!e.count) return c.Stale();
    if (!partial) return c.UpdateIndex(e, L"update-index --force-remove -- " + c.qrel);
  }
  if (inHead && !Regular(hmode)) return c.Fail(kSpecial);
  if (!e.count && !partial) {
    // deleted in the index: the only change block is the whole file; unstaging it brings HEAD's entry back
    return c.UpdateIndex(e, L"update-index --add --cacheinfo " + QuoteArg(hmode + L"," + hsha + L"," + c.rel));
  }
  if (e.count && !Regular(e.mode)) return c.Fail(kSpecial);
  Lines lh = SplitRaw(H), li = SplitRaw(I);
  if ((int)lh.v.size() != LineCount(q.left) || (int)li.v.size() != LineCount(q.right)) return c.Fail(kStructure);
  string N;
  bool ok = q.lines.empty() ? Splice(li, q.b0, q.b1, lh, q.a0, q.a1, N) : SpliceRows(li, lh, q.lines, false, N);
  if (!ok) return c.Fail(kStructure);
  wstring sha = hsha;
  if ((!inHead || N != H) && !c.Hash(N, false, sha, err)) return c.Fail(err);
  wstring mode = e.count ? e.mode : hmode;
  return c.UpdateIndex(e, L"update-index --add --cacheinfo " + QuoteArg(mode + L"," + sha + L"," + c.rel));
}

static Result DiscardOp(Ctx& c) {
  const Request& q = c.q;
  Entry e;
  wstring err;
  if (!c.IndexEntry(e, err)) return c.Fail(err);
  if (e.count > 1 || e.stage != 0) return c.Fail(kConflict);
  if (e.count == 0) return c.Fail(L"未跟踪的文件在暂存区中没有可还原的版本。");
  Entry old = e;  // (of a file renamed in the working tree: the old name's)
  if (!q.from.empty()) {
    if (!c.IndexEntry(old, err, c.from)) return c.Fail(err);
    if (old.count != 1 || !IsFile(q.path)) return c.Stale();
  }
  if (!Regular(old.mode)) return c.Fail(kSpecial);
  string I;
  if (!c.Blob(old.sha, I, err)) return c.Fail(err);
  if (Utf16(I)) return c.Fail(kUtf16);
  if (!Matches(I, q.left, q)) return c.Stale();
  if (!IsFile(q.path)) {
    // deleted from the working tree: the only change block is the whole file; discarding it restores the file
    if (!q.right.empty()) return c.Stale();
    if (!q.lines.empty() && !AllPicked(q.lines))
      return c.Fail(L"此文件已从工作区删除，只能整体还原（丢弃整个更改块）。");
    Entry now;
    if (!c.IndexEntry(now, err)) return c.Fail(err);
    if (now.raw != e.raw || IsFile(q.path)) return c.Stale();
    ProcResult r = c.Run(L"checkout -q -- " + c.qrel);
    if (!r.ok()) return c.Fail(L"无法还原文件: " + Ctx::Err(r));
    return c.Done();
  }
  string W;
  if (!ReadAll(q.path, W, kMaxBytes + 1)) return c.Fail(L"无法读取文件: " + q.path);
  if (Utf16(W)) return c.Fail(kUtf16);
  if (!Matches(W, q.right, q)) return c.Stale();
  Lines li = SplitRaw(I), lw = SplitRaw(W);
  if ((int)li.v.size() != LineCount(q.left) || (int)lw.v.size() != LineCount(q.right)) return c.Fail(kStructure);
  // the index version as a checkout would write it (autocrlf, eol attributes, smudge filters)
  ProcResult s = c.Run(L"cat-file --filters " + QuoteArg(L"--path=" + c.rel) + L" " + old.sha);
  if (!s.ok()) return c.Fail(L"git cat-file 失败: " + Ctx::Err(s));
  string S = std::move(s.out);
  Lines ls = SplitRaw(S);
  if (!SameLines(ls, li)) return c.Fail(kFiltered);
  // Restored lines are copied byte for byte when both versions store text the same way (or the lines are plain
  // ASCII); otherwise they are converted to the working file's encoding, which is never changed.
  TextFormat fw = DetectFormat(W.data(), W.size(), false), fs = DetectFormat(S.data(), S.size(), false);
  bool ascii = true;
  if (q.lines.empty())
    for (int i = q.a0; i < q.a1 && i < (int)ls.v.size(); i++) ascii = ascii && AsciiOnly(ls.v[i]);
  for (auto& b : q.lines)  // the lines put back
    for (auto& r : b.rows)
      if (r.selL && r.l >= 0 && r.l < (int)ls.v.size()) ascii = ascii && AsciiOnly(ls.v[r.l]);
  bool neutral = lw.bom.empty() && AsciiOnly(W);  // a plain ASCII file takes the bytes as git has them
  std::function<bool(SV, string&)> conv;
  if (!ascii && !neutral && Family(fw) != Family(fs)) {
    TextFormat from = fs, to = fw;
    if (from.enc == Enc::UTF8BOM) from.enc = Enc::UTF8;
    if (to.enc == Enc::UTF8BOM) to.enc = Enc::UTF8;
    conv = [from, to](SV body, string& out) {
      string u = ToUtf8(body.data(), body.size(), from);
      out = FromUtf8(u, to);
      return ToUtf8(out.data(), out.size(), to) == u;  // representable in the file's encoding
    };
  }
  string N;
  if (!q.lines.empty()) {
    if (!SpliceRows(lw, ls, q.lines, false, N)) return c.Fail(kStructure);  // (the blocks fit the lines?)
    if (conv && !SpliceRows(lw, ls, q.lines, false, N, conv))
      return c.Fail(L"要还原的内容无法用此文件的编码 (" + EncName(fw) + L") 表示，未执行任何操作。");
  } else if (!Splice(lw, q.b0, q.b1, ls, q.a0, q.a1, N, conv)) {
    return c.Fail(L"要还原的内容无法用此文件的编码 (" + EncName(fw) + L") 表示，未执行任何操作。");
  }
  c.res.writeFile = true;
  c.res.expect = std::move(W);
  c.res.bytes = std::move(N);
  return c.Done();
}

Result Apply(const Request& q) {
  Ctx c(q);
  if (c.rel.empty() || !PathUnder(q.path, q.top) || IEq(q.path, q.top)) return c.Fail(L"文件不在仓库中: " + q.path);
  switch (q.op) {
    case Op::Stage: return StageOp(c);
    case Op::Unstage: return UnstageOp(c);
    case Op::Discard: return DiscardOp(c);
  }
  return c.Fail(L"unknown operation");
}
}  // namespace hunk

// ---------------------------------------------------------------- self test (test hook "git.selftest")
namespace hunk {
wstring SelfTest() {
  int n = 0;
  wstring fails;
  auto esc = [](const string& s) {
    wstring o;
    for (unsigned char ch : s) o += ch == '\n' ? wstring(L"\\n") : ch == '\r' ? wstring(L"\\r") : ch < 0x80 ? wstring(1, (wchar_t)ch) : Format(L"\\x%02X", ch);
    return o;
  };
  // blocks of the comparison L -> R (rows paired in order), lines picked by number on each side
  auto blocks = [](const string& L, const string& R, std::vector<int> pl, std::vector<int> pr) {
    std::vector<Block> out;
    auto has = [](const std::vector<int>& v, int x) { return std::find(v.begin(), v.end(), x) != v.end(); };
    for (auto& h : linediff::Hunks(TextLines(L), TextLines(R), 2000)) {
      Block b{h.a0, h.a1, h.b0, h.b1, {}};
      bool any = false;
      for (int i = 0; i < std::max(h.a1 - h.a0, h.b1 - h.b0); i++) {
        LineRow r;
        r.l = h.a0 + i < h.a1 ? h.a0 + i : -1;
        r.r = h.b0 + i < h.b1 ? h.b0 + i : -1;
        r.selL = r.l >= 0 && has(pl, r.l);
        r.selR = r.r >= 0 && has(pr, r.r);
        any = any || r.selL || r.selR;
        b.rows.push_back(r);
      }
      if (any) out.push_back(std::move(b));
    }
    return out;
  };
  // forward: L is changed (staging); otherwise R is (unstaging / discarding)
  auto check = [&](const wchar_t* name, const string& L, const string& R, std::vector<int> pl, std::vector<int> pr,
                   bool forward, const string& want) {
    n++;
    string out;
    Lines lL = SplitRaw(L), lR = SplitRaw(R);
    auto b = blocks(L, R, pl, pr);
    bool ok = forward ? SpliceRows(lL, lR, b, true, out) : SpliceRows(lR, lL, b, false, out);
    if (!ok || out != want) fails += Format(L"\n  %s: got %s[%s] want [%s]", name, ok ? L"" : L"FAIL ", esc(out).c_str(), esc(want).c_str());
  };
  check(L"add part", "a\nb\n", "a\nX\nY\nb\n", {}, {1}, true, "a\nX\nb\n");
  check(L"add other part", "a\nb\n", "a\nX\nY\nb\n", {}, {2}, true, "a\nY\nb\n");
  check(L"delete part", "a\nX\nY\nb\n", "a\nb\n", {1}, {}, true, "a\nY\nb\n");
  check(L"mod new only", "a\nB\nc\n", "a\nB2\nc\n", {}, {1}, true, "a\nB\nB2\nc\n");
  check(L"mod old only", "a\nB\nc\n", "a\nB2\nc\n", {1}, {}, true, "a\nc\n");
  check(L"mod both", "a\nB\nc\n", "a\nB2\nc\n", {1}, {1}, true, "a\nB2\nc\n");
  check(L"mod2 first row", "A\nB\n", "A2\nB2\n", {0}, {0}, true, "A2\nB\n");
  check(L"mod2 second row", "A\nB\n", "A2\nB2\n", {1}, {1}, true, "A\nB2\n");
  check(L"mod2 new lines", "A\nB\n", "A2\nB2\n", {}, {0, 1}, true, "A\nB\nA2\nB2\n");
  check(L"mod2 mixed", "A\nB\n", "A2\nB2\n", {0}, {0, 1}, true, "A2\nB\nB2\n");
  check(L"mod2 new first", "A\nB\n", "A2\nB2\n", {}, {0}, true, "A\nB\nA2\n");
  check(L"uneven extra new", "A\nB\n", "A2\nB2\nX\n", {}, {2}, true, "A\nB\nX\n");
  check(L"uneven extra old", "A\nB\nC\n", "A2\n", {2}, {}, true, "A\nB\n");
  check(L"uneven all", "A\nB\nC\n", "A2\n", {0, 1, 2}, {0}, true, "A2\n");
  check(L"two hunks", "a\nb\nc\nd\ne\n", "a\nB\nc\nd\nE\n", {1}, {1, 4}, true, "a\nB\nc\nd\ne\nE\n");
  check(L"two hunks all", "a\nb\nc\nd\ne\n", "a\nB\nc\nd\nE\n", {1, 4}, {1, 4}, true, "a\nB\nc\nd\nE\n");
  check(L"nothing", "a\nb\n", "a\nX\nb\n", {}, {}, true, "a\nb\n");
  check(L"crlf target", "a\r\nb\r\n", "a\nX\nb\n", {}, {1}, true, "a\r\nX\r\nb\r\n");
  check(L"crlf source", "a\nb\n", "a\r\nX\r\nY\r\nb\r\n", {}, {2}, true, "a\nY\nb\n");
  check(L"no final newline", "a\nb", "a\nb\nc", {}, {2}, true, "a\nb\nc");
  check(L"no final newline middle", "a\nb", "a\nX\nb", {}, {1}, true, "a\nX\nb");
  check(L"no final newline last part", "a\nb", "a\nb\nc\nd", {}, {2}, true, "a\nb\nc\n");
  check(L"bom", "\xEF\xBB\xBF" "a\nb\n", "\xEF\xBB\xBF" "a\nX\nb\n", {}, {1}, true, "\xEF\xBB\xBF" "a\nX\nb\n");
  check(L"chinese", "\xE4\xB8\xAD\n\xE6\x96\x87\n", "\xE4\xB8\xAD\n\xE5\x8A\xA0\n\xE6\x96\x87\n\xE5\xAD\x97\n", {}, {3}, true,
        "\xE4\xB8\xAD\n\xE6\x96\x87\n\xE5\xAD\x97\n");
  check(L"untracked part", "", "x\ny\nz\n", {}, {1}, true, "y\n");
  check(L"untracked part no nl", "", "x\ny\nz", {}, {2}, true, "z");
  check(L"delete all but one", "x\ny\nz\n", "", {0, 2}, {}, true, "y\n");
  // reverse: unstage / discard (the right side changes)
  check(L"rev add part", "a\nb\n", "a\nX\nY\nb\n", {}, {1}, false, "a\nY\nb\n");
  check(L"rev delete part", "a\nX\nY\nb\n", "a\nb\n", {2}, {}, false, "a\nY\nb\n");
  check(L"rev mod new only", "A\nB\n", "A2\nB2\n", {}, {0}, false, "B2\n");
  check(L"rev mod old only", "A\nB\n", "A2\nB2\n", {0}, {}, false, "A\nA2\nB2\n");  // put back before
  check(L"rev mod row", "A\nB\n", "A2\nB2\n", {0}, {0}, false, "A\nB2\n");
  check(L"rev crlf", "a\nX\nb\n", "a\r\nb\r\n", {1}, {}, false, "a\r\nX\r\nb\r\n");
  check(L"rev two hunks", "a\nb\nc\nd\ne\n", "a\nB\nc\nd\nE\n", {4}, {4}, false, "a\nB\nc\nd\ne\n");
  // all picked equals the whole-block splice
  {
    n++;
    string L = "1\n2\n3\n4\n5\n6\n", R = "1\nx\n3\ny\nz\n6\n7";
    Lines lL = SplitRaw(L), lR = SplitRaw(R);
    auto hs = linediff::Hunks(TextLines(L), TextLines(R), 2000);
    std::vector<int> all = {0, 1, 2, 3, 4, 5, 6};
    auto b = blocks(L, R, all, all);
    string a1, a2;
    bool ok = AllPicked(b) && SpliceRows(lL, lR, b, true, a1) && a1 == R;
    // hunk by hunk with Splice gives the same
    string cur = L;
    for (int k = (int)hs.size() - 1; k >= 0 && ok; k--) {
      Lines lc = SplitRaw(cur);
      ok = Splice(lc, hs[k].a0, hs[k].a1, lR, hs[k].b0, hs[k].b1, a2);
      cur = a2;
    }
    if (!ok || cur != a1) fails += L"\n  all picked: " + esc(a1) + L" vs " + esc(cur);
  }
  // malformed blocks are refused
  {
    n++;
    Lines lL = SplitRaw("a\nb\n"), lR = SplitRaw("a\nc\n");
    string out;
    std::vector<Block> bad{{1, 2, 1, 2, {{1, -1, true, false}}}};  // the right line is missing
    std::vector<Block> beyond{{1, 3, 1, 2, {{1, 1, true, true}, {2, -1, true, false}}}};  // beyond the lines
    if (SpliceRows(lL, lR, bad, true, out) || SpliceRows(lL, lR, beyond, true, out)) fails += L"\n  malformed accepted";
  }
  // the editor's picking
  {
    n++;
    std::vector<linediff::Hunk> hs{{1, 3, 1, 2}, {5, 7, 4, 4}, {8, 8, 5, 7}};  // 2 -> 1 lines, deletion at 4, addition
    auto p = PickEditorLines(hs, 9, 1, 1, false);  // the replaced line: takes the extra removed line with it
    bool ok = p.size() == 1 && p[0].rows.size() == 2 && AllPicked(p);
    p = PickEditorLines(hs, 9, 4, 4, false);  // the deletion's marker line
    ok = ok && p.size() == 1 && p[0].a0 == 5 && AllPicked(p);
    p = PickEditorLines(hs, 9, 6, 6, false);  // second added line only
    ok = ok && p.size() == 1 && p[0].rows.size() == 2 && !p[0].rows[0].selR && p[0].rows[1].selR;
    p = PickEditorLines(hs, 9, 6, 6, true);
    ok = ok && p.size() == 1 && AllPicked(p);
    p = PickEditorLines(hs, 9, 2, 3, false);  // unchanged lines
    ok = ok && p.empty();
    p = PickEditorLines(hs, 9, 0, 8, false);
    ok = ok && p.size() == 3 && AllPicked(p);
    std::vector<linediff::Hunk> end{{3, 5, 3, 3}};  // deletion at the end of a 3-line file: marked on the last line
    p = PickEditorLines(end, 3, 2, 2, false);
    ok = ok && p.size() == 1;
    if (!ok) fails += L"\n  editor picking";
  }
  return fails.empty() ? Format(L"ok %d", n) : Format(L"FAILED of %d:", n) + fails;
}
}  // namespace hunk
