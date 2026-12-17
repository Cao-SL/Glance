#include "hugedoc.h"

#include <regex>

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

void HugeDoc::ForEachLine(uint64_t fromLine, const std::function<bool(uint64_t, std::string_view)>& fn) const {
  if (!data_) return;
  uint64_t pos = OrigLineStart(fromLine), line = fromLine;
  bool endedWithEol = false;
  auto unitAt = [&](uint64_t p) -> wchar_t {
    unsigned char x = data_[p], y = data_[p + 1];
    return fmt.enc == Enc::UTF16LE ? (wchar_t)(x | (y << 8)) : (wchar_t)((x << 8) | y);
  };
  while (pos < size_) {
    uint64_t next = NextLineStart(pos), b = next;
    if (unit_ == 1) {
      if (b > pos && data_[b - 1] == '\n') b--;
      if (b > pos && data_[b - 1] == '\r') b--;
    } else {
      if (b >= pos + 2 && unitAt(b - 2) == L'\n') b -= 2;
      if (b >= pos + 2 && unitAt(b - 2) == L'\r') b -= 2;
    }
    endedWithEol = b < next;
    if (!fn(line, std::string_view(data_ + pos, (size_t)(b - pos)))) return;
    pos = next;
    line++;
  }
  if (size_ <= bom_ || endedWithEol) fn(line, std::string_view());  // the trailing empty line
}

bool HugeDoc::Map(const wstring& p, wstring* err, bool detect) {
  file_ = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file_ == INVALID_HANDLE_VALUE) {
    if (err) *err = LastErrorText();
    return false;
  }
  LARGE_INTEGER sz;
  GetFileSizeEx(file_, &sz);
  size_ = sz.QuadPart;
  if (size_ == 0) {
    data_ = "";
  } else {
    map_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!map_) {
      if (err) *err = LastErrorText();
      Unmap();
      return false;
    }
    data_ = (const char*)MapViewOfFile(map_, FILE_MAP_READ, 0, 0, 0);
    if (!data_) {
      if (err) *err = LastErrorText();
      Unmap();
      return false;
    }
  }
  if (!detect) return true;
  fmt = DetectFormat(data_, (size_t)std::min<uint64_t>(size_, 1 << 16), true);
  DetectBom(data_, (size_t)std::min<uint64_t>(size_, 4), &bom_);
  if (fmt.enc == Enc::UTF8) bom_ = 0;
  unit_ = (fmt.enc == Enc::UTF16LE || fmt.enc == Enc::UTF16BE) ? 2 : 1;
  return true;
}

void HugeDoc::Unmap() {
  if (data_ && map_) UnmapViewOfFile(data_);
  data_ = nullptr;
  if (map_) CloseHandle(map_);
  map_ = nullptr;
  if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
  file_ = INVALID_HANDLE_VALUE;
}

uint64_t HugeDoc::NextLineStart(uint64_t pos) const {
  if (pos >= size_) return size_;
  uint64_t lim = std::min(size_, pos + kSoftBreak);
  if (unit_ == 1) {
    const char* p = (const char*)memchr(data_ + pos, '\n', (size_t)(lim - pos));
    if (p) return (uint64_t)(p - data_) + 1;
    if (lim >= size_) return size_;
    uint64_t b = lim;
    if (fmt.cp == CP_UTF8) {
      while (b > pos + 1 && ((unsigned char)data_[b] & 0xC0) == 0x80) b--;
    } else if (fmt.cp == 936 || fmt.cp == 950 || fmt.cp == 932 || fmt.cp == 949) {
      uint64_t q = pos;
      while (q < lim) {
        uint64_t step = IsDBCSLeadByteEx(fmt.cp, (BYTE)data_[q]) ? 2 : 1;
        if (q + step > lim) break;
        q += step;
      }
      b = q > pos ? q : lim;
    }
    return b;
  }
  // UTF-16
  wchar_t nl = fmt.enc == Enc::UTF16LE ? 0x000A : 0x0A00;
  const wchar_t* w = (const wchar_t*)(data_ + pos);
  size_t n = (size_t)((lim - pos) / 2);
  const wchar_t* f = wmemchr(w, nl, n);
  if (f) return pos + (uint64_t)(f - w + 1) * 2;
  if (lim >= size_) return size_;
  uint64_t b = pos + n * 2;
  wchar_t last = w[n - 1];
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
  indexer_ = std::thread([this, gen, fromLine, fromPos] { IndexProc(gen, fromLine, fromPos); });
}

void HugeDoc::IndexProc(int gen, uint64_t line, uint64_t pos) {
  std::vector<uint64_t> batch;
  uint64_t lastPublish = NowMs();
  bool endedWithEol = false;
  // Pages read while indexing are dropped from the working set as we go (they stay in the OS file cache),
  // so a multi-GB scan doesn't show up as multi-GB of memory use.
  uint64_t trimmed = pos;
  auto trim = [&](uint64_t upTo) {
    if (upTo > trimmed + (1u << 20)) VirtualUnlock((LPVOID)(data_ + trimmed), (SIZE_T)(upTo - trimmed));
    trimmed = upTo;
  };
  auto publish = [&] {
    std::lock_guard l(mu_);
    checkpoints_.insert(checkpoints_.end(), batch.begin(), batch.end());
    batch.clear();
    origLines_ = line;
    indexedBytes_ = pos;
  };
  while (pos < size_ && !stop_) {
    uint64_t next = NextLineStart(pos);
    endedWithEol = next > pos && ((unit_ == 1 && data_[next - 1] == '\n') ||
                                  (unit_ == 2 && (data_[next - 1] == '\n' || data_[next - 2] == '\n')));
    pos = next;
    line++;
    if (line % kCheckpointEvery == 0) batch.push_back(pos);
    if ((line & 0x3FFF) == 0 && pos > trimmed + (128ull << 20)) trim(pos - (1u << 20));
    if ((line & 0xFFFF) == 0 && NowMs() - lastPublish > 150) {
      publish();
      lastPublish = NowMs();
      if (onProgress) RunOnUI([this, gen] {
          if (gen == gen_ && onProgress) onProgress();
        });
    }
  }
  if (stop_) return;
  trim(size_);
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

uint64_t HugeDoc::OrigLineStart(uint64_t line) const {
  uint64_t cp;
  {
    std::lock_guard l(mu_);
    size_t k = (size_t)(line / kCheckpointEvery);
    if (k >= checkpoints_.size()) k = checkpoints_.size() - 1;
    cp = checkpoints_[k];
    line -= (uint64_t)k * kCheckpointEvery;
  }
  while (line-- > 0 && cp < size_) cp = NextLineStart(cp);
  return cp;
}

void HugeDoc::OrigLineRange(uint64_t line, uint64_t& a, uint64_t& b, uint64_t& next) const {
  a = OrigLineStart(line);
  next = a < size_ ? NextLineStart(a) : size_;
  b = next;
  if (unit_ == 1) {
    if (b > a && data_[b - 1] == '\n') b--;
    if (b > a && data_[b - 1] == '\r') b--;
  } else {
    auto unitAt = [&](uint64_t p) -> wchar_t {
      unsigned char x = data_[p], y = data_[p + 1];
      return fmt.enc == Enc::UTF16LE ? (wchar_t)(x | (y << 8)) : (wchar_t)((x << 8) | y);
    };
    if (b >= a + 2 && unitAt(b - 2) == L'\n') b -= 2;
    if (b >= a + 2 && unitAt(b - 2) == L'\r') b -= 2;
  }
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
  for (;;) {
    uint64_t next = NextLineStart(cp);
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
  if (!data_) return false;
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
  OrigLineRange(orig, a, b, next);
  out = Decode(data_ + a, (size_t)(b - a));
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
  OrigLineRange(orig, a, b, next);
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
  std::thread([this, pieces, target, done, gen] {
    wstring tmp = target + L".glance-tmp";
    wstring err;
    bool ok = true;
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      err = LastErrorText();
      ok = false;
    } else {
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
      if (bom_) put(data_, bom_);
      string eol = fmt.eol == 0 ? "\r\n" : fmt.eol == 1 ? "\r" : "\n";
      if (unit_ == 2) eol = Encode(Widen(eol, CP_ACP));
      for (auto& p : *pieces) {
        if (!ok) break;
        if (p.orig) {
          if (!p.count) continue;
          uint64_t a = OrigLineStart(p.first);
          uint64_t e = OrigLineStart(p.first + p.count);
          // the trailing empty line has no bytes; an orig line without EOL at EOF is handled by the range itself
          if (e > a) put(data_ + a, (size_t)(e - a));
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
      CloseHandle(h);
    }
    RunOnUI([this, ok, err, tmp, target, done, gen]() mutable {
      if (gen != gen_) return;
      if (!ok) {
        DeleteFileW(tmp.c_str());
        saving_ = false;
        done(false, err);
        return;
      }
      stop_ = true;
      if (indexer_.joinable()) indexer_.join();
      Unmap();
      BOOL moved = MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
      wstring e2 = moved ? L"" : LastErrorText();
      if (!moved) DeleteFileW(tmp.c_str());
      wstring reopen = moved ? target : path;
      wstring mapErr;
      if (Map(reopen, &mapErr)) {
        path = reopen;
        saving_ = false;
        StartIndex();
      } else {
        saving_ = false;
      }
      done(moved != FALSE, moved ? L"" : e2);
    });
  }).detach();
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
  auto scan = [&](uint64_t a, uint64_t b, bool last, uint64_t& res) -> bool {
    const unsigned char* d = (const unsigned char*)data_;
    bool found = false;
    uint64_t i = a, counter = 0;
    while (i + m <= b) {
      size_t j = m - 1;
      bool matched = true;
      while (fold[d[i + j]] != (unsigned char)nd[j] ? (matched = false) : j > 0) j--;
      if (matched) {
        res = i;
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
    const uint64_t chunk = 64ull << 20;
    for (uint64_t a = from; a < to; a += chunk) {
      if (cancel) return false;
      uint64_t b = std::min(to, a + chunk + m - 1);
      if (scan(a, b, false, hit)) return true;
      VirtualUnlock((LPVOID)(data_ + a), (SIZE_T)(b - a));  // drop scanned pages from the working set
    }
    return false;
  }
  const uint64_t chunk = 8ull << 20;
  uint64_t b = to;
  while (b > from) {
    if (cancel) return false;
    uint64_t a = b > from + chunk ? b - chunk : from;
    if (scan(a, std::min(to, b + m - 1), true, hit) && hit < b) return true;
    VirtualUnlock((LPVOID)(data_ + a), (SIZE_T)(b - a));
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
