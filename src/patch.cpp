#include "patch.h"

#include "linediff.h"
#include "proc.h"
#include "quickpick.h"
#include "scm.h"
#include "textio.h"
#include "workbench.h"

namespace patch {
namespace {

bool StartsWith(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }

std::vector<std::string_view> Lines(std::string_view s) {
  std::vector<std::string_view> v;
  for (size_t p = 0; p < s.size();) {
    size_t e = s.find('\n', p);
    if (e == string::npos) e = s.size();
    v.push_back(s.substr(p, e - p));
    p = e + 1;
  }
  return v;
}

// A unified diff has hunks, and file headers or git's own header.
bool LooksLikeDiff(std::string_view s) {
  bool hunk = false, minus = false, plus = false, git = false;
  for (auto l : Lines(s)) {
    if (StartsWith(l, "@@ ")) hunk = true;
    else if (StartsWith(l, "--- ")) minus = true;
    else if (StartsWith(l, "+++ ")) plus = true;
    else if (StartsWith(l, "diff --git ")) git = true;
  }
  return (hunk && minus && plus) || git;
}

// "@@ -a[,b] +c[,d] @@ tail"
bool ParseHunkHeader(std::string_view l, int& a, int& b, int& c, int& d, std::string_view& tail) {
  if (!StartsWith(l, "@@ -")) return false;
  size_t p = 4;
  auto num = [&](int& v) {
    size_t s = p;
    v = 0;
    while (p < l.size() && l[p] >= '0' && l[p] <= '9') v = v * 10 + (l[p++] - '0');
    return p > s;
  };
  b = d = 1;
  if (!num(a)) return false;
  if (p < l.size() && l[p] == ',') {
    p++;
    if (!num(b)) return false;
  }
  if (l.substr(p, 2) != " +") return false;
  p += 2;
  if (!num(c)) return false;
  if (p < l.size() && l[p] == ',') {
    p++;
    if (!num(d)) return false;
  }
  if (l.substr(p, 3) != " @@") return false;
  tail = l.substr(p + 3);
  return true;
}

// Makes hunks well formed. Diffs written in a chat (by a model or by hand) are usually right about the lines and
// wrong about the bookkeeping: the counts in "@@ -a,b +c,d @@" do not match, and blank context lines have lost
// their leading space. A hunk whose counts already describe its lines is left alone (so a line of a real patch
// that merely looks like a header, "--- x", stays a removed line); otherwise the hunk runs up to the next header
// or the first line that cannot be part of one, and its counts are rewritten.
string Repair(std::string_view s) {
  std::vector<std::string_view> L = Lines(s);
  auto headerAt = [&](size_t i) {
    return StartsWith(L[i], "diff --git ") || StartsWith(L[i], "@@ ") ||
           (StartsWith(L[i], "--- ") && i + 1 < L.size() && StartsWith(L[i + 1], "+++ "));
  };
  // The "-- " that ends a `git format-patch` mail (the git version follows), not a removed line.
  auto signatureAt = [&](size_t i) {
    if (L[i] != "-- " && L[i] != "--") return false;
    if (i + 1 >= L.size() || L[i + 1].empty()) return true;
    char k = L[i + 1][0];
    return k != ' ' && k != '+' && k != '-' && k != '\\';
  };
  string out;
  out.reserve(s.size() + 64);
  for (size_t i = 0; i < L.size();) {
    int a, b, c, d;
    std::string_view tail;
    if (!ParseHunkHeader(L[i], a, b, c, d, tail)) {
      out.append(L[i]).push_back('\n');
      i++;
      continue;
    }
    size_t j = i + 1;
    int ro = b, rn = d;
    bool exact = true;
    while (j < L.size() && (ro > 0 || rn > 0)) {
      char k = L[j].empty() ? ' ' : L[j][0];
      if (k == '\\') {
        j++;
        continue;
      }
      if (k == ' ' && ro > 0 && rn > 0) ro--, rn--;
      else if (k == '-' && ro > 0) ro--;
      else if (k == '+' && rn > 0) rn--;
      else {
        exact = false;
        break;
      }
      j++;
    }
    if (ro > 0 || rn > 0) exact = false;
    if (exact) {
      while (j < L.size() && !L[j].empty() && L[j][0] == '\\') j++;  // "\ No newline at end of file"
      // more lines of the hunk follow directly: the counts were too small
      if (j < L.size() && !L[j].empty() && (L[j][0] == ' ' || L[j][0] == '+' || L[j][0] == '-') && !headerAt(j) &&
          !signatureAt(j))
        exact = false;
    }
    if (!exact) {
      j = i + 1;
      while (j < L.size() && !headerAt(j) && !signatureAt(j)) {
        char k = L[j].empty() ? ' ' : L[j][0];
        if (k != ' ' && k != '+' && k != '-' && k != '\\') break;
        j++;
      }
      while (j > i + 1 && L[j - 1].empty()) j--;  // blank lines after the hunk are not part of it
      b = d = 0;
      for (size_t k = i + 1; k < j; k++) {
        char ch = L[k].empty() ? ' ' : L[k][0];
        if (ch == ' ') b++, d++;
        else if (ch == '-') b++;
        else if (ch == '+') d++;
      }
      out += "@@ -" + std::to_string(a) + "," + std::to_string(b) + " +" + std::to_string(c) + "," + std::to_string(d) + " @@";
      out.append(tail).push_back('\n');
    } else {
      out.append(L[i]).push_back('\n');
    }
    for (size_t k = i + 1; k < j; k++) {
      if (L[k].empty()) out += ' ';  // a blank context line
      out.append(L[k]).push_back('\n');
    }
    i = j;
  }
  return out;
}

struct FileStat {
  wstring path;  // as in the patch (relative, forward slashes)
  int added = 0, removed = 0;
  bool binary = false, created = false, deleted = false;
};

// One way of handing the patch to `git apply`.
struct Attempt {
  const wchar_t* opts;
  bool loose;  // matched leniently: worth telling the user
};
// As written first (Repair has already fixed the hunk counts), then with white space in the context ignored
// (re-indented code, a CRLF file against an LF patch), and finally with fewer context lines required.
const Attempt kAttempts[] = {
    {L"", false},
    {L"--ignore-whitespace", false},
    {L"--ignore-whitespace -C1", true},
};

struct Plan {
  wstring cwd, args;  // `git apply <args>` in cwd applies it
  bool loose = false;
  std::vector<FileStat> files;
  wstring base;  // directory the patch's paths are relative to
};

wstring Slashes(wstring s) {
  std::replace(s.begin(), s.end(), L'\\', L'/');
  return s;
}

bool ParseStats(const wstring& cwd, const wstring& args, const string& diff, Plan& plan) {
  ProcResult num = Git(cwd, L"apply --numstat -z " + args, &diff);
  if (!num.ok()) return false;
  plan.files.clear();
  for (size_t p = 0; p < num.out.size();) {  // "added \t removed \t path \0"
    size_t e = num.out.find('\0', p);
    if (e == string::npos) e = num.out.size();
    string rec = num.out.substr(p, e - p);
    p = e + 1;
    size_t t1 = rec.find('\t'), t2 = t1 == string::npos ? t1 : rec.find('\t', t1 + 1);
    if (t2 == string::npos) continue;
    FileStat f;
    f.binary = rec[0] == '-';
    f.added = atoi(rec.c_str()), f.removed = atoi(rec.c_str() + t1 + 1);
    f.path = Widen(rec.substr(t2 + 1));
    if (!f.path.empty()) plan.files.push_back(std::move(f));
  }
  // " create mode 100644 path" / " delete mode 100644 path"; without the mode for a patch that is not git's own
  ProcResult sum = Git(cwd, L"apply --summary " + args, &diff);
  for (auto l : Lines(sum.out)) {
    bool create = StartsWith(l, " create "), del = StartsWith(l, " delete ");
    if (!create && !del) continue;
    l.remove_prefix(8);
    if (StartsWith(l, "mode ")) {
      size_t sp = l.find(' ', 5);
      if (sp == string::npos) continue;
      l.remove_prefix(sp + 1);
    }
    wstring path = Widen(l);
    while (!path.empty() && (path.back() == L'\r' || path.back() == L' ')) path.pop_back();
    for (auto& f : plan.files)
      if (f.path == path) (create ? f.created : f.deleted) = true;
  }
  return !plan.files.empty();
}

// Finds how the patch fits the workspace; on failure `err` is what git said about the plain attempt.
bool MakePlan(const string& diff, Plan& plan, wstring& err) {
  git::StatePtr st = git::Current();
  wstring root = g_wb->root;
  std::vector<std::pair<wstring, wstring>> places;  // cwd, extra options
  if (st && st->repo) {
    places.push_back({st->top, L""});
    places.push_back({st->top, L"-p0"});
    // paths written relative to the open folder, when that is a subdirectory of the repository
    if (!root.empty() && !IEq(root, st->top) && PathUnder(root, st->top)) {
      wstring dir = QuoteArg(L"--directory=" + Slashes(PathRel(root, st->top)));
      places.push_back({st->top, dir});
      places.push_back({st->top, L"-p0 " + dir});
    }
  } else if (!root.empty()) {
    places.push_back({root, L""});
    places.push_back({root, L"-p0"});
  } else {
    err = L"请先打开一个文件夹。";
    return false;
  }
  bool first = true;
  for (auto& at : kAttempts) {
    for (auto& [cwd, extra] : places) {
      wstring args = L"--whitespace=nowarn " + wstring(at.opts) + (extra.empty() ? L"" : L" " + extra);
      ProcResult r = Git(cwd, L"apply --check " + args, &diff);
      if (first) {
        first = false;
        err = r.code == -1 && r.err.empty() ? L"无法运行 git。" : Trim(Widen(r.err));
      }
      if (!r.ok()) continue;
      plan.cwd = cwd, plan.args = args, plan.loose = at.loose;
      plan.base = cwd;
      if (size_t d = extra.find(L"--directory="); d != wstring::npos) {
        wstring sub = extra.substr(d + 12);
        while (!sub.empty() && sub.back() == L'"') sub.pop_back();
        plan.base = PathJoin(cwd, sub);
      }
      if (ParseStats(cwd, args, diff, plan)) return true;
    }
  }
  if (err.empty()) err = L"补丁里没有可应用的更改。";
  return false;
}

wstring Abs(const Plan& plan, const FileStat& f) {
  wstring p = f.path;
  std::replace(p.begin(), p.end(), L'/', L'\\');
  return NormPath(PathJoin(plan.base, p));
}

// A file that used CRLF throughout keeps it: the lines a patch adds come with the patch's own line ends.
bool PureCrlf(const string& s) {
  bool any = false;
  for (size_t i = 0; i < s.size(); i++)
    if (s[i] == '\n') {
      if (i == 0 || s[i - 1] != '\r') return false;
      any = true;
    }
  return any;
}

string ToCrlf(const string& s) {
  string out;
  out.reserve(s.size() + s.size() / 32);
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\n' && (i == 0 || s[i - 1] != '\r')) out += '\r';
    out += s[i];
  }
  return out;
}

wstring FirstLines(const wstring& s, int n) {
  wstring out;
  int lines = 0;
  for (size_t p = 0; p < s.size() && lines < n; lines++) {
    size_t e = s.find(L'\n', p);
    if (e == wstring::npos) e = s.size();
    wstring l = s.substr(p, e - p);
    while (!l.empty() && l.back() == L'\r') l.pop_back();
    if (!out.empty()) out += L"\n";
    out += l.size() > 160 ? l.substr(0, 160) + L"…" : l;
    p = e + 1;
    if (p >= s.size()) return out;
  }
  return out + L"\n…";
}

// ---- "*** Begin Patch": the format OpenAI's models write (for their apply_patch tool) ----
// It has no line numbers: a change is located by its context lines. It is turned into a unified diff against the
// files as they are now, so that everything after this point (the checks, the confirmation, `git apply`) is the same.
struct BpLine {
  char kind;  // ' ' context, '-' removed, '+' added
  string text;
};
struct BpChunk {
  std::vector<string> headers;  // "@@ text": lines to look for, in order, before the chunk's own lines
  std::vector<BpLine> lines;
  bool eof = false;  // "*** End of File": the chunk reaches the end of the file
};
struct BpOp {
  char kind = 0;  // 'A' add, 'D' delete, 'U' update
  string path, moveTo;
  std::vector<string> added;
  std::vector<BpChunk> chunks;
};

std::string_view RTrimSv(std::string_view s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}
std::string_view TrimSv(std::string_view s) {
  s = RTrimSv(s);
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  return s;
}

bool HasBeginPatch(std::string_view s) {
  for (auto l : Lines(s))
    if (TrimSv(l) == "*** Begin Patch") return true;
  return false;
}

bool ParseBeginPatch(std::string_view s, std::vector<BpOp>& ops, wstring& err) {
  std::vector<std::string_view> L = Lines(s);
  bool in = false;
  int op = -1, ch = -1;
  auto fail = [&](size_t i, const wchar_t* what) {
    err = Format(L"补丁第 %d 行%s：\n    ", (int)i + 1, what) + Widen(string(L[i].substr(0, 120)));
    return false;
  };
  for (size_t i = 0; i < L.size(); i++) {
    std::string_view l = L[i], t = RTrimSv(l);
    if (!in) {
      if (TrimSv(l) == "*** Begin Patch") in = true, op = ch = -1;
      continue;
    }
    if (t == "*** End Patch" || StartsWith(t, "```")) {  // (a fence that closes without the end marker)
      in = false;
      continue;
    }
    if (t == "*** Begin Patch") continue;
    auto file = [&](std::string_view key, char kind) {
      if (!StartsWith(t, key)) return false;
      BpOp o;
      o.kind = kind;
      o.path = string(TrimSv(t.substr(key.size())));
      ops.push_back(std::move(o));
      op = (int)ops.size() - 1, ch = -1;
      return true;
    };
    if (file("*** Add File:", 'A') || file("*** Delete File:", 'D') || file("*** Update File:", 'U')) {
      if (ops.back().path.empty()) return fail(i, L"缺少文件路径");
      continue;
    }
    if (StartsWith(t, "*** Move to:")) {
      if (op < 0 || ops[op].kind != 'U' || !ops[op].chunks.empty()) return fail(i, L"的位置不对");
      ops[op].moveTo = string(TrimSv(t.substr(12)));
      if (ops[op].moveTo.empty()) return fail(i, L"缺少文件路径");
      continue;
    }
    if (t == "*** End of File") {
      if (op >= 0 && ch >= 0) ops[op].chunks[ch].eof = true;
      continue;
    }
    if (op < 0) {
      if (t.empty()) continue;
      return fail(i, L"之前需要 *** Add File / *** Update File / *** Delete File");
    }
    BpOp& o = ops[op];
    if (o.kind == 'A') {
      if (!l.empty() && l[0] == '+') o.added.emplace_back(l.substr(1));
      else if (t.empty()) o.added.emplace_back();  // (a blank line that lost its "+")
      else return fail(i, L"应以 + 开头 (新建文件的内容)");
      continue;
    }
    if (o.kind == 'D') {
      if (t.empty()) continue;
      return fail(i, L"无法识别");
    }
    if (t == "@@" || StartsWith(l, "@@ ")) {
      // several headers in a row narrow the place down together; otherwise a header starts the next chunk
      if (ch < 0 || !o.chunks[ch].lines.empty() || o.chunks[ch].eof) {
        o.chunks.emplace_back();
        ch = (int)o.chunks.size() - 1;
      }
      int a, b, c, d;
      std::string_view tail;
      // "@@ -3,7 +3,8 @@" (line numbers, as in a unified diff) says nothing that can be looked up
      if (t.size() > 3 && !ParseHunkHeader(l, a, b, c, d, tail)) o.chunks[ch].headers.emplace_back(TrimSv(t.substr(3)));
      continue;
    }
    if (ch < 0 || o.chunks[ch].eof) {
      o.chunks.emplace_back();
      ch = (int)o.chunks.size() - 1;
    }
    char k = l.empty() ? ' ' : l[0];
    if (k != ' ' && k != '+' && k != '-') return fail(i, L"无法识别 (应以空格、+ 或 - 开头)");
    o.chunks[ch].lines.push_back({k, l.empty() ? string() : string(l.substr(1))});
  }
  if (ops.empty()) {
    err = L"补丁里没有任何文件。";
    return false;
  }
  return true;
}

// A file as the patch sees it: what is on disk, then what the operations so far have made of it.
struct BpFile {
  wstring abs;
  string rel;  // relative to the directory the diff is written for, forward slashes
  bool existed = false, exists = false, crlf = false, bom = false;
  std::vector<string> orig, cur;  // lines without the "\n" (a CR stays part of its line)
  bool origNoEol = false, curNoEol = false;  // the last line has no line end
};

void SplitFile(const string& raw, std::vector<string>& lines, bool& noEol) {
  lines.clear();
  noEol = !raw.empty() && raw.back() != '\n';
  for (size_t p = 0; p < raw.size();) {
    size_t e = raw.find('\n', p);
    if (e == string::npos) e = raw.size();
    lines.emplace_back(raw, p, e - p);
    p = e + 1;
  }
}

// Line `i` of the file against a line of the patch: 0 exactly, 1 ignoring trailing white space (and the CR of a
// CRLF file), 2 ignoring indentation as well, 3 the file's line merely contains it (for "@@" headers only).
bool BpSame(const std::vector<string>& lines, size_t i, std::string_view want, int pass) {
  std::string_view have = lines[i];
  if (i == 0 && StartsWith(have, "\xEF\xBB\xBF")) have.remove_prefix(3);
  if (pass == 0) return have == want;
  if (pass == 1) return RTrimSv(have) == RTrimSv(want);
  if (pass == 2) return TrimSv(have) == TrimSv(want);
  want = TrimSv(want);
  return !want.empty() && have.find(want) != std::string_view::npos;
}

// Where `pat` occurs in the file at or after `from`; -1 if nowhere. `count`, when given, receives how many places
// match as well as the one found (to refuse a guess between several).
int BpSeek(const std::vector<string>& lines, const std::vector<std::string_view>& pat, size_t from, bool eof, int maxPass,
           int* count = nullptr) {
  if (count) *count = 0;
  if (pat.empty() || pat.size() > lines.size()) return -1;
  for (int pass = 0; pass <= maxPass; pass++) {
    auto at = [&](size_t i) {
      for (size_t k = 0; k < pat.size(); k++)
        if (!BpSame(lines, i + k, pat[k], pass)) return false;
      return true;
    };
    int found = -1;
    size_t last = lines.size() - pat.size();
    if (eof && last >= from && at(last)) found = (int)last;
    for (size_t i = from; i <= last; i++) {
      if (!at(i)) continue;
      if (found < 0) found = (int)i;
      if (!count) break;
      ++*count;
    }
    if (found >= 0) return found;
  }
  return -1;
}

// A file that starts with a byte order mark keeps it when its first line is replaced.
void KeepBom(BpFile& f) {
  if (f.bom && !f.cur.empty() && !StartsWith(f.cur[0], "\xEF\xBB\xBF")) f.cur[0].insert(0, "\xEF\xBB\xBF");
}

bool BpApplyChunk(BpFile& f, BpChunk ch, size_t& cursor, int index, wstring& err) {
  auto where = [&] { return Widen(f.rel) + Format(L" 的第 %d 处修改", index + 1); };
  size_t from = std::min(cursor, f.cur.size());
  bool anchored = false;
  for (auto& h : ch.headers) {
    std::vector<std::string_view> one{h};
    int i = BpSeek(f.cur, one, from, false, 3);
    if (i < 0 && from > 0) i = BpSeek(f.cur, one, 0, false, 3);
    if (i < 0) continue;  // a header is a hint; one that is not in the file is made up for below
    from = (size_t)i + 1;
    anchored = true;
  }
  bool missingHeader = !ch.headers.empty() && !anchored;
  for (;;) {
    std::vector<std::string_view> pat;
    for (auto& l : ch.lines)
      if (l.kind != '+') pat.push_back(l.text);
    size_t pos;
    if (pat.empty()) {  // only added lines: after the header's line, or at the end of the file
      if (ch.lines.empty()) return true;
      if (missingHeader) {
        err = where() + L"找不到它要插入的位置：\n    @@ " + Widen(ch.headers.back());
        return false;
      }
      pos = anchored && !ch.eof ? from : f.cur.size();
    } else {
      int count = 0;
      int i = BpSeek(f.cur, pat, from, ch.eof, 2);
      if (i < 0 && from > 0) i = BpSeek(f.cur, pat, 0, ch.eof, 2);  // (chunks out of order)
      if (i >= 0 && missingHeader) {  // nothing says which occurrence is meant
        BpSeek(f.cur, pat, 0, false, 2, &count);
        if (count > 1) {
          err = where() + Format(L"所依据的内容在文件里出现了 %d 次，而补丁指明位置的那一行在文件里找不到：\n    @@ ", count) +
                Widen(ch.headers.back());
          return false;
        }
      }
      if (i < 0) {
        // a blank line at the end of the chunk that is not in the file (the blank before "*** End Patch")
        if (ch.lines.back().kind == ' ' && TrimSv(ch.lines.back().text).empty()) {
          ch.lines.pop_back();
          continue;
        }
        // the first of its lines that the file does not have at all, else simply its first line
        string first;
        for (int any = 0; any < 2 && first.empty(); any++)
          for (auto p : pat) {
            if (TrimSv(p).empty()) continue;
            std::vector<std::string_view> one{p};
            if (any || BpSeek(f.cur, one, 0, false, 2) < 0) {
              first = string(p.substr(0, 120));
              break;
            }
          }
        err = where() + L"所依据的内容在文件里找不到 (文件可能已经改过)：\n    " + Widen(first);
        return false;
      }
      pos = (size_t)i;
    }
    // context lines keep the file's own text (its indentation and line end may differ from the patch's)
    std::vector<string> repl;
    size_t k = pos;
    bool endsAtEof = pos + pat.size() == f.cur.size();
    if (endsAtEof && f.curNoEol && ch.lines.back().kind != ' ') {
      // the last line gets a line end, like the lines added after it
      if (f.crlf && !f.cur.empty() && (f.cur.back().empty() || f.cur.back().back() != '\r')) f.cur.back() += '\r';
      f.curNoEol = false;
    }
    for (auto& l : ch.lines) {
      if (l.kind == ' ') repl.push_back(f.cur[k++]);
      else if (l.kind == '-') k++;
      else repl.push_back(f.crlf ? l.text + '\r' : l.text);
    }
    f.cur.erase(f.cur.begin() + pos, f.cur.begin() + pos + pat.size());
    f.cur.insert(f.cur.begin() + pos, repl.begin(), repl.end());
    KeepBom(f);
    cursor = pos + repl.size();
    return true;
  }
}

// The unified diff of one file, from what is on disk to what the patch makes of it.
void BpEmit(const BpFile& f, string& out) {
  auto name = [&](const char* prefix) { return prefix + f.rel + (f.rel.find(' ') != string::npos ? "\t" : ""); };
  auto marker = [&] { out += "\\ No newline at end of file\n"; };
  auto whole = [&](const std::vector<string>& lines, char sign, bool noEol) {
    for (size_t i = 0; i < lines.size(); i++) {
      out += sign;
      out.append(lines[i]).push_back('\n');
      if (noEol && i + 1 == lines.size()) marker();
    }
  };
  if (!f.existed && !f.exists) return;
  string git = "diff --git a/" + f.rel + " b/" + f.rel + "\n";
  if (!f.existed) {
    out += git + "new file mode 100644\n";
    if (f.cur.empty()) return;
    out += "--- /dev/null\n" + name("+++ b/") + "\n@@ -0,0 +1," + std::to_string(f.cur.size()) + " @@\n";
    whole(f.cur, '+', f.curNoEol);
    return;
  }
  if (!f.exists) {
    out += git + "deleted file mode 100644\n";
    if (f.orig.empty()) return;
    out += name("--- a/") + "\n+++ /dev/null\n@@ -1," + std::to_string(f.orig.size()) + " +0,0 @@\n";
    whole(f.orig, '-', f.origNoEol);
    return;
  }
  if (f.orig == f.cur && f.origNoEol == f.curNoEol) return;
  // a last line without a line end is not the same line as one with it
  string lastA, lastB;
  std::vector<std::string_view> A(f.orig.begin(), f.orig.end()), B(f.cur.begin(), f.cur.end());
  if (f.origNoEol && !A.empty()) lastA = f.orig.back() + '\x01', A.back() = lastA;
  if (f.curNoEol && !B.empty()) lastB = f.cur.back() + '\x01', B.back() = lastB;
  std::vector<linediff::Hunk> hunks = linediff::Hunks(A, B, 20000);
  if (hunks.empty()) return;
  out += git + name("--- a/") + "\n" + name("+++ b/") + "\n";
  const int ctx = 3;
  int nA = (int)A.size(), nB = (int)B.size();
  auto line = [&](char sign, const std::vector<string>& v, int i, bool noEol) {
    out += sign;
    out.append(v[i]).push_back('\n');
    if (noEol && i + 1 == (int)v.size()) marker();
  };
  for (size_t i = 0; i < hunks.size();) {
    size_t j = i;
    while (j + 1 < hunks.size() && hunks[j + 1].a0 - hunks[j].a1 <= 2 * ctx) j++;
    int s = std::max(0, hunks[i].a0 - ctx), e = std::min(nA, hunks[j].a1 + ctx);
    int bs = hunks[i].b0 - (hunks[i].a0 - s), be = hunks[j].b1 + (e - hunks[j].a1);
    out += "@@ -" + std::to_string(e > s ? s + 1 : s) + "," + std::to_string(e - s) + " +" + std::to_string(be > bs ? bs + 1 : bs) +
           "," + std::to_string(be - bs) + " @@\n";
    int a = s;
    for (size_t h = i; h <= j; h++) {
      for (; a < hunks[h].a0; a++) line(' ', f.orig, a, f.origNoEol);
      for (; a < hunks[h].a1; a++) line('-', f.orig, a, f.origNoEol);
      for (int b = hunks[h].b0; b < hunks[h].b1; b++) line('+', f.cur, b, f.curNoEol);
    }
    for (; a < e; a++) line(' ', f.orig, a, f.origNoEol);
    i = j + 1;
  }
  (void)nB;
}

// The unified diff that does what the "*** Begin Patch" blocks of `s` say; empty with `err` when it cannot be
// worked out (a file or the lines a change refers to are not there).
string FromBeginPatch(std::string_view s, wstring& err) {
  std::vector<BpOp> ops;
  if (!ParseBeginPatch(s, ops, err)) return {};
  git::StatePtr st = git::Current();
  wstring root = g_wb->root;
  wstring base = st && st->repo ? st->top : root;
  if (base.empty()) {
    err = L"请先打开一个文件夹。";
    return {};
  }
  std::vector<BpFile> files;
  // the file a path of the patch means (-1 with `err`): relative to the open folder or to the repository
  auto resolve = [&](const string& path, bool mustExist) -> int {
    wstring w = Trim(Widen(path));
    if (w.size() >= 2 && (w.front() == L'"' || w.front() == L'\'' || w.front() == L'`') && w.back() == w.front())
      w = w.substr(1, w.size() - 2);
    std::replace(w.begin(), w.end(), L'/', L'\\');
    while (w.size() > 2 && w[0] == L'.' && w[1] == L'\\') w.erase(0, 2);
    bool absolute = (w.size() > 2 && w[1] == L':') || (w.size() > 1 && w[0] == L'\\');
    for (auto& part : Split(w, L'\\'))
      if (part == L"..") {
        err = L"补丁里的路径不能包含 “..”：\n    " + Widen(path);
        return -1;
      }
    if (w.empty() || w.find_first_of(L"\"<>|*?\t") != wstring::npos) {
      err = L"补丁里的路径无效：\n    " + Widen(path);
      return -1;
    }
    std::vector<wstring> cands;
    if (absolute) cands.push_back(NormPath(w));
    else {
      if (!root.empty()) cands.push_back(NormPath(PathJoin(root, w)));
      if (!IEq(root, base)) cands.push_back(NormPath(PathJoin(base, w)));
    }
    wstring abs = cands[0];
    for (auto& c : cands)
      if (IsFile(c)) {
        abs = c;
        break;
      }
    if (!PathUnder(abs, base) || IEq(abs, base)) {
      err = L"补丁里的文件不在当前" + wstring(st && st->repo ? L"仓库" : L"文件夹") + L"内：\n    " + Widen(path);
      return -1;
    }
    for (size_t i = 0; i < files.size(); i++)
      if (IEq(files[i].abs, abs)) {
        if (mustExist && !files[i].exists) {
          err = L"补丁要修改的文件不存在：\n    " + Widen(path);
          return -1;
        }
        return (int)i;
      }
    BpFile f;
    f.abs = abs;
    f.rel = Narrow(Slashes(PathRel(abs, base)));
    if (IsDir(abs)) {
      err = L"补丁里的路径是一个文件夹：\n    " + Widen(path);
      return -1;
    }
    if (IsFile(abs)) {
      string raw;
      if (!ReadAll(abs, raw, 16u << 20)) {
        err = L"无法读取文件 (或超过 16 MB)：\n    " + Widen(path);
        return -1;
      }
      if (raw.find('\0') != string::npos) {
        err = L"补丁里的文件不是文本文件：\n    " + Widen(path);
        return -1;
      }
      f.existed = f.exists = true;
      f.crlf = PureCrlf(raw);
      f.bom = StartsWith(raw, "\xEF\xBB\xBF");
      SplitFile(raw, f.orig, f.origNoEol);
      f.cur = f.orig, f.curNoEol = f.origNoEol;
    } else if (mustExist) {
      err = L"补丁要修改的文件不存在：\n    " + Widen(path);
      return -1;
    }
    files.push_back(std::move(f));
    return (int)files.size() - 1;
  };
  for (auto& op : ops) {
    int i = resolve(op.path, op.kind != 'A');
    if (i < 0) return {};
    if (op.kind == 'A') {  // (an existing file is replaced, which is what the format's own tool does)
      BpFile& f = files[i];
      f.cur.clear();
      for (auto& l : op.added) f.cur.push_back(f.crlf ? l + '\r' : l);
      KeepBom(files[i]);
      f.exists = true, f.curNoEol = false;
    } else if (op.kind == 'D') {
      files[i].exists = false;
      files[i].cur.clear();
    } else {
      size_t cursor = 0;
      for (size_t c = 0; c < op.chunks.size(); c++)
        if (!BpApplyChunk(files[i], op.chunks[c], cursor, (int)c, err)) return {};
      if (!op.moveTo.empty()) {
        int to = resolve(op.moveTo, false);
        if (to < 0) return {};
        if (to != i) {
          files[to].cur = files[i].cur, files[to].curNoEol = files[i].curNoEol;
          files[to].exists = true;
          files[i].exists = false;
          files[i].cur.clear();
        }
      }
    }
  }
  string out;
  for (auto& f : files) BpEmit(f, out);
  if (out.empty()) err = L"补丁里没有可应用的更改 (文件已经是补丁之后的内容)。";
  return out;
}

}  // namespace

string Extract(const string& text, wstring* err) {
  string s;
  s.reserve(text.size());
  for (size_t i = 0; i < text.size(); i++)
    if (!(text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n')) s += text[i];
  if (HasBeginPatch(s)) {
    wstring e;
    string d = FromBeginPatch(s, e);
    if (err) *err = e;
    return d;
  }
  // fenced blocks that hold a diff, joined (an answer may give one block per file)
  string fenced;
  {
    bool in = false;
    string block;
    for (auto l : Lines(s)) {
      size_t ws = l.find_first_not_of(" \t");
      bool fence = ws != string::npos && ws <= 3 && StartsWith(l.substr(ws), "```");
      if (fence && !in) {
        in = true;
        block.clear();
      } else if (fence && in) {
        in = false;
        if (LooksLikeDiff(block)) fenced += block;
      } else if (in) {
        block.append(l).push_back('\n');
      }
    }
    if (in && LooksLikeDiff(block)) fenced += block;  // (an unclosed last fence)
  }
  if (!fenced.empty()) return Repair(fenced);
  if (!LooksLikeDiff(s)) return {};
  return Repair(s);
}

void Apply(const wstring& text) {
  wstring bad;
  string diff;
  {
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    diff = Extract(Narrow(text), &bad);
    SetCursor(old);
  }
  if (diff.empty() && !bad.empty()) {
    g_wb->Ask(L"这个补丁无法应用到当前的文件：\n\n" + bad + L"\n\n没有做任何更改。", MB_OK | MB_ICONWARNING);
    return;
  }
  if (diff.empty()) {
    g_wb->Notify(L"剪贴板里不是补丁（统一 diff 或 *** Begin Patch 格式）。", 1);
    return;
  }
  Plan plan;
  wstring err;
  {
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    bool ok = MakePlan(diff, plan, err);
    SetCursor(old);
    if (!ok) {
      g_wb->Ask(L"这个补丁无法应用到当前的文件：\n\n" + FirstLines(err, 10) +
                    L"\n\n通常是因为补丁所基于的内容与现在的文件不一致。没有做任何更改。",
                MB_OK | MB_ICONWARNING);
      return;
    }
  }
  // Editors with unsaved changes would be reloaded from disk or would overwrite the patched file later.
  wstring unsaved;
  for (auto& f : plan.files)
    if (DocPtr d = g_wb->FindDoc(Abs(plan, f)); d && d->dirty) unsaved += L"\n    " + f.path;
  if (!unsaved.empty()) {
    g_wb->Ask(L"补丁涉及的文件在编辑器中有未保存的更改：" + unsaved + L"\n\n请先保存或还原它们，再应用补丁。", MB_OK | MB_ICONWARNING);
    return;
  }
  int added = 0, removed = 0;
  wstring list;
  for (size_t i = 0; i < plan.files.size(); i++) {
    auto& f = plan.files[i];
    added += f.added, removed += f.removed;
    if (i >= 12) continue;
    list += L"\n    " + f.path + L"    ";
    if (f.deleted) list += L"删除";
    else if (f.binary) list += f.created ? L"新建（二进制）" : L"二进制";
    else list += (f.created ? L"新建  " : L"") + Format(L"+%d −%d", f.added, f.removed);
  }
  if (plan.files.size() > 12) list += Format(L"\n    … 共 %d 个文件", (int)plan.files.size());
  wstring q = Format(L"应用这个补丁？\n\n将更改 %d 个文件 (+%d −%d)：", (int)plan.files.size(), added, removed) + list;
  if (plan.loose) q += L"\n\n注意：补丁的上下文与当前文件不完全一致，是按宽松方式匹配的，应用后请检查。";
  q += L"\n\n应用后可以在“源代码管理”里查看这些更改，并按块丢弃。";
  if (g_wb->Ask(q, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;

  std::vector<wstring> crlf;  // files to bring back to CRLF
  for (auto& f : plan.files) {
    if (f.created || f.deleted || f.binary) continue;
    string raw;
    if (ReadAll(Abs(plan, f), raw, 64u << 20) && PureCrlf(raw)) crlf.push_back(Abs(plan, f));
  }
  HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
  ProcResult r = Git(plan.cwd, L"apply " + plan.args, &diff);
  if (r.ok())
    for (auto& p : crlf) {
      string raw;
      if (ReadAll(p, raw, 64u << 20) && !PureCrlf(raw)) WriteAtomic(p, ToCrlf(raw));
    }
  SetCursor(old);
  git::Refresh(g_wb->root);
  if (!r.ok()) {  // (the files changed between the check and now; git applies all of a patch or none of it)
    g_wb->Ask(L"应用补丁失败，没有做任何更改：\n\n" + FirstLines(Trim(Widen(r.err)), 10), MB_OK | MB_ICONWARNING);
    return;
  }
  g_wb->Notify(Format(L"已应用补丁：%d 个文件 (+%d −%d)", (int)plan.files.size(), added, removed));
}

void ApplyFromClipboard() {
  wstring text = GetClipboardText(g_wb->hwnd);
  if (Trim(text).empty()) {
    g_wb->Notify(L"剪贴板里没有文本。", 1);
    return;
  }
  Apply(text);
}

// Untracked files are part of what was changed (a new file is often the very thing to review), but `git diff`
// leaves them out; each is added as a "new file" diff. Large files are skipped, and no more than kMaxUntracked.
const int kMaxUntracked = 200;
const uint64_t kMaxUntrackedBytes = 512 * 1024;

string Diff(int which, wstring* err, int* skipped) {
  if (skipped) *skipped = 0;
  git::StatePtr st = git::Current();
  if (!st || !st->repo) {
    if (err) *err = L"当前文件夹不是 Git 仓库。";
    return {};
  }
  const wchar_t* args = which == 0 ? L"diff" : which == 1 ? L"diff --cached" : L"diff HEAD";
  ProcResult r = Git(st->top, wstring(args) + L" --no-color --no-ext-diff");
  if (!r.ok()) {
    if (err) *err = Trim(Widen(r.err));
    return {};
  }
  string out = std::move(r.out);
  if (which == 1) return out;
  int n = 0;
  for (auto& c : st->changes) {
    if (c.x != L'?') continue;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(c.path.c_str(), GetFileExInfoStandard, &fa) || (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
    uint64_t size = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    if (size > kMaxUntrackedBytes || n >= kMaxUntracked) {
      if (skipped) ++*skipped;
      continue;
    }
    n++;
    wstring rel = Slashes(PathRel(c.path, st->top));
    // (exit code 1 means "they differ", which a new file always does)
    ProcResult u = Git(st->top, L"diff --no-color --no-ext-diff --no-index -- /dev/null " + QuoteArg(rel));
    if (u.code == 1 || u.code == 0) out += u.out;
    else if (skipped) ++*skipped;
  }
  return out;
}

void CopyChanges() {
  git::StatePtr st = git::Current();
  if (!st || !st->repo) {
    g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
    return;
  }
  int staged = 0, unstaged = 0, untracked = 0;
  for (auto& c : st->changes) {
    if (c.x == L'?') untracked++;
    else {
      if (c.Staged()) staged++;
      if (c.Unstaged()) unstaged++;
    }
  }
  auto copy = [](int which) {
    wstring err;
    int skipped = 0;
    string d = Diff(which, &err, &skipped);
    if (d.empty()) {
      g_wb->Notify(err.empty() ? L"没有可复制的更改。" : L"无法生成补丁: " + err, 1);
      return;
    }
    int files = 0;
    for (auto l : Lines(d))
      if (StartsWith(l, "diff --git ")) files++;
    if (SetClipboardText(g_wb->hwnd, Widen(d)))
      g_wb->Notify(Format(L"已复制补丁：%d 个文件，%d KB", files, (int)((d.size() + 1023) / 1024)) +
                   (skipped ? Format(L"（跳过了 %d 个过大或无法读取的新文件）", skipped) : L""));
  };
  wstring note = untracked ? Format(L"含 %d 个未跟踪的新文件", untracked) : L"";
  std::vector<PickItem> items;
  auto add = [&](const wchar_t* label, const wstring& desc, int which) {
    PickItem it;
    it.label = label;
    it.desc = desc;
    it.accept = [copy, which] { copy(which); };
    items.push_back(std::move(it));
  };
  add(L"工作区的更改（未暂存）", Format(L"%d 个文件", unstaged) + (note.empty() ? L"" : L" · " + note), 0);
  add(L"已暂存的更改", Format(L"%d 个文件", staged), 1);
  add(L"全部更改（相对上次提交）", note, 2);
  g_wb->quick->OpenList(L"把哪些更改复制为补丁（可粘贴给 Claude / ChatGPT 审阅）", std::move(items), unstaged ? 0 : staged ? 1 : 2);
}

}  // namespace patch
