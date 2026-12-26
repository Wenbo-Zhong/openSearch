// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "pointer_table.hpp"
#include <cstdint>
#include <memory>
#include <unordered_map>

namespace opens {

// Compress pointers, never NTFS FRNs. A token maps an aligned live record
// to a 64 KiB virtual-address region and its 8-byte offset within the region.
// A single FRN may still resolve to multiple records (hard links).
template<class T, auto Reference, class Hash, std::size_t MaxPages=(1u<<19)-1>
class RefIndex {
    using Id=std::uint64_t;
    using Word=std::uint32_t;
    using Addr=std::uintptr_t;
    using Wide=PointerTable<T,Id,Reference,Hash>;
    static_assert(alignof(T)>=8 && MaxPages < (1u<<19));
    std::vector<Word> slots;
    std::vector<Addr> pages{0};
    std::unordered_map<Addr,Word> region;
    std::unique_ptr<Wide> wide;
    Word recent=0;
    std::size_t used=0;

    T* decode(Word token) const noexcept {
        return reinterpret_cast<T*>(pages[token>>13] | (Addr(token&8191)<<3));
    }
    Word encode(T* record) {
        auto addr=reinterpret_cast<Addr>(record);
        auto base=addr&~Addr(65535);
        if (pages[recent]!=base || !recent) {
            auto it=region.find(base);
            if (it==region.end()) {
                if (pages.size()>MaxPages) return 0;
                recent=static_cast<Word>(pages.size());
                pages.push_back(base);
                region.emplace(base,recent);
            } else recent=it->second;
        }
        return (recent<<13)|Word((addr&65535)>>3);
    }
    std::size_t home(Id key) const noexcept {return Hash{}(key)%slots.size();}
    std::size_t next(std::size_t i) const noexcept {return ++i==slots.size()?0:i;}
    std::size_t distance(std::size_t a,std::size_t b) const noexcept {
        return b>=a?b-a:b+slots.size()-a;
    }
    void place(Word token,Id key) {
        auto i=home(key);
        while (slots[i]) i=next(i);
        slots[i]=token;
    }
    // Extremely sparse allocations or large resident indexes can exceed
    // the page-ID range. Preserve every alias using the ordinary wide table.
    void promote() {
        auto larger=std::make_unique<Wide>();
        larger->reserve(used+1);
        for (auto token:slots) if (token) larger->insert(decode(token),false);
        wide=std::move(larger);
        std::vector<Word>().swap(slots);
        std::vector<Addr>().swap(pages);
        decltype(region)().swap(region);
    }
public:
    void reserve(std::size_t n) {
        if (wide) {wide->reserve(n);return;}
        if (n*4<=slots.size()*3) return;
        auto size=std::max<std::size_t>({8,slots.size()*2,(n*4+2)/3});
        auto old=std::move(slots);
        slots.assign(size,0);
        for (auto v:old) if (v) place(v,Reference(decode(v)));
    }
    void insert(T* r) { insert(r,Reference(r)); }
    void prefetch(Id key) const noexcept {
#if defined(__GNUC__) || defined(__clang__)
        if (!slots.empty()) __builtin_prefetch(slots.data()+home(key),1,1);
#else
        (void)key;
#endif
    }
    // The restore worker already has the original FRN next to its parent
    // ID. Avoid reading a record cache line being updated by another lane.
    void insert(T* r,Id key) {
        if (!wide) {
            if (auto token=encode(r)) {
                reserve(used+1);
                place(token,key);
                ++used;
                return;
            }
            promote();
        }
        wide->insert(r,false);
    }
    bool erase(T* r) noexcept {
        if (wide) return wide->erase(r);
        if (!used) return false;
        auto hole=home(Reference(r));
        while (slots[hole] && decode(slots[hole])!=r) hole=next(hole);
        if (!slots[hole]) return false;
        for (auto i=next(hole);slots[i];i=next(i)) {
            auto b=home(Reference(decode(slots[i])));
            if (distance(b,hole)<distance(b,i)) {
                slots[hole]=slots[i];
                hole=i;
            }
        }
        slots[hole]=0;
        --used;
        return true;
    }
    template<class F> void matches(Id key,F fn) const {
        if (wide) return wide->matches(key,fn);
        if (used) for (auto i=home(key);slots[i];i=next(i)) {
            auto p=decode(slots[i]);
            if (Reference(p)==key) fn(p);
        }
    }
    // Comparable allocation metric: hash slots only; excludes page directory.
    std::size_t slot_bytes() const {
        return wide ? wide->slot_bytes() : slots.capacity()*sizeof(Word);
    }
    std::size_t page_count() const {return pages.empty()?0:pages.size()-1;}
    bool compact() const {return !wide;}
};
} // namespace opens
