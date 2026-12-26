// SPDX-License-Identifier: GPL-3.0-or-later
#include "store.hpp"
#include "store_validation.hpp"
#include "store_sqlite.hpp"

#include <bit>
#include <climits>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace opens {
namespace {
namespace fs = std::filesystem;
using u64 = std::uint64_t;
using i64 = std::int64_t;
constexpr int readwrite = 0x2, nomutex = 0x8000;
constexpr int result_row = 100, done = 101, integer = 1, text = 3;
constexpr int application_id = 0x4F504E53; // OPNS
constexpr int format_version = 2;

void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void check(sqlite3* db, int status) {
    if (status != 0) {
        throw std::runtime_error(std::string("OpenSearch SQLite: ") +
                                 (db ? sqlite3_errmsg(db) : "open failed"));
    }
}

void execute(sqlite3* db, const char* sql) {
    check(db, sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
}

using validation::validate_utf8;
using validation::validate;

fs::path absolute_path(const std::string& input) {
    validate_utf8(input);
    auto path = fs::absolute(fs::path(std::u8string(input.begin(), input.end())));
    require(path.has_filename(), "Invalid local database path");
    const bool exists = fs::exists(fs::symlink_status(path));
    for (auto suffix : {"-wal", "-shm", "-journal"}) {
        auto sidecar = path;
        sidecar += suffix;
        auto status = fs::symlink_status(sidecar);
        if (!fs::exists(status)) continue;
        require(exists, "Orphaned SQLite sidecar file");
        require(fs::is_regular_file(status) && fs::hard_link_count(sidecar) == 1,
                "SQLite sidecar must be a regular file with a single link");
    }
    return path;
}

// Check the main file before SQLite can recover it or change its journal mode.
// A version 1 header may have a committed version 2 migration in its WAL.
void check_header(const store_os::Lease& lease) {
    const auto& header = lease.header;
    require(std::string_view(reinterpret_cast<const char*>(header.data()), 16) ==
            std::string_view("SQLite format 3\0", 16), "Not an OpenSearch database");
    auto big32 = [&](int off) {
        return (std::uint32_t(header[off]) << 24) | (std::uint32_t(header[off+1]) << 16)
               | (std::uint32_t(header[off+2]) << 8) | header[off+3];
    };
    require(big32(68) == application_id, "Foreign SQLite database");
    require(big32(60) == 1 || big32(60) == format_version, "Unsupported OpenSearch database version");
}

class Statement {
    sqlite3* db_;
    sqlite3_stmt* s_{};
public:
    Statement(sqlite3* db, const char* sql) : db_(db) {
        check(db_, sqlite3_prepare_v2(db_, sql, -1, &s_, nullptr));
    }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    ~Statement() { sqlite3_finalize(s_); }

    void bind(int i, u64 n) {
        check(db_, sqlite3_bind_int64(s_, i, std::bit_cast<i64>(n)));
    }
    void bind(int i, const std::string& s) {
        // All bound strings outlive this prepared statement.
        check(db_, sqlite3_bind_text(s_, i, s.data(), static_cast<int>(s.size()), nullptr));
    }
    bool next() {
        int rc = sqlite3_step(s_);
        if (rc == result_row) return true;
        if (rc != done) check(db_, rc);
        return false;
    }
    void run() {
        require(!next(), "Unexpected SQLite result");
        check(db_, sqlite3_reset(s_));
    }
    u64 number(int i) const {
        require(sqlite3_column_type(s_, i) == integer, "Expected stored integer");
        return std::bit_cast<u64>(sqlite3_column_int64(s_, i));
    }
    std::string string(int i) const {
        require(sqlite3_column_type(s_, i) == text, "Expected stored UTF-8 text");
        auto p = sqlite3_column_text(s_, i);
        require(p != nullptr, "Cannot read stored text");
        return {reinterpret_cast<const char*>(p), static_cast<std::size_t>(sqlite3_column_bytes(s_, i))};
    }
};

class Transaction {
    sqlite3* db_;
public:
    explicit Transaction(sqlite3* db) : db_(db) { execute(db_, "BEGIN IMMEDIATE"); }
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    ~Transaction() {
        if (db_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    void commit() {
        execute(db_, "COMMIT");
        db_ = nullptr;
    }
};

Meta read_meta(sqlite3* db, bool legacy = false) {
    Statement q(db, legacy ? "SELECT root,generation,0,0,0,0 FROM meta WHERE id=1"
                           : "SELECT root,generation,volume,root_ref,journal,cursor FROM meta WHERE id=1");
    require(q.next(), "Database metadata missing");
    Meta m{q.string(0),q.number(1),{q.number(2),q.number(3),q.number(4),q.number(5)}};
    require(m.generation <= INT64_MAX && (m.generation == 0) == m.root.empty(),
            "Invalid stored generation or root");
    if (!m.root.empty()) validate_utf8(m.root);
    return m;
}

void read_rows(sqlite3* db, const std::function<void(Row)>& accept, bool legacy = false) {
    Statement q(db, legacy ?
        "SELECT id,coalesce(parent,0),size,mtime,directory,name,0 FROM entries ORDER BY id" :
        "SELECT id,coalesce(parent,0),size,mtime,directory,name,ref FROM entries ORDER BY id");
    while (q.next()) {
        auto dir = q.number(4);
        require(dir <= 1, "Invalid directory flag");
        Row row{q.number(0),q.number(1),q.number(2),q.number(3),dir!=0,q.string(5),q.number(6)};
        validate(row);
        accept(std::move(row));
    }
}

constexpr const char* meta_v1 =
    "CREATE TABLE meta(id INTEGER PRIMARY KEY CHECK(id=1),root TEXT NOT NULL,"
    "generation INTEGER NOT NULL CHECK(generation>=0))";
constexpr const char* entries_v1 =
    "CREATE TABLE entries(id INTEGER PRIMARY KEY CHECK(id>0),"
    "parent INTEGER REFERENCES entries(id) DEFERRABLE INITIALLY DEFERRED,"
    "size INTEGER NOT NULL,mtime INTEGER NOT NULL,"
    "directory INTEGER NOT NULL CHECK(directory IN(0,1)),name TEXT NOT NULL)";
constexpr const char* parent_sql = "CREATE INDEX by_parent ON entries(parent)";
constexpr const char* insert_sql =
    "INSERT INTO entries(id,parent,size,mtime,directory,name,ref) VALUES(?1,nullif(?2,0),?3,?4,?5,?6,?7)";
constexpr const char* upsert_sql =
    "INSERT INTO entries(id,parent,size,mtime,directory,name,ref) VALUES(?1,nullif(?2,0),?3,?4,?5,?6,?7) "
    "ON CONFLICT(id) DO UPDATE SET parent=excluded.parent,size=excluded.size,mtime=excluded.mtime,"
    "directory=excluded.directory,name=excluded.name,ref=excluded.ref";

// These are the exact schema strings produced by SQLite ADD COLUMN.
std::string extended(std::string ddl, std::initializer_list<const char*> columns) {
    ddl.pop_back();
    for (auto column : columns) ddl += std::string(", ") + column + " INTEGER NOT NULL DEFAULT 0";
    return ddl + ")";
}
const auto meta_v2 = extended(meta_v1, {"volume", "root_ref", "journal", "cursor"});
const auto entries_v2 = extended(entries_v1, {"ref"});

bool check_schema(sqlite3* db) {
    Statement id(db, "PRAGMA application_id");
    Statement version(db, "PRAGMA user_version");
    require(id.next() && id.number(0) == application_id && version.next(),
            "Unrecognized OpenSearch database");
    auto v = version.number(0);
    require(v == 1 || v == format_version, "Unsupported OpenSearch database version");
    Statement schema(db, "SELECT sql FROM sqlite_master WHERE name NOT GLOB 'sqlite_*' ORDER BY name");
    for (auto ddl : {parent_sql, v == 1 ? entries_v1 : entries_v2.c_str(),
                     v == 1 ? meta_v1 : meta_v2.c_str()})
        require(schema.next() && schema.string(0) == ddl, "Unexpected database schema");
    require(!schema.next(), "Unexpected database objects");
    auto m = read_meta(db,v == 1);
    if (m.generation == 0) {
        Statement rows(db,"SELECT 1 FROM entries LIMIT 1");
        require(!rows.next() && m.checkpoint == Checkpoint{}, "Invalid uninitialized database");
    }
    return v == 1;
}

void migrate(sqlite3* db) {
    Transaction tx(db);
    require(check_schema(db), "Legacy database changed while opening");
    {
        Statement integrity(db, "PRAGMA quick_check(1)");
        require(integrity.next() && integrity.string(0) == "ok", "Invalid legacy database");
        // Each ID has exactly one parent. A walk rooted at NULL must reach all rows.
        Statement tree(db, "WITH RECURSIVE tree(id,directory) AS ("
                           "SELECT id,directory FROM entries WHERE parent IS NULL UNION ALL "
                           "SELECT e.id,e.directory FROM entries e JOIN tree t "
                           "ON e.parent=t.id WHERE t.directory=1) "
                           "SELECT (SELECT count(*) FROM tree)=(SELECT count(*) FROM entries)");
        require(tree.next() && tree.number(0) == 1, "Invalid legacy parent references");
        Statement duplicate(db, "SELECT 1 FROM entries GROUP BY parent,name HAVING count(*)>1 LIMIT 1");
        require(!duplicate.next(), "Duplicate legacy directory entry");
        read_rows(db,[](Row){},true);
    }
    execute(db, "ALTER TABLE entries ADD COLUMN ref INTEGER NOT NULL DEFAULT 0;"
                "ALTER TABLE meta ADD COLUMN volume INTEGER NOT NULL DEFAULT 0;"
                "ALTER TABLE meta ADD COLUMN root_ref INTEGER NOT NULL DEFAULT 0;"
                "ALTER TABLE meta ADD COLUMN journal INTEGER NOT NULL DEFAULT 0;"
                "ALTER TABLE meta ADD COLUMN cursor INTEGER NOT NULL DEFAULT 0;"
                "PRAGMA user_version=2");
    require(!check_schema(db), "Database migration failed");
    tx.commit();
}

void configure(sqlite3* db, bool created) {
    execute(db, "PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL");
    if (created) {
        // Put the identity and schema into the main file before first enabling WAL.
        Transaction tx(db);
        execute(db, "PRAGMA application_id=0x4F504E53; PRAGMA user_version=2");
        execute(db, meta_v2.c_str());
        execute(db, entries_v2.c_str());
        execute(db, parent_sql);
        execute(db, "INSERT INTO meta(id,root,generation) VALUES(1,'',0)");
        require(!check_schema(db), "Database initialization failed");
        tx.commit();
    } else if (check_schema(db)) {
        migrate(db);
    }
    {
        Statement journal(db, "PRAGMA journal_mode=WAL");
        require(journal.next() && journal.string(0) == "wal", "SQLite WAL unavailable");
    }
    execute(db, "PRAGMA synchronous=FULL");
    Statement fk(db, "PRAGMA foreign_keys");
    require(fk.next() && fk.number(0) == 1, "SQLite foreign keys unavailable");
}

u64 publish(sqlite3* db, const std::string* root, u64 expected,
            std::span<const Row> rows, std::span<const u64> removed, Checkpoint cp) {
    // A full replacement can check the completed tree once, including forward
    // references. The transaction never commits before foreign_key_check.
    const bool bulk = root && rows.size() >= 2048;
    struct RestoreForeignKeys {
        sqlite3* db;
        ~RestoreForeignKeys() {
            if (db) sqlite3_exec(db, "PRAGMA foreign_keys=ON",nullptr,nullptr,nullptr);
        }
    } restore{bulk ? db : nullptr};
    if (bulk) {
        execute(db, "PRAGMA foreign_keys=OFF");
    } else {
        // Fail closed even if restoring the pragma after a prior error failed.
        Statement fk(db, "PRAGMA foreign_keys");
        require(fk.next() && fk.number(0) == 1, "SQLite foreign keys unavailable");
    }
    Transaction tx(db);
    const auto old = read_meta(db);
    require(old.generation == expected, "OpenSearch generation conflict");
    require(expected < INT64_MAX, "OpenSearch generation exhausted");
    if (root) {
        validate_utf8(*root);
        execute(db, "DELETE FROM entries");
    } else {
        require(expected != 0, "Cannot apply changes before the first scan");
        Statement erase(db, "DELETE FROM entries WHERE id=?1");
        for (u64 id : removed) {
            require(id > 0 && id <= INT64_MAX, "Invalid removal ID");
            erase.bind(1,id);
            erase.run();
        }
    }
    auto write_rows = [&](const char* sql, std::span<const Row> input, int batch) {
        Statement write(db,sql);
        int param = 0;
        for (const auto& row : input) {
            validate(row);
            write.bind(++param,row.id);
            write.bind(++param,row.parent);
            write.bind(++param,row.size);
            write.bind(++param,row.mtime);
            write.bind(++param,row.directory);
            write.bind(++param,row.name);
            write.bind(++param,row.ref);
            if (param == batch * 7) {
                write.run();
                param = 0;
            }
        }
    };
    // 700 bind slots fit even the older 999-variable SQLite builds.
    constexpr int batch = 100;
    if (root && rows.size() >= batch) {
        std::string sql = "INSERT INTO entries(id,parent,size,mtime,directory,name,ref) VALUES";
        for (int i = 0; i < batch; ++i) {
            if (i) sql += ',';
            sql += "(?,nullif(?,0),?,?,?,?,?)";
        }
        auto n = rows.size() - rows.size()%batch;
        write_rows(sql.c_str(), rows.first(n), batch);
        rows = rows.subspan(n);
    }
    if (!rows.empty()) write_rows(root ? insert_sql : upsert_sql, rows, 1);
    if (bulk) {
        Statement verify(db,"PRAGMA foreign_key_check(entries)");
        require(!verify.next(), "Invalid parent reference");
    }
    Statement update(db, "UPDATE meta SET root=?1,generation=generation+1,"
                         "volume=?3,root_ref=?4,journal=?5,cursor=?6 WHERE id=1 AND generation=?2");
    update.bind(1, root ? *root : old.root);
    update.bind(2, expected);
    update.bind(3,cp.volume);
    update.bind(4,cp.root_ref);
    update.bind(5,cp.journal);
    update.bind(6,cp.cursor);
    update.run();
    require(sqlite3_changes(db) == 1, "OpenSearch generation conflict");
    tx.commit();
    return expected + 1;
}
} // namespace

struct Store::Impl {
    store_os::Lease lease;
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> db{nullptr, &sqlite3_close_v2};
    std::mutex lock;
    explicit Impl(const fs::path& path) : lease(path) {
        if (!lease.created) check_header(lease);
        auto utf8 = path.u8string();
        sqlite3* raw = nullptr;
        // The connection is private. Impl::lock covers every SQLite call and
        // every prepared statement's entire lifetime, even across threads.
        int rc = sqlite3_open_v2(reinterpret_cast<const char*>(utf8.c_str()), &raw,
                                 readwrite | nomutex, nullptr);
        db.reset(raw);
        check(raw,rc);
        configure(raw, lease.created);
    }
};

Store::Store(const std::string& path) : impl_(std::make_unique<Impl>(absolute_path(path))) {}
Store::~Store() = default;

Meta Store::meta() const {
    std::lock_guard guard(impl_->lock);
    return read_meta(impl_->db.get());
}

void Store::load(const std::function<void(Row)>& accept) const {
    std::lock_guard guard(impl_->lock);
    read_rows(impl_->db.get(), accept);
}

u64 Store::replace(const std::string& root, u64 expected, std::span<const Row> rows, Checkpoint cp) {
    std::lock_guard guard(impl_->lock);
    return publish(impl_->db.get(), &root, expected, rows, {}, cp);
}

u64 Store::apply(u64 expected, std::span<const Row> rows, std::span<const u64> removed, Checkpoint cp) {
    std::lock_guard guard(impl_->lock);
    return publish(impl_->db.get(), nullptr, expected, rows, removed, cp);
}
} // namespace opens
