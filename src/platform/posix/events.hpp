// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "backend.hpp"

namespace opens {
std::unique_ptr<EventFeed> directory_events(const std::string& root);
}
