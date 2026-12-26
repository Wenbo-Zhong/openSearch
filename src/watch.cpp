// SPDX-License-Identifier: GPL-3.0-or-later
#include "watch.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace opens {
namespace {
bool cancelled(std::stop_token stop, int ms) {
    std::mutex m;
    std::condition_variable_any cv;
    std::unique_lock guard(m);
    cv.wait_for(guard,stop,std::chrono::milliseconds(ms),[]{ return false; });
    return stop.stop_requested();
}
class Timer : public EventFeed {
    EventKind kind;
    int interval;
public:
    Timer(EventKind action, int ms) : kind(action), interval(ms) {}
    std::vector<Change> wait(std::stop_token stop) override {
        if (cancelled(stop,interval)) return {};
        return {{"",kind}};
    }
};
} // namespace

std::unique_ptr<EventFeed> polling_feed(EventKind kind, int ms) {
    return std::make_unique<Timer>(kind,ms);
}

struct Watch::Impl {
    Engine& engine;
    std::unique_ptr<EventFeed> feed;
    mutable std::mutex lock;
    std::string failure;
    std::atomic<Id> retries{0};
    std::jthread worker;
    explicit Impl(Engine& e) : engine(e), feed(e.arm()) {}
    void run(std::stop_token stop, const std::function<void()>& notify) {
        while (!stop.stop_requested()) {
            try {
                if (!feed) {
                    feed=engine.arm();
                    ++retries;
                    engine.sync();
                    { std::lock_guard guard(lock); failure.clear(); }
                    if (notify) notify();
                }
                auto changes=feed->wait(stop);
                if (stop.stop_requested()) return;
                if (changes.empty()) continue;
                if (std::any_of(changes.begin(),changes.end(),
                        [](auto& c){return c.kind==EventKind::overflow;})) ++retries;
                auto batch=engine.refresh(changes);
                if (batch.mode=="rebuild") ++retries;
                if (notify) notify();
            } catch (const std::exception& ex) {
                { std::lock_guard guard(lock); failure=ex.what(); }
                feed.reset();
                if (notify) notify();
                if (cancelled(stop,500)) return;
            }
        }
    }
};
Watch::Watch(Engine& e) : p(std::make_unique<Impl>(e)) {}
Watch::~Watch() = default;
void Watch::start(std::function<void()> notify) {
    p->worker=std::jthread([this, notify=std::move(notify)](std::stop_token stop){
        p->run(stop, notify);
    });
}
std::string Watch::error() const {
    std::lock_guard guard(p->lock);
    return p->failure;
}
Id Watch::rescans() const { return p->retries.load(); }
} // namespace opens
