// SPDX-License-Identifier: GPL-3.0-or-later
#include "desktop/controller.hpp"
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <mutex>

using namespace opens;
using namespace opens::desktop;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

struct Temp {
    fs::path dir = fs::temp_directory_path() / ("opens-desktop-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() { if (!fs::create_directory(dir)) throw std::runtime_error("temp folder"); }
    ~Temp() { std::error_code ec; fs::remove_all(dir, ec); }
};

struct Inbox {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Reply> queue;
    void post(Reply value) {
        std::lock_guard lock(mutex);
        queue.push_back(std::move(value));
        ready.notify_one();
    }
    Reply take(Id ticket, Reply::Kind kind) {
        auto end = std::chrono::steady_clock::now() + 10s;
        std::unique_lock lock(mutex);
        for (;;) {
            if (!ready.wait_until(lock, end, [&]{return !queue.empty();}))
                throw std::runtime_error("desktop timeout");
            auto value = std::move(queue.front());
            queue.pop_front();
            if (value.ticket < ticket) continue;
            assert(value.ticket == ticket && value.kind == kind);
            return value;
        }
    }
};

int main() {
    Temp temp;
    auto root = temp.dir / "data", db = temp.dir / "test.osb";
    fs::create_directory(root);
    for (unsigned i = 0; i < 300; ++i)
        std::ofstream(root / ("item" + std::to_string(i))) << i;
    Inbox box;
    auto receive = [&](Reply r){ box.post(std::move(r)); };
    {
        Controller jobs(receive);
        box.take(jobs.open({db, {}}), Reply::error);
        box.take(jobs.open({db, root}), Reply::opened);
        auto query = jobs.search("");
        auto first = box.take(query, Reply::first);
        assert(first.result.total == 300 && first.result.paths.size() == page_size);
        jobs.fetch(query, 256);
        auto page = box.take(query, Reply::page);
        assert(page.offset == 256 && page.result.paths.size() == 44);
        auto anchor = page.result.paths.front();
        std::ofstream(root / fs::path(u8"资料.txt")) << "test";
        box.take(query, Reply::changed);
        query = jobs.search("", {250, 19, anchor});
        auto refreshed = box.take(query, Reply::first);
        assert(refreshed.offset == 128 && refreshed.selected == 256);
        assert(refreshed.result.paths.at(*refreshed.selected - refreshed.offset) == anchor);
        std::ofstream(root / "000.txt") << "before";
        box.take(query, Reply::changed);
        query = jobs.search("", {250, 19, anchor});
        auto moved = box.take(query, Reply::first);
        assert(moved.selected == 257 && moved.result.paths.at(129) == anchor);
        assert(moved.result.generation > refreshed.result.generation);
        fs::remove(root / "000.txt");
        box.take(query, Reply::changed);
        auto cleared = box.take(jobs.search("资料", {250, 19, anchor}), Reply::first);
        assert(!cleared.selected && cleared.offset == 0 && cleared.result.total == 1);
        for (unsigned i = 0; i < 50; ++i) {
            jobs.search("path:item");
            jobs.cancel();
        }
        jobs.fetch(query, 0);
        box.take(jobs.search("size:bad"), Reply::error);
        auto match = box.take(jobs.search("资料"), Reply::first);
        assert(match.result.total == 1 && match.result.info[0].size == 4);
        assert(match.result.generation > page.result.generation);
        box.take(jobs.search("no-such-hit"), Reply::first);
    }
    {
        Controller jobs(receive);
        box.take(jobs.open({db, {}}), Reply::opened);
        auto query = jobs.search("file:");
        auto result = box.take(query, Reply::first);
        assert(result.result.total == 301);
        for (int i=0; i<1000; ++i) jobs.fetch(query, i);
        jobs.search("path:item"); // close with outstanding work
    }
}
