#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "storage/http.h"
#include "storage/sigv4.h"
#include "storage/storage_provider.h"
#include "storage/uri.h"

namespace bf::storage {

struct S3Config {
    std::string endpoint;            // "https://s3.us-west-002.backblazeb2.com", "http://localhost:9000"
    std::string region = "us-east-1";  // R2 uses "auto"
    std::string bucket;
    // Path-style: https://endpoint/bucket/key. Virtual-hosted: https://bucket.endpoint/key.
    // MinIO usually needs path-style; AWS prefers virtual-hosted.
    bool pathStyle = true;
};

using Clock = std::function<TimePoint()>;

class S3Provider final : public IStorageProvider {
public:
    static Result<std::unique_ptr<S3Provider>> Create(S3Config config, sigv4::Credentials credentials,
                                                      std::shared_ptr<IHttpTransport> transport,
                                                      Clock clock = {});

    Result<ListPage> List(const ListRequest& request) override;
    Result<ObjectInfo> Head(std::string_view key) override;
    Result<RangeResult> GetRange(const RangeRequest& request, const DataSink& sink) override;

    Result<PutResult> Put(std::string_view key, IUploadSource& source) override;
    // Create -> UploadPart (each part hashed and signed separately, retried up to 3 times) ->
    // Complete. Any failure aborts the upload so no orphaned parts are left behind.
    Result<PutResult> MultipartUpload(std::string_view key, IUploadSource& source, uint64_t partSize,
                                      const ProgressCallback& progress) override;
    Status Delete(std::string_view key) override;
    Result<PutResult> Copy(std::string_view sourceKey, std::string_view destinationKey) override;

private:
    S3Provider(S3Config config, Endpoint endpoint, sigv4::Credentials credentials,
               std::shared_ptr<IHttpTransport> transport, Clock clock);

    // key empty = bucket-level request.
    HttpRequest BuildRequest(std::string_view method, std::string_view key, std::vector<sigv4::QueryParam> query,
                             std::vector<HttpHeader> headers, std::string_view payloadHash) const;
    Error MapError(const HttpResponse& response, std::string_view key) const;
    static Result<std::string> HashRange(IUploadSource& source, uint64_t offset, uint64_t length);

    S3Config config_;
    Endpoint endpoint_;
    sigv4::Credentials credentials_;
    std::shared_ptr<IHttpTransport> transport_;
    Clock clock_;
};

}  // namespace bf::storage
