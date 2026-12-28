// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "engine.hpp"

namespace opens {
bool service_available() noexcept;
// Called on the controller worker. Each connection owns one query cursor.
class ServiceClient {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    ServiceClient();
    ~ServiceClient();
    std::string status(std::stop_token = {});
    Result search(std::string_view expression, std::size_t top, std::size_t count,
                  std::string_view selected, std::optional<std::size_t>& selected_row,
                  std::size_t& offset, std::stop_token = {});
    Result page(std::size_t offset, std::size_t limit, std::stop_token = {});
    bool changed(std::stop_token = {});
    // Blocking notification subscription. Use a separate client on the listener.
    Id wait_change(Id previous, std::stop_token);
};
} // namespace opens
