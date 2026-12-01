#pragma once

#include <string_view>

namespace bf {

// Keep in sync with vcpkg.json "version".
inline constexpr std::string_view kVersion = "0.0.1";
inline constexpr std::wstring_view kProductName = L"Bucketfold";

}  // namespace bf
