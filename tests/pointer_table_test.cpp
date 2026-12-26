// SPDX-License-Identifier: GPL-3.0-or-later
#include "pointer_table.hpp"
#include <array>
#include <cassert>
#include <random>
#include <unordered_set>

namespace {
struct Item { unsigned key; };
unsigned key(Item* p) { return p->key; }
struct Collisions {
    std::size_t operator()(unsigned n) const noexcept {return n%5+6;}
};
}

int main() {
    opens::PointerTable<Item,unsigned,key,Collisions> aliases;
    opens::PointerTable<Item,unsigned,key,Collisions> unique;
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
