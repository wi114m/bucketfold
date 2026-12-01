#pragma once

#include <memory>
#include <string>

#include "storage/http.h"

namespace bf::storage {

struct WinHttpOptions {
    std::wstring userAgent = L"Bucketfold";
    int resolveTimeoutMs = 15'000;
    int connectTimeoutMs = 15'000;
    int sendTimeoutMs = 60'000;
    int receiveTimeoutMs = 60'000;  // per read, not for the whole download
};

// Synchronous WinHTTP client. One session per transport; WinHTTP pools connections per session,
// so keep-alive works across requests. Thread-safe: Send() may be called from several threads.
class WinHttpTransport final : public IHttpTransport {
public:
    static Result<std::shared_ptr<WinHttpTransport>> Create(const WinHttpOptions& options = {});
    ~WinHttpTransport() override;

    Result<HttpResponse> Send(const HttpRequest& request, BodyStream* stream) override;

private:
    explicit WinHttpTransport(void* session) : session_(session) {}
    void* session_;  // HINTERNET
};

}  // namespace bf::storage
