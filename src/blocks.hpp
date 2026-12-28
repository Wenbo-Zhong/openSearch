// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace opens {

// Sorted, unique values. For a pointer index the caller owns all pointees.
// Readers must drop spans before the caller allows any mutation.
template<class T, class Less>
class Blocks {
    using Row = std::vector<T>;
    static constexpr std::size_t capacity = 512;
    // Leave 32 slots of headroom for edits in each freshly restored page.
    static constexpr std::size_t initial = capacity - 32;
    static constexpr std::size_t sparse = capacity / 4;
    static constexpr std::size_t merge_limit = capacity * 3 / 4;

    struct Page {
        Row row;
        std::size_t sum = 0;  // Fenwick partial count, indexed by page number + 1.
        Page() { row.reserve(capacity); }
    };

    Less less_;
    std::vector<Page> pages_;
    std::size_t size_ = 0;

    static std::size_t lowbit(std::size_t x) { return x & (0 - x); }

    std::size_t sorted_prefix(std::span<const T> items) const {
        for (std::size_t i = 1; i < items.size(); ++i)
            if (!less_(items[i - 1], items[i])) return i;
        return items.size();
    }

    void rebuild_counts() {
        for (auto& page : pages_) page.sum = page.row.size();
        for (std::size_t i = 1; i <= pages_.size(); ++i) {
            const auto parent = i + lowbit(i);
            if (parent <= pages_.size()) pages_[parent - 1].sum += pages_[i - 1].sum;
        }
    }

    void recount(std::size_t page, std::size_t before) {
        const auto after = pages_[page].row.size();
        if (after == before) return;
        for (auto i = page + 1; i <= pages_.size(); i += lowbit(i)) {
            auto& count = pages_[i - 1].sum;
            count = count - before + after;
        }
    }

    // First page whose last key is >= key. End-of-index belongs to the last page.
    std::pair<std::size_t, std::size_t> locate(const T& key) const {
        auto it = std::lower_bound(pages_.begin(), pages_.end(), key,
            [this](const Page& p, const T& k) { return less_(p.row.back(), k); });
        if (it == pages_.end()) --it;
        const auto& row = it->row;
        const auto pos = std::lower_bound(row.begin(), row.end(), key, less_);
        return {it - pages_.begin(), pos - row.begin()};
    }

    // Select a pair containing page i, preferring the neighbor with more slack.
    std::size_t pair_start(std::size_t i) const {
        if (i == 0) return 0;
        if (i + 1 == pages_.size()) return i - 1;
        return pages_[i - 1].row.size() <= pages_[i + 1].row.size() ? i - 1 : i;
    }

    // Move just the boundary range. The concatenation stays in the same order.
    static void partition(Row& left, Row& right, std::size_t target) {
        if (left.size() > target) {
            auto first = left.begin() + target;
            right.insert(right.begin(), std::make_move_iterator(first),
                         std::make_move_iterator(left.end()));
            left.erase(first, left.end());
        } else if (left.size() < target) {
            auto last = right.begin() + (target - left.size());
            left.insert(left.end(), std::make_move_iterator(right.begin()),
                        std::make_move_iterator(last));
            right.erase(right.begin(), last);
        }
    }

    void insert_full(std::size_t i, std::size_t pos, T value) {
        auto k = pair_start(i);
        const bool split = pages_.size() == 1 ||
            (pages_[k].row.size() == capacity && pages_[k + 1].row.size() == capacity);
        if (split) {
            k = i;
            pages_.insert(pages_.begin() + k + 1, Page{});
        }
        auto& left = pages_[k].row;
        auto& right = pages_[k + 1].row;
        const auto l = left.size(), r = right.size();
        const auto offset = pos + (k == i ? 0 : l);
        const auto left_after = (l + r + 1) / 2;
        const bool on_left = offset < left_after;
        // Leave a slot for the new key on the correct side. Never use a 513th slot.
        partition(left, right, left_after - (on_left ? 1 : 0));
        auto& dst = on_left ? left : right;
        dst.insert(dst.begin() + (on_left ? offset : offset - left_after), std::move(value));
        if (split) rebuild_counts();
        else {
            recount(k, l);
            recount(k + 1, r);
        }
    }

public:
    static constexpr std::size_t block_capacity = capacity;
    explicit Blocks(Less less) : less_(std::move(less)) {}

    void build(std::vector<T> items) {
        // A restored snapshot is already ordered, except for the overlay of
        // changed names. Check ordering again in case Unicode rules changed.
        auto split = std::is_sorted_until(items.begin(),items.end(),less_);
        if (split != items.end()) {
            if (split - items.begin() > static_cast<std::ptrdiff_t>(items.size()/2)) {
                std::sort(split,items.end(),less_);
                std::inplace_merge(items.begin(),split,items.end(),less_);
            } else std::sort(items.begin(),items.end(),less_);
        }
        auto end = std::unique(items.begin(), items.end(), [this](const T& a, const T& b) {
            return !less_(a, b) && !less_(b, a);
        });
        items.erase(end, items.end());
        assign(std::make_move_iterator(items.begin()),items.size());
    }

    // Rehydrate directly from an immutable array. Concurrent users of the
    // input can still link parent pointers and build the FRN index.
    bool try_sorted(std::span<const T> items) {
        if (sorted_prefix(items) != items.size()) return false;
        assign(items.begin(),items.size());
        return true;
    }

    // A small delta overlay can be inserted into the already sorted snapshot
    // while other workers still read the original array. Bound the number of
    // inserts and use the caller's full sort for larger order changes.
    bool try_restore(std::span<const T> items) {
        const auto prefix = sorted_prefix(items);
        const auto tail = items.size() - prefix;
        if (!tail) {
            assign(items.begin(), items.size());
            return true;
        }
        if (tail > 4096 || tail > items.size() / 32) return false;

        // A duplicate anywhere in the tail must leave the old index intact.
        Blocks next(less_);
        next.assign(items.begin(), prefix);
        for (const auto& item : items.subspan(prefix))
            if (!next.insert(item)) return false;
        pages_.swap(next.pages_);
        size_ = next.size_;
        return true;
    }

private:
    template<class Iterator>
    void assign(Iterator start, std::size_t n) {
        const auto count = n / initial + (n % initial != 0);
        std::vector<Page> next(count);
        for (std::size_t i = 0; i < count; ++i) {
            const auto length = n / count + (i < n % count);
            auto& row = next[i].row;
            row.insert(row.end(), start, start + length);
            start += length;
        }
        pages_.swap(next);
        size_ = n;
        rebuild_counts();
    }

public:
    bool insert(T value) {
        if (pages_.empty()) {
            Page first;
            first.row.push_back(std::move(value));
            first.sum = 1;
            pages_.push_back(std::move(first));
        } else {
            auto [i, pos] = locate(value);
            auto& row = pages_[i].row;
            if (pos < row.size() && !less_(value, row[pos])) return false;
            if (pos == 0 && i > 0 && pages_[i - 1].row.size() < capacity) {
                auto& prev = pages_[i - 1].row;
                prev.push_back(std::move(value));
                recount(i - 1, prev.size() - 1);
            } else if (row.size() < capacity) {
                row.insert(row.begin() + pos, std::move(value));
                recount(i, row.size() - 1);
            } else {
                insert_full(i, pos, std::move(value));
            }
        }
        ++size_;
        return true;
    }

    bool erase(T key) {
        if (pages_.empty()) return false;
        auto [i, pos] = locate(key);
        auto& row = pages_[i].row;
        if (pos == row.size() || less_(key, row[pos])) return false;
        row.erase(row.begin() + pos);
        --size_;
        if (size_ == 0) {
            pages_.clear();
        } else if (pages_.size() == 1 || row.size() >= sparse) {
            recount(i, row.size() + 1);
        } else {
            const auto k = pair_start(i);
            auto& left = pages_[k].row;
            auto& right = pages_[k + 1].row;
            const auto l = left.size(), r = right.size();
            if (l + r <= merge_limit) {
                partition(left, right, l + r);
                pages_.erase(pages_.begin() + k + 1);
                rebuild_counts();
            } else {
                partition(left, right, (l + r) / 2);
                recount(k, l + (k == i));
                recount(k + 1, r + (k != i));
            }
        }
        return true;
    }

    std::size_t size() const { return size_; }
    std::size_t block_count() const { return pages_.size(); }
    std::span<const T> block(std::size_t i) const { return pages_.at(i).row; }

    struct Position { std::size_t block, slot, rank; };
    std::optional<Position> position(const T& key) const {
        if (pages_.empty()) return {};
        const auto [i, slot] = locate(key);
        const auto& row = pages_[i].row;
        if (slot == row.size() || less_(key, row[slot])) return {};
        // Prefix of all preceding pages, using the same Fenwick counts as at().
        auto rank = slot;
        for (auto n = i; n; n -= lowbit(n)) rank += pages_[n - 1].sum;
        return Position{i, slot, rank};
    }

    T at(std::size_t i) const {
        if (i >= size_) throw std::out_of_range("Blocks::at");
        std::size_t skipped = 0;
        for (auto step = std::bit_floor(pages_.size()); step; step >>= 1) {
            const auto next = skipped + step;
            if (next <= pages_.size() && pages_[next - 1].sum <= i) {
                i -= pages_[next - 1].sum;
                skipped = next;
            }
        }
        return pages_[skipped].row[i];
    }

    void validate() const {
        std::vector<std::size_t> prefix{0};
        const T* last = nullptr;
        for (const auto& page : pages_) {
            const auto n = page.row.size();
            if (!n || n > capacity || (pages_.size() > 1 && n < sparse))
                throw std::logic_error("invalid block occupancy");
            for (const auto& key : page.row) {
                if (last && !less_(*last, key)) throw std::logic_error("invalid index order");
                last = &key;
            }
            auto i = prefix.size();
            prefix.push_back(prefix.back() + n);
            if (prefix[i] - prefix[i - lowbit(i)] != page.sum)
                throw std::logic_error("invalid block count tree");
        }
        if (prefix.back() != size_) throw std::logic_error("invalid index size");
    }
};

} // namespace opens
