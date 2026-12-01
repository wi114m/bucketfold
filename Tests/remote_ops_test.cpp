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

namespace {
using namespace std::chrono;
const TimePoint kDec1 = sys_days{2026y / December / 1} + 11h + 49min + 33s;
}  // namespace

TEST(Trash, BatchFolderName) {
    EXPECT_EQ(TrashBatchFolder(kDec1), "2026-12-01T114933Z/");
}

TEST(Trash, FileIsMovedNotDestroyed) {
    auto s = Tree();
    auto where = MoveToTrash(*s, "top.txt", false, kDec1);
    ASSERT_TRUE(where) << where.error().ToString();
    EXPECT_EQ(*where, ".bucketfold-trash/2026-12-01T114933Z/top.txt");
    EXPECT_EQ(s->Head("top.txt").error().kind, ErrorKind::NotFound);
    std::string content;
    ASSERT_TRUE(s->GetRange({*where}, [&](std::string_view c) {
        content += c;
        return true;
    }));
    EXPECT_EQ(content, "top.txt");  // Tree() stores each key as its own content
}

TEST(Trash, FolderMovesEverythingUnderIt) {
    auto s = Tree();
    ASSERT_TRUE(MoveToTrash(*s, "docs/", true, kDec1));
    EXPECT_EQ(*ListAllKeys(*s, ".bucketfold-trash/"),
              (std::vector<std::string>{".bucketfold-trash/2026-12-01T114933Z/docs/",
                                        ".bucketfold-trash/2026-12-01T114933Z/docs/a.txt",
                                        ".bucketfold-trash/2026-12-01T114933Z/docs/sub/b.txt"}));
    EXPECT_TRUE(ListAllKeys(*s, "docs/")->empty());
    EXPECT_EQ(ListAllKeys(*s, "docs2/")->size(), 1u);
}

TEST(Trash, DeletingTheSameNameTwiceKeepsBoth) {
    auto s = Tree();
    ASSERT_TRUE(MoveToTrash(*s, "top.txt", false, kDec1));
    s->Add("top.txt", "second version");
    ASSERT_TRUE(MoveToTrash(*s, "top.txt", false, kDec1 + 5s));
    EXPECT_EQ(ListAllKeys(*s, ".bucketfold-trash/")->size(), 2u);
}

TEST(Trash, MissingObjectIsNotAnError) {
    auto s = Tree();
    EXPECT_TRUE(MoveToTrash(*s, "never-existed.txt", false, kDec1));
    EXPECT_FALSE(MoveToTrash(*s, ".bucketfold-trash/x", false, kDec1));  // never trash the trash
}

TEST(Trash, PurgeRemovesOnlyExpiredBatches) {
    auto s = std::make_shared<MemoryStorageProvider>();
    s->Add(".bucketfold-trash/2026-10-01T080000Z/old.txt", "old");
    s->Add(".bucketfold-trash/2026-11-20T080000Z/recent.txt", "recent");
    s->Add(".bucketfold-trash/not-a-date/odd.txt", "odd");
    s->Add("live.txt", "live");
    auto purged = PurgeTrash(*s, kDec1, 30);
    ASSERT_TRUE(purged) << purged.error().ToString();
    EXPECT_EQ(purged->deleted, 1u);
    EXPECT_EQ(purged->kept, 2u);
    EXPECT_EQ(Keys(*s), (std::vector<std::string>{".bucketfold-trash/2026-11-20T080000Z/recent.txt",
                                                  ".bucketfold-trash/not-a-date/odd.txt", "live.txt"}));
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
