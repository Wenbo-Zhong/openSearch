// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "backend.hpp"
#include "usn.hpp"
#include <stdexcept>

namespace opens {
struct DirectoryChanged : std::runtime_error {
    DirectoryChanged() : std::runtime_error("NTFS directory changed while listing") {}
};
// The indexer knows the NTFS data model, but no device ABI. Tests supply the
// same interface using a deterministic journal and in-memory directory data.
struct NtfsSource {
    using Accept = std::function<void(const UsnEntry&)>;
    virtual ~NtfsSource() = default;
    virtual std::unique_ptr<EventFeed> wakeups() const {
        return polling_feed(EventKind::poll,150);
    }
    virtual Journal query() = 0;
    virtual void enumerate(const Accept& accept) = 0;
    virtual Id read(Id journal, Id cursor, const Accept& accept) = 0;
    // May run concurrently for disjoint, verified directories in one level.
    virtual void list(std::string_view path, Id expected, const EntrySink& emit) = 0;
    virtual Probe probe(std::string_view, Id, std::string_view) { return {}; }
    // Only opt in when distinct names, including siblings, can be read concurrently.
    virtual bool parallel_probes() const noexcept { return false; }
};
std::unique_ptr<FileSystemBackend> make_ntfs(std::string root,std::unique_ptr<NtfsSource> source);
std::unique_ptr<FileSystemBackend> open_ntfs(const std::string& absolute_root);
} // namespace opens
