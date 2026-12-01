#pragma once

// AWS Signature Version 4 (header-based), as used by S3 and every S3-compatible service.
// https://docs.aws.amazon.com/IAM/latest/UserGuide/reference_sigv-create-signed-request.html
//
// Pure functions: no clock, no network, so they can be checked against AWS's published examples.

#include <string>
#include <utility>
#include <vector>

#include "storage/crypto.h"

namespace bf::sigv4 {

using Header = std::pair<std::string, std::string>;      // name, value (any case)
using QueryParam = std::pair<std::string, std::string>;  // raw (NOT yet encoded) name, value

struct Credentials {
    std::string accessKeyId;
    std::string secretAccessKey;
    std::string sessionToken;  // optional (temporary STS credentials)
};

struct SigningInput {
    std::string method;               // "GET"
    std::string canonicalUri;         // already URI-encoded path, e.g. "/test%24file.text"
    std::vector<QueryParam> query;    // encoded and sorted by the signer
    std::vector<Header> headers;      // every header to sign; must include "host"
    std::string payloadHash;          // hex SHA-256 of the body, or "UNSIGNED-PAYLOAD"
    std::string amzDate;              // "20130524T000000Z"
    std::string region;               // "us-east-1", "auto" (R2), ...
    std::string service = "s3";
};

struct SigningResult {
    std::string canonicalRequest;
    std::string stringToSign;
    std::string signedHeaders;  // "host;range;x-amz-date"
    std::string signature;      // hex
    std::string authorization;  // full Authorization header value
};

// Canonical query string; also used verbatim as the request's query so both always match.
std::string CanonicalQueryString(const std::vector<QueryParam>& query);

crypto::Digest DeriveSigningKey(const std::string& secretAccessKey, const std::string& dateStamp,
                                const std::string& region, const std::string& service);

SigningResult Sign(const SigningInput& input, const Credentials& credentials);

}  // namespace bf::sigv4
