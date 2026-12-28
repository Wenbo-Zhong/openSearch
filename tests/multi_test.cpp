// SPDX-License-Identifier: GPL-3.0-or-later
#include "multi.hpp"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {
using namespace opens;
namespace fs = std::filesystem;
constexpr auto unlimited = std::numeric_limits<std::size_t>::max();

struct Temp {
    fs::path dir = fs::current_path() / ("multi-test-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() {
        if (!fs::create_directory(dir)) throw std::runtime_error("Test directory exists");
    }
    ~Temp() { std::error_code ec; fs::remove_all(dir, ec); }
};

// Repeated leaf names across sources must stay distinct. No real data or
// physical volumes are required, but each source uses the real OSB store.
struct Tree final : FileSystemBackend {
    std::string base;
    Id count;
    Tree(const fs::path& root, Id n) : count(n) {
        fs::create_directory(root);
        auto bytes = root.u8string();
        base.assign(bytes.begin(), bytes.end());
    }
    const std::string& root() const noexcept override { return base; }
    std::string_view name() const noexcept override { return "multi-test"; }
    char separator() const noexcept override { return char(fs::path::preferred_separator); }
    std::unique_ptr<EventFeed> arm() const override { return {}; }
    void list(std::string_view relative, const EntrySink& emit) override {
        if (!relative.empty()) return;
        for (Id i = 0; i < count; ++i) {
            auto name = "资料-" + std::to_string(10000 + i);
            if (i == 0) emit({name, 0, 1, true});
            else emit({name + (i % 2 ? ".txt" : ".log"), (Id{1} << 42) + i, 1, false});
        }
    }
};

template<class Exception>
void expect(auto fn) {
    try { fn(); }
    catch (const Exception&) { return; }
    throw std::runtime_error("Expected exception missing");
}

void compare(const MultiIndex& index, const std::vector<Engine*>& sources, std::string_view query) {
    auto all = index.search(query);
    assert(index.current(all));
    std::vector<std::string> paths;
    std::vector<RowInfo> info;
    for (auto* source : sources) {
        auto rows = source->page(source->search(query), 0, unlimited);
        paths.insert(paths.end(), rows.paths.begin(), rows.paths.end());
        info.insert(info.end(), rows.info.begin(), rows.info.end());
    }
    assert(all.total() == paths.size());
    auto check = [&](std::size_t offset, std::size_t limit) {
        auto result = index.page(all, offset, limit);
        assert(result.total == all.total() && result.generation == all.generation());
        auto count = offset >= paths.size() ? 0 : std::min(limit, paths.size() - offset);
        assert(result.paths.size() == count && result.info.size() == count);
        for (std::size_t i = 0; i < count; ++i) {
            assert(result.paths[i] == paths[offset+i]);
            assert(result.info[i].directory == info[offset+i].directory);
            assert(result.info[i].size == info[offset+i].size);
            assert(index.position(all, result.paths[i]) == offset+i);
        }
    };
    check(0, 0);
    check(0, unlimited);
    check(126, 4);
    check(127, 128);
    check(all.total(), 1);
    check(unlimited, unlimited);
    for (std::size_t i = 0; i < paths.size(); i += 128) check(i, 128);
    assert(!index.position(all, "missing"));
}
} // namespace

int main() {
    Temp temp;
    auto& dir = temp.dir;
    auto data = std::make_unique<Tree>(dir/"drive", 127);
    auto& first_tree = *data;
    Engine first(dir/"one.osb", std::move(data));
    Engine empty(dir/"two.osb", std::make_unique<Tree>(dir/"empty", 0));
    Engine second(dir/"three.osb", std::make_unique<Tree>(dir/"drive2", 141));
    auto tail = std::make_unique<Tree>(dir/"a", 2);
    auto& last_tree = *tail;
    Engine last(dir/"four.osb", std::move(tail));
    Engine nested(dir/"nested.osb", std::make_unique<Tree>(dir/"drive"/"child", 1));

    expect<std::invalid_argument>([&]{ MultiIndex bad({&first, nullptr}); });
    expect<std::invalid_argument>([&]{ MultiIndex bad({&first, &first}); });
    expect<std::invalid_argument>([&]{ MultiIndex bad({&nested, &second, &first}); });
    MultiIndex none({});
    compare(none, {}, "");
    expect<std::invalid_argument>([&]{ none.search("size:nan"); });
    std::vector<Engine*> sources{&first, &empty, &second, &last};
    MultiIndex index(sources);
    auto initial = index.search("");
    for (auto* source : sources) source->sync();
    assert(!index.current(initial));
    for (auto term : {"", "资料", "folder:", "ext:txt", "!ext:log", "path:drive2", "missing"})
        compare(index, sources, term);
    expect<std::invalid_argument>([&]{ index.search("size:nan"); });
    auto session = index.search("");
    assert(session.total() == 270);
    auto selected = index.page(session, 127, 1).paths.at(0);
    assert(index.position(session, selected) == 127);
    assert(!index.position(index.search("ext:txt"), selected));
    // Filter before computing ranks and totals, including the empty query.
    auto allowed = [&](std::string_view parent) { return parent != second.root(); };
    auto visible = index.search("", {}, allowed);
    assert(visible.total() == 129);
    auto crossing = index.page(visible, 126, 4);
    assert(crossing.total == 129 && crossing.paths.size() == 3);
    assert(crossing.paths[0].starts_with(first.root()));
    assert(crossing.paths[1].starts_with(last.root()));
    assert(index.position(visible, crossing.paths[1]) == 127);
    assert(!index.position(visible, selected));
    assert(!index.search("path:drive2", {}, allowed).total());
    last.sync();
    assert(index.current(session));
    MultiIndex foreign(sources);
    assert(!foreign.current(session));
    expect<StaleSearch>([&]{ foreign.page(session, 0, 0); });
    expect<StaleSearch>([&]{ foreign.position(session, selected); });
    auto moved = std::move(session);
    assert(!index.current(session) && !session.total());
    expect<StaleSearch>([&]{ index.page(session, 0, 1); });
    assert(index.current(moved));

    std::stop_source stop;
    stop.request_stop();
    expect<SearchCancelled>([&]{ index.search("", stop.get_token()); });
    expect<SearchCancelled>([&]{ index.page(moved, unlimited, 0, stop.get_token()); });
    expect<SearchCancelled>([&]{ index.position(moved, "", stop.get_token()); });

    // A change outside the requested page invalidates the whole result.
    ++last_tree.count;
    last.sync();
    assert(!index.current(moved));
    expect<StaleSearch>([&]{ index.page(moved, 0, 1); });
    expect<StaleSearch>([&]{ index.page(moved, unlimited, 0); });
    expect<StaleSearch>([&]{ index.position(moved, selected); });
    auto old = index.search("");
    ++first_tree.count;
    first.sync();
    expect<StaleSearch>([&]{ index.page(old, 127, 2); });
    auto fresh = index.search("");
    assert(fresh.generation() > old.generation() && old.generation() > moved.generation());
    assert(index.position(fresh, selected) == 128);
    compare(index, sources, "");
}
