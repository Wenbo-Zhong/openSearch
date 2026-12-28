// SPDX-License-Identifier: GPL-3.0-or-later
#include "multi.hpp"
#include "query.hpp"
#include <algorithm>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <utility>

namespace opens {
namespace {
void check_stop(std::stop_token stop) {
    if (stop.stop_requested()) throw SearchCancelled{};
}

// Root strings have already been resolved by each backend. Include the final
// separator so e.g. "data" never shadows "data2". Offline Windows snapshots
// may be read on POSIX (and vice versa).
std::string root_prefix(const Engine& engine) {
    auto root = engine.root();
    if (root.empty()) throw std::invalid_argument("Missing index root");
    char sep = root.front() == '/' ? '/' : '\\';
    if (sep == '\\') {
        for (char& c : root) {
            if (c == '/') c = sep;
            else if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        }
    }
    if (root.back() != sep) root += sep;
    return root;
}
} // namespace

struct MultiSession::Data {
    struct Part {
        SearchSession session;
        std::size_t end; // Exclusive global rank. Empty groups repeat the previous end.
    };
    std::shared_ptr<const std::vector<Engine*>> owner;
    std::vector<Part> parts;
    Id generation = 0;
    std::size_t total = 0;
};

MultiSession::MultiSession(std::shared_ptr<const Data> snapshot) : data(std::move(snapshot)) {}
Id MultiSession::total() const noexcept { return data ? data->total : 0; }
Id MultiSession::generation() const noexcept { return data ? data->generation : 0; }

MultiIndex::MultiIndex(std::vector<Engine*> engines)
    : sources(std::make_shared<const std::vector<Engine*>>(std::move(engines))) {
    std::vector<std::string> roots;
    for (const auto* engine : *sources) {
        if (!engine) throw std::invalid_argument("Null index source");
        roots.push_back(root_prefix(*engine));
    }
    std::sort(roots.begin(), roots.end());
    for (std::size_t i = 1; i < roots.size(); ++i)
        if (roots[i].starts_with(roots[i-1]))
            throw std::invalid_argument("Overlapping index roots");
}

void MultiIndex::validate(const MultiSession& snapshot, std::stop_token stop) const {
    check_stop(stop);
    if (!snapshot.data || snapshot.data->owner != sources) throw StaleSearch{};
    // Zero-length page validates identity and generation under the engine's
    // cancellable read lock. Even a drive outside the viewport can shift ranks.
    for (std::size_t i = 0; i < sources->size(); ++i)
        (*sources)[i]->page(snapshot.data->parts[i].session, 0, 0, stop);
    check_stop(stop);
}

bool MultiIndex::current(const MultiSession& snapshot) const {
    try {
        validate(snapshot, {});
        return true;
    } catch (const StaleSearch&) {
        return false;
    }
}

MultiSession MultiIndex::search(std::string_view expression, std::stop_token stop,
                               const DirectoryFilter& filter) const {
    check_stop(stop);
    if (sources->empty()) (void)Query(expression); // Still reject malformed searches.
    auto data = std::make_shared<MultiSession::Data>();
    data->owner = sources;
    data->parts.reserve(sources->size());
    // Engine::search already parallelizes its scan on the shared worker pool.
    for (const auto* engine : *sources) {
        auto part = engine->search(expression, stop, filter);
        if (part.total() > std::numeric_limits<std::size_t>::max() - data->total ||
            part.generation() > std::numeric_limits<Id>::max() - data->generation)
            throw std::overflow_error("Aggregate search exceeds index limits");
        data->total += static_cast<std::size_t>(part.total());
        data->generation += part.generation();
        data->parts.push_back({std::move(part), data->total});
    }
    MultiSession snapshot(std::move(data));
    validate(snapshot, stop);
    return snapshot;
}

Result MultiIndex::page(const MultiSession& snapshot, std::size_t offset, std::size_t limit,
                        std::stop_token stop) const {
    check_stop(stop);
    if (!snapshot.data || snapshot.data->owner != sources) throw StaleSearch{};
    const auto& parts = snapshot.data->parts;
    auto group = std::upper_bound(parts.begin(), parts.end(), offset,
        [](std::size_t rank, const auto& part) { return rank < part.end; });
    Result out;
    for (; limit && group != parts.end(); ++group) {
        const auto index = static_cast<std::size_t>(group - parts.begin());
        const auto start = index ? parts[index-1].end : 0;
        const auto count = std::min(limit, group->end - offset);
        if (!count) continue;
        auto rows = (*sources)[index]->page(group->session, offset - start, count, stop);
        if (out.paths.empty()) {
            out = std::move(rows);
        } else {
            out.paths.insert(out.paths.end(), std::make_move_iterator(rows.paths.begin()),
                             std::make_move_iterator(rows.paths.end()));
            out.info.insert(out.info.end(), rows.info.begin(), rows.info.end());
        }
        offset += count;
        limit -= count;
    }
    out.total = snapshot.total();
    out.generation = snapshot.generation();
    validate(snapshot, stop);
    return out;
}

std::optional<std::size_t> MultiIndex::position(const MultiSession& snapshot,
                                                 std::string_view path,
                                                 std::stop_token stop) const {
    check_stop(stop);
    if (!snapshot.data || snapshot.data->owner != sources) throw StaleSearch{};
    const auto& parts = snapshot.data->parts;
    std::optional<std::size_t> rank;
    for (std::size_t i = 0; i < sources->size(); ++i) {
        auto* engine = (*sources)[i];
        if (!path.starts_with(engine->root())) continue;
        if (auto local = engine->position(parts[i].session, path, stop)) {
            rank = (i ? parts[i-1].end : 0) + *local;
            break;
        }
    }
    validate(snapshot, stop);
    return rank;
}
} // namespace opens
