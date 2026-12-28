// SPDX-License-Identifier: GPL-3.0-or-later
#include "pointer_table.hpp"
#include <array>
#include <cassert>
#include <random>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace {
struct Item { unsigned key; };
unsigned key(Item* p) { return p->key; }
struct Collisions {
    std::size_t operator()(unsigned n) const noexcept {return n%5+6;}
};

// One unit of aligned storage per record, so a tiny offset window hits
// both exact boundaries and the zero token reserved for a missing slot.
struct alignas(8) Child { char name[8]; };
static_assert(sizeof(Child)==alignof(Child));
std::string_view leaf(Child* p) { return p->name; }
struct Wrap {
    std::size_t operator()(std::string_view) const noexcept { return 7; }
};

void inline_growth() {
    std::array<Child,10> records{};
    for (unsigned i=0;i<records.size();++i) records[i].name[0]=char('a'+i);
    opens::PointerTable<Child,std::string_view,leaf,Wrap,7> names;
    names.reserve(3);
    assert(names.slots_count()==4);
    std::array<unsigned char,4> tags{};
    assert(names.bulk_insert(&records[4],tags.data()));
    assert(names.bulk_insert(&records[5],tags.data()));
    auto small=names;
    // Promote the inline table to pointers while preserving bulk tags.
    assert(names.bulk_insert(&records[0],tags.data()));
    assert(!small.find(leaf(&records[0])));
    auto grown=names;
    assert(grown.insert(&records[6],true) && grown.slots_count()>4);
    assert(!names.find(leaf(&records[6])));
    names=small;
    small=std::move(grown);
    assert(small.size()==4 && names.size()==2);
    for (auto n:{4,0,6,5}) assert(small.erase(&records[n]));
    assert(small.empty());
    assert(names.find(leaf(&records[5]))==&records[5]);
}

void packed_children() {
    std::array<Child,10> children{};
    for (unsigned i=0;i<children.size();++i) children[i].name[0]=char('a'+i);
    for (int outside : {1,9}) {
        opens::PointerTable<Child,std::string_view,leaf,Wrap,7> names;
        names.reserve(6);
        std::vector<unsigned char> tags(names.slots_count());
        for (int i : {4,2,8})
            assert(names.bulk_insert(&children[i],tags.data()));
        if constexpr (sizeof(Child*)==8)
            assert(names.slot_bytes()==tags.size()*sizeof(std::uint32_t));
        assert(names.bulk_insert(&children[outside],tags.data()));
        assert(names.slots_count()==tags.size());
        assert(names.slot_bytes()>=tags.size()*sizeof(Child*));
        assert(!names.bulk_insert(&children[2],tags.data()));
        assert(names.erase(&children[4]) && !names.find(leaf(&children[4])));
        for (int i : {2,8,outside})
            assert(names.find(leaf(&children[i]))==&children[i]);
        names.reserve(200);
        for (int i : {2,8,outside}) assert(names.erase(&children[i]));
        assert(names.empty());
    }
}

template<std::uint32_t Window>
void churn() {
    opens::PointerTable<Item,unsigned,key,Collisions,Window> aliases;
    opens::PointerTable<Item,unsigned,key,Collisions,Window> unique;
    std::array<Item,128> data{};
    std::mt19937 rng(9134);
    std::unordered_set<Item*> seen;
    for (auto& p : data) p.key=rng()%48;
    for (int i=0;i<60000;++i) {
        auto* ptr=&data[rng()%data.size()];
        if (seen.erase(ptr)) {
            assert(aliases.erase(ptr) && !aliases.erase(ptr));
        } else {
            seen.insert(ptr);
            assert(aliases.insert(ptr,false));
        }
        auto k=rng()%48;
        std::unordered_set<Item*> subset;
        for (auto* p : seen) if (p->key==k) subset.insert(p);
        assert(aliases.size()==seen.size());
        assert((aliases.find(k)!=nullptr)==!subset.empty());
        aliases.matches(k,[&](Item* p) { assert(subset.erase(p)==1); });
        assert(subset.empty());
        if (auto* old=unique.find(ptr->key)) {
            assert(!unique.insert(ptr,true));
            assert(unique.erase(old));
        } else assert(unique.insert(ptr,true));
        if (i%100==0) {
            auto copy=seen;
            aliases.each([&](Item* p){assert(copy.erase(p)==1);});
            assert(copy.empty());
        }
    }
}
}

int main() {
    inline_growth();
    packed_children();
    churn<0>();
    churn<UINT32_MAX>();
    churn<17>();
}
