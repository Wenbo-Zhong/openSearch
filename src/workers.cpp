// SPDX-License-Identifier: GPL-3.0-or-later
#include "workers.hpp"
#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

namespace opens {
namespace {
class Pool {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::packaged_task<void()>> jobs;
    bool closing = false;
    std::vector<std::thread> threads;

    void run() {
        for (;;) {
            std::unique_lock lock(mutex);
            ready.wait(lock,[this]{ return closing || !jobs.empty(); });
            if (jobs.empty()) return;
            auto task = std::move(jobs.front());
            jobs.pop_front();
            lock.unlock();
            task();
        }
    }
    void shutdown() {
        { std::lock_guard lock(mutex); closing = true; }
        ready.notify_all();
        for (auto& t : threads) t.join();
    }
public:
    Pool() {
        // Two mounted volumes can decode or link six lanes apiece. Keep
        // each request's fan-out unchanged, but avoid serializing the two
        // recovery passes behind a single volume's jobs on larger machines.
        auto n = std::clamp(std::thread::hardware_concurrency(),1u,12u);
        try {
            for (unsigned i=1; i<n; ++i) threads.emplace_back([this]{run();});
        } catch (...) { shutdown(); throw; }
    }
    ~Pool() { shutdown(); }
    std::future<void> submit(const std::function<void()>& fn) {
        std::packaged_task<void()> job(fn);
        auto result = job.get_future();
        { std::lock_guard lock(mutex); jobs.push_back(std::move(job)); }
        ready.notify_one();
        return result;
    }
};
} // namespace

void parallel(std::size_t count, const std::function<void()>& work) {
    if (count<=1 || std::thread::hardware_concurrency()<=1) {
        while (count--) work();
        return;
    }
    static Pool pool;
    std::vector<std::future<void>> pending;
    pending.reserve(count-1);
    std::exception_ptr error;
    try {
        for (std::size_t i=1;i<count;++i) pending.push_back(pool.submit(work));
        work();
    } catch (...) { error=std::current_exception(); }
    for (auto& f : pending) {
        try { f.get(); }
        catch (...) { if (!error) error=std::current_exception(); }
    }
    if (error) std::rethrow_exception(error);
}
} // namespace opens
