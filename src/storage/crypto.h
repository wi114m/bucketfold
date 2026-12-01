#pragma once

// SHA-256 and HMAC-SHA256 on top of Windows CNG (BCrypt). No third-party crypto.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace bf::crypto {

using Digest = std::array<uint8_t, 32>;

// Incremental SHA-256 (for hashing upload payloads in chunks).
class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    void Update(const void* data, size_t size);
    void Update(std::string_view data) { Update(data.data(), data.size()); }
    Digest Finish();  // The object cannot be updated after Finish().

private:
    void* handle_ = nullptr;  // BCRYPT_HASH_HANDLE
};

// Incremental MD5. Not for security: S3 reports the MD5 of a single-part object as its ETag,
// which lets us tell "same content" from a real conflict.
class Md5 {
public:
    Md5();
    ~Md5();
    Md5(const Md5&) = delete;
    Md5& operator=(const Md5&) = delete;
    void Update(const void* data, size_t size);
    std::string FinishHex();

private:
    void* handle_ = nullptr;
};

Digest Sha256Of(std::string_view data);
std::string Sha256Hex(std::string_view data);

Digest HmacSha256(std::span<const uint8_t> key, std::string_view data);
inline Digest HmacSha256(std::string_view key, std::string_view data) {
    return HmacSha256(std::span(reinterpret_cast<const uint8_t*>(key.data()), key.size()), data);
}

std::string ToHex(const Digest& digest);

}  // namespace bf::crypto
