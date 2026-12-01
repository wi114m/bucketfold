#include <gtest/gtest.h>

#include "storage/s3_xml.h"

using namespace bf;
using namespace bf::storage;
using namespace std::chrono;

TEST(S3Xml, ListObjectsV2WithPrefixesAndContinuation) {
    const char* xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<ListBucketResult xmlns="http://s3.amazonaws.com/doc/2006-03-01/">
  <Name>bucket</Name>
  <Prefix>photos/</Prefix>
  <KeyCount>3</KeyCount>
  <MaxKeys>3</MaxKeys>
  <Delimiter>/</Delimiter>
  <IsTruncated>true</IsTruncated>
  <Contents>
    <Key>photos/a.jpg</Key>
    <LastModified>2009-10-12T17:50:30.000Z</LastModified>
    <ETag>&quot;fba9dede5f27731c9771645a39863328&quot;</ETag>
    <Size>434234</Size>
    <StorageClass>STANDARD</StorageClass>
  </Contents>
  <Contents>
    <Key>photos/&#1092;&#1086;&#1090;&#1086; &amp; co.png</Key>
    <LastModified>2024-01-02T03:04:05Z</LastModified>
    <ETag>"abc-2"</ETag>
    <Size>0</Size>
  </Contents>
  <CommonPrefixes><Prefix>photos/2023/</Prefix></CommonPrefixes>
  <CommonPrefixes><Prefix>photos/2024/</Prefix></CommonPrefixes>
  <NextContinuationToken>1ueGcxLPRx1Tr/XYExHnhbYLgveDs2J/wm36Hy4vbOwM=</NextContinuationToken>
</ListBucketResult>)";

    auto page = ParseListObjectsV2(xml);
    ASSERT_TRUE(page) << page.error().ToString();
    ASSERT_EQ(page->objects.size(), 2u);
    EXPECT_EQ(page->objects[0].key, "photos/a.jpg");
    EXPECT_EQ(page->objects[0].size, 434234u);
    EXPECT_EQ(page->objects[0].etag, "fba9dede5f27731c9771645a39863328");
    EXPECT_EQ(page->objects[0].storageClass, "STANDARD");
    EXPECT_EQ(page->objects[0].lastModified, sys_days{2009y / October / 12} + 17h + 50min + 30s);
    EXPECT_EQ(page->objects[1].key, "photos/\xD1\x84\xD0\xBE\xD1\x82\xD0\xBE & co.png");  // "фото & co.png"
    EXPECT_EQ(page->objects[1].etag, "abc-2");
    EXPECT_EQ(page->objects[1].size, 0u);
    ASSERT_EQ(page->commonPrefixes.size(), 2u);
    EXPECT_EQ(page->commonPrefixes[1], "photos/2024/");
    EXPECT_TRUE(page->isTruncated);
    EXPECT_EQ(page->nextContinuationToken, "1ueGcxLPRx1Tr/XYExHnhbYLgveDs2J/wm36Hy4vbOwM=");
}

TEST(S3Xml, EmptyBucket) {
    auto page = ParseListObjectsV2(
        R"(<ListBucketResult><Name>b</Name><Prefix/><KeyCount>0</KeyCount><IsTruncated>false</IsTruncated></ListBucketResult>)");
    ASSERT_TRUE(page);
    EXPECT_TRUE(page->objects.empty());
    EXPECT_FALSE(page->isTruncated);
}

TEST(S3Xml, UrlEncodedKeysAreDecoded) {
    auto page = ParseListObjectsV2(R"(<ListBucketResult>
  <Contents><Key>a%20b+c.txt</Key><Size>1</Size><LastModified>2024-01-02T03:04:05Z</LastModified></Contents>
  <CommonPrefixes><Prefix>dir%2Fsub/</Prefix></CommonPrefixes>
  <EncodingType>url</EncodingType>
</ListBucketResult>)");
    ASSERT_TRUE(page);
    EXPECT_EQ(page->objects[0].key, "a b c.txt");
    EXPECT_EQ(page->commonPrefixes[0], "dir/sub/");
}

TEST(S3Xml, RejectsWrongRootAndMalformed) {
    EXPECT_FALSE(ParseListObjectsV2("<Error><Code>AccessDenied</Code></Error>"));
    EXPECT_EQ(ParseListObjectsV2("<ListBucketResult><Contents>").error().kind, ErrorKind::Parse);
    EXPECT_FALSE(ParseListObjectsV2(""));
    EXPECT_FALSE(ParseListObjectsV2(
        "<ListBucketResult><Contents><Key>k</Key><Size>x</Size></Contents></ListBucketResult>"));
}

TEST(S3Xml, ParseError) {
    auto e = ParseS3Error(R"(<?xml version="1.0" encoding="UTF-8"?>
<Error><Code>NoSuchKey</Code><Message>The resource you requested does not exist</Message>
<Resource>/mybucket/myfoto.jpg</Resource><RequestId>4442587FB7D0A2F9</RequestId></Error>)");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->code, "NoSuchKey");
    EXPECT_EQ(e->message, "The resource you requested does not exist");
    EXPECT_EQ(e->requestId, "4442587FB7D0A2F9");

    EXPECT_FALSE(ParseS3Error(""));
    EXPECT_FALSE(ParseS3Error("<html>Bad gateway</html>"));
    EXPECT_FALSE(ParseS3Error("not xml at all"));
}
