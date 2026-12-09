#pragma once
// Portable helpers: UTF-8 paths, UTF-16 codecs, base64, string utilities, small OS queries.
#include <string>
#include <vector>
#include <cstdint>
#include <filesystem>

namespace rc {

// ---- paths: always UTF-8 in our strings, native inside std::filesystem ----
std::string U8(const std::filesystem::path& p);
std::filesystem::path FromU8(const std::string& s);

#ifdef _WIN32
std::wstring Widen(const std::string& utf8);
std::string Narrow(const std::wstring& wide);
#endif

// ---- text encodings ----
bool IsValidUtf8(const std::string& s);
std::string Utf16ToUtf8(const std::u16string& s);
std::u16string Utf8ToUtf16(const std::string& s);
std::string Latin1ToUtf8(const std::string& s);
std::string Utf8ToLatin1(const std::string& s);   // characters outside Latin-1 become '?'
// Legacy 8-bit text: Windows ANSI code page on Windows, Latin-1 elsewhere.
std::string LegacyToUtf8(const std::string& s);
std::string Utf8ToLegacy(const std::string& s);
// Bytes produced by a child process: UTF-8 if valid, otherwise OEM code page (Windows) / Latin-1.
std::string ConsoleBytesToUtf8(const std::string& bytes);

// ---- base64 ----
std::string Base64Encode(const uint8_t* data, size_t len);
inline std::string Base64Encode(const std::string& s) { return Base64Encode(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
bool Base64Decode(const std::string& in, std::string& out);   // accepts standard and url-safe alphabets
std::string Base64UrlEncode(const uint8_t* data, size_t len);  // no padding

// ---- strings ----
std::string TruncateMiddle(const std::string& s, size_t maxBytes);
std::string ToLowerAscii(std::string s);
std::string Trim(const std::string& s);

// ---- OS ----
std::string SysErrorText();                 // text of the last OS error (GetLastError / errno)
std::string HostName();
std::string UserName();
long ProcessId();
void SleepMs(unsigned ms);
std::string LocalTime(const char* fmt);     // strftime of now
std::string FormatLocalTime(std::time_t t, const char* fmt);
std::filesystem::path SelfExePath();
std::string EnvVar(const char* name);
// Finds an executable on PATH (adds .exe etc. on Windows). Empty if not found.
std::filesystem::path FindOnPath(const std::string& name);

} // namespace rc
