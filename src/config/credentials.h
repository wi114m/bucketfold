#pragma once

// S3 access keys in Windows Credential Manager (generic credentials, per user, this machine).
// One entry per profile: target "Bucketfold/<profile id>", user name = access key ID,
// credential blob = secret access key. Visible and removable in Control Panel ->
// Credential Manager -> Windows Credentials. Nothing is ever written to disk in plain text.

#include <string>

#include "common/result.h"

namespace bf::config {

struct S3Keys {
    std::string accessKeyId;
    std::string secretAccessKey;

    ~S3Keys();  // wipes the secret from memory
    S3Keys() = default;
    S3Keys(std::string id, std::string secret) : accessKeyId(std::move(id)), secretAccessKey(std::move(secret)) {}
    S3Keys(const S3Keys&) = default;
    S3Keys& operator=(const S3Keys&) = default;
    S3Keys(S3Keys&&) = default;
    S3Keys& operator=(S3Keys&&) = default;
};

// The prefix is overridable for tests, so they never touch real entries.
inline constexpr wchar_t kCredentialPrefix[] = L"Bucketfold/";

std::wstring CredentialTarget(const std::string& profileId, const wchar_t* prefix = kCredentialPrefix);

Status SaveKeys(const std::string& profileId, const S3Keys& keys, const wchar_t* prefix = kCredentialPrefix);
// NotFound if there is no entry.
Result<S3Keys> LoadKeys(const std::string& profileId, const wchar_t* prefix = kCredentialPrefix);
// Missing entries are not an error.
Status DeleteKeys(const std::string& profileId, const wchar_t* prefix = kCredentialPrefix);

// Overwrites a string's buffer before it is released (std::string has no secure clear).
void WipeString(std::string& s);

}  // namespace bf::config
