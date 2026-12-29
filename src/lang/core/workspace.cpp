// A Workspace (workspace.h) over a snapshot of the index, with the text of open documents on top: what the resolvers
// work on inside the editor.
#include "workspace.h"

#include "../../languages.h"
#include "../../textio.h"

namespace lang::index {
namespace {

bool ReadText(const wstring& path, string& text) {
  string raw;
  if (!ReadAll(path, raw, 64ull << 20) || !DecodeText(raw, text)) return false;
  LoneCrToLf(text);  // (as the indexer reads it: lines as the editor counts them)
  return true;
}

// Stubs of library files (lib.*.d.ts, node_modules): parsed once per version of the file, shared by every workspace
// object. Bounded by the size of the text they were parsed from.
struct LibCache {
  struct Entry {
    uint64_t size = 0, mtime = 0, used = 0;
    std::shared_ptr<const Unit> unit;
  };
  std::mutex mu;
  std::unordered_map<wstring, Entry> map;  // by lower-case path
  uint64_t bytes = 0, tick = 0;
  static constexpr uint64_t kMaxBytes = 32ull << 20;

  std::shared_ptr<const Unit> Get(const wstring& path, const wstring& key, const Frontend* fe) {
    const uint64_t size = FileSize(path), mtime = FileTime(path);
    {
      std::lock_guard l(mu);
      auto it = map.find(key);
      if (it != map.end() && it->second.size == size && it->second.mtime == mtime) {
        it->second.used = ++tick;
        return it->second.unit;
      }
    }
    string text;
    if (!mtime || !ReadText(path, text)) return nullptr;
    auto unit = std::make_shared<Unit>();
    ParseOptions opt;
    opt.path = path;
    fe->Parse(text, opt, *unit);
    std::lock_guard l(mu);
    Entry& e = map[key];
    bytes += size - e.size;
    e = {size, mtime, ++tick, unit};
    while (bytes > kMaxBytes && map.size() > 1) {  // drop the least recently used
      auto old = map.begin();
      for (auto it = map.begin(); it != map.end(); ++it)
        if (it->second.used < old->second.used) old = it;
      bytes -= old->second.size;
      map.erase(old);
    }
    return unit;
  }
};

LibCache& Libs() {
  static LibCache c;
  return c;
}
}  // namespace

void DropLibraryStubs() {
  LibCache& c = Libs();
  std::lock_guard l(c.mu);
  c.map.clear();
  c.bytes = 0;
}

namespace {

class IndexWs final : public IndexWorkspace {
 public:
  IndexWs(std::shared_ptr<const Snapshot> snap, std::vector<OpenDoc> docs) : snap_(std::move(snap)) {
    for (auto& d : docs) {
      if (!d.text) continue;
      const wstring key = Lower(NormPath(d.path));
      if (d.bodies) parsed_[key] = {std::move(d.bodies), d.text};
      docs_[key] = std::move(d.text);
    }
  }

  const wstring& Root() const override { return snap_->Root(); }

  FileId FileAt(const wstring& absPath) const override {
    wstring path = NormPath(absPath), key = Lower(path);
    std::lock_guard l(mu_);
    auto it = byPath_.find(key);
    if (it != byPath_.end()) return it->second;
    FileRef ref = snap_->Find(path);
    const Frontend* fe = FrontendForPath(path);
    if (!fe) return kNone;
    if (!ref.ok() && !docs_.count(key) && !IsFile(path)) return kNone;
    return AddLocked(std::move(path), std::move(key), ref, fe);
  }

  wstring PathOf(FileId file) const override {
    std::lock_guard l(mu_);
    return file < files_.size() ? files_[file].path : wstring();
  }

  const Frontend* FrontendOf(FileId file) const override {
    std::lock_guard l(mu_);
    return file < files_.size() ? files_[file].fe : nullptr;
  }

  std::shared_ptr<const Unit> Stub(FileId file) const override {
    File f;
    {
      std::lock_guard l(mu_);
      if (file >= files_.size()) return nullptr;
      for (auto& c : stubs_)
        if (c.first == file) return c.second;
      f = files_[file];
    }
    std::shared_ptr<const Unit> unit;
    if (f.ref.ok()) {  // indexed (or an overlay: the unsaved text of an open document)
      if (auto fu = snap_->UnitAt(f.ref)) unit = fu->unit;
    } else if (auto text = DocTextOf(f.key)) {  // an open document that is not in the index
      auto u = std::make_shared<Unit>();
      ParseOptions opt;
      opt.path = f.path;
      f.fe->Parse(*text, opt, *u);
      unit = std::move(u);
    } else {
      unit = Libs().Get(f.path, f.key, f.fe);
    }
    if (!unit) return nullptr;
    std::lock_guard l(mu_);
    stubs_.push_front({file, unit});
    if (stubs_.size() > 256) stubs_.pop_back();
    return unit;
  }

  Parsed Bodies(FileId file) const override {
    File f;
    {
      std::lock_guard l(mu_);
      if (file >= files_.size()) return {};
      for (auto& c : bodies_)
        if (c.first == file) return c.second;
      f = files_[file];
    }
    if (auto it = parsed_.find(f.key); it != parsed_.end()) return it->second;
    std::shared_ptr<const string> text = TextOf(file);
    if (!text) return {};
    auto unit = std::make_shared<Unit>();
    ParseOptions opt;
    opt.bodies = true;
    opt.path = f.path;
    f.fe->Parse(*text, opt, *unit);
    Parsed p{std::move(unit), std::move(text)};
    std::lock_guard l(mu_);
    bodies_.push_front({file, p});
    if (bodies_.size() > 8) bodies_.pop_back();
    return p;
  }

  void DeclsNamed(std::string_view name, const Frontend* family, std::vector<DeclRef>& out, size_t limit) const override {
    for (const DeclHit& h : snap_->Exact(name)) {
      if (out.size() >= limit) break;
      FileId f = IdOf(h.file);
      if (f == kNone || (family && FrontendOf(f) != family)) continue;
      out.push_back({f, h.decl});
    }
  }

  void FilesMentioning(std::string_view ident, const Frontend* family, std::vector<FileId>& out) const override {
    for (const wstring& path : snap_->FilesWith(ident)) {
      if (family && FrontendFor(LangForPath(path)) != family) continue;
      FileId f = FileAt(path);
      if (f != kNone) out.push_back(f);
    }
  }

  void Files(const Frontend* family, std::vector<FileId>& out) const override {
    snap_->EachFile([&](FileRef ref) {
      FileId f = IdOf(ref);
      if (f != kNone && (!family || FrontendOf(f) == family)) out.push_back(f);
      return true;
    });
  }

  std::shared_ptr<const string> TextOf(FileId file) const override {
    wstring path, key;
    {
      std::lock_guard l(mu_);
      if (file >= files_.size()) return nullptr;
      path = files_[file].path, key = files_[file].key;
    }
    if (auto text = DocTextOf(key)) return text;
    auto text = std::make_shared<string>();
    if (!ReadText(path, *text)) return nullptr;
    return text;
  }

  const Snapshot& Snap() const override { return *snap_; }

 private:
  struct File {
    wstring path, key;
    FileRef ref;  // !ok(): not in the index (a library file, or an open document outside the folder)
    const Frontend* fe = nullptr;
  };

  std::shared_ptr<const string> DocTextOf(const wstring& key) const {
    auto it = docs_.find(key);
    return it == docs_.end() ? nullptr : it->second;
  }

  FileId AddLocked(wstring path, wstring key, FileRef ref, const Frontend* fe) const {
    FileId id = (FileId)files_.size();
    byPath_[key] = id;
    if (ref.ok()) byRef_[((uint64_t)ref.seg << 32) | ref.file] = id;
    files_.push_back({std::move(path), std::move(key), ref, fe});
    return id;
  }

  FileId IdOf(FileRef ref) const {
    {
      std::lock_guard l(mu_);
      auto it = byRef_.find(((uint64_t)ref.seg << 32) | ref.file);
      if (it != byRef_.end()) return it->second;
    }
    wstring path = snap_->PathOf(ref);
    const Frontend* fe = FrontendFor(LangForPath(path));
    if (path.empty() || !fe) return kNone;  // a file the older extractor indexed: not a resolver's business
    wstring key = Lower(path);
    std::lock_guard l(mu_);
    auto it = byPath_.find(key);
    if (it != byPath_.end()) return it->second;
    return AddLocked(std::move(path), std::move(key), ref, fe);
  }

  std::shared_ptr<const Snapshot> snap_;
  std::unordered_map<wstring, std::shared_ptr<const string>> docs_;  // the text of open documents, by lower-case path
  std::unordered_map<wstring, Parsed> parsed_;  // of those, the ones that came with their bodies
  mutable std::mutex mu_;
  mutable std::deque<File> files_;
  mutable std::unordered_map<wstring, FileId> byPath_;
  mutable std::unordered_map<uint64_t, FileId> byRef_;
  mutable std::deque<std::pair<FileId, std::shared_ptr<const Unit>>> stubs_;
  mutable std::deque<std::pair<FileId, Parsed>> bodies_;
};

}  // namespace

std::shared_ptr<IndexWorkspace> MakeWorkspace(std::shared_ptr<const Snapshot> snap, std::vector<OpenDoc> docs) {
  return std::make_shared<IndexWs>(std::move(snap), std::move(docs));
}

}  // namespace lang::index
