// Integration tests against a real S3-compatible server. Skipped unless BF_IT_ENDPOINT is set:
//
//   BF_IT_ENDPOINT    http://127.0.0.1:9000
//   BF_IT_ACCESS_KEY  test key of a throwaway local server (tests only; the app itself takes
//   BF_IT_SECRET_KEY  keys exclusively from Windows Credential Manager)
//   BF_IT_REGION      default us-east-1
//   BF_IT_PATH_STYLE  default 1
//
// Each run creates its own bucket (bf-it-<random>) and deletes it at the end. See
// scripts/integration-tests.ps1 for running them against moto or MinIO.

#include <windows.h>

#include <gtest/gtest.h>

#include <random>

#include "common/strings.h"
#include "storage/crypto.h"
#include "storage/s3_provider.h"
#include "storage/upload_source.h"
#include "storage/winhttp_transport.h"
#include "sync/remote_ops.h"

using namespace bf;
using namespace bf::storage;
using namespace std::chrono;

namespace {

std::string Env(const wchar_t* name, std::string fallback = {}) {
    wchar_t buffer[2048];
    const DWORD n = GetEnvironmentVariableW(name, buffer, static_cast<DWORD>(std::size(buffer)));
    return n == 0 || n >= std::size(buffer) ? fallback : WideToUtf8(std::wstring_view(buffer, n));
}

std::string Download(IStorageProvider& s3, const std::string& key, uint64_t offset = 0,
                     std::optional<uint64_t> length = std::nullopt, std::string ifMatch = {}) {
    std::string out;
    auto r = s3.GetRange({key, offset, length, std::move(ifMatch)}, [&](std::string_view c) {
        out += c;
        return true;
    });
    EXPECT_TRUE(r) << key << ": " << r.error().ToString();
    return out;
}

std::string Put(IStorageProvider& s3, const std::string& key, std::string data) {
    StringUploadSource source(std::move(data));
    auto r = s3.Put(key, source);
    EXPECT_TRUE(r) << key << ": " << r.error().ToString();
    return r ? r->etag : std::string{};
}

std::vector<std::string> Keys(IStorageProvider& s3, const std::string& prefix) {
    auto keys = sync::ListAllKeys(s3, prefix);
    EXPECT_TRUE(keys) << keys.error().ToString();
    return keys ? *keys : std::vector<std::string>{};
}

class Integration : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        endpoint_ = Env(L"BF_IT_ENDPOINT");
        if (endpoint_.empty()) return;
        std::mt19937_64 rng(std::random_device{}());
        bucket_ = "bf-it-" + std::to_string(rng() % 1'000'000'000);
        transport_ = std::move(*WinHttpTransport::Create());
        // The provider has no CreateBucket (Bucketfold never creates buckets), so sign the two
        // bucket-level requests here with a provider pointed at the new bucket.
        auto s3 = MakeProvider(bucket_, Env(L"BF_IT_SECRET_KEY"));
        ASSERT_TRUE(s3);
        ASSERT_TRUE(BucketRequest("PUT")) << "could not create bucket " << bucket_;
    }

    static void TearDownTestSuite() {
        if (endpoint_.empty()) return;
        if (auto s3 = MakeProvider(bucket_, Env(L"BF_IT_SECRET_KEY"))) {
            for (const auto& key : Keys(*s3, "")) static_cast<void>(s3->Delete(key));
        }
        static_cast<void>(BucketRequest("DELETE"));
        transport_.reset();
    }

    void SetUp() override {
        if (endpoint_.empty()) GTEST_SKIP() << "set BF_IT_ENDPOINT to run integration tests";
        s3_ = MakeProvider(bucket_, Env(L"BF_IT_SECRET_KEY"));
        ASSERT_TRUE(s3_);
    }

    static std::unique_ptr<S3Provider> MakeProvider(const std::string& bucket, const std::string& secret) {
        S3Config config{endpoint_, Env(L"BF_IT_REGION", "us-east-1"), bucket, Env(L"BF_IT_PATH_STYLE", "1") != "0"};
        auto s3 = S3Provider::Create(config, {Env(L"BF_IT_ACCESS_KEY"), secret, {}}, transport_);
        return s3 ? std::move(*s3) : nullptr;
    }

    // PUT / DELETE on the bucket itself, signed like any other request.
    static bool BucketRequest(const char* method) {
        auto ep = ParseEndpoint(endpoint_);
        if (!ep) return false;
        const bool pathStyle = Env(L"BF_IT_PATH_STYLE", "1") != "0";
        HttpRequest req;
        req.method = method;
        req.secure = ep->secure;
        req.port = ep->port;
        req.host = pathStyle ? ep->host : bucket_ + "." + ep->host;
        req.target = pathStyle ? "/" + bucket_ : "/";
        const std::string hostHeader = pathStyle ? ep->HostHeader() : bucket_ + "." + ep->HostHeader();
        const std::string amzDate = FormatAmzDate(system_clock::now());
        const std::string emptyHash = crypto::Sha256Hex("");
        sigv4::SigningInput in;
        in.method = method;
        in.canonicalUri = req.target;
        in.payloadHash = emptyHash;
        in.amzDate = amzDate;
        in.region = Env(L"BF_IT_REGION", "us-east-1");
        in.headers = {{"host", hostHeader}, {"x-amz-date", amzDate}, {"x-amz-content-sha256", emptyHash}};
        const auto signature = sigv4::Sign(in, {Env(L"BF_IT_ACCESS_KEY"), Env(L"BF_IT_SECRET_KEY"), {}});
        req.headers = {{"x-amz-date", amzDate}, {"x-amz-content-sha256", emptyHash}, {"Authorization", signature.authorization}};
        auto r = transport_->Send(req, nullptr);
        return r && (r->status == 200 || r->status == 204);
    }

    static inline std::string endpoint_;
    static inline std::string bucket_;
    static inline std::shared_ptr<WinHttpTransport> transport_;
    std::unique_ptr<S3Provider> s3_;
};

}  // namespace

TEST_F(Integration, PutHeadAndRangedGet) {
    std::string data;
    for (int i = 0; i < 1000; ++i) data.push_back(static_cast<char>('a' + i % 26));
    const std::string etag = Put(*s3_, "basic/alphabet.txt", data);
    EXPECT_FALSE(etag.empty());

    auto info = s3_->Head("basic/alphabet.txt");
    ASSERT_TRUE(info) << info.error().ToString();
    EXPECT_EQ(info->size, 1000u);
    EXPECT_EQ(info->etag, etag);
    EXPECT_GT(info->lastModified, system_clock::now() - hours(24));

    EXPECT_EQ(Download(*s3_, "basic/alphabet.txt"), data);
    EXPECT_EQ(Download(*s3_, "basic/alphabet.txt", 100, 50), data.substr(100, 50));
    EXPECT_EQ(Download(*s3_, "basic/alphabet.txt", 990), data.substr(990));
    EXPECT_EQ(Download(*s3_, "basic/alphabet.txt", 0, 10), data.substr(0, 10));
}

TEST_F(Integration, EmptyObjectAndFolderMarker) {
    Put(*s3_, "empty/", "");
    Put(*s3_, "empty/zero.bin", "");
    EXPECT_EQ(s3_->Head("empty/zero.bin")->size, 0u);
    EXPECT_EQ(Download(*s3_, "empty/zero.bin"), "");
}

TEST_F(Integration, UnicodeAndSpecialCharacterKeys) {
    // Each of these exercises URI encoding in both the path and the signature.
    const std::vector<std::string> keys = {
        "unicode/\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD1\x96\xD1\x82 \xD1\x81\xD0\xB2\xD1\x96\xD1\x82.txt",  // Привіт світ.txt
        "unicode/a+b=c&d.txt", "unicode/with space/x y.txt", "unicode/100% (final)!.txt", "unicode/~tilde_and.dots..txt",
        "unicode/\xE4\xBD\xA0\xE5\xA5\xBD.md",  // 你好.md
    };
    for (const auto& key : keys) Put(*s3_, key, "content of " + key);
    for (const auto& key : keys) EXPECT_EQ(Download(*s3_, key), "content of " + key) << key;
    auto listed = Keys(*s3_, "unicode/");
    std::sort(listed.begin(), listed.end());
    auto expected = keys;
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(listed, expected);
}

TEST_F(Integration, DelimiterListingAndPagination) {
    for (int i = 0; i < 25; ++i) Put(*s3_, "page/file-" + std::to_string(100 + i) + ".txt", "x");
    for (const char* sub : {"page/sub1/a.txt", "page/sub2/b.txt", "page/sub2/deeper/c.txt"}) Put(*s3_, sub, "y");

    ListRequest req{"page/", "/", {}, 10};
    std::vector<std::string> files, folders;
    int pages = 0;
    do {
        auto page = s3_->List(req);
        ASSERT_TRUE(page) << page.error().ToString();
        ++pages;
        for (auto& o : page->objects) files.push_back(o.key);
        for (auto& p : page->commonPrefixes) folders.push_back(p);
        req.continuationToken = page->isTruncated ? page->nextContinuationToken : std::string{};
    } while (!req.continuationToken.empty());
    EXPECT_EQ(files.size(), 25u);
    EXPECT_EQ(folders, (std::vector<std::string>{"page/sub1/", "page/sub2/"}));
    EXPECT_GE(pages, 3);
}

TEST_F(Integration, CopyThenDeleteIsAMove) {
    const std::string etag = Put(*s3_, "move/source.txt", "moving");
    auto copied = s3_->Copy("move/source.txt", "move/target.txt");
    ASSERT_TRUE(copied) << copied.error().ToString();
    EXPECT_EQ(copied->etag, etag);  // single-part: same content, same MD5
    ASSERT_TRUE(s3_->Delete("move/source.txt"));
    EXPECT_EQ(s3_->Head("move/source.txt").error().kind, ErrorKind::NotFound);
    EXPECT_EQ(Download(*s3_, "move/target.txt"), "moving");
    EXPECT_TRUE(s3_->Delete("move/never-existed.txt"));  // deleting a missing key is not an error
}

TEST_F(Integration, MultipartUpload) {
    std::string data(12u << 20, '\0');
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<char>((i * 2654435761u) >> 24);
    StringUploadSource source(data);
    std::vector<uint64_t> progress;
    auto r = s3_->MultipartUpload("multipart/12MB.bin", source, 5u << 20, [&](uint64_t done, uint64_t) {
        progress.push_back(done);
        return true;
    });
    ASSERT_TRUE(r) << r.error().ToString();
    EXPECT_NE(r->etag.find('-'), std::string::npos) << "multipart ETags end in -<parts>: " << r->etag;
    EXPECT_EQ(progress.size(), 3u);  // 5 + 5 + 2 MiB
    EXPECT_EQ(s3_->Head("multipart/12MB.bin")->size, data.size());
    EXPECT_EQ(crypto::Sha256Hex(Download(*s3_, "multipart/12MB.bin")), crypto::Sha256Hex(data));
    EXPECT_EQ(Download(*s3_, "multipart/12MB.bin", (5u << 20) - 3, 6), data.substr((5u << 20) - 3, 6));  // across parts
}

TEST_F(Integration, IfMatchDetectsChangedObject) {
    const std::string oldEtag = Put(*s3_, "ifmatch/doc.txt", "version 1");
    EXPECT_EQ(Download(*s3_, "ifmatch/doc.txt", 0, std::nullopt, oldEtag), "version 1");
    Put(*s3_, "ifmatch/doc.txt", "version 2, longer");
    auto r = s3_->GetRange({"ifmatch/doc.txt", 0, std::nullopt, oldEtag}, [](std::string_view) { return true; });
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ErrorKind::PreconditionFailed);
}

TEST_F(Integration, ErrorsAreMapped) {
    auto missing = s3_->Head("errors/missing.txt");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().kind, ErrorKind::NotFound);

    auto noBucket = MakeProvider(bucket_ + "-does-not-exist", Env(L"BF_IT_SECRET_KEY"));
    auto listed = noBucket->List({});
    ASSERT_FALSE(listed);
    EXPECT_EQ(listed.error().kind, ErrorKind::NotFound) << listed.error().ToString();
}

TEST_F(Integration, WrongSecretIsRejected) {
    auto bad = MakeProvider(bucket_, "definitely-not-the-secret");
    auto listed = bad->List({});
    if (listed) {
        GTEST_SKIP() << "this server does not verify signatures (moto, for example); SigV4 is covered by the AWS "
                        "test vectors instead";
    }
    EXPECT_EQ(listed.error().kind, ErrorKind::Auth) << listed.error().ToString();
}

TEST_F(Integration, TrashMoveAndPurge) {
    Put(*s3_, "trash-it/keep.txt", "keep");
    Put(*s3_, "trash-it/folder/", "");
    Put(*s3_, "trash-it/folder/inner.txt", "inner");
    const TimePoint longAgo = sys_days{2020y / January / 1} + 12h;
    auto file = sync::MoveToTrash(*s3_, "trash-it/keep.txt", false, longAgo);
    ASSERT_TRUE(file) << file.error().ToString();
    auto folder = sync::MoveToTrash(*s3_, "trash-it/folder/", true, system_clock::now());
    ASSERT_TRUE(folder) << folder.error().ToString();
    EXPECT_TRUE(Keys(*s3_, "trash-it/").empty());
    EXPECT_EQ(Keys(*s3_, std::string(sync::kTrashPrefix)).size(), 3u);

    auto purged = sync::PurgeTrash(*s3_, system_clock::now(), 30);
    ASSERT_TRUE(purged) << purged.error().ToString();
    EXPECT_EQ(purged->deleted, 1u);  // only the 2020 entry
    EXPECT_EQ(Keys(*s3_, std::string(sync::kTrashPrefix)).size(), 2u);
}
