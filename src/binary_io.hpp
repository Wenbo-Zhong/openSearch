// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace opens::bio {

// Paths are UTF-8. The caller serializes operations using a stable lock
// independent of the database inode, since replace publishes a new file.
std::vector<std::uint8_t> read(const std::string& path);
void replace(const std::string& path, std::span<const std::uint8_t> bytes);

// valid_length is the end of the last verified commit. Never extend a
// truncated database to reach it. Discard an incomplete tail before appending.
void append(const std::string& path, std::uint64_t valid_length,
            std::span<const std::uint8_t> bytes);

struct AppendTiming {
    std::uint64_t prepare_us=0, write_us=0, flush_us=0;
    bool reused=false;
};

// One serialized writer per lease. Release before mapping or replacing the
// file. append() still waits for a durable flush on every successful call.
class Appender {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    explicit Appender(const std::string& path);
    ~Appender();
    AppendTiming append(std::uint64_t valid_length, std::span<const std::uint8_t> bytes);
};

} // namespace opens::bio
