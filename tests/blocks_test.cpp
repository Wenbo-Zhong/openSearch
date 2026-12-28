// SPDX-License-Identifier: GPL-3.0-or-later
#include "blocks.hpp"

#include <algorithm>
#include <functional>
#include <iostream>
#include <numeric>
#include <random>
#include <set>
#include <stdexcept>
#include <vector>

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("Blocks test failed");
}

template<class F>
void out_of_bounds(F action) {
    try { action(); }
    catch (const std::out_of_range&) { return; }
    throw std::runtime_error("missing range check");
}

template<class T, class Less>
void compare(const opens::Blocks<T, Less>& index, const std::set<T, Less>& ref) {
    index.validate();
    check(index.size() == ref.size());
    auto it = ref.begin();
    std::size_t rank = 0;
    for (std::size_t i = 0; i < index.block_count(); ++i) {
        const auto span = index.block(i);
        check(!span.empty() && span.size() <= 512);
        for (const auto& item : span) {
            check(it != ref.end() && item == *it && index.at(rank) == *it);
            const auto pos = index.position(item);
            check(pos && pos->block == i && pos->rank == rank && span[pos->slot] == item);
            ++it;
            ++rank;
        }
    }
    check(it == ref.end() && rank == index.size());
    out_of_bounds([&] { (void)index.at(index.size()); });
    out_of_bounds([&] { (void)index.block(index.block_count()); });
}

using Index = opens::Blocks<int, std::less<int>>;

void boundaries() {
    Index x(std::less<int>{});
    compare(x, std::set<int>{});
    check(!x.erase(0) && !x.position(0));
    x.build({0, 2});
    check(!x.position(-1) && !x.position(1) && !x.position(3));
    for (int n : {1, 127, 128, 448, 449, 479, 480, 481, 511, 512, 513, 896, 897, 960, 961, 24575, 0}) {
        std::vector<int> values(n);
        std::iota(values.rbegin(), values.rend(), 0);
        const std::set<int> ref(values.begin(), values.end());
        values.insert(values.end(), ref.begin(), ref.end());
        x.build(std::move(values));
        compare(x, ref);
    }

    // Exercise every insertion gap of a full page, including both ends.
    for (int j = 0; j <= 512; ++j) {
        x.build({});
        for (int i = 0; i < 512; ++i) check(x.insert(i * 2));
        check(x.block_count() == 1);
        check(x.insert(j * 2 - 1));
        check(x.block_count() == 2 && x.at(j) == j * 2 - 1);
        x.validate();
    }
}

void restore_overlay() {
    Index x(std::less<int>{});
    check(x.try_restore({}));
    std::vector<int> input(448 * 11);
    for (int i = 0; i < int(input.size()); ++i) input[i] = 2 * i;
    check(x.try_restore(input));
    compare(x, std::set<int>(input.begin(), input.end()));

    // Concentrate most inserts into the first page to force a page split.
    for (int i = 1; i <= 155; ++i) input.push_back(-i);
    input.push_back(117);
    input.push_back(20000);
    x.build({-999});
    check(!x.try_sorted(input));
    for (int repeated : {input[101], -71}) {
        auto duplicate = input;
        duplicate.at(input.size()-1) = repeated;
        check(!x.try_restore(duplicate));
        compare(x, std::set<int>{-999});
    }
    auto original = input;
    check(x.try_restore(input) && input == original);
    const std::set<int> expected(input.begin(), input.end());
    compare(x, expected);

    // Early disorder and long overlays must leave the previous index alone.
    std::swap(input[0], input[1]);
    check(!x.try_restore(input));
    compare(x, expected);
    x.build(input);
    compare(x, expected);
    std::vector<int> large(4097 * 32);
    std::iota(large.begin(), large.end(), 0);
    std::reverse(large.end() - 4098, large.end());
    check(!x.try_restore(large));
    compare(x, expected);
}

void skewed_edits() {
    for (int direction : {-1, 1}) {
        Index x(std::less<int>{});
        std::set<int> ref;
        for (int i = 0; i < 8192; ++i) {
            const int v = direction * i;
            check(x.insert(v) == ref.insert(v).second);
            if (i % 257 == 0) compare(x, ref);
        }
        for (int i = 0; i < 8192; ++i) {
            const int v = direction * (i % 2 ? 8191 - i / 2 : i / 2);
            check(x.erase(v) == (ref.erase(v) > 0));
            if (i % 251 == 0) compare(x, ref);
        }
        compare(x, ref);
    }
}

void redistribution() {
    for (int sign : {-1, 1}) {
        Index x(std::less<int>{});
        std::vector<int> keys(896);
        std::iota(keys.begin(), keys.end(), 0);
        std::set<int> ref(keys.begin(), keys.end());
        x.build(std::move(keys));
        check(x.block_count() == 2 && x.block(0).size() == 448);
        for (int i = 1; i <= 65; ++i) {
            const auto k = sign < 0 ? -i : 895 + i;
            check(x.insert(k) == ref.insert(k).second);
        }
        compare(x, ref);
        check(x.block_count() == 2 && x.block(0).size() == 480 && x.block(1).size() == 481);
        // Keep the other page hot: the first underflow redistributes, the second merges.
        while (ref.size() > 608) {
            const auto k = *ref.begin();
            check(x.erase(k));
            ref.erase(k);
        }
        compare(x, ref);
        check(x.block_count() == 2 && x.block(0).size() == 304);
        while (ref.size() > 304) {
            const auto k = *ref.rbegin();
            check(x.erase(k));
            ref.erase(k);
        }
        compare(x, ref);
        check(x.block_count() == 1);
    }
}

void random_edits() {
    std::mt19937 rng(41723);
    std::vector<int> values(30000);
    for (int& v : values) v = static_cast<int>(rng() % 50000);
    std::set<int, std::greater<int>> ref(values.begin(), values.end());
    opens::Blocks<int, std::greater<int>> x(std::greater<int>{});
    x.build(std::move(values));
    compare(x, ref);
    for (int i = 0; i < 120000; ++i) {
        const int key = static_cast<int>(rng() % (i % 3 == 0 ? 2500 : 50000));
        if (rng() & 1) check(x.insert(key) == ref.insert(key).second);
        else check(x.erase(key) == (ref.erase(key) > 0));
        if (i % 401 == 0) compare(x, ref);
    }
    compare(x, ref);
}

void pointer_index() {
    struct Record { int id; };
    const auto less = [](const Record* a, const Record* b) { return a->id < b->id; };
    std::vector<Record> records(4096);
    std::vector<const Record*> pointers;
    for (int i = 0; i < 4096; ++i) {
        records[i].id = (i * 37) % 4096;
        pointers.push_back(&records[i]);
    }
    std::set<const Record*, decltype(less)> ref(pointers.begin(), pointers.end(), less);
    opens::Blocks<const Record*, decltype(less)> index(less);
    index.build(pointers);
    compare(index, ref);
    std::sort(pointers.begin(), pointers.end(), less);
    std::reverse(pointers.end() - 64, pointers.end());
    check(index.try_restore(pointers));
    compare(index, ref);
    Record duplicate{12};
    pointers.back() = &duplicate;
    check(!index.try_restore(pointers));
    compare(index, ref);
    for (int i = 0; i < 4096; ++i) {
        Record probe{i};
        check(!index.insert(&probe));
        check(index.erase(&probe) == (ref.erase(&probe) > 0));
        check(!index.erase(&probe));
        if (i % 127 == 0) compare(index, ref);
    }
    compare(index, ref);
}
} // namespace

int main() {
    boundaries();
    restore_overlay();
    skewed_edits();
    redistribution();
    random_edits();
    pointer_index();
    std::cout << "Blocks passed: 513 split positions, skewed edits, 120000 random edits, pointer keys\n";
}
