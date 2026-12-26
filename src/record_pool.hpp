// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstddef>
#include <cstring>
#include <memory>
#include <memory_resource>
#include <vector>

namespace opens::detail {

// Decode lanes have disjoint bump cursors. All slabs belong to a State,
// so after the join its single writer can reuse dead records from any lane.
class RecordPool final : public std::pmr::memory_resource {
    static constexpr std::size_t chunk=256*1024, largest=65536+64;
    std::vector<std::unique_ptr<std::byte[]>> slabs;
    std::size_t offset=chunk;
    // Lazily allocated for writers only. 8-byte size classes.
    using Lists=std::array<void*,largest/8+1>;
    std::unique_ptr<Lists> free_;
    void* do_allocate(std::size_t n,std::size_t align) override {
        if (!n || n>largest || align>8) throw std::bad_alloc();
        auto bucket=(n+7)/8;
        if (free_) {
            auto& head=(*free_)[bucket];
            if (auto p=head) {
                std::memcpy(&head,p,sizeof(head));
                return p;
            }
        }
        if (offset+bucket*8>chunk) {
            slabs.push_back(std::make_unique_for_overwrite<std::byte[]>(chunk));
            offset=0;
        }
        auto* p=slabs.back().get()+offset;
        offset+=bucket*8;
        return p;
    }
    void do_deallocate(void* p,std::size_t n,std::size_t) override { recycle(p,n); }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this==&other;
    }
public:
    void recycle(void* p,std::size_t n) {
        if (!free_) free_=std::make_unique<Lists>();
        auto& head=(*free_)[(n+7)/8];
        std::memcpy(p,&head,sizeof(head));
        head=p;
    }
};
} // namespace opens::detail
