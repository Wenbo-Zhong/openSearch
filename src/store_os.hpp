// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>

namespace opens::store_os {

// Keep the independent file lock until after SQLite has closed its connection.
class Lease {
    struct Handle;
    std::unique_ptr<Handle> handle_;
public:
    bool created = false;
    std::array<unsigned char, 100> header{};
    // For an atomically replaced binary index the lease is a stable sidecar.
    explicit Lease(const std::filesystem::path& path, bool read_header = true);
    ~Lease();
};

bool valid_component(std::string_view name);
std::uint64_t tick_us() noexcept;

} // namespace opens::store_os
