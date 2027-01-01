// Branch comparison in the Source Control view: everything the current branch changes compared with another
// branch or tag, like a pull request's "files changed", locally. From the merge base of the two to the working
// tree (uncommitted and untracked files included: what the branch would bring while an assistant is still at
// work) or to HEAD ("committed only"). Nothing here changes the repository: reading git commands only, all of
// them on worker threads; results are dropped when the comparison or the repository changed meanwhile.
#include "scm.h"

#include "proc.h"
#include "quickpick.h"
#include "chrome.h"
#include "imagecmp.h"
#include "imageview.h"
#include "workbench.h"
#include "settings.h"
#include "textio.h"

namespace {
constexpr int kShow = 2000;        // file rows shown at first (and added by each "show more")
constexpr int kParseCap = 20000;   // changed files kept at most (the count says how many there are)
constexpr int kCountCap = 3000;    // untracked files whose lines are counted
constexpr uint64_t kMaxBytes = 32ull << 20;  // larger files are not compared
constexpr wchar_t kCompareIcon = 0xEAFD;  // codicon "git-compare"
constexpr wchar_t kTagIcon = 0xEA66;      // codicon "tag"
const wchar_t* const kGit = L"--no-optional-locks ";  // never touch the index (no refresh loop with the watcher)

wstring Slash(wstring p) {
  std::replace(p.begin(), p.end(), L'\\', L'/');
  return p;
}

wstring Back(wstring p) {
  std::replace(p.begin(), p.end(), L'/', L'\\');
  return p;
}

// NUL-separated tokens of `-z` output.
std::vector<string> Tokens(const string& o) {
  std::vector<string> v;
  for (size_t p = 0; p < o.size();) {
    size_t e = o.find('\0', p);
    if (e == string::npos) e = o.size();
    v.push_back(o.substr(p, e - p));
    p = e + 1;
  }
  return v;
}

int Rank(wchar_t l) {  // the decoration a folder shows for what is below it
  switch (l) {
    case L'M': return 4;
    case L'R': return 3;
    case L'A': return 3;
    case L'D': return 1;
  }
  return 0;
}
}  // namespace

struct ScmView::CmpNode {
  wstring name;
  std::map<wstring, std::unique_ptr<CmpNode>> dirs;  // key: lower-case name
  std::vector<std::pair<wstring, int>> files;        // (lower-case name, index into cmp_.files)
  wchar_t best = 0;
  int count = 0;
};

bool ScmView::CompareActive() const {
  return !cmp_.ref.empty() && state_ && state_->repo && IEq(cmp_.top, state_->top);
}

// ---------------------------------------------------------------- computing (worker thread)
std::shared_ptr<ScmView::Cmp> ScmView::ComputeCompare(const wstring& top, const wstring& ref, bool committed, const ViewedMap& marks) {
  auto c = std::make_shared<Cmp>();
  ULONGLONG t0 = GetTickCount64();
  struct Timer {
    Cmp* c;
    ULONGLONG t0;
    ~Timer() { c->ms = (int)(GetTickCount64() - t0); }
  } timer{c.get(), t0};
  c->top = top, c->ref = ref, c->committed = committed;
  auto git = [&](const wstring& args) { return Git(top, kGit + args); };
  auto fail = [&](int status, const wstring& what) {
    c->status = status;
    c->raw = std::to_string(status) + Narrow(what);
    return c;
  };
  // the ref, HEAD and the current branch's name ("HEAD" when detached) in one call; when it fails, which one
  ProcResult rp = git(L"rev-parse " + QuoteArg(ref + L"^{commit}") + L" HEAD --abbrev-ref HEAD");
  auto ids = Split(Trim(Widen(rp.out)), L'\n');
  if (!rp.ok() || ids.size() < 3) {
    ProcResult rr = git(L"rev-parse --verify --quiet " + QuoteArg(ref + L"^{commit}"));
    return fail(!rr.ok() || Trim(Widen(rr.out)).empty() ? kCmpGone : kCmpNoHead, L"");
  }
  c->refHash = Trim(ids[0]), c->head = Trim(ids[1]), c->headName = Trim(ids[2]);
  if (c->headName == L"HEAD") c->headName.clear();
  ProcResult mb = git(L"merge-base " + c->refHash + L" " + c->head);
  c->base = Trim(Widen(mb.out));
  if (mb.code == 1 && c->base.empty()) return fail(kCmpUnrelated, c->refHash);
  if (!mb.ok() || c->base.empty()) {
    c->message = Trim(Widen(mb.err));
    return fail(kCmpFailed, c->message);
  }
  ProcResult cnt = git(L"rev-list --left-right --count " + c->refHash + L"..." + c->head);
  if (auto f = Split(Trim(Widen(cnt.out)), L'\t'); cnt.ok() && f.size() >= 2) {
    c->behind = _wtoi(f[0].c_str());  // left: only on the ref
    c->ahead = _wtoi(f[1].c_str());   // right: only on HEAD
  } else {  // (0 and 0 would say that both are the same commit)
    c->message = Trim(Widen(cnt.err));
    return fail(kCmpFailed, c->message);
  }
  wstring range = committed ? c->base + L" " + c->head : c->base;
  // the raw entries (status, modes: submodules) first, then the line counts, in one call
  ProcResult raw = git(L"diff --raw --numstat -z -M --no-abbrev --no-ext-diff --no-textconv " + range);
  if (!raw.ok()) {
    c->message = Trim(Widen(raw.err));
    return fail(kCmpFailed, c->message);
  }
  c->raw = Narrow(c->refHash + L" " + c->head + L" " + c->base + L" " + c->headName) + "\x01" + raw.out;
  // ":100644 100644 <sha> <sha> M\0path\0" or ":... R087\0old\0new\0"
  auto tok = Tokens(raw.out);
  size_t i = 0;
  while (i < tok.size()) {
    const string& h = tok[i];
    if (h.size() < 2 || h[0] != ':') break;  // the line counts follow
    auto parts = Split(Widen(h.substr(1)), L' ');
    if (parts.size() < 5 || parts[4].empty()) {
      i++;
      continue;
    }
    wchar_t st = parts[4][0];
    bool two = st == L'R' || st == L'C';
    if (i + (two ? 2 : 1) >= tok.size()) break;
    c->total++;
    if ((int)c->files.size() < kParseCap) {
      CmpFile f;
      f.letter = st == L'A' || st == L'D' || st == L'R' ? st : st == L'C' ? L'A' : L'M';  // T, U, X: modified
      if (two) f.orig = Back(Widen(tok[i + 1]));
      f.path = Back(Widen(tok[i + (two ? 2 : 1)]));
      f.submodule = parts[0] == L"160000" || parts[1] == L"160000";
      if (f.submodule) f.oldSha = parts[2], f.newSha = parts[3];
      f.oldId = ShortId(parts[2]), f.newId = ShortId(parts[3]);
      f.fixedId = f.newId || st == L'D' || f.submodule;
      c->files.push_back(std::move(f));
    }
    i += two ? 3 : 2;
  }
  // "12\t3\tpath\0" or "12\t3\t\0old\0new\0"; binary files: "-\t-\t"
  std::unordered_map<wstring, std::pair<int, int>> counts;  // lower-case path -> (added, removed); -2: binary
  for (; i < tok.size(); i++) {
    const string& t = tok[i];
    size_t a = t.find('\t'), b = a == string::npos ? a : t.find('\t', a + 1);
    if (b == string::npos) continue;
    string path = t.substr(b + 1);
    if (path.empty()) {  // a rename: old and new follow
      if (i + 2 >= tok.size()) break;
      path = tok[i + 2];
      i += 2;
    }
    bool bin = t[0] == '-';
    counts[Lower(Back(Widen(path)))] = bin ? std::make_pair(-2, -2) : std::make_pair(atoi(t.c_str()), atoi(t.c_str() + a + 1));
  }
  for (auto& f : c->files) {
    auto it = counts.find(Lower(f.path));
    if (it == counts.end()) continue;
    if (it->second.first == -2) f.binary = !f.submodule;
    else f.add = it->second.first, f.del = it->second.second;
  }
  // untracked files belong to what the branch brings while it is being worked on: listed as added
  if (!committed) {
    ProcResult un = git(L"ls-files -z --others --exclude-standard");
    std::unordered_map<wstring, size_t> at;
    for (size_t i = 0; i < c->files.size(); i++) at[Lower(c->files[i].path)] = i;
    string sizes;
    int counted = 0;
    for (auto& t : Tokens(un.out)) {
      if (t.empty() || t.back() == '/') continue;  // a nested repository
      CmpFile f;
      f.letter = L'A';
      f.untracked = true;
      f.path = Back(Widen(t));
      wstring abs = PathJoin(top, f.path);
      if (counted++ < kCountCap) {
        uint64_t n = FileSize(abs);
        string data;
        if (n <= kMaxBytes && ReadAll(abs, data)) {
          if (data.find('\0') < 8000) f.binary = true;  // git's test
          else {
            f.add = (int)std::count(data.begin(), data.end(), '\n') + (!data.empty() && data.back() != '\n');
            f.del = 0;
          }
        }
      }
      sizes += t + ":" + std::to_string(f.add) + (f.binary ? "b" : "") + "\n";
      // removed from the index but still on disk (git rm --cached): one row, changed
      if (auto it = at.find(Lower(f.path)); it != at.end()) {
        CmpFile& old = c->files[it->second];
        old.letter = L'M', old.untracked = true, old.add = old.del = -1, old.binary = f.binary;
        old.newId = 0, old.fixedId = false;
        continue;
      }
      c->total++;
      if ((int)c->files.size() < kParseCap) c->files.push_back(std::move(f));
    }
    c->raw += "\x01" + sizes;
  }
  std::sort(c->files.begin(), c->files.end(),
            [](const CmpFile& a, const CmpFile& b) { return Lower(Slash(a.path)) < Lower(Slash(b.path)); });
  for (auto& f : c->files) {
    c->add += std::max(0, f.add);
    c->del += std::max(0, f.del);
  }
  ApplyViewed(*c, marks);
  return c;
}

// ---------------------------------------------------------------- state
void ScmView::LoadCompare() {
  if (!CompareActive()) return;
  if (cmpBusy_) {
    cmpAgain_ = true;
    return;
  }
  cmpBusy_ = true;
  int gen = cmpGen_;
  wstring top = cmp_.top, ref = cmp_.ref;
  bool committed = cmp_.committed;
  LoadViewed();
  StartJob([this, gen, top, ref, committed, marks = viewed_] {
    auto res = ComputeCompare(top, ref, committed, marks);
    RunOnUI([this, res, gen] {
      cmpBusy_ = false;
      ApplyCompare(res, gen);
      if (cmpAgain_) {
        cmpAgain_ = false;
        LoadCompare();
      }
    });
  }, [this, gen, top, ref, committed] {
    cmpBusy_ = cmpAgain_ = false;  // (the next refresh asks again)
    auto res = std::make_shared<Cmp>();
    res->top = top, res->ref = ref, res->committed = committed;
    res->status = kCmpFailed, res->message = kNoMemText;
    if (!cmp_.loaded) ApplyCompare(res, gen);
  });
}

void ScmView::ApplyCompare(std::shared_ptr<Cmp> res, int gen) {
  // a result for another comparison, mode or repository than the one shown now: dropped
  if (gen != cmpGen_ || !CompareActive() || !IEq(res->top, cmp_.top) || res->ref != cmp_.ref || res->committed != cmp_.committed)
    return;
  if (res->status == kCmpGone) {
    wstring ref = cmp_.ref;
    bool was = cmp_.seen;
    CloseCompare();
    g_wb->Notify(was ? L"“" + ref + L"”已不存在 (分支或标签已被删除)，比较已关闭。" : L"找不到分支或标签“" + ref + L"”。", 1);
    return;
  }
  if (cmp_.loaded && res->raw == cmp_.raw) return;  // nothing moved
  ULONGLONG t0 = GetTickCount64();
  bool first = !cmp_.loaded;
  res->loaded = res->seen = true;
  cmp_ = std::move(*res);
  if (first) {
    if (cmp_.status != kCmpOk) g_wb->Notify(CompareInfo(), 1);
    else if (cmp_.total == 0) g_wb->Notify(L"与 " + cmp_.ref + (cmp_.committed ? L" 相比，已提交的内容没有差异。" : L" 相比没有差异。"));
  }
  BuildRows();
  if (sel_ >= (int)rows_.size()) sel_ = (int)rows_.size() - 1;
  ClampScroll();
  cmpApplyMs_ = (int)(GetTickCount64() - t0);
  Invalidate();
}

void ScmView::StartCompare(const wstring& refIn) {
  wstring ref = Trim(refIn);
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  if (ref.empty() || ref[0] == L'-' || ref.find_first_of(L" \t\r\n") != wstring::npos)
    return g_wb->Notify(L"无效的分支或标签名称: " + ref, 1);
  wstring key = Lower(state_->top);
  bool committed = false;
  if (auto it = cmpSpecs_.find(key); it != cmpSpecs_.end()) committed = it->second.second;  // keeps the mode
  cmp_ = Cmp();
  cmp_.top = state_->top, cmp_.ref = ref, cmp_.committed = committed;
  cmpSpecs_[key] = {ref, committed};
  cmpGen_++;
  cmpCap_ = 0;
  collapsed_.erase(L"c|" + key);
  BuildRows();
  for (int i = 0; i < (int)rows_.size(); i++)
    if (rows_[i].kind == kCompare) {
      sel_ = i;
      EnsureRowVisible(std::min(i + 1, (int)rows_.size() - 1));  // the header and its info line
      EnsureRowVisible(i);
    }
  LoadCompare();
  Invalidate();
}

void ScmView::CloseCompare() {
  if (cmp_.ref.empty()) return;
  if (state_) cmpSpecs_.erase(Lower(state_->top));
  wstring top = cmp_.top;
  cmp_ = Cmp();
  cmp_.top = top;
  cmpGen_++;
  cmpCap_ = 0;
  BuildRows();
  if (sel_ >= (int)rows_.size()) sel_ = (int)rows_.size() - 1;
  ClampScroll();
  Invalidate();
}

void ScmView::SetCompareMode(bool committed) {
  if (!CompareActive() || cmp_.committed == committed) return;
  Cmp next;
  next.top = cmp_.top, next.ref = cmp_.ref, next.committed = committed, next.seen = cmp_.seen;
  cmp_ = std::move(next);
  cmpSpecs_[Lower(cmp_.top)] = {cmp_.ref, committed};
  cmpGen_++;
  BuildRows();
  if (sel_ >= (int)rows_.size()) sel_ = (int)rows_.size() - 1;
  ClampScroll();
  LoadCompare();
  Invalidate();
}

// ---------------------------------------------------------------- the pick list
void ScmView::PickCompare() {
  if (!state_ || !state_->repo) return g_wb->Notify(L"当前文件夹不是 Git 仓库。", 1);
  wstring top = state_->top, current = state_->detached ? L"" : state_->branch, upstream = state_->upstream;
  StartJob([this, top, current, upstream] {
    struct Ref {
      wstring name, date, subject, role;
      int kind = 0;  // 0 local, 1 remote, 2 tag
      int rank = 0;
      int ahead = -1, behind = -1;
      bool unrelated = false;
    };
    std::vector<Ref> refs;
    ProcResult head = Git(top, wstring(kGit) + L"rev-parse --verify --quiet HEAD");
    ProcResult r = Git(top, wstring(kGit) + L"for-each-ref --sort=-committerdate "
                            L"--format=%(refname)%09%(symref)%09%(committerdate:relative)%09%(subject) refs/heads refs/remotes refs/tags");
    std::unordered_set<wstring> defaults;  // targets of refs/remotes/<remote>/HEAD
    for (auto& line : Split(Widen(r.out), L'\n')) {
      auto f = Split(line, L'\t');
      if (f.size() < 3 || f[0].empty()) continue;
      Ref x;
      if (IStarts(f[0], L"refs/heads/")) x.kind = 0, x.name = f[0].substr(11);
      else if (IStarts(f[0], L"refs/remotes/")) x.kind = 1, x.name = f[0].substr(13);
      else if (IStarts(f[0], L"refs/tags/")) x.kind = 2, x.name = f[0].substr(10);
      else continue;
      if (!f[1].empty()) {  // origin/HEAD -> origin/main
        if (IStarts(f[1], L"refs/remotes/")) defaults.insert(f[1].substr(13));
        continue;
      }
      if (x.kind == 0 && x.name == current) continue;  // the branch itself
      x.date = f[2];
      for (size_t i = 3; i < f.size(); i++) x.subject += (i > 3 ? L" " : L"") + f[i];
      refs.push_back(std::move(x));
    }
    bool anyDefault = false;
    for (auto& x : refs) anyDefault = anyDefault || (x.kind == 1 && defaults.count(x.name));
    for (auto& x : refs) {
      wstring leaf = x.name.substr(x.name.rfind(L'/') == wstring::npos ? 0 : x.name.rfind(L'/') + 1);
      bool mainName = IEq(leaf, L"main") || IEq(leaf, L"master");
      if (x.kind == 1 && (defaults.count(x.name) || (!anyDefault && mainName && IStarts(x.name, L"origin/")))) {
        x.rank = IStarts(x.name, L"origin/") ? 0 : 1;
        x.role = L"远程默认分支";
      } else if (x.kind == 0 && mainName) {
        x.rank = 2;
        x.role = L"主分支";
      } else if (!upstream.empty() && x.kind == 1 && x.name == upstream) {
        x.rank = 3;
        x.role = L"上游";
      } else x.rank = x.kind == 0 ? 10 : x.kind == 1 ? 20 : 30;
    }
    std::stable_sort(refs.begin(), refs.end(), [](const Ref& a, const Ref& b) { return a.rank < b.rank; });
    // how far apart: for the first few (each is one rev-list)
    if (head.ok())
      for (size_t i = 0; i < refs.size() && i < 8; i++) {
        ProcResult c = Git(top, wstring(kGit) + L"rev-list --left-right --count " + QuoteArg(refs[i].name + L"...HEAD"));
        if (auto f = Split(Trim(Widen(c.out)), L'\t'); c.ok() && f.size() >= 2)
          refs[i].behind = _wtoi(f[0].c_str()), refs[i].ahead = _wtoi(f[1].c_str());
        // both sides having commits of their own can also mean there is no common ancestor at all
        if (refs[i].ahead > 0 && refs[i].behind > 0)
          refs[i].unrelated = Git(top, wstring(kGit) + L"merge-base " + QuoteArg(refs[i].name) + L" HEAD").code == 1;
      }
    bool noHead = !head.ok();
    RunOnUI([this, top, refs, noHead, current] {
      if (!state_ || !IEq(state_->top, top)) return;  // another repository was selected meanwhile
      if (noHead) return g_wb->Notify(L"当前分支还没有提交，无法比较。", 1);
      std::vector<PickItem> items;
      int lastGroup = -1;
      for (auto& x : refs) {
        PickItem it;
        it.label = x.name;
        it.icon = x.kind == 0 ? ic::Branch : x.kind == 1 ? ic::CloudDown : kTagIcon;
        wstring d = x.role;
        if (x.ahead >= 0) {
          wstring ab = x.unrelated                         ? L"不相关的历史 (没有共同的祖先)"
                       : x.ahead == 0 && x.behind == 0 ? L"与当前分支相同"
                                                      : Format(L"当前分支领先 %d、落后 %d", x.ahead, x.behind);
          d += (d.empty() ? L"" : L" · ") + ab;
        }
        it.desc = d;
        it.detail = x.date + (x.subject.empty() ? L"" : L" · " + x.subject);
        int group = x.rank < 10 ? 0 : x.rank;
        it.separatorAbove = lastGroup >= 0 && group != lastGroup;
        lastGroup = group;
        wstring name = x.name;
        it.accept = [this, name] { StartCompare(name); };
        items.push_back(std::move(it));
      }
      if (items.empty()) return g_wb->Notify(L"没有其他分支或标签可以比较。", 1);
      wstring who = current.empty() ? wstring(L"HEAD") : current;
      g_wb->quick->OpenList(L"选择要与 " + who + L" 比较的分支或标签 (显示从共同祖先起的全部更改)", std::move(items));
    });
  }, [] { TellNoMemory(L"无法读取分支和标签"); });
}

std::vector<wstring> ScmView::CompareRefsOf(const LogCommit& c) const {
  std::vector<wstring> v;
  for (auto& rf : c.refList)
    if ((rf.kind == kRefBranch || rf.kind == kRefRemote || rf.kind == kRefTag) && v.size() < 50) v.push_back(rf.name);
  return v;
}

// ---------------------------------------------------------------- rows
void ScmView::EmitCompareTree(int repo, const CmpNode& n, const wstring& prefix, int depth) {
  for (auto& [k, d0] : n.dirs) {
    const CmpNode* d = d0.get();
    Row r;
    r.kind = kCompareFolder, r.repo = repo, r.group = 4, r.depth = depth;
    r.label = d->name;
    r.folder = prefix + d->name;
    while (d->files.empty() && d->dirs.size() == 1) {  // single-child chains in one row, as elsewhere
      d = d->dirs.begin()->second.get();
      r.label += L"/" + d->name;
      r.folder += L"\\" + d->name;
    }
    r.letter = d->best, r.count = d->count;
    rows_.push_back(r);
    if (!IsCollapsed(r)) EmitCompareTree(repo, *d, r.folder + L"\\", depth + 1);
  }
  auto files = n.files;
  std::sort(files.begin(), files.end());
  for (auto& [name, idx] : files) {
    Row r;
    r.kind = kCompareFile, r.repo = repo, r.group = 4, r.depth = depth, r.change = idx;
    r.letter = cmp_.files[idx].letter;
    rows_.push_back(r);
  }
}

void ScmView::EmitCompareRows(int repo) {
  if (!CompareActive()) return;
  Row h;
  h.kind = kCompare, h.repo = repo, h.group = 4, h.count = cmp_.total;
  rows_.push_back(h);
  if (IsCollapsed(h)) return;
  Row info;
  info.kind = kCompareInfo, info.repo = repo, info.group = 4, info.depth = 1;
  rows_.push_back(info);
  if (!cmp_.loaded || cmp_.status != kCmpOk) return;
  int shown = std::min((int)cmp_.files.size(), kShow + cmpCap_);
  if (!tree_) {
    for (int i = 0; i < shown; i++) {
      Row r;
      r.kind = kCompareFile, r.repo = repo, r.group = 4, r.depth = 1, r.change = i;
      r.letter = cmp_.files[i].letter;
      rows_.push_back(r);
    }
  } else {
    CmpNode root;
    for (int i = 0; i < shown; i++) {
      const CmpFile& f = cmp_.files[i];
      auto parts = Split(f.path, L'\\');
      if (parts.empty()) continue;
      wchar_t dl = f.letter == L'D' ? L'M' : f.letter;
      CmpNode* n = &root;
      for (size_t k = 0; k + 1 < parts.size(); k++) {
        auto& d = n->dirs[Lower(parts[k])];
        if (!d) {
          d = std::make_unique<CmpNode>();
          d->name = parts[k];
        }
        n = d.get();
        n->count++;
        if (Rank(dl) > Rank(n->best)) n->best = dl;
      }
      n->files.push_back({Lower(parts.back()), i});
    }
    EmitCompareTree(repo, root, L"", 1);
  }
  if (cmp_.total > shown) {
    Row m;
    m.kind = kCompareMore, m.repo = repo, m.group = 4, m.depth = 1, m.count = cmp_.total - shown;
    rows_.push_back(m);
  }
}

wstring ScmView::CompareTitle() const {
  wstring s = L"与 " + cmp_.ref + L" 比较";
  if (Multi() && state_) s += L" · " + git::RepoName(*state_);
  return s;
}

wstring ScmView::CompareInfo() const {
  if (!cmp_.loaded) return L"正在比较...";
  switch (cmp_.status) {
    case kCmpNoHead: return L"当前分支还没有提交，无法比较。";
    case kCmpUnrelated: return L"“" + cmp_.ref + L"”与当前分支没有共同的祖先 (不相关的历史)，无法比较。";
    case kCmpFailed: return L"比较失败: " + (cmp_.message.empty() ? wstring(L"git 出错") : cmp_.message);
  }
  // short (the side bar is narrow): the long form is the row's tooltip
  wstring s = cmp_.ahead == 0 && cmp_.behind == 0 ? wstring(L"与 ") + cmp_.ref + L" 是同一提交"
                                                  : Format(L"领先 %d 个提交，落后 %d 个", cmp_.ahead, cmp_.behind);
  s += cmp_.committed ? L" · 仅已提交" : L" · 含未提交的更改";
  if (cmp_.total == 0) s += L" · 没有差异";
  return s;
}

wstring ScmView::CompareTip() const {
  if (!cmp_.loaded || cmp_.status != kCmpOk) return CompareInfo();
  wstring who = cmp_.headName.empty() ? wstring(L"HEAD (分离)") : cmp_.headName;
  wstring s = L"比较“" + who + L"”与“" + cmp_.ref + L"”：从共同祖先 (合并基础 " + cmp_.base.substr(0, 7) + L") 到" +
              (cmp_.committed ? L" HEAD 的已提交更改 (不含未提交的更改)。" : L"工作区，包括已暂存、未暂存和未跟踪的更改。");
  if (cmp_.ahead == 0 && cmp_.behind == 0) s += L"\n两者指向同一提交。";
  else s += Format(L"\n%s 领先 %d 个提交 (只在 %s 上)，落后 %d 个 (只在 %s 上)。", who.c_str(), cmp_.ahead, who.c_str(), cmp_.behind,
                   cmp_.ref.c_str());
  s += Format(L"\n%d 个文件，+%d −%d 行。", cmp_.total, cmp_.add, cmp_.del);
  return s;
}

void ScmView::PaintCompareRow(Canvas& c, const Row& r, float y, float x0, bool showActions) {
  const Theme& t = g_theme;
  const float rh = RowH();
  auto* ui = gfx::Fmt(gfx::Role::UI);
  auto* smallF = gfx::Fmt(gfx::Role::UISmall);
  std::vector<wchar_t> icons;
  RowActions(r, icons);
  float lim = W() - 14 - (showActions && !icons.empty() ? icons.size() * 22.f + 4 : 0.f);
  // draws `s` at x when it fits (cut otherwise); returns where the next piece starts
  auto piece = [&](const wstring& s, float x, D2D1_COLOR_F col, IDWriteTextFormat* f) {
    if (x >= lim - 4) return lim;
    float w = gfx::TextWidth(s, f) + 1;
    c.Text(s, x, y, std::max(0.f, std::min(w + 1, lim - x)), rh, col, f);
    return x + w;
  };
  switch (r.kind) {
    case kCompare: {
      c.Icon(kCompareIcon, x0 + 24, y + rh / 2, t.fg, gfx::Role::IconSmall);
      float x = piece(CompareTitle(), x0 + 34, t.fg, gfx::Fmt(gfx::Role::UIBold));
      if (cmp_.loaded && cmp_.status == kCmpOk) {
        x = piece(Format(L" · %d 个文件", cmp_.total), x, t.fgMuted, smallF);
        if (int n = ViewedCount()) x = piece(Format(L" · 已看 %d", n), x, t.fgMuted, smallF);
        if (cmp_.add || cmp_.del) {
          x = piece(Format(L"  +%d", cmp_.add), x, t.gitAdded, smallF);
          piece(Format(L" −%d", cmp_.del), x, t.gitDeleted, smallF);
        }
      }
      break;
    }
    case kCompareInfo: {
      bool bad = cmp_.loaded && cmp_.status != kCmpOk;
      wchar_t g = !cmp_.loaded ? ic::Sync : bad ? ic::Warning : cmp_.committed ? ic::GitCommit : ic::Edit;
      c.Icon(g, x0 + 16, y + rh / 2, bad ? t.gitConflict : t.fgMuted, gfx::Role::IconSmall);
      c.Text(CompareInfo(), x0 + 28, y, std::max(0.f, lim - x0 - 28), rh, bad ? t.fg : t.fgMuted, smallF);
      break;
    }
    case kCompareFolder: {
      c.Text(r.label, x0 + 16, y, std::max(0.f, lim - x0 - 16 - 16), rh, t.fg, ui);
      if (!showActions && r.letter) c.FillRound(W() - 21, y + rh / 2 - 3, 6, 6, 3, git::DecoColor(r.letter));
      break;
    }
    case kCompareMore: {
      bool more = (int)cmp_.files.size() > kShow + cmpCap_;
      wstring s = more ? Format(L"还有 %d 个文件未显示，点击显示更多...", r.count)
                       : Format(L"还有 %d 个文件 (更改过多，未加载)", r.count);
      c.Text(s, x0 + 16, y, std::max(0.f, lim - x0 - 16), rh, t.fgMuted, ui);
      break;
    }
    case kCompareFile: {
      const CmpFile& f = cmp_.files[r.change];
      D2D1_COLOR_F col = git::DecoColor(r.letter);
      const bool read = f.viewed == 1;
      c.Icon(read ? ic::Check : f.submodule ? ic::Repo : ic::File, x0 + 16, y + rh / 2, read ? t.gitAdded : t.fgMuted, gfx::Role::IconSmall);
      float nx = x0 + 28;
      float textLim = lim;
      if (!showActions) {  // decoration letter, and the line counts left of it
        c.Text(wstring(1, r.letter), W() - 26, y, 16, rh, col, ui, DWRITE_TEXT_ALIGNMENT_CENTER);
        float cx = W() - 28;
        auto rightText = [&](const wstring& s, D2D1_COLOR_F cc) {
          float w = gfx::TextWidth(s, smallF) + 1;
          if (cx - w < nx + 40) return;
          cx -= w;
          c.Text(s, cx, y, w + 1, rh, cc, smallF);
        };
        if (f.submodule) rightText(L"子模块", t.fgMuted);
        else if (f.binary) rightText(L"二进制", t.fgMuted);
        else if (f.add >= 0) {
          rightText(Format(L"−%d", f.del), f.del ? t.gitDeleted : t.fgMuted);
          rightText(Format(L"+%d ", f.add), f.add ? t.gitAdded : t.fgMuted);
        }
        if (f.viewed == 2) rightText(L"看过后有改动 ", t.gitModified);
        textLim = cx - 6;
      }
      if (read) col = t.fgMuted;
      wstring name = PathName(f.path);
      float nw = gfx::TextWidth(name, ui);
      bool del = r.letter == L'D';
      c.Text(name, nx, y, std::max(0.f, textLim - nx), rh, del && !read ? t.gitDeleted : col, ui);
      if (del) c.Line(nx, y + rh / 2, nx + std::max(0.f, std::min(nw, textLim - nx)), y + rh / 2, read ? t.fgMuted : t.gitDeleted);
      wstring sub = tree_ ? wstring() : PathParent(f.path);
      if (!f.orig.empty()) sub += (sub.empty() ? L"← " : L"  ← ") + Slash(f.orig);
      if (!sub.empty() && nx + nw + 8 < textLim)
        c.Text(sub, nx + nw + 6, y, textLim - (nx + nw + 6), rh, t.fgMuted, smallF);
      break;
    }
    default: break;
  }
}

// ---------------------------------------------------------------- opening a file of the comparison
// The same as two pictures, when they are (binary files). False: they are not.
bool ScmView::OpenCompareImage(const CmpFile& f, bool pin) {
  const wstring before = Slash(f.orig.empty() ? f.path : f.orig), after = Slash(f.path), abs = PathJoin(cmp_.top, f.path);
  if (!IsImagePath(before) && !IsImagePath(after)) return false;
  imgcmp::Spec s;
  s.title = git::RenameTitle(f.orig, f.path) + L" (" + cmp_.ref + L" ↔ " + (cmp_.committed ? L"HEAD" : L"工作区") + L")";
  s.leftLabel = before + L" (" + cmp_.ref + L" · 合并基础 " + cmp_.base.substr(0, 7) + L")";
  s.rightLabel = after + (cmp_.committed ? L" (HEAD " + cmp_.head.substr(0, 7) + L")" : wstring(L" (工作区)"));
  s.key = L"img:cmp:" + Lower(cmp_.top) + L"|" + cmp_.ref + (cmp_.committed ? L"|c|" : L"|w|") + Lower(after);
  s.left = imgcmp::GitReader(cmp_.top, cmp_.base + L":" + before);
  s.right = cmp_.committed ? imgcmp::GitReader(cmp_.top, cmp_.head + L":" + after) : imgcmp::FileReader(abs);
  if (!cmp_.committed) s.watch.assign(1, abs);
  s.preview = !pin;
  imgcmp::Open(std::move(s));
  return true;
}

void ScmView::OpenCompareFile(const CmpFile& f0, bool pin) {
  if (!CompareActive() || !cmp_.loaded || cmp_.status != kCmpOk) return;
  const CmpFile f = f0;  // a copy: a refresh may replace the list
  const wstring top = cmp_.top, ref = cmp_.ref, base = cmp_.base, head = cmp_.head;
  const bool committed = cmp_.committed;
  const wstring abs = PathJoin(top, f.path), name = PathName(f.path);
  if (f.submodule) {  // the commits between the two it points to (the working tree side: what it has checked out)
    auto real = [](const wstring& s) { return s.empty() || s.find_first_not_of(L'0') == wstring::npos ? wstring() : s; };
    wstring from = real(f.oldSha), to = real(f.newSha);
    if (to.empty() && !committed && f.letter != L'D') to = git::RepoAt(abs)->headOid;
    return ShowSubmoduleRange(abs, Slash(f.path), name + L" (子模块 · " + ref + L" ↔ " + (committed ? L"HEAD" : L"工作区") + L")",
                              from, to, ref + L" (合并基础) 记录的提交", committed ? L"HEAD 记录的提交" : L"工作区中的提交");
  }
  if (f.binary) {
    if (OpenCompareImage(f, pin)) return;
    return g_wb->Notify(L"“" + name + L"”是二进制文件，无法显示文本差异。", 1);
  }
  const wstring before = Slash(f.orig.empty() ? f.path : f.orig), after = Slash(f.path);
  const wstring title = git::RenameTitle(f.orig, f.path) + L" (" + ref + L" ↔ " + (committed ? L"HEAD" : L"工作区") + L")";
  const wstring leftLabel = before + L" (" + ref + L" · 合并基础 " + base.substr(0, 7) + L")";
  const wstring rightLabel = after + (committed ? L" (HEAD " + head.substr(0, 7) + L")" : wstring(L" (工作区)"));
  const wstring key = CompareKey(f);
  if (!settings::GetBool(L"diff", L"sideBySide", true)) {  // git's unified diff
    wstring args;
    if (f.untracked && f.letter == L'A') args = wstring(kGit) + L"diff --no-index -- /dev/null " + QuoteArg(after);
    else {
      args = wstring(kGit) + L"diff -M " + base + (committed ? L" " + head : L"") + L" -- " + QuoteArg(after);
      if (!f.orig.empty()) args += L" " + QuoteArg(before);
    }
    GitAsync(top, args, [title, leftLabel, rightLabel](ProcResult s) {
      if (TellNoMemory(s, L"无法读取差异")) return;
      if (s.out.empty()) g_wb->Notify(L"此文件没有可显示的差异。", 1);
      else g_wb->OpenVirtual(title, s.out, L"diff", leftLabel + L" ↔ " + rightLabel);
    });
    return;
  }
  int gen = cmpGen_;
  StartJob([=] {
    // 0: ok, 1: binary, 2: too large
    auto sides = std::make_shared<std::pair<string, string>>();
    int problem = 0;
    uint64_t big = 0;
    auto blob = [&](const wstring& spec, string& out) {
      ProcResult p = Git(top, wstring(kGit) + L"show " + QuoteArg(spec));
      if (!p.ok()) return true;  // not in that tree: empty
      if (p.out.size() > kMaxBytes) {
        problem = 2, big = p.out.size();
        return false;
      }
      if (!DecodeText(p.out, out)) {
        problem = 1;
        return false;
      }
      return true;
    };
    bool ok = f.letter == L'A' || blob(base + L":" + before, sides->first);
    if (ok && f.letter != L'D') {
      if (committed) ok = blob(head + L":" + after, sides->second);
      else if (IsFile(abs)) {
        uint64_t n = FileSize(abs);
        string raw;
        if (n > kMaxBytes) problem = 2, big = n;
        else if (ReadAll(abs, raw) && !DecodeText(raw, sides->second)) problem = 1;
      }
    }
    RunOnUI([=] {
      if (problem == 1 && gen == cmpGen_ && OpenCompareImage(f, pin)) return;
      if (problem == 1) return g_wb->Notify(L"“" + name + L"”是二进制文件，无法显示文本差异。", 1);
      if (problem == 2) return g_wb->Notify(L"“" + name + L"”过大 (" + FormatSize(big) + L")，无法比较。", 1);
      DocPtr d = g_wb->OpenCompare(title, sides->first, sides->second, leftLabel, rightLabel, key, abs, false, !pin);
      if (!d) return;
      if (committed) {
        d->diffReload = nullptr;
        return;
      }
      // the working tree side follows the file on disk (the left side, the merge base, stays)
      string left = sides->first;
      d->diffReload = [left, abs](string& l, string& r) {
        l = left;
        r.clear();
        if (!IsFile(abs)) return true;
        if (FileSize(abs) > kMaxBytes) return false;
        string raw;
        return ReadAll(abs, raw) && DecodeText(raw, r);
      };
    });
  }, [] { TellNoMemory(L"无法打开比较"); });
}

// ---------------------------------------------------------------- menus
std::vector<ScmView::MenuItem> ScmView::CompareMenu(int r) const {
  std::vector<MenuItem> m;
  if (r < 0 || r >= (int)rows_.size()) return m;
  const Row& row = rows_[r];
  auto add = [&](UINT id, const wstring& text, const wstring& key, bool en = true, bool checked = false) {
    MenuItem it;
    it.id = id, it.text = text, it.key = key, it.enabled = en, it.checked = checked;
    m.push_back(std::move(it));
  };
  auto sep = [&] { m.push_back({}); };
  if (row.kind == kCompareFile) {
    const CmpFile& f = cmp_.files[row.change];
    bool exists = IsFile(PathJoin(cmp_.top, f.path)) || IsDir(PathJoin(cmp_.top, f.path));
    add(1, L"打开更改", L"open-changes");
    add(2, exists ? L"打开文件" : L"打开文件 - 工作区中没有这个文件", L"open-file", exists && !f.submodule);
    add(5, L"已看过\t空格", L"viewed", true, f.viewed == 1);
    sep();
    add(3, L"复制路径", L"copy-path");
    add(4, L"在文件资源管理器中显示", L"reveal", exists);
    return m;
  }
  if (row.kind == kCompareFolder) {
    bool exists = IsDir(PathJoin(cmp_.top, row.folder));
    add(3, L"复制路径", L"copy-path");
    add(4, L"在文件资源管理器中显示", L"reveal", exists);
    return m;
  }
  if (row.kind == kCompareMore) {
    add(15, L"显示更多文件", L"more", (int)cmp_.files.size() > kShow + cmpCap_);
    return m;
  }
  add(10, L"包含未提交的更改 (合并基础 ↔ 工作区)", L"mode worktree", true, !cmp_.committed);
  add(11, L"仅已提交的更改 (合并基础 ↔ HEAD)", L"mode committed", true, cmp_.committed);
  sep();
  add(12, L"更换比较对象...", L"pick");
  add(13, L"刷新", L"refresh");
  add(14, L"关闭比较", L"close");
  return m;
}

void ScmView::RunCompareItem(int r, UINT id) {
  if (r < 0 || r >= (int)rows_.size()) return;
  const Row row = rows_[r];  // a copy: actions rebuild rows_
  wstring abs;
  if (row.kind == kCompareFile) abs = PathJoin(cmp_.top, cmp_.files[row.change].path);
  else if (row.kind == kCompareFolder) abs = PathJoin(cmp_.top, row.folder);
  switch (id) {
    case 1:
      if (row.kind == kCompareFile) OpenCompareFile(cmp_.files[row.change], true);
      break;
    case 2:
      if (IsFile(abs)) g_wb->OpenFile(abs);
      else g_wb->Notify(L"该文件在工作区中不存在 (已删除或已改名)。", 1);
      break;
    case 3: SetClipboardText(hwnd, abs); break;
    case 4:
      if (IsFile(abs) || IsDir(abs)) RevealInExplorer(abs);
      break;
    case 5:
      if (row.kind == kCompareFile) SetViewed(CompareKey(cmp_.files[row.change]), cmp_.files[row.change].viewed != 1, nullptr);
      break;
    case 10: SetCompareMode(false); break;
    case 11: SetCompareMode(true); break;
    case 12: PickCompare(); break;
    case 13: LoadCompare(); break;
    case 14: CloseCompare(); break;
    case 15:
      if (row.kind == kCompareMore) OpenRow(r, false);
      break;
  }
}

void ScmView::CompareRowMenu(int r) {
  auto items = CompareMenu(r);
  const wstring id = r >= 0 && r < (int)rows_.size() ? RowId(rows_[r]) : wstring();
  if (items.empty()) return;
  HMENU m = CreatePopupMenu();
  for (auto& it : items) {
    if (it.text.empty()) {
      AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
      continue;
    }
    wstring text = it.text;
    for (size_t p = text.find(L'&'); p != wstring::npos; p = text.find(L'&', p + 2)) text.insert(p, 1, L'&');
    AppendMenuW(m, MF_STRING | (it.enabled ? 0 : MF_GRAYED) | (it.checked ? MF_CHECKED : 0), it.id, text.c_str());
  }
  POINT p;
  GetCursorPos(&p);
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  if (cmd <= 0) return;
  // (a refresh while the menu was open rebuilds the rows: the action goes to the row showing the same item)
  r = FindRow(id);
  if (r < 0) return g_wb->Notify(L"比较列表在此期间已刷新，该项已不在原处，没有执行任何操作。", 1);
  RunCompareItem(r, (UINT)cmd);
}

// ---------------------------------------------------------------- test hook: view scm compare ...
wstring ScmView::CompareRemote(const wstring& arg) {
  size_t sp = arg.find(L' ');
  wstring sub = arg.substr(0, sp), rest = sp == wstring::npos ? L"" : Trim(arg.substr(sp + 1));
  auto rowArg = [&](int& r) {
    r = _wtoi(rest.c_str());
    return r >= 0 && r < (int)rows_.size() && rows_[r].kind >= kCompare;
  };
  if (sub == L"state") {
    if (!CompareActive()) return L"off";
    const wchar_t* st[] = {L"ok", L"gone", L"nohead", L"unrelated", L"failed"};
    wstring s = Format(L"ref=%s mode=%s status=%s busy=%d collapsed=%d repo=%s\n", cmp_.ref.c_str(),
                       cmp_.committed ? L"committed" : L"worktree", cmp_.loaded ? st[cmp_.status] : L"loading", (int)cmpBusy_,
                       (int)collapsed_.count(L"c|" + Lower(cmp_.top)), cmp_.top.c_str());
    s += L"title=" + CompareTitle();
    if (cmp_.loaded && cmp_.status == kCmpOk) s += Format(L" · %d 个文件 +%d −%d", cmp_.total, cmp_.add, cmp_.del);
    s += L"\ninfo=" + CompareInfo() + L"\n";
    wstring tip = CompareTip();
    std::replace(tip.begin(), tip.end(), L'\n', L' ');
    s += L"tip=" + tip + L"\n";
    s += Format(L"ms=%d applyMs=%d rows=%d\n", cmp_.ms, cmpApplyMs_, (int)rows_.size());
    s += Format(L"base=%s head=%s branch=%s ahead=%d behind=%d files=%d loaded=%d add=%d del=%d\n", cmp_.base.c_str(),
                cmp_.head.c_str(), cmp_.headName.empty() ? L"(detached)" : cmp_.headName.c_str(), cmp_.ahead, cmp_.behind,
                cmp_.total, (int)cmp_.files.size(), cmp_.add, cmp_.del);
    for (int i = 0; i < (int)rows_.size(); i++) {
      const Row& r = rows_[i];
      if (r.kind == kCompareFolder) s += Format(L"%d folder %c %s\n", i, r.letter ? r.letter : L'-', r.folder.c_str());
      else if (r.kind == kCompareMore) s += Format(L"%d more %d\n", i, r.count);
      if (r.kind != kCompareFile) continue;
      const CmpFile& f = cmp_.files[r.change];
      s += Format(L"%d %c +%d -%d", i, f.letter, f.add, f.del);
      if (f.binary) s += L" binary";
      if (f.untracked) s += L" untracked";
      if (f.submodule) s += L" submodule";
      if (f.viewed) s += f.viewed == 1 ? L" viewed" : L" changed-since-viewed";
      s += L" " + f.path;
      if (!f.orig.empty()) s += L" <- " + f.orig;
      s += L"\n";
    }
    return s;
  }
  if (sub == L"off") return CloseCompare(), L"ok";
  if (sub == L"pick") return PickCompare(), L"ok";
  if (sub == L"refresh") return LoadCompare(), L"ok";
  if (sub == L"mode") {
    if (rest == L"worktree" || rest == L"committed") SetCompareMode(rest == L"committed");
    else if (!rest.empty()) return L"error: mode worktree|committed";
    return cmp_.committed ? L"committed" : L"worktree";
  }
  if (sub == L"more") {
    for (int i = 0; i < (int)rows_.size(); i++)
      if (rows_[i].kind == kCompareMore) return OpenRow(i, false), L"ok";
    return L"error: no more row";
  }
  if (sub == L"open") {
    int r;
    if (!rowArg(r) || rows_[r].kind != kCompareFile) return L"error: not a compared file row";
    OpenRow(r, true);
    return L"ok";
  }
  if (sub == L"menu" || sub == L"do") {
    // menu <row>: "id key | text [grayed] [checked]"; do <row> <key>: runs an item (not the clipboard one)
    size_t s2 = rest.find(L' ');
    wstring key = s2 == wstring::npos ? L"" : Trim(rest.substr(s2 + 1));
    int r;
    if (!rowArg(r)) return L"error: not a comparison row";
    auto items = CompareMenu(r);
    if (sub == L"menu") {
      wstring s;
      for (auto& it : items)
        s += it.text.empty() ? wstring(L"--------\n")
                             : Format(L"%u %s | %s%s%s\n", it.id, it.key.c_str(), it.text.c_str(), it.enabled ? L"" : L" [grayed]",
                                      it.checked ? L" [checked]" : L"");
      return s.empty() ? L"(no items)" : s;
    }
    for (auto& it : items) {
      if (it.key != key || it.text.empty()) continue;
      if (!it.enabled) return L"error: disabled: " + it.text;
      if (IStarts(it.key, L"copy")) return L"error: clipboard items are not run by the test hook";
      RunCompareItem(r, it.id);
      return L"ok";
    }
    return L"error: the menu has no item \"" + key + L"\"";
  }
  if (sub == L"ref") return StartCompare(rest), L"ok";
  if (sub.empty()) return L"error: compare <ref> | ref <ref> | off | state | mode [worktree|committed] | open <row> | menu <row> | do <row> <key> | pick | more | refresh";
  StartCompare(arg);
  return L"ok";
}
