// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace opens {

struct Checkpoint {
    std::uint64_t volume = 0, root_ref = 0, journal = 0, cursor = 0;
    bool operator==(const Checkpoint&) const = default;
};

} // namespace opens
