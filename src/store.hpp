// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "checkpoint.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

namespace opens {

struct Row {
    std::uint64_t id, parent, size, mtime;
    bool directory;
    std::string name;
    std::uint64_t ref = 0;
};

struct Meta {
    std::string root;
    std::uint64_t generation;
    Checkpoint checkpoint{};
};

// One live Store per local database. Public calls are serialized.
class Store {
public:
    explicit Store(const std::string& db_utf8);
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    Meta meta() const;
    // The callback runs under the Store lock and must not reenter this object.
    void load(const std::function<void(Row)>& accept) const;
    // A default checkpoint clears any previous journal position.
    std::uint64_t replace(const std::string& root, std::uint64_t expected_generation,
                          std::span<const Row> rows, Checkpoint checkpoint = {});
    std::uint64_t apply(std::uint64_t expected_generation, std::span<const Row> upserts,
                        std::span<const std::uint64_t> removed, Checkpoint checkpoint = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace opens
