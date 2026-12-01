#include "core/storage_factory.h"

#include "common/strings.h"
#include "common/version.h"
#include "storage/demo_store.h"
#include "storage/s3_provider.h"
#include "storage/winhttp_transport.h"

namespace bf {
namespace {

std::shared_ptr<storage::WinHttpTransport> SharedTransport() {
    // One WinHTTP session for every profile: connections are pooled per host inside it.
    static std::shared_ptr<storage::WinHttpTransport> transport = [] {
        storage::WinHttpOptions options;
        options.userAgent = L"Bucketfold/" + Utf8ToWide(kVersion);
        auto t = storage::WinHttpTransport::Create(options);
        return t ? std::move(*t) : nullptr;
    }();
    return transport;
}

}  // namespace

Result<std::shared_ptr<storage::IStorageProvider>> CreateStorage(const config::Profile& p, const config::S3Keys& keys) {
    if (p.IsDemo()) return std::shared_ptr<storage::IStorageProvider>(storage::MakeDemoStorage(false));
    auto transport = SharedTransport();
    if (!transport) return Error{ErrorKind::Network, "WinHTTP is not available"};
    storage::S3Config c{p.endpoint, p.region, p.bucket, p.pathStyle};
    auto s3 = storage::S3Provider::Create(std::move(c), {keys.accessKeyId, keys.secretAccessKey, {}}, transport);
    if (!s3) return std::move(s3).error();
    return std::shared_ptr<storage::IStorageProvider>(std::move(*s3));
}

Result<std::shared_ptr<storage::IStorageProvider>> CreateStorageWithStoredKeys(const config::Profile& p) {
    config::S3Keys keys;
    if (!p.IsDemo()) {
        auto loaded = config::LoadKeys(p.id);
        if (!loaded) return std::move(loaded).error();
        keys = std::move(*loaded);
    }
    return CreateStorage(p, keys);
}

Status TestConnection(const config::Profile& p, const config::S3Keys& keys) {
    auto storage = CreateStorage(p, keys);
    if (!storage) return std::move(storage).error();
    auto page = (*storage)->List({"", "/", {}, 1});
    if (!page) return std::move(page).error();
    return {};
}

}  // namespace bf
