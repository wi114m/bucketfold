#include "storage/sigv4.h"

#include <algorithm>
#include <map>

#include "common/strings.h"
#include "storage/uri.h"

namespace bf::sigv4 {
namespace {

constexpr std::string_view kAlgorithm = "AWS4-HMAC-SHA256";

// Trim, and collapse runs of spaces into one (SigV4 "Trimall").
std::string NormalizeHeaderValue(std::string_view value) {
    value = TrimAscii(value);
    std::string out;
    out.reserve(value.size());
    bool prevSpace = false;
    for (char c : value) {
        const bool space = c == ' ' || c == '\t';
        if (space && prevSpace) continue;
        out.push_back(space ? ' ' : c);
        prevSpace = space;
    }
    return out;
}

}  // namespace

std::string CanonicalQueryString(const std::vector<QueryParam>& query) {
    std::vector<std::pair<std::string, std::string>> encoded;
    encoded.reserve(query.size());
    for (const auto& [name, value] : query) {
        encoded.emplace_back(UriEncode(name, true), UriEncode(value, true));
    }
    std::sort(encoded.begin(), encoded.end());  // by encoded name, then encoded value
    std::string out;
    for (const auto& [name, value] : encoded) {
        if (!out.empty()) out += '&';
        out += name;
        out += '=';
        out += value;
    }
    return out;
}

crypto::Digest DeriveSigningKey(const std::string& secretAccessKey, const std::string& dateStamp,
                                const std::string& region, const std::string& service) {
    const auto kDate = crypto::HmacSha256("AWS4" + secretAccessKey, dateStamp);
    const auto kRegion = crypto::HmacSha256(kDate, region);
    const auto kService = crypto::HmacSha256(kRegion, service);
    return crypto::HmacSha256(kService, "aws4_request");
}

SigningResult Sign(const SigningInput& in, const Credentials& credentials) {
    // Canonical headers: lowercase names, sorted; repeated names joined with commas.
    std::map<std::string, std::vector<std::string>> headers;
    for (const auto& [name, value] : in.headers) {
        headers[ToLowerAscii(TrimAscii(name))].push_back(NormalizeHeaderValue(value));
    }
    std::string canonicalHeaders;
    std::string signedHeaders;
    for (const auto& [name, values] : headers) {
        canonicalHeaders += name;
        canonicalHeaders += ':';
        for (size_t i = 0; i < values.size(); ++i) {
            if (i) canonicalHeaders += ',';
            canonicalHeaders += values[i];
        }
        canonicalHeaders += '\n';
        if (!signedHeaders.empty()) signedHeaders += ';';
        signedHeaders += name;
    }

    SigningResult r;
    r.signedHeaders = signedHeaders;
    r.canonicalRequest = in.method + '\n' + in.canonicalUri + '\n' + CanonicalQueryString(in.query) + '\n' +
                         canonicalHeaders + '\n' + signedHeaders + '\n' + in.payloadHash;

    const std::string dateStamp = in.amzDate.substr(0, 8);
    const std::string scope = dateStamp + '/' + in.region + '/' + in.service + "/aws4_request";
    r.stringToSign = std::string(kAlgorithm) + '\n' + in.amzDate + '\n' + scope + '\n' +
                     crypto::Sha256Hex(r.canonicalRequest);

    const auto signingKey = DeriveSigningKey(credentials.secretAccessKey, dateStamp, in.region, in.service);
    r.signature = crypto::ToHex(crypto::HmacSha256(signingKey, r.stringToSign));
    r.authorization = std::string(kAlgorithm) + " Credential=" + credentials.accessKeyId + '/' + scope +
                      ", SignedHeaders=" + signedHeaders + ", Signature=" + r.signature;
    return r;
}

}  // namespace bf::sigv4
