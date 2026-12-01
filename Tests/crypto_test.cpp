// SHA-256: FIPS 180-2 examples. HMAC-SHA256: RFC 4231 test cases 1 and 2.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "storage/crypto.h"

using namespace bf::crypto;

TEST(Crypto, Sha256KnownValues) {
    EXPECT_EQ(Sha256Hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(Sha256Hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(Sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

TEST(Crypto, Sha256IncrementalMatchesOneShot) {
    const std::string data(100'000, 'x');
    Sha256 h;
    for (size_t i = 0; i < data.size(); i += 777) h.Update(std::string_view(data).substr(i, 777));
    EXPECT_EQ(ToHex(h.Finish()), Sha256Hex(data));
}

TEST(Crypto, Md5_Rfc1321) {
    auto md5 = [](std::string_view s) {
        Md5 h;
        h.Update(s.data(), s.size());
        return h.FinishHex();
    };
    EXPECT_EQ(md5(""), "d41d8cd98f00b204e9800998ecf8427e");
    EXPECT_EQ(md5("abc"), "900150983cd24fb0d6963f7d28e17f72");
    EXPECT_EQ(md5("message digest"), "f96b697d7cb7938d525a2f31aaf161d0");
}

TEST(Crypto, HmacSha256_Rfc4231) {
    const std::vector<uint8_t> key1(20, 0x0b);
    EXPECT_EQ(ToHex(HmacSha256(key1, "Hi There")),
              "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    EXPECT_EQ(ToHex(HmacSha256(std::string_view("Jefe"), "what do ya want for nothing?")),
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
}
