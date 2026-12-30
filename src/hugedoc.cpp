#include "hugedoc.h"

#include <regex>

#include "netio.h"

static constexpr uint64_t kSoftBreak = 16384;  // max bytes per displayed line
static constexpr int kCheckpointEvery = 64;


std::shared_ptr<HugeDoc> HugeDoc::Open(const wstring& path, wstring* err) {
  auto d = std::shared_ptr<HugeDoc>(new HugeDoc());
  d->path = path;
  if (!d->Map(path, err)) return nullptr;
  d->StartIndex();
  return d;
}

HugeDoc::~HugeDoc() {
  stop_ = true;
  if (indexer_.joinable()) indexer_.join();
  Unmap();
}

void HugeDoc::Discard(std::shared_ptr<HugeDoc> d) {
  if (!d || d.use_count() > 1 || !IsNetworkPath(d->path)) return;  // (let go right here: the destructor)
  d->stop_ = true;
  job::Critical c;  // (called by destructors)
  StartJob([d = std::move(d)]() mutable {
    if (d->indexer_.joinable()) d->indexer_.join();  // (a read of the indexer may wait for the share)
    d->Unmap();
    // the last reference on the UI thread, behind what the indexer posted there (it holds the raw document)
    RunOnUI([d = std::move(d)] {});
  }, kNoMemQuiet);
}

std::shared_ptr<HugeDoc> HugeDoc::Grown(wstring* err) const {
  if (!indexed_) return nullptr;
  auto d = std::shared_ptr<HugeDoc>(new HugeDoc());
  d->path = path;
  if (!d->Map(path, err, false)) return nullptr;
  d->fmt = fmt;
  d->bom_ = bom_;
  d->unit_ = unit_;
  // resume at the last checkpoint that is a line start in the grown file too: one before the old end (a line cut by
  // the old end of the file may go on in the appended bytes)
  uint64_t line = 0, pos = bom_;
  {
    std::lock_guard l(mu_);
    size_t k = checkpoints_.size() - 1;
    while (k > 0 && checkpoints_[k] >= size_) k--;
    d->checkpoints_.assign(checkpoints_.begin(), checkpoints_.begin() + k + 1);
    line = (uint64_t)k * kCheckpointEvery;
    pos = checkpoints_[k];
  }
  if (pos > d->size_) {  // (shrank: the caller should have opened it anew)
    line = 0;
    pos = d->bom_;
    d->checkpoints_.assign(1, pos);
  }
  d->StartIndexAt(line, pos);
  return d;
}

// The length of a line's bytes without its end (\n, \r\n or \r before it, in the file's code units).
static size_t WithoutEol(const char* p, size_t n, int unit, Enc enc) {
  if (unit == 1) {
    if (n && p[n - 1] == '\n') n--;
    if (n && p[n - 1] == '\r') n--;
    return n;
  }
  auto unitAt = [&](size_t i) -> wchar_t {
    unsigned char x = p[i], y = p[i + 1];
    return enc == Enc::UTF16LE ? (wchar_t)(x | (y << 8)) : (wchar_t)((x << 8) | y);
  };
  if (n >= 2 && unitAt(n - 2) == L'\n') n -= 2;
  if (n >= 2 && unitAt(n - 2) == L'\r') n -= 2;
  return n;
}

void HugeDoc::ForEachLine(uint64_t fromLine, const std::function<bool(uint64_t, std::string_view)>& fn) const {
  if (file_ == INVALID_HANDLE_VALUE) return;
  Reader r(*this, true);
  uint64_t pos = OrigLineStart(r, fromLine), line = fromLine;
  bool endedWithEol = false;
  while (pos < size_) {
    uint64_t next = NextLineStart(r, pos);
    size_t n = (size_t)(next - pos);
    const char* p = r.At(pos, n);
    size_t b = WithoutEol(p, n, unit_, fmt.enc);
    endedWithEol = b < n;
    if (!fn(line, std::string_view(p, b))) return;
    pos = next;
    line++;
  }
  if (size_ <= bom_ || endedWithEol) fn(line, std::string_view());  // the trailing empty line
}

bool HugeDoc::OpenAt(const wstring& p, Opened& o, bool detect) {
  o.h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (o.h == INVALID_HANDLE_VALUE) {
    o.err = LastErrorText();
    return false;
  }
  LARGE_INTEGER sz;
  if (!GetFileSizeEx(o.h, &sz)) {
    o.err = LastErrorText();
    CloseHandle(o.h);
    o.h = INVALID_HANDLE_VALUE;
    return false;
  }
  o.size = sz.QuadPart;
  if (!detect) return true;
  o.head.assign((size_t)std::min<uint64_t>(o.size, 1 << 16), '\0');  // (zeros where it cannot be read, as ReadRange)
  size_t got = 0;
  while (got < o.head.size()) {
    OVERLAPPED ov{};
    ov.Offset = (DWORD)got;
    DWORD r = 0;
    if (!ReadFile(o.h, o.head.data() + got, (DWORD)(o.head.size() - got), &r, &ov) || r == 0) break;
    got += r;
  }
  return true;
}

void HugeDoc::Install(Opened& o, bool detect) {
  file_ = std::exchange(o.h, INVALID_HANDLE_VALUE);
  size_ = o.size;
  {
    std::lock_guard l(cacheMu_);
    cache_.clear();
  }
  if (!detect) return;
  const string& head = o.head;
  fmt = DetectFormat(head.data(), head.size(), true);
  DetectBom(head.data(), std::min<size_t>(head.size(), 4), &bom_);
  if (fmt.enc == Enc::UTF8) bom_ = 0;
  unit_ = (fmt.enc == Enc::UTF16LE || fmt.enc == Enc::UTF16BE) ? 2 : 1;
}

bool HugeDoc::Map(const wstring& p, wstring* err, bool detect) {
  Opened o;
  if (!OpenAt(p, o, detect)) {
    if (err) *err = o.err;
    return false;
  }
  Install(o, detect);
  return true;
}

void HugeDoc::Unmap() {
  if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
  file_ = INVALID_HANDLE_VALUE;
  std::lock_guard l(cacheMu_);
  cache_.clear();
}

// ---------------------------------------------------------------- reading
static constexpr size_t kCacheBlock = 256u << 10, kCacheBlocks = 32;  // the shared cache: 8 MB at most
static constexpr size_t kSeqBlock = 1u << 20;                         // a sequential reader's own blocks

bool HugeDoc::ReadRange(uint64_t pos, size_t n, string& out) const {
  out.assign(n, '\0');
  size_t got = 0;
  while (got < n && file_ != INVALID_HANDLE_VALUE) {
    OVERLAPPED ov{};
    uint64_t at = pos + got;
    ov.Offset = (DWORD)at;
    ov.OffsetHigh = (DWORD)(at >> 32);
    DWORD want = (DWORD)std::min<size_t>(n - got, 16u << 20), r = 0;
    if (!ReadFile(file_, out.data() + got, want, &r, &ov) || r == 0) break;  // (the end: truncated meanwhile; an error)
    got += r;
  }
  return got == n;
}

std::shared_ptr<const HugeDoc::Block> HugeDoc::CachedBlock(uint64_t start) const {
  {
    std::lock_guard l(cacheMu_);
    for (auto& [tick, b] : cache_)
      if (b->start == start) {
        tick = ++cacheTick_;
        return b;
      }
  }
  auto b = std::make_shared<Block>();
  b->start = start;
  ReadRange(start, (size_t)std::min<uint64_t>(kCacheBlock, size_ > start ? size_ - start : 0), b->bytes);
  std::lock_guard l(cacheMu_);
  if (cache_.size() >= kCacheBlocks) {
    auto old = std::min_element(cache_.begin(), cache_.end(), [](auto& x, auto& y) { return x.first < y.first; });
    cache_.erase(old);
  }
  cache_.push_back({++cacheTick_, b});
  return b;
}

void HugeDoc::Reader::Load(uint64_t pos, size_t n) {
  if (seq_) {
    auto b = std::make_shared<Block>();
    b->start = pos & ~(uint64_t)4095;
    uint64_t need = pos - b->start + n, len = std::max<uint64_t>(kSeqBlock, need);
    if (b->start + len > d_.size_) len = std::max<uint64_t>(d_.size_ > b->start ? d_.size_ - b->start : 0, need);
    d_.ReadRange(b->start, (size_t)len, b->bytes);
    cur_ = std::move(b);
  } else {
    cur_ = d_.CachedBlock(pos - pos % kCacheBlock);
  }
}

const char* HugeDoc::Reader::Peek(uint64_t pos, size_t& avail) {
  if (!(cur_ && pos >= cur_->start && pos < cur_->start + cur_->bytes.size())) Load(pos, 1);
  avail = pos >= cur_->start && pos < cur_->start + cur_->bytes.size() ? (size_t)(cur_->start + cur_->bytes.size() - pos) : 0;
  return avail ? cur_->bytes.data() + (pos - cur_->start) : "";
}

const char* HugeDoc::Reader::At(uint64_t pos, size_t n) {
  if (!n) return "";
  auto covers = [&] { return cur_ && pos >= cur_->start && pos - cur_->start + n <= cur_->bytes.size(); };
  if (!covers()) Load(pos, n);
  if (covers()) return cur_->bytes.data() + (pos - cur_->start);
  // across the end of a cached block: put together from the blocks (zeros past the end of the file)
  scratch_.assign(n, '\0');
  for (size_t got = 0; got < n;) {
    uint64_t at = pos + got;
    cur_ = d_.CachedBlock(at - at % kCacheBlock);
    size_t off = (size_t)(at - cur_->start), take = off < cur_->bytes.size() ? std::min(n - got, cur_->bytes.size() - off) : 0;
    if (!take) break;
    memcpy(scratch_.data() + got, cur_->bytes.data() + off, take);
    got += take;
  }
  return scratch_.data();
}

uint64_t HugeDoc::NextLineStart(Reader& r, uint64_t pos) const {
  if (pos >= size_) return size_;
  uint64_t lim = std::min(size_, pos + kSoftBreak);
  size_t n = (size_t)(lim - pos);
  bool more = lim < size_;
  {  // most lines end within the block at hand
    size_t avail;
    const char* d = r.Peek(pos, avail);
    size_t k = std::min(avail, n);
    if (unit_ == 1) {
      if (const char* p = (const char*)memchr(d, '\n', k)) return pos + (uint64_t)(p - d) + 1;
    } else if (const wchar_t* f = wmemchr((const wchar_t*)d, fmt.enc == Enc::UTF16LE ? 0x000A : 0x0A00, k / 2)) {
      return pos + (uint64_t)(f - (const wchar_t*)d + 1) * 2;
    }
  }
  const char* d = r.At(pos, n + (more ? 1 : 0));  // (with the byte at lim: whether a UTF-8 character goes on)
  if (unit_ == 1) {
    const char* p = (const char*)memchr(d, '\n', n);
    if (p) return pos + (uint64_t)(p - d) + 1;
    if (!more) return size_;
    size_t b = n;
    if (fmt.cp == CP_UTF8) {
      while (b > 1 && ((unsigned char)d[b] & 0xC0) == 0x80) b--;
    } else if (fmt.cp == 936 || fmt.cp == 950 || fmt.cp == 932 || fmt.cp == 949) {
      size_t q = 0;
      while (q < n) {
        size_t step = IsDBCSLeadByteEx(fmt.cp, (BYTE)d[q]) ? 2 : 1;
        if (q + step > n) break;
        q += step;
      }
      b = q > 0 ? q : n;
    }
    return pos + b;
  }
  // UTF-16
  wchar_t nl = fmt.enc == Enc::UTF16LE ? 0x000A : 0x0A00;
  const wchar_t* w = (const wchar_t*)d;
  size_t units = n / 2;
  const wchar_t* f = wmemchr(w, nl, units);
  if (f) return pos + (uint64_t)(f - w + 1) * 2;
  if (!more) return size_;
  uint64_t b = pos + units * 2;
  wchar_t last = w[units - 1];
  if (fmt.enc == Enc::UTF16BE) last = (wchar_t)((last >> 8) | (last << 8));
  if (last >= 0xD800 && last <= 0xDBFF && b - 2 > pos) b -= 2;
  return b;
}

void HugeDoc::StartIndex() {
  {
    std::lock_guard l(mu_);
    checkpoints_.clear();
    checkpoints_.push_back(bom_);
  }
  StartIndexAt(0, bom_);
}

void HugeDoc::StartIndexAt(uint64_t fromLine, uint64_t fromPos) {
  origLines_ = fromLine;
  indexedBytes_ = fromPos;
  indexed_ = false;
  stop_ = false;
  pieces_.clear();
  undo_.clear();
  redo_.clear();
  undoLine_.clear();
  redoLine_.clear();
  dirty_ = false;
  int gen = ++gen_;
  if (indexer_.joinable()) indexer_.join();
  // (no memory for it: the lines found by then are all there are, and it cannot be edited)
  indexer_ = job::Thread([this, gen, fromLine, fromPos] {
    if (!job::Try([&] { IndexProc(gen, fromLine, fromPos); })) RunOnUI([] { TellNoMemory(L"无法建立行索引"); });
  });
}

void HugeDoc::IndexProc(int gen, uint64_t line, uint64_t pos) {
  std::vector<uint64_t> batch;
  uint64_t lastPublish = NowMs();
  bool endedWithEol = false;
  Reader r(*this, true);  // (its own 1 MB blocks: a multi-GB scan holds about a megabyte)
  auto publish = [&] {
    std::lock_guard l(mu_);
    checkpoints_.insert(checkpoints_.end(), batch.begin(), batch.end());
    batch.clear();
    origLines_ = line;
    indexedBytes_ = pos;
  };
  while (pos < size_ && !stop_) {
    uint64_t next = NextLineStart(r, pos);
    if (unit_ == 1) {
      endedWithEol = next > pos && r.Byte(next - 1) == '\n';
    } else {
      const char* e = next >= pos + 2 ? r.At(next - 2, 2) : nullptr;
      endedWithEol = e && (e[1] == '\n' || e[0] == '\n');
    }
    pos = next;
    line++;
    if (line % kCheckpointEvery == 0) batch.push_back(pos);
    if ((line & 0xFFFF) == 0 && NowMs() - lastPublish > 150) {
      publish();
      lastPublish = NowMs();
      if (onProgress) RunOnUI([this, gen] {
          if (gen == gen_ && onProgress) onProgress();
        });
    }
  }
  if (stop_) return;
  if (size_ <= bom_ || endedWithEol) line++;  // trailing empty line
  publish();
  indexedBytes_ = size_;
  {
    std::lock_guard l(mu_);
    pieces_.assign(1, Piece{true, 0, origLines_.load(), nullptr});
  }
  indexed_ = true;
  RunOnUI([this, gen] {
    if (gen != gen_) return;
    if (onProgress) onProgress();
    if (onIndexed) onIndexed();
  });
}

uint64_t HugeDoc::LineCount() const {
  if (!indexed_) return std::max<uint64_t>(origLines_, 1);
  uint64_t n = 0;
  for (auto& p : pieces_) n += p.Count();
  return n;
}

uint64_t HugeDoc::OrigLineStart(Reader& r, uint64_t line) const {
  uint64_t cp;
  {
    std::lock_guard l(mu_);
    size_t k = (size_t)(line / kCheckpointEvery);
    if (k >= checkpoints_.size()) k = checkpoints_.size() - 1;
    cp = checkpoints_[k];
    line -= (uint64_t)k * kCheckpointEvery;
  }
  while (line-- > 0 && cp < size_) cp = NextLineStart(r, cp);
  return cp;
}

void HugeDoc::OrigLineRange(Reader& r, uint64_t line, uint64_t& a, uint64_t& b, uint64_t& next) const {
  a = OrigLineStart(r, line);
  next = a < size_ ? NextLineStart(r, a) : size_;
  size_t n = (size_t)(next - a);
  b = a + WithoutEol(r.At(a, n), n, unit_, fmt.enc);
}

uint64_t HugeDoc::OrigLineOfOffset(uint64_t pos) const {
  uint64_t line, cp;
  {
    std::lock_guard l(mu_);
    auto it = std::upper_bound(checkpoints_.begin(), checkpoints_.end(), pos);
    size_t k = it == checkpoints_.begin() ? 0 : (size_t)(it - checkpoints_.begin() - 1);
    cp = checkpoints_[k];
    line = (uint64_t)k * kCheckpointEvery;
  }
  Reader r(*this);
  for (;;) {
    uint64_t next = NextLineStart(r, cp);
    if (next > pos || next >= size_) break;
    cp = next;
    line++;
  }
  return line;
}

wstring HugeDoc::Decode(const char* p, size_t n) const {
  if (unit_ == 2) {
    wstring w(n / 2, 0);
    if (fmt.enc == Enc::UTF16LE) memcpy(w.data(), p, w.size() * 2);
    else
      for (size_t i = 0; i < w.size(); i++) w[i] = (wchar_t)(((unsigned char)p[i * 2] << 8) | (unsigned char)p[i * 2 + 1]);
    return w;
  }
  return Widen(std::string_view(p, n), fmt.cp);
}

string HugeDoc::Encode(const wstring& s) const {
  if (unit_ == 2) {
    string r(s.size() * 2, 0);
    for (size_t i = 0; i < s.size(); i++) {
      char lo = (char)(s[i] & 255), hi = (char)(s[i] >> 8);
      r[i * 2] = fmt.enc == Enc::UTF16LE ? lo : hi;
      r[i * 2 + 1] = fmt.enc == Enc::UTF16LE ? hi : lo;
    }
    return r;
  }
  return Narrow(s, fmt.cp);
}

bool HugeDoc::Locate(uint64_t line, size_t& piece, uint64_t& offset) const {
  for (size_t i = 0; i < pieces_.size(); i++) {
    uint64_t c = pieces_[i].Count();
    if (line < c) {
      piece = i;
      offset = line;
      return true;
    }
    line -= c;
  }
  return false;
}

bool HugeDoc::GetLine(uint64_t line, wstring& out) const {
  out.clear();
  if (file_ == INVALID_HANDLE_VALUE) return false;
  uint64_t orig = line;
  if (indexed_) {
    size_t pi;
    uint64_t off;
    if (!Locate(line, pi, off)) return false;
    const Piece& p = pieces_[pi];
    if (!p.orig) {
      out = (*p.added)[(size_t)off].text;
      return true;
    }
    orig = p.first + off;
  } else if (line >= origLines_) {
    return false;
  }
  uint64_t a, b, next;
  Reader r(*this);
  OrigLineRange(r, orig, a, b, next);
  out = Decode(r.At(a, (size_t)(b - a)), (size_t)(b - a));
  return true;
}

bool HugeDoc::LineHasEol(uint64_t line) const {
  uint64_t orig = line;
  if (indexed_) {
    size_t pi;
    uint64_t off;
    if (!Locate(line, pi, off)) return false;
    const Piece& p = pieces_[pi];
    if (!p.orig) return (*p.added)[(size_t)off].eol;
    orig = p.first + off;
  }
  uint64_t a, b, next;
  Reader r(*this);
  OrigLineRange(r, orig, a, b, next);
  return next > b;
}

void HugeDoc::Replace(uint64_t first, uint64_t count, std::vector<wstring> lines, bool merge) {
  if (!CanEdit()) return;
  uint64_t total = LineCount();
  first = std::min(first, total);
  count = std::min(count, total - first);
  bool lastEol = first + count >= total ? (count ? LineHasEol(first + count - 1) : false) : true;
  if (!(merge && first == lastEditLine_ && NowMs() - lastEditTime_ < 1500 && !undo_.empty())) {
    undo_.push_back(pieces_);
    undoLine_.push_back(first);
    if (undo_.size() > 500) {
      undo_.erase(undo_.begin());
      undoLine_.erase(undoLine_.begin());
    }
  }
  redo_.clear();
  redoLine_.clear();
  lastEditLine_ = first;
  lastEditTime_ = NowMs();
  auto slice = [&](uint64_t from, uint64_t to, std::vector<Piece>& out) {
    uint64_t base = 0;
    for (auto& p : pieces_) {
      uint64_t c = p.Count();
      uint64_t s = std::max(from, base), e = std::min(to, base + c);
      if (s < e) {
        if (p.orig) out.push_back(Piece{true, p.first + (s - base), e - s, nullptr});
        else {
          auto v = std::make_shared<std::vector<Line>>(p.added->begin() + (size_t)(s - base), p.added->begin() + (size_t)(e - base));
          out.push_back(Piece{false, 0, 0, v});
        }
      }
      base += c;
    }
  };
  std::vector<Piece> np;
  slice(0, first, np);
  if (!lines.empty()) {
    auto v = std::make_shared<std::vector<Line>>();
    v->reserve(lines.size());
    for (auto& s : lines) v->push_back(Line{std::move(s), true});
    if (first + count >= total && count > 0) v->back().eol = lastEol;
    np.push_back(Piece{false, 0, 0, v});
  }
  slice(first + count, total, np);
  if (np.empty()) np.push_back(Piece{false, 0, 0, std::make_shared<std::vector<Line>>(1, Line{L"", false})});
  pieces_ = std::move(np);
  dirty_ = true;
}

bool HugeDoc::Undo(uint64_t* caretLine) {
  if (undo_.empty() || !CanEdit()) return false;
  redo_.push_back(pieces_);
  redoLine_.push_back(undoLine_.back());
  pieces_ = std::move(undo_.back());
  if (caretLine) *caretLine = undoLine_.back();
  undo_.pop_back();
  undoLine_.pop_back();
  lastEditLine_ = UINT64_MAX;
  dirty_ = Edited();
  return true;
}

bool HugeDoc::Redo(uint64_t* caretLine) {
  if (redo_.empty() || !CanEdit()) return false;
  undo_.push_back(pieces_);
  undoLine_.push_back(redoLine_.back());
  pieces_ = std::move(redo_.back());
  if (caretLine) *caretLine = redoLine_.back();
  redo_.pop_back();
  redoLine_.pop_back();
  lastEditLine_ = UINT64_MAX;
  dirty_ = true;
  return true;
}

void HugeDoc::SaveAsync(const wstring& target, std::function<void(bool, wstring)> done) {
  if (!CanEdit()) {
    done(false, L"索引尚未完成");
    return;
  }
  saving_ = true;
  auto pieces = std::make_shared<std::vector<Piece>>(pieces_);
  int gen = gen_;
  // (holds the document until the end has run on the UI thread: closed meanwhile, it is not freed under the writer)
  struct Saved {
    wstring tmp, err = kNoMemText;
    bool ok = false;
  };
  auto res = std::make_shared<Saved>();
  res->tmp = target + L".glance-tmp";
  auto self = shared_from_this();
  job::OnThrow over([&] { saving_ = false; });
  StartJob([this, self, pieces, target, res] {
    const wstring& tmp = res->tmp;
    wstring err;
    bool ok = true;
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      err = LastErrorText();
      ok = false;
    } else {
      ScopeExit close([h] { CloseHandle(h); });  // (before the end below looks at the file)
      string buf;
      buf.reserve(4 << 20);
      auto flush = [&] {
        size_t done = 0;
        while (ok && done < buf.size()) {
          DWORD w = 0;
          if (!WriteFile(h, buf.data() + done, (DWORD)std::min<size_t>(buf.size() - done, 1 << 30), &w, nullptr)) {
            err = LastErrorText();
            ok = false;
          }
          done += w;
        }
        buf.clear();
      };
      auto put = [&](const char* p, size_t n) {
        if (n >= (1 << 20)) {
          flush();
          size_t done = 0;
          while (ok && done < n) {
            DWORD w = 0;
            if (!WriteFile(h, p + done, (DWORD)std::min<size_t>(n - done, 1 << 26), &w, nullptr)) {
              err = LastErrorText();
              ok = false;
            }
            done += w;
          }
          return;
        }
        buf.append(p, n);
        if (buf.size() >= (4 << 20)) flush();
      };
      // the file's own bytes, read as they are copied (4 MB at a time)
      string chunk;
      auto copy = [&](uint64_t a, uint64_t e) {
        for (uint64_t at = a; ok && at < e;) {
          size_t n = (size_t)std::min<uint64_t>(e - at, 4u << 20);
          if (!ReadRange(at, n, chunk)) {
            err = L"读取原文件失败（文件在保存期间被其他程序截断或无法读取）";
            ok = false;
            break;
          }
          put(chunk.data(), n);
          at += n;
        }
      };
      if (bom_) copy(0, bom_);
      string eol = fmt.eol == 0 ? "\r\n" : fmt.eol == 1 ? "\r" : "\n";
      if (unit_ == 2) eol = Encode(Widen(eol, CP_ACP));
      for (auto& p : *pieces) {
        if (!ok) break;
        if (p.orig) {
          if (!p.count) continue;
          uint64_t a = OrigLineStart(p.first);
          uint64_t e = OrigLineStart(p.first + p.count);
          // the trailing empty line has no bytes; an orig line without EOL at EOF is handled by the range itself
          if (e > a) copy(a, e);
        } else {
          for (auto& l : *p.added) {
            string s = Encode(l.text);
            put(s.data(), s.size());
            if (l.eol) put(eol.data(), eol.size());
          }
        }
      }
      if (ok) flush();
      if (ok) FlushFileBuffers(h);
    }
    res->err.swap(err);
    res->ok = ok;
  }, [this, self, res, target, done, gen]() mutable {
      const wstring& tmp = res->tmp;
      const wstring& err = res->err;
      const bool ok = res->ok;
      if (gen != gen_) return;
      bool net = IsNetworkPath(target) || IsNetworkPath(path);
      if (!ok) {
        if (net) StartJob([tmp] { DeleteFileW(tmp.c_str()); }, kNoMemQuiet);  // (the share may not answer)
        else DeleteFileW(tmp.c_str());
        saving_ = false;
        done(false, err);
        return;
      }
      stop_ = true;
      if (indexer_.joinable()) indexer_.join();
      if (net) return FinishSaveNet(std::move(self), tmp, target, std::move(done));
      Unmap();
      BOOL moved = MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
      wstring e2 = moved ? L"" : LastErrorText();
      if (!moved) DeleteFileW(tmp.c_str());
      wstring reopen = moved ? target : path;
      wstring mapErr;
      bool mapped = false;
      job::Try([&] { mapped = Map(reopen, &mapErr); });
      if (mapped) {
        path = reopen;
        savedTime_ = FileTime(reopen);
        saving_ = false;
        StartIndex();
      } else {
        saving_ = false;
      }
      done(moved != FALSE, moved ? L"" : e2);
  }, kNoMemDone);
}

// The end of a save to or from a network path: the file is let go here, and the temp file moved over the target and the
// file opened again on a worker (the share may not answer); taken over here when that is done (at once when it is
// done within 150 ms). Meanwhile the document has no file (its lines are not shown) and edits wait (saving_).
void HugeDoc::FinishSaveNet(std::shared_ptr<HugeDoc> self, wstring tmp, wstring target, std::function<void(bool, wstring)> done) {
  HANDLE old = std::exchange(file_, INVALID_HANDLE_VALUE);
  {
    std::lock_guard l(cacheMu_);
    cache_.clear();
  }
  struct R {
    bool started = false, moved = false, opened = false;
    wstring err, reopen;
    Opened o;
    uint64_t time = 0;
  };
  auto r = std::make_shared<R>();
  wstring was = path;
  int gen = gen_;
  RunSoon([r, old, tmp, target, was] {
    job::Critical c;  // (between the two files: it needs little, and must get to its end)
    netio::TestDelay(target);
    r->started = true;
    if (old != INVALID_HANDLE_VALUE) CloseHandle(old);
    r->moved = MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
    if (!r->moved) {
      r->err = LastErrorText();
      DeleteFileW(tmp.c_str());
    }
    r->reopen = r->moved ? target : was;
    if ((r->opened = OpenAt(r->reopen, r->o, true))) r->time = FileTime(r->reopen);
  }, [this, self = std::move(self), r, done = std::move(done), gen]() mutable {
    // (closed meanwhile: this is the last reference, let go on a worker, as the tab's own would have been)
    ScopeExit last([&] { Discard(std::move(self)); });
    if (gen != gen_) return;
    if (r->opened) {
      Install(r->o, true);
      path = r->reopen;
      savedTime_ = r->time;
    }
    saving_ = false;
    if (r->opened) StartIndex();
    done(r->moved, r->moved ? L"" : r->err);
  }, NoMemResult([this, r, old, tmp, gen] {
    if (!r->moved) r->err = kNoMemText;
    if (r->started) return;
    if (gen == gen_) file_ = old;  // (as it was)
    else if (old != INVALID_HANDLE_VALUE) CloseHandle(old);
    StartJob([tmp] { DeleteFileW(tmp.c_str()); }, kNoMemQuiet);
  }));
}

// ---------------------------------------------------------------- search
static bool IsWordCh(wchar_t c) { return iswalnum(c) || c == L'_'; }

void HugeDoc::FindInLine(const FindOpts& o, const wstring& text, std::vector<std::pair<uint32_t, uint32_t>>& out) const {
  out.clear();
  if (o.text.empty() || text.empty()) return;
  if (o.regex) {
    static thread_local wstring lastPat;
    static thread_local bool lastCase = false, lastOk = false;
    static thread_local std::wregex re;
    if (lastPat != o.text || lastCase != o.matchCase) {
      lastPat = o.text;
      lastCase = o.matchCase;
      try {
        re = std::wregex(o.text, o.matchCase ? std::regex::ECMAScript : (std::regex::ECMAScript | std::regex::icase));
        lastOk = true;
      } catch (...) {
        lastOk = false;
      }
    }
    if (!lastOk) return;
    for (auto it = std::wsregex_iterator(text.begin(), text.end(), re); it != std::wsregex_iterator(); ++it) {
      auto len = (uint32_t)it->length();
      if (!len) continue;
      uint32_t pos = (uint32_t)it->position();
      if (o.word && ((pos > 0 && IsWordCh(text[pos - 1])) || (pos + len < text.size() && IsWordCh(text[pos + len])))) continue;
      out.push_back({pos, len});
      if (out.size() > 1000) break;
    }
    return;
  }
  wstring hay = o.matchCase ? text : Lower(text);
  wstring needle = o.matchCase ? o.text : Lower(o.text);
  size_t p = 0;
  while ((p = hay.find(needle, p)) != wstring::npos) {
    size_t e = p + needle.size();
    bool ok = !o.word || ((p == 0 || !IsWordCh(text[p - 1])) && (e >= text.size() || !IsWordCh(text[e])));
    if (ok) out.push_back({(uint32_t)p, (uint32_t)needle.size()});
    p = ok ? e : p + 1;
    if (out.size() > 1000) break;
  }
}

bool HugeDoc::FindRaw(const string& needle, bool icase, bool, uint64_t from, uint64_t to, bool forward, uint64_t& hit,
                      const std::atomic<bool>& cancel) const {
  size_t m = needle.size();
  if (!m || to < from || to - from < m) return false;
  unsigned char fold[256];
  for (int i = 0; i < 256; i++) fold[i] = (unsigned char)(icase && i >= 'A' && i <= 'Z' ? i + 32 : i);
  string nd = needle;
  for (auto& c : nd) c = (char)fold[(unsigned char)c];
  size_t shift[256];
  for (auto& s : shift) s = m;
  for (size_t i = 0; i + 1 < m; i++) shift[(unsigned char)nd[i]] = m - 1 - i;
  if (icase)
    for (int c = 'A'; c <= 'Z'; c++) shift[c] = shift[c + 32];
  string buf;  // the chunk being scanned (read from the file: 16 MB at most)
  auto scan = [&](uint64_t a, uint64_t b, bool last, uint64_t& res) -> bool {
    ReadRange(a, (size_t)(b - a), buf);
    const unsigned char* d = (const unsigned char*)buf.data();
    size_t n = buf.size();
    bool found = false;
    uint64_t counter = 0;
    size_t i = 0;
    while (i + m <= n) {
      size_t j = m - 1;
      bool matched = true;
      while (fold[d[i + j]] != (unsigned char)nd[j] ? (matched = false) : j > 0) j--;
      if (matched) {
        res = a + i;
        found = true;
        if (!last) return true;
        i++;
        continue;
      }
      i += shift[d[i + m - 1]];
      if (((++counter) & 0xFFFFF) == 0 && cancel) return false;
    }
    return found;
  };
  if (forward) {
    const uint64_t chunk = 16ull << 20;
    for (uint64_t a = from; a < to; a += chunk) {
      if (cancel) return false;
      uint64_t b = std::min(to, a + chunk + m - 1);
      if (scan(a, b, false, hit)) return true;
    }
    return false;
  }
  const uint64_t chunk = 8ull << 20;
  uint64_t b = to;
  while (b > from) {
    if (cancel) return false;
    uint64_t a = b > from + chunk ? b - chunk : from;
    if (scan(a, std::min(to, b + m - 1), true, hit) && hit < b) return true;
    b = a;
  }
  return false;
}

bool HugeDoc::Find(const FindOpts& o, uint64_t line, uint32_t col, bool forward, Hit& out,
                   const std::atomic<bool>& cancel) const {
  if (o.text.empty()) return false;
  uint64_t total = LineCount();
  if (!total) return false;
  bool asciiNeedle = std::all_of(o.text.begin(), o.text.end(), [](wchar_t c) { return c < 128; });
  bool raw = !o.regex && unit_ == 1 && (o.matchCase || asciiNeedle);
  string needle = raw ? Narrow(o.text, fmt.cp) : string();
  std::vector<std::pair<uint32_t, uint32_t>> hits;
  wstring text;
  auto checkLine = [&](uint64_t l, bool fwd, uint32_t bound, bool useBound) -> bool {
    if (!GetLine(l, text)) return false;
    FindInLine(o, text, hits);
    if (hits.empty()) return false;
    if (fwd) {
      for (auto& h : hits)
        if (!useBound || h.first >= bound) {
          out = {l, h.first, h.second};
          return true;
        }
    } else {
      for (auto it = hits.rbegin(); it != hits.rend(); ++it)
        if (!useBound || it->first < bound) {
          out = {l, it->first, it->second};
          return true;
        }
    }
    return false;
  };
  // Map a document line range to original-byte segments for the raw path.
  auto origOf = [&](uint64_t l, uint64_t& orig) -> bool {
    if (!indexed_) {
      orig = l;
      return true;
    }
    size_t pi;
    uint64_t off;
    if (!Locate(l, pi, off) || !pieces_[pi].orig) return false;
    orig = pieces_[pi].first + off;
    return true;
  };
  for (int pass = 0; pass < 2; pass++) {  // second pass wraps around
    if (forward) {
      uint64_t l = pass == 0 ? line : 0;
      uint64_t end = pass == 0 ? total : std::min(line + 1, total);
      while (l < end) {
        if (cancel) return false;
        uint64_t orig;
        if (raw && origOf(l, orig)) {
          // extent of this orig run
          uint64_t runEnd = end;
          if (indexed_) {
            size_t pi;
            uint64_t off;
            Locate(l, pi, off);
            runEnd = std::min(end, l + (pieces_[pi].count - off));
          }
          uint64_t a = OrigLineStart(orig), b = OrigLineStart(orig + (runEnd - l));
          if (runEnd >= total) b = size_;
          uint64_t pos = a;
          while (pos < b) {
            uint64_t hit;
            if (!FindRaw(needle, !o.matchCase, o.word, pos, b, true, hit, cancel)) break;
            uint64_t ol = OrigLineOfOffset(hit);
            uint64_t dl = l + (ol - orig);
            bool useBound = pass == 0 && dl == line;
            if (checkLine(dl, true, col, useBound)) return true;
            pos = OrigLineStart(ol + 1);
            if (pos <= hit) pos = hit + 1;
          }
          l = runEnd;
          continue;
        }
        if (checkLine(l, true, col, pass == 0 && l == line)) return true;
        l++;
      }
    } else {
      int64_t l = pass == 0 ? (int64_t)line : (int64_t)total - 1;
      int64_t stop = pass == 0 ? 0 : (int64_t)line;
      while (l >= stop) {
        if (cancel) return false;
        uint64_t orig;
        if (raw && origOf((uint64_t)l, orig)) {
          uint64_t runStart = (uint64_t)stop;
          if (indexed_) {
            size_t pi;
            uint64_t off;
            Locate((uint64_t)l, pi, off);
            runStart = std::max<uint64_t>((uint64_t)stop, (uint64_t)l - off);
          }
          uint64_t origStart = orig - ((uint64_t)l - runStart);
          uint64_t a = OrigLineStart(origStart);
          uint64_t b = (uint64_t)l + 1 >= total ? size_ : OrigLineStart(orig + 1);
          uint64_t limit = b;
          while (limit > a) {
            uint64_t hit;
            if (!FindRaw(needle, !o.matchCase, o.word, a, limit, false, hit, cancel)) break;
            uint64_t ol = OrigLineOfOffset(hit);
            uint64_t dl = runStart + (ol - origStart);
            bool useBound = pass == 0 && dl == line;
            if (checkLine(dl, false, col, useBound)) return true;
            limit = OrigLineStart(ol);
            if (limit >= hit + 1) limit = hit;
          }
          l = (int64_t)runStart - 1;
          continue;
        }
        if (checkLine((uint64_t)l, false, col, pass == 0 && (uint64_t)l == line)) return true;
        l--;
      }
    }
  }
  return false;
}
