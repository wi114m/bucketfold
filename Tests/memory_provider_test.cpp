#include <gtest/gtest.h>

#include <set>

#include "storage/memory_provider.h"

using namespace bf;
using namespace bf::storage;

namespace {

std::shared_ptr<MemoryStorageProvider> Sample() {
    auto s = std::make_shared<MemoryStorageProvider>();
    for (const char* k : {"a.txt", "b.txt", "dir/x.txt", "dir/y.txt", "dir/sub/z.txt", "dir2/q.txt", "e.txt"}) {
        s->Add(k, std::string("data:") + k);
    }
    return s;
}

}  // namespace

TEST(MemoryProvider, DelimiterListing) {
    auto s = Sample();
    auto root = s->List({"", "/", {}, 1000});
    ASSERT_TRUE(root);
    EXPECT_EQ(root->commonPrefixes, (std::vector<std::string>{"dir/", "dir2/"}));
    ASSERT_EQ(root->objects.size(), 3u);
    EXPECT_EQ(root->objects[0].key, "a.txt");
    EXPECT_FALSE(root->isTruncated);

    auto dir = s->List({"dir/", "/", {}, 1000});
    ASSERT_TRUE(dir);
    EXPECT_EQ(dir->commonPrefixes, std::vector<std::string>{"dir/sub/"});
    ASSERT_EQ(dir->objects.size(), 2u);
}

TEST(MemoryProvider, PaginationVisitsEveryEntryOnce) {
    auto s = Sample();
    std::multiset<std::string> seen;
    ListRequest req{"", "/", {}, 2};
    int pages = 0;
    do {
        auto page = s->List(req);
        ASSERT_TRUE(page);
        ++pages;
        EXPECT_LE(page->objects.size() + page->commonPrefixes.size(), 2u);
        for (auto& o : page->objects) seen.insert(o.key);
        for (auto& p : page->commonPrefixes) seen.insert(p);
        req.continuationToken = page->isTruncated ? page->nextContinuationToken : std::string{};
    } while (!req.continuationToken.empty());
    EXPECT_EQ(seen, (std::multiset<std::string>{"a.txt", "b.txt", "dir/", "dir2/", "e.txt"}));
    EXPECT_EQ(pages, 3);
}

TEST(MemoryProvider, RecursiveListing) {
    auto s = Sample();
    auto all = s->List({"dir/", "", {}, 1000});
    ASSERT_TRUE(all);
    EXPECT_TRUE(all->commonPrefixes.empty());
    EXPECT_EQ(all->objects.size(), 3u);
}

TEST(MemoryProvider, RangeAndIfMatch) {
    auto s = std::make_shared<MemoryStorageProvider>();
    s->Add("f", "0123456789");
    const auto etag = s->Head("f")->etag;

    std::string got;
    auto r = s->GetRange({"f", 2, 5, etag}, [&](std::string_view c) {
        got += c;
        return true;
    });
    ASSERT_TRUE(r);
    EXPECT_EQ(got, "23456");
    EXPECT_EQ(r->objectSize, 10u);

    s->Add("f", "changed");
    auto stale = s->GetRange({"f", 0, 4, etag}, [](std::string_view) { return true; });
    ASSERT_FALSE(stale);
    EXPECT_EQ(stale.error().kind, ErrorKind::PreconditionFailed);

    EXPECT_EQ(s->Head("missing").error().kind, ErrorKind::NotFound);
}
