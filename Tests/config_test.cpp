#include <windows.h>

#include <gtest/gtest.h>

#include "common/strings.h"
#include "config/config.h"
#include "config/credentials.h"

using namespace bf;
using namespace bf::config;

namespace {

Profile B2() {
    Profile p;
    p.id = "backblaze-photos";
    p.name = "Backblaze Photos";
    p.endpoint = "https://s3.eu-central-003.backblazeb2.com";
    p.region = "eu-central-003";
    p.bucket = "my-photos";
    return p;
}

constexpr wchar_t kTestPrefix[] = L"BucketfoldTest/";

}  // namespace

TEST(Config, RoundTripHasNoSecrets) {
    AppConfig cfg;
    cfg.profiles.push_back(B2());
    Profile r2;
    r2.id = "r2";
    r2.name = "R2 Архів";
    r2.endpoint = "https://abc123.r2.cloudflarestorage.com";
    r2.region = "auto";
    r2.bucket = "archive";
    r2.pathStyle = false;
    r2.trashRetentionDays = 0;
    r2.localPath = "D:\\Cloud\\R2";
    r2.enabled = false;
    cfg.profiles.push_back(r2);

    const std::string json = SerializeConfig(cfg);
    for (const char* forbidden : {"secret", "accessKey", "password"}) {
        EXPECT_EQ(json.find(forbidden), std::string::npos) << forbidden;
    }
    auto back = ParseConfig(json);
    ASSERT_TRUE(back) << back.error().ToString();
    ASSERT_EQ(back->profiles.size(), 2u);
    const Profile& b = back->profiles[1];
    EXPECT_EQ(b.name, "R2 Архів");
    EXPECT_EQ(b.region, "auto");
    EXPECT_FALSE(b.pathStyle);
    EXPECT_EQ(b.trashRetentionDays, 0);
    EXPECT_EQ(b.localPath, "D:\\Cloud\\R2");
    EXPECT_FALSE(b.enabled);
    EXPECT_EQ(back->Find("backblaze photos")->id, "backblaze-photos");  // by name, any case
    EXPECT_EQ(back->Find("r2")->name, "R2 Архів");                    // by id
}

TEST(Config, ParseErrors) {
    EXPECT_FALSE(ParseConfig("{ not json"));
    EXPECT_FALSE(ParseConfig(R"({"version": 99, "profiles": []})"));       // from a newer version
    EXPECT_FALSE(ParseConfig(R"({"profiles": [{"name": "x"}]})"));          // missing id/endpoint
    EXPECT_TRUE(ParseConfig(R"({"profiles": []})"));
}

TEST(Config, SaveIsAtomicAndLoadsBack) {
    wchar_t temp[MAX_PATH];
    const std::wstring dir = std::wstring(temp, GetTempPathW(MAX_PATH, temp)) + L"bucketfold-config-test-" +
                             std::to_wstring(GetCurrentProcessId());
    const std::wstring path = dir + L"\\config.json";
    EXPECT_TRUE(LoadConfig(path)->profiles.empty());  // missing file = empty config
    AppConfig cfg;
    cfg.profiles.push_back(B2());
    ASSERT_TRUE(SaveConfig(path, cfg));
    cfg.profiles[0].bucket = "renamed";
    ASSERT_TRUE(SaveConfig(path, cfg));  // replaces the existing file
    auto loaded = LoadConfig(path);
    ASSERT_TRUE(loaded);
    EXPECT_EQ(loaded->profiles[0].bucket, "renamed");
    EXPECT_EQ(GetFileAttributesW((path + L".tmp").c_str()), INVALID_FILE_ATTRIBUTES);
    DeleteFileW(path.c_str());
    RemoveDirectoryW(dir.c_str());
}

TEST(Config, Validation) {
    EXPECT_TRUE(ValidateProfile(B2()));
    auto bad = [](auto change) {
        Profile p = B2();
        change(p);
        return !ValidateProfile(p).ok();
    };
    EXPECT_TRUE(bad([](Profile& p) { p.name = ""; }));
    EXPECT_TRUE(bad([](Profile& p) { p.name = "a/b"; }));
    EXPECT_TRUE(bad([](Profile& p) { p.name = "trailing."; }));
    EXPECT_TRUE(bad([](Profile& p) { p.id = "Upper"; }));
    EXPECT_TRUE(bad([](Profile& p) { p.endpoint = "ftp://x"; }));
    EXPECT_TRUE(bad([](Profile& p) { p.bucket = ""; }));
    EXPECT_TRUE(bad([](Profile& p) { p.region = ""; }));
    EXPECT_TRUE(bad([](Profile& p) { p.trashRetentionDays = -1; }));
    Profile demo;
    demo.id = "demo";
    demo.name = "Demo";
    demo.endpoint = "demo://";
    EXPECT_TRUE(ValidateProfile(demo));  // no bucket/region needed
}

TEST(Config, NewProfileMustNotCollide) {
    AppConfig cfg;
    cfg.profiles.push_back(B2());
    Profile p = B2();
    p.id = "other";
    EXPECT_FALSE(ValidateNewProfile(cfg, p, L"C:\\x", {}));  // same name (case-insensitive)
    p.name = "Other";
    EXPECT_TRUE(ValidateNewProfile(cfg, p, L"C:\\Users\\u\\Bucketfold - Other", {L"C:\\Users\\u\\Bucketfold - Backblaze Photos"}));
    // Windows does not allow a sync root inside another.
    EXPECT_FALSE(ValidateNewProfile(cfg, p, L"C:\\Users\\u\\Cloud\\Inner", {L"C:\\Users\\u\\Cloud"}));
}

TEST(Config, ProfileIds) {
    EXPECT_EQ(MakeProfileId("Backblaze Photos", {}), "backblaze-photos");
    EXPECT_EQ(MakeProfileId("  R2: archive!! ", {}), "r2-archive");
    EXPECT_EQ(MakeProfileId("Фото", {}), "profile");  // non-ASCII names get a generic id
    EXPECT_EQ(MakeProfileId("Work", {"work", "work-2"}), "work-3");
}

TEST(Config, PathsOverlap) {
    EXPECT_TRUE(PathsOverlap(L"C:\\A", L"c:\\a\\"));
    EXPECT_TRUE(PathsOverlap(L"C:\\A", L"C:\\A\\B"));
    EXPECT_FALSE(PathsOverlap(L"C:\\A", L"C:\\AB"));
}

TEST(Credentials, SaveLoadDeleteInCredentialManager) {
    const std::string id = "unit-test-" + std::to_string(GetCurrentProcessId());
    ASSERT_TRUE(SaveKeys(id, {"AKIATEST", "s3cr3t/with+chars=="}, kTestPrefix));
    auto keys = LoadKeys(id, kTestPrefix);
    ASSERT_TRUE(keys) << keys.error().ToString();
    EXPECT_EQ(keys->accessKeyId, "AKIATEST");
    EXPECT_EQ(keys->secretAccessKey, "s3cr3t/with+chars==");

    ASSERT_TRUE(SaveKeys(id, {"AKIANEW", "new-secret"}, kTestPrefix));  // overwrite
    EXPECT_EQ(LoadKeys(id, kTestPrefix)->accessKeyId, "AKIANEW");

    ASSERT_TRUE(DeleteKeys(id, kTestPrefix));
    auto gone = LoadKeys(id, kTestPrefix);
    ASSERT_FALSE(gone);
    EXPECT_EQ(gone.error().kind, ErrorKind::NotFound);
    EXPECT_TRUE(DeleteKeys(id, kTestPrefix));  // deleting twice is fine
    EXPECT_FALSE(SaveKeys(id, {"", "x"}, kTestPrefix));
}

TEST(Credentials, PipedInputBomIsStripped) {
    EXPECT_EQ(StripUtf8Bom("\xEF\xBB\xBF" "AKIAEXAMPLE"), "AKIAEXAMPLE");
    EXPECT_EQ(StripUtf8Bom("AKIAEXAMPLE"), "AKIAEXAMPLE");
    EXPECT_EQ(StripUtf8Bom(""), "");
}

TEST(Credentials, WipeString) {
    std::string s = "secret";
    WipeString(s);
    EXPECT_TRUE(s.empty());
}
