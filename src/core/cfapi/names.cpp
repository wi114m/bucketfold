#include <windows.h>

#include "core/cfapi/names.h"

#include <array>
#include <cwctype>

#include "common/strings.h"

namespace bf::cfapi {
namespace {

std::optional<std::wstring> Utf8ToWideStrict(std::string_view s) {
    const int len =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return std::nullopt;
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

bool IsReservedDeviceName(std::wstring_view name) {
    // The part before the first dot counts ("nul.txt" is still NUL), case-insensitive.
    std::wstring base(name.substr(0, name.find(L'.')));
    while (!base.empty() && base.back() == L' ') base.pop_back();
    for (auto& c : base) c = static_cast<wchar_t>(std::towupper(c));
    static constexpr std::array<std::wstring_view, 4> kFixed = {L"CON", L"PRN", L"AUX", L"NUL"};
    for (auto r : kFixed) {
        if (base == r) return true;
    }
    if (base.size() == 4 && (base.starts_with(L"COM") || base.starts_with(L"LPT")) && base[3] >= L'1' &&
        base[3] <= L'9') {
        return true;
    }
    return false;
}

}  // namespace

std::optional<std::wstring> KeySegmentToFileName(std::string_view segment) {
    if (segment.empty() || segment == "." || segment == "..") return std::nullopt;
    auto name = Utf8ToWideStrict(segment);
    if (!name || name->size() > 255) return std::nullopt;
    for (const wchar_t c : *name) {
        if (c < 0x20 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos) return std::nullopt;
    }
    if (name->back() == L' ' || name->back() == L'.') return std::nullopt;
    if (IsReservedDeviceName(*name)) return std::nullopt;
    return name;
}

std::string ChildKey(std::string_view prefix, std::wstring_view name) {
    return std::string(prefix) + WideToUtf8(name);
}

std::string RelativePathToKey(std::wstring_view relativePath) {
    std::string key = WideToUtf8(relativePath);
    for (char& c : key) {
        if (c == '\\') c = '/';
    }
    return key;
}

bool IsIgnoredName(std::wstring_view name) {
    std::wstring lower(name);
    for (auto& c : lower) c = static_cast<wchar_t>(std::towlower(c));
    if (lower.starts_with(L"~$") || lower.starts_with(L".~lock.")) return true;
    for (std::wstring_view suffix : {L".tmp", L".crdownload", L".partial", L".download"}) {
        if (lower.ends_with(suffix)) return true;
    }
    return lower == L"desktop.ini" || lower == L"thumbs.db";
}

}  // namespace bf::cfapi
