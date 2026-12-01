#pragma once

// Backend-neutral storage interface. The sync engine and the Cloud Files layer only see this;
// S3Provider is one implementation. Keys are UTF-8, '/'-separated, no leading slash.

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/datetime.h"
#include "common/result.h"

namespace bf::storage {

struct ObjectInfo {
    std::string key;
    uint64_t size = 0;
    std::string etag;  // without quotes; for multipart uploads this is NOT an MD5 of the content
    TimePoint lastModified{};
    std::string storageClass;
};

struct ListRequest {
    std::string prefix;            // "photos/2024/" lists that "folder"
    std::string delimiter = "/";   // empty = recursive listing
    std::string continuationToken;
    int maxKeys = 1000;
};

struct ListPage {
    std::vector<ObjectInfo> objects;
    std::vector<std::string> commonPrefixes;  // sub-"folders", each ending with the delimiter
    bool isTruncated = false;
    std::string nextContinuationToken;
};

struct RangeRequest {
    std::string key;
    uint64_t offset = 0;
    std::optional<uint64_t> length;  // nullopt = to the end of the object
    std::string ifMatch;             // ETag; fail with PreconditionFailed if the object changed
};

struct RangeResult {
    uint64_t bytesReceived = 0;
    uint64_t objectSize = 0;  // total object size, from Content-Range / Content-Length
    std::string etag;
};

// Receives downloaded data in order. Return false to cancel.
using DataSink = std::function<bool(std::string_view chunk)>;
// done/total bytes. Return false to cancel.
using ProgressCallback = std::function<bool(uint64_t done, uint64_t total)>;

// Random-access data for uploads (re-readable, for hashing and for retrying parts).
class IUploadSource {
public:
    virtual ~IUploadSource() = default;
    virtual uint64_t Size() const = 0;
    virtual Result<size_t> ReadAt(uint64_t offset, std::span<char> buffer) = 0;
};

struct PutResult {
    std::string etag;
};

class IStorageProvider {
public:
    virtual ~IStorageProvider() = default;

    virtual Result<ListPage> List(const ListRequest& request) = 0;
    virtual Result<ObjectInfo> Head(std::string_view key) = 0;
    virtual Result<RangeResult> GetRange(const RangeRequest& request, const DataSink& sink) = 0;

    virtual Result<PutResult> Put(std::string_view key, IUploadSource& source) = 0;
    virtual Result<PutResult> MultipartUpload(std::string_view key, IUploadSource& source, uint64_t partSize,
                                              const ProgressCallback& progress) = 0;
    virtual Status Delete(std::string_view key) = 0;
    virtual Result<PutResult> Copy(std::string_view sourceKey, std::string_view destinationKey) = 0;
};

}  // namespace bf::storage
