// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "engine.hpp"
#include <chrono>
namespace opens {
class Watch {
    struct Impl;
    std::unique_ptr<Impl> p;
public:
    // Arm first, then perform the startup scan. start() drains captured changes.
    explicit Watch(Engine& engine);
    ~Watch();
    // Called from the watcher after a refresh, reconnect or error. A consumer
    // can wake its own worker and check generation without a second timer.
    // Optional timing observer runs after notifying consumers. Only completed
    // synchronizations are reported, excluding time blocked on the feed.
    using Observer = std::function<void(const Update&, std::chrono::milliseconds)>;
    void start(std::function<void()> notify = {}, Observer observe = {});
    std::string error() const;
    Id rescans() const;
};
} // namespace opens
