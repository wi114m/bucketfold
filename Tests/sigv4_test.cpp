// SigV4 against AWS's published examples. Expected values are copied from AWS documentation,
// never produced by this code:
//  [S3]    S3 API Reference, "Signature Calculations for the Authorization Header: Transferring
//          Payload in a Single Chunk (AWS Signature Version 4)", example requests.
//  [Suite] AWS SigV4 test suite (aws-sig-v4-test-suite), get-vanilla*.
//  [IAM]   IAM User Guide, "Examples of how to derive a signing key for Signature Version 4".

#include <gtest/gtest.h>

#include "storage/crypto.h"
#include "storage/sigv4.h"

using namespace bf;
using namespace bf::sigv4;

namespace {

const Credentials kS3Example{"AKIAIOSFODNN7EXAMPLE", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY", {}};
const Credentials kSuite{"AKIDEXAMPLE", "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", {}};
constexpr const char* kEmptyHash = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

SigningInput S3Input(std::string method, std::string uri) {
    SigningInput in;
    in.method = std::move(method);
    in.canonicalUri = std::move(uri);
    in.amzDate = "20130524T000000Z";
    in.region = "us-east-1";
    in.service = "s3";
    return in;
}

}  // namespace

TEST(SigV4, DeriveSigningKey_IamExample) {  // [IAM]
    const auto key = DeriveSigningKey("wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", "20120215", "us-east-1", "iam");
    EXPECT_EQ(crypto::ToHex(key), "f4780e2d9f65fa895f9c67b32ce1baf0b0d8a43505a000a1a9e090d414db404d");
}

TEST(SigV4, S3_GetObjectWithRange) {  // [S3] GET Object
    auto in = S3Input("GET", "/test.txt");
    in.headers = {{"Host", "examplebucket.s3.amazonaws.com"},
                  {"Range", "bytes=0-9"},
                  {"x-amz-content-sha256", kEmptyHash},
                  {"x-amz-date", "20130524T000000Z"}};
    in.payloadHash = kEmptyHash;
    const auto r = Sign(in, kS3Example);

    EXPECT_EQ(r.canonicalRequest,
              "GET\n/test.txt\n\n"
              "host:examplebucket.s3.amazonaws.com\n"
              "range:bytes=0-9\n"
              "x-amz-content-sha256:e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\n"
              "x-amz-date:20130524T000000Z\n\n"
              "host;range;x-amz-content-sha256;x-amz-date\n"
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(r.stringToSign,
              "AWS4-HMAC-SHA256\n20130524T000000Z\n20130524/us-east-1/s3/aws4_request\n"
              "7344ae5b7ee6c3e7e6b0fe0640412a37625d1fbfff95c48bbb2dc43964946972");
    EXPECT_EQ(r.signature, "f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41");
    EXPECT_EQ(r.authorization,
              "AWS4-HMAC-SHA256 Credential=AKIAIOSFODNN7EXAMPLE/20130524/us-east-1/s3/aws4_request, "
              "SignedHeaders=host;range;x-amz-content-sha256;x-amz-date, "
              "Signature=f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41");
}

TEST(SigV4, S3_PutObject) {  // [S3] PUT Object; also checks '$' -> %24 in the key
    const std::string body = "Welcome to Amazon S3.";
    const std::string bodyHash = crypto::Sha256Hex(body);
    ASSERT_EQ(bodyHash, "44ce7dd67c959e0d3524ffac1771dfbba87d2b6b4b4e99e42034a8b803f8b072");

    auto in = S3Input("PUT", "/test%24file.text");
    in.headers = {{"Host", "examplebucket.s3.amazonaws.com"},
                  {"Date", "Fri, 24 May 2013 00:00:00 GMT"},
                  {"x-amz-date", "20130524T000000Z"},
                  {"x-amz-storage-class", "REDUCED_REDUNDANCY"},
                  {"x-amz-content-sha256", bodyHash}};
    in.payloadHash = bodyHash;
    const auto r = Sign(in, kS3Example);
    EXPECT_EQ(r.signedHeaders, "date;host;x-amz-content-sha256;x-amz-date;x-amz-storage-class");
    EXPECT_EQ(r.signature, "98ad721746da40c64f1a55b78f14c238d841ea1380cd77a1b5971af0ece108bd");
}

TEST(SigV4, S3_GetBucketLifecycle) {  // [S3] query parameter without a value: "lifecycle="
    auto in = S3Input("GET", "/");
    in.query = {{"lifecycle", ""}};
    in.headers = {{"Host", "examplebucket.s3.amazonaws.com"},
                  {"x-amz-date", "20130524T000000Z"},
                  {"x-amz-content-sha256", kEmptyHash}};
    in.payloadHash = kEmptyHash;
    const auto r = Sign(in, kS3Example);
    EXPECT_EQ(CanonicalQueryString(in.query), "lifecycle=");
    EXPECT_EQ(r.signature, "fea454ca298b7da1c68078a5d1bdbfbbe0d65c699e0f91ac7a200a0136783543");
}

TEST(SigV4, S3_ListObjects) {  // [S3] query parameters are sorted: max-keys before prefix
    auto in = S3Input("GET", "/");
    in.query = {{"prefix", "J"}, {"max-keys", "2"}};
    in.headers = {{"Host", "examplebucket.s3.amazonaws.com"},
                  {"x-amz-date", "20130524T000000Z"},
                  {"x-amz-content-sha256", kEmptyHash}};
    in.payloadHash = kEmptyHash;
    const auto r = Sign(in, kS3Example);
    EXPECT_EQ(CanonicalQueryString(in.query), "max-keys=2&prefix=J");
    EXPECT_EQ(r.signature, "34b48302e7b5fa45bde8084f4b7868a86f0a534bc59db6670ed5711ef69dc6f7");
}

TEST(SigV4, Suite_GetVanilla) {  // [Suite] get-vanilla
    SigningInput in;
    in.method = "GET";
    in.canonicalUri = "/";
    in.headers = {{"Host", "example.amazonaws.com"}, {"X-Amz-Date", "20150830T123600Z"}};
    in.payloadHash = kEmptyHash;
    in.amzDate = "20150830T123600Z";
    in.region = "us-east-1";
    in.service = "service";
    const auto r = Sign(in, kSuite);
    EXPECT_EQ(r.stringToSign,
              "AWS4-HMAC-SHA256\n20150830T123600Z\n20150830/us-east-1/service/aws4_request\n"
              "bb579772317eb040ac9ed261061d46c1f17a8133879d6129b6e1c25292927e63");
    EXPECT_EQ(r.signature, "5fa00fa31553b73ebf1942676e86291e8372ff2a2260956d9b8aae1d763fbf31");
}

TEST(SigV4, Suite_GetVanillaQueryOrderKeyCase) {  // [Suite] get-vanilla-query-order-key-case
    SigningInput in;
    in.method = "GET";
    in.canonicalUri = "/";
    in.query = {{"Param2", "value2"}, {"Param1", "value1"}};
    in.headers = {{"Host", "example.amazonaws.com"}, {"X-Amz-Date", "20150830T123600Z"}};
    in.payloadHash = kEmptyHash;
    in.amzDate = "20150830T123600Z";
    in.region = "us-east-1";
    in.service = "service";
    const auto r = Sign(in, kSuite);
    EXPECT_EQ(r.signature, "b97d918cfa904a5beff61c982a1b6f458b799221646efd99d3219ec94cdf2500");
}

TEST(SigV4, HeaderValuesAreTrimmedAndRepeatedNamesJoined) {
    SigningInput in;
    in.method = "GET";
    in.canonicalUri = "/";
    in.headers = {{"Host", "h"}, {"X-Custom", "  a   b  "}, {"x-custom", "c"}};
    in.payloadHash = kEmptyHash;
    in.amzDate = "20150830T123600Z";
    in.region = "us-east-1";
    const auto r = Sign(in, kSuite);
    EXPECT_NE(r.canonicalRequest.find("x-custom:a b,c\n"), std::string::npos) << r.canonicalRequest;
    EXPECT_EQ(r.signedHeaders, "host;x-custom");
}

TEST(SigV4, QueryValuesAreEncoded) {
    EXPECT_EQ(CanonicalQueryString({{"prefix", "photos/2024 summer/"}, {"delimiter", "/"}}),
              "delimiter=%2F&prefix=photos%2F2024%20summer%2F");
}
