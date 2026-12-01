#pragma once

// In-memory IStorageProvider with S3 semantics (sorted keys, delimiter listing, pagination,
// If-Match). Used by the demo mount and by unit tests, so the Cloud Files layer can be
// exercised without a server.

#include <atomic>
#include <map>
#include <memory>
#include <mutex>

#include "storage/storage_provider.h"

namespace bf::storage {

class MemoryStorageProvider final : public IStorageProvider {
public:
    void Add(std::string key, std::string data, TimePoint lastModified = std::chrono::system_clock::now());
    // Simulates a slow link for GetRange (0 = unlimited).
    void SetBytesPerSecond(uint64_t bytesPerSecond) { bytesPerSecond_ = bytesPerSecond; }
    // Simulates a network outage: every call fails with ErrorKind::Network.
    void SetOffline(bool offline) { offline_ = offline; }
    size_t ObjectCount() const;
    std::vector<ObjectInfo> Snapshot() const;
    // Called (outside the lock) after every Put/Delete/Copy. The demo uses it to show the "bucket".
    void SetOnChange(std::function<void()> onChange) { onChange_ = std::move(onChange); }

    Result<ListPage> List(const ListRequest& request) override;
    Result<ObjectInfo> Head(std::string_view key) override;
    Result<RangeResult> GetRange(const RangeRequest& request, const DataSink& sink) override;
    Result<PutResult> Put(std::string_view key, IUploadSource& source) override;
    Result<PutResult> MultipartUpload(std::string_view key, IUploadSource& source, uint64_t partSize,
                                      const ProgressCallback& progress) override;
    Status Delete(std::string_view key) override;
    Result<PutResult> Copy(std::string_view sourceKey, std::string_view destinationKey) override;

private:
    struct Object {
        std::shared_ptr<const std::string> data;
        std::string etag;
        TimePoint lastModified;
    };
    static ObjectInfo Info(const std::string& key, const Object& o);
    void Store(std::string key, std::string data, TimePoint lastModified);

    mutable std::mutex mutex_;
    std::map<std::string, Object> objects_;
    std::atomic<uint64_t> bytesPerSecond_{0};
    std::atomic<bool> offline_{false};
    std::function<void()> onChange_;

    std::optional<Error> Offline() const {
        if (!offline_) return std::nullopt;
        return Error{ErrorKind::Network, "simulated network outage", 0, {}, 12029};
    }

    void Changed() const {
        if (onChange_) onChange_();
    }
};

}  // namespace bf::storage
