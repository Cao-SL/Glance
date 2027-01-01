// "Viewed" marks in the branch comparison, and the comparisons' lists for diffseq.h (ScmView).
//
// A mark says that this change of the file was read: it is kept with the ids git gives both versions of the file, so
// it goes away on its own when either changes (the row then says that it changed since), and stays through staging and
// committing, which do not change them. The working version's id is asked of git only for files that have a mark.
// The store is <settings dir>\viewed\<hash of the repository>.txt; nothing is written into the repository.
#include "diffseq.h"
#include "editor.h"
#include "imagecmp.h"
#include "proc.h"
#include "scm.h"
#include "settings.h"
#include "textio.h"
#include "workbench.h"

namespace {
constexpr size_t kMaxMarks = 5000;

wstring StoreFile(const wstring& top) {
  uint32_t h = 2166136261u;
  for (wchar_t ch : Lower(top)) h = (h ^ ch) * 16777619u;
  return PathJoin(PathJoin(PathParent(settings::Path()), L"viewed"), Format(L"%08x.txt", h));
}
wstring Slash(wstring p) {
  std::replace(p.begin(), p.end(), L'\\', L'/');
  return p;
}
wstring Back(wstring p) {
  std::replace(p.begin(), p.end(), L'/', L'\\');
  return p;
}
}  // namespace

// The first 16 digits of an object id as a number; 0 for "none" (git writes zeros for a version it has no id for).
uint64_t ScmView::ShortId(std::wstring_view sha) {
  uint64_t v = 0;
  for (size_t i = 0; i < sha.size() && i < 16; i++) {
    wchar_t c = sha[i];
    v = v << 4 | (uint64_t)(c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : 0);
  }
  return v;
}

// (worker) the ids of files of the working tree as `git add` would store them; nothing is written
std::unordered_map<wstring, uint64_t> ScmView::WorkingIds(const wstring& top, const std::vector<wstring>& paths) {
  std::unordered_map<wstring, uint64_t> out;
  string in;
  std::vector<wstring> asked;
  for (auto& p : paths) {
    if (p.find_first_of(L"\r\n\"") != wstring::npos || !IsFile(PathJoin(top, p))) continue;
    in += Narrow(Slash(p)) + "\n";
    asked.push_back(p);
  }
  if (asked.empty()) return out;
  ProcResult r = Git(top, L"--no-optional-locks hash-object --stdin-paths", &in);
  auto ids = Split(Widen(r.out), L'\n');
  // (it stops at a file it cannot read: those before it have their ids)
  for (size_t i = 0; i < asked.size() && i < ids.size(); i++)
    if (Trim(ids[i]).size() >= 40) out[Lower(asked[i])] = ShortId(Trim(ids[i]));
  return out;
}

void ScmView::LoadViewed() {
  if (IEq(viewedTop_, cmp_.top) && FileTime(StoreFile(viewedTop_)) == viewedTime_) return;
  viewedTop_ = cmp_.top;
  viewed_.clear();
  string data;
  wstring f = StoreFile(viewedTop_);
  viewedTime_ = FileTime(f);
  if (!ReadAll(f, data, 8u << 20)) return;
  for (auto& line : Split(Widen(data), L'\n')) {
    auto p = Split(line, L'\t');
    if (p.size() < 3 || p[2].empty() || viewed_.size() >= kMaxMarks) continue;
    viewed_[Lower(p[2])] = {_wcstoui64(p[0].c_str(), nullptr, 16), _wcstoui64(p[1].c_str(), nullptr, 16)};
  }
}

void ScmView::SaveViewed() {
  if (viewed_.size() > kMaxMarks) {  // those of files the comparison does not have go first
    std::unordered_set<wstring> have;
    for (auto& f : cmp_.files) have.insert(Lower(f.path));
    std::erase_if(viewed_, [&](auto& v) { return !have.count(v.first); });
  }
  wstring f = StoreFile(viewedTop_);
  if (viewed_.empty()) DeleteFileW(f.c_str());
  else {
    std::vector<wstring> lines;
    for (auto& [path, id] : viewed_)
      lines.push_back(Format(L"%016llx\t%016llx\t", (unsigned long long)id.first, (unsigned long long)id.second) + path + L"\n");
    std::sort(lines.begin(), lines.end());
    string s;
    for (auto& l : lines) s += Narrow(l);
    CreateDirectoryW(PathParent(f).c_str(), nullptr);
    wstring err;
    if (!WriteAtomic(f, s, &err)) g_wb->Notify(L"“已看过”标记没有存到磁盘: " + err, 1);
  }
  viewedTime_ = FileTime(f);
}

wstring ScmView::CompareKey(const CmpFile& f) const {
  return L"cmp:" + Lower(cmp_.top) + L"|" + cmp_.ref + (cmp_.committed ? L"|c|" : L"|w|") + Lower(Slash(f.path));
}

int ScmView::CompareFileOf(const wstring& key) const {
  if (!key.starts_with(L"cmp:") || !CompareActive() || !cmp_.loaded || cmp_.status != kCmpOk) return -1;
  // (asked at every paint of a comparison's header: nothing is built per file)
  const wstring prefix = L"cmp:" + Lower(cmp_.top) + L"|" + cmp_.ref + (cmp_.committed ? L"|c|" : L"|w|");
  if (!key.starts_with(prefix)) return -1;
  const wstring path = Back(key.substr(prefix.size()));
  for (int i = 0; i < (int)cmp_.files.size(); i++)
    if (cmp_.files[i].path.size() == path.size() && IEq(cmp_.files[i].path, path)) return i;
  return -1;
}

int ScmView::ViewedState(const wstring& key) const {
  int i = CompareFileOf(key);
  return i < 0 ? -1 : cmp_.files[i].viewed;
}

int ScmView::ViewedCount() const {
  return (int)std::count_if(cmp_.files.begin(), cmp_.files.end(), [](const CmpFile& f) { return f.viewed == 1; });
}

void ScmView::SetViewed(const wstring& key, bool on, std::function<void()> done) {
  int i = CompareFileOf(key);
  if (i < 0) return;
  auto stored = [this] {
    SaveViewed();
    if (cmpBusy_) cmpAgain_ = true;  // (the result being made knows the marks as they were)
    Invalidate();
    for (int g = 0; g < g_wb->GroupCount(); g++) g_wb->Group(g)->DiffRepaint();
  };
  CmpFile& f = cmp_.files[i];
  if (!on) {
    LoadViewed();
    viewed_.erase(Lower(f.path));
    f.viewed = 0;
    stored();
    if (done) done();
    return;
  }
  auto mark = [this, key, done, stored](uint64_t id) {
    int i = CompareFileOf(key);
    if (i < 0) return;
    LoadViewed();  // (another window may have marked something meanwhile)
    CmpFile& f = cmp_.files[i];
    if (!f.newId) f.newId = id;
    f.viewed = 1;
    viewed_[Lower(f.path)] = {f.oldId, id};
    stored();
    if (done) done();
  };
  if (f.fixedId) return mark(f.newId);
  StartJob([this, top = cmp_.top, path = f.path, mark, gen = cmpGen_] {
    auto ids = WorkingIds(top, {path});
    uint64_t id = ids.empty() ? 0 : ids.begin()->second;
    RunOnUI([this, id, mark, gen, name = PathName(path)] {
      if (gen != cmpGen_) return;
      if (!id) return g_wb->Notify(L"无法读取 " + name + L"，没有标记。", 1);
      mark(id);
    });
  }, [] { TellNoMemory(L"无法标记文件"); });
}

// (worker) fills in what the marks say about the files of a new result
void ScmView::ApplyViewed(Cmp& c, const ViewedMap& marks) {
  if (marks.empty()) return;
  std::vector<wstring> ask;
  for (auto& f : c.files)
    if (!f.fixedId && marks.count(Lower(f.path))) ask.push_back(f.path);
  auto ids = WorkingIds(c.top, ask);
  for (auto& f : c.files) {
    auto it = marks.find(Lower(f.path));
    if (it == marks.end()) continue;
    if (!f.fixedId) {
      auto id = ids.find(Lower(f.path));
      f.newId = id == ids.end() ? 0 : id->second;
    }
    f.viewed = it->second == std::pair(f.oldId, f.newId) ? 1 : 2;
    c.raw += std::to_string(f.viewed) + Narrow(f.path) + "\n";  // (the counts can stay the same when the text changes)
  }
}

// ---------------------------------------------------------------- walking the lists
bool ScmView::NearDiff(const wstring& key, int dir, diffseq::Step& out) {
  if (!state_ || !state_->repo) return false;
  auto less = tree_ ? diffseq::ByTree : diffseq::ByPath;
  std::vector<std::pair<wstring, int>> v;  // (lower-case path, index)
  auto pick = [&](const wstring& cur) {
    std::sort(v.begin(), v.end(), [&](auto& a, auto& b) { return less(a.first, b.first); });
    std::vector<wstring> items;
    for (auto& [p, i] : v) items.push_back(p);
    int at = diffseq::Near(items, cur, dir, less);
    out.index = at + 1, out.total = (int)v.size();
    return at < 0 ? -1 : v[at].second;
  };
  if (key.starts_with(L"git:")) {
    bool staged = key.compare(4, 2, L"s:") == 0;
    wstring cur = key.substr(6);
    auto st = git::RepoFor(cur);
    if (!st->repo) return false;
    for (int i = 0; i < (int)st->changes.size(); i++) {
      const git::Change& c = st->changes[i];
      if (!c.sub && !c.Conflict() && (staged ? c.Staged() : c.Unstaged())) v.push_back({Lower(c.path), i});
    }
    int i = pick(cur);
    if (i < 0) return false;
    wstring path = st->changes[i].path;
    out.name = PathName(path), out.path = path, out.key = (staged ? L"git:s:" : L"git:w:") + Lower(path);
    out.open = [path, staged] { g_wb->OpenDiff(path, staged); };
    return true;
  }
  if (key.starts_with(L"cmp:")) {
    if (!CompareActive() || !cmp_.loaded || cmp_.status != kCmpOk) return false;
    wstring prefix = L"cmp:" + Lower(cmp_.top) + L"|" + cmp_.ref + (cmp_.committed ? L"|c|" : L"|w|");
    if (!key.starts_with(prefix)) return false;
    wstring cur = Back(key.substr(prefix.size()));
    for (int i = 0; i < (int)cmp_.files.size(); i++) {
      const CmpFile& f = cmp_.files[i];
      wstring p = Lower(f.path);
      if (p == cur || (!f.submodule && (!f.binary || imgcmp::Comparable(f.path)) && f.viewed != 1)) v.push_back({std::move(p), i});  // (those read are passed over)
    }
    int i = pick(cur);
    if (i < 0) return false;
    CmpFile f = cmp_.files[i];
    out.name = PathName(f.path), out.path = PathJoin(cmp_.top, f.path), out.key = CompareKey(f);
    out.open = [this, f] { OpenCompareFile(f, false); };
    return true;
  }
  if (key.starts_with(L"commit:")) {
    size_t e = key.find(L':', 7);
    if (e == wstring::npos) return false;
    wstring hash = key.substr(7, e - 7);
    for (auto& c : log_) {
      if (c.hash != hash) continue;
      for (int i = 0; i < (int)c.files.size(); i++) v.push_back({Lower(c.files[i].path), i});
      int i = pick(Lower(Back(key.substr(e + 1))));
      if (i < 0) return false;
      LogFile f = c.files[i];
      out.name = PathName(f.path), out.path = PathJoin(state_->top, f.path), out.key = L"commit:" + hash + L":" + Slash(f.path);
      out.open = [this, hash, f] {
        for (auto& c : log_)
          if (c.hash == hash) return OpenCommitFile(LogCommit(c), f);
      };
      return true;
    }
  }
  return false;
}
