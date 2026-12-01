#include "storage/memory_provider.h"

#include <algorithm>
#include <thread>

#include "storage/crypto.h"

namespace bf::storage {

void MemoryStorageProvider::Add(std::string key, std::string data, TimePoint lastModified) {
    Store(std::move(key), std::move(data), lastModified);
}

void MemoryStorageProvider::Store(std::string key, std::string data, TimePoint lastModified) {
    Object o;
    o.etag = crypto::Sha256Hex(data).substr(0, 32);
    o.data = std::make_shared<const std::string>(std::move(data));
    o.lastModified = lastModified;
    std::lock_guard lock(mutex_);
    objects_[std::move(key)] = std::move(o);
}

size_t MemoryStorageProvider::ObjectCount() const {
    std::lock_guard lock(mutex_);
    return objects_.size();
}

std::vector<ObjectInfo> MemoryStorageProvider::Snapshot() const {
    std::lock_guard lock(mutex_);
    std::vector<ObjectInfo> out;
    out.reserve(objects_.size());
    for (const auto& [key, o] : objects_) out.push_back(Info(key, o));
    return out;
}

ObjectInfo MemoryStorageProvider::Info(const std::string& key, const Object& o) {
    return ObjectInfo{key, o.data->size(), o.etag, o.lastModified, "STANDARD"};
}

Result<ListPage> MemoryStorageProvider::List(const ListRequest& request) {
    if (auto e = Offline()) return *e;
    if (request.maxKeys <= 0) return Error{ErrorKind::InvalidArgument, "maxKeys must be positive"};
    std::lock_guard lock(mutex_);

    // Continuation token: 'K' + last key or 'P' + last common prefix returned (opaque to callers).
    std::string resumeAfter;
    bool resumeAfterPrefix = false;
    if (!request.continuationToken.empty()) {
        resumeAfterPrefix = request.continuationToken.front() == 'P';
        resumeAfter = request.continuationToken.substr(1);
    }

    ListPage page;
    auto it = resumeAfter.empty() ? objects_.lower_bound(request.prefix) : objects_.upper_bound(resumeAfter);
    int count = 0;
    std::string lastToken;
    for (; it != objects_.end(); ++it) {
        const std::string& key = it->first;
        if (!key.starts_with(request.prefix)) break;  // keys with a prefix are contiguous
        if (resumeAfterPrefix && key.starts_with(resumeAfter)) continue;

        const std::string_view rest = std::string_view(key).substr(request.prefix.size());
        const size_t d = request.delimiter.empty() ? std::string_view::npos : rest.find(request.delimiter);
        if (d != std::string_view::npos) {
            std::string common = request.prefix + std::string(rest.substr(0, d + request.delimiter.size()));
            if (!page.commonPrefixes.empty() && page.commonPrefixes.back() == common) continue;
            if (count == request.maxKeys) {
                page.isTruncated = true;
                break;
            }
            lastToken = "P" + common;
            page.commonPrefixes.push_back(std::move(common));
        } else {
            if (count == request.maxKeys) {
                page.isTruncated = true;
                break;
            }
            lastToken = "K" + key;
            page.objects.push_back(Info(key, it->second));
        }
        ++count;
    }
    if (page.isTruncated) page.nextContinuationToken = lastToken;
    return page;
}

Result<ObjectInfo> MemoryStorageProvider::Head(std::string_view key) {
    if (auto e = Offline()) return *e;
    std::lock_guard lock(mutex_);
    const auto it = objects_.find(std::string(key));
    if (it == objects_.end()) return Error{ErrorKind::NotFound, "no such key: " + std::string(key), 404};
    return Info(it->first, it->second);
}

Result<RangeResult> MemoryStorageProvider::GetRange(const RangeRequest& request, const DataSink& sink) {
    if (auto e = Offline()) return *e;
    std::shared_ptr<const std::string> data;
    RangeResult result;
    {
        std::lock_guard lock(mutex_);
        const auto it = objects_.find(request.key);
        if (it == objects_.end()) return Error{ErrorKind::NotFound, "no such key: " + request.key, 404};
        if (!request.ifMatch.empty() && request.ifMatch != it->second.etag) {
            return Error{ErrorKind::PreconditionFailed, "object changed: " + request.key, 412};
        }
        data = it->second.data;
        result.etag = it->second.etag;
    }
    result.objectSize = data->size();
    if (request.offset > data->size() || (request.offset == data->size() && data->size() > 0)) {
        return Error{ErrorKind::Http, "range not satisfiable", 416};
    }
    const uint64_t available = data->size() - request.offset;
    const uint64_t length = std::min(request.length.value_or(available), available);

    constexpr size_t kChunk = 64 * 1024;
    const auto started = std::chrono::steady_clock::now();
    for (uint64_t done = 0; done < length;) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(kChunk, length - done));
        if (const uint64_t bps = bytesPerSecond_.load()) {
            // Pace by total elapsed time: per-chunk Sleep() of a few ms rounds up to the ~15.6 ms
            // timer tick and would halve the simulated speed.
            std::this_thread::sleep_until(started + std::chrono::microseconds((done + n) * 1'000'000ull / bps));
        }
        if (!sink(std::string_view(*data).substr(static_cast<size_t>(request.offset + done), n))) {
            return Error{ErrorKind::Cancelled, "download cancelled"};
        }
        done += n;
        result.bytesReceived = done;
    }
    return result;
}

Result<PutResult> MemoryStorageProvider::Put(std::string_view key, IUploadSource& source) {
    if (auto e = Offline()) return *e;
    std::string data(static_cast<size_t>(source.Size()), '\0');
    for (uint64_t done = 0; done < data.size();) {
        auto n = source.ReadAt(done, std::span(data.data() + done, data.size() - static_cast<size_t>(done)));
        if (!n) return std::move(n).error();
        if (*n == 0) return Error{ErrorKind::Internal, "upload source ended early"};
        done += *n;
    }
    Store(std::string(key), std::move(data), std::chrono::system_clock::now());
    PutResult result{Head(key)->etag};
    Changed();
    return result;
}

Result<PutResult> MemoryStorageProvider::MultipartUpload(std::string_view key, IUploadSource& source, uint64_t,
                                                         const ProgressCallback& progress) {
    auto r = Put(key, source);
    if (r && progress) progress(source.Size(), source.Size());
    return r;
}

Status MemoryStorageProvider::Delete(std::string_view key) {
    if (auto e = Offline()) return *e;
    {
        std::lock_guard lock(mutex_);
        objects_.erase(std::string(key));  // S3 DeleteObject succeeds for missing keys too
    }
    Changed();
    return {};
}

Result<PutResult> MemoryStorageProvider::Copy(std::string_view sourceKey, std::string_view destinationKey) {
    if (auto e = Offline()) return *e;
    PutResult result;
    {
        std::lock_guard lock(mutex_);
        const auto it = objects_.find(std::string(sourceKey));
        if (it == objects_.end()) return Error{ErrorKind::NotFound, "no such key: " + std::string(sourceKey), 404};
        Object copy = it->second;
        copy.lastModified = std::chrono::system_clock::now();
        result.etag = copy.etag;
        objects_[std::string(destinationKey)] = std::move(copy);
    }
    Changed();
    return result;
}

}  // namespace bf::storage
