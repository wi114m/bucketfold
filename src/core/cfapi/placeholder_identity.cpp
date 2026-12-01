#include "core/cfapi/placeholder_identity.h"

namespace bf::cfapi {
namespace {
constexpr uint8_t kVersion = 1;
constexpr size_t kHeader = 4;
}  // namespace

std::vector<uint8_t> EncodeIdentity(const PlaceholderIdentity& id) {
    const size_t size = kHeader + id.etag.size() + id.key.size();
    if (size > kMaxIdentitySize || id.etag.size() > 0xFFFF) return {};
    std::vector<uint8_t> out;
    out.reserve(size);
    out.push_back(kVersion);
    out.push_back(id.isDirectory ? 'D' : 'F');
    out.push_back(static_cast<uint8_t>(id.etag.size() & 0xFF));
    out.push_back(static_cast<uint8_t>(id.etag.size() >> 8));
    out.insert(out.end(), id.etag.begin(), id.etag.end());
    out.insert(out.end(), id.key.begin(), id.key.end());
    return out;
}

std::optional<PlaceholderIdentity> DecodeIdentity(const void* data, size_t size) {
    if (!data || size < kHeader) return std::nullopt;
    const auto* p = static_cast<const uint8_t*>(data);
    if (p[0] != kVersion || (p[1] != 'F' && p[1] != 'D')) return std::nullopt;
    const size_t etagSize = p[2] | (static_cast<size_t>(p[3]) << 8);
    if (kHeader + etagSize > size) return std::nullopt;
    PlaceholderIdentity id;
    id.isDirectory = p[1] == 'D';
    id.etag.assign(reinterpret_cast<const char*>(p + kHeader), etagSize);
    id.key.assign(reinterpret_cast<const char*>(p + kHeader + etagSize), size - kHeader - etagSize);
    return id;
}

}  // namespace bf::cfapi
