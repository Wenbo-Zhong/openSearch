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
    std::string failure, audit_failure;
    std::atomic<Id> retries{0};
    std::jthread worker;
    explicit Impl(Engine& e) : engine(e), feed(e.arm()) {}
    void run(std::stop_token stop, const std::function<void()>& notify, const Observer& observe) {
        using Clock=std::chrono::steady_clock;
        std::mutex callbacks;
        auto completed=[&](const Update& update, Clock::time_point start) {
            auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-start);
            std::lock_guard serialize(callbacks);
            if (notify) notify();
            if (observe) {
                // A diagnostic failure cannot invalidate a committed update.
                try { observe(update,elapsed); } catch (...) {}
            }
        };
        // The feed keeps draining while the auditor walks a volume. Serialize
        // callbacks because observers may retain the last published generation.
        std::mutex schedule;
        std::condition_variable_any wake;
        bool queued=false;
        std::jthread auditor;
        auto audit_loop=[&](std::stop_token shutdown) {
            while (!shutdown.stop_requested()) {
                {
                    std::unique_lock guard(schedule);
                    if (!wake.wait(guard,shutdown,[&]{return queued;})) return;
                    queued=false;
                }
                try {
                    auto start=Clock::now();
                    auto result=engine.audit(stop);
                    { std::lock_guard guard(lock); audit_failure.clear(); }
                    if (!result.mode.empty()) completed(result,start);
                } catch (const std::exception& ex) {
                    if (shutdown.stop_requested() || stop.stop_requested()) return;
                    { std::lock_guard guard(lock); audit_failure=ex.what(); }
                    ++retries;
                    if (cancelled(shutdown,500)) return;
                    std::lock_guard guard(schedule);
                    queued=true;
                }
            }
        };
        auto schedule_audit=[&] {
            if (!auditor.joinable()) auditor=std::jthread(audit_loop);
            { std::lock_guard guard(schedule); queued=true; }
            wake.notify_one();
        };
        auto update_live=[&](std::span<const Change> changes) {
            auto start=Clock::now();
            auto batch=engine.watch_update(changes);
            if (batch.mode=="pending") schedule_audit();
            if (batch.mode=="rebuild") ++retries;
            completed(batch,start);
        };
        bool resume=true;
        while (!stop.stop_requested()) {
            try {
                if (resume && engine.audit_pending()) schedule_audit();
                resume=false;
                if (!feed) {
                    feed=engine.arm();
                    ++retries;
                    update_live({});
                    { std::lock_guard guard(lock); failure.clear(); }
                }
                auto changes=feed->wait(stop);
                if (stop.stop_requested()) return;
                if (changes.empty()) continue;
                if (std::any_of(changes.begin(),changes.end(),
                        [](auto& c){return c.kind==EventKind::overflow;})) ++retries;
                update_live(changes);
            } catch (const std::exception& ex) {
                { std::lock_guard guard(lock); failure=ex.what(); }
                resume=true;
                feed.reset();
                if (notify) { std::lock_guard guard(callbacks); notify(); }
                if (cancelled(stop,500)) return;
            }
        }
    }
};
Watch::Watch(Engine& e) : p(std::make_unique<Impl>(e)) {}
Watch::~Watch() = default;
void Watch::start(std::function<void()> notify, Observer observe) {
    p->worker=std::jthread([this, notify=std::move(notify), observe=std::move(observe)](std::stop_token stop){
        p->run(stop, notify, observe);
    });
}
std::string Watch::error() const {
    std::lock_guard guard(p->lock);
    return p->failure.empty() ? p->audit_failure : p->failure;
}
Id Watch::rescans() const { return p->retries.load(); }
} // namespace opens
