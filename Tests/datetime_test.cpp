#include <gtest/gtest.h>

#include "common/datetime.h"

using namespace bf;
using namespace std::chrono;

TEST(DateTime, FormatAmzDate) {
    const TimePoint tp = sys_days{2013y / May / 24} + 0h;
    EXPECT_EQ(FormatAmzDate(tp), "20130524T000000Z");
    EXPECT_EQ(FormatDateStamp(tp), "20130524");
    EXPECT_EQ(FormatAmzDate(sys_days{2015y / August / 30} + 12h + 36min + 0s + 999ms), "20150830T123600Z");
}

TEST(DateTime, ParseIso8601) {
    const auto tp = ParseIso8601("2009-10-12T17:50:30.000Z");
    ASSERT_TRUE(tp);
    EXPECT_EQ(*tp, sys_days{2009y / October / 12} + 17h + 50min + 30s);
    EXPECT_EQ(*ParseIso8601("2009-10-12T17:50:30.250Z"), sys_days{2009y / October / 12} + 17h + 50min + 30s + 250ms);
    EXPECT_TRUE(ParseIso8601("2009-10-12T17:50:30Z"));
    EXPECT_FALSE(ParseIso8601("2009-13-12T17:50:30Z"));
    EXPECT_FALSE(ParseIso8601("2009-10-12 17:50:30"));
    EXPECT_FALSE(ParseIso8601("garbage"));
}

TEST(DateTime, ParseHttpDate) {
    const auto tp = ParseHttpDate("Wed, 12 Oct 2009 17:50:00 GMT");
    ASSERT_TRUE(tp);
    EXPECT_EQ(*tp, sys_days{2009y / October / 12} + 17h + 50min);
    EXPECT_FALSE(ParseHttpDate("Wed, 12 Foo 2009 17:50:00 GMT"));
    EXPECT_FALSE(ParseHttpDate("12 Oct 2009"));
}
