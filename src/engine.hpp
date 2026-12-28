// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "backend.hpp"
#include <exception>
#include <optional>
#include <span>

namespace opens {
// A directory's list permission controls visibility of its child names.
// A search may invoke this concurrently on several workers.
using DirectoryFilter = std::function<bool(std::string_view)>;
struct Startup {
    Id inspect_us=0, decode_us=0, link_us=0, order_us=0;
    Id ref_us=0, child_us=0, blocks_us=0;
    bool mapped=false;
};
struct CommitTiming {
    Id generation=0, start_us=0, begin_us=0, scan_us=0, verify_us=0;
    Id commit_us=0, publish_us=0, end_us=0;
    Id events=0, scanned=0, added=0, modified=0, removed=0;
    Id direct=0;
    Id prepare_us=0, write_us=0, flush_us=0;
    bool reused=false;
};
struct Stats {
    Id generation, records, folders, blocks, record_bytes;
    Checkpoint checkpoint;
    std::string backend, fallback, storage;
    Id ref_bytes, ref_pages;
    Startup startup;
    CommitTiming last_commit;
};
struct Update {
    Id added = 0, modified = 0, removed = 0, scanned = 0;
    Id enumerated = 0, journal_records = 0;
    std::string mode, reason;
    Id direct=0;
    bool full_scan=false;
    std::string avoided_scan;
};
struct RowInfo {
    Id size;
    bool directory;
};
struct Result {
    Id generation = 0, total = 0;
    std::vector<std::string> paths;
    std::vector<RowInfo> info; // Parallel to paths for page(). Empty for find().
};

struct SearchCancelled final : std::exception {
    const char* what() const noexcept override { return "Search cancelled"; }
};
struct StaleSearch final : std::exception {
    const char* what() const noexcept override { return "Search no longer belongs to the current index"; }
};

// Cheap to copy across threads. Holds match positions, never records or a read
// lock. page() checks the engine identity and generation before using positions.
class SearchSession {
    friend class Engine;
    struct Data;
    std::shared_ptr<const Data> data;
    explicit SearchSession(std::shared_ptr<const Data> snapshot);
public:
    Id generation() const noexcept;
    Id total() const noexcept;
};

class Engine {
    friend class Watch;
    struct Impl;
    std::unique_ptr<Impl> p;
    // Only a running watcher can schedule and drain these repairs. Explicit
    // sync/refresh calls retain their synchronous completion contract.
    Update watch_update(std::span<const Change> changes);
    bool audit_pending() const;
    Update audit(std::stop_token stop);
public:
    explicit Engine(std::filesystem::path db, std::filesystem::path root = {},
                    BackendKind kind = BackendKind::directory);
    Engine(std::filesystem::path db, std::unique_ptr<FileSystemBackend> backend);
    ~Engine();
    const std::string& root() const;
    Stats stats() const;
    Result find(std::string_view expression, std::size_t limit) const;
    // Cancellation throws SearchCancelled without publishing partial results.
    SearchSession search(std::string_view expression, std::stop_token stop = {},
                         const DirectoryFilter& visible = {}) const;
    // Zero-based offset. StaleSearch requires a new search, even for an empty page.
    Result page(const SearchSession& session, std::size_t offset, std::size_t limit,
                std::stop_token stop = {}) const;
    // Exact UTF-8 path as returned by page(). Returns its zero-based result
    // position or nullopt if absent or filtered out. Same stale/cancel rules.
    std::optional<std::size_t> position(const SearchSession& session, std::string_view full_path,
                                        std::stop_token stop = {}) const;
    void validate() const;
    Update sync(bool force_rebuild = false);
    Update refresh(std::span<const Change> changes);
    std::unique_ptr<EventFeed> arm() const;
};
} // namespace opens
