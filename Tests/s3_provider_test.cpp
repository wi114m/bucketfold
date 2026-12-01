// S3Provider against a fake HTTP transport: request construction, addressing styles,
// response handling and error mapping, with no network.

#include <gtest/gtest.h>

#include <deque>

#include "storage/s3_provider.h"
#include "storage/upload_source.h"

using namespace bf;
using namespace bf::storage;
using namespace std::chrono;

namespace {

class FakeTransport final : public IHttpTransport {
public:
    std::vector<HttpRequest> requests;
    std::deque<HttpResponse> responses;

    Result<HttpResponse> Send(const HttpRequest& request, BodyStream* stream) override {
        requests.push_back(request);
        if (request.bodySource) {  // drain a streaming body like the real transport does
            std::string& body = requests.back().body;
            std::vector<char> chunk(7);
            while (body.size() < request.bodySize) {
                auto n = request.bodySource(body.size(), std::span(chunk.data(), chunk.size()));
                if (!n) return std::move(n).error();
                if (*n == 0) break;
                body.append(chunk.data(), *n);
            }
        }
        if (responses.empty()) return Error{ErrorKind::Network, "no scripted response"};
        HttpResponse response = std::move(responses.front());
        responses.pop_front();

        BodyAction action = BodyAction::Buffer;
        if (stream && stream->onResponse) action = stream->onResponse(response);
        if (action == BodyAction::Abort) {
            response.body.clear();
            return response;
        }
        if (action == BodyAction::Stream) {
            const std::string body = std::move(response.body);
            response.body.clear();
            for (size_t i = 0; i < body.size(); i += 3) {  // small chunks to exercise the logic
                if (!stream->onData(std::string_view(body).substr(i, 3))) {
                    return Error{ErrorKind::Cancelled, "stopped"};
                }
            }
        }
        return response;
    }

    const std::string* RequestHeader(std::string_view name) const {
        for (const auto& h : requests.back().headers) {
            if (EqualsIgnoreCaseAscii(h.name, name)) return &h.value;
        }
        return nullptr;
    }
};

TimePoint FixedTime() {
    return sys_days{2013y / May / 24} + 0h;
}

struct Fixture {
    std::shared_ptr<FakeTransport> transport = std::make_shared<FakeTransport>();
    std::unique_ptr<S3Provider> s3;

    explicit Fixture(S3Config config,
                     sigv4::Credentials creds = {"AKIAIOSFODNN7EXAMPLE", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY", {}}) {
        auto created = S3Provider::Create(std::move(config), std::move(creds), transport, FixedTime);
        EXPECT_TRUE(created) << created.error().ToString();
        if (created) s3 = std::move(*created);
    }
};

S3Config MinioConfig() {
    return S3Config{"http://localhost:9000", "us-east-1", "my-bucket", true};
}

HttpResponse Response(int status, std::vector<HttpHeader> headers = {}, std::string body = {}) {
    return HttpResponse{status, std::move(headers), std::move(body)};
}

}  // namespace

// End-to-end check of BuildRequest + signing: this is exactly AWS's documented "GET Object"
// example (virtual-hosted, Range bytes=0-9), so the Authorization header must match the docs.
TEST(S3Provider, GetRangeMatchesAwsDocumentedExample) {
    Fixture f(S3Config{"https://s3.amazonaws.com", "us-east-1", "examplebucket", false});
    f.transport->responses.push_back(Response(206, {{"Content-Range", "bytes 0-9/100"}}, "0123456789"));

    std::string got;
    auto r = f.s3->GetRange({"test.txt", 0, 10, {}}, [&](std::string_view c) {
        got += c;
        return true;
    });
    ASSERT_TRUE(r) << r.error().ToString();
    const auto& req = f.transport->requests.back();
    EXPECT_EQ(req.host, "examplebucket.s3.amazonaws.com");
    EXPECT_EQ(req.target, "/test.txt");
    EXPECT_TRUE(req.secure);
    EXPECT_EQ(*f.transport->RequestHeader("range"), "bytes=0-9");
    EXPECT_EQ(*f.transport->RequestHeader("Authorization"),
              "AWS4-HMAC-SHA256 Credential=AKIAIOSFODNN7EXAMPLE/20130524/us-east-1/s3/aws4_request, "
              "SignedHeaders=host;range;x-amz-content-sha256;x-amz-date, "
              "Signature=f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41");
    EXPECT_EQ(got, "0123456789");
    EXPECT_EQ(r->bytesReceived, 10u);
    EXPECT_EQ(r->objectSize, 100u);
}

TEST(S3Provider, ListPathStyle) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(200, {}, R"(<ListBucketResult>
        <IsTruncated>false</IsTruncated>
        <Contents><Key>photos/a.jpg</Key><Size>5</Size><ETag>"e1"</ETag><LastModified>2024-01-02T03:04:05Z</LastModified></Contents>
        <CommonPrefixes><Prefix>photos/2024/</Prefix></CommonPrefixes>
      </ListBucketResult>)"));

    auto page = f.s3->List({"photos/", "/", {}, 1000});
    ASSERT_TRUE(page) << page.error().ToString();
    const auto& req = f.transport->requests.back();
    EXPECT_EQ(req.method, "GET");
    EXPECT_FALSE(req.secure);
    EXPECT_EQ(req.host, "localhost");
    EXPECT_EQ(req.port, 9000);
    EXPECT_EQ(req.target, "/my-bucket?delimiter=%2F&list-type=2&max-keys=1000&prefix=photos%2F");
    const std::string& auth = *f.transport->RequestHeader("Authorization");
    EXPECT_TRUE(auth.starts_with("AWS4-HMAC-SHA256 Credential=AKIAIOSFODNN7EXAMPLE/20130524/us-east-1/s3/aws4_request, "
                                 "SignedHeaders=host;x-amz-content-sha256;x-amz-date, Signature="))
        << auth;
    ASSERT_EQ(page->objects.size(), 1u);
    EXPECT_EQ(page->objects[0].key, "photos/a.jpg");
    EXPECT_EQ(page->commonPrefixes, std::vector<std::string>{"photos/2024/"});
}

TEST(S3Provider, ListSendsContinuationToken) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(200, {}, "<ListBucketResult/>"));
    ASSERT_TRUE(f.s3->List({"", "/", "abc/def=", 100}));
    EXPECT_EQ(f.transport->requests.back().target,
              "/my-bucket?continuation-token=abc%2Fdef%3D&delimiter=%2F&list-type=2&max-keys=100");
}

TEST(S3Provider, VirtualHostedList) {
    Fixture f(S3Config{"https://s3.eu-west-1.amazonaws.com", "eu-west-1", "my-bucket", false});
    f.transport->responses.push_back(Response(200, {}, "<ListBucketResult/>"));
    ASSERT_TRUE(f.s3->List({}));
    const auto& req = f.transport->requests.back();
    EXPECT_EQ(req.host, "my-bucket.s3.eu-west-1.amazonaws.com");
    EXPECT_EQ(req.target, "/?delimiter=%2F&list-type=2&max-keys=1000");
}

TEST(S3Provider, KeysAreEncodedPerSegment) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(200));
    ASSERT_TRUE(f.s3->Head("dir/my file+\xC3\xBC.txt"));
    EXPECT_EQ(f.transport->requests.back().target, "/my-bucket/dir/my%20file%2B%C3%BC.txt");
}

TEST(S3Provider, HeadParsesHeaders) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(200, {{"Content-Length", "434234"},
                                                    {"ETag", "\"fba9dede5f27731c9771645a39863328\""},
                                                    {"Last-Modified", "Wed, 12 Oct 2009 17:50:00 GMT"}}));
    auto info = f.s3->Head("a.jpg");
    ASSERT_TRUE(info) << info.error().ToString();
    EXPECT_EQ(f.transport->requests.back().method, "HEAD");
    EXPECT_EQ(info->size, 434234u);
    EXPECT_EQ(info->etag, "fba9dede5f27731c9771645a39863328");
    EXPECT_EQ(info->lastModified, sys_days{2009y / October / 12} + 17h + 50min);
}

TEST(S3Provider, HeadNotFound) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(404));
    auto info = f.s3->Head("missing.txt");
    ASSERT_FALSE(info);
    EXPECT_EQ(info.error().kind, ErrorKind::NotFound);
    EXPECT_EQ(info.error().httpStatus, 404);
}

TEST(S3Provider, ErrorBodyIsMapped) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(403, {}, R"(<Error><Code>SignatureDoesNotMatch</Code>
        <Message>The request signature we calculated does not match the signature you provided.</Message></Error>)"));
    auto page = f.s3->List({});
    ASSERT_FALSE(page);
    EXPECT_EQ(page.error().kind, ErrorKind::Auth);
    EXPECT_EQ(page.error().s3Code, "SignatureDoesNotMatch");
    EXPECT_NE(page.error().message.find("check the secret key"), std::string::npos) << page.error().message;
    EXPECT_FALSE(page.error().IsRetryable());
}

TEST(S3Provider, ServerErrorsAreRetryable) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(503, {}, "<Error><Code>SlowDown</Code></Error>"));
    auto page = f.s3->List({});
    ASSERT_FALSE(page);
    EXPECT_TRUE(page.error().IsRetryable());
}

TEST(S3Provider, GetRangeOpenEndedAndIfMatch) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(206, {{"Content-Range", "bytes 5-9/10"}, {"ETag", "\"e1\""}}, "56789"));
    std::string got;
    auto r = f.s3->GetRange({"f.bin", 5, std::nullopt, "e1"}, [&](std::string_view c) {
        got += c;
        return true;
    });
    ASSERT_TRUE(r) << r.error().ToString();
    EXPECT_EQ(*f.transport->RequestHeader("range"), "bytes=5-");
    EXPECT_EQ(*f.transport->RequestHeader("if-match"), "\"e1\"");
    EXPECT_EQ(got, "56789");
    EXPECT_EQ(r->etag, "e1");
}

TEST(S3Provider, GetWholeObjectSendsNoRange) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(200, {{"Content-Length", "4"}}, "abcd"));
    std::string got;
    auto r = f.s3->GetRange({"f.bin"}, [&](std::string_view c) {
        got += c;
        return true;
    });
    ASSERT_TRUE(r) << r.error().ToString();
    EXPECT_EQ(f.transport->RequestHeader("range"), nullptr);
    EXPECT_EQ(got, "abcd");
    EXPECT_EQ(r->objectSize, 4u);
}

TEST(S3Provider, GetRangeWhenServerIgnoresRangeFromZero) {
    // Some servers answer a range with 200 + the full object; we must deliver only what was asked.
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(200, {{"Content-Length", "10"}}, "0123456789"));
    std::string got;
    auto r = f.s3->GetRange({"f.bin", 0, 4, {}}, [&](std::string_view c) {
        got += c;
        return true;
    });
    ASSERT_TRUE(r) << r.error().ToString();
    EXPECT_EQ(got, "0123");
}

TEST(S3Provider, GetRangeRejects200ForNonZeroOffset) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(200, {{"Content-Length", "10"}}, "0123456789"));
    std::string got;
    auto r = f.s3->GetRange({"f.bin", 5, 2, {}}, [&](std::string_view c) {
        got += c;
        return true;
    });
    ASSERT_FALSE(r);
    EXPECT_TRUE(got.empty());
}

TEST(S3Provider, GetRangePreconditionFailed) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(412, {}, "<Error><Code>PreconditionFailed</Code></Error>"));
    auto r = f.s3->GetRange({"f.bin", 0, 10, "old-etag"}, [](std::string_view) { return true; });
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ErrorKind::PreconditionFailed);
}

TEST(S3Provider, GetRangeCancelledBySink) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(206, {{"Content-Range", "bytes 0-9/10"}}, "0123456789"));
    auto r = f.s3->GetRange({"f.bin", 0, 10, {}}, [](std::string_view) { return false; });
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ErrorKind::Cancelled);
}

TEST(S3Provider, GetRangeDetectsShortBody) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(206, {{"Content-Range", "bytes 0-9/10"}}, "01234"));
    auto r = f.s3->GetRange({"f.bin", 0, 10, {}}, [](std::string_view) { return true; });
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ErrorKind::Network);
    EXPECT_TRUE(r.error().IsRetryable());
}

TEST(S3Provider, SessionTokenIsSentAndSigned) {
    Fixture f(MinioConfig(), {"AKID", "SECRET", "TOKEN"});
    f.transport->responses.push_back(Response(200, {}, "<ListBucketResult/>"));
    ASSERT_TRUE(f.s3->List({}));
    EXPECT_EQ(*f.transport->RequestHeader("x-amz-security-token"), "TOKEN");
    EXPECT_NE(f.transport->RequestHeader("Authorization")->find("x-amz-security-token"), std::string::npos);
}

TEST(S3Provider, PutStreamsBodyAndSignsItsHash) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(200, {{"ETag", "\"new-etag\""}}));
    StringUploadSource source("Welcome to Amazon S3.");
    auto r = f.s3->Put("docs/a b.txt", source);
    ASSERT_TRUE(r) << r.error().ToString();
    EXPECT_EQ(r->etag, "new-etag");
    const auto& req = f.transport->requests.back();
    EXPECT_EQ(req.method, "PUT");
    EXPECT_EQ(req.target, "/my-bucket/docs/a%20b.txt");
    EXPECT_EQ(req.body, "Welcome to Amazon S3.");
    EXPECT_EQ(req.bodySize, 21u);
    // Same payload as AWS's documented PUT example, so the same hash.
    EXPECT_EQ(*f.transport->RequestHeader("x-amz-content-sha256"),
              "44ce7dd67c959e0d3524ffac1771dfbba87d2b6b4b4e99e42034a8b803f8b072");
    EXPECT_NE(f.transport->RequestHeader("Authorization")->find("content-type;host;x-amz-content-sha256;x-amz-date"),
              std::string::npos);
}

TEST(S3Provider, PutEmptyObject) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(200, {{"ETag", "\"d41d8cd98f00b204e9800998ecf8427e\""}}));
    StringUploadSource empty("");
    ASSERT_TRUE(f.s3->Put("folder/", empty));
    EXPECT_EQ(*f.transport->RequestHeader("x-amz-content-sha256"),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST(S3Provider, DeleteAcceptsMissingKeys) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(204));
    f.transport->responses.push_back(Response(404));
    f.transport->responses.push_back(Response(403, {}, "<Error><Code>AccessDenied</Code></Error>"));
    EXPECT_TRUE(f.s3->Delete("a.txt"));
    EXPECT_EQ(f.transport->requests.back().method, "DELETE");
    EXPECT_TRUE(f.s3->Delete("already-gone.txt"));
    auto denied = f.s3->Delete("protected.txt");
    ASSERT_FALSE(denied);
    EXPECT_EQ(denied.error().kind, ErrorKind::Auth);
}

TEST(S3Provider, CopySendsEncodedSourceAndParsesResult) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(200, {}, R"(<CopyObjectResult>
        <LastModified>2024-01-02T03:04:05.000Z</LastModified><ETag>"copied-etag"</ETag></CopyObjectResult>)"));
    auto r = f.s3->Copy("old dir/a+b.txt", "new/a+b.txt");
    ASSERT_TRUE(r) << r.error().ToString();
    EXPECT_EQ(r->etag, "copied-etag");
    const auto& req = f.transport->requests.back();
    EXPECT_EQ(req.method, "PUT");
    EXPECT_EQ(req.target, "/my-bucket/new/a%2Bb.txt");
    EXPECT_EQ(*f.transport->RequestHeader("x-amz-copy-source"), "/my-bucket/old%20dir/a%2Bb.txt");
}

TEST(S3Provider, CopyErrorInside200) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(
        Response(200, {}, "<Error><Code>InternalError</Code><Message>We encountered an internal error.</Message></Error>"));
    auto r = f.s3->Copy("a", "b");
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().s3Code, "InternalError");
    EXPECT_TRUE(r.error().IsRetryable());
}

TEST(S3Provider, MultipartUploadCreateUploadPartsComplete) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(Response(200, {}, R"(<InitiateMultipartUploadResult>
        <Bucket>my-bucket</Bucket><Key>big.bin</Key><UploadId>UP-123</UploadId></InitiateMultipartUploadResult>)"));
    f.transport->responses.push_back(Response(200, {{"ETag", "\"p1\""}}));
    f.transport->responses.push_back(Response(200, {{"ETag", "\"p2\""}}));
    f.transport->responses.push_back(Response(200, {}, R"(<CompleteMultipartUploadResult>
        <ETag>"final-2"</ETag></CompleteMultipartUploadResult>)"));

    const std::string data((5u << 20) + 10, 'x');  // just over the 5 MiB minimum part: 2 parts
    StringUploadSource source(data);
    std::vector<uint64_t> progress;
    auto r = f.s3->MultipartUpload("big.bin", source, 1, [&](uint64_t done, uint64_t) {
        progress.push_back(done);
        return true;
    });
    ASSERT_TRUE(r) << r.error().ToString();
    EXPECT_EQ(r->etag, "final-2");
    ASSERT_EQ(f.transport->requests.size(), 4u);
    EXPECT_EQ(f.transport->requests[0].method, "POST");
    EXPECT_EQ(f.transport->requests[0].target, "/my-bucket/big.bin?uploads=");
    EXPECT_EQ(f.transport->requests[1].target, "/my-bucket/big.bin?partNumber=1&uploadId=UP-123");
    EXPECT_EQ(f.transport->requests[1].body.size(), 5u << 20);  // part size raised to the S3 minimum
    EXPECT_EQ(f.transport->requests[2].body.size(), 10u);
    EXPECT_EQ(f.transport->requests[3].target, "/my-bucket/big.bin?uploadId=UP-123");
    EXPECT_EQ(f.transport->requests[3].body,
              "<CompleteMultipartUpload><Part><PartNumber>1</PartNumber><ETag>\"p1\"</ETag></Part>"
              "<Part><PartNumber>2</PartNumber><ETag>\"p2\"</ETag></Part></CompleteMultipartUpload>");
    EXPECT_EQ(progress, (std::vector<uint64_t>{5u << 20, (5u << 20) + 10}));
}

TEST(S3Provider, MultipartUploadAbortsOnPermanentFailure) {
    Fixture f(MinioConfig());
    f.transport->responses.push_back(
        Response(200, {}, "<InitiateMultipartUploadResult><UploadId>UP-9</UploadId></InitiateMultipartUploadResult>"));
    f.transport->responses.push_back(Response(403, {}, "<Error><Code>AccessDenied</Code></Error>"));
    f.transport->responses.push_back(Response(204));  // AbortMultipartUpload
    StringUploadSource source(std::string(100, 'x'));
    auto r = f.s3->MultipartUpload("x.bin", source, 0, {});
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ErrorKind::Auth);
    EXPECT_EQ(f.transport->requests.back().method, "DELETE");
    EXPECT_EQ(f.transport->requests.back().target, "/my-bucket/x.bin?uploadId=UP-9");
}

TEST(S3Provider, CreateValidatesConfig) {
    auto t = std::make_shared<FakeTransport>();
    EXPECT_FALSE(S3Provider::Create({"http://localhost:9000", "us-east-1", "", true}, {"a", "b", {}}, t));
    EXPECT_FALSE(S3Provider::Create(MinioConfig(), {"", "b", {}}, t));
    EXPECT_FALSE(S3Provider::Create({"ftp://x", "us-east-1", "b", true}, {"a", "b", {}}, t));
    EXPECT_FALSE(S3Provider::Create(MinioConfig(), {"a", "b", {}}, nullptr));
}
