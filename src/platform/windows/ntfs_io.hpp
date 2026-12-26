// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "usn.hpp"
#include "backend.hpp"
#include <memory>

namespace opens {
std::unique_ptr<EventFeed> ntfs_wakeups(const std::string& root);

void ntfs_list(const std::string& absolute_root_utf8, std::string_view relative,
               std::uint64_t expected_ref, const EntrySink& emit);

Probe ntfs_probe(const std::string& root, std::string_view parent, Id expected,
                 std::string_view leaf);

class NtfsIo {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    explicit NtfsIo(const std::string& absolute_root_utf8);
    ~NtfsIo();
    Journal query() const;
    // Both methods report volume-wide records. The caller selects the requested tree.
    void enumerate(const std::function<void(const UsnEntry&)>& accept) const;
    std::uint64_t read(std::uint64_t journal, std::uint64_t cursor,
                       const std::function<void(const UsnEntry&)>& accept) const;
};

} // namespace opens
