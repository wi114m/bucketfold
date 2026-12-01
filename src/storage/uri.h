#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "common/result.h"

namespace bf {

// RFC 3986 percent-encoding as SigV4 requires: everything except A-Z a-z 0-9 - _ . ~ is
// encoded as %XX (uppercase hex) over the UTF-8 bytes. With encodeSlash = false, '/' is kept,
// which is how S3 object keys are encoded in the path. S3 keys are encoded exactly once and
// never normalized ("a//b" and "a/./b" are distinct keys).
std::string UriEncode(std::string_view s, bool encodeSlash);

// Reverses %XX. With plusAsSpace, '+' becomes ' ' (form-style, used by S3 encoding-type=url).
std::string UriDecode(std::string_view s, bool plusAsSpace);

struct Endpoint {
    bool secure = true;
    std::string host;  // lowercase, without port; IPv6 literals keep their brackets
    uint16_t port = 443;

    bool IsDefaultPort() const { return port == (secure ? 443 : 80); }
    // Value of the Host header (and of "host" in the signature): port only if non-default,
    // matching what WinHTTP sends.
    std::string HostHeader() const;
};

// "https://s3.eu-central-003.backblazeb2.com", "http://localhost:9000", "minio.local:9000".
// No scheme means https. A path other than "/" is rejected.
Result<Endpoint> ParseEndpoint(std::string_view url);

}  // namespace bf
