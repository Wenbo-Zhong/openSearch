// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "store.hpp"
#include "binary_io.hpp"
#include "store_os.hpp"
#include "mapping.hpp"
#include <vector>

namespace opens {

// Engine serializes access. Only the writer sees these buffers and metadata.
// One stable lock per pathname; the data file may be atomically replaced.
class BinaryStore {
    using u64 = std::uint64_t;
    std::string path_;
    store_os::Lease lock_;
    Meta meta_{};
    std::unique_ptr<bio::Mapping> image_;
    std::unique_ptr<bio::Appender> writer_;
    bio::AppendTiming timing_{};
    std::size_t valid_ = 0, snapshot_ = 0, count_ = 0, frames_ = 0;
    std::uint32_t chain_ = 0;
    bool uncertain_ = false;
    void inspect();
public:
    using Emit = std::function<void(const Row&)>;
    using Source = std::function<void(const Emit&)>;
    // Each lane is single-writer, and every output position is unique.
    // An overwritten base row leaves a hole. Overlay rows follow the base.
    using IndexedEmit = std::function<void(unsigned,std::size_t,const Row&)>;
    static constexpr unsigned lanes=6;

    explicit BinaryStore(const std::string& path);
    const Meta& meta() const { return meta_; }
    // Upper bound covers inserts in all appended deltas, including a
    // single addition that would otherwise force two full vector copies.
    std::size_t reserve_count() const { return count_; }
    bool mapped() const { return image_!=nullptr; }
    bio::AppendTiming last_append() const { return timing_; }
    void load(const Emit& accept);
    void load_indexed(const IndexedEmit& accept,bool concurrent=true);

    // Source walks a complete, checked State in index order. Compaction
    // keeps the current logical generation, rebuild publishes the next one.
    u64 replace(const std::string& root, u64 expected, std::size_t count,
                const Source& source, Checkpoint checkpoint, bool compact = false);
    bool needs_compaction() const;
    u64 apply(u64 expected, std::span<const Row> rows,
              std::span<const u64> removed, Checkpoint checkpoint);
};

} // namespace opens
