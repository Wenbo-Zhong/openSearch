// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "backend.hpp"

namespace opens::win {
struct Volume {
    std::filesystem::path root;
    std::string key; // Letter, physical volume GUID, file system serial.
    bool ntfs;
    bool removable;
};

// Local, ready, readable drive roots, in drive-letter order. No media prompts,
// directory enumeration, journal access or writes during discovery.
std::vector<Volume> discover_volumes();
// Recheck just one mount before returning results from its captured index.
bool same_volume(const Volume& volume) noexcept;

// db_parent is an existing private directory reserved for service data. The
// volume containing it excludes the directory, including its own notifications.
std::unique_ptr<FileSystemBackend> open_volume_backend(
    const Volume& volume, const std::filesystem::path& db_parent, bool use_journal = true,
    std::stop_token stop = {});
} // namespace opens::win
