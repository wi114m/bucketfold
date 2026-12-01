#pragma once

// FileIdentity blob stored in every placeholder (CF_PLACEHOLDER_CREATE_INFO::FileIdentity) and
// handed back by the platform in each callback. It carries what hydration needs: the object key
// (the local path may already differ after a rename) and the ETag the placeholder was created
// from (sent as If-Match so a newer object is never written into an old placeholder).
//
// It must not be empty: creating placeholders with an empty identity fails with
// 0x8007017C (ERROR_CLOUD_FILE_INVALID_REQUEST).

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace bf::cfapi {

struct PlaceholderIdentity {
    bool isDirectory = false;
    std::string key;   // files: object key; directories: prefix ending with '/'
    std::string etag;  // files only
};

// The platform limit (CF_PLACEHOLDER_MAX_FILE_IDENTITY_LENGTH).
inline constexpr size_t kMaxIdentitySize = 4 * 1024;

// Layout v1: [u8 version=1][u8 'F'|'D'][u16 LE etag length][etag][key]. Returns empty if too large.
std::vector<uint8_t> EncodeIdentity(const PlaceholderIdentity& identity);
std::optional<PlaceholderIdentity> DecodeIdentity(const void* data, size_t size);

}  // namespace bf::cfapi
