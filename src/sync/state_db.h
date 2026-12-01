#pragma once

// Local sync state in SQLite (one database per sync root):
//   items  - the last version of each object we know is in sync locally (base for conflicts)
//   queue  - remote operations waiting to run, so they survive offline periods and restarts
//
// Thread-safe (one connection guarded by a mutex; the database runs in WAL mode).

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "common/datetime.h"
#include "common/result.h"

struct sqlite3;

namespace bf::sync {

enum class ItemStatus { InSync = 0, Pending = 1, Conflict = 2, Error = 3 };

struct ItemState {
    std::string key;
    std::string etag;
    uint64_t size = 0;
    TimePoint lastModified{};  // server time of that version
    ItemStatus status = ItemStatus::InSync;
};

enum class OpType {
    Upload = 1,   // key: local file to upload (conflict-checked)
    Folder = 2,   // key: "prefix/" for a new local folder
    Delete = 3,   // key: object or "prefix/" (isDirectory)
    Move = 4,     // key -> key2: rename/move (file or "prefix/")
    Refresh = 5,  // key: update a placeholder to the server's current version
};

const char* ToString(OpType type);

struct Op {
    int64_t id = 0;
    OpType type = OpType::Upload;
    std::string key;
    std::string key2;
    bool isDirectory = false;
    bool flag = false;  // Move: the item was in sync before the rename
    int attempts = 0;
    int64_t notBeforeMs = 0;  // unix ms; 0 = now
    std::string lastError;
};

class StateDb {
public:
    // path: UTF-16 file path, or L":memory:" for tests.
    static Result<std::unique_ptr<StateDb>> Open(const std::wstring& path);
    ~StateDb();
    StateDb(const StateDb&) = delete;
    StateDb& operator=(const StateDb&) = delete;

    // --- items
    Status UpsertItem(const ItemState& item);
    Status UpsertItems(const std::vector<ItemState>& items);  // one transaction
    std::optional<ItemState> GetItem(const std::string& key);
    Status RemoveItem(const std::string& key);
    Status RemovePrefix(const std::string& prefix);
    Status MovePrefix(const std::string& from, const std::string& to);  // also moves an exact key
    Status SetStatus(const std::string& key, ItemStatus status);
    size_t CountItems(ItemStatus status);

    // --- queue (FIFO by id)
    // Returns the new id, or 0 if skipped as a duplicate: an Upload/Refresh/Folder identical to the
    // newest pending op touching this key adds nothing.
    Result<int64_t> Enqueue(const Op& op);
    std::optional<Op> Head();  // oldest pending op (even if it is backing off: order matters)
    Status Complete(int64_t id);
    Status Reschedule(int64_t id, int attempts, int64_t notBeforeMs, const std::string& error);
    Status MarkFailed(int64_t id, const std::string& error);  // kept for inspection, no longer run
    Status ResetBackoff();  // network came back: retry now
    size_t PendingCount();
    std::vector<Op> Failed();

private:
    explicit StateDb(sqlite3* db) : db_(db) {}
    Status Exec(const char* sql);

    sqlite3* db_;
    std::mutex mutex_;
};

int64_t NowMs();

}  // namespace bf::sync
