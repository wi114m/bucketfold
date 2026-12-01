#pragma once

// Mapping between S3 keys and Windows file names. S3 allows almost any byte sequence in a key;
// NTFS/Win32 do not, so some objects cannot be shown as files. Those are skipped (and logged)
// rather than renamed: a renamed placeholder could later be uploaded under the wrong key.

#include <optional>
#include <string>
#include <string_view>

namespace bf::cfapi {

// One key segment (text between '/') -> file name, or nullopt if Windows cannot represent it:
// empty, "." or "..", invalid UTF-8, characters < 0x20 or <>:"/\|?*, a trailing space or dot,
// reserved device names (CON, NUL, COM1, "aux.txt", ...), or longer than 255 UTF-16 units.
std::optional<std::wstring> KeySegmentToFileName(std::string_view segment);

// "photos/2024/" + "a.jpg" with the name converted to UTF-8.
std::string ChildKey(std::string_view prefix, std::wstring_view name);

}  // namespace bf::cfapi
