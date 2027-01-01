#include "textio.h"

wstring EncName(const TextFormat& f) {
  switch (f.enc) {
    case Enc::UTF8: return L"UTF-8";
    case Enc::UTF8BOM: return L"UTF-8 BOM";
    case Enc::UTF16LE: return L"UTF-16 LE";
    case Enc::UTF16BE: return L"UTF-16 BE";
    case Enc::ANSI:
      if (f.cp == 936) return L"GBK";
      if (f.cp == 54936) return L"GB18030";
      if (f.cp == 949) return L"EUC-KR";
      if (f.cp == 20932) return L"EUC-JP";
      if (f.cp == 950) return L"Big5";
      if (f.cp == 932) return L"Shift-JIS";
      if (f.cp == 1252) return L"Windows 1252";
      return Format(L"CP%u", f.cp);
  }
  return L"?";
}

const wchar_t* EolName(int eol) { return eol == 0 ? L"CRLF" : eol == 1 ? L"CR" : L"LF"; }

bool LooksBinary(const char* p, size_t n) {
  size_t lim = std::min<size_t>(n, 8192);
  size_t bom;
  Enc e = DetectBom(p, n, &bom);
  if (e == Enc::UTF16LE || e == Enc::UTF16BE) return false;
  int ctrl = 0;
  for (size_t i = 0; i < lim; i++) {
    unsigned char c = p[i];
    if (c == 0) return true;
    if (c < 8 || (c > 13 && c < 32 && c != 27)) ctrl++;
  }
  return lim > 0 && ctrl * 10 > (int)lim;
}

bool DecodeText(const string& bytes, string& utf8) {
  utf8.clear();
  if (LooksBinary(bytes.data(), bytes.size())) return false;
  utf8 = ToUtf8(bytes.data(), bytes.size(), DetectFormat(bytes.data(), bytes.size(), false));
  return true;
}

bool IsValidUtf8(const char* s, size_t n, bool allowTail) {
  const unsigned char* p = (const unsigned char*)s;
  size_t i = 0;
  while (i < n) {
    // fast ASCII skip
    while (i + 8 <= n) {
      uint64_t v;
      memcpy(&v, p + i, 8);
      if (v & 0x8080808080808080ull) break;
      i += 8;
    }
    if (i >= n) break;
    unsigned char c = p[i];
    if (c < 0x80) {
      i++;
      continue;
    }
    int len;
    if ((c & 0xE0) == 0xC0) {
      if (c < 0xC2) return false;
      len = 2;
    } else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) {
      if (c > 0xF4) return false;
      len = 4;
    } else return false;
    if (i + len > n) return allowTail;
    for (int k = 1; k < len; k++)
      if ((p[i + k] & 0xC0) != 0x80) return false;
    if (len == 3) {
      if (c == 0xE0 && p[i + 1] < 0xA0) return false;
      if (c == 0xED && p[i + 1] >= 0xA0) return false;  // surrogates
    } else if (len == 4) {
      if (c == 0xF0 && p[i + 1] < 0x90) return false;
      if (c == 0xF4 && p[i + 1] >= 0x90) return false;
    }
    i += len;
  }
  return true;
}

Enc DetectBom(const char* p, size_t n, size_t* bomLen) {
  const unsigned char* u = (const unsigned char*)p;
  *bomLen = 0;
  if (n >= 3 && u[0] == 0xEF && u[1] == 0xBB && u[2] == 0xBF) return *bomLen = 3, Enc::UTF8BOM;
  if (n >= 2 && u[0] == 0xFF && u[1] == 0xFE) return *bomLen = 2, Enc::UTF16LE;
  if (n >= 2 && u[0] == 0xFE && u[1] == 0xFF) return *bomLen = 2, Enc::UTF16BE;
  return Enc::UTF8;
}

static int DetectEolW(const wchar_t* p, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (p[i] == L'\r') return (i + 1 < n && p[i + 1] == L'\n') ? 0 : 1;
    if (p[i] == L'\n') return 2;
  }
  return 0;
}

int DetectEol(const char* p, size_t n) {
  const char* nl = (const char*)memchr(p, '\n', n);
  const char* cr = (const char*)memchr(p, '\r', nl ? nl - p : n);
  if (cr) return (cr + 1 < p + n && cr[1] == '\n') ? 0 : 1;
  if (nl) return 2;
  return 0;
}

// The code page of text that is not UTF-8. The system's own code page is right for most files on a machine, but
// a GBK file on an English system, or a Big5 or Shift-JIS file on a Chinese one, reads as garbage with it. The
// bytes tell: each of these encodings is strict about which byte may follow which, and real text keeps to a small
// part of the code space (the common characters), which the same bytes read in another encoding do not.
namespace {
struct DbcsScore {
  int units = 0, common = 0;  // characters outside ASCII; those of them in the encoding's everyday range
  int hanzi = 0, late = 0;    // (936) GB2312 Chinese characters; those of them in the second half of the table
  int kana = 0;               // (936) the rows GB2312 gives to Japanese kana, where EUC-JP has its kana too
  bool valid = true, four = false;  // four: GB18030's four-byte form occurs
};

DbcsScore ScoreDbcs(const unsigned char* p, size_t n, UINT cp, bool prefix) {
  DbcsScore s;
  for (size_t i = 0; i < n;) {
    unsigned char a = p[i];
    if (a < 0x80) {
      i++;
      continue;
    }
    if (cp == 932 && a >= 0xA1 && a <= 0xDF) {  // half-width katakana: one byte, and rare in files
      s.units++;
      i++;
      continue;
    }
    bool lead = cp == 932 ? ((a >= 0x81 && a <= 0x9F) || (a >= 0xE0 && a <= 0xFC)) : (a >= 0x81 && a <= 0xFE);
    if (!lead || i + 1 >= n) {
      if (!lead || !prefix) s.valid = false;
      return s;
    }
    unsigned char b = p[i + 1];
    if (cp == 936 && b >= 0x30 && b <= 0x39) {  // GB18030: lead, digit, lead, digit
      if (i + 3 >= n) {
        if (!prefix) s.valid = false;
        return s;
      }
      if (p[i + 2] < 0x81 || p[i + 2] > 0xFE || p[i + 3] < 0x30 || p[i + 3] > 0x39) {
        s.valid = false;
        return s;
      }
      s.units++, s.four = true;
      i += 4;
      continue;
    }
    bool trail = cp == 936   ? (b >= 0x40 && b != 0x7F && b <= 0xFE)
                 : cp == 950 ? ((b >= 0x40 && b <= 0x7E) || (b >= 0xA1 && b <= 0xFE))
                             : (b >= 0x40 && b != 0x7F && b <= 0xFC);
    if (!trail) {
      s.valid = false;
      return s;
    }
    s.units++;
    // GB2312's symbols and Chinese characters; Big5's symbols and its frequently used characters; kana, symbols
    // and the JIS level 1 and 2 kanji
    bool common = cp == 936   ? (b >= 0xA1 && ((a >= 0xB0 && a <= 0xF7) || (a >= 0xA1 && a <= 0xA9)))
                  : cp == 950 ? (a >= 0xA1 && a <= 0xC6)
                              : ((a >= 0x81 && a <= 0x84) || (a >= 0x88 && a <= 0x9F) || (a >= 0xE0 && a <= 0xEA));
    if (common) s.common++;
    if (cp == 936 && b >= 0xA1 && (a == 0xA4 || a == 0xA5)) s.kana++;
    if (cp == 936 && b >= 0xA1 && a >= 0xB0 && a <= 0xF7) {
      s.hanzi++;
      if (a >= 0xC9) s.late++;
    }
    i += 2;
  }
  return s;
}

bool DecodesStrictly(const char* p, size_t n, UINT cp, bool prefix) {
  if (n == 0) return true;
  if (n > (size_t)INT_MAX) return false;
  if (MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, p, (int)n, nullptr, 0) > 0) return true;
  // (a prefix may end in the middle of a character)
  return prefix && n > 1 && MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, p, (int)n - 1, nullptr, 0) > 0;
}
}  // namespace

UINT GuessCodePage(const char* s, size_t n, bool prefix, UINT acp) {
  if (!acp) acp = GetACP();
  if (n > (1u << 20)) n = 1u << 20, prefix = true;
  const unsigned char* p = (const unsigned char*)s;
  UINT best = 0;
  double bestScore = 0, acpScore = -1;
  int acpUnits = 0;
  bool gb18030 = false, korean = false, chinese = false, eucjp = false;
  for (UINT cp : {936u, 950u, 932u}) {
    DbcsScore sc = ScoreDbcs(p, n, cp, prefix);
    bool own = cp == acp || (cp == 936 && acp == 54936);
    // A couple of accented letters of a Western file can pass for a character or two; GBK, with both bytes high,
    // is the least likely to be met by chance.
    int need = own ? 1 : cp == 936 ? 2 : 6;
    if (!sc.valid || sc.units < need) continue;
    double v = (double)sc.common / sc.units;
    if (own) acpScore = v, acpUnits = sc.units;
    if (cp == 936) {
      gb18030 = sc.four;
      // Korean (EUC-KR) uses the same bytes as GB2312, but its syllables all sit in the first half of the table,
      // where Chinese text of any length never stays (是, 我, 一, 有, 在, 这, 中 ... are all in the second half).
      korean = !sc.four && sc.hanzi >= 10 && sc.late == 0;
      chinese = sc.hanzi >= 10 && sc.late * 10 >= sc.hanzi;
      // Japanese as EUC-JP also passes for GB2312, but no Chinese text is one fifth kana
      eucjp = !sc.four && sc.units >= 6 && sc.kana * 5 >= sc.units;
    }
    if (v > bestScore) bestScore = v, best = cp;
  }
  auto gb = [&](UINT cp) {
    if (cp != 936) return cp;
    if (gb18030) return 54936u;
    if (eucjp && DecodesStrictly(s, n, 20932, prefix)) return 20932u;
    if (korean && DecodesStrictly(s, n, 949, prefix)) return 949u;
    return cp;
  };
  // the system's own encoding wins when it fits about as well
  if (acpScore >= 0.85 && acpScore + 0.1 >= bestScore) return gb(acp == 54936 ? 936 : acp);
  // Korean shares its byte range with GB2312: on a Korean system text that is valid Korean stays Korean
  if (acp == 949 && !chinese && DecodesStrictly(s, n, acp, prefix)) return acp;
  if (best && bestScore >= 0.85) return gb(best);
  // not a double-byte text at all on a system whose code page is one: Western text
  bool acpDbcs = acp == 936 || acp == 950 || acp == 932 || acp == 949 || acp == 54936;
  if (acpDbcs && !DecodesStrictly(s, n, acp, prefix)) return 1252;
  // or it can be read as one, but as hardly any of its everyday characters: accented letters followed by letters
  if (acpDbcs && acpUnits >= 3 && acpScore < 0.2) return 1252;
  return acp;
}

TextFormat DetectFormat(const char* p, size_t n, bool prefix) {
  TextFormat f;
  size_t bom;
  f.enc = DetectBom(p, n, &bom);
  if (f.enc == Enc::UTF16LE || f.enc == Enc::UTF16BE) {
    f.cp = 1200;
    std::wstring w;
    size_t cnt = std::min<size_t>((n - bom) / 2, 4096);
    w.resize(cnt);
    for (size_t i = 0; i < cnt; i++) {
      unsigned char a = p[bom + i * 2], b = p[bom + i * 2 + 1];
      w[i] = f.enc == Enc::UTF16LE ? (wchar_t)(a | (b << 8)) : (wchar_t)((a << 8) | b);
    }
    f.eol = DetectEolW(w.data(), w.size());
    return f;
  }
  if (f.enc == Enc::UTF8BOM || IsValidUtf8(p + bom, n - bom, prefix)) {
    f.cp = CP_UTF8;
  } else {
    f.enc = Enc::ANSI;
    f.cp = GuessCodePage(p + bom, n - bom, prefix);
  }
  f.eol = DetectEol(p + bom, std::min<size_t>(n - bom, 1 << 20));
  return f;
}

string ToUtf8(const char* p, size_t n, const TextFormat& f) {
  size_t bom;
  DetectBom(p, n, &bom);
  if (f.enc == Enc::UTF8 || f.enc == Enc::UTF8BOM) {
    if (f.enc == Enc::UTF8) bom = (bom == 3) ? 3 : 0;
    return string(p + bom, n - bom);
  }
  if (f.enc == Enc::UTF16LE || f.enc == Enc::UTF16BE) {
    size_t cnt = (n - bom) / 2;
    std::wstring w(cnt, 0);
    if (f.enc == Enc::UTF16LE) memcpy(w.data(), p + bom, cnt * 2);
    else
      for (size_t i = 0; i < cnt; i++)
        w[i] = (wchar_t)(((unsigned char)p[bom + i * 2] << 8) | (unsigned char)p[bom + i * 2 + 1]);
    return Narrow(w, CP_UTF8);
  }
  // ANSI -> UTF-16 -> UTF-8, in chunks to bound memory for big inputs
  return Narrow(Widen(std::string_view(p, n), f.cp), CP_UTF8);
}

string FromUtf8(std::string_view s, const TextFormat& f) {
  switch (f.enc) {
    case Enc::UTF8: return string(s);
    case Enc::UTF8BOM: return "\xEF\xBB\xBF" + string(s);
    case Enc::UTF16LE: case Enc::UTF16BE: {
      std::wstring w = Widen(s, CP_UTF8);
      string r(2 + w.size() * 2, 0);
      r[0] = f.enc == Enc::UTF16LE ? '\xFF' : '\xFE';
      r[1] = f.enc == Enc::UTF16LE ? '\xFE' : '\xFF';
      for (size_t i = 0; i < w.size(); i++) {
        char lo = (char)(w[i] & 255), hi = (char)(w[i] >> 8);
        r[2 + i * 2] = f.enc == Enc::UTF16LE ? lo : hi;
        r[3 + i * 2] = f.enc == Enc::UTF16LE ? hi : lo;
      }
      return r;
    }
    case Enc::ANSI: return Narrow(Widen(s, CP_UTF8), f.cp);
  }
  return string(s);
}

bool ReadAll(const wstring& path, string& out, uint64_t maxBytes) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  ScopeExit close{[&] { CloseHandle(h); }};
  LARGE_INTEGER sz;
  if (!GetFileSizeEx(h, &sz)) return false;
  uint64_t n = std::min<uint64_t>(sz.QuadPart, maxBytes);
  out.resize((size_t)n);
  size_t got = 0;
  while (got < n) {
    DWORD r = 0;
    DWORD want = (DWORD)std::min<uint64_t>(n - got, 1u << 30);
    if (!ReadFile(h, out.data() + got, want, &r, nullptr)) return false;
    if (r == 0) break;
    got += r;
  }
  out.resize(got);
  return true;
}

uint64_t FileSize(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
  return ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
}

uint64_t FileTime(const wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
  return ((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
}

wstring LastErrorText(DWORD code) {
  wchar_t* buf = nullptr;
  FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                 code, 0, (LPWSTR)&buf, 0, nullptr);
  wstring r = buf ? Trim(buf) : Format(L"错误 %u", code);
  if (buf) LocalFree(buf);
  return r;
}

// The file a symbolic link leads to, else the path itself. (Replacing the link would leave a plain file in its place and
// the real file unchanged.)
static wstring LinkTarget(const wstring& path) {
  WIN32_FIND_DATAW fd;
  HANDLE f = FindFirstFileExW(path.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
  if (f == INVALID_HANDLE_VALUE) return path;
  FindClose(f);
  if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || fd.dwReserved0 != IO_REPARSE_TAG_SYMLINK) return path;
  HANDLE h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return path;
  wstring to(32768, 0);
  DWORD n = GetFinalPathNameByHandleW(h, to.data(), (DWORD)to.size(), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  CloseHandle(h);
  if (!n || n >= to.size()) return path;
  to.resize(n);
  return to;
}

bool WriteAtomic(const wstring& link, std::string_view data, wstring* err) {
  const wstring path = LinkTarget(link);
  wstring tmp = path + L".glance-tmp";
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    if (const DWORD e = GetLastError(); e == ERROR_NOT_ENOUGH_MEMORY || e == ERROR_OUTOFMEMORY || e == ERROR_NO_SYSTEM_RESOURCES || e == ERROR_COMMITMENT_LIMIT) {
      if (err) *err = LastErrorText(e);  // (not in place: that could end half way for the same reason)
      return false;
    }
    // Directory may not allow new files; try writing in place.
    h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      if (err) *err = LastErrorText();
      return false;
    }
    tmp.clear();
  }
  size_t done = 0;
  bool ok = true;
  while (done < data.size()) {
    DWORD w = 0;
    DWORD chunk = (DWORD)std::min<size_t>(data.size() - done, 1u << 30);
    if (!WriteFile(h, data.data() + done, chunk, &w, nullptr)) {
      ok = false;
      break;
    }
    done += w;
  }
  if (ok) FlushFileBuffers(h);
  DWORD e = GetLastError();
  CloseHandle(h);
  if (!ok) {
    if (!tmp.empty()) DeleteFileW(tmp.c_str());
    if (err) *err = LastErrorText(e);
    return false;
  }
  if (tmp.empty()) return true;
  if (IsFile(path)) {
    if (ReplaceFileW(path.c_str(), tmp.c_str(), nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr)) return true;
  }
  if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
  e = GetLastError();
  if (err) *err = LastErrorText(e);
  // (ReplaceFileW can fail with the old file gone already: then this is the only copy)
  if (IsFile(path)) DeleteFileW(tmp.c_str());
  else if (err) *err += L"（内容保留在 " + tmp + L"）";
  return false;
}
