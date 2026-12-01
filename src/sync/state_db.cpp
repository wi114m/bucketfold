#include "sync/state_db.h"

#include <sqlite3.h>

#include <filesystem>

#include "common/strings.h"

namespace bf::sync {
namespace {

constexpr int kSchemaVersion = 1;

constexpr const char* kSchema = R"sql(
CREATE TABLE IF NOT EXISTS items (
    key       TEXT PRIMARY KEY,
    etag      TEXT NOT NULL DEFAULT '',
    size      INTEGER NOT NULL DEFAULT 0,
    mtime_ms  INTEGER NOT NULL DEFAULT 0,
    status    INTEGER NOT NULL DEFAULT 0
) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS queue (
    id          INTEGER PRIMARY KEY AUTOINCREMENT,
    type        INTEGER NOT NULL,
    key         TEXT NOT NULL,
    key2        TEXT NOT NULL DEFAULT '',
    is_dir      INTEGER NOT NULL DEFAULT 0,
    flag        INTEGER NOT NULL DEFAULT 0,
    attempts    INTEGER NOT NULL DEFAULT 0,
    not_before  INTEGER NOT NULL DEFAULT 0,
    state       INTEGER NOT NULL DEFAULT 0,  -- 0 pending, 1 failed
    last_error  TEXT NOT NULL DEFAULT '',
    created_ms  INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS queue_pending ON queue(state, id);
)sql";

Error DbError(sqlite3* db, const std::string& what) {
    return Error{ErrorKind::Internal, "SQLite " + what + ": " + (db ? sqlite3_errmsg(db) : "out of memory")};
}

// Minimal RAII prepared statement.
class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) : db_(db) { sqlite3_prepare_v2(db, sql, -1, &s_, nullptr); }
    ~Stmt() { sqlite3_finalize(s_); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    bool ok() const { return s_ != nullptr; }
    Stmt& Bind(int i, const std::string& v) {
        sqlite3_bind_text(s_, i, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
        return *this;
    }
    Stmt& Bind(int i, int64_t v) {
        sqlite3_bind_int64(s_, i, v);
        return *this;
    }
    int Step() { return sqlite3_step(s_); }
    Status Run(const char* what) {
        if (!s_) return DbError(db_, std::string("prepare ") + what);
        const int rc = Step();
        if (rc != SQLITE_DONE && rc != SQLITE_ROW) return DbError(db_, what);
        return {};
    }
    std::string Text(int col) const {
        const auto* p = sqlite3_column_text(s_, col);
        return p ? std::string(reinterpret_cast<const char*>(p), static_cast<size_t>(sqlite3_column_bytes(s_, col)))
                 : std::string{};
    }
    int64_t Int(int col) const { return sqlite3_column_int64(s_, col); }

private:
    sqlite3* db_;
    sqlite3_stmt* s_ = nullptr;
};

int64_t ToMs(TimePoint tp) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count();
}

TimePoint FromMs(int64_t ms) {
    return TimePoint{std::chrono::duration_cast<TimePoint::duration>(std::chrono::milliseconds(ms))};
}

constexpr const char* kOpColumns = "id, type, key, key2, is_dir, flag, attempts, not_before, last_error";

Op ReadOp(const Stmt& s) {
    Op op;
    op.id = s.Int(0);
    op.type = static_cast<OpType>(s.Int(1));
    op.key = s.Text(2);
    op.key2 = s.Text(3);
    op.isDirectory = s.Int(4) != 0;
    op.flag = s.Int(5) != 0;
    op.attempts = static_cast<int>(s.Int(6));
    op.notBeforeMs = s.Int(7);
    op.lastError = s.Text(8);
    return op;
}

}  // namespace

const char* ToString(OpType type) {
    switch (type) {
        case OpType::Upload: return "upload";
        case OpType::Folder: return "folder";
        case OpType::Delete: return "delete";
        case OpType::Move: return "move";
        case OpType::Refresh: return "refresh";
    }
    return "?";
}

int64_t NowMs() {
    return ToMs(std::chrono::system_clock::now());
}

Result<std::unique_ptr<StateDb>> StateDb::Open(const std::wstring& path) {
    if (path != L":memory:") {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    }
    sqlite3* db = nullptr;
    const std::string utf8 = WideToUtf8(path);
    if (sqlite3_open_v2(utf8.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
        Error e = DbError(db, "open " + utf8);
        sqlite3_close(db);
        return e;
    }
    std::unique_ptr<StateDb> state(new StateDb(db));
    sqlite3_busy_timeout(db, 5000);
    // WAL: readers do not block the writer; NORMAL sync is durable enough for a cache that can
    // be rebuilt from the bucket (the queue loses at most the last operation on power loss).
    if (auto st = state->Exec("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;"); !st) return std::move(st).error();
    if (auto st = state->Exec(kSchema); !st) return std::move(st).error();
    if (auto st = state->Exec(("PRAGMA user_version=" + std::to_string(kSchemaVersion)).c_str()); !st) {
        return std::move(st).error();
    }
    return state;
}

StateDb::~StateDb() {
    sqlite3_close(db_);
}

Status StateDb::Exec(const char* sql) {
    char* message = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &message) != SQLITE_OK) {
        Error e{ErrorKind::Internal, std::string("SQLite: ") + (message ? message : "error")};
        sqlite3_free(message);
        return e;
    }
    return {};
}

Status StateDb::UpsertItem(const ItemState& item) {
    return UpsertItems({item});
}

Status StateDb::UpsertItems(const std::vector<ItemState>& items) {
    std::lock_guard lock(mutex_);
    if (auto st = Exec("BEGIN"); !st) return st;
    for (const auto& item : items) {
        Stmt s(db_,
               "INSERT INTO items(key, etag, size, mtime_ms, status) VALUES(?1, ?2, ?3, ?4, ?5) "
               "ON CONFLICT(key) DO UPDATE SET etag=?2, size=?3, mtime_ms=?4, status=?5");
        auto st = s.Bind(1, item.key)
                      .Bind(2, item.etag)
                      .Bind(3, static_cast<int64_t>(item.size))
                      .Bind(4, ToMs(item.lastModified))
                      .Bind(5, static_cast<int64_t>(item.status))
                      .Run("upsert item");
        if (!st) {
            static_cast<void>(Exec("ROLLBACK"));  // the original error is what matters
            return st;
        }
    }
    return Exec("COMMIT");
}

std::optional<ItemState> StateDb::GetItem(const std::string& key) {
    std::lock_guard lock(mutex_);
    Stmt s(db_, "SELECT key, etag, size, mtime_ms, status FROM items WHERE key=?1");
    if (!s.ok() || s.Bind(1, key).Step() != SQLITE_ROW) return std::nullopt;
    return ItemState{s.Text(0), s.Text(1), static_cast<uint64_t>(s.Int(2)), FromMs(s.Int(3)),
                     static_cast<ItemStatus>(s.Int(4))};
}

Status StateDb::RemoveItem(const std::string& key) {
    std::lock_guard lock(mutex_);
    return Stmt(db_, "DELETE FROM items WHERE key=?1").Bind(1, key).Run("remove item");
}

Status StateDb::RemovePrefix(const std::string& prefix) {
    std::lock_guard lock(mutex_);
    // substr comparison, not LIKE: keys may contain % and _.
    return Stmt(db_, "DELETE FROM items WHERE substr(key, 1, length(?1)) = ?1").Bind(1, prefix).Run("remove prefix");
}

Status StateDb::MovePrefix(const std::string& from, const std::string& to) {
    std::lock_guard lock(mutex_);
    return Stmt(db_,
                "UPDATE OR REPLACE items SET key = ?2 || substr(key, length(?1) + 1) "
                "WHERE substr(key, 1, length(?1)) = ?1")
        .Bind(1, from)
        .Bind(2, to)
        .Run("move prefix");
}

Status StateDb::SetStatus(const std::string& key, ItemStatus status) {
    std::lock_guard lock(mutex_);
    return Stmt(db_, "UPDATE items SET status=?2 WHERE key=?1").Bind(1, key).Bind(2, static_cast<int64_t>(status)).Run("set status");
}

size_t StateDb::CountItems(ItemStatus status) {
    std::lock_guard lock(mutex_);
    Stmt s(db_, "SELECT count(*) FROM items WHERE status=?1");
    if (!s.ok() || s.Bind(1, static_cast<int64_t>(status)).Step() != SQLITE_ROW) return 0;
    return static_cast<size_t>(s.Int(0));
}

Result<int64_t> StateDb::Enqueue(const Op& op) {
    std::lock_guard lock(mutex_);
    if (op.type == OpType::Upload || op.type == OpType::Refresh || op.type == OpType::Folder) {
        Stmt last(db_, "SELECT type FROM queue WHERE state=0 AND (key=?1 OR key2=?1) ORDER BY id DESC LIMIT 1");
        if (last.ok() && last.Bind(1, op.key).Step() == SQLITE_ROW && last.Int(0) == static_cast<int64_t>(op.type)) {
            return int64_t{0};  // already the next thing that will happen to this key
        }
    }
    Stmt s(db_,
           "INSERT INTO queue(type, key, key2, is_dir, flag, attempts, not_before, created_ms) "
           "VALUES(?1, ?2, ?3, ?4, ?5, 0, ?6, ?7)");
    auto st = s.Bind(1, static_cast<int64_t>(op.type))
                  .Bind(2, op.key)
                  .Bind(3, op.key2)
                  .Bind(4, int64_t{op.isDirectory})
                  .Bind(5, int64_t{op.flag})
                  .Bind(6, op.notBeforeMs)
                  .Bind(7, NowMs())
                  .Run("enqueue");
    if (!st) return std::move(st).error();
    return sqlite3_last_insert_rowid(db_);
}

std::optional<Op> StateDb::Head() {
    std::lock_guard lock(mutex_);
    Stmt s(db_, (std::string("SELECT ") + kOpColumns + " FROM queue WHERE state=0 ORDER BY id LIMIT 1").c_str());
    if (!s.ok() || s.Step() != SQLITE_ROW) return std::nullopt;
    return ReadOp(s);
}

Status StateDb::Complete(int64_t id) {
    std::lock_guard lock(mutex_);
    return Stmt(db_, "DELETE FROM queue WHERE id=?1").Bind(1, id).Run("complete op");
}

Status StateDb::Reschedule(int64_t id, int attempts, int64_t notBeforeMs, const std::string& error) {
    std::lock_guard lock(mutex_);
    return Stmt(db_, "UPDATE queue SET attempts=?2, not_before=?3, last_error=?4 WHERE id=?1")
        .Bind(1, id)
        .Bind(2, int64_t{attempts})
        .Bind(3, notBeforeMs)
        .Bind(4, error)
        .Run("reschedule op");
}

Status StateDb::MarkFailed(int64_t id, const std::string& error) {
    std::lock_guard lock(mutex_);
    return Stmt(db_, "UPDATE queue SET state=1, last_error=?2 WHERE id=?1").Bind(1, id).Bind(2, error).Run("fail op");
}

Status StateDb::ResetBackoff() {
    std::lock_guard lock(mutex_);
    return Stmt(db_, "UPDATE queue SET not_before=0 WHERE state=0").Run("reset backoff");
}

size_t StateDb::PendingCount() {
    std::lock_guard lock(mutex_);
    Stmt s(db_, "SELECT count(*) FROM queue WHERE state=0");
    if (!s.ok() || s.Step() != SQLITE_ROW) return 0;
    return static_cast<size_t>(s.Int(0));
}

std::vector<Op> StateDb::Failed() {
    std::lock_guard lock(mutex_);
    std::vector<Op> ops;
    Stmt s(db_, (std::string("SELECT ") + kOpColumns + " FROM queue WHERE state=1 ORDER BY id").c_str());
    while (s.ok() && s.Step() == SQLITE_ROW) ops.push_back(ReadOp(s));
    return ops;
}

}  // namespace bf::sync
