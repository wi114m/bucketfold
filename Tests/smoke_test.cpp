// Stage 0 smoke tests: prove the toolchain and every vcpkg dependency link.
// main() comes from gtest_main (linked explicitly in BucketfoldTests.vcxproj).

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "common/version.h"

TEST(Smoke, VersionIsSet) {
    EXPECT_FALSE(bf::kVersion.empty());
    EXPECT_EQ(bf::kProductName, L"Bucketfold");
}

TEST(Smoke, JsonRoundTrip) {
    const auto j = nlohmann::json::parse(R"({"bucket":"demo","pathStyle":true})");
    EXPECT_EQ(j.at("bucket").get<std::string>(), "demo");
    EXPECT_TRUE(j.at("pathStyle").get<bool>());
}

TEST(Smoke, SqliteInMemory) {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    EXPECT_EQ(sqlite3_exec(db, "CREATE TABLE t(x INTEGER); INSERT INTO t VALUES (1);", nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(db);
}
