#include "storage/uri.h"

#include <charconv>

#include "common/strings.h"

namespace bf {
namespace {

bool IsUnreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '_' || c == '.' || c == '~';
}

int HexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

Error BadEndpoint(std::string_view url, std::string_view why) {
    return Error{ErrorKind::InvalidArgument, "invalid endpoint '" + std::string(url) + "': " + std::string(why)};
}

}  // namespace

std::string UriEncode(std::string_view s, bool encodeSlash) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3 / 2);
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (IsUnreserved(c) || (c == '/' && !encodeSlash)) {
            out.push_back(ch);
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string UriDecode(std::string_view s, bool plusAsSpace) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = HexValue(s[i + 1]);
            const int lo = HexValue(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>(hi * 16 + lo));
                i += 2;
                continue;
            }
        }
        out.push_back(plusAsSpace && s[i] == '+' ? ' ' : s[i]);
    }
    return out;
}

std::string Endpoint::HostHeader() const {
    return IsDefaultPort() ? host : host + ':' + std::to_string(port);
}

Result<Endpoint> ParseEndpoint(std::string_view url) {
    std::string_view s = TrimAscii(url);
    Endpoint ep;
    if (const size_t p = s.find("://"); p != std::string_view::npos) {
        const std::string scheme = ToLowerAscii(s.substr(0, p));
        if (scheme == "https") {
            ep.secure = true;
        } else if (scheme == "http") {
            ep.secure = false;
        } else {
            return BadEndpoint(url, "scheme must be http or https");
        }
        s.remove_prefix(p + 3);
    }
    if (const size_t slash = s.find('/'); slash != std::string_view::npos) {
        if (s.substr(slash) != "/") return BadEndpoint(url, "must not contain a path (put the bucket name in 'bucket')");
        s = s.substr(0, slash);
    }
    if (s.empty()) return BadEndpoint(url, "missing host");

    std::string_view host = s;
    std::string_view portPart;
    if (s.front() == '[') {  // [::1]:9000
        const size_t close = s.find(']');
        if (close == std::string_view::npos) return BadEndpoint(url, "unterminated IPv6 address");
        host = s.substr(0, close + 1);
        portPart = s.substr(close + 1);
    } else if (const size_t colon = s.rfind(':'); colon != std::string_view::npos) {
        host = s.substr(0, colon);
        portPart = s.substr(colon);
    }

    ep.port = ep.secure ? 443 : 80;
    if (!portPart.empty()) {
        if (portPart.front() != ':' || portPart.size() < 2) return BadEndpoint(url, "bad port");
        unsigned value = 0;
        const auto digits = portPart.substr(1);
        const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
        if (ec != std::errc{} || ptr != digits.data() + digits.size() || value == 0 || value > 65535) {
            return BadEndpoint(url, "bad port");
        }
        ep.port = static_cast<uint16_t>(value);
    }
    if (host.empty()) return BadEndpoint(url, "missing host");
    ep.host = ToLowerAscii(host);
    return ep;
}

}  // namespace bf
