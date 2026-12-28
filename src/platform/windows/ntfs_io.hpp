// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ntfs.hpp"
#include <memory>

namespace opens {
std::unique_ptr<EventFeed> ntfs_wakeups(const std::string& root);

// A POSIX-created NTFS name containing ':' is ambiguous with an alternate
// stream in Win32. Do not publish such a leaf or descend through it.
inline bool volume_leaf_supported(std::wstring_view name) noexcept {
    return name.find(L':') == name.npos;
}

void ntfs_list(const std::string& absolute_root_utf8, std::string_view relative,
               std::uint64_t expected_ref, const EntrySink& emit);

// Whole-volume scans use the journal/armed feed to reconcile concurrent edits.
// expected_ref == 0 requests the portable directory layout without NTFS IDs.
void volume_list(const std::string& root, std::string_view relative, Id expected_ref,
                 const EntrySink& emit, bool audit=false);

Probe ntfs_probe(const std::string& root, std::string_view parent, Id expected,
                 std::string_view leaf);

class NtfsIo {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    explicit NtfsIo(const std::string& absolute_root_utf8);
    ~NtfsIo();
    Journal query() const;
    NtfsIdPaths paths_by_id(Id ref) const;
    // Both methods report volume-wide records. The caller selects the requested tree.
    void enumerate(const std::function<void(const UsnEntry&)>& accept) const;
    std::uint64_t read(std::uint64_t journal, std::uint64_t cursor,
                       const std::function<void(const UsnEntry&)>& accept) const;
};

} // namespace opens
