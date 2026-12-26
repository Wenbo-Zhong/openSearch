// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace opens::bio {

// Borrowed views are valid only during this mapping's lifetime. The caller
// holds the database lease and releases the mapping before any mutation.
class Mapping {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    explicit Mapping(const std::string& path_utf8);
    ~Mapping();
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    std::span<const std::uint8_t> view() const noexcept;
};

} // namespace opens::bio
