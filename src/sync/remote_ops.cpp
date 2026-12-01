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

}  // namespace bf::sync
