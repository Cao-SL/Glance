// File reading/writing, encoding detection and conversion. Documents are held as UTF-8 internally.
#pragma once
#include "base.h"

enum class Enc { UTF8, UTF8BOM, UTF16LE, UTF16BE, ANSI };

struct TextFormat {
  Enc enc = Enc::UTF8;
  UINT cp = CP_UTF8;  // for ANSI: the code page (CP_ACP resolved)
  int eol = 0;        // SC_EOL_CRLF 0, SC_EOL_CR 1, SC_EOL_LF 2
};

wstring EncName(const TextFormat& f);
const wchar_t* EolName(int eol);
bool LooksBinary(const char* p, size_t n);
bool IsValidUtf8(const char* p, size_t n, bool allowTruncatedTail = false);
Enc DetectBom(const char* p, size_t n, size_t* bomLen);
// Detect encoding from a sample (BOM -> UTF-8 validation -> ANSI code page).
TextFormat DetectFormat(const char* p, size_t n, bool sampleIsPrefix);
int DetectEol(const char* p, size_t n);  // on UTF-8/ANSI bytes; defaults to CRLF
// Converts raw file bytes to UTF-8 (BOM stripped).
string ToUtf8(const char* p, size_t n, const TextFormat& f);
// Converts UTF-8 text to bytes in the given format (BOM added if needed).
string FromUtf8(std::string_view s, const TextFormat& f);

bool ReadAll(const wstring& path, string& out, uint64_t maxBytes = UINT64_MAX);
uint64_t FileSize(const wstring& path);
uint64_t FileTime(const wstring& path);  // last write time (FILETIME as uint64), 0 if missing
// Writes via a temp file and ReplaceFileW so a crash never leaves a truncated file.
bool WriteAtomic(const wstring& path, std::string_view data, wstring* err = nullptr);
wstring LastErrorText(DWORD code = GetLastError());
