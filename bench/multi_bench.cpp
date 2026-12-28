// SPDX-License-Identifier: GPL-3.0-or-later
// Windows, standalone: multi_bench.exe NEW_EMPTY_DIRECTORY > report.jsonl
// Two synthetic roots and two OSBs, no volume traversal or per-record files.
#include "multi.hpp"
#include <windows.h>
#include <psapi.h>
#include <shellapi.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <random>
#include <utility>

namespace {
using namespace opens;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Samples = std::vector<double>;
constexpr std::size_t files = 500'000, dirs = 500, page_size = 128;
constexpr int warmups = 3, rounds = 31, jumps = 501;

struct Failure { const char* message; };
void check(bool condition, const char* message) {
    if (!condition) throw Failure{message};
}
double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}
std::string number(std::size_t id, std::size_t width) {
    auto digits = std::to_string(id);
    return std::string(width - digits.size(), '0') + digits;
}
std::string folder(std::size_t id) { return "batch" + number(id, 3); }
std::string leaf(std::size_t id) {
    return "item-" + number(id, 6) + (id % 4 ? ".bin" : ".txt");
}

class Synthetic final : public FileSystemBackend {
    std::string base;
    Id drive;
public:
    Synthetic(const fs::path& path, Id index) : drive(index) {
        const auto utf = path.u8string();
        base.assign(utf.begin(), utf.end());
    }
    std::string_view name() const noexcept override { return "synthetic"; }
    const std::string& root() const noexcept override { return base; }
    char separator() const noexcept override { return '\\'; }
    std::unique_ptr<EventFeed> arm() const override { return {}; }
    void list(std::string_view relative, const EntrySink& emit) override {
        if (relative.empty()) {
            for (std::size_t i = 0; i < dirs; ++i) emit({folder(i), 0, 1, true});
        } else {
            const auto parent = std::stoul(std::string(relative.substr(5)));
            for (std::size_t i = parent; i < files; i += dirs)
                emit({leaf(i), drive * files + i + 1, 1, false});
        }
    }
};

struct Case {
    std::string_view query;
    std::size_t per_source;
};
constexpr Case cases[] = {
    {"", files + dirs}, {"file:", files}, {"ext:txt", files / 4},
    {"item-499999", 1}, {"no_such_file", 0}
};

// The fixed-width ascending names independently determine the exact paths,
// sizes and source boundaries, including identical leaves on different drives.
struct Fixture {
    std::array<std::unique_ptr<Engine>, 2> engines;
    void verify(const Result& page, Case test, std::size_t offset) const {
        const auto total = test.per_source * engines.size();
        const auto count = offset >= total ? 0 : std::min(page_size, total - offset);
        check(page.total == total && page.paths.size() == count && page.info.size() == count,
              "Wrong page extent");
        for (std::size_t j = 0; j < count; ++j) {
            const auto drive = (offset + j) / test.per_source;
            const auto rank = (offset + j) % test.per_source;
            const auto& base = engines[drive]->root();
            const auto& info = page.info[j];
            if (test.query.empty() && rank < dirs) {
                check(info.directory && !info.size && page.paths[j] == base + "\\" + folder(rank),
                      "Incorrect directory");
            } else {
                auto id = rank;
                if (test.query.empty()) id -= dirs;
                if (test.query == "ext:txt") id *= 4;
                if (test.query == "item-499999") id = files - 1;
                check(!info.directory && info.size == drive * files + id + 1 &&
                      page.paths[j] == base + "\\" + folder(id % dirs) + "\\" + leaf(id),
                      "Incorrect path, volume or file size");
            }
        }
    }
};

void report(std::string_view measure, Case test, Samples samples) {
    std::sort(samples.begin(), samples.end());
    auto pct = [&](unsigned p) { return samples.at((samples.size() * p - 1) / 100); };
    std::cout << R"({"measure":)" << std::quoted(measure)
              << R"(,"query":)" << std::quoted(test.query)
              << R"(,"total":)" << 2 * test.per_source << R"(,"n":)" << samples.size()
              << R"(,"p50_us":)" << pct(50) << R"(,"p95_us":)" << pct(95)
              << R"(,"max_us":)" << samples.back() << "}\n";
}

void measure(const Fixture& fixture, const MultiIndex& index) {
    std::mt19937 rng(0x70534f);
    for (const auto test : cases) {
        Samples first, deep, boundary;
        for (int i = -warmups; i < rounds; ++i) {
            const auto start = Clock::now();
            const auto session = index.search(test.query);
            const auto page = index.page(session, 0, page_size);
            const auto us = elapsed(start);
            if (i >= 0) first.push_back(us);
            fixture.verify(page, test, 0);
        }
        report("search_and_first_128", test, std::move(first));
        if (test.per_source < page_size) continue;

        const auto session = index.search(test.query);
        const auto split = test.per_source - page_size/2;
        std::uniform_int_distribution<std::size_t> offset(test.per_source, session.total() - page_size);
        for (int i = -warmups; i < jumps; ++i) {
            for (int k = 0; k < 2; ++k) {
                const bool cross = (i + k) % 2 == 0;
                const auto pos = cross ? split : offset(rng);
                const auto start = Clock::now();
                const auto rows = index.page(session, pos, page_size);
                const auto us = elapsed(start);
                if (i >= 0) (cross ? boundary : deep).push_back(us);
                fixture.verify(rows, test, pos);
                check(index.position(session, rows.paths.front()) == pos &&
                      index.position(session, rows.paths.back()) == pos + page_size - 1,
                      "Incorrect page position");
            }
        }
        report("boundary_128", test, std::move(boundary));
        report("random_second_drive_128", test, std::move(deep));
    }
}

void memory(std::string_view phase) {
    PROCESS_MEMORY_COUNTERS_EX m{};
    check(GetProcessMemoryInfo(GetCurrentProcess(),
          reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof(m)), "Memory query failed");
    std::cout << R"({"measure":"process_memory","phase":)" << std::quoted(phase)
              << R"(,"working_bytes":)" << m.WorkingSetSize
              << R"(,"peak_working_bytes":)" << m.PeakWorkingSetSize
              << R"(,"private_bytes":)" << m.PrivateUsage
              << R"(,"peak_commit_bytes":)" << m.PeakPagefileUsage << "}\n";
}

void run(const fs::path& location) {
    if (!fs::exists(location)) check(fs::create_directory(location), "Cannot create output directory");
    check(fs::is_directory(location) && fs::is_empty(location), "Expected an empty directory");
    const auto base = fs::canonical(location);
    std::array<fs::path, 2> stores{base / "A.osb", base / "B.osb"};
    std::cout << std::fixed << std::setprecision(3);
    Fixture fixture;
    const auto start = Clock::now();
    for (std::size_t i = 0; i < stores.size(); ++i) {
        const auto root = base / (i ? "volume-B" : "volume-A");
        check(fs::create_directory(root), "Synthetic root exists");
        auto backend = std::make_unique<Synthetic>(root, i);
        auto& engine = fixture.engines[i];
        engine = std::make_unique<Engine>(stores[i], std::move(backend));
        const auto built = engine->sync(true);
        check(built.added == files + dirs && engine->stats().folders == dirs, "Incomplete build");
    }
    const auto build_us = elapsed(start);
    std::cout << R"({"measure":"synthetic_build","sources":2,"files":)" << 2 * files
              << R"(,"directories":)" << 2 * dirs << R"(,"elapsed_us":)" << build_us
              << R"(,"osb_bytes":)" << fs::file_size(stores[0]) + fs::file_size(stores[1]) << "}\n";
    memory("built");
    for (auto& engine : fixture.engines) engine.reset();
    const auto reopen = Clock::now();
    for (std::size_t i = 0; i < stores.size(); ++i)
        fixture.engines[i] = std::make_unique<Engine>(stores[i]);
    MultiIndex index({fixture.engines[0].get(), fixture.engines[1].get()});
    auto initial = index.search("");
    auto first = index.page(initial, 0, page_size);
    const auto open_us = elapsed(reopen);
    fixture.verify(first, cases[0], 0);
    std::cout << R"({"measure":"warm_reopen_and_first_128","elapsed_us":)" << open_us << "}\n";
    measure(fixture, index);
    memory("queried"); // Peak is cumulative across the full process, including build.
    for (std::size_t i = 0; i < initial.total(); i += page_size)
        fixture.verify(index.page(initial, i, page_size), cases[0], i);
    fixture.verify(index.page(initial, initial.total(), page_size), cases[0], initial.total());
    std::cout << R"({"measure":"verified_all","rows":)" << initial.total() << "}\n";
}
} // namespace

int main() try {
    int argc = 0;
    auto args = CommandLineToArgvW(GetCommandLineW(), &argc);
    auto release = [](LPWSTR* p) { LocalFree(reinterpret_cast<HLOCAL>(p)); };
    std::unique_ptr<LPWSTR, decltype(release)> cleanup(args, release);
    check(args && argc == 2 && *args[1], "Usage: multi_bench.exe NEW_EMPTY_DIRECTORY");
    run(fs::absolute(args[1]));
    return 0;
} catch (const Failure& failure) {
    std::cerr << failure.message << '\n';
    return 1;
} catch (...) {
    std::cerr << "Synthetic benchmark failed\n";
    return 1;
}
