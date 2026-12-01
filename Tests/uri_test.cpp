#include <gtest/gtest.h>

#include "storage/uri.h"

using namespace bf;

TEST(Uri, EncodeKeepsUnreservedOnly) {
    EXPECT_EQ(UriEncode("AZaz09-_.~", true), "AZaz09-_.~");
    EXPECT_EQ(UriEncode("a b+c=d&e", true), "a%20b%2Bc%3Dd%26e");
    EXPECT_EQ(UriEncode("dir/sub/file.txt", false), "dir/sub/file.txt");
    EXPECT_EQ(UriEncode("dir/sub", true), "dir%2Fsub");
    EXPECT_EQ(UriEncode("\xC3\xBC", true), "%C3%BC");  // "ü" in UTF-8, uppercase hex
    EXPECT_EQ(UriEncode("a//./b", false), "a//./b");   // S3 keys are not normalized
}

TEST(Uri, Decode) {
    EXPECT_EQ(UriDecode("a%20b%2Fc", false), "a b/c");
    EXPECT_EQ(UriDecode("a+b", true), "a b");
    EXPECT_EQ(UriDecode("a+b", false), "a+b");
    EXPECT_EQ(UriDecode("100%", false), "100%");  // malformed escape left as is
}

TEST(Uri, ParseEndpoint) {
    auto ep = ParseEndpoint("https://s3.eu-central-003.backblazeb2.com");
    ASSERT_TRUE(ep);
    EXPECT_TRUE(ep->secure);
    EXPECT_EQ(ep->host, "s3.eu-central-003.backblazeb2.com");
    EXPECT_EQ(ep->port, 443);
    EXPECT_EQ(ep->HostHeader(), "s3.eu-central-003.backblazeb2.com");

    ep = ParseEndpoint("http://LocalHost:9000/");
    ASSERT_TRUE(ep);
    EXPECT_FALSE(ep->secure);
    EXPECT_EQ(ep->host, "localhost");
    EXPECT_EQ(ep->port, 9000);
    EXPECT_EQ(ep->HostHeader(), "localhost:9000");

    ep = ParseEndpoint("minio.lan");  // no scheme = https
    ASSERT_TRUE(ep);
    EXPECT_TRUE(ep->secure);

    ep = ParseEndpoint("http://[::1]:9000");
    ASSERT_TRUE(ep);
    EXPECT_EQ(ep->host, "[::1]");
    EXPECT_EQ(ep->HostHeader(), "[::1]:9000");
}

TEST(Uri, ParseEndpointRejectsBadInput) {
    EXPECT_FALSE(ParseEndpoint(""));
    EXPECT_FALSE(ParseEndpoint("ftp://host"));
    EXPECT_FALSE(ParseEndpoint("https://host/bucket"));
    EXPECT_FALSE(ParseEndpoint("https://host:0"));
    EXPECT_FALSE(ParseEndpoint("https://host:99999"));
    EXPECT_FALSE(ParseEndpoint("https://host:abc"));
}
