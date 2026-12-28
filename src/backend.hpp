// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "checkpoint.hpp"
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace opens {
using Id = std::uint64_t;
enum class BackendKind { directory, ntfs, automatic };
enum class EventKind { created, removed, modified, rename_old, rename_new, overflow, rescan, poll, list_directory };
struct Change {
    std::string relative;
    EventKind kind;
    Change(std::string path, EventKind action) : relative(std::move(path)), kind(action) {}
};
struct Entry {
    std::string name;
    Id size, mtime;
    bool directory;
    Id ref = 0;
};
// A missing name is a positive result. Denied access, aliases and races
// must never be interpreted as a deletion.
enum class ProbeState { uncertain, missing, present, multiple_links };
struct Probe {
    ProbeState state=ProbeState::uncertain;
    Entry entry{};
    Id parent_mtime=0;
};
struct PointChange {
    std::string parent, name;
    Id parent_ref, ref;
    bool present;
};
using EntrySink = std::function<void(Entry)>;
using Lookup = std::function<std::vector<std::string>(Id)>;
enum class SyncMode { reconcile, rebuild, replay };
struct Batch {
    SyncMode mode = SyncMode::reconcile;
    Checkpoint checkpoint{};
    std::vector<Change> events;
    Id enumerated = 0, journal_records = 0;
    std::string reason;
    // Optional complete set of candidate names. Always retain events for
    // an all-or-nothing fallback to normal directory reconciliation.
    std::vector<PointChange> points;
    std::string avoided_scan;
};

// A feed is armed before the initial snapshot. Wait must honor cancellation.
// Paths are UTF-8 relative to the backend root; rename may span two batches.
class EventFeed {
public:
    virtual ~EventFeed() = default;
    virtual std::vector<Change> wait(std::stop_token stop) = 0;
};

std::string database_path(const std::filesystem::path& db, const std::string& root);

class FileSystemBackend {
public:
    virtual ~FileSystemBackend() = default;
    virtual std::string_view name() const noexcept = 0;
    virtual const std::string& root() const noexcept = 0;
    // Only a backend that excludes its own data directory can put a store
    // inside a root. Ordinary indexes retain the OS's strict containment check.
    virtual std::string store_path(const std::filesystem::path& db) const {
        return database_path(db, root());
    }
    virtual char separator() const noexcept = 0;
    virtual void list(std::string_view relative, const EntrySink& emit) = 0;
    // Optional, stateless volume reader. The path is derived exclusively from
    // verified directory entries. This method can overlap begin/list/probe.
    virtual bool supports_audit() const noexcept { return false; }
    virtual void audit_list(std::string_view, Id, const EntrySink&) {
        throw std::logic_error("No concurrent volume reader");
    }
    virtual Probe probe(std::string_view, Id, std::string_view) { return {}; }
    virtual bool parallel_probes() const noexcept { return false; }
    virtual std::unique_ptr<EventFeed> arm() const = 0;
    // begin, list and verify are serialized by the engine writer. The lookup
    // borrows a fixed state. Never keep it past the call.
    virtual Batch begin(Checkpoint, const Lookup&, bool) { return {}; }
    virtual void verify(Checkpoint) {}
    virtual std::string_view fallback() const noexcept { return {}; }
};

std::unique_ptr<EventFeed> polling_feed(EventKind kind, int milliseconds);
std::unique_ptr<FileSystemBackend> open_backend(const std::filesystem::path& root, BackendKind kind);
} // namespace opens
