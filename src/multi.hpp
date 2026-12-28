// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "engine.hpp"

namespace opens {
class MultiSession {
    friend class MultiIndex;
    struct Data;
    std::shared_ptr<const Data> data;
    explicit MultiSession(std::shared_ptr<const Data> snapshot);
public:
    Id total() const noexcept;
    // Monotonic within one fixed set of sources. Not a cross-index identifier.
    Id generation() const noexcept;
};

// Non-owning, immutable membership. Engines must outlive the MultiIndex.
// Results are grouped in source order, in native name order within each group.
// Reconstruct the index when a volume is added or removed.
class MultiIndex {
    std::shared_ptr<const std::vector<Engine*>> sources;
    void validate(const MultiSession&, std::stop_token) const;
public:
    // Input roots must be canonical and disjoint.
    explicit MultiIndex(std::vector<Engine*> engines);
    MultiSession search(std::string_view expression, std::stop_token stop = {},
                        const DirectoryFilter& filter = {}) const;
    Result page(const MultiSession&, std::size_t offset, std::size_t limit,
                std::stop_token stop = {}) const;
    std::optional<std::size_t> position(const MultiSession&, std::string_view full_path,
                                        std::stop_token stop = {}) const;
    bool current(const MultiSession&) const;
};
} // namespace opens
