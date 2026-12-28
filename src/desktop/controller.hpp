// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "engine.hpp"
#include <optional>

namespace opens::desktop {
inline constexpr std::size_t page_size = 128;
struct Source {
    std::filesystem::path database;
    std::filesystem::path root; // Empty for an existing offline index.
    BackendKind backend = BackendKind::directory;
    bool all_disks = false; // Windows service owns the engines and the live watchers.
};
struct Viewport {
    std::size_t top = 0;
    std::size_t count = 0;
    std::string selected{};
};
struct Reply {
    enum Kind { opened, first, page, changed, error, watcher } kind;
    Id ticket;
    Result result{};
    std::size_t offset = 0;
    std::string text{}; // Root path, watcher status or error message.
    Id micros = 0;
    std::optional<std::size_t> selected{};
};

// One worker owns the database, watcher and query session. Deliver runs on
// this worker and must enqueue, never synchronously call into a UI widget.
// Receivers must compare tickets even for notifications already in flight.
class Controller {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    using Deliver = std::function<void(Reply)>;
    explicit Controller(Deliver deliver);
    ~Controller();
    Id open(Source source);
    Id search(std::string expression, Viewport view = {});
    Id cancel();
    void fetch(Id ticket, std::size_t offset);
};
} // namespace opens::desktop
