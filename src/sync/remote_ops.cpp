#include "sync/remote_ops.h"

namespace bf::sync {

Result<std::vector<std::string>> ListAllKeys(storage::IStorageProvider& storage, const std::string& prefix) {
    std::vector<std::string> keys;
    storage::ListRequest request{prefix, "", {}, 1000};
    do {
        auto page = storage.List(request);
        if (!page) return std::move(page).error();
        for (auto& o : page->objects) keys.push_back(std::move(o.key));
        request.continuationToken = page->isTruncated ? page->nextContinuationToken : std::string{};
    } while (!request.continuationToken.empty());
    return keys;
}

Result<PrefixCopy> CopyPrefix(storage::IStorageProvider& storage, const std::string& fromPrefix,
                              const std::string& toPrefix) {
    if (fromPrefix.empty() || fromPrefix.back() != '/' || toPrefix.empty() || toPrefix.back() != '/') {
        return Error{ErrorKind::InvalidArgument, "CopyPrefix needs folder prefixes ending with '/'"};
    }
    if (toPrefix.starts_with(fromPrefix)) {
        return Error{ErrorKind::InvalidArgument, "cannot move a folder into itself"};
    }
    auto keys = ListAllKeys(storage, fromPrefix);
    if (!keys) return std::move(keys).error();

    PrefixCopy result;
    for (const auto& key : *keys) {
        const std::string destination = toPrefix + key.substr(fromPrefix.size());
        auto copied = storage.Copy(key, destination);
        if (!copied) return std::move(copied).error();
        result.newEtags[destination] = copied->etag;
        result.sourceKeys.push_back(key);
    }
    return result;
}

Status DeleteKeys(storage::IStorageProvider& storage, const std::vector<std::string>& keys) {
    Status first;
    for (const auto& key : keys) {
        auto st = storage.Delete(key);
        if (!st && first) first = std::move(st);
    }
    return first;
}

Status DeletePrefix(storage::IStorageProvider& storage, const std::string& prefix) {
    auto keys = ListAllKeys(storage, prefix);
    if (!keys) return std::move(keys).error();
    return DeleteKeys(storage, *keys);
}

std::string TrashBatchFolder(TimePoint now) {
    // FormatAmzDate gives "20261201T114933Z"; make it readable: "2026-12-01T114933Z/".
    const std::string s = FormatAmzDate(now);
    return s.substr(0, 4) + "-" + s.substr(4, 2) + "-" + s.substr(6, 2) + s.substr(8) + "/";
}

Result<std::string> MoveToTrash(storage::IStorageProvider& storage, const std::string& keyOrPrefix, bool folder,
                                TimePoint now) {
    if (keyOrPrefix.empty() || keyOrPrefix.starts_with(kTrashPrefix)) {
        return Error{ErrorKind::InvalidArgument, "cannot move '" + keyOrPrefix + "' to the trash"};
    }
    const std::string destination = std::string(kTrashPrefix) + TrashBatchFolder(now) + keyOrPrefix;
    if (!folder) {
        // Copy first, delete only after the copy exists: a failure never loses the object.
        auto copied = storage.Copy(keyOrPrefix, destination);
        if (!copied) {
            if (copied.error().kind == ErrorKind::NotFound) return destination;  // already gone
            return std::move(copied).error();
        }
        if (auto st = storage.Delete(keyOrPrefix); !st) return std::move(st).error();
        return destination;
    }
    auto copied = CopyPrefix(storage, keyOrPrefix, destination);
    if (!copied) return std::move(copied).error();
    if (auto st = DeleteKeys(storage, copied->sourceKeys); !st) return std::move(st).error();
    return destination;
}

namespace {

// "2026-12-01T114933Z" -> that day (time of day is irrelevant for a retention in days).
std::optional<TimePoint> ParseBatchDay(std::string_view batch) {
    if (batch.size() < 10) return std::nullopt;
    return ParseIso8601(std::string(batch.substr(0, 10)) + "T00:00:00Z");
}

}  // namespace

Result<PurgeResult> PurgeTrash(storage::IStorageProvider& storage, TimePoint now, int retentionDays) {
    auto keys = ListAllKeys(storage, std::string(kTrashPrefix));
    if (!keys) return std::move(keys).error();
    const TimePoint cutoff = now - std::chrono::days(retentionDays);
    PurgeResult result;
    std::vector<std::string> expired;
    for (auto& key : *keys) {
        const std::string_view rest = std::string_view(key).substr(kTrashPrefix.size());
        const auto day = ParseBatchDay(rest.substr(0, rest.find('/')));
        if (day && *day < cutoff) {
            expired.push_back(std::move(key));
        } else {
            ++result.kept;
        }
    }
    if (auto st = DeleteKeys(storage, expired); !st) return std::move(st).error();
    result.deleted = expired.size();
    return result;
}

}  // namespace bf::sync
