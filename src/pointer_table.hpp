// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstddef>
#include <functional>
#include <vector>

namespace opens {
// Non-owning, open-addressed table. Keys live on the records. The same
// structure supports unique child names and multiple hard links per FRN.
template<class T, class Key, auto Extract, class Hash=std::hash<Key>>
class PointerTable {
    std::vector<T*> slots;
    std::size_t used=0;
    std::size_t home(Key key) const noexcept {return Hash{}(key)%slots.size();}
    std::size_t next(std::size_t i) const noexcept {return i+1==slots.size() ? 0 : i+1;}
    std::size_t distance(std::size_t start,std::size_t i) const noexcept {
        return i>=start ? i-start : i+slots.size()-start;
    }
    void place(T* item) {
        auto i=home(Extract(item));
        while (slots[i]) i=next(i);
        slots[i]=item;
    }
public:
    void reserve(std::size_t count) {
        if (count*4<=slots.size()*3) return;
        auto n=std::max<std::size_t>({8,slots.size()*2,(count*4+2)/3});
        auto old=std::move(slots);
        slots.assign(n,nullptr);
        for (auto p : old) if (p) place(p);
    }
    bool insert(T* item,bool unique) {
        reserve(used+1);
        Key key=Extract(item);
        auto i=home(key);
        while (slots[i]) {
            if (unique && Extract(slots[i])==key) return false;
            i=next(i);
        }
        slots[i]=item;
        ++used;
        return true;
    }
    // For initial construction only. Reserve the full final count first.
    // Temporary hash bytes avoid fetching a random filename on most probes.
    // Equal hashes must still pass the exact, case-sensitive key check.
    std::size_t slots_count() const noexcept {return slots.size();}
    bool bulk_insert(T* item, unsigned char* tags) {
        if (used+1>=slots.size()) return false;
        const auto key=Extract(item);
        auto hash=Hash{}(key);
        auto tag=static_cast<unsigned char>(hash>>24);
        auto i=hash%slots.size();
        while (slots[i]) {
            if (tags[i]==tag && Extract(slots[i])==key) return false;
            i=next(i);
        }
        tags[i]=tag;
        slots[i]=item;
        ++used;
        return true;
    }
    T* find(Key key) const noexcept {
        if (used)
            for (auto i=home(key);slots[i];i=next(i))
                if (Extract(slots[i])==key) return slots[i];
        return nullptr;
    }
    template<class Fn> void matches(Key key,Fn callback) const {
        if (used)
            for (auto i=home(key);slots[i];i=next(i))
                if (Extract(slots[i])==key) callback(slots[i]);
    }
    bool erase(T* item) noexcept {
        if (!used) return false;
        auto hole=home(Extract(item));
        while (slots[hole]!=item) {
            if (!slots[hole]) return false;
            hole=next(hole);
        }
        // Repair the probe chain, including clusters wrapping past the end.
        for (auto j=next(hole);slots[j];j=next(j)) {
            auto base=home(Extract(slots[j]));
            if (distance(base,hole)<distance(base,j)) {
                slots[hole]=slots[j];
                hole=j;
            }
        }
        slots[hole]=nullptr;
        --used;
        return true;
    }
    bool empty() const noexcept {return used==0;}
    std::size_t size() const noexcept {return used;}
    std::size_t slot_bytes() const noexcept {return slots.capacity()*sizeof(T*);}
    template<class Fn> void each(Fn fn) const {
        for (auto p : slots) if (p) fn(p);
    }
};
} // namespace opens
