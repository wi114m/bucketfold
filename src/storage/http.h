#pragma once

// Minimal HTTP abstraction so S3 logic can be unit-tested with a fake transport.

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/result.h"
#include "common/strings.h"

namespace bf::storage {

struct HttpHeader {
    std::string name;
    std::string value;
};

struct HttpRequest {
    std::string method;
    bool secure = true;
    std::string host;    // connect host, without port
    uint16_t port = 443;
    std::string target;  // already-encoded path + optional "?query"
    std::vector<HttpHeader> headers;  // Host is added by the transport from host:port
    std::string body;

    // Streaming body instead of `body`: called with increasing offsets until bodySize bytes
    // were produced. Content-Length is set from bodySize.
    std::function<Result<size_t>(uint64_t offset, std::span<char> buffer)> bodySource;
    uint64_t bodySize = 0;
};

struct HttpResponse {
    int status = 0;
    std::vector<HttpHeader> headers;
    std::string body;  // empty if the body was streamed

    const std::string* FindHeader(std::string_view name) const {
        for (const auto& h : headers) {
            if (EqualsIgnoreCaseAscii(h.name, name)) return &h.value;
        }
        return nullptr;
    }
};

enum class BodyAction {
    Stream,  // deliver the body to BodyStream::onData chunk by chunk
    Buffer,  // collect the body into HttpResponse::body (error responses)
    Abort,   // do not read the body
};

struct BodyStream {
    // Called once the status line and headers are known, before any body bytes.
    std::function<BodyAction(const HttpResponse& head)> onResponse;
    // Return false to stop reading; Send() then fails with ErrorKind::Cancelled.
    std::function<bool(std::string_view chunk)> onData;
};

class IHttpTransport {
public:
    virtual ~IHttpTransport() = default;

    // Network failures are returned as errors; any HTTP status (including 4xx/5xx) is a
    // successful Send(). Without a BodyStream the body is buffered.
    virtual Result<HttpResponse> Send(const HttpRequest& request, BodyStream* stream) = 0;
};

}  // namespace bf::storage
