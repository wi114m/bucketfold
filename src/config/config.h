#pragma once

// Profiles: one bucket shown as one folder. Stored as JSON in %APPDATA%\Bucketfold\config.json.
// The file never contains secrets; access keys live in Windows Credential Manager
// (config/credentials.h), keyed by the profile id.

#include <string>
#include <string_view>
#include <vector>

#include "common/result.h"

namespace bf::config {

struct Profile {
    std::string id;    // stable, [a-z0-9-]; names the sync root, the credential and the state DB
    std::string name;  // display name, also the folder name "Bucketfold - <name>"
    std::string endpoint;  // "https://s3.eu-central-003.backblazeb2.com", or "demo://" (in-memory)
    std::string region = "us-east-1";
    std::string bucket;
    bool pathStyle = true;
    int trashRetentionDays = 30;  // 0 = deletes are permanent
    std::string localPath;        // UTF-8; empty = %USERPROFILE%\Bucketfold - <name>
    bool enabled = true;

    bool IsDemo() const { return endpoint.starts_with("demo://"); }
};

struct AppConfig {
    static constexpr int kVersion = 1;
    std::vector<Profile> profiles;
    std::string logLevel = "info";

    const Profile* Find(std::string_view idOrName) const;
};

// %APPDATA%\Bucketfold\config.json
std::wstring DefaultConfigPath();

// A missing file is an empty configuration, not an error.
Result<AppConfig> LoadConfig(const std::wstring& path);
// Atomic: written to a temporary file next to it and then swapped in, so a crash never leaves a
// half-written config.
Status SaveConfig(const std::wstring& path, const AppConfig& config);

Result<AppConfig> ParseConfig(std::string_view json);
std::string SerializeConfig(const AppConfig& config);

// Checks one profile on its own (name usable as a folder name, endpoint parses, ...).
Status ValidateProfile(const Profile& profile);
// Checks a profile against the others: unique id and name, local folders not nested.
Status ValidateNewProfile(const AppConfig& config, const Profile& profile, const std::wstring& resolvedLocalPath,
                          const std::vector<std::wstring>& otherLocalPaths);

// "Backblaze Photos" -> "backblaze-photos" (+ "-2", "-3"... if taken).
std::string MakeProfileId(std::string_view name, const std::vector<std::string>& takenIds);

// True if a and b are the same folder or one contains the other (case-insensitive).
bool PathsOverlap(const std::wstring& a, const std::wstring& b);

}  // namespace bf::config
