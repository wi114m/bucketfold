#include "common/datetime.h"

#include <array>
#include <cstdio>

namespace bf {
namespace {

using namespace std::chrono;

struct Civil {
    int year;
    unsigned month, day;
    int hour, minute, second;
};

Civil ToCivil(TimePoint tp) {
    const auto secs = floor<seconds>(tp);
    const auto dp = floor<days>(secs);
    const year_month_day ymd{dp};
    const hh_mm_ss hms{secs - dp};
    return {static_cast<int>(ymd.year()), static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day()),
            static_cast<int>(hms.hours().count()), static_cast<int>(hms.minutes().count()),
            static_cast<int>(hms.seconds().count())};
}

bool ReadDigits(std::string_view s, size_t pos, size_t count, int& out) {
    if (pos + count > s.size()) return false;
    int v = 0;
    for (size_t i = pos; i < pos + count; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    out = v;
    return true;
}

std::optional<TimePoint> Make(int y, int mo, int d, int h, int mi, int s, int ms) {
    const year_month_day ymd{year{y}, month{static_cast<unsigned>(mo)}, day{static_cast<unsigned>(d)}};
    if (!ymd.ok() || h > 23 || mi > 59 || s > 60) return std::nullopt;
    return sys_days{ymd} + hours{h} + minutes{mi} + seconds{s} + milliseconds{ms};
}

constexpr std::array<std::string_view, 12> kMonths = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

}  // namespace

std::string FormatAmzDate(TimePoint tp) {
    const Civil c = ToCivil(tp);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04d%02u%02uT%02d%02d%02dZ", c.year, c.month, c.day, c.hour, c.minute,
                  c.second);
    return buf;
}

std::string FormatDateStamp(TimePoint tp) {
    return FormatAmzDate(tp).substr(0, 8);
}

std::string FormatIso8601(TimePoint tp) {
    const Civil c = ToCivil(tp);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04d-%02u-%02uT%02d:%02d:%02dZ", c.year, c.month, c.day, c.hour, c.minute,
                  c.second);
    return buf;
}

std::optional<TimePoint> ParseIso8601(std::string_view s) {
    // YYYY-MM-DDTHH:MM:SS[.fff]Z
    int y, mo, d, h, mi, sec;
    if (!ReadDigits(s, 0, 4, y) || s.size() < 19 || s[4] != '-' || !ReadDigits(s, 5, 2, mo) || s[7] != '-' ||
        !ReadDigits(s, 8, 2, d) || (s[10] != 'T' && s[10] != 't') || !ReadDigits(s, 11, 2, h) ||
        s[13] != ':' || !ReadDigits(s, 14, 2, mi) || s[16] != ':' || !ReadDigits(s, 17, 2, sec)) {
        return std::nullopt;
    }
    size_t pos = 19;
    int ms = 0;
    if (pos < s.size() && s[pos] == '.') {
        ++pos;
        int scale = 100;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            ms += (s[pos] - '0') * scale;
            scale /= 10;
            ++pos;
        }
    }
    if (pos == s.size() - 1 && (s[pos] == 'Z' || s[pos] == 'z')) return Make(y, mo, d, h, mi, sec, ms);
    if (s.substr(pos) == "+00:00") return Make(y, mo, d, h, mi, sec, ms);
    return std::nullopt;
}

std::optional<TimePoint> ParseHttpDate(std::string_view s) {
    // Wed, 12 Oct 2009 17:50:00 GMT
    const size_t comma = s.find(", ");
    if (comma == std::string_view::npos) return std::nullopt;
    s.remove_prefix(comma + 2);
    int d, y, h, mi, sec;
    if (s.size() != 24 || !ReadDigits(s, 0, 2, d) || s[2] != ' ' || s[6] != ' ' || !ReadDigits(s, 7, 4, y) ||
        s[11] != ' ' || !ReadDigits(s, 12, 2, h) || s[14] != ':' || !ReadDigits(s, 15, 2, mi) ||
        s[17] != ':' || !ReadDigits(s, 18, 2, sec) || s.substr(20) != " GMT") {
        return std::nullopt;
    }
    const std::string_view mon = s.substr(3, 3);
    for (size_t i = 0; i < kMonths.size(); ++i) {
        if (kMonths[i] == mon) return Make(y, static_cast<int>(i) + 1, d, h, mi, sec, 0);
    }
    return std::nullopt;
}

}  // namespace bf
