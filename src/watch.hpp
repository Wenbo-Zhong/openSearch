// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "engine.hpp"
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
    void start(std::function<void()> notify = {});
    std::string error() const;
    Id rescans() const;
};
} // namespace opens
