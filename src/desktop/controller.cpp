// SPDX-License-Identifier: GPL-3.0-or-later
#include "controller.hpp"
#include "watch.hpp"
#ifdef _WIN32
#include "service_client.hpp"
#endif
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>

namespace opens::desktop {
using Clock = std::chrono::steady_clock;

struct Controller::Impl {
    enum Action { idle, load, query, clear, fetch_page, poll };
    struct Job {
        Action action = idle;
        Source source{};
        std::string expression{};
        std::size_t offset = 0;
        Viewport view{};
    };

    Deliver deliver;
    std::mutex mutex;
    std::condition_variable ready;
    Id ticket = 0;
    Job pending;
    std::deque<std::size_t> offsets;
    std::stop_source stop;
    bool closing = false;
    bool notified = false;

    // Worker-only state. Destroy the watcher before closing its engine.
    std::unique_ptr<Engine> engine;
    std::unique_ptr<Watch> watch;
    std::optional<SearchSession> session;
    std::string watch_error;
    std::thread worker;

    explicit Impl(Deliver send) : deliver(std::move(send)), worker([this]{ run(); }) {}
    ~Impl() {
        {
            std::lock_guard guard(mutex);
            closing = true;
            stop.request_stop();
        }
        ready.notify_one();
        worker.join();
    }

    Id replace(Job job) {
        std::lock_guard guard(mutex);
        stop.request_stop();
        stop = std::stop_source{};
        pending = std::move(job);
        offsets.clear();
        ready.notify_one();
        return ++ticket;
    }

    void enqueue(Id request, std::size_t offset) {
        std::lock_guard guard(mutex);
        if (request != ticket || closing) return;
        if (std::find(offsets.begin(), offsets.end(), offset) != offsets.end()) return;
        // Discard speculative requests from viewports already scrolled past.
        if (offsets.size() == 8) offsets.pop_front();
        offsets.push_back(offset);
        ready.notify_one();
    }

    void run() {
#ifdef _WIN32
        std::unique_ptr<ServiceClient> service;
        std::jthread listener;
        std::optional<Clock::time_point> next_poll;
        constexpr auto poll_interval = std::chrono::seconds(2);
#endif
        for (;;) {
            Job job;
            std::stop_token token;
            Id request;
            {
                std::unique_lock guard(mutex);
                auto have_work = [&] {
                    return closing || pending.action != idle || notified || !offsets.empty();
                };
#ifdef _WIN32
                if (next_poll) ready.wait_until(guard, *next_poll, have_work);
                else
#endif
                    ready.wait(guard, have_work);
                if (closing) break;
                request = ticket;
                token = stop.get_token();
                if (pending.action != idle) {
                    job = std::move(pending);
                    pending = {};
#ifdef _WIN32
                } else if (next_poll && Clock::now() >= *next_poll) {
                    job.action = poll;
#endif
                } else if (notified) {
                    notified = false;
#ifdef _WIN32
                    if (!watch && !(service && next_poll)) continue;
#else
                    if (!watch) continue;
#endif
                    job.action = poll;
                } else {
                    job.action = fetch_page;
                    job.offset = offsets.front();
                    offsets.pop_front();
                }
            }
            auto start = Clock::now();
            Reply reply{Reply::first, request};
            try {
                if (job.action == load) {
                    session.reset();
                    watch.reset();
                    engine.reset();
                    watch_error.clear();
#ifdef _WIN32
                    listener = std::jthread{};
                    service.reset();
                    next_poll.reset();
                    if (job.source.all_disks) service = std::make_unique<ServiceClient>();
#else
                    if (job.source.all_disks) throw std::runtime_error("Windows indexing service required");
#endif
                }
#ifdef _WIN32
                if (service) {
                    // Subscribe independently so waiting for a change never blocks
                    // page requests. A timed check also covers a missed notification.
                    if (job.action == load) {
                        reply.text = service->status(token);
                        listener = std::jthread([this](std::stop_token stop) {
                            try {
                                ServiceClient notices;
                                Id last = 0;
                                while (!stop.stop_requested()) {
                                    auto next = notices.wait_change(last,stop);
                                    if (next == last) continue;
                                    last = next;
                                    std::lock_guard guard(mutex);
                                    notified = true;
                                    ready.notify_one();
                                }
                            } catch (const std::exception&) {
                                // A disconnected listener leaves the timed check active.
                            }
                        });
                        reply.kind = Reply::opened;
                    } else if (job.action == query) {
                        const auto& view = job.view;
                        reply.result = service->search(job.expression, view.top, view.count,
                                                       view.selected, reply.selected, reply.offset, token);
                        reply.text = service->status(token);
                        next_poll = Clock::now() + poll_interval;
                    } else if (job.action == clear) {
                        next_poll.reset();
                        continue;
                    } else if (job.action == poll) {
                        if (!service->changed(token)) {
                            next_poll = Clock::now() + poll_interval;
                            continue;
                        }
                        next_poll.reset();
                        reply.kind = Reply::changed;
                    } else {
                        if (!next_poll) continue;
                        reply.kind = Reply::page;
                        reply.offset = job.offset;
                        reply.result = service->page(job.offset, page_size, token);
                    }
                } else
#endif
                if (job.action == load) {
                    auto& src = job.source;
                    auto candidate = std::make_unique<Engine>(src.database, src.root, src.backend);
                    if (!src.root.empty()) {
                        auto monitor = std::make_unique<Watch>(*candidate);
                        candidate->sync();
                        monitor->start([this] {
                            std::lock_guard guard(mutex);
                            notified = true;
                            ready.notify_one();
                        });
                        watch = std::move(monitor);
                    }
                    engine = std::move(candidate);
                    reply.kind = Reply::opened;
                    reply.text = engine->root();
                } else if (job.action == clear) {
                    session.reset();
                    continue;
                } else if (job.action == poll) {
                    auto message = watch->error();
                    if (watch_error != message) {
                        watch_error = std::move(message);
                        deliver({Reply::watcher, request, {}, 0, watch_error});
                    }
                    if (!session || engine->stats().generation == session->generation()) continue;
                    session.reset();
                    reply.kind = Reply::changed;
                } else {
                    if (!engine) throw std::logic_error("No open index");
                    auto limit = page_size;
                    if (job.action == query) {
                        session.reset();
                        session.emplace(engine->search(job.expression, token));
                        const auto& view = job.view;
                        if (!view.selected.empty())
                            reply.selected = engine->position(*session, view.selected, token);
                        if (view.count && session->total()) {
                            // Align the first refresh to the former viewport, including
                            // both sides of a page boundary without visiting row zero.
                            auto top = std::min<std::size_t>(view.top, session->total() - 1);
                            reply.offset = top - top % page_size;
                            if (view.count > page_size - top % page_size) limit *= 2;
                        }
                    } else {
                        if (!session) continue;
                        reply.kind = Reply::page;
                        reply.offset = job.offset;
                    }
                    reply.result = engine->page(*session, reply.offset, limit, token);
                    if (watch && job.action == query) {
                        watch_error = watch->error();
                        reply.text = watch_error;
                    }
                }
            } catch (const SearchCancelled&) {
                continue;
            } catch (const StaleSearch&) {
                session.reset();
#ifdef _WIN32
                next_poll.reset();
#endif
                reply.kind = Reply::changed;
            } catch (const std::exception& ex) {
                session.reset();
#ifdef _WIN32
                next_poll.reset();
#endif
                reply.kind = Reply::error;
                reply.text = ex.what();
            }
            reply.micros = std::chrono::duration_cast<std::chrono::microseconds>(
                Clock::now() - start).count();
            if (!token.stop_requested()) deliver(std::move(reply));
        }
        session.reset();
        watch.reset();
        engine.reset();
    }
};

Controller::Controller(Deliver deliver) : impl(std::make_unique<Impl>(std::move(deliver))) {}
Controller::~Controller() = default;
Id Controller::open(Source source) { return impl->replace({Impl::load, std::move(source)}); }
Id Controller::search(std::string expression, Viewport view) {
    return impl->replace({Impl::query, {}, std::move(expression), 0, std::move(view)});
}
Id Controller::cancel() { return impl->replace({Impl::clear}); }
void Controller::fetch(Id ticket, std::size_t offset) { impl->enqueue(ticket, offset); }
} // namespace opens::desktop
