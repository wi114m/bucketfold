#include <windows.h>

#include <bcrypt.h>

#include "storage/crypto.h"

#include <algorithm>
#include <stdexcept>

#include "common/strings.h"

#pragma comment(lib, "bcrypt.lib")

namespace bf::crypto {
namespace {

// BCrypt failures here mean a broken OS installation or a programming error, not a runtime
// condition the caller can handle, so they throw.
void Check(NTSTATUS status, const char* what) {
    if (!BCRYPT_SUCCESS(status)) {
        throw std::runtime_error(std::string("BCrypt ") + what + " failed, NTSTATUS " +
                                 std::to_string(static_cast<unsigned long>(status)));
    }
}

BCRYPT_ALG_HANDLE OpenAlgorithm(ULONG flags, LPCWSTR algorithm = BCRYPT_SHA256_ALGORITHM) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    Check(BCryptOpenAlgorithmProvider(&alg, algorithm, nullptr, flags), "OpenAlgorithmProvider");
    return alg;
}

BCRYPT_ALG_HANDLE Md5Algorithm() {
    static const BCRYPT_ALG_HANDLE alg = OpenAlgorithm(0, BCRYPT_MD5_ALGORITHM);
    return alg;
}

// Opened once per process (thread-safe static init), never closed. Algorithm handles are
// safe to share between threads; hash handles are not, so each hash creates its own.
BCRYPT_ALG_HANDLE ShaAlgorithm() {
    static const BCRYPT_ALG_HANDLE alg = OpenAlgorithm(0);
    return alg;
}

BCRYPT_ALG_HANDLE HmacAlgorithm() {
    static const BCRYPT_ALG_HANDLE alg = OpenAlgorithm(BCRYPT_ALG_HANDLE_HMAC_FLAG);
    return alg;
}

void HashData(BCRYPT_HASH_HANDLE hash, const void* data, size_t size) {
    auto* p = static_cast<PUCHAR>(const_cast<void*>(data));
    while (size > 0) {  // BCryptHashData takes a ULONG length
        const ULONG chunk = static_cast<ULONG>(std::min<size_t>(size, 0x40000000));
        Check(BCryptHashData(hash, p, chunk, 0), "HashData");
        p += chunk;
        size -= chunk;
    }
}

}  // namespace

Sha256::Sha256() {
    BCRYPT_HASH_HANDLE hash = nullptr;
    // pbHashObject = nullptr: CNG allocates the hash object itself (Windows 7+).
    Check(BCryptCreateHash(ShaAlgorithm(), &hash, nullptr, 0, nullptr, 0, 0), "CreateHash");
    handle_ = hash;
}

Sha256::~Sha256() {
    if (handle_) BCryptDestroyHash(static_cast<BCRYPT_HASH_HANDLE>(handle_));
}

void Sha256::Update(const void* data, size_t size) {
    if (!handle_) throw std::logic_error("Sha256::Update after Finish");
    HashData(static_cast<BCRYPT_HASH_HANDLE>(handle_), data, size);
}

Digest Sha256::Finish() {
    if (!handle_) throw std::logic_error("Sha256::Finish called twice");
    Digest out{};
    auto hash = static_cast<BCRYPT_HASH_HANDLE>(handle_);
    Check(BCryptFinishHash(hash, out.data(), static_cast<ULONG>(out.size()), 0), "FinishHash");
    BCryptDestroyHash(hash);
    handle_ = nullptr;
    return out;
}

Md5::Md5() {
    BCRYPT_HASH_HANDLE hash = nullptr;
    Check(BCryptCreateHash(Md5Algorithm(), &hash, nullptr, 0, nullptr, 0, 0), "CreateHash(MD5)");
    handle_ = hash;
}

Md5::~Md5() {
    if (handle_) BCryptDestroyHash(static_cast<BCRYPT_HASH_HANDLE>(handle_));
}

void Md5::Update(const void* data, size_t size) {
    if (!handle_) throw std::logic_error("Md5::Update after Finish");
    HashData(static_cast<BCRYPT_HASH_HANDLE>(handle_), data, size);
}

std::string Md5::FinishHex() {
    if (!handle_) throw std::logic_error("Md5::FinishHex called twice");
    uint8_t out[16];
    auto hash = static_cast<BCRYPT_HASH_HANDLE>(handle_);
    Check(BCryptFinishHash(hash, out, sizeof out, 0), "FinishHash(MD5)");
    BCryptDestroyHash(hash);
    handle_ = nullptr;
    return HexEncode(out, sizeof out);
}

Digest Sha256Of(std::string_view data) {
    Sha256 h;
    h.Update(data);
    return h.Finish();
}

std::string Sha256Hex(std::string_view data) {
    return ToHex(Sha256Of(data));
}

Digest HmacSha256(std::span<const uint8_t> key, std::string_view data) {
    BCRYPT_HASH_HANDLE hash = nullptr;
    Check(BCryptCreateHash(HmacAlgorithm(), &hash, nullptr, 0, const_cast<PUCHAR>(key.data()),
                           static_cast<ULONG>(key.size()), 0),
          "CreateHash(HMAC)");
    Digest out{};
    try {
        HashData(hash, data.data(), data.size());
        Check(BCryptFinishHash(hash, out.data(), static_cast<ULONG>(out.size()), 0), "FinishHash(HMAC)");
    } catch (...) {
        BCryptDestroyHash(hash);
        throw;
    }
    BCryptDestroyHash(hash);
    return out;
}

std::string ToHex(const Digest& digest) {
    return HexEncode(digest.data(), digest.size());
}

}  // namespace bf::crypto
