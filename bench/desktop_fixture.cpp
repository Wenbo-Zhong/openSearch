// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic offline OSB corpus. No volume access or per-record files.
#include "engine.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <iomanip>
#include <iostream>
#include <random>
#include <stdexcept>
#include <utility>

namespace {
using namespace opens;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;
constexpr unsigned files = 1'000'000, folders = 1'110;
constexpr std::size_t page_size = 128;
constexpr int rounds = 21;
struct Case {
    std::string_view query;
    std::size_t total;
};
constexpr Case cases[] = {
    {"", files + folders}, {"file:", files}, {"ext:txt", 250'000},
    {"资料", 333'334}, {"id0999999", 1}, {"path:p0999", 1'001}, {"no_such_name", 0}
};

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

std::string number(unsigned value, unsigned width) {
    auto s = std::to_string(value);
    return std::string(width - s.size(), '0') + s;
}

// Same leaf naming scheme as corpus.py, with a fixed prefix. Three
// directory levels exercise path construction on deep, non-adjacent pages.
class Synthetic final : public FileSystemBackend {
    std::string base;
public:
    explicit Synthetic(const fs::path& path) {
        const auto bytes = path.u8string();
        base.assign(bytes.begin(), bytes.end());
    }
    const std::string& root() const noexcept override { return base; }
    std::string_view name() const noexcept override { return "synthetic"; }
    char separator() const noexcept override { return fs::path::preferred_separator; }
    std::unique_ptr<EventFeed> arm() const override { return {}; }
    void list(std::string_view relative, const EntrySink& emit) override {
        static constexpr std::array prefixes{"group", "batch", "p"};
        static constexpr std::array words{"资料", "记录", "说明"};
        static constexpr std::array exts{"txt", "bin", "json", "log"};
        const auto depth = relative.empty() ? 0 : 1 + std::count(relative.begin(), relative.end(), separator());
        const auto parent = relative.empty() ? 0u : static_cast<unsigned>(std::stoul(
            std::string(relative.substr(relative.size() - 4))));
        if (depth < 3) {
            for (unsigned i = parent * 10; i < parent * 10 + 10; ++i)
                emit({prefixes[depth] + number(i, 4), 0, 1, true});
            return;
        }
        for (unsigned i = parent; i < files; i += 1000) {
            auto leaf = "osx000000000000-k" + number(i / 32, 5) + "-" + words[i % 3]
                + "-id" + number(i, 7) + "." + exts[i % 4];
            emit({std::move(leaf), 0, 1, false});
        }
    }
};

void create(const fs::path& db) {
    auto lock = db;
    lock += ".lock";
    check(!fs::exists(fs::symlink_status(db)) && !fs::exists(fs::symlink_status(lock)),
          "Choose a new path for the synthetic OSB");
    const auto root = fs::canonical(db.parent_path()) / "openSearch-synthetic";
    // Some POSIX implementations require both arguments of equivalent() to
    // exist when the engine checks that the database is outside the root.
    check(fs::create_directory(root), "Synthetic path already exists on disk");
    struct EmptyRoot {
        fs::path path;
        ~EmptyRoot() { std::error_code ec; fs::remove(path, ec); }
    } cleanup{root};
    Engine engine(db, std::make_unique<Synthetic>(root));
    const auto update = engine.sync(true);
    const auto stats = engine.stats();
    check(update.added == files + folders && stats.records == files + folders && stats.folders == folders,
          "Incomplete synthetic snapshot");
    std::cout << "synthetic_files=" << files << " folders=" << folders
              << " records=" << stats.records << " osb_bytes=" << fs::file_size(db) << '\n';
}

// Intentionally separate from timing and memory runs. Only verification
// constructs a full vector of paths via the legacy API as an oracle.
void verify(const Engine& engine) {
    for (const auto& [query, total] : cases) {
        const auto expected = engine.find(query, total);
        const auto session = engine.search(query);
        check(session.total() == total && expected.total == total && expected.paths.size() == total,
              "Wrong total");
        for (std::size_t pos = 0; pos < total + page_size; pos += page_size) {
            const auto page = engine.page(session, pos, page_size);
            const auto count = pos >= total ? 0 : std::min(page_size, total - pos);
            check(page.total == total && page.generation == expected.generation &&
                  page.paths.size() == count && page.info.size() == count, "Wrong page");
            for (std::size_t i = 0; i < count; ++i) {
                const auto& path = expected.paths[pos + i];
                const auto name = std::string_view(path).substr(path.find_last_of("/\\") + 1);
                check(path == page.paths[i] && page.info[i].directory == (name.find('.') == name.npos)
                      && page.info[i].size == 0, "Path or metadata mismatch");
            }
        }
        std::cout << "verified " << std::quoted(query) << " rows=" << total << '\n';
    }
}

using Samples = std::vector<double>;
double elapsed(Clock::time_point start, Clock::time_point end = Clock::now()) {
    return std::chrono::duration<double, std::micro>(end - start).count();
}

void report(std::string_view measure, Case test, const Samples& samples) {
    check(!samples.empty(), "No samples");
    auto ranked = samples;
    std::sort(ranked.begin(), ranked.end());
    auto percentile = [&](unsigned p) { return ranked[(ranked.size() * p + 99) / 100 - 1]; };
    std::cout << std::fixed << std::setprecision(3)
              << R"({"measure":)" << std::quoted(measure) << R"(,"query":)" << std::quoted(test.query)
              << R"(,"total":)" << test.total << R"(,"n":)" << samples.size()
              << R"(,"p50_us":)" << percentile(50) << R"(,"p95_us":)" << percentile(95)
              << R"(,"samples_us":[)";
    for (std::size_t i = 0; i < samples.size(); ++i) std::cout << (i ? "," : "") << samples[i];
    std::cout << "]}\n";
}

void benchmark(const Engine& engine) {
    std::mt19937 random{0x4f534231};
    for (const auto& test : cases) {
        Samples legacy, first, deep;
        // Alternate the two methods in each pair. Ignore two warm-up pairs.
        for (int run = 0; run < rounds + 2; ++run) {
            Result reference, current;
            for (int k = 0; k < 2; ++k) {
                const auto start = Clock::now();
                if ((run + k) % 2) {
                    reference = engine.find(test.query, page_size);
                    if (run >= 2) legacy.push_back(elapsed(start));
                } else {
                    const auto session = engine.search(test.query);
                    current = engine.page(session, 0, page_size);
                    if (run >= 2) first.push_back(elapsed(start));
                }
            }
            check(reference.total == test.total && current.total == test.total &&
                  reference.paths == current.paths, "First-page mismatch");
        }
        report("find_128", test, legacy);
        report("search_page_128", test, first);
        if (test.total < 2 * page_size) continue;
        const auto session = engine.search(test.query);
        std::uniform_int_distribution<std::size_t> offset(test.total / 2, test.total - page_size);
        for (int i = 0; i < 1001; ++i) {
            const auto pos = offset(random);
            const auto start = Clock::now();
            const auto page = engine.page(session, pos, page_size);
            deep.push_back(elapsed(start));
            check(page.paths.size() == page_size && page.info.size() == page_size, "Short page");
        }
        report("random_back_half_128", test, deep);
    }

    // Measure from request_stop() to the cancellation exception on the
    // worker, excluding thread start, scheduling before the request and join.
    constexpr Case path{"path:p0999", 1'001};
    Samples cancelled;
    for (int i = 0; i < rounds; ++i) {
        std::stop_source source;
        std::promise<void> ready;
        auto started = ready.get_future();
        auto job = std::async(std::launch::async, [&] {
            ready.set_value();
            try { (void)engine.search(path.query, source.get_token()); }
            catch (const SearchCancelled&) { return Clock::now(); }
            return Clock::time_point{};
        });
        started.wait();
        job.wait_for(std::chrono::milliseconds(1));
        const auto start = Clock::now();
        source.request_stop();
        const auto end = job.get();
        if (end != Clock::time_point{}) cancelled.push_back(elapsed(start, end));
    }
    report("cancel", path, cancelled);
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 3, "Usage: desktop_fixture create|verify|bench FILE.osb");
    const auto db = fs::absolute(argv[2]);
    check(db.extension() == ".osb", "Expected an .osb path");
    const std::string_view mode = argv[1];
    if (mode == "create") create(db);
    else if (mode == "verify") verify(Engine(db));
    else if (mode == "bench") benchmark(Engine(db));
    else throw std::invalid_argument("Expected create, verify, or bench");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
