#include "textio.h"

wstring EncName(const TextFormat& f) {
  switch (f.enc) {
    case Enc::UTF8: return L"UTF-8";
    case Enc::UTF8BOM: return L"UTF-8 BOM";
    case Enc::UTF16LE: return L"UTF-16 LE";
    case Enc::UTF16BE: return L"UTF-16 BE";
    case Enc::ANSI:
      if (f.cp == 936) return L"GBK";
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
    f.cp = GetACP();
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

bool WriteAtomic(const wstring& path, std::string_view data, wstring* err) {
  wstring tmp = path + L".glance-tmp";
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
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
    if (err) *err = LastErrorText(e);
    if (!tmp.empty()) DeleteFileW(tmp.c_str());
    return false;
  }
  if (tmp.empty()) return true;
  if (IsFile(path)) {
    if (ReplaceFileW(path.c_str(), tmp.c_str(), nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr)) return true;
  }
  if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
  e = GetLastError();
  DeleteFileW(tmp.c_str());
  if (err) *err = LastErrorText(e);
  return false;
}
