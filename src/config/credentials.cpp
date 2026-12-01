#include <windows.h>

#include <wincred.h>

#include "config/credentials.h"

#include <vector>

#include "common/strings.h"

#pragma comment(lib, "advapi32.lib")

namespace bf::config {
namespace {

Error CredError(const char* what, DWORD err) {
    Error e{err == ERROR_NOT_FOUND ? ErrorKind::NotFound : ErrorKind::Internal,
            std::string(what) + " failed: " + Win32Message(err)};
    e.win32 = err;
    return e;
}

}  // namespace

void WipeString(std::string& s) {
    if (!s.empty()) SecureZeroMemory(s.data(), s.size());
    s.clear();
}

S3Keys::~S3Keys() {
    WipeString(secretAccessKey);
}

std::wstring CredentialTarget(const std::string& profileId, const wchar_t* prefix) {
    return std::wstring(prefix) + Utf8ToWide(profileId);
}

Status SaveKeys(const std::string& profileId, const S3Keys& keys, const wchar_t* prefix) {
    if (keys.accessKeyId.empty() || keys.secretAccessKey.empty()) {
        return Error{ErrorKind::InvalidArgument, "access key ID and secret key must not be empty"};
    }
    if (keys.secretAccessKey.size() > CRED_MAX_CREDENTIAL_BLOB_SIZE) {
        return Error{ErrorKind::InvalidArgument, "secret key is too long"};
    }
    std::wstring target = CredentialTarget(profileId, prefix);
    std::wstring user = Utf8ToWide(keys.accessKeyId);
    std::wstring comment = L"Bucketfold S3 access key for profile " + Utf8ToWide(profileId);

    CREDENTIALW cred{};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = target.data();
    cred.Comment = comment.data();
    cred.UserName = user.data();
    // The blob is opaque bytes to Windows; store the secret as UTF-8. Windows encrypts it with
    // the user's logon credentials (DPAPI).
    cred.CredentialBlobSize = static_cast<DWORD>(keys.secretAccessKey.size());
    cred.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<char*>(keys.secretAccessKey.data()));
    // LOCAL_MACHINE: this user on this computer only (ENTERPRISE would roam with the profile).
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    if (!CredWriteW(&cred, 0)) return CredError("CredWrite", GetLastError());
    return {};
}

Result<S3Keys> LoadKeys(const std::string& profileId, const wchar_t* prefix) {
    const std::wstring target = CredentialTarget(profileId, prefix);
    PCREDENTIALW cred = nullptr;
    if (!CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &cred)) {
        Error e = CredError("CredRead", GetLastError());
        if (e.kind == ErrorKind::NotFound) {
            e.message = "no keys stored for profile '" + profileId + "' (run: bucketfold profile keys " + profileId + ")";
        }
        return e;
    }
    S3Keys keys;
    keys.accessKeyId = cred->UserName ? WideToUtf8(cred->UserName) : std::string{};
    keys.secretAccessKey.assign(reinterpret_cast<const char*>(cred->CredentialBlob), cred->CredentialBlobSize);
    SecureZeroMemory(cred->CredentialBlob, cred->CredentialBlobSize);
    CredFree(cred);
    return keys;
}

Status DeleteKeys(const std::string& profileId, const wchar_t* prefix) {
    const std::wstring target = CredentialTarget(profileId, prefix);
    if (!CredDeleteW(target.c_str(), CRED_TYPE_GENERIC, 0)) {
        const DWORD err = GetLastError();
        if (err == ERROR_NOT_FOUND) return {};
        return CredError("CredDelete", err);
    }
    return {};
}

}  // namespace bf::config
