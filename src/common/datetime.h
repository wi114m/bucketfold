#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

namespace bf {

using TimePoint = std::chrono::system_clock::time_point;

// "20130524T000000Z": the x-amz-date format used by SigV4.
std::string FormatAmzDate(TimePoint tp);
// "20130524": the date part of the SigV4 credential scope.
std::string FormatDateStamp(TimePoint tp);
// "2013-05-24T00:00:00Z", for logs and CLI output.
std::string FormatIso8601(TimePoint tp);

// "2009-10-12T17:50:30.000Z" (ListObjectsV2 <LastModified>). Fractional seconds optional.
std::optional<TimePoint> ParseIso8601(std::string_view s);
// "Wed, 12 Oct 2009 17:50:00 GMT" (RFC 7231 IMF-fixdate, the Last-Modified header).
std::optional<TimePoint> ParseHttpDate(std::string_view s);

}  // namespace bf
