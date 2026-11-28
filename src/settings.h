// INI-backed settings. Portable: glance.ini next to the exe (falls back to %APPDATA%\Glance if not writable).
#pragma once
#include "base.h"

namespace settings {
void Load();
const wstring& Path();
wstring Get(const wchar_t* section, const wchar_t* key, const wchar_t* def = L"");
int GetInt(const wchar_t* section, const wchar_t* key, int def);
bool GetBool(const wchar_t* section, const wchar_t* key, bool def);
void Set(const wchar_t* section, const wchar_t* key, const wstring& value);
void SetInt(const wchar_t* section, const wchar_t* key, int value);
void SetBool(const wchar_t* section, const wchar_t* key, bool value);
// Lists stored as key0..keyN
std::vector<wstring> GetList(const wchar_t* section, const wchar_t* prefix);
void SetList(const wchar_t* section, const wchar_t* prefix, const std::vector<wstring>& items);
void ClearSection(const wchar_t* section);
}  // namespace settings
