#include <windows.h>

#include <shlobj.h>

#include "config/config.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "common/strings.h"
#include "storage/uri.h"

namespace bf::config {
namespace {

using nlohmann::json;

Error Invalid(std::string message) {
    return Error{ErrorKind::InvalidArgument, std::move(message)};
}

std::wstring Lower(std::wstring s) {
    CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

}  // namespace

const Profile* AppConfig::Find(std::string_view idOrName) const {
    for (const auto& p : profiles) {
        if (p.id == idOrName) return &p;
    }
    for (const auto& p : profiles) {
        if (EqualsIgnoreCaseAscii(p.name, idOrName) || p.name == idOrName) return &p;
    }
    return nullptr;
}

std::wstring DefaultConfigPath() {
    // BF_CONFIG points at another file (tests, portable setups).
    wchar_t custom[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"BF_CONFIG", custom, MAX_PATH);
    if (n > 0 && n < MAX_PATH) return std::wstring(custom, n);
    PWSTR path = nullptr;
    std::wstring appData;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &path))) appData = path;
    CoTaskMemFree(path);
    return appData + L"\\Bucketfold\\config.json";
}

Result<AppConfig> ParseConfig(std::string_view text) {
    AppConfig config;
    try {
        const json j = json::parse(text);
        const int version = j.value("version", 1);
        if (version > AppConfig::kVersion) {
            return Invalid("config.json was written by a newer Bucketfold (version " + std::to_string(version) + ")");
        }
        config.logLevel = j.value("logLevel", std::string("info"));
        for (const auto& p : j.value("profiles", json::array())) {
            Profile profile;
            profile.id = p.at("id").get<std::string>();
            profile.name = p.at("name").get<std::string>();
            profile.endpoint = p.at("endpoint").get<std::string>();
            profile.region = p.value("region", std::string("us-east-1"));
            profile.bucket = p.value("bucket", std::string{});
            profile.pathStyle = p.value("pathStyle", true);
            profile.trashRetentionDays = p.value("trashRetentionDays", 30);
            profile.localPath = p.value("localPath", std::string{});
            profile.enabled = p.value("enabled", true);
            config.profiles.push_back(std::move(profile));
        }
    } catch (const json::exception& e) {
        return Error{ErrorKind::Parse, std::string("config.json: ") + e.what()};
    }
    return config;
}

std::string SerializeConfig(const AppConfig& config) {
    json profiles = json::array();
    for (const auto& p : config.profiles) {
        profiles.push_back({{"id", p.id},
                            {"name", p.name},
                            {"endpoint", p.endpoint},
                            {"region", p.region},
                            {"bucket", p.bucket},
                            {"pathStyle", p.pathStyle},
                            {"trashRetentionDays", p.trashRetentionDays},
                            {"localPath", p.localPath},
                            {"enabled", p.enabled}});
    }
    const json j = {{"version", AppConfig::kVersion}, {"logLevel", config.logLevel}, {"profiles", profiles}};
    return j.dump(2) + "\n";
}

Result<AppConfig> LoadConfig(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) {
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return AppConfig{};
        return Error{ErrorKind::Internal, "cannot read " + WideToUtf8(path)};
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return ParseConfig(buffer.str());
}

Status SaveConfig(const std::wstring& path, const AppConfig& config) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    const std::wstring temp = path + L".tmp";
    {
        std::ofstream out(std::filesystem::path(temp), std::ios::binary | std::ios::trunc);
        const std::string text = SerializeConfig(config);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) return Error{ErrorKind::Internal, "cannot write " + WideToUtf8(temp)};
    }
    if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return Error{ErrorKind::Internal, "cannot replace " + WideToUtf8(path) + ": " + Win32Message(GetLastError())};
    }
    return {};
}

Status ValidateProfile(const Profile& p) {
    if (p.id.empty() || p.id.size() > 64 || p.id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos) {
        return Invalid("profile id must be lowercase letters, digits and '-'");
    }
    const std::wstring name = Utf8ToWide(p.name);
    if (name.empty() || name.size() > 64) return Invalid("profile name must be 1-64 characters");
    for (wchar_t c : name) {
        if (c < 0x20 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos) {
            return Invalid("profile name '" + p.name + "' contains a character not allowed in folder names");
        }
    }
    if (name.back() == L'.' || name.back() == L' ' || name.front() == L' ') {
        return Invalid("profile name must not start with a space or end with a space or dot");
    }
    if (!p.IsDemo()) {
        if (auto ep = ParseEndpoint(p.endpoint); !ep) return std::move(ep).error();
        if (p.bucket.empty() || p.bucket.find('/') != std::string::npos) return Invalid("bucket name is missing or contains '/'");
        if (p.region.empty()) return Invalid("region is empty (use us-east-1, or auto for Cloudflare R2)");
    }
    if (p.trashRetentionDays < 0 || p.trashRetentionDays > 3650) return Invalid("trash retention must be 0-3650 days");
    return {};
}

Status ValidateNewProfile(const AppConfig& config, const Profile& profile, const std::wstring& resolvedLocalPath,
                          const std::vector<std::wstring>& otherLocalPaths) {
    if (auto st = ValidateProfile(profile); !st) return st;
    for (const auto& other : config.profiles) {
        if (other.id == profile.id) return Invalid("a profile with id '" + profile.id + "' already exists");
        if (Lower(Utf8ToWide(other.name)) == Lower(Utf8ToWide(profile.name))) {
            return Invalid("a profile named '" + other.name + "' already exists");
        }
    }
    for (const auto& path : otherLocalPaths) {
        // Windows does not allow one sync root inside another.
        if (PathsOverlap(path, resolvedLocalPath)) {
            return Invalid("folder " + WideToUtf8(resolvedLocalPath) + " overlaps " + WideToUtf8(path) +
                           " of another profile");
        }
    }
    return {};
}

std::string MakeProfileId(std::string_view name, const std::vector<std::string>& takenIds) {
    std::string base;
    for (char c : name) {
        const bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (c >= 'A' && c <= 'Z') {
            base.push_back(static_cast<char>(c - 'A' + 'a'));
        } else if (alnum) {
            base.push_back(c);
        } else if (!base.empty() && base.back() != '-') {
            base.push_back('-');  // spaces, punctuation and non-ASCII letters
        }
    }
    while (!base.empty() && base.back() == '-') base.pop_back();
    if (base.size() > 32) base.resize(32);
    while (!base.empty() && base.back() == '-') base.pop_back();
    if (base.empty()) base = "profile";

    auto taken = [&](const std::string& id) { return std::find(takenIds.begin(), takenIds.end(), id) != takenIds.end(); };
    std::string id = base;
    for (int n = 2; taken(id); ++n) id = base + "-" + std::to_string(n);
    return id;
}

bool PathsOverlap(const std::wstring& a, const std::wstring& b) {
    auto norm = [](std::wstring s) {
        s = Lower(std::move(s));
        while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
        for (auto& c : s) {
            if (c == L'/') c = L'\\';
        }
        return s + L"\\";
    };
    const std::wstring x = norm(a), y = norm(b);
    return x.starts_with(y) || y.starts_with(x);
}

}  // namespace bf::config
