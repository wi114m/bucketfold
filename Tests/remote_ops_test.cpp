#include <gtest/gtest.h>

#include "core/cfapi/names.h"
#include "storage/memory_provider.h"
#include "storage/upload_source.h"
#include "sync/remote_ops.h"

using namespace bf;
using namespace bf::storage;
using namespace bf::sync;

namespace {

std::shared_ptr<MemoryStorageProvider> Tree() {
    auto s = std::make_shared<MemoryStorageProvider>();
    for (const char* k : {"docs/", "docs/a.txt", "docs/sub/b.txt", "docs2/c.txt", "top.txt"}) s->Add(k, k);
    return s;
}

std::vector<std::string> Keys(MemoryStorageProvider& s) {
    return *ListAllKeys(s, "");
}

}  // namespace

TEST(RemoteOps, ListAllKeysIsRecursive) {
    auto s = Tree();
    EXPECT_EQ(*ListAllKeys(*s, "docs/"), (std::vector<std::string>{"docs/", "docs/a.txt", "docs/sub/b.txt"}));
}

TEST(RemoteOps, MoveFolderIsCopyThenDelete) {
    auto s = Tree();
    auto copied = CopyPrefix(*s, "docs/", "papers/");
    ASSERT_TRUE(copied) << copied.error().ToString();
    EXPECT_EQ(copied->sourceKeys.size(), 3u);
    EXPECT_EQ(copied->newEtags.count("papers/sub/b.txt"), 1u);
    // Nothing is deleted until the caller commits the move.
    EXPECT_EQ(Keys(*s).size(), 8u);
    ASSERT_TRUE(DeleteKeys(*s, copied->sourceKeys));
    EXPECT_EQ(Keys(*s), (std::vector<std::string>{"docs2/c.txt", "papers/", "papers/a.txt", "papers/sub/b.txt", "top.txt"}));
}

TEST(RemoteOps, DeletePrefixKeepsSiblingsWithSharedNameStart) {
    auto s = Tree();
    ASSERT_TRUE(DeletePrefix(*s, "docs/"));
    EXPECT_EQ(Keys(*s), (std::vector<std::string>{"docs2/c.txt", "top.txt"}));  // "docs2/" survives
}

TEST(RemoteOps, CopyPrefixRejectsBadInput) {
    auto s = Tree();
    EXPECT_FALSE(CopyPrefix(*s, "docs", "x/"));
    EXPECT_FALSE(CopyPrefix(*s, "docs/", "docs/inner/"));  // into itself
}

TEST(Paths, RelativePathToKey) {
    EXPECT_EQ(cfapi::RelativePathToKey(L"a.txt"), "a.txt");
    EXPECT_EQ(cfapi::RelativePathToKey(L"Docs\\2024\\Звіт.pdf"), "Docs/2024/\xD0\x97\xD0\xB2\xD1\x96\xD1\x82.pdf");
}

TEST(Paths, IgnoredNames) {
    for (const wchar_t* n : {L"~$report.docx", L".~lock.sheet.ods#", L"download.crdownload", L"x.TMP", L"desktop.ini",
                             L"Thumbs.db"}) {
        EXPECT_TRUE(cfapi::IsIgnoredName(n)) << n;
    }
    for (const wchar_t* n : {L"report.docx", L"tmp.txt", L"my~file.txt", L"template.dotx"}) {
        EXPECT_FALSE(cfapi::IsIgnoredName(n)) << n;
    }
}
