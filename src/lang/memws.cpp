// OpenMemoryWorkspace: every stub in memory (see workspace.h). For tests and as a reference for the index.
#include "workspace.h"

#include "../files.h"
#include "../languages.h"
#include "../textio.h"

namespace lang {
namespace {

class MemWs final : public Workspace {
 public:
  MemWs(const wstring& root, const std::atomic<bool>* cancel) : root_(NormPath(root)) {
    fileindex::List list;
    fileindex::Walk(root_, list, 2000000, cancel);
    for (auto& rel : list) {
      if (cancel && *cancel) break;
      wstring path = PathJoin(root_, rel);
      const Frontend* fe = FrontendFor(LangForPath(path));
      if (!fe) continue;
      string text;
      if (!Read(path, text)) continue;
      auto unit = std::make_shared<Unit>();
      ParseOptions opt;
      opt.path = path;
      opt.cancel = cancel;
      if (!fe->Parse(text, opt, *unit)) break;
      FileId id = (FileId)files_.size();
      for (DeclId d = 0; d < unit->decls.size(); d++) {
        const Decl& decl = unit->decls[d];
        if (decl.name && !(decl.flags & F_Local)) names_[string(unit->Str(decl.name))].push_back({id, d});
      }
      for (Atom a : unit->idents) idents_[string(unit->Str(a))].push_back(id);
      byPath_[Lower(path)] = id;
      fe_.push_back(fe);
      files_.push_back({path, fe, std::move(unit)});
    }
    listed_ = files_.size();
  }

  const wstring& Root() const override { return root_; }

  FileId FileAt(const wstring& absPath) const override {
    wstring path = NormPath(absPath), key = Lower(path);
    std::lock_guard l(mu_);
    auto it = byPath_.find(key);
    if (it != byPath_.end()) return it->second;
    const Frontend* fe = FrontendForPath(path);
    if (!fe || !IsFile(path)) return kNone;
    FileId id = (FileId)files_.size();
    files_.push_back({path, fe, nullptr});
    byPath_[key] = id;
    return id;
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
    wstring path;
    const Frontend* fe;
    {
      std::lock_guard l(mu_);
      if (file >= files_.size()) return nullptr;
      if (files_[file].stub) return files_[file].stub;
      path = files_[file].path, fe = files_[file].fe;
    }
    string text;  // a library file: parsed when first asked for
    if (!Read(path, text)) return nullptr;
    auto unit = std::make_shared<Unit>();
    ParseOptions opt;
    opt.path = path;
    fe->Parse(text, opt, *unit);
    std::lock_guard l(mu_);
    if (!files_[file].stub) files_[file].stub = std::move(unit);
    return files_[file].stub;
  }

  Parsed Bodies(FileId file) const override {
    wstring path;
    const Frontend* fe;
    {
      std::lock_guard l(mu_);
      if (file >= files_.size()) return {};
      for (auto& c : recent_)
        if (c.first == file) return c.second;
      path = files_[file].path, fe = files_[file].fe;
    }
    auto text = std::make_shared<string>();
    if (!Read(path, *text)) return {};
    auto unit = std::make_shared<Unit>();
    ParseOptions opt;
    opt.bodies = true;
    opt.path = path;
    fe->Parse(*text, opt, *unit);
    Parsed p{std::move(unit), std::move(text)};
    std::lock_guard l(mu_);
    recent_.push_front({file, p});
    if (recent_.size() > 8) recent_.pop_back();
    return p;
  }

  void DeclsNamed(std::string_view name, const Frontend* family, std::vector<DeclRef>& out, size_t limit) const override {
    auto it = names_.find(string(name));
    if (it == names_.end()) return;
    for (const DeclRef& r : it->second) {
      if (out.size() >= limit) break;
      if (!family || fe_[r.file] == family) out.push_back(r);
    }
  }

  void FilesMentioning(std::string_view ident, const Frontend* family, std::vector<FileId>& out) const override {
    auto it = idents_.find(string(ident));
    if (it == idents_.end()) return;
    for (FileId f : it->second)
      if (!family || fe_[f] == family) out.push_back(f);
  }

  void Files(const Frontend* family, std::vector<FileId>& out) const override {
    for (FileId f = 0; f < listed_; f++)
      if (!family || fe_[f] == family) out.push_back(f);
  }

 private:
  struct File {
    wstring path;
    const Frontend* fe;
    std::shared_ptr<const Unit> stub;
  };
  static bool Read(const wstring& path, string& text) {
    string raw;
    return ReadAll(path, raw, 64ull << 20) && DecodeText(raw, text);
  }

  wstring root_;
  size_t listed_ = 0;  // files_[0 .. listed_) are the workspace's own and never change; the rest are libraries
  std::vector<const Frontend*> fe_;  // of the workspace's own files (read without the lock)
  mutable std::mutex mu_;
  mutable std::deque<File> files_;  // a deque: entries stay where they are when libraries are added
  mutable std::unordered_map<wstring, FileId> byPath_;
  mutable std::deque<std::pair<FileId, Parsed>> recent_;
  std::unordered_map<string, std::vector<DeclRef>> names_;
  std::unordered_map<string, std::vector<FileId>> idents_;
};

}  // namespace

std::shared_ptr<Workspace> OpenMemoryWorkspace(const wstring& root, const std::atomic<bool>* cancel) {
  return std::make_shared<MemWs>(root, cancel);
}

}  // namespace lang
