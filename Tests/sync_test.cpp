// State database, operation queue, backoff and conflict rules.

#include <windows.h>

#include <gtest/gtest.h>

#include <atomic>
#include <thread>

#include "sync/conflict.h"
#include "sync/op_queue.h"
#include "sync/state_db.h"

using namespace bf;
using namespace bf::sync;
using namespace std::chrono;

namespace {

std::unique_ptr<StateDb> Db() {
    auto db = StateDb::Open(L":memory:");
    EXPECT_TRUE(db) << db.error().ToString();
    return std::move(*db);
}

Op MakeOp(OpType type, std::string key, std::string key2 = {}) {
    Op op;
    op.type = type;
    op.key = std::move(key);
    op.key2 = std::move(key2);
    return op;
}

}  // namespace

TEST(StateDb, QueueIsFifoAndSurvivesReschedule) {
    auto db = Db();
    ASSERT_TRUE(db->Enqueue(MakeOp(OpType::Upload, "a.txt")));
    ASSERT_TRUE(db->Enqueue(MakeOp(OpType::Move, "a.txt", "b.txt")));
    ASSERT_TRUE(db->Enqueue(MakeOp(OpType::Delete, "c.txt")));
    EXPECT_EQ(db->PendingCount(), 3u);

    auto head = db->Head();
    ASSERT_TRUE(head);
    EXPECT_EQ(head->type, OpType::Upload);
    // A failing head stays the head (later operations must not overtake it).
    ASSERT_TRUE(db->Reschedule(head->id, 1, NowMs() + 60'000, "network down"));
    auto again = db->Head();
    EXPECT_EQ(again->id, head->id);
    EXPECT_EQ(again->attempts, 1);
    EXPECT_EQ(again->lastError, "network down");

    ASSERT_TRUE(db->ResetBackoff());
    EXPECT_EQ(db->Head()->notBeforeMs, 0);

    ASSERT_TRUE(db->Complete(head->id));
    EXPECT_EQ(db->Head()->type, OpType::Move);
    EXPECT_EQ(db->Head()->key2, "b.txt");
}

TEST(StateDb, QueueSurvivesRestart) {
    wchar_t temp[MAX_PATH];
    const std::wstring path = std::wstring(temp, GetTempPathW(MAX_PATH, temp)) + L"bucketfold-test-" +
                              std::to_wstring(GetCurrentProcessId()) + L".db";
    {
        auto db = StateDb::Open(path);
        ASSERT_TRUE(db) << db.error().ToString();
        ASSERT_TRUE((*db)->Enqueue(MakeOp(OpType::Delete, "offline-delete.txt")));
        ASSERT_TRUE((*db)->Enqueue(MakeOp(OpType::Upload, "offline-new.txt")));
    }  // "the app is closed while offline"
    {
        auto db = StateDb::Open(path);
        ASSERT_TRUE(db) << db.error().ToString();
        EXPECT_EQ((*db)->PendingCount(), 2u);
        EXPECT_EQ((*db)->Head()->key, "offline-delete.txt");
    }
    for (const wchar_t* suffix : {L"", L"-wal", L"-shm"}) DeleteFileW((path + suffix).c_str());
}

TEST(StateDb, DuplicateUploadsCollapseButNotAcrossOtherOps) {
    auto db = Db();
    EXPECT_GT(*db->Enqueue(MakeOp(OpType::Upload, "a.txt")), 0);
    EXPECT_EQ(*db->Enqueue(MakeOp(OpType::Upload, "a.txt")), 0);  // nothing new would happen
    ASSERT_TRUE(db->Enqueue(MakeOp(OpType::Move, "a.txt", "b.txt")));
    // After a move of a.txt, a new a.txt upload is a different operation and must be kept.
    EXPECT_GT(*db->Enqueue(MakeOp(OpType::Upload, "a.txt")), 0);
    EXPECT_EQ(db->PendingCount(), 3u);
}

TEST(StateDb, FailedOpsAreSetAside) {
    auto db = Db();
    auto id = *db->Enqueue(MakeOp(OpType::Delete, "x"));
    ASSERT_TRUE(db->Enqueue(MakeOp(OpType::Delete, "y")));
    ASSERT_TRUE(db->MarkFailed(id, "403"));
    EXPECT_EQ(db->Head()->key, "y");
    ASSERT_EQ(db->Failed().size(), 1u);
    EXPECT_EQ(db->Failed()[0].lastError, "403");
}

TEST(StateDb, ItemsAndPrefixOperations) {
    auto db = Db();
    const TimePoint t = sys_days{2026y / December / 1} + 10h;
    ASSERT_TRUE(db->UpsertItems({{"docs/a.txt", "e1", 1, t, ItemStatus::InSync},
                                 {"docs/sub/b.txt", "e2", 2, t, ItemStatus::InSync},
                                 {"docs2/c.txt", "e3", 3, t, ItemStatus::InSync},
                                 {"100%_x", "e4", 4, t, ItemStatus::InSync}}));
    auto a = db->GetItem("docs/a.txt");
    ASSERT_TRUE(a);
    EXPECT_EQ(a->etag, "e1");
    EXPECT_EQ(a->lastModified, t);

    ASSERT_TRUE(db->MovePrefix("docs/", "papers/"));
    EXPECT_FALSE(db->GetItem("docs/a.txt"));
    EXPECT_TRUE(db->GetItem("papers/sub/b.txt"));
    EXPECT_TRUE(db->GetItem("docs2/c.txt"));  // shares the letters, not the folder

    ASSERT_TRUE(db->RemovePrefix("papers/"));
    EXPECT_FALSE(db->GetItem("papers/a.txt"));
    ASSERT_TRUE(db->RemovePrefix("100%"));  // % is literal, not a wildcard
    EXPECT_FALSE(db->GetItem("100%_x"));
    EXPECT_TRUE(db->GetItem("docs2/c.txt"));
}

TEST(Backoff, DoublesUpToTheCapWithJitter) {
    BackoffPolicy p;  // 1 s, cap 5 min, +-20 %
    EXPECT_EQ(BackoffDelay(p, 1, 0.5), 1000ms);
    EXPECT_EQ(BackoffDelay(p, 2, 0.5), 2000ms);
    EXPECT_EQ(BackoffDelay(p, 4, 0.5), 8000ms);
    EXPECT_EQ(BackoffDelay(p, 30, 0.5), 300'000ms);
    EXPECT_EQ(BackoffDelay(p, 1, 0.0), 800ms);
    EXPECT_LT(BackoffDelay(p, 1, 0.999), 1201ms);
}

TEST(OperationQueue, RetriesTransientFailuresInOrder) {
    auto db = Db();
    std::vector<std::string> ran;
    std::atomic<int> failuresLeft{2};
    BackoffPolicy fast{1ms, 5ms, 0.0};
    OperationQueue queue(*db, [&](const Op& op) -> Status {
        if (op.key == "first" && failuresLeft-- > 0) return Error{ErrorKind::Network, "offline"};
        if (op.key == "forbidden") return Error{ErrorKind::Auth, "403"};
        ran.push_back(op.key);
        return {};
    }, fast);
    queue.Enqueue(MakeOp(OpType::Upload, "first"));
    queue.Enqueue(MakeOp(OpType::Delete, "forbidden"));
    queue.Enqueue(MakeOp(OpType::Upload, "second"));
    queue.Start();
    for (int i = 0; i < 200 && !queue.IsIdle(); ++i) std::this_thread::sleep_for(10ms);
    queue.Stop();
    EXPECT_EQ(ran, (std::vector<std::string>{"first", "second"}));  // order kept, 403 set aside
    EXPECT_EQ(db->Failed().size(), 1u);
}

TEST(Conflict, RemoteChangedSince) {
    const TimePoint t = sys_days{2026y / December / 1} + 10h;
    storage::ObjectInfo remote{"k", 1, "etag-2", t, {}};
    EXPECT_TRUE(RemoteChangedSince({"etag-1", std::nullopt}, remote));
    EXPECT_FALSE(RemoteChangedSince({"etag-2", std::nullopt}, remote));
    // No ETag on one side: fall back to LastModified.
    storage::ObjectInfo noEtag{"k", 1, "", t, {}};
    EXPECT_FALSE(RemoteChangedSince({"", t}, noEtag));
    EXPECT_TRUE(RemoteChangedSince({"", t - 1s}, noEtag));
    // No base at all (new local file meets an existing object): treat as changed.
    EXPECT_TRUE(RemoteChangedSince({}, remote));
}

TEST(Conflict, Md5EtagDetection) {
    EXPECT_TRUE(IsMd5Etag("d41d8cd98f00b204e9800998ecf8427e"));
    EXPECT_FALSE(IsMd5Etag("d41d8cd98f00b204e9800998ecf8427e-3"));  // multipart
    EXPECT_FALSE(IsMd5Etag("not-an-md5"));
}

TEST(Conflict, ConflictNames) {
    const Date d{2026, 12, 1};
    auto none = [](const std::wstring&) { return false; };
    EXPECT_EQ(MakeConflictName(L"report.docx", d, none), L"report (conflict 2026-12-01).docx");
    EXPECT_EQ(MakeConflictName(L"archive.tar.gz", d, none), L"archive.tar (conflict 2026-12-01).gz");
    EXPECT_EQ(MakeConflictName(L"README", d, none), L"README (conflict 2026-12-01)");
    EXPECT_EQ(MakeConflictName(L".env", d, none), L".env (conflict 2026-12-01)");
    auto firstTaken = [](const std::wstring& n) { return n == L"a (conflict 2026-12-01).txt"; };
    EXPECT_EQ(MakeConflictName(L"a.txt", d, firstTaken), L"a (conflict 2026-12-01 2).txt");
}
