// SPDX-License-Identifier: GPL-3.0-or-later
#include "ref_index.hpp"

#include <array>
#include <cassert>
#include <limits>
#include <random>
#include <unordered_set>

namespace {
using Id=std::uint64_t;
struct alignas(8) Item { Id ref; };
Id key(Item* p) noexcept { return p->ref; }
constexpr Id mask=(Id{1}<<48)-1;
constexpr std::size_t page_bytes=65536;
constexpr std::size_t stride=page_bytes/sizeof(Item);
static_assert(sizeof(Item)==8);

// Force clusters through the end of every power-of-two slot array.
struct Collide {
    std::size_t operator()(Id ref) const noexcept {
        return std::numeric_limits<std::size_t>::max()-((ref^(ref>>48))%5);
    }
};
using Compact=opens::RefIndex<Item,key,Collide>;
using Sparse=opens::RefIndex<Item,key,Collide,2>;

template<class Index>
void expect(const Index& index,Id ref,std::unordered_set<Item*> wanted) {
    index.matches(ref,[&](Item* p) {
        // Each alias must occur exactly once, and full FRNs must match.
        assert(wanted.erase(p)==1);
        assert(p->ref==ref);
    });
    assert(wanted.empty());
}

void promotion() {
    // Pick an actual page boundary inside the vector, independent of how
    // malloc aligns its allocations. Exercise both extreme 13-bit offsets.
    std::vector<Item> storage(4*stride);
    auto offset=reinterpret_cast<std::uintptr_t>(storage.data())%page_bytes;
    auto p=storage.data()+(page_bytes-offset)%page_bytes/sizeof(Item);
    auto a=p,b=p+stride-1,c=p+stride,d=p+2*stride-1,e=p+2*stride;
    const Id high=~Id(0);
    const Id reused=(Id(2)<<48)|mask;
    a->ref=b->ref=c->ref=e->ref=high;
    d->ref=reused;
    Sparse index;
    assert(index.compact() && index.page_count()==0 && !index.erase(a));
    expect(index,high,{});
    index.insert(a);
    index.insert(b);
    assert(index.compact() && index.page_count()==1);
    index.insert(c);
    index.insert(d);
    assert(index.compact() && index.page_count()==2);
    expect(index,high,{a,b,c});
    expect(index,reused,{d});
    assert(index.erase(b) && !index.erase(b));
    index.insert(b); // Return to an already-encoded page, no promotion.
    assert(index.compact() && index.page_count()==2);
    index.insert(e);
    assert(!index.compact() && index.page_count()==0);
    expect(index,high,{a,b,c,e});
    assert(index.erase(c) && !index.erase(c));
    index.reserve(4096);
    expect(index,high,{a,b,e});
    expect(index,reused,{d});
    c->ref=reused;
    index.insert(c);
    expect(index,reused,{c,d});
    for (auto ptr:{d,a,c,b,e}) assert(index.erase(ptr));
    expect(index,high,{});
    expect(index,reused,{});
}

void churn() {
    std::mt19937 rng(20261226);
    std::array<Item,257> data{};
    std::array<Id,32> keys{};
    for (std::size_t i=0;i<keys.size();++i)
        keys[i]=((0xfff0+Id(i/4))<<48)|(mask-i%4);
    std::unordered_set<Item*> alive;
    Compact index;
    auto compare=[&](Id id) {
        std::unordered_set<Item*> found;
        for (auto p:alive) if (p->ref==id) found.insert(p);
        expect(index,id,std::move(found));
    };
    for (unsigned i=0;i<30000;++i) {
        auto p=&data[rng()%data.size()];
        if (alive.erase(p)) {
            assert(index.erase(p) && !index.erase(p));
        } else {
            p->ref=keys[rng()%keys.size()];
            alive.insert(p);
            index.insert(p);
        }
        if (i==15000) index.reserve(1024);
        compare(p->ref);
        compare(keys[rng()%keys.size()]);
        if (i%1000==0) for (auto id:keys) compare(id);
    }
    for (auto p:alive) assert(index.erase(p));
    for (auto id:keys) expect(index,id,{});
    assert(index.compact());
}

void density() {
    using Hash=std::hash<Id>;
    opens::RefIndex<Item,key,Hash> narrow;
    opens::PointerTable<Item,Id,key,Hash> wide;
    std::vector<Item> data(131072);
    narrow.reserve(data.size());
    wide.reserve(data.size());
    Id ref=(Id(0xfedc)<<48)+1;
    for (auto& item:data) {
        item.ref=ref++;
        narrow.insert(&item);
        assert(wide.insert(&item,false));
    }
    auto page=[](Item* p){return reinterpret_cast<std::uintptr_t>(p)/page_bytes;};
    assert(narrow.compact());
    assert(narrow.page_count()==page(&data.back())-page(&data.front())+1);
    // Compare like-for-like hash slot storage, excluding the page directory.
    assert(narrow.slot_bytes()>0);
    assert(narrow.slot_bytes()*sizeof(Item*)==wide.slot_bytes()*sizeof(std::uint32_t));
    for (auto& item:data) {
        unsigned seen=0;
        narrow.matches(item.ref,[&](Item* hit){assert(hit==&item); ++seen;});
        assert(seen==1);
    }
}
} // namespace

int main() {
    promotion();
    churn();
    density();
}
