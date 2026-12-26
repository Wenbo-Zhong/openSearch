// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine.hpp"
#include "platform/windows/win.hpp"
#include "store.hpp"
#include "binary_store.hpp"
#include "watch.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using opens::Change;
using opens::EventKind;
using opens::Engine;
using opens::Id;
using Paths = std::vector<std::string>;
constexpr int files = 525;
constexpr int readers = 4;
constexpr int renames = 12;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Temp {
    fs::path dir = fs::temp_directory_path() / ("opens-snapshot-" +
                   std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() { check(fs::create_directory(dir), "Could not create private test folder"); }
    ~Temp() { std::error_code ec; fs::remove_all(dir,ec); }
};

void write_file(const fs::path& path, const char* contents) {
    std::ofstream out(path, std::ios::binary);
    out << contents;
    out.close();
    check(out.good(), "Could not write test file");
}

void verify(opens::Result result, Id generation, const Paths& expected) {
    check(result.generation == generation, "Unexpected generation");
    check(result.total == expected.size(), "Snapshot count mismatch");
    std::sort(result.paths.begin(),result.paths.end());
    check(result.paths == expected, "Snapshot paths from different generations");
}

void concurrent(Engine& engine, const fs::path& root, const Paths& base,
                const Paths& left, const Paths& right) {
    const Id start = engine.stats().generation;
    const Id finish = start + renames + 1;
    const auto tree_size = left.size() - base.size();
    std::array<std::atomic<Id>,readers> observed{};
    std::array<std::exception_ptr,readers> errors{};
    std::atomic<bool> failed{false};
    std::vector<std::jthread> workers;
    for (int i=0; i<readers; ++i) {
        workers.emplace_back([&,i](std::stop_token stop) {
            try {
                Id prev = start;
                while (!stop.stop_requested()) {
                    auto result = engine.find("",left.size()+1);
                    auto gen = result.generation;
                    check(gen >= prev && gen <= finish, "Snapshot generation regressed or unknown");
                    // Use the returned generation, never a separate call to stats().
                    const auto& expected = gen == finish ? base : ((gen-start)%2 ? right : left);
                    verify(std::move(result),gen,expected);
                    observed[i] = prev = gen;
                    std::this_thread::yield();
                }
            } catch (...) {
                errors[i] = std::current_exception();
                failed = true;
            }
        });
    }
    // Prevent a fast writer from skipping generations in any reader's coverage.
    auto wait_until_seen = [&](Id generation) {
        auto deadline = std::chrono::steady_clock::now() + 15s;
        for (auto& g : observed) {
            while (g.load() < generation) {
                if (failed) {
                    workers.clear();
                    for (auto& err : errors) if (err) std::rethrow_exception(err);
                }
                check(std::chrono::steady_clock::now() < deadline, "Reader progress timeout");
                std::this_thread::yield();
            }
        }
    };
    wait_until_seen(start);
    std::string active = "left", next = "right";
    for (int step=1; step<=renames; ++step) {
        fs::rename(root/active,root/next);
        const Change changes[] = {{active,EventKind::rename_old},{next,EventKind::rename_new}};
        auto u = engine.refresh(changes);
        check(u.scanned == 4 && u.added == tree_size && u.removed == tree_size,
              "Rename must visit only root and the new subtree");
        engine.validate();
        wait_until_seen(start + step);
        std::swap(active,next);
    }
    check(fs::remove_all(root/active) == tree_size, "Could not delete the test subtree");
    const Change removed[] = {{active,EventKind::removed}};
    auto u = engine.refresh(removed);
    check(u.scanned == 1 && u.removed == tree_size && u.added == 0,
          "Deletion must remove all descendants in one root scan");
    wait_until_seen(finish);
    workers.clear();
    for (auto& err : errors) if (err) std::rethrow_exception(err);
    verify(engine.find("",base.size()+1),finish,base);
    engine.validate();
}

void exercise(const char* filename) {
    Temp temp;
    auto root = temp.dir / "root";
    auto db = temp.dir / filename;
    fs::create_directories(root/"cold"/"deep");
    write_file(root/"cold"/"deep"/"unrelated.txt","untouched");
    Paths base;
    Id saved{};
    {
        Engine engine(db.native(),root.native());
        auto initial = engine.sync();
        check(initial.scanned == 3 && initial.added == 3,"Initial scan should include all folders");
        auto prefix = engine.root() + "\\";
        base = {prefix+"cold",prefix+"cold\\deep",prefix+"cold\\deep\\unrelated.txt"};
        verify(engine.find("",10),1,base);

        auto subtree = root/"left";
        fs::create_directories(subtree/"nested");
        fs::create_directory(subtree/"empty");
        Paths left = base, right = base;
        auto member = [&](const std::string& suffix) {
            left.push_back(prefix+"left"+suffix);
            right.push_back(prefix+"right"+suffix);
        };
        member("");
        member("\\nested");
        member("\\empty");
        for (int i=0; i<files; ++i) {
            auto name = "doc-"+std::to_string(i)+".txt";
            write_file(subtree/"nested"/name,"x");
            member("\\nested\\"+name);
        }
        std::sort(left.begin(),left.end());
        std::sort(right.begin(),right.end());
        const Change batch[] = {{"left",EventKind::created},{"left\\nested\\doc-1.txt",EventKind::created},{"left",EventKind::created}};
        auto added = engine.refresh(batch);
        check(added.scanned == 4 && added.added == files+3,
              "Nested notifications should not rescan any directory");
        verify(engine.find("",left.size()),2,left);

        write_file(subtree/"nested"/"doc-1.txt","updated");
        const Change changed[] = {{"left\\nested\\doc-1.txt",EventKind::modified}};
        auto u = engine.refresh(changed);
        check(u.scanned == 3 && u.modified >= 1 && !u.added && !u.removed,
              "Single-file update should visit only its ancestors");
        verify(engine.find("size:7",10),3,{prefix+"left\\nested\\doc-1.txt"});
        concurrent(engine,root,base,left,right);
        saved = engine.stats().generation;
        fs::rename(root,temp.dir/"unavailable");
        bool threw = false;
        try { engine.sync(); }
        catch (const std::exception&) { threw = true; }
        check(threw,"Sync on a disconnected root must fail");
        verify(engine.find("",10),saved,base);
        engine.validate();
    }
    Engine offline(db.native());
    verify(offline.find("",10),saved,base);
    offline.validate();
}
void parallel_ranges(bool binary) {
    Temp temp;
    auto path = temp.dir / (binary ? "parallel.osb" : "parallel.db");
    constexpr Id n = 50003;
    Paths expected;
    std::string root = R"(D:\Snapshot Test)";
    {
        std::vector<opens::Row> rows;
        for (Id i=0; i<n; ++i) {
            auto name = "Item" + std::to_string(i+100000) + (i%5 ? ".dat" : ".txt");
            if (i%5 == 0) expected.push_back(root+"\\"+name);
            rows.push_back({n-i,0,i,0,false,std::move(name)});
        }
        if (binary) {
            opens::BinaryStore db(opens::utf8(path.native()));
            db.replace(root,0,n,[&](const auto& emit){ for (auto& row:rows) emit(row); },{});
        } else {
            opens::Store db(opens::utf8(path.native()));
            db.replace(root,0,rows);
        }
    }
    Engine db(path.native());
    db.validate();
    auto paths = db.find("path:snapshot *.txt", n);
    check(paths.total==expected.size() && paths.paths==expected && paths.generation==1,
          "Parallel query did not preserve block order");
    std::array<std::exception_ptr,readers> errors{};
    std::vector<std::jthread> workers;
    for (int i=0; i<readers; ++i) workers.emplace_back([&,i] {
        try {
            for (std::size_t limit : {0,1,16,1800,4001,9999,20000}) {
                auto result = db.find("file:ITEM ext:txt",limit);
                check(result.total == expected.size() && result.generation==1 &&
                      result.paths.size() == std::min(limit,expected.size()) &&
                      std::equal(result.paths.begin(), result.paths.end(),expected.begin()),
                      "Incorrect parallel query prefix");
            }
        } catch (...) { errors[i] = std::current_exception(); }
    });
    workers.clear();
    for (auto error : errors) if (error) std::rethrow_exception(error);
}

// Hold the consumer back while more than 64 KiB of distinct filename
// notifications accumulate. The very last event lives on a separate branch.
void overflow_recovery() {
    Temp temp;
    auto root = temp.dir / "tree";
    fs::create_directories(root/"burst");
    fs::create_directories(root/"other");
    Engine engine((temp.dir/"watch.db").native(),root.native());
    engine.sync();
    opens::Watch feed(engine);
    constexpr int n=1400;
    auto name = std::string(60,'x');
    for (int i=0;i<n;++i)
        write_file(root/"burst"/(name+std::to_string(i)+".dat"),"abc");
    write_file(root/"other"/"last.txt","end");
    feed.start();
    auto until = std::chrono::steady_clock::now()+12s;
    while (engine.stats().records != n+3 || !feed.rescans() || !feed.error().empty()) {
        check(std::chrono::steady_clock::now()<until,"Notification overflow did not recover");
        std::this_thread::sleep_for(20ms);
    }
    check(engine.find("ext:dat",0).total==n && engine.find("last.txt",1).total==1,
          "Missed a branch after overflow");
    engine.validate();
    std::cout << "overflow recovery rescans: " << feed.rescans() << '\n';
}
} // namespace

int main() {
    try {
          exercise("test.db");
          exercise("test.osb");
          parallel_ranges(false);
          parallel_ranges(true);
        overflow_recovery();
        std::cout << "snapshot tests passed (" << readers << " readers, " << renames
                  << " renames, deletion, disconnected root, offline reopen)\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "snapshot test failure: " << e.what() << '\n';
        return 1;
    }
}
