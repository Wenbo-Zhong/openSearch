// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <string_view>
#include <type_traits>
#include <utility>

namespace opens {
// Non-owning, open-addressed table. Keys live on the records. The same
// structure supports unique child names and multiple hard links per FRN.
// Name tables usually point into just a few nearby pool slabs. Store aligned
// offsets from the first record, with zero reserved for an empty slot. Only
// the affected table expands to full pointers if its address span outgrows
// the window. The FRN index already has its own compressed representation.
template<class T, class Key, auto Extract, class Hash=std::hash<Key>,
         std::uint32_t Window=std::is_same_v<Key,std::string_view> ? UINT32_MAX : 0>
class PointerTable {
    using Word=std::uint32_t;
    using Address=std::uintptr_t;
    static_assert(sizeof(T*)==8 || sizeof(T*)==4);
    static constexpr Address wide=std::numeric_limits<Address>::max();
    static constexpr bool packed=Window && sizeof(T*)>sizeof(Word);
    // Avoid a separate heap allocation for folders with only a few children.
    // With up to four compressed slots this occupies the same space as a
    // vector on 64-bit platforms. A wide pointer uses two words as before.
    class Words {
        static constexpr std::size_t local=4;
        union Data {
            Word small[local]{};
            Word* large;
        } bytes;
        std::size_t n=0;
    public:
        Words()=default;
        explicit Words(std::size_t size) : n(size) {
            if (n>local) bytes.large=new Word[n]{};
        }
        ~Words() { if (n>local) delete[] bytes.large; }
        Words(const Words& other) : Words(other.n) {
            std::copy_n(other.data(),n,data());
        }
        Words(Words&& other) noexcept { swap(other); }
        Words& operator=(Words other) noexcept { swap(other); return *this; }
        void swap(Words& other) noexcept {
            std::swap(bytes,other.bytes);
            std::swap(n,other.n);
        }
        std::size_t size() const noexcept { return n; }
        const Word* data() const noexcept { return n>local ? bytes.large : bytes.small; }
        Word* data() noexcept { return n>local ? bytes.large : bytes.small; }
        Word operator[](std::size_t i) const noexcept { return data()[i]; }
        Word& operator[](std::size_t i) noexcept { return data()[i]; }
    } slots;
    std::size_t used=0;
    Address origin=packed ? 0 : wide;
    static constexpr unsigned width=sizeof(T*)/sizeof(Word);

    // Unsigned arithmetic wraps for addresses close to zero. Both the
    // encoder and decoder use the same units and untruncated arithmetic.
    static Address units(T* p) noexcept { return reinterpret_cast<Address>(p)/alignof(T); }
    T* get(std::size_t i) const noexcept {
        if constexpr (packed) if (origin!=wide) {
            auto w=slots[i];
            return w ? reinterpret_cast<T*>((origin+w)*alignof(T)) : nullptr;
        }
        T* p;
        std::memcpy(&p,slots.data()+width*i,sizeof p);
        return p;
    }
    void set(std::size_t i,T* p) noexcept {
        if constexpr (packed) if (origin!=wide) {
            slots[i]=p ? Word(units(p)-origin) : 0;
            return;
        }
        std::memcpy(slots.data()+width*i,&p,sizeof p);
    }
    // Keep hash positions stable, including the caller's temporary
    // bulk-insert tags. No record or parent address changes.
    void promote() {
        auto n=slots.size();
        Words expanded(n*width);
        for (std::size_t i=0;i<n;++i) {
            auto p=get(i);
            std::memcpy(expanded.data()+width*i,&p,sizeof p);
        }
        slots.swap(expanded);
        origin=wide;
    }
    void fit(T* item) {
        if constexpr (packed) if (origin!=wide) {
            if (!used) {
                auto center=units(item)-Window/2;
                // Keep the wide sentinel distinct from any active origin.
                origin=center==wide ? 0 : center;
            }
            auto w=units(item)-origin;
            if (!w || w>Window) promote();
        }
    }
    std::size_t home(Key key) const noexcept {return Hash{}(key)%slots_count();}
    std::size_t next(std::size_t i) const noexcept {return i+1==slots_count() ? 0 : i+1;}
    std::size_t distance(std::size_t start,std::size_t i) const noexcept {
        return i>=start ? i-start : i+slots_count()-start;
    }
    void place(T* item) {
        auto i=home(Extract(item));
        while (get(i)) i=next(i);
        set(i,item);
    }
public:
    void reserve(std::size_t count) {
        if (count*4<=slots_count()*3) return;
        auto n=std::max<std::size_t>(slots_count()*2,(count*4+2)/3);
        PointerTable grown;
        grown.origin=origin;
        grown.slots=Words(n*(origin==wide ? width : 1));
        for (std::size_t i=0;i<slots_count();++i) if (auto p=get(i)) grown.place(p);
        slots.swap(grown.slots);
    }
    bool insert(T* item,bool unique) {
        reserve(used+1);
        Key key=Extract(item);
        auto i=home(key);
        while (auto p=get(i)) {
            if (unique && Extract(p)==key) return false;
            i=next(i);
        }
        fit(item);
        set(i,item);
        ++used;
        return true;
    }
    // For initial construction only. Reserve the full final count first.
    // Temporary hash bytes avoid fetching a random filename on most probes.
    // Equal hashes must still pass the exact, case-sensitive key check.
    std::size_t slots_count() const noexcept {return origin==wide ? slots.size()/width : slots.size();}
    bool bulk_insert(T* item, unsigned char* tags) {
        const auto n=slots_count();
        if (used+1>=n) return false;
        const auto key=Extract(item);
        const auto hash=Hash{}(key);
        const auto tag=static_cast<unsigned char>(hash>>24);
        auto i=hash%n;
        fit(item);
        if (packed && origin!=wide) {
            while (slots[i]) {
                if (tags[i]==tag && Extract(get(i))==key) return false;
                if (++i==n) i=0;
            }
        } else {
            while (auto p=get(i)) {
                if (tags[i]==tag && Extract(p)==key) return false;
                if (++i==n) i=0;
            }
        }
        tags[i]=tag;
        set(i,item);
        ++used;
        return true;
    }
    T* find(Key key) const noexcept {
        if (used)
            for (auto i=home(key);;i=next(i)) {
                auto p=get(i);
                if (!p || Extract(p)==key) return p;
            }
        return nullptr;
    }
    template<class Fn> void matches(Key key,Fn callback) const {
        if (used)
            for (auto i=home(key);;i=next(i)) {
                auto p=get(i);
                if (!p) break;
                if (Extract(p)==key) callback(p);
            }
    }
    bool erase(T* item) noexcept {
        if (!used) return false;
        auto hole=home(Extract(item));
        while (get(hole)!=item) {
            if (!get(hole)) return false;
            hole=next(hole);
        }
        // Repair the probe chain, including clusters wrapping past the end.
        for (auto j=next(hole);;j=next(j)) {
            auto p=get(j);
            if (!p) break;
            auto base=home(Extract(p));
            if (distance(base,hole)<distance(base,j)) {
                set(hole,p);
                hole=j;
            }
        }
        set(hole,nullptr);
        --used;
        return true;
    }
    bool empty() const noexcept {return used==0;}
    std::size_t size() const noexcept {return used;}
    std::size_t slot_bytes() const noexcept {return slots.size()*sizeof(Word);}
    template<class Fn> void each(Fn fn) const {
        for (std::size_t i=0;i<slots_count();++i) if (auto p=get(i)) fn(p);
    }
};
} // namespace opens
