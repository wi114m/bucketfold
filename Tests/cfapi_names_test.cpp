#include <gtest/gtest.h>

#include "core/cfapi/names.h"
#include "core/cfapi/placeholder_identity.h"

using namespace bf::cfapi;

TEST(Names, ValidNamesPassThrough) {
    EXPECT_EQ(KeySegmentToFileName("report.pdf"), L"report.pdf");
    EXPECT_EQ(KeySegmentToFileName("my file (1).txt"), L"my file (1).txt");
    EXPECT_EQ(KeySegmentToFileName("\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD1\x96\xD1\x82"), L"привіт");
    EXPECT_EQ(KeySegmentToFileName(".gitignore"), L".gitignore");
    EXPECT_EQ(KeySegmentToFileName("CONSOLE.txt"), L"CONSOLE.txt");  // only exact device names are reserved
    EXPECT_EQ(KeySegmentToFileName("COM0"), L"COM0");
}

TEST(Names, InvalidNamesAreRejected) {
    for (const char* bad : {"", ".", "..", "a:b", "a<b", "a>b", "a\"b", "a\\b", "a|b", "a?b", "a*b", "tab\there",
                            "trailing.", "trailing ", "CON", "con", "nul.txt", "Aux.tar.gz", "COM1", "lpt9.log",
                            "PRN "}) {
        EXPECT_FALSE(KeySegmentToFileName(bad)) << "'" << bad << "'";
    }
    EXPECT_FALSE(KeySegmentToFileName("\xFF\xFE"));          // invalid UTF-8
    EXPECT_FALSE(KeySegmentToFileName(std::string(256, 'a')));  // > 255 chars
    EXPECT_TRUE(KeySegmentToFileName(std::string(255, 'a')));
}

TEST(Names, ChildKey) {
    EXPECT_EQ(ChildKey("photos/2024/", L"a.jpg"), "photos/2024/a.jpg");
    EXPECT_EQ(ChildKey("", L"привіт.txt"), "\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD1\x96\xD1\x82.txt");
}

TEST(Identity, RoundTrip) {
    const PlaceholderIdentity file{false, "dir/file name.txt", "d41d8cd98f00b204e9800998ecf8427e-2"};
    const auto blob = EncodeIdentity(file);
    ASSERT_FALSE(blob.empty());  // an empty identity makes CfCreatePlaceholders fail (0x8007017C)
    const auto back = DecodeIdentity(blob.data(), blob.size());
    ASSERT_TRUE(back);
    EXPECT_FALSE(back->isDirectory);
    EXPECT_EQ(back->key, file.key);
    EXPECT_EQ(back->etag, file.etag);

    const auto dirBlob = EncodeIdentity({true, "photos/", {}});
    const auto dir = DecodeIdentity(dirBlob.data(), dirBlob.size());
    ASSERT_TRUE(dir);
    EXPECT_TRUE(dir->isDirectory);
    EXPECT_EQ(dir->key, "photos/");
    EXPECT_TRUE(dir->etag.empty());
}

TEST(Identity, RejectsGarbageAndOversize) {
    const uint8_t junk[] = {9, 'F', 0, 0};
    EXPECT_FALSE(DecodeIdentity(junk, sizeof junk));
    const uint8_t truncated[] = {1, 'F', 10, 0, 'a'};
    EXPECT_FALSE(DecodeIdentity(truncated, sizeof truncated));
    EXPECT_FALSE(DecodeIdentity(nullptr, 0));
    EXPECT_TRUE(EncodeIdentity({false, std::string(kMaxIdentitySize, 'k'), "e"}).empty());
}
