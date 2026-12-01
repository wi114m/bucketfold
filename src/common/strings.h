#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace bf {

// Internally all text is UTF-8 std::string; convert at the Win32 API boundary only.
std::wstring Utf8ToWide(std::string_view utf8);
std::string WideToUtf8(std::wstring_view wide);

std::string ToLowerAscii(std::string_view s);
std::string_view TrimAscii(std::string_view s);
// Removes a leading UTF-8 byte order mark (EF BB BF). PowerShell adds one when piping text into
// a native program; left in, it would become part of an access key.
std::string_view StripUtf8Bom(std::string_view s);
bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b);

// Lowercase hex, as required by SigV4.
std::string HexEncode(const void* data, size_t size);

// Human-readable text for a Win32 or WinHTTP (12xxx) error code, with the code appended.
std::string Win32Message(uint32_t code);

}  // namespace bf
