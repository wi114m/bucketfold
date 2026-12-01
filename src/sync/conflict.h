#pragma once

// Conflict rules, kept free of I/O so they can be unit-tested.

#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "common/datetime.h"
#include "storage/storage_provider.h"

namespace bf::sync {

// The server version a local copy was based on (from the placeholder identity and the state DB).
struct BaseVersion {
    std::string etag;
    std::optional<TimePoint> lastModified;
};

// Has the server object changed since `base`? Compares ETags when both are known, otherwise
// LastModified. With no base at all (a new local file meets an existing object) the answer is
// yes: we cannot prove they are the same.
bool RemoteChangedSince(const BaseVersion& base, const storage::ObjectInfo& remote);

// True if `etag` is a plain MD5 (single-part upload without SSE-KMS), so it can be compared with
// a locally computed MD5. Multipart ETags look like "<hex>-<parts>".
bool IsMd5Etag(std::string_view etag);

struct Date {
    int year;
    unsigned month, day;
};
Date LocalToday();

// "report.docx" -> "report (conflict 2026-12-01).docx", then "... 2026-12-01 2).docx" and so on
// while `exists` says the name is taken. Dotfiles keep their name: ".env" -> ".env (conflict ...)".
std::wstring MakeConflictName(std::wstring_view fileName, Date date,
                              const std::function<bool(const std::wstring&)>& exists);

}  // namespace bf::sync
